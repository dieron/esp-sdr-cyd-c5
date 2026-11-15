/* Analog FPV video detection and picture recovery. See fpv_dsp.h. */
#include "fpv_dsp.h"

#include <stdlib.h>
#include <string.h>

/* Big work buffers come from the heap (PSRAM on the C5, whose internal static
 * RAM must end below the RF dump bank). */
#ifdef ESP_PLATFORM
#include "esp_heap_caps.h"
#define DSP_ALLOC(n) heap_caps_malloc((n), MALLOC_CAP_SPIRAM)
#else
#include <stdlib.h>
#define DSP_ALLOC(n) malloc(n)
#endif

/* atan(k/256) for k = 0..256, pi = 32768 */
static const int16_t atan_tbl[257] = {
    0,    41,   81,   122,  163,  204,  244,  285,  326,  367,  407,  448,  489,  529,  570,  610,  651,  692,  732,
    773,  813,  854,  894,  935,  975,  1015, 1056, 1096, 1136, 1177, 1217, 1257, 1297, 1337, 1377, 1417, 1457, 1497,
    1537, 1577, 1617, 1656, 1696, 1736, 1775, 1815, 1854, 1894, 1933, 1973, 2012, 2051, 2090, 2129, 2168, 2207, 2246,
    2285, 2324, 2363, 2401, 2440, 2478, 2517, 2555, 2594, 2632, 2670, 2708, 2746, 2784, 2822, 2860, 2897, 2935, 2973,
    3010, 3047, 3085, 3122, 3159, 3196, 3233, 3270, 3307, 3344, 3380, 3417, 3453, 3490, 3526, 3562, 3599, 3635, 3670,
    3706, 3742, 3778, 3813, 3849, 3884, 3920, 3955, 3990, 4025, 4060, 4095, 4129, 4164, 4199, 4233, 4267, 4302, 4336,
    4370, 4404, 4438, 4471, 4505, 4539, 4572, 4605, 4639, 4672, 4705, 4738, 4771, 4803, 4836, 4869, 4901, 4933, 4966,
    4998, 5030, 5062, 5094, 5125, 5157, 5188, 5220, 5251, 5282, 5313, 5344, 5375, 5406, 5437, 5467, 5498, 5528, 5559,
    5589, 5619, 5649, 5679, 5708, 5738, 5768, 5797, 5826, 5856, 5885, 5914, 5943, 5972, 6000, 6029, 6058, 6086, 6114,
    6142, 6171, 6199, 6227, 6254, 6282, 6310, 6337, 6365, 6392, 6419, 6446, 6473, 6500, 6527, 6554, 6580, 6607, 6633,
    6660, 6686, 6712, 6738, 6764, 6790, 6815, 6841, 6867, 6892, 6917, 6943, 6968, 6993, 7018, 7043, 7068, 7092, 7117,
    7141, 7166, 7190, 7214, 7238, 7262, 7286, 7310, 7334, 7358, 7381, 7405, 7428, 7451, 7475, 7498, 7521, 7544, 7566,
    7589, 7612, 7635, 7657, 7679, 7702, 7724, 7746, 7768, 7790, 7812, 7834, 7856, 7877, 7899, 7920, 7942, 7963, 7984,
    8005, 8026, 8047, 8068, 8089, 8110, 8131, 8151, 8172, 8192};

static inline int sext10(uint32_t v) {
    return (int)((v & 0x3ffu) ^ 0x200u) - 0x200;
}

/* atan(mn/mx) for 0 <= mn <= mx, mx > 0 */
static inline int atan_ratio(uint32_t mn, uint32_t mx) {
    int s = 32 - __builtin_clz(mx) - 15;
    if (s > 0) {
        mn >>= s;
        mx >>= s;
        if (!mx) return 0;
    }
    uint32_t r = (mn << 16) / mx; /* 0..65536 */
    uint32_t k = r >> 8, f = r & 255;
    if (k >= 256) return atan_tbl[256];
    return atan_tbl[k] + (((atan_tbl[k + 1] - atan_tbl[k]) * (int)f) >> 8);
}

/* atan2(y, x), pi = 32768 */
static inline int iatan2(int32_t y, int32_t x) {
    uint32_t ax = x < 0 ? (uint32_t)-x : (uint32_t)x, ay = y < 0 ? (uint32_t)-y : (uint32_t)y;
    if (!(ax | ay)) return 0;
    int a = ay <= ax ? atan_ratio(ay, ax) : 16384 - atan_ratio(ax, ay);
    if (x < 0) a = 32768 - a;
    return y < 0 ? -a : a;
}

int fpv_atan2(int32_t y, int32_t x) {
    return iatan2(y, x);
}

static inline int16_t sat16(int v) {
    return v > 32767 ? 32767 : v < -32768 ? -32768 : (int16_t)v;
}

/* samples in t nanoseconds, * 256 */
static inline int32_t ns_q8(unsigned fs_hz, int64_t ns) {
    return (int32_t)((int64_t)fs_hz * ns * 256 / 1000000000);
}
static inline int32_t ns_samples(unsigned fs_hz, int64_t ns) {
    return (int32_t)((int64_t)fs_hz * ns / 1000000000);
}

#define LINE_PAL_NS  64000
#define LINE_NTSC_NS 63556 /* 63.5556 us */

void fpv_demod(const uint32_t *w, unsigned n, unsigned fs_hz, int16_t *d, fpv_analysis_t *a) {
    memset(a, 0, sizeof(*a));
    a->fs_hz = fs_hz;
    a->n = n;
    a->vsync_q8 = -1;
    a->polarity = 1;
    if (n < 64) return;
    int32_t si = 0, sq = 0;
    for (unsigned j = 0; j < n; j++) {
        si += sext10(w[j]);
        sq += sext10(w[j] >> 10);
    }
    int mi = si / (int)n, mq = sq / (int)n;
    /* 1 us blocks (at most 1024 of them) for the duty cycle */
    static uint32_t *blocks;
    if (!blocks && !(blocks = DSP_ALLOC(1024 * sizeof(uint32_t)))) return;
    unsigned blk = fs_hz / 1000000;
    if (blk < 4) blk = 4;
    while (n / blk > 1024) blk++;
    unsigned nb = n / blk;
    uint64_t sp = 0, sp2 = 0;
    int64_t fsum = 0;
    int pi = sext10(w[0]) - mi, pq = mq - sext10(w[0] >> 10);
    uint32_t bacc = 0;
    unsigned bk = 0, bj = 0;
    d[0] = 0;
    for (unsigned j = 0; j < n; j++) {
        int i = sext10(w[j]) - mi, q = mq - sext10(w[j] >> 10); /* the dump stores -Q */
        uint32_t p = (uint32_t)(i * i + q * q);
        sp += p;
        uint64_t p4 = p >> 2;
        sp2 += p4 * p4;
        bacc += p;
        if (++bj == blk) {
            if (bk < nb) blocks[bk++] = bacc;
            bacc = 0;
            bj = 0;
        }
        if (j) {
            int32_t re = i * pi + q * pq, im = q * pi - i * pq;
            int v = iatan2(im, re);
            d[j] = sat16(v);
            fsum += d[j];
        }
        pi = i;
        pq = q;
    }
    a->pow_mean = (uint32_t)(sp / n);
    uint64_t m4 = sp / n >> 2;
    a->env_x100 = m4 ? (int)((sp2 * 100 / n) / (m4 * m4)) : 0;
    a->freq_mean = (int32_t)(fsum / (int64_t)n);
    uint32_t bmax = 0;
    for (unsigned k = 0; k < bk; k++)
        if (blocks[k] > bmax) bmax = blocks[k];
    unsigned on = 0;
    for (unsigned k = 0; k < bk; k++)
        if (blocks[k] >= bmax / 16) on++;
    a->duty_pct = bk ? (int)(on * 100 / bk) : 0;
}

/* ---------- line sync ---------- */

typedef struct {
    int32_t edge_q8[FPV_MAX_EDGES];
    int16_t width[FPV_MAX_EDGES];
    int nedge;
    int32_t broad_q8[16];
    int nbroad;
} runs_t;

typedef struct {
    int matched;
    int64_t sum_q8;
    int sum_k;
    bool good[FPV_MAX_EDGES];
} match_t;

static void match_lines(const runs_t *r, int32_t lnom_q8, match_t *m) {
    memset(m, 0, sizeof(*m));
    for (int i = 1; i < r->nedge; i++) {
        int32_t dq = r->edge_q8[i] - r->edge_q8[i - 1];
        int k = (dq + lnom_q8 / 2) / lnom_q8;
        if (k < 1 || k > 3) continue;
        int32_t err = dq - k * lnom_q8;
        if (err < 0) err = -err;
        if (err > k * lnom_q8 / 80) continue; /* 1.25 %: both PAL and NTSC fit */
        m->sum_q8 += dq;
        m->sum_k += k;
        m->good[i] = m->good[i - 1] = true;
    }
    m->matched = m->sum_k;
}

static int percentile_bin(const uint16_t *hist, unsigned total, unsigned pct10) {
    unsigned want = total * pct10 / 1000, acc = 0;
    for (int b = 0; b < 512; b++) {
        acc += hist[b];
        if (acc > want) return b;
    }
    return 511;
}

static inline int bin_value(int b) {
    return ((b - 256) << 7) + 64;
}

bool fpv_sync(int16_t *d, fpv_analysis_t *a, int pol_hint) {
    unsigned n = a->n, fs = a->fs_hz;
    if (n < 256) return false;
    /* boxcar of about 0.8 us, a power of two */
    int sh = 2;
    while ((1u << (sh + 1)) * 1250000u <= fs && sh < 6) sh++;
    int B = 1 << sh;
    static uint16_t hist[512];
    memset(hist, 0, sizeof(hist));
    int32_t acc = 0;
    for (int j = 0; j < B; j++) acc += d[j];
    unsigned total = 0;
    for (unsigned j = B; j < n; j++) {
        acc += d[j] - d[j - B];
        int b = (acc >> sh >> 7) + 256;
        hist[b < 0 ? 0 : b > 511 ? 511 : b]++;
        total++;
    }
    int p3 = bin_value(percentile_bin(hist, total, 30)), p12 = bin_value(percentile_bin(hist, total, 120));
    int p88 = bin_value(percentile_bin(hist, total, 880)), p97 = bin_value(percentile_bin(hist, total, 970));
    /* Slice halfway into the sync pulse. The blanking level is the 12th
     * percentile in most snapshots, but one that catches the field sync spends
     * longer than that at sync level, so also allow 15 % of the whole swing
     * (sync is 0.3 V of the 1 V from sync tip to white). */
    int a0 = (p12 - p3) / 2, b0 = (p97 - p3) * 15 / 100;
    int a1 = (p97 - p88) / 2, b1 = (p97 - p3) * 15 / 100;
    int thr[2] = {p3 + (a0 > b0 ? a0 : b0), -(p97 - (a1 > b1 ? a1 : b1))}; /* polarity +1, -1 (as -s < thr) */

    /* line sync is 4.7 us; equalising pulses (2.35 us) and picture detail
     * that happens to repeat every line fall outside this window */
    int32_t wmin = ns_samples(fs, 3600), wmax = ns_samples(fs, 5800), wnom = ns_samples(fs, 4700);
    int32_t bmin = ns_samples(fs, 15000), bmax = ns_samples(fs, 30000);
    int32_t delay_q8 = (B - 1) * 128;
    static runs_t runs[2];
    memset(runs, 0, sizeof(runs));
    bool in[2] = {true, true}; /* treat the start as inside a run: no edge at the very beginning */
    int32_t start_q8[2] = {0, 0}, start_j[2] = {0, 0};
    int prev = 0;
    acc = 0;
    for (int j = 0; j < B; j++) acc += d[j];
    prev = acc >> sh;
    for (unsigned j = B; j < n; j++) {
        acc += d[j] - d[j - B];
        int s = acc >> sh;
        for (int p = 0; p < 2; p++) {
            int v = p ? -s : s, pv = p ? -prev : prev;
            if (!in[p] && v < thr[p]) {
                in[p] = true;
                int den = pv - v;
                int frac = den > 0 ? (pv - thr[p]) * 256 / den : 0;
                start_q8[p] = (int32_t)(((j - 1) << 8) + frac) - delay_q8;
                start_j[p] = (int32_t)j;
            } else if (in[p] && v >= thr[p]) {
                in[p] = false;
                int32_t width = (int32_t)j - start_j[p];
                if (start_j[p] == 0) continue; /* run from the start of the snapshot */
                runs_t *r = &runs[p];
                if (width >= wmin && width <= wmax && r->nedge < FPV_MAX_EDGES) {
                    r->width[r->nedge] = (int16_t)width;
                    r->edge_q8[r->nedge++] = start_q8[p];
                }
                else if (width >= bmin && width <= bmax && r->nbroad < 16)
                    r->broad_q8[r->nbroad++] = start_q8[p];
            }
        }
        prev = s;
    }

    int32_t pal_q8 = ns_q8(fs, LINE_PAL_NS), ntsc_q8 = ns_q8(fs, LINE_NTSC_NS);
    int32_t lnom_q8 = (pal_q8 + ntsc_q8) / 2;
    int32_t half_nom = lnom_q8 / 2, tol = ns_q8(fs, 1500);
    a->expected = (int)((int64_t)n * 256 / lnom_q8) - 1;
    int need = a->expected / 2;
    if (need < 5) need = 5;
    static match_t m[2];
    int ok[2], score[2], werr[2], bpairs[2];
    int64_t bsum[2];
    for (int p = 0; p < 2; p++) {
        const runs_t *r = &runs[p];
        match_lines(r, lnom_q8, &m[p]);
        /* the field sync is a train of broad pulses half a line apart */
        bpairs[p] = 0;
        bsum[p] = 0;
        for (int i = 1; i < r->nbroad; i++) {
            int32_t dq = r->broad_q8[i] - r->broad_q8[i - 1];
            if (dq > half_nom - tol && dq < half_nom + tol) {
                bpairs[p]++;
                bsum[p] += dq;
            }
        }
        int we = 0;
        for (int i = 0; i < r->nedge; i++) we += abs(r->width[i] - wnom);
        werr[p] = r->nedge ? we * 16 / r->nedge : 9999;
        ok[p] = m[p].matched >= need || (bpairs[p] >= 2 && m[p].matched >= 2);
        score[p] = m[p].matched + 2 * bpairs[p];
    }
    int p;
    if (ok[0] != ok[1])
        p = ok[1];
    else if (ok[0] && pol_hint)
        p = pol_hint < 0;
    else if (ok[0])
        p = werr[1] < werr[0]; /* both lock: the true sync is closest to 4.7 us wide */
    else
        p = score[1] > score[0];
    const runs_t *r = &runs[p];
    a->polarity = p ? -1 : 1;
    a->edges = r->nedge;
    a->matched = m[p].matched;
    if (p) {
        a->tip = -p97;
        a->blank = -p88;
        for (unsigned j = 0; j < n; j++) d[j] = sat16(-d[j]);
    } else {
        a->tip = p3;
        a->blank = p12;
    }
    if (!ok[p]) return false;
    if (m[p].sum_k >= 2)
        a->period_q8 = (int32_t)(m[p].sum_q8 / m[p].sum_k);
    else
        a->period_q8 = (int32_t)(bsum[p] * 2 / bpairs[p]);
    int32_t dp = a->period_q8 - pal_q8, dn = a->period_q8 - ntsc_q8;
    if (dp < 0) dp = -dp;
    if (dn < 0) dn = -dn;
    a->standard = dp <= dn ? FPV_STD_PAL : FPV_STD_NTSC;

    /* field sync: the first broad pulse of a train (none half a line earlier) */
    int32_t half = a->period_q8 / 2;
    for (int i = 0; i < r->nbroad && bpairs[p]; i++) {
        int32_t b = r->broad_q8[i];
        if (b - half - tol < 0) continue; /* can't tell whether it is the first */
        bool first = true;
        for (int k = 0; k < i; k++) {
            int32_t e = b - half - r->broad_q8[k];
            if (e > -tol && e < tol) first = false;
        }
        if (first) {
            a->vsync_q8 = b;
            break;
        }
    }

    /* picture lines: matched sync edges with a whole line after them */
    int32_t line_samples = (a->period_q8 >> 8) - 1;
    for (int i = 0; i < r->nedge && a->nlines < FPV_MAX_LINES; i++) {
        if (!m[p].good[i]) continue;
        if ((r->edge_q8[i] >> 8) + line_samples >= (int32_t)n || r->edge_q8[i] < 0) continue;
        a->line_q8[a->nlines++] = r->edge_q8[i];
    }
    return true;
}

/* ---------- picture ---------- */

typedef struct {
    int frame_lines;  /* 625 / 525 */
    int first_active; /* field line (from the first broad pulse) of the first picture line */
    int active;       /* picture lines per field */
    int line_ns;
    int act_ns, act_len_ns;     /* picture start after the sync edge, and length */
    int porch0_ns, porch1_ns;   /* back porch (blanking level) window */
} std_t;

static const std_t stds[3] = {
    {0},
    {625, 22, 288, LINE_PAL_NS, 10500, 52000, 5600, 9600},
    {525, 17, 242, LINE_NTSC_NS, 9400, 52600, 5400, 8900},
};

void fpv_pic_init(fpv_pic_t *p, uint8_t *pix, uint16_t *row_frame, int w, int h) {
    memset(p, 0, sizeof(*p));
    p->pix = pix;
    p->row_frame = row_frame;
    p->w = w;
    p->h = h;
    p->contrast_pct = 100;
    fpv_pic_clear(p);
}

void fpv_pic_clear(fpv_pic_t *p) {
    memset(p->pix, 0, (size_t)p->w * p->h);
    memset(p->row_frame, 0, sizeof(uint16_t) * p->h);
    p->anchored = false;
    p->anchor_ps = 0;
    p->standard = FPV_STD_NONE;
    p->frame = 1;
    p->lines_fed = p->vsyncs = 0;
}

static int32_t mean_range(const int16_t *d, int32_t s0, int32_t s1) {
    int32_t acc = 0;
    if (s1 <= s0) return d[s0];
    for (int32_t j = s0; j < s1; j++) acc += d[j];
    return acc / (s1 - s0);
}

void fpv_pic_feed(fpv_pic_t *p, const int16_t *d, const fpv_analysis_t *a, int64_t t0_ps) {
    if (a->standard == FPV_STD_NONE || !a->nlines) return;
    const std_t *st = &stds[a->standard];
    unsigned fs = a->fs_hz;
    int64_t sample_ps = 1000000000000LL / fs;
    int64_t nominal_ps = (int64_t)st->line_ns * 1000;
    if (p->standard != a->standard) {
        fpv_pic_clear(p);
        p->standard = a->standard;
        p->line_ps = nominal_ps;
    }
    int64_t meas_ps = (int64_t)a->period_q8 * sample_ps / 256;
    if (a->matched >= 6 && meas_ps > nominal_ps * 199 / 200 && meas_ps < nominal_ps * 201 / 200)
        p->line_ps += (meas_ps - p->line_ps) / 8;
    int64_t field_ps = p->line_ps * st->frame_lines / 2;
    if (a->vsync_q8 >= 0) {
        p->anchor_ps = t0_ps + (int64_t)a->vsync_q8 * sample_ps / 256;
        p->anchored = true;
        p->vsyncs++;
    }
    int32_t act0 = ns_samples(fs, st->act_ns), act_len = ns_samples(fs, st->act_len_ns);
    int32_t tip0 = ns_samples(fs, 800), tip1 = ns_samples(fs, 3900);
    int32_t bl0 = ns_samples(fs, st->porch0_ns), bl1 = ns_samples(fs, st->porch1_ns);
    for (int i = 0; i < a->nlines; i++) {
        int32_t e = a->line_q8[i] >> 8;
        int64_t te = t0_ps + (int64_t)a->line_q8[i] * sample_ps / 256;
        int64_t pos = (te - p->anchor_ps) % field_ps;
        if (pos < 0) pos += field_ps;
        int lf = (int)((pos + p->line_ps / 4) / p->line_ps);
        int r = lf - st->first_active;
        if (r < 0 || r >= st->active) continue;
        int row = r * p->h / st->active;
        if (e + act0 + act_len >= (int32_t)a->n) continue;
        int32_t tip = mean_range(d, e + tip0, e + tip1);
        int32_t blank = mean_range(d, e + bl0, e + bl1);
        int32_t sync = blank - tip;
        if (sync < 64) continue;
        int32_t span = sync * 7 / 3 * 100 / (p->contrast_pct ? p->contrast_pct : 100); /* 0.7 V white over 0.3 V sync */
        if (span < 1) span = 1;
        uint8_t *out = p->pix + row * p->w;
        int32_t s0 = e + act0;
        for (int c = 0; c < p->w; c++) {
            int32_t a0 = s0 + c * act_len / p->w, a1 = s0 + (c + 1) * act_len / p->w;
            int32_t v = (mean_range(d, a0, a1) - blank) * 255 / span;
            out[c] = (uint8_t)(v < 0 ? 0 : v > 255 ? 255 : v);
        }
        p->row_frame[row] = p->frame;
        p->lines_fed++;
    }
    if (++p->frame == 0) p->frame = 1;
}

/* ---------- simulated transmitter ---------- */

static int16_t *sin_tbl;
static bool sin_ready;

#include <math.h>
static void sin_init(void) {
    if (!sin_tbl && !(sin_tbl = DSP_ALLOC(1024 * sizeof(int16_t)))) return;
    for (int k = 0; k < 1024; k++) sin_tbl[k] = (int16_t)lrint(16384.0 * sin(2 * M_PI * k / 1024));
    sin_ready = true;
}

int fpv_sim_pixel(int r, int rows, int x) {
    int y = r * 1024 / rows;
    if (x < 24 || x > 1000 || y < 24 || y > 1000) return 235; /* white frame */
    int dx = x - 512, dy = (y - 512) * 3 / 4, rr = dx * dx + dy * dy;
    if (rr > 280 * 280 && rr < 310 * 310) return 255; /* ring */
    if (y < 360) return 255 - (x / 128) * 34;       /* grey bars */
    if (y < 640) return x / 4;                      /* ramp */
    return (((x >> 7) + (y >> 7)) & 1) ? 210 : 25;  /* checkerboard */
}

static uint32_t lcg(uint32_t *s) {
    *s = *s * 1664525u + 1013904223u;
    return *s;
}

static int gauss(uint32_t *s) {
    /* sum of four uniforms: mean 0, standard deviation about 1 (in 1/256) */
    int v = 0;
    for (int k = 0; k < 4; k++) v += (int)(lcg(s) >> 24) - 128;
    return v * 2; /* sd of uniform(-128,128) is 74; *2 sqrt(4) -> ~296; scaled below */
}

void fpv_sim_capture(fpv_sim_t *s, uint32_t *w, unsigned n, unsigned fs_hz, int64_t t0_ps) {
    if (!sin_ready) sin_init();
    if (!sin_ready) return;
    const std_t *st = &stds[s->standard == FPV_STD_NTSC ? FPV_STD_NTSC : FPV_STD_PAL];
    bool pal = st->frame_lines == 625;
    /* time in units of 1/8 ns */
    int32_t L = st->line_ns * 8;
    L += (int32_t)((int64_t)L * s->ppm / 1000000);
    int32_t half = L / 2;
    int32_t hl_frame = st->frame_lines * 2;
    int64_t frame_u = (int64_t)half * hl_frame;
    int64_t t = t0_ps / 125 % frame_u;
    if (t < 0) t += frame_u;
    int32_t hl = (int32_t)(t / half), pos = (int32_t)(t % half);
    int32_t step = (int32_t)(8000000000LL / fs_hz);
    int32_t sync_u = 4700 * 8, eq_u = 2350 * 8, broad_hi = 4700 * 8;
    int32_t act0 = st->act_ns * 8, act_len = st->act_len_ns * 8;
    int rows = st->active * 2;
    /* phase increments: 2^32 per sample = fs */
    int64_t inc_off = ((int64_t)s->offset_hz << 32) / fs_hz;
    int64_t inc_mv_q16 = (((int64_t)s->dev_hz << 32) / fs_hz << 16) / 1000; /* per mV, Q16 */
    uint32_t ph = lcg(&s->seed);
    int noise_q = s->noise; /* gauss() sd ~296 in 1/256 units */
    for (unsigned j = 0; j < n; j++) {
        /* composite level in mV: sync -300, blank 0, white 700 */
        int v = 0;
        int32_t line = hl >> 1, pl = pos + (hl & 1) * half;
        int kind; /* 0 normal, 1 equalising, 2 broad */
        if (pal) {
            int32_t h = hl >= 625 ? hl - 625 : hl;
            kind = h < 5 ? 2 : h < 10 ? 1 : h >= 620 ? 1 : 0;
        } else {
            int32_t h = hl >= 525 ? hl - 525 : hl;
            kind = h < 6 ? 1 : h < 12 ? 2 : h < 18 ? 1 : 0;
        }
        if (kind == 2) {
            v = pos < half - broad_hi ? -300 : 0;
        } else if (kind == 1) {
            v = pos < eq_u ? -300 : 0;
        } else if (pl < sync_u) {
            v = -300;
        } else {
            int f1 = st->first_active + (pal ? 0 : 3), f2 = f1 + st->frame_lines / 2 + 1;
            int row = -1;
            if (line >= f1 && line < f1 + st->active) row = (line - f1) * 2;
            else if (line >= f2 && line < f2 + st->active) row = (line - f2) * 2 + 1;
            if (row >= 0 && pl >= act0 && pl < act0 + act_len) {
                int x = (pl - act0) * 1024 / act_len; /* < 2^31: no 64-bit division per sample */
                v = fpv_sim_pixel(row, rows, x) * 700 / 255;
            }
        }
        if (s->polarity < 0) v = 400 - v; /* mirror around mid-level */
        ph += (uint32_t)(inc_off + ((inc_mv_q16 * v) >> 16));
        int c = sin_tbl[((ph >> 22) + 256) & 1023], sn = sin_tbl[ph >> 22];
        int i = c * s->amp >> 14, q = sn * s->amp >> 14;
        if (noise_q) {
            i += gauss(&s->seed) * noise_q / 296;
            q += gauss(&s->seed) * noise_q / 296;
        }
        if (s->add) {
            i += sext10(w[j]);
            q -= sext10(w[j] >> 10); /* stored as -Q */
        }
        i = i > 511 ? 511 : i < -512 ? -512 : i;
        q = q > 511 ? 511 : q < -512 ? -512 : q;
        w[j] = ((uint32_t)i & 0x3ffu) | (((uint32_t)-q & 0x3ffu) << 10);
        pos += step;
        while (pos >= half) {
            pos -= half;
            if (++hl >= hl_frame) hl = 0;
        }
    }
}
