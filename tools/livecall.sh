#!/bin/bash
#
# livecall.sh - place one live SIP call, and keep everything it produced.
#
# A call on this bench reaches the PSTN and may cost money, and a given path may
# not behave the same tomorrow. So this is written around ONE idea: capture
# everything, once. Every live measurement can be recomputed from the recording;
# nothing can be recovered that was not recorded.
#
# Usage:
#   tools/livecall.sh <secret-file> <number> [seconds] [label]
#
#   tools/livecall.sh ~/dev/sip-D-modem/asterisk-login-4242.secret 4343 120 ext-to-ext
#
# Everything lands in captures/<date>-<label>/ : the stereo WAV, the full log,
# the effective configuration, and the environment needed to reproduce it.
set -eu

TOP="$(cd "$(dirname "$0")/.." && pwd)"
SECRET="${1:?usage: livecall.sh <secret-file> <number> [seconds] [label]}"
NUMBER="${2:?no number given}"
SECS="${3:-120}"
LABEL="${4:-call}"

[ -r "$SECRET" ] || { echo "cannot read $SECRET" >&2; exit 1; }
[ -x "$TOP/build/hsfuser" ] || { echo "run ./build.sh first" >&2; exit 1; }
[ -x "$TOP/build/hsfsip"  ] || { echo "run ./build-sip.sh first" >&2; exit 1; }

# ---------------------------------------------------------------------------
# Credentials: read at point of use, exported, never echoed, never in argv.
# `set +x` guards against a caller running us under bash -x, which would
# otherwise put the password in their terminal and their scrollback.
# ---------------------------------------------------------------------------
set +x
SIP_SERVER="$(sed -n 's/^Server:[[:space:]]*//p'    "$SECRET" | head -1)"
SIP_USER="$(sed   -n 's/^Extension:[[:space:]]*//p' "$SECRET" | head -1)"
SIP_PASSWORD="$(sed -n 's/^Secret:[[:space:]]*//p'  "$SECRET" | head -1)"
export SIP_SERVER SIP_USER SIP_PASSWORD
[ -n "$SIP_SERVER" ] && [ -n "$SIP_USER" ] && [ -n "$SIP_PASSWORD" ] || {
    echo "could not parse Server/Extension/Secret from $SECRET" >&2; exit 1; }

OUT="$TOP/captures/$(date +%Y%m%d-%H%M%S)-$LABEL"
mkdir -p "$OUT"

# ---------------------------------------------------------------------------
# Media settings. These are the audit's conclusions from docs/pjsip-backend.md,
# not defaults -- above all a jitter buffer with room to GROW, because pinning
# min == max leaves nothing to absorb clock skew and the buffer then starves,
# and section 5 measured that an abrupt slip is the one impairment V.34 cannot
# survive. hsfsip --selfcheck refuses to run if these come out wrong.
# ---------------------------------------------------------------------------
export HSFSIP_JB_MIN_PRE="${HSFSIP_JB_MIN_PRE:-20}"
export HSFSIP_JB_MAX_PRE="${HSFSIP_JB_MAX_PRE:-240}"
export HSFSIP_JB_INIT="${HSFSIP_JB_INIT:-60}"
export HSFSIP_JB_MAX="${HSFSIP_JB_MAX:-500}"
export HSFSIP_JB_DISCARD="${HSFSIP_JB_DISCARD:-none}"
export HSFSIP_STAT_S="${HSFSIP_STAT_S:-15}"

# Dial guards. The number is fixed here and the modem's own ATD digits go
# nowhere, so a destination is always something a human typed -- but a modem
# that fails to train retries, and each retry is a real call.
export HSF_DIAL_ALLOW="${HSF_DIAL_ALLOW:-$NUMBER}"
export HSF_DIAL_MAX="${HSF_DIAL_MAX:-2}"

export HSF_DMODEM="$TOP/build/hsfsip"
export HSF_RECORD="$OUT/audio.wav"
export HSF_TRAINWAIT="${HSF_TRAINWAIT:-90}"

# The record of what produced this capture. Note SIP_PASSWORD is deliberately
# absent -- everything else is here so the run can be repeated.
{
    echo "date:      $(date -Is)"
    echo "label:     $LABEL"
    echo "number:    $NUMBER"
    echo "duration:  ${SECS}s"
    echo "server:    $SIP_SERVER"
    echo "user:      $SIP_USER"
    echo "host:      $(hostname), $(uname -srm)"
    echo "git:       $(git -C "$TOP" rev-parse --short HEAD 2>/dev/null || echo unknown)"
    echo
    env | grep -E '^(HSFSIP_|HSF_)' | grep -v PASSWORD | sort
} > "$OUT/conditions.txt"

echo "== capturing to $OUT =="
sed 's/^/   /' "$OUT/conditions.txt"

# Verify the media config BEFORE dialling: a call placed with a bad jitter
# buffer is a wasted call, and on a trunk a wasted call costs money.
echo "== verifying media configuration =="
"$TOP/build/hsfsip" --selfcheck > "$OUT/selfcheck.log" 2>&1 || {
    echo "MEDIA CONFIG REJECTED -- not dialling. See $OUT/selfcheck.log" >&2
    exit 1; }
echo "   media configuration verified"

echo "== dialling $NUMBER for ${SECS}s =="
set +e
timeout "$SECS" "$TOP/build/hsfuser" sip "$NUMBER" 2>&1 | tee "$OUT/call.log"
rc=$?
set -e

echo "== done (exit $rc) =="
if [ -f "$OUT/audio.wav" ]; then
    ls -l "$OUT/audio.wav" | awk '{print "   audio.wav", $5, "bytes"}'
    # Analyse immediately where possible. A capture of the PROBE's own stimulus
    # yields the full report; a capture of a modem call does not -- the probe
    # needs its known signals to measure response and codec. Either way the
    # audio is the artefact that matters, and echo and delay can still be
    # recovered from arbitrary traffic offline by correlating the two channels.
    PROBE_JSON="$OUT/probe.json" \
        "$TOP/build/hsfuser" probe-file "$OUT/audio.wav" \
        > "$OUT/probe.txt" 2>&1 \
        && echo "   probe report in $OUT/probe.txt" \
        || echo "   (no full probe report -- expected for a modem call; audio kept)"
fi
grep -hoE '\+MRR: [0-9]+, [0-9]+|CONNECT [0-9]+|NO CARRIER' "$OUT/call.log" | sort -u | sed 's/^/   /'
echo "   everything in $OUT"
