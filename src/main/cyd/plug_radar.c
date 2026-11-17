/* RADAR: find pulsed radars in 5240-5800 MHz (weather radars, the radars the
 * Wi-Fi DFS channels must give way to) and show how they transmit.
 *
 * Radars send no data: short pulses of one carrier (sometimes swept, a
 * chirp), a few hundred to a few thousand times a second, from an antenna
 * that turns. What this screen measures:
 *
 * SCAN steps across the band in 40 MHz slices of 80 MS/s snapshots (six per
 * step) and lists every radar it hears: frequency, pulse width, chirp,
 * level, the Wi-Fi channel it lands on, last heard. DETAIL stays on one
 * radar at 20 MS/s and adds the pulse repetition interval (PRI), the antenna
 * rotation period (from the level peaks each time the beam passes), the
 * pulse shape and a 64 s level history. Events (a radar appearing, or
 * reappearing after a minute of silence) go to the LOG list and, with a card,
 * to /sd/radar/radar_log.csv.
 *
 * The board sees only a few percent of the air time (snapshots of 205 us at
 * 80 MS/s or 819 us at 20 MS/s), so a distant radar shows up only when its
 * main beam sweeps past; a nearby one is heard through its sidelobes all the
 * time. SIM adds two simulated radars to the real captures. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_random.h"
#include "esp_timer.h"

#include "cyd_display.h"
#include "cyd_ble.h"
#include "cyd_plugin.h"
#include "cyd_sd.h"
#include "rdr_dsp.h"

static const char *TAG = "radar";

#define SCAN_LO    5240
#define SCAN_HI    5800
#define SCAN_STEP  30 /* MHz kept of each 80 MS/s capture: the middle, away from the filter edges */
#define NSTEP      ((SCAN_HI - SCAN_LO + SCAN_STEP - 1) / SCAN_STEP)
#define DWELL      6 /* snapshots per step */
#define MIN_PULSES 3 /* list a radar after this many pulses */

/* layout */
#define HEAD_Y   28
#define BAND_Y0  40
#define BAND_H   46
#define LIST_Y0  92
#define LIST_ROW 23
#define LIST_N   5
#define BTN_Y0   208
#define SHAPE_X1 196
#define SHAPE_Y0 40
#define SHAPE_H  76
#define HIST_Y0  130
#define HIST_H   74

enum { ID_LIST = 1, ID_BTN = 10, ID_LOG = 30 };
typedef enum { M_SCAN, M_DETAIL } mode_t;

typedef struct {
    int64_t ms;
    int32_t khz, width_ns, chirp_khz;
    int16_t db;
    uint8_t again;
} event_t;
#define NEV 8

typedef struct {
    mode_t mode;
    bool sim, log_open;
    rdr_track_t scan, det;
    int step, dwell;
    int64_t sweep_t0_ms;
    uint32_t sweep_ms, sweeps;
    uint32_t noise;
    /* band strip: strongest recent pulse per column */
    uint8_t col_lvl[UI_W];
    int64_t col_ms[UI_W];
    /* detail */
    int64_t det_khz;
    int det_slot; /* entry in the scan list it came from */
    int64_t det_t0_ms;
    int64_t est_ms;
    int est_next;
    /* events */
    event_t ev[NEV];
    int nev, evi;
    int64_t last_heard_ms[RDR_MAX_RADARS]; /* per scan slot, for "again" events */
    bool hit_sent[RDR_MAX_RADARS];         /* sent to the phone since then */
    rdr_snap_t snap;
    int64_t iq_ms, sum_ms; /* last raw pulse / summary written to the card */
    /* stats */
    uint32_t snaps, pulses, rejected, us_find;
    int64_t stats_ms;
} radar_app_t;

static radar_app_t *st;
static const rdr_sim_t sims[2] = {
    {5615300, 1100, 938000, 0, 12000, 60, 300, 12},       /* TDWR-like weather radar */
    {5530600, 30000, 3300000, 2000, 7000, 100, 150, 15}, /* chirped radar */
};

static unsigned rate_hz(unsigned code) {
    static const unsigned r[] = {80000000, 40000000, 20000000, 10000000, 8000000, 4000000};
    return code < 6 ? r[code] : 20000000;
}

static int x_of_khz(int64_t khz) {
    return (int)((khz - SCAN_LO * 1000LL) * UI_W / ((SCAN_HI - SCAN_LO) * 1000LL));
}

/* 20 MHz Wi-Fi channel a frequency falls in, 0 if none */
static int wifi_channel(int64_t khz) {
    for (int ch = 36; ch <= 177; ch = ch == 144 ? 149 : ch + 4) { /* 149 up, not 148 */
        int64_t c = (5000 + 5LL * ch) * 1000;
        if (khz >= c - 10000 && khz < c + 10000) return ch;
    }
    return 0;
}

static bool is_dfs(int ch) {
    return (ch >= 52 && ch <= 64) || (ch >= 100 && ch <= 144);
}

static int level_db(const rdr_radar_t *r, bool last) {
    return (rdr_db4(last ? r->last_peak : r->peak) - rdr_db4(r->noise ? r->noise : 1)) / 4;
}

static int64_t age_ms(const rdr_radar_t *r, int64_t now_ps) {
    return (now_ps - r->last_ps) / 1000000000;
}

/* Listed once it has a few pulses, at least one 12 dB over the noise (weaker
 * scraps can't be told from Wi-Fi), and at least half the strong ones of the same width
 * (a radar repeats its pulse; scraps of other signals don't). */
static bool radar_like(const rdr_radar_t *r) {
    if (!r->used) return false;
    if (r->shown) return true; /* once listed, it stays */
    bool ok = r->pulses >= MIN_PULSES && r->steady * 2 >= r->strong &&
              rdr_db4(r->peak) - rdr_db4(r->noise ? r->noise : 1) >= 12 * 4;
    if (ok) ((rdr_radar_t *)r)->shown = true;
    return ok;
}

static int64_t now_ps(void) {
    return esp_timer_get_time() * 1000000;
}

/* ---------- start / stop ---------- */

static bool radar_start(void) {
    if (!st) {
        st = heap_caps_calloc(1, sizeof(radar_app_t), MALLOC_CAP_SPIRAM);
        if (!st) return false;
        rdr_track_init(&st->scan);
        rdr_track_init(&st->det);
    }
    esp_log_level_set(TAG, ESP_LOG_INFO); /* the receiver mutes every tag but "cyd" */
    st->mode = M_SCAN;
    st->step = st->dwell = 0;
    st->sweep_t0_ms = ui_now_ms();
    st->stats_ms = ui_now_ms();
    return true;
}

static void radar_stop(void) {
}

/* ---------- events ---------- */

/* A hit for the phone (docs/ble-gps-protocol.md): only once the pulse
 * interval is measured, so Wi-Fi fragments that look like pulses ("?") stay
 * off the map. */
static void radar_hit(const rdr_radar_t *r) {
    int db = level_db(r, false);
    uint32_t mhz = ((uint32_t)r->freq_khz + 500) / 1000, w = r->width_ns / 10, pri = r->pri_ns / 1000;
    ble_hit_t h = {.source = HIT_SRC_RADAR | (st->sim ? HIT_SIM : 0), .cls = HIT_RADAR, .mhz = (uint16_t)mhz,
                   .level_db = (int8_t)(db > 127 ? 127 : db), .detail1 = (uint16_t)(w > 65535 ? 65535 : w),
                   .detail2 = (uint16_t)(pri > 65535 ? 0 : pri)};
    ble_hit(&h);
}

static void add_event(const rdr_radar_t *r, bool again) {
    event_t *e = &st->ev[st->evi];
    st->evi = (st->evi + 1) % NEV;
    if (st->nev < NEV) st->nev++;
    e->ms = ui_now_ms();
    e->khz = (int32_t)r->freq_khz;
    e->width_ns = r->width_ns;
    e->chirp_khz = r->chirp_khz;
    e->db = (int16_t)level_db(r, false);
    e->again = again;
    char line[96];
    snprintf(line, sizeof(line), "%lld,%.3f,%.2f,%d,%u,%d,%s%s", (long long)(e->ms / 1000), r->freq_khz / 1000.0,
             r->width_ns / 1000.0, (int)r->chirp_khz, (unsigned)(r->pri_ns / 1000), e->db, again ? "again" : "new",
             st->sim ? ",sim" : "");
    char pos[64], full[176];
    ble_pos_csv(pos, sizeof(pos));
    snprintf(full, sizeof(full), "%s,%s", line, pos); /* position after the sim flag: utc,lat,lon,acc_m */
    ESP_LOGI(TAG, "event %s", full);
    ui_log_append("radar_events.csv", full);
    lcd_wait_idle();
    sd_append_line("radar", "radar_log.csv", full);
}

/* ---------- evidence on the SD card ----------
 *
 * /radar/pulses.csv: the raw samples around a strong pulse (at most one every
 * 3 s): uptime ms, LO MHz, sample rate, noise, width ns, freq Hz, chirp Hz,
 * env, spread Hz, first sample index, then 384 words as hex (I bits 0-9, -Q
 * bits 10-19). /radar/summary.csv: every 10 s, each candidate with 3+ pulses,
 * listed or not. Enough to decide afterwards whether it was a radar. */

static void record(const rdr_snap_t *s, const uint32_t *w, const plug_capture_t *c, unsigned fs) {
    int64_t t = ui_now_ms();
    if (t - st->iq_ms >= 3000) {
        const rdr_pulse_t *best = NULL;
        int32_t half_hz = st->mode == M_DETAIL ? 9000000 : SCAN_STEP * 500000; /* the band in use */
        for (int i = 0; i < s->n; i++)
            if (rdr_db4(s->p[i].peak) - rdr_db4(s->noise) >= 12 * 4 && s->p[i].freq_hz <= half_hz &&
                s->p[i].freq_hz >= -half_hz && (!best || s->p[i].peak > best->peak))
                best = &s->p[i];
        if (best) {
            st->iq_ms = t;
            enum { NW = 384 };
            static char line[64 + NW * 5 + 16];
            int at = (best->start_q8 >> 8) - 64;
            if (at < 0) at = 0;
            if (at + NW > (int)c->n) at = (int)c->n - NW;
            int len = snprintf(line, sizeof(line), "%lld,%u,%u,%u,%d,%d,%d,%d,%d,%d,", (long long)t, c->mhz, fs,
                               (unsigned)s->noise, (int)best->width_ns, (int)best->freq_hz, (int)best->chirp_hz,
                               best->env_x100, (int)best->spread_hz, at);
            static const char digits[] = "0123456789abcdef";
            for (int j = 0; j < NW; j++) {
                uint32_t v = w[at + j] & 0xfffffu;
                for (int k = 4; k >= 0; k--) line[len++] = digits[(v >> (4 * k)) & 15];
            }
            line[len] = 0;
            ui_log_append("radar_pulses.csv", line);
            lcd_wait_idle();
            sd_append_line("radar", "pulses.csv", line);
        }
    }
    if (t - st->sum_ms >= 10000) {
        st->sum_ms = t;
        const rdr_track_t *tr = st->mode == M_DETAIL ? &st->det : &st->scan;
        for (int k = 0; k < RDR_MAX_RADARS; k++) {
            const rdr_radar_t *r = &tr->r[k];
            if (!r->used || r->pulses < 3) continue;
            char line[160];
            snprintf(line, sizeof(line), "%lld,%s,%.3f,%.2f,%d,%u,%u,%u,%d,%u,%u,%s%s", (long long)t,
                     st->mode == M_DETAIL ? "detail" : "scan", r->freq_khz / 1000.0, r->width_ns / 1000.0,
                     (int)r->chirp_khz, (unsigned)r->pulses, (unsigned)r->strong, (unsigned)r->steady,
                     level_db(r, false), (unsigned)(r->pri_ns / 1000), (unsigned)r->rot_ms,
                     radar_like(r) ? "listed" : "hidden", st->sim ? ",sim" : "");
            ui_log_append("radar_summary.csv", line);
            lcd_wait_idle();
            sd_append_line("radar", "summary.csv", line);
        }
    }
}

/* ---------- capture plan and processing ---------- */

static bool radar_plan(plug_capture_t *c) {
    c->n = SDR_MAX_SAMPLES;
    if (st->mode == M_DETAIL) {
        c->mhz = (unsigned)((st->det_khz + 500) / 1000);
        c->rate = SDR_RATE_20M;
        c->bw_mhz = 24;
        return true;
    }
    c->mhz = SCAN_LO + SCAN_STEP / 2 + SCAN_STEP * st->step;
    c->rate = SDR_RATE_80M;
    c->bw_mhz = 0;
    return true;
}

static void note_columns(const rdr_snap_t *s, int64_t lo_khz) {
    int64_t t = ui_now_ms();
    for (int i = 0; i < s->n; i++) {
        int x = x_of_khz(lo_khz + s->p[i].freq_hz / 1000);
        if (x < 0 || x >= UI_W) continue;
        int lvl = (rdr_db4(s->p[i].peak) - rdr_db4(s->noise)) / 4;
        if (t - st->col_ms[x] > 10000 || lvl > st->col_lvl[x]) st->col_lvl[x] = (uint8_t)(lvl < 0 ? 0 : lvl > 60 ? 60 : lvl);
        st->col_ms[x] = t;
    }
}

static void radar_process(const uint32_t *w, const plug_capture_t *c, int64_t t_end_us) {
    unsigned fs = rate_hz(c->rate);
    int64_t t0_ps = t_end_us * 1000000 - (int64_t)c->n * (1000000000000LL / fs);
    int64_t lo_khz = (int64_t)c->mhz * 1000;
    if (w) {
        int32_t half_khz = c->rate == SDR_RATE_80M ? 24000 : 12000;
        if (st->sim) {
            uint32_t *out = (uint32_t *)w; /* the capture buffer is ours until the next capture */
            for (int k = 0; k < 2; k++) rdr_sim_add(&sims[k], out, c->n, fs, lo_khz, half_khz, t0_ps);
        }
        int64_t f0 = esp_timer_get_time();
        rdr_snap_t *sp = &st->snap;
        rdr_find_pulses(w, c->n, fs, sp);
        const rdr_snap_t *s = sp;
        st->us_find += (uint32_t)(esp_timer_get_time() - f0);
        st->snaps++;
        st->pulses += s->n;
        st->rejected += s->rejected;
        st->noise = s->noise;
        note_columns(s, lo_khz);
        if (st->mode == M_DETAIL) {
            rdr_track_feed(&st->det, s, w, c->n, fs, lo_khz, 9000, t0_ps);
            record(s, w, c, fs);
        } else {
            int created = rdr_track_feed(&st->scan, s, w, c->n, fs, lo_khz, SCAN_STEP * 500, t0_ps);
            (void)created;
            record(s, w, c, fs);
            /* events: a radar heard for the first time (once it has a few pulses), or again after a minute */
            int64_t t = ui_now_ms();
            for (int k = 0; k < RDR_MAX_RADARS; k++) {
                const rdr_radar_t *r = &st->scan.r[k];
                if (!radar_like(r) || r->last_ps < t0_ps) continue;
                if (st->last_heard_ms[k] == 0 || t - st->last_heard_ms[k] > 60000) {
                    add_event(r, st->last_heard_ms[k] != 0);
                    st->hit_sent[k] = false;
                }
                if (!st->hit_sent[k] && r->pri_ns) {
                    radar_hit(r);
                    st->hit_sent[k] = true;
                }
                st->last_heard_ms[k] = t;
            }
        }
    }
    if (st->mode == M_SCAN && ++st->dwell >= DWELL) {
        st->dwell = 0;
        if (++st->step >= NSTEP) {
            st->step = 0;
            int64_t t = ui_now_ms();
            st->sweep_ms = (uint32_t)(t - st->sweep_t0_ms);
            st->sweep_t0_ms = t;
            st->sweeps++;
        }
    }
    /* estimates: the watched radar once a second, else one scan entry per second */
    int64_t t = ui_now_ms();
    if (t - st->est_ms >= 1000) {
        st->est_ms = t;
        if (st->mode == M_DETAIL) {
            for (int k = 0; k < RDR_MAX_RADARS; k++)
                if (st->det.r[k].used) rdr_track_estimate(&st->det.r[k]);
        } else {
            for (int n = 0; n < RDR_MAX_RADARS; n++) {
                int k = (st->est_next + n) % RDR_MAX_RADARS;
                if (st->scan.r[k].used) {
                    rdr_track_estimate(&st->scan.r[k]);
                    st->est_next = k + 1;
                    break;
                }
            }
        }
    }
    if (t - st->stats_ms >= 5000) {
        unsigned n = st->snaps ? st->snaps : 1;
        ESP_LOGI(TAG, "%s: %.1f snapshots/s, find %u us each, noise %u, pulses %u, rejected %u%s",
                 st->mode == M_DETAIL ? "detail" : "scan", st->snaps * 1000.0f / (float)(t - st->stats_ms),
                 (unsigned)(st->us_find / n), (unsigned)st->noise, (unsigned)st->pulses, (unsigned)st->rejected,
                 st->sim ? " (sim)" : "");
        if (st->mode == M_DETAIL)
            for (int k = 0; k < RDR_MAX_RADARS; k++) {
                const rdr_radar_t *r = &st->det.r[k];
                if (!r->used || r->pulses < MIN_PULSES) continue;
                ESP_LOGI(TAG, "  %.3f MHz width %.2f us chirp %d kHz pulses %u PRI %.1f us (%d) rot %.1f s (%d) %d dB",
                         r->freq_khz / 1000.0, r->width_ns / 1000.0, (int)r->chirp_khz, (unsigned)r->pulses,
                         r->pri_ns / 1000.0, r->pri_support, r->rot_ms / 1000.0, r->rot_hits, level_db(r, false));
            }
        st->snaps = st->pulses = st->rejected = st->us_find = 0;
        st->stats_ms = t;
    }
}

/* ---------- drawing ---------- */

static int listed(int *idx) {
    int n = 0;
    for (int k = 0; k < RDR_MAX_RADARS; k++)
        if (radar_like(&st->scan.r[k])) idx[n++] = k;
    /* most recent first */
    for (int i = 1; i < n; i++)
        for (int j = i; j > 0 && st->scan.r[idx[j]].last_ps > st->scan.r[idx[j - 1]].last_ps; j--) {
            int x = idx[j];
            idx[j] = idx[j - 1];
            idx[j - 1] = x;
        }
    return n;
}

static void fmt_age(char *b, size_t n, int64_t ms) {
    if (ms < 2000)
        snprintf(b, n, "NOW");
    else if (ms < 120000)
        snprintf(b, n, "%lldS AGO", (long long)(ms / 1000));
    else
        snprintf(b, n, "%lldM AGO", (long long)(ms / 60000));
}

static void buttons(const char *const *labels, int n, int on_mask) {
    for (int i = 0; i < n; i++) {
        int x0 = i * UI_W / n, x1 = (i + 1) * UI_W / n;
        ui_button(x0 + 1, BTN_Y0 + 1, x1 - 1, UI_H, ID_BTN + i, (on_mask >> i) & 1, labels[i]);
    }
}

static void build_log(void) {
    ui_rect(6, 34, UI_W - 6, BTN_Y0 - 4, ui_col.panel, true, ui_col.border);
    ui_hit(6, 34, UI_W - 6, BTN_Y0 - 4, ID_LOG);
    ui_text(14, 40, 1, ui_col.accent, "RADAR EVENTS (UPTIME, NEWEST FIRST)");
    char b[64];
    if (!st->nev) ui_text(14, 58, 1, ui_col.dim, "NONE YET");
    for (int i = 0; i < st->nev; i++) {
        const event_t *e = &st->ev[(st->evi - 1 - i + NEV) % NEV];
        int64_t s = e->ms / 1000;
        int ch = wifi_channel(e->khz);
        snprintf(b, sizeof(b), "%02lld:%02lld:%02lld %8.3f %5.1fUS %3dDB CH%d %s", (long long)(s / 3600),
                 (long long)(s / 60 % 60), (long long)(s % 60), e->khz / 1000.0, e->width_ns / 1000.0, e->db, ch,
                 e->again ? "AGAIN" : "NEW");
        ui_text(14, 56 + i * 16, 1, e->again ? ui_col.text : ui_col.peak, b);
    }
    ui_text(14, BTN_Y0 - 16, 1, ui_col.dim, "ALSO IN /RADAR/RADAR_LOG.CSV ON THE CARD");
}

static void build_scan(void) {
    char b[64];
    int idx[RDR_MAX_RADARS];
    int n = listed(idx);
    if (n)
        snprintf(b, sizeof(b), "%d RADAR%s  SWEEP %u.%uS", n, n == 1 ? "" : "S", (unsigned)(st->sweep_ms / 1000),
                 (unsigned)(st->sweep_ms % 1000 / 100));
    else if (st->sweeps)
        snprintf(b, sizeof(b), "NO RADAR PULSES YET  %u SWEEPS", (unsigned)st->sweeps);
    else
        snprintf(b, sizeof(b), "FIRST SWEEP...");
    ui_text(4, HEAD_Y, 1, n ? ui_col.peak : ui_col.dim, b);
    /* Wi-Fi channel numbers over the band strip */
    static const int labels[] = {52, 60, 100, 108, 116, 124, 132, 140, 149, 157};
    for (unsigned i = 0; i < sizeof(labels) / sizeof(labels[0]); i++) {
        snprintf(b, sizeof(b), "%d", labels[i]);
        ui_text_center(x_of_khz((5000 + 5LL * labels[i]) * 1000), BAND_Y0 + 2, 1, ui_col.dim, b);
    }
    ui_text(2, BAND_Y0 + BAND_H - 9, 1, ui_col.dim, "5240");
    ui_text(UI_W - 26, BAND_Y0 + BAND_H - 9, 1, ui_col.dim, "5800");
    ui_text_center(x_of_khz(5290000), BAND_Y0 + BAND_H - 9, 1, ui_col.warn, "DFS");
    ui_text_center(x_of_khz(5610000), BAND_Y0 + BAND_H - 9, 1, ui_col.warn, "DFS");
    /* list */
    int64_t now = now_ps();
    for (int i = 0; i < n && i < LIST_N; i++) {
        const rdr_radar_t *r = &st->scan.r[idx[i]];
        int y = LIST_Y0 + i * LIST_ROW;
        int ch = wifi_channel(r->freq_khz);
        ui_hit(0, y, UI_W, y + LIST_ROW, ID_LIST + idx[i]);
        /* "?" until a pulse interval confirms it (DETAIL measures one) */
        snprintf(b, sizeof(b), "%.1f%s", r->freq_khz / 1000.0, r->pri_ns ? "" : "?");
        ui_text(4, y + 4, 2, !r->pri_ns ? ui_col.dim : age_ms(r, now) < 10000 ? ui_col.peak : ui_col.text, b);
        if (r->chirp_khz > 300 || r->chirp_khz < -300)
            snprintf(b, sizeof(b), "%.1fUS CHIRP %.1fMHZ", r->width_ns / 1000.0, r->chirp_khz / 1000.0);
        else
            snprintf(b, sizeof(b), "%.1fUS PULSE", r->width_ns / 1000.0);
        ui_text(96, y + 2, 1, ui_col.text, b);
        if (r->pri_ns)
            snprintf(b, sizeof(b), "PRI %uUS  CH%d%s", (unsigned)(r->pri_ns / 1000), ch, is_dfs(ch) ? " DFS" : "");
        else
            snprintf(b, sizeof(b), "CH%d%s  %u PULSES", ch, is_dfs(ch) ? " DFS" : "", (unsigned)r->pulses);
        ui_text(96, y + 12, 1, ui_col.dim, b);
        char age[16];
        fmt_age(age, sizeof(age), age_ms(r, now));
        snprintf(b, sizeof(b), "%dDB", level_db(r, false));
        ui_text(UI_W - 4 - ui_text_width(b, 1), y + 2, 1, ui_col.text, b);
        ui_text(UI_W - 4 - ui_text_width(age, 1), y + 12, 1, ui_col.dim, age);
    }
    if (n > LIST_N) {
        snprintf(b, sizeof(b), "+%d MORE", n - LIST_N);
        ui_text(UI_W - 4 - ui_text_width(b, 1), BTN_Y0 - 9, 1, ui_col.dim, b);
    }
    if (!n) {
        ui_text(10, LIST_Y0 + 8, 1, ui_col.dim, "LISTENING FOR RADAR PULSES 5240-5800 MHZ.");
        ui_text(10, LIST_Y0 + 22, 1, ui_col.dim, "A DISTANT RADAR SHOWS UP ONLY WHEN ITS");
        ui_text(10, LIST_Y0 + 32, 1, ui_col.dim, "BEAM SWEEPS PAST: GIVE IT A FEW MINUTES.");
        ui_text(10, LIST_Y0 + 46, 1, ui_col.dim, "SIM ADDS TWO TEST RADARS (5615, 5531).");
    }
    static const char *const lb[] = {"SPECTRUM", "SIM", "CLEAR", "LOG"};
    buttons(lb, 4, (st->sim ? 2 : 0) | (st->log_open ? 8 : 0));
    if (st->log_open) build_log();
}

static const rdr_radar_t *det_radar(void) {
    const rdr_radar_t *best = NULL;
    for (int k = 0; k < RDR_MAX_RADARS; k++) {
        const rdr_radar_t *r = &st->det.r[k];
        if (r->used && r->pulses >= 1 && (!best || r->pulses > best->pulses)) best = r;
    }
    return best;
}

static void build_detail(void) {
    char b[64];
    const rdr_radar_t *r = det_radar();
    int64_t khz = r ? r->freq_khz : st->det_khz;
    int ch = wifi_channel(khz);
    snprintf(b, sizeof(b), "%.3f MHZ  WI-FI CH%d%s", khz / 1000.0, ch, is_dfs(ch) ? " (DFS)" : "");
    ui_text(4, HEAD_Y, 1, ui_col.text, b);
    int64_t now = now_ps();
    if (!r) {
        ui_text(UI_W - 4 - ui_text_width("WAITING", 1), HEAD_Y, 1, ui_col.warn, "WAITING");
        ui_text(10, SHAPE_Y0 + 20, 1, ui_col.dim, "NO PULSES HERE YET.");
        ui_text(10, SHAPE_Y0 + 32, 1, ui_col.dim, "WAITING FOR THE BEAM TO PASS...");
    } else {
        char age[16];
        fmt_age(age, sizeof(age), age_ms(r, now));
        ui_text(UI_W - 4 - ui_text_width(age, 1), HEAD_Y, 1, age_ms(r, now) < 3000 ? ui_col.peak : ui_col.dim, age);
        /* shape caption */
        if (r->chirp_khz > 300 || r->chirp_khz < -300)
            snprintf(b, sizeof(b), "%.2fUS, CHIRP %+.2fMHZ", r->width_ns / 1000.0, r->chirp_khz / 1000.0);
        else
            snprintf(b, sizeof(b), "%.2fUS PULSE", r->width_ns / 1000.0);
        ui_text(4, SHAPE_Y0 + 2, 1, ui_col.line, b);
        snprintf(b, sizeof(b), "%.1fUS SHOWN", r->shape_ns * RDR_SHAPE / 1000.0);
        ui_text(4, SHAPE_Y0 + SHAPE_H - 9, 1, ui_col.dim, b);
        ui_text(SHAPE_X1 - 44, SHAPE_Y0 + 2, 1, ui_col.peak, "FREQ");
        /* numbers */
        int x = SHAPE_X1 + 6, y = SHAPE_Y0;
        snprintf(b, sizeof(b), "PULSES %u", (unsigned)r->pulses);
        ui_text(x, y, 1, ui_col.text, b);
        if (r->pri_ns) {
            snprintf(b, sizeof(b), "PRI %.1fUS", r->pri_ns / 1000.0);
            ui_text(x, y + 12, 1, ui_col.text, b);
            snprintf(b, sizeof(b), "PRF %uHZ", (unsigned)(1000000000u / r->pri_ns));
            ui_text(x, y + 24, 1, ui_col.text, b);
        } else {
            ui_text(x, y + 12, 1, ui_col.dim, "PRI ...");
        }
        if (r->rot_ms)
            snprintf(b, sizeof(b), "ROT %.1fS", r->rot_ms / 1000.0);
        else
            snprintf(b, sizeof(b), "ROT ... (%d)", r->rot_hits);
        ui_text(x, y + 36, 1, r->rot_ms ? ui_col.text : ui_col.dim, b);
        snprintf(b, sizeof(b), "PEAK %+dDB", level_db(r, false));
        ui_text(x, y + 48, 1, ui_col.text, b);
        snprintf(b, sizeof(b), "LAST %+dDB%s", level_db(r, true), r->clipped ? " CLIP" : "");
        ui_text(x, y + 60, 1, ui_col.dim, b);
    }
    ui_text(4, HIST_Y0 - 10, 1, ui_col.dim, "LEVEL OVER NOISE, LAST 64 S (BEAM PASSES)");
    if (st->sim) ui_text(UI_W - 4 - ui_text_width("SIM", 1), HIST_Y0 - 10, 1, ui_col.warn, "SIM");
    static const char *const lb[] = {"SCAN", "SIM", "CLEAR"};
    buttons(lb, 3, st->sim ? 2 : 0);
}

static void radar_build(void) {
    ui_text(64, 15, 1, ui_col.accent, st->mode == M_DETAIL ? "DETAIL" : "SCAN 5240-5800");
    if (st->sim) ui_text(160, 15, 1, ui_col.warn, "SIM");
    if (st->mode == M_DETAIL)
        build_detail();
    else
        build_scan();
}

static void render_scan(int y, uint16_t *row) {
    uint16_t bg = ui_col.bg;
    if (y >= BAND_Y0 && y < BAND_Y0 + BAND_H) {
        int h = BAND_Y0 + BAND_H - y; /* 1..BAND_H */
        int64_t t = ui_now_ms();
        for (int x = 0; x < UI_W; x++) {
            int64_t khz = SCAN_LO * 1000LL + (int64_t)x * (SCAN_HI - SCAN_LO) * 1000 / UI_W;
            int ch = wifi_channel(khz);
            uint16_t c = bg;
            if (ch) c = is_dfs(ch) ? ((ch / 4) & 1 ? ui_rgb(40, 18, 18) : ui_rgb(30, 12, 12))
                                   : ((ch / 4) & 1 ? ui_rgb(18, 22, 32) : ui_rgb(12, 16, 24));
            int64_t age = t - st->col_ms[x];
            if (st->col_ms[x] && age < 60000) {
                int v = st->col_lvl[x] * (BAND_H - 12) / 40 + 4;
                if (h <= v) {
                    int a = age < 3000 ? 255 : age < 15000 ? 180 : 100;
                    c = ui_heat(a);
                }
            }
            row[x] = c;
        }
        return;
    }
    for (int x = 0; x < UI_W; x++) row[x] = y >= BTN_Y0 ? ui_col.tool : bg;
    if (y >= LIST_Y0 && y < LIST_Y0 + LIST_N * LIST_ROW && (y - LIST_Y0) % LIST_ROW == LIST_ROW - 1)
        for (int x = 0; x < UI_W; x++) row[x] = ui_col.grid;
}

static void render_detail(int y, uint16_t *row) {
    uint16_t bg = ui_col.bg;
    for (int x = 0; x < UI_W; x++) row[x] = y >= BTN_Y0 ? ui_col.tool : bg;
    const rdr_radar_t *r = det_radar();
    if (!r) return;
    if (y >= SHAPE_Y0 + 12 && y < SHAPE_Y0 + SHAPE_H - 12) {
        /* pulse shape: power filled from the bottom, frequency as dots around the middle */
        int ph = SHAPE_H - 24, ry = SHAPE_Y0 + SHAPE_H - 12 - y; /* 1..ph from the bottom */
        int fspan = r->chirp_khz > 300 || r->chirp_khz < -300 ? abs((int)r->chirp_khz) : 1000; /* kHz over the plot */
        for (int x = 0; x < SHAPE_X1; x++) {
            int k = x * RDR_SHAPE / SHAPE_X1;
            int v = r->shape_p[k] * ph / 1000;
            if (ry <= v) row[x] = ui_col.fill;
            if (ry == v || ry == v + 1) row[x] = ui_col.line;
            if (r->shape_khz[k] != INT16_MIN) {
                int fy = ph / 2 + r->shape_khz[k] * (ph - 4) / (2 * fspan);
                if (ry == fy) row[x] = ui_col.peak;
            }
            if (ry == ph / 2 && (x & 3) == 0) row[x] = ui_col.grid;
        }
        return;
    }
    if (y >= HIST_Y0 && y < HIST_Y0 + HIST_H) {
        int ry = HIST_Y0 + HIST_H - y; /* 1..HIST_H */
        for (int x = 0; x < UI_W; x++) {
            int64_t bin = r->hist_last - (UI_W - 1 - x) * RDR_HIST / UI_W;
            int v = bin >= 0 ? r->hist[bin % RDR_HIST] : 0; /* half dB */
            int hpx = v * HIST_H / 100;                   /* 50 dB full height */
            uint16_t c = (x % 32 == 0 && (ry & 3) == 0) ? ui_col.grid : bg;
            if (v && ry <= hpx) c = ui_heat(120 + v * 2 > 255 ? 255 : 120 + v * 2);
            row[x] = c;
        }
    }
}

static void radar_render_row(int y, uint16_t *row) {
    if (st->mode == M_DETAIL)
        render_detail(y, row);
    else
        render_scan(y, row);
}

static void enter_detail(int slot) {
    const rdr_radar_t *r = &st->scan.r[slot];
    st->mode = M_DETAIL;
    st->det_slot = slot;
    st->det_khz = r->freq_khz;
    st->det_t0_ms = ui_now_ms();
    rdr_track_init(&st->det);
    ESP_LOGI(TAG, "detail %.3f MHz", r->freq_khz / 1000.0);
}

static void radar_tap(int id, int x, int y) {
    (void)x;
    (void)y;
    if (st->mode == M_SCAN && st->log_open) {
        st->log_open = false;
        return;
    }
    if (st->mode == M_SCAN) {
        if (id >= ID_LIST && id < ID_LIST + RDR_MAX_RADARS) {
            enter_detail(id - ID_LIST);
            return;
        }
        switch (id - ID_BTN) {
        case 0: ui_exit_plugin(); break;
        case 1:
            st->sim = !st->sim;
            ui_message(st->sim ? "SIM: TEST RADARS 5615, 5531" : "SIM OFF");
            break;
        case 2:
            rdr_track_init(&st->scan);
            memset(st->col_ms, 0, sizeof(st->col_ms));
            memset(st->last_heard_ms, 0, sizeof(st->last_heard_ms));
            memset(st->hit_sent, 0, sizeof(st->hit_sent));
            st->sweeps = 0;
            break;
        case 3: st->log_open = true; break;
        }
        return;
    }
    switch (id - ID_BTN) {
    case 0: st->mode = M_SCAN; break;
    case 1: st->sim = !st->sim; break;
    case 2: rdr_track_init(&st->det); break;
    }
}

/* ---------- power cycle: the simulator switch (the scan list starts empty) ---------- */

static size_t radar_state_save(uint8_t *b, size_t n) {
    if (n < 2) return 0;
    b[0] = 1;
    b[1] = st->sim;
    return 2;
}

static void radar_state_load(const uint8_t *b, size_t n) {
    if (n >= 2 && b[0] == 1) st->sim = b[1] & 1;
}

const plugin_t plugin_radar = {
    .name = "RADAR",
    .note = "5 GHZ RADAR / DFS",
    .frame_us = 110000,
    .start = radar_start,
    .stop = radar_stop,
    .plan = radar_plan,
    .process = radar_process,
    .build = radar_build,
    .render_row = radar_render_row,
    .tap = radar_tap,
    .state_save = radar_state_save,
    .state_load = radar_state_load,
};
