#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <stdint.h>
#include <sys/mman.h>

#include "hwloop.h"
#include "pair.h"

typedef void *HANDLE;
typedef unsigned int UINT32;
typedef int COM_STATUS;
typedef struct { void *pRef; void (*pfnCallback)(void *, UINT32); } EVENT_HANDLER;
typedef struct {
    void *hwDev; void *hwDevLink; void *hwModule; int hwInstNum;
    char hwInstName[50], hwProfile[50], hwRevision[75];
    int hwType; void *hwIf; int hwInUse, hwSuspendInProgress;
    unsigned long osPageOffset; void *pmDev; void *pmControl; HANDLE hcomctrl;
    UINT32 *pci_state; struct { void *isr; void *devid; } irq_info;
} OS_DEVNODE;
typedef struct {
    UINT32 valid;
    UINT32 dte_speed;
    int parity;
    int data_bits;
    int xoutput, xinput, error, skip_null, cts, rts;
    char xon, xoff, error_char, pe_alt;
} PORT_CONFIG;

extern HANDLE cnxthsf_7800205full_ComCtrl_Create(void);
extern COM_STATUS cnxthsf_7800205full_ComCtrl_Destroy(HANDLE);
extern COM_STATUS cnxthsf_7800205full_ComCtrl_Open(HANDLE);
extern COM_STATUS cnxthsf_7800205full_ComCtrl_Close(HANDLE);
extern COM_STATUS cnxthsf_7800205full_ComCtrl_Configure(HANDLE, int, void *);
extern COM_STATUS cnxthsf_7800205full_ComCtrl_Control(HANDLE, int, void *);
extern UINT32 cnxthsf_7800205full_ComCtrl_Read(HANDLE, void *, UINT32);
extern UINT32 cnxthsf_7800205full_ComCtrl_Write(HANDLE, void *, UINT32);
extern int HsfEngineInit(void);
extern void HsfEngineExit(void);

static void event_cb(void *ref, UINT32 mask) { (void)ref; fprintf(stderr, "[hsf-new:event] 0x%x\n", mask); }

static int open_modem(HANDLE *out, OS_DEVNODE *node, int idx)
{
    memset(node, 0, sizeof(*node));
    node->hwInstNum = idx;
    node->hwType = 1;
    node->hwIf = GetNewBasic2Funcs();
    /* Match the values populated by cnxthwpci_common.c/mod_pcibasic2.c in
     * the GPL driver.  The blob uses the profile to select its NVM branch. */
    snprintf(node->hwInstName, sizeof(node->hwInstName), "PCI-0000:1023-%d", idx);
    snprintf(node->hwProfile, sizeof(node->hwProfile), "pcibasic2");
    snprintf(node->hwRevision, sizeof(node->hwRevision), "virtual");
    HANDLE h = cnxthsf_7800205full_ComCtrl_Create();
    if (!h) return -1;
    node->hcomctrl = h;
    int rc = cnxthsf_7800205full_ComCtrl_Configure(h, 0, node);
    if (rc != 0) return -2;
    EVENT_HANDLER ev = { node, event_cb };
    rc = cnxthsf_7800205full_ComCtrl_Configure(h, 1, &ev);
    if (rc != 0) return -3;
    /* COMCTRL_CONFIG_PORT_NAME is optional in the old GPL serial driver, but
     * the newer direct controller retains it as the DTE endpoint identity. */
    char port_name[32];
    snprintf(port_name, sizeof(port_name), "ttyHSF%d", idx);
    rc = cnxthsf_7800205full_ComCtrl_Configure(h, 2, port_name);
    if (rc != 0) return -3;
    rc = cnxthsf_7800205full_ComCtrl_Open(h);
    if (rc != 0) return -4;
    rc = cnxthsf_7800205full_ComCtrl_Control(h, 12, NULL);
    if (rc != 0) return -5;
    PORT_CONFIG pc = { 0xffffffffu, 115200, 0, 1, 0, 0, 0, 0, 0, 0,
                       0x11, 0x13, 0, 0 };
    rc = cnxthsf_7800205full_ComCtrl_Control(h, 13, &pc);
    if (rc != 0) return -6;
    rc = cnxthsf_7800205full_ComCtrl_Control(h, 2, NULL); /* SETDTR */
    if (rc != 0) return -7;
    *out = h;
    return 0;
}

static void run_ticks(HANDLE *h, int rounds)
{
    unsigned char b[512];
    for (int i = 0; i < rounds; i++) {
        hwloop_tick();
        for (int j = 0; j < 2; j++)
            while (cnxthsf_7800205full_ComCtrl_Read(h[j], b, sizeof(b)) != 0) {}
        /* The GPL OS layer schedules the blob's periodic timers from real
         * wall-clock time.  Let those timers run between synthetic blocks. */
        usleep(1000);
    }
}

static void newer_at(HANDLE h, const char *cmd)
{
    char out[256] = { 0 };
    int nout = 0;
    UINT32 accepted = cnxthsf_7800205full_ComCtrl_Write(h, (void *)cmd,
                                                          (UINT32)strlen(cmd));
    fprintf(stderr, "[hsf-new:at] << %s (%u)\n", cmd, accepted);
    for (int i = 0; i < 25; i++) {
        run_ticks((HANDLE[2]){ h, h }, 1);
        if (nout < (int)sizeof(out) - 1) {
            UINT32 r = cnxthsf_7800205full_ComCtrl_Read(h, out + nout,
                                                        sizeof(out) - 1 - nout);
            if (r) nout += (int)r;
        }
        if (nout && strstr(out, "OK")) break;
    }
    out[nout] = 0;
    fprintf(stderr, "[hsf-new:at] >> %s\n", out);
}

int main(void)
{
    hwloop_trace = getenv("HSF_TRACE") ? 1 : 0;
    /* The GPL PCI path exposes the BIOS/DMI window to the blob through the
     * kernel's low-memory mapping.  The userspace adapter has no PCI BAR, so
     * provide the harmless signature the blob probes during ComCtrl_Open. */
    void *dmi = mmap((void *)0xe0000, 0x20000, PROT_READ | PROT_WRITE,
                     MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
    if (dmi == MAP_FAILED) { perror("mmap DMI window"); return 1; }
    memcpy(dmi, "_DMI_", 5);
    if (HsfEngineInit() != 0) { fprintf(stderr, "HsfEngineInit failed\n"); return 1; }
    HANDLE h[2] = { 0 };
    OS_DEVNODE n[2];
    if (open_modem(&h[0], &n[0], 0) || open_modem(&h[1], &n[1], 1)) {
        fprintf(stderr, "newer ComCtrl open failed\n"); return 2;
    }
    pair_init(2);
    newer_at(h[1], "ATS0=1\r");
    hwloop_force_offhook(1, 1);
    run_ticks(h, 20);
    newer_at(h[0], "ATX3\r");
    newer_at(h[0], "ATDT5551234\r");
    hwloop_force_offhook(0, 1);
    char a[2048] = {0}, b[2048] = {0}; int na = 0, nb = 0;
    for (int i = 0; i < 10000 && (!strstr(a, "CONNECT") || !strstr(b, "CONNECT")); i++) {
        hwloop_tick();
        int r = cnxthsf_7800205full_ComCtrl_Read(h[0], a + na, sizeof(a) - 1 - na); if (r > 0) na += r;
        r = cnxthsf_7800205full_ComCtrl_Read(h[1], b + nb, sizeof(b) - 1 - nb); if (r > 0) nb += r;
        usleep(1000);
    }
    printf("newer originate: %s\nnewer answer: %s\n", a, b);
    pair_stats();
    int ok = strstr(a, "CONNECT") && strstr(b, "CONNECT");
    cnxthsf_7800205full_ComCtrl_Close(h[0]); cnxthsf_7800205full_ComCtrl_Close(h[1]);
    cnxthsf_7800205full_ComCtrl_Destroy(h[0]); cnxthsf_7800205full_ComCtrl_Destroy(h[1]);
    HsfEngineExit();
    return ok ? 0 : 3;
}
