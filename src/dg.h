// dgcore – gemeinsame Definitionen.
#pragma once
#include <stdbool.h>
#include <stdint.h>

// HD-Modus (PC/Web, docs/engine/HD-MODUS.md): DG_HD=2 rendert alles in doppelter Auflösung. Die Spiele zeichnen
// weiter in 320×240-Koordinaten (gfx.screen() meldet 320×240); die Lua-Anbindung rechnet sie mit dg_k in Bildpixel
// um, die 3D-/Voxel-/Post-Module rendern direkt in DG_W×DG_H = 640×480, Bilder mit art/<name>@2x.png werden bevorzugt.
#ifndef DG_HD
#define DG_HD 1
#endif
#ifndef DG_W
#define DG_W (320 * DG_HD)
#endif
#ifndef DG_H
#define DG_H (240 * DG_HD)
#endif
#define DG_LW (DG_W / DG_HD)  // Grundauflösung aus Sicht der Spiele
#define DG_LH (DG_H / DG_HD)
// Native Auflösung (Miyoo Mini Plus: 640×480). DG_W×DG_H bleibt die Grundauflösung, für die die 3D-/Voxel-/
// Post-Module ihre Puffer anlegen. Ein Spiel kann per gfx.screen(640, 480) auf native Auflösung schalten; dann
// zeichnen gfx/ui/fx direkt in 640×480, und Grundauflösungs-Module laufen in gfx.lores() (320×240, 2× hochskaliert).
// Im HD-Modus ist die Grundauflösung schon 640×480: gfx.lores() rechnet dann nur Koordinaten um.
#if DG_HD > 1
#define DG_MAXW DG_W
#define DG_MAXH DG_H
#else
#define DG_MAXW (DG_W * 2)
#define DG_MAXH (DG_H * 2)
#endif
extern int dg_w, dg_h;  // aktuelle Zielgröße von dg_fb (Zeilenlänge = dg_w)
extern int dg_k;        // Lua-2D-Koordinaten -> Bildpixel: DG_HD in Grundauflösung, sonst 1
#define DG_TICK_HZ 60

// Tasten des Geräteprofils (gemeinsamer Nenner Miyoo Mini Plus / RG35XX Pro).
// START, SELECT und MENU gehören der Plattform, nicht den Spielen.
typedef enum {
    DG_BTN_LEFT, DG_BTN_RIGHT, DG_BTN_UP, DG_BTN_DOWN,
    DG_BTN_A, DG_BTN_B, DG_BTN_X, DG_BTN_Y,
    DG_BTN_L, DG_BTN_R, DG_BTN_L2, DG_BTN_R2,
    DG_BTN_START, DG_BTN_SELECT, DG_BTN_MENU,
    DG_BTN_L3, DG_BTN_R3,   // Analogsticks gedrückt (Klick); am Ende, damit ältere Tastennummern gleich bleiben
    DG_BTN_COUNT
} dg_button;

extern const char *const dg_button_names[DG_BTN_COUNT];

typedef struct {
    bool down[DG_BTN_COUNT];
    bool pressed[DG_BTN_COUNT];  // in diesem Tick neu gedrückt
    float look_x, look_y;        // relative pointer motion in this tick (browser)
    bool sprint, crouch;        // browser keyboard modifiers; zero on device
    int weapon_select;           // optional browser number-key slot, 1..4
    float stick[4];              // Analogsticks: links x, y, rechts x, y (−1..1, Totzone abgezogen, in 1/64-Stufen; 0 ohne Sticks)
} dg_input;

typedef struct {
    double fps;        // tatsächliche Ticks pro Sekunde
    double work_ms;    // Mittel: update + draw + present
    double work_max;   // Maximum im letzten Messfenster
    double game_ms;    // Mittel: Lua update + draw (inkl. Rastern)
    double present_ms; // Mittel: Skalieren + Übergabe ans Display
    uint64_t tick;
} dg_stats;

void dg_log(const char *fmt, ...);
void dg_rumble(int ms, int strength);  // Vibration (Plattformschicht), strength 1..3
// Zwei-Kern-Hilfe (dg_vox.c): job(worker_arg) auf dem zweiten Kern, job(own_arg) im aufrufenden Thread,
// kehrt zurück, wenn beide fertig sind. Ohne zweiten Kern (Web) nacheinander. Nicht verschachteln.
void dg_par_run(void (*job)(void *arg), void *worker_arg, void *own_arg);
// Dynamisch verteilt (dg_par.c): fn(i, ctx) für i = 0..n-1 auf allen Kernen (bis 4), Stücke über einen Zähler.
// Wartet nie auf das Aufwachen des Helfers – bevorzugt gegenüber dg_par_run. fn muss threadsicher sein.
void dg_par_for(int n, void (*fn)(int i, void *ctx), void *ctx);
// Rechnende Threads von dg_par_for (Aufrufer + Helfer; 1 = alles in einem Thread)
int dg_par_threads(void);
double dg_time_ms(void);               // hochauflösende Uhr – nur für Profiling, nie für Spiellogik
