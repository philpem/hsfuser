#ifndef HSFUSER_HWLOOP_H
#define HSFUSER_HWLOOP_H

#include <stdint.h>

#define HWLOOP_MAX_INSTANCES 4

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
void hwloop_tick(void);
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
