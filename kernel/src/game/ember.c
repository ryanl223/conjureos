#include "game/ember.h"
#include "linux/process.h"
#include "frame.h"
#include "gfx.h"
#include "input.h"
#include "io.h"
#include "lib.h"
#include "time.h"

// The kernel is built without floating point, so positions and speeds are
// fixed point: FP units to the pixel, speeds in units per frame.
#define FP 256

#define FIELD_TOP    24  // the strip above it holds the score
#define PLAYER_HALF  6
#define SHARD_HALF   5
#define FUEL_HALF    5
#define MAX_SHARDS   20
#define MAX_PARTICLES 96
#define NSTARS       80

#define COL_BG     0x0b0d14
#define COL_EMBER  0xff8a2a
#define COL_CORE   0xffe9a8
#define COL_FUEL   0xffd23f
#define COL_SHARD  0x6fd3ff
#define COL_FROST  0xe8f8ff
#define COL_TEXT   0xc8ccd8
#define COL_DIM    0x5a6072

enum { KEY_W = 0x1a, KEY_S = 0x16, KEY_D = 0x07 };  // KEY_A is in input.h
enum { TITLE, PLAYING, OVER };

typedef struct { int x, y, vx, vy; } body_t;
typedef struct { body_t b; int arming; } shard_t;  // harmless while arming counts down
typedef struct { body_t b; int life, max_life; uint32_t color; } particle_t;

static int state, score, best, frame, over_frames;
static body_t player, fuel;
static shard_t shards[MAX_SHARDS];
static int nshards;
static particle_t particles[MAX_PARTICLES];
static struct { int x, y; uint32_t color; } stars[NSTARS];
static uint32_t rng;

// Sixteen directions round the circle, as (cos, sin) times 256.
static const int16_t dirs[16][2] = {
    {256, 0}, {237, 98}, {181, 181}, {98, 237}, {0, 256}, {-98, 237}, {-181, 181}, {-237, 98},
    {-256, 0}, {-237, -98}, {-181, -181}, {-98, -237}, {0, -256}, {98, -237}, {181, -181}, {237, -98},
};

static uint32_t rnd(void) {
    rng ^= rng << 13;
    rng ^= rng >> 17;
    rng ^= rng << 5;
    return rng;
}

static int rnd_range(int lo, int hi) {
    return lo + (int)(rnd() % (uint32_t)(hi - lo + 1));
}

static int iabs(int v) {
    return v < 0 ? -v : v;
}

static uint32_t fade(uint32_t c, int num, int den) {
    uint32_t r = ((c >> 16) & 0xff) * num / den, g = ((c >> 8) & 0xff) * num / den, b = (c & 0xff) * num / den;
    return (r << 16) | (g << 8) | b;
}

static bool held(uint8_t a, uint8_t b) {
    return input_key_down(a) || input_key_down(b);
}

static void burst(int x, int y, int count, uint32_t color, int speed, int life) {
    for (int i = 0; i < MAX_PARTICLES && count; i++) {
        particle_t *p = &particles[i];
        if (p->life > 0) continue;
        const int16_t *d = dirs[rnd() % 16];
        int v = speed ? rnd_range(speed / 3, speed) : 0;
        *p = (particle_t){{x, y, d[0] * v / 256, d[1] * v / 256}, life, life, color};
        count--;
    }
}

// A random spot on the field, at least keep_away pixels from the player.
static void place(body_t *b, int margin, int keep_away) {
    for (int tries = 0; tries < 50; tries++) {
        b->x = rnd_range(margin, GFX_W - margin) * FP;
        b->y = rnd_range(FIELD_TOP + margin, GFX_H - margin) * FP;
        if (iabs(b->x - player.x) + iabs(b->y - player.y) >= keep_away * FP) return;
    }
}

static void add_shard(void) {
    if (nshards == MAX_SHARDS) return;
    shard_t *s = &shards[nshards++];
    place(&s->b, 20, 160);
    // Never straight along an axis: those just pace back and forth.
    unsigned d = rnd() % 16;
    if (d % 4 == 0) d++;
    int speed = 380 + score * 8;
    if (speed > 900) speed = 900;
    s->b.vx = dirs[d][0] * speed / 256;
    s->b.vy = dirs[d][1] * speed / 256;
    s->arming = 60;
}

static void start_game(void) {
    score = 0;
    nshards = 0;
    memset(particles, 0, sizeof particles);
    player = (body_t){GFX_W / 2 * FP, (FIELD_TOP + GFX_H) / 2 * FP, 0, 0};
    place(&fuel, 24, 80);
    add_shard();
    add_shard();
    state = PLAYING;
}

static void update_particles(void) {
    for (int i = 0; i < MAX_PARTICLES; i++) {
        particle_t *p = &particles[i];
        if (p->life <= 0) continue;
        p->b.x += p->b.vx;
        p->b.y += p->b.vy;
        p->life--;
    }
}

static void update_player(void) {
    int ax = held(KEY_RIGHT, KEY_D) - held(KEY_LEFT, KEY_A);
    int ay = held(KEY_DOWN, KEY_S) - held(KEY_UP, KEY_W);
    // Thrust against drag: speed settles at 16 times the thrust.
    player.vx += ax * 64 - player.vx / 16;
    player.vy += ay * 64 - player.vy / 16;
    if (!ax && iabs(player.vx) < 16) player.vx = 0;
    if (!ay && iabs(player.vy) < 16) player.vy = 0;
    player.x += player.vx;
    player.y += player.vy;

    int min_x = PLAYER_HALF * FP, max_x = (GFX_W - PLAYER_HALF) * FP;
    int min_y = (FIELD_TOP + PLAYER_HALF) * FP, max_y = (GFX_H - PLAYER_HALF) * FP;
    if (player.x < min_x) { player.x = min_x; player.vx = 0; }
    if (player.x > max_x) { player.x = max_x; player.vx = 0; }
    if (player.y < min_y) { player.y = min_y; player.vy = 0; }
    if (player.y > max_y) { player.y = max_y; player.vy = 0; }

    if ((player.vx || player.vy) && frame % 2 == 0) burst(player.x, player.y, 1, COL_EMBER, 0, 18);
}

static void update_shards(void) {
    int min_x = SHARD_HALF * FP, max_x = (GFX_W - SHARD_HALF) * FP;
    int min_y = (FIELD_TOP + SHARD_HALF) * FP, max_y = (GFX_H - SHARD_HALF) * FP;
    int reach = (PLAYER_HALF - 1 + SHARD_HALF) * FP;  // a pixel of mercy
    for (int i = 0; i < nshards; i++) {
        shard_t *s = &shards[i];
        s->b.x += s->b.vx;
        s->b.y += s->b.vy;
        if (s->b.x < min_x) { s->b.x = min_x; s->b.vx = -s->b.vx; }
        if (s->b.x > max_x) { s->b.x = max_x; s->b.vx = -s->b.vx; }
        if (s->b.y < min_y) { s->b.y = min_y; s->b.vy = -s->b.vy; }
        if (s->b.y > max_y) { s->b.y = max_y; s->b.vy = -s->b.vy; }
        if (s->arming > 0) { s->arming--; continue; }
        if (iabs(s->b.x - player.x) < reach && iabs(s->b.y - player.y) < reach) {
            burst(player.x, player.y, 40, COL_EMBER, 700, 50);
            burst(player.x, player.y, 16, COL_CORE, 400, 35);
            if (score > best) best = score;
            over_frames = 0;
            state = OVER;
            return;
        }
    }
}

static void update_fuel(void) {
    int reach = (PLAYER_HALF + FUEL_HALF) * FP;
    if (iabs(fuel.x - player.x) >= reach || iabs(fuel.y - player.y) >= reach) return;
    burst(fuel.x, fuel.y, 14, COL_FUEL, 500, 30);
    score++;
    place(&fuel, 24, 80);
    if (nshards < 2 + score / 3) add_shard();
}

static void square(const body_t *b, int half, uint32_t color) {
    gfx_rect(b->x / FP - half, b->y / FP - half, half * 2, half * 2, color);
}

static void text_centred(int y, const char *s, uint32_t color, int size) {
    gfx_text((GFX_W - gfx_text_width(s, size)) / 2, y, s, color, size);
}

static void draw(uint64_t present_us) {
    char buf[40];
    gfx_clear(COL_BG);
    for (int i = 0; i < NSTARS; i++) gfx_rect(stars[i].x, stars[i].y, 1, 1, stars[i].color);

    if (state != TITLE) {
        // Fuel breathes in and out.
        int pulse = (frame / 6) % 4;
        if (pulse == 3) pulse = 1;
        square(&fuel, FUEL_HALF + pulse + 2, fade(COL_FUEL, 1, 5));
        square(&fuel, FUEL_HALF - 1 + pulse / 2, COL_FUEL);

        for (int i = 0; i < nshards; i++) {
            const shard_t *s = &shards[i];
            if (s->arming > 0) {
                if (s->arming / 5 % 2) square(&s->b, SHARD_HALF, fade(COL_SHARD, 1, 3));
                continue;
            }
            square(&s->b, SHARD_HALF + 2, fade(COL_SHARD, 1, 4));
            square(&s->b, SHARD_HALF, COL_SHARD);
            square(&s->b, 2, COL_FROST);
        }
    }

    for (int i = 0; i < MAX_PARTICLES; i++) {
        const particle_t *p = &particles[i];
        if (p->life > 0) square(&p->b, 1 + (p->b.vx || p->b.vy ? 0 : 1), fade(p->color, p->life, p->max_life * 2));
    }

    if (state == PLAYING) {
        square(&player, PLAYER_HALF + 2, fade(COL_EMBER, 1, 4));
        square(&player, PLAYER_HALF, COL_EMBER);
        square(&player, PLAYER_HALF / 2, COL_CORE);
    }

    if (state != TITLE) {
        gfx_rect(0, FIELD_TOP - 1, GFX_W, 1, fade(COL_DIM, 1, 2));
        ksnprintf(buf, sizeof buf, "FUEL %d", score);
        gfx_text(8, 4, buf, COL_TEXT, 1);
        ksnprintf(buf, sizeof buf, "BEST %d", best);
        gfx_text(GFX_W - 8 - gfx_text_width(buf, 1), 4, buf, COL_DIM, 1);
    }

    if (state == TITLE) {
        text_centred(90, "EMBER", COL_EMBER, 6);
        text_centred(210, "Gather the fuel. Stay clear of the frost.", COL_TEXT, 1);
        text_centred(250, "Arrow keys or WASD to steer", COL_DIM, 1);
        text_centred(270, "Enter to start    Esc to leave", COL_DIM, 1);
        if (best) {
            ksnprintf(buf, sizeof buf, "Best so far: %d", best);
            text_centred(310, buf, COL_FUEL, 1);
        }
    } else if (state == OVER) {
        text_centred(130, "BURNED OUT", COL_SHARD, 4);
        ksnprintf(buf, sizeof buf, "Fuel gathered: %d", score);
        text_centred(215, buf, COL_TEXT, 1);
        if (score && score == best) text_centred(235, "A new best!", COL_FUEL, 1);
        text_centred(275, "Enter to go again    Esc for the title", COL_DIM, 1);
    }

    // How long the last frame took to put on screen: worth watching on real hardware.
    ksnprintf(buf, sizeof buf, "x%u  %lu.%lu ms", gfx_scale(), present_us / 1000, present_us / 100 % 10);
    gfx_text(GFX_W - 8 - gfx_text_width(buf, 1), GFX_H - 18, buf, fade(COL_DIM, 2, 3), 1);
}

void ember_run(void) {
    rng = (uint32_t)rdtsc() | 1;
    for (int i = 0; i < NSTARS; i++) {
        stars[i].x = rnd_range(0, GFX_W - 1);
        stars[i].y = rnd_range(FIELD_TOP, GFX_H - 1);
        stars[i].color = fade(0x8090b0, rnd_range(2, 8), 10);
    }
    memset(particles, 0, sizeof particles);
    state = TITLE;
    gfx_begin();

    uint64_t present_us = 0;
    for (;;) {
        bool go = false, back = false;
        key_event_t ev;
        while (input_pop(&ev)) {
            if (!ev.pressed) continue;
            if (ev.key == KEY_ENTER || ev.key == KEY_SPACE) go = true;
            if (ev.key == KEY_ESC) back = true;
        }

        frame++;
        switch (state) {
        case TITLE:
            if (back) return;
            if (go) start_game();
            break;
        case PLAYING:
            if (back) { state = TITLE; break; }
            update_player();
            update_fuel();
            update_shards();
            break;
        case OVER:
            // A short pause, so that a key mashed at the moment of impact
            // does not skip the result.
            if (back) state = TITLE;
            else if (go && ++over_frames > 30) start_game();
            else over_frames++;
            break;
        }
        update_particles();

        draw(present_us);
        uint64_t t0 = time_us();
        gfx_present();
        present_us = time_us() - t0;
        frame_wait();
        linux_step();  // Linux programs on the other consoles carry on meanwhile
    }
}
