#!/usr/bin/env python3
"""
echofit.py - fit the echo path of a recorded call from the recording alone.

WHY THIS WORKS ON ANY CALL. Echo is our own transmit coming back, so it needs no
cooperation from the peer and no test signal: it is already in the recording,
because captures are stereo with ch0 TX and ch1 RX sample-aligned by frame slot
and deliberately NOT delay-compensated. Correlating the two channels recovers
the path.

The far end's signal is the obstacle, not the echo. During V.34 both ends
transmit at once, so RX = (far end) + (echo of our TX). The far end's signal is
uncorrelated with ours, which is exactly the condition under which a
least-squares fit of TX onto RX converges to the echo path and treats everything
else as noise. Long recordings help for the same reason.

Reported:
  delay     lag of the strongest tap, in ms
  ERL       echo return loss, dB -- how far down the echo is on our transmit
  spread    where the energy of the fitted response sits, which distinguishes a
            single hybrid reflection from several

Usage:  tools/echofit.py captures/*/audio.wav
"""
import sys
import wave

import numpy as np

MAXLAG_MS = 250.0        # a national call's talker echo fits well inside this
IR_MS = 32.0             # fitted response length around the peak


def load(path):
    w = wave.open(path)
    d = np.frombuffer(w.readframes(w.getnframes()), dtype="<i2").astype(float)
    return d[0::2], d[1::2], w.getframerate()


def active(tx, rx, fs):
    """The span where both channels carry signal.

    Fitting across the silence before the call connects wastes most of the
    recording and biases the noise floor, and the leading silence is a large
    fraction of a capture that ends in a failed call.
    """
    win = fs // 10
    n = min(len(tx), len(rx)) // win
    e_tx = np.array([np.sqrt(np.mean(tx[i * win:(i + 1) * win] ** 2)) for i in range(n)])
    e_rx = np.array([np.sqrt(np.mean(rx[i * win:(i + 1) * win] ** 2)) for i in range(n)])
    live = np.where((e_tx > 200) & (e_rx > 200))[0]
    if len(live) < 10:
        return None
    return live[0] * win, (live[-1] + 1) * win


def fit(tx, rx, fs):
    """Least-squares fit of TX onto RX over a window around the correlation peak.

    Cross-correlation first, by FFT, to find where the echo sits; a full
    least-squares fit over every plausible lag would be far more work for the
    same answer, and the peak is unambiguous when there is any echo at all.
    """
    maxlag = int(MAXLAG_MS * fs / 1000)
    ntap = int(IR_MS * fs / 1000)

    n = 1
    while n < len(tx) + maxlag:
        n *= 2
    X = np.fft.rfft(tx, n)
    Y = np.fft.rfft(rx, n)
    xc = np.fft.irfft(Y * np.conj(X), n)[:maxlag]

    # Normalise by transmit energy so the result is a gain, not a correlation.
    ptx = np.mean(tx ** 2)
    if ptx <= 0:
        return None
    g = xc / (ptx * len(tx))

    peak = int(np.argmax(np.abs(g)))
    lo = max(0, peak - ntap // 4)
    ir = g[lo:lo + ntap]

    # ERL from the fitted response's energy: the echo a transmit of unit power
    # produces is sum(h^2), so the return loss is -10log10 of that.
    e = float(np.sum(ir ** 2))
    erl = -10.0 * np.log10(e) if e > 0 else float("inf")

    # Where the energy sits, as a spread in ms about its centroid -- a single
    # hybrid is compact, several reflections are not.
    idx = np.arange(len(ir))
    w = ir ** 2
    if w.sum() > 0:
        c = float((idx * w).sum() / w.sum())
        spread = float(np.sqrt(((idx - c) ** 2 * w).sum() / w.sum())) * 1000.0 / fs
    else:
        c, spread = 0.0, 0.0

    return dict(delay_ms=(lo + c) * 1000.0 / fs,
                peak_ms=peak * 1000.0 / fs,
                erl_db=erl, spread_ms=spread, ir=ir, ir_start=lo, fs=fs)


def main(argv):
    if len(argv) < 2:
        print(__doc__)
        return 1
    print(f"{'capture':<34} {'delay':>8} {'ERL':>8} {'spread':>8}")
    dumped = False
    for p in argv[1:]:
        label = p.split("/")[-2] if "/" in p else p
        try:
            tx, rx, fs = load(p)
        except Exception as e:
            print(f"{label:<34} {e}")
            continue
        span = active(tx, rx, fs)
        if span is None:
            print(f"{label:<34} no two-way audio")
            continue
        a, b = span
        r = fit(tx[a:b], rx[a:b], fs)
        if r is None:
            print(f"{label:<34} no transmit energy")
            continue
        print(f"{label[-33:]:<34} {r['delay_ms']:7.1f}ms {r['erl_db']:7.1f}dB "
              f"{r['spread_ms']:7.2f}ms")
        if not dumped and "--ir" in argv:
            dumped = True
            print("\n  fitted impulse response (ms, gain):")
            for i, v in enumerate(r["ir"]):
                if abs(v) > 0.002:
                    print(f"    {(r['ir_start'] + i) * 1000.0 / fs:8.2f}  {v:+.5f}")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
