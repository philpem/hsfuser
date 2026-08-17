#ifndef HSFUSER_PROBE_H
#define HSFUSER_PROBE_H

#include <stdint.h>

/*
 * probe - characterise an audio path with signals whose answers we know.
 *
 * WHY THIS EXISTS. A modem call is a poor first probe of an unknown line. V.34
 * either trains or it does not, and a failure conflates every possible cause --
 * codec, rolloff, level, loss, clock, echo. docs/bench-matrix.md has the
 * argument: characterise the path first, and the modem result afterwards
 * becomes a check on a prediction rather than an anecdote.
 *
 * WHAT SHAPES THE DESIGN. Trunk calls cost money and may not be repeatable on
 * demand, so ONE call has to capture everything worth having. That is why the
 * stimulus is a single pass through every section rather than a menu, why the
 * report is emitted machine-readably as well as for a human, and why it ends by
 * printing the CHAN_* line that would reproduce the measured path through
 * impair.c -- the point of measuring a real trunk is to improve the model, not
 * merely to pass or fail it.
 *
 * SHAPE. The analysis is pure: stimulus in, samples and frame arrivals back,
 * report out. No I/O, no clock, no sockets. That is what lets the self-test
 * drive it through impair.c/linemodel.c/g711.c -- impairments whose answers we
 * already know -- before it is ever pointed at something real. A probe nobody
 * has calibrated is worth nothing on a line nobody has measured.
 */

#define PROBE_RATE      8000
#define PROBE_FRAME     160          /* 20 ms, as everything else here */
#define PROBE_MAXFREQ   16
#define PROBE_MAXLEVEL  8
#define PROBE_MAXWIN    64           /* clock-offset sample points */
#define PROBE_MAXRUN    16           /* loss run-length histogram bins */
/*
 * Echo tap count. 512 taps is 64 ms, which comfortably covers a local 2-wire
 * hybrid -- the bench's hardware-modem extensions have one, so echo can be
 * fitted and validated for free rather than from one expensive trunk sample.
 * A national call's echo can be longer; raise this for a trunk run.
 */
#define PROBE_ECHO_TAPS 512

struct probe_cfg {
    double marker_s;    /* noise burst, for bulk delay                      */
    double echo_burst_s;/* transmit, then listen for our own signal coming  */
    double echo_quiet_s;/*   back -- the echo search window                 */
    double codec_s;     /* swept-level tone, to expose the quantiser        */
    double step_s;      /* per frequency in the response sweep              */
    double level_s;     /* per step in the transmit-level sweep             */
    double vad_s;       /* digital silence, to catch carrier-side VAD       */
    double clock_s;     /* long noise run; ppm resolution comes from this   */
    double level;       /* stimulus amplitude, 0..1 of full scale           */
};

/*
 * One received frame, as the transport saw it. The transport does not need to
 * know which frame it is -- sequence is recovered in the analysis by matching
 * content against the deterministic stimulus, which is what makes reordering
 * and duplication observable at all on a wire format that carries no sequence
 * number of its own.
 */
struct probe_frame {
    double t_ms;                 /* arrival on our clock                    */
    int    arrived;              /* 0 = the slot passed with nothing in it  */
    int16_t s[PROBE_FRAME];      /* payload as received                     */
};

struct probe_report {
    /* --- codec --------------------------------------------------------- */
    int    codec;               /* G711_NONE / G711_ALAW / G711_ULAW        */
    double on_grid_pct;
    double alaw_pct, ulaw_pct;
    int    levels_used;
    double single_pass_pct;     /* agreement with ONE encode of the stimulus */

    /* --- response and level -------------------------------------------- */
    int    nfreq;
    double freq[PROBE_MAXFREQ];
    double resp_db[PROBE_MAXFREQ];
    double level_db;

    /* --- transmit-level linearity (carrier AGC / "enhancement") --------- */
    int    nlevel;
    double tx_db[PROBE_MAXLEVEL];    /* what we sent, dBFS                  */
    double rx_db[PROBE_MAXLEVEL];    /* what came back, dBFS                */
    double lin_worst_db;             /* worst departure from a 1:1 line     */
    int    compressing;              /* 1 = level is being squashed         */

    /* --- echo, fitted as an impulse response ---------------------------- */
    int    echo_taps;
    double echo_h[PROBE_ECHO_TAPS];  /* the path itself, ready for impair.c  */
    int    echoes;                   /* distinct peaks found                 */
    double echo_delay_ms[4];
    double echo_return_db[4];        /* below our transmit; more negative is better */
    double erl_db;                   /* whole-path echo return loss          */
    double erle_db;                  /* energy the fit explained             */

    /* --- transport ------------------------------------------------------ */
    double delay_samples;
    int    lost_frames;
    double loss_pct;
    double loss_burst_mean;          /* frames per burst; feeds CHAN_BURST  */
    int    loss_runs[PROBE_MAXRUN];  /* run-length histogram, 1..N          */
    int    reordered;                /* frames arriving after a later one   */
    int    max_displacement;         /* how far out of order, in frames     */
    int    duplicated;

    /* --- jitter, as a distribution: a mean cannot size a buffer --------- */
    int    njit;
    double jit_p50, jit_p95, jit_p99, jit_max;   /* ms, |dev| from 20 ms    */
    double jbuf_needed_ms;           /* depth that would have covered p99   */

    /* --- carrier-side VAD / comfort noise -------------------------------- */
    int    vad_suspected;
    double vad_gap_ms;               /* longest gap during our silence      */
    int    vad_frames_expected, vad_frames_seen;

    /* --- clock ---------------------------------------------------------- */
    double ppm;              /* signed: positive means the far end runs fast */
    double ppm_stderr;
    double worst_residual;   /* samples, off the fitted line                 */
    int    jumps;
    int    slipping;         /* 1 = whole-sample slips, 0 = smooth, -1 = n/a */
    int    nwin;
    double win_lag[PROBE_MAXWIN];
};

void probe_cfg_default(struct probe_cfg *c);
int  probe_len(const struct probe_cfg *c);
void probe_stimulus(const struct probe_cfg *c, int16_t *buf);

/*
 * Analyse. `rx` is probe_len samples in arrival order; `fr`/`nfr` are optional
 * per-frame arrivals (pass NULL/0 for a path with no timing information, e.g.
 * an in-process model), in which case the jitter, reordering and VAD figures
 * are left unset. Returns 0, or -1 if the two ends could not be aligned at all,
 * which is itself the answer when a path is too broken to measure.
 */
int  probe_analyse(const struct probe_cfg *c, const int16_t *ref,
                   const int16_t *rx, const struct probe_frame *fr, int nfr,
                   struct probe_report *r);

/*
 * Fit the echo path from TX and RX alone, by NLMS. Needs no special stimulus:
 * whatever part of RX is correlated with TX is echo, and everything else --
 * including the far end talking -- is uncorrelated and lands in the residual.
 * That is what makes a recording of an ordinary modem call analysable.
 */
void probe_echo_fit(const int16_t *tx, const int16_t *rx, long n, int ntaps,
                    struct probe_report *r);

void probe_print(const struct probe_cfg *c, const struct probe_report *r);

/* Machine-readable, so a captured trunk is replayable without re-typing. */
void probe_print_json(const struct probe_cfg *c, const struct probe_report *r);

/*
 * The CHAN_* line that reproduces the measured path through our own model.
 * This is the point of the exercise: it closes the loop between measuring a
 * real trunk and being able to replay it offline.
 */
void probe_chan_line(const struct probe_report *r, char *out, int outsz);

#endif
