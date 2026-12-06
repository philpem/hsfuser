/*
 * asrc.c - hold the ring at a target depth by steering a resampling ratio.
 *
 * See asrc.h for why this exists. The short version: a clock offset has to come
 * out somewhere, and section 5 measured that coming out as a fractional
 * resampling ratio costs nothing to 700 ppm while coming out as a dropped or
 * repeated frame breaks V.34 at 10.
 */
#define _GNU_SOURCE
#include <stdio.h>
#include <string.h>

#include "asrc.h"

void asrc_init(struct asrc *a, int rate_hz)
{
    memset(a, 0, sizeof(*a));
    a->rate   = rate_hz;
    a->kp     = ASRC_KP;
    a->ki     = ASRC_KI;
    a->limit  = ASRC_LIMIT_PPM;
    a->target = ASRC_TARGET_FRAMES * SIPRING_FRAME;
    a->on     = 1;

    /*
     * Prime with the interpolator's lookahead and a little slack, and nothing
     * more. drift_init()'s 212 ms is sized to hold latency constant across a
     * sweep of offsets; here every millisecond is real delay on a live call.
     */
    drift_init_lag(&a->d, rate_hz, 0.0, DRIFT_TAPS * 2);
    drift_set_ppm(&a->d, 0.0);      /* also marks it active at zero correction */
}

/*
 * Update the correction from where the ring has settled.
 *
 * Sign: a ring that is too FULL means the modem's clock is the faster one, so
 * we must consume input faster -- a positive ppm, which is what drift.c's
 * positive step does. Getting this backwards would drive the ring straight into
 * the end it was already heading for, so it is worth stating rather than
 * leaving to be re-derived.
 */
static void asrc_control(struct asrc *a, double fill_samples, int n)
{
    double dt = (double)n / (double)a->rate;
    double e  = fill_samples - (double)a->target;
    double ppm;

    a->integ += e * dt;

    /*
     * Anti-windup, clamped on the integrator itself rather than only on the
     * output. Clamping just the output lets the integrator keep accumulating
     * while the correction is pinned, and it then has to unwind through the
     * whole excursion before the loop responds again -- which shows up as a
     * long slow overshoot exactly when the link is already unhappy.
     */
    double ilim = a->limit / a->ki;
    if (a->integ >  ilim) a->integ =  ilim;
    if (a->integ < -ilim) a->integ = -ilim;

    ppm = a->kp * e + a->ki * a->integ;

    if (ppm >  a->limit) { ppm =  a->limit; a->clamped++; }
    if (ppm < -a->limit) { ppm = -a->limit; a->clamped++; }

    a->ppm = ppm;
    a->ppm_sum += ppm;
    if (a->frames == 0) { a->ppm_min = a->ppm_max = ppm; }
    if (ppm < a->ppm_min) a->ppm_min = ppm;
    if (ppm > a->ppm_max) a->ppm_max = ppm;

    drift_set_ppm(&a->d, ppm);
}

void asrc_reset(struct asrc *a)
{
    int rate = a->rate, on = a->on;
    double kp = a->kp, ki = a->ki, limit = a->limit;
    int target = a->target;

    asrc_init(a, rate);
    a->on = on; a->kp = kp; a->ki = ki; a->limit = limit; a->target = target;
}

void asrc_pull(struct asrc *a, struct sipring *r, int16_t *out, int n)
{
    int16_t f[SIPRING_FRAME];

    /*
     * Drain the ring COMPLETELY into the interpolator. When the ASRC is running
     * the interpolator is the elastic store, not the ring.
     *
     * Feeding on demand instead -- topping the interpolator up only when it was
     * about to starve -- looks more frugal and quietly destroys the loop. The
     * feed/pull cycle then returns the buffer to the same occupancy every
     * frame, so the only visible part of the error is the ring's whole-frame
     * count: a 160-sample staircase that reads exactly zero for the hundred
     * seconds it takes 200 ppm to move one frame. Measured, before this was
     * changed: the correction sat at 0.00 ppm while the ring drifted.
     *
     * Draining fully puts the whole error in the interpolator's fractional read
     * pointer, which moves continuously and by fractions of a sample.
     */
    while (sipring_count(r) > 0) {
        sipring_pop(r, f);
        drift_push(&a->d, f, SIPRING_FRAME);
    }

    /* Count queued input separately from the interpolator's own delay. */
    double queued_samples = drift_buffered(&a->d) - (double)a->d.prime;
    if (!a->primed) {
        /*
         * Keep the target depth after the first pull. Starting the controller
         * against an empty queue would turn its initial depth error into an
         * artificial clock correction, stretching the transmit signal and
         * shifting the reflected audio relative to the modem's reference.
         */
        double startup_samples = (double)a->target + n;
        if (queued_samples < startup_samples) {
            memset(out, 0, (size_t)n * sizeof(*out));
            return;
        }
        a->primed = 1;
    }

    /*
     * Shed a backlog the loop could never drain. asrc.h records the measurement
     * that made this necessary; the short version is that the correction's
     * authority is 8 samples per second and a backlog can arrive in one step,
     * so "wait for the loop to fix it" means holding more than drift.c's buffer
     * for the rest of the call while it laps and splices the audio.
     *
     * Discard down to the target rather than to the ceiling: stopping at the
     * ceiling would leave the loop pinned just under it and shed again on the
     * next frame, turning one honest slip into a permanent stream of them. The
     * integrator goes with it -- it accumulated against a queue that no longer
     * exists.
     */
    if (queued_samples > (double)ASRC_MAX_HELD) {
        unsigned long drop = (unsigned long)(queued_samples - (double)a->target);
        a->d.rd += (double)drop;
        a->shed += drop;
        a->integ = 0.0;
    }

    /*
     * The interpolator reads DRIFT_TAPS beyond its base index and is about to
     * advance by n*step, so both must be covered or the tail of the frame comes
     * out as silence -- drift.c's header records what that looked like when it
     * went unnoticed. Reaching here means the far end has genuinely stopped
     * sending, which is a dropout however it is dressed up; count it.
     */
    while (drift_buffered(&a->d) < (double)n * a->d.step + DRIFT_TAPS + 8.0) {
        memset(f, 0, sizeof(f));
        drift_push(&a->d, f, SIPRING_FRAME);
        a->fed_silence++;
    }

    drift_pull(&a->d, out, n);

    /* Everything queued ahead of the read pointer, less the priming silence. */
    asrc_control(a, drift_buffered(&a->d) - (double)a->d.prime, n);
    a->frames++;
}

void asrc_reset_stats(struct asrc *a)
{
    a->frames  = 0;
    a->ppm_sum = 0.0;
    a->clamped = 0;
    a->fed_silence = 0;
    a->shed    = 0;
    a->ppm_min = a->ppm_max = a->ppm;
}

int asrc_describe(const struct asrc *a, char *out, int outsz)
{
    /* Mean first: that is the clock-offset estimate. The instantaneous value
     * rides the sawtooth and is reported only to show the ripple. */
    /*
     * held and lapped are here because their absence cost a whole batch of
     * measurements. The correction railed at the limit for entire calls while
     * the interpolator held more than its buffer and spliced the audio once a
     * second; the lap was counted in drift.c and never printed, so the report
     * said only "clamped", which reads as a tuning matter rather than as
     * corrupted transmit audio.
     */
    return snprintf(out, (size_t)outsz,
                    "asrc mean %+.1f ppm (now %+.1f, range %+.1f..%+.1f), "
                    "clamped %lu, silence-fed %lu, held %.0f, shed %lu, "
                    "lapped %lu",
                    asrc_mean_ppm(a), a->ppm, a->ppm_min, a->ppm_max,
                    a->clamped, a->fed_silence,
                    drift_buffered(&a->d) - (double)a->d.prime,
                    a->shed, a->d.overrun);
}
