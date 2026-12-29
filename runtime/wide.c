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

/* as it was when the picture began */
static struct { int camera, up_down, to, other, wet; } now;

/* ---- the map ---- */
#define SCREENS 0x30
#define ENDING 11                   /* as a stage */
#define HOME 20                     /* the screen where it ends */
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
    if (ram[STAGE] == ENDING && map.rooms < ROOMS) {    /* one long way home, which the list of rooms does not know */
        int n = map.rooms++;
        map.room[n - 1].exits = map.room[n].exits = 0;
        map.room[n].first = HOME;
        map.room[n].last = HOME + 11;
        for (int s = HOME; s <= HOME + 11; s++) map.room_of[s] = n;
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

#define SCENERY 6                   /* columns on each side, see tools/scenery.py */
extern const uint8_t scenery[6][ROOMS][2][SCENERY][8];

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

/* In the third Wily stage water shoots through a pipe. When its wave begins the game gives other
 * colors to the part of the pipe that it has in its two name tables, in 32 steps. */
#define WATER_STAGE 8
#define WATER 0x2F                  /* the wave, as an enemy */
#define WATER_FROM 0x1C
#define WATER_TO 0x2D
#define WATER_ENTRY 16              /* the wave in the list of enemies */
static int water(void) {            /* steps done, or -1: all as in the map */
    for (int i = FIRST_ENEMY; i < SLOTS; i++)
        if (ram[Y_OF + i] != FREE && ram[TYPE + i] == 0xFF && ram[ENEMY_TYPE + i] == WATER) return ram[0x640 + i];
    return ram[0x8C] <= WATER_ENTRY ? 0 : -1;
}

static int floor_div(int a, int b) { return a >= 0 ? a / b : -((b - 1 - a) / b); }

/* Palette indexes of the lines y0 to y1 - 1. The row of the map that a line shows is row[y]. */
/* Wily's last machine is loaded over the tiles of the wall beside its room, which only the wide picture
 * still shows. They are taken from the ROM instead. */
#define LAST_STAGE 9
#define LAST_SCREEN 35
static const uint8_t *last_wall(int tile) {
    static const uint8_t from[16][2] = {{0, 0xB0}, {0, 0xB1}, {3, 0x90}, {3, 0x91}, {3, 0x92}, {3, 0x93}, {0, 0xB6}, {0, 0xB7},
                                        {3, 0x98}, {3, 0x99}, {3, 0x9A}, {3, 0x9B}, {3, 0x9C}, {3, 0x9D}, {3, 0x9E}, {3, 0x9F}};
    const uint8_t *page = from[tile >> 4];
    return prg_rom + page[0] * 0x4000 + ((page[1] - 0x80) << 8) + ((tile & 15) << 4);
}

static void draw_map(uint8_t *out, int camera, int at, int y0, int y1, const int *row) {
    const ppu_frame_t *f = ppu_frame();
    int left, right;
    row_around(camera >> 8, &left, &right);
    for (int col = floor_div(camera - at, 32); col * 32 < camera - at + wide_width; col++) {
        int x0 = col * 32 - (camera - at), side = col * 32 < left ? 0 : col * 32 >= right ? 1 : -1;
        uint8_t block[8];
        for (int by = 0; by < 8; by++) {
            if (side < 0) {
                /* nothing in the ROM goes on where the way home begins, but the same mountain is there once more, 11 blocks before */
                int from = ram[STAGE] == ENDING && col >= (HOME + 11) * 8 ? col - 11 : col;
                block[by] = block_at(from >> 3, from & 7, by);
            }
            else {
                int away = side ? col - right / 32 : left / 32 - 1 - col;
                block[by] = scenery[map.bank][room_of(side ? (right >> 8) - 1 : left >> 8)][side][away < SCENERY ? away : SCENERY - 1][by];
            }
        }
        for (int y = y0; y < y1; y++) {
            int r = row[y], b = block[r >> 5], half = r >> 4 & 1;
            uint8_t *line = out + y * wide_width;
            for (int q = 0; q < 4; q++) {           /* tiles from left to right */
                int square = map.rom[b * 4 + (q >> 1) * 2 + half];
                int tile = (square * 4 + (q & 1) * 2 + (r >> 3 & 1)) & 255;
                int palette = map.rom[0x300 + b] >> (half * 4 + (q >> 1) * 2) & 3, by = r >> 5, screen = col >> 3;
                if (now.wet >= 0 && ram[STAGE] == WATER_STAGE && screen >= WATER_FROM && screen <= WATER_TO && (by == 3 || by == 4) && (palette == 1 || palette == 2))
                    palette = now.wet == 32 || (screen - WATER_FROM) * 16 + (col & 7) * 2 + (by == 3) < now.wet ? 2 : 1;
                const uint8_t *t = ram[STAGE] == LAST_STAGE && camera >> 8 == LAST_SCREEN && screen < LAST_SCREEN ? last_wall(tile) + (r & 7)
                                 : chr_ram + ((f->line_ctrl[y] & 0x10) << 8 | tile << 4 | (r & 7));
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
    const uint8_t *chr;             /* graphics of its own, or 0 */
    int16_t from, to;               /* it is seen only between these */
} sprite_t;
#define MAX_SPRITES 512
#define NO_OBJECT 32
typedef struct { int count; uint32_t wanted; sprite_t s[MAX_SPRITES]; } list_t;
static list_t making, shown;
static uint8_t made[256];           /* the game's list when it was finished */

static void add_sprite(sprite_t s) { if (making.count < MAX_SPRITES) making.s[making.count++] = s; }

/* the list is made anew */
/* objects the game means to show, for tools/flicker.py: not Mega Man blinking after a hit, no hidden ones */
static uint32_t wanted(void) {
    uint32_t all = 0;
    for (int i = 0; i < SLOTS; i++)
        if (ram[Y_OF + i] != FREE && !(ram[TYPE + i] == 0xFF && (ram[0x0420 + i] & 0x20)) && !(i == 0 && (ram[BLINKING] & 2))) all |= 1u << i;
    return all;
}

void hook_sprites_begin(void) {
    if (suspended) return;
    making.count = 0;
    making.wanted = wanted();
}
void hook_sprites_end(void) { if (!suspended) memcpy(made, ram + OAM, sizeof made); }

static int moving_up_down;          /* the picture goes to a room above or below: 1 or 3 */

/* where an object is in the original picture */
static int full_x(int slot) {
    int near = (uint8_t)(ram[X_OF + slot] - ram[CAMERA_X]);
    if (slot < 2 || moving_up_down) return near;
    return near + (int8_t)(ram[SCREEN_OF + slot] - ram[CAMERA_SCREEN] - (ram[X_OF + slot] < ram[CAMERA_X])) * SCREEN;
}

/* ---- enemies up to the edges of the wide picture ---- */
/* The game makes enemies, removes them and lets things hit each other as far as the original
 * picture reaches. These hooks put the wide one in its place, inside the room. The flags they
 * set are those of the comparison just before a branch of the game. */
#define STAGES 10
long wide_refused;                  /* enemies that had to wait because there were 16 already */

static int widened(void) { return wide_width > NES_W && !suspended && ram[STAGE] < STAGES; }

typedef struct { int left, right, first, end; } view_t;     /* the picture and the room, in pixels of the stage */
static int camera_now(void) { return ram[CAMERA_SCREEN] * SCREEN + ram[CAMERA_X]; }
static view_t view(void) {
    load_map();
    int camera = camera_now(), room = room_of(camera >> 8), left = camera - place(camera);
    return (view_t){left, left + wide_width, map.room[room].first * SCREEN, (map.room[room].last + 1) * SCREEN};
}
static int least(int a, int b) { return a < b ? a : b; }
static int most(int a, int b) { return a > b ? a : b; }
/* An enemy begins a little outside the picture and is removed further out, so that it does not do both in turn. */
static int begin_left(void) { view_t v = view(); return most(v.left - 16, v.first); }
static int begin_right(void) { view_t v = view(); return least(v.right + 16, v.end - 1); }

static int entry_place(void) { uint16_t a = rd16zp(6) + rY; return rd(a) << 8 | rd(a + 1); }   /* in the list of enemies */
static void set_edge(int x) { ram[4] = x; ram[5] = x >> 8; }
static void branch_less(int less) { fC = !less; fZ = 0; }

static int refused;                 /* no room for the last one: it stays the next */
static int cleared, rooms_entered;  /* for tools/appear.py: a room is entered when its first enemies are made */
static void look_for_enemies(void) {
    refused = 0;
    if (!suspended && cleared) { cleared = 0; rooms_entered++; }
}
void hook_enemies_right(void) { look_for_enemies(); }
void hook_enemies_left(void) { look_for_enemies(); }
void hook_right_edge(void) {
    if (!widened()) return;
    int water = ram[STAGE] == WATER_STAGE && rd(rd16zp(6) + rY + 3) == WATER;    /* begins when it always did */
    set_edge(refused ? 0 : water ? camera_now() + SCREEN - 1 : begin_right());
}
void hook_right_edge_back(void) { if (widened()) set_edge(begin_right()); }
void hook_left_passed(void) { if (widened()) branch_less(entry_place() <= begin_left()); }
void hook_left_edge(void) { if (widened()) branch_less(refused || entry_place() < begin_left()); }
void hook_enemy_begins(void) { if (widened()) ram[5] = entry_place() >> 8; }
void hook_no_slot(void) { if (widened() && fC) { refused = 1; wide_refused++; } }
void hook_right_next(void) { if (widened() && refused) ram[0x8C]--; }
void hook_left_next(void) { if (widened() && refused) ram[0x8B]++; }

/* When a stage begins the game looks for enemies only to the left of the camera's right edge, and for those
 * further on when it first moves. But they can be seen at once. So all are made before Mega Man arrives. */
#define MAKE_ENEMIES 0xD896
#define DIRECTION 0x8D              /* b0 = the camera moved, others: to the right */
void hook_stage_begins(void) {
    if (!widened()) return;
    uint8_t a = rA, x = rX, y = rY, p = get_p(0);
    c_depth++;                      /* (no save state in between) */
    ram[DIRECTION] = 0x41;
    call_6502(MAKE_ENEMIES);
    ram[DIRECTION] = 1;
    call_6502(MAKE_ENEMIES);
    c_depth--;
    rA = a, rX = x, rY = y;
    set_p(p);
}

/* Where those begin that fly in from the side. The NES shows half of them at once; here they are still outside
 * the picture. If the room ends sooner, then in its wall. */
static int side_left(view_t v) { return most(v.left - 8, v.first); }
static int side_right(view_t v) { return least(v.right + 8, v.end - 1); }

/* one of a row of flying enemies, placed in the picture: $00 and $05 */
void hook_flying_begins(void) {
    if (!widened()) return;
    view_t v = view();
    int x = ram[5] << 8 | ram[0], from = x - camera_now();
    if (from <= 0x10) x = side_left(v);
    else if (from >= 0xE0) x = side_right(v);
    ram[0] = x;
    ram[5] = x >> 8;
}
void hook_from_right_edge(void) {
    if (!widened()) return;
    view_t v = view();
    int x = side_right(v);
    ram[X_OF + rX] = x;
    ram[SCREEN_OF + rX] = x >> 8;
}

static int inside(int slot, int margin) {
    view_t v = view();
    int x = ram[SCREEN_OF + slot] << 8 | ram[X_OF + slot];
    return x >= most(v.left - margin, v.first) && x < least(v.right + margin, v.end);
}
void hook_still_seen(void) { if (widened() && rX >= 2) fZ = inside(rX, rX < FIRST_ENEMY ? 0 : 32); }
void hook_hidden_outside(void) {
    if (!widened()) return;
    view_t v = view();
    int x = ram[SCREEN_OF + rX] << 8 | ram[X_OF + rX];
    rA = x >= most(v.left - 16, v.first + 0x10) && x < least(v.right + 16, v.end - 8) ? 0 : 0x20;
}

/* What hits what is calculated from the camera in 8 bits. $00 and $01 = left and right side of the
 * one, $0E = half the width of the other. */
static int box_of, hit;
void hook_player_box(void) { if (!suspended) box_of = 0; }
void hook_shot_box(void) { if (!suspended) box_of = ram[OBJECT]; }
void hook_hit(void) {
    hit = 0;
    if (!widened() || rX < 2) return;
    int own = full_x(box_of), left = own + (int8_t)(ram[0] - (uint8_t)own), right = left + (uint8_t)(ram[1] - ram[0]);
    int other = full_x(rX);
    hit = other - ram[0x0E] <= right && other + ram[0x0E] >= left;
    fZ = hit;
}
void hook_hit_left(void) { if (hit && !suspended) fC = 1; }
void hook_hit_right(void) { if (hit && !suspended) { fZ = 1; hit = 0; } }

/* removed blocks left of the camera are needed too */
void hook_first_change(void) { if (widened()) fC = rA >= most(view().left, 0) >> 8; }

/* Some rooms change the graphics of the enemies on the way. In the wide picture there may still be
 * some of the old ones: they keep what they had. */
static uint8_t own_chr[SLOTS - FIRST_ENEMY][0x1000], has_own[SLOTS - FIRST_ENEMY];
void hook_new_graphics(void) {
    if (!widened()) return;
    for (int i = 0; i < SLOTS - FIRST_ENEMY; i++)
        if (ram[Y_OF + FIRST_ENEMY + i] != FREE && !has_own[i]) {
            memcpy(own_chr[i], chr_ram, sizeof own_chr[i]);
            has_own[i] = 1;
        }
    /* the game takes 16 frames for it, but the first new one may come sooner */
    int from = FIXED_PTR[0x6B1 + ram[1]];
    memcpy(chr_ram + (FIXED_PTR[0x6B0 + ram[1]] << 8), prg_rom + (from & 3) * 0x4000 + (from >> 2 << 8), 256);
    ram[0x92] = 0;
}
static uint32_t of_stage;            /* objects that are enemies of the stage, not made by another one */
void hook_enemy_made(void) { if (!suspended) of_stage |= 1u << (rX & 31); }
void hook_new_object(void) {
    if (!suspended) of_stage &= ~(1u << (rX & 31));
    if (suspended || rX < FIRST_ENEMY || rX >= SLOTS) return;
    int from = ram[OBJECT] - FIRST_ENEMY, to = rX - FIRST_ENEMY;    /* a shot looks like the one that fires it */
    has_own[to] = from >= 0 && from < SLOTS - FIRST_ENEMY && from != to && has_own[from];
    if (has_own[to]) memcpy(own_chr[to], own_chr[from], sizeof own_chr[to]);
}
void hook_room_cleared(void) {
    if (suspended) return;
    memset(has_own, 0, sizeof has_own);
    cleared = 1;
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
    int entry = ram[SPRITES], object_x = full_x(slot), object_y = ram[DRAW_Y], from = -WIDE_MAX, to = WIDE_MAX * 2;
    if (widened() && slot >= 2 && !moving_up_down) {        /* where the room ends the original picture does, too */
        view_t v = view();
        from = most(v.first - camera_now(), from);
        to = least(v.end - camera_now(), to);
    }
    const uint8_t *own = slot >= FIRST_ENEMY && has_own[slot - FIRST_ENEMY] ? own_chr[slot - FIRST_ENEMY] : 0;
    int lowest = -1;                    /* what is all above the picture stays hidden */
    for (int i = 0; i < count; i++) {
        int y = object_y + (int8_t)rd(0x833A + rd(rd16zp(2) + i));
        if (y < 0xF0 && y > lowest) lowest = y;
    }
    for (int i = 0; i < count; i++) {
        int n = rd(rd16zp(2) + i), dy = (int8_t)rd(0x833A + n), dx = (int8_t)rd((ram[TURNED] ? 0x853A : 0x843A) + n);
        int x = object_x + dx, y = object_y + dy;
        if (y >= 0xF8 || (y < 0 && (object_y >= 0x40 || lowest < 0))) continue;
        int kept = y >= 0 && (uint8_t)object_x + dx >= 0 && (uint8_t)object_x + dx < 256;
        add_sprite((sprite_t){x, y, rd(rd16zp(0) + 2 + i * 2), (rd(rd16zp(0) + 3 + i * 2) ^ ram[TURNED]) | ram[BEHIND], slot, IN_ROOM,
                              kept ? entry + 4 : -1, own, from, to});
        if (kept) entry += 4;
    }
}

/* a digit of the score or a part of an energy bar */
void hook_gauge(void) {
    if (!suspended) add_sprite((sprite_t){ram[0x0C], ram[0x0E], ram[0x0F], ram[0x12], NO_OBJECT, ram[0x0C] < 0x60 ? AT_LEFT_EDGE : IN_MIDDLE, rY + 4, 0, -WIDE_MAX, WIDE_MAX * 2});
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
    shown.wanted = making.wanted;
    for (int i = 0; i < 64; i++) {
        const uint8_t *o = now + i * 4;
        if (memcmp(o, made + i * 4, 4) && o[0] < 0xEF) shown.s[shown.count++] = (sprite_t){o[3], o[0], o[1], o[2], NO_OBJECT, ready ? IN_MIDDLE : IN_ROOM, 0, 0, -WIDE_MAX, WIDE_MAX * 2};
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
        const uint8_t *t = (s->chr ? s->chr : chr_ram + ((f->line_ctrl[y] & 8) << 9)) + ( s->tile << 4 | ((s->attr & 0x80) ? 7 - row : row));
        if (!(t[0] | t[8])) continue;
        for (int b = 0; b < 8; b++) {
            int x = left + b, bit = (s->attr & 0x40) ? b : 7 - b, p = (t[0] >> bit & 1) | (t[8] >> bit & 1) << 1;
            size_t to = (size_t)y * wide_width + x;
            if (!p || x < 0 || x >= wide_width || s->x + b < s->from || s->x + b >= s->to || taken[to]) continue;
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

/* --sprite-log: frame/rooms entered so far, then for each object slot:type:sprites drawn/sprites the NES would show:
 * how far it is inside the picture,x,y:does the game mean to show it:is it an enemy of the stage (or a shot, an item...) */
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
    fprintf(wide_sprite_log, "%ld/%d", frame_no, rooms_entered);
    for (int i = 0; i < SLOTS; i++) {
        if (ram[Y_OF + i] == FREE) of_stage &= ~(1u << i);
        if (all[i] || ram[Y_OF + i] != FREE) fprintf(wide_sprite_log, " %d:%02X:%d/%d:%d,%d,%d:%d:%d", i, ram[TYPE + i] == 0xFF ? ram[ENEMY_TYPE + i] : 0x100 + ram[TYPE + i], all[i], nes[i], inside[i], left[i], top[i], shown.wanted >> i & 1, of_stage >> i & 1);
    }
    fputc('\n', wide_sprite_log);
}

/* ---- the picture ---- */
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
    now.wet = ram[STAGE] == WATER_STAGE ? water() : 0;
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
/* The names in the ending leave to the right. There the game still has them, as far as it did not write new ones.
 * The strip closes when the way home ends, or half a name would stay in the last picture. */
#define NAMES_TOP 144
#define STILL_THERE 200             /* pixels */
static void draw_names(uint8_t *out, int at) {
    const ppu_frame_t *f = ppu_frame();
    int margin = (wide_width - NES_W) / 2, wide = at < margin ? STILL_THERE * at / margin : STILL_THERE;
    for (int y = NAMES_TOP; y < NES_H; y++)
        for (int x = 0; x < wide && at + NES_W + x < wide_width; x++) {
            int from = NES_W + x + f->line_x[y], line = (f->line_y[y] + y) % 240, t = ppu_tile(from >> 3 & 63, line >> 3), bit = 7 - (from & 7);
            const uint8_t *c = chr_ram + ((f->line_ctrl[y] & 0x10) << 8 | (t & 255) << 4 | (line & 7));
            int p = (c[0] >> bit & 1) | (c[8] >> bit & 1) << 1;
            out[y * wide_width + at + NES_W + x] = p ? (t >> 8) << 2 | p : 0;
        }
}

static int draw_room(uint8_t *bg) {
    const ppu_frame_t *f = ppu_frame();
    int row[NES_H];
    for (int y = 0; y < NES_H; y++) row[y] = (f->line_y[y] + y) % 240;
    int at = place(now.camera);
    if (!now.up_down) {
        draw_map(bg, now.camera, at, 0, NES_H, row);
        if (ram[STAGE] == ENDING) draw_names(bg, at);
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
    /* (if they agree ours is taken: the original one sometimes has a wrong line at the top, where a TV did not show it) */
    if (!wide_in_room || (!now.up_down && match < 100) || wide_width == NES_W)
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
        memset(has_own, 0, sizeof has_own);
    }
    return 0;
}

size_t wide_trial_state(uint8_t *buf, int save) { (void)buf; (void)save; return 0; }     /* (the hooks do nothing in a trial run) */
