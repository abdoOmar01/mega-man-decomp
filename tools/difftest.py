"""Differential test: recompiled code vs the reference 6502 interpreter.

Runs the executable twice on the same input replay (once normally, once with
--interp) and compares the per-frame RAM hash + cycle count logs.

  python tools/difftest.py [--exe build/cmake/megaman.exe] [--frames N] replay...
  python tools/difftest.py --random SEED --frames N     (generates a replay)
"""
import argparse
import os
import random
import subprocess
import sys
import tempfile

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))


def random_replay(seed, frames, path):
    """Biased random play: walk right, jump, shoot, sometimes pause/select."""
    rng = random.Random(seed)
    out, total = [], 0
    out.append("120 ."); total += 120
    while total < frames:
        r = rng.random()
        if r < 0.06:
            run, b = rng.randint(3, 8), "S"            # start: menus / stage select / pause
        elif r < 0.08:
            run, b = rng.randint(3, 8), "s"
        elif r < 0.20:
            run, b = rng.randint(10, 60), "."
        else:
            b = ""
            d = rng.random()
            b += "R" if d < 0.55 else ("L" if d < 0.75 else ("U" if d < 0.85 else ("D" if d < 0.9 else "")))
            if rng.random() < 0.45:
                b += "A"
            if rng.random() < 0.5:
                b += "B"
            b = b or "."
            run = rng.randint(4, 50)
        out.append("%d %s" % (run, b))
        total += run
    with open(path, "w") as f:
        f.write("\n".join(out) + "\n")


def run(exe, replay, frames, interp, log, extra=()):
    cmd = [exe, "--headless", "--frames", str(frames), "--replay", replay, "--ramlog", log, "-v"] + list(extra)
    if interp:
        cmd.append("--interp")
    p = subprocess.run(cmd, capture_output=True, text=True)
    return p.returncode, p.stderr


def compare(a, b):
    la, lb = open(a).read().splitlines(), open(b).read().splitlines()
    for i, (x, y) in enumerate(zip(la, lb)):
        if x != y:
            return i + 1, x, y
    if len(la) != len(lb):
        return min(len(la), len(lb)) + 1, "len %d" % len(la), "len %d" % len(lb)
    return None


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--exe", default=os.path.join(ROOT, "build", "cmake", "megaman.exe"))
    ap.add_argument("--frames", type=int, default=10000)
    ap.add_argument("--random", type=int, nargs="*", default=None, help="random replay seeds")
    ap.add_argument("--coverage", default=None, help="also merge interpreter coverage into this file")
    ap.add_argument("--poke", action="append", default=[], help="ADDR=VAL forced every frame (both runs)")
    ap.add_argument("replays", nargs="*")
    args = ap.parse_args()

    tmp = tempfile.mkdtemp(prefix="mmdiff")
    replays = list(args.replays)
    for seed in args.random or []:
        p = os.path.join(tmp, "random_%d.txt" % seed)
        random_replay(seed, args.frames, p)
        replays.append(p)

    failed = 0
    for rp in replays:
        la, lb = os.path.join(tmp, "a.log"), os.path.join(tmp, "b.log")
        pokes = [x for p in args.poke for x in ("--poke", p)]
        rc1, err1 = run(args.exe, rp, args.frames, False, la, pokes)
        extra = (["--coverage", args.coverage] if args.coverage else []) + pokes
        rc2, err2 = run(args.exe, rp, args.frames, True, lb, extra)
        stats = [l for l in err1.splitlines() if l.startswith("dispatch calls") or "fallback" in l]
        d = compare(la, lb)
        name = os.path.basename(rp)
        if rc1 != 0 or rc2 != 0:
            print("%s: CRASH (rc %d / %d)\n%s\n%s" % (name, rc1, rc2, err1[-2000:], err2[-2000:]))
            failed += 1
        elif d:
            print("%s: DIVERGED at frame %d: %s vs %s" % (name, d[0], d[1], d[2]))
            failed += 1
        else:
            print("%s: identical over %d frames" % (name, args.frames))
        for l in stats[:12]:
            print("   ", l)
    sys.exit(1 if failed else 0)


if __name__ == "__main__":
    main()
