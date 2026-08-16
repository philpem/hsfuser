/*
 * exchange.c - the telephone exchange, as its own process.
 *
 * Spawns one `hsfuser modem` process per line, then sits between them: it
 * relays audio, presents dial tone, rings the called party, and connects the
 * two once both are off-hook. This is the same line model pair.c had, moved
 * out of the modem's address space.
 *
 * Moving it here is the point of the exercise. The driver objects carry
 * module-global state and were written for one card per address space; two
 * instances in one process made every such global an aliasing hazard, and one
 * of them (the V.32 datapump singleton) was a live use-after-free. One modem
 * per process removes the class rather than the instance.
 *
 * It is also the shape the D-modem work needs: this process is where a channel
 * model, or a SIP/RTP transport, or a different peer entirely, gets
 * substituted -- without the modem side knowing.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <math.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "link.h"
#include "dmframe.h"
#include "g711.h"
#include "exchange.h"

#define NLINES 2

#define DIALTONE_F1   350.0
#define DIALTONE_F2   440.0
#define DIALTONE_AMPL 5000.0

/* Ring: one cycle every 3 blocks (24 ms, ~42 Hz) through a 2 s burst every 6 s.
 * The rate matters as much as the cadence -- CRingDetector accepts only if
 * elapsed/cycles falls between 14 and 66 ms. See docs/ring-detection.md. */
#define RING_CYCLE_TICKS   3
#define RING_ON_BLOCKS     250
#define RING_CYCLE_BLOCKS  750

struct line {
    pid_t pid;
    int   audio;
    int   ctl;
    int   offhook;
    int   dialled;          /* first non-silent transmit seen while off-hook */
    double phase[2];
    int16_t last[LINK_BLOCK_SAMPLES];
    int   have_last;
    unsigned long rings;
};

static struct line L[NLINES];
static volatile sig_atomic_t stop;

/*
 * Optional: carry the connected audio over the D-modem channel format rather
 * than passing 16 kHz blocks straight across. enc[i] takes line i's transmit
 * down to 8 kHz and packs 324-byte socket_frames; dec[i] unpacks and takes
 * line i's receive back up to 16 kHz. Enabled with HSF_DMCHAN=1.
 *
 * This is a real 8 kHz channel, so expect a lower negotiated rate than the
 * 16 kHz path gives. That is the channel doing its job -- G.711 and SIP impose
 * exactly the same limit.
 */
static int dmchan;
/*
 * Optional G.711 companding at the channel boundary, HSF_COMPAND=alaw|ulaw.
 *
 * This is what an exchange line card really did: sample at 8 ksps and quantise
 * to 8 logarithmic bits for a 64 kbit/s trunk. Applied to the frame payload --
 * one encode/decode per direction, which is one pass through a line card --
 * and NOT to our socket link, which stays linear because that is what
 * D-modem's socket_frame carries.
 */
static int compand;
static struct dmframe enc[NLINES], dec[NLINES];
static unsigned long dm_frames;

static void on_sig(int s) { (void)s; stop = 1; }

static void gen_dialtone(struct line *l, int16_t *rx, unsigned n)
{
    double s1 = 2.0 * M_PI * DIALTONE_F1 / LINK_RATE;
    double s2 = 2.0 * M_PI * DIALTONE_F2 / LINK_RATE;
    for (unsigned i = 0; i < n; i++) {
        double v = DIALTONE_AMPL * (sin(l->phase[0]) + sin(l->phase[1]));
        if (v >  32767.0) v =  32767.0;
        if (v < -32768.0) v = -32768.0;
        rx[i] = (int16_t)v;
        l->phase[0] += s1;
        l->phase[1] += s2;
        if (l->phase[0] > 2 * M_PI) l->phase[0] -= 2 * M_PI;
        if (l->phase[1] > 2 * M_PI) l->phase[1] -= 2 * M_PI;
    }
}

static int nonzero(const int16_t *p, unsigned n)
{
    for (unsigned i = 0; i < n; i++) if (p[i]) return 1;
    return 0;
}

static int spawn_line(struct line *l, const char *self, const char *role)
{
    int a[2], c[2];
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, a) != 0) return -1;
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, c) != 0) return -1;

    pid_t pid = fork();
    if (pid < 0) return -1;
    if (pid == 0) {
        char afd[16], cfd[16];
        close(a[1]); close(c[1]);
        snprintf(afd, sizeof(afd), "%d", a[0]);
        snprintf(cfd, sizeof(cfd), "%d", c[0]);
        execl(self, self, "modem", afd, cfd, role, (char *)NULL);
        _exit(127);
    }
    close(a[0]); close(c[0]);
    l->pid   = pid;
    l->audio = a[1];
    l->ctl   = c[1];
    return 0;
}

static void service_ctl(struct line *l, int idx)
{
    char msg[64];
    while (link_poll_ctl(l->ctl, msg, sizeof(msg))) {
        if (strcmp(msg, LINK_MSG_OFFHOOK) == 0) {
            l->offhook = 1;
            printf("[exchange] line %d off-hook\n", idx);
        } else if (strcmp(msg, LINK_MSG_ONHOOK) == 0) {
            l->offhook = 0;
            l->dialled = 0;
            printf("[exchange] line %d on-hook\n", idx);
        }
        fflush(stdout);
    }
}

int exchange_run(const char *self, int max_blocks)
{
    signal(SIGINT, on_sig);
    signal(SIGPIPE, SIG_IGN);

    if (spawn_line(&L[0], self, "originate") != 0 ||
        spawn_line(&L[1], self, "answer") != 0) {
        fprintf(stderr, "exchange: cannot spawn modem processes\n");
        return 1;
    }
    dmchan = getenv("HSF_DMCHAN") ? 1 : 0;
    {
        const char *c = getenv("HSF_COMPAND");
        compand = (c && !strcmp(c, "alaw")) ? G711_ALAW
                : (c && !strcmp(c, "ulaw")) ? G711_ULAW : G711_NONE;
    }
    for (int i = 0; i < NLINES; i++) { dmf_init(&enc[i]); dmf_init(&dec[i]); }
    printf("[exchange] line 0 pid %d, line 1 pid %d%s\n", L[0].pid, L[1].pid,
           dmchan ? (compand == G711_ALAW ? "  [8 kHz channel, G.711 A-law]"
                   : compand == G711_ULAW ? "  [8 kHz channel, G.711 mu-law]"
                                          : "  [8 kHz channel, linear]") : "");
    fflush(stdout);

    int16_t tx[NLINES][LINK_BLOCK_SAMPLES];
    int16_t rx[NLINES][LINK_BLOCK_SAMPLES];
    unsigned long blocks = 0;

    /*
     * The exchange is the clock for the whole pipeline.
     *
     * The modems are paced by their blocking read on the audio fd, so if we do
     * not pace ourselves the entire chain free-runs at CPU speed. That breaks
     * everything time-based inside the driver, because its timers come from
     * the wall clock while its notion of elapsed audio comes from the sample
     * count -- dial-tone timeouts fire early, and the ring detector's
     * milliseconds-per-cycle test cannot be satisfied at any cadence.
     *
     * Absolute deadlines rather than a fixed sleep, so relaying work does not
     * accumulate as drift.
     */
    struct timespec next;
    clock_gettime(CLOCK_MONOTONIC, &next);
    /* Careful with the arithmetic: this is a 32-bit build, so
     * 1000*1000*1000*128 overflows a long. Divide before multiplying. */
    const long BLOCK_NS = (1000L * 1000L * 1000L / LINK_RATE) * LINK_BLOCK_SAMPLES;

    while (!stop && (max_blocks <= 0 || (int)blocks < max_blocks)) {
        /* Collect one transmit block from each line. The read blocks, which is
         * what keeps both modems in step with us and with each other. */
        for (int i = 0; i < NLINES; i++) {
            if (link_read_all(L[i].audio, tx[i], LINK_BLOCK_BYTES) < 0) {
                fprintf(stderr, "[exchange] line %d closed\n", i);
                stop = 1;
            }
        }
        if (stop) break;

        for (int i = 0; i < NLINES; i++) {
            service_ctl(&L[i], i);
            if (L[i].offhook && nonzero(tx[i], LINK_BLOCK_SAMPLES))
                L[i].dialled = 1;       /* a real exchange cuts dial tone here */
            memcpy(L[i].last, tx[i], sizeof(tx[i]));
            L[i].have_last = 1;
        }

        for (int i = 0; i < NLINES; i++) {
            int peer = i ^ 1;

            if (!L[i].offhook && L[peer].offhook && L[peer].dialled) {
                unsigned long ph = blocks % RING_CYCLE_BLOCKS;
                if (ph < RING_ON_BLOCKS && (ph % RING_CYCLE_TICKS) == 0) {
                    L[i].rings++;
                    if (link_send_ctl(L[i].ctl, LINK_MSG_RING) < 0)
                        fprintf(stderr, "[exchange] ring send to %d FAILED\n", i);
                    else if (L[i].rings <= 3)
                        fprintf(stderr, "[exchange] ring -> line %d (#%lu)\n",
                                i, L[i].rings);
                }
            }

            if (L[i].offhook && L[peer].offhook) {
                if (dmchan) {
                    /* peer transmit -> 8 kHz frames -> our receive */
                    uint8_t fr[DMF_FRAME_BYTES];
                    dmf_push_block(&enc[peer], L[peer].last, LINK_BLOCK_SAMPLES);
                    while (dmf_take_frame(&enc[peer], fr)) {
                        if (compand)
                            g711_roundtrip((int16_t *)(fr + 4), DMF_FRAME_8K,
                                           compand);
                        dmf_push_frame(&dec[i], fr);
                        dm_frames++;
                    }
                    dmf_pull_block(&dec[i], rx[i], LINK_BLOCK_SAMPLES);
                } else {
                    memcpy(rx[i], L[peer].last, sizeof(rx[i]));   /* connected */
                }
            } else if (L[i].offhook && !L[i].dialled) {
                gen_dialtone(&L[i], rx[i], LINK_BLOCK_SAMPLES);   /* dial tone */
            } else {
                memset(rx[i], 0, sizeof(rx[i]));                  /* silence   */
                if (!L[i].offhook) L[i].phase[0] = L[i].phase[1] = 0.0;
            }
        }

        for (int i = 0; i < NLINES; i++) {
            if (link_write_all(L[i].audio, rx[i], LINK_BLOCK_BYTES) < 0) {
                fprintf(stderr, "[exchange] line %d closed\n", i);
                stop = 1;
            }
        }
        blocks++;

        next.tv_nsec += BLOCK_NS;
        while (next.tv_nsec >= 1000000000L) {
            next.tv_nsec -= 1000000000L;
            next.tv_sec++;
        }
        clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &next, NULL);
    }

    printf("[exchange] %lu blocks relayed; rings sent: %lu / %lu\n",
           blocks, L[0].rings, L[1].rings);
    if (dmchan)
        printf("[exchange] D-modem channel: %lu frames, underruns %lu / %lu\n",
               dm_frames, dec[0].underruns, dec[1].underruns);
    for (int i = 0; i < NLINES; i++) {
        close(L[i].audio);
        close(L[i].ctl);
        if (L[i].pid > 0) kill(L[i].pid, SIGTERM);
    }
    for (int i = 0; i < NLINES; i++) {
        int st;
        if (L[i].pid > 0) waitpid(L[i].pid, &st, 0);
    }
    return 0;
}
