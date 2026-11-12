#pragma once
/* RockBase NM-CYD-C5 (ESP32-C5-WROOM-1-N16R8, 2.8" 240x320 ST7789, XPT2046
 * resistive touch). Pins from the board schematic SCH_NM-CYD-C5-v1.0
 * (github.com/Yverr0y/NM-CYD-C5). Display, touch and SD card share SPI2 on
 * the IO MUX pins (SCK 6, MOSI 7, MISO 2). */

#define CYD_SPI_SCK   6
#define CYD_SPI_MOSI  7
#define CYD_SPI_MISO  2

#define CYD_LCD_CS    23
#define CYD_LCD_DC    24  /* TFT_RS */
#define CYD_LCD_BL    25  /* backlight MOSFET, active high */
/* TFT_RST is wired to the chip's EN/RST line: no GPIO, use SWRESET. */

#define CYD_TOUCH_CS  1
#define CYD_TOUCH_IRQ 3   /* XPT2046 PENIRQ, low while touched (10k pull-up) */

#define CYD_SD_CS     10

#define CYD_RGB_LED   27  /* WS2812 */
#define CYD_SPEAKER   26  /* SC8002B amplifier input */
#define CYD_BOOT_BTN  28  /* BOOT button, active low, free to read after reset */

/* Landscape 320x240. MADCTL MX|MV (0x60) or MY|MV (0xA0) depending on which
 * way up the board is held; the menu flips it. RGB order, no inversion
 * (RockBase's TFT_eSPI setup: ST7789_DRIVER, TFT_INVERSION_OFF). */
#define LCD_WIDTH     320
#define LCD_HEIGHT    240
#define LCD_MADCTL_A  0x60
#define LCD_MADCTL_B  0xA0

/* SPI clock for the panel. The RockBase demos use 20 MHz; the bus is on the
 * IO MUX pins, so 40 MHz is safe and 80 MHz may work. */
#ifndef CYD_LCD_SPI_MHZ
#define CYD_LCD_SPI_MHZ 40
#endif
