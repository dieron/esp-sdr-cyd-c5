# Changelog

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
