#!/usr/bin/env python3
"""record.py FILE              what a recording holds, group by group
record.py FILE REPLAY       the first step where the two part, and how much
record.py --page FILE OUT   its launch page (RECOMP_LAUNCH_DATA_FILE)

Recordings of either program (NF_RECORD, src/record.c, where the format is). A
replay recorded in its turn (NF_REPLAY=FILE with NF_RECORD) is compared step by
step: the steps are paired as the game pairs them, by level and state of the
title, then by rank. Movies and loads (states 3, 4, 6) do not last as many steps
each time: only what both have is compared, and only the playing steps (state 2)
decide. Exit code: 0 the same, 1 not."""
import struct, sys

LEVEL, STATE, TIC, TURNS, CLOCK = range(5)
NO_MOVIE = 0x200        # of STATE, default.xbe


def pads(*names):
    return ["pad%d %s" % (p + 1, n) for p in range(4) for n in names]


# The words of a step, src/record.c's two enum.
MAIN = (["level", "state", "tic", "turns", "clock", "random", "random+4", "sounds", "sounds+4"]
        + pads("lx", "ly", "rx", "ry", "buttons")
        + ["time", "x", "y", "z", "heading", "pitch", "health", "scene", "phase", "result", "objects"]
        + ["event %06X" % (0x1DF138 + 4 * i) for i in range(64)])
DRIVING = (["level", "state", "tic", "tasks", "simulated", "half tics"] + ["random %d" % i for i in range(6)]
           + pads("lx", "ly", "rx", "ry", "buttons a b", "x y black white", "lt rt")
           + ["sounds ended %d" % i for i in range(4)] + ["music left", "music asked", "speech left", "speech asked", "music", "music+4", "speech", "speech+4", "race", "phase", "outcome", "health", "armour", "score", "result"]
           + ["x", "y", "z", "front x", "front y", "front z", "speed", "cars"])
PROGRAMS = {b"NFREC01\n": MAIN, b"NFDRV01\n": DRIVING}


def read(path):
    """(names of the words, launch page, [steps]), a step being its words."""
    d = open(path, "rb").read()
    names = PROGRAMS.get(d[:8], [])
    if not names or struct.unpack_from("<I", d, 8)[0] != len(names):
        sys.exit(path + ": not a recording this tool reads")
    size = struct.unpack_from("<I", d, 12)[0]
    p, w, steps = 16 + size, [0] * len(names), []
    while p < len(d) and p + 1 + 5 * d[p] <= len(d):
        for i in (TIC, TURNS, CLOCK):
            w[i] = w[i] + 1 & 0xFFFFFFFF
        for q in range(p + 1, p + 1 + 5 * d[p], 5):
            w[d[q]] = struct.unpack_from("<I", d, q + 1)[0]
        p += 1 + 5 * d[p]
        steps.append(tuple(w))
    return names, d[16:16 + size], steps


def groups(steps):
    """[(level, state, [steps])]"""
    r = []
    for w in steps:
        k = (w[LEVEL], w[STATE] & 0xFF)
        if not r or r[-1][:2] != k:
            r.append((*k, []))
        r[-1][2].append(w)
    return r


def value(name, v):
    real = name.split()[-1] in ("x", "y", "z", "lx", "ly", "rx", "ry", "heading", "pitch", "health", "armour", "speed")
    return "%.9g" % struct.unpack("<f", struct.pack("<I", v)) if real else "%08X" % v


def show(path):
    names, page, steps = read(path)
    print("%s: %s, %d steps, launch page of %d bytes" % (path, "default.xbe" if names is MAIN else "Driving.xbe",
                                                         len(steps), len(page)))
    hands, x = [i for i, n in enumerate(names) if n.startswith("pad")], names.index("x")
    for level, state, s in groups(steps):
        a, z = s[0], s[-1]
        print("  %08X state %d: %6d steps, %5d %s, %5d with a hand on the controllers, "
              "%s to %s" % (level, state, len(s), sum(w[STATE] >> 8 & 1 for w in s),
                            "without a picture" if names is MAIN else "that read the controllers",
                            sum(any(w[hands[0]:hands[-1] + 1]) for w in s),
                            *(" ".join(value("x", v) for v in w[x:x + 3]) for w in (a, z))))


def compare(a, b):
    (names, _, sa), (other, _, sb) = read(a), read(b)
    if names is not other:
        sys.exit("%s and %s: not the same program" % (a, b))
    if names is MAIN and not any(w[STATE] & NO_MOVIE for w in sa):      # the first recordings do not say
        sb = [w[:STATE] + (w[STATE] & ~NO_MOVIE,) + w[STATE + 1:] for w in sb]
    ga, gb = groups(sa), groups(sb)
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
                for c in range(len(names)):
                    if s[i][c] != t[i][c]:
                        first.setdefault(c, i)
        print("%08X state %d: %d and %d steps, %d of %d differ" % (level, state, len(s), len(t), differ, n))
        for c, i in sorted(first.items(), key=lambda x: x[1])[:12]:
            print("    %-14s from step %d (tic %d): %s, %s" % (names[c], i, s[i][TIC], value(names[c], s[i][c]), value(names[c], t[i][c])))
        if state == 2:
            steps += n
            same &= not differ
    print("%s: %d playing steps compared" % ("the same" if same else "NOT the same", steps))
    return 0 if same else 1


if __name__ == "__main__":
    a = sys.argv[1:]
    if len(a) == 3 and a[0] == "--page":
        open(a[2], "wb").write(read(a[1])[1])
    elif len(a) == 2:
        sys.exit(compare(*a))
    elif len(a) == 1 and a[0][0] != "-":
        show(a[0])
    else:
        sys.exit(__doc__)
