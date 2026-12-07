/* Host test of main/cyd/sv_core.c: parsing, rows, table, address. With a
 * directory argument it also writes a session there for sv_ingest_check.py. */
#include "sv_core.h"

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

const char *sv_auth_name(uint8_t a) {
    return a == 0 ? "OPEN" : a == 3 ? "WPA2" : "UNKNOWN";
}

static void test_ad(void) {
    sv_ble_t s;
    /* flags, complete name "Tag", manufacturer 004C */
    uint8_t ad[] = {2, 1, 6, 4, 9, 'T', 'a', 'g', 5, 0xff, 0x4c, 0x00, 0x10, 0x02};
    sv_ad_parse(ad, sizeof(ad), &s);
    assert(!strcmp(s.name, "Tag") && s.company == 0x004c);
    /* short name, then the complete one wins; a later short one does not */
    uint8_t ad2[] = {3, 8, 'A', 'B', 5, 9, 'A', 'B', 'C', 'D', 3, 8, 'X', 'Y'};
    sv_ad_parse(ad2, sizeof(ad2), &s);
    assert(!strcmp(s.name, "ABCD") && s.company == SV_NO_COMPANY);
    /* truncated field, zero length, empty */
    uint8_t ad3[] = {2, 1, 6, 30, 9, 'T'};
    sv_ad_parse(ad3, sizeof(ad3), &s);
    assert(!s.name[0]);
    uint8_t ad4[] = {0, 9, 'T', 'T'};
    sv_ad_parse(ad4, sizeof(ad4), &s);
    assert(!s.name[0]);
    sv_ad_parse(ad, 0, &s);
    sv_ad_parse(ad, 1, &s);
    uint8_t ad5[] = {1, 9, 1, 0xff, 2, 0xff, 1}; /* empty name, short manufacturer data */
    sv_ad_parse(ad5, sizeof(ad5), &s);
    assert(!s.name[0] && s.company == SV_NO_COMPANY);
    /* a name over the limit */
    uint8_t ad6[62] = {61, 9};
    memset(ad6 + 2, 'n', 60);
    sv_ad_parse(ad6, sizeof(ad6), &s);
    assert(strlen(s.name) == SV_NAME_LEN - 1);
    /* random bytes must never run off the end */
    srand(1);
    for (int k = 0; k < 200000; k++) {
        unsigned n = rand() % 63;
        uint8_t *r = malloc(n ? n : 1);
        for (unsigned i = 0; i < n; i++) r[i] = rand() % 4 ? rand() % 12 : rand();
        sv_ad_parse(r, n, &s);
        assert(strlen(s.name) < SV_NAME_LEN);
        free(r);
    }
}

static void test_rows(void) {
    char b[SV_ROW_MAX];
    sv_wifi_t w = {.t_us = 123456789012LL, .mac = {0xAA, 0xBB, 0xCC, 1, 2, 3}, .ch = 149, .auth = 3, .rssi = -61,
                   .ssid = "My \"net\", ok"};
    assert(sv_row_wifi(b, sizeof(b), &w));
    assert(!strcmp(b, "123456789012,AA:BB:CC:01:02:03,\"My \"\"net\"\", ok\",149,-61,WPA2,0\n"));
    memset(w.ssid, '"', 32);
    w.ssid[32] = 0;
    assert(sv_row_wifi(b, sizeof(b), &w) > 0);
    int quotes = 0;
    for (char *p = b; *p; p++) quotes += *p == '"';
    assert(quotes == 66 && b[strlen(b) - 1] == '\n');
    assert(sv_row_wifi(b, 20, &w) == 0);
    sv_ble_t e = {.t_us = 5, .mac = {1, 2, 3, 4, 5, 6}, .addr_type = 1, .adv_type = 3, .rssi = -90, .company = 0x8843,
                  .name = "x\ny"};
    assert(sv_row_ble(b, sizeof(b), &e));
    assert(!strcmp(b, "5,01:02:03:04:05:06,random,\"xy\",-90,ADV_NONCONN_IND,8843\n"));
    e.company = SV_NO_COMPANY;
    e.name[0] = 0;
    sv_row_ble(b, sizeof(b), &e);
    assert(!strcmp(b, "5,01:02:03:04:05:06,random,\"\",-90,ADV_NONCONN_IND,\n"));
    sv_anchor_t a = {1, 1700000000123LL, -420};
    sv_row_sync(b, sizeof(b), &a, "wifi-ntp");
    assert(!strcmp(b, "1,1700000000123,-420,\"wifi-ntp\"\n"));
}

static void test_table(void) {
    sv_table_t t = {.cap = 64};
    t.e = calloc(64, sizeof(sv_dev_t));
    assert(sv_table_limit(&t) == 56);
    for (int k = 0; k < 3; k++)
        for (int i = 0; i < 70; i++) {
            sv_wifi_t w = {.t_us = k * 100 + i, .ch = 1, .rssi = (int8_t)(-40 - k), .auth = 3};
            w.mac[5] = (uint8_t)i;
            sv_table_wifi(&t, &w);
        }
    assert(t.n[SV_WIFI] == 56 && t.used == 56 && t.dropped == 3 * 14);
    sv_table_clear(&t);
    assert(!t.used && !t.n[0] && !t.dropped);
    /* the same address is one device per band; a hidden name appears later */
    sv_wifi_t w = {.t_us = 10, .ch = 6, .rssi = -50};
    sv_ble_t b = {.t_us = 11, .rssi = -70, .company = SV_NO_COMPANY};
    sv_table_wifi(&t, &w);
    sv_table_ble(&t, &b);
    strcpy(w.ssid, "later");
    w.t_us = 20, w.rssi = -80;
    sv_table_wifi(&t, &w);
    assert(t.n[0] == 1 && t.n[1] == 1);
    for (int i = 0; i < 64; i++)
        if (t.e[i].used && t.e[i].kind == SV_WIFI) {
            char r[SV_ROW_MAX];
            assert(t.e[i].count == 2 && t.e[i].rssi_max == -50 && t.e[i].rssi_min == -80);
            sv_row_summary(r, sizeof(r), &t.e[i]);
            assert(!strcmp(r, "wifi,00:00:00:00:00:00,\"later\",10,20,2,-50,-80,6,,OPEN,\n"));
        }
    free(t.e);
    sv_table_t none = {0};
    sv_table_wifi(&none, &w); /* no memory: nothing to count into */
    assert(!none.used);
}

static void test_url(void) {
    sv_url_t u;
    assert(!sv_url_parse("http://192.168.0.10:8096/", &u) && !strcmp(u.host, "192.168.0.10") && u.port == 8096 &&
           !u.path[0]);
    assert(!sv_url_parse("http://survey-host/survey//", &u) && !strcmp(u.path, "/survey") && u.port == 80);
    assert(sv_url_parse("https://x", &u) && sv_url_parse("", &u) && sv_url_parse("http://", &u));
    assert(sv_url_parse("http://x:0", &u) && sv_url_parse("http://x:99999", &u) && sv_url_parse("ftp://x", &u));
    assert(sv_tz_minutes(10, 17, 0, 11, 0, 0) == -420);
    assert(sv_tz_minutes(364, 17, 0, 0, 1, 0) == -480); /* 31 Dec local, 1 Jan UTC */
    assert(sv_tz_minutes(0, 2, 0, 364, 23, 0) == 180);  /* 1 Jan local, 31 Dec UTC */
    assert(sv_tz_minutes(5, 5, 30, 5, 0, 0) == 330);
}

static void session(const char *dir) {
    char p[300], b[SV_ROW_MAX];
    FILE *fw, *fb, *fs, *fx;
    snprintf(p, sizeof(p), "%s/0007_wifi.csv", dir), fw = fopen(p, "wb");
    snprintf(p, sizeof(p), "%s/0007_ble.csv", dir), fb = fopen(p, "wb");
    snprintf(p, sizeof(p), "%s/0007_sync.csv", dir), fs = fopen(p, "wb");
    snprintf(p, sizeof(p), "%s/0007_summary.csv", dir), fx = fopen(p, "wb");
    fputs(SV_HDR_WIFI, fw), fputs(SV_HDR_BLE, fb), fputs(SV_HDR_SYNC, fs), fputs(SV_HDR_SUMMARY, fx);
    sv_table_t t = {.cap = 4096};
    t.e = calloc(t.cap, sizeof(sv_dev_t));
    sv_anchor_t a = {1000000, 1764300000000LL, -480};
    sv_row_sync(b, sizeof(b), &a, "wifi-ntp"), fputs(b, fs);
    a.t_us += 1800000000LL, a.epoch_ms += 1800000;
    sv_row_sync(b, sizeof(b), &a, "wifi-ntp"), fputs(b, fs);
    static const uint8_t chs[] = {1, 6, 11, 13, 36, 44, 100, 149, 165};
    static const char *const names[] = {"", "Cafe \"Best\"", "a,b", "\xd0\x9a\xd0\xb0\xd0\xb2\xd0\xb0", "trail ",
                                        "x\ty"};
    for (int k = 0; k < 900; k++) {
        sv_wifi_t w = {.t_us = 2000000LL + k * 2000000LL, .ch = chs[k % 9], .rssi = (int8_t)(-30 - k % 60),
                       .auth = k % 2 ? 3 : 0};
        w.mac[0] = 0xE4, w.mac[4] = (uint8_t)(k % 50);
        strcpy(w.ssid, names[k % 50 % 6]);
        w.hidden = !w.ssid[0];
        sv_row_wifi(b, sizeof(b), &w), fputs(b, fw), sv_table_wifi(&t, &w);
        sv_ble_t e = {.t_us = w.t_us + 500, .addr_type = k % 2, .adv_type = k % 5, .rssi = -77,
                      .company = k % 3 ? SV_NO_COMPANY : 0x4c};
        e.mac[0] = 0x40, e.mac[5] = (uint8_t)k, e.mac[4] = (uint8_t)(k >> 8);
        strcpy(e.name, k % 4 ? "" : "Tag, \"1\"");
        sv_row_ble(b, sizeof(b), &e), fputs(b, fb), sv_table_ble(&t, &e);
    }
    for (uint32_t i = 0; i < t.cap; i++)
        if (t.e[i].used) sv_row_summary(b, sizeof(b), &t.e[i]), fputs(b, fx);
    fclose(fw), fclose(fb), fclose(fs), fclose(fx);
    printf("session written: %u APs, %u BLE\n", t.n[0], t.n[1]);
    free(t.e);
}

int main(int argc, char **argv) {
    test_ad();
    test_rows();
    test_table();
    test_url();
    printf("sv_core: all tests passed\n");
    if (argc > 1) session(argv[1]);
    return 0;
}
