# Phone link: BLE protocol (version 1)

The board (ESP32-C5) has no GPS. A companion phone app gives it position and
time over Bluetooth Low Energy, and the board sends back what it finds
("hits": an FPV channel cell with a signal, later radars), so the phone can
keep a log and show them on a map. This document is the contract between the
firmware (`src/main/cyd/cyd_ble.c`) and the apps (`android/`, later `ios/`).
Both sides must follow it exactly; change it only together with a version bump.

## Roles

* **Board = GATT peripheral (server).** It advertises as `ESP-SDR-XXXX`
  (`XXXX` = last two bytes of its BLE address, hex) with the service UUID in
  the advertising packet.
* **Phone = GATT central (client).** It connects, subscribes, and writes
  positions. (This is the direction iOS allows in the background, so the iOS
  app will use the same protocol.)
* No pairing or bonding in version 1 (see Security).

## Link windows: the board is reachable only now and then

The board's receiver holds the radio in a forced receive mode, so Bluetooth
works only while the SDR is stopped. The board therefore talks to the phone in
short **link windows**:

* A window opens about every 15 s while a plugin (FPV VIDEO, RADAR) runs,
  and about 2 s after a hit is found. When the phone did not show up in the
  last windows, the board backs off to every 20 s, then every 60 s.
* In a window the board advertises (every 30-40 ms). If no phone connects
  within **1.5 s**, the window closes. Once connected, it stays open until the
  phone has written a FIX and every queued HIT is acknowledged, at most
  **4 s** in all; then the board disconnects and the SDR resumes.
* Outside windows the board neither advertises nor accepts connections.

While **SURVEY** is open the SDR is off and the link is different: the board
advertises all the time (every 160-200 ms; the scan response also carries the
set-time service of the Lilka survey app, `f7a3c2d0-1b4e-4c9a-9d61-2e8f5a0b7c31`)
and keeps a connection until the tool closes. The phone just goes on writing a
FIX every 5 s.

So the phone must:

* connect fast: keep a pending direct connection to the remembered board
  (Android: `connectGatt(context, false, ...)`, re-issued as soon as it
  times out or the link drops; it connects within a few hundred ms of the
  window opening), or keep a low-latency scan filtered on the service UUID or
  address and connect the moment the board is seen. `autoConnect = true` is
  too slow for 1.5 s windows;
* after connecting, at once: request MTU, discover services, subscribe to
  CMD and HIT, then write a FIX, within about 1 s in all, because the board
  disconnects after 4 s;
* treat the board's disconnects as normal, never as errors to show the user.

## Service and characteristics

128-bit UUIDs, all from the base `c5d7XXXX-5d2b-4f3a-9e61-0b1e5f7a3c42`:

| Name | UUID | Properties | Direction |
| --- | --- | --- | --- |
| service | `c5d70001-5d2b-4f3a-9e61-0b1e5f7a3c42` | | |
| FIX | `c5d70002-5d2b-4f3a-9e61-0b1e5f7a3c42` | write, write without response | phone → board |
| CMD | `c5d70003-5d2b-4f3a-9e61-0b1e5f7a3c42` | notify | board → phone |
| HIT | `c5d70004-5d2b-4f3a-9e61-0b1e5f7a3c42` | indicate | board → phone |
| INFO | `c5d70005-5d2b-4f3a-9e61-0b1e5f7a3c42` | read | board → phone |
| REQ | `c5d70006-5d2b-4f3a-9e61-0b1e5f7a3c42` | write | phone → board (firmware 0.5.0+) |

All integers are **little-endian**. Unknown trailing bytes must be ignored
(so later versions can append fields); a record shorter than its version's
size must be dropped.

The phone should request an ATT MTU of at least 64 (Android:
`requestMtu(64)` right after connecting, before subscribing). FIX fits the
default MTU (20 bytes of payload); HIT needs 32.

### FIX (phone → board, 20 bytes)

| Offset | Type | Field |
| --- | --- | --- |
| 0 | u8 | version = 1 |
| 1 | u8 | flags: bit 0 position valid, bit 1 altitude valid, bit 2 time valid, bit 3 mock/simulated location |
| 2 | i32 | latitude × 10⁷ (WGS84 degrees) |
| 6 | i32 | longitude × 10⁷ |
| 10 | i16 | altitude, metres (WGS84 ellipsoid as the phone reports it) |
| 12 | u16 | horizontal accuracy, decimetres (65535 = unknown or more) |
| 14 | u32 | phone UTC time when this FIX is sent, Unix seconds |
| 18 | u16 | age of the position at send time, tenths of a second (65535 = unknown or more) |

Without a position (no GNSS yet) the phone still sends a FIX with bit 0 clear
and the time set, so the board gets a clock.

### CMD (board → phone, notify, 4 bytes)

| Offset | Type | Field |
| --- | --- | --- |
| 0 | u8 | op |
| 1 | u8 | sequence (wraps) |
| 2 | u16 | argument |

| op | Meaning | Argument |
| --- | --- | --- |
| 1 | FIX_NOW: write a fresh FIX | — |
| 2 | STREAM: write a FIX every N seconds while connected | N, seconds; 0 = stop |
| 3 | REQ_REPLY: the answer to a REQ | REQ op << 8 \| status (below) |

Until the board sends STREAM, the phone writes a FIX every 5 s while
connected. Unknown ops are ignored.

### REQ (phone → board, write with response, 4 bytes)

A request for the board to do something now. The phone writes it after
subscribing to CMD and HIT and **before** its FIX: the board keeps the window
open until it has answered with CMD REQ_REPLY in the same window. A request
waits on the phone for the next window; a board without this characteristic
(firmware before 0.5.0) cannot take requests.

| Offset | Type | Field |
| --- | --- | --- |
| 0 | u8 | version = 1 |
| 1 | u8 | op |
| 2 | u16 | argument |

| op | Meaning | Argument |
| --- | --- | --- |
| 1 | IDENT_CELL: FPV VIDEO identifies one band-table cell now, busy or not | band letter, ASCII (bits 0-7), channel 1-8 (bits 8-15) |

REQ_REPLY status: 0 accepted, 1 not ready (FPV VIDEO is not open on its scan
screen), 2 bad argument (no such cell), 3 unknown op. For IDENT_CELL the
result follows as a HIT of class 4 with source bit 6 set (about 2 s later,
in a following window), sent whatever the identification found (Wi-Fi
included) and whatever the level: a check on demand, not a find. The phone
should show it as the answer, not store it with the hits.

### HIT (board → phone, indicate, 32 bytes)

One record per hit. Indications are acknowledged by the BLE stack, so the board
deletes a hit from its queue once the indication is confirmed; hits found while
disconnected are queued (at least 64) and sent on the next connection. The
phone must de-duplicate on (boot, seq).

| Offset | Type | Field |
| --- | --- | --- |
| 0 | u8 | version = 1 |
| 1 | u8 | source: 1 = FPV VIDEO, 2 = RADAR; bit 7 set = the board's simulator was on (test data, not a real signal); bit 6 set = the answer to a REQ (see REQ) |
| 2 | u16 | seq: hit number since boot |
| 4 | u16 | boot: board boot counter (with seq, a unique key) |
| 6 | u16 | frequency, MHz |
| 8 | u8 | band letter, ASCII (`A` `B` `E` `F` `R` `L`), 0 = none |
| 9 | u8 | channel in band 1–8, 0 = none |
| 10 | u8 | class (below) |
| 11 | i8 | level over noise, dB |
| 12 | u32 | UTC time of the hit, Unix seconds (0 = board clock unknown) |
| 16 | i32 | latitude × 10⁷ of the board's last FIX (0x7FFFFFFF = none) |
| 20 | i32 | longitude × 10⁷ (0x7FFFFFFF = none) |
| 24 | u16 | horizontal accuracy of that FIX, decimetres (65535 = unknown) |
| 26 | u16 | time between the hit and that FIX, seconds (65535 = none or more); the FIX may be one received just after the hit, when that is closer |
| 28 | u16 | detail 1 (by class, below) |
| 30 | u16 | detail 2 (by class, below) |

| class | Meaning | detail 1 | detail 2 |
| --- | --- | --- | --- |
| 1 | analog video, PAL line sync | sync lock, % | 0 |
| 2 | analog video, NTSC line sync | sync lock, % | 0 |
| 3 | FM carrier, no line sync | 0 | 0 |
| 4 | wideband continuous, digital video? | bandwidth MHz (bits 0-7) and Wi-Fi verdict (bits 8-15, below) | OFDM useful symbol length, 0.1 µs (0 = none found) |
| 5 | bursts (Wi-Fi or other packets) | 0 | 0 |
| 6 | pulsed radar | pulse width, 0.01 µs | PRI, µs (0 = unknown) |

For class 4 both details are 0 when the board did not identify the signal
(firmware before 0.5.0). Wi-Fi verdict: 0 not checked, 1 no Wi-Fi frames heard,
2 only weak Wi-Fi frames (another network further away), 3 a Wi-Fi network
(beacons), 4 strong Wi-Fi frames without beacons, 5 OpenIPC / wfb-ng frames
(digital FPV video), 6 no Wi-Fi channel covers the frequency. Symbol lengths:
3.2 µs = Wi-Fi 802.11a/n/ac, 12.8 µs = Wi-Fi 6 data, 66.7 µs = LTE-like. The
board sends no hit for cells it found to be Wi-Fi (3, 4), except as the answer
to a REQ. Adding these fields, REQ, CMD op 3 and source bit 6 did not change
the version: older phones ignore unknown ops and never write REQ, and the
board sets bit 6 only for a phone that asked.

When a HIT has no position (latitude 0x7FFFFFFF) or its FIX is older than
30 s, the phone may place it at its own position at receipt and mark it as
placed by the phone.

**When the board makes a hit (FPV VIDEO):** a band-table cell is classed
video, FM or digital for the first time since the plugin started; or its class
changes; or it comes back after 60 s quiet; or its level rises 6 dB over the
last hit for that cell. Bursts (class 5) are not sent by default.

### INFO (read, UTF-8 text)

`ESP-SDR-C5 <firmware version> proto 1`, for example
`ESP-SDR-C5 0.4.0 proto 1`.

## Security

Version 1 is open: anyone nearby with a BLE app can read the board's hits or
write a false position. That is acceptable for a hobby scanner; a later
version can require bonding (LE Secure Connections) for FIX and HIT.

## Testing without a phone

`tools/ble_fake_phone.py` (Python, `bleak`) plays the phone from a PC with
Bluetooth: it connects, writes fixes along a fake walk and prints the hits;
`--identcell A7` writes a REQ IDENT_CELL first.
