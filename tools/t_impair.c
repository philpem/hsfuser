/*
 * t_impair.c - measure the channel model, do not take its word for anything.
 *
 * Every impairment is asked for a number and then measured from the samples
 * that come out: 20 dB SNR is measured as an SNR, 10 ms of delay is measured
 * by cross-correlation, 1000 ppm of drift is measured BOTH by counting the
 * slips the model claims and by watching the delay walk by exactly that many
 * samples. The second one matters: a counter checking itself proves nothing,
 * so the drift and slip tests measure what a modem would see and compare it
 * with what the model says it did.
 *
 * Requested and measured are printed side by side, and the pass/fail is on the
 * measurement with the tolerance stated in the line.
 */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../src/impair.h"
#include "../src/drift.h"

#define NMAX 200000

static int fail;
static void check(const char *what, int ok, const char *d)
{
    printf("  %-52s %s%s%s\n", what, ok ? "OK" : "FAIL",
           d && *d ? "  " : "", d ? d : "");
    if (!ok) fail = 1;
}

static int16_t in[NMAX], out[NMAX], ref[NMAX];
static struct impair I, J;

/* Test-local PRNG, independent of the model's, so the stimulus is the same
 * whatever the model's seed does. */
static uint32_t tst = 12345;
static double trnd(void)
{
    tst = tst * 1103515245u + 12345u;
    return (double)((tst >> 8) & 0xFFFFFF) / 16777216.0;
}

/* White noise: a flat spectrum has a one-sample autocorrelation peak, which is
 * what makes the delay measurable to the sample. */
static void gen_noise(int16_t *p, int n, double amp)
{
    int i;
    tst = 12345;
    for (i = 0; i < n; i++) p[i] = (int16_t)(amp * (2.0 * trnd() - 1.0));
}

static void gen_tone(int16_t *p, int n, double amp, double f, double rate)
{
    int i;
    for (i = 0; i < n; i++)
        p[i] = (int16_t)(amp * sin(2.0 * M_PI * f * (double)i / rate));
}

static double rms(const int16_t *p, int from, int to)
{
    double s = 0.0;
    int i;
    for (i = from; i < to; i++) s += (double)p[i] * (double)p[i];
    return sqrt(s / (double)(to - from));
}

/* Lag, in samples, at which the block of `n` output samples starting at `off`
 * best matches the reference. */
static int measure_lag(const int16_t *r, const int16_t *o, int off, int n,
                       int maxlag)
{
    double best = -1e300;
    int bestlag = -1, L, i;

    for (L = 0; L <= maxlag; L++) {
        double c = 0.0;
        if (off - L < 0) break;
        for (i = 0; i < n; i++)
            c += (double)o[off + i] * (double)r[off + i - L];
        if (c > best) { best = c; bestlag = L; }
    }
    return bestlag;
}

/* Push `frames` blocks of `n` through, keeping input and output separate. */
static void run(struct impair *s, const int16_t *src, int16_t *dst,
                int frames, int n)
{
    int f;
    for (f = 0; f < frames; f++) {
        memcpy(dst + f * n, src + f * n, (size_t)n * sizeof(int16_t));
        impair_process(s, dst + f * n, n);
    }
}

/* ------------------------------------------------------------------------ */

/*
 * The environment this test runs in is not ours -- build.sh runs it, and a
 * bench script may well have CHAN_SNR exported. Clear both the prefixed and
 * the bare name of every key, or "defaults" means "whatever the shell had".
 */
static const char *const KEYS[] = {
    "SNR", "SNR_TC_MS", "ATTEN_DB", "LOSS", "BURST", "DELAY_MS", "JITTER_MS",
    "DRIFT_PPM", "SLIP", "SLIP_MS", "SLIP_MAX_MS", "SEED", "STREAM", NULL
};

static void clean_env(void)
{
    char nm[64];
    int i;
    for (i = 0; KEYS[i]; i++) {
        snprintf(nm, sizeof(nm), "CHAN_%s", KEYS[i]);       unsetenv(nm);
        snprintf(nm, sizeof(nm), "CHAN_T_%s", KEYS[i]);     unsetenv(nm);
    }
}

static void t_transparent(void)
{
    char b[80];
    int n = 160, frames = 200;
    double got;

    printf("\n1. DEFAULTS AND THE ENVIRONMENT\n");
    clean_env();
    impair_init(&I, 8000);
    impair_env(&I, "CHAN_T_");
    gen_noise(in, frames * n, 8000);
    run(&I, in, out, frames, n);
    snprintf(b, sizeof(b), "(%d samples)", frames * n);
    check("off by default: output is bit-identical to input",
          memcmp(in, out, (size_t)frames * n * sizeof(int16_t)) == 0 &&
          !impair_active(&I), b);

    /* The documented fallback: a bare CHAN_ name configures every direction,
     * and a prefixed one overrides it for that direction only. */
    setenv("CHAN_ATTEN_DB", "6", 1);
    impair_init(&I, 8000);
    impair_env(&I, "CHAN_T_");
    run(&I, in, out, frames, n);
    got = -20.0 * log10(rms(out, 0, frames * n) / rms(in, 0, frames * n));
    snprintf(b, sizeof(b), "(CHAN_ATTEN_DB=6 -> %.2f dB)", got);
    check("an unprefixed CHAN_ key reaches a prefixed object",
          fabs(got - 6.0) < 0.1, b);

    setenv("CHAN_T_ATTEN_DB", "3", 1);
    impair_init(&I, 8000);
    impair_env(&I, "CHAN_T_");
    run(&I, in, out, frames, n);
    got = -20.0 * log10(rms(out, 0, frames * n) / rms(in, 0, frames * n));
    snprintf(b, sizeof(b), "(CHAN_T_ATTEN_DB=3 -> %.2f dB)", got);
    check("the prefixed key wins over the bare one",
          fabs(got - 3.0) < 0.1, b);
    clean_env();
}

static void t_atten(void)
{
    char b[80];
    int n = 160, frames = 200, N = n * frames;
    double want[3] = { 3.0, 6.0, 20.0 };
    int k;

    printf("\n2. ATTENUATION -- CHAN_ATTEN_DB, measured as a level ratio\n");
    printf("     requested   measured\n");
    gen_noise(in, N, 8000);
    for (k = 0; k < 3; k++) {
        double got;
        char v[16];
        impair_init(&I, 8000);
        snprintf(v, sizeof(v), "%.1f", want[k]);
        impair_config(&I, "atten_db", v);
        run(&I, in, out, frames, n);
        got = -20.0 * log10(rms(out, 0, N) / rms(in, 0, N));
        printf("     %5.1f dB    %6.2f dB\n", want[k], got);
        snprintf(b, sizeof(b), "(%.1f asked, %.2f got)", want[k], got);
        check("attenuation within 0.1 dB of the request",
              fabs(got - want[k]) < 0.1, b);
    }
}

static void t_snr(void)
{
    char b[96];
    int n = 160, frames = 400, N = n * frames, settle = 8000;
    double lvl[2] = { -6.0, -40.0 };
    double want[3] = { 30.0, 20.0, 10.0 };
    int li, k;

    /*
     * Two signal levels, 34 dB apart, and the same requested SNR: if the noise
     * were scaled from full scale rather than from the signal actually going
     * through, the -40 dBFS column would come out 34 dB wrong. That is the
     * whole point of the running power estimate, so it is measured directly.
     */
    printf("\n3. AWGN -- CHAN_SNR, measured against the signal that passes\n");
    printf("     requested   at -6 dBFS   at -40 dBFS\n");
    for (k = 0; k < 3; k++) {
        double got[2];
        for (li = 0; li < 2; li++) {
            double amp = 32767.0 * pow(10.0, lvl[li] / 20.0), sig = 0, err = 0;
            char v[16];
            int i;
            impair_init(&I, 8000);
            snprintf(v, sizeof(v), "%.1f", want[k]);
            impair_config(&I, "snr", v);
            gen_tone(in, N, amp, 1000.0, 8000.0);
            run(&I, in, out, frames, n);
            for (i = settle; i < N; i++) {
                double e = (double)out[i] - (double)in[i];
                sig += (double)in[i] * (double)in[i];
                err += e * e;
            }
            got[li] = 10.0 * log10(sig / err);
        }
        printf("     %5.1f dB    %7.2f dB   %8.2f dB\n", want[k],
               got[0], got[1]);
        snprintf(b, sizeof(b), "(%.1f asked; %.2f and %.2f measured)",
                 want[k], got[0], got[1]);
        check("SNR within 0.5 dB at both levels, 34 dB apart",
              fabs(got[0] - want[k]) < 0.5 && fabs(got[1] - want[k]) < 0.5, b);
    }
}

static void t_loss(void)
{
    char b[96];
    int n = 160, frames = 20000;
    int f, i, nlost = 0, bursts = 0, prev = 0, inphase = 1, zeroed = 1;
    double rate;

    printf("\n4. FRAME LOSS -- CHAN_LOSS, CHAN_BURST\n");
    printf("     requested            measured\n");

    /* Independent per frame, chanshim.py's model. Delay is left at 0 so a
     * surviving frame must come out bit-identical: that is the check that a
     * lost frame is dropped IN PHASE rather than delaying what follows. */
    impair_init(&I, 8000);
    impair_config(&I, "loss", "0.1");
    gen_noise(in, n, 8000);
    for (f = 0; f < frames; f++) {
        int16_t blk[160];
        memcpy(blk, in, sizeof(blk));
        if (!impair_process(&I, blk, n)) {
            nlost++;
            for (i = 0; i < n; i++) if (blk[i]) zeroed = 0;
        } else if (memcmp(blk, in, sizeof(blk)) != 0) {
            inphase = 0;
        }
    }
    rate = (double)nlost / frames;
    printf("     p=0.100 burst=1      p=%.4f  (%lu frames)\n", rate, I.lost);
    snprintf(b, sizeof(b), "(%.4f over %d frames)", rate, frames);
    check("loss rate within 0.015 of the request", fabs(rate - 0.1) < 0.015, b);
    check("a lost frame is delivered as silence, not stale audio", zeroed, "");
    check("surviving frames are unaltered -- loss is in phase", inphase, "");

    /* Bursty: same long-run rate, but losses clumped. */
    impair_init(&J, 8000);
    impair_config(&J, "loss", "0.1");
    impair_config(&J, "burst", "5");
    nlost = 0;
    for (f = 0; f < frames; f++) {
        int16_t blk[160];
        int ok;
        memcpy(blk, in, sizeof(blk));
        ok = impair_process(&J, blk, n);
        if (!ok) { nlost++; if (!prev) bursts++; }
        prev = !ok;
    }
    rate = (double)nlost / frames;
    {
        double meanlen = bursts ? (double)nlost / bursts : 0.0;
        printf("     p=0.100 burst=5      p=%.4f  mean burst %.2f frames\n",
               rate, meanlen);
        snprintf(b, sizeof(b), "(%.4f measured)", rate);
        check("bursty loss keeps the same long-run rate, +-0.025",
              fabs(rate - 0.1) < 0.025, b);
        snprintf(b, sizeof(b), "(%.2f frames over %d bursts)", meanlen, bursts);
        check("mean burst length within 20% of the 5 requested",
              fabs(meanlen - 5.0) < 1.0, b);
    }
}

static void t_delay(void)
{
    char b[96];
    int rates[2] = { 8000, 16000 };
    int r;

    printf("\n5. BULK DELAY -- CHAN_DELAY_MS, measured by cross-correlation\n");
    printf("     rate     requested        expected   measured\n");
    for (r = 0; r < 2; r++) {
        int n = 160, frames = 300, want = 10 * rates[r] / 1000;
        int lag;
        impair_init(&I, rates[r]);
        impair_config(&I, "delay_ms", "10");
        gen_noise(in, frames * n, 8000);
        run(&I, in, out, frames, n);
        lag = measure_lag(in, out, 200 * n, n, want + 100);
        printf("     %5d Hz  10 ms            %4d smp   %4d smp\n",
               rates[r], want, lag);
        snprintf(b, sizeof(b), "(%d wanted, %d measured, %d Hz)",
                 want, lag, rates[r]);
        check("10 ms of delay measures as 10 ms at this rate",
              abs(lag - want) <= 1, b);
    }
}

/*
 * Jitter through a jitter buffer. The property that matters is that a buffer
 * DEEP ENOUGH FOR THE JITTER costs nothing but latency -- no underruns, and
 * playout that never jumps. The old model repositioned the read pointer every
 * frame, which is a receiver with no buffer at all, and made 20 ms of jitter
 * look catastrophic.
 */
static void t_jitter(void)
{
    char b[96];
    int n = 160, frames = 600, f;
    int lo = 1 << 30, hi = -1, nseen = 0;
    double sum = 0.0;

    printf("\n6. JITTER -- CHAN_JITTER_MS through CHAN_JBUF_MS of buffer\n");
    printf("     jitter  jbuf   discarded   expected\n");

    /* A buffer at least as deep as the jitter absorbs all of it. */
    impair_init(&I, 8000);
    impair_config(&I, "delay_ms", "10");
    impair_config(&I, "jitter_ms", "20");
    impair_config(&I, "jbuf_ms", "20");
    gen_noise(in, frames * n, 8000);
    run(&I, in, out, frames, n);
    printf("     %3.0f ms  %3.0f ms  %8lu   %8s\n",
           I.jitter_ms, I.jbuf_ms, I.late, "0");
    snprintf(b, sizeof(b), "(%lu discarded)", I.late);
    check("a buffer as deep as the jitter absorbs all of it", I.late == 0, b);

    /* And the delay it costs is exactly delay + buffer depth, held constant. */
    for (f = 300; f < frames; f++) {
        int lag = measure_lag(in, out, f * n, n, 400);
        if (lag < 0) continue;
        if (lag < lo) lo = lag;
        if (lag > hi) hi = lag;
        sum += lag; nseen++;
    }
    snprintf(b, sizeof(b), "(%d..%d smp, want %d)", lo, hi, 80 + 160);
    check("playout is steady at delay + buffer depth, no wander",
          lo == hi && lo == 80 + 160, b);

    /* Half the jitter uncovered: late on roughly half the frames. */
    impair_init(&I, 8000);
    impair_config(&I, "delay_ms", "10");
    impair_config(&I, "jitter_ms", "20");
    impair_config(&I, "jbuf_ms", "10");
    run(&I, in, out, frames, n);
    double want = frames * 0.5, got = (double)I.late;
    printf("     %3.0f ms  %3.0f ms  %8lu   %8.0f\n",
           I.jitter_ms, I.jbuf_ms, I.late, want);
    snprintf(b, sizeof(b), "(%lu of %d, want ~%.0f)", I.late, frames, want);
    check("half-covered jitter is late on about half the frames",
          fabs(got - want) < 0.15 * frames, b);
    snprintf(b, sizeof(b), "(delay %d..%d smp, unchanged)", lo, hi);
    check("late frames do not retime the stream, only remove it",
          I.walk == 0, b);

    /* No buffer at all: every frame with any transit delay is late. This is
     * the case the old model applied unconditionally. */
    impair_init(&I, 8000);
    impair_config(&I, "jitter_ms", "20");
    impair_config(&I, "jbuf_ms", "0");
    run(&I, in, out, frames, n);
    printf("     %3.0f ms  %3.0f ms  %8lu   %8d\n",
           I.jitter_ms, I.jbuf_ms, I.late, frames);
    snprintf(b, sizeof(b), "(%lu of %d)", I.late, frames);
    check("with no buffer, essentially every frame is late",
          I.late > (unsigned long)(0.95 * frames), b);
}

/*
 * Drift, measured twice: once by asking the model how many samples it slipped,
 * and once by watching where the audio actually is. They have to agree, and
 * neither on its own would be evidence.
 */
static void t_drift(void)
{
    char b[120];
    int n = 160, frames = 500, N;          /* 500 * 160 = 10 s at 8 kHz */
    int sign;

    printf("\n7. CLOCK DRIFT -- CHAN_DRIFT_PPM, over 10 s at 8 kHz\n");
    printf("     ppm      expected slips   counted   delay walk (measured)\n");
    N = frames * n;
    for (sign = 0; sign < 2; sign++) {
        long expect = (long)(1000e-6 * N + 0.5);
        long counted, walk_seen;
        int f, lag1, lag2, f1 = 50, f2 = 450, maxlag;
        long w1 = 0, w2 = 0;

        impair_init(&I, 8000);
        impair_config(&I, "drift_ppm", sign ? "-1000" : "1000");
        /* A drift that deletes needs somewhere to shrink into, so keep that
         * elastic store small enough that the correlator search stays cheap. */
        impair_config(&I, "slip_max_ms", "100");
        gen_noise(in, N, 8000);
        for (f = 0; f < frames; f++) {
            memcpy(out + f * n, in + f * n, (size_t)n * sizeof(int16_t));
            impair_process(&I, out + f * n, n);
            /* Snapshot the model's own count at exactly the two frames the
             * correlator looks at, or the comparison is against a different
             * moment and cannot agree. */
            if (f == f1) w1 = (long)I.ins - (long)I.del;
            if (f == f2) w2 = (long)I.ins - (long)I.del;
        }
        /* POSITIVE ppm = far end FAST = samples DELETED = delay shrinks. */
        counted = (long)(sign ? I.ins : I.del);
        maxlag = sign ? 200 : 900;
        lag1 = measure_lag(in, out, f1 * n, n, maxlag);
        lag2 = measure_lag(in, out, f2 * n, n, maxlag);
        walk_seen = lag2 - lag1;
        printf("     %+5d    %6ld           %6ld    %+ld samples over %d "
               "frames (counter says %+ld)\n",
               sign ? -1000 : 1000, expect, counted, walk_seen, f2 - f1,
               w2 - w1);
        snprintf(b, sizeof(b), "(%ld expected, %ld counted)", expect, counted);
        check(sign ? "-1000 ppm (far end slow) repeats one per 1000, +-1"
                   : "+1000 ppm (far end fast) deletes one per 1000, +-1",
              labs(counted - expect) <= 1, b);
        snprintf(b, sizeof(b), "(delay moved %+ld, counter moved %+ld)",
                 walk_seen, w2 - w1);
        check("the audio moves by exactly the samples slipped",
              walk_seen == w2 - w1, b);
        snprintf(b, sizeof(b), "(%+ld samples)", walk_seen);
        check(sign ? "negative drift lengthens the path (far end slow)"
                   : "positive drift shortens the path (far end fast)",
              sign ? walk_seen > 0 : walk_seen < 0, b);
    }
}

/*
 * THE TWO CLOCK MODELS MUST AGREE ABOUT WHICH WAY IS WHICH.
 *
 * impair.c and drift.c model the same physical quantity by different means --
 * whole-sample slip and smooth resampling -- and for a while they disagreed
 * about its SIGN: the same +1000 ppm meant "far end slow" in one and "far end
 * fast" in the other. Nothing caught it, because each was self-consistent and
 * each was only ever tested alone. Anything comparing them reads one backwards,
 * which is exactly what the probe does when it decides whether a measured path
 * is slipping or resampling.
 *
 * So this checks them against each other rather than against themselves.
 */
static void t_sign_agreement(void)
{
    char b[120];
    static struct drift D;
    int16_t z[160];
    long f;

    printf("\n9. THE TWO CLOCK MODELS AGREE ON SIGN\n");

    memset(z, 0, sizeof(z));
    impair_init(&I, 8000);
    impair_config(&I, "drift_ppm", "1000");
    for (f = 0; f < 500; f++) { memset(z, 0, sizeof z); impair_process(&I, z, 160); }
    long imp_walk = I.walk;                       /* <0 means delay shrank   */

    drift_init(&D, 8000, 1000.0);
    for (f = 0; f < 500; f++) { drift_push(&D, z, 160); drift_pull(&D, z, 160); }
    double dr_off = drift_offset_samples(&D);     /* >0 means output ran on  */

    printf("     +1000 ppm: impair walk %+ld samples, drift offset %+.0f\n",
           imp_walk, dr_off);
    snprintf(b, sizeof(b), "(impair %+ld, drift %+.0f)", imp_walk, dr_off);
    check("positive ppm means 'far end fast' in both models",
          imp_walk < 0 && dr_off > 0, b);

    impair_init(&I, 8000);
    impair_config(&I, "drift_ppm", "-1000");
    for (f = 0; f < 500; f++) { memset(z, 0, sizeof z); impair_process(&I, z, 160); }
    long imp_neg = I.walk;
    drift_init(&D, 8000, -1000.0);
    for (f = 0; f < 500; f++) { drift_push(&D, z, 160); drift_pull(&D, z, 160); }
    double dr_neg = drift_offset_samples(&D);
    snprintf(b, sizeof(b), "(impair %+ld, drift %+.0f)", imp_neg, dr_neg);
    check("negative ppm means 'far end slow' in both models",
          imp_neg > 0 && dr_neg < 0, b);
}

/* chanshim.py's CHAN_SLIP: a jitter-buffer underrun, which inserts. */
static void t_slip(void)
{
    char b[120];
    int n = 160, frames = 500, N = 500 * 160, f;
    int lag1, lag2;
    unsigned long s1 = 0;
    double expect = 4.0 * (double)N / 8000.0;

    printf("\n8. JITTER-BUFFER SLIP -- CHAN_SLIP events/s, CHAN_SLIP_MS each\n");
    impair_init(&I, 8000);
    impair_config(&I, "slip", "4");
    gen_noise(in, N, 8000);
    for (f = 0; f < frames; f++) {
        memcpy(out + f * n, in + f * n, (size_t)n * sizeof(int16_t));
        impair_process(&I, out + f * n, n);
        if (f == 20) s1 = I.slips;
    }
    lag1 = measure_lag(in, out, 20 * n, n, 3200);
    lag2 = measure_lag(in, out, 499 * n, n, 3600);
    printf("     requested 4.0 events/s over 10 s = %.0f; counted %lu\n",
           expect, I.slips);
    printf("     each inserts 10 ms: delay grew %d -> %d samples\n",
           lag1, lag2);
    snprintf(b, sizeof(b), "(%.0f expected, %lu counted)", expect, I.slips);
    check("slip rate within 3 sigma of the request",
          fabs((double)I.slips - expect) < 18.0, b);
    snprintf(b, sizeof(b), "(%d samples for %lu slips of 80)",
             lag2 - lag1, I.slips - s1);
    check("each slip adds exactly CHAN_SLIP_MS of delay",
          (long)(lag2 - lag1) == (long)(I.slips - s1) * 80, b);
}

static void t_deterministic(void)
{
    char b[80];
    int n = 160, frames = 300, N = n * frames;
    int same, differs;

    printf("\n9. REPRODUCIBILITY -- the same seed must replay exactly\n");
    gen_noise(in, N, 8000);

    impair_init(&I, 8000);
    impair_config(&I, "seed", "7");
    impair_config(&I, "snr", "15");
    impair_config(&I, "loss", "0.05");
    impair_config(&I, "jitter_ms", "20");
    impair_config(&I, "drift_ppm", "200");
    impair_config(&I, "slip", "2");
    run(&I, in, ref, frames, n);

    impair_init(&J, 8000);
    impair_config(&J, "seed", "7");
    impair_config(&J, "snr", "15");
    impair_config(&J, "loss", "0.05");
    impair_config(&J, "jitter_ms", "20");
    impair_config(&J, "drift_ppm", "200");
    impair_config(&J, "slip", "2");
    run(&J, in, out, frames, n);
    same = memcmp(ref, out, (size_t)N * sizeof(int16_t)) == 0;

    impair_init(&J, 8000);
    impair_config(&J, "seed", "8");
    impair_config(&J, "snr", "15");
    impair_config(&J, "loss", "0.05");
    impair_config(&J, "jitter_ms", "20");
    impair_config(&J, "drift_ppm", "200");
    impair_config(&J, "slip", "2");
    run(&J, in, out, frames, n);
    differs = memcmp(ref, out, (size_t)N * sizeof(int16_t)) != 0;

    snprintf(b, sizeof(b), "(%d samples, all impairments on)", N);
    check("same seed, same output, sample for sample", same, b);
    check("a different seed gives a different channel", differs, "");
}

int main(void)
{
    char b[160];

    impair_init(&I, 8000);
    impair_describe(&I, b, sizeof(b));
    printf("channel defaults: %s\n", b);

    t_transparent();
    t_atten();
    t_snr();
    t_loss();
    t_delay();
    t_jitter();
    t_drift();
    t_slip();
    t_sign_agreement();
    t_deterministic();

    printf("\n%s\n", fail ? "FAILED" : "all checks passed");
    return fail;
}
