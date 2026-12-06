# OEM V.34 investigation notes from August 2026

The notes below describe the `oem-v34-edet-investigation` branch before the
recursive-lock fix and standalone bench. The current OEM engine can establish
V.34/LAPM and transfer data in both directions. The receive-rate asymmetry
observed against some physical modems remains under investigation.

Branch: `oem-v34-edet-investigation`. Working configuration for every item below:

    HSF_TXGAIN=0.31623 HSF_WORKER_MIN_MS=500 HSF_STATE_TRACE=1 HSF_RXSYM=1 \
      HSF_DIAL=1 HSF_NEWER_BLOCKS=20000 ./build/hsfuser-oem newer-exchange

In the August runs, the answerer reached `CONNECT 33600` while the originator stalled.
Its receiver reaches `E_DET` (24) and falls to `IDLE` (28) instead of advancing
to `DATA` (26). Full detail in `docs/newer-blob-investigation.md`.

## 1. Transmit level closer to the DTMF/V.8 level  (DONE — negative result)

Swept 0.31623 to 2.5, measuring V.34 rms against DTMF rms in the same capture.

* **Nothing clips at any level** (0.000 %), so the "1.5 and above saturate"
  claim in the write-up is withdrawn — the gain scales cleanly and linearly.
* **Retrains stay at exactly 7** from -19.2 dB to -8.8 dB. Level has no
  influence on the retrain cycle.
* **The E_DET shortfall does not close**: 8 symbols at 0.31623, 8 at 1.6,
  17 at 1.8. Level does not touch the fault.
* Above ~2.0 V.34 breaks entirely (at 2.5 the receiver never leaves state 2).

Useful outcome: **0.31623 is not special.** Anything from 0.31623 to 1.8 gives
an identical result, so use `HSF_TXGAIN=1.0` — **-9.3 dB against DTMF instead of
-19.2 dB**, halving the step for free. Still a diagnostic write to an engine
field, but a less distorted starting point for item 5.

## 2. Originator "dying" at 20.7 s  (DIAGNOSED — it was not dying)

The child completes all 20000 ticks. What stopped was the **recording**:
`hwloop_capture()` sits in the first engine-lock region, and the time-bounded
acquire added to break the sample-clock deadlock skips that region on a miss.
Originator: 2627 captured, 17374 skipped = 13.1 %, which is exactly the 20.7 s
file. Wall clock (the working config) captures 100 %, so no earlier capture is
affected.

**Still open, and one-sided:** raising the capture bound 2 ms -> 50 ms only got
13.1 % -> 24.8 %, so the originator's engine lock is unavailable for >50 ms on
~3/4 of its blocks while the answerer's is free 99.8 % of the time — with
measured callback duration under 0.01 ms on both. Something holds that lock on
the originator, only under the sample clock. Same side that never leaves E_DET,
but *not* the cause of the wall-clock failure (there it gets 100 % of its blocks
and still fails).

## 3. The 550 ms lead-lag between the two sides  (REFRAMED)

Timestamped RX transitions show the receivers are not treated differently — they
arrive at E_DET at different points *relative to what the peer is sending*:

* **answer** enters E_DET at 12.356 with the originator already 516 ms into data
  mode, and advances 24 -> 25 in **80 ms**.
* **originate** enters E_DET at 11.801 with the answerer still in `Tx_MP`, which
  does not reach `Tx_B1` until **555 ms later**. It gets only 484 ms of peer
  data-mode signal before its give-up fires.

So the originator is not missing a capability, it is **early** — it reaches every
phase first and waits for a peer that is not ready. Find why the sides are 550 ms
out of step. First candidate: the originator goes off-hook at block 251 and the
answerer at block 565, a 2.5 s head start V.8 is supposed to absorb.

Old framing, kept for reference:

### What raises mailbox event 14 on the answerer

The real root cause. The answerer leaves E_DET via event 14 nearly a second
before its deadline; the originator never gets one and misses the deadline by
8 symbols. Raisers are `hsfengine4544_` / `4520_` / `4558_`, all signalling
through `CRxV34+0x5da8`. Compare what the answerer's receiver does in the
moments before it fires. This decides between "the originator is missing an
input" and "the originator is being fed something it rejects".

## 4. Stop the tracing being load-bearing  (DONE — it was not overhead)

The trace flag was **gating the gain write**: the whole hook block, including
the `HSF_TXGAIN` write, sat inside `if (n == 50 && ... && getenv("HSF_STATE_TRACE"))`.
So "no trace flags" meant "no transmit gain set", not "less `fprintf` overhead".
Ungated, with the gain defaulting to 1.0, the call reaches `CONNECT 33600` /
`+MRR: 33600, 33600` with **no trace flags at all**.

Runs with different trace settings are comparable again.

## 5. Source the transmit level honestly

`HSF_TXGAIN` writes an engine field, reaches only the V.34 path, and nothing
connects without it — load-bearing *and* a hack. The clipping happens inside the
engine's own float-to-int16 stage, so no adapter-side attenuation fixes it after
the fact. The level has to come from whatever the engine consults at
construction.
