#!/usr/bin/env python3
"""
fake-dmodem.py - stand in for d-modem, so the spawn path can be exercised
without a SIP registrar, a PBX, or the PSTN behind it.

t_sipmode.c tests the relay's state machine against sockets it makes itself.
What it cannot test is the part that only happens for real: fork/exec, argv
carrying FD NUMBERS, and the child inheriting those descriptors. That is
precisely where a first live call would fail, and it would fail looking like a
SIP problem rather than a plumbing one.

Invoked exactly as d-modem is:

    fake-dmodem.py <dialstr> <audio_fd> <sip_fd>

Behaviour is deliberately minimal and honest about what it is not:
  - audio frames are consumed and echoed back as SILENCE, not looped, because
    looping a modem's own transmit back at it is an echo path, not a peer.
  - control verbs are printed so the caller can assert on them.
  - with --ring it sends SR once, to exercise the inbound path.

Environment it reads, matching the real one: SIP_SERVER / SIP_USER /
SIP_PASSWORD are NOT read here and never printed -- if this ever grows to log
its environment, it must keep that true.
"""
import os
import select
import struct
import sys
import time

FRAME = 324
TYPE_AUDIO, TYPE_VOLUME, TYPE_SIP_INFO = 0, 1, 2


def make_frame(ftype, payload=b""):
    body = payload[:320].ljust(320, b"\0")
    return struct.pack("<I", ftype) + body


def frame_type(fr):
    return struct.unpack("<I", fr[:4])[0]


def sip_text(fr):
    s = fr[4:4 + 256]
    z = s.find(b"\0")
    return (s if z < 0 else s[:z]).decode("ascii", "replace")


def main():
    args = [a for a in sys.argv[1:] if not a.startswith("--")]
    ring = "--ring" in sys.argv
    seconds = 6.0
    for a in sys.argv[1:]:
        if a.startswith("--seconds="):
            seconds = float(a.split("=", 1)[1])

    if len(args) < 3:
        print("fake-dmodem: usage: <dialstr> <audio_fd> <sip_fd>", file=sys.stderr)
        return 2
    dialstr, afd, sfd = args[0], int(args[1]), int(args[2])
    print(f"fake-dmodem: dialstr={dialstr!r} audio_fd={afd} sip_fd={sfd}", flush=True)

    # --hangup=N: send SH N seconds in, so the relay's far-end-gone path (and
    # the ATH it now sends the modem) can be exercised with no network at all.
    hangup_at = None
    for a in sys.argv[1:]:
        if a.startswith("--hangup="):
            hangup_at = float(a.split("=", 1)[1])

    apart = b""
    spart = b""
    frames = 0
    t0 = time.time()
    sent_ring = False
    sent_hangup = False

    while time.time() - t0 < seconds:
        r, _, _ = select.select([afd, sfd], [], [], 0.05)

        if ring and not sent_ring and time.time() - t0 > 0.5:
            os.write(sfd, make_frame(TYPE_SIP_INFO, b"SR"))
            print("fake-dmodem: sent SR", flush=True)
            sent_ring = True

        if hangup_at is not None and not sent_hangup and time.time() - t0 > hangup_at:
            os.write(sfd, make_frame(TYPE_SIP_INFO, b"SH"))
            print("fake-dmodem: sent SH", flush=True)
            sent_hangup = True

        if afd in r:
            chunk = os.read(afd, 65536)
            if not chunk:
                break
            apart += chunk
            while len(apart) >= FRAME:
                fr, apart = apart[:FRAME], apart[FRAME:]
                if frame_type(fr) == TYPE_AUDIO:
                    frames += 1
                    # Silence back: keeps the modem's receive FIFO fed at the
                    # right rate without pretending to be a far-end modem.
                    os.write(afd, make_frame(TYPE_AUDIO))

        if sfd in r:
            chunk = os.read(sfd, 65536)
            if not chunk:
                break
            spart += chunk
            while len(spart) >= FRAME:
                fr, spart = spart[:FRAME], spart[FRAME:]
                if frame_type(fr) == TYPE_SIP_INFO:
                    print(f"fake-dmodem: VERB {sip_text(fr)}", flush=True)

    print(f"fake-dmodem: exiting, {frames} audio frames relayed", flush=True)
    return 0


if __name__ == "__main__":
    sys.exit(main())
