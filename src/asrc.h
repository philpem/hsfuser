#ifndef HSFUSER_ASRC_H
#define HSFUSER_ASRC_H

#include "drift.h"
#include "sipring.h"

/*
 * asrc - the asynchronous sample-rate converter hsfsip needs.
 *
 * WHY THIS EXISTS. Section 5 of docs/channel-results.md is the most
 * consequential measurement in the project: a SMOOTH clock offset is harmless
 * out to 700 ppm, while the SAME offset reconciled by slipping whole samples
 * breaks V.34 training at 10 ppm. Seventy times. The conclusion was that
 * carrying V.34 over RTP needs a real sample-rate converter, and this is it.
 *
 * hsfsip already measured the problem and did nothing about it. pjmedia pulls a
 * frame every 20 ms on its clock, the modem produces one every 20 ms on its
 * own, and sipring counted what the difference cost. On a call where both ends
 * ran on one machine those clocks were the same oscillator and the counters
 * stayed at zero, so nothing was ever exercised. A trunk call is the first path
 * with genuinely independent crystals, and without this it would drift into the
 * ring's end and slip -- failing for a reason we had already written down.
 *
 * WHAT IT DOES. Resample the modem's stream by a ratio that is steered
 * continuously to hold the ring at a target depth. If the ring is filling the
 * modem's clock is the faster one, so consume input slightly faster; if it is
 * draining, slower. The offset comes out as a fractional resampling ratio
 * rather than as a discarded or repeated frame, which is precisely the
 * distinction section 5 measured.
 *
 * The resampler is src/drift.c, unchanged -- the same 48-tap Kaiser-windowed
 * sinc, flat to 0.025 dB across the V.34 band, that was written to MODEL an
 * offset. Run with a steered ratio it corrects one. Using the same code both
 * ways is deliberate: a separate implementation could differ in passband, and
 * drift.c's header records at length what an unflat passband did to a
 * measurement here.
 *
 * ON THE LATENCY THIS COSTS. Holding the ring at a target depth means holding
 * that depth as delay -- ASRC_TARGET_FRAMES * 20 ms, plus the interpolator's
 * own lag. Without it the ring sits wherever the clocks leave it and eventually
 * hits an end. The trade is bounded latency for zero slips, and section 4
 * measured pure delay as harmless out to 256 ms, so it is a cheap trade.
 */

/*
 * Target ring depth. Three frames is 60 ms: enough that ordinary scheduling
 * jitter on either side cannot empty the ring before the loop reacts, and well
 * clear of the eight-frame ceiling where the far end would start overrunning.
 */
#define ASRC_TARGET_FRAMES  3

/*
 * Correction limit, ppm. Consumer crystals are +/-100 ppm and two independent
 * endpoints can differ by a little over 200, so this is generous headroom for
 * anything real. It is set to cover section 5's whole envelope rather than just
 * the plausible range: that section measured a smooth offset as harmless out to
 * 700 ppm, and a converter that clamps below the range the finding covers would
 * quietly stop correcting inside it. Matches DRIFT_MAXPPM. The point of the clamp is not the steady state but the
 * transient: without it a startup spike, or a ring emptied by something other
 * than clock offset, could wind the ratio somewhere absurd and audibly wreck
 * the signal while it unwound.
 */
#define ASRC_LIMIT_PPM  1000.0

/*
 * Loop gains, and why this loop is necessarily SLOW.
 *
 * The plant is an integrator -- fill is the integral of the rate error -- so a
 * proportional term alone leaves a standing offset and the integral term is
 * what actually cancels the clock difference.
 *
 * What sets the gains is not stability but QUANTISATION. Audio arrives in whole
 * 20 ms frames, so a clock offset does not trickle in: the fill sits still and
 * then jumps 160 samples when an extra frame turns up. At 200 ppm that is one
 * jump every 100 seconds. Two consequences, and the first version of this file
 * got both wrong:
 *
 *   - The error signal swings a full frame in steady state. A gain large enough
 *     to null a 160-sample error quickly drives the correction straight into
 *     the clamp on every step, and the ratio then square-waves between limits.
 *     Measured, before these gains: +500 ppm and -18 ppm on alternate legs of
 *     the sawtooth, which is exactly the jittery ratio this whole file exists
 *     to avoid.
 *
 *   - No estimator can identify the offset faster than one frame of drift takes
 *     to accumulate -- 100 s at 200 ppm, and half an hour at 10. That is
 *     physics, not tuning. Any loop that appears to converge faster is reading
 *     quantisation noise.
 *
 * So: Kp small enough that a whole-frame excursion moves the correction by tens
 * of ppm rather than hundreds, and Ki set for slight underdamping, giving a
 * time constant of minutes.
 *
 * That is fine, and it is worth saying why rather than apologising for it. The
 * ring holds several frames of slack and the drift rate is tiny -- at a
 * realistic 50 ppm the fill moves ten samples during an entire V.34 training
 * sequence. The ASRC is not there to react quickly; it is there to stop a long
 * call from walking into the end of the buffer, which takes minutes to happen
 * and can therefore be corrected over minutes.
 */
#define ASRC_KP  0.5      /* ppm per sample of fill error        */
#define ASRC_KI  0.001    /* ppm per sample-second of fill error */

struct asrc {
    struct drift d;
    double integ;          /* integrator state, sample-seconds     */
    double ppm;            /* correction currently applied         */
    double kp, ki, limit;
    int    target;         /* wanted ring depth, in samples        */
    int    rate;
    int    on;
    int    primed;         /* playout started at the target depth */

    /* Counters. A trunk call should record what the ASRC actually did. */
    unsigned long frames;       /* frames produced after priming    */
    unsigned long clamped;      /* times the correction hit a limit */
    unsigned long fed_silence;  /* ring was empty when input needed */
    unsigned long shed;         /* samples discarded as undrainable */
    double ppm_min, ppm_max;    /* range the correction covered     */
    double ppm_sum;             /* for the mean; see below          */
};

/*
 * The most the elastic store may hold before the excess is thrown away.
 *
 * This exists because the loop's authority is bounded and the store's capacity
 * is not the same thing as the loop's reach. At ASRC_LIMIT_PPM the correction
 * removes 8 samples per second, so a backlog of a second takes over an hour to
 * drain -- for the whole of which the correction sits pinned at the limit, and
 * the interpolator holds more than drift.c's buffer, which then laps and
 * splices the audio once every DRIFT_BUF samples.
 *
 * MEASURED, and the reason this constant exists: a live originator started a
 * call with 92 frames already queued from the dial-tone period, the correction
 * railed at +1000 ppm for the entire call, and the far end trained at 4800
 * instead of 33600 in that direction alone. Nothing said so -- drift.c counts
 * the lap but nothing reported the count.
 *
 * Shedding is a slip, which is the impairment V.34 least tolerates, so it is
 * the wrong answer to a small excursion and the right answer to a backlog the
 * loop can never drain. Half the interpolator's buffer is well outside normal
 * operation (the loop holds a few hundred samples) and well inside the lap.
 */
#define ASRC_MAX_HELD  (DRIFT_BUF / 2)

/*
 * The MEAN correction is the offset estimate, not the instantaneous one.
 *
 * Whole-frame arrival makes the fill a sawtooth, so the proportional term
 * swings tens of ppm either side of the truth and whatever value happens to be
 * current at hangup is close to meaningless. Averaged over the call it is the
 * far end's clock offset, measured -- which is a number worth having off a
 * trunk call.
 */
static inline double asrc_mean_ppm(const struct asrc *a)
{
    return a->frames ? a->ppm_sum / (double)a->frames : 0.0;
}

/* Forget the history without disturbing the loop -- for measuring a steady
 * state after the transient, rather than averaging the two together. */
void asrc_reset_stats(struct asrc *a);

void asrc_init(struct asrc *a, int rate_hz);

/*
 * Start a fresh call: empty the elastic store, zero the integrator, keep the
 * tuning and the `on` flag.
 *
 * A call is a new clock relationship and a new queue, and carrying either one
 * across from the last call is how a backlog becomes permanent -- the loop
 * spends the new call unwinding the old one's state. asrc_init() ran exactly
 * once, at startup, which is why nothing ever cleared it.
 */
void asrc_reset(struct asrc *a);

/*
 * Produce `n` samples for pjmedia. For the first pull after init or reset,
 * wait for enough input to retain the target depth after the pull. Output
 * silence without consuming input while filling. Update the correction
 * from the remaining depth once playout starts. `n` is normally SIPRING_FRAME.
 */
void asrc_pull(struct asrc *a, struct sipring *r, int16_t *out, int n);

/* One line for the periodic report: what the loop is doing right now. */
int  asrc_describe(const struct asrc *a, char *out, int outsz);

#endif
