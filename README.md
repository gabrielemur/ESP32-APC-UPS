# ESP32 - APC UPS

**Unified ESP32-S3 USB HID-to-MQTT bridge for APC UPS units and Home Assistant — no NUT, no `apcupsd`, no host PC required.**

Plug an ESP32-S3 into your UPS via USB OTG, connect to its setup Wi-Fi portal once, configure your Wi-Fi, MQTT broker, and board LED pin in the Web UI, and the UPS metrics appear automatically in Home Assistant via MQTT auto-discovery.

> **Upstream & License**: Forked from [hms-homelab/hms-esp-apc](https://github.com/hms-homelab/hms-esp-apc) (MIT License, Copyright (c) 2025 hms-homelab). See [License](#license).

---

## Table of Contents

- [Features](#features)
- [Screenshots](#screenshots)
- [Supported Boards & Unified Single Build](#supported-boards--unified-single-build)
- [Which Firmware File Should I Use? (`-factory.bin` vs `-ota.bin`)](#which-firmware-file-should-i-use--factorybin-vs--otabin)
- [Wiring & Powering](#wiring--powering)
- [Quick Start](#quick-start)
- [Configuration](#configuration)
- [Over-the-Air (OTA) Updates & Automatic Rollback](#over-the-air-ota-updates--automatic-rollback)
- [Building from Source](#building-from-source)
- [Home Assistant Entities](#home-assistant-entities)
- [Web Endpoints & Diagnostics](#web-endpoints--diagnostics)
- [Architecture](#architecture)
- [Known Limitations](#known-limitations)
- [Disclaimer](#disclaimer)
- [License](#license)

---

## Features

- **Single Unified Firmware Image**: one ESP32-S3 binary works across **N16R8**, **N8R8**, **SuperMini**, **DevKitC-1**, and **S3-Zero** boards — the status LED pin and driver mode are configurable in the Web UI and stored in NVS.
- **Direct USB HID Host**: communicates directly with the UPS over USB OTG (`GPIO19` D- / `GPIO20` D+).
- **On-device HID Report Descriptor Parser** (`hid_pdc` + `ups_map`): parses the UPS HID descriptor at enumeration, verifies Usage Page `0x84` (Power Device Class), derives Feature report IDs dynamically, and runs in shadow mode for `/hid` diagnostics.
- **Home Assistant MQTT Auto-Discovery**: publishes 28 sensor entities automatically, re-publishing discovery once USB identity strings (`manufacturer` / `model`) are read or after MQTT reconnects.
- **Non-fatal MQTT Handling**: if the MQTT broker URL is blank or invalid, the board logs a warning and keeps the Web UI (`/`, `/status`, `/ota`) and USB Host running instead of boot-looping.
- **Captive Portal Setup & Recovery**: boots into an open SoftAP (`APC-XXXX`) with DNS hijack (`192.168.4.1`) when unconfigured or if the saved Wi-Fi cannot be reached at boot (`WIFI_MAX_RETRY = 10` spaced by 2 s). If already provisioned, an idle fallback portal with no connected client reboots after 5 minutes to retry the saved network; once joined, reconnects run indefinitely with `1s`–`60s` exponential backoff.
- **Web UI & Diagnostics**:
  - `/` — Wi-Fi (with on-demand scan in STA mode), MQTT & Telemetry, Device Identity, **Status LED** (board presets, custom GPIO & live 3s test), Advanced Options (**WiFi Power Save**), OTA Firmware Update, and System Maintenance (**Reboot** / **Factory Reset**)
  - `/status` — live UPS metrics, active firmware version/OTA slot (`ota_0`/`ota_1`, `pending verify`), connection state (IP, RSSI, MQTT, WiFi Power Save), and 80-line serial log ring buffer
  - `/hid` — raw HID report descriptor, live reports, parsed field table, and shadow decode diff
  - `/led` — read-only current LED status (`GET`) and runtime pin/color probe & safe GPIO sweep (`POST`)
- **A/B OTA Updates with Automatic Rollback**: dual OTA partitions (`ota_0` / `ota_1`) with `CONFIG_BOOTLOADER_APP_ROLLBACK_ENABLE=y`, 15-second post-boot verification, and automatic rollback if Wi-Fi or HTTP fails to initialize.
- **Persistent NVS Storage**: Wi-Fi, MQTT, identity, Status LED, and Wi-Fi Power Save settings survive OTA updates.

---

## Screenshots

| Web Configuration UI (`/`) | Live Status & Serial Logs (`/status`) |
|---|---|
| ![Web Configuration UI](docs/images/web-ui.png) | ![Live Status and Serial Logs](docs/images/status-page.png) |

| Home Assistant Auto-Discovery |
|---|
| ![Home Assistant MQTT Entities](docs/images/home-assistant.png) |

---

## Supported Boards & Unified Single Build

### Why one binary works on every ESP32-S3 board

- **Fixed USB OTG pins**: on all ESP32-S3 chips, USB OTG is routed to `GPIO19` (D-) and `GPIO20` (D+).
- **4 MB Flash layout (DIO)**: [sdkconfig.defaults](sdkconfig.defaults) targets a **4 MB** partition table ([partitions.csv](partitions.csv)) ending at `0x3E0000`. Boards with larger flash (8 MB `N8R8` or 16 MB `N16R8`) run the exact same image without modification.
- **PSRAM disabled & protected**: the firmware does not require PSRAM, so PSRAM is kept disabled to stay compatible with PSRAM-less boards (e.g., SuperMini, S3-Zero). At runtime, `led_status_pin_is_safe()` blocks `GPIO33..37` (used by Octal PSRAM/Flash on N8R8/N16R8 modules) alongside strapping (`0, 3, 45, 46`), USB (`19, 20`), SPI flash (`26..32`), and UART0 (`43, 44`).
- **Runtime Status LED selection**: defaults to **WS2812 on `GPIO48`**, and can be changed in the Web UI (`/` -> **Status LED**) and saved in NVS.

### Tested & Compatible Boards

| Board | Flash / PSRAM | Default Status LED | Web UI Preset | Notes |
|---|---|---|---|---|
| **ESP32-S3 N16R8** | 16 MB / 8 MB Octal | `GPIO48` (WS2812) — or `GPIO38` on v1.1 | `GPIO 48` (default) or `GPIO 38` | Dual USB-C: flash via UART bridge (`WCH`/`SiLabs`), connect UPS to native USB (`0x303A`) |
| **ESP32-S3 SuperMini** | 4 MB / optional | `GPIO48` (WS2812) | `GPIO 48` (default) | Single USB-C; check 5V VBUS wiring to UPS |
| **ESP32-S3-DevKitC-1 (v1.0 / N8R8)** | 8 MB / 8 MB Octal | `GPIO48` (WS2812) | `GPIO 48` (default) | Same dual USB-C note as N16R8 |
| **ESP32-S3-DevKitC-1 (v1.1)** | 8 MB / 8 MB Octal | `GPIO38` (WS2812) | `GPIO 38` | Select `GPIO 38` preset in Web UI |
| **ESP32-S3-Zero** | 4 MB / 2 MB | `GPIO21` (WS2812) | `GPIO 21` | Select `GPIO 21` preset in Web UI |
| **ESP32-C3** | — | — | — | **Not supported** (no USB Host peripheral) |

### Supported UPS Models

- Any UPS implementing the **USB HID Power Device Class** (HID Usage Page `0x84`).
- Tested on **APC Back-UPS XS 1000M** (`051D:0002`) and **Smart-UPS C 1500** (`051D:0003`).
- Budget UPS units exposing a USB-to-serial bridge (e.g., Cypress `0665:5161` using Megatec/Q1 ASCII) are detected on `/hid` as `power device = no` and cleanly released.

---

## Which Firmware File Should I Use? (`-factory.bin` vs `-ota.bin`)

Each release publishes two binaries (plus `SHA256SUMS.txt`). Choosing the right file depends on whether you are flashing via USB for the first time or updating an already-running board over the network:

| File | Contents | Flash Method | Offset | When to Use |
|---|---|---|---|---|
| **`esp-apc-<version>-factory.bin`** | **Full merged image**: Bootloader (with OTA rollback) + Partition Table + `ota_data` + App | **USB** (`esptool.py`) | `0x0` | • **First-time installation** on a new/blank board<br>• **Upgrading from a single-app or pre-rollback bootloader** (required once over USB so the bootloader supports A/B partitions and automatic OTA rollback)<br>• Disaster recovery if a board won't boot |
| **`esp-apc-<version>-ota.bin`** | **Application binary only** | **Network OTA** (Web UI `/` or `curl` to `/ota`) | Inactive OTA slot (`ota_0` / `ota_1`) | • **All subsequent firmware updates** on a board already running the A/B layout<br>• Preserves NVS settings (Wi-Fi, MQTT, identity, LED config) |
| **`SHA256SUMS.txt`** | SHA-256 digests | `sha256sum -c` | — | Verify integrity of downloaded `.bin` files |

> **Warning**:
> - **Never upload `-factory.bin` to `/ota`**: the OTA endpoint expects an application image (`-ota.bin`) and rejects `-factory.bin` (`Invalid image`).
> - **Flashing `-factory.bin` over USB overwrites NVS (`0x9000`)** because it writes a continuous image starting at `0x0`. After a USB `-factory.bin` flash, re-enter your Wi-Fi/MQTT/LED settings via the `APC-XXXX` setup portal.

### Commands

**First installation / Browser Web Flasher or USB (`-factory.bin`):**

- **Browser (no tools required)**: open the Web Flasher ([docs/flasher/index.html](docs/flasher/index.html), published on GitHub Pages at [gmg-design.github.io/ESP32-APC-UPS](https://gmg-design.github.io/ESP32-APC-UPS/)) in desktop Chrome or Edge, plug in the USB port, and flash directly via Web Serial, **or**
- **Command line (`esptool.py`)**:

```bash
esptool.py --chip esp32s3 -b 460800 write_flash 0x0 esp-apc-<version>-factory.bin
```

**OTA update over HTTP (`-ota.bin`):**

- Open `http://<device-ip>/` -> **Firmware Update** -> select `esp-apc-<version>-ota.bin` -> **Upload & Flash**, **or**
- Run from terminal:

```bash
curl -X POST --data-binary @esp-apc-<version>-ota.bin http://<device-ip>/ota
```

---

## Wiring & Powering

| UPS USB Wire | ESP32-S3 Pin |
|---|---|
| D- (white) | `GPIO19` |
| D+ (green) | `GPIO20` |
| VCC (red) | `5V` |
| GND (black) | `GND` |

> **Important — Powering the UPS USB Interface**: The APC UPS USB port is a **5V sink** and supplies no power. Power the ESP32-S3 externally (5V + GND) and route that same **5V** and **GND** to the UPS USB `VCC`/`GND` pins so the UPS USB interface enumerates.
>
> **Dual USB-C Boards (N16R8 / N8R8 / DevKitC-1)**:
> - **Flashing port**: plug your PC into the UART bridge port (`0x1A86` WCH or `0x10C4` Silicon Labs), usually labelled `USB` or `UART` depending on the clone.
> - **UPS port**: connect the UPS to the native Espressif USB OTG port (`0x303A`, `GPIO19`/`GPIO20`). On boards with an input protection diode on the native USB-C port, bridge the `IN-OUT` / `USB-OTG` solder jumper or supply `5V` externally to the UPS `VCC` wire.
>
> **10-Second Boot Delay**: because `GPIO19`/`GPIO20` are shared between USB-Serial/JTAG and USB OTG Host, single-port boards lose their serial port 10 seconds after boot when USB Host starts. Hold **BOOT** and tap **RESET** to enter ROM download mode at any time.

---

## Quick Start

1. Flash **`esp-apc-<version>-factory.bin`** at offset `0x0` via the Web Flasher or `esptool.py`.
2. On first boot (no saved Wi-Fi SSID in NVS), the board raises an open SoftAP named **`APC-XXXX`** (last two bytes of its MAC address).
3. Join `APC-XXXX` from a phone or PC. The captive portal opens automatically, or browse to **`http://192.168.4.1/`**.
4. Configure your **Wi-Fi**, **MQTT Broker URL** (e.g., `mqtt://192.168.1.100`), optional **Device Identity**, and **Status LED** preset for your board, then click **Save & Reboot**.
5. Connect the UPS to the ESP32-S3 USB OTG port (`GPIO19`/`GPIO20` with 5V + GND). The device appears automatically in Home Assistant.

---

## Configuration

### Web UI (`http://<device-ip>/`)

Settings are stored in NVS and survive OTA updates:

| Setting | Notes |
|---|---|
| **Wi-Fi Network & Password** | Scanned before AP start; if joining fails at boot (`10` retries), the SoftAP portal comes back |
| **MQTT Broker URL / Auth** | e.g., `mqtt://192.168.1.100` (optional user/password; blank URL disables MQTT safely without boot-looping) |
| **Friendly Name** | Home Assistant device name (blank = `APC UPS (MAC)`) |
| **Device ID Slug** | MQTT device ID `apc_ups_<slug>` (blank = MAC address) |
| **Publish Interval** | `5` to `300` seconds (default `60`) |
| **Status LED** | Board presets (`GPIO 48`, `GPIO 38`, `GPIO 21`, `Disabled`, `Custom`), driver mode (`WS2812 RGB`, `Plain GPIO active high/low`, `Disabled`), live 3s test, and safe GPIO validation |
| **WiFi Power Save** | Under **Advanced Options**: keep `MIN_MODEM` (automatically boosted during OTA) or disable permanently (`WIFI_PS_NONE`) for lower latency |
| **System Maintenance** | **Reboot Device** or **Factory Reset** (erases NVS `config` namespace and reboots into `APC-XXXX` setup portal) |

### Compile-time Defaults (`menuconfig` / `sdkconfig.local.defaults`)

Run `idf.py menuconfig` under **APC UPS Configuration** or pass a local override file (never commit credentials):

```bash
idf.py -D SDKCONFIG_DEFAULTS="sdkconfig.defaults;sdkconfig.local.defaults" build
```

---

## Over-the-Air (OTA) Updates & Automatic Rollback

- **Bootloader Rollback (`CONFIG_BOOTLOADER_APP_ROLLBACK_ENABLE=y`)**: newly flashed OTA images start in `ESP_OTA_IMG_PENDING_VERIFY` state (visible on `/status`).
- **Health Verification**:
  - If the board is already provisioned and fails to join its saved Wi-Fi or start the HTTP server, it immediately rolls back via `esp_ota_mark_app_invalid_rollback_and_reboot()`.
  - After normal startup, `app_main()` waits **15 seconds** and confirms the image with `esp_ota_mark_app_valid_cancel_rollback()` only if HTTP and Wi-Fi are up; otherwise it rolls back automatically.
  - If the firmware crashes/panics/watchdogs before confirmation, the bootloader automatically reverts to the previous working OTA slot on the next reset.
- **OTA Wi-Fi Boost**: HTTP `/ota` temporarily switches Wi-Fi from `WIFI_PS_MIN_MODEM` to `WIFI_PS_NONE` during upload and uses `OTA_WITH_SEQUENTIAL_WRITES` to keep transfers reliable.

---

## Building from Source

Requires **ESP-IDF v5.3 or later** (tested & CI-built on **`v5.3.4`**).

### Unified Firmware Build

```bash
git clone https://github.com/gmg-design/ESP32-APC-UPS.git
cd ESP32-APC-UPS
source /path/to/esp-idf/export.sh

idf.py -B build -DSDKCONFIG=build/sdkconfig -DSDKCONFIG_DEFAULTS="sdkconfig.defaults" build
idf.py -B build merge-bin -o merged.bin
```

Outputs:
- `build/merged.bin` -> **factory image** (flash at `0x0`)
- `build/apc_usb_mqtt_bridge.bin` -> **OTA image** (upload to `/ota`)

Versioning in [main/version.h](main/version.h) uses CalVer with `-gmg` suffix (e.g., `2026.12.0-gmg`), extracted automatically by [CMakeLists.txt](CMakeLists.txt) into `PROJECT_VER`.

### Host-side Unit Tests & HID Capture Replay

The HID descriptor walker (`hid_pdc.c`) and usage mapper (`ups_map.c`) have zero ESP-IDF dependencies:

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

---

## Home Assistant Entities

Discovery configs are published under `homeassistant/sensor/<device_id>/<entity>/config`.

### Battery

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

### Input Power

| Entity Key | Name | Unit | Device Class |
|---|---|---|---|
| `input_voltage` | Input Voltage | `V` | `voltage` |
| `input_voltage_nominal` | Input Nominal Voltage | `V` | `voltage` |
| `input_transfer_low` | Low Voltage Transfer | `V` | `voltage` |
| `input_transfer_high` | High Voltage Transfer | `V` | `voltage` |
| `input_sensitivity` | Input Sensitivity | — | — |
| `input_transfer_reason` | Last Transfer Reason | — | — |

### Output & Load

| Entity Key | Name | Unit | Device Class |
|---|---|---|---|
| `load_percent` | Load | `%` | `power_factor` |
| `nominal_power` | Nominal Power | `W` | `power` |

### Status & Timers

| Entity Key | Name | Unit | Device Class |
|---|---|---|---|
| `status` | UPS Status | — | — |
| `beeper_status` | Beeper Status | — | — |
| `delay_reboot` | Reboot Delay | `s` | `duration` |
| `shutdown_timer` | Shutdown Timer | `s` | `duration` |
| `self_test_result` | Self-Test Result | — | — |

### Device Information

| Entity Key | Name | Notes |
|---|---|---|
| `firmware_version` | Firmware Version | USB string descriptor 7 (or `FW:` in `iProduct`) |
| `ups_serial` | Serial Number | USB string descriptor 3 |
| `driver_name` | Driver Name | `esp32-usb-hid` |
| `driver_version` | Driver Version | `1.0.0` |
| `driver_state` | Driver State | `running` (or `simulated` if USB Host init fails) |
| `power_failure` | Power Failure | `OK` or failure status |

---

## Web Endpoints & Diagnostics

| Endpoint | Method | Description |
|---|---|---|
| `/` | `GET` | Configuration UI (Wi-Fi, MQTT, Identity, Interval, Status LED, Advanced Options, OTA, Maintenance) |
| `/status` | `GET` | Live UPS metrics, firmware/OTA slot state, connection info, and 80-line log ring |
| `/hid` | `GET` | Plain-text raw HID descriptor, last reports, parsed fields, and shadow decode diff |
| `/scan` | `GET` | Wi-Fi scan JSON (`[{"s":"...","r":RSSI,"o":open}]`; `?refresh=1` scans in STA mode only) |
| `/led` | `GET` | Read-only status of the active Status LED binding |
| `/led` | `POST` | Runtime LED pin/color probe (`?gpio=48&ws=1&r=255&g=106&b=0`, `?auto=1`, `?restore=1`, `?from=1&to=18`) |
| `/save` | `POST` | Validate and save configuration to NVS, then reboot |
| `/ota` | `POST` | Flash `-ota.bin` to the inactive OTA partition, mark pending verify, and reboot |
| `/reboot` | `POST` | Reboot the device without modifying saved NVS settings |
| `/reset` | `POST` | Factory reset (`confirm=1`): erase NVS `config` namespace and reboot into SoftAP portal |

---

## Architecture

### FreeRTOS Tasks

1. **`usb_host` (`usb_host_task`)**: handles USB Host library & client events, fetches the HID report descriptor and USB identity strings, reads interrupt IN reports (`EP 0x81`), and polls Feature reports (`EP 0x00`).
2. **`mqtt_publish` (`mqtt_publish_task`)**: publishes Home Assistant discovery payloads on connect / reconnect / USB identity discovery, then publishes `ups_metrics_t` snapshots at `publish_interval_ms`.
3. **`httpd` (`http_server_start`)**: serves `/`, `/status`, `/hid`, `/scan`, `/led`, `/save`, `/ota`, `/reboot`, and `/reset` (plus `/*` -> `302` captive-portal redirect in AP mode).
4. **`dns_hijack` (`dns_hijack_task`)**: active only in SoftAP portal mode; answers DNS `A` queries with `192.168.4.1`.
5. **`led_status` (`led_task`)**: drives the configured WS2812 or plain GPIO LED (`WIFI_DOWN` blinking red, `WIFI_UP` solid red).

### Boot & Wi-Fi Flow

```
boot (10s USB-Serial/JTAG flash window)
  |
  +-- NVS provisioned (Wi-Fi SSID set)?
        |
        +-- no  --> SoftAP portal ("APC-XXXX", DNS hijack, http://192.168.4.1/)
        |           (if OTA pending verify: confirmed once portal httpd starts)
        |
        +-- yes --> STA connect (WIFI_MAX_RETRY = 10 attempts, 2s delay)
                      |
                      +-- joined  --> HTTP server + MQTT (optional) + USB Host
                      |               (if OTA pending verify: confirm after 15s, else rollback)
                      +-- failed  --> if OTA pending verify: rollback & reboot
                                      else: SoftAP portal (reboots after 5m idle to retry Wi-Fi)
```

### HID Data Flow

```
UPS (USB Device)
  |-- Interrupt IN + Feature GET_REPORT --> apc_hid_parser --> current_metrics (mutex) --> MQTT / /status
  |-- HID Report Descriptor --------------> hid_pdc + ups_map --> generic_metrics (shadow mode on /hid)
```

---

## Known Limitations

- **Shadow mode**: MQTT currently publishes metrics from `apc_hid_parser.c` (APC report IDs), while `hid_pdc` + `ups_map` run in shadow mode on `/hid`.
- **Input frequency & output voltage**: disabled in `main.c` because tested line-interactive APC models report `0 Hz` / do not measure output voltage separately.
- **No Web UI authentication**: `/`, `/save`, `/ota`, `/led`, `/reboot`, and `/reset` are unauthenticated on the local network (mutating `POST` routes enforce same-origin checks when a browser `Origin` header is present).

---

## Disclaimer

This firmware is provided "as is", without warranty of any kind. **Working with UPS hardware carries serious electrical risks**:

- A UPS contains **mains AC voltage**, high-current **lead-acid batteries**, and **charged capacitors** even when unplugged. Do not open the UPS enclosure unless you know what you are doing; the ESP32-S3 can be wired externally.
- Incorrect USB/5V wiring can damage the ESP32-S3 or the UPS USB port and may void your warranty.

This project is not affiliated with, endorsed by, or connected to APC or Schneider Electric. APC, Back-UPS, and Smart-UPS are trademarks of their respective owners, used here solely to describe compatibility.

---

## License

This project is licensed under the **MIT License** — see [LICENSE](LICENSE) for full terms.

Original work: `Copyright (c) 2025 hms-homelab` ([hms-homelab/hms-esp-apc](https://github.com/hms-homelab/hms-esp-apc)).
