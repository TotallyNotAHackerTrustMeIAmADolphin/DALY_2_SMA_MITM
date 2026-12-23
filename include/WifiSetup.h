#pragma once
#include "LogSink.h"

// Public build only (docs/adr/0003-...md): WiFi credentials come from NVS and
// are entered over USB in the browser installer, instead of secrets.h.
namespace WifiSetup
{
    // Starts WiFi (DHCP) with the saved network, if any. Doesn't wait.
    void begin(LogSink log);
    // Serves the installer on the USB serial port. Call from loop().
    void poll();
}
