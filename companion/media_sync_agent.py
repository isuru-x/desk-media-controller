#!/usr/bin/env python3
"""
Low-Resource Host Companion Agent for Desk Media Controller (Windows & macOS).

Architecture:
- Zero third-party WebSocket dependency (built-in RFC6455 client over stdlib sockets).
- macOS (Single Process, Zero pip packages required):
  - Standby: in-process IOKit BLE check (~0.2 ms, 0 forks) + adaptive sleep (0.0% CPU).
  - Active: single-process select() loop with in-process CoreAudio volume/mute (0 forks),
    event-driven `media-control stream --no-diff` (when installed) or ps-cached batched
    osascript fallback, and built-in `sips` + stdlib BMP->RGB565 (no Pillow loaded).
- Windows (Two-Stage Standby Supervisor + Lazy Worker):
  - Standby: minimal stdlib supervisor + SetupAPI BTHLE check + EmptyWorkingSet (~0.5 MB WS).
  - Active: lazy `--worker` bound to a Kill-on-Close Win32 Job Object, event-driven WinRT
    SMTC subscriptions, per-track artwork caching, and pycaw volume/mute.

Usage:
    python3 media_sync_agent.py <esp32-ip> [--port 80] [--no-ble-gate]
    python3 media_sync_agent.py --check-ble
"""

from __future__ import annotations

import os
import signal
import socket
import subprocess
import sys
import time
from typing import Any, Dict, List, Optional, Tuple

DEFAULT_BLE_NAME = "Desk Media Ctrl"
ART_W = 84
ART_H = 84
ART_BG_RGB = (26, 32, 48)
_WS_GUID = "258EAFA5-E914-47DA-95CA-C5AB0DC85B11"
_ART_UNCHANGED = object()


# ---- Minimal CLI Parser (avoids importing argparse in standby) ---------------------------
class _Args:
    def __init__(self) -> None:
        self.host: Optional[str] = None
        self.port: int = 80
        self.interval: float = 1.0
        self.idle_poll: float = 8.0
        self.ble_name: str = DEFAULT_BLE_NAME
        self.no_ble_gate: bool = False
        self.check_ble: bool = False
        self.quiet: bool = False
        self.debug: bool = False
        self.worker: bool = False


_USAGE = (
    "Usage: media_sync_agent.py [host] [--port 80] [--interval 1.0] [--idle-poll 8.0]\n"
    "                           [--ble-name 'Desk Media Ctrl'] [--no-ble-gate]\n"
    "                           [--check-ble] [--quiet] [--debug]\n"
)


def _parse_args(argv: List[str]) -> _Args:
    args = _Args()
    i = 0
    n = len(argv)
    while i < n:
        tok = argv[i]
        if tok in ("-h", "--help"):
            print(_USAGE, end="")
            sys.exit(0)
        elif tok == "--no-ble-gate":
            args.no_ble_gate = True
        elif tok == "--check-ble":
            args.check_ble = True
        elif tok == "--quiet":
            args.quiet = True
        elif tok == "--debug":
            args.debug = True
        elif tok == "--worker":
            args.worker = True
        elif tok in ("--port", "--interval", "--idle-poll", "--ble-name"):
            if i + 1 >= n:
                print(f"error: {tok} requires a value\n{_USAGE}", file=sys.stderr)
                sys.exit(2)
            i += 1
            val = argv[i]
            try:
                if tok == "--port":
                    args.port = int(val)
                elif tok == "--interval":
                    args.interval = float(val)
                elif tok == "--idle-poll":
                    args.idle_poll = float(val)
                elif tok == "--ble-name":
                    args.ble_name = val
            except ValueError:
                print(f"error: invalid value for {tok}: {val}", file=sys.stderr)
                sys.exit(2)
        elif tok.startswith("-"):
            print(f"error: unknown option {tok}\n{_USAGE}", file=sys.stderr)
            sys.exit(2)
        elif args.host is None:
            args.host = tok
        else:
            print(f"error: unexpected argument {tok}\n{_USAGE}", file=sys.stderr)
            sys.exit(2)
        i += 1
    return args


# ---- Windows Native Helpers (SetupAPI BTHLE, EmptyWorkingSet, Kill-on-Close Job) ---------
_WIN_API: Optional[Dict[str, Any]] = None
_JOB_HANDLE: Any = None


def _get_win_api() -> Dict[str, Any]:
    global _WIN_API
    if _WIN_API is not None:
        return _WIN_API

    import ctypes
    from ctypes import wintypes

    k32 = ctypes.windll.kernel32
    k32.GetCurrentProcess.restype = ctypes.c_void_p

    psapi = ctypes.windll.psapi
    psapi.EmptyWorkingSet.argtypes = [ctypes.c_void_p]
    psapi.EmptyWorkingSet.restype = wintypes.BOOL

    setupapi = ctypes.windll.setupapi

    class GUID(ctypes.Structure):
        _fields_ = [
            ("Data1", wintypes.DWORD),
            ("Data2", wintypes.WORD),
            ("Data3", wintypes.WORD),
            ("Data4", ctypes.c_ubyte * 8),
        ]

    class DEVPROPKEY(ctypes.Structure):
        _fields_ = [("fmtid", GUID), ("pid", wintypes.ULONG)]

    class SP_DEVINFO_DATA(ctypes.Structure):
        _fields_ = [
            ("cbSize", wintypes.DWORD),
            ("ClassGuid", ctypes.c_byte * 16),
            ("DevInst", wintypes.DWORD),
            ("Reserved", ctypes.c_void_p),
        ]

    setupapi.SetupDiGetClassDevsW.argtypes = [ctypes.c_void_p, wintypes.LPCWSTR, wintypes.HWND, wintypes.DWORD]
    setupapi.SetupDiGetClassDevsW.restype = ctypes.c_void_p
    setupapi.SetupDiEnumDeviceInfo.argtypes = [ctypes.c_void_p, wintypes.DWORD, ctypes.POINTER(SP_DEVINFO_DATA)]
    setupapi.SetupDiEnumDeviceInfo.restype = wintypes.BOOL
    setupapi.SetupDiGetDeviceRegistryPropertyW.argtypes = [
        ctypes.c_void_p, ctypes.POINTER(SP_DEVINFO_DATA), wintypes.DWORD,
        ctypes.c_void_p, ctypes.c_void_p, wintypes.DWORD, ctypes.c_void_p,
    ]
    setupapi.SetupDiGetDeviceRegistryPropertyW.restype = wintypes.BOOL
    setupapi.SetupDiGetDevicePropertyW.argtypes = [
        ctypes.c_void_p, ctypes.POINTER(SP_DEVINFO_DATA), ctypes.POINTER(DEVPROPKEY),
        ctypes.POINTER(wintypes.ULONG), ctypes.c_void_p, wintypes.DWORD,
        ctypes.POINTER(wintypes.DWORD), wintypes.DWORD,
    ]
    setupapi.SetupDiGetDevicePropertyW.restype = wintypes.BOOL
    setupapi.SetupDiDestroyDeviceInfoList.argtypes = [ctypes.c_void_p]
    setupapi.SetupDiDestroyDeviceInfoList.restype = wintypes.BOOL

    devpkey_connected = DEVPROPKEY(
        GUID(0x83DA6326, 0x97A6, 0x4088, (ctypes.c_ubyte * 8)(0x94, 0x53, 0xA1, 0x92, 0x3F, 0x57, 0x3B, 0x29)),
        15,
    )

    _WIN_API = {
        "ctypes": ctypes,
        "wintypes": wintypes,
        "k32": k32,
        "psapi": psapi,
        "setupapi": setupapi,
        "SP_DEVINFO_DATA": SP_DEVINFO_DATA,
        "DEVPKEY_IS_CONNECTED": devpkey_connected,
        "INVALID_HANDLE_VALUE": ctypes.c_void_p(-1).value,
    }
    return _WIN_API


def _trim_working_set() -> None:
    if sys.platform != "win32":
        return
    try:
        api = _get_win_api()
        api["psapi"].EmptyWorkingSet(api["k32"].GetCurrentProcess())
    except Exception:
        pass


def _bind_child_to_kill_job(child: subprocess.Popen[Any]) -> None:
    if sys.platform != "win32":
        return
    global _JOB_HANDLE
    try:
        api = _get_win_api()
        ctypes = api["ctypes"]
        wintypes = api["wintypes"]
        k32 = api["k32"]
        if _JOB_HANDLE is None:
            class _IoCounters(ctypes.Structure):
                _fields_ = [(n, ctypes.c_uint64) for n in ("r", "w", "o", "rb", "wb", "ob")]

            class _BasicLimit(ctypes.Structure):
                _fields_ = [
                    ("PerProcessUserTimeLimit", ctypes.c_int64),
                    ("PerJobUserTimeLimit", ctypes.c_int64),
                    ("LimitFlags", wintypes.DWORD),
                    ("MinimumWorkingSetSize", ctypes.c_size_t),
                    ("MaximumWorkingSetSize", ctypes.c_size_t),
                    ("ActiveProcessLimit", wintypes.DWORD),
                    ("Affinity", ctypes.c_size_t),
                    ("PriorityClass", wintypes.DWORD),
                    ("SchedulingClass", wintypes.DWORD),
                ]

            class _ExtendedLimit(ctypes.Structure):
                _fields_ = [
                    ("BasicLimitInformation", _BasicLimit),
                    ("IoInfo", _IoCounters),
                    ("ProcessMemoryLimit", ctypes.c_size_t),
                    ("JobMemoryLimit", ctypes.c_size_t),
                    ("PeakProcessMemoryUsed", ctypes.c_size_t),
                    ("PeakJobMemoryUsed", ctypes.c_size_t),
                ]

            k32.CreateJobObjectW.restype = wintypes.HANDLE
            hjob = k32.CreateJobObjectW(None, None)
            if hjob:
                info = _ExtendedLimit()
                info.BasicLimitInformation.LimitFlags = 0x2000  # JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE
                if k32.SetInformationJobObject(hjob, 9, ctypes.byref(info), ctypes.sizeof(info)):
                    _JOB_HANDLE = hjob
                else:
                    k32.CloseHandle(hjob)
        if _JOB_HANDLE and getattr(child, "_handle", None):
            k32.AssignProcessToJobObject(_JOB_HANDLE, wintypes.HANDLE(int(child._handle)))
    except Exception:
        pass


def _list_ble_devices_windows() -> List[Tuple[str, bool]]:
    api = _get_win_api()
    ctypes = api["ctypes"]
    wintypes = api["wintypes"]
    setupapi = api["setupapi"]

    hdev = setupapi.SetupDiGetClassDevsW(None, "BTHLE", None, 0x04 | 0x02)
    if not hdev or hdev == api["INVALID_HANDLE_VALUE"]:
        return []

    devices: List[Tuple[str, bool]] = []
    try:
        dd = api["SP_DEVINFO_DATA"]()
        dd.cbSize = ctypes.sizeof(api["SP_DEVINFO_DATA"])
        name_buf = ctypes.create_unicode_buffer(256)
        ptype = wintypes.ULONG(0)
        val = ctypes.c_byte(0)
        req = wintypes.DWORD(0)

        idx = 0
        while setupapi.SetupDiEnumDeviceInfo(hdev, idx, ctypes.byref(dd)):
            idx += 1
            name = ""
            for prop in (12, 0):
                if setupapi.SetupDiGetDeviceRegistryPropertyW(
                    hdev, ctypes.byref(dd), prop, None, name_buf, ctypes.sizeof(name_buf), None
                ):
                    name = name_buf.value.strip()
                    if name:
                        break
            if not name:
                continue

            ok = setupapi.SetupDiGetDevicePropertyW(
                hdev, ctypes.byref(dd), ctypes.byref(api["DEVPKEY_IS_CONNECTED"]),
                ctypes.byref(ptype), ctypes.byref(val), 1, ctypes.byref(req), 0,
            )
            devices.append((name, bool(ok and val.value != 0)))
    finally:
        setupapi.SetupDiDestroyDeviceInfoList(hdev)
    return devices


# ---- macOS Native Helpers (In-Process IOKit BLE + In-Process CoreAudio Volume/Mute) ------
_MAC_IOKIT: Optional[Dict[str, Any]] = None
_MAC_AUDIO: Optional[Dict[str, Any]] = None


def _fourcc(code: str) -> int:
    return int.from_bytes(code.encode("ascii"), "big")


def _get_mac_iokit() -> Optional[Dict[str, Any]]:
    global _MAC_IOKIT
    if _MAC_IOKIT is not None:
        return _MAC_IOKIT or None
    try:
        import ctypes

        iokit = ctypes.CDLL("/System/Library/Frameworks/IOKit.framework/IOKit")
        cf = ctypes.CDLL("/System/Library/Frameworks/CoreFoundation.framework/CoreFoundation")

        iokit.IOServiceMatching.argtypes = [ctypes.c_char_p]
        iokit.IOServiceMatching.restype = ctypes.c_void_p
        iokit.IOServiceGetMatchingServices.argtypes = [
            ctypes.c_uint32, ctypes.c_void_p, ctypes.POINTER(ctypes.c_uint32),
        ]
        iokit.IOServiceGetMatchingServices.restype = ctypes.c_int
        iokit.IOIteratorNext.argtypes = [ctypes.c_uint32]
        iokit.IOIteratorNext.restype = ctypes.c_uint32
        iokit.IORegistryEntryCreateCFProperty.argtypes = [
            ctypes.c_uint32, ctypes.c_void_p, ctypes.c_void_p, ctypes.c_uint32,
        ]
        iokit.IORegistryEntryCreateCFProperty.restype = ctypes.c_void_p
        iokit.IOObjectRelease.argtypes = [ctypes.c_uint32]
        iokit.IOObjectRelease.restype = ctypes.c_int

        cf.CFStringCreateWithCString.argtypes = [ctypes.c_void_p, ctypes.c_char_p, ctypes.c_uint32]
        cf.CFStringCreateWithCString.restype = ctypes.c_void_p
        cf.CFGetTypeID.argtypes = [ctypes.c_void_p]
        cf.CFGetTypeID.restype = ctypes.c_ulong
        cf.CFStringGetTypeID.argtypes = []
        cf.CFStringGetTypeID.restype = ctypes.c_ulong
        cf.CFStringGetCString.argtypes = [ctypes.c_void_p, ctypes.c_char_p, ctypes.c_long, ctypes.c_uint32]
        cf.CFStringGetCString.restype = ctypes.c_bool
        cf.CFRelease.argtypes = [ctypes.c_void_p]
        cf.CFRelease.restype = None

        k_utf8 = 0x08000100
        k_product = cf.CFStringCreateWithCString(None, b"Product", k_utf8)
        if not k_product:
            _MAC_IOKIT = {}
            return None

        _MAC_IOKIT = {
            "ctypes": ctypes,
            "iokit": iokit,
            "cf": cf,
            "k_utf8": k_utf8,
            "k_product": k_product,
            "str_type_id": cf.CFStringGetTypeID(),
        }
        return _MAC_IOKIT
    except Exception:
        _MAC_IOKIT = {}
        return None


def _list_ble_products_macos_iokit() -> Optional[List[str]]:
    api = _get_mac_iokit()
    if api is None:
        return None
    ctypes = api["ctypes"]
    iokit = api["iokit"]
    cf = api["cf"]

    matching = iokit.IOServiceMatching(b"IOHIDDevice")
    if not matching:
        return None

    iterator = ctypes.c_uint32(0)
    kr = iokit.IOServiceGetMatchingServices(0, matching, ctypes.byref(iterator))
    if kr != 0 or not iterator.value:
        return None

    products: List[str] = []
    buf = ctypes.create_string_buffer(256)
    try:
        while True:
            svc = iokit.IOIteratorNext(iterator.value)
            if not svc:
                break
            try:
                val = iokit.IORegistryEntryCreateCFProperty(svc, api["k_product"], None, 0)
                if val:
                    try:
                        if cf.CFGetTypeID(val) == api["str_type_id"]:
                            if cf.CFStringGetCString(val, buf, len(buf), api["k_utf8"]):
                                s = buf.value.decode("utf-8", errors="replace").strip()
                                if s:
                                    products.append(s)
                    finally:
                        cf.CFRelease(val)
            finally:
                iokit.IOObjectRelease(svc)
    finally:
        iokit.IOObjectRelease(iterator.value)
    return products


def _list_ble_products_macos() -> List[str]:
    """Query active HID Product names via in-process IOKit (~0.2 ms, 0 forks); fallback ioreg."""
    prods = _list_ble_products_macos_iokit()
    if prods is not None:
        return prods
    try:
        res = subprocess.run(
            ["ioreg", "-r", "-d", "1", "-w", "0", "-k", "Product"],
            capture_output=True,
            text=True,
            timeout=2.0,
        )
        if res.returncode != 0:
            return []
        out: List[str] = []
        for line in res.stdout.splitlines():
            if '"Product"' in line and "=" in line:
                val = line.split("=", 1)[1].strip().strip('"')
                if val:
                    out.append(val)
        return out
    except Exception:
        return []


def _get_mac_audio() -> Optional[Dict[str, Any]]:
    global _MAC_AUDIO
    if _MAC_AUDIO is not None:
        return _MAC_AUDIO or None
    try:
        import ctypes

        class AudioObjectPropertyAddress(ctypes.Structure):
            _fields_ = [
                ("mSelector", ctypes.c_uint32),
                ("mScope", ctypes.c_uint32),
                ("mElement", ctypes.c_uint32),
            ]

        lib = None
        for path in (
            "/System/Library/Frameworks/AudioToolbox.framework/AudioToolbox",
            "/System/Library/Frameworks/CoreAudio.framework/CoreAudio",
        ):
            try:
                cand = ctypes.CDLL(path)
                if hasattr(cand, "AudioObjectGetPropertyData"):
                    lib = cand
                    break
            except OSError:
                continue
        if lib is None:
            _MAC_AUDIO = {}
            return None

        lib.AudioObjectGetPropertyData.argtypes = [
            ctypes.c_uint32,
            ctypes.POINTER(AudioObjectPropertyAddress),
            ctypes.c_uint32,
            ctypes.c_void_p,
            ctypes.POINTER(ctypes.c_uint32),
            ctypes.c_void_p,
        ]
        lib.AudioObjectGetPropertyData.restype = ctypes.c_int32

        _MAC_AUDIO = {
            "ctypes": ctypes,
            "lib": lib,
            "Addr": AudioObjectPropertyAddress,
            "SYS_OBJ": 1,
            "GLOB": _fourcc("glob"),
            "OUTP": _fourcc("outp"),
            "DOUT": _fourcc("dOut"),
            "VMVC": _fourcc("vmvc"),
            "VOLM": _fourcc("volm"),
            "MUTE": _fourcc("mute"),
        }
        return _MAC_AUDIO
    except Exception:
        _MAC_AUDIO = {}
        return None


def _macos_coreaudio_volume() -> Tuple[Optional[int], Optional[bool]]:
    """Read macOS default output volume (0..100) and mute via CoreAudio (~0.02 ms, 0 forks)."""
    api = _get_mac_audio()
    if api is None:
        return None, None
    ctypes = api["ctypes"]
    lib = api["lib"]
    Addr = api["Addr"]

    dev_id = ctypes.c_uint32(0)
    sz = ctypes.c_uint32(ctypes.sizeof(dev_id))
    addr = Addr(api["DOUT"], api["GLOB"], 0)
    if lib.AudioObjectGetPropertyData(api["SYS_OBJ"], ctypes.byref(addr), 0, None, ctypes.byref(sz), ctypes.byref(dev_id)) != 0:
        return None, None
    if dev_id.value == 0:
        return None, None

    vol_pct: Optional[int] = None
    vol_f = ctypes.c_float(0.0)
    for sel, elem in ((api["VMVC"], 0), (api["VOLM"], 0), (api["VOLM"], 1)):
        sz = ctypes.c_uint32(ctypes.sizeof(vol_f))
        addr = Addr(sel, api["OUTP"], elem)
        if lib.AudioObjectGetPropertyData(dev_id.value, ctypes.byref(addr), 0, None, ctypes.byref(sz), ctypes.byref(vol_f)) == 0:
            vol_pct = max(0, min(100, int(round(vol_f.value * 100.0))))
            break

    muted: Optional[bool] = None
    mute_u = ctypes.c_uint32(0)
    for elem in (0, 1, 2):
        sz = ctypes.c_uint32(ctypes.sizeof(mute_u))
        addr = Addr(api["MUTE"], api["OUTP"], elem)
        if lib.AudioObjectGetPropertyData(dev_id.value, ctypes.byref(addr), 0, None, ctypes.byref(sz), ctypes.byref(mute_u)) == 0:
            muted = bool(mute_u.value != 0)
            break

    return vol_pct, muted


def _local_host_label() -> str:
    try:
        name = socket.gethostname().strip()
        if name.lower().endswith(".local") and len(name) > 6:
            name = name[:-6]
        return name.strip()[:23]
    except Exception:
        return ""


# ---- Cross-Platform Standby Helpers ------------------------------------------------------
def _is_ble_connected(device_name: str) -> bool:
    target = (device_name or DEFAULT_BLE_NAME).strip().lower()
    if not target:
        return True
    if sys.platform == "win32":
        return any(target in name.lower() and conn for name, conn in _list_ble_devices_windows())
    if sys.platform == "darwin":
        return any(target in prod.lower() for prod in _list_ble_products_macos())
    return True


def _tcp_probe(host: str, port: int, timeout: float = 0.6) -> bool:
    try:
        with socket.create_connection((host, port), timeout=timeout):
            return True
    except OSError:
        return False


def _next_backoff(cur_s: float, max_idle_s: float) -> float:
    if cur_s < 6.0 and max_idle_s > cur_s:
        return min(6.0, max_idle_s)
    return max_idle_s


def _print_ble_diagnostics(device_name: str) -> int:
    target = (device_name or DEFAULT_BLE_NAME).strip()
    print(f"Platform: {sys.platform} | Looking for BLE device: '{target}'")
    if sys.platform == "win32":
        devs = _list_ble_devices_windows()
        if not devs:
            print("No Windows BTHLE devices found (is Bluetooth on and paired?).")
        for name, conn in devs:
            tag = "CONNECTED" if conn else "disconnected"
            mark = " <-- MATCH" if target.lower() in name.lower() else ""
            print(f"  - {name!r}: {tag}{mark}")
    elif sys.platform == "darwin":
        via = "IOKit" if _list_ble_products_macos_iokit() is not None else "ioreg"
        print(f"macOS HID source: {via}")
        for prod in _list_ble_products_macos():
            mark = " <-- MATCH" if target.lower() in prod.lower() else ""
            print(f"  - {prod!r}{mark}")
    else:
        print("BLE gating is only implemented on Windows and macOS.")

    is_up = _is_ble_connected(target)
    print(f"Result: {'CONNECTED' if is_up else 'NOT CONNECTED'}")
    return 0 if is_up else 1


def _terminate_child(child: Optional[subprocess.Popen[Any]]) -> None:
    if child is None or child.poll() is not None:
        return
    try:
        child.terminate()
        child.wait(timeout=3.0)
    except subprocess.TimeoutExpired:
        child.kill()
        child.wait(timeout=2.0)
    except Exception:
        pass


# ---- Shared Zero-Dependency RFC6455 WebSocket & Media Helpers (Lazy Loaded) --------------
_MAC_BUNDLE_CACHE: Dict[str, str] = {}


def _resolve_macos_webapp_hint(bundle_id: str, pid: int = 0) -> str:
    """Resolve macOS Safari Web App UUID (`com.apple.Safari.WebApp.<UUID>`) to app/URL hints."""
    if not bundle_id:
        return ""
    if bundle_id in _MAC_BUNDLE_CACHE:
        return _MAC_BUNDLE_CACHE[bundle_id]

    low_id = bundle_id.strip().lower()
    if not low_id.startswith("com.apple.safari.webapp."):
        return ""

    import glob
    import plistlib

    hint_parts: List[str] = []
    search_patterns = [
        os.path.expanduser("~/Applications/*.app/Contents/Info.plist"),
        os.path.expanduser("~/Applications/*/*.app/Contents/Info.plist"),
        "/Applications/*.app/Contents/Info.plist",
    ]
    for pat in search_patterns:
        for plist_path in glob.glob(pat):
            try:
                with open(plist_path, "rb") as f:
                    info = plistlib.load(f)
                cf_id = str(info.get("CFBundleIdentifier") or "").strip().lower()
                if cf_id != low_id:
                    continue
                app_dir = os.path.basename(os.path.dirname(os.path.dirname(plist_path)))
                manifest = info.get("Manifest") if isinstance(info.get("Manifest"), dict) else {}
                for cand in (
                    app_dir,
                    info.get("CFBundleDisplayName"),
                    info.get("CFBundleName"),
                    manifest.get("start_url"),
                    manifest.get("name"),
                    manifest.get("short_name"),
                ):
                    if cand:
                        hint_parts.append(str(cand))
                break
            except Exception:
                continue
        if hint_parts:
            break

    if not hint_parts and pid > 0:
        try:
            r = subprocess.run(
                ["ps", "-p", str(pid), "-o", "command="],
                capture_output=True, text=True, timeout=1.0,
            )
            if r.returncode == 0 and r.stdout.strip():
                hint_parts.append(r.stdout.strip())
        except Exception:
            pass

    resolved = " ".join(hint_parts)
    _MAC_BUNDLE_CACHE[bundle_id] = resolved
    return resolved


def _classify_source(app_id: str, title: str = "") -> str:
    low = (app_id or "").strip().lower()
    if "spotify" in low:
        return "spotify"
    if "youtube" in low or "ytmusic" in low or "music.youtube" in low or "music.youtube" in title.lower():
        return "youtube_music"
    browsers = (
        "chrome", "msedge", "edge", "firefox", "brave", "opera",
        "vivaldi", "arc", "safari", "webkit", "chromium", "orion",
        "mozilla", "company.thebrowser", "_crx_",
    )
    if any(b in low for b in browsers):
        return "youtube_music"
    for tok in low.split():
        if len(tok) == 16 and all(c in "0123456789abcdef" for c in tok):
            return "youtube_music"
    return "none"


class _TimelineTracker:
    """Monotonic per-track timeline tracker immune to stale pause/resume OS timestamps."""

    MAX_DURATION_S = 86399.0

    def __init__(self) -> None:
        self._track_key: Any = None
        self._playing: bool = False
        self._dur_s: int = 0
        self._pos_f: float = 0.0
        self._anchor_mono: float = 0.0
        self._last_raw_pos: float = 0.0
        self._last_raw_upd: Optional[float] = None

    def reset(self) -> None:
        self._track_key = None
        self._playing = False
        self._dur_s = 0
        self._pos_f = 0.0
        self._anchor_mono = 0.0
        self._last_raw_pos = 0.0
        self._last_raw_upd = None

    def update(
        self,
        track_key: Any,
        playing: bool,
        raw_pos_s: float,
        raw_dur_s: float,
        raw_upd_utc_s: Optional[float],
        now_mono: Optional[float] = None,
        now_utc: Optional[float] = None,
    ) -> Tuple[int, int]:
        if now_mono is None:
            now_mono = time.monotonic()
        if now_utc is None:
            now_utc = time.time()

        raw_pos_s = max(0.0, float(raw_pos_s))
        valid_dur = 0.0 < float(raw_dur_s) <= self.MAX_DURATION_S

        if track_key != self._track_key:
            self._track_key = track_key
            self._dur_s = int(round(raw_dur_s)) if valid_dur else 0
            self._playing = playing

            est = raw_pos_s
            if playing and raw_upd_utc_s is not None:
                delta = now_utc - raw_upd_utc_s
                if 0.0 <= delta < 3600.0:
                    est += delta
            if self._dur_s > 0:
                est = min(est, float(self._dur_s))
            self._pos_f = max(0.0, est)
            self._anchor_mono = now_mono
            self._last_raw_pos = raw_pos_s
            self._last_raw_upd = raw_upd_utc_s
            return int(self._pos_f), self._dur_s

        # 1. Duration sanity guard on same track (ignore pause-time bogus/0 resets)
        if valid_dur:
            new_dur = int(round(raw_dur_s))
            if self._dur_s == 0:
                self._dur_s = new_dur
            elif not playing and abs(new_dur - self._dur_s) > max(10, int(0.15 * self._dur_s)):
                pass
            else:
                self._dur_s = new_dur

        # 2. Advance local playback clock for elapsed wall time while previously playing
        if self._playing:
            self._pos_f += max(0.0, now_mono - self._anchor_mono)
        self._anchor_mono = now_mono

        # 3. Reconcile against raw OS timeline snapshot without snapping on stale timestamps
        raw_pos_changed = abs(raw_pos_s - self._last_raw_pos) >= 1.5
        raw_upd_changed = (
            raw_upd_utc_s is not None
            and (self._last_raw_upd is None or abs(raw_upd_utc_s - self._last_raw_upd) >= 0.5)
        )
        is_fresh = raw_upd_utc_s is not None and (-5.0 <= (now_utc - raw_upd_utc_s) <= 3.0)

        candidate = raw_pos_s
        if playing and raw_upd_utc_s is not None:
            delta = now_utc - raw_upd_utc_s
            if 0.0 <= delta < 3600.0:
                candidate += delta

        if self._playing and not playing:
            # PLAYING -> PAUSED: stay frozen unless OS pushed a genuinely fresh position
            if (raw_pos_changed and is_fresh) or (raw_upd_utc_s is None and raw_pos_changed):
                self._pos_f = raw_pos_s
        elif (not self._playing) and playing:
            # PAUSED -> PLAYING: resume from frozen point unless OS gave a fresh post-pause anchor
            if is_fresh and (raw_upd_changed or raw_pos_changed):
                self._pos_f = candidate
            elif raw_upd_utc_s is None and raw_pos_changed:
                self._pos_f = raw_pos_s
        else:
            # Steady state (seek / explicit timeline jump)
            if raw_upd_utc_s is None:
                if raw_pos_changed and (not playing or abs(raw_pos_s - self._pos_f) >= 2.5):
                    self._pos_f = raw_pos_s
            elif raw_pos_changed and (raw_upd_changed or not playing) and (
                not playing or is_fresh or abs(candidate - self._pos_f) >= 2.5
            ):
                self._pos_f = candidate

        self._playing = playing
        self._last_raw_pos = raw_pos_s
        self._last_raw_upd = raw_upd_utc_s

        if self._pos_f < 0.0:
            self._pos_f = 0.0
        if self._dur_s > 0 and self._pos_f > float(self._dur_s):
            self._pos_f = float(self._dur_s)

        return int(self._pos_f), self._dur_s


def _ws_build_handshake(host: str, port: int, path: str) -> Tuple[bytes, str]:
    import base64
    import hashlib

    key = base64.b64encode(os.urandom(16)).decode("ascii")
    accept = base64.b64encode(hashlib.sha1((key + _WS_GUID).encode("ascii")).digest()).decode("ascii")
    host_hdr = host if port == 80 else f"{host}:{port}"
    req = (
        f"GET {path} HTTP/1.1\r\n"
        f"Host: {host_hdr}\r\n"
        f"Upgrade: websocket\r\n"
        f"Connection: Upgrade\r\n"
        f"Sec-WebSocket-Key: {key}\r\n"
        f"Sec-WebSocket-Version: 13\r\n\r\n"
    ).encode("ascii")
    return req, accept


def _ws_verify_handshake(header_block: bytes, expected_accept: str) -> None:
    lines = header_block.decode("latin-1", errors="replace").split("\r\n")
    if not lines or "101" not in lines[0]:
        raise ConnectionError(f"WebSocket upgrade rejected: {lines[0] if lines else 'empty'}")
    got_accept = ""
    for line in lines[1:]:
        if ":" in line:
            k, v = line.split(":", 1)
            if k.strip().lower() == "sec-websocket-accept":
                got_accept = v.strip()
                break
    if got_accept != expected_accept:
        raise ConnectionError("Invalid Sec-WebSocket-Accept header")


def _ws_pack_frame(opcode: int, payload: bytes) -> bytes:
    import struct

    n = len(payload)
    b0 = 0x80 | (opcode & 0x0F)
    if n < 126:
        hdr = bytes((b0, 0x80 | n))
    elif n <= 0xFFFF:
        hdr = struct.pack("!BBH", b0, 0x80 | 126, n)
    else:
        hdr = struct.pack("!BBQ", b0, 0x80 | 127, n)

    mask = os.urandom(4)
    if n == 0:
        return hdr + mask
    rep = (mask * ((n + 3) // 4))[:n]
    masked = (int.from_bytes(payload, "big") ^ int.from_bytes(rep, "big")).to_bytes(n, "big")
    return hdr + mask + masked


def _ws_unmask(data: bytes, mask: bytes) -> bytes:
    n = len(data)
    if n == 0:
        return b""
    rep = (mask * ((n + 3) // 4))[:n]
    return (int.from_bytes(data, "big") ^ int.from_bytes(rep, "big")).to_bytes(n, "big")


class _SyncWebSocket:
    """Minimal blocking/select()-friendly RFC6455 client over stdlib socket."""

    def __init__(self, host: str, port: int, path: str = "/ws/media", timeout: float = 5.0) -> None:
        self._sock = socket.create_connection((host, port), timeout=timeout)
        self._sock.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
        self._rx = bytearray()
        try:
            req, expected = _ws_build_handshake(host, port, path)
            self._sock.sendall(req)
            while b"\r\n\r\n" not in self._rx:
                chunk = self._sock.recv(2048)
                if not chunk:
                    raise ConnectionError("EOF during WebSocket handshake")
                self._rx.extend(chunk)
                if len(self._rx) > 8192:
                    raise ConnectionError("Oversized handshake response")
            end_idx = self._rx.index(b"\r\n\r\n")
            hdr = bytes(self._rx[:end_idx])
            del self._rx[: end_idx + 4]
            _ws_verify_handshake(hdr, expected)
        except Exception:
            self.close()
            raise

    def fileno(self) -> int:
        return self._sock.fileno()

    def has_buffered(self) -> bool:
        return len(self._rx) > 0

    def _read_exact(self, n: int) -> bytes:
        while len(self._rx) < n:
            chunk = self._sock.recv(max(4096, n - len(self._rx)))
            if not chunk:
                raise ConnectionError("WebSocket closed by peer")
            self._rx.extend(chunk)
        out = bytes(self._rx[:n])
        del self._rx[:n]
        return out

    def recv_frame(self, timeout: float = 5.0) -> Tuple[int, bytes]:
        import struct

        self._sock.settimeout(timeout)
        h = self._read_exact(2)
        opcode = h[0] & 0x0F
        masked = (h[1] & 0x80) != 0
        length = h[1] & 0x7F
        if length == 126:
            length = struct.unpack("!H", self._read_exact(2))[0]
        elif length == 127:
            length = struct.unpack("!Q", self._read_exact(8))[0]
        mask = self._read_exact(4) if masked else b""
        payload = self._read_exact(length) if length > 0 else b""
        if masked:
            payload = _ws_unmask(payload, mask)
        if opcode == 0x9:  # PING -> reply PONG
            self._sock.sendall(_ws_pack_frame(0xA, payload))
        elif opcode == 0x8:  # CLOSE
            raise ConnectionError("WebSocket CLOSE received")
        return opcode, payload

    def send_text(self, text: str) -> None:
        self._sock.settimeout(5.0)
        self._sock.sendall(_ws_pack_frame(0x1, text.encode("utf-8")))

    def send_binary(self, data: bytes) -> None:
        self._sock.settimeout(5.0)
        self._sock.sendall(_ws_pack_frame(0x2, data))

    def send_ping(self, payload: bytes = b"") -> None:
        self._sock.settimeout(5.0)
        self._sock.sendall(_ws_pack_frame(0x9, payload))

    def close(self) -> None:
        try:
            self._sock.settimeout(0.5)
            self._sock.sendall(_ws_pack_frame(0x8, b""))
        except Exception:
            pass
        try:
            self._sock.close()
        except Exception:
            pass


# ---- Pure-Stdlib BMP -> 84x84 RGB565 (Eliminates Pillow on macOS!) -----------------------
def _bmp_bytes_to_rgb565(bmp: bytes) -> Optional[bytes]:
    """Convert an uncompressed 84x84 24-bit BGR or 32-bit BGRA BMP to little-endian RGB565."""
    import struct

    if not bmp or len(bmp) < 54 or bmp[:2] != b"BM":
        return None
    pixel_off = struct.unpack_from("<I", bmp, 10)[0]
    dib_size = struct.unpack_from("<I", bmp, 14)[0]
    width, height = struct.unpack_from("<ii", bmp, 18)
    bpp = struct.unpack_from("<H", bmp, 28)[0]
    comp = struct.unpack_from("<I", bmp, 30)[0]

    if width != ART_W or abs(height) != ART_H or bpp not in (24, 32) or comp not in (0, 3):
        return None

    # Determine channel byte offsets (default BMP is BGR / BGRA; BI_BITFIELDS may specify masks)
    b_off, g_off, r_off, a_off = 0, 1, 2, 3
    if bpp == 32 and comp == 3 and dib_size >= 52 and len(bmp) >= 66:
        r_m, g_m, b_m = struct.unpack_from("<III", bmp, 54)
        mask_to_off = {0x000000FF: 0, 0x0000FF00: 1, 0x00FF0000: 2, 0xFF000000: 3}
        if r_m in mask_to_off and g_m in mask_to_off and b_m in mask_to_off:
            r_off, g_off, b_off = mask_to_off[r_m], mask_to_off[g_m], mask_to_off[b_m]
            used = {r_off, g_off, b_off}
            a_off = next(iter({0, 1, 2, 3} - used))

    bytes_pp = bpp // 8
    stride = (width * bytes_pp + 3) & ~3
    if pixel_off + stride * ART_H > len(bmp):
        return None

    # Many 32-bit BMP encoders leave unused alpha bytes at 0 for opaque images.
    use_alpha = False
    if bpp == 32:
        for y in range(ART_H):
            row = pixel_off + y * stride
            for x in range(ART_W):
                if bmp[row + x * 4 + a_off] != 0:
                    use_alpha = True
                    break
            if use_alpha:
                break

    bg_r, bg_g, bg_b = ART_BG_RGB
    top_down = height < 0
    out = bytearray(ART_W * ART_H * 2)
    j = 0

    for y in range(ART_H):
        src_y = y if top_down else (ART_H - 1 - y)
        row = pixel_off + src_y * stride
        for x in range(ART_W):
            p = row + x * bytes_pp
            r = bmp[p + r_off]
            g = bmp[p + g_off]
            b = bmp[p + b_off]
            if use_alpha:
                a = bmp[p + a_off]
                if a != 255:
                    inv = 255 - a
                    r = (r * a + bg_r * inv + 127) // 255
                    g = (g * a + bg_g * inv + 127) // 255
                    b = (b * a + bg_b * inv + 127) // 255
            val = ((r & 0xF8) << 8) | ((g & 0xFC) << 3) | (b >> 3)
            out[j] = val & 0xFF
            out[j + 1] = (val >> 8) & 0xFF
            j += 2

    return bytes(out)


def _macos_sips_to_rgb565(raw: bytes) -> Optional[bytes]:
    """Convert PNG/JPEG artwork to 84x84 RGB565 using macOS built-in sips (0 MB resident RAM)."""
    if not raw:
        return None
    import tempfile

    try:
        with tempfile.TemporaryDirectory(prefix="dmc_art_") as tmp:
            in_path = os.path.join(tmp, "in.img")
            out_path = os.path.join(tmp, "out.bmp")
            with open(in_path, "wb") as f:
                f.write(raw)

            w = h = 0
            info = subprocess.run(
                ["/usr/bin/sips", "-g", "pixelWidth", "-g", "pixelHeight", in_path],
                capture_output=True, text=True, timeout=3.0,
            )
            if info.returncode == 0:
                for line in info.stdout.splitlines():
                    if "pixelWidth:" in line:
                        try:
                            w = int(line.split(":", 1)[1].strip())
                        except ValueError:
                            pass
                    elif "pixelHeight:" in line:
                        try:
                            h = int(line.split(":", 1)[1].strip())
                        except ValueError:
                            pass

            cmd = ["/usr/bin/sips"]
            if w > 0 and h > 0 and w != h:
                side = min(w, h)
                cmd += ["--cropToHeightWidth", str(side), str(side)]
            cmd += ["--resampleHeightWidth", str(ART_H), str(ART_W), "-s", "format", "bmp", in_path, "--out", out_path]

            conv = subprocess.run(cmd, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, timeout=4.0)
            if conv.returncode != 0 or not os.path.exists(out_path):
                return None
            with open(out_path, "rb") as f:
                return _bmp_bytes_to_rgb565(f.read())
    except Exception:
        return None


# ---- macOS Media Parsers (Pure Functions — Unit-Testable on Any OS) ----------------------
def _parse_media_control_json(
    raw: str, last_art_key: Any, last_art_loaded: bool = True
) -> Tuple[Optional[Dict[str, Any]], Any, Any, bool]:
    """Parse both `media-control get` and `media-control stream --no-diff` JSON lines."""
    import base64
    import datetime
    import json

    if not raw:
        return None, _ART_UNCHANGED, last_art_key, last_art_loaded
    try:
        obj = json.loads(raw)
    except Exception:
        return None, _ART_UNCHANGED, last_art_key, last_art_loaded
    if not isinstance(obj, dict):
        return None, _ART_UNCHANGED, last_art_key, last_art_loaded

    d = obj.get("payload") if isinstance(obj.get("payload"), dict) else obj
    if not isinstance(d, dict) or not d.get("title"):
        return None, (None if last_art_key is not None else _ART_UNCHANGED), None, False

    app_dict = d.get("application") if isinstance(d.get("application"), dict) else {}
    bundle = str(d.get("bundleIdentifier") or app_dict.get("bundleIdentifier") or "")
    parent = str(d.get("parentApplicationBundleIdentifier") or "")
    client = str(d.get("client") or app_dict.get("name") or "")
    pid = int(d.get("processIdentifier") or 0)

    webapp_hint = ""
    for cand_id in (parent, bundle):
        if cand_id.lower().startswith("com.apple.safari.webapp."):
            webapp_hint = _resolve_macos_webapp_hint(cand_id, pid)
            break

    combined_id = " ".join(p for p in (webapp_hint, parent, bundle, client) if p)
    title = str(d.get("title") or "")
    artist = str(d.get("artist") or "")

    playing_val = d.get("playing")
    if isinstance(playing_val, bool):
        playing = playing_val
    elif isinstance(d.get("state"), str):
        playing = d["state"].lower() == "playing"
    else:
        playing = float(d.get("playbackRate") or 0.0) > 0.0

    dur_f = max(0.0, float(d.get("duration") or 0.0))
    pos_f = max(0.0, float(d.get("elapsedTime") if d.get("elapsedTime") is not None else (d.get("elapsed") or 0.0)))
    ts = d.get("timestamp")
    upd_utc_s: Optional[float] = None
    if isinstance(ts, (int, float)) and ts > 1_000_000_000:
        upd_utc_s = float(ts)
    elif isinstance(ts, str) and ts:
        try:
            upd_utc_s = datetime.datetime.fromisoformat(ts.replace("Z", "+00:00")).timestamp()
        except Exception:
            upd_utc_s = None

    est_f = pos_f
    if playing and upd_utc_s is not None:
        delta = time.time() - upd_utc_s
        if 0.0 <= delta < 3600.0:
            est_f += delta
    dur_i = int(round(dur_f)) if 0.0 < dur_f <= _TimelineTracker.MAX_DURATION_S else 0
    pos_i = int(max(0.0, est_f))
    if dur_i > 0 and pos_i > dur_i:
        pos_i = dur_i

    state: Dict[str, Any] = {
        "title": title,
        "artist": artist,
        "source": _classify_source(combined_id, title),
        "playing": playing,
        "position": pos_i,
        "duration": dur_i,
        "_app_id": parent or bundle or client,
        "_combined_id": combined_id,
        "_raw_pos_s": pos_f,
        "_raw_dur_s": dur_f,
        "_raw_upd_utc_s": upd_utc_s,
    }
    new_key = (parent or bundle, title, artist)
    b64 = d.get("artworkData")
    has_b64 = isinstance(b64, str) and len(b64) > 0

    art_out: Any = _ART_UNCHANGED
    new_art_loaded = last_art_loaded
    if new_key != last_art_key or (not last_art_loaded and has_b64):
        if has_b64:
            try:
                art_out = base64.b64decode(b64)
                new_art_loaded = True
            except Exception:
                art_out = None
                new_art_loaded = False
        else:
            art_out = None
            new_art_loaded = False
    return state, art_out, new_key, new_art_loaded


def _parse_nowplaying_lines(raw: str) -> Tuple[Optional[Dict[str, Any]], Tuple[str, str, str]]:
    lines = [ln.strip() for ln in raw.splitlines()]
    if len(lines) < 6:
        return None, ("", "", "")
    rate_s, title, artist, dur_s, pos_s, bundle = lines[:6]
    if title in ("", "null", "(null)"):
        return None, ("", "", "")
    artist_clean = "" if artist in ("null", "(null)") else artist
    bundle_clean = "" if bundle in ("null", "(null)") else bundle
    try:
        playing = float(rate_s) > 0.0
    except ValueError:
        playing = False
    try:
        dur_i = int(max(0.0, float(dur_s)))
    except ValueError:
        dur_i = 0
    try:
        pos_i = int(max(0.0, float(pos_s)))
    except ValueError:
        pos_i = 0
    if dur_i > 0 and pos_i > dur_i:
        pos_i = dur_i
    state = {
        "title": title,
        "artist": artist_clean,
        "source": _classify_source(bundle_clean, title),
        "playing": playing,
        "position": pos_i,
        "duration": dur_i,
    }
    return state, (bundle_clean, title, artist_clean)


def _parse_macos_osa_output(raw: str) -> Tuple[Optional[int], Optional[bool], Optional[Dict[str, Any]], Optional[str]]:
    vol: Optional[int] = None
    muted: Optional[bool] = None
    spotify_state: Optional[Dict[str, Any]] = None
    spotify_art_url: Optional[str] = None
    yt_state: Optional[Dict[str, Any]] = None

    for line in raw.splitlines():
        parts = line.split("\t")
        tag = parts[0] if parts else ""
        if tag == "VOL" and len(parts) >= 3:
            if parts[1].strip().isdigit():
                vol = int(parts[1].strip())
            muted = (parts[2].strip().lower() == "true")
        elif tag == "SP" and len(parts) >= 7:
            pstate = parts[1].strip().lower()
            title = parts[2].strip()
            artist = parts[3].strip()
            try:
                pos_i = int(max(0.0, float(parts[4].strip() or 0)))
            except ValueError:
                pos_i = 0
            try:
                dur_i = int(max(0.0, float(parts[5].strip() or 0)))
            except ValueError:
                dur_i = 0
            art_url = parts[6].strip()
            spotify_state = {
                "title": title,
                "artist": artist,
                "source": "spotify",
                "playing": (pstate == "playing"),
                "position": min(pos_i, dur_i) if dur_i > 0 else pos_i,
                "duration": dur_i,
            }
            spotify_art_url = art_url or None
        elif tag == "YT" and len(parts) >= 3 and yt_state is None:
            title = parts[2].strip()
            if title:
                clean = title.removesuffix(" - YouTube Music").strip()
                yt_state = {
                    "title": clean,
                    "artist": "YouTube Music",
                    "source": "youtube_music",
                    "playing": True,
                    "position": 0,
                    "duration": 0,
                }

    if spotify_state and spotify_state["playing"]:
        return vol, muted, spotify_state, spotify_art_url
    if yt_state:
        return vol, muted, yt_state, None
    if spotify_state:
        return vol, muted, spotify_state, spotify_art_url
    return vol, muted, None, None


# ---- macOS Single-Process Agent (No asyncio, No websockets, No Pillow, No 2nd Python) ----
def _run_macos_agent(args: _Args) -> None:
    stop_flag = False
    mc_proc: Optional[subprocess.Popen[bytes]] = None

    def _on_term(_signum: int, _frame: Any) -> None:
        nonlocal stop_flag
        stop_flag = True
        _terminate_child(mc_proc)
        raise SystemExit(0)

    if hasattr(signal, "SIGTERM"):
        signal.signal(signal.SIGTERM, _on_term)

    def log(msg: str) -> None:
        if not args.quiet:
            print(msg, flush=True)

    poll_s = 3.0
    max_idle_s = max(2.0, float(args.idle_poll))
    last_phase = ""

    def _run_cmd(argv: List[str], timeout: float = 2.0) -> str:
        try:
            r = subprocess.run(argv, stdout=subprocess.PIPE, stderr=subprocess.DEVNULL, text=True, timeout=timeout)
            return r.stdout.strip() if r.returncode == 0 else ""
        except Exception:
            return ""

    def _download_url(url: str) -> Optional[bytes]:
        import urllib.request

        try:
            req = urllib.request.Request(url, headers={"User-Agent": "DeskMediaController/1.0"})
            with urllib.request.urlopen(req, timeout=3.0) as resp:
                data = resp.read(2_000_000)
            return data if data else None
        except Exception:
            return None

    def _run_active_session() -> None:
        nonlocal mc_proc
        import base64
        import hashlib
        import json
        import select
        import shutil

        mc_bin = shutil.which("media-control")
        np_bin = None if mc_bin else shutil.which("nowplaying-cli")

        log(f"Connecting to ws://{args.host}:{args.port}/ws/media ...")
        ws = _SyncWebSocket(args.host or "", args.port, "/ws/media")
        log(f"Connected! Syncing live media state (mode={'media-control stream' if mc_bin else ('nowplaying-cli' if np_bin else 'osascript')}).")

        mc_buf = bytearray()
        mc_state: Optional[Dict[str, Any]] = None
        timeline = _TimelineTracker()
        art_key: Any = None
        art_loaded: bool = True
        pending_art: Any = _ART_UNCHANGED
        last_sent: Dict[str, Any] = {}
        last_art_hash = b""
        last_pos_sync = 0.0
        last_ble_check = time.monotonic()
        last_ping = time.monotonic()
        last_pong = time.monotonic()
        last_media_poll = 0.0
        last_ps_check = 0.0
        cached_procs = ""
        last_osa_vol_check = 0.0
        fallback_vol: Tuple[Optional[int], Optional[bool]] = (None, None)
        fast_wake_at: List[float] = []

        if mc_bin:
            mc_proc = subprocess.Popen(
                [mc_bin, "stream", "--no-diff"],
                stdout=subprocess.PIPE,
                stderr=subprocess.DEVNULL,
            )
            if mc_proc.stdout is not None:
                os.set_blocking(mc_proc.stdout.fileno(), False)

        def _poll_fallback_media(now_t: float) -> Tuple[Dict[str, Any], Any]:
            nonlocal art_key, art_loaded, last_ps_check, cached_procs
            st: Dict[str, Any] = {
                "title": "", "artist": "", "source": "none",
                "playing": False, "position": 0, "duration": 0,
            }
            art_out: Any = _ART_UNCHANGED

            if (now_t - last_ps_check) >= 10.0 or not cached_procs:
                cached_procs = _run_cmd(["ps", "-Ax", "-o", "comm="], timeout=1.5)
                last_ps_check = now_t

            if np_bin:
                raw = _run_cmd([
                    np_bin, "get", "playbackRate", "title", "artist",
                    "duration", "elapsedTime", "bundleIdentifier",
                ])
                parsed, new_key = _parse_nowplaying_lines(raw)
                if parsed:
                    if parsed["source"] == "none":
                        if "/Spotify" in cached_procs or "\nSpotify" in cached_procs:
                            parsed["source"] = "spotify"
                        elif any(b in cached_procs for b in ("/Safari", "/Google Chrome", "/Arc", "/Brave Browser", "/Microsoft Edge")):
                            parsed["source"] = "youtube_music"
                    pos_t, dur_t = timeline.update(
                        new_key, parsed["playing"], parsed["position"], parsed["duration"], None, now_t
                    )
                    parsed["position"] = pos_t
                    parsed["duration"] = dur_t
                    st.update(parsed)
                    if new_key != art_key:
                        art_key = new_key
                        b64 = _run_cmd([np_bin, "get", "artworkData"])
                        if b64 and b64 not in ("null", "(null)"):
                            try:
                                art_out = base64.b64decode(b64)
                                art_loaded = True
                            except Exception:
                                art_out = None
                                art_loaded = False
                        else:
                            art_out = None
                            art_loaded = False
                elif art_key is not None:
                    timeline.reset()
                    art_key = None
                    art_loaded = False
                    art_out = None
                return st, art_out

            has_spotify = "/Spotify" in cached_procs or "\nSpotify" in cached_procs
            browsers = [
                name for name, m in (
                    ("Google Chrome", "/Google Chrome"),
                    ("Arc", "/Arc"),
                    ("Brave Browser", "/Brave Browser"),
                    ("Microsoft Edge", "/Microsoft Edge"),
                )
                if m in cached_procs
            ]
            has_safari = "/Safari" in cached_procs
            if not has_spotify and not browsers and not has_safari:
                if art_key is not None:
                    timeline.reset()
                    art_key = None
                    art_loaded = False
                    art_out = None
                return st, art_out

            lines = ['set tSep to ASCII character 9', 'set outText to ""']
            if has_spotify:
                lines.append(
                    'try\ntell application "Spotify"\nset artU to ""\n'
                    'try\nset artU to (artwork url of current track) as string\nend try\n'
                    'set outText to outText & linefeed & "SP" & tSep '
                    '& (player state as string) & tSep & (name of current track) & tSep '
                    '& (artist of current track) & tSep & (round (player position)) & tSep '
                    '& (round ((duration of current track) / 1000)) & tSep & artU\n'
                    'end tell\nend try'
                )
            for br in browsers:
                lines.append(
                    f'try\ntell application "{br}"\nset ytHit to false\n'
                    f'repeat with w in windows\nrepeat with t in tabs of w\n'
                    f'if URL of t contains "music.youtube.com" then\n'
                    f'set outText to outText & linefeed & "YT" & tSep & "{br}" & tSep & (title of t)\n'
                    f'set ytHit to true\nexit repeat\nend if\nend repeat\n'
                    f'if ytHit then exit repeat\nend repeat\nend tell\nend try'
                )
            if has_safari:
                lines.append(
                    'try\ntell application "Safari"\nset ytHit to false\n'
                    'repeat with w in windows\nrepeat with t in tabs of w\n'
                    'if URL of t contains "music.youtube.com" then\n'
                    'set outText to outText & linefeed & "YT" & tSep & "Safari" & tSep & (name of t)\n'
                    'set ytHit to true\nexit repeat\nend if\nend repeat\n'
                    'if ytHit then exit repeat\nend repeat\nend tell\nend try'
                )
            lines.append("return outText")

            osa_raw = _run_cmd(["osascript", "-e", "\n".join(lines)], timeout=2.5)
            _, _, picked, art_url = _parse_macos_osa_output(osa_raw)
            if picked is not None:
                pos_t, dur_t = timeline.update(
                    (picked["source"], picked["title"], picked["artist"]),
                    picked["playing"],
                    picked["position"],
                    picked["duration"],
                    None,
                    now_t,
                )
                picked["position"] = pos_t
                picked["duration"] = dur_t
                st.update(picked)
                if art_url != art_key:
                    art_key = art_url
                    art_out = _download_url(art_url) if art_url else None
                    art_loaded = bool(art_out)
            elif art_key is not None:
                timeline.reset()
                art_key = None
                art_loaded = False
                art_out = None
            return st, art_out

        def _read_volume(now_t: float, force_refresh: bool = False) -> Tuple[Optional[int], Optional[bool]]:
            nonlocal last_osa_vol_check, fallback_vol
            v, m = _macos_coreaudio_volume()
            if v is not None and m is not None:
                return v, m
            if force_refresh or (now_t - last_osa_vol_check) >= 3.0 or last_osa_vol_check == 0.0:
                last_osa_vol_check = now_t
                raw = _run_cmd(["osascript", "-e", "get {output volume, output muted} of (get volume settings)"])
                if "," in raw:
                    p = [x.strip() for x in raw.split(",")]
                    fv = int(p[0]) if p[0].isdigit() else None
                    fm = (p[1].lower() == "true")
                    fallback_vol = (fv, fm)
            return (v if v is not None else fallback_vol[0]), (m if m is not None else fallback_vol[1])

        host_label = _local_host_label()
        cur_state: Dict[str, Any] = {
            "title": "", "artist": "", "source": "none",
            "playing": False, "position": 0, "duration": 0,
        }

        try:
            while not stop_flag:
                now = time.monotonic()

                if not args.no_ble_gate and (now - last_ble_check) >= 3.0:
                    last_ble_check = now
                    if not _is_ble_connected(args.ble_name):
                        log("[standby] Bluetooth link dropped -> returning to standby.")
                        break

                if (now - last_ping) >= 8.0:
                    ws.send_ping(b"dmc")
                    last_ping = now
                if (now - last_pong) > 16.0:
                    raise ConnectionError("WebSocket ping timeout")

                force_media = bool(fast_wake_at and now >= fast_wake_at[0])
                while fast_wake_at and now >= fast_wake_at[0]:
                    fast_wake_at.pop(0)

                if mc_proc is not None and mc_proc.stdout is not None:
                    if mc_state is not None:
                        pos_t, dur_t = timeline.update(
                            (mc_state["_app_id"], mc_state["title"], mc_state["artist"]),
                            mc_state["playing"],
                            mc_state["_raw_pos_s"],
                            mc_state["_raw_dur_s"],
                            mc_state["_raw_upd_utc_s"],
                            now,
                        )
                        cur_state = {k: v for k, v in mc_state.items() if not k.startswith("_")}
                        cur_state["position"] = pos_t
                        cur_state["duration"] = dur_t
                    else:
                        timeline.reset()
                        cur_state = {
                            "title": "", "artist": "", "source": "none",
                            "playing": False, "position": 0, "duration": 0,
                        }
                else:
                    poll_gap = max(args.interval, 2.0 if np_bin else 2.5) if cur_state.get("playing") else (4.0 if np_bin else 5.0)
                    if force_media or (now - last_media_poll) >= poll_gap:
                        last_media_poll = now
                        cur_state, art_tmp = _poll_fallback_media(now)
                        if art_tmp is not _ART_UNCHANGED:
                            pending_art = art_tmp

                vol, muted = _read_volume(now, force_media)
                out_state = dict(cur_state)
                if vol is not None:
                    out_state["volume"] = vol
                if muted is not None:
                    out_state["muted"] = muted
                if host_label:
                    out_state["host"] = host_label

                pos_diff = abs(out_state.get("position", 0) - last_sent.get("position", 0))
                meta_changed = any(
                    out_state.get(k) != last_sent.get(k)
                    for k in ("title", "artist", "source", "playing", "muted", "volume", "duration")
                )
                if not last_sent or meta_changed or pos_diff > 2 or (now - last_pos_sync) >= 4.0:
                    ws.send_text(json.dumps(out_state, separators=(",", ":")))
                    if not last_sent or meta_changed:
                        log(
                            f"[sync] {'PLAYING' if out_state['playing'] else 'PAUSED'} | {out_state['source']} | "
                            f"{out_state['title'] or '(none)'} - {out_state['artist']} | "
                            f"vol={out_state.get('volume', -1)}% muted={out_state.get('muted', False)}"
                        )
                    last_sent = dict(out_state)
                    last_pos_sync = now

                if pending_art is not _ART_UNCHANGED:
                    art_bytes = pending_art
                    pending_art = _ART_UNCHANGED
                    rgb565 = _macos_sips_to_rgb565(art_bytes) if art_bytes else b""
                    if rgb565 is not None:
                        art_hash = hashlib.sha1(rgb565).digest() if rgb565 else b""
                        if art_hash != last_art_hash:
                            ws.send_binary(rgb565)
                            log(f"[art] {'Sent 84x84 RGB565 (' + str(len(rgb565)) + ' B)' if rgb565 else 'Cleared artwork'}")
                            last_art_hash = art_hash

                wait_s = 1.0 if out_state.get("playing") else 2.5
                if fast_wake_at:
                    wait_s = min(wait_s, max(0.02, fast_wake_at[0] - time.monotonic()))

                rlist: List[Any] = [ws]
                mc_fd = mc_proc.stdout if (mc_proc is not None and mc_proc.stdout is not None) else None
                if mc_fd is not None:
                    rlist.append(mc_fd)

                if ws.has_buffered():
                    ready = [ws]
                else:
                    ready, _, _ = select.select(rlist, [], [], wait_s)

                if ws in ready:
                    op, payload = ws.recv_frame(timeout=2.0)
                    if op == 0xA:
                        last_pong = time.monotonic()
                    elif op == 0x1 and b'"action"' in payload:
                        t_now = time.monotonic()
                        fast_wake_at = [t_now + 0.08, t_now + 0.30]

                if mc_fd is not None and mc_fd in ready:
                    try:
                        chunk = os.read(mc_fd.fileno(), 65536)
                    except BlockingIOError:
                        chunk = None
                    if chunk == b"":
                        _terminate_child(mc_proc)
                        mc_proc = None
                    elif chunk:
                        mc_buf.extend(chunk)
                        while b"\n" in mc_buf:
                            raw_line, _, rest = mc_buf.partition(b"\n")
                            mc_buf = bytearray(rest)
                            line_s = raw_line.decode("utf-8", errors="replace").strip()
                            if not line_s:
                                continue
                            parsed, art_tmp, art_key, art_loaded = _parse_media_control_json(
                                line_s, art_key, art_loaded
                            )
                            if args.debug and parsed is not None:
                                log(f"[dbg] id={parsed['_combined_id']!r} -> src={parsed['source']} raw=({parsed['_raw_pos_s']:.1f}/{parsed['_raw_dur_s']:.1f})")
                            mc_state = parsed
                            if art_tmp is not _ART_UNCHANGED:
                                pending_art = art_tmp
        finally:
            _terminate_child(mc_proc)
            mc_proc = None
            ws.close()

    try:
        while not stop_flag:
            ble_ok = True if args.no_ble_gate else _is_ble_connected(args.ble_name)
            if not ble_ok:
                if last_phase != "wait_ble":
                    log(f"[standby] Waiting for Bluetooth '{args.ble_name}' (idle poll {max_idle_s:.0f}s)...")
                    last_phase = "wait_ble"
                time.sleep(poll_s)
                poll_s = _next_backoff(poll_s, max_idle_s)
                continue

            if not _tcp_probe(args.host or "", args.port, timeout=0.6):
                if last_phase != "wait_wifi":
                    prefix = "BLE active; waiting" if not args.no_ble_gate else "Waiting"
                    log(f"[standby] {prefix} for ws://{args.host}:{args.port}/ws/media ...")
                    last_phase = "wait_wifi"
                time.sleep(poll_s)
                poll_s = _next_backoff(poll_s, max_idle_s)
                continue

            poll_s = 3.0
            last_phase = "active"
            try:
                _run_active_session()
            except Exception as exc:
                log(f"[standby] Disconnected ({exc})")
            last_phase = ""
            if not stop_flag:
                time.sleep(1.5)
    except (KeyboardInterrupt, SystemExit):
        pass
    finally:
        _terminate_child(mc_proc)
        if not args.quiet:
            print("\nStopped.")


# ---- Windows Two-Stage Standby Supervisor + Lazy Async Worker ----------------------------
def _run_windows_supervisor(args: _Args) -> None:
    stop_flag = False
    active_child: Optional[subprocess.Popen[Any]] = None

    def _on_term(_signum: int, _frame: Any) -> None:
        nonlocal stop_flag
        stop_flag = True
        _terminate_child(active_child)
        raise SystemExit(0)

    if hasattr(signal, "SIGTERM"):
        signal.signal(signal.SIGTERM, _on_term)

    def log(msg: str) -> None:
        if not args.quiet:
            print(msg, flush=True)

    poll_s = 3.0
    max_idle_s = max(2.0, float(args.idle_poll))
    last_phase = ""

    try:
        while not stop_flag:
            ble_ok = True if args.no_ble_gate else _is_ble_connected(args.ble_name)
            if not ble_ok:
                if last_phase != "wait_ble":
                    log(f"[standby] Waiting for Bluetooth '{args.ble_name}' (idle poll {max_idle_s:.0f}s)...")
                    last_phase = "wait_ble"
                _trim_working_set()
                time.sleep(poll_s)
                poll_s = _next_backoff(poll_s, max_idle_s)
                continue

            if not _tcp_probe(args.host or "", args.port, timeout=0.6):
                if last_phase != "wait_wifi":
                    prefix = "BLE active; waiting" if not args.no_ble_gate else "Waiting"
                    log(f"[standby] {prefix} for ws://{args.host}:{args.port}/ws/media ...")
                    last_phase = "wait_wifi"
                _trim_working_set()
                time.sleep(poll_s)
                poll_s = _next_backoff(poll_s, max_idle_s)
                continue

            poll_s = 3.0
            last_phase = "active"
            cmd = [
                sys.executable, "-u", os.path.abspath(__file__),
                args.host or "", "--port", str(args.port), "--interval", str(args.interval),
                "--ble-name", args.ble_name, "--worker",
            ]
            if args.no_ble_gate:
                cmd.append("--no-ble-gate")
            if args.quiet:
                cmd.append("--quiet")
            if args.debug:
                cmd.append("--debug")

            log("[active] Controller connected -> starting sync worker.")
            active_child = subprocess.Popen(cmd)
            _bind_child_to_kill_job(active_child)
            _trim_working_set()

            while active_child.poll() is None and not stop_flag:
                try:
                    active_child.wait(timeout=1.0)
                except subprocess.TimeoutExpired:
                    pass

            _terminate_child(active_child)
            rc = active_child.returncode
            active_child = None

            if stop_flag:
                break

            log(f"[standby] Worker exited (code={rc}) -> reclaiming RAM.")
            last_phase = ""
            _trim_working_set()
            time.sleep(1.5)
    except (KeyboardInterrupt, SystemExit):
        pass
    finally:
        _terminate_child(active_child)
        if not args.quiet:
            print("\nStopped.")


def _run_windows_worker(args: _Args) -> int:
    if sys.platform == "win32":
        sys.coinit_flags = 0  # COINIT_MULTITHREADED (MTA) for pycaw + WinRT coexistence

    import asyncio
    import datetime
    import hashlib
    import io
    import json
    import struct

    try:
        from PIL import Image, ImageOps
        has_pil = True
    except ImportError:
        Image = None  # type: ignore
        ImageOps = None  # type: ignore
        has_pil = False

    def pil_to_rgb565(raw: bytes) -> Optional[bytes]:
        if not has_pil or not raw:
            return None
        try:
            resample = Image.Resampling.LANCZOS if hasattr(Image, "Resampling") else Image.LANCZOS
            with Image.open(io.BytesIO(raw)) as img:
                src_rgba = img.convert("RGBA")
            with Image.new("RGBA", src_rgba.size, (*ART_BG_RGB, 255)) as canvas:
                composited = Image.alpha_composite(canvas, src_rgba).convert("RGB")
            fitted = ImageOps.fit(composited, (ART_W, ART_H), method=resample)
            raw_rgb = fitted.tobytes()
            out = bytearray(ART_W * ART_H * 2)
            j = 0
            for i in range(0, len(raw_rgb), 3):
                val = ((raw_rgb[i] & 0xF8) << 8) | ((raw_rgb[i + 1] & 0xFC) << 3) | (raw_rgb[i + 2] >> 3)
                out[j] = val & 0xFF
                out[j + 1] = (val >> 8) & 0xFF
                j += 2
            return bytes(out)
        except Exception:
            return None

    class _AsyncWebSocket:
        def __init__(self, reader: asyncio.StreamReader, writer: asyncio.StreamWriter) -> None:
            self._r = reader
            self._w = writer

        @classmethod
        async def connect(cls, host: str, port: int, path: str = "/ws/media") -> "_AsyncWebSocket":
            reader, writer = await asyncio.wait_for(asyncio.open_connection(host, port), timeout=5.0)
            sock = writer.get_extra_info("socket")
            if sock is not None:
                try:
                    sock.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
                except OSError:
                    pass
            try:
                req, expected = _ws_build_handshake(host, port, path)
                writer.write(req)
                await writer.drain()
                hdr = await asyncio.wait_for(reader.readuntil(b"\r\n\r\n"), timeout=5.0)
                _ws_verify_handshake(hdr[:-4], expected)
            except Exception:
                writer.close()
                raise
            return cls(reader, writer)

        async def recv_frame(self) -> Tuple[int, bytes]:
            h = await self._r.readexactly(2)
            opcode = h[0] & 0x0F
            masked = (h[1] & 0x80) != 0
            length = h[1] & 0x7F
            if length == 126:
                length = struct.unpack("!H", await self._r.readexactly(2))[0]
            elif length == 127:
                length = struct.unpack("!Q", await self._r.readexactly(8))[0]
            mask = await self._r.readexactly(4) if masked else b""
            payload = await self._r.readexactly(length) if length > 0 else b""
            if masked:
                payload = _ws_unmask(payload, mask)
            if opcode == 0x9:
                await self._send_raw(_ws_pack_frame(0xA, payload))
            elif opcode == 0x8:
                raise ConnectionError("WebSocket CLOSE received")
            return opcode, payload

        async def _send_raw(self, data: bytes) -> None:
            self._w.write(data)
            await self._w.drain()

        async def send_text(self, text: str) -> None:
            await self._send_raw(_ws_pack_frame(0x1, text.encode("utf-8")))

        async def send_binary(self, data: bytes) -> None:
            await self._send_raw(_ws_pack_frame(0x2, data))

        async def send_ping(self, payload: bytes = b"") -> None:
            await self._send_raw(_ws_pack_frame(0x9, payload))

        async def close(self) -> None:
            try:
                self._w.write(_ws_pack_frame(0x8, b""))
                await self._w.drain()
            except Exception:
                pass
            try:
                self._w.close()
            except Exception:
                pass

    class WindowsProvider:
        def __init__(self) -> None:
            self._smtc = None
            self._vol = None
            self._wmc = None
            self._data_reader_cls = None
            self._init_error: Optional[str] = None
            self._loop: Optional[asyncio.AbstractEventLoop] = None
            self._wake: Optional[asyncio.Event] = None
            self._tok_sessions = None
            self._tok_current = None
            self._ev_session = None
            self._tok_pb = None
            self._tok_props = None
            self._rebind_session = False
            self._last_playing_app_id: str = ""
            self._timeline = _TimelineTracker()
            self._art_key: Optional[Tuple[str, str, str]] = None
            self._art_retry_done = False
            self._init_backends()

        def _refresh_volume(self) -> None:
            from pycaw.pycaw import AudioUtilities  # type: ignore
            self._vol = AudioUtilities.GetSpeakers().EndpointVolume

        def _init_backends(self) -> None:
            try:
                self._refresh_volume()
            except Exception as exc:
                if not args.quiet:
                    print(f"[warn] pycaw volume unavailable ({exc}); install: pip install pycaw comtypes")

            try:
                import winrt.windows.media.control as wmc  # type: ignore
                from winrt.windows.storage.streams import DataReader  # type: ignore
                self._wmc = wmc
                self._data_reader_cls = DataReader
            except ImportError:
                try:
                    import winsdk.windows.media.control as wmc  # type: ignore
                    from winsdk.windows.storage.streams import DataReader  # type: ignore
                    self._wmc = wmc
                    self._data_reader_cls = DataReader
                except ImportError:
                    self._wmc = None
                    self._init_error = "Install winrt-Windows.Media.Control winrt-Windows.Storage.Streams"

        def _signal_wake(self, invalidate_art: bool = False, rebind: bool = False) -> None:
            if invalidate_art:
                self._art_key = None
                self._art_retry_done = False
            if rebind:
                self._rebind_session = True
            if self._loop is not None and self._wake is not None:
                try:
                    self._loop.call_soon_threadsafe(self._wake.set)
                except RuntimeError:
                    pass

        def _detach_session_events(self) -> None:
            if self._ev_session is not None:
                for method, tok in (
                    ("remove_playback_info_changed", self._tok_pb),
                    ("remove_media_properties_changed", self._tok_props),
                ):
                    if tok is not None:
                        try:
                            getattr(self._ev_session, method)(tok)
                        except Exception:
                            pass
            self._ev_session = None
            self._tok_pb = None
            self._tok_props = None

        def _attach_session_events(self, session: Any) -> None:
            cur_id = getattr(self._ev_session, "source_app_user_model_id", None) if self._ev_session else None
            new_id = getattr(session, "source_app_user_model_id", None) if session else None
            same_app = (session is self._ev_session) or (
                session is not None and self._ev_session is not None and cur_id == new_id
            )
            if same_app and not self._rebind_session:
                return
            self._rebind_session = False
            self._detach_session_events()
            if session is None or self._loop is None:
                return
            try:
                self._tok_pb = session.add_playback_info_changed(lambda _s, _a: self._signal_wake(False, False))
                self._tok_props = session.add_media_properties_changed(lambda _s, _a: self._signal_wake(True, False))
                self._ev_session = session
            except Exception:
                self._detach_session_events()

        def close(self) -> None:
            self._detach_session_events()
            if self._smtc is not None:
                for method, tok in (
                    ("remove_sessions_changed", self._tok_sessions),
                    ("remove_current_session_changed", self._tok_current),
                ):
                    if tok is not None:
                        try:
                            getattr(self._smtc, method)(tok)
                        except Exception:
                            pass
            self._tok_sessions = None
            self._tok_current = None
            self._loop = None
            self._wake = None

        async def _ensure_smtc(self, loop: asyncio.AbstractEventLoop, wake: asyncio.Event) -> None:
            self._loop = loop
            self._wake = wake
            if self._smtc is None:
                self._smtc = await self._wmc.GlobalSystemMediaTransportControlsSessionManager.request_async()
                try:
                    self._tok_sessions = self._smtc.add_sessions_changed(lambda _s, _a: self._signal_wake(False, True))
                    self._tok_current = self._smtc.add_current_session_changed(lambda _s, _a: self._signal_wake(True, True))
                except Exception:
                    pass

        def _pick_session(self) -> Any:
            playing_enum = getattr(self._wmc.GlobalSystemMediaTransportControlsSessionPlaybackStatus, "PLAYING", 4)
            cur = self._smtc.get_current_session()
            if cur is not None:
                try:
                    if cur.get_playback_info().playback_status == playing_enum:
                        return cur
                except Exception:
                    pass
            sessions = list(self._smtc.get_sessions() or [])
            for s in sessions:
                try:
                    if s.get_playback_info().playback_status == playing_enum:
                        return s
                except Exception:
                    pass
            if self._last_playing_app_id:
                for s in sessions:
                    try:
                        if (s.source_app_user_model_id or "") == self._last_playing_app_id:
                            return s
                    except Exception:
                        pass
            return cur if cur is not None else (sessions[0] if sessions else None)

        async def _read_thumbnail(self, thumb_ref: Any) -> Optional[bytes]:
            if self._data_reader_cls is None:
                return None
            stream = None
            reader = None
            try:
                stream = await thumb_ref.open_read_async()
                size = int(stream.size)
                if size <= 0 or size > 4_000_000:
                    return None
                reader = self._data_reader_cls(stream)
                loaded = await reader.load_async(size)
                if loaded <= 0:
                    return None
                data = bytearray(loaded)
                reader.read_bytes(data)
                return bytes(data)
            except Exception:
                return None
            finally:
                for obj in (reader, stream):
                    if obj is not None:
                        close_fn = getattr(obj, "close", None)
                        if callable(close_fn):
                            try:
                                close_fn()
                            except Exception:
                                pass

        async def poll(self, loop: asyncio.AbstractEventLoop, wake: asyncio.Event) -> Tuple[Dict[str, Any], Any]:
            if self._wmc is None:
                raise RuntimeError(self._init_error or "Windows SMTC module unavailable")

            await self._ensure_smtc(loop, wake)

            state: Dict[str, Any] = {
                "title": "", "artist": "", "source": "none",
                "playing": False, "position": 0, "duration": 0,
            }
            art_out: Any = _ART_UNCHANGED

            if self._vol is not None:
                for attempt in range(2):
                    try:
                        state["volume"] = int(round(self._vol.GetMasterVolumeLevelScalar() * 100.0))
                        state["muted"] = bool(self._vol.GetMute())
                        break
                    except Exception:
                        if attempt == 0:
                            try:
                                self._refresh_volume()
                            except Exception:
                                break

            session = self._pick_session()
            self._attach_session_events(session)

            if session is None:
                self._timeline.reset()
                if self._art_key is not None:
                    self._art_key = None
                    art_out = None
                return state, art_out

            app_id = session.source_app_user_model_id or ""
            pb = session.get_playback_info()
            playing_enum = getattr(self._wmc.GlobalSystemMediaTransportControlsSessionPlaybackStatus, "PLAYING", 4)
            state["playing"] = (pb.playback_status == playing_enum)
            if state["playing"]:
                self._last_playing_app_id = app_id

            props = await session.try_get_media_properties_async()
            if props is not None:
                state["title"] = props.title or ""
                state["artist"] = props.artist or ""
                state["source"] = _classify_source(app_id, state["title"])

            key = (app_id, state["title"], state["artist"])
            tl = session.get_timeline_properties()
            if tl is not None:
                dur_f = (tl.end_time - tl.start_time).total_seconds()
                pos_f = (tl.position - tl.start_time).total_seconds()
                last_upd = getattr(tl, "last_updated_time", None)
                upd_utc_s: Optional[float] = None
                if last_upd is not None and getattr(last_upd, "year", 0) > 2000:
                    try:
                        upd_utc_s = last_upd.timestamp()
                    except Exception:
                        upd_utc_s = None
                pos_s, dur_s = self._timeline.update(key, state["playing"], pos_f, dur_f, upd_utc_s)
                state["position"] = pos_s
                state["duration"] = dur_s
                if args.debug and not args.quiet:
                    print(
                        f"[dbg] app={app_id!r} play={state['playing']} raw=({pos_f:.1f}/{dur_f:.1f}) -> out=({pos_s}/{dur_s})",
                        flush=True,
                    )
            else:
                pos_s, dur_s = self._timeline.update(key, state["playing"], 0.0, 0.0, None)
                state["position"] = pos_s
                state["duration"] = dur_s

            if props is not None:
                need_art = (key != self._art_key) or (self._art_retry_done is False and props.thumbnail is not None)
                if has_pil and need_art:
                    self._art_key = key
                    if props.thumbnail is not None:
                        try:
                            art_out = await asyncio.wait_for(self._read_thumbnail(props.thumbnail), timeout=2.0)
                        except Exception:
                            art_out = None
                        self._art_retry_done = True
                    else:
                        art_out = None
                        self._art_retry_done = False

            return state, art_out

    async def run_worker() -> int:
        provider = WindowsProvider()
        loop = asyncio.get_running_loop()
        wake = asyncio.Event()
        followup_task: Optional[asyncio.Task[Any]] = None
        ws: Optional[_AsyncWebSocket] = None

        try:
            if not args.quiet:
                print(f"Connecting to ws://{args.host}:{args.port}/ws/media ...", flush=True)
            ws = await _AsyncWebSocket.connect(args.host or "", args.port, "/ws/media")
            if not args.quiet:
                print("Connected! Syncing live media state.", flush=True)

            last_sent: Dict[str, Any] = {}
            host_label = _local_host_label()
            last_pos_sync = 0.0
            last_art_hash = b""
            last_ble_check = time.monotonic()
            last_ping = time.monotonic()
            last_pong = time.monotonic()

            async def _delayed_wake() -> None:
                await asyncio.sleep(0.30)
                wake.set()

            async def rx_loop() -> None:
                nonlocal followup_task, last_pong
                assert ws is not None
                while True:
                    op, payload = await ws.recv_frame()
                    if op == 0xA:
                        last_pong = time.monotonic()
                    elif op == 0x1 and b'"action"' in payload:
                        await asyncio.sleep(0.08)
                        wake.set()
                        if followup_task is not None and not followup_task.done():
                            followup_task.cancel()
                        followup_task = asyncio.create_task(_delayed_wake())

            rx_task = asyncio.create_task(rx_loop())
            try:
                while True:
                    if rx_task.done():
                        break

                    now = time.monotonic()
                    if not args.no_ble_gate and (now - last_ble_check) >= 3.0:
                        last_ble_check = now
                        if not _is_ble_connected(args.ble_name):
                            if not args.quiet:
                                print("[worker] Bluetooth link dropped -> exiting to standby.", flush=True)
                            break

                    if (now - last_ping) >= 8.0:
                        await ws.send_ping(b"dmc")
                        last_ping = now
                    if (now - last_pong) > 16.0:
                        raise ConnectionError("WebSocket ping timeout")

                    state, art_raw = await provider.poll(loop, wake)
                    if host_label:
                        state["host"] = host_label

                    pos_diff = abs(state.get("position", 0) - last_sent.get("position", 0))
                    meta_changed = any(
                        state.get(k) != last_sent.get(k)
                        for k in ("title", "artist", "source", "playing", "muted", "volume", "duration")
                    )
                    if not last_sent or meta_changed or pos_diff > 2 or (now - last_pos_sync) >= 4.0:
                        await ws.send_text(json.dumps(state, separators=(",", ":")))
                        if not last_sent or meta_changed:
                            if not args.quiet:
                                print(
                                    f"[sync] {'PLAYING' if state['playing'] else 'PAUSED'} | {state['source']} | "
                                    f"{state['title'] or '(none)'} - {state['artist']} | "
                                    f"vol={state.get('volume', -1)}% muted={state.get('muted', False)}",
                                    flush=True,
                                )
                        last_sent = dict(state)
                        last_pos_sync = now

                    if has_pil and art_raw is not _ART_UNCHANGED:
                        rgb565 = pil_to_rgb565(art_raw) if art_raw else b""
                        if rgb565 is not None:
                            art_hash = hashlib.sha1(rgb565).digest() if rgb565 else b""
                            if art_hash != last_art_hash:
                                await ws.send_binary(rgb565)
                                if not args.quiet:
                                    msg = f"Sent 84x84 RGB565 ({len(rgb565)} B)" if rgb565 else "Cleared artwork"
                                    print(f"[art] {msg}", flush=True)
                                last_art_hash = art_hash

                    wait_s = args.interval if state.get("playing") else max(args.interval * 2.5, 2.5)
                    wake.clear()
                    try:
                        await asyncio.wait_for(wake.wait(), timeout=wait_s)
                    except asyncio.TimeoutError:
                        pass
            finally:
                rx_task.cancel()
                if followup_task is not None and not followup_task.done():
                    followup_task.cancel()
        except Exception as exc:
            if not args.quiet:
                print(f"[worker] Disconnected ({exc})", flush=True)
            return 2
        finally:
            if ws is not None:
                await ws.close()
            provider.close()
        return 0

    try:
        return asyncio.run(run_worker())
    except KeyboardInterrupt:
        return 0


def main() -> None:
    args = _parse_args(sys.argv[1:])

    if args.check_ble:
        sys.exit(_print_ble_diagnostics(args.ble_name))

    if not args.host:
        print(f"error: host is required unless --check-ble is specified\n{_USAGE}", file=sys.stderr)
        sys.exit(2)

    if sys.platform == "darwin":
        _run_macos_agent(args)
        return

    if sys.platform == "win32":
        if args.worker:
            sys.exit(_run_windows_worker(args))
        _run_windows_supervisor(args)
        return

    print(f"Unsupported OS: {sys.platform} (supports Windows and macOS)", file=sys.stderr)
    sys.exit(1)


if __name__ == "__main__":
    main()
