/*
 * main.c - userspace harness for the year-2000 Conexant HSF driver objects.
 *
 * Loads the nine datapump/framework modules, substitutes our own synthetic
 * hardware backend (src/hwloop.c) for mod_basic2, and drives the sample pump.
 *
 * Module init order is taken from the original ins_all script.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <time.h>
#include "hwloop.h"
#include "pair.h"
#include "pty.h"
#include "link.h"
#include "modemlink.h"
#include "exchange.h"
#include "sipmode.h"
#include "memguard.h"
#include "memtrack.h"
#include "probemode.h"

/* Per-module init entry points, renamed by build.sh from init_module. */
int  hsf_init_dbgscr_mod(void);
int  hsf_init_fsks_mod(void);
int  hsf_init_tones_mod(void);
int  hsf_init_v34module(void);
int  hsf_init_v90_mod(void);
int  hsf_init_fbks_mod(void);
int  hsf_init_mod_octopus(void);
int  hsf_init_mod_dev_mgr(void);
int  hsf_init_mod_session_ctrl(void);

/* Inter-module interface factories (the modules' ksymtab exports). */
void *ComCtrlGetInterface(void);
void *GetV34Interface(void);
void *GetV90Interface(void);
void *DevMgrGetInterface(void);
void *ConfigMgrGetInterface(void);
void *MemMgrGetInterface(void);

/* dbgscr_mod module parameters, globalised by build.sh. The SCR trace is the
 * driver's own internal diagnostic stream; insmod used to set the filename. */
extern char *scr_file_name;
extern int   scr_active;

void hsf_fake_current_init(void);
void hsf_sandbox_path(const char *name, char *out, size_t outsz);
void hsf_time_init(void);
void hsf_time_tick(void);
void hsf_time_advance(unsigned nsamples);
void hsf_run_timers(void);
void hsf_run_task_queues(void);

struct modent {
    const char *name;
    int (*init)(void);
};

static const struct modent mods[] = {
    { "dbgscr_mod",       hsf_init_dbgscr_mod       },
    { "fsks_mod",         hsf_init_fsks_mod         },
    { "tones_mod",        hsf_init_tones_mod        },
    { "v34module",        hsf_init_v34module        },
    { "v90_mod",          hsf_init_v90_mod          },
    { "fbks_mod",         hsf_init_fbks_mod         },
    { "mod_octopus",      hsf_init_mod_octopus      },
    { "mod_dev_mgr",      hsf_init_mod_dev_mgr      },
    { "mod_session_ctrl", hsf_init_mod_session_ctrl },
};

#define NMODS ((int)(sizeof(mods) / sizeof(mods[0])))

/*
 * Advance the driver by n sample blocks at real-time pace. jiffies comes from
 * the sample count (hsf_time_advance), so the sleep only sets the pace; the
 * driver's timers expire by the blocks, not by it.
 */
static void run_ticks(int n)
{
    for (int t = 0; t < n; t++) {
        struct timespec ts = { 0, 8 * 1000 * 1000 };   /* 8 ms = 128 @ 16 kHz */
        nanosleep(&ts, NULL);
        hsf_time_advance(128);   /* one block of audio = one tick of driver time */
        hsf_run_task_queues();
        hsf_run_timers();
        hwloop_tick();
    }
}


static unsigned long (*ccVersion)(void);
static void *(*ccCreate)(void);
static int   (*ccInit)(void *);
static int   (*ccRead)(void *, void *, unsigned);
static int   (*ccWrite)(void *, void *, unsigned);

/* Printable rendering of a response buffer. */
static char escbuf[4][1024];
static int  escn;
static const char *esc(const char *s)
{
    char *escbuf_ = escbuf[escn++ & 3];
    char *o = escbuf_;
    for (; *s && o < escbuf_ + 1024 - 5; s++) {
        unsigned char c = (unsigned char)*s;
        if (c == '\r')      { *o++ = '\\'; *o++ = 'r'; }
        else if (c == '\n') { *o++ = '\\'; *o++ = 'n'; }
        else if (c >= 32 && c < 127) *o++ = c;
        else { o += sprintf(o, "\\x%02x", c); }
    }
    *o = 0;
    return escbuf_;
}

/* Send an AT command and print whatever comes back within `rounds` * 200 ms. */
static void at_cmd(void *h, const char *cmd, int rounds)
{
    char buf[256];
    int total = 0;
    ccWrite(h, (void *)cmd, strlen(cmd));
    printf(">> %-12s", esc(cmd));
    for (int r = 0; r < rounds && total < (int)sizeof(buf) - 1; r++) {
        run_ticks(25);
        int n = ccRead(h, buf + total, sizeof(buf) - 1 - total);
        if (n > 0) total += n;
        if (total && (strstr(buf, "OK") || strstr(buf, "ERROR"))) break;
    }
    buf[total] = 0;
    printf("  << %s\n", total ? esc(buf) : "(nothing)");
    fflush(stdout);
}

int main(int argc, char **argv)
{
    int pair_mode = (argc > 1 && strcmp(argv[1], "pair") == 0);
    int pty_mode  = (argc > 1 && strcmp(argv[1], "pty")  == 0);
    /* `modem <audio_fd> <ctl_fd> <role>` is spawned by the exchange, not run
     * by hand; `exchange` is the one a person invokes. */
    int modem_mode = (argc > 4 && strcmp(argv[1], "modem") == 0);
    int exch_mode  = (argc > 1 && strcmp(argv[1], "exchange") == 0);
    /* `sip <number>` places a call through d-modem; `sip answer` waits for one.
     * Like `exchange`, this is a relay process -- it spawns the modem rather
     * than being one, so it returns before any driver initialisation. */
    int sip_mode   = (argc > 2 && strcmp(argv[1], "sip") == 0);
    /* `probe <audio_fd> [file.wav]` characterises a path; `probe-file <wav>`
     * re-analyses a recording. Neither touches the driver. */
    int probe_mode = (argc > 2 && strcmp(argv[1], "probe") == 0);
    int probef_mode = (argc > 2 && strcmp(argv[1], "probe-file") == 0);
    /* `modem <audio_fd> <ctl_fd> <role> [dmframe]` -- the optional 5th word
     * selects the D-modem wire format instead of our raw block format. */
    int link_mode = (argc > 5 && strcmp(argv[5], "dmframe") == 0)
                        ? MODEMLINK_DMFRAME : MODEMLINK_RAW;
    int audio_fd = modem_mode ? atoi(argv[2]) : -1;
    int ctl_fd   = modem_mode ? atoi(argv[3]) : -1;
    const char *role = modem_mode ? argv[4] : "";

    if (exch_mode) {
        int nblocks = (argc > 2) ? atoi(argv[2]) : 0;
        return exchange_run(argv[0], nblocks);
    }
    if (sip_mode) return sipmode_run(argv[0], argv[2]);
    if (probe_mode)
        return probemode_run(atoi(argv[2]), argc > 3 ? argv[3] : NULL);
    if (probef_mode) {
        /* A chirp capture needs the chirp analysis: the standard one would look
         * for a stimulus that is not there and report nothing found. */
        if (getenv("PROBE_CHIRP")) return chirpmode_offline(argv[2]);
        return probemode_offline(argv[2]);
    }
    int stop_after = NMODS;

    printf("hsfuser harness\n");
    printf("===============\n\n");

    hwloop_trace = getenv("HSF_TRACE") ? 1 : 0;
    if (getenv("HSF_SCR")) {
        char real[1024];
        static char scr_named[512];
        const char *want = getenv("HSF_SCR");

        /*
         * ONE TRACE FILE PER PROCESS, not per call.
         *
         * Both modem processes inherit the same HSF_SCR and were writing to the
         * same file, interleaved. That makes the trace unusable for any
         * comparison: two runs of identical code differ by a dozen line shapes
         * purely from how the two processes interleaved, so a before/after diff
         * cannot distinguish a real change from scheduling. It also means the
         * two modems' views of the same call cannot be told apart, which is
         * half the value of tracing a call at all.
         *
         * The role is known here, so put it in the name.
         */
        if (modem_mode && role && *role) {
            const char *dot = strrchr(want, '.');
            int stem = dot ? (int)(dot - want) : (int)strlen(want);
            snprintf(scr_named, sizeof(scr_named), "%.*s-%s%s",
                     stem, want, role, dot ? dot : "");
            scr_file_name = scr_named;
        } else {
            scr_file_name = (char *)want;
        }
        /*
         * filp_open sandboxes every path under $HSFUSER_ROOT, so the file does
         * NOT appear where HSF_SCR says. Print where it actually lands -- not
         * doing so cost a false "the trace produces no output" conclusion.
         * Note the name must contain XXXX: literal names are opened O_TRUNC
         * and so are re-truncated on every open.
         */
        hsf_sandbox_path(scr_file_name, real, sizeof(real));
        printf("SCR trace -> %s\n", real);
        if (!strstr(scr_file_name, "XXXX"))
            printf("  warning: no XXXX in name; it will be truncated on each open\n");
    }
    hsf_fake_current_init();
    hsf_time_init();
    hsf_time_tick();

    /* Before the first kmalloc, which happens inside module init. */
    memtrack_init();

    for (int i = 0; i < NMODS && i < stop_after; i++) {
        printf("--- init %s ---\n", mods[i].name);
        fflush(stdout);
        int r = mods[i].init();
        printf("--- %s returned %d ---\n\n", mods[i].name, r);
        fflush(stdout);
        hsf_time_tick();
        hsf_run_task_queues();
        hsf_run_timers();
    }

    /*
     * Now that mod_octopus has run, guard the driver's cached MemMgr client
     * handle. It has to be after module init -- the interface table does not
     * exist before then -- and before anything tears a session down. See
     * memguard.c: without it, ATH allocates against a client it has just
     * unregistered and dies in the constructor of the result.
     */
    switch (memguard_install()) {
    case 0:
        break;
    case MEMGUARD_NO_CACHE:
        printf("*** memguard: the MemMgr client globals are split per module "
               "(build.sh PRIVATE_COMMON), so there is no shared cache to "
               "guard\n");
        break;
    default:
        printf("*** memguard: could not reach the MemMgr interface; "
               "session teardown may crash (task #49)\n");
        break;
    }

    printf("\n=== interface probe ===\n");
    void *cc = ComCtrlGetInterface();
    printf("ComCtrlGetInterface() = %p\n", cc);
    printf("GetBasic2Funcs()      = %p  (our backend)\n", GetBasic2Funcs());
    printf("GetV34Interface()     = %p\n", GetV34Interface());
    printf("GetV90Interface()     = %p\n", GetV90Interface());
    printf("DevMgrGetInterface()  = %p\n", DevMgrGetInterface());

    void **cct = (void **)cc;
    ccVersion = (unsigned long (*)(void))cct[0];
    ccCreate  = (void *(*)(void))cct[1];
    ccInit    = (int (*)(void *))cct[3];
    ccRead    = (int (*)(void *, void *, unsigned))cct[8];
    ccWrite   = (int (*)(void *, void *, unsigned))cct[9];

    printf("ComCtrlGetInterfaceVersion() = %lu\n", ccVersion());

    int nmodems = (pair_mode || pty_mode) ? 2 : 1;
    void *h[2] = { NULL, NULL };
    for (int i = 0; i < nmodems; i++) {
        h[i] = ccCreate();
        int r = h[i] ? ccInit(h[i]) : -1;
        printf("modem %d: ComCtrlCreate=%p ComCtrlInit=%d\n", i, h[i], r);
        fflush(stdout);
    }
    printf("hw instances created: %d\n", hwloop_instance_count());

    if (modem_mode) {
        /*
         * One modem, one process -- the shape everything should eventually
         * use. Audio and line state travel over the fds the exchange handed
         * us; the DTE appears on a PTY. The transport's blocking read paces
         * the whole loop, so there is no nanosleep here.
         */
        pty_attach(h[0], ccRead, ccWrite);
        pty_set_tee(1, role);
        modemlink_init(audio_fd, ctl_fd, link_mode);

        printf("modem[%s] pid %d -> %s%s\n", role, (int)getpid(), pty_name(0),
               link_mode == MODEMLINK_DMFRAME ? "  [D-modem socket_frame]" : "");
        fflush(stdout);

        /* Init commands, issued one per block: the AT parser wants one line
         * at a time, and cramming several into a single write leaves later
         * ones unprocessed -- which silently costs auto-answer. */
        /* HSF_W selects what the CONNECT result code reports; W2 should give
         * the carrier (DCE) rate rather than the DTE rate. */
        static char wcmd[16];
        snprintf(wcmd, sizeof(wcmd), "%s\r",
                 getenv("HSF_W") ? getenv("HSF_W") : "ATW2");
        /*
         * +MR/+ER/+DR turn on intermediate result codes reporting the actual
         * carrier, the error-control protocol and the compression negotiated.
         * CONNECT alone only gives a rate; these say what the link really is.
         */
        static const char *init_answer[]    = { "ATE0\r", "ATM0\r", NULL,
                                                "AT+MR=1\r", "AT+ER=1\r",
                                                "AT+DR=1\r", "ATS0=1\r",
                                                NULL, NULL };
        static const char *init_originate[] = { "ATE0\r", "ATM0\r", NULL,
                                                "AT+MR=1\r", "AT+ER=1\r",
                                                "AT+DR=1\r", "ATX3\r",
                                                NULL, NULL };
        static char mscmd[64];
        init_answer[2] = wcmd;
        init_originate[2] = wcmd;
        /*
         * HSF_MS pins the modulation, so a specific carrier can be demanded
         * rather than inferred from whatever automode settles on. Inserted
         * before the last command of each sequence, which is the one that arms
         * answering or dialling and must stay last.
         */
        if (getenv("HSF_MS") && *getenv("HSF_MS")) {
            snprintf(mscmd, sizeof(mscmd), "AT+MS=%s\r", getenv("HSF_MS"));
            init_answer[7]    = init_answer[6];    init_answer[6]    = mscmd;
            init_originate[7] = init_originate[6]; init_originate[6] = mscmd;
        }

        /* With no control channel there is no exchange to ring us, so the
         * answering side has to be told to answer explicitly instead of
         * relying on ATS0=1 plus a RING that will never arrive. */
        if (getenv("HSF_NOCTL")) init_answer[6] = "ATA\r";
        const char **init = (strcmp(role, "answer") == 0) ? init_answer
                                                          : init_originate;
        int init_i = 0;

        /*
         * Self-driving for the automated test: the originating side dials
         * once the link is up. A human using the PTY can do it by hand
         * instead -- set HSF_NODIAL to stay quiet.
         */
        struct timespec next;
        clock_gettime(CLOCK_MONOTONIC, &next);
        const long TICK_NS = (1000L * 1000L * 1000L / 16000) * 128;

        const char *dial = getenv("HSF_DIAL");
        unsigned long n = 0;

        /*
         * INIT PACING, and why it is worth a knob.
         *
         * One command every 25 blocks is 200 ms, and the seven-command originate
         * sequence therefore costs 1.4 s before the modem has even gone
         * off-hook. Measured from a call recording, that is the whole of the
         * initial silence -- pure setup, before any of the PSTN ritual starts.
         *
         * 200 ms is generous rather than required: the AT parser wants one line
         * at a time, not one line per 200 ms. On a SIP path, where the dial tone
         * and dialling that follow are themselves synthetic, this is the first
         * of several seconds that can simply be given back. The default is
         * unchanged so the exchange results stay comparable; HSF_INIT_BLOCKS
         * shortens it where the time matters.
         */
        int init_blocks = getenv("HSF_INIT_BLOCKS")
                        ? atoi(getenv("HSF_INIT_BLOCKS")) : 25;
        if (init_blocks < 1) init_blocks = 1;

        /*
         * Dial once the init sequence has actually drained, rather than at a
         * fixed block that assumed the default pacing. With the old constant a
         * faster init just sat waiting for block 250 and saved nothing.
         */
        int ninit = 0;
        while (init[ninit]) ninit++;
        /*
         * Dial once init has drained, but never sooner than the 250 blocks the
         * original constant allowed. Dialling earlier measurably breaks the SIP
         * path -- the modem reports NO DIALTONE -- so the settle time is doing
         * something real and is not slack to be reclaimed. A faster init still
         * helps a slow one; it just cannot pull the dial forward.
         */
        int dial_ready = ninit * init_blocks + init_blocks;
        int dial_at = getenv("HSF_NODIAL") ? -1
                    : (dial_ready > 250 ? dial_ready : 250);

        /*
         * In DMFRAME mode nothing blocks, so we must generate the 8 ms tick
         * ourselves on absolute deadlines -- unless HSF_UNPACED, where the
         * transport waits for the peer's replies instead and we run as fast as
         * the two of us can. In RAW mode the blocking read in the transport
         * paces us and an extra sleep here would halve the rate.
         */
        while (modemlink_alive()) {
            /* RAW is paced by its blocking read; DMFRAME has nothing to block
             * on, so it paces itself on absolute deadlines (not with
             * HSF_UNPACED: see modemlink.c). */
            if (modemlink_self_paced()) {
                next.tv_nsec += TICK_NS;
                while (next.tv_nsec >= 1000000000L) {
                    next.tv_nsec -= 1000000000L;
                    next.tv_sec++;
                }
                clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &next, NULL);
            }
            hsf_time_advance(128);
            hsf_run_task_queues();
            hsf_run_timers();
            hwloop_tick();          /* blocks in the transport: this is the pacing */
            modemlink_service();
            pty_pump();
            /* One init command every 25 blocks (200 ms) until exhausted. */
            if (init[init_i] && (n % (unsigned long)init_blocks)
                                    == (unsigned long)(init_blocks - 1)) {
                ccWrite(h[0], (void *)init[init_i], strlen(init[init_i]));
                printf("modem[%s] >> %s", role, init[init_i]);
                printf("\n");
                fflush(stdout);
                init_i++;
            }
            if ((n % 500) == 499) {
                printf("modem[%s] blocks=%lu rings=%lu offhook=%d "
                       "tx_nz=%lu rx_nz=%lu rx_silence=%lu\n",
                       role, modemlink_blocks, modemlink_rings,
                       hwloop_is_offhook(0),
                       modemlink_tx_nz, modemlink_rx_nz,
                       modemlink_rx_underruns);
                fflush(stdout);
                /* Under HSF_MEMTRACK=2, check the quarantined blocks now. The
                 * point is to report a write-after-free within ten seconds of
                 * it happening rather than whenever that block is evicted. */
                memtrack_sweep();
            }
            /*
             * Answer on request rather than on a detected ring. The ring
             * detector needs a burst of ring events and then needs the burst to
             * STOP before ATS0 fires -- 3-4 s, measured. That is right for a
             * PSTN line and pure ceremony on SIP, where the INVITE already said
             * a call is here. Issued once; a second ATA mid-call would be a
             * command to a modem that is no longer listening for one.
             */
            if (modemlink_answer_req) {
                modemlink_answer_req = 0;
                ccWrite(h[0], (void *)"ATA\r", 4);
                printf("modem[%s] >> ATA (answer requested)\n", role);
                fflush(stdout);
            }
            /*
             * ATH: release the line so this modem can be rung again. It used to
             * crash the driver; src/memguard.c is what made it safe. See link.h.
             */
            if (modemlink_hangup_req) {
                modemlink_hangup_req = 0;
                ccWrite(h[0], (void *)"ATH\r", 4);
                printf("modem[%s] >> ATH (hangup requested)\n", role);
                fflush(stdout);
            }
            if (dial_at > 0 && (long)n == dial_at &&
                strcmp(role, "originate") == 0) {
                const char *cmd = dial ? dial : "ATDT5551234\r";
                ccWrite(h[0], (void *)cmd, strlen(cmd));
                printf("modem[%s] dialling\n", role);
                fflush(stdout);
            }
            n++;
        }
        printf("modem[%s] exiting after %lu blocks (%lu rings, "
               "frames in %lu / out %lu)\n",
               role, modemlink_blocks, modemlink_rings,
               modemlink_frames_in, modemlink_frames_out);
        return 0;
    }

    if (pty_mode) {
        /*
         * Expose both modems on pseudo-terminals and run the exchange
         * indefinitely, so they can be driven from ordinary terminal software.
         * The line model is the same one pair mode uses, so a call placed with
         * ATD from one PTY rings the other.
         */
        pair_init(hwloop_instance_count());
        for (int i = 0; i < nmodems; i++) {
            int p = pty_attach(h[i], ccRead, ccWrite);
            if (p < 0) { fprintf(stderr, "pty attach failed\n"); return 1; }
            printf("modem %d -> %s\n", i, pty_name(p));
        }
        printf("\nBoth modems are on the line model from pair.c:\n"
               "  set one to answer   : ATS0=1\n"
               "  dial from the other : ATDT5551234\n"
               "Ctrl-C to stop.\n\n");
        fflush(stdout);
        for (;;) {
            run_ticks(1);
            pty_pump();
        }
    }

    if (!pair_mode) {
        /* HSF_CMDS is a semicolon-separated list, so the command set can be
         * probed without a rebuild for each guess. */
        const char *list = getenv("HSF_CMDS");
        if (list) {
            char work[2048];
            snprintf(work, sizeof(work), "%s", list);
            for (char *tok = strtok(work, ";"); tok; tok = strtok(NULL, ";")) {
                char cmd[128];
                snprintf(cmd, sizeof(cmd), "%s\r", tok);
                at_cmd(h[0], cmd, 25);
            }
        } else {
            static const char *cmds[] = { "ATE0\r", "AT\r", "ATI3\r" };
            for (unsigned c = 0; c < sizeof(cmds)/sizeof(cmds[0]); c++)
                at_cmd(h[0], cmds[c], 25);
        }
        printf("\nreached end of harness\n");
        return 0;
    }

    /* ---------------- pair mode ---------------- */
    pair_init(hwloop_instance_count());
    hwloop_trace = getenv("HSF_TRACE") ? 1 : 0;

    printf("\n=== configuring both modems ===\n");
    for (int i = 0; i < 2; i++) {
        at_cmd(h[i], "ATE0\r", 10);      /* echo off  */
        at_cmd(h[i], "ATM0\r", 10);      /* speaker off */
        at_cmd(h[i], "ATX3\r", 10);      /* dial blind: no dial tone here */
    }

    /*
     * Auto-answer rather than bare ATA: AnswerStart needs a ring (or S1 != 0),
     * otherwise it arms a ring-burst notification and waits silently. The
     * exchange in pair.c rings this side once the other goes off-hook.
     */
    printf("\n=== answering side: ATS0=1 (auto-answer) ===\n");
    at_cmd(h[1], "ATS0=1\r", 10);

    run_ticks(20);

    printf("\n=== originating side: ATD ===\n");
    int w = ccWrite(h[0], (void *)"ATDT5551234\r", 12);
    printf("modem 0 << ATDT5551234 (%d)\n", w);

    printf("\n=== training (up to 60 s) ===\n");
    char b0[512] = {0}, b1[512] = {0};
    int n0 = 0, n1 = 0;
    int maxround = getenv("HSF_ROUNDS") ? atoi(getenv("HSF_ROUNDS")) : 300;
    for (int round = 0; round < maxround; round++) {
        run_ticks(25);                      /* 200 ms */
        int r;
        r = ccRead(h[0], b0 + n0, sizeof(b0) - 1 - n0); if (r > 0) n0 += r;
        r = ccRead(h[1], b1 + n1, sizeof(b1) - 1 - n1); if (r > 0) n1 += r;
        if (strstr(b0, "CONNECT") && strstr(b1, "CONNECT")) break;
        if ((round % 25) == 24) {
            printf("  t=%3ds  m0=[%s]  m1=[%s]\n",
                   (round + 1) / 5, esc(b0), esc(b1));
            fflush(stdout);
        }
    }

    printf("\n=== result ===\n");
    printf("modem 0: [%s]\n", esc(b0));
    printf("modem 1: [%s]\n", esc(b1));
    pair_stats();

    /*
     * CONNECT only proves the handshake completed. Prove the carrier actually
     * carries data: push a known pattern each way and verify content and order.
     */
    if (!(strstr(b0, "CONNECT") && strstr(b1, "CONNECT"))) {
        printf("\nnot trained -- skipping data test\n");
        printf("\nreached end of harness\n");
        return 1;
    }

    printf("\n=== data test over the trained link ===\n");
    fflush(stdout);

    enum { PATLEN = 256 };
    static char pat0[PATLEN], pat1[PATLEN];
    for (int i = 0; i < PATLEN; i++) {
        pat0[i] = (char)('A' + (i % 26));
        pat1[i] = (char)('0' + (i % 10));
    }

    static char got0[4096], got1[4096];
    int sent0 = 0, sent1 = 0, n0d = 0, n1d = 0;

    for (int round = 0; round < 400; round++) {
        if (sent0 < PATLEN) {
            int k = ccWrite(h[0], pat0 + sent0, PATLEN - sent0);
            if (k > 0) sent0 += k;
        }
        if (sent1 < PATLEN) {
            int k = ccWrite(h[1], pat1 + sent1, PATLEN - sent1);
            if (k > 0) sent1 += k;
        }
        run_ticks(25);
        int k;
        k = ccRead(h[0], got0 + n0d, (int)sizeof(got0) - 1 - n0d);
        if (k > 0) n0d += k;
        k = ccRead(h[1], got1 + n1d, (int)sizeof(got1) - 1 - n1d);
        if (k > 0) n1d += k;
        if (n0d >= PATLEN && n1d >= PATLEN) break;
    }

    printf("0 -> 1: sent %d, received %d\n", sent0, n1d);
    printf("1 -> 0: sent %d, received %d\n", sent1, n0d);

    int ok01 = (n1d >= PATLEN) && memcmp(got1, pat0, PATLEN) == 0;
    int ok10 = (n0d >= PATLEN) && memcmp(got0, pat1, PATLEN) == 0;

    if (!ok01 && n1d > 0) printf("  0->1 got: [%.48s]\n", got1);
    if (!ok10 && n0d > 0) printf("  1->0 got: [%.48s]\n", got0);

    printf("\n0 -> 1: %s\n", ok01 ? "VERIFIED (256 bytes byte-for-byte)" : "FAILED");
    printf("1 -> 0: %s\n", ok10 ? "VERIFIED (256 bytes byte-for-byte)" : "FAILED");

    /*
     * Throughput. CONNECT 115200 is the DTE speed, not the line rate, so the
     * only honest way to know what the carrier is doing is to time a bulk
     * transfer. Sent one direction only, to measure the link rather than the
     * harness's ability to interleave.
     */
    if (ok01 && ok10 && getenv("HSF_THROUGHPUT")) {
        const int BULK = 8192;
        static unsigned char tx[8192], rx[16384];
        /*
         * Incompressible payload. A structured pattern lets V.42bis compress
         * it and reports a rate far above any real line rate, which measures
         * the compressor rather than the carrier. HSF_COMPRESSIBLE=1 switches
         * back to a repetitive pattern to show the difference.
         */
        if (getenv("HSF_COMPRESSIBLE")) {
            for (int i = 0; i < BULK; i++) tx[i] = (unsigned char)(i * 31 + i / 251);
        } else {
            unsigned int lcg = 0x1234567u;
            for (int i = 0; i < BULK; i++) {
                lcg = lcg * 1103515245u + 12345u;
                tx[i] = (unsigned char)(lcg >> 16);
            }
        }

        int sent = 0, recv = 0;
        struct timespec t0, t1;
        clock_gettime(CLOCK_MONOTONIC, &t0);

        /* drain anything left over from the verification phase */
        while (ccRead(h[1], rx, sizeof(rx)) > 0) { }

        for (int round = 0; round < 4000 && recv < BULK; round++) {
            if (sent < BULK) {
                int k = ccWrite(h[0], tx + sent, BULK - sent);
                if (k > 0) sent += k;
            }
            run_ticks(2);
            int k = ccRead(h[1], rx + recv, (int)sizeof(rx) - recv);
            if (k > 0) recv += k;
        }
        clock_gettime(CLOCK_MONOTONIC, &t1);

        double secs = (t1.tv_sec - t0.tv_sec)
                    + (t1.tv_nsec - t0.tv_nsec) / 1e9;
        int match = (recv >= BULK) && memcmp(rx, tx, BULK) == 0;

        printf("\n=== throughput (0 -> 1) ===\n");
        printf("sent %d, received %d in %.2f s\n", sent, recv, secs);
        if (secs > 0.0)
            printf("effective rate: %.0f bytes/s  (~%.0f bps payload)\n",
                   recv / secs, recv * 8.0 / secs);
        printf("content: %s\n", match ? "VERIFIED"
                                      : (recv >= BULK ? "MISMATCH" : "SHORT"));
    }

    printf("\nreached end of harness\n");
    return (ok01 && ok10) ? 0 : 1;
}
