/*
 * t_hsfsip.c - the parts of the SIP endpoint that can be tested without a
 * network, a registrar, or a PBX.
 *
 * The media CONFIGURATION is verified separately by `hsfsip --selfcheck`,
 * which brings pjsua up for real and reads the settings back out of it --
 * that is the check that matters most and it needs pjsua linked, so it lives
 * in the program rather than here.
 *
 * What this covers is the elastic store between the two clocks, and the
 * socket_frame plumbing the endpoint shares with the modem. The ring is worth
 * its own test because its behaviour under pressure is a DESIGN DECISION with
 * a measurable consequence -- see the note in sipring.h on dropping the oldest
 * frame rather than the newest -- and because its counters are the number that
 * will decide whether an ASRC is needed on a real trunk.
 */
#include <math.h>
#include <stdio.h>
#include <string.h>

#include "../src/sipring.h"
#include "../src/dmframe.h"

static int fail;

static void check(const char *what, int ok, const char *detail)
{
    printf("  %-52s %s%s%s\n", what, ok ? "OK" : "FAIL",
           detail && *detail ? "  " : "", detail ? detail : "");
    if (!ok) fail = 1;
}

static void fill(int16_t *pcm, int v)
{
    for (int i = 0; i < SIPRING_FRAME; i++) pcm[i] = (int16_t)(v + i);
}

static int is(const int16_t *pcm, int v)
{
    for (int i = 0; i < SIPRING_FRAME; i++)
        if (pcm[i] != (int16_t)(v + i)) return 0;
    return 1;
}

int main(void)
{
    static struct sipring r;
    int16_t a[SIPRING_FRAME], b[SIPRING_FRAME];
    char buf[96];

    printf("t_hsfsip - the SIP endpoint's clock-mismatch buffer\n\n");

    /* ---------------------------------------------------------------- */
    printf("1. ORDER AND CONTENT\n");
    sipring_init(&r);
    check("an empty ring underruns rather than returning stale audio",
          sipring_pop(&r, a) == 0 && r.underruns == 1, "");

    for (int i = 0; i < 4; i++) { fill(a, i * 1000); sipring_push(&r, a); }
    int ordered = 1;
    for (int i = 0; i < 4; i++) {
        if (!sipring_pop(&r, b) || !is(b, i * 1000)) ordered = 0;
    }
    check("frames come out in the order they went in", ordered, "");
    check("and the ring is then empty", sipring_count(&r) == 0, "");

    /* ---------------------------------------------------------------- */
    printf("\n2. UNDERRUN -- pjmedia faster than the modem\n");
    sipring_init(&r);
    fill(a, 7);
    sipring_push(&r, a);
    sipring_pop(&r, b);                       /* the one real frame */
    for (int i = 0; i < 5; i++) sipring_pop(&r, b);
    snprintf(buf, sizeof(buf), "(%lu)", r.underruns);
    check("every pop past the end is counted", r.underruns == 5, buf);

    int silent = 1;
    for (int i = 0; i < SIPRING_FRAME; i++) if (b[i]) silent = 0;
    /*
     * Silence, not the previous frame repeated. Repeating would be a crude
     * packet-loss concealment, and section 6 is explicit that fabricated
     * audio is worse for a modem than the gap it replaces.
     */
    check("an underrun yields silence, not a repeat of the last frame",
          silent, "");

    /* ---------------------------------------------------------------- */
    printf("\n3. OVERRUN -- the modem faster than pjmedia\n");
    sipring_init(&r);
    for (int i = 0; i < SIPRING_FRAMES * 3; i++) { fill(a, i); sipring_push(&r, a); }
    snprintf(buf, sizeof(buf), "(%lu overruns, %d frames held)",
             r.overruns, sipring_count(&r));
    check("overflow is counted rather than silently absorbed",
          r.overruns > 0, buf);
    check("and latency stays bounded at the ring depth",
          sipring_count(&r) < SIPRING_FRAMES, buf);

    /*
     * THE DESIGN DECISION, ASSERTED. On overflow the OLDEST frame is dropped,
     * so what survives is the most recent audio. Dropping the newest instead
     * would accumulate delay that is never recovered -- the backlog would grow
     * until something else broke, and the modem would be listening further and
     * further into the past.
     */
    sipring_pop(&r, b);
    int newest_kept = !is(b, 0);
    snprintf(buf, sizeof(buf), "(front frame is not the first pushed)");
    check("on overflow the OLDEST is dropped, keeping latency bounded",
          newest_kept, buf);

    /* ---------------------------------------------------------------- */
    printf("\n4. STEADY STATE -- clocks matched\n");
    sipring_init(&r);
    for (int i = 0; i < 2000; i++) {          /* 40 s of 20 ms frames */
        fill(a, i);
        sipring_push(&r, a);
        sipring_pop(&r, b);
    }
    snprintf(buf, sizeof(buf), "(%lu underruns, %lu overruns over 2000 frames)",
             r.underruns, r.overruns);
    check("matched clocks neither underrun nor overrun",
          r.underruns == 0 && r.overruns == 0, buf);

    /* ---------------------------------------------------------------- */
    printf("\n5. THE WIRE FORMAT, SHARED WITH THE MODEM\n");
    {
        uint8_t fr[DMF_FRAME_BYTES];
        int16_t out[SIPRING_FRAME];

        fill(a, 4242);
        dmf_make_audio(fr, a, SIPRING_FRAME);
        check("an audio frame is tagged as audio",
              dmf_frame_type(fr) == DMF_TYPE_AUDIO, "");
        dmf_get_audio(fr, out, SIPRING_FRAME);
        check("audio survives the round trip byte for byte",
              memcmp(a, out, sizeof(a)) == 0, "");

        /*
         * The endpoint sends these verbs; sipmode.c on the other end parses
         * them. Both link the same dmframe.c -- at 32-bit for the modem and
         * 64-bit here -- so this also checks the two builds agree about the
         * layout, which is the one way a socket_frame mismatch could appear.
         */
        char got[DMF_SIP_INFO_MAX];
        static const char *verbs[] = { "SR", "SH" };
        int ok = 1;
        for (unsigned i = 0; i < sizeof(verbs)/sizeof(*verbs); i++) {
            dmf_make_sipinfo(fr, verbs[i]);
            dmf_get_sipinfo(fr, got, sizeof(got));
            if (strcmp(got, verbs[i]) != 0) ok = 0;
        }
        check("the verbs we send round-trip exactly", ok, "");
        snprintf(buf, sizeof(buf), "(%d bytes)", DMF_FRAME_BYTES);
        check("frame size matches the 64-bit build too",
              DMF_FRAME_BYTES == 324, buf);
    }

    printf("\n%s\n", fail ? "FAILED" : "all checks passed");
    return fail;
}
