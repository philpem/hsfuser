#ifndef HSFUSER_IMPAIR_H
#define HSFUSER_IMPAIR_H

#include <stdint.h>
#include <stddef.h>

/*
 * impair - what the channel does to the signal, so that it can do something.
 *
 * The exchange today is a perfect wire: band-limited to 8 kHz, optionally
 * companded, and otherwise noiseless, lossless, jitter-free and clocked from a
 * single oscillator. Full V.34 survives it, which tells us the datapump works
 * and nothing about how it behaves on a real line. This is the piece that
 * makes the channel able to be bad, one impairment at a time.
 *
 * One object per DIRECTION, held by the caller and driven in place:
 *
 *     static struct impair a2b, b2a;          // ~64 KB each: NOT on the stack
 *     impair_init(&a2b, 8000);  impair_env(&a2b, "CHAN_A_");
 *     impair_init(&b2a, 8000);  impair_env(&b2a, "CHAN_B_");
 *     ...
 *     if (!impair_process(&a2b, payload, 160))
 *             ;   // frame lost; the payload is already zeroed for you
 *
 * USE TWO DIFFERENT PREFIXES, as above. Any key not found under the prefix
 * falls back to the bare CHAN_ name, so `CHAN_SNR=20` still configures both
 * directions -- but the prefix is also mixed into the PRNG stream, which is
 * what stops the two directions receiving bit-identical noise. Configuring
 * both objects with the same prefix gives correlated noise, which no real
 * pair of channels has.
 *
 * ENVIRONMENT (matching chanshim.py's CHAN_* where the impairments overlap;
 * /home/philpem/dev/sip-D-modem/testbench/chanshim.py):
 *
 *   CHAN_SNR         dB, AWGN against the signal actually present   unset = off
 *   CHAN_LOSS        frame loss probability, 0..1                   0
 *   CHAN_DELAY_MS    bulk one-way delay                             0
 *   CHAN_SEED        PRNG seed                                      12345
 *
 * and ours, which chanshim has no equivalent for. Names kept in the same
 * style so a bench script can set both:
 *
 *   CHAN_ATTEN_DB    flat attenuation                               0
 *   CHAN_BURST       mean loss burst length, in frames              1
 *   CHAN_JITTER_MS   delay varies over [delay, delay+jitter]        0
 *   CHAN_DRIFT_PPM   far-end clock offset, parts per million        0
 *   CHAN_SLACK_MS    elastic room for the drift walk                500
 *   CHAN_SNR_TC_MS   time constant of the signal-power estimate     200
 *   CHAN_STREAM      extra PRNG stream selector                     0
 *
 * DELIBERATE DIFFERENCES FROM chanshim.py, since bench comparability is the
 * point of matching it at all:
 *
 *   - Every impairment here defaults to OFF, including delay. chanshim
 *     defaults CHAN_DELAY_MS to 70. Set it explicitly to compare.
 *   - chanshim scales its noise from the per-frame mean square; we use a
 *     running estimate (CHAN_SNR_TC_MS). Identical once the level is steady,
 *     different through a transition -- ours does not track a 20 ms dip.
 *   - CHAN_TILT is NOT implemented. The exchange already band-limits through
 *     resample.c/dmframe.c, and a second frequency-shaping stage here would
 *     be two filters fighting over the same octave.
 *   - CHAN_SLIP (chanshim's jitter-buffer underrun: a 10 ms repeat inserted
 *     at a Poisson rate) is NOT implemented. CHAN_JITTER_MS produces the same
 *     kind of event -- a step in delay concealed by repeating buffered audio
 *     -- but drawn uniformly on every frame rather than as a rare event, so
 *     do not read one as a substitute for the other.
 *   - Frame reordering, non-flat frequency response, phase jitter, frequency
 *     offset, impulse noise and echo are all NOT implemented.
 */

/*
 * The delay line. A power of two so the index is a mask; 4.1 s at 8 kHz,
 * 2.0 s at 16 kHz. It is a plain array rather than a malloc so that a caller
 * can embed one per direction and forget about it -- at the cost of ~64 KB
 * per object, which is why the struct wants to be static or heap-allocated.
 */
#define IMPAIR_RING 32768

struct impair {
    int      rate;              /* samples per second */

    /* configuration, all in the units the environment uses */
    int      snr_on;
    double   snr_db, snr_tc_ms;
    double   atten_db;
    double   loss_p, burst;
    double   delay_ms, jitter_ms;
    double   drift_ppm, slack_ms;
    uint64_t seed, salt, stream;

    /* derived */
    double   gain;              /* linear, from atten_db                     */
    double   nscale;            /* sigma = nscale * sqrt(power)              */
    double   alpha;             /* one-pole coefficient for the power est.   */
    double   p_enter, p_leave;  /* Gilbert loss chain                        */
    int      delay_n, jitter_n, slack_n, pad_n;

    /* state */
    uint64_t rng_noise, rng_chan;   /* separate streams: see impair.c        */
    double   pow_est;               /* running mean square of the signal     */
    double   drift_acc;             /* fractional slips owed                 */
    long     drift_off;             /* net samples inserted (+) / deleted(-) */
    int      in_burst;
    int      primed;
    int      have_gauss;
    double   gauss_spare;
    uint64_t wr, rd;                /* absolute positions; index = pos & msk */
    int16_t  ring[IMPAIR_RING];

    /* counters. Read them, do not write them. */
    unsigned long frames;       /* impair_process calls                      */
    unsigned long lost;         /* frames zeroed by the loss model           */
    unsigned long ins;          /* samples repeated by the drift model       */
    unsigned long del;          /* samples dropped by the drift model        */
    unsigned long rail_hits;    /* drift walked out of its elastic room      */
};

/* Everything off: impair_process is then a bit-exact copy. */
void impair_init(struct impair *s, int rate_hz);

/* One key, by its environment name minus the prefix, case-insensitive:
 * "snr", "loss", "delay_ms", ... Returns 0, or -1 for an unknown key or an
 * unparseable value. Safe to call before or between blocks; the delay line is
 * re-primed if the geometry changed. */
int impair_config(struct impair *s, const char *key, const char *val);

/* Read <prefix>KEY for every key, falling back to CHAN_KEY, and mix the
 * prefix into the PRNG stream. prefix NULL means "CHAN_". */
void impair_env(struct impair *s, const char *prefix);

/*
 * Impair one block in place, at the caller's block size (the loss model treats
 * one call as one packet). Always writes exactly n samples.
 *
 * Returns 1 normally, and 0 if this frame was lost -- in which case the buffer
 * has ALREADY been zeroed, because a lost packet is silence rather than a gap;
 * the return exists so the caller can count losses, not so it can decide what
 * to substitute. A lost frame still consumes its samples from the delay line,
 * so the stream stays in phase: do not skip the call.
 *
 * n must be <= IMPAIR_RING/2 (2 s at 8 kHz); a larger block is passed through
 * untouched, since the delay line could not hold it.
 */
int impair_process(struct impair *s, int16_t *buf, int n);

/* 1 if any impairment is switched on. */
int impair_active(const struct impair *s);

/* One line, for the exchange's startup banner. */
void impair_describe(const struct impair *s, char *out, size_t outsz);

#endif /* HSFUSER_IMPAIR_H */
