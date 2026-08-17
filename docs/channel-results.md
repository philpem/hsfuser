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

### Consequence for RTP

An RTP path that reconciles endpoint clock offset by **dropping or duplicating
samples will not carry V.34**, at any plausible offset: consumer crystals are
±20–100 ppm, and two independent endpoints can differ by more than 200 ppm,
which is a slip every few hundred milliseconds.

A path that reconciles it by **resampling smoothly** may well be fine — V.34
tracks a frequency offset by design. That case is **not tested here**, and
testing it needs a drift model that interpolates rather than slips. It is the
single most valuable thing left to measure, because it decides whether the SIP
endgame needs an asynchronous sample-rate converter or is simply not viable.

---

## What is not modelled

- **Smooth clock offset**, as opposed to the whole-sample slip measured above.
  This is the important gap; see §4.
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
enable the VG204 response. `HSF_COMPAND=alaw|ulaw`, `HSF_WIRE=dmframe`,
`HSF_TRAINWAIT=<s>`, `HSF_THROUGHPUT=1`.

**Always drive through `tools/exchangetest.py`.** Running `hsfuser exchange`
with nothing reading the PTYs fills the master buffers and stalls the DTE,
which looks exactly like a training failure.
