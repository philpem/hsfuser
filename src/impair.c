/*
 * impair.c - channel impairments, one object per direction.
 *
 * Read impair.h first: it carries the parameter vocabulary and the reasons it
 * is chanshim.py's vocabulary. This file is the mechanism.
 *
 * THE SHAPE OF IT. Everything funnels through one delay line. Level and noise
 * are applied to the samples going IN; delay, jitter, clock drift and
 * jitter-buffer slip are all expressed as one thing -- where the read pointer
 * sits behind the write pointer -- and loss is applied to what comes out. That
 * is not a coincidence of implementation: bulk delay, a jitter buffer
 * re-timing, a slip and a clock offset are the same physical event at
 * different rates, and writing them as one mechanism means they compose
 * instead of fighting.
 *
 * The read pointer moving BACKWARDS re-reads samples the far end has already
 * been given, so a delay increase conceals itself by repeating buffered audio.
 * That is deliberate and it is what chanshim.py's slip model does ("a REPEAT
 * of the previous 10 ms rather than zeroes, because that is what WSOLA
 * produces -- plausible waveform carrying wrong symbols, which is worse for a
 * decision-directed equaliser than an obvious hole"). Silence would have been
 * one line shorter and less honest.
 */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "impair.h"

#define RING_MASK  (IMPAIR_RING - 1)

/* Headroom kept free in the delay line so a block always fits. */
#define RING_ROOM  (IMPAIR_RING - 2048)

/* ---------------------------------------------------------------------------
 * Determinism.
 *
 * A channel model that cannot be replayed is not much use for comparing two
 * modems, so every random decision comes from one of two seeded streams and
 * nothing here calls rand(). TWO streams, not one, because they answer
 * different questions: switching the loss model on must not change which noise
 * a run gets, or an A/B of "loss off vs loss on" is also an A/B of two
 * different noise realisations.
 * ------------------------------------------------------------------------ */

static uint64_t splitmix(uint64_t x)
{
    x += 0x9E3779B97F4A7C15ULL;
    x = (x ^ (x >> 30)) * 0xBF58476D1CE4E5B9ULL;
    x = (x ^ (x >> 27)) * 0x94D049BB133111EBULL;
    return x ^ (x >> 31);
}

/* xorshift64*. Small, fast, no library dependency, and identical on every
 * compiler -- which matters more here than statistical pedigree, because the
 * point is that two runs agree. */
static uint32_t rnd32(uint64_t *st)
{
    uint64_t x = *st;
    x ^= x >> 12;
    x ^= x << 25;
    x ^= x >> 27;
    *st = x;
    return (uint32_t)((x * 2685821657736338717ULL) >> 32);
}

static double uni(uint64_t *st)          /* [0,1) */
{
    return (double)rnd32(st) * (1.0 / 4294967296.0);
}

/* Box-Muller, keeping the second value rather than throwing it away. */
static double gauss(struct impair *s)
{
    double u1, u2, r;

    if (s->have_gauss) {
        s->have_gauss = 0;
        return s->gauss_spare;
    }
    do {
        u1 = uni(&s->rng_noise);        /* log(0) is not a number we want */
    } while (u1 <= 0.0);
    u2 = uni(&s->rng_noise);
    r = sqrt(-2.0 * log(u1));
    s->gauss_spare = r * sin(2.0 * M_PI * u2);
    s->have_gauss = 1;
    return r * cos(2.0 * M_PI * u2);
}

static uint64_t hash_str(const char *p)
{
    uint64_t h = 1469598103934665603ULL;        /* FNV-1a */
    while (p && *p) {
        h ^= (unsigned char)*p++;
        h *= 1099511628211ULL;
    }
    return h;
}

static void reseed(struct impair *s)
{
    uint64_t base = s->seed ^ s->salt ^ (s->stream * 0x9E3779B9ULL);
    s->rng_noise = splitmix(base ^ 0x4E4F495345ULL);   /* "NOISE" */
    s->rng_chan  = splitmix(base ^ 0x4348414EULL);     /* "CHAN"  */
    if (!s->rng_noise) s->rng_noise = 1;
    if (!s->rng_chan)  s->rng_chan  = 1;
    s->have_gauss = 0;
}

/* ------------------------------------------------------------------------ */

static int ms_to_n(const struct impair *s, double ms)
{
    double v = ms * (double)s->rate / 1000.0;
    if (v < 0.0) v = 0.0;
    return (int)(v + 0.5);
}

static int16_t clip16(double v)
{
    if (v >=  32767.0) return  32767;
    if (v <= -32768.0) return -32768;
    return (int16_t)lrint(v);
}

static void derive(struct impair *s)
{
    int room = RING_ROOM;

    s->gain = pow(10.0, -s->atten_db / 20.0);
    /* sigma = 10^(-SNR/20) * sqrt(signal power): the requested ratio, against
     * whatever is actually going through, not against full scale. */
    s->nscale = s->snr_on ? pow(10.0, -s->snr_db / 20.0) : 0.0;

    /* One-pole on the block mean square. Expressed per sample so the time
     * constant means the same thing whatever block size the caller uses. */
    {
        double tc = s->snr_tc_ms * (double)s->rate / 1000.0;
        s->alpha = (tc > 1.0) ? 1.0 / tc : 1.0;
    }

    /*
     * Gilbert two-state loss. p_leave = 1/burst gives a geometric burst of the
     * requested mean length; p_enter is then whatever makes the stationary bad
     * fraction come out at exactly `loss`. burst = 1 collapses to an
     * independent coin per frame, which is what chanshim.py does.
     */
    if (s->burst < 1.0) s->burst = 1.0;
    s->p_leave = 1.0 / s->burst;
    s->p_enter = (s->loss_p >= 1.0) ? 1.0
               : s->loss_p * s->p_leave / (1.0 - s->loss_p);

    s->delay_n   = ms_to_n(s, s->delay_ms);
    s->jitter_n  = ms_to_n(s, s->jitter_ms);
    s->jbuf_n    = ms_to_n(s, s->jbuf_ms);
    s->slip_n    = ms_to_n(s, s->slip_ms);
    s->elastic_n = ms_to_n(s, s->slip_max_ms);

    /* The jitter buffer occupies delay-line room because it IS delay; the
     * jitter amplitude does not, since it now only sets a probability. */
    if (s->delay_n > room) s->delay_n = room;
    if (s->delay_n + s->jbuf_n > room) s->jbuf_n = room - s->delay_n;
    if (s->delay_n + s->jbuf_n + s->elastic_n > room)
        s->elastic_n = room - s->delay_n - s->jbuf_n;
    if (s->slip_n > s->elastic_n) s->slip_n = s->elastic_n;

    /*
     * A drift that DELETES samples has to have samples to delete, so it needs
     * the delay line pre-filled with somewhere to shrink into; a drift that
     * inserts does not, it grows the delay instead. Deleting is now the
     * POSITIVE case (see apply_drift), so that is where the pad is charged --
     * positive drift costs CHAN_SLIP_MAX_MS of fixed delay, negative none.
     */
    s->pad_n = (s->drift_ppm > 0.0) ? s->elastic_n : 0;
}

void impair_init(struct impair *s, int rate_hz)
{
    memset(s, 0, sizeof(*s));
    s->rate        = rate_hz > 0 ? rate_hz : 8000;
    s->burst       = 1.0;
    s->slip_ms     = 10.0;      /* chanshim.py's fixed half-frame */
    s->slip_max_ms = 500.0;     /* chanshim.py's CHAN_SLIP_MAX_MS default */
    s->snr_tc_ms   = 200.0;
    s->seed        = 12345;     /* chanshim.py's default, so runs line up */
    derive(s);
    reseed(s);
}

/* ---------------------------------------------------------------------------
 * Configuration
 * ------------------------------------------------------------------------ */

/* The environment names, minus the prefix. impair_env walks this table, so a
 * new knob is added in exactly one place. */
static const char *const KEYS[] = {
    "SNR", "SNR_TC_MS", "ATTEN_DB", "LOSS", "BURST", "DELAY_MS", "JITTER_MS",
    "JBUF_MS", "DRIFT_PPM", "SLIP", "SLIP_MS", "SLIP_MAX_MS", "SEED",
    "STREAM", NULL
};

int impair_config(struct impair *s, const char *key, const char *val)
{
    char *end;
    double d;

    if (!key || !val) return -1;
    d = strtod(val, &end);
    if (end == val || (*end && *end != ' ')) return -1;

    if      (!strcasecmp(key, "SNR"))         { s->snr_db = d; s->snr_on = 1; }
    else if (!strcasecmp(key, "SNR_TC_MS"))     s->snr_tc_ms = d;
    else if (!strcasecmp(key, "ATTEN_DB"))      s->atten_db = d;
    else if (!strcasecmp(key, "LOSS"))          s->loss_p = d;
    else if (!strcasecmp(key, "BURST"))         s->burst = d;
    else if (!strcasecmp(key, "DELAY_MS"))      s->delay_ms = d;
    else if (!strcasecmp(key, "JITTER_MS"))     s->jitter_ms = d;
    else if (!strcasecmp(key, "JBUF_MS"))       s->jbuf_ms = d;
    else if (!strcasecmp(key, "DRIFT_PPM"))     s->drift_ppm = d;
    else if (!strcasecmp(key, "SLIP"))          s->slip_rate = d;
    else if (!strcasecmp(key, "SLIP_MS"))       s->slip_ms = d;
    else if (!strcasecmp(key, "SLIP_MAX_MS"))   s->slip_max_ms = d;
    else if (!strcasecmp(key, "SEED"))        { s->seed = (uint64_t)d; reseed(s); }
    else if (!strcasecmp(key, "STREAM"))      { s->stream = (uint64_t)d; reseed(s); }
    else return -1;

    derive(s);
    return 0;
}

void impair_env(struct impair *s, const char *prefix)
{
    char name[64];
    int i;

    if (!prefix) prefix = "CHAN_";
    /*
     * The prefix is part of the stream identity, so impair_env(a,"CHAN_A_")
     * and impair_env(b,"CHAN_B_") get independent noise from one CHAN_SEED
     * while the same prefix on both directions reproduces chancall.sh's
     * convention of one channel with one realisation. See impair.h.
     */
    s->salt = hash_str(prefix);
    reseed(s);

    for (i = 0; KEYS[i]; i++) {
        const char *v;
        snprintf(name, sizeof(name), "%s%s", prefix, KEYS[i]);
        v = getenv(name);
        if (!v) {
            snprintf(name, sizeof(name), "CHAN_%s", KEYS[i]);
            v = getenv(name);
        }
        if (v && *v) impair_config(s, KEYS[i], v);
    }
}

int impair_env_overlay(struct impair *s, const char *prefix)
{
    char name[64];
    int i, applied = 0;

    if (!prefix) return 0;
    /* No reseed and no CHAN_ fallback -- impair.h records why both would
     * defeat the purpose. */
    for (i = 0; KEYS[i]; i++) {
        const char *v;
        snprintf(name, sizeof(name), "%s%s", prefix, KEYS[i]);
        v = getenv(name);
        if (v && *v && impair_config(s, KEYS[i], v) == 0) applied++;
    }
    return applied;
}

int impair_active(const struct impair *s)
{
    return s->snr_on || s->atten_db != 0.0 || s->loss_p > 0.0 ||
           s->delay_ms > 0.0 || s->jitter_ms > 0.0 || s->jbuf_ms > 0.0 ||
           s->drift_ppm != 0.0 || s->slip_rate > 0.0;
}

void impair_describe(const struct impair *s, char *out, size_t outsz)
{
    char snr[24];

    if (s->snr_on) snprintf(snr, sizeof(snr), "%.1fdB", s->snr_db);
    else           snprintf(snr, sizeof(snr), "off");

    snprintf(out, outsz,
             "snr=%s atten=%.1fdB loss=%.3f/burst=%.1f delay=%.0fms "
             "jitter=%.0fms/jbuf=%.0fms drift=%.0fppm slip=%.2f/s seed=%lu",
             snr, s->atten_db, s->loss_p, s->burst, s->delay_ms,
             s->jitter_ms, s->jbuf_ms, s->drift_ppm, s->slip_rate,
             (unsigned long)s->seed);
}

/* ---------------------------------------------------------------------------
 * The delay line
 * ------------------------------------------------------------------------ */

static void prime(struct impair *s)
{
    /*
     * Start a whole ring in, not at zero: the read pointer has to be able to
     * move BACKWARDS (a delay increase re-reads old audio) and everything
     * behind the start is the silence the ring was zeroed with, which is
     * exactly what a receiver hears before the first sample arrives.
     */
    s->wr = IMPAIR_RING;
    s->rd = IMPAIR_RING - (uint64_t)(s->delay_n + s->jitter_n + s->pad_n);
    s->walk = 0;
    s->primed = 1;
}

/* Move the read pointer by d samples, or refuse and count a rail. */
static int walk_step(struct impair *s, long d)
{
    long w = s->walk + d;

    if (w > s->elastic_n || w < -s->pad_n) {
        /*
         * Out of elastic room. chanshim.py's queue does the same thing at
         * CHAN_SLIP_MAX_MS -- past the cap the oldest audio is discarded, so
         * the delay stops growing -- and pjmedia's jbuf.c:1056 is where they
         * got it. Counted rather than silent: if rail_hits is non-zero the run
         * outlasted its elastic range and CHAN_SLIP_MAX_MS wants raising.
         */
        s->rail_hits++;
        return 0;
    }
    s->walk = w;
    return 1;
}

/*
 * CLOCK DRIFT, and this is the part worth reading twice.
 *
 * Two independent oscillators mean the far end consumes samples at a slightly
 * different rate from the one they are produced at. The model makes that
 * concrete in the only place it can be seen: the sample stream. Every
 * 1e6/|ppm| samples one sample is REPEATED (drift positive: the far end's
 * clock is fast, it wants samples we do not have, so it gets one twice) or
 * DROPPED (drift negative: the far end is slow, samples pile up, one is
 * discarded). The slip happens at the read pointer, at a block boundary, and
 * nowhere else.
 *
 * WHAT A MODEM SEES. One repeated sample at 8 kHz is a 125 us step in the
 * received timing phase -- 0.43 of a symbol at 3429 baud -- plus a small
 * waveform discontinuity. At 1000 ppm that is 8 steps a second, i.e. exactly
 * the 1000 ppm symbol-rate offset the receiver's timing recovery has to track,
 * delivered as a staircase rather than a ramp. This is HARSHER than a real
 * clock offset, which slews smoothly and which a V.34 receiver interpolates
 * away; it is exactly what a resampling or jitter-buffer boundary between two
 * clock domains does. A smooth (interpolating) drift is NOT implemented.
 *
 * AND THE THING THAT LOOKS LIKE A BUG AND IS NOT. The delay walks: at +1000
 * ppm the one-way delay grows by 1 ms per second of call. That is forced. This
 * object is handed n samples and must return n, so a persistent rate
 * difference has nowhere to go except the fill level of the delay line -- and
 * the walk direction in the simulation is the opposite of a physical elastic
 * store's (a fast consumer drains a real one) precisely because here both ends
 * are pumped by the same caller at the same rate. What is not an artefact, and
 * is the whole point, is the sample stream the far end sees. The walk is
 * bounded by CHAN_SLIP_MAX_MS; at +-100 ppm that is over an hour of call
 * before the rail, and at +-1000 ppm about eight minutes.
 */
static void apply_drift(struct impair *s, int n)
{
    if (s->drift_ppm == 0.0) return;

    /*
     * SIGN CONVENTION: POSITIVE PPM MEANS THE FAR END'S CLOCK IS FAST.
     *
     * A fast far end produces samples quicker than we consume them, so the
     * buffer fills and the excess has to be DELETED -- the stream is
     * time-compressed and the delay shrinks. Negative is the reverse.
     *
     * This used to be the other way round, which put it in direct conflict
     * with drift.c: the same +1000 ppm meant "far end slow" here and "far end
     * fast" there, so the two models of one physical quantity disagreed about
     * its direction. Anything comparing them -- the probe does exactly that --
     * would read one of them backwards. drift.c's sense is the one kept, both
     * because it matches the usual RTP clock-skew convention and because it is
     * the one that follows from the arithmetic rather than being chosen.
     */
    s->drift_acc += (double)n * fabs(s->drift_ppm) * 1e-6;
    while (s->drift_acc >= 1.0) {
        s->drift_acc -= 1.0;
        if (s->drift_ppm > 0.0) {
            if (!walk_step(s, -1)) { s->drift_acc = 0.0; break; }
            s->del++;
        } else {
            if (!walk_step(s, +1)) { s->drift_acc = 0.0; break; }
            s->ins++;
        }
    }
}

/*
 * JITTER-BUFFER UNDERRUN, chanshim.py's CHAN_SLIP, which is the impairment
 * their bench measured itself to actually have (0.3-0.5 events per second with
 * zero packet loss). Distinct from loss: loss substitutes silence IN PHASE and
 * the stream resumes where the receiver expects it, whereas an underrun makes
 * the consumer invent a frame and everything after it arrives later. One event
 * inserts CHAN_SLIP_MS of repeated audio and permanently adds that much delay.
 */
static void apply_slip(struct impair *s, int n)
{
    if (s->slip_rate <= 0.0 || s->slip_n <= 0) return;

    if (uni(&s->rng_chan) < s->slip_rate * (double)n / (double)s->rate) {
        if (walk_step(s, s->slip_n)) s->slips++;
    }
}

int impair_process(struct impair *s, int16_t *buf, int n)
{
    double meansq, sigma;
    long target, jdraw;
    int late_drop;
    uint64_t rd;
    int i, drop;

    if (n <= 0 || n > IMPAIR_RING / 2) return 1;
    if (!s->primed) prime(s);
    s->frames++;

    /*
     * Level first, then noise, in that order and not the other one: the SNR
     * asked for is the ratio at the far end's input, so it has to be measured
     * against the signal that survives the attenuator. Power is a running
     * estimate rather than this block's mean, so a brief gap in the signal
     * does not take the noise with it -- and it is taken BEFORE the noise is
     * added, or the estimate feeds on its own output and the SNR drifts up.
     */
    meansq = 0.0;
    for (i = 0; i < n; i++) meansq += (double)buf[i] * (double)buf[i];
    meansq = meansq * s->gain * s->gain / (double)n;
    {
        double a = s->alpha * (double)n;
        if (a > 1.0) a = 1.0;
        s->pow_est += a * (meansq - s->pow_est);
    }
    sigma = s->snr_on ? s->nscale * sqrt(s->pow_est) : 0.0;

    for (i = 0; i < n; i++) {
        double v = (double)buf[i] * s->gain;
        if (sigma > 0.0) v += sigma * gauss(s);
        s->ring[(unsigned)((s->wr + (uint64_t)i) & RING_MASK)] = clip16(v);
    }
    s->wr += (uint64_t)n;

    /*
     * NETWORK JITTER THROUGH A RECEIVER'S JITTER BUFFER.
     *
     * Each frame's transit delay is drawn from [0, CHAN_JITTER_MS]. A buffer
     * of CHAN_JBUF_MS absorbs everything up to its depth: playout stays
     * continuous, the audio is untouched, and the only cost is that depth in
     * added latency. A frame arriving later than the buffer can cover is an
     * underrun -- the consumer has nothing to play, conceals, and every frame
     * after it lands later. That permanent re-timing is what walk_step does,
     * and it is the same event as CHAN_SLIP.
     *
     * THE READ POINTER NO LONGER MOVES PER BLOCK, and that is the whole point
     * of this rewrite. Redrawing it every frame put a phase discontinuity into
     * all fifty frames a second, which modelled a receiver with NO buffer.
     * Nothing real is built that way, and V.34 unsurprisingly died at 20 ms.
     * The drift work established that abrupt and smooth versions of one
     * nominal impairment can differ by seventy times in what V.34 tolerates,
     * so the distinction had to be made here too.
     *
     * A LATE FRAME IS A DISCARDED FRAME, which is the other half of getting
     * this right. A fixed-depth buffer has nothing to gain by holding a packet
     * that has already missed its playout slot, so it drops it and plays
     * concealment -- the stream stays IN PHASE and only that frame is missing.
     * Retiming the stream instead (growing the delay on every underrun) both
     * misdescribes the receiver and quietly rails out after CHAN_SLIP_MAX_MS,
     * at which point the impairment stops without saying so.
     *
     * So jitter through a buffer degenerates to LOSS, at the rate the buffer
     * fails to cover: P(transit > depth). That is not a simplification, it is
     * what the receiver does, and it is why the loss results are the ones that
     * govern here.
     */
    apply_drift(s, n);
    apply_slip(s, n);
    late_drop = 0;
    if (s->jitter_n > 0) {
        long transit = (long)(uni(&s->rng_chan) * (double)(s->jitter_n + 1));
        if (transit > s->jbuf_n) late_drop = 1;
    }
    jdraw = 0;
    target = (long)s->delay_n + s->jbuf_n + s->pad_n + s->walk + jdraw;
    if (target < 0) target = 0;
    if (target + n > IMPAIR_RING) { target = IMPAIR_RING - n; s->rail_hits++; }

    rd = s->wr - (uint64_t)(target + n);
    for (i = 0; i < n; i++)
        buf[i] = s->ring[(unsigned)((rd + (uint64_t)i) & RING_MASK)];
    s->rd = rd + (uint64_t)n;

    /*
     * Loss last, and applied to the OUTPUT: the samples still came down the
     * line and still leave the delay line, so the stream stays in phase and
     * only this frame is missing. Zeroed here rather than left to the caller
     * because "a lost packet is silence, not a gap" is a property of the
     * channel, not a decision the caller should be able to get wrong.
     */
    drop = 0;
    if (s->loss_p > 0.0) {
        if (s->in_burst) {
            if (uni(&s->rng_chan) < s->p_leave) s->in_burst = 0;
        } else {
            if (uni(&s->rng_chan) < s->p_enter) s->in_burst = 1;
        }
        drop = s->in_burst;
    }
    if (drop || late_drop) {
        memset(buf, 0, (size_t)n * sizeof(*buf));
        if (drop) s->lost++; else s->late++;
        return 0;
    }
    return 1;
}
