/* NES 2C02 PPU, scanline-granular. CHR-RAM, vertical mirroring (UxROM). */
#include <string.h>
#include "nes.h"
#include "runtime.h"

uint32_t framebuffer[NES_W * NES_H];
int nmi_pending;

static uint8_t chr[0x2000];
static uint8_t vram[0x800];
static uint8_t pal[32];
static uint8_t oam[256];

static uint8_t ctrl, mask, status, oam_addr, read_buf, fine_x;
static uint16_t v, t;
static int w;

/* frame timing in PPU dots */
#define DOTS_PER_LINE 341
#define LINES 262
static uint64_t frame_start;  /* dot count at line 0 dot 0 of current frame */
static int ev_index;          /* next event within the frame */

/* events: 0..239 render line at dot 256; 240 vblank start; 241 pre-render clear;
 * 242 pre-render vertical copy; 243 frame end */
#define EV_VBLANK 240
#define EV_CLEAR 241
#define EV_VCOPY 242
#define EV_END 243

static const uint32_t nes_rgb[64] = {
    0x545454, 0x001E74, 0x081090, 0x300088, 0x440064, 0x5C0030, 0x540400, 0x3C1800,
    0x202A00, 0x083A00, 0x004000, 0x003C00, 0x00323C, 0x000000, 0x000000, 0x000000,
    0x989698, 0x084CC4, 0x3032EC, 0x5C1EE4, 0x8814B0, 0xA01464, 0x982220, 0x783C00,
    0x545A00, 0x287200, 0x087C00, 0x007628, 0x006678, 0x000000, 0x000000, 0x000000,
    0xECEEEC, 0x4C9AEC, 0x787CEC, 0xB062EC, 0xE454EC, 0xEC58B4, 0xEC6A64, 0xD48820,
    0xA0AA00, 0x74C400, 0x4CD020, 0x38CC6C, 0x38B4CC, 0x3C3C3C, 0x000000, 0x000000,
    0xECEEEC, 0xA8CCEC, 0xBCBCEC, 0xD4B2EC, 0xECAEEC, 0xECAED4, 0xECB4B0, 0xE4C490,
    0xCCD278, 0xB4DE78, 0xA8E290, 0x98E2B4, 0xA0D6E4, 0xA0A2A0, 0x000000, 0x000000,
};

static uint64_t event_dot(int ev) {
    uint64_t base = frame_start;
    if (ev < 240) return base + (uint64_t)ev * DOTS_PER_LINE + 256;
    switch (ev) {
    case EV_VBLANK: return base + 241 * DOTS_PER_LINE + 1;
    case EV_CLEAR: return base + 261 * DOTS_PER_LINE + 1;
    case EV_VCOPY: return base + 261 * DOTS_PER_LINE + 304;
    default: return base + (uint64_t)LINES * DOTS_PER_LINE;
    }
}

void ppu_reset(void) {
    memset(chr, 0, sizeof chr);
    memset(vram, 0, sizeof vram);
    memset(pal, 0, sizeof pal);
    memset(oam, 0, sizeof oam);
    ctrl = mask = status = oam_addr = read_buf = fine_x = 0;
    v = t = 0;
    w = 0;
    frame_start = 0;
    ev_index = 0;
}

static inline int rendering(void) { return (mask & 0x18) != 0; }

static inline uint16_t pal_index(uint16_t a) {
    a &= 0x1F;
    if ((a & 0x13) == 0x10) a &= 0x0F;
    return a;
}

static uint8_t vmem_read(uint16_t a) {
    a &= 0x3FFF;
    if (a < 0x2000) return chr[a];
    if (a < 0x3F00) return vram[a & 0x7FF];
    return pal[pal_index(a)];
}

static void vmem_write(uint16_t a, uint8_t d) {
    a &= 0x3FFF;
    if (a < 0x2000) chr[a] = d;
    else if (a < 0x3F00) vram[a & 0x7FF] = d;
    else pal[pal_index(a)] = d & 0x3F;
}

static void inc_y(void) {
    if ((v & 0x7000) != 0x7000) { v += 0x1000; return; }
    v &= ~0x7000;
    int y = (v & 0x03E0) >> 5;
    if (y == 29) { y = 0; v ^= 0x0800; }
    else if (y == 31) y = 0;
    else y++;
    v = (v & ~0x03E0) | (y << 5);
}

static void render_line(int line) {
    uint8_t bgpix[NES_W + 16];   /* palette index (0-15), 0 = transparent */
    uint32_t *out = framebuffer + line * NES_W;
    uint8_t gray = (mask & 1) ? 0x30 : 0x3F;

    if (!rendering()) {
        uint32_t c = nes_rgb[pal[0] & gray];
        for (int x = 0; x < NES_W; x++) out[x] = c;
        return;
    }

    /* ---- background ---- */
    memset(bgpix, 0, sizeof bgpix);
    if (mask & 0x08) {
        uint16_t lv = v;
        uint16_t pt = (ctrl & 0x10) ? 0x1000 : 0;
        int fy = (lv >> 12) & 7;
        for (int i = 0; i < 33; i++) {
            uint8_t tile = vram[(0x2000 | (lv & 0x0FFF)) & 0x7FF];
            uint8_t at = vram[(0x23C0 | (lv & 0x0C00) | ((lv >> 4) & 0x38) | ((lv >> 2) & 0x07)) & 0x7FF];
            int sh = ((lv >> 4) & 4) | (lv & 2);
            uint8_t pa = (at >> sh) & 3;
            uint8_t lo = chr[pt + tile * 16 + fy];
            uint8_t hi = chr[pt + tile * 16 + fy + 8];
            for (int b = 0; b < 8; b++) {
                int x = i * 8 + b - fine_x;
                if (x < 0 || x >= NES_W) continue;
                uint8_t p = ((lo >> (7 - b)) & 1) | (((hi >> (7 - b)) & 1) << 1);
                bgpix[x] = p ? (pa << 2) | p : 0;
            }
            /* coarse x increment */
            if ((lv & 0x1F) == 31) { lv &= ~0x1F; lv ^= 0x0400; }
            else lv++;
        }
        if (!(mask & 0x02)) memset(bgpix, 0, 8);
    }

    /* ---- sprites ---- */
    uint8_t sppix[NES_W];     /* 0 = none, else 0x10|palette idx */
    uint8_t spbehind[NES_W];
    uint8_t spzero[NES_W];
    memset(sppix, 0, sizeof sppix);
    memset(spbehind, 0, sizeof spbehind);
    memset(spzero, 0, sizeof spzero);
    if (mask & 0x10) {
        int h = (ctrl & 0x20) ? 16 : 8;
        int count = 0;
        for (int i = 0; i < 64; i++) {
            int y = oam[i * 4];
            int row = line - 1 - y;
            if (row < 0 || row >= h) continue;
            if (count == 8) { status |= 0x20; break; }
            count++;
            uint8_t tile = oam[i * 4 + 1], attr = oam[i * 4 + 2], sx = oam[i * 4 + 3];
            if (attr & 0x80) row = h - 1 - row;
            uint16_t addr;
            if (h == 16) {
                addr = ((tile & 1) ? 0x1000 : 0) + (tile & 0xFE) * 16;
                if (row >= 8) { addr += 16; row -= 8; }
            } else {
                addr = ((ctrl & 0x08) ? 0x1000 : 0) + tile * 16;
            }
            uint8_t lo = chr[addr + row], hi = chr[addr + row + 8];
            for (int b = 0; b < 8; b++) {
                int x = sx + b;
                if (x >= NES_W) break;
                int bit = (attr & 0x40) ? b : 7 - b;
                uint8_t p = ((lo >> bit) & 1) | (((hi >> bit) & 1) << 1);
                if (!p) continue;
                if (x < 8 && !(mask & 0x04)) continue;
                if (i == 0 && x != 255 && bgpix[x]) status |= 0x40;  /* sprite 0 hit */
                if (sppix[x]) continue;  /* lower index sprite already there */
                sppix[x] = 0x10 | ((attr & 3) << 2) | p;
                spbehind[x] = (attr & 0x20) != 0;
                spzero[x] = i == 0;
            }
        }
    }

    for (int x = 0; x < NES_W; x++) {
        uint8_t idx;
        if (sppix[x] && (!bgpix[x] || !spbehind[x])) idx = sppix[x];
        else if (bgpix[x]) idx = bgpix[x];
        else idx = 0;
        out[x] = nes_rgb[pal[pal_index(idx)] & gray];
    }
}

static void run_event(int ev) {
    if (ev < 240) {
        render_line(ev);
        if (rendering()) {
            inc_y();
            v = (v & ~0x041F) | (t & 0x041F);
        }
    } else if (ev == EV_VBLANK) {
        status |= 0x80;
        frame_complete();
        if (ctrl & 0x80) nmi_pending = 1;
    } else if (ev == EV_CLEAR) {
        status &= ~0xE0;
    } else if (ev == EV_VCOPY) {
        if (rendering()) v = (v & 0x041F) | (t & ~0x041F);
    } else {
        frame_start += (uint64_t)LINES * DOTS_PER_LINE;
    }
}

void ppu_catchup(void) {
    uint64_t now = cycles * 3;
    for (;;) {
        uint64_t d = event_dot(ev_index);
        if (d > now) break;
        int ev = ev_index;
        ev_index = ev_index == EV_END ? 0 : ev_index + 1;
        run_event(ev);
    }
}

uint64_t ppu_next_event(void) {
    return (event_dot(ev_index) + 2) / 3;
}

uint8_t ppu_read(uint16_t a) {
    ppu_catchup();
    switch (a & 7) {
    case 2: {
        uint8_t r = (status & 0xE0) | (read_buf & 0x1F);
        status &= ~0x80;
        w = 0;
        return r;
    }
    case 4:
        return oam[oam_addr];
    case 7: {
        uint8_t r;
        if ((v & 0x3FFF) >= 0x3F00) {
            r = vmem_read(v);
            read_buf = vmem_read(v - 0x1000);
        } else {
            r = read_buf;
            read_buf = vmem_read(v);
        }
        v += (ctrl & 0x04) ? 32 : 1;
        return r;
    }
    }
    return 0;
}

void ppu_write(uint16_t a, uint8_t d) {
    ppu_catchup();
    switch (a & 7) {
    case 0: {
        uint8_t old = ctrl;
        ctrl = d;
        t = (t & ~0x0C00) | ((d & 3) << 10);
        if (!(old & 0x80) && (d & 0x80) && (status & 0x80)) {
            nmi_pending = 1;
            next_event = cycles;
        }
        break;
    }
    case 1: mask = d; break;
    case 3: oam_addr = d; break;
    case 4: oam[oam_addr++] = d; break;
    case 5:
        if (!w) { t = (t & ~0x1F) | (d >> 3); fine_x = d & 7; }
        else t = (t & ~0x73E0) | ((d & 7) << 12) | ((d & 0xF8) << 2);
        w ^= 1;
        break;
    case 6:
        if (!w) t = (t & 0x00FF) | ((d & 0x3F) << 8);
        else { t = (t & 0xFF00) | d; v = t; }
        w ^= 1;
        break;
    case 7:
        vmem_write(v, d);
        v += (ctrl & 0x04) ? 32 : 1;
        break;
    }
}

void ppu_oam_dma(uint8_t page) {
    for (int i = 0; i < 256; i++) oam[(oam_addr + i) & 0xFF] = rd((page << 8) | i);
    cycles += 513 + (cycles & 1);
}

size_t ppu_state(uint8_t *buf, int save) {
    size_t o = 0;
    STATE_FIELD(buf, o, save, chr);
    STATE_FIELD(buf, o, save, vram);
    STATE_FIELD(buf, o, save, pal);
    STATE_FIELD(buf, o, save, oam);
    STATE_FIELD(buf, o, save, ctrl);
    STATE_FIELD(buf, o, save, mask);
    STATE_FIELD(buf, o, save, status);
    STATE_FIELD(buf, o, save, oam_addr);
    STATE_FIELD(buf, o, save, read_buf);
    STATE_FIELD(buf, o, save, fine_x);
    STATE_FIELD(buf, o, save, v);
    STATE_FIELD(buf, o, save, t);
    STATE_FIELD(buf, o, save, w);
    STATE_FIELD(buf, o, save, frame_start);
    STATE_FIELD(buf, o, save, ev_index);
    STATE_FIELD(buf, o, save, nmi_pending);
    STATE_FIELD(buf, o, save, framebuffer);
    return o;
}
