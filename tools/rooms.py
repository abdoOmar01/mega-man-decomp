"""The maps of Mega Man.

A stage is one long row of screens, 256x240 pixels each. It is cut into rooms: the camera
only moves inside the present one, and slides to the next through one of the exits.
The four Wily stages are the second part of the first four banks.

  bank = stage % 6
  $8C00 screen -> layout, $8C30 layout -> pointer to 8 columns of 8 blocks (the last row is
  half hidden), $8000 block -> 4 squares of 16x16 pixels (upper left, lower left, upper right,
  lower right): b0-5 * 4 = first of 4 tiles, b6-7 = floor, ladder...; $8300 block -> colours, 2 bits for
  each square (upper left, upper right, lower left, lower right)
  $8C71 room -> b0-4 screens - 1, b5-7 exits

  python tools/rooms.py             list the rooms
"""
import os
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from rom import Rom  # noqa: E402

STAGES = "Cut Man", "Ice Man", "Bomb Man", "Fire Man", "Elec Man", "Guts Man", "Wily 1", "Wily 2", "Wily 3", "Wily 4"
SCREENS = 0x30                  # at most, per bank
KINDS = 0xCD46                  # b6-7 of a square, stage * 4 + these -> what it is
AIR, LADDER = 0, 2
START = 0xC2EB                  # stage -> first screen


class Room:
    def __init__(self, stage, number, first, last, exits):
        self.stage, self.number, self.first, self.last, self.exits = stage, number, first, last, exits

    @property
    def screens(self):
        return self.last - self.first + 1

    def __repr__(self):
        return "%s room %d: screens %d-%d, exits %X" % (STAGES[self.stage], self.number, self.first, self.last, self.exits)


def layout(rom, bank, screen):
    """-> 8 rows of 8 blocks"""
    p = rom.word(bank, 0x8C30 + 2 * rom.byte(bank, 0x8C00 + screen))
    return [[rom.byte(bank, p + x * 8 + y) for x in range(8)] for y in range(8)]


def rooms_of(rom, stage):
    bank, out, first, number = stage % 6, [], 0, 0
    begin = rom.byte(7, START + stage)
    end = rom.byte(7, START + stage + 6) if stage < 4 else 99
    while first < end:
        b = rom.byte(bank, 0x8C71 + number)
        room = Room(stage, number, first, first + (b & 31), b >> 5)
        if first >= begin:
            out.append(room)
            if not room.exits:          # the room of the last boss
                break
        first, number = room.last + 1, number + 1
    return out


def all_rooms(rom):
    return [r for s in range(10) for r in rooms_of(rom, s)]


def squares(rom, stage, screen):
    """-> 15 rows of 16 kinds: 0 air, 2 ladder, 3 deadly, others solid"""
    bank, blocks = stage % 6, layout(rom, stage % 6, screen)
    return [[rom.byte(7, KINDS + stage * 4 + (rom.byte(bank, 0x8000 + blocks[y // 2][x // 2] * 4 + x % 2 * 2 + y % 2) >> 6)) for x in range(16)]
            for y in range(15)]


def standing(rom, stage, screen):
    """places for Mega Man: x, y"""
    s = squares(rom, stage, screen)
    return [(x * 16 + 8, y * 16 - 12) for y in range(3, 14) for x in range(1, 15)
            if s[y][x] not in (AIR, 3) and s[y - 1][x] == s[y - 2][x] == AIR]


if __name__ == "__main__":
    for r in all_rooms(Rom()):
        print(r)
