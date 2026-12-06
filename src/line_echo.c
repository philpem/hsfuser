/*
 * Cancel stationary line echo on a buffered modem link. The modem's own
 * canceller sees the full round trip through both media buffers and the line.
 * For the SIP bench that delay can exceed the delay of a directly attached
 * analogue modem by many blocks.
 *
 * Search the TX history while the local modem sends V.34 Phase 3 training
 * and the far end is quiet. Learn the impulse response in that interval
 * and freeze the taps when both modems are sending.
 * The filter adds no delay to the RX stream and performs no nonlinear
 * suppression. It assumes the two directions share a stable sample clock.
 */
#include <math.h>
#include <stdio.h>
#include <string.h>

#include "line_echo.h"

#define HISTORY_MASK (LINE_ECHO_HISTORY - 1)
#define MIN_DELAY (LINK_RATE * 20 / 1000)
#define MAX_DELAY (LINK_RATE * 320 / 1000)
#define SEARCH_INTERVAL (LINK_RATE * 64 / 1000)
#define EARLY_TAPS (LINE_ECHO_TAPS / 4)
#define MIN_RX_RMS 50.0
#define MIN_TX_TO_RX_POWER 10.0
#define MIN_CORRELATION_SQUARED 0.36
#define MAX_PERIODIC_CORRELATION_SQUARED 0.64
#define TRAINING_STEP 0.25

void line_echo_reset(struct line_echo *echo)
{
    memset(echo, 0, sizeof(*echo));
}

/* Ring positions use unsigned arithmetic so the history remains continuous
 * across wrap, including when a search compares against initial silence. */
static double reference(const struct line_echo *echo, unsigned pos)
{
    return echo->tx[pos & HISTORY_MASK];
}

/* Reject tones and other periodic references. They can correlate at many
 * delays, and they do not excite enough of the band to learn a line filter. */
static int is_broadband(const struct line_echo *echo, unsigned pos, unsigned count)
{
    for (unsigned lag = 8; lag <= 32; lag++) {
        double power = 0.0;
        double delayed_power = 0.0;
        double dot = 0.0;
        for (unsigned i = 0; i < count; i++) {
            double sample = reference(echo, pos + i);
            double delayed = reference(echo, pos + i - lag);
            dot += sample * delayed;
            power += sample * sample;
            delayed_power += delayed * delayed;
        }
        if (dot * dot > MAX_PERIODIC_CORRELATION_SQUARED * power * delayed_power)
            return 0;
    }
    return 1;
}

/* Select the strongest plausible echo. Search one PCM parity for efficiency,
 * while still evaluating every candidate integer delay at 16 kHz. */
static unsigned find_delay(const struct line_echo *echo, unsigned pos,
                           const int16_t *rx, unsigned count)
{
    double rx_power = 0.0;
    for (unsigned i = 0; i < count; i += 2)
        rx_power += (double)rx[i] * rx[i];
    if (rx_power < ((count + 1) / 2) * MIN_RX_RMS * MIN_RX_RMS)
        return 0;

    double best_score = MIN_CORRELATION_SQUARED;
    unsigned best_delay = 0;
    for (unsigned lag = MIN_DELAY; lag <= MAX_DELAY; lag++) {
        double tx_power = 0.0;
        double dot = 0.0;
        for (unsigned i = 0; i < count; i += 2) {
            double sample = reference(echo, pos + i - lag);
            tx_power += sample * sample;
            dot += sample * rx[i];
        }
        if (tx_power < MIN_TX_TO_RX_POWER * rx_power)
            continue;
        double score = dot * dot / (tx_power * rx_power);
        if (score > best_score) {
            best_score = score;
            best_delay = lag;
        }
    }
    if (best_delay && is_broadband(echo, pos - best_delay, count))
        return best_delay - EARLY_TAPS;
    return 0;
}

/* Only adapt while the received block is quiet relative to the delayed
 * transmit signal. An active remote modem would bias the fitted taps. */
static int can_train(const struct line_echo *echo, unsigned pos, const int16_t *rx,
                     unsigned count, double *receive_power)
{
    double transmit_power = 0.0;
    *receive_power = 0.0;
    for (unsigned i = 0; i < count; i++) {
        double sample = reference(echo, pos + i - echo->delay - EARLY_TAPS);
        transmit_power += sample * sample;
        *receive_power += (double)rx[i] * rx[i];
    }
    return *receive_power >= count * MIN_RX_RMS * MIN_RX_RMS &&
           transmit_power >= MIN_TX_TO_RX_POWER * *receive_power;
}

/* Normalised least mean squares. Match the estimate to the residual using
 * the energy of the current reference window to set the update size. */
static double filter_block(struct line_echo *echo, unsigned pos, const int16_t *rx,
                           int16_t *filtered, unsigned count, int adapt)
{
    double residual_power = 0.0;
    for (unsigned i = 0; i < count; i++) {
        unsigned first = pos + i - echo->delay;
        double estimate = 0.0;
        double energy = 0.0;
        for (unsigned tap = 0; tap < LINE_ECHO_TAPS; tap++) {
            double sample = reference(echo, first - tap);
            estimate += echo->taps[tap] * sample;
            energy += sample * sample;
        }

        double residual = rx[i] - estimate;
        if (adapt && energy >= LINE_ECHO_TAPS * MIN_RX_RMS * MIN_RX_RMS) {
            double step = TRAINING_STEP * residual / energy;
            for (unsigned tap = 0; tap < LINE_ECHO_TAPS; tap++)
                echo->taps[tap] += step * reference(echo, first - tap);
        }
        residual_power += residual * residual;
        filtered[i] = (int16_t)lrint(fmin(32767.0, fmax(-32768.0, residual)));
    }
    return residual_power;
}

void line_echo_process(struct line_echo *echo, const int16_t tx[LINK_BLOCK_SAMPLES],
                       int16_t rx[LINK_BLOCK_SAMPLES], int training)
{
    const unsigned count = LINK_BLOCK_SAMPLES;
    unsigned pos = echo->pos;
    for (unsigned i = 0; i < count; i++)
        echo->tx[(pos + i) & HISTORY_MASK] = tx[i];
    echo->pos += count;

    if (echo->delay == 0) {
        if (!training)
            return;
        if (echo->search_wait > count) {
            echo->search_wait -= count;
            return;
        }
        echo->search_wait = SEARCH_INTERVAL;
        echo->delay = find_delay(echo, pos, rx, count);
        if (echo->delay == 0)
            return;
    }

    int16_t filtered[LINK_BLOCK_SAMPLES];
    double receive_power;
    int adapt = training && can_train(echo, pos, rx, count, &receive_power);
    if (!adapt && !echo->trained)
        return;
    double residual = filter_block(echo, pos, rx, filtered, count, adapt);
    if (!echo->trained && adapt && residual < 0.25 * receive_power) {
        echo->trained = 1;
        fprintf(stderr, "[line echo] trained at %.1f ms lag (%.1f dB reduction)\n",
                1000.0 * (echo->delay + EARLY_TAPS) / LINK_RATE,
                10.0 * log10(receive_power / fmax(residual, 1.0)));
    }
    if (echo->trained)
        memcpy(rx, filtered, count * sizeof(*rx));
}
