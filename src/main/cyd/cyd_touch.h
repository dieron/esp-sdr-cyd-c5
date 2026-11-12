#pragma once
#include <stdbool.h>

/* XPT2046 resistive touch on the shared SPI2 bus. Call after lcd_init(). */
void touch_init(void);

/* Raw 12-bit readings, filtered. Returns false when not pressed. Waits for
 * the display queue to drain first (the bus is shared). */
bool touch_raw(int *rx, int *ry);

/* Calibration: screen = a*rx + b*ry + c (x), d*rx + e*ry + f (y), in the
 * unflipped landscape frame. */
typedef struct {
    float a, b, c, d, e, f;
} touch_cal_t;

void touch_set_cal(const touch_cal_t *cal);
void touch_set_flipped(bool flipped);
/* Solve a calibration from three screen points and their raw readings.
 * Returns false if the points are degenerate. */
bool touch_solve_cal(const int sx[3], const int sy[3], const int rx[3], const int ry[3], touch_cal_t *out);

/* Calibrated screen position (landscape, current orientation). */
bool touch_read(int *x, int *y);
