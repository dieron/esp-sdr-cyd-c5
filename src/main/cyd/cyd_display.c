/* ST7789 driver for the NM-CYD-C5. Everything, commands included, goes
 * through the SPI master queue, so a strip can be rendered while the previous
 * one is still on the wire (the C5 has a single core). DC is set from each
 * transaction's user field in the pre-transfer callback. */
#include "cyd_display.h"

#include <string.h>
#include "driver/gpio.h"
#include "driver/ledc.h"
#include "driver/spi_master.h"
#include "hal/gpio_ll.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

static const char *TAG = "cyd";

#define QUEUE 12 /* transactions in flight: 4 per window + data strips */

static spi_device_handle_t lcd;
static spi_transaction_t pool[QUEUE];
static uint32_t queued, done;
static uint16_t *strip[2];
static uint32_t strip_seq[2];
static int strip_next;

static void IRAM_ATTR pre_cb(spi_transaction_t *t) {
    gpio_ll_set_level(&GPIO, CYD_LCD_DC, (uint32_t)(intptr_t)t->user); /* IRAM-safe */
}

static void wait_one(void) {
    spi_transaction_t *r;
    ESP_ERROR_CHECK(spi_device_get_trans_result(lcd, &r, portMAX_DELAY));
    done++;
}

static spi_transaction_t *next_slot(void) {
    while (queued - done >= QUEUE) wait_one();
    spi_transaction_t *t = &pool[queued % QUEUE];
    memset(t, 0, sizeof(*t));
    return t;
}

static void submit(spi_transaction_t *t) {
    ESP_ERROR_CHECK(spi_device_queue_trans(lcd, t, portMAX_DELAY));
    queued++;
}

/* Command byte plus up to 4 parameter bytes, without a buffer. */
static void cmd_small(uint8_t cmd, const uint8_t *data, int len) {
    spi_transaction_t *t = next_slot();
    t->length = 8;
    t->flags = SPI_TRANS_USE_TXDATA;
    t->tx_data[0] = cmd;
    t->user = (void *)0;
    submit(t);
    if (len <= 0) return;
    t = next_slot();
    t->length = len * 8;
    t->flags = SPI_TRANS_USE_TXDATA;
    memcpy(t->tx_data, data, len);
    t->user = (void *)1;
    submit(t);
}

/* Longer parameter lists (init only): polling, with the queue drained. */
static void cmd_long(uint8_t cmd, const uint8_t *data, int len) {
    lcd_wait_idle();
    gpio_set_level(CYD_LCD_DC, 0);
    spi_transaction_t t = {.length = 8, .flags = SPI_TRANS_USE_TXDATA, .tx_data = {cmd}, .user = (void *)0};
    ESP_ERROR_CHECK(spi_device_polling_transmit(lcd, &t));
    if (len <= 0) return;
    spi_transaction_t d = {.length = len * 8, .tx_buffer = data, .user = (void *)1};
    ESP_ERROR_CHECK(spi_device_polling_transmit(lcd, &d));
}

void lcd_wait_idle(void) {
    while (done < queued) wait_one();
}

static void window(int x0, int y0, int x1, int y1) {
    uint8_t col[4] = {x0 >> 8, x0 & 255, x1 >> 8, x1 & 255};
    uint8_t row[4] = {y0 >> 8, y0 & 255, y1 >> 8, y1 & 255};
    cmd_small(0x2a, col, 4); /* CASET */
    cmd_small(0x2b, row, 4); /* RASET */
    cmd_small(0x2c, NULL, 0); /* RAMWR */
}

void lcd_set_flipped(bool flipped) {
    uint8_t m = flipped ? LCD_MADCTL_B : LCD_MADCTL_A;
    cmd_small(0x36, &m, 1);
}

void lcd_backlight(int percent) {
    if (percent < 5) percent = 5;
    if (percent > 100) percent = 100;
    ledc_set_duty(LEDC_LOW_SPEED_MODE, LEDC_CHANNEL_0, (uint32_t)(1023 * percent / 100));
    ledc_update_duty(LEDC_LOW_SPEED_MODE, LEDC_CHANNEL_0);
}

void lcd_init(bool flipped) {
    /* Keep the other devices on the shared bus deselected. */
    gpio_config_t out = {
        .pin_bit_mask = (1ull << CYD_LCD_DC) | (1ull << CYD_SD_CS) | (1ull << CYD_TOUCH_CS),
        .mode = GPIO_MODE_OUTPUT,
    };
    ESP_ERROR_CHECK(gpio_config(&out));
    gpio_set_level(CYD_SD_CS, 1);
    gpio_set_level(CYD_TOUCH_CS, 1);

    ledc_timer_config_t tc = {
        .speed_mode = LEDC_LOW_SPEED_MODE,
        .duty_resolution = LEDC_TIMER_10_BIT,
        .timer_num = LEDC_TIMER_0,
        .freq_hz = 5000,
        .clk_cfg = LEDC_AUTO_CLK,
    };
    ESP_ERROR_CHECK(ledc_timer_config(&tc));
    ledc_channel_config_t cc = {
        .gpio_num = CYD_LCD_BL,
        .speed_mode = LEDC_LOW_SPEED_MODE,
        .channel = LEDC_CHANNEL_0,
        .timer_sel = LEDC_TIMER_0,
        .duty = 0, /* dark until the first picture is up */
    };
    ESP_ERROR_CHECK(ledc_channel_config(&cc));

    spi_bus_config_t bus = {
        .mosi_io_num = CYD_SPI_MOSI,
        .miso_io_num = CYD_SPI_MISO,
        .sclk_io_num = CYD_SPI_SCK,
        .quadwp_io_num = -1,
        .quadhd_io_num = -1,
        .max_transfer_sz = LCD_WIDTH * LCD_STRIP_ROWS * 2,
    };
    ESP_ERROR_CHECK(spi_bus_initialize(SPI2_HOST, &bus, SPI_DMA_CH_AUTO));
    spi_device_interface_config_t dev = {
        .clock_speed_hz = CYD_LCD_SPI_MHZ * 1000 * 1000,
        .mode = 0,
        .spics_io_num = CYD_LCD_CS,
        .queue_size = QUEUE,
        .pre_cb = pre_cb,
    };
    ESP_ERROR_CHECK(spi_bus_add_device(SPI2_HOST, &dev, &lcd));
    for (int i = 0; i < 2; i++) {
        strip[i] = heap_caps_malloc(LCD_WIDTH * LCD_STRIP_ROWS * 2, MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL);
        assert(strip[i]);
    }

    cmd_long(0x01, NULL, 0); /* SWRESET: RST is tied to the chip reset, but be sure */
    vTaskDelay(pdMS_TO_TICKS(150));
    cmd_long(0x11, NULL, 0); /* SLPOUT */
    vTaskDelay(pdMS_TO_TICKS(120));
    /* RockBase's MicroPython init for this panel (tft_config.py). */
    cmd_long(0x3a, (const uint8_t[]){0x55}, 1); /* 16 bpp */
    cmd_long(0xb2, (const uint8_t[]){0x0c, 0x0c, 0x00, 0x33, 0x33}, 5);
    cmd_long(0xb7, (const uint8_t[]){0x35}, 1);
    cmd_long(0xbb, (const uint8_t[]){0x28}, 1);
    cmd_long(0xc0, (const uint8_t[]){0x0c}, 1);
    cmd_long(0xc2, (const uint8_t[]){0x01, 0xff}, 2);
    cmd_long(0xc3, (const uint8_t[]){0x10}, 1);
    cmd_long(0xc4, (const uint8_t[]){0x20}, 1);
    cmd_long(0xc6, (const uint8_t[]){0x0f}, 1);
    cmd_long(0xd0, (const uint8_t[]){0xa4, 0xa1}, 2);
    cmd_long(0xe0, (const uint8_t[]){0xd0, 0x00, 0x02, 0x07, 0x0a, 0x28, 0x32, 0x44, 0x42, 0x06, 0x0e, 0x12, 0x14, 0x17},
             14);
    cmd_long(0xe1, (const uint8_t[]){0xd0, 0x00, 0x02, 0x07, 0x0a, 0x28, 0x31, 0x54, 0x47, 0x0e, 0x1c, 0x17, 0x1b, 0x1e},
             14);
    cmd_long(0x20, NULL, 0); /* INVOFF */
    cmd_long(0x13, NULL, 0); /* NORON */
    lcd_set_flipped(flipped);
    lcd_fill(0);
    cmd_small(0x29, NULL, 0); /* DISPON */
    lcd_wait_idle();
    ESP_LOGI(TAG, "LCD SPI at %d MHz", CYD_LCD_SPI_MHZ);
}

void lcd_draw_rows(int y0, int rows, lcd_row_renderer_t render, void *ctx) {
    if (rows <= 0) return;
    window(0, y0, LCD_WIDTH - 1, y0 + rows - 1);
    while (rows > 0) {
        int n = rows < LCD_STRIP_ROWS ? rows : LCD_STRIP_ROWS;
        int b = strip_next;
        strip_next ^= 1;
        while (done < strip_seq[b]) wait_one(); /* this buffer's last transfer */
        for (int r = 0; r < n; r++) render(y0 + r, strip[b] + r * LCD_WIDTH, ctx);
        spi_transaction_t *t = next_slot();
        t->length = (size_t)n * LCD_WIDTH * 16;
        t->tx_buffer = strip[b];
        t->user = (void *)1;
        submit(t);
        strip_seq[b] = queued;
        y0 += n;
        rows -= n;
    }
}

static void fill_row(int y, uint16_t *row, void *ctx) {
    (void)y;
    uint16_t c = *(const uint16_t *)ctx;
    for (int x = 0; x < LCD_WIDTH; x++) row[x] = c;
}

void lcd_fill(uint16_t color) {
    lcd_draw_rows(0, LCD_HEIGHT, fill_row, &color);
    lcd_wait_idle(); /* color lives on the stack */
}
