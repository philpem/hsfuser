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

#endif
