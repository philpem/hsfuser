/*
 * echo.c - hybrid echo, as a delayed and attenuated copy of our own transmit.
 *
 * See echo.h for why this is separate from impair.c and why there are two
 * paths. This file is the mechanism; the parameters come from measurement.
 *
 * ON MEASURING THE PARAMETERS, which is harder than it looks and is why the
 * defaults here are OFF rather than a plausible-sounding guess:
 *
 * The obvious method -- correlate a recorded call's transmit against its
 * receive -- does not work on a V.34 call. Both ends transmit the SAME
 * standardised sequences (the phase-2 probe tones on one 150 Hz grid, the
 * training patterns), so transmit and receive are structurally correlated
 * whether or not any echo exists. Measured on this bench: correlating one
 * call's transmit against an UNRELATED call's receive gives ~30 dB, against
 * ~25 dB for a matched pair. The floor swamps the signal, and any "echo return
 * loss" read off a modem call that way is mostly that artifact.
 *
 * Separating them needs a stimulus the far end does not reproduce, which is
 * what tools/probe.c sends -- see HSF_SIP_PROBE in sipmode.c. tools/echofit.py
 * does the fitting and prints an impulse response ready for echo_add_ir.
 */
#define _GNU_SOURCE
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "echo.h"

void echo_init(struct echo *e, int rate_hz)
{
    memset(e, 0, sizeof(*e));
    e->rate = rate_hz > 0 ? rate_hz : 8000;
    e->wr = ECHO_HIST;          /* start a full history in, so reads never
                                 * run before the buffer begins */
}

void echo_add(struct echo *e, int which, double delay_ms, double erl_db)
{
    struct echo_path *p;

    if (which < 0 || which >= ECHO_PATHS || delay_ms < 0.0) return;
    p = &e->p[which];

    /*
     * A single tap is the crudest possible hybrid and is deliberately what the
     * simple knobs give: one number for when it comes back and one for how far
     * down. A real hybrid spreads over a few ms -- use echo_add_ir with a
     * fitted response when that matters, which it will for a canceller.
     */
    p->delay = (int)(delay_ms * e->rate / 1000.0);
    if (p->delay > ECHO_HIST - ECHO_MAXTAP - 1) p->delay = ECHO_HIST - ECHO_MAXTAP - 1;
    p->ntap = 1;
    p->h[0] = pow(10.0, -fabs(erl_db) / 20.0);   /* ERL is quoted dB DOWN */
    p->active = 1;
    e->active = 1;
}

void echo_add_ir(struct echo *e, int which, double delay_ms,
                 const double *h, int ntap)
{
    struct echo_path *p;
    int i;

    if (which < 0 || which >= ECHO_PATHS || !h || ntap <= 0) return;
    if (ntap > ECHO_MAXTAP) ntap = ECHO_MAXTAP;
    p = &e->p[which];

    p->delay = (int)(delay_ms * e->rate / 1000.0);
    if (p->delay > ECHO_HIST - ECHO_MAXTAP - 1) p->delay = ECHO_HIST - ECHO_MAXTAP - 1;
    p->ntap = ntap;
    for (i = 0; i < ntap; i++) p->h[i] = h[i];
    p->active = 1;
    e->active = 1;
}

static double env_d(const char *prefix, const char *key, double dflt)
{
    char name[64];
    const char *v;

    snprintf(name, sizeof(name), "%s%s", prefix, key);
    v = getenv(name);
    return (v && *v) ? atof(v) : dflt;
}

void echo_env(struct echo *e, const char *prefix)
{
    double d1 = env_d(prefix, "ECHO_MS", 0.0);
    double l1 = env_d(prefix, "ECHO_DB", 0.0);
    double d2 = env_d(prefix, "ECHO2_MS", 0.0);
    double l2 = env_d(prefix, "ECHO2_DB", 0.0);

    /* A return loss with no delay is still a reflection -- at zero delay. But
     * a delay with no return loss is meaningless, so require the level. */
    if (l1 != 0.0) echo_add(e, 0, d1, l1);
    if (l2 != 0.0) echo_add(e, 1, d2, l2);
}

int echo_active(const struct echo *e) { return e->active; }

void echo_describe(const struct echo *e, char *out, int outsz)
{
    int n = 0, i;

    if (!e->active) { snprintf(out, (size_t)outsz, "off"); return; }
    for (i = 0; i < ECHO_PATHS; i++) {
        const struct echo_path *p = &e->p[i];
        double energy = 0.0;
        int t;
        if (!p->active) continue;
        for (t = 0; t < p->ntap; t++) energy += p->h[t] * p->h[t];
        n += snprintf(out + n, (size_t)(outsz - n), "%s%s %.1fms/%.1fdB%s",
                      n ? ", " : "", i ? "far" : "near",
                      p->delay * 1000.0 / e->rate,
                      energy > 0 ? -10.0 * log10(energy) : 99.0,
                      p->ntap > 1 ? " (fitted)" : "");
        if (n >= outsz - 1) break;
    }
}

void echo_push(struct echo *e, const int16_t *tx, int n)
{
    int i;

    if (!e->active) return;
    for (i = 0; i < n; i++) {
        e->hist[(unsigned)(e->wr + (unsigned long)i) % ECHO_HIST] = tx[i];
    }
    e->wr += (unsigned long)n;
}

void echo_apply(struct echo *e, int16_t *rx, int n)
{
    int i, k, t;

    if (!e->active) return;

    /*
     * Sample i of this block corresponds to transmit position (wr - n + i),
     * because push ran first. The reflection of that sample left `delay`
     * samples earlier, so read back from there.
     */
    for (i = 0; i < n; i++) {
        double acc = (double)rx[i];
        unsigned long now = e->wr - (unsigned long)n + (unsigned long)i;

        for (k = 0; k < ECHO_PATHS; k++) {
            const struct echo_path *p = &e->p[k];
            if (!p->active) continue;
            for (t = 0; t < p->ntap; t++) {
                unsigned long pos = now - (unsigned long)(p->delay + t);
                acc += p->h[t] * (double)e->hist[(unsigned)(pos % ECHO_HIST)];
            }
        }
        if (acc >  32767.0) acc =  32767.0;
        if (acc < -32768.0) acc = -32768.0;
        rx[i] = (int16_t)(acc >= 0 ? acc + 0.5 : acc - 0.5);
    }
}
