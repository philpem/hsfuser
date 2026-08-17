#ifndef HSFUSER_SIPMODE_H
#define HSFUSER_SIPMODE_H

#include <stdint.h>
#include "dmframe.h"

/*
 * sipmode - hsfuser driving d-modem as its SIP/RTP front end.
 *
 * The relay sits between two children and translates between them:
 *
 *   hsfuser modem <--socket_frame--> [sipmode] <--socket_frame--> d-modem <--SIP/RTP-->
 *      (our DSP)                                  (pjsua client)
 *
 * The state machine is exposed rather than buried in the run loop so that it
 * can be tested against a stand-in peer on socketpairs -- no driver, no
 * network, no PBX. That matters more here than elsewhere in this codebase: the
 * bench these verbs eventually reach is wired to the PSTN, so "does MD carry
 * the right number" is not a thing to find out live.
 */

/*
 * Ring cadence towards the modem: identical to exchange.c's, because it has to
 * be. CRingDetector accepts only when elapsed/cycles lands between 14 and 66 ms
 * per cycle, so one event every 24 ms (~42 Hz) through a 2 s burst every 6 s is
 * not a style choice -- see docs/ring-detection.md. Exposed so the self-test
 * asserts against the same numbers rather than a copy that could drift.
 */
#define RING_TICK_MS    24
#define RING_ON_MS    2000
#define RING_PERIOD_MS 6000

struct sipcall {
    /* to/from the `hsfuser modem` child */
    int modem_audio, modem_ctl;
    /* to/from the `d-modem` child */
    int dm_audio, dm_ctl;

    const char *dialstr;      /* number passed to d-modem's MD */
    int  answer_mode;         /* wait for SR instead of dialling */

    /* state */
    int offhook;              /* modem's hook state, as last reported */
    int ring_pending;         /* SR seen; call is waiting for MA */
    int call_up;              /* MD or MA has been sent */
    int remote_hung;          /* SH seen */
    unsigned long ring_ms_last;

    struct dmf_stream st_modem, st_dm_audio, st_dm_ctl;

    /* counters, for the run summary and the self-test */
    unsigned long rings_sent;
    unsigned long frames_to_dm, frames_to_modem;
    unsigned long verbs_sent;
    unsigned long dials;      /* outbound MD attempts this process             */
    int  dial_max;            /* cap on those; HSF_DIAL_MAX                     */
};

/*
 * Is this number allowed to be dialled?
 *
 * The bench PBX reaches the PSTN. That risk used to be covered by an allow-list
 * enforced in three separate places, the last of them inside d-modem itself --
 * deliberately, because it was the only layer that covered a call the MODEM
 * placed on its own rather than one a human typed. That copy is being removed,
 * so the guard has to live here now.
 *
 * HSF_DIAL_ALLOW is a comma-separated list. Unset means no restriction, which
 * is the right default only because of how narrow this path already is: the
 * number comes from argv and is fixed for the process, and the digits the modem
 * dials go nowhere. A destination is therefore always something a human typed.
 * What is NOT safe by construction is repetition, which HSF_DIAL_MAX covers.
 */
int sip_dial_allowed(const char *number);

void sip_init(struct sipcall *c, int modem_audio, int modem_ctl,
              int dm_audio, int dm_ctl, const char *dialstr, int answer_mode);

/*
 * One pass: drain both control channels, relay whatever audio is waiting, and
 * run the ring cadence. `now_ms` is the caller's clock so a test can step it
 * deterministically. Returns 0, or -1 if a peer has gone away.
 */
int sip_step(struct sipcall *c, unsigned long now_ms);

/* Encode and send one control verb to d-modem. Exposed for the self-test. */
int sip_send_verb(struct sipcall *c, const char *verb);

/* Spawn both children and run until interrupted. */
int sipmode_run(const char *self, const char *dialstr);

#endif /* HSFUSER_SIPMODE_H */
