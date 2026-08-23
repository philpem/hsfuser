#define _GNU_SOURCE

/*
 * Process harness for the newer hsfmodem engine.
 *
 * The newer object contains process-global state.  A call therefore has the
 * same shape as the old hsfuser exchange: this executable is the exchange,
 * and it forks one child per modem.  Each child initialises exactly one
 * HsfEngine and speaks the ordinary raw PCM/control link to its parent.
 */
#include <errno.h>
#include <math.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "drift.h"
#include "echo.h"
#include "hwloop.h"
#include "impair.h"
#include "linemodel.h"
#include "link.h"
#include "modemlink.h"
#include "newer_abi.h"

typedef struct {
    void *hwDev; void *hwDevLink; void *hwModule; int hwInstNum;
    char hwInstName[50], hwProfile[50], hwRevision[75];
    int hwType; void *hwIf; int hwInUse, hwSuspendInProgress;
    unsigned long osPageOffset; void *pmDev; void *pmControl; HANDLE hcomctrl;
    UINT32 *pci_state; struct { void *isr; void *devid; } irq_info;
} OS_DEVNODE;

extern HANDLE cnxthsf_7800205full_ComCtrl_Create(void);
extern COM_STATUS cnxthsf_7800205full_ComCtrl_Destroy(HANDLE);
extern COM_STATUS cnxthsf_7800205full_ComCtrl_Open(HANDLE);
extern COM_STATUS cnxthsf_7800205full_ComCtrl_Close(HANDLE);
extern COM_STATUS cnxthsf_7800205full_ComCtrl_Configure(HANDLE, COMCTRL_CONFIG_CODE, PVOID);
extern COM_STATUS cnxthsf_7800205full_ComCtrl_Control(HANDLE, COMCTRL_CONTROL_CODE, PVOID);
extern UINT32 cnxthsf_7800205full_ComCtrl_Read(HANDLE, void *, UINT32);
extern UINT32 cnxthsf_7800205full_ComCtrl_Write(HANDLE, void *, UINT32);
extern int HsfEngineInit(void);
extern void HsfEngineExit(void);
extern void newer_engine_lock(void);
extern void newer_engine_unlock(void);
extern void newer_time_advance(UINT32 samples);

static void event_cb(void *ref, UINT32 mask)
{
    (void)ref;
    if (getenv("HSF_TRACE")) fprintf(stderr, "[hsf-new:event] 0x%x\n", mask);
}

static int open_modem(HANDLE *out, OS_DEVNODE *node)
{
    memset(node, 0, sizeof(*node));
    node->hwInstNum = 0;       /* one blob instance in this process */
    node->hwType = 1;
    node->hwIf = GetNewBasic2Funcs();
    snprintf(node->hwInstName, sizeof(node->hwInstName), "PCI-0000:1023-0");
    snprintf(node->hwProfile, sizeof(node->hwProfile), "pcibasic2");
    snprintf(node->hwRevision, sizeof(node->hwRevision), "virtual");

    HANDLE h = cnxthsf_7800205full_ComCtrl_Create();
    if (!h) return -1;
    node->hcomctrl = h;
    int rc = cnxthsf_7800205full_ComCtrl_Configure(
        h, COMCTRL_CONFIG_DEVICE_ID, node);
    if (rc) return -2;
    PORT_EVENT_HANDLER ev = { node, event_cb };
    rc = cnxthsf_7800205full_ComCtrl_Configure(
        h, COMCTRL_CONFIG_EVENT_HANDLER, &ev);
    if (rc) return -3;
    char port_name[32];
    snprintf(port_name, sizeof(port_name), "ttyHSF0");
    rc = cnxthsf_7800205full_ComCtrl_Configure(
        h, COMCTRL_CONFIG_PORT_NAME, port_name);
    if (rc) return -4;
    rc = cnxthsf_7800205full_ComCtrl_Open(h);
    if (rc) return -5;
    rc = cnxthsf_7800205full_ComCtrl_Control(
        h, COMCTRL_CONTROL_INIT_STATE, NULL);
    if (rc) return -6;
    PORT_CONFIG pc = { 0xffffffffu, 115200, 0, 1, 0, 0, 0, 0, 0, 0,
                       0x11, 0x13, 0, 0 };
    rc = cnxthsf_7800205full_ComCtrl_Control(
        h, COMCTRL_CONTROL_PORTCONFIG, &pc);
    if (rc) return -7;
    rc = cnxthsf_7800205full_ComCtrl_Control(
        h, COMCTRL_CONTROL_SETDTR, NULL);
    if (rc) return -8;
    *out = h;
    return 0;
}

static void map_dmi(void)
{
    void *dmi = mmap((void *)0xe0000, 0x20000, PROT_READ | PROT_WRITE,
                     MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
    if (dmi == MAP_FAILED) {
        perror("mmap DMI window");
        _exit(1);
    }
    memcpy(dmi, "_DMI_", 5);
}

static void engine_write(HANDLE h, const char *s)
{
    const char *role = getenv("HSF_ROLE");

    newer_engine_lock();
    cnxthsf_7800205full_ComCtrl_Write(h, (void *)s, (UINT32)strlen(s));
    newer_engine_unlock();
    /* Both children share one log: name the sender, and print the command on a
     * line of its own so an interleaved write cannot hide it. */
    printf("[newer modem] %s >> %.*s\n", role ? role : "?",
           (int)strcspn(s, "\r\n"), s);
    fflush(stdout);
}

/*
 * Run length in 8 ms blocks.  The exchange stops at this many; each child
 * allows a margin so that the exchange, not a child, ends the run.  Shortening
 * it is what makes a statistically useful number of repeat runs affordable:
 * the call outcome is decided well before block 4000, and the rest of the
 * default 12000 is only there to leave room for a slow connect.
 */
static unsigned long run_blocks(void)
{
    const char *v = getenv("HSF_NEWER_BLOCKS");
    char *end;
    unsigned long n;

    if (!v || !*v) return 12000;
    n = strtoul(v, &end, 10);
    return (*end || !n) ? 12000 : n;
}

static int modem_child(int audio_fd, int ctl_fd, const char *role)
{
    char out[2048] = { 0 };
    int out_n = 0, connected = 0, payload_sent = 0, payload_seen = 0;
    int reply_sent = 0, reply_seen = 0;
    unsigned long blocks = 0;
    const int answer = strcmp(role, "answer") == 0;
    OS_DEVNODE node;
    HANDLE h = NULL;

    setvbuf(stdout, NULL, _IONBF, 0);
    setenv("HSF_ROLE", role, 1);
    map_dmi();
    hwloop_trace = getenv("HSF_TRACE") ? 1 : 0;
    if (HsfEngineInit() != 0) return 2;
    newer_engine_lock();
    int rc = open_modem(&h, &node);
    newer_engine_unlock();
    if (rc) {
        fprintf(stderr, "newer ComCtrl open failed: %d\n", rc);
        return 3;
    }

    newer_engine_lock();
    hwloop_force_offhook(0, 0);
    newer_engine_unlock();
    modemlink_init(audio_fd, ctl_fd, MODEMLINK_RAW);
    printf("[newer modem] pid %d role=%s\n", (int)getpid(), role);
    fflush(stdout);

    static const char *answer_init[] = {
        "ATE0\r", "ATM0\r", "ATW2\r", "AT+MR=1\r", "AT+ER=1\r",
        "AT+DR=1\r", "ATS0=1\r", NULL
    };
    static const char *orig_init[] = {
        "ATE0\r", "ATM0\r", "ATW2\r", "AT+MR=1\r", "AT+ER=1\r",
        "AT+DR=1\r", "ATX3\r", NULL
    };
    const char **init = answer ? answer_init : orig_init;
    int init_i = 0;

    while (modemlink_alive() && blocks < run_blocks() + 2000) {
        if (getenv("HSF_TRACE") && (blocks < 10 || (blocks % 100) == 0))
            fprintf(stderr, "[newer modem] %s tick %lu\n", role, blocks);
        newer_engine_lock();
        modemlink_service();
        newer_engine_unlock();
        newer_engine_lock();
        hwloop_tick();
        newer_time_advance(LINK_BLOCK_SAMPLES);
        UINT32 n = cnxthsf_7800205full_ComCtrl_Read(
            h, out + out_n, (UINT32)(sizeof(out) - 1 - out_n));
        newer_engine_unlock();
        if (n) {
            out_n += (int)n;
            out[out_n] = 0;
            fputs(out + out_n - (int)n, stdout);
            fflush(stdout);
            if (!connected && strstr(out, "CONNECT")) {
                connected = 1;
                link_send_ctl(ctl_fd, "CONNECT");
                printf("[newer modem] %s CONNECT\n", role);
                fflush(stdout);
            }
            if (connected && !payload_seen && answer &&
                strstr(out, "HSF-NEWER-DATA")) {
                payload_seen = 1;
                link_send_ctl(ctl_fd, "DATA-RECV");
                printf("[newer modem] %s DATA-RECV\n", role);
                fflush(stdout);
            }
            if (connected && !reply_seen && !answer &&
                strstr(out, "HSF-NEWER-REPLY")) {
                reply_seen = 1;
                link_send_ctl(ctl_fd, "DATA-REPLY");
                printf("[newer modem] %s DATA-REPLY\n", role);
                fflush(stdout);
            }
        }
        if (answer && payload_seen && !reply_sent) {
            engine_write(h, "HSF-NEWER-REPLY\r\n");
            reply_sent = 1;
        }
        if (modemlink_answer_req) {
            modemlink_answer_req = 0;
            engine_write(h, "ATA\r");
            /* The synthetic DAA has no physical relay; this is the feedback
             * the GPL hardware callback supplies after answer seizure. */
            newer_engine_lock();
            hwloop_force_offhook(0, 1);
            newer_engine_unlock();
        }
        if (modemlink_hangup_req) {
            modemlink_hangup_req = 0;
            engine_write(h, "ATH\r");
            newer_engine_lock();
            hwloop_force_offhook(0, 0);
            newer_engine_unlock();
        }
        if (init[init_i] && blocks >= (unsigned long)(init_i + 1) * 25)
            engine_write(h, init[init_i++]);
        if (!answer && !connected && !init[init_i] && blocks == 250) {
            newer_engine_lock();
            hwloop_force_offhook(0, 1);
            newer_engine_unlock();
            engine_write(h, "ATDT5551234\r");
        }
        if (!answer && connected && !payload_sent && blocks > 1500) {
            engine_write(h, "HSF-NEWER-DATA\r\n");
            payload_sent = 1;
        }
        blocks++;
    }

    int ok = connected && (answer ? payload_seen : reply_seen);
    printf("[newer modem] %s exit blocks=%lu connected=%d payload=%d reply=%d\n",
           role, blocks, connected, payload_seen, reply_seen);
    fflush(stdout);
    cnxthsf_7800205full_ComCtrl_Close(h);
    cnxthsf_7800205full_ComCtrl_Destroy(h);
    HsfEngineExit();
    close(audio_fd);
    close(ctl_fd);
    return ok ? 0 : 4;
}

/*
 * Channel model between the two lines -- PASSIVE BY DEFAULT.
 *
 * With no CHAN_* variable in the environment nothing is allocated and both
 * hooks below return immediately, so the exchange stays the plain lossless,
 * zero-delay cross-connect it has always been and earlier results stay
 * comparable. The model only exists once it is asked for.
 *
 * That default is deliberate rather than convenient. This exchange is used to
 * test the modem, and a channel that quietly imposes loss, delay or a frequency
 * response would make every failure ambiguous between the modem and the
 * harness. It is also the open question: `newer_mode.c` cross-connects with
 * zero propagation delay and no response at all, where the legacy `exchange.c`
 * that reached V.34 33600 has a line model, impairments, echo and drift, and
 * even the older in-process `pair.c` had one block of delay each way. So the
 * knobs need to exist, and they need to be off unless set.
 *
 * The objects, the environment names and the order of application are the ones
 * `exchange.c` already uses, so a channel described for one exchange means the
 * same thing in the other. Impairments and the line response are per DIRECTION
 * -- indexed by the sender -- while echo is per LINE, because it is a line's
 * own transmit coming back at it.
 */
static struct impair    *ch_imp[2];    /* what the sender's audio suffers   */
static struct linemodel *ch_line[2];   /* the sender's frequency response   */
static struct drift     *ch_drift[2];  /* the sender's clock offset         */
static struct echo      *ch_echo[2];   /* the listener's own reflection     */
static int               ch_active;

extern char **environ;

static void *ch_alloc(size_t n)
{
    void *p = calloc(1, n);
    if (!p) {
        fprintf(stderr, "[newer exchange] out of memory for channel model\n");
        _exit(1);
    }
    return p;
}

static void channel_init(void)
{
    for (char **e = environ; *e; e++)
        if (strncmp(*e, "CHAN_", 5) == 0) { ch_active = 1; break; }
    if (!ch_active) return;

    for (int i = 0; i < 2; i++) {
        char pfx[16];

        /* Heap: the delay/jitter ring makes this tens of kilobytes. */
        ch_imp[i] = ch_alloc(sizeof *ch_imp[i]);
        impair_init(ch_imp[i], LINK_RATE);
        impair_env(ch_imp[i], "CHAN_");
        snprintf(pfx, sizeof(pfx), "CHAN_L%d_", i);
        if (impair_env_overlay(ch_imp[i], pfx) > 0)
            printf("[newer exchange] modem %d TRANSMIT impaired by %s* "
                   "(asymmetric channel)\n", i, pfx);

        ch_echo[i] = ch_alloc(sizeof *ch_echo[i]);
        echo_init(ch_echo[i], LINK_RATE);
        echo_env(ch_echo[i], "CHAN_");
        if (echo_active(ch_echo[i]) && i == 0) {
            char d[128];
            echo_describe(ch_echo[i], d, sizeof(d));
            printf("[newer exchange] hybrid echo: %s\n", d);
        }

        if (getenv("CHAN_SMOOTH_PPM")) {
            /* Opposite signs: the two ends are offset from each other, not
             * both from some absolute reference. */
            double ppm = atof(getenv("CHAN_SMOOTH_PPM")) * (i ? -1.0 : 1.0);
            ch_drift[i] = ch_alloc(sizeof *ch_drift[i]);
            drift_init(ch_drift[i], LINK_RATE, ppm);
            if (i == 0)
                printf("[newer exchange] smooth clock offset: +/-%.1f ppm\n",
                       fabs(ppm));
        }

        if (getenv("CHAN_LINE")) {
            double tilt = getenv("CHAN_TILT") ? atof(getenv("CHAN_TILT")) : 0.0;
            ch_line[i] = ch_alloc(sizeof *ch_line[i]);
            /* CHAN_LINE names the curve: "vg204" for the original, anything
             * else for the one measured on this bench. */
            linemodel_curve(getenv("CHAN_LINE"));
            linemodel_init(ch_line[i], LINK_RATE, tilt);
            if (i == 0)
                printf("[newer exchange] line response: %s, tilt %.1f dB\n",
                       linemodel_curve_name(), tilt);
        }
    }
    printf("[newer exchange] channel model ACTIVE (CHAN_* set); "
           "unset every CHAN_* for the plain cross-connect\n");
    fflush(stdout);
}

/* Line `i` has just transmitted this block: the only thing that needs it is
 * that line's own echo history. */
static void channel_transmit(int i, const int16_t *tx)
{
    if (ch_echo[i]) echo_push(ch_echo[i], tx, LINK_BLOCK_SAMPLES);
}

/*
 * `rx` is what line `i` is about to hear, having been sent by `peer`. The order
 * is the physical one and matches exchange.c: the signal crosses the line,
 * picks up a clock offset and then impairments on the way, and finally the
 * listener's own hybrid reflection is mixed in at its end of all of it.
 */
static void channel_receive(int i, int peer, int16_t *rx)
{
    if (!ch_active) return;
    if (ch_line[peer])
        linemodel_process(ch_line[peer], rx, LINK_BLOCK_SAMPLES);
    if (ch_drift[peer]) {
        drift_push(ch_drift[peer], rx, LINK_BLOCK_SAMPLES);
        drift_pull(ch_drift[peer], rx, LINK_BLOCK_SAMPLES);
    }
    if (ch_imp[peer] && impair_active(ch_imp[peer]))
        impair_process(ch_imp[peer], rx, LINK_BLOCK_SAMPLES);
    if (ch_echo[i] && echo_active(ch_echo[i]))
        echo_apply(ch_echo[i], rx, LINK_BLOCK_SAMPLES);
}

struct line {
    pid_t pid;
    int audio, ctl, offhook, dialled, connected, data, reply;
    unsigned long offhook_at;   /* block at which the line seized             */
    double phase[2];            /* dial tone                                  */
    double rb_phase[2];         /* ringback                                   */
    int16_t last[LINK_BLOCK_SAMPLES];
};

/*
 * Call progress is timed from the SEIZURE, not from the caller's audio.
 *
 * `dialled` is a misleading name for what it detects. This originator emits no
 * DTMF at all: instrumenting the exchange shows its first non-zero block
 * arriving anywhere between 565 and 4981 blocks after ATDT -- 4 to 40 seconds
 * -- and sometimes not at all within a run. What that flag catches is the modem
 * starting its calling tone, long after any digits would have gone out.
 *
 * So there are no digits for the callee to overhear, and nothing in the audio
 * marks the end of dialling. Waiting for it only adds delay to a call that is
 * already slow. Ringing on a fixed interval after the line goes off-hook covers
 * the dialling a real caller would have done, and does not depend on the modem
 * transmitting anything first.
 */
static unsigned long env_blocks(const char *name, unsigned long dflt)
{
    const char *v = getenv(name);
    char *end;
    unsigned long n;

    if (!v || !*v) return dflt;
    n = strtoul(v, &end, 10);
    return *end ? dflt : n;
}

static int nonzero(const int16_t *p)
{
    for (unsigned i = 0; i < LINK_BLOCK_SAMPLES; i++) if (p[i]) return 1;
    return 0;
}

/*
 * Ringback, as the calling party hears it while the exchange rings the callee:
 * 400 + 450 Hz on the UK cadence, 0.4 s on, 0.2 s off, 0.4 s on, 2.0 s off.
 *
 * Neither legacy exchange models this -- pair.c says so outright, "no ringback
 * modelled" -- so it is not what separates them from this one. It is here
 * because a caller that has seized the line and hears digital silence is the
 * one state a real exchange never presents. HSF_RINGBACK=0 silences the tone
 * while keeping the timing, so the two can be told apart.
 */
static void ringback(struct line *l, int16_t *p, unsigned long since)
{
    const double a = 2.0 * M_PI * 400.0 / LINK_RATE;
    const double b = 2.0 * M_PI * 450.0 / LINK_RATE;
    /* Cadence in blocks: 50 on, 25 off, 50 on, 250 off = 3.0 s. */
    unsigned long ph = since % 375;
    int on = (ph < 50 || (ph >= 75 && ph < 125))
             && env_blocks("HSF_RINGBACK", 1);

    for (unsigned i = 0; i < LINK_BLOCK_SAMPLES; i++) {
        p[i] = on ? (int16_t)(5000.0 * (sin(l->rb_phase[0]) + sin(l->rb_phase[1])))
                  : 0;
        l->rb_phase[0] += a; l->rb_phase[1] += b;
        if (l->rb_phase[0] > 2 * M_PI) l->rb_phase[0] -= 2 * M_PI;
        if (l->rb_phase[1] > 2 * M_PI) l->rb_phase[1] -= 2 * M_PI;
    }
}

static void dialtone(struct line *l, int16_t *p)
{
    const double a = 2.0 * M_PI * 350.0 / LINK_RATE;
    const double b = 2.0 * M_PI * 440.0 / LINK_RATE;
    for (unsigned i = 0; i < LINK_BLOCK_SAMPLES; i++) {
        p[i] = (int16_t)(5000.0 * (sin(l->phase[0]) + sin(l->phase[1])));
        l->phase[0] += a; l->phase[1] += b;
        if (l->phase[0] > 2 * M_PI) l->phase[0] -= 2 * M_PI;
        if (l->phase[1] > 2 * M_PI) l->phase[1] -= 2 * M_PI;
    }
}

static int spawn_line(struct line *l, const char *self, const char *role)
{
    int a[2], c[2];
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, a) ||
        socketpair(AF_UNIX, SOCK_STREAM, 0, c)) return -1;
    pid_t pid = fork();
    if (pid < 0) return -1;
    if (!pid) {
        char as[16], cs[16];
        close(a[1]); close(c[1]);
        snprintf(as, sizeof(as), "%d", a[0]);
        snprintf(cs, sizeof(cs), "%d", c[0]);
        execl(self, self, "newer-modem", as, cs, role, (char *)NULL);
        _exit(127);
    }
    close(a[0]); close(c[0]);
    memset(l, 0, sizeof(*l));
    l->pid = pid; l->audio = a[1]; l->ctl = c[1];
    return 0;
}

static void service_ctl(struct line *l, int i)
{
    char msg[64];
    while (link_poll_ctl(l->ctl, msg, sizeof(msg))) {
        if (!strcmp(msg, LINK_MSG_OFFHOOK)) l->offhook = 1;
        else if (!strcmp(msg, LINK_MSG_ONHOOK)) {
            l->offhook = 0; l->dialled = 0;
        } else if (!strcmp(msg, "CONNECT")) {
            l->connected = 1;
            printf("[newer exchange] line %d CONNECT\n", i);
        } else if (!strcmp(msg, "DATA-RECV")) {
            l->data = 1;
            printf("[newer exchange] line %d DATA-RECV\n", i);
        } else if (!strcmp(msg, "DATA-REPLY")) {
            l->reply = 1;
            printf("[newer exchange] line %d DATA-REPLY\n", i);
        }
        fflush(stdout);
    }
}

static int newer_exchange(const char *self)
{
    struct line l[2];
    setvbuf(stdout, NULL, _IONBF, 0);
    signal(SIGPIPE, SIG_IGN);
    channel_init();
    if (spawn_line(&l[0], self, "originate") ||
        spawn_line(&l[1], self, "answer")) return 1;
    printf("[newer exchange] line 0 pid %d, line 1 pid %d\n",
           (int)l[0].pid, (int)l[1].pid);
    fflush(stdout);

    int16_t tx[2][LINK_BLOCK_SAMPLES], rx[2][LINK_BLOCK_SAMPLES];
    struct timespec next;
    clock_gettime(CLOCK_MONOTONIC, &next);
    const long block_ns = (1000000000L / LINK_RATE) * LINK_BLOCK_SAMPLES;
    unsigned long blocks = 0;
    const unsigned long max_blocks = run_blocks();
    /* Dial tone for this long after seizure, then ringback for this long before
     * the callee picks up. The defaults put the answer near where the previous
     * fixed block-300 rule put it. */
    const unsigned long ring_delay = env_blocks("HSF_RING_DELAY_BLOCKS", 50);
    const unsigned long ringback_blocks = env_blocks("HSF_RINGBACK_BLOCKS", 50);
    int answered = 0;

    while (blocks < max_blocks && (!l[1].data || !l[0].reply)) {
        if (getenv("HSF_TRACE") && (blocks < 10 || (blocks % 100) == 0))
            fprintf(stderr, "[newer exchange] read block %lu\n", blocks);
        for (int i = 0; i < 2; i++)
            if (link_read_all(l[i].audio, tx[i], LINK_BLOCK_BYTES) < 0)
                goto done;
        for (int i = 0; i < 2; i++) {
            service_ctl(&l[i], i);
            if (l[i].offhook && !l[i].offhook_at) l[i].offhook_at = blocks;
            if (!l[i].offhook) l[i].offhook_at = 0;
            if (l[i].offhook && nonzero(tx[i])) l[i].dialled = 1;
            memcpy(l[i].last, tx[i], sizeof(tx[i]));
            channel_transmit(i, tx[i]);
        }
        for (int i = 0; i < 2; i++) {
            int peer = i ^ 1;
            unsigned long seized = l[i].offhook_at ? blocks - l[i].offhook_at : 0;

            if (l[i].offhook && l[peer].offhook) {
                /* Answered: both ends cut through together. */
                memcpy(rx[i], l[peer].last, sizeof(rx[i]));
                channel_receive(i, peer, rx[i]);
            } else if (l[i].offhook && seized < ring_delay) {
                /* Seized, dialling: the exchange offers dial tone. */
                dialtone(&l[i], rx[i]);
            } else if (l[i].offhook) {
                /* Dialled, callee not yet off-hook: the caller hears ringback. */
                ringback(&l[i], rx[i], seized - ring_delay);
            } else {
                /* On-hook: nothing. The callee is on-hook throughout the
                 * caller's dialling, so it never hears any of it. */
                memset(rx[i], 0, sizeof(rx[i]));
            }
        }
        /* Ring the callee once the caller's dialling interval has elapsed. */
        if (!l[1].offhook && l[0].offhook_at &&
            blocks - l[0].offhook_at >= ring_delay && (blocks % 24) == 0)
            link_send_ctl(l[1].ctl, LINK_MSG_RING);
        if (!answered && l[0].offhook_at &&
            blocks - l[0].offhook_at >= ring_delay + ringback_blocks) {
            link_send_ctl(l[1].ctl, LINK_MSG_ANSWER);
            answered = 1;
        }
        for (int i = 0; i < 2; i++)
            if (link_write_all(l[i].audio, rx[i], LINK_BLOCK_BYTES) < 0)
                goto done;
        if (getenv("HSF_TRACE") && (blocks < 10 || (blocks % 100) == 0))
            fprintf(stderr, "[newer exchange] wrote block %lu\n", blocks);
        blocks++;
        next.tv_nsec += block_ns;
        while (next.tv_nsec >= 1000000000L) {
            next.tv_nsec -= 1000000000L; next.tv_sec++;
        }
        clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &next, NULL);
    }
done:
    printf("[newer exchange] blocks=%lu connect=%d/%d data=%d/%d reply=%d/%d\n",
           blocks, l[0].connected, l[1].connected, l[0].data, l[1].data,
           l[0].reply, l[1].reply);
    for (int i = 0; i < 2; i++) {
        close(l[i].audio); close(l[i].ctl);
        kill(l[i].pid, SIGTERM);
    }
    int status[2];
    for (int i = 0; i < 2; i++) waitpid(l[i].pid, &status[i], 0);
    return (l[0].connected && l[1].connected && l[1].data && l[0].reply)
         ? 0 : 5;
}

int main(int argc, char **argv)
{
    if (argc == 5 && !strcmp(argv[1], "newer-modem"))
        return modem_child(atoi(argv[2]), atoi(argv[3]), argv[4]);
    if (argc == 2 && !strcmp(argv[1], "newer-exchange"))
        return newer_exchange(argv[0]);
    fprintf(stderr, "usage: %s newer-exchange\n", argv[0]);
    return 2;
}
