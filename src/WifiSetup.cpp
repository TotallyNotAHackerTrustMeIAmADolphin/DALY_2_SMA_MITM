#ifdef BRIDGE_PUBLIC_BUILD
#include "WifiSetup.h"
#include <Arduino.h>
#include <atomic>
#include <Preferences.h>
#include <WiFi.h>
#include "ImprovSerial.h"

namespace
{
    constexpr const char *kNvsNamespace = "bms-wifi";
    LogSink logSink = nullptr;
    // Set by begin() once WiFi is initialised. Until then the task may only
    // report "not connected"; anything touching WiFi waits.
    std::atomic<bool> wifiReady{false};
    void waitForWifi()
    {
        while (!wifiReady.load(std::memory_order_acquire))
            vTaskDelay(pdMS_TO_TICKS(10));
    }

    class ArduinoPort final : public ImprovSerial::Port
    {
    public:
        // One write per packet: HardwareSerial locks per call, so a log
        // line from another task can't land inside it.
        void write(const uint8_t *data, size_t len) override { Serial.write(data, len); }
        bool connected() override
        {
            // The name too: a late "got IP" of the previous network must not
            // pass for the new one working. After disconnect() only the
            // status counts, or begin() would come too early and do nothing.
            return wifiReady.load(std::memory_order_acquire) && WiFi.status() == WL_CONNECTED &&
                   (ssid_[0] == '\0' || WiFi.SSID() == ssid_);
        }
        void connect(const char *ssid, const char *password) override
        {
            strlcpy(ssid_, ssid, sizeof(ssid_));
            WiFi.begin(ssid, password[0] ? password : nullptr);
        }
        void disconnect() override
        {
            waitForWifi();
            ssid_[0] = '\0';
            WiFi.disconnect();
        }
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
        void startScan() override
        {
            waitForWifi();
            WiFi.scanNetworks(true);
        }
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

    private:
        char ssid_[ImprovSerial::kMaxSsid + 1] = {}; // the network we asked for, if any
    };

    ArduinoPort port;

    void setupTask(void *)
    {
        static ImprovSerial::Session session(port, BRIDGE_VERSION);
        while (true)
        {
            while (Serial.available() > 0)
                session.receive((uint8_t)Serial.read(), millis());
            session.poll(millis());
            vTaskDelay(pdMS_TO_TICKS(10));
        }
    }
}

void WifiSetup::startTask()
{
    // Same core and priority as loop(), below canTask.
    xTaskCreatePinnedToCore(setupTask, "WiFi_Setup", 6144, NULL, 1, NULL, 1);
}

void WifiSetup::begin(LogSink log)
{
    logSink = log;
    // Saved by us, and only once a network has worked.
    WiFi.persistent(false);
    WiFi.mode(WIFI_STA);
    port.connectSaved();
    wifiReady.store(true, std::memory_order_release); // from here on only the task uses port
}
#endif // BRIDGE_PUBLIC_BUILD
