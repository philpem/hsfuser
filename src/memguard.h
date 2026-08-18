#ifndef HSFUSER_MEMGUARD_H
#define HSFUSER_MEMGUARD_H

/*
 * Interpose on MemMgr_UnregisterClient so the driver's cached client handle is
 * cleared when the client it names goes away. See memguard.c for the failure
 * this prevents and why the allocator's zero-handle path is the right landing
 * place. Call once, AFTER the modules have initialised -- the interface table
 * does not exist until mod_octopus has run.
 *
 * Returns 0 on success, -1 if the interface could not be reached.
 */
int memguard_install(void);

/* How many times a stale cache was cleared. Zero on a run that never tore a
 * session down; non-zero is not an error, it is the guard doing its job. */
unsigned long memguard_cleared(void);

#endif
