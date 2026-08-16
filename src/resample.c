/*
 * resample.c - 16 kHz <-> 8 kHz conversion modelling an exchange line card.
 *
 * Exactly 2:1, so the filter is the whole design.
 *
 * What the filter has to be is set by V.34, not by convenience. 33600 bps uses
 * 3429 baud on a 1959 Hz carrier, which occupies 244.5 to 3673.5 Hz. A real
 * telephone exchange passes that and stops before the 4 kHz Nyquist of its
 * 8 ksps codec -- which is precisely why 33.6k works over an ordinary PSTN
 * connection. So the transition band is genuinely narrow: flat to ~3700 Hz,
 * stopped by ~4000 Hz. 300 Hz of transition at a 16 kHz rate.
 *
 * An earlier attempt used a 127-tap Blackman-windowed sinc at 3.7 kHz cutoff.
 * That is -1.95 dB at 3600 Hz and worse above, i.e. it attenuates the top of
 * the constellation the modem has just negotiated. The modem still reports
 * CONNECT 33600 but delivers about half of it, because the symbol errors turn
 * into V.42 retransmissions. Widening the window is not optional detail; it is
 * the difference between a channel that carries 33.6k and one that claims to.
 *
 * Kaiser window, because it lets stopband attenuation and transition width be
 * specified rather than discovered. Length follows from them:
 *
 *     N ~= (A - 8) / (2.285 * dw)      dw = 2*pi*df/fs
 *
 * At A = 80 dB and df = 300 Hz that is about 270 taps; we use 301. That is
 * ~4.8 M multiply-accumulates per second at 16 kHz, which is nothing.
 *
 * Linear phase throughout: a modem equaliser copes with a tilted passband far
 * better than with group-delay ripple across it.
 */
#define _GNU_SOURCE
#include <math.h>
#include <stdlib.h>
#include <string.h>

#include "resample.h"

/* Defaults; overridable so alternatives can be compared rather than argued. */
static int    ntaps    = 301;
static double f_pass   = 3700.0;   /* Hz, flat to here            */
static double f_stop   = 4050.0;   /* Hz, rejected from here      */
static double stop_db  = 80.0;
static const double RATE_HI = 16000.0;

static double h[RESAMPLE_MAXTAPS];
static int    built;

/* Modified Bessel function of the first kind, order 0. */
static double bessel_i0(double x)
{
    double sum = 1.0, term = 1.0;
    for (int k = 1; k < 60; k++) {
        term *= (x / (2.0 * k)) * (x / (2.0 * k));
        sum += term;
        if (term < 1e-16 * sum) break;
    }
    return sum;
}

static void build_filter(void)
{
    if (built) return;

    /* Kaiser beta from the desired stopband attenuation (Kaiser's formula). */
    double beta;
    if (stop_db > 50.0)      beta = 0.1102 * (stop_db - 8.7);
    else if (stop_db > 21.0) beta = 0.5842 * pow(stop_db - 21.0, 0.4)
                                  + 0.07886 * (stop_db - 21.0);
    else                     beta = 0.0;

    /* Cutoff sits in the middle of the transition band. */
    const double fc = 0.5 * (f_pass + f_stop) / RATE_HI;
    const int    M  = ntaps - 1;
    const double i0b = bessel_i0(beta);
    double sum = 0.0;

    for (int i = 0; i < ntaps; i++) {
        double n = i - M / 2.0;
        double sinc = (fabs(n) < 1e-9) ? 2.0 * fc
                                       : sin(2.0 * M_PI * fc * n) / (M_PI * n);
        double r = 2.0 * i / (double)M - 1.0;          /* -1 .. +1 */
        double w = bessel_i0(beta * sqrt(1.0 - r * r)) / i0b;
        h[i] = sinc * w;
        sum += h[i];
    }
    for (int i = 0; i < ntaps; i++) h[i] /= sum;       /* unity DC gain */
    built = 1;
}

void resample_configure(int taps, double pass_hz, double stop_hz, double atten_db)
{
    if (taps > RESAMPLE_MAXTAPS) taps = RESAMPLE_MAXTAPS;
    if (taps > 0)      ntaps   = (taps | 1);           /* odd: exact linear phase */
    if (pass_hz > 0)   f_pass  = pass_hz;
    if (stop_hz > 0)   f_stop  = stop_hz;
    if (atten_db > 0)  stop_db = atten_db;
    built = 0;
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
    for (int i = 0; i < ntaps; i++) {
        acc += h[i] * r->hist[idx];
        if (--idx < 0) idx = ntaps - 1;
    }
    if (++r->pos >= ntaps) r->pos = 0;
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
    int n_out = 0;
    for (int i = 0; i < n_in; i++) {
        double y = filter_push(r, (double)in[i]);
        if ((i & 1) == 1) out[n_out++] = clamp16(y);
    }
    return n_out;
}

int resample_up(struct resampler *r, const int16_t *in, int n_in, int16_t *out)
{
    /* Zero-stuff then filter; the x2 restores the 6 dB lost to the zeros. */
    int n_out = 0;
    for (int i = 0; i < n_in; i++) {
        out[n_out++] = clamp16(2.0 * filter_push(r, (double)in[i]));
        out[n_out++] = clamp16(2.0 * filter_push(r, 0.0));
    }
    return n_out;
}

double resample_group_delay_samples(void) { return (ntaps - 1) / 2.0; }
int    resample_taps(void)                { build_filter(); return ntaps; }

double resample_response(double freq_hz)
{
    build_filter();
    double re = 0.0, im = 0.0;
    for (int i = 0; i < ntaps; i++) {
        double w = 2.0 * M_PI * freq_hz * i / RATE_HI;
        re += h[i] * cos(w);
        im -= h[i] * sin(w);
    }
    return sqrt(re * re + im * im);
}
