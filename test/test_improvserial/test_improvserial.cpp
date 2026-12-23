#include <unity.h>
#include <string>
#include <vector>
#include "ImprovSerial.h"

using namespace ImprovSerial;

namespace
{
struct FakePort final : Port
{
    std::vector<std::string> sent; // whole packets
    bool up = false;
    std::string ssid, pass, saved;
    int savedConnects = 0, disconnects = 0, scans = -1;
    bool scanning = false;
    struct Net { const char *ssid; int rssi; bool secured; };
    std::vector<Net> nets;

    void write(const uint8_t *d, size_t n) override { sent.emplace_back((const char *)d, n); }
    bool connected() override { return up; }
    void connect(const char *s, const char *p) override { ssid = s; pass = p; }
    void disconnect() override { disconnects++; }
    void save(const char *s, const char *p) override { saved = std::string(s) + "/" + p; }
    void connectSaved() override { savedConnects++; }
    void url(char *b, size_t n) override { snprintf(b, n, "http://10.0.0.5/"); }
    void startScan() override { scanning = true; }
    int scanCount() override { return scans; }
    void scanEntry(int i, char *b, size_t n, int &rssi, bool &sec) override
    {
        snprintf(b, n, "%s", nets[i].ssid);
        rssi = nets[i].rssi;
        sec = nets[i].secured;
    }
    void endScan() override { scanning = false; }
};

FakePort *port;
Session *session;

std::string packet(uint8_t type, const std::string &data)
{
    std::string p = std::string("IMPROV") + (char)1 + (char)type + (char)data.size() + data;
    uint8_t sum = 0;
    for (char c : p)
        sum = (uint8_t)(sum + (uint8_t)c);
    return p + (char)sum + "\n";
}
std::string reply(uint8_t type, const std::string &data) { return "\n" + packet(type, data); }
std::string str(const std::string &s) { return std::string(1, (char)s.size()) + s; }
std::string result(uint8_t cmd, const std::string &strings)
{
    return reply(kTypeRpcResult, std::string(1, (char)cmd) + str(strings));
}
void feed(const std::string &bytes, uint32_t now = 0)
{
    for (char c : bytes)
        session->receive((uint8_t)c, now);
}
void rpc(uint8_t cmd, const std::string &data, uint32_t now = 0)
{
    feed(packet(kTypeRpc, std::string(1, (char)cmd) + str(data)), now);
}
void assertSent(const std::vector<std::string> &want)
{
    TEST_ASSERT_EQUAL(want.size(), port->sent.size());
    for (size_t i = 0; i < want.size(); i++)
    {
        TEST_ASSERT_EQUAL(want[i].size(), port->sent[i].size());
        TEST_ASSERT_EQUAL_MEMORY(want[i].data(), port->sent[i].data(), want[i].size());
    }
    port->sent.clear();
}
const std::string kStateReady = reply(kTypeState, "\x02"), kStateBusy = reply(kTypeState, "\x03"),
                  kStateUp = reply(kTypeState, "\x04"), kOk = reply(kTypeError, std::string(1, '\0')),
                  kFailed = reply(kTypeError, "\x03"), kInvalid = reply(kTypeError, "\x01");
}

void setUp(void)
{
    port = new FakePort();
    session = new Session(*port, "1.2.3");
}
void tearDown(void)
{
    delete session;
    delete port;
}

static void test_state_and_info(void)
{
    rpc(kRequestState, "");
    assertSent({kStateReady});
    port->up = true;
    rpc(kRequestState, "");
    assertSent({kStateUp, result(kRequestState, str("http://10.0.0.5/"))});
    rpc(kRequestInfo, "");
    assertSent({result(kRequestInfo, str("BMS Bridge") + str("1.2.3") + str("ESP32") + str("BMS Bridge"))});
}

static void test_noise_and_damaged_packets_are_ignored(void)
{
    std::string good = packet(kTypeRpc, std::string("\x02\x00", 2)), bad = good;
    bad[bad.size() - 2]++;
    feed("hello\nIMPRO" + bad + "IIMPROVX");
    std::string huge = std::string("IMPROV") + (char)1 + (char)3 + (char)255;
    feed(huge);
    assertSent({});
    feed(good); // and none of it stops the next real one
    assertSent({kStateReady});
    feed("IMP" + good);
    assertSent({kStateReady});
}

static void test_connect_saves_only_what_worked(void)
{
    rpc(kWifiSettings, str("Home") + str("secret"));
    assertSent({kOk, kStateBusy});
    session->poll(10);
    TEST_ASSERT_EQUAL_STRING("Home", port->ssid.c_str());
    TEST_ASSERT_EQUAL_STRING("secret", port->pass.c_str());
    session->poll(5000);
    TEST_ASSERT_EQUAL_STRING("", port->saved.c_str());
    port->up = true;
    session->poll(6000);
    TEST_ASSERT_EQUAL_STRING("Home/secret", port->saved.c_str());
    assertSent({kStateUp, result(kWifiSettings, str("http://10.0.0.5/"))});
}

// The old network still being up must not pass for the new one working.
static void test_changing_network_waits_for_the_old_one_to_drop(void)
{
    port->up = true;
    rpc(kWifiSettings, str("New") + str("wrong"), 1000);
    assertSent({kOk, kStateBusy});
    session->poll(1010);
    TEST_ASSERT_EQUAL_STRING("", port->ssid.c_str());
    port->up = false;
    session->poll(1100);
    TEST_ASSERT_EQUAL_STRING("New", port->ssid.c_str());
    session->poll(1100 + Session::kConnectTimeoutMs);
    assertSent({});
    session->poll(1101 + Session::kConnectTimeoutMs);
    assertSent({kFailed, kStateReady});
    TEST_ASSERT_EQUAL_STRING("", port->saved.c_str());
    TEST_ASSERT_EQUAL(1, port->savedConnects); // back to the old network
}

static void test_old_network_that_never_drops_is_a_failure(void)
{
    port->up = true;
    rpc(kWifiSettings, str("New") + str("pw"), 0);
    port->sent.clear();
    session->poll(Session::kDropTimeoutMs + 1);
    TEST_ASSERT_EQUAL_STRING("", port->saved.c_str());
    assertSent({kFailed, kStateUp});
}

static void test_string_limits(void)
{
    std::string s32(32, 's'), p64(64, 'p');
    rpc(kWifiSettings, str(s32) + str(p64));
    session->poll(1);
    TEST_ASSERT_EQUAL_STRING(s32.c_str(), port->ssid.c_str());
    TEST_ASSERT_EQUAL_STRING(p64.c_str(), port->pass.c_str());
    port->sent.clear();

    rpc(kWifiSettings, str(std::string(33, 's')) + str("x"));
    rpc(kWifiSettings, str("") + str("x"));
    rpc(kWifiSettings, "\x05" "ab");               // name cut off
    rpc(kWifiSettings, str("ab") + "\x05" "x");    // password cut off
    rpc(kWifiSettings, "");
    feed(packet(kTypeRpc, "\x01"));                // no length
    assertSent({kInvalid, kInvalid, kInvalid, kInvalid, kInvalid, kInvalid});
    rpc(99, "");
    assertSent({reply(kTypeError, "\x02")});
}

static void test_scan(void)
{
    port->nets = {{"Mesh", -40, true}, {"", -50, true}, {"Open", -60, false}, {"Mesh", -70, true}};
    rpc(kRequestNetworks, "", 100);
    TEST_ASSERT_TRUE(port->scanning);
    TEST_ASSERT_EQUAL(1, port->disconnects);
    session->poll(200);
    assertSent({});
    port->scans = 4;
    session->poll(300);
    assertSent({result(kRequestNetworks, str("Mesh") + str("-40") + str("YES")),
                result(kRequestNetworks, str("Open") + str("-60") + str("NO")),
                result(kRequestNetworks, "")});
    TEST_ASSERT_FALSE(port->scanning);
    TEST_ASSERT_EQUAL(1, port->savedConnects);
}

static void test_scan_that_hangs_ends_empty_and_keeps_a_working_network(void)
{
    port->up = true;
    rpc(kRequestNetworks, "", 0);
    TEST_ASSERT_EQUAL(0, port->disconnects);
    session->poll(Session::kScanTimeoutMs + 1);
    assertSent({result(kRequestNetworks, "")});
    TEST_ASSERT_EQUAL(0, port->savedConnects);
}

int main(int, char **)
{
    UNITY_BEGIN();
    RUN_TEST(test_state_and_info);
    RUN_TEST(test_noise_and_damaged_packets_are_ignored);
    RUN_TEST(test_connect_saves_only_what_worked);
    RUN_TEST(test_changing_network_waits_for_the_old_one_to_drop);
    RUN_TEST(test_old_network_that_never_drops_is_a_failure);
    RUN_TEST(test_string_limits);
    RUN_TEST(test_scan);
    RUN_TEST(test_scan_that_hangs_ends_empty_and_keeps_a_working_network);
    return UNITY_END();
}
