#!/usr/bin/env python3
"""
tracediff.py - compare two SCR traces by LINE TEMPLATE, not line by line.

WHY NOT JUST DIFF. Two runs of identical code do not produce identical traces.
The driver instantiates a varying number of tone detectors, node names are
derived from pointers, and every measured value differs slightly. Measured: two
vendor runs on identical conditions differ by ~92 lines out of 1013, none of it
meaningful. A line-by-line diff therefore cannot answer the question that
matters when changing the formatter -- "did anything change that should not
have?" -- because the answer is drowned in noise an order of magnitude larger
than the signal.

WHAT THIS DOES INSTEAD. Reduce every line to a template by replacing numbers
with N and pointer-derived names with HEX, then compare the SET of templates and
how each renders its numbers. That is invariant to how many detectors ran and to
the values themselves, and it isolates exactly the two things worth knowing:

  RECOVERED  a template that used to print INT_MIN and now prints a number.
             This is the point of the exercise.
  REGRESSED  a template present in one trace and absent in the other, or one
             whose shape changed for any other reason. This is the number that
             decides whether a formatter change is safe.

Usage:
    tools/tracediff.py before.log after.log
"""
import re
import sys
from collections import Counter

INT_MIN = "-2147483648"

# Pointer-derived node names and addresses vary per run and carry no meaning.
HEXY = re.compile(r"0x[0-9a-fA-F]+|\b[0-9a-fA-F]{8,}\b")
# Node names carry an instance id straight after the class name, with no word
# boundary between them -- ToneDetector1887961827. These vary per run and are
# the single largest source of apparent difference if left alone.
# The minus matters: these ids are pointer-derived and can come out signed, so
# the same node renders as ToneDetector123... in one build and ToneDetector-123...
# in another. Without the optional sign the two normalise down different paths
# (one via the hex rule, one via the number rule) and every template involving a
# node fails to match, which silently reports zero recovered lines.
NODEID = re.compile(r"(?<=[A-Za-z])-?\d{4,}")
TIME = re.compile(r"\b\d{2}:\d{2}:\d{2}(\.\d+)?\b")
NUM = re.compile(r"-?-?\d+\.\d+|-?\b\d+\b")


# The broken rendering must collapse to the SAME token a good value does, or a
# recovered line looks like two unrelated templates -- one "only in before", one
# "only in after" -- and the recovery count comes out zero while the trace
# plainly improved. The template says WHERE a number is; the saw_int_min flag
# says whether it printed. Keeping those separate is the whole design.
INTMIN_RE = re.compile(r"-?-2147483648\.-2147483648")


def template(line):
    """A line with everything run-varying removed."""
    s = INTMIN_RE.sub("N", line)
    s = TIME.sub("", s)
    s = NODEID.sub("N", s)
    s = HEXY.sub("HEX", s)
    s = NUM.sub("N", s)
    return " ".join(s.split())


def load(path):
    """template -> (count, saw_int_min)."""
    counts, bad = Counter(), {}
    with open(path, "rb") as f:
        for raw in f:
            line = raw.decode("ascii", "replace").rstrip("\n")
            if not line.strip():
                continue
            t = template(line)
            counts[t] += 1
            bad[t] = bad.get(t, False) or (INT_MIN in line)
    return counts, bad


def main():
    if len(sys.argv) != 3:
        print(__doc__.strip())
        return 2
    a_c, a_bad = load(sys.argv[1])
    b_c, b_bad = load(sys.argv[2])

    only_a = sorted(set(a_c) - set(b_c))
    only_b = sorted(set(b_c) - set(a_c))
    common = set(a_c) & set(b_c)

    recovered = sorted(t for t in common if a_bad[t] and not b_bad[t])
    broke = sorted(t for t in common if b_bad[t] and not a_bad[t])

    print(f"  {sys.argv[1]}: {sum(a_c.values())} lines, {len(a_c)} templates, "
          f"{sum(1 for t in a_c if a_bad[t])} with INT_MIN")
    print(f"  {sys.argv[2]}: {sum(b_c.values())} lines, {len(b_c)} templates, "
          f"{sum(1 for t in b_c if b_bad[t])} with INT_MIN")
    print()
    print(f"  RECOVERED (INT_MIN -> value): {len(recovered)}")
    for t in recovered[:12]:
        print(f"      {t[:96]}")
    if len(recovered) > 12:
        print(f"      ... and {len(recovered) - 12} more")
    print()
    print(f"  NEWLY BROKEN (value -> INT_MIN): {len(broke)}")
    for t in broke[:8]:
        print(f"      {t[:96]}")
    print()
    # Template presence differences are the honest "should not have changed"
    # number -- but note some of it is ordinary run-to-run variation, so run a
    # like-for-like control to know the floor before reading anything into it.
    print(f"  templates only in {sys.argv[1]}: {len(only_a)}")
    for t in only_a[:6]:
        print(f"      {t[:96]}")
    print(f"  templates only in {sys.argv[2]}: {len(only_b)}")
    for t in only_b[:6]:
        print(f"      {t[:96]}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
