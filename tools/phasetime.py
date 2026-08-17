#!/usr/bin/env python3
"""
phasetime.py - where a call's time actually goes, from its recording.

A call that trains in 22 s spends most of that time not training. Dial tone,
dialling, ringback and the V.8 answer tone all happen first, and on a SIP path
most of them are ritual we synthesise ourselves -- the digits go into a loopback
because sipmode places the call with the MD verb. None of that is visible from
"training took 22.1s"; it needs the audio.

Every phase has a distinct spectral signature, so segmenting the stereo capture
(ch0 TX, ch1 RX, sample-aligned) recovers the timeline without instrumenting
anything:

    dial tone     350 + 440 Hz, continuous, on RX
    DTMF          one of 697/770/852/941 with one of 1209/1336/1477/1633
    answer tone   2100 Hz (V.25 ANS / V.8 ANSam)
    V.21          980/1180 (originate) or 1650/1850 (answer), 300 baud
    carrier       wideband energy with no single tone dominant

Usage:
    tools/phasetime.py capture.wav [--window MS] [--all]

--all prints every window rather than only transitions, which is what you want
when a phase is suspiciously short and you need to see whether it is real.
"""
import math
import struct
import sys
import wave

DIAL = (350.0, 440.0)
DTMF_LO = (697.0, 770.0, 852.0, 941.0)
DTMF_HI = (1209.0, 1336.0, 1477.0, 1633.0)
ANS = 2100.0
V21_ORIG = (980.0, 1180.0)
V21_ANS = (1650.0, 1850.0)


def goertzel(x, f, rate):
    """Magnitude of one bin, normalised by length so it compares against RMS."""
    k = 2.0 * math.cos(2.0 * math.pi * f / rate)
    s1 = s2 = 0.0
    for v in x:
        s0 = v + k * s1 - s2
        s2 = s1
        s1 = s0
    return math.sqrt(abs(s1 * s1 + s2 * s2 - k * s1 * s2)) / max(1, len(x))


def rms(x):
    return math.sqrt(sum(v * v for v in x) / max(1, len(x)))


def classify(seg, rate, floor=120.0):
    """What is this window, and how sure are we."""
    r = rms(seg)
    if r < floor:
        return "silence", r

    def frac(f):
        return goertzel(seg, f, rate) / r

    # Dial tone first: two specific tones, both strong, nothing else.
    d = frac(DIAL[0]) + frac(DIAL[1])
    if d > 0.55:
        return "dial tone", r

    # DTMF: exactly one low and one high, both strong.
    lo = max(frac(f) for f in DTMF_LO)
    hi = max(frac(f) for f in DTMF_HI)
    if lo > 0.28 and hi > 0.28:
        return "DTMF", r

    # Answer tone: 2100 Hz dominant. ANSam is phase-reversed but the magnitude
    # over a window this short is unaffected.
    if frac(ANS) > 0.42:
        return "answer tone", r

    # V.21: a 300-baud FSK pair. Either channel -- which one tells you which
    # end is speaking, and both appear during a V.8 exchange.
    o = frac(V21_ORIG[0]) + frac(V21_ORIG[1])
    a = frac(V21_ANS[0]) + frac(V21_ANS[1])
    if a > 0.40:
        return "V.21 answer", r
    if o > 0.40:
        return "V.21 orig", r

    # Anything else with real energy and no dominant tone is a data carrier.
    return "carrier", r


def main():
    args = [a for a in sys.argv[1:] if not a.startswith("--")]
    opts = [a for a in sys.argv[1:] if a.startswith("--")]
    if not args:
        print(__doc__.strip())
        return 2
    show_all = "--all" in opts
    win_ms = 40.0
    for o in opts:
        if o.startswith("--window"):
            win_ms = float(o.split("=", 1)[1]) if "=" in o else win_ms

    w = wave.open(args[0])
    if w.getnchannels() != 2:
        print(f"  expected a 2-channel TX/RX capture, got {w.getnchannels()}")
        return 1
    rate = w.getframerate()
    n = w.getnframes()
    d = struct.unpack(f"<{n * 2}h", w.readframes(n))
    tx, rx = d[0::2], d[1::2]

    win = int(win_ms * rate / 1000.0)
    print(f"  {args[0]}: {n / rate:.1f} s, {rate} Hz, {win_ms:.0f} ms windows")
    print(f"  {'t (s)':>8}  {'TX':<14} {'RX':<14}  {'tx rms':>7} {'rx rms':>7}")

    prev = None
    first_carrier = None
    for i in range(0, n - win, win):
        st, sr = tx[i:i + win], rx[i:i + win]
        ct, rt = classify(st, rate)
        cr, rr = classify(sr, rate)
        key = (ct, cr)
        if first_carrier is None and ct == "carrier" and cr == "carrier":
            first_carrier = i / rate
        if show_all or key != prev:
            print(f"  {i / rate:8.2f}  {ct:<14} {cr:<14}  {rt:7.0f} {rr:7.0f}")
            prev = key

    if first_carrier is not None:
        print(f"\n  first full-duplex carrier at {first_carrier:.2f} s "
              f"-- everything before it is pre-training")
    return 0


if __name__ == "__main__":
    sys.exit(main())
