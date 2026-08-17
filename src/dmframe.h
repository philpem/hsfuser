#ifndef HSFUSER_DMFRAME_H
#define HSFUSER_DMFRAME_H

#include <stdint.h>
#include "resample.h"

/* D-modem fork wire format (slmodemd/modem.h) */
#define DMF_RATE_8K       8000
#define DMF_FRAME_8K      160            /* samples per audio frame = 20 ms */
#define DMF_FRAME_BYTES   324            /* 4-byte type + 320-byte union     */

#define DMF_TYPE_AUDIO    0u
#define DMF_TYPE_VOLUME   1u
#define DMF_TYPE_SIP_INFO 2u
#define DMF_SIP_INFO_MAX  256            /* char info[256] in the union     */

/* our side */
#define DMF_RATE_16K      16000
#define DMF_BLOCK_16K     128            /* samples per engine block = 8 ms  */

/* 40 ms closes exactly (5 blocks = 2 frames); this is generous headroom. */
#define DMF_FIFO          2048

/*
 * Slack held in the receive FIFO before delivery starts, in 16 kHz samples.
 *
 * Six blocks = 48 ms one-way, chosen by measurement rather than taste. With
 * throughput over the 8 kHz channel as the metric (16 kHz direct = 31578 bps
 * for comparison):
 *
 *     1 block  ( 8 ms)  25908 bps
 *     3 blocks (24 ms)  15766 bps
 *     6 blocks (48 ms)  31525 bps   <-- full rate
 *    12 blocks (96 ms)  31520 bps   no further gain
 *
 * Below six the FIFO still touches bottom against the 40 ms framing period and
 * the resulting dropouts cost throughput to V.42 retransmission. Above six
 * buys nothing and only adds delay. 48 ms is unremarkable for a telephone
 * network in any case.
 */
#define DMF_PREFILL       (6 * DMF_BLOCK_16K)

struct dmframe {
    struct resampler down, up;
    int16_t  tx[DMF_FIFO];  int tx_n;    /* 8 kHz, awaiting frame assembly   */
    int16_t  rx[DMF_FIFO];  int rx_n;    /* 16 kHz, awaiting the engine      */
    int  primed;
    unsigned long underruns;
};

extern int dmf_prefill;   /* 16 kHz samples; HSF_PREFILL sets it in blocks */

void dmf_init(struct dmframe *d);

/* engine -> channel */
void dmf_push_block(struct dmframe *d, const int16_t *blk16k, int n);
int  dmf_take_frame(struct dmframe *d, uint8_t *frame324);   /* 1 if produced */

/* channel -> engine */
int  dmf_push_frame(struct dmframe *d, const uint8_t *frame324); /* 1 if audio */
int  dmf_pull_block(struct dmframe *d, int16_t *blk16k, int n);  /* 0 on underrun */
int  dmf_have_block(const struct dmframe *d, int n);

/* Raw 8 kHz frame in and out, bypassing the resampler FIFO -- the probe works
 * at the channel's own rate and has no engine to feed. */
void dmf_make_audio(uint8_t *frame324, const int16_t *pcm8k, int n);
int  dmf_get_audio(const uint8_t *frame324, int16_t *pcm8k, int n);

void dmf_make_volume(uint8_t *frame324, int value);
int  dmf_frame_type(const uint8_t *frame324);

/*
 * Reassembling frames off a stream socket.
 *
 * A 324-byte frame is not guaranteed to arrive in one read, so a partial has to
 * be carried between calls. d-modem's own get_frame treats a short read as an
 * error and carries on with a half-filled buffer, which is a bug worth not
 * copying. Keep one of these per direction, per fd.
 */
struct dmf_stream {
    uint8_t part[DMF_FRAME_BYTES];
    int     n;
};

/* Non-blocking: reads whatever COMPLETE frames are available into out[],
 * returns how many, or -1 if the peer closed or the fd errored. */
int dmf_stream_read(int fd, struct dmf_stream *st,
                    uint8_t out[][DMF_FRAME_BYTES], int maxout);

/*
 * Call control, which rides the same wire as the audio.
 *
 * d-modem carries call setup in SIP_INFO frames rather than a separate
 * channel, so this is what the control fd has to speak. The leading letter is a
 * direction marker, checked separately from the command, so the command is the
 * SECOND byte:
 *
 *     modem -> d-modem   "MD<number>"   dial
 *                        "MA"           answer the pending inbound call
 *                        "MH<0|1>"      hook state; MH0 hangs up
 *     d-modem -> modem   "SR"           incoming call ringing
 *                        "SH"           remote hung up
 *
 * See docs/pjsip-backend.md. MH carrying a hook state rather than being a bare
 * command is easy to miss -- d-modem does packet++ then atoi() on the rest, and
 * acts only on a transition.
 */
void dmf_make_sipinfo(uint8_t *frame324, const char *msg);
int  dmf_get_sipinfo(const uint8_t *frame324, char *out, int outsz);

#endif
