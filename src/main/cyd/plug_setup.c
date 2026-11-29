/* WI-FI SETUP (MENU): the system's Wi-Fi network, the clock and time zone, and
 * the server SURVEY uploads to (cyd_net.h keeps them). The connection itself
 * lasts only while a screen that needs it is open: the SDR needs the radio. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "esp_event.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_wifi.h"

#include "cyd_kbd.h"
#include "cyd_net.h"
#include "cyd_plugin.h"
#include "sv_core.h"

#define MAXAP  40
#define NPICK  24
#define BTN_Y0 208
#define ROW_Y0 42
#define ROW_H  27

enum { SCR_MAIN, SCR_SCAN, SCR_PICK, SCR_KEYS };
enum { K_PASS, K_URL, K_TOKEN };
enum { ID_BTN = 1, ID_ROW = 10, ID_KEY = 20 };

typedef struct {
    char ssid[33];
    uint8_t ch, auth, b5;
    int8_t rssi;
} pick_t;

typedef struct {
    bool active;
    int scr, what;
    volatile bool scan_done;
    int64_t scan_us;
    wifi_ap_record_t *aps;
    pick_t pick[NPICK];
    int npick, top;
    char ssid[33];
    char edit[NET_URL_MAX];
    int layer;
    int64_t forget_us;
} su_t;
static su_t *st;
static bool handler;

static void on_scan_done(void *arg, esp_event_base_t base, int32_t id, void *data) {
    (void)arg, (void)base, (void)id, (void)data;
    if (st && st->active) st->scan_done = true;
}

static bool su_start(void) {
    if (!st) st = heap_caps_calloc(1, sizeof(su_t), MALLOC_CAP_SPIRAM);
    if (!st) return false;
    if (!handler) {
        esp_event_handler_register(WIFI_EVENT, WIFI_EVENT_SCAN_DONE, on_scan_done, NULL);
        handler = true;
    }
    st->active = true;
    st->scr = SCR_MAIN;
    st->forget_us = 0;
    net_radio_take();
    if (net_import_conf()) ui_message("SERVER SETTINGS IMPORTED");
    return true;
}

static void su_stop(void) {
    if (st->scr == SCR_SCAN) esp_wifi_scan_stop();
    st->active = false;
    memset(st->edit, 0, sizeof(st->edit));
    net_candidate_drop();
    net_radio_give();
}

static void scan_begin(void) {
    net_down();
    esp_wifi_set_mode(WIFI_MODE_STA);
    wifi_scan_config_t sc = {0};
    sc.scan_type = WIFI_SCAN_TYPE_ACTIVE;
    sc.scan_time.active.min = 40;
    sc.scan_time.active.max = 90;
    sc.scan_time.passive = 110;
    st->scan_done = false;
    st->scan_us = esp_timer_get_time();
    if (esp_wifi_scan_start(&sc, false) != ESP_OK) st->scan_done = true;
    st->scr = SCR_SCAN;
}

static int cmp_pick(const void *a, const void *b) {
    return ((const pick_t *)b)->rssi - ((const pick_t *)a)->rssi;
}

static void scan_finish(void) {
    uint16_t n = MAXAP;
    if (!st->aps) st->aps = heap_caps_calloc(MAXAP, sizeof(wifi_ap_record_t), MALLOC_CAP_SPIRAM);
    if (!st->aps || esp_wifi_scan_get_ap_records(&n, st->aps) != ESP_OK) n = 0;
    esp_wifi_clear_ap_list();
    st->npick = 0;
    for (int i = 0; i < n; i++) {
        const wifi_ap_record_t *r = &st->aps[i];
        if (!r->ssid[0]) continue;
        int k;
        for (k = 0; k < st->npick; k++)
            if (!strcmp(st->pick[k].ssid, (const char *)r->ssid)) break;
        if (k == st->npick) {
            if (st->npick >= NPICK) continue;
            st->npick++;
            memset(&st->pick[k], 0, sizeof(pick_t));
            snprintf(st->pick[k].ssid, sizeof(st->pick[k].ssid), "%s", (const char *)r->ssid);
            st->pick[k].rssi = -128;
            st->pick[k].auth = r->authmode;
        }
        pick_t *p = &st->pick[k];
        p->b5 |= r->primary > 14 ? 2 : 1;
        if (r->rssi > p->rssi) {
            p->rssi = r->rssi;
            p->ch = r->primary;
        }
    }
    qsort(st->pick, st->npick, sizeof(st->pick[0]), cmp_pick);
    st->top = 0;
    st->scr = SCR_PICK;
}

static bool su_plan(plug_capture_t *c) {
    (void)c;
    net_poll();
    if (st->scr == SCR_SCAN && (st->scan_done || esp_timer_get_time() - st->scan_us > 15000000)) scan_finish();
    return false;
}

static void su_process(const uint32_t *w, const plug_capture_t *c, int64_t t) {
    (void)w, (void)c, (void)t;
}

/* ---------- drawing ---------- */

static void buttons(const char *const *l, int n, int on_mask) {
    for (int i = 0; i < n; i++)
        if (l[i]) ui_button(i * UI_W / n + 1, BTN_Y0 + 1, (i + 1) * UI_W / n - 1, UI_H, ID_BTN + i, (on_mask >> i) & 1, l[i]);
}

static void row(int i, const char *name, const char *value, uint16_t col) {
    int y0 = ROW_Y0 + i * ROW_H;
    char b[40];
    ui_button(2, y0, UI_W - 3, y0 + ROW_H - 3, ID_ROW + i, false, NULL);
    ui_text(8, y0 + 9, 1, ui_col.dim, name);
    snprintf(b, sizeof(b), "%.35s", value);
    ui_text(104, y0 + 9, 1, col, b);
}

static void build_main(void) {
    char b[64];
    ui_text(64, 15, 1, ui_col.accent, "WI-FI, CLOCK, SERVER");
    uint16_t good = ui_rgb(40, 200, 90), warn = ui_rgb(240, 200, 40);
    ui_text(4, 30, 1, ui_col.dim, "TAP A LINE TO CHANGE IT");
    row(0, "NETWORK", net_have() ? net_ssid() : "CHOOSE...", net_have() ? ui_col.text : warn);
    net_state_t s = net_poll();
    uint16_t col = ui_col.text;
    if (s == NET_UP) {
        uint32_t ip = net_ip();
        snprintf(b, sizeof(b), "CONNECTED  %u.%u.%u.%u", (unsigned)(ip & 255), (unsigned)(ip >> 8 & 255),
                 (unsigned)(ip >> 16 & 255), (unsigned)(ip >> 24));
        col = good;
    } else if (s == NET_JOINING) {
        snprintf(b, sizeof(b), "JOINING...");
        col = warn;
    } else if (s == NET_FAILED) {
        snprintf(b, sizeof(b), "%s  (TAP: AGAIN)", net_fail_text());
        col = ui_rgb(240, 80, 60);
    } else {
        snprintf(b, sizeof(b), "%s", net_have() ? "TAP TO TEST" : "-");
    }
    row(1, "CONNECTION", b, col);
    int64_t t = 0;
    time_t now = time(NULL);
    if (now > 1700000000) {
        struct tm tm;
        localtime_r(&now, &tm);
        int l = snprintf(b, sizeof(b), "%04d-%02d-%02d %02d:%02d:%02d", tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday,
                         tm.tm_hour, tm.tm_min, tm.tm_sec);
        if (net_clock(&t, NULL))
            snprintf(b + l, sizeof(b) - l, "  SET %u M AGO", (unsigned)((esp_timer_get_time() - t) / 60000000));
        row(2, "CLOCK", b, net_clock(NULL, NULL) ? good : ui_col.text);
    } else {
        row(2, "CLOCK", "NOT SET (CONNECT TO SET IT)", ui_col.dim);
    }
    row(3, "TIME ZONE", net_tz_name(), ui_col.text);
    row(4, "SET AT START", net_boot_sync() ? "ON: JOIN WI-FI AT POWER-ON" : "OFF", ui_col.text);
    const char *u = net_url(), *tok = net_token();
    size_t ul = strlen(u), tl = strlen(tok);
    if (!ul) snprintf(b, sizeof(b), "SURVEY SERVER: NONE");
    else snprintf(b, sizeof(b), "%s", ul > 31 ? u + ul - 31 : u);
    /* the last row: server left, token right */
    int y0 = ROW_Y0 + 5 * ROW_H;
    ui_button(2, y0, 218, y0 + ROW_H - 3, ID_ROW + 5, false, NULL);
    ui_text(8, y0 + 9, 1, ul ? ui_col.text : ui_col.dim, b);
    ui_button(221, y0, UI_W - 3, y0 + ROW_H - 3, ID_ROW + 6, false, NULL);
    if (tl >= 8) snprintf(b, sizeof(b), "TOKEN ..%s", tok + tl - 4);
    else snprintf(b, sizeof(b), tl ? "TOKEN SET" : "NO TOKEN");
    ui_text(227, y0 + 9, 1, tl ? ui_col.text : ui_col.dim, b);
    const char *l[] = {"DONE", s == NET_UP || s == NET_JOINING ? "DISCONNECT" : "CONNECT", "FORGET"};
    buttons(l, 3, 0);
}

static void build_scan(void) {
    ui_text(64, 15, 1, ui_col.accent, "FINDING NETWORKS");
    ui_text_center(UI_W / 2, 100, 2, ui_col.text, "LOOKING FOR");
    ui_text_center(UI_W / 2, 122, 2, ui_col.text, "NETWORKS...");
    static const char *const l[] = {"BACK", NULL, NULL, NULL};
    buttons(l, 4, 0);
}

static void build_pick(void) {
    char b[64];
    ui_text(64, 15, 1, ui_col.accent, "CHOOSE A NETWORK");
    snprintf(b, sizeof(b), "%d NETWORKS", st->npick);
    ui_text(4, 29, 1, ui_col.dim, b);
    for (int r = 0; r < 6 && st->top + r < st->npick; r++) {
        const pick_t *p = &st->pick[st->top + r];
        int y0 = 41 + r * 27;
        ui_button(2, y0, UI_W - 3, y0 + 25, ID_ROW + r, !strcmp(p->ssid, net_ssid()), NULL);
        ui_text(8, y0 + 4, 1, ui_col.text, p->ssid);
        snprintf(b, sizeof(b), "%d DBM  %s  %s", p->rssi, p->b5 == 3 ? "2.4+5G" : p->b5 == 2 ? "5G" : "2.4G",
                 sv_auth_name(p->auth));
        ui_text(8, y0 + 15, 1, ui_col.dim, b);
    }
    if (!st->npick) ui_text_center(UI_W / 2, 110, 1, ui_col.dim, "NO NETWORKS HEARD");
    static const char *const l[] = {"BACK", "RESCAN", "UP", "DOWN"};
    buttons(l, 4, 0);
}

static void build_keys(void) {
    char b[64];
    static const char *const what[] = {"PASSWORD", "UPLOAD SERVER", "UPLOAD TOKEN"};
    ui_text(64, 15, 1, ui_col.accent, what[st->what]);
    if (st->what == K_PASS) snprintf(b, sizeof(b), "PASSWORD OF %.32s", st->ssid);
    else if (st->what == K_URL) snprintf(b, sizeof(b), "LIKE http://192.168.0.10:8096");
    else snprintf(b, sizeof(b), "OR PUT IT IN survey.conf ON THE CARD");
    ui_text(4, 29, 1, ui_col.dim, b);
    kbd_field(st->edit);
    kbd_build(ID_KEY, st->layer);
    const char *l[] = {"BACK", "CLEAR", st->what == K_PASS ? "JOIN" : "SAVE"};
    buttons(l, 3, 4);
}

static void su_build(void) {
    switch (st->scr) {
    case SCR_MAIN: build_main(); break;
    case SCR_SCAN: build_scan(); break;
    case SCR_PICK: build_pick(); break;
    default: build_keys(); break;
    }
}

static void su_render_row(int y, uint16_t *r) {
    uint16_t c = y >= BTN_Y0 ? ui_col.tool : ui_col.bg;
    for (int x = 0; x < UI_W; x++) r[x] = c;
}

/* ---------- taps ---------- */

static void edit(int what, const char *text) {
    st->what = what;
    snprintf(st->edit, sizeof(st->edit), "%s", text);
    st->layer = 0;
    st->scr = SCR_KEYS;
}

static void tap_main(int id) {
    net_state_t s = net_poll();
    int64_t now = esp_timer_get_time();
    switch (id) {
    case ID_ROW + 0: scan_begin(); break;
    case ID_ROW + 1:
        if (s != NET_UP && s != NET_JOINING && net_have()) net_up();
        break;
    case ID_ROW + 2:
        if (s == NET_UP) net_sntp_start();
        else if (s != NET_JOINING && net_have()) net_up();
        break;
    case ID_ROW + 3: net_tz_next(); break;
    case ID_ROW + 4: net_boot_sync_set(!net_boot_sync()); break;
    case ID_ROW + 5: edit(K_URL, net_url()[0] ? net_url() : "http://"); break;
    case ID_ROW + 6: edit(K_TOKEN, ""); break; /* the stored one is never shown */
    case ID_BTN + 0: ui_exit_plugin(); break;
    case ID_BTN + 1:
        if (s == NET_UP || s == NET_JOINING) net_down();
        else if (net_have()) net_up();
        else scan_begin();
        break;
    case ID_BTN + 2:
        if (now - st->forget_us < 3000000) {
            net_down();
            net_forget();
            st->forget_us = 0;
            ui_message("WI-FI FORGOTTEN");
        } else {
            st->forget_us = now;
            ui_message("TAP AGAIN TO FORGET");
        }
        break;
    }
}

static void tap_keys(int id) {
    if (id >= ID_KEY && id < ID_KEY + KBD_KEYS) {
        kbd_key(id - ID_KEY, st->edit, st->what == K_PASS ? NET_PW_MAX : sizeof(st->edit), &st->layer);
        return;
    }
    if (id == ID_BTN) {
        st->scr = st->what == K_PASS ? SCR_PICK : SCR_MAIN;
    } else if (id == ID_BTN + 1) {
        st->edit[0] = 0;
        return;
    } else if (id == ID_BTN + 2) {
        if (st->what == K_PASS) {
            net_candidate(st->ssid, st->edit);
            net_up();
        } else if (st->what == K_URL) {
            sv_url_t u;
            const char *bad = st->edit[0] ? sv_url_parse(st->edit, &u) : NULL;
            if (bad) {
                ui_message(bad);
                return;
            }
            net_server_set(st->edit, NULL);
        } else if (st->edit[0]) { /* an empty field keeps the old token */
            net_server_set(NULL, st->edit);
        }
        st->scr = SCR_MAIN;
    } else {
        return;
    }
    memset(st->edit, 0, sizeof(st->edit));
}

static void su_tap(int id, int x, int y) {
    (void)x, (void)y;
    switch (st->scr) {
    case SCR_MAIN: tap_main(id); break;
    case SCR_SCAN:
        if (id == ID_BTN) {
            esp_wifi_scan_stop();
            st->scr = SCR_MAIN;
        }
        break;
    case SCR_PICK:
        if (id >= ID_ROW && id < ID_ROW + 6 && st->top + id - ID_ROW < st->npick) {
            const pick_t *p = &st->pick[st->top + id - ID_ROW];
            snprintf(st->ssid, sizeof(st->ssid), "%s", p->ssid);
            if (p->auth == WIFI_AUTH_OPEN) {
                net_candidate(p->ssid, "");
                net_up();
                st->scr = SCR_MAIN;
            } else {
                edit(K_PASS, "");
                net_known_password(p->ssid, st->edit, NET_PW_MAX);
            }
        } else if (id == ID_BTN) {
            st->scr = SCR_MAIN;
        } else if (id == ID_BTN + 1) {
            scan_begin();
        } else if (id == ID_BTN + 2) {
            st->top = st->top >= 6 ? st->top - 6 : 0;
        } else if (id == ID_BTN + 3 && st->top + 6 < st->npick) {
            st->top += 6;
        }
        break;
    default: tap_keys(id); break;
    }
}

const plugin_t plugin_setup = {
    .name = "WI-FI SETUP",
    .note = "SETTINGS",
    .frame_us = 30000,
    .start = su_start,
    .stop = su_stop,
    .plan = su_plan,
    .process = su_process,
    .build = su_build,
    .render_row = su_render_row,
    .tap = su_tap,
    .no_link = true,
};
