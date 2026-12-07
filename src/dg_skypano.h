// dgcore – Himmels-Panorama mit quadratischen Texeln (vox.render / ray.render: skyrep="auto", skyscale=, skyfov=).
//
// Alte Abbildung (Standard, bytegleich wie bisher): Spalte -> Blickwinkel -> Texel, skyrep Wiederholungen pro 360°.
// Ein 256 px breites Bild mit skyrep=2 auf 320 px / fov 1.25 wird so ~2,7× breiter als hoch (am Rand noch mehr).
//
// Quadratischer Modus (opt-in): jeder Texel ist genau N×N Bildpunkte (N = skyscale, ganzzahlig), die Spalte läuft
// linear über das Panorama, der Blickwinkel verschiebt es nur. Damit es über 360° nahtlos umläuft, ist die Wiederholung
// ganzzahlig; "auto" wählt sie so, dass 360° etwa 2π·focal Bildpunkte sind (focal aus skyfov, sonst fov). Spiele mit
// FOV-Kick (Turbo) geben skyfov = Grund-FOV: Texelgröße und Wiederholung bleiben dann fest, der Himmel schwimmt nicht.
#ifndef DG_SKYPANO_H
#define DG_SKYPANO_H

#include <math.h>

#include "dg.h"

#define SKYPANO_MAXN (8 * DG_HD)  // HD: Texel bleiben bis 8 Lua-Pixel groß (skyscale × dg_k)

// Ganzzahlige Wiederholung pro 360°. rep > 0: gerundet (mind. 1); rep <= 0: auto aus fov (Radiant) und Bildbreite.
static inline int skypano_rep(float rep, float fov, int w, int n, int screen_w) {
    if (rep > 0) return rep < 1.5f ? 1 : (int)lroundf(rep);
    if (!(fov > 0.2f && fov < 3.0f)) fov = 1.3f;
    float focal = screen_w * 0.5f / tanf(fov * 0.5f);
    int r = (int)lroundf(6.2831853f * focal / ((float)n * (float)(w > 0 ? w : 1)));
    return r < 1 ? 1 : r;
}

static inline int skypano_n(int n) { return n < 1 ? 1 : n > SKYPANO_MAXN ? SKYPANO_MAXN : n; }

// Texelspalte für Bildspalte i (Bildmitte cx): Panorama läuft linear, Blickwinkel ang verschiebt um ang·w·rep·n/2π px.
// s0 = skypano_s0(...) einmal pro Bild, dann u = skypano_u(s0 + i, ...).
static inline long skypano_s0(float ang, float cx, int w, int rep, int n) {
    double per = (double)w * rep * n;  // Bildpunkte pro 360°
    double a = (double)ang / 6.283185307179586;
    a -= floor(a);
    return (long)floor(a * per + 0.5 - (double)cx);
}
static inline int skypano_u(long s, int w, int rep, int n) {
    long per = (long)w * rep * n;
    s %= per;
    if (s < 0) s += per;
    return (int)((s / n) % w);
}

#endif
