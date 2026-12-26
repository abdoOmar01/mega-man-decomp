"""Plays every screen of all stages with random buttons, bosses included.

  python tools/explore.py [--seeds N] [--frames N] [--seed0 N] [--stages 0,8] [--diff | --verify | --wide N]

Without --diff the interpreter runs and merges what it executes into tests/coverage.txt.
With --diff recompiled code and interpreter must give the same log in every run.
With --verify every call of a C function in src/ is compared with the original.
With --wide N a smooth picture of this width is played: reports crashes, late frames, too many enemies
and places where the middle of it differs from the original picture. (Only in runs from the beginning
of a room: the game draws the background while walking, so elsewhere a piece of it is missing. The
weapon menu does not count.)
"""
import argparse
import collections
import concurrent.futures
import os
import random
import re
import subprocess
import sys
import tempfile

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import regress  # noqa: E402
import rooms  # noqa: E402
from rom import ROOT, Rom  # noqa: E402

EXE = os.path.join(ROOT, "build", "cmake", "megaman.exe")
STATE = os.path.join(ROOT, "build", "play", "start.state")
CHOSEN = 424                    # frame of the save state, in the choice of the stage
BEGIN = 1080                    # frame when the player can move
JOBS = max(1, (os.cpu_count() or 2) - 2)
LIMIT = 40                      # seconds for one run; longer = the game hangs
MENU = re.compile(r"room, (128|144|160|176|192|208),(48|64|80|96|112|128|144|160|176)$")        # the last wrong part of the picture
LANDED = 1046                   # frame after the beam that brings him, and before he can die where it ends
EXITS = {4: 1, 1: 2, 2: 3}      # b5-7 of the room -> direction in $26
ROM = Rom()

Spot = collections.namedtuple("Spot", "stage room screen last exits")


def spots(stages=""):
    """every screen"""
    return [Spot(r.stage, r.number, s, s == r.last, r.exits) for r in rooms.all_rooms(ROM) for s in range(r.first, r.last + 1)
            if not stages or str(r.stage) in stages.split(",")]


def entrance(spot):
    """is it where the room begins? Only there everything is as the game would have it"""
    return next(r.first for r in rooms.rooms_of(ROM, spot.stage) if r.number == spot.room) == spot.screen


def prepare():
    """A save state just before a stage is chosen. It belongs to this exe."""
    os.makedirs(os.path.dirname(STATE), exist_ok=True)
    if os.path.exists(STATE) and os.path.getmtime(STATE) > os.path.getmtime(EXE):
        return
    subprocess.run([EXE, "--headless", "--replay", os.path.join(ROOT, "tests", "replays", "start.txt"), "--save-at", str(CHOSEN), STATE,
                    "--frames", str(CHOSEN + 1)], check=True, capture_output=True)


def buttons(rng, frames):
    """walking, jumping, shooting, ladders, the weapon menu (start), pause (select)"""
    lines, n = ["%d ." % (CHOSEN + 1), "8 S", "%d ." % (BEGIN - CHOSEN - 9)], 0
    ahead = rng.choice("RRRL")
    while n < frames:
        move = rng.choice([ahead, ahead, ahead, "R", "L", "", "U", "D"])
        for _ in range(rng.randint(1, 5)):
            press = rng.choice(["", "A", "A", "B", "B", "AB", "S" if rng.random() < .08 else "", "s" if rng.random() < .03 else ""])
            for k, b in ((rng.randint(2, 40), move + press), (rng.randint(1, 10), move)):
                lines.append("%d %s" % (k, b or "."))
                n += k
    return "\n".join(lines) + "\n"


def start(spot, rng, frames, base, leave=None):
    """-> arguments for a run that begins on this screen. leave: at once to the next room"""
    with open(base + ".txt", "w") as f:
        f.write(buttons(rng, frames))
    first = next(r.first for r in rooms.rooms_of(ROM, spot.stage) if r.number == spot.room)
    cmd = [EXE, "--headless", "--load", STATE, "--replay", base + ".txt", "--frames", str(BEGIN + frames),
           "--room", "%d:%d:%d" % (spot.stage, spot.room, spot.screen - first)]

    def poke(address, value, begin=BEGIN, end=BEGIN):
        cmd.extend(["--poke", "%X=%X@%d-%d" % (address, value, begin, end)])
    x, y = rng.choice(rooms.standing(ROM, spot.stage, spot.screen) or [(128, 128)])
    poke(0x480, x, LANDED)                      # at once: many rooms have nothing to stand on where he lands
    poke(0x600, y, LANDED)
    poke(0x5F, rng.choice([0, 0, 1, 2, 3, 4, 5, 6, 7]))
    for weapon in range(0x6B, 0x72):
        poke(weapon, 0x1C)
    if rng.random() < .8:
        poke(0x6A, 0x1C, 0, 999999)             # health
    if leave is None:
        leave = rng.random() < .3
    if leave and spot.last and spot.exits in EXITS:
        poke(0x1A, 0, BEGIN + 5, BEGIN + 5)
        poke(0x420, 0x50, BEGIN + 5, BEGIN + 5)     # climbs, which is a condition for the way up
        poke(0x26, EXITS[spot.exits], BEGIN + 5, BEGIN + 5)
    return cmd


def call(cmd):
    try:
        return subprocess.run(cmd, capture_output=True, text=True, timeout=LIMIT)
    except subprocess.TimeoutExpired:
        return subprocess.CompletedProcess(cmd, 1, "", "HANGS after %d s: %s" % (LIMIT, " ".join(cmd)))


def run(spot, seed, frames, folder, a):
    rng = random.Random("%s %d" % (tuple(spot), seed))
    base = os.path.join(folder, "%d_%d_%d_%d" % (spot.stage, spot.room, spot.screen, seed))
    cmd = start(spot, rng, frames, base) + ["-v"]
    out = {}
    if a.wide:
        p = call(cmd + ["--smooth", "--wide-check", "--width", str(a.wide)])
        m = re.search(r"rooms: (\d+) frames, (\d+) late, (\d+) times", p.stderr)
        out["where"] = [l for l in re.findall(r"wide-check (.*)", p.stderr) if entrance(spot) and not MENU.search(l)]
        out["wide"] = (tuple(map(int, m.groups())) if m else (0, 0, 0)) + (len(out["where"]),)
    elif a.verify:
        p = call(cmd + ["--verify", "--scramble", "--verify-waits", "200"])
        out["verify"] = p.stderr
        if "\nverify " in p.stderr:
            p.returncode = 0
    elif a.diff:
        logs = []
        for mode in ("--original", "--interp"):
            log = base + mode + ".log"
            p = call(cmd + [mode, "--ramlog", log])
            if p.returncode:
                break
            logs.append(open(log).read().splitlines())
            os.remove(log)
            if mode == "--original":
                out["misses"] = re.findall(r"  fallback (\d+:\w+)", p.stderr)
        if len(logs) == 2 and logs[0] != logs[1]:
            out["differs"] = next((x.split()[0] for x, y in zip(*logs) if x != y), "length")
    else:
        p = call(cmd + ["--interp", "--coverage", base + ".cov"])
        if os.path.exists(base + ".cov"):
            out["cov"] = set(open(base + ".cov").read().splitlines())
            os.remove(base + ".cov")
    out["err"] = p.stderr if p.returncode else None
    os.remove(base + ".txt")
    return spot, seed, out


def merge(lines):
    path = os.path.join(ROOT, "tests", "coverage.txt")
    old = set(open(path).read().splitlines()) if os.path.exists(path) else set()
    lines |= old
    with open(path, "w", newline="\n") as f:
        f.write("\n".join(sorted(lines, key=lambda l: (int(l.split()[1]), l.split()[2], l.split()[0]))) + "\n")
    print("coverage: %d lines, %d new" % (len(lines), len(lines) - len(old)))


def name(spot):
    return "%d:%d/%d" % (spot.stage, spot.room, spot.screen)


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--seeds", type=int, default=2)
    ap.add_argument("--seed0", type=int, default=0)
    ap.add_argument("--frames", type=int, default=1200)
    ap.add_argument("--stages", default="", help="for example 0,8")
    ap.add_argument("--jobs", type=int, default=JOBS)
    ap.add_argument("--diff", action="store_true")
    ap.add_argument("--verify", action="store_true")
    ap.add_argument("--wide", type=int)
    a = ap.parse_args()
    prepare()
    cov, misses, bad, wide, total = set(), collections.Counter(), 0, [], {}
    with tempfile.TemporaryDirectory() as folder, concurrent.futures.ThreadPoolExecutor(a.jobs) as pool:
        jobs = [pool.submit(run, s, a.seed0 + n, a.frames, folder, a) for s in spots(a.stages) for n in range(a.seeds)]
        for j in concurrent.futures.as_completed(jobs):
            spot, seed, out = j.result()
            if out["err"]:
                print("CRASH %s seed %d: %s" % (name(spot), seed, " / ".join(out["err"].strip().splitlines()[-6:])))
                bad += 1
            if "differs" in out:
                print("DIFFERS %s seed %d from %s" % (name(spot), seed, out["differs"]))
                bad += 1
            if a.verify:
                wrong = regress.verify_stats(out["verify"], total)
                bad += bool(wrong)
                for l in wrong:
                    print("%s seed %d %s" % (name(spot), seed, l))
            if a.wide:
                wide.append((out["wide"], name(spot), seed, out["where"]))
            cov |= out.get("cov", set())
            misses.update(out.get("misses", ()))
    print("%d runs, %d bad" % (len(jobs), bad))
    if a.verify:
        regress.print_stats(total)
    elif a.wide:
        print("%d frames in rooms, %d late, %d times too many enemies, %d pictures differ" % tuple(sum(w[0][i] for w in wide) for i in range(4)))
        for i, what in ((1, "late"), (2, "too many enemies"), (3, "different")):
            worst = [w for w in sorted(wide, key=lambda w: -w[0][i])[:12] if w[0][i]]
            if worst:
                print("most %s:" % what, *("%s seed %d: %d," % (w[1], w[2], w[0][i]) for w in worst))
        for w in [w for w in sorted(wide, key=lambda w: -w[0][3])[:12] if w[0][3]]:
            print("  %s seed %d: %s" % (w[1], w[2], " | ".join(w[3][:2])))
    elif a.diff:
        print("%d places fell back to the interpreter:" % len(misses), *[m for m, _ in misses.most_common(40)])
    else:
        merge(cov)
    sys.exit(bool(bad))


if __name__ == "__main__":
    main()
