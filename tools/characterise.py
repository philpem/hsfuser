#!/usr/bin/env python3
"""
characterise.py - measure every bench path once, and say what to put in the model.

WHAT THIS IS FOR. A modem call is a poor first probe of an unknown path: V.34
either trains or it does not, and a failure conflates codec, rolloff, level,
loss, clock and echo. So each path is measured TWICE -- once with the line probe,
whose answers we know, and once with the modem -- and the pair is reported side
by side. The probe says what the path is; the modem result then checks a
prediction instead of being an anecdote.

WHAT MAKES IT MORE THAN A WRAPPER AROUND livecall.sh. Two things, and they are
the acceptance test:

  1. One comparable TABLE across paths, in the same units, so "the ATA hop costs
     a rate step" is something you read off rather than infer across directories.
  2. A CHAN_* line per path, so a measured path can be REPRODUCED in impair.c.
     probe.h is explicit that this is the point: the reason to measure a real
     path is to improve the model, not merely to pass or fail it.

PAIRED VERSUS SINGLE-ENDED. Where both ends are ours, the answerer runs the
probe too, so both ends are quiet except when transmitting. That is the only way
echo is measurable: sections 11 and 13 of docs/channel-results.md are
inconclusive because the far end was a modem training, and the noise floor was
set by how loudly it happened to be doing so. Against a hardware modem only a
single-ended run is possible, and the report says which was which rather than
letting them be compared as though they were alike.

SAFETY. The bench PBX reaches the PSTN. The permitted destinations are hardcoded
below, not passed in: livecall.sh's own HSF_DIAL_ALLOW is set from its argument
and therefore cannot refuse what it was told to dial -- it only bounds the
modem's retries. This list is the actual gate.
"""

import argparse
import json
import os
import re
import subprocess
import sys
import time

TOP = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
CAPTURES = os.path.join(TOP, "captures")

# The only numbers this bench is authorised to dial. Hardcoded deliberately;
# see the note above. Anything else is an error that names these.
ALLOWED = {"1901", "1902", "1903", "4242", "4343", "answer"}

# Port 4000 is pjsua's default and is held on this machine by something outside
# this project, which surfaces as "bind() error: Address already in use" and
# reads like a broken tool. Defaults chosen clear of it.
ANS_SIP, ANS_RTP = 5090, 4010
ORIG_SIP, ORIG_RTP = 5092, 4110

SECRET_ANS = os.path.expanduser("~/dev/sip-D-modem/asterisk-login-4343.secret")
SECRET_ORIG = os.path.expanduser("~/dev/sip-D-modem/asterisk-login-4242.secret")


class Path:
    """One bench path: where to dial, and whether we own the far end."""

    def __init__(self, number, label, paired, note, tty=None):
        self.number, self.label = number, label
        self.paired = paired          # can we run our probe at the far end too?
        self.note = note
        # A hardware modem has to be told to answer, and holds the port while it
        # does. None means nothing to arm (the far end is ours).
        self.tty = tty
        self.probe = {}
        self.modem = {}


#
# Device nodes are NOT assumed: running-tests.md section 5 is explicit that they
# move, and tools/modem-id.sh is the start-of-cycle ritual that says which is
# which. Confirmed this cycle: USB0 Oli'Net, USB1 Courier, USB2 SupraExpress.
#
# --only is how you avoid a modem someone else is using. Opening its port would
# take it away from them mid-test, so there is no auto-detection here on
# purpose: the operator says which paths are free.
#
PATHS = [
    Path("4343", "sip-to-sip", True,
         "both ends ours, one PBX, no trunk -- the control case"),
    Path("1902", "courier", False,
         "USR Courier V.34 via the VG204 ATA: reference interop, real hybrid",
         tty="/dev/ttyUSB1"),
    Path("1903", "olinet", False,
         "Oli'Net V92 via the VG204 ATA", tty="/dev/ttyUSB0"),
    Path("1901", "supra", False,
         "SupraExpress 56e via the VG204 ATA", tty="/dev/ttyUSB2"),
]


def sh(cmd, env=None, timeout=300):
    e = dict(os.environ)
    if env:
        e.update(env)
    try:
        p = subprocess.run(cmd, shell=True, cwd=TOP, env=e, timeout=timeout,
                           capture_output=True, text=True)
        return p.returncode, p.stdout + p.stderr
    except subprocess.TimeoutExpired as ex:
        return -1, (ex.stdout or "") + (ex.stderr or "")


def idle(limit=180):
    """Wait until no run of ours is left. A previous answerer outliving the next
    test is what wastes a whole cycle -- it holds the SIP port, --selfcheck
    refuses to dial, and every call in the batch fails for a reason that has
    nothing to do with the path."""
    for _ in range(limit // 5):
        rc, _out = sh("pgrep -c hsfuser")
        if rc != 0:
            return True
        time.sleep(5)
    return False


def newest(pattern):
    """Newest capture directory matching a label."""
    try:
        dirs = [d for d in os.listdir(CAPTURES) if d.endswith("-" + pattern)]
    except FileNotFoundError:
        return None
    return os.path.join(CAPTURES, sorted(dirs)[-1]) if dirs else None


def start_answerer(label, secs, probe_wav=None):
    env = {"HSFSIP_PORT": str(ANS_SIP), "HSFSIP_RTP_PORT": str(ANS_RTP)}
    if probe_wav:
        env["HSF_SIP_PROBE"] = probe_wav
    cmd = (f"tools/livecall.sh {SECRET_ANS} answer {secs} {label} "
           f"> /tmp/.char-ans.log 2>&1 &")
    e = dict(os.environ)
    e.update(env)
    subprocess.Popen(cmd, shell=True, cwd=TOP, env=e)
    # Registration, not a fixed sleep: dialling an unregistered extension just
    # fails, and does so in a way that looks like a path problem.
    for _ in range(30):
        time.sleep(2)
        try:
            if "registration success" in open("/tmp/.char-ans.log").read():
                return True
        except FileNotFoundError:
            pass
    return False


def arm(tty, secs):
    """Put a hardware modem into auto-answer and leave it holding the port.

    Returns the Popen so the caller can stop it: the script holds the tty for
    its whole duration, and leaving it running would deny the device to whoever
    wants it next.
    """
    if not os.access(tty, os.R_OK | os.W_OK):
        print(f"   ! cannot open {tty}; skipping this path")
        return None
    print(f"   arming {tty} to answer for {secs}s")
    return subprocess.Popen(["tools/modem-answer.sh", tty, str(secs)],
                            cwd=TOP, stdout=subprocess.DEVNULL,
                            stderr=subprocess.DEVNULL)


def disarm(proc):
    if not proc:
        return
    proc.terminate()
    try:
        proc.wait(timeout=10)
    except subprocess.TimeoutExpired:
        proc.kill()


def place(number, label, secs, probe_wav=None):
    env = {"HSFSIP_PORT": str(ORIG_SIP), "HSFSIP_RTP_PORT": str(ORIG_RTP)}
    if probe_wav:
        env["HSF_SIP_PROBE"] = probe_wav
    rc, out = sh(f"timeout {secs + 45} tools/livecall.sh "
                 f"{SECRET_ORIG} {number} {secs} {label}",
                 env=env, timeout=secs + 90)
    return out


MRR = re.compile(r"\+MRR: (\d+), (\d+)")


def parse_modem(out, capture):
    """Rates, the right way round. +MRR is <transmit>, <receive> and CONNECT
    reports the RECEIVE rate -- settled in section 15 of channel-results.md
    after six tables had it backwards. Do not reintroduce the old order."""
    r = {}
    m = MRR.search(out)
    if m:
        r["tx"], r["rx"] = int(m.group(1)), int(m.group(2))
    c = re.search(r"CONNECT (\d+)", out)
    if c:
        r["connect"] = int(c.group(1))
    r["modulation"] = (re.search(r"\+MCR: (\w+)", out) or [None, "-"])[1] \
        if re.search(r"\+MCR: (\w+)", out) else "-"
    r["capture"] = capture
    return r


def parse_probe(capture):
    """The probe's own JSON report, which is why it emits one."""
    if not capture:
        return {}
    js = os.path.join(capture, "probe.json")
    if os.path.exists(js):
        try:
            return json.load(open(js))
        except (ValueError, OSError):
            pass
    # Fall back to re-analysing the recording: the WAV is the artefact that
    # matters and everything else can be recomputed from it.
    wav = os.path.join(capture, "audio.wav")
    if not os.path.exists(wav):
        return {}
    rc, _ = sh(f"PROBE_JSON={js} ./build/hsfuser probe-file {wav} "
               f"> {capture}/probe.txt 2>&1", timeout=180)
    if os.path.exists(js):
        try:
            return json.load(open(js))
        except (ValueError, OSError):
            pass
    return {}


def chan_line(p):
    """The CHAN_* that reproduces this path in impair.c. The whole point of
    measuring a real path -- see probe.h."""
    pr = p.probe
    if not pr:
        return "(no probe report -- nothing to reproduce)"
    bits = ["HSF_WIRE=dmframe"]
    snr = pr.get("snr_db")
    if isinstance(snr, (int, float)):
        bits.append(f"CHAN_SNR={snr:.0f}")
    d = pr.get("delay_ms")
    if isinstance(d, (int, float)):
        bits.append(f"CHAN_DELAY_MS={d:.0f}")
    j = pr.get("jitter_ms")
    if isinstance(j, (int, float)) and j > 0:
        bits.append(f"CHAN_JITTER_MS={j:.0f}")
    loss = pr.get("loss")
    if isinstance(loss, (int, float)) and loss > 0:
        bits.append(f"CHAN_LOSS={loss:.4f}")
    ppm = pr.get("clock_ppm")
    if isinstance(ppm, (int, float)) and abs(ppm) >= 1:
        bits.append(f"CHAN_SMOOTH_PPM={ppm:.0f}")
    em = pr.get("echo_ms")
    ed = pr.get("echo_db")
    if isinstance(em, (int, float)) and isinstance(ed, (int, float)):
        bits.append(f"CHAN_ECHO_MS={em:.0f} CHAN_ECHO_DB={ed:.0f}")
    if pr.get("codec"):
        bits.append(f"HSF_COMPAND={pr['codec']}")
    return " ".join(bits) if len(bits) > 1 else "(probe found nothing to model)"


def fmt(v, unit="", nd=1):
    if isinstance(v, (int, float)):
        return f"{v:.{nd}f}{unit}"
    return "-"


def report(paths, out):
    w = out.write
    w("# Bench path characterisation\n\n")
    w("Generated by `tools/characterise.py`. Each path is measured twice: once\n")
    w("with the line probe, whose answers are known, and once with the modem.\n")
    w("The probe says what the path is; the modem result checks a prediction.\n\n")
    w("`+MRR` is `<transmit>, <receive>` and `CONNECT` reports the **receive**\n")
    w("rate — see §15 of channel-results.md.\n\n")

    w("## Rates\n\n")
    w("| path | ends | modulation | tx | rx | note |\n|---|---|---|---|---|---|\n")
    for p in paths:
        m = p.modem
        w(f"| {p.label} ({p.number}) | {'paired' if p.paired else 'single-ended'} "
          f"| {m.get('modulation','-')} | {m.get('tx','-')} | {m.get('rx','-')} "
          f"| {p.note} |\n")

    w("\n## What the probe measured\n\n")
    w("| path | delay | jitter | loss | clock | SNR | echo | codec |\n")
    w("|---|---|---|---|---|---|---|---|\n")
    for p in paths:
        pr = p.probe
        echo = "-"
        if isinstance(pr.get("echo_ms"), (int, float)):
            echo = f"{pr['echo_ms']:.0f} ms @ {fmt(pr.get('echo_db'),' dB',0)}"
        w(f"| {p.label} | {fmt(pr.get('delay_ms'),' ms',0)} "
          f"| {fmt(pr.get('jitter_ms'),' ms')} "
          f"| {fmt(pr.get('loss'),'',4)} "
          f"| {fmt(pr.get('clock_ppm'),' ppm',0)} "
          f"| {fmt(pr.get('snr_db'),' dB',0)} | {echo} "
          f"| {pr.get('codec','-')} |\n")

    w("\n## Reproducing each path in the model\n\n")
    for p in paths:
        w(f"**{p.label}**\n\n```sh\n{chan_line(p)} python3 tools/exchangetest.py\n```\n\n")

    w("## Captures\n\n")
    for p in paths:
        w(f"- **{p.label}**: probe `{p.probe.get('capture','-')}`, "
          f"modem `{p.modem.get('capture','-')}`\n")


def main():
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[1])
    ap.add_argument("--only", help="comma-separated labels to run")
    ap.add_argument("--secs", type=int, default=75, help="seconds per call")
    ap.add_argument("--probe-only", action="store_true")
    ap.add_argument("--modem-only", action="store_true")
    ap.add_argument("-o", "--out", default="docs/path-characterisation.md")
    a = ap.parse_args()

    paths = PATHS
    if a.only:
        want = set(a.only.split(","))
        paths = [p for p in PATHS if p.label in want]
        if not paths:
            sys.exit(f"no such path; have {', '.join(p.label for p in PATHS)}")

    for p in paths:
        if p.number not in ALLOWED:
            sys.exit(f"REFUSING {p.number}: this bench reaches the PSTN and only "
                     f"{', '.join(sorted(ALLOWED))} are authorised.")

    for f in (SECRET_ANS, SECRET_ORIG):
        if not os.access(f, os.R_OK):
            sys.exit(f"cannot read {f}")

    print("== pre-flight ==")
    if not idle():
        sys.exit("a previous hsfuser is still running; not starting")
    print("   no run of ours is left over")

    for p in paths:
        print(f"\n===== {p.label} ({p.number}) -- {p.note} =====")

        if not a.modem_only:
            wav = f"/tmp/.char-{p.label}-probe.wav"
            ans_ok = True
            if p.paired:
                print("   starting the probe answerer (both ends ours)")
                ans_ok = start_answerer(f"char-{p.label}-ans", a.secs + 60, wav)
                if not ans_ok:
                    print("   ! answerer did not register; skipping the probe")
            armed = arm(p.tty, a.secs + 30) if p.tty else None
            if p.tty and not armed:
                ans_ok = False
            if ans_ok:
                print("   probe call")
                place(p.number, f"char-{p.label}-probe", a.secs, wav)
                cap = newest(f"char-{p.label}-probe")
                p.probe = parse_probe(cap)
                p.probe["capture"] = cap
                print(f"   probe: { {k: v for k, v in p.probe.items() if k != 'capture'} }")
            disarm(armed)
            idle()

        if not a.probe_only:
            ans_ok = True
            if p.paired:
                print("   starting the modem answerer")
                ans_ok = start_answerer(f"char-{p.label}-mans", a.secs + 60)
                if not ans_ok:
                    print("   ! answerer did not register; skipping the modem call")
            armed = arm(p.tty, a.secs + 30) if p.tty else None
            if p.tty and not armed:
                ans_ok = False
            if ans_ok:
                print("   modem call")
                out = place(p.number, f"char-{p.label}-modem", a.secs)
                p.modem = parse_modem(out, newest(f"char-{p.label}-modem"))
                print(f"   modem: {p.modem.get('modulation','-')} "
                      f"tx={p.modem.get('tx','-')} rx={p.modem.get('rx','-')}")
            disarm(armed)
            idle()

    path = os.path.join(TOP, a.out)
    with open(path, "w") as f:
        report(paths, f)
    print(f"\n== report written to {a.out} ==")
    report(paths, sys.stdout)
    return 0


if __name__ == "__main__":
    sys.exit(main())
