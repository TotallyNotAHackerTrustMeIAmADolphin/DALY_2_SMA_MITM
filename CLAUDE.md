# CLAUDE.md

Guidance for Claude Code when working in this repository. Keep this file to
what every session needs; details go into `docs/` or `.claude/skills/`.

## Project overview

Dual-core ESP32 firmware (PlatformIO/Arduino) acting as a Man-In-The-Middle
bridge between a **Daly Smart BMS** (RS485) and an **SMA Sunny Island
Inverter** (CAN), on a LilyGO T-CAN485 board. Instead of trusting the BMS's
coarse SOC-based current limits, it computes smooth Charge/Discharge Current
Limits (the "Glideslope") from cell voltages and reports those to the
inverter over CAN, alongside a live web dashboard.

Controls high-power charging/discharging of a real battery pack.
`include/Glideslope.h`, `include/StatusFrame.h` and the SMA CAN protocol
(`include/SMAFrames.h`/`src/SMA_CAN.cpp`) are safety-critical — verify any
change against `test/test_glideslope/`, `test/test_statusframe/` and
`test/test_canpath/`.

## Build and test

- **Build:** `pio run`, public image: `pio run -e public`. Changes to boot or
  networking must build in both.
- **Unit tests:** `pio test -e native`. **Never run `pio test` without
  `-e native`**: a device-side run would OTA-flash the test firmware over the
  live bridge.
- **Flashing** (`-t upload`, USB or OTA): never autonomous, never delegated.
  Ask the user before each upload and load the `flash-bridge` skill first.
- **Publishing the installer:** by hand and only when the user asks.

## Hard rules

- Cross-task fields: guard with `dataMutex` via RAII `MutexLock`
  (`include/MutexLock.h`) + a named `k...LockTimeout`, never raw take/give;
  decide/copy under the lock, log after release.
- `netOutMutex` (SSE log + telemetry) is innermost — never take another
  mutex while holding it. The WiFi event latch in `src/main.cpp` is
  lock-free (atomics), the one documented exception to `dataMutex`.
- Nothing using async TCP (web server, SSE) runs before `setupNetwork()`
  returns.
- Glideslope math lives only in `include/Glideslope.h`; add a
  `test/test_glideslope/` case per change.
- Hard cutoff/alarm gate use **raw** cell voltage; the taper between them
  uses **smoothed** — never swap (`docs/adr/0001-...md`).
- Maintenance mode (force charge) only caps the charge limit at `maintAmps`;
  it never raises it above the normal limit (cutoff, gate, taper, spread
  derating, `maxChargeA`).
- No current limit ever exceeds `maxChargeA`/`maxDischargeA`: the
  trickle/limp floor is capped at the maximum (#140).
- Every current limit goes through `toDeciAmps()`; CVL/DVL through
  `toDeciVolts()` — floor at 0, saturate at 65535, map NaN/negative to 0,
  never a bare `(uint16_t)` cast.
- Stale/missing/NaN cell-voltage or threshold data forces 0A
  (`Glideslope::isFresh`, via `decide()`).
- `cvMaxCharge`'s max is fixed at `kDalyOvervoltageV - kMinChargeMarginV`
  (3.550V) — never widen (`docs/adr/0001-...md`).
- No CAN frames until the BMS has delivered basic info + cell voltages at
  least once (`bmsLink.ready()`, #20).
- New `SystemConfig` setting = `Setting<T>` member + entry in `all()` +
  `!!LABEL_<key>!!`/`!!IN_<key>!!` in `config_html` (a native test checks
  both).
- Never pass a `Setting` to `netLog`/`logTo`/`printf` directly (varargs
  skip its `T` conversion) — `-Werror=format` makes that a compile error.
- Log a VALUE with `formatSettingValue()`, a LIMIT with
  `formatSettingFixed()` — never the reverse.
- Use `netLog(fmt, ...)`, or a `LogSink` wired to `netLogLine`
  (`include/LogSink.h`). Log edge-triggered, never periodic spam.
- CSV columns (`include/TelemetrySchema.h`) are always appended, never
  inserted earlier in the row.
- Keep `graphs_html` charts single-axis.
- `verifyRollbackLater()` must keep returning `true` (`docs/adr/0002-...md`).
- Secrets/network config: `include/secrets.h` only (gitignored; never commit
  it or hardcode its values elsewhere). The public build
  (`BRIDGE_PUBLIC_BUILD`) must never include it, and keeps its 0 A default
  limits (`docs/adr/0003-...md`). Never hand out a default-env binary: it
  contains the WiFi password.
- Both builds keep the settings in NVS namespace `bms-bridge`, and the
  installer never erases unless the user asks it to: updating a running
  board must keep its limits.
- `ESPAsyncWebServer`/`AsyncTCP` pinned exactly in `platformio.ini`; bump
  deliberately (#11, lwIP thread).

## Architecture in short

- `bmsTask` (core 0) polls the BMS, `canTask` (core 1) calculates the limits
  and sends CAN every 250 ms, `loop()` (core 1) does OTA, telemetry and health.
- **Boot order:** SD → config → BMS+CAN drivers and both tasks →
  `setupNetwork()` → OTA, web server. BMS/CAN start first so the SMA isn't
  left without frames while WiFi connects.
- **Shared state** under `dataMutex`: `currentData`, `cfg`, `bmsLink`,
  `canLink`, `uiCommands`.
- All tasks, and which module and test cover what: `docs/architecture.md`.
  Update it when adding a module.

## Engineering conventions

- If a proposed change is technically flawed, say so and explain why.
- Planning, root-causing and review stay in the main session. Every change is
  reviewed before merge, and each finding verified against the code. Load the
  `delegate-and-review` skill before dispatching subagents or reviewing.
- Issues live in GitHub Issues: `docs/agents/issue-tracker.md`, labels in
  `docs/agents/triage-labels.md`, domain docs in `docs/agents/domain.md`.
- Diagnosing the device, core dumps, rollback, health log: the
  `bridge-diagnostics` skill.
