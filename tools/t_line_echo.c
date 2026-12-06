/*
 * Exercise the receive filter with an echo like the buffered SIP bench's.
 * Generate the reference and remote signal independently. The remote end is
 * quiet during acquisition and then sends while the echo persists.
 */
#include <math.h>
#include <stdio.h>
#include <string.h>

#include "../src/line_echo.h"

enum {
    BLOCK = LINK_BLOCK_SAMPLES,
    DELAY = LINK_RATE * 190 / 1000,
    SAMPLES = LINK_RATE * 2,
    TRAINING_START = LINK_RATE / 2,
    REMOTE_START = LINK_RATE
};

static struct line_echo echo;
static int16_t tx[SAMPLES];

static int16_t noise(uint32_t *state)
{
    *state = *state * 1664525u + 1013904223u;
    return (int16_t)((int)(*state >> 19) - 4096);
}

static int check_learning(void)
{
    uint32_t tx_seed = 1;
    uint32_t remote_seed = 19;
    double error_power = 0.0;
    double echo_power = 0.0;
    for (unsigned i = 0; i < SAMPLES; i++)
        tx[i] = noise(&tx_seed);

    line_echo_reset(&echo);
    for (unsigned pos = 0; pos < SAMPLES; pos += BLOCK) {
        int16_t rx[BLOCK];
        int16_t remote[BLOCK];
        for (unsigned i = 0; i < BLOCK; i++) {
            unsigned at = pos + i;
            int near_echo = 0;
            if (at >= DELAY + 17)
                near_echo = tx[at - DELAY] / 7 - tx[at - DELAY - 17] / 16;
            remote[i] = at >= REMOTE_START ? noise(&remote_seed) : 0;
            rx[i] = (int16_t)(remote[i] + near_echo);
            if (at >= REMOTE_START)
                echo_power += (double)near_echo * near_echo;
        }
        const int training = pos >= TRAINING_START && pos < REMOTE_START;
        int16_t original[BLOCK];
        memcpy(original, rx, sizeof(rx));
        line_echo_process(&echo, tx + pos, rx, training);
        if (pos < TRAINING_START && memcmp(rx, original, sizeof(rx)) != 0) {
            fprintf(stderr, "Signal changed before training at sample %u\n", pos);
            return 0;
        }
        if (pos < REMOTE_START)
            continue;
        for (unsigned i = 0; i < BLOCK; i++) {
            double error = rx[i] - remote[i];
            error_power += error * error;
        }
    }
    double reduction = 10.0 * log10(echo_power / fmax(error_power, 1.0));
    printf("Echo reduction with the remote end sending %.1f dB (need 25 dB)\n", reduction);
    return reduction >= 25.0;
}

static int check_tone(void)
{
    /* A single tone gives many equally plausible delays. Leave it intact
     * even with a weaker, delayed copy in RX. Reset the learned model first. */
    static const int16_t tone[] = {0, 2828, 4000, 2828, 0, -2828, -4000, -2828};
    line_echo_reset(&echo);
    for (unsigned pos = 0; pos < SAMPLES; pos += BLOCK) {
        int16_t rx[BLOCK];
        int16_t original[BLOCK];
        for (unsigned i = 0; i < BLOCK; i++) {
            unsigned at = pos + i;
            tx[at] = tone[at % 8];
            rx[i] = at < DELAY ? 0 : tone[(at - DELAY) % 8] / 7;
        }
        memcpy(original, rx, sizeof(rx));
        line_echo_process(&echo, tx + pos, rx, 1);
        if (memcmp(rx, original, sizeof(rx)) != 0) {
            fprintf(stderr, "Periodic signal changed at sample %u\n", pos);
            return 0;
        }
    }
    puts("Periodic signal passed byte-for-byte after reset");
    return 1;
}

int main(void)
{
    int learned = check_learning();
    int tone_preserved = check_tone();
    return learned && tone_preserved ? 0 : 1;
}
