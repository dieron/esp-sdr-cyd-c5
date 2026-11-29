/* Session files and device table of the SURVEY tool (sv_core.h). */
#include "sv_core.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

const char SV_HDR_WIFI[] = "boot_micros,bssid,ssid,channel,rssi,auth,hidden\n";
const char SV_HDR_BLE[] = "boot_micros,mac,addr_type,name,rssi,adv_type,company_id\n";
const char SV_HDR_SYNC[] = "boot_micros,epoch_ms,tz_offset_min,source\n";
const char SV_HDR_SUMMARY[] =
    "kind,id,label,first_boot_micros,last_boot_micros,count,rssi_max,rssi_min,channel,addr_type,auth,company_id\n";
/* only on the card: the service takes the four files above */
const char SV_HDR_GPS[] = "boot_micros,utc,lat,lon,alt_m,acc_m\n";

const char *sv_addr_name(uint8_t t) {
    static const char *const n[] = {"public", "random", "rpa_public", "rpa_random"};
    return t < 4 ? n[t] : "unknown";
}

const char *sv_adv_name(uint8_t t) {
    static const char *const n[] = {"ADV_IND", "ADV_DIRECT_IND", "ADV_SCAN_IND", "ADV_NONCONN_IND", "SCAN_RSP"};
    return t < 5 ? n[t] : "UNKNOWN";
}

const char *sv_company_name(int32_t c) {
    static const struct {
        uint16_t id;
        const char *name;
    } t[] = {
        {0x0002, "INTEL"},   {0x0006, "MICROSOFT"}, {0x000D, "TI"},      {0x000F, "BROADCOM"}, {0x001D, "QUALCOMM"},
        {0x004C, "APPLE"},   {0x0059, "NORDIC"},    {0x0075, "SAMSUNG"}, {0x0087, "GARMIN"},   {0x009E, "BOSE"},
        {0x00C4, "LG"},      {0x00E0, "GOOGLE"},    {0x012D, "SONY"},    {0x0157, "HUAMI"},    {0x0171, "AMAZON"},
        {0x01DA, "LOGITECH"}, {0x02E5, "ESPRESSIF"}, {0x038F, "XIAOMI"}, {0x067C, "TILE"},
    };
    for (size_t i = 0; i < sizeof(t) / sizeof(t[0]); i++)
        if (t[i].id == c) return t[i].name;
    return NULL;
}

void sv_ad_parse(const uint8_t *ad, unsigned len, sv_ble_t *s) {
    s->company = SV_NO_COMPANY;
    s->name[0] = 0;
    bool full = false, have_mfg = false;
    for (unsigned i = 0; i + 1 < len;) {
        unsigned l = ad[i];
        if (!l) break; /* early termination: padding follows */
        if (i + 1 + l > len) break;
        uint8_t type = ad[i + 1];
        const uint8_t *v = ad + i + 2;
        unsigned vl = l - 1;
        if ((type == 0x09 || (type == 0x08 && !full)) && vl && !(type == 0x09 && full)) {
            unsigned k = vl < SV_NAME_LEN - 1 ? vl : SV_NAME_LEN - 1;
            memcpy(s->name, v, k);
            s->name[k] = 0;
            full = type == 0x09;
        } else if (type == 0xFF && vl >= 2 && !have_mfg) {
            s->company = v[0] | v[1] << 8;
            have_mfg = true;
        }
        i += 1 + l;
    }
}

/* RFC 4180 field: always quoted, quotes doubled, control characters dropped. */
static void csv_text(char *out, size_t n, const char *v) {
    size_t k = 0;
    out[k++] = '"';
    for (; *v && k + 4 < n; v++) {
        if (*v == '"') {
            out[k++] = '"';
            out[k++] = '"';
        } else if ((unsigned char)*v >= 0x20) {
            out[k++] = *v;
        }
    }
    out[k++] = '"';
    out[k] = 0;
}

static void mac_text(char *b, const uint8_t *m) {
    snprintf(b, 18, "%02X:%02X:%02X:%02X:%02X:%02X", m[0], m[1], m[2], m[3], m[4], m[5]);
}

static int fits(int l, size_t n) {
    return l > 0 && (size_t)l < n ? l : 0;
}

int sv_row_wifi(char *b, size_t n, const sv_wifi_t *s) {
    char mac[18], ssid[2 * SV_SSID_LEN + 6];
    mac_text(mac, s->mac);
    csv_text(ssid, sizeof(ssid), s->ssid);
    return fits(snprintf(b, n, "%lld,%s,%s,%u,%d,%s,%u\n", (long long)s->t_us, mac, ssid, s->ch, s->rssi,
                         sv_auth_name(s->auth), s->hidden ? 1u : 0u),
                n);
}

static void company_text(char *b, size_t n, int32_t c) {
    if (c == SV_NO_COMPANY) b[0] = 0;
    else snprintf(b, n, "%04X", (unsigned)(c & 0xffff));
}

int sv_row_ble(char *b, size_t n, const sv_ble_t *s) {
    char mac[18], name[2 * SV_NAME_LEN + 6], co[8];
    mac_text(mac, s->mac);
    csv_text(name, sizeof(name), s->name);
    company_text(co, sizeof(co), s->company);
    return fits(snprintf(b, n, "%lld,%s,%s,%s,%d,%s,%s\n", (long long)s->t_us, mac, sv_addr_name(s->addr_type), name,
                         s->rssi, sv_adv_name(s->adv_type), co),
                n);
}

int sv_row_sync(char *b, size_t n, const sv_anchor_t *a, const char *source) {
    char src[40];
    csv_text(src, sizeof(src), source);
    return fits(snprintf(b, n, "%lld,%lld,%d,%s\n", (long long)a->t_us, (long long)a->epoch_ms, a->tz_min, src), n);
}

/* ---------- table ---------- */

void sv_table_clear(sv_table_t *t) {
    if (t->e) memset(t->e, 0, (size_t)t->cap * sizeof(sv_dev_t));
    t->used = t->n[0] = t->n[1] = t->dropped = 0;
}

uint32_t sv_table_limit(const sv_table_t *t) {
    return t->cap / 8 * 7; /* spare slots keep the probing short */
}

static sv_dev_t *claim(sv_table_t *t, uint8_t kind, const uint8_t *mac, int64_t t_us, int8_t rssi) {
    if (!t->e || !t->cap) return NULL;
    uint32_t h = (2166136261u ^ kind) * 16777619u; /* FNV-1a */
    for (int i = 0; i < 6; i++) h = (h ^ mac[i]) * 16777619u;
    uint32_t mask = t->cap - 1;
    for (uint32_t p = 0; p < t->cap; p++) {
        sv_dev_t *d = &t->e[(h + p) & mask];
        if (d->used) {
            if (d->kind == kind && !memcmp(d->mac, mac, 6)) goto found;
            continue;
        }
        if (t->used >= sv_table_limit(t)) break;
        d->used = 1;
        d->kind = kind;
        memcpy(d->mac, mac, 6);
        d->first_us = t_us;
        d->rssi_max = d->rssi_min = rssi;
        d->company = SV_NO_COMPANY;
        t->used++;
        t->n[kind]++;
    found:
        d->last_us = t_us;
        d->count++;
        if (rssi > d->rssi_max) d->rssi_max = rssi;
        if (rssi < d->rssi_min) d->rssi_min = rssi;
        return d;
    }
    t->dropped++;
    return NULL;
}

void sv_table_wifi(sv_table_t *t, const sv_wifi_t *s) {
    sv_dev_t *d = claim(t, SV_WIFI, s->mac, s->t_us, s->rssi);
    if (!d) return;
    d->ch = s->ch;
    d->auth = s->auth;
    if (!d->label[0]) snprintf(d->label, sizeof(d->label), "%s", s->ssid); /* hidden ones may show it later */
}

void sv_table_ble(sv_table_t *t, const sv_ble_t *s) {
    sv_dev_t *d = claim(t, SV_BLE, s->mac, s->t_us, s->rssi);
    if (!d) return;
    d->addr_type = s->addr_type;
    if (s->company != SV_NO_COMPANY) d->company = s->company;
    if (!d->label[0]) snprintf(d->label, sizeof(d->label), "%s", s->name);
}

int sv_row_summary(char *b, size_t n, const sv_dev_t *d) {
    char mac[18], label[2 * SV_SSID_LEN + 6], co[8] = "", ch[8] = "";
    bool w = d->kind == SV_WIFI;
    mac_text(mac, d->mac);
    csv_text(label, sizeof(label), d->label);
    if (w) snprintf(ch, sizeof(ch), "%u", d->ch);
    else company_text(co, sizeof(co), d->company);
    return fits(snprintf(b, n, "%s,%s,%s,%lld,%lld,%lu,%d,%d,%s,%s,%s,%s\n", w ? "wifi" : "ble", mac, label,
                         (long long)d->first_us, (long long)d->last_us, (unsigned long)d->count, d->rssi_max,
                         d->rssi_min, ch, w ? "" : sv_addr_name(d->addr_type), w ? sv_auth_name(d->auth) : "", co),
                n);
}

/* ---------- upload address ---------- */

const char *sv_url_parse(const char *url, sv_url_t *u) {
    memset(u, 0, sizeof(*u));
    while (*url == ' ') url++;
    if (!*url) return "NO UPLOAD SERVER SET";
    if (!strncmp(url, "https://", 8)) return "HTTPS NOT SUPPORTED, USE HTTP://";
    if (strncmp(url, "http://", 7)) return "SERVER MUST START WITH HTTP://";
    url += 7;
    size_t hl = strcspn(url, ":/ ");
    if (!hl || hl >= sizeof(u->host)) return "BAD SERVER NAME";
    memcpy(u->host, url, hl);
    url += hl;
    u->port = 80;
    if (*url == ':') {
        char *end;
        long p = strtol(url + 1, &end, 10);
        if (end == url + 1 || p < 1 || p > 65535) return "BAD SERVER PORT";
        u->port = (uint16_t)p;
        url = end;
    }
    size_t pl = strcspn(url, " ");
    while (pl && url[pl - 1] == '/') pl--;
    if (pl >= sizeof(u->path)) return "SERVER PATH TOO LONG";
    memcpy(u->path, url, pl);
    return NULL;
}

int sv_tz_minutes(int lday, int lhour, int lmin, int gday, int ghour, int gmin) {
    int d = lday - gday; /* days of the year: wraps at the new year */
    if (d > 1) d = -1;
    if (d < -1) d = 1;
    return d * 1440 + (lhour - ghour) * 60 + lmin - gmin;
}
