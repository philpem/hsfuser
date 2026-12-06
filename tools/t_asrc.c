/*
 * t_asrc.c - does the sample-rate converter actually remove a clock offset?
 *
 * The claim being tested is section 5 of docs/channel-results.md turned into
 * code: two endpoints whose clocks differ must reconcile that difference as a
 * fractional resampling ratio, because reconciling it by dropping or repeating
 * a frame breaks V.34 at 10 ppm.
 *
 * So the test drives the REAL machinery -- the same sipring hsfsip uses and the
 * same asrc_pull() its media callback calls -- with a producer whose clock is
 * deliberately wrong, and asks two questions. Does the ring stay off both ends
 * (no slips)? And does the audio survive the resampling with its passband
 * intact, since drift.c's header records that getting that wrong once destroyed
 * the very measurement it was supposed to make?
 *
 * Simulated time throughout: the loop settles over tens of seconds by design,
 * and waiting for that in real time would make the test useless.
 * --startup-only runs the short matched-clock regression for make check.
 */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../src/asrc.h"

static int fail;

static void check(const char *what, int ok, const char *detail)
{
    printf("  %-52s %s%s%s\n", what, ok ? "OK" : "FAIL",
           detail && *detail ? "  " : "", detail ? detail : "");
    if (!ok) fail = 1;
}

/*
 * One second of a link whose far end runs `ppm` fast, at 50 frames/s.
 *
 * The producer emits frames at (1 + ppm/1e6) times the consumer's rate. That is
 * modelled as a fractional frame accumulator rather than by resampling the
 * audio, because what is under test is the CONTROL LOOP -- whether it finds the
 * offset and holds the ring steady -- not the interpolator, which t_drift.c
 * already covers.
 */
struct sim {
    struct asrc    a;
    struct sipring r;
    double         owed;      /* fractional frames the producer still owes */
    long           seq;       /* sample counter, for signal generation     */
    double         fill_min, fill_max;   /* samples queued, not ring frames */
};

static void sim_init(struct sim *s)
{
    memset(s, 0, sizeof(*s));
    asrc_init(&s->a, 8000);
    sipring_init(&s->r);
    s->fill_min = 1e30;
    s->fill_max = -1e30;
    /* Start at the target depth. The loop's job is to TRACK a clock offset, not
     * to fill the ring from empty; making it do both at once would measure the
     * two together and tell us about neither. The empty startup check covers
     * the initial queue fill on the live path. */
    for (int i = 0; i < ASRC_TARGET_FRAMES; i++) {
        int16_t z[SIPRING_FRAME];
        memset(z, 0, sizeof(z));
        sipring_push(&s->r, z);
    }
}

/* Run `frames` output frames; `gen` fills a producer frame, or NULL for silence. */
static void sim_run(struct sim *s, double ppm, int frames,
                    void (*gen)(struct sim *, int16_t *), int16_t *out, int nout)
{
    int16_t in[SIPRING_FRAME], o[SIPRING_FRAME];
    int written = 0;

    for (int f = 0; f < frames; f++) {
        /* Producer: 1 + ppm/1e6 frames per consumer frame. */
        s->owed += 1.0 + ppm * 1e-6;
        while (s->owed >= 1.0) {
            if (gen) gen(s, in); else memset(in, 0, sizeof(in));
            sipring_push(&s->r, in);
            s->owed -= 1.0;
        }

        asrc_pull(&s->a, &s->r, o, SIPRING_FRAME);

        /*
         * Measure what is actually queued, in samples. The ring is drained
         * every frame by design, so counting ring frames would report 0..0 and
         * say nothing -- the elasticity lives in the interpolator.
         */
        double fill = drift_buffered(&s->a.d) - (double)s->a.d.prime;
        if (fill < s->fill_min) s->fill_min = fill;
        if (fill > s->fill_max) s->fill_max = fill;

        if (out && written + SIPRING_FRAME <= nout) {
            memcpy(out + written, o, sizeof(o));
            written += SIPRING_FRAME;
        }
    }
}

/* A tone at `hz`, continuous across frames so the resampler sees real audio. */
static double g_hz;
static void gen_tone(struct sim *s, int16_t *buf)
{
    for (int i = 0; i < SIPRING_FRAME; i++, s->seq++)
        buf[i] = (int16_t)(9000.0 * sin(2.0 * M_PI * g_hz * s->seq / 8000.0));
}

static double rms(const int16_t *x, int n)
{
    double a = 0.0;
    for (int i = 0; i < n; i++) a += (double)x[i] * x[i];
    return sqrt(a / n);
}

/* The live SIP path starts with an empty queue after flushing pre-call audio.
 * On matched clocks it should accumulate its target before playing the first
 * real frame. Every measured correction should then be zero from the start. */
static void check_empty_startup(void)
{
    enum { STARTUP_SAMPLES = ASRC_TARGET_FRAMES * SIPRING_FRAME };
    struct sim s = {0};
    int16_t output[STARTUP_SAMPLES + SIPRING_FRAME];
    char detail[160];

    asrc_init(&s.a, 8000);
    sipring_init(&s.r);
    g_hz = 1000;
    sim_run(&s, 0.0, 20 * 50, gen_tone, output, sizeof(output) / sizeof(output[0]));

    snprintf(detail, sizeof(detail), "(peak %.1f ppm, expected < 0.01 ppm)",
             fmax(fabs(s.a.ppm_min), fabs(s.a.ppm_max)));
    check("an empty start does not invent clock drift",
          fabs(s.a.ppm_min) < 0.01 && fabs(s.a.ppm_max) < 0.01, detail);
    check("startup waits in silence and then plays queued audio",
          rms(output, STARTUP_SAMPLES) == 0.0 &&
          rms(output + STARTUP_SAMPLES, SIPRING_FRAME) > 1000.0, "");
    check("priming is not counted as starvation",
          s.a.fed_silence == 0 && s.a.d.starved == 0, "");
}

int main(int argc, char **argv)
{
    int startup_only = argc == 2 && strcmp(argv[1], "--startup-only") == 0;
    if (argc != 1 && !startup_only) {
        fprintf(stderr, "Usage: %s [--startup-only]\n", argv[0]);
        return 2;
    }
    char b[160];

    printf("t_asrc - the sample-rate converter against a known clock offset\n\n");

    printf("0. STARTUP WITH AN EMPTY QUEUE\n");
    check_empty_startup();
    if (startup_only)
        return fail;

    /* ------------------------------------------------------------------
     * 1. MATCHED CLOCKS. The loop must do nothing when there is nothing to
     *    correct -- an ASRC that fidgets on a perfect link is an impairment.
     * ------------------------------------------------------------------ */
    printf("1. MATCHED CLOCKS\n");
    {
        struct sim s;
        sim_init(&s);
        sim_run(&s, 0.0, 50 * 1800, NULL, NULL, 0);   /* 30 min */
        snprintf(b, sizeof(b), "(%+.2f ppm, queue %+.0f..%+.0f samples)",
                 s.a.ppm, s.fill_min - ASRC_TARGET_FRAMES * 160.0,
                 s.fill_max - ASRC_TARGET_FRAMES * 160.0);
        check("no correction is applied when the clocks agree",
              fabs(s.a.ppm) < 2.0, b);
        check("and nothing slips", s.r.underruns == 0 && s.r.overruns == 0, "");
    }

    /* ------------------------------------------------------------------
     * 2. CONVERGENCE. The correction must find the real offset, both signs.
     *    This is the measurement that says the loop works at all.
     * ------------------------------------------------------------------ */
    printf("\n2. TRACKING A KNOWN OFFSET\n");
    printf("     offset   mean ppm    queued samples     under/over\n");
    {
        static const double ppms[] = { 10, 50, -50, 200, -200, 700 };
        int slipfree = 1, bounded = 1, tracked = 1;

        for (unsigned i = 0; i < sizeof(ppms) / sizeof(*ppms); i++) {
            struct sim s;
            sim_init(&s);
            /*
             * An hour of simulated call. That is not padding: no estimator can
             * identify the offset faster than one frame of drift takes to
             * accumulate, which is 100 s at 200 ppm and far longer at 10, so a
             * short run would only measure the transient.
             */
            sim_run(&s, ppms[i], 50 * 3600, NULL, NULL, 0);
            /* Settle first, then measure the steady state. Averaging the
             * transient in with it would report neither. */
            asrc_reset_stats(&s.a);
            s.fill_min = 1e30; s.fill_max = -1e30;
            sim_run(&s, ppms[i], 50 * 1800, NULL, NULL, 0);

            printf("     %+6.0f   %+8.1f    %+7.0f..%-8.0f   %lu/%lu\n",
                   ppms[i], asrc_mean_ppm(&s.a),
                   s.fill_min - ASRC_TARGET_FRAMES * 160.0,
                   s.fill_max - ASRC_TARGET_FRAMES * 160.0,
                   s.r.underruns, s.r.overruns);

            if (s.r.underruns || s.r.overruns) slipfree = 0;
            /*
             * Bounded well inside the ring is the real requirement. One frame
             * of sawtooth is inherent to whole-frame arrival; three frames of
             * excursion would mean the loop is not holding it.
             */
            if (s.fill_max - ASRC_TARGET_FRAMES * 160.0 >  3 * 160.0 ||
                s.fill_min - ASRC_TARGET_FRAMES * 160.0 < -3 * 160.0) bounded = 0;
            /* The correction should be recognisably the offset, not merely
             * bounded. The MEAN is the estimate: whole-frame arrival makes the
             * instantaneous value swing tens of ppm either side of the truth,
             * so reading it at an arbitrary instant measures the sawtooth. */
            if (fabs(asrc_mean_ppm(&s.a) - ppms[i]) > 0.10 * fabs(ppms[i]) + 2.0)
                tracked = 0;
        }
        /*
         * THE HEADLINE. Section 5 measured that a single slip during training
         * breaks V.34, and that the same offset resampled smoothly is harmless
         * to 700 ppm. Zero here is the whole point of the file.
         */
        check("no frame is ever dropped or repeated, 10 to 700 ppm", slipfree, "");
        check("the queue stays well inside the ring, so it never can", bounded, "");
        check("the mean correction is the real offset, +-10%", tracked, "");
    }

    /* ------------------------------------------------------------------
     * 3. WITHOUT THE ASRC, the control case. If the bare ring survives the
     *    same offset then the ASRC is not buying anything and the test above
     *    proves nothing.
     * ------------------------------------------------------------------ */
    printf("\n3. CONTROL: THE SAME OFFSET WITH NO ASRC\n");
    {
        struct sipring r;
        double owed = 0.0;
        int16_t in[SIPRING_FRAME], o[SIPRING_FRAME];

        sipring_init(&r);
        memset(in, 0, sizeof(in));
        for (int i = 0; i < ASRC_TARGET_FRAMES; i++) sipring_push(&r, in);

        /* 200 ppm moves one frame per 100 s, and the ring is eight deep, so a
         * short run would show nothing and prove nothing. */
        for (int f = 0; f < 50 * 1800; f++) {
            owed += 1.0 + 200 * 1e-6;
            while (owed >= 1.0) { sipring_push(&r, in); owed -= 1.0; }
            sipring_pop(&r, o);
        }
        snprintf(b, sizeof(b), "(%lu underruns, %lu overruns at 200 ppm/30 min)",
                 r.underruns, r.overruns);
        check("the bare ring DOES slip, so the ASRC is the difference",
              r.underruns + r.overruns > 0, b);
    }

    /* ------------------------------------------------------------------
     * 4. THE AUDIO MUST SURVIVE. drift.c's header records an early version
     *    whose passband rolled off 3.2 dB at 3400 Hz -- inside V.34's own
     *    band -- and destroyed the thing it was measuring. Resampling in this
     *    path has to be verified flat, never assumed.
     * ------------------------------------------------------------------ */
    printf("\n4. PASSBAND ACROSS THE V.34 BAND, WHILE CORRECTING\n");
    printf("     freq      level change\n");
    {
        static const double hz[] = { 300, 1000, 2000, 3000, 3400, 3674 };
        enum { NOUT = SIPRING_FRAME * 50 * 20 };
        static int16_t out[NOUT];
        double worst = 0.0, worst_hz = 0.0;

        for (unsigned i = 0; i < sizeof(hz) / sizeof(*hz); i++) {
            struct sim s;
            g_hz = hz[i];
            sim_init(&s);
            /* Settle the loop first, then measure on the steady state. */
            sim_run(&s, 200.0, 50 * 600, gen_tone, NULL, 0);
            memset(out, 0, sizeof(out));
            sim_run(&s, 200.0, 50 * 20, gen_tone, out, NOUT);

            /* Skip the first second: the buffer handover is not the subject. */
            double lvl = rms(out + 8000, NOUT - 8000);
            double db  = 20.0 * log10(lvl / 9000.0 * sqrt(2.0));
            printf("     %4.0f Hz   %+6.2f dB\n", hz[i], db);
            if (fabs(db) > fabs(worst)) { worst = db; worst_hz = hz[i]; }
        }
        snprintf(b, sizeof(b), "(worst %+.2f dB at %.0f Hz)", worst, worst_hz);
        check("flat to 3674 Hz while resampling, within 0.5 dB",
              fabs(worst) < 0.5, b);
    }

    /* ------------------------------------------------------------------
     * 5. THE CLAMP. A transient must not be able to wind the ratio away.
     * ------------------------------------------------------------------ */
    printf("\n5. THE CORRECTION IS BOUNDED\n");
    {
        struct sim s;
        sim_init(&s);
        /* Far beyond anything real: two crystals cannot differ by 5000 ppm. */
        sim_run(&s, 5000.0, 50 * 600, NULL, NULL, 0);
        snprintf(b, sizeof(b), "(%+.1f ppm, limit %.0f, clamped %lu times)",
                 s.a.ppm, ASRC_LIMIT_PPM, s.a.clamped);
        check("an absurd offset clamps rather than running away",
              fabs(s.a.ppm) <= ASRC_LIMIT_PPM + 0.5 && s.a.clamped > 0, b);
    }

    /* ------------------------------------------------------------------
     * 6. A BACKLOG AT THE START OF A CALL.
     *
     *    sim_init() above starts the ring at the target depth, and says so:
     *    the loop's job is to TRACK an offset, not to fill from empty. That
     *    was a reasonable scope and it is exactly the gap a live call fell
     *    through. An originator is off-hook through dial tone, DTMF and
     *    ringing, producing a frame every 20 ms that nothing consumes until
     *    media comes up; the measured backlog was 92 frames.
     *
     *    What that did, before ASRC_MAX_HELD: the correction pinned at +1000
     *    ppm for the whole call, the interpolator held ~12600 samples in an
     *    8192-sample buffer and spliced the audio every lap, and the far end
     *    trained at 4800 in that direction while the other made 33600. So this
     *    section asserts the three things that were each individually enough
     *    to have caught it.
     * ------------------------------------------------------------------ */
    printf("\n6. A BACKLOG AT THE START OF A CALL\n");
    {
        struct sim s;
        int16_t z[SIPRING_FRAME];
        unsigned long lapped_before;

        sim_init(&s);
        memset(z, 0, sizeof(z));

        /*
         * Deliver the backlog the way hsfsip does: get_frame reads up to
         * SIPRING_FRAMES at a time, so 92 frames arrive as a burst over a
         * handful of frames, not spread out. Pushing them all into the ring at
         * once instead would be absorbed by the ring's own overflow drop and
         * would not reach the elastic store at all -- which is the part that
         * broke.
         */
        for (int f = 0; f < 92 / (SIPRING_FRAMES - 1) + 1; f++) {
            for (int i = 0; i < SIPRING_FRAMES; i++) sipring_push(&s.r, z);
            asrc_pull(&s.a, &s.r, z, SIPRING_FRAME);
        }
        lapped_before = s.a.d.overrun;
        snprintf(b, sizeof(b), "(held %.0f samples, shed %lu)",
                 drift_buffered(&s.a.d) - (double)s.a.d.prime, s.a.shed);
        check("a start-of-call backlog is shed, not carried",
              drift_buffered(&s.a.d) - (double)s.a.d.prime
                  <= (double)ASRC_MAX_HELD, b);

        /* Then a perfectly matched clock. Whatever the loop does now is
         * recovery from the backlog and nothing else. */
        asrc_reset_stats(&s.a);
        sim_run(&s, 0.0, 50 * 120, NULL, NULL, 0);

        snprintf(b, sizeof(b), "(mean %+.1f ppm, clamped %lu)",
                 asrc_mean_ppm(&s.a), s.a.clamped);
        check("and the correction comes back off the limit within 2 minutes",
              fabs(asrc_mean_ppm(&s.a)) < ASRC_LIMIT_PPM * 0.5, b);

        snprintf(b, sizeof(b), "(%lu laps during, %lu after)",
                 lapped_before, s.a.d.overrun - lapped_before);
        check("the interpolator never laps its buffer", s.a.d.overrun == 0, b);
    }

    /* ------------------------------------------------------------------
     * 7. RESET IS WHAT MAKES THE NEXT CALL INDEPENDENT. hsfsip called
     *    asrc_init() exactly once, at startup, so a second call inherited the
     *    first one's queue and integrator.
     * ------------------------------------------------------------------ */
    printf("\n7. A RESET CLEARS THE PREVIOUS CALL\n");
    {
        struct sim s;
        sim_init(&s);
        sim_run(&s, 700.0, 50 * 600, NULL, NULL, 0);   /* leave it wound up */
        double before = s.a.ppm;
        asrc_reset(&s.a);
        snprintf(b, sizeof(b), "(%+.1f ppm before, %+.1f after, held %.0f)",
                 before, s.a.ppm,
                 drift_buffered(&s.a.d) - (double)s.a.d.prime);
        check("reset clears the correction, store and priming state",
              fabs(s.a.ppm) < 0.001 && fabs(s.a.integ) < 0.001 &&
              drift_buffered(&s.a.d) - (double)s.a.d.prime <= 0.001 &&
              !s.a.primed, b);
        check("and keeps the tuning", s.a.on == 1 &&
              s.a.limit == ASRC_LIMIT_PPM && s.a.target == ASRC_TARGET_FRAMES * 160, "");
    }

    printf("\n%s\n", fail ? "FAILED" : "all checks passed");
    return fail;
}
