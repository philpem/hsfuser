#ifndef HSFUSER_G711_H
#define HSFUSER_G711_H

#include <stdint.h>

#define G711_NONE 0
#define G711_ALAW 1
#define G711_ULAW 2

uint8_t g711_alaw_encode(int16_t pcm);
int16_t g711_alaw_decode(uint8_t a);
uint8_t g711_ulaw_encode(int16_t pcm);
int16_t g711_ulaw_decode(uint8_t u);

/* Encode-then-decode in place: what one pass through a line card costs. */
void g711_roundtrip(int16_t *buf, int n, int law);

/*
 * TANDEM COMPANDING: several passes in sequence, which is what a call crossing
 * operators actually meets.
 *
 * A single pass is free -- section 1 of docs/channel-results.md measured 33600
 * either way, because A-law's ~38 dB is comfortably more than V.34 needs. A
 * TRANSFORM between laws is a different thing, and the reason is that the two
 * laws do not share decision levels: A-law's 13-segment curve and mu-law's
 * 15-segment curve have different segment boundaries and different step sizes,
 * so re-encoding an A-law sample as mu-law does not land on the value it came
 * from. The error compounds instead of repeating.
 *
 * That distinction is why this exists separately from calling g711_roundtrip
 * twice with the same law -- which really is nearly free, since the second pass
 * re-quantises values already sitting on its own grid.
 *
 * `chain` is a string of passes, applied left to right: "a" A-law, "u" mu-law.
 * So "au" is the A-law/mu-law transform the bench's cross-operator trunk is
 * suspected of, and "aua" is that path out and back.
 */
void g711_transcode(int16_t *buf, int n, const char *chain);

/* Signal-to-noise ratio in dB of `test` against `ref`, for measuring the above.
 * Returns 999.0 when they are identical. */
double g711_snr_db(const int16_t *ref, const int16_t *test, int n);

#endif
