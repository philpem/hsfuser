/*
 * probe.c - characterise an audio path with signals whose answers we know.
 *
 * See probe.h for why this exists. What follows is how each number is arrived
 * at, and where each one can and cannot be trusted.
 *
 * THE STIMULUS is four sections, run once, in this order:
 *
 *   marker   white noise. A flat spectrum has a one-sample autocorrelation
 *            peak, which is what makes bulk delay measurable to the sample.
 *   codec    a mid-band tone whose envelope sweeps the full dynamic range.
 *            Mid-band because a ramp is DC and a real line blocks DC; sweeping
 *            the envelope because companding segments are chosen by AMPLITUDE,
 *            so the stimulus has to visit all of them.
 *   sweep    stepped sine, 300-3700 Hz, for the frequency response.
 *   clock    a long noise run. Everything about clock offset comes from
 *            watching the correlation peak move across this section, so its
 *            length sets the ppm resolution and nothing else does.
 */
#define _GNU_SOURCE
#include <math.h>
#include <stdio.h>
#include <string.h>

#include "probe.h"
#include "g711.h"

/* The response sweep. 1000 Hz is the reference and must be in the list. */
static const double SWEEP[] = {
    300, 500, 700, 1000, 1300, 1600, 1900, 2200,
    2500, 2800, 3000, 3200, 3400, 3600, 3700
};
#define NSWEEP ((int)(sizeof(SWEEP) / sizeof(SWEEP[0])))
#define REF_HZ 1000.0

void probe_cfg_default(struct probe_cfg *c)
{
    memset(c, 0, sizeof(*c));
    c->marker_s = 0.5;
    c->codec_s  = 2.0;
    c->step_s   = 0.25;
    /*
     * Thirty seconds is not arbitrary. Clock offset is measured as movement of
     * the correlation peak, so the resolution is (peak accuracy) / (elapsed
     * time): at ~0.05 samples of peak accuracy, 30 s at 8 kHz resolves about
     * 0.2 ppm. That is far finer than needed to tell 10 ppm from 700, which is
     * the distinction section 5 says the whole RTP question turns on.
     */
    c->clock_s  = 30.0;
    c->level    = 0.5;
}

/* Section boundaries, derived once so nothing computes them twice. */
struct layout { int marker, codec, sweep, clock, step, total; };

static void lay(const struct probe_cfg *c, struct layout *L)
{
    L->marker = (int)(c->marker_s * PROBE_RATE);
    L->codec  = (int)(c->codec_s  * PROBE_RATE);
    L->step   = (int)(c->step_s   * PROBE_RATE);
    L->sweep  = L->step * NSWEEP;
    L->clock  = (int)(c->clock_s  * PROBE_RATE);
    L->total  = L->marker + L->codec + L->sweep + L->clock;
}

int probe_len(const struct probe_cfg *c)
{
    struct layout L;
    lay(c, &L);
    return L.total;
}

/* Test-local PRNG. Deterministic on purpose: the stimulus is the reference, so
 * it has to be reproducible between the sending and analysing ends. */
static uint32_t rng_state;
static double rnd(void)
{
    rng_state = rng_state * 1103515245u + 12345u;
    return (double)((rng_state >> 8) & 0xFFFFFF) / 16777216.0;
}

static int16_t clip16(double v)
{
    if (v >  32767.0) v =  32767.0;
    if (v < -32768.0) v = -32768.0;
    return (int16_t)(v >= 0 ? v + 0.5 : v - 0.5);
}

void probe_stimulus(const struct probe_cfg *c, int16_t *buf)
{
    struct layout L;
    double amp = c->level * 32767.0;
    int i, k, at = 0;

    lay(c, &L);
    rng_state = 20250817u;

    for (i = 0; i < L.marker; i++)
        buf[at++] = clip16(amp * (2.0 * rnd() - 1.0));

    /*
     * Codec section. A tone at 1013 Hz rather than 1000: 1000 Hz at 8 kHz
     * repeats every 8 samples and so only ever visits eight amplitudes, which
     * would leave most of the quantiser unexercised. An incommensurate
     * frequency precesses and visits the lot.
     *
     * The envelope sweeps down 34 dB but is floored well clear of zero -- loss
     * is detected further down as runs of exact zeros, and a stimulus that goes
     * silent by itself would be indistinguishable from a dropped frame.
     */
    for (i = 0; i < L.codec; i++) {
        double t   = (double)i / (double)L.codec;
        double env = 1.0 - 0.98 * t;
        buf[at++] = clip16(amp * env * sin(2.0 * M_PI * 1013.0 * i / PROBE_RATE));
    }

    /* Response sweep. Phase is continuous within a step; a step boundary is a
     * discontinuity, which is why the analysis discards the first half of each
     * step before measuring. */
    for (k = 0; k < NSWEEP; k++)
        for (i = 0; i < L.step; i++)
            buf[at++] = clip16(amp * sin(2.0 * M_PI * SWEEP[k] * i / PROBE_RATE));

    for (i = 0; i < L.clock; i++)
        buf[at++] = clip16(amp * (2.0 * rnd() - 1.0));
}

/* ------------------------------------------------------------------------
 * Analysis helpers
 * ------------------------------------------------------------------------ */

/*
 * Magnitude at one frequency, by Goertzel. A plain RMS would also count noise
 * and any harmonic distortion the path added; we want the response AT the tone,
 * so the measurement should reject everything that is not it.
 */
static double goertzel(const int16_t *x, int n, double f)
{
    double w = 2.0 * M_PI * f / PROBE_RATE;
    double coeff = 2.0 * cos(w);
    double s0 = 0.0, s1 = 0.0, s2 = 0.0;
    int i;

    for (i = 0; i < n; i++) {
        s0 = x[i] + coeff * s1 - s2;
        s2 = s1;
        s1 = s0;
    }
    return sqrt(s1 * s1 + s2 * s2 - coeff * s1 * s2) * 2.0 / n;
}

/*
 * Fractional lag of `rx` against `ref` over one window, searched around
 * `centre`. Integer peak first, then a parabola through the peak and its two
 * neighbours -- the sub-sample part is the whole point, because a clock offset
 * of a few ppm moves the peak by a fraction of a sample over a whole window
 * and an integer-only answer would report zero.
 */
static double lag_frac(const int16_t *ref, const int16_t *rx, int off, int n,
                       int centre, int span, double *peak_out)
{
    double best = -1e300, cm = 0, c0 = 0, cp = 0;
    int bestlag = centre, L;

    for (L = centre - span; L <= centre + span; L++) {
        double c = 0.0;
        int i;
        if (off - L < 0) continue;
        for (i = 0; i < n; i++)
            c += (double)rx[off + i] * (double)ref[off + i - L];
        if (c > best) { best = c; bestlag = L; }
    }
    if (peak_out) *peak_out = best;

    /* Neighbours of the winner, for the interpolation. */
    {
        int i;
        for (i = 0; i < n; i++) {
            int a = off + i - (bestlag - 1);
            int b = off + i - bestlag;
            int d = off + i - (bestlag + 1);
            if (a >= 0) cm += (double)rx[off + i] * (double)ref[a];
            if (b >= 0) c0 += (double)rx[off + i] * (double)ref[b];
            if (d >= 0) cp += (double)rx[off + i] * (double)ref[d];
        }
    }
    {
        double den = cm - 2.0 * c0 + cp;
        double adj = (den != 0.0) ? 0.5 * (cm - cp) / den : 0.0;
        if (adj >  1.0) adj =  1.0;
        if (adj < -1.0) adj = -1.0;
        return (double)bestlag + adj;
    }
}

/* The 256 values a decoder can emit, for grid membership. */
static int16_t alaw_grid[256], ulaw_grid[256];
static int grids_built;
static void build_grids(void)
{
    int i;
    if (grids_built) return;
    for (i = 0; i < 256; i++) {
        alaw_grid[i] = g711_alaw_decode((uint8_t)i);
        ulaw_grid[i] = g711_ulaw_decode((uint8_t)i);
    }
    grids_built = 1;
}

static int on_grid(const int16_t *g, int16_t v)
{
    int i;
    for (i = 0; i < 256; i++) if (g[i] == v) return 1;
    return 0;
}

int probe_analyse(const struct probe_cfg *c, const int16_t *ref,
                  const int16_t *rx, struct probe_report *r)
{
    struct layout L;
    int i, k;

    lay(c, &L);
    build_grids();
    memset(r, 0, sizeof(*r));
    r->slipping = -1;

    /* ---- bulk delay, from the marker burst -------------------------- */
    {
        int win = L.marker / 2;
        int maxlag = L.marker / 2 - 1;
        double pk = 0;
        if (win > 2000) win = 2000;
        r->delay_samples = lag_frac(ref, rx, L.marker / 2, win,
                                    maxlag / 2, maxlag / 2, &pk);
        if (pk <= 0.0) return -1;          /* nothing recognisable came back */
    }
    {
        int d = (int)(r->delay_samples + 0.5);
        if (d < 0) d = 0;

        /* ---- codec, from where the returned samples actually land ----
         *
         * This is the measurement that works regardless of what else the path
         * did. Whatever filtering, level change or transcoding happened
         * upstream, the LAST thing before the samples reach us is a decoder,
         * so they lie exactly on that decoder's output grid. Membership is
         * therefore decisive, and needs no reference at all -- which is what
         * makes it usable on a line whose behaviour is unknown.
         */
        {
            int start = L.marker + d, n = L.codec - d;
            int na = 0, nu = 0, cnt = 0;
            static uint8_t seen[65536];
            int levels = 0;

            if (n > L.codec) n = L.codec;
            if (n > 0) {
                memset(seen, 0, sizeof(seen));
                for (i = 0; i < n; i++) {
                    int16_t v = rx[start + i];
                    if (on_grid(alaw_grid, v)) na++;
                    if (on_grid(ulaw_grid, v)) nu++;
                    if (!seen[(uint16_t)v]) { seen[(uint16_t)v] = 1; levels++; }
                    cnt++;
                }
                r->alaw_pct = 100.0 * na / cnt;
                r->ulaw_pct = 100.0 * nu / cnt;
                r->levels_used = levels;

                /*
                 * A-law and mu-law share a handful of values, so "on both
                 * grids" is possible for a few samples. Decide on the higher
                 * score, and only call it a codec at all if nearly everything
                 * lands on it -- a linear path scores about 0.4% by chance,
                 * being 256 reachable values out of 65536.
                 */
                if (r->alaw_pct > 95.0 && r->alaw_pct >= r->ulaw_pct) {
                    r->codec = G711_ALAW;
                    r->on_grid_pct = r->alaw_pct;
                } else if (r->ulaw_pct > 95.0) {
                    r->codec = G711_ULAW;
                    r->on_grid_pct = r->ulaw_pct;
                } else {
                    r->codec = G711_NONE;
                    r->on_grid_pct = 100.0 - (r->alaw_pct > r->ulaw_pct
                                              ? r->alaw_pct : r->ulaw_pct);
                }

                /*
                 * Agreement with a SINGLE encode of what we sent. On an
                 * otherwise transparent path this separates one companding
                 * pass from several: a tandem A-law/mu-law/A-law still lands
                 * on the A-law grid, but not on the same points a single pass
                 * would have chosen. It is only meaningful when the response
                 * is flat, because any filtering moves the samples too --
                 * probe_print says so rather than leaving it to be misread.
                 */
                if (r->codec != G711_NONE) {
                    static int16_t pred[PROBE_RATE * 8];
                    int m = n < (int)(sizeof(pred)/sizeof(pred[0])) ? n
                          : (int)(sizeof(pred)/sizeof(pred[0]));
                    int same = 0;
                    memcpy(pred, ref + L.marker, (size_t)m * sizeof(int16_t));
                    g711_roundtrip(pred, m, r->codec);
                    for (i = 0; i < m; i++)
                        if (pred[i] == rx[start + i]) same++;
                    r->single_pass_pct = 100.0 * same / m;
                }
            }
        }

        /* ---- frequency response ---------------------------------------- */
        {
            int base = L.marker + L.codec + d;
            double refmag = 0.0;

            r->nfreq = NSWEEP;
            for (k = 0; k < NSWEEP; k++) {
                /* Second half of each step only: the first half holds the
                 * discontinuity at the step boundary and the path's own
                 * settling, neither of which is the response. */
                int s = base + k * L.step + L.step / 2;
                int n = L.step / 2;
                if (s + n > L.total) { n = L.total - s; }
                r->freq[k] = SWEEP[k];
                r->resp_db[k] = (n > 64) ? goertzel(rx + s, n, SWEEP[k]) : 0.0;
                if (SWEEP[k] == REF_HZ) refmag = r->resp_db[k];
            }
            /* Absolute level from the reference tone, then everything else
             * relative to it -- the shape of the response and the loss through
             * the path are different questions and want separate numbers. */
            {
                double sent = c->level * 32767.0;
                r->level_db = (refmag > 0.0 && sent > 0.0)
                            ? 20.0 * log10(refmag / sent) : -99.0;
                for (k = 0; k < NSWEEP; k++)
                    r->resp_db[k] = (r->resp_db[k] > 0.0 && refmag > 0.0)
                                  ? 20.0 * log10(r->resp_db[k] / refmag) : -99.0;
            }
        }

        /* ---- loss, as frame-length runs of exact zeros ------------------
         *
         * A dropped packet arrives as silence: impair.c zeroes the frame, and
         * d-modem's codecs have PLC disabled precisely so nothing invents
         * audio to fill it (docs/pjsip-backend.md). The stimulus never goes
         * quiet by itself, so a run this long is not ours.
         */
        {
            int run = 0, lost = 0;
            for (i = d; i < L.total; i++) {
                if (rx[i] == 0) {
                    if (++run == PROBE_FRAME) lost++;
                    else if (run > PROBE_FRAME && (run % PROBE_FRAME) == 0) lost++;
                } else run = 0;
            }
            r->lost_frames = lost;
            r->loss_pct = 100.0 * (double)lost /
                          ((double)(L.total - d) / PROBE_FRAME);
        }

        /* ---- clock offset ---------------------------------------------- */
        {
            int base = L.marker + L.codec + L.sweep + d;
            int avail = L.total - base;
            int nwin = PROBE_MAXWIN;
            int win = 2048;
            double sx = 0, sy = 0, sxx = 0, sxy = 0;
            double t[PROBE_MAXWIN], y[PROBE_MAXWIN];
            int centre = (int)(r->delay_samples + 0.5), got = 0;

            if (avail < win * 4) { nwin = 0; }
            while (nwin > 4 && (long)nwin * win > (long)avail) nwin--;

            for (k = 0; k < nwin; k++) {
                int off = base + (int)((double)k * (avail - win) / (nwin - 1));
                double l = lag_frac(ref, rx, off, win, centre, 8, NULL);
                /* Track: with drift the peak walks, so each window searches
                 * around the last answer rather than the original delay. */
                centre = (int)(l + 0.5);
                t[got] = (double)off;
                y[got] = l;
                if (got < PROBE_MAXWIN) r->win_lag[got] = l;
                got++;
            }
            r->nwin = got;

            if (got >= 4) {
                double n = got, slope, icept, sse = 0.0;
                for (k = 0; k < got; k++) {
                    sx += t[k]; sy += y[k];
                    sxx += t[k] * t[k]; sxy += t[k] * y[k];
                }
                slope = (n * sxy - sx * sy) / (n * sxx - sx * sx);
                icept = (sy - slope * sx) / n;

                /*
                 * Sign: a far end whose clock runs FAST delivers our content
                 * sooner as time passes, so the lag DECREASES. Report that as
                 * a positive ppm, matching drift.c's convention where a
                 * positive offset time-compresses the stream.
                 */
                r->ppm = -slope * 1e6;

                for (k = 0; k < got; k++) {
                    double res = y[k] - (icept + slope * t[k]);
                    if (fabs(res) > r->worst_residual)
                        r->worst_residual = fabs(res);
                    sse += res * res;
                    if (k > 0) {
                        double prev = y[k-1] - (icept + slope * t[k-1]);
                        if (fabs(res - prev) > 0.5) r->jumps++;
                    }
                }
                {
                    double sd = sqrt(sse / (n > 2 ? n - 2 : 1));
                    double denom = sqrt(sxx - sx * sx / n);
                    r->ppm_stderr = denom > 0 ? (sd / denom) * 1e6 : 0.0;
                }

                /*
                 * SMOOTH OR SLIPPING, which is the question section 5 says the
                 * whole RTP case turns on. A path that resamples moves the peak
                 * continuously, so residuals from the fitted line stay small.
                 * A path that reconciles by dropping and duplicating samples
                 * holds the lag at an integer and steps it, which is a sawtooth
                 * against the line -- residuals approaching half a sample, with
                 * visible jumps between windows.
                 */
                r->slipping = (r->worst_residual > 0.30 || r->jumps > 0) ? 1 : 0;
            }
        }
    }
    return 0;
}

void probe_print(const struct probe_cfg *c, const struct probe_report *r)
{
    int k;
    const char *name = r->codec == G711_ALAW ? "G.711 A-law"
                     : r->codec == G711_ULAW ? "G.711 mu-law" : "linear (none)";

    printf("\nline characterisation\n=====================\n");

    printf("\ncodec\n");
    printf("  detected            %s\n", name);
    printf("  samples on grid     %.2f%% A-law, %.2f%% mu-law\n",
           r->alaw_pct, r->ulaw_pct);
    printf("  distinct levels     %d\n", r->levels_used);
    if (r->codec != G711_NONE) {
        printf("  matches ONE pass    %.1f%%%s\n", r->single_pass_pct,
               r->single_pass_pct < 90.0
               ? "   <-- more than one companding pass, IF the response is flat"
               : "");
    }

    printf("\nresponse (dB, relative to %.0f Hz)\n", REF_HZ);
    for (k = 0; k < r->nfreq; k++)
        printf("  %6.0f Hz   %+7.2f\n", r->freq[k], r->resp_db[k]);
    printf("  level at %.0f Hz    %+.2f dB against what was sent\n",
           REF_HZ, r->level_db);

    printf("\ntransport\n");
    printf("  delay               %.1f samples (%.1f ms)\n",
           r->delay_samples, r->delay_samples * 1000.0 / PROBE_RATE);
    printf("  lost frames         %d (%.2f%%)\n", r->lost_frames, r->loss_pct);

    printf("\nclock\n");
    if (r->nwin < 4) {
        printf("  not measured (need a longer run than %.1f s)\n", c->clock_s);
    } else {
        printf("  offset              %+.2f ppm (+/- %.2f), over %.0f s\n",
               r->ppm, r->ppm_stderr, c->clock_s);
        printf("  worst residual      %.3f samples, %d jump(s)\n",
               r->worst_residual, r->jumps);
        printf("  regime              %s\n", r->slipping
               ? "SLIPPING -- whole-sample steps; V.34 will not survive this"
               : "smooth -- resampled continuously, which V.34 tracks");
    }
    printf("\n");
}
