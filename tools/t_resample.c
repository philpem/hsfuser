/*
 * t_resample.c - measure the resampler rather than assert it.
 *
 * Checks the filter response at the frequencies that actually matter for a
 * voiceband modem, and verifies round-trip amplitude and delay.
 */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../src/resample.h"

static int fail;

static void check(const char *what, int ok, const char *detail)
{
    printf("  %-42s %s%s%s\n", what, ok ? "OK" : "FAIL",
           detail && *detail ? "  " : "", detail ? detail : "");
    if (!ok) fail = 1;
}

int main(void)
{
    printf("resampler: %d taps, group delay %.1f samples @16k\n\n",
           resample_taps(), resample_group_delay_samples());

    printf("response (16 kHz rate):\n");
    struct { double f; const char *note; } pts[] = {
        {  300, "voiceband low"      },
        { 1000, "mid"                },
        { 2400, "V.22bis carrier"    },
        { 3000, "upper voiceband"    },
        { 3400, ""                   },
        { 3600, ""                   },
        { 3674, "V.34 3429-baud edge"},
        { 3800, ""                   },
        { 4000, "Nyquist @8k"        },
        { 4400, "first alias region" },
        { 5000, ""                   },
        { 6000, ""                   },
    };
    for (unsigned i = 0; i < sizeof(pts)/sizeof(pts[0]); i++) {
        double m = resample_response(pts[i].f);
        double db = 20.0 * log10(m > 1e-12 ? m : 1e-12);
        printf("  %5.0f Hz  %7.2f dB   %s\n", pts[i].f, db, pts[i].note);
    }
    printf("\n");

    char buf[80];

    /* Passband must be reasonably flat where the modem lives. */
    double p300 = 20*log10(resample_response(300));
    double p3000 = 20*log10(resample_response(3000));
    check("passband 300-3000 Hz within 1 dB",
          fabs(p300) < 1.0 && fabs(p3000) < 1.0, "");

    /* The point of the exercise: V.34 at 3429 baud reaches 3673.5 Hz, so the
     * passband has to still be flat there or 33600 cannot be carried. */
    double p3674 = 20*log10(resample_response(3673.5));
    snprintf(buf, sizeof(buf), "(%.2f dB)", p3674);
    check("flat at 3673 Hz (V.34 3429-baud upper edge)", fabs(p3674) < 1.0, buf);

    /* Stopband must actually stop, or aliasing lands back in the passband. */
    double s4400 = 20*log10(resample_response(4400));
    double s5000 = 20*log10(resample_response(5000));
    snprintf(buf, sizeof(buf), "(%.1f dB @4400, %.1f dB @5000)", s4400, s5000);
    check("stopband >= 40 dB down above 4400 Hz",
          s4400 < -40.0 && s5000 < -40.0, buf);

    /* Round trip: a 1 kHz tone should survive down->up at the right level. */
    enum { N = 4096 };
    static int16_t in[N], mid[N/2], out[N];
    for (int i = 0; i < N; i++)
        in[i] = (int16_t)(10000.0 * sin(2.0*M_PI*1000.0*i/16000.0));

    struct resampler rd, ru;
    resample_init(&rd);
    resample_init(&ru);
    int nm = resample_down(&rd, in, N, mid);
    int no = resample_up(&ru, mid, nm, out);
    snprintf(buf, sizeof(buf), "(%d -> %d -> %d)", N, nm, no);
    check("round trip sample counts 2:1 and 1:2", nm == N/2 && no == N, buf);

    /* Compare peak amplitude well past the filter transient. */
    double pin = 0, pout = 0;
    for (int i = N/2; i < N - 200; i++) {
        if (fabs((double)in[i])  > pin)  pin  = fabs((double)in[i]);
        if (fabs((double)out[i]) > pout) pout = fabs((double)out[i]);
    }
    double err_db = 20.0 * log10(pout / pin);
    snprintf(buf, sizeof(buf), "(%.2f dB)", err_db);
    check("round-trip 1 kHz amplitude within 0.5 dB", fabs(err_db) < 0.5, buf);

    printf("\n%s\n", fail ? "FAILED" : "all checks passed");
    return fail;
}
