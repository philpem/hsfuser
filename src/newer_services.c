/* Userspace implementation of the ABI exported by hsfengine-i386-oem.O.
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
#include <fcntl.h>
#include <unistd.h>

#include "newer_abi.h"

#define F(x) HSF_ENGINE_SYMBOL(x)

typedef void *HANDLE;
typedef int INT32;
typedef void (*timer_cb)(void *);
typedef void *(*timer_alloc)(unsigned, void *);
typedef void (*timer_free)(void *, void *);

static pthread_mutex_t engine_mutex = PTHREAD_MUTEX_INITIALIZER;
static pthread_once_t service_options_once = PTHREAD_ONCE_INIT;
static int trace_locks;
static int use_sample_clock;

/* Both options are fixed for the process. The audio pump and timer worker
 * can reach the service entry points concurrently on their first use. */
static void read_service_options(void)
{
    const char *clock = getenv("HSF_TIMER_CLOCK");
    use_sample_clock = clock && !strcmp(clock, "sample");
    trace_locks = getenv("HSF_LOCKTRACE") != NULL;
}

/*
 * HSF_LOCKTRACE logs every engine-lock transition with the calling thread, so
 * a stall can be attributed without a debugger (ptrace_scope blocks attaching
 * to these children).  "want" immediately before a blocking acquire is the
 * useful line: the last "want" with no matching "hold" names the waiter, and
 * the last unmatched "hold" names the holder.
 */
static const char *role_tag(void);
static void lock_trace(const char *ev)
{
    pthread_once(&service_options_once, read_service_options);
    if (!trace_locks) return;
    fprintf(stderr, "[hsf-new:lock] role=%s tid=%lu %s\n",
            role_tag(), (unsigned long)pthread_self(), ev);
}
void newer_engine_lock(void)
{
    lock_trace("want");
    pthread_mutex_lock(&engine_mutex);
    lock_trace("hold");
}

/*
 * Try to take the engine lock, giving up after ms milliseconds.
 *
 * The audio pump must not be hostage to the engine lock. On real hardware the
 * codec keeps clocking samples in and out no matter what the driver's worker
 * is doing; here, with the engine clock driven by the audio, a worker callback
 * that blocks inside the engine while holding this lock stops time itself --
 * the audio thread cannot get in to advance the clock, so the callback waits
 * for a clock only the thread it is blocking can turn. Timing out lets the
 * pump keep running and time keep passing, which is the condition the callback
 * is waiting for.
 */
int newer_engine_lock_timeout(unsigned ms)
{
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    ts.tv_nsec += (long)(ms % 1000) * 1000000L;
    ts.tv_sec  += ms / 1000 + ts.tv_nsec / 1000000000L;
    ts.tv_nsec %= 1000000000L;
    lock_trace("want-t");
    if (pthread_mutex_timedlock(&engine_mutex, &ts) != 0) {
        lock_trace("miss");
        return 0;
    }
    lock_trace("hold");
    return 1;
}
void newer_engine_unlock(void)
{
    lock_trace("drop");
    pthread_mutex_unlock(&engine_mutex);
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

/*
 * The vendor driver's timer is a Linux kernel timer at HZ=100, so every expiry
 * lands on a 10 ms jiffy boundary and every interval the blob asks for is first
 * rounded to whole jiffies. Reproducing that is the difference between giving
 * the blob the rate it requests and giving it something near the rate it
 * requests at arbitrary phase.
 *
 *   osservices.c:
 *     MSECS_TO_TICKS(m):  t = m/10; if ((!t && m) || (m%10) >= 5) t++;
 *     TimeOutHandler:     if TASK_QUEUED is already set the expiry is DROPPED,
 *                         not stacked -- a slow callback loses ticks rather
 *                         than accumulating a backlog.
 *     TimerThreadFunction: runs the callback, clears TASK_QUEUED, then rearms
 *                         mod_timer(jiffies + MSECS_TO_TICKS(mSec)).
 *     OsImmediateTimeOut:  mod_timer(Timer, jiffies) -- which REPLACES the
 *                         pending expiry rather than adding to it.
 */
#define HSF_HZ    100
#define JIFFY_MS  (1000 / HSF_HZ)

static long msecs_to_ticks(UINT32 msecs)
{
    long ticks = msecs / JIFFY_MS;
    if ((!ticks && msecs) || (msecs % JIFFY_MS) >= (JIFFY_MS / 2)) ticks++;
    return ticks;
}

static pthread_once_t time_once = PTHREAD_ONCE_INIT;
static uint64_t time_epoch_ms;
static void init_time_epoch(void) { time_epoch_ms = now_ms(); }

/*
 * The engine's clock, driven by the audio rather than by the host.
 *
 * Phil's framing: every time a block of N samples is passed along, increment a
 * monotonic timer.  That is what real hardware does -- the codec interrupt is
 * the clock, so the engine's timers and its sample counters advance in
 * lockstep and no ratio between them can drift.  It matters here because the
 * V.34 E_DET deadline is counted in SYMBOLS while the give-up timer that beats
 * it by 8 symbols runs on the host clock; with one clock the race cannot exist.
 *
 * Two properties are required of the counter, and the mutex version had
 * neither:
 *
 *  - It must be LOCK-FREE.  A mutex here is taken on the engine's timer thread
 *    and on the audio thread, so it couples the two, and the timer thread
 *    could be made to wait on whoever holds it.  Time itself must never block.
 *  - It must be advanced from OUTSIDE the engine lock, by whoever moved the
 *    audio.  If time can only advance while the engine lock is free, an engine
 *    call that waits for time while holding that lock can never be satisfied.
 *
 * Sub-millisecond remainders are carried rather than truncated: at 128 samples
 * per 16 kHz block each tick is exactly 8 ms, but nothing here should depend on
 * the block size dividing evenly.
 */
static uint64_t sample_clock_ms;        /* whole ms, published to the engine  */
static uint64_t sample_clock_frac;      /* carried remainder, in samples      */
static int sample_timer_clock(void)
{
    pthread_once(&service_options_once, read_service_options);
    return use_sample_clock;
}

void newer_time_advance(UINT32 samples)
{
    if (!sample_timer_clock()) return;
    /*
     * Single writer (the audio path), many readers, so a release store is
     * enough to publish and no lock is needed.  The fractional carry is
     * writer-private.
     */
    uint64_t total = sample_clock_frac + (uint64_t)samples * 1000;
    sample_clock_frac = total % 16000;
    __atomic_store_n(&sample_clock_ms,
                     __atomic_load_n(&sample_clock_ms, __ATOMIC_RELAXED)
                         + total / 16000,
                     __ATOMIC_RELEASE);
}

static uint64_t sample_clock_now(void)
{
    return __atomic_load_n(&sample_clock_ms, __ATOMIC_ACQUIRE);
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
    /* Recursive, as the vendor's are: its OsLockLock/OsLockTry count nested
     * acquires by the owning task, and OsCriticalSectionAcquire by the owning
     * CPU.  The engine relies on it -- a timer callback re-enters a lock it
     * already holds -- and a default mutex deadlocks the thread there, with
     * the engine lock held. */
    mutex_t *m = calloc(1, sizeof(*m));
    if (!m) return NULL;

    pthread_mutexattr_t attr;
    int rc = pthread_mutexattr_init(&attr);
    if (!rc) {
        rc = pthread_mutexattr_settype(&attr, PTHREAD_MUTEX_RECURSIVE);
        if (!rc) rc = pthread_mutex_init(&m->m, &attr);
        pthread_mutexattr_destroy(&attr);
    }
    if (rc) {
        fprintf(stderr, "newer engine: create recursive critical section: %s\n",
                strerror(rc));
        free(m);
        return NULL;
    }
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
    if (sample_timer_clock()) return (UINT32)sample_clock_now();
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
/*
 * The V.34 state machines announce themselves through here.  GotoState
 * (hsfengine4717_) stores the state index at this+0xa14 and then TAIL-CALLS
 * OsStrnCpy(this+0xa18, "<StateName>", 50) -- so every Phase 2/3 transition
 * passes its destination state name through this function.  HSF_STATE_TRACE=1
 * turns that into a complete runtime trace of the datapump state machine,
 * which is otherwise invisible from outside the blob.
 */
extern const unsigned char *newer_tx_obj;
extern const unsigned char *newer_rx_obj;
const unsigned char *newer_rx_obj;
char *F(OsStrnCpy)(char *d, char *s, size_t n)
{
    /*
     * NOT gated on HSF_STATE_TRACE.  It used to be, and that silently made the
     * trace flag decide whether the transmit gain was set at all -- which is
     * the real reason the call appeared to need tracing to connect.  It was
     * never the cost of the fprintf.  The trace now controls only the trace.
     */
    if (n == 50 && s && *s) {
        static unsigned long seq;
        /*
         * GotoState passes d = this+0xa18, so the CTxV34 base is d-0xa18 and
         * the transmit gain the TX state driver applies to every emitted
         * sample (hsfengine4699_: fmul [esi+0x2e34]) can be read directly --
         * no debugger, and without needing to find the object any other way.
         * +0x2e4c is the role flag (1 = originate).
         */
        /*
         * d - 0xa18 is only a CTxV34 base when the name came from the
         * sample-rate state machine (hsfengine4717_).  CRxV34::GotoState
         * passes d = this+0x5d60, so applying the same offset to an RX-state
         * name reads unrelated memory -- every gain/role column on an RX line
         * was meaningless.  Validate with the role flag before trusting it.
         */
        const unsigned char *base = (const unsigned char *)d - 0xa18;
        float gain = 0.0f; unsigned long role = 0;
        memcpy(&gain, base + 0x2e34, sizeof gain);
        memcpy(&role, base + 0x2e4c, sizeof role);
        /*
         * The gain/role heuristic that used to live here classified *every*
         * name as TX -- reading base+0x2e34 through an RX-derived pointer
         * lands on memory that happens to satisfy both tests, so the RX branch
         * never ran and newer_rx_obj stayed NULL.
         *
         * The state name itself is the reliable discriminator, and it costs
         * nothing: CTxV34 names are CamelCase (Tx_Info0, CallB, AnsA,
         * TxSyncCount) while CRxV34 names are all upper case with underscores
         * (ANS_BDETECT1, CALL_ADETECT1, ANS_WAIT1).  So "contains a lower-case
         * letter" separates them exactly.
         */
        /* HSF_NAMELOG: print every state name as it arrives, interleaved
         * with the [hsf-new:rxsym] lines, so an unnamed symbol-machine index
         * can be identified by the name logged next to its transition. */
        if (getenv("HSF_NAMELOG"))
            fprintf(stderr, "[hsf-new:name] role=%s %s\n", role_tag(), s);
        int has_lower = 0;
        for (const char *q = s; *q; q++)
            if (*q >= 'a' && *q <= 'z') { has_lower = 1; break; }
        int is_tx = has_lower;
        (void)role; (void)gain;
        if (is_tx) newer_tx_obj = base;
        else {
            /*
             * Not a CTxV34 name, so it came from CRxV34::GotoState
             * (hsfengine4434_), which passes d = this+0x5d60 with the live RX
             * state index at this+0x5d58.  The RECEIVER is what actually
             * matters: the originator's TX reaches data mode but its RX never
             * does, and the CONNECT gate needs both.
             */
            newer_rx_obj = (const unsigned char *)d - 0x5d60;
        }
        /* CGentone at +0x2e04: acc +0x0, inc +0x4, table +0x10, amp +0x14. */
        float amp = 0.0f; unsigned int inc = 0;
        memcpy(&inc, base + 0x2e04 + 0x04, sizeof inc);
        memcpy(&amp, base + 0x2e04 + 0x14, sizeof amp);
        double f = (double)inc / 4294967296.0 * 16000.0;
        /*
         * HSF_TXGAIN_SCALE multiplies the transmit gain in place.  Diagnostic:
         * the design puts Tone B at amp*gain = 5181.1*3.1623 = 16384 (half
         * scale), yet the observed corruption deconvolves to a pre-filter
         * +/-32768.  If a factor of two is the mechanism, scaling the gain by
         * 0.5 should remove the overflow entirely.
         */
        {
            /*
             * HSF_TXGAIN sets the gain to an ABSOLUTE value.  An earlier
             * version multiplied it, which compounded across transitions and
             * made the results uninterpretable -- do not reintroduce that.
             */
            /*
             * HSF_TONE_AMP sets the active gentone's amplitude field
             * (CGentone+0x14, i.e. CTxV34+0x2e18), which GenToneReal provably
             * multiplies by.  If the emitted tone tracks this, the path is
             * live and its total gain can be measured end to end.
             */
            const char *ta = getenv("HSF_TONE_AMP");
            if (ta && *ta && amp != 0.0f) {
                float na = (float)atof(ta);
                memcpy((unsigned char *)base + 0x2e04 + 0x14, &na, sizeof na);
                amp = na;
            }
            /*
             * Default 1.0, overridable with HSF_TXGAIN (HSF_TXGAIN=0 leaves the
             * engine's shipped value alone).
             *
             * Measured over 0.31623..2.5, everything from 0.31623 to 1.8 gives
             * an identical outcome -- same 7 retrains, same 8-symbol E_DET
             * shortfall, same CONNECT 33600 -- and nothing clips at any of
             * them.  Within that plateau the only thing that differs is how far
             * the V.34 path sits below the untouched DTMF and V.8 stages, so
             * pick the end of it that matches the rest of the transmit path:
             * 1.0 is -9.3 dB against DTMF where 0.31623 is -19.2 dB.
             *
             * This is still a write to an engine field from outside, and so
             * still a diagnostic rather than a fix -- the level ought to come
             * from whatever the engine consults at construction.  It is a less
             * distorted starting point for finding that.
             */
            const char *sc = getenv("HSF_TXGAIN");
            float want = (sc && *sc) ? (float)atof(sc) : 1.0f;
            if (want != 0.0f && gain != 0.0f && gain != want) {
                float back = 0.0f;
                memcpy((unsigned char *)base + 0x2e34, &want, sizeof want);
                memcpy(&back, base + 0x2e34, sizeof back);
                if (getenv("HSF_STATE_TRACE"))
                    fprintf(stderr, "[hsf-new:gain] role=%s wrote %.4f readback "
                            "%.4f (was %.4f)\n", role_tag(), (double)want,
                            (double)back, (double)gain);
                gain = back;
            }
        }
        /* Timestamp in SAMPLE time so states can be lined up against the
         * captured audio, which is the only way to see what is on the wire
         * during a given state. */
        static struct timespec t0;
        struct timespec tn;
        clock_gettime(CLOCK_MONOTONIC, &tn);
        if (t0.tv_sec == 0) t0 = tn;
        double tsec = (double)(tn.tv_sec - t0.tv_sec)
                    + (double)(tn.tv_nsec - t0.tv_nsec) / 1e9;
        if (getenv("HSF_STATE_TRACE"))
            fprintf(stderr, "[hsf-new:state] t=%8.3fs role=%s #%lu %-20s "
                    "txgain=%.4f tone=%.1fHz amp=%.1f roleflag=%lu\n",
                    tsec, role_tag(), ++seq, s, (double)gain, f, (double)amp, role);
    }
    return strncpy(d, s, n);
}
int F(OsToupper)(int c) { return c >= 'a' && c <= 'z' ? c - 'a' + 'A' : c; }
int F(OsIsDigit)(int c) { return c >= '0' && c <= '9'; }
int F(OsSprintf)(char *d, char *fmt, ...)
{
    va_list ap; va_start(ap, fmt); int r = vsprintf(d, fmt, ap); va_end(ap); return r;
}
/*
 * The engine brackets its entire per-tick datapump with these two calls, and
 * GPL osfloat.c does real work in them: fxsave, then fninit to reset the x87
 * stack, control word and precision/rounding fields, and load_mxcsr(0x1f80);
 * fxrstor on the way out.  Ours normalised nothing, so the blob's DSP ran in
 * whatever FPU state the C library and our own code happened to leave behind.
 *
 * Userspace does not need to save the context the way a kernel driver does --
 * nothing else runs on this thread between the two calls -- but the blob is
 * entitled to the *normalised* state the real driver guarantees, so reset the
 * x87 and MXCSR on entry and restore on exit.
 */
static __thread unsigned char float_state[512] __attribute__((aligned(16)));
static __thread int float_saved;

int F(OsFloatPrefix)(void)
{
#if defined(__i386__) || defined(__x86_64__)
    unsigned int mxcsr = 0x1f80;
    __asm__ __volatile__("fxsave %0" : "=m"(float_state));
    __asm__ __volatile__("fninit");
    __asm__ __volatile__("ldmxcsr %0" : : "m"(mxcsr));
    float_saved = 1;
#endif
    return 0;
}
BOOL F(OsFloatSuffix)(int id)
{
    (void)id;
#if defined(__i386__) || defined(__x86_64__)
    if (float_saved) {
        __asm__ __volatile__("fxrstor %0" : : "m"(float_state));
        float_saved = 0;
    }
#endif
    return 1;
}

/*
 * The invisible half of the training path.  Only two of the blob's four state
 * setters copy the state NAME through OsStrnCpy; the symbol-rate machine
 * (hsfengine4718_) discards it, so Tx_S / Tx_SBar / Tx_PP / Tx_Trn_Phase3 /
 * Tx_J / Tx_Trn_Phase4 / Tx_MP / Tx_E / Tx_Data never appear in the trace.
 * Both machines DO maintain the live state index at CTxV34+0xa14, so polling
 * that recovers the whole sequence.
 */
const unsigned char *newer_tx_obj;

/* Call state from CSDIAG_MODEM_STATE. The engine lock protects the state
 * update in OsDiagMgrNotify and the audio pump's reads. */
enum {
    DIAG_STATE_INITIALIZING = 0,
    DIAG_STATE_IDLE = 1,
    DIAG_STATE_TRAINING = 9,
};
static int diag_state = -1;

/*
 * SHARED TIME BASE (diagnostic, read-only).
 *
 * Every t= in this file is seconds since a function-static origin that is
 * initialised on first use, and the two modems are separate PROCESSES, so
 * each has its own copy of each origin.  Comparing an originator t= with an
 * answerer t= -- or even a [hsf-new:rxsym] t= with a [hsf-new:txstate] t=
 * inside one process -- subtracts two different zeroes and is meaningless.
 *
 * The block counter IS common: the parent exchange reads one 128-sample block
 * from each child and then writes one to each, so it is a barrier and "block
 * N" is the same instant on both sides to within one 8 ms block.  The child
 * loop publishes its counter here and the [hsf-new:blk] lines below carry it,
 * leaving every existing trace line untouched.
 */
unsigned long newer_block_no;

enum {
    TX_STATE_OFFSET = 0xa14,       /* CTxV34 state field in the OEM blob */
    TX_S = 0x20,
    TX_TRN_PHASE3 = 0x25,
    TX_WAIT_FOR_RES_ECHO = 0x26,
    TX_DATA = 0x2d,
};

static const char *tx_state_name(unsigned idx)
{
    switch (idx) {
    case 0x19: return "TxReTrainWait75ms"; case TX_S: return "Tx_S";
    case 0x21: return "Tx_SBar";           case 0x22: return "Tx_PreMD";
    case 0x23: return "Tx_MD";             case 0x24: return "Tx_PP";
    case TX_TRN_PHASE3: return "Tx_Trn_Phase3";
    case TX_WAIT_FOR_RES_ECHO: return "Tx_WaitForResEchoCalc";
    case 0x27: return "Tx_J";              case 0x28: return "Tx_Jtag";
    case 0x29: return "Tx_Trn_Phase4";     case 0x2a: return "Tx_MP";
    case 0x2b: return "Tx_E";              case 0x2c: return "Tx_B1";
    case TX_DATA: return "Tx_Data";        case 0x2e: return "TxDown";
    default:   return NULL;
    }
}

/* Read the same transmit state as the trace. The caller holds the engine
 * lock while the datapump may change state or replace the transmit object. */
static unsigned newer_tx_state(void)
{
    unsigned idx = 0;
    if (!newer_tx_obj) return 0;
    memcpy(&idx, newer_tx_obj + TX_STATE_OFFSET, sizeof idx);
    return idx;
}

int newer_in_data_mode(void)
{
    return newer_tx_state() == TX_DATA;
}

/* The OEM transmit states from S through WaitForResEchoCalc form a contiguous
 * range. Include the modulation delay (MD) and probing (PP) states so the
 * return path can be measured before the engine uses its own echo estimate.
 * The filter also checks receive energy before adapting. */
int newer_in_v34_echo_training(void)
{
    /* The transmit object belongs to the datapump for the active call.
     * Sample its private state only while the engine reports training. */
    if (diag_state != DIAG_STATE_TRAINING)
        return 0;

    unsigned state = newer_tx_state();
    return state >= TX_S && state <= TX_WAIT_FOR_RES_ECHO;
}

/*
 * Probe whether [p, p+len) is readable without risking SIGSEGV.
 *
 * An earlier CRxV34Sym pointer was derived by guesswork and dereferencing it
 * killed the modem child mid-call.  The base is derived properly now, but the
 * field is written by the engine at run time and is NULL before the receiver
 * is constructed and again after it is torn down, so the poll can still race a
 * free.  write(2) to /dev/null validates the whole range in the kernel and
 * reports EFAULT rather than faulting the process.
 */
static int hsf_readable(const void *p, size_t len)
{
    static int devnull = -2;
    /*
     * Cache the last accepted range.  The probe is a syscall, and the polls
     * that use it run once per 128-sample block per line; doing two or three
     * syscalls per block measurably perturbs the engine, which is timing
     * sensitive enough that it changed connect outcomes.  The engine keeps
     * these objects at stable addresses for the life of a call, so a hit on
     * the cached range is as good as a fresh probe -- and the cache is dropped
     * as soon as the pointer moves, which is exactly when teardown happens.
     */
    enum { SLOTS = 4 };
    static const unsigned char *ok_base[SLOTS];
    static size_t ok_len[SLOTS];
    static int next_slot;
    const unsigned char *q = p;
    for (int i = 0; i < SLOTS; i++)
        if (ok_base[i] && q >= ok_base[i] && q + len <= ok_base[i] + ok_len[i])
            return 1;
    if (devnull == -2) devnull = open("/dev/null", O_WRONLY | O_CLOEXEC);
    if (devnull < 0) return 0;
    ssize_t n = write(devnull, p, len);
    if (n != (ssize_t)len) {
        /* Drop any cached range that overlaps: the object has gone away. */
        for (int i = 0; i < SLOTS; i++)
            if (ok_base[i] && q < ok_base[i] + ok_len[i] && q + len > ok_base[i])
                { ok_base[i] = NULL; ok_len[i] = 0; }
        return 0;
    }
    ok_base[next_slot] = q; ok_len[next_slot] = len;
    next_slot = (next_slot + 1) % SLOTS;
    return 1;
}

void newer_state_poll(void)
{
    static unsigned lastrx = 0xffffffff;
    if (newer_rx_obj && getenv("HSF_STATE_TRACE")) {
        unsigned ridx = 0;
        memcpy(&ridx, newer_rx_obj + 0x5d58, sizeof ridx);
        if (ridx != lastrx) {
            lastrx = ridx;
            fprintf(stderr, "[hsf-new:rxstate] role=%s rxidx=0x%02x\n",
                    role_tag(), ridx);
        }
    }
    /*
     * NOTE: an attempt to reach the CRxV34Sym data receiver by treating
     * CTxV34+0x2e00 as a CMsg pointer mated to CRxV34Sym+0x388c is WRONG --
     * it read index 0 and dereferencing it killed the modem child mid-call
     * (run ended at block 1911 of 12000).  Do not reintroduce without
     * establishing the real relationship first.
     */
    /*
     * The DATA receiver, reached SAFELY this time.
     *
     * hsfengine4421_ (.text+0x89300) allocates the CRxV34Sym (0x47e8 bytes)
     * and stores it at CRxV34+0x2cc on both the success path (.text+0x89383)
     * and the failure path, and the destructor clears the same field
     * (.text+0x893c0).  So CRxV34Sym = *(CRxV34 + 0x2cc), and CRxV34 itself is
     * d - 0x5d60 from an RX state name.  This is derived, not guessed -- an
     * earlier guess (CTxV34+0x2e00 - 0x388c) killed the modem child.
     *
     * The symbol-machine state index is at CRxV34Sym+0x38c0.  Reaching 24
     * E_DET and then 26 DATA is what raises modem event 1001 RX_STARTED_DATA,
     * which the CONNECT gate needs and the originator never produces.
     */
    /*
     * Gated OFF by default.  This poll costs a pointer chase and a write(2)
     * probe per block per line, and the engine's behaviour is known to depend
     * on worker timing at that granularity -- enabling it unconditionally
     * changed connect outcomes.  Diagnostics must not be able to alter the
     * thing they measure, so it is opt-in via HSF_RXSYM=1.
     */
    static unsigned lastsym = 0xffffffff;
    if (newer_rx_obj && getenv("HSF_RXSYM") && atoi(getenv("HSF_RXSYM"))) {
        const unsigned char *sym = NULL;
        if (!hsf_readable(newer_rx_obj + 0x2cc, sizeof sym)) return;
        memcpy(&sym, newer_rx_obj + 0x2cc, sizeof sym);
        if (sym && ((uintptr_t)sym & 3) == 0 && (uintptr_t)sym > 0x10000 &&
            hsf_readable(sym, 0x45e0)) {
            unsigned sidx = 0;
            memcpy(&sidx, sym + 0x38c0, sizeof sidx);
            /*
             * Read-only view of the CMsg the E_DET handler polls
             * (CRxV34Sym+0x3898): +0x04 count, +0x08 flags[].  This answers
             * whether event 14 ever ARRIVES on the originator, which decides
             * between "the raiser never runs" and "something consumed it
             * first" -- two faults with nothing in common as fixes.
             *
             * NEVER call hsfengine4031_ to check: that ReadEvent is
             * DESTRUCTIVE and would consume the event the engine is waiting
             * for.  Reading the memory is passive; calling the accessor is
             * interference.
             */
            if (getenv("HSF_MBOX")) {
                const unsigned char *mb = sym + 0x3898;
                {
                    /* The assumed CMsg layout (+0x04 count) never moved on
                     * either side, so dump the block raw and let the data show
                     * where the events live. */
                    /* The E_DET handler (hsfengine5286_) leaves state 24
                     * only on event 14, or when the counter at CRxV34Sym+0x4
                     * passes the deadline at +0x45d8.  Both are plain fields:
                     * read them and see which side ever has a reachable
                     * deadline. */
                    unsigned ctr = 0, dl = 0;
                    {
                        memcpy(&ctr, sym + 0x4, sizeof ctr);
                        memcpy(&dl, sym + 0x45d8, sizeof dl);
                        static unsigned lastdl[2] = { ~0u, ~0u };
                        int di = (role_tag()[0] == 'o');
                        if (dl != lastdl[di] || sidx == 24) {
                            lastdl[di] = dl;
                            fprintf(stderr,
                                    "[hsf-new:edet] role=%s st=%2u counter=%u deadline=%u %s\n",
                                    role_tag(), sidx, ctr, dl,
                                    dl ? (ctr > dl ? "PASSED" : "pending") : "UNSET");
                        }
                    }
                    unsigned w[16];
                    memcpy(w, mb, sizeof w);
                    static unsigned last[2][16];
                    static int seen[2];
                    int ri = (role_tag()[0] == 'o');
                    if (!seen[ri] || memcmp(w, last[ri], sizeof w)) {
                        seen[ri] = 1;
                        memcpy(last[ri], w, sizeof w);
                        char buf[16 * 9 + 1]; int n = 0;
                        for (int k = 0; k < 16; k++)
                            n += snprintf(buf + n, sizeof buf - n, "%08x ", w[k]);
                        fprintf(stderr, "[hsf-new:mbox] role=%s st=%2u %s\n",
                                role_tag(), sidx, buf);
                    }
                }
            }
            if (sidx < 32 && sidx != lastsym) {
                static const char *nm[32] = {
                    [2]="SDET_FIRST",[3]="SDET_PHASE4",[4]="S_FIRST",
                    [8]="SSBARDET_FIRST",[14]="MD",[15]="PP",[16]="FIRST_TRN",
                    [17]="JDET",[21]="SECOND_TRN",[24]="E_DET",[26]="DATA",
                    [28]="IDLE" };
                lastsym = sidx;
                /* Timestamped so RX transitions can be lined up against the
                 * peer's TX states, which is the only way to ask what the far
                 * end was sending when this receiver moved. */
                static struct timespec r0;
                struct timespec rn;
                clock_gettime(CLOCK_MONOTONIC, &rn);
                if (r0.tv_sec == 0) r0 = rn;
                double rsec = (double)(rn.tv_sec - r0.tv_sec)
                            + (double)(rn.tv_nsec - r0.tv_nsec) / 1e9;
                fprintf(stderr, "[hsf-new:rxsym] t=%8.3fs role=%s idx=%2u %s\n",
                        rsec, role_tag(), sidx,
                        (sidx < 32 && nm[sidx]) ? nm[sidx] : "?");
                /* Same transition on the shared block clock. */
                fprintf(stderr, "[hsf-new:blk] blk=%6lu role=%s rxsym=%2u %s\n",
                        newer_block_no, role_tag(), sidx,
                        (sidx < 32 && nm[sidx]) ? nm[sidx] : "?");
            }
        }
    }
    static unsigned last = 0xffffffff;
    if (!newer_tx_obj || !getenv("HSF_STATE_TRACE")) return;
    unsigned idx = newer_tx_state();
    unsigned cnt = 0, lim = 0, cont = 0;
    if (idx == last) return;
    last = idx;
    memcpy(&cnt,  newer_tx_obj + 0xa50, sizeof cnt);
    memcpy(&lim,  newer_tx_obj + 0x2d88, sizeof lim);
    memcpy(&cont, newer_tx_obj + 0xa4c, sizeof cont);
    const char *nm = tx_state_name(idx);
    static struct timespec t0, tprev;
    struct timespec tn;
    clock_gettime(CLOCK_MONOTONIC, &tn);
    if (t0.tv_sec == 0) { t0 = tn; tprev = tn; }
    double tsec = (tn.tv_sec - t0.tv_sec) + (tn.tv_nsec - t0.tv_nsec) / 1e9;
    double dwell = (tn.tv_sec - tprev.tv_sec) + (tn.tv_nsec - tprev.tv_nsec) / 1e9;
    tprev = tn;
    fprintf(stderr, "[hsf-new:txstate] t=%8.3f dwell=%7.3f role=%s idx=0x%02x %-22s "
            "cnt=%u lim=%u cont=0x%02x\n", tsec, dwell, role_tag(), idx,
            nm ? nm : "(sample-rate state)", cnt, lim, cont);
    /* Same transition on the shared block clock. */
    fprintf(stderr, "[hsf-new:blk] blk=%6lu role=%s tx=0x%02x %-22s "
            "cnt=%u lim=%u\n", newer_block_no, role_tag(), idx,
            nm ? nm : "(sample-rate state)", cnt, lim);
}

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
    /*
     * The argument is a page ORDER, not a page count.  GPL osmemory.c calls
     * __get_dma_pages(gfp, nPages), whose second argument is an order, so the
     * real allocation is 4096 << n -- which is what our own legacy path does
     * (kstubs.c, `size_t sz = 4096UL << order`).  Treating it as a count gave
     * 4096 bytes where the driver and the legacy adapter both hand over 8192.
     * The engine currently asks for order 1 and uses only 0x800 samples, so
     * this was a lost safety margin rather than a live overflow.
     */
    size_t n = (size_t)4096 << pages;
    if (posix_memalign(&p, 65536, n) != 0) return 0;
    memset(p, 0, n);
    if (phys) *phys = (uint16_t *)(uintptr_t)p;
    if (handle) *handle = p;
    if (buffer) *buffer = p;
    return 1;
}
int F(OsMemDMAFree)(HANDLE h, UINT32 pages)
{ (void)pages; free(h); return 1; }

/*
 * The engine's own diagnostics channel.
 *
 * osdiag.h:  HANDLE OsDiagMgrOpen(PSYSTEM_INSTANCES_T, PI_DIAG_MGR_T);
 *            COM_STATUS OsDiagMgrNotify(HANDLE, CNXT_DIAG_CODES, UINT32 dwData);
 *            COM_STATUS OsDiagMgrClose(HANDLE);
 *
 * Note dwData is a VALUE, not a pointer and length -- the previous stub had the
 * arity wrong as well as returning NULL, and the GPL implementation rejects
 * every notification on a NULL handle. So the engine has been reporting its
 * state all along and nothing was listening.
 *
 * That is the only view into the blob's state machine there is: CSDIAG_MODEM_STATE
 * carries CNXT_DIAG_MODEM_STATE subcodes -- DIAG_DIALING, DIAG_V8,
 * DIAG_TRAINING, DIAG_PHYS_LAYER_CONNECT and the rest -- and other codes carry
 * the V.8 CM/JM octets, the V.34 INFO bitmap, SNR and round-trip delay.
 *
 * HSF_DIAG=1 opens the channel and logs it. It is off by default because
 * returning a live handle makes the engine do work it currently skips.
 */
#include "newer_diagnames.h"

static const char *diag_code_name(unsigned code)
{
    for (unsigned i = 0; i < sizeof(diag_code_names)/sizeof(diag_code_names[0]); i++)
        if (diag_code_names[i].v == code) return diag_code_names[i].name;
    return NULL;
}

static int diag_enabled(void)
{
    const char *v = getenv("HSF_DIAG");
    return v && atoi(v);
}

#define CSDIAG_MODEM_STATE_CODE      41
#define CSDIAG_CALL_SETUP_RES_CODE   43
#define CSDIAG_TERMINATION_CAUSE_CODE 45

static const char *diag_lookup(const diag_name_t *tab, unsigned n, unsigned v)
{
    for (unsigned i = 0; i < n; i++) if (tab[i].v == v) return tab[i].name;
    return v == 0 ? "None" : "?";
}
#define DIAG_LOOKUP(tab, v) diag_lookup((tab), sizeof(tab)/sizeof((tab)[0]), (v))
static char diag_token;   /* a stable non-NULL handle */

/*
 * The engine hands us its diagnostics interface so the OS side can drive the
 * diag block -- diagmgr_ex.h I_DIAG_MGR_TAG, whose first member is
 * UINT32 GetInterfaceVersion(void). That call takes no arguments and cannot
 * misuse a wrong layout, so it is the safe way to find out whether the vendored
 * header describes this build before anything else is called through it.
 */
static void *diag_iface;
static void *diag_sys;
static void *diag_block;

/*
 * Driving the engine's diagnostics interface.
 *
 * NOT by calling its Create: that re-enters OsDiagMgrOpen, because
 * OsDiagMgrOpen IS the callback the engine makes while constructing its diag
 * block. Doing so recursed 149531 times before the run was killed.
 *
 * The GPL driver shows the real contract (osdiag.c):
 *     pDiagMgrInterface->Monitor  (pSys->hDiagMgr, code, buf, &size)
 *     pDiagMgrInterface->Configure(pSys->hDiagMgr, code, buf,  size)
 * The block handle is a FIELD of the system-instances structure the engine
 * hands us, not something the OS side creates.
 *
 * SYSTEM_INSTANCES_TAG (osdiag.h) is a run of interface/handle pairs, so with
 * USE_MEM_MGR and diag support enabled hDiagMgr lands at word 16 and its
 * interface pointer pftDiagMgr at word 15. Word 15 must therefore equal the
 * interface we were passed, which is a cheap way to prove the offset before
 * dereferencing anything.
 */
#define SYS_PFT_DIAGMGR 15
#define SYS_H_DIAGMGR   16

void newer_diag_setup(void)
{
    void **sys = diag_sys;
    void **tab = diag_iface;
    void *h;
    const char *tr = getenv("HSF_DIAG_TRACE");

    if (!sys || !tab || !tr || !*tr) return;
    /*
     * The vendored header's SYSTEM_INSTANCES_TAG is guarded by several #ifs
     * (USE_MEM_MGR, NO_DIAGMGR_SUPPORT, ...) so its field offsets need not match
     * this build -- and measured, they do not. Locate pftDiagMgr by looking for
     * the interface pointer we were just handed, which cannot be mistaken for
     * anything else, and take hDiagMgr from the word after it. That is the
     * pairing the whole structure is built from.
     */
    {
        int idx = -1;
        for (int k = 0; k < 64; k++)
            if (sys[k] == diag_iface) { idx = k; break; }
        if (idx < 0) {
            fprintf(stderr, "[hsf-new:diag] iface %p not found in pSys -- "
                    "not touching hDiagMgr\n", diag_iface);
            return;
        }
        fprintf(stderr, "[hsf-new:diag] role=%s pftDiagMgr at pSys[%d]\n",
                role_tag(), idx);
        h = sys[idx + 1];
    }
    fprintf(stderr, "[hsf-new:diag] role=%s layout confirmed, hDiagMgr=%p\n",
            role_tag(), h);
    if (!h) return;
    diag_block = h;
    {
        int (*configure)(void *, unsigned, void *, UINT32) =
            (int (*)(void *, unsigned, void *, UINT32))(void *)tab[6];
        int (*monitor)(void *, unsigned, void *, UINT32 *) =
            (int (*)(void *, unsigned, void *, UINT32 *))(void *)tab[5];
        UINT32 mask = (UINT32)strtoul(tr, NULL, 0), val = 0, sz = sizeof(val);

        int (*control)(void *, unsigned, void *, UINT32) =
            (int (*)(void *, unsigned, void *, UINT32))(void *)tab[7];
        (void)configure;
        /*
         * CSDIAG_CTRL_CODE_TRACE_MASK is index 42 of CNXT_DIAG_CTRL_CODES and
         * belongs to Control(), not Configure(). Passing the CNXT_DIAG_CODES
         * value 0x6002 to Configure returned COM_STATUS_FAIL, which is what a
         * valid entry point given a code from the wrong enum looks like.
         */
        if (control)
            fprintf(stderr, "[hsf-new:diag] role=%s Control(TRACE_MASK=0x%x)"
                    " -> %d\n", role_tag(), mask,
                    control(h, 42, &mask, sizeof(mask)));
        if (monitor)
            fprintf(stderr, "[hsf-new:diag] role=%s Monitor(MODEM_STATE) -> %d,"
                    " val=%u\n", role_tag(), monitor(h, 41, &val, &sz), val);
    }
}

/*
 * Readiness, from the engine's own diagnostics rather than its internals.
 *
 * The legacy path can test the 2000 blob's ring-detector pointer directly
 * because that layout is known. The newer engine's is not, so readiness is
 * taken from CSDIAG_MODEM_STATE instead: the engine reports DIAG_INITIALIZING
 * while it is still coming up and DIAG_IDLE once it is ready to be rung. That
 * is a documented external code, not a guessed offset.
 *
 * The channel is opened whether or not HSF_DIAG is set, because the state is
 * now load-bearing rather than merely interesting; HSF_DIAG only controls
 * logging. Measured four ways earlier, opening it changes no outcome.
 */
int newer_modem_ready(void)
{
    return diag_state >= 0 && diag_state != DIAG_STATE_INITIALIZING;
}

HANDLE F(OsDiagMgrOpen)(void *sys, void *iface)
{
    diag_iface = iface;
    diag_sys = sys;
    if (diag_enabled())
        fprintf(stderr, "[hsf-new:diag] role=%s channel open, iface=%p sys=%p\n",
                role_tag(), iface, sys);
    if (iface && diag_enabled()) {
        UINT32 (**tab)(void) = (UINT32 (**)(void))iface;
        if (tab[0]) {
            UINT32 ver = tab[0]();
            fprintf(stderr, "[hsf-new:diag] role=%s diag interface version %u "
                    "(0x%x)\n", role_tag(), ver, ver);
            /*
             * HSF_DIAG_TRACE=<mask> drives the interface the way the vendor's
             * own diag tool does: Create a block, then Configure
             * CSDIAG_CODE_TRACE_MASK (0x6002) on it. The engine then reports
             * through OsDiagMgrNotify, which is the only way to see inside a
             * phase it enters and produces nothing in.
             *
             *   diagmgr_ex.h:
             *     +0x04 HDIAGMGR   Create(pSys)
             *     +0x18 COM_STATUS Configure(h, CfgCode, pIn, dwSize)
             *
             * Separate from HSF_DIAG because it calls INTO the blob through a
             * layout taken from a vendored header, where HSF_DIAG only answers
             * calls coming out.
             */
        }
    }
    return &diag_token;
}
int F(OsDiagMgrClose)(HANDLE h) { (void)h; return COM_STATUS_SUCCESS; }
int F(OsDiagMgrNotify)(HANDLE h, UINT32 code, UINT32 data)
{
    const char *name;

    if (!h) return 6;   /* COM_STATUS_INVALID_HANDLE */
    name = diag_code_name(code);
    if (code == CSDIAG_MODEM_STATE_CODE) {
        diag_state = (int)data;
        /* The next call's state callback supplies its own transmit object. */
        if (diag_state == DIAG_STATE_INITIALIZING || diag_state == DIAG_STATE_IDLE)
            newer_tx_obj = NULL;
    }
    if (!diag_enabled()) return COM_STATUS_SUCCESS;
    if (code == CSDIAG_MODEM_STATE_CODE
        && data < sizeof(diag_modem_states)/sizeof(diag_modem_states[0]))
        fprintf(stderr, "[hsf-new:diag] role=%s STATE %s\n",
                role_tag(), diag_modem_states[data]);
    else if (code == CSDIAG_CALL_SETUP_RES_CODE)
        fprintf(stderr, "[hsf-new:diag] role=%s CALL_SETUP_RES %s(%u)\n",
                role_tag(), DIAG_LOOKUP(diag_setup_res, data), data);
    else if (code == CSDIAG_TERMINATION_CAUSE_CODE)
        fprintf(stderr, "[hsf-new:diag] role=%s TERMINATION %s(0x%x)\n",
                role_tag(), DIAG_LOOKUP(diag_term_cause, data), data);
    else
        fprintf(stderr, "[hsf-new:diag] role=%s %s(%u) = %u (0x%x)\n",
                role_tag(), name ? name : "code", code, data, data);
    return COM_STATUS_SUCCESS;
}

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
    uint64_t expires;                    /* in jiffies, like Timer.expires   */
    int      queued;                     /* TASK_QUEUED                      */
    int      deleted;                    /* TASK_DELETE                      */
    uint64_t eligible_us;
    uint64_t last_cb_us;                 /* when the last callback finished  */
    uint64_t dur_sum_us, dur_max_us;     /* how long callbacks take          */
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

/*
 * HSF_WORKER_MIN_MS: enforce a minimum interval between worker callbacks.
 *
 * The adapter only completes a call while this worker is starved -- see
 * docs/timing-investigation.md -- but every measurement of that so far has been
 * binary: either the engine lock is held across the blocking peer round trip
 * and the worker gets roughly 2 callbacks a second, or it is not and the worker
 * gets its nominal 50. Which of those the call actually depends on, and whether
 * there is a threshold in between, cannot be read off two points.
 *
 * This makes the rate an independent variable. Combined with a tick that does
 * not hold the lock across the peer round trip, the rate stops being an
 * accident of mutex fairness and becomes a number that can be set and swept.
 *
 * Swept, 4 runs per point, and the answer is a narrow band rather than a slope:
 *
 *     0 (nominal ~50/s)  0/4      500 ms   0/4
 *     50 ms              0/4      1000 ms  10/10   <-- and every run identical
 *     100 ms             0/4      2000 ms  0/4
 *     200 ms             0/4
 *
 * So the effective interval between worker callbacks is the causal variable,
 * and it has to be about a second. Master reaches roughly that by accident --
 * measured lock waits average about 1000 ms -- which is why it works at all,
 * and its variance (max 12.6 s) is why it only works half the time. Pacing the
 * worker explicitly, on a tick that is not also starving it, makes the whole
 * call reproducible: 10 runs, all passing, all finishing at the same block.
 *
 * The number is empirical. It is also exactly the interval the blob asks for
 * when it first creates the timer, before OsSetPeriodicTimer lowers it to 20
 * and then 10 ms, which is the obvious place to look for the reason -- see
 * docs/timing-investigation.md. HSF_WORKER_MIN_MS=0 restores the unpaced
 * behaviour.
 */
/*
 * HSF_TIMER_MODEL=jiffies runs the kernel contract above: the blob gets exactly
 * the interval it asks for, quantised to 10 ms, with no imposed floor. `paced`
 * is the previous model, which honours nothing the blob requests and instead
 * holds the worker to WORKER_MIN_MS_DEFAULT.
 */
static int timer_model_jiffies(void)
{
    const char *v = getenv("HSF_TIMER_MODEL");
    return v && !strcmp(v, "jiffies");
}

/*
 * Was 1000.  That floor was a workaround from before the adapter's contract
 * with the engine was fixed (hardware slot 16, monitor 2015, the DMA page
 * order, FPU normalisation).  With those in place the floor is not merely
 * unnecessary but harmful: honouring the blob's own request gives stable data
 * mode with ZERO retrains, where a 500 ms floor produced 7-14 retrains per
 * call.  Real hardware ticks the RTMgr at 10-20 ms; starving it 50x was never
 * defensible.  HSF_WORKER_MIN_MS still overrides.
 */
#define WORKER_MIN_MS_DEFAULT 0
static uint64_t worker_min_us(void)
{
    const char *v = getenv("HSF_WORKER_MIN_MS");
    if (!v || !*v) return (uint64_t)WORKER_MIN_MS_DEFAULT * 1000;
    return (uint64_t)strtoul(v, NULL, 10) * 1000;   /* 0 disables pacing */
}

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
                "lock_mean=%.2fms lock_max=%.2fms "
                "dur_mean=%.2fms dur_max=%.2fms late=%lu\n",
                role_tag(), t->ref, t->delay, t->callbacks, t->lat_n,
                (double)t->sched_sum_us / t->lat_n / 1000.0,
                (double)t->sched_max_us / 1000.0,
                (double)t->lock_sum_us / t->lat_n / 1000.0,
                (double)t->lock_max_us / 1000.0,
                (double)t->dur_sum_us / t->lat_n / 1000.0,
                (double)t->dur_max_us / 1000.0, t->lat_over);
        t->sched_sum_us = t->sched_max_us = 0;
        t->lock_sum_us = t->lock_max_us = 0;
        t->dur_sum_us = t->dur_max_us = 0;
        t->lat_n = 0;
        t->lat_over = 0;
    }
}

static uint64_t jiffies_now(void)
{
    pthread_once(&time_once, init_time_epoch);
    return (now_ms() - time_epoch_ms) / JIFFY_MS;
}

/*
 * The kernel model: wake on every jiffy, run the callback when the timer has
 * expired and its work is not already queued, then rearm from the interval the
 * blob asked for. No floor, no imposed rate.
 */
static void *timer_main_jiffies(void *arg)
{
    timer_t_new *t = arg;

    for (;;) {
        struct timespec ts;
        uint64_t j;
        int run = 0;

        /* Sleep to the next jiffy boundary. */
        clock_gettime(CLOCK_MONOTONIC, &ts);
        {
            long ms_into = (ts.tv_nsec / 1000000L) % JIFFY_MS;
            usleep((useconds_t)((JIFFY_MS - ms_into) * 1000));
        }

        pthread_mutex_lock(&t->lock);
        if (t->stop) { pthread_mutex_unlock(&t->lock); break; }
        j = jiffies_now();
        if (!t->deleted && t->armed && !t->queued && (int64_t)(j - t->expires) >= 0) {
            t->queued = 1;          /* test_and_set_bit(TASK_QUEUED) */
            run = 1;
        }
        pthread_mutex_unlock(&t->lock);

        if (!run || !t->cb) continue;

        t->callbacks++;
        newer_engine_lock();
        t->cb(t->ref);
        newer_engine_unlock();

        pthread_mutex_lock(&t->lock);
        t->queued = 0;              /* clear_bit(TASK_QUEUED) */
        if (!t->deleted)
            t->expires = jiffies_now() + (uint64_t)msecs_to_ticks(t->delay);
        pthread_mutex_unlock(&t->lock);
    }
    return NULL;
}

static void *timer_main(void *arg)
{
    timer_t_new *t = arg;
    if (timer_model_jiffies()) return timer_main_jiffies(arg);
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
            int due = sample_clock_now() >= t->due_ms;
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
            uint64_t min_us = worker_min_us();
            uint64_t scheduled_us;

            /* Hold the worker to the requested rate, outside every lock. */
            if (min_us) {
                uint64_t since = now_us() - t->last_cb_us;
                if (since < min_us) usleep((useconds_t)(min_us - since));
            }
            scheduled_us = threshold_us ? now_us() : 0;
            t->callbacks++;
            if (getenv("HSF_TRACE") && t->callbacks <= 3)
                fprintf(stderr, "[hsf-new:timer] role=%s callback %lu delay=%u\n",
                        role_tag(), t->callbacks, t->delay);
            newer_engine_lock();
            if (threshold_us)
                lat_account(t, eligible_us, scheduled_us, now_us(),
                            threshold_us);
            {
                uint64_t t0 = now_us(), dur;
                t->cb(t->ref);
                dur = now_us() - t0;
                t->dur_sum_us += dur;
                if (dur > t->dur_max_us) t->dur_max_us = dur;
            }
            newer_engine_unlock();
            t->last_cb_us = now_us();
            /* GPL TimerThreadFunction always arms the normal interval after
             * the callback returns.  An OsImmediateTimeOut request made by
             * that callback must not cause recursive timer re-entry. */
            pthread_mutex_lock(&t->lock);
            t->immediate = 0;
            if (sample_timer_clock()) {
                t->due_ms = sample_clock_now() + t->delay;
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
    t->expires = jiffies_now();     /* GPL: Timer.expires = jiffies */
    if (t->armed) mark_eligible(t);
    if (sample_timer_clock()) {
        t->due_ms = sample_clock_now() + delay;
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
    if (getenv("HSF_TIMER_LOG"))
        fprintf(stderr, "[hsf-new:timerset] role=%s t=%ums delay %u -> %u "
                "(cb=%lu)\n", role_tag(), F(OsGetSystemTime)(), t->delay,
                delay, t->callbacks);
    t->delay = delay;
    t->armed = delay != 0;
    if (t->armed) {
        t->deleted = 0;
        t->expires = jiffies_now() + (uint64_t)msecs_to_ticks(delay);
    } else {
        t->deleted = 1;             /* set_bit(TASK_DELETE); del_timer */
    }
    t->immediate = 0;
    if (sample_timer_clock()) {
        t->due_ms = sample_clock_now() + delay;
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
    t->deleted = 0;
    t->expires = jiffies_now();     /* GPL: mod_timer(Timer, jiffies) */
    mark_eligible(t);
    if (sample_timer_clock()) {
        t->due_ms = sample_clock_now();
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
    /*
     * HSF_NVM_OK: report every record present (zero-filled) instead of missing,
     * to test whether the engine's advertised modulation list is gated on NVM.
     * The default remains "not found" so a missing record selects the engine's
     * compiled default rather than reading as explicitly disabled.
     */
    {
        const char *v = getenv("HSF_NVM_OK");
        if (v && *v) {
            if (!strcmp(v, "all")) return COM_STATUS_SUCCESS;
            /* Comma-separated list, so a related group can be reported present
             * together -- e.g. 404,405 for OEM_HWDATA and OEM_DAATYPE, which
             * both land in BOARD_PARAMS. */
            for (const char *q = v; q && *q; ) {
                if (atoi(q) == code) return COM_STATUS_SUCCESS;
                q = strchr(q, ',');
                if (q) q++;
            }
        }
    }
    return code == 328 ? COM_STATUS_SUCCESS : COM_STATUS_VALUE_NOT_FOUND;
}
int F(NVM_Write)(HANDLE h, int code, void *buf, UINT32 *size)
{ (void)h; (void)code; (void)buf; (void)size; return 0; }

HANDLE F(DcpCreate)(HANDLE h) { (void)h; return NULL; }
void F(DcpDestroy)(HANDLE h) { (void)h; }
void F(DcpSetVolume)(HANDLE h, int v) { (void)h; (void)v; }
void F(DcpCallback)(HANDLE h, void *p, UINT32 n) { (void)h; (void)p; (void)n; }


/*
 * Poll the engine's diagnostics.
 *
 * Monitor() through pSys->hDiagMgr returns COM_STATUS_SUCCESS, so the engine's
 * own view of a call can be read directly rather than waited for: not just the
 * state, but why it gave up (TERMINATION_CAUSE), what it measured on the line
 * (SNR, MSE, EQM, signal powers, round-trip delay) and what it negotiated
 * (V.8 CM/JM, V.34 INFO). Only changes are logged, so a poll can sit in the
 * sample loop without drowning it.
 */
void newer_diag_poll(void)
{
    static const struct { unsigned code; const char *name; } watch[] = {
        { 41, "MODEM_STATE" },      { 43, "CALL_SETUP_RES" },
        { 45, "TERMINATION_CAUSE" },{ 6,  "V8_CM" },
        { 7,  "V8_JM" },            { 10, "V34_INFO" },
        { 18, "SNR" },              { 19, "MSE" },
        { 20, "EQM" },              { 23, "ROUND_TRIP_DELAY" },
        { 24, "TX_SIGNAL_POWER" },  { 25, "RX_SIGNAL_POWER" },
        /* What the datapump believes it is transmitting.  With V.34 entered
         * but emitting a non-conforming wideband multitone, the symbol rate
         * and carrier the engine thinks it has chosen are the two numbers that
         * distinguish "wrong parameters" from "correct parameters, broken
         * output".  cnxt_diag_codes_ex.h enumerates from 0. */
        { 30, "TX_SYMBOL_RATE" },   { 31, "RX_SYMBOL_RATE" },
        { 32, "TX_CARRIER_FREQ" },  { 33, "RX_CARRIER_FREQ" },
    };
    static UINT32 last[sizeof(watch)/sizeof(watch[0])];
    static int primed;
    void **tab = diag_iface;
    int (*monitor)(void *, unsigned, void *, UINT32 *);

    if (!diag_block || !tab || !getenv("HSF_DIAG_POLL")) return;
    monitor = (int (*)(void *, unsigned, void *, UINT32 *))(void *)tab[5];
    if (!monitor) return;

    for (unsigned i = 0; i < sizeof(watch)/sizeof(watch[0]); i++) {
        UINT32 val = 0, sz = sizeof(val);
        if (monitor(diag_block, watch[i].code, &val, &sz) != COM_STATUS_SUCCESS)
            continue;
        if (primed && val == last[i]) continue;
        last[i] = val;
        fprintf(stderr, "[hsf-new:poll] role=%s %s = %u (0x%x)\n",
                role_tag(), watch[i].name, val, val);
    }
    primed = 1;
}
