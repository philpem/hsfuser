#ifndef HSFUSER_ECHO_H
#define HSFUSER_ECHO_H

#include <stdint.h>

/*
 * echo - a hybrid reflecting our own transmit back at us.
 *
 * WHY IT IS NOT PART OF impair.c. Every other impairment acts on one direction
 * in isolation, and impair_process only ever sees one stream. Echo is a
 * CROSS-direction effect: what modem A hears is a delayed copy of what modem A
 * SENT, mixed into what B sent. It has to sit where both are in scope, which is
 * the relay, so it gets its own object rather than being bolted onto a model
 * that structurally cannot express it.
 *
 * WHY IT MATTERS. A 2-wire/4-wire hybrid cannot separate the two directions
 * perfectly, so part of the transmit returns. It is the reason V.34 carries an
 * echo canceller at all -- and every measurement in this project so far has
 * been echo-free, so that canceller has never once been exercised. A path the
 * model calls fine could still fail live for a reason we had no way to express.
 *
 * TWO PATHS, because a SIP-to-PSTN call has two hybrids: one at the local
 * gateway (near, short delay) and one at the far end (far, longer). They are
 * independent and a canceller has to handle both.
 *
 *     CHAN_ECHO_MS / CHAN_ECHO_DB     near path: delay and return loss
 *     CHAN_ECHO2_MS / CHAN_ECHO2_DB   far path
 *
 * Return loss is stated as a POSITIVE number of dB down, the way it is
 * measured and quoted: CHAN_ECHO_DB=25 means the echo comes back 25 dB below
 * the transmit. Higher is better, which is the opposite sense to CHAN_ATTEN_DB
 * and is worth knowing before reading a config line.
 */

#define ECHO_MAXTAP  512        /* 64 ms of fitted response at 8 kHz */
#define ECHO_HIST    8192       /* 1 s of transmit history           */
#define ECHO_PATHS   2

struct echo_path {
    double h[ECHO_MAXTAP];      /* impulse response                  */
    int    ntap;
    int    delay;               /* samples before h starts           */
    int    active;
};

struct echo {
    struct echo_path p[ECHO_PATHS];
    int16_t hist[ECHO_HIST];    /* what this end transmitted         */
    unsigned long wr;
    int    rate;
    int    active;
};

void echo_init(struct echo *e, int rate_hz);

/* Simple case: one reflection, `delay_ms` later, `erl_db` down. */
void echo_add(struct echo *e, int which, double delay_ms, double erl_db);

/* Measured case: a fitted impulse response starting `delay_ms` in. The taps are
 * gains, as tools/echofit.py reports them. */
void echo_add_ir(struct echo *e, int which, double delay_ms,
                 const double *h, int ntap);

/* Read CHAN_ECHO*_MS / CHAN_ECHO*_DB from the environment. */
void echo_env(struct echo *e, const char *prefix);
int  echo_active(const struct echo *e);
void echo_describe(const struct echo *e, char *out, int outsz);

/* Remember what this end transmitted, then mix its reflection into what it
 * receives. Call push with the transmit stream and apply to the receive stream,
 * in that order, once per block. */
void echo_push(struct echo *e, const int16_t *tx, int n);
void echo_apply(struct echo *e, int16_t *rx, int n);

#endif
