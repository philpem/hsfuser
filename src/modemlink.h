#ifndef HSFUSER_MODEMLINK_H
#define HSFUSER_MODEMLINK_H
void modemlink_init(int audio_fd, int ctl_fd);
void modemlink_service(void);
int  modemlink_alive(void);
extern unsigned long modemlink_blocks;
extern unsigned long modemlink_rings;
extern unsigned long modemlink_tx_nz, modemlink_rx_nz;
#endif
