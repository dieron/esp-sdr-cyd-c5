#pragma once
/* Portable part of the SURVEY tool: the session file format and the table of
 * devices. No ESP-IDF calls, so it is tested on a PC (lab/sv_test.c).
 *
 * The CSV format is the one of the Lilka survey app (wifi-ble-scanner), read
 * by the survey service, which checks the headers exactly: do not change a
 * column here without changing service/survey/ingest.py. */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define SV_SSID_LEN   33
#define SV_NAME_LEN   29
#define SV_NO_COMPANY (-1)
#define SV_ROW_MAX    256 /* longest CSV row: all 32 SSID bytes quotes, doubled */

typedef struct {
    int64_t t_us; /* esp_timer time at the end of the channel dwell */
    uint8_t mac[6];
    uint8_t ch, auth, hidden;
    int8_t rssi;
    char ssid[SV_SSID_LEN];
} sv_wifi_t;

typedef struct {
    int64_t t_us;
    uint8_t mac[6];    /* printing order */
    uint8_t addr_type; /* 0 public, 1 random, 2 rpa_public, 3 rpa_random */
    uint8_t adv_type;  /* 0 ADV_IND .. 4 SCAN_RSP */
    int8_t rssi;
    int32_t company; /* SV_NO_COMPANY = no manufacturer data */
    char name[SV_NAME_LEN];
} sv_ble_t;

typedef struct {
    int64_t t_us;
    int64_t epoch_ms;
    int16_t tz_min;
} sv_anchor_t;

extern const char SV_HDR_WIFI[], SV_HDR_BLE[], SV_HDR_SYNC[], SV_HDR_SUMMARY[], SV_HDR_GPS[];

/* Names as written to the files. sv_auth_name() is the board's (wifi_auth_mode_t). */
const char *sv_auth_name(uint8_t auth);
const char *sv_addr_name(uint8_t t);
const char *sv_adv_name(uint8_t t);
/* Company name for the screen, NULL when not in the short list. */
const char *sv_company_name(int32_t c);

/* Advertising data -> name and company id of s. */
void sv_ad_parse(const uint8_t *ad, unsigned len, sv_ble_t *s);

/* One CSV row with its newline; returns its length, 0 if it does not fit. */
int sv_row_wifi(char *b, size_t n, const sv_wifi_t *s);
int sv_row_ble(char *b, size_t n, const sv_ble_t *s);
int sv_row_sync(char *b, size_t n, const sv_anchor_t *a, const char *source);

/* ---------- every device of a session ---------- */

enum { SV_WIFI, SV_BLE };
typedef struct {
    uint8_t used, kind;
    uint8_t mac[6];
    uint8_t ch, addr_type, auth;
    int8_t rssi_max, rssi_min;
    uint32_t count;
    int32_t company;
    int64_t first_us, last_us;
    char label[SV_SSID_LEN];
} sv_dev_t;

typedef struct {
    sv_dev_t *e;       /* cap entries, all zero at first (the caller allocates) */
    uint32_t cap;      /* a power of two */
    uint32_t used;
    uint32_t n[2];     /* unique devices per kind */
    uint32_t dropped;  /* sightings of devices that did not fit: the summary is incomplete */
} sv_table_t;

void sv_table_clear(sv_table_t *t);
uint32_t sv_table_limit(const sv_table_t *t);
void sv_table_wifi(sv_table_t *t, const sv_wifi_t *s);
void sv_table_ble(sv_table_t *t, const sv_ble_t *s);
/* Summary row of one entry. */
int sv_row_summary(char *b, size_t n, const sv_dev_t *d);

/* ---------- upload address ---------- */

typedef struct {
    char host[64];
    char path[64]; /* without the last '/', may be empty */
    uint16_t port;
} sv_url_t;
/* NULL when fine, else why not (for the screen). */
const char *sv_url_parse(const char *url, sv_url_t *u);

/* Minutes east of UTC from the same instant as local and as UTC broken-down time. */
int sv_tz_minutes(int lday, int lhour, int lmin, int gday, int ghour, int gmin);
