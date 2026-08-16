/*
 * pty.c - expose each modem instance on a pseudo-terminal.
 *
 * Replaces myserial.o (the Linux 2.2 TTY driver) with a userspace equivalent:
 * a PTY per modem, pumped against the ComCtrl interface. That makes the modems
 * usable from ordinary terminal software -- minicom, kermit, pppd -- without
 * the driver knowing anything has changed.
 *
 * Deliberately dumb: no termios emulation, no modem-control-line mapping, no
 * flow control beyond what ComCtrl_Write already reports. The AT command set
 * and the data stream both just pass through, because ComCtrl already
 * multiplexes command and data mode itself.
 */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <termios.h>

#include "pty.h"

struct ptymodem {
    int   master;
    char  slave[64];
    void *h;                    /* ComCtrl handle */
    int (*ccRead)(void *, void *, unsigned);
    int (*ccWrite)(void *, void *, unsigned);
    /* bytes read from the PTY but not yet accepted by ComCtrl_Write */
    unsigned char pend[512];
    int   npend;
};

static struct ptymodem g_pty[PTY_MAX];
static int g_tee;              /* echo modem->DTE traffic to stderr */
static const char *g_tee_label = "dte";
static int             g_npty;

int pty_attach(void *h,
               int (*ccRead)(void *, void *, unsigned),
               int (*ccWrite)(void *, void *, unsigned))
{
    if (g_npty >= PTY_MAX) return -1;
    struct ptymodem *p = &g_pty[g_npty];

    p->master = posix_openpt(O_RDWR | O_NOCTTY);
    if (p->master < 0) {
        fprintf(stderr, "pty: posix_openpt: %s\n", strerror(errno));
        return -1;
    }
    if (grantpt(p->master) < 0 || unlockpt(p->master) < 0) {
        fprintf(stderr, "pty: grantpt/unlockpt: %s\n", strerror(errno));
        close(p->master);
        return -1;
    }
    if (ptsname_r(p->master, p->slave, sizeof(p->slave)) != 0) {
        fprintf(stderr, "pty: ptsname_r: %s\n", strerror(errno));
        close(p->master);
        return -1;
    }

    /*
     * Raw on the slave side: the modem wants an 8-bit transparent path, and
     * any line discipline here would mangle AT responses and data alike.
     */
    int sfd = open(p->slave, O_RDWR | O_NOCTTY);
    if (sfd >= 0) {
        struct termios tio;
        if (tcgetattr(sfd, &tio) == 0) {
            cfmakeraw(&tio);
            tcsetattr(sfd, TCSANOW, &tio);
        }
        close(sfd);
    }

    fcntl(p->master, F_SETFL, O_NONBLOCK);

    p->h       = h;
    p->ccRead  = ccRead;
    p->ccWrite = ccWrite;
    p->npend   = 0;
    return g_npty++;
}

const char *pty_name(int idx)
{
    if (idx < 0 || idx >= g_npty) return NULL;
    return g_pty[idx].slave;
}

int pty_count(void) { return g_npty; }

void pty_set_tee(int on, const char *label)
{
    g_tee = on;
    if (label) g_tee_label = label;
}

void pty_pump(void)
{
    for (int i = 0; i < g_npty; i++) {
        struct ptymodem *p = &g_pty[i];
        unsigned char buf[512];

        /* PTY -> modem. Retry anything ComCtrl_Write would not take. */
        if (p->npend == 0) {
            int n = (int)read(p->master, buf, sizeof(buf));
            if (n > 0) {
                memcpy(p->pend, buf, (size_t)n);
                p->npend = n;
            }
        }
        if (p->npend > 0) {
            int w = p->ccWrite(p->h, p->pend, (unsigned)p->npend);
            if (w > 0) {
                if (w < p->npend)
                    memmove(p->pend, p->pend + w, (size_t)(p->npend - w));
                p->npend -= w;
            }
        }

        /* modem -> PTY. Drop on EAGAIN: nothing is listening yet. */
        int n = p->ccRead(p->h, buf, sizeof(buf));
        if (n > 0 && g_tee) {
            fprintf(stderr, "[%s] ", g_tee_label);
            for (int k = 0; k < n; k++) {
                unsigned char c = buf[k];
                if (c == '\r') fputs("\\r", stderr);
                else if (c == '\n') fputs("\\n", stderr);
                else if (c >= 32 && c < 127) fputc(c, stderr);
                else fprintf(stderr, "\\x%02x", c);
            }
            fputc('\n', stderr);
        }
        if (n > 0) {
            ssize_t off = 0;
            while (off < n) {
                ssize_t w = write(p->master, buf + off, (size_t)(n - off));
                if (w <= 0) break;
                off += w;
            }
        }
    }
}
