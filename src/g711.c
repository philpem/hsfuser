/*
 * g711.c - ITU-T G.711 A-law and mu-law companding.
 *
 * This is what an exchange line card actually did to a modem signal: sample at
 * 8 ksps and quantise to 8 logarithmic bits, giving a 64 kbit/s trunk channel.
 * The whole of V.34 was designed to survive it, so modelling it is the
 * difference between "works on an ideal 8 kHz channel" and "works on a
 * telephone channel" -- and it is also exactly what a SIP leg imposes, since
 * PCMA/PCMU are the codecs a modem call has any hope of crossing.
 *
 * A-law's quantisation is logarithmic, so its signal-to-noise ratio is roughly
 * constant at about 38 dB across some 40 dB of level rather than degrading
 * with amplitude the way linear PCM does. That constant floor is what limits
 * the top V.34 rates: 33600 needs a good margin, and there is not much room
 * between 38 dB and what a dense constellation demands.
 *
 * The encode/decode pair below is the standard CCITT G.711 reference
 * (as published in the Sun public-domain g711.c). Kept literal rather than
 * cleverer: this is a reference codec and any deviation would be a bug that
 * looks like line noise.
 */
#include <math.h>

#include "g711.h"

#define SIGN_BIT   0x80
#define QUANT_MASK 0x0f
#define SEG_SHIFT  4
#define SEG_MASK   0x70

static const short seg_aend[8] =
    { 0x1F, 0x3F, 0x7F, 0xFF, 0x1FF, 0x3FF, 0x7FF, 0xFFF };
static const short seg_uend[8] =
    { 0x3F, 0x7F, 0xFF, 0x1FF, 0x3FF, 0x7FF, 0xFFF, 0x1FFF };

static int seg_search(short val, const short *table, int size)
{
    for (int i = 0; i < size; i++)
        if (val <= table[i]) return i;
    return size;
}

uint8_t g711_alaw_encode(int16_t pcm)
{
    short mask;
    int seg;
    uint8_t aval;

    pcm = pcm >> 3;                       /* 16-bit -> 13-bit */
    if (pcm >= 0) {
        mask = 0xD5;                      /* sign bit set for positive */
    } else {
        mask = 0x55;
        pcm = -pcm - 1;
    }

    seg = seg_search(pcm, seg_aend, 8);
    if (seg >= 8) return (uint8_t)(0x7F ^ mask);   /* out of range */

    aval = (uint8_t)(seg << SEG_SHIFT);
    aval |= (seg < 2) ? ((pcm >> 1) & QUANT_MASK)
                      : ((pcm >> seg) & QUANT_MASK);
    return (uint8_t)(aval ^ mask);
}

int16_t g711_alaw_decode(uint8_t a)
{
    int t, seg;

    a ^= 0x55;
    t = (a & QUANT_MASK) << 4;
    seg = ((unsigned)a & SEG_MASK) >> SEG_SHIFT;
    switch (seg) {
    case 0:  t += 8;                    break;
    case 1:  t += 0x108;                break;
    default: t += 0x108; t <<= seg - 1; break;
    }
    return (int16_t)((a & SIGN_BIT) ? t : -t);
}

#define BIAS 0x84
#define CLIP 8159

uint8_t g711_ulaw_encode(int16_t pcm)
{
    int mask, seg;
    uint8_t uval;

    pcm = pcm >> 2;                       /* 16-bit -> 14-bit */
    if (pcm < 0) { pcm = -pcm; mask = 0x7F; }
    else         {             mask = 0xFF; }
    if (pcm > CLIP) pcm = CLIP;
    pcm += (BIAS >> 2);

    seg = seg_search((short)pcm, seg_uend, 8);
    if (seg >= 8) return (uint8_t)(0x7F ^ mask);

    uval = (uint8_t)((seg << 4) | ((pcm >> (seg + 1)) & 0xF));
    return (uint8_t)(uval ^ mask);
}

int16_t g711_ulaw_decode(uint8_t u)
{
    int t;

    u = ~u;
    t = ((u & QUANT_MASK) << 3) + BIAS;
    t <<= ((unsigned)u & SEG_MASK) >> SEG_SHIFT;
    return (int16_t)((u & SIGN_BIT) ? (BIAS - t) : (t - BIAS));
}

void g711_roundtrip(int16_t *buf, int n, int law)
{
    if (law == G711_ALAW) {
        for (int i = 0; i < n; i++)
            buf[i] = g711_alaw_decode(g711_alaw_encode(buf[i]));
    } else if (law == G711_ULAW) {
        for (int i = 0; i < n; i++)
            buf[i] = g711_ulaw_decode(g711_ulaw_encode(buf[i]));
    }
}

void g711_transcode(int16_t *buf, int n, const char *chain)
{
    const char *p;

    if (!chain) return;
    for (p = chain; *p; p++) {
        switch (*p) {
        case 'a': case 'A': g711_roundtrip(buf, n, G711_ALAW); break;
        case 'u': case 'U': g711_roundtrip(buf, n, G711_ULAW); break;
        default: break;               /* ignore separators, e.g. "a-u-a" */
        }
    }
}

double g711_snr_db(const int16_t *ref, const int16_t *test, int n)
{
    double sig = 0.0, err = 0.0;
    int i;

    for (i = 0; i < n; i++) {
        double r = (double)ref[i], e = (double)test[i] - r;
        sig += r * r;
        err += e * e;
    }
    if (err <= 0.0) return 999.0;      /* bit-identical */
    if (sig <= 0.0) return -999.0;
    return 10.0 * log10(sig / err);
}
