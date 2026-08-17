# Measured behaviour over modelled channels

All figures are Conexant HSF talking to Conexant HSF, one modem per process,
over the D-modem `socket_frame` wire format at 8 kHz. No Smart Link datapump
and no D-modem process is involved — this is our own modem at both ends, which
is the control case for any later cross-project comparison.

Rates come from the modem's own `+MRR` report, not from throughput.
`+MCR` gives the modulation, `+ER` the error control, `+DR` the compression.
`AT+MR=1`, `AT+ER=1`, `AT+DR=1` enable them.

A typical clean connection reports:

```
+MCR: V34
+MRR: 33600, 33600
+ER: LAPM
+DR: V.42B
CONNECT 33600
```

---

## 1. The channel itself costs nothing

| path | rate | notes |
|---|---|---|
| 16 kHz direct | 33600 | our own block format |
| 8 kHz `socket_frame` | 33600 | after the resampler and framing were fixed |
| + G.711 A-law | 33600 | 31529 bps payload vs 31531 linear |
| + G.711 μ-law | 33600 | 31530 bps payload |

A-law's ~38 dB SNR is comfortably more than 33600 needs, so companding on its
own is free. **The codec is not the obstacle for SIP.**

## 2. Noise alone

| SNR | modulation | rx / tx |
|---|---|---|
| clean | V34 | 33600, 33600 |
| 45 dB | V34 | 33600, 33600 |
| 39 dB | V34 | 33600, 33600 |
| 36 dB | V34 | 33600, 33600 |
| 33 dB | V34 | 33600, **31200** |
| 30 dB | V34 | 28800, 28800 |

Note the asymmetry at 33 dB — only `+MRR` reveals it; `CONNECT` reports one
number. Below about 30 dB the noise would be plainly audible to a human, at
which point a real line would be reported as faulty, so this range is
diagnostic rather than representative.

## 3. A realistic ATA channel

VG204 line response (flat to 3300, −6.2 dB at 3400, −15.5 at 3700, −33.6 at
3900), tilt, noise and A-law together:

| condition | modulation | rx / tx | training |
|---|---|---|---|
| VG204 line + A-law | V34 | 33600, 33600 | 22.5 s |
| + tilt −6 dB, SNR 36 dB | V34 | 33600, 33600 | 22.5 s |
| + tilt −9 dB, SNR 32 dB | V34 | 28800, 28800 | 27.7 s |
| + tilt −12 dB, SNR 28 dB | V34 | 24000, 24000 | 22.9 s |

A textbook V.34 degradation curve, matching field experience: a good ATA gives
33.6k, a mediocre line 28.8k, a poor one 24k.

**The first row is the significant one.** Full-rate 33600 survives a modelled
VG204 ATA — which attenuates V.34's own 3429-baud upper edge by 14.9 dB —
*together with* G.711 companding. Those are the two impairments a SIP path
imposes unavoidably, and V.34 rides through both because its equaliser and
pre-emphasis exist for exactly this.

### Pre-emphasis: what the modem asks for

The SCR trace reports the V.34 pre-emphasis filter the receiver requests
(`Preemph chosen %d`, echoed as `Tx PreEmph`/`Rx PreEmph`). Against the VG204
line with tilt added:

| tilt | pre-emphasis filter | rate |
|---|---|---|
| 0 dB | 0 (flat) | 33600 |
| −3 dB | 2 | 33600 |
| −6 dB | 3 | 33600 |
| −9 dB | 3 | 33600 |
| −12 dB | 4 | 33600 |
| −18 dB | 4 | 33600 |
| −12 dB, **no A-law** | **4** | 33600 |

So pre-emphasis is doing exactly the job it exists for: the receiver measures
the slope, asks the far transmitter to pre-compensate, and full rate is held
even at −18 dB of tilt. **A-law is not influencing the choice** — −12 dB
selects filter 4 with or without companding.

Two things worth noting. The index saturates at 4 even at −18 dB, yet the rate
holds, so the adaptive equaliser is absorbing the residue. And tilt *alone*
never costs rate here: the composite cases in §3 that did lose rate combined
tilt with noise, which is consistent with pre-emphasis boosting the high end
where the noise is and so trading tilt correction for signal-to-noise ratio at
the top of the band.

## 4. Loss, jitter and sample slip

This is where V.34 actually breaks, and the results are lopsided.

| impairment | modulation | rx / tx | training |
|---|---|---|---|
| 0.1 % frame loss | V34 | 33600, 33600 | 22.1 s |
| 1 % frame loss | V34 | 33600, 33600 | 36.2 s |
| 1 % loss, bursts of 5 | V34 | 33600, 33600 | 22.1 s |
| 20 ms jitter | — | **no connect** | — |
| drift 5 ppm | V34 | 33600, 33600 | 22.5 s |
| drift 10 ppm | — | **no connect** | — |
| drift 20 ppm | — | **no connect** | — |
| drift 50 ppm | — | **no connect** | — |
| drift 100 ppm | V34 | **4800, 4800** | 52.6 s |
| drift 1000 ppm | — | **no connect** | — |

**Loss is survivable; timing is not.** Frame loss up to 1 %, bursty or not,
costs nothing at all — V.34 holds full rate. Jitter and drift destroy it.

### What "drift" means here, precisely

`impair.c` implements drift by inserting or deleting **whole samples** when the
accumulator crosses one sample. That is a phase discontinuity each time, i.e.
what a jitter buffer does when it runs dry or overflows — **not** a smooth
frequency offset. The distinction matters: a real clock offset is a continuous
frequency difference, and V.34's timing recovery is designed to track it,
because the PSTN's own clocks differ.

So the honest reading of the table is a **slip rate**, not a clock tolerance:

| drift | slips/s at 8 kHz | one every | expected during a 22 s training |
|---|---|---|---|
| 5 ppm | 0.04 | 25 s | ~0.9 |
| 10 ppm | 0.08 | 12.5 s | ~1.8 |
| 100 ppm | 0.80 | 1.25 s | ~17.6 |

The 5-to-10 ppm cliff is therefore not a tolerance limit at all — it is the
point at which a slip becomes *likely to land inside the training window*.
**One abrupt sample slip during V.34 negotiation is enough to break it.** At
100 ppm, with ~18 slips during training, it still connects but collapses to
4800.

## 5. Smooth clock offset — the same drift done properly

`CHAN_SMOOTH_PPM` (`drift.c`) models the offset as it physically is: the stream
resampled at 1 + ppm/1e6 through a 48-tap Kaiser-windowed sinc, so the sampling
instants slide continuously and nothing ever jumps. The two ends get opposite
signs, since they are offset from each other rather than from a reference.

| smooth offset | modulation | rx / tx | training |
|---|---|---|---|
| 10 ppm | V34 | 33600, 33600 | 28.9 s |
| 50 ppm | V34 | 33600, 33600 | 33.0 s |
| 100 ppm | V34 | 33600, 33600 | 51.3 s |
| 200 ppm | V34 | 33600, 33600 | 46.2 s |
| 500 ppm | V34 | 33600, 33600 | 28.5 s |
| 700 ppm | V34 | 33600, 33600 | 28.5 / 28.9 / 46.8 s (3/3) |
| 800 ppm | — | **2 of 3 no connect**, third 16800, 4800 | — |
| 1000 ppm | — | **no connect** | — |

**Full rate to 700 ppm, then a cliff at 800.** Set against 10 ppm for the slip
model, that is a factor of seventy — and it settles the question:

| | breaks at | vs. a ±100 ppm crystal pair |
|---|---|---|
| whole-sample slip | 10 ppm | fails by 20× |
| smooth resampling | 800 ppm | passes with 3.5× margin |

**The offset was never the problem; the reconciliation method is.** This is
what the hardware precedent predicts. Real modems ran on cheap crystals and
V.34 worked, because a V.34 receiver recovers the far end's symbol clock from
the signal and tracks it continuously. 700 ppm is several times the worst
offset a pair of consumer crystals produces.

800 ppm is a genuine transition rather than a wall: one run in three still
connected, but at 16800/4800 — timing recovery holding on by its fingertips.

### How these were measured

The boundary is only meaningful if offset is the sole variable, and two things
had to be controlled for.

*Repeats.* An earlier sweep had 100 ppm fail once and pass twice, so the rig
does produce spurious training failures. Every figure at the boundary is
therefore n=3: 700 ppm passed 3/3 at full rate, 800 ppm failed 2/3.

*Latency.* `drift.c` primes its buffer with silence, so the lag is real added
delay. Sizing that lag from the actual ppm — the obvious implementation —
varies latency and offset **together**, and any threshold found could be
either. The lag is therefore fixed at the `DRIFT_MAXPPM` worst case for every
run: a constant 212 ms regardless of offset. Pure delay was separately
confirmed harmless (0/32/128/256 ms all train to 33600, the last in 35.3 s),
and the longer training times in the table above versus a clean run are that
constant latency, not the offset.

### Consequence for RTP

**V.34 over RTP is viable, but only with an asynchronous sample-rate
converter.** The two reconciliation strategies are not merely different in
degree:

- A path that drops or duplicates samples **will not carry V.34** at any
  plausible offset. Consumer crystals are ±20–100 ppm and two endpoints can
  differ by over 200 ppm — a slip every few hundred milliseconds, where a
  *single* slip during negotiation is enough to break training.
- A path that **resamples smoothly** carries it at full rate with room to
  spare, tolerating several times the worst offset real hardware produces.

So the SIP endgame needs a proper ASRC in the receive path, clocked off the
RTP timestamps. That is a well-understood component, and the margin measured
here says it does not need to be a particularly good one — though it does need
to be *flat*. The first attempt at one here rolled off 3 dB at 3400 Hz and cost
the entire connection, which is a sharper constraint than its ppm accuracy.

---

## What is not modelled

- **Real network transport.** Both modems run on one machine over socketpairs,
  so there is no genuine two-oscillator drift, only the modelled kind.
- **Second and subsequent calls** in one process lifetime.

## Reproducing

```sh
CHAN_LINE=1 CHAN_TILT=-6 CHAN_SNR=36 HSF_COMPAND=alaw \
    HSF_WIRE=dmframe python3 tools/exchangetest.py
```

Environment: `CHAN_*` follow chanshim.py's vocabulary (`SNR`, `TILT`, `LOSS`,
`DELAY_MS`, `JITTER_MS`, `DRIFT_PPM`, `SLIP`, `SEED`), plus `CHAN_LINE` to
enable the VG204 response and `CHAN_SMOOTH_PPM` for smooth clock offset
(`CHAN_DRIFT_PPM` remains the whole-sample slip model; they are deliberately
separate so the two can be compared). `HSF_COMPAND=alaw|ulaw`, `HSF_WIRE=dmframe`,
`HSF_TRAINWAIT=<s>`, `HSF_THROUGHPUT=1`.

**Always drive through `tools/exchangetest.py`.** Running `hsfuser exchange`
with nothing reading the PTYs fills the master buffers and stalls the DTE,
which looks exactly like a training failure.
