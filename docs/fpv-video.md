# FPV VIDEO: how it works

Code: `src/main/cyd/fpv_dsp.c` (detector, picture, simulator: portable C, no
ESP-IDF) and `src/main/cyd/plug_fpv.c` (the plugin: scan plan, table, screens).

## The signal

An analog FPV transmitter frequency-modulates composite video onto its
carrier. Every line begins with a 4.7 µs sync pulse at the frequency extreme
(sync tip), followed by the blanking level and the picture (black to white).
Lines repeat every 64 µs (PAL, 625 lines, 50 fields/s) or 63.556 µs (NTSC,
525 lines, 59.94 fields/s). Each field starts with a train of broad pulses,
half a line apart.

## Scan

1. **Survey:** 16 snapshots of 4096 samples at 80 MS/s, centred every 40 MHz
   from 5360 to 5960 MHz (only the flat middle 40 MHz of each is used). A
   channel's level is the mean FFT power within ±3 MHz of it. The noise floor
   is the lower third of the 48 channel levels. Retuning at 5 GHz takes about
   31 ms, so a sweep takes about a second.
2. **Verify:** after each sweep, up to three channels at least 6 dB above the
   floor (video ones every 1.5 s, others every 4 s) get one 16,380-sample
   snapshot at 20 MS/s with the analog filter at 24 MHz, on their own
   frequency.

## Detector (`fpv_demod`, `fpv_sync`)

* **Envelope:** the ratio E|z|⁴ / (E|z|²)² is 1.0 for a constant envelope
  (FM), 2.0 for Gaussian-like signals (OFDM, noise) and higher for bursts.
  Duty is the share of 1 µs blocks within 12 dB of the strongest.
* **FM demodulation:** the angle of z[n]·conj(z[n−1]), from an integer atan2
  (octant reduction, 257-entry table with interpolation, one hardware
  division per sample). π rad/sample = 32768, so 1 MHz at 20 MS/s is 3277
  units.
* **Line sync:** a 0.8 µs boxcar, a 512-bin histogram, and a slicer halfway
  into the sync pulse: between the 3rd percentile (sync tip) and the larger
  of the 12th percentile (blanking) and 15 % of the whole swing. Runs below
  the slicer 3.6–5.8 µs long are line syncs; 15–30 µs are broad pulses. Both
  polarities are tried, because transmitters differ.
* **Lock:** intervals between line syncs that are 1–3 times 63.78 µs (±1.25 %)
  count as matched lines. Lock needs at least half the lines that fit (5 of
  about 11), or two matched lines plus a broad-pulse train (a snapshot that
  catches the field sync). The mean matched interval gives the line period;
  PAL or NTSC is the nearer of the two. When both polarities lock, the one
  whose pulses are closest to 4.7 µs wins (vertical white objects repeat
  every line too, but are not 4.7 µs wide).
* **Field sync:** the first broad pulse that has none half a line before it.

## Picture (`fpv_pic_feed`)

Each locked snapshot gives about 12 lines. For each line:

* **Where in the picture:** the sync edge's capture time, modulo the field
  period (312.5 or 262.5 measured line periods), counted from the last field
  sync seen, gives the line number in the field. Until a field sync is seen
  the picture is complete but rolled. The capture time comes from esp_timer
  after `sdr_capture()` returns; a quarter-line tolerance (16 µs) absorbs its
  jitter. The line period is the smoothed measured one, so the transmitter's
  clock error doesn't make the picture roll.
* **Levels:** sync tip and blanking are measured on each line (0.8–3.9 µs
  and the back porch), white is blanking + 7/3 × sync amplitude (0.7 V over
  0.3 V).
* **Pixels:** the 52 µs active line is averaged into 224 columns; field lines
  map onto 168 rows.

On the board (with SIM) a snapshot takes about 11 ms to demodulate, 4 ms to
find sync and 1 ms to place, plus 3 ms to capture, so the watch screen
handles about 40 snapshots/s from a real transmitter (27 with SIM, whose
transmitter costs another 10 ms) and redraws about 7 times a second.

The demodulated samples (32 KB) live in the lower half of the RF dump bank
(`sdr_scratch()`): reserved, fast internal SRAM that the dump itself never
writes. It is only valid between captures, which is all this needs.

## Simulator (`fpv_sim_capture`)

A PAL or NTSC composite generator (broad and equalising pulses, line sync,
active lines from a procedural test card), FM-modulated with 8 MHz per volt,
with carrier offset, transmitter clock error, polarity and optional noise.
On the board SIM adds it to the real capture (R1, +300 kHz, +25 ppm) with
±8 µs of random timing error; on the PC it drives the host tests.

## Tests

`lab/run_fpv_tests.sh` (gcc, WSL or Linux) runs the C simulator against the
detector with captures at random times 4–40 ms apart:

| Case | Lock | Picture correlation |
| --- | --- | --- |
| PAL, no noise | 100 % | 0.94 |
| NTSC, no noise | 100 % | 0.94 |
| PAL, 15 dB SNR, +40 ppm, ±8 µs timing error | 100 % | 0.95 |
| NTSC, 15 dB, inverted polarity, −40 ppm, ±8 µs | 100 % | 0.93 |
| PAL, 8 dB, +30 ppm, ±20 µs | 100 % | 0.92 |
| PAL, 3 dB (below the FM threshold) | 97 % | 0.06 (noise) |
| noise only | 0 % | — |

`lab/fpv_synth.py` builds signals independently with numpy (ITU-R BT.470
PAL timing from a rendered picture, 5 MHz video filter, 20 MHz receive
filter, 10-bit quantisation): PAL locks on all 200 snapshots and rebuilds the
picture; continuous OFDM (envelope 200, duty 100 %), bursty Wi-Fi-like OFDM
(envelope ~500, duty ~37 %) and a plain carrier (envelope 105) never lock.

Not yet tested: a real transmitter. The open questions are the real
transmitters' deviation and pre-emphasis, and how much the capture time
really wobbles on the board (more than about 16 µs would misplace lines).

## Hits for the phone and the log

Each verified channel can make a **hit** (see the README's phone link
section): a band-table cell classed video (PAL or NTSC line sync), FM or
digital for the first time since FPV VIDEO started, a class change, back after
60 s, or 6 dB stronger than when last sent (at most every 10 s). FM and
digital-looking cells need 12 dB over the floor; near the floor they are
mostly noise. Hits go to the phone (`docs/ble-gps-protocol.md`) and to
`fpv_hits.csv` in the evidence log: uptime s, UTC, latitude, longitude,
accuracy m, cell, MHz, class, dB over the floor, sync lock %, and `sim` when
SIM was on.

## Identifying DIGITAL? channels

"DIGITAL?" only means continuous (duty 80 % and more), noise-like envelope and
no line sync. A busy Wi-Fi router, a wireless bridge or a digital FPV link
all look like that, and band A channels 2-7 (5845 down to 5745 MHz) sit
exactly on Wi-Fi channels 169 down to 149. So a DIGITAL? cell at least 12 dB
over the floor is identified before its hit is sent (`fpv_ident.c`):

1. **OFDM test** on the verify snapshot and two more at 20 MS/s. OFDM symbols
   start with a copy of their own end (the cyclic prefix), so the signal
   correlates with itself one useful-symbol length later. The board sums
   4 samples (5 MS/s; sums, not averages, and the DC offset taken off
   rounded: on a quiet channel the samples are a few counts and an integer
   average left enough DC to correlate at every lag), computes |Σ x[n]·x*[n+L]| / energy for lags of 1.2 to
   205 µs, takes the strongest local peak and refines it at the full rate.
   It counts as OFDM when the peak is at least 0.03, four times the median and
   0.02 above it, and nothing correlates as strongly at half, a third or twice
   the lag (a periodic signal does, OFDM does not). That last check is skipped
   at the known symbol lengths: a short Wi-Fi frame is mostly preamble, whose
   0.8 µs training repeats make 1.6 µs correlate half as much as 3.2 µs. A
   refined lag at the edge of its ±6-sample window counts as noise. 3.2 µs is Wi-Fi
   802.11a/n/ac (and OpenIPC), 12.8 µs Wi-Fi 6 data, 66.7 µs LTE-like
   numerology. About 0.15 s per snapshot. The best of the three is kept.
2. **Bandwidth** from one 80 MS/s snapshot with the widest filter: 625 kHz
   groups of the Welch spectrum, floor = 20th percentile within ±36 MHz, peak
   within ±6 MHz of the cell; the width is where the level stays within
   10 dB of the peak (and 3 dB over the floor), one low group allowed (the DC
   notch). "Wide" when it reaches the edge of the view.
3. **Wi-Fi listen:** the SDR hands the radio back (`sdr_release()`), and the
   chip's own Wi-Fi receiver listens in promiscuous mode for 300 ms on each
   20 MHz Wi-Fi channel within 10 MHz of the cell (one or two). Beacons give
   the network name (the strongest named one: mesh routers also beacon a
   hidden backhaul network, often louder); wfb-ng (OpenIPC) frames are data frames sent from the
   fixed address 57:42:… ("WB"). Verdicts: OpenIPC video (3+ wfb-ng frames),
   Wi-Fi network (a beacon at -80 dBm or stronger), Wi-Fi frames without
   beacons (5+ strong frames), only weak Wi-Fi, nothing heard, no Wi-Fi
   channel here.

A Wi-Fi network or strong Wi-Fi frames turn the cell into **WIFI** (blue, no
hit). Other cells stay DIG (or **IPC** for OpenIPC) and their hit carries the
result (`docs/ble-gps-protocol.md`, class 4). Cells within 8 MHz share one
result; a cell is identified again after 60 s, and keeps its DIG/WIFI label
through quiet passes until then (Wi-Fi is bursty, and the label is what opens
the details). The whole identification takes
about a second (four snapshots, the OFDM tests, 0.3-0.6 s of listening).
Entering WATCH or CLEAR stops one in progress.

**Tap a DIG or WIFI cell** for its details: Wi-Fi verdict and frame counts,
OFDM symbol length, width and centre, a likely class and how many snapshots
were saved; WATCH still opens the analog watch screen.

Every identification is a line in `fpv_ident.csv` (evidence log): uptime s,
UTC, latitude, longitude, accuracy m, cell, MHz, dB over the floor, Wi-Fi
verdict (1-6 as in the protocol), SSID (commas replaced), best RSSI dBm,
frames, beacons, wfb-ng frames, bandwidth kHz, 1 = at least, centre kHz, OFDM
symbol ns, prefix correlation ×1000, median ×1000, files saved, `sim`.

USB `ident <mhz> [save]` runs the same identification at any frequency (and
saves the snapshots with `save`), for tests on a known Wi-Fi channel.
`cyd_usb.py COM12 iq <mhz> [20|80] [count] [dir]` sends raw captures to the PC
as SigMF instead (no card needed, under a second each) and prints the board's
own OFDM verdict on the same samples.
`cyd_usb.py COM12 identcell A7` (FPV VIDEO open on its scan screen)
identifies one cell now, busy or not, as if the scan had found it: the cell
becomes WIFI or DIG, so a tap opens the details panel. No hit is sent, and
the SigMF meta says `USB IDENTCELL` instead of `DIGITAL?`.

### Snapshots on the SD card

With a FAT32 card in the slot, the identification's four snapshots go to
`iq/` as SigMF: `bBBBBB_SSSS_CELL_MHZ_RATEM_N.sigmf-data` (ci16_le: the
receiver's 10-bit I and Q in int16, 64 KB each) and a `.sigmf-meta` written
once the verdict is known (sample rate, frequency, UTC time, the board's
position as `core:geolocation` when the phone gave one, cell, level and the
whole identification under `espsdr:ident`). Without a card everything else
works the same; the board tries to mount it again at most every 30 s. The
card must be FAT32 (ESP-IDF's FAT driver has no exFAT): Windows only formats
cards up to 32 GB as FAT32, larger ones need a tool such as Rufus.

A snapshot is 0.8 ms (20 MS/s) or 0.2 ms (80 MS/s): enough to measure a
signal, far too short for a video frame (17-33 ms), and the digital FPV
systems are proprietary and mostly encrypted anyway, so these files tell
what a signal is, not what it shows.

`tools/fpv_iq_report.py <folder>` makes an HTML page from a folder of them:
spectrum, spectrogram, power over time, the board's OFDM test redone in numpy
with the lag curve, the occupied bandwidth and a count of 802.11 short
preambles (0.8 µs repeated) in the 20 MS/s snapshots, next to the board's
verdict. `--selftest` runs the checks on synthetic signals: Wi-Fi OFDM at 3
and 12 dB SNR (3.2 µs found), LTE-like OFDM at 12 dB (66.65 µs found; at 3 dB
its 7 % prefix is too weak for one snapshot, a known limit), noise and an FM
carrier with line-rate modulation (no OFDM), and the 16.6 MHz width of Wi-Fi.

### On the board (2026-11-15)

* `ident` on the home router's channel (5220 MHz, 80 MHz wide): Wi-Fi network
  at -38 dBm, 17-23 beacons and 30-90 frames in 300 ms, about 1.05 s per
  identification. The Wi-Fi listen works between SDR captures. A quiet
  channel (5300) gives "not Wi-Fi" with no frames; 5917 "no Wi-Fi channel".
* Wi-Fi traffic (60 KB pings to the router): 3.2 µs found in 4 of 6 runs of
  three snapshots, and in 4 of 8 single snapshots; snapshots with no frame in
  their 0.8 ms find nothing, as they should. Strong frames clip (|I/Q| up to
  712 of 512) without hiding the prefix correlation.
* The board's OFDM result matches `fpv_iq_report.py` on the same samples
  (USB `iq`): medians 0.016-0.040. The first version had median 0.1-0.25 on
  quiet channels (integer DC, fixed) and threw short Wi-Fi frames away as
  periodic (fixed); the board was flashed and retested after each fix.
* Width: 51-53 MHz for the 80 MHz router (its frames are often 20 or 40 MHz
  wide); 0 when the single 0.2 ms wide snapshot holds no frame.
* FPV VIDEO scan: a DIGITAL? cell (B2, 5752 MHz) was identified as WIFI from a
  neighbour's guest network at -78 dBm. The Wi-Fi in band A here is too weak
  to reach 12 dB over the floor often, so the details panel has not been seen
  with a real cell yet. Everything ran without an SD card (0 files).
* An access point that only sends beacons (about 0.3 ms every 100 ms) almost
  never lands in a cell's 0.8 ms snapshot, so it stays below the candidate
  threshold even at -47 dBm; the scan needs traffic. A 12-minute watch with
  phone speed tests found nothing because the home router had moved itself
  to channel 36, outside the table.
* SD card (2026-11-16, FAT32): `ident <mhz> save` wrote its four snapshots to
  `iq/` and `fpv_iq_report.py` read them back. The first meta files were not
  valid JSON: the verdict quotes the network name without escaping (fixed;
  the board was flashed and the files checked again). Without a time source
  the meta has no `core:datetime`.
* Details panel (2026-11-16, cells identified with `identcell`): A7 became
  WIFI from a neighbour's network at -76 dBm (network name, frame counts,
  "Wi-Fi traffic, not FPV video"); B1 (5733 MHz) stayed DIG with "no Wi-Fi
  channel here, no OFDM". CLOSE, WATCH and back to SCAN work, and the labels
  last the 60 s of a fresh result. Fixed: the sweep's "back in the noise"
  rule removed fresh labels too, the refined OFDM lag used only the first
  half of the snapshot, and the panel showed the refined correlation (0.03)
  instead of the one the test passed (0.11). Quiet cells have medians of
  0.02-0.08, raised by the receiver's own narrow tone a few hundred kHz off
  centre; the thresholds are relative to the median, so this costs
  sensitivity, not false results.
