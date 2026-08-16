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

#endif
