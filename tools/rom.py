"""iNES ROM loader for Mega Man (USA), mapper 2 (UxROM).

Code locations are (bank, address). Banks are 16 KB; bank 7 is always at $C000-$FFFF.
The graphics are among the data in the banks: the cartridge has RAM for them.
"""
import glob
import hashlib
import os

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
EXPECTED_SHA1 = "2f88381557339a14c20428455f6991c1eb902c99"
BANK_SIZE = 0x4000
FIXED_BANK = 7


def find_rom():
    """the right ROM in the project folder, whatever its name; else any"""
    files = sorted(glob.glob(os.path.join(glob.escape(ROOT), "*.nes")))
    for p in files:
        with open(p, "rb") as f:
            if hashlib.sha1(f.read()).hexdigest() == EXPECTED_SHA1:
                return p
    return files[0] if files else os.path.join(ROOT, "megaman.nes")


DEFAULT_ROM = find_rom()


class Rom:
    def __init__(self, path=DEFAULT_ROM):
        with open(path, "rb") as f:
            data = f.read()
        if data[:4] != b"NES\x1a":
            raise ValueError("not an iNES file")
        self.sha1 = hashlib.sha1(data).hexdigest()
        self.mapper = (data[6] >> 4) | (data[7] & 0xF0)
        self.prg = data[16:16 + data[4] * BANK_SIZE]
        self.chr_size = data[5] * 0x2000
        self.prg_banks = len(self.prg) // BANK_SIZE
        self.banks = [self.prg[i * BANK_SIZE:(i + 1) * BANK_SIZE] for i in range(self.prg_banks)]

    def check(self):
        wrong = ""
        if self.sha1 != EXPECTED_SHA1:
            wrong = "\nThis is a different ROM (SHA-1 %s).\nOnly the one with SHA-1 %s works: all code addresses belong to it." % (
                self.sha1, EXPECTED_SHA1)
        if (self.mapper, len(self.prg), self.chr_size) != (2, 0x20000, 0):
            raise SystemExit("not a Mega Man ROM (need UxROM, 128 KB PRG, no CHR)" + wrong)
        if wrong:
            raise SystemExit(wrong.strip())

    def byte(self, bank, addr):
        """Byte at a CPU address; `bank` is the one mapped at $8000."""
        if addr >= 0xC000:
            return self.prg[FIXED_BANK * BANK_SIZE + addr - 0xC000]
        if addr >= 0x8000:
            return self.prg[bank * BANK_SIZE + (addr & 0x3FFF)]
        raise ValueError("not ROM: %04X" % addr)

    def word(self, bank, addr):
        return self.byte(bank, addr) | (self.byte(bank, addr + 1) << 8)

    def vectors(self):
        return {
            "nmi": self.word(FIXED_BANK, 0xFFFA),
            "reset": self.word(FIXED_BANK, 0xFFFC),
            "irq": self.word(FIXED_BANK, 0xFFFE),
        }


def emit_rom_c(rom, path):
    """Write the ROM as a C array (generated at build time, never committed)."""
    os.makedirs(os.path.dirname(path) or ".", exist_ok=True)
    with open(path, "w") as f:
        f.write("/* generated from the user's ROM by tools/rom.py - do not commit */\n#include \"nes.h\"\n")
        f.write("const uint8_t prg_rom[%d] = {\n" % len(rom.prg))
        for i in range(0, len(rom.prg), 32):
            f.write(",".join(str(b) for b in rom.prg[i:i + 32]) + ",\n")
        f.write("};\n")


if __name__ == "__main__":
    import sys
    r = Rom(sys.argv[2] if len(sys.argv) > 2 else DEFAULT_ROM)
    r.check()
    if len(sys.argv) > 1:
        emit_rom_c(r, sys.argv[1])
    else:
        print("sha1", r.sha1, "mapper", r.mapper, "prg banks", r.prg_banks)
        print({k: "%04X" % v for k, v in r.vectors().items()})
