# Flashing Firmware with `esptool`

Step-by-step instructions to flash **ESP32 - APC UPS** onto an ESP32-S3 board over USB using `esptool`.

> [!NOTE]
> Use **`esp-apc-<version>-factory.bin`** for USB flashing. It is the full merged image (bootloader with OTA rollback + partition table + `ota_data` + application) written at offset `0x0`.
>
> For boards already running the A/B firmware layout, use **`esp-apc-<version>-ota.bin`** over the network instead (Web UI `/` -> **Firmware Update**, or `POST /ota`).

---

## 1. Prerequisites

- **Python 3** installed (`python3 --version` on macOS/Linux, `python --version` on Windows)
- A **USB data cable** (charge-only cables will not enumerate a serial port)
- An **ESP32-S3** board (e.g., N16R8, N8R8, DevKitC-1, SuperMini, or S3-Zero)
- Firmware files from [GitHub Releases](https://github.com/gabrielemur/ESP32-APC-UPS/releases):
  - `esp-apc-<version>-factory.bin`
  - `SHA256SUMS.txt` *(optional, recommended for verifying the download)*

### Install `esptool`

**Windows (PowerShell):**

```powershell
python -m pip install --upgrade esptool
```

**macOS / Linux:**

```bash
python3 -m pip install --upgrade esptool
```

Verify the installation:

```bash
python3 -m esptool version
```

*(On Windows, use `python -m esptool version`. Calling `python -m esptool` works even when the `esptool.py` wrapper is not in your `PATH`.)*

---

## 2. Verify the Downloaded Image (Optional)

In the folder containing `esp-apc-<version>-factory.bin` and `SHA256SUMS.txt`:

**Linux:**

```bash
sha256sum -c SHA256SUMS.txt --ignore-missing
```

**macOS:**

```bash
shasum -a 256 -c SHA256SUMS.txt --ignore-missing
```

**Windows (PowerShell):**

```powershell
Get-FileHash .\esp-apc-<version>-factory.bin -Algorithm SHA256
```

Compare the printed hash with the line for `esp-apc-<version>-factory.bin` in `SHA256SUMS.txt`.

---

## 3. Connect the Board to the Correct USB Port

- **Single USB-C boards** (e.g., **ESP32-S3 SuperMini**, **ESP32-S3-Zero**): plug directly into the onboard USB-C port.
- **Dual USB-C boards** (e.g., **ESP32-S3 N16R8**, **N8R8**, **DevKitC-1**): plug your PC into the **UART bridge port** (`0x1A86` WCH / CH34x or `0x10C4` Silicon Labs / CP210x), typically labelled `USB` or `UART` depending on the clone. Leave the native Espressif USB OTG port (`0x303A`) for the UPS.

### USB-to-Serial Drivers & Permissions

- **Windows**: if the board does not appear under *Ports (COM & LPT)* in Device Manager, install the driver for your bridge chip (**CH340/CH343** from WCH, or **CP210x** from Silicon Labs).
- **Linux**: if flashing fails with `Permission denied`, add your user to the serial group and re-login:
  ```bash
  sudo usermod -aG dialout "$USER"
  ```
  *(On Arch-based distributions, the group is usually `uucp` instead of `dialout`.)*
- **macOS**: modern macOS includes drivers for most CP210x and CH34x bridges; if a board does not show up, install the official CH34x or CP210x VCP driver.

---

## 4. Find the Serial Port

Plug the board in and run the command for your OS (compare before/after unplugging if multiple ports appear):

**Windows (PowerShell):**

```powershell
[System.IO.Ports.SerialPort]::GetPortNames()
```

Example output: `COM5`.

**macOS:**

```bash
ls /dev/cu.usb*
```

Example output: `/dev/cu.usbmodem1101` or `/dev/cu.usbserial-0001`.

**Linux:**

```bash
ls /dev/ttyACM* /dev/ttyUSB* 2>/dev/null
```

Example output: `/dev/ttyACM0` or `/dev/ttyUSB0`.

---

## 5. Put the Board in Download Mode (If Needed)

Most boards with a UART bridge reset into download mode automatically. If `esptool` stalls at `Connecting...`, or if you are flashing a **single-port board** where USB Host takes over `GPIO19`/`GPIO20` after the 10-second boot delay:

1. Press and **hold** the **`BOOT`** button.
2. Tap and release the **`RESET`** (or `EN`) button.
3. Release the **`BOOT`** button.

---

## 6. Erase Flash (Optional — Recommended for Clean Installs)

Erasing removes any previous firmware, partition layout, and NVS data. Skip this step if you only want to overwrite from `0x0` directly.

> [!WARNING]
> Both `erase_flash` and writing `-factory.bin` at `0x0` **wipe NVS settings (`0x9000`)**. You will need to re-enter Wi-Fi, MQTT, identity, and Status LED settings in the `APC-XXXX` setup portal afterward.

Replace `<PORT>` with the port found in step 4:

**Windows (PowerShell):**

```powershell
python -m esptool --chip esp32s3 -p COM5 erase_flash
```

**macOS / Linux:**

```bash
python3 -m esptool --chip esp32s3 -p /dev/ttyACM0 erase_flash
```

---

## 7. Flash the Factory Image

Write `esp-apc-<version>-factory.bin` at offset `0x0`. Replace `<PORT>` and `<version>` with your actual values:

**Windows (PowerShell):**

```powershell
python -m esptool --chip esp32s3 -p COM5 -b 460800 write_flash 0x0 .\esp-apc-<version>-factory.bin
```

**macOS:**

```bash
python3 -m esptool --chip esp32s3 -p /dev/cu.usbmodem1101 -b 460800 write_flash 0x0 esp-apc-<version>-factory.bin
```

**Linux:**

```bash
python3 -m esptool --chip esp32s3 -p /dev/ttyACM0 -b 460800 write_flash 0x0 esp-apc-<version>-factory.bin
```

Wait until you see:

```text
Hash of data verified.

Leaving...
Hard resetting via RTS pin...
```

---

## 8. Reboot & Initial Setup

1. If the board does not reset automatically after flashing (common on single-port native USB boards), tap **`RESET`** once.
2. Wait ~10–15 seconds for the boot delay to finish.
3. With no saved Wi-Fi SSID in NVS, the board starts an open SoftAP named **`APC-XXXX`** (last two bytes of its MAC address).
4. Join `APC-XXXX` from your phone or PC and browse to **`http://192.168.4.1/`** (or follow the captive portal prompt).
5. Configure **Wi-Fi**, **MQTT Broker URL**, optional **Device Identity**, and your board's **Status LED** preset, then click **Save & Reboot**.
6. Connect the UPS to the native USB OTG port (`GPIO19`/`GPIO20` with `5V` + `GND`) as described in [Wiring & Powering](../README.md#wiring--powering).

---

## Troubleshooting

| Symptom | Likely Cause | Fix |
|---|---|---|
| `No such file or directory` / no port listed | Charge-only cable, wrong port, or missing USB-serial driver | Try a known data cable, use the UART bridge port on dual USB-C boards, or install CH34x / CP210x drivers |
| `Permission denied` (Linux) | User lacks access to `/dev/ttyACM*` or `/dev/ttyUSB*` | Run `sudo usermod -aG dialout "$USER"` (or `uucp` on Arch), then log out and back in |
| `Failed to connect to ESP32-S3` / stuck at `Connecting...` | Board did not auto-reset into ROM download mode | Hold `BOOT`, tap `RESET`, release `BOOT`, then rerun the command |
| `Serial data stream stopped` / MD5 mismatch | Unstable cable or baud rate too high | Lower the baud rate to `-b 115200` and try a shorter USB cable directly on a motherboard port |
| `Invalid image` after uploading `-factory.bin` in Web UI | `-factory.bin` was uploaded to `/ota` | Use `esptool` over USB for `-factory.bin`; only `-ota.bin` is accepted by the Web UI `/ota` endpoint |
| Board still boots into old firmware after `esptool` | Wrong offset or wrong file flashed | Confirm you flashed `esp-apc-<version>-factory.bin` at offset `0x0` (not `0x10000` or `0x20000`) |
| No serial port appears 10 s after boot | USB Host claimed `GPIO19`/`GPIO20` on a single-port board | Normal behavior — enter download mode manually with `BOOT` + `RESET` before running `esptool` |
| `No module named esptool` | `esptool` installed in a different Python environment | Run `python3 -m pip install --upgrade esptool` (or `python -m pip ...` on Windows) and invoke `python3 -m esptool` |
