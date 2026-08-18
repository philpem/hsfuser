#ifndef HSFUSER_CHIRP_H
#define HSFUSER_CHIRP_H

#include <stdint.h>

/*
 * chirp - measure an echo path with a swept sine, while the far end is talking.
 *
 * WHY NOT THE EXISTING ECHO FIT. probe.c fits the echo by NLMS over whatever is
 * in the recording, which works beautifully on a loopback and fails on a real
 * call for a reason that is not obvious: BOTH ENDS OF A V.34 CALL TRANSMIT THE
 * SAME STANDARDISED SEQUENCES. AnsAm, the V.8 exchange, the probing tones and
 * the training patterns are all defined by the recommendation, so our transmit
 * and the far end's transmit are genuinely similar signals. Correlating one
 * against the other finds that similarity and reports it as echo.
 *
 * The control that proved it: correlating one call's transmit against an
 * UNRELATED call's receive scores about as well as a matched pair. Anything
 * built on that correlation was measuring the recommendation, not the line.
 *
 * WHY A CHIRP FIXES IT. A swept sine is the one thing on the line that nothing
 * else resembles:
 *
 *   - Its autocorrelation is a sharp impulse, so the deconvolved result IS the
 *     impulse response rather than something needing interpretation.
 *   - Nothing in V.34 sweeps. The far end's signal is uncorrelated with ours in
 *     the way NLMS merely assumed, so the measurement survives the far end
 *     transmitting -- which is exactly the case that blocked the last attempt,
 *     because the bench's hardware modems answer and immediately start training
 *     and the line is never quiet.
 *   - Processing gain is time-bandwidth product. A 250 ms sweep over 3.1 kHz is
 *     ~29 dB, and averaging 16 of them adds 12 dB more. That is what lets a
 *     25 dB echo be read out from under an interferer of comparable power.
 *
 * EXPONENTIAL, NOT LINEAR, and this matters on a companded path. With a log
 * sweep the harmonic distortion products land at NEGATIVE time in the
 * deconvolved response, separated from the linear impulse response instead of
 * smeared through it (Farina's method). A-law quantisation is a non-linearity
 * on every path here, so a linear sweep would fold its distortion into the echo
 * estimate and read it as a longer, messier hybrid than exists.
 *
 * The sweep stays inside 300-3400 Hz: energy outside what the path passes is
 * energy that buys no processing gain and invites the band edges to ring.
 */

#define CHIRP_RATE     8000
#define CHIRP_F0       300.0     /* sweep start, Hz  */
#define CHIRP_F1       3400.0    /* sweep end, Hz    */
/*
 * 512 ms of recovered response.
 *
 * This was 1024 (128 ms), sized for a local hybrid, and it made the probe blind
 * to the echo that is actually here. D-modem measured this bench's echo at
 * 205.6 ms -- a round trip through both jitter buffers, packetisation and the
 * VG204, not a 2-wire reflection -- which fell outside the window twice over,
 * since chirp_fit also clamps the fit to the inter-sweep gap and that was
 * 150 ms. "No credible echo" meant "we did not look far enough out".
 *
 * A packet path puts its echo hundreds of milliseconds away, not tens. Size for
 * that and let the caller ask for less.
 */
#define CHIRP_MAXTAP   4096

struct chirp_cfg {
    double sweep_s;     /* one sweep                                        */
    double gap_s;       /* silence after each sweep: the response tail lands
                           here, and it is what stops one sweep's echo being
                           read as the next sweep's direct path             */
    int    reps;        /* averaged; 10log10(reps) of extra gain            */
    double level;       /* amplitude, 0..1 of full scale                    */
};

struct chirp_report {
    int    ntap;
    double h[CHIRP_MAXTAP];  /* recovered impulse response, gain per sample */
    double delay_ms;         /* strongest tap                               */
    double erl_db;           /* from the strongest tap; round-trips to CHAN_ECHO_DB */
    double erl_energy_db;    /* whole fitted response; right for a spread hybrid    */
    double peak_db;          /* strongest single tap, dB below transmit     */
    int    npeak;
    double peak_ms[4];
    double peak_db_n[4];
    double noise_db;         /* residual floor, so a null can be believed   */
    int    credible;         /* peak clears the floor by enough to report   */
};

void chirp_cfg_default(struct chirp_cfg *c);

/* Total samples the stimulus occupies. */
long chirp_len(const struct chirp_cfg *c);

/* One period: sweep then gap. Used both to emit and as the analysis reference. */
long chirp_period(const struct chirp_cfg *c);

/* Write the full stimulus (reps periods) into buf. */
void chirp_stimulus(const struct chirp_cfg *c, int16_t *buf);

/*
 * Recover the echo path. `rx` is what came back, sample-aligned with the
 * stimulus that chirp_stimulus wrote -- i.e. a stereo capture's two channels.
 * Returns 0 on success.
 */
int chirp_fit(const struct chirp_cfg *c, const int16_t *rx, long n,
              int ntaps, struct chirp_report *r);

void chirp_print(const struct chirp_cfg *c, const struct chirp_report *r);

#endif
