/* Userspace implementation of the ABI exported by hsfengine-i386.O.
 *
 * The names and broad semantics follow the GPL-visible hsfmodem OS layer
 * (mod_osspec.c, osservices.c, osmemory.c and osnvm.c).  The modem blob uses
 * the generated private prefix from osuniqredef.h, so these symbols must be
 * kept private to this build mode.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "newer_abi.h"

#define P cnxthsf_7800205full_
#define CAT(a, b) CAT1(a, b)
#define CAT1(a, b) a##b
#define F(x) CAT(P, x)

typedef void *HANDLE;
typedef int INT32;
typedef void (*timer_cb)(void *);
typedef void *(*timer_alloc)(unsigned, void *);
typedef void (*timer_free)(void *, void *);

static pthread_mutex_t engine_mutex = PTHREAD_MUTEX_INITIALIZER;

void newer_engine_lock(void) { pthread_mutex_lock(&engine_mutex); }
void newer_engine_unlock(void) { pthread_mutex_unlock(&engine_mutex); }

static uint64_t now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static pthread_once_t time_once = PTHREAD_ONCE_INIT;
static uint64_t time_epoch_ms;
static void init_time_epoch(void) { time_epoch_ms = now_ms(); }

static pthread_mutex_t sample_clock_lock = PTHREAD_MUTEX_INITIALIZER;
static uint64_t sample_clock_ms;
static int sample_timer_clock(void)
{
    const char *v = getenv("HSF_TIMER_CLOCK");
    return v && !strcmp(v, "sample");
}

void newer_time_advance(UINT32 samples)
{
    if (!sample_timer_clock()) return;
    pthread_mutex_lock(&sample_clock_lock);
    sample_clock_ms += (uint64_t)samples * 1000 / 16000;
    pthread_mutex_unlock(&sample_clock_lock);
}

void *F(OsAllocate)(UINT32 n) { return calloc(1, n); }
void F(OsFree)(void *p) { free(p); }

INT32 F(OsAtomicAdd)(INT32 n, INT32 *p) { return __sync_add_and_fetch(p, n); }
INT32 F(OsAtomicIncrement)(INT32 *p) { return __sync_add_and_fetch(p, 1); }
INT32 F(OsAtomicDecrement)(INT32 *p) { return __sync_sub_and_fetch(p, 1); }
BOOL F(OsAtomicCompareAndSwapEx)(void *oldp, void *newp, void **addr, int size)
{
    uintptr_t oldv = (uintptr_t)oldp, newv = (uintptr_t)newp;
    switch (size) {
    case 1: return __sync_bool_compare_and_swap((uint8_t *)addr,
                                                 (uint8_t)oldv, (uint8_t)newv);
    case 2: return __sync_bool_compare_and_swap((uint16_t *)addr,
                                                 (uint16_t)oldv, (uint16_t)newv);
    case 4: return __sync_bool_compare_and_swap((uint32_t *)addr,
                                                 (uint32_t)oldv, (uint32_t)newv);
    case 8: return __sync_bool_compare_and_swap((uint64_t *)addr,
                                                 (uint64_t)oldv, (uint64_t)newv);
    default: return 1; /* matches the GPL fallback for an unknown size */
    }
}

typedef struct { pthread_mutex_t m; } mutex_t;
HANDLE F(OsCriticalSectionCreate)(void)
{
    mutex_t *m = calloc(1, sizeof(*m));
    if (m) pthread_mutex_init(&m->m, NULL);
    return m;
}
void F(OsCriticalSectionDestroy)(HANDLE h)
{
    mutex_t *m = h; if (!m) return; pthread_mutex_destroy(&m->m); free(m);
}
void F(OsCriticalSectionAcquire)(HANDLE h) { if (h) pthread_mutex_lock(&((mutex_t *)h)->m); }
void F(OsCriticalSectionRelease)(HANDLE h) { if (h) pthread_mutex_unlock(&((mutex_t *)h)->m); }
HANDLE F(OsLockCreate)(void) { return F(OsCriticalSectionCreate)(); }
void F(OsLockDestroy)(HANDLE h) { F(OsCriticalSectionDestroy)(h); }
void F(OsLockLock)(HANDLE h) { F(OsCriticalSectionAcquire)(h); }
void F(OsLockUnlock)(HANDLE h) { F(OsCriticalSectionRelease)(h); }
BOOL F(OsLockTry)(HANDLE h) { return h && pthread_mutex_trylock(&((mutex_t *)h)->m) == 0; }
BOOL F(OsLockTryUnlock)(HANDLE h) { if (!h) return 0; pthread_mutex_unlock(&((mutex_t *)h)->m); return 1; }

void F(OsSleep)(UINT32 ms) { usleep((useconds_t)ms * 1000); }
UINT32 F(OsGetSystemTime)(void)
{
    if (sample_timer_clock()) {
        pthread_mutex_lock(&sample_clock_lock);
        uint64_t ms = sample_clock_ms;
        pthread_mutex_unlock(&sample_clock_lock);
        return (UINT32)ms;
    }
    pthread_once(&time_once, init_time_epoch);
    return (UINT32)(now_ms() - time_epoch_ms);
}
HANDLE F(OsGetCurrentThread)(void) { return (HANDLE)(uintptr_t)pthread_self(); }
/* GPL OsGetProcessorFreq returns the CPU rate in MHz (cpu_khz / 1000). */
UINT32 F(OsGetProcessorFreq)(void) { return 3000; }
void *F(OsMemSet)(void *d, int c, size_t n) { return memset(d, c, n); }
void *F(OsMemCpy)(void *d, void *s, size_t n) { return memcpy(d, s, n); }
void *F(OsMemMove)(void *d, void *s, size_t n) { return memmove(d, s, n); }
int F(OsStrCmp)(char *a, char *b) { return strcmp(a, b); }
char *F(OsStrCpy)(char *d, char *s) { return strcpy(d, s); }
UINT32 F(OsStrLen)(char *s) { return (UINT32)strlen(s); }
char *F(OsStrnCpy)(char *d, char *s, size_t n) { return strncpy(d, s, n); }
int F(OsToupper)(int c) { return c >= 'a' && c <= 'z' ? c - 'a' + 'A' : c; }
int F(OsIsDigit)(int c) { return c >= '0' && c <= '9'; }
int F(OsSprintf)(char *d, char *fmt, ...)
{
    va_list ap; va_start(ap, fmt); int r = vsprintf(d, fmt, ap); va_end(ap); return r;
}
int F(OsFloatPrefix)(void) { return 0; }
BOOL F(OsFloatSuffix)(int id) { (void)id; return 1; }

void F(OsDebugPrintf)(const char *fmt, ...)
{
    va_list ap; va_start(ap, fmt); fputs("[hsf-new] ", stderr); vfprintf(stderr, fmt, ap); va_end(ap);
}
void F(OsErrorPrintf)(const char *fmt, ...)
{
    va_list ap; va_start(ap, fmt); fputs("[hsf-new:error] ", stderr); vfprintf(stderr, fmt, ap); va_end(ap);
}
void F(OsDebugBreakpoint)(const char *s) { fprintf(stderr, "[hsf-new:break] %s\n", s ? s : ""); }

int F(OsMemDMAAllocate)(UINT32 pages, uint16_t **phys, HANDLE *handle,
                        uint16_t **buffer)
{
    void *p = NULL;
    size_t n = (size_t)pages * 4096;
    if (!pages || posix_memalign(&p, 65536, n) != 0) return 0;
    memset(p, 0, n);
    if (phys) *phys = (uint16_t *)(uintptr_t)p;
    if (handle) *handle = p;
    if (buffer) *buffer = p;
    return 1;
}
int F(OsMemDMAFree)(HANDLE h, UINT32 pages)
{ (void)pages; free(h); return 1; }

HANDLE F(OsDiagMgrOpen)(void *sys, void *handler, void *ref)
{ (void)sys; (void)handler; (void)ref; return NULL; }
int F(OsDiagMgrClose)(HANDLE h) { (void)h; return 0; }
int F(OsDiagMgrNotify)(HANDLE h, int code, void *data, UINT32 size)
{ (void)h; (void)code; (void)data; (void)size; return 0; }

typedef struct timer {
    pthread_t thread;
    pthread_mutex_t lock;
    pthread_cond_t wake;
    UINT32 delay;
    timer_cb cb;
    void *ref;
    int stop;
    int armed;
    int immediate;
    uint64_t due_ms;
    unsigned long callbacks;
} timer_t_new;

static void *timer_main(void *arg)
{
    timer_t_new *t = arg;
    pthread_mutex_lock(&t->lock);
    while (!t->stop) {
        if (!t->armed) {
            pthread_cond_wait(&t->wake, &t->lock);
            continue;
        }
        if (!t->immediate && sample_timer_clock()) {
            /* Diagnostic/sample-clock mode deliberately does not use the
             * host-clock deadline. Polling only controls callback latency;
             * eligibility is determined by sample_clock_ms. */
            pthread_mutex_unlock(&t->lock);
            usleep(1000);
            pthread_mutex_lock(&t->lock);
            pthread_mutex_lock(&sample_clock_lock);
            int due = sample_clock_ms >= t->due_ms;
            pthread_mutex_unlock(&sample_clock_lock);
            if (t->stop || !t->armed) continue;
            if (due) t->immediate = 1;
            continue;
        }
        if (!t->immediate) {
            struct timespec deadline;
            clock_gettime(CLOCK_MONOTONIC, &deadline);
            deadline.tv_sec += t->delay / 1000;
            deadline.tv_nsec += (long)(t->delay % 1000) * 1000000L;
            if (deadline.tv_nsec >= 1000000000L) {
                deadline.tv_sec++;
                deadline.tv_nsec -= 1000000000L;
            }
            int rc = pthread_cond_timedwait(&t->wake, &t->lock, &deadline);
            if (rc != ETIMEDOUT) continue;
            t->immediate = 1;
            continue;
        }
        t->immediate = 0;
        if (!t->cb) continue;
        pthread_mutex_unlock(&t->lock);
        {
            t->callbacks++;
            if (getenv("HSF_TRACE") && t->callbacks <= 3)
                fprintf(stderr, "[hsf-new:timer] callback %lu delay=%u\n",
                        t->callbacks, t->delay);
            newer_engine_lock();
            t->cb(t->ref);
            newer_engine_unlock();
            /* GPL TimerThreadFunction always arms the normal interval after
             * the callback returns.  An OsImmediateTimeOut request made by
             * that callback must not cause recursive timer re-entry. */
            pthread_mutex_lock(&t->lock);
            t->immediate = 0;
            if (sample_timer_clock()) {
                pthread_mutex_lock(&sample_clock_lock);
                t->due_ms = sample_clock_ms + t->delay;
                pthread_mutex_unlock(&sample_clock_lock);
            }
            pthread_mutex_unlock(&t->lock);
        }
        pthread_mutex_lock(&t->lock);
    }
    pthread_mutex_unlock(&t->lock);
    return NULL;
}
HANDLE F(OsCreatePeriodicTimer)(UINT32 delay, timer_cb cb, timer_alloc a,
                                timer_free f, void *ref, HANDLE *thread)
{
    (void)a; (void)f;
    timer_t_new *t = calloc(1, sizeof(*t));
    if (!t) return NULL;
    pthread_mutex_init(&t->lock, NULL);
    pthread_condattr_t ca;
    pthread_condattr_init(&ca);
    pthread_condattr_setclock(&ca, CLOCK_MONOTONIC);
    pthread_cond_init(&t->wake, &ca);
    pthread_condattr_destroy(&ca);
    t->delay = delay; t->cb = cb; t->ref = ref;
    /* GPL OsCreatePeriodicTimer queues the first expiry immediately. */
    t->armed = delay != 0;
    t->immediate = t->armed;
    if (sample_timer_clock()) {
        pthread_mutex_lock(&sample_clock_lock);
        t->due_ms = sample_clock_ms + delay;
        pthread_mutex_unlock(&sample_clock_lock);
    }
    if (getenv("HSF_TRACE"))
        fprintf(stderr, "[hsf-new:timer] create delay=%u cb=%p ref=%p\n",
                delay, (void *)cb, ref);
    if (pthread_create(&t->thread, NULL, timer_main, t) != 0) {
        pthread_cond_destroy(&t->wake);
        pthread_mutex_destroy(&t->lock);
        free(t);
        return NULL;
    }
    if (thread) *thread = (HANDLE)(uintptr_t)t->thread;
    return t;
}
void F(OsDestroyPeriodicTimer)(HANDLE h)
{
    timer_t_new *t = h;
    if (!t) return;
    pthread_mutex_lock(&t->lock);
    t->stop = 1;
    pthread_cond_signal(&t->wake);
    pthread_mutex_unlock(&t->lock);
    pthread_join(t->thread, NULL);
    pthread_cond_destroy(&t->wake);
    pthread_mutex_destroy(&t->lock);
    free(t);
}
BOOL F(OsSetPeriodicTimer)(HANDLE h, UINT32 delay)
{
    timer_t_new *t = h;
    if (!t) return 0;
    pthread_mutex_lock(&t->lock);
    if (delay == t->delay) {
        pthread_mutex_unlock(&t->lock);
        return delay != 0;
    }
    t->delay = delay;
    t->armed = delay != 0;
    t->immediate = 0;
    if (sample_timer_clock()) {
        pthread_mutex_lock(&sample_clock_lock);
        t->due_ms = sample_clock_ms + delay;
        pthread_mutex_unlock(&sample_clock_lock);
    }
    pthread_cond_signal(&t->wake);
    pthread_mutex_unlock(&t->lock);
    return delay != 0;
}
void F(OsImmediateTimeOut)(HANDLE h)
{
    timer_t_new *t = h;
    if (!t) return;
    pthread_mutex_lock(&t->lock);
    t->armed = 1;
    t->immediate = 1;
    if (sample_timer_clock()) {
        pthread_mutex_lock(&sample_clock_lock);
        t->due_ms = sample_clock_ms;
        pthread_mutex_unlock(&sample_clock_lock);
    }
    if (getenv("HSF_TRACE"))
        fprintf(stderr, "[hsf-new:timer] immediate ref=%p callbacks=%lu\n",
                t->ref, t->callbacks);
    pthread_cond_signal(&t->wake);
    pthread_mutex_unlock(&t->lock);
}

/* NVM is deliberately conservative during bring-up: the engine has compiled
 * defaults for most controls.  The handle is the configured device node and
 * reads return a zeroed value with the requested size.  This makes missing
 * optional country items visible without inventing a second NVM wire format.
 */
HANDLE F(NVM_Open)(uintptr_t devnode) { return (HANDLE)devnode; }
int F(NVM_Close)(HANDLE h) { (void)h; return 0; }
int F(NVM_Read)(HANDLE h, int code, void *buf, uintptr_t size_arg)
{
    (void)h; (void)code;
    UINT32 size = size_arg < 0x10000 ? (UINT32)size_arg : *(UINT32 *)size_arg;
    if (!buf) return -1;
    if (getenv("HSF_TRACE"))
        fprintf(stderr, "[hsf-new:nvm] read code=%d size=%u\n", code, size);
    memset(buf, 0, size);
    /* GPL comtypes.h: COM_STATUS_VALUE_NOT_FOUND is 11.  Returning success
     * for synthetic zero-filled records makes the engine treat every option
     * as explicitly disabled; a missing NVM record must select its compiled
     * default instead. */
    return code == 328 ? COM_STATUS_SUCCESS : COM_STATUS_VALUE_NOT_FOUND;
}
int F(NVM_Write)(HANDLE h, int code, void *buf, UINT32 *size)
{ (void)h; (void)code; (void)buf; (void)size; return 0; }

HANDLE F(DcpCreate)(HANDLE h) { (void)h; return NULL; }
void F(DcpDestroy)(HANDLE h) { (void)h; }
void F(DcpSetVolume)(HANDLE h, int v) { (void)h; (void)v; }
void F(DcpCallback)(HANDLE h, void *p, UINT32 n) { (void)h; (void)p; (void)n; }
