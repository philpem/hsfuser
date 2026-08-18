#ifndef HSFUSER_MEMGUARD_H
#define HSFUSER_MEMGUARD_H

/*
 * Interpose on MemMgr_UnregisterClient so the driver's cached client handle is
 * cleared when the client it names goes away. See memguard.c for the failure
 * this prevents and why the allocator's zero-handle path is the right landing
 * place. Call once, AFTER the modules have initialised -- the interface table
 * does not exist until mod_octopus has run.
 *
 * Returns 0 on success, or one of the codes below. They are distinguished
 * because they mean opposite things: NO_CACHE is a deliberate build
 * configuration, NO_IFACE is something being wrong.
 */
#define MEMGUARD_NO_IFACE  (-1)   /* the MemMgr interface was not reachable  */
#define MEMGUARD_NO_CACHE  (-2)   /* build.sh split the globals per module   */

int memguard_install(void);

/* How many times a stale cache was cleared. Zero on a run that never tore a
 * session down; non-zero is not an error, it is the guard doing its job. */
unsigned long memguard_cleared(void);

#endif
