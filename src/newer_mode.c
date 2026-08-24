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

#include "hwloop.h"
#include "link.h"
#include "modemlink.h"
#include "newer_abi.h"

#ifndef HSF_SYM_PREFIX
#define HSF_SYM_PREFIX cnxthsf_7800205full_
#endif
#define CAT(a, b) CAT1(a, b)
#define CAT1(a, b) a##b
#define F(x) CAT(HSF_SYM_PREFIX, x)

typedef struct {
    void *hwDev; void *hwDevLink; void *hwModule; int hwInstNum;
    char hwInstName[50], hwProfile[50], hwRevision[75];
    int hwType; void *hwIf; int hwInUse, hwSuspendInProgress;
    unsigned long osPageOffset; void *pmDev; void *pmControl; HANDLE hcomctrl;
    UINT32 *pci_state; struct { void *isr; void *devid; } irq_info;
} OS_DEVNODE;

extern HANDLE F(ComCtrl_Create)(void);
extern COM_STATUS F(ComCtrl_Destroy)(HANDLE);
extern COM_STATUS F(ComCtrl_Open)(HANDLE);
extern COM_STATUS F(ComCtrl_Close)(HANDLE);
extern COM_STATUS F(ComCtrl_Configure)(HANDLE, COMCTRL_CONFIG_CODE, PVOID);
extern COM_STATUS F(ComCtrl_Control)(HANDLE, COMCTRL_CONTROL_CODE, PVOID);
extern UINT32 F(ComCtrl_Read)(HANDLE, void *, UINT32);
extern UINT32 F(ComCtrl_Write)(HANDLE, void *, UINT32);
extern int HsfEngineInit(void);
extern void HsfEngineExit(void);
extern void newer_engine_lock(void);
extern void newer_engine_unlock(void);
extern void newer_time_advance(UINT32 samples);

/* The synthetic DAA has no relay, so the harness forces the hook state. That
 * also means the engine's own seizure path, if it has one, never has to work.
 * HSF_NO_FORCE_OFFHOOK=1 removes the crutch to find out whether it does. */
static int force_offhook_enabled(void)
{
    const char *v = getenv("HSF_NO_FORCE_OFFHOOK");
    return !(v && atoi(v));
}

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

    HANDLE h = F(ComCtrl_Create)();
    if (!h) return -1;
    node->hcomctrl = h;
    int rc = F(ComCtrl_Configure)(
        h, COMCTRL_CONFIG_DEVICE_ID, node);
    if (rc) return -2;
    PORT_EVENT_HANDLER ev = { node, event_cb };
    rc = F(ComCtrl_Configure)(
        h, COMCTRL_CONFIG_EVENT_HANDLER, &ev);
    if (rc) return -3;
    char port_name[32];
    snprintf(port_name, sizeof(port_name), "ttyHSF0");
    rc = F(ComCtrl_Configure)(
        h, COMCTRL_CONFIG_PORT_NAME, port_name);
    if (rc) return -4;
    rc = F(ComCtrl_Open)(h);
    if (rc) return -5;
    rc = F(ComCtrl_Control)(
        h, COMCTRL_CONTROL_INIT_STATE, NULL);
    if (rc) return -6;
    PORT_CONFIG pc = { 0xffffffffu, 115200, 0, 1, 0, 0, 0, 0, 0, 0,
                       0x11, 0x13, 0, 0 };
    rc = F(ComCtrl_Control)(
        h, COMCTRL_CONTROL_PORTCONFIG, &pc);
    if (rc) return -7;
    rc = F(ComCtrl_Control)(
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
    F(ComCtrl_Write)(h, (void *)s, (UINT32)strlen(s));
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
    /*
     * HSF_AT_EXTRA appends semicolon-separated AT commands to the setup
     * sequence, for asking the modem what it thinks it is rather than
     * inferring it from a call. e.g. HSF_AT_EXTRA='AT+MS?;AT+MS=?;ATI3'
     */
    static const char *init_buf[24];
    const char **init = answer ? answer_init : orig_init;
    int init_i = 0;
    {
        const char *ex = getenv("HSF_AT_EXTRA");
        int n = 0;
        while (init[n] && n < 16) { init_buf[n] = init[n]; n++; }
        if (ex && *ex) {
            /* Copy each command out with its own CR. Terminating in place would
             * write the CR over the separator and the NUL over the first byte
             * of the next command, quietly corrupting everything after the
             * first one. */
            static char cmds[22][40];
            const char *p = ex;
            while (*p && n < 22) {
                const char *e = strchr(p, ';');
                size_t l = e ? (size_t)(e - p) : strlen(p);
                if (l && l < sizeof(cmds[0]) - 2) {
                    memcpy(cmds[n], p, l);
                    cmds[n][l] = '\r';
                    cmds[n][l + 1] = 0;
                    init_buf[n] = cmds[n];
                    n++;
                }
                if (!e) break;
                p = e + 1;
            }
        }
        init_buf[n] = NULL;
        init = init_buf;
    }

    while (modemlink_alive() && blocks < run_blocks() + 2000) {
        if (getenv("HSF_TRACE") && (blocks < 10 || (blocks % 100) == 0))
            fprintf(stderr, "[newer modem] %s tick %lu\n", role, blocks);
        newer_engine_lock();
        modemlink_service();
        hwloop_capture();
        newer_engine_unlock();
        /* The peer round trip is the pacing: it blocks for almost the whole
         * 8 ms block. Holding the engine lock across it leaves the blob's own
         * periodic worker -- which is how the engine posts and drains its
         * work -- only the nanoseconds between this unlock and the next lock
         * in which to get in, and an unfair mutex means it usually does not.
         * See docs/timing-investigation.md. */
        hwloop_exchange();
        newer_engine_lock();
        hwloop_deliver();
        newer_time_advance(LINK_BLOCK_SAMPLES);
        UINT32 n = F(ComCtrl_Read)(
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
            if (force_offhook_enabled()) hwloop_force_offhook(0, 1);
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
            if (force_offhook_enabled()) hwloop_force_offhook(0, 1);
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
    F(ComCtrl_Close)(h);
    F(ComCtrl_Destroy)(h);
    HsfEngineExit();
    close(audio_fd);
    close(ctl_fd);
    return ok ? 0 : 4;
}

struct line {
    pid_t pid;
    int audio, ctl, offhook, dialled, connected, data, reply;
    double phase[2];
    int16_t last[LINK_BLOCK_SAMPLES];
};

static int nonzero(const int16_t *p)
{
    for (unsigned i = 0; i < LINK_BLOCK_SAMPLES; i++) if (p[i]) return 1;
    return 0;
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
    if (spawn_line(&l[0], self, "originate") ||
        spawn_line(&l[1], self, "answer")) return 1;
    printf("[newer exchange] line 0 pid %d, line 1 pid %d\n",
           (int)l[0].pid, (int)l[1].pid);
    fflush(stdout);

    int16_t tx[2][LINK_BLOCK_SAMPLES], rx[2][LINK_BLOCK_SAMPLES];
    struct timespec next;
    clock_gettime(CLOCK_MONOTONIC, &next);
    /*
     * Real-time period of one block. The default is the native rate --
     * 128 samples at 16 kHz is 8 ms -- but it is the one knob that changes how
     * much wall-clock time the blob's wall-clock timers see per block of audio
     * without touching anything else, so HSF_BLOCK_US makes it settable for
     * the experiment described in docs/timing-investigation.md.
     */
    const char *bus = getenv("HSF_BLOCK_US");
    long block_us = bus && atol(bus) > 0
                  ? atol(bus)
                  : (1000000L / LINK_RATE) * LINK_BLOCK_SAMPLES;
    const long block_ns = block_us * 1000L;
    unsigned long blocks = 0;
    const unsigned long max_blocks = run_blocks();
    int answered = 0;

    while (blocks < max_blocks && (!l[1].data || !l[0].reply)) {
        if (getenv("HSF_TRACE") && (blocks < 10 || (blocks % 100) == 0))
            fprintf(stderr, "[newer exchange] read block %lu\n", blocks);
        for (int i = 0; i < 2; i++)
            if (link_read_all(l[i].audio, tx[i], LINK_BLOCK_BYTES) < 0)
                goto done;
        for (int i = 0; i < 2; i++) {
            service_ctl(&l[i], i);
            if (l[i].offhook && nonzero(tx[i])) l[i].dialled = 1;
            memcpy(l[i].last, tx[i], sizeof(tx[i]));
        }
        for (int i = 0; i < 2; i++) {
            int peer = i ^ 1;
            if (l[i].offhook && l[peer].offhook)
                memcpy(rx[i], l[peer].last, sizeof(rx[i]));
            else if (l[i].offhook && !l[i].dialled)
                dialtone(&l[i], rx[i]);
            else
                memset(rx[i], 0, sizeof(rx[i]));
        }
        if (!l[1].offhook && l[0].offhook && l[0].dialled &&
            (blocks % 24) == 0)
            link_send_ctl(l[1].ctl, LINK_MSG_RING);
        if (!answered && blocks >= 300 && l[0].dialled) {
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
