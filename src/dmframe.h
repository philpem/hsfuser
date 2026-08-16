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

/* our side */
#define DMF_RATE_16K      16000
#define DMF_BLOCK_16K     128            /* samples per engine block = 8 ms  */

/* 40 ms closes exactly (5 blocks = 2 frames); this is generous headroom. */
#define DMF_FIFO          2048

struct dmframe {
    struct resampler down, up;
    int16_t  tx[DMF_FIFO];  int tx_n;    /* 8 kHz, awaiting frame assembly   */
    int16_t  rx[DMF_FIFO];  int rx_n;    /* 16 kHz, awaiting the engine      */
    unsigned long underruns;
};

void dmf_init(struct dmframe *d);

/* engine -> channel */
void dmf_push_block(struct dmframe *d, const int16_t *blk16k, int n);
int  dmf_take_frame(struct dmframe *d, uint8_t *frame324);   /* 1 if produced */

/* channel -> engine */
int  dmf_push_frame(struct dmframe *d, const uint8_t *frame324); /* 1 if audio */
int  dmf_pull_block(struct dmframe *d, int16_t *blk16k, int n);  /* 0 on underrun */

void dmf_make_volume(uint8_t *frame324, int value);
int  dmf_frame_type(const uint8_t *frame324);

#endif
