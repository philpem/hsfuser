/*
 * t_g711.c - measure what companding actually costs.
 *
 * The interesting property is not that encode/decode round-trips (it does not,
 * that is the point) but the signal-to-noise ratio it leaves, and that the SNR
 * stays roughly constant across level -- which is the whole reason logarithmic
 * companding is used on a telephone trunk.
 */
#include <math.h>
#include <string.h>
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
    /* ------------------------------------------------------------------
     * TANDEM TRANSCODING -- what a call crossing operators actually meets.
     *
     * The bench's cross-operator trunk is suspected of applying a G.711
     * transform (see docs/bench-matrix.md). A transform between LAWS is not
     * the same as a second pass through the same law, because A-law and mu-law
     * do not share decision levels.
     * ------------------------------------------------------------------ */
    {
        enum { TN = 40000 };
        static int16_t ref[TN], t1[TN], t2[TN];
        unsigned long long seed = 12345;
        char tb[96];

        /* Many tones across the band rather than one sine: companding error
         * depends on the amplitude distribution, and a single sine sits near
         * its extremes far more than a modulated carrier does. */
        for (int i = 0; i < TN; i++) {
            double v = 0;
            for (int k = 1; k <= 12; k++) {
                seed = seed * 6364136223846793005ULL + 1442695040888963407ULL;
                double ph = (double)((seed >> 33) & 0xFFFF) / 65536.0 * 2 * M_PI;
                v += sin(2 * M_PI * (300.0 + k * 280.0) * i / 8000.0 + ph);
            }
            ref[i] = (int16_t)(v * 2200.0);
        }

        /* A second pass through the SAME law is exactly idempotent: the
         * samples already sit on that law's grid. */
        memcpy(t1, ref, sizeof ref); g711_transcode(t1, TN, "a");
        memcpy(t2, ref, sizeof ref); g711_transcode(t2, TN, "aa");
        check("a second A-law pass changes nothing at all",
              memcmp(t1, t2, sizeof t1) == 0, "");
        memcpy(t1, ref, sizeof ref); g711_transcode(t1, TN, "u");
        memcpy(t2, ref, sizeof ref); g711_transcode(t2, TN, "uu");
        check("a second mu-law pass changes nothing at all",
              memcmp(t1, t2, sizeof t1) == 0, "");

        /* A cross-law transform costs real SNR, unlike the above. */
        memcpy(t1, ref, sizeof ref); g711_transcode(t1, TN, "a");
        double one = g711_snr_db(ref, t1, TN);
        memcpy(t2, ref, sizeof ref); g711_transcode(t2, TN, "au");
        double xf = g711_snr_db(ref, t2, TN);
        snprintf(tb, sizeof(tb), "(%.1f dB -> %.1f dB, cost %.1f)",
                 one, xf, one - xf);
        check("an A->mu transform costs measurable SNR", one - xf > 1.0, tb);

        /*
         * BUT IT DOES NOT ACCUMULATE, which was the opposite of what we
         * assumed. After the first transform the samples sit where the two
         * grids nearly agree, so further transforms move them very little.
         * A path crossing operators repeatedly is therefore no worse than one
         * doing it once -- worth knowing before blaming a multi-hop route.
         */
        memcpy(t2, ref, sizeof ref); g711_transcode(t2, TN, "auau");
        double xf4 = g711_snr_db(ref, t2, TN);
        snprintf(tb, sizeof(tb), "(one %.1f dB, four %.1f dB)", xf, xf4);
        check("further transforms cost essentially nothing more",
              fabs(xf - xf4) < 0.5, tb);

        /* Still comfortably above the noise floor V.34 needs for 33600. */
        snprintf(tb, sizeof(tb), "(worst case %.1f dB)", xf);
        check("even the transformed path stays above 30 dB", xf > 30.0, tb);
    }


    printf("\n%s\n", fail ? "FAILED" : "all checks passed");
    return fail;
}
