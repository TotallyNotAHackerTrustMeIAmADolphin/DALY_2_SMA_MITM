#ifdef BRIDGE_PUBLIC_BUILD
#include "WifiSetup.h"
#include <Arduino.h>
#include <Preferences.h>
#include <WiFi.h>
#include "ImprovSerial.h"

namespace
{
    constexpr const char *kNvsNamespace = "bms-wifi";
    LogSink logSink = nullptr;

    class ArduinoPort final : public ImprovSerial::Port
    {
    public:
        // One write per packet: HardwareSerial locks per call, so a log
        // line from another task can't land inside it.
        void write(const uint8_t *data, size_t len) override { Serial.write(data, len); }
        bool connected() override { return WiFi.status() == WL_CONNECTED; }
        void connect(const char *ssid, const char *password) override
        {
            WiFi.begin(ssid, password[0] ? password : nullptr);
        }
        void disconnect() override { WiFi.disconnect(); }
        void save(const char *ssid, const char *password) override
        {
            Preferences prefs;
            bool ok = prefs.begin(kNvsNamespace, false) && prefs.putString("ssid", ssid) > 0;
            // An empty password (open network) also returns 0 bytes written.
            if (ok)
                ok = prefs.putString("pass", password) > 0 || password[0] == '\0';
            prefs.end();
            logTo(logSink, ok ? "[WIFI] Network saved\n"
                              : "[WIFI] Could not save the network - it is lost at the next restart\n");
        }
        void connectSaved() override
        {
            Preferences prefs;
            // Read-only: fails when nothing was ever saved.
            if (!prefs.begin(kNvsNamespace, true))
                return;
            String ssid = prefs.getString("ssid");
            String password = prefs.getString("pass");
            prefs.end();
            if (ssid.length())
                connect(ssid.c_str(), password.c_str());
        }
        void url(char *buf, size_t len) override
        {
            snprintf(buf, len, "http://%s/", WiFi.localIP().toString().c_str());
        }
        void startScan() override { WiFi.scanNetworks(true); }
        int scanCount() override
        {
            int n = WiFi.scanComplete();
            return n == WIFI_SCAN_FAILED ? 0 : n; // WIFI_SCAN_RUNNING is -1
        }
        void scanEntry(int i, char *ssid, size_t len, int &rssi, bool &secured) override
        {
            strlcpy(ssid, WiFi.SSID(i).c_str(), len);
            rssi = WiFi.RSSI(i);
            secured = WiFi.encryptionType(i) != WIFI_AUTH_OPEN;
        }
        void endScan() override { WiFi.scanDelete(); }
    };

    ArduinoPort port;
    ImprovSerial::Session session(port, BRIDGE_VERSION);
}

void WifiSetup::begin(LogSink log)
{
    logSink = log;
    // Saved by us, and only once a network has worked.
    WiFi.persistent(false);
    WiFi.mode(WIFI_STA);
    port.connectSaved();
}

void WifiSetup::poll()
{
    while (Serial.available() > 0)
        session.receive((uint8_t)Serial.read(), millis());
    session.poll(millis());
}
#endif // BRIDGE_PUBLIC_BUILD
