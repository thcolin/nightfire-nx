#!/usr/bin/env python3
"""prof_report.py PROF.BIN [ELF] [LOG] [--top N] [--time A-B]

Per-thread function tables from the Switch sampling profiler
(RECOMP_NX_PROFILE=1, src/platform_switch.c). Adapted from flatout2-sw's
tools/prof_report.py.

  PROF.BIN  sdmc:/switch/nightfire/prof.bin (nightfire.nro) or
            prof_driving.bin (nightfire_driving.nro)
  ELF       the image that wrote it; by default build-switch/nightfire.elf,
            or build-switch/nightfire_driving.elf for prof_driving.bin. It
            has to be the build that ran: offsets are ELF addresses.
  LOG       nightfire_log.txt: names each thread slot by its entry function
            (the "[prof] slots:" lines of that image)
  --top N   rows per table (default 20)
  --time A-B  only the samples taken A..B s after the image started

Each record is 32 bytes: u16 slot, u16 time (10 ms since start), u32 pc,
u32 lr, u32 ret[5], code addresses as offsets into the NRO (0xFFFFFFFF
outside it). For every thread, as a share of its samples:

  lifted   pc in a lifted guest function (sub_XXXXXXXX)
  host     pc anywhere else (runtime, Mesa, libnx, ...)
  guest caller  the first lifted function on the stack, pc included: host
           time charged to the guest code that asked for it

nm comes from devkitA64: /opt/devkitpro/devkitA64/bin when present, the
devkitpro-mesa-rust Docker image otherwise.

    python3 tools/prof_report.py prof.bin
    python3 tools/prof_report.py prof.bin build-switch/nightfire.elf nightfire_log.txt
    python3 tools/prof_report.py --selftest
"""
import bisect
import collections
import os
import re
import struct
import subprocess
import sys

NM_LOCAL = "/opt/devkitpro/devkitA64/bin/aarch64-none-elf-nm"
DOCKER_IMAGE = "devkitpro-mesa-rust"
OUTSIDE = 0xFFFFFFFF


def run_nm(elf):
    elf = os.path.abspath(elf)
    if os.access(NM_LOCAL, os.X_OK):
        cmd = [NM_LOCAL, "-n", elf]
    else:
        d = os.path.dirname(elf)
        cmd = ["docker", "run", "--rm", "-v", f"{d}:{d}", DOCKER_IMAGE, NM_LOCAL, "-n", elf]
    return subprocess.run(cmd, capture_output=True, text=True, check=True).stdout


def parse_syms(nm_out):
    addrs, names = [], []
    for line in nm_out.splitlines():
        parts = line.split(None, 2)
        if len(parts) == 3 and parts[1] in "tTwW":
            addrs.append(int(parts[0], 16))
            names.append(parts[2])
    return addrs, names


def name_of(syms, a):
    if a == OUTSIDE:
        return "(outside the NRO: kernel, svc)"
    i = bisect.bisect_right(syms[0], a) - 1
    return syms[1][i] if i >= 0 else "?"


def is_lifted(name):
    return name.startswith("sub_")


def slot_names(log, prof_name, syms):
    """Slots of the image that wrote prof_name: both images append to one
    log, and each announces its file ("[prof] sampling ... into <path>")."""
    names, mine = {}, False
    for line in open(log, errors="replace"):
        m = re.search(r"\[prof\] sampling .* into (\S+)", line)
        if m:
            mine = os.path.basename(m.group(1)) == prof_name
            names = {} if mine else names
        elif mine and "[prof] slots:" in line:
            for m in re.finditer(r" (\d+)=([0-9a-f]+)", line):
                e = int(m.group(2), 16)
                names[int(m.group(1))] = "main thread" if e == 0 else name_of(syms, e)
    return names


def tally(data, syms, t_from=None, t_to=None):
    """{slot: (total, lifted Counter, host Counter, guest-caller Counter)}"""
    per = collections.defaultdict(
        lambda: [0, collections.Counter(), collections.Counter(), collections.Counter()])
    wraps, last = 0, 0
    for off in range(0, len(data) - 31, 32):
        slot, when, pc, lr, *ret = struct.unpack_from("<HHII5I", data, off)
        # 16 bits of 10 ms wrap every 655.36 s; samples are in order.
        if when + 30000 < last:
            wraps += 1
        last = when
        when += wraps * 65536
        if t_from is not None and not t_from <= when / 100.0 <= t_to:
            continue
        p = per[slot]
        fn = name_of(syms, pc)
        p[0] += 1
        (p[1] if is_lifted(fn) else p[2])[fn] += 1
        chain = [fn] + [name_of(syms, r) for r in ret if r != OUTSIDE]
        p[3][next((c for c in chain if is_lifted(c)), "(no lifted function on the stack)")] += 1
    return per


def report(per, slot_name, top, out=sys.stdout):
    for slot, (n, lifted, host, caller) in sorted(per.items(), key=lambda kv: -kv[1][0]):
        nl = sum(lifted.values())
        print(f"\n=== slot {slot} ({slot_name.get(slot, '?')}): {n} samples,"
              f" {100.0 * nl / n:.1f}% in lifted code ===", file=out)
        for title, c in (("lifted (self)", lifted), ("host (self)", host),
                         ("guest caller (lifted, host calls included)", caller)):
            print(f"-- {title} --", file=out)
            for fn, k in c.most_common(top):
                print(f"  {100.0 * k / n:5.1f}%  {fn}", file=out)


def selftest():
    import io
    syms = parse_syms("0000000000000000 T _start\n"
                      "0000000000000100 T sub_00011000\n"
                      "0000000000000200 T glDrawElements\n")
    rec = lambda slot, pc, r0: struct.pack("<HHII5I", slot, 1, pc, 0, r0, *[OUTSIDE] * 4)
    data = rec(3, 0x104, OUTSIDE) + rec(3, 0x210, 0x108) + rec(3, 0x210, OUTSIDE)
    per = tally(data, syms)
    n, lifted, host, caller = per[3]
    assert n == 3 and lifted == {"sub_00011000": 1} and host == {"glDrawElements": 2}
    assert caller == {"sub_00011000": 2, "(no lifted function on the stack)": 1}
    buf = io.StringIO()
    report(per, {3: "main thread"}, 5, buf)
    assert "slot 3 (main thread): 3 samples, 33.3% in lifted code" in buf.getvalue()
    assert " 66.7%  glDrawElements" in buf.getvalue()
    print("selftest ok")


def main():
    argv = sys.argv[1:]
    if "--selftest" in argv:
        return selftest()
    top, t_from, t_to, args = 20, None, None, []
    it = iter(argv)
    for a in it:
        if a == "--top":
            top = int(next(it))
        elif a == "--time":
            t_from, t_to = map(float, next(it).split("-"))
        else:
            args.append(a)
    if not args:
        sys.exit(__doc__)
    prof = args[0]
    prof_name = os.path.basename(prof)
    root = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
    elf = args[1] if len(args) > 1 else os.path.join(
        root, "build-switch",
        "nightfire_driving.elf" if "driving" in prof_name else "nightfire.elf")
    log = args[2] if len(args) > 2 else None
    syms = parse_syms(run_nm(elf))
    names = slot_names(log, prof_name, syms) if log else {}
    report(tally(open(prof, "rb").read(), syms, t_from, t_to), names, top)


if __name__ == "__main__":
    main()
