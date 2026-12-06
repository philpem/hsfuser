/*
 * modemlink.c - the hwloop transport for a modem running in its own process.
 *
 * Two wire modes:
 *
 *   RAW      our own format: 128-sample 16 kHz blocks, one written and one
 *            read per tick. Used between our own modem and exchange processes.
 *
 *   DMFRAME  the D-modem fork's format: 324-byte socket_frames carrying 160
 *            samples S16LE at 8 kHz. Used to talk to a real d-modem or
 *            slmodemd.
 *
 * The pacing differs between them, and that is the substantive part.
 *
 * In RAW mode exactly one block goes out and one comes back per tick, so
 * blocking on the read keeps us in step for free and the exchange is the clock.
 *
 * In DMFRAME mode the rates do not line up -- two frames per five blocks -- so
 * there is nothing to block on tick by tick. Nor does the peer have a clock:
 * slmodemd simply selects, reads a frame, processes it and writes one back, as
 * fast or as slow as it is fed. So in DMFRAME mode WE are the clock, the caller
 * paces on absolute deadlines, and frame I/O is non-blocking with the FIFO
 * absorbing the mismatch.
 *
 * The driver's clock is the sample count (kstubs.c), so real time is only how
 * fast we move audio, not what the driver believes. HSF_UNPACED (DMFRAME only)
 * drops the deadline and instead waits, each block, for the peer's replies to
 * the frames sent in earlier blocks: what a paced run has by then, since a
 * reply comes back within the 8 ms but after the block that sent its frame has
 * already read. A peer that answers each frame with one (slmodemd,
 * hsf_bench.py) then gets the same round trip either way, at whatever speed
 * the two of us can run.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <math.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#include "hwloop.h"
#include "link.h"
#include "dmframe.h"
#include "line_echo.h"
#include "modemlink.h"

static int g_audio_fd = -1;
static int g_ctl_fd   = -1;
static int g_offhook  = -1;      /* last state reported, -1 = never */
static int g_dead;
static int g_mode = MODEMLINK_RAW;
/* HSF_NOCTL: peer's control channel speaks a format we do not, so ignore it. */
static int g_noctl;
/* HSF_UNPACED: no 8 ms deadline; wait for the peer's replies instead. */
static int g_unpaced;
#define UNPACED_WAIT_MS 2000
static int g_originator;
static int g_started_transmitting;
static double g_dial_phase[2];

/* One echo model per modem process. The caller publishes the training gate
 * before the transport runs. Release the model when the modem goes on-hook. */
static int g_line_echo_enabled;
static int g_line_echo_training;
static struct line_echo g_line_echo;

static struct dmframe g_dm;
/* Partial-frame accumulator: a stream socket may split a 324-byte frame, and
 * treating a short read as fatal (as d-modem's own get_frame does) is a bug we
 * should not copy. */
static uint8_t g_part[DMF_FRAME_BYTES];
static int     g_part_n;

unsigned long modemlink_blocks;
unsigned long modemlink_rings;
int modemlink_answer_req;   /* ANSWER seen; main.c issues the ATA */
int modemlink_hangup_req;   /* HANGUP seen; main.c issues the ATH */
unsigned long modemlink_tx_nz, modemlink_rx_nz;
unsigned long modemlink_rx_underruns;
unsigned long modemlink_frames_in, modemlink_frames_out;

/* The direct Smart Link adapter is an exchange as well as a wire converter:
 * the HSF dialler refuses to send its digits into silence. Its native
 * exchange supplies 350 + 440 Hz from off-hook until the first transmit
 * block; provide the identical local condition here, then get out of the
 * way before modem audio begins. */
static void dmf_dialtone(int16_t *rx, unsigned n)
{
    const double s1 = 2.0 * M_PI * 350.0 / 16000.0;
    const double s2 = 2.0 * M_PI * 440.0 / 16000.0;
    unsigned i;

    for (i = 0; i < n; i++) {
        double v = 5000.0 * (sin(g_dial_phase[0]) + sin(g_dial_phase[1]));
        rx[i] = (int16_t)v;
        g_dial_phase[0] += s1;
        g_dial_phase[1] += s2;
        if (g_dial_phase[0] > 2.0 * M_PI) g_dial_phase[0] -= 2.0 * M_PI;
        if (g_dial_phase[1] > 2.0 * M_PI) g_dial_phase[1] -= 2.0 * M_PI;
    }
}

/* Drain whatever complete frames are available, without blocking. */
static void read_frames(void)
{
    for (;;) {
        struct pollfd p = { .fd = g_audio_fd, .events = POLLIN };
        if (poll(&p, 1, 0) <= 0 || !(p.revents & POLLIN)) return;

        ssize_t r = read(g_audio_fd, g_part + g_part_n,
                         (size_t)(DMF_FRAME_BYTES - g_part_n));
        if (r == 0) { g_dead = 1; return; }
        if (r < 0) {
            if (errno == EINTR) continue;
            if (errno == EAGAIN || errno == EWOULDBLOCK) return;
            g_dead = 1;
            return;
        }
        g_part_n += (int)r;
        if (g_part_n == DMF_FRAME_BYTES) {
            g_part_n = 0;
            modemlink_frames_in++;
            dmf_push_frame(&g_dm, g_part);
        }
    }
}

/*
 * HSF_UNPACED: block until the first `due` frames we sent have been answered --
 * those of the earlier blocks. Waiting for this block's own frame as well would
 * take a tick off the round trip (measured: 600 samples against 663 paced). A
 * peer that stops answering ends the link rather than hanging us.
 */
static void await_replies(unsigned long due)
{
    while (!g_dead && modemlink_frames_in < due) {
        struct pollfd p = { .fd = g_audio_fd, .events = POLLIN };
        int r = poll(&p, 1, UNPACED_WAIT_MS);
        if (r < 0) {
            if (errno == EINTR) continue;
            g_dead = 1;
            return;
        }
        if (r == 0) {
            fprintf(stderr, "modemlink: no reply frame in %d ms (HSF_UNPACED)\n",
                    UNPACED_WAIT_MS);
            g_dead = 1;
            return;
        }
        if (!(p.revents & POLLIN)) {    /* hung up or failed with nothing to read */
            g_dead = 1;
            return;
        }
        read_frames();
    }
}

/* The Smart Link exec interface's second fd is a SOCK_DGRAM transport of
 * socket_frame/SIP_INFO packets, not our normal newline-delimited control
 * protocol.  Keep this translation here, beside the audio-frame adapter: the
 * modem side must see an ordinary ring/answer request, while slmodemd must see
 * the two SIP verbs it actually implements. */
static int dmf_send_sipinfo(const char *msg)
{
    uint8_t fr[DMF_FRAME_BYTES];
    ssize_t n;

    dmf_make_sipinfo(fr, msg);
    do {
        n = send(g_ctl_fd, fr, sizeof(fr), MSG_NOSIGNAL);
    } while (n < 0 && errno == EINTR);
    return n == (ssize_t)sizeof(fr) ? 0 : -1;
}

static void dmf_read_sipinfo(void)
{
    for (;;) {
        struct pollfd p = { .fd = g_ctl_fd, .events = POLLIN };
        uint8_t fr[DMF_FRAME_BYTES];
        char msg[DMF_SIP_INFO_MAX + 1];
        ssize_t n;

        if (poll(&p, 1, 0) <= 0 || !(p.revents & POLLIN)) return;
        do {
            n = recv(g_ctl_fd, fr, sizeof(fr), 0);
        } while (n < 0 && errno == EINTR);
        if (n <= 0) {
            if (n == 0 || (errno != EAGAIN && errno != EWOULDBLOCK))
                g_dead = 1;
            return;
        }
        if (n != (ssize_t)sizeof(fr)
            || !dmf_get_sipinfo(fr, msg, sizeof(msg)))
            continue;
        if (getenv("HSF_CTLDBG"))
            fprintf(stderr, "[modemlink] sip <- \"%s\"\n", msg);

        /* slmodemd -> hsfuser: MD means an outgoing Smart Link call has
         * arrived.  Avoid an artificial 3-4 s ring-detector cadence: this is
         * the SIP call notification, so main.c can issue exactly one ATA. */
        if (strncmp(msg, "MD", 2) == 0) {
            modemlink_rings++;
            /* ATA still passes through the driver's line-state machinery.
             * Present one ring edge as well as the immediate answer request;
             * otherwise the HSF AT parser acknowledges ATA but never seizes
             * the simulated line. */
            hwloop_send_ring(0);
            modemlink_answer_req = 1;
        } else if (strcmp(msg, "SH") == 0) {
            modemlink_hangup_req = 1;
        } else if (strcmp(msg, "MH0") == 0) {
            /* socket_start always announces the parent's initial on-hook
             * state. It is state publication, not a hangup request; acting
             * on it here injects ATH before our seven-command AT setup has
             * completed. Once this modem has seized the line, a later MH0 is
             * the real remote release and must still propagate. */
            if (g_offhook > 0)
                modemlink_hangup_req = 1;
        }
        /* MA acknowledges the other direction's answer.  The HSF driver has
         * already dialled and carries audio independently, so it needs no
         * synthetic local AT command here. */
    }
}

/* Complete the framed receive path after conversion to the engine's 16 kHz
 * clock. Supply dial tone until the first transmit block. After that the
 * canceller uses original engine TX as its reference, so it includes the
 * effects of the whole framed transport and analogue line in its estimate.
 * The WAV recorder sees the same receive samples as the engine. */
static void condition_framed_receive(const int16_t *tx, int16_t *rx, unsigned n)
{
    unsigned tx_nonzero = 0;
    for (unsigned i = 0; i < n; i++) {
        if (tx[i])
            tx_nonzero++;
    }
    if (g_originator && hwloop_is_offhook(0) && !g_started_transmitting) {
        if (tx_nonzero)
            g_started_transmitting = 1;
        else
            dmf_dialtone(rx, n);
    }

    if (!hwloop_is_offhook(0)) {
        if (g_line_echo_enabled && g_started_transmitting)
            line_echo_reset(&g_line_echo);
        g_started_transmitting = 0;
        g_dial_phase[0] = g_dial_phase[1] = 0.0;
    } else if (g_line_echo_enabled && g_started_transmitting) {
        line_echo_process(&g_line_echo, tx, rx, g_line_echo_training);
    }
}

static void transport(void *ctx, int idx, const uint16_t *txu, uint16_t *rxu,
                      unsigned n)
{
    (void)ctx; (void)idx;
    const int16_t *tx = (const int16_t *)txu;
    int16_t       *rx = (int16_t *)rxu;

    if (g_dead || n != LINK_BLOCK_SAMPLES) {
        memset(rx, 0, n * sizeof(int16_t));
        return;
    }

    if (g_mode == MODEMLINK_RAW) {
        if (link_write_all(g_audio_fd, tx, LINK_BLOCK_BYTES) < 0 ||
            link_read_all(g_audio_fd, rx, LINK_BLOCK_BYTES) < 0) {
            /* Peer has gone away. Fall silent rather than spin on a dead fd. */
            if (!g_dead) fprintf(stderr, "modemlink: audio link closed\n");
            g_dead = 1;
            memset(rx, 0, n * sizeof(int16_t));
            return;
        }
    } else {
        uint8_t fr[DMF_FRAME_BYTES];
        unsigned long due = modemlink_frames_out;   /* sent in earlier blocks */

        dmf_push_block(&g_dm, tx, (int)n);
        while (dmf_take_frame(&g_dm, fr)) {
            if (link_write_all(g_audio_fd, fr, DMF_FRAME_BYTES) < 0) {
                if (!g_dead) fprintf(stderr, "modemlink: audio link closed\n");
                g_dead = 1;
                break;
            }
            modemlink_frames_out++;
        }
        read_frames();
        if (g_unpaced)
            await_replies(due);

        if (!dmf_pull_block(&g_dm, rx, (int)n))
            modemlink_rx_underruns++;

        condition_framed_receive(tx, rx, n);
    }

    for (unsigned i = 0; i < n; i++) {
        if (tx[i]) modemlink_tx_nz++;
        if (rx[i]) modemlink_rx_nz++;
    }
    modemlink_blocks++;
}

void modemlink_init(int audio_fd, int ctl_fd, int mode)
{
    g_audio_fd = audio_fd;
    g_ctl_fd   = ctl_fd;
    g_mode     = mode;
    g_dead     = 0;
    g_part_n   = 0;
    g_noctl    = getenv("HSF_NOCTL") ? 1 : 0;
    g_unpaced  = mode == MODEMLINK_DMFRAME && getenv("HSF_UNPACED")
              && *getenv("HSF_UNPACED") && strcmp(getenv("HSF_UNPACED"), "0") != 0;
    g_originator = getenv("HSF_ROLE")
                && strcmp(getenv("HSF_ROLE"), "originate") == 0;
    g_line_echo_enabled = 0;
    g_line_echo_training = 0;
    g_started_transmitting = 0;
    g_dial_phase[0] = g_dial_phase[1] = 0.0;
    dmf_init(&g_dm);
    hwloop_set_transport(transport, NULL);
}

void modemlink_enable_line_echo(void)
{
    line_echo_reset(&g_line_echo);
    g_line_echo_enabled = 1;
}

void modemlink_set_echo_training(int training)
{
    g_line_echo_training = training;
}

int modemlink_alive(void)      { return !g_dead; }
int modemlink_self_paced(void) { return g_mode == MODEMLINK_DMFRAME && !g_unpaced; }

void modemlink_service(void)
{
    if (g_dead || g_noctl) return;

    /* hsfshim.py uses dmframe audio but its own line-oriented local control
     * socket to model a real ring cadence.  Direct slmodemd exec uses framed
     * SIP_INFO on both fds.  Keep the distinction explicit: inferring it from
     * the first bytes would race the first ring and lose auto-answer. */
    if (g_mode == MODEMLINK_DMFRAME && !getenv("HSF_RAWCTL")) {
        int off = hwloop_is_offhook(0);

        if (off != g_offhook) {
            g_offhook = off;
            /* These are the only child->parent verbs modem_main.c consumes:
             * SR presents an incoming call; SH releases it. */
            if (dmf_send_sipinfo(off ? "SR" : "SH") < 0)
                g_dead = 1;
        }
        dmf_read_sipinfo();
        return;
    }

    /* Report hook transitions: the exchange decides dial tone / ring / connect
     * from them, so it cannot infer them from the audio alone. */
    int off = hwloop_is_offhook(0);
    if (off != g_offhook) {
        g_offhook = off;
        if (link_send_ctl(g_ctl_fd, off ? LINK_MSG_OFFHOOK : LINK_MSG_ONHOOK) < 0)
            g_dead = 1;
    }

    char msg[64];
    while (link_poll_ctl(g_ctl_fd, msg, sizeof(msg))) {
        if (getenv("HSF_CTLDBG"))
            fprintf(stderr, "[modemlink] ctl <- \"%s\"\n", msg);
        if (strcmp(msg, LINK_MSG_ANSWER) == 0) {
            /* The AT layer owns the DTE, not us -- flag it and let main.c
             * write the ATA on its next pass. */
            modemlink_answer_req = 1;
        } else if (strcmp(msg, LINK_MSG_HANGUP) == 0) {
            /* Same reason as ANSWER: the AT layer owns the DTE. */
            modemlink_hangup_req = 1;
        } else if (strcmp(msg, LINK_MSG_RING) == 0) {
            modemlink_rings++;
            hwloop_send_ring(0);
        }
    }
}
