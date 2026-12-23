#include <Arduino.h>
#include <array>
#include <atomic>
#include <cmath>
#include <WiFi.h>
#include <ArduinoOTA.h>
#include <time.h>

#include "pin_config.h"
#include "DashboardData.h"
#include "CellSmoother.h"
#include "ScalarSmoother.h"
#include "RollbackConfirm.h"
#include "StatusFrame.h"
#include "BmsEvents.h"
#include "DalyRS485.h"
#include "SMA_CAN.h"
#include "WebDashboard.h"
#include "ConfigStore.h"
#include "SDLogger.h"
#include "Diagnostics.h"
#include "MutexLock.h"
#include "Interval.h"
#include "LocalClock.h"
#include "LogSink.h"

// Wi-Fi credentials AND network config (static IP, gateway, subnet, DNS) -
// all in this one gitignored file, so a public checkout never reveals your
// home network layout. See secrets_example.h for the template.
//
// The public build (docs/adr/0003-...md) must never include it: its binary is
// handed to other people. It gets its network over USB instead.
#ifdef BRIDGE_PUBLIC_BUILD
#include <ESPmDNS.h>
#include "WifiSetup.h"
#else
#include "secrets.h"
#endif

// Single source of truth for the local time zone, used by both setup()'s
// early setenv("TZ", ...) and setupNetwork()'s configTzTime(), so the two
// can't drift apart.
constexpr const char *kTimeZone = "CET-1CEST,M3.5.0,M10.5.0/3";
constexpr const char *kHostname = "BMS-Bridge";

// --- GLOBAL INSTANCES ---
DalyRS485 bms(Serial2);
SMA_CAN inverter;
WebDashboard webUI(80);

SystemConfig cfg;
DashboardData currentData;
SemaphoreHandle_t dataMutex;

// Serializes netLog()'s SSE log channel and the SSE telemetry push, since
// netLog runs from bmsTask, canTask, loop() and the web server's task, and
// keeps log lines from interleaving. Innermost lock: never take another
// one while holding it.
SemaphoreHandle_t netOutMutex;
// Set once WiFi and the web server are up. Before that, netLog() only
// writes to Serial and the SD card.
volatile bool netReady = false;

// Per-cell moving-average smoother (bmsTask only) - see CellSmoother.h.
CellSmoother cellSmoother;
// Pack voltage/current moving-average smoothers (bmsTask only) - feed the
// display/telemetry fields; the raw read is stored alongside for the
// inverter (see pollBasicInfo()).
ScalarSmoother packVoltageSmoother;
ScalarSmoother packCurrentSmoother;

// Cross-task control state, guarded by dataMutex like currentData/cfg -
// see StatusFrame::BmsLink / CanLink / UiCommands for who writes what.
StatusFrame::BmsLink bmsLink;
StatusFrame::CanLink canLink;
StatusFrame::UiCommands uiCommands;

// How long each dataMutex/netOutMutex user waits before giving up. Every
// holder keeps the lock for microseconds (copies, no I/O), so these only
// bound the worst case; what a timeout costs differs per site:
// canTask skips a tick (the next one is 250 ms later), bmsTask drops one
// reading silently (the next one is ~2.4s later; stale data already forces
// 0A), loop() skips a check, netLog drops the SSE copy of a line (Serial
// and SD still get it).
constexpr TickType_t kNetOutLockTimeout = pdMS_TO_TICKS(50);
constexpr TickType_t kUiLockTimeout = pdMS_TO_TICKS(50);
constexpr TickType_t kBmsStoreLockTimeout = pdMS_TO_TICKS(50);
constexpr TickType_t kBmsCellStoreLockTimeout = pdMS_TO_TICKS(100);
constexpr TickType_t kBmsCfgReadLockTimeout = pdMS_TO_TICKS(20);
constexpr TickType_t kCanRxLockTimeout = pdMS_TO_TICKS(10);
constexpr TickType_t kCanTickLockTimeout = pdMS_TO_TICKS(20);
constexpr TickType_t kLoopLockTimeout = pdMS_TO_TICKS(20);

// --- CENTRAL LOGGING ---
// Serial + SSE only, no timestamp, no SD - netLog() below is the only
// caller. Nothing else may call this directly, or its line skips the SD log.
static void netOut(const char *line)
{
  Serial.print(line);
  if (netReady)
  {
    if (MutexLock lock{netOutMutex, kNetOutLockTimeout})
      webUI.broadcastLog(line);
  }
}

// printf format checking: a Setting<T> (or any wrong type) passed for a
// %d/%f is a compile warning instead of garbage in the log - varargs never
// apply Setting's conversion to T.
void netLog(const char *format, ...) __attribute__((format(printf, 1, 2)));
void netLog(const char *format, ...)
{
  char loc_res[256];
  va_list arg;
  va_start(arg, format);
  vformatLine(loc_res, sizeof(loc_res), format, arg);
  va_end(arg);

  struct tm timeinfo;
  bool haveClock = LocalClock::localNow(timeinfo);

  char final_res[350];
  if (haveClock)
  {
    char timeStr[64];
    strftime(timeStr, sizeof(timeStr), "[%d.%m.%Y %H:%M:%S] ", &timeinfo);
    snprintf(final_res, sizeof(final_res), "%s%s", timeStr, loc_res);
  }
  else
  {
    snprintf(final_res, sizeof(final_res), "[WAITING FOR NTP...] %s", loc_res);
  }

  netOut(final_res);
  SDLogger::logEvent(loc_res);
}

// The LogSink for every module: same timestamp/Serial/SSE/SD path as
// netLog(). SDLogger's writer task must never call it (it would recurse
// into its own queue).
void netLogLine(const char *line) { netLog("%s", line); }

// SSE telemetry push, serialized with netLog's network sinks (netOutMutex).
void pushTelemetry(const DashboardData &data, const TelemetryJson::LiveStatus &live)
{
  if (!netReady)
    return;
  if (MutexLock lock{netOutMutex, kNetOutLockTimeout})
    webUI.broadcastTelemetry(data, live);
}

// --- UI EVENT HANDLER ---
// Returns whether it applied (false = dataMutex busy); the route answers
// 200/503.
bool handleUIAction(UiAction action)
{
  bool applied = false;
  if (MutexLock lock{dataMutex, kUiLockTimeout})
  {
    applied = true;
    StatusFrame::applyUiAction(uiCommands, action);
  }

  const char *name = action == UiAction::ResetSma ? "Cluster reset" : "Manual Force Charge";
  if (!applied)
    netLog("[USER] %s ignored: state busy\n", name);
  else if (action == UiAction::ResetSma)
    netLog("[USER] Manual Cluster Reset Triggered.\n");
  else
    netLog("[USER] Manual Force Charge: %s\n", action == UiAction::ForceChargeOn ? "ON" : "OFF");
  return applied;
}

// Periodic work, in ms (Interval fires once more than the period passed).
constexpr uint32_t kCanRxPeriodMs = 50;          // canTask: bus health + RX drain
constexpr uint32_t kSmaTxPeriodMs = 250;         // canTask: status frames to the SMA
constexpr uint32_t kSdTelemetryPeriodMs = 10000; // loop(): one CSV row
constexpr uint32_t kHealthPeriodMs = 10UL * 60UL * 1000UL;
constexpr uint32_t kFirstHealthDeadlineMs = 60000; // first health sample even without NTP
constexpr uint32_t kConfirmCheckPeriodMs = 1000;   // OTA confirm, while it can still act

// --- CORE 0: BMS BACKGROUND TASK ---

// bmsTask's cadence: one cycle is the four Daly reads below with
// kInterFrameGapMs between them and kBmsCycleIdleMs after the last, about
// 2.4 s including the reads themselves.
constexpr uint32_t kBmsStartupDelayMs = 2000;
constexpr uint32_t kInterFrameGapMs = 100;
constexpr uint32_t kBmsCycleIdleMs = 2000;
// Part of that idle time, before the dashboard push: two canTask ticks and
// margin, so the pushed limit is calculated from this cycle's reading.
constexpr uint32_t kPushAfterPollMs = 600;
static_assert(kPushAfterPollMs > 2 * kSmaTxPeriodMs && kPushAfterPollMs < kBmsCycleIdleMs,
              "the push must wait for canTask and fit in the idle time");

// Everything bmsTask keeps between cycles.
struct BmsPollState
{
  // Edge-triggered SOC/MOSFET/alarm decisions - see include/BmsEvents.h.
  BmsEvents::State events;
  // cfg.vSamples as last read under the lock; kept if the lock is briefly
  // contended. Starts at the setting's default (def() never changes, so
  // reading it needs no lock).
  int vSamples = (int)cfg.vSamples.def();
};

// Each poll: read one Daly frame, decide/log its events outside the lock,
// then store it into currentData/bmsLink under dataMutex.

static void pollBasicInfo(BmsPollState &st)
{
  DalyBasicInfo info;
  if (!bms.readBasicInfo(info))
    return;

  // A Daly BMS recalibrates SOC to 100% on a "charge full" condition (or
  // occasionally jumps for other reasons); flag that as an event so an
  // abrupt CCL drop at the SMA can be lined up against it. Runs on the raw
  // read, before the smoothing below, so a real jump can't be masked by it.
  BmsEvents::Events ev = BmsEvents::decide(st.events, &info, nullptr, nullptr);
  if (ev.socJumped)
    netLog("[BMS] SOC jumped %.1f -> %.1f %% (Daly recalibration?)\n", ev.socFrom, ev.socTo);

  // Pack voltage/current feed no safety decision (Glideslope only ever
  // reads per-cell voltages) - smoothed with the same cfg.vSamples window
  // as the cell filter purely so the dashboard/CSV graphs aren't jittery.
  // The raw read is kept too (below) for what actually goes to the
  // inverter. SOC is left raw: the Daly's own SOC estimate is already
  // smooth.
  float smoothedVoltage = packVoltageSmoother.update(info.packVoltage, st.vSamples);
  float smoothedCurrent = packCurrentSmoother.update(info.packCurrent, st.vSamples);

  if (MutexLock lock{dataMutex, kBmsStoreLockTimeout})
  {
    currentData.packVoltage = smoothedVoltage;
    currentData.packCurrent = smoothedCurrent;
    currentData.packVoltageRaw = info.packVoltage;
    currentData.packCurrentRaw = info.packCurrent;
    currentData.packSOC = info.packSOC;
    bmsLink.lastBasicInfoMs = millis();
    bmsLink.haveBasicInfo = true;
  }
}

static void pollCells(BmsPollState &st)
{
  std::array<uint16_t, kPackCells> cellMv;
  if (!bms.readCellVoltages(cellMv.data()))
    return;

  if (MutexLock lock{dataMutex, kBmsCfgReadLockTimeout})
    st.vSamples = cfg.vSamples;

  // Moving average with reseed-on-window-change (CellSmoother.h, which also
  // clamps the window to its buffer).
  CellSmoother::Result r = cellSmoother.update(cellMv.data(), (int)cellMv.size(), st.vSamples);
  if (r.reseeded)
    netLog("[BMS] Cell filter seeded from current reading (window %d samples)\n", st.vSamples);

  if (MutexLock lock{dataMutex, kBmsCellStoreLockTimeout})
  {
    currentData.avgCellVoltage = r.avgV;
    currentData.minCellVoltage = r.minV;
    currentData.maxCellVoltage = r.maxV;
    currentData.minCellVoltageRaw = r.rawMinV;
    currentData.maxCellVoltageRaw = r.rawMaxV;
    // Smoothed spread (#24) drives Glideslope::spreadFactor(); raw spread is
    // diagnostics/telemetry only.
    currentData.cellSpreadMv = r.spreadMv;
    currentData.cellSpreadRawMv = r.rawSpreadMv;
    currentData.cellVoltages.assign(r.smoothedV, r.smoothedV + r.cells);
    bmsLink.lastCellMs = millis();
    bmsLink.haveCellData = true;
  }
}

// Dashboard push, once per cycle even when the reads failed or none ever
// worked, so the page sees the limits drop to 0 A and how old the values
// are, and can tell a silent BMS from a dead bridge (#139).
static void pushLiveData()
{
  DashboardData copy;
  TelemetryJson::LiveStatus live;
  if (MutexLock lock{dataMutex, kBmsStoreLockTimeout})
  {
    copy = currentData;
    uint32_t now = millis();
    live.ready = bmsLink.ready();
    live.fresh = bmsLink.fresh(now, cfg.bmsTimeout);
    live.ageS = bmsLink.ageMs(now) / 1000;
    live.manualForce = uiCommands.manualMaintForce;
    // canTask may be a tick behind; decide() gives 0 A for stale data.
    if (!live.fresh)
      copy.requestedCurrent = 0.0f;
  }
  else
    return;
  pushTelemetry(copy, live); // outside the lock
}

// The BMS's own hardware protection state. Edge-triggered logging only, so
// a stuck-on alarm doesn't spam the log queue, but still lines up an SMA
// fault against the BMS's own MOSFET/alarm timeline to the second.
static void pollMosfet(BmsPollState &st)
{
  DalyMosfetStatus mos;
  if (!bms.readMosfetStatus(mos))
    return;

  BmsEvents::Events ev = BmsEvents::decide(st.events, nullptr, &mos, nullptr);
  if (ev.chargeMosChanged)
    netLog("[BMS] Charge MOSFET %s\n", ev.chargeMosOn ? "ON" : "OFF - protection or BMS-initiated cutoff");
  if (ev.dischargeMosChanged)
    netLog("[BMS] Discharge MOSFET %s\n", ev.dischargeMosOn ? "ON" : "OFF - protection or BMS-initiated cutoff");

  if (MutexLock lock{dataMutex, kBmsStoreLockTimeout})
  {
    currentData.chargeMosOn = mos.chargeMosOn;
    currentData.dischargeMosOn = mos.dischargeMosOn;
  }
}

static void pollAlarms(BmsPollState &st)
{
  DalyAlarmStatus alarm;
  if (!bms.readAlarmStatus(alarm))
    return;

  // One line per changed bit (undefined bits still log, by byte.bit, so an
  // unexpected fault isn't swallowed); the first read after boot is the
  // baseline and logs nothing.
  BmsEvents::Events ev = BmsEvents::decide(st.events, nullptr, nullptr, &alarm);
  for (int b = 0; b < 7; b++)
  {
    for (int bit = 0; bit < 8; bit++)
    {
      if (!(ev.alarmChanged[b] & (1 << bit)))
        continue;
      bool set = alarm.rawBytes[b] & (1 << bit);
      const char *name = DalyFrames::kAlarmBitNames()[b][bit];
      if (name)
        netLog("[BMS] Alarm: %s %s\n", name, set ? "SET" : "CLEARED");
      else
        netLog("[BMS] Alarm: bit %d.%d %s\n", b, bit, set ? "SET" : "CLEARED");
    }
  }
  if (ev.faultCodeChanged)
    netLog("[BMS] Fault code %u -> %u\n", ev.faultCodeFrom, ev.faultCodeTo);

  if (MutexLock lock{dataMutex, kBmsStoreLockTimeout})
  {
    currentData.bmsProtectionActive = alarm.anyProtectionActive;
    currentData.cellOvervoltLevel1 = alarm.cellOvervoltLevel1;
    currentData.cellOvervoltLevel2 = alarm.cellOvervoltLevel2;
    currentData.packOvervoltLevel1 = alarm.packOvervoltLevel1;
    currentData.packOvervoltLevel2 = alarm.packOvervoltLevel2;
  }
}

void bmsTask(void *pvParameters)
{
  vTaskDelay(pdMS_TO_TICKS(kBmsStartupDelayMs));

  BmsPollState st;
  while (true)
  {
    pollBasicInfo(st);
    vTaskDelay(pdMS_TO_TICKS(kInterFrameGapMs));
    pollCells(st);
    vTaskDelay(pdMS_TO_TICKS(kInterFrameGapMs));
    pollMosfet(st);
    vTaskDelay(pdMS_TO_TICKS(kInterFrameGapMs));
    pollAlarms(st);
    vTaskDelay(pdMS_TO_TICKS(kPushAfterPollMs));
    pushLiveData();
    vTaskDelay(pdMS_TO_TICKS(kBmsCycleIdleMs - kPushAfterPollMs));
  }
}

// --- WIFI EVENT LOGGING ---
// Arduino's auto-reconnect handles the actual recovery silently; this just
// makes drops/recoveries visible in the SD log, edge-triggered (one line
// per transition, not per retry while the AP is unreachable).
//
// wifiEventHandler() (the WiFi event task, arduino_events, 4KB stack) writes
// the flags below; drainWifiEvents() (loop()) consumes them. Every flag is
// a std::atomic consumed via exchange, since the two tasks can genuinely
// race.
namespace
{
struct WifiLatch
{
  std::atomic<bool> connected{false};
  std::atomic<bool> everConnected{false};
  std::atomic<uint32_t> downSinceMs{0};

  std::atomic<bool> pendingDisconnect{false};
  std::atomic<uint8_t> disconnectReason{0};
  std::atomic<bool> pendingLostIp{false};
  std::atomic<bool> pendingFirstConnect{false};
  std::atomic<bool> pendingReconnect{false};

  void onDisconnected(uint8_t reason, uint32_t nowMs)
  {
    // exchange doubles as the "were we actually connected" gate: a repeat
    // DISCONNECTED while already down is a no-op.
    if (connected.exchange(false, std::memory_order_acq_rel))
    {
      downSinceMs.store(nowMs, std::memory_order_relaxed);
      disconnectReason.store(reason, std::memory_order_relaxed);
      pendingDisconnect.store(true, std::memory_order_release);
    }
  }

  void onGotIp()
  {
    bool everBefore = everConnected.exchange(true, std::memory_order_acq_rel);
    bool prevConnected = connected.exchange(true, std::memory_order_acq_rel);
    if (everBefore && !prevConnected)
      pendingReconnect.store(true, std::memory_order_release);
    else if (!everBefore)
      pendingFirstConnect.store(true, std::memory_order_release);
  }

  void onLostIp() { pendingLostIp.store(true, std::memory_order_release); }
};

WifiLatch wifiEvents;
} // namespace

// Decoded ESP-IDF WIFI_REASON_* codes for the [WIFI] Disconnected line.
const char *reasonName(uint8_t reason)
{
  switch (reason)
  {
  case WIFI_REASON_UNSPECIFIED: return "unspecified";
  case WIFI_REASON_AUTH_EXPIRE: return "auth expired";
  case WIFI_REASON_ASSOC_EXPIRE: return "association expired";
  case WIFI_REASON_ASSOC_LEAVE: return "we disconnected (assoc leave)";
  case WIFI_REASON_4WAY_HANDSHAKE_TIMEOUT: return "4-way handshake timeout (wrong password?)";
  case WIFI_REASON_AUTH_FAIL: return "auth failed";
  case WIFI_REASON_NO_AP_FOUND: return "AP not found (out of range / AP down?)";
  case WIFI_REASON_BEACON_TIMEOUT: return "beacon timeout (weak signal / interference)";
  case WIFI_REASON_MIC_FAILURE: return "MIC failure";
  case WIFI_REASON_AP_INITIATED: return "kicked by AP";
  case WIFI_REASON_STA_LEAVING: return "we disconnected (leaving)";
  default: return "see reason code";
  }
}

void wifiEventHandler(WiFiEvent_t event, WiFiEventInfo_t info)
{
  // Runs on the WiFi event task - must stay allocation- and lock-free (no
  // netLog(), no WiFi.localIP()); netLog() takes netOutMutex and can push
  // to SSE.
  if (event == ARDUINO_EVENT_WIFI_STA_DISCONNECTED)
  {
    wifiEvents.onDisconnected(info.wifi_sta_disconnected.reason, millis());
  }
  else if (event == ARDUINO_EVENT_WIFI_STA_GOT_IP)
  {
    wifiEvents.onGotIp();
  }
  else if (event == ARDUINO_EVENT_WIFI_STA_LOST_IP)
  {
    wifiEvents.onLostIp();
  }
}

// Emits the [WIFI] log lines the latch could only flag, from loop() instead
// of the WiFi event task. Order: disconnect, lost-IP, first-connect,
// reconnect - matches the order those conditions actually occur in.
void drainWifiEvents()
{
  uint32_t nowMs = millis();

  if (wifiEvents.pendingDisconnect.exchange(false, std::memory_order_acq_rel))
  {
    uint8_t reason = wifiEvents.disconnectReason.load(std::memory_order_relaxed);
    netLog("[WIFI] Disconnected (reason %u: %s)\n", (unsigned)reason, reasonName(reason));
  }

  if (wifiEvents.pendingLostIp.exchange(false, std::memory_order_acq_rel))
  {
    netLog("[WIFI] Lost IP address (still associated)\n");
  }

  if (wifiEvents.pendingFirstConnect.exchange(false, std::memory_order_acq_rel))
  {
    netLog("[WIFI] Connected, IP %s\n", WiFi.localIP().toString().c_str());
  }

  if (wifiEvents.pendingReconnect.exchange(false, std::memory_order_acq_rel))
  {
    uint32_t downForMs = nowMs - wifiEvents.downSinceMs.load(std::memory_order_relaxed);
    netLog("[WIFI] Reconnected (%s), RSSI %d dBm, was down for %lus\n",
           WiFi.localIP().toString().c_str(), (int)WiFi.RSSI(), (unsigned long)(downForMs / 1000));
  }
}

void setupNetwork()
{
  WiFi.onEvent(wifiEventHandler);

#ifdef BRIDGE_PUBLIC_BUILD
  // No waiting: WiFi and NTP come up in the background whenever a network
  // is known, and on a new board there is none.
  WiFi.setHostname(kHostname);
  WifiSetup::begin(netLogLine);
  configTzTime(kTimeZone, "pool.ntp.org", "ptbtime1.ptb.de");
#else
  if (!WiFi.config(local_IP, gateway, subnet, primaryDNS, secondaryDNS))
  {
    netLog("[WIFI] STA config (static IP) failed - falling back to DHCP\n");
  }
  WiFi.begin(ssid, password);

  unsigned long startAttempt = millis();
  while (WiFi.status() != WL_CONNECTED && millis() - startAttempt < 10000)
  {
    delay(500);
  }
  drainWifiEvents(); // the one place the connected line can come from

  if (WiFi.status() == WL_CONNECTED)
  {
    configTzTime(kTimeZone, "pool.ntp.org", "ptbtime1.ptb.de");

    // Wait for NTP sync (up to 5 seconds)
    netLog("[SYS] Waiting for NTP sync...\n");
    startAttempt = millis();
    while (!LocalClock::clockValid(time(nullptr)) && millis() - startAttempt < 5000) {
      delay(500);
    }
    netLog(LocalClock::clockValid(time(nullptr)) ? "[SYS] NTP sync OK\n" : "[SYS] NTP sync timed out\n");
  }
  else
  {
    netLog("[WIFI] Not connected after 10s - continuing in offline mode (will keep retrying in the background)\n");
  }
#endif
}

// --- CORE 1: SMA CAN TASK ---
// Writes a Decision back into the shared state. Caller holds dataMutex.
static void applyDecision(const StatusFrame::Decision &dec)
{
  // Written back regardless of sendFrames (a no-op copy-back when decide()
  // didn't touch them).
  uiCommands.resetRequested = dec.values.isResetting;
  uiCommands.resetHoldStartMs = dec.resetHoldStartMs;

  if (dec.sendFrames)
  {
    currentData.maintenanceActive = dec.values.maintenanceActive;
    currentData.forceCharge = dec.values.maintenanceActive;
    currentData.autoForce = dec.autoMaint;
    currentData.isResetting = dec.values.isResetting;
    currentData.derateFactor = dec.derateFactor;
    currentData.requestedCurrent = dec.values.ccl / 10.0f;
  }
}

// The log lines for whichever one-shot events decide() flagged. Called
// outside the lock.
static void logDecisionEvents(const StatusFrame::Decision &dec, unsigned long now)
{
  if (dec.events.firstFrames)
    netLog("[CAN] First BMS data at %lu ms uptime - SMA frames enabled.\n", now);
  if (dec.events.resetFinished)
    netLog("[SYS] Recovery cycle finished.\n");
  if (dec.events.wentStale)
    netLog("[BMS] Data stale (both reads older than %d s) - CCL/DCL forced to 0 A\n", dec.events.bmsTimeoutS);
  if (dec.events.freshAgain)
    netLog("[BMS] Data fresh again - limits restored\n");
  if (dec.events.chargeCutoffTripped)
    netLog("[BMS] Charge cutoff: raw max cell %.3f V >= %.3f V - CCL forced to 0 A\n",
           dec.events.rawMaxV, dec.events.cutoffV);
  if (dec.events.chargeCutoffCleared)
    netLog("[BMS] Charge cutoff cleared (raw max cell below limit for %u s)\n",
           (unsigned)(StatusFrame::kChargeLimitClearHoldMs / 1000));
  // A same-tick cutoff already says CCL is 0 A; the gate line would mislead.
  if (dec.events.chargeGateTripped && !dec.events.chargeCutoffTripped)
    netLog("[BMS] Charge gate: raw max cell %.3f V >= %.3f V - CCL limited\n",
           dec.events.rawMaxV, dec.events.gateV);
  if (dec.events.chargeGateCleared)
    netLog("[BMS] Charge gate cleared (raw max cell below limit for %u s)\n",
           (unsigned)(StatusFrame::kChargeLimitClearHoldMs / 1000));
}

// Runs in its own task rather than loop(), so CAN starts before setup()'s
// WiFi/NTP wait (up to ~15s) and isn't held up by OTA handling in loop().
void canTask(void *pvParameters)
{
  Interval canRx(kCanRxPeriodMs);
  Interval smaTx(kSmaTxPeriodMs);
  StatusFrame::ControlState ctrl;

  while (true)
  {
    unsigned long now = millis();

    if (canRx.due(now))
    {
      inverter.checkBusHealth();
      bool txAck = inverter.takeTxAck();
      if (MutexLock lock{dataMutex, kCanRxLockTimeout})
      {
        inverter.readMessages(currentData);
        if (txAck)
        {
          canLink.haveTxAck = true;
          canLink.lastTxAckMs = millis();
        }
      }
    }

    if (smaTx.due(now))
    {
      StatusFrame::Decision dec;
      uint32_t tickNow = now;

      if (MutexLock lock{dataMutex, kCanTickLockTimeout})
      {
        // Fresh timestamp: bmsTask (other core) can stamp lastCellMs after
        // `now` was read above, which would wrap isFresh()'s subtraction.
        tickNow = millis();
        dec = StatusFrame::decide(cfg, currentData, bmsLink, uiCommands, tickNow, ctrl);
        applyDecision(dec);
      }

      // Transmit outside the lock: dec is this task's own copy, and
      // inverter is only ever touched by canTask.
      if (dec.sendFrames)
        inverter.sendStatus(dec.values);

      logDecisionEvents(dec, tickNow);
    }

    vTaskDelay(pdMS_TO_TICKS(10));
  }
}

void setup()
{
  Serial.begin(115200);
  Serial.println("\nStarting LilyGO T-CAN485 BMS Bridge...");
#ifdef BRIDGE_PUBLIC_BUILD
  WifiSetup::startTask();
#endif

  // Set the time zone before anything can log a timestamp: the ESP32 RTC
  // keeps its time across a software/panic reset, so time(nullptr) can
  // already be valid well before setupNetwork()'s configTzTime() (which
  // still does the actual NTP sync) runs.
  setenv("TZ", kTimeZone, 1);
  tzset();

  dataMutex = xSemaphoreCreateMutex();
  netOutMutex = xSemaphoreCreateMutex();

  // Config and SD need no network - load them before the BMS/CAN tasks,
  // which need the setpoints (and a place to log) right away.
  webUI.setActionCallback(handleUIAction);
  webUI.setDebugCallback(netLogLine);

  SDLogger::setDebugCallback(netLogLine);
  bool sdOk = SDLogger::begin();
  netLog(sdOk ? "[SYS] SD card logging initialized.\n"
              : "[SYS] SD card logging unavailable (no card or mount failed).\n");

  // After SDLogger::begin(): the "[CFG] Loaded config fails validation"
  // lines only reach the SD .log once it is initialised.
  ConfigStore::load(cfg, netLogLine);

  // Right after the SD log exists to receive it, not deferred to loop(),
  // so a reset within the first 60s of a cold boot still gets logged.
  Diagnostics::setDebugCallback(netLogLine);
  Diagnostics::logBootDiagnostics();

  // BMS and CAN come up before the network: setupNetwork() can block up to
  // ~15s, and the SMA should get frames as soon as real BMS data exists.
  bms.setDebugCallback(netLogLine);
  bms.begin(RS485_RX, RS485_TX, RS485_SE, RS485_EN, PIN_5V_EN);

  inverter.setDebugCallback(netLogLine);
  inverter.begin((gpio_num_t)CAN_TX, (gpio_num_t)CAN_RX, (gpio_num_t)CAN_SE);

  // No handle output needed here - Diagnostics::logHealth() looks these up
  // by name (xTaskGetHandle("BMS_Task")/("CAN_Task")) instead.
  xTaskCreatePinnedToCore(bmsTask, "BMS_Task", 6144, NULL, 1, NULL, 0);
  xTaskCreatePinnedToCore(canTask, "CAN_Task", 6144, NULL, 2, NULL, 1);

  setupNetwork();

#ifdef BRIDGE_PUBLIC_BUILD
  // Updates come over USB from the installer page, so no unprotected OTA
  // port on someone else's network. Only the name, http://bms-bridge.local
  if (MDNS.begin(kHostname))
    MDNS.addService("http", "tcp", 80);
#else
  ArduinoOTA.setPort(3232);
  ArduinoOTA.setHostname(kHostname);
  ArduinoOTA.begin();
#endif

  webUI.begin(cfg);
  netReady = true;

  netLog("[SYS] Boot sequence complete. Multithreading Active.\n");
}

void loop()
{
#ifndef BRIDGE_PUBLIC_BUILD
  ArduinoOTA.handle();
#endif
  drainWifiEvents();

  static Interval sdTelemetry(kSdTelemetryPeriodMs);
  static Interval confirmCheck(kConfirmCheckPeriodMs);
  static Interval health(kHealthPeriodMs);

  if (sdTelemetry.due(millis()))
  {
    if (MutexLock lock{dataMutex, kLoopLockTimeout})
    {
      // No placeholder rows before the first real BMS data.
      if (bmsLink.ready())
        SDLogger::logTelemetry(currentData);
    }
  }

  // One logHealth() sample once the clock/BMS data settle, ahead of the
  // regular 10-minute cadence below.
  static bool firstHealthDone = false;
  if (!firstHealthDone && (LocalClock::clockValid(time(nullptr)) || millis() > kFirstHealthDeadlineMs))
  {
    firstHealthDone = true;
    Diagnostics::logHealth();
  }

  if (confirmCheck.due(millis()))
  {
    bool wifiUp = WiFi.status() == WL_CONNECTED;
    bool bmsUp = false, canUp = false; // stay false if the lock is busy: retried next second
    if (MutexLock lock{dataMutex, kLoopLockTimeout})
    {
      uint32_t now = millis(); // under the lock, so no stamp is newer
      bmsUp = bmsLink.fresh(now, RollbackConfirm::kBmsMaxAgeS);
      canUp = canLink.up(now);
    }
    Diagnostics::confirmImageIfReady(wifiUp, bmsUp, canUp);
  }

  if (health.due(millis()))
  {
    Diagnostics::logHealth();
  }

  delay(1);
}
