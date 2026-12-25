# Daly → SMA CAN bridge

**Let your weakest cell set the current limit, not a guessed state of charge.**

[![License: GPL-3.0](https://img.shields.io/badge/license-GPL--3.0-blue)](LICENSE)
[![Built with PlatformIO](https://img.shields.io/badge/built%20with-PlatformIO-orange)](https://platformio.org/)

ESP32 firmware that sits between a **Daly Smart BMS** (RS485) and an **SMA Sunny
Island** battery inverter (CAN). It reads every cell in a 16S LiFePO4 pack, works
out how much current the pack can take right now, and tells the inverter four
times a second. It runs on a LilyGO T-CAN485 board and has its own web dashboard.

![Dashboard with pack values, the charge limit, all 16 cell voltages and the live log](docs/images/dashboard.png)

<sub>The real dashboard, showing simulated data.</sub>

> [!WARNING]
> This firmware controls high-power charging and discharging of a real battery.
> The default limits (250 A charge, 500 A discharge) suit one particular pack,
> **not yours**. Read [Safety](#safety) before you connect the inverter.

## Why

A pack is only as full as its fullest cell. A limit based on state of charge can't
see that cell: it moves in coarse steps and drifts, while a single cell runs into
overvoltage and the BMS disconnects the whole pack under load.

This bridge ignores state of charge when it sets limits. The **highest** cell
limits charging and the **lowest** cell limits discharging, along a smooth curve
called the *glideslope*:

<picture>
  <source media="(prefers-color-scheme: dark)" srcset="docs/images/glideslope-dark.svg">
  <img alt="Charge limit: 250 A up to 3.375 V, tapering to 2 A at 3.425 V, and 0 A from 3.450 V. Discharge limit: 500 A down to 3.100 V, tapering to 15 A at 3.065 V, and 0 A from 3.000 V down." src="docs/images/glideslope-light.svg">
</picture>

Two more details make it work on a real pack:

- **Spikes and noise are treated differently.** The taper uses a moving average,
  so limits don't jitter. The trickle and 0 A steps use the latest raw reading, so
  a cell that jumps is caught on the next poll, not when the average catches up.
  [This decision came from a real incident.](docs/adr/0001-raw-vs-smoothed-cell-voltage.md)
- **An uneven pack gets less current.** When the gap between the highest and lowest
  cell passes 60 mV, both limits shrink, down to trickle and limp current at 150 mV.

## What you get

- **Fails to zero.** If good BMS data stops, the last limits hold for up to 60 s (you
  can change this), then both drop to 0 A. Nothing is sent to the inverter until the
  BMS has delivered real data.
- **Winter force charge.** If any cell sags too low, the bridge blocks discharge and
  reports 2 % state of charge, so the Sunny Island charges from the grid. You can
  also start it by hand, but then **you must stop it by hand** too.
- **Live dashboard.** Pack values, all 16 cells and an event log, in any browser.
- **History on SD card.** A CSV row every 10 seconds plus an event log, one file of
  each per day, to view, graph or download from the browser.
- **BMS protection log.** MOSFET states and alarms are recorded when they change, to
  compare with the inverter's own event log after a fault.
- **Self-recovery.** The CAN driver restarts itself after a bus fault. An OTA update
  that can't reach WiFi, the BMS or the inverter is rolled back on the next reset.
- **Tested logic.** The limit math and both protocols have unit tests that run on
  your computer, with address and undefined-behaviour sanitizers on.

![Graphs of pack current against the requested limit, and of the lowest and highest cell over one day](docs/images/graphs.png)

<sub>A simulated sunny day, using the firmware's own limit code. The charge limit
falls as the highest cell nears its target, and the pack current follows it down.</sub>

## How it works

```mermaid
flowchart LR
    BMS["Daly Smart BMS<br/>16 cells"] -- "RS485, 9600 baud<br/>about every 2.4 s" --> C0
    subgraph ESP["LilyGO T-CAN485 (ESP32)"]
        C0["Core 0<br/>read and smooth"] --> C1["Core 1<br/>work out limits"]
        C1 --> LOG["Dashboard<br/>and SD log"]
    end
    C1 -- "CAN, 500 kbit/s<br/>every 250 ms" --> SI["SMA Sunny Island"]
    SI -- "mode, grid state" --> C1
```

BMS polling and the inverter link run on separate cores, so waiting for the BMS
doesn't hold up the inverter. Both start before WiFi does, and keep working without it.

## Hardware

| Part | Notes |
|---|---|
| [LilyGO T-CAN485](https://github.com/Xinyuan-LilyGO/T-CAN485) | ESP32 with CAN, RS485 and a microSD slot |
| SMA Sunny Island | Used with an 8.0H-13 cluster, set up for a lithium battery with an external BMS |
| Daly Smart BMS with RS485 | **16S LiFePO4 only.** The cell count is fixed in the firmware |
| microSD card, FAT32 | Optional, for logs and graphs. Insert it before power-up |

### Wiring

| T-CAN485 | Connects to |
|---|---|
| RS485 `A` / `B` / `GND` | Daly RS485 `A` / `B` / `GND` |
| CAN `H` | Sunny Island ComSync RJ45, **pin 4** (CAN-High) |
| CAN `L` | Sunny Island ComSync RJ45, **pin 5** (CAN-Low) |
| CAN `GND` | Sunny Island ComSync RJ45, **pin 2** (ground) |

Pin numbers are from [SMA's manual](https://manuals.sma.de/SI-13/en-US/1414285707.html);
check the one for your model. Don't leave out the ground wire. The CAN bus needs a
terminator at **each end**: SMA fits one in the ComSyncOut socket. At the bridge end,
turn on the board's 120 Ω switch, or fit a resistor if yours has none.

## Get started

These steps are for your own build. For someone without programming tools there is a
[browser installer](#giving-it-to-someone-else).

You need [PlatformIO](https://platformio.org/install) and a USB cable.

**1. Add your network settings.** This file is ignored by git, so it stays private.

```sh
cp include/secrets_example.h include/secrets.h
```

Fill in the WiFi name and password, a free static IP address, and your network's
gateway, subnet and DNS servers.

**2. Flash over USB.** The first flash has to be over USB.

```sh
pio run -e lilygo-t-can485-usb -t upload
```

**3. Connect the BMS only.** Open `http://<the IP you chose>` and compare the cell
voltages with a multimeter.

**4. Set your own limits** on the Configuration page. Start well below what your
cells, cables and fuses are rated for.

**5. Connect the CAN cable** and watch the first full charge and discharge.

### Later updates

```sh
pio run -t upload    # over WiFi, to the address in secrets.h
```

Two minutes after starting, new firmware is confirmed once WiFi is up, the BMS is answering
and something on the CAN bus has acknowledged a message. A reset before that boots the
previous version. Wait for `[SYS] Firmware confirmed` in the log before you update again.

**Keep the inverter on and connected while you update.** Without it the new firmware is
never confirmed, a second update is refused, and the next reset brings the old version back.

### Giving it to someone else

Never send anyone your own firmware file: your WiFi password can be read from it. There
is a separate public build for this, installed from a web page:

- It works in Chrome or Edge on a computer, with the board plugged in over USB.
- WiFi is set up on the same page. No IP address needed, the board is at
  `http://bms-bridge.local`.
- On a new board, both current limits start at **0 A** until someone enters the right ones
  for that pack. A board that already runs your own build keeps its limits.
- Updates use the same page and keep all settings.

To publish the page, turn on GitHub Pages once (*Settings → Pages → Source: GitHub
Actions*), then run *Actions → Publish installer* with a new version number.

## Settings

Change these on the Configuration page. They apply at once and survive a restart.
Values out of range are refused, and so are voltage thresholds in the wrong order.

A maximum always wins: set Max Charge Amps or Max Discharge Amps to 0 A and nothing is
allowed in that direction, whatever Trickle Amps and Limp Amps say.

<details>
<summary><b>All 17 settings and their defaults</b></summary>

| Setting | Default | What it does |
|---|---|---|
| **Charging** | | |
| Max Charge Amps | 250 A | Highest charge current. 0 A stops charging |
| Start Taper Vpc | 3.375 V | Highest cell above this: current starts to fall |
| Target Trickle Vpc | 3.425 V | Highest cell at this: trickle current only |
| Trickle Amps | 2 A | Current left for balancing. Never above Max Charge Amps |
| Max Charge Vpc | 3.450 V | Highest cell at this: 0 A. Also sets the pack voltage limit (× 16). Can't be set above 3.550 V |
| **Winter force charge** | | |
| Maint. Start Vpc | 3.030 V | Lowest cell below this: start charging from the grid |
| Maint. Stop Vpc | 3.220 V | Lowest cell above this: stop. Doesn't stop a force charge started by hand |
| Maintenance Amps | 20 A | Highest force-charge current. Never exceeds the normal charge limit |
| **Discharging** | | |
| Max Discharge Amps | 500 A | Highest discharge current. 0 A stops discharging |
| Start Taper Vpc (D) | 3.100 V | Lowest cell below this: current starts to fall |
| Target Limp Vpc | 3.065 V | Lowest cell at this: limp current only |
| Limp Amps | 15 A | Current left to keep essentials running. Never above Max Discharge Amps |
| Min Discharge Vpc | 3.000 V | Lowest cell at this: 0 A. Also sets the pack voltage limit (× 16) |
| **Tuning** | | |
| Voltage Window | 12 samples | Length of the moving average, about 29 s |
| BMS timeout | 60 s | No complete BMS reading for this long: 0 A |
| Cell spread: start derating | 60 mV | Gap at which limits start to shrink |
| Cell spread: full derating | 150 mV | Gap at which only trickle and limp current remain. Keep it above the start value |

</details>

## Safety

- **Keep the BMS protection on.** The bridge asks the inverter to slow down. Only the
  BMS, fuses and contactors can disconnect the pack.
- **A silent bridge doesn't send 0 A.** If it loses power, crashes or loses the CAN bus,
  it sends nothing. Check what your inverter does when BMS messages stop.
- **Grey numbers are old numbers.** If the BMS or the bridge goes quiet, the dashboard
  turns grey after 15 to 20 seconds and a red banner says why.
- **There is no temperature protection here.** The bridge reads no sensor and always
  reports 22 °C to the inverter. Charging LiFePO4 below 0 °C damages it, so the BMS
  must block that.
- **There is no login.** Anyone on your network can change limits or flash firmware.
  Use a trusted network and never expose the bridge to the internet.
- **Cell limits assume LiFePO4** and a BMS overvoltage cutoff of 3.65 V.

## Dashboard buttons

| Button | What it does |
|---|---|
| **Trigger force charge** | Charges from the grid and blocks discharge until you press it again or the bridge restarts. While an *automatic* force charge runs the button is disabled, because that one ends by itself |
| **Clear SMA error (Reset)** | Sends a discharge voltage limit of 0 V for 5.5 seconds, imitating a battery disconnect, to clear a latched inverter fault |

## Reference

<details>
<summary><b>CAN frames</b></summary>

11-bit identifiers, 500 kbit/s, little-endian.

| ID | Direction | Content |
|---|---|---|
| `0x351` | to inverter | Charge voltage limit, charge current limit, discharge current limit, discharge voltage limit |
| `0x355` | to inverter | State of charge (2 % during force charge), state of health (always 100 %) |
| `0x356` | to inverter | Pack voltage, current, temperature (always 22.0 °C) |
| `0x359` | to inverter | Force-charge flag |
| `0x35E`, `0x35F` | to inverter | Identification, on every 11th cycle |
| `0x300` | from inverter | Grid present |
| `0x305` | from inverter | Charge mode |

</details>

<details>
<summary><b>HTTP endpoints</b></summary>

| Path | Returns |
|---|---|
| `/events` | Live values and log lines as server-sent events (`data`, `log`) |
| `/api/logs/list` | Files on the SD card, as JSON |
| `/api/logs/content?file=` | The last 8 KB of a file, for files up to 512 KB |
| `/api/logs/download?file=` | The whole file |
| `/api/logs/graph?file=` | A day's CSV, thinned to about 300 points |
| `/api/coredump/summary`, `/api/coredump` | Details of the last crash, if there was one |
| `POST /forceCharge/on`, `POST /forceCharge/off` | **Starts or stops manual force charge** |
| `POST /resetSMA` | **Runs the inverter reset** described above |
| `/save` | **Changes settings.** Used by the Configuration page |

</details>

<details>
<summary><b>Troubleshooting</b></summary>

| Symptom | Check |
|---|---|
| "Waiting for BMS data" | RS485 `A`/`B` swapped, or a missing ground |
| Dashboard works, inverter sees no battery | CAN ground on pin 2, termination at both ends, inverter battery type |
| Grey numbers and a red banner | The banner says which link is lost: the BMS or the bridge itself |
| Firmware is never confirmed | The log line `Firmware NOT confirmed` names what is missing: WiFi, BMS data or the inverter |
| Charge limit is 0 A | A cell is at Max Charge Vpc, or BMS data is stale. The log says which |
| Charge limit is lower than expected | The highest cell is in the taper, the cells are uneven (Cell Spread card), or force charge is on |
| Battery won't discharge | Force charge is on, or a cell is at Min Discharge Vpc |
| A full day's CSV won't open under Logs | It is over 512 KB. Use Download or Graphs |
| "No log files found" | Insert the SD card, then restart the bridge |
| Logs work, graphs stay empty | Your browser loads Chart.js from the internet, so it needs a connection |
| Log times are off by hours | The time zone is Central European. Change `kTimeZone` in `src/main.cpp` |

</details>

## Development

```sh
pio run              # build
pio test -e native   # unit tests, on your computer
```

> [!CAUTION]
> Always include `-e native`. Tests must never be flashed onto a live bridge.

The limit math is in [`include/Glideslope.h`](include/Glideslope.h), and what gets
sent each cycle is decided in [`include/StatusFrame.h`](include/StatusFrame.h). Both
are plain C++ with no hardware dependencies. [`CLAUDE.md`](CLAUDE.md) has the rules
every change must keep, [`docs/architecture.md`](docs/architecture.md) the full module
map, and [`docs/adr/`](docs/adr/) explains the bigger decisions.

Found a problem? Open an issue and attach that day's log and CSV.

## License

[GPL-3.0](LICENSE). Provided as is, without any warranty: you are responsible for
your battery, your inverter and your house. This is an independent project, not
affiliated with SMA, Daly or LilyGO.
