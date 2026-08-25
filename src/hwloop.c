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
#include <unistd.h>
#include "wavio.h"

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

    /* Staging for a split tick: the peer round trip must happen with no engine
     * lock held, but the DMA rings must not be touched while the engine may be
     * running.  Capture Tx and hold the Rx block here across the blocking part
     * so that only short, locked windows touch the rings. */
    uint16_t  stage_tx[HWLOOP_MAX_BLOCK];
    uint16_t  stage_rx[HWLOOP_MAX_BLOCK];
    unsigned  staged_pos;
    int       staged;

    int       inited;
    int       irq_hooked;
    int       irq_enabled;

    /* DAA / call state */
    int       offhook;
    unsigned  daa_relay;

    /* HSF_WAV_DIR: stereo line recording, ch0=Tx ch1=Rx (see wavio.h). */
    struct wavwriter wav;
    int       wav_state;      /* 0 unopened, 1 open, -1 failed/disabled */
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

/*
 * Optional readiness gate for ring delivery.
 *
 * The ring detector is a timed state machine, and events delivered before it
 * exists leave it unable to accept a ring afterwards. For the 2000 blob that is
 * testable directly, because its context layout is known. For the newer engine
 * it is not -- the layout differs and guessing at an offset would be inventing
 * a fact -- so the caller supplies a predicate built on whatever external API
 * it has.
 */
static hwloop_ready_fn g_ring_gate;

void hwloop_set_ring_gate(hwloop_ready_fn fn) { g_ring_gate = fn; }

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
     * 2012 and 2017 are answered 0 on the same reasoning that turned out to be
     * WRONG for 2015 -- which was load-bearing and, answered 0, mis-drove the
     * datapump for the whole call.  Make both settable so the assumption can be
     * tested rather than inherited.  HSF_MON_2012 / HSF_MON_2017.
     */
    if (code == 2012) {
        const char *v = getenv("HSF_MON_2012");
        if (v && *v) { if (b) *(unsigned long *)b = (unsigned long)atoi(v); return 1; }
        return 0;
    }
    /* 2013 asks for the active gain-table index.  The GPL hardware path
     * returns that value through the output pointer; leaving it untouched
     * makes the newer blob consume stack garbage as a coefficient pointer.
     * Index zero selects an uninitialised placeholder in the newer blob's
     * table; index one is the first populated synthetic/default table. */
    if (code == 2013) {
        /*
         * This index selects a transmit gain table, and the value here is a
         * guess.  It matters: the caller's V.34 Tone B is designed at
         * amplitude 5181.1 (CTxV34::Init pushes 0x45a1e8cd with 1200.0 Hz at
         * .text+0x91f30) and SM_CallB applies no scaling of its own, yet the
         * emitted tone measures ~12300 -- 2.38x too hot, enough to overflow
         * the Q15 crest and defeat the far end's tone detector.
         * HSF_GAIN_IDX overrides it so the table can be swept.
         */
        const char *v = getenv("HSF_GAIN_IDX");
        if (b) *(unsigned long *)b = (v && *v) ? (unsigned long)strtoul(v, NULL, 0) : 1;
        return 1;
    }
    /*
     * 27/28 decode in the real module as *out = (0x870 <= devid <= 0x883) --
     * a device-capability range check. The legacy engine drives the DAA relay
     * (SetDAARelay code=3 is observed twice per call) and the newer engine
     * never does, so whether this answer gates relay control is worth being
     * able to flip. HSF_HW_CAPABLE=1 answers as a device inside the range.
     */
    if (code == 27 || code == 28) {
        const char *cap = getenv("HSF_HW_CAPABLE");
        if (b) *(unsigned long *)b = (cap && atoi(cap)) ? 1 : 0;
        return 1;
    }
    /*
     * 2015 is asked once, immediately after Init, and its answer is
     * load-bearing per tick: the blob tests it with `dec %eax; je`, and the
     * return-1 path sets ctx[0x944]=1 / ctx[0x948]=0.  ctx[0x944] is then read
     * and written inside the per-tick DSP handler as a three-state variable,
     * so answering 0 makes that handler take a different branch on every
     * interrupt for the whole call.
     *
     * Answering success is what the hardware does and it is load-bearing:
     * with 0 the originator's V.34 Tone B carries one corrupted sample every
     * 40 (one per tone-phase cycle) and the call never connects; with 1 the
     * corruption vanishes entirely and the call connects.  HSF_MON_2015=0
     * restores the old answer for comparison.
     */
    if (code == 2015) {
        const char *v = getenv("HSF_MON_2015");
        return (v && !atoi(v)) ? 0 : 1;
    }
    if (code == 2017) {
        const char *v = getenv("HSF_MON_2017");
        if (v && *v) { if (b) *(unsigned long *)b = (unsigned long)atoi(v); return 1; }
        return 0;
    }
    /* Other monitor codes have no synthetic PCI status to report. */
    return 0;
}

static int HW_ModemControl(void *self, unsigned long code, void *a, void *b)
{
    T("ModemControl code=%lu a=%p b=%p", code, a, b);
    /*
     * Report failure for codes the real hardware does not handle, rather than
     * blanket success.
     *
     * hsfpcibasic2129_ dispatches 0x7d3..0x7f5 from a jump table and sends
     * everything else to hsfpcibasic2255_, whose own range check is
     * `eax -= 0x7dd; if (eax > 0x1a) return 0`. Code 2002 is 0x7d2, so the
     * subtraction underflows, the check fails, and the genuine module returns
     * 0. This adapter returned 1, telling the engine a control operation had
     * succeeded when the hardware had in fact declined it -- and 2002 is one of
     * only two ModemControl calls a whole call makes.
     */
    if (code == 2002) return 0;
    /*
     * 2000 (0x7d0) is below the same 0x7d3 jump-table base, so the real module
     * declines it exactly as it declines 2002 -- and unlike 2002 this one is
     * called from inside the per-tick DSP handler.  HSF_CTL_2000=1 restores
     * the old blanket success for comparison.
     */
    if (code == 2000) {
        const char *v = getenv("HSF_CTL_2000");
        return (v && atoi(v)) ? 1 : 0;
    }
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
{
    (void)self; (void)a; (void)b;
    T("ModemConfigure code=%lu", code);
    /*
     * Returns 1 unconditionally on the same reasoning that proved WRONG for
     * ModemControl 2000/2002, where the real module declines codes outside its
     * jump table and answering "succeeded" told the engine a configuration had
     * been applied that had not.  HSF_CFG_RET makes the answer settable so the
     * assumption can be tested rather than inherited.
     */
    {
        const char *v = getenv("HSF_CFG_RET");
        if (v && *v) return atoi(v);
    }
    return 1;
}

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

static int HW_Sleep(void *self)  { (void)self; T("Sleep"); return 1; }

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
{ (void)self; T("SetExternalSpeaker %d", on); return 1; }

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
        /*
         * The newer engine NEVER calls slot 15 (HW_Wakeup), so the ring-cursor
         * reset that exists to stay in sync with SignalMgrReset at call setup
         * has never fired for it -- exactly the free-running desynchronisation
         * HW_Wakeup's comment warns about.  Going off-hook is the call-setup
         * marker, so do it here.  Training is self-synchronising and tolerates
         * a cursor offset; data mode does not.
         * TESTED AND REJECTED: applying it makes things strictly worse --
         * connect drops to 0/0 and Tx_Data is never reached at all, against
         * 0/1 with six Tx_Data entries when disabled.  So either the engine
         * does not want the cursor reset here, or off-hook is the wrong
         * moment.  Left in place, DISABLED by default, as a documented
         * negative; HSF_OFFHOOK_RESET=1 re-enables it.
         */
        if (code == DAA_RELAY_OFFHOOK) {
            const char *v = getenv("HSF_OFFHOOK_RESET");
            if (v && atoi(v)) {
                h->cursor = 0;
                T("  (ring cursor reset at off-hook)");
            }
        }
    }
    T("SetDAARelay code=%d arg=%lu%s", code, arg,
      code == DAA_RELAY_OFFHOOK ? "  [OFF-HOOK]" :
      code == DAA_RELAY_ONHOOK  ? "  [ON-HOOK]"  : "");
    return 1;
}

static int HW_GetDAARelay(void *self, int gpio)
{
    struct hwloop *h = self;
    T("GetDAARelay gpio=%d -> %u", gpio, h ? h->daa_relay : 0);
    return h ? (int)h->daa_relay : 0;
}

static int HW_SetD3(void *self, int i)        { (void)self; T("SetD3 %d", i); return 1; }
static int HW_SetACPIState(void *self, unsigned long s) { (void)self; T("SetACPIState %lu", s); return 1; }
static int HW_ArmWakeOnRing(void *self, int i){ (void)self; T("ArmWakeOnRing %d", i); return 1; }

static int HW_BufferSwitch(void *self, short s)
{
    /* Not a buffer switch: in the original this quantised a sample delay and
     * was gated on a field only ever set to zero. No-op. */
    (void)self; (void)s;
    return 1;
}

static int HW_Mute(void *self, unsigned long m) { (void)self; T("Mute %lu", m); return 1; }
static int HW_ConnectHandset(void *self, int a, int b)
{ (void)self; T("ConnectHandset %d %d", a, b); return 1; }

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
{ (void)alloc; (void)self; (void)freefn; T("SetMemoryAllocator"); return 1; }

/*
 * hsfpcibasic2-i386.O grew this interface to 41 slots.  The first six
 * entries are support/create/destroy/IRQ/initialise; the modem operations
 * then follow the old table, with two additional hardware operations before
 * Sleep.  Keep the old table above for the 2000 blob: passing it to the new
 * blob shifts every call after HW_Init and corrupts its dispatch arguments.
 */
static int HW_IsSupported(void) { return 1; }

/* The 41-entry table added slots the 24-entry one did not have. Give each its
 * own identity so a call can be attributed to a slot rather than to "one of
 * the new ones". Slots 27 and 28 resolve to vtable+0x14 and +0x18 in the real
 * module, between Init and the monitor, and are real operations there. */
static int hw_new_slot(int slot, void *self, uintptr_t a1, uintptr_t a2)
{
    T("SLOT %d self=%p a1=%lu(0x%lx) a2=%lu", slot, self,
      (unsigned long)a1, (unsigned long)a1, (unsigned long)a2);
    /*
     * These slots are unidentified, so what they should return is unknown.
     * HSF_SLOT_RET=<slot>:<value>[,...] overrides the default 1 so the answer
     * can be varied experimentally -- e.g. to test whether one of them reports
     * a line sample rate.  (An earlier guess that a1 carried a DAA relay code
     * is disproved: slots 13 and 27 are called during init with a1=0, a2=0,
     * before either modem dials.)
     */
    {
        const char *v = getenv("HSF_SLOT_RET");
        if (v && *v) {
            const char *p = v;
            while (*p) {
                int sl = atoi(p);
                const char *c = strchr(p, ':');
                if (!c) break;
                if (sl == slot) return atoi(c + 1);
                p = strchr(c, ',');
                if (!p) break;
                p++;
            }
        }
    }
    return 1;
}
#define NEWSLOT(n) static int HW_Slot##n(void *self, uintptr_t a1, uintptr_t a2) \
    { return hw_new_slot(n, self, a1, a2); }
NEWSLOT(12) NEWSLOT(13) NEWSLOT(18) NEWSLOT(19) NEWSLOT(20)
NEWSLOT(21) NEWSLOT(22) NEWSLOT(23) NEWSLOT(27) NEWSLOT(28)
NEWSLOT(32) NEWSLOT(33) NEWSLOT(34) NEWSLOT(35) NEWSLOT(36)
NEWSLOT(37) NEWSLOT(38) NEWSLOT(39) NEWSLOT(40)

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
    (void *)HW_Slot12,                  /* 12: newer hardware operation */
    (void *)HW_Slot13,                  /* 13: newer hardware operation */
    (void *)HW_Sleep,                   /* 14 */
    (void *)HW_Wakeup,                  /* 15 */
    /*
     * Slot 16 is SetDAARelay, not SetExternalSpeaker.  Proven at runtime:
     * breakpoints on the two `call *0x40(%eax)` sites in DevMgr_Control
     * (hsfengine644_) show the engine calling this slot with code=5
     * (ONHOOK_PHONETOLINE_NOCALLID) at device open and code=3
     * (OFFHOOK_PHONEOFFLINE) on ATDT -- the same shape as the legacy engine.
     * Statically: slot 16's thunk resolves to vtable+0x5c = hsfpcibasic2121_,
     * which is unmistakably SetDAARelay (3 args, code==0 stores at this+0x2b4,
     * DaaType check at +0x68, GPIO regs 0x24/0x28).  Slot 17 is vtable+0x60 =
     * GetDAARelay.
     *
     * The old naming put SetDAARelay at 17 by analogy with the 24-slot table,
     * so every relay call landed on SetExternalSpeaker -- which was also the
     * only entry here without a trace, so it vanished silently and produced
     * the long-held and wrong belief that this engine never drives the relay.
     *
     * Slots 18-23 were derived from the same bad analogy.  Rather than shift
     * them by one on another guess, they are generic traced slots until each
     * is verified individually; none of them is load-bearing here.
     */
    (void *)HW_SetDAARelay,             /* 16: VERIFIED */
    (void *)HW_GetDAARelay,             /* 17: VERIFIED */
    (void *)HW_Slot18,                  /* 18: unverified */
    (void *)HW_Slot19,                  /* 19: unverified */
    (void *)HW_Slot20,                  /* 20: unverified */
    (void *)HW_Slot21,                  /* 21: unverified, maybe BufferSwitch */
    (void *)HW_Slot22,                  /* 22: unverified */
    (void *)HW_Slot23,                  /* 23: unverified */
    /*
     * 24 and 25 are swapped relative to the 24-slot table.
     *
     * Every slot of the real module's 41-entry table resolves to a
     * monotonically increasing C++ vtable offset except this pair: slot 24 goes
     * to vtable+0x84 and slot 25 to vtable+0x80. Reading the arguments confirms
     * it -- slot 24 arrives with two pointer-shaped values sixteen bytes apart,
     * which is VoiceChannelsSupported(self, *nLine, *nVoice), not
     * ConnectHandset(self, int, int).
     *
     * That matters because of what the two return. VoiceChannelsSupported must
     * report 0, as the comment on it says: a non-zero answer sets sigmgr[0]=1
     * and enables every voice path with a zero sample count. In slot 24 we were
     * answering it with ConnectHandset's unconditional 1.
     */
    (void *)HW_VoiceChannelsSupported,  /* 24: vtable+0x84 */
    (void *)HW_ConnectHandset,          /* 25: vtable+0x80 */
    (void *)HW_SetMemoryAllocator,      /* 26 */
    (void *)HW_Slot27,                  /* 27: real op in the vendor module */
    (void *)HW_Slot28,                  /* 28: real op in the vendor module */
    NULL, NULL, NULL,                   /* 29..31 */
    (void *)HW_Slot32, (void *)HW_Slot33, (void *)HW_Slot34,
    (void *)HW_Slot35, (void *)HW_Slot36, (void *)HW_Slot37,
    (void *)HW_Slot38, (void *)HW_Slot39, (void *)HW_Slot40 /* 32..40 */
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

/*
 * A tick is three steps, and the middle one has opposite constraints to the
 * other two.
 *
 *   capture   [engine lock held]  take the Tx block the engine has produced
 *   exchange  [NO engine lock]    the peer round trip -- blocking, and the
 *                                 pacing: it occupies almost the whole period
 *   deliver   [engine lock held]  install the Rx block, advance the ring, and
 *                                 raise the sample interrupt
 *
 * Two constraints have to hold at once, and the obvious two-way split
 * satisfies only one of them.
 *
 * The vendor driver's periodic worker is a kernel timer at HZ=100, so it runs
 * roughly every 20 ms whatever the sample interrupt is doing. A caller that
 * holds one lock across the whole tick starves it for as long as the peer
 * round trip takes -- measured at 150 ms to 3.9 s against a 20 ms nominal.
 *
 * But the DMA rings still may not be touched while the engine might be inside
 * them. On real hardware the engine's own critical sections disable local
 * interrupts (osservices.c OsCriticalSectionAcquire) precisely so the sample
 * ISR cannot land in the middle of one; a transport writing the rings from a
 * second thread is not covered by that.
 *
 * Staging satisfies both: the rings are touched only inside the locked steps,
 * and only by two 256-byte copies, while the blocking part holds nothing.
 * hwloop_tick() runs all three in order for callers that hold no lock.
 */
/*
 * Where is the engine actually writing?
 *
 * The transport reads the Tx block at the cursor and writes the Rx block at the
 * same place. That is only right if the engine's own FIFO is at the same offset.
 * If it is not, we transmit whatever stale part of the ring we happen to be
 * looking at -- which would look exactly like a datapump that takes seconds to
 * say anything. HSF_RING_DEBUG=1 reports which blocks of each ring hold
 * non-zero samples, against the block we are reading and writing.
 */
static void ring_debug(struct hwloop *h, int idx)
{
    static unsigned long tick;
    unsigned n = h->blockSamples, ring = h->ringSamples, nb = ring / n;
    char tmap[64], rmap[64];
    unsigned b, i, ours = (h->cursor % ring) / n;

    if (!getenv("HSF_RING_DEBUG") || (tick++ % 125) != 0) return;
    if (nb > sizeof(tmap) - 1) nb = sizeof(tmap) - 1;
    for (b = 0; b < nb; b++) {
        unsigned tnz = 0, rnz = 0;
        for (i = 0; i < n; i++) {
            if (h->txLine && h->txLine[b * n + i]) tnz++;
            if (h->rxLine && h->rxLine[b * n + i]) rnz++;
        }
        tmap[b] = tnz ? (b == ours ? 'T' : '+') : (b == ours ? '.' : '-');
        rmap[b] = rnz ? (b == ours ? 'R' : '+') : (b == ours ? '.' : '-');
    }
    tmap[nb] = rmap[nb] = 0;
    fprintf(stderr, "[hw:ring] %d blk=%u/%u tx[%s] rx[%s]\n",
            idx, ours, nb, tmap, rmap);
}

static void capture_one(struct hwloop *h)
{
    unsigned n = h->blockSamples;
    ring_debug(h, 0);

    h->staged_pos = h->cursor % h->ringSamples;
    h->staged = g_transport && h->txLine && h->rxLine
                && n <= HWLOOP_MAX_BLOCK;
    if (h->staged)
        memcpy(h->stage_tx, h->txLine + h->staged_pos, n * sizeof(uint16_t));
}

static void exchange_one(struct hwloop *h, int idx)
{
    if (h->staged)
        g_transport(g_transport_ctx, idx, h->stage_tx, h->stage_rx,
                    h->blockSamples);
}

/*
 * Record the line as this instance's engine experiences it: what it emitted and
 * what it was given, on one timebase.  The offset between the channels is the
 * round-trip delay and is deliberately not compensated (wavio.h).  Opt-in, so
 * the legacy build that shares this file is unaffected unless asked.
 */
/*
 * Point <parent>/latest at the capture directory, so the newest recording can
 * be found without reading a timestamp.  Both modems race to create it, so
 * build it under a private name and rename, which is atomic.
 */
static void wav_link_latest(const char *dir)
{
    char buf[512], tmp[1024], dst[1024];
    const char *parent, *base;
    char *slash;
    size_t l;

    snprintf(buf, sizeof buf, "%s", dir);
    l = strlen(buf);
    while (l > 1 && buf[l - 1] == '/') buf[--l] = '\0';
    slash = strrchr(buf, '/');
    if (slash) { *slash = '\0'; parent = buf; base = slash + 1; }
    else       { parent = "."; base = buf; }
    if (!*base || !strcmp(base, "latest")) return;

    snprintf(tmp, sizeof tmp, "%s/.latest.%d", parent, (int)getpid());
    snprintf(dst, sizeof dst, "%s/latest", parent);
    unlink(tmp);
    if (symlink(base, tmp) != 0) return;
    if (rename(tmp, dst) != 0) unlink(tmp);
}

static void wav_tick(struct hwloop *h, int idx, unsigned n)
{
    const char *dir = getenv("HSF_WAV_DIR");
    if (!dir || !*dir) return;
    if (h->wav_state == 0) {
        char path[512];
        /* Each modem is a separate child with its own instance 0, so the role
         * is what distinguishes the two recordings, not the instance index. */
        const char *role = getenv("HSF_ROLE");
        if (role && *role)
            snprintf(path, sizeof(path), "%s/%s.wav", dir, role);
        else
            snprintf(path, sizeof(path), "%s/line%d-%d.wav", dir, idx,
                     (int)getpid());
        h->wav_state = wav_create_rate(&h->wav, path, 16000) == 0 ? 1 : -1;
        if (h->wav_state == 1) {
            fprintf(stderr, "[hw] recording line %d to %s\n", idx, path);
            wav_link_latest(dir);
        }
        else
            fprintf(stderr, "[hw] cannot record to %s\n", path);
    }
    if (h->wav_state == 1)
        wav_write(&h->wav, (const int16_t *)h->stage_tx,
                  (const int16_t *)h->stage_rx, (int)n);
}

static void deliver_one(struct hwloop *h, int idx)
{
    unsigned n = h->blockSamples;

    /* The rings are circular and a block never straddles the end when
     * ring % block == 0. */
    if (h->staged) {
        /*
         * Where the receive block lands in the ring relative to where the
         * transmit block was taken from.
         *
         * Real hardware has two independent DMA cursors: the play engine is
         * draining Tx some distance behind where the codec is filling Rx, so
         * the engine does not expect the newly arrived Rx block to sit at the
         * same index it just supplied Tx from.  We have always used the same
         * index for both, which is a guess, and it is exactly the kind of
         * contract detail that self-synchronising training tolerates and data
         * mode does not.  HSF_RX_LAG gives that offset in BLOCKS so it can be
         * established rather than assumed.
         */
        unsigned pos = h->staged_pos;
        const char *lg = getenv("HSF_RX_LAG");
        if (lg && *lg) {
            long blk = atol(lg);
            long off = blk * (long)n;
            long p = (long)h->staged_pos + off;
            long ring = (long)h->ringSamples;
            p %= ring; if (p < 0) p += ring;
            pos = (unsigned)p;
        }
        memcpy(h->rxLine + pos, h->stage_rx, n * sizeof(uint16_t));
        wav_tick(h, idx, n);
    }
    h->cursor = (h->cursor + n) % h->ringSamples;

    /* One call per interrupt: (ctx, nLineSamples, nVoiceSamples, 0) */
    /*
     * HSF_SAMPLES_N_MUL scales the sample count reported to the engine without
     * changing how many samples actually move.  Diagnostic only: if the V.34
     * tone phase advance is driven by this count, the emitted probe frequency
     * scales with it.
     */
    {
        const char *m = getenv("HSF_SAMPLES_N_MUL");
        unsigned rn = n;
        if (m && *m) {
            double f = atof(m);
            if (f > 0) rn = (unsigned)(n * f);
        }
        h->samples(h->ctx, (unsigned short)rn, 0, 0);
    }
}

#define HWLOOP_EACH(body) \
    for (int i = 0; i < g_ninstances; i++) { \
        struct hwloop *h = g_instances[i]; \
        if (!h || !h->inited || !h->samples) continue; \
        (void)i; body; \
    }

void hwloop_capture(void)  { HWLOOP_EACH(capture_one(h)) }
void hwloop_exchange(void) { HWLOOP_EACH(exchange_one(h, i)) }
void hwloop_deliver(void)  { HWLOOP_EACH(deliver_one(h, i)) }

void hwloop_tick(void)
{
    HWLOOP_EACH(capture_one(h); exchange_one(h, i); deliver_one(h, i))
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
    /*
     * Readiness, where the caller can establish it.
     *
     * The newer engine reports CSDIAG_MODEM_STATE through its diagnostics
     * channel, so newer_mode installs a gate built on that -- a documented
     * external code rather than a guessed context offset.
     *
     * The 2000 blob has no equivalent: it predates DiagMgr entirely, with no
     * diag symbols and no CSDIAG codes anywhere in its modules. An earlier
     * version of this function read its ring-detector pointer at ctx->[0x34c]
     * directly (mod_dev_mgr 0x506), and that check was restored here on the
     * theory that removing it was what broke the legacy path.
     *
     * It was not, and it is not needed. Measured with the quantum correct and
     * no guard at all: five consecutive exchangetest runs, V.34 33600 and V.32bis
     * 14400, VERIFIED in both directions every time. The regression was the ring
     * quantum alone. So the legacy path reads no internal state here either.
     */
    if (g_ring_gate && !g_ring_gate()) {
        T("-> RING to instance %d DROPPED: engine not ready", idx);
        return;
    }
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
        /*
         * The quantum is the SAMPLE COUNT the detector accumulates, and it only
         * accepts a ring when acc*14 < elapsed_ms < acc*66. So it has to match
         * the cadence the exchange actually rings at: the newer adapter raises
         * one event per 3-block (24 ms) cycle, the legacy exchange one per
         * cycle. 61f42c1 changed the default from 1 to 3 for the newer path and
         * took the legacy path with it, tripling acc against an unchanged
         * cadence so every ring fell below the floor -- 686 rings delivered and
         * the answerer never off-hook.
         */
        /*
         * With every exchange now ringing on the same 24 ms cycle, one rule
         * serves both: quantum 1 puts elapsed/acc at 24, mid-band. The newer
         * exchange previously rang every 24 BLOCKS -- 192 ms -- and used
         * quantum 3 to compensate, which lands at 64 against a ceiling of 66,
         * so any jitter pushed it out of band and the ring was rejected.
         */
        const char *q = getenv("HSF_RINGQ");
        int quantum = q ? atoi(q) : 1;
        h->status(h->ctx, COMMON_STATUS_RING, quantum, 0);
    }
}

int hwloop_is_offhook(int idx)
{
    if (idx < 0 || idx >= g_ninstances || !g_instances[idx]) return 0;
    return g_instances[idx]->offhook;
}

/*
 * Force the hook state, standing in for the relay the synthetic DAA does not
 * have. Set daa_relay to match: HW_GetDAARelay reports that field, and leaving
 * it at zero while offhook is set would have the two disagree about the same
 * line. Nothing in the newer blob polls it today -- a traced call makes no
 * SetDAARelay or GetDAARelay calls at all -- but the inconsistency is real and
 * would read as on-hook if anything ever did.
 */
void hwloop_force_offhook(int idx, int on)
{
    if (idx >= 0 && idx < g_ninstances && g_instances[idx]) {
        g_instances[idx]->offhook = on != 0;
        g_instances[idx]->daa_relay = on ? DAA_RELAY_OFFHOOK : DAA_RELAY_ONHOOK;
    }
}

int hwloop_is_running(int idx)
{
    if (idx < 0 || idx >= g_ninstances || !g_instances[idx]) return 0;
    return g_instances[idx]->inited;
}
