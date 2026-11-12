/* XPT2046 resistive touch controller (CS 1, PENIRQ 3), 2 MHz on SPI2. */
#include "cyd_touch.h"

#include <stdint.h>
#include <stdlib.h>
#include "cyd_board.h"
#include "cyd_display.h"
#include "driver/gpio.h"
#include "driver/spi_master.h"

#define Z_THRESHOLD 350 /* pressure: z1 + 4095 - z2 */
#define SAMPLES     7

static spi_device_handle_t tp;
static touch_cal_t cal = {
    /* Placeholder until calibrated: maps the raw range roughly onto the
     * screen so the calibration targets can still be reached. */
    .a = 320.0f / 4096.0f, .b = 0, .c = 0, .d = 0, .e = 240.0f / 4096.0f, .f = 0,
};
static bool flipped;

void touch_init(void) {
    gpio_config_t in = {
        .pin_bit_mask = 1ull << CYD_TOUCH_IRQ,
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,
    };
    gpio_config(&in);
    spi_device_interface_config_t dev = {
        .clock_speed_hz = 2 * 1000 * 1000,
        .mode = 0,
        .spics_io_num = CYD_TOUCH_CS,
        .queue_size = 1,
    };
    ESP_ERROR_CHECK(spi_bus_add_device(SPI2_HOST, &dev, &tp));
}

static int xfer(uint8_t cmd) {
    spi_transaction_t t = {
        .length = 24,
        .flags = SPI_TRANS_USE_TXDATA | SPI_TRANS_USE_RXDATA,
        .tx_data = {cmd, 0, 0},
    };
    spi_device_polling_transmit(tp, &t);
    return ((t.rx_data[1] << 8) | t.rx_data[2]) >> 3;
}

static int cmp_int(const void *a, const void *b) {
    return *(const int *)a - *(const int *)b;
}

/* Median-ish: average the middle three of SAMPLES sorted readings. */
static int filtered(uint8_t cmd) {
    int v[SAMPLES];
    xfer(cmd); /* first conversion after switching axes settles poorly */
    for (int i = 0; i < SAMPLES; i++) v[i] = xfer(cmd);
    qsort(v, SAMPLES, sizeof(int), cmp_int);
    return (v[SAMPLES / 2 - 1] + v[SAMPLES / 2] + v[SAMPLES / 2 + 1]) / 3;
}

bool touch_raw(int *rx, int *ry) {
    /* PENIRQ high: nothing pressed. Trusted only once it has been seen low,
     * so a board without the IRQ line still works (pressure check below). */
    static bool irq_seen;
    if (!gpio_get_level(CYD_TOUCH_IRQ))
        irq_seen = true;
    else if (irq_seen)
        return false;
    lcd_wait_idle();
    /* 0xB1/0xC1/0xD1/0x91: differential, 12 bit, ADC kept on between
     * samples; the final 0xD0 powers down and re-enables PENIRQ. */
    int z1 = xfer(0xb1), z2 = xfer(0xc1);
    int z = z1 + 4095 - z2;
    bool touched = false;
    if (z >= Z_THRESHOLD) {
        *rx = filtered(0xd1);
        *ry = filtered(0x91);
        touched = true;
        /* Lifted during the conversion? Then the readings are junk. */
        z1 = xfer(0xb1);
        z2 = xfer(0xc1);
        if (z1 + 4095 - z2 < Z_THRESHOLD) touched = false;
    }
    xfer(0xd0);
    return touched;
}

void touch_set_cal(const touch_cal_t *c) {
    cal = *c;
}

void touch_set_flipped(bool f) {
    flipped = f;
}

bool touch_solve_cal(const int sx[3], const int sy[3], const int rx[3], const int ry[3], touch_cal_t *out) {
    /* | rx0 ry0 1 |   |a|   |sx0|
     * | rx1 ry1 1 | * |b| = |sx1|   (Cramer's rule, same matrix for y)
     * | rx2 ry2 1 |   |c|   |sx2| */
    float x0 = rx[0], y0 = ry[0], x1 = rx[1], y1 = ry[1], x2 = rx[2], y2 = ry[2];
    float det = x0 * (y1 - y2) - y0 * (x1 - x2) + (x1 * y2 - x2 * y1);
    if (det > -1000.0f && det < 1000.0f) return false;
    const int *s[2] = {sx, sy};
    float r[2][3];
    for (int k = 0; k < 2; k++) {
        float s0 = s[k][0], s1 = s[k][1], s2 = s[k][2];
        r[k][0] = (s0 * (y1 - y2) - y0 * (s1 - s2) + (s1 * y2 - s2 * y1)) / det;
        r[k][1] = (x0 * (s1 - s2) - s0 * (x1 - x2) + (x1 * s2 - x2 * s1)) / det;
        r[k][2] = (x0 * (y1 * s2 - y2 * s1) - y0 * (x1 * s2 - x2 * s1) + s0 * (x1 * y2 - x2 * y1)) / det;
    }
    *out = (touch_cal_t){r[0][0], r[0][1], r[0][2], r[1][0], r[1][1], r[1][2]};
    return true;
}

bool touch_read(int *x, int *y) {
    int rx, ry;
    if (!touch_raw(&rx, &ry)) return false;
    int sx = (int)(cal.a * rx + cal.b * ry + cal.c);
    int sy = (int)(cal.d * rx + cal.e * ry + cal.f);
    if (flipped) {
        sx = LCD_WIDTH - 1 - sx;
        sy = LCD_HEIGHT - 1 - sy;
    }
    *x = sx < 0 ? 0 : sx >= LCD_WIDTH ? LCD_WIDTH - 1 : sx;
    *y = sy < 0 ? 0 : sy >= LCD_HEIGHT ? LCD_HEIGHT - 1 : sy;
    return true;
}
