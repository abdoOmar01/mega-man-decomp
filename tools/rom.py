"""iNES ROM loader for Mega Man (USA), mapper 2 (UxROM)."""
import hashlib
import os

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
DEFAULT_ROM = os.path.join(ROOT, "Mega Man (USA).nes")
EXPECTED_SHA1 = "2f88381557339a14c20428455f6991c1eb902c99"

BANK_SIZE = 0x4000
FIXED_BANK = 7


class Rom:
    def __init__(self, path=DEFAULT_ROM):
        data = open(path, "rb").read()
        if data[:4] != b"NES\x1a":
            raise ValueError("not an iNES file")
        self.sha1 = hashlib.sha1(data).hexdigest()
        self.prg_banks = data[4]
        self.chr_banks = data[5]
        self.mapper = (data[6] >> 4) | (data[7] & 0xF0)
        self.vertical = bool(data[6] & 1)
        prg = data[16:16 + self.prg_banks * BANK_SIZE]
        self.prg = prg
        self.banks = [prg[i * BANK_SIZE:(i + 1) * BANK_SIZE] for i in range(self.prg_banks)]

    def check(self):
        if self.sha1 != EXPECTED_SHA1:
            print("warning: ROM SHA-1 %s does not match expected %s" % (self.sha1, EXPECTED_SHA1))
        assert self.mapper == 2 and self.prg_banks == 8 and self.chr_banks == 0

    def bank_base(self, bank):
        return 0xC000 if bank == FIXED_BANK else 0x8000

    def read(self, bank, addr, n=1):
        """Read bytes at CPU address in the context of `bank` mapped at $8000."""
        if addr >= 0xC000:
            b, off = FIXED_BANK, addr - 0xC000
        elif addr >= 0x8000:
            b, off = bank, addr - 0x8000
        else:
            raise ValueError("not ROM: %04X" % addr)
        return self.banks[b][off:off + n]

    def byte(self, bank, addr):
        return self.read(bank, addr)[0]

    def word(self, bank, addr):
        d = self.read(bank, addr, 2)
        return d[0] | (d[1] << 8)

    def vectors(self):
        return {
            "nmi": self.word(FIXED_BANK, 0xFFFA),
            "reset": self.word(FIXED_BANK, 0xFFFC),
            "irq": self.word(FIXED_BANK, 0xFFFE),
        }


def emit_prg_c(rom, path):
    """Write the PRG ROM as a C array (generated at build time, never committed)."""
    os.makedirs(os.path.dirname(path) or ".", exist_ok=True)
    with open(path, "w") as f:
        f.write("/* generated from the user's ROM by tools/rom.py - do not commit */\n")
        f.write("#include <stdint.h>\nconst uint8_t prg_rom[8 * 0x4000] = {\n")
        prg = rom.prg
        for i in range(0, len(prg), 32):
            f.write(",".join(str(b) for b in prg[i:i + 32]) + ",\n")
        f.write("};\n")


if __name__ == "__main__":
    import sys
    if len(sys.argv) == 4 and sys.argv[1] == "--emit-prg":
        r = Rom(sys.argv[2])
        r.check()
        emit_prg_c(r, sys.argv[3])
        sys.exit(0)
    r = Rom()
    r.check()
    print("sha1", r.sha1, "mapper", r.mapper, "prg banks", r.prg_banks,
          "vertical" if r.vertical else "horizontal")
    print({k: "%04X" % v for k, v in r.vectors().items()})
