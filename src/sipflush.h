#ifndef HSFUSER_SIPFLUSH_H
#define HSFUSER_SIPFLUSH_H

#include "asrc.h"
#include "dmframe.h"
#include "sipring.h"

/*
 * sipflush - discard what the modem produced before there was a call.
 *
 * WHY THIS EXISTS. The originator is off-hook for the whole of dial tone, DTMF
 * and ringing, emitting a frame every 20 ms. Nothing consumes those until the
 * call has media, so they queue in the socket -- MEASURED at 92 frames, 1.84 s
 * -- and the first few get_frame calls then rake the lot into the elastic
 * store. The correction pins at its limit for the rest of the call trying to
 * drain what it can shift eight samples a second, the interpolator ends up
 * holding more than drift.c's buffer, and the transmitted audio is spliced
 * every time that buffer laps. Section 15 of docs/channel-results.md is the
 * measurement: that direction trained at 4800 while the other made 33600.
 *
 * It is also simply the wrong audio -- dial tone and DTMF for a call that has
 * since connected -- so there is no latency-versus-content trade-off to weigh.
 * Both arguments say discard.
 *
 * THIS IS THE PART THAT PREVENTS THE CONDITION. asrc_reset() on its own would
 * not: the backlog is in the SOCKET, so a freshly zeroed store is refilled from
 * it within a few frames and rails exactly as before. ASRC_MAX_HELD on its own
 * would not either -- it would let the store climb to its ceiling and then shed
 * ~450 ms in one step, and section 5 measured that a single slip during
 * training is the one impairment V.34 does not survive. Those two are per-call
 * hygiene and a backstop. This is the fix.
 *
 * Header-only for the same reason sipring.h is: the endpoint and its self-test
 * share one implementation. A flush tested separately from the one actually
 * used would be worth very little.
 */
static inline unsigned long sip_discard_pending(int fd, struct dmf_stream *st,
                                                struct sipring *r,
                                                struct asrc *a)
{
    uint8_t got[SIPRING_FRAMES][DMF_FRAME_BYTES];
    unsigned long dropped = 0;
    int n;

    /*
     * A short read means the socket is drained. Without that exit the modem's
     * own 50 frames/s could keep this loop fed indefinitely -- it is a flush,
     * not a consumer.
     */
    while ((n = dmf_stream_read(fd, st, got, SIPRING_FRAMES)) > 0) {
        dropped += (unsigned long)n;
        if (n < SIPRING_FRAMES) break;
    }
    sipring_init(r);
    if (a) asrc_reset(a);
    return dropped;
}

#endif
