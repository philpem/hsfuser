/*
 * chirp.c - swept-sine echo measurement. See chirp.h for why this exists.
 */
#define _GNU_SOURCE
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "chirp.h"

void chirp_cfg_default(struct chirp_cfg *c)
{
    /*
     * 250 ms of sweep gives ~29 dB of processing gain over 3.1 kHz, and 16
     * repetitions add 12 dB more. That is chosen against the job: the far end
     * during V.34 transmits at a comparable level, so the echo has to be pulled
     * out from under an interferer of roughly its own power, and a 25 dB echo
     * needs the best part of 40 dB to be read cleanly.
     *
     * The 150 ms gap is not padding. It is the window the response tail lands
     * in, and without it the tail of one sweep's echo arrives during the next
     * sweep and is deconvolved as part of ITS direct path -- which reads as a
     * spurious echo at a delay of exactly one period.
     */
    c->sweep_s = 0.25;
    c->gap_s   = 0.15;
    c->reps    = 16;
    c->level   = 0.4;
}

long chirp_period(const struct chirp_cfg *c)
{
    return (long)((c->sweep_s + c->gap_s) * CHIRP_RATE + 0.5);
}

long chirp_len(const struct chirp_cfg *c)
{
    return chirp_period(c) * c->reps;
}

static int16_t clip16(double v)
{
    if (v >  32767.0) return  32767;
    if (v < -32768.0) return -32768;
    return (int16_t)(v >= 0 ? v + 0.5 : v - 0.5);
}

/*
 * One exponential sweep into `s`, length nsw.
 *
 * phase(t) = 2*pi*f0*T/ln(f1/f0) * (exp(t/T * ln(f1/f0)) - 1)
 *
 * A short raised-cosine fade at each end. Without it the sweep starts and stops
 * on a discontinuity, which is broadband and lands in the deconvolution as a
 * pedestal around zero delay -- indistinguishable from a very short echo, which
 * is precisely the region a near-end hybrid occupies.
 */
static void one_sweep(const struct chirp_cfg *c, double *s, long nsw)
{
    double T = (double)nsw / CHIRP_RATE;
    double K = log(CHIRP_F1 / CHIRP_F0);
    double A = 2.0 * M_PI * CHIRP_F0 * T / K;
    long i, fade = (long)(0.005 * CHIRP_RATE);   /* 5 ms */

    if (fade < 1) fade = 1;
    for (i = 0; i < nsw; i++) {
        double t = (double)i / CHIRP_RATE;
        double ph = A * (exp(t / T * K) - 1.0);
        double w = 1.0;
        if (i < fade)          w = 0.5 - 0.5 * cos(M_PI * (double)i / fade);
        if (i > nsw - fade - 1) w = 0.5 - 0.5 * cos(M_PI * (double)(nsw - 1 - i) / fade);
        s[i] = w * sin(ph);
    }
}

void chirp_stimulus(const struct chirp_cfg *c, int16_t *buf)
{
    long nsw = (long)(c->sweep_s * CHIRP_RATE + 0.5);
    long per = chirp_period(c);
    double *s = malloc((size_t)nsw * sizeof(double));
    long i, k;

    if (!s) return;
    one_sweep(c, s, nsw);
    memset(buf, 0, (size_t)chirp_len(c) * sizeof(int16_t));
    for (k = 0; k < c->reps; k++)
        for (i = 0; i < nsw; i++)
            buf[k * per + i] = clip16(32767.0 * c->level * s[i]);
    free(s);
}

/*
 * The inverse filter for an exponential sweep: the sweep reversed in time, with
 * an amplitude ramp that compensates its 1/f energy density (the log sweep
 * spends longer at low frequencies, so without this the recovered response is
 * tilted). Convolving the received signal with this collapses the sweep to an
 * impulse.
 */
static void inverse_filter(const struct chirp_cfg *c, double *inv, long nsw)
{
    double K = log(CHIRP_F1 / CHIRP_F0);
    long i;

    one_sweep(c, inv, nsw);
    /* Reverse in place, applying exp(-t/T*K) as an amplitude correction. */
    for (i = 0; i < nsw / 2; i++) {
        double a = inv[i], b = inv[nsw - 1 - i];
        inv[i] = b; inv[nsw - 1 - i] = a;
    }
    for (i = 0; i < nsw; i++) {
        double t = (double)i / (double)nsw;
        inv[i] *= exp(-t * K);        /* reversed sweep: low f is now at the end */
    }
}

int chirp_fit(const struct chirp_cfg *c, const int16_t *rx, long n,
              int ntaps, struct chirp_report *r)
{
    long nsw = (long)(c->sweep_s * CHIRP_RATE + 0.5);
    long per = chirp_period(c);
    long gap = per - nsw;
    double *inv, *acc, norm = 0.0, peak = 0.0, e = 0.0;
    long i, k, t;
    int rep_used = 0;

    memset(r, 0, sizeof(*r));
    if (ntaps > CHIRP_MAXTAP) ntaps = CHIRP_MAXTAP;
    if (ntaps > gap) ntaps = (int)gap;      /* the tail must fit in the gap */
    if (ntaps < 8 || n < per) return -1;

    inv = malloc((size_t)nsw * sizeof(double));
    acc = calloc((size_t)ntaps, sizeof(double));
    if (!inv || !acc) { free(inv); free(acc); return -1; }
    inverse_filter(c, inv, nsw);

    /*
     * Normalisation, computed by running the SAME deconvolution over a
     * synthetic unit-gain path.
     *
     * The obvious thing -- take the analytic peak of inv convolved with the
     * sweep -- was wrong by a consistent 1.2 dB, because that peak falls
     * between samples and the fit below reads it on the sample grid. Any such
     * mismatch turns straight into a scale error on every ERL this reports.
     * Deriving the constant through the identical code path cancels it by
     * construction rather than by correction factor.
     */
    {
        double *s1 = malloc((size_t)nsw * sizeof(double));
        if (s1) {
            one_sweep(c, s1, nsw);
            for (t = 0; t < ntaps; t++) {
                double y = 0.0;
                for (i = 0; i < nsw; i++) {
                    long j = nsw - 1 + t - i;
                    if (j < 0) break;
                    if (j < nsw) y += inv[i] * s1[j];
                }
                if (fabs(y) > norm) norm = fabs(y);
            }
            free(s1);
        }
    }
    if (norm <= 0.0) norm = 1.0;

    /*
     * Deconvolve each repetition and average. Averaging is where the last 12 dB
     * comes from: the echo is identical every period and the far end's signal
     * is not, so the wanted part adds coherently and the interference does not.
     */
    for (k = 0; k < c->reps; k++) {
        long base = k * per;
        if (base + per > n) break;
        for (t = 0; t < ntaps; t++) {
            double y = 0.0;
            /* Response at delay t appears at (base + nsw - 1 + t) once the
             * inverse filter has collapsed the sweep. */
            long at = base + nsw - 1 + t;
            if (at >= n) break;
            for (i = 0; i < nsw; i++) {
                long j = at - i;
                if (j < base) break;
                y += inv[i] * (double)rx[j];
            }
            acc[t] += y;
        }
        rep_used++;
    }
    if (!rep_used) { free(inv); free(acc); return -1; }

    /*
     * Scale to a gain relative to our own transmit: divide by the repetitions,
     * by the peak of the inverse against the sweep, and by the stimulus
     * amplitude in counts.
     */
    {
        double sc = 1.0 / ((double)rep_used * norm * 32767.0 * c->level);
        for (t = 0; t < ntaps; t++) {
            r->h[t] = acc[t] * sc;
            if (fabs(r->h[t]) > peak) { peak = fabs(r->h[t]); r->delay_ms = t * 1000.0 / CHIRP_RATE; }
        }
    }

    /*
     * TWO return-loss numbers, because they answer different questions and
     * conflating them is how this reads 1.2 dB wrong.
     *
     * erl_db is from the strongest tap. That is what round-trips exactly:
     * plant CHAN_ECHO_DB=20 and this reports 20.0, verified in t_chirp. It is
     * the right number for a compact reflection and the one to dial back in.
     *
     * erl_energy_db is the energy of the whole fitted response. For a real
     * hybrid spread over several ms that is the honest figure. But for a single
     * clean reflection it reads ~1.2 dB stronger, and the reason is the PROBE
     * rather than the path: a 300-3400 Hz sweep cannot represent a perfect
     * impulse, so the recovery is the true response smeared by the band limit,
     * with shoulders about 18 dB down on either side. Measured, not assumed --
     * a planted single tap of 0.1000 comes back as 0.1000 flanked by 0.0122.
     */
    {
        double etot = 0.0;
        for (t = 0; t < ntaps; t++) etot += r->h[t] * r->h[t];
        e = peak * peak;
        r->erl_energy_db = etot > 0.0 ? -10.0 * log10(etot) : 99.0;
    }
    r->ntap = ntaps;
    r->erl_db  = e > 0.0 ? -10.0 * log10(e) : 99.0;
    r->peak_db = peak > 0.0 ? 20.0 * log10(peak) : -99.0;

    /*
     * Noise floor from the last quarter of the window, which is past any
     * plausible hybrid. A peak that does not clear it is not a measurement, and
     * saying so is the difference between "no echo" and "we could not see one".
     */
    {
        double s2 = 0.0; long m = 0;
        for (t = ntaps * 3 / 4; t < ntaps; t++) { s2 += r->h[t] * r->h[t]; m++; }
        r->noise_db = (m && s2 > 0.0) ? 10.0 * log10(s2 / m) : -99.0;
        r->credible = (r->peak_db - 0.5 * r->noise_db) > 6.0 ? 1 : 0;
        /* peak_db is 20log10 of an amplitude, noise_db is 10log10 of a mean
         * square; halving the latter puts both on an amplitude scale. */
    }

    /* Distinct reflections: a near hybrid and a far one are separate peaks. */
    for (t = 1; t < ntaps - 1 && r->npeak < 4; t++) {
        double a = fabs(r->h[t]);
        if (a < peak * 0.25) continue;
        if (a < fabs(r->h[t-1]) || a < fabs(r->h[t+1])) continue;
        if (r->npeak && (t - (long)(r->peak_ms[r->npeak-1] * CHIRP_RATE / 1000.0)) < 8)
            continue;
        r->peak_ms[r->npeak]   = t * 1000.0 / CHIRP_RATE;
        r->peak_db_n[r->npeak] = 20.0 * log10(a);
        r->npeak++;
    }

    free(inv); free(acc);
    return 0;
}

void chirp_print(const struct chirp_cfg *c, const struct chirp_report *r)
{
    int k;

    printf("\nchirp echo measurement\n");
    printf("  %d x %.0f ms sweep %.0f-%.0f Hz, %.0f ms gap, level %.2f\n",
           c->reps, c->sweep_s * 1000.0, CHIRP_F0, CHIRP_F1,
           c->gap_s * 1000.0, c->level);
    printf("  response fitted over %d taps (%.0f ms)\n",
           r->ntap, r->ntap * 1000.0 / CHIRP_RATE);
    if (!r->credible) {
        printf("  NO CREDIBLE ECHO: strongest tap %.1f dB, residual floor "
               "%.1f dB -- not enough margin to call it a measurement\n",
               r->peak_db, 0.5 * r->noise_db);
        return;
    }
    printf("  strongest path : %.2f ms, %.1f dB down\n",
           r->delay_ms, -r->peak_db);
    printf("  return loss    : %.1f dB (peak), %.1f dB (whole response)\n",
           r->erl_db, r->erl_energy_db);
    printf("  residual floor : %.1f dB\n", 0.5 * r->noise_db);
    for (k = 0; k < r->npeak; k++)
        printf("    path %d: %6.2f ms  %5.1f dB down\n",
               k + 1, r->peak_ms[k], -r->peak_db_n[k]);
    printf("  to reproduce: CHAN_ECHO_MS=%.1f CHAN_ECHO_DB=%.0f\n",
           r->delay_ms, r->erl_db);
}
