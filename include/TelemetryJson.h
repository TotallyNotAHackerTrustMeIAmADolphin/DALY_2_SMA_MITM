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
    // How old the values are, so the page can say so (#139). Not part of
    // DashboardData: it is only true at the moment of the push.
    struct LinkStatus
    {
        bool fresh = false; // false = both current limits are at 0 A
        uint32_t ageS = 0;  // since the last complete BMS read
    };

    // Returns false if it doesn't fit (buf is left however far append() got).
    inline bool format(const DashboardData &d, const LinkStatus &link, char *buf, size_t len)
    {
        BoundedWriter w(buf, len);
        w.append("{\"v\":%.2f,\"cv\":%.3f,\"minC\":%.3f,\"maxC\":%.3f,\"minCellRaw\":%.3f,\"maxCellRaw\":%.3f,"
                  "\"i\":%.1f,\"reqI\":%.1f,\"soc\":%.1f,\"smam\":\"%s\",\"maint\":%d,\"force\":%d,\"manual\":%d,\"isR\":%d,"
                  "\"fresh\":%d,\"ageS\":%lu,"
                  "\"spreadMv\":%u,\"derate\":%.2f,\"w\":%.0f,\"cells\":[",
                  d.packVoltage, d.avgCellVoltage, d.minCellVoltage, d.maxCellVoltage,
                  d.minCellVoltageRaw, d.maxCellVoltageRaw, d.packCurrent, d.requestedCurrent, d.packSOC,
                  d.smaChargeMode, (int)d.maintenanceActive, (int)d.forceCharge, (int)d.manualForce, (int)d.isResetting,
                  (int)link.fresh, (unsigned long)link.ageS,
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
