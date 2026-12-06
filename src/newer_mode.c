#define _GNU_SOURCE

/*
 * Process harness for the newer hsfmodem engine.
 *
 * The newer object contains process-global state.  A call therefore has the
 * same shape as the old hsfuser exchange: this executable is the exchange,
 * and it forks one child per modem.  Each child initialises exactly one
 * HsfEngine. The built-in exchange uses raw PCM and a scripted smoke test.
 * The standalone modem uses D-modem audio frames and lets the external
 * bench own AT setup, dialing and data transfer over a separate byte stream.
 */
#include <errno.h>
#include <limits.h>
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

#define F(x) HSF_ENGINE_SYMBOL(x)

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
extern int  newer_engine_lock_timeout(unsigned ms);

/* HSF_STEPTRACE names the last engine call entered while the engine lock is
 * held, so a stall inside one of them can be attributed without a debugger. */
static int step_trace_on(void)
{
    static int on = -1;
    if (on < 0) on = getenv("HSF_STEPTRACE") ? 1 : 0;
    return on;
}
#define STEP(name) do { if (step_trace_on()) { \
        fprintf(stderr, "[hsf-new:step] role=%s %s\n", \
                getenv("HSF_ROLE") ? getenv("HSF_ROLE") : "?", (name)); \
        fflush(stderr); } } while (0)
extern void newer_diag_setup(void);
extern void newer_diag_poll(void);
extern void newer_state_poll(void);
extern unsigned long newer_block_no;   /* shared time base: see newer_services.c */
extern int newer_in_data_mode(void);
extern int newer_in_v34_echo_training(void);
extern int newer_modem_ready(void);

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
static unsigned long env_blocks(const char *name, unsigned long dflt)
{
    const char *v = getenv(name);
    char *end;
    unsigned long n;

    if (!v || !*v) return dflt;
    n = strtoul(v, &end, 10);
    return *end ? dflt : n;
}

static unsigned long run_blocks(void)
{
    const char *v = getenv("HSF_NEWER_BLOCKS");
    char *end;
    unsigned long n;

    if (!v || !*v) return 12000;
    n = strtoul(v, &end, 10);
    return (*end || !n) ? 12000 : n;
}

/* Hold bytes across partial writes in either direction. Socket I/O must
 * never hold up the engine lock or consume the next audio tick. */
struct dte_buffer {
    unsigned char data[512];
    unsigned count;
};

struct dte_link {
    int fd;
    struct dte_buffer to_engine;
    struct dte_buffer to_host;
};

static void dte_consumed(struct dte_buffer *buffer, unsigned count)
{
    buffer->count -= count;
    memmove(buffer->data, buffer->data + count, buffer->count);
}

/* Called with the engine locked; return 0 on progress or backpressure, 1
 * on orderly peer shutdown, and -1 on failure (with errno set). */
static int pump_dte(HANDLE h, struct dte_link *dte)
{
    struct dte_buffer *input = &dte->to_engine;
    struct dte_buffer *output = &dte->to_host;

    if (!input->count) {
        ssize_t n = recv(dte->fd, input->data, sizeof(input->data), MSG_DONTWAIT);
        if (n == 0) return 1;
        if (n < 0 && errno != EAGAIN && errno != EINTR) return -1;
        if (n > 0) input->count = (unsigned)n;
    }
    if (input->count) {
        unsigned n = F(ComCtrl_Write)(h, input->data, input->count);
        if (n > input->count) {
            fprintf(stderr, "newer modem: ComCtrl_Write returned %u for %u bytes\n",
                    n, input->count);
            errno = EIO;
            return -1;
        }
        dte_consumed(input, n);
    }
    if (!output->count) {
        output->count = F(ComCtrl_Read)(h, output->data, sizeof(output->data));
        if (output->count > sizeof(output->data)) {
            fprintf(stderr, "newer modem: ComCtrl_Read returned %u for a %zu-byte buffer\n",
                    output->count, sizeof(output->data));
            errno = EIO;
            return -1;
        }
    }
    if (output->count) {
        ssize_t n = send(dte->fd, output->data, output->count,
                         MSG_DONTWAIT | MSG_NOSIGNAL);
        if (n < 0 && errno != EAGAIN && errno != EINTR) return -1;
        if (n > 0) dte_consumed(output, (unsigned)n);
    }
    return 0;
}

/* The built-in exchange already paces raw audio. With framed audio, the
 * child owns the 8 ms cadence unless modemlink is waiting for frame replies. */
static void pace_audio_block(struct timespec *deadline)
{
    deadline->tv_nsec += 1000000000L / (LINK_RATE / LINK_BLOCK_SAMPLES);
    if (deadline->tv_nsec >= 1000000000L) {
        deadline->tv_nsec -= 1000000000L;
        deadline->tv_sec++;
    }
    while (clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, deadline, NULL) == EINTR)
        ;
}

static void service_line_requests(HANDLE h)
{
    if (modemlink_answer_req) {
        modemlink_answer_req = 0;
        engine_write(h, "ATA\r");
        /* Supply the relay feedback if the bench requests forced seizure. */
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
}

/* The external DTE owns the commands and payload. A negative fd selects the
 * existing exchange's scripted smoke test instead. */
static int modem_child(int audio_fd, int ctl_fd, const char *role, int dte_fd)
{
    char out[2048] = { 0 };
    int out_n = 0, connected = 0, payload_sent = 0, payload_seen = 0;
    int reply_sent = 0, reply_seen = 0, answered_on_ring = 0, ring_codes = 0;
    unsigned long blocks = 0, poll_missed = 0, cap_missed = 0;
    const int answer = strcmp(role, "answer") == 0;
    const int standalone = dte_fd >= 0;
    struct dte_link dte = { .fd = dte_fd };
    struct timespec next;
    int dte_status = 0;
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

    newer_diag_setup();
    newer_engine_lock();
    hwloop_force_offhook(0, 0);
    newer_engine_unlock();
    /* Ring delivery happens in this process, so the gate belongs here. */
    hwloop_set_ring_gate(newer_modem_ready);
    modemlink_init(audio_fd, ctl_fd, standalone ? MODEMLINK_DMFRAME : MODEMLINK_RAW);
    /* The originator's Phase 3 has the quiet return interval used to train
     * the filter. Only enable it on the standalone path to an external line. */
    const char *echo_option = getenv("HSF_RX_ECHO_CANCEL");
    const int cancel_line_echo = standalone && !answer &&
                                 echo_option && strcmp(echo_option, "1") == 0;
    if (cancel_line_echo)
        modemlink_enable_line_echo();
    const int pace = modemlink_self_paced();
    if (pace) clock_gettime(CLOCK_MONOTONIC, &next);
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
        /* Role-specific overrides, so the two ends can be configured
         * differently -- which is how you tell a tone that is not generated
         * from a tone that is not recognised. */
        const char *ex = getenv(answer ? "HSF_AT_EXTRA_ANSWER"
                                       : "HSF_AT_EXTRA_ORIGINATE");
        if (!ex || !*ex) ex = getenv("HSF_AT_EXTRA");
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

    const unsigned long block_limit = run_blocks() + 2000;
    while (modemlink_alive() && blocks < block_limit) {
        if (getenv("HSF_TRACE") && (blocks < 10 || (blocks % 100) == 0))
            fprintf(stderr, "[newer modem] %s tick %lu\n", role, blocks);
        /*
         * Publish the block counter for the trace lines.  The parent is a
         * barrier -- it reads one block from each child before writing one to
         * each -- so this counter is the only quantity the two child PROCESSES
         * share.  Every t= in the traces is relative to a per-process,
         * per-stream static origin and cannot be compared across either.
         */
        newer_block_no = blocks;
        /* How many blocks the state poll was skipped for: the quantisation
         * bound on every block number in the trace. */
        if ((blocks % 500) == 0 && getenv("HSF_STATE_TRACE"))
            fprintf(stderr, "[hsf-new:pollmiss] role=%s blk=%lu missed=%lu capmissed=%lu\n",
                    role, blocks, poll_missed, cap_missed);
        /*
         * Time-bounded like the second region below.  Both must be, or the
         * pump merely swaps one blocking acquire for the other: a miss on the
         * second lock loops straight back into this one, and the audio stops
         * exactly as before.
         */
        /*
         * Longer bound than the second region (50 ms rather than 2 ms).
         *
         * This region contains hwloop_capture(), which writes the WAV. A miss
         * here does not just cost a block of engine work, it silently drops a
         * block of the RECORDING -- and a capture with holes in it is a
         * diagnostic that lies. At 2 ms the originator lost 87 % of its audio
         * under the sample clock (13.1 % captured, 17374 blocks skipped),
         * which read as the child dying 20 s into a 159 s call.
         *
         * Still bounded, because blocking indefinitely is what deadlocked the
         * harness in the first place; 50 ms is far longer than any observed
         * callback (dur_mean under 0.01 ms) while still guaranteeing progress.
         */
        if (newer_engine_lock_timeout(50)) {
            STEP("modemlink_service"); modemlink_service();
            /* Sample the blob's state under its lock, then hand a plain
             * training flag to the transport, which runs outside that lock. */
            if (cancel_line_echo)
                modemlink_set_echo_training(newer_in_v34_echo_training());
            STEP("hwloop_capture");    hwloop_capture();
            STEP("cap-done");
            newer_engine_unlock();
        } else {
            STEP("cap-skipped");
            /* The transport can repeat the staged TX block while the lock
             * is busy. Keep the current estimate, and resume adaptation
             * once a fresh block and its training state are available. */
            if (cancel_line_echo)
                modemlink_set_echo_training(0);
            /* A miss here drops a block of the WAV, which SHIFTS every later
             * sample in that child's capture relative to the other child's.
             * The two files are then not on a common timebase and comparing
             * them sample-for-sample silently reports a delay that is not
             * there -- so count the drops and report them with the poll
             * misses. */
            cap_missed++;
        }
        /* The peer round trip is the pacing: it blocks for almost the whole
         * 8 ms block. Holding the engine lock across it leaves the blob's own
         * periodic worker -- which is how the engine posts and drains its
         * work -- only the nanoseconds between this unlock and the next lock
         * in which to get in, and an unfair mutex means it usually does not.
         * See docs/timing-investigation.md. */
        hwloop_exchange();
        /*
         * A block of audio has now crossed the line, so this is when time
         * passes -- and it must be recorded OUTSIDE the engine lock.
         *
         * With HSF_TIMER_CLOCK=sample the engine's clock advances only from
         * here. Calling this while holding the engine lock deadlocks the
         * child: the timer thread dispatches the engine callback holding that
         * lock, the callback blocks inside the engine waiting for time to
         * pass, and time cannot pass because advancing it needs the lock the
         * callback is holding. Both threads then sit in futex_do_wait for
         * ever, with the RX symbol counter frozen mid-training.
         *
         * Wall-clock mode never hit this because the host clock ticks no
         * matter who holds which lock. Tying time to the audio removes that
         * independent source, so the advance has to stay out here.
         */
        newer_time_advance(LINK_BLOCK_SAMPLES);
        if (pace)
            pace_audio_block(&next);
        /*
         * Time-bounded: see newer_engine_lock_timeout().  If the engine's own
         * worker callback is blocked inside the engine holding this lock, the
         * pump must keep cycling -- exchanging audio and advancing the clock --
         * or the callback waits forever for time that only this loop can
         * produce.  Skipping the engine-side work for one block costs a poll
         * and one delivery; blocking here costs the whole call.
         */
        if (!newer_engine_lock_timeout(2)) {
            /* The state poll lives inside this region, so a miss delays every
             * [hsf-new:blk] line by a block.  Count them: the count bounds how
             * much of any measured lead/lag could be poll latency rather than
             * the engine. */
            poll_missed++;
            blocks++;
            continue;
        }
        STEP("diag_poll");
        if ((blocks % 25) == 0) newer_diag_poll();
        /* Recover the training states the OsStrnCpy hook cannot see: the
         * symbol-rate state machine discards its name, but both machines
         * maintain the live index at CTxV34+0xa14. */
        STEP("state_poll"); newer_state_poll();   /* every block (8 ms): Tx_E may be only a few ms */
        STEP("hwloop_deliver"); hwloop_deliver();
        if (standalone) {
            dte_status = pump_dte(h, &dte);
            newer_engine_unlock();
            if (dte_status != 0) {
                if (dte_status < 0) perror("newer modem DTE transfer");
                break;
            }
            service_line_requests(h);
            blocks++;
            continue;
        }
        STEP("ComCtrl_Read");
        UINT32 n = F(ComCtrl_Read)(
            h, out + out_n, (UINT32)(sizeof(out) - 1 - out_n));
        newer_engine_unlock();
        if (n) {
            const char *scan = out + out_n;
            out_n += (int)n;
            out[out_n] = 0;
            /* Count RING result codes in the bytes just read. */
            for (const char *q = scan; (q = strstr(q, "RING")) != NULL; q += 4)
                ring_codes++;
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
            /*
             * Keep the buffer drainable. out_n only ever grew, so once 2047
             * bytes of DTE output had accumulated the read length went to zero
             * and ComCtrl_Read was asked for nothing on every subsequent tick
             * -- the child stopped draining the modem permanently, and the
             * engine's DTE output backed up behind it. docs/running-tests.md
             * warns about exactly this for the legacy harness: a DTE that is
             * not read "fills the master buffers and stalls the DTE, which
             * looks exactly like a training failure".
             *
             * Compact instead, keeping a short tail so a token split across the
             * compaction is still matched.
             */
            if (out_n > (int)sizeof(out) - 256) {
                const int keep = 64;
                memmove(out, out + out_n - keep, (size_t)keep);
                out_n = keep;
                out[out_n] = 0;
            }
        }
        if (answer && payload_seen && !reply_sent) {
            engine_write(h, "HSF-NEWER-REPLY\r\n");
            reply_sent = 1;
        }
        /*
         * exchange.c rings but never sends ANSWER -- a real callee answers off
         * its own ring detector. The newer engine detects the rings but never
         * drives the DAA, so the harness still has to supply the seizure the
         * synthetic relay cannot, exactly as it does for the ANSWER verb.
         *
         * Trigger on the engine's RING RESULT CODE, not on raw ring pulses.
         * modemlink_rings counts every pulse the exchange sends, one per 24 ms,
         * so answering on two of those seizes the line 48 ms after the caller
         * goes off-hook -- while it is still dialling, which is the same fault
         * that made the answer tone inaudible on the other exchange. The engine
         * only emits "RING" once its detector has seen a burst and seen it
         * stop, which is what ATS0 counts and is seconds later.
         */
        if (answer && !answered_on_ring && ring_codes >= (int)env_blocks("HSF_ANSWER_RINGS", 2)) {
            answered_on_ring = 1;
            modemlink_answer_req = 1;
            printf("[newer modem] %s answering after %d RING\n", role, ring_codes);
            fflush(stdout);
        }
        service_line_requests(h);
        if (init[init_i] && blocks >= (unsigned long)(init_i + 1) * 25)
            engine_write(h, init[init_i++]);
        if (!answer && !connected && !init[init_i] && blocks == 250) {
            newer_engine_lock();
            if (force_offhook_enabled()) hwloop_force_offhook(0, 1);
            newer_engine_unlock();
            /*
             * Dial the shortest string that still places a call.  The far end
             * answers on ring, which in this harness happens while the digits
             * are still going out: with a seven-digit number the originator is
             * still dialling at 8.06 s while the answerer's ANSam runs from
             * 6.08 s, so the V.8 invitation is missed and both fall back to
             * V.22bis.  HSF_DIAL sets the string; empty means blind dial with
             * no DTMF at all.
             */
            {
                const char *num = getenv("HSF_DIAL");
                char cmd[64];
                if (!num) num = "1";
                snprintf(cmd, sizeof(cmd), "ATDT%s\r", num);
                engine_write(h, cmd);
            }
        }
        /*
         * The originator reaches data mode internally (Tx_Data) but never
         * reports CONNECT to its DTE, so gating the payload on `connected`
         * means no DTE data ever reaches the modem while it is in data mode --
         * and both ends retrain out of data mode about a second after entering
         * it.  HSF_FORCE_DATA drops the `connected` gate and lets BOTH sides
         * send, to test whether having traffic to carry keeps them there.
         */
        {
            const char *fd = getenv("HSF_FORCE_DATA");
            int force = fd && atoi(fd);
            /* Gate on the engine actually being in Tx_Data rather than on a
             * block count: writing to the DTE while the modem is still in
             * command or training mode disrupts it (connect drops to 0/0). */
            int may = force ? newer_in_data_mode()
                            : (!answer && connected && blocks > 1500);
            if (may && !payload_sent) {
                engine_write(h, answer ? "HSF-NEWER-ANSW\r\n"
                                       : "HSF-NEWER-DATA\r\n");
                payload_sent = 1;
            }
        }
        blocks++;
    }

    int ok = connected && (answer ? payload_seen : reply_seen);
    if (standalone) {
        printf("[newer modem] %s exit blocks=%lu poll_missed=%lu capture_missed=%lu\n",
               role, blocks, poll_missed, cap_missed);
    } else {
        printf("[newer modem] %s exit blocks=%lu connected=%d payload=%d reply=%d "
               "poll_missed=%lu\n",
               role, blocks, connected, payload_seen, reply_seen, poll_missed);
    }
    fflush(stdout);
    F(ComCtrl_Close)(h);
    F(ComCtrl_Destroy)(h);
    HsfEngineExit();
    close(audio_fd);
    close(ctl_fd);
    if (standalone) {
        close(dte_fd);
        return dte_status < 0 ? 4 : 0;
    }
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
    /*
     * HSF_CHAN_OFF=1 forces the bit-exact 16 kHz loop regardless of any CHAN_*
     * that happens to be set, so "is it our channel model?" can be answered
     * without unsetting a dozen variables.  The transport is already
     * MODEMLINK_RAW -- our own 128-sample 16 kHz blocks, no resampling -- and
     * with this set the far end's Tx reaches this end's Rx unmodified.
     * Verified sample-exact from t=5 s (V.8 onward) in captures/latest.
     */
    if (getenv("HSF_CHAN_OFF")) return;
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
    unsigned long quiet;        /* consecutive silent blocks since dialling  */
    unsigned long dial_run;     /* consecutive voiced blocks, see voiced()   */
    int dial_done;              /* the digits have finished                  */
    double phase[2];
    int16_t last[LINK_BLOCK_SAMPLES];
};

static int nonzero(const int16_t *p)
{
    for (unsigned i = 0; i < LINK_BLOCK_SAMPLES; i++) if (p[i]) return 1;
    return 0;
}

/*
 * Dialling has to be told apart from the engine's off-hook click, which is a
 * SINGLE sample of value 20000 -- nonzero() cannot do it, and treating that
 * click as the start of dialling made the exchange ring immediately and the
 * far end answer roughly 1.5 s BEFORE the caller sent its digits.  A DTMF
 * digit runs about 100 ms (six blocks), so requiring a decently populated
 * block separates them with a wide margin.
 */
#define DIAL_MIN_SAMPLES 8
static int voiced(const int16_t *p)
{
    unsigned n = 0;
    for (unsigned i = 0; i < LINK_BLOCK_SAMPLES; i++)
        if (p[i] && ++n >= DIAL_MIN_SAMPLES) return 1;
    return 0;
}

static int peak(const int16_t *p)
{
    int m = 0;
    for (unsigned i = 0; i < LINK_BLOCK_SAMPLES; i++) {
        int v = p[i] < 0 ? -p[i] : p[i];
        if (v > m) m = v;
    }
    return m;
}

/*
 * Per-line transmit activity, seen from the exchange.
 *
 * "the answerer's burst is short" needs a measurement rather than a sampled
 * ring map: when each side starts transmitting, how continuously, at what
 * level, and when it stops. HSF_TXLOG=1 reports each stretch of blocks with
 * transmit, which is what distinguishes a modem pausing between handshake
 * segments from one that has stopped for good.
 */
struct txact {
    unsigned long blocks_tx, first, last, run_start;
    int run_active, run_peak, runs;
    /* Content of the current run: a zero-crossing frequency estimate, and
     * Goertzel energy at 2100 Hz, which is what an answer tone should be. */
    unsigned long zc, samples;
    double g2100;
    int    last_sign;
};

/* Goertzel power at f over one block, normalised per sample. */
static double goertzel(const int16_t *p, unsigned n, double f)
{
    double w = 2.0 * M_PI * f / LINK_RATE, c = 2.0 * cos(w);
    double s0 = 0, s1 = 0, s2 = 0;
    for (unsigned i = 0; i < n; i++) {
        s0 = p[i] / 32768.0 + c * s1 - s2;
        s2 = s1; s1 = s0;
    }
    return (s1 * s1 + s2 * s2 - c * s1 * s2) / n;
}

static void txact_update(struct txact *a, int i, const int16_t *tx,
                         unsigned long blocks, int log)
{
    int nz = nonzero(tx);

    if (nz) {
        int pk = peak(tx);
        a->g2100 += goertzel(tx, LINK_BLOCK_SAMPLES, 2100.0);
        for (unsigned k = 0; k < LINK_BLOCK_SAMPLES; k++) {
            int sg = tx[k] > 0 ? 1 : (tx[k] < 0 ? -1 : a->last_sign);
            if (sg && a->last_sign && sg != a->last_sign) a->zc++;
            if (sg) a->last_sign = sg;
        }
        a->samples += LINK_BLOCK_SAMPLES;
        a->blocks_tx++;
        if (!a->first) a->first = blocks;
        a->last = blocks;
        if (!a->run_active) {
            a->run_active = 1;
            a->run_start = blocks;
            a->run_peak = 0;
            a->zc = a->samples = 0; a->g2100 = 0;
        }
        if (pk > a->run_peak) a->run_peak = pk;
    } else if (a->run_active && blocks > a->last + 12) {
        /* A modulated carrier has zero crossings, so only a sustained gap --
         * about 100 ms -- ends a run. */
        a->run_active = 0;
        a->runs++;
        if (log) {
            printf("[newer exchange] line %d TX run %d: blocks %lu-%lu "
                   "(%.2f s) peak=%d ~%.0fHz g2100=%.4f\n",
                   i, a->runs, a->run_start, a->last,
                   (a->last - a->run_start + 1) * 0.008, a->run_peak,
                   a->samples ? (double)a->zc * LINK_RATE / (2.0 * a->samples) : 0.0,
                   a->blocks_tx ? a->g2100 / a->blocks_tx : 0.0);
            fflush(stdout);
        }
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

static unsigned long g_blocks;
static void service_ctl(struct line *l, int i)
{
    char msg[64];
    while (link_poll_ctl(l->ctl, msg, sizeof(msg))) {
        if (!strcmp(msg, LINK_MSG_OFFHOOK)) {
            l->offhook = 1;
            printf("[newer exchange] line %d OFF-HOOK at block %lu\n", i, g_blocks);
            fflush(stdout);
        } else if (!strcmp(msg, LINK_MSG_ONHOOK)) {
            l->offhook = 0; l->dialled = 0;
            printf("[newer exchange] line %d ON-HOOK at block %lu\n", i, g_blocks);
            fflush(stdout);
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
    /*
     * Real-time period of one block. The default is the native rate --
     * 128 samples at 16 kHz is 8 ms -- but it is the one knob that changes how
     * much wall-clock time the blob's wall-clock timers see per block of audio
     * without touching anything else, so HSF_BLOCK_US makes it settable for
     * the experiment described in docs/timing-investigation.md.
     */
    const char *bus = getenv("HSF_BLOCK_US");
    /*
     * Multiply before dividing.  1000000/16000 is 62.5, and integer division
     * truncated it to 62, giving 62*128 = 7936 us per block instead of 8000 --
     * so the exchange ran 0.8 % fast and the blob's wall-clock timers saw 0.8 %
     * less wall time per block of audio than real hardware would deliver.
     *
     * That is not cosmetic. At 8000 us the originator's receiver leaves E_DET
     * for the first time, and the retrain cycle stops entirely.
     */
    long block_us = bus && atol(bus) > 0
                  ? atol(bus)
                  : (1000000L * LINK_BLOCK_SAMPLES) / LINK_RATE;
    const long block_ns = block_us * 1000L;
    unsigned long blocks = 0;
    struct txact act[2] = {{0,0,0,0,0,0,0,0,0,0.0,0},{0,0,0,0,0,0,0,0,0,0.0,0}};
    /*
     * The callee must not be rung until the caller has finished dialling.
     *
     * Measured, the originator sends seven DTMF digits over blocks 673-1441,
     * roughly one a second. Ringing on the FIRST digit -- which is what
     * `dialled` meant -- had the answerer seize at block 915 and emit its
     * answer tone from 915 to 1438, entirely underneath the remaining digits
     * and finishing three blocks before the caller stopped dialling. The
     * caller never heard it.
     *
     * V.22bis survived that because its answerer runs straight from the answer
     * tone into its carrier and is still transmitting when the caller finally
     * listens. V.32's ANS is a fixed ~4.2 s and is simply gone.
     *
     * Dialling has finished when the line has been quiet for longer than the
     * inter-digit gap, which is measured at about 115 blocks.
     *
     * HSF_DIAL_QUIET_BLOCKS=200 turns this on and is REQUIRED for V.32 to hear
     * the answer tone at all. It is off by default because the current V.22bis
     * path needs the opposite: answering as soon as the caller starts
     * transmitting. With the gate on, the default path goes from 4/4 to 0/4.
     * The two requirements genuinely conflict and are not yet reconciled.
     */
    /*
     * Default 25 blocks (200 ms) of quiet, not 0.  With the gate disabled,
     * `dial_done` became true the moment dialling STARTED, so ringing began
     * mid-DTMF and the far end answered while the caller was still dialling --
     * audible as a DTMF digit in the answerer's RECEIVE channel at ~4.9 s,
     * before it had any business hearing anything.  Requiring the line to fall
     * quiet first makes `dial_done` mean what it says.
     */
    const unsigned long dial_quiet = env_blocks("HSF_DIAL_QUIET_BLOCKS", 25);
    const int txlog = getenv("HSF_TXLOG") && atoi(getenv("HSF_TXLOG"));
    const unsigned long max_blocks = run_blocks();
    int answered = 0;

    while (blocks < max_blocks && (!l[1].data || !l[0].reply)) {
        if (getenv("HSF_TRACE") && (blocks < 10 || (blocks % 100) == 0))
            fprintf(stderr, "[newer exchange] read block %lu\n", blocks);
        for (int i = 0; i < 2; i++)
            if (link_read_all(l[i].audio, tx[i], LINK_BLOCK_BYTES) < 0)
                goto done;
        g_blocks = blocks;
        for (int i = 0; i < 2; i++) {
            service_ctl(&l[i], i);
            /* Two consecutive voiced blocks (32 ms) -- see voiced(). */
            if (l[i].offhook && voiced(tx[i])) {
                if (++l[i].dial_run >= 2) l[i].dialled = 1;
            } else {
                l[i].dial_run = 0;
            }
            if (!dial_quiet) {
                l[i].dial_done = l[i].dialled;   /* gate disabled */
            } else if (l[i].dialled && !l[i].dial_done) {
                if (nonzero(tx[i])) l[i].quiet = 0;
                else if (++l[i].quiet >= dial_quiet) {
                    l[i].dial_done = 1;
                    printf("[newer exchange] line %d dialling complete at "
                           "block %lu\n", i, blocks);
                    fflush(stdout);
                }
            }
            memcpy(l[i].last, tx[i], sizeof(tx[i]));
            txact_update(&act[i], i, tx[i], blocks, txlog);
            channel_transmit(i, tx[i]);
        }
        for (int i = 0; i < 2; i++) {
            int peer = i ^ 1;
            if (l[i].offhook && l[peer].offhook) {
                memcpy(rx[i], l[peer].last, sizeof(rx[i]));
                channel_receive(i, peer, rx[i]);
            } else if (l[i].offhook && !l[i].dialled)
                dialtone(&l[i], rx[i]);
            else
                memset(rx[i], 0, sizeof(rx[i]));
        }
        if (!l[1].offhook && l[0].offhook && l[0].dial_done &&
            (blocks % 3) == 0 && (blocks % 750) < 250)
            /*
             * Every 3 blocks is 24 ms, the cycle exchange.c and pair.c use and
             * the one CRingDetector's acc*14 < elapsed < acc*66 window is
             * calibrated for; ringing every 24 blocks put the ratio at 64
             * against a ceiling of 66.
             *
             * And in a CADENCE, 2 s on in every 6 s, as pair.c does. The
             * detector has to see the burst STOP before it will declare a ring
             * -- an unbroken stream of events never becomes one.
             */
            link_send_ctl(l[1].ctl, LINK_MSG_RING);
        /*
         * HSF_RING_ONLY=1 withholds the forced ANSWER and makes the callee
         * answer the way a real one does: its own ring detector accepting the
         * cadence, then ATS0=1 firing. That is the path
         * docs/timing-investigation.md recorded as never auto-answering, which
         * is worth retesting now the cadence is in band.
         */
        if (!answered && blocks >= 300 && l[0].dial_done
            && !(getenv("HSF_RING_ONLY") && atoi(getenv("HSF_RING_ONLY")))) {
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
    if (txlog)
        for (int i = 0; i < 2; i++)
            printf("[newer exchange] line %d TX total %lu blocks (%.2f s), "
                   "first=%lu last=%lu runs=%d\n", i, act[i].blocks_tx,
                   act[i].blocks_tx * 0.008, act[i].first, act[i].last,
                   act[i].runs + (act[i].run_active ? 1 : 0));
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

/* Standalone descriptors are open, distinct stream endpoints inherited
 * from the bench. The scripted exchange's internal arguments are unchanged. */
static int parse_fd(const char *arg)
{
    char *end;
    errno = 0;
    long fd = strtol(arg, &end, 10);
    if (errno || end == arg || *end || fd < 0 || fd > INT_MAX)
        return -1;
    int type;
    socklen_t size = sizeof(type);
    if (getsockopt((int)fd, SOL_SOCKET, SO_TYPE, &type, &size) < 0 ||
        type != SOCK_STREAM)
        return -1;
    return (int)fd;
}

int main(int argc, char **argv)
{
    if (argc == 5 && !strcmp(argv[1], "newer-modem"))
        return modem_child(atoi(argv[2]), atoi(argv[3]), argv[4], -1);
    if (argc == 6 && !strcmp(argv[1], "newer-standalone") &&
        (!strcmp(argv[4], "answer") || !strcmp(argv[4], "originate"))) {
        int audio_fd = parse_fd(argv[2]);
        int ctl_fd = parse_fd(argv[3]);
        int dte_fd = parse_fd(argv[5]);
        if (audio_fd < 0 || ctl_fd < 0 || dte_fd < 0 ||
            audio_fd == ctl_fd || ctl_fd == dte_fd || dte_fd == audio_fd) {
            fprintf(stderr, "newer-standalone requires three distinct stream sockets\n");
            return 2;
        }
        const char *unpaced = getenv("HSF_UNPACED");
        const char *clock = getenv("HSF_TIMER_CLOCK");
        if (unpaced && *unpaced && strcmp(unpaced, "0") &&
            (!clock || strcmp(clock, "sample"))) {
            fprintf(stderr, "HSF_UNPACED requires HSF_TIMER_CLOCK=sample\n");
            return 2;
        }
        signal(SIGPIPE, SIG_IGN);
        if (setenv("HSF_RAWCTL", "1", 1) < 0) {
            perror("set HSF_RAWCTL for standalone modem");
            return 2;
        }
        return modem_child(audio_fd, ctl_fd, argv[4], dte_fd);
    }
    if (argc == 2 && !strcmp(argv[1], "newer-exchange"))
        return newer_exchange(argv[0]);
    fprintf(stderr, "usage: %s newer-exchange\n"
                    "       %s newer-standalone AUDIO_FD CONTROL_FD ROLE DTE_FD\n",
            argv[0], argv[0]);
    return 2;
}
