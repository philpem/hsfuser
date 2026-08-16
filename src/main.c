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

void hsf_fake_current_init(void);
void hsf_time_init(void);
void hsf_time_tick(void);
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
 * Advance the driver by n sample blocks of real time. jiffies is derived from
 * the wall clock, so the sleep is what actually lets driver timers expire.
 */
static void run_ticks(int n)
{
    for (int t = 0; t < n; t++) {
        struct timespec ts = { 0, 8 * 1000 * 1000 };   /* 8 ms = 128 @ 16 kHz */
        nanosleep(&ts, NULL);
        hsf_time_tick();
        hsf_run_task_queues();
        hsf_run_timers();
        hwloop_tick();
    }
}

int main(int argc, char **argv)
{
    int stop_after = (argc > 1) ? atoi(argv[1]) : NMODS;

    printf("hsfuser harness\n");
    printf("===============\n\n");

    hsf_fake_current_init();
    hsf_time_init();
    hsf_time_tick();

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

    printf("\n=== interface probe ===\n");
    void *cc = ComCtrlGetInterface();
    printf("ComCtrlGetInterface() = %p\n", cc);
    printf("GetBasic2Funcs()      = %p  (our backend)\n", GetBasic2Funcs());
    printf("GetV34Interface()     = %p\n", GetV34Interface());
    printf("GetV90Interface()     = %p\n", GetV90Interface());
    printf("DevMgrGetInterface()  = %p\n", DevMgrGetInterface());

    /*
     * Bring up one modem instance. ComCtrlCreate/ComCtrlInit is what
     * eventually reaches DevMgr_Open, which calls HW_Create + HW_Init on our
     * backend. Slot names come from docs/comctrl-interface.md.
     */
    printf("\n=== opening a ComCtrl instance ===\n");
    hwloop_trace = 1;

    void **cct = (void **)cc;
    unsigned long (*ccVersion)(void)       = (unsigned long (*)(void))cct[0];
    void *(*ccCreate)(void)                = (void *(*)(void))cct[1];
    int   (*ccInit)(void *)                = (int (*)(void *))cct[3];
    int   (*ccWrite)(void *, void *, unsigned) =
                            (int (*)(void *, void *, unsigned))cct[9];
    int   (*ccRead)(void *, void *, unsigned)  =
                            (int (*)(void *, void *, unsigned))cct[8];

    printf("ComCtrlGetInterfaceVersion() = %lu\n", ccVersion());
    fflush(stdout);

    void *h = ccCreate();
    printf("ComCtrlCreate() = %p\n", h);
    fflush(stdout);

    if (h) {
        int r = ccInit(h);
        printf("ComCtrlInit(%p) = %d\n", h, r);
        fflush(stdout);
    }

    printf("hw instances created: %d\n", hwloop_instance_count());

    printf("\n=== ticking the sample pump ===\n");
    run_ticks(5);
    printf("ticked 5 blocks without fault\n");

    /*
     * Issue an AT command and collect the response. The pump must run in real
     * time here: jiffies is derived from the wall clock, so a loop that spins
     * in microseconds never lets a driver timer expire.
     */
    if (h && hwloop_instance_count() > 0) {
        static const char *cmds[] = { "ATE0\r", "AT\r", "ATI3\r" };
        char buf[256];

        for (unsigned c = 0; c < sizeof(cmds) / sizeof(cmds[0]); c++) {
            int w = ccWrite(h, (void *)cmds[c], strlen(cmds[c]));
            printf("\n>> %-8s (ComCtrlWrite = %d)\n",
                   cmds[c][strlen(cmds[c]) - 1] == '\r' ? cmds[c] : cmds[c], w);

            int total = 0;
            for (int round = 0; round < 25 && total < (int)sizeof(buf) - 1; round++) {
                run_ticks(25);          /* 25 * 8 ms = 200 ms */
                int n = ccRead(h, buf + total, sizeof(buf) - 1 - total);
                if (n > 0) total += n;
            }
            buf[total > 0 ? total : 0] = '\0';
            if (total > 0) {
                printf("<< %d bytes: ", total);
                for (int i = 0; i < total; i++) {
                    unsigned char ch = (unsigned char)buf[i];
                    if (ch == '\r') printf("\\r");
                    else if (ch == '\n') printf("\\n");
                    else if (ch >= 32 && ch < 127) putchar(ch);
                    else printf("\\x%02x", ch);
                }
                printf("\n");
            } else {
                printf("<< (no response)\n");
            }
        }
    }

    printf("\nreached end of harness\n");
    return 0;
}
