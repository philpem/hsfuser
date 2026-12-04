#!/usr/bin/env python3
"""
sweep.py - run many trials per channel condition and report a DISTRIBUTION.

WHY THIS EXISTS. Every table in docs/channel-results.md before this was n=1: one
call per condition, reported as if it were the condition's behaviour. That was
fine while the effects were huge (33600 vs. no connect at all) and became
actively misleading once the interesting effects got close to the noise. Two
concrete failures came out of it -- a 100 ppm drift point that "failed" and then
passed twice on repeat, and a claimed equivalence between jitter-discard and
frame loss that reversed when run five times instead of once.

So the unit of measurement here is a DISTRIBUTION OVER MANY CHANNELS, not a
call: a connect rate with a Wilson interval, and — usually the informative
half — the median and quartiles of the negotiated line rate.

Usage:
    tools/sweep.py [-n TRIALS] [-j JOBS] [-t TRAINWAIT] SPEC [SPEC ...]

where SPEC is `label:VAR=value,VAR=value`, e.g.

    tools/sweep.py -n 20 'clean:' 'loss 1%:CHAN_LOSS=0.01'

ON PARALLELISM, AND WHY IT NEEDS WATCHING. A machine too loaded to keep up gives
spurious failures that look exactly like a channel too poor to train
(docs/running-tests.md: about 10 % at -j 4 on 12 cores). The explanation first
given -- the exchange paces against the wall clock, so a fixed training timeout
expires early -- does not hold: the drivers' timers already counted samples
(8762498) when that was measured, so the cause is not known. That is the same class of error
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
        # The driver did not even return. That is the RIG failing, not the
        # channel -- worth separating, because a machine too loaded to keep up
        # with real-time audio produces exactly this and it is indistinguishable
        # from a bad channel in the pass/fail column.
        return {"ok": False, "why": "timeout", "rx": 0, "tx": 0,
                "mod": None, "secs": time.time() - t0}
    m = MRR.search(out)
    c = MCR.search(out)
    ok = b"CONNECT" in out and m is not None
    return {
        "ok": ok,
        "why": None if ok else ("no-pty" if b"found 0 PTYs" in out
                                or b"found 1 PTYs" in out else "no-connect"),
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
    # MEDIAN RATE, NOT PASS/FAIL, is the endpoint that resolves anything here.
    #
    # Above about 1% loss every arm still connects, so connect-rate saturates
    # and the impairment shows up only in the negotiated rate. A binary throws
    # away almost everything each trial reports: 7/20 vs 10/20 "at full rate"
    # is unresolvable at this n, where the median of the actual rates uses the
    # whole distribution. The worse DIRECTION is the one quoted, since a link
    # is only as good as its slower half and +MRR shows the two separately.
    hdr = (f"{'condition':<26} {'connect':>9} {'95% CI':>13} "
           f"{'median':>8} {'p25-p75':>13}  rates seen")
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
        lo, hi = wilson(ok, a.trials)
        # Rate quantiles over CONNECTED trials only: a trial that never
        # connected has no rate, and scoring it 0 would mix rig failures into
        # a channel measurement.
        rates = sorted(min(r["rx"], r["tx"]) for r in res if r["ok"])
        def q(p):
            if not rates:
                return 0
            return rates[min(len(rates) - 1, int(p * len(rates)))]
        med, p25, p75 = q(0.50), q(0.25), q(0.75)
        dist = collections.Counter(
            f"{r['rx']}/{r['tx']}" if r["ok"] else r["why"] for r in res)
        seen = " ".join(f"{k}x{v}" for k, v in dist.most_common(4))
        print(f"{label:<26} {ok:>4}/{a.trials:<4} "
              f"{100*lo:>5.0f}-{100*hi:<5.0f}% {med:>8} "
              f"{p25:>6}-{p75:<6}  {seen}")
        rows.append((label, ok, med, lo, hi, dist))

    if a.out:
        with open(a.out, "w") as f:
            for label, ok, med, lo, hi, dist in rows:
                f.write(f"{label}\t{ok}/{a.trials}\t{100*lo:.1f}-{100*hi:.1f}\t"
                        f"median={med}\t{dict(dist)}\n")
        print(f"\nwritten to {a.out}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
