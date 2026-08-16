#ifndef HSFUSER_PTY_H
#define HSFUSER_PTY_H

#define PTY_MAX 4

/* Attach a ComCtrl instance to a fresh PTY. Returns its index, or -1. */
int         pty_attach(void *h,
                       int (*ccRead)(void *, void *, unsigned),
                       int (*ccWrite)(void *, void *, unsigned));
const char *pty_name(int idx);      /* e.g. "/dev/pts/7" */
int         pty_count(void);
void        pty_set_tee(int on, const char *label);
void        pty_pump(void);         /* call once per tick */

#endif
