#pragma once

// The status-frame decision logic, kept free of Arduino/FreeRTOS so
// test/test_statusframe runs this code natively. canTask is I/O only: under
// dataMutex it calls decide() directly on currentData/bmsLink/uiCommands and
// writes the write-back fields; outside the lock it sends Decision::values
// and logs whatever events fired.

#include <stdint.h>
#include <algorithm>
#include "SystemConfig.h"
#include "Glideslope.h"
#include "SMAFrames.h"
#include "DashboardData.h"

namespace StatusFrame
{
    // BMS read bookkeeping, written by bmsTask under dataMutex. Nothing is
    // sent to the SMA until both reads have succeeded once; decide()
    // treats "never read" as stale.
    struct BmsLink
    {
        bool haveBasicInfo = false;
        bool haveCellData = false;
        uint32_t lastBasicInfoMs = 0;
        uint32_t lastCellMs = 0;

        bool ready() const { return haveBasicInfo && haveCellData; }

        // Both reads within timeoutS; "never read" is stale.
        bool fresh(uint32_t nowMs, int timeoutS) const
        {
            return Glideslope::isFresh(haveBasicInfo, nowMs, lastBasicInfoMs, timeoutS) &&
                   Glideslope::isFresh(haveCellData, nowMs, lastCellMs, timeoutS);
        }

        // Age of the older of the two reads (uptime if one never happened).
        uint32_t ageMs(uint32_t nowMs) const
        {
            return std::max(nowMs - lastBasicInfoMs, nowMs - lastCellMs);
        }
    };

    // When a status frame was last acknowledged by another node on the CAN
    // bus; written by canTask under dataMutex. Only the OTA confirmation
    // reads it (#142).
    struct CanLink
    {
        bool haveTxAck = false;
        uint32_t lastTxAckMs = 0;

        bool up(uint32_t nowMs) const
        {
            return Glideslope::isFresh(haveTxAck, nowMs, lastTxAckMs, kAckTimeoutS);
        }
        static constexpr int kAckTimeoutS = 5; // 20 status cycles
    };

    // Dashboard buttons, written by handleUIAction() and read/written back
    // by canTask, both under dataMutex. resetHoldStartMs == 0 means
    // requested but not yet armed (see detail::advanceResetHold).
    struct UiCommands
    {
        bool manualMaintForce = false;
        bool resetRequested = false;
        uint32_t resetHoldStartMs = 0;
    };

    // On and off are separate actions, not a toggle, so a stale page can't
    // start what it meant to stop (#141).
    enum class UiAction
    {
        ForceChargeOn,
        ForceChargeOff,
        ResetSma
    };

    inline void applyUiAction(UiCommands &ui, UiAction action)
    {
        switch (action)
        {
        case UiAction::ForceChargeOn:
            ui.manualMaintForce = true;
            break;
        case UiAction::ForceChargeOff:
            ui.manualMaintForce = false;
            break;
        case UiAction::ResetSma:
            // 0 = "not armed yet": the hold starts with the first status
            // frame actually sent with the reset (DVL 0), so a request made
            // while the BMS is still silent isn't consumed by the wait.
            ui.resetHoldStartMs = 0;
            ui.resetRequested = true;
            break;
        }
    }

    // Persistent between ticks; owned by canTask as a local. The reset hold
    // itself is NOT here - handleUIAction() (a different task) writes
    // UiCommands directly, under the same dataMutex; decide() only
    // reads/updates it via the UiCommands in, Decision out pair.
    struct ControlState
    {
        bool autoMaint = false;
        bool framesEnabled = false;
        bool wasFresh = false;
        bool staleBaseline = false;
        // Charge-side hard cutoff (raw max cell >= cvMaxCharge, CCL 0 A) and
        // gate (raw max cell >= cvHighAlarmGate, CCL trickle), as last
        // logged. clearSinceMs == 0 means no clear timer is running; see
        // detail::trackChargeLimit.
        bool cutoffActive = false;
        uint32_t cutoffClearSinceMs = 0;
        bool gateActive = false;
        uint32_t gateClearSinceMs = 0;
    };

    struct Decision
    {
        // False until haveBasicInfo && haveCellData - nothing else in this
        // struct is meaningful (and ControlState/the reset globals are left
        // untouched) when this is false.
        bool sendFrames = false;
        // Sent as-is by SMA_CAN::sendStatus().
        SMAFrames::SMATxData values;
        float derateFactor = 1.0f;
        bool fresh = false;
        bool autoMaint = false; // the automatic half of maintenanceActive

        // canTask writes this back to UiCommands under dataMutex, whether
        // or not sendFrames is true (a no-op copy-back when it's false).
        uint32_t resetHoldStartMs = 0;

        // One-shot log events for this tick - canTask emits the existing
        // log lines for whichever of these fired, outside the lock.
        struct
        {
            bool firstFrames = false;
            bool resetFinished = false;
            bool wentStale = false;
            bool freshAgain = false;
            int bmsTimeoutS = 0;
            // Debounced (kChargeLimitClearHoldMs) firmware-side charge
            // limits; only ever set on a fresh, sending tick.
            bool chargeCutoffTripped = false;
            bool chargeCutoffCleared = false;
            bool chargeGateTripped = false;
            bool chargeGateCleared = false;
            // Raw max cell voltage at this tick and the configured
            // thresholds, so logging needs neither cfg nor the mutex.
            float rawMaxV = 0.0f;
            float cutoffV = 0.0f;
            float gateV = 0.0f;
        } events;
    };

    constexpr uint32_t kResetHoldMs = 5500;    // cluster reset: DVL 0 this long
    constexpr uint16_t kMaintCvlDeciV = 560;   // 56.0 V absorption target in maintenance
    // A charge cutoff/gate must stay clear this long before "cleared" is
    // logged; the cutoff flaps at the boundary many times a day.
    constexpr uint32_t kChargeLimitClearHoldMs = 60000;

    namespace detail
    {
        // Advances the reset hold, measured from the first frame actually
        // sent with the reset (DVL 0), not from the click, so a request
        // made while no frames go out still gets its full hold once frames
        // start. Returns true on the tick the hold ends.
        inline bool advanceResetHold(bool &resetting, uint32_t &holdStartMs, uint32_t nowMs)
        {
            if (!resetting)
                return false;
            if (holdStartMs == 0)
                holdStartMs = nowMs ? nowMs : 1;
            else if (nowMs - holdStartMs > kResetHoldMs)
            {
                resetting = false;
                return true;
            }
            return false;
        }

        // Auto-maintenance hysteresis on the smoothed MINIMUM cell voltage,
        // not the pack average, so it starts as soon as any one weak cell
        // sags below cvMaintStart. Smoothed, not raw: a slow decision that
        // must not chatter on per-read noise.
        inline void updateAutoMaint(bool &autoMaint, float minCellSmoothedV, const SystemConfig &cfg)
        {
            if (!autoMaint && minCellSmoothedV > 0 && minCellSmoothedV < cfg.cvMaintStart)
                autoMaint = true;
            else if (autoMaint && minCellSmoothedV > cfg.cvMaintStop)
                autoMaint = false;
        }

        inline SMAFrames::SMATxData buildValues(const SystemConfig &cfg, const DashboardData &data, bool fresh,
                                  bool maintenanceActive, bool isResetting)
        {
            SMAFrames::SMATxData v;
            // Inverter gets the raw BMS read, not the smoothed value - the
            // smoothed pair is for the dashboard/CSV display only.
            v.packVoltage = data.packVoltageRaw;
            v.packCurrent = data.packCurrentRaw;
            v.packTemp = kFixedPackTempDeciC;
            v.packSOC = data.packSOC;
            v.maintenanceActive = maintenanceActive;
            v.isResetting = isResetting;

            v.ccl = Glideslope::calculateCCL(cfg, data.maxCellVoltage, data.maxCellVoltageRaw, data.cellSpreadMv, fresh, maintenanceActive);
            v.dcl = Glideslope::calculateDCL(cfg, data.minCellVoltage, data.minCellVoltageRaw, data.cellSpreadMv, fresh, maintenanceActive);
            // Maintenance: fixed absorption target, never above the normal CVL (#60).
            uint16_t normalCvl = Glideslope::toDeciVolts(cfg.cvMaxCharge * kPackCells);
            v.cvl = maintenanceActive ? std::min(kMaintCvlDeciV, normalCvl) : normalCvl;
            v.dvl = Glideslope::toDeciVolts(cfg.cvMinDischarge * kPackCells);
            return v;
        }

        // Debounced edge detector for one charge limit. Trips immediately;
        // clears only after the condition has been false for
        // kChargeLimitClearHoldMs. A re-trip inside that window is silent
        // (still active, clear timer reset).
        inline void trackChargeLimit(bool &active, uint32_t &clearSinceMs, bool condition, uint32_t nowMs,
                                     bool &tripped, bool &cleared)
        {
            if (condition)
            {
                clearSinceMs = 0;
                if (!active)
                {
                    active = true;
                    tripped = true;
                }
            }
            else if (active)
            {
                if (clearSinceMs == 0)
                    clearSinceMs = nowMs ? nowMs : 1; // 0 is the "no timer" sentinel
                if (nowMs - clearSinceMs >= kChargeLimitClearHoldMs)
                {
                    active = false;
                    clearSinceMs = 0;
                    cleared = true;
                }
            }
        }

        // Edge-triggered stale/fresh events. staleBaseline keeps the very
        // first fresh reading from being reported as a recovery.
        inline void trackFreshness(ControlState &st, bool fresh, bool &wentStale, bool &freshAgain)
        {
            if (st.wasFresh && !fresh)
            {
                wentStale = true;
                st.staleBaseline = true;
            }
            else if (!st.wasFresh && fresh && st.staleBaseline)
            {
                freshAgain = true;
            }
            st.wasFresh = fresh;
        }
    }

    // Everything canTask decides per 250 ms tick. Byte-for-byte the
    // behaviour test/test_statusframe pins down.
    inline Decision decide(const SystemConfig &cfg, const DashboardData &data, const BmsLink &link,
                           const UiCommands &ui, uint32_t nowMs, ControlState &st)
    {
        Decision d;
        d.values.isResetting = ui.resetRequested;
        d.resetHoldStartMs = ui.resetHoldStartMs;

        // Send nothing until the BMS has delivered basic info AND cell
        // voltages once - no made-up SOC/voltage/limits ever go out.
        // ControlState and the reset hold are left untouched.
        if (!(link.haveBasicInfo && link.haveCellData))
            return d;

        bool isResetting = ui.resetRequested;
        uint32_t resetHoldStartMs = ui.resetHoldStartMs;
        d.events.resetFinished = detail::advanceResetHold(isResetting, resetHoldStartMs, nowMs);

        detail::updateAutoMaint(st.autoMaint, data.minCellVoltage, cfg);
        bool maintenanceActive = ui.manualMaintForce || st.autoMaint;

        bool fresh = link.fresh(nowMs, cfg.bmsTimeout);

        // Also computed inside calculateCCL/DCL; mirrored here for the
        // dashboard and telemetry only.
        float derateFactor = Glideslope::spreadFactor(data.cellSpreadMv, cfg.spreadStartMv, cfg.spreadMaxMv);

        d.sendFrames = true;
        d.values = detail::buildValues(cfg, data, fresh, maintenanceActive, isResetting);
        d.derateFactor = derateFactor;
        d.fresh = fresh;
        d.autoMaint = st.autoMaint;
        d.resetHoldStartMs = resetHoldStartMs;

        if (!st.framesEnabled)
        {
            st.framesEnabled = true;
            d.events.firstFrames = true;
        }

        detail::trackFreshness(st, fresh, d.events.wentStale, d.events.freshAgain);

        d.events.bmsTimeoutS = cfg.bmsTimeout;

        // Raw gate/cutoff always apply, in maintenance too. Stale ticks emit
        // nothing and keep the active flags, but drop any running clear
        // timer: "cleared" must mean 60 s of observed fresh, clear data, not
        // a gap.
        d.events.rawMaxV = data.maxCellVoltageRaw;
        d.events.cutoffV = cfg.cvMaxCharge;
        d.events.gateV = cfg.cvHighAlarmGate;
        if (fresh)
        {
            detail::trackChargeLimit(st.cutoffActive, st.cutoffClearSinceMs, d.events.rawMaxV >= d.events.cutoffV, nowMs,
                                     d.events.chargeCutoffTripped, d.events.chargeCutoffCleared);
            detail::trackChargeLimit(st.gateActive, st.gateClearSinceMs, d.events.rawMaxV >= d.events.gateV, nowMs,
                                     d.events.chargeGateTripped, d.events.chargeGateCleared);
        }
        else
        {
            st.cutoffClearSinceMs = 0;
            st.gateClearSinceMs = 0;
        }

        return d;
    }
}
