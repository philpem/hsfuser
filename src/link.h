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
 * NOT ON THE PRODUCTION PATH -- a way back into the ATH crash, for fixing it.
 *
 * sipmode.c sends this only under HSF_ATH_ON_HANGUP=1, and the modem child
 * turns it into an ATH. It exists because the fault below is worth fixing and
 * cannot be worked on without a way to trigger it on demand; tools/t_teardown.py
 * uses it. Leave it off unless that is what you are doing.
 */
#define LINK_MSG_HANGUP    "HANGUP"

/*
 * THERE IS DELIBERATELY NO HANGUP VERB ON THE NORMAL PATH.
 *
 * The far end going away does not put our modem back on-hook: it loses carrier
 * and reports NO CARRIER, but the line stays seized, so it can never be rung
 * again and a second inbound call is silently unanswerable.
 *
 * The obvious fix -- have the relay ask the modem to hang up, and issue ATH --
 * CRASHES THE DRIVER. Measured with no network in the path at all: SR, MA, SH,
 * ATH, and the modem child dies with SIGSEGV. So the line is released by
 * restarting the modem child instead; see sipmode.c.
 *
 * WHY, as far as it is now understood. An earlier version of this comment named
 * three vendor functions (Osatoi, LL_DestroyNode, PlaceInt) and concluded the
 * fault was spread across the OSAL. That was wrong: those were
 * nearest-preceding-GLOBAL-symbol artefacts of objcopy --localize-symbols, and
 * they meant nothing. Reading the faulting instruction out of dmesg's `Code:`
 * bytes, and then off a core, gave one call chain:
 *
 *     LL_SearchNode <- MemMgr_Alloc <- operator new <- RingDetCreate
 *       <- DevMgr_SetRingDetect <- StartRingDetector <- CallProgressControl
 *       <- SessionMgrControl <- AtKeyAbort
 *
 * ATH takes the session back to idle, which restarts the ring detector, which
 * news a CRingDetector. Two separate faults sat on that path:
 *
 *   1. LL_SearchNode's not-found exit wrote its answer through an unchecked
 *      pointer while its found exit tested the same pointer. A vendor bug, and
 *      FIXED -- tools/depriv.py patches it in place, six bytes for six.
 *
 *   2. Still open. With (1) fixed the allocation reaches the vendor's own error
 *      path and says what is actually wrong:
 *
 *          MemMgr_Alloc:: failed, cann't find hMemClient in ClientsList
 *
 *      operator new passes the global ghMemMgrClient, which by then holds a
 *      handle no longer in the list. new returns NULL, GCC 2.x runs the
 *      constructor anyway, and CModem::CModem writes its vtable through it.
 *
 * The suspected root of (2) is ours, not the vendor's: twelve COMMON globals --
 * the MemMgr/RTMgr/StatMgr/DbgMgr instance, client and interface pointers, plus
 * AsyncCallInfo -- are defined once per module and MERGED into one by our link,
 * because objcopy --localize-symbols silently does nothing to a COMMON symbol.
 * Under 2.2 each module had its own. So one module's teardown unregisters the
 * client every module is using. Splitting them back out was tried and stops the
 * modem training at all; build.sh records what was measured. See task #49.
 */

/* Read/write exactly n bytes, restarting on partial transfers and EINTR.
 * Returns n, or -1 on error/EOF. */
int link_read_all(int fd, void *buf, int n);
int link_write_all(int fd, const void *buf, int n);

/* Send one CTL line (the newline is added). */
int link_send_ctl(int fd, const char *msg);

/* Poll a CTL fd without blocking; returns 1 and fills buf if a line was read. */
int link_poll_ctl(int fd, char *buf, int bufsz);

#endif /* HSFUSER_LINK_H */
