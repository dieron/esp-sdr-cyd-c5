/* FPV VIDEO: find analog 5.8 GHz video transmitters, tell PAL from NTSC and
 * rebuild their picture.
 *
 * SCAN sweeps 5340-5960 MHz in 40 MHz slices of 80 MS/s snapshots and fills
 * the channel table of the six common analog bands (A, B, E, F, R and L).
 * Channels that stand out above the noise get a 20 MS/s snapshot on their
 * own frequency: FM-demodulated, a PAL or NTSC line rhythm (sync every 64 or
 * 63.56 us) means analog video. The others are labelled by their envelope:
 * constant (an FM carrier without video sync), bursty (Wi-Fi and other
 * packet radios) or continuous and noise-like (a digital video link).
 *
 * WATCH stays on one channel, captures as often as it can and places the
 * dozen lines of every snapshot into the picture by capture time (see
 * fpv_dsp.c). SCOPE shows the demodulated signal of two lines instead.
 *
 * A strong DIGITAL? cell is then identified (fpv_ident.c): two more 20 MS/s
 * snapshots for the OFDM test, an 80 MS/s one for the bandwidth, and a short
 * listen with the Wi-Fi receiver. Router channels become WIFI and send no hit;
 * the snapshots go to the SD card as SigMF for a closer look on a PC.
 *
 * SIM adds a simulated PAL transmitter on R1 (5658 MHz) to the real captures,
 * so the whole path can be seen working without a transmitter. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_random.h"
#include "esp_timer.h"

#include "cyd_ble.h"
#include "cyd_plugin.h"
#include "fpv_dsp.h"
#include "fpv_ident.h"

static const char *TAG = "fpv";

/* ---------- channel table ---------- */

#define ROWS 6
#define COLS 8
static const char row_names[ROWS] = {'A', 'B', 'E', 'F', 'R', 'L'};
static const uint16_t chan_mhz[ROWS][COLS] = {
    {5865, 5845, 5825, 5805, 5785, 5765, 5745, 5725}, /* A (boscam A) */
    {5733, 5752, 5771, 5790, 5809, 5828, 5847, 5866}, /* B */
    {5705, 5685, 5665, 5645, 5885, 5905, 5925, 5945}, /* E */
    {5740, 5760, 5780, 5800, 5820, 5840, 5860, 5880}, /* F (Fatshark / ImmersionRC) */
    {5658, 5695, 5732, 5769, 5806, 5843, 5880, 5917}, /* R (Raceband) */
    {5362, 5399, 5436, 5473, 5510, 5547, 5584, 5621}, /* L (low band) */
};
#define NCH (ROWS * COLS)
#define TESTED_MAX_MHZ 5850 /* ESP-SDR received test tones up to about here on a C5 */

#define SURVEY_LO   5340
#define SURVEY_HI   5960
#define SURVEY_STEP 40
#define SURVEY_N    4096
#define NSTEP       ((SURVEY_HI - SURVEY_LO) / SURVEY_STEP)
#define CH_HALF_MHZ 3 /* channel level: mean power within +-3 MHz */
#define CAND_DB     6 /* verify channels this far above the floor */
#define VERIFY_MAX  3 /* per sweep */

#define IDENT_EVERY_MS 60000 /* identify a cell again after this */
#define IDENT_NEAR_MHZ 8     /* cells this close share one identification */
#define IDENT_SNAPS_20M 3    /* OFDM tests (the verify snapshot is the first) */
#define IDENT_FILES (IDENT_SNAPS_20M + 1)
#define WIFI_DWELL_MS 300    /* per Wi-Fi channel; beacons come every ~100 ms */

#define SIM_MHZ 5658
#define SIM_NAME "R1"

enum { CL_NONE, CL_QUIET, CL_VIDEO, CL_FM, CL_DIGITAL, CL_BURSTY, CL_WIFI };
static const char *class_names[] = {"", "QUIET", "VIDEO", "FM", "DIGITAL?", "BURSTY", "WIFI"};

typedef struct {
    uint8_t cls;      /* HIT_* last sent, 0 = none */
    int16_t level_q4; /* level when last sent */
    int64_t seen_ms;  /* last verify that found a signal */
    int64_t sent_ms;
} hitmem_t;

typedef struct {
    int16_t level_q4; /* dBFS, survey */
    uint8_t cls, std, fails;
    int64_t verified_ms;
    int env, duty;
    /* identification of a DIGITAL? signal (0 = never) */
    int64_t ident_ms;
    fpv_ident_t id;
    uint8_t id_files; /* snapshots saved to the SD card */
} chres_t;

/* ---------- layout ---------- */

#define HEAD_Y   28
#define SPEC_Y0  40
#define SPEC_H   46
#define TICK_Y   (SPEC_Y0 + SPEC_H)
#define TAB_Y0   92
#define TAB_ROW  19
#define TAB_X0   20
#define TAB_COL  37
#define BTN_Y0   208
#define PIC_W    224
#define PIC_H    168
#define PIC_X0   ((UI_W - PIC_W) / 2)
#define PIC_Y0   40
#define DB_RANGE 30 /* dB of colour scale above the floor */

enum { ID_TABLE = 1, ID_BTN = 10, ID_PIC = 30, ID_INFO_WATCH = 40, ID_INFO_CLOSE = 41 };

typedef enum { M_SCAN, M_WATCH } mode_t;

typedef struct {
    mode_t mode;
    bool sim;
    /* scan */
    chres_t res[ROWS][COLS];
    hitmem_t hm[ROWS][COLS]; /* hits sent to the phone */
    int16_t col_q4[UI_W];
    bool col_valid[UI_W];
    int step;
    int floor_q4;
    bool floor_valid;
    uint16_t verify_q[VERIFY_MAX];
    int nverify, iverify;
    int64_t sweep_t0_ms;
    uint32_t sweep_ms;
    unsigned sweeps;
    /* identification in progress */
    bool id_on, id_forced, id_phone;
    int id_r, id_k, id_step, id_level_db, id_nfiles;
    volatile bool force_on, force_phone; /* USB "identcell" or the phone: identify this cell next */
    int force_r, force_k;
    unsigned id_mhz;
    uint16_t id_seq;
    fpv_ident_t id;
    struct {
        char name[40];
        unsigned rate, filter;
        uint32_t utc;
    } id_file[IDENT_FILES];
    /* details panel of a cell, -1 = closed */
    int info_r, info_k;
    /* watch */
    int wr, wc; /* watched cell */
    int fine;   /* MHz added to the channel frequency */
    bool scope;
    fpv_pic_t pic;
    uint32_t lock_bits; /* last 32 snapshots */
    int pol;            /* last locked polarity */
    fpv_analysis_t last;
    bool last_lock;
    int level_q4;
    uint32_t lines_sec, lines_count;
    int64_t lines_t0_ms;
    uint32_t dsp_us;
    int16_t scope_lo[UI_W], scope_hi[UI_W]; /* pixel rows within the plot */
    int scope_tip, scope_blank, scope_white;
    bool scope_valid;
    uint16_t grey[256];
    /* watch timing, per 5 s */
    uint32_t n_cap, us_sim, us_demod, us_sync, us_feed, us_scope;
    int64_t stats_ms;
} fpv_t;

static fpv_t *st;
static int16_t *demod;   /* SDR_MAX_SAMPLES */
static uint8_t *pix;
static uint16_t *rowf;
static fpv_sim_t sim;

static unsigned rate_hz(unsigned code) {
    static const unsigned r[] = {80000000, 40000000, 20000000, 10000000, 8000000, 4000000};
    return code < 6 ? r[code] : 20000000;
}

static void cell_name(int r, int c, char *b) {
    b[0] = row_names[r];
    b[1] = (char)('1' + c);
    b[2] = 0;
}

static unsigned watch_mhz(void) {
    return chan_mhz[st->wr][st->wc] + st->fine;
}

/* ---------- start / stop ---------- */

static bool fpv_start(void) {
    if (!st) {
        st = heap_caps_calloc(1, sizeof(fpv_t), MALLOC_CAP_SPIRAM);
        /* demodulated samples live in the dump bank's free half: internal
         * SRAM, and only needed until the next capture */
        demod = sdr_scratch();
        pix = heap_caps_malloc(PIC_W * PIC_H, MALLOC_CAP_SPIRAM);
        rowf = heap_caps_malloc(PIC_H * sizeof(uint16_t), MALLOC_CAP_SPIRAM);
        if (!st || !demod || !pix || !rowf) {
            ESP_LOGE(TAG, "out of memory");
            return false;
        }
        for (int i = 0; i < 256; i++) st->grey[i] = ui_rgb((uint8_t)i, (uint8_t)i, (uint8_t)i);
        fpv_pic_init(&st->pic, pix, rowf, PIC_W, PIC_H);
    }
    esp_log_level_set(TAG, ESP_LOG_INFO); /* the receiver mutes every tag but "cyd" */
    st->mode = M_SCAN;
    memset(st->hm, 0, sizeof(st->hm));
    st->step = 0;
    st->nverify = st->iverify = 0;
    st->sweep_t0_ms = ui_now_ms();
    st->id_on = false;
    st->info_r = -1;
    return true;
}

static void fpv_stop(void) {
    /* keep the buffers: the results are still there next time */
}

/* ---------- simulated transmitter ---------- */

/* Real snapshot plus the simulated carrier: real noise and real signals stay. */
static const uint32_t *sim_mix(const uint32_t *w, const plug_capture_t *c, int64_t t0_ps) {
    unsigned fs = rate_hz(c->rate);
    int32_t off = ((int32_t)SIM_MHZ - (int32_t)c->mhz) * 1000000 + 300000;
    if (abs(off) > (int32_t)(fs / 2) + 12000000) return w;
    sim.standard = FPV_STD_PAL;
    sim.offset_hz = off;
    sim.dev_hz = 8000000;
    sim.polarity = 1;
    sim.amp = 110;
    sim.noise = 0;
    sim.ppm = 25;
    if (!sim.seed) sim.seed = esp_random();
    /* the real capture time is only known to some microseconds */
    int64_t jitter = (int64_t)((int)(esp_random() % 16001) - 8000) * 1000;
    sim.add = true;
    uint32_t *out = (uint32_t *)w; /* the capture buffer is ours until the next capture */
    fpv_sim_capture(&sim, out, c->n, fs, t0_ps + jitter);
    return out;
}

/* ---------- scan ---------- */

static int x_of_mhz(int mhz) {
    return (mhz - SURVEY_LO) * UI_W / (SURVEY_HI - SURVEY_LO);
}

static void survey_process(const uint32_t *w, const plug_capture_t *c) {
    const uint64_t *pw;
    unsigned segs = cyd_spectrum_power(w, c->n, &pw);
    if (!segs) return;
    int centre = (int)c->mhz;
    /* screen columns covered by this slice */
    for (int x = 0; x < UI_W; x++) {
        int64_t khz = (int64_t)SURVEY_LO * 1000 + (int64_t)x * (SURVEY_HI - SURVEY_LO) * 1000 / UI_W;
        int64_t off = khz - centre * 1000LL;
        if (off < -SURVEY_STEP * 500 || off >= SURVEY_STEP * 500) continue;
        int64_t khz1 = khz + (SURVEY_HI - SURVEY_LO) * 1000 / UI_W;
        int b0 = (int)(off * CYD_NFFT / 80000), b1 = (int)((khz1 - centre * 1000LL) * CYD_NFFT / 80000);
        if (b1 <= b0) b1 = b0 + 1;
        uint64_t best = 0;
        for (int b = b0; b < b1; b++) {
            uint64_t p = pw[(b + CYD_NFFT) % CYD_NFFT];
            if (p > best) best = p;
        }
        st->col_q4[x] = (int16_t)(cyd_db4(best / segs) - CYD_DB_OFFSET_Q4);
        st->col_valid[x] = true;
    }
    /* channels in this slice */
    int half_bins = CH_HALF_MHZ * CYD_NFFT / 80;
    for (int r = 0; r < ROWS; r++)
        for (int k = 0; k < COLS; k++) {
            int off = chan_mhz[r][k] - centre;
            if (off < -SURVEY_STEP / 2 || off >= SURVEY_STEP / 2) continue;
            int mid = off * CYD_NFFT / 80;
            uint64_t sum = 0;
            for (int b = mid - half_bins; b <= mid + half_bins; b++) sum += pw[(b + CYD_NFFT) % CYD_NFFT];
            int q4 = cyd_db4(sum / (uint64_t)(2 * half_bins + 1) / segs) - CYD_DB_OFFSET_Q4;
            chres_t *e = &st->res[r][k];
            e->level_q4 = e->level_q4 ? (int16_t)((e->level_q4 * 3 + q4) / 4) : (int16_t)q4;
            if (!e->level_q4) e->level_q4 = -1;
        }
}

static int cmp_i16(const void *a, const void *b) {
    return *(const int16_t *)a - *(const int16_t *)b;
}

static void sweep_done(void) {
    int16_t lv[NCH];
    int n = 0;
    for (int r = 0; r < ROWS; r++)
        for (int k = 0; k < COLS; k++)
            if (st->res[r][k].level_q4) lv[n++] = st->res[r][k].level_q4;
    if (n >= 8) {
        qsort(lv, n, sizeof(lv[0]), cmp_i16);
        st->floor_q4 = lv[n / 3];
        st->floor_valid = true;
    }
    int64_t t = ui_now_ms();
    st->sweep_ms = (uint32_t)(t - st->sweep_t0_ms);
    st->sweep_t0_ms = t;
    st->sweeps++;
    /* verify the strongest candidates not looked at recently */
    st->nverify = st->iverify = 0;
    for (int pass = 0; pass < VERIFY_MAX && st->floor_valid; pass++) {
        int best = -1, bq = st->floor_q4 + CAND_DB * 4;
        for (int i = 0; i < NCH; i++) {
            chres_t *e = &st->res[i / COLS][i % COLS];
            unsigned f = chan_mhz[i / COLS][i % COLS];
            bool queued = false;
            for (int q = 0; q < st->nverify; q++) queued |= st->verify_q[q] == f;
            if (queued || e->level_q4 < bq) continue;
            if (t - e->verified_ms < (e->cls == CL_VIDEO ? 1500 : 4000)) continue;
            best = i;
            bq = e->level_q4;
        }
        if (best < 0) break;
        st->verify_q[st->nverify++] = chan_mhz[best / COLS][best % COLS];
    }
    /* channels that dropped back into the noise lose their label */
    for (int i = 0; i < NCH; i++) {
        chres_t *e = &st->res[i / COLS][i % COLS];
        /* an identified cell keeps its label while the identification is fresh (as in verify_process) */
        bool fresh = (e->cls == CL_WIFI || (e->cls == CL_DIGITAL && e->ident_ms)) && t - e->ident_ms < IDENT_EVERY_MS;
        if (e->cls != CL_NONE && !fresh && e->level_q4 < st->floor_q4 + CAND_DB * 2 && t - e->verified_ms > 6000)
            e->cls = CL_NONE;
    }
}

/* A hit for the phone and the evidence log (docs/ble-gps-protocol.md): a cell
 * found with a signal for the first time since start, a class change, back
 * after 60 s, or 6 dB stronger than when last sent (at most every 10 s). FM
 * and digital-looking cells need 12 dB over the floor. */
static void maybe_hit(int r, int k, const chres_t *e, unsigned lock_pct) {
    if (e->cls != CL_VIDEO && e->cls != CL_FM && e->cls != CL_DIGITAL) return; /* not WIFI */
    hitmem_t *m = &st->hm[r][k];
    int64_t t = ui_now_ms();
    uint8_t hc = e->cls == CL_VIDEO ? (e->std == FPV_STD_NTSC ? HIT_NTSC : HIT_PAL)
                 : e->cls == CL_FM  ? HIT_FM
                                    : HIT_DIGITAL;
    int db = (e->level_q4 - st->floor_q4) / 4;
    /* FM and "digital" near the floor are mostly noise; line sync is not */
    if (hc != HIT_PAL && hc != HIT_NTSC && db < 12) return;
    bool send = !m->cls || hc != m->cls || t - m->seen_ms > 60000 ||
                (e->level_q4 >= m->level_q4 + 6 * 4 && t - m->sent_ms > 10000);
    m->seen_ms = t;
    if (!send) return;
    m->cls = hc;
    m->level_q4 = e->level_q4;
    m->sent_ms = t;
    if (lock_pct > 100) lock_pct = 100;
    ble_hit_t h = {.source = HIT_SRC_FPV | (st->sim ? HIT_SIM : 0), .cls = hc, .mhz = chan_mhz[r][k],
                   .band = row_names[r], .chan = (uint8_t)(k + 1), .level_db = (int8_t)(db > 127 ? 127 : db),
                   .detail1 = (uint16_t)lock_pct};
    if (hc == HIT_DIGITAL) {
        h.detail1 = fpv_ident_detail1(&e->id);
        h.detail2 = fpv_ident_detail2(&e->id);
    }
    ble_hit(&h);
    static const char *hn[] = {"", "PAL", "NTSC", "FM", "DIGITAL", "BURSTS", "RADAR"};
    char pos[64], line[128];
    ble_pos_csv(pos, sizeof(pos));
    /* uptime s, utc, lat, lon, acc m, cell, MHz, class, dB over floor, lock %, sim */
    snprintf(line, sizeof(line), "%lld,%s,%c%d,%u,%s,%d,%u%s", (long long)(t / 1000), pos, row_names[r], k + 1,
             chan_mhz[r][k], hn[hc], db, lock_pct, st->sim ? ",sim" : "");
    ESP_LOGI(TAG, "hit %s", line);
    ui_log_append("fpv_hits.csv", line);
}

/* ---------- identification of DIGITAL? cells ---------- */

static void ident_save(const uint32_t *w, const plug_capture_t *c) {
    if (st->id_nfiles >= IDENT_FILES || !fpv_iq_ready()) return;
    char nm[3];
    cell_name(st->id_r, st->id_k, nm);
    unsigned rate = rate_hz(c->rate);
    char *name = st->id_file[st->id_nfiles].name;
    snprintf(name, sizeof(st->id_file[0].name), "b%05u_%04u_%s_%u_%uM_%d", ble_boot_number(), st->id_seq, nm, c->mhz,
             rate / 1000000, st->id_nfiles + 1);
    if (!fpv_iq_data(name, w, c->n)) return;
    st->id_file[st->id_nfiles].rate = rate;
    st->id_file[st->id_nfiles].filter = c->bw_mhz;
    st->id_file[st->id_nfiles].utc = gps_utc_now();
    st->id_nfiles++;
}

/* the metadata of the saved snapshots, now that the verdict is known */
static void ident_metas(void) {
    char nm[3];
    cell_name(st->id_r, st->id_k, nm);
    for (int i = 0; i < st->id_nfiles; i++) {
        fpv_iq_info_t in = {.name = st->id_file[i].name, .rate_hz = st->id_file[i].rate, .mhz = st->id_mhz,
                            .n = SDR_MAX_SAMPLES, .filter_mhz = st->id_file[i].filter, .utc = st->id_file[i].utc,
                            .cell = nm, .cls = st->id_forced ? "USB IDENTCELL" : "DIGITAL?", .level_db = st->id_level_db, .sim = st->sim};
        fpv_iq_meta(&in, &st->id);
    }
}

static void ident_abort(void) {
    if (!st->id_on) return;
    st->id_on = false;
    ident_metas();
}

/* step 1 when the verify snapshot is the first OFDM test, 0 to capture all of them */
static void ident_begin(int r, int k, unsigned mhz, int step, bool forced) {
    chres_t *e = &st->res[r][k];
    st->id_on = true;
    st->id_forced = forced;
    st->id_phone = false;
    st->id_r = r;
    st->id_k = k;
    st->id_mhz = mhz;
    st->id_step = step;
    st->id_seq++;
    st->id_nfiles = 0;
    st->id_level_db = (e->level_q4 - st->floor_q4) / 4;
    memset(&st->id, 0, sizeof(st->id));
}

/* USB "identcell A7": identify one cell now, busy or not, to test the
 * identification and its details panel without a transmitter. The result
 * labels the cell WIFI or DIGITAL so a tap opens the panel; no hit is sent. */
bool fpv_ident_request(const char *cell, bool from_phone) {
    if (!st || st->mode != M_SCAN || !cell || strlen(cell) != 2) return false;
    const char *rp = memchr(row_names, cell[0] & ~0x20, ROWS);
    int k = cell[1] - '1';
    if (!rp || k < 0 || k >= COLS) return false;
    st->force_r = (int)(rp - row_names);
    st->force_k = k;
    st->force_phone = from_phone;
    st->force_on = true;
    return true;
}

/* A DIGITAL? cell worth a hit: true when its hit must wait for an
 * identification (started now, or another one is running); false when a
 * fresh result is at hand (in e->id). */
static bool ident_needed(int r, int k, const uint32_t *w, const plug_capture_t *c) {
    chres_t *e = &st->res[r][k];
    int64_t t = ui_now_ms();
    if (e->ident_ms && t - e->ident_ms < IDENT_EVERY_MS) return false;
    /* one wide signal makes neighbouring cells DIGITAL? too: share the result */
    for (int i = 0; i < NCH; i++) {
        chres_t *o = &st->res[i / COLS][i % COLS];
        if (o == e || !o->ident_ms || t - o->ident_ms >= IDENT_EVERY_MS) continue;
        if (abs((int)chan_mhz[i / COLS][i % COLS] - (int)c->mhz) > IDENT_NEAR_MHZ) continue;
        e->id = o->id;
        e->ident_ms = o->ident_ms;
        e->id_files = 0;
        return false;
    }
    if (st->id_on) return true; /* next verify */
    ident_begin(r, k, c->mhz, 1, false);
    fpv_ofdm_scan(w, c->n, rate_hz(c->rate), sdr_scratch(), &st->id);
    ident_save(w, c);
    return true;
}

static void ident_finish(void) {
    sdr_release(); /* the Wi-Fi receiver needs the radio in its normal mode */
    fpv_wifi_listen(st->id_mhz, WIFI_DWELL_MS, &st->id);
    st->id_on = false;
    chres_t *e = &st->res[st->id_r][st->id_k];
    e->id = st->id;
    e->ident_ms = ui_now_ms();
    e->id_files = (uint8_t)st->id_nfiles;
    bool wifi = st->id.wifi == FPV_WIFI_NET || st->id.wifi == FPV_WIFI_DATA;
    if (e->cls == CL_DIGITAL && wifi) e->cls = CL_WIFI;
    if (st->id_forced && e->cls != CL_VIDEO) {
        e->cls = wifi ? CL_WIFI : CL_DIGITAL;
        e->verified_ms = e->ident_ms;
    }
    ident_metas();
    char vt[96], pos[64], ssid[40], line[256], nm[3];
    fpv_ident_text(&st->id, vt, sizeof(vt));
    cell_name(st->id_r, st->id_k, nm);
    ESP_LOGI(TAG, "ident %s %u MHz: %s (%d files)", nm, st->id_mhz, vt, st->id_nfiles);
    ble_pos_csv(pos, sizeof(pos));
    int j = 0;
    for (const char *p = st->id.ssid; *p && j < (int)sizeof(ssid) - 1; p++)
        ssid[j++] = (*p == ',' || *p < 0x20 || *p > 0x7e) ? '_' : *p;
    ssid[j] = 0;
    /* uptime s, utc, lat, lon, acc m, cell, MHz, dB over floor, wifi verdict, ssid, rssi, frames, beacons,
     * wfb frames, bandwidth kHz, at least, centre kHz, OFDM symbol ns, cp corr x1000, median x1000, files, sim */
    snprintf(line, sizeof(line), "%lld,%s,%s,%u,%d,%u,%s,%d,%u,%u,%u,%u,%d,%d,%u,%u,%u,%d%s",
             (long long)(ui_now_ms() / 1000), pos, nm, st->id_mhz, st->id_level_db, st->id.wifi, ssid,
             st->id.wifi_rssi, st->id.frames, st->id.beacons, st->id.wfb, st->id.bw_khz, st->id.bw_wide,
             st->id.centre_khz, (unsigned)st->id.tu_ns, st->id.cp_x1000, st->id.base_x1000, st->id_nfiles,
             st->sim ? ",sim" : "");
    ui_log_append("fpv_ident.csv", line);
    if (e->cls == CL_DIGITAL && !st->id_forced) maybe_hit(st->id_r, st->id_k, e, 0);
    if (st->id_forced && st->id_phone) { /* the answer to the phone's request, whatever it found */
        int db = st->id_level_db;
        ble_hit_t h = {.source = HIT_SRC_FPV | HIT_REQ | (st->sim ? HIT_SIM : 0), .cls = HIT_DIGITAL,
                       .mhz = chan_mhz[st->id_r][st->id_k], .band = row_names[st->id_r],
                       .chan = (uint8_t)(st->id_k + 1), .level_db = (int8_t)(db > 127 ? 127 : db < -128 ? -128 : db),
                       .detail1 = fpv_ident_detail1(&st->id), .detail2 = fpv_ident_detail2(&st->id)};
        ble_hit(&h);
    }
}

static void ident_process(const uint32_t *w, const plug_capture_t *c) {
    if (w) {
        if (st->id_step < IDENT_SNAPS_20M) {
            fpv_ident_t t = st->id;
            fpv_ofdm_scan(w, c->n, rate_hz(c->rate), sdr_scratch(), &t);
            /* keep the clearest OFDM result of the snapshots */
            if (t.tu_ns && (!st->id.tu_ns || t.cp_x1000 > st->id.cp_x1000)) {
                st->id.tu_ns = t.tu_ns;
                st->id.cp_x1000 = t.cp_x1000;
            }
            if (!st->id.tu_ns && t.base_x1000 > st->id.base_x1000) st->id.base_x1000 = t.base_x1000;
            st->id.ofdm_done = true;
        } else {
            fpv_band_width(w, c->n, &st->id);
        }
        ident_save(w, c);
    }
    if (++st->id_step > IDENT_SNAPS_20M) ident_finish();
}

static void verify_process(const uint32_t *w, const plug_capture_t *c) {
    fpv_analysis_t a;
    int64_t t0 = ui_now_ms();
    fpv_demod(w, c->n, rate_hz(c->rate), demod, &a);
    bool lock = fpv_sync(demod, &a, 0);
    /* blanking level = the carrier's rest frequency; a transmitter on the
     * next channel also locks, but its carrier is far off this one */
    int32_t rest_khz = fpv_units_to_hz(a.blank * a.polarity, a.fs_hz) / 1000;
    bool near = rest_khz > -5000 && rest_khz < 5000;
    uint8_t cls, std = 0;
    if (lock && !near) {
        cls = CL_NONE;
    } else if (lock) {
        cls = CL_VIDEO;
        std = (uint8_t)a.standard;
    } else if (a.duty_pct < 80) {
        cls = CL_BURSTY;
    } else if (a.env_x100 < 140) {
        cls = CL_FM;
    } else {
        cls = CL_DIGITAL;
    }
    for (int r = 0; r < ROWS; r++)
        for (int k = 0; k < COLS; k++) {
            if (chan_mhz[r][k] != c->mhz) continue;
            chres_t *e = &st->res[r][k];
            /* a video channel needs two misses in a row to lose the label */
            if (e->cls == CL_VIDEO && cls != CL_VIDEO && ++e->fails < 2) continue;
            /* an identified cell keeps its label through quiet passes while the identification
             * is fresh: Wi-Fi is bursty, and the label is what opens its details */
            if ((e->cls == CL_WIFI || (e->cls == CL_DIGITAL && e->ident_ms)) && (cls == CL_QUIET || cls == CL_NONE) &&
                ui_now_ms() - e->ident_ms < IDENT_EVERY_MS)
                continue;
            e->fails = 0;
            if (e->level_q4 < st->floor_q4 + CAND_DB * 4 && cls != CL_VIDEO) cls = CL_QUIET;
            /* above the tested range the receiver itself makes noise: only trust video sync there */
            if (c->mhz > TESTED_MAX_MHZ && cls != CL_VIDEO) cls = CL_NONE;
            e->cls = cls;
            e->std = std;
            e->env = a.env_x100;
            e->duty = a.duty_pct;
            e->verified_ms = t0;
            if (cls == CL_DIGITAL && e->level_q4 >= st->floor_q4 + 12 * 4) {
                if (ident_needed(r, k, w, c)) continue; /* the hit follows the identification */
                if (e->id.wifi == FPV_WIFI_NET || e->id.wifi == FPV_WIFI_DATA) e->cls = CL_WIFI;
            }
            maybe_hit(r, k, e, a.expected ? (unsigned)(a.matched * 100 / a.expected) : 0);
        }
    ESP_LOGI(TAG, "verify %u MHz: %s%s carrier %+d kHz env %d duty %d edges %d matched %d/%d", c->mhz,
             class_names[cls], lock ? (a.standard == FPV_STD_PAL ? " PAL" : " NTSC") : "", (int)rest_khz, a.env_x100,
             a.duty_pct, a.edges, a.matched, a.expected);
}

/* ---------- watch ---------- */

static void watch_enter(int r, int k) {
    ident_abort();
    st->info_r = -1;
    st->mode = M_WATCH;
    st->wr = r;
    st->wc = k;
    st->fine = 0;
    st->lock_bits = 0;
    st->pol = 0;
    st->scope_valid = false;
    st->last_lock = false;
    st->lines_count = st->lines_sec = 0;
    st->lines_t0_ms = st->stats_ms = ui_now_ms();
    st->n_cap = st->us_sim = st->us_demod = st->us_sync = st->us_feed = st->us_scope = 0;
    fpv_pic_clear(&st->pic);
}

static void scope_build(const fpv_analysis_t *a, bool lock) {
    unsigned n = a->n;
    int32_t start = lock && a->nlines ? a->line_q8[0] >> 8 : 0;
    unsigned span = (unsigned)(2 * (int64_t)a->fs_hz * 64 / 1000000); /* two lines */
    if (start + span > n) start = (int32_t)(n > span ? n - span : 0);
    int tip = a->tip, blank = a->blank;
    int white = blank + (blank - tip) * 7 / 3;
    int lo = tip - (white - tip) / 8, hi = white + (white - tip) / 8;
    if (hi - lo < 512) {
        lo -= 256;
        hi += 256;
    }
    int ph = PIC_H - 1;
#define YPIX(v) (ph - (int)(((int64_t)((v) < lo ? lo : (v) > hi ? hi : (v)) - lo) * ph / (hi - lo)))
    for (int x = 0; x < UI_W; x++) {
        unsigned s0 = start + x * span / UI_W, s1 = start + (x + 1) * span / UI_W;
        int mn = 32767, mx = -32768;
        for (unsigned j = s0; j < s1 && j < n; j++) {
            if (demod[j] < mn) mn = demod[j];
            if (demod[j] > mx) mx = demod[j];
        }
        if (mn > mx) mn = mx = 0;
        st->scope_lo[x] = (int16_t)YPIX(mn);
        st->scope_hi[x] = (int16_t)YPIX(mx);
    }
    st->scope_tip = YPIX(tip);
    st->scope_blank = YPIX(blank);
    st->scope_white = YPIX(white);
#undef YPIX
    st->scope_valid = true;
}

static void watch_process(const uint32_t *w, const plug_capture_t *c, int64_t t0_ps) {
    int64_t t0 = esp_timer_get_time();
    fpv_analysis_t a;
    fpv_demod(w, c->n, rate_hz(c->rate), demod, &a);
    int64_t t1 = esp_timer_get_time();
    bool lock = fpv_sync(demod, &a, st->pol);
    int64_t t2 = esp_timer_get_time();
    st->lock_bits = (st->lock_bits << 1) | (lock ? 1u : 0u);
    if (lock) {
        st->pol = a.polarity;
        uint32_t before = st->pic.lines_fed;
        fpv_pic_feed(&st->pic, demod, &a, t0_ps);
        st->lines_count += st->pic.lines_fed - before;
    }
    int64_t t3 = esp_timer_get_time();
    st->level_q4 = cyd_db4(a.pow_mean) - cyd_db4(512 * 512);
    st->last = a;
    st->last_lock = lock;
    scope_build(&a, lock);
    int64_t t4 = esp_timer_get_time();
    st->n_cap++;
    st->us_demod += (uint32_t)(t1 - t0);
    st->us_sync += (uint32_t)(t2 - t1);
    st->us_feed += (uint32_t)(t3 - t2);
    st->us_scope += (uint32_t)(t4 - t3);
    int64_t t = ui_now_ms();
    if (t - st->stats_ms >= 5000) {
        unsigned n = st->n_cap ? st->n_cap : 1;
        ESP_LOGI(TAG,
                 "watch %u MHz: %.1f snapshots/s, per snapshot sim %u demod %u sync %u feed %u scope %u us; lines %u/s, "
                 "lock %d%%, vsyncs %u, line %.4f us, env %d duty %d",
                 watch_mhz(), st->n_cap * 1000.0f / (float)(t - st->stats_ms), (unsigned)(st->us_sim / n),
                 (unsigned)(st->us_demod / n), (unsigned)(st->us_sync / n), (unsigned)(st->us_feed / n),
                 (unsigned)(st->us_scope / n), (unsigned)st->lines_sec, __builtin_popcount(st->lock_bits) * 100 / 32,
                 (unsigned)st->pic.vsyncs, st->pic.line_ps / 1e6, a.env_x100, a.duty_pct);
        st->n_cap = st->us_sim = st->us_demod = st->us_sync = st->us_feed = st->us_scope = 0;
        st->stats_ms = t;
    }
    if (t - st->lines_t0_ms >= 1000) {
        st->lines_sec = st->lines_count * 1000 / (uint32_t)(t - st->lines_t0_ms);
        st->lines_count = 0;
        st->lines_t0_ms = t;
    }
    st->dsp_us = (uint32_t)(esp_timer_get_time() - t0);
}

/* ---------- plugin hooks ---------- */

static bool fpv_plan(plug_capture_t *c) {
    if (st->mode == M_WATCH) {
        c->mhz = watch_mhz();
        c->rate = SDR_RATE_20M;
        c->bw_mhz = 24;
        c->n = SDR_MAX_SAMPLES;
        return true;
    }
    if (st->force_on && !st->id_on) {
        st->force_on = false;
        ident_begin(st->force_r, st->force_k, chan_mhz[st->force_r][st->force_k], 0, true);
        st->id_phone = st->force_phone;
    }
    if (st->id_on) {
        c->mhz = st->id_mhz;
        c->n = SDR_MAX_SAMPLES;
        if (st->id_step < IDENT_SNAPS_20M) {
            c->rate = SDR_RATE_20M;
            c->bw_mhz = 24;
        } else {
            c->rate = SDR_RATE_80M;
            c->bw_mhz = 0;
        }
        return true;
    }
    if (st->iverify < st->nverify) {
        c->mhz = st->verify_q[st->iverify];
        c->rate = SDR_RATE_20M;
        c->bw_mhz = 24;
        c->n = SDR_MAX_SAMPLES;
        return true;
    }
    c->mhz = SURVEY_LO + SURVEY_STEP / 2 + SURVEY_STEP * st->step;
    c->rate = SDR_RATE_80M;
    c->bw_mhz = 0;
    c->n = SURVEY_N;
    return true;
}

static void fpv_process(const uint32_t *w, const plug_capture_t *c, int64_t t_end_us) {
    unsigned fs = rate_hz(c->rate);
    int64_t t0_ps = t_end_us * 1000000 - (int64_t)c->n * (1000000000000LL / fs);
    if (w && st->sim) {
        int64_t s0 = esp_timer_get_time();
        w = sim_mix(w, c, t0_ps);
        st->us_sim += (uint32_t)(esp_timer_get_time() - s0);
    }
    if (st->mode == M_WATCH) {
        if (w) watch_process(w, c, t0_ps);
        return;
    }
    if (st->id_on) {
        ident_process(w, c);
        return;
    }
    if (st->iverify < st->nverify) {
        if (w) verify_process(w, c);
        st->iverify++;
        return;
    }
    if (w) survey_process(w, c);
    if (++st->step >= NSTEP) {
        st->step = 0;
        sweep_done();
    }
}

/* ---------- drawing ---------- */

static uint16_t heat_of(int q4) {
    if (!st->floor_valid || !q4) return ui_col.panel;
    int v = (q4 - st->floor_q4) * 255 / (DB_RANGE * 4);
    if (v < 0) v = 0;
    if (v > 255) v = 255;
    return ui_heat(v / 2 + 20);
}

static uint16_t class_colour(int cls) {
    switch (cls) {
    case CL_VIDEO: return ui_rgb(60, 255, 90);
    case CL_FM: return ui_rgb(80, 220, 255);
    case CL_DIGITAL: return ui_rgb(230, 110, 255);
    case CL_BURSTY: return ui_rgb(150, 150, 150);
    case CL_WIFI: return ui_rgb(110, 150, 255);
    default: return ui_col.dim;
    }
}

static void buttons(const char *const *labels, int n, int on_mask) {
    for (int i = 0; i < n; i++) {
        int x0 = i * UI_W / n, x1 = (i + 1) * UI_W / n;
        ui_button(x0 + 1, BTN_Y0 + 1, x1 - 1, UI_H, ID_BTN + i, (on_mask >> i) & 1, labels[i]);
    }
}

static void build_scan(void) {
    char b[48];
    /* best video channel, if any */
    int vr = -1, vk = -1;
    for (int r = 0; r < ROWS; r++)
        for (int k = 0; k < COLS; k++)
            if (st->res[r][k].cls == CL_VIDEO && (vr < 0 || st->res[r][k].level_q4 > st->res[vr][vk].level_q4)) {
                vr = r;
                vk = k;
            }
    if (vr >= 0) {
        char nm[3];
        cell_name(vr, vk, nm);
        snprintf(b, sizeof(b), "VIDEO %s %u %s - TAP IT", nm, chan_mhz[vr][vk],
                 st->res[vr][vk].std == FPV_STD_NTSC ? "NTSC" : "PAL");
        ui_text(4, HEAD_Y, 1, class_colour(CL_VIDEO), b);
    } else if (st->id_on) {
        char nm[3];
        cell_name(st->id_r, st->id_k, nm);
        snprintf(b, sizeof(b), "IDENTIFYING %s %u: DIGITAL?", nm, st->id_mhz);
        ui_text(4, HEAD_Y, 1, class_colour(CL_DIGITAL), b);
    } else if (!st->floor_valid) {
        ui_text(4, HEAD_Y, 1, ui_col.dim, "FIRST SWEEP...");
    } else {
        snprintf(b, sizeof(b), "NO VIDEO  SWEEP %u.%uS  FLOOR %d DB", (unsigned)(st->sweep_ms / 1000),
                 (unsigned)(st->sweep_ms % 1000 / 100), st->floor_q4 / 4);
        ui_text(4, HEAD_Y, 1, ui_col.dim, b);
    }
    /* frequency labels under the spectrum */
    static const int marks[] = {5400, 5500, 5600, 5700, 5800, 5900};
    for (unsigned i = 0; i < sizeof(marks) / sizeof(marks[0]); i++) {
        snprintf(b, sizeof(b), "%d", marks[i]);
        ui_text_center(x_of_mhz(marks[i]), TICK_Y - 8, 1, ui_col.dim, b);
    }
    /* table */
    for (int r = 0; r < ROWS; r++) {
        char rn[2] = {row_names[r], 0};
        ui_text(7, TAB_Y0 + r * TAB_ROW + 6, 1, ui_col.accent, rn);
        for (int k = 0; k < COLS; k++) {
            const chres_t *e = &st->res[r][k];
            int x = TAB_X0 + k * TAB_COL, y = TAB_Y0 + r * TAB_ROW;
            if (e->cls == CL_VIDEO || e->cls == CL_FM || e->cls == CL_DIGITAL || e->cls == CL_BURSTY ||
                e->cls == CL_WIFI) {
                const char *t = e->cls == CL_VIDEO     ? (e->std == FPV_STD_NTSC ? "NTSC" : "PAL")
                                : e->cls == CL_FM      ? "FM"
                                : e->cls == CL_DIGITAL ? (e->ident_ms && e->id.wifi == FPV_WIFI_OPENIPC ? "IPC" : "DIG")
                                : e->cls == CL_WIFI    ? "WIFI"
                                                       : "PKT";
                ui_text_center(x + TAB_COL / 2, y + 6, 1, class_colour(e->cls), t);
            } else {
                snprintf(b, sizeof(b), "%u", chan_mhz[r][k]);
                ui_text_center(x + TAB_COL / 2, y + 6, 1, chan_mhz[r][k] > TESTED_MAX_MHZ ? ui_col.peak : ui_col.text, b);
            }
        }
    }
    ui_hit(0, TAB_Y0, UI_W, TAB_Y0 + ROWS * TAB_ROW, ID_TABLE);
    static const char *const labels[] = {"SPECTRUM", "SIM", "CLEAR", "LEGEND"};
    buttons(labels, 4, st->sim ? 2 : 0);
}

static bool legend_on;

static void build_legend(void) {
    ui_rect(10, 34, UI_W - 10, BTN_Y0 - 4, ui_col.panel, true, ui_col.border);
    ui_hit(10, 34, UI_W - 10, BTN_Y0 - 4, ID_BTN + 3);
    static const struct {
        int cls;
        const char *tag, *text;
    } lines[] = {
        {CL_VIDEO, "PAL/NTSC", "ANALOG VIDEO: LINE SYNC FOUND"},
        {CL_FM, "FM", "STEADY CARRIER, NO VIDEO SYNC"},
        {CL_DIGITAL, "DIG", "CONTINUOUS WIDEBAND: DIGITAL?"},
        {CL_BURSTY, "PKT", "BURSTS: WI-FI OR OTHER PACKETS"},
        {CL_WIFI, "WIFI", "CONTINUOUS, BUT WI-FI FRAMES HEARD"},
    };
    int y = 42;
    ui_text(18, y, 1, ui_col.accent, "CELL COLOUR = LEVEL ABOVE THE NOISE");
    y += 14;
    for (unsigned i = 0; i < sizeof(lines) / sizeof(lines[0]); i++, y += 14) {
        ui_text(18, y, 1, class_colour(lines[i].cls), lines[i].tag);
        ui_text(80, y, 1, ui_col.text, lines[i].text);
    }
    ui_text(18, y, 1, ui_col.peak, "5885");
    ui_text(80, y, 1, ui_col.text, "ABOVE 5850 MHZ: UNTESTED ON C5");
    y += 18;
    ui_text(18, y, 1, ui_col.dim, "TAP A CHANNEL TO WATCH IT, DIG/WIFI FOR");
    ui_text(18, y + 10, 1, ui_col.dim, "DETAILS. SIM: TEST VTX ON R1 5658 (PAL).");
    ui_text(18, y + 24, 1, ui_col.dim, "TAP TO CLOSE");
}

/* What the identification of a DIGITAL?/WIFI cell found. */
static void build_info(void) {
    const chres_t *e = &st->res[st->info_r][st->info_k];
    const fpv_ident_t *id = &e->id;
    char b[64], nm[3];
    int x = 16, y = 40;
    ui_rect(8, 34, UI_W - 8, BTN_Y0 - 4, ui_col.panel, true, ui_col.border);
    cell_name(st->info_r, st->info_k, nm);
    snprintf(b, sizeof(b), "%s %u MHZ  %s  %+d DB", nm, chan_mhz[st->info_r][st->info_k], class_names[e->cls],
             st->floor_valid ? (e->level_q4 - st->floor_q4) / 4 : 0);
    ui_text(x, y, 1, class_colour(e->cls), b);
    y += 14;
    if (!e->ident_ms) {
        ui_text(x, y, 1, ui_col.dim, "NOT IDENTIFIED YET (NEEDS 12 DB)");
    } else {
        snprintf(b, sizeof(b), "CHECKED %u S AGO", (unsigned)((ui_now_ms() - e->ident_ms) / 1000));
        ui_text(x, y, 1, ui_col.dim, b);
        y += 14;
        switch (id->wifi) {
        case FPV_WIFI_NONE: snprintf(b, sizeof(b), "WI-FI: NOTHING HEARD ON CH %u", id->wifi_chan); break;
        case FPV_WIFI_WEAK: snprintf(b, sizeof(b), "WI-FI: ONLY WEAK FRAMES (%d DBM)", id->wifi_rssi); break;
        case FPV_WIFI_NET:
            snprintf(b, sizeof(b), "WI-FI NETWORK \"%.22s\"", id->ssid[0] ? id->ssid : "HIDDEN");
            break;
        case FPV_WIFI_DATA: snprintf(b, sizeof(b), "WI-FI FRAMES, NO BEACONS (%d DBM)", id->wifi_rssi); break;
        case FPV_WIFI_OPENIPC: snprintf(b, sizeof(b), "OPENIPC (WFB-NG) FRAMES: %u", id->wfb); break;
        case FPV_WIFI_NO_CHANNEL: snprintf(b, sizeof(b), "WI-FI: NO WI-FI CHANNEL HERE"); break;
        default: snprintf(b, sizeof(b), "WI-FI: NOT CHECKED"); break;
        }
        ui_text(x, y, 1, ui_col.text, b);
        y += 12;
        if (id->frames) {
            snprintf(b, sizeof(b), "  %u FRAMES, %u BEACONS, BEST %d DBM CH %u", id->frames, id->beacons,
                     id->wifi_rssi, id->wifi_chan);
            ui_text(x, y, 1, ui_col.dim, b);
            y += 12;
        }
        if (id->tu_ns)
            snprintf(b, sizeof(b), "OFDM: SYMBOL %u.%u US (CP CORR %u.%02u)", (unsigned)(id->tu_ns / 1000),
                     (unsigned)(id->tu_ns % 1000 / 100), id->cp_x1000 / 1000, id->cp_x1000 % 1000 / 10);
        else
            snprintf(b, sizeof(b), "OFDM: NOT FOUND");
        ui_text(x, y + 2, 1, ui_col.text, b);
        y += 14;
        if (id->bw_khz)
            snprintf(b, sizeof(b), "WIDTH: %s%u.%u MHZ, CENTRE %c%d.%d MHZ", id->bw_wide ? ">" : "", id->bw_khz / 1000,
                     id->bw_khz % 1000 / 100, id->centre_khz < 0 ? '-' : '+', abs(id->centre_khz) / 1000,
                     abs(id->centre_khz) % 1000 / 100);
        else
            snprintf(b, sizeof(b), "WIDTH: NO CLEAR SIGNAL IN 80 MHZ VIEW");
        ui_text(x, y, 1, ui_col.text, b);
        y += 16;
        const char *g;
        if (id->wifi == FPV_WIFI_OPENIPC)
            g = "OPENIPC DIGITAL FPV VIDEO";
        else if (id->wifi == FPV_WIFI_NET || id->wifi == FPV_WIFI_DATA)
            g = "WI-FI TRAFFIC, NOT FPV VIDEO";
        else if (id->tu_ns >= 3000 && id->tu_ns <= 3450) /* weak frames refine to 3.0-3.4 us (measured) */
            g = "WI-FI-LIKE OFDM, NO FRAMES DECODED";
        else if (id->tu_ns)
            g = "NON-WI-FI OFDM LINK (DIGITAL)";
        else
            g = "NOT WI-FI, NO OFDM FOUND";
        snprintf(b, sizeof(b), "LIKELY: %s", g);
        ui_text(x, y, 1, class_colour(CL_DIGITAL), b);
        y += 14;
        if (e->id_files)
            snprintf(b, sizeof(b), "%u SNAPSHOTS SAVED IN SD:/IQ", e->id_files);
        else
            snprintf(b, sizeof(b), "NO SNAPSHOTS SAVED (SD CARD?)");
        ui_text(x, y, 1, ui_col.dim, b);
    }
    ui_button(16, BTN_Y0 - 30, 150, BTN_Y0 - 8, ID_INFO_WATCH, false, "WATCH");
    ui_button(170, BTN_Y0 - 30, UI_W - 16, BTN_Y0 - 8, ID_INFO_CLOSE, false, "CLOSE");
}

static void build_watch(void) {
    char b[48], nm[3];
    cell_name(st->wr, st->wc, nm);
    int pct = __builtin_popcount(st->lock_bits) * 100 / 32;
    const fpv_analysis_t *a = &st->last;
    snprintf(b, sizeof(b), "%s %u MHZ%s", nm, watch_mhz(), st->fine ? "*" : "");
    ui_text(4, HEAD_Y, 1, ui_col.text, b);
    if (st->last_lock)
        snprintf(b, sizeof(b), "%s LOCK %d%%", a->standard == FPV_STD_NTSC ? "NTSC" : "PAL", pct);
    else
        snprintf(b, sizeof(b), "NO SYNC %d%%", pct);
    ui_text(UI_W - 4 - ui_text_width(b, 1), HEAD_Y, 1, st->last_lock ? class_colour(CL_VIDEO) : ui_col.warn, b);
    if (!st->scope) {
        /* side panels */
        snprintf(b, sizeof(b), "%d", st->level_q4 / 4);
        ui_text(4, PIC_Y0 + 2, 1, ui_col.dim, "LVL");
        ui_text(4, PIC_Y0 + 12, 1, ui_col.text, b);
        ui_text(4, PIC_Y0 + 22, 1, ui_col.dim, "DBFS");
        int x = PIC_X0 + PIC_W + 4;
        ui_text(x, PIC_Y0 + 2, 1, ui_col.dim, "LINES");
        snprintf(b, sizeof(b), "%u/S", (unsigned)st->lines_sec);
        ui_text(x, PIC_Y0 + 12, 1, ui_col.text, b);
        ui_text(x, PIC_Y0 + 30, 1, ui_col.dim, "VSYNC");
        snprintf(b, sizeof(b), "%u", (unsigned)(st->pic.vsyncs > 9999 ? 9999 : st->pic.vsyncs));
        ui_text(x, PIC_Y0 + 40, 1, st->pic.anchored ? ui_col.text : ui_col.warn, b);
        ui_text(x, PIC_Y0 + 58, 1, ui_col.dim, "FREQ");
        /* carrier rest frequency (blanking level) against the channel */
        int32_t khz = st->last_lock ? fpv_units_to_hz(a->blank * a->polarity, a->fs_hz) / 1000
                                    : fpv_units_to_hz(a->freq_mean, a->fs_hz ? a->fs_hz : 20000000) / 1000;
        snprintf(b, sizeof(b), "%+d", (int)(khz / 100) * 100);
        ui_text(x, PIC_Y0 + 68, 1, ui_col.text, b);
        ui_text(x, PIC_Y0 + 78, 1, ui_col.dim, "KHZ");
        ui_text(x, PIC_Y0 + 96, 1, ui_col.dim, "POL");
        ui_text(x, PIC_Y0 + 106, 1, ui_col.text, st->pol < 0 ? "INV" : st->pol > 0 ? "NORM" : "-");
        ui_text(4, PIC_Y0 + 96, 1, ui_col.dim, "ENV");
        snprintf(b, sizeof(b), "%d", a->env_x100);
        ui_text(4, PIC_Y0 + 106, 1, ui_col.text, b);
        ui_text(4, PIC_Y0 + 124, 1, ui_col.dim, "DUTY");
        snprintf(b, sizeof(b), "%d%%", a->duty_pct);
        ui_text(4, PIC_Y0 + 134, 1, ui_col.text, b);
        if (st->sim) ui_text(PIC_X0 + 4, PIC_Y0 + 4, 1, ui_col.warn, "SIMULATED");
        if (!st->pic.lines_fed) ui_text_center(UI_W / 2, PIC_Y0 + PIC_H / 2 - 4, 1, ui_col.dim, "WAITING FOR VIDEO SYNC");
    } else {
        ui_text(4, PIC_Y0 + 2, 1, ui_col.dim, "DEMODULATED, 2 LINES (128 US)");
        if (st->scope_valid) {
            ui_text(UI_W - 40, PIC_Y0 + st->scope_white - 9, 1, ui_col.dim, "WHITE");
            ui_text(UI_W - 40, PIC_Y0 + st->scope_blank + 2, 1, ui_col.dim, "BLANK");
            ui_text(UI_W - 40, PIC_Y0 + st->scope_tip + 2, 1, ui_col.dim, "SYNC");
        }
    }
    ui_hit(0, PIC_Y0, UI_W, BTN_Y0, ID_PIC);
    static const char *const labels[] = {"SCAN", "-1M", "+1M", "SCOPE", "SIM", "CLEAR"};
    buttons(labels, 6, (st->scope ? 8 : 0) | (st->sim ? 16 : 0));
}

static void fpv_build(void) {
    char b[24];
    snprintf(b, sizeof(b), "%s", st->mode == M_WATCH ? "WATCH" : "SCAN 5.3-5.9G");
    ui_text(64, 15, 1, ui_col.accent, b);
    if (st->sim) ui_text(64 + ui_text_width(b, 1) + 8, 15, 1, ui_col.warn, "SIM");
    if (st->mode == M_WATCH)
        build_watch();
    else if (legend_on)
        build_legend();
    else if (st->info_r >= 0)
        build_info();
    else
        build_scan();
}

static void render_scan(int y, uint16_t *row) {
    uint16_t bg = ui_col.bg;
    if (y >= SPEC_Y0 && y < TICK_Y) {
        int h = TICK_Y - y; /* 1..SPEC_H */
        for (int x = 0; x < UI_W; x++) {
            uint16_t c = bg;
            if (st->col_valid[x] && st->floor_valid) {
                int v = (st->col_q4[x] - st->floor_q4 + 6 * 4) * SPEC_H / (DB_RANGE * 4 + 24);
                if (h <= v) c = heat_of(st->col_q4[x]);
            }
            row[x] = c;
        }
        /* channel ticks of the watched rows */
        if (y >= TICK_Y - 3) {
            for (int r = 0; r < ROWS; r++)
                for (int k = 0; k < COLS; k++) {
                    int x = x_of_mhz(chan_mhz[r][k]);
                    if (x >= 0 && x < UI_W) row[x] = class_colour(st->res[r][k].cls == CL_NONE ? CL_BURSTY : st->res[r][k].cls);
                }
        }
        return;
    }
    if (y >= TAB_Y0 && y < TAB_Y0 + ROWS * TAB_ROW) {
        int r = (y - TAB_Y0) / TAB_ROW, ry = (y - TAB_Y0) % TAB_ROW;
        for (int x = 0; x < UI_W; x++) row[x] = bg;
        for (int k = 0; k < COLS; k++) {
            const chres_t *e = &st->res[r][k];
            int x0 = TAB_X0 + k * TAB_COL;
            uint16_t c = heat_of(e->level_q4), edge = ui_col.border;
            bool ring = e->cls == CL_VIDEO || e->cls == CL_FM || e->cls == CL_DIGITAL;
            if (ring) edge = class_colour(e->cls);
            for (int x = x0 + 1; x < x0 + TAB_COL - 1; x++) {
                bool border = ry == 0 || ry == TAB_ROW - 2 || x == x0 + 1 || x == x0 + TAB_COL - 2;
                bool border2 = ring && (ry == 1 || ry == TAB_ROW - 3 || x == x0 + 2 || x == x0 + TAB_COL - 3);
                row[x] = ry == TAB_ROW - 1 ? bg : border || border2 ? edge : c;
            }
        }
        return;
    }
    for (int x = 0; x < UI_W; x++) row[x] = y >= BTN_Y0 ? ui_col.tool : bg;
}

static void render_watch(int y, uint16_t *row) {
    uint16_t bg = ui_col.bg;
    if (y < PIC_Y0 || y >= PIC_Y0 + PIC_H) {
        for (int x = 0; x < UI_W; x++) row[x] = y >= BTN_Y0 ? ui_col.tool : bg;
        return;
    }
    int r = y - PIC_Y0;
    if (st->scope) {
        uint16_t trace = ui_col.line, lvl = ui_col.grid;
        for (int x = 0; x < UI_W; x++) {
            uint16_t c = bg;
            if (st->scope_valid) {
                if (r == st->scope_tip || r == st->scope_blank || r == st->scope_white) c = lvl;
                if (x % 40 == 0 && (r & 3) == 0) c = lvl;
                if (r >= st->scope_hi[x] && r <= st->scope_lo[x]) c = trace;
            }
            row[x] = c;
        }
        return;
    }
    for (int x = 0; x < PIC_X0; x++) row[x] = bg;
    for (int x = PIC_X0 + PIC_W; x < UI_W; x++) row[x] = bg;
    /* level bar at the left */
    int lv = (st->level_q4 / 4 + 70) * 50 / 70; /* -70..0 dBFS over 50 rows */
    if (r >= 90 - lv && r < 90)
        for (int x = 32; x < 40; x++) row[x] = ui_col.line;
    const uint8_t *src = pix + r * PIC_W;
    bool stale = st->pic.row_frame[r] == 0;
    uint16_t age = (uint16_t)(st->pic.frame - st->pic.row_frame[r]);
    if (stale) {
        for (int x = 0; x < PIC_W; x++) row[PIC_X0 + x] = ui_col.panel;
    } else if (age > 600) {
        for (int x = 0; x < PIC_W; x++) row[PIC_X0 + x] = st->grey[src[x] >> 2];
    } else {
        for (int x = 0; x < PIC_W; x++) row[PIC_X0 + x] = st->grey[src[x]];
    }
}

static void fpv_render_row(int y, uint16_t *row) {
    if (st->mode == M_WATCH)
        render_watch(y, row);
    else
        render_scan(y, row);
}

static void fpv_tap(int id, int x, int y) {
    if (st->mode == M_SCAN && legend_on) {
        legend_on = false;
        return;
    }
    if (st->mode == M_SCAN && st->info_r >= 0) {
        if (id == ID_INFO_WATCH)
            watch_enter(st->info_r, st->info_k);
        else if (id == ID_INFO_CLOSE)
            st->info_r = -1;
        return;
    }
    if (st->mode == M_SCAN) {
        if (id == ID_TABLE) {
            int r = (y - TAB_Y0) / TAB_ROW, k = (x - TAB_X0) / TAB_COL;
            if (x < TAB_X0 || r < 0 || r >= ROWS || k < 0 || k >= COLS) return;
            if (st->res[r][k].cls == CL_DIGITAL || st->res[r][k].cls == CL_WIFI) {
                st->info_r = r;
                st->info_k = k;
                return;
            }
            watch_enter(r, k);
            return;
        }
        switch (id - ID_BTN) {
        case 0: ui_exit_plugin(); break;
        case 1:
            st->sim = !st->sim;
            ui_message(st->sim ? "SIM: TEST VTX ON R1 5658" : "SIM OFF");
            break;
        case 2:
            ident_abort();
            memset(st->res, 0, sizeof(st->res));
            memset(st->col_valid, 0, sizeof(st->col_valid));
            st->floor_valid = false;
            st->nverify = st->iverify = 0;
            st->step = 0;
            break;
        case 3: legend_on = true; break;
        }
        return;
    }
    switch (id - ID_BTN) {
    case 0: st->mode = M_SCAN; break;
    case 1:
        if (st->fine > -5) st->fine--;
        fpv_pic_clear(&st->pic);
        break;
    case 2:
        if (st->fine < 5) st->fine++;
        fpv_pic_clear(&st->pic);
        break;
    case 3: st->scope = !st->scope; break;
    case 4:
        st->sim = !st->sim;
        fpv_pic_clear(&st->pic);
        st->lock_bits = 0;
        break;
    case 5:
        fpv_pic_clear(&st->pic);
        st->lock_bits = 0;
        break;
    default:
        if (id == ID_PIC) st->scope = !st->scope;
        break;
    }
}

/* ---------- power cycle ---------- */

/* version, mode, watched row and column, fine tune, scope | sim << 1 */
static size_t fpv_state_save(uint8_t *b, size_t n) {
    if (n < 6) return 0;
    b[0] = 1;
    b[1] = (uint8_t)st->mode;
    b[2] = (uint8_t)st->wr;
    b[3] = (uint8_t)st->wc;
    b[4] = (uint8_t)(int8_t)st->fine;
    b[5] = (uint8_t)(st->scope | st->sim << 1);
    return 6;
}

static void fpv_state_load(const uint8_t *b, size_t n) {
    if (n < 6 || b[0] != 1) return;
    st->scope = b[5] & 1;
    st->sim = (b[5] & 2) != 0;
    if (b[1] == M_WATCH && b[2] < ROWS && b[3] < COLS) {
        watch_enter(b[2], b[3]);
        int f = (int8_t)b[4];
        st->fine = f < -5 ? -5 : f > 5 ? 5 : f;
    }
}

const plugin_t plugin_fpv = {
    .name = "FPV VIDEO",
    .note = "5.8G ANALOG FIND",
    .frame_us = 110000,
    .start = fpv_start,
    .stop = fpv_stop,
    .plan = fpv_plan,
    .process = fpv_process,
    .build = fpv_build,
    .render_row = fpv_render_row,
    .tap = fpv_tap,
    .state_save = fpv_state_save,
    .state_load = fpv_state_load,
};
