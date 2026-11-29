/* ESP-SDR on the NM-CYD-C5: a touch-screen spectrum analyzer and waterfall
 * for the 2.4 GHz and 5 GHz bands, using the ESP32-C5's own Wi-Fi receiver.
 *
 * Each frame takes one ESP-SDR snapshot (up to 16380 samples), averages
 * Hann-windowed fixed-point FFTs over it (Welch), draws the spectrum and
 * pushes waterfall rows. The C5 has one core and no FPU, so the per-frame
 * maths is integer only. In SWEEP mode the receiver steps across a whole band
 * in 40 MHz slices and stitches them into one wide view.
 *
 * Touch: drag sideways to tune, drag the spectrum up/down for the reference
 * level, drag the waterfall up/down to zoom, tap for a marker, hold to centre
 * on a frequency, tap the frequency to type one in. */
#include <ctype.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "driver/gpio.h"
#include "driver/ledc.h"
#include "driver/usb_serial_jtag.h"
#include "esp_rom_crc.h"
#include "hal/usb_serial_jtag_ll.h"
#include <dirent.h>
#include <sys/stat.h>
#include "dsps_fft2r.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "nvs.h"

#include "cyd_ble.h"
#include "cyd_display.h"
#include "cyd_font.h"
#include "cyd_net.h"
#include "cyd_plugin.h"
#include "cyd_sd.h"
#include "cyd_touch.h"
#include "fpv_ident.h"
#include "sdr_rx.h"

static const char *TAG = "cyd";


/* ---------- layout (landscape 320x240) ---------- */
#define W        LCD_WIDTH
#define H        LCD_HEIGHT
#define STATUS_H 26
#define SPEC_Y   STATUS_H
#define SPEC_H   84
#define AXIS_Y   (SPEC_Y + SPEC_H)
#define AXIS_H   12
#define WF_Y     (AXIS_Y + AXIS_H)
#define TOOL_H   30
#define TOOL_Y   (H - TOOL_H)
#define WF_H     (TOOL_Y - WF_Y)
#define TOOL_N   6

#define NFFT          1024
#define SAMPLES       SDR_MAX_SAMPLES
#define SWEEP_SAMPLES 4096   /* 4 FFTs per sweep step */
#define SWEEP_STEP    40     /* MHz of each 80 MS/s capture used: the flat middle of the analog filter */
#define SWEEP_FRAME_US 60000 /* sweep steps per drawn frame: until this much time has passed */
#define FLOOR_BELOW_Q4 40    /* noise floor sits 10 dB above the bottom */
#define DB_OFFSET_Q4   337   /* 40*log10(16384): a full-scale tone after the 1/N FFT */
#define TUNE_SETTLE_MS 120
#define TUNE_EVERY_MS  300
#define LONG_PRESS_MS  650
#define DRAG_START_PX  7
#define ZOOM_STEP_PX   28
#define SAVE_DELAY_MS  3000

/* Levels are int16 quarter-dB (q4) throughout. */

typedef struct {
    unsigned code, msps, bw_mhz;
} span_t;
/* Analog filter per span: wide open (mode 1, ~48 MHz) for 80 and 40 MS/s,
 * then about the sample rate, down to the narrowest 11 MHz. */
static const span_t spans[] = {
    {SDR_RATE_80M, 80, 0}, {SDR_RATE_40M, 40, 0}, {SDR_RATE_20M, 20, 20},
    {SDR_RATE_10M, 10, 11}, {SDR_RATE_8M, 8, 11},  {SDR_RATE_4M, 4, 11},
};
#define SPAN_COUNT 6
#define SPAN_SWEEP SPAN_COUNT /* span index of the band sweep */

typedef struct {
    const char *name;
    unsigned def_mhz;
    unsigned sweep_lo, sweep_hi;   /* SWEEP view */
    unsigned tested_lo, tested_hi; /* reception confirmed by ESP-SDR's tone tests (Oct 2026) */
} band_t;
static const band_t bands[] = {
    {"2.4G", 2442, 2200, 2720, 2200, 2700},
    {"5G", 5210, 5140, 5940, 5150, 5850},
};
#define BAND_SPLIT_MHZ 4000 /* below: 2.4 GHz band, above: 5 GHz band */
#define FREQ_MIN 100
#define FREQ_MAX 6000

typedef struct {
    unsigned mhz;
    int span;         /* index into spans[] or SPAN_SWEEP */
    const char *name; /* <= 11 characters */
    const char *note; /* <= 16 characters */
    int group;        /* 0 = 2.4 GHz, 1 = 5 GHz, 2 = cellular and other */
} preset_t;
static const preset_t presets[] = {
    {2442, 0, "ISM 2.4 GHZ", "WHOLE BAND", 0},
    {2450, SPAN_SWEEP, "SWEEP 2.4", "2200-2720 MHZ", 0},
    {2412, 1, "WIFI CH 1", "", 0},
    {2437, 1, "WIFI CH 6", "", 0},
    {2462, 1, "WIFI CH 11", "", 0},
    {2472, 1, "WIFI CH 13", "EU, JAPAN", 0},
    {2484, 2, "WIFI CH 14", "JAPAN, 11B ONLY", 0},
    {2402, 3, "BLE ADV 37", "ADVERTISING", 0},
    {2426, 3, "BLE ADV 38", "ADVERTISING", 0},
    {2480, 3, "BLE ADV 39", "ADVERTISING", 0},
    {2425, 3, "ZIGBEE 15", "SMART HOME", 0},
    {2450, 3, "ZIGBEE 20", "SMART HOME", 0},
    {2475, 3, "ZIGBEE 25", "SMART HOME", 0},
    {2455, 0, "MICROWAVE", "OVEN, 2450 MHZ", 0},
    {2405, 3, "QO-100 UP", "HAM SAT UPLINK", 0},
    {2332, 1, "SIRIUSXM", "SAT RADIO, US", 0},
    {2492, 2, "GLOBALSTAR", "SAT PHONE DL", 0},

    {5500, SPAN_SWEEP, "SWEEP 5 GHZ", "5140-5940 MHZ", 1},
    {5210, 0, "UNII-1", "CH 36-48", 1},
    {5290, 0, "UNII-2A", "CH 52-64, DFS", 1},
    {5530, 0, "UNII-2C LOW", "CH 100-116, DFS", 1},
    {5610, 0, "UNII-2C MID", "CH 116-132, DFS", 1},
    {5690, 0, "UNII-2C HI", "CH 132-144, DFS", 1},
    {5775, 0, "UNII-3", "CH 149-165", 1},
    {5875, 0, "UNII-4", "CH 169-177", 1},
    {5630, 1, "TDWR RADAR", "AIRPORT WX, US", 1},
    {5700, 0, "FPV R1-R3", "5658-5732 VIDEO", 1},
    {5790, 0, "FPV R4-R5", "5769-5806 VIDEO", 1},
    {5880, 0, "FPV R6-R8", "5843-5917 VIDEO", 1},
    {5915, 2, "C-V2X", "CAR RADIO, 5.9", 1},

    {2350, 0, "LTE B40", "TDD, ASIA", 2},
    {2355, 2, "WCS B30", "2350-2360, US", 2},
    {2540, 0, "5G N41 LOW", "TDD 2496-2580 US", 2},
    {2620, 0, "5G N41 HIGH", "TDD 2580-2690 US", 2},
    {2535, 0, "LTE B7 UL", "PHONES TX, EU", 2},
    {2655, 0, "LTE B7 DL", "2620-2690, EU", 2},
    {2250, 0, "S-BAND", "SPACE DL 2200+", 2},
    {2140, 0, "LTE B1 DL", "UNTESTED ON C5", 2},
};
#define PRESET_COUNT (int)(sizeof(presets) / sizeof(presets[0]))
static const char *group_names[] = {"2.4 GHZ", "5 GHZ", "CELL+MORE", "TOOLS"};
#define GROUPS 4
#define GROUP_TOOLS 3

static const plugin_t *const plugins[] = {&plugin_fpv, &plugin_radar, &plugin_wifi, &plugin_watch,
                                           &plugin_survey};
#define PLUGIN_COUNT (int)(sizeof(plugins) / sizeof(plugins[0]))

static const unsigned range_choices[] = {40, 65, 90};
static const unsigned wf_avg_choices[] = {1, 3, 8};
static const char *wf_speed_names[] = {"FAST", "MED", "SLOW"};
static const unsigned bright_choices[] = {30, 55, 80, 100};

/* ---------- settings (NVS) ---------- */
#define CFG_MAGIC 0x43594431u /* "CYD1" */
typedef struct {
    uint32_t magic;
    uint16_t freq[2];  /* last frequency per band */
    uint8_t band, span, agc, gain, peak, range, wf_speed, flipped, bright, cal_ok;
    int16_t ref_offset;
    touch_cal_t cal;
} settings_t;

/* ---------- UI primitives ---------- */
typedef struct {
    int16_t x, y;
    uint8_t scale;
    uint16_t color;
    char s[48];
} text_t;
typedef struct {
    int16_t x0, y0, x1, y1;
    uint16_t fill, border;
    bool has_border;
} rect_t;

typedef enum { OV_NONE, OV_POPUP, OV_LIST, OV_KEYPAD, OV_HELP } overlay_t;
typedef enum { POP_SPAN, POP_GAIN, POP_MENU } popup_kind_t;
typedef enum { G_IDLE, G_PENDING, G_PAN, G_REF, G_ZOOM, G_BUTTON, G_LIST_DRAG, G_HELD } gmode_t;

#define POP_MAX 12
typedef struct {
    popup_kind_t kind;
    int n, cols, bw, bh, scale;
    int x0, y0; /* top-left of the first button */
    char label[POP_MAX][14];
    int value[POP_MAX];
    int sel;
    const char *title;
} popup_t;

/* Hit targets of the current frame: button rectangles with an id. */
typedef struct {
    int16_t x0, y0, x1, y1;
    int id;
} hit_t;
enum {
    HIT_NONE = 0,
    HIT_TOOL = 100,    /* + toolbar index */
    HIT_POP = 200,     /* + popup item */
    HIT_KEY = 300,     /* + keypad key */
    HIT_LIST = 400,    /* + preset index */
    HIT_TAB = 500,     /* + preset group */
    HIT_FREQ = 600,    /* status bar: frequency (keypad) */
    HIT_REF = 601,     /* status bar: middle (reset reference level) */
    HIT_RUN = 602,     /* status bar: right (pause) */
    HIT_CLOSE = 603,   /* overlay close */
    HIT_BACK = 604,    /* status bar: leave a plugin */
    HIT_PLOT = 700,    /* spectrum / waterfall */
    HIT_PLUG = 800,    /* + plugin hit id (0..99) */
    HIT_PLUGLIST = 900 /* + plugin index in the TOOLS tab */
};

typedef struct {
    /* radio */
    int band;
    unsigned tuned_mhz, target_mhz;
    unsigned band_freq[2];
    int span;
    bool agc;
    unsigned gain;
    int64_t last_freq_change_ms, last_tune_ms;
    /* sweep */
    int sweep_step, sweep_steps;
    /* view */
    int ref_offset_db;
    int range_idx, wf_speed, bright_idx;
    bool peak_hold, paused, flipped;
    int64_t marker_khz; /* 0 = no marker */
    int32_t floor_acc;  /* q4 * 16 */
    bool floor_valid;
    int bottom_q4, range_q4;
    int16_t col_q4[W], peak_q4[W];
    uint64_t col_p[W];
    int16_t fill_h[W], line_lo[W], line_hi[W], peak_px[W];
    bool col_valid[W];
    /* waterfall: WF_H rows of W level codes (dBFS*2 + 256), ring buffer;
     * 0 = no data */
    uint8_t *wf;
    int wf_head;
    uint64_t wf_acc[W];
    int wf_nacc;
    uint16_t wf_lut[256];
    uint16_t palette[256];
    bool grid_row[SPEC_H];
    uint8_t marker[W]; /* 0 none, 1 minor channel, 2 labelled channel, 3 centre */
    uint8_t tick[W];   /* axis ticks: 1 minor, 2 labelled */
    int64_t view_lo_khz, view_span_khz;
    int shift_px; /* data column = screen column + shift (pan preview) */
    /* plugin owning the screen and the radio, or NULL */
    const plugin_t *plugin;
    int plug_bw;
    /* UI */
    overlay_t overlay;
    popup_t pop;
    int list_group, list_scroll; /* scroll in pixels */
    /* LIST comes back as it was left: the tab, each tab's scroll and the
     * last preset or tool chosen (-1 = none yet) */
    bool list_opened;
    int16_t list_scroll_g[GROUPS];
    int16_t list_last, list_last_tool;
    char key_buf[8];
    int tool_pressed, hit_pressed;
    /* gesture */
    struct {
        gmode_t mode;
        int x0, y0, x, y, hit;
        int64_t t0;
        int64_t start_khz;
        int start_ref, start_scroll, zoom_done;
        int down_count, up_count;
        bool down;
    } g;
    /* stats */
    float fps;
    int fps_shown;
    int64_t fps_shown_ms;
    uint32_t capture_us, dsp_us, draw_us;
    unsigned capture_errors;
    char msg[28];
    int64_t msg_until_ms;
    /* settings */
    settings_t cfg;
    bool cfg_dirty;
    int64_t cfg_changed_ms;
    /* overlays for the current frame */
    text_t text[112];
    int ntext;
    rect_t rect[80];
    int nrect;
    hit_t hit[80];
    int nhit;
} app_t;

static app_t *app;
static int16_t *fft_buf, *window;
static uint64_t *power;
static uint8_t log2_tbl[256];

static int64_t now_ms(void) {
    return esp_timer_get_time() / 1000;
}

/* ---------- colours ---------- */

ui_colours_t ui_col;
static uint16_t c_bg, c_status, c_grid, c_marker, c_major, c_centre, c_fill, c_line, c_peak, c_text, c_dim, c_warn,
    c_accent, c_chan, c_panel, c_panel_hi, c_button, c_button_on, c_border, c_mkr, c_tool, c_ble, c_zig, c_fpv;

static void colours_init(void) {
    c_bg = lcd_rgb(0, 0, 0);
    c_status = lcd_rgb(14, 18, 30);
    c_grid = lcd_rgb(30, 38, 48);
    c_marker = lcd_rgb(40, 40, 70);
    c_major = lcd_rgb(70, 70, 130);
    c_centre = lcd_rgb(90, 50, 50);
    c_fill = lcd_rgb(0, 70, 50);
    c_line = lcd_rgb(90, 255, 140);
    c_peak = lcd_rgb(255, 190, 0);
    c_text = lcd_rgb(235, 235, 235);
    c_dim = lcd_rgb(130, 140, 150);
    c_warn = lcd_rgb(255, 90, 60);
    c_accent = lcd_rgb(120, 200, 255);
    c_chan = lcd_rgb(150, 150, 230);
    c_ble = lcd_rgb(90, 190, 255);  /* Bluetooth LE advertising channels */
    c_zig = lcd_rgb(120, 220, 120); /* Zigbee / Thread */
    c_fpv = lcd_rgb(255, 160, 80);  /* FPV Raceband */
    c_panel = lcd_rgb(12, 16, 28);
    c_panel_hi = lcd_rgb(30, 60, 110);
    c_button = lcd_rgb(24, 30, 46);
    c_button_on = lcd_rgb(40, 90, 150);
    c_border = lcd_rgb(60, 72, 96);
    c_mkr = lcd_rgb(255, 255, 255);
    c_tool = lcd_rgb(10, 12, 20);
    ui_col = (ui_colours_t){c_bg,  c_status, c_grid,     c_text,   c_dim,       c_warn,   c_accent, c_peak, c_line,
                            c_fill, c_panel, c_panel_hi, c_button, c_button_on, c_border, c_mkr,    c_tool};
}

static void build_palette(void) {
    /* black -> blue -> cyan -> green -> yellow -> red -> white */
    static const uint8_t stops[][3] = {{0, 0, 0},     {0, 0, 140},  {0, 150, 220}, {0, 220, 80},
                                       {250, 230, 0}, {255, 60, 0}, {255, 255, 255}};
    const int nstops = sizeof(stops) / sizeof(stops[0]);
    for (int i = 0; i < 256; i++) {
        int f = i * (nstops - 1); /* in 1/255 steps */
        int k = f / 255;
        if (k >= nstops - 1) k = nstops - 2;
        int t = f - k * 255;
        uint8_t r = stops[k][0] + (stops[k + 1][0] - stops[k][0]) * t / 255;
        uint8_t g = stops[k][1] + (stops[k + 1][1] - stops[k][1]) * t / 255;
        uint8_t b = stops[k][2] + (stops[k + 1][2] - stops[k][2]) * t / 255;
        app->palette[i] = lcd_rgb(r, g, b);
    }
}

/* ---------- UI primitives ---------- */

static void text_add(int x, int y, int scale, uint16_t color, const char *s) {
    if (app->ntext >= (int)(sizeof(app->text) / sizeof(app->text[0]))) return;
    text_t *t = &app->text[app->ntext++];
    t->x = x;
    t->y = y;
    t->scale = scale;
    t->color = color;
    snprintf(t->s, sizeof(t->s), "%s", s);
}

static int text_width(const char *s, int scale) {
    int n = (int)strlen(s);
    return n ? n * FONT_ADVANCE * scale - scale : 0;
}

static void text_center(int cx, int y, int scale, uint16_t color, const char *s) {
    text_add(cx - text_width(s, scale) / 2, y, scale, color, s);
}

static void rect_add(int x0, int y0, int x1, int y1, uint16_t fill, bool border, uint16_t border_color) {
    if (app->nrect >= (int)(sizeof(app->rect) / sizeof(app->rect[0]))) return;
    app->rect[app->nrect++] = (rect_t){x0, y0, x1, y1, fill, border_color, border};
}

static void hit_add(int x0, int y0, int x1, int y1, int id) {
    if (app->nhit >= (int)(sizeof(app->hit) / sizeof(app->hit[0]))) return;
    app->hit[app->nhit++] = (hit_t){x0, y0, x1, y1, id};
}

/* Topmost hit target under (x, y): later entries win. */
static int hit_test(int x, int y) {
    for (int i = app->nhit - 1; i >= 0; i--) {
        const hit_t *h = &app->hit[i];
        if (x >= h->x0 && x < h->x1 && y >= h->y0 && y < h->y1) return h->id;
    }
    return HIT_NONE;
}

static void button_add(int x0, int y0, int x1, int y1, int id, bool on) {
    bool pressed = app->hit_pressed == id;
    rect_add(x0, y0, x1, y1, pressed ? c_panel_hi : on ? c_button_on : c_button, true, c_border);
    hit_add(x0, y0, x1, y1, id);
}

static void overlay_render_row(int y, uint16_t *row) {
    for (int i = 0; i < app->nrect; i++) {
        const rect_t *r = &app->rect[i];
        if (y < r->y0 || y >= r->y1) continue;
        int x0 = r->x0 < 0 ? 0 : r->x0, x1 = r->x1 > W ? W : r->x1;
        if (r->has_border && (y == r->y0 || y == r->y1 - 1)) {
            for (int x = x0; x < x1; x++) row[x] = r->border;
            continue;
        }
        for (int x = x0; x < x1; x++) row[x] = r->fill;
        if (r->has_border) {
            if (r->x0 >= 0) row[r->x0] = r->border;
            if (r->x1 <= W) row[r->x1 - 1] = r->border;
        }
    }
    for (int i = 0; i < app->ntext; i++) {
        const text_t *t = &app->text[i];
        int gy = y - t->y;
        if (gy < 0 || gy >= FONT_H * t->scale) continue;
        gy /= t->scale;
        int x = t->x;
        for (const char *p = t->s; *p; p++, x += FONT_ADVANCE * t->scale) {
            const char *g = font_glyph(*p);
            if (!g) continue;
            for (int c = 0; c < FONT_W; c++) {
                if (g[gy * FONT_W + c] != '#') continue;
                for (int s = 0; s < t->scale; s++) {
                    int px = x + c * t->scale + s;
                    if (px >= 0 && px < W) row[px] = t->color;
                }
            }
        }
    }
}

/* Hash of everything drawn over rows [y0, y1), to skip unchanged bands. */
static uint32_t band_hash(int y0, int y1, uint32_t h) {
    for (int i = 0; i < app->nrect; i++) {
        const rect_t *r = &app->rect[i];
        if (r->y1 <= y0 || r->y0 >= y1) continue;
        const uint8_t *p = (const uint8_t *)r;
        for (size_t k = 0; k < sizeof(*r); k++) h = (h ^ p[k]) * 16777619u;
    }
    for (int i = 0; i < app->ntext; i++) {
        const text_t *t = &app->text[i];
        if (t->y >= y1 || t->y + FONT_H * t->scale <= y0) continue;
        h = (h ^ (uint32_t)(t->x * 65536 + t->y)) * 16777619u;
        h = (h ^ (uint32_t)(t->color * 16 + t->scale)) * 16777619u;
        for (const char *p = t->s; *p; p++) h = (h ^ (uint8_t)*p) * 16777619u;
    }
    return h;
}

/* ---------- frequency layout ---------- */

static int band_of(unsigned mhz) {
    return mhz < BAND_SPLIT_MHZ ? 0 : 1;
}

static bool sweeping(void) {
    return app->span == SPAN_SWEEP;
}

static unsigned span_mhz(void) {
    return sweeping() ? bands[app->band].sweep_hi - bands[app->band].sweep_lo : spans[app->span].msps;
}

/* Screen column of an RF frequency in the displayed view, or -1. */
static int khz_to_x(int64_t khz) {
    int64_t x = (khz - app->view_lo_khz) * W / app->view_span_khz;
    return x < 0 || x >= W ? -1 : (int)x;
}

static int64_t x_to_khz(int x) {
    return app->view_lo_khz + ((int64_t)x * 2 + 1) * app->view_span_khz / (2 * W);
}

static bool tested(unsigned mhz) {
    const band_t *b = &bands[band_of(mhz)];
    return mhz >= b->tested_lo && mhz <= b->tested_hi;
}

static void add_channel(int64_t mhz, uint8_t kind) {
    int x = khz_to_x(mhz * 1000);
    if (x >= 0 && app->marker[x] < kind) app->marker[x] = kind;
}

/* Recompute the view (from the target frequency, so labels follow a drag),
 * the channel markers and the axis ticks. */
static void build_view(void) {
    if (sweeping()) {
        app->view_lo_khz = bands[app->band].sweep_lo * 1000LL;
        app->view_span_khz = span_mhz() * 1000LL;
        app->shift_px = 0;
    } else {
        app->view_span_khz = span_mhz() * 1000LL;
        app->view_lo_khz = app->target_mhz * 1000LL - app->view_span_khz / 2;
        app->shift_px = ((int)app->target_mhz - (int)app->tuned_mhz) * W / (int)span_mhz();
    }
    memset(app->marker, 0, sizeof(app->marker));
    memset(app->tick, 0, sizeof(app->tick));
    /* Wi-Fi channels: 2.4 GHz 1-14 (1/6/11 labelled), 5 GHz 20 MHz channels */
    for (int ch = 1; ch <= 13; ch++) add_channel(2407 + 5 * ch, (ch == 1 || ch == 6 || ch == 11) ? 2 : 1);
    add_channel(2484, 1);
    /* 5 GHz: 32-144 and 149-177 (UNII-3/4 start at 149, not 148) */
    for (int ch = 32; ch <= 177; ch = ch == 144 ? 149 : ch + 4) add_channel(5000 + 5 * ch, 2);
    if (!sweeping() && W / 2 - app->shift_px >= 0 && W / 2 - app->shift_px < W)
        app->marker[W / 2 - app->shift_px] = 3; /* the tuned centre (DC notch) */
    /* Axis: labels at least ~64 px apart, minor ticks halfway. */
    static const unsigned steps[] = {1, 2, 5, 10, 20, 25, 50, 100, 200};
    unsigned span = span_mhz(), step = 200;
    for (size_t i = 0; i < sizeof(steps) / sizeof(steps[0]); i++)
        if (steps[i] * W >= 64 * span) {
            step = steps[i];
            break;
        }
    int64_t minor_khz = step * 500LL;
    int64_t first = (app->view_lo_khz / minor_khz + 1) * minor_khz;
    for (int64_t f = first; f < app->view_lo_khz + app->view_span_khz; f += minor_khz) {
        int x = khz_to_x(f);
        if (x >= 0) app->tick[x] = f % (step * 1000LL) == 0 ? 2 : 1;
    }
}

/* ---------- DSP (fixed point) ---------- */

static bool dsp_init(void) {
    fft_buf = heap_caps_aligned_alloc(16, NFFT * 2 * sizeof(int16_t), MALLOC_CAP_INTERNAL);
    window = heap_caps_malloc(NFFT * sizeof(int16_t), MALLOC_CAP_INTERNAL);
    power = heap_caps_malloc(NFFT * sizeof(uint64_t), MALLOC_CAP_INTERNAL);
    if (!fft_buf || !window || !power) return false;
    if (dsps_fft2r_init_sc16(NULL, NFFT) != ESP_OK) return false;
    for (int j = 0; j < NFFT; j++) window[j] = (int16_t)lrintf(16383.5f * (1 - cosf(2 * (float)M_PI * j / NFFT)));
    for (int m = 0; m < 256; m++) log2_tbl[m] = (uint8_t)lrintf(256.0f * log2f(1.0f + m / 256.0f)) & 255;
    return true;
}

/* 40*log10(p), i.e. quarter dB, without floating point. */
static int db4(uint64_t p) {
    if (!p) return -2000;
    int k = 63 - __builtin_clzll(p);
    unsigned m = k >= 8 ? (unsigned)(p >> (k - 8)) & 255 : (unsigned)(p << (8 - k)) & 255;
    int32_t l2 = k * 256 + log2_tbl[m]; /* log2 in Q8 */
    return (int)((l2 * 3083) >> 16);    /* * 40*log10(2) / 256 */
}

static inline int sext10(uint32_t v) {
    return (int)((v & 0x3ffu) ^ 0x200u) - 0x200;
}

static inline int16_t clamp16(int32_t v) {
    return v > 32767 ? 32767 : v < -32768 ? -32768 : (int16_t)v;
}

/* Welch-average a snapshot into power[] (natural FFT order, DC at 0).
 * Returns the number of FFTs summed. */
static unsigned spectrum_power(const uint32_t *s, unsigned n) {
    int32_t si = 0, sq = 0;
    for (unsigned j = 0; j < n; j++) {
        si += sext10(s[j]);
        sq += sext10(s[j] >> 10);
    }
    int mi = si / (int)n, mq = sq / (int)n;
    memset(power, 0, NFFT * sizeof(uint64_t));
    unsigned segs = n / NFFT;
    for (unsigned g = 0; g < segs; g++) {
        const uint32_t *p = s + g * NFFT;
        for (int k = 0; k < NFFT; k++) {
            int32_t i = sext10(p[k]) - mi, q = mq - sext10(p[k] >> 10); /* the dump stores -Q */
            fft_buf[2 * k] = clamp16((i * window[k]) >> 9);
            fft_buf[2 * k + 1] = clamp16((q * window[k]) >> 9);
        }
        dsps_fft2r_sc16(fft_buf, NFFT);
        dsps_bit_rev_sc16_ansi(fft_buf, NFFT);
        for (int k = 0; k < NFFT; k++) {
            int32_t re = fft_buf[2 * k], im = fft_buf[2 * k + 1];
            power[k] += (uint32_t)(re * re) + (uint32_t)(im * im);
        }
    }
    /* The residual DC/LO-leakage spike would dominate the scale: notch it. */
    uint64_t edge = (power[3] + power[NFFT - 3]) / 2;
    power[0] = power[1] = power[2] = power[NFFT - 1] = power[NFFT - 2] = edge;
    return segs;
}

/* Column power: strongest bin in [s0, s1) of the fftshifted spectrum. */
static uint64_t bins_max(int s0, int s1, unsigned segs) {
    if (s1 <= s0) s1 = s0 + 1;
    uint64_t m = 0;
    for (int s = s0; s < s1; s++) {
        if (s < 0 || s >= NFFT) continue;
        uint64_t v = power[(s + NFFT / 2) % NFFT];
        if (v > m) m = v;
    }
    return m / segs;
}

static void set_column(int x, uint64_t p) {
    app->col_p[x] = p;
    app->col_q4[x] = (int16_t)(db4(p) - DB_OFFSET_Q4);
    app->col_valid[x] = true;
}

static void columns_from_power(unsigned segs) {
    for (int x = 0; x < W; x++) set_column(x, bins_max(x * NFFT / W, (x + 1) * NFFT / W, segs));
}

/* Sweep step: fill the columns this 80 MS/s capture centred on centre_mhz
 * covers, using only its middle SWEEP_STEP MHz. */
static void columns_from_sweep(unsigned centre_mhz, unsigned segs) {
    int64_t lo = (int64_t)(centre_mhz - SWEEP_STEP / 2) * 1000, hi = lo + SWEEP_STEP * 1000;
    for (int x = 0; x < W; x++) {
        int64_t fa = app->view_lo_khz + (int64_t)x * app->view_span_khz / W;
        int64_t fb = app->view_lo_khz + (int64_t)(x + 1) * app->view_span_khz / W;
        int64_t mid = (fa + fb) / 2;
        if (mid < lo || mid >= hi) continue;
        int64_t c = centre_mhz * 1000LL;
        int s0 = NFFT / 2 + (int)((fa - c) * NFFT / 80000);
        int s1 = NFFT / 2 + (int)((fb - c) * NFFT / 80000);
        set_column(x, bins_max(s0, s1, segs));
    }
}

static int cmp_i16(const void *a, const void *b) {
    return *(const int16_t *)a - *(const int16_t *)b;
}

static void update_scale(void) {
    /* Noise floor: lower quartile of the middle half (the analog filter rolls
     * off the edges of an 80 MHz span), or of the whole sweep. */
    static int16_t sorted[W];
    int n = 0;
    int x0 = sweeping() ? 0 : W / 4, x1 = sweeping() ? W : 3 * W / 4;
    for (int x = x0; x < x1; x++)
        if (app->col_valid[x]) sorted[n++] = app->col_q4[x];
    if (n >= 8) {
        qsort(sorted, n, sizeof(int16_t), cmp_i16);
        int floor_now = sorted[n / 4] * 16;
        if (!app->floor_valid) {
            app->floor_acc = floor_now;
            app->floor_valid = true;
        } else {
            app->floor_acc += (floor_now - app->floor_acc) / 12;
        }
    }
    app->range_q4 = (int)range_choices[app->range_idx] * 4;
    app->bottom_q4 = app->floor_acc / 16 - FLOOR_BELOW_Q4 + app->ref_offset_db * 4;
    memset(app->grid_row, 0, sizeof(app->grid_row));
    int step = app->range_q4 > 280 ? 80 : 40; /* grid every 10 dB (20 dB for wide ranges) */
    int first = app->bottom_q4 >= 0 ? (app->bottom_q4 / step + 1) * step : -(-app->bottom_q4 / step) * step;
    for (int q = first; q < app->bottom_q4 + app->range_q4; q += step) {
        int r = SPEC_H - 1 - (q - app->bottom_q4) * SPEC_H / app->range_q4;
        if (r >= 0 && r < SPEC_H) app->grid_row[r] = true;
    }
}

static int q4_to_px(int q4) {
    int h = (q4 - app->bottom_q4) * SPEC_H / app->range_q4;
    return h < 0 ? 0 : h > SPEC_H ? SPEC_H : h;
}

static void update_traces(void) {
    for (int x = 0; x < W; x++) {
        if (app->peak_hold && app->col_valid[x] && app->col_q4[x] > app->peak_q4[x]) app->peak_q4[x] = app->col_q4[x];
        app->fill_h[x] = app->col_valid[x] ? q4_to_px(app->col_q4[x]) : 0;
        app->peak_px[x] = app->peak_hold && app->peak_q4[x] > -1500 ? q4_to_px(app->peak_q4[x]) : -1;
    }
    for (int x = 0; x < W; x++) {
        int a = app->fill_h[x], b = x ? app->fill_h[x - 1] : a;
        app->line_lo[x] = (a < b ? a : b) - 1;
        app->line_hi[x] = a > b ? a : b;
    }
}

static void wf_push_row(void) {
    if (!app->wf_nacc) return;
    app->wf_head = (app->wf_head + 1) % WF_H;
    uint8_t *row = app->wf + app->wf_head * W;
    for (int x = 0; x < W; x++) {
        if (!app->wf_acc[x]) {
            row[x] = 0;
            continue;
        }
        int q4 = db4(app->wf_acc[x] / app->wf_nacc) - DB_OFFSET_Q4;
        int c = q4 / 2 + 256; /* half-dB steps, 0 dBFS = 256 */
        row[x] = c < 1 ? 1 : c > 255 ? 255 : (uint8_t)c;
        app->wf_acc[x] = 0;
    }
    app->wf_nacc = 0;
}

/* Waterfall: a snapshot is 0.2-4 ms of air time, so a single frame per row
 * flickers with every packet. Average a few. */
static void wf_accumulate(void) {
    for (int x = 0; x < W; x++)
        if (app->col_valid[x]) app->wf_acc[x] += app->col_p[x];
    if (++app->wf_nacc >= (int)wf_avg_choices[app->wf_speed]) wf_push_row();
}

static void peaks_clear(void) {
    for (int x = 0; x < W; x++) app->peak_q4[x] = -2000;
}

/* Forget the waterfall and the trace (span, band or gain changed). */
static void view_reset(void) {
    memset(app->wf, 0, WF_H * W);
    memset(app->wf_acc, 0, sizeof(app->wf_acc));
    app->wf_nacc = 0;
    memset(app->col_valid, 0, sizeof(app->col_valid));
    peaks_clear();
}

/* Retuned by delta MHz: slide the history so it stays lined up. */
static void view_shift(int delta_mhz) {
    int px = -delta_mhz * W / (int)span_mhz(); /* new column x shows old column x - px */
    if (px >= W || px <= -W) {
        view_reset();
        return;
    }
    for (int r = 0; r < WF_H; r++) {
        uint8_t *row = app->wf + r * W;
        if (px > 0) {
            memmove(row + px, row, W - px);
            memset(row, 0, px);
        } else if (px < 0) {
            memmove(row, row - px, W + px);
            memset(row + W + px, 0, -px);
        }
    }
    memset(app->wf_acc, 0, sizeof(app->wf_acc));
    app->wf_nacc = 0;
#define SHIFT_ARRAY(a, fillv)                                                    \
    do {                                                                         \
        if (px > 0) {                                                            \
            memmove(&(a)[px], &(a)[0], (W - px) * sizeof((a)[0]));               \
            for (int i = 0; i < px; i++) (a)[i] = (fillv);                       \
        } else if (px < 0) {                                                     \
            memmove(&(a)[0], &(a)[-px], (W + px) * sizeof((a)[0]));              \
            for (int i = W + px; i < W; i++) (a)[i] = (fillv);                   \
        }                                                                        \
    } while (0)
    SHIFT_ARRAY(app->peak_q4, -2000);
    SHIFT_ARRAY(app->col_q4, -2000);
    SHIFT_ARRAY(app->col_p, 0);
    SHIFT_ARRAY(app->col_valid, false);
#undef SHIFT_ARRAY
}

/* ---------- rendering ---------- */

static void build_wf_lut(void) {
    app->wf_lut[0] = c_bg;
    for (int c = 1; c < 256; c++) {
        int q4 = (c - 256) * 2;
        int f = (q4 - app->bottom_q4) * 255 / app->range_q4;
        app->wf_lut[c] = app->palette[f < 0 ? 0 : f > 255 ? 255 : f];
    }
}

static void render_row(int y, uint16_t *row, void *ctx) {
    (void)ctx;
    int shift = app->shift_px;
    if (y < STATUS_H) {
        uint16_t bg = y == STATUS_H - 1 ? c_grid : c_status;
        for (int x = 0; x < W; x++) row[x] = bg;
    } else if (app->plugin) {
        app->plugin->render_row(y, row);
    } else if (y < AXIS_Y) {
        int r = y - SPEC_Y;
        int h = SPEC_H - r; /* pixel height above the bottom, 1..SPEC_H */
        bool grid = app->grid_row[r];
        int mx = app->marker_khz ? khz_to_x(app->marker_khz) : -1;
        for (int x = 0; x < W; x++) {
            uint16_t c = c_bg;
            uint8_t m = app->marker[x];
            if (m == 3 && (r & 2))
                c = c_centre;
            else if (m == 2 && (r & 1))
                c = c_major;
            else if (m == 1 && (r & 3) == 0)
                c = c_marker;
            else if (grid)
                c = c_grid;
            int sx = x + shift;
            if (sx >= 0 && sx < W && app->col_valid[sx]) {
                if (h <= app->fill_h[sx]) c = c_fill;
                if (h > app->line_lo[sx] && h <= app->line_hi[sx]) c = c_line;
                if (h == app->peak_px[sx] || h == app->peak_px[sx] + 1) c = c_peak;
            }
            if (x == mx && (r & 1)) c = c_mkr;
            row[x] = c;
        }
    } else if (y < WF_Y) {
        int r = y - AXIS_Y;
        for (int x = 0; x < W; x++) {
            uint8_t t = app->tick[x];
            row[x] = (t == 2 && r < 3) || (t == 1 && r < 2) ? c_dim : c_bg;
        }
    } else if (y < TOOL_Y) {
        int r = y - WF_Y; /* 0 = newest */
        const uint8_t *src = app->wf + ((app->wf_head - r + WF_H) % WF_H) * W;
        int x = 0;
        for (; x < W && x + shift < 0; x++) row[x] = c_bg;
        for (; x < W && x + shift < W; x++) row[x] = app->wf_lut[src[x + shift]];
        for (; x < W; x++) row[x] = c_bg;
        if (app->marker_khz && (r & 3) == 0) {
            int mx = khz_to_x(app->marker_khz);
            if (mx >= 0) row[mx] = c_mkr;
        }
    } else {
        for (int x = 0; x < W; x++) row[x] = c_tool;
    }
    overlay_render_row(y, row);
}

static void show_message(const char *m) {
    snprintf(app->msg, sizeof(app->msg), "%s", m);
    app->msg_until_ms = now_ms() + 1800;
}

/* ---------- services for plugins (cyd_plugin.h) ---------- */

void ui_text(int x, int y, int scale, uint16_t color, const char *s) {
    text_add(x, y, scale, color, s);
}
void ui_text_center(int cx, int y, int scale, uint16_t color, const char *s) {
    text_center(cx, y, scale, color, s);
}
int ui_text_width(const char *s, int scale) {
    return text_width(s, scale);
}
void ui_rect(int x0, int y0, int x1, int y1, uint16_t fill, bool border, uint16_t border_color) {
    rect_add(x0, y0, x1, y1, fill, border, border_color);
}
void ui_hit(int x0, int y0, int x1, int y1, int id) {
    hit_add(x0, y0, x1, y1, HIT_PLUG + id);
}
void ui_button(int x0, int y0, int x1, int y1, int id, bool on, const char *label) {
    button_add(x0, y0, x1, y1, HIT_PLUG + id, on);
    if (label) {
        int scale = text_width(label, 2) <= x1 - x0 - 6 ? 2 : 1;
        text_center((x0 + x1) / 2, (y0 + y1 - FONT_H * scale) / 2, scale, c_text, label);
    }
}
void ui_message(const char *m) {
    show_message(m);
}
bool ui_message_active(void) {
    return app->msg_until_ms > now_ms();
}
uint16_t ui_heat(int i) {
    return app->palette[i < 0 ? 0 : i > 255 ? 255 : i];
}
uint16_t ui_rgb(uint8_t r, uint8_t g, uint8_t b) {
    return lcd_rgb(r, g, b);
}
int64_t ui_now_ms(void) {
    return now_ms();
}
unsigned cyd_spectrum_power(const uint32_t *s, unsigned n, const uint64_t **pw) {
    unsigned segs = spectrum_power(s, n);
    *pw = power;
    return segs;
}
int cyd_db4(uint64_t p) {
    return db4(p);
}
unsigned cyd_segment_groups(const uint32_t *s, unsigned n, unsigned gbins, int16_t *out) {
    if (!gbins || NFFT % gbins) return 0;
    unsigned ng = NFFT / gbins, segs = n / NFFT;
    int32_t si = 0, sq = 0;
    for (unsigned j = 0; j < segs * NFFT; j++) {
        si += sext10(s[j]);
        sq += sext10(s[j] >> 10);
    }
    int mi = si / (int)(segs * NFFT), mq = sq / (int)(segs * NFFT);
    for (unsigned g = 0; g < segs; g++) {
        const uint32_t *p = s + g * NFFT;
        for (int k = 0; k < NFFT; k++) {
            int32_t i = sext10(p[k]) - mi, q = mq - sext10(p[k] >> 10);
            fft_buf[2 * k] = clamp16((i * window[k]) >> 9);
            fft_buf[2 * k + 1] = clamp16((q * window[k]) >> 9);
        }
        dsps_fft2r_sc16(fft_buf, NFFT);
        dsps_bit_rev_sc16_ansi(fft_buf, NFFT);
        for (int k = 0; k < NFFT; k++) {
            int32_t re = fft_buf[2 * k], im = fft_buf[2 * k + 1];
            power[k] = (uint32_t)(re * re) + (uint32_t)(im * im);
        }
        uint64_t edge = (power[3] + power[NFFT - 3]) / 2; /* DC notch as in spectrum_power */
        power[0] = power[1] = power[2] = power[NFFT - 1] = power[NFFT - 2] = edge;
        for (unsigned j = 0; j < ng; j++) {
            uint64_t sum = 0;
            for (unsigned b = 0; b < gbins; b++) sum += power[(j * gbins + b + NFFT / 2) % NFFT];
            out[g * ng + j] = (int16_t)(db4(sum / gbins) - DB_OFFSET_Q4);
        }
    }
    return segs;
}

static void fmt_khz(char *b, size_t n, int64_t khz) {
    unsigned k = (unsigned)(khz < 0 ? 0 : khz > 9999999 ? 9999999 : khz);
    snprintf(b, n, "%u.%02u", k / 1000 % 10000, k % 1000 / 10);
}

static void build_status(void) {
    char b[40];
    hit_add(0, 0, 112, STATUS_H, HIT_FREQ);
    hit_add(112, 0, W - 64, STATUS_H, HIT_REF);
    hit_add(W - 64, 0, W, STATUS_H, HIT_RUN);
    bool retune = app->target_mhz != app->tuned_mhz;
    if (sweeping()) {
        snprintf(b, sizeof(b), "%u-%u", bands[app->band].sweep_lo, bands[app->band].sweep_hi);
        text_add(5, 4, 2, c_text, b);
        text_add(5, 18, 1, c_accent, "SWEEP MHZ");
    } else {
        snprintf(b, sizeof(b), "%u", app->target_mhz);
        text_add(5, 3, 3, retune ? c_peak : c_text, b);
        int x = 5 + text_width(b, 3) + 4;
        text_add(x, 4, 1, c_dim, "MHZ");
        text_add(x, 15, 1, c_accent, bands[app->band].name);
    }
    snprintf(b, sizeof(b), "REF %d  RNG %u", (app->bottom_q4 + app->range_q4) / 4, range_choices[app->range_idx]);
    text_add(118, 4, 1, c_dim, b);
    if (app->msg_until_ms > now_ms()) {
        text_add(118, 15, 1, c_peak, app->msg);
    } else if (app->marker_khz) {
        int mx = khz_to_x(app->marker_khz), sx = mx + app->shift_px;
        char f[16];
        fmt_khz(f, sizeof(f), app->marker_khz);
        if (mx >= 0 && sx >= 0 && sx < W && app->col_valid[sx])
            snprintf(b, sizeof(b), "M %s %d DB", f, app->col_q4[sx] / 4);
        else
            snprintf(b, sizeof(b), "M %s", f);
        text_add(118, 15, 1, c_mkr, b);
    } else if (app->capture_errors) {
        snprintf(b, sizeof(b), "CAPTURE ERR %u", app->capture_errors);
        text_add(118, 15, 1, c_warn, b);
    }
    int64_t t = now_ms();
    if (t - app->fps_shown_ms > 1000) {
        app->fps_shown = (int)lroundf(app->fps);
        app->fps_shown_ms = t;
    }
    snprintf(b, sizeof(b), "%dFPS", app->fps_shown);
    text_add(W - 5 - text_width(b, 1), 4, 1, c_dim, b);
    const char *state = NULL;
    uint16_t sc = c_warn;
    if (app->paused)
        state = "PAUSED";
    else if (!sweeping() && !tested(app->target_mhz)) {
        state = "UNTESTED";
        sc = c_peak;
    }
    if (state) text_add(W - 5 - text_width(state, 1), 15, 1, sc, state);
}

static void build_plot_labels(void) {
    char b[16];
    /* channel numbers along the top of the spectrum */
    int last_x = -100;
    for (int ch = 1; ch <= 11; ch += 5) {
        int x = khz_to_x((2407 + 5 * ch) * 1000LL);
        if (x < 0) continue;
        snprintf(b, sizeof(b), "%d", ch);
        text_add(x + 2, SPEC_Y + 2, 1, c_chan, b);
    }
    int px_per_ch = (int)(20000LL * W / app->view_span_khz);
    for (int ch = 32; ch <= 177; ch = ch == 144 ? 149 : ch + 4) {
        if (px_per_ch < 16 && ch != 36 && ch != 52 && ch != 100 && ch != 116 && ch != 132 && ch != 149 && ch != 165)
            continue;
        int x = khz_to_x((5000 + 5 * ch) * 1000LL);
        if (x < 0 || x - last_x < 16) continue;
        snprintf(b, sizeof(b), "%d", ch);
        text_add(x + 2, SPEC_Y + 2, 1, c_chan, b);
        last_x = x;
    }
    /* A second row: other common channel sets whose channels do not overlap.
     * BLE advertising 37/38/39; Zigbee/Thread 15/20/25 (the gaps between Wi-Fi
     * 1, 6 and 11); FPV Raceband R1-R8. In frequency order; a label that would
     * touch the one before it is left out. */
    static const struct {
        uint16_t mhz;
        char name[4];
        uint8_t set; /* 0 BLE, 1 Zigbee, 2 Raceband */
    } other[] = {
        {2402, "B37", 0}, {2425, "Z15", 1}, {2426, "B38", 0}, {2450, "Z20", 1}, {2475, "Z25", 1},
        {2480, "B39", 0}, {5658, "R1", 2},  {5695, "R2", 2},  {5732, "R3", 2},  {5769, "R4", 2},
        {5806, "R5", 2},  {5843, "R6", 2},  {5880, "R7", 2},  {5917, "R8", 2},
    };
    const uint16_t set_col[3] = {c_ble, c_zig, c_fpv};
    int next_x = -100;
    for (size_t i = 0; i < sizeof(other) / sizeof(other[0]); i++) {
        int x = khz_to_x(other[i].mhz * 1000LL);
        if (x < 0 || x < next_x) continue;
        int w = text_width(other[i].name, 1);
        int tx = x + 2 + w < W ? x + 2 : x - 1 - w; /* at the right edge: left of the line */
        if (tx < 0 || tx < next_x) continue;
        text_add(tx, SPEC_Y + 12, 1, set_col[other[i].set], other[i].name);
        rect_add(x, SPEC_Y + 12, x + 1, SPEC_Y + 19, set_col[other[i].set], false, 0);
        next_x = (tx > x ? tx + w : x + 1) + 4;
    }
    /* frequency labels */
    for (int x = 0; x < W; x++) {
        if (app->tick[x] != 2) continue;
        int64_t khz = x_to_khz(x);
        snprintf(b, sizeof(b), "%u", (unsigned)((khz + 500) / 1000) % 100000);
        int w = text_width(b, 1);
        if (x - w / 2 < 1 || x + w / 2 >= W - 1) continue;
        text_add(x - w / 2, AXIS_Y + 4, 1, c_dim, b);
    }
}

static const char *tool_caption[TOOL_N] = {"SPAN", "GAIN", "PEAK", "BAND", "", ""};

static void build_toolbar(void) {
    char b[12];
    for (int i = 0; i < TOOL_N; i++) {
        int x0 = i * W / TOOL_N, x1 = (i + 1) * W / TOOL_N;
        int id = HIT_TOOL + i;
        bool on = (i == 2 && app->peak_hold) || (i == 4 && app->overlay == OV_LIST) ||
                  (i == 5 && app->overlay == OV_POPUP && app->pop.kind == POP_MENU) ||
                  (i == 0 && app->overlay == OV_POPUP && app->pop.kind == POP_SPAN) ||
                  (i == 1 && app->overlay == OV_POPUP && app->pop.kind == POP_GAIN);
        button_add(x0 + 1, TOOL_Y + 1, x1 - 1, H, id, on);
        int cx = (x0 + x1) / 2;
        switch (i) {
        case 0:
            if (sweeping())
                snprintf(b, sizeof(b), "SWP");
            else
                snprintf(b, sizeof(b), "%uM", spans[app->span].msps);
            break;
        case 1:
            if (app->agc)
                snprintf(b, sizeof(b), "AGC");
            else
                snprintf(b, sizeof(b), "%u", app->gain);
            break;
        case 2: snprintf(b, sizeof(b), "%s", app->peak_hold ? "ON" : "OFF"); break;
        case 3: snprintf(b, sizeof(b), "%s", bands[app->band].name); break;
        case 4: snprintf(b, sizeof(b), "LIST"); break;
        default: snprintf(b, sizeof(b), "MENU"); break;
        }
        if (tool_caption[i][0]) {
            text_center(cx, TOOL_Y + 4, 1, c_dim, tool_caption[i]);
            text_center(cx, TOOL_Y + 13, 2, c_text, b);
        } else {
            text_center(cx, TOOL_Y + 9, 2, c_text, b);
        }
    }
}

static void build_popup(void) {
    popup_t *p = &app->pop;
    int rows = (p->n + p->cols - 1) / p->cols;
    int w = p->cols * p->bw, h = rows * p->bh;
    int bx0 = p->x0 - 4, by0 = p->y0 - 16, bx1 = p->x0 + w + 4, by1 = p->y0 + h + 4;
    rect_add(bx0, by0, bx1, by1, c_panel, true, c_border);
    hit_add(bx0, by0, bx1, by1, HIT_NONE); /* swallow taps between buttons */
    text_add(bx0 + 6, by0 + 5, 1, c_accent, p->title);
    for (int i = 0; i < p->n; i++) {
        int x = p->x0 + (i % p->cols) * p->bw, y = p->y0 + (i / p->cols) * p->bh;
        button_add(x + 1, y + 1, x + p->bw - 1, y + p->bh - 1, HIT_POP + i, i == p->sel);
        text_center(x + p->bw / 2, y + (p->bh - FONT_H * p->scale) / 2, p->scale, c_text, p->label[i]);
    }
}

#define LIST_Y0   (STATUS_H + 26)
#define LIST_ROW  22
#define LIST_ROWS ((TOOL_Y - LIST_Y0) / LIST_ROW)

static int list_items(int group, int *idx) {
    int n = 0;
    for (int i = 0; i < PRESET_COUNT; i++)
        if (presets[i].group == group) idx[n++] = i;
    return n;
}

static void build_list(void) {
    rect_add(0, STATUS_H, W, TOOL_Y, c_panel, false, 0);
    hit_add(0, STATUS_H, W, TOOL_Y, HIT_NONE);
    /* group tabs + close */
    int tw = (W - 50) / GROUPS;
    for (int g = 0; g < GROUPS; g++) {
        button_add(g * tw + 2, STATUS_H + 2, (g + 1) * tw, STATUS_H + 23, HIT_TAB + g, g == app->list_group);
        text_center(g * tw + tw / 2 + 1, STATUS_H + 9, 1, c_text, group_names[g]);
    }
    button_add(W - 46, STATUS_H + 2, W - 2, STATUS_H + 23, HIT_CLOSE, false);
    text_center(W - 24, STATUS_H + 9, 1, c_text, "CLOSE");
    char b[48];
    if (app->list_group == GROUP_TOOLS) {
        for (int i = 0; i < PLUGIN_COUNT; i++) {
            int y = LIST_Y0 + i * LIST_ROW;
            bool last = i == app->list_last_tool;
            if (app->hit_pressed == HIT_PLUGLIST + i || last)
                rect_add(2, y, W - 2, y + LIST_ROW - 1, app->hit_pressed == HIT_PLUGLIST + i ? c_panel_hi : c_button,
                         false, 0);
            hit_add(0, y, W, y + LIST_ROW, HIT_PLUGLIST + i);
            text_add(8, y + 4, 2, last ? c_accent : c_text, plugins[i]->name);
            text_add(W - 8 - text_width(plugins[i]->note, 1), y + 7, 1, c_dim, plugins[i]->note);
        }
        return;
    }
    int idx[PRESET_COUNT];
    int n = list_items(app->list_group, idx);
    int max_scroll = n * LIST_ROW - LIST_ROWS * LIST_ROW;
    if (app->list_scroll > max_scroll) app->list_scroll = max_scroll;
    if (app->list_scroll < 0) app->list_scroll = 0;
    app->list_scroll_g[app->list_group] = (int16_t)app->list_scroll; /* for the next time */
    int first = app->list_scroll / LIST_ROW;
    for (int r = 0; r < LIST_ROWS && first + r < n; r++) {
        const preset_t *p = &presets[idx[first + r]];
        int y = LIST_Y0 + r * LIST_ROW;
        bool cur = (p->span == SPAN_SWEEP) ? sweeping() && band_of(p->mhz) == app->band
                                           : !sweeping() && p->mhz == app->target_mhz && p->span == app->span;
        cur |= idx[first + r] == app->list_last; /* the last one chosen stays marked */
        if (app->hit_pressed == HIT_LIST + idx[first + r] || cur)
            rect_add(2, y, W - 2, y + LIST_ROW - 1, app->hit_pressed == HIT_LIST + idx[first + r] ? c_panel_hi : c_button,
                     false, 0);
        hit_add(0, y, W, y + LIST_ROW, HIT_LIST + idx[first + r]);
        text_add(8, y + 4, 2, cur ? c_accent : c_text, p->name);
        if (p->span == SPAN_SWEEP)
            snprintf(b, sizeof(b), "BAND SWEEP");
        else
            snprintf(b, sizeof(b), "%u MHZ  %uM", p->mhz, spans[p->span].msps);
        text_add(W - 8 - text_width(b, 1), y + 3, 1, c_dim, b);
        text_add(W - 8 - text_width(p->note, 1), y + 12, 1, c_dim, p->note);
    }
    /* scroll bar */
    if (n > LIST_ROWS) {
        int track = LIST_ROWS * LIST_ROW;
        int bar = track * LIST_ROWS / n;
        int pos = max_scroll ? (track - bar) * app->list_scroll / max_scroll : 0;
        rect_add(W - 3, LIST_Y0 + pos, W, LIST_Y0 + pos + bar, c_border, false, 0);
    }
}

static const char *keys[16] = {"7", "8", "9", "DEL", "4", "5", "6", "CLR", "1", "2", "3", "ESC", "0", "", "", "GO"};

static void build_keypad(void) {
    rect_add(0, STATUS_H, W, TOOL_Y, c_panel, false, 0);
    hit_add(0, STATUS_H, W, TOOL_Y, HIT_NONE);
    char b[24];
    snprintf(b, sizeof(b), "%s_", app->key_buf);
    text_add(10, STATUS_H + 8, 3, c_text, b);
    text_add(10 + text_width("00000_", 3) + 6, STATUS_H + 15, 1, c_dim, "MHZ  (100-6000)");
    int ky0 = STATUS_H + 34, kh = (TOOL_Y - ky0) / 4, kw = W / 4;
    for (int i = 0; i < 16; i++) {
        if (!keys[i][0]) continue;
        int c = i % 4, r = i / 4;
        int x0 = c * kw, x1 = x0 + kw;
        if (i == 12) x1 = x0 + 3 * kw; /* wide 0 */
        int y0 = ky0 + r * kh;
        button_add(x0 + 2, y0 + 2, x1 - 2, y0 + kh - 2, HIT_KEY + i, i == 15);
        text_center((x0 + x1) / 2, y0 + (kh - 14) / 2, 2, c_text, keys[i]);
    }
}

static void build_help(void) {
    rect_add(0, 0, W, H, c_panel, false, 0);
    hit_add(0, 0, W, H, HIT_CLOSE);
    static const char *lines[] = {
        "DRAG SIDEWAYS       TUNE",
        "DRAG SPECTRUM UP/DN REFERENCE LEVEL",
        "DRAG WATERFALL UP/DN ZOOM SPAN",
        "TAP                 MARKER ON/OFF",
        "HOLD                CENTRE THERE",
        "TAP FREQUENCY       TYPE IN MHZ",
        "TAP REF / RIGHT     AUTO REF / PAUSE",
        "SPAN 80-4 MHZ OR SWEEP (WHOLE BAND)",
        "BAND 2.4G <-> 5G    LIST PRESETS",
        "BOOT KEY  TAP PAUSE, HOLD 1S SHOT",
        "          HOLD 4S TOUCH CALIBRATION",
    };
    text_add(12, 8, 3, c_accent, "ESP-SDR");
    text_add(12 + text_width("ESP-SDR", 3) + 8, 15, 1, c_dim, "NM-CYD-C5  V" FW_VERSION);
    for (size_t i = 0; i < sizeof(lines) / sizeof(lines[0]); i++) text_add(12, 40 + (int)i * 15, 1, c_text, lines[i]);
    text_add(12, H - 16, 1, c_dim, "TAP ANYWHERE TO CLOSE");
}

static void build_plugin_status(void) {
    char b[24];
    button_add(2, 2, 58, STATUS_H - 3, HIT_BACK, false);
    text_center(30, 9, 1, c_text, "< BACK");
    text_add(64, 3, 1, c_text, app->plugin->name);
    hit_add(W - 64, 0, W, STATUS_H, HIT_RUN);
    if (app->msg_until_ms > now_ms()) {
        text_add(W - 5 - text_width(app->msg, 1) > 140 ? W - 5 - text_width(app->msg, 1) : 140, 15, 1, c_peak,
                 app->msg);
    } else if (app->paused) {
        text_add(W - 5 - text_width("PAUSED", 1), 15, 1, c_warn, "PAUSED");
    } else if (app->capture_errors) {
        snprintf(b, sizeof(b), "ERR %u", app->capture_errors);
        text_add(W - 5 - text_width(b, 1), 15, 1, c_warn, b);
    } else {
        /* phone link: NO PHONE, PHONE NO FIX, GPS <accuracy> <age> */
        gps_fix_t gf;
        bool good = gps_get(&gf) && gf.valid && gf.age_ms < 30000;
        ble_status_text(b, sizeof(b));
        text_add(W - 5 - text_width(b, 1), 15, 1, good ? c_accent : c_dim, b);
    }
    int64_t t = now_ms();
    if (t - app->fps_shown_ms > 1000) {
        app->fps_shown = (int)lroundf(app->fps);
        app->fps_shown_ms = t;
    }
    snprintf(b, sizeof(b), "%dFPS", app->fps_shown);
    text_add(W - 5 - text_width(b, 1), 4, 1, c_dim, b);
}

static void build_ui(void) {
    app->ntext = app->nrect = app->nhit = 0;
    if (app->plugin) {
        build_plugin_status();
        app->plugin->build();
        return;
    }
    if (app->overlay == OV_HELP) {
        build_help();
        return;
    }
    hit_add(0, SPEC_Y, W, TOOL_Y, HIT_PLOT);
    build_status();
    build_plot_labels();
    build_toolbar();
    switch (app->overlay) {
    case OV_POPUP: build_popup(); break;
    case OV_LIST: build_list(); break;
    case OV_KEYPAD: build_keypad(); break;
    default: break;
    }
}

static uint32_t drawn_hash[3];
static bool redraw_all = true;

static void draw_frame(void) {
    int64_t t0 = esp_timer_get_time();
    build_ui();
    if (app->plugin) {
        uint32_t hs = band_hash(0, STATUS_H, 2166136261u);
        if (redraw_all || hs != drawn_hash[0]) lcd_draw_rows(0, STATUS_H, render_row, NULL);
        lcd_draw_rows(STATUS_H, H - STATUS_H, render_row, NULL);
        drawn_hash[0] = hs;
        drawn_hash[1] = drawn_hash[2] = 0;
        redraw_all = false;
        app->draw_us = (uint32_t)(esp_timer_get_time() - t0);
        return;
    }
    build_wf_lut();
    uint32_t hs = band_hash(0, STATUS_H, 2166136261u);
    uint32_t ha = band_hash(AXIS_Y, WF_Y, 2166136261u ^ (uint32_t)app->view_lo_khz ^ (uint32_t)app->view_span_khz * 7);
    uint32_t ht = band_hash(TOOL_Y, H, 2166136261u);
    if (redraw_all || hs != drawn_hash[0]) lcd_draw_rows(0, STATUS_H, render_row, NULL);
    lcd_draw_rows(SPEC_Y, SPEC_H, render_row, NULL);
    if (redraw_all || ha != drawn_hash[1]) lcd_draw_rows(AXIS_Y, AXIS_H, render_row, NULL);
    lcd_draw_rows(WF_Y, WF_H, render_row, NULL);
    if (redraw_all || ht != drawn_hash[2]) lcd_draw_rows(TOOL_Y, TOOL_H, render_row, NULL);
    drawn_hash[0] = hs;
    drawn_hash[1] = ha;
    drawn_hash[2] = ht;
    redraw_all = app->overlay == OV_HELP; /* help covers everything: keep it whole */
    app->draw_us = (uint32_t)(esp_timer_get_time() - t0);
}

/* ---------- settings ---------- */

static void settings_mark(void) {
    app->cfg_dirty = true;
    app->cfg_changed_ms = now_ms();
}

static void settings_save_now(void) {
    settings_t *c = &app->cfg;
    c->magic = CFG_MAGIC;
    c->freq[0] = app->band_freq[0];
    c->freq[1] = app->band_freq[1];
    c->band = app->band;
    c->span = app->span;
    c->agc = app->agc;
    c->gain = app->gain;
    c->peak = app->peak_hold;
    c->range = app->range_idx;
    c->wf_speed = app->wf_speed;
    c->flipped = app->flipped;
    c->bright = app->bright_idx;
    c->ref_offset = app->ref_offset_db;
    lcd_wait_idle(); /* no SPI interrupts while the flash cache is off */
    nvs_handle_t h;
    if (nvs_open("espsdr", NVS_READWRITE, &h) == ESP_OK) {
        nvs_set_blob(h, "cfg", c, sizeof(*c));
        nvs_commit(h);
        nvs_close(h);
    }
    app->cfg_dirty = false;
}

static bool settings_load(void) {
    nvs_handle_t h;
    size_t len = sizeof(app->cfg);
    bool ok = false;
    if (nvs_open("espsdr", NVS_READONLY, &h) == ESP_OK) {
        ok = nvs_get_blob(h, "cfg", &app->cfg, &len) == ESP_OK && len == sizeof(app->cfg) &&
             app->cfg.magic == CFG_MAGIC;
        nvs_close(h);
    }
    return ok;
}

/* ---------- the screen to bring back after a power cycle ----------
 * Its own NVS record ("screen"), so "cfg" (and the touch calibration in it)
 * keeps its layout. Saved SAVE_DELAY_MS after the last change. A restore
 * that does not survive SCR_SURVIVE_MS (a crash in a plugin at start) is not
 * tried again: "scr_try" is set before it and cleared once it has lasted. */
#define SCR_MAGIC 0x53435232u /* "SCR2": with the LIST state */
#define SCR_SURVIVE_MS 10000
typedef struct {
    uint32_t magic;
    uint8_t plugin;   /* 0 = the spectrum, else index + 1 in plugins[] */
    uint8_t plug_len; /* bytes of plug[] the plugin wrote */
    uint8_t pad[2];
    int64_t marker_khz;
    uint8_t plug[PLUG_STATE_MAX];
    /* LIST: opened yet, tab, last preset and tool chosen (-1 none), scroll per tab */
    uint8_t list_opened, list_group;
    int16_t list_last, list_last_tool;
    int16_t list_scroll_g[GROUPS];
} screen_t;
static screen_t scr_saved, scr_pending;
static int64_t scr_changed_ms;
static bool scr_try_set;

static void screen_now(screen_t *s) {
    memset(s, 0, sizeof(*s));
    s->magic = SCR_MAGIC;
    for (unsigned i = 0; i < sizeof(plugins) / sizeof(plugins[0]); i++)
        if (plugins[i] == app->plugin) s->plugin = (uint8_t)(i + 1);
    s->marker_khz = app->marker_khz;
    s->list_opened = app->list_opened;
    s->list_group = (uint8_t)app->list_group;
    s->list_last = app->list_last;
    s->list_last_tool = app->list_last_tool;
    memcpy(s->list_scroll_g, app->list_scroll_g, sizeof(s->list_scroll_g));
    if (app->plugin && app->plugin->state_save) {
        size_t n = app->plugin->state_save(s->plug, sizeof(s->plug));
        s->plug_len = (uint8_t)(n > sizeof(s->plug) ? sizeof(s->plug) : n);
    }
}

static void screen_write(const screen_t *s, int try_flag) {
    lcd_wait_idle(); /* no SPI interrupts while the flash cache is off */
    nvs_handle_t h;
    if (nvs_open("espsdr", NVS_READWRITE, &h) != ESP_OK) return;
    if (s) nvs_set_blob(h, "screen", s, sizeof(*s));
    if (try_flag >= 0) nvs_set_u8(h, "scr_try", (uint8_t)try_flag);
    nvs_commit(h);
    nvs_close(h);
}

/* every frame: save the screen once it has stayed changed for a while */
static void screen_poll(void) {
    int64_t t = now_ms();
    if (scr_try_set && t > SCR_SURVIVE_MS) {
        scr_try_set = false;
        screen_write(NULL, 0);
    }
    screen_t s;
    screen_now(&s);
    if (memcmp(&s, &scr_pending, sizeof(s))) {
        scr_pending = s;
        scr_changed_ms = t;
    }
    if (memcmp(&scr_pending, &scr_saved, sizeof(s)) && t - scr_changed_ms > SAVE_DELAY_MS) {
        screen_write(&scr_pending, -1);
        scr_saved = scr_pending;
    }
}

static void plugin_enter(const plugin_t *p);

static void screen_restore(void) {
    screen_t s;
    size_t len = sizeof(s);
    uint8_t tries = 0;
    bool ok = false;
    nvs_handle_t h;
    if (nvs_open("espsdr", NVS_READONLY, &h) == ESP_OK) {
        ok = nvs_get_blob(h, "screen", &s, &len) == ESP_OK && len == sizeof(s) && s.magic == SCR_MAGIC;
        nvs_get_u8(h, "scr_try", &tries);
        nvs_close(h);
    }
    if (ok && tries) {
        ESP_LOGW(TAG, "the last screen restore did not last: starting on the spectrum");
        ok = false;
    }
    if (ok) {
        bool plug = s.plugin && s.plugin <= sizeof(plugins) / sizeof(plugins[0]);
        if (plug) {
            screen_write(NULL, 1);
            scr_try_set = true;
        }
        app->marker_khz = s.marker_khz;
        app->list_opened = s.list_opened && s.list_group < GROUPS;
        if (app->list_opened) app->list_group = s.list_group;
        app->list_last = s.list_last < PRESET_COUNT ? s.list_last : -1;
        app->list_last_tool = s.list_last_tool < PLUGIN_COUNT ? s.list_last_tool : -1;
        for (int g = 0; g < GROUPS; g++) app->list_scroll_g[g] = s.list_scroll_g[g] > 0 ? s.list_scroll_g[g] : 0;
        if (plug) {
            const plugin_t *p = plugins[s.plugin - 1];
            plugin_enter(p);
            if (app->plugin == p && p->state_load && s.plug_len)
                p->state_load(s.plug, s.plug_len <= sizeof(s.plug) ? s.plug_len : sizeof(s.plug));
        }
        ESP_LOGI(TAG, "screen restored: %s", app->plugin ? app->plugin->name : "spectrum");
    }
    /* the NVS record stays as it was until the screen changes: a skipped
     * restore is tried again at the next start */
    if (tries && !scr_try_set) screen_write(NULL, 0);
    screen_now(&scr_saved);
    scr_pending = scr_saved;
}

/* ---------- radio control ---------- */

static void apply_gain(void) {
    unsigned code = app->gain;
    if (!app->agc && code > sdr_gain_max()) code = app->gain = sdr_gain_max();
    if (!sdr_gain_set(!app->agc, code)) show_message("GAIN ERR");
}

static void apply_bandwidth(void) {
    sdr_bandwidth(sweeping() ? 0 : spans[app->span].bw_mhz);
}

static void set_target(int mhz) {
    if (mhz < FREQ_MIN) mhz = FREQ_MIN;
    if (mhz > FREQ_MAX) mhz = FREQ_MAX;
    if ((unsigned)mhz != app->target_mhz) {
        app->target_mhz = (unsigned)mhz;
        app->last_freq_change_ms = now_ms();
        int b = band_of(app->target_mhz);
        app->band = b;
        app->band_freq[b] = app->target_mhz;
        build_view();
        settings_mark();
    }
}

static void retune_if_due(bool holding) {
    if (sweeping() || app->target_mhz == app->tuned_mhz) return;
    int64_t t = now_ms();
    if (t - app->last_freq_change_ms < TUNE_SETTLE_MS && !(holding && t - app->last_tune_ms >= TUNE_EVERY_MS)) return;
    int64_t t0 = esp_timer_get_time();
    unsigned old = app->tuned_mhz;
    if (!sdr_tune(app->target_mhz)) {
        show_message("OUT OF RANGE");
        app->target_mhz = app->tuned_mhz;
        build_view();
        return;
    }
    ESP_LOGI(TAG, "tuned %u MHz in %lld us", app->target_mhz, (long long)(esp_timer_get_time() - t0));
    app->tuned_mhz = app->target_mhz;
    app->last_tune_ms = now_ms();
    view_shift((int)app->tuned_mhz - (int)old);
    build_view();
}

static void sweep_begin(void) {
    const band_t *b = &bands[app->band];
    app->sweep_steps = (int)((b->sweep_hi - b->sweep_lo + SWEEP_STEP - 1) / SWEEP_STEP);
    app->sweep_step = 0;
}

static void set_span(int span) {
    if (span == app->span) return;
    bool was_sweep = sweeping();
    app->span = span;
    if (sweeping()) {
        sweep_begin();
    } else if (was_sweep) {
        /* back to a single capture: retune to the target now */
        sdr_tune(app->target_mhz);
        app->tuned_mhz = app->target_mhz;
    }
    apply_bandwidth();
    view_reset();
    build_view();
    settings_mark();
}

static void set_band(int band) {
    app->band = band;
    if (sweeping()) {
        sweep_begin();
        view_reset();
        build_view();
    } else {
        unsigned f = app->band_freq[band] ? app->band_freq[band] : bands[band].def_mhz;
        set_target((int)f);
        app->last_freq_change_ms = 0; /* tune now */
        view_reset();
    }
    settings_mark();
}

static void centre_on(int64_t khz) {
    if (sweeping()) {
        app->target_mhz = (unsigned)((khz + 500) / 1000);
        app->band = band_of(app->target_mhz);
        set_span(0);
    } else {
        set_target((int)((khz + 500) / 1000));
        app->last_freq_change_ms = 0;
    }
}

static void apply_preset(int idx) {
    const preset_t *p = &presets[idx];
    if (p->span == SPAN_SWEEP) {
        app->band = band_of(p->mhz);
        if (sweeping()) {
            sweep_begin();
            view_reset();
            build_view();
        } else {
            set_span(SPAN_SWEEP);
        }
    } else {
        app->target_mhz = app->tuned_mhz; /* set_span may retune from a sweep */
        set_target((int)p->mhz);
        if (p->span != app->span) set_span(p->span);
        app->last_freq_change_ms = 0;
    }
    show_message(p->name);
}

/* ---------- plugins ---------- */

static void plugin_enter(const plugin_t *p) {
    if (!p->start()) {
        show_message("NO MEMORY");
        return;
    }
    app->plugin = p;
    app->plug_bw = -1;
    app->paused = false;
    app->capture_errors = 0;
    redraw_all = true;
    ESP_LOGI(TAG, "plugin %s, heap %u, psram %u", p->name, (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM));
}

static void plugin_exit(void) {
    if (!app->plugin) return;
    app->plugin->stop();
    app->plugin = NULL;
    app->paused = false;
    apply_gain(); /* a plugin may have fixed the gain (ui_gain_fixed) */
    sdr_tune(app->target_mhz);
    app->tuned_mhz = app->target_mhz;
    apply_bandwidth();
    if (sweeping()) sweep_begin();
    view_reset();
    build_view();
    redraw_all = true;
}

void ui_exit_plugin(void) {
    plugin_exit();
}

/* Clicks: LEDC timer and channel 1 on the speaker (0 is the backlight), cut
 * off by a one-shot timer. */
static esp_timer_handle_t click_timer;
static void click_end(void *arg) {
    (void)arg;
    ledc_stop(LEDC_LOW_SPEED_MODE, LEDC_CHANNEL_1, 0);
}
void ui_click(unsigned hz, unsigned ms) {
    if (!click_timer) {
        ledc_timer_config_t tc = {.speed_mode = LEDC_LOW_SPEED_MODE, .timer_num = LEDC_TIMER_1,
                                  .duty_resolution = LEDC_TIMER_10_BIT, .freq_hz = 1000, .clk_cfg = LEDC_AUTO_CLK};
        ledc_channel_config_t cc = {.speed_mode = LEDC_LOW_SPEED_MODE, .channel = LEDC_CHANNEL_1,
                                    .timer_sel = LEDC_TIMER_1, .gpio_num = CYD_SPEAKER, .duty = 0};
        esp_timer_create_args_t ta = {.callback = click_end, .name = "click"};
        if (ledc_timer_config(&tc) != ESP_OK || ledc_channel_config(&cc) != ESP_OK ||
            esp_timer_create(&ta, &click_timer) != ESP_OK) {
            click_timer = NULL;
            return;
        }
    }
    esp_timer_stop(click_timer);
    ledc_set_freq(LEDC_LOW_SPEED_MODE, LEDC_TIMER_1, hz < 100 ? 100 : hz);
    ledc_set_duty(LEDC_LOW_SPEED_MODE, LEDC_CHANNEL_1, 512);
    ledc_update_duty(LEDC_LOW_SPEED_MODE, LEDC_CHANNEL_1);
    esp_timer_start_once(click_timer, (uint64_t)ms * 1000);
}
void ui_click_off(void) {
    if (!click_timer) return;
    esp_timer_stop(click_timer);
    click_end(NULL);
}

void ui_gain_fixed(unsigned code) {
    if (app->agc) sdr_gain_set(true, code > sdr_gain_max() ? sdr_gain_max() : code);
}

/* Capture for the plugin until its frame time is used up. */
static void plugin_pass(void) {
    const plugin_t *p = app->plugin;
    if (app->paused) return;
    int64_t t0 = esp_timer_get_time();
    uint32_t cap_us = 0;
    do {
        plug_capture_t c = {0};
        if (!p->plan(&c)) break;
        if (c.n < 256 || c.n > SAMPLES) c.n = SAMPLES;
        if (c.mhz != app->tuned_mhz) {
            if (!sdr_tune(c.mhz)) {
                p->process(NULL, &c, esp_timer_get_time());
                continue;
            }
            app->tuned_mhz = c.mhz;
        }
        if ((int)c.bw_mhz != app->plug_bw) {
            sdr_bandwidth(c.bw_mhz);
            app->plug_bw = (int)c.bw_mhz;
        }
        lcd_wait_idle();
        const uint32_t *s = NULL;
        uint32_t us = 0;
        int64_t c0 = esp_timer_get_time();
        sdr_status_t st = sdr_capture(c.n, c.rate, &s, &us);
        int64_t c1 = esp_timer_get_time();
        cap_us += (uint32_t)(c1 - c0);
        if (st != SDR_OK) {
            app->capture_errors++;
            s = NULL;
        }
        p->process(s, &c, c1);
        if (!app->plugin) return; /* the plugin closed itself */
    } while (esp_timer_get_time() - t0 < (int64_t)p->frame_us);
    app->capture_us = cap_us;
    app->dsp_us = (uint32_t)(esp_timer_get_time() - t0) - cap_us;
}

/* ---------- popups ---------- */

static void popup_layout(int cols, int bw, int bh, int scale) {
    popup_t *p = &app->pop;
    p->cols = cols;
    p->bw = bw;
    p->bh = bh;
    p->scale = scale;
    int rows = (p->n + cols - 1) / cols;
    p->x0 = (W - cols * bw) / 2;
    p->y0 = TOOL_Y - 6 - rows * bh;
}

static void open_span_popup(void) {
    popup_t *p = &app->pop;
    p->kind = POP_SPAN;
    p->title = "SPAN (SAMPLE RATE)";
    p->n = 0;
    for (int i = 0; i < SPAN_COUNT; i++) {
        snprintf(p->label[p->n], sizeof(p->label[0]), "%uM", spans[i].msps);
        p->value[p->n++] = i;
    }
    snprintf(p->label[p->n], sizeof(p->label[0]), "SWEEP");
    p->value[p->n++] = SPAN_SWEEP;
    p->sel = app->span;
    popup_layout(4, 72, 34, 2);
    app->overlay = OV_POPUP;
}

static void open_gain_popup(void) {
    popup_t *p = &app->pop;
    p->kind = POP_GAIN;
    p->title = "RECEIVER GAIN (PHY INDEX, NOT DB)";
    p->n = 0;
    snprintf(p->label[0], sizeof(p->label[0]), "AGC");
    p->value[p->n++] = -1;
    p->sel = app->agc ? 0 : -1;
    unsigned max = sdr_gain_max();
    for (unsigned g = 10; g <= max && p->n < POP_MAX; g += 10) {
        if (!app->agc && app->gain == g) p->sel = p->n;
        snprintf(p->label[p->n], sizeof(p->label[0]), "%u", g);
        p->value[p->n++] = (int)g;
    }
    if (max % 10 && p->n < POP_MAX) {
        if (!app->agc && app->gain == max) p->sel = p->n;
        snprintf(p->label[p->n], sizeof(p->label[0]), "%u", max);
        p->value[p->n++] = (int)max;
    }
    popup_layout(5, 60, 34, 2);
    app->overlay = OV_POPUP;
}

static void fill_menu_labels(void) {
    popup_t *p = &app->pop;
    snprintf(p->label[0], sizeof(p->label[0]), "%s", app->paused ? "RESUME" : "PAUSE");
    snprintf(p->label[1], sizeof(p->label[0]), "SCREENSHOT");
    snprintf(p->label[2], sizeof(p->label[0]), "MKR TO PEAK");
    snprintf(p->label[3], sizeof(p->label[0]), "RANGE %uDB", range_choices[app->range_idx]);
    snprintf(p->label[4], sizeof(p->label[0]), "WF %s", wf_speed_names[app->wf_speed]);
    snprintf(p->label[5], sizeof(p->label[0]), "LIGHT %u%%", bright_choices[app->bright_idx]);
    snprintf(p->label[6], sizeof(p->label[0]), "FLIP SCREEN");
    snprintf(p->label[7], sizeof(p->label[0]), "TOUCH CAL");
    snprintf(p->label[8], sizeof(p->label[0]), "WI-FI SETUP");
    snprintf(p->label[9], sizeof(p->label[0]), "HELP");
}

static void open_menu_popup(void) {
    popup_t *p = &app->pop;
    p->kind = POP_MENU;
    p->title = "MENU";
    p->n = 10;
    p->sel = -1;
    fill_menu_labels();
    popup_layout(3, 100, 30, 1);
    app->overlay = OV_POPUP;
}

static void take_screenshot(void);
static void take_screenshot_to(bool sd, bool overlays);
static void touch_calibrate(void);

static void marker_to_peak(void) {
    int best = -1;
    for (int x = 0; x < W; x++) {
        int sx = x + app->shift_px;
        if (sx < 0 || sx >= W || !app->col_valid[sx]) continue;
        if (!sweeping() && (x > W / 2 - 3 && x < W / 2 + 3)) continue; /* the DC notch */
        if (best < 0 || app->col_q4[sx] > app->col_q4[best + app->shift_px]) best = x;
    }
    if (best >= 0) app->marker_khz = x_to_khz(best);
}

static void popup_pick(int i) {
    popup_t *p = &app->pop;
    switch (p->kind) {
    case POP_SPAN:
        set_span(p->value[i]);
        app->overlay = OV_NONE;
        break;
    case POP_GAIN:
        if (p->value[i] < 0) {
            app->agc = true;
        } else {
            app->agc = false;
            app->gain = (unsigned)p->value[i];
        }
        apply_gain();
        view_reset();
        settings_mark();
        app->overlay = OV_NONE;
        break;
    case POP_MENU:
        switch (i) {
        case 0:
            app->paused = !app->paused;
            app->overlay = OV_NONE;
            break;
        case 1:
            app->overlay = OV_NONE;
            take_screenshot();
            break;
        case 2:
            marker_to_peak();
            app->overlay = OV_NONE;
            break;
        case 3:
            app->range_idx = (app->range_idx + 1) % 3;
            settings_mark();
            break;
        case 4:
            app->wf_speed = (app->wf_speed + 1) % 3;
            settings_mark();
            break;
        case 5:
            app->bright_idx = (app->bright_idx + 1) % 4;
            lcd_backlight((int)bright_choices[app->bright_idx]);
            settings_mark();
            break;
        case 6:
            app->flipped = !app->flipped;
            lcd_wait_idle();
            lcd_set_flipped(app->flipped);
            touch_set_flipped(app->flipped);
            redraw_all = true;
            settings_mark();
            app->overlay = OV_NONE;
            break;
        case 7:
            app->overlay = OV_NONE;
            touch_calibrate();
            break;
        case 8:
            app->overlay = OV_NONE;
            plugin_enter(&plugin_setup);
            break;
        case 9: app->overlay = OV_HELP; break;
        }
        if (app->overlay == OV_POPUP) fill_menu_labels();
        break;
    }
}

/* ---------- keypad ---------- */

static void keypad_press(int k) {
    size_t len = strlen(app->key_buf);
    const char *key = keys[k];
    if (isdigit((unsigned char)key[0])) {
        if (len < 4) {
            app->key_buf[len] = key[0];
            app->key_buf[len + 1] = 0;
        }
    } else if (!strcmp(key, "DEL")) {
        if (len) app->key_buf[len - 1] = 0;
    } else if (!strcmp(key, "CLR")) {
        app->key_buf[0] = 0;
    } else if (!strcmp(key, "ESC")) {
        app->overlay = OV_NONE;
    } else if (!strcmp(key, "GO")) {
        int mhz = atoi(app->key_buf);
        if (mhz < FREQ_MIN || mhz > FREQ_MAX) {
            show_message("100-6000 MHZ ONLY");
            return;
        }
        app->overlay = OV_NONE;
        if (sweeping()) {
            app->target_mhz = (unsigned)mhz;
            app->band = band_of((unsigned)mhz);
            set_span(0);
        } else {
            set_target(mhz);
            app->last_freq_change_ms = 0;
        }
        if (!tested((unsigned)mhz)) show_message("UNTESTED RANGE");
    }
}

/* ---------- gestures ---------- */

static void plugin_enter(const plugin_t *p);
static void plugin_exit(void);

static void on_tap(int id, int x, int y) {
    if (id >= HIT_TOOL && id < HIT_TOOL + TOOL_N) {
        int i = id - HIT_TOOL;
        bool same = app->overlay == OV_POPUP &&
                    ((i == 0 && app->pop.kind == POP_SPAN) || (i == 1 && app->pop.kind == POP_GAIN) ||
                     (i == 5 && app->pop.kind == POP_MENU));
        if (same || (i == 4 && app->overlay == OV_LIST)) {
            app->overlay = OV_NONE;
            return;
        }
        app->overlay = OV_NONE;
        switch (i) {
        case 0: open_span_popup(); break;
        case 1: open_gain_popup(); break;
        case 2:
            app->peak_hold = !app->peak_hold;
            peaks_clear();
            settings_mark();
            break;
        case 3: set_band(1 - app->band); break;
        case 4:
            app->overlay = OV_LIST;
            if (!app->list_opened) { /* the first time: the tab of the band in use */
                app->list_opened = true;
                app->list_group = sweeping() ? app->band : band_of(app->target_mhz);
            }
            app->list_scroll = app->list_scroll_g[app->list_group % GROUPS];
            break;
        case 5: open_menu_popup(); break;
        }
        return;
    }
    if (id >= HIT_POP && id < HIT_POP + POP_MAX) {
        popup_pick(id - HIT_POP);
        return;
    }
    if (id >= HIT_KEY && id < HIT_KEY + 16) {
        keypad_press(id - HIT_KEY);
        return;
    }
    if (id >= HIT_LIST && id < HIT_LIST + PRESET_COUNT) {
        app->overlay = OV_NONE;
        app->list_last = (int16_t)(id - HIT_LIST);
        apply_preset(id - HIT_LIST);
        return;
    }
    if (id >= HIT_TAB && id < HIT_TAB + GROUPS) {
        app->list_scroll_g[app->list_group % GROUPS] = (int16_t)app->list_scroll;
        app->list_group = id - HIT_TAB;
        app->list_scroll = app->list_scroll_g[app->list_group];
        return;
    }
    if (id >= HIT_PLUGLIST && id < HIT_PLUGLIST + PLUGIN_COUNT) {
        app->overlay = OV_NONE;
        app->list_last_tool = (int16_t)(id - HIT_PLUGLIST);
        plugin_enter(plugins[id - HIT_PLUGLIST]);
        return;
    }
    if (id >= HIT_PLUG && id < HIT_PLUG + 100) {
        if (app->plugin) app->plugin->tap(id - HIT_PLUG, x, y);
        return;
    }
    switch (id) {
    case HIT_BACK: plugin_exit(); return;
    case HIT_CLOSE: app->overlay = OV_NONE; return;
    case HIT_FREQ:
        app->overlay = OV_KEYPAD;
        app->key_buf[0] = 0;
        return;
    case HIT_REF:
        app->ref_offset_db = 0;
        settings_mark();
        show_message("AUTO REFERENCE");
        return;
    case HIT_RUN: app->paused = !app->paused; return;
    case HIT_PLOT: {
        if (app->overlay != OV_NONE) {
            app->overlay = OV_NONE; /* tap outside a popup closes it */
            return;
        }
        int mx = app->marker_khz ? khz_to_x(app->marker_khz) : -100;
        if (mx >= 0 && abs(mx - x) <= 8)
            app->marker_khz = 0;
        else
            app->marker_khz = x_to_khz(x);
        (void)y;
        return;
    }
    default:
        if (app->overlay == OV_POPUP && id == HIT_NONE) return;
        return;
    }
}

static void gesture_update(bool touched, int x, int y) {
    typeof(app->g) *g = &app->g;
    int64_t t = now_ms();
    /* Resistive panels flicker at the edges of a press: need two polls to
     * start or end one. */
    if (touched) {
        g->up_count = 0;
        if (!g->down && ++g->down_count < 2) return;
    } else {
        g->down_count = 0;
        if (g->down && ++g->up_count < 2) return;
    }
    if (touched && !g->down) {
        g->down = true;
        g->x0 = g->x = x;
        g->y0 = g->y = y;
        g->t0 = t;
        g->hit = hit_test(x, y);
        g->mode = G_PENDING;
        g->start_khz = app->target_mhz * 1000LL;
        g->start_ref = app->ref_offset_db;
        g->start_scroll = app->list_scroll;
        g->zoom_done = 0;
        app->hit_pressed = g->hit != HIT_PLOT ? g->hit : HIT_NONE;
        return;
    }
    if (touched && g->down) {
        g->x = x;
        g->y = y;
        int dx = x - g->x0, dy = y - g->y0;
        if (g->mode == G_PENDING) {
            if (abs(dx) >= DRAG_START_PX || abs(dy) >= DRAG_START_PX) {
                bool horiz = abs(dx) > abs(dy);
                if (app->overlay == OV_LIST && g->y0 >= LIST_Y0 && g->y0 < TOOL_Y)
                    g->mode = horiz ? G_HELD : G_LIST_DRAG;
                else if (g->hit == HIT_PLOT && app->overlay == OV_NONE)
                    g->mode = horiz ? (sweeping() ? G_HELD : G_PAN) : (g->y0 < AXIS_Y ? G_REF : G_ZOOM);
                else
                    g->mode = G_HELD; /* a drag off a button cancels it */
                app->hit_pressed = HIT_NONE;
            } else if (g->hit == HIT_PLOT && app->overlay == OV_NONE && t - g->t0 >= LONG_PRESS_MS) {
                centre_on(x_to_khz(g->x0));
                show_message("CENTRED");
                g->mode = G_HELD;
            }
        }
        switch (g->mode) {
        case G_PAN: {
            int64_t khz = g->start_khz - (int64_t)dx * app->view_span_khz / W;
            set_target((int)((khz + 500) / 1000));
            break;
        }
        case G_REF: {
            /* the trace follows the finger: down = trace down */
            int ref = g->start_ref + dy * (int)range_choices[app->range_idx] / SPEC_H;
            if (ref != app->ref_offset_db) {
                app->ref_offset_db = ref;
                settings_mark();
            }
            break;
        }
        case G_ZOOM: {
            int steps = -dy / ZOOM_STEP_PX; /* up = zoom in */
            while (g->zoom_done < steps) {
                if (sweeping())
                    centre_on(x_to_khz(W / 2));
                else if (app->span < SPAN_COUNT - 1)
                    set_span(app->span + 1);
                g->zoom_done++;
            }
            while (g->zoom_done > steps) {
                if (!sweeping()) set_span(app->span > 0 ? app->span - 1 : SPAN_SWEEP);
                g->zoom_done--;
            }
            break;
        }
        case G_LIST_DRAG: app->list_scroll = g->start_scroll - dy; break;
        default: break;
        }
        return;
    }
    if (!touched && g->down) {
        g->down = false;
        int id = app->hit_pressed;
        app->hit_pressed = HIT_NONE;
        if (g->mode == G_PENDING) {
            int now_id = hit_test(g->x, g->y);
            if (g->hit == HIT_PLOT || now_id == id || g->hit == HIT_NONE || g->hit == HIT_CLOSE)
                on_tap(g->hit, g->x0, g->y0);
        }
        if (g->mode == G_PAN) app->last_freq_change_ms = now_ms() - TUNE_SETTLE_MS; /* tune at once */
        g->mode = G_IDLE;
    }
}

/* ---------- screenshot ---------- */

static void shot_row(int y, uint16_t *row) {
    render_row(y, row, NULL);
}

/* Saved to the SD card as /screenshots/esp-sdr_NNN.png and, when a PC is
 * listening on USB, also sent to tools/cyd_screenshot.py as one hex line per
 * row of big-endian RGB565. */
static void take_screenshot_to(bool sd, bool overlays) {
    static uint16_t row[W];
    static char *hex; /* PSRAM: no static RAM to spare */
    if (!hex) hex = heap_caps_malloc(W * 4 + 1, MALLOC_CAP_SPIRAM);
    if (!hex) return;
    static const char digits[] = "0123456789abcdef";
    bool paused = app->paused;
    app->paused = false; /* the picture shows the view, not the PAUSED label */
    app->msg_until_ms = 0;
    overlay_t ov = app->overlay;
    if (!overlays) app->overlay = OV_NONE; /* the view, not the menu that took the picture */
    build_ui();
    app->paused = paused;
    app->overlay = ov;
    build_wf_lut();
    lcd_wait_idle();
    char name[32];
    bool saved = sd && sd_save_screenshot(W, H, shot_row, name, sizeof(name));
    if (usb_serial_jtag_is_connected()) {
        printf("\nCYD-SHOT BEGIN %d %d\n", W, H);
        for (int y = 0; y < H; y++) {
            render_row(y, row, NULL);
            const uint8_t *p = (const uint8_t *)row;
            for (int i = 0; i < W * 2; i++) {
                hex[2 * i] = digits[p[i] >> 4];
                hex[2 * i + 1] = digits[p[i] & 15];
            }
            hex[W * 4] = 0;
            printf("CYD-SHOT %d %s\n", y, hex);
        }
        printf("CYD-SHOT END\n");
        fflush(stdout);
    }
    if (saved) {
        char m[28];
        snprintf(m, sizeof(m), "SAVED %.11s", name + 8); /* "SAVED 007.PNG" */
        for (char *c = m; *c; c++) *c = (char)toupper((unsigned char)*c);
        show_message(m);
    } else {
        show_message(usb_serial_jtag_is_connected() ? "SENT TO USB" : "NO SD CARD");
    }
    redraw_all = true;
}

static void take_screenshot(void) {
    take_screenshot_to(true, false);
}

/* ---------- USB commands ----------
 *
 * The native USB port carries the log; the PC can also send commands, one per
 * line (tools/cyd_usb.py). Replies are lines starting with "CYD-".
 *
 *   shot         screenshot to the PC (CYD-SHOT lines, as the BOOT key sends)
 *   shotsd       the same, and also save it on the SD card
 *   ls [dir]     list a directory of the SD card
 *   get <path>   send a file from the SD card (hex lines, CRC-32 at the end)
 *   tap <x> <y>  tap the screen there
 *   info         version, plugin, frequency
 *   shot ui      screenshot with the open LIST / popup / keypad
 *   ident <mhz> [save]  identify a signal as the FPV plugin does
 *   iq <mhz> [20|80]    one raw capture (CYD-IQ lines)
 *   wifichan            WI-FI CHANNELS statistics (CYD-WCH lines)
 *   wifiwatch           WI-FI WATCH state and events (CYD-WW lines)
 *   survey              SURVEY state (CYD-SV line)
 *   identcell <cell>    FPV VIDEO scan: identify that cell (A7) now, busy or not
 *
 * The ESP32-C5 has only the USB serial/JTAG port (no USB device stack), so the
 * card cannot appear as a USB drive; this is the way to get files off it. The
 * port is polled from the main loop without a driver: its 64-byte receive
 * FIFO holds a command until the next pass. */


/* ---------- evidence log in flash ----------
 *
 * Partition "log" (2 MB after the app). Records are text lines "file|line\n",
 * appended; the end is the first erased (0xff) byte. Each 4 KB sector is
 * erased just before the first write into it, so "logclear" only has to erase
 * the first one. Writes wait for the display bus to go idle (the flash cache
 * is off while writing). */

#include "esp_partition.h"

static const esp_partition_t *log_part;
static uint32_t log_end; /* next free byte */
#define LOG_BUF 4096
static char *log_buf; /* PSRAM: internal static RAM is full */
static size_t log_fill;
static int64_t log_flush_ms;
static bool log_full;

static void log_init(void) {
    log_part = esp_partition_find_first(ESP_PARTITION_TYPE_DATA, 0x40, "log");
    log_buf = heap_caps_malloc(LOG_BUF, MALLOC_CAP_SPIRAM);
    if (!log_buf) log_part = NULL;
    if (!log_part) {
        ESP_LOGW(TAG, "no log partition");
        return;
    }
    /* first sector that starts erased, then the end inside the one before */
    uint32_t sec = 0, nsec = log_part->size / 4096;
    uint8_t b;
    for (; sec < nsec; sec++) {
        esp_partition_read(log_part, sec * 4096, &b, 1);
        if (b == 0xff) break;
    }
    log_end = sec * 4096;
    if (sec > 0) {
        uint8_t buf[256];
        uint32_t base = (sec - 1) * 4096;
        log_end = base;
        for (uint32_t off = 0; off < 4096; off += sizeof(buf)) {
            esp_partition_read(log_part, base + off, buf, sizeof(buf));
            uint32_t k = 0;
            while (k < sizeof(buf) && buf[k] != 0xff) k++;
            log_end = base + off + k;
            if (k < sizeof(buf)) break;
        }
    }
    log_full = log_end >= log_part->size;
    ESP_LOGI(TAG, "log: %u of %u bytes used", (unsigned)log_end, (unsigned)log_part->size);
}

static void log_flush(void) {
    log_flush_ms = now_ms();
    if (!log_part || !log_fill) return;
    lcd_wait_idle();
    size_t done = 0;
    while (done < log_fill && !log_full) {
        if (log_end % 4096 == 0 && esp_partition_erase_range(log_part, log_end, 4096) != ESP_OK) break;
        size_t room = 4096 - log_end % 4096, n = log_fill - done < room ? log_fill - done : room;
        if (log_end + n > log_part->size) n = log_part->size - log_end;
        if (esp_partition_write(log_part, log_end, log_buf + done, n) != ESP_OK) break;
        log_end += n;
        done += n;
        log_full = log_end >= log_part->size;
    }
    log_fill = 0;
}

bool ui_log_append(const char *file, const char *line) {
    if (!log_part || log_full) return false;
    size_t need = strlen(file) + strlen(line) + 2;
    if (need > LOG_BUF) return false;
    if (log_fill + need > LOG_BUF) log_flush();
    log_fill += (size_t)snprintf(log_buf + log_fill, LOG_BUF - log_fill, "%s|%s\n", file, line);
    return true;
}

static void log_poll(void) {
    if (log_fill && now_ms() - log_flush_ms > 5000) log_flush();
}

static void usb_reply_log(void) {
    log_flush();
    if (!log_part) {
        printf("CYD-ERR no log partition\n");
        return;
    }
    printf("CYD-LOG BEGIN %u\n", (unsigned)log_end);
    static char *buf;
    if (!buf) buf = heap_caps_malloc(512 + 3072, MALLOC_CAP_SPIRAM);
    if (!buf) {
        printf("CYD-ERR no memory\n");
        return;
    }
    char *line = buf + 512;
    size_t ll = 0;
    for (uint32_t off = 0; off < log_end; off += 512) {
        uint32_t n = log_end - off < 512 ? log_end - off : 512;
        esp_partition_read(log_part, off, buf, n);
        for (uint32_t i = 0; i < n; i++) {
            if (buf[i] == '\n' || ll == 3071) {
                line[ll] = 0;
                printf("CYD-LOG %s\n", line);
                ll = 0;
            } else {
                line[ll++] = buf[i];
            }
        }
    }
    printf("CYD-LOG END\n");
    fflush(stdout);
}

static void usb_log_clear(void) {
    log_fill = 0;
    if (!log_part) return;
    lcd_wait_idle();
    /* every sector holding data: a later boot finds the end at the first erased sector */
    uint32_t used = (log_end + 4095) / 4096 * 4096;
    if (!used) used = 4096;
    esp_partition_erase_range(log_part, 0, used);
    log_end = 0;
    log_full = false;
    printf("CYD-OK log cleared\n");
}

static void usb_reply_file(const char *path) {
    char full[96];
    snprintf(full, sizeof(full), "/sd/%s", path[0] == '/' ? path + 1 : path);
    lcd_wait_idle();
    if (!sd_card_ready()) {
        printf("CYD-ERR no sd card\n");
        return;
    }
    FILE *f = fopen(full, "rb");
    if (!f) {
        printf("CYD-ERR cannot open %s\n", full);
        return;
    }
    fseek(f, 0, SEEK_END);
    long size = ftell(f);
    fseek(f, 0, SEEK_SET);
    printf("CYD-FILE BEGIN %ld %s\n", size, path);
    static uint8_t buf[256];
    static char hex[sizeof(buf) * 2 + 1];
    static const char digits[] = "0123456789abcdef";
    uint32_t crc = 0;
    size_t n;
    while ((n = fread(buf, 1, sizeof(buf), f)) > 0) {
        crc = esp_rom_crc32_le(crc, buf, n);
        for (size_t i = 0; i < n; i++) {
            hex[2 * i] = digits[buf[i] >> 4];
            hex[2 * i + 1] = digits[buf[i] & 15];
        }
        hex[2 * n] = 0;
        printf("CYD-FILE %s\n", hex);
    }
    fclose(f);
    printf("CYD-FILE END %08lx\n", (unsigned long)crc);
    fflush(stdout);
}

static void usb_reply_ls(const char *dir) {
    char full[96];
    snprintf(full, sizeof(full), "/sd/%s", dir[0] == '/' ? dir + 1 : dir);
    lcd_wait_idle();
    if (!sd_card_ready()) {
        printf("CYD-ERR no sd card\n");
        return;
    }
    DIR *d = opendir(full);
    if (!d) {
        printf("CYD-ERR cannot list %s\n", full);
        return;
    }
    struct dirent *e;
    while ((e = readdir(d)) != NULL) {
        char p[400];
        struct stat sb;
        snprintf(p, sizeof(p), "%s/%s", full, e->d_name);
        bool isdir = e->d_type == DT_DIR;
        long size = (!isdir && stat(p, &sb) == 0) ? (long)sb.st_size : 0;
        printf("CYD-LS %ld %s%s\n", size, e->d_name, isdir ? "/" : "");
    }
    closedir(d);
    printf("CYD-LS END\n");
    fflush(stdout);
}

/* USB "ident <mhz> [save]": the FPV plugin's identification of a DIGITAL?
 * signal (fpv_ident.h) at any frequency, e.g. on a known Wi-Fi channel. */
static void usb_ident(unsigned mhz, bool save) {
    if (ble_link_open_now()) {
        printf("CYD-ERR busy (phone link window)\n");
        return;
    }
    unsigned old = app->tuned_mhz;
    lcd_wait_idle();
    if (!sdr_tune(mhz)) {
        printf("CYD-ERR cannot tune %u\n", mhz);
        return;
    }
    if (save && !fpv_iq_ready()) {
        printf("CYD-INFO no sd card: not saving\n");
        save = false;
    }
    fpv_ident_t id = {0};
    char names[4][40];
    unsigned rates[4] = {0}, filters[4] = {0};
    uint32_t utcs[4] = {0};
    int nf = 0;
    int64_t t0 = esp_timer_get_time();
    for (int i = 0; i < 4; i++) {
        bool wide = i == 3;
        sdr_bandwidth(wide ? 0 : 24);
        const uint32_t *s = NULL;
        uint32_t us = 0;
        lcd_wait_idle();
        if (sdr_capture(SAMPLES, wide ? SDR_RATE_80M : SDR_RATE_20M, &s, &us) != SDR_OK) {
            printf("CYD-INFO capture %d failed\n", i + 1);
            continue;
        }
        if (wide) {
            fpv_band_width(s, SAMPLES, &id);
        } else {
            fpv_ident_t t = id;
            int64_t o0 = esp_timer_get_time();
            fpv_ofdm_scan(s, SAMPLES, 20000000, sdr_scratch(), &t);
            printf("CYD-INFO ofdm %d: symbol %lu ns corr %u median %u (%lld us)\n", i + 1, (unsigned long)t.tu_ns,
                   t.cp_x1000, t.base_x1000, (long long)(esp_timer_get_time() - o0));
            if (t.tu_ns && (!id.tu_ns || t.cp_x1000 > id.cp_x1000)) {
                id.tu_ns = t.tu_ns;
                id.cp_x1000 = t.cp_x1000;
            }
            if (t.base_x1000 > id.base_x1000) id.base_x1000 = t.base_x1000;
            id.ofdm_done = true;
        }
        if (save) {
            snprintf(names[nf], sizeof(names[nf]), "b%05u_usb_%u_%uM_%d", ble_boot_number(), mhz, wide ? 80 : 20, i + 1);
            if (fpv_iq_data(names[nf], s, SAMPLES)) {
                rates[nf] = wide ? 80000000 : 20000000;
                filters[nf] = wide ? 0 : 24;
                utcs[nf] = gps_utc_now();
                nf++;
            }
        }
    }
    sdr_release();
    fpv_wifi_listen(mhz, 300, &id);
    for (int i = 0; i < nf; i++) {
        fpv_iq_info_t in = {.name = names[i], .rate_hz = rates[i], .mhz = mhz, .n = SAMPLES, .filter_mhz = filters[i],
                            .utc = utcs[i], .cls = "USB IDENT"};
        fpv_iq_meta(&in, &id);
    }
    char vt[96];
    fpv_ident_text(&id, vt, sizeof(vt));
    printf("CYD-IDENT %u MHz: %s | wifi %u ch %u rssi %d frames %u beacons %u wfb %u ssid '%s' | bw %u kHz%s centre %+d"
           " kHz | ofdm %lu ns corr %u median %u | %d files, %lld ms\n",
           mhz, vt, id.wifi, id.wifi_chan, id.wifi_rssi, id.frames, id.beacons, id.wfb, id.ssid, id.bw_khz,
           id.bw_wide ? "+" : "", id.centre_khz, (unsigned long)id.tu_ns, id.cp_x1000, id.base_x1000, nf,
           (long long)((esp_timer_get_time() - t0) / 1000));
    /* back to what the screen was doing */
    if (app->plugin) {
        app->tuned_mhz = mhz;
        app->plug_bw = 0;
    } else {
        sdr_tune(old);
        apply_bandwidth();
    }
}

/* USB "iq <mhz> [20|80]": one raw capture to the PC (CYD-IQ lines of 64 words,
 * 8 hex digits each, as the receiver gives them), for tools/cyd_usb.py to save
 * as SigMF: snapshots without an SD card. 20 MS/s uses the 24 MHz filter as
 * the identification does, 80 MS/s none. */
static void usb_iq(unsigned mhz, unsigned rate_ms) {
    if (ble_link_open_now()) {
        printf("CYD-ERR busy (phone link window)\n");
        return;
    }
    bool wide = rate_ms == 80;
    unsigned old = app->tuned_mhz;
    lcd_wait_idle();
    if (!sdr_tune(mhz)) {
        printf("CYD-ERR cannot tune %u\n", mhz);
        return;
    }
    sdr_bandwidth(wide ? 0 : 24);
    const uint32_t *s = NULL;
    uint32_t us = 0;
    lcd_wait_idle();
    if (sdr_capture(SAMPLES, wide ? SDR_RATE_80M : SDR_RATE_20M, &s, &us) != SDR_OK) {
        printf("CYD-ERR capture failed\n");
    } else {
        printf("\nCYD-IQ BEGIN %u %u %u %u %lu\n", mhz, wide ? 80000000u : 20000000u, wide ? 0u : 24u,
               (unsigned)SAMPLES, (unsigned long)gps_utc_now());
        char hex[64 * 8 + 1];
        for (unsigned i = 0; i < SAMPLES; i += 64) {
            unsigned k = SAMPLES - i < 64 ? SAMPLES - i : 64;
            for (unsigned j = 0; j < k; j++) snprintf(hex + 8 * j, 9, "%08lx", (unsigned long)s[i + j]);
            printf("CYD-IQ %u %s\n", i, hex);
        }
        printf("CYD-IQ END\n");
        if (!wide) { /* the board's own verdict on the same samples, to compare with the PC's */
            fpv_ident_t t = {0};
            fpv_ofdm_scan(s, SAMPLES, 20000000, sdr_scratch(), &t);
            printf("CYD-INFO ofdm: symbol %lu ns corr %u median %u\n", (unsigned long)t.tu_ns, t.cp_x1000,
                   t.base_x1000);
        }
    }
    sdr_release();
    if (app->plugin) {
        app->tuned_mhz = mhz;
        app->plug_bw = 0;
    } else {
        sdr_tune(old);
        apply_bandwidth();
    }
}

static void usb_command(char *line) {
    char *cmd = strtok(line, " \t\r");
    if (!cmd) return;
    char *a1 = strtok(NULL, " \t\r"), *a2 = strtok(NULL, " \t\r");
    if (!strcmp(cmd, "shot") || !strcmp(cmd, "shotsd")) {
        /* "shot ui": with LIST, popups and keypad as they are on the screen */
        take_screenshot_to(!strcmp(cmd, "shotsd"), a1 && !strcmp(a1, "ui"));
    } else if (!strcmp(cmd, "ls")) {
        usb_reply_ls(a1 ? a1 : "");
    } else if (!strcmp(cmd, "get") && a1) {
        usb_reply_file(a1);
    } else if (!strcmp(cmd, "tap") && a1 && a2) {
        int x = atoi(a1), y = atoi(a2);
        int id = hit_test(x, y);
        printf("CYD-OK tap %d %d hit %d\n", x, y, id);
        on_tap(id, x, y);
    } else if (!strcmp(cmd, "log")) {
        usb_reply_log();
    } else if (!strcmp(cmd, "logclear")) {
        usb_log_clear();
    } else if (!strcmp(cmd, "info")) {
        printf("CYD-INFO version %s plugin %s tuned %u target %u paused %d\n", FW_VERSION,
               app->plugin ? app->plugin->name : "-", app->tuned_mhz, app->target_mhz, app->paused);
    } else if (!strcmp(cmd, "gps")) {
        gps_fix_t f;
        uint32_t nf, ns, nq, nc;
        char st[24];
        ble_stats(&nf, &ns, &nq, &nc);
        ble_status_text(st, sizeof(st));
        bool have = gps_get(&f);
        printf("CYD-GPS %s conn %d have %d valid %d lat %ld lon %ld alt %d acc_dm %u age_ms %lu utc %lu mock %d"
               " fixes %lu hits_sent %lu queued %lu connects %lu\n",
               st, ble_connected(), have, have && f.valid, have ? (long)f.lat_e7 : 0L, have ? (long)f.lon_e7 : 0L,
               have ? f.alt_m : 0, have ? f.hacc_dm : 0, have ? (unsigned long)f.age_ms : 0UL,
               (unsigned long)gps_utc_now(), have && f.mock, (unsigned long)nf, (unsigned long)ns,
               (unsigned long)nq, (unsigned long)nc);
    } else if (!strcmp(cmd, "linkwin") && a1 && a2) {
        ble_link_timing((uint32_t)atoi(a1), (uint32_t)atoi(a2));
        printf("CYD-OK linkwin %s %s\n", a1, a2);
    } else if (!strcmp(cmd, "fixnow")) {
        ble_request_fix();
        printf("CYD-OK fixnow\n");
    } else if (!strcmp(cmd, "ident") && a1) {
        usb_ident((unsigned)atoi(a1), a2 && !strcmp(a2, "save"));
    } else if (!strcmp(cmd, "identcell") && a1) {
        if (app->plugin != &plugin_fpv || !fpv_ident_request(a1, false))
            printf("CYD-ERR identcell: open FPV VIDEO on its scan screen, cell like A7\n");
        else
            printf("CYD-OK identcell %s\n", a1);
    } else if (!strcmp(cmd, "wifiwatch")) {
        wifi_watch_usb(a1, a2);
    } else if (!strcmp(cmd, "survey")) {
        survey_usb();
    } else if (!strcmp(cmd, "wifichan")) {
        if (app->plugin != &plugin_wifi)
            printf("CYD-ERR wifichan: open WI-FI CHANNELS first\n");
        else
            wifi_chan_usb_dump();
    } else if (!strcmp(cmd, "iq") && a1) {
        usb_iq((unsigned)atoi(a1), a2 ? (unsigned)atoi(a2) : 20);
    } else if (!strcmp(cmd, "hittest")) {
        ble_hit_t h = {.source = HIT_SRC_FPV, .cls = HIT_PAL, .mhz = 5658, .band = 'R', .chan = 1,
                       .level_db = 30, .detail1 = 99};
        ble_hit(&h);
        printf("CYD-OK hittest\n");
    } else {
        printf("CYD-ERR commands: shot, shotsd, ls [dir], get <path>, tap <x> <y>, log, logclear, info, gps,"
               " fixnow, hittest, linkwin <adv_ms> <max_ms>, ident <mhz> [save],"
               " iq <mhz> [20|80], identcell <cell>, wifichan, wifiwatch, survey\n");
    }
    fflush(stdout);
}

static void usb_poll(void) {
    static char line[96];
    static int len;
    uint8_t buf[64];
    while (usb_serial_jtag_ll_rxfifo_data_available()) {
        int n = usb_serial_jtag_ll_read_rxfifo(buf, sizeof(buf));
        if (n <= 0) break;
        for (int i = 0; i < n; i++) {
            char c = (char)buf[i];
            if (c == '\n' || c == '\r') {
                if (len) {
                    line[len] = 0;
                    len = 0;
                    usb_command(line);
                }
            } else if (len < (int)sizeof(line) - 1) {
                line[len++] = c;
            }
        }
    }
}

/* ---------- touch calibration ---------- */

static int cal_tx, cal_ty, cal_step;
static const char *cal_note;

static void cal_row(int y, uint16_t *row, void *ctx) {
    (void)ctx;
    for (int x = 0; x < W; x++) row[x] = c_panel;
    if (y == cal_ty) {
        for (int x = cal_tx - 12; x <= cal_tx + 12; x++)
            if (x >= 0 && x < W) row[x] = c_peak;
    } else if (y >= cal_ty - 12 && y <= cal_ty + 12 && cal_tx >= 0) {
        row[cal_tx] = c_peak;
    }
    overlay_render_row(y, row);
}

static void cal_screen(int tx, int ty, const char *line) {
    cal_tx = tx;
    cal_ty = ty;
    app->ntext = app->nrect = 0;
    text_center(W / 2, 92, 2, c_accent, "TOUCH CALIBRATION");
    text_center(W / 2, 116, 1, c_text, line);
    if (cal_note) text_center(W / 2, 132, 1, c_warn, cal_note);
    char b[16];
    snprintf(b, sizeof(b), "%d / 4", cal_step + 1);
    text_center(W / 2, 148, 1, c_dim, b);
    lcd_draw_rows(0, H, cal_row, NULL);
    lcd_wait_idle();
}

/* Wait for a firm press, average the raw readings while held, then wait for
 * the release. */
static void cal_point(int *rx, int *ry) {
    for (;;) {
        int n = 0, sx = 0, sy = 0, x, y;
        while (!touch_raw(&x, &y)) vTaskDelay(pdMS_TO_TICKS(10));
        int64_t t0 = now_ms();
        while (now_ms() - t0 < 400) {
            if (touch_raw(&x, &y)) {
                sx += x;
                sy += y;
                n++;
            }
            vTaskDelay(pdMS_TO_TICKS(10));
        }
        int miss = 0;
        while (miss < 5) {
            int a, b;
            miss = touch_raw(&a, &b) ? 0 : miss + 1;
            vTaskDelay(pdMS_TO_TICKS(10));
        }
        if (n >= 10) {
            *rx = sx / n;
            *ry = sy / n;
            return;
        }
    }
}

static void touch_calibrate(void) {
    static const int px[3] = {30, W - 30, W / 2}, py[3] = {30, H / 2, H - 30};
    int sx[3], sy[3], rx[3], ry[3];
    cal_note = NULL;
    for (;;) {
        for (cal_step = 0; cal_step < 3; cal_step++) {
            cal_screen(px[cal_step], py[cal_step], "TAP THE CENTRE OF THE CROSS (STYLUS OR NAIL)");
            cal_point(&rx[cal_step], &ry[cal_step]);
            /* store in the unflipped frame */
            sx[cal_step] = app->flipped ? W - 1 - px[cal_step] : px[cal_step];
            sy[cal_step] = app->flipped ? H - 1 - py[cal_step] : py[cal_step];
        }
        touch_cal_t cal;
        if (!touch_solve_cal(sx, sy, rx, ry, &cal)) {
            cal_note = "POINTS TOO CLOSE - AGAIN";
            continue;
        }
        /* check against a fourth point */
        cal_step = 3;
        int cx = W / 4, cy = H / 4;
        cal_screen(cx, cy, "TAP THE CROSS ONCE MORE TO CHECK");
        int qx, qy;
        cal_point(&qx, &qy);
        float fx = cal.a * qx + cal.b * qy + cal.c, fy = cal.d * qx + cal.e * qy + cal.f;
        if (app->flipped) {
            fx = W - 1 - fx;
            fy = H - 1 - fy;
        }
        if (fabsf(fx - cx) > 18 || fabsf(fy - cy) > 18) {
            ESP_LOGW(TAG, "calibration check off by %.0f,%.0f px", fx - cx, fy - cy);
            cal_note = "CHECK FAILED - AGAIN";
            continue;
        }
        touch_set_cal(&cal);
        app->cfg.cal = cal;
        app->cfg.cal_ok = 1;
        settings_save_now();
        ESP_LOGI(TAG, "touch calibrated: %.4f %.4f %.1f / %.4f %.4f %.1f", cal.a, cal.b, cal.c, cal.d, cal.e, cal.f);
        break;
    }
    cal_tx = -100;
    redraw_all = true;
    show_message("TOUCH CALIBRATED");
}

/* ---------- BOOT key ---------- */

static void boot_key_poll(void) {
    static bool was_down;
    static int64_t t0;
    bool down = gpio_get_level(CYD_BOOT_BTN) == 0;
    int64_t t = now_ms();
    if (down && !was_down) t0 = t;
    if (down && t - t0 >= 4000) show_message("RELEASE: CALIBRATE");
    else if (down && t - t0 >= 1000) show_message("RELEASE: SCREENSHOT");
    if (!down && was_down) {
        int64_t held = t - t0;
        app->msg_until_ms = 0;
        if (held >= 4000)
            touch_calibrate();
        else if (held >= 1000)
            take_screenshot();
        else if (held >= 30)
            app->paused = !app->paused;
    }
    was_down = down;
}

/* ---------- start-up ---------- */

static void splash_row(int y, uint16_t *row, void *ctx) {
    (void)ctx;
    for (int x = 0; x < W; x++) row[x] = c_panel;
    overlay_render_row(y, row);
}

static int64_t splash_ms;

void cyd_early_init(void) {
    /* Big UI buffers in PSRAM when there is some: internal SRAM is short on
     * the C5 (the RF dump owns a 128 KB bank) and Wi-Fi needs it. */
    app = heap_caps_calloc(1, sizeof(app_t), MALLOC_CAP_SPIRAM);
    if (!app) app = heap_caps_calloc(1, sizeof(app_t), MALLOC_CAP_INTERNAL);
    assert(app);
    app->wf = heap_caps_calloc(WF_H, W, MALLOC_CAP_SPIRAM);
    if (!app->wf) app->wf = heap_caps_calloc(WF_H, W, MALLOC_CAP_INTERNAL);
    assert(app->wf);
    colours_init();
    net_init();
    bool have_cfg = settings_load();
    if (!have_cfg) memset(&app->cfg, 0, sizeof(app->cfg));
    app->flipped = have_cfg && app->cfg.flipped;
    app->bright_idx = have_cfg ? app->cfg.bright % 4 : 2;
    lcd_init(app->flipped);
    touch_init();
    touch_set_flipped(app->flipped);
    if (have_cfg && app->cfg.cal_ok) touch_set_cal(&app->cfg.cal);
    gpio_config_t in = {.pin_bit_mask = 1ull << CYD_BOOT_BTN, .mode = GPIO_MODE_INPUT, .pull_up_en = 1};
    gpio_config(&in);
    gpio_config_t spk = {.pin_bit_mask = 1ull << CYD_SPEAKER, .mode = GPIO_MODE_OUTPUT};
    gpio_config(&spk);
    gpio_set_level(CYD_SPEAKER, 0); /* keep the amplifier input quiet */

    app->ntext = app->nrect = 0;
    text_add(20, 18, 4, c_accent, "ESP-SDR");
    text_add(22, 54, 1, c_dim, "SPECTRUM ANALYZER ON THE ESP32-C5 WI-FI RADIO");
    text_add(22, 66, 1, c_dim, "2.4 GHZ AND 5 GHZ  -  NM-CYD-C5  V" FW_VERSION);
    static const char *help[] = {
        "DRAG SIDEWAYS: TUNE",
        "DRAG SPECTRUM UP/DOWN: REFERENCE LEVEL",
        "DRAG WATERFALL UP/DOWN: ZOOM",
        "TAP: MARKER    HOLD: CENTRE THERE",
        "TAP THE FREQUENCY TO TYPE ONE IN",
    };
    for (size_t i = 0; i < sizeof(help) / sizeof(help[0]); i++) text_add(22, 92 + (int)i * 16, 1, c_text, help[i]);
    text_add(22, 200, 1, c_dim, "STARTING RADIO...");
    lcd_draw_rows(0, H, splash_row, NULL);
    lcd_wait_idle();
    lcd_backlight((int)bright_choices[app->bright_idx]);
    splash_ms = now_ms();
}

/* Phone link window: the receiver's forced RX mode blocks Bluetooth, so stop
 * capturing, hand the radio over, and talk to the phone for up to 4 s. */
static void link_window(void) {
    lcd_wait_idle();
    sdr_release();
    ble_link_open();
    while (!ble_link_done()) {
        uint8_t op;
        uint16_t arg;
        if (ble_take_request(&op, &arg)) {
            /* REQ_IDENT_CELL: argument = band letter | channel << 8 */
            uint8_t st = REQ_UNKNOWN;
            if (op == REQ_IDENT_CELL) {
                char cell[3] = {(char)(arg & 0xff), (char)('0' + (arg >> 8)), 0};
                bool ok_cell = (arg >> 8) >= 1 && (arg >> 8) <= 8 && strchr("ABEFRL", cell[0]) && cell[0];
                st = !ok_cell ? REQ_BAD : app->plugin == &plugin_fpv && fpv_ident_request(cell, true) ? REQ_OK
                                                                                                       : REQ_NOT_READY;
            }
            ESP_LOGI(TAG, "phone request %u arg 0x%04x: status %u", op, arg, st);
            ble_request_reply(op, st);
        }
        usb_poll();
        vTaskDelay(pdMS_TO_TICKS(10));
    }
    ble_link_close();
}

void cyd_app_run(void) {
    if (!dsp_init()) {
        ESP_LOGE(TAG, "out of memory for DSP buffers");
        abort();
    }
    build_palette();
    log_init();
    settings_t *c = &app->cfg;
    bool have_cfg = c->magic == CFG_MAGIC;
    app->band_freq[0] = have_cfg && c->freq[0] ? c->freq[0] : bands[0].def_mhz;
    app->band_freq[1] = have_cfg && c->freq[1] ? c->freq[1] : bands[1].def_mhz;
    app->band = have_cfg ? c->band % 2 : 0;
    app->span = have_cfg && c->span <= SPAN_SWEEP ? c->span : 0;
    /* Fixed gain by default: the Wi-Fi packet AGC re-gains on almost every
     * snapshot, which makes the waterfall streaky. */
    app->agc = have_cfg ? c->agc : false;
    app->gain = have_cfg && c->gain ? c->gain : 60;
    app->peak_hold = have_cfg && c->peak;
    app->range_idx = have_cfg ? c->range % 3 : 1;
    app->wf_speed = have_cfg ? c->wf_speed % 3 : 1;
    app->ref_offset_db = have_cfg ? c->ref_offset : 0;
    app->tuned_mhz = app->target_mhz = app->band_freq[app->band];
    app->overlay = OV_NONE;
    app->hit_pressed = HIT_NONE;
    app->list_last = app->list_last_tool = -1;
    if (net_boot_sync() && net_have()) {
        for (int i = 0; i < app->ntext; i++)
            if (!strncmp(app->text[i].s, "STARTING", 8))
                snprintf(app->text[i].s, sizeof(app->text[i].s), "SETTING THE CLOCK OVER WI-FI...");
        lcd_draw_rows(0, H, splash_row, NULL);
        lcd_wait_idle();
        ESP_LOGI(TAG, "clock at start: %s", net_sync_blocking(12000) ? "set" : "not set");
    }
    sdr_tune(app->tuned_mhz);
    apply_bandwidth();
    apply_gain();
    ble_start();
    if (sweeping()) sweep_begin();
    view_reset();
    build_view();
    ESP_LOGI(TAG, "heap free %u, largest %u, psram %u, gain max %u",
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
             (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL),
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM), sdr_gain_max());
    while (now_ms() - splash_ms < 2500) vTaskDelay(pdMS_TO_TICKS(20));
    if (!c->cal_ok) touch_calibrate();
    app->msg_until_ms = 0;
    screen_restore();
    redraw_all = true;

    int64_t last = esp_timer_get_time();
    for (;;) {
        int tx = 0, ty = 0;
        bool touched = touch_read(&tx, &ty);
        gesture_update(touched, tx, ty);
        boot_key_poll();
        usb_poll();
        log_poll();
        if (!(app->plugin && app->plugin->no_link) && ble_link_due(app->plugin != NULL)) link_window();
        if (app->plugin)
            plugin_pass();
        else
            retune_if_due(app->g.mode == G_PAN);
        if (app->plugin) {
            /* the plugin captured; drawn below */
        } else if (!app->paused) {
            int64_t t0 = esp_timer_get_time();
            uint32_t cap_us = 0, dsp_us = 0;
            do {
                const uint32_t *s = NULL;
                uint32_t us = 0;
                unsigned centre = 0;
                if (sweeping()) {
                    centre = bands[app->band].sweep_lo + SWEEP_STEP / 2 + SWEEP_STEP * app->sweep_step;
                    sdr_tune(centre);
                }
                lcd_wait_idle(); /* keep the bus quiet while the modem owns the dump SRAM */
                int64_t c0 = esp_timer_get_time();
                sdr_status_t st = sdr_capture(sweeping() ? SWEEP_SAMPLES : SAMPLES,
                                              sweeping() ? SDR_RATE_80M : spans[app->span].code, &s, &us);
                int64_t c1 = esp_timer_get_time();
                cap_us += (uint32_t)(c1 - c0);
                if (st != SDR_OK) {
                    app->capture_errors++;
                    ESP_LOGW(TAG, "capture failed: %d", (int)st);
                    break;
                }
                app->capture_us = us;
                unsigned segs = spectrum_power(s, sweeping() ? SWEEP_SAMPLES : SAMPLES);
                if (sweeping()) {
                    columns_from_sweep(centre, segs);
                    if (++app->sweep_step >= app->sweep_steps) {
                        app->sweep_step = 0;
                        wf_accumulate();
                        if (app->wf_nacc) wf_push_row(); /* one row per sweep */
                    }
                } else {
                    columns_from_power(segs);
                    wf_accumulate();
                }
                dsp_us += (uint32_t)(esp_timer_get_time() - c1);
            } while (sweeping() && app->sweep_step && esp_timer_get_time() - t0 < SWEEP_FRAME_US);
            app->dsp_us = dsp_us;
            if (cap_us) app->capture_us = cap_us;
            update_scale();
            update_traces();
        } else {
            update_scale();
            update_traces();
        }
        draw_frame();
        if (app->cfg_dirty && now_ms() - app->cfg_changed_ms > SAVE_DELAY_MS) settings_save_now();
        screen_poll();
        int64_t t = esp_timer_get_time();
        float inst = 1e6f / (float)(t - last);
        app->fps = app->fps ? app->fps + 0.1f * (inst - app->fps) : inst;
        last = t;
        static int64_t last_stats;
        if (t - last_stats >= 5000000) {
            last_stats = t;
            int top = -2000;
            for (int x = 0; x < W; x++)
                if (app->col_valid[x] && app->col_q4[x] > top) top = app->col_q4[x];
            ESP_LOGI(TAG,
                     "%u MHz span %u%s, gain %s %u, %.1f fps, capture %u us, dsp %u us, draw %u us, floor %d dB, "
                     "peak %d dB, errors %u, heap %u",
                     app->tuned_mhz, span_mhz(), sweeping() ? " sweep" : "", app->agc ? "agc" : "fixed", app->gain,
                     app->fps, (unsigned)app->capture_us, (unsigned)app->dsp_us, (unsigned)app->draw_us,
                     app->floor_acc / 64, top / 4, app->capture_errors,
                     (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL));
        }
        vTaskDelay(1);
    }
}
