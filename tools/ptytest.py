#!/usr/bin/env python3
"""
ptytest.py - drive the two PTY-exposed modems like terminal software would.

Starts `hsfuser pty`, discovers the two pseudo-terminals it publishes, then
places a call from one to the other over the PTYs only -- no internal APIs --
and verifies CONNECT plus a byte stream in both directions.

This is the end-to-end proof that the PTY layer is a working stand-in for the
2.2 TTY driver: anything that can talk to a serial port can talk to these.
"""
import os
import re
import subprocess
import sys
import time

HERE = os.path.dirname(os.path.abspath(__file__))
BIN = os.path.join(HERE, os.pardir, "build", "hsfuser")


def readall(fd, timeout=0.3):
    """Drain a fd for up to `timeout` seconds."""
    out = b""
    end = time.time() + timeout
    while time.time() < end:
        try:
            chunk = os.read(fd, 4096)
            if chunk:
                out += chunk
                continue
        except BlockingIOError:
            pass
        except OSError:
            break
        time.sleep(0.02)
    return out


def expect(fd, want, timeout, label):
    """Accumulate until `want` appears, or timeout."""
    buf = b""
    end = time.time() + timeout
    while time.time() < end:
        buf += readall(fd, 0.2)
        if want in buf:
            return True, buf
    print(f"  [{label}] timed out waiting for {want!r}; got {buf!r}")
    return False, buf


def main():
    proc = subprocess.Popen([BIN, "pty"], stdout=subprocess.PIPE,
                            stderr=subprocess.DEVNULL, text=True)

    # Discover the PTY names from the harness's own startup output.
    ptys = []
    end = time.time() + 30
    while time.time() < end and len(ptys) < 2:
        line = proc.stdout.readline()
        if not line:
            break
        m = re.search(r"modem (\d+) -> (/dev/pts/\d+)", line)
        if m:
            ptys.append(m.group(2))
    if len(ptys) < 2:
        print("FAIL: did not find two PTYs")
        proc.kill()
        return 1
    print(f"modems on {ptys[0]} and {ptys[1]}")

    a = os.open(ptys[0], os.O_RDWR | os.O_NOCTTY | os.O_NONBLOCK)
    b = os.open(ptys[1], os.O_RDWR | os.O_NOCTTY | os.O_NONBLOCK)
    rc = 1
    try:
        readall(a); readall(b)

        print("configuring...")
        for fd in (a, b):
            for cmd in (b"ATE0\r", b"ATM0\r"):
                os.write(fd, cmd)
                readall(fd, 0.5)

        print("modem 1: ATS0=1 (auto-answer)")
        os.write(b, b"ATS0=1\r")
        ok, _ = expect(b, b"OK", 5, "modem1")
        if not ok:
            return 1

        print("modem 0: ATDT5551234")
        os.write(a, b"ATDT5551234\r")

        print("waiting for training (up to 90 s)...")
        ok_a, buf_a = expect(a, b"CONNECT", 90, "modem0")
        ok_b, buf_b = expect(b, b"CONNECT", 20, "modem1")
        print(f"  modem 0: {buf_a!r}")
        print(f"  modem 1: {buf_b!r}")
        if not (ok_a and ok_b):
            print("FAIL: no CONNECT")
            return 1

        # Distinct patterns per direction, so a loopback cannot masquerade.
        pat_a = bytes((ord('A') + (i % 26)) for i in range(128))
        pat_b = bytes((ord('0') + (i % 10)) for i in range(128))
        os.write(a, pat_a)
        os.write(b, pat_b)

        got_a, got_b = b"", b""
        end = time.time() + 30
        while time.time() < end and (len(got_b) < 128 or len(got_a) < 128):
            got_a += readall(a, 0.2)
            got_b += readall(b, 0.2)

        ok01 = got_b[:128] == pat_a
        ok10 = got_a[:128] == pat_b
        print(f"0 -> 1: {'VERIFIED' if ok01 else 'FAILED'} "
              f"({len(got_b)} bytes received)")
        print(f"1 -> 0: {'VERIFIED' if ok10 else 'FAILED'} "
              f"({len(got_a)} bytes received)")
        rc = 0 if (ok01 and ok10) else 1
    finally:
        os.close(a)
        os.close(b)
        proc.kill()
        proc.wait()
    return rc


if __name__ == "__main__":
    sys.exit(main())
