# NM-CYD-C5 hardware notes

The RockBase NM-CYD-C5 is a "Cheap Yellow Display" built around the ESP32-C5.
Board files (schematic, case, demos):
[github.com/Yverr0y/NM-CYD-C5](https://github.com/Yverr0y/NM-CYD-C5); wiki:
[wiki.rockbaseiot.com](https://wiki.rockbaseiot.com/docs/products/nm-cyd-c5/).

## The unit this was developed on

esptool reports: ESP32-C5HR8 (revision v1.0), Wi-Fi 6 dual-band, BT 5 LE,
802.15.4, single core + LP core, 240 MHz, embedded 8 MB PSRAM, 48 MHz crystal,
16 MB external flash. The native USB port enumerates as USB-Serial/JTAG
(VID 303A, PID 1001).

## Pins

From the schematic `SCH_NM-CYD-C5-v1.0` (2026-03-18):

| Function | GPIO | Notes |
| --- | --- | --- |
| SPI SCK | 6 | shared by display, touch and SD card; IO MUX pin of SPI2 |
| SPI MOSI | 7 | IO MUX |
| SPI MISO | 2 | IO MUX; only touch and SD card drive it |
| LCD CS | 23 | |
| LCD DC (RS) | 24 | |
| LCD backlight | 25 | through a MOSFET, active high; PWM works |
| LCD reset | — | tied to the chip's EN/RST: send SWRESET instead |
| Touch CS | 1 | XPT2046 |
| Touch IRQ | 3 | PENIRQ, low while pressed, 10 kΩ pull-up. Some listings say "not connected"; the schematic connects it. The firmware also works without it. |
| SD card CS | 10 | |
| BOOT key | 28 | active low, external pull-up; a normal input once the chip is running |
| WS2812 LED | 27 | unused |
| Speaker | 26 | SC8002B amplifier input; held low so it stays quiet |
| I2C (CN1, AHT20) | 8 SCL, 9 SDA | 4.7 kΩ pull-ups on board; unused |
| LP UART (GPS, P5) | 4 RX, 5 TX | unused |
| UART0 (CH340 port) | 11 TX, 12 RX | the second USB-C port |
| USB D−/D+ | 13 / 14 | native USB |

## Display

ST7789, 240×320 native portrait, used in landscape: MADCTL `0x60` (MX|MV) or
`0xA0` (MY|MV) for the other way up (MENU → FLIP SCREEN). RGB order, display
inversion off, no RAM offset. The init sequence (porch, VCOM, power, gamma)
is RockBase's, from their MicroPython `tft_config.py`. Their demos clock the
bus at 20 MHz; this firmware uses 40 MHz, which works on the development unit.

## Touch

XPT2046 resistive controller at 2 MHz, differential mode, 12 bits. A press
counts when the pressure estimate `z1 + 4095 - z2` is at least 350. X and Y are
each the mean of the middle three of seven readings. The raw axes don't line
up with the screen, so the firmware calibrates an affine map (three points
plus a check point) on first start.

## Radio facts that shape the firmware

* **Capture memory:** the RF dump writes into SRAM at `0x40830000` and the modem
  takes ownership of the whole 128 KB bank `0x40820000–0x40840000` while it
  runs. Static code and data must end below `0x40820000` (the linker asserts
  this), which leaves the app short of internal RAM. The waterfall and the UI
  state therefore live in PSRAM.
* **No FPU, one core:** floating-point maths is emulated in software, so the
  spectrum is computed with 16-bit fixed-point FFTs, and display transfers use
  DMA so they overlap the CPU's work.
* **Tuning:** the C5 programs every frequency with `phy_set_chanfreq(MHz)`;
  ESP-SDR accepts 100–6000 MHz. Measured reception (ESP-SDR, Oct 2026): 2200,
  2300–2650 and 5180–5800 MHz yes; 1850–2100 and 2750+ MHz no.
* **Rates:** dump-clock codes 0–5 give 80, 40, 20, 10, 8 and 4 MS/s.
* **Analog filter:** about 11–48 MHz, in two PHY modes (narrow ≤ 23 MHz, wide
  above). Changing mode reruns the channel calibration.
