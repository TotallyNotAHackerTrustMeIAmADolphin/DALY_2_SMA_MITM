# Architecture

The rules every change must keep are in `CLAUDE.md`.

## Tasks and shared state

| Task/core | Responsibility |
|---|---|
| `bmsTask` (core 0) | Polls the Daly BMS over RS485 every ~2.4s, feeds `CellSmoother`, stores under `dataMutex`. |
| `canTask` (core 1) | Every 250ms: under `dataMutex`, calls `decide()`, writes `Decision` back; **outside** the lock, `inverter.sendStatus()` if `sendFrames`, then logs one-shot events. Also CAN RX/bus health every 50ms. |
| `loop()` (core 1) | OTA, SD telemetry every 10s, 10-min health log. |
| `async_tcp` | Async Web Server + SSE. |
| SD writer task | Queue-fed CSV/log writer (`SDLogger`). |
| WiFi setup task (core 1) | Public build only: answers the browser installer on the USB serial port. |
| WiFi event task | Records transitions into the WiFi event latch; no logging/I/O itself. |

**Boot order:** SD → config (`ConfigStore::load()`) → BMS+CAN drivers and
both tasks → `setupNetwork()` (~15s max) → OTA, web server → `netReady`.
BMS/CAN start first so the SMA isn't left without frames while WiFi
connects.

**Shared state:** `currentData` (`DashboardData`), `cfg` (`SystemConfig`),
`bmsLink`, `canLink` and `uiCommands` (written by `handleUIAction`, read by
`canTask`) are guarded by `dataMutex`. The WiFi event latch is the
lock-free exception.

## Module map

- `Glideslope.h` — CCL/DCL/isFresh/spreadFactor/toDeciAmps/toDeciVolts — `test_glideslope/`
- `StatusFrame.h` — `decide()` -> `Decision`, per-tick `canTask` logic — `test_statusframe/`, e2e `test_canpath/`
- `DalyFrames.h`+`DalyRS485.cpp` — Daly RS485, pure parser + UART adapter — `test_dalyframes/`
- `SMAFrames.h`+`SMA_CAN.cpp` — SMA/Victron CAN, pure codec + adapter — `test_smaframes/`
- `CellSmoother.h` — per-cell moving average, window `cfg.vSamples` (default 12) — `test_cellsmoother/`
- `BmsEvents.h` — `bmsTask`'s edge-triggered SOC/MOSFET/alarm detection — `test_bmsevents/`
- `RollbackConfirm.h` — OTA rollback decision behind `confirmImageIfReady()` — `test_rollbackconfirm/`
- `HealthLog.h` — `decide() -> Decision{reason, task}` for the health log — `test_healthlog/`
- `LocalClock.h` — the one wall-clock-valid check, used by `netLog()`, NTP wait, `SDLogger` — `test_localclock/`
- `ConfigForm.h` — pure `/save` parse/validate + change-log formatting — `test_configform/`
- `ConfigStore.h`+`.cpp` — NVS load/store; rejects a bad-typed/out-of-range value, logs the default used
- `SettingFormat.h` — `formatSettingFixed()` (decimals, a LIMIT) / `formatSettingValue()` (round-trip, a VALUE) — `test_settingformat/`
- `SystemConfig.h` — each member a `Setting<T>`; `set()` range-gates every write; `validate()` checks two-setting rules — `test_systemconfig/`
- `DashboardData.h` — live telemetry for the web UI/CAN TX plus Daly MOSFET/alarm fields, Arduino-free
- `TelemetrySchema.h` — ordered CSV column table — `test_telemetryschema/`
- `TelemetryJson.h` — SSE JSON via `BoundedWriter`, capped at `kPackCells` — `test_telemetryjson/`
- `SDLogger.cpp` — SD writer task; access via `sdMutex_`, never held for a whole file (downloads, graph and tail reads lock per chunk/batch, #135); decimation in `CsvDecimation.h`
- `WebDashboard.cpp` — `ESPAsyncWebServer` routes, SSE, `/forceCharge/on|off`/`/resetSMA`, `/api/logs/*` (guarded by `findLogFile()`); `saveConfig()` uses `ConfigForm`/`ConfigStore`
- `Diagnostics.cpp` — boot diagnostics, health log, OTA rollback, coredump routes (`bridge-diagnostics` skill)
- `ImprovSerial.h`+`WifiSetup.cpp` — public build's WiFi setup over USB, pure protocol + adapter — `test_improvserial/`; its 0 A defaults — `test_publicbuild/`
- `installer/index.html`, `scripts/make_installer.py` — the browser installer page and its packaging
- `pin_config.h` — LilyGO T-CAN485 pin map (`5V_EN` driven high for RS485/CAN)
- `main.cpp` — wiring: WiFi/NTP/OTA setup, two-core task split, `netLog`, mutex timeouts
