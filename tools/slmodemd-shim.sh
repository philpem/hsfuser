#!/bin/sh
#
# slmodemd -e target: makes hsfuser stand in for d-modem.
#
# slmodemd execs its -e program as:
#     <exec> [--sip-* pairs] <dial_string> <audio_fd> <sip_fd>
# (modem_main.c:794-813, confirmed by strace). Without SIP options that is
# argv[1]=dial (normally empty), argv[2]=audio fd, argv[3]=sip/control fd.
#
# hsfuser wants:  modem <audio_fd> <ctl_fd> <role> [dmframe]
#
# The control fd is deliberately NOT wired through. slmodemd sends 324-byte
# socket_frames of type SIP_INFO on it, whereas our control channel speaks
# newline-terminated text -- so passing it would just feed each side noise.
# HSF_NOCTL makes the modem ignore it, and the call is driven with ATA/ATD from
# the DTE instead. Wiring a proper SIP_INFO codec is a separate job.
#
# HSF_ROLE selects originate/answer; default answer, since slmodemd is usually
# the one being told to dial.
set -e
HSFUSER="${HSFUSER:-$(dirname "$0")/../build/hsfuser}"
exec env HSF_NOCTL=1 "$HSFUSER" modem "$2" "$3" "${HSF_ROLE:-answer}" dmframe
