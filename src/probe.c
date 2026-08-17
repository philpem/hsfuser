/*
 * probe.c - characterise an audio path with signals whose answers we know.
 *
 * See probe.h for why this exists. What follows is how each number is arrived
 * at, and where each one can and cannot be trusted.
 *
 * THE STIMULUS is one pass through seven sections, because a trunk call may not
 * be repeatable and everything worth having has to come out of a single run:
 *
 *   marker   white noise. A flat spectrum has a one-sample autocorrelation
 *            peak, which is what makes bulk delay measurable to the sample.
 *   echo     a burst, then quiet. Anything correlated with the burst arriving
 *            during the quiet is our own signal coming back.
 *   codec    a mid-band tone whose envelope sweeps the dynamic range. Mid-band
 *            because a ramp is DC and a real line blocks DC; sweeping the
 *            envelope because companding segments are chosen by AMPLITUDE, so
 *            the stimulus has to visit all of them.
 *   sweep    stepped sine, 300-3700 Hz, for the frequency response.
 *   levels   the same tone at stepped transmit levels, to catch carrier AGC.
 *   vad      digital silence, to catch carrier-side silence suppression.
 *   clock    a long noise run. Clock offset, jitter, loss structure and
 *            reordering all come from here, so its length sets the resolution
 *            of all of them.
 */
#define _GNU_SOURCE
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "probe.h"
#include "g711.h"

static const double SWEEP[] = {
    300, 500, 700, 1000, 1300, 1600, 1900, 2200,
    2500, 2800, 3000, 3200, 3400, 3600, 3700
};
#define NSWEEP ((int)(sizeof(SWEEP) / sizeof(SWEEP[0])))
#define REF_HZ 1000.0

/* Transmit levels for the linearity sweep, dB below the stimulus level. */
static const double LEVELS[] = { 0.0, -6.0, -12.0, -20.0, -30.0, -40.0 };
#define NLEVEL ((int)(sizeof(LEVELS) / sizeof(LEVELS[0])))

void probe_cfg_default(struct probe_cfg *c)
{
    memset(c, 0, sizeof(*c));
    c->marker_s     = 0.5;
    c->echo_burst_s = 0.25;
    c->echo_quiet_s = 0.75;
    c->codec_s      = 2.0;
    c->step_s       = 0.25;
    c->level_s      = 0.4;
    c->vad_s        = 3.0;
    /*
     * Thirty seconds is not arbitrary. Clock offset is measured as movement of
     * the correlation peak, so its resolution is (peak accuracy) / (elapsed
     * time): at ~0.05 samples of peak accuracy, 30 s at 8 kHz resolves about
     * 0.2 ppm. Far finer than needed to tell 10 ppm from 700, which is the
     * distinction section 5 says the whole RTP question turns on. Raise it for
     * a trunk run -- offset only resolves with time, and nothing else here
     * benefits from length in the same way.
     */
    c->clock_s      = 30.0;
    c->level        = 0.5;
}

struct layout {
    int marker, echo, echo_burst, codec, sweep, step, levels, lstep, vad, clock;
    int at_marker, at_echo, at_codec, at_sweep, at_levels, at_vad, at_clock;
    int total;
};

static void lay(const struct probe_cfg *c, struct layout *L)
{
    L->marker     = (int)(c->marker_s     * PROBE_RATE);
    L->echo_burst = (int)(c->echo_burst_s * PROBE_RATE);
    L->echo       = L->echo_burst + (int)(c->echo_quiet_s * PROBE_RATE);
    L->codec      = (int)(c->codec_s      * PROBE_RATE);
    L->step       = (int)(c->step_s       * PROBE_RATE);
    L->sweep      = L->step * NSWEEP;
    L->lstep      = (int)(c->level_s      * PROBE_RATE);
    L->levels     = L->lstep * NLEVEL;
    L->vad        = (int)(c->vad_s        * PROBE_RATE);
    L->clock      = (int)(c->clock_s      * PROBE_RATE);

    L->at_marker = 0;
    L->at_echo   = L->at_marker + L->marker;
    L->at_codec  = L->at_echo   + L->echo;
    L->at_sweep  = L->at_codec  + L->codec;
    L->at_levels = L->at_sweep  + L->sweep;
    L->at_vad    = L->at_levels + L->levels;
    L->at_clock  = L->at_vad    + L->vad;
    L->total     = L->at_clock  + L->clock;
}

int probe_len(const struct probe_cfg *c)
{
    struct layout L;
    lay(c, &L);
    return L.total;
}

/* Deterministic on purpose: the stimulus IS the reference, so both ends of the
 * analysis have to be able to regenerate it exactly. */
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

    /* Echo: burst then silence. The silence is the measurement window -- what
     * arrives in it cannot be the far end answering, only our own signal
     * returning through a hybrid. */
    for (i = 0; i < L.echo_burst; i++)
        buf[at++] = clip16(amp * (2.0 * rnd() - 1.0));
    for (i = L.echo_burst; i < L.echo; i++)
        buf[at++] = 0;

    /*
     * Codec. 1013 Hz rather than 1000: 1000 Hz at 8 kHz repeats every 8 samples
     * and so only ever visits eight amplitudes, leaving most of the quantiser
     * unexercised. An incommensurate frequency precesses and visits the lot.
     * The envelope sweeps down but is floored clear of zero -- loss is found
     * below as runs of exact zeros, and a stimulus that goes quiet by itself
     * would be indistinguishable from a dropped frame.
     */
    for (i = 0; i < L.codec; i++) {
        double t   = (double)i / (double)L.codec;
        double env = 1.0 - 0.97 * t;
        buf[at++] = clip16(amp * env * sin(2.0 * M_PI * 1013.0 * i / PROBE_RATE));
    }

    for (k = 0; k < NSWEEP; k++)
        for (i = 0; i < L.step; i++)
            buf[at++] = clip16(amp * sin(2.0 * M_PI * SWEEP[k] * i / PROBE_RATE));

    /* Transmit-level sweep: steady tone, stepped level, long enough for an
     * AGC's time constant to have acted if there is one. */
    for (k = 0; k < NLEVEL; k++) {
        double a = amp * pow(10.0, LEVELS[k] / 20.0);
        for (i = 0; i < L.lstep; i++)
            buf[at++] = clip16(a * sin(2.0 * M_PI * REF_HZ * i / PROBE_RATE));
    }

    /* True digital silence: the strongest thing we can offer a carrier's VAD. */
    for (i = 0; i < L.vad; i++) buf[at++] = 0;

    for (i = 0; i < L.clock; i++)
        buf[at++] = clip16(amp * (2.0 * rnd() - 1.0));
}

/* ------------------------------------------------------------------------
 * Analysis helpers
 * ------------------------------------------------------------------------ */

/* Magnitude at one frequency. A plain RMS would also count noise and any
 * distortion the path added; we want the response AT the tone. */
static double goertzel(const int16_t *x, int n, double f)
{
    double coeff = 2.0 * cos(2.0 * M_PI * f / PROBE_RATE);
    double s0, s1 = 0.0, s2 = 0.0;
    int i;
    for (i = 0; i < n; i++) {
        s0 = x[i] + coeff * s1 - s2;
        s2 = s1;
        s1 = s0;
    }
    return sqrt(fabs(s1 * s1 + s2 * s2 - coeff * s1 * s2)) * 2.0 / n;
}

static double corr_at(const int16_t *ref, const int16_t *rx,
                      int off, int n, int lag)
{
    double c = 0.0;
    int i;
    for (i = 0; i < n; i++) {
        int j = off + i - lag;
        if (j < 0) continue;
        c += (double)rx[off + i] * (double)ref[j];
    }
    return c;
}

/*
 * Fractional lag of `rx` against `ref`, searched around `centre`. Integer peak
 * first, then a parabola through it and its neighbours -- the sub-sample part
 * is the whole point, because a few ppm of clock offset moves the peak by a
 * fraction of a sample per window and an integer answer would report zero.
 */
static double lag_frac(const int16_t *ref, const int16_t *rx, int off, int n,
                       int centre, int span, double *peak_out)
{
    double best = -1e300, cm, c0, cp, den, adj;
    int bestlag = centre, L;

    for (L = centre - span; L <= centre + span; L++) {
        double c;
        if (off - L < 0) continue;
        c = corr_at(ref, rx, off, n, L);
        if (c > best) { best = c; bestlag = L; }
    }
    if (peak_out) *peak_out = best;

    cm = corr_at(ref, rx, off, n, bestlag - 1);
    c0 = corr_at(ref, rx, off, n, bestlag);
    cp = corr_at(ref, rx, off, n, bestlag + 1);
    den = cm - 2.0 * c0 + cp;
    adj = (den != 0.0) ? 0.5 * (cm - cp) / den : 0.0;
    if (adj >  1.0) adj =  1.0;
    if (adj < -1.0) adj = -1.0;
    return (double)bestlag + adj;
}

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

static int dcmp(const void *a, const void *b)
{
    double x = *(const double *)a, y = *(const double *)b;
    return x < y ? -1 : (x > y ? 1 : 0);
}

static double pct(const double *sorted, int n, double p)
{
    int i;
    if (n <= 0) return 0.0;
    i = (int)(p * (n - 1) + 0.5);
    if (i < 0) i = 0;
    if (i >= n) i = n - 1;
    return sorted[i];
}

/* ------------------------------------------------------------------------ */

static void analyse_frames(const struct probe_cfg *c, const struct layout *L,
                           const int16_t *ref, const struct probe_frame *fr,
                           int nfr, struct probe_report *r)
{
    static double dev[200000];
    static int seen[200000];
    int i, k, ndev = 0, maxseq = 0, clock0;
    int prev_seq = -1;
    double t0 = 0.0;

    if (!fr || nfr < 4) return;

    /*
     * SEQUENCE RECOVERY. socket_frame carries no sequence number, so identity
     * has to come from the payload. The clock section is deterministic noise,
     * which correlates sharply and uniquely, so each arriving frame can be
     * matched back to the position it was generated at. Without this there is
     * no way to see reordering or duplication at all -- a frame that arrives
     * late is otherwise indistinguishable from one that arrived on time.
     */
    /*
     * Sequence is recovered against the CLOCK section, so arrival index has to
     * be rebased onto it: the clock noise does not start until several thousand
     * frames into the run, and guessing that arrival i is clock frame i puts
     * the correlation search nowhere near the right content -- which comes back
     * as invented loss, reordering and duplication all at once.
     */
    clock0 = L->at_clock / PROBE_FRAME;
    memset(seen, 0, sizeof(seen));
    for (i = clock0; i < nfr; i++) {
        int best = -1, s;
        double bestc = 0.0;
        int guess = i - clock0, lo = guess - 24, hi = guess + 24;
        if (lo < 0) lo = 0;
        for (s = lo; s <= hi; s++) {
            double cc = 0.0;
            /*
             * Against the FRAME GRID, not at_clock + s*160. Section lengths are
             * seconds and need not be whole frames, so the clock section can
             * start mid-frame -- correlating on that offset compares half of
             * one transmitted frame with half of the next and never aligns,
             * which surfaces as invented loss and reordering rather than as an
             * obvious failure.
             */
            int j, base = (clock0 + s) * PROBE_FRAME;
            if (base + PROBE_FRAME > L->total) break;
            for (j = 0; j < PROBE_FRAME; j++)
                cc += (double)fr[i].s[j] * (double)ref[base + j];
            if (cc > bestc) { bestc = cc; best = s; }
        }
        if (best < 0) continue;
        if (best > maxseq) maxseq = best;

        if (best < (int)(sizeof(seen)/sizeof(seen[0]))) {
            if (seen[best]) r->duplicated++;
            seen[best]++;
        }
        if (prev_seq >= 0 && best < prev_seq) {
            int disp = prev_seq - best;
            r->reordered++;
            if (disp > r->max_displacement) r->max_displacement = disp;
        }
        if (best > prev_seq) prev_seq = best;

        /*
         * JITTER AS A DISTRIBUTION. Section 6 showed what matters is whether
         * the buffer COVERS the variation, so the number that sizes a buffer is
         * the tail, not the mean. Deviation of each arrival from where the
         * nominal 20 ms cadence says it should have been.
         */
        if (ndev == 0) t0 = fr[i].t_ms - best * 20.0;
        if (ndev < (int)(sizeof(dev)/sizeof(dev[0])))
            dev[ndev++] = fabs((fr[i].t_ms - t0) - best * 20.0);
    }

    if (ndev > 4) {
        qsort(dev, ndev, sizeof(dev[0]), dcmp);
        r->njit    = ndev;
        r->jit_p50 = pct(dev, ndev, 0.50);
        r->jit_p95 = pct(dev, ndev, 0.95);
        r->jit_p99 = pct(dev, ndev, 0.99);
        r->jit_max = dev[ndev - 1];
        /* A buffer only has to cover what actually happens; p99 plus a frame is
         * the honest recommendation, since covering the max means sizing for a
         * single event. */
        r->jbuf_needed_ms = r->jit_p99 + 20.0;
    }

    /*
     * LOSS STRUCTURE. impair.c models loss with a Gilbert chain parameterised
     * by CHAN_LOSS and CHAN_BURST, so both are measured here: a measured trunk
     * can then be replayed through our own model directly rather than
     * approximately.
     */
    {
        int run = 0, runs = 0, lost = 0;
        for (k = 0; k <= maxseq; k++) {
            int got = (k < (int)(sizeof(seen)/sizeof(seen[0]))) ? seen[k] : 1;
            if (!got) { run++; lost++; }
            else if (run) {
                runs++;
                if (run <= PROBE_MAXRUN) r->loss_runs[run - 1]++;
                run = 0;
            }
        }
        if (run) {
            runs++;
            if (run <= PROBE_MAXRUN) r->loss_runs[run - 1]++;
        }
        if (maxseq > 0) {
            r->lost_frames = lost;
            r->loss_pct = 100.0 * lost / (maxseq + 1);
            r->loss_burst_mean = runs ? (double)lost / runs : 0.0;
        }
    }
}

int probe_analyse(const struct probe_cfg *c, const int16_t *ref,
                  const int16_t *rx, const struct probe_frame *fr, int nfr,
                  struct probe_report *r)
{
    struct layout L;
    int i, k, d;

    lay(c, &L);
    build_grids();
    memset(r, 0, sizeof(*r));
    r->slipping = -1;

    /* ---- bulk delay, from the marker burst -------------------------- */
    {
        int win = L.marker / 2, maxlag = L.marker / 2 - 1;
        double pk = 0;
        if (win > 2000) win = 2000;
        if (maxlag < 4) return -1;
        r->delay_samples = lag_frac(ref, rx, L.marker / 2, win,
                                    maxlag / 2, maxlag / 2, &pk);
        if (pk <= 0.0) return -1;
    }
    d = (int)(r->delay_samples + 0.5);
    if (d < 0) d = 0;

    /* ---- echo, fitted from TX against RX ------------------------------ */
    probe_echo_fit(ref, rx, L.total, PROBE_ECHO_TAPS, r);

    /* ---- codec, from where the returned samples actually land ----------
     *
     * This works regardless of what else the path did. Whatever filtering,
     * level change or transcoding happened upstream, the LAST thing before the
     * samples reach us is a decoder, so they lie exactly on that decoder's
     * output grid. Membership is decisive and needs no reference at all --
     * which is what makes it usable on a line whose behaviour is unknown.
     */
    {
        int start = L.at_codec + d, n = L.codec;
        int na = 0, nu = 0, cnt = 0, levels = 0;
        static uint8_t seen[65536];

        if (start + n > L.total) n = L.total - start;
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

            /* A linear path scores about 0.4% by chance -- 256 reachable
             * values out of 65536 -- so the separation is wide. */
            if (r->alaw_pct > 95.0 && r->alaw_pct >= r->ulaw_pct) {
                r->codec = G711_ALAW; r->on_grid_pct = r->alaw_pct;
            } else if (r->ulaw_pct > 95.0) {
                r->codec = G711_ULAW; r->on_grid_pct = r->ulaw_pct;
            } else {
                r->codec = G711_NONE;
                r->on_grid_pct = 100.0 - (r->alaw_pct > r->ulaw_pct
                                          ? r->alaw_pct : r->ulaw_pct);
            }

            /*
             * Agreement with a SINGLE encode of what we sent. On an otherwise
             * transparent path this separates one companding pass from several:
             * a tandem A-law/mu-law/A-law still lands on the A-law grid, but
             * not on the points a single pass would have chosen. Only
             * meaningful when the response is flat, because filtering moves the
             * samples too -- probe_print says so rather than leaving it to be
             * misread.
             */
            if (r->codec != G711_NONE) {
                static int16_t pred[PROBE_RATE * 4];
                int m = n < (int)(sizeof(pred)/sizeof(pred[0]))
                      ? n : (int)(sizeof(pred)/sizeof(pred[0]));
                int same = 0;
                memcpy(pred, ref + L.at_codec, (size_t)m * sizeof(int16_t));
                g711_roundtrip(pred, m, r->codec);
                for (i = 0; i < m; i++)
                    if (pred[i] == rx[start + i]) same++;
                r->single_pass_pct = 100.0 * same / m;
            }
        }
    }

    /* ---- frequency response ------------------------------------------- */
    {
        int base = L.at_sweep + d;
        double refmag = 0.0, sent = c->level * 32767.0;

        r->nfreq = NSWEEP < PROBE_MAXFREQ ? NSWEEP : PROBE_MAXFREQ;
        for (k = 0; k < r->nfreq; k++) {
            /* Second half of each step only: the first half holds the step
             * discontinuity and the path's settling, neither of which is the
             * response. */
            int s = base + k * L.step + L.step / 2, n = L.step / 2;
            if (s + n > L.total) n = L.total - s;
            r->freq[k] = SWEEP[k];
            r->resp_db[k] = (n > 64) ? goertzel(rx + s, n, SWEEP[k]) : 0.0;
            if (SWEEP[k] == REF_HZ) refmag = r->resp_db[k];
        }
        r->level_db = (refmag > 0.0 && sent > 0.0)
                    ? 20.0 * log10(refmag / (sent * 0.5)) : -99.0;
        for (k = 0; k < r->nfreq; k++)
            r->resp_db[k] = (r->resp_db[k] > 0.0 && refmag > 0.0)
                          ? 20.0 * log10(r->resp_db[k] / refmag) : -99.0;
    }

    /* ---- transmit-level linearity -------------------------------------
     *
     * Carrier-side AGC or "voice enhancement" would show as compression here,
     * and would break V.34's assumptions about its own transmit level.
     */
    {
        int base = L.at_levels + d;
        double sent = c->level * 32767.0, ref0 = 0.0;
        r->nlevel = NLEVEL < PROBE_MAXLEVEL ? NLEVEL : PROBE_MAXLEVEL;
        for (k = 0; k < r->nlevel; k++) {
            int s = base + k * L.lstep + L.lstep / 2, n = L.lstep / 2;
            double mag;
            if (s + n > L.total) n = L.total - s;
            mag = (n > 64) ? goertzel(rx + s, n, REF_HZ) : 0.0;
            r->tx_db[k] = LEVELS[k];
            r->rx_db[k] = mag > 0.0 ? 20.0 * log10(mag / (sent * 0.5)) : -99.0;
            if (k == 0) ref0 = r->rx_db[k];
        }
        /* Departure from a 1:1 line anchored at the loudest step. */
        for (k = 0; k < r->nlevel; k++) {
            double want = ref0 + (LEVELS[k] - LEVELS[0]);
            double err = r->rx_db[k] - want;
            if (r->rx_db[k] > -95.0 && fabs(err) > fabs(r->lin_worst_db))
                r->lin_worst_db = err;
        }
        /* Positive error at low levels means quiet passages are being lifted:
         * that is compression, i.e. an AGC. */
        r->compressing = (r->lin_worst_db > 3.0);
    }

    /* ---- carrier-side VAD ---------------------------------------------
     *
     * We disable VAD locally (docs/pjsip-backend.md), but a carrier may impose
     * it, and to a modem it is fatal. During our silence, a path that keeps
     * carrying frames is transparent; one that stops, thins out, or starts
     * sending comfort noise is not.
     */
    {
        r->vad_frames_expected = L.vad / PROBE_FRAME;
        if (fr && nfr > 0) {
            /*
             * By SLOT, not by timestamp: the transport records one entry per
             * frame it sent, so the index is the slot exactly, and a path that
             * has gone quiet shows up as empty payloads rather than as missing
             * entries. Timestamps are still used for the gap, which is what
             * distinguishes "suppressed" from merely "silent".
             */
            int lo = L.at_vad / PROBE_FRAME, hi = L.at_clock / PROBE_FRAME;
            double prev = -1.0;
            int seen_n = 0;
            for (i = lo; i < hi && i < nfr; i++) {
                /*
                 * Whether a FRAME ARRIVED, not whether it had audio in it. We
                 * transmit digital silence here, so a transparent path returns
                 * silence -- scoring that as suppression would flag every
                 * healthy line. Suppression means the packets stop.
                 */
                if (fr[i].arrived) seen_n++;
                if (prev >= 0.0 && fr[i].t_ms - prev > r->vad_gap_ms)
                    r->vad_gap_ms = fr[i].t_ms - prev;
                prev = fr[i].t_ms;
            }
            r->vad_frames_seen = seen_n;
            r->vad_suspected = (r->vad_frames_expected > 10 &&
                                seen_n < r->vad_frames_expected * 3 / 4) ||
                               (r->vad_gap_ms > 100.0);
        } else {
            /* No arrival information: fall back to whether the silence came
             * back as silence. Comfort noise would not be silent. */
            int s = L.at_vad + d, n = L.vad, nz = 0;
            if (s + n > L.total) n = L.total - s;
            for (i = 0; i < n; i++) if (rx[s + i] != 0) nz++;
            r->vad_frames_seen = -1;
            r->vad_suspected = (n > 0 && nz > n / 20);
        }
    }

    /* ---- loss, from the audio, when there is no frame timing ------------
     *
     * A dropped packet arrives as silence: impair.c zeroes the frame, and
     * d-modem's codecs have PLC disabled precisely so nothing invents audio to
     * fill it. Sections that are deliberately quiet are excluded, or our own
     * silence would count as loss.
     */
    if (!fr || nfr < 4) {
        int run = 0, lost = 0, from = L.at_codec + d, to = L.at_vad;
        for (i = from; i < to && i < L.total; i++) {
            if (rx[i] == 0) {
                if (++run % PROBE_FRAME == 0) lost++;
            } else run = 0;
        }
        /* And the clock section, which is after the silence. */
        run = 0;
        for (i = L.at_clock + d; i < L.total; i++) {
            if (rx[i] == 0) {
                if (++run % PROBE_FRAME == 0) lost++;
            } else run = 0;
        }
        r->lost_frames = lost;
        r->loss_pct = 100.0 * lost /
                      (((double)(to - from) + (double)L.clock) / PROBE_FRAME);
        r->loss_burst_mean = lost ? 1.0 : 0.0;
    }

    /* ---- clock offset --------------------------------------------------- */
    {
        int base = L.at_clock + d;
        int avail = L.total - base;
        int nwin = PROBE_MAXWIN, win = 2048;
        double t[PROBE_MAXWIN], y[PROBE_MAXWIN];
        int centre = d, got = 0;

        while (nwin > 4 && (long)nwin * win > (long)avail) nwin--;
        if (avail < win * 4) nwin = 0;

        for (k = 0; k < nwin; k++) {
            int off = base + (int)((double)k * (avail - win) / (nwin - 1));
            /*
             * The first window searches wide, the rest narrow. By the time the
             * clock section starts, an offset has been accumulating for the
             * whole run -- at 500 ppm that is already tens of samples away from
             * the delay the marker measured, which a narrow search would miss
             * entirely and report as zero drift. After that the peak moves only
             * a fraction of a sample between windows, so following it is cheap.
             */
            double l = lag_frac(ref, rx, off, win, centre, k ? 8 : 192, NULL);
            centre = (int)(l + 0.5);       /* the peak walks; follow it */
            t[got] = (double)off;
            y[got] = l;
            if (got < PROBE_MAXWIN) r->win_lag[got] = l;
            got++;
        }
        r->nwin = got;

        if (got >= 4) {
            double n = got, sx=0, sy=0, sxx=0, sxy=0, slope, icept, sse = 0.0;
            for (k = 0; k < got; k++) {
                sx += t[k]; sy += y[k];
                sxx += t[k]*t[k]; sxy += t[k]*y[k];
            }
            slope = (n*sxy - sx*sy) / (n*sxx - sx*sx);
            icept = (sy - slope*sx) / n;

            /*
             * Sign: a far end whose clock runs FAST delivers our content sooner
             * as time passes, so the lag DECREASES. Report that as positive
             * ppm, matching drift.c where a positive offset time-compresses.
             */
            r->ppm = -slope * 1e6;

            for (k = 0; k < got; k++) {
                double res = y[k] - (icept + slope*t[k]);
                if (fabs(res) > r->worst_residual) r->worst_residual = fabs(res);
                sse += res*res;
                if (k > 0) {
                    double prev = y[k-1] - (icept + slope*t[k-1]);
                    if (fabs(res - prev) > 0.5) r->jumps++;
                }
            }
            {
                double sd = sqrt(sse / (n > 2 ? n - 2 : 1));
                double den = sqrt(sxx - sx*sx/n);
                r->ppm_stderr = den > 0 ? (sd/den) * 1e6 : 0.0;
            }

            /*
             * SMOOTH OR SLIPPING -- the question section 5 says the whole RTP
             * case turns on. A path that resamples moves the peak continuously,
             * so residuals from the fitted line stay small. A path that
             * reconciles by dropping and duplicating samples holds the lag at an
             * integer and steps it: a sawtooth against the line, with residuals
             * approaching half a sample and visible jumps between windows.
             */
            r->slipping = (r->worst_residual > 0.30 || r->jumps > 0) ? 1 : 0;
        }
    }

    analyse_frames(c, &L, ref, fr, nfr, r);
    return 0;
}

/* ------------------------------------------------------------------------
 * Echo
 * ------------------------------------------------------------------------ */

/*
 * Fit the echo path by NLMS.
 *
 * Our channel model has no echo term at all, which is a real omission: a PSTN
 * path with a 2-wire hybrid genuinely has one, and V.34 carries an echo
 * canceller precisely because of it. What is wanted is not "about 18 dB at
 * 24 ms" but the PATH -- an impulse response that can be dropped straight into
 * impair.c -- and an adaptive filter gives exactly that.
 *
 * Why NLMS rather than correlating a burst against a quiet window: it needs no
 * special stimulus. Whatever part of RX is correlated with TX is echo; the far
 * end talking is uncorrelated with our transmit and lands in the residual. So
 * this works on a recording of an ordinary modem call, which is where most of
 * the value is, and not only on our own test signal.
 *
 * ERLE says how much of RX the fit explained. A high ERLE means the model
 * really is echo; a low one means most of what came back was not ours, which on
 * a loopback would be alarming and on a live call is simply the far end.
 */
void probe_echo_fit(const int16_t *tx, const int16_t *rx, long n, int ntaps,
                    struct probe_report *r)
{
    static double w[PROBE_ECHO_TAPS];
    double pwr = 1e-6, e_in = 0.0, e_res = 0.0, tx_e = 0.0, h_e = 0.0;
    const double mu = 0.5;
    long i;
    int k;

    if (ntaps > PROBE_ECHO_TAPS) ntaps = PROBE_ECHO_TAPS;
    if (n <= ntaps * 4L) { r->echo_taps = 0; return; }
    memset(w, 0, sizeof(w));

    /* Running input power for the normalisation, seeded from the first taps. */
    for (k = 0; k < ntaps; k++) pwr += (double)tx[k] * (double)tx[k];

    for (i = ntaps; i < n; i++) {
        double y = 0.0, err;
        /* w[k] is the gain at a delay of exactly k samples, so it multiplies
         * tx[i-k]. Getting this off by one puts every reported echo delay one
         * sample out, which is invisible in the summary and wrong in the
         * impulse response that would be lifted into impair.c. */
        for (k = 0; k < ntaps; k++) y += w[k] * (double)tx[i - k];
        err = (double)rx[i] - y;

        /*
         * Do not adapt on silence. The stimulus contains a deliberate silent
         * section (and a real call has pauses), and there the normalising power
         * collapses toward zero -- so mu*err/pwr becomes enormous and the
         * filter is blown apart by a stretch of signal that contained nothing
         * to learn from in the first place. Skip it, and do not let it into the
         * ERLE either, since cancelling silence means nothing.
         */
        if (pwr > (double)ntaps * 100.0) {
            double g = mu * err / pwr;
            /* Second half only: the first is convergence, and counting it
             * would flatter the ERLE. */
            if (i > n / 2) {
                e_in  += (double)rx[i] * (double)rx[i];
                e_res += err * err;
            }
            for (k = 0; k < ntaps; k++) w[k] += g * (double)tx[i - k];
        }
        pwr += (double)tx[i] * (double)tx[i]
             - (double)tx[i - ntaps] * (double)tx[i - ntaps];
        if (pwr < 1e-6) pwr = 1e-6;
    }

    r->echo_taps = ntaps;
    for (k = 0; k < ntaps; k++) { r->echo_h[k] = w[k]; h_e += w[k] * w[k]; }
    for (i = 0; i < n; i++) tx_e += (double)tx[i] * (double)tx[i];
    (void)tx_e;

    r->erl_db  = h_e > 0.0 ? 10.0 * log10(h_e) : -99.0;
    r->erle_db = (e_res > 0.0 && e_in > 0.0) ? 10.0 * log10(e_in / e_res) : 0.0;

    /*
     * Peaks in the fitted response are separate echo paths -- a hybrid at the
     * near end and another at the far end show up as two, at different delays.
     */
    {
        double peak = 0.0;
        for (k = 0; k < ntaps; k++) if (fabs(w[k]) > peak) peak = fabs(w[k]);
        r->echoes = 0;
        for (k = 1; k < ntaps - 1 && r->echoes < 4; k++) {
            double a = fabs(w[k]);
            if (a < peak * 0.25 || a < 0.02) continue;      /* -32 dB floor */
            if (a < fabs(w[k-1]) || a < fabs(w[k+1])) continue;
            /* Keep peaks apart, or one echo's shoulders fill every slot. */
            if (r->echoes && (k - (int)(r->echo_delay_ms[r->echoes-1]
                                        * PROBE_RATE / 1000.0)) < 8) continue;
            r->echo_delay_ms[r->echoes]  = k * 1000.0 / PROBE_RATE;
            r->echo_return_db[r->echoes] = 20.0 * log10(a);
            r->echoes++;
        }
    }
}

/* ------------------------------------------------------------------------ */

static const char *codec_name(int c)
{
    return c == G711_ALAW ? "G.711 A-law"
         : c == G711_ULAW ? "G.711 mu-law" : "linear (none)";
}

void probe_print(const struct probe_cfg *c, const struct probe_report *r)
{
    int k;

    printf("\nline characterisation\n=====================\n");

    printf("\ncodec\n");
    printf("  detected            %s\n", codec_name(r->codec));
    printf("  samples on grid     %.2f%% A-law, %.2f%% mu-law\n",
           r->alaw_pct, r->ulaw_pct);
    printf("  distinct levels     %d\n", r->levels_used);
    if (r->codec != G711_NONE)
        printf("  matches ONE pass    %.1f%%%s\n", r->single_pass_pct,
               r->single_pass_pct < 99.0
               ? "   <-- more than one companding pass, IF the response is flat"
               : "");

    printf("\nresponse (dB, relative to %.0f Hz)\n", REF_HZ);
    for (k = 0; k < r->nfreq; k++)
        printf("  %6.0f Hz   %+7.2f\n", r->freq[k], r->resp_db[k]);
    printf("  level               %+.2f dB against what was sent\n", r->level_db);

    printf("\ntransmit level linearity\n");
    for (k = 0; k < r->nlevel; k++)
        printf("  sent %+6.1f dB   returned %+7.2f dB\n", r->tx_db[k], r->rx_db[k]);
    printf("  worst departure     %+.2f dB%s\n", r->lin_worst_db,
           r->compressing ? "   <-- COMPRESSION: carrier AGC, fatal to V.34" : "");

    printf("\necho (impulse response fitted over %d taps = %.0f ms)\n",
           r->echo_taps, r->echo_taps * 1000.0 / PROBE_RATE);
    if (!r->echoes) printf("  no path above -32 dB\n");
    for (k = 0; k < r->echoes; k++)
        printf("  path %d              %.1f ms, %.1f dB\n",
               k + 1, r->echo_delay_ms[k], r->echo_return_db[k]);
    printf("  return loss         %.1f dB overall\n", r->erl_db);
    printf("  fit explained       %.1f dB of what came back\n", r->erle_db);

    printf("\ntransport\n");
    printf("  delay               %.1f samples (%.1f ms)\n",
           r->delay_samples, r->delay_samples * 1000.0 / PROBE_RATE);
    printf("  loss                %d frames (%.3f%%), mean burst %.2f\n",
           r->lost_frames, r->loss_pct, r->loss_burst_mean);
    if (r->loss_runs[0] || r->loss_runs[1]) {
        printf("  loss run lengths    ");
        for (k = 0; k < PROBE_MAXRUN; k++)
            if (r->loss_runs[k]) printf("%dx%d ", k + 1, r->loss_runs[k]);
        printf("\n");
    }
    printf("  reordered           %d (max displacement %d frames)\n",
           r->reordered, r->max_displacement);
    printf("  duplicated          %d\n", r->duplicated);

    printf("\njitter (deviation from the 20 ms cadence)\n");
    if (!r->njit) printf("  not measured (no frame arrival times)\n");
    else {
        printf("  p50 %.2f  p95 %.2f  p99 %.2f  max %.2f ms\n",
               r->jit_p50, r->jit_p95, r->jit_p99, r->jit_max);
        printf("  buffer needed       %.0f ms to cover p99\n", r->jbuf_needed_ms);
    }

    printf("\nsilence suppression\n");
    printf("  frames in %.1f s     expected %d, seen %d\n", c->vad_s,
           r->vad_frames_expected, r->vad_frames_seen);
    printf("  longest gap         %.0f ms%s\n", r->vad_gap_ms,
           r->vad_suspected ? "   <-- VAD/comfort noise SUSPECTED" : "");

    printf("\nclock\n");
    if (r->nwin < 4)
        printf("  not measured (need a longer run than %.1f s)\n", c->clock_s);
    else {
        printf("  offset              %+.2f ppm (+/- %.2f) over %.0f s\n",
               r->ppm, r->ppm_stderr, c->clock_s);
        printf("  worst residual      %.3f samples, %d jump(s)\n",
               r->worst_residual, r->jumps);
        printf("  regime              %s\n", r->slipping
               ? "SLIPPING -- whole-sample steps; V.34 will not survive this"
               : "smooth -- resampled continuously, which V.34 tracks");
    }
    {
        char line[512];
        probe_chan_line(r, line, sizeof(line));
        printf("\nreplay through our model:\n  %s\n\n", line);
    }
}

void probe_print_json(const struct probe_cfg *c, const struct probe_report *r)
{
    int k;
    printf("{\"codec\":\"%s\",\"alaw_pct\":%.3f,\"ulaw_pct\":%.3f,"
           "\"levels_used\":%d,\"single_pass_pct\":%.2f,",
           codec_name(r->codec), r->alaw_pct, r->ulaw_pct,
           r->levels_used, r->single_pass_pct);
    printf("\"level_db\":%.3f,\"response\":[", r->level_db);
    for (k = 0; k < r->nfreq; k++)
        printf("%s[%.0f,%.3f]", k ? "," : "", r->freq[k], r->resp_db[k]);
    printf("],\"tx_linearity\":[");
    for (k = 0; k < r->nlevel; k++)
        printf("%s[%.1f,%.3f]", k ? "," : "", r->tx_db[k], r->rx_db[k]);
    printf("],\"lin_worst_db\":%.3f,\"compressing\":%d,",
           r->lin_worst_db, r->compressing);
    printf("\"echo\":[");
    for (k = 0; k < r->echoes; k++)
        printf("%s{\"delay_ms\":%.2f,\"return_db\":%.2f}", k ? "," : "",
               r->echo_delay_ms[k], r->echo_return_db[k]);
    printf("],\"erl_db\":%.2f,\"erle_db\":%.2f,", r->erl_db, r->erle_db);
    printf("\"delay_ms\":%.3f,\"loss_pct\":%.4f,\"loss_frames\":%d,"
           "\"loss_burst_mean\":%.3f,\"reordered\":%d,\"max_displacement\":%d,"
           "\"duplicated\":%d,",
           r->delay_samples * 1000.0 / PROBE_RATE, r->loss_pct, r->lost_frames,
           r->loss_burst_mean, r->reordered, r->max_displacement, r->duplicated);
    printf("\"jitter_ms\":{\"p50\":%.3f,\"p95\":%.3f,\"p99\":%.3f,\"max\":%.3f,"
           "\"buffer_needed\":%.1f},",
           r->jit_p50, r->jit_p95, r->jit_p99, r->jit_max, r->jbuf_needed_ms);
    printf("\"vad\":{\"suspected\":%d,\"gap_ms\":%.1f,\"expected\":%d,\"seen\":%d},",
           r->vad_suspected, r->vad_gap_ms,
           r->vad_frames_expected, r->vad_frames_seen);
    printf("\"clock\":{\"ppm\":%.3f,\"stderr\":%.3f,\"worst_residual\":%.4f,"
           "\"jumps\":%d,\"slipping\":%d,\"observed_s\":%.1f}}\n",
           r->ppm, r->ppm_stderr, r->worst_residual, r->jumps,
           r->slipping, c->clock_s);
}

void probe_chan_line(const struct probe_report *r, char *out, int outsz)
{
    int n = 0;
    n += snprintf(out + n, outsz - n, "CHAN_DELAY_MS=%.0f",
                  r->delay_samples * 1000.0 / PROBE_RATE);
    if (r->loss_pct > 0.001)
        n += snprintf(out + n, outsz - n, " CHAN_LOSS=%.5f CHAN_BURST=%.2f",
                      r->loss_pct / 100.0,
                      r->loss_burst_mean > 1.0 ? r->loss_burst_mean : 1.0);
    if (r->jit_p99 > 1.0)
        n += snprintf(out + n, outsz - n, " CHAN_JITTER_MS=%.0f CHAN_JBUF_MS=%.0f",
                      r->jit_p99, r->jbuf_needed_ms);
    if (fabs(r->ppm) > 0.5) {
        /*
         * Which knob depends on the regime, and getting it wrong inverts the
         * conclusion: section 5 measured smooth offset harmless to 700 ppm and
         * slip fatal at 10, so a slipping path must NOT be replayed as smooth.
         */
        n += snprintf(out + n, outsz - n, " %s=%.1f",
                      r->slipping ? "CHAN_DRIFT_PPM" : "CHAN_SMOOTH_PPM", r->ppm);
    }
    if (r->codec == G711_ALAW)
        n += snprintf(out + n, outsz - n, " HSF_COMPAND=alaw");
    else if (r->codec == G711_ULAW)
        n += snprintf(out + n, outsz - n, " HSF_COMPAND=ulaw");
    /* Echo has no knob yet; say so rather than silently dropping it. */
    if (r->echoes)
        snprintf(out + n, outsz - n,
                 "   # plus echo %.0f ms at %.0f dB -- NOT MODELLED",
                 r->echo_delay_ms[0], r->echo_return_db[0]);
}
