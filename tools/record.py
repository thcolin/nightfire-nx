#!/usr/bin/env python3
"""record.py FILE              what a recording holds, group by group
record.py FILE REPLAY       the first step where the two part, and how much
record.py --page FILE OUT   its launch page (RECOMP_LAUNCH_DATA_FILE)

Recordings of the main game (NF_RECORD, src/record.c, where the format is). A
replay recorded in its turn (NF_REPLAY=FILE with NF_RECORD) is compared step by
step: the steps are paired as the game pairs them, by level and state of the
title, then by rank. Movies and loads (states 3, 4, 6) do not last as many steps
each time: only what both have is compared, and only the playing steps (state 2)
decide. Exit code: 0 the same, 1 not."""
import struct, sys

LEVEL, STATE, TIC, TURNS, CLOCK, RANDOM, PADS, PLAYER = 0, 1, 2, 3, 4, 5, 9, 30
NAMES = (["level", "state", "tic", "turns", "clock", "random", "random+4", "sounds", "sounds+4"]
         + ["pad%d %s" % (p + 1, n) for p in range(4) for n in ("lx", "ly", "rx", "ry", "buttons")]
         + ["time", "x", "y", "z", "heading", "pitch", "health", "scene", "phase", "result", "objects"]
         + ["event %06X" % (0x1DF138 + 4 * i) for i in range(64)])
WORDS = len(NAMES)
FLOATS = set(range(PLAYER, PLAYER + 6)) | {PADS + 5 * p + k for p in range(4) for k in range(4)}


def read(path):
    """(launch page, [steps]), a step being its words."""
    d = open(path, "rb").read()
    if d[:8] != b"NFREC01\n" or struct.unpack_from("<I", d, 8)[0] != WORDS:
        sys.exit(path + ": not a recording this tool reads")
    size = struct.unpack_from("<I", d, 12)[0]
    p, w, steps = 16 + size, [0] * WORDS, []
    while p < len(d) and p + 1 + 5 * d[p] <= len(d):
        for i in (TIC, TURNS, CLOCK):
            w[i] = w[i] + 1 & 0xFFFFFFFF
        for q in range(p + 1, p + 1 + 5 * d[p], 5):
            w[d[q]] = struct.unpack_from("<I", d, q + 1)[0]
        p += 1 + 5 * d[p]
        steps.append(tuple(w))
    return d[16:16 + size], steps


def groups(steps):
    """[(level, state, [steps])]"""
    r = []
    for w in steps:
        k = (w[LEVEL], w[STATE] & 0xFF)
        if not r or r[-1][:2] != k:
            r.append((*k, []))
        r[-1][2].append(w)
    return r


def value(i, v):
    return "%.9g" % struct.unpack("<f", struct.pack("<I", v)) if i in FLOATS else "%08X" % v


def show(path):
    page, steps = read(path)
    print("%s: %d steps, launch page of %d bytes" % (path, len(steps), len(page)))
    for level, state, s in groups(steps):
        a, z = s[0], s[-1]
        print("  %08X state %d: %6d steps, %5d without a picture, %5d with a hand on the controllers, "
              "%s to %s" % (level, state, len(s), sum(w[STATE] >> 8 & 1 for w in s),
                            sum(any(w[PADS:PADS + 20]) for w in s),
                            *(" ".join(value(PLAYER + k, w[PLAYER + k]) for k in range(3)) for w in (a, z))))


def compare(a, b):
    ga, gb = groups(read(a)[1]), groups(read(b)[1])
    j, same, steps = 0, True, 0
    for level, state, s in ga:
        k = next((k for k in range(j, len(gb)) if gb[k][:2] == (level, state)), None)
        if k is None:
            print("%08X state %d: %d steps, none in %s" % (level, state, len(s), b))
            same &= state != 2
            continue
        j, t = k + 1, gb[k][2]
        n = min(len(s), len(t))
        first = {}
        differ = 0
        for i in range(n):
            if s[i] != t[i]:
                differ += 1
                for c in range(WORDS):
                    if s[i][c] != t[i][c]:
                        first.setdefault(c, i)
        print("%08X state %d: %d and %d steps, %d of %d differ" % (level, state, len(s), len(t), differ, n))
        for c, i in sorted(first.items(), key=lambda x: x[1])[:12]:
            print("    %-14s from step %d (tic %d): %s, %s" % (NAMES[c], i, s[i][TIC], value(c, s[i][c]), value(c, t[i][c])))
        if state == 2:
            steps += n
            same &= not differ
    print("%s: %d playing steps compared" % ("the same" if same else "NOT the same", steps))
    return 0 if same else 1


if __name__ == "__main__":
    a = sys.argv[1:]
    if len(a) == 3 and a[0] == "--page":
        open(a[2], "wb").write(read(a[1])[0])
    elif len(a) == 2:
        sys.exit(compare(*a))
    elif len(a) == 1 and a[0][0] != "-":
        show(a[0])
    else:
        sys.exit(__doc__)
