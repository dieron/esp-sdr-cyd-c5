# ESP-SDR on the NM-CYD-C5

A touch-screen spectrum analyzer and waterfall for the **RockBase NM-CYD-C5**
(ESP32-C5, 2.8" 320×240 touch screen). It uses the chip's own dual-band Wi-Fi
radio as the receiver, so it covers **2.4 GHz and 5 GHz** with no extra RF
hardware.

It's a front end for [ESPARGOS/esp-sdr](https://github.com/ESPARGOS/esp-sdr)
(GPL-3.0). ESP-SDR does the hard part: tuning, gain and raw I/Q snapshots
through the chip's undocumented ADC-dump path. This project draws the result
on the board's screen and drives everything by touch. It's the sibling of
[ESP-SDR on Lilka](https://github.com/dieron/esp-sdr-lilka) (ESP32-S3,
buttons, 2.4 GHz only).

## What you see

```
┌────────────────────────────────────────────────┐
│ 5210 MHZ    REF -42  RNG 65            21FPS   │  status bar
│      5G     M 5180.25 -61 DB                   │
├────────────────────────────────────────────────┤
│ 36    40    44    48                           │  spectrum, Wi-Fi channel numbers
│ ▁▁▁▁╱‾‾‾╲▁▁▁▁▁▁╱‾‾‾╲▁▁▁▁▁▁▁▁▁                  │
├────────────────────────────────────────────────┤
│   5180      5200      5220      5240           │  frequency axis
├────────────────────────────────────────────────┤
│ ░░▒▒▓▓░░░░▒▒▓▓░░░░░░░░░░░░░░                   │  waterfall, newest row on top
├───────┬───────┬───────┬───────┬───────┬────────┤
│ SPAN  │ GAIN  │ PEAK  │ BAND  │ LIST  │ MENU   │  toolbar
│  80M  │  60   │  OFF  │  5G   │       │        │
└───────┴───────┴───────┴───────┴───────┴────────┘
```

Labels along the top of the spectrum, each at a dotted line on its centre
frequency:

* **Wi-Fi channels** (first row, lilac): on 2.4 GHz every channel gets a
  line and 1, 6 and 11 (the three that don't overlap) a number; on 5 GHz
  every 20 MHz channel, 36 to 177, is numbered (fewer when zoomed out).
* **Other channel sets that don't overlap** (second row): **B37 B38 B39**
  (blue) Bluetooth LE advertising channels, 2402 / 2426 / 2480 MHz; **Z15
  Z20 Z25** (green) Zigbee / Thread channels in the gaps between Wi-Fi 1, 6
  and 11, 2425 / 2450 / 2475 MHz; **R1-R8** (orange) FPV Raceband, 5658-5917
  MHz, 37 MHz apart. When two would touch (zoomed out) the later one is left
  out.
* The reddish line in the middle is the tuned centre.

## Touch controls

| Gesture | Action |
| --- | --- |
| Drag sideways (spectrum or waterfall) | Tune. The picture follows your finger; the radio retunes as you go and when you let go. |
| Drag the spectrum up or down | Reference level (the trace follows your finger) |
| Drag the waterfall up or down | Zoom: up = narrower span, down = wider; past 80 MHz you get the band sweep |
| Tap | Marker with frequency and level; tap it again to remove it |
| Hold (0.65 s) | Centre on that frequency (in a sweep: zoom in there at 80 MHz) |
| Tap the frequency | Keypad: type 100 to 6000 MHz |
| Tap the middle of the status bar | Automatic reference level again |
| Tap the right end of the status bar | Pause / resume |

Toolbar:

| Button | Action |
| --- | --- |
| SPAN | 80, 40, 20, 10, 8 or 4 MHz, or SWEEP |
| GAIN | AGC, or a fixed receiver gain index from 10 up to the chip's maximum |
| PEAK | Peak hold on/off (yellow trace) |
| BAND | 2.4 GHz ↔ 5 GHz. Each band remembers its last frequency. |
| LIST | Presets in three tabs: 2.4 GHz, 5 GHz, cellular and more, plus TOOLS. It opens as you left it: same tab, each tab at its scroll position, the last preset or tool you picked marked |
| MENU | Pause, screenshot, marker to peak, display range 40/65/90 dB, waterfall speed, backlight, flip screen, touch calibration, WI-FI SETUP, help |

The **BOOT** key: tap to pause, hold 1 s for a screenshot, hold 4 s for touch
calibration.

Settings and the touch calibration survive power cycles (NVS). So does the
screen: after a power cycle the board comes back where it was, on the
spectrum (with its marker) or in FPV VIDEO (scan, or watching the same
channel with the same fine tune and SIM switch), RADAR (SIM switch) or
WI-FI CHAN (its band), and
the LIST keeps its tab, scroll and last choice. It is
saved 3 s after a change. If a restored tool crashes at start, the next start
skips the restore once and shows the spectrum.

## Tools (plugins)

LIST → **TOOLS** opens specialised screens that take over the radio and the
screen. **< BACK** in the status bar returns to the spectrum. BOOT still
pauses and takes screenshots.

### FPV VIDEO: find and watch analog 5.8 GHz video

Analog FPV video transmitters (drones, FPV cameras) send a PAL or NTSC
picture as FM on one of 48 standard channels. A Wi-Fi chip has no way to see
them, but its raw samples are enough to find them, tell PAL from NTSC, and
rebuild their picture in greyscale.

**SCAN** sweeps 5340–5960 MHz (16 × 40 MHz) and shows:

* a spectrum of the whole range;
* the channel table of bands A, B, E, F, R and L, each cell coloured by its
  level above the noise. Channels above 5850 MHz are shown in yellow: ESP-SDR
  has not confirmed reception there on a C5.

Channels that stand out are captured on their own at 20 MS/s and
FM-demodulated. If the line sync (every 64 µs for PAL, 63.56 µs for NTSC) is
there, the cell reads **PAL** or **NTSC**. Otherwise it is labelled by its
envelope: **FM** (a steady carrier without video sync), **DIG** (continuous
and noise-like, possibly a digital video link) or **PKT** (bursts: Wi-Fi and
other packet radios). A transmitter on the next channel also shows video
sync; it is only labelled on the channel nearest its carrier.

A strong **DIG** cell is then **identified** (about a second): an OFDM test
(the symbol length tells Wi-Fi's 3.2 µs from other systems), its bandwidth
from an 80 MS/s snapshot, and a short listen with the chip's own Wi-Fi
receiver on the Wi-Fi channel over it. Router traffic becomes **WIFI** (blue,
no hit for the phone); OpenIPC digital video (wfb-ng frames) reads **IPC**.
Tap a DIG or WIFI cell for the details, including the network name. With a
FAT32 SD card in, the snapshots are saved as SigMF in `iq/` for a closer look
on a PC (`tools/fpv_iq_report.py`); without a card everything else works the
same. Digital video can't be watched this way: the snapshots are far shorter
than a video frame, and DJI and Walksnail links are proprietary and encrypted.

Tap a channel to **WATCH** it. Each 16,380-sample snapshot holds about 12
video lines; they are placed into the picture by capture time and
re-anchored whenever a snapshot catches the vertical sync. A still scene
builds up in about a second; motion shows as a mix of old and new lines.
Around the picture: level, lines per second, field syncs seen, carrier
offset, sync polarity, envelope and duty. **SCOPE** shows two demodulated
lines with the sync, blanking and white levels. **±1M** fine-tunes, **CLEAR**
restarts the picture.

**SIM** adds a simulated PAL transmitter on R1 (5658 MHz) to the real
captures (real noise and Wi-Fi stay in), so the whole path can be seen
working without a transmitter. The screen says SIM / SIMULATED while it is
on.

How it works and how it was tested: [docs/fpv-video.md](docs/fpv-video.md).

| SCAN | WATCH | SCOPE |
| --- | --- | --- |
| ![FPV scan with SIM](docs/images/fpv-scan.png) | ![FPV picture](docs/images/fpv-watch.png) | ![FPV scope](docs/images/fpv-scope.png) |

(All three with SIM on: the simulated transmitter, not a real one.)

### RADAR: 5 GHz weather and DFS radars

Radars share 5250–5725 MHz with Wi-Fi; an access point must leave a channel
when it hears one (DFS), and Wi-Fi chips never tell you why. Radars send no
data, but their pulses identify them.

**SCAN** steps across 5240–5810 MHz (19 × 30 MHz) and lists each radar it
hears: frequency, pulse width, chirp (a frequency sweep inside the pulse),
pulse repetition interval when known, the Wi-Fi channel it lands on (DFS
marked), level and when it was last heard. The strip on top shows the Wi-Fi
channels (DFS ones in red) and where pulses were seen. An entry stays grey
with **?** until its pulse interval is measured.

Tap an entry for **DETAIL**: it stays on that radar and adds the pulse
repetition interval (PRI) and rate (PRF), the antenna rotation period, the
pulse shape (power, and frequency for chirps), and 64 s of level history in
which each pass of the main beam shows as a spike.

**LOG** lists the events (a radar appearing, or back after a minute). Events,
10-second summaries and the raw samples of strong pulses also go to the
evidence log in flash (and to the SD card when it mounts), to check later
whether something really was a radar: `python tools/cyd_usb.py COM12 log`.

A distant radar is only heard while its main beam sweeps past (the board
listens a few percent of the time), so give SCAN a few minutes. **SIM** adds
two simulated radars to the real captures: a TDWR-like 1.1 µs pulse on
5615.3 MHz (PRI 938 µs, 12 s rotation) and a 30 µs, 2 MHz chirp on 5530.6 MHz.

| SCAN | DETAIL |
| --- | --- |
| ![Radar scan with SIM](docs/images/radar-scan.png) | ![Radar detail with SIM](docs/images/radar-detail.png) |

How it works and how it was tested: [docs/radar.md](docs/radar.md).

### WI-FI CHAN: how busy each Wi-Fi channel really is

A Wi-Fi analyzer app lists networks; this measures the air. It takes many
short snapshots of every channel and shows the share of time each one is in
use (**airtime**), by anything, sorted by the shape of what was there:

* **WI-FI** (blue): wide OFDM bursts, and 802.11b beacons on 2.4 GHz.
* **NARROW** (green): up to 3.75 MHz: Bluetooth, Zigbee/Thread, remotes.
* **OTHER** (grey): in between.
* **STEADY** (orange): on all the time: a carrier, an analog video sender.
* **MAINS** (red outline): busy in step with the 50/60 Hz mains: a microwave
  oven.

The header names the best channel: the quietest of 1, 6 and 11 on 2.4 GHz;
on 5 GHz the quietest channel and 80 MHz block (DFS channels only when
clearly quieter). The white tick on a bar is the recent share; the strip
under the bars shows where in the band the activity is (Bluetooth
advertising channels show as narrow hot spots). Between snapshots the chip's
Wi-Fi receiver listens on one channel at a time and counts the networks and
frames there. **2.4 GHZ / 5 GHZ** pick the band, **CLEAR** starts over; tap a
bar for the channel's details (kinds, strongest burst, where the narrow
bursts are, networks heard, **LISTEN NOW**). Every minute each channel's busy
share goes to the evidence log (`wifi_channels.csv`), so it can run all night.

| 2.4 GHz | 5 GHz |
| --- | --- |
| ![Wi-Fi channels 2.4 GHz](docs/images/wifi-24.png) | ![Wi-Fi channels 5 GHz](docs/images/wifi-5.png) |

How it works and how it was tested: [docs/wifi-channels.md](docs/wifi-channels.md).

### WI-FI WATCH: why does the Wi-Fi drop?

Pick a network and leave the board next to it. It listens to the router's
beacons, disconnect frames and channel switch announcements, measures the
channel with the SDR, and (with **JOIN** and the password) pings the router
and the internet. Each drop is stored with one cause: router changed channel
(DFS radar), went silent (restart), forged or real disconnect frames,
interference, overload, weak signal, router not answering, or internet down
while the Wi-Fi works. Timeline of the last 10 minutes or 2 hours, details per
event, and `wifi_watch.csv` in the evidence log. The password is kept on the
board only after it worked.

How it works and how it was tested: [docs/wifi-watch.md](docs/wifi-watch.md).

### SURVEY: record the Wi-Fi and Bluetooth around, and find one of them

The Lilka's survey app on this board, with 5 GHz added. It listens on every
Wi-Fi channel in turn and to Bluetooth LE (passively: nothing is sent to
anybody), shows what is around now, and records every sighting to the SD card
once you tap START. Tap an access point or a device to **FIND** it: level,
WARMER / COLDER and clicks while you walk. **CARD** uploads finished sessions
to the survey service. Details: [docs/survey.md](docs/survey.md).

## WI-FI SETUP: network, clock, upload server

MENU → **WI-FI SETUP**. Choose a network and type its password; it is saved
only once the board got an address with it, so a typo never replaces a
password that works. The SDR and Wi-Fi share the radio, so the board is online
only while a screen needs it: here, SURVEY (clock and upload) and WI-FI WATCH
(which joins by itself but knows the password).

* **CLOCK** is set by a time server whenever the board is online; **TIME
  ZONE** cycles through the zones (daylight saving included).
* **SET AT START**: join at power-on, set the clock, leave (up to 12 s).
* **SURVEY SERVER** and **TOKEN**: where SURVEY uploads. The stored token is
  never shown, only its last four characters.

## Phone link: positions for what the board finds

The board has no GPS. The **ESP-SDR Companion** Android app
([docs/android-app.md](docs/android-app.md), source in `android/`) gives it
position and time over Bluetooth LE (the APK is on the
[releases page](https://github.com/dieron/esp-sdr-cyd-c5/releases)), and the
board sends back every **hit**:
an FPV VIDEO channel cell where it found analog video, an FM carrier or a
digital-looking signal, and each RADAR once its pulse interval is measured. The app keeps them in its own
log, shows them on a map (OpenStreetMap) and exports CSV, GPX and KML.

* Pick the board once in the app (it shows as `ESP-SDR-XXXX`), start
  logging, and keep the phone near the board. The status bar of a tool shows
  the link: **NO PHONE**, **PHONE NO FIX**, or **GPS 4m 3s** (accuracy and
  age of the last position).
* The receiver and Bluetooth share one radio, and Bluetooth only works while
  the SDR is stopped. So the board talks to the phone in short **link
  windows**: about every 15 s while a tool runs and about 2 s after a hit,
  each about 1 s long (at most 4 s). When no phone shows up, it backs off to
  one window a minute. The tool's screen pauses during a window.
* A hit gets the position of the phone's FIX closest to it in time: usually
  one written about a second after the hit.
* Hits made with SIM on are flagged as simulated and the app shows them
  apart.
* **Check a channel** in the app asks FPV VIDEO (on its scan screen) to
  identify one channel now, as USB `identcell` does; the answer shows in
  the app a few seconds later.
* Hits also go to the evidence log in flash (`fpv_hits.csv`; RADAR events
  gain UTC time and position columns), with or without a phone.

The protocol, for the iOS app later or other clients:
[docs/ble-gps-protocol.md](docs/ble-gps-protocol.md).
`tools/ble_fake_phone.py` plays the phone from a PC with Bluetooth (`bleak`)
for testing; the Windows Bluetooth stack connects slowly, so it misses some
windows that a phone catches.

## USB: screenshots, files, log, remote taps

The C5 has only the USB serial/JTAG port, so the SD card can't appear as a
drive. Instead, `tools/cyd_usb.py` (pyserial) talks to the running firmware
on the native USB port:

```
python tools/cyd_usb.py COM12 shot [file.png]       screenshot now
python tools/cyd_usb.py COM12 shot l.png ui         with the open LIST / popup / keypad
python tools/cyd_usb.py COM12 log [dir]             copy the evidence log (flash)
python tools/cyd_usb.py COM12 logclear              empty it
python tools/cyd_usb.py COM12 ls [dir]              list the SD card
python tools/cyd_usb.py COM12 getdir screenshots    copy SD files
python tools/cyd_usb.py COM12 tap 160 120           tap the screen
python tools/cyd_usb.py COM12 ident 5745            identify a signal (as FPV VIDEO)
python tools/cyd_usb.py COM12 identcell A7          FPV VIDEO: identify cell A7 now
python tools/cyd_usb.py COM12 iq 5745 20 4 iq       4 raw captures as SigMF (no card)
python tools/cyd_usb.py COM12 wifichan              WI-FI CHAN statistics per channel
python tools/cyd_usb.py COM12 wifiwatch             WI-FI WATCH state and drops with causes
python tools/cyd_usb.py COM12 survey                SURVEY state (counts only)
python tools/cyd_usb.py COM12 monitor --shots shots print the log; save BOOT screenshots
```

`monitor --commands FILE` also sends each line added to FILE as a command:
besides the ones above, `gps` (phone link state and last position), `fixnow`,
`hittest` (queue a test hit for the phone), `linkwin <adv_ms> <max_ms>`
(longer link windows, for slow test clients) and `ident <mhz> [save]` (the
FPV identification of a signal at any frequency, e.g. a known Wi-Fi channel;
`save` writes its snapshots to the SD card).

## Frequency coverage

The radio accepts any 100–6000 MHz, but its PLL only locks in parts of that
range. ESP-SDR's tone tests on a C5 (October 2026) received **2200–2650 MHz**
and **5180–5800 MHz**; 2100 and 2750 MHz did not work. The status bar shows
UNTESTED outside 2200–2700 and 5150–5850 MHz, but nothing stops you tuning
there.

* **Spans:** 80, 40, 20, 10, 8 or 4 MHz (the C5 samples at 80 down to
  4 MS/s). The analog filter is wide open (about 48 MHz) at 80 and 40 MHz, so
  an 80 MHz span rolls off towards its edges. At 20 MHz the filter is about
  20 MHz wide, and narrower spans use the narrowest setting, 11 MHz.
* **SWEEP** steps across a whole band in 40 MHz slices (the flat middle of
  80 MS/s captures) and stitches them into one view: 2200–2720 MHz in 13 steps
  or 5140–5940 MHz in 20. The waterfall gets one row per sweep.
* Each frame is one 16,380-sample snapshot averaged over 15 fixed-point FFTs of
  1024 points. Short bursts that fall between snapshots are missed, so don't use
  it to count packets.
* The DC/LO-leakage spike at the centre is notched out; tune 1 MHz off to see
  a signal sitting exactly there. Levels are uncalibrated dBFS: compare
  signals, don't measure them.
* Gain is fixed at 60 by default. The receiver's AGC is the Wi-Fi packet AGC:
  it re-gains on nearly every snapshot and streaks the waterfall.

### Presets

| Tab | Presets |
| --- | --- |
| 2.4 GHz | ISM band, 2.4 GHz sweep, Wi-Fi channels 1/6/11/13/14, BLE advertising 37/38/39, Zigbee 15/20/25, microwave oven, QO-100 uplink, SiriusXM, Globalstar |
| 5 GHz | 5 GHz sweep, UNII-1, UNII-2A, UNII-2C (three views), UNII-3, UNII-4, TDWR airport weather radar, FPV video R1–R8 (three views), C-V2X |
| Cell + more | LTE B40, WCS B30, 5G n41 (two views), LTE B7 uplink and downlink, S-band space downlink, LTE B1 (untested on the C5) |

To add one, add a line to `presets[]` in `src/main/cyd/cyd_app.c`: frequency,
span index (0 = 80 … 5 = 4 MHz, or `SPAN_SWEEP`), a name of up to 11
characters, a note of up to 16 and the tab.

## Install

Download `esp-sdr-cyd-c5.bin` (and, for the phone link, the companion APK)
from the [latest release](https://github.com/dieron/esp-sdr-cyd-c5/releases/latest),
or build it yourself (below). The board ships with RockBase's ESP-Claw firmware. Back it up first if you
want it back later (16 MB, about 90 s over the native USB port).

With esptool (`pip install esptool`), on the board's native USB port (`COM12`
here; use yours, e.g. `/dev/ttyACM0` on Linux):

```
esptool --chip esp32c5 -p COM12 read-flash 0 0x1000000 nm-cyd-c5-factory.bin
esptool --chip esp32c5 -p COM12 write-flash 0x0 esp-sdr-cyd-c5.bin
```

On Windows with ESP-IDF in `C:\esp\idf`, `.\flash.ps1 COM12` does both (the
backup only once, into `backup\`), and `.\flash.ps1 COM12 -Restore <file>`
puts the factory firmware back. A browser flasher such as
[esptool-js](https://espressif.github.io/esptool-js/) also works: write
`esp-sdr-cyd-c5.bin` at address 0x0.

Either USB-C port can flash. If the native port doesn't answer (some
firmware blocks the automatic reset), hold BOOT, tap RST, release BOOT and try
again.

On first start the app asks you to tap four crosses to calibrate the touch
panel. A fingernail or stylus is more precise than a fingertip on a resistive
panel.

Serial log (optional): native USB port. Every 5 s it logs frequency, span,
gain, fps, capture, DSP and draw times, noise floor and peak.

Screenshots (BOOT held 1 s) go to the SD card as
`/screenshots/esp-sdr_NNN.png` and, with a PC on the native USB port, to
`tools/cyd_usb.py` (see above). The card must be FAT32: ESP-IDF's FAT driver
can't read exFAT, which larger cards come formatted with.

**Updating from 0.3:** writing the app alone at 0x10000 keeps the settings
and touch calibration (the partition table is unchanged).

**Updating from 0.2 or older:** 0.3.0 adds a flash partition for the evidence
log, so flash the complete `esp-sdr-cyd-c5.bin` at 0x0 (this also resets the
settings and touch calibration), or write
`build-cyd/partition_table/partition-table.bin` at 0x8000 together with the
app at 0x10000 to keep them.

## Build

`build.ps1` (Windows, PowerShell) does everything, in `C:\esp` unless you
pass `-Root <short path>` (keep it short and outside synced folders):

1. Checks out ESP-IDF at `25fe69f9` (6.2-dev, the commit esp-sdr pins) into
   `<root>\idf` if it isn't there, and installs the ESP32-C5 tools.
2. Clones esp-sdr at `89193f1` into `<root>\esp-sdr-c5` and applies
   `patches/esp-sdr-cyd-c5.patch`.
3. Builds with `-DESP_SDR_CYD=ON` and writes `firmware/esp-sdr-cyd-c5.bin` (the
   complete image for 0x0) and `firmware/esp-sdr-cyd-c5-app.bin` (the app alone,
   for 0x10000).
4. Copies the new files back into `src/` and regenerates the patch.

`-SpiMHz 80` tries a faster display clock. On other systems the manual
command, after applying the patch, is:

```
idf.py -B build-cyd -DIDF_TARGET=esp32c5 -DSDKCONFIG=build-cyd/sdkconfig \
  "-DSDKCONFIG_DEFAULTS=sdkconfig.defaults.esp32c5;sdkconfig.defaults.cyd" \
  -DESP_SDR_CYD=ON build
```

The video and radar detectors (`fpv_dsp.c`, `rdr_dsp.c`) are plain C with
host tests: `sh lab/run_fpv_tests.sh <path to main/cyd>` and
`sh lab/run_rdr_tests.sh <path to main/cyd>` in WSL or Linux (gcc), and
`sh lab/run_sv_tests.sh` for the survey recorder (`sv_core.c`, read from
`src/main/cyd` unless `SV_SRC` points elsewhere);
`lab/fpv_synth.py` makes independent video test signals (numpy, scipy,
Pillow).

`patches/esp-sdr-cyd-c5.patch` is the source of truth; `src/` is a read-only
copy of the new files for browsing. How the pieces fit together is in
[docs/design.md](docs/design.md), the board details in
[docs/hardware.md](docs/hardware.md), and the history in
[CHANGELOG.md](CHANGELOG.md).

## Status

* **Runs on an NM-CYD-C5** (ESP32-C5HR8 rev 1.0, 8 MB PSRAM), 2026-11-11.
  Display, touch calibration, presets, both bands and the SD/serial paths are
  in place; about 20 fps with no capture errors.
* Measured per frame: capture 3–4 ms, DSP 18.6 ms, drawing 23 ms at 40 MHz SPI.
  Retuning takes 8 ms at 2.4 GHz and 31 ms at 5 GHz.
* **FPV VIDEO** (2026-11-14): with SIM on, R1 locks as PAL on every
  snapshot on the board (about 27 snapshots/s, 300 picture lines/s, the
  transmitter's +25 ppm line clock measured as 64.0015 µs) and the test
  picture builds up; the next channel (E3) and the untested top channels
  are not mislabelled. Detection of a **real** analog transmitter has not
  been tried yet (none was at hand): it is proven only on simulated PAL/NTSC
  video, on the PC and on the board.
* **RADAR** (2026-11-14): with SIM on, both simulated radars are listed
  within about 75 s; DETAIL measures 1.05 µs, PRI 938.0 µs and a 12.0 s
  rotation on the board. One outdoor run found no radar: every candidate was
  Wi-Fi (channels 48 and 156), which tightened the pulse checks. A real radar
  has not been seen yet.
* **Phone link** (2026-11-15): with the Android app on a Galaxy S24+, the
  phone connects 80–470 ms into a link window and writes its position about
  0.7 s later; windows take about 1 s. With SIM on, the FPV R1 hit and the
  5615 MHz test radar (once its pulse interval was measured) reached the
  phone with the board's position, and the FPV test transmitter kept its
  100 % PAL lock between windows. After the internal-heap fix, 22 windows out
  of 22 worked (about a third failed before). Real transmitters and radars
  have not been through this path yet.
* **DIG identification** (0.5.0, 2026-11-15): on the board the Wi-Fi listen
  between SDR captures works (home router found at -38 dBm with its name),
  the OFDM test finds Wi-Fi's 3.2 µs symbol in frames and matches the PC's
  analysis of the same samples, and an FPV scan turned a DIGITAL? cell into
  WIFI. Snapshots save to a FAT32 SD card and the PC report reads them.
  The details panel works (cells identified with USB `identcell`). Not yet
  seen: a real digital FPV transmitter (docs/fpv-video.md).
* **WI-FI CHAN** (0.6.0, 2026-11-16): at home 2.4 GHz channels read 7–19 %
  busy, mostly Wi-Fi, with Bluetooth advertising showing as narrow bursts on
  2402/2426/2480 MHz; on 5 GHz the router's channels 36 and 44 stand out and
  the rest stay under 1 %. A busier day (2026-11-21) read 55–75 % on 2.4 GHz,
  which raw captures confirmed (strong Wi-Fi filling whole snapshots), and
  found a weak 40 MHz network on 165+169 that the chip itself can't decode.
  Not yet seen: a microwave oven (MAINS) or a STEADY signal
  (docs/wifi-channels.md).
* **WI-FI WATCH** (0.7.0, 2026-11-21): listen-only watch of the home router
  works (about 10 beacons/s, router load, airtime) and a simulated 4–5 s
  beacon loss came out as ROUTER WENT SILENT with its evidence. JOIN (pings,
  internet check) still needs a test with the password (docs/wifi-watch.md).
* **SURVEY and WI-FI SETUP** (0.8.0): recording, lists, FIND, joining and the
  clock work on the board (2026-11-28); a recorded session loads in the survey
  service's ingest code. A 15 minute recording lost nothing and was
  uploaded from the board to the service (docs/survey.md).
* An exFAT card doesn't mount; the evidence log in flash and USB screenshots
  work without a card.
* The band sweep and the 80 MHz display clock still need a check on
  hardware.
* This build only receives. Transmitting in most of these bands needs a
  licence.

## License

GPL-3.0, like ESP-SDR. See [LICENSE](LICENSE).
