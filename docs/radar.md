# RADAR: how it works

Code: `src/main/cyd/rdr_dsp.c` (pulse finder, tracker, estimators, simulator:
portable C) and `src/main/cyd/plug_radar.c` (the plugin: scan plan, screens,
evidence log).

## What a radar sends

Nothing to decode: short pulses of one carrier, sometimes swept in frequency
(a chirp), a few hundred to a few thousand times a second, from an antenna
that turns. In 5250–5725 MHz they share the band with Wi-Fi, which must leave
a channel when it hears one (DFS). What the pulses do show:

| Measured | From |
| --- | --- |
| frequency, Wi-Fi channel hit | mean instantaneous frequency of the pulse |
| pulse width | half-power width of the smoothed power |
| chirp | slope of a straight-line fit to the instantaneous frequency |
| pulse repetition interval (PRI) | arrival times across snapshots |
| antenna rotation | regular level peaks when the main beam passes |
| level | peak power over the noise (uncalibrated) |

No weather picture or target (those are in the echoes, at the radar), and no
range (nothing is transmitted).

## Scan and detail

* **SCAN:** 19 steps of 30 MHz across 5240–5810 MHz, six 16,380-sample
  snapshots at 80 MS/s each (205 µs); only the middle ±15 MHz of each is used,
  away from the analog filter's edges. About 2 s per sweep (retuning at 5 GHz
  costs 31 ms).
* **DETAIL:** stays on one radar at 20 MS/s (819 µs snapshots), about 40 a
  second, and estimates the PRI and rotation once a second.

The board hears a few percent of the air time. A nearby radar comes through its
sidelobes all the time; a distant one only while its main beam sweeps past
(tens of ms per turn).

## Pulse finder (`rdr_find_pulses`)

1. Noise: the 30th percentile of 64-sample block powers.
2. Bursts: power averaged over about 0.2 µs, starting 9 dB (6–7 dB for the
   longer averages at 40/80 MS/s) over the noise, ending under 5 dB.
3. A burst is a radar pulse when:
   * it lies wholly inside the snapshot and is shorter than 150 µs;
   * its half-power width is at least 0.75 µs (DFS test radars start at
     0.8 µs (ETSI) or 1 µs (FCC); every Wi-Fi fragment seen outdoors was
     0.45–0.7 µs);
   * its half-power samples form one block (70 %): OFDM peaks are scattered;
   * over the half-power core, the envelope ratio E p² / (E p)² is within 0.12
     of what a constant carrier gives at that signal-to-noise ratio r,
     (r² + 4r + 2) / (r + 1)²;
   * the rms deviation of the instantaneous frequency from a straight line is
     under 1.5 × the noise-only value (1.4 fs / (2π √r)) + 300 kHz.

## Tracker and estimates (`rdr_track_feed`, `rdr_track_estimate`)

* Pulses within 3 MHz of a known radar join it; width, chirp and frequency are
  smoothed over the pulses within 6 dB of its strongest (weaker ones break up).
* A radar is **listed** once it has 3 pulses, one of them 12 dB over the noise,
  and at least half of its strong pulses have the same width (±25–33 %).
  Listed radars show grey with "?" until a PRI is measured.
* **PRI:** arrival times (capture time + position; the capture time is known
  to some µs) form a histogram of pair differences up to 40 ms, 4 µs bins. It
  is divided by how often each lag *could* have been seen, from the snapshots
  around the pulses: a snapshot is a window, and two windows cover a range of
  lags. Every candidate from 150 µs to 5 ms (1 µs steps) scores its multiples
  (±24 µs); the shortest candidate scoring at least 65 % of the best wins (all
  multiples of the PRI score as well, divisors don't), then the mean of d/k
  over the agreeing pairs refines it. Prefix sums and 32-bit sorted times keep
  this to a few ms on the C5.
* **Rotation:** a 64 s level history in 200 ms bins; bins within 6 dB of the
  maximum form beam passes; the median interval between passes, when most
  agree within 20 %.

## Evidence log

For deciding afterwards what was heard, RADAR writes to the flash log (and the
SD card when it mounts): `radar_events.csv` (new radar, or back after a
minute; the last columns are UTC, latitude, longitude and accuracy from the
phone link, empty without a recent position), `radar_summary.csv` (every 10 s, each candidate with 3+ pulses,
listed or not) and `radar_pulses.csv` (the raw samples around a strong pulse,
at most one every 3 s: 384 words of hex). `tools/cyd_usb.py COM12 log` copies
them to the PC. A radar becomes a hit for the phone app once its pulse
interval is measured (entries still marked "?" don't), and again when it is
back after a minute.

## Tests

`lab/run_rdr_tests.sh` (gcc, WSL or Linux) simulates two radars, a TDWR-like
1.1 µs pulse at 5615.3 MHz (PRI 938 µs, 12 s rotation, 60 ms beam) and a 30 µs
2 MHz chirp at 5530.6 MHz (PRI 3300 µs, 7 s rotation), plus noise and
Wi-Fi-like bursts, with the board's snapshot timing (DETAIL about every
10 ms) and random capture-time errors:

| Capture-time error | Noise | Result |
| --- | --- | --- |
| 0–20 µs | sd 6 | both found; width 1.04 / 29.9 µs, chirp 2.0 MHz, PRI 937.9–938.0 / 3298–3302 µs, rotation 12.0 / 7.0 s |
| 8 µs | sd 2.3 (as on the board) | the same, peaks 34–39 dB |
| 50 µs | sd 6 | the 938 µs PRI fails; shape and rotation still right |

Wi-Fi-like OFDM bursts are rejected. A few subcarriers of a strong Wi-Fi
channel aliased into the band can still pass as 0.86–0.91 µs pulses; they get
no PRI and stay marked "?".

On the board, with SIM (the same two radars added to real captures): both are
listed within about 75 s of scanning; DETAIL on 5615 shows 1.05 µs, PRI
938.0 µs (PRF 1066 Hz), rotation 12.0 s from 5 beam passes, peak 39 dB, at
40 snapshots/s.

**Outdoors (2026-11-14):** no radar. The candidates were all Wi-Fi: channel 48
(5240 MHz) at the filter's edge and channel 156 (5780 MHz), whose raw samples
showed 0.45–0.7 µs spiky bursts about 7.8 MHz either side of the channel
centre. That run set the 0.75 µs minimum and the 30 MHz steps. Detection of a
real radar is still untested.
