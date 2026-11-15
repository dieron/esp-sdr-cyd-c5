#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* Row source for a screenshot: fill `row` (width pixels) for line y with
 * byte-swapped RGB565, as sent to the display. */
typedef void (*sd_row_source_t)(int y, uint16_t *row);

/* Save the screen as /screenshots/esp-sdr_NNN.png on the SD card. Mounts
 * the card on first use, on the display's SPI bus; never formats it. On success writes the file name (e.g.
 * "esp-sdr_007.png") to name_out and returns true. */
bool sd_save_screenshot(int width, int height, sd_row_source_t source, char *name_out, size_t name_len);

/* Append one line (a newline is added) to dir/name on the SD card, creating
 * both if needed. After a failed mount it retries at most every 30 s.
 * Call with the display bus idle (lcd_wait_idle). */
bool sd_append_line(const char *dir, const char *name, const char *line);

/* Mount the card if needed; files are then under /sd. */
bool sd_card_ready(void);
