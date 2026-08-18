#!/usr/bin/env python3
"""
exchangetest.py - end-to-end test of the split (one-modem-per-process) setup.

Starts `hsfuser exchange`, which spawns a modem process per line, discovers the
PTY each one publishes, waits for both to train, then pushes a distinct byte
pattern each way and verifies it. Everything is driven through /dev/pts only --
no internal APIs -- so this exercises the same path a real application would.

Distinct patterns per direction on purpose: a loopback anywhere in the transport
would otherwise look identical to a working link.
"""
import os
import re
import signal
import subprocess
import sys
import time

HERE = os.path.dirname(os.path.abspath(__file__))
BIN = os.path.join(HERE, os.pardir, "build", "hsfuser")


def drain(fd, timeout=0.3):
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


def kill_group(proc):
    """Kill the exchange AND its modem children. See the note in main()."""
    try:
        os.killpg(os.getpgid(proc.pid), signal.SIGKILL)
    except (ProcessLookupError, PermissionError):
        proc.kill()
    try:
        proc.wait(timeout=5)
    except subprocess.TimeoutExpired:
        pass


def main():
    # Own process GROUP, so the modem children die with the exchange.
    #
    # proc.kill() reaches only the exchange itself; its two modem children
    # survive and keep spinning a core each on the driver's real-time loop.
    # Found the hard way -- a pair leaked from a timed-out run sat at 99% CPU
    # for nearly eight hours and quietly loaded the machine for every
    # measurement taken after it, which is precisely the condition this bench
    # cannot tolerate.
    proc = subprocess.Popen([BIN, "exchange", "0"], stdout=subprocess.PIPE,
                            stderr=subprocess.DEVNULL, text=True,
                            start_new_session=True)

    ptys = {}
    end = time.time() + 40
    while time.time() < end and len(ptys) < 2:
        line = proc.stdout.readline()
        if not line:
            break
        # Surface warnings rather than eating them. This loop consumes the
        # exchange's stdout to find the PTYs, so anything it does not match is
        # discarded -- which silently hid the "CHAN_* IGNORED" warning, i.e.
        # exactly the message that says this measurement is not measuring what
        # you asked for.
        if "***" in line:
            print(line.rstrip())
        m = re.search(r"modem\[(\w+)\].*-> (/dev/pts/\d+)", line)
        if m:
            ptys[m.group(1)] = m.group(2)
    if len(ptys) < 2:
        print(f"FAIL: found {len(ptys)} PTYs, expected 2")
        kill_group(proc)
        return 1
    print(f"originate on {ptys['originate']}, answer on {ptys['answer']}")

    a = os.open(ptys["originate"], os.O_RDWR | os.O_NOCTTY | os.O_NONBLOCK)
    b = os.open(ptys["answer"], os.O_RDWR | os.O_NOCTTY | os.O_NONBLOCK)
    rc = 1
    try:
        # The modem processes place the call themselves; just watch for it.
        wait_s = float(os.environ.get("HSF_TRAINWAIT", "180"))
        print(f"waiting for training (up to {wait_s:.0f} s)...")
        buf_a = buf_b = b""
        t_dial = time.time()
        end = time.time() + wait_s
        while time.time() < end:
            buf_a += drain(a, 0.2)
            buf_b += drain(b, 0.2)
            if b"CONNECT" in buf_a and b"CONNECT" in buf_b:
                break
        t_conn = time.time()
        print(f"  originate: {buf_a[-96:]!r}")
        print(f"  answer:    {buf_b[-96:]!r}")
        print(f"  training took {t_conn - t_dial:.1f}s")
        if not (b"CONNECT" in buf_a and b"CONNECT" in buf_b):
            print("FAIL: no CONNECT")
            return 1

        pat_a = bytes((ord('A') + (i % 26)) for i in range(128))
        pat_b = bytes((ord('0') + (i % 10)) for i in range(128))
        os.write(a, pat_a)
        os.write(b, pat_b)

        got_a = got_b = b""
        end = time.time() + 60
        while time.time() < end and (len(got_b) < 128 or len(got_a) < 128):
            got_a += drain(a, 0.2)
            got_b += drain(b, 0.2)

        ok01 = got_b[:128] == pat_a
        ok10 = got_a[:128] == pat_b

        # Throughput, one direction, incompressible payload. A structured
        # pattern gets eaten by V.42bis and measures the compressor instead
        # of the carrier.
        if ok01 and ok10 and os.environ.get("HSF_THROUGHPUT"):
            import random
            rnd = random.Random(1234)
            nbytes = int(os.environ.get("HSF_BULK", "65536"))
            bulk = bytes(rnd.getrandbits(8) for _ in range(nbytes))
            drain(a, 0.5); drain(b, 0.5)

            # Feed continuously; a single write only queues what the PTY
            # buffer holds, which then measures the buffer, not the carrier.
            sent = 0
            got = b""
            t0 = time.time()
            t_first = None
            while time.time() - t0 < 300 and len(got) < nbytes:
                if sent < nbytes:
                    try:
                        k = os.write(a, bulk[sent:sent + 4096])
                        sent += k
                    except BlockingIOError:
                        pass
                chunk = drain(b, 0.05)
                if chunk and t_first is None:
                    t_first = time.time()      # exclude call-setup latency
                got += chunk
            t_end = time.time()

            ok = got[:nbytes] == bulk
            el_total = t_end - t0
            el_steady = (t_end - t_first) if t_first else el_total
            print(f"throughput: {len(got)}/{nbytes} bytes, "
                  f"{'VERIFIED' if ok else 'MISMATCH'}")
            print(f"  including startup : {len(got)/el_total:8.0f} B/s "
                  f"(~{len(got)*8/el_total:6.0f} bps) over {el_total:.1f}s")
            print(f"  steady state      : {len(got)/el_steady:8.0f} B/s "
                  f"(~{len(got)*8/el_steady:6.0f} bps) over {el_steady:.1f}s")
        print(f"originate -> answer: {'VERIFIED' if ok01 else 'FAILED'} "
              f"({len(got_b)} bytes)")
        print(f"answer -> originate: {'VERIFIED' if ok10 else 'FAILED'} "
              f"({len(got_a)} bytes)")
        rc = 0 if (ok01 and ok10) else 1
    finally:
        os.close(a)
        os.close(b)
        kill_group(proc)
    return rc


if __name__ == "__main__":
    sys.exit(main())
