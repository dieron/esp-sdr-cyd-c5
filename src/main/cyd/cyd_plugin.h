#pragma once
/* Plugins: specialised screens that run their own capture plan.
 *
 * The spectrum view hands the radio and the screen below the status bar to a
 * plugin. Each pass of the main loop asks the plugin where to listen next
 * (plan), captures, and hands the snapshot over (process), repeating until
 * frame_us has passed; then the frame is drawn from the plugin's build() (text,
 * rectangles, buttons) and render_row() (pixels). Taps on the plugin's hit
 * targets go to tap(). The status bar keeps a BACK button, the plugin name and
 * the frame rate; BOOT still pauses and takes screenshots. */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define FW_VERSION "0.8.1"

#include "sdr_rx.h"

#define UI_W        320
#define UI_H        240
#define UI_STATUS_H 26 /* plugins own rows UI_STATUS_H..UI_H-1 */
#define CYD_NFFT    1024

typedef struct {
    unsigned mhz;    /* LO, whole MHz */
    unsigned rate;   /* SDR_RATE_* */
    unsigned bw_mhz; /* analog filter, 0 = widest */
    unsigned n;      /* samples, <= SDR_MAX_SAMPLES */
} plug_capture_t;

typedef struct {
    const char *name; /* up to 11 characters: list entry and status bar */
    const char *note; /* up to 16 characters */
    uint32_t frame_us; /* capture this long between drawn frames */
    bool (*start)(void);
    void (*stop)(void);
    /* where to listen next; false = no capture this pass */
    bool (*plan)(plug_capture_t *c);
    /* w = NULL when the capture failed; t_end_us = esp_timer time right after it */
    void (*process)(const uint32_t *w, const plug_capture_t *c, int64_t t_end_us);
    void (*build)(void);
    void (*render_row)(int y, uint16_t *row);
    void (*tap)(int id, int x, int y);
    /* optional: the view to bring back after a power cycle (mode, cell, ...),
     * at most PLUG_STATE_MAX bytes; state_load runs right after start() */
    size_t (*state_save)(uint8_t *buf, size_t n);
    void (*state_load)(const uint8_t *buf, size_t n);
    /* no phone link windows while it runs (they hand the radio to Bluetooth for seconds) */
    bool no_link;
} plugin_t;
#define PLUG_STATE_MAX 24

/* ---------- services of the host (cyd_app.c) ---------- */

typedef struct {
    uint16_t bg, status, grid, text, dim, warn, accent, peak, line, fill, panel, panel_hi, button, button_on, border,
        mkr, tool;
} ui_colours_t;
extern ui_colours_t ui_col;

void ui_text(int x, int y, int scale, uint16_t color, const char *s);
void ui_text_center(int cx, int y, int scale, uint16_t color, const char *s);
int ui_text_width(const char *s, int scale);
void ui_rect(int x0, int y0, int x1, int y1, uint16_t fill, bool border, uint16_t border_color);
/* id 0..99, passed back to plugin_t.tap */
void ui_hit(int x0, int y0, int x1, int y1, int id);
void ui_button(int x0, int y0, int x1, int y1, int id, bool on, const char *label);
void ui_message(const char *m);
bool ui_message_active(void);
void ui_exit_plugin(void);
/* A short click on the speaker (does not block). */
void ui_click(unsigned hz, unsigned ms);
/* Silence, and the amplifier input held low again. */
void ui_click_off(void);
/* waterfall colour scale, index 0..255 */
uint16_t ui_heat(int i);
uint16_t ui_rgb(uint8_t r, uint8_t g, uint8_t b);
int64_t ui_now_ms(void);
/* Evidence log in a 2 MB flash partition: survives power loss, read back over
 * USB ("log" command, tools/cyd_usb.py COM12 log). One line per call, filed
 * under `file` (e.g. "radar_pulses.csv"). Lines are buffered and written every
 * few seconds; returns false when the log is full. */
bool ui_log_append(const char *file, const char *line);

/* Welch power spectrum of a snapshot (Hann, 1024-point FFTs, DC notched),
 * natural FFT order; returns the number of FFTs summed. */
unsigned cyd_spectrum_power(const uint32_t *s, unsigned n, const uint64_t **power);
/* Short-time spectra: each whole 1024-sample segment of a snapshot (Hann,
 * DC notched) on its own, its power summed in groups of gbins bins, lowest
 * frequency first: out[seg * (1024 / gbins) + group], dBFS in quarter dB.
 * Returns the number of segments. */
unsigned cyd_segment_groups(const uint32_t *s, unsigned n, unsigned gbins, int16_t *out);
/* With AGC selected, fix the gain at code while the plugin runs (measurements
 * that compare levels between captures); the host's setting comes back on exit. */
void ui_gain_fixed(unsigned code);
/* 40*log10(p) (quarter dB), integer only */
int cyd_db4(uint64_t p);
/* full scale tone after the 1/N FFT, in quarter dB */
#define CYD_DB_OFFSET_Q4 337

extern const plugin_t plugin_fpv;
extern const plugin_t plugin_radar;
extern const plugin_t plugin_wifi;
extern const plugin_t plugin_watch;
extern const plugin_t plugin_survey;
/* not in the TOOLS list: MENU -> WI-FI SETUP */
extern const plugin_t plugin_setup;
/* USB "wifichan": the WI-FI CHANNELS statistics as CYD-WCH lines */
void wifi_chan_usb_dump(void);
/* USB "wifiwatch [mute <s>]": WI-FI WATCH state and events as CYD-WW lines;
 * "mute" ignores the router's beacons for s seconds (tests the outage path) */
void wifi_watch_usb(const char *a1, const char *a2);
/* The password of a network WI-FI WATCH joined (false: not known). */
bool wifi_watch_password(const char *ssid, char *out, size_t n);
/* USB "survey": state of the SURVEY tool as a CYD-SV line */
void survey_usb(void);
/* USB "identcell <cell>": FPV VIDEO identifies that cell next (false: not scanning, bad name) */
bool fpv_ident_request(const char *cell, bool from_phone);
