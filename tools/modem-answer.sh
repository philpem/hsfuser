#!/bin/bash
# modem-answer.sh - park a hardware modem in auto-answer so it can be called.
#
#   tools/modem-answer.sh /dev/ttyUSB1 [seconds]
#
# Holds the port open for the duration: releasing it would let the modem drop
# DTR and hang up. Prints whatever the modem reports, so the CONNECT line and
# negotiated rate from ITS side land in the log next to ours -- two independent
# reports of the same call is worth having when the call cannot be repeated.
set -eu
DEV="${1:?usage: modem-answer.sh /dev/ttyUSBn [seconds]}"
SECS="${2:-120}"
exec timeout "$((SECS + 15))" python3 - "$DEV" "$SECS" <<'PY'
import sys, serial, time
dev, secs = sys.argv[1], int(sys.argv[2])
s = serial.Serial(dev, 38400, timeout=1)
# E1 so the log shows what was sent; S0=1 auto-answer on first ring;
# W2 asks for the carrier (DCE) rate on CONNECT rather than the DTE rate.
for cmd in (b'ATZ\r', b'ATE1\r', b'ATW2\r', b'ATS0=1\r'):
    s.write(cmd); time.sleep(0.7)
    print('  <<', s.read(200).decode('ascii', 'replace').replace('\r', ' ').strip(), flush=True)
print(f'  -- {dev} in auto-answer for {secs}s --', flush=True)
end = time.time() + secs
while time.time() < end:
    d = s.read(400)
    if d:
        print('  <<', d.decode('ascii', 'replace').replace('\r', ' ').strip(), flush=True)
s.write(b'\r\nATH\r'); time.sleep(0.5)
s.close()
PY
