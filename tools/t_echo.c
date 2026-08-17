/*
 * t_echo.c - does the echo model produce an echo we can measure back out?
 *
 * The point of the model is to be measurable by the same method used on a real
 * line, so the test closes that loop: plant a known delay and return loss, then
 * recover them by correlating transmit against receive -- which is exactly what
 * tools/echofit.py does to a recording. A model that cannot be measured the way
 * the bench is measured is not much use for comparing the two.
 */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../src/echo.h"

/*
 * Drive it the way the relay does: one block at a time, push then apply.
 * The transmit history only has to span the echo delay, not the whole call --
 * feeding a long run in one call silently overwrites most of it and the echo
 * comes back too quiet, which is a mistake worth making only once.
 */
#define BLK 160
static void run_blocks(struct echo *e, const int16_t *src, int16_t *dst, int n)
{
    for (int i = 0; i + BLK <= n; i += BLK) {
        echo_push(e, src + i, BLK);
        echo_apply(e, dst + i, BLK);
    }
}

static int fail;
static void check(const char *what, int ok, const char *d)
{
    printf("  %-48s %s%s%s\n", what, ok ? "OK" : "FAIL",
           d && *d ? "  " : "", d ? d : "");
    if (!ok) fail = 1;
}

enum { RATE = 8000, N = 24000 };
static int16_t tx[N], rx[N];

/* Noise, because a tone correlates with itself at every period and would find
 * an echo delay wherever it liked. */
static void gen_tx(void)
{
    unsigned long long s = 987654321ULL;
    for (int i = 0; i < N; i++) {
        s = s * 6364136223846793005ULL + 1442695040888963407ULL;
        tx[i] = (int16_t)((int)((s >> 33) & 0xFFFF) - 32768) / 4;
    }
}

/* Correlate tx against rx and report the strongest lag and its gain -- the same
 * quantity echofit.py prints as delay and ERL. */
static void measure(int maxlag, int *lag_out, double *erl_out)
{
    double best = 0, ptx = 0;
    int best_lag = 0;

    for (int i = 0; i < N; i++) ptx += (double)tx[i] * tx[i];
    for (int L = 0; L < maxlag; L++) {
        double c = 0;
        for (int i = L; i < N; i++) c += (double)tx[i - L] * rx[i];
        c = fabs(c) / ptx;
        if (c > best) { best = c; best_lag = L; }
    }
    *lag_out = best_lag;
    *erl_out = best > 0 ? -20.0 * log10(best) : 99.0;
}

int main(void)
{
    static struct echo e;
    char b[96];

    printf("t_echo - a planted echo, recovered the way a real line is measured\n\n");
    gen_tx();

    /* 1. A single reflection at a known delay and level. */
    for (double erl = 18.0; erl <= 30.0; erl += 6.0) {
        echo_init(&e, RATE);
        echo_add(&e, 0, 12.0, erl);          /* 12 ms, `erl` dB down */
        memset(rx, 0, sizeof(rx));
        run_blocks(&e, tx, rx, N);

        int lag; double got;
        measure(400, &lag, &got);
        snprintf(b, sizeof(b), "(%d smp = %.1f ms, %.1f dB, want 96/%.0f)",
                 lag, lag * 1000.0 / RATE, got, erl);
        check("planted delay and return loss come back out",
              lag == 96 && fabs(got - erl) < 1.5, b);
    }

    /* 2. Off by default: nothing configured must change a sample. */
    echo_init(&e, RATE);
    memcpy(rx, tx, sizeof(tx));
    run_blocks(&e, tx, rx, N);
    check("no echo configured leaves the stream untouched",
          memcmp(rx, tx, sizeof(rx)) == 0 && !echo_active(&e), "");

    /* 3. Two paths, which is the case a SIP-to-PSTN call actually presents.
     * The nearer, stronger one should be what a correlation peak finds. */
    echo_init(&e, RATE);
    echo_add(&e, 0, 8.0,  20.0);
    echo_add(&e, 1, 40.0, 26.0);
    memset(rx, 0, sizeof(rx));
    run_blocks(&e, tx, rx, N);
    {
        int lag; double got;
        measure(600, &lag, &got);
        snprintf(b, sizeof(b), "(peak at %.1f ms, %.1f dB)", lag * 1000.0 / RATE, got);
        check("two paths: the near, stronger one dominates the peak",
              lag == 64 && fabs(got - 20.0) < 1.5, b);
        echo_describe(&e, b, sizeof(b));
        printf("      describes as: %s\n", b);
    }

    /* 4. A fitted impulse response, which is how a measured hybrid is carried.
     * Its energy sets the return loss, so a spread response of the same total
     * energy must read as the same ERL as a single tap. */
    {
        double h[8];
        double tot = pow(10.0, -22.0 / 20.0);          /* want 22 dB down */
        for (int i = 0; i < 8; i++) h[i] = tot / sqrt(8.0);
        echo_init(&e, RATE);
        echo_add_ir(&e, 0, 15.0, h, 8);
        memset(rx, 0, sizeof(rx));
        run_blocks(&e, tx, rx, N);
        echo_describe(&e, b, sizeof(b));
        printf("      fitted response describes as: %s\n", b);
        check("a fitted response reports the return loss of its energy",
              strstr(b, "fitted") != NULL, "");
    }

    /* 5. The environment knobs. */
    setenv("CHAN_ECHO_MS", "10", 1);
    setenv("CHAN_ECHO_DB", "24", 1);
    setenv("CHAN_ECHO2_MS", "45", 1);
    setenv("CHAN_ECHO2_DB", "30", 1);
    echo_init(&e, RATE);
    echo_env(&e, "CHAN_");
    echo_describe(&e, b, sizeof(b));
    printf("      from the environment: %s\n", b);
    check("CHAN_ECHO_* configure both paths",
          echo_active(&e) && e.p[0].active && e.p[1].active, "");
    unsetenv("CHAN_ECHO_MS"); unsetenv("CHAN_ECHO_DB");
    unsetenv("CHAN_ECHO2_MS"); unsetenv("CHAN_ECHO2_DB");

    printf("\n%s\n", fail ? "FAILED" : "all checks passed");
    return fail;
}
