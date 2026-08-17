#!/usr/bin/env python3
"""
v34probe.py - recover a path's frequency response from a recorded V.34 call.

WHY THIS EXISTS. The probe (tools/probe.c) measures a path by sending known
signals, which needs both ends under our control. A call to a hardware modem
does not allow that -- but it does not have to, because V.34 already contains
the measurement.

V.34 phase 2 line probing sends ~21 EQUAL-amplitude tones on a 150 Hz grid,
specifically so the far end can measure the channel. Every recorded call
therefore carries a calibrated frequency sweep near the start, transmitted by
the peer to a standard. Recovering it needs no cooperation from the peer and no
extra call: point this at any captures/<dir>/audio.wav.

The response is normalised to the 800-2400 Hz mean, so it shows SHAPE rather
than absolute level -- which is what is comparable between calls whose peers
transmit at their own levels. 1800 and 2400 Hz are skipped: the phase-3 S and PP
tones sit exactly there and contaminate them.

Usage:  tools/v34probe.py captures/*/audio.wav
"""
import sys, wave, numpy as np

GRID = [150.0 * n for n in range(2, 26) if 150.0 * n <= 3750]
SKIP = {1800.0, 2400.0}

def load(path):
    w = wave.open(path)
    d = np.frombuffer(w.readframes(w.getnframes()), dtype='<i2').astype(float)
    return d[0::2], d[1::2], w.getframerate()      # ch0 TX, ch1 RX

def response(rx, fs):
    """Median response over every window that looks like the probe.

    Averaging over all of them rather than picking one matters: the probe is
    sent repeatedly, and a single window can straddle a phase boundary and
    catch the 1800/2400 Hz tones instead -- which is exactly the mistake that
    produced a first, wrong answer here.
    """
    W = int(0.25 * fs)
    acc = {t: [] for t in GRID}
    hits = 0
    for i in range(0, min(len(rx), 45 * fs) - W, W // 2):
        b = rx[i:i + W]
        if np.sqrt(np.mean(b ** 2)) < 200:
            continue
        S = np.abs(np.fft.rfft(b * np.hanning(W)))
        f = np.fft.rfftfreq(W, 1 / fs)
        on, off = [], []
        for t in GRID:
            k = np.argmin(abs(f - t));   on.append(S[max(0, k - 2):k + 3].max())
            k2 = np.argmin(abs(f - (t + 75))); off.append(S[max(0, k2 - 2):k2 + 3].max())
        on = np.array(on); floor = np.median(off)
        if (on > floor * 8).sum() < 16:          # not the equal-tone grid
            continue
        hits += 1
        for t, v in zip(GRID, on):
            if v > floor * 8:
                acc[t].append(v)
    med = {t: np.median(v) for t, v in acc.items() if v and t not in SKIP}
    if not med:
        return None, 0
    ref = np.median([v for t, v in med.items() if 800 <= t <= 2400])
    return {t: 20 * np.log10(v / ref) for t, v in med.items()}, hits

def main(argv):
    if len(argv) < 2:
        print(__doc__); return 1
    out = {}
    for p in argv[1:]:
        try:
            _, rx, fs = load(p)
        except Exception as e:
            print(f"{p}: {e}"); continue
        r, n = response(rx, fs)
        label = p.split('/')[-2] if '/' in p else p
        if r is None:
            print(f"{label}: no line probe found"); continue
        out[label] = r
        print(f"{label:34} {n:3d} probe windows")
    if not out:
        return 1
    print()
    tones = sorted(set().union(*[set(r) for r in out.values()]))
    print(f"{'Hz':>6} " + ' '.join(f"{l[-18:]:>19}" for l in out))
    for t in tones:
        if t < 250:
            continue
        print(f"{t:6.0f} " + ' '.join(f"{out[l].get(t, float('nan')):19.1f}" for l in out))
    return 0

if __name__ == '__main__':
    sys.exit(main(sys.argv))
