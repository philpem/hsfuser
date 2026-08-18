#ifndef HSFUSER_MEMTRACK_H
#define HSFUSER_MEMTRACK_H

#include <stddef.h>

/*
 * memtrack - say WHERE a bad free happened, instead of where glibc noticed.
 *
 * The answerer's modem child dies live with
 *
 *     malloc(): unaligned tcache chunk detected
 *
 * which is glibc's heap checker aborting at some later, innocent malloc. The
 * pointer it complains about is long gone by then and the backtrace names the
 * detector, not the culprit. That message specifically means free() was handed
 * something whose chunk header is not a chunk header -- an interior pointer, a
 * stale one, or one this process never allocated -- so recording what kmalloc
 * actually returned and checking every free against it catches the fault at the
 * exact call that commits it.
 *
 * OFF unless HSF_MEMTRACK=1. It takes a lock on every allocation, which is not
 * something to have in the audio path by default.
 *
 * Deliberately a SIDE TABLE and not a redzone header. kmalloc must return 64
 * KiB-aligned memory for requests >= 4096 -- OsMemDMAAllocate retries until the
 * low 16 bits are clear, the old ISA-DMA trick -- so anything that shifts the
 * returned pointer to make room for a header would break the very allocations
 * most worth watching.
 */

void memtrack_init(void);          /* reads HSF_MEMTRACK; safe to call twice */
int  memtrack_on(void);

/* Record an allocation. `what` names the stub, for the report. */
void memtrack_alloc(void *p, size_t size, const char *what);

/*
 * Check and forget one. Returns 0 if it was a pointer we handed out, -1 if not
 * -- and reports the details either way it matters. NULL is fine and ignored,
 * because free(NULL) is legal and the driver does it.
 */
int  memtrack_free(void *p, const char *what);

/* live blocks and bytes, for a summary line */
void memtrack_stats(unsigned long *blocks, unsigned long *bytes,
                    unsigned long *bad);

#endif
