# V.90 over the G.711 SIP path: the path is fine, the endpoints are not

**Question:** our SIP path is G.711 A-law end to end with no analogue stage —
essentially an E1-like digital channel, which is what V.90 was designed for. Can
we get 56k downstream on it?

**Answer:** not with the endpoints we have. The path is suitable; **HSF is a
V.90 client only**, and so is every modem on the bench. Two clients cannot
establish V.90 in either direction. This is measured from the driver and from
the V.8 exchange, not argued from first principles.

An earlier claim in this project — that V.90 "needs a digital PCM path from the
far end, so over SIP-to-SIP it is unreachable" — was **wrong about the reason**.
The path is exactly right. The obstacle is entirely at the endpoints.

---

## 1. What HSF says about itself

Queried from the running driver, not from the string table:

```
AT+MS=?  ->  +MS: (B103,B212,V21,V22,V22B,V23C,V32,V32B,V34,K56,V90),
                  (0,1),(75-33600),(75-33600),(75-56000),(75-56000)
AT+MS?   ->  +MS: V90, 1, 75,33600, 75,56000
```

The fields are
`<carrier>,<automode>,<min_tx>,<max_tx>,<min_rx>,<max_rx>`, so:

| direction | limit |
|---|---|
| transmit | **33600** |
| receive | **56000** |

That asymmetry *is* the V.90 client profile. A V.90 server modem synthesises PCM
codewords downstream and would advertise 56000 on **transmit**; this one caps
transmit at 33600 in every configuration it will report. Note also that **V.90
is already the selected modulation** — nothing needs enabling, and the failure to
use it is not a configuration oversight.

`third_party/olitec/PCI_56K_V2/lin_hsf.inf` agrees and adds nothing:

```
HKR,OEM\ATI,000,,"56000"
HKR,OEM,AT+MSSTR,,"V90"
```

The OEM default modulation is already `V90`. There is no digital-mode or
server-mode parameter in the NVM to find — the answer to "can it be enabled?" is
that there is no such switch, because there is no such capability.

## 2. What the V.8 exchange does

From a traced HSF-to-HSF call (`HSF_SCR`, one trace file per process).

The **caller** offers V.90:

```
ALL/V8/Caller/TX/V8Tx Initialized Data pumps :
  V90
  V34 Duplex
  V32
  V22
  V23 Duplex
```

The **answerer** replies with JM, and the caller's resulting intersection is:

```
ALL/V8/Caller/RX/V8Rx Chosen Data pumps :
  V34 Duplex
  V32
  V22
  V23 Duplex
  V21
```

**V.90 is offered by the caller and absent from the chosen set.** The answering
HSF did not advertise it in JM. That is the whole story: an HSF in answer mode
would have to be the digital side to offer V.90, and it cannot be, so it does
not. The call then settles on V.34 and reaches 33600.

The raw V.8 octets, for the record — caller's CM is longer than the answerer's
JM and differs from it in the modulation-mode region:

```
CM (caller)    0xe0 0xc1 0x65 0x13 0x94 0x2a 0x0d 0x27
JM (answerer)  0xe0 0xc1 0x45 0x13 0x94
```

## 3. `CTxV90` exists, and does not mean what it looks like

`v90_mod.o` contains a `CTxV90` class with a real state machine — `SM_TX_SCR`,
`SM_Tx_Ja`, `SM_TX_CP`, `SM_TX_SBAR_BEFORE_SCR` — constructed unconditionally by
`CV90`'s constructor. It is tempting to read that as server-side transmit.

It is not. In a V.90 connection the analogue **client** also transmits during
startup — the phase 3/4 signals, and then V.34-rate data upstream. `CTxV90` is
that transmitter. The rate report settles it: whatever `CTxV90` does, the driver
will not transmit above 33600, which is precisely the client's upstream limit.

Symbols that look relevant and are not: `MakeProbingDecisions_Answer` and
`SM_ANS_ANSWER_DECISION` belong to `CRxV34` (V.34 answer side), and every
`*Server*` symbol in these objects belongs to `CDbgScr`, the debug tracer.

## 4. What the bench can and cannot prove

**Cannot:** anything about V.90. The three hardware modems are all analogue
clients — the Oli'Net is V.92, which implies V.90 client, not server. Two
clients never negotiate V.90 in either direction, so no combination of
HSF-to-HSF, HSF-to-hardware or hardware-to-hardware can demonstrate or refute
56k. A negative result on this bench would say nothing about the path.

**Can:** everything about the path, and it already has. §8 measured A-law end to
end with 100 % of samples on the A-law grid and no transcoding; §9 measured the
pure-SIP path flat to 3750 Hz where analogue paths roll off. Those are the
properties V.90 needs.

## 5. Why the path is genuinely favourable

Worth stating, because it makes the gap an endpoint problem rather than a
physics one. V.90 fails on real PSTN paths for reasons this path does not have:

- **No analogue stage**, so no hybrid, no analogue loss, no second quantisation.
- **One codec, one direction of companding** — no A-law/μ-law transcoding, which
  §1 measured as costing ~4 dB when it happens.
- **No robbed-bit signalling and no digital pads.** V.90's digital impairment
  learning exists to find and compensate exactly these; here there is nothing to
  learn.

So a V.90 server at one end should do well on this path. The missing piece is a
server implementation, not a better channel.

## 6. If someone wants to pursue 56k

The requirement is a **V.90 server** at one end. Historically that meant a
rackmount digital modem with a direct digital PSTN connection. On this bench it
would have to be software: something that maps bits to PCM codewords and puts
them straight into the RTP stream, which is a substantial piece of work but is
made easier by the same properties listed above — the codeword grid is exactly
the A-law grid we already model in `src/g711.c`, and there are no impairments to
learn around.

Until then, **33600 is the ceiling for this bench, and it is an endpoint
limitation rather than a channel one.**
