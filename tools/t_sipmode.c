/*
 * t_sipmode.c - the SIP relay, driven against stand-in peers.
 *
 * WHY THIS EXISTS IN THIS FORM. The bench the real verbs reach is wired to the
 * PSTN, and the dial allow-list that used to sit in front of it is being
 * removed. So every question of the form "does MD carry the right digits", "do
 * we answer a call nobody made", "does hanging up hang up" gets settled here,
 * against sockets, before anything is allowed near a live SIP registrar.
 *
 * Neither peer is real: the test holds the far ends of the four socketpairs and
 * plays both the `hsfuser modem` child (newline control, 324-byte audio frames)
 * and the `d-modem` child (SIP_INFO control, audio loopback). sip_step() takes
 * its clock from the caller, so the whole thing steps deterministically with no
 * sleeping, no threads and no driver.
 */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#include "../src/dmframe.h"
#include "../src/link.h"
#include "../src/sipmode.h"

static int fail;

static void check(const char *what, int ok, const char *detail)
{
    printf("  %-52s %s%s%s\n", what, ok ? "OK" : "FAIL",
           detail && *detail ? "  " : "", detail ? detail : "");
    if (!ok) fail = 1;
}

/* ---- the stand-in peers ------------------------------------------------- */

struct peer {
    int fd;                     /* our end of the pair */
    struct dmf_stream st;
};

static void make_pair(int *mine, int *theirs)
{
    int s[2];
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, s) != 0) { perror("socketpair"); exit(1); }
    *mine = s[0];
    *theirs = s[1];
}

/* One audio frame with a recognisable payload, so loopback can be proved to
 * carry the samples rather than merely a frame of the right size. */
static void make_audio(uint8_t *fr, int16_t seed)
{
    uint32_t type = DMF_TYPE_AUDIO;
    memset(fr, 0, DMF_FRAME_BYTES);
    memcpy(fr, &type, 4);
    int16_t *s = (int16_t *)(fr + 4);
    for (int i = 0; i < DMF_FRAME_8K; i++) s[i] = (int16_t)(seed + i);
}

/* Collect every control verb the relay has sent to "d-modem". */
static int drain_verbs(struct peer *p, char out[][DMF_SIP_INFO_MAX], int maxn)
{
    uint8_t fr[16][DMF_FRAME_BYTES];
    int n = dmf_stream_read(p->fd, &p->st, fr, 16);
    int got = 0;
    for (int i = 0; i < n && got < maxn; i++)
        if (dmf_frame_type(fr[i]) == (int)DMF_TYPE_SIP_INFO)
            dmf_get_sipinfo(fr[i], out[got++], DMF_SIP_INFO_MAX);
    return got;
}

static int drain_frames(struct peer *p, uint8_t out[][DMF_FRAME_BYTES], int maxn)
{
    int n = dmf_stream_read(p->fd, &p->st, out, maxn);
    return n < 0 ? 0 : n;
}

/* Count RING lines the relay sent to the "modem" over a span of virtual time. */
/* Did the relay send this CTL message to the modem? Drains everything queued. */
static int saw_ctl(int fd, const char *want)
{
    char msg[64];
    int n = 0;
    while (link_poll_ctl(fd, msg, sizeof(msg)))
        if (strcmp(msg, want) == 0) n++;
    return n;
}

static int count_rings(int fd)
{
    char msg[64];
    int n = 0;
    while (link_poll_ctl(fd, msg, sizeof(msg)))
        if (strcmp(msg, "RING") == 0) n++;
    return n;
}

/* ---- fixtures ----------------------------------------------------------- */

struct rig {
    struct sipcall c;
    int mod_audio, mod_ctl;         /* the "modem" side we drive */
    struct peer dm_audio, dm_ctl;   /* the "d-modem" side we drive */
};

static void rig_init(struct rig *r, const char *dial, int answer)
{
    int ma_us, ma_them, mc_us, mc_them, da_us, da_them, dc_us, dc_them;

    make_pair(&ma_them, &ma_us);   /* relay end, our end */
    make_pair(&mc_them, &mc_us);
    make_pair(&da_them, &da_us);
    make_pair(&dc_them, &dc_us);

    memset(r, 0, sizeof(*r));
    r->mod_audio = ma_us;
    r->mod_ctl   = mc_us;
    r->dm_audio.fd = da_us;
    r->dm_ctl.fd   = dc_us;
    sip_init(&r->c, ma_them, mc_them, da_them, dc_them, dial, answer);
}

/* Run the relay for `ms` of virtual time, one millisecond per step. */
static void rig_run(struct rig *r, unsigned long *clock, unsigned long ms)
{
    for (unsigned long i = 0; i < ms; i++)
        sip_step(&r->c, (*clock)++);
}

int main(void)
{
    char buf[128];
    char verbs[16][DMF_SIP_INFO_MAX];
    uint8_t fr[8][DMF_FRAME_BYTES];
    unsigned long clk;

    printf("t_sipmode - SIP relay against stand-in peers\n\n");

    /* ------------------------------------------------------------------
     * 1. OUTBOUND. Modem goes off-hook -> the relay must dial the number it
     *    was started with, not whatever the modem's own ATD said.
     * ------------------------------------------------------------------ */
    printf("1. OUTBOUND CALL\n");
    {
        struct rig r;
        rig_init(&r, "4242", 0);
        clk = 0;

        rig_run(&r, &clk, 5);
        int n = drain_verbs(&r.dm_ctl, verbs, 16);
        check("nothing is dialled before the modem goes off-hook", n == 0, "");

        /*
         * The modem announces its starting state as soon as it comes up. That
         * is not a hangup, and must not be relayed as one -- see the note in
         * service_modem_ctl(); an SR arriving in that window would otherwise be
         * discarded and the call never answered.
         */
        link_send_ctl(r.mod_ctl, "ONHOOK");
        rig_run(&r, &clk, 5);
        n = drain_verbs(&r.dm_ctl, verbs, 16);
        snprintf(buf, sizeof(buf), "(%d verbs)", n);
        check("the modem's initial on-hook report is not a hangup", n == 0, buf);

        link_send_ctl(r.mod_ctl, "OFFHOOK");
        rig_run(&r, &clk, 5);
        n = drain_verbs(&r.dm_ctl, verbs, 16);
        snprintf(buf, sizeof(buf), "(%d verbs: %.24s%s%.24s)", n,
                 n > 0 ? verbs[0] : "-", n > 1 ? ", " : "", n > 1 ? verbs[1] : "");
        check("off-hook sends MD<number> then MH1",
              n == 2 && strcmp(verbs[0], "MD4242") == 0
                     && strcmp(verbs[1], "MH1") == 0, buf);

        /* The number must be the one we were given. A typo here dials a wrong
         * PSTN number, so it is asserted explicitly rather than by shape. */
        check("the dialled digits are exactly the ones supplied",
              n >= 1 && strcmp(verbs[0] + 2, "4242") == 0, "");

        /* Repeat OFFHOOK reports must not re-dial. */
        link_send_ctl(r.mod_ctl, "OFFHOOK");
        rig_run(&r, &clk, 5);
        n = drain_verbs(&r.dm_ctl, verbs, 16);
        snprintf(buf, sizeof(buf), "(%d extra verbs)", n);
        check("a repeated off-hook report does not dial again", n == 0, buf);

        /* On-hook hangs up, and MH0 is a hook STATE not a bare command. */
        link_send_ctl(r.mod_ctl, "ONHOOK");
        rig_run(&r, &clk, 5);
        n = drain_verbs(&r.dm_ctl, verbs, 16);
        snprintf(buf, sizeof(buf), "(%d verbs: %.24s)", n, n > 0 ? verbs[0] : "-");
        check("on-hook sends MH0", n == 1 && strcmp(verbs[0], "MH0") == 0, buf);
    }

    /* ------------------------------------------------------------------
     * 2. INBOUND. SR must ring the modem on its ordinary ring path, and only
     *    an off-hook from the modem may answer -- the relay must never answer
     *    a call on its own.
     * ------------------------------------------------------------------ */
    printf("\n2. INBOUND CALL\n");
    {
        struct rig r;
        rig_init(&r, "answer", 1);
        clk = 0;

        rig_run(&r, &clk, 200);
        check("no ringing before SR arrives", count_rings(r.mod_ctl) == 0, "");

        uint8_t sr[DMF_FRAME_BYTES];
        dmf_make_sipinfo(sr, "SR");
        link_write_all(r.dm_ctl.fd, sr, DMF_FRAME_BYTES);

        /*
         * One full ring burst: 2 s on out of a 6 s period, one event every
         * 24 ms, which is the ~42 Hz CRingDetector will accept.
         *
         * Start the burst on a period boundary. The cadence is keyed off
         * absolute time rather than off when SR arrived -- as it is in the
         * exchange -- so counting from an arbitrary instant lands partway
         * through a window and the arithmetic has to account for that. Aligning
         * is clearer than correcting for it.
         */
        clk = 6000;
        rig_run(&r, &clk, 2000);
        int rings = count_rings(r.mod_ctl);
        int want = 2000 / RING_TICK_MS + 1;      /* inclusive of the boundary */
        snprintf(buf, sizeof(buf), "(%d in 2 s, expect %d, ~%.1f ms apart)",
                 rings, want, rings ? 2000.0 / rings : 0.0);
        check("SR rings the modem at the cadence the detector needs",
              rings >= want - 2 && rings <= want + 2, buf);

        /*
         * The rate is the point, not the count: CRingDetector accepts only if
         * elapsed/cycles falls between 14 and 66 ms, and getting this wrong is
         * how the ring was silently rejected three times before.
         */
        double per = rings ? 2000.0 / rings : 0.0;
        snprintf(buf, sizeof(buf), "(%.1f ms/cycle, must be 14..66)", per);
        check("the ring rate is inside CRingDetector's accepted band",
              per > 14.0 && per < 66.0, buf);

        int n = drain_verbs(&r.dm_ctl, verbs, 16);
        snprintf(buf, sizeof(buf), "(%d verbs)", n);
        check("the relay never answers a call by itself", n == 0, buf);

        /* Silent phase of the cadence. */
        unsigned long before = clk;
        rig_run(&r, &clk, 2000);
        (void)before;
        rings = count_rings(r.mod_ctl);
        snprintf(buf, sizeof(buf), "(%d during the gap)", rings);
        check("ringing stops during the silent part of the cadence",
              rings == 0, buf);

        /* Now the modem answers. */
        link_send_ctl(r.mod_ctl, "OFFHOOK");
        rig_run(&r, &clk, 5);
        n = drain_verbs(&r.dm_ctl, verbs, 16);
        snprintf(buf, sizeof(buf), "(%d verbs: %.24s)", n, n > 0 ? verbs[0] : "-");
        check("the modem answering sends MA, not MD",
              n == 1 && strcmp(verbs[0], "MA") == 0, buf);

        /* And ringing must stop once answered. */
        rig_run(&r, &clk, 500);
        rings = count_rings(r.mod_ctl);
        snprintf(buf, sizeof(buf), "(%d after answer)", rings);
        check("ringing stops once the modem is off-hook", rings == 0, buf);
    }

    /* ------------------------------------------------------------------
     * 3. AUDIO RELAY. One frame in must be one frame out, in both directions,
     *    with the payload intact.
     * ------------------------------------------------------------------ */
    printf("\n3. AUDIO RELAY\n");
    {
        struct rig r;
        rig_init(&r, "4242", 0);
        clk = 0;
        link_send_ctl(r.mod_ctl, "OFFHOOK");
        rig_run(&r, &clk, 5);
        drain_verbs(&r.dm_ctl, verbs, 16);

        uint8_t a[DMF_FRAME_BYTES];
        make_audio(a, 1000);
        link_write_all(r.mod_audio, a, DMF_FRAME_BYTES);
        rig_run(&r, &clk, 5);

        int n = drain_frames(&r.dm_audio, fr, 8);
        int same = (n == 1) && memcmp(fr[0], a, DMF_FRAME_BYTES) == 0;
        snprintf(buf, sizeof(buf), "(%d frame%s, payload %s)", n,
                 n == 1 ? "" : "s", same ? "intact" : "CHANGED");
        check("modem audio reaches d-modem byte for byte", same, buf);

        make_audio(a, -2000);
        link_write_all(r.dm_audio.fd, a, DMF_FRAME_BYTES);
        rig_run(&r, &clk, 5);
        uint8_t got[DMF_FRAME_BYTES];
        struct dmf_stream st = { {0}, 0 };
        int m = dmf_stream_read(r.mod_audio, &st, (uint8_t (*)[DMF_FRAME_BYTES])got, 1);
        same = (m == 1) && memcmp(got, a, DMF_FRAME_BYTES) == 0;
        snprintf(buf, sizeof(buf), "(%d frame%s, payload %s)", m,
                 m == 1 ? "" : "s", same ? "intact" : "CHANGED");
        check("d-modem audio reaches the modem byte for byte", same, buf);

        /*
         * A frame split across two writes must still arrive whole. d-modem's
         * own reader gets this wrong; ours must not, because a desynchronised
         * 324-byte stream turns into noise rather than an error.
         */
        make_audio(a, 555);
        link_write_all(r.mod_audio, a, 100);
        rig_run(&r, &clk, 3);
        int partial = drain_frames(&r.dm_audio, fr, 8);
        link_write_all(r.mod_audio, a + 100, DMF_FRAME_BYTES - 100);
        rig_run(&r, &clk, 3);
        n = drain_frames(&r.dm_audio, fr, 8);
        same = (partial == 0) && (n == 1) && memcmp(fr[0], a, DMF_FRAME_BYTES) == 0;
        snprintf(buf, sizeof(buf), "(%d early, %d after the rest)", partial, n);
        check("a frame split across two writes is reassembled", same, buf);

        /* Counters should agree with what actually crossed. */
        snprintf(buf, sizeof(buf), "(to d-modem %lu, to modem %lu)",
                 r.c.frames_to_dm, r.c.frames_to_modem);
        check("frame counters match the traffic",
              r.c.frames_to_dm == 2 && r.c.frames_to_modem == 1, buf);
    }

    /* ------------------------------------------------------------------
     * 4. REMOTE HANGUP. SH must silence the receive path so the modem loses
     *    carrier and produces NO CARRIER through its own logic.
     * ------------------------------------------------------------------ */
    printf("\n4. REMOTE HANGUP\n");
    {
        struct rig r;
        rig_init(&r, "4242", 0);
        clk = 0;
        link_send_ctl(r.mod_ctl, "OFFHOOK");
        rig_run(&r, &clk, 5);
        drain_verbs(&r.dm_ctl, verbs, 16);

        uint8_t sh[DMF_FRAME_BYTES];
        dmf_make_sipinfo(sh, "SH");
        link_write_all(r.dm_ctl.fd, sh, DMF_FRAME_BYTES);
        rig_run(&r, &clk, 5);
        check("SH is recorded as a remote hangup", r.c.remote_hung == 1, "");

        uint8_t a[DMF_FRAME_BYTES];
        make_audio(a, 3000);
        link_write_all(r.dm_audio.fd, a, DMF_FRAME_BYTES);
        rig_run(&r, &clk, 5);

        uint8_t got[DMF_FRAME_BYTES];
        struct dmf_stream st = { {0}, 0 };
        int m = dmf_stream_read(r.mod_audio, &st, (uint8_t (*)[DMF_FRAME_BYTES])got, 1);
        int silent = 1;
        const int16_t *s = (const int16_t *)(got + 4);
        for (int i = 0; i < DMF_FRAME_8K; i++) if (s[i]) { silent = 0; break; }
        snprintf(buf, sizeof(buf), "(%d frame, %s)", m, silent ? "silent" : "AUDIBLE");
        check("audio after SH reaches the modem as silence", m == 1 && silent, buf);

        /* And the DTE-visible hangup is the modem's own doing: we must not have
         * invented a result code, only removed the carrier. */
        int n = drain_verbs(&r.dm_ctl, verbs, 16);
        snprintf(buf, sizeof(buf), "(%d verbs)", n);
        check("SH alone sends no verb back to d-modem", n == 0, buf);

        /* The modem eventually drops the line; that must produce MH0. */
        link_send_ctl(r.mod_ctl, "ONHOOK");
        rig_run(&r, &clk, 5);
        n = drain_verbs(&r.dm_ctl, verbs, 16);
        check("the modem dropping the line still sends MH0",
              n == 1 && strcmp(verbs[0], "MH0") == 0, "");
    }

    /* ------------------------------------------------------------------
     * 5. A CLOSED PEER must be reported, not spun on.
     * ------------------------------------------------------------------ */
    printf("\n5. PEER LOSS\n");
    {
        struct rig r;
        rig_init(&r, "4242", 0);
        clk = 0;
        close(r.dm_audio.fd);
        int rc = 0;
        for (int i = 0; i < 10 && rc == 0; i++) rc = sip_step(&r.c, clk++);
        check("a closed d-modem is reported as an error", rc < 0, "");
    }
    /*
     * RECORDING. The stereo capture is the primary artefact of a trunk call --
     * a call may not be repeatable, and everything computed live can be
     * recomputed from the file. So prove it carries the right samples in the
     * right channels, rather than merely producing a well-formed WAV.
     */
    printf("\n7. RECORDING\n");
    {
        struct rig r;
        char path[] = "/tmp/t_sipmode_rec.wav";
        unlink(path);
        setenv("HSF_RECORD", path, 1);
        rig_init(&r, "4242", 0);
        unsetenv("HSF_RECORD");
        clk = 0;

        /* Distinct, recognisable content each way: TX ramps up, RX ramps down.
         * Swapped channels or a duplicated direction cannot pass this. */
        enum { NF = 5 };
        int16_t tx[DMF_FRAME_8K], rx[DMF_FRAME_8K];
        uint8_t f[DMF_FRAME_BYTES];
        for (int k = 0; k < NF; k++) {
            for (int i = 0; i < DMF_FRAME_8K; i++) {
                tx[i] = (int16_t)( 1000 + k * 100 + i);
                rx[i] = (int16_t)(-1000 - k * 100 - i);
            }
            dmf_make_audio(f, tx, DMF_FRAME_8K);
            link_write_all(r.mod_audio, f, DMF_FRAME_BYTES);
            dmf_make_audio(f, rx, DMF_FRAME_8K);
            link_write_all(r.dm_audio.fd, f, DMF_FRAME_BYTES);
            rig_run(&r, &clk, 3);
        }
        sip_close_recording(&r.c);

        static int16_t gtx[DMF_FRAME_8K * NF], grx[DMF_FRAME_8K * NF];
        int rate = 0;
        long got = wav_read(path, gtx, grx, DMF_FRAME_8K * NF, &rate);
        char b[96];
        snprintf(b, sizeof(b), "(%ld samples at %d Hz, want %d at 8000)",
                 got, rate, DMF_FRAME_8K * NF);
        check("recording is 8 kHz and the expected length",
              got == DMF_FRAME_8K * NF && rate == 8000, b);

        int okc = 1;
        for (int k = 0; k < NF && okc; k++)
            for (int i = 0; i < DMF_FRAME_8K; i++) {
                if (gtx[k*DMF_FRAME_8K+i] != (int16_t)( 1000 + k*100 + i) ||
                    grx[k*DMF_FRAME_8K+i] != (int16_t)(-1000 - k*100 - i)) {
                    okc = 0; break;
                }
            }
        check("ch0 is TX and ch1 is RX, sample for sample", okc, "");
        snprintf(b, sizeof(b), "(%lu pairs, %lu/%lu dropped)",
                 r.c.rec_pairs, r.c.rec_tx_dropped, r.c.rec_rx_dropped);
        check("every frame slot was paired, none dropped",
              r.c.rec_pairs == NF && !r.c.rec_tx_dropped && !r.c.rec_rx_dropped, b);
        unlink(path);
    }

    /*
     * REDIAL CAP. A modem that fails to train hangs up and tries again, and on
     * this path every attempt is a real call on a PBX wired to the PSTN. The
     * single deliberate call is safe by construction -- the number is fixed in
     * argv -- but the retry loop is exactly what d-modem's allow-list was the
     * last line of defence against, so it has to be bounded here.
     */
    printf("\n6. REDIAL CAP\n");
    {
        struct rig r;
        setenv("HSF_DIAL_MAX", "2", 1);
        rig_init(&r, "4242", 0);
        clk = 0;
        int dials = 0, refused = 0, rc = 0;
        for (int attempt = 0; attempt < 5 && !refused; attempt++) {
            link_send_ctl(r.mod_ctl, "OFFHOOK");
            for (int i = 0; i < 5 && rc == 0; i++) rc = sip_step(&r.c, clk++);
            if (rc < 0) { refused = 1; break; }
            /* Count MD verbs specifically -- MH1 also lands in the queue. */
            int n = drain_verbs(&r.dm_ctl, verbs, 16);
            for (int i = 0; i < n; i++)
                if (strncmp(verbs[i], "MD", 2) == 0) dials++;
            link_send_ctl(r.mod_ctl, "ONHOOK");
            for (int i = 0; i < 5 && rc == 0; i++) rc = sip_step(&r.c, clk++);
            if (rc < 0) { refused = 1; break; }
            drain_verbs(&r.dm_ctl, verbs, 16);
        }
        char b[96];
        snprintf(b, sizeof(b), "(%d dials, then refused=%d; cap is 2)",
                 dials, refused);
        check("redial stops at HSF_DIAL_MAX", refused && dials == 2, b);
        unsetenv("HSF_DIAL_MAX");
    }

    /* --- Dial guards. The bench PBX reaches the PSTN; these are the only
       remaining barrier now that d-modem's allow-list is being removed. --- */
    {
        unsetenv("HSF_DIAL_ALLOW");
        check("unset allow-list permits any number",
              sip_dial_allowed("4242") && sip_dial_allowed("01234"), "");

        setenv("HSF_DIAL_ALLOW", "4242,4343", 1);
        check("listed numbers are permitted",
              sip_dial_allowed("4242") && sip_dial_allowed("4343"), "");
        check("unlisted number is refused", !sip_dial_allowed("999"), "");
        /* A prefix must not pass for the whole: "424" is not "4242", and a
         * substring match here would let a wrong number through. */
        check("a prefix of a listed number is refused",
              !sip_dial_allowed("424"), "");
        check("a listed number as a prefix is refused",
              !sip_dial_allowed("42425"), "");
        check("empty number is refused", !sip_dial_allowed(""), "");

        setenv("HSF_DIAL_ALLOW", " 4242 , 4343 ", 1);
        check("surrounding spaces in the list are tolerated",
              sip_dial_allowed("4242") && sip_dial_allowed("4343"), "");
        unsetenv("HSF_DIAL_ALLOW");
    }


    /* ------------------------------------------------------------------
     * REPEATED INBOUND CALLS.
     *
     * An answerer that takes one call and stops is the worst failure this rig
     * can have, because of how it PRESENTS: the first call connects, every one
     * after it fails at a far end with nothing obviously wrong, and the whole
     * thing reads as an intermittent SIP path. One live batch was written up
     * as "2 of 4 calls connect" and was entirely this.
     *
     * So drive three calls through ONE sipcall and assert the third behaves
     * exactly like the first. Checking the state resets is not enough -- the
     * observable behaviour is what a measurement depends on.
     * ------------------------------------------------------------------ */
    printf("\n8. REPEATED INBOUND CALLS\n");
    {
        struct rig r;
        uint8_t sr[DMF_FRAME_BYTES], sh[DMF_FRAME_BYTES];
        int call, ok_ma = 1, ok_ring = 1, ok_state = 1, ok_restart = 1;

        dmf_make_sipinfo(sr, "SR");
        dmf_make_sipinfo(sh, "SH");
        rig_init(&r, "answer", 1);
        clk = 0;

        for (call = 1; call <= 3; call++) {
            /* Align to a cadence boundary so each call sees the same ring
             * window; the cadence is keyed off absolute time. */
            clk = (unsigned long)call * 12000;

            link_write_all(r.dm_ctl.fd, sr, DMF_FRAME_BYTES);
            rig_run(&r, &clk, 2000);
            if (count_rings(r.mod_ctl) < 10) ok_ring = 0;

            link_send_ctl(r.mod_ctl, "OFFHOOK");
            rig_run(&r, &clk, 5);
            int n = drain_verbs(&r.dm_ctl, verbs, 16);
            if (n != 1 || strcmp(verbs[0], "MA") != 0) ok_ma = 0;
            snprintf(buf, sizeof(buf), "(call %d: %d verbs, %.8s)",
                     call, n, n > 0 ? verbs[0] : "-");
            check("each inbound call is answered with MA",
                  n == 1 && strcmp(verbs[0], "MA") == 0, buf);

            /*
             * Far end hangs up. Losing carrier does NOT put the modem back on
             * hook -- on a real line replacing the handset is the human's job
             * and on SIP nobody does it -- so the relay has to release the line
             * itself, with HANGUP (an ATH at the modem child). That used to
             * crash the driver, which is why this once asserted a request to
             * REPLACE the child instead; src/memguard.c is what made releasing
             * it possible. Here we play the modem: assert the release, then
             * report the on-hook that a real modem would.
             */
            link_write_all(r.dm_ctl.fd, sh, DMF_FRAME_BYTES);
            rig_run(&r, &clk, 20);
            int rel = saw_ctl(r.mod_ctl, LINK_MSG_HANGUP);
            snprintf(buf, sizeof(buf), "(call %d: %d HANGUP, want_restart=%d)",
                     call, rel, r.c.want_restart);
            if (rel != 1 || r.c.want_restart) ok_restart = 0;
            check("the far end going away releases the line, not the child",
                  rel == 1 && !r.c.want_restart, buf);

            /* The modem's half: it obeys the ATH and reports on-hook. */
            link_send_ctl(r.mod_ctl, "ONHOOK");
            rig_run(&r, &clk, 5);
            drain_verbs(&r.dm_ctl, verbs, 16);

            /*
             * Every field the next call keys off must be back where it started.
             * ring_pending especially: an SR arriving while it is still set
             * from the previous call is silently dropped.
             *
             * offhook is 0 here, not -1. The -1 is "we have never heard from
             * this child"; the same child has now told us it is on hook, and
             * that is a stronger statement than not knowing.
             */
            if (r.c.ring_pending || r.c.call_up || r.c.remote_hung ||
                r.c.offhook != 0 || r.c.dt_active)
                ok_state = 0;
            snprintf(buf, sizeof(buf),
                     "(call %d: ring_pending=%d call_up=%d remote_hung=%d "
                     "offhook=%d dt=%d)", call, r.c.ring_pending, r.c.call_up,
                     r.c.remote_hung, r.c.offhook, r.c.dt_active);
            check("state returns to idle after the call",
                  !r.c.ring_pending && !r.c.call_up && !r.c.remote_hung &&
                  r.c.offhook == 0 && !r.c.dt_active, buf);
        }

        check("three consecutive calls all answered", ok_ma, "");
        check("three consecutive calls all rang", ok_ring, "");
        check("state is reusable across all three", ok_state, "");
        check("and the line is released each time, on one child", ok_restart, "");
    }

    /* ------------------------------------------------------------------
     * 9. AN ANSWERER NEVER ORIGINATES.
     *
     * Not a hypothetical. Releasing the line with ATH re-arms the ring
     * detector, a ring still in flight from the cadence got auto-answered, and
     * the relay read that off-hook as an outbound call -- it dialled the
     * literal string "answer" as a destination, LIVE, on a bench whose PBX
     * reaches the PSTN. It failed on an unsupported transport rather than
     * reaching anyone, and the dial cap would not have stopped it: each
     * spurious answer is attempt 1 of a fresh count.
     * ------------------------------------------------------------------ */
    printf("\n9. AN ANSWERER NEVER ORIGINATES\n");
    {
        struct rig r;
        rig_init(&r, "answer", 1);              /* answer_mode = 1 */
        clk = 0;
        drain_verbs(&r.dm_ctl, verbs, 16);

        /* Off-hook with nothing ringing at us -- the spurious answer. */
        link_send_ctl(r.mod_ctl, "OFFHOOK");
        rig_run(&r, &clk, 10);

        int n = drain_verbs(&r.dm_ctl, verbs, 16);
        int dialled = 0;
        for (int i = 0; i < n; i++)
            if (strncmp(verbs[i], "MD", 2) == 0) dialled = 1;
        snprintf(buf, sizeof(buf), "(%d verbs, %.12s, dials=%lu)",
                 n, n ? verbs[0] : "-", r.c.dials);
        check("a spurious off-hook does not place a call",
              !dialled && r.c.dials == 0, buf);

        /* And the line is released, so the next real ring can be answered. */
        int rel = saw_ctl(r.mod_ctl, LINK_MSG_HANGUP);
        snprintf(buf, sizeof(buf), "(%d HANGUP, spurious=%lu)",
                 rel, r.c.spurious_offhook);
        check("and the line is released instead",
              rel == 1 && r.c.spurious_offhook == 1, buf);
    }

    /* ------------------------------------------------------------------
     * 10. THE PROBE ANSWERS ITSELF.
     *
     * With HSF_SIP_PROBE the child is the line probe, which has no control
     * channel and so can never report OFFHOOK. Without this the inbound call
     * rings forever and a paired probe -- known signals at BOTH ends, each
     * quiet except when transmitting -- is not possible at all.
     * ------------------------------------------------------------------ */
    printf("\n10. THE PROBE ANSWERS ITSELF\n");
    {
        struct rig r;
        setenv("HSF_SIP_PROBE", "/dev/null", 1);
        rig_init(&r, "answer", 1);
        unsetenv("HSF_SIP_PROBE");
        clk = 0;
        drain_verbs(&r.dm_ctl, verbs, 16);

        uint8_t sr[DMF_FRAME_BYTES];
        dmf_make_sipinfo(sr, "SR");
        link_write_all(r.dm_ctl.fd, sr, DMF_FRAME_BYTES);
        rig_run(&r, &clk, 10);

        int n = drain_verbs(&r.dm_ctl, verbs, 16);
        snprintf(buf, sizeof(buf), "(%d verbs, %.8s)", n, n ? verbs[0] : "-");
        check("an inbound call is answered with MA and no ring cadence",
              n == 1 && strcmp(verbs[0], "MA") == 0, buf);

        /* And it must not have rung: the probe has no ring detector to hear it,
         * so ringing would be three seconds of nothing followed by nothing. */
        int rings = count_rings(r.mod_ctl);
        snprintf(buf, sizeof(buf), "(%d rings, ring_pending=%d, call_up=%d)",
                 rings, r.c.ring_pending, r.c.call_up);
        check("the modem is not rung, and the call is marked up",
              rings == 0 && !r.c.ring_pending && r.c.call_up, buf);
    }

    printf("\n%s\n", fail ? "FAILED" : "all checks passed");
    return fail;
}
