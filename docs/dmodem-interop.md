# D-modem audio-channel interop

> **Path note (2026-08-16).** `/home/philpem/dev/D-Modem-fork` no longer exists;
> it was consolidated into `/home/philpem/dev/sip-D-modem/d-modem/` after this
> document was written. That repo now contains **two** `slmodemd/` directories
> and only one is the fork's. The disambiguating test:
>
> ```sh
> grep -c SIP_RATE d-modem/slmodemd/modem.h   # 2 -> the fork's, use this
> grep -c SIP_RATE slmodemd/modem.h           # 0 -> the reconstruction's
> ```
>
> Note also that `chancall.sh` defaults `SLMODEMD` to the *reconstruction*, so
> set it explicitly. Paths below that say `D-Modem-fork` should be read as
> `sip-D-modem/d-modem`.



What an hsfuser process has to do, byte for byte and frame for frame, to sit on
the same audio socket as D-modem and the testbench's channel model.

Read-only investigation. Every claim below carries a file and line; confidence
is stated per finding. Nothing in either tree was modified.

---

## 0. The premise needs correcting first

There are **two** D-modems on this machine, with **two incompatible wire
formats**, and the brief describes the older one.

| | `/home/philpem/dev/sip-D-modem` | `/home/philpem/dev/D-Modem-fork` |
|---|---|---|
| upstream | `strozfriedberg/D-Modem` | `cryan209/D-Modem` |
| last touched | 2021-10-29 | 2026-08-16 |
| socket payload | **raw PCM**, no header | **`struct socket_frame`**, 4-byte type + 320-byte union |
| frame | 192 samples / 384 bytes | 160 samples / **324 bytes** |
| socket rate | **9600 Hz** | **8000 Hz** (slmodemd resamples 8000↔9600 internally) |
| sockets | one (`SOCK_STREAM`) | two: audio `SOCK_STREAM` + control `SOCK_DGRAM` |
| child argv | `dial`, `audio_fd` | `dial`, `audio_fd`, `sip_fd` |
| call control | none | typed text messages on the control socket |

Confidence: **high**. Provenance from `git remote -v` and `git log -1
--format=%ci` in each tree. Format from
`/home/philpem/dev/D-Modem-fork/slmodemd/modem.h:103-147` versus
`/home/philpem/dev/sip-D-modem/slmodemd/modem.h:84-86`.

**Target the fork.** Three independent reasons:

1. The only channel model that exists —
   `/home/philpem/dev/sip-D-modem/testbench/chanshim.py` — speaks the fork's
   format (`chanshim.py:57-62`, and its docstring says so explicitly).
   Interoperating "through a channel model" means the fork's format or nothing.
2. `/home/philpem/dev/sip-D-modem/claude_re/tools/hybrid_link.sh:22-23,35`
   links the bench's slmodemd against `/home/philpem/dev/D-Modem-fork/slmodemd`
   and states *"this tree's slmodemd has no `-e` option"*. The bench does not
   run the old one.
3. The old one has no call-control channel at all, so there is no way to signal
   ring or answer across it — see §6.

The rest of this document is about the fork. §9 records what is different about
the old one, for provenance only.

---

## 1. The wire

### 1.1 The audio frame

`/home/philpem/dev/D-Modem-fork/slmodemd/modem.h:103-147`:

```c
#define SIP_RATE 8000
#define SIP_FRAMESIZE (SIP_RATE/(1000/20))      /* 160 samples, 20 ms */

enum socket_frame_types { SOCKET_FRAME_AUDIO, SOCKET_FRAME_VOLUME,
                          SOCKET_FRAME_SIP_INFO };
struct socket_frame_audio    { char buf[SIP_FRAMESIZE * 2]; };  /* 320 */
struct socket_frame_volume   { int value; };                    /*   4 */
struct socket_frame_sip_info { char info[256]; };               /* 256 */
struct socket_frame {
        enum socket_frame_types type;
        union { struct socket_frame_audio audio;
                struct socket_frame_volume volume;
                struct socket_frame_sip_info sip; } data;
};
```

- `sizeof(struct socket_frame)` = **324**, `offsetof(data)` = 4, alignment 4.
  **Verified by compiling the declaration**, `-m32` and `-m64`, both 324. Not
  derived. Confidence: **high**. There is no `#pragma pack`; the enum is a
  plain 4-byte `int` and the union's widest member is 320 bytes, which is
  already a multiple of 4, so no trailing padding appears.
- `type` is a **native-endian 32-bit int**. `replay.py:102` and
  `chanshim.py:276` both pack it as `"<i"`, i.e. little-endian, which is
  correct on x86 and is the only case anything here runs in. Confidence: high.
- Audio payload is **S16_LE**, mono, 160 samples, 8000 Hz. Format constant
  `MODEM_FORMAT MFMT_S16_LE` (`modem.h:84`), `MFMT_S16_LE` =
  size-16 | signed | order-LE (`modem_defs.h:114`). Confidence: high.
- For a `VOLUME` frame only the first 4 bytes of the union are meaningful;
  everything else is whatever the sender's `= { 0 }` left there. **Always send
  the full 324 bytes regardless of type** — every reader on both sides reads a
  fixed 324.

### 1.2 The control frame

Same `struct socket_frame`, `type = SOCKET_FRAME_SIP_INFO`, payload is a
NUL-terminated ASCII string in `data.sip.info[256]`. Carried on a **separate
`AF_UNIX`/`SOCK_DGRAM`** socketpair (`modem_main.c:772`), so message boundaries
are preserved and no framing loop is needed there.

Confidence: high.

### 1.3 There is no handshake, header, magic or sequence number

Nothing is exchanged before the first frame. There is no version field, no
length prefix, no sequence counter, no timestamp. The `type` field is the whole
of the framing. Confidence: **high** — `socket_start`
(`modem_main.c:753-868`) goes straight from `fork()`/`execv()` to writing an
`AUDIO` frame.

---

## 2. Question 1 — framing and blocking semantics

**Short reads are fatal on both sides, by different mechanisms. Neither side
reassembles.**

### slmodemd (the parent)

`modem_main.c:1075-1125`, `mdm_device_read`:

```c
int ret = read(dev->fd, &socket_frame, sizeof(socket_frame));
if (ret < 0) return ret;
switch (socket_frame.type) {
case SOCKET_FRAME_AUDIO:
        if (ret != sizeof(socket_frame)) {
                ERR("audio frame size doesn't match %d - %d\n", ret, sizeof(socket_frame));
                //exit(EXIT_FAILURE);
                return 0;
        }
```

One `read(2)`, no retry loop. A short read whose leading bytes still decode as
`SOCKET_FRAME_AUDIO` returns **0**; one whose leading bytes decode as anything
else falls through the `switch` and spins the `while(1)`, eating the stream
frame-boundary-blind. In the first case, in the main loop
(`modem_main.c:1631-1646`):

```c
count = device_read(dev,inbuf,sizeof(inbuf)/2);
if(count <= 0) {
        ...
        modem_hangup(m);            // hack to force hangup
        m->sample_timer_func(m);
```

so `count == 0` is indistinguishable from EOF and **drops the call**. The
`exit(EXIT_FAILURE)` is commented out, but the hangup path is not: a single
short read ends the session. Confidence: **high**.

Worse, the residual bytes stay queued, so even if the hangup were suppressed
every subsequent frame would be misaligned.

### d-modem (the child)

`d-modem.c:482-487`, `dmodem_get_frame`:

```c
if ((len=read(sm->sock, &socket_frame, sizeof(socket_frame))) != sizeof(socket_frame)) {
        //error_exit("error reading frame",0);
        printf("dmodem_get_frame: error reading frame\n");
}
```

The error exit is commented out, so a short read here **does not stop the
process — it corrupts silently**, dispatching on a partly-overwritten `type`
and permanently desynchronising the stream. This is the failure mode that costs
a debugging session, because it produces no error and no exit, only a modem
that will not train. Confidence: **high**.

`chanshim.py:183-192` and `replay.py:88-97` both implement `read_exactly` with
a comment saying exactly this ("one short read that is treated as a whole frame
desynchronises every frame after it"). They were written that way because it
happened.

### Consequence for us

A `SOCK_STREAM` UNIX socket will not normally split a 324-byte write, but it is
permitted to, and a `SIGSTOP`-ed or memory-pressured peer can make it happen.
So:

- read with a **read-exactly loop** to 324 bytes;
- write each frame with **one `write(2)` of exactly 324 bytes**, and loop on
  short writes;
- never emit a partial frame at teardown.

### Priming

| who | what | where |
|---|---|---|
| slmodemd, once at startup | one zeroed `AUDIO` frame, then one `VOLUME` frame | `modem_main.c:831-846` |
| d-modem, on each newly active call | one zeroed `AUDIO` frame | `d-modem.c:726-729` |
| d-modem selftest mode, when a call goes active | one zeroed `AUDIO` frame (`selftest_kick_parent_audio`) | `d-modem.c:157-169`, called at `:317` and `:387` |

**The count matters, and it is not a timing pad — it is flow-control credit.**
See §3. One frame each way is the whole budget. Confidence: **high**.

Note the ordering subtlety: slmodemd's `VOLUME` frame arrives second, and
`dmodem_get_frame`'s `while(1)` loop consumes non-`AUDIO` frames and keeps
reading (`d-modem.c:482-520`). So a `VOLUME` frame contributes **no** credit.
Any implementation of the parent role must count only `AUDIO` frames as credit.

---

## 3. Question 2 — timing and flow control

**Nobody paces the stream with a clock. It is a credit loop, and slmodemd has
no clock of its own at all.**

The parent's main loop (`modem_main.c:1494-1697`) is:

```c
if(m->started) FD_SET(dev->fd,&rset);
ret = select(max_fd + 1,&rset,NULL,&eset,&tmo);      /* tmo = 1 s */
...
if(FD_ISSET(dev->fd, &rset)) {
        count = device_read(dev,inbuf,sizeof(inbuf)/2);   /* one frame -> 192 @ 9600 */
        ...
        modem_process(m,inbuf,outbuf,count);
        count = device_write(dev,outbuf,count);           /* one frame back */
```

Exactly **one 324-byte frame in, one 324-byte frame out**, and nothing happens
until a frame arrives. The 1-second `select` timeout only services AT/PTY work;
`ret == 0` `continue`s without touching the audio path (`:1593-1595`). There is
no `nanosleep`, no timerfd, no `SIGALRM` driving the datapump.

Consequences, all confidence **high**:

- **slmodemd runs at whatever rate you feed it.** That is precisely how
  `replay.py` works — it feeds a WAV file as fast as slmodemd asks and the run
  "CANNOT be perturbed by machine load" (`replay.py:48-52`). Faster than real
  time is fine. Slower than real time is fine. Stopping is fine — it just
  waits. One caveat: the datapump's timers are **sample-counted**
  (`modem_process`: `m->count += count`, `m->sample_timer`, `modem.c:689-695`)
  and scale with the feed, but anything reading the wall clock does not —
  `sip_report_ring` uses `gettimeofday`, and the main `select` timeout is a
  fixed 1 s. Non-real-time runs are established practice on this bench; just do
  not expect ring cadence or AT timeouts to scale with them.
- **Back-pressure exists but is never reached.** A UNIX stream socket's buffer
  is ~200 KB, hundreds of frames; the credit model means at most one or two
  frames are ever in flight, so `write(2)` never blocks in practice. Do not
  rely on the socket for pacing, and do not rely on it to block you.
- **The credit is conserved by construction.** slmodemd emits exactly one frame
  per frame consumed, so total credit in the loop is fixed at whatever priming
  injected. Lose a frame and the loop deadlocks; duplicate one and latency
  grows by 20 ms permanently.
- **If a peer is slow, everyone waits.** `chanshim.py:264-273` does
  `peer.sendall(out)` then a blocking `peer.recv` — the whole two-modem
  emulation is one serialised chain. `chancall.sh` documents the observable
  symptom of a half-started chain: "one `call: process` line on the originator
  and then silence".

`m->update_delay` (`modem.h:428`) would inject or drop samples outside the
one-in-one-out discipline, but **it is never assigned anywhere in the fork** —
`grep update_delay modem.c` finds nothing. Dead code inherited from the ALSA
path. Confidence: high. (If it ever were nonzero, `mdm_device_write`'s
`size < MODEM_FRAMESIZE` guard at `:1164` would make the parent bail out with
"cannot update delay" — a latent bug, not our problem.)

### The tension with our engine, stated plainly

hsfuser is driven by a free-running `nanosleep(8 ms)` (`src/main.c:72-82`) and
cannot block on a peer. The D-modem interface is a blocking credit loop with no
clock. These do not compose by themselves. The resolution is to pick which side
holds the clock, per topology:

- **Against `chanshim.py` or another lockstep participant**: the socket holds
  the clock. Drive `hwloop_tick()` from frame arrival, not from `nanosleep`.
  A 160-sample 8 kHz frame is 320 samples at 16 kHz, which is 2.5 of our
  128-sample blocks — so the repeating unit is **2 frames (40 ms) = 5 ticks =
  640 samples at 16 kHz**. An elastic buffer of one block absorbs the half.
- **Against a bare slmodemd (no channel model)**: we may hold the clock,
  because slmodemd is purely reactive. Keep the 8 ms tick, emit a frame every
  20 ms of produced audio, read non-blocking.

Either way an explicit under-run policy is needed — see the requirements list.

---

## 4. Question 3 — sample rate and level

### Rate

**8000 Hz on the socket. 9600 Hz is internal to slmodemd and never appears on
the wire.** Confidence: **high**, from three independent places:

- `modem.h:103-104` — `SIP_RATE 8000`, `SIP_FRAMESIZE 160`.
- `d-modem.c:1028` — `pjmedia_port_info_init(&port.base.info, &name, SIGNATURE,
  SIP_RATE, 1, 16, SIP_FRAMESIZE)`, i.e. 8000 Hz / 1 ch / 16 bit / 160 samples.
- `modem_main.c:860-861` creates the two resamplers, and
  `claude_re/src/core/fixedrc.c:31-32` documents the mode numbers:
  `RcFixed_Create(2)` is 5:6 = **8000→9600** (`rcSIPtoMODEM`) and
  `RcFixed_Create(3)` is 6:5 = **9600→8000** (`rcMODEMtoSIP`). Applied at
  `modem_main.c:1105` and `:1171`.

`MODEM_RATE 9600` (`modem.h:85`) is the *host* rate the datapump is clocked at;
`MODEM_FRAMESIZE` = 192 and `MODEM_FRAG` = 48 are counts at that rate and stay
inside the process. `MDMCTL_SPEED` is passed 9600 (`modem.c:1130`) and
`socket_ioctl` swallows it returning 0 (`modem_main.c:1053-1060`) — it never
reaches the socket.

The interface quantum is **20 ms** in both variants, which is the one thing
that did not change.

### Level

**Full-scale int16, unscaled. Nothing on the socket path applies gain.**
Confidence: **medium-high**.

- `dmodem_put_frame` (`d-modem.c:451-469`) is a `memcpy` and a `write`. No
  scaling.
- `dmodem_get_frame` (`d-modem.c:490-497`) is a `memcpy`. No scaling.
- `mdm_device_read`/`mdm_device_write` apply only `RcFixed_Resample`, whose
  coefficients are Q14 polyphase banks designed for unity passband gain
  (`claude_re/src/core/rc_coeffs.c`). No explicit gain term.
  Measured, not assumed: summing each polyphase branch of `rc_coeff_10c80`
  (mode 2, 36 taps x 6 phases) gives 16382, 16382, 16383, 16384, 16383, 16382,
  and `rc_coeff_10b40` (mode 3, 32 taps x 5 phases) gives 16385, 16385, 16386,
  16386, 16385 — against a Q14 unity of 16384, i.e. within 0.02%. The
  resampler applies no level change in either direction.
- The **only** gain constant near the boundary is the `SOCKET_FRAME_VOLUME`
  path, `d-modem.c:499-514`: `level = value / 3.0` for `value` in 0..3, applied
  by `pjsua_conf_adjust_tx_level` to `left_audio_id` / `right_audio_id`. Those
  are the splitcomb's **local loudspeaker monitor** ports created under
  `#ifdef WITH_AUDIO` (`d-modem.c:665-696`), not the network path.
  `testbench/g711level.py:32-35` states this from the other direction: *"Nothing
  in d-modem scales the network path ... the `conf_adjust_tx_level` calls there
  are all on the splitcomb's loudspeaker ports (finding 1940)"*, and that
  decoded A-law peaks land on exactly 32256, A-law's top codeword, proving
  nothing scaled them.
- The value carried is slmodemd's `modem_volume`, set from `MDMCTL_SPEAKERVOL`
  (`modem_main.c:1046-1049`) — the AT `L` command. It is a monitor-speaker
  volume, not a line level. **Do not use it as a channel gain.**

So a level mismatch will not be flagged anywhere. The tolerance is wide but not
infinite: `g711level.py:14-21` measures G.711's SNR plateau as **flat at about
37.5 dB across a ~24 dB span** of input level, bounded by clipping above and
falling off the companding range below. A V.34 waveform's peak-to-average is
11-14 dB, so aim to keep peaks a few dB below full scale rather than
normalising to it.

`modem_process` DC-blocks its input unconditionally (`modem.c:682`,
`dcr_process`), so a small DC offset from our side is tolerated. Confidence:
medium.

---

## 5. Question 4 — the channel model

### `chanshim.py` is the model, and it has a defined role

`/home/philpem/dev/sip-D-modem/testbench/chanshim.py`. Two instances, one per
modem, each launched **in d-modem's place** as slmodemd's `-e` target, joined
to each other over a loopback TCP socket:

```
slmodemd A  --324-byte frames-->  chanshim A  --320 raw bytes-->  chanshim B  --324-byte frames-->  slmodemd B
```

- On the **slmodemd side** it speaks the full 324-byte frame protocol, reading
  with `read_exactly` and answering every `AUDIO` frame with exactly one
  `AUDIO` frame (`chanshim.py:224-280`).
- On the **peer side** it speaks **raw S16_LE PCM, 320 bytes (160 samples at
  8000 Hz), no header at all**, strict lockstep: `peer.sendall(out)` then
  blocking `recv` of exactly `AUDIO_BYTES` (`chanshim.py:268-275`).
- Impairments are applied on transmit, in this order (`Channel.apply`,
  `chanshim.py:168-181`): FIR band limit fitted to the VG204's measured
  response → fixed delay → optional AWGN → clip to int16. Jitter-buffer slip is
  applied on receive (`slip_apply`, `chanshim.py:127-166`).

**There is no file format.** Configuration is entirely by environment variable,
because "slmodemd execs the `-e` program with an argv it builds itself, so
there is nowhere to put a flag of our own" (`replay.py:106-111`):

| variable | default | meaning |
|---|---|---|
| `CHAN_ROLE` | `client` | `server` binds and listens, `client` connects |
| `CHAN_PORT` | `45001` | loopback TCP port for the peer link |
| `CHAN_SEED` | `12345` | RNG seed — **must be identical on both sides**, or the two directions get independent noise, which no real line has (`chancall.sh:48-50`) |
| `CHAN_DELAY_MS` | `70` | one-way delay |
| `CHAN_LOSS` | `0` | per-frame loss probability; a lost frame is 20 ms of silence **in phase** |
| `CHAN_SNR` | unset | AWGN SNR in dB; deliberately off by default, the bench cannot measure its own noise floor |
| `CHAN_SLIP` | `0` | jitter-buffer underruns per second; **inserts** 10 ms of repeated audio and shifts everything after it later |
| `CHAN_SLIP_MAX_MS` | `500` | cap on the slip queue |
| `CHAN_TILT` | `0` | linear dB slope 300–3400 Hz; negative is the physical case |
| `CHAN_TIMING` | unset | `1` logs `CHANLAT` percentiles of peer turnaround |

`chancall.sh` is the driver: it starts two `slmodemd -d9 -e chanshim.py` with
matching `CHAN_PORT`/`CHAN_SEED` and opposite `CHAN_ROLE`, then drives each PTY
with `replaydte.py`. Note its documented trap: **the answering side must be
given `ATA`, not `ATS0=1`**, because `chanshim.py` models a wire and never
sends a ring, so auto-answer waits for a bell that cannot ring
(`chancall.sh:78-85`).

Related harnesses, same `-e` slot, same 324-byte format:

- `replay.py` — feeds a recorded `*_8k.wav` in d-modem's place. Open loop.
- `relay.py` / `rtprelay.py` — RTP-side tooling for real bench calls.
- `linesim.py` is **not** a channel model: it is an offline Monte-Carlo scoring
  harness for tilt estimators. Do not try to insert it in the path.

Confidence on all of §5: **high** (read directly from the scripts).

### There is no third seat at the channel

Read `peer_socket` (`chanshim.py:193-215`) before designing anything: the role
is `server` **or** `client`, there is exactly one `ls.listen(1)`, one
`accept()`, and then `ls.close()`. The topology is strictly *chanshim ↔
chanshim*, each with its own slmodemd behind it. **There is no port on which a
third participant joins an existing channel.**

And the impairment is applied on **transmit**: `ch.apply()` is called on what a
shim has just received from *its own* slmodemd, before sending to the peer
(`chanshim.py:263-268`). Each shim therefore owns exactly one direction of the
channel.

That kills the obvious shortcut. If hsfuser opens a TCP socket to `CHAN_PORT`
and speaks the raw 320-byte peer protocol, it is not *joining* the model — it
is **replacing one of the two shims**, and with it the half of the channel that
impairs our transmit. The far end would hear us over a perfect wire while we
hear it over a modelled one. That is worse than no channel model, because it
looks like it is working.

### The three honest options

**(a′) Raw peer protocol, with our own copy of the model.** Speak the 320-byte
lockstep TCP protocol *and* reimplement `Channel.apply` — the same FIR, delay,
loss, slip and tilt, driven from the same `CHAN_*` variables and the same seed.
Symmetric and correct, but we then own a second implementation of the model and
inherit the "identical seed on both sides" invariant. Not a small change, and
any divergence from `chanshim.py` silently invalidates comparisons against the
bench.

**(b) The `-e` parent role — implement the parent half of the fork's protocol.**
hsfuser forks and execs the `-e` child (`chanshim.py`, `replay.py`, or the real
`d-modem`), owns both sockets, primes them, and speaks the control vocabulary.
This gets `chanshim.py` **unmodified**, so the model is the bench's model by
construction, and it buys the rest of the tooling with it: `chancall.sh`,
`replay.py`, real SIP calls through `d-modem`, `relaycall.sh`. Larger, and it is
the option that needs §6.

Option (b) is the right shape *because* hsfuser is a modem, not a transport:
d-modem occupies the "line" slot, and so does `chanshim.py`. Being the child
would mean pretending to be a transport, which we are not.

**(c) `-e` parent with `replay.py` as the child — the recommended first
milestone.** No channel model, no live peer, one recorded `*_8k.wav` fed in at
whatever rate we ask for. It exercises the entire 324-byte framing, the priming
and credit path, the control socket and the resampler against real code, with
nothing real-time and nothing to synchronise. It is a strictly smaller step than
(a′) and it validates the part most likely to be wrong. Graduate to (b) with
`chanshim.py` once frames survive a replay.

---

## 6. Question 5 — everything else that can break interop

### 6.1 The control protocol

`AF_UNIX`/`SOCK_DGRAM` socketpair, 324-byte `socket_frame` with
`type = SOCKET_FRAME_SIP_INFO`, `data.sip.info` a NUL-terminated string.
Datagram, so one `sendto`/`recv` per message and no reassembly.

**Parent → child** (`return_data_to_child`, `modem_main.c:870-883`), all begin
with `'M'`:

| message | meaning | sent from |
|---|---|---|
| `MH<n>` | hook state: `0` on-hook (child hangs up all calls), `1` off-hook | `socket_start:854`, `socket_hangup:943` |
| `MD<dialstring>` | dial this number | `socket_dial:900` on `ATD` |
| `MA` | answer the pending incoming call | `socket_dial:912` on `ATA` **or** auto-answer |

**Child → parent** (parsed at `modem_main.c:1550-1572`), the parent only
inspects messages beginning with `'S'`:

| message | meaning | sent from |
|---|---|---|
| `SR` | incoming call / ringing | `d-modem.c:753` (`on_incoming_call`), `d-modem.c:379` (selftest) |
| `SH` | remote hangup | `d-modem.c:624` (`on_call_state` DISCONNECTED), `d-modem.c:391` (selftest) |
| `CALLING` | informational, **ignored** — the parent matches only `'S'` | `d-modem.c:1175` |

`SR` sets `sip_ringing`; `sip_report_ring` (`modem_main.c:259-274`) then calls
`modem_ring_notify` **at most once every 2000 ms** for as long as the flag is
set — that is the ring cadence presented to the AT layer. `SH` calls
`modem_hangup` and forces the sample timer (`:1560-1570`).

Confidence: **high**, both sides read.

### 6.2 `argv[1]`, the dial string, is normally empty

`socket_start` is called **once at startup**, before the main loop
(`modem_main.c:1899`), not per call. At that point `m->dial_string` is empty,
so the child is exec'd with an empty `argv[1]`. The real number arrives later as
an `MD` control message. The fork's own comment says so
(`d-modem.c:406-411`): *"slmodemd starts d-modem at init time with an empty
dial string and sends the real number over the socket ('D' packet) afterwards,
so argv never carries it."*

The full child argv (`modem_main.c:795-813`) is:

```
modem_exec [--sip-server S] [--sip-user U] [--sip-password P] <dial> <audio_fd> <sip_fd>
```

— which is why `chanshim.py:228` and `replay.py:121` take the audio fd as
**`sys.argv[-2]`, not `argv[-1]`**. `modem_exec` comes from slmodemd's
mandatory `-e`/`--exec` option (`modem_cmdline.c:134`).

Both file descriptors are inherited across `execv` (no `CLOEXEC` is set) and
passed as decimal strings.

Confidence: high.

### 6.3 Call setup and teardown, end to end

Originating:

```
AT layer: ATD1901
  -> socket_dial: sip_modem_hookstate = 1; send "MD1901"
  -> child places the call
  -> media becomes active: child writes one zeroed AUDIO frame  (credit)
  -> audio loop runs
```

Answering:

```
child: incoming call -> send "SR"; stash pending_call_id
  -> parent: sip_ringing = 1; modem_ring_notify() every 2 s
  -> AT layer: ATA (or ATS0 auto-answer)
  -> socket_dial: send "MA"
  -> child: pjsua_call_answer(...)
  -> media active -> one zeroed AUDIO frame  (credit)
```

Teardown, in all its forms:

| trigger | mechanism |
|---|---|
| local hangup (ATH, DTE drop) | `socket_hangup` sends `MH0`; child calls `pjsua_call_hangup_all` (`d-modem.c:1142-1149`) |
| remote hangup | child sends `SH`; parent calls `modem_hangup` |
| audio socket EOF or error | `device_read` returns ≤ 0 → `modem_hangup` (`modem_main.c:1633-1645`) — **EOF on the audio socket is the hangup signal of last resort** |
| process shutdown | `socket_stop` sends **`SIGTERM`** to the child pid (`modem_main.c:918-935`); the child's handler hangs up and exits (`d-modem.c:767-781`) |

Note the audio socket is **never closed and reopened** between calls. It is set
up once at startup and torn down once at exit. Audio simply stops flowing when
no call is active, because the child stops relaying (selftest: `if (!call_active
|| !have_peer) continue;`, `d-modem.c:339-340`) — and it restarts by the child
injecting one fresh credit frame. Confidence: high.

### 6.4 `d-modem`'s local selftest mode — two modems, no SIP

Not in the brief, and directly useful. `DMODEM_SELFTEST_ID=<id>` (optionally
`DMODEM_SELFTEST_DIR`, default `/tmp`) puts d-modem into `run_local_selftest`
(`d-modem.c:212-403`): it binds `AF_UNIX`/`SOCK_DGRAM` at
`<dir>/dmodem-selftest-<id>.sock` and relays whole `socket_frame`s to a peer
d-modem instead of over SIP. Peer-to-peer vocabulary on that datagram socket:

| message | meaning |
|---|---|
| `D<self_id>` | invite; receiver reports `SR` upward and sets `incoming_pending` |
| `A` | answered; both sides set `call_active` and kick one AUDIO frame upward |
| `H` | hangup; receiver reports `SH` upward |
| `AUDIO` frame | relayed verbatim, only while `call_active` |

The "dial string" is the peer's selftest id, mapped straight to a socket path
(`selftest_set_peer`, `d-modem.c:193-210`), with `selftest_sanitize_id`
replacing anything outside `[A-Za-z0-9_-]` with `_`.

This is the existing "connected directly" topology, and it shows how call
control is meant to be modelled without SIP. Confidence: high.

### 6.5 Miscellaneous hazards

- **`MDMCTL_IODELAY` is 240 by default** (`modem_main.c:1027-1044`), overridable
  by `SLMODEMD_IODELAY` in 0..240. The comment block at `:962-1026` is the most
  valuable thing in the file: this single number sets the V.34 pipeline latency
  *and* the echo canceller's reach (`echo_delay = IODELAY + 4 - 0x30 + 0x68`),
  it is a *wait* rather than a budget, and **V.34 cannot connect below 86**
  because `filtdelay` must reach 57. It is slmodemd's internal parameter, not
  something on the wire — but if we build an equivalent knob it needs the same
  treatment, and if we place the far end behind `CHAN_DELAY_MS` we are inside
  the regime that comment describes.
- **`MDMCTL_CODECTYPE` returns `CODEC_UNKNOWN`** in the fork
  (`modem_main.c:959-961`) to disable hardware-specific prefilter compensation
  on a VoIP path. The old tree returned `4` (`CODEC_STLC7550`) with a comment
  saying 0 also worked. Ours has its own codec model; the lesson is that a
  VoIP path should not have an analogue codec's prefilter compensation applied.
- **`m->started` gates the audio read** (`modem_main.c:1516-1517`). Before
  off-hook the parent does not read the socket at all, so anything the child
  sends queues up. A child that free-runs before the call starts will fill the
  socket buffer; `chanshim.py` and `d-modem` both avoid this by only relaying
  during an active call.
- **`inbuf`/`outbuf` are 4096 bytes** (`modem_main.c` statics) and
  `device_read` is called with `sizeof(inbuf)/2` = 2048; `mdm_device_read`
  rejects `size < MODEM_FRAMESIZE` (192). Irrelevant to the wire, but it means
  the parent will never ask for more than one frame at a time.
- **The `-e` program's stdout/stderr are inherited.** `chancall.sh` scrapes the
  combined log for `/dev/pts/N`. If we take the parent role, keep stderr
  line-buffered and print the PTY path.

---

## 7. Where hsfuser stands today

- **16000 Hz, 128-sample blocks, 8.000 ms** (`src/hwloop.c:12`,
  `src/main.c:75`). The 128 is hardcoded inside the driver object itself
  (`docs/sample-pump-contract.md`, the literal `$0x80` at `45e`), and 16 kHz is
  derived three independent ways in §4 of that document. **The rate is not
  negotiable**; a resampler is mandatory.
- 16000 ↔ 8000 is a clean **2:1** ratio — simpler than the 5:3 that the old
  9600 Hz protocol would have forced. Decimation still needs an anti-alias
  low-pass below 4 kHz **on our side**: the channel model's band limit is
  applied on the far side of the socket and does nothing for our decimator.
- Our tick does not divide the frame: 20 ms is 2.5 ticks. The repeating unit is
  **2 frames = 40 ms = 5 ticks = 640 samples at 16 kHz = 320 samples at 8 kHz**.
- `docs/sample-pump-contract.md` records that the engine tolerates ±12 samples
  of jitter per callback (116…140) but logs outside that. Do not use jitter to
  absorb the half-block; use a buffer.
- **The local line model must stay local.** `docs/README.md` and
  `docs/session-start.md` record that `DialerDialString` arms a dial-tone
  timeout unconditionally and `ATX` cannot disable it, so a modem going
  off-hook into digital silence hangs up with `NO DIALTONE`; and that ring
  detection has a real timing window (`docs/ring-detection.md`). None of that
  can come from the socket — `chanshim.py` models a wire and knows nothing
  about call setup. Dial tone, DTMF absorption and ring cadence stay on our
  side of the boundary, driven by the control messages, exactly as slmodemd's
  `socket_dial`/`sip_report_ring` do it at the AT layer.
- The `ATS0=1` auto-answer that works today between two in-process instances
  **will not work against a channel model**, for the reason `chancall.sh:78-85`
  documents. Either the answering side is driven with `ATA`, or our local line
  model synthesises ring cadence from an `SR`-equivalent.

---

## 8. Requirements

What an hsfuser implementation must satisfy to be a drop-in participant.

**Wire format**

1. Audio payload is **S16_LE, mono, 8000 Hz, 160 samples = 320 bytes per
   frame**, 20 ms.
2. On the `-e` audio socket, wrap it in `struct socket_frame`: a **native
   little-endian 32-bit type field** (`0` = AUDIO, `1` = VOLUME, `2` = SIP_INFO)
   followed by a 320-byte union — **exactly 324 bytes**, always, whatever the
   type. Zero-fill unused union bytes.
3. On a raw peer link (the `chanshim`-to-`chanshim` TCP protocol), send **raw
   320-byte PCM with no header** — no `socket_frame`. But note §5: taking that
   seat means *replacing* one shim, so the channel model's impairments must be
   reimplemented on our transmit or the channel is only half modelled.
4. Never send a partial frame. One `write(2)` per frame; loop on short writes.
5. Always read with a read-exactly loop to the full frame size. A short read
   that is treated as a whole frame desynchronises the stream permanently, and
   neither peer will report it usefully — slmodemd silently drops the call,
   d-modem silently corrupts.

**Pacing**

6. Treat the audio socket as **credit-based, not clocked**: emit exactly one
   frame for every frame consumed, in steady state.
7. Prime with **exactly one AUDIO frame** in each direction when the call
   becomes active. Count only AUDIO frames as credit — a VOLUME frame carries
   none. Extra priming frames are permanent added latency, not safety.
8. Decouple the socket from the 8 ms tick with an **elastic buffer**, sized to
   at least one 128-sample block plus one frame (320 samples at 16 kHz). The
   repeating unit is 5 ticks per 2 frames.
9. State and implement an explicit under-run / over-run policy, because the
   engine cannot block:
   - **under-run** (tick due, no frame): feed the engine silence for that block
     and record the debt;
   - **catch-up**: consume the backlog by draining the buffer rather than by
     bursting output, and **cap** the buffer — drop oldest beyond the cap, so
     latency cannot grow without bound;
   - never block the tick thread on `read(2)`; use non-blocking I/O or a
     dedicated socket thread.
10. Against any lockstep participant (`chanshim.py`, `replay.py`, another
    hsfuser), prefer **driving the tick from frame arrival**. The peer blocks on
    us; a free-running clock on both ends of a lockstep link only guarantees
    drift. Against a bare `d-modem`, whose pacing comes from pjsua's media
    clock, we may keep the 8 ms tick.

**Rate and level**

11. Resample **16000 ↔ 8000, 2:1**, with an anti-alias low-pass below 4 kHz on
    the decimating side. Do not rely on the channel model's band limit.
12. Emit **unscaled full-scale int16**. Nothing on the D-modem path applies
    gain, and no level mismatch will be reported — it shows up as failure to
    train. Keep peaks a few dB below clipping (V.34 peak-to-average is
    11–14 dB); the G.711 SNR plateau is flat across ~24 dB, so precision is not
    required, only avoiding clipping and avoiding the bottom of the companding
    range.
13. Do not treat `SOCKET_FRAME_VOLUME` as a channel gain. It is the AT `L`
    monitor-speaker volume, 0..3, and on the far side it only touches local
    loudspeaker ports.

**Call control** (required only for the `-e` parent role)

14. Two sockets: audio on `AF_UNIX`/`SOCK_STREAM`, control on
    `AF_UNIX`/`SOCK_DGRAM`. Both created before `fork()`, both inherited across
    `execv` without `CLOEXEC`.
15. Child argv is exactly `<dial> <audio_fd> <sip_fd>` after any option flags —
    audio is `argv[-2]`. Exec the child **once at startup**, with an **empty**
    dial string, and deliver the real number later as `MD<number>`.
16. Emit `MH<0|1>` on hook changes, `MD<number>` to dial, `MA` to answer.
    Consume `SR` (ring) and `SH` (remote hangup); ignore anything else, and
    match on the leading character only.
17. Ring notification is rate-*limited*, not periodic: fire immediately on the
    first `SR`, then **no more often than once every 2000 ms** for as long as
    the flag is latched. Matches `sip_report_ring` (`modem_main.c:259-274`),
    which is polled twice per loop iteration and fires on `elapsed_ms >= 2000`.
18. Treat EOF or error on the audio socket as hangup. On shutdown, `SIGTERM`
    the child and reap it.

**Local line model**

19. Keep dial tone, DTMF and ring cadence **on our side** of the socket. The
    driver hangs up with `NO DIALTONE` if it goes off-hook into digital
    silence, and `ATX` cannot disable that check. The socket carries
    post-answer audio only; call progress is signalled out of band.
20. Do not rely on `ATS0=1` auto-answer against a channel model — there is no
    ring on that path. Either drive the answering side with `ATA`, or
    synthesise ring cadence locally from a control message.

**Interop hygiene**

21. Do not invent configuration. Reuse the existing environment-variable
    convention (`CHAN_ROLE`, `CHAN_PORT`, `CHAN_SEED`, `CHAN_DELAY_MS`,
    `CHAN_LOSS`, `CHAN_SNR`, `CHAN_SLIP`, `CHAN_SLIP_MAX_MS`, `CHAN_TILT`), and
    keep `CHAN_SEED` identical on both sides of one channel.
22. Target the **fork** (`cryan209/D-Modem`, `/home/philpem/dev/D-Modem-fork`).
    The 2021 tree's 9600 Hz / 384-byte protocol has no channel model, no control
    channel, and nothing on the bench speaks it.

---

## 9. Appendix: the 2021 protocol, for provenance

`/home/philpem/dev/sip-D-modem`. Recorded because the brief describes it, not
because we should implement it.

- `d-modem.c:215-216` — `port.sock = atoi(argv[2])`,
  `pjmedia_port_info_init(..., 9600, 1, 16, 192)`: 9600 Hz, 192 samples, 20 ms.
- `d-modem.c:221-223` — primes with 384 zero bytes.
- `d-modem.c:64-70` — `read(sock, buf, size) != size -> error_exit`, i.e. a
  short read **kills the process**. (The fork removed the exit and gained a
  silent corruption instead.)
- `slmodemd/modem_main.c:616-655` — one `socketpair(AF_UNIX, SOCK_STREAM)`,
  `fork`, `execl(modem_exec, modem_exec, m->dial_string, "<fd>", NULL)`, then
  the parent writes `192*2` = 384 zero bytes.
- `slmodemd/modem_main.c:712-724` — `mdm_device_read`/`write` are a bare
  `read`/`write` with `ret /= 2`, so the *parent* here tolerates any read
  length — but truncates an odd byte count, which offsets every following
  sample by one byte for the rest of the session.
- `slmodemd/modem_main.c:941-1001` — the same one-in-one-out credit loop, so
  §3's flow-control analysis applies unchanged.
- `slmodemd/modem_main.c:682-686` — `MDMCTL_IODELAY` hardcoded to **0**, with
  the real computation commented out. The fork replaced this with 240 and the
  long justification quoted in §6.5.
- There is no control socket, so no ring, no answer, no hangup signalling: the
  dial string in `argv[1]` is the only call-setup information that ever crosses
  the boundary, and it is passed once at exec time.

---

## Confidence summary

| finding | confidence | basis |
|---|---|---|
| Two protocols exist; the fork is current and is what the bench runs | high | git provenance, `hybrid_link.sh:22-23,35` |
| 324-byte frame layout, LE type field, S16_LE payload | high | `modem.h:122-147` + compiled `sizeof` check, both `-m32` and `-m64` |
| 8000 Hz on the socket, 9600 Hz internal only | high | `modem.h:103-104`, `d-modem.c:1028`, resampler modes 2/3 |
| Short read is fatal (parent) / corrupting (child) | high | `modem_main.c:1094-1098` + `:1633-1645`; `d-modem.c:484-487` |
| One frame in, one frame out; no clock in slmodemd | high | `modem_main.c:1494-1697`, corroborated by `replay.py:48-52` |
| Priming is credit, one AUDIO frame each way | high | `modem_main.c:831-846`, `d-modem.c:726-729`, `:157-169` |
| No gain anywhere on the socket path | medium-high | code read on both sides + `g711level.py:32-38` measurement |
| Control vocabulary `MH`/`MD`/`MA` and `SR`/`SH` complete | high | both senders and the sole parser read |
| `CALLING` is ignored by the parent | high | `modem_main.c:1556` matches `'S'` only |
| `update_delay` is dead code | high | declared `modem.h:428`, never assigned |
| `chanshim.py` peer link is raw 320-byte lockstep PCM | high | `chanshim.py:268-277` |
| G.711 SNR plateau ≈37.5 dB over ~24 dB | medium | `g711level.py` docstring; measurement not re-run here |
| RcFixed resampler is unity gain | high | per-phase tap sums computed from `rc_coeffs.c`: mode 2 (8000→9600) 16382–16384, mode 3 (9600→8000) 16385–16386, against Q14 unity 16384 — within 0.02% |
| Absolute transmit level slmodemd actually produces | **not determined** | would need a live capture; nothing in the tree states it as a number |
| Whether hsfuser's engine tolerates being clocked by frame arrival rather than wall time | **not determined** | requires experiment; the ±12-sample callback tolerance is documented but the engine's timer subsystem is jiffies-driven |
