# Changelog

## v2026.12.3-gmg

*2026-12-20 — Status LED states, BOOT factory reset hold, and Wi-Fi disconnect reason logging*

### Features & Diagnostics
- **Green Wi-Fi LED & factory reset visual feedback** (`led_status.c`, `led_status.h`, `main.c`): `LED_STATE_WIFI_UP` now flashes green 3 times then stays solid green; added `LED_STATE_FACTORY_RESET_HOLD` (fast amber blink while holding `BOOT`) and `LED_STATE_FACTORY_RESET` (rapid magenta blink while erasing and rebooting).
- **Wi-Fi disconnect reason logging** (`wifi_manager.c`): added `wifi_disconnect_reason_str()` to log human-readable disconnect reasons on `WIFI_EVENT_STA_DISCONNECTED` (using `WIFI_REASON_NO_AP_FOUND_W_COMPATIBLE_SECURITY` for ESP-IDF v5.3.4 compatibility).

### Build Artifacts (`2026.12.3-gmg`, ESP32-S3 4 MB A/B OTA)
- **`esp-apc-2026.12.3-gmg-factory.bin`** (first USB install / full flash at `0x0`, includes rollback-enabled bootloader + A/B partition table + app): `1,317,600 B` (`0x141ae0`) — SHA-256 `7730a119f083d4e84aaf0e24cfb08651d84587a5282ea933488c3b5e94156507`
- **`esp-apc-2026.12.3-gmg-ota.bin`** (OTA app update via Web UI / `curl`): `1,186,528 B` (`0x121ae0`, 40% free in `0x1e0000` OTA slot) — SHA-256 `f75d033adf5a7700e7c1b5c6c8f6e78b4ba6cbaa8507972d01bd1eb6ad989f44`
- **`SHA256SUMS.txt`**: SHA-256 checksums for both binaries

## v2026.12.2-gmg

*2026-12-20 — mDNS `.local` support & `UPS-XXXX` default friendly name*

### Features
- **mDNS (`.local`) hostname support** (`mdns_manager.c`, `mdns_manager.h`, `idf_component.yml`, `dependencies.lock`, `main.c`, `http_server.c`, `http_server.h`): added `espressif/mdns` (`^1.4.0`, resolved `1.16.1`) with RFC 1123 hostname sanitization, STA netif hostname assignment, and runtime Web UI / NVS configuration (`mdns_enabled`, `mdns_hostname`).
- **Default Friendly Name (`UPS-XXXX`)** (`mdns_manager.c`, `mqtt_manager.c`, `mqtt_manager.h`, `http_server.h`): changed the default Home Assistant display name when left blank from `APC UPS (MAC)` to `UPS-XXXX` (last 4 uppercase hex chars of MAC), matching the normalized default mDNS hostname (`ups-xxxx.local`).

### Build Artifacts (`2026.12.2-gmg`, ESP32-S3 4 MB A/B OTA)
- **`esp-apc-2026.12.2-gmg-factory.bin`** (first USB install / full flash at `0x0`, includes rollback-enabled bootloader + A/B partition table + app): `1,315,936 B` (`0x141460`) — SHA-256 `6f88d4cbb49219703832832be23c7b7aecc8bd80825a04fe74b25b38f3c22885`
- **`esp-apc-2026.12.2-gmg-ota.bin`** (OTA app update via Web UI / `curl`): `1,184,864 B` (`0x121460`, 40% free in `0x1e0000` OTA slot) — SHA-256 `66137d08643157968ac834aca674f21be1300d425939e9d40c6fb5f5e6bbb0e1`
- **`SHA256SUMS.txt`**: SHA-256 checksums for both binaries

## v2026.12.1-gmg

*2026-12-19 — UPS Dashboard UI, metrics history, live logs, and documentation update*

### Web UI & Telemetry
- **UPS Dashboard homepage** (`http_server.c`, `web_theme.h`, `metrics_history.c`, `metrics_history.h`, `main.c`): added a live UPS dashboard with 60-minute in-memory metrics history, inline SVG charts, and live logs polling.
- **Refreshed screenshots** (`docs/images/dashboard.png`, `docs/images/web-ui.png`, `docs/images/status-page.png`): added the new dashboard capture and updated existing Web UI screenshots.

### Documentation & Tooling
- **Step-by-step `esptool` flashing guide** (`docs/flashing-esptool.md`, `README.md`): added cross-platform flashing instructions (Windows, macOS, Linux), drivers, `erase_flash`, and troubleshooting, and modernized the `README.md` layout.
- **Repository rename & Web Flasher parked** (`README.md`, `scripts/flash-mac.command`, `docs/flasher/`, `.github/workflows/release.yml`): updated citations to `gmg-design/ESP32-APC-UPS`, parked the Web Flasher under `docs/flasher/`, and disabled GitHub Pages deployment from releases.

### Build Artifacts (`2026.12.1-gmg`, ESP32-S3 4 MB A/B OTA)
- **`esp-apc-2026.12.1-gmg-factory.bin`** (first USB install / full flash at `0x0`, includes rollback-enabled bootloader + A/B partition table + app): `1,262,464 B` (`0x134380`) — SHA-256 `a4918ccc3697a3b59ec20e85a1f796006c9942435ca30b3b76c2c8ff75471667`
- **`esp-apc-2026.12.1-gmg-ota.bin`** (OTA app update via Web UI / `curl`): `1,131,392 B` (`0x114380`, 42% free in `0x1e0000` OTA slot) — SHA-256 `2a90c4c06ab302d122a6caf15bded3ff534df9360ebbbe4360e149153fad3458`
- **`SHA256SUMS.txt`**: SHA-256 checksums for both binaries

## v2026.12.0-gmg

*2026-12-16 — First stable main release (fork `gmg-design/ESP32-APC-UPS`, unified ESP32-S3 build)*

### Web UI Redesign & Features (GMG Design Dark Navy)
- **Unified GMG Design styling** (`web_theme.h`, `http_server.c`): redesigned `/`, `/status`, `/save`, `/reboot`, and `/reset` pages with the Dark Navy palette (`#07142B` / `#091B3A`), electric blue & orange accents, inline GMG SVG logo and favicon, and unified navigation bar (`Config`, `Status & Logs`, `Raw HID`).
- **Live status strip & OTA guard banner** (`http_server.c`): added top status pills on `/` showing Wi-Fi IP / Setup Portal state, MQTT status (`Connected` / `Disabled` / `Disconnected`), and USB UPS connection, plus an **OTA Verification Pending** alert during the 15-second post-OTA health window.
- **Wi-Fi STA on-demand scan & password controls** (`http_server.c`, `wifi_manager.c`): added a `Scan` button on `/` in STA mode (`GET /scan?refresh=1`) returning sorted JSON objects with RSSI (dBm) and security flag (`[{"s":"...","r":-54,"o":false}]`), password `Show`/`Hide` toggles, and `Clear the saved password` checkboxes for both Wi-Fi and MQTT credentials.
- **Device Identity live preview** (`http_server.c`): displays hardware MAC address and updates the resulting Home Assistant MQTT Device ID (`apc_ups_<slug>`) live as you type.
- **Status LED live test & restore** (`http_server.c`, `led_status.c`): added a **Test LED (3s)** button next to the GPIO field calling `POST /led?gpio=...&ws=...&actlow=...&r=255&g=106&b=0` followed automatically by `POST /led?restore=1` to restore the saved LED state (`led_status_apply()`).
- **Advanced Options (`wifi_ps_none`)** (`http_server.c`, `wifi_manager.c`, `main.c`): added a collapsible **Advanced Options** section to persist permanent Wi-Fi power-save disable (`wifi_ps_none` in NVS) instead of only Kconfig compile-time selection, surfaced on `/status`.
- **Firmware Update guard & System Maintenance** (`http_server.c`): added client-side blocking of `*-factory.bin` / `*-merged.bin` uploads on `/ota`, XHR upload progress bar, OTA slot capacity readout (`~1920 KB`), and a **System Maintenance** card offering **Reboot Device** (`POST /reboot`) and double-confirmed **Factory Reset** (`POST /reset` erasing the NVS `config` namespace and rebooting into `APC-XXXX`).
- **Enriched `/status` telemetry & connection view** (`http_server.c`, `wifi_manager.c`): displays running OTA partition label & pending-verify state, connected SSID + RSSI (dBm) + IP address, MQTT broker connection status, USB UPS status, active LED driver/pin summary, Wi-Fi Power Save mode, publish interval, and the 80-line serial log ring.

### Web UI Security & Hardening
- **Read-only `GET /led` & safe sweep bounds** (`http_server.c`, `led_status.c`): split `/led` into read-only `GET /led` and mutating `POST /led`, added `s_swept_mask` / `reset_swept_pins_locked()` cleanup after GPIO sweeps, and clamped sweep pin ranges to `0..48`.
- **Same-origin CSRF protection & HTTP hygiene** (`http_server.c`): added `check_same_origin()` (`Origin` vs `Host` validation) across mutating `POST` routes (`/save`, `/ota`, `/reboot`, `/reset`, `/led`), sent `Connection: close` cleanly on early POST rejections (`send_save_error()`), and enforced strict server-side form & password clearing validation.

### Wi-Fi Recovery & HID Polling
- **Spaced boot retries & idle fallback portal recovery** (`wifi_manager.c`, `main.c`): added a 2-second delay (`WIFI_BOOT_RETRY_DELAY_MS`) between boot-time STA retry attempts, active portal client counting (`wifi_portal_client_count()`), and automatic reboot after 5 minutes idle when an already-provisioned board lands in fallback portal mode (e.g., after a router outage).
- **Wi-Fi scan mutex & credential precision** (`wifi_manager.c`): protected `s_scan_json` (`2048` B) with `s_scan_mutex` (`wifi_scan_json_copy()`) and copied exact 32-byte SSID / 64-byte passphrase slices (`strnlen` + `memcpy`).
- **Configurable HID Feature polling interval** (`usb_host_manager.c`, `Kconfig.projbuild`): updated `usb_host_task()` to schedule Feature report polling accurately via `esp_timer_get_time()` every `CONFIG_UPS_POLL_INTERVAL_MS`.

### Web Flasher & Documentation
- **GMG-themed Web Flasher** (`docs/flasher/index.html`, `.github/workflows/pages.yml`): updated the ESP Web Tools browser flasher with the Dark Navy GMG theme, unified single-build board documentation (`N16R8`, `N8R8 / DevKitC-1`, `SuperMini`, `S3-Zero`), `firmware/manifest.json` target, USB-C dual/single-port instructions, and MIT attribution.
- **Updated README & screenshots** (`README.md`, `docs/images/web-ui.png`, `docs/images/status-page.png`): added a Screenshots section with refreshed `v2026.12.0-gmg` captures and fixed relative repository links.

### Build Artifacts (`2026.12.0-gmg`, ESP32-S3 4 MB A/B OTA)
- **`esp-apc-2026.12.0-gmg-factory.bin`** (first USB install / full flash at `0x0`, includes rollback-enabled bootloader + A/B partition table + app): `1,241,760 B` (`0x12f2a0`) — SHA-256 `8a838494af26d7c7ef5df98ef19096f0b51a38780ffdbf995a9ec1b5bf033622`
- **`esp-apc-2026.12.0-gmg-ota.bin`** (OTA app update via Web UI / `curl`): `1,110,688 B` (`0x10f2a0`, 44% free in `0x1e0000` OTA slot) — SHA-256 `f5e299c4b2f19279190bc51085c82949d644e85019da834e8ad66812ba0b4f11`
- **`SHA256SUMS.txt`**: SHA-256 checksums for both binaries

## v2026.12.0-beta1-gmg

*2026-12-15 — Beta pre-release (fork `gmg-design/ESP32-APC-UPS`, unified ESP32-S3 build)*

### Unified Single-Build Support (ESP32-S3 N16R8, SuperMini, DevKitC-1, S3-Zero)
- **Runtime Status LED configuration in NVS & Web UI** (`led_status.c`, `http_server.c`, `main.c`): added `led_enabled`, `led_gpio`, `led_ws2812`, and `led_active_low` persisted in NVS (`led_en`, `led_gpio`, `led_ws`, `led_actlow`) with a **Status LED** card on `/` offering board presets (`GPIO 48 — N16R8 / N8R8 / SuperMini`, `GPIO 38 — DevKitC v1.1`, `GPIO 21 — ESP32-S3-Zero`, `Disabled`, `Custom...`) and driver mode selection (`WS2812 RGB`, `Plain GPIO active high/low`, `Disabled`).
- **Default `GPIO48` & Octal PSRAM pin safety** (`Kconfig.projbuild`, `sdkconfig.defaults`, `led_status.c`): switched the default LED pin to `GPIO48` so one binary works out-of-the-box on ESP32-S3 N16R8 / N8R8 / SuperMini boards, and updated `led_status_pin_is_safe()` to reject GPIO `33..37` (reserved for Octal PSRAM/Flash on N8R8/N16R8) alongside strapping (`0, 3, 45, 46`), USB (`19, 20`), SPI flash (`26..32`), and UART0 (`43, 44`).
- **CalVer versioning (`2026.12.0-beta1-gmg`)**: updated `CMakeLists.txt` version regex to support CalVer `-gmg` and `-betaN-gmg` suffixes stamped into `PROJECT_VER`.
- **Automatic OTA rollback (`CONFIG_BOOTLOADER_APP_ROLLBACK_ENABLE=y`)**: enabled bootloader-level OTA rollback (`sdkconfig.defaults`), added boot/runtime health verification in `main.c` (rolls back automatically if saved Wi-Fi or HTTP server fails on first boot after an OTA update, or confirms after 15s of stable STA + HTTP connectivity; unprovisioned portal boots confirm once the portal HTTP server is up), and surfaced running partition + pending-verify state in `/status` and `/ota` (`http_server.c`).
- **Unified CI & release workflow** (`.github/workflows/build.yml`, `release.yml`, `pages.yml`, `build_flasher_manifests.py`): updated CI to build the single unified ESP32-S3 image, assert `GPIO48` + rollback enabled, and stage `esp-apc-<ver>-factory.bin`, `esp-apc-<ver>-ota.bin`, and `SHA256SUMS.txt`.

### Critical Bug Fixes
- **No boot loop on empty/invalid MQTT URL** (`mqtt_manager.c`, `main.c`): `mqtt_init()` validates `broker_url`, normalizes empty credentials to `NULL`, cleans up failed client starts, and returns non-fatally so `app_main()` keeps the Web UI and USB Host alive when MQTT is unconfigured or invalid.
- **USB Host transfer lifecycle & memory safety** (`usb_host_manager.c`): replaced the shared `transfer_done` binary semaphore and `xSemaphoreGiveFromISR` callback misuse with per-transfer `usb_xfer_ctx_t` state; deferred freeing of timed-out EP0 control URBs to the callback (`ctx->abandoned`); unified control transfers in `usb_control_transfer_sync()` with `actual_num_bytes` underflow guards; added bounds checking in `get_string_descriptor()`; pumped both library and client events in `read_hid_report()` with endpoint `0x81` `halt`/`flush`/`clear` cancellation on timeout; claimed interface before marking device connected and moved `DEV_GONE` interface release / device close safely to task context.
- **HID parser & simulation task safety** (`apc_hid_parser.c`, `main.c`): fixed `log_hex_dump()` stack buffer bounds (`ascii_str`), guarded report `0x60` (`length >= 3`), replaced `strncpy` with `strlcpy` and added NULL/zero guards in `apc_hid_format_status()`; added `apc_hid_set_metrics()` and fixed `simulate_ups_data_task()` (with a 4096-byte stack) instead of feeding struct bytes to `apc_hid_parse_report()`.

### Concurrency, MQTT & Network Fixes
- **Thread-safe metrics & disconnect invalidation** (`apc_hid_parser.c`, `hid_debug.c`, `usb_host_manager.c`): added `metrics_mutex` with `apc_hid_get_metrics_snapshot()` and `apc_hid_invalidate_metrics()` (called on `DEV_GONE` to stop stale publishes), plus `hid_debug_init()` and `hid_debug_copy_descriptor()`.
- **USB HID polling & descriptor edge cases** (`usb_host_manager.c`): added `need_initial_poll` for immediate feature polling on hot-plug and fixed `generic_decode()` when `!pdc_map.uses_report_ids`.
- **MQTT discovery & clean build** (`mqtt_manager.c`, `main.c`): added `json_escape()` and bounded `snprintf` payload assembly in `mqtt_publish_discovery()`, removed the `-Wunused-variable` warning in `mqtt_event_handler()`, and re-publishes Home Assistant discovery on reconnect or once real USB identity strings arrive.
- **DNS Hijack, Wi-Fi scan & HTTP Server hardening** (`dns_hijack.c`, `wifi_manager.c`, `http_server.c`): guarded truncated DNS queries and fixed socket close-race in `dns_hijack_stop()`; added NULL guard in `wifi_is_connected()`, exact SSID deduplication (`strcmp`), and clamped `snprintf` in `scan_json_escape()`; added HTML escaping in `/status`, 1024-byte looped POST body reading in `/save`, hex validation in `url_decode()`, looped suffix matching in `get_form_value()`, bounded OTA recv timeout retries, and clamped `/hid` hex dumps.

### Build Artifacts (`2026.12.0-beta1-gmg`, ESP32-S3 4 MB A/B OTA)
- **`esp-apc-2026.12.0-beta1-gmg-factory.bin`** (first USB install / full flash at `0x0`, includes rollback-enabled bootloader + A/B partition table + app): `1,210,768 B` (`0x127990`)
- **`esp-apc-2026.12.0-beta1-gmg-ota.bin`** (OTA app update via Web UI / `curl`): `1,079,696 B` (`0x107990`, 45% free in `0x1e0000` OTA slot)
- **`SHA256SUMS.txt`**: SHA-256 checksums for both binaries

## v1.16.3

### A board no longer drops off the network for good after a WiFi outage

When WiFi went away, a board retried ten times back to back and then gave up,
and nothing ever tried again. A router reboot outlasts ten quick retries, so
every board stayed offline (no MQTT, no web page, Home Assistant showing
`unknown`) until someone unplugged it and plugged it back in.

Now, once a board has joined the network, a lost connection is retried forever,
1 s after the drop and then doubling up to once a minute, and MQTT reconnects on
its own once WiFi is back. Nothing else changes: at boot, a board that cannot
join its saved network still falls back to the setup portal after the usual
retries, which is how a wrong WiFi password gets fixed without a cable.

## v1.16.2

### Flash from a browser

There is now a web flasher at
[hms-homelab.github.io/hms-esp-apc](https://hms-homelab.github.io/hms-esp-apc/).
Plug a board in, open the page in Chrome or Edge, pick the board and click a
button. No clone, no ESP-IDF, no 2GB download. It uses Web Serial through
[ESP Web Tools](https://esphome.github.io/esp-web-tools/), so the firmware never
leaves the browser.

`scripts/flash-mac.command` still exists and is still the way to flash a
modified tree; it is no longer the way to hand a board to somebody else.

Supporting changes:

- CI now builds **both board profiles** on every release. The N8R8 DevKitC-1
  profile was previously only reachable by building it yourself, which meant no
  prebuilt image existed for that board. Releases gain
  `hms-esp-apc-<version>-n8r8.bin` and `hms-esp-apc-<version>-n8r8-merged.bin`;
  the existing asset names are unchanged
- The build asserts each profile's resolved `CONFIG_STATUS_LED_GPIO` (21 for the
  default, 48 for N8R8). A wrong LED pin binds without error and simply lights
  nothing, so it cannot be caught by the build succeeding
- The Pages deploy copies release images onto the site rather than linking them.
  GitHub serves release assets without an `Access-Control-Allow-Origin` header,
  so a browser cannot fetch them cross-origin

No firmware change. The images this release's page serves are byte-identical to
what the same tag produced before, apart from the LED pin in the N8R8 variant.

## v1.16.1

### OTA is broken and this release does not fix it

Rolling v1.16.0 to the fleet failed on every board. The transfer dies after
roughly 130-138KB and the board reboots. **The cause is still unknown**, and
nothing here should be read as a repair — what this release adds is the
instrumentation needed to find it, because the previous failure left no evidence
at all.

What is established:

- It is **not** image size. A 256KB image fails the same way as a 1046KB one, so
  the duration of the up-front erase in `esp_ota_begin()` cannot be responsible
- It is **not** the `OTA_SIZE_UNKNOWN` bug fixed in v1.14.3. Both boards tested
  run v1.15.x and carry that fix
- The "dies around 130KB" signature is **not diagnostic**. That number is the
  client's own TCP buffering, so every mid-transfer death looks identical from
  the far end regardless of what killed the board
- It looks like a regression in v1.15.x: OTA worked at ~1MB on v1.14.x

Failed attempts are harmless. `esp_ota_abort()` recovers cleanly and a board
keeps running its existing firmware.

- **The boot banner reports why the last reset happened**, naming panics,
  interrupt and task watchdogs, and brownouts. A board that restarts on its own
  said nothing over the network — the ROM prints its reason to UART only — so
  there was no way to tell those causes apart. This is the measurement that
  should identify the fault
- **Uploads log progress every 128KB**, with byte count and elapsed time. The
  log ring is 80 lines and the HID output overwrites it within about ten
  seconds, so a failed attempt was always gone before `/status` could be fetched
- `esp_ota_begin()` now uses `OTA_WITH_SEQUENTIAL_WRITES`, erasing each sector
  immediately before writing it rather than taking the whole erase up front.
  Defensible on its own merits, but **unproven against this failure**

### Flashing on a Mac without a toolchain

- **New `scripts/flash-mac.command`.** Double-click it in Finder, or run
  `bash scripts/flash-mac.command`. It installs the Apple command line tools and
  ESP-IDF, builds the firmware, finds the board on USB, flashes it, and explains
  how to get it onto WiFi. No Homebrew required — the ESP-IDF installer brings
  its own compiler, cmake and ninja. Every step is idempotent, so it is safe to
  run again after a failure
- Boards are identified by **USB vendor, not device name**. On this hardware the
  CH343 UART bridge and the chip's own USB port both enumerate as
  `/dev/cu.usbmodem*`, so the name alone cannot tell them apart, and flashing
  through the wrong one fails once the firmware claims that port for the UPS
- **New `sdkconfig.n8r8.defaults`**, a board profile for ESP32-S3-WROOM-1 N8R8
  DevKitC-1 clones. It differs from the repository default only in the status
  LED pin: GPIO48 rather than the ESP32-S3-Zero's GPIO21
- The status LED options in `Kconfig.projbuild` now list the pin for each known
  board. The comment there previously described a SuperMini and named GPIO48
  while the default was 21, which was a leftover from a misidentified board.
  Binding the wrong pin succeeds silently and lights nothing, so this is worth
  stating precisely

## v1.16.0

- **The config portal picks the network from a list.** The SSID was a free-text
  box, so onboarding meant typing a network name by hand on a phone, exactly,
  from memory. It is now a dropdown that fills itself when the page loads, with
  the strongest network already selected. An **Other network...** entry reveals a
  text box, because a hidden network still has to be typed
- The scan runs **once, in STA-only mode, before the SoftAP starts serving**, and
  the result is cached. There is one radio: scanning after the access point is up
  drags it off its channel for seconds, so the AP appears slowly and drops the
  client that triggered the scan. `GET /scan` is a read of that cache and returns
  immediately
- A saved SSID that is in range wins over the strongest one. Without that, simply
  opening the page and pressing Save would move an already-configured board onto
  whichever neighbouring network happened to be loudest
- **The portal is ordered WiFi, MQTT, then everything else.** WiFi first because
  on a fresh board it is the only card that matters and the rest needed
  scrolling past on a phone; Device Identity moved below both, as its defaults
  are MAC-derived and work untouched
- Raised `max_uri_handlers` from 8 to 12. Seven routes plus the portal catch-all
  had it sitting exactly on the limit, where one more route would have failed to
  register at start-up and simply 404'd with nothing in the log to say why

## v1.15.1

- **`/hid` reported a stale VID:PID after the UPS was unplugged.** `DEV_GONE`
  cleared `attached_is_power_device` but not the IDs, so the page showed the
  departed device's `051D:0002` next to `power device = no`. That reads as "the
  attached device is not a UPS" when it means "nothing is attached", and it sent
  a debugging session chasing a regression that did not exist. Now clears both
  and prints `(nothing attached to the USB host port)`
- Shadow decode validated live on hardware for the first time, against a
  Back-UPS XS 1000M (serial 0B2222N10328): all 12 compared rows agree, zero
  DIFF. `battery_charge` 100%, `battery_runtime` 2224s, `battery_voltage`
  13.71V, `input_voltage` 119V, `load_percent` 16%, `nominal_power` 600W, and
  all six status flags. This is a second physical unit from the one whose
  descriptor was captured for the replay tests, and it parses to the same 105
  fields

## v1.15.0

Decode is now driven by the device's own HID report descriptor instead of bit
positions reverse-engineered from one specific APC. **Shadow mode: MQTT still
publishes the hand-written parser's numbers.** The new path runs alongside it and
is visible on `/hid` for comparison; nothing published has changed yet.

- **New `hid_pdc.c`, a HID report descriptor walker.** Parses the descriptor into
  a field table of (report ID, usage path, bit offset, bit size, logical range,
  unit exponent). Report IDs are assigned arbitrarily by each vendor's firmware,
  so "report `0x16` is PresentStatus" was only ever true of the one APC it was
  read off. No ESP-IDF dependencies, so it compiles natively for tests
- **New `ups_map.c`, usage path to metrics.** Matches on (ancestor collection,
  leaf usage), because `Voltage` (`0x84:0x30`) means battery voltage under
  PowerSummary, mains under Input and output under Output. Equivalent to NUT's
  hid2nut tables
- Scaling now comes from the descriptor's declared unit exponent rather than the
  magic `/100.0f` and `/10.0f` divisors scattered through `apc_hid_parser.c`
- **Scaling also applies the Unit field's dimensional scale, which is not
  optional.** HID's SI Linear system is centimetre-gram-second, so a volt in HID
  units is `10^-7` V. The deployed Back-UPS XS 1000M declares Unit Exponent 5 on
  its battery voltage and expects the reader to add `-7`; that is how raw 1371
  becomes 13.71 V. Applying the exponent alone read it as 137100000 V. Caught by
  replaying the real 1049-byte descriptor off a live board, which is precisely
  what a hand-written test descriptor cannot expose, since writing one means
  choosing the exponent yourself
- Identity strings resolve through the string index the descriptor names, rather
  than a hardcoded index table. Decoding that index as an enum is what once
  reported `NiMH` on a lead-acid UPS
- **The VID/PID gate is gone.** Admission is now "exposes a HID interface", and
  the real test is whether the descriptor declares Usage Page `0x84` (Power
  Device). Any UPS that implements the class correctly is decoded with no new
  code, APC and Tripp Lite alike. A PID table never could answer that question
- **`poll_reports[]` is no longer hardcoded.** The Feature report IDs to poll are
  derived from what this device actually declares and this firmware actually
  maps. The old list remains as a fallback if the descriptor cannot be read
- `/hid` gains the parsed field table, a side-by-side of both decodes with `DIFF`
  markers, and the attached VID:PID with whether it is a Power Device at all.
  That last part identifies unknown hardware without needing a NUT box: a device
  that enumerates as HID but declares no `0x84` page is usually a USB-to-serial
  bridge speaking Megatec/Q1 ASCII, which this firmware cannot decode and now
  releases instead of polling forever
- `test/extract_hid.py` + `test/hid_replay.c` replay a captured `/hid` page (real
  descriptor, real report bytes) through the new decode on the host. Validated
  against a live Back-UPS XS 1000M: charge 98%, runtime 18763s, battery 13.71V,
  nominal 12.00V, input 121V, 600W, transfer 88/139V, and all eight status flags
  match what that same board's hand-written parser reported
- Host test harness in `test/hid_pdc_test.c`, 107 assertions, no board required:
  `cc -Wall -Wextra -I../main -o /tmp/t hid_pdc_test.c ../main/hid_pdc.c ../main/ups_map.c`
  Covers the exact PresentStatus bit order v1.14.1 arrived at by hand, plus what
  hand-decoding never had to handle: sign extension, constant padding that must
  advance the bit cursor without being stored, per-report cursor isolation, and
  Push/Pop. Includes 199 truncations and 3168 byte mutations of the descriptor,
  clean under `-fsanitize=address,undefined` (a malformed descriptor must not
  crash a board whose USB port is the UPS link and therefore has no console)

## v1.14.3

- **Fix OTA rebooting the device mid-upload.** `esp_ota_begin()` was called with
  `OTA_SIZE_UNKNOWN`, which erases the *entire* partition. `ota_0` is `0x1E0000`
  (1.875 MB), and erasing more than ~1280K takes over 5s, tripping the default
  task watchdog (espressif/esp-idf#578). Passing the real `content_len` erases
  only the sectors needed
- The failure looked like a network timeout and was not: the client keeps
  filling TCP buffers while the device is blocked in the erase, so uploads died
  around 130 KB after ~20s instead of at byte zero. Confirmed it was a reboot by
  watching the `/status` log ring go from 75 lines to 0 across an attempt
- Retrying did not help, because every attempt restarts the full erase
- Lift WiFi power save for the duration of an OTA (`wifi_power_save_boost`) and
  restore it after. The IDF default `WIFI_PS_MIN_MODEM` sleeps the radio between
  DTIM beacons, which held uploads to ~6 KB/s. Measured after: **61.7 KB/s, a
  full 1 MB image in 17s on the first attempt**
- Add `CONFIG_WIFI_PS_NONE` to disable power save permanently, for mains-powered
  boards that want low latency and can afford ~40-80mA continuous
- OTA read buffer 2048 -> 4096, matching the flash sector size


## v1.14.2

- Add a status LED: solid red once WiFi is joined, slow red pulse (1s on / 1s off) while it is not. In practice the LED is initialised after the 10s boot delay and a normal join takes a couple of seconds, so what you see is dark, then solid; the pulse is really only visible when a join is failing or the config portal is up, which is when it matters
- The LED is the onboard WS2812. This board is an **ESP32-S3-Zero**, so it sits on **GPIO21** (the ESP32-S3 SuperMini's GPIO48 is a different board and lights nothing here)
- Pin and driver are Kconfig options (`STATUS_LED_GPIO`, `STATUS_LED_WS2812`, `STATUS_LED_ACTIVE_LOW`, `STATUS_LED_ENABLED`) so other boards can point elsewhere or compile it out
- Add `GET /led` to rebind and test the LED at runtime: `?gpio=21&ws=1&r=255&g=0&b=0` holds a colour, `?from=1&to=48&level=1` drives a range of pins for locating an unknown indicator, `?auto=1` resumes the status pattern. These boards lose their serial console to USB host mode, so finding an LED pin would otherwise cost a reflash per guess
- Note the range sweep only finds plain GPIO LEDs; an addressable WS2812 ignores a static level and needs the RMT timing, so use `?gpio=N&ws=1` to test those
- Guard the strip handle with a mutex: rebinding from the HTTP task while the LED task was mid-refresh freed the handle underneath it and wedged the httpd worker, leaving the board pingable but serving nothing (and therefore un-OTA-able)
- Add the `espressif/led_strip` dependency and commit `dependencies.lock`; ignore `managed_components/`

## v1.14.1

Decode fixes, all verified against the device's own HID report descriptor rather than assumed layouts.

- Fix permanently-asserted `LB`: the `0x16` PresentStatus bit map was shifted one position, so `BatteryPresent` — set on every healthy UPS that has a battery — was read as low battery. Correct order is Charging, Discharging, ACPresent, BatteryPresent, BelowRemainingCapacityLimit, ShutdownImminent, RemainingTimeLimitExpired, CommunicationLost, NeedReplacement, Overload, VoltageNotRegulated. Read as 16-bit so NeedReplacement and Overload are reachable at all
- Fix `0x06`: it is three byte-wide fields (Charging, Discharging, APCStatusFlag), not a bitfield. The old code read the vendor byte as status bits, so `0x06` and `0x16` fought over the same flags and the status string flapped between `OL` and `OL CHRG LB`
- Unswap beeper and self-test: `0x18` is `AudibleAlarmControl`, `0x21` is `Test`. Self-test previously reported "Test passed" on a UPS that had never run one
- Fix `0x36`: it is `APCLineFailCause` (the last transfer reason), not input frequency — this UPS exposes no frequency usage anywhere
- Fix `0x13` (`ACPresent`, was published as `delay_reboot=1`) and `0x14` (`BelowRemainingCapacityLimit` + `ShutdownImminent`, was read as a shutdown delay)
- Add `0x40`/`0x41`, the real `APCDelayBeforeReboot` / `APCDelayBeforeShutdown`, and poll them
- Fix `0x17`: `RemainingTimeLimit`, not a reboot timer. Drop the `reboot_timer` sensor — this UPS declares no `DelayBeforeReboot` usage
- Stop publishing `0x10` and `0x12` (`CapacityGranularity2`/`1`) as beeper status and runtime threshold
- Decode manufacture dates with the packed HID/SBS format (`(year-1980)<<9 | month<<5 | day`); `battery_mfr_date` now reads `2022/05/26` instead of `21690 days`
- Read identity from USB string descriptors, which the HID report descriptor only references by index: manufacturer, model, serial, firmware revision, and battery chemistry. `battery_type` was reporting `NiMH` on a lead-acid UPS because the string index (4) was being decoded as a chemistry enum; it now reads `PbAc`
- Strip APC's space padding and split the firmware revision out of `iProduct` (`"Back-UPS XS 1000M FW:945.d11 .D USB FW:"`)
- Use the real manufacturer and model in the Home Assistant discovery payload instead of hardcoded strings; publish `firmware_version` and `ups_serial`
- Add `hid_debug.c/.h` and `GET /hid`: fetches the HID report descriptor at enumeration and keeps the last raw payload of every report ID, tagged interrupt vs feature. These boards have no serial console once wired to the UPS — their native USB is the host link — so this is the only way to see what the device actually sends

## v1.14.0

- Add SoftAP config portal with a catch-all DNS hijacker (`dns_hijack.c`): open AP `APC-XXXX` at `192.168.4.1`, any hostname resolves to the config page
- Portal comes up in two cases: no config saved in NVS, or the saved network refuses association after `WIFI_MAX_RETRY` (10) attempts
- Replace the reboot-loop on WiFi failure — an unreachable or renamed network no longer needs a USB reflash to recover
- Track whether a real SSID was ever saved (`app_config_t.provisioned`) so a blank NVS boots straight to the portal instead of trying the compiled-in Kconfig SSID
- Split WiFi bring-up into `wifi_manager_init()` / `wifi_connect_sta()` / `wifi_start_portal()`; both netifs are created up front so the AP can be raised without restarting the driver
- Fix POST `/save` failing from a browser with 431 "header too long": raise `CONFIG_HTTPD_MAX_REQ_HDR_LEN` from the 512-byte default to 2048 (curl worked, browsers did not)
- Change the default publish interval to 60s in `sdkconfig.defaults`, which was still overriding the 60s Kconfig default with 10s

## v1.13.0

- Add OTA firmware updates over HTTP: "Firmware Update" card on the web UI uploads a `.bin` (POST `/ota`) via `esp_ota`, writes the inactive slot, verifies, sets boot, and reboots
- Switch to 4MB flash with a dual-OTA (A/B) partition table (`partitions.csv`: nvs, otadata, phy_init, ota_0, ota_1)
- Single source of truth for the firmware version (`version.h`), shown on the config page
- Note: the first OTA-capable image must be flashed over USB once per board to lay down the A/B partition table; subsequent updates are over-the-air

## v1.12.0

- Add editable Device Identity in the web config UI: friendly name and device ID slug
- Friendly name sets the Home Assistant device display name (was hardcoded `APC UPS (MAC)`)
- Device ID slug overrides the MAC-derived id (`apc_ups_<slug>`); blank keeps the MAC default
- Persist both to NVS; sanitize slug to MQTT-safe chars and strip JSON-breaking chars from the name

## v1.11.0

- Add web configuration UI at `/` for WiFi, MQTT, and publish interval settings
- Add live status and serial logs page at `/status` with auto-refresh
- Add NVS-based config persistence (survives reboots, Kconfig defaults as fallback)
- Refactor `wifi_init_sta()` and `mqtt_init()` to accept runtime parameters
- Change default publish interval from 10s to 60s

## v1.10.0

- Switch to DHCP for multi-device support

## v1.9.0

- Fix battery low charge threshold and remove unavailable sensors

## v1.7.1

- Fix unknown metrics and add missing sensors
