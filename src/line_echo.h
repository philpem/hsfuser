#ifndef HSFUSER_LINE_ECHO_H
#define HSFUSER_LINE_ECHO_H

#include "link.h"

/* Optional cancellation of one stationary line echo in 16 kHz modem PCM.
 * The caller owns one instance per link and resets it between calls. */
#define LINE_ECHO_HISTORY 8192
#define LINE_ECHO_TAPS 96

struct line_echo {
    int16_t tx[LINE_ECHO_HISTORY];
    double taps[LINE_ECHO_TAPS];
    unsigned pos;
    unsigned search_wait;
    unsigned delay;
    int trained;
};

void line_echo_reset(struct line_echo *echo);

/* Remember one TX block and remove its delayed echo from the matching RX
 * block in place. Allow acquisition and adaptation only during training. */
void line_echo_process(struct line_echo *echo, const int16_t tx[LINK_BLOCK_SAMPLES],
                       int16_t rx[LINK_BLOCK_SAMPLES], int training);

#endif
