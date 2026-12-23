// The settings as the public build compiles them (docs/adr/0003-...md): a
// new board on an unknown pack must allow no current at all.
#define BRIDGE_PUBLIC_BUILD
#include <unity.h>
#include "SystemConfig.h"
#include "Glideslope.h"

void setUp(void) {}
void tearDown(void) {}

static void test_no_current_until_configured(void)
{
    SystemConfig cfg;
    TEST_ASSERT_TRUE(SystemConfig::validate(cfg).ok());
    for (float v = 2.5f; v < 3.7f; v += 0.01f)
        for (int maintenance = 0; maintenance < 2; maintenance++)
        {
            TEST_ASSERT_EQUAL(0, Glideslope::calculateCCL(cfg, v, v, 0, true, maintenance));
            TEST_ASSERT_EQUAL(0, Glideslope::calculateDCL(cfg, v, v, 0, true, maintenance));
        }
}

static void test_each_direction_is_enabled_by_its_own_limit(void)
{
    SystemConfig cfg;
    TEST_ASSERT_TRUE(cfg.maxChargeA.set(50));
    TEST_ASSERT_EQUAL(500, Glideslope::calculateCCL(cfg, 3.3f, 3.3f, 0, true, false));
    TEST_ASSERT_EQUAL(0, Glideslope::calculateDCL(cfg, 3.3f, 3.3f, 0, true, false));
}

int main(int, char **)
{
    UNITY_BEGIN();
    RUN_TEST(test_no_current_until_configured);
    RUN_TEST(test_each_direction_is_enabled_by_its_own_limit);
    return UNITY_END();
}
