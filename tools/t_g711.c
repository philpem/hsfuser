/*
 * t_g711.c - measure what companding actually costs.
 *
 * The interesting property is not that encode/decode round-trips (it does not,
 * that is the point) but the signal-to-noise ratio it leaves, and that the SNR
 * stays roughly constant across level -- which is the whole reason logarithmic
 * companding is used on a telephone trunk.
 */
#include <math.h>
#include <stdio.h>
#include "../src/g711.h"

static int fail;
static void check(const char *what, int ok, const char *d)
{
    printf("  %-44s %s%s%s\n", what, ok ? "OK" : "FAIL",
           d && *d ? "  " : "", d ? d : "");
    if (!ok) fail = 1;
}

/* SNR of a 1 kHz sine at the given peak amplitude, after one round trip. */
static double snr_at(double peak, int law)
{
    enum { N = 8000 };
    double sig = 0, err = 0;
    for (int i = 0; i < N; i++) {
        double s = peak * sin(2.0 * M_PI * 1000.0 * i / 8000.0);
        int16_t v = (int16_t)(s >= 0 ? s + 0.5 : s - 0.5);
        int16_t r = v;
        g711_roundtrip(&r, 1, law);
        double e = (double)r - (double)v;
        sig += (double)v * v;
        err += e * e;
    }
    if (err <= 0) return 99.0;
    return 10.0 * log10(sig / err);
}

int main(void)
{
    char buf[80];

    printf("A-law SNR vs level (1 kHz sine):\n");
    double lo = 0, hi = 0;
    for (double dbfs = -40; dbfs <= 0.001; dbfs += 5) {
        double peak = 32767.0 * pow(10.0, dbfs / 20.0);
        double s = snr_at(peak, G711_ALAW);
        printf("   %5.0f dBFS   %5.1f dB SNR\n", dbfs, s);
        if (dbfs == -40) lo = s;
        if (dbfs == 0)   hi = s;
    }
    printf("\n");

    double a20 = snr_at(32767.0 * pow(10.0, -20.0/20.0), G711_ALAW);
    snprintf(buf, sizeof(buf), "(%.1f dB at -20 dBFS)", a20);
    check("A-law SNR is about 38 dB mid-scale", a20 > 33.0 && a20 < 42.0, buf);

    snprintf(buf, sizeof(buf), "(%.1f dB at -40, %.1f dB at 0)", lo, hi);
    check("A-law SNR roughly constant over 40 dB",
          fabs(hi - lo) < 12.0, buf);

    double u20 = snr_at(32767.0 * pow(10.0, -20.0/20.0), G711_ULAW);
    snprintf(buf, sizeof(buf), "(%.1f dB at -20 dBFS)", u20);
    check("mu-law SNR is about 38 dB mid-scale", u20 > 33.0 && u20 < 42.0, buf);

    /* Codes must be stable: decode(encode(decode(x))) == decode(x). */
    int stable = 1;
    for (int c = 0; c < 256; c++) {
        int16_t v = g711_alaw_decode((uint8_t)c);
        if (g711_alaw_encode(v) != (uint8_t)c) { stable = 0; break; }
    }
    check("A-law codes are idempotent through decode/encode", stable, "");

    /*
     * mu-law has TWO codes for zero -- 0x7F is negative zero, 0xFF positive --
     * so 0x7F -> 0 -> 0xFF is correct rather than a defect. Allow exactly that
     * one alias and require every other code to be stable, which is a stronger
     * statement than simply loosening the test.
     */
    int nbad = 0, bad_code = -1;
    for (int c = 0; c < 256; c++) {
        int16_t v = g711_ulaw_decode((uint8_t)c);
        if (g711_ulaw_encode(v) != (uint8_t)c) { nbad++; bad_code = c; }
    }
    snprintf(buf, sizeof(buf), "(%d alias%s, code 0x%02x = -0)",
             nbad, nbad == 1 ? "" : "es", bad_code);
    check("mu-law stable except the negative-zero alias",
          nbad == 1 && bad_code == 0x7F, buf);

    printf("\n%s\n", fail ? "FAILED" : "all checks passed");
    return fail;
}
