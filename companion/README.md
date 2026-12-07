# Host Companion & Sync Protocol

The ESP32 controller exposes a **WebSocket** (`ws://<ip>/ws/media`), **REST** endpoints (`POST /api/media`, `POST /api/artwork`, `GET /api/status`, `GET/POST /api/wifi`, `POST /api/wifi/connect`, `POST /api/wifi/delete`, `POST /api/ota`) on port `80`, and a **UDP auto-discovery responder** (`DMC_DISCOVER_V1`) on port **`42100`**.

---

## Companion Options (Native Compiled vs Python)

All companions share the same CLI flags, BLE auto-gating (`"Desk Media Ctrl"`), built-in zero-dependency RFC6455 WebSocket client, monotonic `TimelineTracker` (immune to stale pause/resume timestamps), Safari/Chrome/Spotify source classification, `84×84` RGB565 album art conversion, and automatic `"host"` reporting so the controller's Page 2 Bluetooth switcher labels each slot with your computer's hostname.

The native Windows and macOS binaries also broadcast `DMC_DISCOVER_V1` across active LAN subnets (port `42100`), automatically locating the controller whenever you switch Wi-Fi networks with no hardcoded IP required.

| Companion | Standby RAM | Active RAM | Dependencies / Notes |
| :--- | :--- | :--- | :--- |
| **Native Windows (Rust)**<br>[windows/src/main.rs](windows/src/main.rs) | **0.1–0.9 MB** *(Task Mgr)*<br>**0.19 MB** WS / **1.33 MB** Priv *(psapi)* | **2.1 MB** *(Task Mgr)*<br>**2.91 MB** Priv *(psapi)*, `0.0–0.2%` CPU | Single `~375 KB` (`383,488 B`) `.exe`; multi-NIC UDP discovery + `WinRT SMTC` + `WASAPI` + `WIC` + `SetupAPI`. Zero Python / pip runtime. |
| **Native macOS (Obj-C/C)**<br>[macos/desk_media_sync.m](macos/desk_media_sync.m) | **5.6 MB** *(Activity Monitor)*<br>`0.0–0.1%` CPU | **7.4 MB** *(Activity Monitor)*<br>`0.1–0.2%` CPU | Compile with Apple `clang` via [macos/build.sh](macos/build.sh); `getifaddrs` UDP discovery + `CoreAudio` + `ImageIO`/`CoreGraphics`. Best with `brew install media-control`. |
| **Python Fallback**<br>[media_sync_agent.py](media_sync_agent.py) | `0.51 MB` WS (Win) / `16.5 MB` (Mac) | `49.1 MB` WS / `27.1 MB` Private (Win)<br>`22.8 MB` (Mac) | Zero `pip` packages on macOS; requires `pillow pycaw comtypes winrt-*` on Windows. Expects explicit `<ESP32_IP>`. |

---

## Setup & Running — Native Compiled Companions (Recommended)

### Windows 10 / 11 (Rust Native `.exe`)

Requires Rust GNU toolchain (`stable-x86_64-pc-windows-gnu` — self-contained linker, no Visual Studio Build Tools needed):

```powershell
# Run unit tests (14 tests) and build standalone release binary (~375 KB)
cargo test --manifest-path companion/windows/Cargo.toml --target x86_64-pc-windows-gnu
cargo build --release --manifest-path companion/windows/Cargo.toml --target x86_64-pc-windows-gnu

# Verify Bluetooth HID visibility
.\companion\windows\target\x86_64-pc-windows-gnu\release\desk_media_sync.exe --check-ble

# Run companion (UDP auto-discovery — omit IP, or pass <ESP32_IP> as primary hint)
.\companion\windows\target\x86_64-pc-windows-gnu\release\desk_media_sync.exe
```

### macOS (Native Objective-C/C Binary)

Requires only Xcode Command Line Tools (`clang`) — optionally install `media-control` for instant event-driven Now Playing + browser/Spotify artwork:

```bash
# Optional (recommended for 0%-polling Now Playing + Safari/WebApp artwork):
brew install media-control

# Compile standalone binary
chmod +x companion/macos/build.sh && ./companion/macos/build.sh

# Pair "Desk Media Ctrl" in System Settings -> Bluetooth, then verify:
./companion/macos/desk_media_sync --check-ble

# Run companion (UDP auto-discovery — omit IP, or pass <ESP32_IP> as primary hint)
./companion/macos/desk_media_sync
```

> **Note on macOS permissions:** Without `media-control`, the built-in `osascript` fallback prompts once for **Automation** permission in *System Settings → Privacy & Security → Automation*. If `--check-ble` does not match on your macOS version, pass `--no-ble-gate`.

---

## Auto-Start on Login (Recommended for Daily Use)

Both platforms include ready-to-use install/uninstall scripts that run the companion silently in the background (`--quiet`) using UDP auto-discovery so it survives reboots and Wi-Fi switches automatically.

### Windows Auto-Start (`install_autostart.ps1`)

One-command install (after building the release binary):

```powershell
powershell -ExecutionPolicy Bypass -File .\companion\windows\install_autostart.ps1
```

Optional flags:
- `-HostAddress <ESP32_IP>` — try a specific IP first before falling back to UDP discovery
- `-BinaryPath <path>` — specify a custom `desk_media_sync.exe` location
- `-NoStart` — write the startup entry without launching immediately

**What this configures:**
1. Copies `desk_media_sync.exe` to `%LOCALAPPDATA%\DeskMediaController\desk_media_sync.exe`.
2. Creates the current-user startup entry `HKCU:\Software\Microsoft\Windows\CurrentVersion\Run\DeskMediaControllerSync` pointing to:
   `C:\Windows\System32\conhost.exe --headless "<LocalAppData>\DeskMediaController\desk_media_sync.exe" --quiet`
   (uses Windows' built-in windowless `conhost.exe --headless` so no console window flashes on sign-in, with no Admin rights or VBScript needed).
3. Starts the process immediately in the background.

**Verify or toggle:**
- Check in **Task Manager → Startup apps** (or **Settings → Apps → Startup**) for `DeskMediaControllerSync`, or run:
  ```powershell
  Get-ItemPropertyValue HKCU:\Software\Microsoft\Windows\CurrentVersion\Run -Name DeskMediaControllerSync
  Get-Process -Name desk_media_sync
  ```

**Uninstall:**
```powershell
powershell -ExecutionPolicy Bypass -File .\companion\windows\uninstall_autostart.ps1
```

### macOS Auto-Start (`install_autostart.sh`)

One-command install:

```bash
chmod +x companion/macos/install_autostart.sh companion/macos/uninstall_autostart.sh
./companion/macos/install_autostart.sh
```

Optional argument: pass `[host]` (`./companion/macos/install_autostart.sh <ESP32_IP>`) to try a fixed IP before UDP discovery.

**What this configures:**
1. Compiles `desk_media_sync` if needed and copies it to `~/.local/bin/desk_media_sync`.
2. Creates `~/Library/LaunchAgents/com.deskmediacontroller.sync.plist` with `RunAtLoad=true`, `KeepAlive=true`, `ProcessType=Background`, `--quiet`, log output to `/tmp/desk_media_sync.log`, and `PATH` including `/opt/homebrew/bin:/usr/local/bin` so Homebrew `media-control` is found under `launchd`.
3. Loads the LaunchAgent immediately via `launchctl bootstrap` (with `launchctl load -w` fallback).

**Verify or inspect logs:**
```bash
launchctl list | grep com.deskmediacontroller.sync
cat /tmp/desk_media_sync.log
```

**Uninstall:**
```bash
./companion/macos/uninstall_autostart.sh
```

---

## Setup & Running — Python Fallback (`media_sync_agent.py`)

### Windows 10 / 11
```powershell
pip install pillow pycaw comtypes winrt-Windows.Media.Control winrt-Windows.Storage.Streams
python companion/media_sync_agent.py <ESP32_IP>
```

### macOS (Zero `pip` Packages Required)
```bash
python3 companion/media_sync_agent.py --check-ble
python3 companion/media_sync_agent.py <ESP32_IP>
```

---

## CLI Options

| Flag | Default | Description |
| :--- | :--- | :--- |
| `host` | *(optional auto-discovery in native binaries; required for Python fallback)* | ESP32 IP address or hostname; pass `auto` or omit on native Windows/macOS to use UDP `42100` discovery |
| `--port` | `80` | HTTP/WebSocket port |
| `--interval` | `1.0` | Active polling fallback interval in seconds (`min 2.5s` on macOS fallback when playing) |
| `--idle-poll` | `8.0` | Maximum standby sleep interval in seconds when controller is inactive |
| `--ble-name` | `"Desk Media Ctrl"` | Paired BLE device name checked before claiming `/ws/media` |
| `--no-ble-gate` | `false` | Skip the OS Bluetooth check and probe Wi-Fi directly |
| `--check-ble` | `false` | Print local BLE controller connection status and exit |
| `--quiet` | `false` | Suppress routine standby/sync console logs |
| `--debug` | `false` | Print raw session/bundle IDs and timeline inputs |

---

## Zero-Dependency Smoke Tests (`curl` / Python)

1. **Check device status & saved Wi-Fi networks:**
   ```bash
   curl http://<ESP32_IP>/api/status
   curl http://<ESP32_IP>/api/wifi
   ```
2. **Add, switch, or delete a Wi-Fi profile via REST:**
   ```bash
   curl -X POST http://<ESP32_IP>/api/wifi -H "Content-Type: application/json" -d '{"ssid":"MyWiFi","password":"secret"}'
   curl -X POST http://<ESP32_IP>/api/wifi/connect -H "Content-Type: application/json" -d '{"id":0}'
   curl -X POST http://<ESP32_IP>/api/wifi/delete -H "Content-Type: application/json" -d '{"id":1}'
   ```
3. **Push a live track & volume update:**
   ```bash
   curl -X POST http://<ESP32_IP>/api/media \
     -H "Content-Type: application/json" \
     -d '{"title":"Midnight City","artist":"M83","source":"spotify","playing":true,"muted":false,"volume":68,"position":42,"duration":243}'
   ```
4. **Upload OTA firmware safely over Wi-Fi:**
   ```bash
   curl -X POST http://<ESP32_IP>/api/ota --data-binary @build/desk_media_controller.bin
   ```
