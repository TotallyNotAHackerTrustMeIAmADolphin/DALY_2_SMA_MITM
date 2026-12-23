#include "WebDashboard.h"
#include "WebPages.h"
#include "SDLogger.h"
#include "TelemetryJson.h"
#include "Diagnostics.h"
#include "SettingFormat.h"
#include "ConfigStore.h"
#include "ConfigForm.h"
#include "MutexLock.h"
#include <cstddef>
#include <memory>

// Guards currentData/cfg; defined in main.cpp. Only saveConfig() below
// touches it in this file.
extern SemaphoreHandle_t dataMutex;

namespace
{
    // Every setting is a Setting<T> member of SystemConfig (include/
    // SystemConfig.h) that carries its own key, label, unit, range and
    // default, and whose set() refuses anything outside that range.
    // ConfigStore::load(), saveConfig() and the /config page just loop over
    // cfg.all().

    // saveConfig()'s dataMutex take - see the comment at its call site.
    constexpr TickType_t kSaveLockTimeout = pdMS_TO_TICKS(300);

    // Closes a log download whose client has acknowledged nothing for this long.
    constexpr uint32_t kDownloadIdleTimeoutS = 15;

    // A value or limit of s, formatted with its display precision - for the
    // /config page and range text, not the [CFG] log (see formatSettingValue).
    String formatNumber(const SettingBase &s, double v)
    {
        char buf[24];
        formatSettingFixed(s, v, buf, sizeof(buf));
        return String(buf);
    }

    // The setting's <input> plus a "min-max unit - default" line under it,
    // so the browser enforces the same range as set() and the page can't
    // state a range or default the firmware doesn't use. Always with a min:
    // without one the browser counts steps from the stored value (stored
    // 51, step 5: typing 60 was refused).
    String inputTag(const SettingBase &s)
    {
        return String("<div class=\"field\"><input type=\"number\" name=\"") + s.key() + "\" step=\"" + s.step() +
               "\" min=\"" + formatNumber(s, s.min()) + "\" max=\"" + formatNumber(s, s.max()) +
               "\" value=\"" + formatNumber(s, s.value()) + "\"><span class=\"range\">" +
               formatNumber(s, s.min()) + "&ndash;" + formatNumber(s, s.max()) + " " + s.unit() +
               " &middot; default " + formatNumber(s, s.def()) + "</span></div>";
    }
}

WebDashboard::WebDashboard(uint16_t port)
    : _server(port), _events("/events") {}

void WebDashboard::begin(SystemConfig &cfg)
{
    _cfg = &cfg;

    setupRoutes();

    _server.addHandler(&_events);
    _server.begin();
}

void WebDashboard::setActionCallback(ActionCallback cb)
{
    _actionCb = cb;
}

void WebDashboard::setDebugCallback(LogSink cb)
{
    _debugCb = cb;
}

void WebDashboard::broadcastLog(const char *msg)
{
    // Send string to the "log" event listener in the JS
    _events.send(msg, "log", millis());
}

void WebDashboard::broadcastTelemetry(const DashboardData &data, const TelemetryJson::LiveStatus &live)
{
    char json[1024]; // TelemetryJson::format() needs ~500 B; see its own comment.
    if (TelemetryJson::format(data, live, json, sizeof(json)))
        _events.send(json, "data", millis());
}

void WebDashboard::saveConfig(AsyncWebServerRequest *request)
{
    // Reading *_cfg without the lock is fine throughout: this handler is its
    // only writer and always runs on the async_tcp task.
    SystemConfig copy = *_cfg;

    std::vector<String> errors;
    ConfigForm::Result result = ConfigForm::apply(
        copy,
        [request](const char *key) -> const char *
        { return request->hasParam(key) ? request->getParam(key)->value().c_str() : nullptr; },
        [&errors](const char *msg)
        { errors.push_back(String(msg)); });

    if (!result.ok)
    {
        String body;
        for (const String &msg : errors)
        {
            body += msg + "\n";
            // One log line per violation: logTo's buffer is 256 bytes, and
            // one call with embedded newlines would both truncate and leave
            // the continuation lines untimestamped.
            logTo(_debugCb, "[WEB] /save refused: %s\n", msg.c_str());
        }
        request->send(400, "text/plain", body + "Nothing saved.\n");
        return;
    }

    // The pre-save values, for the "[CFG] <label>: <old> -> <new>" log lines
    // below. On the heap: one SystemConfig on this task's stack is enough (#135).
    const std::unique_ptr<const SystemConfig> before(new SystemConfig(*_cfg));

    // canTask reads *_cfg under dataMutex and only waits 20 ms for it per
    // 250 ms SMA frame, so this holds the lock for nothing but the publish
    // itself; the NVS write (flash erase/write, tens of ms) runs after the
    // lock is released (#21).
    if (MutexLock lock{dataMutex, kSaveLockTimeout})
    {
        *_cfg = copy;
    }
    else
    {
        logTo(_debugCb, "[WEB] /save refused: config busy\n");
        request->send(503, "text/plain", "Device busy, please try Save again");
        return;
    }

    ConfigStore::store(copy);

    // Only now that the save has fully succeeded (published under the lock
    // and written to NVS), never for a refused save.
    ConfigForm::logChanges(*before, copy, [this](const char *line)
                            { logTo(_debugCb, "%s", line); });

    request->redirect("/");
}

bool WebDashboard::findLogFile(AsyncWebServerRequest *request, String &outName, uint32_t &outSize)
{
    if (!request->hasParam("file"))
    {
        request->send(400, "text/plain", "Missing file parameter");
        return false;
    }
    String requested = request->getParam("file")->value();

    // Only match names we actually listed ourselves - this doubles as the
    // path-traversal guard, since our filenames never contain '/' or '..'.
    std::vector<SDLogger::LogFileInfo> files;
    if (!SDLogger::listLogFiles(files))
    {
        // Distinguish "SD card busy/not ready" from "genuinely no such file"
        // below - otherwise a transient lock timeout looks like a 404 and
        // misleads anyone debugging it.
        request->send(503, "text/plain", "SD card busy, try again");
        return false;
    }

    for (const SDLogger::LogFileInfo &f : files)
    {
        if (f.name == requested)
        {
            outName = f.name;
            outSize = f.size;
            return true;
        }
    }

    request->send(404, "text/plain", "Unknown log file");
    return false;
}

namespace
{
    // ReadResult -> status code, once, for /api/logs/content, /graph and
    // /download. tooLargeBody differs per route (different caps).
    void sendReadFailure(AsyncWebServerRequest *request, SDLogger::ReadResult r, const char *tooLargeBody)
    {
        switch (r)
        {
        case SDLogger::ReadResult::Busy:
            request->send(503, "text/plain", "SD card busy, try again");
            return;
        case SDLogger::ReadResult::NotFound:
            request->send(404, "text/plain", "Unknown log file");
            return;
        case SDLogger::ReadResult::TooLarge:
            request->send(413, "text/plain", tooLargeBody);
            return;
        case SDLogger::ReadResult::Ok:
            return;
        }
    }
}

namespace
{
    // Both action routes differ only in which UiAction they apply.
    void respondToAction(AsyncWebServerRequest *request, ActionCallback cb, UiAction action)
    {
        bool applied = cb && cb(action);
        request->send(applied ? 200 : 503, "text/plain", applied ? "OK" : "Device busy, try again");
    }
}

void WebDashboard::handleConfigPage(AsyncWebServerRequest *request)
{
    String h = String(config_html);
    // Each setting's label and <input> (value, min, max, step, range line)
    // come from the Setting itself, via !!LABEL_<key>!! and !!IN_<key>!!.
    for (const SettingBase *s : static_cast<const SystemConfig *>(_cfg)->all())
    {
        h.replace(String("!!LABEL_") + s->key() + "!!", s->label());
        h.replace(String("!!IN_") + s->key() + "!!", inputTag(*s));
    }
    request->send(200, "text/html", h);
}

void WebDashboard::handleLogList(AsyncWebServerRequest *request)
{
    std::vector<SDLogger::LogFileInfo> files;
    // Same 503 as findLogFile(): a busy card must not read as "no log
    // files yet" (#67).
    if (!SDLogger::listLogFiles(files))
    {
        request->send(503, "text/plain", "SD card busy, try again");
        return;
    }

    String json = "[";
    for (size_t i = 0; i < files.size(); i++)
    {
        if (i > 0)
            json += ",";
        json += "{\"name\":\"" + files[i].name + "\",\"size\":" + String(files[i].size) + "}";
    }
    json += "]";
    request->send(200, "application/json", json);
}

void WebDashboard::handleLogContent(AsyncWebServerRequest *request)
{
    String name;
    uint32_t size;
    if (!findLogFile(request, name, size))
        return;

    // Deliberately conservative, not "as much as fits in RAM": this is a
    // single contiguous String, copied again internally by beginResponse().
    // Live-tested at 64KB with 80KB+ free heap and it still failed -
    // getMaxAllocHeap() showed only ~43KB was actually contiguous, so the
    // copy silently produced an empty String (no error, just
    // content-length: 0) rather than the requested tail. 8KB stays
    // comfortably under real-world fragmentation on this device. A
    // chunked/streaming response (like /api/logs/download already uses)
    // would remove this ceiling entirely if a larger tail is ever needed.
    const size_t maxBytes = 8192;
    String content;
    SDLogger::ReadResult r = SDLogger::readTail(name, content, maxBytes);
    if (r != SDLogger::ReadResult::Ok)
    {
        sendReadFailure(request, r, "File too large to view (over 512KB) - try Download instead");
        return;
    }

    AsyncWebServerResponse *response = request->beginResponse(200, "text/plain", content);
    if (size > maxBytes)
    {
        response->addHeader("X-Truncated", "1");
    }
    request->send(response);
}

void WebDashboard::handleLogDownload(AsyncWebServerRequest *request)
{
    String name;
    uint32_t size;
    if (!findLogFile(request, name, size))
        return;

    std::shared_ptr<SDLogger::Download> download;
    SDLogger::ReadResult r = SDLogger::openDownload(name, download);
    if (r != SDLogger::ReadResult::Ok)
    {
        sendReadFailure(request, r, "");
        return;
    }

    // The filler owns the open file, so it closes with the response, whoever
    // ends the connection. No lock is held between two calls (#135).
    AsyncWebServerResponse *response = request->beginResponse(
        name.endsWith(".csv") ? "text/csv" : "text/plain", download->size(),
        [request, download](uint8_t *buffer, size_t maxLen, size_t index) -> size_t
        {
            // send() cleared the rx timeout, and AsyncTCP's ack timeout misses
            // a client that vanishes after a partial ACK. The first call here
            // comes after send(), so this one sticks.
            if (index == 0)
                request->client()->setRxTimeout(kDownloadIdleTimeoutS);

            // 0 on a card failure ends the response short of Content-Length, so
            // the client sees a failed download. Don't client()->close() here:
            // the first call runs inside AsyncTCP's receive handler, which
            // still uses the client afterwards. Nor RESPONSE_TRY_AGAIN: with
            // nothing in flight the library can stop calling back after it.
            return download->read(buffer, maxLen);
        });
    response->addHeader("Content-Disposition", "attachment; filename=\"" + name + "\"");
    request->send(response);
}

void WebDashboard::handleGraph(AsyncWebServerRequest *request)
{
    String name;
    uint32_t size;
    if (!findLogFile(request, name, size))
        return;

    if (!name.endsWith(".csv"))
    {
        request->send(400, "text/plain", "Not a telemetry CSV file");
        return;
    }

    // 300, not readGraphSeries' own 2000-point ceiling: request->send()
    // needs this whole CSV as one contiguous String, same as
    // /api/logs/content - live-tested at 600 points (~42KB) with a
    // fragmented heap (getMaxAllocHeap() well under that) and it came back
    // as a silent empty 200 response. 300 points keeps output small enough
    // to reliably fit, and is still plenty of resolution for a trend chart
    // at typical browser widths.
    String csv;
    SDLogger::ReadResult r = SDLogger::readGraphSeries(name, 300, csv);
    if (r != SDLogger::ReadResult::Ok)
    {
        sendReadFailure(request, r, "Failed to read file (it may be too large to graph - try Download instead)");
        return;
    }

    request->send(200, "text/csv", csv);
}

void WebDashboard::setupRoutes()
{
    _server.on("/", HTTP_GET, [](AsyncWebServerRequest *r)
               { r->send(200, "text/html", index_html); });
    _server.on("/forceCharge/on", HTTP_POST, [this](AsyncWebServerRequest *r)
               { respondToAction(r, _actionCb, UiAction::ForceChargeOn); });
    _server.on("/forceCharge/off", HTTP_POST, [this](AsyncWebServerRequest *r)
               { respondToAction(r, _actionCb, UiAction::ForceChargeOff); });
    _server.on("/resetSMA", HTTP_POST, [this](AsyncWebServerRequest *r)
               { respondToAction(r, _actionCb, UiAction::ResetSma); });
    _server.on("/config", HTTP_GET, [this](AsyncWebServerRequest *r)
               { handleConfigPage(r); });
    _server.on("/save", HTTP_GET, [this](AsyncWebServerRequest *r)
               { saveConfig(r); });
    _server.on("/logs", HTTP_GET, [](AsyncWebServerRequest *r)
               { r->send(200, "text/html", logs_html); });
    _server.on("/api/logs/list", HTTP_GET, handleLogList);
    _server.on("/api/logs/content", HTTP_GET, handleLogContent);
    _server.on("/api/logs/download", HTTP_GET, handleLogDownload);
    // Both coredump routes, and the comment on why their registration order
    // matters, live in Diagnostics::registerRoutes() (#90) - neither is web
    // code.
    Diagnostics::registerRoutes(_server);
    _server.on("/graphs", HTTP_GET, [](AsyncWebServerRequest *r)
               { r->send(200, "text/html", graphs_html); });
    _server.on("/api/logs/graph", HTTP_GET, handleGraph);
}