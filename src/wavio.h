#ifndef HSFUSER_WAVIO_H
#define HSFUSER_WAVIO_H

#include <stdint.h>
#include <stdio.h>

/*
 * wavio - the recording, which is the point of a trunk call.
 *
 * A trunk call costs money and may not be repeatable, so the file it produces
 * matters more than anything computed live: every live measurement can be
 * recomputed from the recording, and nothing can be recovered that was not
 * recorded. The format is therefore fixed and deliberate.
 *
 *   16-bit PCM, 8000 Hz, TWO channels, one file.
 *   channel 0 = TX, what we handed to the socket.
 *   channel 1 = RX, what we read back.
 *
 * THE TWO CHANNELS SHARE A TIMEBASE AND ARE NOT ALIGNED TO EACH OTHER. Sample
 * n of each is the same 20 ms frame slot. The offset between them IS the
 * round-trip delay, which is one of the things being measured -- compensating
 * for it when writing would destroy the measurement. A lost frame is written as
 * the silence that was actually delivered, so the file reflects what the modem
 * would have heard rather than what was sent.
 *
 * With both signals in one file on one timebase, the echo path can be fitted as
 * a whole impulse response rather than a delay and a level, and the frequency
 * response and delay fall out of the same data. That works for ARBITRARY
 * traffic, so a recording of a real modem call is as analysable as a recording
 * of the probe's own test signals.
 */

struct wavwriter {
    FILE *f;
    unsigned long frames;      /* sample pairs written */
    unsigned long patched;     /* frames at last header patch; see wav_write */
};

/* Create a 2-channel 8 kHz 16-bit file. Returns 0 on success. */
int  wav_create(struct wavwriter *w, const char *path);

/* As wav_create, but for a stream that is not 8 kHz.  The HSF engine's line
 * stream is 16 kHz (see dmframe.c); writing it with an 8 kHz header halves
 * every frequency in the file and makes 2100 Hz ANSam read as 1050 Hz. */
int  wav_create_rate(struct wavwriter *w, const char *path, int rate);

/* Append one frame slot: `n` TX samples and `n` RX samples, interleaved. */
int  wav_write(struct wavwriter *w, const int16_t *tx, const int16_t *rx, int n);

/* Patch the RIFF sizes and close. */
int  wav_close(struct wavwriter *w);

/*
 * Read a 2-channel 16-bit file into separate buffers, up to `max` samples each.
 * Returns the sample count, or -1. Rate is returned so a mismatched file is
 * reported rather than silently mis-analysed.
 */
long wav_read(const char *path, int16_t *tx, int16_t *rx, long max, int *rate);

#endif
