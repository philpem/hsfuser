# PJSIP as the SIP/RTP backend

The SIP front end does not need writing. `/home/philpem/dev/sip-D-modem/d-modem`
is already a PJSUA client that bridges SIP/RTP to a softmodem over exactly the
`socket_frame` format `src/dmframe.c` speaks, and it vendors pjproject-2.15.1.
Making HSF a SIP modem is therefore an integration job, not a PJSIP job.

## How d-modem is built

`d-modem.c` registers a custom `pjmedia_port` whose `put_frame` / `get_frame`
do not touch a sound card — they write and read `struct socket_frame` on a UNIX
socket:

```
Asterisk <--SIP/RTP--> d-modem  <--socket_frame over AF_UNIX-->  softmodem
                    (pjsua + custom pjmedia_port)
```

Two facts make this fit us with almost no new audio code:

- The frame is the 324-byte `socket_frame` already implemented in
  `src/dmframe.c` — 160 samples of S16LE at 8 kHz, one per 20 ms.
- It negotiates **PCMA/8000** (G.711 A-law), which `src/g711.c` already models
  and which §1 of [channel-results.md](channel-results.md) measured as free.

## The role split, which is the thing to get right

**slmodemd is the parent and launches d-modem**, not the other way around:

```
d-modem <dialstr> <audio_fd> <sip_fd>          (d-modem.c:831-833)
```

The two fds are inherited socketpairs. So hsfuser takes slmodemd's role: it
spawns `d-modem` and owns both fds. That suits the existing architecture, since
`exchange.c` already forks modem children and relays frames between them — the
SIP mode replaces the peer modem and the channel model with one child process.

The SIP password is deliberately **not** in `argv` (it would be visible to every
user via `ps`); it is passed by environment and over the control socket.

## The control protocol

Messages ride in a `socket_frame` of type `SOCKET_FRAME_SIP_INFO`, payload a
NUL-terminated string in `data.sip.info`. The leading letter is a direction
marker checked separately, so the command is the *second* byte.

| direction | message | meaning |
|---|---|---|
| modem → d-modem | `MD<number>` | dial |
| modem → d-modem | `MA` | answer the pending inbound call |
| modem → d-modem | `MH<0\|1>` | hook state: `MH0` hangs up, `MH1` is off-hook |
| d-modem → modem | `SR` | incoming call ringing |
| d-modem → modem | `SH` | remote hung up |

`MH` carrying a hook state rather than being a bare command is easy to miss:
`d-modem.c:1135` does `packet++; hs = atoi(packet);` and hangs up only on a
*transition* to on-hook. On an inbound call d-modem stores the `call_id` and
waits for `MA` before answering (`d-modem.c:761`).

This maps onto hsfuser's existing control vocabulary almost one-for-one, which
is why the mismatch was worth resolving rather than working around:

| hsfuser today | SIP_INFO equivalent |
|---|---|
| `OFFHOOK` (originate) | `MD<number>` then `MH1` |
| `OFFHOOK` (answer) | `MA` |
| `ONHOOK` | `MH0` |
| `RING` (to the modem) | `SR` |
| — | `SH` → report `NO CARRIER` to the DTE |

The control fd is currently unwired (`HSF_NOCTL`) precisely because slmodemd
sends 324-byte frames here where our channel speaks newline-delimited text.
That is the gap to close, and it is the only real protocol work.

## The bench, and its safety rules

Read `/home/philpem/dev/sip-D-modem/README.md` before anything dials.

- **The PBX reaches the PSTN.** Allowed destinations are **1901, 1902, 1903 and
  4242, and nothing else.** The allow-list is enforced three times over —
  `row.sh`, `dmodem-guard-fork.sh`, and `d-modem.c` itself — because only the
  last covers a call the modem places on its own. An hsfuser dial path must
  respect it too, or it simply becomes a fourth way around it.
- Credentials are in `asterisk-login-4242.secret` and `-4343.secret`
  (`Server` / `Extension` / `Secret`). Read at point of use, passed by
  environment, never echoed, never in `argv`.
- **Real-time DSP needs an idle machine.** A neighbouring build at 100 % is
  enough to make a measurement untrustworthy.

Two extensions and an external trunk that loops back to one of them, so a call
can be made to traverse the internet and return.

## What the live bench would settle

The modelled channel gets 33600 (§1–§3), so the interesting part is where the
model and reality diverge:

- **Extension to extension**, both HSF — the direct control against 33600 over
  the modelled channel.
- **Over the trunk** — real jitter, real loss, and above all **two genuinely
  independent oscillators**. This is the first real test of §5's conclusion
  that an RTP path needs an asynchronous sample-rate converter; everything
  measured so far used one machine's clock with the offset modelled on top.
- **Jitter buffer depth.** d-modem exposes `DMODEM_JB_MAX_PRE` and
  `DMODEM_JB_MAX`, so §6's "covered jitter is free, uncovered jitter is loss"
  is directly testable against a real network rather than a model.
- **HSF to slmodemd** — the cross-project interop test this whole channel
  effort was building toward.
