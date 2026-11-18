/* What is a "DIGITAL?" channel? Three checks for a continuous wideband signal:
 *
 *   OFDM   in a 20 MS/s snapshot: OFDM symbols start with a copy of their own
 *          end (the cyclic prefix), so the signal correlates with itself one
 *          useful-symbol length later. The lag says which family (3.2 us =
 *          Wi-Fi 802.11a/n/ac). Noise and the receiver's own hiss never do.
 *   width  in an 80 MS/s snapshot: the -10 dB occupied bandwidth and centre.
 *   Wi-Fi  the chip's own Wi-Fi receiver listens on the 20 MHz Wi-Fi channel(s)
 *          over the cell: router beacons (with the network name), other
 *          Wi-Fi frames, or OpenIPC / wfb-ng video frames.
 *
 * Plus saving raw snapshots to the SD card as SigMF (ci16_le), for a closer
 * look on a PC (tools/fpv_iq_report.py). */
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

enum {
    FPV_WIFI_UNCHECKED = 0,
    FPV_WIFI_NONE = 1,    /* listened: no Wi-Fi frames at all */
    FPV_WIFI_WEAK = 2,    /* only weak Wi-Fi frames (another, distant network) */
    FPV_WIFI_NET = 3,     /* strong beacons: a Wi-Fi network (ssid) */
    FPV_WIFI_DATA = 4,    /* strong Wi-Fi frames, no beacons */
    FPV_WIFI_OPENIPC = 5, /* wfb-ng frames: OpenIPC digital FPV video */
    FPV_WIFI_NO_CHANNEL = 6, /* no Wi-Fi channel covers this frequency */
};

typedef struct {
    /* OFDM test (20 MS/s) */
    bool ofdm_done;
    uint32_t tu_ns;      /* useful symbol length, 0 = no OFDM found */
    uint16_t cp_x1000;   /* correlation at that lag */
    uint16_t base_x1000; /* median correlation over all lags: the test's noise */
    /* occupied bandwidth (80 MS/s) */
    bool bw_done;
    uint16_t bw_khz;     /* -10 dB width, 0 = no clear signal */
    int16_t centre_khz;  /* signal centre against the cell frequency */
    bool bw_wide;        /* reaches the edge of the view: at least bw_khz */
    /* Wi-Fi listen */
    uint8_t wifi;        /* FPV_WIFI_* */
    uint8_t wifi_chan;   /* channel of the strongest frame */
    int8_t wifi_rssi;    /* strongest frame, dBm (0 = none) */
    uint16_t frames, beacons, wfb;
    char ssid[33];       /* strongest beacon's network name */
} fpv_ident_t;

/* Frames weaker than this do not make a channel "Wi-Fi". */
#define FPV_WIFI_STRONG_DBM (-80)

/* scratch: at least 20 KB (the plugin's sdr_scratch() between captures) */
void fpv_ofdm_scan(const uint32_t *w, unsigned n, unsigned fs_hz, void *scratch, fpv_ident_t *out);
/* w: an 80 MS/s snapshot tuned to the cell */
void fpv_band_width(const uint32_t *w, unsigned n, fpv_ident_t *out);
/* Listen with the Wi-Fi receiver on the channels covering mhz, dwell_ms each.
 * The caller must have handed the radio back first (sdr_release()). */
void fpv_wifi_listen(unsigned mhz, unsigned dwell_ms, fpv_ident_t *out);

/* Listen on one Wi-Fi channel (2.4 or 5 GHz number) for dwell_ms, after
 * sdr_release(), as fpv_wifi_listen does (WI-FI CHANNELS tool). */
typedef struct {
    bool ok;               /* the channel could be set */
    uint16_t frames, beacons;
    uint8_t nets;          /* distinct beacon senders (BSSIDs), up to 16 */
    int8_t rssi;           /* strongest frame, dBm (0 = none) */
    int8_t beacon_rssi;    /* strongest named beacon */
    char ssid[33];         /* its network name */
} wifi_heard_t;
void wifi_listen_one(uint8_t ch, unsigned dwell_ms, wifi_heard_t *out);

/* Short verdict for the screen and logs, e.g. "NOT WI-FI, OFDM 66.7US, 18MHZ" */
void fpv_ident_text(const fpv_ident_t *id, char *buf, size_t n);
/* Hit detail fields (docs/ble-gps-protocol.md, class 4) */
uint16_t fpv_ident_detail1(const fpv_ident_t *id);
uint16_t fpv_ident_detail2(const fpv_ident_t *id);

/* SigMF on the SD card, under /sd/iq. Data first (one call per snapshot),
 * then the metadata once the identification is complete. The display bus
 * must be idle. */
bool fpv_iq_data(const char *name, const uint32_t *w, unsigned n);
typedef struct {
    const char *name;    /* file name without extension */
    unsigned rate_hz, mhz, n, filter_mhz;
    uint32_t utc;        /* capture time, Unix s; 0 = unknown */
    const char *cell;    /* "A4", or NULL */
    const char *cls;     /* "DIGITAL" ... */
    int level_db;        /* over the noise floor */
    bool sim;
} fpv_iq_info_t;
bool fpv_iq_meta(const fpv_iq_info_t *info, const fpv_ident_t *id);
/* SD card usable (mounted now, or a retry is due); false while it is missing. */
bool fpv_iq_ready(void);
