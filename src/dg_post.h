// dgcore – Nachbearbeitung (post.*), C-Seite für dg_lua.c. Lua-API und Pipeline: dg_post.c,
// Entwurf: docs/research/MOTION-POSTFX-JUICE.md.
#pragma once
#include "dg.h"

// Kamera des letzten ray.render/vox.render (für post.motion{auto="ray"|"vox"}). kind: 1 = ray, 2 = vox.
// sunx/suny/sunz: Lichtrichtung (vox), 0 = keine.
typedef struct {
    int kind;
    float x, y, z, ang, pitch, roll, fov;
    float sunx, suny, sunz;
    int y0, h;
} post_view;
void post_note_view(const post_view *v);

// Nach update()+draw() eines Ticks (dg_lua.c, game_tick): Hat das Spiel post.apply() nicht selbst aufgerufen
// und ist ein Effekt aktiv, läuft die Pipeline auf dem ganzen Bild. Danach schreiten Kicks und Speedlines fort.
void post_end_tick(void);
