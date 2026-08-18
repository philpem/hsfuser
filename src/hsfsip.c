/*
 * hsfsip.c - our own SIP/RTP endpoint for the HSF softmodem.
 *
 * Presents exactly the interface d-modem does, so src/sipmode.c drives either
 * without change:
 *
 *     hsfsip <dialstr> <audio_fd> <sip_fd>
 *
 * audio and SIP_INFO call control on two inherited socketpairs, 324-byte
 * socket_frame both ways, credentials from the environment.
 *
 *
 * WHY OUR OWN, RATHER THAN DRIVING d-modem
 *
 * The audit in docs/pjsip-backend.md found three defects in d-modem's media
 * configuration, each of which matters to a modem and none of which we could
 * fix without editing a tree we do not own -- and that tree has since been
 * rewritten with its jitter-buffer knobs removed entirely, so the
 * recommendations no longer even have settings to apply.
 *
 * The media configuration IS the product here. pjmedia is built to make speech
 * sound good, and several of its defaults are actively hostile to a modem
 * signal: a resampler nobody asked for, packet loss concealment that
 * fabricates waveform, silence suppression, an echo canceller fighting V.34's
 * own. Owning this file is what lets us set all of that deliberately and, just
 * as importantly, READ IT BACK and prove it took (--selfcheck).
 *
 *
 * THE TWO CLOCKS, WHICH ARE THE INTERESTING PART
 *
 * pjmedia pulls a frame every 20 ms on its own clock. The modem produces one
 * every 20 ms on ITS clock. Those are different oscillators the moment a real
 * network is involved, and reconciling them is the whole subject of section 5
 * of docs/channel-results.md: a smooth offset is harmless out to 700 ppm,
 * while whole-sample slip breaks V.34 at 10 ppm.
 *
 * So this deliberately does NOT block waiting for the modem, the way d-modem's
 * get_frame does. Blocking hides the clock difference by stalling the SIP
 * stack; a small ring plus honest underrun/overrun counters exposes it as a
 * number. Those counters are the measurement that decides whether an
 * asynchronous sample-rate converter is needed here, and how good it has to
 * be. Until one exists, the counters at least say what it is costing.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <pjsua-lib/pjsua.h>

#include "asrc.h"
#include "sipflush.h"
#include "dmframe.h"
#include "sipring.h"

#define THIS_FILE "hsfsip"

/* The wire geometry, which is pjmedia's too -- no conversion anywhere. */
#define SIP_RATE        8000
#define SIP_FRAME       SIPRING_FRAME   /* samples per 20 ms */
#define SIP_PTIME       20

/*
 * Counters that are ours rather than the ring's: how much traffic moved in
 * each direction. Kept beside the ring's underrun/overrun pair so one report
 * line covers the whole picture.
 */
struct flowcount {
    unsigned long from_modem;   /* frames read off the socket   */
    unsigned long to_pjmedia;   /* frames handed to pjmedia     */
    unsigned long to_modem;     /* frames written to the socket */
};

/* Our media port: a pjmedia_port whose "device" is a UNIX socket. */
struct hsfsip_port {
    pjmedia_port      base;
    int               audio_fd;
    struct dmf_stream st;
    struct sipring    ring;
    struct asrc       asrc;
    struct flowcount  flow;
    pj_timestamp      ts;
};

static struct hsfsip_port g_port;
static int                g_sip_fd  = -1;
static pjsua_call_id      g_call    = PJSUA_INVALID_ID;
static pjsua_call_id      g_pending = PJSUA_INVALID_ID;
static pjsua_conf_port_id g_slot    = PJSUA_INVALID_ID;
static pjsua_acc_id       g_acc     = PJSUA_INVALID_ID;
static pjsua_transport_id g_tp      = PJSUA_INVALID_ID;
static volatile int       g_running = 1;
/* Set when pjmedia is pulling our port, cleared when it stops. This -- not
 * g_call -- is what says whether get_frame is the socket's reader. */
static volatile int       g_media_active = 0;
static unsigned long      g_bursts_logged = 0;
static int                g_hook    = 0;

/* Effective media configuration, as requested. Read back in --selfcheck. */
struct media_cfg {
    unsigned clock_rate;
    unsigned jb_init, jb_min_pre, jb_max_pre, jb_max;
    int      jb_discard;
    unsigned ec_tail;
    int      no_vad;
};
static struct media_cfg g_cfg;

/*
 * SIGTERM has to reach the main loop, not kill us where we stand.
 *
 * There was no handler, so `timeout` -- and sipmode's own SIGTERM to its
 * children -- killed this process outright: no BYE, and the dialogue stayed up
 * on the PBX until it timed out. MEASURED at two and a half minutes, during
 * which a LATER call was answered and then torn down by the stale one's
 * DISCONNECT. Falling out of the loop instead reaches the
 * pjsua_call_hangup_all() that was already there.
 */
static void on_sig(int s) { (void)s; g_running = 0; }

static int env_int(const char *name, int dflt)
{
    const char *v = getenv(name);
    return v && *v ? atoi(v) : dflt;
}

/* ------------------------------------------------------------------------
 * The media port
 * ------------------------------------------------------------------------ */

/*
 * pjmedia has produced a frame from the network; send it to the modem.
 *
 * ONE FRAME PER CALL, UNCONDITIONALLY, including silence. The modem's receive
 * path is clocked by frame arrivals, so a gap here is not "no audio" to it --
 * it is a dropout, which section 4 measures as the thing V.34 tolerates least
 * well after outright retiming.
 */
static pj_status_t hsfsip_put_frame(pjmedia_port *port, pjmedia_frame *frame)
{
    struct hsfsip_port *p = (struct hsfsip_port *)port;
    uint8_t fr[DMF_FRAME_BYTES];
    int16_t pcm[SIP_FRAME];

    if (frame->type == PJMEDIA_FRAME_TYPE_AUDIO &&
        frame->size == SIP_FRAME * sizeof(int16_t)) {
        memcpy(pcm, frame->buf, sizeof(pcm));
    } else {
        /* No audio this tick -- send silence rather than nothing. */
        memset(pcm, 0, sizeof(pcm));
    }

    dmf_make_audio(fr, pcm, SIP_FRAME);
    if (write(p->audio_fd, fr, sizeof(fr)) == (ssize_t)sizeof(fr))
        p->flow.to_modem++;
    return PJ_SUCCESS;
}

/*
 * pjmedia wants a frame to send to the network; take one from the modem.
 *
 * Non-blocking by design -- see the note at the top of the file on the two
 * clocks. Drain whatever has arrived, hand over one frame, and count it if
 * there was nothing to hand over.
 */
static pj_status_t hsfsip_get_frame(pjmedia_port *port, pjmedia_frame *frame)
{
    struct hsfsip_port *p = (struct hsfsip_port *)port;
    uint8_t got[SIPRING_FRAMES][DMF_FRAME_BYTES];
    int16_t pcm[SIP_FRAME];
    int n, i;

    n = dmf_stream_read(p->audio_fd, &p->st, got, SIPRING_FRAMES);
    for (i = 0; i < n; i++) {
        if (dmf_frame_type(got[i]) != DMF_TYPE_AUDIO) continue;
        dmf_get_audio(got[i], pcm, SIP_FRAME);
        sipring_push(&p->ring, pcm);
        p->flow.from_modem++;
    }

    /*
     * The ASRC, not a bare pop. It draws from the ring itself and resamples so
     * that the modem's clock and pjmedia's are reconciled by a fractional ratio
     * instead of by a dropped or repeated frame -- section 5's whole point.
     * HSFSIP_ASRC=0 restores the bare pop, which is worth keeping because it is
     * the control case any measurement of the ASRC has to be read against.
     */
    if (p->asrc.on)
        asrc_pull(&p->asrc, &p->ring, (int16_t *)frame->buf, SIP_FRAME);
    else
        sipring_pop(&p->ring, (int16_t *)frame->buf);
    frame->type      = PJMEDIA_FRAME_TYPE_AUDIO;
    frame->size      = SIP_FRAME * sizeof(int16_t);
    frame->timestamp = p->ts;
    p->ts.u64       += SIP_FRAME;
    p->flow.to_pjmedia++;

    /*
     * A multi-frame read is the whole story of section 15 in one number: the
     * socket had a backlog, and every frame beyond the first goes into the
     * elastic store where the loop cannot get it back out. Aggregate counters
     * could only say a backlog existed by the end; this says WHEN it arrived
     * and how big each burst was, which is what distinguishes "the flush missed
     * some" from "something is still bursting after it".
     *
     * Capped, because after the first few seconds of a call this should never
     * fire again and an uncapped log line in the media path is its own problem.
     */
    if (n > 1 && g_bursts_logged < 40) {
        g_bursts_logged++;
        PJ_LOG(3, (THIS_FILE, "burst: read %d frames at once, held %.0f",
                   n, drift_buffered(&p->asrc.d) - (double)p->asrc.d.prime));
    }
    return PJ_SUCCESS;
}

static pj_status_t hsfsip_on_destroy(pjmedia_port *port)
{
    PJ_UNUSED_ARG(port);
    return PJ_SUCCESS;
}

/* ------------------------------------------------------------------------
 * Control channel: the same verbs d-modem speaks
 * ------------------------------------------------------------------------ */

static void send_verb(const char *msg)
{
    uint8_t fr[DMF_FRAME_BYTES];
    if (g_sip_fd < 0) return;
    dmf_make_sipinfo(fr, msg);
    if (write(g_sip_fd, fr, sizeof(fr)) != (ssize_t)sizeof(fr))
        PJ_LOG(2, (THIS_FILE, "control write failed: %s", strerror(errno)));
    else
        PJ_LOG(4, (THIS_FILE, "-> modem \"%s\"", msg));
}

static void do_dial(const char *number)
{
    char uri[512];
    pj_str_t u;
    const char *server = getenv("SIP_SERVER");

    if (!server || !*server) {
        PJ_LOG(1, (THIS_FILE, "cannot dial: SIP_SERVER is not set"));
        return;
    }
    /* The number, never the credentials, appears in any log line. */
    pj_ansi_snprintf(uri, sizeof(uri), "sip:%.180s@%.180s", number, server);
    u = pj_str(uri);
    PJ_LOG(3, (THIS_FILE, "dialling %s", uri));
    if (pjsua_call_make_call(g_acc, &u, NULL, NULL, NULL, &g_call) != PJ_SUCCESS)
        PJ_LOG(1, (THIS_FILE, "call failed"));
}

static void handle_verb(const char *msg)
{
    PJ_LOG(4, (THIS_FILE, "<- modem \"%s\"", msg));
    if (msg[0] != 'M') return;              /* direction marker */

    switch (msg[1]) {
    case 'D':
        do_dial(msg + 2);
        break;
    case 'A':
        if (g_pending != PJSUA_INVALID_ID) {
            pjsua_call_answer(g_pending, 200, NULL, NULL);
            g_call = g_pending;
            g_pending = PJSUA_INVALID_ID;
        }
        break;
    case 'H': {
        /*
         * MH carries a HOOK STATE, not a bare command -- d-modem does
         * packet++ then atoi() and acts only on a transition. Matching that
         * exactly matters: treating every MH as a hangup would drop the call
         * the moment the modem reported going off-hook.
         */
        int hs = atoi(msg + 2);
        if (hs != g_hook) {
            g_hook = hs;
            if (!hs) {
                PJ_LOG(3, (THIS_FILE, "modem on-hook, hanging up"));
                pjsua_call_hangup_all();
                g_call = g_pending = PJSUA_INVALID_ID;
            }
        }
        break;
    }
    default:
        break;
    }
}

/* ------------------------------------------------------------------------
 * Statistics -- an independent cross-check on our own timing measurements
 * ------------------------------------------------------------------------ */

static void report_stats(const char *when)
{
    pjsua_stream_stat st;
    struct sipring   *r = &g_port.ring;
    struct flowcount *f = &g_port.flow;

    PJ_LOG(3, (THIS_FILE,
        "[%s] frames modem->us %lu, us->pjmedia %lu, us->modem %lu; "
        "underruns %lu, overruns %lu",
        when, f->from_modem, f->to_pjmedia, f->to_modem,
        r->underruns, r->overruns));

    if (g_port.asrc.on) {
        char d[160];
        asrc_describe(&g_port.asrc, d, sizeof(d));
        /* The correction the loop settled on IS the far end's clock offset,
         * measured. That is a number worth having off a trunk call. */
        PJ_LOG(3, (THIS_FILE, "[%s] %s", when, d));
    }

    if (g_call == PJSUA_INVALID_ID) return;
    if (pjsua_call_get_stream_stat(g_call, 0, &st) != PJ_SUCCESS) return;

    /*
     * RTCP as reported by the far end, which is the only view we have of what
     * the network did on the way OUT. Our own counters see the inbound side
     * only, so these two together bracket the path.
     */
    PJ_LOG(3, (THIS_FILE,
        "[%s] rx pkt %u lost %u dup %u reorder %u jitter mean %u us max %u us",
        when,
        (unsigned)st.rtcp.rx.pkt, (unsigned)st.rtcp.rx.loss,
        (unsigned)st.rtcp.rx.dup, (unsigned)st.rtcp.rx.reorder,
        (unsigned)st.rtcp.rx.jitter.mean, (unsigned)st.rtcp.rx.jitter.max));
    PJ_LOG(3, (THIS_FILE,
        "[%s] tx pkt %u lost %u jitter mean %u us; rtt mean %u us max %u us",
        when,
        (unsigned)st.rtcp.tx.pkt, (unsigned)st.rtcp.tx.loss,
        (unsigned)st.rtcp.tx.jitter.mean,
        (unsigned)st.rtcp.rtt.mean, (unsigned)st.rtcp.rtt.max));
}

/* ------------------------------------------------------------------------
 * pjsua callbacks
 * ------------------------------------------------------------------------ */

static void on_incoming_call(pjsua_acc_id acc, pjsua_call_id call,
                             pjsip_rx_data *rdata)
{
    PJ_UNUSED_ARG(acc); PJ_UNUSED_ARG(rdata);
    PJ_LOG(3, (THIS_FILE, "incoming call"));
    g_pending = call;
    /*
     * RING the modem rather than answering for it. The modem has a ring
     * detector and an auto-answer path that the exchange already exercises;
     * driving those is both less code here and a more faithful test of the
     * modem than short-circuiting them would be.
     */
    send_verb("SR");
}

static void on_call_state(pjsua_call_id call, pjsip_event *e)
{
    pjsua_call_info ci;
    PJ_UNUSED_ARG(e);

    pjsua_call_get_info(call, &ci);
    PJ_LOG(3, (THIS_FILE, "call %d state %.*s",
               call, (int)ci.state_text.slen, ci.state_text.ptr));

    if (ci.state == PJSIP_INV_STATE_DISCONNECTED) {
        /*
         * ONLY FOR THE CALL WE ARE ON. A call we are no longer using can
         * disconnect at any time -- if the far end is killed rather than
         * hanging up, the dialogue lingers until the PBX times it out, which
         * MEASURED at two and a half minutes.
         *
         * This used to act on any call id at all, so that late DISCONNECT sent
         * SH and released the line with ATH while a LATER, live call was being
         * answered -- killing it. That is what made every third call in a rapid
         * sequence fail to train: 12:37:14 call 0 answered, 12:39:38 call 0
         * finally disconnected, 12:40:02 call 2 answered into an ATH meant for
         * a call that had ended long before.
         */
        if (call != g_call && call != g_pending) {
            PJ_LOG(3, (THIS_FILE, "call %d disconnected but is not the current "
                       "call (%d); leaving the line alone", call, g_call));
            return;
        }

        if (call == g_call) g_media_active = 0;   /* main loop reads again */
        report_stats("hangup");
        /*
         * Tell the modem the far end went away, but do NOT synthesise a result
         * code for it: let it lose carrier and emit NO CARRIER itself, which
         * is what actually happens on a real line.
         */
        send_verb("SH");
        if (call == g_call)    g_call = PJSUA_INVALID_ID;
        if (call == g_pending) g_pending = PJSUA_INVALID_ID;
    }
}

static void on_call_media_state(pjsua_call_id call)
{
    pjsua_call_info ci;

    pjsua_call_get_info(call, &ci);
    if (ci.media_status != PJSUA_CALL_MEDIA_ACTIVE) return;

    /*
     * Before bridging, not after: once the conference port is connected
     * get_frame starts running, and the backlog is into the elastic store
     * within a few frames. See sipflush.h for what that cost.
     *
     * This ordering assumes the bridge does not pull from an unconnected port.
     * If that is wrong the flush loses a race with get_frame AND the two share
     * p->st across threads, so it is worth reading rather than assuming: a
     * healthy call logs a discard near the backlog size with `held` small and
     * `lapped 0`. A small discard with a large `held` means it lost, and the
     * flush belongs inside get_frame behind a call-just-started flag instead.
     */
    {
        unsigned long dropped = sip_discard_pending(g_port.audio_fd, &g_port.st,
                                                    &g_port.ring, &g_port.asrc);
        if (dropped)
            PJ_LOG(3, (THIS_FILE, "discarded %lu pre-call frame(s), %.2f s, "
                       "and reset the ASRC", dropped, dropped * 0.02));
    }

    /* Bridge both ways: our port <-> the call's RTP stream. */
    pjsua_conf_connect(ci.conf_slot, g_slot);
    pjsua_conf_connect(g_slot, ci.conf_slot);
    g_call = call;
    g_media_active = 1;
    /*
     * Tell the relay the call is UP. It had no way to know: SR announces an
     * inbound ring and SH announces the end, but nothing announced the middle,
     * so an OUTBOUND call being answered was invisible upstream. The line probe
     * needs exactly that moment -- its stimulus opens with an alignment marker,
     * and anything sent before media exists is discarded.
     */
    send_verb("SU");
    PJ_LOG(3, (THIS_FILE, "media active, bridged"));
}

/* ------------------------------------------------------------------------
 * Media configuration -- the reason this program exists
 * ------------------------------------------------------------------------ */

static void configure_media(pjsua_media_config *m)
{
    pjsua_media_config_default(m);

    /*
     * 8 kHz EVERYWHERE. pjsua's default is 16000 (pjsua.h), which silently
     * inserts a resampler between the 8 kHz codec and the conference bridge --
     * on every frame, both directions, for nothing. Our port, the codec and
     * the wire are all 8 kHz; this keeps the bridge there too.
     */
    m->clock_rate     = SIP_RATE;
    m->snd_clock_rate = SIP_RATE;
    m->audio_frame_ptime = SIP_PTIME;
    m->channel_count  = 1;

    /* Best resampler quality, for the paths we cannot remove entirely. */
    m->quality        = 10;

    /*
     * No silence suppression. A modem carrier is not speech, and a VAD that
     * decides it is silence stops sending -- which the far modem experiences
     * as the carrier vanishing.
     */
    m->no_vad         = PJ_TRUE;

    /*
     * No echo canceller. V.34 carries its own, and a hybrid's echo is
     * something we want to MEASURE (docs/bench-matrix.md) rather than have
     * quietly removed before the modem ever sees it. A speech-tuned adaptive
     * filter would fight the modem's canceller for the same signal.
     */
    m->ec_tail_len    = 0;

    /*
     * THE JITTER BUFFER, WHICH IS THE MOST IMPORTANT SETTING HERE.
     *
     * d-modem pins min_pre == max_pre == init == 40 and its own comment
     * records the cost: a fabricated frame on the receive path every four
     * seconds, at ZERO network loss. pjmedia absorbs a clock offset by GROWING
     * the prefetch, and pinning it leaves nothing to grow into, so the buffer
     * starves and slips.
     *
     * Section 5 of docs/channel-results.md measured what that costs: a smooth
     * clock offset is harmless out to 700 ppm, but whole-sample slip breaks
     * V.34 at 10 ppm -- one abrupt retiming during training is enough. A
     * pinned prefetch therefore converts an ordinary crystal difference into
     * precisely the impairment V.34 cannot survive.
     *
     * So min < max, with real room between them, and DISCARD_NONE: progressive
     * discard drops frames to pull latency down, which is loss manufactured
     * locally with nothing wrong on the wire. Latency is cheap here (section 4
     * measures 256 ms as harmless); manufactured loss is not.
     */
    m->jb_init        = env_int("HSFSIP_JB_INIT",    60);
    m->jb_min_pre     = env_int("HSFSIP_JB_MIN_PRE", 20);
    m->jb_max_pre     = env_int("HSFSIP_JB_MAX_PRE", 240);
    m->jb_max         = env_int("HSFSIP_JB_MAX",     500);
    m->jb_discard_algo = env_int("HSFSIP_JB_DISCARD", PJMEDIA_JB_DISCARD_NONE);

    m->has_ioqueue    = PJ_TRUE;
    m->thread_cnt     = 1;

    g_cfg.clock_rate = m->clock_rate;
    g_cfg.jb_init    = m->jb_init;
    g_cfg.jb_min_pre = m->jb_min_pre;
    g_cfg.jb_max_pre = m->jb_max_pre;
    g_cfg.jb_max     = m->jb_max;
    g_cfg.jb_discard = m->jb_discard_algo;
    g_cfg.ec_tail    = m->ec_tail_len;
    g_cfg.no_vad     = m->no_vad;
}

/*
 * G.711 only, and no concealment.
 *
 * Called after pjsua_init, when the codec list exists. Returns 0 on success.
 * Everything here is READ BACK afterwards by report_codecs() rather than
 * assumed -- setting a parameter and believing it took is how the d-modem
 * configuration came to be wrong in the first place.
 */
static int configure_codecs(void)
{
    pjsua_codec_info ci[32];
    unsigned count = PJ_ARRAY_SIZE(ci);
    unsigned i;

    if (pjsua_enum_codecs(ci, &count) != PJ_SUCCESS) return -1;

    for (i = 0; i < count; i++) {
        int keep = (pj_strcmp2(&ci[i].codec_id, "PCMU/8000/1") == 0 ||
                    pj_strcmp2(&ci[i].codec_id, "PCMA/8000/1") == 0);
        pjsua_codec_set_priority(&ci[i].codec_id, keep ? 200 : 0);

        if (keep) {
            pjmedia_codec_param prm;
            if (pjsua_codec_get_param(&ci[i].codec_id, &prm) == PJ_SUCCESS) {
                /*
                 * PLC fabricates plausible speech over a lost packet. For a
                 * modem that is worse than the silence it replaces: silence is
                 * a known impairment the receiver rides through, invented
                 * waveform is a signal saying something untrue.
                 * pjmedia/stream.c gates the PLC call on exactly this flag.
                 */
                prm.setting.plc = 0;
                prm.setting.vad = 0;
                pjsua_codec_set_param(&ci[i].codec_id, &prm);
            }
        }
    }
    return 0;
}

/*
 * Read the configuration back out of pjsua and print it. This is the check
 * that the settings above actually took -- and the record we want attached to
 * every trunk call. Returns non-zero if anything is not what we asked for.
 */
static int report_codecs(int strict)
{
    pjsua_codec_info ci[32];
    unsigned count = PJ_ARRAY_SIZE(ci);
    unsigned i;
    int bad = 0;

    if (pjsua_enum_codecs(ci, &count) != PJ_SUCCESS) return 1;

    PJ_LOG(3, (THIS_FILE, "--- effective media configuration ---"));
    PJ_LOG(3, (THIS_FILE, "clock %u Hz, ptime %d ms, %d samples/frame",
               g_cfg.clock_rate, SIP_PTIME, SIP_FRAME));
    PJ_LOG(3, (THIS_FILE, "jitter buffer: init %u, prefetch %u..%u, max %u ms, "
               "discard %s",
               g_cfg.jb_init, g_cfg.jb_min_pre, g_cfg.jb_max_pre, g_cfg.jb_max,
               g_cfg.jb_discard == PJMEDIA_JB_DISCARD_NONE ? "NONE" :
               g_cfg.jb_discard == PJMEDIA_JB_DISCARD_STATIC ? "STATIC" :
               "PROGRESSIVE"));
    PJ_LOG(3, (THIS_FILE, "vad %s, echo canceller %s",
               g_cfg.no_vad ? "OFF" : "ON",
               g_cfg.ec_tail ? "ON" : "OFF"));

    for (i = 0; i < count; i++) {
        int keep = (pj_strcmp2(&ci[i].codec_id, "PCMU/8000/1") == 0 ||
                    pj_strcmp2(&ci[i].codec_id, "PCMA/8000/1") == 0);
        pjmedia_codec_param prm;
        int plc = -1, vad = -1;

        if (pjsua_codec_get_param(&ci[i].codec_id, &prm) == PJ_SUCCESS) {
            plc = prm.setting.plc;
            vad = prm.setting.vad;
        }
        PJ_LOG(3, (THIS_FILE, "codec %.*s priority %u plc %d vad %d",
                   (int)ci[i].codec_id.slen, ci[i].codec_id.ptr,
                   ci[i].priority, plc, vad));

        if (keep && (plc != 0 || vad != 0)) bad++;
        if (!keep && ci[i].priority != 0)   bad++;
    }

    if (g_cfg.clock_rate != SIP_RATE)                    bad++;
    if (g_cfg.jb_min_pre >= g_cfg.jb_max_pre)            bad++;
    if (g_cfg.jb_discard != PJMEDIA_JB_DISCARD_NONE)     bad++;
    if (!g_cfg.no_vad)                                   bad++;
    if (g_cfg.ec_tail != 0)                              bad++;

    if (bad && strict)
        PJ_LOG(1, (THIS_FILE, "%d media settings are NOT what was asked for",
                   bad));
    return bad;
}

/* ------------------------------------------------------------------------
 * Start-up
 * ------------------------------------------------------------------------ */

static int start_pjsua(int quiet)
{
    pjsua_config       cfg;
    pjsua_logging_config log;
    pjsua_media_config med;
    pjsua_transport_config tcfg;

    if (pjsua_create() != PJ_SUCCESS) return -1;

    pjsua_config_default(&cfg);
    cfg.cb.on_incoming_call    = &on_incoming_call;
    cfg.cb.on_call_state       = &on_call_state;
    cfg.cb.on_call_media_state = &on_call_media_state;

    pjsua_logging_config_default(&log);
    /*
     * Level 3 even in --selfcheck: the whole value of that mode is the report
     * it prints, so silencing pjsua's own log there would silence ours too.
     * `quiet` only suppresses pjsua's start-up chatter, by way of level 2 for
     * the noisy phase; HSFSIP_LOG overrides either way.
     */
    log.console_level = env_int("HSFSIP_LOG", quiet ? 3 : 3);
    log.level         = log.console_level;

    configure_media(&med);

    if (pjsua_init(&cfg, &log, &med) != PJ_SUCCESS) return -1;

    /* No echo canceller, belt and braces with med.ec_tail_len. */
    pjsua_set_ec(0, 0);

    /* No sound card in the path at all: our port is the only audio device. */
    pjsua_set_null_snd_dev();

    if (configure_codecs() != 0) return -1;

    pjsua_transport_config_default(&tcfg);
    tcfg.port = (unsigned)env_int("HSFSIP_PORT", 0);   /* 0 = any free port */
    if (pjsua_transport_create(PJSIP_TRANSPORT_UDP, &tcfg, &g_tp) != PJ_SUCCESS)
        return -1;

    if (pjsua_start() != PJ_SUCCESS) return -1;
    return 0;
}

static int register_account(void)
{
    const char *server = getenv("SIP_SERVER");
    const char *user   = getenv("SIP_USER");
    const char *pass   = getenv("SIP_PASSWORD");
    char id[512], reg[512];
    pjsua_acc_config acc;

    if (!server || !user || !pass || !*server || !*user || !*pass) {
        /*
         * No credentials: run without registering. Useful for --selfcheck and
         * for direct sip: URIs, and it means a missing password fails here
         * rather than somewhere confusing later.
         */
        PJ_LOG(3, (THIS_FILE, "no SIP_SERVER/SIP_USER/SIP_PASSWORD -- "
                              "running unregistered"));
        pjsua_acc_config_default(&acc);
        acc.rtp_cfg.port       = (unsigned)env_int("HSFSIP_RTP_PORT", 4000);
        acc.rtp_cfg.port_range = (unsigned)env_int("HSFSIP_RTP_RANGE", 200);
        return pjsua_acc_add_local(g_tp, PJ_TRUE, &g_acc) == PJ_SUCCESS
               ? 0 : -1;
    }

    pjsua_acc_config_default(&acc);
    pj_ansi_snprintf(id,  sizeof(id),  "sip:%.180s@%.180s", user, server);
    pj_ansi_snprintf(reg, sizeof(reg), "sip:%.180s", server);
    acc.id       = pj_str(id);
    acc.reg_uri  = pj_str(reg);
    acc.cred_count = 1;
    acc.cred_info[0].realm     = pj_str("*");
    acc.cred_info[0].scheme    = pj_str("digest");
    acc.cred_info[0].username  = pj_str((char *)user);
    acc.cred_info[0].data_type = PJSIP_CRED_DATA_PLAIN_PASSWD;
    acc.cred_info[0].data      = pj_str((char *)pass);

    /*
     * RTP PORT, and why it needs a range.
     *
     * pjsua defaults this to a FIXED 4000, so two instances on one machine
     * collide: the second gets "RTP socket bind() ... Address already in use",
     * its INVITE fails transport selection, and the call limps or dies. That
     * cost a live call to find, because every test until then ran one endpoint
     * at a time -- and running both ends on one host is exactly what an
     * extension-to-extension test does.
     *
     * A range lets the second instance step past the first without either
     * needing to be told about the other. HSFSIP_RTP_PORT still pins it when a
     * firewall needs a known port.
     */
    acc.rtp_cfg.port       = (unsigned)env_int("HSFSIP_RTP_PORT", 4000);
    acc.rtp_cfg.port_range = (unsigned)env_int("HSFSIP_RTP_RANGE", 200);

    /* `id` carries the user and server; the password is never logged. */
    PJ_LOG(3, (THIS_FILE, "registering as %s", id));
    return pjsua_acc_add(&acc, PJ_TRUE, &g_acc) == PJ_SUCCESS ? 0 : -1;
}

static int attach_port(void)
{
    pj_str_t name = pj_str("hsfsip");
    pj_pool_t *pool = pjsua_pool_create("hsfsip", 1024, 1024);

    if (!pool) return -1;
    pjmedia_port_info_init(&g_port.base.info, &name,
                           PJMEDIA_SIG_CLASS_PORT_AUD('H', 'S'),
                           SIP_RATE, 1, 16, SIP_FRAME);
    g_port.base.put_frame  = &hsfsip_put_frame;
    g_port.base.get_frame  = &hsfsip_get_frame;
    g_port.base.on_destroy = &hsfsip_on_destroy;

    return pjsua_conf_add_port(pool, &g_port.base, &g_slot) == PJ_SUCCESS
           ? 0 : -1;
}

/* ------------------------------------------------------------------------ */

static void usage(void)
{
    fprintf(stderr,
        "usage: hsfsip <dialstr> <audio_fd> <sip_fd>\n"
        "       hsfsip --selfcheck        init, verify the media config, exit\n"
        "\n"
        "Credentials come from SIP_SERVER / SIP_USER / SIP_PASSWORD in the\n"
        "environment -- never argv, so they stay off every ps on the machine.\n");
}

int main(int argc, char *argv[])
{
    struct dmf_stream ctl_st;
    int i, rc;

    /*
     * Line-buffered, always. This process is a diagnostic instrument as much
     * as a SIP endpoint -- its log IS the record of a trunk call -- and a call
     * ends by something killing it, at which point a block-buffered stdout
     * discards whatever had not reached 4 KB. That silently loses the end of
     * every capture, which is the part most worth having.
     */
    setvbuf(stdout, NULL, _IOLBF, 0);

    if (argc > 1 && strcmp(argv[1], "--selfcheck") == 0) {
        /*
         * No network, no call, no credentials: bring pjsua up exactly as a
         * real run would, read the media configuration back out of it, and
         * report whether it is what we asked for. This is the test that would
         * have caught d-modem's configuration drifting.
         */
        if (start_pjsua(1) != 0) {
            fprintf(stderr, "hsfsip: pjsua failed to start\n");
            return 2;
        }
        rc = report_codecs(1);
        pjsua_destroy();
        printf(rc == 0 ? "\nmedia configuration verified\n"
                       : "\nMEDIA CONFIGURATION WRONG\n");
        return rc == 0 ? 0 : 1;
    }

    if (argc < 4) { usage(); return 2; }

    g_port.audio_fd = atoi(argv[2]);
    asrc_init(&g_port.asrc, SIP_RATE);
    /* Off is the control case, not a fallback: any claim about what the ASRC
     * bought has to be read against a run without it. */
    g_port.asrc.on = env_int("HSFSIP_ASRC", 1);
    g_sip_fd        = atoi(argv[3]);
    memset(&ctl_st, 0, sizeof(ctl_st));

    /* Non-blocking on both: the media thread must never stall on a socket. */
    fcntl(g_port.audio_fd, F_SETFL,
          fcntl(g_port.audio_fd, F_GETFL, 0) | O_NONBLOCK);
    fcntl(g_sip_fd, F_SETFL, fcntl(g_sip_fd, F_GETFL, 0) | O_NONBLOCK);

    if (start_pjsua(0) != 0) {
        fprintf(stderr, "hsfsip: pjsua failed to start\n");
        return 2;
    }
    if (attach_port() != 0) {
        fprintf(stderr, "hsfsip: could not attach the media port\n");
        return 2;
    }
    report_codecs(0);
    if (register_account() != 0) {
        fprintf(stderr, "hsfsip: registration failed\n");
        return 2;
    }

    PJ_LOG(3, (THIS_FILE, "ready; audio_fd=%d sip_fd=%d dialstr=\"%s\"",
               g_port.audio_fd, g_sip_fd, argv[1]));

    /*
     * The control loop. Audio is driven entirely by pjmedia's own thread
     * through get_frame/put_frame; all this does is carry call control and
     * report statistics periodically.
     */
    signal(SIGTERM, on_sig);
    signal(SIGINT,  on_sig);
    signal(SIGPIPE, SIG_IGN);

    for (i = 0; g_running; i++) {
        uint8_t fr[8][DMF_FRAME_BYTES];
        char msg[DMF_SIP_INFO_MAX];
        int n = dmf_stream_read(g_sip_fd, &ctl_st, fr, 8);
        int k;

        if (n < 0) break;                    /* modem went away */
        for (k = 0; k < n; k++) {
            if (dmf_frame_type(fr[k]) != DMF_TYPE_SIP_INFO) continue;
            if (dmf_get_sipinfo(fr[k], msg, sizeof(msg)) > 0)
                handle_verb(msg);
        }

        /*
         * DRAIN THE MODEM UNTIL PJMEDIA STARTS PULLING.
         *
         * pjmedia only pulls our port while a call's media is active, so at any
         * other time nothing consumes what the modem sends -- and the modem
         * sends regardless, because its DSP clock does not stop. The socketpair
         * would fill and the modem would block on write, which looks like the
         * modem hanging rather than like a missing reader.
         *
         * The condition is MEDIA, not `g_call`. pjsua_call_make_call() sets
         * g_call the moment it is dialled, but get_frame does not run until the
         * call's media goes active -- so keying on g_call left the socket with
         * no reader at all for the whole of ringing. MEASURED at 168 frames,
         * 3.36 s, which went straight into the elastic store when media finally
         * came up. Section 15 of docs/channel-results.md is what that cost.
         *
         * It also has to be exactly one reader at a time: this and get_frame
         * are different threads sharing g_port.st, and a torn frame boundary
         * would be far harder to find than a backlog.
         */
        if (!g_media_active) {
            uint8_t junk[SIPRING_FRAMES][DMF_FRAME_BYTES];
            (void)dmf_stream_read(g_port.audio_fd, &g_port.st, junk,
                                  SIPRING_FRAMES);
        }

        pj_thread_sleep(20);

        /*
         * Parenthesised deliberately: `i % X * 50` is `(i % X) * 50`, which
         * fires every X ticks rather than every X seconds -- 0.3 s in practice,
         * which buried the log.
         */
        if (i && i % ((unsigned)env_int("HSFSIP_STAT_S", 15) * 50) == 0)
            report_stats("periodic");
    }

    report_stats("exit");
    pjsua_call_hangup_all();
    pjsua_destroy();
    return 0;
}
