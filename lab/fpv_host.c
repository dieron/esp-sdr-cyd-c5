/* Host replay test for main/cyd/fpv_dsp.c (build with gcc in WSL, see
 * lab/run_fpv_tests.sh).
 *
 *   fpv_host sim  <pal|ntsc> <snr_db> <polarity> <ppm> <jitter_us> <snaps> <out.pgm>
 *   fpv_host file <snapshots.bin> <out.pgm>
 *
 * sim: the C simulator transmits, captures happen at random times 4-40 ms
 * apart, and the analyser is told each capture time with a random error of up
 * to +-jitter_us (the device measures it with esp_timer).
 * file: snapshots written by lab/fpv_synth.py ("FPVS" records).
 * Prints lock statistics and writes the recovered picture as a PGM; for sim
 * it also prints the correlation with the transmitted test picture. */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "fpv_dsp.h"

#define PW 224
#define PH 168
#define NMAX 16380

static uint32_t words[NMAX];
static int16_t demod[NMAX];
static uint8_t pix[PW * PH];
static uint16_t rowf[PH];

static void write_pgm(const char *path, const uint8_t *p, int w, int h) {
    FILE *f = fopen(path, "wb");
    if (!f) return;
    fprintf(f, "P5\n%d %d\n255\n", w, h);
    fwrite(p, 1, (size_t)w * h, f);
    fclose(f);
}

static double rnd(void) {
    return rand() / (double)RAND_MAX;
}

typedef struct {
    int snaps, locked, pal, ntsc, pos_pol, vsync;
    long lines;
    double env, duty;
} stats_t;

static int pic_pol;
static void analyse(const uint32_t *w, unsigned n, unsigned fs, int64_t t0_ps, fpv_pic_t *pic, stats_t *st,
                    int verbose) {
    fpv_analysis_t a;
    fpv_demod(w, n, fs, demod, &a);
    bool lock = fpv_sync(demod, &a, pic->standard ? pic_pol : 0);
    if (lock) pic_pol = a.polarity;
    st->snaps++;
    st->env += a.env_x100;
    st->duty += a.duty_pct;
    if (lock) {
        st->locked++;
        st->pal += a.standard == FPV_STD_PAL;
        st->ntsc += a.standard == FPV_STD_NTSC;
        st->pos_pol += a.polarity > 0;
        st->vsync += a.vsync_q8 >= 0;
        st->lines += a.nlines;
        fpv_pic_feed(pic, demod, &a, t0_ps);
    }
    if (verbose)
        printf("snap %3d: lock %d std %d pol %+d edges %2d matched %2d/%2d period %.3f vsync %7.1f lines %2d env %d "
               "duty %d tip %d blank %d\n",
               st->snaps, lock, a.standard, a.polarity, a.edges, a.matched, a.expected, a.period_q8 / 256.0,
               a.vsync_q8 / 256.0, a.nlines, a.env_x100, a.duty_pct, a.tip, a.blank);
}

static void report(const stats_t *st, const fpv_pic_t *pic) {
    int filled = 0;
    for (int r = 0; r < PH; r++) filled += rowf[r] != 0;
    printf("snapshots %d, locked %d (%.0f%%), PAL %d NTSC %d, +pol %d, vsync %d, lines %ld, rows filled %d/%d, "
           "mean env %.0f duty %.0f, line %.4f us\n",
           st->snaps, st->locked, 100.0 * st->locked / st->snaps, st->pal, st->ntsc, st->pos_pol, st->vsync,
           st->lines, filled, PH, st->env / st->snaps, st->duty / st->snaps, pic->line_ps / 1e6);
}

int main(int argc, char **argv) {
    if (argc >= 9 && !strcmp(argv[1], "sim")) {
        int std = !strcmp(argv[2], "ntsc") ? FPV_STD_NTSC : FPV_STD_PAL;
        double snr = atof(argv[3]);
        int pol = atoi(argv[4]), ppm = atoi(argv[5]);
        double jit = atof(argv[6]);
        int snaps = atoi(argv[7]);
        srand(1234);
        fpv_sim_t s = {std, 700000, 8000000, pol, 200, 0, ppm, 99};
        /* SNR over the receive bandwidth: noise sd per I and Q */
        s.noise = snr > 90 ? 0 : (int)lrint(200 / sqrt(2 * pow(10, snr / 10)));
        if (snr < -90) s.amp = 0, s.noise = 60;
        fpv_pic_t pic;
        fpv_pic_init(&pic, pix, rowf, PW, PH);
        stats_t st = {0};
        int64_t t = 123456789LL * 1000000LL;
        for (int k = 0; k < snaps; k++) {
            t += (int64_t)((4 + 36 * rnd()) * 1e9);
            fpv_sim_capture(&s, words, NMAX, 20000000, t);
            int64_t told = t + (int64_t)((rnd() * 2 - 1) * jit * 1e6);
            analyse(words, NMAX, 20000000, told, &pic, &st, k < 6);
        }
        report(&st, &pic);
        write_pgm(argv[8], pix, PW, PH);
        /* reference: the transmitted picture at the same size, one field */
        static uint8_t ref[PW * PH];
        int rows = (std == FPV_STD_PAL ? 288 : 242) * 2;
        for (int r = 0; r < PH; r++)
            for (int c = 0; c < PW; c++) ref[r * PW + c] = (uint8_t)fpv_sim_pixel(r * rows / PH, rows, c * 1024 / PW + 2);
        char rp[512];
        snprintf(rp, sizeof(rp), "%s.ref.pgm", argv[8]);
        write_pgm(rp, ref, PW, PH);
        double sx = 0, sy = 0, sxx = 0, syy = 0, sxy = 0;
        int nn = 0;
        for (int r = 0; r < PH; r++) {
            if (!rowf[r]) continue;
            for (int c = 0; c < PW; c++) {
                double x = pix[r * PW + c], y = ref[r * PW + c];
                sx += x, sy += y, sxx += x * x, syy += y * y, sxy += x * y;
                nn++;
            }
        }
        double corr = nn ? (sxy - sx * sy / nn) / sqrt((sxx - sx * sx / nn) * (syy - sy * sy / nn) + 1e-9) : 0;
        printf("picture correlation with the transmitted picture: %.3f\n", corr);
        return 0;
    }
    if (argc >= 4 && !strcmp(argv[1], "file")) {
        FILE *f = fopen(argv[2], "rb");
        if (!f) return 1;
        fpv_pic_t pic;
        fpv_pic_init(&pic, pix, rowf, PW, PH);
        stats_t st = {0};
        char magic[4];
        while (fread(magic, 1, 4, f) == 4 && !memcmp(magic, "FPVS", 4)) {
            int64_t t0;
            uint32_t n, fs;
            if (fread(&t0, 8, 1, f) != 1 || fread(&n, 4, 1, f) != 1 || fread(&fs, 4, 1, f) != 1 || n > NMAX) break;
            if (fread(words, 4, n, f) != n) break;
            analyse(words, n, fs, t0, &pic, &st, st.snaps < 6);
        }
        fclose(f);
        report(&st, &pic);
        write_pgm(argv[3], pix, PW, PH);
        return 0;
    }
    fprintf(stderr, "usage: see the comment at the top\n");
    return 2;
}
