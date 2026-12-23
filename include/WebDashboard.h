#pragma once
#include <ESPAsyncWebServer.h>
#include "DashboardData.h"
#include "TelemetryJson.h"
#include "LogSink.h"

// The dashboard's buttons. main.cpp's handleUIAction() applies one under
// dataMutex and returns whether it did (false = state busy), which the
// route turns into a 200 or 503. On and off are separate actions, not a
// toggle, so a stale page can't start what it meant to stop (#141).
enum class UiAction
{
    ForceChargeOn,
    ForceChargeOff,
    ResetSma
};
using ActionCallback = bool (*)(UiAction);

class WebDashboard
{
public:
    WebDashboard(uint16_t port = 80);

    // Registers routes and starts the server, using cfg for the /config
    // page and /save (ConfigStore::load() must have populated it already -
    // setup() calls that directly, before the BMS/CAN tasks start, since it
    // needs no network). Call after setupNetwork(): the async TCP stack
    // must be initialised (connected or not).
    void begin(SystemConfig &cfg);

    // Attach an action listener for the buttons
    void setActionCallback(ActionCallback cb);

    // Attach a debug/diagnostics sink (e.g. netLogLine) for WebDashboard's
    // own log lines - begin()'s null-cfg guard, /save's "busy" refusal,
    // etc. - instead of Serial.println. Call before begin() so nothing
    // logs to Serial-only in between.
    void setDebugCallback(LogSink cb);

    // Push a log line to the Web UI console
    void broadcastLog(const char *msg);

    // Push telemetry data to the Web UI dashboard
    void broadcastTelemetry(const DashboardData &data, const TelemetryJson::LinkStatus &link);

private:
    AsyncWebServer _server;
    AsyncEventSource _events;
    SystemConfig *_cfg = nullptr; // Pointer to the main app's config struct
    ActionCallback _actionCb = nullptr;
    LogSink _debugCb = nullptr;

    // One handler per route with a real body (#90); the one-liners are
    // inline lambdas in setupRoutes() instead.
    void handleConfigPage(AsyncWebServerRequest *request);
    void saveConfig(AsyncWebServerRequest *request);
    static void handleLogList(AsyncWebServerRequest *request);
    static void handleLogContent(AsyncWebServerRequest *request);
    static void handleLogDownload(AsyncWebServerRequest *request);
    static void handleGraph(AsyncWebServerRequest *request);
    void setupRoutes();

    // Validates the "file" request param against SDLogger::listLogFiles(). On
    // success returns true with outName/outSize populated. On failure it sends
    // the error response itself (400 missing param, 404 unknown file) - callers
    // just do `if (!findLogFile(request, name, size)) return;`.
    static bool findLogFile(AsyncWebServerRequest *request, String &outName, uint32_t &outSize);
};