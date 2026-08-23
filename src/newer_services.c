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

/*
 * How entry into the engine is serialised. HSF_ENGINE_MODEL picks one of three
 * models; the differences between them are the whole of this investigation.
 *
 * What the vendor driver actually does. The sample path is a real hard
 * interrupt handler -- ../hsfmodem/modules/osresour.c hooks it with request_irq
 * -- and the periodic worker runs in process context on a single kernel thread.
 * So the sample callback PREEMPTS the worker. The engine is written for that,
 * and OsCriticalSectionAcquire does local_irq_save: while the worker is inside
 * one of its own critical sections, the interrupt is DEFERRED and the sample
 * callback does not start at all.
 *
 * That last point is the one a userspace port cannot inherit for free. On real
 * hardware the interrupt side is excluded from the worker's critical sections
 * without acquiring anything; here it is just another thread.
 *
 *   HSF_ENGINE_MODEL=global (default)
 *       One mutex held across every entry into the engine, including the whole
 *       of the worker's callback and the whole of the sample tick -- and the
 *       sample tick blocks on the peer socket for nearly the entire block
 *       period. The worker is left only the gap between one unlock and the
 *       next, and measures about 2 callbacks a second against a nominal 50.
 *
 *   HSF_ENGINE_MODEL=isr
 *       No global mutex at all; the blob's own primitives are the only
 *       exclusion. Faithful to how the blob is written, but not to how it is
 *       protected: the sample tick runs straight through a critical section the
 *       worker is holding. Measured result is a SIGSEGV inside the engine on
 *       the sample path, reproducibly around block 840.
 *
 *   HSF_ENGINE_MODEL=irqlock
 *       The global mutex models the interrupt-disable flag rather than the
 *       engine. It is recursive, and it is held by exactly the things that
 *       hold off the interrupt on real hardware:
 *         - the sample tick, for the tick only     (the ISR running)
 *         - OsCriticalSectionAcquire/Release       (local_irq_save/restore)
 *       It is NOT held across the worker's callback outside the worker's own
 *       critical sections, and NOT across the blocking peer round trip -- which
 *       is why this model also needs hwloop's capture/exchange/deliver split.
 *       OsLock* stays a per-object recursive mutex: in GPL it is a sleeping
 *       semaphore that asserts it is never called from interrupt context.
 */
enum engine_model { ENGINE_GLOBAL, ENGINE_ISR, ENGINE_IRQLOCK };

static enum engine_model engine_model_v;
static pthread_mutex_t engine_mutex;
static pthread_once_t engine_model_once = PTHREAD_ONCE_INIT;

static void engine_model_init(void)
{
    const char *v = getenv("HSF_ENGINE_MODEL");
    pthread_mutexattr_t attr;

    if (v && !strcmp(v, "isr")) engine_model_v = ENGINE_ISR;
    else if (v && !strcmp(v, "irqlock")) engine_model_v = ENGINE_IRQLOCK;
    else engine_model_v = ENGINE_GLOBAL;

    pthread_mutexattr_init(&attr);
    /* An interrupt-disable flag nests; a big engine lock did not have to. */
    if (engine_model_v == ENGINE_IRQLOCK)
        pthread_mutexattr_settype(&attr, PTHREAD_MUTEX_RECURSIVE);
    pthread_mutex_init(&engine_mutex, &attr);
    pthread_mutexattr_destroy(&attr);
}

static enum engine_model engine_model(void)
{
    pthread_once(&engine_model_once, engine_model_init);
    return engine_model_v;
}

/* Held by the sample tick and, under irqlock, by the engine's own critical
 * sections. Not held by the worker's callback except through those. */
void newer_engine_lock(void)
{
    if (engine_model() != ENGINE_ISR) pthread_mutex_lock(&engine_mutex);
}
void newer_engine_unlock(void)
{
    if (engine_model() != ENGINE_ISR) pthread_mutex_unlock(&engine_mutex);
}

/* The worker's callback is wrapped in the engine lock only under the global
 * model. Under isr and irqlock the worker runs concurrently with the sample
 * tick, which is what the vendor driver does. */
static int worker_takes_engine_lock(void)
{
    return engine_model() == ENGINE_GLOBAL;
}

/* Whether the caller must split the tick so the blocking peer round trip
 * happens with no lock held. Only the global model can get away without it. */
int newer_engine_split_tick(void)
{
    return engine_model() != ENGINE_GLOBAL;
}

static uint64_t now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static uint64_t now_us(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000 + ts.tv_nsec / 1000;
}

/* Traces from both modem children land in one log, so every line has to say
 * which child produced it.  newer_mode.c sets HSF_ROLE before anything here
 * runs. */
static const char *role_tag(void)
{
    const char *r = getenv("HSF_ROLE");
    return r ? r : "?";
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

/*
 * Both GPL lock families are recursive: OsCriticalSectionAcquire keeps an
 * owner_cpu and a nestcnt and increments it when the current owner acquires
 * again, OsLockLock does the same keyed on `current`, and OsLockTry returns
 * TRUE -- not FALSE -- when the caller already owns the lock. A default pthread
 * mutex has none of that: a nested acquire deadlocks and a nested trylock
 * reports failure.
 *
 * Correcting that on its own regressed the integration test (branch
 * wip/recursive-oslocks, 0 passes in 6), because under the global model these
 * locks are almost never contended -- the global mutex has already serialised
 * everything -- so all the change does is flip the OsLockTry answer and send
 * the blob down a path the harness does not support. Under the isr model they
 * ARE the exclusion, and the GPL semantics are required rather than optional.
 */
static HANDLE mutex_create(void)
{
    mutex_t *m = calloc(1, sizeof(*m));
    pthread_mutexattr_t attr;

    if (!m) return NULL;
    pthread_mutexattr_init(&attr);
    if (engine_model() != ENGINE_GLOBAL)
        pthread_mutexattr_settype(&attr, PTHREAD_MUTEX_RECURSIVE);
    pthread_mutex_init(&m->m, &attr);
    pthread_mutexattr_destroy(&attr);
    return m;
}

/*
 * A critical section is local_irq_save plus a spinlock. On a uniprocessor --
 * which is what one blob instance in one process amounts to -- the spinlock is
 * bookkeeping and the interrupt-disable is the actual exclusion, so under
 * irqlock the engine lock is what an acquire has to take.
 */
HANDLE F(OsCriticalSectionCreate)(void)
{
    return mutex_create();
}
void F(OsCriticalSectionDestroy)(HANDLE h)
{
    mutex_t *m = h; if (!m) return; pthread_mutex_destroy(&m->m); free(m);
}
void F(OsCriticalSectionAcquire)(HANDLE h)
{
    if (engine_model() == ENGINE_IRQLOCK) pthread_mutex_lock(&engine_mutex);
    if (h) pthread_mutex_lock(&((mutex_t *)h)->m);
}
void F(OsCriticalSectionRelease)(HANDLE h)
{
    if (h) pthread_mutex_unlock(&((mutex_t *)h)->m);
    if (engine_model() == ENGINE_IRQLOCK) pthread_mutex_unlock(&engine_mutex);
}
HANDLE F(OsLockCreate)(void) { return mutex_create(); }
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
    /* Callback latency: from the moment the callback became runnable to the
     * moment it actually starts.  That gap is the timer thread's wait for the
     * scheduler plus its wait for the engine lock, and it is the only
     * run-to-run variable in an otherwise deterministic exchange. */
    uint64_t eligible_us;
    uint64_t sched_sum_us, sched_max_us;
    uint64_t lock_sum_us, lock_max_us;
    unsigned long lat_n, lat_over;
} timer_t_new;

/*
 * HSF_TIMERLAT=<ms>: report callback latency, logging any callback that starts
 * <ms> or more after it became runnable, plus a rolling summary.
 *
 * The blob uses this timer as its work queue: OsImmediateTimeOut is the engine
 * posting work, and the callback is the worker draining it.  The nominal
 * interval is around a second, so the interesting number is not the period but
 * how long a posted item waits.  That wait is split in two, because the two
 * halves have different causes and different fixes:
 *
 *   sched  runnable -> timer thread scheduled and about to take the engine lock
 *   lock   that point -> engine lock acquired (i.e. blocked behind whoever
 *          else is inside the engine)
 */
#define LAT_REPORT 16
static int lat_threshold_us(void)
{
    const char *v = getenv("HSF_TIMERLAT");
    if (!v) return 0;
    int ms = atoi(v);
    return (ms > 0 ? ms : 5) * 1000;
}

/* Mark a timer runnable, remembering when.  Repeated requests before the
 * callback runs keep the FIRST timestamp: the question being measured is how
 * long the engine waited, not how often it asked. */
static void mark_eligible(timer_t_new *t)
{
    if (!t->immediate) t->eligible_us = now_us();
    t->immediate = 1;
}

static void lat_account(timer_t_new *t, uint64_t eligible_us,
                        uint64_t scheduled_us, uint64_t locked_us,
                        int threshold_us)
{
    uint64_t sched = scheduled_us - eligible_us;
    uint64_t lock  = locked_us - scheduled_us;

    t->lat_n++;
    t->sched_sum_us += sched;
    t->lock_sum_us  += lock;
    if (sched > t->sched_max_us) t->sched_max_us = sched;
    if (lock  > t->lock_max_us)  t->lock_max_us  = lock;
    if (sched + lock >= (uint64_t)threshold_us) {
        t->lat_over++;
        fprintf(stderr,
                "[hsf-new:timerlate] role=%s ref=%p cb=%lu "
                "sched=%.2fms lock=%.2fms\n",
                role_tag(), t->ref, t->callbacks,
                sched / 1000.0, lock / 1000.0);
    }
    if (t->lat_n % LAT_REPORT == 0) {
        fprintf(stderr,
                "[hsf-new:timerlat] role=%s ref=%p delay=%u cb=%lu n=%lu "
                "sched_mean=%.2fms sched_max=%.2fms "
                "lock_mean=%.2fms lock_max=%.2fms late=%lu\n",
                role_tag(), t->ref, t->delay, t->callbacks, t->lat_n,
                (double)t->sched_sum_us / t->lat_n / 1000.0,
                (double)t->sched_max_us / 1000.0,
                (double)t->lock_sum_us / t->lat_n / 1000.0,
                (double)t->lock_max_us / 1000.0, t->lat_over);
        t->sched_sum_us = t->sched_max_us = 0;
        t->lock_sum_us = t->lock_max_us = 0;
        t->lat_n = 0;
        t->lat_over = 0;
    }
}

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
            if (due) mark_eligible(t);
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
            mark_eligible(t);
            continue;
        }
        uint64_t eligible_us = t->eligible_us;
        t->immediate = 0;
        if (!t->cb) continue;
        pthread_mutex_unlock(&t->lock);
        {
            int threshold_us = lat_threshold_us();
            uint64_t scheduled_us = threshold_us ? now_us() : 0;
            t->callbacks++;
            if (getenv("HSF_TRACE") && t->callbacks <= 3)
                fprintf(stderr, "[hsf-new:timer] role=%s callback %lu delay=%u\n",
                        role_tag(), t->callbacks, t->delay);
            int wrap = worker_takes_engine_lock();
            if (wrap) newer_engine_lock();
            if (threshold_us)
                lat_account(t, eligible_us, scheduled_us, now_us(),
                            threshold_us);
            t->cb(t->ref);
            if (wrap) newer_engine_unlock();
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
    if (t->armed) mark_eligible(t);
    if (sample_timer_clock()) {
        pthread_mutex_lock(&sample_clock_lock);
        t->due_ms = sample_clock_ms + delay;
        pthread_mutex_unlock(&sample_clock_lock);
    }
    if (getenv("HSF_TRACE"))
        fprintf(stderr, "[hsf-new:timer] role=%s create delay=%u cb=%p ref=%p\n",
                role_tag(), delay, (void *)cb, ref);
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
        return 1;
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
    mark_eligible(t);
    if (sample_timer_clock()) {
        pthread_mutex_lock(&sample_clock_lock);
        t->due_ms = sample_clock_ms;
        pthread_mutex_unlock(&sample_clock_lock);
    }
    if (getenv("HSF_TRACE"))
        fprintf(stderr, "[hsf-new:timer] role=%s immediate ref=%p callbacks=%lu\n",
                role_tag(), t->ref, t->callbacks);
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
