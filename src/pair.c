/*
 * pair.c - cross-connect two modem instances and try to get them to train.
 *
 * Instance 0's Tx Line block is delivered to instance 1's Rx Line block and
 * vice versa, with a one-block (8 ms) delay in each direction standing in for
 * propagation delay. Both instances are driven from the same tick, so there is
 * no clock drift at all -- deliberately, since this is a test of the datapump,
 * not of a transport.
 */
#include <stdio.h>
#include <string.h>
#include <stdint.h>

#include "hwloop.h"
#include "pair.h"

#define MAXI   HWLOOP_MAX_INSTANCES
#define MAXBLK 1024

static uint16_t line[MAXI][MAXBLK];   /* last Tx block from each instance */
static unsigned linelen[MAXI];
static int      npeers;

/* Non-zero sample counters, so we can see whether anything is actually
 * being generated rather than guessing from a silent failure. */
unsigned long pair_tx_nonzero[MAXI];
unsigned long pair_rx_nonzero[MAXI];
unsigned long pair_blocks[MAXI];

static unsigned count_nonzero(const uint16_t *p, unsigned n)
{
    unsigned c = 0;
    for (unsigned i = 0; i < n; i++)
        if ((int16_t)p[i] != 0) c++;
    return c;
}

static void crossbar(void *ctx, int idx, const uint16_t *tx, uint16_t *rx,
                     unsigned n)
{
    (void)ctx;
    if (idx < 0 || idx >= MAXI || n > MAXBLK) return;

    int peer = (idx == 0) ? 1 : 0;

    pair_blocks[idx]++;
    pair_tx_nonzero[idx] += count_nonzero(tx, n);

    /* Deliver the peer's previous block to our Rx. */
    if (peer < npeers && linelen[peer] == n) {
        memcpy(rx, line[peer], n * sizeof(uint16_t));
        pair_rx_nonzero[idx] += count_nonzero(rx, n);
    } else {
        memset(rx, 0, n * sizeof(uint16_t));
    }

    /* Stash our Tx for the peer to pick up next tick. */
    memcpy(line[idx], tx, n * sizeof(uint16_t));
    linelen[idx] = n;
}

void pair_init(int ninstances)
{
    npeers = ninstances;
    memset(line, 0, sizeof(line));
    memset(linelen, 0, sizeof(linelen));
    memset(pair_tx_nonzero, 0, sizeof(pair_tx_nonzero));
    memset(pair_rx_nonzero, 0, sizeof(pair_rx_nonzero));
    memset(pair_blocks, 0, sizeof(pair_blocks));
    hwloop_set_transport(crossbar, NULL);
}

void pair_stats(void)
{
    for (int i = 0; i < npeers; i++)
        printf("  inst %d: %lu blocks, tx non-zero %lu, rx non-zero %lu\n",
               i, pair_blocks[i], pair_tx_nonzero[i], pair_rx_nonzero[i]);
}
