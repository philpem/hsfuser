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
 * OFF unless HSF_MEMTRACK is set. It takes a lock on every allocation, which is
 * not something to have in the audio path by default.
 *
 *   HSF_MEMTRACK=1   check every free against what kmalloc returned
 *   HSF_MEMTRACK=2   the above, plus QUARANTINE
 *
 * Quarantine is what mode 1 could not see. Mode 1 ran on the live abort and
 * reported NOTHING -- every free was of a pointer we had handed out -- while
 * glibc still died with "unaligned tcache chunk". A valid free whose chunk is
 * later found corrupt means something WROTE to the block after freeing it: a
 * freed small chunk holds glibc's tcache forward pointer in its first bytes, so
 * a stray write there is exactly this abort.
 *
 * So mode 2 does not hand freed blocks back to glibc at once. It fills them
 * with a pattern, holds them, and checks the pattern still stands -- on
 * eviction, and on demand via memtrack_sweep(). glibc never touches a block we
 * have not freed, so anything that changes is the bug, caught with the block's
 * size and the stub that allocated it.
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
 * Check and forget one. NULL is fine and ignored, because free(NULL) is legal
 * and the driver does it. Returns:
 *
 *    0  a pointer we handed out; the caller should free it as usual
 *    1  QUARANTINED -- the caller must NOT free it, we are holding it
 *   -1  not a pointer we ever handed out; reported, and the caller decides
 */
int  memtrack_free(void *p, const char *what);

/*
 * Check every quarantined block's pattern now. Cheap enough to call from a
 * periodic status line, which is what makes the report land near the write
 * rather than whenever the block happens to be evicted. Returns how many were
 * found damaged. No-op below mode 2.
 */
int  memtrack_sweep(void);

/* live blocks and bytes, for a summary line */
void memtrack_stats(unsigned long *blocks, unsigned long *bytes,
                    unsigned long *bad);

#endif
