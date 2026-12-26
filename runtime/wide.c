/* Smooth and wide pictures.
 *
 * The original 256x240 picture is still produced exactly. A new one is put together
 * from it, from the map in the ROM and from the sprites as the game wanted them: with
 * their full positions, always in the same order, before it drops what does not fit
 * on the NES screen. Screens that are no part of a stage are continued sideways.
 *
 * The map (see tools/rooms.py): each stage is one row of screens, cut into rooms.
 * Positions are pixels in that row. "at" is the distance from the left edge of the
 * wide picture to that of the original one.
 */
#include <stdlib.h>
#include <string.h>
#include "nes.h"
#include "runtime.h"
#include "wide.h"
#include "funcs.h"
#include "decomp.h"

int wide_width = NES_W;
uint32_t wide_fb[WIDE_MAX * NES_H];
int wide_in_room;
int wide_no_sprites;
FILE *wide_sprite_log;
long wide_checked, wide_mismatched;
long wide_frames, wide_late;    /* pictures of rooms; those for which the game was not done in time */

/* game variables */
#define PIECES_LEFT 0x0E
#define SPRITES 0x0D            /* bytes of the sprite list that are used */
#define SLOT 0x0C               /* the object that is being drawn */
#define DRAW_X 0x0F
#define DRAW_Y 0x10
#define TURNED 0x11
#define BEHIND 0x13
#define CAMERA_X 0x1A
#define CAMERA_SCREEN 0x1B
#define FRAMES 0x23
#define OBJECT 0x2F             /* the object that is being moved */
#define STAGE 0x31
#define BLINKING 0x55
#define OTHER_CAMERA 0xB4       /* the background is a boss, and scrolled with it */
#define OAM 0x200
#define TYPE 0x400
#define SCREEN_OF 0x460
#define X_OF 0x480
#define Y_OF 0x600
#define ENEMY_TYPE 0x6E0
#define CHANGED_BLOCKS 0x721    /* type, screen, left, top, right, bottom */
#define FREE 0xF8               /* Y_OF of an unused object */
#define SLOTS 32
#define FIRST_ENEMY 16

#define SCREEN 256

/* the original game has its sprite limits and its slowdown: leave everything as it is */
static int improved(void) { return (smooth || wide_width > NES_W) && !suspended; }
static int widened(void) { return wide_width > NES_W && !suspended; }

/* ---- the map ---- */
#define SCREENS 0x30
#define ROOMS 0x30
#define EXIT_RIGHT 1

static struct {
    int stage;                      /* + 1 */
    int bank, rooms;
    const uint8_t *rom;             /* the bank */
    struct { int first, last, exits; } room[ROOMS];
    uint8_t room_of[SCREENS];
} map;

static void load_map(void) {
    if (map.stage == ram[STAGE] + 1) return;
    map.stage = ram[STAGE] + 1;
    map.bank = ram[STAGE] < 6 ? ram[STAGE] : (ram[STAGE] - 6) % 6;
    map.rom = prg_rom + map.bank * 0x4000;
    map.rooms = 0;
    memset(map.room_of, 0, sizeof map.room_of);
    for (int s = 0; s < SCREENS && map.rooms < ROOMS; map.rooms++) {
        int b = map.rom[0xC71 + map.rooms], n = map.rooms;
        if (b == 0xFF) break;
        map.room[n].first = s;
        map.room[n].exits = b >> 5;
        for (int i = 0; i <= (b & 31) && s < SCREENS; i++) map.room_of[s++] = n;
        map.room[n].last = s - 1;
    }
}

static int room_of(int screen) { return map.room_of[screen < 0 ? 0 : screen >= SCREENS ? SCREENS - 1 : screen]; }

/* A room whose exit is on the right is followed by the next one without a gap: both can be seen at once.
 * -> pixels where such a row of rooms begins and ends */
static void row_around(int screen, int *left, int *right) {
    int a = room_of(screen), b = a;
    while (a > 0 && map.room[a - 1].exits == EXIT_RIGHT) a--;
    while (b < map.rooms - 1 && map.room[b].exits == EXIT_RIGHT) b++;
    *left = map.room[a].first * SCREEN;
    *right = (map.room[b].last + 1) * SCREEN;
}

/* The wide picture stays inside the room, or stands still if that is narrower. */
static int place_in(int room, int camera) {
    int left = -(wide_width - NES_W) / 2;
    int first = map.room[room].first * SCREEN - camera, last = (map.room[room].last + 1) * SCREEN - camera;
    if (last - first <= wide_width) left = first - (wide_width - (last - first)) / 2;
    else {
        if (left > last - wide_width) left = last - wide_width;
        if (left < first) left = first;
    }
    return -left;
}

/* Between two rooms it slides from the one's place to the other's. */
static int place(int camera) {
    int screen = camera >> 8, part = camera & 255, a = room_of(screen), b = part ? room_of(screen + 1) : a;
    if (a == b) return place_in(a, camera);
    return (place_in(a, screen * SCREEN) * (256 - part) + place_in(b, (screen + 1) * SCREEN) * part + 128) >> 8;
}

/* a block that Guts Man's weapon took away, or that is a door: what is there now? */
static int block_at(int screen, int bx, int by) {
    const uint8_t *map_of = map.rom + ((map.rom[0xC30 + map.rom[0xC00 + screen] * 2] | map.rom[0xC31 + map.rom[0xC00 + screen] * 2] << 8) & 0x3FFF);
    int x = bx * 32, y = by * 32;
    for (int i = CHANGED_BLOCKS; i + 6 <= 0x800 && ram[i + 1] <= screen; i += 6) {
        const uint8_t *c = ram + i;
        if (!c[0] || c[1] != screen || c[2] > x || c[3] > y || (c[4] && x >= c[4]) || (c[5] && y >= c[5])) continue;
        if (c[0] != 4) break;
        int stage = ram[STAGE] < 12 ? ram[STAGE] : 0;
        return FIXED_PTR[(screen == FIXED_PTR[0xE49 + stage] ? 0xE31 : 0xE3D) + stage];
    }
    return map_of[bx * 8 + by];
}

static int floor_div(int a, int b) { return a >= 0 ? a / b : -((b - 1 - a) / b); }

/* Palette indexes of the lines y0 to y1 - 1. The row of the map that a line shows is row[y]. */
static void draw_map(uint8_t *out, int camera, int at, int y0, int y1, const int *row) {
    const ppu_frame_t *f = ppu_frame();
    int left, right;
    row_around(camera >> 8, &left, &right);
    for (int col = floor_div(camera - at, 32); col * 32 < camera - at + wide_width; col++) {
        int x0 = col * 32 - (camera - at), side = col * 32 < left ? 0 : col * 32 >= right ? 1 : -1;
        uint8_t block[8];
        for (int by = 0; by < 8; by++) {
            if (side < 0) block[by] = block_at(col >> 3, col & 7, by);
            else block[by] = side ? block_at((right >> 8) - 1, 7, by) : block_at(left >> 8, 0, by);
        }
        for (int y = y0; y < y1; y++) {
            int r = row[y], b = block[r >> 5], half = r >> 4 & 1;
            uint8_t *line = out + y * wide_width;
            for (int q = 0; q < 4; q++) {           /* tiles from left to right */
                int square = map.rom[b * 4 + (q >> 1) * 2 + half];
                int tile = (square * 4 + (q & 1) * 2 + (r >> 3 & 1)) & 255;
                int palette = map.rom[0x300 + b] >> (half * 4 + (q >> 1) * 2) & 3;
                const uint8_t *t = chr_ram + ((f->line_ctrl[y] & 0x10) << 8 | tile << 4 | (r & 7));
                for (int i = 0; i < 8; i++) {
                    int x = x0 + q * 8 + i, p = (t[0] >> (7 - i) & 1) | (t[8] >> (7 - i) & 1) << 1;
                    if (x >= 0 && x < wide_width) line[x] = p ? palette << 2 | p : 0;
                }
            }
        }
    }
}

/* ---- sprites ---- */
/* The game puts the objects into its list of 64 sprites forwards on one frame and backwards on the
 * next, so that on a crowded line each is missing only half of the time. We keep all of them, and
 * always in the same order. */
enum { IN_ROOM, AT_LEFT_EDGE, IN_MIDDLE };
typedef struct {
    int16_t x, y;                   /* in the original picture */
    uint8_t tile, attr, object;
    uint8_t fixed;                  /* the energy bars and the score do not move with the room */
    int16_t entry;                  /* where it is in the game's list, or -1 */
} sprite_t;
#define MAX_SPRITES 512
#define NO_OBJECT 32
typedef struct { int count; sprite_t s[MAX_SPRITES]; } list_t;
static list_t making, shown;
static uint8_t made[256];           /* the game's list when it was finished */

static void add_sprite(sprite_t s) { if (making.count < MAX_SPRITES) making.s[making.count++] = s; }

/* the list is made anew */
void hook_sprites_begin(void) { if (!suspended) making.count = 0; }
void hook_sprites_end(void) { if (!suspended) memcpy(made, ram + OAM, sizeof made); }

static int moving_up_down;          /* the picture goes to a room above or below: 1 or 3 */

/* where an object is in the original picture */
static int full_x(int slot) {
    int near = (uint8_t)(ram[X_OF + slot] - ram[CAMERA_X]);
    if (slot < 2 || moving_up_down) return near;
    return near + (int8_t)(ram[SCREEN_OF + slot] - ram[CAMERA_SCREEN] - (ram[X_OF + slot] < ram[CAMERA_X])) * SCREEN;
}

/* An object is about to be drawn: its frame is at $00, the places of the parts at $02. */
void hook_object_drawn(void) {
    if (suspended) return;
    int slot = ram[SLOT], count = ram[PIECES_LEFT];
    if (improved() && ram[SPRITES] + count * 4 > 0xF8) {    /* no room left: the original would drop all others */
        ram[SPRITES] = 0;
        for (int i = 0; i < making.count; i++) making.s[i].entry = -1;
    }
    if (slot == 0 && (ram[BLINKING] & 2)) return;
    int entry = ram[SPRITES], object_x = full_x(slot), object_y = ram[DRAW_Y];
    for (int i = 0; i < count; i++) {
        int n = rd(rd16zp(2) + i), dy = (int8_t)rd(0x833A + n), dx = (int8_t)rd((ram[TURNED] ? 0x853A : 0x843A) + n);
        int x = object_x + dx, y = object_y + dy;
        if (y >= 0xF8 || (y < 0 && object_y >= 0x40)) continue;
        int kept = y >= 0 && (uint8_t)object_x + dx >= 0 && (uint8_t)object_x + dx < 256;
        add_sprite((sprite_t){x, y, rd(rd16zp(0) + 2 + i * 2), (rd(rd16zp(0) + 3 + i * 2) ^ ram[TURNED]) | ram[BEHIND], slot, IN_ROOM,
                              kept ? entry + 4 : -1});
        if (kept) entry += 4;
    }
}

/* a digit of the score or a part of an energy bar */
void hook_gauge(void) {
    if (!suspended) add_sprite((sprite_t){ram[0x0C], ram[0x0E], ram[0x0F], ram[0x12], NO_OBJECT, ram[0x0C] < 0x60 ? AT_LEFT_EDGE : IN_MIDDLE, rY + 4});
}

static int ready;                   /* the word is shown before a stage begins */
void hook_ready(void) { if (!suspended) ready = 1; }
void hook_go(void) { if (!suspended) ready = 0; }

/* The game copies its list to the PPU. Where that was changed since it was made, the game
 * wants something else to be seen: a menu, for example. */
void wide_oam_dma(uint8_t page) {
    const uint8_t *now = ram + page * 256;
    int gone = 0, left = 0;
    shown.count = 0;
    for (int i = 0; i < 64; i++) {
        const uint8_t *o = now + i * 4;
        if (memcmp(o, made + i * 4, 4) && o[0] < 0xEF) shown.s[shown.count++] = (sprite_t){o[3], o[0], o[1], o[2], NO_OBJECT, ready ? IN_MIDDLE : IN_ROOM, 0};
    }
    for (int i = 0; i < making.count; i++) {
        int e = making.s[i].entry;
        if (e >= 0 && e < 256) *(memcmp(now + e, made + e, 4) ? &gone : &left) += 1;
    }
    if (gone && !left) return;
    for (int i = 0; i < making.count && shown.count < MAX_SPRITES; i++) {
        const sprite_t *s = &making.s[i];
        if (s->entry < 0 || s->entry >= 256 || !memcmp(now + s->entry, made + s->entry, 4)) shown.s[shown.count++] = *s;
    }
}

static void draw_sprite(const sprite_t *s, const uint8_t *bg, uint8_t *taken, int at, uint32_t (*colors)[32]) {
    const ppu_frame_t *f = ppu_frame();
    int left = s->x + (s->fixed == AT_LEFT_EDGE && wide_in_room ? 0 : s->fixed && wide_in_room ? (wide_width - NES_W) / 2 : at);
    if (left <= -8 || left >= wide_width) return;
    for (int row = 0; row < 8; row++) {
        int y = s->y + 1 + row;
        if (y < 0 || y >= NES_H || !(f->line_mask[y] & 0x10)) continue;
        const uint8_t *t = chr_ram + ((f->line_ctrl[y] & 8) << 9 | s->tile << 4 | ((s->attr & 0x80) ? 7 - row : row));
        if (!(t[0] | t[8])) continue;
        for (int b = 0; b < 8; b++) {
            int x = left + b, bit = (s->attr & 0x40) ? b : 7 - b, p = (t[0] >> bit & 1) | (t[8] >> bit & 1) << 1;
            size_t to = (size_t)y * wide_width + x;
            if (!p || x < 0 || x >= wide_width || taken[to]) continue;
            taken[to] = 1;
            if ((s->attr & 0x20) && bg[to]) continue;
            wide_fb[to] = colors[y][16 + (s->attr & 3) * 4 + p];
        }
    }
}

/* bg = background as palette indexes */
static void draw_sprites(const uint8_t *bg, int at, uint32_t (*colors)[32]) {
    static uint8_t taken[WIDE_MAX * NES_H];
    memset(taken, 0, sizeof taken);
    for (int i = 0; i < shown.count && shown.s[i].entry == 0; i++) draw_sprite(&shown.s[i], bg, taken, at, colors);   /* a menu */
    for (int i = 0; i < shown.count; i++)
        if (shown.s[i].fixed && shown.s[i].entry) draw_sprite(&shown.s[i], bg, taken, at, colors);
    for (int slot = 0; slot < SLOTS; slot++)
        for (int i = 0; i < shown.count; i++)
            if (shown.s[i].object == slot) draw_sprite(&shown.s[i], bg, taken, at, colors);
}

/* --sprite-log: frame, then for each object slot:type:sprites drawn/sprites the NES would show:
 * how far it is inside the picture,x,y */
static void log_sprites(int at) {
    int inside[SLOTS + 1], left[SLOTS + 1], top[SLOTS + 1], all[SLOTS + 1] = {0}, nes[SLOTS + 1] = {0}, line[NES_H + 32] = {0};
    for (int i = 0; i <= SLOTS; i++) inside[i] = -999, left[i] = top[i] = 9999;
    for (int k = 0; k < shown.count; k++) {
        const sprite_t *s = &shown.s[k];
        int x = s->x + at, i = s->object, d = x < wide_width - 8 - x ? x : wide_width - 8 - x;
        if (s->y < d) d = s->y;
        if (NES_H - 8 - s->y < d) d = NES_H - 8 - s->y;
        if (d > -8) all[i]++;
        if (d > inside[i]) inside[i] = d;
        if (x < left[i]) left[i] = x;
        if (s->y < top[i]) top[i] = s->y;
        int hidden = s->entry < 0;
        for (int r = s->y < 0 ? -s->y : 0; r < 8 && s->y + r < NES_H; r++) hidden += line[s->y + r]++ >= 8;
        nes[i] += !hidden;
    }
    fprintf(wide_sprite_log, "%ld", frame_no);
    for (int i = 0; i < SLOTS; i++)
        if (all[i]) fprintf(wide_sprite_log, " %d:%02X:%d/%d:%d,%d,%d", i, ram[TYPE + i] == 0xFF ? ram[ENEMY_TYPE + i] : 0x100 + ram[TYPE + i], all[i], nes[i], inside[i], left[i], top[i]);
    fputc('\n', wide_sprite_log);
}

/* ---- the picture ---- */
/* as it was when the picture began */
static struct { int camera, up_down, to, other; } now;
static int done;

/* in the interrupt, when the game was ready */
void hook_frame(void) {
    if (suspended) return;
    done = 1;
    load_map();
    now.camera = ram[CAMERA_SCREEN] * SCREEN + ram[CAMERA_X];
    now.up_down = moving_up_down;
    now.to = ram[SCREEN_OF];
    now.other = ram[OTHER_CAMERA];
}
void hook_up_down(void) { if (!suspended) moving_up_down = ram[0x26]; }
void hook_up_down_done(void) { if (!suspended) moving_up_down = 0; }

void wide_nmi_done(void) {
    if (suspended) return;
    if (wide_in_room) { wide_frames++; wide_late += !done; }
    done = 0;
}

/* Is the room what the original picture shows? -> cells of 16x16 pixels that agree, in percent */
static int differs_x, differs_y;    /* a pixel of the last cell that does not */

static int compare_room(const uint8_t *bg, int at) {
    const ppu_frame_t *f = ppu_frame();
    int same = 0, all = 0;
    for (int cy = 16; cy < NES_H - 16; cy += 16)
        for (int cx = 0; cx < NES_W; cx += 16) {
            int ok = 1;
            for (int y = cy; y < cy + 16 && ok; y++) ok = !memcmp(bg + y * wide_width + at + cx, f->bg + y * NES_W + cx, 16);
            same += ok;
            if (!ok) differs_x = cx, differs_y = cy;
            all++;
        }
    return same * 100 / all;
}

/* Fixed pictures: tiles beside the visible part of the name table. One that is
 * scrolled sideways goes on in the other table. */
static void extend_tiles(uint8_t *bg, int at) {
    const ppu_frame_t *f = ppu_frame();
    static uint16_t g[2][30][32];
    const uint16_t (*side[2][2])[GROWN] = {{0}};
    int line = 120, table = (f->line_ctrl[line] & 0x10) << 8;
    static const uint8_t empty[16];
    for (int p = 0; p < 2; p++)
        for (int y = 0; y < 30; y++)
            for (int x = 0; x < 32; x++) {
                int t = ppu_tile(x + p * 32, y);
                /* an empty tile looks the same in every palette */
                g[p][y][x] = memcmp(chr_ram + (table | (t & 255) << 4), empty, 16) ? t : t & 255;
            }
    for (int y = 0; y < NES_H; y++) {
        if (!(f->line_mask[y] & 8)) continue;
        int ty = (f->line_y[y] + y) % 240, p = f->line_x[y] >> 8 & 1, sx = f->line_x[y] & 255;
        if (sx > 248) { sx -= 256; p ^= 1; }
        int still = sx > -8 && sx < 8;
        table = (f->line_ctrl[y] & 0x10) << 8;
        uint8_t *out = bg + y * wide_width;
        if (still && !side[p][0]) for (int r = 0; r < 2; r++) side[p][r] = grown(p, g[p], r);
        for (int x = 0; x < wide_width; x++) {
            if (x == at) x = at + NES_W;
            if (x >= wide_width) break;
            int tx = x - at + sx, col = floor_div(tx, 8);
            uint16_t t = !still ? ppu_tile((col + p * 32) & 63, ty >> 3)
                       : col < 0 ? side[p][0][ty >> 3][-1 - col < GROWN ? -1 - col : GROWN - 1]
                       : col > 31 ? side[p][1][ty >> 3][col - 32 < GROWN ? col - 32 : GROWN - 1] : g[p][ty >> 3][col];
            const uint8_t *c = chr_ram + (table | (t & 255) << 4 | (ty & 7));
            int bit = 7 - (tx & 7), px = (c[0] >> bit & 1) | (c[8] >> bit & 1) << 1;
            out[x] = px ? t >> 8 << 2 | px : 0;
        }
    }
}

/* -> "at" */
static int draw_room(uint8_t *bg) {
    const ppu_frame_t *f = ppu_frame();
    int row[NES_H];
    for (int y = 0; y < NES_H; y++) row[y] = (f->line_y[y] + y) % 240;
    int at = place(now.camera);
    if (!now.up_down) {
        draw_map(bg, now.camera, at, 0, NES_H, row);
        return at;
    }
    /* line where the lower room begins; the upper one scrolls out or in above it */
    int edge = 240 - row[0], from = now.camera >> 8, there = place(now.to * SCREEN);
    if (row[0] == 0) edge = now.up_down == 1 ? 0 : 240;
    int moved = now.up_down == 1 ? edge : 240 - edge;
    at = (at * (240 - moved) + there * moved + 120) / 240;
    draw_map(bg, (now.up_down == 1 ? now.to : from) * SCREEN, at, 0, edge, row);
    draw_map(bg, (now.up_down == 1 ? from : now.to) * SCREEN, at, edge, NES_H, row);
    return at;
}

void wide_compose(int check) {
    static uint8_t bg[WIDE_MAX * NES_H];
    static uint32_t colors[NES_H][32];
    const ppu_frame_t *f = ppu_frame();
    int margin = (wide_width - NES_W) / 2, at = margin, match = 0, lit = f->line_mask[120] & 8;
    for (int y = 0; y < NES_H; y++) ppu_line_colors(y, colors[y]);
    memset(bg, 0, sizeof bg);
    if (lit && map.stage) {
        at = draw_room(bg);
        match = compare_room(bg, at);
        wide_in_room = match >= (wide_in_room ? 25 : 70) || (wide_in_room && now.other);
        if (check) {
            wide_checked++;
            wide_mismatched += wide_in_room && match < 100;
            if (check > 1 || (wide_in_room && match < 100))
                fprintf(stderr, "wide-check frame %ld: stage %d camera %d.%d%s at %d: %d%% %s, %d,%d\n", frame_no, map.stage - 1, now.camera >> 8, now.camera & 255,
                        now.up_down ? " moving" : "", at, match, wide_in_room ? "room" : "other", differs_x, differs_y);
        }
    } else wide_in_room = 0;
    if (!wide_in_room) {
        at = margin;
        memset(bg, 0, sizeof bg);
        if (lit && wide_width > NES_W) extend_tiles(bg, at);
    }
    if (wide_width == NES_W) at = 0;
    if (!wide_in_room || !now.up_down || wide_width == NES_W)
        for (int y = 0; y < NES_H; y++) memcpy(bg + y * wide_width + at, f->bg + y * NES_W, NES_W);
    for (int y = 0; y < NES_H; y++)
        for (int x = 0; x < wide_width; x++) wide_fb[y * wide_width + x] = colors[y][bg[y * wide_width + x]];
    if (!wide_no_sprites) draw_sprites(bg, at, colors);
    if (wide_sprite_log && wide_in_room) log_sprites(at);
}

/* Nothing is saved: until the game makes its next list, what the sprite
 * memory's page holds is shown as it is. */
size_t wide_state(uint8_t *buf, int save) {
    if (buf && !save) {
        making.count = shown.count = 0;
        memset(made, 0xFF, sizeof made);
        wide_in_room = map.stage = moving_up_down = ready = 0;
    }
    return 0;
}

size_t wide_trial_state(uint8_t *buf, int save) { (void)buf; (void)save; return 0; }     /* (the hooks do nothing in a trial run) */
