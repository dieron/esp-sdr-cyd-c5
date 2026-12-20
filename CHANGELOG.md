# Changelog

## 0.9.0 (2026-12-19)

* SURVEY uploads the phone's positions too (`NNNN_gps.csv`), so the server can
  put what was heard on a map. Sessions sent before this show GPS TO SEND, and
  UPLOAD ALL sends them again; the server already has the rest and only adds
  the positions. A server that doesn't take positions gets the session as
  before.
* A full card is noticed when a session is marked as sent.

## 0.8.1 (2026-12-19)

* SURVEY: UPLOAD ALL goes on past a session the service refuses (a damaged
  file, or one missing on the card) instead of stopping there; one bad session
  used to hold up every newer one. The result names it (`SENT 5, REFUSED
  0004`) and the CARD list shows it as REFUSED until the next UPLOAD ALL.
  A lost connection, a wrong token or a wrong address still stops the upload.

## 0.8.0 (2026-11-28)

* **SURVEY**, a new tool (LIST → TOOLS, docs/survey.md): the Lilka's Wi-Fi /
  BLE survey app on this board, with 5 GHz added. Passive scans of every
  channel and of Bluetooth LE, recorded to the SD card in the Lilka's file
  format; live lists, access points per channel, FIND (hotter / colder with
  clicks), upload of the sessions to the survey service. Positions from the
  companion app go to `_gps.csv`.
* **MENU → WI-FI SETUP**: the system's Wi-Fi network (saved only once it
  worked), clock and time zone, setting the clock at power-on, and the upload
  server. WI-FI WATCH uses the same time zone and clock and knows the password.
* Bluetooth: passive scanning (NimBLE observer), the Lilka sync page's
  set-time service, a lasting connection while SURVEY is open.
* `ui_click()`: the speaker, for plugins. USB `survey`.
* Time servers are asked at once, not after a random 0–5 s.
* `tools/cyd_token.py`: puts the upload token on the board over USB without
  showing or storing it on the PC.
* `cyd_usb.py get`: survives log lines inside a transfer and an interrupted one
  before it.
* More DMA-capable RAM free: Wi-Fi and the IP stack use PSRAM where they can, 6
  instead of 10 Wi-Fi receive buffers, no access point support, and a permanent
  sector buffer for the card.

## 0.7.0 (2026-11-21)

* **WI-FI WATCH**, a new tool (LIST → TOOLS, docs/wifi-watch.md): pick a
  network, watch it for hours, and get the cause of every drop: router
  changed channel (CSA, DFS), went silent, forged or real disconnect frames,
  interference (SDR: not-Wi-Fi share, noise rise), overload, weak signal,
  router not answering, internet down while the Wi-Fi works. Listen only, or
  JOIN with the password (pings to the router and the internet, SNTP time).
  The password is stored only once the join worked. Timeline (10 min / 2 h),
  event details, `wifi_watch.csv` in the evidence log, notes when the router
  kicks other devices.
* USB `wifiwatch` (state, pings, events) and `wifiwatch mute <s>` (test).
* The font has lower case and more symbols: network names show as they are.
* Plugins can turn off phone link windows (`plugin_t.no_link`).
* Three static buffers moved to PSRAM to make room for the IP stack.

## 0.6.0 (2026-11-16)

* **WI-FI CHAN**, a new tool (LIST → TOOLS, docs/wifi-channels.md): the
  airtime of every 2.4 GHz (1–13) and 5 GHz (36–177) channel from 80 MS/s
  snapshots cut into 12.8 µs segments, sorted into Wi-Fi, narrow (Bluetooth,
  Zigbee), other and steady signals; a MAINS flag for channels busy in step
  with the 50/60 Hz cycle (microwave ovens); the best channel (1/6/11, and
  20 and 80 MHz on 5 GHz); an activity strip; a Wi-Fi listen per channel
  (networks and frames heard); details per channel; the busy share of each
  channel every minute in the evidence log (`wifi_channels.csv`).
* USB `wifichan` (`cyd_usb.py COM12 wifichan`): the statistics per channel
  and the last narrow bursts.
* Weak Wi-Fi (5–10 dB) counts as one wide burst when a channel's median group
  is 5 dB up; before, its fragments read as narrow bursts.
* `cyd_segment_groups()` for plugins: short-time spectra of a snapshot.
  `ui_gain_fixed()`: a plugin can hold a fixed gain while AGC is selected.
* The Wi-Fi listen of FPV VIDEO also counts distinct networks.

## 0.5.0 (2026-11-15)

* **FPV VIDEO identifies DIGITAL? cells** (`fpv_ident.c`, docs/fpv-video.md):
  an OFDM cyclic-prefix test on three 20 MS/s snapshots (symbol length: 3.2 µs
  Wi-Fi, others), the occupied bandwidth from an 80 MS/s snapshot, and a
  300 ms listen per Wi-Fi channel with the chip's own Wi-Fi receiver (beacons
  and network name, other frames, OpenIPC/wfb-ng frames). Wi-Fi traffic
  becomes a WIFI cell without a hit; OpenIPC shows as IPC. Tap a DIG/WIFI cell
  for the details.
* Hits of class 4 carry the result in detail 1 (bandwidth, Wi-Fi verdict) and
  detail 2 (OFDM symbol); the Android app shows it. `fpv_ident.csv` in the
  evidence log.
* **SD snapshots:** each identification saves its four snapshots as SigMF
  (`iq/`, ci16_le, with time, position and verdict) when a FAT32 card is in;
  `tools/fpv_iq_report.py` turns a folder of them into an HTML report and
  self-tests the checks on synthetic signals. Works the same without a card.
* USB commands `ident <mhz> [save]` and `iq <mhz> [20|80]` (raw captures to
  the PC; `cyd_usb.py COM12 iq` saves them as SigMF, no card needed).
* Tested on the board (docs/fpv-video.md): the Wi-Fi listen works between SDR
  captures. Fixed after the first run: the OFDM test's integer DC removal
  left a correlation floor of 0.1-0.25 on quiet channels; short Wi-Fi frames
  were rejected as periodic (their preamble correlates at half the lag); the
  network name was taken from a louder hidden mesh network; identified cells
  lost their label on the next quiet pass; the SigMF meta wasn't valid JSON
  when the verdict quoted a network name. Saving to a FAT32 card tested.
* USB `identcell <cell>` (`cyd_usb.py COM12 identcell A7`): FPV VIDEO
  identifies that cell now, busy or not, so its details panel can be tested
  without a transmitter. Tested: WIFI and DIG panels, CLOSE, WATCH.
* **Check a channel from the phone:** BLE characteristic REQ (`c5d70006`,
  phone → board) with op IDENT_CELL, CMD op 3 REQ_REPLY, and HIT source bit 6
  for the answer (docs/ble-gps-protocol.md; still protocol 1). The Android
  app's Status tab has a **Check a channel** card; `ble_fake_phone.py
  --identcell A7` does the same from a PC. Tested from the PC and from the
  app on a phone (result in about 20 s; refused while the board was in watch).
* **The screen survives a power cycle:** the open tool (FPV VIDEO scan or
  watch with its channel, fine tune and SIM; RADAR's SIM) and the spectrum
  marker are saved in NVS ("screen", apart from the settings) 3 s after a
  change and restored at start. A restore that does not last 10 s is skipped
  at the next start. Tested with resets.
* **More channel labels:** a second row over the spectrum marks Bluetooth LE
  advertising channels (B37-B39), Zigbee/Thread 15/20/25 and FPV Raceband
  R1-R8, each set in its own colour.
* Fixed: 5 GHz channel lines and numbers above 5.72 GHz were 5 MHz off
  (148, 152, ... instead of 149, 153, ...; 149 and 165 never labelled), and
  RADAR named channels there the same wrong way.
* **LIST opens as it was left:** the same tab, each tab's scroll position and
  the last preset or tool chosen (marked); kept over a power cycle too (the
  screen record is now "SCR2", so the first start after updating does not
  restore). Tested on the board, with a reset. USB `shot ui` keeps the open
  LIST, popup or keypad in the screenshot.
* The OFDM refine step uses the whole snapshot (was the first half), and the
  reported prefix correlation is the one the test passed; identified cells
  keep their label in the sweep too while the result is fresh.

## 0.4.0 (2026-11-15)

* **Phone link:** the ESP-SDR Companion Android app (`android/`) gives the
  board position and time over Bluetooth LE and receives its hits (FPV VIDEO
  channel cells with video, FM or digital-looking signals; radars once their
  pulse interval is measured),
  keeping them in its own log and on a map, with CSV, GPX and KML export.
  Protocol: `docs/ble-gps-protocol.md` (version 1, for the iOS app later).
* The receiver and Bluetooth share the radio, so the board talks to the phone
  in short link windows (about 1 s, every 15 s while a tool runs and 2 s
  after a hit) with the SDR stopped (`sdr_release()` in the receiver).
* The tool status bar shows the link: NO PHONE, PHONE NO FIX, GPS accuracy
  and age.
* Evidence log: `fpv_hits.csv`; RADAR events gain UTC time and position.
* USB commands `gps`, `fixnow`, `hittest`, `linkwin`;
  `tools/ble_fake_phone.py` plays the phone from a PC.
* Library allocations over 512 bytes go to PSRAM (`SPIRAM_MALLOC_ALWAYSINTERNAL`
  512, was 16384): internal heap free went from about 8 KB to 25 KB, which the
  Bluetooth controller needs.
* NimBLE peripheral, host memory in PSRAM, controller code in flash: internal
  RAM still ends below the RF dump bank (0x4081fe90).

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
