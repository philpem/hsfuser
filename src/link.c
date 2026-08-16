/*
 * link.c - framing helpers for the modem <-> exchange link.
 *
 * Nothing here knows about modems; it is just careful I/O. The care matters:
 * a UNIX stream socket may return short reads and writes, and d-modem's
 * equivalent treats a short read as fatal, which is a bug we should not copy.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <poll.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include "link.h"

int link_read_all(int fd, void *buf, int n)
{
    char *p = buf;
    int got = 0;
    while (got < n) {
        ssize_t r = read(fd, p + got, (size_t)(n - got));
        if (r > 0) { got += (int)r; continue; }
        if (r == 0) return -1;                 /* peer closed */
        if (errno == EINTR) continue;
        return -1;
    }
    return got;
}

int link_write_all(int fd, const void *buf, int n)
{
    const char *p = buf;
    int put = 0;
    while (put < n) {
        ssize_t w = write(fd, p + put, (size_t)(n - put));
        if (w > 0) { put += (int)w; continue; }
        if (w < 0 && errno == EINTR) continue;
        return -1;
    }
    return put;
}

int link_send_ctl(int fd, const char *msg)
{
    char line[64];
    int n = snprintf(line, sizeof(line), "%s\n", msg);
    if (n <= 0 || n >= (int)sizeof(line)) return -1;
    return link_write_all(fd, line, n);
}

int link_poll_ctl(int fd, char *buf, int bufsz)
{
    struct pollfd pfd = { .fd = fd, .events = POLLIN };
    if (poll(&pfd, 1, 0) <= 0) return 0;
    if (!(pfd.revents & POLLIN)) return 0;

    /* One byte at a time: control traffic is a handful of lines per call, and
     * this avoids buffering state or over-reading into the next message. */
    int i = 0;
    while (i < bufsz - 1) {
        char c;
        ssize_t r = read(fd, &c, 1);
        if (r <= 0) {
            if (r < 0 && errno == EINTR) continue;
            break;
        }
        if (c == '\n') break;
        buf[i++] = c;
    }
    buf[i] = '\0';
    return i > 0;
}
