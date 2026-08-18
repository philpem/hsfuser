/*
 * probemode.c - drive the probe over a real socket_frame path, and record it.
 *
 * Two entry points, and the second is the more important one:
 *
 *   probemode_run      play the stimulus down an fd, capture what comes back,
 *                      write the recording, print the report.
 *   probemode_offline  read a recording and print the same report.
 *
 * THE RECORDING IS THE DELIVERABLE. A trunk call costs money and may not be
 * repeatable, so everything computed live can be recomputed from the file but
 * nothing can be recovered that was not written. That is why the capture path
 * is deliberately dumb -- it writes what was sent and what arrived, in the slot
 * it happened, and does no alignment or repair -- and why the offline entry
 * point produces the identical report rather than a reduced one.
 *
 * The recording is also useful for traffic that is not ours: with TX and RX
 * sample-aligned in one file, the echo path can be fitted from a recording of
 * an ordinary modem call, no test signal required.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "chirp.h"
#include "probe.h"
#include "probemode.h"

/* Tunable because the right window depends on the path: tens of ms for a
 * hybrid, hundreds for a packet round trip. See CHIRP_MAXTAP. */
static int g_echo_taps = PROBE_ECHO_TAPS;
#include "dmframe.h"
#include "wavio.h"

#define MAXSAMP  (PROBE_RATE * 300)     /* five minutes is plenty */

static int16_t g_ref[MAXSAMP];
static int16_t g_rx[MAXSAMP];
static struct probe_frame g_fr[MAXSAMP / PROBE_FRAME];

static double now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1000.0 + ts.tv_nsec / 1e6;
}

static void cfg_from_env(struct probe_cfg *c)
{
    const char *v;
    probe_cfg_default(c);
    /* Clock offset is the one measurement that only resolves with time, so it
     * is the one worth lengthening for a trunk run. */
    if ((v = getenv("PROBE_CLOCK_S"))) c->clock_s = atof(v);
    if ((v = getenv("PROBE_LEVEL")))   c->level   = atof(v);
}

/*
 * PROBE_CHIRP swaps the standard stimulus for a chirp train.
 *
 * The standard stimulus measures everything and is right for a path we can have
 * to ourselves. Echo against a real hybrid is the case it cannot do, because
 * the far end answers and starts training immediately and never goes quiet --
 * so this exists for exactly one job: emit something the far end's V.34 cannot
 * imitate, and read the echo out from underneath it. See chirp.h.
 */
static int chirpmode_run(int audio_fd, const char *wavpath)
{
    struct chirp_cfg c;
    struct chirp_report r;
    struct dmf_stream st;
    struct wavwriter w;
    uint8_t frame[DMF_FRAME_BYTES];
    long n, i;
    int rec = (wavpath && *wavpath);
    const char *v;
    struct timespec next;

    chirp_cfg_default(&c);
    if ((v = getenv("CHIRP_SWEEP_S"))) c.sweep_s = atof(v);
    if ((v = getenv("CHIRP_GAP_S")))   c.gap_s   = atof(v);
    if ((v = getenv("PROBE_ECHO_TAPS"))) g_echo_taps = atoi(v);
    if ((v = getenv("CHIRP_REPS")))    c.reps    = atoi(v);
    if ((v = getenv("CHIRP_LEVEL")))   c.level   = atof(v);

    n = chirp_len(&c);
    if (n > MAXSAMP) { fprintf(stderr, "[chirp] stimulus too long\n"); return 1; }
    chirp_stimulus(&c, g_ref);
    memset(&st, 0, sizeof(st));
    memset(g_rx, 0, sizeof(int16_t) * (size_t)n);

    printf("[chirp] %d x %.0f ms sweep %.0f-%.0f Hz, %.0f ms gap, %.1f s total%s%s\n",
           c.reps, c.sweep_s * 1000.0, CHIRP_F0, CHIRP_F1, c.gap_s * 1000.0,
           (double)n / CHIRP_RATE, rec ? ", recording to " : "", rec ? wavpath : "");
    fflush(stdout);

    if (rec && wav_create(&w, wavpath) != 0) {
        fprintf(stderr, "[chirp] cannot write %s\n", wavpath);
        return 1;
    }

    clock_gettime(CLOCK_MONOTONIC, &next);
    for (i = 0; i + PROBE_FRAME <= n; i += PROBE_FRAME) {
        int16_t out[PROBE_FRAME];
        int got = 0;

        dmf_make_audio(frame, g_ref + i, PROBE_FRAME);
        if (write(audio_fd, frame, DMF_FRAME_BYTES) != DMF_FRAME_BYTES) break;
        {
            struct pollfd p = { .fd = audio_fd, .events = POLLIN };
            uint8_t in[4][DMF_FRAME_BYTES];
            if (poll(&p, 1, 30) > 0) {
                int k, nf = dmf_stream_read(audio_fd, &st, in, 4);
                if (nf < 0) break;
                for (k = 0; k < nf && !got; k++)
                    if (dmf_frame_type(in[k]) == DMF_TYPE_AUDIO) {
                        dmf_get_audio(in[k], out, PROBE_FRAME);
                        got = 1;
                    }
            }
        }
        if (!got) memset(out, 0, sizeof(out));
        memcpy(g_rx + i, out, sizeof(out));
        if (rec) wav_write(&w, g_ref + i, out, PROBE_FRAME);

        next.tv_nsec += 20L * 1000L * 1000L;
        while (next.tv_nsec >= 1000000000L) { next.tv_nsec -= 1000000000L; next.tv_sec++; }
        clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &next, NULL);
    }
    if (rec && wav_close(&w) == 0) printf("[chirp] wrote %s\n", wavpath);

    if (chirp_fit(&c, g_rx, n, g_echo_taps, &r) != 0) {
        fprintf(stderr, "[chirp] fit failed\n");
        return 1;
    }
    chirp_print(&c, &r);
    return 0;
}

int chirpmode_offline(const char *wavpath)
{
    struct chirp_cfg c;
    struct chirp_report r;
    int rate = 0;
    long got;
    const char *v;

    chirp_cfg_default(&c);
    if ((v = getenv("CHIRP_SWEEP_S"))) c.sweep_s = atof(v);
    if ((v = getenv("CHIRP_GAP_S")))   c.gap_s   = atof(v);
    if ((v = getenv("PROBE_ECHO_TAPS"))) g_echo_taps = atoi(v);
    if ((v = getenv("CHIRP_REPS")))    c.reps    = atoi(v);
    if ((v = getenv("CHIRP_LEVEL")))   c.level   = atof(v);

    got = wav_read(wavpath, g_ref, g_rx, MAXSAMP, &rate);
    if (got <= 0) { fprintf(stderr, "[chirp] cannot read %s\n", wavpath); return 1; }
    if (rate != CHIRP_RATE)
        fprintf(stderr, "[chirp] warning: %d Hz, expected %d\n", rate, CHIRP_RATE);
    printf("[chirp] %ld samples (%.1f s) from %s\n",
           got, (double)got / CHIRP_RATE, wavpath);
    /*
     * The chirp settings must match the run that produced the file -- the
     * analysis reconstructs the sweep rather than reading it from ch0, so a
     * mismatch reads as no echo rather than as an error.
     */
    if (chirp_fit(&c, g_rx, got, g_echo_taps, &r) != 0) {
        fprintf(stderr, "[chirp] fit failed\n");
        return 1;
    }
    chirp_print(&c, &r);
    return 0;
}

int probemode_run(int audio_fd, const char *wavpath)
{
    if (getenv("PROBE_CHIRP")) return chirpmode_run(audio_fd, wavpath);

    struct probe_cfg c;
    struct probe_report r;
    struct dmf_stream st;
    struct wavwriter w;
    uint8_t frame[DMF_FRAME_BYTES];
    int n, i, nfr = 0, rec = (wavpath && *wavpath);
    double t0;

    cfg_from_env(&c);
    n = probe_len(&c);
    if (n > MAXSAMP) { fprintf(stderr, "[probe] stimulus too long\n"); return 1; }
    probe_stimulus(&c, g_ref);
    memset(&st, 0, sizeof(st));
    memset(g_rx, 0, sizeof(int16_t) * (size_t)n);

    printf("[probe] %d samples (%.1f s), clock section %.0f s%s%s\n",
           n, (double)n / PROBE_RATE, c.clock_s,
           rec ? ", recording to " : "", rec ? wavpath : "");
    fflush(stdout);

    if (rec && wav_create(&w, wavpath) != 0) {
        fprintf(stderr, "[probe] cannot write %s\n", wavpath);
        return 1;
    }

    /*
     * WAIT FOR THE PATH TO BE LIVE BEFORE TRANSMITTING ANYTHING.
     *
     * The stimulus opens with a marker the analysis aligns on. Sending it
     * before the call has media throws it away -- sipmode has nowhere to put it
     * and hsfsip drains it -- and every later section then arrives unanchored.
     * MEASURED: a paired probe where both ends started at process start reported
     * "could not align: nothing recognisable came back" at BOTH ends, having
     * lost 0.6 s and 2.8 s of stimulus respectively to the call setup.
     *
     * The first inbound frame is the trigger, and it needs no control channel:
     * hsfsip writes one frame every 20 ms once the call is bridged, INCLUDING
     * silence, so a frame arrives whether or not the far end is transmitting.
     * That also means two probes facing each other cannot deadlock waiting for
     * one another -- neither is waiting on the other's stimulus, only on the
     * path itself.
     */
    {
        const char *wv = getenv("PROBE_WAIT_S");
        double waited = 0.0, limit = 1000.0 * (wv ? atof(wv) : 90.0);
        struct pollfd pw = { .fd = audio_fd, .events = POLLIN };
        struct dmf_stream gst;
        int go = 0;

        memset(&gst, 0, sizeof(gst));
        while (waited < limit && !go) {
            uint8_t in[8][DMF_FRAME_BYTES];
            int k, nf;
            if (poll(&pw, 1, 100) <= 0) { waited += 100.0; continue; }
            nf = dmf_stream_read(audio_fd, &gst, in, 8);
            if (nf < 0) break;
            /* Anything that is not audio is the relay talking to us, and the
             * only thing it says here is "the call is up". Frames that arrive
             * before it are pre-call and deliberately dropped. */
            for (k = 0; k < nf; k++)
                if (dmf_frame_type(in[k]) != DMF_TYPE_AUDIO) go = 1;
        }
        if (!go) waited = limit;
        if (waited >= limit) {
            fprintf(stderr, "[probe] no audio arrived in %.0f s; the path never "
                            "came up, so there is nothing to characterise\n",
                    limit / 1000.0);
            if (rec) wav_close(&w);
            return 1;
        }
        printf("[probe] path is live after %.1f s; starting the stimulus\n",
               waited / 1000.0);
        fflush(stdout);
    }

    t0 = now_ms();
    {
        struct timespec next;
        clock_gettime(CLOCK_MONOTONIC, &next);
    for (i = 0; i + PROBE_FRAME <= n; i += PROBE_FRAME) {
        int16_t out[PROBE_FRAME];
        int got = 0;

        /*
         * One frame out, one frame in, every 20 ms. The peer may be d-modem,
         * whose media thread BLOCKS on this socket until an audio frame
         * arrives (docs/pjsip-backend.md), so falling behind here stalls the
         * far side rather than merely glitching.
         */
        dmf_make_audio(frame, g_ref + i, PROBE_FRAME);
        if (write(audio_fd, frame, DMF_FRAME_BYTES) != DMF_FRAME_BYTES) break;

        /*
         * Wait up to a frame and a half. A frame that never comes is silence,
         * which is exactly what the modem would have heard, so that is what
         * gets recorded -- see the note in wavio.h about not repairing.
         */
        {
            struct pollfd p = { .fd = audio_fd, .events = POLLIN };
            uint8_t in[4][DMF_FRAME_BYTES];
            if (poll(&p, 1, 30) > 0) {
                int k, nf = dmf_stream_read(audio_fd, &st, in, 4);
                if (nf < 0) break;
                /* Take the FIRST audio frame of the batch, not the last: this
                 * slot's arrival is the oldest one waiting, and keeping the
                 * newest would silently discard the others as loss. */
                for (k = 0; k < nf && !got; k++)
                    if (dmf_frame_type(in[k]) == DMF_TYPE_AUDIO) {
                        dmf_get_audio(in[k], out, PROBE_FRAME);
                        got = 1;
                    }
            }
        }
        if (!got) memset(out, 0, sizeof(out));
        memcpy(g_rx + i, out, sizeof(out));

        if (nfr < (int)(sizeof(g_fr)/sizeof(g_fr[0]))) {
            g_fr[nfr].t_ms = now_ms() - t0;
            g_fr[nfr].arrived = got;
            memcpy(g_fr[nfr].s, out, sizeof(out));
            nfr++;
        }
        if (rec) wav_write(&w, g_ref + i, out, PROBE_FRAME);

        /*
         * PACE AT 20 ms, against an absolute schedule rather than a sleep of
         * fixed length -- otherwise the run drifts by however long each
         * iteration took. Without pacing the loop runs as fast as the socket
         * allows, which floods a real peer and makes every arrival timestamp
         * meaningless: jitter, VAD and loss-burst structure are all measured
         * against the 20 ms cadence, so they measure nothing if we do not keep
         * it ourselves.
         */
        next.tv_nsec += 20L * 1000L * 1000L;
        while (next.tv_nsec >= 1000000000L) { next.tv_nsec -= 1000000000L; next.tv_sec++; }
        clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &next, NULL);
    }
    }
    if (rec && wav_close(&w) == 0)
        printf("[probe] wrote %s\n", wavpath);

    if (probe_analyse(&c, g_ref, g_rx, g_fr, nfr, &r) != 0) {
        fprintf(stderr, "[probe] could not align: nothing recognisable came "
                        "back. The recording is still on disk.\n");
        return 1;
    }
    probe_print(&c, &r);
    if (getenv("PROBE_JSON")) probe_print_json(&c, &r);
    return 0;
}

int probemode_offline(const char *wavpath)
{
    struct probe_cfg c;
    struct probe_report r;
    int rate = 0;
    long got;

    cfg_from_env(&c);
    got = wav_read(wavpath, g_ref, g_rx, MAXSAMP, &rate);
    if (got <= 0) { fprintf(stderr, "[probe] cannot read %s\n", wavpath); return 1; }
    if (rate != PROBE_RATE)
        fprintf(stderr, "[probe] warning: %d Hz, expected %d\n", rate, PROBE_RATE);
    printf("[probe] %ld samples (%.1f s) from %s\n",
           got, (double)got / PROBE_RATE, wavpath);

    /*
     * The stimulus-specific measurements (codec, response, levels, VAD) assume
     * channel 0 is our own stimulus, and PROBE_CLOCK_S has to match the run
     * that produced the file. The echo fit and the delay do not care, so a
     * recording of arbitrary traffic still yields those -- which is the point
     * of recording TX alongside RX.
     */
    if (got < probe_len(&c))
        fprintf(stderr, "[probe] file is shorter than the configured stimulus; "
                        "set PROBE_CLOCK_S to the value used at capture\n");

    if (probe_analyse(&c, g_ref, g_rx, NULL, 0, &r) != 0) {
        fprintf(stderr, "[probe] could not align the two channels\n");
        return 1;
    }
    probe_print(&c, &r);
    if (getenv("PROBE_JSON")) probe_print_json(&c, &r);
    return 0;
}
