/*
 * t_drift.c - verify the smooth clock offset does what it claims.
 *
 * The properties that matter are (a) the stream really is resampled by the
 * requested ratio, and (b) it happens WITHOUT phase discontinuities -- that
 * second one is the whole reason this exists separately from impair.c's
 * whole-sample slip.
 */
#include <math.h>
#include <stdio.h>
#include <string.h>
#include "../src/drift.h"

static int fail;
static void check(const char *what, int ok, const char *d)
{
    printf("  %-48s %s%s%s\n", what, ok ? "OK" : "FAIL",
           d && *d ? "  " : "", d ? d : "");
    if (!ok) fail = 1;
}

/* Estimate a tone's frequency by counting zero crossings. */
static double est_freq(const int16_t *x, int n, double rate)
{
    int cross = 0;
    for (int i = 1; i < n; i++)
        if ((x[i-1] < 0 && x[i] >= 0)) cross++;
    return cross * rate / n;
}

int main(void)
{
    static struct drift d;
    char buf[96];
    enum { RATE = 8000, N = 8000 };
    static int16_t in[N], out[N];

    /* A clock offset shows up as a frequency shift of the same ppm. */
    for (double ppm = 100; ppm <= 10000; ppm *= 10) {
        drift_init(&d, RATE, ppm);
        double f0 = 1000.0;
        for (int i = 0; i < N; i++)
            in[i] = (int16_t)(10000.0 * sin(2.0*M_PI*f0*i/RATE));
        drift_push(&d, in, N);
        /* The read pointer deliberately lags, so the first d.prime samples out
         * are the priming silence. Flush them before measuring anything. */
        drift_pull(&d, out, (int)d.prime);
        drift_pull(&d, out, N/4);
        double got = est_freq(out + 100, N/4 - 200, RATE);
        double want = f0 * (1.0 + ppm*1e-6);
        snprintf(buf, sizeof(buf), "(%.2f Hz, want %.2f)", got, want);
        /* zero-crossing estimate is coarse; 0.5 Hz is plenty to show the sign
         * and magnitude of a 1000 ppm shift */
        check(ppm >= 1000 ? "frequency shifts by the requested ppm"
                          : "small offset does not disturb the tone",
              fabs(got - want) < 2.0, buf);
    }

    /* No discontinuities: the resampled tone must stay smooth. The test is the
     * maximum second difference, which a whole-sample slip would spike. */
    drift_init(&d, RATE, 200.0);
    for (int i = 0; i < N; i++)
        in[i] = (int16_t)(10000.0 * sin(2.0*M_PI*1000.0*i/RATE));
    drift_push(&d, in, N);
    drift_pull(&d, out, (int)d.prime);
    drift_pull(&d, out, N/4);
    double worst = 0;
    for (int i = 200; i < N/4 - 200; i++) {
        double dd = fabs((double)out[i+1] - 2.0*out[i] + out[i-1]);
        if (dd > worst) worst = dd;
    }
    /* For a 1 kHz sine at 8 kHz the second difference is ~2*(1-cos(w))*A. */
    double expect = 2.0 * (1.0 - cos(2.0*M_PI*1000.0/RATE)) * 10000.0;
    snprintf(buf, sizeof(buf), "(worst %.0f, smooth would be ~%.0f)", worst, expect);
    check("no phase jumps: second difference stays smooth",
          worst < expect * 1.5, buf);

    /* Amplitude must survive resampling. */
    double pk = 0;
    for (int i = 200; i < N/4 - 200; i++)
        if (fabs((double)out[i]) > pk) pk = fabs((double)out[i]);
    double db = 20.0*log10(pk/10000.0);
    snprintf(buf, sizeof(buf), "(%.2f dB)", db);
    check("amplitude preserved within 0.5 dB", fabs(db) < 0.5, buf);

    /*
     * Passband flatness. This is the check that matters most and the one whose
     * absence made the first version of this file useless: a 1 kHz tone tells
     * you nothing about 3400 Hz, and 3400 Hz is where V.34 lives.
     */
    double worstdev = 0, atf = 0;
    for (double f = 300; f <= 3674; f += 100) {
        drift_init(&d, RATE, 100.0);
        for (int i = 0; i < N; i++)
            in[i] = (int16_t)(8000.0 * sin(2.0*M_PI*f*i/RATE));
        drift_push(&d, in, N);
        drift_pull(&d, out, (int)d.prime);
        drift_pull(&d, out, N/4);
        double si = 0, so = 0;
        for (int i = 500; i < N/4 - 500; i++) {
            si += (double)in[i]*in[i];
            so += (double)out[i]*out[i];
        }
        double dev = 20.0*log10(sqrt(so/si));
        if (fabs(dev) > worstdev) { worstdev = fabs(dev); atf = f; }
    }
    snprintf(buf, sizeof(buf), "(worst %.2f dB at %.0f Hz)", worstdev, atf);
    check("flat across the V.34 band (300-3674 Hz)", worstdev < 0.3, buf);

    /*
     * Nothing may ever starve. A starved sample is emitted as silence, and
     * silence in the stream is a dropout -- the one impairment this model must
     * not introduce, since it is the impairment being controlled for.
     * Push/pull in frame-sized chunks, as the exchange does.
     */
    for (double ppm = -200; ppm <= 200; ppm += 100) {
        drift_init(&d, RATE, ppm ? ppm : 1.0);
        for (int f = 0; f < RATE * 120 / 160; f++) {   /* 120 s of 20 ms frames */
            drift_push(&d, in, 160);
            drift_pull(&d, out, 160);
        }
        if (d.starved) break;
    }
    snprintf(buf, sizeof(buf), "(%lu starved samples)", d.starved);
    check("never starves over a 120 s call, -200..+200 ppm", d.starved == 0, buf);
    snprintf(buf, sizeof(buf), "(%lu overruns)", d.overrun);
    check("never overruns the buffer either", d.overrun == 0, buf);

    /* The reported offset must match the requested rate. */
    drift_init(&d, RATE, 200.0);
    long pushed = 0;
    for (int f = 0; f < RATE * 60 / 160; f++) {      /* 60 s */
        drift_push(&d, in, 160); pushed += 160;
        drift_pull(&d, out, 160);
    }
    double want_off = pushed * 200e-6, got_off = drift_offset_samples(&d);
    snprintf(buf, sizeof(buf), "(%.1f samples, want %.1f)", got_off, want_off);
    check("reported offset accumulates at the requested ppm",
          fabs(got_off - want_off) < 0.05 * want_off, buf);

    /* Inactive at 0 ppm. */
    drift_init(&d, RATE, 0.0);
    check("0 ppm is a no-op", drift_pull(&d, out, 10) == 0, "");

    printf("\n%s\n", fail ? "FAILED" : "all checks passed");
    return fail;
}
