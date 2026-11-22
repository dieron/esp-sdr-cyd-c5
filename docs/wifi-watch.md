# WI-FI WATCH: why does the Wi-Fi drop?

"The Wi-Fi stopped for a few seconds" can mean very different things: the
router restarted, it moved to another channel, it threw devices off, something
that isn't Wi-Fi drowned the channel, or the Wi-Fi was fine and the internet
line dropped. WI-FI WATCH sits on one network for hours, and every time it
drops it records which of these it was, with the evidence.

Source: `src/main/cyd/plug_watch.c`.

## Use

1. LIST → TOOLS → **WI-FI WATCH**. It scans 2.4 and 5 GHz (about 5 s) and
   lists the networks, one line per name and band, strongest node first
   (mesh systems show "N ROUTERS/NODES"). **RESCAN**, **UP/DOWN**.
2. Tap the network. The keyboard opens (both cases, `#+=` for symbols, `ABC`
   for one capital letter):
   * **JOIN**: the board joins the network with the password and also pings
     the router and the internet. The password is stored on the board (NVS)
     **only after the join worked** (an IP address came back); a mistyped one
     never replaces a working one. "WRONG PASSWORD?" shows when the router
     turns the key down.
   * **LISTEN ONLY**: no password; the board only listens to the router.
3. The watch screen. The board remembers the network and goes back to
   watching it after a power cycle.

| Part | What it shows |
| --- | --- |
| Big status | WORKING, DOWN n S, JOINING..., LISTENING...; drops so far and the longest |
| ROUTER SIGNAL | the router's beacons: signal (dBm) and beacons per second (about 10 is normal) |
| LINK | joined, getting an IP, not joined (listen only: NO PASSWORD) |
| ROUTER PING | round trip to the router (the home network) |
| INTERNET | round trip to 1.1.1.1 / 8.8.8.8 |
| AIR line | SDR: share of the time the channel is busy, how much of that isn't Wi-Fi; the LOAD the router itself announces; retried frames |
| Timeline | 10 minutes (tap: 2 hours); green working, yellow shaky, red down; the thin strip under it is the channel's airtime |
| Events | the last four drops, newest first; tap (or **DETAILS**) for the evidence; NEWER / OLDER |

**SDR** turns the SDR snapshots of the channel off and on (they cost the
board a fraction of a millisecond of listening, twice a second).

## How it decides

The tool watches the network from three sides at once:

* **Air** (the chip's Wi-Fi receiver, promiscuous, on the router's channel):
  the router's beacons, its BSS Load element, channel switch announcements
  (CSA / extended CSA), deauthentication and disassociation frames that name
  the network (to everyone, to the board, to another device; with the reason
  code), and the share of the network's data frames that are retries. A
  disconnect frame is called forged when its signal is 10 dB off the
  beacons' and its sequence number doesn't follow theirs.
* **RF** (SDR, 20 MS/s on the channel, 0.8 ms snapshots, 2 a second, 8 a
  second while it is down): each 51 µs segment is busy when a 1.25 MHz group
  stands 10 dB over its noise (or two neighbours 7 dB, or the median group
  5 dB); a busy segment that doesn't fill the channel (fewer than 8 of 14
  groups) is "not Wi-Fi". The quietest moments of each snapshot against their
  long-term level give the noise floor rise.
* **Link** (joined only): the board's own connection (with the driver's
  disconnect reason), pings to the router every 300 ms and to the internet
  every 300 ms (two addresses in turn).

The network is **down** when the beacons stop for 1.1 s (listen only), or
(joined) the link is lost, the router misses 2 pings in a row, or both
internet addresses miss 2 in a row. Beacons alone missing while the pings
carry on only count as shaky. The outage ends after 3 s of working; it then
gets one cause, checked in this order:

| Cause | Evidence |
| --- | --- |
| ROUTER CHANGED CHANNEL | a CSA up to 20 s before, or the router found again on another channel; on a DFS channel (52–144) that means radar |
| FAKE DISCONNECT FRAMES | a forged deauth/disassoc (attack: use WPA3 / PMF) |
| INTERNET DOWN, WI-FI OK | only the internet pings failed: ISP line or modem |
| ROUTER WENT SILENT | beacons stopped for 2 s or more with a clear channel and no disconnect frames: restart, crash, power, mesh node reset |
| RADIO INTERFERENCE | 25 % or more of the time not-Wi-Fi energy, or the noise floor up 6 dB (2.4 GHz: microwave oven, camera, baby monitor) |
| ROUTER DROPPED EVERYONE / US | a broadcast / addressed disconnect from the router, with its reason |
| CHANNEL OVERLOADED | 85 % busy, 85 % router load, or half the frames retried |
| SIGNAL TOO WEAK | beacons at -82 dBm or weaker |
| ROUTER NOT ANSWERING | Wi-Fi link up, router pings lost |
| WI-FI LINK DROPPED | the board's link went down for another reason (reason code shown) |

Not outages but noted: the router throwing off **another device** (with its
reason, e.g. 12 "steered to another AP/band", rate-limited to one note per
2 s), and channel switch announcements. That is what a child's tablet would
feel even when the board itself stays connected.

Every event goes to the evidence log `wifi_watch.csv` (`cyd_usb.py COM12
log`), one line each: uptime, UTC, local time, duration, cause, down mask
(1 signal, 2 link, 4 router, 8 internet), channel, new / announced channel,
signal before and lowest, beacon gap, kicks (all, us, forged, other) and
reason, airtime before and during, not-Wi-Fi share, noise rise, router load
before and during, retries, link reason, pings lost, kicked device (last 3
MAC bytes). Times are local (Pacific, `WW_TZ` in the source) once the clock
is known: from the internet (SNTP) when joined, or the phone app; otherwise
"UP h:mm:ss" since power-up.

USB `wifiwatch` prints the state, the pings, the last 10 seconds and all
events (`CYD-WW` lines); `wifiwatch mute <s>` ignores the router's beacons for
s seconds, to test the outage path.

## Tested (2026-11-21, on the board)

* Scan: 20+ networks on 2.4 and 5 GHz, mixed-case names (the font gained
  lower case and the symbols passwords use).
* Listen only on the home router (5 GHz ch 36): 8–10 beacons/s at -37 to
  -55 dBm with SDR snapshots on, router load 6–9 %, airtime 0–40 %.
* `wifiwatch mute 5` / `mute 4`: outages of 4.0 / 4.2 s, classified ROUTER
  WENT SILENT with beacon gap, signal, airtime and load as evidence; event in
  the log; the watch came back by itself after a reset.
* JOIN on the home router (5 GHz ch 44, password typed on the board): 34
  minutes without a drop, router ping 3–5 ms, internet 7–11 ms, about 2 %
  single pings lost (never 2 in a row). Joined, the driver passes only 2–3 of
  its router's beacons a second to the listener, SDR on or off, so joined the
  beacons only count as lost after 3 s and don't make a second "shaky".
* Restart (reset over USB, twice): the board comes back to WI-FI WATCH and
  rejoins with the saved password, no keyboard. The first join right after
  boot fails (reason 203) and the retry gets the link about 15 s after power-up.
* A bad first SDR snapshot after a retune (an empty FFT group, ~-500 dB) no
  longer becomes the noise baseline.
* **Not yet seen**: a real drop with disconnect frames, a channel switch or
  interference; the board's own disconnects while joined.

## Limits

* One channel at a time: a router on both bands is two networks here; watch
  the band the children's devices use.
* Listen only can't tell an internet outage from a working network; JOIN can.
* The board joins the node it picked (BSSID). On a mesh, a child's device may
  be on another node.
* While the tool runs there are no phone link windows (they would hand the
  radio to Bluetooth for seconds and look like outages).
