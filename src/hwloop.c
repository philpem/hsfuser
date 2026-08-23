/*
 * hwloop.c - synthetic hardware backend replacing mod_basic2.o.
 *
 * Exports GetBasic2Funcs(), returning the same 24-entry HW_* vtable the real
 * PCI hardware module published, but backed by ordinary memory and a software
 * tick instead of a Conexant codec and DMA engine.
 *
 * Contract (see docs/sample-pump-contract.md):
 *   - four free-running circular rings of ringSamples x int16
 *     (Rx Line, Tx Line, Rx Voice, Tx Voice)
 *   - the engine is interrupted every blockSamples samples
 *   - 16 kHz, S16_LE, mono => 128 samples = 8.000 ms
 *   - the CALLER allocates the four rings (OsMemDMAAllocate writes the pair's
 *     +0/+4 through pointer args) and we must adopt them; we allocate only if
 *     a pair comes in empty
 */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>

#include "hwloop.h"

/* --------------------------------------------------------------- types */

typedef struct {
    uint32_t  PhysAddr;      /* +0  physical address of the ring          */
    uint16_t *pBuffer;       /* +4  virtual address of the same ring      */
    uint32_t  unknown;       /* +8  never referenced by the 2000 driver   */
    void    (*pCallback)(void); /* +12 written by the caller, not by us   */
} MEM_BUFFER_PAIR;

typedef void (*samples_cb_t)(void *ctx, unsigned short nLine,
                             unsigned short nVoice, int flag);
typedef void (*status_cb_t)(void *ctx, int status, int a, int b);

struct hwloop {
    /* saved from HW_Init */
    samples_cb_t  samples;
    status_cb_t   status;
    void         *ctx;
    unsigned      blockSamples;    /* 128  */
    unsigned      ringSamples;     /* 1024 */

    uint16_t *rxLine, *txLine, *rxVoice, *txVoice;

    unsigned  cursor;              /* sample index into the rings */
    int       inited;
    int       irq_hooked;
    int       irq_enabled;

    /* DAA / call state */
    int       offhook;
    unsigned  daa_relay;
};

static struct hwloop *g_instances[HWLOOP_MAX_INSTANCES];
static int            g_ninstances;

int hwloop_trace = 0;
#define T(fmt, ...) do { if (hwloop_trace) \
    fprintf(stderr, "[hw] " fmt "\n", ##__VA_ARGS__); } while (0)

/* The transport hook: supplied by the harness. Called once per tick with the
 * block the engine just produced, and asked to provide the block it will
 * consume next. */
static hwloop_transport_fn g_transport;
static void               *g_transport_ctx;

void hwloop_set_transport(hwloop_transport_fn fn, void *ctx)
{
    g_transport = fn;
    g_transport_ctx = ctx;
}

/* ------------------------------------------------------- the HW_* vtable */

static void *HW_Create(void)
{
    struct hwloop *h = calloc(1, sizeof(*h));
    if (g_ninstances < HWLOOP_MAX_INSTANCES)
        g_instances[g_ninstances++] = h;
    T("Create -> %p", (void *)h);
    return h;
}

static void HW_Destroy(void *self)
{
    struct hwloop *h = self;
    if (!h) return;
    /* DMA rings belong to the engine/OsMemDMAAllocate caller when present;
     * HW_Init only adopts those addresses.  Freeing them here double-frees
     * the engine's handles (and the voice pair is optional in this ABI). */
    free(h);
}

static int HW_HookInterrupt(void *self)
{
    struct hwloop *h = self;
    if (h) h->irq_hooked = 1;
    T("HookInterrupt");
    return 1;
}

static int HW_UnhookInterrupt(void *self)
{
    struct hwloop *h = self;
    if (h) h->irq_hooked = 0;
    return 1;
}

static int HW_Init(void *self,
                   unsigned short blockSamples,
                   samples_cb_t samplesCb,
                   status_cb_t statusCb,
                   MEM_BUFFER_PAIR *rxLine,
                   MEM_BUFFER_PAIR *txLine,
                   MEM_BUFFER_PAIR *rxVoice,
                   MEM_BUFFER_PAIR *txVoice,
                   unsigned short ringSamples,
                   unsigned long a10,
                   void *boardParams,
                   unsigned long a12,
                   void *ctx)
{
    struct hwloop *h = self;
    (void)a10; (void)a12; (void)boardParams;

    if (!h) return 0;

    h->samples      = samplesCb;
    h->status       = statusCb;
    h->ctx          = ctx;
    h->blockSamples = blockSamples ? blockSamples : 128;
    h->ringSamples  = ringSamples  ? ringSamples  : 1024;

    T("Init blk=%u ring=%u samplesCb=%p statusCb=%p ctx=%p",
      h->blockSamples, h->ringSamples, (void *)samplesCb, (void *)statusCb, ctx);

    size_t bytes = (size_t)h->ringSamples * sizeof(uint16_t);

    struct { MEM_BUFFER_PAIR *pair; uint16_t **slot; const char *name; } map[] = {
        { rxLine,  &h->rxLine,  "Rx Line"  },
        { txLine,  &h->txLine,  "Tx Line"  },
        { rxVoice, &h->rxVoice, "Rx Voice" },
        { txVoice, &h->txVoice, "Tx Voice" },
    };

    for (unsigned i = 0; i < 4; i++) {
        if (!map[i].pair) continue;

        /*
         * The caller may already have allocated the ring: OsMemDMAAllocate
         * fills *phys and *virt through pointer arguments, and DevMgr_Open
         * points those at the pair's +0/+4. When that has happened we MUST
         * adopt its buffer -- the engine's FIFOs are bound to that address, so
         * substituting our own would leave us reading a ring nobody writes.
         * Only allocate when the caller left it empty.
         */
        uint16_t *buf = map[i].pair->pBuffer;
        if ((uintptr_t)buf < 0x10000)
            buf = NULL; /* optional voice pair can contain an ABI status word */
        if (buf) {
            T("  %-8s ring @ %p (caller-allocated)", map[i].name, (void *)buf);
        } else {
            if (posix_memalign((void **)&buf, 65536, bytes) != 0 || !buf) {
                fprintf(stderr, "[hw] Init: cannot allocate %s ring\n", map[i].name);
                return 0;
            }
            memset(buf, 0, bytes);
            /* No IOMMU here: the "physical" address is just the pointer.
             * Nothing but real DMA hardware ever reads +0. */
            map[i].pair->PhysAddr = (uint32_t)(uintptr_t)buf;
            map[i].pair->pBuffer  = buf;
            T("  %-8s ring @ %p (ours, %zu bytes)", map[i].name, (void *)buf, bytes);
        }
        *map[i].slot = buf;
    }

    h->cursor = 0;
    h->inited = 1;
    return 1;    /* DevMgr_Open checks for exactly 1 */
}

static int HW_ModemMonitor(void *self, unsigned long code, void *a, void *b)
{ (void)self; (void)a; (void)b; T("ModemMonitor code=%lu", code); return 1; }

static int HW_NewModemMonitor(void *self, unsigned long code, void *a, void *b)
{
    (void)self; (void)a; (void)b;
    T("New ModemMonitor code=%lu", code);
    /*
     * 2012 hands over the gain table itself: `a` is a COUNT out and `b` is the
     * ARRAY out. That is why an earlier attempt to return plain success here
     * made the blob copy an uninitialised length -- the length is a separate
     * output, not part of the payload.
     *
     * Decoded from the real module, ../hsfmodem/modules/imported/
     * hsfpcibasic2-i386.O. Monitor codes 2009/2011/2012/2013 forward to a
     * sub-object handler, hsfpcibasic2223_ at 0x2350, whose 0x7dc (2012) arm is:
     *
     *     if (self->[0x6c] <= 1) { *a = 8;  for (i=0;i<8;i++)  b[i] = tbl[i]; }
     *     else                   { *a = 16; ... }
     *     return TRUE;
     *
     * with tbl at .rodata+0xc0. This pairs with 2013, which returns the active
     * INDEX into that table: supplying an index while supplying no table left
     * the blob indexing whatever happened to be at the buffer.
     */
    if (code == 2012) {
        static const unsigned long gain_table[8] = {
            20, 60, 120, 160, 170, 210, 220, 260
        };
        if (a) *(unsigned long *)a = 8;
        if (b) memcpy(b, gain_table, sizeof gain_table);
        return 1;
    }
    /* 2013 asks for the active gain-table index.  The GPL hardware path
     * returns that value through the output pointer; leaving it untouched
     * makes the newer blob consume stack garbage as a coefficient pointer.
     * Index zero selects an uninitialised placeholder in the newer blob's
     * table; index one is the first populated synthetic/default table. */
    if (code == 2013) {
        if (b) *(unsigned long *)b = 1;
        return 1;
    }
    if (code == 27) {
        if (b) *(unsigned long *)b = 0;
        return 1;
    }
    /*
     * 2015 is a signed hardware constant, and reporting it unavailable is not
     * a neutral stub -- the blob then logs
     * "DevMgr_ActivateMsParams - DigitalDelay not CALCULATED (0)".
     *
     * Recovered from the real module, ../hsfmodem/modules/imported/
     * hsfpcibasic2-i386.O. GetHwFuncs returns a 41-slot table whose slot 6 is a
     * thunk to a C++ method (vtable+0x24, hsfpcibasic2130_). Its dispatch on
     * the monitor code decodes as:
     *
     *   0x7df (2015)  hwType != 1        -> *out = -17000, return TRUE
     *                 hwType == 1        -> *out = devid < 0x8a2 ? -7000 : 7000
     *   0x7e1 (2017)  devid <= 0x883     -> return FALSE
     *                 otherwise          -> *(UINT16 *)out = hwType, TRUE
     *   0x1b/0x1c     *out = (0x870 <= devid <= 0x883)
     *   0x7f6 (2038)  *out = (devid == 0x88e)
     *
     * 2017 returning FALSE therefore matches a pre-0x883 device and is kept.
     * HSF_HW_2015 overrides the value while the right synthetic device identity
     * is still being established.
     *
     * UNPROVEN. Implementing this does change blob behaviour, but it does not
     * supply DigitalDelay: the (%d) in "DigitalDelay not CALCULATED (%d)" is
     * the monitor's RETURN STATUS, not the value -- it tracks 0 -> 1 exactly as
     * this function's result changes, and the message is still emitted. Values
     * -17000, -7000 and 7000 all still gave connect=0/0. So the decode above is
     * good, the identification of 2015 as the delay source is not.
     */
    if (code == 2015) {
        const char *v = getenv("HSF_HW_2015");
        if (b) *(long *)b = v && *v ? atol(v) : -17000;
        return 1;
    }
    if (code == 2017) {
        return 0;
    }
    /* Other monitor codes have no synthetic PCI status to report. */
    return 0;
}

static int HW_ModemControl(void *self, unsigned long code, void *a, void *b)
{
    T("ModemControl code=%lu a=%p b=%p", code, a, b);
    if (code == 2007 && a) {
        uintptr_t v = (uintptr_t)a;
        for (int i = 0; i < g_ninstances; i++) if (g_instances[i] == self) {
            if (v == 3) g_instances[i]->offhook = 1;
            if (v == 4) g_instances[i]->offhook = 0;
        }
    }
    return 1;
}

static int HW_ModemConfigure(void *self, unsigned long code, void *a, void *b)
{ (void)self; (void)a; (void)b; T("ModemConfigure code=%lu", code); return 1; }

static int HW_EnableInterrupts(void *self)
{
    struct hwloop *h = self;
    if (h) h->irq_enabled = 1;
    T("EnableInterrupts");
    return 1;
}

static int HW_DisableInterrupts(void *self)
{
    struct hwloop *h = self;
    if (h) h->irq_enabled = 0;
    T("DisableInterrupts");
    return 1;
}

static int HW_SetSpeakerVolume(void *self, unsigned long vol)
{ (void)self; T("SetSpeakerVolume %lu", vol); return 1; }

static int HW_Sleep(void *self)  { (void)self; return 1; }

/*
 * DevMgr_Control(dev, 0x0A, 3) runs SignalMgrReset -> CFifo::Reset, which zeroes
 * all four ring cursors and re-prefills Tx, and only THEN calls HW_Wakeup. Real
 * hardware restarts its DMA from the top here. If our cursor keeps free-running
 * we desynchronise from the engine at exactly the moment a call starts.
 */
static int HW_Wakeup(void *self)
{
    struct hwloop *h = self;
    if (h) h->cursor = 0;
    T("Wakeup (ring cursor reset)");
    return 1;
}

static int HW_SetExternalSpeaker(void *self, int on)
{ (void)self; (void)on; return 1; }

/*
 * DAA_RELAY_CODE, decoded from DevMgr_Control(dev,10,code) which computes
 * arg = gRelays[code] & gRelays[0] from a 12-entry table in mod_dev_mgr .data:
 *
 *   0 = program the GPIO output-enable mask (always issued first)
 *   3 = OFF-HOOK  (AnswerStartTraining, DialerDialString)
 *   4 = ON-HOOK   (DataSessionRealHangup, DialerEndDial)
 *
 * `arg` is an opaque board-specific GPIO word, not a mask or a duration --
 * key on `code`, never on `arg`.
 */
#define DAA_RELAY_GPIO_MASK 0
#define DAA_RELAY_OFFHOOK   3
#define DAA_RELAY_ONHOOK    4

static int HW_SetDAARelay(void *self, int code, unsigned long arg)
{
    struct hwloop *h = self;
    if (h) {
        h->daa_relay = (unsigned)code;
        if (code == DAA_RELAY_OFFHOOK)      h->offhook = 1;
        else if (code == DAA_RELAY_ONHOOK)  h->offhook = 0;
    }
    T("SetDAARelay code=%d arg=%lu%s", code, arg,
      code == DAA_RELAY_OFFHOOK ? "  [OFF-HOOK]" :
      code == DAA_RELAY_ONHOOK  ? "  [ON-HOOK]"  : "");
    return 1;
}

static int HW_GetDAARelay(void *self, int gpio)
{
    struct hwloop *h = self;
    (void)gpio;
    return h ? (int)h->daa_relay : 0;
}

static int HW_SetD3(void *self, int i)        { (void)self; (void)i; return 1; }
static int HW_SetACPIState(void *self, unsigned long s) { (void)self; (void)s; return 1; }
static int HW_ArmWakeOnRing(void *self, int i){ (void)self; (void)i; return 1; }

static int HW_BufferSwitch(void *self, short s)
{
    /* Not a buffer switch: in the original this quantised a sample delay and
     * was gated on a field only ever set to zero. No-op. */
    (void)self; (void)s;
    return 1;
}

static int HW_Mute(void *self, unsigned long m) { (void)self; (void)m; return 1; }
static int HW_ConnectHandset(void *self, int a, int b)
{ (void)self; (void)a; (void)b; return 1; }

static int HW_VoiceChannelsSupported(void *self, void *a, void *b)
{
    /* The original returns 0 (mod_basic2.o 0x283c: xor %eax,%eax; ret).
     * Returning non-zero sets sigmgr[0]=1 and enables every voice path with a
     * zero sample count. */
    (void)self; (void)a; (void)b;
    T("VoiceChannelsSupported -> 0");
    return 0;
}

static int HW_SetMemoryAllocator(void *alloc, void *self, void *freefn)
{ (void)alloc; (void)self; (void)freefn; return 1; }

/*
 * hsfpcibasic2-i386.O grew this interface to 41 slots.  The first six
 * entries are support/create/destroy/IRQ/initialise; the modem operations
 * then follow the old table, with two additional hardware operations before
 * Sleep.  Keep the old table above for the 2000 blob: passing it to the new
 * blob shifts every call after HW_Init and corrupts its dispatch arguments.
 */
static int HW_IsSupported(void) { return 1; }
static int HW_NewNoop(void *self, ...)
{
    uintptr_t *args = (uintptr_t *)&self;
    T("new hardware slot self=%p a1=%lu a2=%lu", self,
      (unsigned long)args[1], (unsigned long)args[2]);
    /* Some 7.80 builds place the relay operation in one of the newly added
     * slots.  Preserve the synthetic exchange state when its conventional
     * relay codes appear, regardless of which wrapper slot dispatched it. */
    for (int i = 0; i < g_ninstances; i++) {
        if (g_instances[i] == self) {
            if (args[1] == DAA_RELAY_OFFHOOK) g_instances[i]->offhook = 1;
            if (args[1] == DAA_RELAY_ONHOOK)  g_instances[i]->offhook = 0;
        }
    }
    return 1;
}

static void *NewExportFunctions[41] = {
    (void *)HW_IsSupported,             /*  0 */
    (void *)HW_Create,                  /*  1 */
    (void *)HW_Destroy,                 /*  2 */
    (void *)HW_HookInterrupt,           /*  3 */
    (void *)HW_UnhookInterrupt,         /*  4 */
    (void *)HW_Init,                    /*  5 */
    (void *)HW_NewModemMonitor,         /*  6 */
    (void *)HW_ModemControl,            /*  7 */
    (void *)HW_ModemConfigure,          /*  8 */
    (void *)HW_EnableInterrupts,        /*  9 */
    (void *)HW_DisableInterrupts,       /* 10 */
    (void *)HW_SetSpeakerVolume,        /* 11 */
    (void *)HW_NewNoop,                 /* 12: newer hardware operation */
    (void *)HW_NewNoop,                 /* 13: newer hardware operation */
    (void *)HW_Sleep,                   /* 14 */
    (void *)HW_Wakeup,                  /* 15 */
    (void *)HW_SetExternalSpeaker,      /* 16 */
    (void *)HW_SetDAARelay,             /* 17 */
    (void *)HW_GetDAARelay,             /* 18 */
    (void *)HW_SetD3,                   /* 19 */
    (void *)HW_SetACPIState,            /* 20 */
    (void *)HW_ArmWakeOnRing,           /* 21 */
    (void *)HW_BufferSwitch,            /* 22 */
    (void *)HW_Mute,                    /* 23 */
    (void *)HW_ConnectHandset,          /* 24 */
    (void *)HW_VoiceChannelsSupported,  /* 25 */
    (void *)HW_SetMemoryAllocator,      /* 26 */
    (void *)HW_NewNoop,                 /* 27 */
    (void *)HW_NewNoop,                 /* 28 */
    NULL, NULL, NULL,                   /* 29..31 */
    (void *)HW_NewNoop, (void *)HW_NewNoop, (void *)HW_NewNoop,
    (void *)HW_NewNoop, (void *)HW_NewNoop, (void *)HW_NewNoop,
    (void *)HW_NewNoop, (void *)HW_NewNoop, (void *)HW_NewNoop /* 32..40 */
};

/* Order is the ExportFunctions table recovered from mod_basic2.o .data+0x20. */
static void *ExportFunctions[24] = {
    (void *)HW_Create,                 /*  0 */
    (void *)HW_Destroy,                /*  1 */
    (void *)HW_HookInterrupt,          /*  2 */
    (void *)HW_UnhookInterrupt,        /*  3 */
    (void *)HW_Init,                   /*  4 */
    (void *)HW_ModemMonitor,           /*  5 */
    (void *)HW_ModemControl,           /*  6 */
    (void *)HW_ModemConfigure,         /*  7 */
    (void *)HW_EnableInterrupts,       /*  8 */
    (void *)HW_DisableInterrupts,      /*  9 */
    (void *)HW_SetSpeakerVolume,       /* 10 */
    (void *)HW_Sleep,                  /* 11 */
    (void *)HW_Wakeup,                 /* 12 */
    (void *)HW_SetExternalSpeaker,     /* 13 */
    (void *)HW_SetDAARelay,            /* 14 */
    (void *)HW_GetDAARelay,            /* 15 */
    (void *)HW_SetD3,                  /* 16 */
    (void *)HW_SetACPIState,           /* 17 */
    (void *)HW_ArmWakeOnRing,          /* 18 */
    (void *)HW_BufferSwitch,           /* 19 */
    (void *)HW_Mute,                   /* 20 */
    (void *)HW_ConnectHandset,         /* 21 */
    (void *)HW_VoiceChannelsSupported, /* 22 */
    (void *)HW_SetMemoryAllocator,     /* 23 */
};

void *GetBasic2Funcs(void)
{
    return ExportFunctions;
}

void *GetNewBasic2Funcs(void)
{
    return NewExportFunctions;
}

/* ------------------------------------------------------------- the tick */

void hwloop_tick(void)
{
    for (int i = 0; i < g_ninstances; i++) {
        struct hwloop *h = g_instances[i];
        if (!h || !h->inited || !h->samples) continue;

        unsigned n    = h->blockSamples;
        unsigned ring = h->ringSamples;
        unsigned pos  = h->cursor % ring;

        /* Hand the just-produced Tx block to the transport, and let it fill
         * the Rx block we are about to present to the engine. The rings are
         * circular and a block never straddles the end when ring % block == 0.
         */
        if (g_transport && h->txLine && h->rxLine)
            g_transport(g_transport_ctx, i,
                        h->txLine + pos, h->rxLine + pos, n);

        h->cursor = (h->cursor + n) % ring;

        /* One call per interrupt: (ctx, nLineSamples, nVoiceSamples, 0) */
        h->samples(h->ctx, (unsigned short)n, 0, 0);
    }
}

int hwloop_instance_count(void) { return g_ninstances; }

/*
 * Ring is not a relay poll: it is delivered through the status callback that
 * HW_Init was given, as CommonStatus 0x3FD (HWEventDetected -> RingDetRingDetected).
 * HW_GetDAARelay is never called by either object, so a real modem learns about
 * an incoming call only this way.
 */
#define COMMON_STATUS_RING 0x3FD

void hwloop_send_ring(int idx)
{
    if (idx < 0 || idx >= g_ninstances || !g_instances[idx]) return;
    struct hwloop *h = g_instances[idx];
    if (!h->inited || !h->status) return;
    /* The newer engine has a different context layout from the 2000 blob;
     * ring detection is private to the status callback consumer, so do not
     * inspect the old context offsets here. */
    /*
     * The third argument is a SAMPLE COUNT, not a flag. CRingDetector's
     * SM_LOOK4RINGON accumulates it (this->[0xc4] += arg3) and then accepts the
     * ring only if  acc*loRatio < elapsed < acc*hiRatio, with loRatio=14 and
     * hiRatio=66 microseconds-per-sample. At 16 kHz a sample is 62.5 us, which
     * sits inside that window -- the detector is checking that the reported
     * ring duration is consistent with elapsed real time. Passing 0 kept the
     * accumulator at zero, so `elapsed >= 0` rejected every ring.
     */
    {
        const char *q = getenv("HSF_RINGQ");
        int quantum = q ? atoi(q) : 3;   /* 3 blocks = one 24 ms ring cycle */
        h->status(h->ctx, COMMON_STATUS_RING, quantum, 0);
    }
}

int hwloop_is_offhook(int idx)
{
    if (idx < 0 || idx >= g_ninstances || !g_instances[idx]) return 0;
    return g_instances[idx]->offhook;
}

void hwloop_force_offhook(int idx, int on)
{
    if (idx >= 0 && idx < g_ninstances && g_instances[idx])
        g_instances[idx]->offhook = on != 0;
}

int hwloop_is_running(int idx)
{
    if (idx < 0 || idx >= g_ninstances || !g_instances[idx]) return 0;
    return g_instances[idx]->inited;
}
