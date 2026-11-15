/* Pulsed-radar detection and tracking. See rdr_dsp.h. */
#include "rdr_dsp.h"

#include <math.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "fpv_dsp.h" /* fpv_atan2 */

#ifdef ESP_PLATFORM
#include "esp_heap_caps.h"
#define RDR_ALLOC(n) heap_caps_malloc((n), MALLOC_CAP_SPIRAM)
#else
#define RDR_ALLOC(n) malloc(n)
#endif

static inline int sext10(uint32_t v) {
    return (int)((v & 0x3ffu) ^ 0x200u) - 0x200;
}

int rdr_db4(uint64_t p) {
    if (!p) return -2000;
    int k = 63 - __builtin_clzll(p);
    uint32_t m = k >= 8 ? (uint32_t)(p >> (k - 8)) & 255 : (uint32_t)(p << (8 - k)) & 255;
    int32_t l2 = k * 256 + (int32_t)m; /* log2 in Q8, linear mantissa (within 0.3 dB) */
    return (int)((l2 * 3083) >> 16);   /* * 40*log10(2) / 256 */
}

static int cmp_u32(const void *a, const void *b) {
    uint32_t x = *(const uint32_t *)a, y = *(const uint32_t *)b;
    return x < y ? -1 : x > y;
}

typedef struct {
    const uint32_t *w;
    int mi, mq;
} iq_t;

static inline uint32_t pw_at(const iq_t *q, unsigned j, int *ii, int *qq) {
    int i = sext10(q->w[j]) - q->mi, v = q->mq - sext10(q->w[j] >> 10); /* the dump stores -Q */
    if (ii) {
        *ii = i;
        *qq = v;
    }
    return (uint32_t)(i * i + v * v);
}

/* Analyse one burst [a, b); returns true when it is radar-like. L: power
 * smoothing length (about 0.2 us). */
static bool analyse_run(const iq_t *q, unsigned n, unsigned fs, unsigned a, unsigned b, unsigned L, uint32_t noise,
                        rdr_pulse_t *out) {
    unsigned lo = a > L ? a - L : 0, hi = b + L < n ? b + L : n;
    /* smoothed power: mean over the L samples ending at j */
    uint32_t peak = 0;
    bool clipped = false;
    uint64_t box = 0;
    for (unsigned j = lo; j < hi; j++) {
        box += pw_at(q, j, NULL, NULL);
        if (j >= lo + L) box -= pw_at(q, j - L, NULL, NULL);
        if (j + 1 >= lo + L && box / L > peak) peak = (uint32_t)(box / L);
        int si = sext10(q->w[j]), sq = sext10(q->w[j] >> 10);
        if (si >= 510 || si <= -511 || sq >= 510 || sq <= -511) clipped = true;
    }
    if (!peak) return false;
    /* half-power width and rising edge on the smoothed power (the box delays it by (L-1)/2) */
    unsigned nhalf = 0;
    int first = -1, last = -1;
    uint32_t prev = 0;
    int32_t start_q8 = 0;
    box = 0;
    for (unsigned j = lo; j < hi; j++) {
        box += pw_at(q, j, NULL, NULL);
        if (j >= lo + L) box -= pw_at(q, j - L, NULL, NULL);
        if (j + 1 < lo + L) continue;
        uint32_t m = (uint32_t)(box / L);
        if (m * 2 >= peak) {
            nhalf++;
            last = (int)j - (int)(L - 1) / 2;
            if (first < 0) {
                first = (int)j;
                start_q8 = (int32_t)(j << 8);
                if (m > prev) start_q8 -= (int32_t)((uint64_t)(m - peak / 2) * 256 / (m - prev));
                start_q8 -= (int32_t)((L - 1) * 128);
            }
        }
        prev = m;
    }
    if (first < 0) return false;
    first -= (int)(L - 1) / 2;
    out->width_ns = (int32_t)((uint64_t)nhalf * 1000000000u / fs);
    out->start_q8 = start_q8;
    out->peak = peak;
    out->clipped = clipped;
    if (out->width_ns < 750) return false; /* DFS test radars start at 0.8 us (ETSI) or 1 us (FCC); Wi-Fi scraps are shorter */
    /* a pulse is one block of power: OFDM's scattered peaks are not */
    if (nhalf * 10 < (unsigned)(last - first + 1) * 7) return false;
    /* envelope over the whole burst, frequency where the signal is strong */
    uint64_t sp = 0, sp2 = 0;
    int64_t sx = 0, sy = 0, sxy = 0, sxx = 0, syy = 0;
    int nf = 0;
    int pi = 0, pq = 0;
    uint32_t pprev = 0;
    unsigned c0 = (unsigned)first, c1 = (unsigned)last + 1; /* the half-power core */
    if (c1 - c0 > 4) {
        c0++;
        c1--;
    }
    for (unsigned j = c0; j < c1; j++) {
        uint32_t p4 = pw_at(q, j, NULL, NULL) >> 4;
        sp += p4;
        sp2 += (uint64_t)p4 * p4;
    }
    for (unsigned j = c0 > 0 ? c0 - 1 : 0; j < c1; j++) {
        int i, v;
        uint32_t p = pw_at(q, j, &i, &v);
        if (j >= c0 && p * 4 >= peak && pprev * 4 >= peak) {
            int32_t re = i * pi + v * pq, im = v * pi - i * pq;
            int64_t khz = (int64_t)fpv_atan2(im, re) * fs / 65536 / 1000;
            int64_t x = (int64_t)j - first;
            sx += x;
            sy += khz;
            sxy += x * khz;
            sxx += x * x;
            syy += khz * khz;
            nf++;
        }
        pi = i;
        pq = v;
        pprev = p;
    }
    unsigned len = c1 - c0;
    (void)a;
    (void)b;
    out->env_x100 = sp ? (int)(100.0 * len * (double)sp2 / ((double)sp * (double)sp)) : 999;
    if (nf < 2) {
        out->freq_hz = nf ? (int32_t)(sy * 1000) : 0;
        out->chirp_hz = 0;
        out->spread_hz = 0;
    } else {
        double N = nf, mx = sx / N, my = sy / N;
        double cxx = sxx - sx * mx, cxy = sxy - sx * my, cyy = syy - sy * my;
        double slope = cxx > 0 ? cxy / cxx : 0; /* kHz per sample */
        double res = (cyy - slope * cxy) / N;
        out->freq_hz = (int32_t)(my * 1000);
        out->chirp_hz = (int32_t)(slope * nhalf * 1000);
        out->spread_hz = (int32_t)(sqrt(res > 0 ? res : 0) * 1000);
    }
    /* Radar: a constant envelope and a steady (or straight-line swept)
     * frequency, as far as the noise allows. With a per-sample signal-to-noise
     * ratio r, a constant carrier plus noise has E p^2 / (E p)^2 =
     * (r^2 + 4r + 2) / (r + 1)^2, and its sample-to-sample phase wanders by
     * about 1/sqrt(r) rad. Wi-Fi and other OFDM fluctuate far more than that
     * once they are strong; even a few of their subcarriers (the edge of a
     * Wi-Fi channel at the filter's edge) do. */
    double r = noise ? (double)peak / noise - 1 : 1000;
    if (r < 1) r = 1;
    double env_exp = (r * r + 4 * r + 2) / ((r + 1) * (r + 1));
    double spread_exp = 1.4 * fs / (2 * M_PI * sqrt(r)); /* rms, samples down to a quarter of the peak */
    return out->env_x100 < env_exp * 100 + 12 && out->spread_hz < spread_exp * 1.5 + 300000;
}

void rdr_find_pulses(const uint32_t *w, unsigned n, unsigned fs, rdr_snap_t *s) {
    memset(s, 0, sizeof(*s));
    if (n < 256) return;
    int32_t si = 0, sq = 0;
    for (unsigned j = 0; j < n; j++) {
        si += sext10(w[j]);
        sq += sext10(w[j] >> 10);
    }
    iq_t q = {w, si / (int)n, sq / (int)n};
    s->mean_i = q.mi;
    s->mean_q = q.mq;
    /* noise: 30th percentile of the block means (pulses and bursts are rare) */
    static uint32_t *blk;
    if (!blk && !(blk = RDR_ALLOC(256 * sizeof(uint32_t)))) return;
    unsigned nb = n / 64 > 256 ? 256 : n / 64, bl = n / nb;
    for (unsigned b = 0; b < nb; b++) {
        uint64_t acc = 0;
        for (unsigned j = b * bl; j < (b + 1) * bl; j++) acc += pw_at(&q, j, NULL, NULL);
        blk[b] = (uint32_t)(acc / bl);
    }
    qsort(blk, nb, sizeof(blk[0]), cmp_u32);
    uint32_t noise = blk[nb * 3 / 10];
    if (noise < 1) noise = 1;
    s->noise = noise;
    /* bursts: power averaged over about 0.2 us, well over the noise. Longer
     * averages fluctuate less, so they can use a lower threshold for the same
     * (negligible) false-alarm rate. */
    unsigned L = fs / 5000000;
    if (L < 4) L = 4;
    if (L > 16) L = 16;
    uint32_t on_f = L >= 16 ? 5 : L >= 8 ? 6 : 8, off_f = L >= 16 ? 2 : 3;
    uint64_t on = (uint64_t)noise * L * on_f, off = (uint64_t)noise * L * off_f;
    uint32_t ring[16] = {0};
    uint64_t box = 0;
    bool in = false;
    unsigned a = 0;
    unsigned max_len = (unsigned)((uint64_t)fs * 150 / 1000000); /* 150 us */
    for (unsigned j = 0; j < n; j++) {
        uint32_t p = pw_at(&q, j, NULL, NULL);
        box = box + p - ring[j % L];
        ring[j % L] = p;
        if (j + 1 < L) continue;
        if (!in && box >= on) {
            in = true;
            a = j + 1 - L;
        } else if (in && box < off) {
            in = false;
            unsigned b = j;
            if (a <= L) continue; /* began before the snapshot */
            if (b - a > max_len) {
                s->rejected++;
                continue;
            }
            rdr_pulse_t pl;
            if (s->n < RDR_MAX_PULSES && analyse_run(&q, n, fs, a, b, L, noise, &pl))
                s->p[s->n++] = pl;
            else
                s->rejected++;
        }
    }
}

/* ---------- tracker ---------- */

void rdr_track_init(rdr_track_t *t) {
    memset(t, 0, sizeof(*t));
    t->match_khz = 3000;
}

static void shape_capture(rdr_radar_t *r, const rdr_pulse_t *p, const uint32_t *w, unsigned n, unsigned fs,
                          int mi, int mq, int64_t t_ps) {
    int64_t width_s = (int64_t)p->width_ns * fs / 1000000000;
    if (width_s < 2) width_s = 2;
    int64_t span = width_s * 5 / 2;
    int64_t min_span = (int64_t)fs * 3 / 2000000; /* at least 1.5 us */
    if (span < min_span) span = min_span;
    int64_t s0 = (p->start_q8 >> 8) - (span - width_s) / 2;
    if (s0 < 1) s0 = 1;
    if (s0 + span > (int64_t)n) span = (int64_t)n - s0;
    if (span < RDR_SHAPE) span = RDR_SHAPE; /* at least a sample per point */
    if (s0 + span > (int64_t)n) return;
    iq_t q = {w, mi, mq};
    for (int k = 0; k < RDR_SHAPE; k++) {
        unsigned j0 = (unsigned)(s0 + span * k / RDR_SHAPE), j1 = (unsigned)(s0 + span * (k + 1) / RDR_SHAPE);
        uint64_t acc = 0;
        int64_t fk = 0;
        int nfk = 0;
        for (unsigned j = j0; j < j1; j++) {
            int i, v, i0, v0;
            uint32_t pp = pw_at(&q, j, &i, &v), p0 = pw_at(&q, j - 1, &i0, &v0);
            acc += pp;
            if (pp * 8 >= p->peak && p0 * 8 >= p->peak) {
                fk += (int64_t)fpv_atan2(v * i0 - i * v0, i * i0 + v * v0) * fs / 65536 / 1000;
                nfk++;
            }
        }
        unsigned cnt = j1 > j0 ? j1 - j0 : 1;
        r->shape_p[k] = (int16_t)(acc / cnt * 1000 / p->peak);
        int64_t rel = nfk ? fk / nfk - p->freq_hz / 1000 : 0; /* against the pulse's mean frequency */
        r->shape_khz[k] = nfk ? (int16_t)(rel > 32000 ? 32000 : rel < -32000 ? -32000 : rel) : INT16_MIN;
    }
    r->shape_ns = (int32_t)(span * 1000000000 / fs / RDR_SHAPE);
    r->shape_peak = p->peak;
    r->shape_ps = t_ps;
}

int rdr_track_feed(rdr_track_t *t, const rdr_snap_t *s, const uint32_t *w, unsigned n, unsigned fs, int64_t lo_khz,
                   int32_t accept_khz, int64_t t0_ps) {
    int created = -1;
    int64_t sample_ps = 1000000000000LL / fs;
    const int64_t bin_ps = (int64_t)RDR_HIST_MS * 1000000000LL;
    for (int i = 0; i < s->n; i++) {
        const rdr_pulse_t *p = &s->p[i];
        if (p->freq_hz > accept_khz * 1000 || p->freq_hz < -accept_khz * 1000) continue;
        int64_t f = lo_khz + p->freq_hz / 1000;
        int64_t tp = t0_ps + (int64_t)p->start_q8 * sample_ps / 256;
        int best = -1;
        int64_t bd = t->match_khz + 1;
        for (int k = 0; k < RDR_MAX_RADARS; k++) {
            if (!t->r[k].used) continue;
            int64_t d = llabs(t->r[k].freq_khz - f);
            if (d < bd) {
                bd = d;
                best = k;
            }
        }
        if (best < 0) {
            /* a free slot, else the radar heard least recently */
            for (int k = 0; k < RDR_MAX_RADARS && best < 0; k++)
                if (!t->r[k].used) best = k;
            if (best < 0) {
                best = 0;
                for (int k = 1; k < RDR_MAX_RADARS; k++)
                    if (t->r[k].last_ps < t->r[best].last_ps) best = k;
            }
            rdr_radar_t *r = &t->r[best];
            memset(r, 0, sizeof(*r));
            r->used = true;
            r->freq_khz = f;
            r->width_ns = p->width_ns;
            r->chirp_khz = p->chirp_hz / 1000;
            r->first_ps = tp;
            r->hist_last = tp / bin_ps;
            created = best;
        }
        rdr_radar_t *r = &t->r[best];
        /* shape from the strong pulses only: weak ones (sidelobes near the
         * noise) come out in fragments */
        if (r->pulses && p->peak * 4 >= r->peak) {
            r->freq_khz += (f - r->freq_khz) / 8;
            r->width_ns += (p->width_ns - r->width_ns) / 4;
            r->chirp_khz += (p->chirp_hz / 1000 - r->chirp_khz) / 4;
        } else if (r->pulses && p->peak > r->peak * 4) {
            r->freq_khz = f; /* much stronger than all before: start over */
            r->width_ns = p->width_ns;
            r->chirp_khz = p->chirp_hz / 1000;
        }
        r->pulses++;
        r->seen = true;
        if (p->peak * 4 >= r->peak) { /* within 6 dB of the strongest: weaker ones break up in the noise */
            r->strong++;
            if (r->strong == 1 || (p->width_ns * 4 >= r->width_ns * 3 && p->width_ns * 3 <= r->width_ns * 4)) r->steady++;
        }
        if (p->peak > r->peak) r->peak = p->peak;
        r->last_peak = p->peak;
        r->noise = s->noise;
        r->clipped |= p->clipped;
        r->last_ps = tp;
        r->t_ps[r->ti] = tp;
        r->ti = (r->ti + 1) % RDR_TIMES;
        if (r->nt < RDR_TIMES) r->nt++;
        /* level history */
        int64_t bin = tp / bin_ps;
        if (bin > r->hist_last) {
            int64_t clear = bin - r->hist_last;
            if (clear > RDR_HIST) clear = RDR_HIST;
            for (int64_t b = 1; b <= clear; b++) r->hist[(r->hist_last + b) % RDR_HIST] = 0;
            r->hist_last = bin;
        }
        if (bin > r->hist_last - RDR_HIST) {
            int lvl = (rdr_db4(p->peak) - rdr_db4(s->noise)) / 2;
            lvl = lvl < 1 ? 1 : lvl > 255 ? 255 : lvl;
            uint8_t *h = &r->hist[bin % RDR_HIST];
            if (lvl > *h) *h = (uint8_t)lvl;
        }
        /* keep the shape of a strong pulse */
        if (p->peak * 2 >= r->shape_peak || tp - r->shape_ps > 3000000000000LL)
            shape_capture(r, p, w, n, fs, s->mean_i, s->mean_q, tp);
    }
    /* Remember the snapshots around this radar's pulses: the PRI is judged
     * against the lags that pairs of them could show. Snapshots far from any
     * pulse (between the beam's passes) say nothing about it. */
    const int64_t near_ps = 40000000000LL; /* 40 ms, as the PRI histogram */
    int32_t len_ns = (int32_t)((int64_t)n * 1000000000 / fs);
    for (int k = 0; k < RDR_MAX_RADARS; k++) {
        rdr_radar_t *r = &t->r[k];
        if (!r->used || llabs(r->freq_khz - lo_khz) > accept_khz) continue;
        bool seen = r->seen;
        r->seen = false;
        if (seen) {
            for (int i = 0; i < r->npend; i++)
                if (r->pend_ps[i] > t0_ps - near_ps) {
                    r->win_ps[r->wi] = r->pend_ps[i];
                    r->win_len_ns[r->wi] = r->pend_len[i];
                    r->win_pulse[r->wi] = false;
                    r->wi = (r->wi + 1) % RDR_WINDOWS;
                    if (r->nw < RDR_WINDOWS) r->nw++;
                }
            r->npend = 0;
            r->keep_until_ps = t0_ps + near_ps;
        }
        if (seen || t0_ps < r->keep_until_ps) {
            r->win_ps[r->wi] = t0_ps;
            r->win_len_ns[r->wi] = len_ns;
            r->win_pulse[r->wi] = seen;
            r->wi = (r->wi + 1) % RDR_WINDOWS;
            if (r->nw < RDR_WINDOWS) r->nw++;
        } else {
            if (r->npend == 4) {
                memmove(r->pend_ps, r->pend_ps + 1, 3 * sizeof(r->pend_ps[0]));
                memmove(r->pend_len, r->pend_len + 1, 3 * sizeof(r->pend_len[0]));
                r->npend = 3;
            }
            r->pend_ps[r->npend] = t0_ps;
            r->pend_len[r->npend++] = len_ns;
        }
    }
    return created;
}

#define PRI_BIN_NS 4000
#define PRI_BINS   10000 /* 40 ms: on the board DETAIL snapshots come about 10 ms apart */
#define PRI_TOL    6    /* +-24 us: capture times are only known to some us */
#define PRI_MIN_US 150 /* PRF 6.7 kHz: weather and DFS radars stay below */
#define PRI_MAX_US 5000

/* Window sum over bins c-TOL..c+TOL from a prefix-sum array (two reads). */
static inline int64_t wsum(const int32_t *cum, int c) {
    int lo = c - PRI_TOL, hi = c + PRI_TOL + 1;
    if (lo < 1) lo = 1; /* bin 0 (pairs under 4 us apart) says nothing */
    if (hi > PRI_BINS) hi = PRI_BINS;
    return lo < hi ? cum[hi] - cum[lo] : 0;
}

/* Pairs found at the multiples of p_us, against the pairs of observation
 * windows that could have shown a pair there (x 10^6). Candidates step by
 * 1 us so that their multiples don't drift off the 4 us bins. */
static int64_t pri_ratio(const int32_t *ch, const int32_t *cc, int p_us, int64_t *support) {
    int64_t sh = 0, sc = 0;
    for (int k = 1;; k++) {
        int c = (k * p_us * 1000 + PRI_BIN_NS / 2) / PRI_BIN_NS;
        if (c + PRI_TOL >= PRI_BINS) break;
        sh += wsum(ch, c);
        sc += wsum(cc, c);
    }
    if (support) *support = sh;
    return sc ? sh * 1000000 / sc : 0;
}

void rdr_track_estimate(rdr_radar_t *r) {
    if (r->pulses == r->est_pulses) return; /* nothing new since the last time */
    r->est_pulses = r->pulses;
    /* ~250 KB of work space: on the C5 it must not be static (internal RAM
     * ends at the RF dump bank), so it comes from the heap (PSRAM there) */
    enum { NP = PRI_MAX_US + 1 };
    static int32_t *hit, *cov, *ch, *cc, *sup;
    static int64_t *ratio;
    if (!hit) {
        hit = RDR_ALLOC(PRI_BINS * sizeof(int32_t));
        cov = RDR_ALLOC((PRI_BINS + 1) * sizeof(int32_t));
        ch = RDR_ALLOC((PRI_BINS + 1) * sizeof(int32_t));
        cc = RDR_ALLOC((PRI_BINS + 1) * sizeof(int32_t));
        sup = RDR_ALLOC(NP * sizeof(int32_t));
        ratio = RDR_ALLOC(NP * sizeof(int64_t));
        if (!hit || !cov || !ch || !cc || !sup || !ratio) {
            hit = NULL;
            return;
        }
    }
    memset(hit, 0, PRI_BINS * sizeof(int32_t));
    memset(cov, 0, (PRI_BINS + 1) * sizeof(int32_t));
    /* Times as 32-bit microseconds from the oldest window, sorted, so the
     * pair loops stop at 40 ms and need no 64-bit division (software on the
     * C5's RV32). */
    static int32_t *wt, *wl, *pt;
    static uint8_t *wp;
    static int64_t *pn64;
    if (!wt) {
        wt = RDR_ALLOC(RDR_WINDOWS * sizeof(int32_t));
        wl = RDR_ALLOC(RDR_WINDOWS * sizeof(int32_t));
        wp = RDR_ALLOC(RDR_WINDOWS);
        pt = RDR_ALLOC(RDR_TIMES * sizeof(int32_t));
        pn64 = RDR_ALLOC(RDR_TIMES * sizeof(int64_t));
        if (!wt || !wl || !wp || !pt || !pn64) {
            wt = NULL;
            return;
        }
    }
    int64_t oldest = INT64_MAX;
    for (int i = 0; i < r->nw; i++)
        if (r->win_ps[i] < oldest) oldest = r->win_ps[i];
    int nw = 0, np = 0;
    for (int i = 0; i < r->nw; i++) {
        int64_t us = (r->win_ps[i] - oldest) / 1000000;
        if (us > INT32_MAX / 2) continue;
        int k = nw++;
        while (k > 0 && wt[k - 1] > (int32_t)us) { /* insertion sort, nearly sorted already */
            wt[k] = wt[k - 1];
            wl[k] = wl[k - 1];
            wp[k] = wp[k - 1];
            k--;
        }
        wt[k] = (int32_t)us;
        wl[k] = r->win_len_ns[i] / 1000;
        wp[k] = r->win_pulse[i];
    }
    for (int i = 0; i < r->nt; i++) {
        if (r->t_ps[i] < oldest) continue;
        int64_t ns = (r->t_ps[i] - oldest) / 1000;
        if (ns / 1000 > INT32_MAX / 2) continue;
        int k = np++;
        while (k > 0 && pn64[k - 1] > ns) {
            pn64[k] = pn64[k - 1];
            pt[k] = pt[k - 1];
            k--;
        }
        pn64[k] = ns;
        pt[k] = (int32_t)(ns / 1000);
    }
    const int32_t span_us = PRI_BINS * (PRI_BIN_NS / 1000);
    /* pulse pairs */
    for (int i = 0; i < np; i++)
        for (int j = i + 1; j < np; j++) {
            int32_t d = pt[j] - pt[i];
            if (d >= span_us) break;
            if (d > 0) hit[d >> 2]++; /* 4 us bins */
        }
    /* observable lags: each pair of observation windows covers a range of lags */
    for (int i = 0; i < nw; i++)
        for (int j = i; j < nw; j++) {
            int32_t g = wt[j] - wt[i];
            if (g > span_us + 1000) break;
            if (!wp[i] && !wp[j]) continue;
            int32_t lo = g - wl[i], hi = g + wl[j];
            if (lo < 0) lo = 0;
            int32_t b0 = lo >> 2, b1 = hi >> 2;
            if (b0 >= PRI_BINS) continue;
            if (b1 >= PRI_BINS) b1 = PRI_BINS - 1;
            cov[b0]++;
            cov[b1 + 1]--;
        }
    for (int b = 1; b < PRI_BINS; b++) cov[b] += cov[b - 1];
    /* prefix sums, then every candidate once */
    ch[0] = cc[0] = 0;
    for (int b = 0; b < PRI_BINS; b++) {
        ch[b + 1] = ch[b] + hit[b];
        cc[b + 1] = cc[b] + cov[b];
    }
    int64_t best = 0;
    for (int p = PRI_MIN_US; p <= PRI_MAX_US; p++) {
        int64_t s;
        ratio[p] = pri_ratio(ch, cc, p, &s);
        sup[p] = (int32_t)(s > INT32_MAX ? INT32_MAX : s);
        if (sup[p] >= 6 && ratio[p] > best) best = ratio[p];
    }
    r->pri_ns = 0;
    r->pri_support = 0;
    int pick = 0;
    if (best) {
        /* every multiple of the PRI scores about as well: take the shortest that does */
        for (int p = PRI_MIN_US; p <= PRI_MAX_US && !pick; p++) {
            if (sup[p] >= 6 && ratio[p] * 100 >= best * 65) {
                pick = p;
                for (int q = p + 1; q <= p + 16 && q <= PRI_MAX_US; q++)
                    if (ratio[q] > ratio[pick]) pick = q;
            }
        }
    }
    if (pick) {
        /* refine: mean of d/k over the pairs that agree */
        int64_t acc = 0;
        int cnt = 0;
        for (int i = 0; i < np; i++)
            for (int j = i + 1; j < np; j++) {
                int32_t d = pt[j] - pt[i];
                if (d >= span_us) break;
                int32_t k = (d + pick / 2) / pick;
                if (k < 1 || abs(d - k * pick) > PRI_TOL * (PRI_BIN_NS / 1000)) continue;
                acc += (pn64[j] - pn64[i]) * 1000 / k; /* ps, few pairs */
                cnt++;
            }
        if (cnt >= 6) {
            r->pri_ns = (uint32_t)(acc / cnt / 1000);
            r->pri_support = cnt;
        }
    }
    /* rotation: the main beam passes show as level peaks at a regular interval */
    int maxl = 0;
    for (int b = 0; b < RDR_HIST; b++)
        if (r->hist[b] > maxl) maxl = r->hist[b];
    r->rot_ms = 0;
    r->rot_hits = 0;
    if (maxl < 12) return; /* need 6 dB over the noise */
    int thr = maxl - 12;
    if (thr < 6) thr = 6;
    int centres[64], nc = 0;
    int64_t csum = 0, cw = 0;
    int gap = 99;
    for (int k = 0; k < RDR_HIST; k++) {
        int64_t bin = r->hist_last - (RDR_HIST - 1) + k;
        int v = bin >= 0 ? r->hist[bin % RDR_HIST] : 0;
        if (v >= thr) {
            if (gap > 2 && cw) {
                if (nc < 64) centres[nc++] = (int)(csum / cw);
                csum = cw = 0;
            }
            csum += (int64_t)k * v;
            cw += v;
            gap = 0;
        } else {
            gap++;
        }
    }
    if (cw && nc < 64) centres[nc++] = (int)(csum / cw);
    r->rot_hits = nc;
    if (nc < 3) return;
    int iv[63], ni = 0;
    for (int i = 1; i < nc; i++)
        if (centres[i] - centres[i - 1] >= 10) iv[ni++] = centres[i] - centres[i - 1]; /* >= 2 s */
    if (ni < 2) return;
    for (int i = 1; i < ni; i++)
        for (int j = i; j > 0 && iv[j] < iv[j - 1]; j--) {
            int x = iv[j];
            iv[j] = iv[j - 1];
            iv[j - 1] = x;
        }
    int med = iv[ni / 2], agree = 0;
    for (int i = 0; i < ni; i++)
        if (abs(iv[i] - med) * 5 <= med) agree++;
    if (agree * 2 > ni) r->rot_ms = (uint32_t)med * RDR_HIST_MS;
}

/* ---------- simulated radar ---------- */

static int16_t *sinr;
static bool sinr_ready;

void rdr_sim_add(const rdr_sim_t *r, uint32_t *w, unsigned n, unsigned fs, int64_t lo_khz, int32_t rx_half_khz,
                 int64_t t0_ps) {
    if (!sinr_ready) {
        if (!sinr && !(sinr = RDR_ALLOC(1024 * sizeof(int16_t)))) return;
        for (int k = 0; k < 1024; k++) sinr[k] = (int16_t)lrint(16384.0 * sin(2 * M_PI * k / 1024));
        sinr_ready = true;
    }
    int64_t off_hz = (r->freq_khz - lo_khz) * 1000;
    if (llabs(off_hz) + llabs((int64_t)r->chirp_khz) * 500 > (int64_t)rx_half_khz * 1000) return;
    int64_t sample_ps = 1000000000000LL / fs;
    int64_t t1 = t0_ps + (int64_t)n * sample_ps;
    int64_t pri = (int64_t)r->pri_ns * 1000, wid = (int64_t)r->width_ns * 1000;
    int64_t m = (int64_t)r->width_ns * fs / 1000000000;
    if (m < 1) m = 1;
    int64_t inc0 = ((off_hz - (int64_t)r->chirp_khz * 500) << 32) / fs;
    int64_t dinc = (((int64_t)r->chirp_khz * 1000) << 32) / fs / m;
    for (int64_t k = (t0_ps - wid) / pri; k * pri < t1; k++) {
        int64_t tk = k * pri;
        if (tk + wid <= t0_ps) continue;
        double tms = tk / 1e9;
        double d = fmod(tms, r->rot_ms) - r->rot_ms / 2.0;
        double g = exp(-2.7726 * (d / r->beam_ms) * (d / r->beam_ms));
        int amp = r->amp_side + (int)(r->amp_main * g);
        int64_t j0 = (tk - t0_ps + sample_ps - 1) / sample_ps, j1 = (tk + wid - t0_ps) / sample_ps;
        uint32_t ph = (uint32_t)(k * 2654435761u);
        int64_t inc = inc0 + dinc * (j0 - (tk - t0_ps) / sample_ps);
        for (int64_t j = j0; j < j1; j++) {
            ph += (uint32_t)inc;
            inc += dinc;
            if (j < 0 || j >= (int64_t)n) continue;
            int c = sinr[((ph >> 22) + 256) & 1023], s = sinr[ph >> 22];
            int i = sext10(w[j]) + (c * amp >> 14), qq = -sext10(w[j] >> 10) + (s * amp >> 14);
            i = i > 511 ? 511 : i < -512 ? -512 : i;
            qq = qq > 511 ? 511 : qq < -512 ? -512 : qq;
            w[j] = ((uint32_t)i & 0x3ffu) | (((uint32_t)-qq & 0x3ffu) << 10);
        }
    }
}
