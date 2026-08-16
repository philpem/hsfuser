# Ring detection

How an incoming call is signalled to the driver, and the timing contract a
synthetic backend has to satisfy. This was the last blocker before CONNECT and
took three wrong readings to get right, so the reasoning is recorded in full.

---

## 1. The path

Ring does **not** arrive by polling the DAA. `HW_GetDAARelay` (vtable slot 15)
ignores its argument, reads no hardware, and is never called by any object in
the set. Ring arrives through the **status callback** that `HW_Init` was given
as argument 4:

```
hwloop_send_ring
  -> status(ctx, 0x3FD, quantum, 0)
  -> HWEventDetected                     (mod_dev_mgr 0x4ec)
  -> RingDetRingDetected                 (mod_dev_mgr 0x70cc)
  -> CRingDetector::RingDetected         (mod_dev_mgr 0x6c30)
  -> SM_LOOK4RINGON                      (mod_dev_mgr 0x6c70)
```

### `HWEventDetected`

```asm
mov  0xc(%ebp),%ebx        ; status
cmp  $0x3fd,%ebx           ; RING?
jne  done
mov  0x8(%ebp),%eax        ; ctx
mov  0x34c(%eax),%edx      ; ctx->[0x34c] = the CRingDetector
test %edx,%edx
je   done                  ; NULL -> ring dropped SILENTLY
mov  0x10(%ebp),%eax       ; our 3rd callback arg
push %eax ; push $0x0 ; push %edx
call RingDetRingDetected
```

Two things follow:

- `CommonStatus 0x3FD` is RING. (`0x3FE` is also raised somewhere but the engine
  ignores it — not determined.)
- **The ring is discarded without trace if `ctx->[0x34c]` is NULL.** That field
  is populated by `DevMgr_SetRingDetect` (0x1174), which calls `RingDetCreate`
  and stores the result. Verified non-NULL at runtime before chasing further.

### State machine

`CRingDetector::RingDetected` dispatches through a GCC 2.x pointer-to-member
held in the object:

| offset | field |
|---|---|
| `+0xb8` | delta (`short`) |
| `+0xba` | index (`short`), `-1` = non-virtual |
| `+0xbc` | pfn |

Three states exist: `SM_IDLE`, `SM_LOOK4RINGON`, `SM_LOOK4RINGOFF`. Reading
`+0xbc` at runtime and resolving it against the linked binary's symbols confirms
the detector really is sitting in `SM_LOOK4RINGON` while ringing.

---

## 2. The accept condition

From `SM_LOOK4RINGON` (mod_dev_mgr 0x6c70 onwards):

```asm
call *0x18(gpRTMgrIf)         ; now = RTMgr_Monitor(inst, 0, &now)
cmpl $0x0,0xc4(%ebx)          ; if acc == 0
jne  .have_start
  mov now,0xc0(%ebx)          ;   start = now
.have_start:
mov  0xc0(%ebx),%edx          ; start
cmp  now,%edx
jbe  .ok
  mov now,0xc0(%ebx)          ; wrap guard: start = now
  movl $0x0,0xc4(%ebx)        ;             acc   = 0
.ok:
mov  %eax,%ecx ; sub %edx,%ecx   ; elapsed = now - start
mov  0x10(%ebp),%eax             ; arg3
add  %eax,0xc4(%ebx)             ; acc += arg3        <-- ACCUMULATOR
cmp  0xc8(%ebx),%ecx
jb   .stay                       ; elapsed <  minDur  -> stay
imul 0xd4(%ebx),%eax
cmp  %eax,%ecx
jbe  .reject                     ; elapsed <= acc*loRatio -> reject
imul 0xd0(%ebx),%edx
cmp  %edx,%ecx
jae  .reject                     ; elapsed >= acc*hiRatio -> reject
; accept:
movl $0x0,0xc4(%ebx)             ; acc = 0
movl $0x1,0xb4(%ebx)             ; ring counted
state := SM_LOOK4RINGOFF
```

Field values, read at runtime:

| offset | name | value |
|---|---|---|
| `+0xc0` | start timestamp | latched when `acc == 0` |
| `+0xc4` | accumulator | `+= arg3` per notification |
| `+0xc8` | `minDur` | **66** |
| `+0xd0` | `hiRatio` | **66** |
| `+0xd4` | `loRatio` | **14** |

So a ring is accepted when

```
elapsed >= 66   AND   acc*14 < elapsed < acc*66
```

---

## 3. The units — this is the whole puzzle

`SM_LOOK4RINGON` gets time from `RTMgr_Monitor(inst, code=0, &out)`, slot 6
(`+0x18`) of `RTMgr_FunctionTable` (`mod_octopus` `.data+0xaa0`). That function
is trivial:

```asm
if (!inst)      return 3;
if (!*inst)     return 5;
if (code != 0)  return 2;
*out = OSGetSystemTime();
return 0;
```

and `OSGetSystemTime` (`mod_octopus` 0x59c8) is `do_gettimeofday()` reduced to

```
tv_sec*1000 + tv_usec/1000
```

— i.e. **milliseconds**.

Therefore `acc*14 < elapsed_ms < acc*66` means **between 14 and 66 milliseconds
per accumulated unit**, which is a rate of **~15 Hz to ~71 Hz**. That is exactly
the plausible ring-voltage frequency band; `lin_hsf.inf`'s France profile uses
50 Hz (20 ms).

**`arg3` is one ring cycle.** The detector is checking that the number of ring
cycles reported is consistent with the elapsed wall-clock time — i.e. that what
it is being told about really looks like ring voltage.

---

## 4. What a backend must do

Raise the status callback **once per ring cycle**, at a rate inside the
15–71 Hz window, with `arg3 = 1`:

```c
h->status(h->ctx, 0x3FD, 1, 0);   /* one ring cycle */
```

`src/pair.c` raises one every 3 sample blocks — 24 ms, about 42 Hz — during a
2 s burst repeating every 6 s. The detector accepts on the fourth cycle
(~96 ms in, once `elapsed` clears `minDur` = 66 ms).

Walking the arithmetic for that cadence:

| call | elapsed (ms) | acc | test |
|---|---|---|---|
| 1 | 0 | 1 | `0 < 66` → stay |
| 2 | 24 | 2 | `24 < 66` → stay |
| 3 | 48 | 3 | `48 < 66` → stay |
| 4 | 72 | 4 | `72 ≥ 66`; `72 > 4*14=56`; `72 < 4*66=264` → **accept** |

---

## 5. Three wrong readings, recorded so they are not repeated

1. **`arg3 = 0`, treating it as a flag.** Pins `acc` at zero, so
   `elapsed >= acc*66 = 0` is always true and *every* ring is rejected. This is
   why the very first attempt silently did nothing.

2. **`arg3 = 128`, treating it as a sample count.** Motivated by noticing that
   62.5 µs/sample at 16 kHz sits neatly inside 14…66 — which requires a
   *microsecond* clock. The clock is milliseconds, so this was a coincidence.
   It failed, as did a sweep over 1/4/8/16/64/128/512.

3. **Notifying once per sample block (8 ms).** This is the subtle one: it fixes
   the ratio at `8` regardless of quantum, which is below the floor of 14. **No
   value of `arg3` can rescue a wrong notification rate**, which is precisely
   why the quantum sweep came back uniformly negative and misdirected suspicion
   onto the clock.

The lesson: the window constrains **elapsed/acc**, a *rate*. Both the value and
the cadence have to be right together.

---

## 6. Answering behaviour

With ring accepted, `ATS0=1` auto-answers: the DTE sees `RING`, the modem goes
off-hook (DAA relay code 3), and training proceeds to `CONNECT`.

Bare `ATA` with no ring does **not** work: `AnswerStart` needs a ring or
`S1 != 0`, otherwise it arms a ring-burst notification and waits silently. An
agent also flagged that `AnswerStart`'s ring-count local at `-0x1c(%ebp)` appears
never to be initialised, so that branch may turn on stack garbage — unconfirmed,
and worth knowing if answering ever behaves inconsistently between runs.
