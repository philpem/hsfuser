/*
 * t_probe.c - calibrate the probe against paths whose answers we already know.
 *
 * This is the point of the exercise, not an afterthought. A probe is only worth
 * pointing at an unknown trunk if it has first been shown to recover the right
 * answer from impairments we dialled in ourselves: A-law must come back as
 * A-law, 30 ms of delay as 30 ms, 200 ppm as 200 ppm, and an echo planted at a
 * known delay and level as that delay and level. Everything here compares a
 * measurement against a number chosen in advance.
 *
 * The channel pieces used to build those known paths -- g711.c, linemodel.c,
 * impair.c, drift.c -- are each independently tested by their own t_*.c, so a
 * disagreement here points at the probe rather than at the reference.
 */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../src/probe.h"
#include "../src/wavio.h"
#include "../src/g711.h"
#include "../src/linemodel.h"
#include "../src/impair.h"
#include "../src/drift.h"

static int fail;
static void check(const char *what, int ok, const char *d)
{
    printf("  %-50s %s%s%s\n", what, ok ? "OK" : "FAIL",
           d && *d ? "  " : "", d ? d : "");
    if (!ok) fail = 1;
}

/* Short sections: the point is coverage of every measurement, not resolution.
 * The clock run is the one that cannot be shortened much, since ppm only
 * resolves with elapsed time. */
static void test_cfg(struct probe_cfg *c)
{
    probe_cfg_default(c);
    c->codec_s  = 1.0;
    c->step_s   = 0.10;
    c->level_s  = 0.20;
    c->vad_s    = 0.5;
    c->clock_s  = 8.0;
}

#define MAXN 300000
static int16_t ref[MAXN], rx[MAXN], tmp[MAXN];
static struct probe_report R;
static struct probe_cfg C;

int main(void)
{
    char b[160];
    int n, i;

    test_cfg(&C);
    n = probe_len(&C);
    if (n > MAXN) { printf("stimulus too long\n"); return 1; }
    probe_stimulus(&C, ref);

    printf("t_probe - the probe against known answers\n\n");
    printf("stimulus %d samples (%.1f s)\n\n", n, (double)n / PROBE_RATE);

    /* --------------------------------------------------------------------
     * 1. ECHO. Plant one at a chosen delay and level, and see it recovered.
     *    This is the measurement our channel model has no term for at all,
     *    so getting it right is what would justify adding one.
     * ------------------------------------------------------------------ */
    printf("1. ECHO, fitted as an impulse response\n");
    {
        const int D = 96;              /* 12 ms -- a local hybrid, not a trunk */
        const double G = 0.30;         /* -10.5 dB */
        memset(rx, 0, sizeof(int16_t) * n);
        for (i = D; i < n; i++) rx[i] = (int16_t)(G * ref[i - D]);

        memset(&R, 0, sizeof(R));
        probe_echo_fit(ref, rx, n, PROBE_ECHO_TAPS, &R);

        snprintf(b, sizeof(b), "(%d path(s), first at %.1f ms, want %.1f)",
                 R.echoes, R.echoes ? R.echo_delay_ms[0] : -1.0,
                 D * 1000.0 / PROBE_RATE);
        check("finds the echo, at the delay it was planted at",
              R.echoes >= 1 &&
              fabs(R.echo_delay_ms[0] - D * 1000.0 / PROBE_RATE) < 0.5, b);

        snprintf(b, sizeof(b), "(%.1f dB, want %.1f)",
                 R.echoes ? R.echo_return_db[0] : 0.0, 20.0 * log10(G));
        check("recovers its level within 1 dB",
              R.echoes && fabs(R.echo_return_db[0] - 20.0*log10(G)) < 1.0, b);

        snprintf(b, sizeof(b), "(tap %d = %.3f, want %.3f)", D,
                 R.echo_taps > D ? R.echo_h[D] : 0.0, G);
        check("the fitted tap is the echo gain itself",
              R.echo_taps > D && fabs(R.echo_h[D] - G) < 0.03, b);

        snprintf(b, sizeof(b), "(%.1f dB)", R.erle_db);
        check("explains nearly all of what came back", R.erle_db > 25.0, b);

        /* Two hybrids, near and far, must not be reported as one. */
        const int D2 = 240;
        for (i = 0; i < n; i++) {
            double v = 0.0;
            if (i >= D)  v += G * ref[i - D];
            if (i >= D2) v += 0.15 * ref[i - D2];
            rx[i] = (int16_t)v;
        }
        memset(&R, 0, sizeof(R));
        probe_echo_fit(ref, rx, n, PROBE_ECHO_TAPS, &R);
        snprintf(b, sizeof(b), "(%d found: %.1f, %.1f ms)", R.echoes,
                 R.echoes > 0 ? R.echo_delay_ms[0] : -1.0,
                 R.echoes > 1 ? R.echo_delay_ms[1] : -1.0);
        check("two echo paths are reported separately", R.echoes >= 2, b);
    }

    /* --------------------------------------------------------------------
     * 2. A TRANSPARENT PATH must measure as transparent. Anything the probe
     *    reports here is an artefact of the probe itself.
     * ------------------------------------------------------------------ */
    printf("\n2. LOOPBACK\n");
    {
        memcpy(rx, ref, sizeof(int16_t) * n);
        check("analyses", probe_analyse(&C, ref, rx, NULL, 0, &R) == 0, "");

        snprintf(b, sizeof(b), "(%.2f%% A-law, %.2f%% mu-law)",
                 R.alaw_pct, R.ulaw_pct);
        check("reports no codec", R.codec == G711_NONE, b);

        double worst = 0;
        for (i = 0; i < R.nfreq; i++)
            if (fabs(R.resp_db[i]) > worst) worst = fabs(R.resp_db[i]);
        snprintf(b, sizeof(b), "(worst %.2f dB)", worst);
        check("response is flat", worst < 0.5, b);

        snprintf(b, sizeof(b), "(%.2f samples)", R.delay_samples);
        check("no delay", fabs(R.delay_samples) < 1.0, b);

        snprintf(b, sizeof(b), "(%+.2f ppm, residual %.3f)",
                 R.ppm, R.worst_residual);
        check("no clock offset", fabs(R.ppm) < 1.0, b);
        check("not reported as slipping", R.slipping == 0, "");

        snprintf(b, sizeof(b), "(%d frames)", R.lost_frames);
        check("no loss", R.lost_frames == 0, b);

        snprintf(b, sizeof(b), "(worst %+.2f dB)", R.lin_worst_db);
        check("transmit level tracks 1:1", fabs(R.lin_worst_db) < 1.5, b);
        check("no AGC suspected", !R.compressing, "");
    }

    /* --------------------------------------------------------------------
     * 3. CODEC. The headline capability: which companding law the far end's
     *    decoder used, from where the samples land.
     * ------------------------------------------------------------------ */
    printf("\n3. CODEC DETECTION\n");
    {
        memcpy(rx, ref, sizeof(int16_t) * n);
        g711_roundtrip(rx, n, G711_ALAW);
        probe_analyse(&C, ref, rx, NULL, 0, &R);
        snprintf(b, sizeof(b), "(%.1f%% on grid, %d levels, one pass %.0f%%)",
                 R.alaw_pct, R.levels_used, R.single_pass_pct);
        check("A-law is identified as A-law", R.codec == G711_ALAW, b);
        check("and recognised as a single pass", R.single_pass_pct > 99.0, "");

        memcpy(rx, ref, sizeof(int16_t) * n);
        g711_roundtrip(rx, n, G711_ULAW);
        probe_analyse(&C, ref, rx, NULL, 0, &R);
        snprintf(b, sizeof(b), "(%.1f%% on grid, %d levels)",
                 R.ulaw_pct, R.levels_used);
        check("mu-law is identified as mu-law", R.codec == G711_ULAW, b);

        /*
         * TANDEM, which is what the bench notes suspect on the cross-operator
         * trunk. A-law then mu-law then A-law still lands on the A-law grid --
         * so grid membership alone cannot see it -- but not on the points a
         * single pass would have chosen.
         */
        memcpy(rx, ref, sizeof(int16_t) * n);
        g711_roundtrip(rx, n, G711_ALAW);
        g711_roundtrip(rx, n, G711_ULAW);
        g711_roundtrip(rx, n, G711_ALAW);
        probe_analyse(&C, ref, rx, NULL, 0, &R);
        snprintf(b, sizeof(b), "(grid %.1f%%, one pass %.1f%%, %d levels)",
                 R.alaw_pct, R.single_pass_pct, R.levels_used);
        check("tandem still lands on the final grid", R.codec == G711_ALAW, b);
        check("but is not mistaken for a single pass",
              R.single_pass_pct < 99.0, b);
    }

    /* --------------------------------------------------------------------
     * 4. FREQUENCY RESPONSE against the curve linemodel.c claims to have.
     * ------------------------------------------------------------------ */
    printf("\n4. FREQUENCY RESPONSE\n");
    {
        static struct linemodel lm;
        double worst = 0, at = 0;
        linemodel_init(&lm, PROBE_RATE, 0.0);
        memcpy(rx, ref, sizeof(int16_t) * n);
        linemodel_process(&lm, rx, n);
        probe_analyse(&C, ref, rx, NULL, 0, &R);

        for (i = 0; i < R.nfreq; i++) {
            /* The probe reports relative to 1 kHz, so compare like with like. */
            double want = linemodel_target_db(R.freq[i], 0.0)
                        - linemodel_target_db(1000.0, 0.0);
            double err = fabs(R.resp_db[i] - want);
            if (R.freq[i] <= 3400 && err > worst) { worst = err; at = R.freq[i]; }
        }
        snprintf(b, sizeof(b), "(worst %.2f dB at %.0f Hz)", worst, at);
        check("recovers the line curve to 3400 Hz within 2 dB", worst < 2.0, b);

        /*
         * The threshold moved with the curve. This asserted < -3 dB because
         * the VG204 fit put -6.2 dB here; the curve measured on the bench puts
         * -2.2, and the probe recovering exactly that is the test passing, not
         * failing. Kept as a real assertion rather than widened to nothing --
         * the band edge must still roll off, just by what a real hop does.
         */
        snprintf(b, sizeof(b), "(%.1f dB at 3400)",
                 R.nfreq > 12 ? R.resp_db[12] : 0.0);
        check("sees the band edge roll off",
              R.resp_db[12] < -1.0 && R.resp_db[12] > -4.0, b);
    }

    /* --------------------------------------------------------------------
     * 5. DELAY and LOSS, dialled in through impair.c.
     * ------------------------------------------------------------------ */
    printf("\n5. DELAY AND LOSS\n");
    {
        static struct impair I;
        impair_init(&I, PROBE_RATE);
        impair_config(&I, "delay_ms", "30");
        memcpy(rx, ref, sizeof(int16_t) * n);
        for (i = 0; i + PROBE_FRAME <= n; i += PROBE_FRAME)
            impair_process(&I, rx + i, PROBE_FRAME);
        probe_analyse(&C, ref, rx, NULL, 0, &R);
        snprintf(b, sizeof(b), "(%.1f samples, want 240)", R.delay_samples);
        check("30 ms of delay measures as 30 ms",
              fabs(R.delay_samples - 240.0) < 4.0, b);

        impair_init(&I, PROBE_RATE);
        impair_config(&I, "loss", "0.02");
        memcpy(rx, ref, sizeof(int16_t) * n);
        for (i = 0; i + PROBE_FRAME <= n; i += PROBE_FRAME)
            impair_process(&I, rx + i, PROBE_FRAME);
        probe_analyse(&C, ref, rx, NULL, 0, &R);
        snprintf(b, sizeof(b), "(%.2f%%, dialled 2%%)", R.loss_pct);
        check("2%% loss is seen as roughly 2%%",
              R.loss_pct > 1.0 && R.loss_pct < 3.5, b);
    }

    /* --------------------------------------------------------------------
     * 6. CLOCK. The measurement the whole RTP question turns on: not just how
     *    much offset, but whether the path resamples or slips.
     * ------------------------------------------------------------------ */
    printf("\n6. CLOCK OFFSET, AND THE REGIME\n");
    {
        static struct drift D;
        drift_init(&D, PROBE_RATE, 200.0);
        memset(rx, 0, sizeof(int16_t) * n);
        /* Frame at a time, as the exchange drives it. drift.c's ring is 8192
         * samples; pushing a whole run in one go laps it and reads back noise,
         * which looks exactly like a path too broken to measure. */
        for (i = 0; i + PROBE_FRAME <= n; i += PROBE_FRAME) {
            drift_push(&D, ref + i, PROBE_FRAME);
            drift_pull(&D, rx + i, PROBE_FRAME);
        }
        probe_analyse(&C, ref, rx, NULL, 0, &R);
        snprintf(b, sizeof(b), "(%+.1f ppm +/- %.1f, want +200)",
                 R.ppm, R.ppm_stderr);
        check("200 ppm of smooth offset measures as 200 ppm",
              fabs(R.ppm - 200.0) < 25.0, b);
        snprintf(b, sizeof(b), "(residual %.3f samples, %d jumps)",
                 R.worst_residual, R.jumps);
        check("and is correctly called SMOOTH", R.slipping == 0, b);

        /* The same nominal offset, done by slipping whole samples. */
        static struct impair I;
        impair_init(&I, PROBE_RATE);
        /* Keep the elastic store small: a deleting drift is pre-charged a pad
         * of CHAN_SLIP_MAX_MS, and the default 500 ms puts the whole signal
         * beyond the correlator's search window. */
        impair_config(&I, "slip_max_ms", "50");
        impair_config(&I, "drift_ppm", "200");
        memcpy(rx, ref, sizeof(int16_t) * n);
        for (i = 0; i + PROBE_FRAME <= n; i += PROBE_FRAME)
            impair_process(&I, rx + i, PROBE_FRAME);
        probe_analyse(&C, ref, rx, NULL, 0, &R);
        snprintf(b, sizeof(b), "(%+.1f ppm, residual %.3f, %d jumps)",
                 R.ppm, R.worst_residual, R.jumps);
        check("slip of the same size is called SLIPPING", R.slipping == 1, b);
        /*
         * SIGN AS WELL AS MAGNITUDE. This once had to check magnitude only,
         * because impair.c and drift.c disagreed about which way positive ppm
         * pointed and the probe necessarily read one of them backwards. That
         * is now fixed in the models -- positive means the far end is fast in
         * both -- so the sign is a real assertion again, and this is the place
         * it would show up if either model were flipped back.
         */
        snprintf(b, sizeof(b), "(%+.1f ppm, want +200)", R.ppm);
        check("and its sign and magnitude are right",
              fabs(R.ppm - 200.0) < 30.0, b);
    }

    /* --------------------------------------------------------------------
     * 7. THE RECORDING, which is the deliverable a trunk call actually
     *    produces. Write TX and RX, read them back, and confirm the analysis
     *    off the file matches the analysis done live.
     * ------------------------------------------------------------------ */
    printf("\n7. RECORDING AND OFFLINE ANALYSIS\n");
    {
        struct wavwriter w;
        struct probe_report Rlive, Rfile;
        static int16_t rtx[MAXN], rrx[MAXN];
        const char *path = "/tmp/t_probe.wav";
        int rate = 0;
        long got;

        /* A path with something to find in it: A-law, a line, and an echo. */
        static struct linemodel lm;
        linemodel_init(&lm, PROBE_RATE, 0.0);
        memcpy(rx, ref, sizeof(int16_t) * n);
        linemodel_process(&lm, rx, n);
        g711_roundtrip(rx, n, G711_ALAW);

        if (wav_create(&w, path) != 0) { check("wav_create", 0, path); goto done; }
        /* Written in frame slots, exactly as a live capture would be, and
         * NOT time-aligned -- the offset between the channels is the delay. */
        for (i = 0; i + PROBE_FRAME <= n; i += PROBE_FRAME)
            wav_write(&w, ref + i, rx + i, PROBE_FRAME);
        check("recording written", wav_close(&w) == 0, path);

        got = wav_read(path, rtx, rrx, MAXN, &rate);
        snprintf(b, sizeof(b), "(%ld samples at %d Hz)", got, rate);
        check("reads back at the right rate and length",
              got > 0 && rate == PROBE_RATE && got >= n - PROBE_FRAME, b);

        check("TX channel survives the round trip",
              got > 0 && memcmp(rtx, ref, (size_t)(got) * sizeof(int16_t)) == 0, "");
        check("RX channel survives the round trip",
              got > 0 && memcmp(rrx, rx, (size_t)(got) * sizeof(int16_t)) == 0, "");

        probe_analyse(&C, ref, rx, NULL, 0, &Rlive);
        probe_analyse(&C, rtx, rrx, NULL, 0, &Rfile);
        snprintf(b, sizeof(b), "(live %s / file %s)",
                 Rlive.codec == G711_ALAW ? "A-law" : "?",
                 Rfile.codec == G711_ALAW ? "A-law" : "?");
        check("offline analysis reproduces the live one",
              Rlive.codec == Rfile.codec &&
              fabs(Rlive.delay_samples - Rfile.delay_samples) < 1.0 &&
              fabs(Rlive.ppm - Rfile.ppm) < 1.0, b);

        /*
         * And the point of recording TX alongside RX: the echo path can be
         * recovered from the file alone, with no special stimulus, which is
         * what makes a recording of an ordinary modem call worth having.
         */
        for (i = 0; i < n; i++) {
            double v = (double)rx[i];
            if (i >= 64) v += 0.25 * (double)ref[i - 64];
            rrx[i] = (int16_t)(v > 32767 ? 32767 : (v < -32768 ? -32768 : v));
        }
        memset(&Rfile, 0, sizeof(Rfile));
        probe_echo_fit(ref, rrx, n, PROBE_ECHO_TAPS, &Rfile);
        snprintf(b, sizeof(b), "(%.1f ms, want 8.0)",
                 Rfile.echoes ? Rfile.echo_delay_ms[0] : -1.0);
        check("echo recoverable from TX+RX alone, no special signal",
              Rfile.echoes >= 1 &&
              fabs(Rfile.echo_delay_ms[0] - 8.0) < 0.5, b);
        remove(path);
    }

done:
    printf("\n%s\n", fail ? "FAILED" : "all checks passed");
    return fail;
}
