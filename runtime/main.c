/* SDL2 front end, I/O dispatch, scheduling and test hooks. */
#include <stdlib.h>
#include <string.h>
#define SDL_MAIN_HANDLED
#include <SDL.h>
#include "nes.h"
#include "runtime.h"

uint8_t pad_state;
static uint8_t pad_shift, pad_strobe;

/* options */
static int opt_headless, opt_fast, opt_scale = 3;
static long opt_frames = -1;
static const char *opt_replay, *opt_record, *opt_ramlog, *opt_coverage;
static long opt_shot_frame = -1;
static const char *opt_shot_file;
static int opt_shot_every;
static const char *opt_shot_dir;
static FILE *ramdump_f;
static FILE *wav_f;
static uint32_t wav_samples;

static void wav_header(FILE *f, uint32_t n) {
    uint32_t rate = APU_RATE, bytes = n * 2;
    uint8_t h[44] = {'R','I','F','F',0,0,0,0,'W','A','V','E','f','m','t',' ',16,0,0,0,1,0,1,0,
                     0,0,0,0,0,0,0,0,2,0,16,0,'d','a','t','a',0,0,0,0};
    uint32_t riff = 36 + bytes, brate = rate * 2;
    memcpy(h + 4, &riff, 4); memcpy(h + 24, &rate, 4); memcpy(h + 28, &brate, 4); memcpy(h + 40, &bytes, 4);
    fseek(f, 0, SEEK_SET);
    fwrite(h, 1, 44, f);
    fseek(f, 0, SEEK_END);
}
#define MAX_POKES 32
static struct { uint16_t addr; uint8_t val; long from, to; } pokes[MAX_POKES];
static int npokes;

/* save states */
static const char *opt_save_file, *opt_load_file;
static long opt_save_at = -1;
static const char *quick_save_path = "megaman.sav";
static int boundary_pending, save_req, load_req;

/* state */
long frame_no;
static SDL_Window *win;
static SDL_Renderer *ren;
static SDL_Texture *tex;
static SDL_AudioDeviceID audio_dev;
static SDL_GameController *pad;
static FILE *record_f, *ramlog_f;

/* input log: entry i is the pad state latched at the end of frame i+1
 * (replay file contents, extended by the bot) */
static uint8_t *input_log;
static long input_len, input_cap;

uint8_t input_get(long i) { return (i >= 0 && i < input_len) ? input_log[i] : 0; }
void input_set(long i, uint8_t b) {
    if (i < 0) return;
    if (i >= input_cap) {
        long n = input_cap ? input_cap : 4096;
        while (n <= i) n *= 2;
        input_log = realloc(input_log, n);
        memset(input_log + input_cap, 0, n - input_cap);
        input_cap = n;
    }
    input_log[i] = b;
    if (i >= input_len) input_len = i + 1;
}
void input_truncate(long len) { if (len < input_len) input_len = len < 0 ? 0 : len; }
static uint8_t record_last = 0xFF;
static long record_run;
static uint64_t next_frame_tick;

/* ---- input ---- */
static const char btn_chars[] = "ABsSUDLR";

static uint8_t parse_buttons(const char *s) {
    uint8_t b = 0;
    for (; *s; s++)
        for (int i = 0; i < 8; i++)
            if (*s == btn_chars[i]) b |= 1 << i;
    return b;
}

static void format_buttons(uint8_t b, char *out) {
    int n = 0;
    for (int i = 0; i < 8; i++)
        if (b & (1 << i)) out[n++] = btn_chars[i];
    if (!n) out[n++] = '.';
    out[n] = 0;
}

static void record_flush(void) {
    if (record_f && record_run) {
        char buf[16];
        format_buttons(record_last, buf);
        fprintf(record_f, "%ld %s\n", record_run, buf);
        record_run = 0;
    }
}

static uint8_t read_live_input(void) {
    uint8_t b = 0;
    const Uint8 *k = SDL_GetKeyboardState(NULL);
    if (k[SDL_SCANCODE_X]) b |= 0x01;
    if (k[SDL_SCANCODE_Z]) b |= 0x02;
    if (k[SDL_SCANCODE_RSHIFT] || k[SDL_SCANCODE_BACKSPACE]) b |= 0x04;
    if (k[SDL_SCANCODE_RETURN]) b |= 0x08;
    if (k[SDL_SCANCODE_UP]) b |= 0x10;
    if (k[SDL_SCANCODE_DOWN]) b |= 0x20;
    if (k[SDL_SCANCODE_LEFT]) b |= 0x40;
    if (k[SDL_SCANCODE_RIGHT]) b |= 0x80;
    if (pad) {
        if (SDL_GameControllerGetButton(pad, SDL_CONTROLLER_BUTTON_A)) b |= 0x01;
        if (SDL_GameControllerGetButton(pad, SDL_CONTROLLER_BUTTON_X) ||
            SDL_GameControllerGetButton(pad, SDL_CONTROLLER_BUTTON_B)) b |= 0x02;
        if (SDL_GameControllerGetButton(pad, SDL_CONTROLLER_BUTTON_BACK)) b |= 0x04;
        if (SDL_GameControllerGetButton(pad, SDL_CONTROLLER_BUTTON_START)) b |= 0x08;
        int ax = SDL_GameControllerGetAxis(pad, SDL_CONTROLLER_AXIS_LEFTX);
        int ay = SDL_GameControllerGetAxis(pad, SDL_CONTROLLER_AXIS_LEFTY);
        if (SDL_GameControllerGetButton(pad, SDL_CONTROLLER_BUTTON_DPAD_UP) || ay < -16000) b |= 0x10;
        if (SDL_GameControllerGetButton(pad, SDL_CONTROLLER_BUTTON_DPAD_DOWN) || ay > 16000) b |= 0x20;
        if (SDL_GameControllerGetButton(pad, SDL_CONTROLLER_BUTTON_DPAD_LEFT) || ax < -16000) b |= 0x40;
        if (SDL_GameControllerGetButton(pad, SDL_CONTROLLER_BUTTON_DPAD_RIGHT) || ax > 16000) b |= 0x80;
    }
    /* no opposing directions */
    if ((b & 0x30) == 0x30) b &= ~0x30;
    if ((b & 0xC0) == 0xC0) b &= ~0xC0;
    return b;
}

static int load_replay(const char *path) {
    FILE *f = fopen(path, "r");
    if (!f) return 0;
    char buf[64];
    long n, pos = 0;
    while (fscanf(f, "%ld %63s", &n, buf) == 2) {
        uint8_t b = parse_buttons(buf);
        for (long k = 0; k < n; k++) input_set(pos++, b);
    }
    fclose(f);
    return 1;
}

static uint8_t next_input(void) {
    long i = frame_no - 1;
    if (i < input_len || bot_active()) return input_get(i);
    if (opt_headless) return 0;
    return read_live_input();
}

size_t io_state(uint8_t *buf, int save) {
    size_t o = 0;
    STATE_FIELD(buf, o, save, frame_no);
    STATE_FIELD(buf, o, save, pad_state);
    STATE_FIELD(buf, o, save, pad_shift);
    STATE_FIELD(buf, o, save, pad_strobe);
    return o;
}

/* ---- I/O ---- */
uint8_t io_read(uint16_t a) {
    if (a < 0x4000) return ppu_read(a);
    if (a == 0x4016) {
        uint8_t r;
        if (pad_strobe) r = pad_state & 1;
        else { r = pad_shift & 1; pad_shift = (pad_shift >> 1) | 0x80; }
        return r | 0x40;
    }
    if (a == 0x4017) return 0x40;
    if (a == 0x4015) return apu_read(a);
    return 0;
}

void io_write(uint16_t a, uint8_t v) {
    if (a < 0x4000) { ppu_write(a, v); return; }
    if (a == 0x4014) { ppu_oam_dma(v); return; }
    if (a == 0x4016) {
        pad_strobe = v & 1;
        if (pad_strobe) pad_shift = pad_state;
        return;
    }
    if (a <= 0x4017) apu_write(a, v);
}

/* ---- scheduling ---- */
static void frame_boundary(uint16_t pc) {
    if (opt_save_file && frame_no == opt_save_at) {
        if (!state_save_file(opt_save_file, pc)) fatal("cannot write %s", opt_save_file);
        if (verbose) fprintf(stderr, "saved state at frame %ld\n", frame_no);
    }
    if (save_req) {
        save_req = 0;
        fprintf(stderr, state_save_file(quick_save_path, pc) ? "state saved to %s\n" : "cannot save %s\n",
                quick_save_path);
    }
    if (load_req) {
        load_req = 0;
        uint8_t *b = state_load_file(quick_save_path);
        if (b) state_restore(b);   /* does not return (buffer is leaked once per load) */
        fprintf(stderr, "no save state in %s\n", quick_save_path);
    }
    if (bot_active()) bot_boundary(pc);
}

void sync(uint16_t pc) {
    ppu_catchup();
    if (boundary_pending) {
        /* first instruction boundary after a frame completed: the place where
         * states are saved/loaded (before the vblank NMI is taken) */
        boundary_pending = 0;
        frame_boundary(pc);
    }
    if (nmi_pending) {
        nmi_pending = 0;
        do_nmi(pc);
    }
    next_event = ppu_next_event();
}

/* ---- output helpers ---- */
static void save_bmp(const char *path) {
    SDL_Surface *s = SDL_CreateRGBSurfaceWithFormatFrom(framebuffer, NES_W, NES_H, 32, NES_W * 4,
                                                        SDL_PIXELFORMAT_XRGB8888);
    if (s) {
        SDL_SaveBMP(s, path);
        SDL_FreeSurface(s);
    }
}

static uint32_t fnv1a(const uint8_t *p, size_t n, uint32_t h) {
    for (size_t i = 0; i < n; i++) { h ^= p[i]; h *= 16777619u; }
    return h;
}

void runtime_shutdown(void) {
    if (verbose) runtime_stats();
    record_flush();
    if (record_f) { fclose(record_f); record_f = NULL; }
    if (ramlog_f) { fclose(ramlog_f); ramlog_f = NULL; }
    if (ramdump_f) { fclose(ramdump_f); ramdump_f = NULL; }
    if (wav_f) { wav_header(wav_f, wav_samples); fclose(wav_f); wav_f = NULL; }
    if (opt_coverage) coverage_write(opt_coverage);
    if (audio_dev) SDL_CloseAudioDevice(audio_dev);
    SDL_Quit();
}

static void pace_and_audio(void) {
    int16_t buf[4096];
    int n;
    while ((n = apu_take_samples(buf, 4096)) > 0) {
        if (audio_dev) SDL_QueueAudio(audio_dev, buf, n * 2);
        if (wav_f) { fwrite(buf, 2, n, wav_f); wav_samples += n; }
    }
    if (opt_fast) return;
    if (audio_dev) {
        /* sync to the audio clock: keep ~3 frames queued */
        const Uint32 target = (APU_RATE / 60) * 3 * 2;
        while (SDL_GetQueuedAudioSize(audio_dev) > target) SDL_Delay(1);
    } else {
        uint64_t freq = SDL_GetPerformanceFrequency();
        uint64_t frame = (uint64_t)(freq / 60.0988);
        uint64_t now = SDL_GetPerformanceCounter();
        if (next_frame_tick == 0 || now > next_frame_tick + frame * 4) next_frame_tick = now;
        while (SDL_GetPerformanceCounter() < next_frame_tick) SDL_Delay(0);
        next_frame_tick += frame;
    }
}

void frame_complete(void) {
    frame_no++;

    if (ramlog_f) {
        /* RAM hash skips the dead part of the stack page ($0100..$0100+S),
         * which holds leftovers of earlier pushes, not program state */
        uint32_t h = fnv1a(ram, 0x100, 2166136261u);
        h = fnv1a(ram + 0x101 + rS, 0xFF - rS, h);
        h = fnv1a(ram + 0x200, 0x600, h);
        uint32_t fh = fnv1a((const uint8_t *)framebuffer, sizeof framebuffer, 2166136261u);
        fprintf(ramlog_f, "%ld %08X %llu %08X\n", frame_no, h, (unsigned long long)cycles, fh);
    }
    if (ramdump_f) fwrite(ram, 1, sizeof ram, ramdump_f);
    /* test pokes: forced RAM values, applied identically in every mode */
    for (int i = 0; i < npokes; i++)
        if (frame_no >= pokes[i].from && frame_no <= pokes[i].to) ram[pokes[i].addr & 0x7FF] = pokes[i].val;
    if (opt_shot_file && frame_no == opt_shot_frame) save_bmp(opt_shot_file);
    if (opt_shot_dir && opt_shot_every && frame_no % opt_shot_every == 0) {
        char path[512];
        snprintf(path, sizeof path, "%s/frame%06ld.bmp", opt_shot_dir, frame_no);
        save_bmp(path);
    }

    if (!opt_headless) {
        SDL_Event e;
        while (SDL_PollEvent(&e)) {
            if (e.type == SDL_QUIT ||
                (e.type == SDL_KEYDOWN && e.key.keysym.scancode == SDL_SCANCODE_ESCAPE)) {
                runtime_shutdown();
                exit(0);
            }
            if (e.type == SDL_CONTROLLERDEVICEADDED && !pad) pad = SDL_GameControllerOpen(e.cdevice.which);
            if (e.type == SDL_KEYDOWN && !e.key.repeat) {
                if (e.key.keysym.scancode == SDL_SCANCODE_F5) save_req = 1;
                if (e.key.keysym.scancode == SDL_SCANCODE_F7) load_req = 1;
            }
        }
        SDL_UpdateTexture(tex, NULL, framebuffer, NES_W * 4);
        SDL_RenderClear(ren);
        SDL_RenderCopy(ren, tex, NULL, NULL);
        SDL_RenderPresent(ren);
        pace_and_audio();
    } else {
        int16_t buf[4096];
        int n;
        while ((n = apu_take_samples(buf, 4096)) > 0)
            if (wav_f) { fwrite(buf, 2, n, wav_f); wav_samples += n; }
    }

    pad_state = next_input();
    if (record_f) {
        if (pad_state != record_last) { record_flush(); record_last = pad_state; }
        record_run++;
    }

    boundary_pending = 1;
    next_event = cycles;   /* make sure sync() runs at the next instruction */

    if (opt_frames >= 0 && frame_no >= opt_frames) {
        runtime_shutdown();
        exit(0);
    }
}

static void usage(void) {
    fprintf(stderr,
            "usage: megaman [options]\n"
            "  --interp            run everything through the 6502 interpreter (reference)\n"
            "  --headless          no window/audio, run as fast as possible\n"
            "  --fast              no frame pacing\n"
            "  --frames N          exit after N frames\n"
            "  --scale N           window scale (default 3)\n"
            "  --replay FILE       play inputs from FILE (lines: <frames> <buttons ABsSUDLR or .>)\n"
            "  --record FILE       record inputs to FILE\n"
            "  --ramlog FILE       write per-frame RAM hash\n"
            "  --shot N FILE       save BMP screenshot at frame N\n"
            "  --shots DIR K       save BMP every K frames into DIR\n"
            "  --coverage FILE     merge interpreter coverage into FILE on exit\n"
            "  --ramdump FILE      append raw 2KB RAM per frame to FILE\n"
            "  --wav FILE          write audio output to a WAV file\n"
            "  --poke ADDR=VAL[@FROM-TO]  force RAM byte every frame (hex), optionally only\n"
            "                      in frames FROM..TO (decimal), for testing\n"
            "  --save-at N FILE    write a save state at frame N\n"
            "  --load FILE         start from a save state\n"
            "  --bot OUT           input-search bot (see runtime/bot.c), writes replay OUT\n"
            "  --bot-start N / --bot-trials K / --bot-chunk L / --bot-max N / --bot-seed S\n"
            "  -v                  verbose\n"
            "keys: arrows, X=A, Z=B, Enter=Start, RShift/Backspace=Select, F5=save state, F7=load, Esc=quit\n");
    exit(2);
}

int main(int argc, char **argv) {
    for (int i = 1; i < argc; i++) {
        const char *a = argv[i];
#define NEED(n) if (i + (n) >= argc) usage();
        if (!strcmp(a, "--interp")) force_interp = 1;
        else if (!strcmp(a, "--headless")) opt_headless = 1;
        else if (!strcmp(a, "--fast")) opt_fast = 1;
        else if (!strcmp(a, "-v")) verbose = 1;
        else if (!strcmp(a, "--frames")) { NEED(1); opt_frames = atol(argv[++i]); }
        else if (!strcmp(a, "--scale")) { NEED(1); opt_scale = atoi(argv[++i]); }
        else if (!strcmp(a, "--replay")) { NEED(1); opt_replay = argv[++i]; }
        else if (!strcmp(a, "--record")) { NEED(1); opt_record = argv[++i]; }
        else if (!strcmp(a, "--ramlog")) { NEED(1); opt_ramlog = argv[++i]; }
        else if (!strcmp(a, "--coverage")) { NEED(1); opt_coverage = argv[++i]; }
        else if (!strcmp(a, "--wav")) { NEED(1); if (!(wav_f = fopen(argv[++i], "wb"))) usage(); wav_header(wav_f, 0); }
        else if (!strcmp(a, "--ramdump")) { NEED(1); if (!(ramdump_f = fopen(argv[++i], "wb"))) usage(); }
        else if (!strcmp(a, "--poke")) {
            NEED(1);
            unsigned ad, va;
            long from = 0, to = 0x7FFFFFFF;
            const char *spec = argv[++i];
            if (sscanf(spec, "%x=%x", &ad, &va) != 2 || npokes >= MAX_POKES) usage();
            const char *at = strchr(spec, '@');
            if (at && sscanf(at + 1, "%ld-%ld", &from, &to) != 2) usage();
            pokes[npokes].addr = ad; pokes[npokes].val = va;
            pokes[npokes].from = from; pokes[npokes].to = to; npokes++;
        }
        else if (!strcmp(a, "--save-at")) { NEED(2); opt_save_at = atol(argv[++i]); opt_save_file = argv[++i]; }
        else if (!strcmp(a, "--load")) { NEED(1); opt_load_file = argv[++i]; }
        else if (bot_parse(argc, argv, &i)) {}
        else if (!strcmp(a, "--shot")) { NEED(2); opt_shot_frame = atol(argv[++i]); opt_shot_file = argv[++i]; }
        else if (!strcmp(a, "--shots")) { NEED(2); opt_shot_dir = argv[++i]; opt_shot_every = atoi(argv[++i]); }
        else usage();
    }

    if (opt_replay && !load_replay(opt_replay)) { fprintf(stderr, "cannot open %s\n", opt_replay); return 1; }
    if (opt_record && !(record_f = fopen(opt_record, "w"))) { fprintf(stderr, "cannot open %s\n", opt_record); return 1; }
    if (opt_ramlog && !(ramlog_f = fopen(opt_ramlog, "w"))) { fprintf(stderr, "cannot open %s\n", opt_ramlog); return 1; }

    SDL_SetMainReady();
    if (opt_headless) {
        SDL_Init(0);
    } else {
        if (SDL_Init(SDL_INIT_VIDEO | SDL_INIT_AUDIO | SDL_INIT_GAMECONTROLLER) < 0) {
            fprintf(stderr, "SDL_Init: %s\n", SDL_GetError());
            return 1;
        }
        win = SDL_CreateWindow("Mega Man", SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED,
                               NES_W * opt_scale, NES_H * opt_scale, SDL_WINDOW_RESIZABLE);
        ren = SDL_CreateRenderer(win, -1, SDL_RENDERER_ACCELERATED);
        if (!ren) ren = SDL_CreateRenderer(win, -1, 0);
        SDL_RenderSetLogicalSize(ren, NES_W, NES_H);
        SDL_RenderSetIntegerScale(ren, SDL_TRUE);
        tex = SDL_CreateTexture(ren, SDL_PIXELFORMAT_XRGB8888, SDL_TEXTUREACCESS_STREAMING, NES_W, NES_H);
        SDL_AudioSpec want = {0}, have;
        want.freq = APU_RATE;
        want.format = AUDIO_S16SYS;
        want.channels = 1;
        want.samples = 1024;
        audio_dev = SDL_OpenAudioDevice(NULL, 0, &want, &have, 0);
        if (audio_dev) SDL_PauseAudioDevice(audio_dev, 0);
        else fprintf(stderr, "audio unavailable: %s\n", SDL_GetError());
        if (verbose) fprintf(stderr, "video driver %s, audio %s\n", SDL_GetCurrentVideoDriver(),
                             audio_dev ? SDL_GetCurrentAudioDriver() : "none");
        for (int j = 0; j < SDL_NumJoysticks(); j++)
            if (SDL_IsGameController(j)) { pad = SDL_GameControllerOpen(j); break; }
    }

    ppu_reset();
    apu_reset();
    memset(ram, 0, sizeof ram);
    prg_bank = 0;
    bank_ptr = prg_rom;
    cycles = 7;
    next_event = 0;

    uint16_t start = rd(0xFFFC) | (rd(0xFFFD) << 8);
    static int loaded;
    if (setjmp(top_jmp)) start = top_resume;
    if (opt_load_file && !loaded) {
        loaded = 1;
        uint8_t *b = state_load_file(opt_load_file);
        if (!b) { fprintf(stderr, "cannot load state %s\n", opt_load_file); return 1; }
        state_restore(b);
    }
    ssp = 0;
    next_fn = NULL;
    next_pending = 0;
    dispatch(start);
    run_trampoline();
    fatal("top-level code returned (ssp=%d)", ssp);
    return 1;
}
