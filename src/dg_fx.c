// dgcore – Partikelsystem: fester Pool, Ringpuffer-Vergabe, eigenes (kosmetisches) Zufallsgeräusch.
#include "dg_fx.h"

#include <math.h>

#define MAX_PARTICLES 4096

typedef struct {
    float x, y, vx, vy, life, max, size0, size1, drag, grav;
    uint32_t c0, c1;
    uint8_t alpha, blend, shape, live;
} particle;

static particle pool[MAX_PARTICLES];
static int next_slot, live_count;
static uint32_t rng = 0x9E3779B9u;

static float frand(void) {  // xorshift32, nur für Optik
    rng ^= rng << 13; rng ^= rng >> 17; rng ^= rng << 5;
    return (rng >> 8) * (1.0f / 16777216.0f);
}

static uint32_t lerp_rgb(uint32_t a, uint32_t b, float t) {
    int ar = (a >> 16) & 255, ag = (a >> 8) & 255, ab = a & 255;
    int br = (b >> 16) & 255, bg = (b >> 8) & 255, bb = b & 255;
    return (uint32_t)((int)(ar + (br - ar) * t) << 16 | (int)(ag + (bg - ag) * t) << 8 | (int)(ab + (bb - ab) * t));
}

void fx_emit(const dg_fx_emit *e) {
    for (int i = 0; i < e->n; i++) {
        particle *p = &pool[next_slot];
        next_slot = (next_slot + 1) % MAX_PARTICLES;  // bei Überlauf wird das älteste ersetzt
        if (!p->live) live_count++;
        float a = e->angle + (frand() * 2 - 1) * e->spread;
        float sp = e->speed_min + frand() * (e->speed_max - e->speed_min);
        p->x = e->x; p->y = e->y;
        p->vx = cosf(a) * sp + e->vx;
        p->vy = sinf(a) * sp + e->vy;
        p->max = p->life = e->life_min + frand() * (e->life_max - e->life_min);
        p->size0 = e->size0; p->size1 = e->size1;
        p->drag = e->drag; p->grav = e->gravity;
        p->c0 = e->color0; p->c1 = e->color1;
        p->alpha = (uint8_t)(e->alpha < 0 ? 0 : e->alpha > 255 ? 255 : e->alpha);
        p->blend = (uint8_t)e->blend; p->shape = (uint8_t)e->shape;
        p->live = 1;
    }
}

void fx_update(float dt) {
    for (int i = 0; i < MAX_PARTICLES; i++) {
        particle *p = &pool[i];
        if (!p->live) continue;
        p->life -= dt;
        if (p->life <= 0) { p->live = 0; live_count--; continue; }
        float d = dt == 1.0f ? p->drag : powf(p->drag, dt);
        p->vx *= d; p->vy = p->vy * d + p->grav * dt;
        p->x += p->vx * dt; p->y += p->vy * dt;
    }
}

void fx_draw(float cx, float cy) {
    for (int i = 0; i < MAX_PARTICLES; i++) {
        particle *p = &pool[i];
        if (!p->live) continue;
        float t = 1.0f - p->life / p->max;  // 0 = neu, 1 = am Ende
        // Partikel leben in logischen Koordinaten (HD-Modus: dg_k Bildpixel je Einheit)
        const int k = dg_k;
        int x = k == 1 ? (int)(p->x - cx) : (int)floorf((p->x - cx) * k), y = k == 1 ? (int)(p->y - cy) : (int)floorf((p->y - cy) * k);
        if (x < -40 * k || y < -40 * k || x > dg_w + 40 * k || y > dg_h + 40 * k) continue;
        uint32_t c = lerp_rgb(p->c0, p->c1, t);
        int a = (int)(p->alpha * (1.0f - t));
        float sz = p->size0 + (p->size1 - p->size0) * t;
        dg_blend m = (dg_blend)p->blend;
        switch (p->shape) {
        case DG_FX_DISC: gfx_circfill(x + k / 2, y + k / 2, (int)sz * k, c, a, m); break;
        case DG_FX_GLOW: gfx_glow(x + k / 2, y + k / 2, (int)(sz + 1) * k, c, a); break;
        case DG_FX_STREAK:
            if (k == 1) gfx_line(x, y, (int)(x - p->vx * sz), (int)(y - p->vy * sz), c, a, m);
            else gfx_line_k(x, y, (int)floorf(x - p->vx * sz * k), (int)floorf(y - p->vy * sz * k), c, a, m, k);
            break;
        default:
            if (k == 1) {
                gfx_pset(x, y, c, a, m);
                if (sz >= 2) { gfx_pset(x + 1, y, c, a, m); gfx_pset(x, y + 1, c, a, m); gfx_pset(x + 1, y + 1, c, a, m); }
            } else {
                gfx_rect(x, y, sz >= 2 ? 2 * k : k, sz >= 2 ? 2 * k : k, c, a, m);
            }
        }
    }
}

int fx_count(void) { return live_count; }

void fx_clear(void) {
    for (int i = 0; i < MAX_PARTICLES; i++) pool[i].live = 0;
    live_count = 0;
}
