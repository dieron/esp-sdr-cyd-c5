# ESP-SDR Companion (Android app)

The board has no GPS. The companion app on an Android phone gives it position
and time over Bluetooth LE and receives its hits (FPV video channels, radars),
which it stores with a position, shows on a map and exports. The wire format is
[ble-gps-protocol.md](ble-gps-protocol.md); that document is authoritative and
the app follows it exactly.

* Source: `android/` (Gradle, Kotlin, Jetpack Compose)
* Package `dev.espsdr.companion`, minSdk 26 (Android 8.0), targetSdk 35
* Protocol code: `android/app/src/main/java/dev/espsdr/companion/protocol/Protocol.kt`
  (pure Kotlin, no Android types; the iOS app should mirror it one to one)

## Build

Needs JDK 17 and the Android SDK (platform `android-35`, `build-tools;35.0.0`,
`platform-tools`). On the build PC they are:

* JDK: `C:\Program Files\Microsoft\jdk-17.0.21.21-hotspot` (winget `Microsoft.OpenJDK.17`)
* SDK: `C:\Android\sdk` (command-line tools from Google; `android/local.properties` points at it)

No Android Studio needed. From Git Bash:

```bash
cd android
export JAVA_HOME="/c/Program Files/Microsoft/jdk-17.0.21.21-hotspot"
./gradlew testDebugUnitTest assembleDebug
```

(or `gradlew.bat` from cmd with `JAVA_HOME` set.)

The project folder is synced by SynologyDrive, so all build output and caches
go elsewhere (set in `android/gradle.properties`):

| What | Where |
| --- | --- |
| build output (`layout.buildDirectory`) | `C:\esp\build\esp-sdr-companion\<module>` |
| Gradle project cache (`.gradle`) | `C:\esp\build\esp-sdr-companion\.gradle` |
| Kotlin project cache (`.kotlin`) | `C:\esp\build\esp-sdr-companion\.kotlin` |
| Gradle user home (downloads, wrapper) | `%USERPROFILE%\.gradle` (default) |

To build somewhere else, change `espsdr.buildRoot` and the two cache
properties in `gradle.properties` (or remove them for the usual in-tree
`build/` folders). `local.properties` holds the SDK path of this PC and is
git-ignored.

The debug APK is at
`C:\esp\build\esp-sdr-companion\app\outputs\apk\debug\app-debug.apk`.
Unit tests (FIX encoder, HIT/CMD decoder, hit placement, CSV/GPX/KML) report to
`C:\esp\build\esp-sdr-companion\app\reports\tests\testDebugUnitTest\index.html`.

## Install

Enable Developer options and USB debugging on the phone, connect it by USB,
accept the "Allow USB debugging" prompt, then:

```bash
adb install -r "C:/esp/build/esp-sdr-companion/app/outputs/apk/debug/app-debug.apk"
```

The debug build is signed with the debug key of the PC that built it; to
install a build from another PC, uninstall the old one first.

## Use

1. Open **ESP-SDR Companion**. The Status tab lists anything missing (permissions,
   Bluetooth off, location services off) with buttons to fix it.
2. Switch the board's phone link on. Tap **Pick board**: the app scans for the
   ESP-SDR service and lists boards as `ESP-SDR-XXXX`. Boards appear only
   during their short link windows, so keep the list open up to a minute. Tap
   yours. It is remembered; this also switches logging on. Rows keep their
   place (boards first, then in the order first seen), RSSI updates in place
   about once a second, and a device that goes quiet stays listed ("quiet
   14 s"). **Show all Bluetooth LE devices** lists everything nearby, for
   diagnosis; only ESP-SDR boards can be picked. While logging is on, the
   phone connects within about 100 ms of each window opening and the board
   stops advertising, so the picker rarely sees the board you are already
   linked to.
3. **Logging** starts a foreground service with an ongoing notification
   ("Linked to ESP-SDR-1A2B", phone accuracy, time of last contact, hit count). It keeps
   running with the screen off and the phone in a pocket. Stop it with the
   switch or the notification's **Stop** action. If logging was on, it starts
   again when the app is opened.
4. The tabs:
   * **Status**: a steady link status, board INFO, MTU, FIX period, the
     phone's position, the last FIX sent, counters for this run.
     **Check a channel** (at the bottom) asks the board's FPV VIDEO scan to identify one
     band-table channel now (board firmware 0.5.0, the board on the FPV VIDEO
     scan screen): pick the band (A B E F R L) and channel (1-8), tap
     **Check**. The request waits for the next link window; the card shows
     where it stands (waiting, sent, checking) and then the result: Wi-Fi
     verdict, OFDM symbol, width, level over the floor. The answer is not a
     find, so it goes to the card and the Log, not to the map or the hits.
     If the board is on another screen it answers "not on the FPV VIDEO scan
     screen". The status
     does not follow each link window: it says **Linked to ESP-SDR-XXXX, last
     contact N s ago** (ticking) while windows keep succeeding, and only turns
     to **Waiting for board** after 90 s without contact. Per-window detail is
     in the Log.
   * **Map**: OpenStreetMap with one dot per hit, coloured by class (PAL red,
     NTSC orange, FM blue, digital purple, bursts grey, radar green). A dark
     ring means the phone placed the hit; a hollow ring is a SIM hit. Tap a dot for band/channel, MHz,
     class, level, details, time, accuracy (for digital hits from board
     firmware 0.5.0: "not Wi-Fi" or "OpenIPC video link", the OFDM symbol
     length and the bandwidth). **Me** centres on the phone,
     **All** fits all hits. Your position is the blue dot.
   * **Hits**: newest first; tap one to show it on the map.
   * **Log**: connects, disconnects, commands, hits, errors (last 5000 kept).
5. **SIM hits**: hits the board made with its simulator on (HIT source bit 7;
   test data, not a real signal) show as hollow markers and with a "SIM" tag
   in the Hits list and details. **⋮ → Show SIM hits** hides or shows them
   everywhere (map, list, exports); **⋮ → Clear SIM hits** deletes only them.
6. **Share** (top bar) exports all hits as CSV, GPX (waypoints) or KML
   (placemarks, styled by class) through the Android share sheet. Hits without
   any position are in the CSV only. Exports follow the Show SIM hits setting;
   the CSV has a `sim` column and GPX/KML names start with "SIM".
7. **⋮ → Clear hits and log** deletes everything stored on the phone (asks first).

### What the app does on the link

* The board is reachable only in short **link windows** (it advertises for
  1.5 s; a connection lasts at most 4 s; windows every ~15 s while a plugin
  runs, ~2 s after a hit, backing off to 20 s and 60 s without a phone). So
  the app keeps a direct `connectGatt(autoConnect = false, TRANSPORT_LE)` to
  the board pending at all times and re-issues it within 150 ms whenever it
  times out or the link ends (`autoConnect = true` is too slow for these
  windows). A low-latency scan filtered on the board's address runs for the
  whole logging session; if the board has been advertising for 400 ms without
  the pending connect firing, the app re-issues the connect with the scanned
  device. The board's disconnects are normal: each window is one Log line
  ("window 2.1 s, first FIX after 420 ms, 2 FIX, 1 HIT, MTU 247"), never an
  alert.
* On every connection, at once: `requestMtu(64)`, discover services,
  subscribe CMD (notify) and HIT (indicate), write a FIX; INFO is read once
  per logging session. (The app does not ask for a high connection priority:
  the link already runs at a 7.5 ms interval, and in tests a second
  connection update made no difference.) Android may refuse to start a GATT
  operation while its own stack is busy, for example with the system's
  discovery right after connecting; the app retries every 50 ms for up to
  0.5 s. A CCCD write the board rejects is retried once, and a rejected FIX
  up to 3 times. (Firmware before the 0.4.0 heap fix rejected them with
  status 17 in about a third of the windows; now that is rare.)
* FIX every 5 s while connected, until the board sends STREAM (N s, 0 = stop);
  an extra FIX on FIX_NOW and when the phone gets its first position. Without
  a position the FIX carries only the time (bit 0 clear). Mock locations set
  flag bit 3.
* HITs are stored de-duplicated on (board address, boot, seq). If a hit has no
  board position, or the board's FIX was more than 30 s from the hit (HIT
  offset 26; unknown counts as more), the
  phone places it: at the phone's own position nearest the hit's time (from a
  2-hour track, within 30 s) if the board's clock is known, otherwise at the
  phone's position at receipt. Such hits are marked "placed by phone".
* Location: fused location provider (Google Play services) at 1 s, high
  accuracy; phones without Play services fall back to the platform GPS (and
  network) provider.

## Permissions

| Permission | Why | When asked |
| --- | --- | --- |
| Precise location (`ACCESS_FINE_LOCATION`) | the phone's GPS position for the board and the hits; also needed for BLE scanning | first start |
| Nearby devices (`BLUETOOTH_SCAN`, `BLUETOOTH_CONNECT`, Android 12+) | find and connect to the board | first start |
| Notifications (`POST_NOTIFICATIONS`, Android 13+) | show the ongoing link notification; optional (logging works without it, but the notification is hidden) | first start |
| Foreground service (location, connected device) | keep logging with the screen off | install-time |
| Internet | OpenStreetMap tiles | install-time |

Choose **While using the app** for location: background location is not
needed, because the foreground service is started from the app. For reliable
logging in a pocket, set the app's battery usage to **Unrestricted** (the
Status tab shows a shortcut when it is not).

## Known limits

* No pairing or bonding (protocol version 1 is open, see the protocol doc).
* One board at a time. Hits from different boards are kept apart by address.
* If Android kills the service (rare for a foreground service, more likely with
  aggressive battery savers), it does not restart by itself; opening the app
  starts it again if logging was on. Android does not let an app start a
  location foreground service from the background.
* The connect and the scan use the board's address. If a firmware version
  ever used a rotating (resolvable private) address, pairing would be needed;
  version 1 does not do that.
* Battery: while logging, the phone keeps a direct connect and a low-latency
  scan running all the time (both needed to catch 1.5 s windows), plus GPS at
  1 s. Expect noticeably more drain than an idle phone; stop logging when done.
* Map tiles come from tile.openstreetmap.org and need a connection; tiles you
  have looked at are cached for offline use, but there is no bulk offline
  download.
* Altitude is the WGS84 ellipsoid height Android reports, as the protocol asks.
* An iOS app is planned against the same protocol doc.

## Map data

Map tiles © OpenStreetMap contributors, shown with osmdroid. The app identifies
itself to the tile servers with the user agent
`ESP-SDR-Companion/<version> (Android; dev.espsdr.companion)`, as the OSM tile
usage policy asks.
