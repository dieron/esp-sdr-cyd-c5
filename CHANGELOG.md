# Changelog

## 0.3.0 (2026-11-14)

* **RADAR plugin:** finds pulsed radars in 5240–5810 MHz (weather radars, the
  radars Wi-Fi DFS channels give way to). SCAN lists each one with frequency,
  pulse width, chirp, Wi-Fi channel and level. DETAIL adds the pulse
  repetition interval, the antenna rotation period, the pulse shape and a
  64 s level history. LOG keeps the events, and SIM adds two simulated
  radars. Wi-Fi is told apart by envelope and frequency steadiness (judged
  against the signal-to-noise ratio), by pulse width (0.75 µs and more) and
  by repeated pulse shape.
* **USB commands** (`tools/cyd_usb.py`): screenshot, list and copy SD files,
  tap the screen, read the evidence log, firmware info. `cyd_usb.py` replaces
  `cyd_screenshot.py` (its `monitor` mode saves BOOT screenshots too).
* **Evidence log:** a 2 MB flash partition that plugins append to and that
  survives power loss; read over USB. **Flash the complete image** (new
  partition table).
* SD card: append lines to files (`sd_append_line`). The card must be FAT32.
* FPV VIDEO: the watch screen's demodulated samples moved to the RF dump
  bank's free half (faster). Its simulator now adds to the real capture in
  place.
* More internal RAM free (large DSP tables and buffers moved to PSRAM).
* README screenshots of FPV VIDEO and RADAR (taken over USB, SIM on).

## 0.2.0 (2026-11-14)

* **Plugins:** LIST has a TOOLS tab of specialised screens that take over
  the radio and the screen (`cyd_plugin.h`).
* **FPV VIDEO**, the first plugin: finds analog 5.8 GHz video transmitters.
  It sweeps 5340–5960 MHz and fills the table of bands A, B, E, F, R and L,
  then checks strong channels for PAL or NTSC line sync. Other signals get
  labelled FM carrier, digital-looking or bursty. WATCH rebuilds the picture
  line by line, and SCOPE shows the demodulated lines. SIM adds a simulated
  PAL transmitter on R1 for testing without one.
* Detector host tests (`lab/`): a C simulator and an independent numpy signal
  generator.
* `sdr_scratch()`: 64 KB of fast scratch RAM in the RF dump bank between
  captures.

## 0.1.0 (2026-11-11)

First version, running on an NM-CYD-C5 (ESP32-C5HR8 rev 1.0).

* Spectrum and waterfall on the 2.8" screen from ESP-SDR snapshots of the
  ESP32-C5's Wi-Fi receiver: 2.4 GHz and 5 GHz, spans of 80, 40, 20, 10, 8 and
  4 MHz.
* Band SWEEP: 2200–2720 MHz or 5140–5940 MHz stitched from 40 MHz slices.
* Touch controls: drag to tune, drag the spectrum for the reference level, drag
  the waterfall to zoom, tap for a marker, hold to centre, tap the frequency
  for a keypad. Toolbar for span, gain, peak hold, band, presets and menu.
* 38 presets in three tabs: 2.4 GHz (Wi-Fi, BLE, Zigbee, satellites),
  5 GHz (UNII bands, TDWR radar, FPV video, C-V2X), cellular and more.
* Wi-Fi channel markers for both bands; UNTESTED warning outside the ranges
  ESP-SDR confirmed with a test tone.
* Touch calibration (three points plus a check point), stored in NVS with the
  other settings.
* Screenshots to the SD card as PNG, and over USB to `tools/cyd_screenshot.py`.
* BOOT key: pause, screenshot, recalibrate.
* Fixed-point DSP (the C5 has no FPU) and queued-DMA display updates (it has a
  single core).
