/* UxROM (mapper 2): one register that selects the 16 KB bank at $8000. Bank 7 is always at $C000.
 * The graphics are in RAM (ppu.c): the game copies them there from the ROM. */
#include "nes.h"
#include "runtime.h"

uint8_t prg_bank;
const uint8_t *bank_ptr = prg_rom;

static void update(void) { bank_ptr = prg_rom + (prg_bank & 7) * 0x4000; }

void mapper_reset(void) {
    prg_bank = 0;
    update();
}

/* The ROM answers a write, too: only the bits that both have are seen as 1. */
void mapper_write(uint16_t a, uint8_t v) {
    prg_bank = v & rd(a) & 7;
    update();
}

size_t mapper_state(uint8_t *buf, int save) {
    size_t o = 0;
    STATE_FIELD(buf, o, save, prg_bank);
    if (buf && !save) update();
    return o;
}
