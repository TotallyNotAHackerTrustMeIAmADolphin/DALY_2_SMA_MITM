// Native unit tests for TelemetryJson::format() (#95): `pio test -e native`.
// Includes the real header - no mirrored copy.

#include <unity.h>
#include <string.h>
#include "TelemetryJson.h"

void setUp(void) {}
void tearDown(void) {}

static TelemetryJson::LiveStatus live(bool fresh, uint32_t ageS, bool manual)
{
    TelemetryJson::LiveStatus l;
    l.ready = true;
    l.manualForce = manual;
    l.fresh = fresh;
    l.ageS = ageS;
    return l;
}
static const TelemetryJson::LiveStatus kLive = live(true, 1, false);

static DashboardData sample()
{
    DashboardData d;
    d.packVoltage = 52.34f;
    d.avgCellVoltage = 3.271f;
    d.minCellVoltage = 3.201f;
    d.maxCellVoltage = 3.350f;
    d.minCellVoltageRaw = 3.195f;
    d.maxCellVoltageRaw = 3.360f;
    d.packCurrent = 12.5f;
    d.requestedCurrent = 250.0f;
    d.packSOC = 87.5f;
    d.smaChargeMode = "Bulk";
    d.forceCharge = true;
    d.autoForce = true;
    d.maintenanceActive = false;
    d.isResetting = false;
    d.cellSpreadMv = 45;
    d.derateFactor = 0.85f;
    float cells[16] = {3.201f, 3.210f, 3.215f, 3.220f, 3.225f, 3.230f, 3.235f, 3.240f,
                        3.245f, 3.250f, 3.255f, 3.260f, 3.265f, 3.270f, 3.275f, 3.350f};
    for (float c : cells)
        d.cellVoltages.push_back(c);
    return d;
}

// Byte-exact: the page's script reads these keys.
static void test_output_exactly(void)
{
    DashboardData d = sample();
    char buf[1024];
    TEST_ASSERT_TRUE(TelemetryJson::format(d, kLive, buf, sizeof(buf)));
    TEST_ASSERT_EQUAL_STRING(
        "{\"v\":52.34,\"cv\":3.271,\"minC\":3.201,\"maxC\":3.350,\"minCellRaw\":3.195,\"maxCellRaw\":3.360,"
        "\"i\":12.5,\"reqI\":250.0,\"soc\":87.5,\"smam\":\"Bulk\",\"maint\":0,\"force\":1,\"manual\":0,\"auto\":1,\"isR\":0,"
        "\"ready\":1,\"fresh\":1,\"ageS\":1,\"spreadMv\":45,\"derate\":0.85,\"w\":654,\"cells\":[3.201,3.210,3.215,3.220,3.225,3.230,3.235,3.240,"
        "3.245,3.250,3.255,3.260,3.265,3.270,3.275,3.350]}",
        buf);
}

// Pack power (#132): packV * packI, signed like the current.
static void test_power_is_voltage_times_current_signed(void)
{
    DashboardData d = sample();
    char buf[1024];

    d.packVoltage = 52.0f;
    d.packCurrent = -20.0f; // discharging
    TEST_ASSERT_TRUE(TelemetryJson::format(d, kLive, buf, sizeof(buf)));
    TEST_ASSERT_NOT_NULL(strstr(buf, "\"w\":-1040,"));

    d.packCurrent = 0.0f;
    TEST_ASSERT_TRUE(TelemetryJson::format(d, kLive, buf, sizeof(buf)));
    TEST_ASSERT_NOT_NULL(strstr(buf, "\"w\":0,"));
}

// Stale data and the button's own state reach the page (#139, #141).
static void test_link_status_and_manual_force(void)
{
    DashboardData d = sample();
    d.autoForce = false;
    char buf[1024];
    TEST_ASSERT_TRUE(TelemetryJson::format(d, live(false, 75, true), buf, sizeof(buf)));
    TEST_ASSERT_NOT_NULL(strstr(buf, "\"manual\":1,\"auto\":0,"));
    TEST_ASSERT_NOT_NULL(strstr(buf, "\"fresh\":0,\"ageS\":75,"));
}

static void test_empty_cells_array(void)
{
    DashboardData d = sample();
    d.cellVoltages.clear();
    char buf[1024];
    TEST_ASSERT_TRUE(TelemetryJson::format(d, kLive, buf, sizeof(buf)));
    TEST_ASSERT_NOT_NULL(strstr(buf, "\"cells\":[]}"));
}

// Cell loop caps at kPackCells, matching the pre-refactor buffer's only
// real safety margin (16 cells always fit its cellsStr[256]).
static void test_cell_loop_caps_at_kPackCells(void)
{
    DashboardData d = sample();
    for (int i = 0; i < 4; i++)
        d.cellVoltages.push_back(9.999f); // 20 cells total

    char buf[1024];
    TEST_ASSERT_TRUE(TelemetryJson::format(d, kLive, buf, sizeof(buf)));
    TEST_ASSERT_NULL(strstr(buf, "9.999")); // the 17th+ cells never appear

    const char *marker = "\"cells\":[";
    const char *arrStart = strstr(buf, marker);
    TEST_ASSERT_NOT_NULL(arrStart);
    arrStart += strlen(marker);
    const char *arrEnd = strchr(arrStart, ']');
    TEST_ASSERT_NOT_NULL(arrEnd);

    int commas = 0;
    for (const char *p = arrStart; p < arrEnd; p++)
        if (*p == ',')
            commas++;
    TEST_ASSERT_EQUAL(kPackCells - 1, commas);
}

// 16 worst-case-width cells (large negative values, widest %.3f form) must
// still fit a realistic buffer and produce well-formed JSON.
static void test_worst_case_16_cells_fits_and_is_well_formed(void)
{
    DashboardData d = sample();
    d.cellVoltages.clear();
    for (int i = 0; i < 16; i++)
        d.cellVoltages.push_back(-9999.999f);

    char buf[1024];
    TEST_ASSERT_TRUE(TelemetryJson::format(d, kLive, buf, sizeof(buf)));

    size_t len = strlen(buf);
    TEST_ASSERT_TRUE(len > 0);
    TEST_ASSERT_EQUAL('{', buf[0]);
    TEST_ASSERT_EQUAL('}', buf[len - 1]);
    TEST_ASSERT_NOT_NULL(strstr(buf, "\"cells\":[-9999.999,"));
    TEST_ASSERT_NOT_NULL(strstr(buf, "-9999.999]}"));
}

// A buffer too small to hold even the fixed fields must fail, not overflow.
static void test_undersized_buffer_fails_cleanly(void)
{
    DashboardData d = sample();
    char buf[8];
    TEST_ASSERT_FALSE(TelemetryJson::format(d, kLive, buf, sizeof(buf)));
}

int main(int, char **)
{
    UNITY_BEGIN();
    RUN_TEST(test_output_exactly);
    RUN_TEST(test_power_is_voltage_times_current_signed);
    RUN_TEST(test_link_status_and_manual_force);
    RUN_TEST(test_empty_cells_array);
    RUN_TEST(test_cell_loop_caps_at_kPackCells);
    RUN_TEST(test_worst_case_16_cells_fits_and_is_well_formed);
    RUN_TEST(test_undersized_buffer_fails_cleanly);
    return UNITY_END();
}
