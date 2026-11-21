# WI-FI CHAN: how it works

Code: `src/main/cyd/plug_wifi.c` (the plugin), `cyd_segment_groups()` in
`src/main/cyd/cyd_app.c` (short-time spectra) and `wifi_listen_one()` in
`src/main/cyd/fpv_ident.c` (the Wi-Fi listen).

## What it measures, and why only an SDR can

A Wi-Fi analyzer app lists the networks it can decode and their signal
strength. That says little about how crowded a channel is: one busy
neighbour streaming video uses far more air than ten idle ones, and a
microwave oven, a video sender or a Bluetooth headset take airtime without
sending a single Wi-Fi frame. Wi-Fi gear only notices them as slower speeds.

This tool measures the **airtime**: the share of time each channel is in use,
by anything, and sorts that time by the shape of what was on the air.

## Snapshots, segments, groups

* Each band is covered in 40 MHz slices: 3 for 2.4 GHz (centred on 2422, 2442
  and 2462 MHz) and 14 for 5 GHz (one per pair of channels, e.g. 5190 MHz for
  36 and 40). Three 16,380-sample snapshots at 80 MS/s (205 µs each) per slice,
  then the next slice. The gain stays fixed (AGC would change it between
  snapshots).
* Each snapshot is cut into 15 segments of 1024 samples (12.8 µs) and each
  segment's spectrum into 64 groups of 1.25 MHz (`cyd_segment_groups`).
  Groups ±30 MHz from the slice centre are used for shapes, ±20 MHz for
  channels (the analog filter rolls off beyond).
* **Noise per group:** the 4th quietest segment of each snapshot, tracked
  quickly down and slowly up (1/32 per snapshot), and kept within −12/+6 dB of
  the slice's median. Quiet groups at the filter edges come out of the 16-bit
  FFT as zero, which would otherwise make everything there look active.
* **Active:** a group 10 dB over its noise, or two neighbours 7 dB over.
  At 9/6 dB quiet channels showed 0.3–1 % of false narrow bursts on the
  board.
* **Weak wideband:** a distant Wi-Fi network 5–10 dB over the noise crosses
  those thresholds only here and there, and its fragments read as scattered
  narrow bursts (seen on the board: clusters of 7–11 dB "narrow" pieces in one
  snapshot). So for each channel of the slice, when the median of its central
  14 groups is 5 dB or more over the noise, the whole channel counts as one
  burst. The median ignores a strong narrow burst inside. On quiet captures
  that median sits at 1.9 ± 0.7 dB (the noise is a low quantile) and never
  reached 5 dB; at 3.5 dB it fired in 3 % of segments.
* **Busy:** a channel (its 20 MHz) is busy in a segment when any of its
  groups is active. Busy share = busy segments / all segments. Snapshots land
  at random moments, so this converges on the real airtime; channels sharing a
  2.4 GHz slice are measured at the same moments.

## Kinds of bursts

Active groups of a segment are joined into bursts (one quiet group inside is
allowed), and each busy segment of a channel takes the kind of the burst that
covers most of it:

| Kind | Rule | Usually |
| --- | --- | --- |
| WI-FI | 12.5 MHz or wider; on 2.4 GHz also a single smooth hump centred on a channel (6–11 MHz over the noise) | Wi-Fi OFDM; 802.11b (DSSS) beacons |
| NARROW | up to 3.75 MHz | Bluetooth (LE advertising on 2402/2426/2480), Zigbee/Thread, remote controls |
| OTHER | in between | other wideband links, partial bursts |
| STEADY | most of its groups on in nearly every segment of ~90 % of snapshots | carriers, analog video senders, spurs |

The DSSS rule came from captures at home: routers send their 2.4 GHz beacons
at 1 Mbit/s 802.11b, whose spectrum is a hump about 11 MHz wide. Weak ones
(10–16 dB) showed only 6–11 MHz over the noise and filled OTHER until the rule
was added.

**MAINS:** for each channel, the busy share of each snapshot is compared
with the phase of a 50 Hz and a 60 Hz cycle at its capture time (blocks of 48
snapshots, the vector sum of (busy − mean)·e^(jφ) against what a 0/1 sequence
could reach). A microwave oven runs its magnetron on half of every mains
cycle, which scores about 0.64; Wi-Fi traffic scores about 0.1–0.2 (measured
on the board: 0.05–0.24). Over 0.40 for three blocks flags the channel.

## Wi-Fi listen

Every 2.5 s the SDR stops and the chip's own Wi-Fi receiver listens on one
channel of the band for 150 ms (round robin; **LISTEN NOW** in a channel's
details): frames heard, beacons, distinct beacon senders (networks, up to 16)
and the strongest named network. Channels the Wi-Fi country rules refuse show
**NOT ALLOWED**.

## Screen

Bars: busy share per channel, coloured by kind (WI-FI blue, OTHER grey,
NARROW green, STEADY orange), red outline for MAINS, a white tick for the
recent share (last ~16 snapshots of the slice). The scale (**TOP**) is 25, 50
or 100 %. On 2.4 GHz the bars sit at their frequencies, so overlapping
channels overlap on screen too, and the numbers over them are the busy %. The
strip under the bars shows how often each 1.25 MHz group was active (heat
colours, 30 % = top): Bluetooth advertising channels show up as narrow hot
spots.

**Best:** 2.4 GHz: the quietest of 1, 6 and 11 (the channels that don't
overlap); 5 GHz: the quietest channel and the quietest 80 MHz block (36–48,
52–64, ... 165–177). A DFS channel (52–144) must be 2 points quieter to be
named best, since routers have to check it for radar first. A channel needs
300 segments before it can be best.

Every minute the busy % of each channel of the band over that minute goes to
the evidence log, `wifi_channels.csv`: uptime s, UTC, latitude, longitude,
accuracy m (empty without a phone), band, then one column per channel
(1–13, or 36–177). No network names are logged.

## Tested on the board (2026-11-16)

* 2.4 GHz, at home: 7–19 % busy per channel, mostly Wi-Fi; narrow bursts on
  channels 1–5 and 13 (Bluetooth advertising 2402/2426/2480 MHz); the listen
  found 4–11 networks on 1, 6 and 11. Mains scores 0.05–0.24 (no oven on).
* 5 GHz: the home router's channels 36 and 44 at 3–6 %; the rest under 1 %
  (the noise false alarms that set the 10/7 dB thresholds).
* 2026-11-21, with the weak-wideband test: 5 GHz 36–48 at 12–20 %, DFS
  channels mostly 1–4 %, and 169/173 at 8–12 %: raw captures there show a
  weak (6–10 dB) signal about 25 MHz wide on 5835 MHz, a 40 MHz Wi-Fi channel
  (165+169) too weak for the chip to decode. On 2.4 GHz the band was busy
  that day, 55–75 % on every channel: raw captures show strong (~48 dB) Wi-Fi
  filling whole snapshots around channel 11 and another wide signal at
  2402–2415 MHz. Restoring the tool after a reset works.
* Raw captures saved with `cyd_usb.py COM12 iq <mhz> 80 12` and looked at on
  the PC set the thresholds and found the 802.11b humps.
* `wifichan` also lists the last 32 narrow bursts (`CYD-WCHN`: frequency,
  segment, snapshot of the visit, gap since the previous snapshot), which is
  how the fragmented weak Wi-Fi was found.
* Not yet seen: a microwave oven (the MAINS flag), a STEADY signal.
