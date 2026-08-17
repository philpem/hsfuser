#ifndef HSFUSER_SIPRING_H
#define HSFUSER_SIPRING_H

#include <stdint.h>
#include <string.h>

/*
 * sipring - the elastic store between the modem's clock and pjmedia's.
 *
 * WHY THIS EXISTS AND WHY IT IS NOT A BLOCKING READ. pjmedia pulls a frame
 * every 20 ms on its own clock; the modem produces one every 20 ms on ITS
 * clock. The moment a real network is involved those are different
 * oscillators, and reconciling them is the entire subject of section 5 of
 * docs/channel-results.md -- a smooth offset is harmless out to 700 ppm, while
 * whole-sample slip breaks V.34 at 10 ppm.
 *
 * d-modem's equivalent blocks until a frame arrives, which hides the clock
 * difference by stalling the SIP stack instead. This does not: it keeps a
 * shallow ring and COUNTS what the mismatch costs, because those counters are
 * the measurement that decides whether an asynchronous sample-rate converter
 * is needed and how good it has to be.
 *
 * Header-only so the endpoint and its self-test share one implementation --
 * a ring tested separately from the one actually used would be worth little.
 */

#define SIPRING_FRAME   160             /* samples per 20 ms at 8 kHz */

/*
 * Eight frames is 160 ms: deep enough that ordinary scheduling jitter on
 * either side never empties it, shallow enough that it cannot mask a real
 * clock offset for long. At 200 ppm the two clocks separate by one frame every
 * 100 s, so a drifting link drains or fills this within minutes and says so
 * through the counters rather than quietly absorbing it.
 */
#define SIPRING_FRAMES  8

struct sipring {
    int16_t buf[SIPRING_FRAMES][SIPRING_FRAME];
    int     head, tail;
    unsigned long underruns;   /* pjmedia wanted a frame, we had none */
    unsigned long overruns;    /* modem gave us one, the ring was full */
};

static inline void sipring_init(struct sipring *r)
{
    memset(r, 0, sizeof(*r));
}

static inline int sipring_count(const struct sipring *r)
{
    return (r->head - r->tail + SIPRING_FRAMES * 2) % (SIPRING_FRAMES * 2);
}

static inline void sipring_push(struct sipring *r, const int16_t *pcm)
{
    if (sipring_count(r) >= SIPRING_FRAMES - 1) {
        /*
         * Full. Drop the OLDEST, not the newest. If the modem's clock runs
         * faster than pjmedia's the backlog is stale audio, and keeping it
         * only adds delay that is never recovered -- dropping the front keeps
         * latency bounded, which is what a jitter buffer does. Dropping the
         * newest would instead accumulate delay until something else broke.
         */
        r->tail = (r->tail + 1) % (SIPRING_FRAMES * 2);
        r->overruns++;
    }
    memcpy(r->buf[r->head % SIPRING_FRAMES], pcm,
           SIPRING_FRAME * sizeof(int16_t));
    r->head = (r->head + 1) % (SIPRING_FRAMES * 2);
}

/* Returns 1 if a real frame came out, 0 on underrun (pcm is then silence). */
static inline int sipring_pop(struct sipring *r, int16_t *pcm)
{
    if (sipring_count(r) == 0) {
        r->underruns++;
        memset(pcm, 0, SIPRING_FRAME * sizeof(int16_t));
        return 0;
    }
    memcpy(pcm, r->buf[r->tail % SIPRING_FRAMES],
           SIPRING_FRAME * sizeof(int16_t));
    r->tail = (r->tail + 1) % (SIPRING_FRAMES * 2);
    return 1;
}

#endif
