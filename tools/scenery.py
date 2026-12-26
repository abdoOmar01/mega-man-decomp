"""Scenery beside rooms that are narrower than the wide picture.  scenery.py OUT.c ROM

Next to the first and last column of blocks of a room come other whole columns of the same stage. They
are chosen so that blocks are neighbours that also are neighbours somewhere in the real map, without
ladders, spikes and doors, which would look like a way. config/scenery.yaml changes single rooms.
"""
import os
import sys

import numpy as np
import yaml

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import rooms  # noqa: E402
from rom import ROOT, Rom  # noqa: E402

COLUMNS = 6                     # on each side: enough for 640 pixels
SCREENS, ROOMS = 0x30, 0x30
OTHER_COLORS = 0x9F02           # bank 5: stage -> from the screen after this one the background has other colors
STRANGE, SAME, KNOWN = 4.0, 0.6, 0.0    # neighbours that never are, that are the same block, that are known
LADDER, SPIKES, DOOR = 6.0, 6.0, 12.0
JUMP, AGAIN = 0.25, 0.5         # not the next column of the map; the same column again
ROWS = np.array([1, 1, 1, 1, 1, 1, 1, .5])      # the last one is half hidden


class Part:
    """rooms of a stage that have the same colors"""
    def __init__(self, rom, stage, members):
        self.columns, self.runs, self.start = [], [], {}
        bank = stage % 6
        for r in members:
            if not self.runs or self.runs[-1][1] != r.first - 1 or not joined:
                self.runs.append([r.first, r.last, len(self.columns)])
            self.runs[-1][1] = r.last
            joined = r.exits == 1
            for screen in range(r.first, r.last + 1):
                self.start[screen] = len(self.columns)
                blocks = rooms.layout(rom, bank, screen)
                self.columns += [[blocks[y][x] for y in range(8)] for x in range(8)]
        self.columns = np.array(self.columns)
        n = len(self.columns)
        begins = {run[2] for run in self.runs}
        self.next = [i + 1 if i + 1 < n and i + 1 not in begins else -1 for i in range(n)]
        known = np.zeros((256, 256), bool)
        for i, j in enumerate(self.next):
            if j >= 0:
                known[self.columns[i], self.columns[j]] = True
        pair = np.where(known, KNOWN, STRANGE)
        same = np.arange(256)
        pair[same, same] = np.where(known[same, same], KNOWN, SAME)
        # cost of column j to the right of column i
        self.right = (pair[self.columns[:, None, :], self.columns[None, :, :]] * ROWS).sum(2) + JUMP
        for i, j in enumerate(self.next):
            if j >= 0:
                self.right[i, j] -= JUMP
        for i in range(n):
            self.right[i][(self.columns == self.columns[i]).all(1)] += AGAIN
        kinds = np.array([[rom.byte(7, rooms.KINDS + stage * 4 + (rom.byte(bank, 0x8000 + b * 4 + q) >> 6)) for q in range(4)] for b in range(256)])
        ugly = (kinds == rooms.LADDER).any(1) * LADDER + (kinds == 3).any(1) * SPIKES
        self.alone = (ugly[self.columns] * ROWS).sum(1)
        for run in self.runs:           # doors are where a room with an exit to the right ends
            for r in members:
                if r.exits == 1 and run[0] <= r.last <= run[1]:
                    end = self.start[r.last] + 7
                    self.alone[end] += DOOR
                    if end + 1 < n:
                        self.alone[end + 1] += DOOR

    def beside(self, screen, side):
        """-> the columns from the room outwards"""
        at = self.start[screen] + (7 if side else 0)
        step = self.right if side else self.right.T
        cost, back = step[at] + self.alone, []
        for _ in range(COLUMNS - 1):
            whole = cost[:, None] + step
            back.append(whole.argmin(0))
            cost = whole.min(0) + self.alone
        i = int(cost.argmin())
        way = [i]
        for b in reversed(back):
            i = int(b[i])
            way.append(i)
        return [self.columns[k].tolist() for k in reversed(way)]


def parts(rom, stage):
    members = rooms.rooms_of(rom, stage)
    change = rom.byte(5, OTHER_COLORS + stage)
    groups = [[r for r in members if r.first <= change], [r for r in members if r.first > change]]
    return [Part(rom, stage, g) for g in groups if g], [g for g in groups if g]


def all_scenery(rom):
    """-> {(stage, room, side): columns}"""
    path = os.path.join(ROOT, "config", "scenery.yaml")
    changes = (yaml.safe_load(open(path)) or {}) if os.path.exists(path) else {}
    out = {}
    for stage in range(10):
        for part, members in zip(*parts(rom, stage)):
            for r in members:
                for side in (0, 1):
                    how = str(changes.get("%d:%d %s" % (stage, r.number, "right" if side else "left"), ""))
                    screen = r.last if side else r.first
                    edge = part.columns[part.start[screen] + (7 if side else 0)].tolist()
                    if how == "repeat":
                        out[stage, r.number, side] = [edge] * COLUMNS
                    elif how:           # columns of this stage: screen.column, the last one is repeated
                        ways = [[int(v) for v in w.split(".")] for w in how.split()]
                        columns = [[row[x] for row in rooms.layout(rom, stage % 6, s)] for s, x in ways]
                        out[stage, r.number, side] = (columns + [columns[-1]] * COLUMNS)[:COLUMNS]
                    else:
                        out[stage, r.number, side] = part.beside(screen, side)
    return out


def main(args):
    rom = Rom(args[1]) if len(args) > 1 else Rom()
    table = np.zeros((6, ROOMS, 2, COLUMNS, 8), int)
    for (stage, room, side), columns in all_scenery(rom).items():
        table[stage % 6, room, side] = columns
    with open(args[0], "w", newline="\n") as f:
        f.write("/* made by tools/scenery.py: bank, room, side -> columns of blocks beside it, from the room outwards */\n#include <stdint.h>\n")
        f.write("const uint8_t scenery[%d][%d][2][%d][8] = %s;\n" % (6, ROOMS, COLUMNS, str(table.tolist()).replace("[", "{").replace("]", "}").replace(" ", "")))


if __name__ == "__main__":
    main(sys.argv[1:])
