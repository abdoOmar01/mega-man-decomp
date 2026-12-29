# Mega Man Decompilation

An unofficial decompilation of the NES game *Mega Man* (USA) that runs as a native Windows program, in true
widescreen, at a steady 60 frames per second and without flicker.

| | |
|---|---|
| ![Cut Man's stage](docs/screenshots/cut.png) | ![Ice Man's stage with palm trees of ice](docs/screenshots/ice.png) |
| ![Bomb Man's stage](docs/screenshots/bomb.png) | ![Fire Man's stage above the lava](docs/screenshots/fire.png) |
| ![Elec Man's tower](docs/screenshots/elec.png) | ![Guts Man's stage in the mountains](docs/screenshots/guts.png) |
| ![Inside the first Wily stage](docs/screenshots/wily.png) | ![The second Wily stage](docs/screenshots/sky.png) |
| ![The Yellow Devil](docs/screenshots/devil.png) | ![Wily's last machine](docs/screenshots/machine.png) |

**You need your own copy of the ROM.** There is no ROM and no game data in this repository, and the game cannot be
built without it. A finished exe contains data from your ROM, so please don't share it.

> **State of the project:** the game is playable from the title to the last boss in widescreen. It was checked with
> automatic play, not yet by a person from beginning to end. See [State](#state). With `aspect = original` and
> `smooth = no` you get the picture and timing of the NES.

## Building

You need [MSYS2](https://www.msys2.org/) with these packages, in its UCRT64 shell:

```sh
pacman -S mingw-w64-ucrt-x86_64-{gcc,cmake,ninja,pkgconf,SDL2,python,python-yaml,python-numpy}
```

Put the ROM into this folder, under any name that ends in `.nes`. Only this version works,
because every address in the code belongs to it: SHA-1 `2f88381557339a14c20428455f6991c1eb902c99`.

```sh
cmake -B build/release -G Ninja
cmake --build build/release
```

The game is `build/release/megaman.exe`. It is a single file that needs nothing else.

## Playing

| | Keyboard | Gamepad |
|---|---|---|
| Move | Arrow keys | D-pad, left stick |
| A (jump) | X | A |
| B (shoot) | Z | B, X |
| Start | Enter | Start |
| Select | Right Shift, Backspace | Back |
| Full screen | F11, Alt+Enter | |
| Quick save, load | F5, F7 | |
| Quit | Esc | |

The first start writes `megaman.ini` next to the exe, with all settings explained: keys, picture shape, volume.

## How it works

1. `tools/recomp.py` translates the 6502 machine code in the ROM into C (`gen/`, never committed).
2. `runtime/` is the machine around it: processor state, picture, sound, input, quick save. Code that was never
   translated still runs, in a small interpreter.
3. `runtime/wide.c` draws the wide picture. It does not stretch or guess from the finished picture: it reads the map
   from the ROM and collects every sprite before the game throws away what does not fit.
4. `tools/scenery.py` fills the space beside rooms that are only one NES screen wide, which most are. It picks columns
   of the same stage that fit next to the room; `config/scenery.yaml` changes single rooms.
5. `src/` is for readable C in place of translated functions. So far that is only the one that reads the gamepads.

`config/megaman.yaml` holds names, entry points and the places where the wide picture steps into the game's code.

## How it is checked

The console version is made with `cmake -B build/cmake -G Ninja -DWIN32_GUI=OFF` and `cmake --build build/cmake`.

```sh
python tools/asm.py                  # does the disassembly still build the same ROM?
python tools/regress.py --diff       # 12 fixed cases against stored logs and the interpreter
python tools/regress.py --verify     # ...every call of a C function against the original
python tools/explore.py --diff       # random play from all 209 screens, against the interpreter
python tools/explore.py --wide 426   # ...in widescreen: crashes, late frames, differences from the NES picture
python tools/flicker.py              # does an object vanish for a moment?
python tools/appear.py               # does an enemy appear in the middle of the picture? Also at the real beginning of each stage
```

`megaman.exe --room STAGE:ROOM` starts in any room (`tools/rooms.py` lists them), as if you came in from the left.
`--stage STAGE[:PLACE]` starts a stage exactly as the game does, or (place 1 and 2) as after a death. `--wide-check` compares the middle
of the wide picture with the original one.

## State

| Part | State |
|---|---|
| Playable game | done, with the ending |
| 60 FPS, no flicker | done; one late frame in 600,000 and no lost object in random play from all screens |
| Rooms, enemies and bosses in widescreen | done, up to 640 pixels (8:3) |
| Scenery beside narrow rooms | done, chosen by a program and looked over once |
| Readable C, editable maps and graphics | not planned yet |

What differs from the NES in widescreen:

- Enemies wake up earlier, because more of the room is visible, and shots fly to the edge of the wide picture.
- When a stage begins, all enemies in the picture are there before Mega Man arrives. Those that fly in from the side start
  behind the edge.
- In rooms you enter from above or below, the enemies come when the picture stands still, as on the NES.
- With very wide pictures there can be more than 16 enemies; the last ones then come a little later.
- In the last fight the grid beside the room takes on the colors of Wily's machine.

The same runtime also drives the [MOTHER](https://github.com/abdoOmar01/maternal-decomp),
[MetaFight](https://github.com/abdoOmar01/meta-fight-decomp) and
[Kirby's Adventure](https://github.com/abdoOmar01/star-rod-decomp) decompilations.

## Legal

This is a fan project for study and for playing a game you own. It is not connected with Capcom.
*Mega Man* and everything in it belong to their owners.
