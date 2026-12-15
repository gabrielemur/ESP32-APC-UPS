# esp-apc

**ESP32-S3 USB HID-to-MQTT bridge for APC UPS units and Home Assistant — no NUT, no `apcupsd`, no host PC required.**

Plug an ESP32-S3 into your UPS via USB OTG, connect to its setup Wi-Fi portal once, enter your Wi-Fi and MQTT broker details, and the UPS metrics appear automatically in Home Assistant via MQTT auto-discovery.

> **Upstream & License**: Forked from [hms-homelab/hms-esp-apc](https://github.com/hms-homelab/hms-esp-apc) (MIT License, Copyright (c) 2025 hms-homelab). See [License](#license).

---

## Table of Contents

- [Features](#features)
- [Supported Hardware & Wiring](#supported-hardware--wiring)
- [Quick Start](#quick-start)
- [Configuration](#configuration)
- [Building & Flashing](#building--flashing)
- [Over-the-Air (OTA) Updates](#over-the-air-ota-updates)
- [Home Assistant Entities](#home-assistant-entities)
- [Web Endpoints & Diagnostics](#web-endpoints--diagnostics)
- [Architecture](#architecture)
- [Known Limitations](#known-limitations)
- [Disclaimer](#disclaimer)
- [License](#license)

---

## Features

- **Direct USB HID Host**: communicates directly with the UPS over USB OTG (GPIO19 D- / GPIO20 D+).
- **On-device HID Report Descriptor Parser** (`hid_pdc` + `ups_map`): parses the device's own HID descriptor at enumeration, verifies Usage Page `0x84` (Power Device Class), and runs in shadow mode alongside the APC parser for `/hid` diagnostics.
- **Home Assistant MQTT Auto-Discovery**: publishes 28 sensor entities automatically with no YAML configuration.
- **Captive Portal Setup**: boots into an open SoftAP (`APC-XXXX`) with DNS hijack (`192.168.4.1`) when unconfigured or when the saved Wi-Fi network is unreachable at boot.
- **Web UI & Diagnostics**:
  - `/` — Wi-Fi, MQTT, device identity, publish interval, and OTA firmware upload
  - `/status` — live UPS metrics, connection state, and serial log ring buffer (80 lines)
  - `/hid` — raw HID report descriptor, live reports, parsed field table, and shadow decode diff
  - `/led` — runtime status LED pin/color probe
- **A/B OTA Firmware Updates**: dual OTA partition layout (`ota_0` / `ota_1`) with temporary Wi-Fi power-save boost during uploads.
- **Persistent NVS Storage**: configuration survives reflashing and OTA updates.

---

## Supported Hardware & Wiring

- **Microcontroller**: **ESP32-S3** with native USB OTG and at least **4 MB flash** (required by the A/B OTA partition table).
  - Tested profiles: `ESP32-S3-Zero` (WS2812 on GPIO21) and `ESP32-S3-DevKitC-1 N8R8` (WS2812 on GPIO48).
  - **ESP32-C3 is not supported**: it has no USB Host peripheral.
- **UPS**: APC / HID Power Device Class UPS (USB Usage Page `0x84`). Tested on APC Back-UPS XS 1000M (`051D:0002`) and Smart-UPS C 1500 (`051D:0003`).
  - Budget units using a USB-to-serial bridge (e.g. Cypress `0665:5161` speaking Megatec/Q1 ASCII) are detected on `/hid` as `power device = no` and released.

### Wiring

| UPS USB Wire | ESP32-S3 Pin |
|---|---|
| D- (white) | `GPIO19` |
| D+ (green) | `GPIO20` |
| VCC (red) | `5V` |
| GND (black) | `GND` |

> **Important — Powering the USB Port**: The APC UPS USB port is a **5V sink** and supplies no power. You must power the ESP32-S3 externally (5V + GND) and route that same **5V** and **GND** to the UPS USB connector so the UPS USB interface comes up.
>
> **Dual USB-C Boards (e.g. ESP32-S3-DevKitC-1)**: The native USB-C port typically feeds 5V *into* the board through a diode and does not output VBUS unless an `IN-OUT` / `USB-OTG` solder bridge is closed or 5V is wired externally to the UPS `VCC` pin.

---

## Quick Start

1. Flash the firmware over USB (see [Building & Flashing](#building--flashing)).
2. On first boot (with no saved Wi-Fi SSID in NVS), the board raises an open SoftAP named **`APC-XXXX`** (last two bytes of its MAC address).
3. Connect to `APC-XXXX` from a phone or PC. A captive portal sign-in page opens automatically, or browse to **`http://192.168.4.1/`**.
4. Select your Wi-Fi network, enter your Wi-Fi password and MQTT broker URL (e.g. `mqtt://192.168.1.100`), then click **Save & Reboot**.
5. Once connected, the UPS device appears automatically in Home Assistant.

---

## Configuration

### Web UI (recommended)

Open `http://<device-ip>/` (or `http://192.168.4.1/` in portal mode). Settings saved here are stored in NVS and override compile-time Kconfig defaults:

| Setting | Notes |
|---|---|
| **Wi-Fi SSID / Password** | If the saved network cannot be joined at boot, the SoftAP portal returns automatically |
| **MQTT Broker URL** | e.g. `mqtt://192.168.1.100` |
| **MQTT Username / Password** | Optional |
| **Friendly Name** | Home Assistant device name (blank = `APC UPS (MAC)`) |
| **Device ID Slug** | MQTT device ID `apc_ups_<slug>` (blank = MAC address) |
| **Publish Interval** | `5` to `300` seconds (default `60`) |

### `menuconfig` (optional pre-provisioned builds)

Run `idf.py menuconfig` under **APC UPS Configuration**, or pass a `sdkconfig.local.defaults` file (do not commit real credentials):

```bash
idf.py -D SDKCONFIG_DEFAULTS="sdkconfig.defaults;sdkconfig.local.defaults" build
```

---

## Building & Flashing

Requires **ESP-IDF v5.3 or later** (CI builds with `v5.3.4`).

### 1. Clone and set up ESP-IDF environment

```bash
git clone https://github.com/gmg-design/esp-apc.git
cd esp-apc
source /path/to/esp-idf/export.sh
```

### 2. Build

**ESP32-S3-Zero** (default, status LED on `GPIO21`):

```bash
idf.py -B build -DSDKCONFIG=build/sdkconfig -DSDKCONFIG_DEFAULTS="sdkconfig.defaults" build
idf.py -B build merge-bin -o merged.bin
```

**ESP32-S3-DevKitC-1 N8R8** (status LED on `GPIO48`):

```bash
idf.py -B build-n8r8 -DSDKCONFIG=build-n8r8/sdkconfig -DSDKCONFIG_DEFAULTS="sdkconfig.defaults;sdkconfig.n8r8.defaults" build
idf.py -B build-n8r8 merge-bin -o merged.bin
```

### 3. Flash over USB

```bash
idf.py -B build -p /dev/ttyACM0 flash
```

> **10-Second Boot Delay**: On `ESP32-S3`, `GPIO19`/`GPIO20` are shared between USB-Serial/JTAG and USB OTG Host. When the USB Host stack starts, the serial port disappears from your PC. The firmware waits **10 seconds** at boot before starting USB Host so you have a window to flash. If you miss it, hold **BOOT** and tap **RESET** to enter ROM download mode.

> **Dual USB-C Boards**: Flash through the port connected to the UART bridge (`0x1A86` WCH or `0x10C4` SiLabs) and connect the UPS to the native Espressif port (`0x303A`). On macOS you can also inspect/adapt `scripts/flash-mac.command`.

### Host-side Unit Tests & HID Replay

The HID descriptor walker (`hid_pdc.c`) and usage mapper (`ups_map.c`) have no ESP-IDF dependencies and can be compiled and tested natively on a PC:

```bash
# Run unit tests
cc -Wall -Wextra -Imain -o /tmp/hid_pdc_test test/hid_pdc_test.c main/hid_pdc.c main/ups_map.c -lm
/tmp/hid_pdc_test

# Replay a captured /hid dump
python3 test/extract_hid.py capture.txt cap/
cc -Wall -Wextra -Imain -o /tmp/replay test/hid_replay.c main/hid_pdc.c main/ups_map.c -lm
/tmp/replay cap/descriptor.bin cap/reports.txt
```

---

## Over-the-Air (OTA) Updates

Once the initial A/B partition image has been flashed over USB:

1. Use the **Firmware Update** card on `http://<device-ip>/`, **or**
2. Upload the app binary (`build/apc_usb_mqtt_bridge.bin`, not `merged.bin`) via `curl`:

```bash
curl -X POST --data-binary @build/apc_usb_mqtt_bridge.bin http://<device-ip>/ota
```

The firmware temporarily disables Wi-Fi modem sleep (`WIFI_PS_NONE`) during the HTTP OTA upload, writes sequentially to the inactive OTA slot, verifies the image, and reboots.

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
| `firmware_version` | Firmware Version | Read from USB string descriptor 7 (or `FW:` in `iProduct`) |
| `ups_serial` | Serial Number | Read from USB string descriptor 3 |
| `driver_name` | Driver Name | `esp32-usb-hid` |
| `driver_version` | Driver Version | `1.0.0` |
| `driver_state` | Driver State | `running` |
| `power_failure` | Power Failure | `OK` or failure status |

---

## Web Endpoints & Diagnostics

| Endpoint | Method | Description |
|---|---|---|
| `/` | `GET` | Configuration UI & OTA upload |
| `/status` | `GET` | Live UPS metrics, Wi-Fi/MQTT/USB status, and 80-line log ring |
| `/hid` | `GET` | Plain-text raw HID descriptor, last reports, parsed field table, and shadow decode diff |
| `/scan` | `GET` | Cached Wi-Fi scan JSON (captured before SoftAP start) |
| `/led` | `GET` | Runtime LED pin/color test (`?gpio=48&ws=1&r=255&g=0&b=0`, `?auto=1`, `?from=1&to=18`) |
| `/save` | `POST` | Save configuration to NVS and reboot |
| `/ota` | `POST` | Flash firmware binary to next OTA partition and reboot |

---

## Architecture

### FreeRTOS Tasks

1. **`usb_host` (`usb_host_task`)**: manages the ESP-IDF USB Host library/client events, reads the HID report descriptor and USB string descriptors, receives interrupt IN reports, and polls Feature reports.
2. **`mqtt_publish` (`mqtt_publish_task`)**: publishes Home Assistant discovery payloads upon MQTT connection, then publishes `ups_metrics_t` at `publish_interval_ms`.
3. **`httpd` (`http_server_start`)**: serves the web UI, `/status`, `/hid`, `/scan`, `/led`, `/save`, and `/ota` (plus `/*` -> `302` redirect in portal mode).
4. **`dns_hijack` (`dns_hijack_task`)**: active only in SoftAP portal mode; answers all DNS `A` queries with `192.168.4.1`.
5. **`led_status` (`led_task`)**: drives the status LED (blinking red when Wi-Fi is down, solid red when connected).

### Boot & Wi-Fi Flow

```
boot (10s flash window)
  |
  +-- NVS provisioned (Wi-Fi SSID set)?
        |
        +-- no  --> SoftAP portal ("APC-XXXX", DNS hijack, http://192.168.4.1/)
        |
        +-- yes --> STA connect (up to WIFI_MAX_RETRY = 10 attempts before first IP)
                      |
                      +-- joined  --> HTTP server + MQTT + USB Host
                      |               (subsequent Wi-Fi drops retry forever with 1s..60s backoff)
                      +-- failed  --> SoftAP portal
```

### HID Data Flow

```
UPS (USB Device)
  |-- Interrupt IN + Feature GET_REPORT --> apc_hid_parser --> current_metrics --> MQTT --> Home Assistant
  |-- HID Report Descriptor --------------> hid_pdc + ups_map --> generic_metrics (shadow mode on /hid)
```

---

## Known Limitations

- **Shadow mode**: MQTT currently publishes values decoded by `apc_hid_parser.c` (hardcoded APC report IDs), while `hid_pdc` + `ups_map` run in shadow mode for `/hid` verification.
- **Input frequency & output voltage**: disabled in `main.c` because tested line-interactive APC models report `0 Hz` / do not measure output voltage separately.
- **No Web UI authentication**: `/`, `/save`, `/ota`, and `/led` are unauthenticated on the local network.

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
