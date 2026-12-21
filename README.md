<div align="center">

# ESP32 - APC UPS

**Unified ESP32-S3 USB HID-to-MQTT bridge for APC UPS units and Home Assistant — no NUT, no `apcupsd`, no host PC required.**

Plug an ESP32-S3 into your UPS via USB OTG, complete a one-time setup in the captive Wi-Fi portal, and all 28 UPS telemetry entities appear automatically in Home Assistant via MQTT discovery.

[![Release](https://img.shields.io/github/v/release/gabrielemur/ESP32-APC-UPS?style=flat-square&color=0077FF&label=Release)](https://github.com/gabrielemur/ESP32-APC-UPS/releases)
![ESP32-S3](https://img.shields.io/badge/MCU-ESP32--S3-091B3A?style=flat-square&logo=espressif&logoColor=white)
![ESP-IDF](https://img.shields.io/badge/ESP--IDF-v5.3%2B-0077FF?style=flat-square&logo=espressif&logoColor=white)
![Home Assistant](https://img.shields.io/badge/Home%20Assistant-MQTT%20Discovery-18BCF2?style=flat-square&logo=homeassistant&logoColor=white)
![USB HID](https://img.shields.io/badge/USB-HID%20Power%20Device%200x84-FF6A00?style=flat-square)

[Features](#features) · [Screenshots](#screenshots) · [Quick Start](#quick-start) · [Hardware & Wiring](#hardware--wiring) · [Firmware & OTA](#firmware--ota-updates) · [Configuration](#configuration) · [Home Assistant](#home-assistant-integration) · [Endpoints](#web-endpoints--diagnostics) · [Build](#building-from-source) · [Architecture](#architecture)

</div>

---

## Features

- **Single Unified Firmware**: one ESP32-S3 binary works across **N16R8**, **N8R8**, **SuperMini**, **DevKitC-1**, and **S3-Zero** boards; the Status LED pin and driver mode are configurable in the Web UI and stored in NVS.
- **Direct USB HID Host & Descriptor Parser**: communicates directly with the UPS over native USB OTG (`GPIO19` D- / `GPIO20` D+); the on-device parser (`hid_pdc` + `ups_map`) validates Usage Page `0x84` (Power Device Class), dynamically derives Feature report IDs, and runs in shadow mode on `/hid`.
- **Home Assistant Auto-Discovery**: publishes **28 sensor entities** automatically and re-publishes discovery once USB identity strings (`manufacturer` / `model`) arrive or after MQTT reconnects.
- **Resilient Wi-Fi & Non-Fatal MQTT**: boots into an open SoftAP (`APC-XXXX` with DNS hijack at `192.168.4.1`) when unconfigured or if the saved Wi-Fi cannot be reached at boot (`WIFI_MAX_RETRY = 10`, spaced by 2 s). An already-provisioned fallback portal with no connected client reboots after 5 minutes to retry the saved network; once joined, reconnects run indefinitely with `1s`–`60s` exponential backoff. Blank or invalid MQTT broker URLs disable MQTT safely without boot-looping.
- **Modern Web UI & Live Diagnostics**:
  - `/` — live **UPS Dashboard** with 60-minute in-memory history and inline SVG charts.
  - `/config` — Wi-Fi (with on-demand STA scan), MQTT & Telemetry, Device Identity, Status LED presets & live 3 s test, Advanced Options (`WiFi Power Save`), OTA Firmware Update, and Reboot / Factory Reset.
  - `/status` — live UPS telemetry, active firmware version & OTA slot (`ota_0` / `ota_1`, `pending verify`), connection state (IP, RSSI, MQTT, WiFi Power Save), and an 80-line serial log ring buffer (auto-updated via `/api/logs`).
  - `/api/metrics` & `/api/logs` — JSON endpoints for live metrics/60-min history and serial logs.
  - `/hid` — raw HID report descriptor, live reports, parsed field table, and shadow decode diff.
  - `/led` — read-only current LED status (`GET`) and runtime pin/color probe & safe GPIO sweep (`POST`).
- **A/B OTA Updates with Automatic Rollback**: dual OTA partitions (`ota_0` / `ota_1`) with `CONFIG_BOOTLOADER_APP_ROLLBACK_ENABLE=y`, 15-second post-boot health verification, and persistent NVS storage across updates.

---

## Screenshots

<div align="center">
<table>
  <tr>
    <th colspan="2" align="center">UPS Dashboard (<code>/</code>)</th>
  </tr>
  <tr>
    <td colspan="2" align="center">
      <img src="docs/images/dashboard.png" alt="UPS Dashboard" width="680">
    </td>
  </tr>
  <tr>
    <th align="center">Web Configuration UI (<code>/config</code>)</th>
    <th align="center">Live Status &amp; Serial Logs (<code>/status</code>)</th>
  </tr>
  <tr>
    <td align="center" valign="top">
      <img src="docs/images/web-ui.png" alt="Web Configuration UI" width="320">
    </td>
    <td align="center" valign="top">
      <img src="docs/images/status-page.png" alt="Live Status and Serial Logs" width="420">
    </td>
  </tr>
  <tr>
    <th colspan="2" align="center">Home Assistant MQTT Auto-Discovery</th>
  </tr>
  <tr>
    <td colspan="2" align="center">
      <img src="docs/images/home-assistant.png" alt="Home Assistant MQTT Entities" width="680">
    </td>
  </tr>
</table>
</div>

---

## Quick Start

1. Download **`esp-apc-<version>-factory.bin`** from [Releases](https://github.com/gabrielemur/ESP32-APC-UPS/releases) and flash it at offset `0x0` using `esptool` (see the [step-by-step `esptool` flashing guide](docs/flashing-esptool.md)).
2. On first boot (no saved Wi-Fi SSID in NVS), the board starts an open SoftAP named **`APC-XXXX`** (last two bytes of its MAC address).
3. Join `APC-XXXX` from a phone or PC — the captive portal opens automatically, or visit **`http://192.168.4.1/`**.
4. Configure your **Wi-Fi**, **MQTT Broker URL** (e.g., `mqtt://192.168.1.100`), optional **Device Identity**, and your board's **Status LED** preset, then click **Save & Reboot**.
5. Connect the UPS to the ESP32-S3 native USB OTG port (`GPIO19`/`GPIO20` with `5V` + `GND`). UPS entities appear automatically in Home Assistant.

---

## Hardware & Wiring

### Unified Single Build

- **Fixed USB OTG pins**: on all ESP32-S3 chips, native USB OTG is fixed to `GPIO19` (D-) and `GPIO20` (D+).
- **4 MB DIO flash layout**: [sdkconfig.defaults](sdkconfig.defaults) and [partitions.csv](partitions.csv) target a **4 MB** partition table ending at `0x3E0000`, so 4 MB, 8 MB (`N8R8`), and 16 MB (`N16R8`) boards run the exact same image without modification.
- **PSRAM disabled & protected**: PSRAM is kept disabled for compatibility with PSRAM-less boards (e.g., SuperMini, S3-Zero). At runtime, `led_status_pin_is_safe()` blocks Octal PSRAM/Flash pins (`GPIO33..37`) alongside strapping (`0, 3, 45, 46`), USB (`19, 20`), SPI flash (`26..32`), and UART0 (`43, 44`).
- **Runtime Status LED selection**: defaults to **WS2812 on `GPIO48`**, and can be changed in the Web UI (`/` -> **Status LED**) and saved in NVS.

### Compatible Boards

| Board | Flash / PSRAM | Default Status LED | Web UI Preset | Notes |
|---|---|---|---|---|
| **ESP32-S3 N16R8** | 16 MB / 8 MB Octal | `GPIO48` (WS2812) — or `GPIO38` on v1.1 | `GPIO 48` (default) or `GPIO 38` | Dual USB-C: flash via UART bridge (`WCH`/`SiLabs`), connect UPS to native USB (`0x303A`) |
| **ESP32-S3 SuperMini** | 4 MB / optional | `GPIO48` (WS2812) | `GPIO 48` (default) | Single USB-C; verify `5V` VBUS wiring to UPS |
| **ESP32-S3-DevKitC-1 (v1.0 / N8R8)** | 8 MB / 8 MB Octal | `GPIO48` (WS2812) | `GPIO 48` (default) | Same dual USB-C note as N16R8 |
| **ESP32-S3-DevKitC-1 (v1.1)** | 8 MB / 8 MB Octal | `GPIO38` (WS2812) | `GPIO 38` | Select `GPIO 38` preset in Web UI |
| **ESP32-S3-Zero** | 4 MB / 2 MB | `GPIO21` (WS2812) | `GPIO 21` | Select `GPIO 21` preset in Web UI |
| **ESP32-C3** | — | — | — | **Not supported** (no USB Host peripheral) |

### Supported UPS Models

- Any UPS implementing the **USB HID Power Device Class** (HID Usage Page `0x84`).
- Tested on **APC Back-UPS XS 1000M** (`051D:0002`) and **Smart-UPS C 1500** (`051D:0003`).
- Budget UPS units exposing a USB-to-serial bridge (e.g., Cypress `0665:5161` using Megatec/Q1 ASCII) are reported on `/hid` as `power device = no` and cleanly released.

### Wiring & Powering

| UPS USB Wire | ESP32-S3 Pin |
|---|---|
| D- (white) | `GPIO19` |
| D+ (green) | `GPIO20` |
| VCC (red) | `5V` |
| GND (black) | `GND` |

> [!IMPORTANT]
> **Powering the UPS USB Interface**: The APC UPS USB port is a **5V sink** and supplies no power. Power the ESP32-S3 externally (`5V` + `GND`) and route that same `5V` and `GND` to the UPS USB `VCC`/`GND` pins so the UPS USB interface enumerates.
>
> **Dual USB-C Boards (`N16R8` / `N8R8` / `DevKitC-1`)**:
> - **Flashing port**: connect your PC to the UART bridge port (`0x1A86` WCH or `0x10C4` Silicon Labs), typically labelled `USB` or `UART` depending on the board clone.
> - **UPS port**: connect the UPS to the native Espressif USB OTG port (`0x303A`, `GPIO19`/`GPIO20`). On boards with an input protection diode on the native USB-C port, bridge the `IN-OUT` / `USB-OTG` solder jumper or supply `5V` externally to the UPS `VCC` wire.

> [!NOTE]
> **10-Second Boot Delay**: Because `GPIO19`/`GPIO20` are shared between USB-Serial/JTAG and USB OTG Host, single-port boards lose their serial port 10 seconds after boot when USB Host initializes. Hold **BOOT** and tap **RESET** to enter ROM download mode at any time.

---

## Firmware & OTA Updates

### Release Files

| File | Contents | Flash Method | Target | When to Use |
|---|---|---|---|---|
| **`esp-apc-<version>-factory.bin`** | **Full merged image**: Bootloader (with OTA rollback) + Partition Table + `ota_data` + App | **USB** (`esptool.py`) | `0x0` | First-time installation, upgrading from a single-app or pre-rollback bootloader, or recovery if a board will not boot |
| **`esp-apc-<version>-ota.bin`** | **Application binary only** | **Network OTA** (Web UI `/` or `curl` to `/ota`) | Inactive OTA slot (`ota_0` / `ota_1`) | All subsequent firmware updates on an A/B board; preserves NVS settings (Wi-Fi, MQTT, identity, LED config) |
| **`SHA256SUMS.txt`** | SHA-256 digests | `sha256sum -c` | — | Verify integrity of downloaded `.bin` files |

> [!WARNING]
> - **Never upload `-factory.bin` to `/ota`**: the OTA endpoint expects an application-only binary (`-ota.bin`) and rejects `-factory.bin` (`Invalid image`).
> - **Flashing `-factory.bin` over USB overwrites NVS (`0x9000`)** because it writes a continuous image starting at `0x0`. After a USB `-factory.bin` flash, re-enter your settings via the `APC-XXXX` setup portal.

### Flash & Update Commands

Verify downloaded artifacts:

```bash
sha256sum -c SHA256SUMS.txt
```

First-time installation via USB (`-factory.bin`):

| OS | Find Serial Port | Flash at `0x0` |
|---|---|---|
| **Windows (PowerShell)** | `[System.IO.Ports.SerialPort]::GetPortNames()` | `python -m esptool --chip esp32s3 -p COM5 -b 460800 write_flash 0x0 .\esp-apc-<version>-factory.bin` |
| **macOS** | `ls /dev/cu.usb*` | `python3 -m esptool --chip esp32s3 -p /dev/cu.usbmodem1101 -b 460800 write_flash 0x0 esp-apc-<version>-factory.bin` |
| **Linux** | `ls /dev/ttyACM* /dev/ttyUSB*` | `python3 -m esptool --chip esp32s3 -p /dev/ttyACM0 -b 460800 write_flash 0x0 esp-apc-<version>-factory.bin` |

> [!TIP]
> New to `esptool` or hitting connection/driver issues? Follow the complete **[step-by-step `esptool` flashing guide](docs/flashing-esptool.md)** (installation, drivers, `erase_flash`, `BOOT` + `RESET`, and troubleshooting).

Network OTA update (`-ota.bin`):

- Open `http://<device-ip>/` -> **Firmware Update** -> select `esp-apc-<version>-ota.bin` -> **Upload & Flash**, or run:

```bash
curl -X POST --data-binary @esp-apc-<version>-ota.bin http://<device-ip>/ota
```

### Automatic Rollback & Health Verification

- **Bootloader Rollback (`CONFIG_BOOTLOADER_APP_ROLLBACK_ENABLE=y`)**: newly flashed OTA slots start in `ESP_OTA_IMG_PENDING_VERIFY` state (displayed on `/status` and `/`).
- **Immediate Failure Rollback**: if an already-provisioned board fails to join its saved Wi-Fi or start the HTTP server after an OTA update, it immediately reverts via `esp_ota_mark_app_invalid_rollback_and_reboot()`.
- **15-Second Stability Gate**: after normal startup, `app_main()` waits **15 seconds** and confirms the image with `esp_ota_mark_app_valid_cancel_rollback()` only if Wi-Fi and HTTP remain healthy; panics or watchdogs before confirmation automatically fall back to the previous slot on next reset.
- **OTA Wi-Fi Boost**: `/ota` temporarily raises Wi-Fi from `WIFI_PS_MIN_MODEM` to `WIFI_PS_NONE` during upload and uses `OTA_WITH_SEQUENTIAL_WRITES` for reliable transfers.

---

## Configuration

### Web UI (`http://<device-ip>/config`)

All settings are saved in NVS and preserved across OTA updates:

| Setting | Notes |
|---|---|
| **Wi-Fi Network & Password** | Cached scan runs before AP startup; on-demand scan is available in STA mode; `10` failed boot retries fall back to SoftAP |
| **MQTT Broker URL & Auth** | e.g., `mqtt://192.168.1.100` (optional username/password; blank URL disables MQTT safely without boot-looping) |
| **Friendly Name** | Home Assistant device display name (blank = `UPS-XXXX`, last 4 hex chars of MAC) |
| **mDNS (`.local`)** | Optional local hostname advertisement (`http://<hostname>.local/`, enabled by default; blank = normalized Friendly Name / `ups-xxxx`) |
| **Device ID Slug** | MQTT device ID `apc_ups_<slug>` (blank = MAC address) |
| **Publish Interval** | `5` to `300` seconds (default `60`) |
| **Status LED** | Board presets (`GPIO 48`, `GPIO 38`, `GPIO 21`, `Disabled`, `Custom`), driver mode (`WS2812 RGB`, `Plain GPIO active high/low`, `Disabled`), live 3 s test, and safe GPIO validation. Blinks dim red every `1s` when Wi-Fi is down or portal is active, and stays solid dim red when connected |
| **WiFi Power Save** | Under **Advanced Options**: keep `MIN_MODEM` (boosted automatically during OTA) or disable permanently (`WIFI_PS_NONE`) for lower latency |
| **System Maintenance** | **Reboot Device** or double-confirmed **Factory Reset** (erases NVS `config` namespace and reboots into `APC-XXXX`) |

### Compile-Time Defaults

Run `idf.py menuconfig` under **APC UPS Configuration** or pass an untracked local defaults file (never commit real credentials):

```bash
idf.py -D SDKCONFIG_DEFAULTS="sdkconfig.defaults;sdkconfig.local.defaults" build
```

---

## Home Assistant Integration

Discovery payloads are published under `homeassistant/sensor/<device_id>/<entity>/config`. **28 sensor entities** across 5 categories are created automatically and refreshed whenever USB identity strings arrive or MQTT reconnects.

<details>
<summary><strong>View all 28 Home Assistant entities</strong></summary>

### Battery (9)

| Entity Key | Name | Unit | Device Class |
|---|---|---|---|
| `battery_charge` | Battery Charge | `%` | `battery` |
| `battery_voltage` | Battery Voltage | `V` | `voltage` |
| `battery_voltage_nominal` | Battery Nominal Voltage | `V` | `voltage` |
| `battery_runtime` | Battery Runtime | `s` | `duration` |
| `battery_runtime_low` | Battery Low Runtime | `s` | `duration` |
| `battery_charge_low` | Battery Low Charge | `%` | `battery` |
| `battery_charge_warning` | Battery Warning Charge | `%` | `battery` |
| `battery_type` | Battery Type | — | — |
| `battery_mfr_date` | Battery Manufacture Date | — | — |

### Input Power (6)

| Entity Key | Name | Unit | Device Class |
|---|---|---|---|
| `input_voltage` | Input Voltage | `V` | `voltage` |
| `input_voltage_nominal` | Input Nominal Voltage | `V` | `voltage` |
| `input_transfer_low` | Low Voltage Transfer | `V` | `voltage` |
| `input_transfer_high` | High Voltage Transfer | `V` | `voltage` |
| `input_sensitivity` | Input Sensitivity | — | — |
| `input_transfer_reason` | Last Transfer Reason | — | — |

### Output & Load (2)

| Entity Key | Name | Unit | Device Class |
|---|---|---|---|
| `load_percent` | Load | `%` | `power_factor` |
| `nominal_power` | Nominal Power | `W` | `power` |

### Status & Timers (5)

| Entity Key | Name | Unit | Device Class |
|---|---|---|---|
| `status` | UPS Status | — | — |
| `beeper_status` | Beeper Status | — | — |
| `delay_reboot` | Reboot Delay | `s` | `duration` |
| `shutdown_timer` | Shutdown Timer | `s` | `duration` |
| `self_test_result` | Self-Test Result | — | — |

### Device Information (6)

| Entity Key | Name | Notes |
|---|---|---|
| `firmware_version` | Firmware Version | USB string descriptor 7 (or `FW:` in `iProduct`) |
| `ups_serial` | Serial Number | USB string descriptor 3 |
| `driver_name` | Driver Name | `esp32-usb-hid` |
| `driver_version` | Driver Version | `1.0.0` |
| `driver_state` | Driver State | `running` (or `simulated` if USB Host init fails) |
| `power_failure` | Power Failure | `OK` or failure status |

</details>

---

## Web Endpoints & Diagnostics

| Endpoint | Method | Description |
|---|---|---|
| `/` | `GET` | Live UPS Dashboard with 60-minute metrics history and inline SVG charts |
| `/config` | `GET` | Configuration UI (Wi-Fi, MQTT, Identity, Interval, Status LED, Advanced Options, OTA, Maintenance) |
| `/status` | `GET` | Live UPS metrics, firmware/OTA slot state, connection telemetry, and 80-line serial log ring |
| `/api/metrics` | `GET` | JSON snapshot of current UPS metrics and 60-minute history series |
| `/api/logs` | `GET` | JSON snapshot of the 80-line serial log ring buffer |
| `/hid` | `GET` | Plain-text raw HID descriptor, last reports, parsed fields, and shadow decode diff |
| `/scan` | `GET` | Wi-Fi scan JSON (`[{"s":"...","r":RSSI,"o":open}]`; `?refresh=1` scans in STA mode only) |
| `/led` | `GET` | Read-only status of the active Status LED binding |
| `/led` | `POST` | Runtime LED pin/color probe (`?gpio=48&ws=1&r=255&g=106&b=0`, `?auto=1`, `?restore=1`, `?from=1&to=18`) |
| `/save` | `POST` | Validate and save configuration to NVS, then reboot |
| `/ota` | `POST` | Flash `-ota.bin` to the inactive OTA partition, mark `pending verify`, and reboot |
| `/reboot` | `POST` | Reboot the device without modifying saved NVS settings |
| `/reset` | `POST` | Factory reset (`confirm=1`): erase NVS `config` namespace and reboot into SoftAP portal |

---

## Building from Source

Requires **ESP-IDF v5.3 or later** (tested and CI-built on **`v5.3.4`**).

```bash
git clone https://github.com/gabrielemur/ESP32-APC-UPS.git
cd ESP32-APC-UPS
source /path/to/esp-idf/export.sh

idf.py -B build -DSDKCONFIG=build/sdkconfig -DSDKCONFIG_DEFAULTS="sdkconfig.defaults" build
idf.py -B build merge-bin -o merged.bin
```

Build outputs:
- `build/merged.bin` — **factory image** (flash at `0x0`)
- `build/apc_usb_mqtt_bridge.bin` — **OTA image** (upload to `/ota`)

Versioning in [main/version.h](main/version.h) uses CalVer with a `-gmg` suffix (e.g., `2026.12.2-gmg`), extracted automatically by [CMakeLists.txt](CMakeLists.txt) into `PROJECT_VER`.

<details>
<summary><strong>Host-side unit tests &amp; HID capture replay</strong></summary>

The HID descriptor walker (`hid_pdc.c`) and usage mapper (`ups_map.c`) have zero ESP-IDF dependencies and compile natively on the host:

```bash
# Run unit tests
cc -Wall -Wextra -Imain -o /tmp/hid_pdc_test test/hid_pdc_test.c main/hid_pdc.c main/ups_map.c -lm
/tmp/hid_pdc_test

# Replay a captured /hid dump
curl http://<device-ip>/hid > capture.txt
python3 test/extract_hid.py capture.txt cap/
cc -Wall -Wextra -Imain -o /tmp/replay test/hid_replay.c main/hid_pdc.c main/ups_map.c -lm
/tmp/replay cap/descriptor.bin cap/reports.txt
```

</details>

---

## Architecture

### FreeRTOS Tasks

| Task / Component | Entry Point | Responsibility |
|---|---|---|
| `usb_host` | `usb_host_task` | USB Host library & client events, HID report descriptor & USB identity strings, interrupt IN reports (`EP 0x81`), Feature polling (`EP 0x00`) |
| `mqtt_publish` | `mqtt_publish_task` | Home Assistant discovery payloads (on connect, reconnect, or USB identity arrival) and periodic `ups_metrics_t` publishing at `publish_interval_ms` |
| `httpd` | `http_server_start` | Serves `/`, `/config`, `/status`, `/api/metrics`, `/api/logs`, `/hid`, `/scan`, `/led`, `/save`, `/ota`, `/reboot`, `/reset`, plus `/*` `302` captive-portal redirect in AP mode |
| `dns_hijack` | `dns_hijack_task` | Active only in SoftAP portal mode; answers DNS `A` queries with `192.168.4.1` |
| `led_status` | `led_task` | Drives the configured WS2812 or plain GPIO LED (`WIFI_DOWN` blinking dim red, `WIFI_UP` solid dim red) |

### Boot, Wi-Fi & OTA Verification Flow

```mermaid
flowchart TD
    B["Boot (10s USB-Serial/JTAG flash window)"] --> P{"NVS provisioned (Wi-Fi SSID set)?"}
    P -- "No" --> AP1["SoftAP Portal (APC-XXXX, DNS hijack 192.168.4.1)"]
    AP1 --> C1["If OTA pending verify: confirm once httpd starts"]
    P -- "Yes" --> STA["STA Connect (WIFI_MAX_RETRY = 10, 2s delay)"]
    STA -- "Joined" --> RUN["HTTP Server + MQTT (optional) + USB Host"]
    RUN --> V1{"OTA pending verify?"}
    V1 -- "Yes" --> V2["Confirm after 15s healthy STA + HTTP (else rollback)"]
    V1 -- "No" --> OK["Normal Operation (1s-60s Wi-Fi backoff)"]
    STA -- "Failed" --> V3{"OTA pending verify?"}
    V3 -- "Yes" --> RB["Rollback & Reboot"]
    V3 -- "No" --> AP2["SoftAP Fallback Portal (reboot after 5m idle to retry)"]
```

### HID Data Flow

```mermaid
flowchart LR
    UPS["UPS (USB Device)"] -->|"Interrupt IN + Feature GET_REPORT"| APC["apc_hid_parser"]
    APC --> CM["current_metrics (mutex)"]
    CM --> OUT["MQTT & /status"]
    UPS -->|"HID Report Descriptor"| PDC["hid_pdc + ups_map"]
    PDC --> GM["generic_metrics (shadow mode on /hid)"]
```

---

## Known Limitations

- **Shadow mode**: MQTT currently publishes metrics decoded by [main/apc_hid_parser.c](main/apc_hid_parser.c), while `hid_pdc` + `ups_map` run in shadow mode on `/hid`.
- **Input frequency & output voltage**: disabled in [main/main.c](main/main.c) because tested line-interactive APC models report `0 Hz` / do not measure output voltage separately.
- **No Web UI authentication**: `/`, `/save`, `/ota`, `/led`, `/reboot`, and `/reset` are unauthenticated on the local network (mutating `POST` routes enforce same-origin checks when a browser `Origin` header is present).

---

## Safety & Disclaimer

> [!CAUTION]
> **Electrical Safety**: Working with UPS hardware carries serious electrical risks. A UPS contains **mains AC voltage**, high-current **lead-acid batteries**, and **charged capacitors** even when unplugged. Do not open the UPS enclosure unless you know what you are doing — the ESP32-S3 can be wired externally. Incorrect USB or `5V` wiring can damage the ESP32-S3 or the UPS USB port and may void your hardware warranty.

This project is not affiliated with, endorsed by, or connected to APC or Schneider Electric. APC, Back-UPS, and Smart-UPS are trademarks of their respective owners, used here solely to describe compatibility.

---

## License

This project is licensed under the **MIT License** — see [LICENSE](LICENSE) for full terms.

Forked from [hms-homelab/hms-esp-apc](https://github.com/hms-homelab/hms-esp-apc) — original work `Copyright (c) 2025 hms-homelab`.