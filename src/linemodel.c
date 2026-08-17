/*
 * linemodel.c - the frequency response of a real telephone line.
 *
 * Noise alone is the wrong model for a subscriber loop or an ATA. Anything
 * loud enough to be objectionable to a human would be reported and repaired,
 * so the realistic regime is a good signal-to-noise ratio plus DISTORTION:
 * the band edge rolling off, and several dB of tilt across the voice band.
 *
 * The response here is chanshim.py's, so results are directly comparable with
 * the D-modem bench rather than merely similar. It is fitted to points
 * measured from a VG204 ATA (their finding 1907), not to a textbook template:
 *
 *      flat to 3300 Hz, -6.2 dB at 3400, -15.5 at 3700, -33.6 at 3900
 *
 * That shape matters more than its steepness. V.34 at 33600 uses 3429 baud on
 * a 1959 Hz carrier and so occupies 244-3674 Hz; a rectangular low-pass would
 * be wrong in exactly the region that decides whether that survives, which is
 * why the measured curve is used instead of an idealised one.
 *
 * CHAN_TILT adds a linear slope in dB from 300 to 3400 Hz on top of it, held
 * flat outside so it neither fights the band limit at the top nor the DC block
 * at the bottom. NEGATIVE is the physical case: high frequencies attenuated.
 *
 * On cascading with the resampler's anti-alias filter: this is physically
 * correct rather than double-counting. A real signal crosses the line and is
 * THEN band-limited by the codec's anti-alias filter before sampling. Our
 * anti-alias response is flat to 3700 (-0.00 dB at 3400, -0.00 at 3673), so
 * through the region where the VG204 curve does its work the cascade is the
 * VG204 curve. The two only compound above 3800, where the signal is already
 * more than 30 dB down and nothing depends on it.
 */
#define _GNU_SOURCE
#include <math.h>
#include <stdlib.h>
#include <string.h>

#include "linemodel.h"

#define GRID  512          /* magnitude samples over 0..rate/2 */
#define NFFT  (2 * GRID - 2)

/*
 * TWO CURVES, because the original turned out to be about twice as steep as a
 * real analogue hop.
 *
 * vg204-2000 is the curve this project was built on, fitted to points from a
 * VG204 ATA (chanshim.py's finding 1907). Every result in section 3 of
 * docs/channel-results.md was measured with it, so it stays reachable and
 * reproducible.
 *
 * ata-measured is fitted to THIS bench, from the V.34 phase-2 line probe in
 * recorded calls to all three hardware modems -- 21 equal-amplitude tones on a
 * 150 Hz grid that the peer transmits to a standard, so every call carries a
 * calibrated sweep. Taken as the DIFFERENCE from a pure-SIP call between two of
 * our own endpoints, which cancels a +/-0.7 dB ripple that the 150 Hz grid beats
 * against the analysis FFT and which appears identically in every column. What
 * is left is what the analogue hop itself adds.
 *
 * The shape was right and the depth was not:
 *
 *     Hz     vg204-2000   measured
 *     3400      -6.2       -2.2
 *     3700     -15.5       -8.4
 *
 * That matters because V.34 at 3429 baud occupies 244-3674 Hz, so this is
 * exactly the region that decides the rate. The old curve costs about a rate
 * step more than the real hop does, which made every modelled result derived
 * from it needlessly gloomy.
 *
 * Above 3750 Hz is EXTRAPOLATED, not measured: the probe grid stops there. The
 * continuation keeps the measured slope and then steepens toward Nyquist, since
 * an 8 kHz sampled path must have an anti-alias filter somewhere. Nothing in
 * V.34 depends on it -- the signal is already 10 dB down and outside the band.
 */
static const double f_vg204[] = {    0,  300, 3000, 3300,  3400,  3700,  3900,  4000 };
static const double d_vg204[] = {  0.0,  0.0,  0.0,  0.0,  -6.2, -15.5, -33.6, -40.0 };

static const double f_ata[]   = {    0,  300, 2850, 3000, 3150, 3300, 3450, 3600,
                                  3750, 3900, 4000 };
static const double d_ata[]   = {  0.0,  0.0,  0.0, -0.5, -0.9, -1.6, -2.5, -5.2,
                                 -10.0, -20.0, -30.0 };

static const double *f_pts = f_ata, *d_pts = d_ata;
static int NPTS = (int)(sizeof(f_ata) / sizeof(f_ata[0]));

void linemodel_curve(const char *name)
{
    if (name && (!strcmp(name, "vg204") || !strcmp(name, "vg204-2000"))) {
        f_pts = f_vg204; d_pts = d_vg204;
        NPTS = (int)(sizeof(f_vg204) / sizeof(f_vg204[0]));
    } else {
        f_pts = f_ata; d_pts = d_ata;
        NPTS = (int)(sizeof(f_ata) / sizeof(f_ata[0]));
    }
}

const char *linemodel_curve_name(void)
{
    return f_pts == f_vg204 ? "vg204-2000" : "ata-measured";
}

static double interp_db(double f, double tilt_db)
{
    double d;
    int i;

    if (f <= f_pts[0])          d = d_pts[0];
    else if (f >= f_pts[NPTS-1]) d = d_pts[NPTS-1];
    else {
        for (i = 1; i < NPTS; i++)
            if (f <= f_pts[i]) break;
        double t = (f - f_pts[i-1]) / (f_pts[i] - f_pts[i-1]);
        d = d_pts[i-1] + t * (d_pts[i] - d_pts[i-1]);
    }

    if (tilt_db != 0.0) {
        double lo = 300.0, hi = 3400.0;
        double x = (f - lo) / (hi - lo);
        if (x < 0.0) x = 0.0;
        if (x > 1.0) x = 1.0;
        d += x * tilt_db;
    }
    return d;
}

void linemodel_init(struct linemodel *lm, int rate_hz, double tilt_db)
{
    memset(lm, 0, sizeof(*lm));
    lm->rate    = rate_hz;
    lm->tilt_db = tilt_db;

    /*
     * Zero-phase design: build the magnitude on a grid, then take the inverse
     * DFT of the (real, symmetric) spectrum directly. Only 129 outputs over
     * 1022 bins, computed once, so there is no reason to pull in an FFT.
     * Zero phase means no group-delay distortion of our own on top of the
     * amplitude shape we are trying to model.
     */
    static double mag[GRID];
    for (int k = 0; k < GRID; k++) {
        double f = (double)k * (rate_hz / 2.0) / (GRID - 1);
        mag[k] = pow(10.0, interp_db(f, tilt_db) / 20.0);
    }

    const int half = LINEMODEL_TAPS / 2;
    for (int n = -half; n <= half; n++) {
        double acc = mag[0];
        for (int k = 1; k < GRID - 1; k++)
            acc += 2.0 * mag[k] * cos(2.0 * M_PI * k * n / (double)NFFT);
        acc += mag[GRID-1] * cos(M_PI * n);          /* Nyquist bin, once */
        lm->h[n + half] = acc / NFFT;
    }

    /* Hann window, as chanshim does, to tame the truncation ripple. */
    for (int i = 0; i < LINEMODEL_TAPS; i++)
        lm->h[i] *= 0.5 - 0.5 * cos(2.0 * M_PI * i / (LINEMODEL_TAPS - 1));

    lm->active = 1;
}

void linemodel_process(struct linemodel *lm, int16_t *buf, int n)
{
    if (!lm->active) return;
    for (int i = 0; i < n; i++) {
        lm->hist[lm->pos] = (double)buf[i];
        double acc = 0.0;
        int idx = lm->pos;
        for (int t = 0; t < LINEMODEL_TAPS; t++) {
            acc += lm->h[t] * lm->hist[idx];
            if (--idx < 0) idx = LINEMODEL_TAPS - 1;
        }
        if (++lm->pos >= LINEMODEL_TAPS) lm->pos = 0;
        if (acc >  32767.0) acc =  32767.0;
        if (acc < -32768.0) acc = -32768.0;
        buf[i] = (int16_t)(acc >= 0 ? acc + 0.5 : acc - 0.5);
    }
}

double linemodel_response_db(const struct linemodel *lm, double f_hz)
{
    double re = 0.0, im = 0.0;
    for (int i = 0; i < LINEMODEL_TAPS; i++) {
        double w = 2.0 * M_PI * f_hz * i / lm->rate;
        re += lm->h[i] * cos(w);
        im -= lm->h[i] * sin(w);
    }
    double m = sqrt(re * re + im * im);
    return 20.0 * log10(m > 1e-12 ? m : 1e-12);
}

double linemodel_target_db(double f_hz, double tilt_db)
{
    return interp_db(f_hz, tilt_db);
}
