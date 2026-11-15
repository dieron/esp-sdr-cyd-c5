/* Host test for main/cyd/rdr_dsp.c (gcc in WSL; see lab/run_rdr_tests.sh).
 *
 *   rdr_host <jitter_us> <noise_sd> <wifi 0|1>
 *
 * Two simulated radars (a TDWR-like plain 1.1 us pulse and a 30 us chirp),
 * receiver noise and optional Wi-Fi-like bursts, captured with the plugin's
 * timing: SCAN steps 5240-5800 MHz at 80 MS/s, then DETAIL dwells on each radar
 * at 20 MS/s. Capture times reach the tracker with a random error of up to
 * +-jitter_us. Prints what was found against the truth. */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "rdr_dsp.h"

#define N 16380
static uint32_t w[N];

static double rnd(void) {
    return rand() / (double)RAND_MAX;
}
static double gauss(void) {
    double u = rnd() + 1e-12, v = rnd();
    return sqrt(-2 * log(u)) * cos(2 * M_PI * v);
}

static const rdr_sim_t truth[2] = {
    {5615300, 1100, 938000, 0, 12000, 60, 300, 12},  /* TDWR-like */
    {5530600, 30000, 3300000, 2000, 7000, 100, 150, 15}, /* chirped */
};

static double noise_sd;
static int wifi;
static double jitter_us;
static int64_t now_ps = 1000LL * 1000000000000LL;
static long bursts_total, rejected_total;

static void capture(int64_t lo_khz, unsigned fs, int32_t rx_half_khz, rdr_track_t *tr, int32_t accept_khz) {
    for (int j = 0; j < N; j++) {
        int i = (int)lrint(gauss() * noise_sd), q = (int)lrint(gauss() * noise_sd);
        w[j] = ((uint32_t)i & 0x3ffu) | (((uint32_t)-q & 0x3ffu) << 10);
    }
    if (wifi >= 2 && rnd() < 0.5) {
        /* the edge of a Wi-Fi channel at the filter's edge: a few subcarriers,
         * ~3 MHz of OFDM at -17 MHz, weak or strong, 20-300 us */
        int len = (int)((20 + 280 * rnd()) * fs / 1e6), at = (int)(rnd() * N);
        double amp = rnd() < 0.5 ? 25 : 250, f = -17e6 / fs, ph = 0;
        int L = (int)(fs / 3e6);
        double ri[64] = {0}, rq[64] = {0}, si = 0, sq = 0;
        bursts_total++;
        for (int j = at; j < at + len && j < N; j++) {
            double gi = gauss(), gq = gauss();
            si += gi - ri[j % L];
            sq += gq - rq[j % L];
            ri[j % L] = gi;
            rq[j % L] = gq;
            double a = amp / sqrt(L), c = cos(2 * M_PI * ph), sn = sin(2 * M_PI * ph);
            ph += f;
            int i = (int)lrint(a * (si * c - sq * sn) + gauss() * noise_sd), q = (int)lrint(a * (si * sn + sq * c) + gauss() * noise_sd);
            i = i > 511 ? 511 : i < -512 ? -512 : i;
            q = q > 511 ? 511 : q < -512 ? -512 : q;
            w[j] = ((uint32_t)i & 0x3ffu) | (((uint32_t)-q & 0x3ffu) << 10);
        }
    } else if (wifi && rnd() < 0.5) { /* a noise-like 40-300 us burst, as OFDM looks */
        int len = (int)((40 + 260 * rnd()) * fs / 1e6), at = (int)(rnd() * N);
        bursts_total++;
        for (int j = at; j < at + len && j < N; j++) {
            int i = (int)lrint(gauss() * 45), q = (int)lrint(gauss() * 45);
            w[j] = ((uint32_t)i & 0x3ffu) | (((uint32_t)-q & 0x3ffu) << 10);
        }
    }
    for (int k = 0; k < 2; k++) rdr_sim_add(&truth[k], w, N, fs, lo_khz, rx_half_khz, now_ps);
    rdr_snap_t s;
    rdr_find_pulses(w, N, fs, &s);
    rejected_total += s.rejected;
    int64_t told = now_ps + (int64_t)((rnd() * 2 - 1) * jitter_us * 1e6);
    rdr_track_feed(tr, &s, w, N, fs, lo_khz, accept_khz, told);
    now_ps += (int64_t)N * (1000000000000LL / fs);
}

static void report(const char *title, rdr_track_t *tr) {
    printf("-- %s\n", title);
    for (int k = 0; k < RDR_MAX_RADARS; k++) {
        rdr_radar_t *r = &tr->r[k];
        if (!r->used) continue;
        rdr_track_estimate(r);
        printf("   %s %8.3f MHz  width %6.2f us  chirp %5d kHz  pulses %5u  PRI %8.1f us (%d pairs)  rotation %5.1f s (%d "
               "passes)  peak %d dB over noise  strong %u steady %u\n",
               r->pulses >= 3 && r->steady * 3 >= r->strong * 2 && rdr_db4(r->peak) - rdr_db4(r->noise) >= 48 ? "LISTED " : "hidden ",
               r->freq_khz / 1000.0,
               r->width_ns / 1000.0, r->chirp_khz, r->pulses, r->pri_ns / 1000.0, r->pri_support,
               r->rot_ms / 1000.0, r->rot_hits, (rdr_db4(r->peak) - rdr_db4(r->noise)) / 4, r->strong, r->steady);
    }
}

int main(int argc, char **argv) {
    jitter_us = argc > 1 ? atof(argv[1]) : 8;
    noise_sd = argc > 2 ? atof(argv[2]) : 6;
    wifi = argc > 3 ? atoi(argv[3]) : 1;
    srand(42);
    printf("truth: 5615.300 MHz 1.10 us plain, PRI 938 us, rotation 12 s | 5530.600 MHz 30 us, 2000 kHz chirp, PRI "
           "3300 us, rotation 7 s\n");
    /* SCAN: 14 steps of 40 MHz, 6 snapshots each, 31 ms retune */
    rdr_track_t tr;
    rdr_track_init(&tr);
    for (int sweep = 0; sweep < 100; sweep++)
        for (int st = 0; st < 14; st++) {
            int64_t lo = (5260 + 40 * st) * 1000LL;
            now_ps += 31000000000LL;
            for (int k = 0; k < 6; k++) {
                capture(lo, 80000000, 24000, &tr, 20000);
                now_ps += 3300000000LL;
            }
        }
    report("SCAN, 100 sweeps (about 75 s)", &tr);
    /* DETAIL on each radar: 20 MS/s, a snapshot about every 10 ms (as on the board), 60 s */
    for (int k = 0; k < 2; k++) {
        rdr_track_t td;
        rdr_track_init(&td);
        int64_t lo = (truth[k].freq_khz + 500) / 1000 * 1000;
        int64_t end = now_ps + 60LL * 1000000000000LL;
        while (now_ps < end) {
            capture(lo, 20000000, 12000, &td, 9000);
            now_ps += (int64_t)((8 + 4 * rnd()) * 1e9); /* the board manages about 77 snapshots/s */
        }
        report(k ? "DETAIL 5531 MHz, 60 s" : "DETAIL 5615 MHz, 60 s", &td);
    }
    printf("Wi-Fi-like bursts sent %ld, bursts rejected %ld\n", bursts_total, rejected_total);
    return 0;
}
