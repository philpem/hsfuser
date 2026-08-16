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

    printf("\n%s\n", fail ? "FAILED" : "all checks passed");
    return fail;
}
