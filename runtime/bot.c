/* Input-search bot used to produce test replays that reach deep into stages
 * (boss fights) without hand play.
 *
 * From a base save state it tries K random input chunks of L frames, keeps the
 * one with the best progress score, commits it to the input log and continues
 * from there. If progress stalls it rolls back to the best state seen so far.
 * Runs are deterministic, so the resulting input log replays the same game
 * from power-on (with the same --poke options).
 *
 * Score (RAM addresses from the Data Crystal RAM map):
 *   outside boss fights: Mega Man's screen ($20) * 256 + X pixel ($22)
 *     plus a bonus per distinct screen reached (vertical sections)
 *   boss fight ($06C1 boss energy > 0): big bonus + damage dealt
 *   boss defeated (energy back to 0 after the fight started): done
 */
#include <stdlib.h>
#include <string.h>
#include "nes.h"
#include "runtime.h"

#define MAXL 256

static int active;
static const char *out_path;
static long start_frame = 0;
static int K = 12, L = 48;
static long max_frames = 60000;
static unsigned rng = 12345;

static int started, trial, steps, stuck;
static long base_frame, gbest_frame;
static double base_score, best_trial, gbest_score;
static uint8_t *base, *best, *gbest;
static size_t ssize;
static uint8_t best_chunk[MAXL];
static uint8_t best_scr, best_x, best_boss, base_scr, base_x, base_boss, gbest_boss;
static int boss_phase_base;     /* base state is inside a boss fight */
static int finished;
static long finish_frame;
static uint8_t screens_seen[256];

static unsigned rnd(void) { rng = rng * 1103515245u + 12345u; return (rng >> 16) & 0x7FFF; }

int bot_active(void) { return active; }

int bot_parse(int argc, char **argv, int *i) {
    const char *a = argv[*i];
#define ARG (*i + 1 < argc ? argv[++*i] : (fatal("missing value for %s", a), ""))
    if (!strcmp(a, "--bot")) { active = 1; out_path = ARG; return 1; }
    if (!strcmp(a, "--bot-start")) { start_frame = atol(ARG); return 1; }
    if (!strcmp(a, "--bot-trials")) { K = atoi(ARG); return 1; }
    if (!strcmp(a, "--bot-chunk")) { L = atoi(ARG); if (L > MAXL) L = MAXL; return 1; }
    if (!strcmp(a, "--bot-max")) { max_frames = atol(ARG); return 1; }
    if (!strcmp(a, "--bot-seed")) { rng = (unsigned)atol(ARG); return 1; }
    return 0;
}

static int in_boss(void) { return ram[0x6C1] > 0; }

static double score(void) {
    if (boss_phase_base && !in_boss()) return 1e9;            /* boss defeated */
    if (in_boss()) return 1e7 + (28 - ram[0x6C1]) * 1e4;
    double s = ram[0x20] * 256.0 + ram[0x22];
    int distinct = 0;
    for (int k = 0; k < 256; k++) distinct += screens_seen[k];
    if (!screens_seen[ram[0x20]]) distinct++;
    return s + distinct * 4096.0;
}

static void random_chunk(void) {
    long f = base_frame;
    int pos = 0;
    while (pos < L) {
        int run = 4 + rnd() % 28;
        uint8_t b = 0;
        int d = rnd() % 100;
        if (d < 55) b |= 0x80;            /* right */
        else if (d < 68) b |= 0x40;       /* left */
        else if (d < 80) b |= 0x10;       /* up (ladders) */
        else if (d < 88) b |= 0x20;       /* down */
        if (rnd() % 100 < 45) b |= 0x01;  /* jump */
        if (rnd() % 100 < 50) b |= 0x02;  /* shoot */
        for (int k = 0; k < run && pos < L; k++, pos++) input_set(f + pos, b);
    }
}

static void write_output(long upto) {
    FILE *f = fopen(out_path, "w");
    if (!f) fatal("cannot write %s", out_path);
    static const char chars[] = "ABsSUDLR";
    long i = 0;
    while (i < upto) {
        uint8_t b = input_get(i);
        long j = i;
        while (j < upto && input_get(j) == b) j++;
        char buf[16];
        int n = 0;
        for (int k = 0; k < 8; k++) if (b & (1 << k)) buf[n++] = chars[k];
        if (!n) buf[n++] = '.';
        buf[n] = 0;
        fprintf(f, "%ld %s\n", j - i, buf);
        i = j;
    }
    fclose(f);
}

void bot_boundary(uint16_t pc) {
    long F = frame_no;
    if (finished) {
        if (F >= finish_frame) {
            write_output(finish_frame);
            fprintf(stderr, "bot: done at frame %ld, replay written to %s\n", finish_frame, out_path);
            runtime_shutdown();
            exit(0);
        }
        return;
    }
    if (!started) {
        if (F < start_frame) return;
        started = 1;
        ssize = state_size();
        base = malloc(ssize); best = malloc(ssize); gbest = malloc(ssize);
        state_capture(base, pc);
        memcpy(gbest, base, ssize);
        base_frame = gbest_frame = F;
        base_score = gbest_score = score();
        best_trial = -1e18;
        trial = 0;
        random_chunk();
        input_truncate(base_frame + L);
        return;
    }
    if (F - base_frame < L) return;

    /* trial finished */
    double s = score();
    if (s > best_trial) {
        best_trial = s;
        for (int k = 0; k < L; k++) best_chunk[k] = input_get(base_frame + k);
        state_capture(best, pc);
        best_scr = ram[0x20]; best_x = ram[0x22]; best_boss = ram[0x6C1];
    }
    if (++trial < K) {
        random_chunk();
        state_restore(base);
    }

    /* commit the best trial */
    for (int k = 0; k < L; k++) input_set(base_frame + k, best_chunk[k]);
    { uint8_t *t = base; base = best; best = t; }
    base_frame += L;
    base_score = best_trial;
    steps++;
    base_scr = best_scr; base_x = best_x; base_boss = best_boss;
    screens_seen[base_scr] = 1;
    boss_phase_base = base_boss > 0;
    if (best_trial >= 1e9) {
        finished = 1;
        finish_frame = base_frame + 900;
        for (long k = base_frame; k < finish_frame; k++) input_set(k, 0);
        input_truncate(finish_frame);
        fprintf(stderr, "bot: boss defeated at frame %ld\n", base_frame);
        state_restore(base);
    }
    if (best_trial > gbest_score) {
        gbest_score = best_trial;
        gbest_frame = base_frame;
        memcpy(gbest, base, ssize);
        gbest_boss = base_boss;
        stuck = 0;
    } else if (++stuck > 25) {
        /* roll back to the best state seen and try a different path */
        memcpy(base, gbest, ssize);
        base_frame = gbest_frame;
        base_boss = gbest_boss;
        boss_phase_base = base_boss > 0;
        stuck = 0;
        fprintf(stderr, "bot: stalled, rolling back to frame %ld\n", base_frame);
    }
    if (steps % 10 == 0)
        fprintf(stderr, "bot: frame %ld score %.0f best %.0f (screen %d x %d boss %d)\n",
                base_frame, base_score, gbest_score, base_scr, base_x, base_boss);
    if (base_frame - start_frame > max_frames) {
        write_output(base_frame);
        fprintf(stderr, "bot: gave up after %ld frames (best score %.0f), partial replay in %s\n",
                base_frame - start_frame, gbest_score, out_path);
        runtime_shutdown();
        exit(1);
    }
    trial = 0;
    best_trial = -1e18;
    random_chunk();
    input_truncate(base_frame + L);
    state_restore(base);
}
