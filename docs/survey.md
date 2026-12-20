# SURVEY: record the Wi-Fi and Bluetooth around, find one of them

LIST → TOOLS → **SURVEY**. The Wi-Fi / BLE survey app of the Lilka
(`wifi-ble-scanner`) on this board. It writes the same session files, so the
same service takes them, and it adds the **5 GHz** band, which the Lilka's
ESP32-S3 doesn't have.

The Lilka app and the survey service it uploads to are separate projects and
are not published. Nothing here needs them: recording, the lists and FIND work
on the board alone, and the session files are plain CSV. Uploading needs a
server that takes the requests described under [Upload](#upload).

Receive only: access points are found by *passive* scans (their beacons; no
probe requests) and Bluetooth LE devices by a *passive* scan (no scan
requests). The board itself only advertises slowly (every 160–200 ms) so a
phone can connect and give it the time and its position; an upload and
setting the clock use the network you set up. Nothing else is sent.

The files hold addresses of other people's devices. Keep them for your own
analysis and don't publish them.

## Screens

| Tab | Shows |
| --- | --- |
| REC | START / STOP (STOP wants a second tap), counts, clock, time anchors, phone, card; LISTEN TO changes what is listened to: 2.4 + 5 GHz + BLE, 2.4 GHz + BLE, 5 GHz + BLE, Wi-Fi only, BLE only |
| WIFI | access points heard now, strongest first: name, channel, security, level. Tap one to FIND it |
| BLE | Bluetooth LE devices heard now: name, or maker (from the company ID) and the end of the address, PUB/RND address, times heard. Tap one to FIND it |
| CHAN | access points per channel in the last round, 2.4 and 5 GHz. Hollow = not listened to (never "quiet"). Each AP counts on its own channel, not the one it was overheard on |
| CARD | sessions on the card: TO SEND, SENT, GPS TO SEND (sent without its positions), REFUSED (by the service), CUT SHORT (no summary: power was lost); SEND one, or UPLOAD ALL |

The lists and CHAN are live as soon as the tool opens; only START records.
Devices drop out of the lists after 60 s (Wi-Fi) or 30 s (BLE) unheard and
are dimmed before that: random Bluetooth addresses change every few minutes,
and the lists would fill with ghosts.

Pausing (BOOT, or a tap on the right of the status bar) pauses the tool,
the recording too. **< BACK** while recording ends the session properly.

## One round

A 120 ms dwell on each channel of the chosen bands (2.4 GHz 1–13, 5 GHz
36–64, 100–144, 149–165), then 3 s of Bluetooth. With Bluetooth up the driver
takes about 245 ms per channel for a 120 ms dwell, as on the Lilka (its 6.2 s
cycle works out the same), so a row means the same. A full round takes 13.3 s,
2.4 GHz alone about 7 s, 5 GHz alone 9.8 s. A scan that ends in under
90 ms (a forbidden channel) is shown hollow. A `wifi.csv` row carries the time at
the end of its own dwell.

Everything runs from the main loop, as the SD card, the display and the touch
controller share one bus. Only Bluetooth advertisements come from another task
(NimBLE) and wait in a 512-entry ring.

## FIND: hotter / colder

Tap a device. The radio stays on it alone: every beacon on the access point's
channel (about 10 a second), or a continuous Bluetooth scan. The big number
and the bar are smoothed; WARMER / COLDER compares with a second or two ago,
because single readings jump 5 dB standing still. The clicks get faster
towards it (SOUND). RESET forgets the peak. FIND records nothing; a running
recording waits until BACK.

## Files

`/scan/NNNN_*.csv` on the SD card (FAT32):

| File | Columns |
| --- | --- |
| `_wifi.csv` | `boot_micros,bssid,ssid,channel,rssi,auth,hidden` |
| `_ble.csv` | `boot_micros,mac,addr_type,name,rssi,adv_type,company_id` |
| `_sync.csv` | `boot_micros,epoch_ms,tz_offset_min,source` |
| `_summary.csv` | `kind,id,label,first_boot_micros,last_boot_micros,count,rssi_max,rssi_min,channel,addr_type,auth,company_id` |
| `_gps.csv` | `boot_micros,utc,lat,lon,alt_m,acc_m`, only with a phone |
| `NNNN.uploaded` | the service has it |
| `NNNN.gps_sent` | the service was sent its positions |

Except for `_gps.csv`, they are exactly the Lilka's (the service checks the headers).
Numbers come from NVS and skip any session already on the card. Rows wait in
PSRAM and are appended every 3 s, with the file closed in between, so a power
cut costs a few seconds; but only STOP writes the summary (first as `.tmp`),
and a session without it can't be uploaded. The device table holds 28,672
devices (2.6 MB of PSRAM); past that only the summary is shortened, not the
rows.

## Time

Rows carry the time since power-on; `_sync.csv` ties it to real time:

* **Wi-Fi** (`wifi-ntp`): with a network in WI-FI SETUP, START first sets the
  clock (up to 20 s; SKIP), unless that was done in the last 10 minutes. An
  UPLOAD sets it again and adds that to the sessions recorded since power-on:
  two anchors an hour apart also fix the clock's drift.
* **Phone browser** (`android-webble`): the Lilka's sync page works as is; the
  board offers the same Bluetooth service while SURVEY is open.
* **Companion app** (`phone-fix`): only when there is nothing better at STOP;
  good to about a second.

## Upload

MENU → WI-FI SETUP: the network, the server (`http://address:port`, plain
HTTP on the LAN, as on the Lilka) and the token. Or put `survey.conf` on the
card; opening SURVEY or WI-FI SETUP reads it into the settings and **deletes
it**:

```
api_url=http://192.168.0.10:8096
SURVEY_TOKEN=...
```

Or, without taking the card out: open WI-FI SETUP and run `python
tools/cyd_token.py COM12`; it asks for the token (not shown) and types it on the
board over USB (`--stdin` takes it from a pipe, e.g. the service's env file).

Each file is streamed from the card; `NNNN.uploaded` is written last, so a
broken upload is only sent again. The device ID is the board's Wi-Fi MAC, so
its session numbers don't clash with the Lilka's.

What the server gets, per session (`<path>` is the path part of the server
setting, `<device>` the MAC as 12 upper-case hex digits, `<no>` the session
number):

```
POST <path>/api/v1/upload/<device>/<no>/wifi       body: NNNN_wifi.csv
POST <path>/api/v1/upload/<device>/<no>/ble        body: NNNN_ble.csv
POST <path>/api/v1/upload/<device>/<no>/sync       body: NNNN_sync.csv
POST <path>/api/v1/upload/<device>/<no>/summary    body: NNNN_summary.csv
POST <path>/api/v1/upload/<device>/<no>/gps        body: NNNN_gps.csv, if there is one
POST <path>/api/v1/upload/<device>/<no>/complete   (empty)
Authorization: Bearer <token>    Content-Type: text/csv
```

Any 2xx answer counts as taken; 401 or 403 means a wrong token. 422 (damaged
file), 400, 413 and 500 count against that one session: UPLOAD ALL goes on with
the next and names it at the end. Any other answer stops the upload. For `gps`
alone, 400, 404 and 422 mean the server has no use for positions, and the rest
goes on.

The positions are everywhere the recording went, home included, and go to the
server over plain HTTP. To keep them on the card, record without the phone
connected or delete `NNNN_gps.csv` before uploading.
`lab/sv_upload_check.py` holds a stand-in server with the same paths (to run,
it needs the service's ingest module).

## What was left out of the Lilka app

`Open networks` (joins and probes a stranger's network) and the simulated
jammer. Neither tracks or records anything.

## Tests

`lab/run_sv_tests.sh` (WSL): `sv_core.c` (advertisement parser, rows, device
table, address parser) under the address and undefined-behaviour sanitizers.
`lab/sv_ingest_check.py` loads a session it writes with the service's own
ingest code, `lab/sv_upload_check.py` sends it to a local stand-in for its upload endpoints
with the same requests the board makes. USB: `cyd_usb.py COM12 survey`
(counts only, no names or addresses).

On the board (2026-11-28): both bands, BLE, lists, channels and FIND (about 9
beacons a second) work; a 51 s session copied off the card loads in the
service's ingest code (200 Wi-Fi and 1120 BLE rows, none malformed, 120
devices in the summary as in the rows); BACK while recording saves the
session; a reset while recording keeps the rows and shows CUT SHORT; no leak
over repeated entries. A 15 minute recording with the phone connected and the
IP stack up: 2461 Wi-Fi and 21556 BLE rows, none lost or malformed, no scan or
card error, 195 devices in the summary as in the rows, free memory flat.
That session was uploaded from the board (1.4 MB in 5.6 s once online): the
service took all rows, and the time anchor added by the upload gave a 1989 s
baseline (drift -27.9 +- 7.1 ppm, drift corrected).

**Memory.** The IP stack (after WI-FI WATCH or WI-FI SETUP was connected)
takes DMA-capable RAM for good. With the first build that left about 1.5 KB:
Bluetooth scans failed (519, memory capacity exceeded) and card writes failed
now and then. Wi-Fi and the IP stack now use PSRAM where they can, Wi-Fi has 6
receive buffers instead of 10, and the card has its own sector buffer: 11.8 KB
free without the IP stack, 5.6 KB with it. `MALLOC_CAP_INTERNAL` numbers
mislead here: 15 KB of them are RTC RAM, which DMA can't use.
