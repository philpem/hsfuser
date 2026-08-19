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
# The control fd carries 324-byte SIP_INFO socket frames. modemlink.c translates
# their MD/MA/SR/SH call-control verbs to and from hsfuser's local state, so it
# is intentionally live; setting HSF_NOCTL would prevent either endpoint from
# entering the transmit state.
#
# HSF_ROLE selects originate/answer; default answer, since slmodemd is usually
# the one being told to dial.
set -e
HSFUSER="${HSFUSER:-$(dirname "$0")/../build/hsfuser}"
exec "$HSFUSER" modem "$2" "$3" "${HSF_ROLE:-answer}" dmframe
