#ifndef HSFUSER_SIPMODE_H
#define HSFUSER_SIPMODE_H

#include <stdint.h>
#include "dmframe.h"
#include "wavio.h"

#define SIP_REC_Q 64   /* frame slots queued per direction before pairing */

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
    int  dt_fast;                  /* HSF_SIP_FAST: skip the PSTN ritual */

    struct dmf_stream st_modem, st_dm_audio, st_dm_ctl;

    /* counters, for the run summary and the self-test */
    unsigned long rings_sent;
    unsigned long frames_to_dm, frames_to_modem;
    unsigned long verbs_sent;
    unsigned long dials;      /* outbound MD attempts this process             */
    unsigned long spurious_offhook; /* off-hook with nothing ringing (answer mode) */

    /*
     * RECORDING. A live call is the only place some of these measurements can
     * be made, and a trunk call may not be repeatable -- so capture the audio
     * regardless of what we think we want from it now. See wavio.h: ch0 TX,
     * ch1 RX, one frame slot per sample index, deliberately NOT delay-aligned.
     *
     * The two directions arrive in separate batches, so they are queued and
     * emitted in pairs. Any persistent imbalance is reported at close rather
     * than quietly padded away, because a direction running dry is itself a
     * finding about the path.
     */
    struct wavwriter wav;
    int  recording;
    int16_t rec_tx[SIP_REC_Q][DMF_FRAME_8K];
    int16_t rec_rx[SIP_REC_Q][DMF_FRAME_8K];
    int  rec_tx_head, rec_tx_tail;
    int  rec_rx_head, rec_rx_tail;
    unsigned long rec_pairs, rec_tx_dropped, rec_rx_dropped;
    unsigned long rec_tx_solo, rec_rx_solo;   /* slots one side never filled */

    /*
     * DIAL TONE. A real line answers an off-hook with dial tone, and the modem
     * waits for it before dialling -- without it the AT layer gives up with
     * NO DIALTONE and never places the call at all. exchange.c has always
     * presented it; a SIP line is silent until the far end answers, so this
     * side has to supply it too or the modem never gets as far as training.
     *
     * It stops at the first real audio from the far end, which is the answer
     * tone: after that the line has something on it and we must not talk over
     * it. The cap is a backstop for a call that is never answered.
     */
    int    dt_active;
    double dt_phase1, dt_phase2;
    unsigned long dt_frames;
    int  dial_max;            /* cap on those; HSF_DIAL_MAX                     */
    const char *last_err;     /* which peer went away; see sip_last_error       */
    int  probe_mode;          /* the child is the line probe, not the modem    */
    int  want_restart;        /* call over; the modem child needs replacing     */
    unsigned long calls;      /* completed calls, for the run summary           */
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

/* Flush and close the capture, reporting anything left unpaired. Safe to call
 * when not recording, and safe to call twice. */
void sip_close_recording(struct sipcall *c);

/*
 * Rebind to a freshly spawned modem child and clear the per-call state.
 *
 * Everything a call touches goes back to its starting value; the recording,
 * the counters and the configuration do NOT -- one capture spans the whole
 * session, so a batch of calls is one file rather than a scatter of them, and
 * the totals stay comparable across the run.
 */
void sip_rebind_modem(struct sipcall *c, int modem_audio, int modem_ctl);

void sip_init(struct sipcall *c, int modem_audio, int modem_ctl,
              int dm_audio, int dm_ctl, const char *dialstr, int answer_mode);

/*
 * One pass: drain both control channels, relay whatever audio is waiting, and
 * run the ring cadence. `now_ms` is the caller's clock so a test can step it
 * deterministically. Returns 0, or -1 if a peer has gone away.
 */
int sip_step(struct sipcall *c, unsigned long now_ms);

/* Which peer went away, in words. "a peer closed" with three children on four
 * sockets is barely a clue; this names the source. */
const char *sip_last_error(const struct sipcall *c);

/* Encode and send one control verb to d-modem. Exposed for the self-test. */
int sip_send_verb(struct sipcall *c, const char *verb);

/* Spawn both children and run until interrupted. */
int sipmode_run(const char *self, const char *dialstr);

#endif /* HSFUSER_SIPMODE_H */
