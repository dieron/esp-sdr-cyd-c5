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
| LIST | Presets in three tabs: 2.4 GHz, 5 GHz, cellular and more |
| MENU | Pause, screenshot, marker to peak, display range 40/65/90 dB, waterfall speed, backlight, flip screen, touch calibration, help |

The **BOOT** key: tap to pause, hold 1 s for a screenshot, hold 4 s for touch
calibration.

Settings and the touch calibration survive power cycles (NVS).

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

The board ships with RockBase's ESP-Claw firmware. Back it up first if you
want it back later (16 MB, about 90 s over the native USB port).

With esptool (`pip install esptool`), on the board's native USB port:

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

Screenshots go to the SD card as `/screenshots/esp-sdr_NNN.png`. With a PC on
the native USB port, `python tools/cyd_screenshot.py COM12` saves them as PNG
files too.

## Build

`build.ps1` (Windows, PowerShell) does everything:

1. Checks out ESP-IDF at `25fe69f9` (6.2-dev, the commit esp-sdr pins) into
   `C:\esp\idf` if it isn't there, and installs the ESP32-C5 tools.
2. Clones esp-sdr at `89193f1` into `C:\esp\esp-sdr-c5` and applies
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
* The band sweep, screenshots and the 80 MHz display clock still need a
  check on hardware.
* This build only receives. Transmitting in most of these bands needs a
  licence.

## License

GPL-3.0, like ESP-SDR. See [LICENSE](LICENSE).
