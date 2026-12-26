# Mega Man (USA) — static recompilation to a native Windows executable

The 6502 code in `Mega Man (USA).nes` is disassembled, recompiled into C, and
built with gcc into `megaman.exe`. A hand-written runtime stands in for the NES
hardware (PPU, APU, joypad, UxROM mapper). Readable hand-decompiled C can
replace generated functions one at a time (`src/`).

The ROM is only read **at build time**. The executable embeds data derived from
it, so the executable and `gen/` are for personal use; do not distribute them.
Nothing in the source tree contains ROM bytes (see `.gitignore`).

## Build (MSYS2 UCRT64 gcc, CMake, Ninja, SDL2, Python 3 + PyYAML)

```sh
export PATH=/c/msys64/ucrt64/bin:$PATH   # gcc / cmake / ninja / pkg-config
cmake -S . -B build/cmake -G Ninja -DCMAKE_C_COMPILER=gcc
cmake --build build/cmake
build/cmake/megaman.exe
```

`-DROM=path/to/rom.nes` selects another ROM file (expected SHA-1
`2f88381557339a14c20428455f6991c1eb902c99`). `-DWIN32_GUI=ON` builds without a
console window. SDL2 is linked statically, so the exe has no DLL dependencies.

Controls: arrows, **X** = A (jump), **Z** = B (shoot), **Enter** = Start,
**Right Shift / Backspace** = Select, **F5** = save state, **F7** = load
state (`megaman.sav`), **Esc** = quit. XInput/SDL game
controllers work too.

## How it works

| Piece | What it does |
|---|---|
| `tools/rom.py` | iNES loader. Emits `gen/prg_data.c` (PRG ROM as a C array) |
| `tools/m6502.py` | 6502 opcode table |
| `tools/disasm.py` | Recursive-descent analysis: functions, bank tracking, jump tables. Writes `build/asm/bank*.asm` and `build/codemap.json` |
| `tools/asm.py` | Reassembles the listings and checks they match the ROM byte for byte |
| `tools/recomp.py` | Emits `gen/bank*.c` (one C function per 6502 function), `funcs.h`, `dispatch.c` |
| `runtime/` | `cpu.c` (control flow, interpreter fallback), `ppu.c`, `apu.c`, `main.c` (SDL2, I/O, test hooks) |
| `src/` | Hand-decompiled replacements, e.g. `src/input.c` = `read_controllers` ($D58D) |
| `config/megaman.yaml` | Analysis hints: extra entries, jump tables, function names, RAM variable names (used in the listings and as `gen/symbols.h` in the generated C) |
| `runtime/state.c` | Save states, taken at instruction boundaries. Verified exact: a reload reproduces the uninterrupted run frame for frame, even when loaded in interpreter mode |
| `runtime/bot.c` | **Experimental, unfinished.** Input-search bot (`--bot`) meant to produce replays that reach bosses. Its progress score doesn't handle vertical stage sections yet |

How execution works:
- Registers, flags and RAM are globals, and every instruction keeps exact 6502 semantics and cycle counts.
- A 6502 `JSR` is a C call. The real 6502 stack is maintained, and a "shadow stack" lets `RTS` tell a normal return from unwinding or an RTS-trick jump.
- Jumps out of a function go through a trampoline, so the C stack depth always equals the number of live 6502 calls.
- A stack reset (`TXS` that discards all frames) `longjmp`s back to the top level.
- Calls into `$8000-$BFFF` from the fixed bank are dispatched on the bank mapped at runtime.
- Any address with no compiled function runs in the built-in 6502 interpreter. Correctness therefore never depends on static analysis being complete, and every fallback is counted (`-v`).

Mega Man specifics found along the way:
- Bank switching writes to the bus-conflict table at `$C000-$C007`.
- `$42` holds the current bank, and the NMI restores it after running the sound engine (`4:9000`).
- Stage data lives in bank `$31 mod 6`, so banks 0–3 contain no code.
- Object AI dispatches through a 75-entry table at `5:AA3B`.
- The sound engine uses "JSR + inline word table" dispatchers (`4:9562`), which are detected automatically.

## Testing

```sh
python tools/asm.py                  # disassembly reassembles to the exact ROM
python tools/regress.py --diff       # replays vs. golden logs AND vs. the interpreter
python tools/difftest.py --random 1 2 3 --frames 20000   # random-input differential runs
```

`--diff` runs every case twice: once as recompiled code and once with
`--interp`, which executes the original ROM code in the reference
interpreter. It requires identical per-frame RAM hashes and cycle counts. The
golden logs also contain a framebuffer hash, so runtime/PPU changes are caught.
`tests/cases.yaml` covers Cut Man's stage via a scripted replay, plus long
random-input runs in every stage (six Robot Masters + Wily 1–4), forced via
`--poke 31=<stage> --poke 6A=1C` (stage index, full health).

Useful runtime options (`megaman.exe --help`): `--interp`, `--headless`,
`--frames N`, `--replay/--record FILE`, `--ramlog`, `--ramdump`, `--wav`,
`--shot N FILE`, `--shots DIR K`, `--poke ADDR=VAL`, `--coverage FILE`, `-v`.

## Decompiling further (Phase 3)

1. Pick a function from `build/asm/bank*.asm` or `gen/bank*.c`.
2. Write `void f_<bank>_<ADDR>(void)` in `src/*.c` with the same observable
   effects: RAM, registers/flags the callers use, and the cycle total. The
   generator then skips its version.
3. Run `python tools/regress.py --diff`. A wrong rewrite shows up as a
   divergence at a specific frame. For example, swapping the pads in
   `src/input.c` is caught at frame 122.

Next targets: the main loop, object AI handlers (`5:AA3B` table), physics,
stage loading, the sound engine, and extracting level/graphics/music data into
asset files.

## Known gaps

- The tests never reached boss fights or the ending. Random input stays near the
  start of each stage. Static
  analysis already finds 100% of the instructions any test executed (7,903) with
  no runtime hints, and any code it missed would still run correctly through
  the interpreter fallback.
- PPU is scanline-based, which is enough for this game. The APU has no
  DMC/frame IRQs (the game doesn't use them) and no CPU stall on DMC fetches.
