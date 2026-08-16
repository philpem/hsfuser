/*
 * kstubs.c - userspace stand-ins for the Linux 2.2 kernel symbols that the
 * year-2000 Conexant HSF driver objects import.
 *
 * Go/no-go stage: the goal here is only to close the link and to observe which
 * of these the driver actually touches during module init. Anything not yet
 * understood traps loudly rather than silently returning a plausible value.
 */
#define _GNU_SOURCE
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

int  hsf_trace_enabled = 1;

#define TRACE(fmt, ...) do { if (hsf_trace_enabled) \
        fprintf(stderr, "[kstub] " fmt "\n", ##__VA_ARGS__); } while (0)

#define UNIMPL(name) do { \
        fprintf(stderr, "[kstub] *** UNIMPLEMENTED: %s - reached during init\n", name); \
    } while (0)

/* ---------------------------------------------------------------- memory */

void *kmalloc(size_t size, int flags)
{
    (void)flags;
    void *p = malloc(size);
    return p;
}

void kfree(const void *p)          { free((void *)p); }
void kfree_s(const void *p, int n) { (void)n; free((void *)p); }
void *vmalloc(unsigned long size)  { return malloc(size); }
void vfree(void *p)                { free(p); }

unsigned long __get_free_pages(int flags, unsigned long order)
{
    (void)flags;
    size_t sz = 4096UL << order;
    void *p = NULL;
    if (posix_memalign(&p, 4096, sz) != 0)
        return 0;
    memset(p, 0, sz);
    return (unsigned long)p;
}

void free_pages(unsigned long addr, unsigned long order)
{
    (void)order;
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

/* Kernel 2.2 HZ was 100 on i386. jiffies must advance for timers to work. */
unsigned long volatile jiffies = 0;

static struct timespec t0;

void hsf_time_init(void)
{
    clock_gettime(CLOCK_MONOTONIC, &t0);
}

void hsf_time_tick(void)
{
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    long ms = (now.tv_sec - t0.tv_sec) * 1000L
            + (now.tv_nsec - t0.tv_nsec) / 1000000L;
    jiffies = (unsigned long)(ms / 10);   /* HZ=100 */
}

struct ktimeval { long tv_sec; long tv_usec; };

void do_gettimeofday(struct ktimeval *tv)
{
    struct timeval t;
    gettimeofday(&t, NULL);
    tv->tv_sec  = t.tv_sec;
    tv->tv_usec = t.tv_usec;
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
static void sandbox_path(const char *name, char *out, size_t outsz)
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

void *filp_open(const char *name, int flags, int mode)
{
    char path[1024];
    sandbox_path(name, path, sizeof(path));

    /* Linux O_* values are the same ones the driver was compiled against. */
    const char *fmode;
    if (flags & O_CREAT)              fmode = (flags & O_APPEND) ? "a+b" : "w+b";
    else if ((flags & O_ACCMODE) == O_RDONLY) fmode = "rb";
    else                              fmode = "r+b";

    FILE *f = fopen(path, fmode);
    TRACE("filp_open(\"%s\" -> \"%s\", %#x, %o) = %p",
          name, path, flags, mode, (void *)f);
    return f;
}

int filp_close(void *f, void *id)
{
    (void)id;
    if (f) fclose((FILE *)f);
    return 0;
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
