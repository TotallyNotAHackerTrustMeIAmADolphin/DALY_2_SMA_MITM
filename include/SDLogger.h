#pragma once
#include <Arduino.h>
#include <FS.h>
#include <vector>
#include <atomic>
#include <memory>
#include "DashboardData.h"
#include "MutexLock.h"
#include "LogSink.h"

// Background SD-card logger for BMS/SMA telemetry and system events.
// Writes happen on a single dedicated FreeRTOS task, fed by a queue, so
// callers on either core never block on (or contend for) the SPI/SD bus.
// Reads go straight to SD under the same lock, one batch at a time: the writer
// can append between two batches of one read, never during one.
class SDLogger
{
public:
    // One entry from listLogFiles(): a bare filename (no leading '/') and
    // its size in bytes.
    struct LogFileInfo
    {
        String name;
        uint32_t size;
    };

    // What readTail()/readGraphSeries()/openDownload() can return: Ok, a
    // busy lock (or the card never mounted), the file not opening, or the
    // source file over the function's own size cap (openDownload() has none).
    enum class ReadResult
    {
        Ok,
        Busy,
        NotFound,
        TooLarge,
    };

    // Mounts the card and starts the background writer task.
    // Returns false if no card is present / mount fails.
    static bool begin();

    // Attach a logging function, called for mount/init failures. Set this
    // before begin() to have those failures reach netLog() too.
    static void setDebugCallback(LogSink cb);

    // Enqueues a telemetry snapshot for the CSV log. Safe to call from any task.
    static void logTelemetry(const DashboardData &data);

    // Enqueues a free-text event line for the .log file. Safe to call from any task.
    static void logEvent(const char *msg);

    // Lists .csv/.log files on the card, oldest first (see LogFileOrder.h).
    // False if not ready or busy - not the same as "no files yet".
    static bool listLogFiles(std::vector<LogFileInfo> &outFiles);

    static ReadResult readTail(const String &fileName, String &outContent, size_t maxBytes);

    // Decimates a telemetry CSV (a name listLogFiles() returned) down to
    // at most targetPoints rows of Timestamp,PackV,PackI,SOC,MinCellV,
    // MaxCellV,ReqI, so the output stays small regardless of source size.
    static ReadResult readGraphSeries(const String &fileName, size_t targetPoints, String &outCSV);

    // An open log file being sent to a client. Takes the SD lock per read(),
    // never between them: a client can take minutes over a download, and the
    // writer needs the card meanwhile (#135). The file closes when the last
    // shared_ptr goes.
    class Download
    {
    public:
        explicit Download(const File &file) : file_(file), size_(file_.size()) {}
        ~Download();
        Download(const Download &) = delete;
        Download &operator=(const Download &) = delete;

        // Size when opened. The writer may append to today's file while it
        // is being sent; those rows are not part of this download.
        uint32_t size() const { return size_; }

        // Next bytes in file order. 0 before size() bytes were delivered
        // means the card failed or stayed busy: give the transfer up.
        size_t read(uint8_t *buf, size_t len);

    private:
        File file_;
        uint32_t size_;
    };

    // Opens fileName (a name listLogFiles() returned) for sending. Busy if
    // another download is still open - one at a time, to keep file handles
    // free for the writer. Call from async_tcp only.
    static ReadResult openDownload(const String &fileName, std::shared_ptr<Download> &out);

    // Snapshot of the writer's drop/failure counters, folded into the
    // periodic health log.
    struct Stats
    {
        uint32_t droppedQueueFull;
        uint32_t droppedLockTimeout;
        uint32_t writeFailures;
    };
    static Stats stats();

private:
    static void loggingTask(void *parameter);
    // timeinfo/haveClock: the caller's own single clock read (LocalClock::
    // localNow()), so the log path and the row's own timestamp always
    // agree, even right at a day boundary.
    static String currentLogPath(const tm &timeinfo, bool haveClock, const char *extension);
    static void writeCSVHeaderIfMissing(const String &path);
    static void logFailure(const char *msg);

    static bool initialized;
    static QueueHandle_t logQueue;
    static SemaphoreHandle_t sdMutex_;
    // The download in progress, if any. Only touched on async_tcp.
    static std::weak_ptr<Download> activeDownload_;

    // Backing counters for stats().
    static std::atomic<uint32_t> droppedQueueFull_;
    static std::atomic<uint32_t> droppedLockTimeout_;
    static std::atomic<uint32_t> writeFailures_;
    static LogSink debugCb;
};
