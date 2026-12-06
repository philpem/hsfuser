/*
 * Cancel one stationary echo path at the modem's 16 kHz audio interface.
 *
 * On the physical bench the transmit signal passes through the SIP bridge,
 * the Cisco analogue telephone adapter, and the two-wire modem line. A hybrid
 * at the analogue boundary can couple transmit energy back into receive audio.
 * At this interface the echo delay includes packet buffering and both sample
 * rate conversions as well as the delay of the physical reflection.
 *
 * Each block supplies the modem's original transmit samples and the receive
 * samples about to be delivered to it. During the caller's V.34 Phase 3, search
 * the transmit history for a copy of the echo, then fit a short finite impulse
 * response (FIR) around that delay. Apply the model once it explains enough of
 * the received signal. Keep the taps fixed outside the quiet training window
 * so the filter preserves the other modem's signal when both are transmitting.
 *
 * The filter adds no receive buffering. Its delayed reference assumes stable
 * relative timing. Clock drift, frame slips, or a changing path can move the
 * echo away from the fitted taps.
 */
#include <math.h>
#include <stdio.h>
#include <string.h>

#include "line_echo.h"

/* Delay search. The power-of-two history holds the longest searched delay,
 * the block under analysis, and the samples needed by the two checks. */
#define HISTORY_MASK (LINE_ECHO_HISTORY - 1)
#define MIN_DELAY_SAMPLES (LINK_RATE * 20 / 1000)
#define MAX_DELAY_SAMPLES (LINK_RATE * 320 / 1000)
#define SEARCH_INTERVAL_SAMPLES (LINK_RATE * 64 / 1000)
#define SEARCH_SAMPLE_STRIDE 2
#define SHORTEST_PERIOD_SAMPLES 8
#define LONGEST_PERIOD_SAMPLES 32

/* The correlation peak marks the strongest reflection. Leave room for a
 * weaker return that arrives before it. At 16 kHz the 96 taps span 6 ms. */
#define TAPS_BEFORE_PEAK (LINE_ECHO_TAPS / 4)

/* Test the candidate at levels where the echo dominates receive audio.
 * Squared correlation thresholds correspond to magnitudes of 0.6 and 0.8. */
#define MIN_RECEIVE_RMS_PCM 50.0
#define MIN_TRANSMIT_TO_RECEIVE_ENERGY 10.0
#define MIN_ECHO_CORRELATION_SQUARED 0.36
#define MAX_PERIODIC_CORRELATION_SQUARED 0.64

/* A quarter-step limits changes to the taps. Require about 6 dB reduction
 * in a training block before delivering the residual to the modem. */
#define TRAINING_STEP 0.25
#define MAX_TRAINED_RESIDUAL_FRACTION 0.25

void line_echo_reset(struct line_echo *echo)
{
    memset(echo, 0, sizeof(*echo));
}

/* Return the first sample number of the current block. Sample numbers wrap
 * naturally through unsigned arithmetic. Masking maps them into the ring,
 * including reads before startup, which use the zero-filled history. */
static unsigned append_transmit_block(struct line_echo *echo, const int16_t *tx)
{
    unsigned block_start = echo->next_sample;
    for (unsigned i = 0; i < LINK_BLOCK_SAMPLES; i++)
        echo->transmit_history[(block_start + i) & HISTORY_MASK] = tx[i];
    echo->next_sample += LINK_BLOCK_SAMPLES;
    return block_start;
}

static double transmit_sample(const struct line_echo *echo, unsigned sample_number)
{
    return echo->transmit_history[sample_number & HISTORY_MASK];
}

/* A tone can match the receive block at several delays. Reject a reference
 * which strongly matches a shifted copy of itself over the tested periods.
 * This checks for ambiguity in the delay search and poor excitation of the
 * FIR taps. */
static int reference_is_periodic(const struct line_echo *echo, unsigned reference_start)
{
    for (unsigned lag = SHORTEST_PERIOD_SAMPLES; lag <= LONGEST_PERIOD_SAMPLES; lag++) {
        double reference_energy = 0.0;
        double delayed_energy = 0.0;
        double cross_product = 0.0;
        for (unsigned i = 0; i < LINK_BLOCK_SAMPLES; i++) {
            double sample = transmit_sample(echo, reference_start + i);
            double delayed = transmit_sample(echo, reference_start + i - lag);
            cross_product += sample * delayed;
            reference_energy += sample * sample;
            delayed_energy += delayed * delayed;
        }
        double periodic_limit = MAX_PERIODIC_CORRELATION_SQUARED *
                                reference_energy * delayed_energy;
        if (cross_product * cross_product > periodic_limit)
            return 1;
    }
    return 0;
}

/* Search every integer delay at 16 kHz. Sampling every other point within
 * the two blocks bounds the work without reducing the delay resolution. Use
 * squared normalised correlation so a reflected signal of either polarity
 * can acquire. Return the peak delay in samples, or zero if none qualifies. */
static unsigned find_peak_delay(const struct line_echo *echo, unsigned block_start,
                                const int16_t *rx)
{
    const unsigned samples_compared =
        (LINK_BLOCK_SAMPLES + SEARCH_SAMPLE_STRIDE - 1) / SEARCH_SAMPLE_STRIDE;
    const double min_receive_energy =
        samples_compared * MIN_RECEIVE_RMS_PCM * MIN_RECEIVE_RMS_PCM;
    double receive_energy = 0.0;
    for (unsigned i = 0; i < LINK_BLOCK_SAMPLES; i += SEARCH_SAMPLE_STRIDE)
        receive_energy += (double)rx[i] * rx[i];
    if (receive_energy < min_receive_energy)
        return 0;

    double best_score = MIN_ECHO_CORRELATION_SQUARED;
    unsigned best_delay = 0;
    for (unsigned delay = MIN_DELAY_SAMPLES; delay <= MAX_DELAY_SAMPLES; delay++) {
        double transmit_energy = 0.0;
        double cross_product = 0.0;
        for (unsigned i = 0; i < LINK_BLOCK_SAMPLES; i += SEARCH_SAMPLE_STRIDE) {
            double sample = transmit_sample(echo, block_start + i - delay);
            transmit_energy += sample * sample;
            cross_product += sample * rx[i];
        }
        if (transmit_energy < MIN_TRANSMIT_TO_RECEIVE_ENERGY * receive_energy)
            continue;
        double score = cross_product * cross_product / (transmit_energy * receive_energy);
        if (score > best_score) {
            best_score = score;
            best_delay = delay;
        }
    }
    if (best_delay && !reference_is_periodic(echo, block_start - best_delay))
        return best_delay;
    return 0;
}

/* Rate-limit the delay search to one attempt per 64 ms of training audio.
 * Once acquired, retain the delay until the call ends. */
static int acquire_echo_path(struct line_echo *echo, unsigned block_start, const int16_t *rx)
{
    if (echo->search_wait_samples > LINK_BLOCK_SAMPLES) {
        echo->search_wait_samples -= LINK_BLOCK_SAMPLES;
        return 0;
    }
    echo->search_wait_samples = SEARCH_INTERVAL_SAMPLES;
    echo->peak_delay_samples = find_peak_delay(echo, block_start, rx);
    return echo->peak_delay_samples != 0;
}

/* A Phase 3 block is suitable for adaptation if the receive level is
 * measurable and well below the delayed transmit level. Measuring at the
 * peak aligns the level check with the echo. The protocol gate and energy
 * ratio together guard against fitting the remote modem's signal. */
static int measure_training_block(const struct line_echo *echo, unsigned block_start,
                                  const int16_t *rx, double *receive_energy)
{
    const double min_receive_energy =
        LINK_BLOCK_SAMPLES * MIN_RECEIVE_RMS_PCM * MIN_RECEIVE_RMS_PCM;
    unsigned reference_start = block_start - echo->peak_delay_samples;
    double transmit_energy = 0.0;
    *receive_energy = 0.0;
    for (unsigned i = 0; i < LINK_BLOCK_SAMPLES; i++) {
        double sample = transmit_sample(echo, reference_start + i);
        transmit_energy += sample * sample;
        *receive_energy += (double)rx[i] * rx[i];
    }
    return *receive_energy >= min_receive_energy &&
           transmit_energy >= MIN_TRANSMIT_TO_RECEIVE_ENERGY * *receive_energy;
}

/* Predict and subtract the echo with the current taps. During training,
 * normalised least mean squares updates the taps from the same residual.
 * Reference-window energy scales the update so louder transmit samples
 * do not cause a larger gain change. Return unclipped residual energy for
 * the confidence check and store saturated 16-bit samples for delivery. */
static double filter_block(struct line_echo *echo, unsigned block_start, const int16_t *rx,
                           int16_t *filtered, int adapt)
{
    const double min_reference_energy =
        LINE_ECHO_TAPS * MIN_RECEIVE_RMS_PCM * MIN_RECEIVE_RMS_PCM;
    unsigned reference_start = block_start - echo->peak_delay_samples + TAPS_BEFORE_PEAK;
    double residual_energy = 0.0;
    for (unsigned i = 0; i < LINK_BLOCK_SAMPLES; i++) {
        unsigned reference_sample = reference_start + i;
        double estimated_echo = 0.0;
        double reference_energy = 0.0;
        for (unsigned tap = 0; tap < LINE_ECHO_TAPS; tap++) {
            double sample = transmit_sample(echo, reference_sample - tap);
            estimated_echo += echo->taps[tap] * sample;
            reference_energy += sample * sample;
        }

        double residual = rx[i] - estimated_echo;
        if (adapt && reference_energy >= min_reference_energy) {
            double step = TRAINING_STEP * residual / reference_energy;
            for (unsigned tap = 0; tap < LINE_ECHO_TAPS; tap++)
                echo->taps[tap] += step * transmit_sample(echo, reference_sample - tap);
        }
        residual_energy += residual * residual;
        filtered[i] = (int16_t)lrint(fmin(32767.0, fmax(-32768.0, residual)));
    }
    return residual_energy;
}

void line_echo_process(struct line_echo *echo, const int16_t tx[LINK_BLOCK_SAMPLES],
                       int16_t rx[LINK_BLOCK_SAMPLES], int allow_training)
{
    unsigned block_start = append_transmit_block(echo, tx);

    /* Record TX even outside training so the reference includes audio
     * already in flight when the Phase 3 training window opens. */
    if (echo->peak_delay_samples == 0) {
        if (!allow_training || !acquire_echo_path(echo, block_start, rx))
            return;
    }

    double receive_energy;
    int adapt = allow_training && measure_training_block(echo, block_start, rx, &receive_energy);
    if (!adapt && !echo->trained)
        return;

    int16_t filtered[LINK_BLOCK_SAMPLES];
    double residual_energy = filter_block(echo, block_start, rx, filtered, adapt);
    if (!echo->trained && adapt &&
        residual_energy < MAX_TRAINED_RESIDUAL_FRACTION * receive_energy) {
        echo->trained = 1;
        fprintf(stderr, "[line echo] trained at %.1f ms lag (%.1f dB reduction)\n",
                1000.0 * echo->peak_delay_samples / LINK_RATE,
                10.0 * log10(receive_energy / fmax(residual_energy, 1.0)));
    }
    if (echo->trained)
        memcpy(rx, filtered, sizeof(filtered));
}
