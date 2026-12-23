# 0003 - Public build and browser installer

## Status
Accepted.

## Context
The firmware should also run at people who don't have PlatformIO, can't edit
a header and don't know what an IP address is. ADR 0002 compiles the WiFi
credentials and a static IP into the image. Such an image can't be handed to
anyone: it contains the owner's password in readable form and fits one
network only. The default current limits (250/500 A) also fit one pack only.

## Decisions

**A second build, not a second firmware.** `[env:public]` defines
`BRIDGE_PUBLIC_BUILD`. Everything about the BMS, the limits and CAN is the
same code. Only these differ:

| | Own build (default) | Public build |
|---|---|---|
| Network | `include/secrets.h`, static IP | NVS (`bms-wifi`), DHCP, `bms-bridge.local` |
| `secrets.h` | included | never included |
| Max Charge / Discharge Amps default | 250 A / 500 A | 0 A / 0 A |
| Updates | OTA | USB, from the installer page; no OTA port |
| Boot | waits up to ~15 s for WiFi and NTP | doesn't wait |

**0 A until configured.** We know nothing about the pack a public image ends
up on, so it allows nothing until someone enters the limits. Trickle and limp
current are capped at them (#140), so 0 A really is 0 A.

**Limits already on the board are kept.** The main use is updating a board
that already runs in its system with an own build, by someone who can't
judge the limits. Both builds use the same NVS namespace, and the installer
asks before erasing, with "no" as the default. The price: a board moved over
from another system keeps that pack's limits unless "Erase device" is ticked,
which the page asks for. A limit that was never saved was running on the own
build's 250/500 A default and becomes 0 A, so the page has the user compare
all values with a screenshot taken before.

**WiFi over USB, in the installer.** The page (`installer/index.html`) uses
[ESP Web Tools](https://esphome.github.io/esp-web-tools/), which flashes over
Web Serial and then sets up WiFi with the Improv Serial protocol. The board's
side is `include/ImprovSerial.h` (pure, tested) with `src/WifiSetup.cpp` as
the adapter. The alternative, a setup access point with its own web page,
needs more code, a second network to join, and an open network in the house
whenever the WiFi is down. Credentials are saved only after they worked, and
a failed attempt returns to the saved network. A separate task answers the
installer from the first moment of `setup()`: opening the port can reset the
board, and after 1.5 s without an answer the installer offers only a first
install, not an update or WiFi setup.

**No OTA in the public build.** `ArduinoOTA` has no password here, and nobody
at the other end needs it. A USB-flashed image isn't subject to rollback.

**Published by hand, from CI.** `.github/workflows/installer.yml` builds from
a clean checkout, which has no `secrets.h`, and publishes to GitHub Pages only
when started by hand: whatever is there gets flashed onto other people's
boards. `scripts/make_installer.py` pins ESP Web Tools by hash and serves it
from the page itself, because that code sees the WiFi password.

## Consequences
- Raise the version with every publication. The installer offers an update
  only if it differs, and an update keeps NVS (WiFi and settings).
- The name in the manifest must stay equal to the one the firmware reports,
  or the installer takes the board for a different product.
- Changes to boot or networking must be built and checked for both builds.
