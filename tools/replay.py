#!/usr/bin/env python3
"""replay.py RECORDINGS SAVES OUT [VAR=value ...]

Plays a whole game again without anybody: every recording of the folder
RECORDINGS (NF_RECORD, src/record.c), NAME.000, NAME.001... in order, each in a
start of its own, and says for each whether it went the same, where it first
parts, or how it died. No window and no sound device; the Linux build of
build-linux/, or BIN_DIR=<folder>.

SAVES is the save folder as it was before the first recording ("-": none). It
is copied to OUT/save, which every start then goes on with. OUT must not exist;
it gets the log and the replay's own recording of each start. VAR=value: the
settings the recordings were made with (RECOMP_LANGUAGE, NF_PAL60...).

Takes as long as the game did. Exit code: 0 all the same, 1 not."""
import os, shutil, subprocess, sys, time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import record

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
STUCK = 240     # seconds without a step: the longest movie is under that


def play(path, out, env):
    """One start. (how it ended, whether it got to the end of the recording)"""
    names, page, _ = record.read(path)
    driving = names is record.DRIVING
    os.makedirs(out)
    env = dict(env, NF_REPLAY=os.path.abspath(path), NF_RECORD=out + "/replay")
    if page:
        open(out + "/page.bin", "wb").write(page)
        env.update(RECOMP_LAUNCH_DATA_FILE=out + "/page.bin", RECOMP_LAUNCH_TITLEID="0x45410026", RECOMP_CMDLINE="Default",
                   RECOMP_LAUNCH_PATH=r"\Device\CdRom0;" + ("driving.xbe" if driving else "default.xbe"))
    exe = os.path.join(env.get("BIN_DIR", ROOT + "/build-linux"), "nightfire_driving" if driving else "nightfire")
    with open(out + "/log.txt", "wb") as log:
        p = subprocess.Popen([exe], cwd=out, env=env, stdout=subprocess.DEVNULL, stderr=log)
    size, moved, ended = -1, time.monotonic(), False
    try:
        while p.poll() is None:
            time.sleep(0.5)
            now = os.path.getsize(out + "/replay.000") if os.path.exists(out + "/replay.000") else 0
            if now != size:
                size, moved = now, time.monotonic()
            if b"end of the recording" in open(out + "/log.txt", "rb").read():
                time.sleep(1)       # its last steps, written twice a second
                return "stopped at the end of the recording", True
            if time.monotonic() - moved > STUCK:
                return "stuck: no step for %d s" % STUCK, False
    finally:
        if p.poll() is None:
            p.kill()
        p.wait()
    if b"end of this replay" in open(out + "/log.txt", "rb").read():
        return "went on to the other program", True
    return "died, code %d" % p.returncode, False


def main(recordings, saves, out, *settings):
    files = sorted(os.path.join(recordings, f) for f in os.listdir(recordings) if f.rsplit(".", 1)[-1].isdigit())
    if not files:
        sys.exit(recordings + ": no recording")
    out = os.path.abspath(out)
    os.makedirs(out)
    if saves == "-":
        os.makedirs(out + "/save")
    else:
        shutil.copytree(saves, out + "/save")
    open(out + "/pads", "w").close()
    env = dict(os.environ, RECOMP_HEADLESS="1", RECOMP_FB_WINDOW="0", SDL_AUDIODRIVER="dummy", RECOMP_SAVE_DIR=out + "/save",
               RECOMP_PAD_LIVE=out + "/pads")
    env.setdefault("RECOMP_GAME_DIR", ROOT + "/game")
    env.update(s.split("=", 1) for s in settings)
    good = 0
    for i, f in enumerate(files):
        d = os.path.join(out, os.path.basename(f))
        t = time.monotonic()
        how, whole = play(f, d, env)
        t = time.monotonic() - t
        r = subprocess.run([sys.executable, os.path.join(ROOT, "tools/record.py"), f, d + "/replay.000"],
                           stdout=subprocess.PIPE, stderr=subprocess.STDOUT, universal_newlines=True)
        lines = r.stdout.splitlines()
        same = whole and r.returncode == 0
        good += same
        print("%s: %s, %d s. %s" % (os.path.basename(f), how, t, lines[-1] if lines else "nothing to compare"))
        if not same:
            parts = [k for k, l in enumerate(lines) if l.startswith("    ")][:1]
            print("\n".join("  " + l for k in parts for l in lines[k - 1:k + 6]) or "  " + d + "/log.txt")
        page = out + "/save/nightfire_launch_data.bin"
        if how.startswith("went on") and i + 1 < len(files) and os.path.exists(page):
            a, b = open(page, "rb").read(), record.read(files[i + 1])[1]
            if a != b:
                print("  hands over another launch page than the one recorded: %d bytes of %d, from +0x%X" % (
                    sum(x != y for x, y in zip(a, b)), len(b), next((k for k, (x, y) in enumerate(zip(a, b)) if x != y), 0)))
        sys.stdout.flush()
    print("%d of %d the same" % (good, len(files)))
    return 0 if good == len(files) else 1


if __name__ == "__main__":
    sys.exit(main(*sys.argv[1:]) if len(sys.argv) >= 4 else __doc__)
