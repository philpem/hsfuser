#!/usr/bin/env python3
"""
t_teardown.py - reproduce the ATH crash, with nothing but two modems.

WHY THIS EXISTS. Task #49's SIGSEGV was found on the SIP re-arm path, which made
it look like a SIP problem. It is not: ATH is the first thing in this project
that has ever asked the driver to tear a SESSION down -- every call until now
ended by killing the process -- so the vendor destroy paths had never run. This
strips the reproduction back to the smallest thing that shows it, so the fix can
be iterated on in seconds instead of live calls.

The ladder matters as much as the crash. Each rung adds one piece of session
state, and the first rung that dies is the one that says which state the
teardown cannot handle:

    idle        ATH with the line never seized
    offhook     ATH after ATA, which answers into silence and gives up by itself
    trained     ATH while a V.34 session is up and passing data
    lost        ATH after the FAR END went away -- the live case
    soak        as `lost`, but the call RUNS for a while first

The last rung exists because the live abort did not happen at teardown of a
freshly trained call: it happened after 100 s of data phase, at the moment the
far end went away. `lost` drops carrier two seconds after CONNECT, which is a
different experiment however similar it reads. HSF_SOAK_S sets the hold.

Usage:
    tools/t_teardown.py [rung ...]      default: all of them
"""
import os
import re
import signal
import subprocess
import sys
import time

HERE = os.path.dirname(os.path.abspath(__file__))
BIN = os.path.join(HERE, os.pardir, "build", "hsfuser")
RUNGS = ["idle", "offhook", "trained", "lost", "soak"]


def kill_group(proc):
    """Kill the exchange AND its modem children."""
    try:
        os.killpg(os.getpgid(proc.pid), signal.SIGKILL)
    except (ProcessLookupError, PermissionError):
        proc.kill()
    try:
        proc.wait(timeout=5)
    except subprocess.TimeoutExpired:
        pass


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


def how_it_died(proc):
    rc = proc.poll()
    if rc is None:
        return None
    if rc < 0:
        return f"signal {-rc} ({signal.Signals(-rc).name})"
    return f"exit {rc}"


def start_exchange():
    """Two modems, their own processes, training over the channel."""
    # Own process group: proc.kill() would leave the two modem children
    # spinning a core each. See the same note in exchangetest.py.
    proc = subprocess.Popen([BIN, "exchange", "0"], stdout=subprocess.PIPE,
                            stderr=subprocess.DEVNULL, text=True,
                            start_new_session=True)
    ptys = {}
    end = time.time() + 40
    while time.time() < end and len(ptys) < 2:
        line = proc.stdout.readline()
        if not line:
            break
        m = re.search(r"modem\[(\w+)\].*-> (/dev/pts/\d+)", line)
        if m:
            ptys[m.group(1)] = m.group(2)
    if len(ptys) < 2:
        kill_group(proc)
        raise RuntimeError(f"found {len(ptys)} PTYs, expected 2")
    return proc, ptys


def wait_for(fd, want, secs):
    buf = b""
    end = time.time() + secs
    while time.time() < end:
        buf += drain(fd, 0.2)
        if want in buf:
            return buf
    return buf


def rung_idle():
    """ATH with the line never seized. The control: if this dies, teardown is
    broken generally rather than for a session."""
    proc, ptys = start_exchange()
    b = os.open(ptys["answer"], os.O_RDWR | os.O_NOCTTY | os.O_NONBLOCK)
    time.sleep(3.0)
    os.write(b, b"ATH\r")
    time.sleep(3.0)
    return proc, how_it_died(proc)


def rung_offhook():
    """ATH after ATA answered into silence. The line was seized and released by
    the modem's own timeout, so a session was started but never built."""
    proc, ptys = start_exchange()
    b = os.open(ptys["answer"], os.O_RDWR | os.O_NOCTTY | os.O_NONBLOCK)
    time.sleep(3.0)
    os.write(b, b"ATA\r")
    wait_for(b, b"NO CARRIER", 60)
    os.write(b, b"ATH\r")
    time.sleep(3.0)
    return proc, how_it_died(proc)


def _trained(proc, ptys, trainwait):
    a = os.open(ptys["originate"], os.O_RDWR | os.O_NOCTTY | os.O_NONBLOCK)
    b = os.open(ptys["answer"], os.O_RDWR | os.O_NOCTTY | os.O_NONBLOCK)
    buf_a = buf_b = b""
    end = time.time() + trainwait
    while time.time() < end:
        buf_a += drain(a, 0.2)
        buf_b += drain(b, 0.2)
        if b"CONNECT" in buf_a and b"CONNECT" in buf_b:
            return a, b, True
    return a, b, False


def rung_trained(trainwait=90):
    """ATH on a live V.34 session. Every datapump object exists and is running."""
    proc, ptys = start_exchange()
    a, b, ok = _trained(proc, ptys, trainwait)
    if not ok:
        kill_group(proc)
        return proc, "NO TRAIN (inconclusive)"
    time.sleep(2.0)
    os.write(b, b"ATH\r")
    time.sleep(4.0)
    return proc, how_it_died(proc)


def rung_lost(trainwait=90, hold=2.0):
    """The live case. The FAR end hangs up first, so this modem loses carrier
    and reports NO CARRIER but keeps the line seized -- then ATH."""
    proc, ptys = start_exchange()
    a, b, ok = _trained(proc, ptys, trainwait)
    if not ok:
        kill_group(proc)
        return proc, "NO TRAIN (inconclusive)"
    # Keep reading while we hold, or the PTY master fills and stalls the DTE,
    # which would make the modem unhappy for a reason unrelated to the test.
    end = time.time() + hold
    while time.time() < end:
        drain(a, 0.2)
        drain(b, 0.2)
        if proc.poll() is not None:
            return proc, how_it_died(proc)
    os.write(a, b"ATH\r")                      # far end goes away
    wait_for(b, b"NO CARRIER", 30)
    os.write(b, b"ATH\r")                      # and now us
    time.sleep(4.0)
    return proc, how_it_died(proc)


def rung_soak():
    """`lost`, after the call has actually run. See the note at the top."""
    return rung_lost(hold=float(os.environ.get("HSF_SOAK_S", "120")))


def main():
    want = sys.argv[1:] or RUNGS
    worst = 0
    for name in want:
        fn = globals().get("rung_" + name)
        if not fn:
            print(f"unknown rung {name}; have {', '.join(RUNGS)}")
            return 2
        print(f"\n=== {name} ===")
        proc, died = fn()
        if died is None:
            print(f"  {name:9s} SURVIVED")
            kill_group(proc)
        else:
            print(f"  {name:9s} DIED: {died}")
            if "signal" in died:
                worst = 1
        kill_group(proc)
    return worst


if __name__ == "__main__":
    sys.exit(main())
