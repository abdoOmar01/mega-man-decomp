/* Hand-decompiled replacements for recompiled functions (Phase 3).
 *
 * A function defined in src/ under the same name as a generated one
 * (f_<bank>_<ADDR>) replaces it: tools/recomp.py stops generating it.
 * Each replacement must keep the 6502-visible effects of the original (RAM,
 * registers, flags, cycle count) so tools/difftest.py can check it against
 * the ROM running in the reference interpreter.
 */
#include "nes.h"

/* $D58D  read_controllers
 *
 * Strobes the joypads, then shifts 8 buttons from each port into
 *   $14 = pad 1 (from $4016), $15 = pad 2 (from $4017).
 * Pad 2 is read first. The first button read (A) ends up in bit 7 and the
 * last one (Right) in bit 0. A button counts as pressed if bit 0 or bit 1 of
 * the port is set (bit 1 = Famicom expansion-port controllers).
 * $18 is used as scratch.
 *
 * Exit state like the original: X=$FF, Y=0, N=1, Z=0, C = last bit shifted
 * out of $14, A = last port value folded and shifted.
 */
void f_7_D58D(void) {
    SYNC(0xD58D);
    CYC(2 + 4);            /* LDX #1 / STX $4016 */
    io_write(0x4016, 1);   /* latch buttons */
    CYC(2 + 4);            /* DEX / STX $4016 */
    io_write(0x4016, 0);
    CYC(2);                /* INX */

    uint8_t a = 0;
    for (int pad = 1; pad >= 0; pad--) {
        CYC(2);                                   /* LDY #8 */
        for (int bit = 0; bit < 8; bit++) {
            SYNC(0xD599);
            CYC(4);                               /* LDA $4016,X */
            uint8_t port = io_read(0x4016 + pad);
            ram[0x18] = port;
            a = (uint8_t)((port >> 1) | port);
            fC = a & 1;                           /* pressed? */
            a >>= 1;
            uint8_t *buttons = &ram[0x14 + pad];
            uint8_t out = *buttons & 1;
            *buttons = (uint8_t)((*buttons >> 1) | (fC << 7));
            fC = out;
            CYC(3 + 2 + 3 + 2 + 6 + 2);           /* STA, LSR, ORA, LSR, ROR, DEY */
            CYC(bit < 7 ? 3 : 2);                 /* BNE taken / not taken */
        }
        CYC(2);                                   /* DEX */
        CYC(pad > 0 ? 3 : 2);                     /* BPL taken / not taken */
    }
    rA = a;
    rX = 0xFF;
    rY = 0;
    fN = 1;
    fZ = 0;
    SYNC(0xD5AA);
    CYC(6);
    RTS();
}
