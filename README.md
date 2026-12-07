# Desk Media Controller (v1.0.0)

A standalone **ESP32-PICO-V3-02 + 2.4" ILI9341 touchscreen** desk media controller built with native **ESP-IDF v5.5.6** (C, FreeRTOS, LVGL v9.5, NimBLE, and `esp_http_server`).

It controls **YouTube Music, Spotify, and system volume** over **BLE HID Consumer Control** across **Windows, macOS, iOS, and Android**, syncs live track metadata over Wi-Fi (desktop companions) or **Apple Media Service (AMS)** over BLE (iOS, zero app required), manages up to **4 Wi-Fi networks** with live switching, and supports safe **OTA firmware updates** with rollback protection.

---

## Key Features

- **Universal Multi-Host BLE HID Remote (4 Slots, NimBLE HOGP):**
  - Sends Consumer Control keys (`Play/Pause`, `Next`, `Previous`, `Vol +`, `Vol -`, `Mute`) over encrypted Just-Works bonded BLE (`0x03C0` Generic HID, keeping on-screen keyboards available on iOS & Android).
  - **Page 2 Bluetooth Manager (tap top-left `BLE` badge):** Up to **4 NVS-persisted host slots**, each with its own **Static Random MAC** so Windows, macOS, iPhone, and Android never hijack each other's connections. Supports instant host switching while connected, **`+ Pair`** (60 s Pairing Mode), 2-tap **`Del?`** Forget, and automatic GAP/companion hostname labeling.
- **Zero-App iOS Sync (Apple Media Service / AMS):**
  - Built-in AMS GATT client automatically discovers and subscribes to Apple Media Service on iPhone/iPad after BLE connection, showing live track title, artist, source theme, play/pause state, and `1 Hz` progress bar with zero iPhone app required.
  - When connected to a desktop host running the Wi-Fi companion, Wi-Fi `media_sync` automatically takes priority (bringing album art, system volume popups, and mute telemetry).
- **Honest Neutral Fallback Mode:**
  - When connected over BLE without Wi-Fi companion sync or iOS AMS (for example, Android or before companion startup), the UI displays neutral `▶ ⏸` controls so it never shows inverted Play/Pause or Mute state after host-side changes.
- **Multi-Wi-Fi Manager & Smart Auto-Hunt (Page 3, tap top-right `Wi-Fi` badge):**
  - Stores up to **4 saved 2.4 GHz Wi-Fi profiles** in NVS (`wifi_cfg`). Supports **1-tap live Wi-Fi switching** without rebooting, **2-tap `Del?`** forget, and **`+ Setup`** live toggle into Setup SoftAP (`DeskMediaCtrl-Setup` @ `192.168.4.1`).
  - Remembers each BLE slot's last-synced Wi-Fi profile, scans and switches to another saved network automatically if the active SSID is out of range, and hunts across visible saved networks if the active BLE desktop host switches Wi-Fi.
- **Zero-Config UDP Auto-Discovery & Live Media Sync:**
  - WebSocket (`/ws/media`) + REST (`/api/media`, `/api/artwork`) synchronize track title, artist, source color (Spotify green / YouTube Music red), progress bar, Play/Pause glyph, active Mute state, `🔊 XX%` volume popup, and 84×84 RGB565 rounded album art.
  - UDP discovery responder on **port `42100`** (`DMC_DISCOVER_V1`) lets the native Windows and macOS companions locate the controller automatically across Wi-Fi switches with no static IP needed.
- **Hardened Resistive Touch & Safe Wireless OTA:**
  - Multiplexed resistive touch uses ESP32 ADC1 eFuse linearization, boot sanity checks on NVS calibration (auto-restoring baseline bounds if corrupted), boot/corner release timeouts so a glitch cannot trap boot, and 2-hit press debounce.
  - Embedded web dashboard (`http://<ESP32_IP>/`) and `POST /api/ota` stream firmware into the inactive `ota_0`/`ota_1` slot (`OTA_WITH_SEQUENTIAL_WRITES`, `0xE9` image check, `CONFIG_BOOTLOADER_APP_ROLLBACK_ENABLE=y`) with automatic `VALID` confirmation after full init.
- **Low-Resource Companion Agents ([companion/README.md](companion/README.md)):**
  - **Native Windows Binary ([companion/windows/](companion/windows/src/main.rs)):** Self-contained `~375 KB` (`383,488 B`) Rust executable (`x86_64-pc-windows-gnu`, `windows` crate only) with multi-NIC UDP auto-discovery, WinRT SMTC, WASAPI volume/mute, WIC 84×84 RGB565 artwork scaling, and `SetupAPI` BLE gating (**0.1–0.9 MB** inactive / **~2.1–2.9 MB** private active, `0.0–0.2%` CPU). Includes one-command silent sign-in auto-start (`install_autostart.ps1`).
  - **Native macOS Binary ([companion/macos/desk_media_sync.m](companion/macos/desk_media_sync.m)):** Single-file Objective-C/C executable compiled with Apple `clang` (`getifaddrs` UDP auto-discovery, `IOKit` push notifications, `CoreAudio`, `ImageIO`/`CoreGraphics` artwork, and `media-control` with `osascript` fallback; **5.6 MB** standby / **7.4 MB** active, `0.0–0.2%` CPU). Includes LaunchAgent auto-start (`install_autostart.sh`).
  - **Python Fallback ([companion/media_sync_agent.py](companion/media_sync_agent.py)):** Zero-dependency RFC6455 script for quick manual testing across both OSes.

---

## Hardware & Wiring

- **MCU Board:** ESP32-PICO-DevKitM-2 (`ESP32-PICO-V3-02`, Dual Core 240 MHz, 8 MB embedded Boya Flash, 2 MB embedded PSRAM, CP2102N USB-UART)
- **Display:** 2.4" MCUFRIEND-style ILI9341 (`320×240` landscape, 8-bit 8080 parallel via I2S0 @ 10 MHz, `LCD_RD` tied to `3V3`)
- **Touch:** 4-wire resistive touchscreen multiplexed with `LCD_RS`, `LCD_CS`, `LCD_D0`, `LCD_D1`, linearized with ESP32 ADC1 eFuse calibration + 4-corner NVS calibration

| Signal | GPIO | Role / Notes |
| :--- | :--- | :--- |
| `LCD_WR` | `GPIO4` | 8080 write strobe |
| `LCD_RS` / Touch `XM` | `GPIO32` | Data/Command + `ADC1_CH4` (Wi-Fi safe) |
| `LCD_CS` / Touch `YP` | `GPIO33` | Active-LOW CS + `ADC1_CH5` (Wi-Fi safe) |
| `LCD_RST` | `GPIO20` | Hardware reset |
| `LCD_D0` / Touch `XP` | `GPIO13` | 8-bit data bit 0 / Touch `X+` |
| `LCD_D1` / Touch `YM` | `GPIO14` | 8-bit data bit 1 / Touch `Y-` |
| `LCD_D2..D7` | `GPIO27, 26, 25, 22, 21, 19` | 8-bit parallel data bits 2–7 |

See [docs/HARDWARE.md](docs/HARDWARE.md) for full hardware constraints (keeping `GPIO7`/`GPIO8` untouched, not pulling `GPIO12` high at boot, and keeping touch wiring mechanically solid).

---

## Architecture

```text
├── CMakeLists.txt                   # Top-level ESP-IDF project ("desk_media_controller" v1.0.0)
├── partitions.csv                   # 8 MB flash layout: nvs, otadata, phy_init, ota_0, ota_1, storage, coredump
├── sdkconfig.defaults               # PICO-V3-02, 8 MB Boya flash, 2 MB PSRAM, NimBLE, LVGL 9, tuned Wi-Fi buffers
├── docs/
│   └── HARDWARE.md                  # Verified DevKitM-2 pinout & touch multiplexing constraints
├── companion/
│   ├── windows/                     # Native Rust Windows companion + install_autostart.ps1 / uninstall_autostart.ps1
│   ├── macos/                       # Native Obj-C/C macOS companion + build.sh / install_autostart.sh / uninstall_autostart.sh
│   ├── media_sync_agent.py          # Low-resource Python fallback companion (Windows & macOS)
│   └── README.md                    # Companion build, UDP discovery, auto-start & CLI guide
├── components/
│   ├── bsp_board/                   # Kconfig pin map & thread-safe shared i80/touch bus mutex
│   ├── bsp_display/                 # esp_lcd_ili9341 i80 driver + GPIO/I2S0 pin restore callback
│   ├── bsp_touch/                   # ADC1 eFuse mV touch sampling, median filter & NVS calibration validation
│   ├── ui_lvgl/                     # LVGL v9.5 dark UI: Page 1 player, Page 2 BLE manager, Page 3 Wi-Fi manager
│   ├── ble_hid/                     # NimBLE HOGP Consumer Control, 4-slot Static MAC manager & ble_ams.c (iOS AMS)
│   ├── wifi_ota/                    # 4-profile Multi-Wi-Fi manager, Smart Auto-Hunt, Setup SoftAP, HTTP dashboard & OTA
│   └── media_sync/                  # /ws/media WebSocket, /api/media, /api/artwork, UDP 42100 discovery & 1 Hz ticker
└── main/
    ├── main.c                       # Boot diagnostics, PSRAM self-test, OTA rollback cancel & heartbeat
    ├── app_controller.c             # UI dispatch, priority routing (Wi-Fi > iOS AMS > Neutral BLE) & auto-hunt hooks
    └── touch_calibration.c          # Startup 4-corner resistive touchscreen calibration wizard with timeouts
```

**Verified v1.0.0 Resource & Runtime Footprint (4-Slot BLE + iOS AMS + Multi-Wi-Fi STA + LVGL + WebSocket + UDP Discovery active):**
- Firmware Image (`desk_media_controller.bin`): **1,587,920 B** (`0x183ad0` bytes; **39% free** in 2,560 KB OTA slot)
- Free Internal DRAM: **~44–45 KB** (`45,335 B` reported on `/api/status`)
- Free PSRAM: **~1.99 MB** (`1,986,400 B` free; 2× `25,600 B` LVGL render buffers + `14,112 B` album art buffer live in PSRAM)

---

## Build & Flash (ESP-IDF v5.5.x)

1. Activate your ESP-IDF v5.5 environment:
   ```powershell
   idf.py set-target esp32
   idf.py build
   idf.py -p COM10 flash
   ```
2. **Touchscreen Calibration (first boot or anytime):**
   - On the very first boot, tap the 4 corner targets to save calibration into NVS (`touch_cal`).
   - Hold anywhere on the screen (~400 ms) during power-on/reset to re-enter the calibration wizard.

---

## First-Time Usage

1. **Pair Bluetooth Hosts (Up to 4 Slots):**
   - On a fresh flash, the controller boots in **Pairing Mode** — pair your first Windows PC, Mac, iPhone, or Android device with **`Desk Media Ctrl`**.
   - To add another device later, tap the top-left **`BLE`** icon to open Page 2 and tap **`+ Pair`** (60 s window).
   - Tap **`BLE`** anytime to switch between all 4 slots or forget a slot (2-tap confirm). On iPhone/iPad, track title/artist/progress sync automatically over BLE via Apple Media Service (no iOS app needed).
2. **Connect Wi-Fi Networks (Up to 4 Saved 2.4 GHz Profiles):**
   - Connect to the controller's setup hotspot **`DeskMediaCtrl-Setup`** (or tap top-right **`Wi-Fi`** → **`+ Setup`** on Page 3 anytime) and open `http://192.168.4.1` (or `http://<ESP32_IP>/` once connected).
   - Enter a 2.4 GHz SSID & password and click **Save & Connect** — the controller switches live without rebooting and shows its IP on screen.
   - Use **Page 3 (`Wi-Fi`)** on the touchscreen to switch between saved networks with 1 tap or forget one with 2-tap confirm.
3. **Run or Auto-Start the Host Companion (Windows / macOS):**
   - Native binaries use **UDP `42100` auto-discovery**, so `[host]` is optional even when switching Wi-Fi networks:
     ```powershell
     # Windows: build, test run, or install silent sign-in auto-start
     cargo build --release --manifest-path companion/windows/Cargo.toml --target x86_64-pc-windows-gnu
     .\companion\windows\target\x86_64-pc-windows-gnu\release\desk_media_sync.exe
     powershell -ExecutionPolicy Bypass -File .\companion\windows\install_autostart.ps1
     ```
     ```bash
     # macOS: build, test run, or install LaunchAgent auto-start
     chmod +x companion/macos/build.sh companion/macos/install_autostart.sh && ./companion/macos/build.sh
     ./companion/macos/desk_media_sync
     ./companion/macos/install_autostart.sh
     ```
   - See [companion/README.md](companion/README.md) for full auto-start instructions, uninstall scripts, `media-control` setup, CLI flags, and Python fallback usage.
4. **Wireless OTA Updates:**
   - Open `http://<ESP32_IP>/` in your browser and upload `build/desk_media_controller.bin`, or run:
     ```bash
     curl -X POST http://<ESP32_IP>/api/ota --data-binary @build/desk_media_controller.bin
     ```
