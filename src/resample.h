#ifndef HSFUSER_RESAMPLE_H
#define HSFUSER_RESAMPLE_H

#include <stdint.h>

#define RESAMPLE_MAXTAPS 401

struct resampler {
    double hist[RESAMPLE_MAXTAPS];
    int    pos;
};

/* Filter profile. Defaults model an exchange line card: flat to 3700 Hz,
 * stopped by 4050 Hz, 80 dB. Call before resample_init. */
void resample_configure(int taps, double pass_hz, double stop_hz, double atten_db);

void resample_init(struct resampler *r);

/* 16 kHz -> 8 kHz. Returns samples written (n_in/2). */
int  resample_down(struct resampler *r, const int16_t *in, int n_in, int16_t *out);

/* 8 kHz -> 16 kHz. Returns samples written (n_in*2). */
int  resample_up(struct resampler *r, const int16_t *in, int n_in, int16_t *out);

/* Introspection, for the self-test. */
double resample_response(double freq_hz);      /* |H(f)| at the 16 kHz rate */
double resample_group_delay_samples(void);
int    resample_taps(void);

#endif
