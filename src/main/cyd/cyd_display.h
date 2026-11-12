#pragma once
#include <stdbool.h>
#include <stdint.h>
#include "cyd_board.h"

/* Rows per strip handed to the renderer. Two strips ping-pong: the CPU fills
 * one while DMA sends the other. */
#define LCD_STRIP_ROWS 16

/* Pixels are RGB565 already byte-swapped for the wire. */
static inline uint16_t lcd_rgb(uint8_t r, uint8_t g, uint8_t b) {
    uint16_t c = (uint16_t)(((r & 0xf8) << 8) | ((g & 0xfc) << 3) | (b >> 3));
    return (uint16_t)((c >> 8) | (c << 8));
}

/* Brings up SPI2 (shared with touch and SD card), the panel and the
 * backlight. flipped selects the 180-degree landscape orientation. */
void lcd_init(bool flipped);
void lcd_set_flipped(bool flipped);
/* 0..100 % */
void lcd_backlight(int percent);

/* Render `rows` full-width rows from y0 with `render` (one row of LCD_WIDTH
 * pixels per call) and queue them for DMA. Returns once the last strip is
 * queued; call lcd_wait_idle() before another device uses the bus. */
typedef void (*lcd_row_renderer_t)(int y, uint16_t *row, void *ctx);
void lcd_draw_rows(int y0, int rows, lcd_row_renderer_t render, void *ctx);
void lcd_wait_idle(void);
void lcd_fill(uint16_t color);
