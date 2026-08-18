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
 * WHY THIS EXISTS AND NOT SOMEONE ELSE'S. See docs/channel-models.md for the
 * survey. The short version: chanshim.py is the bench's model but it is Python
 * welded to a socket transport and cannot be called from our exchange;
 * spandsp-sim's line_model/g1050 are the canonical C models but between them
 * they have no settable seed (g1050 does srand48(time(NULL))), no configurable
 * bulk delay, and no clock drift at all. The parameter vocabulary here is
 * chanshim.py's, deliberately, so that results are comparable with their bench.
 *
 * One object per DIRECTION, held by the caller and driven in place:
 *
 *     static struct impair a2b, b2a;          // ~64 KB each: NOT on the stack
 *     impair_init(&a2b, 8000);  impair_env(&a2b, "CHAN_");
 *     impair_init(&b2a, 8000);  impair_env(&b2a, "CHAN_");
 *     ...
 *     if (!impair_process(&a2b, payload, 160))
 *             ;   // frame lost; the payload is already zeroed for you
 *
 * ENVIRONMENT. These match chanshim.py's CHAN_* exactly -- same name, same
 * units, same default, same meaning
 * (/home/philpem/dev/sip-D-modem/testbench/chanshim.py):
 *
 *   CHAN_SNR         dB, AWGN against the signal actually present   unset = off
 *   CHAN_LOSS        frame loss probability, 0..1                   0
 *   CHAN_DELAY_MS    bulk one-way delay          0 (chanshim: 70; see below)
 *   CHAN_SLIP        clock-driven buffer underruns per second       0
 *   CHAN_SLIP_MAX_MS cap on the queue a slip builds                 500
 *   CHAN_SEED        PRNG seed                                      12345
 *
 * and ours, which chanshim has no equivalent for. Names kept in the same style
 * so one bench script can set both:
 *
 *   CHAN_ATTEN_DB    flat attenuation                               0
 *   CHAN_BURST       mean loss burst length, in frames              1
 *   CHAN_JITTER_MS   network transit varies over [0, jitter]        0
 *   CHAN_JBUF_MS     depth of the receiver's jitter buffer          0
 *
 * ON CHAN_SLIP VERSUS CHAN_JITTER_MS -- THEY ARE DIFFERENT IMPAIRMENTS AND THE
 * DIFFERENCE IS THE WHOLE FINDING OF docs/channel-results.md.
 *
 * CHAN_JITTER_MS is network jitter meeting a buffer. A frame that misses its
 * playout slot is DISCARDED and the stream stays in phase, so this reduces to
 * loss at the rate the buffer fails to cover -- measured, and identical to
 * CHAN_LOSS at the same rate. Covered jitter costs nothing at any magnitude.
 *
 * CHAN_SLIP is the other thing that empties a buffer: the two ends' CLOCKS
 * differ, so the consumer eventually has nothing to play, invents a frame, and
 * everything after it lands later. That RETIMES the stream permanently, and it
 * is a phase discontinuity rather than a gap. V.34 tolerates roughly 1 % of
 * discard but a single retiming event during training can break it.
 *
 * So CHAN_SLIP is deliberately the pathological knob: it models reconciling a
 * clock offset by letting the jitter buffer slip, which is the one combination
 * the measurements say will not carry V.34. Use CHAN_SMOOTH_PPM (drift.c) for
 * an offset reconciled the way it should be, by resampling.
 *   CHAN_DRIFT_PPM   far-end clock offset, ppm; + = far end FAST   0
 *   CHAN_SLIP_MS     audio a single slip inserts        10 (chanshim's fixed 10)
 *   CHAN_SNR_TC_MS   time constant of the signal-power estimate     200
 *   CHAN_STREAM      PRNG stream selector, to decorrelate           0
 *
 * ON THE SEED, AND WHY BOTH DIRECTIONS SHOULD USUALLY SHARE IT. chancall.sh
 * requires CHAN_SEED to be identical on both shims: "the two shims model one
 * channel, so different seeds would give the two directions independent noise,
 * which no real line does". Calling impair_env with the same prefix for both
 * directions reproduces that convention, and is the default we recommend for
 * anything meant to be compared against their bench. If you want the two
 * directions decorrelated instead -- which is the physical case for a
 * four-wire or packet path -- give them different prefixes ("CHAN_A_",
 * "CHAN_B_") or set CHAN_STREAM; any key missing under a prefix falls back to
 * the bare CHAN_ name, so a single CHAN_SNR still configures both.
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
 *     resample.c/dmframe.c, and a second frequency-shaping stage here would be
 *     two filters fighting over the same octave. It is the one chanshim
 *     impairment we do not have.
 *   - Frame reordering, non-flat frequency response, hybrid echo, DC offset,
 *     mains hum, phase jitter, carrier frequency offset and impulse noise are
 *     all NOT implemented. spandsp-sim's line_model has the middle four if
 *     they are ever wanted; see docs/channel-models.md.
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
    double   delay_ms, jitter_ms, jbuf_ms;
    double   drift_ppm;
    double   slip_rate, slip_ms, slip_max_ms;
    uint64_t seed, salt, stream;

    /* derived */
    double   gain;              /* linear, from atten_db                     */
    double   nscale;            /* sigma = nscale * sqrt(power)              */
    double   alpha;             /* one-pole coefficient for the power est.   */
    double   p_enter, p_leave;  /* Gilbert loss chain                        */
    double   p_slip;            /* slip probability per block                */
    int      delay_n, jitter_n, jbuf_n, slip_n, elastic_n, pad_n;

    /* state */
    uint64_t rng_noise, rng_chan;   /* separate streams: see impair.c        */
    double   pow_est;               /* running mean square of the signal     */
    double   drift_acc;             /* fractional slips owed                 */
    long     walk;                  /* net samples inserted (+) / dropped(-) */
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
    unsigned long slips;        /* jitter-buffer underrun events             */
    unsigned long late;         /* frames discarded for missing their slot   */
    unsigned long rail_hits;    /* delay walked out of its elastic room      */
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
 * Apply <prefix>KEY on top of whatever impair_env() already set, for the keys
 * that are actually present. This is how ONE direction is made worse than the
 * other -- a real path with a single bad hop is asymmetric, and so is any
 * measurement that has to say which way round a rate report reads.
 *
 * Two things it deliberately does NOT do, both of which would quietly undo the
 * reason it exists:
 *
 *   - It does not touch the salt. The salt IS the noise realisation, and the
 *     default of one prefix across both directions is what makes a run
 *     reproduce a single physical channel (see the note above on seeds).
 *     Re-salting here would decorrelate the two directions as a side effect of
 *     asking for an overlay, and every earlier measurement would stop
 *     comparing.
 *
 *   - It has no CHAN_ fallback. The point is to change one direction only;
 *     falling back would re-apply the shared value and leave the overlay
 *     indistinguishable from the base.
 *
 * Returns how many keys it applied, so a caller can SAY that one direction is
 * being treated differently. An asymmetric channel that is not announced is
 * the kind of thing that gets read back months later as a modem behaving
 * oddly.
 */
int impair_env_overlay(struct impair *s, const char *prefix);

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
