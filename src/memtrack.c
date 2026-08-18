#define _GNU_SOURCE
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "memtrack.h"

/*
 * Open addressing, linear probing, power-of-two capacity. No allocation of its
 * own after init: this runs inside kmalloc, and a table that called malloc to
 * grow would recurse.
 *
 * 1<<17 slots covers the driver's live set (a few thousand blocks) at well
 * under 50% load, where linear probing is still short. If it ever fills, say so
 * and stop tracking rather than spin.
 */
#define CAP_BITS 17
#define CAP      (1u << CAP_BITS)

struct ent {
    void       *p;
    size_t      size;
    const char *what;
};

static struct ent       g_tab[CAP];
static pthread_mutex_t  g_lock = PTHREAD_MUTEX_INITIALIZER;
static int              g_on = -1;
static unsigned long    g_blocks, g_bytes, g_bad, g_full;

void memtrack_init(void)
{
    if (g_on >= 0) return;
    const char *v = getenv("HSF_MEMTRACK");
    g_on = (v && *v && *v != '0') ? 1 : 0;
    if (g_on)
        fprintf(stderr, "[memtrack] on: every free is checked against what "
                        "kmalloc returned\n");
}

int memtrack_on(void) { return g_on == 1; }

static unsigned slot(void *p)
{
    /* Fibonacci hash of the pointer; the low bits are alignment, not entropy. */
    unsigned long x = (unsigned long)p;
    return (unsigned)((x * 2654435761UL) >> (32 - CAP_BITS)) & (CAP - 1);
}

void memtrack_alloc(void *p, size_t size, const char *what)
{
    if (g_on != 1 || !p) return;
    pthread_mutex_lock(&g_lock);
    unsigned i = slot(p);
    for (unsigned n = 0; n < CAP; n++, i = (i + 1) & (CAP - 1)) {
        if (g_tab[i].p == NULL) {
            g_tab[i].p = p; g_tab[i].size = size; g_tab[i].what = what;
            g_blocks++; g_bytes += size;
            pthread_mutex_unlock(&g_lock);
            return;
        }
        if (g_tab[i].p == p) {
            /* The allocator returned a pointer it already believes is live.
             * That is a heap bug in its own right and worth saying loudly. */
            fprintf(stderr, "[memtrack] *** %s returned %p, ALREADY LIVE "
                            "(%zu bytes from %s)\n",
                    what, p, g_tab[i].size, g_tab[i].what);
            g_bad++;
            g_tab[i].size = size; g_tab[i].what = what;
            pthread_mutex_unlock(&g_lock);
            return;
        }
    }
    if (!g_full++) fprintf(stderr, "[memtrack] table full; tracking stops\n");
    pthread_mutex_unlock(&g_lock);
}

int memtrack_free(void *p, const char *what)
{
    if (g_on != 1 || !p) return 0;
    pthread_mutex_lock(&g_lock);
    unsigned i = slot(p);
    for (unsigned n = 0; n < CAP; n++, i = (i + 1) & (CAP - 1)) {
        if (g_tab[i].p == p) {
            g_blocks--; g_bytes -= g_tab[i].size;
            g_tab[i].p = NULL;         /* tombstone-free: see the note below */
            /*
             * Clearing rather than tombstoning is safe here only because a
             * probe stops at the first empty slot. Re-insert the run that
             * follows so no live entry is orphaned behind the hole.
             */
            unsigned j = (i + 1) & (CAP - 1);
            while (g_tab[j].p) {
                struct ent e = g_tab[j];
                g_tab[j].p = NULL;
                unsigned k = slot(e.p);
                while (g_tab[k].p) k = (k + 1) & (CAP - 1);
                g_tab[k] = e;
                j = (j + 1) & (CAP - 1);
            }
            pthread_mutex_unlock(&g_lock);
            return 0;
        }
        if (g_tab[i].p == NULL) break;
    }
    g_bad++;
    pthread_mutex_unlock(&g_lock);
    /*
     * THE REPORT THIS FILE EXISTS FOR. Printed at the call that commits the
     * fault, with the stub that was used -- glibc would abort later, at an
     * unrelated malloc, naming nothing useful.
     */
    fprintf(stderr, "[memtrack] *** %s(%p): NOT A POINTER WE HANDED OUT "
                    "(bad free #%lu)\n", what, p, g_bad);
    fflush(stderr);
    return -1;
}

void memtrack_stats(unsigned long *blocks, unsigned long *bytes,
                    unsigned long *bad)
{
    if (blocks) *blocks = g_blocks;
    if (bytes)  *bytes  = g_bytes;
    if (bad)    *bad    = g_bad;
}
