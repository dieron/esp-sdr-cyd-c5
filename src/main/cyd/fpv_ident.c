/* Identify "DIGITAL?" channels: OFDM cyclic prefix, occupied bandwidth and a
 * Wi-Fi listen; raw snapshots to the SD card as SigMF. See fpv_ident.h. */
#include "fpv_ident.h"

#include <errno.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "cyd_ble.h"
#include "cyd_plugin.h"
#include "cyd_sd.h"

static const char *TAG = "fpv";

/* raw word: bits 0-9 I, bits 10-19 -Q, both signed 10-bit */
static inline int w_i(uint32_t v) {
    return (int32_t)(v << 22) >> 22;
}
static inline int w_q(uint32_t v) {
    return -((int32_t)(v << 12) >> 22);
}

/* ---------- OFDM: cyclic prefix correlation ---------- */

#define DEC     4    /* coarse search on 4-sample averages */
#define LAG_MIN 6    /* coarse lags (x DEC samples); below, the filters correlate anyway */
#define LAG_MAX 1024 /* 204.8 us at 20 MS/s */
#define REFINE  6    /* full-rate lags searched either side of the coarse peak */

static int cmp_u16(const void *a, const void *b) {
    return (int)*(const uint16_t *)a - (int)*(const uint16_t *)b;
}

/* |sum x[i] conj(x[i+lag])| / energy, x interleaved int16 I/Q (|x| <= 512) */
static float corr_at(const int16_t *x, unsigned m, unsigned lag, float energy) {
    int64_t cr = 0, ci = 0;
    const int16_t *p = x, *q = x + 2 * lag;
    unsigned left = m - lag;
    while (left) {
        unsigned k = left < 128 ? left : 128; /* |x| <= 4095: int32 cannot overflow within 128 terms */
        int32_t r32 = 0, i32 = 0;
        for (unsigned i = 0; i < k; i++) {
            int a = p[0], b = p[1], c = q[0], d = q[1];
            r32 += a * c + b * d;
            i32 += b * c - a * d;
            p += 2;
            q += 2;
        }
        cr += r32;
        ci += i32;
        left -= k;
    }
    float fr = (float)cr, fi = (float)ci;
    return sqrtf(fr * fr + fi * fi) / (energy * (float)(m - lag) / (float)m);
}

void fpv_ofdm_scan(const uint32_t *w, unsigned n, unsigned fs_hz, void *scratch, fpv_ident_t *out) {
    out->ofdm_done = true;
    out->tu_ns = 0;
    out->cp_x1000 = out->base_x1000 = 0;
    unsigned m = n / DEC;
    if (m < 3 * 64 || !fs_hz) return;
    int16_t *x = scratch;
    uint16_t *r = (uint16_t *)(x + 2 * m); /* r[lag], 0..LAG_MAX */
    uint16_t *tmp = r + LAG_MAX + 1;
    /* sums of DEC samples, not averages: on a quiet channel the samples are only
     * a few counts, and an integer average and DC offset would leave up to a
     * count of DC, which correlates at every lag (measured: median 0.1-0.25
     * instead of 0.02) */
    int32_t si = 0, sq = 0;
    for (unsigned i = 0; i < m; i++) {
        int a = 0, b = 0;
        for (unsigned k = 0; k < DEC; k++) {
            a += w_i(w[i * DEC + k]);
            b += w_q(w[i * DEC + k]);
        }
        x[2 * i] = (int16_t)a;
        x[2 * i + 1] = (int16_t)b;
        si += a;
        sq += b;
    }
    /* the receiver's DC offset, rounded, in units of one sum */
    int mi = (int)lroundf((float)si / (float)m), mq = (int)lroundf((float)sq / (float)m);
    int64_t e = 0;
    for (unsigned i = 0; i < m; i++) {
        int a = x[2 * i] - mi, b = x[2 * i + 1] - mq;
        a = a > 4095 ? 4095 : a < -4095 ? -4095 : a;
        b = b > 4095 ? 4095 : b < -4095 ? -4095 : b;
        x[2 * i] = (int16_t)a;
        x[2 * i + 1] = (int16_t)b;
        e += a * a + b * b;
    }
    if (!e) return;
    unsigned lmax = m / 3 < LAG_MAX ? m / 3 : LAG_MAX;
    for (unsigned L = LAG_MIN; L <= lmax; L++) {
        float c = corr_at(x, m, L, (float)e);
        r[L] = (uint16_t)(c >= 6.5f ? 65000 : c * 10000);
    }
    unsigned nl = lmax - LAG_MIN + 1;
    memcpy(tmp, r + LAG_MIN, nl * sizeof(uint16_t));
    qsort(tmp, nl, sizeof(uint16_t), cmp_u16);
    unsigned med = tmp[nl / 2];
    out->base_x1000 = (uint16_t)(med / 10);
    /* the strongest local maximum away from the shortest lags */
    unsigned best = 0, bl = 0;
    for (unsigned L = LAG_MIN + 2; L < lmax; L++)
        if (r[L] >= r[L - 1] && r[L] >= r[L + 1] && r[L] > best) {
            best = r[L];
            bl = L;
        }
    unsigned coarse_ns = (unsigned)((uint64_t)bl * DEC * 1000000000ull / fs_hz);
    ESP_LOGI(TAG, "ofdm: coarse peak %u ns r %u/10000, median %u", coarse_ns, best, med);
    if (!bl || best < 300 || best < 4 * med || best < med + 200) return;
    /* OFDM correlates at one lag only; a periodic signal (an FM carrier with
     * line-rate modulation) also at multiples of its period. Not checked at the
     * known symbol lengths: a short Wi-Fi frame is mostly preamble, whose 0.8 us
     * training repeats make 1.6 us correlate half as much as 3.2 us (measured) */
    static const uint32_t known_ns[] = {3200, 6400, 12800, 66667};
    bool known = false;
    for (unsigned i = 0; i < sizeof(known_ns) / sizeof(known_ns[0]); i++) {
        unsigned tol = known_ns[i] / 33 > DEC * 1000000000u / fs_hz ? known_ns[i] / 33 : DEC * 1000000000u / fs_hz;
        if (coarse_ns + tol >= known_ns[i] && coarse_ns <= known_ns[i] + tol) known = true;
    }
    static const uint8_t mul[] = {2, 3}; /* lag / 2, lag / 3 and lag * 2 */
    for (unsigned i = 0; !known && i < sizeof(mul); i++) {
        unsigned ls[2] = {bl / mul[i], mul[i] == 2 ? bl * 2 : 0};
        for (unsigned j = 0; j < 2; j++) {
            unsigned L = ls[j];
            if (L < LAG_MIN + 1 || L + 1 > lmax) continue;
            unsigned v = r[L] > r[L - 1] ? r[L] : r[L - 1];
            if (r[L + 1] > v) v = r[L + 1];
            if (v * 2 >= best) {
                ESP_LOGI(TAG, "ofdm: periodic signal (also at %u ns), not OFDM",
                         (unsigned)((uint64_t)L * DEC * 1000000000ull / fs_hz));
                return;
            }
        }
    }
    /* refine at the full rate: the coarse lag is only good to DEC samples */
    unsigned nf = n;
    float bestf = 0;
    unsigned blf = 0;
    for (int Lf = (int)(bl * DEC) - REFINE; Lf <= (int)(bl * DEC) + REFINE; Lf++) {
        if (Lf <= 0 || (unsigned)Lf >= nf / 2) continue;
        unsigned cnt = nf - (unsigned)Lf; /* all of it: the frame may be late in the snapshot */
        int64_t cr = 0, cim = 0, en = 0;
        for (unsigned i = 0; i < cnt; i++) {
            /* DEC times the samples, to take off the same DC offset */
            int a = DEC * w_i(w[i]) - mi, b = DEC * w_q(w[i]) - mq;
            int c = DEC * w_i(w[i + Lf]) - mi, d = DEC * w_q(w[i + Lf]) - mq;
            cr += a * c + b * d;
            cim += b * c - a * d;
            en += a * a + b * b;
        }
        if (!en) continue;
        float fr = (float)cr, fi = (float)cim;
        float v = sqrtf(fr * fr + fi * fi) / (float)en;
        if (v > bestf) {
            bestf = v;
            blf = (unsigned)Lf;
        }
    }
    /* a best lag at the edge of the window: no real peak there (noise) */
    if (!blf || blf == bl * DEC - REFINE || blf == bl * DEC + REFINE) return;
    out->tu_ns = (uint32_t)((uint64_t)blf * 1000000000ull / fs_hz);
    out->cp_x1000 = (uint16_t)(best / 10); /* the correlation the test passed, comparable to the median */
}

/* ---------- occupied bandwidth from an 80 MS/s snapshot ---------- */

#define GRP     8 /* FFT bins per group: 625 kHz */
#define NGRP    (CYD_NFFT / GRP)
#define EDGE_MHZ 36 /* beyond this the anti-alias filter bends the view */

static int cmp_int(const void *a, const void *b) {
    return *(const int *)a - *(const int *)b;
}

void fpv_band_width(const uint32_t *w, unsigned n, fpv_ident_t *out) {
    out->bw_done = true;
    out->bw_khz = 0;
    out->centre_khz = 0;
    out->bw_wide = false;
    const uint64_t *pw;
    unsigned segs = cyd_spectrum_power(w, n, &pw);
    if (!segs) return;
    int lv[NGRP], srt[NGRP]; /* 1 KB of stack */
    int g0 = NGRP / 2 - EDGE_MHZ * NGRP / 80, g1 = NGRP / 2 + EDGE_MHZ * NGRP / 80 - 1;
    int ns = 0;
    for (int g = 0; g < NGRP; g++) {
        uint64_t sum = 0;
        unsigned cnt = 0;
        for (int k = 0; k < GRP; k++) {
            int b = -CYD_NFFT / 2 + g * GRP + k;
            uint64_t p = pw[(b + CYD_NFFT) % CYD_NFFT];
            if (p) { /* the DC bin is notched to 0 */
                sum += p;
                cnt++;
            }
        }
        lv[g] = cnt ? cyd_db4(sum / cnt / segs) : -1000;
        if (g >= g0 && g <= g1) srt[ns++] = lv[g];
    }
    qsort(srt, ns, sizeof(int), cmp_int);
    int floor = srt[ns / 5];
    /* the peak near the cell frequency */
    int pk = -1, pv = -100000;
    for (int g = NGRP / 2 - 10; g < NGRP / 2 + 10; g++)
        if (lv[g] > pv) {
            pv = lv[g];
            pk = g;
        }
    ESP_LOGI(TAG, "width: peak %d dB over floor at %+d kHz", (pv - floor) / 4, (pk - NGRP / 2) * 625 + 312);
    if (pk < 0 || pv - floor < 6 * 4) return;
    int thr = pv - 10 * 4;
    if (thr < floor + 3 * 4) thr = floor + 3 * 4;
    int lo = pk, hi = pk;
    /* one low group is allowed (the DC notch, a null between carriers) */
    while (lo > g0 && (lv[lo - 1] >= thr || (lo - 2 >= g0 && lv[lo - 2] >= thr))) lo--;
    while (hi < g1 && (lv[hi + 1] >= thr || (hi + 2 <= g1 && lv[hi + 2] >= thr))) hi++;
    out->bw_khz = (uint16_t)((hi - lo + 1) * 625);
    out->centre_khz = (int16_t)(((lo + hi + 1) * 625) / 2 - NGRP / 2 * 625);
    out->bw_wide = lo == g0 || hi == g1;
}

/* ---------- Wi-Fi listen ---------- */

#define SNIFF_BSS 16

typedef struct {
    volatile bool on;
    uint8_t chan, best_chan;
    uint16_t frames, strong, beacons, strong_beacons, wfb;
    int8_t rssi, beacon_rssi;
    char ssid[33];
    uint8_t nbss; /* distinct beacon senders */
    uint8_t bss[SNIFF_BSS][6];
} sniff_t;

static sniff_t *sn; /* PSRAM: there is no static RAM to spare */

static void sniff_cb(void *buf, wifi_promiscuous_pkt_type_t type) {
    sniff_t *s = sn;
    if (!s || !s->on) return;
    const wifi_promiscuous_pkt_t *p = buf;
    unsigned len = p->rx_ctrl.sig_len;
    int rssi = p->rx_ctrl.rssi;
    const uint8_t *f = p->payload;
    if (len < 24 + 4) return; /* header + FCS */
    s->frames++;
    if (rssi >= FPV_WIFI_STRONG_DBM) s->strong++;
    if (rssi > s->rssi) {
        s->rssi = (int8_t)rssi;
        s->best_chan = s->chan;
    }
    unsigned ftype = (f[0] >> 2) & 3, sub = f[0] >> 4;
    if (type == WIFI_PKT_MGMT && ftype == 0 && sub == 8) { /* beacon */
        s->beacons++;
        if (rssi >= FPV_WIFI_STRONG_DBM) s->strong_beacons++;
        bool known = false; /* BSSID: address 3 */
        for (unsigned i = 0; i < s->nbss && !known; i++) known = !memcmp(s->bss[i], f + 16, 6);
        if (!known && s->nbss < SNIFF_BSS) memcpy(s->bss[s->nbss++], f + 16, 6);
        /* 24 header + 8 timestamp + 2 interval + 2 capabilities, then the SSID element; the
         * strongest named one (mesh routers also beacon a hidden backhaul network, often
         * louder: empty or all-zero SSID) */
        if (len >= 38 && f[36] == 0 && f[37] && f[37] <= 32 && f[38] && 38u + f[37] <= len &&
            rssi > s->beacon_rssi) {
            s->beacon_rssi = (int8_t)rssi;
            memcpy(s->ssid, f + 38, f[37]);
            s->ssid[f[37]] = 0;
        }
    } else if (ftype == 2 && f[10] == 0x57 && f[11] == 0x42) {
        /* wfb-ng (OpenIPC) sends data frames from the fixed address 57:42:... ("WB") */
        s->wfb++;
    }
}

/* The promiscuous receiver set up for a listen, and put back as it was. */
typedef struct {
    wifi_band_mode_t band;
    wifi_promiscuous_filter_t keep;
} listen_t;

static bool listen_begin(listen_t *ls) {
    if (!sn) sn = heap_caps_calloc(1, sizeof(sniff_t), MALLOC_CAP_SPIRAM);
    if (!sn) return false;
    memset(sn, 0, sizeof(*sn));
    sn->rssi = sn->beacon_rssi = -128;
    ls->band = WIFI_BAND_MODE_2G_ONLY;
    esp_wifi_get_band_mode(&ls->band);
    if (ls->band != WIFI_BAND_MODE_AUTO) esp_wifi_set_band_mode(WIFI_BAND_MODE_AUTO);
    wifi_promiscuous_filter_t filt = {.filter_mask = WIFI_PROMIS_FILTER_MASK_MGMT | WIFI_PROMIS_FILTER_MASK_DATA};
    memset(&ls->keep, 0, sizeof(ls->keep));
    esp_wifi_get_promiscuous_filter(&ls->keep);
    esp_wifi_set_promiscuous_filter(&filt);
    esp_wifi_set_promiscuous_rx_cb(sniff_cb);
    esp_wifi_set_promiscuous(true);
    return true;
}

static bool listen_on(uint8_t ch, unsigned dwell_ms) {
    esp_err_t err = esp_wifi_set_channel(ch, WIFI_SECOND_CHAN_NONE);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "wifi: channel %u: %s", ch, esp_err_to_name(err));
        return false;
    }
    sn->chan = ch;
    sn->on = true;
    vTaskDelay(pdMS_TO_TICKS(dwell_ms));
    sn->on = false;
    return true;
}

static void listen_end(const listen_t *ls) {
    vTaskDelay(pdMS_TO_TICKS(2)); /* let a callback in flight finish */
    esp_wifi_set_promiscuous(false);
    esp_wifi_set_promiscuous_rx_cb(NULL);
    esp_wifi_set_promiscuous_filter(&ls->keep);
    esp_wifi_set_channel(1, WIFI_SECOND_CHAN_NONE); /* where the receiver left it */
    if (ls->band != WIFI_BAND_MODE_AUTO) esp_wifi_set_band_mode(ls->band);
}

void wifi_listen_one(uint8_t ch, unsigned dwell_ms, wifi_heard_t *out) {
    memset(out, 0, sizeof(*out));
    listen_t ls;
    if (!listen_begin(&ls)) return;
    out->ok = listen_on(ch, dwell_ms);
    listen_end(&ls);
    out->frames = sn->frames;
    out->beacons = sn->beacons;
    out->nets = sn->nbss;
    out->rssi = sn->frames ? sn->rssi : 0;
    out->beacon_rssi = sn->beacons ? sn->beacon_rssi : 0;
    memcpy(out->ssid, sn->ssid, sizeof(out->ssid));
    ESP_LOGI(TAG, "wifi: ch %u%s: %u frames, %u beacons from %u senders, best %d dBm", ch, out->ok ? "" : " (refused)",
             out->frames, out->beacons, out->nets, out->rssi);
}

void fpv_wifi_listen(unsigned mhz, unsigned dwell_ms, fpv_ident_t *out) {
    out->wifi = FPV_WIFI_NO_CHANNEL;
    out->wifi_chan = 0;
    out->wifi_rssi = 0;
    out->frames = out->beacons = out->wfb = 0;
    out->ssid[0] = 0;
    /* 20 MHz Wi-Fi channels whose band covers mhz, nearest first */
    static const uint8_t first[] = {36, 100, 149}, last[] = {64, 144, 177};
    uint8_t ch[2];
    int nch = 0, dist[2];
    for (int b = 0; b < 3; b++)
        for (unsigned c = first[b]; c <= last[b]; c += 4) {
            int d = abs((int)(5000 + 5 * c) - (int)mhz);
            if (d > 10) continue;
            if (nch < 2) {
                ch[nch] = (uint8_t)c;
                dist[nch++] = d;
            }
        }
    if (nch == 2 && dist[1] < dist[0]) {
        uint8_t t = ch[0];
        ch[0] = ch[1];
        ch[1] = t;
    }
    if (!nch) return;
    listen_t ls;
    if (!listen_begin(&ls)) return;
    for (int i = 0; i < nch; i++) listen_on(ch[i], dwell_ms);
    listen_end(&ls);
    out->frames = sn->frames;
    out->beacons = sn->beacons;
    out->wfb = sn->wfb;
    out->wifi_rssi = sn->frames ? sn->rssi : 0;
    out->wifi_chan = sn->frames ? sn->best_chan : ch[0];
    memcpy(out->ssid, sn->ssid, sizeof(out->ssid));
    out->wifi = sn->wfb >= 3              ? FPV_WIFI_OPENIPC
                : sn->strong_beacons      ? FPV_WIFI_NET
                : sn->strong >= 5         ? FPV_WIFI_DATA
                : sn->frames              ? FPV_WIFI_WEAK
                                          : FPV_WIFI_NONE;
    char chs[12];
    if (nch > 1)
        snprintf(chs, sizeof(chs), "%u+%u", ch[0], ch[1]);
    else
        snprintf(chs, sizeof(chs), "%u", ch[0]);
    ESP_LOGI(TAG, "wifi: %u MHz ch %s: %u frames (%u strong), %u beacons, %u wfb, best %d dBm, ssid '%s'", mhz, chs,
             sn->frames, sn->strong, sn->beacons, sn->wfb,
             sn->frames ? sn->rssi : 0, sn->ssid);
}

/* ---------- text ---------- */

static void append(char *buf, size_t n, const char *s) {
    size_t l = strlen(buf);
    if (l && l + 2 < n) {
        buf[l++] = ',';
        buf[l++] = ' ';
        buf[l] = 0;
    }
    snprintf(buf + l, n - l, "%s", s);
}

void fpv_ident_text(const fpv_ident_t *id, char *buf, size_t n) {
    char t[48];
    buf[0] = 0;
    switch (id->wifi) {
    case FPV_WIFI_NONE: append(buf, n, "NOT WI-FI"); break;
    case FPV_WIFI_WEAK: append(buf, n, "NOT WI-FI (WEAK WI-FI NEAR)"); break;
    case FPV_WIFI_NET:
        snprintf(t, sizeof(t), "WI-FI \"%s\"", id->ssid[0] ? id->ssid : "HIDDEN");
        append(buf, n, t);
        break;
    case FPV_WIFI_DATA: append(buf, n, "WI-FI (NO BEACONS)"); break;
    case FPV_WIFI_OPENIPC: append(buf, n, "OPENIPC VIDEO"); break;
    default: break;
    }
    if (id->ofdm_done) {
        if (id->tu_ns) {
            snprintf(t, sizeof(t), "OFDM %u.%uUS", (unsigned)(id->tu_ns / 1000), (unsigned)(id->tu_ns % 1000 / 100));
            append(buf, n, t);
        } else {
            append(buf, n, "NO OFDM");
        }
    }
    if (id->bw_done && id->bw_khz) {
        snprintf(t, sizeof(t), "%s%uMHZ", id->bw_wide ? ">" : "", (unsigned)((id->bw_khz + 500) / 1000));
        append(buf, n, t);
    }
}

uint16_t fpv_ident_detail1(const fpv_ident_t *id) {
    unsigned bw = id->bw_done ? (id->bw_khz + 500) / 1000 : 0;
    if (bw > 255) bw = 255;
    return (uint16_t)(bw | (unsigned)id->wifi << 8);
}

uint16_t fpv_ident_detail2(const fpv_ident_t *id) {
    uint32_t t = (id->tu_ns + 50) / 100;
    return (uint16_t)(t > 65535 ? 65535 : t);
}

/* ---------- SigMF on the SD card ---------- */

#define IQ_DIR "/sd/iq"

bool fpv_iq_ready(void) {
    static int64_t retry_us;
    int64_t now = esp_timer_get_time();
    if (now < retry_us) return false;
    if (sd_card_ready()) return true;
    retry_us = now + 30000000; /* no card: try again in 30 s */
    return false;
}

static FILE *iq_open(const char *name, const char *ext, const char *mode) {
    if (mkdir(IQ_DIR, 0775) != 0 && errno != EEXIST) return NULL;
    char path[96];
    snprintf(path, sizeof(path), IQ_DIR "/%s.%s", name, ext);
    return fopen(path, mode);
}

bool fpv_iq_data(const char *name, const uint32_t *w, unsigned n) {
    FILE *f = iq_open(name, "sigmf-data", "wb");
    if (!f) {
        ESP_LOGW(TAG, "iq: cannot create %s", name);
        return false;
    }
    setvbuf(f, NULL, _IONBF, 0);
    enum { CHUNK = 1024 };
    int16_t *buf = heap_caps_malloc(CHUNK * 4, MALLOC_CAP_SPIRAM);
    bool ok = buf != NULL;
    for (unsigned i = 0; ok && i < n; i += CHUNK) {
        unsigned k = n - i < CHUNK ? n - i : CHUNK;
        for (unsigned j = 0; j < k; j++) {
            buf[2 * j] = (int16_t)w_i(w[i + j]);
            buf[2 * j + 1] = (int16_t)w_q(w[i + j]);
        }
        ok = fwrite(buf, 4, k, f) == k;
    }
    free(buf);
    ok = fclose(f) == 0 && ok;
    if (!ok) ESP_LOGW(TAG, "iq: write %s failed", name);
    return ok;
}

/* JSON string body: quotes, backslashes and anything outside printable ASCII
 * become safe characters */
static void json_str(char *out, size_t n, const char *s) {
    size_t o = 0;
    for (; *s && o + 7 < n; s++) {
        unsigned char c = (unsigned char)*s;
        if (c == '"' || c == '\\') {
            out[o++] = '\\';
            out[o++] = (char)c;
        } else if (c < 0x20 || c >= 0x7f) {
            out[o++] = '?';
        } else {
            out[o++] = (char)c;
        }
    }
    out[o] = 0;
}

static void e7(char *b, size_t n, int32_t v) {
    long long a = v < 0 ? -(long long)v : v;
    snprintf(b, n, "%s%lld.%07lld", v < 0 ? "-" : "", a / 10000000, a % 10000000);
}

bool fpv_iq_meta(const fpv_iq_info_t *in, const fpv_ident_t *id) {
    size_t cap = 2048, l = 0;
    char *j = heap_caps_malloc(cap, MALLOC_CAP_SPIRAM);
    if (!j) return false;
#define P(...) l += (size_t)snprintf(j + l, l < cap ? cap - l : 0, __VA_ARGS__)
    char desc[160], ssid[72], vt[96];
    fpv_ident_text(id, vt, sizeof(vt));
    snprintf(desc, sizeof(desc), "%s %u MHz %s: %s", in->cell ? in->cell : "-", in->mhz, in->cls ? in->cls : "", vt);
    char d2[200];
    json_str(d2, sizeof(d2), desc);
    P("{\n  \"global\": {\n");
    P("    \"core:datatype\": \"ci16_le\",\n");
    P("    \"core:sample_rate\": %u,\n", in->rate_hz);
    P("    \"core:version\": \"1.0.0\",\n");
    P("    \"core:hw\": \"ESP32-C5 receive path (ESP-SDR), 10-bit I/Q in int16\",\n");
    P("    \"core:recorder\": \"ESP-SDR CYD %s FPV VIDEO\",\n", FW_VERSION);
    P("    \"core:description\": \"%s\",\n", d2);
    P("    \"core:extensions\": [{\"name\": \"espsdr\", \"version\": \"1.0.0\", \"optional\": true}],\n");
    gps_fix_t fx;
    if (gps_get(&fx) && fx.valid) {
        char la[24], lo[24];
        e7(la, sizeof(la), fx.lat_e7);
        e7(lo, sizeof(lo), fx.lon_e7);
        P("    \"core:geolocation\": {\"type\": \"Point\", \"coordinates\": [%s, %s, %d]},\n", lo, la, fx.alt_m);
        P("    \"espsdr:position_accuracy_m\": %u.%u,\n", fx.hacc_dm / 10, fx.hacc_dm % 10);
        P("    \"espsdr:position_age_s\": %u,\n", (unsigned)(fx.age_ms / 1000));
    }
    if (in->cell) P("    \"espsdr:cell\": \"%s\",\n", in->cell);
    if (in->cls) P("    \"espsdr:class\": \"%s\",\n", in->cls);
    P("    \"espsdr:level_db\": %d,\n", in->level_db);
    P("    \"espsdr:filter_mhz\": %u,\n", in->filter_mhz);
    P("    \"espsdr:simulator\": %s,\n", in->sim ? "true" : "false");
    json_str(ssid, sizeof(ssid), id->ssid);
    char v2[200]; /* the verdict quotes the network name */
    json_str(v2, sizeof(v2), vt);
    P("    \"espsdr:ident\": {\"verdict\": \"%s\", \"ofdm_tu_ns\": %u, \"ofdm_cp_corr\": %u.%03u, "
      "\"ofdm_median_corr\": %u.%03u, \"bw_khz\": %u, \"bw_at_least\": %s, \"centre_offset_khz\": %d, "
      "\"wifi\": %u, \"wifi_channel\": %u, \"wifi_rssi_dbm\": %d, \"wifi_frames\": %u, \"wifi_beacons\": %u, "
      "\"wfb_frames\": %u, \"ssid\": \"%s\"}\n",
      v2, (unsigned)id->tu_ns, id->cp_x1000 / 1000, id->cp_x1000 % 1000, id->base_x1000 / 1000,
      id->base_x1000 % 1000, id->bw_khz, id->bw_wide ? "true" : "false", id->centre_khz, id->wifi, id->wifi_chan,
      id->wifi_rssi, id->frames, id->beacons, id->wfb, ssid);
    P("  },\n  \"captures\": [{\"core:sample_start\": 0, \"core:frequency\": %u000000", in->mhz);
    if (in->utc) {
        time_t t = (time_t)in->utc;
        struct tm tm;
        gmtime_r(&t, &tm);
        P(", \"core:datetime\": \"%04d-%02d-%02dT%02d:%02d:%02dZ\"", tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday,
          tm.tm_hour, tm.tm_min, tm.tm_sec);
    }
    P("}],\n  \"annotations\": []\n}\n");
#undef P
    bool ok = l < cap;
    FILE *f = ok ? iq_open(in->name, "sigmf-meta", "w") : NULL;
    if (f) {
        ok = fwrite(j, 1, l, f) == l;
        ok = fclose(f) == 0 && ok;
    } else {
        ok = false;
    }
    free(j);
    if (!ok) ESP_LOGW(TAG, "iq: meta %s failed", in->name);
    return ok;
}
