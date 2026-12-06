#ifndef HSFUSER_LINE_ECHO_H
#define HSFUSER_LINE_ECHO_H

#include "link.h"

/* Optional cancellation of one stationary line echo in the modem's signed
 * 16-bit, 16 kHz pulse-code modulation (PCM) stream. The transport owns one
 * instance per link. All calls use the transport thread. */
#define LINE_ECHO_HISTORY 8192
#define LINE_ECHO_TAPS 96

struct line_echo {
    int16_t transmit_history[LINE_ECHO_HISTORY];
    double taps[LINE_ECHO_TAPS];
    unsigned next_sample;         /* Ring write position in the sample stream */
    unsigned search_wait_samples; /* Training samples until another delay search */
    unsigned peak_delay_samples;  /* Strongest reflection, zero before acquisition */
    int trained;                  /* The filter has met the residual-energy threshold */
};

/* Start a call with empty history and no estimate of its echo path. */
void line_echo_reset(struct line_echo *echo);

/* Process a pair of blocks from the same modem tick. Record TX every tick.
 * RX passes through until the model has trained, then receives the residual
 * in place. Allow training only during the caller's Phase 3 sequence. */
void line_echo_process(struct line_echo *echo, const int16_t tx[LINK_BLOCK_SAMPLES],
                       int16_t rx[LINK_BLOCK_SAMPLES], int allow_training);

#endif
