#!/usr/bin/env python3
"""
sweep.py - run many trials per channel condition and report a connect RATE.

WHY THIS EXISTS. Every table in docs/channel-results.md before this was n=1: one
call per condition, reported as if it were the condition's behaviour. That was
fine while the effects were huge (33600 vs. no connect at all) and became
actively misleading once the interesting effects got close to the noise. Two
concrete failures came out of it -- a 100 ppm drift point that "failed" and then
passed twice on repeat, and a claimed equivalence between jitter-discard and
frame loss that reversed when run five times instead of once.

So the unit of measurement here is a CONNECT RATE WITH AN INTERVAL, not a call.

Usage:
    tools/sweep.py [-n TRIALS] [-j JOBS] [-t TRAINWAIT] SPEC [SPEC ...]

where SPEC is `label:VAR=value,VAR=value`, e.g.

    tools/sweep.py -n 20 'clean:' 'loss 1%:CHAN_LOSS=0.01'

ON PARALLELISM, AND WHY IT NEEDS WATCHING. The exchange paces itself against the
wall clock, so a machine too loaded to keep up makes calls run slower than real
time, and a fixed training timeout then expires early -- a spurious failure that
looks exactly like a channel too poor to train. That is the same class of error
this script exists to catch, so it must not introduce it. `--jobs` defaults to a
quarter of the cores (each trial is three processes, two of them doing real DSP)
and the self-check condition below exists to confirm it: run `clean` at the
concurrency you intend to use and confirm it comes back 100%.
"""
import argparse
import collections
import concurrent.futures
import math
import os
import re
import subprocess
import sys
import time

HERE = os.path.dirname(os.path.abspath(__file__))
DRIVER = os.path.join(HERE, "exchangetest.py")

MRR = re.compile(rb"\+MRR: (\d+), (\d+)")
MCR = re.compile(rb"\+MCR: (\w+)")


def wilson(k, n, z=1.96):
    """95% score interval. Better than normal-approximation at the extremes,
    where these measurements mostly live: 20/20 should not report +-0."""
    if n == 0:
        return (0.0, 0.0)
    p = k / n
    d = 1 + z * z / n
    c = (p + z * z / (2 * n)) / d
    h = z * math.sqrt(p * (1 - p) / n + z * z / (4 * n * n)) / d
    return (max(0.0, c - h), min(1.0, c + h))


def trial(env_extra, trainwait, timeout, seed):
    env = dict(os.environ)
    env.update(env_extra)
    env["HSF_TRAINWAIT"] = str(trainwait)
    env.setdefault("HSF_WIRE", "dmframe")
    env.pop("HSF_SCR", None)          # would collide between parallel runs
    # A DIFFERENT CHANNEL REALIZATION PER TRIAL, and this is not a detail.
    #
    # CHAN_SEED defaults to 12345, so without this every trial of a condition
    # replays the IDENTICAL drop sequence -- twenty runs against one particular
    # realization, not twenty samples of the impairment. That produced a real
    # false result: jitter-discard and plain loss at the same 1.82% rate came
    # out 5/20 and 20/20, which looked like a large effect and was mostly the
    # two mechanisms drawing from opposite tails of one fixed stream, so each
    # got a different single realization and then repeated it.
    #
    # Both directions still share the seed WITHIN a trial, which is
    # chanshim.py's convention -- the two directions are one channel.
    env.setdefault("CHAN_SEED", str(seed))
    t0 = time.time()
    try:
        p = subprocess.run([sys.executable, DRIVER], env=env,
                           stdout=subprocess.PIPE, stderr=subprocess.DEVNULL,
                           timeout=timeout)
        out = p.stdout
    except subprocess.TimeoutExpired:
        return {"ok": False, "rx": 0, "tx": 0, "mod": None, "secs": time.time() - t0}
    m = MRR.search(out)
    c = MCR.search(out)
    return {
        "ok": b"CONNECT" in out and m is not None,
        "rx": int(m.group(1)) if m else 0,
        "tx": int(m.group(2)) if m else 0,
        "mod": c.group(1).decode() if c else None,
        "secs": time.time() - t0,
    }


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("-n", "--trials", type=int, default=10)
    ap.add_argument("-j", "--jobs", type=int, default=max(1, os.cpu_count() // 4))
    ap.add_argument("-t", "--trainwait", type=int, default=90)
    ap.add_argument("-o", "--out", default=None)
    ap.add_argument("--seed0", type=int, default=1000,
                    help="first CHAN_SEED; trial i uses seed0+i. The same "
                         "seeds are reused across conditions, so conditions "
                         "are compared against the same set of channels.")
    ap.add_argument("specs", nargs="+")
    a = ap.parse_args()

    conds = []
    for spec in a.specs:
        label, _, rest = spec.partition(":")
        env = {}
        for kv in rest.split(","):
            if kv.strip():
                k, _, v = kv.partition("=")
                env[k.strip()] = v.strip()
        conds.append((label, env))

    print(f"{a.trials} trials per condition, {a.jobs} concurrent, "
          f"{a.trainwait}s training timeout\n")
    hdr = (f"{'condition':<26} {'connect':>9} {'95% CI':>13}  "
           f"{'full 33600':>10}  rates seen")
    print(hdr)
    print("-" * len(hdr))

    rows = []
    for label, env in conds:
        with concurrent.futures.ThreadPoolExecutor(max_workers=a.jobs) as ex:
            res = list(ex.map(lambda i: trial(env, a.trainwait,
                                              a.trainwait + 80,
                                              a.seed0 + i),
                              range(a.trials)))
        ok = sum(1 for r in res if r["ok"])
        full = sum(1 for r in res if r["rx"] == 33600 and r["tx"] == 33600)
        lo, hi = wilson(ok, a.trials)
        dist = collections.Counter(
            f"{r['rx']}/{r['tx']}" if r["ok"] else "fail" for r in res)
        seen = " ".join(f"{k}x{v}" for k, v in dist.most_common(4))
        print(f"{label:<26} {ok:>4}/{a.trials:<4} "
              f"{100*lo:>5.0f}-{100*hi:<5.0f}% {full:>7}/{a.trials:<3}  {seen}")
        rows.append((label, ok, full, lo, hi, dist))

    if a.out:
        with open(a.out, "w") as f:
            for label, ok, full, lo, hi, dist in rows:
                f.write(f"{label}\t{ok}/{a.trials}\t{100*lo:.1f}-{100*hi:.1f}\t"
                        f"full={full}\t{dict(dist)}\n")
        print(f"\nwritten to {a.out}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
