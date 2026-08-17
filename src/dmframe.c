/*
 * dmframe.c - D-modem socket_frame codec and rate/framing adapter.
 *
 * Bridges our engine's stream (S16LE mono, 16000 Hz, 128-sample blocks) to the
 * D-modem fork's channel (S16LE mono, 8000 Hz, 160-sample frames inside a
 * 324-byte typed frame).
 *
 * The two framings do not divide into one another -- 20 ms is 2.5 of our
 * blocks -- so each direction carries a small FIFO and emits whenever enough
 * has accumulated. They do close exactly at 40 ms (5 blocks = 2 frames), so
 * the FIFOs stay bounded and nothing accumulates over time.
 *
 * Wire layout, verified by compiling the fork's own header in both -m32 and
 * -m64 (sizeof == 324, data at offset 4 in both):
 *
 *     struct socket_frame {
 *         enum socket_frame_types type;   // 4 bytes: AUDIO=0, VOLUME=1, SIP_INFO=2
 *         union {
 *             char  audio[320];           // 160 samples S16LE @ 8000 Hz
 *             int   volume;
 *             char  sip[256];
 *         } data;                         // 320 bytes
 *     };
 *
 * VOLUME is the AT L monitor-speaker setting and drives only local loudspeaker
 * ports -- it is NOT channel gain, and using it as such would be wrong.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <poll.h>
#include <string.h>
#include <unistd.h>

#include <stdlib.h>

#include "dmframe.h"

int dmf_prefill = DMF_PREFILL;

void dmf_init(struct dmframe *d)
{
    const char *e = getenv("HSF_PREFILL");
    if (e) dmf_prefill = atoi(e) * DMF_BLOCK_16K;   /* in blocks */
    memset(d, 0, sizeof(*d));
    resample_init(&d->down);
    resample_init(&d->up);
}

/* ---- our engine -> the channel ------------------------------------------ */

void dmf_push_block(struct dmframe *d, const int16_t *blk16k, int n)
{
    int16_t tmp[DMF_BLOCK_16K];
    if (n > DMF_BLOCK_16K) n = DMF_BLOCK_16K;
    int got = resample_down(&d->down, blk16k, n, tmp);
    for (int i = 0; i < got && d->tx_n < DMF_FIFO; i++)
        d->tx[d->tx_n++] = tmp[i];
}

int dmf_take_frame(struct dmframe *d, uint8_t *frame324)
{
    if (d->tx_n < DMF_FRAME_8K) return 0;

    uint32_t type = DMF_TYPE_AUDIO;
    memcpy(frame324, &type, 4);
    memcpy(frame324 + 4, d->tx, DMF_FRAME_8K * 2);
    memset(frame324 + 4 + DMF_FRAME_8K * 2, 0,
           DMF_FRAME_BYTES - 4 - DMF_FRAME_8K * 2);

    d->tx_n -= DMF_FRAME_8K;
    memmove(d->tx, d->tx + DMF_FRAME_8K, (size_t)d->tx_n * 2);
    return 1;
}

/* ---- the channel -> our engine ------------------------------------------ */

int dmf_push_frame(struct dmframe *d, const uint8_t *frame324)
{
    uint32_t type;
    memcpy(&type, frame324, 4);
    if (type != DMF_TYPE_AUDIO)
        return 0;              /* VOLUME / SIP_INFO are not audio; ignore here */

    int16_t in8k[DMF_FRAME_8K];
    memcpy(in8k, frame324 + 4, DMF_FRAME_8K * 2);

    int16_t tmp[DMF_FRAME_8K * 2];
    int got = resample_up(&d->up, in8k, DMF_FRAME_8K, tmp);
    for (int i = 0; i < got && d->rx_n < DMF_FIFO; i++)
        d->rx[d->rx_n++] = tmp[i];
    return 1;
}

/* Can a full block be delivered now, respecting the prefill? */
int dmf_have_block(const struct dmframe *d, int n)
{
    if (!d->primed) return d->rx_n >= dmf_prefill;
    return d->rx_n >= n;
}

int dmf_pull_block(struct dmframe *d, int16_t *blk16k, int n)
{
    if (n > DMF_BLOCK_16K) n = DMF_BLOCK_16K;

    /*
     * Prefill before delivering anything.
     *
     * In and out are exactly rate-matched -- 5 blocks out per 2 frames in --
     * so with no buffer the FIFO drains to precisely zero once per 40 ms
     * period and rides there with no margin at all:
     *
     *     rx_n:  192, 64, 256, 128, 0, 192, 64, 256, 128, 0 ...
     *
     * Any jitter then underruns and injects silence into the middle of a
     * carrier, which the far end takes as symbol errors. The link stays up and
     * the data still arrives, because V.42 retransmits -- so the symptom is
     * not corruption but roughly half the negotiated throughput, which is
     * exactly what was measured.
     *
     * Holding DMF_PREFILL of slack costs that much one-way latency and makes
     * the FIFO oscillate above zero instead of touching it.
     */
    if (!d->primed) {
        if (d->rx_n < dmf_prefill) {
            memset(blk16k, 0, (size_t)n * 2);
            return 0;               /* priming, not an underrun */
        }
        d->primed = 1;
    }

    if (d->rx_n < n) {
        /* Underrun: hand the engine silence rather than stale audio. A modem
         * treats a repeated block as a real signal and will chase it. */
        memset(blk16k, 0, (size_t)n * 2);
        d->underruns++;
        return 0;
    }
    memcpy(blk16k, d->rx, (size_t)n * 2);
    d->rx_n -= n;
    memmove(d->rx, d->rx + n, (size_t)d->rx_n * 2);
    return 1;
}

void dmf_make_audio(uint8_t *frame324, const int16_t *pcm8k, int n)
{
    uint32_t type = DMF_TYPE_AUDIO;
    if (n > DMF_FRAME_8K) n = DMF_FRAME_8K;
    memset(frame324, 0, DMF_FRAME_BYTES);
    memcpy(frame324, &type, 4);
    memcpy(frame324 + 4, pcm8k, (size_t)n * sizeof(int16_t));
}

int dmf_get_audio(const uint8_t *frame324, int16_t *pcm8k, int n)
{
    if (dmf_frame_type(frame324) != DMF_TYPE_AUDIO) return 0;
    if (n > DMF_FRAME_8K) n = DMF_FRAME_8K;
    memcpy(pcm8k, frame324 + 4, (size_t)n * sizeof(int16_t));
    return n;
}

void dmf_make_volume(uint8_t *frame324, int value)
{
    uint32_t type = DMF_TYPE_VOLUME;
    memset(frame324, 0, DMF_FRAME_BYTES);
    memcpy(frame324, &type, 4);
    memcpy(frame324 + 4, &value, sizeof(value));
}

void dmf_make_sipinfo(uint8_t *frame324, const char *msg)
{
    uint32_t type = DMF_TYPE_SIP_INFO;
    int n;

    memset(frame324, 0, DMF_FRAME_BYTES);
    memcpy(frame324, &type, 4);
    if (!msg) return;

    /*
     * Truncate rather than overrun, and keep the NUL: the receiver reads this
     * as a C string, and the only field that could ever be long is a dial
     * number. Copy at most MAX-1 so the terminator always survives -- the
     * frame is already zeroed, so writing n bytes leaves it terminated.
     */
    n = (int)strlen(msg);
    if (n > DMF_SIP_INFO_MAX - 1) n = DMF_SIP_INFO_MAX - 1;
    memcpy(frame324 + 4, msg, (size_t)n);
}

int dmf_get_sipinfo(const uint8_t *frame324, char *out, int outsz)
{
    int i;

    if (outsz <= 0) return 0;
    if (dmf_frame_type(frame324) != DMF_TYPE_SIP_INFO) { out[0] = 0; return 0; }

    /*
     * Do not trust the sender to have terminated it. A 256-byte field arriving
     * full of non-NUL bytes would otherwise run off the end of the union and
     * into whatever follows, so bound the copy by BOTH the field and the
     * caller's buffer and terminate here.
     */
    for (i = 0; i < outsz - 1 && i < DMF_SIP_INFO_MAX; i++) {
        char c = (char)frame324[4 + i];
        if (!c) break;
        out[i] = c;
    }
    out[i] = 0;
    return i;
}

int dmf_frame_type(const uint8_t *frame324)
{
    uint32_t type;
    memcpy(&type, frame324, 4);
    return (int)type;
}

int dmf_stream_read(int fd, struct dmf_stream *st,
                    uint8_t out[][DMF_FRAME_BYTES], int maxout)
{
    int got = 0;

    while (got < maxout) {
        struct pollfd p = { .fd = fd, .events = POLLIN };
        if (poll(&p, 1, 0) <= 0 || !(p.revents & POLLIN)) break;

        ssize_t r = read(fd, st->part + st->n, (size_t)(DMF_FRAME_BYTES - st->n));
        if (r == 0) return -1;                    /* peer closed */
        if (r < 0) {
            if (errno == EINTR) continue;
            if (errno == EAGAIN || errno == EWOULDBLOCK) break;
            return -1;
        }
        /* Accumulate: only hand back whole frames, keeping any remainder for
         * the next call. This is the part d-modem gets wrong. */
        st->n += (int)r;
        if (st->n == DMF_FRAME_BYTES) {
            memcpy(out[got++], st->part, DMF_FRAME_BYTES);
            st->n = 0;
        }
    }
    return got;
}
