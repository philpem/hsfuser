/*
 * exchange.c - the telephone exchange, as its own process.
 *
 * Spawns one `hsfuser modem` process per line, then sits between them: it
 * relays audio, presents dial tone, rings the called party, and connects the
 * two once both are off-hook. This is the same line model pair.c had, moved
 * out of the modem's address space.
 *
 * Moving it here is the point of the exercise. The driver objects carry
 * module-global state and were written for one card per address space; two
 * instances in one process made every such global an aliasing hazard, and one
 * of them (the V.32 datapump singleton) was a live use-after-free. One modem
 * per process removes the class rather than the instance.
 *
 * It is also the shape the D-modem work needs: this process is where a channel
 * model, or a SIP/RTP transport, or a different peer entirely, gets
 * substituted -- without the modem side knowing.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <math.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "link.h"
#include "dmframe.h"
#include "g711.h"
#include "impair.h"
#include "linemodel.h"
#include "echo.h"
#include "drift.h"
#include "vbt/profile.h"
#include "exchange.h"

#define NLINES 2

#define DIALTONE_F1   350.0
#define DIALTONE_F2   440.0
#define DIALTONE_AMPL 5000.0

/* Ring: one cycle every 3 blocks (24 ms, ~42 Hz) through a 2 s burst every 6 s.
 * The rate matters as much as the cadence -- CRingDetector accepts only if
 * elapsed/cycles falls between 14 and 66 ms. See docs/ring-detection.md. */
#define RING_CYCLE_TICKS   3
#define RING_ON_BLOCKS     250
#define RING_CYCLE_BLOCKS  750

struct line {
    pid_t pid;
    int   audio;
    int   ctl;
    int   offhook;
    int   dialled;          /* first non-silent transmit seen while off-hook */
    double phase[2];
    int16_t last[LINK_BLOCK_SAMPLES];
    /*
     * Frames waiting to be handed to this line, as a QUEUE not a slot.
     *
     * Keeping only "the most recent frame from the peer" silently drops one
     * whenever a line sends two frames before the other sends any -- which
     * happens at random because the two modems pace themselves independently.
     * Losing a frame mid-V.8 makes the answering side miss the CM sync
     * sequence, V.8 negotiation fails, and both ends fall back to V.22bis and
     * never connect. That was an intermittent whole-call failure with no
     * apparent cause, which is exactly what it looked like.
     */
#define FRQ     64
#define FRQ_MAX  3            /* 3 frames = 60 ms of slack */
    int16_t frq[FRQ][DMF_FRAME_8K];
    int frq_head, frq_tail;
    unsigned long frq_drops;
    int   have_last;
    unsigned long rings;
};

static struct line L[NLINES];
static volatile sig_atomic_t stop;

/*
 * Optional: carry the connected audio over the D-modem channel format rather
 * than passing 16 kHz blocks straight across. enc[i] takes line i's transmit
 * down to 8 kHz and packs 324-byte socket_frames; dec[i] unpacks and takes
 * line i's receive back up to 16 kHz. Enabled with HSF_DMCHAN=1.
 *
 * This is a real 8 kHz channel, so expect a lower negotiated rate than the
 * 16 kHz path gives. That is the channel doing its job -- G.711 and SIP impose
 * exactly the same limit.
 */
static int dmchan;
/*
 * Optional G.711 companding at the channel boundary, HSF_COMPAND=alaw|ulaw.
 *
 * This is what an exchange line card really did: sample at 8 ksps and quantise
 * to 8 logarithmic bits for a 64 kbit/s trunk. Applied to the frame payload --
 * one encode/decode per direction, which is one pass through a line card --
 * and NOT to our socket link, which stays linear because that is what
 * D-modem's socket_frame carries.
 */
static int compand;

/* HSF_WIRE=dmframe makes the modem<->exchange link itself carry socket_frames,
 * which is what a real d-modem or slmodemd would be handed. */
static int wire_dmframe;

/*
 * Channel impairments, one object per DIRECTION, applied to what each line
 * sends. That matches chanshim.py's model, where each shim impairs its own
 * transmit -- and it is why we need our own copy at all: as slmodemd's -e
 * child we take the place of the shim that used to impair OUR transmit, so
 * connecting to theirs unmodified would leave one direction clean and quietly
 * half-model the channel.
 *
 * Heap, not stack: the struct carries the delay/jitter ring and is ~64 KB.
 */
static struct impair *imp[NLINES];

/*
 * The line's own frequency response, one per direction. Enabled with
 * CHAN_LINE=1; CHAN_TILT adds a slope on top. Applied BEFORE the impairments
 * and the codec, which is the physical order: the signal crosses the line,
 * picks up noise on the way, and is then companded by the exchange.
 */
static struct linemodel *lmod[NLINES];

/*
 * Smooth clock offset, CHAN_SMOOTH_PPM -- as opposed to impair.c's
 * CHAN_DRIFT_PPM, which slips whole samples. Two endpoints with their own
 * crystals differ continuously, and a receiver that resamples properly sees a
 * frequency offset with no phase jumps. Which of the two an RTP path behaves
 * like is the question that decides whether V.34 can cross it.
 */
static struct drift *dr[NLINES];
static struct vbt_path *pstn_path[NLINES];

/*
 * Echo is per-LINE, not per-direction, because it is a line's own transmit
 * coming back at it. ec[i] remembers what modem i sent and mixes the
 * reflection into what modem i hears.
 */
static struct echo *ec[NLINES];
static struct dmframe enc[NLINES], dec[NLINES];
static unsigned long dm_frames;

static void on_sig(int s) { (void)s; stop = 1; }

static void gen_dialtone(struct line *l, int16_t *rx, unsigned n)
{
    double s1 = 2.0 * M_PI * DIALTONE_F1 / LINK_RATE;
    double s2 = 2.0 * M_PI * DIALTONE_F2 / LINK_RATE;
    for (unsigned i = 0; i < n; i++) {
        double v = DIALTONE_AMPL * (sin(l->phase[0]) + sin(l->phase[1]));
        if (v >  32767.0) v =  32767.0;
        if (v < -32768.0) v = -32768.0;
        rx[i] = (int16_t)v;
        l->phase[0] += s1;
        l->phase[1] += s2;
        if (l->phase[0] > 2 * M_PI) l->phase[0] -= 2 * M_PI;
        if (l->phase[1] > 2 * M_PI) l->phase[1] -= 2 * M_PI;
    }
}

/* Dial tone at the channel's own 8 kHz rate, for frame-relay mode. */
static void gen_dialtone_8k(struct line *l, int16_t *rx, unsigned n)
{
    double s1 = 2.0 * M_PI * DIALTONE_F1 / DMF_RATE_8K;
    double s2 = 2.0 * M_PI * DIALTONE_F2 / DMF_RATE_8K;
    for (unsigned i = 0; i < n; i++) {
        double v = DIALTONE_AMPL * (sin(l->phase[0]) + sin(l->phase[1]));
        if (v >  32767.0) v =  32767.0;
        if (v < -32768.0) v = -32768.0;
        rx[i] = (int16_t)v;
        l->phase[0] += s1;
        l->phase[1] += s2;
        if (l->phase[0] > 2 * M_PI) l->phase[0] -= 2 * M_PI;
        if (l->phase[1] > 2 * M_PI) l->phase[1] -= 2 * M_PI;
    }
}

static int nonzero(const int16_t *p, unsigned n)
{
    for (unsigned i = 0; i < n; i++) if (p[i]) return 1;
    return 0;
}

static int spawn_line(struct line *l, const char *self, const char *role)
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
         * HSF_MODEM_BIN / HSF_MODEM_MODE run a different engine's modem child
         * under this exchange. The link protocol between exchange and child is
         * the same for both builds -- 128-sample blocks on the audio fd and
         * newline verbs on the control fd -- so the newer blob's `newer-modem`
         * mode drops straight in, and the question of whether it can carry V.32
         * can be asked against an exchange that demonstrably does.
         */
        const char *bin  = getenv("HSF_MODEM_BIN");
        const char *mode = getenv("HSF_MODEM_MODE");
        if (bin && *bin) {
            execl(bin, bin, mode && *mode ? mode : "modem",
                  afd, cfd, role, (char *)NULL);
            _exit(127);
        }
        if (wire_dmframe)
            execl(self, self, "modem", afd, cfd, role, "dmframe", (char *)NULL);
        else
            execl(self, self, "modem", afd, cfd, role, (char *)NULL);
        _exit(127);
    }
    close(a[0]); close(c[0]);
    l->pid   = pid;
    l->audio = a[1];
    l->ctl   = c[1];
    return 0;
}

static void service_ctl(struct line *l, int idx)
{
    char msg[64];
    while (link_poll_ctl(l->ctl, msg, sizeof(msg))) {
        if (strcmp(msg, LINK_MSG_OFFHOOK) == 0) {
            l->offhook = 1;
            printf("[exchange] line %d off-hook\n", idx);
        } else if (strcmp(msg, LINK_MSG_ONHOOK) == 0) {
            l->offhook = 0;
            l->dialled = 0;
            printf("[exchange] line %d on-hook\n", idx);
        }
        fflush(stdout);
    }
}

/* ------------------------------------------------------------------------
 * Frame-relay mode.
 *
 * Both modems speak the D-modem socket_frame format and pace themselves at
 * real time, so the exchange has no clock to keep: it just forwards frames and
 * runs the line model. This is also the natural home for a channel model,
 * because the payload here is already at the channel's own 8 kHz rate -- no
 * resampling, no reframing, exactly the samples that would cross a trunk.
 * ------------------------------------------------------------------------ */

struct fr_state {
    uint8_t part[DMF_FRAME_BYTES];
    int     n;
};

/* Read complete frames without blocking; returns count, -1 if peer closed. */
static int fr_drain(int fd, struct fr_state *st,
                    uint8_t out[][DMF_FRAME_BYTES], int maxout)
{
    int got = 0;
    while (got < maxout) {
        struct pollfd p = { .fd = fd, .events = POLLIN };
        if (poll(&p, 1, 0) <= 0 || !(p.revents & POLLIN)) break;
        ssize_t r = read(fd, st->part + st->n, (size_t)(DMF_FRAME_BYTES - st->n));
        if (r == 0) return -1;
        if (r < 0) {
            if (errno == EINTR) continue;
            if (errno == EAGAIN || errno == EWOULDBLOCK) break;
            return -1;
        }
        st->n += (int)r;
        if (st->n == DMF_FRAME_BYTES) {
            memcpy(out[got++], st->part, DMF_FRAME_BYTES);
            st->n = 0;
        }
    }
    return got;
}

static int exchange_run_frames(void)
{
    struct fr_state st[NLINES];
    const struct vbt_profile *selected_profile =
        vbt_profile_find(getenv("VBT_PROFILE"));
    memset(st, 0, sizeof(st));

    struct timespec t0, now;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    unsigned long ring_ms_last = 0;
    unsigned long frames = 0;

    for (int i = 0; i < NLINES; i++) {
        if (selected_profile) {
            pstn_path[i] = calloc(1, sizeof(*pstn_path[i]));
            if (!pstn_path[i]) { fprintf(stderr, "[exchange] out of memory\n"); return 1; }
            vbt_path_init(pstn_path[i], selected_profile, DMF_RATE_8K);
            if (i == 0)
                printf("[exchange] PSTN profile: %s (ETSI loops + A-law)\n",
                       selected_profile->name);
        }
        /* Heap: the delay/jitter ring makes this ~64 KB, too big for stack. */
        imp[i] = calloc(1, sizeof(struct impair));
        if (!imp[i]) { fprintf(stderr, "[exchange] out of memory\n"); return 1; }
        impair_init(imp[i], DMF_RATE_8K);
        impair_env(imp[i], "CHAN_");
        /*
         * Per-direction overlay. CHAN_L0_* degrades what modem 0 SENDS and
         * CHAN_L1_* what modem 1 sends, on top of the shared CHAN_* channel.
         *
         * A real path is rarely symmetric -- one bad hop impairs one direction
         * -- and until this existed the harness could not produce that at all,
         * which also left no way to check which of +MRR's two numbers is the
         * receive rate and which the transmit rate. Every asymmetric result in
         * docs/channel-results.md is read through that answer.
         */
        {
            char pfx[16];
            snprintf(pfx, sizeof(pfx), "CHAN_L%d_", i);
            if (impair_env_overlay(imp[i], pfx) > 0)
                printf("[exchange] modem %d TRANSMIT impaired by %s* "
                       "(asymmetric channel)\n", i, pfx);
        }
        ec[i] = calloc(1, sizeof(struct echo));
        if (!ec[i]) { fprintf(stderr, "[exchange] out of memory\n"); return 1; }
        echo_init(ec[i], DMF_RATE_8K);
        echo_env(ec[i], "CHAN_");
        if (echo_active(ec[i]) && i == 0) {
            char d[128];
            echo_describe(ec[i], d, sizeof(d));
            printf("[exchange] hybrid echo: %s\n", d);
        }
        if (getenv("CHAN_SMOOTH_PPM")) {
            dr[i] = calloc(1, sizeof(struct drift));
            if (!dr[i]) { fprintf(stderr, "[exchange] out of memory\n"); return 1; }
            /* Opposite signs: the two ends are offset from each other, not
             * both from some absolute reference. */
            double ppm = atof(getenv("CHAN_SMOOTH_PPM")) * (i ? -1.0 : 1.0);
            drift_init(dr[i], DMF_RATE_8K, ppm);
            if (i == 0)
                printf("[exchange] smooth clock offset: +/-%.1f ppm\n", fabs(ppm));
        }
        if (getenv("CHAN_LINE")) {
            lmod[i] = calloc(1, sizeof(struct linemodel));
            if (!lmod[i]) { fprintf(stderr, "[exchange] out of memory\n"); return 1; }
            double tilt = getenv("CHAN_TILT") ? atof(getenv("CHAN_TILT")) : 0.0;
            /* CHAN_LINE names the curve: "vg204" for the original, anything
             * else for the one measured on this bench. */
            linemodel_curve(getenv("CHAN_LINE"));
            linemodel_init(lmod[i], DMF_RATE_8K, tilt);
            if (i == 0)
                printf("[exchange] line response: %s, tilt %.1f dB\n",
                       linemodel_curve_name(), tilt);
        }
        if (impair_active(imp[i])) {
            char d[256];
            impair_describe(imp[i], d, sizeof(d));
            printf("[exchange] line %d transmit impairments: %s\n", i, d);
            /*
             * SAY SO LOUDLY IF THEY WILL NOT BE APPLIED.
             *
             * The channel model lives in the frame-relay path, so CHAN_* are
             * silently ignored on the default 16 kHz block wire. Measured:
             * CHAN_SNR=18 gives 33600 without HSF_WIRE=dmframe and 14400 with
             * it. An impairment that is configured, reported, and then not
             * applied is the worst possible failure mode for a measurement --
             * it produces a clean-channel result wearing an impaired label.
             */
        }
    }
    printf("[exchange] frame-relay mode%s\n",
           compand == G711_ALAW ? " (G.711 A-law)"
         : compand == G711_ULAW ? " (G.711 mu-law)" : "");
    fflush(stdout);

    while (!stop) {
        for (int i = 0; i < NLINES; i++) service_ctl(&L[i], i);

        for (int i = 0; i < NLINES; i++) {
            uint8_t fr[8][DMF_FRAME_BYTES];
            int n = fr_drain(L[i].audio, &st[i], fr, 8);
            if (n < 0) { fprintf(stderr, "[exchange] line %d closed\n", i); stop = 1; break; }

            int peer = i ^ 1;
            for (int k = 0; k < n; k++) {
                frames++;
                if (dmf_frame_type(fr[k]) != (int)DMF_TYPE_AUDIO) continue;

                int16_t *tx = (int16_t *)(fr[k] + 4);

                /* First non-silence while off-hook means dialling started, and
                 * a real exchange cuts dial tone on the first digit. */
                if (L[i].offhook && !L[i].dialled) {
                    for (int s2 = 0; s2 < DMF_FRAME_8K; s2++)
                        if (tx[s2]) { L[i].dialled = 1; break; }
                }
                /* Remember line i's own transmit, so its hybrid can reflect it
                 * back later. Pushed here, where the line's transmit is in
                 * hand, and consumed where its receive is assembled. */
                if (echo_active(ec[i]))
                    echo_push(ec[i], tx, DMF_FRAME_8K);

                /* Enqueue for the PEER: this is audio travelling towards it. */
                {
                    struct line *pl = &L[peer];
                    int depth = (pl->frq_tail - pl->frq_head + FRQ) % FRQ;
                    /*
                     * Bounded, i.e. a jitter buffer rather than a queue. The
                     * two modems pace themselves independently, so their frame
                     * rates differ slightly; an unbounded queue grows without
                     * limit and the accumulating delay eventually breaks V.34's
                     * round-trip measurement. Dropping the OLDEST when too deep
                     * bounds the delay and only happens under sustained
                     * mismatch, unlike the single-slot version which dropped
                     * frames at random and broke V.8.
                     */
                    if (depth >= FRQ_MAX) {
                        pl->frq_head = (pl->frq_head + 1) % FRQ;
                        pl->frq_drops++;
                    }
                    memcpy(pl->frq[pl->frq_tail], tx, DMF_FRAME_8K * 2);
                    pl->frq_tail = (pl->frq_tail + 1) % FRQ;
                }

                /*
                 * One frame in from a line earns one frame back to it, which
                 * keeps the flow balanced without the exchange needing a clock.
                 * What it contains is the line model.
                 */
                uint8_t out[DMF_FRAME_BYTES];
                uint32_t type = DMF_TYPE_AUDIO;
                memset(out, 0, sizeof(out));
                memcpy(out, &type, 4);
                int16_t *rxp = (int16_t *)(out + 4);

                if (L[i].offhook && L[peer].offhook) {
                    if (L[i].frq_head != L[i].frq_tail) {
                        memcpy(rxp, L[i].frq[L[i].frq_head], DMF_FRAME_8K * 2);
                        L[i].frq_head = (L[i].frq_head + 1) % FRQ;
                    }   /* else silence: peer has not produced one yet */
                    /* The peer's transmit crossing to us: its impairments,
                     * then the codec, in that order -- the trunk companding
                     * happens after the line, not before it. A lost frame is
                     * already zeroed and still consumes from the ring, so the
                     * call is never skipped. */
                    /* Skip entirely when nothing is configured: the model
                     * always runs the delay/jitter ring, so leaving it in the
                     * path costs latency even with every impairment off. */
                    if (pstn_path[peer])
                        vbt_path_process(pstn_path[peer], rxp, DMF_FRAME_8K);
                    else if (lmod[peer])
                        linemodel_process(lmod[peer], rxp, DMF_FRAME_8K);
                    if (dr[peer]) {
                        drift_push(dr[peer], rxp, DMF_FRAME_8K);
                        drift_pull(dr[peer], rxp, DMF_FRAME_8K);
                    }
                    if (impair_active(imp[peer]))
                        impair_process(imp[peer], rxp, DMF_FRAME_8K);
                    if (compand && !pstn_path[peer])
                        g711_roundtrip(rxp, DMF_FRAME_8K, compand);
                    /*
                     * Echo last, so it is a reflection of what actually went
                     * out on the line rather than of a cleaner copy upstream
                     * of the codec -- a hybrid sits at the far end of all of
                     * it. ec[i] holds line i's own transmit; this frame is
                     * what line i is about to hear.
                     */
                    if (echo_active(ec[i]))
                        echo_apply(ec[i], rxp, DMF_FRAME_8K);
                } else if (L[i].offhook && !L[i].dialled) {
                    gen_dialtone_8k(&L[i], rxp, DMF_FRAME_8K);
                } else {
                    L[i].phase[0] = L[i].phase[1] = 0.0;
                }

                if (link_write_all(L[i].audio, out, DMF_FRAME_BYTES) < 0) {
                    fprintf(stderr, "[exchange] line %d write failed\n", i);
                    stop = 1;
                    break;
                }
            }
        }
        if (stop) break;

        /* Ring cadence from the wall clock: 2 s of ~42 Hz bursts every 6 s. */
        clock_gettime(CLOCK_MONOTONIC, &now);
        unsigned long ms = (now.tv_sec - t0.tv_sec) * 1000UL
                         + (now.tv_nsec - t0.tv_nsec) / 1000000UL;
        if (ms != ring_ms_last && (ms % 24) == 0) {
            ring_ms_last = ms;
            for (int i = 0; i < NLINES; i++) {
                int peer = i ^ 1;
                if (!L[i].offhook && L[peer].offhook && L[peer].dialled
                    && (ms % 6000) < 2000) {
                    L[i].rings++;
                    link_send_ctl(L[i].ctl, LINK_MSG_RING);
                }
            }
        }

        struct timespec nap = { 0, 1000000 };   /* 1 ms */
        nanosleep(&nap, NULL);
    }

    printf("[exchange] frame relay: %lu frames; rings %lu / %lu; "
           "jitter-buffer drops %lu / %lu\n",
           frames, L[0].rings, L[1].rings, L[0].frq_drops, L[1].frq_drops);
    return 0;
}

int exchange_run(const char *self, int max_blocks)
{
    signal(SIGINT, on_sig);
    signal(SIGPIPE, SIG_IGN);

    /* Read configuration BEFORE spawning: wire_dmframe decides the children's
     * argv, so setting it afterwards leaves them speaking a different format
     * from the one the relay expects -- silently, since both sides just stop
     * making sense to each other. */
    dmchan = getenv("HSF_DMCHAN") ? 1 : 0;
    {
        const char *w = getenv("HSF_WIRE");
        wire_dmframe = (w && !strcmp(w, "dmframe"));
    }
    {
        const char *c = getenv("HSF_COMPAND");
        compand = (c && !strcmp(c, "alaw")) ? G711_ALAW
                : (c && !strcmp(c, "ulaw")) ? G711_ULAW : G711_NONE;
    }

    /*
     * SAY SO IF THE CHANNEL MODEL WILL NOT RUN.
     *
     * The model lives entirely in the frame-relay path, so every CHAN_* is
     * silently ignored on the default 16 kHz block wire -- the impairment
     * objects are not even constructed. Measured: CHAN_SNR=18 gives 33600
     * without HSF_WIRE=dmframe and 14400 with it.
     *
     * That is the worst failure mode a measurement rig can have: it produces a
     * clean-channel result wearing an impaired label, with nothing on screen to
     * say so. Cheap to detect, so detect it.
     *
     * stdout rather than stderr, because tools/exchangetest.py sends the
     * child's stderr to DEVNULL -- a warning there would be invisible in
     * exactly the place it is needed.
     */
    if (!wire_dmframe) {
        extern char **environ;
        int n = 0;
        for (char **e = environ; *e; e++)
            if (!strncmp(*e, "CHAN_", 5)) n++;
        if (n) {
            printf("[exchange] *** %d CHAN_* setting(s) IGNORED: the channel "
                   "model only runs on the frame-relay wire.\n"
                   "[exchange] *** Set HSF_WIRE=dmframe, or this is a CLEAN "
                   "channel measurement.\n", n);
            fflush(stdout);
        }
    }

    if (spawn_line(&L[0], self, "originate") != 0 ||
        spawn_line(&L[1], self, "answer") != 0) {
        fprintf(stderr, "exchange: cannot spawn modem processes\n");
        return 1;
    }
    for (int i = 0; i < NLINES; i++) { dmf_init(&enc[i]); dmf_init(&dec[i]); }
    printf("[exchange] line 0 pid %d, line 1 pid %d%s\n", L[0].pid, L[1].pid,
           dmchan ? (compand == G711_ALAW ? "  [8 kHz channel, G.711 A-law]"
                   : compand == G711_ULAW ? "  [8 kHz channel, G.711 mu-law]"
                                          : "  [8 kHz channel, linear]") : "");
    fflush(stdout);

    if (wire_dmframe) {
        int rc = exchange_run_frames();
        for (int i = 0; i < NLINES; i++) {
            close(L[i].audio); close(L[i].ctl);
            if (L[i].pid > 0) kill(L[i].pid, SIGTERM);
        }
        for (int i = 0; i < NLINES; i++) { int s2; if (L[i].pid > 0) waitpid(L[i].pid, &s2, 0); }
        return rc;
    }

    int16_t tx[NLINES][LINK_BLOCK_SAMPLES];
    int16_t rx[NLINES][LINK_BLOCK_SAMPLES];
    unsigned long blocks = 0;

    /*
     * The exchange is the clock for the whole pipeline.
     *
     * The modems are paced by their blocking read on the audio fd, so if we do
     * not pace ourselves the entire chain free-runs at CPU speed. The drivers'
     * own clocks would not mind: since 8762498 they come from the sample count
     * (kstubs.c). What still needs real time is ours: the ring cadence below is
     * taken from the wall clock, and at CPU speed it would no longer match the
     * blocks the ring detector counts. (Before 8762498 the driver timers were
     * wall-clock too: dial-tone timeouts fired early, and the ring detector's
     * milliseconds-per-cycle test could not be satisfied at any cadence.)
     *
     * Absolute deadlines rather than a fixed sleep, so relaying work does not
     * accumulate as drift.
     */
    struct timespec next;
    clock_gettime(CLOCK_MONOTONIC, &next);
    /* Careful with the arithmetic: this is a 32-bit build, so
     * 1000*1000*1000*128 overflows a long. Divide before multiplying. */
    const long BLOCK_NS = (1000L * 1000L * 1000L / LINK_RATE) * LINK_BLOCK_SAMPLES;

    while (!stop && (max_blocks <= 0 || (int)blocks < max_blocks)) {
        /* Collect one transmit block from each line. The read blocks, which is
         * what keeps both modems in step with us and with each other. */
        for (int i = 0; i < NLINES; i++) {
            if (link_read_all(L[i].audio, tx[i], LINK_BLOCK_BYTES) < 0) {
                fprintf(stderr, "[exchange] line %d closed\n", i);
                stop = 1;
            }
        }
        if (stop) break;

        for (int i = 0; i < NLINES; i++) {
            service_ctl(&L[i], i);
            if (L[i].offhook && nonzero(tx[i], LINK_BLOCK_SAMPLES))
                L[i].dialled = 1;       /* a real exchange cuts dial tone here */
            memcpy(L[i].last, tx[i], sizeof(tx[i]));
            L[i].have_last = 1;
        }

        for (int i = 0; i < NLINES; i++) {
            int peer = i ^ 1;

            if (!L[i].offhook && L[peer].offhook && L[peer].dialled) {
                unsigned long ph = blocks % RING_CYCLE_BLOCKS;
                if (ph < RING_ON_BLOCKS && (ph % RING_CYCLE_TICKS) == 0) {
                    L[i].rings++;
                    if (link_send_ctl(L[i].ctl, LINK_MSG_RING) < 0)
                        fprintf(stderr, "[exchange] ring send to %d FAILED\n", i);
                    else if (L[i].rings <= 3)
                        fprintf(stderr, "[exchange] ring -> line %d (#%lu)\n",
                                i, L[i].rings);
                }
            }

            if (L[i].offhook && L[peer].offhook) {
                if (dmchan) {
                    /* peer transmit -> 8 kHz frames -> our receive */
                    uint8_t fr[DMF_FRAME_BYTES];
                    dmf_push_block(&enc[peer], L[peer].last, LINK_BLOCK_SAMPLES);
                    while (dmf_take_frame(&enc[peer], fr)) {
                        if (compand)
                            g711_roundtrip((int16_t *)(fr + 4), DMF_FRAME_8K,
                                           compand);
                        dmf_push_frame(&dec[i], fr);
                        dm_frames++;
                    }
                    dmf_pull_block(&dec[i], rx[i], LINK_BLOCK_SAMPLES);
                } else {
                    memcpy(rx[i], L[peer].last, sizeof(rx[i]));   /* connected */
                }
            } else if (L[i].offhook && !L[i].dialled) {
                gen_dialtone(&L[i], rx[i], LINK_BLOCK_SAMPLES);   /* dial tone */
            } else {
                memset(rx[i], 0, sizeof(rx[i]));                  /* silence   */
                if (!L[i].offhook) L[i].phase[0] = L[i].phase[1] = 0.0;
            }
        }

        for (int i = 0; i < NLINES; i++) {
            if (link_write_all(L[i].audio, rx[i], LINK_BLOCK_BYTES) < 0) {
                fprintf(stderr, "[exchange] line %d closed\n", i);
                stop = 1;
            }
        }
        blocks++;

        next.tv_nsec += BLOCK_NS;
        while (next.tv_nsec >= 1000000000L) {
            next.tv_nsec -= 1000000000L;
            next.tv_sec++;
        }
        clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &next, NULL);
    }

    printf("[exchange] %lu blocks relayed; rings sent: %lu / %lu\n",
           blocks, L[0].rings, L[1].rings);
    if (dmchan)
        printf("[exchange] D-modem channel: %lu frames, underruns %lu / %lu\n",
               dm_frames, dec[0].underruns, dec[1].underruns);
    for (int i = 0; i < NLINES; i++) {
        close(L[i].audio);
        close(L[i].ctl);
        if (L[i].pid > 0) kill(L[i].pid, SIGTERM);
    }
    for (int i = 0; i < NLINES; i++) {
        int st;
        if (L[i].pid > 0) waitpid(L[i].pid, &st, 0);
    }
    return 0;
}
