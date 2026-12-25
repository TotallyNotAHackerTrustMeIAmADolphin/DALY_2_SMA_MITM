---
name: bridge-diagnostics
description: Diagnose the bridge or change its diagnostics - boot log, core dumps, OTA rollback and confirmation, the 10-minute health log, WiFi event logging.
---

# Diagnostics runbook

- **Boot:** `logBootDiagnostics()` runs right after the SD logger starts,
  before the tasks — logs `esp_reset_reason()`, running ELF sha256, OTA
  partition/state, any rollback notice, core dump summary.
- **Core dumps:** `GET /api/coredump/summary` (JSON) then `GET
  /api/coredump` (raw) — summary must register first: AsyncURIMatcher's
  plain-string match also matches `"<uri>/..."` and would swallow it
  otherwise. Decode with the matching `firmware.elf`: `espcoredump.py
  info_corefile -t raw -c coredump.bin firmware.elf`. 404 = no dump, 409 =
  fails CRC. Keep every deployed build's ELF.
- **OTA rollback:** see `docs/adr/0002-...md`. While pending, a second OTA
  is refused - wait for `[SYS] Firmware confirmed ...`, or reboot to roll
  back. Confirmation needs WiFi, fresh BMS data and a recently acknowledged
  CAN frame, so the inverter must be on (#142). Only works if the
  bootloader was USB-flashed from a rollback-enabled core.
- **Health:** every 10 min, `logHealth()` samples heap, per-task stack
  (`loop`/`BMS_Task`/`CAN_Task`/`SD_LogTask`/`async_tcp`/`arduino_events`),
  SD drop/failure counters, WiFi RSSI — logs only when `HealthLog::decide()`
  returns a reason: boot baseline, `STACK LOW` (<512B), `TASK GONE`, a
  stack/heap/largest-block regression past threshold, `SD DROPS` (any
  increase), or a 24h heartbeat. Never reintroduce an unconditional
  periodic line.
- **WiFi:** `wifiEventHandler()` only records transitions into the WiFi
  event latch; `drainWifiEvents()` in `loop()` emits `[WIFI]
  Disconnected`/`Reconnected`/`Lost IP address`, edge-triggered.
