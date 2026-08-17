/*
 * t_dmframe.c - standalone test of the D-modem frame adapter.
 *
 * No modem, no D-modem: canned samples through the codec and resampler, back
 * out, checking framing arithmetic, wire layout, and signal fidelity.
 */
#include <math.h>
#include <stdio.h>
#include <string.h>
#include "../src/dmframe.h"

static int fail;
static void check(const char *what, int ok, const char *detail)
{
    printf("  %-46s %s%s%s\n", what, ok ? "OK" : "FAIL",
           detail && *detail ? "  " : "", detail ? detail : "");
    if (!ok) fail = 1;
}

int main(void)
{
    char buf[96];
    struct dmframe d;
    dmf_init(&d);

    /* 1. Wire layout */
    uint8_t f[DMF_FRAME_BYTES];
    memset(f, 0xAA, sizeof(f));
    dmf_make_volume(f, 7);
    int vol; memcpy(&vol, f + 4, sizeof(vol));
    check("VOLUME frame: type and payload",
          dmf_frame_type(f) == (int)DMF_TYPE_VOLUME && vol == 7, "");

    /* 2. Framing arithmetic: 40 ms == 5 blocks in == 2 frames out */
    int16_t blk[DMF_BLOCK_16K];
    for (int i = 0; i < DMF_BLOCK_16K; i++) blk[i] = 1000;
    int frames = 0;
    for (int b = 0; b < 5; b++) {
        dmf_push_block(&d, blk, DMF_BLOCK_16K);
        while (dmf_take_frame(&d, f)) frames++;
    }
    snprintf(buf, sizeof(buf), "(%d frames from 5 blocks)", frames);
    check("5 x 128 @16k produces exactly 2 frames", frames == 2, buf);

    /* 3. FIFOs must not grow without bound over many 40 ms periods */
    dmf_init(&d);
    for (int b = 0; b < 5 * 200; b++) {
        dmf_push_block(&d, blk, DMF_BLOCK_16K);
        while (dmf_take_frame(&d, f)) { }
    }
    snprintf(buf, sizeof(buf), "(residue %d samples)", d.tx_n);
    check("tx FIFO bounded after 8 s", d.tx_n < DMF_FRAME_8K, buf);

    /* 4. Round trip: a 1 kHz tone through down+frame+frame+up */
    dmf_init(&d);
    struct dmframe e;
    dmf_init(&e);
    enum { NB = 100 };
    static int16_t out[DMF_BLOCK_16K];
    double pin = 0, pout = 0;
    int got_blocks = 0, primed_at = -1;
    for (int b = 0; b < NB; b++) {
        int16_t in[DMF_BLOCK_16K];
        for (int i = 0; i < DMF_BLOCK_16K; i++) {
            double t = (double)(b * DMF_BLOCK_16K + i) / 16000.0;
            in[i] = (int16_t)(10000.0 * sin(2.0 * M_PI * 1000.0 * t));
            if (b > NB/2) { double a = fabs((double)in[i]); if (a > pin) pin = a; }
        }
        dmf_push_block(&d, in, DMF_BLOCK_16K);
        while (dmf_take_frame(&d, f)) dmf_push_frame(&e, f);
        if (dmf_pull_block(&e, out, DMF_BLOCK_16K)) {
            if (primed_at < 0) primed_at = b;
            got_blocks++;
            if (b > NB/2)
                for (int i = 0; i < DMF_BLOCK_16K; i++) {
                    double a = fabs((double)out[i]); if (a > pout) pout = a;
                }
        }
    }

    /*
     * The property that matters is not how many blocks arrive -- prefill
     * deliberately withholds some at the start -- but that NOTHING is dropped
     * once flowing. A mid-stream underrun injects silence into a live carrier
     * and costs throughput to V.42 retransmission, which is what the prefill
     * exists to prevent.
     */
    snprintf(buf, sizeof(buf), "(primed at block %d, %d delivered)",
             primed_at, got_blocks);
    check("delivery starts once primed", primed_at >= 0 && got_blocks > 0, buf);

    snprintf(buf, sizeof(buf), "(%lu after priming)", e.underruns);
    check("no underruns after priming", e.underruns == 0, buf);

    int expected = NB - primed_at;
    snprintf(buf, sizeof(buf), "(%d of %d possible)", got_blocks, expected);
    check("every block after priming is delivered", got_blocks == expected, buf);

    double db = 20.0 * log10(pout / pin);
    snprintf(buf, sizeof(buf), "(%.2f dB)", db);
    check("1 kHz survives 16k->8k->16k within 0.5 dB", fabs(db) < 0.5, buf);

    /* 5. A non-audio frame must not be mistaken for samples */
    dmf_init(&e);
    dmf_make_volume(f, 3);
    check("VOLUME frame is not treated as audio", dmf_push_frame(&e, f) == 0, "");

    /* 6. SIP_INFO call control -- the frames that carry dial/answer/hangup */
    {
        char got[300];
        dmf_make_sipinfo(f, "MD4242");
        check("SIP_INFO frame is not treated as audio",
              dmf_push_frame(&e, f) == 0, "");
        check("SIP_INFO type is tagged",
              dmf_frame_type(f) == DMF_TYPE_SIP_INFO, "");
        dmf_get_sipinfo(f, got, sizeof(got));
        snprintf(buf, sizeof(buf), "(\"%.32s\")", got);
        check("dial string round-trips", strcmp(got, "MD4242") == 0, buf);

        /* Each control verb, since a typo here misdials on a live PSTN bench */
        static const char *verbs[] = { "MA", "MH0", "MH1", "SR", "SH" };
        int allok = 1;
        for (unsigned i = 0; i < sizeof(verbs)/sizeof(*verbs); i++) {
            dmf_make_sipinfo(f, verbs[i]);
            dmf_get_sipinfo(f, got, sizeof(got));
            if (strcmp(got, verbs[i]) != 0) allok = 0;
        }
        check("every control verb round-trips exactly", allok, "");

        /* An over-long message must truncate, not overrun the union. */
        char big[600];
        memset(big, 'D', sizeof(big) - 1);
        big[sizeof(big) - 1] = 0;
        memcpy(big, "MD", 2);
        dmf_make_sipinfo(f, big);
        int n = dmf_get_sipinfo(f, got, sizeof(got));
        snprintf(buf, sizeof(buf), "(%d bytes, field is %d)", n, DMF_SIP_INFO_MAX);
        check("over-long message truncates inside the field",
              n == DMF_SIP_INFO_MAX - 1, buf);

        /*
         * A SENDER THAT DOES NOT TERMINATE. d-modem writes this field with
         * snprintf so it always would, but the frame arrives off a socket and
         * the decoder must not walk past the field looking for a NUL.
         */
        memset(f + 4, 'X', DMF_SIP_INFO_MAX);
        n = dmf_get_sipinfo(f, got, sizeof(got));
        snprintf(buf, sizeof(buf), "(stopped at %d)", n);
        check("unterminated field is bounded by the field size",
              n == DMF_SIP_INFO_MAX && got[n] == 0, buf);

        /* And bounded by the caller's buffer, whichever is smaller. */
        char small[8];
        n = dmf_get_sipinfo(f, small, (int)sizeof(small));
        snprintf(buf, sizeof(buf), "(%d into an %d-byte buffer)",
                 n, (int)sizeof(small));
        check("short caller buffer is respected",
              n == (int)sizeof(small) - 1 && small[sizeof(small)-1] == 0, buf);

        /* Asking a non-SIP frame for a string must yield nothing, not garbage */
        dmf_make_volume(f, 3);
        strcpy(got, "stale");
        n = dmf_get_sipinfo(f, got, sizeof(got));
        check("a VOLUME frame yields no SIP string",
              n == 0 && got[0] == 0, "");
    }

    printf("\n%s\n", fail ? "FAILED" : "all checks passed");
    return fail;
}
