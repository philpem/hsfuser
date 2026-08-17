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

---

## What is not modelled

The three things that would actually threaten a SIP transport are implemented
in `impair.c` but **not exercised in any figure above**:

- **packet loss** (and burst loss, which is what causes retrains rather than
  just noise)
- **jitter**
- **independent clock drift between endpoints**

The last is the important one and the least tested: both modems currently run
on one machine and share one notion of time, so nothing here has exercised
sample slip at all. Until that is done, "V.34 survives a SIP-like channel"
means the *frequency response and codec* of one, not its *transport*.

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
