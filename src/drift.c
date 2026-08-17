/*
 * drift.c - a SMOOTH clock offset between two endpoints.
 *
 * impair.c already models drift, but as whole-sample inserts and deletes: when
 * the accumulator crosses one sample, the delay line steps. That is a phase
 * discontinuity each time, which is what a jitter buffer does when it runs dry
 * -- and measurement showed a single one of those during V.34 negotiation is
 * enough to break it.
 *
 * A real clock offset is not that. Two modems on a PSTN call have their own
 * cheap crystals and differ by tens of ppm, and V.34 works anyway, because
 * each receiver recovers the far end's symbol clock from the signal itself and
 * tracks it continuously. Nothing ever jumps.
 *
 * So this models the offset the way the physics does: resample the stream at
 * (1 + ppm/1e6) with a fractional-delay interpolator, so the sampling instants
 * slide smoothly rather than stepping. The distinction is the whole question
 * for RTP -- a transport that reconciles clocks by dropping and duplicating
 * samples behaves like impair.c's model, and one that resamples properly
 * behaves like this one.
 *
 * Interpolator: 48-tap Kaiser-windowed sinc with 256 fractional phases,
 * precomputed. Cubic would be cheaper but its stopband is poor, and any
 * interpolation error lands as distortion inside the very band the modem is
 * trying to equalise.
 *
 * The passband flatness here is the whole ballgame, and it is easy to get
 * wrong. An earlier 16-tap version cut off at 0.92 of Nyquist, which put -3.2
 * dB at 3400 Hz and -5.8 dB at 3600 Hz -- straight across V.34's upper band,
 * since 33600 occupies 244-3674 Hz. Measuring "drift" with that in circuit
 * measured six dB of accidental tilt instead, and V.34 duly collapsed. The
 * conclusion drawn would have been the opposite of the truth.
 *
 * A resampling ratio of 1 + 1e-4 needs NO anti-image margin, so the cutoff
 * belongs at Nyquist and the taps go into flatness: worst-case deviation is
 * 0.025 dB to 3674 Hz over all fractional phases, verified in t_drift.c.
 */
#define _GNU_SOURCE
#include <math.h>
#include <string.h>

#include "drift.h"

static double sinc(double x)
{
    if (fabs(x) < 1e-9) return 1.0;
    return sin(M_PI * x) / (M_PI * x);
}

static double tbl[DRIFT_PHASES + 1][DRIFT_TAPS];
static int    tbl_built;

/* Modified Bessel function of the first kind, order 0, for the Kaiser window. */
static double bessel_i0(double x)
{
    double sum = 1.0, term = 1.0;
    for (int k = 1; k < 40; k++) {
        term *= (x / 2.0) / k;
        sum  += term * term;
    }
    return sum;
}

static void build_table(void)
{
    if (tbl_built) return;
    for (int p = 0; p <= DRIFT_PHASES; p++) {
        double frac = (double)p / DRIFT_PHASES;
        double sum = 0.0;
        for (int t = 0; t < DRIFT_TAPS; t++) {
            /* Tap t sits at offset (t - centre) - frac from the output instant. */
            double x = (double)t - (DRIFT_TAPS / 2 - 1) - frac;
            /* Kaiser-windowed sinc at full Nyquist cutoff -- see the note at
             * the top on why the cutoff must NOT be pulled in. */
            double r = 2.0 * t / (DRIFT_TAPS - 1) - 1.0;
            double w = bessel_i0(DRIFT_BETA * sqrt(1.0 - r * r)) / bessel_i0(DRIFT_BETA);
            tbl[p][t] = sinc(x) * w;
            sum += tbl[p][t];
        }
        /* Unity DC gain per phase, so the level does not wobble with fraction. */
        for (int t = 0; t < DRIFT_TAPS; t++) tbl[p][t] /= sum;
    }
    tbl_built = 1;
}

/* The part both initialisers share; `lag` is the priming silence, in samples. */
static void drift_setup(struct drift *d, int rate_hz, double ppm,
                        unsigned long lag)
{
    build_table();
    memset(d, 0, sizeof(*d));
    d->rate = rate_hz;
    d->ppm  = ppm;
    d->step = 1.0 + ppm * 1e-6;
    d->active = (ppm != 0.0);
    if (lag > DRIFT_BUF / 2) lag = DRIFT_BUF / 2;
    d->wr = lag;
    d->rd = 0.0;
    d->prime = lag;
    for (unsigned long i = 0; i < lag; i++) d->buf[i] = 0.0;
}

void drift_init_lag(struct drift *d, int rate_hz, double ppm, unsigned long lag)
{
    /* Below two taps' worth the interpolator has no lookahead at all and every
     * pull would starve; that is a caller error, not a tuning choice. */
    if (lag < DRIFT_TAPS * 2) lag = DRIFT_TAPS * 2;
    drift_setup(d, rate_hz, ppm, lag);
}

void drift_set_ppm(struct drift *d, double ppm)
{
    d->ppm  = ppm;
    d->step = 1.0 + ppm * 1e-6;
    d->active = 1;
}

double drift_buffered(const struct drift *d)
{
    return (double)d->wr - d->rd;
}

void drift_init(struct drift *d, int rate_hz, double ppm)
{
    /*
     * The read pointer must LAG the write pointer, by enough for two things.
     *
     * First, DRIFT_TAPS of lookahead: the interpolator reads taps ahead of
     * base, and each call pulls exactly as many samples as it pushed. Starting
     * rd level with wr therefore starves the last DRIFT_TAPS samples of every
     * single frame and emits them as silence -- 48 zeros in every 160, which
     * is a devastating impairment that has nothing to do with clock offset.
     * (This was a real bug here, and it made V.34 fail at every offset.)
     *
     * Second, headroom for the drift itself: a positive offset consumes input
     * faster than it arrives, closing the gap at ppm/1e6 samples per sample.
     * Cover DRIFT_HORIZON_S seconds of call so a long run cannot creep into
     * starvation partway through and quietly turn into a dropout test.
     *
     * The cost is latency, since the buffer starts as silence.
     * The lag is sized for DRIFT_MAXPPM whatever the actual offset, so that it
     * is a CONSTANT across a sweep. Scaling it with ppm would vary latency and
     * offset together, and any threshold found could then be either one.
     * 212 ms for every run, and pure delay is known harmless to 256 ms.
     */
    unsigned long lag = DRIFT_TAPS * 2
                      + (unsigned long)(DRIFT_MAXPPM * 1e-6 * rate_hz * DRIFT_HORIZON_S);
    drift_setup(d, rate_hz, ppm, lag);
}

void drift_push(struct drift *d, const int16_t *in, int n)
{
    /*
     * A negative offset consumes input slower than it arrives, so the gap
     * grows and can in principle lap the buffer, overwriting samples the
     * interpolator has not read. Sized not to within DRIFT_HORIZON_S, but
     * counted so a run that exceeds it says so instead of quietly corrupting.
     */
    if ((double)d->wr - d->rd > DRIFT_BUF - DRIFT_TAPS - n) d->overrun++;

    for (int i = 0; i < n; i++) {
        d->buf[d->wr % DRIFT_BUF] = (double)in[i];
        d->wr++;
    }
}

int drift_pull(struct drift *d, int16_t *out, int n)
{
    if (!d->active) return 0;

    for (int i = 0; i < n; i++) {
        long base = (long)d->rd;
        double frac = d->rd - (double)base;

        /*
         * Should never fire: drift_init() sizes the lag to cover both the
         * lookahead and DRIFT_HORIZON_S of offset. Counted rather than ignored
         * because silence here masquerades as a channel impairment, and
         * t_drift.c asserts the count stays zero.
         */
        if (base + DRIFT_TAPS >= (long)d->wr) {
            d->starved++;
            out[i] = 0;
            continue;
        }

        int p = (int)(frac * DRIFT_PHASES + 0.5);
        const double *h = tbl[p];
        double acc = 0.0;
        for (int t = 0; t < DRIFT_TAPS; t++)
            acc += h[t] * d->buf[(base + t) % DRIFT_BUF];

        if (acc >  32767.0) acc =  32767.0;
        if (acc < -32768.0) acc = -32768.0;
        out[i] = (int16_t)(acc >= 0 ? acc + 0.5 : acc - 0.5);

        d->rd += d->step;
    }
    return 1;
}

double drift_offset_samples(const struct drift *d)
{
    /*
     * How far the resampled stream has slid against the input, in samples.
     * (wr - prime) is the count pushed; rd is where reading has reached in
     * that same timeline. Positive means the offset has run the output ahead.
     */
    return d->rd - (double)(d->wr - d->prime);
}
