/* WI-FI WATCH: keep an eye on one Wi-Fi network and, when it drops, say why.
 *
 * Pick a network from a scan. The tool then sits on the router's channel and
 * watches it from three sides at once:
 *
 *   air     the chip's Wi-Fi receiver in promiscuous mode: the router's beacons
 *           (about 10 a second: are they still coming, how strong), the BSS
 *           load the router announces, channel switch announcements (CSA, as
 *           after a DFS radar hit), deauthentication / disassociation frames
 *           (who was thrown off, reason code, and whether the frame really
 *           came from the router: its signal and sequence number against the
 *           beacons'), and how many of the network's data frames are retries.
 *   rf      SDR snapshots of the 20 MHz channel between Wi-Fi frames: how much
 *           of the time the channel is busy, how much of that is not Wi-Fi
 *           (narrow or odd-shaped bursts: microwave ovens, cameras, baby
 *           monitors) and whether the noise floor rose.
 *   link    with the password: the chip joins the network like a phone does and
 *           pings the router (the LAN) and two internet addresses, so a dead
 *           internet line shows apart from a Wi-Fi problem.
 *
 * Everything is kept per second for the last 10 minutes (and coarser for 2
 * hours). When the network goes down, the outage is followed until it is back
 * for 3 s, then classified from what was seen just before and during it, and
 * stored with its evidence (screen, USB "wifiwatch", evidence log
 * wifi_watch.csv). Kicks of other devices by the router are noted too. */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

#include "esp_event.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_sntp.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/idf_additions.h"
#include "freertos/task.h"
#include "lwip/inet_chksum.h"
#include "lwip/sockets.h"
#include "nvs.h"

#include "cyd_ble.h"
#include "cyd_plugin.h"

static const char *TAG = "ww";

/* local time for the screen and the log (the board has no time zone setting) */
#define WW_TZ "PST8PDT,M3.2.0,M11.1.0"

/* ---------- tuning ---------- */

#define TICK_US        100000   /* state check */
#define PAUSE_US       400000   /* a longer gap between ticks: the loop was busy (USB, screenshot) */
#define BEACON_LOST_US 1100000  /* ~10 beacons missed: the router is not heard */
/* Joined, the Wi-Fi driver hands only some of its own router's beacons (2-3 a
 * second, measured) to the promiscuous callback: there the link and the pings
 * tell whether it works, and the beacons only need to come now and then. */
#define BEACON_LOST_JOINED_US 3000000
#define RELOCATE_US    6000000  /* listen-only: look for the router on other channels */
#define RECOVER_US     3000000  /* back up this long: the outage is over */
#define RF_EVERY_US    500000   /* SDR snapshot of the channel */
#define RF_FAST_US     120000   /* ... while the network is down */
#define PRE_US         4000000  /* evidence this long before an outage counts */
#define CSA_PRE_US     20000000
#define GW_EVERY_US    300000
#define NET_EVERY_US   600000   /* each of two addresses: one probe every 300 ms */
#define GW_TIMEOUT_US  900000
#define NET_TIMEOUT_US 1200000
#define GW_DOWN_LOST   2        /* consecutive lost pings */
#define NET_DOWN_LOST  2        /* ... on both internet addresses */
#define FAKE_RSSI_DB   10
#define WEAK_DBM       (-82)
#define NSEC           600      /* per-second history: 10 minutes */
#define NLONG          300      /* 2 hours in 24 s columns */
#define LONG_S         24
#define NEV            48
#define MAXAP          40
#define NPICK          24
#define RF_GAIN        60

enum { ST_NONE, ST_OK, ST_WARN, ST_DOWN };
enum { M_AIR = 1, M_LINK = 2, M_GW = 4, M_NET = 8 };
enum {
    C_UNKNOWN,
    C_CHANNEL,
    C_SILENT,
    C_FAKE,
    C_KICK_ALL,
    C_KICK_ME,
    C_INTERF,
    C_BUSY,
    C_WEAK,
    C_INTERNET,
    C_ROUTER,
    C_LINK,
    C_NOTE_KICK, /* not an outage: the router threw another device off */
    C_NOTE_CSA,  /* not an outage: channel switch announced */
    NCAUSE
};
static const char *const cause_title[NCAUSE] = {
    "CAUSE NOT CLEAR",        "ROUTER CHANGED CHANNEL", "ROUTER WENT SILENT",   "FAKE DISCONNECT FRAMES",
    "ROUTER DROPPED EVERYONE", "ROUTER DROPPED US",     "RADIO INTERFERENCE",   "CHANNEL OVERLOADED",
    "SIGNAL TOO WEAK",        "INTERNET DOWN, WI-FI OK", "ROUTER NOT ANSWERING", "WI-FI LINK DROPPED",
    "ROUTER KICKED A DEVICE", "CHANNEL SWITCH ANNOUNCED",
};

enum { SCR_SCAN, SCR_PICK, SCR_PASS, SCR_WATCH, SCR_EVENT };

/* ---------- data ---------- */

typedef struct {
    uint8_t state;      /* ST_* (worst of the second) */
    uint8_t beacons;    /* heard */
    int8_t rssi;        /* mean beacon RSSI, 0 = none */
    uint8_t util;       /* BSS load %, 255 = not announced */
    uint8_t air, other; /* SDR: busy %, not-Wi-Fi %, 255 = no snapshot */
    int8_t rise;        /* noise floor over its baseline, dB; -128 = none */
    uint8_t retry;      /* % of the network's data frames, 255 = too few */
    uint8_t gw_ok, gw_lost, net_ok, net_lost;
    uint16_t gw_rtt, net_rtt; /* worst, ms */
} sec_t;

typedef struct {
    uint32_t utc;       /* start, Unix s (0 = clock unknown) */
    uint32_t up_s;      /* start, uptime s */
    uint16_t dur_ds;    /* tenths of a second, 0 = a note */
    uint8_t cause, mask, first, ch, new_ch, csa_ch;
    uint16_t gap_ds;    /* longest silence of the router's beacons */
    uint8_t kick_all, kick_me, fake, kick_other;
    uint16_t reason;    /* 802.11 reason code of the kick */
    uint16_t sta_reason; /* our own link's disconnect reason (ESP) */
    int8_t rssi_before, rssi_min;
    uint8_t air_before, air_during, other_during, util_before, util_during, retry_during;
    int8_t rise;
    uint16_t gw_lost, net_lost, rtt_max;
    uint8_t mac[3];     /* the kicked device (notes) */
} ev_t;

typedef struct {
    int64_t t_us;
    uint8_t sub, to; /* to: 0 broadcast, 1 us, 2 another device, 3 the router (a device leaving) */
    uint8_t from_ap, prot;
    uint16_t reason, seq;
    int8_t rssi;
    uint8_t mac[3];
} kick_t;

/* written by the Wi-Fi task (promiscuous callback) */
typedef struct {
    volatile bool on;
    volatile int64_t mute_until_us; /* test: beacons ignored until then */
    uint8_t bssid[6], me[6];
    volatile int64_t last_beacon_us;
    volatile uint32_t beacons, rssi_n;
    volatile int32_t rssi_sum;
    volatile int8_t rssi_last;
    volatile uint16_t beacon_seq, beacon_tu;
    volatile uint8_t util;  /* 0..255, BSS load */
    volatile bool util_seen;
    volatile uint8_t csa_ch;
    volatile int64_t csa_us;
    volatile uint32_t data, retry;
    kick_t dl[16];
    volatile uint32_t dl_n;
} air_t;

/* ping targets, written by the ping task */
enum { T_GW, T_N1, T_N2, NT };
typedef struct {
    volatile uint32_t addr; /* network order, 0 = unused */
    uint32_t every_us, timeout_us;
    int64_t next_us, sent_us;
    uint16_t seq;
    volatile bool pending, answered;
    volatile uint32_t sent, ok, lost;
    volatile uint8_t consec;
    volatile uint16_t rtt_ms, rtt_max_ms;
} ptarget_t;
typedef struct {
    volatile bool run;
    ptarget_t t[NT];
} ping_t;

typedef struct {
    char ssid[33];
    uint8_t bssid[6];
    uint8_t ch, nodes, auth;
    int8_t rssi;
} pick_t;

typedef struct {
    uint32_t magic;
    char ssid[33];
    uint8_t bssid[6];
    uint8_t ch;
    uint8_t passive;
    char pw[65];
} saved_t;
/* st->net is the network being watched; NVS keeps it only once it is known to
 * work: listen-only at once, a joined network after its first IP address (a
 * wrong password never replaces a working one) */
#define SAVED_MAGIC 0x57573031u /* "WW01" */

typedef struct {
    int scr;
    bool active;
    /* target */
    saved_t net;
    bool passive;
    uint8_t ap_ch;
    /* scan */
    volatile bool scan_done;
    bool scanning, relocating;
    int64_t scan_us, relocate_us;
    wifi_ap_record_t *aps;
    pick_t pick[NPICK];
    int npick, pick_top;
    /* keyboard */
    char pw[65];
    int layer;
    /* link */
    esp_netif_t *netif;
    volatile bool sta_assoc, sta_ip;
    volatile uint8_t conn_ch;
    volatile uint16_t disc_reason;
    volatile uint32_t disc_n;
    int64_t connect_us;
    bool ever_up, wrong_pw;
    uint32_t disc_seen;
    /* watch */
    int64_t watch_us, last_tick_us, resume_us, check_us;
    bool down;
    uint8_t mask_now;
    int64_t down_us, ok_since_us;
    ev_t cur;
    uint32_t dl_seen;
    int64_t kick_all_us, kick_me_us, fake_us, last_note_us;
    uint16_t kick_reason;
    int8_t rssi_ema;
    bool rssi_ema_ok;
    /* rf */
    bool rf_on;
    int64_t rf_last_us;
    uint32_t rf_caps;
    int32_t floor_x16[16];
    int32_t base_x16; /* quiet level baseline, quarter dB x 16 */
    uint32_t a_segs, a_busy, a_other;
    int a_rise;
    /* seconds */
    int64_t sec_no;   /* current second (uptime) */
    uint8_t sec_state;
    uint32_t p_beacons, p_rssi_n, p_data, p_retry, p_ok[NT], p_lost[NT];
    int32_t p_rssi_sum;
    sec_t sec[NSEC];
    uint32_t nsec;
    uint8_t lstate[NLONG], lair[NLONG];
    int64_t long_no;
    /* events */
    ev_t ev[NEV];
    uint32_t nev;
    uint32_t drops;
    uint16_t longest_ds;
    int ev_view;
    /* drawing */
    bool long_view;
    uint16_t tl_col[300], rf_col[300];
} ww_t;

static ww_t *st;
static air_t *air;
static ping_t *pg;
static bool handlers_done, sntp_done;
static wifi_band_mode_t band_keep = WIFI_BAND_MODE_2G_ONLY;
static TaskHandle_t ping_h;

/* ---------- helpers ---------- */

static int64_t now_us(void) {
    return esp_timer_get_time();
}

static int64_t beacon_lost_us(void) {
    return st->passive ? BEACON_LOST_US : BEACON_LOST_JOINED_US;
}

static unsigned ch_mhz(unsigned ch) {
    return ch <= 14 ? (ch == 14 ? 2484 : 2407 + 5 * ch) : 5000 + 5 * ch;
}

static bool is_dfs(unsigned ch) {
    return ch >= 52 && ch <= 144;
}

static uint32_t utc_now(void) {
    time_t t = time(NULL);
    if (t > 1700000000) return (uint32_t)t;
    return gps_utc_now();
}

/* "19:42:05" local, or "UP 1:23:45" when the clock is unknown */
static void fmt_when(char *b, size_t n, uint32_t utc, uint32_t up_s) {
    if (utc) {
        time_t t = utc;
        struct tm tm;
        localtime_r(&t, &tm);
        snprintf(b, n, "%02d:%02d:%02d", tm.tm_hour, tm.tm_min, tm.tm_sec);
    } else {
        snprintf(b, n, "UP %u:%02u:%02u", (unsigned)(up_s / 3600 % 10000), (unsigned)(up_s / 60 % 60),
                 (unsigned)(up_s % 60));
    }
}

static void fmt_dur(char *b, size_t n, uint32_t ds) {
    if (ds < 600)
        snprintf(b, n, "%lu.%lu S", (unsigned long)(ds / 10), (unsigned long)(ds % 10));
    else
        snprintf(b, n, "%lu M %lu S", (unsigned long)(ds / 600), (unsigned long)(ds / 10 % 60));
}

static const char *reason_text(unsigned r) {
    switch (r) {
    case 1: return "UNSPECIFIED";
    case 2: return "LOGIN EXPIRED";
    case 3: return "ROUTER SHUTTING DOWN/LEFT";
    case 4: return "IDLE TOO LONG";
    case 5: return "ROUTER FULL/BUSY";
    case 6:
    case 7: return "NOT LOGGED IN (CLASS 2/3)";
    case 8: return "DEVICE LEFT";
    case 9: return "NOT AUTHENTICATED";
    case 12: return "STEERED TO ANOTHER AP/BAND";
    case 14: return "KEY CHECK FAILED (MIC)";
    case 15: return "KEY HANDSHAKE TIMEOUT";
    case 16: return "GROUP KEY TIMEOUT";
    case 23: return "802.1X LOGIN FAILED";
    case 34: return "TOO MANY LOST FRAMES";
    case 200: return "BEACONS STOPPED";
    case 201: return "ROUTER NOT FOUND";
    case 202: return "LOGIN FAILED";
    case 203: return "JOIN FAILED";
    case 204: return "KEY HANDSHAKE TIMEOUT";
    case 205: return "CONNECTION FAILED";
    case 206: return "ROUTER CLOCK RESET";
    case 209: return "SA QUERY TIMEOUT";
    default: return "";
    }
}

/* ---------- promiscuous receiver ---------- */

static void sniff_cb(void *buf, wifi_promiscuous_pkt_type_t type) {
    air_t *a = air;
    if (!a || !a->on) return;
    const wifi_promiscuous_pkt_t *p = buf;
    unsigned len = p->rx_ctrl.sig_len;
    const uint8_t *f = p->payload;
    if (len < 24 + 4) return;
    len -= 4; /* FCS */
    int rssi = p->rx_ctrl.rssi;
    unsigned ftype = (f[0] >> 2) & 3, sub = f[0] >> 4;
    if (type == WIFI_PKT_MGMT && ftype == 0) {
        if (sub == 8) { /* beacon */
            if (memcmp(f + 16, a->bssid, 6) || len < 36) return;
            int64_t t = esp_timer_get_time();
            if (t < a->mute_until_us) return;
            a->last_beacon_us = t;
            a->beacons++;
            a->rssi_sum += rssi;
            a->rssi_n++;
            a->rssi_last = (int8_t)rssi;
            a->beacon_seq = (uint16_t)((f[22] | f[23] << 8) >> 4);
            a->beacon_tu = (uint16_t)(f[32] | f[33] << 8);
            for (unsigned i = 36; i + 2 <= len;) {
                unsigned id = f[i], l = f[i + 1];
                if (i + 2 + l > len) break;
                const uint8_t *v = f + i + 2;
                if (id == 11 && l == 5) { /* BSS load */
                    a->util = v[2];
                    a->util_seen = true;
                } else if (id == 37 && l == 3 && v[1]) { /* channel switch announcement */
                    a->csa_ch = v[1];
                    a->csa_us = a->last_beacon_us;
                } else if (id == 60 && l == 4 && v[2]) { /* extended CSA */
                    a->csa_ch = v[2];
                    a->csa_us = a->last_beacon_us;
                }
                i += 2 + l;
            }
        } else if (sub == 12 || sub == 10) { /* deauthentication, disassociation */
            if (memcmp(f + 16, a->bssid, 6)) return;
            unsigned k = a->dl_n % 16;
            a->dl[k].t_us = esp_timer_get_time();
            a->dl[k].sub = (uint8_t)sub;
            a->dl[k].from_ap = !memcmp(f + 10, a->bssid, 6);
            static const uint8_t bc[6] = {0xff, 0xff, 0xff, 0xff, 0xff, 0xff};
            a->dl[k].to = !memcmp(f + 4, bc, 6) ? 0 : !memcmp(f + 4, a->me, 6) ? 1 : !memcmp(f + 4, a->bssid, 6) ? 3 : 2;
            const uint8_t *who = a->dl[k].from_ap ? f + 4 : f + 10;
            memcpy(a->dl[k].mac, who + 3, 3);
            a->dl[k].prot = (f[1] & 0x40) != 0;
            a->dl[k].reason = a->dl[k].prot ? 0 : (uint16_t)(f[24] | f[25] << 8);
            a->dl[k].seq = (uint16_t)((f[22] | f[23] << 8) >> 4);
            a->dl[k].rssi = (int8_t)rssi;
            a->dl_n++;
        }
    } else if (type == WIFI_PKT_DATA && ftype == 2) {
        unsigned ds = f[1] & 3;
        bool mine = (ds == 1 && !memcmp(f + 4, a->bssid, 6)) || (ds == 2 && !memcmp(f + 10, a->bssid, 6));
        if (!mine) return;
        a->data++;
        if (f[1] & 0x08) a->retry++;
    }
}

static void promisc_on(void) {
    wifi_promiscuous_filter_t filt = {.filter_mask = WIFI_PROMIS_FILTER_MASK_MGMT | WIFI_PROMIS_FILTER_MASK_DATA};
    esp_wifi_set_promiscuous_filter(&filt);
    esp_wifi_set_promiscuous_rx_cb(sniff_cb);
    esp_wifi_set_promiscuous(true);
}

/* the receiver may be off after a capture, a phone link window or a scan */
static bool listening(void) {
    return st->scr >= SCR_WATCH && !st->scanning && st->ap_ch && (st->passive || st->sta_assoc);
}

static void promisc_ensure(void) {
    if (!listening()) return;
    bool on = false;
    esp_wifi_get_promiscuous(&on);
    if (!on) {
        promisc_on();
        if (st->passive) esp_wifi_set_channel(st->ap_ch, WIFI_SECOND_CHAN_NONE);
        st->resume_us = now_us();
    }
}

/* ---------- ping ---------- */

#define PING_ID 0xC5D5

static void ping_send(int s, ptarget_t *t) {
    struct {
        uint8_t type, code;
        uint16_t sum, id, seq;
        uint8_t data[16];
    } __attribute__((packed)) pk = {8, 0, 0, htons(PING_ID), 0, {0}};
    t->seq++;
    pk.seq = htons(t->seq);
    memcpy(pk.data, "esp-sdr wifiwatch", 16);
    pk.sum = inet_chksum(&pk, sizeof(pk));
    struct sockaddr_in to = {.sin_family = AF_INET};
    to.sin_addr.s_addr = t->addr;
    sendto(s, &pk, sizeof(pk), 0, (struct sockaddr *)&to, sizeof(to));
}

static void ping_task(void *arg) {
    (void)arg;
    int s = -1;
    uint8_t buf[96];
    for (;;) {
        if (!pg->run) {
            if (s >= 0) {
                close(s);
                s = -1;
            }
            vTaskDelay(pdMS_TO_TICKS(50));
            continue;
        }
        if (s < 0) {
            s = socket(AF_INET, SOCK_RAW, IPPROTO_ICMP);
            if (s < 0) {
                vTaskDelay(pdMS_TO_TICKS(500));
                continue;
            }
            struct timeval tv = {0, 20000};
            setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
        }
        int64_t now = esp_timer_get_time();
        for (int k = 0; k < NT; k++) {
            ptarget_t *t = &pg->t[k];
            if (!t->addr) continue;
            if (t->pending && now - t->sent_us > (int64_t)t->timeout_us) {
                t->pending = false;
                t->lost++;
                if (t->consec < 255) t->consec++;
            }
            if (!t->pending && now >= t->next_us) {
                ping_send(s, t);
                t->pending = true;
                t->sent_us = now;
                t->sent++;
                t->next_us = now + t->every_us;
            }
        }
        int n = recv(s, buf, sizeof(buf), 0);
        if (n < 28) continue;
        int ihl = (buf[0] & 15) * 4;
        if (n < ihl + 8) continue;
        const uint8_t *ic = buf + ihl;
        if (ic[0] != 0 || (ic[4] << 8 | ic[5]) != PING_ID) continue;
        uint16_t seq = (uint16_t)(ic[6] << 8 | ic[7]);
        uint32_t from;
        memcpy(&from, buf + 12, 4);
        int64_t t1 = esp_timer_get_time();
        for (int k = 0; k < NT; k++) {
            ptarget_t *t = &pg->t[k];
            if (t->addr != from || !t->pending || t->seq != seq) continue;
            t->pending = false;
            t->ok++;
            t->consec = 0;
            t->answered = true;
            t->rtt_ms = (uint16_t)((t1 - t->sent_us) / 1000);
            if (t->rtt_ms > t->rtt_max_ms) t->rtt_max_ms = t->rtt_ms;
        }
    }
}

static void ping_targets(uint32_t gw) {
    pg->run = false;
    vTaskDelay(pdMS_TO_TICKS(60));
    memset(pg->t, 0, sizeof(pg->t));
    pg->t[T_GW].addr = gw;
    pg->t[T_N1].addr = ipaddr_addr("1.1.1.1");
    pg->t[T_N2].addr = ipaddr_addr("8.8.8.8");
    int64_t now = now_us();
    pg->t[T_GW].every_us = GW_EVERY_US;
    pg->t[T_GW].timeout_us = GW_TIMEOUT_US;
    for (int k = T_N1; k <= T_N2; k++) {
        pg->t[k].every_us = NET_EVERY_US;
        pg->t[k].timeout_us = NET_TIMEOUT_US;
        pg->t[k].next_us = now + (k == T_N2 ? NET_EVERY_US / 2 : 0);
    }
    pg->t[T_GW].next_us = now;
    if (gw) pg->run = true;
}

/* ---------- Wi-Fi events ---------- */

static void on_event(void *arg, esp_event_base_t base, int32_t id, void *data) {
    (void)arg;
    if (!st || !st->active) return;
    if (base == WIFI_EVENT) {
        if (id == WIFI_EVENT_SCAN_DONE) {
            st->scan_done = true;
        } else if (id == WIFI_EVENT_STA_CONNECTED) {
            const wifi_event_sta_connected_t *e = data;
            st->conn_ch = e->channel;
            st->sta_assoc = true;
        } else if (id == WIFI_EVENT_STA_DISCONNECTED) {
            const wifi_event_sta_disconnected_t *e = data;
            st->disc_reason = e->reason;
            st->sta_assoc = false;
            st->sta_ip = false;
            st->disc_n++;
        }
    } else if (base == IP_EVENT) {
        if (id == IP_EVENT_STA_GOT_IP) {
            const ip_event_got_ip_t *e = data;
            ping_targets(e->ip_info.gw.addr);
            st->sta_ip = true;
        } else if (id == IP_EVENT_STA_LOST_IP) {
            st->sta_ip = false;
            pg->run = false;
        }
    }
}

/* ---------- saved network ---------- */

static void saved_load(void) {
    nvs_handle_t h;
    size_t len = sizeof(st->net);
    memset(&st->net, 0, sizeof(st->net));
    if (nvs_open("espsdr", NVS_READONLY, &h) == ESP_OK) {
        if (nvs_get_blob(h, "wwatch", &st->net, &len) != ESP_OK || len != sizeof(st->net) ||
            st->net.magic != SAVED_MAGIC)
            memset(&st->net, 0, sizeof(st->net));
        nvs_close(h);
    }
}

static void saved_store(void) {
    nvs_handle_t h;
    st->net.magic = SAVED_MAGIC;
    if (nvs_open("espsdr", NVS_READWRITE, &h) == ESP_OK) {
        nvs_set_blob(h, "wwatch", &st->net, sizeof(st->net));
        nvs_commit(h);
        nvs_close(h);
    }
}

/* ---------- scanning ---------- */

static void scan_begin(bool relocate) {
    air->on = false;
    esp_wifi_set_promiscuous(false);
    esp_wifi_set_mode(WIFI_MODE_STA);
    wifi_scan_config_t sc = {0};
    sc.scan_type = WIFI_SCAN_TYPE_ACTIVE;
    sc.scan_time.active.min = 40;
    sc.scan_time.active.max = 90;
    sc.scan_time.passive = 110;
    st->scan_done = false;
    if (esp_wifi_scan_start(&sc, false) != ESP_OK) {
        ESP_LOGW(TAG, "scan refused");
        st->scan_done = true;
    }
    st->scanning = true;
    st->relocating = relocate;
    st->scan_us = now_us();
}

static int cmp_pick(const void *a, const void *b) {
    return ((const pick_t *)b)->rssi - ((const pick_t *)a)->rssi;
}

static void target_set(const char *ssid, const uint8_t *bssid, uint8_t ch);

static void scan_finish(void) {
    uint16_t n = MAXAP;
    if (!st->aps) st->aps = heap_caps_calloc(MAXAP, sizeof(wifi_ap_record_t), MALLOC_CAP_SPIRAM);
    if (!st->aps || esp_wifi_scan_get_ap_records(&n, st->aps) != ESP_OK) n = 0;
    st->scanning = false;
    if (st->relocating) {
        st->relocating = false;
        for (int i = 0; i < n; i++)
            if (!memcmp(st->aps[i].bssid, st->net.bssid, 6)) {
                if (st->aps[i].primary != st->ap_ch) {
                    ESP_LOGI(TAG, "router found again on channel %u (was %u)", st->aps[i].primary, st->ap_ch);
                    if (st->down) st->cur.new_ch = st->aps[i].primary;
                    st->ap_ch = st->aps[i].primary;
                    st->net.ch = st->ap_ch;
                    saved_store();
                }
                break;
            }
        air->on = true;
        promisc_ensure();
        return;
    }
    /* one entry per network name and band, the strongest node */
    st->npick = 0;
    for (int i = 0; i < n; i++) {
        const wifi_ap_record_t *r = &st->aps[i];
        if (!r->ssid[0]) continue;
        bool b5 = r->primary > 14;
        int k;
        for (k = 0; k < st->npick; k++)
            if (!strcmp(st->pick[k].ssid, (const char *)r->ssid) && (st->pick[k].ch > 14) == b5) break;
        if (k < st->npick) {
            st->pick[k].nodes++;
            if (r->rssi > st->pick[k].rssi) {
                st->pick[k].rssi = r->rssi;
                st->pick[k].ch = r->primary;
                memcpy(st->pick[k].bssid, r->bssid, 6);
            }
            continue;
        }
        if (st->npick >= NPICK) continue;
        pick_t *p = &st->pick[st->npick++];
        snprintf(p->ssid, sizeof(p->ssid), "%s", (const char *)r->ssid);
        memcpy(p->bssid, r->bssid, 6);
        p->ch = r->primary;
        p->rssi = r->rssi;
        p->nodes = 1;
        p->auth = r->authmode;
    }
    qsort(st->pick, st->npick, sizeof(st->pick[0]), cmp_pick);
    st->pick_top = 0;
    st->scr = SCR_PICK;
    ESP_LOGI(TAG, "scan: %u access points, %d networks", n, st->npick);
}

/* ---------- connecting ---------- */

static void link_stop(void) {
    pg->run = false;
    if (!st->passive || st->sta_assoc) esp_wifi_disconnect();
    st->sta_assoc = st->sta_ip = false;
}

static void connect_start(void) {
    if (!st->netif) {
        esp_netif_init();
        st->netif = esp_netif_create_default_wifi_sta();
    }
    /* a fresh STA start, so the network interface (created late) starts with it */
    esp_wifi_set_promiscuous(false);
    esp_wifi_set_mode(WIFI_MODE_NULL);
    esp_wifi_set_mode(WIFI_MODE_STA);
    wifi_bandwidths_t bw = {.ghz_2g = WIFI_BW20, .ghz_5g = WIFI_BW20};
    esp_wifi_set_bandwidths(WIFI_IF_STA, &bw);
    wifi_config_t cfg = {0};
    memcpy(cfg.sta.ssid, st->net.ssid, strlen(st->net.ssid));
    memcpy(cfg.sta.password, st->net.pw, strlen(st->net.pw));
    cfg.sta.bssid_set = true; /* this node: its own drops are what we watch */
    memcpy(cfg.sta.bssid, st->net.bssid, 6);
    cfg.sta.channel = st->ap_ch;
    cfg.sta.scan_method = WIFI_FAST_SCAN;
    cfg.sta.threshold.authmode = WIFI_AUTH_OPEN;
    cfg.sta.pmf_cfg.capable = true;
    cfg.sta.sae_pwe_h2e = WPA3_SAE_PWE_BOTH;
    cfg.sta.failure_retry_cnt = 1;
    esp_wifi_set_config(WIFI_IF_STA, &cfg);
    esp_wifi_get_mac(WIFI_IF_STA, air->me);
    st->connect_us = now_us();
    esp_wifi_connect();
    if (!sntp_done) {
        setenv("TZ", WW_TZ, 1);
        tzset();
        esp_sntp_setoperatingmode(ESP_SNTP_OPMODE_POLL);
        esp_sntp_setservername(0, "pool.ntp.org");
        esp_sntp_init();
        sntp_done = true;
    }
}

static void stats_clear(void) {
    memset(st->sec, 0, sizeof(st->sec));
    st->nsec = 0;
    memset(st->lstate, 0, sizeof(st->lstate));
    memset(st->lair, 255, sizeof(st->lair));
    st->long_no = -1;
    st->nev = 0;
    st->drops = 0;
    st->longest_ds = 0;
    st->down = false;
    st->rf_caps = 0;
    st->base_x16 = 0;
    st->rssi_ema_ok = false;
}

static void watch_begin(void) {
    st->ap_ch = st->net.ch;
    memcpy(air->bssid, st->net.bssid, 6);
    air->last_beacon_us = 0;
    air->dl_n = 0;
    st->dl_seen = 0;
    air->csa_ch = 0;
    air->util_seen = false;
    air->on = true;
    st->passive = st->net.passive;
    st->scr = SCR_WATCH;
    st->watch_us = st->resume_us = now_us();
    st->ever_up = false;
    st->wrong_pw = false;
    st->disc_seen = st->disc_n;
    st->sec_no = now_us() / 1000000;
    stats_clear();
    if (!st->passive) {
        connect_start();
    } else {
        esp_wifi_set_mode(WIFI_MODE_STA);
        esp_wifi_get_mac(WIFI_IF_STA, air->me);
        promisc_on();
        esp_wifi_set_channel(st->ap_ch, WIFI_SECOND_CHAN_NONE);
        if (!sntp_done) {
            setenv("TZ", WW_TZ, 1);
            tzset();
        }
    }
    ESP_LOGI(TAG, "watching '%s' %02x:%02x:%02x:%02x:%02x:%02x ch %u, %s", st->net.ssid, st->net.bssid[0],
             st->net.bssid[1], st->net.bssid[2], st->net.bssid[3], st->net.bssid[4], st->net.bssid[5], st->ap_ch,
             st->passive ? "listen only" : "joined");
}

static void target_set(const char *ssid, const uint8_t *bssid, uint8_t ch) {
    snprintf(st->net.ssid, sizeof(st->net.ssid), "%s", ssid);
    memcpy(st->net.bssid, bssid, 6);
    st->net.ch = ch;
}

/* ---------- outages ---------- */

static void sec_avg(int back, int n, int8_t *rssi, uint8_t *air_pct, uint8_t *util) {
    int32_t rs = 0, rn = 0, as = 0, an = 0, us = 0, un = 0;
    for (int i = back; i < back + n && i < (int)st->nsec; i++) {
        const sec_t *s = &st->sec[(st->nsec - 1 - i) % NSEC];
        if (s->rssi) rs += s->rssi, rn++;
        if (s->air != 255) as += s->air, an++;
        if (s->util != 255) us += s->util, un++;
    }
    *rssi = rn ? (int8_t)(rs / rn) : 0;
    *air_pct = an ? (uint8_t)(as / an) : 255;
    *util = un ? (uint8_t)(us / un) : 255;
}

static uint8_t classify(const ev_t *e) {
    bool interf = e->other_during != 255 && (e->other_during >= 25 || e->rise >= 6);
    bool busy = (e->air_during != 255 && e->air_during >= 85) || (e->util_during != 255 && e->util_during >= 85) ||
                (e->retry_during != 255 && e->retry_during >= 50);
    bool silent = e->gap_ds >= 20;
    if (e->csa_ch || (e->new_ch && e->new_ch != e->ch)) return C_CHANNEL;
    if (e->fake) return C_FAKE;
    if (e->mask == M_NET) return C_INTERNET; /* only the internet: the Wi-Fi side kept working */
    if (silent && !interf && !e->kick_all && !e->kick_me) return C_SILENT;
    if (interf) return C_INTERF;
    if (e->kick_all) return C_KICK_ALL;
    if (e->kick_me) return C_KICK_ME;
    if (busy) return C_BUSY;
    if (e->rssi_min && e->rssi_min <= WEAK_DBM) return C_WEAK;
    if (silent) return C_SILENT;
    if ((e->mask & M_NET) && !(e->mask & (M_GW | M_LINK | M_AIR))) return C_INTERNET;
    if ((e->mask & M_GW) && !(e->mask & (M_LINK | M_AIR))) return C_ROUTER;
    if (e->mask & M_LINK) return C_LINK;
    return C_UNKNOWN;
}

static void ev_log(const ev_t *e) {
    char line[256], when[16];
    fmt_when(when, sizeof(when), e->utc, e->up_s);
    snprintf(line, sizeof(line),
             "%lu,%lu,%s,%u.%u,%s,%u,%u,%u,%u,%d,%d,%u.%u,%u,%u,%u,%u,%u,%d,%d,%d,%d,%d,%d,%d,%u,%u,%u,%02x%02x%02x",
             (unsigned long)e->up_s, (unsigned long)e->utc, when, e->dur_ds / 10, e->dur_ds % 10, cause_title[e->cause],
             e->mask, e->ch, e->new_ch, e->csa_ch, e->rssi_before, e->rssi_min, e->gap_ds / 10, e->gap_ds % 10,
             e->kick_all, e->kick_me, e->fake, e->kick_other, e->reason, e->air_before == 255 ? -1 : e->air_before,
             e->air_during == 255 ? -1 : e->air_during, e->other_during == 255 ? -1 : e->other_during, e->rise,
             e->util_before == 255 ? -1 : e->util_before * 100 / 255, e->util_during == 255 ? -1 : e->util_during * 100 / 255,
             e->retry_during == 255 ? -1 : e->retry_during, e->sta_reason, e->gw_lost, e->net_lost, e->mac[0], e->mac[1],
             e->mac[2]);
    /* uptime_s,utc,local,duration_s,cause,down_mask(1 air 2 link 4 router 8 internet),ch,new_ch,csa_ch,rssi_before,
     * rssi_min,beacon_gap_s,kick_all,kick_me,fake,kick_other,reason,air_before%,air_during%,other_during%,rise_db,
     * load_before%,load_during%,retry%,sta_reason,router_lost,internet_lost,device */
    ui_log_append("wifi_watch.csv", line);
    ESP_LOGI(TAG, "event: %s", line);
}

static void ev_push(const ev_t *e) {
    st->ev[st->nev % NEV] = *e;
    st->nev++;
    ev_log(e);
}

static void outage_start(int64_t now, uint8_t mask) {
    ev_t *e = &st->cur;
    memset(e, 0, sizeof(*e));
    e->utc = utc_now();
    e->up_s = (uint32_t)(now / 1000000);
    e->first = e->mask = mask;
    e->ch = st->ap_ch;
    sec_avg(0, 10, &e->rssi_before, &e->air_before, &e->util_before);
    e->rssi_min = e->rssi_before;
    e->air_during = e->other_during = e->util_during = e->retry_during = 255;
    e->rise = -128;
    /* what happened just before */
    if (st->kick_all_us && now - st->kick_all_us < PRE_US) e->kick_all = 1, e->reason = st->kick_reason;
    if (st->kick_me_us && now - st->kick_me_us < PRE_US) e->kick_me = 1, e->reason = st->kick_reason;
    if (st->fake_us && now - st->fake_us < PRE_US) e->fake = 1;
    if (air->csa_ch && now - air->csa_us < CSA_PRE_US) e->csa_ch = air->csa_ch;
    st->down = true;
    st->down_us = now;
    /* missing beacons: it really went down at the last one heard */
    int64_t lb = air->last_beacon_us;
    if ((mask & M_AIR) && lb && lb < now && now - lb < 5000000) {
        st->down_us = lb;
        e->up_s = (uint32_t)(lb / 1000000);
        if (e->utc) e->utc -= (uint32_t)((now - lb) / 1000000);
    }
    st->ok_since_us = 0;
    ESP_LOGW(TAG, "DOWN: mask %u", mask);
}

static void outage_end(int64_t end_us) {
    ev_t *e = &st->cur;
    e->dur_ds = (uint16_t)((end_us - st->down_us) / 100000);
    if (st->passive && !st->sta_assoc) e->kick_me = 0;
    e->cause = classify(e);
    st->down = false;
    st->drops++;
    if (e->dur_ds > st->longest_ds) st->longest_ds = e->dur_ds;
    ev_push(e);
    char m[28];
    snprintf(m, sizeof(m), "DROP: %.21s", cause_title[e->cause]);
    ui_message(m);
}

/* deauth / disassoc frames seen since the last look */
static void kicks_scan(int64_t now) {
    uint32_t n = air->dl_n;
    if (n - st->dl_seen > 16) st->dl_seen = n - 16;
    for (; st->dl_seen != n; st->dl_seen++) {
        const kick_t *d = &air->dl[st->dl_seen % 16];
        if (!d->from_ap) continue; /* a device leaving */
        /* a router's management frames come with its beacons' signal and sequence
         * counter; a forged one usually has neither */
        int dseq = (d->seq - air->beacon_seq) & 4095;
        bool odd_seq = dseq > 256 && dseq < 4096 - 64;
        bool odd_rssi = st->rssi_ema_ok && abs(d->rssi - st->rssi_ema) >= FAKE_RSSI_DB;
        if (odd_seq && odd_rssi && !d->prot) st->fake_us = now;
        if (d->to == 0) {
            st->kick_all_us = now;
            st->kick_reason = d->reason;
        } else if (d->to == 1) {
            st->kick_me_us = now;
            st->kick_reason = d->reason;
        }
        if (st->down) {
            ev_t *e = &st->cur;
            if (d->to == 0) e->kick_all = e->kick_all < 255 ? e->kick_all + 1 : 255, e->reason = d->reason;
            if (d->to == 1) e->kick_me = e->kick_me < 255 ? e->kick_me + 1 : 255, e->reason = d->reason;
            if (d->to == 2) e->kick_other = e->kick_other < 255 ? e->kick_other + 1 : 255;
            if (odd_seq && odd_rssi && !d->prot) e->fake = 1;
        } else if (d->to == 2 && now - st->last_note_us > 2000000) {
            /* the router threw off another device: what a child's tablet would see */
            st->last_note_us = now;
            ev_t e = {0};
            e.utc = utc_now();
            e.up_s = (uint32_t)(now / 1000000);
            e.cause = C_NOTE_KICK;
            e.ch = st->ap_ch;
            e.reason = d->reason;
            e.kick_other = 1;
            e.fake = odd_seq && odd_rssi && !d->prot;
            e.rssi_before = d->rssi;
            e.air_before = e.air_during = e.other_during = e.util_before = e.util_during = e.retry_during = 255;
            e.rise = -128;
            memcpy(e.mac, d->mac, 3);
            ev_push(&e);
        }
        ESP_LOGI(TAG, "%s from router to %s %02x:%02x:%02x reason %u%s rssi %d seq %u (beacons %u, %d dBm)",
                 d->sub == 12 ? "deauth" : "disassoc", d->to == 0 ? "everyone" : d->to == 1 ? "us" : "device",
                 d->mac[0], d->mac[1], d->mac[2], d->reason, d->prot ? " (protected)" : "", d->rssi, d->seq,
                 air->beacon_seq, st->rssi_ema);
    }
}

/* close the second: history, timeline, outage evidence */
static void second_roll(void) {
    sec_t s = {0};
    s.state = st->sec_state;
    uint32_t b = air->beacons, rn = air->rssi_n, d = air->data, r = air->retry;
    int32_t rsum = air->rssi_sum;
    s.beacons = (uint8_t)((b - st->p_beacons) > 255 ? 255 : b - st->p_beacons);
    s.rssi = rn - st->p_rssi_n ? (int8_t)((rsum - st->p_rssi_sum) / (int32_t)(rn - st->p_rssi_n)) : 0;
    s.util = air->util_seen ? (uint8_t)(air->util * 100 / 255) : 255;
    s.retry = d - st->p_data >= 20 ? (uint8_t)((r - st->p_retry) * 100 / (d - st->p_data)) : 255;
    st->p_beacons = b, st->p_rssi_n = rn, st->p_rssi_sum = rsum, st->p_data = d, st->p_retry = r;
    if (s.rssi) {
        if (!st->rssi_ema_ok) st->rssi_ema = s.rssi, st->rssi_ema_ok = true;
        else st->rssi_ema = (int8_t)((st->rssi_ema * 7 + s.rssi) / 8);
    }
    if (st->a_segs) {
        s.air = (uint8_t)(st->a_busy * 100 / st->a_segs);
        s.other = (uint8_t)(st->a_other * 100 / st->a_segs);
        int r = st->a_rise / 4;
        s.rise = st->a_rise == -512 ? -128 : (int8_t)(r < -127 ? -127 : r > 127 ? 127 : r);
    } else {
        s.air = s.other = 255;
        s.rise = -128;
    }
    st->a_segs = st->a_busy = st->a_other = 0;
    st->a_rise = -512;
    if (!st->passive) {
        uint32_t ok[NT], lost[NT];
        for (int k = 0; k < NT; k++) {
            ok[k] = pg->t[k].ok - st->p_ok[k];
            lost[k] = pg->t[k].lost - st->p_lost[k];
            st->p_ok[k] = pg->t[k].ok;
            st->p_lost[k] = pg->t[k].lost;
        }
        s.gw_ok = (uint8_t)ok[T_GW], s.gw_lost = (uint8_t)lost[T_GW];
        s.net_ok = (uint8_t)(ok[T_N1] + ok[T_N2]), s.net_lost = (uint8_t)(lost[T_N1] + lost[T_N2]);
        s.gw_rtt = pg->t[T_GW].rtt_max_ms;
        s.net_rtt = pg->t[T_N1].rtt_max_ms > pg->t[T_N2].rtt_max_ms ? pg->t[T_N1].rtt_max_ms : pg->t[T_N2].rtt_max_ms;
        for (int k = 0; k < NT; k++) pg->t[k].rtt_max_ms = 0;
    }
    if (s.state == ST_OK) {
        bool warn = (s.rssi && s.rssi < -78) || (s.air != 255 && s.air >= 80) || (s.other != 255 && s.other >= 20) ||
                    s.gw_lost || s.net_lost || s.gw_rtt > 300 || s.net_rtt > 500 ||
                    (st->passive && st->ever_up && listening() && s.beacons < 5 &&
                     now_us() - st->resume_us > 2000000);
        if (warn) s.state = ST_WARN;
    }
    st->sec[st->nsec % NSEC] = s;
    st->nsec++;
    /* the 2-hour view */
    int64_t lno = st->sec_no / LONG_S;
    if (lno != st->long_no) {
        st->long_no = lno;
        st->lstate[lno % NLONG] = 0;
        st->lair[lno % NLONG] = 255;
    }
    uint8_t *ls = &st->lstate[lno % NLONG], *la = &st->lair[lno % NLONG];
    if (s.state > *ls) *ls = s.state;
    if (s.air != 255 && (*la == 255 || s.air > *la)) *la = s.air;
    if (st->down) {
        ev_t *e = &st->cur;
        if (s.rssi && (!e->rssi_min || s.rssi < e->rssi_min)) e->rssi_min = s.rssi;
        if (s.air != 255 && (e->air_during == 255 || s.air > e->air_during)) e->air_during = s.air;
        if (s.other != 255 && (e->other_during == 255 || s.other > e->other_during)) e->other_during = s.other;
        if (s.rise != -128 && s.rise > e->rise) e->rise = s.rise;
        if (s.util != 255 && (e->util_during == 255 || s.util > e->util_during)) e->util_during = s.util;
        if (s.retry != 255 && (e->retry_during == 255 || s.retry > e->retry_during)) e->retry_during = s.retry;
        e->gw_lost += s.gw_lost;
        e->net_lost += s.net_lost;
        uint16_t rt = s.gw_rtt > s.net_rtt ? s.gw_rtt : s.net_rtt;
        if (rt > e->rtt_max) e->rtt_max = rt;
    }
}

static void watch_tick(int64_t now) {
    /* the link: keep it up */
    if (!st->passive) {
        if (st->disc_n != st->disc_seen) {
            st->disc_seen = st->disc_n;
            uint16_t r = st->disc_reason;
            ESP_LOGW(TAG, "link down: reason %u %s", r, reason_text(r));
            if (st->down) st->cur.sta_reason = r;
            if (!st->ever_up && (r == 15 || r == 202 || r == 204 || r == 210)) st->wrong_pw = true;
            pg->run = false;
        }
        if (!st->sta_assoc && now - st->connect_us > 1500000) {
            st->connect_us = now;
            esp_wifi_connect();
        }
        if (st->sta_assoc && st->conn_ch && st->conn_ch != st->ap_ch) {
            ESP_LOGI(TAG, "joined on channel %u (was %u)", st->conn_ch, st->ap_ch);
            if (st->down) st->cur.new_ch = st->conn_ch;
            st->ap_ch = st->conn_ch;
            st->net.ch = st->ap_ch;
            if (st->ever_up) saved_store();
        }
        if (st->sta_ip && !st->ever_up) {
            st->ever_up = true;
            saved_store(); /* the password works: keep it */
            ESP_LOGI(TAG, "link up, network saved");
        }
    } else {
        if (!st->ever_up && air->last_beacon_us) st->ever_up = true;
        /* listen only: the router gone quiet for long, look for it elsewhere */
        if (!st->scanning && air->last_beacon_us && now - air->last_beacon_us > RELOCATE_US &&
            now - st->relocate_us > 20000000) {
            st->relocate_us = now;
            scan_begin(true);
        }
    }
    promisc_ensure();
    kicks_scan(now);
    if (air->csa_ch && st->down && !st->cur.csa_ch) st->cur.csa_ch = air->csa_ch;
    if (air->csa_ch && !st->down && now - air->csa_us < 200000 && now - st->last_note_us > 5000000) {
        st->last_note_us = now;
        ev_t e = {0};
        e.utc = utc_now();
        e.up_s = (uint32_t)(now / 1000000);
        e.cause = C_NOTE_CSA;
        e.ch = st->ap_ch;
        e.csa_ch = air->csa_ch;
        e.air_before = e.air_during = e.other_during = e.util_before = e.util_during = e.retry_during = 255;
        e.rise = -128;
        ev_push(&e);
    }
    /* up or down? */
    if (now - st->check_us >= TICK_US) {
        st->check_us = now;
        uint8_t m = 0;
        int64_t lost_us = beacon_lost_us();
        bool heard_recently = air->last_beacon_us && now - air->last_beacon_us < lost_us;
        bool just_resumed = now - st->resume_us < lost_us;
        if (st->passive) {
            if (st->ever_up && !heard_recently && !just_resumed && !st->scanning) m |= M_AIR;
            if (st->scanning && st->down) m |= st->cur.mask & M_AIR;
        } else if (st->ever_up) {
            if (!st->sta_ip) {
                m |= M_LINK;
            } else {
                if (!heard_recently && !just_resumed) m |= M_AIR;
                if (pg->t[T_GW].answered && pg->t[T_GW].consec >= GW_DOWN_LOST) m |= M_GW;
                if (pg->t[T_N1].consec >= NET_DOWN_LOST && pg->t[T_N2].consec >= NET_DOWN_LOST) m |= M_NET;
            }
        }
        /* beacons missing alone, with pings fine: the link carries on (other node, power save): warn only */
        if (!st->passive && m == M_AIR) m = 0;
        st->mask_now = m;
        if (m) {
            if (!st->down) {
                outage_start(now, m);
                if (!st->passive && (m & M_LINK)) st->cur.sta_reason = st->disc_reason;
            }
            st->cur.mask |= m;
            st->ok_since_us = 0;
            if (!heard_recently && air->last_beacon_us) {
                int64_t gap = (now - air->last_beacon_us) / 100000;
                if (gap > st->cur.gap_ds && !just_resumed) st->cur.gap_ds = (uint16_t)(gap > 65535 ? 65535 : gap);
            }
        } else if (st->down) {
            if (!st->ok_since_us) st->ok_since_us = now;
            if (now - st->ok_since_us >= RECOVER_US) outage_end(st->ok_since_us);
        }
        uint8_t state = !st->ever_up ? ST_NONE : (m || st->down) ? ST_DOWN : ST_OK;
        if (state > st->sec_state) st->sec_state = state;
    }
    int64_t sec = now / 1000000;
    if (sec != st->sec_no) {
        /* seconds the loop missed (a long USB command) count as no data */
        second_roll();
        st->sec_no = sec;
        st->sec_state = ST_NONE;
    }
}

/* ---------- SDR snapshots of the channel ---------- */

#define RG      16 /* 1.25 MHz groups over 20 MHz */
#define RG_LO   1
#define RG_HI   14
#define RSEG    (SDR_MAX_SAMPLES / CYD_NFFT)
#define THR1_Q4 40 /* one group 10 dB over its noise */
#define THR2_Q4 28 /* or two neighbours 7 dB */
#define MED_Q4  20 /* or the median group 5 dB: weak Wi-Fi */

static int cmp_i16(const void *a, const void *b) {
    return *(const int16_t *)a - *(const int16_t *)b;
}

static void rf_analyze(const uint32_t *w, unsigned n) {
    int16_t *G = sdr_scratch();
    unsigned segs = cyd_segment_groups(w, n, CYD_NFFT / RG, G);
    if (segs < 4) return;
    if (segs > RSEG) segs = RSEG;
    int16_t v[RSEG], q[RG], lowest[RG];
    for (int g = RG_LO; g <= RG_HI; g++) {
        for (unsigned s = 0; s < segs; s++) v[s] = G[s * RG + g];
        qsort(v, segs, sizeof(v[0]), cmp_i16);
        q[g] = v[segs / 4];
        lowest[g] = v[0];
        int32_t *f = &st->floor_x16[g];
        if (!st->rf_caps) *f = q[g] * 16;
        else if (q[g] * 16 < *f) *f = (*f + q[g] * 16) / 2;
        else *f += (q[g] * 16 - *f) / 32;
    }
    /* the quietest moments of the snapshot: a jammer or a microwave lifts them */
    int16_t lw[RG];
    int nl = 0;
    for (int g = RG_LO + 1; g <= RG_HI - 1; g++)
        if (g != RG / 2 && g != RG / 2 - 1) lw[nl++] = lowest[g]; /* skip the DC notch */
    qsort(lw, nl, sizeof(lw[0]), cmp_i16);
    int quiet = lw[nl / 2];
    /* the 16-bit FFT rounds an empty group to 0 power (about -500 dB): such a
     * snapshot (seen right after a retune) says nothing about the noise floor */
    bool quiet_ok = quiet > -1000;
    st->rf_caps++;
    int rise = 0;
    if (quiet_ok && st->rf_caps > 4) {
        if (!st->base_x16) st->base_x16 = quiet * 16;
        rise = quiet - st->base_x16 / 16;
        if (quiet * 16 < st->base_x16) st->base_x16 = (st->base_x16 * 3 + quiet * 16) / 4;
        else if (!st->down) st->base_x16 += (quiet * 16 - st->base_x16) / 256;
    }
    if (st->rf_caps < 4) return;
    if (quiet_ok && rise > st->a_rise) st->a_rise = rise;
    int16_t fl[RG];
    int nf = 0;
    for (int g = RG_LO; g <= RG_HI; g++) fl[nf++] = (int16_t)(st->floor_x16[g] / 16);
    qsort(fl, nf, sizeof(fl[0]), cmp_i16);
    int ref = fl[nf / 2];
    int16_t base[RG];
    for (int g = RG_LO; g <= RG_HI; g++) {
        int b = st->floor_x16[g] / 16;
        b = b < ref - 48 ? ref - 48 : b > ref + 24 ? ref + 24 : b;
        base[g] = (int16_t)b;
    }
    for (unsigned s = 0; s < segs; s++) {
        const int16_t *g = G + s * RG;
        int nact = 0;
        int16_t r[RG];
        int nr = 0;
        for (int j = RG_LO; j <= RG_HI; j++) {
            int d = g[j] - base[j];
            r[nr++] = (int16_t)d;
            bool a = d >= THR1_Q4;
            if (!a && d >= THR2_Q4)
                a = (j > RG_LO && g[j - 1] - base[j - 1] >= THR2_Q4) || (j < RG_HI && g[j + 1] - base[j + 1] >= THR2_Q4);
            nact += a;
        }
        qsort(r, nr, sizeof(r[0]), cmp_i16);
        bool wide_weak = r[nr / 2] >= MED_Q4;
        st->a_segs++;
        if (!nact && !wide_weak) continue;
        st->a_busy++;
        /* Wi-Fi fills the channel (802.11b ~11 MHz); anything narrower is something else */
        if (!wide_weak && nact < 8) st->a_other++;
    }
}

/* ---------- plugin hooks ---------- */

static bool ww_start(void) {
    if (!st) {
        st = heap_caps_calloc(1, sizeof(ww_t), MALLOC_CAP_SPIRAM);
        air = heap_caps_calloc(1, sizeof(air_t), MALLOC_CAP_SPIRAM);
        pg = heap_caps_calloc(1, sizeof(ping_t), MALLOC_CAP_SPIRAM);
        if (!st || !air || !pg) {
            ESP_LOGE(TAG, "out of memory");
            free(st), free(air), free(pg);
            st = NULL, air = NULL, pg = NULL;
            return false;
        }
        st->rf_on = true;
    }
    if (!ping_h && xTaskCreateWithCaps(ping_task, "ww_ping", 3072, NULL, 4, &ping_h, MALLOC_CAP_SPIRAM) != pdPASS) {
        ESP_LOGE(TAG, "no ping task");
        ping_h = NULL;
    }
    if (!handlers_done) {
        esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, on_event, NULL);
        esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP, on_event, NULL);
        esp_event_handler_register(IP_EVENT, IP_EVENT_STA_LOST_IP, on_event, NULL);
        handlers_done = true;
    }
    esp_log_level_set(TAG, ESP_LOG_INFO);
    st->active = true;
    sdr_release();
    esp_wifi_get_band_mode(&band_keep);
    esp_wifi_set_band_mode(WIFI_BAND_MODE_AUTO);
    ui_gain_fixed(RF_GAIN);
    saved_load();
    st->layer = 0;
    st->last_tick_us = 0;
    if (st->net.magic == SAVED_MAGIC && st->net.ch) {
        watch_begin();
    } else {
        st->scr = SCR_SCAN;
        scan_begin(false);
    }
    return true;
}

static void ww_stop(void) {
    if (!st) return;
    air->on = false;
    link_stop();
    if (st->scanning) esp_wifi_scan_stop();
    st->scanning = false;
    st->active = false;
    esp_wifi_set_promiscuous(false);
    esp_wifi_set_promiscuous_rx_cb(NULL);
    esp_wifi_set_mode(WIFI_MODE_NULL);
    esp_wifi_set_band_mode(band_keep);
    esp_wifi_set_channel(1, WIFI_SECOND_CHAN_NONE);
    sdr_release(); /* the spectrum view sets the receiver up again */
}

static bool ww_plan(plug_capture_t *c) {
    int64_t now = now_us();
    if (st->last_tick_us && now - st->last_tick_us > PAUSE_US) st->resume_us = now;
    st->last_tick_us = now;
    if (st->scanning && (st->scan_done || now - st->scan_us > 15000000)) scan_finish();
    if (st->scr < SCR_WATCH) return false;
    watch_tick(now);
    if (!st->rf_on || !listening() || (!st->passive && !st->sta_ip)) return false;
    if (now - st->rf_last_us < (st->down ? RF_FAST_US : RF_EVERY_US)) return false;
    st->rf_last_us = now;
    c->mhz = ch_mhz(st->ap_ch);
    c->rate = SDR_RATE_20M;
    c->bw_mhz = 20;
    c->n = SDR_MAX_SAMPLES;
    return true;
}

static void ww_process(const uint32_t *w, const plug_capture_t *c, int64_t t_end_us) {
    (void)t_end_us;
    if (w && c->mhz == ch_mhz(st->ap_ch)) rf_analyze(w, c->n);
    /* the radio back to Wi-Fi at once */
    sdr_release();
    promisc_on();
    if (st->passive) esp_wifi_set_channel(st->ap_ch, WIFI_SECOND_CHAN_NONE);
}

/* ---------- drawing ---------- */

#define C_OK   ui_rgb(40, 200, 90)
#define C_WARN ui_rgb(240, 200, 40)
#define C_DOWN ui_rgb(240, 50, 50)
#define C_NONE ui_rgb(70, 70, 80)
#define BTN_Y0 208

enum {
    ID_BTN = 1,         /* 1..4 bottom buttons */
    ID_ROW = 10,        /* 10..15 pick rows */
    ID_KEY = 20,        /* 20..59 keys */
    ID_TIMELINE = 70,
    ID_EVENTS = 71,
    ID_FIELD = 72,
};

static uint16_t state_colour(int s) {
    return s == ST_OK ? C_OK : s == ST_WARN ? C_WARN : s == ST_DOWN ? C_DOWN : C_NONE;
}

static uint16_t cause_colour(int c) {
    switch (c) {
    case C_INTERNET: return C_WARN;
    case C_INTERF:
    case C_BUSY:
    case C_WEAK: return ui_rgb(255, 150, 40);
    case C_NOTE_KICK:
    case C_NOTE_CSA: return ui_col.dim;
    default: return C_DOWN;
    }
}

static void buttons4(const char *const *labels, int n, int on_mask) {
    for (int i = 0; i < n; i++) {
        int x0 = i * UI_W / n, x1 = (i + 1) * UI_W / n;
        if (labels[i]) ui_button(x0 + 1, BTN_Y0 + 1, x1 - 1, UI_H, ID_BTN + i, (on_mask >> i) & 1, labels[i]);
    }
}

static void build_scan(void) {
    char b[48];
    ui_text(64, 15, 1, ui_col.accent, "FINDING NETWORKS");
    ui_text_center(UI_W / 2, 90, 2, ui_col.text, "LOOKING FOR");
    ui_text_center(UI_W / 2, 112, 2, ui_col.text, "NETWORKS...");
    snprintf(b, sizeof(b), "2.4 AND 5 GHZ, %lu S", (unsigned long)((now_us() - st->scan_us) / 1000000));
    ui_text_center(UI_W / 2, 140, 1, ui_col.dim, b);
    static const char *const l[] = {"SPECTRUM", NULL, NULL, NULL};
    buttons4(l, 4, 0);
}

static const char *auth_text(int a) {
    switch (a) {
    case WIFI_AUTH_OPEN: return "OPEN";
    case WIFI_AUTH_WEP: return "WEP";
    case WIFI_AUTH_WPA3_PSK: return "WPA3";
    case WIFI_AUTH_WPA2_WPA3_PSK: return "WPA2/3";
    case WIFI_AUTH_WPA2_ENTERPRISE:
    case WIFI_AUTH_WPA3_ENTERPRISE: return "ENTERPRISE";
    default: return "WPA2";
    }
}

static void build_pick(void) {
    char b[64];
    ui_text(64, 15, 1, ui_col.accent, "CHOOSE A NETWORK");
    snprintf(b, sizeof(b), "CHOOSE THE NETWORK TO WATCH (%d)", st->npick);
    ui_text(4, 29, 1, ui_col.dim, b);
    for (int r = 0; r < 6; r++) {
        int i = st->pick_top + r;
        if (i >= st->npick) break;
        const pick_t *p = &st->pick[i];
        int y0 = 41 + r * 27;
        ui_button(2, y0, UI_W - 3, y0 + 25, ID_ROW + r, !strcmp(p->ssid, st->net.ssid) && p->ch == st->net.ch, NULL);
        ui_text(8, y0 + 4, 1, ui_col.text, p->ssid);
        snprintf(b, sizeof(b), "%s CH %u%s", p->ch > 14 ? "5G" : "2.4G", p->ch, is_dfs(p->ch) ? " DFS" : "");
        ui_text(UI_W - 8 - ui_text_width(b, 1), y0 + 4, 1, ui_col.text, b);
        snprintf(b, sizeof(b), "%d DBM  %s", p->rssi, auth_text(p->auth));
        if (p->nodes > 1) snprintf(b + strlen(b), sizeof(b) - strlen(b), "  %u ROUTERS/NODES", p->nodes);
        ui_text(8, y0 + 15, 1, ui_col.dim, b);
    }
    if (!st->npick) ui_text_center(UI_W / 2, 110, 1, ui_col.dim, "NO NETWORKS HEARD");
    static const char *const l[] = {"SPECTRUM", "RESCAN", "UP", "DOWN"};
    buttons4(l, 4, 0);
}

/* keyboard: 4 rows of 10; \x01 shift, \x02 symbols, \x03 delete, \x04 space */
static const char *const kb[3][4] = {
    {"1234567890", "qwertyuiop", "asdfghjkl\x03", "\x01zxcvbnm\x02\x04"},
    {"1234567890", "QWERTYUIOP", "ASDFGHJKL\x03", "\x01ZXCVBNM\x02\x04"},
    {"!@#$%^&*()", "-_=+[]{}\\|", ";:'\",.<>/\x03", "\x01?`~.,-_\x02\x04"},
};
#define KB_Y0 64
#define KB_H  36

static void build_pass(void) {
    char b[72];
    ui_text(64, 15, 1, ui_col.accent, "PASSWORD");
    snprintf(b, sizeof(b), "PASSWORD OF %.28s", st->net.ssid);
    ui_text(4, 29, 1, ui_col.dim, b);
    ui_rect(2, 41, UI_W - 3, 59, ui_col.panel, true, ui_col.border);
    size_t l = strlen(st->pw);
    const char *show = l > 49 ? st->pw + l - 49 : st->pw;
    snprintf(b, sizeof(b), "%s_", show);
    ui_text(6, 47, 1, ui_col.text, b);
    for (int r = 0; r < 4; r++) {
        const char *row = kb[st->layer][r];
        for (int k = 0; k < 10; k++) {
            int x0 = k * 32, y0 = KB_Y0 + r * KB_H;
            char c = row[k], lab[4] = {c, 0};
            const char *label = lab;
            if (c == 1) label = st->layer == 2 ? "abc" : st->layer ? "abc" : "ABC";
            else if (c == 2) label = st->layer == 2 ? "abc" : "#+=";
            else if (c == 3) label = "DEL";
            else if (c == 4) label = "SPC";
            ui_button(x0 + 1, y0 + 1, x0 + 31, y0 + KB_H - 2, ID_KEY + r * 10 + k, false, label);
        }
    }
    static const char *const lb[] = {"BACK", "LISTEN ONLY", "JOIN"};
    buttons4(lb, 3, 4);
}

static void lamp(int i, const char *name, int state, const char *value) {
    int x0 = 2 + i * 79, x1 = x0 + 76;
    ui_rect(x0, 60, x1, 92, state_colour(state), true, ui_col.border);
    uint16_t tc = state == ST_NONE ? ui_col.dim : ui_rgb(0, 0, 0);
    ui_text_center((x0 + x1) / 2, 64, 1, tc, name);
    ui_text_center((x0 + x1) / 2, 78, 1, tc, value);
}

static void ev_short(const ev_t *e, char *b, size_t n) {
    char when[20], d[16];
    fmt_when(when, sizeof(when), e->utc, e->up_s);
    if (e->utc) when[5] = 0; /* HH:MM */
    if (e->cause >= C_NOTE_KICK) {
        if (e->cause == C_NOTE_KICK)
            snprintf(b, n, "%s KICKED ..%02X%02X%02X %s", when, e->mac[0], e->mac[1], e->mac[2], reason_text(e->reason));
        else
            snprintf(b, n, "%s SWITCH TO CH %u ANNOUNCED", when, e->csa_ch);
        return;
    }
    if (e->dur_ds < 600)
        snprintf(d, sizeof(d), "%uS", (e->dur_ds + 5) / 10);
    else
        snprintf(d, sizeof(d), "%uM", (e->dur_ds + 300) / 600);
    snprintf(b, n, "%s %s %s", when, d, cause_title[e->cause]);
}

static void timeline_prepare(void) {
    for (int x = 0; x < 300; x++) {
        int st_ = ST_NONE, a = 255;
        if (!st->long_view) {
            /* 2 s per column, newest right */
            for (int k = 0; k < 2; k++) {
                int back = (299 - x) * 2 + k;
                if (back >= (int)st->nsec || back >= NSEC) continue;
                const sec_t *s = &st->sec[(st->nsec - 1 - back) % NSEC];
                if (s->state > st_) st_ = s->state;
                if (s->air != 255 && (a == 255 || s->air > a)) a = s->air;
            }
        } else {
            int64_t lno = st->long_no - (299 - x);
            if (lno >= 0 && st->long_no - lno < NLONG) {
                st_ = st->lstate[lno % NLONG];
                a = st->lair[lno % NLONG];
            }
        }
        st->tl_col[x] = state_colour(st_);
        st->rf_col[x] = a == 255 ? ui_col.panel : ui_heat(a * 255 / 100);
    }
}

#define TL_Y0 112
#define TL_Y1 128
#define RF_Y0 130
#define RF_Y1 136

static void build_watch(void) {
    char b[64], v[24];
    int64_t now = now_us();
    ui_text(64, 15, 1, ui_col.accent, st->passive ? "LISTENING ONLY" : "JOINED");
    snprintf(b, sizeof(b), "%.24s", st->net.ssid);
    ui_text(4, 29, 1, ui_col.text, b);
    snprintf(b, sizeof(b), "CH %u%s %s", st->ap_ch, is_dfs(st->ap_ch) ? " DFS" : "", st->ap_ch > 14 ? "5G" : "2.4G");
    ui_text(UI_W - 4 - ui_text_width(b, 1), 29, 1, ui_col.dim, b);
    /* big status */
    const char *big;
    uint16_t bc;
    if (!st->ever_up) {
        big = st->passive ? "LISTENING..." : st->wrong_pw ? "WRONG PASSWORD?" : "JOINING...";
        bc = st->wrong_pw ? C_DOWN : C_WARN;
    } else if (st->down) {
        snprintf(v, sizeof(v), "DOWN %lu S", (unsigned long)((now - st->down_us) / 1000000));
        big = v;
        bc = C_DOWN;
    } else {
        big = "WORKING";
        bc = C_OK;
    }
    ui_text(4, 41, 2, bc, big);
    uint32_t mins = (uint32_t)((now - st->watch_us) / 60000000);
    snprintf(b, sizeof(b), "%lu DROP%s IN %luH%02luM", (unsigned long)st->drops, st->drops == 1 ? "" : "S",
             (unsigned long)(mins / 60), (unsigned long)(mins % 60));
    ui_text(UI_W - 4 - ui_text_width(b, 1), 41, 1, ui_col.dim, b);
    if (st->longest_ds) {
        char d[16];
        fmt_dur(d, sizeof(d), st->longest_ds);
        snprintf(b, sizeof(b), "LONGEST %s", d);
        ui_text(UI_W - 4 - ui_text_width(b, 1), 50, 1, ui_col.dim, b);
    }
    /* lamps */
    const sec_t *s = st->nsec ? &st->sec[(st->nsec - 1) % NSEC] : NULL;
    bool heard = air->last_beacon_us && now - air->last_beacon_us < beacon_lost_us();
    int ls = !st->ever_up && !heard ? ST_NONE : heard ? (s && s->rssi && s->rssi < -78 ? ST_WARN : ST_OK) : ST_DOWN;
    if (heard && s && st->passive) snprintf(v, sizeof(v), "%d DBM %u/S", s->rssi ? s->rssi : air->rssi_last, s->beacons);
    else if (heard) snprintf(v, sizeof(v), "%d DBM", s && s->rssi ? s->rssi : air->rssi_last);
    else snprintf(v, sizeof(v), "%s", st->scanning ? "SEARCHING" : "NOT HEARD");
    lamp(0, "ROUTER SIGNAL", ls, v);
    if (st->passive) {
        lamp(1, "LINK", ST_NONE, "NO PASSWORD");
        lamp(2, "ROUTER PING", ST_NONE, "-");
        lamp(3, "INTERNET", ST_NONE, "-");
    } else {
        lamp(1, "LINK", st->sta_ip ? ST_OK : st->ever_up ? ST_DOWN : ST_NONE,
             st->sta_ip ? "CONNECTED" : st->sta_assoc ? "GETTING IP" : "NOT JOINED");
        const ptarget_t *g = &pg->t[T_GW], *n1 = &pg->t[T_N1], *n2 = &pg->t[T_N2];
        int gs = !st->sta_ip || !g->answered ? ST_NONE : g->consec >= GW_DOWN_LOST ? ST_DOWN : g->consec ? ST_WARN : ST_OK;
        if (st->sta_ip && g->answered && g->consec) snprintf(v, sizeof(v), "LOST %u", g->consec);
        else if (st->sta_ip && g->answered) snprintf(v, sizeof(v), "%u MS", g->rtt_ms);
        else snprintf(v, sizeof(v), "%s", st->sta_ip && g->sent > 5 ? "NO REPLY" : "-");
        lamp(2, "ROUTER PING", gs, v);
        bool nd = n1->consec >= NET_DOWN_LOST && n2->consec >= NET_DOWN_LOST;
        int ns = !st->sta_ip || (!n1->answered && !n2->answered && !nd) ? ST_NONE : nd ? ST_DOWN
                 : (n1->consec || n2->consec) ? ST_WARN : ST_OK;
        uint16_t rt = n1->rtt_ms > n2->rtt_ms ? n1->rtt_ms : n2->rtt_ms;
        if (ns == ST_NONE) snprintf(v, sizeof(v), "-");
        else if (nd) snprintf(v, sizeof(v), "NO ANSWER");
        else snprintf(v, sizeof(v), "%u MS", rt);
        lamp(3, "INTERNET", ns, v);
    }
    /* channel line */
    int l = 0;
    b[0] = 0;
    if (s && s->air != 255) l += snprintf(b + l, sizeof(b) - l, "AIR %u%% BUSY, %u%% NOT WI-FI  ", s->air, s->other);
    else if (st->rf_on) l += snprintf(b + l, sizeof(b) - l, "AIR -  ");
    else l += snprintf(b + l, sizeof(b) - l, "SDR OFF  ");
    if (s && s->util != 255) l += snprintf(b + l, sizeof(b) - l, "LOAD %u%%  ", s->util);
    if (s && s->retry != 255) snprintf(b + l, sizeof(b) - l, "RETRY %u%%", s->retry);
    ui_text(4, 98, 1, ui_col.dim, b);
    /* timeline */
    timeline_prepare();
    ui_text(10, 139, 1, ui_col.dim, st->long_view ? "-2 H" : "-10 MIN");
    ui_text_center(160, 139, 1, ui_col.dim, st->long_view ? "-1 H" : "-5 MIN");
    ui_text(310 - ui_text_width("NOW", 1), 139, 1, ui_col.dim, "NOW");
    ui_hit(0, TL_Y0 - 4, UI_W, RF_Y1 + 10, ID_TIMELINE);
    /* last events, newest first */
    int shown = 0;
    for (uint32_t k = 0; k < 4 && k < st->nev; k++) {
        const ev_t *e = &st->ev[(st->nev - 1 - k) % NEV];
        ev_short(e, b, sizeof(b));
        ui_text(4, 152 + k * 13, 1, cause_colour(e->cause), b);
        shown++;
    }
    if (!shown) ui_text(4, 152, 1, ui_col.dim, st->ever_up ? "NO DROPS YET. LEAVE IT RUNNING." : "");
    else ui_hit(0, 148, UI_W, 204, ID_EVENTS);
    static const char *const lb[] = {"SPECTRUM", "NETWORK", "SDR", "DETAILS"};
    buttons4(lb, 4, st->rf_on ? 4 : 0);
}

/* evidence of one event, a line at a time */
static int ev_lines(const ev_t *e, char lines[][56], int max) {
    int n = 0;
#define L(...) (n < max ? snprintf(lines[n++], 56, __VA_ARGS__) : 0)
    char when[20], d[16];
    fmt_when(when, sizeof(when), e->utc, e->up_s);
    if (e->cause < C_NOTE_KICK) {
        fmt_dur(d, sizeof(d), e->dur_ds);
        L("%s  DOWN FOR %s", when, d);
    } else {
        L("%s  (NO OUTAGE HERE)", when);
    }
    switch (e->cause) {
    case C_CHANNEL:
        L("ROUTER MOVED CH %u -> %u", e->ch, e->new_ch ? e->new_ch : e->csa_ch);
        L("%s", is_dfs(e->ch) ? "DFS CHANNEL: RADAR SEEN, IT MUST LEAVE" : "AUTO CHANNEL PICK MOVED IT");
        L("%s", is_dfs(e->ch) ? "FIX: A NON-DFS 5G CHANNEL (36-48, 149+)" : "DEVICES REJOIN ON THE NEW CHANNEL");
        break;
    case C_SILENT: L("ROUTER BEACONS STOPPED, AIR WAS CLEAR"); L("RESTART, CRASH, POWER OR MESH NODE RESET"); break;
    case C_FAKE: L("DISCONNECT FRAMES NOT FROM THE ROUTER"); L("(SIGNAL/SEQUENCE DIFFER): DEAUTH ATTACK?");
        L("FIX: WPA3 / PROTECTED MGMT FRAMES (PMF)"); break;
    case C_KICK_ALL: L("ROUTER SENT DISCONNECT TO EVERYONE"); break;
    case C_KICK_ME: L("ROUTER SENT DISCONNECT TO THIS DEVICE"); break;
    case C_INTERF:
        L("NOT-WI-FI ENERGY ON THE CHANNEL");
        L("%s", e->ch <= 14 ? "MICROWAVE OVEN, CAMERA, BABY MONITOR?" : "ANOTHER RADIO SYSTEM ON THE CHANNEL");
        break;
    case C_BUSY: L("CHANNEL FULL: TOO MUCH TRAFFIC/RETRIES"); break;
    case C_WEAK: L("ROUTER SIGNAL TOO WEAK HERE"); break;
    case C_INTERNET: L("ROUTER ANSWERED, INTERNET DID NOT"); L("ISP LINE OR MODEM, NOT THE WI-FI"); break;
    case C_ROUTER: L("WI-FI UP, ROUTER STOPPED ANSWERING"); L("OVERLOADED OR HUNG ROUTER"); break;
    case C_LINK: L("OUR LINK DROPPED: %u %s", e->sta_reason, reason_text(e->sta_reason)); break;
    case C_NOTE_KICK:
        L("ROUTER THREW OFF DEVICE ..%02X%02X%02X", e->mac[0], e->mac[1], e->mac[2]);
        L("REASON %u %s", e->reason, reason_text(e->reason));
        L("SIGNAL %d DBM%s", e->rssi_before, e->fake ? "  LOOKS FORGED" : "");
        return n;
    case C_NOTE_CSA: L("ROUTER ANNOUNCED A MOVE TO CH %u", e->csa_ch); return n;
    default: L("NOTHING STOOD OUT IN THE EVIDENCE"); break;
    }
    static const char *const parts[] = {"SIGNAL", "LINK", "ROUTER", "INTERNET"};
    char m[48] = "";
    for (int k = 0; k < 4; k++)
        if (e->mask >> k & 1) snprintf(m + strlen(m), sizeof(m) - strlen(m), "%s%s", m[0] ? "+" : "", parts[k]);
    L("DOWN: %s", m);
    if (e->gap_ds) L("BEACONS SILENT %u.%u S", e->gap_ds / 10, e->gap_ds % 10);
    if (e->rssi_before) L("SIGNAL %d DBM BEFORE, LOWEST %d", e->rssi_before, e->rssi_min);
    if (e->kick_all || e->kick_me || e->kick_other)
        L("KICKS: ALL %u, US %u, OTHERS %u  R%u %s", e->kick_all, e->kick_me, e->kick_other, e->reason,
          reason_text(e->reason));
    if (e->air_during != 255)
        L("AIR %u%% BUSY (BEFORE %d%%), %u%% NOT WI-FI", e->air_during, e->air_before == 255 ? -1 : e->air_before,
          e->other_during);
    if (e->rise != -128 && e->rise >= 3) L("NOISE FLOOR UP %d DB", e->rise);
    if (e->util_during != 255) L("ROUTER LOAD %u%% (BEFORE %d%%)", e->util_during, e->util_before == 255 ? -1 : e->util_before);
    if (e->retry_during != 255) L("RETRIES %u%%", e->retry_during);
    if (e->gw_lost || e->net_lost) L("PINGS LOST: ROUTER %u, INTERNET %u", e->gw_lost, e->net_lost);
    if (e->sta_reason && e->cause != C_LINK) L("LINK REASON %u %s", e->sta_reason, reason_text(e->sta_reason));
#undef L
    return n;
}

static void build_event(void) {
    char b[48], lines[14][56];
    ui_text(64, 15, 1, ui_col.accent, "WHAT HAPPENED");
    if (!st->nev) {
        ui_text(4, 40, 1, ui_col.dim, "NO EVENTS YET");
    } else {
        uint32_t avail = st->nev < NEV ? st->nev : NEV;
        if (st->ev_view >= (int)avail) st->ev_view = (int)avail - 1;
        const ev_t *e = &st->ev[(st->nev - 1 - st->ev_view) % NEV];
        snprintf(b, sizeof(b), "%d OF %lu: %s", st->ev_view + 1, (unsigned long)avail, cause_title[e->cause]);
        ui_text(4, 29, 1, cause_colour(e->cause), b);
        int n = ev_lines(e, lines, 14);
        for (int i = 0; i < n; i++) ui_text(4, 42 + i * 12, 1, i == 0 ? ui_col.text : ui_col.dim, lines[i]);
    }
    static const char *const lb[] = {"BACK", "NEWER", "OLDER", NULL};
    buttons4(lb, 4, 0);
}

static void ww_build(void) {
    switch (st->scr) {
    case SCR_SCAN: build_scan(); break;
    case SCR_PICK: build_pick(); break;
    case SCR_PASS: build_pass(); break;
    case SCR_WATCH: build_watch(); break;
    default: build_event(); break;
    }
}

static void ww_render_row(int y, uint16_t *row) {
    uint16_t bg = ui_col.bg;
    if (y >= BTN_Y0) {
        for (int x = 0; x < UI_W; x++) row[x] = ui_col.tool;
        return;
    }
    if (st->scr == SCR_WATCH && y >= TL_Y0 && y <= RF_Y1) {
        for (int x = 0; x < UI_W; x++) {
            int c = x - 10;
            uint16_t col = bg;
            if (c >= 0 && c < 300) {
                if (y <= TL_Y1) col = st->tl_col[c];
                else if (y >= RF_Y0) col = st->rf_col[c];
            }
            row[x] = col;
        }
        /* minute ticks */
        if (y == TL_Y1)
            for (int c = 0; c < 300; c += st->long_view ? 25 : 30) row[10 + c] = ui_col.grid;
        return;
    }
    for (int x = 0; x < UI_W; x++) row[x] = bg;
}

static void key_press(char c) {
    size_t l = strlen(st->pw);
    if (c == 1) st->layer = st->layer == 0 ? 1 : 0;
    else if (c == 2) st->layer = st->layer == 2 ? 0 : 2;
    else if (c == 3) {
        if (l) st->pw[l - 1] = 0;
    } else if (l < 64) {
        st->pw[l] = c == 4 ? ' ' : c;
        st->pw[l + 1] = 0;
        if (st->layer == 1) st->layer = 0; /* shift is for one letter */
    }
}

static void ww_tap(int id, int x, int y) {
    (void)x, (void)y;
    int btn = id - ID_BTN;
    switch (st->scr) {
    case SCR_SCAN:
        if (btn == 0) ui_exit_plugin();
        break;
    case SCR_PICK:
        if (id >= ID_ROW && id < ID_ROW + 6) {
            const pick_t *p = &st->pick[st->pick_top + id - ID_ROW];
            bool same = !strcmp(p->ssid, st->net.ssid);
            target_set(p->ssid, p->bssid, p->ch);
            if (!same) st->net.pw[0] = 0;
            snprintf(st->pw, sizeof(st->pw), "%s", st->net.pw);
            st->layer = 0;
            st->scr = SCR_PASS;
            if (p->auth == WIFI_AUTH_OPEN) {
                st->pw[0] = 0;
            }
        } else if (btn == 0) {
            ui_exit_plugin();
        } else if (btn == 1) {
            st->scr = SCR_SCAN;
            scan_begin(false);
        } else if (btn == 2) {
            st->pick_top = st->pick_top >= 6 ? st->pick_top - 6 : 0;
        } else if (btn == 3) {
            if (st->pick_top + 6 < st->npick) st->pick_top += 6;
        }
        break;
    case SCR_PASS:
        if (id >= ID_KEY && id < ID_KEY + 40) {
            int r = (id - ID_KEY) / 10, k = (id - ID_KEY) % 10;
            key_press(kb[st->layer][r][k]);
        } else if (btn == 0) {
            st->scr = SCR_PICK;
        } else if (btn == 1 || btn == 2) {
            snprintf(st->net.pw, sizeof(st->net.pw), "%s", st->pw);
            st->net.passive = btn == 1;
            if (st->net.passive) saved_store(); /* joined: saved once the password proves right */
            link_stop();
            watch_begin();
        }
        break;
    case SCR_WATCH:
        if (id == ID_TIMELINE) {
            st->long_view = !st->long_view;
        } else if (id == ID_EVENTS || btn == 3) {
            st->ev_view = 0;
            st->scr = SCR_EVENT;
        } else if (btn == 0) {
            ui_exit_plugin();
        } else if (btn == 1) {
            link_stop();
            air->on = false;
            st->scr = SCR_SCAN;
            scan_begin(false);
        } else if (btn == 2) {
            st->rf_on = !st->rf_on;
            ui_message(st->rf_on ? "SDR SNAPSHOTS ON" : "SDR SNAPSHOTS OFF");
        }
        break;
    default:
        if (btn == 0) st->scr = SCR_WATCH;
        else if (btn == 1 && st->ev_view > 0) st->ev_view--;
        else if (btn == 2) st->ev_view++;
        break;
    }
}

static size_t ww_state_save(uint8_t *b, size_t n) {
    if (n < 2) return 0;
    b[0] = 1;
    b[1] = st->rf_on;
    return 2;
}

static void ww_state_load(const uint8_t *b, size_t n) {
    if (n < 2 || b[0] != 1) return;
    st->rf_on = b[1] != 0;
}

/* USB "wifiwatch": state and events as CYD-WW lines */
void wifi_watch_usb(const char *a1, const char *a2) {
    if (!st || !st->active) {
        printf("CYD-WW not running\n");
        return;
    }
    if (a1 && !strcmp(a1, "mute")) {
        int s = a2 ? atoi(a2) : 5;
        if (s <= 0 || s >= 120) s = 5;
        air->mute_until_us = now_us() + (int64_t)s * 1000000;
        printf("CYD-OK wifiwatch mute %d s\n", s);
        return;
    }
    int64_t now = now_us();
    printf("\nCYD-WW net '%s' ch %u %s scr %d up %d down %d mask %u drops %lu longest_ds %u assoc %d ip %d beacons %lu "
           "last_beacon_ms %lld rssi_ema %d rf %d caps %lu base_q4 %ld\n",
           st->net.ssid, st->ap_ch, st->passive ? "listen" : "joined", st->scr, st->ever_up, st->down, st->mask_now,
           (unsigned long)st->drops, st->longest_ds, st->sta_assoc, st->sta_ip, (unsigned long)air->beacons,
           air->last_beacon_us ? (long long)((now - air->last_beacon_us) / 1000) : -1LL, st->rssi_ema, st->rf_on,
           (unsigned long)st->rf_caps, (long)(st->base_x16 / 16));
    if (!st->passive)
        for (int k = 0; k < NT; k++)
            printf("CYD-WWP %d sent %lu ok %lu lost %lu consec %u rtt %u answered %d\n", k, (unsigned long)pg->t[k].sent,
                   (unsigned long)pg->t[k].ok, (unsigned long)pg->t[k].lost, pg->t[k].consec, pg->t[k].rtt_ms,
                   pg->t[k].answered);
    for (int i = 0; i < 10 && i < (int)st->nsec; i++) {
        const sec_t *s = &st->sec[(st->nsec - 1 - i) % NSEC];
        printf("CYD-WWS -%d st %u bcn %u rssi %d load %d air %d other %d rise %d retry %d gw %u/%u net %u/%u rtt %u/%u\n", i,
               s->state, s->beacons, s->rssi, s->util == 255 ? -1 : s->util, s->air == 255 ? -1 : s->air,
               s->other == 255 ? -1 : s->other, s->rise, s->retry == 255 ? -1 : s->retry, s->gw_ok, s->gw_lost,
               s->net_ok, s->net_lost, s->gw_rtt, s->net_rtt);
    }
    uint32_t avail = st->nev < NEV ? st->nev : NEV;
    for (uint32_t k = 0; k < avail; k++) {
        const ev_t *e = &st->ev[(st->nev - avail + k) % NEV];
        char lines[14][56];
        int n = ev_lines(e, lines, 14);
        printf("CYD-WWE %lu %s", (unsigned long)k, cause_title[e->cause]);
        for (int i = 0; i < n; i++) printf(" | %s", lines[i]);
        printf("\n");
    }
    printf("CYD-WW END\n");
}

const plugin_t plugin_watch = {
    .name = "WI-FI WATCH",
    .note = "WHY IT DROPS",
    .frame_us = 30000,
    .start = ww_start,
    .stop = ww_stop,
    .plan = ww_plan,
    .process = ww_process,
    .build = ww_build,
    .render_row = ww_render_row,
    .tap = ww_tap,
    .state_save = ww_state_save,
    .state_load = ww_state_load,
    .no_link = true,
};
