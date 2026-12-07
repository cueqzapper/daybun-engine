// dgcore – Partikelsystem (rein kosmetisch: beeinflusst nie die Spiellogik/Replays).
#pragma once
#include "dg.h"
#include "dg_gfx.h"

typedef enum { DG_FX_PIXEL, DG_FX_DISC, DG_FX_GLOW, DG_FX_STREAK } dg_fx_shape;

typedef struct {
    int n;                        // Anzahl
    float x, y;                   // Weltposition
    float angle, spread;          // Richtung (Radiant) und Streuung (± Radiant)
    float speed_min, speed_max;   // Pixel pro Tick
    float vx, vy;                 // geerbte Geschwindigkeit (z. B. vom Spieler)
    float life_min, life_max;     // Ticks
    float size0, size1;           // Größe am Anfang/Ende
    float drag, gravity;          // Geschwindigkeit *= drag; vy += gravity
    uint32_t color0, color1;      // Farbverlauf über die Lebensdauer
    int alpha;                    // Anfangsdeckkraft (0..255), fällt auf 0
    dg_blend blend;
    dg_fx_shape shape;
} dg_fx_emit;

void fx_emit(const dg_fx_emit *e);
void fx_update(float dt);                 // dt in Ticks (1 = normal, <1 = Zeitlupe)
void fx_draw(float cam_x, float cam_y);
int fx_count(void);
void fx_clear(void);
