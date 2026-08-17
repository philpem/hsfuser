# The live bench, and what each path tests

Topology, credentials and numbers are in
`/home/philpem/dev/sip-D-modem/asterisk-info.secret` and the two
`asterisk-login-*.secret` files. **Read them at point of use.** Nothing from
them is copied here: they are kept as secrets, so this file describes the shape
of the bench and what each path is good for, not its contents.

## What is on it

- **Three real hardware modems**, on their own extensions — a Diamond
  SupraExpress, a **USR Courier V.34**, and an Oli'net. They hang off a
  separate machine on USB serial adapters.
- **Two SIP extensions**, which is what hsfuser would register as.
- **Two external trunks with different operators**, both routing inbound to the
  same SIP extension. One keeps calls inside its own infrastructure at low
  latency; reaching the other traverses the PSTN.

**Verify which `/dev/ttyUSB*` is which modem at the start of every test cycle**,
with `ATI` or similar. The setup notes are explicit that node names and cable
wiring must not be assumed stable, and a mis-identified modem silently
attributes one device's results to another.

## What each path is worth

| path | what it actually tests |
|---|---|
| SIP ext → SIP ext | Both ends ours, one PBX, no trunk. The control case: the direct comparison against 33600 over the modelled channel. |
| SIP ext → **USR Courier V.34** | **Interop against a reference V.34 implementation.** The Courier is the benchmark hardware of the era; if HSF trains 33600 to it, the datapump is right in a way no self-test can establish. |
| SIP ext → the other two modems | A second and third independent implementation. Disagreement between them localises a fault to a chipset rather than to us. |
| SIP ext → external → back inbound, same operator | A real trunk with two genuinely independent oscillators, at low latency. **This is the first real test of §5's ASRC conclusion** — everything so far used one machine's clock with the offset modelled on top. |
| SIP ext → external, cross-operator | The same, but traversing the PSTN, with more latency and the transcoding question below. |

## The transcoding question, which we can model before dialling

The setup notes flag that the cross-operator path **may apply G.711 A-law/μ-law
transforms**, and asks for that to be modelled.

This matters more than plain companding does. §1 measured a *single* A-law pass
as free — its ~38 dB SNR is comfortably more than 33600 needs. But a transform
between codecs is a **tandem** operation: decode from A-law, re-encode to μ-law,
and the two companding laws have different segment boundaries, so the second
quantisation does not land on the first's levels. The error compounds rather
than repeating, and a path that crosses operators twice (out and back) may do it
more than once.

`src/g711.c` already has both codecs, so this is cheap to model and is worth
doing *before* the live call rather than after: it turns "the cross-operator
line was bad" into a prediction that can be confirmed or refuted.

## Order of work

**Local calls are free and come first.** Trunk calls cost money, so they are
worth spending only on questions a local call cannot answer.

1. Model tandem A-law/μ-law transcoding offline. Costs nothing, and turns the
   cross-operator question into a prediction.
2. **SIP extension → SIP extension**, both hsfuser. Free. The control case.
3. **SIP extension → the hardware modems**, especially the USR Courier. Free,
   and the interop result that matters most.
4. **Same-operator trunk loop.** The first path with two genuinely independent
   oscillators, at low latency. Costs money but answers something local calls
   cannot.
5. **Characterise the cross-operator path before any modem call crosses it** —
   see below.

### Characterise the cross-operator path before dialling a modem over it

A modem call is a *bad* first probe of an unknown line: V.34 either trains or
does not, and a failure conflates every possible cause. Measure the path first
with known signals, and the modem result afterwards becomes a check on a
prediction rather than an anecdote.

What to establish, all of which our existing tooling already measures on the
modelled channel and so can be compared directly:

| property | how | why it matters here |
|---|---|---|
| **Codec / transcoding** | quantise a known ramp and see which decision levels the samples land on | A-law and μ-law have different segment boundaries; a tandem pass is the thing the setup notes suspect |
| **Frequency response** | a stepped sine sweep, 300–3700 Hz | §3 measured what an ATA's rolloff costs; this says whether the trunk adds more |
| **Level / attenuation** | RMS of a known tone | pre-emphasis and the equaliser trade against SNR at the top of the band |
| **Round-trip delay** | a marker burst | harmless to 256 ms, so this is mostly a sanity check |
| **Loss and jitter** | frame arrival timing against our own 20 ms clock | §4 and §6: about 0.5 % is free, and jitter only matters if the buffer fails to cover it |
| **Clock offset** | accumulated sample count over minutes | **the important one.** §5 says smooth offset is fine to 700 ppm but a slip regime is fatal, and this is the first path where the two oscillators are genuinely independent |

The setup notes offer a fallback if that line proves unusable: an extension can
be created with that operator as the outgoing route, so calls from it go out
that way deliberately rather than incidentally.

## Safety

The PBX reaches the PSTN. Historically a dial allow-list was enforced three
times over — in the test runner, a guard script, and `d-modem.c` itself —
because the last is the only layer covering a call the modem places on its own.
That allow-list is being removed from `d-modem`.

**So hsfuser should carry its own.** A softmodem that retries `ATD` on failure
is exactly the case those three layers existed for, and with the d-modem guard
gone there is otherwise nothing between a malformed dial string and the PSTN.
