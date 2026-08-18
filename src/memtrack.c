#define _GNU_SOURCE
#include <execinfo.h>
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
#define QBT 12          /* backtrace depth kept per block */
#define CAP_BITS 17
#define CAP      (1u << CAP_BITS)

struct ent {
    void       *p;
    size_t      size;
    const char *what;
    void       *bt[QBT];
    int         nbt;
};

/*
 * Quarantine. Freed blocks are held here, filled with QPAT, instead of being
 * returned to glibc -- see memtrack.h for why that is the only way to see the
 * fault we are chasing. Sized to hold a few seconds of the driver's churn; the
 * memory is bounded because eviction really frees.
 */
#define QCAP  4096
#define QPAT  0xDF

/*
 * Where it was allocated and where it was freed. The WRITE cannot be caught
 * this way -- that needs a watchpoint on an address we only learn afterwards --
 * but between them these two say which object it is, and the code that uses
 * that object is then findable by reading it.
 *
 * Raw addresses, not backtrace_symbols(): nearly every vendor symbol is local
 * after objcopy --localize-symbols, so the resolver would print the wrong
 * neighbouring name. tools/symbolise.py maps them properly.
 */
struct qent {
    void       *p;
    size_t      size;
    const char *what;
    void       *bt_alloc[QBT];
    int         nbt_alloc;
    void       *bt_free[QBT];
    int         nbt_free;
};

static struct qent      g_q[QCAP];
static unsigned         g_qhead;          /* next slot to write */
static unsigned long    g_quarantined, g_uaf;

static struct ent       g_tab[CAP];
static pthread_mutex_t  g_lock = PTHREAD_MUTEX_INITIALIZER;
static int              g_on = -1;
static unsigned long    g_blocks, g_bytes, g_bad, g_full;

void memtrack_init(void)
{
    if (g_on >= 0) return;
    const char *v = getenv("HSF_MEMTRACK");
    g_on = (v && *v && *v != '0') ? atoi(v) : 0;
    if (g_on >= 2)
        fprintf(stderr, "[memtrack] on, mode %d: every free checked, and freed "
                        "blocks quarantined and watched for writes\n", g_on);
    else if (g_on)
        fprintf(stderr, "[memtrack] on: every free is checked against what "
                        "kmalloc returned\n");
}

int memtrack_on(void) { return g_on >= 1; }

static unsigned slot(void *p)
{
    /* Fibonacci hash of the pointer; the low bits are alignment, not entropy. */
    unsigned long x = (unsigned long)p;
    return (unsigned)((x * 2654435761UL) >> (32 - CAP_BITS)) & (CAP - 1);
}

void memtrack_alloc(void *p, size_t size, const char *what)
{
    if (g_on < 1 || !p) return;
    pthread_mutex_lock(&g_lock);
    unsigned i = slot(p);
    for (unsigned n = 0; n < CAP; n++, i = (i + 1) & (CAP - 1)) {
        if (g_tab[i].p == NULL) {
            g_tab[i].p = p; g_tab[i].size = size; g_tab[i].what = what;
            g_tab[i].nbt = (g_on >= 2) ? backtrace(g_tab[i].bt, QBT) : 0;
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

/* Check one held block. Caller holds the lock. Returns 1 if it was written. */
static void print_bt(const char *label, void *const *bt, int n)
{
    fprintf(stderr, "[memtrack]   %s:", label);
    for (int i = 0; i < n; i++) fprintf(stderr, " %p", bt[i]);
    fprintf(stderr, "\n");
}

static int q_check(const struct qent *q)
{
    const unsigned char *b = (const unsigned char *)q->p;
    for (size_t i = 0; i < q->size; i++) {
        if (b[i] != QPAT) {
            fprintf(stderr, "[memtrack] *** WRITE AFTER FREE: %zu-byte block "
                            "from %s at %p, first change at +%zu (0x%02x)\n",
                    q->size, q->what, q->p, i, b[i]);
            print_bt("allocated at", q->bt_alloc, q->nbt_alloc);
            print_bt("freed at    ", q->bt_free,  q->nbt_free);
            fflush(stderr);
            return 1;
        }
    }
    return 0;
}

int memtrack_sweep(void)
{
    int bad = 0;
    if (g_on < 2) return 0;
    pthread_mutex_lock(&g_lock);
    for (unsigned i = 0; i < QCAP; i++)
        if (g_q[i].p && q_check(&g_q[i])) { bad++; g_uaf++; g_q[i].p = NULL; }
    pthread_mutex_unlock(&g_lock);
    return bad;
}

/* Hold p instead of freeing it. Returns the block to really free, or NULL. */
static void *quarantine(void *p, size_t size, const char *what)
{
    void *evict = NULL;
    struct qent *q = &g_q[g_qhead];

    if (q->p) {                      /* ring is full here; check and release */
        if (q_check(q)) g_uaf++;
        evict = q->p;
    }
    memset(p, QPAT, size);
    q->p = p; q->size = size; q->what = what;
    q->nbt_free = backtrace(q->bt_free, QBT);
    g_qhead = (g_qhead + 1) % QCAP;
    g_quarantined++;
    return evict;
}

int memtrack_free(void *p, const char *what)
{
    if (g_on < 1 || !p) return 0;
    pthread_mutex_lock(&g_lock);
    unsigned i = slot(p);
    for (unsigned n = 0; n < CAP; n++, i = (i + 1) & (CAP - 1)) {
        if (g_tab[i].p == p) {
            size_t freed_size = g_tab[i].size;
            void  *alloc_bt[QBT];
            int    alloc_nbt = g_tab[i].nbt;
            memcpy(alloc_bt, g_tab[i].bt, sizeof(alloc_bt));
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
            if (g_on >= 2 && freed_size) {
                void *evict;
                unsigned qh = g_qhead;
                evict = quarantine(p, freed_size, what);
                memcpy(g_q[qh].bt_alloc, alloc_bt, sizeof(alloc_bt));
                g_q[qh].nbt_alloc = alloc_nbt;
                pthread_mutex_unlock(&g_lock);
                if (evict) free(evict);
                return 1;          /* caller must NOT free p */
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
    if (bad)    *bad    = g_bad + g_uaf;
}
