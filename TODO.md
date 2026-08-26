# OEM V.34 — next steps

Branch: `oem-v34-edet-investigation`. Working configuration for every item below:

    HSF_TXGAIN=0.31623 HSF_WORKER_MIN_MS=500 HSF_STATE_TRACE=1 HSF_RXSYM=1 \
      HSF_DIAL=1 HSF_NEWER_BLOCKS=20000 ./build/hsfuser-oem newer-exchange

Current status: the answerer reaches `CONNECT 33600`; the originator does not.
Its receiver reaches `E_DET` (24) and falls to `IDLE` (28) instead of advancing
to `DATA` (26). Full detail in `docs/newer-blob-investigation.md`.

## 1. Transmit level closer to the DTMF/V.8 level  (IN PROGRESS)

The V.34 path is ~20 dB below the untouched DTMF and V.8 stages: V.8 sits at
~10000 rms, V.34 at `HSF_TXGAIN=0.31623` at ~1130 rms. As shipped, V.34 is
instead ~2x too hot and clips. Somewhere between is a level that matches the
rest of the transmit path, which is what a real modem would produce.

Measure, for each gain: clipped-sample percentage, V.34 rms against the DTMF
rms in the same capture, and the connect outcome.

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

## 4. Stop the tracing being load-bearing

With no trace flags the wall clock gives `connect=0/0`; adding
`HSF_STATE_TRACE=1 HSF_RXSYM=1` restores `CONNECT 33600`. The connect currently
depends on `fprintf` overhead per block. Replace it with a deliberate, constant
per-block delay so the working point is explicit and results stop depending on
which diagnostics are enabled. Until then, **never compare runs with different
trace flags.**

## 5. Source the transmit level honestly

`HSF_TXGAIN` writes an engine field, reaches only the V.34 path, and nothing
connects without it — load-bearing *and* a hack. The clipping happens inside the
engine's own float-to-int16 stage, so no adapter-side attenuation fixes it after
the fact. The level has to come from whatever the engine consults at
construction.
