# Design

How the NM-CYD-C5 front end is put together. Files are under `src/main/cyd/`
(the patch adds them to esp-sdr as `main/cyd/`).

## Start-up

`app_main` (in esp-sdr's `main/families/c5_c6_c61/receiver.c`, CYD branch):

1. Initialise NVS (settings and touch calibration).
2. `cyd_early_init()`: load settings, bring up the display, touch and BOOT key,
   and show the splash screen, so a radio failure would still be visible.
3. Start Wi-Fi in promiscuous mode with no storage, then `prepare_rx()`.
4. `cyd_app_run()`: DSP tables, restore the last view, calibrate the touch
   panel if it never has been, then the main loop.

## Receiver API (`sdr_rx.h`)

The patch splits esp-sdr's capture into `acquire_raw()`, which returns a status
instead of replying on the serial port, and adds:

| Function | Purpose |
| --- | --- |
| `sdr_tune(mhz)` | Retune and recalibrate the DC tables |
| `sdr_gain_set(manual, code)`, `sdr_gain_max()` | Fixed gain index or hardware AGC |
| `sdr_bandwidth(mhz)` | Analog filter; switches the C5's narrow/wide PHY mode when needed |
| `sdr_capture(n, rate, &samples, &us)` | One snapshot of raw 32-bit words: I in bits 0–9, −Q in bits 10–19 |

The serial command handler stays compiled (reachable through
`cyd_serial_command`) so esp-sdr's protocol code builds unchanged; the linker
drops it.

## Main loop

Each pass:

1. Read the touch panel and update the gesture state.
2. Poll the BOOT key.
3. Retune if the target frequency has settled (120 ms after the last change,
   or every 300 ms while dragging).
4. Unless paused: wait for the display DMA to finish, capture, compute the
   spectrum, update the scale, traces and waterfall. In SWEEP mode, take as
   many 40 MHz steps as fit in about 60 ms.
5. Draw the frame.
6. Save settings 3 s after the last change.

## DSP

Everything per frame is integer arithmetic (the C5 has no FPU).

* Remove the DC mean, apply a Q15 Hann window, scale the 10-bit samples to
  full 16-bit range (`(x * w) >> 9`, as esp-sdr's own spectrum code does).
* 1024-point complex FFT with esp-dsp's `dsps_fft2r_sc16` (it halves the data
  at every stage, so the output is divided by N), then bit reversal.
* Sum `re² + im²` over all FFTs of the snapshot (15 at 16,380 samples) in
  64-bit bins, and notch the five bins around DC.
* Each of the 320 screen columns takes the strongest of its 3–4 bins.
* Levels are quarter-dB integers: `40·log10(p)` from the bit length plus a
  256-entry log2 table, minus 337 (a full-scale tone after the 1/N FFT), which
  gives dBFS.
* Noise floor: the lower quartile of the middle half of the columns (the
  analog filter rolls off the edges of an 80 MHz span), smoothed. The scale's
  bottom sits 10 dB below it, plus the user's reference offset.
* Waterfall rows average linear power over 1, 3 or 8 frames (WF speed) and
  store half-dB level codes, not colours, so changing the reference recolours
  the whole history.

## Panning and zooming

The view (left edge and width in kHz) follows the *target* frequency, so the
axis, channel markers and marker move with the finger at once. The data is
drawn shifted by `(target − tuned) × 320 / span` columns until the radio
retunes. On a retune the waterfall rows, peak trace and current spectrum
slide by the same number of columns instead of being cleared, so the history
stays lined up while you pan. Span, band and gain changes clear it.

## Display

`cyd_display.c` drives the ST7789 with everything (commands and pixel data)
queued on the SPI master. DC comes from each transaction's user field, set
with an IRAM-safe register write in the pre-transfer callback. The frame is
rendered row by row into two 16-row strips that ping-pong: the CPU fills one
while DMA sends the other.

The status bar, axis and toolbar are drawn only when their content changes:
a hash of the text and rectangles over each band is compared with the last
frame's. The spectrum and waterfall are drawn every frame.

The bus is shared with the touch controller and the SD card, so both wait for
the display queue to drain (`lcd_wait_idle()`), and so does every capture and
every NVS write (the SPI interrupt must not run while the flash cache is off).

## UI model

Each frame rebuilds three lists: text items, rectangles and hit targets.
Rendering draws the base layer (status, spectrum, axis, waterfall, toolbar),
then the rectangles, then the text. Overlays (popups, preset list, keypad,
help) are just more rectangles, text and hit targets on top. Touch hits are
resolved against the latest frame's targets, topmost first.

Gestures: a press must be seen on two polls in a row to start, and a release
on two polls to end (resistive panels flicker at the edges of a touch). A
move of 7 px picks the gesture by direction and by where the press started:
horizontal = pan, vertical on the spectrum = reference level, vertical on the
waterfall = zoom (every 28 px is one step). A press that doesn't move is a tap,
or a long press after 650 ms.

## Plugins (`cyd_plugin.h`)

A plugin is a `plugin_t`: a name, a frame time and hooks. Opening one from
LIST → TOOLS hands it the radio and every row below the status bar.

| Hook | Called |
| --- | --- |
| `start()`, `stop()` | on entering and leaving (buffers may stay allocated) |
| `plan(&c)` | before every capture: LO, rate code, analog filter, samples |
| `process(w, &c, t_end_us)` | with the snapshot (NULL if it failed) and the time right after it |
| `build()` | each frame: text, rectangles, buttons and hit targets via `ui_*()` |
| `render_row(y, row)` | each frame, for rows 26–239: the pixels under the text |
| `tap(id, x, y)` | a tap on one of its hit targets |

The main loop calls `plan`, tunes (only when the LO changed) and sets the
filter (only when it changed), captures and calls `process`, repeating until
`frame_us` has passed, then draws. The host keeps the status bar (**< BACK**,
name, frame rate, PAUSED, messages) and BOOT. It also exports its Welch
spectrum (`cyd_spectrum_power`), the integer dB function, the colour set and
the waterfall palette. On the way back the spectrum view retunes, restores
its filter and starts a fresh view.

To add one: write `plug_<name>.c` with a `const plugin_t`, declare it in
`cyd_plugin.h`, add it to `plugins[]` in `cyd_app.c` and to the sources in
`main/CMakeLists.txt`. The plugins are described in
[fpv-video.md](fpv-video.md) and [radar.md](radar.md).

## USB commands and the evidence log

The main loop polls the USB serial/JTAG receive FIFO directly (no driver: the
console keeps its own output path). A line from the PC is a command: `shot`,
`shotsd`, `ls`, `get`, `tap x y`, `log`, `logclear`, `info`; replies are
`CYD-` lines (hex for binary data, CRC-32 for files). `tools/cyd_usb.py` is
the PC side.

`ui_log_append(file, line)` buffers lines (4 KB in PSRAM) and appends them to
the `log` partition (2 MB at 0x410000) every 5 s, erasing each 4 KB sector
just before its first write; at boot the end is found as the first erased
sector. `logclear` erases the used sectors.

## Memory

Static RAM ends at about `0x4081D900`, below the RF dump bank at `0x40820000`.
At run time about 44 KB of internal heap stays free. In PSRAM: the app state
(about 20 KB), the waterfall (320 × 88 bytes) and the FPV plugin's state and
picture (about 45 KB). In internal RAM: the two DMA strips (2 × 10 KB) and the
FFT buffers. `sdr_scratch()` gives 64 KB of scratch in the lower half of the
reserved RF dump bank (0x40820000), valid between captures only; the FPV
plugin keeps its demodulated samples there.

## Bluetooth next to the receiver (0.4.0)

ESP-SDR's `prepare_rx()` puts the PHY in a forced receive test mode once per
tune (`phy_pbus_workmode`, transmitter forced off, forced gain) and leaves it
there. With the NimBLE controller running as well, the board's advertising
was heard only in gaps (12 reports in 15 s), and connection attempts mostly
failed to establish. A link did sometimes come up with the SDR capturing (no
capture errors, floor unchanged), but whether the receiver's channel and mode
survive Bluetooth's radio use was not checked, so the design avoids it:

* **Link windows.** The main loop stops capturing, calls `sdr_release()`
  (`phy_pbus_clear_reg()`, unforced gain, `rx_ready = false`), and lets
  Bluetooth advertise. The board disconnects at the end of the window; the next
  capture runs `prepare_rx()` again (retune and gain, 31 ms at 5 GHz).
* Outside windows the board neither advertises nor accepts a connection: a
  connection that completes late is terminated at once.
* Advertising is retried every 100 ms within a window (it fails with 519
  while the controller winds down an earlier half-made connection), and so
  is a hit indication that fails to start.
* During a window Wi-Fi promiscuous mode is off too; ESP-SDR turns it on for
  its receiver, and it otherwise keeps winning the radio from Bluetooth.
* The controller takes its message buffers (mbufs) from the internal heap as
  it needs them. With 8 KB of internal heap free they sometimes failed: the
  phone saw status 17 (insufficient resources) on writes and subscriptions,
  or no answer to service discovery, in about a third of the windows.
  `CONFIG_SPIRAM_MALLOC_ALWAYSINTERNAL=512` (was 16384) sends library
  allocations over 512 bytes to PSRAM and leaves about 25 KB internal heap;
  after that 15 windows out of 15 worked.
* Memory: NimBLE host allocations in PSRAM
  (`CONFIG_BT_NIMBLE_MEM_ALLOC_MODE_EXTERNAL`), controller code in flash
  (`CONFIG_BT_CTRL_RUN_IN_FLASH_ONLY`), peripheral role only. Internal RAM
  ends at 0x4081fe90, about 400 bytes under the RF dump bank.
