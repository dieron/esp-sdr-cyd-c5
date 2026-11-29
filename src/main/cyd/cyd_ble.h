/* Phone link over BLE: position and time from the companion app, hits back to
 * it. Protocol: docs/ble-gps-protocol.md (version 1). */
#pragma once
#include <stdbool.h>
#include <stdint.h>

typedef struct {
    bool valid;        /* a position (not only a time) */
    bool mock;         /* the phone reported a mock location */
    int32_t lat_e7, lon_e7;
    int16_t alt_m;
    uint16_t hacc_dm;  /* 65535 = unknown */
    uint32_t age_ms;   /* age of the position now (receipt age + phone's age) */
} gps_fix_t;

enum { HIT_SRC_FPV = 1, HIT_SRC_RADAR = 2, HIT_REQ = 0x40 /* or-ed into source: asked for by the phone (REQ) */,
       HIT_SIM = 0x80 /* or-ed into source: the simulator was on */ };
/* REQ ops (phone -> board) and reply status (CMD op 3) */
enum { REQ_IDENT_CELL = 1 };
enum { REQ_OK = 0, REQ_NOT_READY = 1, REQ_BAD = 2, REQ_UNKNOWN = 3 };
enum { HIT_PAL = 1, HIT_NTSC, HIT_FM, HIT_DIGITAL, HIT_BURSTS, HIT_RADAR };

typedef struct {
    uint8_t source, cls;
    uint16_t mhz;
    char band;         /* 0 = none */
    uint8_t chan;      /* 0 = none */
    int8_t level_db;
    uint16_t detail1, detail2;
} ble_hit_t;

void ble_start(void);
bool ble_connected(void);
/* The latest position; false when the phone never sent one. */
bool gps_get(gps_fix_t *out);
/* Unix seconds from the phone's clock, 0 when unknown. */
uint32_t gps_utc_now(void);
/* Ask the phone for a fresh fix (no-op when not connected). */
void ble_request_fix(void);
/* A request the phone wrote to REQ (op, argument), once; the app task answers
 * with ble_request_reply() while the window is open (it stays open until then). */
bool ble_take_request(uint8_t *op, uint16_t *arg);
void ble_request_reply(uint8_t op, uint8_t status);
/* Queue a hit for the phone; stamps time and the current position. */
void ble_hit(const ble_hit_t *h);
/* "utc,lat,lon,acc_m" for CSV logs, fields empty when unknown. */
void ble_pos_csv(char *buf, int n);
/* Short status for the UI: "NO PHONE", "PHONE NO FIX", "GPS 4m 2s", "GPS OLD 3m" */
void ble_status_text(char *buf, int n);
/* Link windows (the SDR must not capture while one is open):
 * if (ble_link_due(plugin)) { sdr_release(); ble_link_open();
 *     while (!ble_link_done()) wait; ble_link_close(); } */
bool ble_link_due(bool active);
void ble_link_open(void);
bool ble_link_done(void);
void ble_link_close(void);
bool ble_link_open_now(void);
/* Window lengths in ms (USB "linkwin"; defaults 1500 / 4000). */
void ble_link_timing(uint32_t adv_ms, uint32_t max_ms);
/* Boot counter kept in NVS (the "boot" field of hits). */
uint16_t ble_boot_number(void);
/* Counters for diagnostics. */
void ble_stats(uint32_t *fixes, uint32_t *hits_sent, uint32_t *hits_queued, uint32_t *connects);

/* ---------- SURVEY: the radio stays with Bluetooth and Wi-Fi ---------- */

/* A lasting window (SDR released, caller in charge of the radio): the board
 * advertises slowly and a phone may stay connected, sending positions. */
void ble_session_open(void);
void ble_session_close(void);
/* Now and then: advertising that could not start (host not ready) is tried again. */
void ble_session_poll(void);
/* Passive scan, every advertisement reported (NimBLE task). addr in printing order. */
typedef void (*ble_adv_cb_t)(const uint8_t *addr, uint8_t addr_type, uint8_t adv_type, int8_t rssi, const uint8_t *ad,
                             uint8_t len);
bool ble_scan_start(ble_adv_cb_t cb);
void ble_scan_stop(void);
bool ble_scanning(void);
/* Time written by a phone to the set-time characteristic (the Lilka survey
 * app's service, sync page), oldest first. */
typedef struct {
    int64_t t_us, epoch_ms;
    int16_t tz_min;
} ble_anchor_t;
bool ble_take_anchor(ble_anchor_t *a);
