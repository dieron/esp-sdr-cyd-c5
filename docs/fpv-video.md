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
