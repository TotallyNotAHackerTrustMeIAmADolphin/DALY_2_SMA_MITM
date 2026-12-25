---
name: flash-bridge
description: Set up include/secrets.h, flash the board over USB or OTA, use the serial monitor, or build and publish the public installer image. Load before any upload.
---

# Flashing the bridge

Ask the user before every upload, USB or OTA. Never delegate one to a
subagent. The board controls a real battery.

- **First-time setup:** copy `include/secrets_example.h` to
  `include/secrets.h`, fill in `ssid`/`password` and the network block
  (`local_IP`, `gateway`, `subnet`, `primaryDNS`, `secondaryDNS`).
  Gitignored — never commit it or hardcode a network value into
  `src/main.cpp`/`platformio.ini` instead (`docs/adr/0002-...md`). Keep its
  globals `static` (a bare global has external linkage, fails to link a
  second TU).
- **Upload via USB:** `pio run -e lilygo-t-can485-usb -t upload` (esptool;
  `--upload-port /dev/ttyUSB0` to override autodetect). First flash, and a
  rollback-capable bootloader. Default env is OTA-only.
- **Upload via OTA:** `pio run -t upload`. `upload_port` comes from
  `include/secrets.h`'s `local_IP` via `scripts/extract_upload_ip.py` (a
  `pre:` build script) — `--upload-port <IP>` only to target a different
  device. Port 3232. Wait for `[SYS] Firmware confirmed ...` before the
  next OTA (see OTA rollback in the `bridge-diagnostics` skill).
- **Monitor:** `pio run -t monitor` (115200 baud)
- **Clean:** `pio run -t clean`
- **Public build:** `pio run -e public`, the image for other people's boards
  (`docs/adr/0003-...md`). Published with the browser installer by
  `.github/workflows/installer.yml`, by hand and only when the user asks.
