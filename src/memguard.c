/*
 * memguard.c - make the vendor's teardown paths survivable.
 *
 * ATH is the first thing in this project that ever asked the driver to tear a
 * SESSION down; every call before that ended by killing the process, so none of
 * these paths had ever run. Two of them are unsafe, and both are fixed here.
 *
 *   1. Allocating against a client that has just been unregistered  (below)
 *   2. A critical section used after it is destroyed                (at the end)
 *
 *
 * 1. ALLOCATING AGAINST AN UNREGISTERED CLIENT
 *
 * THE BUG. Every module caches "the" MemMgr client handle in a global,
 * ghMemMgrClient, and operator new passes that cached handle to MemMgr_Alloc.
 * Nothing clears the cache when the client is unregistered, so between a
 * teardown and the next registration the global names a client that no longer
 * exists. MemMgr_Alloc then cannot find it, returns NULL, GCC 2.x runs the
 * constructor on NULL anyway, and the driver dies writing a vtable through it.
 *
 * OBSERVED, under gdb on a live ATH (task #49):
 *
 *     UNREGISTER client=0x9296810  ghMemMgrClient=0x9296810   <- the cached one
 *     ...
 *     MemMgr_Alloc:: failed, cann't find hMemClient in ClientsList
 *
 * This happens constantly in normal operation and is normally survivable,
 * because a new session registers and refreshes the global before anything
 * allocates. ATH is fatal because it unregisters and then IMMEDIATELY allocates
 * -- AtKeyAbort takes the session back to idle, which restarts the ring
 * detector, which news a CRingDetector.
 *
 * WHY THIS IS THE FIX AND NOT A WORKAROUND. MemMgr_Alloc already handles a zero
 * handle: it falls back to the MemMgr's own default client, created in
 * MemMgr_Init and never unregistered. Zero is a value the allocator is built to
 * accept. So clearing the cache when it goes stale hands the driver a case it
 * already knows how to serve, rather than a dangling one it does not.
 *
 * WHY IT IS DONE HERE RATHER THAN IN build.sh. The globals are COMMON symbols
 * defined once per module and merged into one by our link -- objcopy
 * --localize-symbols silently ignores COMMON, so the privatisation the build
 * claims never applied to them. Splitting them back out is the tempting fix and
 * it does not work: measured, at two scopes, it stops the modem training at all
 * (build.sh records this beside PRIVATE_COMMON). The modules do not each set
 * their own handle in practice. Interposing on the interface leaves the sharing
 * alone and fixes the staleness, which is the part that actually bites.
 */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>

#include "memguard.h"

/*
 * Slot 9 of the vendor's MemMgr interface table. Verified against the table's
 * own contents rather than assumed: +0x20 RegisterClient, +0x24
 * UnregisterClient, +0x28 Alloc, +0x2c Free -- and +0x28 agrees with the
 * `call *0x28(%edx)` that operator new compiles to.
 */
#define MEMMGR_SLOT_UNREGISTER  9

/* Exported by mod_octopus through its __ksymtab; returns &MemMgrInterface,
 * which is itself local and so cannot be named directly. */
extern void *MemMgrGetInterface(void);

/*
 * The cached handle, merged across every module by the link.
 *
 * WEAK on purpose. build.sh's PRIVATE_COMMON can rename this per module, which
 * is the other candidate fix for the same bug; if anyone turns that on, the
 * merged symbol stops existing and a strong reference would fail the LINK. The
 * two approaches are mutually exclusive, and the honest way to express that is
 * to notice at run time and say so, rather than to break the build of a
 * configuration someone deliberately selected.
 */
extern void *ghMemMgrClient __attribute__((weak));

typedef int (*unregister_fn)(void *inst, void *client);

static unregister_fn g_real_unregister;
static unsigned long g_cleared;

static int guarded_unregister(void *inst, void *client)
{
    /*
     * Only when it is the cached one. Clearing unconditionally would throw away
     * a handle that is still live and push every later allocation onto the
     * default client for no reason.
     */
    if (client && client == ghMemMgrClient) {
        ghMemMgrClient = NULL;
        g_cleared++;
    }
    return g_real_unregister(inst, client);
}

int memguard_install(void)
{
    void **iface = (void **)MemMgrGetInterface();

    /* Renamed per module by PRIVATE_COMMON: there is no shared cache to guard,
     * and whatever protects that build is not this. */
    if (&ghMemMgrClient == NULL) return MEMGUARD_NO_CACHE;
    if (!iface || !iface[MEMMGR_SLOT_UNREGISTER]) return MEMGUARD_NO_IFACE;
    if (g_real_unregister) return 0;               /* already installed */

    g_real_unregister = (unregister_fn)iface[MEMMGR_SLOT_UNREGISTER];
    iface[MEMMGR_SLOT_UNREGISTER] = (void *)guarded_unregister;
    return 0;
}

unsigned long memguard_cleared(void)
{
    return g_cleared;
}


/* ------------------------------------------------------------------------
 * 2. A CRITICAL SECTION USED AFTER IT IS DESTROYED
 *
 * The vendor's OSCriticalSectionDestroy is literally kfree(p) -- two copies,
 * byte-identical. build.sh weakens both so this strong definition replaces
 * them, the same weaken-and-replace it already uses for CDbgScr::Format.
 *
 * WHAT IT FIXES. The Automode element's critical section is created when
 * training starts and destroyed on carrier loss:
 *
 *   alloc  AnswerRingSeenGoToTraining -> AnswerStartTraining
 *            -> SessionMgrControl -> DataSessionControl
 *            -> DevMgr_ActivateMsParams -> ElementInit -> Element_AutomodeInit
 *            -> RTMgr_CriticalSectionCreate -> OSCriticalSectionCreate
 *   free   DispatchAsyncCall -> ExecuteAsyncCall -> debComplete
 *            -> DataSessionCarrierLost -> DataSessionRealHangup
 *            -> DevMgr_Control -> ElementClose -> Element_AutomodeClose
 *            -> RTMgr_CriticalSectionDestroy -> OSCriticalSectionDestroy
 *
 * Something then ACQUIRES it. OSCriticalSectionAcquire is `pushfd; pop [p]`, so
 * the acquire writes EFLAGS into the freed four bytes -- and the low byte of
 * EFLAGS always has bit 1 set, which is exactly the 0x02 and 0x06 the tracker
 * saw. glibc keeps its tcache forward pointer in those same bytes, hence
 * "malloc(): unaligned tcache chunk detected" at the next small allocation.
 *
 * WHY LEAK RATHER THAN FIND THE ACQUIRER. The acquirer holds a stale pointer
 * from before the close, and finding it means following object lifetimes
 * through code we do not have. Four bytes per session is not worth that: an
 * answerer taking a call a minute leaks a quarter of a kilobyte a day. The
 * write then lands on memory nobody else owns, which is the whole problem
 * removed.
 *
 * This is a containment, not a repair -- the driver still uses a dead object,
 * it just can no longer hurt anything by it. If the stale acquirer is ever
 * identified, fix that and delete this.
 * ------------------------------------------------------------------------ */
void OSCriticalSectionDestroy(void *cs)
{
    (void)cs;
}
