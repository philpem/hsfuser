/*
 * modemlink.c - the hwloop transport for a modem running in its own process.
 *
 * Replaces the in-memory crossbar of pair.c: instead of handing the peer's
 * samples over directly, we write our transmit block to the audio fd and read
 * the receive block back from it.
 *
 * The blocking read is deliberate and is what paces the modem. The exchange
 * process produces exactly one receive block per transmit block, so the modem
 * advances in lock-step with it and cannot free-run ahead. That keeps phase 1
 * drift-free on purpose: the point here is to prove the process split, not to
 * test clock recovery. Introducing real drift is a later, separate exercise --
 * and it is the interesting one, since drift is what actually threatens an RTP
 * transport.
 */
#define _GNU_SOURCE
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <stdlib.h>
#include <stdint.h>

#include "hwloop.h"
#include "link.h"
#include "modemlink.h"

static int g_audio_fd = -1;
static int g_ctl_fd   = -1;
static int g_offhook  = -1;      /* last state reported, -1 = never */
static int g_dead;

unsigned long modemlink_blocks;
unsigned long modemlink_rings;
unsigned long modemlink_tx_nz, modemlink_rx_nz;

static void transport(void *ctx, int idx, const uint16_t *tx, uint16_t *rx,
                      unsigned n)
{
    (void)ctx; (void)idx;

    if (g_dead || n != LINK_BLOCK_SAMPLES) {
        memset(rx, 0, n * sizeof(uint16_t));
        return;
    }

    if (link_write_all(g_audio_fd, tx, LINK_BLOCK_BYTES) < 0 ||
        link_read_all(g_audio_fd, rx, LINK_BLOCK_BYTES) < 0) {
        /* Exchange has gone away. Fall silent rather than spin on a dead fd. */
        if (!g_dead) fprintf(stderr, "modemlink: audio link closed\n");
        g_dead = 1;
        memset(rx, 0, n * sizeof(uint16_t));
        return;
    }
    for (unsigned i = 0; i < n; i++) {
        if (((const int16_t *)tx)[i]) modemlink_tx_nz++;
        if (((const int16_t *)rx)[i]) modemlink_rx_nz++;
    }
    modemlink_blocks++;
}

void modemlink_init(int audio_fd, int ctl_fd)
{
    g_audio_fd = audio_fd;
    g_ctl_fd   = ctl_fd;
    g_dead     = 0;
    hwloop_set_transport(transport, NULL);
}

int modemlink_alive(void) { return !g_dead; }

void modemlink_service(void)
{
    if (g_dead) return;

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
        if (strcmp(msg, LINK_MSG_RING) == 0) {
            modemlink_rings++;
            hwloop_send_ring(0);
        }
    }
}
