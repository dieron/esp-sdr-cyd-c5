/* SURVEY: record which Wi-Fi access points and Bluetooth LE devices are around,
 * and walk to one of them. The Lilka survey app (wifi-ble-scanner) on this
 * board, with the 5 GHz band added; the session files are the same, so the same
 * service takes them (docs/survey.md).
 *
 * Receive only: access points are found by passive scans (beacons, nothing is
 * sent), Bluetooth devices by a passive scan. The board itself only advertises
 * slowly so a phone can send it the time and its position.
 *
 * One round: a 120 ms dwell on every Wi-Fi channel of the chosen bands, then a
 * Bluetooth window. Everything runs from the main loop in small steps, as the
 * card shares the display's bus; only advertisements come from the NimBLE task
 * and wait in a ring.
 *
 * Rows are kept in PSRAM and appended to the card every 3 s with the file
 * closed in between, so a power cut costs a few seconds. The summary file,
 * which marks a complete session, is written by STOP.
 *
 * FIND records nothing: the radio stays on the one target (its channel, all
 * beacons; or a continuous Bluetooth scan). A recording waits meanwhile. */
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <dirent.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

#include "esp_event.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "lwip/netdb.h"
#include "lwip/sockets.h"
#include "nvs.h"

#include "cyd_ble.h"
#include "cyd_display.h"
#include "cyd_net.h"
#include "cyd_plugin.h"
#include "cyd_sd.h"
#include "sv_core.h"

static const char *TAG = "survey";

/* ---------- tuning ---------- */

#define DWELL_MS      120     /* what one Wi-Fi row means; as on the Lilka */
#define SCAN_LOST_US  2000000
#define BLE_MS        3000
#define TABLE_CAP     32768u  /* 2.6 MB of PSRAM, 28672 devices */
#define RING          512
#define SINK_BYTES    16384
#define SINK_FLUSH    8192
#define FLUSH_US      3000000
#define STEP_US       25000   /* work per step of long jobs */
#define NLIVE         128
#define MAXAP         64
#define SYNC_US       20000000 /* clock before a recording: give up */
#define SYNC_OLD_US   600000000
#define CLOCK_WAIT_US 8000000
#define DIR_PATH      "/sd/scan"
#define PLAUSIBLE     1700000000

#define FIND_FLOOR   (-100)
#define FIND_CEIL    (-30)
#define FIND_TICK_US 100000
#define FIND_TRACE   96
#define FIND_RING    12 /* warmer / colder against this many samples ago */
#define FIND_DB_X16  32 /* 2 dB */
#define FIND_LOST_US 2500000

enum { S_REC, S_WIFI, S_BLE, S_CHAN, S_FILES, S_FIND };
enum { E_WIFI, E_BLE, E_FIND, E_SYNC, E_UPLOAD };
enum { R_OFF, R_SYNC, R_ON, R_SUMMARY };
enum { M_ALL, M_24, M_5, M_WIFI, M_BLE, NMODE };
static const char *const mode_name[NMODE] = {"2.4+5G+BLE", "2.4G+BLE", "5G+BLE", "WI-FI ONLY", "BLE ONLY"};
enum { K_WIFI, K_BLE, K_SYNC, K_GPS, NSINK };
static const char *const sink_name[NSINK] = {"wifi", "ble", "sync", "gps"};
/* what the service takes, in order; positions only when there are any */
enum { U_GPS = 4, U_COMPLETE };
static const char *const up_kind[U_COMPLETE] = {"wifi", "ble", "sync", "summary", "gps"};

static const uint8_t ch5[] = {36,  40,  44,  48,  52,  56,  60,  64,  100, 104, 108, 112, 116,
                              120, 124, 128, 132, 136, 140, 144, 149, 153, 157, 161, 165};
#define NCH24 13
#define NCH5  (int)sizeof(ch5)
#define NCH   (NCH24 + NCH5)

/* ---------- data ---------- */

typedef struct {
    bool used;
    uint8_t mac[6];
    uint8_t ch, auth, addr_type;
    int8_t rssi, rssi_max;
    int16_t ema_x16;
    int32_t company;
    uint32_t hits;
    int64_t first_us, last_us;
    char label[SV_SSID_LEN];
} live_t;

typedef struct {
    char path[40];
    char *buf;
    size_t fill;
    uint32_t written, lost;
} sink_t;

typedef struct {
    uint16_t no;
    bool complete, sent;
    bool gps, gps_sent; /* positions recorded; the service was offered them */
    int32_t bytes; /* -1 = not looked up yet */
} file_t;
#define NFILE 256

enum { U_JOIN, U_CLOCK, U_NEXT, U_CONNECT, U_SEND, U_REPLY, U_DONE };

typedef struct {
    bool active;
    int scr, back_scr, mode;
    /* engine */
    int eng;
    int chan[NCH], nchan, chan_i;
    bool scan_run;
    volatile bool scan_done;
    volatile int64_t done_us;
    uint16_t dwell_ms[NCH]; /* how long the driver really took */
    uint32_t round_ms;
    int64_t round_us;
    int64_t scan_us, retry_us, ble_until_us;
    uint32_t sweeps, scan_errs, ble_errs;
    int64_t ble_try_us;
    wifi_ap_record_t *aps;
    uint8_t chan_state[NCH]; /* 0 not tried, 1 listened, 2 refused */
    uint8_t ap_n[NCH], ap_pend[NCH];
    int8_t ap_max[NCH], ap_maxp[NCH];
    /* advertisements, from the NimBLE task */
    sv_ble_t *ring;
    volatile uint32_t rh, rt, ring_lost;
    /* lists */
    live_t *live[2];
    int16_t order[2][NLIVE];
    int norder[2], top[2];
    int64_t order_us;
    sv_table_t tab;
    uint32_t tab_want;
    /* recording */
    int rec;
    uint16_t no;
    int64_t rec_us, flush_us, stop_tap_us, sync_us;
    sink_t sink[NSINK];
    int sink_i;
    uint32_t rows[NSINK];
    char err[40];
    uint32_t anchors;
    bool have_phone;
    ble_anchor_t phone; /* the last time a phone set, this boot */
    uint32_t fixes;
    int64_t ntp_logged; /* the clock setting already in the file */
    uint32_t sum_i;
    char *sum_buf;
    bool card;
    /* sessions recorded since power-on: their boot_micros are this clock's */
    uint16_t mine[8];
    int nmine;
    /* find */
    bool f_ble, f_sound, f_have, f_peak_ok;
    uint8_t f_mac[6], f_ch;
    char f_label[SV_SSID_LEN];
    volatile int32_t f_sum;
    volatile uint32_t f_n;
    int32_t f_ema, f_peak;
    int64_t f_tick, f_hit_us, f_click_us;
    uint32_t f_hits;
    int8_t trace[FIND_TRACE];
    int tr_head, tr_n;
    /* files */
    file_t *file;
    int nfile, file_top;
    bool files_ok;
    /* upload */
    int up, up_file, up_kind, up_sock, up_todo, up_done_n;
    bool up_all, up_gps; /* up_gps: this session's positions went along */
    uint16_t up_no;
    sv_url_t url;
    int up_f;
    uint32_t up_size, up_sent;
    char *up_buf;
    size_t up_len, up_off;
    int64_t up_us;
    char up_msg[48], up_res[48];
    bool up_bad;
    uint16_t refused[NFILE]; /* sessions the service would not take, since UPLOAD ALL */
    int nrefused;
} sv_t;

static sv_t *st;
static bool handler;

static int64_t now_us(void) {
    return esp_timer_get_time();
}

const char *sv_auth_name(uint8_t a) {
    switch (a) {
    case WIFI_AUTH_OPEN: return "OPEN";
    case WIFI_AUTH_WEP: return "WEP";
    case WIFI_AUTH_WPA_PSK: return "WPA";
    case WIFI_AUTH_WPA2_PSK: return "WPA2";
    case WIFI_AUTH_WPA_WPA2_PSK: return "WPA/WPA2";
    case WIFI_AUTH_WPA2_ENTERPRISE: return "WPA2-ENT";
    case WIFI_AUTH_WPA3_PSK: return "WPA3";
    case WIFI_AUTH_WPA2_WPA3_PSK: return "WPA2/WPA3";
    case WIFI_AUTH_DPP: return "DPP";
    case WIFI_AUTH_WPA_ENTERPRISE: return "WPA-ENT";
    case WIFI_AUTH_WAPI_PSK: return "WAPI";
    case WIFI_AUTH_OWE: return "OWE";
    case WIFI_AUTH_WPA3_ENTERPRISE:
    case WIFI_AUTH_WPA3_ENT_192: return "WPA3-ENT";
    case WIFI_AUTH_WPA2_WPA3_ENTERPRISE: return "WPA2/3-ENT";
    default: return "UNKNOWN";
    }
}

static int chan_index(unsigned ch) {
    if (ch >= 1 && ch <= NCH24) return (int)ch - 1;
    for (int i = 0; i < NCH5; i++)
        if (ch5[i] == ch) return NCH24 + i;
    return -1;
}

static unsigned index_chan(int i) {
    return i < NCH24 ? (unsigned)i + 1 : ch5[i - NCH24];
}

static bool has_ble(void) {
    return st->mode != M_WIFI;
}

static void plan_channels(void) {
    st->nchan = 0;
    if (st->mode != M_5 && st->mode != M_BLE)
        for (int i = 0; i < NCH24; i++) st->chan[st->nchan++] = i;
    if (st->mode != M_24 && st->mode != M_BLE)
        for (int i = NCH24; i < NCH; i++) st->chan[st->nchan++] = i;
    st->chan_i = 0;
    memset(st->ap_pend, 0, sizeof(st->ap_pend));
    memset(st->ap_maxp, -128, sizeof(st->ap_maxp));
    memset(st->ap_n, 0, sizeof(st->ap_n));
    memset(st->ap_max, -128, sizeof(st->ap_max));
    memset(st->chan_state, 0, sizeof(st->chan_state));
}

/* ---------- recording: files ---------- */

static void rec_error(const char *what) {
    if (!st->err[0]) ESP_LOGW(TAG, "%s (errno %d)", what, errno);
    snprintf(st->err, sizeof(st->err), "%s", what);
}

/* Append a sink's rows to its file; the file is closed again (power cuts). */
static bool sink_flush(sink_t *s) {
    if (!s->fill) return true;
    lcd_wait_idle();
    int f = open(s->path, O_WRONLY | O_CREAT | O_APPEND, 0664);
    if (f < 0) {
        rec_error("CARD: CANNOT WRITE");
        return false;
    }
    ssize_t n = write(f, s->buf, s->fill);
    bool ok = close(f) == 0 && n == (ssize_t)s->fill;
    if (n > 0) {
        memmove(s->buf, s->buf + n, s->fill - (size_t)n);
        s->fill -= (size_t)n;
        s->written += (uint32_t)n;
    }
    if (!ok) rec_error("CARD: WRITE FAILED (FULL?)");
    else st->err[0] = 0;
    return ok;
}

static void sink_row(int k, const char *row, int len) {
    sink_t *s = &st->sink[k];
    if (len <= 0) return;
    if (s->fill + (size_t)len > SINK_BYTES && (!sink_flush(s) || s->fill + (size_t)len > SINK_BYTES)) {
        s->lost++;
        return;
    }
    memcpy(s->buf + s->fill, row, (size_t)len);
    s->fill += (size_t)len;
    st->rows[k]++;
}

static void sink_header(int k, const char *h) {
    sink_row(k, h, (int)strlen(h));
    st->rows[k] = 0;
}

static void log_anchor(int64_t t_us, int64_t epoch_ms, int tz, const char *source) {
    char b[SV_ROW_MAX];
    sv_anchor_t a = {.t_us = t_us, .epoch_ms = epoch_ms, .tz_min = (int16_t)tz};
    sink_row(K_SYNC, b, sv_row_sync(b, sizeof(b), &a, source));
    sink_flush(&st->sink[K_SYNC]); /* few and precious */
    st->anchors++;
    ESP_LOGI(TAG, "time anchor from %s", source);
}

static void log_ntp(void) {
    int64_t t, e;
    if (net_clock(&t, &e) && t != st->ntp_logged) {
        st->ntp_logged = t;
        log_anchor(t, e, net_tz_minutes(), "wifi-ntp");
    }
}

static bool next_number(void) {
    nvs_handle_t h;
    uint16_t n = 0;
    lcd_wait_idle();
    if (nvs_open("espsdr", NVS_READWRITE, &h) != ESP_OK) return false;
    nvs_get_u16(h, "sv_no", &n);
    char p[40];
    struct stat sb;
    /* a card from before a reset of the counter: never over an old session */
    for (int i = 0; i < 9999; i++) {
        n = n >= 9999 ? 1 : n + 1;
        snprintf(p, sizeof(p), DIR_PATH "/%04u_wifi.csv", n);
        if (stat(p, &sb)) break;
    }
    nvs_set_u16(h, "sv_no", n);
    nvs_commit(h);
    nvs_close(h);
    st->no = n;
    return true;
}

static void engine_scan(void);

static void rec_open(void) {
    st->err[0] = 0;
    lcd_wait_idle();
    if (!sd_card_ready()) {
        ui_message("NO SD CARD");
        st->rec = R_OFF;
        return;
    }
    if (mkdir(DIR_PATH, 0775) && errno != EEXIST) {
        ui_message("CARD: CANNOT WRITE");
        st->rec = R_OFF;
        return;
    }
    if (!next_number()) {
        ui_message("NVS ERROR");
        st->rec = R_OFF;
        return;
    }
    sv_table_clear(&st->tab);
    st->rt = st->rh; /* advertisements from before */
    st->ring_lost = 0;
    for (int k = 0; k < NSINK; k++) {
        sink_t *s = &st->sink[k];
        s->fill = s->written = s->lost = 0;
        st->rows[k] = 0;
        snprintf(s->path, sizeof(s->path), DIR_PATH "/%04u_%s.csv", st->no, sink_name[k]);
    }
    sink_header(K_WIFI, SV_HDR_WIFI);
    sink_header(K_BLE, SV_HDR_BLE);
    sink_header(K_SYNC, SV_HDR_SYNC);
    /* the three files the service wants exist from the start; GPS when there is one */
    for (int k = 0; k <= K_SYNC; k++)
        if (!sink_flush(&st->sink[k])) {
            ui_message(st->err);
            st->rec = R_OFF;
            return;
        }
    st->rec = R_ON;
    st->rec_us = st->flush_us = now_us();
    st->anchors = 0;
    st->ntp_logged = 0;
    st->files_ok = false;
    uint32_t q;
    ble_stats(&st->fixes, &q, &q, &q);
    log_ntp();
    if (st->have_phone) log_anchor(st->phone.t_us, st->phone.epoch_ms, st->phone.tz_min, "android-webble");
    if (st->nmine < 8) st->mine[st->nmine++] = st->no;
    else memmove(st->mine, st->mine + 1, 7 * sizeof(st->mine[0])), st->mine[7] = st->no;
    if (st->eng == E_WIFI || st->eng == E_BLE) engine_scan();
    ESP_LOGI(TAG, "session %04u started, heap %u, psram %u", st->no,
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL), (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM));
}

/* the summary, a slice at a time; false when done */
static bool summary_step(void) {
    int64_t t0 = now_us();
    char path[40];
    if (!st->sum_buf) {
        st->sum_buf = heap_caps_malloc(SINK_FLUSH, MALLOC_CAP_SPIRAM);
        if (!st->sum_buf) {
            rec_error("NO MEMORY FOR THE SUMMARY");
            st->rec = R_OFF;
            return false;
        }
    }
    /* .tmp until it is whole: only a complete summary marks the session as one */
    snprintf(path, sizeof(path), DIR_PATH "/%04u_summary.tmp", st->no);
    lcd_wait_idle();
    int f = open(path, O_WRONLY | O_CREAT | (st->sum_i ? O_APPEND : O_TRUNC), 0664);
    bool ok = f >= 0;
    size_t n = 0;
    if (!st->sum_i) n = (size_t)snprintf(st->sum_buf, SINK_FLUSH, "%s", SV_HDR_SUMMARY);
    while (ok && st->sum_i < st->tab.cap) {
        const sv_dev_t *d = st->tab.e ? &st->tab.e[st->sum_i] : NULL;
        st->sum_i++;
        if (d && d->used) n += (size_t)sv_row_summary(st->sum_buf + n, SINK_FLUSH - n, d);
        if (n + SV_ROW_MAX > SINK_FLUSH) {
            ok = write(f, st->sum_buf, n) == (ssize_t)n;
            n = 0;
            if (now_us() - t0 > STEP_US) break;
        }
    }
    if (ok && n) ok = write(f, st->sum_buf, n) == (ssize_t)n;
    if (f >= 0) ok = close(f) == 0 && ok;
    if (!ok) {
        rec_error("CARD: SUMMARY NOT WRITTEN");
        ui_message(st->err);
        st->rec = R_OFF;
        return false;
    }
    if (st->sum_i < st->tab.cap) return true;
    char to[40];
    snprintf(to, sizeof(to), DIR_PATH "/%04u_summary.csv", st->no);
    if (rename(path, to)) rec_error("CARD: SUMMARY NOT WRITTEN");
    st->rec = R_OFF;
    st->files_ok = false;
    char m[28];
    snprintf(m, sizeof(m), st->err[0] ? "%04u: CARD ERROR" : "SAVED SESSION %04u", st->no);
    ui_message(m);
    ESP_LOGI(TAG, "session %04u: %lu wifi rows, %lu ble rows, %lu APs, %lu BLE, %lu anchors, %lu ring lost", st->no,
             (unsigned long)st->rows[K_WIFI], (unsigned long)st->rows[K_BLE], (unsigned long)st->tab.n[SV_WIFI],
             (unsigned long)st->tab.n[SV_BLE], (unsigned long)st->anchors, (unsigned long)st->ring_lost);
    return false;
}

static void rec_stop(void) {
    /* no clock at all: the phone's position carries the time to a second */
    uint32_t u = gps_utc_now();
    if (!st->anchors && u) log_anchor(now_us(), (int64_t)u * 1000 + 500, net_tz_minutes(), "phone-fix");
    for (int k = 0; k < NSINK; k++)
        if (!sink_flush(&st->sink[k])) sink_flush(&st->sink[k]);
    st->rec = R_SUMMARY;
    st->sum_i = 0;
}

/* ---------- sightings ---------- */

static live_t *live_get(int kind, const uint8_t *mac, int64_t t) {
    live_t *l = st->live[kind], *victim = &l[0];
    for (int i = 0; i < NLIVE; i++) {
        if (l[i].used && !memcmp(l[i].mac, mac, 6)) return &l[i];
        if (!victim->used) continue;
        if (!l[i].used || l[i].last_us < victim->last_us) victim = &l[i];
    }
    memset(victim, 0, sizeof(*victim));
    victim->used = true;
    memcpy(victim->mac, mac, 6);
    victim->first_us = t;
    victim->rssi_max = -128;
    victim->company = SV_NO_COMPANY;
    return victim;
}

static void live_level(live_t *l, int8_t rssi, int64_t t) {
    l->rssi = rssi;
    if (rssi > l->rssi_max) l->rssi_max = rssi;
    l->ema_x16 = l->hits ? (int16_t)(l->ema_x16 + (rssi * 16 - l->ema_x16) / 4) : (int16_t)(rssi * 16);
    l->hits++;
    l->last_us = t;
}

static void on_wifi(const wifi_ap_record_t *r, int64_t t) {
    sv_wifi_t s = {.t_us = t, .ch = r->primary, .auth = (uint8_t)r->authmode, .rssi = r->rssi, .hidden = !r->ssid[0]};
    memcpy(s.mac, r->bssid, 6);
    snprintf(s.ssid, sizeof(s.ssid), "%s", (const char *)r->ssid);
    live_t *l = live_get(SV_WIFI, s.mac, t);
    l->ch = s.ch;
    l->auth = s.auth;
    if (s.ssid[0]) snprintf(l->label, sizeof(l->label), "%s", s.ssid);
    live_level(l, s.rssi, t);
    if (st->rec != R_SUMMARY) sv_table_wifi(&st->tab, &s); /* being written: frozen */
    /* on its own channel, not the one it was overheard on */
    int c = chan_index(s.ch);
    if (c >= 0) {
        if (st->ap_pend[c] < 255) st->ap_pend[c]++;
        if (s.rssi > st->ap_maxp[c]) st->ap_maxp[c] = s.rssi;
    }
    if (st->rec == R_ON) {
        char b[SV_ROW_MAX];
        sink_row(K_WIFI, b, sv_row_wifi(b, sizeof(b), &s));
    }
}

/* NimBLE task */
static void adv_cb(const uint8_t *addr, uint8_t addr_type, uint8_t adv_type, int8_t rssi, const uint8_t *ad,
                   uint8_t len) {
    if (rssi == 127) return; /* not measured */
    uint32_t h = st->rh, nx = (h + 1) % RING;
    if (nx == st->rt) {
        st->ring_lost++;
        return;
    }
    sv_ble_t *s = &st->ring[h];
    s->t_us = esp_timer_get_time();
    memcpy(s->mac, addr, 6);
    s->addr_type = addr_type;
    s->adv_type = adv_type;
    s->rssi = rssi;
    sv_ad_parse(ad, len, s);
    st->rh = nx;
}

static void ring_drain(void) {
    char b[SV_ROW_MAX];
    while (st->rt != st->rh) {
        const sv_ble_t *s = &st->ring[st->rt];
        if (st->eng == E_FIND) {
            if (st->f_ble && !memcmp(s->mac, st->f_mac, 6)) {
                st->f_sum += s->rssi;
                st->f_n++;
            }
        } else {
            live_t *l = live_get(SV_BLE, s->mac, s->t_us);
            l->addr_type = s->addr_type;
            if (s->company != SV_NO_COMPANY) l->company = s->company;
            if (s->name[0]) snprintf(l->label, sizeof(l->label), "%s", s->name);
            live_level(l, s->rssi, s->t_us);
            if (st->rec != R_SUMMARY) sv_table_ble(&st->tab, s);
            if (st->rec == R_ON) sink_row(K_BLE, b, sv_row_ble(b, sizeof(b), s));
        }
        st->rt = (st->rt + 1) % RING;
    }
}

static void poll_phone(void) {
    ble_anchor_t a;
    while (ble_take_anchor(&a)) {
        if (a.epoch_ms / 1000 < PLAUSIBLE) continue;
        st->phone = a;
        st->have_phone = true;
        int64_t e = a.epoch_ms + (now_us() - a.t_us) / 1000;
        struct timeval tv = {.tv_sec = (time_t)(e / 1000), .tv_usec = (suseconds_t)(e % 1000 * 1000)};
        settimeofday(&tv, NULL);
        if (st->rec == R_ON) log_anchor(a.t_us, a.epoch_ms, a.tz_min, "android-webble");
        ui_message("TIME FROM THE PHONE");
    }
    uint32_t n, q;
    ble_stats(&n, &q, &q, &q);
    if (n == st->fixes) return;
    st->fixes = n;
    uint32_t u = gps_utc_now();
    if (u > PLAUSIBLE && time(NULL) < PLAUSIBLE) {
        struct timeval tv = {.tv_sec = (time_t)u, .tv_usec = 500000};
        settimeofday(&tv, NULL);
    }
    gps_fix_t g;
    if (st->rec != R_ON || !gps_get(&g) || !g.valid) return;
    char b[128];
    if (!st->rows[K_GPS] && !st->sink[K_GPS].written && !st->sink[K_GPS].fill) sink_header(K_GPS, SV_HDR_GPS);
    int l = snprintf(b, sizeof(b), "%lld,%lu,%s%ld.%07ld,%s%ld.%07ld,%d,%u\n",
                     (long long)(now_us() - (int64_t)g.age_ms * 1000), (unsigned long)u, g.lat_e7 < 0 ? "-" : "",
                     labs((long)g.lat_e7) / 10000000, labs((long)g.lat_e7) % 10000000, g.lon_e7 < 0 ? "-" : "",
                     labs((long)g.lon_e7) / 10000000, labs((long)g.lon_e7) % 10000000, g.alt_m,
                     (unsigned)(g.hacc_dm == 0xffff ? 0 : (g.hacc_dm + 5) / 10));
    sink_row(K_GPS, b, l < (int)sizeof(b) ? l : 0);
}

/* ---------- engine ---------- */

static void on_scan_done(void *arg, esp_event_base_t base, int32_t id, void *data) {
    (void)arg, (void)base, (void)id, (void)data;
    if (!st || !st->active) return;
    st->done_us = esp_timer_get_time();
    st->scan_done = true;
}

static void scan_abort(void) {
    if (!st->scan_run) return;
    esp_wifi_scan_stop();
    /* its "done" event must not be taken for the next scan's */
    for (int i = 0; i < 20 && !st->scan_done; i++) vTaskDelay(pdMS_TO_TICKS(5));
    esp_wifi_clear_ap_list();
    st->scan_run = false;
    st->scan_done = false;
}

/* Wi-Fi and Bluetooth are both quiet afterwards */
static void engine_pause(void) {
    scan_abort();
    ble_scan_stop();
    esp_wifi_set_promiscuous(false);
    esp_wifi_set_promiscuous_rx_cb(NULL);
}

static void engine_scan(void) {
    engine_pause();
    esp_wifi_set_mode(WIFI_MODE_STA);
    ring_drain();
    st->eng = E_WIFI;
    st->chan_i = 0;
    memset(st->ap_pend, 0, sizeof(st->ap_pend));
    memset(st->ap_maxp, -128, sizeof(st->ap_maxp));
    st->retry_us = 0;
    st->round_us = 0;
}

static void ble_retry(int64_t now);

static void sweep_end(void) {
    if (st->nchan) {
        memcpy(st->ap_n, st->ap_pend, sizeof(st->ap_n));
        memcpy(st->ap_max, st->ap_maxp, sizeof(st->ap_max));
        memset(st->ap_pend, 0, sizeof(st->ap_pend));
        memset(st->ap_maxp, -128, sizeof(st->ap_maxp));
        st->sweeps++;
        int64_t now = now_us();
        st->round_ms = st->round_us ? (uint32_t)((now - st->round_us) / 1000) : 0;
        st->round_us = now;
    }
    st->chan_i = 0;
    if (has_ble()) {
        st->eng = E_BLE;
        st->ble_until_us = now_us() + BLE_MS * 1000;
        st->ble_try_us = 0;
        ble_retry(now_us());
    }
}

static void wifi_step(int64_t now) {
    if (st->scan_run) {
        if (st->scan_done) {
            uint16_t n = MAXAP;
            if (esp_wifi_scan_get_ap_records(&n, st->aps) != ESP_OK) n = 0;
            esp_wifi_clear_ap_list();
            st->scan_run = false;
            int c = st->chan[st->chan_i];
            uint32_t ms = (uint32_t)((st->done_us - st->scan_us) / 1000);
            st->dwell_ms[c] = (uint16_t)(ms > 65535 ? 65535 : ms);
            /* a forbidden channel is "done" at once: that was no listening */
            st->chan_state[c] = ms >= DWELL_MS * 3 / 4 ? 1 : 2;
            for (int i = 0; i < n; i++) on_wifi(&st->aps[i], st->done_us);
            st->chan_i++;
        } else if (now - st->scan_us > SCAN_LOST_US) {
            st->scan_errs++;
            scan_abort();
            st->chan_i++;
        } else {
            return;
        }
    }
    if (now < st->retry_us) return;
    while (st->chan_i < st->nchan) {
        int c = st->chan[st->chan_i];
        wifi_scan_config_t sc = {0};
        sc.channel = (uint8_t)index_chan(c);
        sc.show_hidden = true;
        sc.scan_type = WIFI_SCAN_TYPE_PASSIVE;
        sc.scan_time.passive = DWELL_MS;
        st->scan_done = false;
        int64_t t = now_us();
        esp_err_t e = esp_wifi_scan_start(&sc, false);
        if (e == ESP_OK) {
            st->scan_run = true;
            st->scan_us = t;
            return;
        }
        if (e == ESP_ERR_WIFI_STATE) { /* still busy with something else */
            st->retry_us = now + 100000;
            if (++st->scan_errs % 50 == 0) ESP_LOGW(TAG, "wi-fi busy");
            return;
        }
        st->chan_state[c] = 2; /* not allowed in this region */
        st->chan_i++;
    }
    sweep_end();
}

/* A scan that did not start is tried again, not at every frame, and shown:
 * rounds without Bluetooth must not look like quiet air. */
static void ble_retry(int64_t now) {
    if (ble_scanning() || now < st->ble_try_us) return;
    st->ble_try_us = now + 500000;
    if (!ble_scan_start(adv_cb)) st->ble_errs++;
}

static void ble_step(int64_t now) {
    ble_retry(now); /* e.g. the host was not ready yet */
    if (now < st->ble_until_us) return;
    if (!st->nchan) { /* Bluetooth only: keep listening */
        st->ble_until_us = now + BLE_MS * 1000;
        return;
    }
    ble_scan_stop();
    ring_drain();
    st->eng = E_WIFI;
    st->chan_i = 0;
}

/* ---------- find ---------- */

/* Wi-Fi task */
static void find_sniff(void *buf, wifi_promiscuous_pkt_type_t type) {
    const wifi_promiscuous_pkt_t *p = buf;
    if (type != WIFI_PKT_MGMT || p->rx_ctrl.sig_len < 28) return;
    unsigned sub = p->payload[0] >> 4; /* beacons and probe responses */
    if ((sub != 8 && sub != 5) || memcmp(p->payload + 16, st->f_mac, 6)) return;
    st->f_sum += p->rx_ctrl.rssi;
    st->f_n++;
}

static void find_clear(void) {
    memset(st->trace, -128, sizeof(st->trace));
    st->tr_head = st->tr_n = 0;
    st->f_peak_ok = false;
}

static void find_begin(int kind, const live_t *l) {
    engine_pause();
    st->eng = E_FIND;
    st->f_ble = kind == SV_BLE;
    memcpy(st->f_mac, l->mac, 6);
    st->f_ch = l->ch;
    if (l->label[0]) snprintf(st->f_label, sizeof(st->f_label), "%s", l->label);
    else snprintf(st->f_label, sizeof(st->f_label), "%s", st->f_ble ? "UNNAMED DEVICE" : "HIDDEN NETWORK");
    st->f_have = false;
    st->f_hits = 0;
    st->f_sum = 0;
    st->f_n = 0;
    st->f_tick = st->f_hit_us = now_us();
    find_clear();
    if (st->scr != S_FIND) st->back_scr = st->scr;
    st->scr = S_FIND;
    if (st->f_ble) {
        ble_scan_start(adv_cb);
    } else {
        esp_wifi_set_mode(WIFI_MODE_STA);
        wifi_promiscuous_filter_t filt = {.filter_mask = WIFI_PROMIS_FILTER_MASK_MGMT};
        esp_wifi_set_promiscuous_filter(&filt);
        esp_wifi_set_promiscuous_rx_cb(find_sniff);
        esp_wifi_set_promiscuous(true);
        esp_wifi_set_channel(st->f_ch, WIFI_SECOND_CHAN_NONE);
    }
}

static int percent(int dbm_x16) {
    int p = (dbm_x16 - FIND_FLOOR * 16) * 100 / ((FIND_CEIL - FIND_FLOOR) * 16);
    return p < 0 ? 0 : p > 100 ? 100 : p;
}

static bool find_lost(int64_t now) {
    return !st->f_have || now - st->f_hit_us > FIND_LOST_US;
}

static void find_step(int64_t now) {
    if (st->f_ble) ble_retry(now);
    if (now - st->f_tick >= FIND_TICK_US) {
        st->f_tick = now;
        static portMUX_TYPE mux = portMUX_INITIALIZER_UNLOCKED;
        portENTER_CRITICAL(&mux);
        int32_t sum = st->f_sum;
        uint32_t n = st->f_n;
        st->f_sum = 0;
        st->f_n = 0;
        portEXIT_CRITICAL(&mux);
        if (n) {
            int32_t r = sum * 16 / (int32_t)n;
            st->f_ema = st->f_have ? st->f_ema + (r - st->f_ema) * 35 / 100 : r;
            st->f_have = true;
            st->f_hit_us = now;
            st->f_hits += n;
            if (!st->f_peak_ok || st->f_ema > st->f_peak) st->f_peak = st->f_ema, st->f_peak_ok = true;
            st->trace[st->tr_head] = (int8_t)(st->f_ema / 16);
            st->tr_head = (st->tr_head + 1) % FIND_TRACE;
            if (st->tr_n < FIND_TRACE) st->tr_n++;
        }
    }
    if (st->f_sound && !find_lost(now)) { /* the click rate carries the signal */
        int p = percent(st->f_ema);
        if (now - st->f_click_us >= (700 - 640 * p / 100) * 1000) {
            st->f_click_us = now;
            ui_click((unsigned)(900 + p * 8), 12);
        }
    }
}

static void find_end(void) {
    ui_click_off();
    st->scr = st->back_scr;
    engine_scan();
}

/* ---------- files and upload ---------- */

static int cmp_file(const void *a, const void *b) {
    return ((const file_t *)b)->no - ((const file_t *)a)->no; /* newest first */
}

static void files_read(void) {
    st->nfile = 0;
    st->files_ok = true;
    lcd_wait_idle();
    st->card = sd_card_ready();
    if (!st->card) return;
    DIR *d = opendir(DIR_PATH);
    if (!d) return;
    struct dirent *e;
    while ((e = readdir(d)) != NULL) {
        unsigned no = 0;
        char kind[12] = "";
        int end = 0;
        bool csv = sscanf(e->d_name, "%4u_%11[a-z].csv%n", &no, kind, &end) == 2 && end;
        bool mark = !csv && sscanf(e->d_name, "%4u.uploaded%n", &no, &end) == 1 && end;
        bool gmark = !csv && !mark && sscanf(e->d_name, "%4u.gps_sent%n", &no, &end) == 1 && end;
        if ((!csv && !mark && !gmark) || !no) continue;
        int k;
        for (k = 0; k < st->nfile; k++)
            if (st->file[k].no == no) break;
        if (k == st->nfile) {
            if (st->nfile >= NFILE) continue;
            st->file[st->nfile++] = (file_t){.no = (uint16_t)no, .bytes = -1};
        }
        if (mark) st->file[k].sent = true;
        else if (gmark) st->file[k].gps_sent = true;
        else if (!strcmp(kind, "gps")) st->file[k].gps = true;
        else if (!strcmp(kind, "summary")) st->file[k].complete = true;
    }
    closedir(d);
    qsort(st->file, st->nfile, sizeof(st->file[0]), cmp_file);
    if (st->file_top >= st->nfile) st->file_top = 0;
}

/* Something of it is not at the service yet. Positions count: sessions sent
 * before 0.9.0 went without theirs. */
static bool to_send(const file_t *f) {
    return f->complete && (!f->sent || (f->gps && !f->gps_sent));
}

static int32_t file_bytes(unsigned no) {
    char p[40];
    struct stat sb;
    int32_t n = 0;
    lcd_wait_idle();
    for (int k = 0; k < U_COMPLETE; k++) {
        snprintf(p, sizeof(p), DIR_PATH "/%04u_%s.csv", no, up_kind[k]);
        if (!stat(p, &sb)) n += (int32_t)sb.st_size;
    }
    return n;
}

static void up_close(void) {
    if (st->up_sock >= 0) close(st->up_sock);
    st->up_sock = -1;
    if (st->up_f >= 0) close(st->up_f);
    st->up_f = -1;
}

static void up_finish(const char *msg, bool bad) {
    up_close();
    net_down();
    st->up_bad = bad;
    snprintf(st->up_res, sizeof(st->up_res), "%s", msg);
    ESP_LOGI(TAG, "upload: %s", msg);
    files_read();
    ble_session_open();
    engine_scan();
}

static void up_fail(const char *msg) {
    char b[48];
    if (st->up >= U_NEXT && st->up_no) snprintf(b, sizeof(b), "%04u: %.40s", st->up_no, msg);
    else snprintf(b, sizeof(b), "%s", msg);
    up_finish(b, true);
}

static bool is_refused(unsigned no) {
    for (int i = 0; i < st->nrefused; i++)
        if (st->refused[i] == no) return true;
    return false;
}

/* Something is wrong with this one session, not with the link or the service:
 * UPLOAD ALL goes on with the next, or one bad file would hold up all the rest. */
static void up_refuse(const char *msg) {
    if (!is_refused(st->up_no) && st->nrefused < NFILE) st->refused[st->nrefused++] = st->up_no;
    if (!st->up_all || !is_refused(st->up_no)) {
        up_fail(msg);
        return;
    }
    ESP_LOGW(TAG, "upload: %04u: %s, going on", st->up_no, msg);
    up_close();
    st->up = U_NEXT;
}

/* up_no = 0: every complete session not sent yet, oldest first */
static void upload_begin(unsigned no) {
    if (st->rec != R_OFF) {
        ui_message("STOP RECORDING FIRST");
        return;
    }
    const char *bad = sv_url_parse(net_url(), &st->url);
    if (!net_have()) bad = "SET UP WI-FI: MENU";
    else if (bad) bad = "SET THE SERVER: MENU";
    else if (!net_token()[0]) bad = "SET THE TOKEN: MENU";
    if (bad) {
        ui_message(bad);
        st->up_bad = true;
        snprintf(st->up_res, sizeof(st->up_res), "%s", bad);
        return;
    }
    engine_pause();
    ring_drain();
    ble_session_close(); /* all the air time to Wi-Fi */
    st->eng = E_UPLOAD;
    st->up = U_JOIN;
    st->up_all = no == 0;
    st->up_no = (uint16_t)no;
    st->up_done_n = 0;
    if (st->up_all) st->nrefused = 0; /* try them all again */
    st->up_res[0] = 0;
    snprintf(st->up_msg, sizeof(st->up_msg), "JOINING %.30s", net_ssid());
    net_up();
}

/* The clock was just set over Wi-Fi: the sessions recorded since power-on get
 * it as one more anchor, after the walk (a long baseline fixes the drift). */
static void late_anchors(void) {
    int64_t t, e;
    if (!net_clock(&t, &e)) return;
    char b[SV_ROW_MAX], p[40];
    sv_anchor_t a = {.t_us = t, .epoch_ms = e, .tz_min = (int16_t)net_tz_minutes()};
    int n = sv_row_sync(b, sizeof(b), &a, "wifi-ntp");
    for (int i = 0; i < st->nmine; i++) {
        snprintf(p, sizeof(p), DIR_PATH "/%04u.uploaded", st->mine[i]);
        struct stat sb;
        lcd_wait_idle();
        if (!stat(p, &sb)) continue;
        snprintf(p, sizeof(p), DIR_PATH "/%04u_sync.csv", st->mine[i]);
        if (stat(p, &sb)) continue;
        int f = open(p, O_WRONLY | O_APPEND);
        if (f < 0) continue;
        if (write(f, b, (size_t)n) == n) ESP_LOGI(TAG, "session %04u: late time anchor", st->mine[i]);
        close(f);
    }
    st->nmine = 0; /* once */
}

static bool up_pick(void) {
    if (!st->up_all) {
        bool first = !st->up_done_n;
        for (int i = 0; first && i < st->nfile; i++)
            if (st->file[i].no == st->up_no && st->file[i].complete) return true;
        return false;
    }
    for (int i = st->nfile - 1; i >= 0; i--)
        if (to_send(&st->file[i]) && !is_refused(st->file[i].no)) {
            st->up_no = st->file[i].no;
            return true;
        }
    return false;
}

/* Open the socket and prepare the request of the current file, or of the finish. */
static bool up_request(void) {
    char p[40];
    uint8_t m[6];
    st->up_size = st->up_sent = 0;
    if (st->up_kind == U_GPS) {
        struct stat sb;
        snprintf(p, sizeof(p), DIR_PATH "/%04u_gps.csv", st->up_no);
        lcd_wait_idle();
        st->up_gps = !stat(p, &sb);
        if (!st->up_gps) st->up_kind = U_COMPLETE; /* recorded without a phone */
    }
    if (st->up_kind < U_COMPLETE) {
        struct stat sb;
        snprintf(p, sizeof(p), DIR_PATH "/%04u_%s.csv", st->up_no, up_kind[st->up_kind]);
        lcd_wait_idle();
        st->up_f = stat(p, &sb) ? -1 : open(p, O_RDONLY);
        if (st->up_f < 0) {
            up_refuse("FILE MISSING ON THE CARD");
            return false;
        }
        st->up_size = (uint32_t)sb.st_size;
    }
    struct addrinfo hint = {.ai_family = AF_INET, .ai_socktype = SOCK_STREAM}, *ai = NULL;
    char port[8];
    snprintf(port, sizeof(port), "%u", st->url.port);
    if (getaddrinfo(st->url.host, port, &hint, &ai) || !ai) {
        up_fail("SERVER NAME NOT FOUND");
        return false;
    }
    st->up_sock = socket(AF_INET, SOCK_STREAM, 0);
    if (st->up_sock >= 0) fcntl(st->up_sock, F_SETFL, fcntl(st->up_sock, F_GETFL, 0) | O_NONBLOCK);
    int rc = st->up_sock < 0 ? -1 : connect(st->up_sock, ai->ai_addr, ai->ai_addrlen);
    freeaddrinfo(ai);
    if (st->up_sock < 0 || (rc && errno != EINPROGRESS)) {
        up_fail("CANNOT REACH THE SERVER");
        return false;
    }
    esp_read_mac(m, ESP_MAC_WIFI_STA);
    int l = snprintf(st->up_buf, SINK_FLUSH,
                     "POST %s/api/v1/upload/%02X%02X%02X%02X%02X%02X/%u/%s HTTP/1.1\r\nHost: %s:%u\r\n"
                     "Authorization: Bearer %s\r\nContent-Type: text/csv\r\nContent-Length: %lu\r\n"
                     "Connection: close\r\n\r\n",
                     st->url.path, m[0], m[1], m[2], m[3], m[4], m[5], st->up_no,
                     st->up_kind < U_COMPLETE ? up_kind[st->up_kind] : "complete", st->url.host, st->url.port, net_token(),
                     (unsigned long)st->up_size);
    if (l <= 0 || l >= SINK_FLUSH) {
        up_fail("REQUEST TOO LONG");
        return false;
    }
    st->up_len = (size_t)l;
    st->up_off = 0;
    st->up_us = now_us();
    return true;
}

static void up_reply_done(void) {
    st->up_buf[st->up_len] = 0;
    int status = 0;
    if (sscanf(st->up_buf, "HTTP/%*d.%*d %d", &status) != 1) status = 0;
    up_close();
    if (status == 401 || status == 403) {
        up_fail("TOKEN REFUSED");
        return;
    }
    if (st->up_kind == U_GPS && (status == 400 || status == 404 || status == 422)) {
        /* a service that doesn't take positions; the session itself is fine */
        ESP_LOGW(TAG, "upload: %04u: the server takes no positions (%d)", st->up_no, status);
        status = 200;
    }
    if (status < 200 || status >= 300) {
        char b[40];
        const char *body = strstr(st->up_buf, "\r\n\r\n");
        ESP_LOGW(TAG, "server: %d %.120s", status, body ? body + 4 : "");
        if (status == 422) {
            up_refuse("REFUSED, DAMAGED FILE");
            return;
        }
        snprintf(b, sizeof(b), status ? "SERVER SAID %d" : "NO ANSWER", status);
        if (status == 400 || status == 413 || status == 500) up_refuse(b); /* this session's files */
        else up_fail(b);
        return;
    }
    if (++st->up_kind <= U_COMPLETE) {
        if (up_request()) st->up = U_CONNECT;
        return;
    }
    /* the marker last: without it a session is only sent twice, which the service ignores */
    char p[40];
    const char *body = strstr(st->up_buf, "\r\n\r\n");
    bool ok = true;
    lcd_wait_idle();
    for (int k = st->up_gps ? 0 : 1; k < 2; k++) {
        snprintf(p, sizeof(p), k ? DIR_PATH "/%04u.uploaded" : DIR_PATH "/%04u.gps_sent", st->up_no);
        FILE *f = fopen(p, "w");
        if (f) ok = fprintf(f, "%s\n", body ? body + 4 : "") > 0 && ok;
        ok = f && !fclose(f) && ok;
    }
    for (int i = 0; i < st->nfile; i++)
        if (st->file[i].no == st->up_no) st->file[i].sent = true, st->file[i].gps_sent |= st->up_gps;
    st->up_done_n++;
    if (!ok) { /* it would be picked again for ever */
        up_fail("SENT, BUT NOT MARKED ON THE CARD");
        return;
    }
    st->up = U_NEXT;
}

static void upload_step(int64_t t0) {
    net_state_t ns = net_poll();
    if (st->up > U_JOIN && ns != NET_UP) {
        up_fail("WI-FI LOST");
        return;
    }
    switch (st->up) {
    case U_JOIN:
        if (ns == NET_FAILED) up_fail(net_fail_text());
        if (ns == NET_UP) {
            st->up = U_CLOCK;
            st->up_us = t0;
            st->sync_us = st->nmine ? t0 : 0;
            snprintf(st->up_msg, sizeof(st->up_msg), "SETTING THE CLOCK");
        }
        return;
    case U_CLOCK: {
        int64_t t = 0;
        bool fresh = net_clock(&t, NULL) && t >= st->up_us - 1000000;
        if (st->nmine && !fresh && t0 - st->up_us < CLOCK_WAIT_US) return;
        if (fresh) late_anchors();
        files_read();
        st->up = U_NEXT;
        return;
    }
    case U_NEXT:
        if (!up_pick()) {
            char b[48];
            bool bad = st->up_all && st->nrefused;
            if (bad) {
                int n = snprintf(b, sizeof(b), "SENT %d, REFUSED", st->up_done_n);
                for (int i = 0; i < st->nrefused && i < 2; i++)
                    n += snprintf(b + n, sizeof(b) - n, " %04u", st->refused[i]);
                if (st->nrefused > 2) snprintf(b + n, sizeof(b) - n, " +%d", st->nrefused - 2);
            } else if (st->up_done_n) snprintf(b, sizeof(b), "SENT %d SESSION%s", st->up_done_n, st->up_done_n == 1 ? "" : "S");
            else snprintf(b, sizeof(b), "NOTHING TO SEND");
            up_finish(b, bad);
            return;
        }
        st->up_kind = 0;
        st->up_gps = false;
        if (up_request()) st->up = U_CONNECT;
        return;
    case U_CONNECT: {
        fd_set w;
        struct timeval tv = {0, 10000};
        FD_ZERO(&w);
        FD_SET(st->up_sock, &w);
        if (select(st->up_sock + 1, NULL, &w, NULL, &tv) > 0) {
            int err = 0;
            socklen_t l = sizeof(err);
            getsockopt(st->up_sock, SOL_SOCKET, SO_ERROR, &err, &l);
            if (err) up_fail("CANNOT REACH THE SERVER");
            else st->up = U_SEND;
        } else if (t0 - st->up_us > 10000000) {
            up_fail("SERVER DOES NOT ANSWER");
        }
        return;
    }
    case U_SEND:
        snprintf(st->up_msg, sizeof(st->up_msg), "%04u %s", st->up_no, st->up_kind < U_COMPLETE ? up_kind[st->up_kind] : "finish");
        while (now_us() - t0 < STEP_US * 2) {
            if (st->up_off == st->up_len) {
                if (st->up_sent >= st->up_size) {
                    st->up = U_REPLY;
                    st->up_len = 0;
                    st->up_us = now_us();
                    return;
                }
                uint32_t left = st->up_size - st->up_sent;
                lcd_wait_idle();
                ssize_t n = read(st->up_f, st->up_buf, left < 4096 ? left : 4096);
                if (n <= 0) { /* the length is promised: a short file must not look whole */
                    up_fail("CARD READ ERROR");
                    return;
                }
                st->up_len = (size_t)n;
                st->up_off = 0;
                st->up_sent += (uint32_t)n;
            }
            ssize_t n = send(st->up_sock, st->up_buf + st->up_off, st->up_len - st->up_off, 0);
            if (n > 0) {
                st->up_off += (size_t)n;
                st->up_us = now_us();
            } else if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
                if (now_us() - st->up_us > 15000000) {
                    up_fail("SENDING STALLED");
                    return;
                }
                vTaskDelay(1);
            } else {
                up_fail("CONNECTION DROPPED");
                return;
            }
        }
        return;
    case U_REPLY: {
        ssize_t n = recv(st->up_sock, st->up_buf + st->up_len, 1024 - st->up_len, 0);
        if (n > 0) {
            st->up_len += (size_t)n;
            if (st->up_len >= 1024) up_reply_done();
        } else if (n == 0) {
            up_reply_done();
        } else if (errno != EAGAIN && errno != EWOULDBLOCK) {
            up_reply_done(); /* a reset after the reply is still a reply */
        } else if (t0 - st->up_us > 60000000) { /* loading a big session takes the service a while */
            up_fail("NO ANSWER");
        }
        return;
    }
    default: return;
    }
}

/* ---------- plugin hooks ---------- */

static bool sv_start(void) {
    if (!st) {
        st = heap_caps_calloc(1, sizeof(sv_t), MALLOC_CAP_SPIRAM);
        if (!st) return false;
        st->f_sound = true;
        st->up_sock = st->up_f = -1;
    }
    bool ok = true;
#define NEED(p, n) ok = ok && ((p) || ((p) = heap_caps_calloc(1, (n), MALLOC_CAP_SPIRAM)))
    NEED(st->aps, MAXAP * sizeof(wifi_ap_record_t));
    NEED(st->ring, RING * sizeof(sv_ble_t));
    NEED(st->live[0], NLIVE * sizeof(live_t));
    NEED(st->live[1], NLIVE * sizeof(live_t));
    NEED(st->file, NFILE * sizeof(file_t));
    NEED(st->up_buf, SINK_FLUSH + 1);
    for (int k = 0; k < NSINK; k++) NEED(st->sink[k].buf, SINK_BYTES);
#undef NEED
    if (!ok) return false;
    /* as large as fits: a drive sees 10000 devices, and a full table only
     * shortens the summary */
    for (uint32_t cap = TABLE_CAP; !st->tab.e && cap >= 2048; cap /= 2) {
        st->tab.e = heap_caps_calloc(cap, sizeof(sv_dev_t), MALLOC_CAP_SPIRAM);
        st->tab.cap = st->tab.e ? cap : 0;
    }
    sv_table_clear(&st->tab);
    if (!handler) {
        esp_event_handler_register(WIFI_EVENT, WIFI_EVENT_SCAN_DONE, on_scan_done, NULL);
        handler = true;
    }
    esp_log_level_set(TAG, ESP_LOG_INFO);
    st->active = true;
    st->rec = R_OFF;
    st->err[0] = st->up_res[0] = 0;
    st->rh = st->rt = 0;
    st->ring_lost = 0;
    st->ble_errs = 0;
    st->scan_run = false;
    st->files_ok = false;
    if (st->scr == S_FIND) st->scr = S_REC;
    for (int k = 0; k < 2; k++) memset(st->live[k], 0, NLIVE * sizeof(live_t));
    net_radio_take();
    ble_session_open();
    plan_channels();
    engine_scan();
    if (net_import_conf()) ui_message("SERVER SETTINGS IMPORTED");
    st->card = sd_card_ready();
    ESP_LOGI(TAG, "table %lu, dma %u (largest %u), psram %u", (unsigned long)st->tab.cap,
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_DMA),
             (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_DMA),
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM));
    return true;
}

static void sv_stop(void) {
    if (st->eng == E_UPLOAD) up_close();
    engine_pause();
    ring_drain();
    ui_click_off();
    if (st->rec == R_ON) rec_stop(); /* BACK while recording keeps the session */
    while (st->rec == R_SUMMARY && summary_step()) vTaskDelay(1);
    st->rec = R_OFF;
    ble_session_close();
    net_radio_give();
    st->active = false;
    /* the big blocks back; sv_t stays (settings, sessions of this boot) */
    free(st->tab.e);
    st->tab.e = NULL;
    st->tab.cap = 0;
}

static void rec_start(void) {
    if (st->eng == E_UPLOAD) {
        ui_message("UPLOAD IN PROGRESS");
        return;
    }
    if (!sd_card_ready()) {
        ui_message("NO SD CARD");
        return;
    }
    int64_t t = 0, now = now_us();
    bool fresh = net_clock(&t, NULL) && now - t < SYNC_OLD_US;
    if (net_have() && !fresh) { /* the time first: rows without a clock cannot be dated later */
        engine_pause();
        ble_session_close();
        st->eng = E_SYNC;
        st->rec = R_SYNC;
        st->sync_us = now;
        net_up();
    } else {
        rec_open();
    }
}

static void sync_end(void) {
    net_down();
    ble_session_open();
    engine_scan();
    rec_open();
}

static bool sv_plan(plug_capture_t *c) {
    (void)c;
    int64_t now = now_us();
    ring_drain();
    if (st->eng != E_UPLOAD) {
        ble_session_poll();
        poll_phone();
    }
    switch (st->eng) {
    case E_WIFI: wifi_step(now); break;
    case E_BLE: ble_step(now); break;
    case E_FIND: find_step(now); break;
    case E_SYNC: {
        int64_t t = 0;
        net_state_t ns = net_poll();
        bool fresh = net_clock(&t, NULL) && t >= st->sync_us;
        if (fresh || ns == NET_FAILED || now - st->sync_us > SYNC_US) sync_end();
        break;
    }
    case E_UPLOAD: upload_step(now); break;
    }
    if (st->rec == R_ON) {
        log_ntp();
        bool due = now - st->flush_us > FLUSH_US;
        for (int k = 0; k < NSINK && !due; k++) due = st->sink[k].fill > SINK_FLUSH;
        if (due) { /* one file per step */
            sink_flush(&st->sink[st->sink_i]);
            st->sink_i = (st->sink_i + 1) % NSINK;
            if (!st->sink_i) st->flush_us = now;
        }
    } else if (st->rec == R_SUMMARY) {
        summary_step();
    }
    return false;
}

static void sv_process(const uint32_t *w, const plug_capture_t *c, int64_t t) {
    (void)w, (void)c, (void)t;
}

/* ---------- drawing ---------- */

#define BTN_Y0  208
#define ROW_Y0  42
#define ROW_H   20
#define NROW    7
#define STRIP_Y 184

enum {
    ID_TAB = 1,   /* 1..5 */
    ID_ROW = 10,  /* 10..16 */
    ID_PREV = 20, ID_NEXT, ID_REC, ID_MODE, ID_UPALL, ID_CANCEL, ID_FBACK, ID_FRESET, ID_FSOUND, ID_RESCAN, ID_SKIP,
};

static uint16_t red(void) { return ui_rgb(240, 70, 60); }
static uint16_t green(void) { return ui_rgb(40, 200, 90); }
static uint16_t amber(void) { return ui_rgb(240, 200, 40); }

/* what the 5x7 font has, the rest as '?' */
static void ascii(char *b, size_t n, const char *s, size_t max) {
    size_t k = 0;
    for (; *s && k + 1 < n && k < max; s++) {
        unsigned char c = (unsigned char)*s;
        if ((c & 0xC0) == 0x80) continue; /* UTF-8 continuation */
        b[k++] = c >= 0x20 && c < 0x7f ? (char)c : '?';
    }
    b[k] = 0;
}

static void tabs(void) {
    static const char *const l[] = {"REC", "WIFI", "BLE", "CHAN", "CARD"};
    for (int i = 0; i < 5; i++)
        ui_button(i * 64 + 1, BTN_Y0 + 1, (i + 1) * 64 - 1, UI_H, ID_TAB + i, st->scr == i, l[i]);
}

static void fmt_hms(char *b, size_t n, int64_t us) {
    unsigned s = (unsigned)(us / 1000000);
    snprintf(b, n, "%u:%02u:%02u", s / 3600, s / 60 % 60, s % 60);
}

/* the line under the tool's name, on every screen */
static void header(void) {
    char b[48], t[16];
    if (st->rec == R_ON) {
        fmt_hms(t, sizeof(t), now_us() - st->rec_us);
        snprintf(b, sizeof(b), "REC %04u %s", st->no, t);
        ui_text(64, 15, 1, red(), b);
    } else {
        ui_text(64, 15, 1, st->eng == E_UPLOAD ? ui_col.accent : ui_col.dim,
                st->eng == E_UPLOAD     ? "UPLOADING"
                : st->rec == R_SYNC     ? "SETTING THE CLOCK"
                : st->rec == R_SUMMARY  ? "SAVING"
                                        : "NOT RECORDING");
    }
}

static void phase_text(char *b, size_t n) {
    int c = st->chan_i < st->nchan ? st->chan[st->chan_i] : 0;
    switch (st->eng) {
    case E_WIFI: snprintf(b, n, "WI-FI CH %u", index_chan(c)); break;
    case E_BLE: snprintf(b, n, "BLUETOOTH LE"); break;
    case E_FIND: snprintf(b, n, "FINDING"); break;
    case E_SYNC: snprintf(b, n, "CLOCK OVER WI-FI"); break;
    default: snprintf(b, n, "UPLOAD"); break;
    }
}

static void line(int i, const char *name, const char *val, uint16_t col) {
    ui_text(6, 74 + i * 14, 1, ui_col.dim, name);
    ui_text(60, 74 + i * 14, 1, col, val);
}

static void build_rec(void) {
    char b[64], t[24];
    if (st->rec == R_ON) {
        fmt_hms(t, sizeof(t), now_us() - st->rec_us);
        snprintf(b, sizeof(b), "SESSION %04u  %s", st->no, t);
        ui_text(6, 34, 2, red(), b);
    } else if (st->rec == R_SYNC) {
        ui_text(6, 34, 2, amber(), "CLOCK FIRST...");
        ui_text(6, 54, 1, ui_col.dim, "JOINING WI-FI TO SET THE CLOCK");
    } else if (st->rec == R_SUMMARY) {
        snprintf(b, sizeof(b), "SAVING %u%%", st->tab.cap ? (unsigned)(st->sum_i * 100ull / st->tab.cap) : 0);
        ui_text(6, 34, 2, amber(), b);
    } else {
        ui_text(6, 34, 2, ui_col.text, "READY");
        ui_text(6, 54, 1, ui_col.dim, "LISTENING, NOTHING IS SAVED YET");
    }
    if (st->err[0]) ui_text(6, 54, 1, red(), st->err);
    else if (st->rec == R_ON && st->tab.dropped) ui_text(6, 54, 1, amber(), "DEVICE LIST FULL: SUMMARY SHORTENED");

    bool rec = st->rec == R_ON;
    if (rec) snprintf(b, sizeof(b), "%lu R / %lu AP", (unsigned long)st->rows[K_WIFI], (unsigned long)st->tab.n[SV_WIFI]);
    else snprintf(b, sizeof(b), "%lu AP", (unsigned long)st->tab.n[SV_WIFI]);
    line(0, "WI-FI", b, ui_col.text);
    if (rec) snprintf(b, sizeof(b), "%lu R / %lu DEV", (unsigned long)st->rows[K_BLE], (unsigned long)st->tab.n[SV_BLE]);
    else snprintf(b, sizeof(b), "%lu DEV", (unsigned long)st->tab.n[SV_BLE]);
    if (st->ble_errs) snprintf(b + strlen(b), sizeof(b) - strlen(b), " (%lu ERR)", (unsigned long)st->ble_errs);
    line(1, "BLE", b, st->ble_errs ? red() : ui_col.text);
    phase_text(b, sizeof(b));
    line(2, "NOW", b, ui_col.text);
    snprintf(b, sizeof(b), "%lu%s", (unsigned long)st->sweeps, st->scan_errs ? " (SOME FAILED)" : "");
    line(3, "ROUNDS", b, ui_col.text);
    time_t now = time(NULL);
    if (now > PLAUSIBLE) {
        struct tm tm;
        localtime_r(&now, &tm);
        snprintf(b, sizeof(b), "%02d:%02d:%02d", tm.tm_hour, tm.tm_min, tm.tm_sec);
        line(4, "CLOCK", b, net_clock(NULL, NULL) || st->have_phone ? green() : amber());
    } else {
        line(4, "CLOCK", "NOT SET", red());
    }
    if (rec) {
        snprintf(b, sizeof(b), "%lu IN THE FILE", (unsigned long)st->anchors);
        line(5, "TIME", b, st->anchors ? green() : red());
    } else {
        line(5, "TIME", net_have() ? "SET BY WI-FI AT START" : "SET UP WI-FI OR A PHONE", ui_col.dim);
    }
    ble_status_text(t, sizeof(t));
    snprintf(b, sizeof(b), "%s%s", ble_connected() ? "CONNECTED, " : "", t);
    if (rec && st->rows[K_GPS]) snprintf(b, sizeof(b), "%s, %lu POS", t, (unsigned long)st->rows[K_GPS]);
    line(6, "PHONE", b, ble_connected() ? green() : ui_col.dim);
    if (rec) {
        uint32_t w = 0, lost = st->ring_lost;
        for (int k = 0; k < NSINK; k++) w += st->sink[k].written, lost += st->sink[k].lost;
        snprintf(b, sizeof(b), "%lu KB%s", (unsigned long)(w / 1024), lost ? ", SOME ROWS LOST" : "");
        line(7, "CARD", b, lost ? amber() : ui_col.text);
    } else {
        line(7, "CARD", st->card ? "READY" : "NONE", st->card ? ui_col.text : red());
    }
    line(8, "LISTEN", mode_name[st->mode], ui_col.text);

    if (st->rec == R_SYNC) ui_button(214, 72, 316, 130, ID_SKIP, false, "SKIP");
    else if (st->rec != R_SUMMARY)
        ui_button(214, 72, 316, 130, ID_REC, rec, rec ? now_us() - st->stop_tap_us < 3000000 ? "SURE?" : "STOP" : "START");
    if (st->rec != R_SYNC) ui_button(214, 140, 316, 172, ID_MODE, false, "LISTEN TO");
    tabs();
}

static int cmp_live(const void *a, const void *b, const live_t *l) {
    return l[*(const int16_t *)b].ema_x16 - l[*(const int16_t *)a].ema_x16;
}

static const int64_t drop_us[2] = {60000000, 30000000}, dim_us[2] = {20000000, 8000000};

static void order_lists(void) {
    int64_t now = now_us();
    if (now - st->order_us < 1000000) return; /* rows stay put under the finger */
    st->order_us = now;
    for (int k = 0; k < 2; k++) {
        const live_t *l = st->live[k];
        int n = 0;
        for (int i = 0; i < NLIVE; i++) {
            if (!l[i].used || now - l[i].last_us > drop_us[k]) continue;
            int16_t v = (int16_t)i;
            int j = n++;
            for (; j > 0 && cmp_live(&st->order[k][j - 1], &v, l) > 0; j--) st->order[k][j] = st->order[k][j - 1];
            st->order[k][j] = v;
        }
        st->norder[k] = n;
        if (st->top[k] >= n) st->top[k] = n ? (n - 1) / NROW * NROW : 0;
    }
}

static void live_name(int k, const live_t *l, char *b, size_t n, size_t max) {
    if (l->label[0]) {
        ascii(b, n, l->label, max);
    } else if (k == SV_WIFI) {
        snprintf(b, n, "(HIDDEN) ..%02X%02X", l->mac[4], l->mac[5]);
    } else {
        const char *co = sv_company_name(l->company);
        if (co) snprintf(b, n, "%s ..%02X%02X", co, l->mac[4], l->mac[5]);
        else if (l->company != SV_NO_COMPANY) snprintf(b, n, "ID %04X ..%02X%02X", (unsigned)l->company, l->mac[4], l->mac[5]);
        else snprintf(b, n, "..%02X%02X%02X", l->mac[3], l->mac[4], l->mac[5]);
    }
}

static void build_list(int k) {
    char b[64];
    int64_t now = now_us();
    order_lists();
    snprintf(b, sizeof(b), k == SV_WIFI ? "%d ACCESS POINTS NOW - TAP ONE TO FIND IT" : "%d BLE DEVICES NOW - TAP ONE TO FIND IT",
             st->norder[k]);
    ui_text(4, 30, 1, ui_col.dim, b);
    for (int r = 0; r < NROW && st->top[k] + r < st->norder[k]; r++) {
        const live_t *l = &st->live[k][st->order[k][st->top[k] + r]];
        int y = ROW_Y0 + r * ROW_H;
        uint16_t col = now - l->last_us > dim_us[k] ? ui_col.dim : ui_col.text;
        ui_hit(0, y, UI_W, y + ROW_H, ID_ROW + r);
        live_name(k, l, b, sizeof(b), 24);
        ui_text(6, y + 6, 1, col, b);
        if (k == SV_WIFI) snprintf(b, sizeof(b), "CH%u %s", l->ch, sv_auth_name(l->auth));
        else snprintf(b, sizeof(b), "%s %lu", l->addr_type & 1 ? "RND" : "PUB", (unsigned long)l->hits);
        ui_text(160, y + 6, 1, ui_col.dim, b);
        int lv = l->ema_x16 / 16;
        snprintf(b, sizeof(b), "%d", lv);
        ui_text(264 - ui_text_width(b, 1), y + 6, 1, col, b);
        int p = percent(l->ema_x16);
        ui_rect(268, y + 5, 268 + 1 + p * 46 / 100, y + 14, now - l->last_us > dim_us[k] ? ui_col.grid : ui_heat(60 + p * 195 / 100),
                false, 0);
    }
    if (!st->norder[k]) ui_text_center(UI_W / 2, 100, 1, ui_col.dim, "LISTENING...");
    snprintf(b, sizeof(b), "%d-%d OF %d", st->norder[k] ? st->top[k] + 1 : 0,
             st->top[k] + NROW < st->norder[k] ? st->top[k] + NROW : st->norder[k], st->norder[k]);
    ui_text_center(UI_W / 2, STRIP_Y + 8, 1, ui_col.dim, b);
    ui_button(2, STRIP_Y, 100, STRIP_Y + 22, ID_PREV, false, "UP");
    ui_button(220, STRIP_Y, UI_W - 2, STRIP_Y + 22, ID_NEXT, false, "DOWN");
    tabs();
}

static void build_chan(void) {
    char b[32];
    ui_text(4, 30, 1, ui_col.dim, "ACCESS POINTS PER CHANNEL, LAST ROUND");
    for (int band = 0; band < 2; band++) {
        int n = band ? NCH5 : NCH24, i0 = band ? NCH24 : 0, w = band ? 12 : 23, x0 = band ? 12 : 12;
        int base = band ? 192 : 112, hmax = 44;
        ui_text(4, base - hmax - 18, 1, ui_col.accent, band ? "5 GHZ" : "2.4 GHZ");
        int max = 4;
        for (int i = 0; i < n; i++)
            if (st->ap_n[i0 + i] > max) max = st->ap_n[i0 + i];
        for (int i = 0; i < n; i++) {
            int c = i0 + i, x = x0 + i * w;
            if (st->chan_state[c] != 1) { /* not listened to: hollow, never "quiet" */
                ui_rect(x, base - 8, x + w - 2, base, ui_col.bg, true, ui_col.grid);
            } else {
                int h = st->ap_n[c] * hmax / max;
                if (st->ap_n[c] && h < 3) h = 3;
                ui_rect(x, base - (h ? h : 1), x + w - 2, base, h ? ui_heat(60 + percent(st->ap_max[c] * 16) * 195 / 100) : ui_col.grid,
                        false, 0);
            }
            if (st->ap_n[c]) {
                snprintf(b, sizeof(b), "%u", st->ap_n[c]);
                ui_text_center(x + w / 2 - 1, base - st->ap_n[c] * hmax / max - 10, 1, ui_col.text, b);
            }
            if (!band || i % 4 == 0) {
                snprintf(b, sizeof(b), "%u", index_chan(c));
                ui_text_center(x + w / 2 - 1, base + 3, 1, ui_col.dim, b);
            }
        }
    }
    tabs();
}

static void fmt_size(char *b, size_t n, int32_t v) {
    if (v < 0) b[0] = 0;
    else if (v < 1024 * 1024) snprintf(b, n, "%ld KB", (long)(v + 1023) / 1024);
    else snprintf(b, n, "%ld.%ld MB", (long)v / 1048576, (long)(v % 1048576) * 10 / 1048576);
}

static void build_files(void) {
    char b[64], s[16];
    if (st->eng == E_UPLOAD) {
        ui_text(6, 60, 2, ui_col.accent, "UPLOADING");
        ui_text(6, 88, 1, ui_col.text, st->up_msg);
        if (st->up >= U_SEND && st->up_size) {
            int p = (int)(st->up_sent * 100ull / st->up_size);
            ui_rect(6, 104, 314, 120, ui_col.panel, true, ui_col.border);
            ui_rect(8, 106, 8 + p * 304 / 100, 118, ui_col.accent, false, 0);
        }
        int n = snprintf(b, sizeof(b), "%d SENT", st->up_done_n);
        if (st->up_all && st->nrefused) snprintf(b + n, sizeof(b) - n, ", %d REFUSED", st->nrefused);
        ui_text(6, 130, 1, ui_col.dim, b);
        ui_button(110, STRIP_Y, 210, STRIP_Y + 22, ID_CANCEL, false, "CANCEL");
        tabs();
        return;
    }
    if (!st->files_ok) files_read();
    int wait = 0;
    for (int i = 0; i < st->nfile; i++) wait += to_send(&st->file[i]);
    if (!st->card) snprintf(b, sizeof(b), "NO SD CARD");
    else snprintf(b, sizeof(b), "%d SESSIONS, %d TO SEND", st->nfile, wait);
    ui_text(4, 30, 1, st->card ? ui_col.dim : red(), b);
    if (st->up_res[0]) ui_text(UI_W - 4 - ui_text_width(st->up_res, 1), 30, 1, st->up_bad ? red() : green(), st->up_res);
    bool looked = false;
    for (int r = 0; r < NROW && st->file_top + r < st->nfile; r++) {
        file_t *f = &st->file[st->file_top + r];
        int y = ROW_Y0 + r * ROW_H;
        bool cur = st->rec != R_OFF && f->no == st->no;
        if (f->bytes < 0 && !cur && !looked) { /* one per frame: the card is slow */
            f->bytes = file_bytes(f->no);
            looked = true;
        }
        snprintf(b, sizeof(b), "%04u", f->no);
        ui_text(8, y + 6, 1, ui_col.text, b);
        fmt_size(s, sizeof(s), cur ? -1 : f->bytes);
        ui_text(60, y + 6, 1, ui_col.dim, s);
        bool no = to_send(f) && is_refused(f->no), all = f->sent && !to_send(f);
        const char *t = cur ? "RECORDING" : all ? "SENT" : no ? "REFUSED" : f->sent ? "GPS TO SEND" : f->complete ? "TO SEND" : "CUT SHORT";
        ui_text(130, y + 6, 1, cur || no ? red() : all ? green() : f->complete ? ui_col.text : ui_col.dim, t);
        if (f->complete && !cur) ui_button(226, y + 1, 314, y + ROW_H - 1, ID_ROW + r, false, all ? "SEND AGAIN" : "SEND");
    }
    if (st->card && !st->nfile) ui_text_center(UI_W / 2, 100, 1, ui_col.dim, "NOTHING RECORDED YET");
    ui_button(2, STRIP_Y, 78, STRIP_Y + 22, ID_PREV, false, "NEWER");
    ui_button(82, STRIP_Y, 158, STRIP_Y + 22, ID_NEXT, false, "OLDER");
    if (wait) ui_button(162, STRIP_Y, UI_W - 2, STRIP_Y + 22, ID_UPALL, true, "UPLOAD ALL");
    tabs();
}

#define TR_X0 24
#define TR_Y0 158
#define TR_Y1 204

static void build_find(void) {
    char b[64];
    int64_t now = now_us();
    bool lost = find_lost(now);
    ascii(b, sizeof(b), st->f_label, 32);
    ui_text(4, 30, 1, ui_col.accent, b);
    if (st->f_ble) snprintf(b, sizeof(b), "BLE");
    else snprintf(b, sizeof(b), "CH %u", st->f_ch);
    ui_text(UI_W - 4 - ui_text_width(b, 1), 30, 1, ui_col.dim, b);
    snprintf(b, sizeof(b), "%02X:%02X:%02X:%02X:%02X:%02X%s", st->f_mac[0], st->f_mac[1], st->f_mac[2], st->f_mac[3],
             st->f_mac[4], st->f_mac[5], st->rec == R_ON ? "   RECORDING WAITS" : "");
    ui_text(4, 42, 1, st->rec == R_ON ? amber() : ui_col.dim, b);
    if (st->f_have) snprintf(b, sizeof(b), "%ld DBM", (long)(st->f_ema - 8) / 16);
    else snprintf(b, sizeof(b), "-- DBM");
    ui_text(6, 56, 4, lost ? ui_col.dim : ui_col.text, b);
    if (st->f_peak_ok) snprintf(b, sizeof(b), "PEAK %ld", (long)(st->f_peak - 8) / 16);
    else snprintf(b, sizeof(b), "PEAK --");
    ui_text(UI_W - 4 - ui_text_width(b, 1), 58, 1, ui_col.dim, b);
    snprintf(b, sizeof(b), "%lu HEARD", (unsigned long)st->f_hits);
    ui_text(UI_W - 4 - ui_text_width(b, 1), 70, 1, ui_col.dim, b);
    /* warmer / colder: against a second or two ago, as single readings jump 5 dB standing still */
    const char *w = "STEADY";
    uint16_t wc = amber();
    int d = 0;
    bool hd = st->tr_n > FIND_RING;
    if (hd) {
        int back = (st->tr_head + FIND_TRACE - 1 - FIND_RING) % FIND_TRACE;
        d = st->f_ema - st->trace[back] * 16;
    }
    if (lost) w = "SEARCHING", wc = ui_col.dim;
    else if (!hd) wc = ui_col.dim;
    else if (d > FIND_DB_X16) w = "WARMER", wc = green();
    else if (d < -FIND_DB_X16) w = "COLDER", wc = red();
    int p = st->f_have ? percent(st->f_ema) : 0;
    ui_rect(6, 92, 314, 120, ui_col.panel, true, ui_col.border);
    if (p) ui_rect(8, 94, 8 + p * 304 / 100, 118, wc, false, 0);
    if (st->f_peak_ok) {
        int x = 8 + percent(st->f_peak) * 304 / 100;
        ui_rect(x, 89, x + 2, 123, ui_col.peak, false, 0);
    }
    ui_text(6, 128, 3, wc, w);
    if (hd && !lost) {
        snprintf(b, sizeof(b), "%+d DB", d / 16);
        ui_text(UI_W - 4 - ui_text_width(b, 2), 132, 2, ui_col.dim, b);
    }
    ui_text(2, TR_Y0, 1, ui_col.dim, "-30");
    ui_text(2, TR_Y1 - 8, 1, ui_col.dim, "-99");
    ui_button(1, BTN_Y0 + 1, 105, UI_H, ID_FBACK, false, "BACK");
    ui_button(107, BTN_Y0 + 1, 212, UI_H, ID_FRESET, false, "RESET");
    ui_button(214, BTN_Y0 + 1, UI_W - 1, UI_H, ID_FSOUND, st->f_sound, "SOUND");
}

static void sv_build(void) {
    header();
    switch (st->scr) {
    case S_REC: build_rec(); break;
    case S_WIFI: build_list(SV_WIFI); break;
    case S_BLE: build_list(SV_BLE); break;
    case S_CHAN: build_chan(); break;
    case S_FILES: build_files(); break;
    default: build_find(); break;
    }
}

static void sv_render_row(int y, uint16_t *row) {
    uint16_t c = y >= BTN_Y0 ? ui_col.tool : ui_col.bg;
    for (int x = 0; x < UI_W; x++) row[x] = c;
    if (st->scr == S_FIND && y >= TR_Y0 && y <= TR_Y1) { /* the last 96 readings, 3 px each */
        for (int x = TR_X0; x < TR_X0 + FIND_TRACE * 3; x++) row[x] = ui_col.panel;
        for (int i = 0; i < st->tr_n; i++) {
            int s = st->trace[(st->tr_head + FIND_TRACE - st->tr_n + i) % FIND_TRACE];
            if (s == -128) continue;
            int top = TR_Y1 - percent(s * 16) * (TR_Y1 - TR_Y0) / 100;
            if (y < top) continue;
            int x = TR_X0 + (FIND_TRACE - st->tr_n + i) * 3;
            uint16_t col = y < top + 2 ? ui_col.line : ui_col.fill;
            row[x] = row[x + 1] = col;
        }
    }
}

/* ---------- taps ---------- */

static void sv_tap(int id, int x, int y) {
    (void)x, (void)y;
    int64_t now = now_us();
    if (st->scr == S_FIND) {
        if (id == ID_FBACK) find_end();
        else if (id == ID_FRESET) find_clear();
        else if (id == ID_FSOUND) {
            st->f_sound = !st->f_sound;
            if (!st->f_sound) ui_click_off();
        }
        return;
    }
    if (id >= ID_TAB && id < ID_TAB + 5) {
        st->scr = id - ID_TAB;
        st->order_us = 0;
        if (st->scr == S_FILES && st->eng != E_UPLOAD) st->files_ok = false;
        return;
    }
    switch (id) {
    case ID_REC:
        if (st->rec == R_OFF) {
            rec_start();
        } else if (st->rec == R_ON) {
            if (now - st->stop_tap_us < 3000000) {
                st->stop_tap_us = 0;
                rec_stop();
            } else {
                st->stop_tap_us = now;
            }
        }
        return;
    case ID_SKIP:
        if (st->rec == R_SYNC) sync_end();
        return;
    case ID_MODE:
        st->mode = (st->mode + 1) % NMODE;
        plan_channels();
        if (st->eng == E_WIFI || st->eng == E_BLE) engine_scan();
        return;
    case ID_UPALL: upload_begin(0); return;
    case ID_CANCEL:
        if (st->eng == E_UPLOAD) up_finish("CANCELLED", true);
        return;
    case ID_PREV:
    case ID_NEXT: {
        int *top = st->scr == S_FILES ? &st->file_top : &st->top[st->scr == S_BLE];
        int n = st->scr == S_FILES ? st->nfile : st->norder[st->scr == S_BLE];
        if (id == ID_PREV) *top = *top >= NROW ? *top - NROW : 0;
        else if (*top + NROW < n) *top += NROW;
        return;
    }
    default: break;
    }
    if (id >= ID_ROW && id < ID_ROW + NROW) {
        int r = id - ID_ROW;
        if (st->scr == S_FILES) {
            if (st->file_top + r < st->nfile) upload_begin(st->file[st->file_top + r].no);
        } else if (st->scr == S_WIFI || st->scr == S_BLE) {
            int k = st->scr == S_BLE;
            if (st->top[k] + r >= st->norder[k]) return;
            if (st->eng == E_UPLOAD || st->eng == E_SYNC) ui_message("RADIO BUSY");
            else find_begin(k, &st->live[k][st->order[k][st->top[k] + r]]);
        }
    }
}

static size_t sv_state_save(uint8_t *b, size_t n) {
    if (n < 4) return 0;
    b[0] = 1;
    b[1] = (uint8_t)(st->scr == S_FIND ? st->back_scr : st->scr);
    b[2] = (uint8_t)st->mode;
    b[3] = st->f_sound;
    return 4;
}

static void sv_state_load(const uint8_t *b, size_t n) {
    if (n < 4 || b[0] != 1) return;
    if (b[1] < S_FIND) st->scr = b[1];
    if (b[2] < NMODE) st->mode = b[2];
    st->f_sound = b[3] != 0;
    plan_channels();
    engine_scan();
}

/* USB "survey": counts only, no names or addresses */
void survey_usb(void) {
    if (!st || !st->active) {
        printf("CYD-SV not running\n");
        return;
    }
    char ph[24];
    phase_text(ph, sizeof(ph));
    printf("CYD-SV scr %d mode %d phase '%s' rec %d no %u rows %lu/%lu/%lu/%lu unique %lu/%lu dropped %lu ring_lost %lu "
           "rounds %lu errs %lu/%lu anchors %lu card %d err '%s' find_hits %lu ema %ld live %d/%d up %d '%s' res '%s' conn %d "
           "dma %u largest %u min %u psram %u\n",
           st->scr, st->mode, ph, st->rec, st->no, (unsigned long)st->rows[0], (unsigned long)st->rows[1],
           (unsigned long)st->rows[2], (unsigned long)st->rows[3], (unsigned long)st->tab.n[0],
           (unsigned long)st->tab.n[1], (unsigned long)st->tab.dropped, (unsigned long)st->ring_lost,
           (unsigned long)st->sweeps, (unsigned long)st->scan_errs, (unsigned long)st->ble_errs, (unsigned long)st->anchors, st->card, st->err,
           (unsigned long)st->f_hits, (long)st->f_ema / 16, st->norder[0], st->norder[1], st->up, st->up_msg, st->up_res,
           ble_connected(), (unsigned)heap_caps_get_free_size(MALLOC_CAP_DMA),
           (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_DMA),
           (unsigned)heap_caps_get_minimum_free_size(MALLOC_CAP_DMA),
           (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM));
    printf("CYD-SVC");
    for (int i = 0; i < NCH; i++)
        if (st->chan_state[i])
            printf(" %u:%s%u/%ums", index_chan(i), st->chan_state[i] == 2 ? "x" : "", st->ap_n[i], st->dwell_ms[i]);
    printf(" round %lu ms", (unsigned long)st->round_ms);
    printf("\n");
}

const plugin_t plugin_survey = {
    .name = "SURVEY",
    .note = "LOG WI-FI + BLE",
    .frame_us = 30000,
    .start = sv_start,
    .stop = sv_stop,
    .plan = sv_plan,
    .process = sv_process,
    .build = sv_build,
    .render_row = sv_render_row,
    .tap = sv_tap,
    .state_save = sv_state_save,
    .state_load = sv_state_load,
    .no_link = true,
};
