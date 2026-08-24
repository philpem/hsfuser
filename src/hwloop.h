#ifndef HSFUSER_HWLOOP_H
#define HSFUSER_HWLOOP_H

#include <stdint.h>

#define HWLOOP_MAX_INSTANCES 4
/* Largest block the staging buffers can carry; the engine asks for 128. */
#define HWLOOP_MAX_BLOCK     1024

/*
 * Called once per tick per modem instance.
 *   idx     which modem instance
 *   tx      block of blockSamples the engine has just produced (read it)
 *   rx      block of blockSamples to fill for the engine to consume (write it)
 *   n       samples in each block
 */
typedef void (*hwloop_transport_fn)(void *ctx, int idx,
                                    const uint16_t *tx, uint16_t *rx,
                                    unsigned n);

void hwloop_set_transport(hwloop_transport_fn fn, void *ctx);

/* Ring delivery is dropped while this returns 0. Used where the engine's
 * readiness cannot be read from its context directly. */
typedef int (*hwloop_ready_fn)(void);
void hwloop_set_ring_gate(hwloop_ready_fn fn);

/*
 * hwloop_tick() = capture, exchange, deliver, per instance.
 *
 * Split them when the caller serialises engine entry with a lock. Only
 * hwloop_exchange() -- the blocking peer round trip -- may run without that
 * lock; capture and deliver touch the DMA rings and call the engine, so they
 * must hold it. See the commentary in hwloop.c.
 */
void hwloop_tick(void);
void hwloop_capture(void);
void hwloop_exchange(void);
void hwloop_deliver(void);
int  hwloop_instance_count(void);
int  hwloop_is_running(int idx);
int  hwloop_is_offhook(int idx);
void hwloop_send_ring(int idx);
void hwloop_force_offhook(int idx, int on);

extern int hwloop_trace;

/* Provided by this module in place of mod_basic2.o */
void *GetBasic2Funcs(void);
void *GetNewBasic2Funcs(void);

#endif /* HSFUSER_HWLOOP_H */
