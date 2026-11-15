#pragma once
/* Pulsed-radar detection from ESP-SDR snapshots (5 GHz weather and DFS radars).
 *
 * Portable C (no ESP-IDF), so lab/rdr_host.c replays it on a PC.
 *
 * A radar sends short pulses (about 0.5-100 us) of a single carrier, often
 * with a frequency sweep (chirp) inside, every 0.2-5 ms, from an antenna that
 * rotates. They carry no data, but their shape and rhythm identify the radar:
 *
 * - rdr_find_pulses() finds pulses in one snapshot: runs of power at least
 *   9 dB over the noise, fully inside the snapshot, with a constant envelope
 *   and a steady or linearly swept frequency (Wi-Fi/LTE bursts are noise-like
 *   in both and are rejected). It measures width, carrier offset and chirp.
 * - rdr_track_feed() sorts pulses into radars by frequency and keeps their
 *   arrival times (capture time + position) and a level history.
 * - rdr_track_estimate() derives the pulse repetition interval (PRI) from the
 *   arrival-time differences, and the antenna rotation period from the
 *   regular level peaks when the main beam sweeps past. */
#include <stdbool.h>
#include <stdint.h>

#define RDR_MAX_PULSES 32
#define RDR_MAX_RADARS 8
#define RDR_TIMES      128  /* arrival times kept per radar */
#define RDR_HIST       320  /* level history bins */
#define RDR_HIST_MS    200  /* per bin: 64 s in all */
#define RDR_SHAPE      64   /* points of the pulse shape */
#define RDR_WINDOWS    256  /* snapshots kept per radar for the PRI */

typedef struct {
    int32_t start_q8;  /* half-power rising edge, samples * 256 */
    int32_t width_ns;  /* at half power */
    uint32_t peak;     /* peak |z|^2, 10-bit counts */
    int32_t freq_hz;   /* carrier minus LO, mean over the pulse */
    int32_t chirp_hz;  /* frequency change from start to end of the pulse */
    int32_t spread_hz; /* rms deviation from a straight-line frequency fit */
    int env_x100;      /* E p^2 / (E p)^2 over the pulse: 100 = constant envelope */
    bool clipped;      /* the ADC limited: level is a lower bound */
} rdr_pulse_t;

typedef struct {
    int mean_i, mean_q; /* DC removed before measuring */
    uint32_t noise; /* noise power per sample, 10-bit counts */
    int n;          /* accepted pulses */
    int rejected;   /* bursts that were not radar-like (Wi-Fi etc.) */
    rdr_pulse_t p[RDR_MAX_PULSES];
} rdr_snap_t;

void rdr_find_pulses(const uint32_t *w, unsigned n, unsigned fs_hz, rdr_snap_t *s);

/* ---------- tracker ---------- */

typedef struct {
    bool used;
    int64_t freq_khz; /* absolute, smoothed */
    uint32_t pulses;
    uint32_t strong; /* pulses within 6 dB of the strongest */
    uint32_t steady; /* strong pulses within 25-33 % of the usual width: a radar repeats its pulse */
    int32_t width_ns, chirp_khz;
    uint32_t peak, last_peak, noise;
    bool clipped;
    int64_t first_ps, last_ps;
    /* arrival times, and the snapshots that could have seen this radar */
    int64_t t_ps[RDR_TIMES];
    int nt, ti;
    /* snapshots around the pulses (within 40 ms of one that had a pulse) */
    int64_t win_ps[RDR_WINDOWS];
    int32_t win_len_ns[RDR_WINDOWS];
    bool win_pulse[RDR_WINDOWS];
    int nw, wi;
    int64_t pend_ps[4]; /* the last snapshots before a pulse arrives */
    int32_t pend_len[4];
    int npend;
    int64_t keep_until_ps;
    bool seen; /* in the snapshot being fed */
    bool shown; /* for the user interface: passed its checks once */
    uint32_t pri_ns;   /* 0 = unknown */
    uint32_t est_pulses; /* pulses at the last estimate */
    int pri_support;   /* pairs that agree with it */
    uint32_t rot_ms;   /* 0 = unknown */
    int rot_hits;
    /* level history: dB above noise * 2 per RDR_HIST_MS bin, ring by bin number */
    uint8_t hist[RDR_HIST];
    int64_t hist_last; /* bin number of the newest bin */
    /* last strong pulse: power (0..1000 of peak) and frequency against the pulse's mean
     * (kHz, INT16_MIN = too weak to measure) */
    int16_t shape_p[RDR_SHAPE], shape_khz[RDR_SHAPE];
    int32_t shape_ns; /* time per shape point */
    uint32_t shape_peak;
    int64_t shape_ps;
} rdr_radar_t;

typedef struct {
    rdr_radar_t r[RDR_MAX_RADARS];
    int match_khz; /* pulses within this of a radar's frequency belong to it */
} rdr_track_t;

void rdr_track_init(rdr_track_t *t);
/* Add the pulses of one snapshot taken with the LO at lo_khz, sample 0 at
 * t0_ps; only pulses within +-accept_khz of the LO are used. Returns the
 * index of a radar seen for the first time, or -1. */
int rdr_track_feed(rdr_track_t *t, const rdr_snap_t *s, const uint32_t *w, unsigned n, unsigned fs_hz, int64_t lo_khz,
                   int32_t accept_khz, int64_t t0_ps);
/* PRI and rotation from the data so far. */
void rdr_track_estimate(rdr_radar_t *r);
/* 40*log10(p), quarter dB (approximate, integer only) */
int rdr_db4(uint64_t p);

/* ---------- simulated radar ---------- */

typedef struct {
    int64_t freq_khz;
    int32_t width_ns;
    int32_t pri_ns;
    int32_t chirp_khz; /* total sweep across the pulse, 0 = plain pulse */
    int32_t rot_ms;    /* antenna rotation period */
    int32_t beam_ms;   /* main beam -3 dB dwell */
    int amp_main;      /* counts at the beam peak */
    int amp_side;      /* counts from the sidelobes, always */
} rdr_sim_t;

/* Add the radar's pulses to n raw words captured at lo_khz from t0_ps. */
void rdr_sim_add(const rdr_sim_t *r, uint32_t *w, unsigned n, unsigned fs_hz, int64_t lo_khz, int32_t rx_half_khz,
                 int64_t t0_ps);
