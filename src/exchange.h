#ifndef HSFUSER_EXCHANGE_H
#define HSFUSER_EXCHANGE_H
/* Spawn two `hsfuser modem` children and relay between them.
 * max_blocks <= 0 runs until interrupted. */
int exchange_run(const char *self, int max_blocks);
#endif
