#!/bin/bash
# modem-id.sh - which /dev/ttyUSB* is which modem, asked rather than assumed.
#
# The bench notes are explicit that node names and USB cabling must not be
# assumed stable between test cycles. A mis-identified modem silently attributes
# one device's results to another, which is the kind of error that survives all
# the way into conclusions -- so this is a start-of-cycle ritual, not a one-off.
set -eu
# "${@:-a b c}" quoted expands to ONE word, so with no arguments this used to
# iterate over the single string "/dev/ttyUSB0 /dev/ttyUSB1 /dev/ttyUSB2",
# fail the -c test, and print NOTHING while exiting 0. A start-of-cycle ritual
# that silently identifies nothing is worse than not having one.
if [ $# -gt 0 ]; then
    devs=("$@")
else
    devs=(/dev/ttyUSB0 /dev/ttyUSB1 /dev/ttyUSB2)
fi

found=0
for d in "${devs[@]}"; do
    if [ ! -c "$d" ]; then
        printf '%-16s (no such device)\n' "$d"
        continue
    fi
    found=$((found + 1))
    printf '%-16s ' "$d"
    timeout 15 python3 - "$d" <<'PY' || echo "(no reply)"
import sys, serial, time
try:
    s = serial.Serial(sys.argv[1], 38400, timeout=2)
except Exception as e:
    print("cannot open:", e); raise SystemExit
s.write(b'AT\r'); time.sleep(0.6); s.reset_input_buffer()
# Ask several: no two makes agree on which ATIn carries the model name, and
# the Courier answers ATI3 with a call timer, which looks like an answer and
# is not one. Collect from all of them and prefer a line that actually names
# something -- letters, and not just a version number.
cand = []
for cmd in (b'ATI3\r', b'ATI4\r', b'ATI7\r'):
    s.write(cmd); time.sleep(2.0)
    for ln in s.read(800).decode('ascii', 'replace').splitlines():
        ln = ln.strip()
        if ln and ln not in ('OK', 'AT') and not ln.startswith('ATI'):
            cand.append(ln)
s.close()
named = [c for c in cand if sum(ch.isalpha() for ch in c) >= 4]
print(' | '.join(named[:2]) if named else (cand[0] if cand else '(no identification)'))
PY
done

[ "$found" -gt 0 ] || { echo "no serial devices found -- nothing identified" >&2; exit 1; }
