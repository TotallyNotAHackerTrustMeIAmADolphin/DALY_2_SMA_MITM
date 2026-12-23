#pragma once
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <stdio.h>

// WiFi setup over USB for the public build (docs/adr/0003-...md): the board's
// side of the Improv Serial protocol (https://www.improv-wifi.com/serial/),
// which the browser installer speaks. Arduino-free, so tests run the real
// thing; src/WifiSetup.cpp supplies the UART, WiFi and NVS behind Port.
//
// Packet: "IMPROV" <version 1> <type> <length> <data> <checksum>, the
// checksum being the low byte of the sum of everything before it.
namespace ImprovSerial
{
    constexpr uint8_t kVersion = 1;
    constexpr size_t kMaxSsid = 32;
    constexpr size_t kMaxPassword = 64;

    enum PacketType : uint8_t
    {
        kTypeState = 1,
        kTypeError = 2,
        kTypeRpc = 3,
        kTypeRpcResult = 4
    };
    enum State : uint8_t
    {
        kReady = 2, // not on a WiFi network
        kProvisioning = 3,
        kProvisioned = 4
    };
    enum Error : uint8_t
    {
        kNoError = 0,
        kInvalidRpc = 1,
        kUnknownRpc = 2,
        kUnableToConnect = 3
    };
    enum Command : uint8_t
    {
        kWifiSettings = 1,
        kRequestState = 2,
        kRequestInfo = 3,
        kRequestNetworks = 4
    };

    // Everything the session needs from the hardware.
    class Port
    {
    public:
        virtual void write(const uint8_t *data, size_t len) = 0; // one whole packet
        virtual bool connected() = 0;                            // on a network, with an IP
        virtual void connect(const char *ssid, const char *password) = 0;
        virtual void disconnect() = 0;
        virtual void save(const char *ssid, const char *password) = 0;
        virtual void connectSaved() = 0; // does nothing if nothing is saved
        virtual void url(char *buf, size_t len) = 0;
        virtual void startScan() = 0;
        virtual int scanCount() = 0; // < 0 while running; 0 if it failed
        virtual void scanEntry(int i, char *ssid, size_t len, int &rssi, bool &secured) = 0;
        virtual void endScan() = 0;

    protected:
        ~Port() = default;
    };

    // Builds one packet; string() appends a length-prefixed string of an RPC
    // result, dropping one that doesn't fit.
    class Packet
    {
    public:
        explicit Packet(uint8_t type)
        {
            // Starts on a new line: the browser only looks for a packet
            // there, and a log line may have been cut off before it.
            static const char head[] = "\nIMPROV";
            memcpy(buf_, head, 7);
            buf_[7] = kVersion;
            buf_[8] = type;
            buf_[9] = 0;
        }
        void byte(uint8_t b)
        {
            if (len_ < 255)
                buf_[10 + len_++] = b;
        }
        void string(const char *s)
        {
            size_t n = strlen(s);
            if (len_ + 1 + n > 255)
                return;
            byte((uint8_t)n);
            for (size_t i = 0; i < n; i++)
                byte((uint8_t)s[i]);
        }
        // For an RPC result: fills in the length after the command byte.
        void closeResult() { buf_[11] = (uint8_t)(len_ - 2); }
        void send(Port &port)
        {
            buf_[9] = (uint8_t)len_;
            uint8_t sum = 0;
            for (size_t i = 1; i < 10 + len_; i++)
                sum = (uint8_t)(sum + buf_[i]);
            buf_[10 + len_] = sum;
            buf_[11 + len_] = '\n';
            port.write(buf_, 12 + len_);
        }

    private:
        uint8_t buf_[12 + 255];
        size_t len_ = 0;
    };

    class Session
    {
    public:
        // How long a network gets to accept us. The browser gives up at 45 s.
        static constexpr uint32_t kConnectTimeoutMs = 30000;
        static constexpr uint32_t kDropTimeoutMs = 3000;
        static constexpr uint32_t kScanTimeoutMs = 20000;

        Session(Port &port, const char *version) : port_(port), version_(version) {}

        // One byte from the UART. Anything that isn't a valid packet is
        // ignored, so typing in a serial monitor does nothing.
        void receive(uint8_t b, uint32_t nowMs)
        {
            static const uint8_t head[] = {'I', 'M', 'P', 'R', 'O', 'V', kVersion};
            if (rxLen_ < sizeof(head) && b != head[rxLen_])
            {
                rxLen_ = 0;
                if (b != head[0])
                    return;
            }
            rx_[rxLen_++] = b;
            if (rxLen_ < 9)
                return;
            size_t dataLen = rx_[8];
            if (dataLen > kMaxData)
            {
                rxLen_ = 0;
                return;
            }
            if (rxLen_ < 9 + dataLen + 1)
                return;
            rxLen_ = 0;
            uint8_t sum = 0;
            for (size_t i = 0; i < 9 + dataLen; i++)
                sum = (uint8_t)(sum + rx_[i]);
            if (sum == b && rx_[7] == kTypeRpc)
                handle(rx_ + 9, dataLen, nowMs);
        }

        // Moves a running scan or connection attempt along. Never blocks.
        void poll(uint32_t nowMs)
        {
            uint32_t elapsed = nowMs - sinceMs_;
            switch (step_)
            {
            case kIdle:
                break;
            case kDropping:
                // Only then does "connected" below mean the new network and
                // not the old one, whatever password was typed.
                if (!port_.connected())
                {
                    port_.connect(ssid_, password_);
                    enter(kConnecting, nowMs);
                }
                else if (elapsed > kDropTimeoutMs)
                    connectFailed();
                break;
            case kConnecting:
                if (port_.connected())
                {
                    step_ = kIdle;
                    port_.save(ssid_, password_);
                    forgetPassword();
                    sendState();
                    sendUrl(kWifiSettings);
                }
                else if (elapsed > kConnectTimeoutMs)
                    connectFailed();
                break;
            case kScanning:
            {
                int n = port_.scanCount();
                if (n < 0 && elapsed <= kScanTimeoutMs)
                    break;
                step_ = kIdle;
                sendNetworks(n);
                port_.endScan();
                if (!port_.connected())
                    port_.connectSaved(); // the scan interrupted its retries
                break;
            }
            }
        }

    private:
        enum Step
        {
            kIdle,
            kDropping,
            kConnecting,
            kScanning
        };
        // Largest command accepted: WiFi settings with both strings full.
        static constexpr size_t kMaxData = 2 + 1 + kMaxSsid + 1 + kMaxPassword;
        // More networks than this don't fit a readable list.
        static constexpr int kMaxNetworks = 30;

        void enter(Step s, uint32_t nowMs)
        {
            step_ = s;
            sinceMs_ = nowMs;
        }

        void handle(const uint8_t *d, size_t len, uint32_t nowMs)
        {
            if (len < 2 || (size_t)d[1] != len - 2)
                return sendError(kInvalidRpc);
            switch (d[0])
            {
            case kRequestState:
                sendState();
                if (state() == kProvisioned)
                    sendUrl(kRequestState);
                break;
            case kRequestInfo:
            {
                Packet p(kTypeRpcResult);
                p.byte(kRequestInfo);
                p.byte(0);
                p.string(kFirmwareName());
                p.string(version_);
                p.string("ESP32");
                p.string("BMS Bridge");
                p.closeResult();
                p.send(port_);
                break;
            }
            case kRequestNetworks:
                if (step_ != kIdle)
                {
                    sendNetworks(0);
                    break;
                }
                if (!port_.connected())
                    port_.disconnect(); // a connection attempt blocks scanning
                port_.startScan();
                enter(kScanning, nowMs);
                break;
            case kWifiSettings:
                wifiSettings(d + 2, len - 2, nowMs);
                break;
            default:
                sendError(kUnknownRpc);
            }
        }

        void wifiSettings(const uint8_t *d, size_t len, uint32_t nowMs)
        {
            size_t ssidLen = len > 0 ? d[0] : 0;
            if (ssidLen == 0 || ssidLen > kMaxSsid || len < 2 + ssidLen)
                return sendError(kInvalidRpc);
            size_t passLen = d[1 + ssidLen];
            if (passLen > kMaxPassword || len != 2 + ssidLen + passLen)
                return sendError(kInvalidRpc);
            if (step_ == kScanning)
                port_.endScan();
            memcpy(ssid_, d + 1, ssidLen);
            ssid_[ssidLen] = '\0';
            memcpy(password_, d + 2 + ssidLen, passLen);
            password_[passLen] = '\0';
            port_.disconnect();
            enter(kDropping, nowMs);
            sendError(kNoError);
            sendState();
        }

        void connectFailed()
        {
            step_ = kIdle;
            forgetPassword();
            port_.disconnect();
            sendError(kUnableToConnect);
            sendState();
            port_.connectSaved(); // back to the network that worked
        }

        void forgetPassword() { memset(password_, 0, sizeof(password_)); }

        State state()
        {
            if (step_ == kDropping || step_ == kConnecting)
                return kProvisioning;
            return port_.connected() ? kProvisioned : kReady;
        }
        void sendState()
        {
            Packet p(kTypeState);
            p.byte(state());
            p.send(port_);
        }
        void sendError(Error e)
        {
            Packet p(kTypeError);
            p.byte(e);
            p.send(port_);
        }
        void sendUrl(Command cmd)
        {
            char url[64];
            port_.url(url, sizeof(url));
            Packet p(kTypeRpcResult);
            p.byte(cmd);
            p.byte(0);
            p.string(url);
            p.closeResult();
            p.send(port_);
        }
        // One result per network, then an empty one. A mesh shows up once
        // per access point; the scan is sorted by signal, so the first wins.
        void sendNetworks(int n)
        {
            if (n > kMaxNetworks)
                n = kMaxNetworks;
            char ssid[kMaxSsid + 1], other[kMaxSsid + 1], rssiText[8];
            for (int i = 0; i < n; i++)
            {
                int rssi, otherRssi;
                bool secured, otherSecured;
                port_.scanEntry(i, ssid, sizeof(ssid), rssi, secured);
                bool skip = ssid[0] == '\0'; // hidden network
                for (int j = 0; j < i && !skip; j++)
                {
                    port_.scanEntry(j, other, sizeof(other), otherRssi, otherSecured);
                    skip = strcmp(ssid, other) == 0;
                }
                if (skip)
                    continue;
                snprintf(rssiText, sizeof(rssiText), "%d", rssi);
                Packet p(kTypeRpcResult);
                p.byte(kRequestNetworks);
                p.byte(0);
                p.string(ssid);
                p.string(rssiText);
                p.string(secured ? "YES" : "NO");
                p.closeResult();
                p.send(port_);
            }
            Packet end(kTypeRpcResult);
            end.byte(kRequestNetworks);
            end.byte(0);
            end.send(port_);
        }

    public:
        // Must equal the manifest's "name" (scripts/make_installer.py), or
        // the installer offers "install" (erasing the settings) instead of
        // "update".
        static const char *kFirmwareName() { return "BMS Bridge"; }

    private:
        Port &port_;
        const char *version_;
        uint8_t rx_[9 + kMaxData + 1];
        size_t rxLen_ = 0;
        Step step_ = kIdle;
        uint32_t sinceMs_ = 0;
        char ssid_[kMaxSsid + 1] = {};
        char password_[kMaxPassword + 1] = {};
    };
}
