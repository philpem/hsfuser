# OEM V.34 — next steps

Branch: `oem-v34-edet-investigation`. Working configuration for every item below:

    HSF_TXGAIN=0.31623 HSF_WORKER_MIN_MS=500 HSF_STATE_TRACE=1 HSF_RXSYM=1 \
      HSF_DIAL=1 HSF_NEWER_BLOCKS=20000 ./build/hsfuser-oem newer-exchange

Current status: the answerer reaches `CONNECT 33600`; the originator does not.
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

## 2. Why does the originator child die at ~20.7 s under the sample clock?

Blocks evaluating the audio-locked timer at all — every sample-clock result so
far describes a run with one modem absent for seven eighths of it. The child
dies with no `exit blocks=` line. Note it is the *same side* that fails to leave
E_DET, so this may not be a separate bug.

## 3. Find what raises mailbox event 14 on the answerer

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
