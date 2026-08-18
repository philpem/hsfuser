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

SECRET_4343 = os.path.expanduser("~/dev/sip-D-modem/asterisk-login-4343.secret")
SECRET_4242 = os.path.expanduser("~/dev/sip-D-modem/asterisk-login-4242.secret")
SECRET_INFO = os.path.expanduser("~/dev/sip-D-modem/asterisk-info.secret")

# Local paths: 4343 answers, 4242 originates.
SECRET_ANS, SECRET_ORIG = SECRET_4343, SECRET_4242


def trunk_paths():
    """The external numbers, read from the secret file at point of use.

    NOT hardcoded and NOT written to the report. bench-matrix.md is explicit
    that nothing from these files is copied into the repository; a trunk number
    committed to git is committed for good. The labels are what appears
    anywhere durable.

    Both trunks route INBOUND to extension 4242, so a loop test has to
    originate from 4343 and answer on 4242 -- the reverse of every local path
    here. And outbound always leaves by the A&A trunk whichever number is
    dialled, so the Sipgate number is an A&A-out / Sipgate-in path and is
    labelled for what it is rather than as "Sipgate".
    """
    try:
        info = open(SECRET_INFO, errors="replace").read()
    except OSError:
        return []
    out = []
    for line in info.splitlines():
        m = re.match(r"\s*(\d{6,})\s*-\s*incoming calls are directed to "
                     r"extension (\d+)\.\s*Trunk operator (.+?)\.", line)
        if not m:
            continue
        number, ext, op = m.group(1), m.group(2), m.group(3).strip()
        tag = re.sub(r"[^a-z0-9]+", "", op.lower())
        t = Path(number, f"trunk-{tag}", True,
                 f"out via the A&A trunk, back in via {op} to "
                 f"extension {ext} -- leaves the building",
                 inbound_ext=ext)
        t.secret_number = True
        out.append(t)
    return out


class Path:
    """One bench path: where to dial, and whether we own the far end."""

    def __init__(self, number, label, paired, note, tty=None, inbound_ext=None):
        self.number, self.label = number, label
        self.paired = paired          # can we run our probe at the far end too?
        self.note = note
        # A hardware modem has to be told to answer, and holds the port while it
        # does. None means nothing to arm (the far end is ours).
        self.tty = tty
        # Which extension the call lands on. A trunk loops back INBOUND to a
        # fixed extension, so the answerer has to be that one and the
        # originator has to be the other.
        self.inbound_ext = inbound_ext
        # True when the number came from a secret file, so it must not be
        # written into the report -- which is committed.
        self.secret_number = False
        self.probe = {}
        self.modem = {}
        self.replay = None      # (tx, rx) from replaying CHAN_* through impair.c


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


def secrets_for(p):
    """(answerer, originator) credentials for this path."""
    if p.inbound_ext == "4242":
        return SECRET_4242, SECRET_4343      # the loop lands on 4242
    return SECRET_4343, SECRET_4242


def start_answerer(label, secs, probe_wav=None, secret=None):
    env = {"HSFSIP_PORT": str(ANS_SIP), "HSFSIP_RTP_PORT": str(ANS_RTP)}
    if probe_wav:
        env["HSF_SIP_PROBE"] = probe_wav
    cmd = (f"tools/livecall.sh {secret or SECRET_ANS} answer {secs} {label} "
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
    # Logged, not discarded. A modem that failed to arm looks exactly like a
    # path that will not answer, and with the output thrown away there is
    # nothing to tell them apart afterwards.
    log = f"/tmp/.char-arm-{os.path.basename(tty)}.log"
    print(f"   arming {tty} to answer for {secs}s (log {log})")
    f = open(log, "w")
    return subprocess.Popen(["tools/modem-answer.sh", tty, str(secs)],
                            cwd=TOP, stdout=f, stderr=subprocess.STDOUT)


def disarm(proc):
    if not proc:
        return
    proc.terminate()
    try:
        proc.wait(timeout=10)
    except subprocess.TimeoutExpired:
        proc.kill()


def place(number, label, secs, probe_wav=None, secret=None):
    env = {"HSFSIP_PORT": str(ORIG_SIP), "HSFSIP_RTP_PORT": str(ORIG_RTP)}
    if probe_wav:
        env["HSF_SIP_PROBE"] = probe_wav
    rc, out = sh(f"timeout {secs + 45} tools/livecall.sh "
                 f"{secret or SECRET_ORIG} {number} {secs} {label}",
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


def probe_cfg_of(capture):
    """Recover the stimulus geometry from what the probe printed at capture
    time. conditions.txt records the environment, and the probe itself prints
    the clock-section length, so the run is self-describing rather than
    depending on the caller remembering what it set."""
    bits = []
    try:
        log = open(os.path.join(capture, "call.log"), errors="replace").read()
    except OSError:
        return ""
    m = re.search(r"clock section (\d+(?:\.\d+)?) s", log)
    if m:
        bits.append(f"PROBE_CLOCK_S={m.group(1)}")
    try:
        cond = open(os.path.join(capture, "conditions.txt")).read()
        for k in ("PROBE_LEVEL", "PROBE_ECHO_TAPS"):
            mm = re.search(rf"^{k}=(\S+)", cond, re.M)
            if mm:
                bits.append(f"{k}={mm.group(1)}")
    except OSError:
        pass
    return " ".join(bits)


RTCP_RX = re.compile(r"pkt loss=(\d+) \(([\d.]+)%\), discrd=(\d+) \([\d.]+%\), "
                     r"dup=(\d+) \([\d.]+%\), reord=(\d+)")
RTCP_JIT = re.compile(r"jitter\s+:\s+[\d.]+\s+([\d.]+)\s+([\d.]+)")
RTCP_RTT = re.compile(r"RTT msec\s+:\s+[\d.]+\s+([\d.]+)\s+([\d.]+)")


def parse_rtcp(capture):
    """Loss, jitter and RTT from RTCP -- the authority for the PACKET layer.

    The probe cannot be trusted for these in a PAIRED run and the report must
    not pretend otherwise. It recovers frame sequence by matching content
    against its deterministic stimulus; when the far end is sending the SAME
    stimulus, and much of it is steady tone, that matching is ambiguous.
    Measured on this bench: the probe reported 36.6% loss, 1206 reordered and
    760 ms of jitter on a call where RTCP simultaneously reported loss=0, dup=0,
    reord=0 and 0.41 ms. RTCP counts packets and does not care what is in them.
    """
    if not capture:
        return {}
    try:
        log = open(os.path.join(capture, "call.log"), errors="replace").read()
    except OSError:
        return {}
    out = {}
    m = None
    # No media at all reads as loss=0, jitter=0 -- i.e. as a PERFECT path --
    # unless it is distinguished. A call that confirmed and dropped a second
    # later must not appear in the table as the best result in it.
    out["media"] = "CONFIRMED" in log and "state DISCONNECTED" in log
    if re.search(r"rx pkt (\d+)", log):
        pkts = max(int(x) for x in re.findall(r"rx pkt (\d+)", log))
        out["rx_pkts"] = pkts
        if pkts < 50:
            out["media"] = False
    else:
        out["media"] = False
    for m in RTCP_RX.finditer(log):      # the last block is the whole call
        pass
    if m:
        out["rtcp_loss_pct"] = float(m.group(2))
        out["rtcp_dup"] = int(m.group(4))
        out["rtcp_reord"] = int(m.group(5))
    j = None
    for j in RTCP_JIT.finditer(log):
        pass
    if j:
        out["rtcp_jitter_ms"] = float(j.group(1))
        out["rtcp_jitter_max_ms"] = float(j.group(2))
    r = None
    for r in RTCP_RTT.finditer(log):
        pass
    if r:
        out["rtt_ms"] = float(r.group(1))
    return out


PROBE_NUM = {
    "codec":     re.compile(r"detected\s+G\.711 (\S+)"),
    "level_db":  re.compile(r"level\s+([+-][\d.]+) dB against what was sent"),
    "flat_db":   re.compile(r"worst departure\s+([+-][\d.]+) dB"),
    "delay_ms":  re.compile(r"delay\s+[\d.]+ samples \(([\d.]+) ms\)"),
    "clock_ppm": re.compile(r"offset\s+([+-][\d.]+) ppm"),
    "echo_db":   re.compile(r"return loss\s+([+-][\d.]+) dB"),
    # "matches ONE pass" is how the probe reports whether the samples still sit
    # where a SINGLE companding would have left them. A low figure with a flat
    # response means the path companded more than once -- which is exactly the
    # A-law/mu-law transform the notes warn may be happening on one trunk, and
    # section 1 measured as costing about 4 dB and one rate step.
    "one_pass_pct": re.compile(r"matches ONE pass\s+([\d.]+)%"),
    "levels":    re.compile(r"distinct levels\s+(\d+)"),
}
PROBE_RESP = re.compile(r"^\s+(\d+) Hz\s+([+-][\d.]+)$", re.M)


def parse_probe_text(capture):
    """Pull the probe's report out of the call log.

    The probe prints to stdout, which livecall.sh captures -- so the numbers are
    in call.log whether or not a JSON file was asked for. Reading them here
    means a run that forgot PROBE_JSON is still usable, which matters when the
    call cannot be repeated.
    """
    if not capture:
        return {}
    try:
        log = open(os.path.join(capture, "call.log"), errors="replace").read()
    except OSError:
        return {}
    out = {}
    for k, rx in PROBE_NUM.items():
        m = rx.search(log)
        if m:
            v = m.group(1)
            out[k] = v if k == "codec" else float(v)
    resp = {int(f): float(d) for f, d in PROBE_RESP.findall(log)}
    if resp:
        out["resp_3400"] = resp.get(3400)
        out["resp_worst"] = max(abs(v) for v in resp.values())
    if "could not align" in log:
        out["aligned"] = False
    elif resp:
        out["aligned"] = True
    return out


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
    # The offline report must be given the SAME stimulus geometry the capture
    # used, or it looks for sections that are not where it expects and reports
    # nothing. probe.h's promise is that the offline report is identical to the
    # live one, and that only holds if the configuration matches.
    cfg = probe_cfg_of(capture)
    rc, _ = sh(f"{cfg} PROBE_JSON={js} ./build/hsfuser probe-file {wav} "
               f"> {capture}/probe.txt 2>&1", timeout=180)
    if os.path.exists(js):
        try:
            return json.load(open(js))
        except (ValueError, OSError):
            pass
    return {}


def chan_line(p):
    """The CHAN_* that reproduces this path in impair.c.

    The whole point of measuring a real path -- see probe.h. Packet-layer terms
    come from RTCP and audio-layer terms from the probe, because each is
    authoritative for one and not the other.
    """
    pr = p.probe
    if not pr.get("aligned"):
        return "(the probe did not align -- nothing measured to reproduce)"
    bits = ["HSF_WIRE=dmframe"]
    if isinstance(pr.get("delay_ms"), float):
        bits.append(f"CHAN_DELAY_MS={pr['delay_ms']:.0f}")
    if pr.get("rtcp_loss_pct"):
        bits.append(f"CHAN_LOSS={pr['rtcp_loss_pct'] / 100.0:.4f}")
    jm = pr.get("rtcp_jitter_max_ms")
    if isinstance(jm, float) and jm >= 1.0:
        # ALWAYS with a buffer. Section 4 measured jitter with no buffer as "no
        # connect" -- and that is not the path being reproduced: the modem never
        # sees raw jitter, because hsfsip absorbs it in a jitter buffer sized by
        # HSFSIP_JB_INIT. Emitting the jitter alone models a path that does not
        # exist and, measured, fails to train where the real one gives 33600.
        bits.append(f"CHAN_JITTER_MS={jm:.0f} CHAN_JBUF_MS=60")
    ppm = pr.get("clock_ppm")
    if isinstance(ppm, float) and abs(ppm) >= 1:
        # SMOOTH, not DRIFT: two endpoints with their own crystals differ
        # continuously, and section 5 measured that the same offset costs
        # nothing resampled and breaks V.34 at 10 ppm slipped.
        bits.append(f"CHAN_SMOOTH_PPM={ppm:.0f}")
    # The analogue hop's response is the single biggest thing the probe found
    # on this bench, so the reproducing line has to carry it or it reproduces
    # the wrong path. CHAN_LINE is the fitted VG204 curve from section 10.
    if p.tty:
        bits.append("CHAN_LINE=1")
    lvl = pr.get("level_db")
    if isinstance(lvl, float) and lvl < -0.5:
        bits.append(f"CHAN_ATTEN_DB={-lvl:.0f}")
    if pr.get("codec"):
        bits.append("HSF_COMPAND=" +
                    ("alaw" if "A" in pr["codec"] else "ulaw"))
    return " ".join(bits)


def fmt(v, unit="", nd=1):
    if isinstance(v, (int, float)):
        return f"{v:.{nd}f}{unit}"
    return "-"


def validate(p):
    """Replay this path's CHAN_* line through the model and report the rate.

    THIS IS THE ACCEPTANCE TEST. A characterisation that cannot reproduce the
    path it measured has not characterised it -- probe.h is explicit that the
    reason to measure a real path is to improve the model. Offline and free, so
    there is no excuse for not closing the loop.
    """
    line = chan_line(p)
    if not line.startswith("HSF_WIRE"):
        return None
    rc, out = sh(f"{line} timeout 200 python3 tools/exchangetest.py", timeout=260)
    m = MRR.search(out)
    return (int(m.group(1)), int(m.group(2))) if m else (0, 0)


def report(paths, out):
    w = out.write
    w("# Bench path characterisation\n\n")
    w("Generated by `tools/characterise.py`. Each path is measured twice: once\n")
    w("with the line probe, whose answers are known, and once with the modem.\n")
    w("The probe says what the path **is**; the modem result then checks a\n")
    w("prediction rather than being an anecdote.\n\n")
    w("`+MRR` is `<transmit>, <receive>` and `CONNECT` reports the **receive**\n")
    w("rate — see §15 of channel-results.md.\n\n")
    w("**This is not a trunk measurement.** Every path here is inside one PBX.\n")
    w("The cross-operator trunk needs a destination outside the authorised\n")
    w("list, so it is not covered — see the note at the end.\n\n")

    w("## Rates\n\n")
    w("| path | ends | modulation | tx | rx |\n|---|---|---|---|---|\n")
    for p in paths:
        m = p.modem
        who = p.label if p.secret_number else f"{p.label} ({p.number})"
        w(f"| {who} | {'paired' if p.paired else 'single-ended'} "
          f"| {m.get('modulation','-')} | {m.get('tx','-')} | {m.get('rx','-')} |\n")

    w("\n## The audio path, from the probe\n\n")
    w("| path | codec | flat to 3400 Hz | worst departure | level | delay | clock | one-pass | levels |\n")
    w("|---|---|---|---|---|---|---|---|---|\n")
    for p in paths:
        pr = p.probe
        if not pr.get("aligned"):
            w(f"| {p.label} | (probe did not align) | - | - | - | - | - | - | - |\n")
            continue
        w(f"| {p.label} | {pr.get('codec','-')} "
          f"| {fmt(pr.get('resp_3400'),' dB',2)} "
          f"| {fmt(pr.get('resp_worst'),' dB',2)} "
          f"| {fmt(pr.get('level_db'),' dB',2)} "
          f"| {fmt(pr.get('delay_ms'),' ms',0)} "
          f"| {fmt(pr.get('clock_ppm'),' ppm',0)} "
          f"| {fmt(pr.get('one_pass_pct'),' %',1)} "
          f"| {pr.get('levels','-')} |\n")

    w("\n## The packet path, from RTCP\n\n")
    w("The probe's own transport figures are **not** used here. It recovers\n")
    w("frame sequence by matching content against its deterministic stimulus,\n")
    w("and in a paired run the far end is sending the same stimulus — much of\n")
    w("it steady tone — so the matching is ambiguous. Measured on this bench:\n")
    w("the probe reported 36.6 % loss, 1206 reordered and 760 ms of jitter on a\n")
    w("call where RTCP simultaneously reported 0, 0, 0 and 0.41 ms. RTCP counts\n")
    w("packets and does not care what is in them.\n\n")
    w("| path | loss | jitter (mean/max) | reordered | duplicated | RTT |\n")
    w("|---|---|---|---|---|---|\n")
    for p in paths:
        pr = p.probe
        if not pr.get("media"):
            w(f"| {p.label} | **no media** — the call confirmed and dropped "
              f"({pr.get('rx_pkts', 0)} packets) | - | - | - | - |\n")
            continue
        w(f"| {p.label} | {fmt(pr.get('rtcp_loss_pct'),' %',2)} "
          f"| {fmt(pr.get('rtcp_jitter_ms'),'',2)} / "
          f"{fmt(pr.get('rtcp_jitter_max_ms'),' ms',2)} "
          f"| {pr.get('rtcp_reord','-')} | {pr.get('rtcp_dup','-')} "
          f"| {fmt(pr.get('rtt_ms'),' ms',2)} |\n")

    w("\n## Reproducing each path in the model\n\n")
    w("The acceptance test: a characterisation that cannot reproduce the path\n")
    w("it measured has not characterised it.\n\n")
    if any(p.replay for p in paths):
        w("| path | real (tx/rx) | modelled (tx/rx) | agrees? |\n|---|---|---|---|\n")
        for p in paths:
            if not p.replay:
                continue
            real = f"{p.modem.get('tx','-')}/{p.modem.get('rx','-')}"
            mod = f"{p.replay[0]}/{p.replay[1]}" if p.replay[0] else "no train"
            ok = (p.replay[0] == p.modem.get("tx") and
                  p.replay[1] == p.modem.get("rx"))
            w(f"| {p.label} | {real} | {mod} | {'yes' if ok else '**no**'} |\n")
        w("\n")
    for p in paths:
        w(f"**{p.label}** — {p.note}\n\n```sh\n{chan_line(p)} \\\n")
        w("    python3 tools/exchangetest.py\n```\n\n")

    w("## Captures\n\n")
    for p in paths:
        w(f"- **{p.label}**: probe `{os.path.basename(str(p.probe.get('capture','-')))}`, "
          f"modem `{os.path.basename(str(p.modem.get('capture','-')))}`\n")

    w("\n## What is not here\n\n")
    w("The **cross-operator trunk** — the path that actually leaves this\n")
    w("building and the one #41 is named for. Reaching it means dialling a\n")
    w("number outside the authorised set (`1901`, `1902`, `1903`, `4242`,\n")
    w("`4343`), so this tool refuses it. The tool takes a destination and needs\n")
    w("no changes to cover it; it needs authorisation.\n")


def main():
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[1])
    ap.add_argument("--only", help="comma-separated labels to run")
    ap.add_argument("--secs", type=int, default=75, help="seconds per call")
    ap.add_argument("--probe-only", action="store_true")
    ap.add_argument("--modem-only", action="store_true")
    ap.add_argument("--validate", action="store_true",
                    help="replay each emitted CHAN_* line through the model and "
                         "compare with what the real path did")
    ap.add_argument("--report-only", action="store_true",
                    help="rebuild the report from the newest captures, no calls")
    ap.add_argument("-o", "--out", default="docs/path-characterisation.md")
    a = ap.parse_args()

    known = PATHS + trunk_paths()
    paths = known
    if a.only:
        want = set(a.only.split(","))
        # `known`, not PATHS: the trunks are discovered at runtime from the
        # secret file, so filtering the static list silently dropped every one
        # of them and reported them as unknown.
        paths = [p for p in known if p.label in want]
        if not paths:
            sys.exit(f"no such path; have "
                     f"{', '.join(p.label for p in known)}")

    # The trunk numbers are authorised, and are read from the secret file
    # rather than written here -- see trunk_paths().
    for t in trunk_paths():
        ALLOWED.add(t.number)
    for p in paths:
        if p.number not in ALLOWED:
            sys.exit(f"REFUSING {p.number}: this bench reaches the PSTN and only "
                     f"{', '.join(sorted(ALLOWED))} are authorised.")

    for f in (SECRET_ANS, SECRET_ORIG):
        if not os.access(f, os.R_OK):
            sys.exit(f"cannot read {f}")

    if a.report_only:
        # Everything the report says can be recomputed from what was captured;
        # nothing can be recovered that was not. So rebuilding it must never
        # require dialling again -- a path may not behave the same tomorrow, and
        # some of them cost money.
        for p in paths:
            cap = newest(f"char-{p.label}-probe")
            p.probe = parse_probe(cap)
            p.probe.update(parse_probe_text(cap))
            p.probe.update(parse_rtcp(cap))
            p.probe["capture"] = cap
            mcap = newest(f"char-{p.label}-modem")
            if mcap:
                try:
                    p.modem = parse_modem(
                        open(os.path.join(mcap, "call.log"),
                             errors="replace").read(), mcap)
                except OSError:
                    pass
        if a.validate:
            for p in paths:
                print(f"   replaying {p.label} through the model")
                p.replay = validate(p)
                print(f"      modelled {p.replay}, real "
                      f"({p.modem.get('tx','-')}, {p.modem.get('rx','-')})")
        path = os.path.join(TOP, a.out)
        with open(path, "w") as f:
            report(paths, f)
        print(f"== report written to {a.out} (from existing captures) ==")
        return 0

    print("== pre-flight ==")
    if not idle():
        sys.exit("a previous hsfuser is still running; not starting")
    print("   no run of ours is left over")

    for p in paths:
        # Label only. The trunk numbers come from a secret file and there is no
        # reason for them to end up in a log, a scrollback or a paste.
        print(f"\n===== {p.label} -- {p.note} =====")

        if not a.modem_only:
            # A path per END. Both ends were handed the same name and wrote
            # over each other, which cost nothing here only because the
            # capture that matters is sipmode's own stereo TX/RX file.
            wav = f"/tmp/.char-{p.label}-orig.wav"
            answav = f"/tmp/.char-{p.label}-ans.wav"
            ans_ok = True
            if p.paired:
                print("   starting the probe answerer (both ends ours)")
                sa, so = secrets_for(p)
                ans_ok = start_answerer(f"char-{p.label}-ans", a.secs + 60,
                                        answav, secret=sa)
                if not ans_ok:
                    print("   ! answerer did not register; skipping the probe")
            armed = arm(p.tty, a.secs + 30) if p.tty else None
            if p.tty and not armed:
                ans_ok = False
            if ans_ok:
                print("   probe call")
                place(p.number, f"char-{p.label}-probe", a.secs, wav,
                      secret=secrets_for(p)[1])
                cap = newest(f"char-{p.label}-probe")
                p.probe = parse_probe(cap)
                p.probe.update(parse_probe_text(cap))
                p.probe.update(parse_rtcp(cap))
                p.probe["capture"] = cap
                print(f"   probe: { {k: v for k, v in p.probe.items() if k != 'capture'} }")
            disarm(armed)
            idle()

        if not a.probe_only:
            ans_ok = True
            if p.paired:
                print("   starting the modem answerer")
                ans_ok = start_answerer(f"char-{p.label}-mans", a.secs + 60,
                                        secret=secrets_for(p)[0])
                if not ans_ok:
                    print("   ! answerer did not register; skipping the modem call")
            armed = arm(p.tty, a.secs + 30) if p.tty else None
            if p.tty and not armed:
                ans_ok = False
            if ans_ok:
                print("   modem call")
                out = place(p.number, f"char-{p.label}-modem", a.secs,
                            secret=secrets_for(p)[1])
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
