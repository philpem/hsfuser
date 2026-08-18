#ifndef HSFUSER_LINK_H
#define HSFUSER_LINK_H

#include <stdint.h>

/*
 * Inter-process link between a modem process and the exchange/channel process.
 *
 * Two file descriptors, deliberately kept separate:
 *
 *   AUDIO  raw PCM only, no framing, no control. Kept pure so that phase 2 can
 *          swap our native format for the D-modem one (S16LE mono 9600 Hz,
 *          192-sample frames) without disturbing anything else, or point it at
 *          a pipe/UDP/RTP transport instead of a socketpair.
 *
 *   CTL    newline-terminated ASCII, one event per line. Line state has to
 *          cross the process boundary because the exchange -- not the modem --
 *          decides when to present dial tone, when to ring, and when to
 *          connect the two ends. Text because it is rare, tiny, and worth
 *          being able to read in a log.
 *
 * Audio format for phase 1 is our native engine format: S16LE mono, 16000 Hz,
 * 128 samples (256 bytes) per block, one block per 8 ms tick. No resampling,
 * so nothing can be blamed on a resampler while the split itself is being
 * proven.
 */

#define LINK_RATE          16000
#define LINK_BLOCK_SAMPLES 128
#define LINK_BLOCK_BYTES   (LINK_BLOCK_SAMPLES * 2)

/* CTL messages, modem -> exchange */
#define LINK_MSG_OFFHOOK   "OFFHOOK"
#define LINK_MSG_ONHOOK    "ONHOOK"

/* CTL messages, exchange -> modem */
#define LINK_MSG_RING      "RING"
/*
 * Answer NOW, without a ring cadence.
 *
 * RING drives the driver's own ring detector, which has to see a burst of ring
 * events and then see it STOP before it declares a ring and ATS0 fires --
 * measured at 3-4 s from the call arriving. On a PSTN line that is correct and
 * unavoidable. On a SIP path it is pure ceremony: the INVITE already told us a
 * call is here, so there is nothing to detect.
 */
#define LINK_MSG_ANSWER    "ANSWER"

/*
 * HANGUP -- release the line, so the modem can be rung again.
 *
 * The far end going away does not put our modem back on-hook: it loses carrier
 * and reports NO CARRIER, but the line stays seized, so it can never be rung
 * again and a second inbound call is silently unanswerable. On a real telephone
 * replacing the handset is the human's job; on SIP nobody does it, so sipmode.c
 * sends this and the modem child issues an ATH.
 *
 * THIS USED TO CRASH THE DRIVER, and the line was released by replacing the
 * whole modem child instead. src/memguard.c is what made it safe; do not remove
 * that without reading this. The fault and how it was found:
 *
 *   Symptom: SR, MA, SH, ATH -> SIGSEGV, with no network in the path.
 *
 *   A first version of this comment named three vendor functions -- Osatoi+0x3,
 *   LL_DestroyNode+0x5, PlaceInt+0x87 -- and concluded the fault was spread
 *   across the OSAL. All three were nearest-preceding-GLOBAL-symbol artefacts
 *   of objcopy --localize-symbols and meant nothing. Decoding the faulting
 *   instruction from dmesg's `Code:` bytes, then taking a core, gave one chain:
 *
 *     LL_SearchNode <- MemMgr_Alloc <- operator new <- RingDetCreate
 *       <- DevMgr_SetRingDetect <- StartRingDetector <- CallProgressControl
 *       <- SessionMgrControl <- AtKeyAbort
 *
 *   ATH takes the session back to idle, which restarts the ring detector, which
 *   news a CRingDetector. Two faults sat on that path:
 *
 *     1. LL_SearchNode's not-found exit wrote through an unchecked pointer
 *        while its found exit tested the same one. A vendor bug; tools/depriv.py
 *        patches it in place.
 *     2. The allocation then failed honestly -- "cann't find hMemClient in
 *        ClientsList" -- because the driver caches a MemMgr client handle in a
 *        global that nothing clears when the client is unregistered. Watched
 *        under gdb: the client being unregistered IS the cached one.
 *        src/memguard.c clears the cache so the allocator falls back to its own
 *        default client, which is a case it is built to serve.
 *
 * Measured with no network: two calls answered and released on ONE child,
 * offhook 0->1->0->1->0, no crash. HSF_RESTART_ON_HANGUP=1 restores the old
 * respawn, which is the variant with live hours on it.
 */
#define LINK_MSG_HANGUP    "HANGUP"

/* Read/write exactly n bytes, restarting on partial transfers and EINTR.
 * Returns n, or -1 on error/EOF. */
int link_read_all(int fd, void *buf, int n);
int link_write_all(int fd, const void *buf, int n);

/* Send one CTL line (the newline is added). */
int link_send_ctl(int fd, const char *msg);

/* Poll a CTL fd without blocking; returns 1 and fills buf if a line was read. */
int link_poll_ctl(int fd, char *buf, int bufsz);

#endif /* HSFUSER_LINK_H */
