/*
 * pair.c - a minimal telephone exchange between two modem instances.
 *
 * Instance 0's Tx Line block is delivered to instance 1's Rx Line and vice
 * versa, with a one-block (8 ms) delay each way standing in for propagation.
 * Both instances are driven from the same tick, so there is no clock drift at
 * all -- deliberately, since this tests the datapump, not a transport.
 *
 * The line model matters as much as the cross-connect. A modem that goes
 * off-hook into digital silence hears no dial tone and hangs up: DialerDialString
 * arms a DialtoneWaitTime timeout unconditionally, and ATX cannot disable it (X
 * only gates which result codes are *displayed*). So when a modem is off-hook and
 * its peer is not yet, we present precision dial tone -- 350 Hz + 440 Hz -- and
 * only cross-connect the two once both ends are off-hook.
 */
#include <stdio.h>
#include <string.h>
#include <math.h>
#include <stdint.h>

#include "hwloop.h"
#include "pair.h"

#define MAXI   HWLOOP_MAX_INSTANCES
#define MAXBLK 1024
#define SAMPLE_RATE 16000.0

/* Precision dial tone: 350 Hz + 440 Hz. Amplitude is well inside full scale;
 * the pair sums to about a third of it. */
#define DIALTONE_F1   350.0
#define DIALTONE_F2   440.0
#define DIALTONE_AMPL 5000.0

static int16_t  line[MAXI][MAXBLK];   /* last Tx block from each instance */
static unsigned linelen[MAXI];
static int      npeers;
static double   dt_phase[MAXI][2];
static int      has_dialled[MAXI];   /* first digit seen -> cut dial tone */

unsigned long pair_tx_nonzero[MAXI];
unsigned long pair_rx_nonzero[MAXI];
unsigned long pair_blocks[MAXI];
unsigned long pair_dialtone[MAXI];
unsigned long pair_connected[MAXI];
unsigned long pair_rings[MAXI];

/*
 * Ring cadence.
 *
 * CRingDetector::RingDetected is a timed state machine, not an edge trigger:
 * SM_LOOK4RINGON reads a timestamp from the RTMgr on every call and measures
 * how long ring has been asserted (this->[0xc0]/[0xc4]). Real hardware raises
 * the ring interrupt repeatedly for as long as ring voltage is present, so we
 * must assert it on every tick through the burst rather than once per burst.
 *
 * The quantum is one RING CYCLE, not a sample count. OSGetSystemTime (which
 * RTMgr_Monitor code 0 returns) is in milliseconds, so the detector's window
 *
 *     acc*14 < elapsed_ms < acc*66
 *
 * is really "between 14 and 66 ms per counted cycle" -- i.e. a ring frequency
 * between about 15 Hz and 71 Hz. That is the plausible ring-voltage band (France,
 * per lin_hsf.inf, uses 50 Hz). So we must raise one event per ring cycle, not
 * one per sample block: at 8 ms per block, one event per block gives a ratio of
 * 8, below the floor of 14, and NO quantum can rescue it.
 *
 * 3 blocks = 24 ms ~= 42 Hz, comfortably inside the window.
 *
 * Cadence: 2 s ringing, 4 s silent.
 */
#define RING_CYCLE_TICKS  3        /* 3 * 8 ms = 24 ms ~= 42 Hz ring */
#define RING_ON_BLOCKS    250      /* 250 * 8 ms = 2.0 s */
#define RING_CYCLE_BLOCKS 750      /* 750 * 8 ms = 6.0 s */

static unsigned count_nonzero(const int16_t *p, unsigned n)
{
    unsigned c = 0;
    for (unsigned i = 0; i < n; i++)
        if (p[i] != 0) c++;
    return c;
}

static void gen_dialtone(int idx, int16_t *rx, unsigned n)
{
    double *ph = dt_phase[idx];
    double s1 = 2.0 * M_PI * DIALTONE_F1 / SAMPLE_RATE;
    double s2 = 2.0 * M_PI * DIALTONE_F2 / SAMPLE_RATE;
    for (unsigned i = 0; i < n; i++) {
        double v = DIALTONE_AMPL * (sin(ph[0]) + sin(ph[1]));
        if (v >  32767.0) v =  32767.0;
        if (v < -32768.0) v = -32768.0;
        rx[i] = (int16_t)v;
        ph[0] += s1;
        ph[1] += s2;
        if (ph[0] > 2.0 * M_PI) ph[0] -= 2.0 * M_PI;
        if (ph[1] > 2.0 * M_PI) ph[1] -= 2.0 * M_PI;
    }
}

static void crossbar(void *ctx, int idx, const uint16_t *txu, uint16_t *rxu,
                     unsigned n)
{
    (void)ctx;
    if (idx < 0 || idx >= MAXI || n > MAXBLK) return;

    const int16_t *tx = (const int16_t *)txu;
    int16_t       *rx = (int16_t *)rxu;
    int peer = (idx == 0) ? 1 : 0;

    pair_blocks[idx]++;
    unsigned nz = count_nonzero(tx, n);
    pair_tx_nonzero[idx] += nz;

    /* A real exchange cuts dial tone the instant the first digit arrives.
     * Leaving it on confuses the dialler, which is still waiting to be able
     * to proceed. */
    if (nz && hwloop_is_offhook(idx))
        has_dialled[idx] = 1;

    int me_off   = hwloop_is_offhook(idx);
    int peer_off = (peer < npeers) && hwloop_is_offhook(peer);

    /* Once the caller has dialled, the exchange starts ringing the callee. */
    if (!me_off && peer_off && peer < npeers && has_dialled[peer]) {
        unsigned long phase = pair_blocks[idx] % RING_CYCLE_BLOCKS;
        if (phase < RING_ON_BLOCKS && (phase % RING_CYCLE_TICKS) == 0) {
            pair_rings[idx]++;          /* counts ring cycles */
            hwloop_send_ring(idx);
        }
    }

    if (me_off && peer_off) {
        /* Both ends off-hook: a real connection. Deliver the peer's last block. */
        pair_connected[idx]++;
        if (linelen[peer] == n)
            memcpy(rx, line[peer], n * sizeof(int16_t));
        else
            memset(rx, 0, n * sizeof(int16_t));
        pair_rx_nonzero[idx] += count_nonzero(rx, n);
    } else if (me_off && !has_dialled[idx]) {
        /* Off-hook, no digits yet: the exchange offers dial tone. */
        pair_dialtone[idx]++;
        gen_dialtone(idx, rx, n);
        pair_rx_nonzero[idx] += count_nonzero(rx, n);
    } else if (me_off) {
        /* Dialled, callee not yet off-hook: quiet line (no ringback modelled). */
        memset(rx, 0, n * sizeof(int16_t));
    } else {
        /* On-hook: silence. */
        memset(rx, 0, n * sizeof(int16_t));
        dt_phase[idx][0] = dt_phase[idx][1] = 0.0;
    }

    memcpy(line[idx], tx, n * sizeof(int16_t));
    linelen[idx] = n;
}

void pair_init(int ninstances)
{
    npeers = ninstances;
    memset(line, 0, sizeof(line));
    memset(linelen, 0, sizeof(linelen));
    memset(dt_phase, 0, sizeof(dt_phase));
    memset(pair_tx_nonzero, 0, sizeof(pair_tx_nonzero));
    memset(pair_rx_nonzero, 0, sizeof(pair_rx_nonzero));
    memset(pair_blocks, 0, sizeof(pair_blocks));
    memset(pair_dialtone, 0, sizeof(pair_dialtone));
    memset(pair_connected, 0, sizeof(pair_connected));
    memset(pair_rings, 0, sizeof(pair_rings));
    memset(has_dialled, 0, sizeof(has_dialled));
    hwloop_set_transport(crossbar, NULL);
}

void pair_stats(void)
{
    for (int i = 0; i < npeers; i++)
        printf("  inst %d: %lu blocks  off-hook=%d  tx-nonzero=%lu  "
               "rx-nonzero=%lu  dialtone=%lu  rings=%lu  connected=%lu\n",
               i, pair_blocks[i], hwloop_is_offhook(i),
               pair_tx_nonzero[i], pair_rx_nonzero[i],
               pair_dialtone[i], pair_rings[i], pair_connected[i]);
}
