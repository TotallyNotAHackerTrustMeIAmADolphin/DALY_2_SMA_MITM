#pragma once
#include "LogSink.h"

// Public build only (docs/adr/0003-...md): WiFi credentials come from NVS and
// are entered over USB in the browser installer, instead of secrets.h.
namespace WifiSetup
{
    // Starts the task that answers the installer on the USB serial port.
    // Call first thing in setup(): opening the port can reset the board, and
    // the installer takes it for an empty one after 1.5 s without an answer.
    void startTask();
    // Starts WiFi (DHCP) with the saved network, if any. Doesn't wait.
    void begin(LogSink log);
}
