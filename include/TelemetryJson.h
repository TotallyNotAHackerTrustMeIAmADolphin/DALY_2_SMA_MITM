#pragma once
#include "DashboardData.h"
#include "SystemConfig.h" // kPackCells
#include "BoundedWriter.h"

// The SSE "data" event's JSON (#95), via bounded appends instead of an
// unchecked strcat loop. Hand-written, not derived from
// TelemetrySchema's column table: several keys/precisions genuinely differ from
// their CSV column (e.g. "i" is one decimal here, two in the CSV's PackI).
namespace TelemetryJson
{
    // State taken at the moment of the push, so not part of DashboardData:
    // how old the values are (#139) and the force-charge button (#141).
    struct LiveStatus
    {
        bool ready = false; // false = no complete BMS read since boot, no CAN frames yet
        bool fresh = false; // false = both current limits are at 0 A
        uint32_t ageS = 0;  // since the last complete BMS read; means nothing until ready
        bool manualForce = false;
    };

    // Returns false if it doesn't fit (buf is left however far append() got).
    inline bool format(const DashboardData &d, const LiveStatus &live, char *buf, size_t len)
    {
        BoundedWriter w(buf, len);
        w.append("{\"v\":%.2f,\"cv\":%.3f,\"minC\":%.3f,\"maxC\":%.3f,\"minCellRaw\":%.3f,\"maxCellRaw\":%.3f,"
                  "\"i\":%.1f,\"reqI\":%.1f,\"soc\":%.1f,\"smam\":\"%s\",\"maint\":%d,\"force\":%d,\"manual\":%d,\"auto\":%d,\"isR\":%d,"
                  "\"ready\":%d,\"fresh\":%d,\"ageS\":%lu,"
                  "\"spreadMv\":%u,\"derate\":%.2f,\"w\":%.0f,\"cells\":[",
                  d.packVoltage, d.avgCellVoltage, d.minCellVoltage, d.maxCellVoltage,
                  d.minCellVoltageRaw, d.maxCellVoltageRaw, d.packCurrent, d.requestedCurrent, d.packSOC,
                  d.smaChargeMode, (int)d.maintenanceActive, (int)d.forceCharge, (int)live.manualForce, (int)d.autoForce, (int)d.isResetting,
                  (int)live.ready, (int)live.fresh, (unsigned long)live.ageS,
                  (unsigned)d.cellSpreadMv, d.derateFactor, d.packVoltage * d.packCurrent);

        size_t n = d.cellVoltages.size();
        if (n > (size_t)kPackCells)
            n = kPackCells; // the pack has kPackCells cells; a longer vector is a bug, not more data
        for (size_t i = 0; i < n; i++)
            w.append(i ? ",%.3f" : "%.3f", d.cellVoltages[i]);
        w.append("]}");
        return w.ok();
    }
}
