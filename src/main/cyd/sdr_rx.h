#pragma once
/* On-device receiver API for the CYD front end. Implemented in
 * main/families/c5_c6_c61/receiver.c when ESP_SDR_CYD is defined. */
#include <stdbool.h>
#include <stdint.h>

#define SDR_MAX_SAMPLES 16380u

/* ESP32-C5 dump-clock rate codes (docs/protocol.md). */
#define SDR_RATE_80M 0u
#define SDR_RATE_40M 1u
#define SDR_RATE_20M 2u
#define SDR_RATE_10M 3u
#define SDR_RATE_8M  4u
#define SDR_RATE_4M  5u

typedef enum { SDR_OK, SDR_ERR_ARGS, SDR_ERR_TIMEOUT, SDR_ERR_OVERRUN } sdr_status_t;

/* Retune to a whole-MHz receive frequency (recalibrates the RX DC tables).
 * Any 100..6000 MHz is accepted; the PLL only locks in parts of that range. */
bool sdr_tune(unsigned mhz);
unsigned sdr_frequency(void);
/* manual=false selects the hardware AGC; code is a PHY gain index, not dB. */
bool sdr_gain_set(bool manual, unsigned code);
unsigned sdr_gain_max(void);
/* Analog filter: 0 = widest, else approx. MHz (11..48). Switching between the
 * narrow (<=23 MHz) and wide PHY modes reruns the channel calibration. */
void sdr_bandwidth(unsigned mhz);
/* One snapshot of n raw 32-bit words: bits 0-9 I, bits 10-19 -Q (both signed
 * 10-bit). The buffer is reused by the next capture. */
sdr_status_t sdr_capture(unsigned n, unsigned rate_code, const uint32_t **samples, uint32_t *elapsed_us);

/* Scratch RAM for the front end: the lower half of the RF dump bank, which the
 * dump itself never writes. Fast internal SRAM, but only valid between
 * captures: the modem owns the whole bank while sdr_capture() runs. */
#define SDR_SCRATCH_BYTES 65536u
void *sdr_scratch(void);
/* Hand the radio back to the normal PHY (Bluetooth): drop the forced RX test
 * mode and forced gain. The next sdr_capture() sets the receiver up again. */
void sdr_release(void);

/* Provided by main/cyd/cyd_app.c */
void cyd_early_init(void);
void cyd_app_run(void);
