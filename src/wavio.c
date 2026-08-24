/*
 * wavio.c - minimal stereo WAV, written for recordings we cannot retake.
 *
 * Deliberately not a general WAV library: it writes exactly the one format
 * described in wavio.h and reads back 16-bit PCM stereo. A recording that
 * cannot be repeated is not the place for a format negotiation.
 */
#define _GNU_SOURCE
#include <stdlib.h>
#include <string.h>

#include "wavio.h"

#define WAV_RATE 8000
#define WAV_CH   2

static void put32(FILE *f, uint32_t v)
{
    fputc(v & 0xFF, f); fputc((v >> 8) & 0xFF, f);
    fputc((v >> 16) & 0xFF, f); fputc((v >> 24) & 0xFF, f);
}
static void put16(FILE *f, uint16_t v)
{
    fputc(v & 0xFF, f); fputc((v >> 8) & 0xFF, f);
}
static uint32_t get32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
static uint16_t get16(const uint8_t *p)
{
    return (uint16_t)((uint32_t)p[0] | ((uint32_t)p[1] << 8));
}

int wav_create(struct wavwriter *w, const char *path)
{
    return wav_create_rate(w, path, WAV_RATE);
}

int wav_create_rate(struct wavwriter *w, const char *path, int rate)
{
    memset(w, 0, sizeof(*w));
    w->f = fopen(path, "wb");
    if (!w->f) return -1;

    /* Sizes are patched in wav_close; write placeholders so the header is the
     * right length from the start and the data offset never moves. */
    fwrite("RIFF", 1, 4, w->f);
    put32(w->f, 0);
    fwrite("WAVEfmt ", 1, 8, w->f);
    put32(w->f, 16);                       /* PCM fmt chunk size */
    put16(w->f, 1);                        /* PCM */
    put16(w->f, WAV_CH);
    put32(w->f, rate);
    put32(w->f, rate * WAV_CH * 2);    /* byte rate */
    put16(w->f, WAV_CH * 2);               /* block align */
    put16(w->f, 16);
    fwrite("data", 1, 4, w->f);
    put32(w->f, 0);
    return ferror(w->f) ? -1 : 0;
}

static void wav_patch_sizes(struct wavwriter *w);

int wav_write(struct wavwriter *w, const int16_t *tx, const int16_t *rx, int n)
{
    int i;
    if (!w->f) return -1;
    for (i = 0; i < n; i++) {
        int16_t a = tx ? tx[i] : 0;
        int16_t b = rx ? rx[i] : 0;
        put16(w->f, (uint16_t)a);
        put16(w->f, (uint16_t)b);
    }
    w->frames += (unsigned long)n;

    /*
     * PATCH THE RIFF SIZES AS WE GO, not only at close.
     *
     * A capture is worth having only if it survives the ways a call actually
     * ends -- a `timeout`, a Ctrl-C, a crash. With the sizes written once at
     * close, any of those leaves a header claiming zero bytes and every reader
     * rejecting the file as "not a WAVE file", which is how a trunk call that
     * cannot be repeated produces nothing at all. Ask how it dies, not how it
     * finishes.
     *
     * Once a second is a fair trade: a killed capture loses at most a second,
     * and the cost is two seeks per second of audio.
     */
    if (w->frames - w->patched >= WAV_RATE) {
        long here = ftell(w->f);
        if (here >= 0) {
            wav_patch_sizes(w);
            if (fseek(w->f, here, SEEK_SET) != 0) return -1;
            w->patched = w->frames;
        }
    }
    return ferror(w->f) ? -1 : 0;
}

/* Write the two length fields the RIFF header carries. Leaves the file
 * position at the second of them; callers that continue writing must restore
 * it themselves. */
static void wav_patch_sizes(struct wavwriter *w)
{
    unsigned long bytes = w->frames * WAV_CH * 2;
    if (fseek(w->f, 4, SEEK_SET) == 0) put32(w->f, (uint32_t)(36 + bytes));
    if (fseek(w->f, 40, SEEK_SET) == 0) put32(w->f, (uint32_t)bytes);
}

int wav_close(struct wavwriter *w)
{
    if (!w->f) return -1;
    wav_patch_sizes(w);
    if (fclose(w->f) != 0) { w->f = NULL; return -1; }
    w->f = NULL;
    return 0;
}

long wav_read(const char *path, int16_t *tx, int16_t *rx, long max, int *rate)
{
    FILE *f = fopen(path, "rb");
    uint8_t hdr[12], ch[8];
    int ch_count = 0, bits = 0;
    long got = 0;

    if (!f) return -1;
    if (fread(hdr, 1, 12, f) != 12 ||
        memcmp(hdr, "RIFF", 4) || memcmp(hdr + 8, "WAVE", 4)) {
        fclose(f); return -1;
    }

    /* Walk chunks: some writers put LIST or fact before data. */
    for (;;) {
        uint32_t sz;
        if (fread(ch, 1, 8, f) != 8) break;
        sz = get32(ch + 4);
        if (!memcmp(ch, "fmt ", 4)) {
            uint8_t fmt[16];
            if (sz < 16 || fread(fmt, 1, 16, f) != 16) break;
            ch_count = get16(fmt + 2);
            if (rate) *rate = (int)get32(fmt + 4);
            bits = get16(fmt + 14);
            if (sz > 16) fseek(f, (long)(sz - 16), SEEK_CUR);
        } else if (!memcmp(ch, "data", 4)) {
            long want = (long)(sz / (uint32_t)(ch_count * (bits / 8)));
            long i;
            if (ch_count != 2 || bits != 16) break;
            if (want > max) want = max;
            for (i = 0; i < want; i++) {
                uint8_t s[4];
                if (fread(s, 1, 4, f) != 4) break;
                if (tx) tx[i] = (int16_t)get16(s);
                if (rx) rx[i] = (int16_t)get16(s + 2);
                got++;
            }
            break;
        } else {
            if (fseek(f, (long)sz + (sz & 1), SEEK_CUR) != 0) break;
        }
    }
    fclose(f);
    return got ? got : -1;
}
