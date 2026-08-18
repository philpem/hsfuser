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
 * That is not a preference. Our engine's timers come from the wall clock while
 * its notion of elapsed audio comes from the sample count, so it cannot be run
 * faster or slower than real time -- unlike their datapump, which can.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <unistd.h>

#include "hwloop.h"
#include "link.h"
#include "dmframe.h"
#include "modemlink.h"

static int g_audio_fd = -1;
static int g_ctl_fd   = -1;
static int g_offhook  = -1;      /* last state reported, -1 = never */
static int g_dead;
static int g_mode = MODEMLINK_RAW;
/* HSF_NOCTL: peer's control channel speaks a format we do not, so ignore it. */
static int g_noctl;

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
unsigned long modemlink_frames_in, modemlink_frames_out;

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

        dmf_pull_block(&g_dm, rx, (int)n);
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
    dmf_init(&g_dm);
    hwloop_set_transport(transport, NULL);
}

int modemlink_alive(void)      { return !g_dead; }
int modemlink_self_paced(void) { return g_mode == MODEMLINK_DMFRAME; }

void modemlink_service(void)
{
    if (g_dead || g_noctl) return;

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
