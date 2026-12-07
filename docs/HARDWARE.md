# Hardware Specification — Desk Media Controller

## 1. MCU Board

- **Board:** ESP32-PICO-DevKitM-2
- **Module / SiP:** ESP32-PICO-MINI-02 (ESP32-PICO-V3-02)
- **Memory:** 8 MB internal Flash, 2 MB internal PSRAM
- **USB Bridge:** CP2102N (USB-to-UART; no native USB HID)
- **Wireless:** Wi-Fi 802.11 b/g/n + Bluetooth Classic / BLE 4.2

## 2. Display & Touch Module

- **Type:** 2.4" MCUFRIEND-style Arduino Uno TFT Shield
- **Controller IC:** ILI9341 (confirmed via register `0xD3 -> 00 00 93 41`)
- **Resolution:** 240x320 native (target orientation: **320x240 Landscape**)
- **Bus:** 8-bit 8080 parallel (write-only; `LCD_RD` tied to 3.3V)
- **Touch:** 4-wire resistive touchscreen multiplexed onto LCD pins (`XP=LCD_D0`, `YM=LCD_D1`, `XM=LCD_RS`, `YP=LCD_CS`)
- **Uno 10-bit Calibration Baseline (Portrait):** `TS_LEFT=116, TS_RT=904, TS_TOP=80, TS_BOT=903` (scale ~4x for 12-bit ESP32 ADC)
- **MicroSD:** Present on shield, currently unwired (internal 8 MB Flash used instead)

## 3. Verified Pinout Mapping

| Shield Pin | Signal | ESP32-PICO-DevKitM-2 | Notes |
| :--- | :--- | :--- | :--- |
| `5V` | Power | `5V` | Feeds shield's onboard 3.3V LDO & backlight |
| `GND` | Ground | `GND` | Common ground |
| `LCD_RD` | Read strobe | `3V3` | Tied HIGH (write-only) |
| `LCD_WR` | Write strobe | `GPIO4` | Bank 0–31 |
| `LCD_RS` | DC / Touch `XM` | `GPIO32` | **ADC1_CH4** (Wi-Fi safe) |
| `LCD_CS` | CS / Touch `YP` | `GPIO33` | **ADC1_CH5** (Wi-Fi safe) |
| `LCD_RST` | Hardware Reset | `GPIO20` | Active LOW |
| `LCD_D0` | Data 0 / Touch `XP` | `GPIO13` | Bidirectional |
| `LCD_D1` | Data 1 / Touch `YM` | `GPIO14` | Bidirectional |
| `LCD_D2` | Data 2 | `GPIO27` | Bank 0–31 |
| `LCD_D3` | Data 3 | `GPIO26` | Bank 0–31 |
| `LCD_D4` | Data 4 | `GPIO25` | Bank 0–31 |
| `LCD_D5` | Data 5 | `GPIO22` | Bank 0–31 |
| `LCD_D6` | Data 6 | `GPIO21` | Bank 0–31 |
| `LCD_D7` | Data 7 | `GPIO19` | Bank 0–31 |

## 4. Pin & Bus Constraints

- **DO NOT USE `GPIO7` or `GPIO8`** (connected to internal Flash/PSRAM).
- **DO NOT pull `GPIO12` HIGH at boot** (sets flash voltage to 1.8V and prevents boot).
- **Free input-only pins:** `GPIO34`–`GPIO39` (reserved for future rotary encoder/buttons; require external pull-ups).
- **Multiplexed Touch Requirement:** `GPIO32`, `GPIO33`, `GPIO13`, `GPIO14` are shared between the `esp_lcd` i80 bus and resistive touch ADC reads. Any touch sampling must acquire a bus mutex, switch pins for `adc_oneshot`, and restore GPIO/I2S output routing before the next display flush.
- **Solid Touch Wiring:** Keep the 4 multiplexed touch/LCD connections (`GPIO13`, `GPIO14`, `GPIO32`, `GPIO33`) mechanically solid (prefer soldered headers or tight sockets for a permanent enclosure) — high-impedance resistance leakage or intermittent contact between `XP` (`GPIO13`) and `YP` (`GPIO33`) causes phantom screen presses.
