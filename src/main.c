/*
 * main.c - go/no-go harness for running the year-2000 Conexant HSF driver
 * objects in userspace.
 *
 * At this stage we only want to answer two questions:
 *   1. Do the eleven kernel objects link into a userspace binary at all?
 *   2. How far do their module-init entry points get before hitting something
 *      that genuinely needs a kernel?
 *
 * Module init order is taken from the original ins_all script.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Per-module init entry points, renamed by build.sh from init_module. */
int  hsf_init_dbgscr_mod(void);
int  hsf_init_fsks_mod(void);
int  hsf_init_tones_mod(void);
int  hsf_init_v34module(void);
int  hsf_init_v90_mod(void);
int  hsf_init_fbks_mod(void);
int  hsf_init_mod_octopus(void);
int  hsf_init_mod_basic2(void);
int  hsf_init_mod_dev_mgr(void);
int  hsf_init_mod_session_ctrl(void);
int  hsf_init_myserial(void);

/* Inter-module interface factories (the modules' ksymtab exports). */
void *ComCtrlGetInterface(void);
void *GetBasic2Funcs(void);
void *GetV34Interface(void);
void *GetV90Interface(void);
void *DevMgrGetInterface(void);
void *ConfigMgrGetInterface(void);
void *MemMgrGetInterface(void);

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
    { "mod_basic2",       hsf_init_mod_basic2       },
    { "mod_dev_mgr",      hsf_init_mod_dev_mgr      },
    { "mod_session_ctrl", hsf_init_mod_session_ctrl },
    { "myserial",         hsf_init_myserial         },
};

int main(int argc, char **argv)
{
    int stop_after = (argc > 1) ? atoi(argv[1]) : (int)(sizeof(mods)/sizeof(mods[0]));

    printf("hsfuser go/no-go harness\n");
    printf("========================\n\n");

    hsf_time_init();
    hsf_time_tick();

    for (int i = 0; i < (int)(sizeof(mods)/sizeof(mods[0])) && i < stop_after; i++) {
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
    if (cc) {
        void **v = (void **)cc;
        printf("  first 8 words: ");
        for (int i = 0; i < 8; i++) printf("%p ", v[i]);
        printf("\n");
    }
    void *b2 = GetBasic2Funcs();
    printf("GetBasic2Funcs()      = %p\n", b2);
    printf("GetV34Interface()     = %p\n", GetV34Interface());
    printf("GetV90Interface()     = %p\n", GetV90Interface());
    printf("DevMgrGetInterface()  = %p\n", DevMgrGetInterface());
    printf("MemMgrGetInterface()  = %p\n", MemMgrGetInterface());

    printf("\nreached end of harness\n");
    return 0;
}
