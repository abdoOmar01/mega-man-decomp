#!/usr/bin/env python3
"""Do enemies appear suddenly in the middle of the wide picture? They should come in at its edges.

  python tools/appear.py [--width N] [--step N] [--seed N] [--original] [--starts] [--jobs N]

Plays all rooms from their beginning with random buttons, and all stages as the game itself begins them (also where it
goes on after a death), and looks for objects that are first drawn well inside the picture:

  enemies of the stage   all count but those that are there when a room is entered. The ones that are left should be
                         those that climb out of the ground, drop from the top or come and go, as on the NES
  others                 shots, items and explosions (age 1 or 2: frames since they exist), if they are not beside
                         another object from which they may come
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
AGAIN = 25              # frames after nothing was there
PLACES = "the beginning", "the first place after a death", "the second place after a death"

Start = collections.namedtuple("Start", "stage place")      # as the game begins it


def name(s):
    return "%d from %s" % s._replace(place=PLACES[s.place]) if isinstance(s, Start) else explore.name(s)


def command(s, a, base):
    """-> arguments"""
    rng = random.Random("%s %d" % (tuple(s), a.seed))
    if not isinstance(s, Start):
        return explore.start(s, rng, FRAMES, base, leave=False)
    with open(base + ".txt", "w") as f:
        f.write(explore.buttons(rng, FRAMES))
    return [explore.EXE, "--headless", "--load", explore.STATE, "--replay", base + ".txt", "--frames", str(explore.BEGIN + FRAMES),
            "--stage", "%d:%d" % s, "--poke", "6A=1C"]


def play(s, a, folder):
    base = os.path.join(folder, "_".join(map(str, (type(s).__name__,) + tuple(s))))
    p = subprocess.run(command(s, a, base) + (["--exact", "--width", "258"] if a.original else ["--smooth", "--width", str(a.width)]) + ["--sprite-log", base + ".log"],
                       capture_output=True, text=True)
    if p.returncode:
        sys.exit("%s: exit code %d\n%s" % (name(s), p.returncode, p.stderr[-500:]))
    blank = 0
    begin = 0 if isinstance(s, Start) else explore.BEGIN + 60
    known, found, empty, rooms, entered = {}, [], 0, 0, 0
    for line in open(base + ".log"):
        frame, *objects = line.split()
        frame, entrances = map(int, frame.split("/"))
        now = {}
        for o in objects:
            slot, kind, counts, place, wanted, of_stage = o.split(":")
            now[int(slot)] = (kind, int(counts.split("/")[0])) + tuple(map(int, place.split(","))) + (wanted == "1", of_stage == "1")
        if not any(o[1] for o in now.values()):
            empty = blank = frame               # nothing at all is drawn: the weapon menu is open
        if not any(slot >= FIRST_ENEMY and o[0] != HELPER for slot, o in now.items()):
            empty = frame
        if entrances != rooms:
            rooms, entered = entrances, frame
        for slot, (kind, drawn, inside, left, top, wanted, of_stage) in now.items():
            if slot < FIRST_ENEMY:
                continue
            old = known.get(slot)
            if not old or old["last"] != frame - 1:
                old = known[slot] = {"born": frame, "drawn": -99}
            if drawn and frame - old["drawn"] > HIDDEN and inside > INSIDE and frame > begin:
                others = [abs(o[3] - left) + abs(o[4] - top) for i, o in now.items() if i != slot and o[1]]
                if old["born"] - entered > 1 and frame - blank > 1 if of_stage else frame - empty > AGAIN and min(others, default=999) > BESIDE:
                    found.append((kind, of_stage, frame, frame - old["born"], left, top))
            if drawn or (not wanted and frame - old["born"] > 1):   # or the game hides it, such as the blocks that come and go (new ones are not marked yet)
                old["drawn"] = frame
            old["last"] = frame
    os.remove(base + ".log")
    return s, found


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--width", type=int, default=426)
    ap.add_argument("--step", type=int, default=1, help="every n-th room")
    ap.add_argument("--seed", type=int, default=0)
    ap.add_argument("--original", action="store_true", help="as on the NES (almost: 258 pixels, since nothing is logged at 256), to compare")
    ap.add_argument("--starts", action="store_true", help="only the beginnings of the stages")
    ap.add_argument("--jobs", type=int, default=explore.JOBS)
    a = ap.parse_args()
    explore.prepare()
    which = [Start(s, p) for s in range(10) for p in range(3)]
    if not a.starts:
        which += [s for s in explore.spots() if explore.entrance(s)][::a.step]
    kinds = collections.defaultdict(list)
    with tempfile.TemporaryDirectory() as folder, concurrent.futures.ThreadPoolExecutor(a.jobs) as pool:
        for s, found in pool.map(lambda s: play(s, a, folder), which):
            for kind, of_stage, *rest in found:
                kinds[not of_stage, kind].append((s, rest))
    for other, what in enumerate(("enemies of the stage", "others")):
        lists = {k: l for (o, k), l in kinds.items() if o == other}
        late = sum(1 for l in lists.values() for _, (_, age, _, _) in l if age > 2)
        print("%s: %d sudden appearances in %d rooms, %d of them not newly created" % (what, sum(map(len, lists.values())), len(which), late))
        for kind, l in sorted(lists.items(), key=lambda k: -len(k[1])):
            print("  %s %4d " % (kind, len(l)), "; ".join("%s frame %d age %d at %d,%d" % ((name(s),) + tuple(r)) for s, r in l[:3]))


if __name__ == "__main__":
    main()
