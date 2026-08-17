#ifndef HSFUSER_DRIFT_H
#define HSFUSER_DRIFT_H

#include <stdint.h>

#define DRIFT_TAPS   48
#define DRIFT_PHASES 1024
#define DRIFT_BETA   5.0    /* Kaiser beta; see build_table() */
#define DRIFT_BUF    8192
#define DRIFT_HORIZON_S 200  /* call length the headroom must cover */
#define DRIFT_MAXPPM 1000.0  /* lag is sized for this REGARDLESS of actual ppm */

struct drift {
    double   buf[DRIFT_BUF];
    unsigned long wr;      /* samples written                        */
    double   rd;           /* fractional read position               */
    double   step;         /* 1 + ppm/1e6                            */
    double   ppm;
    int      rate;
    int      active;
    unsigned long prime;
    unsigned long starved;
    unsigned long overrun;
};

void   drift_init(struct drift *d, int rate_hz, double ppm);
void   drift_push(struct drift *d, const int16_t *in, int n);
int    drift_pull(struct drift *d, int16_t *out, int n);   /* 0 if inactive */
double drift_offset_samples(const struct drift *d);

/*
 * The two below exist so this resampler can be run BACKWARDS -- as a correction
 * rather than a model. drift_init() fixes the ratio for the life of the object,
 * which is right for modelling a constant offset and useless for tracking one:
 * an ASRC has to steer the ratio continuously as it learns the far end's clock.
 *
 * Same interpolator either way, deliberately. Writing a second one would mean
 * the thing correcting the offset and the thing measuring it had different
 * passbands, and this file's header records at length what an unflat passband
 * did to a measurement here.
 */

/*
 * Initialise with an explicit priming lag, in input samples.
 *
 * drift_init() sizes the lag for DRIFT_MAXPPM over DRIFT_HORIZON_S so a sweep
 * holds latency constant while ppm varies -- 212 ms, fine for an offline model
 * and far too much for a live call. A tracking ASRC needs only the
 * interpolator's lookahead plus a little slack, and pays that as real latency.
 */
void   drift_init_lag(struct drift *d, int rate_hz, double ppm,
                      unsigned long lag);

/* Steer the ratio. Always leaves the object active: something being steered is
 * in use even when the current correction happens to be zero. */
void   drift_set_ppm(struct drift *d, double ppm);

/* Input samples buffered ahead of the read pointer. */
double drift_buffered(const struct drift *d);

#endif
