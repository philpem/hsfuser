/*
 * resample.c - 16 kHz <-> 8 kHz conversion for the D-modem channel.
 *
 * Exactly 2:1, so no fractional delay or phase accumulator is needed; the only
 * thing that matters is the anti-alias/anti-image filter.
 *
 * That filter is not a formality. V.34 at 3429 baud with a 1959 Hz carrier
 * occupies roughly 245-3674 Hz, which does not fit under a 4 kHz Nyquist. Some
 * of the top of the band is going to be lost no matter how good the filter is
 * -- that is a property of any 8 kHz channel, G.711 and SIP included, not a
 * defect of this code. The filter's job is to lose it cleanly, without folding
 * energy back down into the passband where it would look like noise to the
 * equaliser.
 *
 * Design: 127-tap linear-phase windowed sinc, Blackman window, cutoff 3.7 kHz
 * at the 16 kHz rate. Linear phase matters as much as amplitude here: a modem
 * equaliser can correct a tilted passband, but group-delay ripple across the
 * band is much harder for it.
 */
#define _GNU_SOURCE
#include <math.h>
#include <string.h>

#include "resample.h"

#define NTAPS   127
#define CUTOFF  3700.0        /* Hz, at the 16 kHz rate */
#define RATE_HI 16000.0

static double h[NTAPS];
static int    built;

static void build_filter(void)
{
    if (built) return;
    const int M = NTAPS - 1;
    const double fc = CUTOFF / RATE_HI;        /* normalised, cycles/sample */
    double sum = 0.0;

    for (int i = 0; i < NTAPS; i++) {
        double n = i - M / 2.0;
        double sinc = (fabs(n) < 1e-9) ? 2.0 * fc
                                       : sin(2.0 * M_PI * fc * n) / (M_PI * n);
        /* Blackman */
        double w = 0.42 - 0.5 * cos(2.0 * M_PI * i / M)
                        + 0.08 * cos(4.0 * M_PI * i / M);
        h[i] = sinc * w;
        sum += h[i];
    }
    /* Normalise to unity DC gain so levels are preserved end to end. */
    for (int i = 0; i < NTAPS; i++) h[i] /= sum;
    built = 1;
}

void resample_init(struct resampler *r)
{
    build_filter();
    memset(r->hist, 0, sizeof(r->hist));
    r->pos = 0;
}

static double filter_push(struct resampler *r, double x)
{
    r->hist[r->pos] = x;
    double acc = 0.0;
    int idx = r->pos;
    for (int i = 0; i < NTAPS; i++) {
        acc += h[i] * r->hist[idx];
        if (--idx < 0) idx = NTAPS - 1;
    }
    if (++r->pos >= NTAPS) r->pos = 0;
    return acc;
}

static int16_t clamp16(double v)
{
    if (v >  32767.0) return  32767;
    if (v < -32768.0) return -32768;
    return (int16_t)(v >= 0 ? v + 0.5 : v - 0.5);
}

int resample_down(struct resampler *r, const int16_t *in, int n_in, int16_t *out)
{
    /* Filter every input sample, keep every second one. Filtering before
     * discarding is the whole point: decimating first would alias. */
    int n_out = 0;
    for (int i = 0; i < n_in; i++) {
        double y = filter_push(r, (double)in[i]);
        if ((i & 1) == 1)
            out[n_out++] = clamp16(y);
    }
    return n_out;
}

int resample_up(struct resampler *r, const int16_t *in, int n_in, int16_t *out)
{
    /* Zero-stuff then filter. The x2 restores the amplitude lost by inserting
     * zeros -- without it the output sits 6 dB low, which a modem would read
     * as a weak line rather than as a bug. */
    int n_out = 0;
    for (int i = 0; i < n_in; i++) {
        out[n_out++] = clamp16(2.0 * filter_push(r, (double)in[i]));
        out[n_out++] = clamp16(2.0 * filter_push(r, 0.0));
    }
    return n_out;
}

double resample_group_delay_samples(void)
{
    return (NTAPS - 1) / 2.0;     /* linear phase: exactly half the length */
}

int resample_taps(void) { return NTAPS; }

double resample_response(double freq_hz)
{
    /* |H(f)| at the 16 kHz rate, for the self-test. */
    build_filter();
    double re = 0.0, im = 0.0;
    for (int i = 0; i < NTAPS; i++) {
        double w = 2.0 * M_PI * freq_hz * i / RATE_HI;
        re += h[i] * cos(w);
        im -= h[i] * sin(w);
    }
    return sqrt(re * re + im * im);
}
