# Changelog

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
