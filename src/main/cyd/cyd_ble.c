/* Phone link over BLE (NimBLE, GATT peripheral). The companion app connects,
 * writes FIX records (position and time) and receives HIT records by
 * indication. Protocol: docs/ble-gps-protocol.md (version 1). */
#include "cyd_ble.h"
#include "cyd_plugin.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "host/ble_hs.h"
#include "host/util/util.h"
#include "nimble/nimble_port.h"
#include "nimble/nimble_port_freertos.h"
#include "nvs.h"
#include "services/gap/ble_svc_gap.h"
#include "services/gatt/ble_svc_gatt.h"


static const char *TAG = "ble";

/* c5d7XXXX-5d2b-4f3a-9e61-0b1e5f7a3c42, little-endian byte order. */
#define UUID_C5D7(x)                                                                                            \
    BLE_UUID128_INIT(0x42, 0x3c, 0x7a, 0x5f, 0x1e, 0x0b, 0x61, 0x9e, 0x3a, 0x4f, 0x2b, 0x5d, (x) & 0xff, (x) >> 8, \
                     0xd7, 0xc5)
static const ble_uuid128_t uuid_svc = UUID_C5D7(0x0001);
static const ble_uuid128_t uuid_fix = UUID_C5D7(0x0002);
static const ble_uuid128_t uuid_cmd = UUID_C5D7(0x0003);
static const ble_uuid128_t uuid_hit = UUID_C5D7(0x0004);
static const ble_uuid128_t uuid_info = UUID_C5D7(0x0005);
static const ble_uuid128_t uuid_req = UUID_C5D7(0x0006);
/* Time from a phone's browser, as the Lilka survey app takes it:
 * service f7a3c2d0-1b4e-4c9a-9d61-2e8f5a0b7c31, characteristic ...d1... */
#define UUID_F7A3(x)                                                                                           \
    BLE_UUID128_INIT(0x31, 0x7c, 0x0b, 0x5a, 0x8f, 0x2e, 0x61, 0x9d, 0x9a, 0x4c, 0x4e, 0x1b, (x), 0xc2, 0xa3, 0xf7)
static const ble_uuid128_t uuid_time_svc = UUID_F7A3(0xd0);
static const ble_uuid128_t uuid_time_set = UUID_F7A3(0xd1);

#define HITQ 64
#define HIT_LEN 32
#define CONN_NONE 0xffff

static portMUX_TYPE lock = portMUX_INITIALIZER_UNLOCKED;
static uint16_t h_cmd, h_hit;
static volatile uint16_t conn = CONN_NONE;
static volatile bool sub_cmd, sub_hit, started, synced, advertising, in_flight;
static uint8_t own_addr_type;
static char dev_name[16] = "ESP-SDR";
static uint8_t cmd_seq;
/* REQ from the phone, waiting for the app task (under lock) */
static volatile bool req_pending;
static uint8_t req_op;
static uint16_t req_arg;

/* Last FIX, under lock. */
static struct {
    bool have, valid, mock;
    int32_t lat, lon;
    int16_t alt;
    uint16_t hacc, age_ds;
    uint32_t utc, got_ms;
    bool have_utc;
    uint32_t utc_base, utc_base_ms;
} fix;

/* Hit queue (PSRAM): oldest at q_tail. q_ms: uptime of each hit, q_age: age
 * of the position stamped on it (ms, UINT32_MAX = none), so a FIX that comes
 * soon after the hit can replace a staler one before sending. */
static uint8_t (*q)[HIT_LEN];
static uint32_t *q_ms, *q_age;
static int q_head, q_tail, q_count;
static uint16_t hit_seq, boot_no;
static uint32_t n_fix, n_sent, n_conn;

static uint32_t ms_now(void) { return (uint32_t)(esp_timer_get_time() / 1000); }

static void put16(uint8_t *p, uint16_t v) { p[0] = v; p[1] = v >> 8; }
static void put32(uint8_t *p, uint32_t v) { put16(p, v); put16(p + 2, v >> 16); }
static uint16_t get16(const uint8_t *p) { return p[0] | p[1] << 8; }
static uint32_t get32(const uint8_t *p) { return get16(p) | (uint32_t)get16(p + 2) << 16; }

static void advertise(void);
static void pump(void);

/* Link windows: the receiver holds the radio in a forced RX mode, so the
 * board talks to the phone in short windows with the SDR stopped
 * (docs/ble-gps-protocol.md). */
static uint32_t win_adv_ms = 1500; /* close if the phone has not connected by then */
static uint32_t win_max_ms = 4000;
#define WIN_LINGER_MS 150
static volatile bool win_open;
static volatile bool session; /* ble_session_open() */
/* set-time writes waiting for the app task (under lock) */
static ble_anchor_t anchor_q[4];
static uint8_t anchor_n;
static volatile ble_adv_cb_t scan_cb;
static volatile bool scanning;
static uint32_t win_t0, win_fix0, win_conn0, win_done_ms, last_win_end;
static bool phone_seen;
static unsigned misses;

static void on_fix(const uint8_t *b, int len) {
    if (len < 20 || b[0] < 1) return;
    uint8_t fl = b[1];
    uint32_t now = ms_now();
    portENTER_CRITICAL(&lock);
    fix.have = true;
    fix.valid = fl & 1;
    fix.mock = fl & 8;
    if (fix.valid) {
        fix.lat = (int32_t)get32(b + 2);
        fix.lon = (int32_t)get32(b + 6);
        fix.alt = (fl & 2) ? (int16_t)get16(b + 10) : 0;
        fix.hacc = get16(b + 12);
        fix.age_ds = get16(b + 18);
        fix.got_ms = now;
    }
    if (fl & 4) {
        fix.have_utc = true;
        fix.utc_base = get32(b + 14);
        fix.utc_base_ms = now;
    }
    n_fix++;
    portEXIT_CRITICAL(&lock);
}

static int access_cb(uint16_t ch, uint16_t ah, struct ble_gatt_access_ctxt *ctxt, void *arg) {
    (void)ch;
    (void)ah;
    int which = (int)(intptr_t)arg;
    ESP_LOGD(TAG, "att op %d chr %d", ctxt->op, which);
    if (which == 2 && ctxt->op == BLE_GATT_ACCESS_OP_WRITE_CHR) {
        uint8_t b[32];
        uint16_t len = 0;
        ble_hs_mbuf_to_flat(ctxt->om, b, sizeof(b), &len); /* longer records: extra bytes dropped */
        if (len < 20) return BLE_ATT_ERR_INVALID_ATTR_VALUE_LEN;
        on_fix(b, len);
        return 0;
    }
    if (which == 6 && ctxt->op == BLE_GATT_ACCESS_OP_WRITE_CHR) {
        uint8_t b[16];
        uint16_t len = 0;
        ble_hs_mbuf_to_flat(ctxt->om, b, sizeof(b), &len);
        if (len < 4 || b[0] < 1) return BLE_ATT_ERR_INVALID_ATTR_VALUE_LEN;
        portENTER_CRITICAL(&lock);
        req_op = b[1];
        req_arg = get16(b + 2);
        req_pending = true;
        portEXIT_CRITICAL(&lock);
        return 0;
    }
    if (which == 7 && ctxt->op == BLE_GATT_ACCESS_OP_WRITE_CHR) {
        ble_anchor_t a = {.t_us = esp_timer_get_time()};
        uint8_t b[10];
        uint16_t len = 0;
        ble_hs_mbuf_to_flat(ctxt->om, b, sizeof(b), &len);
        if (len < 8) return BLE_ATT_ERR_INVALID_ATTR_VALUE_LEN;
        a.epoch_ms = (int64_t)((uint64_t)get32(b + 4) << 32 | get32(b));
        a.tz_min = len >= 10 ? (int16_t)get16(b + 8) : 0;
        portENTER_CRITICAL(&lock);
        if (session && anchor_n < 4) anchor_q[anchor_n++] = a;
        portEXIT_CRITICAL(&lock);
        return 0;
    }
    if (which == 5 && ctxt->op == BLE_GATT_ACCESS_OP_READ_CHR) {
        char s[40];
        int n = snprintf(s, sizeof(s), "ESP-SDR-C5 %s proto 1", FW_VERSION);
        return os_mbuf_append(ctxt->om, s, n) == 0 ? 0 : BLE_ATT_ERR_INSUFFICIENT_RES;
    }
    return 0; /* CMD and HIT have no value to read */
}

static const struct ble_gatt_svc_def svcs[] = {
    {
        .type = BLE_GATT_SVC_TYPE_PRIMARY,
        .uuid = &uuid_svc.u,
        .characteristics =
            (struct ble_gatt_chr_def[]){
                {.uuid = &uuid_fix.u, .access_cb = access_cb, .arg = (void *)2,
                 .flags = BLE_GATT_CHR_F_WRITE | BLE_GATT_CHR_F_WRITE_NO_RSP},
                {.uuid = &uuid_cmd.u, .access_cb = access_cb, .arg = (void *)3, .flags = BLE_GATT_CHR_F_NOTIFY,
                 .val_handle = &h_cmd},
                {.uuid = &uuid_hit.u, .access_cb = access_cb, .arg = (void *)4, .flags = BLE_GATT_CHR_F_INDICATE,
                 .val_handle = &h_hit},
                {.uuid = &uuid_info.u, .access_cb = access_cb, .arg = (void *)5, .flags = BLE_GATT_CHR_F_READ},
                {.uuid = &uuid_req.u, .access_cb = access_cb, .arg = (void *)6, .flags = BLE_GATT_CHR_F_WRITE},
                {0},
            },
    },
    /* last, so the handles above stay as phones know them */
    {
        .type = BLE_GATT_SVC_TYPE_PRIMARY,
        .uuid = &uuid_time_svc.u,
        .characteristics =
            (struct ble_gatt_chr_def[]){
                {.uuid = &uuid_time_set.u, .access_cb = access_cb, .arg = (void *)7,
                 .flags = BLE_GATT_CHR_F_WRITE | BLE_GATT_CHR_F_WRITE_NO_RSP},
                {0},
            },
    },
    {0},
};

static void send_cmd(uint8_t op, uint16_t arg) {
    if (conn == CONN_NONE || !sub_cmd) return;
    uint8_t b[4] = {op, cmd_seq++, 0, 0};
    put16(b + 2, arg);
    struct os_mbuf *om = ble_hs_mbuf_from_flat(b, sizeof(b));
    if (om) ble_gatts_notify_custom(conn, h_cmd, om);
}

/* Send the oldest queued hit if the link is free. NimBLE task or app task. */
static void pump(void) {
    uint8_t b[HIT_LEN];
    portENTER_CRITICAL(&lock);
    bool go = conn != CONN_NONE && sub_hit && !in_flight && q_count > 0;
    if (go) {
        memcpy(b, q[q_tail], HIT_LEN);
        in_flight = true;
        /* a FIX received after the hit, closer to it than the stamped one */
        uint32_t hm = q_ms[q_tail];
        if (fix.have && fix.valid && (int32_t)(fix.got_ms - hm) >= 0) {
            uint32_t d = fix.got_ms - hm + (fix.age_ds == 0xffff ? 0 : fix.age_ds * 100u);
            if (d < q_age[q_tail]) {
                put32(b + 16, (uint32_t)fix.lat);
                put32(b + 20, (uint32_t)fix.lon);
                put16(b + 24, fix.hacc);
                put16(b + 26, d / 1000 > 65534 ? 0xffff : (uint16_t)(d / 1000));
            }
        }
    }
    uint16_t c = conn;
    portEXIT_CRITICAL(&lock);
    if (!go) return;
    struct os_mbuf *om = ble_hs_mbuf_from_flat(b, HIT_LEN);
    int rc = om ? ble_gatts_indicate_custom(c, h_hit, om) : BLE_HS_ENOMEM;
    if (rc) {
        in_flight = false; /* ble_link_done() tries again */
        ESP_LOGW(TAG, "indicate %d", rc);
    }
}

static int gap_cb(struct ble_gap_event *ev, void *arg) {
    (void)arg;
    switch (ev->type) {
    case BLE_GAP_EVENT_CONNECT:
        advertising = false;
        if (ev->connect.status == 0 && !win_open) {
            /* outside a window the receiver owns the radio */
            ESP_LOGW(TAG, "connection outside a window: dropped");
            ble_gap_terminate(ev->connect.conn_handle, BLE_ERR_REM_USER_CONN_TERM);
        } else if (ev->connect.status == 0) {
            conn = ev->connect.conn_handle;
            n_conn++;
            ESP_LOGI(TAG, "connected (window %d)", win_open);
        } else {
            ESP_LOGI(TAG, "connect failed %d", ev->connect.status);
            advertise();
        }
        break;
    case BLE_GAP_EVENT_DISCONNECT:
        ESP_LOGI(TAG, "disconnected (%d)", ev->disconnect.reason);
        conn = CONN_NONE;
        sub_cmd = sub_hit = in_flight = false;
        advertise();
        break;
    case BLE_GAP_EVENT_ADV_COMPLETE:
        advertising = false;
        advertise();
        break;
    case BLE_GAP_EVENT_SUBSCRIBE:
        if (ev->subscribe.attr_handle == h_cmd) sub_cmd = ev->subscribe.cur_notify;
        ESP_LOGD(TAG, "subscribe %s notify %d indicate %d", ev->subscribe.attr_handle == h_hit ? "HIT" : "CMD",
                 ev->subscribe.cur_notify, ev->subscribe.cur_indicate);
        if (ev->subscribe.attr_handle == h_hit) {
            sub_hit = ev->subscribe.cur_indicate;
            if (!sub_hit) in_flight = false;
            pump();
        }
        break;
    case BLE_GAP_EVENT_NOTIFY_TX:
        if (ev->notify_tx.indication && ev->notify_tx.attr_handle == h_hit && ev->notify_tx.status != 0) {
            if (ev->notify_tx.status != BLE_HS_EDONE) ESP_LOGW(TAG, "indication %d", ev->notify_tx.status);
            portENTER_CRITICAL(&lock);
            if (ev->notify_tx.status == BLE_HS_EDONE && q_count > 0) {
                q_tail = (q_tail + 1) % HITQ;
                q_count--;
                n_sent++;
            }
            in_flight = false;
            portEXIT_CRITICAL(&lock);
            pump();
        }
        break;
    case BLE_GAP_EVENT_MTU:
        ESP_LOGI(TAG, "mtu %d", ev->mtu.value);
        break;
    default:
        break;
    }
    return 0;
}

static void advertise(void) {
    if (!win_open || !synced || advertising || conn != CONN_NONE) {
        return;
    }
    struct ble_hs_adv_fields f = {0};
    f.flags = BLE_HS_ADV_F_DISC_GEN | BLE_HS_ADV_F_BREDR_UNSUP;
    f.uuids128 = (ble_uuid128_t *)&uuid_svc;
    f.num_uuids128 = 1;
    f.uuids128_is_complete = 1;
    int rc = ble_gap_adv_set_fields(&f);
    if (rc) {
        ESP_LOGW(TAG, "adv fields %d", rc);
        return;
    }
    struct ble_hs_adv_fields r = {0};
    r.name = (uint8_t *)dev_name;
    r.name_len = strlen(dev_name);
    r.name_is_complete = 1;
    if (session) { /* 31 bytes: the second service and a short name */
        r.uuids128 = (ble_uuid128_t *)&uuid_time_svc;
        r.num_uuids128 = 1;
        r.uuids128_is_complete = 1;
        r.name_len = 7; /* "ESP-SDR" */
        r.name_is_complete = 0;
    }
    ble_gap_adv_rsp_set_fields(&r);
    /* 30-40 ms: the window is short, the phone must see it at once */
    struct ble_gap_adv_params p = {.conn_mode = BLE_GAP_CONN_MODE_UND, .disc_mode = BLE_GAP_DISC_MODE_GEN,
                                   .itvl_min = 48, .itvl_max = 64};
    if (session) { /* no hurry: 160-200 ms, as little air time as possible */
        p.itvl_min = 256;
        p.itvl_max = 320;
    }
    rc = ble_gap_adv_start(own_addr_type, NULL, BLE_HS_FOREVER, &p, gap_cb, NULL);
    advertising = rc == 0;
    if (rc) ESP_LOGW(TAG, "adv start %d", rc);
}

static void on_sync(void) {
    ble_hs_util_ensure_addr(0);
    ble_hs_id_infer_auto(0, &own_addr_type);
    uint8_t a[6] = {0};
    ble_hs_id_copy_addr(own_addr_type, a, NULL);
    snprintf(dev_name, sizeof(dev_name), "ESP-SDR-%02X%02X", a[1], a[0]);
    ble_svc_gap_device_name_set(dev_name);
    ESP_LOGI(TAG, "ready as %s", dev_name);
    synced = true;
}

static void on_reset(int reason) { ESP_LOGW(TAG, "host reset %d", reason); }

static void host_task(void *arg) {
    (void)arg;
    nimble_port_run();
    nimble_port_freertos_deinit();
}

void ble_start(void) {
    if (started) return;
    esp_log_level_set(TAG, ESP_LOG_INFO);
    esp_log_level_set("NimBLE", ESP_LOG_WARN);
    q = heap_caps_calloc(HITQ, HIT_LEN, MALLOC_CAP_SPIRAM);
    q_ms = heap_caps_calloc(HITQ, sizeof(uint32_t), MALLOC_CAP_SPIRAM);
    q_age = heap_caps_calloc(HITQ, sizeof(uint32_t), MALLOC_CAP_SPIRAM);
    if (!q || !q_ms || !q_age) {
        ESP_LOGE(TAG, "out of memory");
        q = NULL;
        return;
    }
    nvs_handle_t h;
    if (nvs_open("espsdr", NVS_READWRITE, &h) == ESP_OK) {
        nvs_get_u16(h, "boot", &boot_no);
        boot_no++;
        nvs_set_u16(h, "boot", boot_no);
        nvs_commit(h);
        nvs_close(h);
    }
    esp_err_t e = nimble_port_init();
    if (e != ESP_OK) {
        ESP_LOGE(TAG, "nimble init failed: %s", esp_err_to_name(e));
        return;
    }
    ble_hs_cfg.sync_cb = on_sync;
    ble_hs_cfg.reset_cb = on_reset;
    ble_svc_gap_init();
    ble_svc_gatt_init();
    if (ble_gatts_count_cfg(svcs) || ble_gatts_add_svcs(svcs)) {
        ESP_LOGE(TAG, "gatt setup failed");
        return;
    }
    nimble_port_freertos_init(host_task);
    started = true;
}

bool ble_connected(void) { return conn != CONN_NONE; }

bool gps_get(gps_fix_t *o) {
    uint32_t now = ms_now();
    portENTER_CRITICAL(&lock);
    bool ok = fix.have && fix.got_ms;
    if (ok) {
        o->valid = fix.valid;
        o->mock = fix.mock;
        o->lat_e7 = fix.lat;
        o->lon_e7 = fix.lon;
        o->alt_m = fix.alt;
        o->hacc_dm = fix.hacc;
        o->age_ms = now - fix.got_ms + (fix.age_ds == 0xffff ? 0 : fix.age_ds * 100u);
    }
    portEXIT_CRITICAL(&lock);
    return ok;
}

uint32_t gps_utc_now(void) {
    uint32_t now = ms_now(), u = 0;
    portENTER_CRITICAL(&lock);
    if (fix.have_utc) u = fix.utc_base + (now - fix.utc_base_ms) / 1000;
    portEXIT_CRITICAL(&lock);
    return u;
}

void ble_request_fix(void) { send_cmd(1, 0); }

bool ble_take_request(uint8_t *op, uint16_t *arg) {
    portENTER_CRITICAL(&lock);
    bool have = req_pending;
    if (have) {
        *op = req_op;
        *arg = req_arg;
        req_pending = false;
    }
    portEXIT_CRITICAL(&lock);
    return have;
}

void ble_request_reply(uint8_t op, uint8_t status) { send_cmd(3, (uint16_t)(op << 8 | status)); }

void ble_hit(const ble_hit_t *h) {
    if (!q) return;
    uint8_t b[HIT_LEN] = {0};
    gps_fix_t f;
    bool pos = gps_get(&f) && f.valid;
    b[0] = 1;
    b[1] = h->source;
    put16(b + 6, h->mhz);
    b[8] = (uint8_t)h->band;
    b[9] = h->chan;
    b[10] = h->cls;
    b[11] = (uint8_t)h->level_db;
    put32(b + 12, gps_utc_now());
    put32(b + 16, pos ? (uint32_t)f.lat_e7 : 0x7fffffffu);
    put32(b + 20, pos ? (uint32_t)f.lon_e7 : 0x7fffffffu);
    put16(b + 24, pos ? f.hacc_dm : 0xffff);
    put16(b + 26, pos ? (f.age_ms / 1000 > 65534 ? 0xffff : f.age_ms / 1000) : 0xffff);
    put16(b + 28, h->detail1);
    put16(b + 30, h->detail2);
    portENTER_CRITICAL(&lock);
    put16(b + 2, hit_seq++);
    put16(b + 4, boot_no);
    if (q_count == HITQ) { /* full: drop the oldest that is not in flight */
        if (!in_flight) {
            q_tail = (q_tail + 1) % HITQ;
            q_count--;
        }
    }
    if (q_count < HITQ) {
        memcpy(q[q_head], b, HIT_LEN);
        q_ms[q_head] = ms_now();
        q_age[q_head] = pos ? f.age_ms : UINT32_MAX;
        q_head = (q_head + 1) % HITQ;
        q_count++;
    }
    portEXIT_CRITICAL(&lock);
    pump();
}

void ble_pos_csv(char *buf, int n) {
    gps_fix_t f;
    uint32_t u = gps_utc_now();
    char ut[12] = "";
    if (u) snprintf(ut, sizeof(ut), "%lu", (unsigned long)u);
    if (gps_get(&f) && f.valid && f.age_ms < 30000)
        snprintf(buf, n, "%s,%s%ld.%07ld,%s%ld.%07ld,%u", ut, f.lat_e7 < 0 ? "-" : "",
                 labs((long)f.lat_e7) / 10000000, labs((long)f.lat_e7) % 10000000, f.lon_e7 < 0 ? "-" : "",
                 labs((long)f.lon_e7) / 10000000, labs((long)f.lon_e7) % 10000000,
                 (unsigned)(f.hacc_dm == 0xffff ? 0 : (f.hacc_dm + 5) / 10));
    else
        snprintf(buf, n, "%s,,,", ut);
}

void ble_status_text(char *buf, int n) {
    gps_fix_t f;
    bool have = gps_get(&f);
    if (!started)
        snprintf(buf, n, "BT OFF");
    else if (have && f.valid) {
        unsigned age = (unsigned)(f.age_ms / 1000);
        if (age < 100)
            snprintf(buf, n, "GPS %um %us", (unsigned)(f.hacc_dm == 0xffff ? 999 : (f.hacc_dm + 5) / 10), age);
        else
            snprintf(buf, n, "GPS OLD %um", age / 60);
    } else if (have)
        snprintf(buf, n, "PHONE NO FIX");
    else
        snprintf(buf, n, "NO PHONE");
}

uint16_t ble_boot_number(void) {
    return boot_no;
}

void ble_stats(uint32_t *fixes, uint32_t *sent, uint32_t *queued, uint32_t *connects) {
    *fixes = n_fix;
    *sent = n_sent;
    *queued = q_count;
    *connects = n_conn;
}

/* ---------- link windows ---------- */

bool ble_link_due(bool active) {
    if (!started || !synced || win_open) return false;
    uint32_t since = ms_now() - last_win_end;
    /* phone there last time: every 15 s, and 2 s after a hit; absent: back
     * off to 20 s, then 60 s */
    uint32_t period = phone_seen ? 15000 : misses < 3 ? 20000 : 60000;
    if (q_count > 0 && since > (phone_seen ? 2000 : period)) return true;
    return active && since > period;
}

void ble_link_open(void) {
    win_t0 = ms_now();
    win_fix0 = n_fix;
    win_conn0 = n_conn;
    win_done_ms = 0;
    win_open = true;
    advertise();
}

bool ble_link_done(void) {
    uint32_t now = ms_now(), t = now - win_t0;
    /* advertising can fail while the controller still winds down an earlier
     * connection attempt: retry every 100 ms */
    static uint32_t last_try;
    if (!advertising && conn == CONN_NONE && now - last_try > 100) {
        last_try = now;
        advertise();
    }
    pump(); /* a failed indication is retried here */
    if (t > win_max_ms) return true;
    if (conn == CONN_NONE) return t > win_adv_ms || (n_conn != win_conn0 && t > 300); /* came and went */
    if (n_fix == win_fix0 || (sub_hit && q_count > 0) || req_pending) return false;
    if (!win_done_ms) win_done_ms = now;
    return now - win_done_ms > WIN_LINGER_MS;
}

void ble_link_close(void) {
    win_open = false;
    int rc = ble_gap_adv_stop(); /* whatever the flag says */
    (void)rc;
    advertising = false;
    uint16_t c = conn;
    if (c != CONN_NONE) {
        ble_gap_terminate(c, BLE_ERR_REM_USER_CONN_TERM);
        for (int i = 0; i < 50 && conn != CONN_NONE; i++) vTaskDelay(pdMS_TO_TICKS(10));
    }
    phone_seen = n_conn != win_conn0;
    misses = phone_seen ? 0 : misses + 1;
    last_win_end = ms_now();
    ESP_LOGI(TAG, "window %lu ms, phone %s, fixes %lu, queued %d", (unsigned long)(last_win_end - win_t0),
             phone_seen ? "yes" : "no", (unsigned long)(n_fix - win_fix0), q_count);
}

bool ble_link_open_now(void) { return win_open; }

void ble_link_timing(uint32_t adv_ms, uint32_t max_ms) {
    if (adv_ms >= 300 && adv_ms <= 20000) win_adv_ms = adv_ms;
    if (max_ms >= win_adv_ms && max_ms <= 30000) win_max_ms = max_ms;
}

/* ---------- SURVEY ---------- */

void ble_session_open(void) {
    if (!started || session) return;
    session = true;
    win_t0 = ms_now();
    win_fix0 = n_fix;
    win_conn0 = n_conn;
    portENTER_CRITICAL(&lock);
    anchor_n = 0;
    portEXIT_CRITICAL(&lock);
    win_open = true;
    advertise();
}

void ble_session_close(void) {
    if (!session) return;
    ble_scan_stop();
    ble_link_close();
    session = false;
}

void ble_session_poll(void) {
    static uint32_t last;
    uint32_t now = ms_now();
    if (!session || advertising || conn != CONN_NONE || now - last < 1000) return;
    last = now;
    advertise();
}

static int scan_gap_cb(struct ble_gap_event *ev, void *arg) {
    (void)arg;
    if (ev->type == BLE_GAP_EVENT_DISC) {
        const struct ble_gap_disc_desc *d = &ev->disc;
        ble_adv_cb_t cb = scan_cb;
        uint8_t a[6];
        for (int i = 0; i < 6; i++) a[i] = d->addr.val[5 - i];
        if (cb) cb(a, d->addr.type, d->event_type, d->rssi, d->data, d->length_data);
    } else if (ev->type == BLE_GAP_EVENT_DISC_COMPLETE) {
        scanning = false;
    }
    return 0;
}

bool ble_scan_start(ble_adv_cb_t cb) {
    if (!synced) return false;
    if (scanning) return true;
    scan_cb = cb;
    /* passive (nothing transmitted), 50 of every 60 ms, repeats included */
    struct ble_gap_disc_params p = {.itvl = 0x60, .window = 0x50, .passive = 1, .filter_duplicates = 0};
    scanning = true;
    int rc = ble_gap_disc(own_addr_type, BLE_HS_FOREVER, &p, scan_gap_cb, NULL);
    if (rc) {
        scanning = false;
        ESP_LOGW(TAG, "scan start %d", rc);
    }
    return rc == 0;
}

void ble_scan_stop(void) {
    if (scanning) {
        int rc = ble_gap_disc_cancel();
        if (rc && rc != BLE_HS_EALREADY) ESP_LOGW(TAG, "scan stop %d", rc);
    }
    scanning = false;
    scan_cb = NULL;
}

bool ble_scanning(void) { return scanning; }

bool ble_take_anchor(ble_anchor_t *a) {
    portENTER_CRITICAL(&lock);
    bool have = anchor_n > 0;
    if (have) {
        *a = anchor_q[0];
        anchor_n--;
        memmove(anchor_q, anchor_q + 1, anchor_n * sizeof(anchor_q[0]));
    }
    portEXIT_CRITICAL(&lock);
    return have;
}
