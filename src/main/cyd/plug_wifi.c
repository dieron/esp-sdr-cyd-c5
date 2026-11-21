/* WI-FI CHANNELS: how busy each Wi-Fi channel really is, and with what.
 *
 * A Wi-Fi analyzer app only sees the Wi-Fi frames it can decode. This tool
 * measures the air itself: 80 MS/s snapshots (205 us) of each 40 MHz slice
 * of the band, cut into 12.8 us segments (1024-point FFTs) and 1.25 MHz
 * groups. A group is active in a segment when it stands 10 dB over its own
 * noise (or two neighbours 7 dB); a channel is busy in a segment when any of
 * its groups is. Many snapshots at random moments give the share of time the
 * channel is in use (airtime), as a Wi-Fi device there would find it.
 *
 * Each burst is sorted by its shape: WIDE (12.5 MHz and more: Wi-Fi OFDM),
 * NARROW (up to 3.75 MHz: Bluetooth, Zigbee, remote controls), OTHER (in
 * between) and STEADY (on in nearly every segment of nearly every snapshot:
 * a carrier, analog video). A channel whose busy snapshots line up with the
 * 50 or 60 Hz mains cycle is flagged MAINS: a microwave oven runs its
 * magnetron on half of each cycle. Between snapshots the chip's own Wi-Fi
 * receiver listens on one channel at a time and counts the networks and
 * frames it hears there.
 *
 * Every minute the busy share of each channel of the band goes to the
 * evidence log (wifi_channels.csv). */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "esp_heap_caps.h"
#include "esp_log.h"

#include "cyd_ble.h"
#include "cyd_plugin.h"
#include "fpv_ident.h"

static const char *TAG = "wch";

/* ---------- measurement ---------- */

#define GB      16                  /* FFT bins per group: 1.25 MHz at 80 MS/s */
#define NG      (CYD_NFFT / GB)     /* 64 groups over the 80 MHz snapshot */
#define MAXSEG  (SDR_MAX_SAMPLES / CYD_NFFT)
#define J_LO    8                   /* groups looked at: centre -30 .. +30 MHz */
#define J_HI    55
#define THR1_Q4 40                  /* one group 10 dB over its noise */
#define THR2_Q4 28                  /* or two neighbours 7 dB (6/9 dB: ~0.5% false on quiet channels) */
#define WIDE_MED_Q4 20              /* or the median group of a channel 5 dB over (quiet: 1.9 +- 0.7 dB) */
#define CAP_Q4  24                 /* a group's noise counts at most 6 dB over the slice's */
#define WARMUP  4                   /* snapshots per slice before counting */
#define VISIT   3                   /* snapshots per slice before retuning */
#define MAXRUN  10
#define STEADY_ON 230               /* steady_q8 over this: on in ~90% of snapshots */
#define MIN_SEGS 300                /* before a channel can be "best" */
#define DFS_PENALTY_PM 20           /* a DFS channel is "best" only when 2 points quieter */
#define MAINS_BLOCK 48              /* snapshots per mains-phase estimate */
#define MAINS_ON 0.40f
#define LISTEN_EVERY_MS 2500
#define LISTEN_DWELL_MS 150
#define LOG_EVERY_MS 60000
#define TESTED_MAX_MHZ 5850

enum { CAT_WIDE, CAT_MID, CAT_NARROW, CAT_STEADY, NCAT };
static const char *const cat_names[NCAT] = {"WI-FI", "OTHER", "NARROW", "STEADY"};

/* ---------- channels ---------- */

#define N24   13
#define N5    28
#define NCHAN (N24 + N5)
#define NSL24 3
#define NSL5  (N5 / 2)
#define NSLICE (NSL24 + NSL5)
static const uint8_t ch5_num[N5] = {36,  40,  44,  48,  52,  56,  60,  64,  100, 104, 108, 112, 116, 120,
                                    124, 128, 132, 136, 140, 144, 149, 153, 157, 161, 165, 169, 173, 177};

typedef struct {
    uint8_t num;
    uint16_t mhz;
    uint8_t slice;
    uint8_t j0, j1; /* its groups in the slice's snapshot */
} chdef_t;

typedef struct {
    uint32_t segs, busy, cat[NCAT];
    uint32_t log_segs, log_busy;
    uint32_t recent_q16;  /* busy share, recent snapshots */
    int16_t peak_q4;      /* strongest busy group over its noise */
    /* mains phase of the busy snapshots */
    uint16_t m_n;
    int32_t m_sb, m_c[2], m_s[2], m_bc[2], m_bs[2];
    float m_score[2]; /* 50, 60 Hz */
    uint16_t m_blocks;
    /* Wi-Fi listen */
    wifi_heard_t heard;
    int64_t heard_ms; /* 0 = never */
} chstat_t;

typedef struct {
    uint16_t mhz;
    uint32_t caps, segs;
    int32_t floor_x16[NG]; /* quarter dB x 16 */
    int16_t ref_q4;        /* median noise of the slice */
    uint16_t steady_q8[NG];
    uint32_t act[NG], nar[NG];
} slice_t;

/* ---------- layout ---------- */

#define HEAD_Y   29
#define LEG_Y    41
#define BAR_TOP  62
#define BAR_BOT  158
#define BAR_H    (BAR_BOT - BAR_TOP)
#define LAB_Y    162
#define STRIP_Y0 173
#define STRIP_Y1 181
#define FOOT_Y   188
#define BTN_Y0   208

enum { ID_CHART = 1, ID_BTN = 10, ID_INFO_LISTEN = 40, ID_INFO_CLOSE = 41 };

typedef struct {
    bool band5; /* shown and measured: false = 2.4 GHz */
    chdef_t ch[NCHAN];
    chstat_t cs[NCHAN];
    slice_t sl[NSLICE];
    int cur, visit;           /* slice being captured, snapshots so far */
    int64_t last_end_us;      /* end of the previous snapshot */
    uint32_t gap_us;          /* from it to the start of this one */
    /* the last narrow bursts, for USB wifichan (what are they?) */
    struct {
        uint16_t slice_mhz;
        uint8_t lo, hi, seg, visit;
        int16_t peak_q4;
        uint32_t gap_us;
    } nr_log[32];
    unsigned nr_n;
    int64_t listen_ms, log_ms;
    int listen_rr, listen_req;
    int info;                 /* details panel of this channel, -1 = closed */
    /* drawing */
    int8_t xmap[UI_W];
    uint8_t hcum[NCHAN][NCAT], hrec[NCHAN];
    int scale_pct, best, best80;
    int16_t sin64[64];
} wch_t;

static wch_t *st;

static int band_first(void) {
    return st->band5 ? N24 : 0;
}
static int band_count(void) {
    return st->band5 ? N5 : N24;
}
static int slice_first(void) {
    return st->band5 ? NSL24 : 0;
}
static int slice_count(void) {
    return st->band5 ? NSL5 : NSL24;
}

static void chan_setup(void) {
    static const uint16_t c24[NSL24] = {2422, 2442, 2462};
    for (int i = 0; i < N24; i++) {
        chdef_t *d = &st->ch[i];
        d->num = (uint8_t)(i + 1);
        d->mhz = (uint16_t)(2412 + 5 * i);
        d->slice = (uint8_t)(i < 4 ? 0 : i < 9 ? 1 : 2);
    }
    for (int s = 0; s < NSL24; s++) st->sl[s].mhz = c24[s];
    for (int i = 0; i < N5; i++) {
        chdef_t *d = &st->ch[N24 + i];
        d->num = ch5_num[i];
        d->mhz = (uint16_t)(5000 + 5 * ch5_num[i]);
        d->slice = (uint8_t)(NSL24 + i / 2);
    }
    for (int s = 0; s < NSL5; s++) st->sl[NSL24 + s].mhz = (uint16_t)((st->ch[N24 + 2 * s].mhz + st->ch[N24 + 2 * s + 1].mhz) / 2);
    for (int i = 0; i < NCHAN; i++) {
        chdef_t *d = &st->ch[i];
        int off = (int)d->mhz - (int)st->sl[d->slice].mhz; /* -10 .. +10 */
        d->j0 = (uint8_t)((off + 30) * 4 / 5);
        d->j1 = (uint8_t)((off + 50) * 4 / 5 - 1);
    }
}

static void stats_clear(void) {
    for (int i = 0; i < NCHAN; i++) {
        memset(&st->cs[i], 0, sizeof(st->cs[i]));
    }
    for (int s = 0; s < NSLICE; s++) {
        uint16_t mhz = st->sl[s].mhz;
        memset(&st->sl[s], 0, sizeof(st->sl[s]));
        st->sl[s].mhz = mhz;
    }
}

static void band_select(bool band5) {
    st->band5 = band5;
    st->cur = slice_first();
    st->visit = 0;
    st->listen_rr = 0;
    st->info = -1;
    /* the minute log covers the band being measured, from now on */
    for (int i = 0; i < NCHAN; i++) {
        st->cs[i].log_segs = st->cs[i].segs;
        st->cs[i].log_busy = st->cs[i].busy;
    }
    st->log_ms = ui_now_ms();
}

/* ---------- start / stop ---------- */

static bool wch_start(void) {
    if (!st) {
        st = heap_caps_calloc(1, sizeof(wch_t), MALLOC_CAP_SPIRAM);
        if (!st) {
            ESP_LOGE(TAG, "out of memory");
            return false;
        }
        chan_setup();
        for (int i = 0; i < 64; i++) st->sin64[i] = (int16_t)lrintf(16384.0f * sinf(2 * (float)M_PI * i / 64));
        st->band5 = false;
    }
    esp_log_level_set(TAG, ESP_LOG_INFO);
    esp_log_level_set("fpv", ESP_LOG_INFO); /* the Wi-Fi listen logs under "fpv" */
    ui_gain_fixed(60); /* levels are compared across snapshots: no AGC */
    band_select(st->band5);
    st->listen_req = -1;
    st->listen_ms = ui_now_ms();
    return true;
}

static void wch_stop(void) {
    /* keep the statistics: they are still there next time */
}

/* ---------- one snapshot ---------- */

static int cmp_i16(const void *a, const void *b) {
    return *(const int16_t *)a - *(const int16_t *)b;
}

typedef struct {
    uint8_t lo, hi, cat;
    int16_t peak_q4;
} run_t;

static void mains_add(chstat_t *cs, int b_q8, int64_t t_us) {
    static const int hz[2] = {50, 60};
    int64_t frac = t_us % 1000000;
    for (int k = 0; k < 2; k++) {
        int idx = (int)((frac * hz[k] % 1000000) * 64 / 1000000);
        int s = st->sin64[idx], c = st->sin64[(idx + 16) & 63];
        cs->m_c[k] += c;
        cs->m_s[k] += s;
        cs->m_bc[k] += b_q8 * c;
        cs->m_bs[k] += b_q8 * s;
    }
    cs->m_sb += b_q8;
    if (++cs->m_n < MAINS_BLOCK) return;
    float n = cs->m_n, p = cs->m_sb / (256.0f * n);
    for (int k = 0; k < 2; k++) {
        if (p > 0.08f && p < 0.92f) {
            /* sum of (b - mean) e^(j phase), against what a 0/1 sequence of that mean can reach */
            float xr = cs->m_bc[k] / 256.0f - p * cs->m_c[k], xi = cs->m_bs[k] / 256.0f - p * cs->m_s[k];
            float r = sqrtf(xr * xr + xi * xi) / 16384.0f / (2 * n * p * (1 - p));
            cs->m_score[k] = cs->m_blocks ? cs->m_score[k] * 0.7f + r * 0.3f : r;
        } else {
            cs->m_score[k] *= 0.9f;
        }
    }
    if (p > 0.08f && p < 0.92f && cs->m_blocks < 65535) cs->m_blocks++;
    cs->m_n = 0;
    cs->m_sb = 0;
    memset(cs->m_c, 0, sizeof(cs->m_c));
    memset(cs->m_s, 0, sizeof(cs->m_s));
    memset(cs->m_bc, 0, sizeof(cs->m_bc));
    memset(cs->m_bs, 0, sizeof(cs->m_bs));
}

static bool mains_flag(const chstat_t *cs, int *hz) {
    if (cs->m_blocks < 3) return false;
    int k = cs->m_score[1] >= cs->m_score[0] ? 1 : 0;
    if (hz) *hz = k ? 60 : 50;
    return cs->m_score[k] >= MAINS_ON;
}

/* 802.11b (DSSS, the 1 Mbit/s beacons): a single smooth hump about 11 MHz wide
 * centred on a 2.4 GHz channel; weak ones show only 6-11 MHz over the noise
 * (measured), too narrow for WIDE. */
static bool dsss_like(const int16_t *g, const int16_t *base, const run_t *r, unsigned slice_mhz) {
    int width = r->hi - r->lo + 1;
    if (width < 5) return false;
    int khz = ((int)slice_mhz - 40) * 1000 + (r->lo + r->hi + 1) * 625; /* centre */
    int d = (khz - 2412000) % 5000;
    if (d < 0) d += 5000;
    if (d > 1900 && d < 3100) return false;
    int pk = r->lo;
    for (int j = r->lo; j <= r->hi; j++)
        if (g[j] - base[j] > g[pk] - base[pk]) pk = j;
    for (int j = r->lo + 1; j <= pk; j++) /* rising to the peak, falling after: 4 dB of ripple allowed */
        if (g[j] - base[j] < g[j - 1] - base[j - 1] - 16) return false;
    for (int j = pk + 1; j <= r->hi; j++)
        if (g[j] - base[j] > g[j - 1] - base[j - 1] + 16) return false;
    return true;
}

static void analyze(const uint32_t *w, const plug_capture_t *c, int64_t t_us) {
    slice_t *sl = &st->sl[st->cur];
    int16_t *G = sdr_scratch(); /* MAXSEG * NG, free between captures */
    unsigned segs = cyd_segment_groups(w, c->n, GB, G);
    if (segs < 4) return;
    if (segs > MAXSEG) segs = MAXSEG;
    /* each group's noise: a low quantile of its segments, tracked slowly upwards */
    int16_t v[MAXSEG];
    for (int j = J_LO; j <= J_HI; j++) {
        for (unsigned s = 0; s < segs; s++) v[s] = G[s * NG + j];
        qsort(v, segs, sizeof(v[0]), cmp_i16);
        int32_t q = v[segs / 4] * 16;
        int32_t *f = &sl->floor_x16[j];
        if (!sl->caps)
            *f = q;
        else if (q < *f)
            *f = (*f + q) / 2;
        else
            *f += (q - *f) / 32;
    }
    int16_t fl[NG];
    int nf = 0;
    for (int j = 16; j <= 47; j++)
        if (j != 31 && j != 32) fl[nf++] = (int16_t)(sl->floor_x16[j] / 16);
    qsort(fl, nf, sizeof(fl[0]), cmp_i16);
    sl->ref_q4 = fl[nf / 2];
    bool counting = ++sl->caps > WARMUP;
    /* active groups per segment */
    int16_t base[NG];
    for (int j = J_LO; j <= J_HI; j++) {
        /* at the filter edges the 16-bit FFT rounds quiet groups to 0 (-500 dB): never
         * below 12 dB under the slice's noise */
        int b = sl->floor_x16[j] / 16;
        b = b < sl->ref_q4 - 48 ? sl->ref_q4 - 48 : b;
        base[j] = (int16_t)(b < sl->ref_q4 + CAP_Q4 ? b : sl->ref_q4 + CAP_Q4);
    }
    uint64_t act[MAXSEG];
    uint8_t on[NG] = {0};
    for (unsigned s = 0; s < segs; s++) {
        const int16_t *g = G + s * NG;
        uint64_t m = 0;
        for (int j = J_LO; j <= J_HI; j++) {
            int r = g[j] - base[j];
            bool a = r >= THR1_Q4;
            if (!a && r >= THR2_Q4)
                a = (j > J_LO && g[j - 1] - base[j - 1] >= THR2_Q4) || (j < J_HI && g[j + 1] - base[j + 1] >= THR2_Q4);
            if (a) {
                m |= 1ull << j;
                on[j]++;
            }
        }
        /* a weak wideband burst (distant Wi-Fi, 5-10 dB) crosses the group thresholds
         * only here and there and would read as scattered narrow bursts (seen on the
         * board): over each channel of the slice, a median group 5 dB up makes the
         * whole channel one burst. The median ignores a strong narrow burst. */
        for (int i = 0; i < band_count(); i++) {
            const chdef_t *d = &st->ch[band_first() + i];
            if (d->slice != st->cur) continue;
            int16_t r[16];
            int nr = 0;
            for (int j = d->j0 + 1; j < d->j1; j++) r[nr++] = (int16_t)(g[j] - base[j]);
            qsort(r, nr, sizeof(r[0]), cmp_i16);
            if (r[nr / 2] < WIDE_MED_Q4) continue;
            for (int j = d->j0 + 1; j < d->j1; j++)
                if (!(m >> j & 1)) {
                    m |= 1ull << j;
                    on[j]++;
                }
        }
        act[s] = m;
    }
    /* steady: on in (nearly) every segment, snapshot after snapshot */
    for (int j = J_LO; j <= J_HI; j++) {
        int target = on[j] + 1 >= (int)segs ? 256 : 0;
        sl->steady_q8[j] = (uint16_t)(sl->steady_q8[j] + (target - (int)sl->steady_q8[j]) / 16);
    }
    if (!counting) return;
    sl->segs += segs;
    int first = band_first(), cnt = band_count();
    int busy[N5], ncat[N5][NCAT]; /* by channel of the band (N5 >= N24) */
    int16_t peak[N5];
    memset(busy, 0, sizeof(busy));
    memset(ncat, 0, sizeof(ncat));
    memset(peak, 0, sizeof(peak));
    for (unsigned s = 0; s < segs; s++) {
        const int16_t *g = G + s * NG;
        uint64_t m = act[s];
        run_t runs[MAXRUN];
        int nr = 0;
        for (int j = J_LO; j <= J_HI && nr < MAXRUN;) {
            if (!(m >> j & 1)) {
                j++;
                continue;
            }
            run_t *r = &runs[nr++];
            r->lo = (uint8_t)j;
            int nact = 0, nst = 0, pk = -10000;
            while (j <= J_HI && ((m >> j & 1) || (j + 1 <= J_HI && (m >> (j + 1) & 1)))) { /* one gap allowed */
                if (m >> j & 1) {
                    nact++;
                    if (sl->steady_q8[j] >= STEADY_ON) nst++;
                    sl->act[j]++;
                    if (g[j] - base[j] > pk) pk = g[j] - base[j];
                    r->hi = (uint8_t)j;
                }
                j++;
            }
            int width = r->hi - r->lo + 1;
            r->cat = nst * 2 > nact ? CAT_STEADY : width >= 10 ? CAT_WIDE : width <= 3 ? CAT_NARROW : CAT_MID;
            if (r->cat == CAT_MID && !st->band5 && dsss_like(g, base, r, sl->mhz)) r->cat = CAT_WIDE;
            r->peak_q4 = (int16_t)pk;
            if (r->cat == CAT_NARROW) {
                unsigned k = st->nr_n++ % 32;
                st->nr_log[k].slice_mhz = sl->mhz;
                st->nr_log[k].lo = r->lo;
                st->nr_log[k].hi = r->hi;
                st->nr_log[k].seg = (uint8_t)s;
                st->nr_log[k].visit = (uint8_t)st->visit;
                st->nr_log[k].peak_q4 = r->peak_q4;
                st->nr_log[k].gap_us = st->gap_us;
            }
            if (r->cat == CAT_NARROW)
                for (int k = r->lo; k <= r->hi; k++) sl->nar[k]++;
        }
        for (int i = 0; i < cnt; i++) {
            const chdef_t *d = &st->ch[first + i];
            if (d->slice != st->cur) continue;
            int best = -1, bo = 0;
            for (int k = 0; k < nr; k++) {
                int lo = runs[k].lo > d->j0 ? runs[k].lo : d->j0, hi = runs[k].hi < d->j1 ? runs[k].hi : d->j1;
                if (hi - lo + 1 > bo) {
                    bo = hi - lo + 1;
                    best = k;
                }
            }
            if (best < 0) continue;
            busy[i]++;
            ncat[i][runs[best].cat]++;
            if (runs[best].peak_q4 > peak[i]) peak[i] = runs[best].peak_q4;
        }
    }
    for (int i = 0; i < cnt; i++) {
        const chdef_t *d = &st->ch[first + i];
        if (d->slice != st->cur) continue;
        chstat_t *cs = &st->cs[first + i];
        cs->segs += segs;
        cs->busy += busy[i];
        for (int k = 0; k < NCAT; k++) cs->cat[k] += ncat[i][k];
        uint32_t b16 = (uint32_t)busy[i] * 65536u / segs;
        cs->recent_q16 = cs->recent_q16 ? (uint32_t)((int64_t)cs->recent_q16 + ((int64_t)b16 - cs->recent_q16) / 16)
                                        : b16 + 1;
        if (peak[i] > cs->peak_q4) cs->peak_q4 = peak[i];
        mains_add(cs, busy[i] * 256 / (int)segs, t_us);
    }
}

/* ---------- Wi-Fi listen, log ---------- */

static void listen_now(void) {
    int first = band_first(), cnt = band_count(), i;
    if (st->listen_req >= first && st->listen_req < first + cnt) {
        i = st->listen_req;
    } else {
        i = first + st->listen_rr % cnt;
        st->listen_rr++;
    }
    st->listen_req = -1;
    sdr_release(); /* the Wi-Fi receiver needs the radio in its normal mode */
    wifi_listen_one(st->ch[i].num, LISTEN_DWELL_MS, &st->cs[i].heard);
    st->cs[i].heard_ms = ui_now_ms();
}

static void log_minute(void) {
    int first = band_first(), cnt = band_count();
    char line[256], pos[64];
    ble_pos_csv(pos, sizeof(pos));
    int l = snprintf(line, sizeof(line), "%lld,%s,%s", (long long)(ui_now_ms() / 1000), pos, st->band5 ? "5" : "2.4");
    bool any = false;
    for (int i = 0; i < cnt && l < (int)sizeof(line) - 8; i++) {
        chstat_t *cs = &st->cs[first + i];
        uint32_t ds = cs->segs - cs->log_segs, db = cs->busy - cs->log_busy;
        if (ds) {
            l += snprintf(line + l, sizeof(line) - l, ",%u.%u", (unsigned)(db * 1000 / ds / 10),
                          (unsigned)(db * 1000 / ds % 10));
            any = true;
        } else {
            l += snprintf(line + l, sizeof(line) - l, ",");
        }
        cs->log_segs = cs->segs;
        cs->log_busy = cs->busy;
    }
    /* uptime s, utc, lat, lon, acc m, band, busy % of each channel of the band over the last minute */
    if (any) ui_log_append("wifi_channels.csv", line);
}

/* ---------- plugin hooks ---------- */

static bool wch_plan(plug_capture_t *c) {
    c->mhz = st->sl[st->cur].mhz;
    c->rate = SDR_RATE_80M;
    c->bw_mhz = 0;
    c->n = SDR_MAX_SAMPLES;
    return true;
}

static void wch_process(const uint32_t *w, const plug_capture_t *c, int64_t t_end_us) {
    int64_t t0_us = t_end_us - (int64_t)c->n / 80; /* 80 samples per us */
    st->gap_us = st->last_end_us ? (uint32_t)(t0_us - st->last_end_us) : 0;
    st->last_end_us = t_end_us;
    if (w && c->mhz == st->sl[st->cur].mhz) analyze(w, c, t_end_us);
    if (++st->visit >= VISIT) {
        st->visit = 0;
        st->cur = slice_first() + (st->cur - slice_first() + 1) % slice_count();
    }
    int64_t t = ui_now_ms();
    if (st->listen_req >= 0 || t - st->listen_ms >= LISTEN_EVERY_MS) {
        listen_now();
        st->listen_ms = ui_now_ms();
    }
    if (t - st->log_ms >= LOG_EVERY_MS) {
        st->log_ms = t;
        log_minute();
    }
}

/* ---------- drawing ---------- */

static uint16_t cat_colour(int k) {
    switch (k) {
    case CAT_WIDE: return ui_rgb(90, 140, 255);
    case CAT_MID: return ui_rgb(150, 150, 150);
    case CAT_NARROW: return ui_rgb(60, 220, 120);
    default: return ui_rgb(255, 150, 40);
    }
}
#define C_MAINS ui_rgb(255, 60, 60)
#define C_BEST  ui_rgb(60, 255, 90)

/* bar of channel i of the band: x0..x1 */
static void bar_span(int i, int *x0, int *x1) {
    if (!st->band5) {
        int cx = 40 + i * 20;
        *x0 = cx - 7;
        *x1 = cx + 7;
    } else {
        int sub = i < 8 ? 0 : i < 20 ? 1 : 2;
        *x0 = 10 + i * 10 + sub * 10;
        *x1 = *x0 + 7;
    }
}

static unsigned busy_pm(const chstat_t *cs) {
    return cs->segs ? (unsigned)((uint64_t)cs->busy * 1000 / cs->segs) : 0;
}

static void fmt_pct(char *b, size_t n, unsigned pm) {
    if (pm >= 100)
        snprintf(b, n, "%u%%", (pm + 5) / 10);
    else
        snprintf(b, n, "%u.%u%%", pm / 10, pm % 10);
}

static bool is_dfs(int num) {
    return num >= 52 && num <= 144;
}

static void layout(void) {
    int first = band_first(), cnt = band_count();
    memset(st->xmap, -1, sizeof(st->xmap));
    unsigned top = 0;
    for (int i = 0; i < cnt; i++) {
        int x0, x1;
        bar_span(i, &x0, &x1);
        for (int x = x0; x <= x1 && x < UI_W; x++) st->xmap[x] = (int8_t)i;
        unsigned pm = busy_pm(&st->cs[first + i]);
        if (pm > top) top = pm;
    }
    st->scale_pct = top <= 250 ? 25 : top <= 500 ? 50 : 100;
    for (int i = 0; i < cnt; i++) {
        const chstat_t *cs = &st->cs[first + i];
        unsigned acc = 0;
        for (int k = 0; k < NCAT; k++) {
            acc += cs->segs ? (unsigned)((uint64_t)cs->cat[k] * BAR_H * 100 / ((uint64_t)cs->segs * st->scale_pct)) : 0;
            st->hcum[first + i][k] = (uint8_t)(acc > BAR_H ? BAR_H : acc);
        }
        unsigned r = (unsigned)((uint64_t)cs->recent_q16 * BAR_H * 100 / (65536ull * st->scale_pct));
        st->hrec[first + i] = (uint8_t)(cs->segs ? (r >= BAR_H ? BAR_H - 1 : r) : 255);
    }
    /* best: 2.4 GHz among 1, 6 and 11; 5 GHz any channel, and the best 80 MHz block */
    st->best = st->best80 = -1;
    unsigned bp = ~0u;
    for (int i = 0; i < cnt; i++) {
        const chstat_t *cs = &st->cs[first + i];
        int num = st->ch[first + i].num;
        if (cs->segs < MIN_SEGS || (!st->band5 && num != 1 && num != 6 && num != 11)) continue;
        unsigned pm = busy_pm(cs) + (is_dfs(num) ? DFS_PENALTY_PM : 0);
        if (pm < bp) {
            bp = pm;
            st->best = i;
        }
    }
    if (st->band5) {
        unsigned b80 = ~0u;
        for (int blk = 0; blk < N5 / 4; blk++) {
            unsigned sum = 0;
            bool ok = true;
            for (int k = 0; k < 4; k++) {
                const chstat_t *cs = &st->cs[N24 + blk * 4 + k];
                ok &= cs->segs >= MIN_SEGS;
                sum += busy_pm(cs) + (is_dfs(st->ch[N24 + blk * 4 + k].num) ? DFS_PENALTY_PM : 0);
            }
            if (ok && sum < b80) {
                b80 = sum;
                st->best80 = blk;
            }
        }
    }
}

static void build_info(void) {
    int i = st->info;
    const chdef_t *d = &st->ch[i];
    const chstat_t *cs = &st->cs[i];
    char b[64], p[12];
    int x = 16, y = 40;
    ui_rect(8, 34, UI_W - 8, BTN_Y0 - 4, ui_col.panel, true, ui_col.border);
    fmt_pct(p, sizeof(p), busy_pm(cs));
    snprintf(b, sizeof(b), "CH %u  %u MHZ  BUSY %s", d->num, d->mhz, cs->segs ? p : "-");
    ui_text(x, y, 1, ui_col.accent, b);
    y += 13;
    fmt_pct(p, sizeof(p), (unsigned)((uint64_t)cs->recent_q16 * 1000 / 65536));
    snprintf(b, sizeof(b), "RECENTLY %s   %lu SEGMENTS (%lu MS)", p, (unsigned long)cs->segs,
             (unsigned long)(cs->segs * 128 / 10000));
    ui_text(x, y, 1, ui_col.dim, b);
    y += 13;
    int xx = x;
    for (int k = 0; k < NCAT; k++) {
        fmt_pct(p, sizeof(p), cs->segs ? (unsigned)((uint64_t)cs->cat[k] * 1000 / cs->segs) : 0);
        snprintf(b, sizeof(b), "%s %s", cat_names[k], p);
        ui_text(xx, y, 1, cat_colour(k), b);
        xx += ui_text_width(b, 1) + 10;
    }
    y += 13;
    if (cs->busy) {
        snprintf(b, sizeof(b), "STRONGEST BURST %d DB OVER THE NOISE", cs->peak_q4 / 4);
        ui_text(x, y, 1, ui_col.text, b);
        y += 13;
    }
    /* where the narrow bursts are */
    const slice_t *sl = &st->sl[d->slice];
    if (cs->segs && cs->cat[CAT_NARROW] * 200 > cs->segs) {
        int bj = d->j0;
        for (int j = d->j0; j <= d->j1; j++)
            if (sl->nar[j] > sl->nar[bj]) bj = j;
        int khz = (sl->mhz - 40) * 1000 + bj * 1250 + 625;
        int mhz = (khz + 500) / 1000;
        const char *what = "BLUETOOTH OR OTHER";
        if (abs(mhz - 2402) <= 1 || abs(mhz - 2426) <= 1 || abs(mhz - 2480) <= 1)
            what = "BLE ADVERTISING";
        else if (mhz >= 2404 && mhz <= 2481 && abs((mhz - 2405 + 2) % 5 - 2) <= 1)
            what = "ZIGBEE/THREAD OR BLE";
        snprintf(b, sizeof(b), "NARROW BURSTS MOSTLY AT %d MHZ: %s", mhz, what);
        ui_text(x, y, 1, cat_colour(CAT_NARROW), b);
        y += 13;
    }
    int hz;
    if (mains_flag(cs, &hz)) {
        snprintf(b, sizeof(b), "ON/OFF WITH THE %d HZ MAINS: MICROWAVE OVEN?", hz);
        ui_text(x, y, 1, C_MAINS, b);
        y += 13;
    }
    if (cs->heard_ms) {
        const wifi_heard_t *h = &cs->heard;
        unsigned age = (unsigned)((ui_now_ms() - cs->heard_ms) / 1000);
        if (!h->ok)
            snprintf(b, sizeof(b), "WI-FI LISTEN: CHANNEL NOT ALLOWED (%u S AGO)", age);
        else
            snprintf(b, sizeof(b), "WI-FI LISTEN %u S AGO: %u NETWORK%s, %u FRAMES", age, h->nets, h->nets == 1 ? "" : "S",
                     h->frames);
        ui_text(x, y, 1, ui_col.text, b);
        y += 13;
        if (h->ok && h->beacons) {
            snprintf(b, sizeof(b), "  STRONGEST \"%.20s\" %d DBM", h->ssid[0] ? h->ssid : "HIDDEN", h->beacon_rssi);
            ui_text(x, y, 1, ui_col.dim, b);
            y += 13;
        } else if (h->ok && h->frames) {
            snprintf(b, sizeof(b), "  NO BEACONS, STRONGEST FRAME %d DBM", h->rssi);
            ui_text(x, y, 1, ui_col.dim, b);
            y += 13;
        }
    } else {
        ui_text(x, y, 1, ui_col.dim, "WI-FI LISTEN: NOT YET");
        y += 13;
    }
    if (is_dfs(d->num)) {
        ui_text(x, y, 1, ui_col.dim, "DFS: ROUTERS CHECK FOR RADAR BEFORE USE");
        y += 13;
    }
    if (d->mhz + 10 > TESTED_MAX_MHZ) ui_text(x, y, 1, ui_col.peak, "ABOVE 5850 MHZ: UNTESTED ON C5");
    ui_button(16, BTN_Y0 - 30, 150, BTN_Y0 - 8, ID_INFO_LISTEN, false, "LISTEN NOW");
    ui_button(170, BTN_Y0 - 30, UI_W - 16, BTN_Y0 - 8, ID_INFO_CLOSE, false, "CLOSE");
}

static void buttons(void) {
    static const char *const labels[] = {"SPECTRUM", "2.4 GHZ", "5 GHZ", "CLEAR"};
    int on = st->band5 ? 4 : 2;
    for (int i = 0; i < 4; i++) {
        int x0 = i * UI_W / 4, x1 = (i + 1) * UI_W / 4;
        ui_button(x0 + 1, BTN_Y0 + 1, x1 - 1, UI_H, ID_BTN + i, (on >> i) & 1, labels[i]);
    }
}

static void build_chart(void) {
    int first = band_first(), cnt = band_count();
    char b[64], p[12];
    /* header: the best channel */
    if (st->best < 0) {
        snprintf(b, sizeof(b), "MEASURING %s...", st->band5 ? "5 GHZ" : "2.4 GHZ");
        ui_text(4, HEAD_Y, 1, ui_col.dim, b);
    } else if (!st->band5) {
        fmt_pct(p, sizeof(p), busy_pm(&st->cs[st->best]));
        snprintf(b, sizeof(b), "BEST OF 1/6/11: CH %u, BUSY %s", st->ch[st->best].num, p);
        ui_text(4, HEAD_Y, 1, C_BEST, b);
    } else {
        fmt_pct(p, sizeof(p), busy_pm(&st->cs[N24 + st->best]));
        int l = snprintf(b, sizeof(b), "BEST CH %u%s %s", st->ch[N24 + st->best].num,
                         is_dfs(st->ch[N24 + st->best].num) ? " DFS" : "", p);
        if (st->best80 >= 0) {
            unsigned sum = 0;
            for (int k = 0; k < 4; k++) sum += busy_pm(&st->cs[N24 + st->best80 * 4 + k]);
            fmt_pct(p, sizeof(p), sum / 4);
            snprintf(b + l, sizeof(b) - l, "  80M %u-%u%s %s", ch5_num[st->best80 * 4], ch5_num[st->best80 * 4 + 3],
                     is_dfs(ch5_num[st->best80 * 4]) ? " DFS" : "", p);
        }
        ui_text(4, HEAD_Y, 1, C_BEST, b);
    }
    /* colour key and scale */
    int x = 4;
    for (int k = 0; k < NCAT; k++) {
        ui_text(x, LEG_Y, 1, cat_colour(k), cat_names[k]);
        x += ui_text_width(cat_names[k], 1) + 8;
    }
    ui_text(x, LEG_Y, 1, C_MAINS, "MAINS");
    snprintf(b, sizeof(b), "TOP %d%%", st->scale_pct);
    ui_text(UI_W - 4 - ui_text_width(b, 1), LEG_Y, 1, ui_col.dim, b);
    /* numbers */
    for (int i = 0; i < cnt; i++) {
        const chstat_t *cs = &st->cs[first + i];
        const chdef_t *d = &st->ch[first + i];
        int x0, x1;
        bar_span(i, &x0, &x1);
        int cx = (x0 + x1 + 1) / 2;
        int top = BAR_BOT - st->hcum[first + i][NCAT - 1];
        bool mains = mains_flag(cs, NULL);
        if (!st->band5) {
            if (cs->segs) {
                unsigned pm = busy_pm(cs);
                snprintf(b, sizeof(b), "%u", (pm + 5) / 10);
                int ty = top - 10 < 51 ? 51 : top - 10;
                ui_text_center(cx, ty, 1, mains ? C_MAINS : ui_col.text, b);
            }
            snprintf(b, sizeof(b), "%u", d->num);
            ui_text_center(cx, LAB_Y, 1, i == st->best ? C_BEST : ui_col.text, b);
        } else {
            if (i % 4 == 0) {
                snprintf(b, sizeof(b), "%u", d->num);
                ui_text(x0, LAB_Y, 1, is_dfs(d->num) ? ui_col.dim : d->mhz > TESTED_MAX_MHZ ? ui_col.peak : ui_col.text, b);
            }
            if (mains) ui_text_center(cx, top - 10 < 51 ? 51 : top - 10, 1, C_MAINS, "M");
        }
        if (i == st->best) ui_rect(x0, BAR_BOT + 1, x1, BAR_BOT + 2, C_BEST, false, 0);
    }
    if (st->band5 && st->best80 >= 0) {
        int x0, x1, y0, y1;
        bar_span(st->best80 * 4, &x0, &y0);
        bar_span(st->best80 * 4 + 3, &y1, &x1);
        ui_rect(x0, LAB_Y + 9, x1, LAB_Y + 9, C_BEST, false, 0);
    }
    /* footer: the last Wi-Fi listen */
    int last = -1;
    for (int i = 0; i < cnt; i++)
        if (st->cs[first + i].heard_ms && (last < 0 || st->cs[first + i].heard_ms > st->cs[last].heard_ms)) last = first + i;
    if (last >= 0) {
        const wifi_heard_t *h = &st->cs[last].heard;
        if (h->ok)
            snprintf(b, sizeof(b), "LISTEN CH %u: %u NETWORK%s, %u FRAMES", st->ch[last].num, h->nets,
                     h->nets == 1 ? "" : "S", h->frames);
        else
            snprintf(b, sizeof(b), "LISTEN CH %u: NOT ALLOWED", st->ch[last].num);
        ui_text(4, FOOT_Y, 1, ui_col.dim, b);
    }
    ui_text(UI_W - 4 - ui_text_width("TAP A BAR", 1), FOOT_Y, 1, ui_col.dim, "TAP A BAR");
    ui_hit(0, BAR_TOP - 12, UI_W, STRIP_Y1 + 1, ID_CHART);
}

static void wch_build(void) {
    ui_text(64, 15, 1, ui_col.accent, st->band5 ? "5 GHZ AIRTIME" : "2.4 GHZ AIRTIME");
    layout();
    if (st->info >= 0)
        build_info();
    else
        build_chart();
    buttons();
}

/* activity strip: share of segments each 1.25 MHz group was active */
static uint16_t strip_colour(int x) {
    const slice_t *sl;
    int j;
    if (!st->band5) {
        int khz = 2402000 + x * 250; /* 2402..2482 MHz over the screen */
        int s = khz < 2432000 ? 0 : khz < 2452000 ? 1 : 2;
        sl = &st->sl[s];
        j = (khz - (sl->mhz - 40) * 1000) / 1250;
    } else {
        int i = -1;
        for (int k = 0; k < N5; k++) {
            int x0, x1;
            bar_span(k, &x0, &x1);
            if (x >= x0 && x < x0 + 10) {
                i = k;
                break;
            }
        }
        if (i < 0) return ui_col.bg;
        int x0, x1;
        bar_span(i, &x0, &x1);
        const chdef_t *d = &st->ch[N24 + i];
        sl = &st->sl[d->slice];
        j = d->j0 + (x - x0) * 16 / 10;
    }
    if (j < J_LO || j > J_HI || !sl->segs) return ui_col.panel;
    unsigned pm = (unsigned)((uint64_t)sl->act[j] * 1000 / sl->segs);
    int v = (int)(pm * 255 / 300); /* 30% active = top of the scale */
    return ui_heat(v > 255 ? 255 : v);
}

static void wch_render_row(int y, uint16_t *row) {
    uint16_t bg = ui_col.bg;
    if (st->info >= 0 || y < BAR_TOP || y >= BTN_Y0) {
        for (int x = 0; x < UI_W; x++) row[x] = y >= BTN_Y0 ? ui_col.tool : bg;
        return;
    }
    int first = band_first();
    if (y < BAR_BOT) {
        int yb = BAR_BOT - 1 - y;
        bool grid = yb == BAR_H / 2 || yb == BAR_H - 1;
        uint16_t cc[NCAT];
        for (int k = 0; k < NCAT; k++) cc[k] = cat_colour(k);
        for (int x = 0; x < UI_W; x++) {
            int i = st->xmap[x];
            uint16_t c = grid && (x & 3) == 0 ? ui_col.grid : bg;
            if (i >= 0) {
                const uint8_t *h = st->hcum[first + i];
                for (int k = 0; k < NCAT; k++)
                    if (yb < h[k]) {
                        c = cc[k];
                        break;
                    }
                if (mains_flag(&st->cs[first + i], NULL) && (x == 0 || st->xmap[x - 1] != i || x == UI_W - 1 || st->xmap[x + 1] != i))
                    c = C_MAINS;
                if (st->hrec[first + i] == yb) c = ui_col.text;
            }
            row[x] = c;
        }
        return;
    }
    if (y == BAR_BOT) {
        for (int x = 0; x < UI_W; x++) row[x] = ui_col.grid;
        return;
    }
    if (y >= STRIP_Y0 && y < STRIP_Y1) {
        for (int x = 0; x < UI_W; x++) row[x] = strip_colour(x);
        return;
    }
    for (int x = 0; x < UI_W; x++) row[x] = bg;
}

static void wch_tap(int id, int x, int y) {
    (void)y;
    if (st->info >= 0) {
        if (id == ID_INFO_LISTEN) {
            st->listen_req = st->info;
            ui_message("LISTENING...");
        } else if (id == ID_INFO_CLOSE || id == ID_CHART) {
            st->info = -1;
        }
        if (id < ID_BTN || id >= ID_BTN + 4) return;
    }
    if (id == ID_CHART) {
        int best = -1, bd = 1000;
        for (int i = 0; i < band_count(); i++) {
            int x0, x1;
            bar_span(i, &x0, &x1);
            int dd = abs(x - (x0 + x1) / 2);
            if (dd < bd) {
                bd = dd;
                best = i;
            }
        }
        if (best >= 0) st->info = band_first() + best;
        return;
    }
    switch (id - ID_BTN) {
    case 0: ui_exit_plugin(); break;
    case 1: band_select(false); break;
    case 2: band_select(true); break;
    case 3:
        stats_clear();
        ui_message("CLEARED");
        break;
    }
}

/* ---------- power cycle, USB ---------- */

static size_t wch_state_save(uint8_t *b, size_t n) {
    if (n < 2) return 0;
    b[0] = 1;
    b[1] = st->band5;
    return 2;
}

static void wch_state_load(const uint8_t *b, size_t n) {
    if (n < 2 || b[0] != 1) return;
    band_select(b[1] != 0);
}

void wifi_chan_usb_dump(void) {
    if (!st) return;
    printf("\nCYD-WCH band ch mhz segs busy_pm wifi_pm other_pm narrow_pm steady_pm recent_pm peak_db mains50_x100 mains60_x100 "
           "blocks listen_age_s frames beacons nets rssi\n");
    int64_t t = ui_now_ms();
    for (int i = 0; i < NCHAN; i++) {
        const chstat_t *cs = &st->cs[i];
        if (!cs->segs && !cs->heard_ms) continue;
        unsigned pm[NCAT];
        for (int k = 0; k < NCAT; k++) pm[k] = cs->segs ? (unsigned)((uint64_t)cs->cat[k] * 1000 / cs->segs) : 0;
        printf("CYD-WCH %s %u %u %lu %u %u %u %u %u %u %d %d %d %u %d %u %u %u %d\n", i < N24 ? "2.4" : "5",
               st->ch[i].num, st->ch[i].mhz, (unsigned long)cs->segs, busy_pm(cs), pm[0], pm[1], pm[2], pm[3],
               (unsigned)((uint64_t)cs->recent_q16 * 1000 / 65536), cs->peak_q4 / 4, (int)(cs->m_score[0] * 100),
               (int)(cs->m_score[1] * 100), cs->m_blocks, cs->heard_ms ? (int)((t - cs->heard_ms) / 1000) : -1,
               cs->heard.frames, cs->heard.beacons, cs->heard.nets, cs->heard.rssi);
    }
    for (int s = 0; s < NSLICE; s++) {
        const slice_t *sl = &st->sl[s];
        if (!sl->caps) continue;
        printf("CYD-WCHS %u caps %lu ref %d steady", sl->mhz, (unsigned long)sl->caps, sl->ref_q4 / 4);
        for (int j = J_LO; j <= J_HI; j++)
            if (sl->steady_q8[j] >= STEADY_ON) printf(" %d", (sl->mhz - 40) * 1000 + j * 1250 + 625);
        printf("\n");
    }
    unsigned n = st->nr_n < 32 ? st->nr_n : 32;
    for (unsigned i = 0; i < n; i++) {
        unsigned k = (st->nr_n - n + i) % 32;
        printf("CYD-WCHN %u MHz %d-%d kHz seg %u visit %u peak %d dB gap %lu us\n", st->nr_log[k].slice_mhz,
               (st->nr_log[k].slice_mhz - 40) * 1000 + st->nr_log[k].lo * 1250,
               (st->nr_log[k].slice_mhz - 40) * 1000 + (st->nr_log[k].hi + 1) * 1250, st->nr_log[k].seg,
               st->nr_log[k].visit, st->nr_log[k].peak_q4 / 4, (unsigned long)st->nr_log[k].gap_us);
    }
    printf("CYD-WCH END\n");
}

const plugin_t plugin_wifi = {
    .name = "WI-FI CHAN",
    .note = "AIRTIME, NOISE",
    .frame_us = 110000,
    .start = wch_start,
    .stop = wch_stop,
    .plan = wch_plan,
    .process = wch_process,
    .build = wch_build,
    .render_row = wch_render_row,
    .tap = wch_tap,
    .state_save = wch_state_save,
    .state_load = wch_state_load,
};
