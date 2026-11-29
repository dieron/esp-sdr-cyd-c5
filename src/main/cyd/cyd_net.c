/* Wi-Fi connection, clock and upload server settings (cyd_net.h). */
#include "cyd_net.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

#include "esp_event.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_sntp.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "nvs.h"

#include "cyd_display.h"
#include "cyd_plugin.h"
#include "cyd_sd.h"
#include "sv_core.h"

static const char *TAG = "net";

#define JOIN_TIMEOUT_US 25000000
#define RETRY_US        1500000

static const struct {
    const char *name, *tz;
} zones[] = {
    {"PACIFIC", "PST8PDT,M3.2.0,M11.1.0"},
    {"MOUNTAIN", "MST7MDT,M3.2.0,M11.1.0"},
    {"ARIZONA", "MST7"},
    {"CENTRAL", "CST6CDT,M3.2.0,M11.1.0"},
    {"EASTERN", "EST5EDT,M3.2.0,M11.1.0"},
    {"ALASKA", "AKST9AKDT,M3.2.0,M11.1.0"},
    {"HAWAII", "HST10"},
    {"UTC", "UTC0"},
    {"UK", "GMT0BST,M3.5.0/1,M10.5.0"},
    {"C EUROPE", "CET-1CEST,M3.5.0,M10.5.0/3"},
    {"KYIV", "EET-2EEST,M3.5.0/3,M10.5.0/4"},
};
#define NZONE (sizeof(zones) / sizeof(zones[0]))

#define NET_MAGIC 0x4e455431u /* "NET1" */
typedef struct {
    uint32_t magic;
    char ssid[33];
    char pw[NET_PW_MAX];
    uint8_t zone, boot_sync;
    char url[NET_URL_MAX];
    char token[NET_TOKEN_MAX];
} net_cfg_t;

/* PSRAM: there is no static RAM to spare */
typedef struct {
    net_cfg_t cfg;
    char cand_ssid[33], cand_pw[NET_PW_MAX];
    bool cand;
    bool taken;
    wifi_band_mode_t band_keep;
    /* connection, from the event task */
    volatile bool active, assoc, got_ip;
    volatile uint32_t ip;
    volatile uint16_t reason;
    volatile uint32_t disc_n;
    uint32_t disc_seen;
    net_state_t state;
    int64_t t0, try_us;
    bool wrong_pw;
    /* clock, from the time server task */
    volatile int64_t sync_t_us, sync_epoch_ms;
    esp_netif_t *netif;
} net_t;
static net_t *nt;

/* ---------- settings ---------- */

static void save(void) {
    nvs_handle_t h;
    nt->cfg.magic = NET_MAGIC;
    lcd_wait_idle(); /* no SPI interrupts while the flash cache is off */
    if (nvs_open("espsdr", NVS_READWRITE, &h) != ESP_OK) return;
    nvs_set_blob(h, "net", &nt->cfg, sizeof(nt->cfg));
    nvs_commit(h);
    nvs_close(h);
}

static void tz_apply(void) {
    setenv("TZ", zones[nt->cfg.zone].tz, 1);
    tzset();
}

void net_init(void) {
    nt = heap_caps_calloc(1, sizeof(net_t), MALLOC_CAP_SPIRAM);
    if (!nt) nt = calloc(1, sizeof(net_t));
    if (!nt) abort();
    nvs_handle_t h;
    size_t len = sizeof(nt->cfg);
    if (nvs_open("espsdr", NVS_READONLY, &h) == ESP_OK) {
        if (nvs_get_blob(h, "net", &nt->cfg, &len) != ESP_OK || len != sizeof(nt->cfg) || nt->cfg.magic != NET_MAGIC)
            memset(&nt->cfg, 0, sizeof(nt->cfg));
        nvs_close(h);
    }
    if (nt->cfg.zone >= NZONE) nt->cfg.zone = 0;
    tz_apply();
}

bool net_have(void) {
    return nt->cfg.ssid[0] || nt->cand;
}

const char *net_ssid(void) {
    return nt->cand ? nt->cand_ssid : nt->cfg.ssid;
}

bool net_known_password(const char *ssid, char *out, size_t n) {
    if (nt->cfg.ssid[0] && !strcmp(ssid, nt->cfg.ssid)) {
        snprintf(out, n, "%s", nt->cfg.pw);
        return true;
    }
    return wifi_watch_password(ssid, out, n);
}

void net_candidate(const char *ssid, const char *pw) {
    snprintf(nt->cand_ssid, sizeof(nt->cand_ssid), "%s", ssid);
    snprintf(nt->cand_pw, sizeof(nt->cand_pw), "%s", pw);
    nt->cand = true;
}

void net_candidate_drop(void) {
    nt->cand = false;
    memset(nt->cand_pw, 0, sizeof(nt->cand_pw));
}

void net_forget(void) {
    net_candidate_drop();
    memset(nt->cfg.ssid, 0, sizeof(nt->cfg.ssid));
    memset(nt->cfg.pw, 0, sizeof(nt->cfg.pw));
    save();
}

/* ---------- connection ---------- */

static void on_event(void *arg, esp_event_base_t base, int32_t id, void *data) {
    (void)arg;
    if (!nt->active) return;
    if (base == WIFI_EVENT && id == WIFI_EVENT_STA_CONNECTED) {
        nt->assoc = true;
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
        const wifi_event_sta_disconnected_t *e = data;
        nt->reason = e->reason;
        nt->assoc = nt->got_ip = false;
        nt->ip = 0;
        nt->disc_n++;
    } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        const ip_event_got_ip_t *e = data;
        nt->ip = e->ip_info.ip.addr;
        nt->got_ip = true;
    } else if (base == IP_EVENT && id == IP_EVENT_STA_LOST_IP) {
        nt->got_ip = false;
        nt->ip = 0;
    }
}

esp_netif_t *net_netif(void) {
    if (!nt->netif) {
        esp_netif_init();
        nt->netif = esp_netif_create_default_wifi_sta();
        esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, on_event, NULL);
        esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP, on_event, NULL);
        esp_event_handler_register(IP_EVENT, IP_EVENT_STA_LOST_IP, on_event, NULL);
    }
    return nt->netif;
}

void net_radio_take(void) {
    if (nt->taken) return;
    nt->taken = true;
    esp_log_level_set(TAG, ESP_LOG_INFO); /* the receiver mutes the others at start */
    sdr_release();
    esp_wifi_get_band_mode(&nt->band_keep);
    esp_wifi_set_band_mode(WIFI_BAND_MODE_AUTO);
    esp_wifi_set_mode(WIFI_MODE_STA);
}

void net_radio_give(void) {
    if (!nt->taken) return;
    net_down();
    nt->taken = false;
    esp_wifi_set_promiscuous(false);
    esp_wifi_set_promiscuous_rx_cb(NULL);
    esp_wifi_set_mode(WIFI_MODE_NULL);
    esp_wifi_set_band_mode(nt->band_keep);
    esp_wifi_set_channel(1, WIFI_SECOND_CHAN_NONE);
    sdr_release(); /* the next capture sets the receiver up again */
}

void net_up(void) {
    nt->state = NET_FAILED;
    nt->reason = 0;
    nt->wrong_pw = false;
    if (!net_have() || !net_netif()) return;
    /* a fresh STA start, so the network interface (created late) starts with it */
    esp_wifi_set_promiscuous(false);
    nt->active = false;
    esp_wifi_set_mode(WIFI_MODE_NULL);
    esp_wifi_set_mode(WIFI_MODE_STA);
    wifi_bandwidths_t bw = {.ghz_2g = WIFI_BW20, .ghz_5g = WIFI_BW20};
    esp_wifi_set_bandwidths(WIFI_IF_STA, &bw);
    wifi_config_t cfg = {0};
    const char *pw = nt->cand ? nt->cand_pw : nt->cfg.pw;
    memcpy(cfg.sta.ssid, net_ssid(), strlen(net_ssid()));
    memcpy(cfg.sta.password, pw, strlen(pw));
    cfg.sta.scan_method = WIFI_ALL_CHANNEL_SCAN;
    cfg.sta.sort_method = WIFI_CONNECT_AP_BY_SIGNAL;
    cfg.sta.threshold.authmode = pw[0] ? WIFI_AUTH_WPA_PSK : WIFI_AUTH_OPEN;
    cfg.sta.pmf_cfg.capable = true;
    cfg.sta.sae_pwe_h2e = WPA3_SAE_PWE_BOTH;
    cfg.sta.failure_retry_cnt = 1;
    esp_wifi_set_config(WIFI_IF_STA, &cfg);
    nt->assoc = nt->got_ip = false;
    nt->ip = 0;
    nt->disc_seen = nt->disc_n;
    nt->t0 = nt->try_us = esp_timer_get_time();
    nt->active = true;
    nt->state = NET_JOINING;
    esp_wifi_connect();
    ESP_LOGI(TAG, "joining");
}

void net_down(void) {
    if (nt->state == NET_OFF) return;
    nt->active = false;
    if (esp_sntp_enabled()) esp_sntp_stop();
    esp_wifi_disconnect();
    nt->assoc = nt->got_ip = false;
    nt->ip = 0;
    nt->state = NET_OFF;
}

net_state_t net_poll(void) {
    int64_t now = esp_timer_get_time();
    if (nt->state == NET_JOINING) {
        if (nt->disc_n != nt->disc_seen) {
            nt->disc_seen = nt->disc_n;
            uint16_t r = nt->reason;
            ESP_LOGI(TAG, "join attempt failed: reason %u", r);
            if (r == 15 || r == 202 || r == 204 || r == 210) nt->wrong_pw = true;
        }
        if (nt->got_ip) {
            nt->state = NET_UP;
            ESP_LOGI(TAG, "online after %lld ms", (long long)((now - nt->t0) / 1000));
            if (nt->cand) { /* it works: keep it */
                memset(nt->cfg.ssid, 0, sizeof(nt->cfg.ssid));
                memset(nt->cfg.pw, 0, sizeof(nt->cfg.pw));
                snprintf(nt->cfg.ssid, sizeof(nt->cfg.ssid), "%s", nt->cand_ssid);
                snprintf(nt->cfg.pw, sizeof(nt->cfg.pw), "%s", nt->cand_pw);
                net_candidate_drop();
                save();
            }
            net_sntp_start();
        } else if (now - nt->t0 > JOIN_TIMEOUT_US) {
            net_down();
            nt->state = NET_FAILED;
        } else if (!nt->assoc && now - nt->try_us > RETRY_US && nt->reason) {
            nt->try_us = now;
            esp_wifi_connect();
        }
    } else if (nt->state == NET_UP && !nt->got_ip) {
        nt->state = NET_FAILED;
    }
    return nt->state;
}

const char *net_fail_text(void) {
    if (!net_have()) return "NO NETWORK SET UP";
    if (nt->wrong_pw) return "WRONG PASSWORD?";
    if (nt->reason == 201) return "NETWORK NOT FOUND";
    return nt->reason ? "COULD NOT JOIN" : "TIMED OUT";
}

uint32_t net_ip(void) {
    return nt->state == NET_UP ? nt->ip : 0;
}

/* ---------- clock ---------- */

static void on_time(struct timeval *tv) {
    /* both clocks at the same moment: the system clock was just set to tv */
    struct timeval now;
    gettimeofday(&now, NULL);
    (void)tv;
    nt->sync_epoch_ms = (int64_t)now.tv_sec * 1000 + now.tv_usec / 1000;
    nt->sync_t_us = esp_timer_get_time();
}

void net_sntp_start(void) {
    if (esp_sntp_enabled()) esp_sntp_stop();
    esp_sntp_setoperatingmode(ESP_SNTP_OPMODE_POLL);
    esp_sntp_setservername(0, "pool.ntp.org");
    esp_sntp_set_sync_mode(SNTP_SYNC_MODE_IMMED);
    esp_sntp_set_time_sync_notification_cb(on_time);
    esp_sntp_init();
}

bool net_clock(int64_t *t_us, int64_t *epoch_ms) {
    if (!nt->sync_t_us) return false;
    if (t_us) *t_us = nt->sync_t_us;
    if (epoch_ms) *epoch_ms = nt->sync_epoch_ms;
    return true;
}

int net_tz_minutes(void) {
    time_t t = time(NULL);
    struct tm l, g;
    localtime_r(&t, &l);
    gmtime_r(&t, &g);
    return sv_tz_minutes(l.tm_yday, l.tm_hour, l.tm_min, g.tm_yday, g.tm_hour, g.tm_min);
}

const char *net_tz_name(void) {
    return zones[nt->cfg.zone].name;
}

void net_tz_next(void) {
    nt->cfg.zone = (uint8_t)((nt->cfg.zone + 1) % NZONE);
    tz_apply();
    save();
}

bool net_boot_sync(void) {
    return nt->cfg.boot_sync;
}

void net_boot_sync_set(bool on) {
    nt->cfg.boot_sync = on;
    save();
}

bool net_sync_blocking(uint32_t ms) {
    int64_t end = esp_timer_get_time() + (int64_t)ms * 1000, t = 0;
    bool ok = false;
    net_radio_take();
    net_up();
    while (esp_timer_get_time() < end && net_poll() != NET_FAILED) {
        ok = net_clock(&t, NULL);
        if (ok) break;
        vTaskDelay(pdMS_TO_TICKS(50));
    }
    net_radio_give();
    return ok;
}

/* ---------- upload server ---------- */

const char *net_url(void) {
    return nt->cfg.url;
}

const char *net_token(void) {
    return nt->cfg.token;
}

void net_server_set(const char *url, const char *token) {
    if (url) snprintf(nt->cfg.url, sizeof(nt->cfg.url), "%s", url);
    if (token) snprintf(nt->cfg.token, sizeof(nt->cfg.token), "%s", token);
    save();
}

bool net_import_conf(void) {
    lcd_wait_idle();
    if (!sd_card_ready()) return false;
    FILE *f = fopen("/sd/survey.conf", "r");
    if (!f) return false;
    char line[192];
    bool any = false;
    while (fgets(line, sizeof(line), f)) {
        char *e = line + strlen(line);
        while (e > line && (unsigned char)e[-1] <= ' ') *--e = 0;
        char *v = strchr(line, '=');
        if (!v) continue;
        *v++ = 0;
        char *k = line;
        while (*k == ' ') k++;
        if (!strncmp(k, "export ", 7)) k += 7;
        size_t l = strlen(v);
        if (l >= 2 && (v[0] == '"' || v[0] == '\'') && v[l - 1] == v[0]) {
            v[l - 1] = 0;
            v++;
        }
        bool url = !strcmp(k, "api_url"), tok = !strcmp(k, "api_token") || !strcmp(k, "SURVEY_TOKEN");
        l = strlen(v);
        if ((url && l < NET_URL_MAX) || (tok && l < NET_TOKEN_MAX)) {
            net_server_set(url ? v : NULL, tok ? v : NULL);
            any = true;
        }
    }
    memset(line, 0, sizeof(line));
    fclose(f);
    remove("/sd/survey.conf"); /* a token must not stay on the card */
    ESP_LOGI(TAG, "survey.conf %s and deleted", any ? "imported" : "not usable");
    return any;
}
