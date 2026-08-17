#ifndef HSFUSER_LINEMODEL_H
#define HSFUSER_LINEMODEL_H

#include <stdint.h>

#define LINEMODEL_TAPS 129      /* same order chanshim.py uses */

struct linemodel {
    double h[LINEMODEL_TAPS];
    double hist[LINEMODEL_TAPS];
    int    pos;
    int    rate;
    double tilt_db;
    int    active;
};

/* tilt_db: linear slope added across 300-3400 Hz. Negative = HF attenuated. */
void   linemodel_init(struct linemodel *lm, int rate_hz, double tilt_db);
void   linemodel_process(struct linemodel *lm, int16_t *buf, int n);

/*
 * Which curve. "vg204" / "vg204-2000" selects the original, kept so section 3's
 * results stay reproducible; anything else (including NULL) selects the curve
 * measured on this bench, which is the default because it is the accurate one.
 * Call before linemodel_init.
 */
void   linemodel_curve(const char *name);
const char *linemodel_curve_name(void);

/* For the self-test: achieved response, and the curve it is fitted to. */
double linemodel_response_db(const struct linemodel *lm, double f_hz);
double linemodel_target_db(double f_hz, double tilt_db);

#endif
