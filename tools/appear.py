#!/usr/bin/env python3
"""Do enemies appear suddenly in the middle of the wide picture? They should come in at its edges.

  python tools/appear.py [--width N] [--step N] [--seed N] [--original] [--jobs N]

Plays all rooms from their beginning with random buttons and looks for objects that are first drawn well inside the picture and
not beside another one (from which a shot or an item may come). What is left are mostly shots and
explosions (age 1 or 2: frames since they exist), enemies that climb out of the ground, and rooms that
were just entered.
"""
import argparse
import collections
import concurrent.futures
import os
import random
import subprocess
import sys
import tempfile

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import explore  # noqa: E402

FRAMES = 900
FIRST_ENEMY = 16
HELPER = "32"           # never seen, stays when a room is left
INSIDE = 18             # pixels
HIDDEN = 8              # frames it was not drawn: less is a kind of blinking
BESIDE = 40             # pixels
NEW_ROOM = 25           # frames after a room was entered


def play(spot, a, folder):
    base = os.path.join(folder, "%d_%d" % (spot.stage, spot.screen))
    cmd = explore.start(spot, random.Random("%s %d" % (tuple(spot), a.seed)), FRAMES, base, leave=False)
    begin = explore.BEGIN
    p = subprocess.run(cmd + (["--exact", "--width", "258"] if a.original else ["--smooth", "--width", str(a.width)]) + ["--sprite-log", base + ".log"],
                       capture_output=True, text=True)
    if p.returncode:
        sys.exit("%s: exit code %d\n%s" % (spot, p.returncode, p.stderr[-500:]))
    known, found, empty = {}, [], 0
    for line in open(base + ".log"):
        frame, *objects = line.split()
        frame, now = int(frame), {}
        for o in objects:
            slot, kind, counts, place, wanted = o.split(":")
            now[int(slot)] = (kind, int(counts.split("/")[0])) + tuple(map(int, place.split(","))) + (wanted == "1",)
        if not any(slot >= FIRST_ENEMY and o[0] != HELPER for slot, o in now.items()) or not any(o[1] for o in now.values()):
            empty = frame           # (nothing at all is drawn while the weapon menu is open)
        for slot, (kind, drawn, inside, left, top, wanted) in now.items():
            if slot < FIRST_ENEMY:
                continue
            old = known.get(slot)
            if not old or old["last"] != frame - 1:
                old = known[slot] = {"born": frame, "drawn": -99}
            if drawn and frame - old["drawn"] > HIDDEN and inside > INSIDE and frame > begin + 60 and frame - empty > NEW_ROOM:
                others = [abs(o[3] - left) + abs(o[4] - top) for s, o in now.items() if s != slot and o[1]]
                if min(others, default=999) > BESIDE:
                    found.append((kind, frame, frame - old["born"], left, top))
            if drawn or (not wanted and frame - old["born"] > 1):   # or the game hides it, such as the blocks that come and go (new ones are not marked yet)
                old["drawn"] = frame
            old["last"] = frame
    os.remove(base + ".log")
    return spot, found


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--width", type=int, default=426)
    ap.add_argument("--step", type=int, default=1, help="every n-th screen")
    ap.add_argument("--seed", type=int, default=0)
    ap.add_argument("--original", action="store_true", help="as on the NES (almost: 258 pixels, since nothing is logged at 256), to compare")
    ap.add_argument("--jobs", type=int, default=explore.JOBS)
    a = ap.parse_args()
    explore.prepare()
    which = [s for s in explore.spots() if explore.entrance(s)][::a.step]
    kinds = collections.defaultdict(list)
    with tempfile.TemporaryDirectory() as folder, concurrent.futures.ThreadPoolExecutor(a.jobs) as pool:
        for spot, found in pool.map(lambda s: play(s, a, folder), which):
            for kind, *rest in found:
                kinds[kind].append((spot, rest))
    late = sum(1 for l in kinds.values() for _, (_, age, _, _) in l if age > 2)
    print("%d rooms, %d sudden appearances, %d of them not newly created" % (len(which), sum(map(len, kinds.values())), late))
    for kind, l in sorted(kinds.items(), key=lambda k: -len(k[1])):
        print("  %s %4d " % (kind, len(l)), "; ".join("%s frame %d age %d at %d,%d" % ((explore.name(s),) + tuple(r)) for s, r in l[:3]))


if __name__ == "__main__":
    main()
