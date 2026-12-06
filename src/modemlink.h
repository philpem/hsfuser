#ifndef HSFUSER_MODEMLINK_H
#define HSFUSER_MODEMLINK_H

/* Wire format on the audio fd. */
#define MODEMLINK_RAW      0   /* our 128-sample 16 kHz blocks; peer paces us */
#define MODEMLINK_DMFRAME  1   /* D-modem 324-byte socket_frames; we pace     */

void modemlink_init(int audio_fd, int ctl_fd, int mode);
void modemlink_service(void);
int  modemlink_alive(void);
int  modemlink_self_paced(void);   /* caller must supply the 8 ms tick itself
                                      (DMFRAME, unless HSF_UNPACED) */

/* Configure the opt-in echo filter after modemlink_init and before exchanging
 * audio. Only the originating OEM standalone caller enables it. */
void modemlink_enable_line_echo(void);

/* Publish the engine's Phase 3 training state on the transport thread before
 * exchanging the next audio block. A false value freezes adaptation. */
void modemlink_set_echo_training(int training);

extern unsigned long modemlink_blocks;
extern unsigned long modemlink_rings;
extern int modemlink_answer_req;
/* HANGUP seen; main.c issues the ATH. Debug only -- see link.h. */
extern int modemlink_hangup_req;
extern unsigned long modemlink_tx_nz, modemlink_rx_nz;
extern unsigned long modemlink_rx_underruns;
extern unsigned long modemlink_frames_in, modemlink_frames_out;
#endif
