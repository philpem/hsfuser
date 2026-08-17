/*
 * t_linemodel.c - check the line model against the response it claims.
 *
 * The measured VG204 points are the whole point of using this curve rather
 * than a textbook low-pass, so the test compares the achieved response to
 * those points rather than asserting the filter "works".
 */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../src/linemodel.h"

static int fail;
static void check(const char *what, int ok, const char *d)
{
    printf("  %-46s %s%s%s\n", what, ok ? "OK" : "FAIL",
           d && *d ? "  " : "", d ? d : "");
    if (!ok) fail = 1;
}

int main(void)
{
    static struct linemodel lm;
    char buf[96];

    /*
     * Both curves are asserted, because both are in use: the measured one is
     * the default and the VG204 one still has to reproduce section 3.
     */
    linemodel_curve("ata-measured");
    linemodel_init(&lm, 8000, 0.0);

    printf("%s response, achieved vs measured target:\n", linemodel_curve_name());
    double fs[] = { 300, 1000, 2000, 3000, 3300, 3400, 3700, 3900 };
    double worst = 0;
    for (unsigned i = 0; i < sizeof(fs)/sizeof(fs[0]); i++) {
        double got = linemodel_response_db(&lm, fs[i]);
        double want = linemodel_target_db(fs[i], 0.0);
        double err = fabs(got - want);
        if (fs[i] <= 3700 && err > worst) worst = err;
        printf("   %5.0f Hz   got %7.2f dB   target %6.2f dB   err %5.2f\n",
               fs[i], got, want, err);
    }
    snprintf(buf, sizeof(buf), "(worst %.2f dB up to 3700)", worst);
    check("matches the measured curve within 1.5 dB", worst < 1.5, buf);

    /*
     * The band edge decides whether 3429 baud survives, and this is where the
     * two curves differ most -- the measured hop is far gentler than the VG204
     * fit claimed, which is the whole point of re-fitting it.
     */
    double d3400 = linemodel_response_db(&lm, 3400);
    double d3674 = linemodel_response_db(&lm, 3674);
    snprintf(buf, sizeof(buf), "(%.1f dB at 3400, %.1f dB at 3674)", d3400, d3674);
    check("rolls off at the band edge, as the real hop does",
          d3400 < -1.0 && d3400 > -4.0 && d3674 < -4.0 && d3674 > -12.0, buf);

    /* Against the measured points themselves, which is the claim being made. */
    {
        static const double mf[] = { 3000, 3150, 3300, 3450, 3600, 3750 };
        static const double md[] = { -0.5,  -0.9, -1.6, -2.5, -5.2, -10.0 };
        double w = 0;
        printf("  measured points from three modems:\n");
        for (unsigned i = 0; i < sizeof(mf)/sizeof(mf[0]); i++) {
            double g = linemodel_response_db(&lm, mf[i]);
            double e = fabs(g - md[i]);
            if (e > w) w = e;
            printf("   %5.0f Hz   got %6.2f   measured %6.2f\n", mf[i], g, md[i]);
        }
        snprintf(buf, sizeof(buf), "(worst %.2f dB)", w);
        check("matches the bench measurement within 1.5 dB", w < 1.5, buf);
    }

    /* The original curve must still be reachable and still be its old self. */
    {
        static struct linemodel vg;
        linemodel_curve("vg204");
        linemodel_init(&vg, 8000, 0.0);
        double v3400 = linemodel_response_db(&vg, 3400);
        snprintf(buf, sizeof(buf), "(%s: %.1f dB at 3400)",
                 linemodel_curve_name(), v3400);
        check("vg204-2000 still available for section 3's results",
              v3400 < -5.0 && v3400 > -7.5, buf);
        linemodel_curve("ata-measured");
    }

    /* Passband must be untouched. */
    double p1000 = linemodel_response_db(&lm, 1000);
    snprintf(buf, sizeof(buf), "(%.2f dB at 1 kHz)", p1000);
    check("passband within 0.5 dB", fabs(p1000) < 0.5, buf);

    /* Tilt: -6 dB should show up as a slope across the band. */
    static struct linemodel tl;
    linemodel_init(&tl, 8000, -6.0);
    double t300 = linemodel_response_db(&tl, 300);
    double t3000 = linemodel_response_db(&tl, 3000);
    double slope = t3000 - t300;
    snprintf(buf, sizeof(buf), "(%.1f dB from 300 to 3000 Hz)", slope);
    check("CHAN_TILT=-6 tilts the band by about 5 dB",
          slope < -4.0 && slope > -6.5, buf);

    /* A tone in the passband must survive at its own level. */
    enum { N = 4000 };
    static int16_t s[N];
    for (int i = 0; i < N; i++)
        s[i] = (int16_t)(8000.0 * sin(2.0*M_PI*1000.0*i/8000.0));
    static struct linemodel pm;
    linemodel_init(&pm, 8000, 0.0);
    linemodel_process(&pm, s, N);
    double pk = 0;
    for (int i = N/2; i < N; i++) if (fabs((double)s[i]) > pk) pk = fabs((double)s[i]);
    double db = 20.0*log10(pk/8000.0);
    snprintf(buf, sizeof(buf), "(%.2f dB)", db);
    check("1 kHz tone passes at its own level", fabs(db) < 0.6, buf);

    printf("\n%s\n", fail ? "FAILED" : "all checks passed");
    return fail;
}
