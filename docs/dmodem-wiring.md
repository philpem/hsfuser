# Wiring hsfuser to the D-modem fork

How to connect our Conexant HSF datapump to the D-Modem fork's processes, at
the process and protocol level. Two integrations are described:

- **(A)** hsfuser **replaces slmodemd** — our HSF datapump drives `d-modem`.
- **(B)** hsfuser **replaces d-modem** — slmodemd's Smart Link datapump talks to
  our Conexant datapump over the socket. No SIP, no network. Do this one first.

Everything below is grounded in `file:line` with the code quoted. Where a claim
was checked by running the software, it is marked **[measured]** and the
measurement is given. Where it could not be established it says **not
determined** rather than guessing.

---

## 0. FIRST: the tree moved. `/home/philpem/dev/D-Modem-fork` no longer exists

**Confidence: certain.** The brief names `/home/philpem/dev/D-Modem-fork`. That
directory was deleted on 2026-08-16 at 20:43–20:45, *after*
[`dmodem-plan.md`](dmodem-plan.md) was written (20:28). The fork now lives at:

```
/home/philpem/dev/sip-D-modem/d-modem/
```

Two commits in `/home/philpem/dev/sip-D-modem` did it:

- `087f354f` — *"Consolidate: import the D-Modem fork as d-modem/, with its
  history"*. Its message names the two trees explicitly: `~/dev/D-Modem-fork`
  was `cryan209/D-Modem`, pjproject-2.15.1, "the branch the bench actually
  runs".
- `2f1e9518` — *"Consolidate: remove the older D-Modem fork and repoint the
  harness"*, which deleted the root `d-modem.c`, `Makefile`, `COPYING` and
  `pjproject-2.11.1`.

So `dmodem-interop.md`'s and `dmodem-plan.md`'s references to `D-Modem-fork`
are still *correct about which fork*, only wrong about where it is.

### The trap: there are now two `slmodemd/` directories

| path | what it is |
|---|---|
| `/home/philpem/dev/sip-D-modem/d-modem/slmodemd/` | **the fork.** Use this. |
| `/home/philpem/dev/sip-D-modem/slmodemd/` | the *original* Smart Link tree + `dsplibs.o`, kept as the blob under reconstruction. **Not** the fork. |

`/home/philpem/dev/sip-D-modem/README.md` says so directly:

> `slmodemd/`     The original slmodemd tree and dsplibs.o, the blob under
> reconstruction.  Distinct from `d-modem/slmodemd/`, which is the fork's build
> that the harness actually runs.

**One-line test that you have the right one** — the socket protocol only exists
in the fork:

```sh
grep -c SIP_RATE /home/philpem/dev/sip-D-modem/d-modem/slmodemd/modem.h   # -> 1
grep -c SIP_RATE /home/philpem/dev/sip-D-modem/slmodemd/modem.h           # -> 0
```

### Which binaries exist, and which is which

```
d-modem/slmodemd/slmodemd                 ELF 32-bit i386   the fork's slmodemd
d-modem/d-modem                           ELF 64-bit x86-64 the fork's d-modem
d-modem/d-modem-jb, d-modem-noaudio       variants
claude_re/build/hybrid-fit/slmodemd-fit   ELF 32-bit i386   RECONSTRUCTED datapump
```

Both smoke-tested today: `slmodemd -v` prints
`SmartLink Soft Modem: version 2.9.11 Aug 10 2026 21:48:07`; `./d-modem` with no
arguments prints its usage line. **[measured]**

Note the mixed word size — slmodemd is 32-bit and d-modem is 64-bit — and it
does not matter: `struct socket_frame` is 324 bytes on both (§1).

**`chancall.sh:29` defaults to the reconstruction, not the fork:**

```sh
SL=${SLMODEMD:-/home/philpem/dev/sip-D-modem/claude_re/build/hybrid-fit/slmodemd-fit}
```

For a Conexant-vs-Smart-Link comparison you want the *fork's* build against the
real blob. Every recipe below sets `SLMODEMD=` explicitly for that reason.

**Read-only.** Nothing in `/home/philpem/dev/sip-D-modem` was modified in
producing this document. The verification runs did write to `/tmp` — see §11.

---

## 1. The wire format

**Confidence: certain** (source + strace + an independent second reader in
`chanshim.py`).

`d-modem/slmodemd/modem.h:102-104`:

```c
/* Clock and framesize for the PJSIP stack, 8khz, 20ms frames (G.711) */
#define SIP_RATE 8000
#define SIP_FRAMESIZE (SIP_RATE/(1000/20))
```

`d-modem/slmodemd/modem.h:122-147`:

```c
enum socket_frame_types {
	SOCKET_FRAME_AUDIO,        /* 0 */
	SOCKET_FRAME_VOLUME,       /* 1 */
	SOCKET_FRAME_SIP_INFO      /* 2 */
};

struct socket_frame_audio  { char buf[SIP_FRAMESIZE * 2]; };  /* 320 */
struct socket_frame_volume { int value; };                    /*   4 */
struct socket_frame_sip_info { char info[256]; };             /* 256 */

struct socket_frame {
	enum socket_frame_types type;
	union { ... } data;
};
```

- `sizeof(struct socket_frame) == 324`: 4-byte type + 320-byte union (the audio
  arm is the largest), alignment 4, no tail padding. Identical under `-m32` and
  `-m64`.
- The `type` field is a **native 4-byte little-endian int**. `chanshim.py:262`
  reads it as `struct.unpack_from("<i", raw, 0)`, and strace shows
  `"\0\0\0\0..."` / `"\1\0\0\0..."` / `"\2\0\0\0..."` on the wire. **[measured]**
- Audio payload: **160 samples, S16LE, 8000 Hz, 20 ms** — linear PCM, *not*
  companded. G.711 happens later, inside pjmedia.
- The SIP-info payload is a **NUL-terminated ASCII string** in a 256-byte field.
  The rest of the 324 bytes is zero.
- The `volume` value is `modem_volume`, set by `MDMCTL_SPEAKERVOL`
  (`modem_main.c:1046-1049`); d-modem maps 0..3 to a gain of `value/3.0` and
  only when built `WITH_AUDIO` (`d-modem.c:499-515`).

`chanshim.py:43-46` states the same, and adds the fd ordering warning:

> THE FRAME FORMAT is slmodemd's, not ours: `struct socket_frame` is a 4-byte
> type plus a 320-byte union, 324 bytes, at 8000 Hz.  The audio fd is
> **argv[-2]**, not argv[-1] — D-Modem-fork passes dial string, audio socket,
> then a call-info socket.

### slmodemd's *internal* rate is 9600 Hz, not 8000

`d-modem/slmodemd/modem.h:85-87`:

```c
#define MODEM_RATE   9600 /* 8000 */
#define MODEM_FRAG   (MODEM_RATE/200)
#define MODEM_FRAMESIZE	(MODEM_RATE/(1000/20)) //20ms      /* = 192 */
```

slmodemd resamples 8000↔9600 at the socket boundary
(`modem_main.c:860-861`, `RcFixed_Create(2)` for SIP→modem and `(3)` for
modem→SIP; applied at `:1105` and `:1171`). **This is entirely internal to
slmodemd.** The socket is always 8000 Hz / 160 samples. Our side never sees
9600.

Our own constants already match — `src/dmframe.h`:

```c
#define DMF_RATE_8K       8000
#define DMF_FRAME_8K      160            /* samples per audio frame = 20 ms */
#define DMF_FRAME_BYTES   324            /* 4-byte type + 320-byte union     */
#define DMF_TYPE_AUDIO    0u
#define DMF_TYPE_VOLUME   1u
#define DMF_TYPE_SIP_INFO 2u
```

---

## 2. Process topology, fds and argv

**Confidence: certain — verified by strace.**

### slmodemd is always the parent. There is no other arrangement.

`modem_main.c:1899` calls `socket_start(m)` unconditionally at the end of
`modem_main()`, before the run loop. `socket_start` creates both socketpairs and
forks (`modem_main.c:762-782`):

```c
	int sockets[2];
	int sip_sockets[2];

	//socket for call audio
	if (socketpair(AF_UNIX, SOCK_STREAM, 0, sockets) == -1) { ... }
	//socket for call info
	if (socketpair(AF_UNIX, SOCK_DGRAM, 0, sip_sockets) == -1) { ... }

	//fork
	pid = fork();
```

- **audio** = `AF_UNIX`, **`SOCK_STREAM`**
- **control** = `AF_UNIX`, **`SOCK_DGRAM`**

The child branch, `modem_main.c:783-819`:

```c
	if (pid == 0) { // child
		char str[16];
		snprintf(str,sizeof(str),"%d",sockets[0]);
		close(sockets[1]);
		char sipstr[16];
		snprintf(sipstr,sizeof(sipstr),"%d",sip_sockets[0]);
		close(sip_sockets[1]);
		char *child_argv[16];
		int ai = 0;
		child_argv[ai++] = (char *)modem_exec;
		if (modem_sip_server) { child_argv[ai++] = "--sip-server";   child_argv[ai++] = (char *)modem_sip_server; }
		if (modem_sip_user)   { child_argv[ai++] = "--sip-user";     child_argv[ai++] = (char *)modem_sip_user; }
		if (modem_sip_pass)   { child_argv[ai++] = "--sip-password"; child_argv[ai++] = (char *)modem_sip_pass; }
		child_argv[ai++] = m->dial_string;
		child_argv[ai++] = str;
		child_argv[ai++] = sipstr;
		child_argv[ai] = NULL;
		ret = execv(modem_exec, child_argv);
```

and the parent, `modem_main.c:820-830`:

```c
	} else {
		close(sockets[0]);
		close(sip_sockets[0]);
		dev->fd    = sockets[1];        /* audio,   parent end */
		dev->sipfd = sip_sockets[1];    /* control, parent end */
```

**Observed argv, verbatim from strace** (no `--sip-*` options given):

```
execve("/home/philpem/dev/sip-D-modem/d-modem/d-modem",
       ["/home/philpem/dev/sip-D-modem/d-modem/d-modem", "", "4", "6"], ...)
```

So with no SIP credentials the child's argv is exactly four entries:

| argv | value | meaning |
|---|---|---|
| `argv[0]` | the `-e` path | |
| `argv[1]` | `""` — **the empty string** | dial string, empty at start-up |
| `argv[2]` | `"4"` | **audio** fd, decimal, `SOCK_STREAM` |
| `argv[3]` | `"6"` | **control** fd, decimal, `SOCK_DGRAM` |

`m->dial_string` is `char dial_string[128]` (`modem.h:340`), a fixed array
inside `struct modem`, so it is never `NULL` — at `socket_start` time it is the
empty string. d-modem's own comment confirms the intent
(`d-modem.c:409-411`):

> slmodemd starts d-modem at init time with an empty dial string and sends the
> real number over the socket ("D" packet) afterwards, so argv never carries it.

**No fd is dup2'd. No fd is renumbered.** The child learns its fds by parsing
decimal strings out of argv. Observed numbering was audio 4 / control 6 in the
child and 5 / 7 in the parent, and it was reproducible across runs — but it is
an artefact of which fds happen to be free, so **read them from argv, never
hard-code them**.

d-modem parses them at `d-modem.c:826-833`:

```c
	if (argc - optind != 3) { fprintf(stderr, "Usage: ...\n"); return -1; }
	char *dialstr   = argv[optind];
	int audiosocket = atoi(argv[optind + 1]);
	sipsocket       = atoi(argv[optind + 2]);
```

Note `argc - optind != 3` — **exactly three** positional arguments are required.
An empty dial string still counts as one.

### Environment

- **Inherited wholesale.** `execv` is used, so the child gets the parent's
  `environ` unchanged. Everything d-modem reads from the environment
  (`DMODEM_SELFTEST_ID`, `DMODEM_SELFTEST_DIR`, `DMODEM_ALLOWED_DEST`,
  `DMODEM_JB_*`, `DMODEM_JBSTATS`, `SIP_SERVER`, `SIP_USER`, `SIP_PASSWORD`)
  can therefore be set on slmodemd's own command line.
- `d-modem.c:814-824` documents why: `--sip-password` puts the secret in `argv`
  where `ps` shows it, so `SIP_PASSWORD` is the safe route.
- Other inherited fds: the child inherits slmodemd's pty master and any debug
  log fd. It closes only its two socketpair peers. Harmless, but worth knowing
  if you ever `close`-loop.
- `stdout`/`stderr` are **not** redirected — the child writes to slmodemd's
  console. Its `printf`s are block-buffered when redirected to a file, and
  slmodemd kills it with `SIGTERM` (§4), so **the child's stdout is usually lost
  on exit**. Do not rely on it for diagnostics; use `stderr` or `setvbuf`.

---

## 3. The start-up frame exchange

**Confidence: certain — strace of an actual run.**

### What the parent writes, in order, before its run loop

`modem_main.c:831-855`:

```c
		socket_frame.type = SOCKET_FRAME_AUDIO;
		ret = write(dev->fd, &socket_frame, sizeof(socket_frame));      /* 1 */
		...
		dev->delay = MODEM_FRAMESIZE;
		socket_frame.type = SOCKET_FRAME_VOLUME;
		socket_frame.data.volume.value = modem_volume;
		ret = write(dev->fd, &socket_frame, sizeof(socket_frame));      /* 2 */
		...
		char write[256];
		snprintf(write,256,"MH%i",sip_modem_hookstate);
		return_data_to_child(m,write);                                  /* 3 */
```

Observed on the wire, in this exact order and within 100 µs of the fork:

```
write(5, "\0\0\0\0" + 320 zero bytes,          324) = 324   # SOCKET_FRAME_AUDIO
write(5, "\1\0\0\0" + 320 zero bytes,          324) = 324   # SOCKET_FRAME_VOLUME, value 0
write(7, "\2\0\0\0MH0" + zero padding,         324) = 324   # SOCKET_FRAME_SIP_INFO "MH0"
```

and the child reading them back:

```
read(6, "\2\0\0\0MH0"...,  324) = 324
read(4, "\0\0\0\0"...,     324) = 324
read(4, "\1\0\0\0"...,     324) = 324
```

**So: exactly two frames on the audio socket (one AUDIO, one VOLUME) and one
`MH0` on the control socket. Nothing else, and nothing until traffic starts.**

### Nothing blocks at start-up

All three writes go into empty socket buffers (`net.core.wmem_default` is
212992 here, ≈657 frames). The parent then enters `modem_run` and the child
enters its own loop. Neither side waits on the other to come up.

### What starts the traffic: one "kick" frame from the child

The parent will not write another audio frame until it has *read* one, and it
does not even `select()` on the audio fd until the datapump has started
(`modem_main.c:1516-1517`):

```c
		if(m->started)
			FD_SET(dev->fd,&rset);
```

The child supplies the first frame:

- **Real SIP mode**, `d-modem.c:726-729`, in `on_call_media_state`:
  ```c
	// Kick off audio for each newly active call.
	printf("Kicking off audio!\n");
	socket_frame.type = SOCKET_FRAME_AUDIO;
	write(port.sock, &socket_frame, sizeof(socket_frame));
  ```
- **Selftest mode**, `d-modem.c:157-169` `selftest_kick_parent_audio()`, called
  on `MA` (`:317`) and on receiving `"A"` from the peer (`:387`).

### Steady state is a strict one-frame token, both directions

From the same strace, over a 51 s call: child `read(audio)` 18436, child
`write(audio)` 18435, parent `write(audio)` 18436, parent `read(audio)` 18434.
**[measured]** Exactly one frame is in flight at a time in each direction.

`modem_main.c:1663-1666` is the whole of the parent's obligation:

```c
			modem_process(m,inbuf,outbuf,count);
			errno = 0;
			count = device_write(dev,outbuf,count);
```

**One frame in → one frame out. slmodemd never volunteers a frame.**

### One exception to 1:1 — `update_delay`

`modem_main.c:1680-1695`: when `m->update_delay > 0` the parent writes an
*additional* padded frame of silence in the same iteration. So do not assume a
frame you receive is a reply to the frame you just sent; drive off reads,
count nothing.

### Frames are 324-byte units, and short reads are fatal on their side

`modem_main.c:1091-1098`:

```c
			case SOCKET_FRAME_AUDIO:
				if (ret != sizeof(socket_frame)) {
					ERR("audio frame size doesn't match %d - %d\n", ret, sizeof(socket_frame));
					return 0;
				}
```

and a `0` return is treated as the child having died
(`modem_main.c:1633-1645`):

```c
			if(count <= 0) {
				if (errno == ECONNRESET) { DBG("lost connection to child socket process\n"); }
				else { ERR("dev read: %s\n",strerror(errno)); }
				// hack to force hangup
				modem_hangup(m);
				m->sample_timer_func(m);
```

**Rule for us: one `write()` per whole 324-byte frame, never a partial or a
coalesced pair.** In practice a single 324-byte write into an idle
`SOCK_STREAM` socketpair is read back whole, which is why this has never bitten
them — but it is not guaranteed by the socket type.

Conversely, *we* must tolerate short reads. `src/modemlink.c` already does, and
says why:

```c
/* Partial-frame accumulator: a stream socket may split a 324-byte frame, and
 * treating a short read as fatal (as d-modem's own get_frame does) is a bug we
 * should not copy. */
```

That is correct and should stay.

---

## 4. The control channel: complete vocabulary

**Confidence: certain for every message below** — each was read in the source
*and* observed on the wire in a live call, except `SH`, which is source-only
(**high** confidence).

The control socket is the `SOCK_DGRAM` socketpair. Every message is a full
324-byte `struct socket_frame` with `type = SOCKET_FRAME_SIP_INFO` (2) and a
NUL-terminated ASCII command in `data.sip.info[256]`. There is no other framing,
no length prefix and no reply/ack.

The parent's helper, `modem_main.c:870-883`:

```c
void return_data_to_child (struct modem *m,char buf[256])
{
		struct socket_frame sip_socket_frame = { 0 };
		sip_socket_frame.type = SOCKET_FRAME_SIP_INFO;
		snprintf(sip_socket_frame.data.sip.info,256,"%s",buf);
		ret = write(dev->sipfd, &sip_socket_frame, sizeof(sip_socket_frame));
```

### 4.1 Downward — slmodemd (parent) → d-modem (child)

| bytes in `info` | when | source | observed |
|---|---|---|---|
| `MH0` | at start-up, and on every hangup | `modem_main.c:854`, `:943` | yes, `"\2\0\0\0MH0"` |
| `MD<dialstring>` | on `ATD` | `modem_main.c:900-901` | yes, `"\2\0\0\0MD9201"` |
| `MA` | on `ATA`, **and** on `ATS0` auto-answer | `modem_main.c:912-913` | yes, `"\2\0\0\0MA"` |

`socket_dial()` in full, `modem_main.c:887-916`:

```c
	/* Auto-answer may start without ATA in m->at_cmd. */
	if (m->at_cmd[0] == '\0' && !sip_ringing) { return 0; }
	//AT Dial
	if (strncasecmp(m->at_cmd,"ATD",3)==0){
		sip_modem_hookstate = 1;
		snprintf(dialreturn,255,"MD%s",m->dial_string);
		return_data_to_child(m,dialreturn);
		return 0;
	}
	/* Explicit ATA and ATS0 auto-answer both need to accept the pending SIP call. */
	if (strncasecmp(m->at_cmd,"ATA",3)==0 || sip_ringing) {
		sip_ringing = 0;
		...
		snprintf(dialreturn,255,"MA");
		return_data_to_child(m,dialreturn);
	}
```

Hangup, `modem_main.c:937-946`:

```c
static int socket_hangup (struct modem *m)
{
	sip_modem_hookstate = 0;
	snprintf(buf, sizeof(buf), "MH%i", sip_modem_hookstate);
	return_data_to_child(m, buf);
```

**Correction to the earlier research: `MH1` is never sent.** `socket_dial` sets
`sip_modem_hookstate = 1` in memory (`:899`) but writes only `MD…`. The only two
`MH` writes in the tree are `MH0`. The child's handler acts *only* on a
transition to 0 (`d-modem.c:1134-1150`):

```c
					if (strncmp(packet,"H",1) == 0){
						packet++;
						int hs = atoi(packet);
						if (hs != sip_modem_hookstate) {
							if (!hs) { pjsua_call_hangup_all(); }
							sip_modem_hookstate = hs;
						}
					}
```

So "`MH<n>` downward" in `dmodem-interop.md` overstates it: the vocabulary is
`MH0` only. Treat `MH1` as unimplemented on both sides.

**The dial string has already had its `T`/`P` modifier stripped.**
`modem_at.c:156-186`: `ATDT9201` and `ATD9201` both yield `dial_string ==
"9201"`, hence `MD9201`. Anything after the modifier is passed through verbatim,
including `@host` forms.

### 4.2 Upward — d-modem (child) → slmodemd (parent)

| bytes in `info` | meaning | source | observed |
|---|---|---|---|
| `SR` | incoming call — ring the DTE | `d-modem.c:753` (SIP), `:379` (selftest) | yes |
| `SH` | call disconnected — hang up | `d-modem.c:624` (SIP), `:391` (selftest) | source only |
| `CALLING` | *informational; silently discarded* | `d-modem.c:1175-1177` | — |

The parent's parser is the only consumer, `modem_main.c:1550-1571`:

```c
				if (sret > 0){
					scount = read(dev->sipfd, &sip_socket_frame, sizeof(sip_socket_frame));
					char *packet;
					packet = sip_socket_frame.data.sip.info;
					if (strncmp(packet,"S",1) == 0){
						packet++;
						if (strncmp(packet,"R",1) == 0) sip_ringing = 1;
						if (strncmp(packet,"H",1) == 0) {
							DBG("SIP HANGUP received from child\n");
							sip_ringing = 0;
							sip_ring_last.tv_sec = 0;
							if (m->started) {
								modem_hangup(m);
								m->sample_timer_func(m);
								m->sample_timer = 0;
								m->sample_timer_func = NULL;
							}
						}
					}
				}
```

Three consequences, all load-bearing:

1. **Only a leading `S` is examined.** `CALLING` (written at `d-modem.c:1175`
   just before `pjsua_call_make_call`) starts with `C` and is dropped on the
   floor. Do not emit it and do not expect it. **Confidence: certain.**
2. The parser does **not** check `sip_socket_frame.type`. Any 324-byte datagram
   whose 5th byte onward begins `SR`/`SH` is acted on. Set `type = 2` anyway.
3. `SR` is level-triggered into `sip_ringing`, which is then *repeated* to the
   DTE by `sip_report_ring()` (`modem_main.c:259-274`) at most once per 2000 ms:
   ```c
	if (sip_ring_last.tv_sec == 0 || elapsed_ms >= 2000) {
		modem_ring_notify(m);
		sip_ring_last = now;
	}
   ```
   So **send `SR` once**; slmodemd generates the RING cadence itself. Note
   `modem_ring_notify` is a no-op unless the modem is idle (`modem.c:821-823`:
   `if (m->state != STATE_MODEM_IDLE) return;`).

### 4.3 EOF, hangup and teardown

| event | mechanism | file:line |
|---|---|---|
| child → parent, "call dropped" | `SH` on the control socket | `d-modem.c:620-630` |
| child → parent, "I have died" | **close the audio socket.** Parent's read returns 0 → forced `modem_hangup` | `modem_main.c:1633-1645` |
| parent → child, "hang up" | `MH0` | `modem_main.c:943` |
| parent → child, "terminate" | `kill(pid, SIGTERM)` | `modem_main.c:918-935` |

`socket_stop()` is only reached at the very end of `modem_main()`
(`modem_main.c:1927`), i.e. when slmodemd itself is exiting.

d-modem's `SIGTERM` handler, `d-modem.c:767-781`:

```c
		case SIGTERM:
			keep_running = 0;
			if (local_selftest_mode)
				return;                 /* selftest loop exits at next iteration */
			pjsua_call_hangup_all();
			exit(EXIT_SUCCESS);
```

**A defect to be aware of if you write the parent side (topology A):**
`dmodem_get_frame` does not detect EOF (`d-modem.c:482-497`):

```c
	while(1) {
		int len;
		if ((len=read(sm->sock, &socket_frame, sizeof(socket_frame))) != sizeof(socket_frame)) {
			printf("dmodem_get_frame: error reading frame\n");
		}
		switch(socket_frame.type) {
			case SOCKET_FRAME_AUDIO:
```

On EOF, `read` returns 0, the message is printed, and because the local
`socket_frame` was zero-initialised its `type` is 0 = `SOCKET_FRAME_AUDIO` — so
d-modem happily emits silence forever and never notices we are gone. **In
topology (A) you must `SIGTERM` the child; closing the socket is not enough.**
(The selftest loop *does* handle it correctly — `d-modem.c:286-287, 335-336`
`break` on `len <= 0`.)

### 4.4 A second, different vocabulary: the selftest peer link

Same letters, different channel — do not confuse them. In selftest mode
(§6) d-modem also speaks to the *other d-modem* over a UNIX datagram socket,
using the same 324-byte `SOCKET_FRAME_SIP_INFO` container but a different set of
strings:

| bytes | direction | meaning | file:line |
|---|---|---|---|
| `D<self_id>` | peer → peer | "I am calling you, and I am `<self_id>`" | sent `d-modem.c:310-311`, received `:369-379` |
| `A` | peer → peer | "answered" | sent `:314`, received `:380-387` |
| `H` | peer → peer | "hung up" | sent `:323`, `:398`; received `:388-392` |

Mapping between the two channels, from `run_local_selftest`:

```
  parent MD<id>  ->  set peer socket to <id>, send "D<self_id>" to peer   (:297-311)
  peer   D<id>   ->  send "SR" to parent                                  (:369-379)
  parent MA      ->  send "A" to peer, kick parent audio                  (:312-318)
  peer   A       ->  kick parent audio                                    (:380-387)
  parent MH0     ->  send "H" to peer                                     (:319-327)
  peer   H       ->  send "SH" to parent                                  (:388-392)
```

---

## 5. What `-e` does in this tree

**Confidence: certain.**

`-e` / `--exec` is the path to the program slmodemd forks and `execv`s as its
audio/SIP back end. `modem_cmdline.c:134`:

```c
	{'e',"exec","path to external application that transmits audio over the socket (required)",MANDATORY,STRING,""},
```

and `modem_cmdline.c:296-300`:

```c
	if(opt_list[OPT_EXEC].found) {
		modem_exec = opt_list[OPT_EXEC].arg_val;
	} else {
		usage(prog_name);          /* -> exit(1) */
	}
```

- **`-e` is mandatory.** slmodemd will not start without it.
- **slmodemd is always the parent, `-e`'s target always the child.** There is no
  flag, environment variable or code path that inverts this.
- The target may be **any executable**, including a shell script with a
  shebang — `chanshim.py` is one, and `d-modem.c:814-820` explicitly
  contemplates it ("slmodemd's `-e` target is a shell script").
- The path is passed straight to `execv`, so it must resolve from slmodemd's
  cwd. **Use an absolute path.**

**Yes — `-e` is exactly the right lever for (B),** and it is the *only* lever:
it is the sole point at which a third-party program can be substituted for
d-modem. `chanshim.py` is a working proof that a non-d-modem program can sit
there.

---

## 6. `DMODEM_SELFTEST_ID` — confirmed, and it works

**Confidence: certain — run end-to-end today, twice, with the fork's own
binaries.**

### What it is

`d-modem.c:834-856`, at the very top of `main()` after argv parsing:

```c
	{
		const char *selftest_id  = getenv(DMODEM_SELFTEST_ID_ENV);
		const char *selftest_dir = getenv(DMODEM_SELFTEST_DIR_ENV);
		...
		if (!selftest_dir || !selftest_dir[0])
			selftest_dir = DMODEM_SELFTEST_DIR_DEFAULT;   /* "/tmp" */
		...
		if (selftest_id && selftest_id[0]) {
			local_selftest_mode = 1;
			return run_local_selftest(dialstr, audiosocket, sipsocket,
						 selftest_id, selftest_dir);
		}
	}
```

`run_local_selftest` (`d-modem.c:212-403`) binds a `AF_UNIX`/`SOCK_DGRAM`
socket at `<dir>/dmodem-selftest-<sanitised id>.sock`
(`selftest_build_path`, `:127-140`) and relays 324-byte frames between the
inherited socketpairs and the peer's UNIX socket, translating call control per
§4.4. The peer's path is derived from the **dial string** in `MD<id>`, so
`ATD9001` reaches `/tmp/dmodem-selftest-9001.sock`.

`selftest_sanitize_id` (`:105-125`) maps any character that is not
`[A-Za-z0-9_-]` to `_`. Since `modem_at.c` already strips the `T`/`P` modifier,
`ATD9001` and `ATDT9001` both work; anything with punctuation will not match the
peer's bound name.

### What it means, and this is the strong claim

**`DMODEM_SELFTEST_ID` returns before any pjsua code runs.** The
`pjsua_create()` call is at `d-modem.c:879`; the selftest `return` is at `:853`.
Between them sit the two checks that make a credential-less run impossible
(`d-modem.c:858-877`):

```c
	if (sip_user && sip_domain) { ... direct_call = 0; }
	else { printf("No SIP credentials, continuing with direct SIP calls.\n"); }
	...
	if (strchr(dialstr, '@')) { direct_call = 1; }
	else if (direct_call == 1) {
		fprintf(stderr, "No SIP credentials and not a direct call: %s\n", dialstr);
		exit(EXIT_FAILURE);
	}
```

With no credentials and the empty dial string slmodemd passes at start-up,
`strchr("", '@')` is NULL and `direct_call` is 1, so a non-selftest d-modem
**exits immediately**. Selftest mode never reaches it.

Therefore: **`DMODEM_SELFTEST_ID` is not merely convenient for topology (A) —
it is the only way to run d-modem at all without a SIP account.**
**Confidence: certain.**

Two further consequences:

- **No network.** `pjsua_create`, the UDP transport and the account are never
  created. Nothing binds a port. Nothing can reach the PBX.
- **The destination allow-list does not apply.** `dmodem_dest_allowed`
  (`d-modem.c:415-440`) is called only from the pjsua dial path (`:1165`).
  In selftest mode any ID works. This is safe *because* there is no network, but
  it means the guard you may be relying on is not in this path.

### Verified end to end **[measured]**

Two `slmodemd` + `d-modem` pairs, IDs 9001/9002, `DMODEM_SELFTEST_DIR` pointed
at a scratch directory, `HOME` redirected, no network:

```
=== origin.dte ===        === answer.dte ===
ATZ                       ATZ
OK                        OK
AT+MS=34,1                AT+MS=34,1
OK                        ATS0=1
ATD9001                   OK
CONNECT 33600
                          RING
                          CONNECT 33600
```

Both sides trained to **V.34 33600**. `ATS0=1` auto-answer worked, which proves
the `SR` path end to end. The corresponding log lines:

```
origin  <161.294557> main: socket_dial: dialing 9001
answer  <162.297567> slamr8: modem_ring_notify...
answer  <162.297717> main: socket_dial: answering (auto)
```

**This is the ideal first milestone.** It gives a live Smart Link peer, a live
V.34 handshake, and a completely inert control plane — with no SIP account, no
PBX and no network.

### But: the selftest ring runs at **7.2× real time**

**[measured]** Over a 51.16 s wall-clock call, the child relayed **18436**
frames to its peer (`sendto` count). 18436 × 20 ms = 368.7 s of audio in 51.16 s
of wall clock — **7.21× real time**, and that was *with strace attached*.
Unattached it will be faster.

This is not a bug; it follows from the design. slmodemd has **no clock at all**:
its timers are driven by the sample count, `modem.c:689-693`:

```c
	m->count+=count;
	if( m->sample_timer && m->count >= m->sample_timer ) {
```

`chancall.sh:16-19` says the same about the equivalent chanshim topology:

> IT DOES NOT NEED A QUIET MACHINE.  Both ends are self-paced over blocking
> sockets, so the run cannot be perturbed by load — unlike a bench call, where
> slmodemd works to a clock.

The important corollary for us is in §9.

---

## 7. Topology (B) — hsfuser replaces d-modem  *(do this first)*

```
  +--------------------+                              +----------------------+
  | slmodemd (fork)    |  socketpair SOCK_STREAM      | hsfuser              |
  | Smart Link datapump|<---------------------------->| Conexant HSF datapump|
  | 9600 Hz internally |   324-byte socket_frame      | 16 kHz internally    |
  |                    |   160 smp S16LE @ 8 kHz      |                      |
  |                    |                              |                      |
  |  /tmp/ttySL<n> ────┼── AT / data                  |  our PTY ── AT / data|
  |                    |  socketpair SOCK_DGRAM       |                      |
  |               sipfd|<---------------------------->|                      |
  +--------------------+   MD/MA/MH0 down, SR/SH up   +----------------------+
        (parent)                                            (child, -e)
```

**hsfuser is the child.** slmodemd forks and execs it, exactly as it does
`chanshim.py`. This needs no SIP, no network, no PBX and no d-modem binary.

### The argv problem, and the wrapper that solves it

slmodemd will invoke our program as:

```
<our program>  ""  <audio_fd>  <sip_fd>
```

Our `modem` mode expects (`src/main.c`):

```
hsfuser modem <audio_fd> <ctl_fd> <role> [dmframe]
```

These do not line up, and hsfuser's argv parsing is being edited by another
worker, so **use a one-line wrapper** rather than depending on either shape:

```sh
#!/bin/sh
# $1 = dial string (ignored), $2 = audio fd, $3 = sip fd
exec /home/philpem/dev/softmodems/conexant/hsfuser/build/hsfuser \
     modem "$2" "$3" "${HSF_ROLE:-answer}" dmframe
```

`exec` matters: slmodemd `kill`s the pid it forked, so the wrapper must not
remain as an intermediate process.

This mirrors what `chanshim.py:228` does — `fd = int(sys.argv[-2])` — and its
docstring warns that the audio fd is `argv[-2]`, "**not argv[-1]**", a fact that
"cost bench calls to learn".

### The control fd needs adapting — ours is not their format

**This is the one place the wrapper is not enough.** hsfuser's `ctl_fd` today
speaks our own newline-terminated ASCII (`src/link.h`: `LINK_MSG_OFFHOOK`,
`LINK_MSG_ONHOOK`, `LINK_MSG_RING`, sent by `link_send_ctl`, read by
`link_poll_ctl`). slmodemd expects a 324-byte `socket_frame` datagram.

What happens if you wire them together unadapted: `modemlink_service()` writes
`"OFFHOOK\n"` — 8 bytes — as one datagram. slmodemd reads it at
`modem_main.c:1551` asking for 324 and gets 8; the datagram is consumed, only
the first 8 bytes of its `sip_socket_frame` are overwritten, and `info` (offset
4) does not begin with `S`, so it is discarded. **Noisy but harmless.** In the
other direction, `MD…`/`MA`/`MH0` arrive as 324-byte datagrams and
`link_poll_ctl` will see 324 bytes of mostly-NUL, which is not a line.

So for a first bring-up you may simply **leave the control fd unused on our
side** and drive both DTEs by hand (see "Minimal variant" below). To use it
properly, hsfuser's control path needs a socket_frame codec: 4-byte LE type = 2,
ASCII command at offset 4, always 324 bytes, one `write`/`read` per message.

### What hsfuser must do, in order

1. **Consume the two priming frames** on the audio fd: one `type=0` AUDIO and
   one `type=1` VOLUME. Discard both. (`chanshim.py:262-264` simply skips any
   non-audio type and reads on; that is the correct behaviour.)
2. **Consume `MH0`** on the control fd. It is informational at start-up.
3. **Send one AUDIO frame** to start the ping-pong. From then on, reply
   one-for-one to every AUDIO frame received. Do *not* free-run: see §9.
4. Optional call control:
   - to make slmodemd's DTE print `RING`: send one `SR`;
   - to make it hang up: send `SH`;
   - `MD<num>` tells us its DTE dialled; `MA` tells us it answered; `MH0` tells
     us it went on-hook.
5. On exit, closing the audio fd is a clean hangup for slmodemd
   (`modem_main.c:1633-1645`).

### Minimal variant: no control channel at all

`chanshim.py` never touches the sip fd, and `chancall.sh` still gets two modems
to `CONNECT 33600`, because **slmodemd starts its own datapump on `ATD`/`ATA`
locally**, independent of anything the child says. If you drive slmodemd's PTY
by hand you can ignore the control socket entirely for the first bring-up.

`chancall.sh:77-84` records the constraint that follows:

> THE ANSWERING SIDE TAKES `ATA`, NOT `ATS0=1`.  Auto-answer is gated on
> `sip_ringing` in modem_main.c, and `sip_ringing` is set by exactly one thing:
> an `SR` message arriving on the SIP socket from the `-e` child.

So: **`ATA` if hsfuser sends no `SR`; `ATS0=1` only once it does.**

`-r` (the software ring detector) is **not** needed and should not be used: it
defaults off (`modem_cmdline.c:79`) and the `SR` path calls `modem_ring_notify`
directly, bypassing it.

---

## 8. Topology (A) — hsfuser replaces slmodemd

```
  +----------------------+                            +--------------------+
  | hsfuser              |  socketpair SOCK_STREAM    | d-modem            |
  | Conexant HSF datapump|<-------------------------->| pjsua / SIP  OR    |
  | must fork the child  |   324-byte socket_frame    | selftest relay     |
  |                      |  socketpair SOCK_DGRAM     |                    |
  |                      |<-------------------------->|                    |
  +----------------------+  MD/MA/MH0 down, SR/SH up  +--------------------+
        (parent)                                            (child)
```

**hsfuser must be the parent.** d-modem gets its fds from argv and cannot
connect to anything (`d-modem.c:1027`: `port.sock = audiosocket; // inherited
from parent`). There is no listening-socket mode.

### Exactly what hsfuser must do, reproducing `socket_start`

```c
int a[2], c[2];
socketpair(AF_UNIX, SOCK_STREAM, 0, a);   /* audio   */
socketpair(AF_UNIX, SOCK_DGRAM,  0, c);   /* control */

pid_t pid = fork();
if (pid == 0) {
    char afd[16], cfd[16];
    close(a[1]); close(c[1]);
    snprintf(afd, sizeof afd, "%d", a[0]);
    snprintf(cfd, sizeof cfd, "%d", c[0]);
    /* argv MUST be exactly: prog, dialstr, audio_fd, sip_fd
       (plus optional --sip-server/--sip-user/--sip-password BEFORE them) */
    execl("/home/philpem/dev/sip-D-modem/d-modem/d-modem",
          "/home/philpem/dev/sip-D-modem/d-modem/d-modem",
          "",            /* dial string: empty, as slmodemd does */
          afd, cfd, (char *)NULL);
    _exit(127);
}
close(a[0]); close(c[0]);
/* a[1] = audio, c[1] = control */
```

Then, in this order (matching §3 exactly):

1. `write(a[1], {type=0, 320 zero bytes}, 324)`
2. `write(a[1], {type=1, .volume.value=0}, 324)`
3. `write(c[1], {type=2, .sip.info="MH0"}, 324)`

Then **wait for the child's kick frame** before expecting anything. Then:

- to originate: `write(c[1], {type=2, "MD<number>"}, 324)`
- on `SR` from the child, to answer: `write(c[1], {type=2, "MA"}, 324)`
- to hang up: `write(c[1], {type=2, "MH0"}, 324)`
- to terminate: `kill(pid, SIGTERM)` — **required**, because d-modem never
  notices EOF on the audio socket (§4.3).

### (A) without SIP: pair d-modem's selftest against us

Set `DMODEM_SELFTEST_ID` in the child's environment (inherited, so
`setenv` before `fork` is enough) and it becomes a pure relay to another
selftest instance over `/tmp/dmodem-selftest-<id>.sock`. Our peer is then a
second `slmodemd + d-modem` pair.

**Without `DMODEM_SELFTEST_ID` and without SIP credentials, d-modem exits
immediately** — see §6. So for a local (A) bring-up, selftest mode is mandatory,
not optional.

### (A) with real SIP

Give the child credentials, either as options placed *before* the three
positional arguments —

```
d-modem --sip-server HOST --sip-user USER --sip-password PASS "" <afd> <cfd>
```

— or, preferably, via the inherited environment: `SIP_SERVER`, `SIP_USER`,
`SIP_PASSWORD` (`d-modem.c:822-824`), which keeps the secret out of `ps`.

Then: `MD<extension>` originates. **The destination allow-list applies**
(`d-modem.c:415-440`), default `DMODEM_DEFAULT_ALLOWED_DEST = "1901"`, override
with `DMODEM_ALLOWED_DEST="1901,1902"`. The PBX reaches the PSTN; the repository
README states the allowed destinations are 1901, 1902, 1903 and 4242 and nothing
else. **Do not do (A)-over-SIP before (A)-over-selftest works.**

Timing caveat for (A)-over-SIP: see §9.3. It is the one case where "we are the
clock" does not hold.

---

## 9. Timing and blocking

### 9.1 The peer has no clock, and cannot time us out

**Confidence: certain.**

slmodemd's notion of elapsed time is the sample count, `modem.c:689`:

```c
	m->count+=count;
```

Its select loop, `modem_main.c:1506-1546`, has a 1 s audio timeout and a 2 ms
control timeout, and a timeout is simply `continue` (`:1593-1595`):

```c
                tmo.tv_sec = 1;  tmo.tv_usec= 0;
                stmo.tv_sec = 0; stmo.tv_usec = 2000;
	...
                ret = select(max_fd + 1,&rset,NULL,&eset,&tmo);
                sret = select(sip_max_fd + 1,&srset,NULL,&seset,&stmo);
	...
		if ( ret == 0 ){ continue; }
```

**If we stall, slmodemd's clock stalls with us.** It does not time out, does not
retrain and does not hang up. It resumes exactly where it left off. This is what
makes "we are the clock" work.

**If we die (EOF or `ECONNRESET`), slmodemd force-hangs-up** within one loop
iteration (`modem_main.c:1633-1645`).

**If we run too fast**, the `SOCK_STREAM` socketpair buffer (212992 bytes here,
≈657 frames) absorbs the excess and then our blocking `write` stalls — which for
a real-time engine is itself a fault. Keep a bounded credit: **never have more
than one or two frames outstanding**, matching the observed 1:1 token (§3).

### 9.2 Control-channel latency is up to ~1 second when idle

**[measured]** The two `select()`s are sequential, so the control socket is
polled at most once per outer iteration, and when the datapump has not started
that iteration is a full second. Observed on the answering side:

```
21:47:56.264122  child  write(6, "\2\0\0\0SR"...)     # SR sent
21:47:57.256618  parent read(7, "\2\0\0\0SR"...)      # SR seen, 0.99 s later
21:47:57.257473  parent write(7, "\2\0\0\0MA"...)     # MA
```

Once audio is flowing, the audio select returns every 20 ms and control latency
drops to ≤2 ms. **Budget one second for any control message sent while the far
side is idle** — in particular for `SR`. Do not interpret it as a lost message
and resend; `sip_ringing` is level-triggered and a second `SR` is harmless but
pointless.

### 9.3 "We are the clock" — compatible with two of the three cases

| case | who clocks | compatible with hsfuser pacing? |
|---|---|---|
| **(B)** hsfuser ← socketpair → slmodemd | **us** | **Yes, cleanly.** slmodemd is purely reactive; the loop is a one-frame token, so the slowest participant sets the rate. Our 20 ms cadence clamps the whole thing to 1×. |
| **(A) + `DMODEM_SELFTEST_ID`** | **us** | **Yes.** pjsua is never initialised; `run_local_selftest` is a `select`-driven relay with no timer. Token-limited exactly as (B). Measured today at 7.21× when *nobody* paces (§6) — insert one real-time participant and the ring runs at 1×. |
| **(A) + real SIP** | **pjmedia** | **No — two masters.** |

For the third case, `dmodem_get_frame` does a **blocking** read on the audio
socket from pjmedia's conference-bridge thread (`d-modem.c:482-487`), and the
bridge is a hard 20 ms clock driven by the RTP stream. `chanshim.py:279-285`
states the consequence:

> `dmodem_get_frame` does a BLOCKING read on this socket from the
> conference-bridge thread, so whatever distribution appears here is exactly
> what the real jitter buffer sees as consumer burstiness.  A tight 20 ms means
> the buffer can be shallow; a heavy tail means it cannot.

So in (A)-over-SIP we must **rate-match, not master**: if we are slower than
20 ms/frame the bridge stalls and RTP transmission gaps; if faster, frames queue
in the socket buffer and add unbounded latency. This is exactly the open
question `dmodem-plan.md:72-74` flags — whether our engine tolerates being
clocked by frame *arrival*. **Not determined; it must be an experiment, and it
is not on the critical path for either first milestone.**

### 9.4 Other blocking notes

- slmodemd's writes to the audio socket are blocking. Ours should be too, but
  with the credit bound above.
- `need_realtime` defaults to 1 (`modem_cmdline.c:77`) — slmodemd attempts
  `mlockall` + `SCHED_FIFO`. As non-root both fail with an `error:` line on
  stderr and it continues (`modem_main.c:1826-1836`); the privilege-drop block
  is guarded by `if (getuid() == 0)` and is skipped. `-n` suppresses the
  attempt. Cosmetic either way.
- `SLMODEMD_IODELAY` (`modem_main.c:1027-1044`, default **240**, valid 0..240)
  sets the datapump's pipeline latency and echo-canceller reach. The comment
  records that **V.34 cannot connect below 86**. Leave it alone unless
  comparing.

---

## 10. Copy-paste recipes

Common preamble:

```sh
DM=/home/philpem/dev/sip-D-modem/d-modem
BENCH=/home/philpem/dev/sip-D-modem/testbench
HSF=/home/philpem/dev/softmodems/conexant/hsfuser
SLMODEMD=$DM/slmodemd/slmodemd      # the FORK's build, not claude_re's
```

### 10.0 Milestone 0 — the fork's own selftest, no hsfuser, no network

Proves your binaries work and gives you a known-good reference trace. **Verified
working today.** **[measured]**

```sh
W=$(mktemp -d /tmp/dmst.XXXXXX)
cd /home/philpem/dev/sip-D-modem/d-modem
export HOME=$W && mkdir -p "$W/.config/slmodem"     # keep ~/.config clean

DMODEM_SELFTEST_ID=9001 DMODEM_SELFTEST_DIR=$W setsid timeout 75 \
  ./slmodemd/slmodemd -d9 -n -e "$PWD/d-modem" /dev/slamr8 > "$W/answer.log" 2>&1 &
sleep 2
DMODEM_SELFTEST_ID=9002 DMODEM_SELFTEST_DIR=$W setsid timeout 75 \
  ./slmodemd/slmodemd -d9 -n -e "$PWD/d-modem" /dev/slamr9 > "$W/origin.log" 2>&1 &
sleep 2

PTY_A=$(grep -aoE '/dev/pts/[0-9]+' "$W/answer.log" | head -1)   # id 9001
PTY_B=$(grep -aoE '/dev/pts/[0-9]+' "$W/origin.log" | head -1)   # id 9002
echo "answer $PTY_A   origin $PTY_B"

DTE_ECHO=1 DTE_CMDS='ATZ;AT+MS=34,1;ATS0=1'  timeout 60 \
  python3 "$BENCH/replaydte.py" "$PTY_A" 45 > "$W/answer.dte" 2>&1 &
sleep 1
DTE_ECHO=1 DTE_CMDS='ATZ;AT+MS=34,1;ATD9001' timeout 60 \
  python3 "$BENCH/replaydte.py" "$PTY_B" 45 > "$W/origin.dte" 2>&1 &
wait
cat "$W/origin.dte" "$W/answer.dte"
```

Expected — and this is the actual output obtained:

```
ATZ / OK / AT+MS=34,1 / OK / ATD9001 / CONNECT 33600
ATZ / OK / AT+MS=34,1 / OK / ATS0=1 / OK / RING / CONNECT 33600
```

Notes:
- The PTY name is in the log, **not** at `/tmp/ttySL<n>`: the symlink index is
  bumped when the name is taken (`modem_main.c:1392-1415`), so the run above got
  `/tmp/ttySL55`. Always scrape `/dev/pts/N` from the log.
- `ATD9001`, not `ATDT9001` — either works (the modifier is stripped,
  `modem_at.c:160-171`) but the ID must sanitise to the peer's bound name.
- `-d9` gives the debug lines quoted throughout this document; drop it for
  speed.

### 10.1 Milestone 1 — reference for topology (B): two slmodemds, no hsfuser

`chanshim.py` occupies exactly the slot hsfuser will occupy in (B). Run it once
to see the shape working, and to have a baseline for the comparison:

```sh
SLMODEMD=$DM/slmodemd/slmodemd "$BENCH/chancall.sh" refbaseline 60
```

`chancall.sh` prints `CONNECT <rate>` for both sides and leaves logs in
`$BENCH/captures/refbaseline.{answer,origin}.{log,dte}`.

### 10.2 Topology (B) — hsfuser in d-modem's place

Wrapper (put it wherever you like *outside* both repos; it is the only new file
this needs):

```sh
cat > /tmp/hsf-shim.sh <<'EOF'
#!/bin/sh
# slmodemd calls us as: <prog> <dialstring> <audio_fd> <sip_fd>
exec /home/philpem/dev/softmodems/conexant/hsfuser/build/hsfuser \
     modem "$2" "$3" "${HSF_ROLE:-answer}" dmframe
EOF
chmod +x /tmp/hsf-shim.sh
```

Run:

```sh
W=$(mktemp -d /tmp/hsfb.XXXXXX); export HOME=$W; mkdir -p "$W/.config/slmodem"
HSF_ROLE=answer setsid timeout 120 \
  "$SLMODEMD" -d9 -n -e /tmp/hsf-shim.sh /dev/slamr8 > "$W/sl.log" 2>&1 &
sleep 3
PTY=$(grep -aoE '/dev/pts/[0-9]+' "$W/sl.log" | head -1)
echo "slmodemd DTE on $PTY;  hsfuser DTE on the pty it prints in $W/sl.log"

# Drive the Smart Link side. ATA, not ATS0=1, until hsfuser sends SR.
DTE_ECHO=1 DTE_CMDS='ATZ;AT+MS=34,1;ATA' timeout 90 \
  python3 "$BENCH/replaydte.py" "$PTY" 60 > "$W/sl.dte" 2>&1 &
# ... and originate from the hsfuser side on its own pty.
wait; cat "$W/sl.dte"
```

What to check, in order:

1. `$W/sl.log` contains `main: socket_start...`, `main: socket <n>`,
   `main: sip socket <n>` — the fork happened and our shim was exec'd.
2. hsfuser reports frames in/out climbing (`modemlink_frames_in/out`). If
   `frames_in` is 2 and then stops, we consumed the priming pair and never sent
   the kick — see §7 step 3.
3. `CONNECT` on the `.dte`.

Failure triage:

| symptom | cause |
|---|---|
| slmodemd prints usage and exits | `-e` missing, or its path is not executable / has no shebang |
| `audio frame size doesn't match` in `sl.log` | we wrote a partial or coalesced frame — §3 |
| `dev read: ...` then `keep_running modem_hangup` | we closed the audio fd or exited |
| slmodemd silent, no frames | we never sent the kick frame; or its `m->started` is still 0 (no `ATD`/`ATA` yet) |
| `ATS0=1` waits forever | we are not sending `SR` — use `ATA`, or send `SR` (§7) |
| stray short datagrams on the control fd | hsfuser is still emitting `OFFHOOK`/`ONHOOK` text; harmless, but see §7 |

### 10.3 Topology (A) — hsfuser drives d-modem, no SIP

Requires the fork/exec described in §8 plus `DMODEM_SELFTEST_ID` in the child's
environment. Once hsfuser can do that:

```sh
# hsfuser instance 1 (originator), forks d-modem with selftest id 8001
DMODEM_SELFTEST_ID=8001 DMODEM_SELFTEST_DIR=/tmp \
  ./build/hsfuser <however A is invoked>       # <- hsfuser CLI not yet written

# peer: the fork's own stack, selftest id 8002
DMODEM_SELFTEST_ID=8002 DMODEM_SELFTEST_DIR=/tmp \
  "$SLMODEMD" -d9 -n -e "$DM/d-modem" /dev/slamr9
```

hsfuser sends `MD8002` to originate; the peer's DTE sees `RING` and answers with
`ATA`. **The hsfuser side of this does not exist yet**, so the invocation is
marked *not determined* deliberately — everything the child needs is in §8, but
the parent-side command line is for whoever writes it.

### 10.4 Cleanup, always

```sh
pgrep -x slmodemd | while read p; do kill -TERM "$p"; done
rm -f /tmp/dmodem-selftest-*.sock
```

Do **not** use `pkill -f slmodemd` — the pattern matches the shell running it
and kills your own session. (It did, twice, while this was being written.)

---

## 11. Side effects to know about

- **slmodemd clobbers four files in `/tmp` on every call.** `rx_dump_open()`
  (`modem_main.c:180-214`, called from `socket_dial`) creates
  `/tmp/modem_rx.raw`, `/tmp/modem_rx_8k.raw`, `/tmp/modem_tx.raw` and
  `/tmp/modem_tx_8k.raw` with `O_TRUNC`. **Two concurrent slmodemds fight over
  them.** If both ends' audio matters, capture elsewhere.
- `/tmp/ttySL<n>` symlinks are created and reaped by a helper process
  (`modem_main.c:1251-1296`), which waits for its parent to die.
- `~/.config/slmodem/data.<dev>` is written at exit
  (`modem_main.c:1810-1824, 1910`). Redirect `HOME` for throwaway runs.
- The device argument's **last character** picks the number:
  `socket_device_setup` (`modem_main.c:1226-1232`) does
  `dev->num = atoi(&dev_name[strlen(dev_name)-1])`. `/dev/slamr8` → 8. Nothing
  opens the device; the name is only a label.

---

## 12. Confidence summary, and what is not determined

| item | claim | confidence |
|---|---|---|
| §0 | fork is at `sip-D-modem/d-modem/`, `D-Modem-fork` is gone | **certain** (commits `087f354f`, `2f1e9518`) |
| §1 | 324-byte frame, 4-byte LE type, 160 smp S16LE @ 8 kHz, linear | **certain** (source + strace + chanshim) |
| §1 | slmodemd's internal 9600 Hz never reaches the socket | **certain** |
| §2 | slmodemd forks; argv is `prog "" <afd> <cfd>`; fds via argv, no dup2 | **certain** (strace) |
| §3 | priming = 1 AUDIO + 1 VOLUME on audio, `MH0` on control; then a child kick; then strict 1:1 | **certain** (strace, 18436 frames) |
| §4 | down: `MH0`, `MD<n>`, `MA`. up: `SR`, `SH` (+ ignored `CALLING`) | **certain** for all but `SH`, which is **high** (source only) |
| §4 | `MH1` is never sent — correction to earlier research | **certain** |
| §5 | `-e` is mandatory; slmodemd is always parent; right lever for (B) | **certain** |
| §6 | `DMODEM_SELFTEST_ID` works, no SIP/network; is the *only* credential-less route for (A) | **certain** (run end to end) |
| §6/9 | selftest ring free-runs — measured 7.21× real time | **certain** (measured) |
| §9 | we can be the clock in (B) and in (A)+selftest | **high** — follows necessarily from the token discipline, but not yet demonstrated *with hsfuser in the ring* |
| §9 | (A)+real SIP is two masters and needs rate-matching | **high** (source + chanshim's own comment) |

**Not determined:**

1. Whether our engine tolerates being clocked by frame *arrival* rather than by
   its own timer — needed only for (A)-over-SIP. `dmodem-plan.md:72-74` already
   flags it; nothing found here settles it.
2. The exact hsfuser command line for topology (A). The parent side does not
   exist yet; §8 gives everything the child requires.
3. Whether short reads on the 324-byte audio stream ever actually occur between
   these two processes. They are possible in principle on `SOCK_STREAM`; none
   were observed in 18436 frames.
4. Whether `d-modem-jb` / `d-modem-noaudio` differ from `d-modem` in any way
   that matters at the socket. Not examined.
5. Behaviour of a *second* call in one slmodemd lifetime. `d-modem/README.md`
   lists "might not make another call after it has made one" as a known issue,
   and `socket_start` runs once only.

---

## 13. Cross-references

- `d-modem/slmodemd/modem_main.c` — the whole parent side: `socket_start`
  (`:753`), `return_data_to_child` (`:870`), `socket_dial` (`:887`),
  `socket_hangup` (`:937`), `mdm_device_read` (`:1075`), `mdm_device_write`
  (`:1156`), `modem_run` (`:1478`), `modem_main` (`:1763`).
- `d-modem/d-modem.c` — the child: `run_local_selftest` (`:212`),
  `dmodem_dest_allowed` (`:417`), `dmodem_put_frame` (`:451`),
  `dmodem_get_frame` (`:471`), `on_call_media_state` (`:647`),
  `on_incoming_call` (`:733`), `main` (`:784`).
- `d-modem/slmodemd/modem.h:85-87, 102-104, 122-147` — the constants and the
  frame.
- `d-modem/slmodemd/modem_cmdline.c:134, 296-300` — `-e`.
- `d-modem/README.md:77-99` — upstream's own description of the selftest mode.
- `testbench/chanshim.py` — a complete, working, third-party implementation of
  topology (B)'s child. Read it before writing ours.
- `testbench/chancall.sh` — the two-slmodemd harness and the `ATA`-not-`ATS0=1`
  rule.
- `testbench/replaydte.py` — drives a PTY; `DTE_CMDS` is `;`-separated,
  `DTE_ECHO=1` copies the modem's replies to stdout (which is where
  `CONNECT <rate>` appears at all).
