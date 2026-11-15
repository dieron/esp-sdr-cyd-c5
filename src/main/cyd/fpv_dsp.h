#pragma once
/* Analog FPV video detection and picture recovery from ESP-SDR snapshots.
 *
 * Portable C, integer only (the ESP32-C5 has no FPU), no ESP-IDF headers, so
 * the same file builds on a PC for replay tests (lab/fpv_host.c).
 *
 * An analog 5.8 GHz video transmitter frequency-modulates a PAL or NTSC
 * composite signal onto its carrier. Demodulated, every line starts with a
 * 4.7 us sync pulse at the frequency extreme, 64 us (PAL) or 63.56 us (NTSC)
 * apart. A 16,380-sample snapshot at 20 MS/s spans 819 us, about 12 lines:
 * enough to find the line rhythm, tell PAL from NTSC, and recover those 12
 * lines of picture. Their place in the picture comes from the capture time
 * (the field repeats every 20 or 16.7 ms), re-anchored whenever a snapshot
 * catches the vertical sync. */
#include <stdbool.h>
#include <stdint.h>

enum { FPV_STD_NONE = 0, FPV_STD_PAL = 1, FPV_STD_NTSC = 2 };

#define FPV_MAX_LINES 40
#define FPV_MAX_EDGES 64

typedef struct {
    unsigned fs_hz;
    unsigned n;
    /* envelope (raw I/Q) */
    uint32_t pow_mean; /* mean |z|^2 in 10-bit counts */
    int env_x100;      /* E|z|^4 / (E|z|^2)^2 * 100: 100 = constant envelope (FM), 200 = noise-like (OFDM) */
    int duty_pct;      /* 1 us blocks within 12 dB of the strongest */
    /* demodulated signal */
    int32_t freq_mean; /* mean instantaneous frequency, demod units */
    int tip, blank;    /* sync tip and blanking level, demod units with polarity applied */
    /* sync */
    int polarity;       /* +1: sync at the low-frequency extreme, -1: high */
    int standard;       /* FPV_STD_* when locked */
    int edges;          /* line sync pulses found (chosen polarity) */
    int matched;        /* lines spanned by intervals matching a line period */
    int expected;       /* lines that fit in the snapshot */
    int32_t period_q8;  /* measured line period, samples * 256 */
    int32_t vsync_q8;   /* start of the field sync, samples * 256, or -1 */
    int nlines;         /* usable picture lines */
    int32_t line_q8[FPV_MAX_LINES]; /* their sync leading edges, samples * 256 */
} fpv_analysis_t;

/* Demodulate n raw words (bits 0-9 I, bits 10-19 -Q) into d[] (instantaneous
 * frequency, pi rad/sample = 32768) and fill the envelope fields of a. */
void fpv_demod(const uint32_t *w, unsigned n, unsigned fs_hz, int16_t *d, fpv_analysis_t *a);

/* Find the line rhythm in d[] (both polarities); fills the sync fields.
 * Returns true when PAL or NTSC line sync is locked. d[] is left with the
 * chosen polarity applied (sync = most negative). pol_hint (+1/-1, 0 = none)
 * breaks the tie when both polarities look like video. */
bool fpv_sync(int16_t *d, fpv_analysis_t *a, int pol_hint);

/* atan2(y, x) in integer arithmetic, pi = 32768 (shared with rdr_dsp.c) */
int fpv_atan2(int32_t y, int32_t x);

/* Instantaneous frequency in Hz from demod units. */
static inline int32_t fpv_units_to_hz(int32_t u, unsigned fs_hz) {
    return (int32_t)(((int64_t)u * (int64_t)fs_hz) >> 16);
}

/* ---------- picture ---------- */

typedef struct {
    uint8_t *pix; /* h rows of w grey levels */
    uint16_t *row_frame;
    int w, h;
    int standard;
    bool anchored;
    int64_t anchor_ps;  /* a field start, in capture-clock picoseconds */
    int64_t line_ps;    /* smoothed line period */
    uint16_t frame;     /* counts fpv_pic_feed calls */
    uint32_t lines_fed, vsyncs;
    int contrast_pct;   /* 100 = nominal 0.7 V white */
} fpv_pic_t;

void fpv_pic_init(fpv_pic_t *p, uint8_t *pix, uint16_t *row_frame, int w, int h);
void fpv_pic_clear(fpv_pic_t *p);
/* Place the lines of one analysed snapshot. t0_ps: time of sample 0. */
void fpv_pic_feed(fpv_pic_t *p, const int16_t *d, const fpv_analysis_t *a, int64_t t0_ps);

/* ---------- simulated transmitter (self-test and demo) ---------- */

typedef struct {
    int standard;      /* FPV_STD_PAL or FPV_STD_NTSC */
    int32_t offset_hz; /* carrier minus receiver LO */
    int32_t dev_hz;    /* deviation for 1 V (sync tip to white) */
    int polarity;      /* +1: sync tip = lowest frequency */
    int amp;           /* carrier amplitude, 10-bit counts */
    int noise;         /* noise amplitude, counts (roughly the standard deviation) */
    int ppm;           /* transmitter clock error */
    uint32_t seed;
    bool add;          /* add to the words already in w[] (a real capture) */
} fpv_sim_t;

/* Fill w[] with n raw words as the radio would capture them at t0_ps. */
void fpv_sim_capture(fpv_sim_t *s, uint32_t *w, unsigned n, unsigned fs_hz, int64_t t0_ps);
/* Test picture: grey level of picture row r (0..rows-1), column x (0..1023). */
int fpv_sim_pixel(int r, int rows, int x);
