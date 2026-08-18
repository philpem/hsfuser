/*
 * kstubs.c - userspace stand-ins for the Linux 2.2 kernel symbols that the
 * year-2000 Conexant HSF driver objects import.
 *
 * Go/no-go stage: the goal here is only to close the link and to observe which
 * of these the driver actually touches during module init. Anything not yet
 * understood traps loudly rather than silently returning a plausible value.
 */
#define _GNU_SOURCE
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include <stdint.h>
#include <time.h>
#include <sys/time.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <fcntl.h>
#include <pthread.h>
#include <unistd.h>
#include <errno.h>
#include <sys/mman.h>

#include "memtrack.h"

int  hsf_trace_enabled = 1;

#define TRACE(fmt, ...) do { if (hsf_trace_enabled) \
        fprintf(stderr, "[kstub] " fmt "\n", ##__VA_ARGS__); } while (0)

#define UNIMPL(name) do { \
        fprintf(stderr, "[kstub] *** UNIMPLEMENTED: %s - reached during init\n", name); \
    } while (0)

/* ---------------------------------------------------------------- memory */

/*
 * OsMemDMAAllocate asks for 4 KiB blocks and retries (up to 256 times) until
 * one comes back with its low 16 bits clear -- the old ISA-DMA trick to
 * guarantee the buffer does not straddle a 64 KiB boundary. Plain malloc never
 * satisfies that, so page-sized and larger requests get 64 KiB alignment and
 * the very first attempt succeeds.
 */
void *kmalloc(size_t size, int flags)
{
    void *p;
    (void)flags;
    if (size >= 4096) {
        p = NULL;
        if (posix_memalign(&p, 65536, size) != 0) return NULL;
    } else {
        p = malloc(size);
    }
    memtrack_alloc(p, size, "kmalloc");
    return p;
}

/*
 * Every free goes through memtrack when HSF_MEMTRACK=1, so a pointer we never
 * handed out is named HERE rather than several allocations later inside glibc.
 * See memtrack.h -- this is the instrumentation for the live heap corruption.
 */
void kfree(const void *p)
{
    /* 1 means memtrack is holding the block; freeing it too would be the very
     * double-free this is here to detect. */
    if (memtrack_free((void *)p, "kfree") == 1) return;
    free((void *)p);
}

void kfree_s(const void *p, int n)
{
    (void)n;
    if (memtrack_free((void *)p, "kfree_s") == 1) return;
    free((void *)p);
}

void *vmalloc(unsigned long size)
{
    void *p = malloc(size);
    memtrack_alloc(p, size, "vmalloc");
    return p;
}

void vfree(void *p)
{
    if (memtrack_free(p, "vfree") == 1) return;
    free(p);
}

unsigned long __get_free_pages(int flags, unsigned long order)
{
    (void)flags;
    size_t sz = 4096UL << order;
    void *p = NULL;
    if (posix_memalign(&p, 4096, sz) != 0)
        return 0;
    memset(p, 0, sz);
    memtrack_alloc(p, sz, "__get_free_pages");
    return (unsigned long)p;
}

void free_pages(unsigned long addr, unsigned long order)
{
    (void)order;
    if (memtrack_free((void *)addr, "free_pages") == 1) return;
    free((void *)addr);
}

/* ----------------------------------------------------------------- print */

int printk(const char *fmt, ...)
{
    va_list ap;
    int r;
    const char *f = fmt;
    /* strip the <N> log-level prefix the kernel uses */
    if (f[0] == '<' && f[1] && f[2] == '>')
        f += 3;
    va_start(ap, fmt);
    fputs("[drv] ", stderr);
    r = vfprintf(stderr, f, ap);
    va_end(ap);
    return r;
}

int sprintf(char *buf, const char *fmt, ...)
{
    va_list ap; int r;
    va_start(ap, fmt);
    r = vsprintf(buf, fmt, ap);
    va_end(ap);
    return r;
}

void panic(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    fputs("[drv] PANIC: ", stderr);
    vfprintf(stderr, fmt, ap);
    va_end(ap);
    abort();
}

/* ------------------------------------------------------------------ time */

/*
 * The driver's clock is derived from the SAMPLE COUNT, not the wall clock.
 *
 * Everything the driver times is either a timeout or a duration measured
 * against audio it processes 128 samples at a time: dial-tone timeouts, V.34
 * training limits, and the ring detector's milliseconds-per-cycle test. Its
 * whole world is samples, and it assumes 128 of them are 8 ms.
 *
 * Deriving time from the wall clock instead breaks that assumption the moment
 * the machine is busy. We pace on real-time deadlines, so under contention the
 * samples arrive late while wall time marches on -- and the driver sees a gap
 * between the audio it has processed and the time it believes has passed. To a
 * modem that is indistinguishable from dropouts on the line, and it responds
 * the way it should: by rate-adapting downwards. Identical runs then produce
 * different negotiated rates depending on what else the machine was doing,
 * which is exactly the instability that made rate comparisons worthless.
 *
 * Locking the clock to the sample count removes the discrepancy by
 * construction. A busy machine now makes the whole world run slightly slow
 * together, which the driver cannot detect and does not care about.
 *
 * This also separates two things that were tangled: PACING (how fast we move
 * samples in real time, which matters for SIP and for talking to a peer) is
 * now independent of TIMEKEEPING (what the driver believes the time is). A
 * consequence worth having: with the pacing sleep removed we can run faster
 * than real time for tests, the same trick slmodemd's replay.py relies on.
 */
#define HSF_HZ        100
#define HSF_RATE      16000

unsigned long volatile jiffies = 0;

static unsigned long long hsf_samples;   /* audio samples elapsed */

void hsf_time_advance(unsigned nsamples)
{
    hsf_samples += nsamples;
    jiffies = (unsigned long)(hsf_samples * HSF_HZ / HSF_RATE);
}

unsigned long long hsf_time_samples(void) { return hsf_samples; }

void hsf_time_init(void)
{
    hsf_samples = 0;
    jiffies = 0;
}

/* Retained so existing call sites keep working; advancing is explicit now. */
void hsf_time_tick(void) { }

struct ktimeval { long tv_sec; long tv_usec; };

void do_gettimeofday(struct ktimeval *tv)
{
    /* Same sample-derived clock: OSGetSystemTime reduces this to milliseconds
     * and the ring detector compares those against a count of ring cycles we
     * inject per block, so the two must come from the same source or the
     * comparison is meaningless. */
    tv->tv_sec  = (long)(hsf_samples / HSF_RATE);
    tv->tv_usec = (long)((hsf_samples % HSF_RATE) * 1000000ULL / HSF_RATE);
}

void get_fast_time(struct ktimeval *tv) { do_gettimeofday(tv); }

/* --------------------------------------------------------------- timers */

/*
 * Kernel 2.2 timer_list. Layout must match what the driver objects were
 * compiled against; only the fields the driver sets matter here.
 */
struct ktimer_list {
    struct ktimer_list *next;
    struct ktimer_list *prev;
    unsigned long expires;
    unsigned long data;
    void (*function)(unsigned long);
};

#define MAX_TIMERS 64
static struct ktimer_list *timers[MAX_TIMERS];

void add_timer(struct ktimer_list *t)
{
    for (int i = 0; i < MAX_TIMERS; i++) {
        if (!timers[i]) { timers[i] = t; return; }
    }
    TRACE("add_timer: table full");
}

int del_timer(struct ktimer_list *t)
{
    for (int i = 0; i < MAX_TIMERS; i++) {
        if (timers[i] == t) { timers[i] = NULL; return 1; }
    }
    return 0;
}

/* Run any expired timers. Called from the harness main loop. */
void hsf_run_timers(void)
{
    for (int i = 0; i < MAX_TIMERS; i++) {
        struct ktimer_list *t = timers[i];
        if (t && t->function && (long)(jiffies - t->expires) >= 0) {
            timers[i] = NULL;
            t->function(t->data);
        }
    }
}

int  timer_active = 0;
void *timer_table[32];

/* --------------------------------------------------- scheduling / waits */

void schedule(void) { }

long schedule_timeout(long t)
{
    struct timespec ts = { .tv_sec = t / 100, .tv_nsec = (t % 100) * 10000000L };
    nanosleep(&ts, NULL);
    return 0;
}

void interruptible_sleep_on(void *q) { (void)q; }
void __wake_up(void *q, unsigned int mode) { (void)q; (void)mode; }

/*
 * Kernel semaphore slow paths. These are called from inline asm with the
 * semaphore pointer in %eax, so they need regparm(1)-like handling. For the
 * go/no-go we only need them to exist and not corrupt anything; the driver is
 * single-threaded at this stage.
 */
void __attribute__((regparm(1))) __down_failed(void *sem) { (void)sem; }
void __attribute__((regparm(1))) __up_wakeup(void *sem)   { (void)sem; }

/* ----------------------------------------------------- bottom halves */

unsigned long bh_active = 0;
unsigned long bh_mask   = 0;
void *bh_base[32];
int   bh_mask_count[32];

/* Task queues: the driver enqueues deferred work here. */
struct ktq_struct {
    struct ktq_struct *next;
    unsigned long sync;
    void (*routine)(void *);
    void *data;
};

struct ktq_struct *tq_immediate = NULL;
struct ktq_struct *tq_scheduler = NULL;

void hsf_run_task_queues(void)
{
    struct ktq_struct *q = tq_immediate;
    tq_immediate = NULL;
    while (q) {
        struct ktq_struct *next = q->next;
        q->sync = 0;
        if (q->routine) q->routine(q->data);
        q = next;
    }
    q = tq_scheduler;
    tq_scheduler = NULL;
    while (q) {
        struct ktq_struct *next = q->next;
        q->sync = 0;
        if (q->routine) q->routine(q->data);
        q = next;
    }
}

/* ------------------------------------------------------ user access */

/* We are already in userspace: these become plain copies. */
unsigned long __generic_copy_from_user(void *to, const void *from, unsigned long n)
{
    memcpy(to, from, n);
    return 0;
}

int __verify_write(const void *addr, unsigned long size) { (void)addr; (void)size; return 1; }

/* __get_user_4 / __put_user_4 use a custom asm convention (%eax = address).
 * Provided so the link closes; the paths that use them belong to myserial,
 * which we replace. */
void __get_user_4(void) { UNIMPL("__get_user_4"); }
void __put_user_4(void) { UNIMPL("__put_user_4"); }

/* --------------------------------------------------------- files */

/*
 * The driver opens absolute paths (e.g. the hard-coded "/root/test.dat" debug
 * file). Redirect everything under a sandbox so we neither need root nor
 * scribble outside the build tree. HSFUSER_ROOT overrides the default.
 */
void hsf_sandbox_path(const char *name, char *out, size_t outsz);

void hsf_sandbox_path(const char *name, char *out, size_t outsz)
{
    const char *root = getenv("HSFUSER_ROOT");
    if (!root) root = "build/root";
    snprintf(out, outsz, "%s%s", root, name[0] == '/' ? name : "/");
    if (name[0] != '/')
        snprintf(out, outsz, "%s/%s", root, name);

    /* create parent directories as needed */
    for (char *p = out + 1; *p; p++) {
        if (*p == '/') {
            *p = '\0';
            mkdir(out, 0755);
            *p = '/';
        }
    }
}

/*
 * The driver uses the filp_open result as a Linux 2.2 `struct file` and calls
 * through file->f_op. Field offsets were read out of NvmOpen in mod_octopus.o:
 *
 *   file->f_op   at +0x0c   (mov 0xc(%eax),%edx)
 *   file->f_pos  at +0x14   (mov 0x14(%eax),%eax; lea 0x14(%edx),%eax)
 *
 * and the f_op slots from the indirect calls:
 *
 *   f_op->llseek at +0x00   called as llseek(file, loff_t 0, whence 0)
 *   f_op->read   at +0x04   called as read(file, buf, 4, &file->f_pos)
 *   f_op->write  at +0x08   (standard slot; same shape as read)
 */
struct kfile_operations;

struct kfile {
    /* 0x00 */ void *f_next;
    /* 0x04 */ void *f_pprev;
    /* 0x08 */ void *f_dentry;
    /* 0x0c */ const struct kfile_operations *f_op;
    /* 0x10 */ unsigned int f_mode;
    /* 0x14 */ long long f_pos;
    /* 0x1c */ unsigned int f_count;
    /* 0x20 */ unsigned int f_flags;
    /* pad generously: the driver may touch fields we have not identified */
    /* 0x24 */ unsigned char pad[0x80 - 0x24];
    /* private to us, past anything the kernel struct defined */
    int fd;
    struct ktracebuf *tb;
};

/*
 * WRITE BUFFERING, BECAUSE THE DRIVER WRITES FROM THE AUDIO PATH.
 *
 * The SCR diagnostic trace is emitted by the driver's own execution, which is
 * the same thread that pumps samples. Unbuffered that is one pwrite() per trace
 * line -- 1820 syscalls for a `pair` run, measured, against zero untraced. The
 * cost is not theoretical: a traced call to a hardware modem failed to train
 * where the untraced call reached 31200 reliably, which made tracing unusable
 * for exactly the calls most worth understanding, and made any traced
 * measurement suspect.
 *
 * So the audio path only ever memcpy()s into a preallocated ring, and a writer
 * thread does the syscalls. Single producer, single consumer, no lock: the
 * producer owns `head`, the consumer owns `tail`, and the pair is exchanged
 * with acquire/release atomics. A lock would be worse than the syscall it
 * replaced, because the audio path could then block on the writer.
 *
 * THE THREAD TOUCHES THE RING AND NOTHING ELSE. The driver is not thread-safe
 * and we run it single-threaded deliberately; the writer never calls into it.
 *
 * A FULL RING DROPS AND COUNTS. Blocking would reintroduce exactly the stall
 * this removes, and silently losing lines is worse than admitting it -- the
 * whole value of the trace is reasoning about what happened, so a gap has to be
 * visible. The count is reported when the file closes.
 *
 * Draining is continuous rather than periodic, so an abrupt end -- `timeout`,
 * Ctrl-C, a crash -- loses at most one drain interval rather than the whole
 * trace. That lesson is wavio.c's: a capture is only worth having if it
 * survives how the run actually ends.
 */
#define KTB_DRAIN_US 20000u          /* 20 ms; ~1 audio frame of latency */

struct ktracebuf {
    int   sink;                /* HSF_SCR_SINK tee, or -1; see ktb_open_sink */
    unsigned char *buf;
    size_t         size;
    volatile size_t head;            /* producer only */
    volatile size_t tail;            /* consumer only */
    long long      fpos;             /* file offset that `tail` corresponds to */
    long long      expect;           /* next sequential write position         */
    unsigned long  dropped;          /* bytes the ring had no room for         */
    unsigned long  noted;            /* how much of that the file already admits */
    int            fd;
    volatile int   stop;
    pthread_t      th;
    int            running;
};

/* Consumer. Only ever reads `head` and writes `tail`. */
static void *ktb_writer(void *arg)
{
    struct ktracebuf *t = arg;

    for (;;) {
        size_t head = __atomic_load_n(&t->head, __ATOMIC_ACQUIRE);
        size_t tail = t->tail;
        unsigned long lost = __atomic_load_n(&t->dropped, __ATOMIC_ACQUIRE);

        /*
         * A GAP MUST BE VISIBLE IN THE TRACE ITSELF, not only in a message on
         * stderr at close -- the file is often never closed (a `pair` run just
         * exits, and a live call may be killed), and a trace that quietly
         * omits lines is worse than one that admits the omission. Whoever
         * reads the file later is the person who needs to know.
         */
        if (lost != t->noted) {
            char mark[96];
            int n = snprintf(mark, sizeof(mark),
                             "\n*** TRACE GAP: %lu bytes dropped, buffer too "
                             "small (HSF_SCR_BUF) ***\n", lost);
            if (n > 0 && pwrite(t->fd, mark, (size_t)n, (off_t)t->fpos) == n)
                t->fpos += n;
            t->noted = lost;
        }

        if (head == tail) {
            if (__atomic_load_n(&t->stop, __ATOMIC_ACQUIRE)) break;
            usleep(KTB_DRAIN_US);
            continue;
        }
        /* One contiguous span at a time; the wrap is just the next iteration. */
        size_t off = tail % t->size;
        size_t n   = head - tail;
        if (off + n > t->size) n = t->size - off;

        ssize_t w = pwrite(t->fd, t->buf + off, n, (off_t)t->fpos);
        if (w <= 0) { usleep(KTB_DRAIN_US); continue; }
        /* Best-effort tee; see ktb_open_sink. Errors are deliberately ignored:
         * losing the monitor must never cost us the trace. */
        if (t->sink >= 0 && send(t->sink, t->buf + off, (size_t)w, MSG_NOSIGNAL) < 0)
            ;
        t->fpos += w;
        __atomic_store_n(&t->tail, tail + (size_t)w, __ATOMIC_RELEASE);
    }
    return NULL;
}

/*
 * HSF_SCR_SINK: tee the trace somewhere live, as well as to the file.
 *
 * The file is a post-mortem; a sink lets you WATCH a call negotiate as it
 * happens -- `nc -u -l 9000` alongside a live call shows the V.8 exchange, the
 * INFO0 fields and the rate selection arriving in real time, which is a
 * different and often better tool than reading 90 KB afterwards.
 *
 *     HSF_SCR_SINK=udp:127.0.0.1:9000     datagrams, never blocks
 *     HSF_SCR_SINK=tcp:127.0.0.1:9000     stream, connected once
 *     HSF_SCR_SINK=/tmp/scr.fifo          a FIFO
 *
 * Additive and best-effort by design: it never replaces the file and never
 * holds anything up. Everything is non-blocking and a failed send is dropped
 * silently, because the alternative -- a writer thread stalled on a socket with
 * no reader -- would back the ring up and start dropping the trace itself. A
 * monitor that misses lines is a monitor; a monitor that costs you the trace is
 * a bug.
 */
static int ktb_open_sink(void)
{
    const char *spec = getenv("HSF_SCR_SINK");
    char host[128];
    int port, fd, is_udp;
    struct sockaddr_in sa;

    if (!spec || !*spec) return -1;

    if (spec[0] == '/') {                      /* a FIFO */
        fd = open(spec, O_WRONLY | O_NONBLOCK);
        if (fd < 0) fprintf(stderr, "[scr] sink %s: %s (is a reader attached?)\n",
                            spec, strerror(errno));
        return fd;
    }

    is_udp = !strncmp(spec, "udp:", 4);
    if (!is_udp && strncmp(spec, "tcp:", 4)) {
        fprintf(stderr, "[scr] sink must be udp:host:port, tcp:host:port or /path\n");
        return -1;
    }
    if (sscanf(spec + 4, "%127[^:]:%d", host, &port) != 2) return -1;

    fd = socket(AF_INET, is_udp ? SOCK_DGRAM : SOCK_STREAM, 0);
    if (fd < 0) return -1;
    memset(&sa, 0, sizeof(sa));
    sa.sin_family = AF_INET;
    sa.sin_port   = htons((unsigned short)port);
    if (!inet_aton(host, &sa.sin_addr)) { close(fd); return -1; }
    /* Connect even for UDP, so the writer can just send(). */
    if (connect(fd, (struct sockaddr *)&sa, sizeof(sa)) != 0) {
        fprintf(stderr, "[scr] sink %s: %s\n", spec, strerror(errno));
        close(fd); return -1;
    }
    fcntl(fd, F_SETFL, fcntl(fd, F_GETFL, 0) | O_NONBLOCK);
    fprintf(stderr, "[scr] tracing to %s as well as the file\n", spec);
    return fd;
}

static struct ktracebuf *ktb_create(int fd)
{
    const char *env = getenv("HSF_SCR_BUF");
    size_t sz = env ? (size_t)strtoul(env, NULL, 0) : (4u * 1024 * 1024);
    struct ktracebuf *t;

    if (sz < 256) sz = 256;   /* floor low enough that the drop path can be exercised */
    t = calloc(1, sizeof(*t));
    if (!t) return NULL;
    t->buf = malloc(sz);
    if (!t->buf) { free(t); return NULL; }
    t->size = sz;
    t->fd   = fd;
    t->expect = -1;
    t->sink = ktb_open_sink();
    if (pthread_create(&t->th, NULL, ktb_writer, t) == 0) t->running = 1;
    else { free(t->buf); free(t); return NULL; }
    return t;
}

/* Wait for the consumer to catch up. Callers are init-time paths (a read, a
 * seek, close) -- never the audio path. */
static void ktb_sync(struct ktracebuf *t)
{
    while (__atomic_load_n(&t->tail, __ATOMIC_ACQUIRE) !=
           __atomic_load_n(&t->head, __ATOMIC_ACQUIRE))
        usleep(1000);
}

static void ktb_destroy(struct ktracebuf *t)
{
    if (!t) return;
    __atomic_store_n(&t->stop, 1, __ATOMIC_RELEASE);
    if (t->running) pthread_join(t->th, NULL);
    if (t->dropped)
        fprintf(stderr, "[kstub] trace buffer overflowed: %lu bytes dropped "
                        "(raise HSF_SCR_BUF)\n", t->dropped);
    free(t->buf);
    free(t);
}

/* Producer. Must not block, allocate, or make a syscall. */
static int ktb_put(struct ktracebuf *t, const char *src, unsigned int n)
{
    size_t head = t->head;
    size_t tail = __atomic_load_n(&t->tail, __ATOMIC_ACQUIRE);
    size_t free_bytes = t->size - (head - tail);
    size_t off, first;

    if (n >= free_bytes) {          /* keep one byte so head==tail means empty */
        __atomic_store_n(&t->dropped, t->dropped + n, __ATOMIC_RELEASE);
        return (int)n;              /* report success: a lost line must not
                                     * become a driver-visible write error */
    }
    off   = head % t->size;
    first = t->size - off;
    if (first > n) first = n;
    memcpy(t->buf + off, src, first);
    if (n > first) memcpy(t->buf, src + first, n - first);
    __atomic_store_n(&t->head, head + n, __ATOMIC_RELEASE);
    return (int)n;
}

struct kfile_operations {
    long long (*llseek)(struct kfile *, long long, int);
    int  (*read) (struct kfile *, char *, unsigned int, long long *);
    int  (*write)(struct kfile *, const char *, unsigned int, long long *);
    void *readdir, *poll, *ioctl, *mmap, *open, *flush, *release, *fsync;
};

static long long kf_llseek(struct kfile *f, long long off, int whence)
{
    /* The buffered writes have not reached the file yet, so a seek relative to
     * its END would be computed against a stale size. Not an audio-path call. */
    if (f->tb) { ktb_sync(f->tb); f->tb->expect = -1; }
    off_t r = lseek(f->fd, (off_t)off, whence);
    if (r == (off_t)-1) return -1;
    f->f_pos = r;
    return r;
}

static int kf_read(struct kfile *f, char *buf, unsigned int count, long long *ppos)
{
    /* A reader must see what was written. The NVM path reads back what it just
     * wrote, and it does so at init, not from the audio path. */
    if (f->tb) { ktb_sync(f->tb); f->tb->expect = -1; }
    off_t pos = ppos ? (off_t)*ppos : (off_t)f->f_pos;
    ssize_t n = pread(f->fd, buf, count, pos);
    if (n > 0 && ppos) *ppos = pos + n;
    if (n > 0 && !ppos) f->f_pos = pos + n;
    return (int)n;
}

static int kf_write(struct kfile *f, const char *buf, unsigned int count, long long *ppos)
{
    off_t pos = ppos ? (off_t)*ppos : (off_t)f->f_pos;
    ssize_t n;

    /*
     * Buffer only a SEQUENTIAL append, which is what the trace is. A positional
     * write -- the NVM rewriting a field in place -- goes straight through,
     * because the ring is a byte stream and cannot express a seek. Detecting
     * this rather than naming the trace file means neither can be misidentified.
     */
    if (f->tb) {
        if ((long long)pos == f->tb->expect || f->tb->expect < 0) {
            if (f->tb->expect < 0) { ktb_sync(f->tb); f->tb->fpos = pos; }
            n = ktb_put(f->tb, buf, count);
            f->tb->expect = (long long)pos + n;
            if (ppos) *ppos = pos + n; else f->f_pos = pos + n;
            return (int)n;
        }
        ktb_sync(f->tb);            /* out of order: let the ring land first */
        f->tb->expect = -1;
    }

    n = pwrite(f->fd, buf, count, pos);
    if (n > 0 && ppos) *ppos = pos + n;
    if (n > 0 && !ppos) f->f_pos = pos + n;
    return (int)n;
}

static const struct kfile_operations kf_ops = {
    .llseek = kf_llseek,
    .read   = kf_read,
    .write  = kf_write,
};

void *filp_open(const char *name, int flags, int mode)
{
    char path[1024];
    hsf_sandbox_path(name, path, sizeof(path));

    int fd = open(path, flags, mode ? mode : 0644);
    if (fd < 0) {
        TRACE("filp_open(\"%s\" -> \"%s\") failed: %s", name, path, strerror(errno));
        /* The driver tests for kernel error pointers (>= 0xf0000000). */
        return (void *)(unsigned long)0xfffffff2UL;
    }

    struct kfile *f = calloc(1, sizeof(*f));
    if (!f) { close(fd); return (void *)(unsigned long)0xfffffff4UL; }
    f->f_op   = &kf_ops;
    f->f_mode = 3;
    f->f_pos  = 0;
    f->f_count = 1;
    f->f_flags = flags;
    f->fd     = fd;
    f->tb     = ktb_create(fd);

    TRACE("filp_open(\"%s\" -> \"%s\", %#x) = %p (fd %d)",
          name, path, flags, (void *)f, fd);
    return f;
}

int filp_close(void *fp, void *id)
{
    struct kfile *f = fp;
    (void)id;
    if (!f || (unsigned long)f >= 0xf0000000UL) return 0;
    ktb_destroy(f->tb);          /* drains, then reports anything dropped */
    if (f->fd >= 0) close(f->fd);
    free(f);
    return 0;
}

/*
 * Scratch page standing in for the kernel task_struct. tools/depriv.py rewrites
 * every `mov $0xffffe000,%reg ; and %esp,%reg` sequence to load this address,
 * so the driver's set_fs()/get_fs() writes land here instead of corrupting our
 * stack. Must match FAKE_CURRENT in depriv.py.
 */
#define HSF_FAKE_CURRENT 0x30000000UL

void hsf_fake_current_init(void)
{
    void *p = mmap((void *)HSF_FAKE_CURRENT, 8192,
                   PROT_READ | PROT_WRITE,
                   MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
    if (p == MAP_FAILED || p != (void *)HSF_FAKE_CURRENT) {
        fprintf(stderr, "[kstub] FATAL: cannot map fake current page at %#lx: %s\n",
                HSF_FAKE_CURRENT, strerror(errno));
        exit(1);
    }
    memset(p, 0, 8192);
    TRACE("fake current page mapped at %#lx", HSF_FAKE_CURRENT);
}

/* ------------------------------------- IRQ / PCI  (mod_basic2 only) */

int request_irq(unsigned int irq, void *h, unsigned long f, const char *n, void *d)
{
    (void)h; (void)f; (void)d;
    TRACE("request_irq(%u, \"%s\") -> refused (no hardware)", irq, n ? n : "?");
    return -1;
}

void free_irq(unsigned int irq, void *d)  { (void)irq; (void)d; }
void disable_irq(unsigned int irq)        { (void)irq; }
void enable_irq(unsigned int irq)         { (void)irq; }

void *__ioremap(unsigned long off, unsigned long size, unsigned long flags)
{
    (void)flags;
    TRACE("__ioremap(%#lx, %#lx) -> NULL (no hardware)", off, size);
    return NULL;
}

int pcibios_present(void) { return 0; }

void *pci_find_device(unsigned int vendor, unsigned int dev, void *from)
{
    (void)from;
    TRACE("pci_find_device(%04x:%04x) -> none", vendor, dev);
    return NULL;
}

void pci_set_master(void *dev) { (void)dev; }

int  check_region(unsigned long s, unsigned long n)   { (void)s; (void)n; return 0; }
void release_region(unsigned long s, unsigned long n) { (void)s; (void)n; }
void request_region(unsigned long s, unsigned long n, const char *name)
{ (void)s; (void)n; (void)name; }

/* ------------------------------------------ TTY  (myserial only) */

char tty_std_termios[64];

int  tty_register_driver(void *d)    { (void)d; TRACE("tty_register_driver"); return 0; }
int  tty_unregister_driver(void *d)  { (void)d; return 0; }
void tty_flip_buffer_push(void *t)   { (void)t; }
void tty_hangup(void *t)             { (void)t; }
int  tty_hung_up_p(void *f)          { (void)f; return 0; }
void tty_wait_until_sent(void *t, int timeout) { (void)t; (void)timeout; }

int  register_chrdev(unsigned int m, const char *n, void *f)
{ (void)f; TRACE("register_chrdev(%u, \"%s\")", m, n ? n : "?"); return 0; }
int  unregister_chrdev(unsigned int m, const char *n) { (void)m; (void)n; return 0; }

/* ------------------------------------------------------ misc data */

/* boot_cpu_data: the driver reads CPU capability fields out of this.
 * Kernel 2.2 struct cpuinfo_x86 begins with these bytes. */
struct kcpuinfo {
    char x86;
    char x86_vendor;
    char x86_model;
    char x86_mask;
    int  cpuid_level;
    unsigned long x86_capability;
    char x86_vendor_id[16];
    char x86_model_id[64];
    int  x86_cache_size;
    int  fdiv_bug, f00f_bug, have_cpuid;
    unsigned long loops_per_sec;
    unsigned long *pgd_quick, *pmd_quick, *pte_quick;
    unsigned long pgtable_cache_sz;
} boot_cpu_data = {
    .x86 = 6, .x86_vendor = 0, .x86_model = 8, .x86_mask = 1,
    .cpuid_level = 2,
    .x86_capability = 0x0183f9ff,   /* incl. FPU, TSC, MMX */
    .x86_vendor_id = "GenuineIntel",
    .x86_model_id  = "hsfuser virtual CPU",
    .loops_per_sec = 500000000UL,
    .have_cpuid = 1,
};

unsigned long cap_bset = ~0UL;

/* Each kernel module had a struct module; the driver only stores/compares it. */
struct kmodule { unsigned long size_of_struct; void *next; const char *name; } __this_module = {
    sizeof(struct kmodule), NULL, "hsfuser"
};
