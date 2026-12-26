/* The controllers. */
#include "decomp.h"

/* $14 = buttons of pad 1, $15 = those of pad 2; A is b0, Right is b7. A button counts if b0 or b1 of
 * the port is set (b1 = controllers at the expansion port of the Famicom). */
static uint8_t read_pad(int pad) {
    uint8_t buttons = 0;
    for (int i = 0; i < 8; i++) {
        ram[0x18] = io_read(0x4016 + pad);
        buttons = buttons >> 1 | ((ram[0x18] & 3) ? 0x80 : 0);
    }
    return buttons;
}

ENTRY(f_7_D58D) {
    io_write(0x4016, 1);
    io_write(0x4016, 0);
    ram[0x15] = read_pad(1);
    ram[0x14] = read_pad(0);
}
