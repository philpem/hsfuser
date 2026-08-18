/*
 * sipmode.c - hsfuser driving d-modem as its SIP/RTP front end.
 *
 * This is the exchange with the far end replaced by a real network:
 *
 *   DTE (PTY) <- hsfuser modem child -> [sipmode] <- d-modem child -> SIP/RTP
 *
 * exchange.c spawns two modem children and puts a channel model between them.
 * Here we spawn ONE modem child and one d-modem, and the "channel" is whatever
 * the internet does. Everything the channel work measured -- G.711, jitter,
 * loss, clock offset -- stops being modelled and starts being real.
 *
 * ROLE REVERSAL, WHICH IS THE THING TO GET RIGHT. In the D-modem project
 * slmodemd is the parent and launches `d-modem <dialstr> <audio_fd> <sip_fd>`,
 * so d-modem is the CHILD and inherits the fds whose NUMBERS it is given in
 * argv. hsfuser therefore takes slmodemd's place. Nothing about d-modem
 * changes; it cannot tell which softmodem is driving it.
 *
 * ONE AUDIO FRAME EVERY 20 ms IS A HARD REQUIREMENT, NOT A TARGET.
 * d-modem's dmodem_get_frame is a blocking read() inside a while(1) that spins
 * until an AUDIO frame arrives, discarding VOLUME and SIP_INFO on the way. So
 * pjmedia's media thread is parked on our socket: if we stop producing frames,
 * the entire SIP stack stalls rather than glitching. Anything that looks like
 * it could skip a frame here -- coalescing, rate limiting, "optimising away"
 * silence -- will hang the call, and the symptom will not look like a pacing
 * bug. The modem child is self-paced in DMFRAME mode and produces exactly one
 * frame per 20 ms, so forwarding one-for-one is what keeps the contract.
 *
 * The state machine lives in sip_step() and is driven by a caller-supplied
 * clock so it can be tested against a stand-in peer on socketpairs. That is
 * deliberate: the bench these verbs eventually reach is wired to the PSTN, and
 * "does MD carry the right digits" is not something to discover live.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <poll.h>
#include <math.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "dmframe.h"
#include "link.h"
#include "sipmode.h"

#define DT_F1     350.0        /* the two tones a British/US line presents */
#define DT_F2     440.0
#define DT_AMPL   5000.0
#define DT_MAX_FR (30 * 50)    /* 30 s: a call unanswered by then is not coming */

/* Where to find the SIP client. Overridable so the self-test, and anyone whose
 * checkout lives elsewhere, need not patch the source. */
#define DMODEM_DEFAULT "/home/philpem/dev/sip-D-modem/d-modem/d-modem"

static volatile sig_atomic_t stop;
static void on_sig(int s) { (void)s; stop = 1; }

int sip_send_verb(struct sipcall *c, const char *verb)
{
    uint8_t fr[DMF_FRAME_BYTES];

    dmf_make_sipinfo(fr, verb);
    if (link_write_all(c->dm_ctl, fr, DMF_FRAME_BYTES) < 0) return -1;
    c->verbs_sent++;
    printf("[sip] -> d-modem \"%s\"\n", verb);
    fflush(stdout);
    return 0;
}

void sip_init(struct sipcall *c, int modem_audio, int modem_ctl,
              int dm_audio, int dm_ctl, const char *dialstr, int answer_mode)
{
    memset(c, 0, sizeof(*c));
    c->modem_audio = modem_audio;
    c->modem_ctl   = modem_ctl;
    c->dm_audio    = dm_audio;
    c->dm_ctl      = dm_ctl;
    c->dialstr     = dialstr ? dialstr : "";
    {
        /*
         * HSF_RECORD names the stereo capture. Opened here rather than at first
         * frame so a bad path fails immediately and visibly, not thirty seconds
         * into a call that cannot be repeated.
         */
        const char *rp = getenv("HSF_RECORD");
        if (rp && *rp) {
            if (wav_create(&c->wav, rp) == 0) {
                c->recording = 1;
                printf("[sip] recording TX/RX to %s\n", rp);
            } else {
                fprintf(stderr, "[sip] cannot record to %s\n", rp);
            }
            fflush(stdout);
        }
    }
    {
        const char *v = getenv("HSF_DIAL_MAX");
        c->dial_max = v ? atoi(v) : 3;
        if (c->dial_max < 1) c->dial_max = 1;
    }
    /*
     * HSF_SIP_FAST: answer without a ring cadence and cut dial tone on our own
     * dialling. Both are right in principle -- the INVITE already says a call is
     * here, and coupling the tone to the far end's audio is what makes an
     * instant answer starve the originator. Opt-in because the pair does not yet
     * train end to end; see docs/channel-results.md.
     */
    c->dt_fast = getenv("HSF_SIP_FAST") ? 1 : 0;
    {
        /* Same variable that swaps the modem for the probe when spawning; the
         * relay has to know too, because a probe answers differently. */
        const char *pw = getenv("HSF_SIP_PROBE");
        c->probe_mode = (pw && *pw) ? 1 : 0;
    }
    c->answer_mode = answer_mode;
    c->offhook     = -1;            /* unknown until the modem reports */
}

/* The modem went off-hook. Which verb that means depends entirely on whether a
 * call is already ringing at us. */
static int on_modem_offhook(struct sipcall *c)
{
    if (c->ring_pending) {
        /*
         * Inbound: d-modem has an INVITE parked waiting for MA. The modem
         * answered because our RING reached its ring detector and ATS0=1 fired,
         * so the two sides agree that this call is being taken.
         */
        c->ring_pending = 0;
        c->call_up = 1;
        return sip_send_verb(c, "MA");
    }

    /*
     * AN ANSWERER NEVER ORIGINATES.
     *
     * Reaching here means the modem went off-hook with no call ringing at us.
     * In answer mode that is not an outbound call, it is a spurious answer --
     * and MEASURED live: releasing the line with ATH re-arms the ring detector,
     * a ring still in flight from the cadence gets auto-answered, and this path
     * then dialled the literal string "answer" as a destination.
     *
     * It failed on an unsupported transport rather than reaching anyone, but a
     * bench whose PBX reaches the PSTN must not have a route from "the modem
     * twitched" to "place a call" at all. The dial cap would not have helped:
     * each spurious answer is attempt 1 of a fresh count.
     *
     * So: say what happened and release the line again, which is what the modem
     * would eventually do itself after its no-carrier timeout, only sooner.
     */
    if (c->answer_mode) {
        printf("[sip] modem off-hook with nothing ringing; releasing "
               "(an answerer never dials)\n");
        fflush(stdout);
        c->spurious_offhook++;
        return link_send_ctl(c->modem_ctl, LINK_MSG_HANGUP) < 0 ? -1 : 0;
    }

    /*
     * Outbound. The digits the modem dialled are irrelevant -- they went into a
     * loopback, not a network -- so the number that matters is the one we were
     * started with. MD places the call, MH1 then tells d-modem the line is off
     * hook, matching what slmodemd sends.
     */
    /*
     * REDIAL CAP. A modem that fails to train hangs up and tries again, and
     * this path turns each of those into a real call on a PBX that reaches the
     * PSTN. One deliberate call is inherently a human decision -- the number
     * is fixed in argv and the modem cannot choose it -- but a retry loop is
     * not, and that is precisely the case d-modem's allow-list was the last
     * line of defence for. Bound it.
     */
    if (c->dials >= (unsigned long)c->dial_max) {
        fprintf(stderr, "[sip] refusing to dial: %lu attempts already, "
                        "cap is %d (HSF_DIAL_MAX)\n", c->dials, c->dial_max);
        return -1;
    }
    c->dials++;

    char md[DMF_SIP_INFO_MAX];
    snprintf(md, sizeof(md), "MD%s", c->dialstr);
    printf("[sip] dialling %s (attempt %lu of %d)\n",
           c->dialstr, c->dials, c->dial_max);
    fflush(stdout);
    if (sip_send_verb(c, md) < 0) return -1;
    c->call_up = 1;
    return sip_send_verb(c, "MH1");
}

static int service_modem_ctl(struct sipcall *c)
{
    char msg[64];

    while (link_poll_ctl(c->modem_ctl, msg, sizeof(msg))) {
        if (strcmp(msg, LINK_MSG_OFFHOOK) == 0) {
            if (c->offhook == 1) continue;      /* not a transition */
            c->offhook = 1;
            c->dt_active = 1;
            c->dt_frames = 0;
            printf("[sip] modem off-hook, presenting dial tone\n");
            fflush(stdout);
            if (on_modem_offhook(c) < 0) return -1;
        } else if (strcmp(msg, LINK_MSG_ONHOOK) == 0) {
            if (c->offhook == 0) continue;
            /*
             * The FIRST report is the modem announcing where it starts, not a
             * hangup -- offhook == -1 means we have never heard from it.
             * Treating it as a hangup sends a stray MH0 before any call exists,
             * and worse, clears ring_pending: an SR that arrived in the gap
             * between spawning d-modem and the modem's first hook report would
             * be thrown away and the call would never be answered.
             */
            int was_known = (c->offhook == 1);
            c->offhook = 0;
            c->dt_active = 0;        /* an on-hook line presents nothing */
            if (!was_known) continue;

            printf("[sip] modem on-hook\n");
            fflush(stdout);
            /* MH carries a hook STATE, not a bare command, and d-modem acts
             * only on a transition -- packet++ then atoi(). MH0 is the hangup. */
            if (sip_send_verb(c, "MH0") < 0) return -1;
            c->call_up = 0;
            c->remote_hung = 0;
            c->ring_pending = 0;
        }
    }
    return 0;
}

static int service_dm_ctl(struct sipcall *c)
{
    uint8_t fr[8][DMF_FRAME_BYTES];
    int n = dmf_stream_read(c->dm_ctl, &c->st_dm_ctl, fr, 8);

    if (n < 0) return -1;
    for (int i = 0; i < n; i++) {
        char msg[DMF_SIP_INFO_MAX];

        if (dmf_frame_type(fr[i]) != (int)DMF_TYPE_SIP_INFO) continue;
        if (!dmf_get_sipinfo(fr[i], msg, (int)sizeof(msg))) continue;

        printf("[sip] <- d-modem \"%s\"\n", msg);
        fflush(stdout);

        if (strcmp(msg, "SU") == 0) {
            /*
             * The call has media. Pass it to the probe as a SIP_INFO frame on
             * the AUDIO socket, because the probe is spawned without a control
             * channel -- and its receive loop already ignores anything that is
             * not DMF_TYPE_AUDIO, so this is invisible to every other reader.
             *
             * Without it the probe starts its stimulus at process start and
             * throws the alignment marker away into a call that does not exist
             * yet. Measured: both ends of a paired run reported "nothing
             * recognisable came back" for exactly that reason.
             */
            if (c->probe_mode) {
                uint8_t go[DMF_FRAME_BYTES];
                dmf_make_sipinfo(go, "GO");
                if (link_write_all(c->modem_audio, go, DMF_FRAME_BYTES) < 0) {
                    c->last_err = "probe go (probe gone)"; return -1; }
                printf("[sip] media up; releasing the probe stimulus\n");
                fflush(stdout);
            }
            continue;
        }
        if (strcmp(msg, "SR") == 0) {
            /*
             * Incoming call.
             *
             * Ringing the modem and letting its own detector decide keeps the
             * inbound path identical to the one the exchange exercises, which
             * is why it was written that way. It also costs 3-4 s: the detector
             * needs a burst of ring events AND needs the burst to stop before
             * it declares a ring and ATS0 fires.
             *
             * On SIP that detection is answering a question already answered --
             * the INVITE is the notification. HSF_SIP_RING=1 restores the ring
             * path for comparing against the exchange.
             */
            c->ring_pending = 1;

            /*
             * THE PROBE ANSWERS ITSELF.
             *
             * With HSF_SIP_PROBE the modem child is replaced by the line probe,
             * which is given no control channel -- it has no hook state and no
             * ring detector, so it can never report OFFHOOK and the inbound
             * call would ring forever unanswered.
             *
             * Answering here directly is what makes a PAIRED probe possible:
             * known signals at BOTH ends, each end quiet except when it is
             * transmitting. Sections 11 and 13 of docs/channel-results.md are
             * inconclusive about echo precisely because they could not have
             * that -- the far end was a modem training, and the noise floor was
             * set by how loudly it happened to be doing so.
             */
            if (c->probe_mode) {
                c->ring_pending = 0;
                c->call_up = 1;
                printf("[sip] probe answering immediately\n");
                fflush(stdout);
                if (sip_send_verb(c, "MA") < 0) return -1;
            } else if (c->dt_fast) {
                link_send_ctl(c->modem_ctl, LINK_MSG_ANSWER);
                printf("[sip] answering immediately (no ring cadence)\n");
                fflush(stdout);
            }
        } else if (strcmp(msg, "SH") == 0) {
            /*
             * Remote hung up. Cutting the audio is what makes the modem notice:
             * carrier disappears, it drops the link and reports NO CARRIER to
             * the DTE through its ordinary path. Telling the DTE ourselves
             * would mean inventing a result code the modem did not produce.
             */
            c->remote_hung = 1;
            c->dt_active = 0;        /* the call is over; do not hold the line open */
            c->ring_pending = 0;
            /*
             * AND PUT THE LINE BACK DOWN, or this is the last call we can take.
             *
             * Cutting the audio makes the modem lose carrier and report NO
             * CARRIER, but it leaves the line seized -- on a real telephone
             * replacing the handset is the human's job, and on SIP nobody
             * does. service_ring refuses to ring an off-hook line, so the next
             * SR sets ring_pending against a modem that is never rung and the
             * call is silently unanswerable.
             *
             * Measured before this: SR, MA, SH, then SR with no off-hook and
             * no MA ever after. It reads as an intermittent SIP path, which is
             * how it survived unnoticed -- see docs/running-tests.md.
             */
            /*
             * AND THE LINE HAS TO BE RELEASED, or this is the last call we can
             * take. Losing carrier makes the modem report NO CARRIER but leaves
             * the line seized -- on a real telephone replacing the handset is
             * the human's job, and on SIP nobody does it. service_ring refuses
             * to ring an off-hook line, so the next SR sets ring_pending
             * against a modem that is never rung, and the call is silently
             * unanswerable. Measured before this fix: SR, MA, SH, then SR with
             * no off-hook and no MA ever after.
             *
             * ATH would be the obvious way and CRASHES THE DRIVER -- SIGSEGV,
             * reproduced with no network in the path (see link.h). So the child
             * is replaced instead, which also guarantees a clean AT state
             * rather than hoping one survived a torn-down call.
             */
            if (c->answer_mode) {
                /*
                 * ATH, which is what a human replacing the handset does. This
                 * used to crash the driver, so the line was released by
                 * replacing the whole modem child instead; src/memguard.c is
                 * what made ATH safe. Measured with no network: two calls
                 * answered and released on ONE child, offhook 0->1->0->1->0,
                 * no crash.
                 *
                 * Releasing beats respawning on every count -- no ~1.4 s window
                 * where a fresh child cannot answer, no init sequence to redo,
                 * AT state known rather than hoped for, and the respawn path's
                 * own SIGABRT simply never runs.
                 *
                 * HSF_RESTART_ON_HANGUP=1 restores the respawn, because that is
                 * the variant with live hours on it and this one does not yet.
                 */
                if (getenv("HSF_RESTART_ON_HANGUP")) {
                    c->want_restart = 1;
                    printf("[sip] far end gone; restarting the modem "
                           "(HSF_RESTART_ON_HANGUP)\n");
                } else {
                    link_send_ctl(c->modem_ctl, LINK_MSG_HANGUP);
                    printf("[sip] far end gone; releasing the line with ATH\n");
                }
                fflush(stdout);
            }
        }
    }
    return 0;
}

/*
 * Queue one frame slot for the recording.
 *
 * The two directions arrive in separate batches, so they are queued and paired
 * as both become available. Pairing by INDEX is what wavio.h's contract asks
 * for -- the k-th frame each way is the same 20 ms slot, and the content offset
 * between the channels is the round-trip delay we want to keep.
 *
 * A full queue drops rather than blocks: recording must never be able to stall
 * the relay, because the relay stalling stalls the far side's media thread.
 * The drop is counted, so a recording that lost frames says so.
 */
static void rec_push(int16_t (*q)[DMF_FRAME_8K], int *head, int tail,
                     unsigned long *dropped, const uint8_t *frame)
{
    int next = (*head + 1) % SIP_REC_Q;
    if (next == tail) { (*dropped)++; return; }
    dmf_get_audio(frame, q[*head], DMF_FRAME_8K);
    *head = next;
}

/* Overwrite a frame with dial tone. Same two tones and level as exchange.c, so
 * the modem cannot tell the two harnesses apart. */
static void gen_dialtone(struct sipcall *c, int16_t *buf, int n)
{
    double s1 = 2.0 * M_PI * DT_F1 / DMF_RATE_8K;
    double s2 = 2.0 * M_PI * DT_F2 / DMF_RATE_8K;
    int i;

    for (i = 0; i < n; i++) {
        double v = DT_AMPL * (sin(c->dt_phase1) + sin(c->dt_phase2)) * 0.5;
        c->dt_phase1 += s1;
        c->dt_phase2 += s2;
        if (c->dt_phase1 > 2.0 * M_PI) c->dt_phase1 -= 2.0 * M_PI;
        if (c->dt_phase2 > 2.0 * M_PI) c->dt_phase2 -= 2.0 * M_PI;
        buf[i] = (int16_t)(v > 32767.0 ? 32767.0 : v < -32768.0 ? -32768.0 : v);
    }
}

/* Is there anything on this frame, or is the far end still silent? */
static int frame_has_audio(const uint8_t *frame)
{
    int16_t pcm[DMF_FRAME_8K];
    int i;

    if (dmf_frame_type(frame) != DMF_TYPE_AUDIO) return 0;
    dmf_get_audio(frame, pcm, DMF_FRAME_8K);
    for (i = 0; i < DMF_FRAME_8K; i++)
        if (pcm[i] > 64 || pcm[i] < -64) return 1;   /* above idle noise */
    return 0;
}

static void rec_drain(struct sipcall *c)
{
    static const int16_t silence[DMF_FRAME_8K] = { 0 };

    for (;;) {
        int txd = (c->rec_tx_head - c->rec_tx_tail + SIP_REC_Q) % SIP_REC_Q;
        int rxd = (c->rec_rx_head - c->rec_rx_tail + SIP_REC_Q) % SIP_REC_Q;

        if (txd && rxd) {                      /* the ordinary case */
            wav_write(&c->wav, c->rec_tx[c->rec_tx_tail],
                      c->rec_rx[c->rec_rx_tail], DMF_FRAME_8K);
            c->rec_tx_tail = (c->rec_tx_tail + 1) % SIP_REC_Q;
            c->rec_rx_tail = (c->rec_rx_tail + 1) % SIP_REC_Q;
            c->rec_pairs++;
            continue;
        }

        /*
         * ONE DIRECTION RUNNING DRY MUST NOT COST US THE OTHER.
         *
         * A call where the far end sends nothing back -- which is what a failed
         * SIP negotiation looks like -- otherwise fills the TX queue and starts
         * dropping, and the first live call lost 93% of its transmit capture
         * that way. That is the wrong trade: what we transmitted is exactly the
         * record we need to work out why nothing came back.
         *
         * Pairing TX against silence is also the HONEST record. If no frame
         * arrived for that slot, silence is what the modem heard. The same
         * applies in reverse, before the modem starts producing.
         */
        if (txd > SIP_REC_Q / 2) {
            wav_write(&c->wav, c->rec_tx[c->rec_tx_tail], silence, DMF_FRAME_8K);
            c->rec_tx_tail = (c->rec_tx_tail + 1) % SIP_REC_Q;
            c->rec_pairs++;
            c->rec_tx_solo++;
            continue;
        }
        if (rxd > SIP_REC_Q / 2) {
            wav_write(&c->wav, silence, c->rec_rx[c->rec_rx_tail], DMF_FRAME_8K);
            c->rec_rx_tail = (c->rec_rx_tail + 1) % SIP_REC_Q;
            c->rec_pairs++;
            c->rec_rx_solo++;
            continue;
        }
        break;
    }
}

void sip_close_recording(struct sipcall *c)
{
    int tx_left, rx_left;

    if (!c->recording) return;
    rec_drain(c);
    tx_left = (c->rec_tx_head - c->rec_tx_tail + SIP_REC_Q) % SIP_REC_Q;
    rx_left = (c->rec_rx_head - c->rec_rx_tail + SIP_REC_Q) % SIP_REC_Q;
    wav_close(&c->wav);
    c->recording = 0;

    /*
     * Report the imbalance rather than padding it away. Frames left over on one
     * side mean that direction outran the other, which is a fact about the
     * path; topping up with silence would erase it.
     */
    printf("[sip] recorded %lu frame pairs (%.1f s); "
           "tx-only %lu, rx-only %lu, unpaired tx %d rx %d, "
           "dropped tx %lu rx %lu\n",
           c->rec_pairs, c->rec_pairs * 0.02, c->rec_tx_solo, c->rec_rx_solo,
           tx_left, rx_left, c->rec_tx_dropped, c->rec_rx_dropped);
    fflush(stdout);
}

static int relay_audio(struct sipcall *c)
{
    uint8_t fr[8][DMF_FRAME_BYTES];
    int n;

    /* modem -> d-modem. One for one: see the note at the top on why this must
     * never be throttled or coalesced. */
    n = dmf_stream_read(c->modem_audio, &c->st_modem, fr, 8);
    if (n < 0) { c->last_err = "modem audio (modem child gone)"; return -1; }
    for (int i = 0; i < n; i++) {
        if (dmf_frame_type(fr[i]) != (int)DMF_TYPE_AUDIO) continue;
        /*
         * A real exchange cuts dial tone when the caller starts DIALLING, which
         * is exactly what exchange.c keys on. Cutting it on the far end's audio
         * instead couples the two ends: answer the inbound call quickly enough
         * and its audio arrives before this modem has waited out S6 and dialled,
         * the tone vanishes underneath it, and it reports NO DIALTONE and never
         * places the call at all. Measured -- that is precisely how immediate
         * answer broke the originator.
         */
        if (c->dt_fast && c->dt_active && frame_has_audio(fr[i])) {
            c->dt_active = 0;
            printf("[sip] dial tone off after %lu frames (%.1f s), modem is dialling\n",
                   c->dt_frames, c->dt_frames * 0.02);
            fflush(stdout);
        }
        if (link_write_all(c->dm_audio, fr[i], DMF_FRAME_BYTES) < 0) {
            c->last_err = "write to d-modem audio (d-modem gone)"; return -1; }
        c->frames_to_dm++;
        if (c->recording && dmf_frame_type(fr[i]) == DMF_TYPE_AUDIO)
            rec_push(c->rec_tx, &c->rec_tx_head, c->rec_tx_tail,
                     &c->rec_tx_dropped, fr[i]);
    }

    /* d-modem -> modem. Nothing is synthesised when the far end is quiet: the
     * modem's receive FIFO underruns into silence on its own, which is exactly
     * what an idle line sounds like, and inventing frames here would let the
     * FIFO grow once real ones started arriving. */
    n = dmf_stream_read(c->dm_audio, &c->st_dm_audio, fr, 8);
    if (n < 0) { c->last_err = "d-modem audio (d-modem gone)"; return -1; }
    for (int i = 0; i < n; i++) {
        if (dmf_frame_type(fr[i]) != (int)DMF_TYPE_AUDIO) continue;
        if (c->remote_hung) memset(fr[i] + 4, 0, DMF_FRAME_8K * 2);
        if (c->dt_active) {
            /*
             * Default: stop when the far end has audio, which is what trains.
             * Under HSF_SIP_FAST the cut moves to our own modem dialling (see
             * the transmit path) -- correct in principle, and the coupling it
             * removes is real, but it is not yet the behaviour that connects.
             */
            if ((!c->dt_fast && frame_has_audio(fr[i])) ||
                ++c->dt_frames > DT_MAX_FR) {
                c->dt_active = 0;
                printf("[sip] dial tone off after %lu frames (%.1f s)\n",
                       c->dt_frames, c->dt_frames * 0.02);
                fflush(stdout);
            } else {
                int16_t dt[DMF_FRAME_8K];
                gen_dialtone(c, dt, DMF_FRAME_8K);
                dmf_make_audio(fr[i], dt, DMF_FRAME_8K);
            }
        }
        if (link_write_all(c->modem_audio, fr[i], DMF_FRAME_BYTES) < 0) {
            c->last_err = "write to modem audio (modem child gone)"; return -1; }
        c->frames_to_modem++;
        if (c->recording && dmf_frame_type(fr[i]) == DMF_TYPE_AUDIO)
            rec_push(c->rec_rx, &c->rec_rx_head, c->rec_rx_tail,
                     &c->rec_rx_dropped, fr[i]);
    }
    return 0;
}

static void service_ring(struct sipcall *c, unsigned long now_ms)
{
    if (!c->ring_pending || c->offhook == 1) return;
    if (now_ms == c->ring_ms_last || (now_ms % RING_TICK_MS) != 0) return;
    if ((now_ms % RING_PERIOD_MS) >= RING_ON_MS) return;

    c->ring_ms_last = now_ms;
    c->rings_sent++;
    link_send_ctl(c->modem_ctl, LINK_MSG_RING);
}

/*
 * Which peer went away, in words.
 *
 * "a peer closed" was all this used to say, and with three children on four
 * sockets that is barely a clue -- it cost a live debugging session working out
 * whether the modem, d-modem or the relay itself had gone. Naming the source
 * costs one enum and turns the same failure into an answer.
 */
void sip_rebind_modem(struct sipcall *c, int modem_audio, int modem_ctl)
{
    c->modem_audio = modem_audio;
    c->modem_ctl   = modem_ctl;
    memset(&c->st_modem, 0, sizeof(c->st_modem));   /* new fd, new frame state */

    /* Per-call state only. The recording, counters and configuration survive:
     * one capture spans the session and the totals stay comparable. */
    c->offhook      = -1;        /* unknown again until the fresh child reports */
    c->ring_pending = 0;
    c->call_up      = 0;
    c->remote_hung  = 0;
    c->dt_active    = 0;
    c->dt_frames    = 0;
    c->want_restart = 0;
    c->last_err     = NULL;
    c->calls++;
}

const char *sip_last_error(const struct sipcall *c)
{
    return c->last_err ? c->last_err : "none";
}

int sip_step(struct sipcall *c, unsigned long now_ms)
{
    if (service_modem_ctl(c) < 0) { c->last_err = "modem control channel"; return -1; }
    if (service_dm_ctl(c) < 0)    { c->last_err = "d-modem control channel"; return -1; }
    if (relay_audio(c) < 0)       { if (!c->last_err) c->last_err = "audio relay"; return -1; }
    if (c->recording) rec_drain(c);
    service_ring(c, now_ms);
    return 0;
}

/* ------------------------------------------------------------------------
 * Spawning
 * ------------------------------------------------------------------------ */

static int spawn_modem(const char *self, const char *role, int *audio, int *ctl)
{
    int a[2], c[2];

    if (socketpair(AF_UNIX, SOCK_STREAM, 0, a) != 0) return -1;
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, c) != 0) return -1;

    pid_t pid = fork();
    if (pid < 0) return -1;
    if (pid == 0) {
        char afd[16], cfd[16];
        close(a[1]); close(c[1]);
        snprintf(afd, sizeof(afd), "%d", a[0]);
        snprintf(cfd, sizeof(cfd), "%d", c[0]);
        /*
         * HSF_SIP_PROBE swaps the modem for the line probe, which speaks the
         * same socket_frame on the same fd and records TX/RX as it goes.
         *
         * This exists because echo cannot be measured from a modem call at all.
         * Both ends of a V.34 call transmit the SAME standardised sequences, so
         * correlating our transmit against our receive finds that similarity
         * and reports it as echo -- measured, an unrelated pair of calls
         * correlates just as strongly as a matched one. A stimulus the far end
         * does not reproduce is the only way to separate the two, and the probe
         * is exactly that.
         */
        const char *pw = getenv("HSF_SIP_PROBE");
        if (pw && *pw)
            execl(self, self, "probe", afd, pw, (char *)NULL);
        /* Always dmframe: d-modem speaks socket_frame and nothing else. */
        execl(self, self, "modem", afd, cfd, role, "dmframe", (char *)NULL);
        _exit(127);
    }
    close(a[0]); close(c[0]);
    *audio = a[1];
    *ctl   = c[1];
    return (int)pid;
}

int sip_dial_allowed(const char *number)
{
    const char *allow = getenv("HSF_DIAL_ALLOW");
    const char *p;
    size_t n;

    if (!allow || !*allow) return 1;          /* unset: no restriction */
    if (!number || !*number) return 0;

    n = strlen(number);
    for (p = allow; *p; ) {
        const char *e = strchr(p, ',');
        size_t len = e ? (size_t)(e - p) : strlen(p);
        while (len && (*p == ' ' || *p == '\t')) { p++; len--; }
        while (len && (p[len-1] == ' ' || p[len-1] == '\t')) len--;
        if (len == n && memcmp(p, number, n) == 0) return 1;
        if (!e) break;
        p = e + 1;
    }
    return 0;
}

static int spawn_dmodem(const char *dialstr, int *audio, int *ctl)
{
    int a[2], c[2];
    const char *bin = getenv("HSF_DMODEM");

    if (!bin) bin = DMODEM_DEFAULT;
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, a) != 0) return -1;
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, c) != 0) return -1;

    pid_t pid = fork();
    if (pid < 0) return -1;
    if (pid == 0) {
        char afd[16], cfd[16];
        close(a[1]); close(c[1]);
        snprintf(afd, sizeof(afd), "%d", a[0]);
        snprintf(cfd, sizeof(cfd), "%d", c[0]);
        /*
         * Credentials are NOT passed here. d-modem reads SIP_SERVER, SIP_USER
         * and SIP_PASSWORD from the environment, which fork/exec inherits for
         * free -- so keeping them out of argv costs nothing and keeps the
         * password off every `ps` on the machine.
         */
        execl(bin, bin, dialstr, afd, cfd, (char *)NULL);
        _exit(127);
    }
    close(a[0]); close(c[0]);
    *audio = a[1];
    *ctl   = c[1];
    return (int)pid;
}

int sipmode_run(const char *self, const char *dialstr)
{
    struct sipcall c;
    int answer = (dialstr && strcmp(dialstr, "answer") == 0);
    int m_audio, m_ctl, d_audio, d_ctl;
    pid_t m_pid, d_pid;

    signal(SIGINT, on_sig);
    /*
     * SIGTERM too, and specifically because that is how `timeout` ends a call.
     * Without it the loop is killed outright, the recording never gets its
     * final flush, and a capture that cannot be repeated is left truncated.
     * wav_write patches the header as it goes so such a file is still readable,
     * but ending cleanly is better than relying on that.
     */
    signal(SIGTERM, on_sig);
    signal(SIGPIPE, SIG_IGN);

    /*
     * The control channel MUST be live in this mode. HSF_NOCTL exists because
     * the modem-to-slmodemd channel spoke a format we did not; that is now
     * exactly what this file translates. Leaving it set would silence the hook
     * reports we key every verb off, and the answering side would additionally
     * be given a bare ATA instead of waiting for our ring -- so clear it rather
     * than inherit whatever the caller's shell happens to have.
     */
    unsetenv("HSF_NOCTL");

    m_pid = spawn_modem(self, answer ? "answer" : "originate", &m_audio, &m_ctl);
    if (m_pid < 0) {
        fprintf(stderr, "sip: cannot spawn modem process\n");
        return 1;
    }
    /*
     * Check before spawning anything: a refusal should cost nothing and happen
     * where it is obvious, not after two children are running.
     */
    if (!answer && !sip_dial_allowed(dialstr)) {
        fprintf(stderr, "[sip] \"%s\" is not in HSF_DIAL_ALLOW -- refusing\n",
                dialstr ? dialstr : "");
        return 1;
    }

    d_pid = spawn_dmodem(answer ? "" : dialstr, &d_audio, &d_ctl);
    if (d_pid < 0) {
        fprintf(stderr, "sip: cannot spawn d-modem\n");
        kill(m_pid, SIGTERM);
        return 1;
    }

    printf("[sip] modem pid %d, d-modem pid %d, mode %s%s%s\n",
           (int)m_pid, (int)d_pid, answer ? "answer" : "originate",
           answer ? "" : ", dialling ", answer ? "" : dialstr);
    fflush(stdout);

    sip_init(&c, m_audio, m_ctl, d_audio, d_ctl, dialstr, answer);

    /*
     * The probe has no AT layer and so never reports going off-hook, which is
     * what normally triggers the dial. Drive it here instead, or the call is
     * never placed and the probe measures silence.
     */
    if (getenv("HSF_SIP_PROBE") && !answer) {
        c.offhook = 1;
        c.dt_active = 0;          /* nothing here is waiting for dial tone */
        printf("[sip] probe mode: dialling without a hook report\n");
        fflush(stdout);
        if (on_modem_offhook(&c) < 0) return 1;
    }

    struct timespec t0, now;
    clock_gettime(CLOCK_MONOTONIC, &t0);

    while (!stop) {
        clock_gettime(CLOCK_MONOTONIC, &now);
        unsigned long ms = (unsigned long)((now.tv_sec - t0.tv_sec) * 1000L
                         + (now.tv_nsec - t0.tv_nsec) / 1000000L);
        if (sip_step(&c, ms) < 0) {
            fprintf(stderr, "[sip] stopping: %s\n", sip_last_error(&c));
            break;
        }
        /*
         * Replace the modem child between calls, so the answerer can take the
         * next one. Killing and respawning costs the init sequence (~1.4 s by
         * default, less with HSF_INIT_BLOCKS) and buys a guaranteed-clean AT
         * state -- which matters more here, because the alternative was a modem
         * left off-hook that could never be rung again.
         */
        if (c.want_restart) {
            int st, na, nc;
            close(m_audio); close(m_ctl);
            kill(m_pid, SIGTERM);
            waitpid(m_pid, &st, 0);
            /*
             * RE-ARM FAST, or the next call lands mid-init and is lost.
             *
             * A cold start paces the init one command per 200 ms, and the
             * seventh is ATS0=1 -- so a fresh child is not answerable for
             * ~1.4 s. Ringing is 2 s on in a 6 s cadence, so a call arriving in
             * that window gets a burst the modem cannot yet answer and the next
             * chance is 6 s later, by which time the caller has given up.
             * Measured as calls alternating connect/fail.
             *
             * The pacing is generous rather than required -- the AT parser
             * wants one line at a time, not one line per 200 ms -- and this is
             * a re-arm, not a cold start, so take the shorter setting unless
             * the caller has already chosen one.
             */
            if (!getenv("HSF_INIT_BLOCKS")) setenv("HSF_INIT_BLOCKS", "3", 1);
            m_pid = spawn_modem(self, "answer", &na, &nc);
            if (m_pid < 0) {
                fprintf(stderr, "[sip] cannot respawn the modem child\n");
                break;
            }
            sip_rebind_modem(&c, na, nc);
            m_audio = na; m_ctl = nc;
            printf("[sip] modem child replaced (pid %d); ready for the next call\n",
                   (int)m_pid);
            fflush(stdout);
        }
        struct timespec nap = { 0, 1000000 };   /* 1 ms */
        nanosleep(&nap, NULL);
    }

    printf("[sip] frames modem->sip %lu, sip->modem %lu; "
           "verbs %lu; rings %lu\n",
           c.frames_to_dm, c.frames_to_modem, c.verbs_sent, c.rings_sent);
    sip_close_recording(&c);

    /*
     * Report how each child ended BEFORE signalling them. "a peer closed" tells
     * you a socket went; whether the far side crashed or exited cleanly is a
     * different bug, and reaping without looking throws that away.
     */
    {
        int st;
        if (waitpid(m_pid, &st, WNOHANG) == m_pid)
            fprintf(stderr, "[sip] modem child ended: %s %d\n",
                    WIFSIGNALED(st) ? "signal" : "exit",
                    WIFSIGNALED(st) ? WTERMSIG(st) : WEXITSTATUS(st));
        if (waitpid(d_pid, &st, WNOHANG) == d_pid)
            fprintf(stderr, "[sip] d-modem child ended: %s %d\n",
                    WIFSIGNALED(st) ? "signal" : "exit",
                    WIFSIGNALED(st) ? WTERMSIG(st) : WEXITSTATUS(st));
    }

    close(m_audio); close(m_ctl); close(d_audio); close(d_ctl);
    kill(m_pid, SIGTERM);
    kill(d_pid, SIGTERM);
    { int s; waitpid(m_pid, &s, 0); waitpid(d_pid, &s, 0); }
    return 0;
}
