/*
 * t_chirp.c - does the chirp recover an echo we planted?
 *
 * A probe nobody has calibrated is worth nothing on a line nobody has measured,
 * and that goes double here: the measurement this replaces was confidently
 * wrong for months because nothing ever checked it against a known answer. So
 * every case below plants a specific echo through the SAME echo.c the channel
 * model uses, and asks for it back.
 *
 * The case that matters most is the last one -- an interferer at the echo's own
 * level. That is the condition the NLMS fit could not survive and the whole
 * reason for sweeping.
 */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../src/chirp.h"
#include "../src/echo.h"

static int fail;

static void check(const char *what, int ok, const char *detail)
{
    printf("  %-52s %s%s%s\n", what, ok ? "OK" : "FAIL",
           detail && *detail ? "  " : "", detail ? detail : "");
    if (!ok) fail = 1;
}

static unsigned long rng = 987654321u;
static double rnd(void)
{
    rng = rng * 1103515245u + 12345u;
    return (double)((rng >> 16) & 0x7fff) / 32767.0;
}

/* Run the stimulus through a planted echo, optionally adding an interferer. */
static void plant(const struct chirp_cfg *c, const int16_t *tx, int16_t *rx,
                  long n, double delay_ms, double erl_db, double interf_amp)
{
    static struct echo e;
    long i;

    echo_init(&e, CHIRP_RATE);
    if (erl_db > 0.0) echo_add(&e, 0, delay_ms, erl_db);

    memset(rx, 0, (size_t)n * sizeof(int16_t));
    for (i = 0; i + 160 <= n; i += 160) {
        echo_push(&e, tx + i, 160);
        echo_apply(&e, rx + i, 160);
    }
    if (interf_amp > 0.0) {
        /*
         * A stand-in for the far end: band-limited noise at a level comparable
         * to the echo. Not V.34 itself, but it exercises the property that
         * matters -- energy on the line that has nothing to do with our sweep.
         */
        double lp = 0.0;
        for (i = 0; i < n; i++) {
            double v = 2.0 * rnd() - 1.0;
            lp = 0.7 * lp + 0.3 * v;
            double s = rx[i] + interf_amp * 32767.0 * lp;
            rx[i] = (int16_t)(s > 32767.0 ? 32767.0 : s < -32768.0 ? -32768.0 : s);
        }
    }
}

int main(void)
{
    static struct chirp_cfg c;
    static struct chirp_report r;
    static int16_t tx[CHIRP_RATE * 20], rx[CHIRP_RATE * 20];
    char b[160];
    long n;

    chirp_cfg_default(&c);
    n = chirp_len(&c);
    if (n > (long)(sizeof(tx) / sizeof(tx[0]))) {
        printf("stimulus too long for the test buffer\n");
        return 1;
    }
    chirp_stimulus(&c, tx);

    printf("t_chirp - swept-sine echo measurement against known answers\n\n");
    printf("stimulus %ld samples (%.1f s), %d sweeps\n\n", n,
           (double)n / CHIRP_RATE, c.reps);

    /* 1. No echo at all: the probe must say so rather than invent one. */
    plant(&c, tx, rx, n, 0.0, 0.0, 0.0);
    chirp_fit(&c, rx, n, 512, &r);
    snprintf(b, sizeof(b), "(peak %.1f dB, floor %.1f dB)",
             r.peak_db, 0.5 * r.noise_db);
    check("a silent path reports no credible echo", !r.credible, b);

    /* 2-4. A planted echo, recovered in delay and level. */
    struct { double ms, db; } cases[] = { {12.0, 20.0}, {6.0, 25.0}, {30.0, 15.0} };
    for (unsigned k = 0; k < sizeof(cases) / sizeof(cases[0]); k++) {
        plant(&c, tx, rx, n, cases[k].ms, cases[k].db, 0.0);
        if (chirp_fit(&c, rx, n, 512, &r) != 0) {
            check("fit ran", 0, "");
            continue;
        }
        snprintf(b, sizeof(b), "(%.2f ms, want %.1f)", r.delay_ms, cases[k].ms);
        check("delay recovered within 0.5 ms",
              fabs(r.delay_ms - cases[k].ms) < 0.5, b);
        snprintf(b, sizeof(b), "(%.1f dB, want %.1f)", r.erl_db, cases[k].db);
        check("return loss recovered within 3 dB",
              fabs(r.erl_db - cases[k].db) < 3.0, b);
    }

    /*
     * 5. THE CASE THE OLD METHOD COULD NOT DO. An interferer at roughly the
     * echo's own level, standing in for the far end transmitting. If this
     * passes, the measurement works on a live call instead of only on a quiet
     * line -- which is the entire point of sweeping.
     */
    plant(&c, tx, rx, n, 12.0, 20.0, 0.04);
    if (chirp_fit(&c, rx, n, 512, &r) == 0) {
        snprintf(b, sizeof(b), "(%.2f ms, want 12.0)", r.delay_ms);
        check("delay survives an interferer at the echo's level",
              fabs(r.delay_ms - 12.0) < 0.5, b);
        snprintf(b, sizeof(b), "(%.1f dB, want 20.0)", r.erl_db);
        check("return loss survives it within 4 dB",
              fabs(r.erl_db - 20.0) < 4.0, b);
    } else {
        check("fit ran with an interferer", 0, "");
    }

    printf("\n%s\n", fail ? "FAILED" : "all checks passed");
    return fail;
}
