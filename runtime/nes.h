/* Shared state and helpers for the recompiled Mega Man runtime.
 *
 * Execution model
 * ---------------
 * 6502 registers and RAM are C globals. Recompiled 6502 code (gen/bank*.c) and
 * the fallback interpreter (cpu.c) both operate on them with identical
 * semantics and identical cycle accounting.
 *
 * JSR is a C call. The real 6502 stack in RAM is always maintained, and a
 * parallel "shadow stack" records the resume address of every live C call.
 * RTS pops the 6502 stack and:
 *   - matches the shadow top        -> plain C return
 *   - matches a deeper shadow entry -> unwind (every frame above returns)
 *   - matches nothing               -> computed jump (RTS trick): the target
 *                                      is handed to the caller's trampoline.
 * Jumps leaving a function (JMP to another entry, JMP (ind)) also go through
 * the trampoline in the nearest JSR site, so the C stack depth always equals
 * the number of live 6502 subroutine calls.
 */
#ifndef MM_NES_H
#define MM_NES_H

#include <stdint.h>
#include <stdio.h>
#include <setjmp.h>

typedef void (*fn_t)(void);

/* ---- CPU state ---- */
extern uint8_t rA, rX, rY, rS;
extern uint8_t fC, fZ, fN, fV, fI, fD;
extern uint8_t ram[0x800];
extern uint64_t cycles;      /* CPU cycles since power on */
extern uint64_t next_event;  /* cycles value at which sync() must run */

/* ---- ROM / mapper (UxROM) ---- */
extern const uint8_t prg_rom[8 * 0x4000];
extern uint8_t prg_bank;               /* bank mapped at $8000 */
extern const uint8_t *bank_ptr;        /* prg_rom + prg_bank*0x4000 */
#define FIXED_PTR (prg_rom + 7 * 0x4000)

/* ---- shadow stack ---- */
typedef struct { uint16_t ret; uint8_t s; } shadow_t;
extern shadow_t shadow[];
extern int ssp;
extern uint16_t next_addr;   /* pending jump target (trampoline) */
extern int next_pending;
extern fn_t next_fn;         /* pending jump to known compiled function */

/* ---- runtime services ---- */
uint8_t io_read(uint16_t a);
void io_write(uint16_t a, uint8_t v);
void sync(uint16_t pc);                 /* timing events, NMI */
void rts_slow(uint16_t resume);
void rti_slow(uint16_t resume);
void txs_check(uint16_t next_pc);
void dispatch(uint16_t addr);           /* call code at addr in current bank */
void run_trampoline(void);
void interp(uint16_t pc);
void bad_opcode(uint16_t pc);
fn_t lookup_fn(uint8_t bank, uint16_t addr);

/* ---- memory access ---- */
static inline uint8_t rd(uint16_t a) {
    if (a < 0x2000) return ram[a & 0x7FF];
    if (a >= 0xC000) return FIXED_PTR[a - 0xC000];
    if (a >= 0x8000) return bank_ptr[a - 0x8000];
    return io_read(a);
}
static inline void mapper_write(uint16_t a, uint8_t v) {
    /* bus conflict: value ANDed with ROM byte at the address */
    uint8_t b = v & rd(a) & 7;
    prg_bank = b;
    bank_ptr = prg_rom + b * 0x4000;
}
static inline void wr(uint16_t a, uint8_t v) {
    if (a < 0x2000) ram[a & 0x7FF] = v;
    else if (a >= 0x8000) mapper_write(a, v);
    else io_write(a, v);
}
static inline uint16_t rd16zp(uint8_t z) {
    return ram[z] | (ram[(uint8_t)(z + 1)] << 8);
}

/* ---- stack ---- */
static inline void push(uint8_t v) { ram[0x100 + rS] = v; rS--; }
static inline uint8_t pull(void) { rS++; return ram[0x100 + rS]; }
static inline void push16(uint16_t v) { push(v >> 8); push(v & 0xFF); }
static inline uint16_t pull16(void) { uint8_t lo = pull(); return lo | (pull() << 8); }

/* ---- flags ---- */
static inline uint8_t get_p(int b) {
    return (fN << 7) | (fV << 6) | 0x20 | (b << 4) | (fD << 3) | (fI << 2) | (fZ << 1) | fC;
}
static inline void set_p(uint8_t p) {
    fN = p >> 7; fV = (p >> 6) & 1; fD = (p >> 3) & 1; fI = (p >> 2) & 1; fZ = (p >> 1) & 1; fC = p & 1;
}
static inline void NZ(uint8_t v) { fZ = v == 0; fN = v >> 7; }

static inline void op_adc(uint8_t m) {
    unsigned s = rA + m + fC;
    fV = (~(rA ^ m) & (rA ^ s) & 0x80) != 0;
    fC = s > 0xFF; rA = (uint8_t)s; NZ(rA);
}
static inline void op_sbc(uint8_t m) { op_adc(m ^ 0xFF); }
static inline void op_cmp(uint8_t r, uint8_t m) {
    fC = r >= m; NZ((uint8_t)(r - m));
}
static inline void op_bit(uint8_t m) {
    fZ = (rA & m) == 0; fN = m >> 7; fV = (m >> 6) & 1;
}
static inline uint8_t op_asl(uint8_t v) { fC = v >> 7; v <<= 1; NZ(v); return v; }
static inline uint8_t op_lsr(uint8_t v) { fC = v & 1; v >>= 1; NZ(v); return v; }
static inline uint8_t op_rol(uint8_t v) { uint8_t c = fC; fC = v >> 7; v = (v << 1) | c; NZ(v); return v; }
static inline uint8_t op_inc(uint8_t v) { v++; NZ(v); return v; }
static inline uint8_t op_dec(uint8_t v) { v--; NZ(v); return v; }
static inline uint8_t op_ror(uint8_t v) { uint8_t c = fC; fC = v & 1; v = (v >> 1) | (c << 7); NZ(v); return v; }

/* ---- timing ---- */
#define CYC(n) (cycles += (n))
#define SYNC(pc) do { if (cycles >= next_event) sync(pc); } while (0)
/* page-cross penalty for indexed reads */
#define PX(base, idx) CYC((((base) & 0xFF) + (idx)) >> 8)

/* ---- control flow helpers for generated code ---- */
/* JSR: push return, record shadow frame, call, drain trampoline, unwind check */
#define JSR_CALL(ret_resume, callexpr) do {                 \
    push16((uint16_t)((ret_resume) - 1));                    \
    int _lvl = ssp;                                          \
    shadow[ssp].ret = (ret_resume); shadow[ssp].s = rS + 2;  \
    ssp++;                                                   \
    callexpr;                                                \
    run_trampoline();                                        \
    if (ssp < _lvl) return;                                  \
} while (0)

#define RTS() do {                                           \
    uint16_t _r = (uint16_t)(pull16() + 1);                  \
    if (ssp > 0 && shadow[ssp - 1].ret == _r) { ssp--; return; } \
    rts_slow(_r); return;                                    \
} while (0)

#define RTI() do {                                           \
    set_p(pull()); uint16_t _r = pull16();                   \
    if (ssp > 0 && shadow[ssp - 1].ret == _r) { ssp--; return; } \
    rti_slow(_r); return;                                    \
} while (0)

#define JUMP_FN(f) do { next_fn = (f); return; } while (0)
#define JUMP_ADDR(a) do { next_addr = (a); next_pending = 1; return; } while (0)

/* ---- misc ---- */
void fatal(const char *fmt, ...);
extern int verbose;

#endif
