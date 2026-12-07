// dgcore – Nachbearbeitung, Bewegung und „Juice“ (post.*). Entwurf: docs/research/MOTION-POSTFX-JUICE.md.
//
// Grundsätze: Pixelart zuerst. Alles arbeitet auf dg_fb (gecachter RAM) vor der Übergabe, ganzzahlig und mit
// nächstem Nachbarn; Unschärfe nur über einer Schwelle (langsame Bewegung bleibt pixelscharf), Längen ganzzahlig
// mit Hysterese, Verläufe per 4×4-Bayer gerastert. Ereignisse (post.kick) sind kurz und klingen von selbst ab.
//
// Pipeline in post.apply (Bereich y0..y0+h, volle Breite):
//   1. Kamera-Unschärfe: horizontal (Drehen, 2D; beim Drehen breiter zum Rand), vertikal (Neigen) – Kaskaden aus
//      Zweier-Mitteln (SWAR, vektorisierbar, ~log2(L) Durchgänge) – oder radial (Vorwärts/Boost, halbe Auflösung)
//   2. Rückkopplung: Zoom-Feedback (Tunnel-Schlieren) und Nachleuchten mit Verlaufsbild
//   3. Verzerrungen: Schockringe, Hitzeflimmern (Zeilen-Versatz), Tilt/Zoom-Kick (affin)
//   4. Bloom ¼×¼ (+ God Rays) → 5. Finish: Bloom-Addition (4×4-Blöcke), Aberration, Tönung/Blitz, Vignette
//   6. Speedlines (echte Pixel-Linien)
// Ohne post.preset/post.set/post.kick ist nichts aktiv: bestehende Spiele sehen exakt gleich aus.
// GPU-2D (dg_g2d.h, 10.10.2026): Ist der GPU-2D-Weg aktiv, zeichnet die Pipeline nicht in dg_fb, sondern zeichnet ihre
// Stufen als Shader-Pässe an derselben Stelle der Befehlsfolge auf: Richtungs-Unschärfe (Box), Vignette, Tönung, Blitz,
// Aberration, Schockring, Wellen, Kipp-/Zoom-Kick, Mosaik, post.light. Radiale Unschärfe, Rückkopplung/Nachleuchten,
// Bloom und God Rays: einmal ins Log, dann übergangen (nie zurücklesen).
#if defined(__GNUC__) && !defined(__clang__)
#pragma GCC optimize("tree-vectorize", "vect-cost-model=dynamic")  // gcc -O2 vektorisiert sonst nur „sehr billige“ Schleifen
#endif
#include "dg_post.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

#include "../third_party/lua-5.4.9/src/lauxlib.h"
#include "dg_g2d.h"
#include "dg_gfx.h"
#include "dg_mods.h"

#define W DG_W
#define H DG_H
#define BW (W / 4)
#define BH (H / 4)
#define PI_F 3.14159265f

static inline int clampi(int v, int lo, int hi) { return v < lo ? lo : v > hi ? hi : v; }
static inline float clampf(float v, float lo, float hi) { return v < lo ? lo : v > hi ? hi : v; }
static inline float fin(float v, float def) { return v == v && v > -1e6f && v < 1e6f ? v : def; }
// HD-Modus (dg_k = Bildpixel je Lua-Pixel): Lua-Werte in Pixeln werden beim Einlesen umgerechnet, feste Maße in
// Lua-Pixeln (Raster, Linienbreiten, Ringsaum, Lichtblöcke) wachsen mit, damit der Look gleich groß bleibt. k = 1: wie bisher.
static inline float kf(float v) { return v * (float)dg_k; }
static inline int ksh(void) { return dg_k >= 4 ? 2 : dg_k >= 2 ? 1 : 0; }  // Bayer-Raster in Lua-Pixeln: Index >> ksh

// --- Einstellungen ---------------------------------------------------------------------------------
typedef struct {
    float intensity, motionfx, flashfx;  // globale Regler 0..1 (alles / Unschärfe+Speed / Blitze+Aberration)
    bool autoapply;                      // ohne post.apply im Tick: ganzes Bild nach draw()
    float shutter, blur_min, blur_max, pitch_min, move_min, blur_mix;
    bool yaw, pitch, move;               // Kamera-Unschärfe aus Drehen / Neigen / 2D-Kamera
    float zoom_e, zoom_k, zoom_min;      // Zoom-Feedback ab fwd >= zoom_min
    float radial, radial_min;            // direkter radialer Blur (Stärke = Anteil des Radius)
    float lines, lines_min; int lines_n, lines_mode; uint32_t lines_color;
    float bloom; int bloom_thresh; float godrays;
    float vignette; uint32_t vignette_col;
    float ghost;                         // Nachleuchten 0..1
    bool dither;                         // Vignette gerastert statt weich
    bool bloom_dither;                   // Bloom gerastert interpoliert statt 4×4-Blöcke (God Rays immer gerastert)
    int quality;                         // 0 = billig (ohne Bloom/Radial/Feedback), 1 = Standard, 2 = Radial volle Auflösung
    uint32_t tint_mul, tint_add;
} post_cfg;

static const post_cfg CFG_OFF = {
    .intensity = 1, .motionfx = 1, .flashfx = 1, .autoapply = true,
    .shutter = 0.5f, .blur_min = 1.5f, .blur_max = 12, .pitch_min = 2, .move_min = 1.5f, .blur_mix = 1,
    .zoom_e = 0.03f, .zoom_k = 0, .zoom_min = 0.85f, .radial = 0, .radial_min = 0.9f,
    .lines = 0, .lines_min = 0.8f, .lines_n = 24, .lines_mode = 0, .lines_color = 0xFFFFFF,
    .bloom = 0, .bloom_thresh = 225, .godrays = 0, .vignette = 0, .vignette_col = 0x2A1030,
    .ghost = 0, .dither = false, .quality = 1, .tint_mul = 0xFFFFFF, .tint_add = 0,
};
static post_cfg C = CFG_OFF;

static const char *const PRESETS[] = {"off", "fps", "kart", "runner", "speed2d", "flyer", "voxel", "platformer", NULL};

static void preset(int i) {
    post_cfg k = CFG_OFF;
    k.intensity = C.intensity; k.motionfx = C.motionfx; k.flashfx = C.flashfx;  // Systemregler bleiben
    switch (i) {
    case 1:  // fps: Drehen/Neigen verwischen erst ab schnellen Schwenks, pastellige Vignette
        k.yaw = k.pitch = true; k.blur_max = 10; k.vignette = 0.2f;
        break;
    case 2:  // kart
        k.yaw = true; k.blur_min = 3; k.zoom_e = 0.03f; k.zoom_k = 0.35f; k.zoom_min = 0.85f;
        k.radial = 0.05f; k.radial_min = 0.97f; k.lines = 0.9f; k.lines_min = 0.8f; k.vignette = 0.12f;
        break;
    case 3:  // runner
        k.zoom_e = 0.015f; k.zoom_k = 0.25f; k.zoom_min = 0.5f; k.lines = 0.7f; k.lines_min = 0.5f; k.vignette = 0.1f;
        break;
    case 4:  // speed2d: nur schnelle 2D-Kamera verwischt, waagerechte Speedlines
        k.move = true; k.move_min = 3; k.lines = 0.8f; k.lines_min = 0.5f; k.lines_mode = 1; k.vignette = 0.1f;
        break;
    case 5:  // flyer
        k.yaw = true; k.blur_min = 2.5f; k.zoom_e = 0.025f; k.zoom_k = 0.22f; k.zoom_min = 0.5f;
        k.lines = 1; k.lines_min = 0.3f; k.vignette = 0.15f;
        break;
    case 6:  // voxel (Bauen braucht Präzision)
        k.yaw = true; k.blur_min = 4; k.vignette = 0.15f;
        break;
    case 7:  // platformer: nur Vignette, der Rest ist feel.*
        k.vignette = 0.15f;
        break;
    }
    C = k;
}

static bool cfg_active(void) {
    if (C.intensity <= 0) return false;
    return C.yaw || C.pitch || C.move || C.zoom_k > 0 || C.radial > 0 || C.lines > 0 || C.bloom > 0 || C.godrays > 0 ||
           C.vignette > 0 || C.ghost > 0 || C.tint_mul != 0xFFFFFF || C.tint_add != 0;
}

// --- Zustand ------------------------------------------------------------------------------------------
static struct {  // pro Tick (post.motion), wird nach dem Tick geleert
    float yaw, pitch, fwd, dx, dy, cx, cy, fov, sunx, suny;
    bool has_yaw, has_pitch, has_c, has_fov, has_sun, cut;
} M;
static int auto_mode;                       // 0 = aus, 1 = ray, 2 = vox
static post_view view, prev_view;
static unsigned view_seq, view_used;
static bool prev_ok;
static struct { float Lh, Lv, fwd; bool on_h, on_v; } S;  // geglättete Unschärfe
static bool applied, hist_ok, hist_used;
static int hist_y0, hist_h;
static unsigned tick;
static uint32_t scratch[W * H], hist[W * H];
static uint32_t rng = 0x2545F491u;
static double stage_ms[7], last_ms;
enum { T_BLUR, T_FEED, T_DIST, T_BLOOM, T_FINISH, T_LINES, T_TOTAL };
static const char *const STAGE[] = {"blur", "feedback", "distort", "bloom", "finish", "lines", "total"};

static float frand(void) {  // xorshift32, nur für Optik (nie Spiellogik)
    rng ^= rng << 13; rng ^= rng >> 17; rng ^= rng << 5;
    return (rng >> 8) * (1.0f / 16777216.0f);
}

void post_note_view(const post_view *v) { view = *v; view_seq++; }

// --- Kicks: kurze, abklingende Ereignisse ---------------------------------------------------------------
enum { K_CA, K_FLASH, K_SHOCK, K_HAZE, K_TILT, K_ZOOM };
typedef struct { int kind, t, t0; float v, x, y, r, w; uint32_t col; } kick;
#define MAX_KICKS 32
static kick kicks[MAX_KICKS];
static int n_kicks, last_flash = -1000;

static void add_kick(kick k) {
    if (k.t0 <= 0) k.t0 = 1;
    k.t = k.t0;
    if (n_kicks == MAX_KICKS) memmove(kicks, kicks + 1, sizeof(kick) * --n_kicks);  // ältester fällt weg
    kicks[n_kicks++] = k;
}
static inline float kfade(const kick *k) { return (float)k->t / (float)k->t0; }  // 1 → 0

// --- SWAR: R, G, B in 21-Bit-Spuren eines uint64 (Summen vieler Pixel ohne Überlauf) --------------------------
static inline uint64_t ex21(uint32_t p) { return (uint64_t)(p >> 16 & 255) << 42 | (uint64_t)(p >> 8 & 255) << 21 | (p & 255); }

// Richtungs-Unschärfe als Kaskade von Zweier-Mitteln: Jeder Durchgang mittelt zwei Pixel im Abstand d (SWAR,
// ohne Multiplikation, von clang/gcc vektorisierbar – NEON auf dem Gerät). Abstände 1, 2, 4, … + Rest mit Summe L−1
// ergeben eine Box der Länge L (bzw. nahe dran: [1,2,2,2,1] für L = 5). Abwechselnd ab- und aufrunden, damit das
// Bild nicht dunkler wird. Rechenzeit ~ log2(L) Durchgänge, unabhängig vom Inhalt.
static inline uint32_t avg_dn(uint32_t a, uint32_t b) { return (a & b) + (((a ^ b) & 0xFEFEFEu) >> 1); }
static inline uint32_t avg_up(uint32_t a, uint32_t b) { return (a | b) - (((a ^ b) & 0xFEFEFEu) >> 1); }
static uint32_t scratch2[W * H];  // Original für blur_mix < 1

static int blur_steps(int L, int *d) {
    int n = 0, sum = 0;
    for (int p = 1; n < 7 && sum + p <= L - 1; p *= 2) d[n++] = p, sum += p;
    if (sum < L - 1) d[n++] = L - 1 - sum;
    return n;
}

// dst[x] = avg(src[x−a], src[x+b]) für x in [x0, x1) einer Zeile der Breite w, Rand wiederholt
static void hpass_w(uint32_t *restrict dst, const uint32_t *restrict src, int w, int x0, int x1, int d, bool up) {
    int a = d / 2, b = d - a, lo = x0 > a ? x0 : a, hi = x1 < w - b ? x1 : w - b, x = x0;
    for (; x < lo && x < x1; x++) { uint32_t p = src[clampi(x - a, 0, w - 1)], q = src[clampi(x + b, 0, w - 1)]; dst[x] = up ? avg_up(p, q) : avg_dn(p, q); }
    if (up) for (; x < hi; x++) dst[x] = avg_up(src[x - a], src[x + b]);
    else for (; x < hi; x++) dst[x] = avg_dn(src[x - a], src[x + b]);
    for (; x < x1; x++) { uint32_t p = src[clampi(x - a, 0, w - 1)], q = src[clampi(x + b, 0, w - 1)]; dst[x] = up ? avg_up(p, q) : avg_dn(p, q); }
}
static inline void hpass(uint32_t *restrict dst, const uint32_t *restrict src, int x0, int x1, int d, bool up) { hpass_w(dst, src, W, x0, x1, d, up); }
static inline void hpass_n(uint32_t *restrict dst, const uint32_t *restrict src, int w, int d, bool up) { hpass_w(dst, src, w, 0, w, d, up); }

// Waagerecht, Länge L; an den Rändern (|x − cx| > edge1 bzw. edge2) je ein Zusatzdurchgang ext (Drehen: Bildbewegung
// wächst zum Rand mit 1 + ((x−cx)/f)², bis ~1,5×). mix: 256 = alle Pixel, sonst Bayer-Anteil (Rest bleibt scharf).
static void hblur_rows(int y0, int h, int L, float cx, int edge1, int edge2, int ext, int mix);
typedef struct { int y0, h, L, e1, e2, ext, mix; float cx; } hblur_job;
static void hblur_strip(int k, void *ctx) {   // Zeilenband k von 8: jede Zeile ist unabhängig
    const hblur_job *J = ctx;
    const int a = J->y0 + k * J->h / 8, b = J->y0 + (k + 1) * J->h / 8;
    if (a < b) hblur_rows(a, b - a, J->L, J->cx, J->e1, J->e2, J->ext, J->mix);
}
static void hblur(int y0, int h, int L, float cx, int edge1, int edge2, int ext, int mix) {
    if (g2d_rec) { g2d_fx_blur(y0, h, L, false); return; }   // GPU-2D: Box der Länge L (ohne Randzugabe beim Drehen, ohne mix)
    hblur_job J = {y0, h, L, edge1, edge2, ext, mix, cx};
    dg_par_for(8, hblur_strip, &J);
}
static void hblur_rows(int y0, int h, int L, float cx, int edge1, int edge2, int ext, int mix) {
    int d[8], n = blur_steps(L, d);
    uint32_t tmp[W], tmp2[W];
    for (int y = y0; y < y0 + h; y++) {
        uint32_t *row = dg_fb + y * W;
        if (mix < 256) memcpy(tmp2, row, sizeof tmp2);
        for (int i = 0; i < n; i++) {  // Pingpong row -> tmp -> row ...
            if (i & 1) hpass(row, tmp, 0, W, d[i], true);
            else hpass(tmp, row, 0, W, d[i], false);
        }
        if (n & 1) memcpy(row, tmp, sizeof tmp);
        for (int e = 0; e < 2 && ext > 0; e++) {
            int xa = clampi((int)(cx - (e ? edge2 : edge1)), 0, W), xb = clampi((int)(cx + (e ? edge2 : edge1)) + 1, 0, W);
            if (xa <= 0 && xb >= W) continue;
            memcpy(tmp, row, sizeof tmp);
            hpass(row, tmp, 0, xa, ext, (n + e) & 1);
            hpass(row, tmp, xb, W, ext, (n + e) & 1);
        }
        if (mix < 256) {
            const int ks = ksh();
            const uint8_t *bay = dg_bayer4[(y >> ks) & 3];
            for (int x = 0; x < W; x++) if (bay[(x >> ks) & 3] * 16 + 8 >= mix) row[x] = tmp2[x];
        }
    }
}

// Senkrecht, Länge L: dieselbe Kaskade zwischen Zeilen (Pingpong dg_fb <-> scratch), jede Zeile vektorisierbar.
static void vblur(int y0, int h, int L, int mix) {
    if (L < 2 || h < 2) return;
    if (g2d_rec) { g2d_fx_blur(y0, h, L, true); return; }
    int d[8], n = blur_steps(L, d);
    uint32_t *a = dg_fb + y0 * W, *b = scratch;
    if (mix < 256) memcpy(scratch2, a, (size_t)h * W * 4);
    for (int i = 0; i < n; i++) {
        int da = d[i] / 2, db = d[i] - da;
        for (int y = 0; y < h; y++) {
            const uint32_t *restrict p = a + clampi(y - da, 0, h - 1) * W, *restrict q = a + clampi(y + db, 0, h - 1) * W;
            uint32_t *restrict o = b + y * W;
            if (i & 1) for (int x = 0; x < W; x++) o[x] = avg_up(p[x], q[x]);
            else for (int x = 0; x < W; x++) o[x] = avg_dn(p[x], q[x]);
        }
        uint32_t *t = a; a = b; b = t;
    }
    if (a != dg_fb + y0 * W) memcpy(dg_fb + y0 * W, a, (size_t)h * W * 4);
    if (mix < 256) {
        const int ks = ksh();
        for (int y = y0; y < y0 + h; y++) {
            const uint8_t *bay = dg_bayer4[(y >> ks) & 3];
            uint32_t *row = dg_fb + y * W, *org = scratch2 + (y - y0) * W;
            for (int x = 0; x < W; x++) if (bay[(x >> ks) & 3] * 16 + 8 >= mix) row[x] = org[x];
        }
    }
}

// Radiale Unschärfe Richtung (cx, cy) = Mittel aus n (4 oder 8) um (cx, cy) verkleinerten Kopien des Bildes:
// Probe i bei Faktor 1 − (i + j/4)·s/n, j = 2×2-Bayer-Versatz pro Pixel (gegen Streifen). Quellspalten/-zeilen kommen aus
// Tabellen, gemittelt wird per SWAR-Baum. half: in 2×2-Blöcken (halbe Auflösung, „chunky“ wie PS1).
// Innen (Länge < minlen) bleibt scharf.
static int16_t rad_xt[8][4][W], rad_yt[8][4][H];
static void radial(int y0, int h, float cx, float cy, float s, int n, float minlen, bool half) {
    if (s <= 0) return;
    if (g2d_rec) { g2d_unsupported("post: radiale Unschärfe"); return; }
    n = n <= 4 ? 4 : 8;
    memcpy(scratch, dg_fb + y0 * W, (size_t)h * W * 4);
    for (int i = 0; i < n; i++)
        for (int j = 0; j < 4; j++) {
            float k = 1 - (i + j * 0.25f) * s / n;
            for (int x = 0; x < W; x++) rad_xt[i][j][x] = (int16_t)clampi((int)floorf(cx + (x + 0.5f - cx) * k), 0, W - 1);
            for (int y = y0; y < y0 + h; y++) rad_yt[i][j][y] = (int16_t)(clampi((int)floorf(cy + (y + 0.5f - cy) * k), y0, y0 + h - 1) - y0);
        }
    static const uint8_t B2[2][2] = {{0, 2}, {3, 1}};
    float rmin2 = (minlen / s) * (minlen / s);
    int st = half ? 2 : 1, ymax = y0 + h - 1;
    for (int y = y0; y < y0 + h; y += st) {
        float dy = y + 0.5f * st - cy, rem = rmin2 - dy * dy;
        int xa = W, xb = W;  // innen [xa, xb) überspringen
        if (rem > 0) { float hw = sqrtf(rem); xa = clampi((int)(cx - hw), 0, W); xb = clampi((int)(cx + hw) + 1, 0, W); }
        for (int x = 0; x < W; x += st) {
            if (x >= xa && x < xb) { x = ((xb + st - 1) / st) * st - st; continue; }
            int j = B2[(y / st) & 1][(x / st) & 1];
            uint32_t v[8];
            for (int i = 0; i < n; i++) v[i] = scratch[rad_yt[i][j][y] * W + rad_xt[i][j][x]];
            uint32_t c = n == 4 ? avg_up(avg_dn(v[0], v[1]), avg_dn(v[2], v[3]))
                                : avg_dn(avg_up(avg_dn(v[0], v[1]), avg_dn(v[2], v[3])), avg_up(avg_dn(v[4], v[5]), avg_dn(v[6], v[7])));
            uint32_t *d = dg_fb + y * W + x;
            d[0] = c;
            if (half) { d[1] = c; if (y + 1 <= ymax) d[W] = d[W + 1] = c; }
        }
    }
}

// Rückkopplung: out = mix(cur, hist(c + (p - c)/(1 + e) - shift), k); danach hist = out.
// e > 0: Zoom-Feedback (Schlieren nach außen, „Tunnel“), shift: bewegungskompensiertes Nachleuchten.
typedef struct { int y0, h, nr; uint32_t k; float cy, inv, shy; const int16_t *run_x, *run_o; } fb_job;
static void feedback_strip(int band, void *ctx) {   // Zeilenband von 8: liest nur hist, schreibt nur eigene Zeilen
    const fb_job *J = ctx;
    const int y0 = J->y0, h = J->h, nr = J->nr;
    const uint32_t ia = 256 - J->k, ua = J->k;
    for (int y = y0 + band * h / 8; y < y0 + (band + 1) * h / 8; y++) {
        int sy = clampi((int)floorf(J->cy + (y + 0.5f - J->cy) * J->inv - J->shy), y0, y0 + h - 1) - y0;
        const uint32_t *hr = hist + sy * W;
        uint32_t *restrict row = dg_fb + y * W;
        for (int r = 0; r < nr; r++) {
            const uint32_t *restrict q = hr + J->run_o[r];
            for (int x = J->run_x[r]; x < J->run_x[r + 1]; x++) {
                uint32_t d = row[x], s_ = q[x];
                row[x] = (((d & 0xFF00FF) * ia + (s_ & 0xFF00FF) * ua) >> 8 & 0xFF00FF) | (((d & 0xFF00) * ia + (s_ & 0xFF00) * ua) >> 8 & 0xFF00);
            }
        }
    }
}
static void feedback(int y0, int h, float cx, float cy, float e, int k, float shx, float shy) {
    if (g2d_rec) { g2d_unsupported("post: Rückkopplung/Nachleuchten"); return; }
    hist_used = true;
    if (!hist_ok || hist_y0 != y0 || hist_h != h || k <= 0) {
        memcpy(hist, dg_fb + y0 * W, (size_t)h * W * 4);
        hist_ok = true; hist_y0 = y0; hist_h = h;
        return;
    }
    float inv = 1.0f / (1.0f + e);
    // Quellspalte pro Spalte, zerlegt in Läufe mit festem Versatz (xi = x + off): die innere Schleife wird vektorisierbar
    int16_t run_x[W + 1], run_o[W];
    int nr = 0, prev = 1 << 30;
    for (int x = 0; x < W; x++) {
        int o = clampi((int)floorf(cx + (x + 0.5f - cx) * inv - shx), 0, W - 1) - x;
        if (o != prev) run_x[nr] = (int16_t)x, run_o[nr++] = (int16_t)o, prev = o;
    }
    run_x[nr] = W;
    fb_job J = {y0, h, nr, (uint32_t)k, cy, inv, shy, run_x, run_o};
    dg_par_for(8, feedback_strip, &J);
    memcpy(hist, dg_fb + y0 * W, (size_t)h * W * 4);
}

// --- Verzerrungen -------------------------------------------------------------------------------------------
// Chromatische Aberration: R von x+off, B von x-off, off wächst zum Rand; Mitte (off = 0) bleibt unberührt.
static void ca(int y0, int h, int px) {
    if (px <= 0) return;
    if (px > 16 * dg_k) px = 16 * dg_k;
    if (g2d_rec) { g2d_fx_ca(y0, h, px); return; }
    int16_t ir[W], ib[W];  // Quellspalten für Rot und Blau
    int xa = W / 2, xb = W / 2;  // [xa, xb): Versatz 0, bleibt unberührt
    for (int x = 0; x < W; x++) {
        int o = (int)floorf(px * (x - W / 2 + 0.5f) / (W / 2) + 0.5f);
        ir[x] = (int16_t)clampi(x + o, 0, W - 1); ib[x] = (int16_t)clampi(x - o, 0, W - 1);
        if (o == 0) { if (x < xa) xa = x; if (x + 1 > xb) xb = x + 1; }
    }
    uint32_t tmp[W];
    for (int y = y0; y < y0 + h; y++) {
        uint32_t *row = dg_fb + y * W;
        memcpy(tmp, row, sizeof tmp);
        for (int x = 0; x < xa; x++) row[x] = (tmp[ir[x]] & 0xFF0000) | (tmp[x] & 0xFF00) | (tmp[ib[x]] & 0xFF);
        for (int x = xb; x < W; x++) row[x] = (tmp[ir[x]] & 0xFF0000) | (tmp[x] & 0xFF00) | (tmp[ib[x]] & 0xFF);
    }
}

// Hitzeflimmern / Wellen (SNES-HDMA): ganzzahliger Versatz pro Zeile, Rand wiederholt.
static void haze(int y0, int h, float amp, float freq, float phase) {
    if (amp < 0.5f) return;
    if (g2d_rec) { g2d_fx_haze(y0, h, amp, freq, phase); return; }
    for (int y = y0; y < y0 + h; y++) {
        int o = (int)floorf(amp * sinf(y * freq + phase) + 0.5f);
        if (!o) continue;
        if (o > W / 2) o = W / 2;
        if (o < -W / 2) o = -W / 2;
        uint32_t *row = dg_fb + y * W;
        if (o > 0) { uint32_t e = row[0]; memmove(row + o, row, (size_t)(W - o) * 4); for (int x = 0; x < o; x++) row[x] = e; }
        else { uint32_t e = row[W - 1]; memmove(row, row - o, (size_t)(W + o) * 4); for (int x = W + o; x < W; x++) row[x] = e; }
    }
}

// Schockwellen-Ring (Celeste Displacement.AddBurst): nur Pixel im Ring R±w, radial um amp·sin(π(r−R)/w) versetzt,
// mit ±1 px Farbsaum (R/B) wo der Versatz groß ist (HD: ±dg_k). Pro Zeile nur die zwei Ringstücke, Sinus aus einer Tabelle.
static float sin_lut[65];
static void shock(int y0, int h, float cx, float cy, float R, float w, float amp) {
    if (w < 1 || R <= 0 || fabsf(amp) < 0.5f) return;
    if (g2d_rec) { g2d_fx_shock(y0, h, cx, cy, R, w, amp); return; }
    if (sin_lut[16] == 0) for (int i = 0; i <= 64; i++) sin_lut[i] = sinf(PI_F * (i / 32.0f - 1));
    int ra = (int)(R + w + fabsf(amp) + 2);
    int ya = clampi((int)cy - ra, y0, y0 + h), yb = clampi((int)cy + ra + 1, y0, y0 + h);
    if (ya >= yb || cx + ra < 0 || cx - ra >= W) return;
    memcpy(scratch + ya * W, dg_fb + ya * W, (size_t)(yb - ya) * W * 4);
    float r_in = R - w < 0 ? 0 : R - w, r_out = R + w, i2 = r_in * r_in, o2 = r_out * r_out, iw = 32.0f / w;
    for (int y = ya; y < yb; y++) {
        float dy = y + 0.5f - cy, dy2 = dy * dy;
        if (dy2 > o2) continue;
        float ho = sqrtf(o2 - dy2), hi = dy2 < i2 ? sqrtf(i2 - dy2) : -1;
        int seg[2][2] = {{(int)(cx - ho), hi < 0 ? (int)(cx + ho) + 1 : (int)(cx - hi) + 1}, {(int)(cx + hi), (int)(cx + ho) + 1}};
        uint32_t *row = dg_fb + y * W;
        for (int k = 0; k < (hi < 0 ? 1 : 2); k++) {
            int xa = clampi(seg[k][0], 0, W), xb = clampi(seg[k][1], 0, W);
            for (int x = xa; x < xb; x++) {
                float dx = x + 0.5f - cx, d2 = dx * dx + dy2;
                if (d2 < i2 || d2 > o2 || d2 < 0.25f) continue;
                float r = sqrtf(d2), o = amp * sin_lut[clampi((int)((r - R) * iw + 32.5f), 0, 64)], ux = dx / r, uy = dy / r;
                int sx = clampi((int)floorf(x + 0.5f - ux * o), 0, W - 1), sy = clampi((int)floorf(y + 0.5f - uy * o), ya, yb - 1);
                uint32_t p = scratch[sy * W + sx];
                if (fabsf(o) >= 1.5f * dg_k) {
                    int kk = o > 0 ? dg_k : -dg_k;
                    int rx = clampi((int)floorf(x + 0.5f - ux * (o + kk)), 0, W - 1), ry = clampi((int)floorf(y + 0.5f - uy * (o + kk)), ya, yb - 1);
                    int bx = clampi((int)floorf(x + 0.5f - ux * (o - kk)), 0, W - 1), by = clampi((int)floorf(y + 0.5f - uy * (o - kk)), ya, yb - 1);
                    p = (scratch[ry * W + rx] & 0xFF0000) | (p & 0xFF00) | (scratch[by * W + bx] & 0xFF);
                }
                row[x] = p;
            }
        }
    }
}

// Affine Transformation um (cx, cy): Drehung ang, Zoom z, Versatz (dx, dy). Nächster Nachbar, Rand geklemmt.
static void xform(int y0, int h, float cx, float cy, float ang, float z, float dx, float dy) {
    if (z < 0.2f) z = 0.2f;
    if (fabsf(ang) < 0.002f && fabsf(z - 1) < 0.002f && fabsf(dx) < 0.5f && fabsf(dy) < 0.5f) return;
    if (g2d_rec) { g2d_fx_xform(y0, h, cx, cy, ang, z, dx, dy); return; }
    memcpy(scratch, dg_fb + y0 * W, (size_t)h * W * 4);
    float c = cosf(-ang) / z, s = sinf(-ang) / z;
    int32_t dux = (int32_t)(c * 65536), dvx = (int32_t)(s * 65536);
    for (int y = y0; y < y0 + h; y++) {
        float v = y + 0.5f - cy - dy, u = 0.5f - cx - dx;
        int32_t fu = (int32_t)((cx + c * u - s * v) * 65536), fv = (int32_t)((cy + s * u + c * v) * 65536);
        uint32_t *row = dg_fb + y * W;
        for (int x = 0; x < W; x++, fu += dux, fv += dvx)
            row[x] = scratch[(clampi(fv >> 16, y0, y0 + h - 1) - y0) * W + clampi(fu >> 16, 0, W - 1)];
    }
}

// --- Bloom ¼×¼ und God Rays -------------------------------------------------------------------------------
// Puffer in 80×60, gepackt wie dg_fb (0x00RRGGBB): Unschärfe als SWAR-Mittel-Kaskade, Addition sättigend pro Kanal.
static uint32_t bq[BW * BH], bsrc[BW * BH], btmp[BW * BH];  // Bloom (fertig gewichtet), Quelle der God Rays, Hilfe
static int bq_y0, bq_y1;  // Blockzeilen im Bereich

static inline uint32_t sat_add(uint32_t a, uint32_t b) {  // pro 8-Bit-Kanal sättigend (SWAR)
    uint32_t t = (a & 0x7F7F7F) + (b & 0x7F7F7F), x = t ^ ((a ^ b) & 0x808080);
    uint32_t c = ((a & b) | ((a | b) & ~x)) & 0x808080;
    return (x | ((c >> 7) * 0xFF)) & 0xFFFFFF;
}
static inline uint32_t scale_px(uint32_t v, uint32_t a) {  // v · a/256, a 0..256
    return ((v & 0xFF00FF) * a >> 8 & 0xFF00FF) | ((v & 0xFF00) * a >> 8 & 0xFF00);
}

// Hell-Anteil pro 4×4-Block aus 4 Stichproben: c · (max(r,g,b) − T) / (256 − T), gemittelt.
static void bloom_down(uint32_t *dst, int y0, int h, int thresh) {
    if (g2d_rec) { g2d_unsupported("post: Bloom/God Rays"); return; }
    thresh = clampi(thresh, 0, 254);
    int inv_span = 65536 / (256 - thresh);
    bq_y0 = y0 / 4; bq_y1 = (y0 + h + 3) / 4;
    if (bq_y1 > BH) bq_y1 = BH;
    static const int SX[4] = {0, 2, 1, 3}, SY[4] = {0, 1, 2, 3};  // 4 Stichproben pro 4×4-Block
    for (int by = bq_y0; by < bq_y1; by++) {
        const uint32_t *rows[4];
        for (int i = 0; i < 4; i++) rows[i] = dg_fb + clampi(by * 4 + SY[i], y0, y0 + h - 1) * W + SX[i];
        for (int bx = 0; bx < BW; bx++) {
            int r = 0, g = 0, b = 0;
            for (int i = 0; i < 4; i++) {
                uint32_t p = rows[i][bx * 4];
                int pr = p >> 16 & 255, pg = p >> 8 & 255, pb = p & 255, m = pr > pg ? pr : pg;
                if (pb > m) m = pb;
                int f = (m > thresh ? m - thresh : 0) * inv_span >> 8;
                r += pr * f >> 8; g += pg * f >> 8; b += pb * f >> 8;
            }
            dst[by * BW + bx] = (uint32_t)((r >> 2) << 16 | (g >> 2) << 8 | (b >> 2));
        }
    }
}

// Ein Mittel-Durchgang in 80×60 (waagerecht oder senkrecht, Abstand d), Rand wiederholt; innere Schleifen vektorisierbar
static void bpass(uint32_t *a, int d, bool vert, bool up) {
    int da = d / 2, db = d - da, n = bq_y1 - bq_y0;
    memcpy(btmp + bq_y0 * BW, a + bq_y0 * BW, (size_t)n * BW * 4);
    for (int y = bq_y0; y < bq_y1; y++) {
        uint32_t *restrict o = a + y * BW;
        if (vert) {
            const uint32_t *restrict p = btmp + clampi(y - da, bq_y0, bq_y1 - 1) * BW, *restrict q = btmp + clampi(y + db, bq_y0, bq_y1 - 1) * BW;
            if (up) for (int x = 0; x < BW; x++) o[x] = avg_up(p[x], q[x]);
            else for (int x = 0; x < BW; x++) o[x] = avg_dn(p[x], q[x]);
        } else hpass_n(o, btmp + y * BW, BW, d, up);
    }
}

// 2 × (Box 4 waagerecht + senkrecht) ≈ Gauß, dann mit der Stärke (0..512) gewichtet. HD: Blöcke bleiben 4×4 Bildpixel
// (feiner), die Box wächst auf 4·dg_k Blöcke – der Schein ist so breit wie in 320×240.
static void bloom_blur(int amount) {
    if (g2d_rec) return;
    int d[8], n = blur_steps(4 * dg_k, d);
    for (int k = 0; k < 2; k++)
        for (int v = 0; v < 2; v++)
            for (int i = 0; i < n; i++) bpass(bq, d[i], v, i & 1);
    uint32_t a = (uint32_t)clampi(amount, 0, 512);
    for (int i = bq_y0 * BW; i < bq_y1 * BW; i++) {
        uint32_t v = scale_px(bq[i], a > 256 ? a / 2 : a);
        bq[i] = a > 256 ? sat_add(v, v) : v;
    }
}

// God Rays (Mitchell, GPU Gems 3): radialer Blur der hellen Anteile (bsrc) Richtung Licht (sx, sy), in 80×60,
// 16 Proben mit abklingendem Gewicht (0,93^i), sättigend zu bq addiert.
static void godrays_q(float sx, float sy, float amount) {
    if (g2d_rec) return;
    const float m = kf(60);
    if (amount <= 0 || sx < -m || sx > W + m || sy < -m || sy > H + m) return;
    enum { N = 16 };
    static uint32_t wgt[N];
    if (!wgt[0]) { float il = 1; for (int i = 0; i < N; i++, il *= 0.93f) wgt[i] = (uint32_t)(64 * il + 0.5f); }
    uint32_t sc = (uint32_t)clampf(amount * 0.11f * 65536 / 64, 0, 65535);
    int32_t lx = (int32_t)(sx / 4 * 256), ly = (int32_t)(sy / 4 * 256);  // 24.8-Festkomma
    // Quelle nur um die Sonne (Radius ~64 px, quadratisch auslaufend): Strahlen entstehen an Lücken zwischen
    // Verdeckern vor dem hellen Himmel – sonst würde der ganze pastellige Himmel radial verschmiert.
    float qx = sx / 4, qy = sy / 4, rr = kf(16);
    for (int by = bq_y0; by < bq_y1; by++)
        for (int bx = 0; bx < BW; bx++) {
            float dx = bx + 0.5f - qx, dy = by + 0.5f - qy, t = 1 - sqrtf(dx * dx + dy * dy) / rr;
            uint32_t *v = &bsrc[by * BW + bx];
            *v = t <= 0 ? 0 : scale_px(*v, (uint32_t)(t * t * 256));
        }
    for (int by = bq_y0; by < bq_y1; by++)
        for (int bx = 0; bx < BW; bx++) {
            int32_t x = bx * 256 + 128, y = by * 256 + 128, stx = (lx - x) * 60 / (N * 64), sty = (ly - y) * 60 / (N * 64);  // 0,94 Weg
            uint64_t acc = 0;
            for (int i = 0; i < N; i++) {
                x += stx; y += sty;
                acc += ex21(bsrc[clampi(y >> 8, bq_y0, bq_y1 - 1) * BW + clampi(x >> 8, 0, BW - 1)]) * wgt[i];
            }
            uint32_t r = (uint32_t)(acc >> 42 & 0x1FFFFF) * sc >> 16, g = (uint32_t)(acc >> 21 & 0x1FFFFF) * sc >> 16, b = (uint32_t)(acc & 0x1FFFFF) * sc >> 16;
            uint32_t *d = &bq[by * BW + bx];
            *d = sat_add(*d, (r > 255 ? 255 : r) << 16 | (g > 255 ? 255 : g) << 8 | (b > 255 ? 255 : b));
        }
}

// --- Finish-Pass: Bloom-Addition + Tönung/Blitz + Vignette in einem Speicherdurchlauf ---------------------------
typedef struct {
    bool bloom;                // bq addieren (schon gewichtet)
    bool bloom_dither;         // statt 4×4-Blöcken Bayer-gerastert zwischen Nachbarblöcken (≈ bilinear, keine Blockkanten)
    bool tint; uint32_t mul, add;
    int flash_a; uint32_t flash_c;
    int vig; uint32_t vig_c;   // 0..256
    bool dither;
    float cx, cy;
} finish_opt;

// Vignette als gecachte Gewichtskarte (nur neu, wenn sich Bereich/Stärke/Mitte ändern): pro Pixel 0..256,
// pro Zeile nur die Randstücke [0, vl) und [vr, W) mit Gewicht > 0.
static uint16_t vmap[W * H];
static int16_t vl[H], vr[H];
static struct { int y0, h, vig; bool dither; float cx, cy; int ks; } vkey = {-1, 0, 0, false, 0, 0, 0};

static void vig_prepare(int y0, int h, int vig, bool dither, float cx, float cy) {
    const int ks = ksh();
    if (vkey.y0 == y0 && vkey.h == h && vkey.vig == vig && vkey.dither == dither && vkey.cx == cx && vkey.cy == cy && vkey.ks == ks) return;
    vkey.y0 = y0; vkey.h = h; vkey.vig = vig; vkey.dither = dither; vkey.cx = cx; vkey.cy = cy; vkey.ks = ks;
    const float r0 = 0.42f, hw = W * 0.5f, hh = h * 0.5f;  // Ellipse über den Bereich, d = nx² + ny² (Ecken = 2)
    for (int y = y0; y < y0 + h; y++) {
        float ny = (y + 0.5f - cy) / hh;
        uint16_t *m = vmap + y * W;
        int l = 0, r = W;
        for (int x = 0; x < W; x++) {
            float nx = (x + 0.5f - cx) / hw, t = clampf((nx * nx + ny * ny - r0) / (2.0f - r0), 0, 1);
            int wv = (int)(t * t * vig);                         // quadratisch zum Rand, 0..vig
            if (dither) wv = ((wv * 8 + dg_bayer4[(y >> ks) & 3][(x >> ks) & 3] * 16) >> 8) * 32;  // 9 Stufen + Bayer: Pixel-Kante statt Verlauf
            m[x] = (uint16_t)(wv > 256 ? 256 : wv);
            if (m[x] && x < W / 2) l = x + 1;
            if (m[x] && x >= W / 2 && r == W) r = x;
        }
        vl[y] = (int16_t)l; vr[y] = (int16_t)r;
    }
}

// Gerasterte Interpolation für den Bloom: Blockindex pro Pixel = floor(Blockkoordinate + Bayer-Schwelle), damit wird der
// Nachbarblock mit der Wahrscheinlichkeit des Bruchteils gewählt (≈ bilinear, aber nur echte Pixel, keine 4×4-Kanten).
static int16_t up_bx[4][W], up_by[4][H];
static void up_tables(void) {
    if (up_bx[0][W - 1]) return;
    for (int k = 0; k < 4; k++) {
        for (int x = 0; x < W; x++) up_bx[k][x] = (int16_t)clampi((int)floorf((x + 0.5f) / 4 - 0.5f + (dg_bayer4[k][x & 3] + 0.5f) / 16), 0, BW - 1);
        for (int y = 0; y < H; y++) up_by[k][y] = (int16_t)clampi((int)floorf((y + 0.5f) / 4 - 0.5f + (dg_bayer4[(y + 2) & 3][(k + 1) & 3] + 0.5f) / 16), 0, BH - 1);
    }
}

static void finish_rows(int y0, int h, const finish_opt *o);
typedef struct { int y0, h; const finish_opt *o; } finish_job;
static void finish_strip(int k, void *ctx) {   // Zeilenband k von 8 (alle Kerne; jede Zeile ist unabhängig)
    const finish_job *J = ctx;
    const int a = J->y0 + k * J->h / 8, b = J->y0 + (k + 1) * J->h / 8;
    if (a < b) finish_rows(a, b - a, J->o);
}
static void finish(int y0, int h, const finish_opt *o) {
    if (g2d_rec) {   // GPU-2D: Tönung (MUL + ADD), Blitz (Fläche), Vignette (Shader, weich statt gerastert)
        if (o->bloom) g2d_unsupported("post: Bloom/God Rays");
        if (o->tint) g2d_tint(y0, h, o->mul, o->add);
        if (o->flash_a) g2d_rect(0, (float)y0, (float)W, (float)h, o->flash_c, o->flash_a >= 256 ? 255 : o->flash_a * 255 / 256, DG_BLEND_ALPHA);
        if (o->vig) g2d_vignette(y0, h, o->cx, o->cy, o->vig, o->vig_c);
        return;
    }
    if (o->vig) vig_prepare(y0, h, o->vig, o->dither, o->cx, o->cy);
    if (o->bloom_dither) up_tables();
    finish_job J = {y0, h, o};
    dg_par_for(8, finish_strip, &J);
}
static void finish_rows(int y0, int h, const finish_opt *o) {
    int mr = o->mul >> 16 & 255, mg = o->mul >> 8 & 255, mb = o->mul & 255;
    mr += mr >> 7; mg += mg >> 7; mb += mb >> 7;
    int ar = o->add >> 16 & 255, ag = o->add >> 8 & 255, ab = o->add & 255;
    uint32_t fa = (uint32_t)o->flash_a, fia = 256 - fa, frb = (o->flash_c & 0xFF00FF) * fa, fg = (o->flash_c & 0xFF00) * fa;
    for (int y = y0; y < y0 + h; y++) {
        uint32_t *row = dg_fb + y * W;
        if (o->bloom && o->bloom_dither) {
            const int16_t *bx = up_bx[y & 3];
            const uint32_t *r4[4];
            for (int k = 0; k < 4; k++) r4[k] = bq + clampi(up_by[k][y], bq_y0, bq_y1 - 1) * BW;
            for (int x = 0; x < W; x++) row[x] = sat_add(row[x], r4[x & 3][bx[x]]);
        } else if (o->bloom) {  // 4×4-Blöcke („chunky“, Pixel-Look), Nullblöcke überspringen, sättigend addieren
            const uint32_t *b = bq + (y >> 2) * BW;
            for (int bx = 0; bx < BW; bx++) {
                uint32_t v = b[bx];
                if (!v) continue;
                uint32_t *p = row + bx * 4;
                p[0] = sat_add(p[0], v); p[1] = sat_add(p[1], v); p[2] = sat_add(p[2], v); p[3] = sat_add(p[3], v);
            }
        }
        if (o->tint)
            for (int x = 0; x < W; x++) {
                uint32_t p = row[x];
                int r = ((int)(p >> 16 & 255) * mr >> 8) + ar, g = ((int)(p >> 8 & 255) * mg >> 8) + ag, b = ((int)(p & 255) * mb >> 8) + ab;
                row[x] = (uint32_t)((r > 255 ? 255 : r) << 16 | (g > 255 ? 255 : g) << 8 | (b > 255 ? 255 : b));
            }
        if (fa)
            for (int x = 0; x < W; x++) {
                uint32_t p = row[x];
                row[x] = (((p & 0xFF00FF) * fia + frb) >> 8 & 0xFF00FF) | (((p & 0xFF00) * fia + fg) >> 8 & 0xFF00);
            }
        if (o->vig) {
            const uint16_t *m = vmap + y * W;
            uint32_t crb = o->vig_c & 0xFF00FF, cg = o->vig_c & 0xFF00;  // Gewicht 0 = unverändert: ohne Sprung, vektorisierbar
            for (int x = 0; x < vl[y]; x++) {
                uint32_t p = row[x], a = m[x], ia = 256 - a;
                row[x] = (((p & 0xFF00FF) * ia + crb * a) >> 8 & 0xFF00FF) | (((p & 0xFF00) * ia + cg * a) >> 8 & 0xFF00);
            }
            for (int x = vr[y]; x < W; x++) {
                uint32_t p = row[x], a = m[x], ia = 256 - a;
                row[x] = (((p & 0xFF00FF) * ia + crb * a) >> 8 & 0xFF00FF) | (((p & 0xFF00) * ia + cg * a) >> 8 & 0xFF00);
            }
        }
    }
}

// --- Speedlines: echte Pixel-Linien, jede lebt 2–4 Ticks, dann neuer Winkel/Platz -----------------------------------
typedef struct { float a, len, y, x, w; int life; } sline;
static sline sl[64];
static unsigned sl_tick = ~0u;

static void speedlines(int y0, int h, float cx, float cy, int n, float amount, uint32_t col, int mode, float dir) {
    if (amount <= 0.01f) return;
    if (n > 64) n = 64;
    if (n < 1) n = 1;
    amount = clampf(amount, 0, 1.5f);
    bool step = sl_tick != tick;
    sl_tick = tick;
    for (int i = 0; i < n; i++) {
        sline *l = &sl[i];
        if (step && --l->life <= 0) {
            l->life = 2 + (int)(frand() * 3);
            l->a = frand() * 2 * PI_F; l->len = 0.6f + frand() * 0.8f; l->w = 1 + frand() * 2.2f;
            float band = frand();  // waagerecht: oberes/unteres Drittel bevorzugt, Mitte (Figur) frei
            l->y = band < 0.5f ? y0 + band * 2 * h * 0.36f : y0 + h * 0.64f + (band - 0.5f) * 2 * h * 0.36f;
            l->x = frand() * W;
        }
    }
    int alpha = clampi((int)(amount * 150), 0, 200);
    if (mode == 0) {  // radial: schmale Keile vom Rand Richtung Fluchtpunkt
        float rmax = sqrtf((float)(W * W + h * h)) * 0.5f + kf(8), rin0 = rmax * (0.95f - 0.45f * clampf(amount, 0, 1));
        for (int i = 0; i < n; i++) {
            sline *l = &sl[i];
            float ca_ = cosf(l->a), sa = sinf(l->a), rin = rin0 + (1 - l->len) * rmax * 0.25f, hw = kf(l->w);
            int xy[6] = {(int)(cx + ca_ * rin), (int)(cy + sa * rin), (int)(cx + ca_ * rmax - sa * hw), (int)(cy + sa * rmax + ca_ * hw),
                         (int)(cx + ca_ * rmax + sa * hw), (int)(cy + sa * rmax - ca_ * hw)};
            gfx_poly(xy, 3, col, alpha, DG_BLEND_ALPHA);
        }
    } else {  // waagerecht: Striche wandern entgegen der Laufrichtung
        for (int i = 0; i < n; i++) {
            sline *l = &sl[i];
            if (step) l->x -= dir * kf(14) * amount;
            if (l->x < -kf(80)) l->x += W + kf(120);
            if (l->x > W + kf(40)) l->x -= W + kf(120);
            int len = (int)(kf(24) + kf(56) * l->len * amount), yy = (int)l->y;
            if (yy < y0 || yy >= y0 + h) continue;
            gfx_rect((int)l->x, yy, len, (l->w > 2.4f ? 2 : 1) * dg_k, col, alpha, DG_BLEND_ALPHA);
        }
    }
}

// --- Pipeline -----------------------------------------------------------------------------------------------
static inline float ramp(float v, float lo) { return lo >= 1 ? (v >= 1 ? 1 : 0) : clampf((v - lo) / (1 - lo), 0, 1); }
static inline float wrap_ang(float a) { while (a > PI_F) a -= 2 * PI_F; while (a < -PI_F) a += 2 * PI_F; return a; }

static int smooth_len(float target, float *Ls, bool *on, float minv) {
    if (target > kf(C.blur_max)) target = kf(C.blur_max);  // Längen in Bildpixeln
    *Ls += (target - *Ls) * (target > *Ls ? 0.6f : 0.35f);  // schnell an, langsamer aus
    bool o = *on ? *Ls >= minv * 0.7f : *Ls >= minv;          // Hysterese: kein Flackern an der Schwelle
    *on = o;
    return o ? (int)(*Ls + 0.5f) : 0;
}

static void reset_motion(void) { memset(&S, 0, sizeof S); hist_ok = false; }

static void apply(int y0, int h) {
    applied = true;
    memset(stage_ms, 0, sizeof stage_ms);
    last_ms = 0;
    y0 = clampi(y0, 0, H); h = clampi(h, 0, H - y0);
    if (h <= 0) return;
    if (!cfg_active() && n_kicks == 0) return;
    double t0 = dg_time_ms(), t1;
    float I = clampf(C.intensity, 0, 2), IM = I * clampf(C.motionfx, 0, 2), IF = I * clampf(C.flashfx, 0, 2);
    float yaw = M.yaw, pitch = M.pitch, fov = M.has_fov ? M.fov : 1.25f;
    float cx = W * 0.5f, cy = y0 + h * 0.5f, sunx = M.sunx, suny = M.suny;
    bool cut = M.cut, has_sun = M.has_sun;
    // Automatik: Kamera-Deltas aus dem letzten ray.render/vox.render
    if (auto_mode && view.kind == auto_mode && view_seq != view_used) {
        if (prev_ok && prev_view.kind == view.kind) {
            float dyaw = wrap_ang(view.ang - prev_view.ang), dx = view.x - prev_view.x, dy = view.y - prev_view.y;
            float jump = view.kind == 1 ? 1.5f : 48.0f;
            if (fabsf(dyaw) > 0.35f || dx * dx + dy * dy > jump * jump || fabsf(view.fov - prev_view.fov) > 0.3f) cut = true;
            if (!M.has_yaw) yaw = dyaw;
            if (!M.has_pitch) pitch = view.pitch - prev_view.pitch;
        }
        if (!M.has_fov) fov = view.fov;
        if (!M.has_c) cy = clampf(view.y0 + view.h * 0.5f + view.pitch, y0, y0 + h - 1);
        if (!has_sun && view.kind == 2 && (view.sunx != 0 || view.suny != 0 || view.sunz != 0)) {
            float ca_ = cosf(view.ang), sa = sinf(view.ang), fwd = ca_ * view.sunx + sa * view.suny, rt = -sa * view.sunx + ca_ * view.suny;
            if (fwd > 0.05f) {
                float f = (W * 0.5f) / tanf(view.fov * 0.5f);
                sunx = W * 0.5f + rt / fwd * f;
                suny = view.y0 + view.h * 0.5f + view.pitch - view.sunz / fwd * f;
                has_sun = true;
            }
        }
        prev_view = view; prev_ok = true; view_used = view_seq;
    }
    if (M.has_c) cx = M.cx, cy = M.cy;
    if (cut) { reset_motion(); yaw = pitch = 0; }
    fov = clampf(fov, 0.2f, 3.0f);
    float f = (W * 0.5f) / tanf(fov * 0.5f);
    S.fwd += (clampf(M.fwd, 0, 1.5f) - S.fwd) * 0.25f;

    // 1. Kamera-Unschärfe (dominante Form)
    float Ly = C.yaw ? fabsf(yaw) * f * C.shutter * IM : 0, Lm = C.move ? fabsf(M.dx) * C.shutter * IM : 0;
    float Lp = C.pitch ? fabsf(pitch) * C.shutter * IM : 0, Lmv = C.move ? fabsf(M.dy) * C.shutter * IM : 0;
    int Lh = smooth_len(Ly > Lm ? Ly : Lm, &S.Lh, &S.on_h, kf(Ly > Lm ? C.blur_min : C.move_min));   // Schwellen in Lua-Pixeln
    int Lv = smooth_len(Lp > Lmv ? Lp : Lmv, &S.Lv, &S.on_v, kf(Lp > Lmv ? C.pitch_min : C.move_min));
    float rs = C.quality > 0 ? C.radial * ramp(S.fwd, C.radial_min) * IM : 0;
    int mix = clampi((int)(C.blur_mix * 256), 0, 256);
    float zr = C.quality > 0 ? ramp(S.fwd, C.zoom_min) : 0;
    float ez = C.zoom_e * zr, kz = C.zoom_k * zr * IM, kg = C.ghost * IM;
    if (kz >= 0.15f && rs <= 0) Lh = Lv = 0;  // Zoom-Feedback verschmiert schon kräftig: nur eine Form (spart den Richtungs-Pass)
    if (rs > 0 && rs * kf(120) >= (Lh > Lv ? Lh : Lv)) {
        radial(y0, h, cx, cy, rs, 4, kf(C.blur_min), C.quality < 2);
    } else if (Lh >= Lv && Lh > 1) {
        // Drehen: am Rand wächst die Bildbewegung (1 + t², t = (x−cx)/f) -> zwei Randstreifen mit Zusatzdurchgang
        hblur(y0, h, Lh, cx, (int)(0.45f * f), (int)(0.62f * f), Ly > Lm ? (Lh + 2) / 4 : 0, mix);
    } else if (Lv > 1) {
        vblur(y0, h, Lv, mix);
    }
    t1 = dg_time_ms(); stage_ms[T_BLUR] = t1 - t0;

    // 2. Rückkopplung (Zoom-Feedback und Nachleuchten teilen sich das Verlaufsbild)
    if (kz > 0.004f || kg > 0.004f) {
        float shx = 0, shy = 0;
        if (kg > 0) { shx = yaw * f + M.dx; shy = pitch + M.dy; }  // bewegungskompensiert: nur Bewegtes zieht Schlieren
        feedback(y0, h, cx, cy, ez, clampi((int)((kz > kg ? kz : kg) * 256), 0, 230), shx, shy);
    }
    double t2 = dg_time_ms(); stage_ms[T_FEED] = t2 - t1; t1 = t2;

    // 3. Verzerrungen aus Kicks
    float ca_px = 0, hz = 0, tilt = 0, zoom = 0;
    int flash_a = 0; uint32_t flash_c = 0xFFFFFF;
    for (int i = 0; i < n_kicks; i++) {
        kick *k = &kicks[i];
        float q = kfade(k);
        switch (k->kind) {
        case K_CA: ca_px = fmaxf(ca_px, k->v * q); break;
        case K_FLASH: { int a = (int)(k->v * q * IF); if (a > flash_a) flash_a = a, flash_c = k->col; } break;
        case K_SHOCK: {
            float p = 1 - q, R = k->r * (1 - (1 - p) * (1 - p));  // Radius wächst (QuadOut), Amplitude fällt
            shock(y0, h, k->x, k->y, R, k->w, k->v * q * I);
        } break;
        case K_HAZE: hz += k->v * q; break;
        case K_TILT: tilt += k->v * q; break;
        case K_ZOOM: zoom += k->v * q; break;
        }
    }
    if (hz > 0) haze(y0, h, hz * I, 0.21f / dg_k, tick * 0.45f);  // Wellenlänge in Lua-Zeilen
    if (tilt != 0 || zoom != 0) xform(y0, h, cx, cy, tilt * IM, 1 + zoom * IM, 0, 0);
    t2 = dg_time_ms(); stage_ms[T_DIST] = t2 - t1; t1 = t2;

    // 4. Bloom (+ God Rays)
    int bl = C.quality > 0 ? clampi((int)(C.bloom * I * 256), 0, 512) : 0;
    bool rays = C.quality > 0 && C.godrays > 0 && has_sun;
    if (bl > 0) { bloom_down(bq, y0, h, C.bloom_thresh); bloom_blur(bl); }
    else if (rays) memset(bq, 0, sizeof bq);
    if (rays) { bloom_down(bsrc, y0, h, C.bloom_thresh - 30); godrays_q(sunx, suny, C.godrays * I); }
    t2 = dg_time_ms(); stage_ms[T_BLOOM] = t2 - t1; t1 = t2;

    // 5. Finish: Aberration, dann Bloom + Tönung + Blitz + Vignette in einer Schleife
    if (ca_px * IF >= 0.5f) ca(y0, h, (int)(ca_px * IF + 0.5f));
    finish_opt fo = {.bloom = bl > 0 || rays, .bloom_dither = rays || C.bloom_dither, .tint = C.tint_mul != 0xFFFFFF || C.tint_add != 0, .mul = C.tint_mul, .add = C.tint_add,
                     .flash_a = clampi(flash_a, 0, 256), .flash_c = flash_c, .vig = clampi((int)(C.vignette * I * 256), 0, 256),
                     .vig_c = C.vignette_col, .dither = C.dither && !gfx_smooth_default, .cx = W * 0.5f, .cy = y0 + h * 0.5f};
    if (fo.bloom || fo.tint || fo.flash_a || fo.vig) finish(y0, h, &fo);
    t2 = dg_time_ms(); stage_ms[T_FINISH] = t2 - t1; t1 = t2;

    // 6. Speedlines
    float la = C.lines * ramp(S.fwd, C.lines_min) * IM;
    if (la > 0.01f) speedlines(y0, h, cx, cy, C.lines_n, la, C.lines_color, C.lines_mode, M.dx < 0 ? -1.f : 1.f);
    t2 = dg_time_ms(); stage_ms[T_LINES] = t2 - t1;
    stage_ms[T_TOTAL] = last_ms = t2 - t0;
}

void post_end_tick(void) {
    // native Auflösung: Post arbeitet mit 320×240-Puffern -> automatisch nur in Grundauflösung (sonst post.apply in gfx.lores)
    if (!applied && C.autoapply && (cfg_active() || n_kicks > 0) && dg_w == DG_W) apply(0, H);
    applied = false;
    tick++;
    int j = 0;
    for (int i = 0; i < n_kicks; i++) if (--kicks[i].t > 0) kicks[j++] = kicks[i];
    n_kicks = j;
    memset(&M, 0, sizeof M);
    if (!hist_used) hist_ok = false;
    hist_used = false;
}

void post_reset(void) {
    C = CFG_OFF;
    memset(&M, 0, sizeof M);
    auto_mode = 0; prev_ok = false; view_seq = view_used = 0;
    memset(&view, 0, sizeof view);
    reset_motion();
    n_kicks = 0; applied = false; tick = 0; last_ms = 0; last_flash = -1000;
    memset(sl, 0, sizeof sl);
}

// --- Lua-API -------------------------------------------------------------------------------------------------
static float num(lua_State *L, int t, const char *k, float def) {
    lua_getfield(L, t, k);
    float v = lua_isnumber(L, -1) ? fin((float)lua_tonumber(L, -1), def) : def;
    lua_pop(L, 1);
    return v;
}
static bool has(lua_State *L, int t, const char *k) { bool r = lua_getfield(L, t, k) != LUA_TNIL; lua_pop(L, 1); return r; }
static uint32_t col(lua_State *L, int t, const char *k, uint32_t def) {
    lua_getfield(L, t, k);
    uint32_t v = lua_isnoneornil(L, -1) ? def : dg_lua_color(L, lua_gettop(L));
    lua_pop(L, 1);
    return v;
}
static bool flag(lua_State *L, int t, const char *k, bool def) {
    lua_getfield(L, t, k);
    bool v = lua_isnil(L, -1) ? def : lua_toboolean(L, -1);
    lua_pop(L, 1);
    return v;
}
static float argf(lua_State *L, int i, float def) { return fin((float)luaL_optnumber(L, i, def), def); }
// Bereich y0, h in Lua-Pixeln -> Bildzeilen (hf NaN = bis zum Bildende); HD über den Endpunkt (lückenlos)
static void span_px(float y0f, float hf, int *y0, int *h) {
    if (dg_k == 1) { *y0 = clampi((int)y0f, 0, H); *h = clampi(hf == hf ? (int)hf : H - *y0, 0, H - *y0); return; }
    *y0 = clampi((int)floorf(y0f * dg_k), 0, H);
    *h = hf == hf ? clampi((int)floorf((y0f + hf) * dg_k) - *y0, 0, H - *y0) : H - *y0;
}
static void region(lua_State *L, int i, int *y0, int *h) { span_px(argf(L, i, 0), argf(L, i + 1, NAN), y0, h); }  // optional y0, h ab i
static void tregion(lua_State *L, int t, int *y0, int *h) { span_px(num(L, t, "y0", 0), num(L, t, "h", NAN), y0, h); }  // {y0=, h=}

// post.preset("fps") – "off","fps","kart","runner","speed2d","flyer","voxel","platformer"
static int l_preset(lua_State *L) { preset(luaL_checkoption(L, 1, "off", PRESETS)); return 0; }

// post.set{...} – einzelne Werte ändern (siehe README)
static int l_set(lua_State *L) {
    luaL_checktype(L, 1, LUA_TTABLE);
    C.intensity = num(L, 1, "intensity", C.intensity); C.motionfx = num(L, 1, "motionfx", C.motionfx);
    C.flashfx = num(L, 1, "flashfx", C.flashfx); C.autoapply = flag(L, 1, "auto", C.autoapply);
    C.shutter = num(L, 1, "shutter", C.shutter); C.blur_min = num(L, 1, "blur_min", C.blur_min);
    C.blur_max = clampf(num(L, 1, "blur_max", C.blur_max), 0, 32); C.pitch_min = num(L, 1, "pitch_min", C.pitch_min);
    C.move_min = num(L, 1, "move_min", C.move_min); C.blur_mix = clampf(num(L, 1, "blur_mix", C.blur_mix), 0, 1);
    C.yaw = flag(L, 1, "yaw", C.yaw); C.pitch = flag(L, 1, "pitch", C.pitch); C.move = flag(L, 1, "move", C.move);
    C.zoom_e = clampf(num(L, 1, "zoom_e", C.zoom_e), 0, 0.5f); C.zoom_k = clampf(num(L, 1, "zoom_k", C.zoom_k), 0, 0.9f);
    C.zoom_min = num(L, 1, "zoom_min", C.zoom_min);
    C.radial = clampf(num(L, 1, "radial", C.radial), 0, 0.5f); C.radial_min = num(L, 1, "radial_min", C.radial_min);
    C.lines = clampf(num(L, 1, "lines", C.lines), 0, 1.5f); C.lines_min = num(L, 1, "lines_min", C.lines_min);
    C.lines_n = clampi((int)num(L, 1, "lines_n", (float)C.lines_n), 1, 64); C.lines_color = col(L, 1, "lines_color", C.lines_color);
    if (has(L, 1, "lines_mode")) {
        lua_getfield(L, 1, "lines_mode");
        static const char *const modes[] = {"radial", "horizontal", NULL};
        C.lines_mode = luaL_checkoption(L, lua_gettop(L), "radial", modes);
        lua_pop(L, 1);
    }
    C.bloom = clampf(num(L, 1, "bloom", C.bloom), 0, 2); C.bloom_thresh = clampi((int)num(L, 1, "bloom_thresh", (float)C.bloom_thresh), 0, 254);
    C.godrays = clampf(num(L, 1, "godrays", C.godrays), 0, 2);
    C.vignette = clampf(num(L, 1, "vignette", C.vignette), 0, 1); C.vignette_col = col(L, 1, "vignette_color", C.vignette_col);
    C.ghost = clampf(num(L, 1, "ghost", C.ghost), 0, 0.9f); C.dither = flag(L, 1, "dither", C.dither);
    C.bloom_dither = flag(L, 1, "bloom_dither", C.bloom_dither);
    C.quality = clampi((int)num(L, 1, "quality", (float)C.quality), 0, 2);
    C.tint_mul = col(L, 1, "tint", C.tint_mul); C.tint_add = col(L, 1, "tint_add", C.tint_add);
    return 0;
}

// post.get() -> Tabelle der aktuellen Einstellungen (für Menüs/Tests)
static int l_get(lua_State *L) {
    lua_newtable(L);
#define SETN(k, v) (lua_pushnumber(L, (v)), lua_setfield(L, -2, k))
#define SETB(k, v) (lua_pushboolean(L, (v)), lua_setfield(L, -2, k))
    SETN("intensity", C.intensity); SETN("motionfx", C.motionfx); SETN("flashfx", C.flashfx); SETB("auto", C.autoapply);
    SETN("shutter", C.shutter); SETN("blur_min", C.blur_min); SETN("blur_max", C.blur_max); SETN("pitch_min", C.pitch_min);
    SETN("move_min", C.move_min); SETN("blur_mix", C.blur_mix); SETB("yaw", C.yaw); SETB("pitch", C.pitch); SETB("move", C.move);
    SETN("zoom_e", C.zoom_e); SETN("zoom_k", C.zoom_k); SETN("zoom_min", C.zoom_min); SETN("radial", C.radial);
    SETN("radial_min", C.radial_min); SETN("lines", C.lines); SETN("lines_min", C.lines_min); SETN("lines_n", C.lines_n);
    SETN("bloom", C.bloom); SETN("bloom_thresh", C.bloom_thresh); SETN("godrays", C.godrays); SETN("vignette", C.vignette);
    SETN("vignette_color", C.vignette_col); SETN("ghost", C.ghost); SETB("dither", C.dither); SETB("bloom_dither", C.bloom_dither); SETN("quality", C.quality);
    SETN("tint", C.tint_mul); SETN("tint_add", C.tint_add);
#undef SETN
#undef SETB
    return 1;
}

// post.motion{yaw=, pitch=, fwd=, dx=, dy=, cx=, cy=, fov=, sun={x,y}, cut=, auto="ray"|"vox"|false}
// yaw in rad/Tick, pitch und dx/dy in px/Tick, fwd = Tempo 0..1 (Zoom-Feedback, Radial, Speedlines).
// auto bleibt bis zur nächsten Änderung; alle anderen Werte gelten für diesen Tick.
static int l_motion(lua_State *L) {
    luaL_checktype(L, 1, LUA_TTABLE);
    if (has(L, 1, "yaw")) M.yaw = num(L, 1, "yaw", 0), M.has_yaw = true;
    if (has(L, 1, "pitch")) M.pitch = kf(num(L, 1, "pitch", 0)), M.has_pitch = true;
    if (has(L, 1, "fov")) M.fov = num(L, 1, "fov", 1.25f), M.has_fov = true;
    if (has(L, 1, "cx") || has(L, 1, "cy")) M.cx = kf(num(L, 1, "cx", W * 0.5f / dg_k)), M.cy = kf(num(L, 1, "cy", H * 0.5f / dg_k)), M.has_c = true;
    M.fwd = num(L, 1, "fwd", M.fwd);
    if (has(L, 1, "dx")) M.dx = kf(num(L, 1, "dx", M.dx / dg_k));   // M.* in Bildpixeln
    if (has(L, 1, "dy")) M.dy = kf(num(L, 1, "dy", M.dy / dg_k));
    if (flag(L, 1, "cut", false)) M.cut = true;
    if (lua_getfield(L, 1, "sun") == LUA_TTABLE) {
        lua_rawgeti(L, -1, 1); lua_rawgeti(L, -2, 2);
        M.sunx = kf(fin((float)lua_tonumber(L, -2), 0)); M.suny = kf(fin((float)lua_tonumber(L, -1), 0)); M.has_sun = true;
        lua_pop(L, 2);
    }
    lua_pop(L, 1);
    lua_getfield(L, 1, "auto");
    if (lua_type(L, -1) == LUA_TSTRING) {
        static const char *const modes[] = {"off", "ray", "vox", NULL};
        int m = luaL_checkoption(L, lua_gettop(L), "off", modes);
        if (m != auto_mode) prev_ok = false;
        auto_mode = m;
    } else if (lua_isboolean(L, -1) && !lua_toboolean(L, -1)) auto_mode = 0;
    lua_pop(L, 1);
    return 0;
}

// post.kick{ca=px, flash=farbe, flash_a=0..255, shock={x,y,r=,w=,amp=}, haze=px, tilt=rad, zoom=anteil, t=ticks}
static int l_kick(lua_State *L) {
    luaL_checktype(L, 1, LUA_TTABLE);
    int t = clampi((int)num(L, 1, "t", 10), 1, 600);
    // Pixelwerte der Kicks gleich in Bildpixeln ablegen
    if (has(L, 1, "ca")) add_kick((kick){.kind = K_CA, .t0 = t, .v = kf(clampf(num(L, 1, "ca", 2), 0, 16))});
    if (has(L, 1, "flash")) {
        float a = clampf(num(L, 1, "flash_a", 140), 0, 255);
        if ((int)tick - last_flash < 20) a *= 0.5f;  // Photosensibilität: höchstens ~3 volle Blitze pro Sekunde
        last_flash = (int)tick;
        add_kick((kick){.kind = K_FLASH, .t0 = t, .v = a * 256 / 255, .col = col(L, 1, "flash", 0xFFFFFF)});
    }
    if (lua_getfield(L, 1, "shock") == LUA_TTABLE) {
        int s = lua_gettop(L);
        lua_rawgeti(L, s, 1); lua_rawgeti(L, s, 2);
        const float mx = (float)(W / 2) / dg_k, my = (float)(H / 2) / dg_k;
        float x = fin((float)luaL_optnumber(L, -2, mx), mx), y = fin((float)luaL_optnumber(L, -1, my), my);
        lua_pop(L, 2);
        add_kick((kick){.kind = K_SHOCK, .t0 = clampi((int)num(L, s, "t", (float)(t > 12 ? t : 16)), 1, 600), .x = kf(num(L, s, "x", x)),
                        .y = kf(num(L, s, "y", y)), .r = kf(clampf(num(L, s, "r", 48), 1, 400)), .w = kf(clampf(num(L, s, "w", 8), 1, 64)),
                        .v = kf(clampf(num(L, s, "amp", 4), -24, 24))});
    }
    lua_pop(L, 1);
    if (has(L, 1, "haze")) add_kick((kick){.kind = K_HAZE, .t0 = t, .v = kf(clampf(num(L, 1, "haze", 3), 0, 32))});
    if (has(L, 1, "tilt")) add_kick((kick){.kind = K_TILT, .t0 = t, .v = clampf(num(L, 1, "tilt", 0.03f), -0.5f, 0.5f)});
    if (has(L, 1, "zoom")) add_kick((kick){.kind = K_ZOOM, .t0 = t, .v = clampf(num(L, 1, "zoom", 0.03f), -0.5f, 0.5f)});
    return 0;
}

// post.apply([y0, h]) oder post.apply{y0=, h=} – Pipeline jetzt auf diesen Bereich (vor HUD/Waffe/UI aufrufen)
static int l_apply(lua_State *L) {
    int y0, h;
    if (lua_istable(L, 1)) tregion(L, 1, &y0, &h);
    else region(L, 1, &y0, &h);
    if (dg_w != DG_W) return luaL_error(L, "post.apply: in nativer Auflösung nur innerhalb von gfx.lores()");
    apply(y0, h);
    return 0;
}

static int l_cut(lua_State *L) { (void)L; M.cut = true; reset_motion(); return 0; }
static int l_ms(lua_State *L) { lua_pushnumber(L, last_ms); return 1; }
static int l_active(lua_State *L) { lua_pushboolean(L, cfg_active() || n_kicks > 0); return 1; }
static int l_stats(lua_State *L) {  // Millisekunden pro Stufe des letzten apply
    lua_newtable(L);
    for (int i = 0; i < 7; i++) { lua_pushnumber(L, stage_ms[i]); lua_setfield(L, -2, STAGE[i]); }
    return 1;
}

// --- Direktbefehle (wirken sofort auf dg_fb) ---------------------------------------------------------------------
// post.dirblur(dx, dy [, y0, h]) – Box-Unschärfe der Länge |dx| bzw. |dy| (dominante Achse)
static int l_dirblur(lua_State *L) {
    int dx = abs((int)kf(argf(L, 1, 0))), dy = abs((int)kf(argf(L, 2, 0))), y0, h;
    region(L, 3, &y0, &h);
    if (dx > 64 * dg_k) dx = 64 * dg_k;
    if (dy > 64 * dg_k) dy = 64 * dg_k;
    if (dx >= dy && dx > 1) hblur(y0, h, dx, W / 2, 0, 0, 0, 256);
    else if (dy > 1) vblur(y0, h, dy, 256);
    return 0;
}
// post.zoomblur(cx, cy, s [, n=4, half=true]) – radial Richtung (cx, cy), Länge = s·Radius
static int l_zoomblur(lua_State *L) {
    radial(0, H, kf(argf(L, 1, (float)(W / 2) / dg_k)), kf(argf(L, 2, (float)(H / 2) / dg_k)), clampf(argf(L, 3, 0.05f), 0, 0.5f),
           clampi((int)luaL_optinteger(L, 4, 4), 2, 16), kf(1.5f), lua_isnoneornil(L, 5) ? true : lua_toboolean(L, 5));
    return 0;
}
// post.ghost(k [, shx, shy, y0, h]) – Nachleuchten mit dem Bild des letzten Aufrufs (k 0..0.9)
static int l_ghost(lua_State *L) {
    int y0, h;
    region(L, 4, &y0, &h);
    feedback(y0, h, W / 2, y0 + h / 2, 0, clampi((int)(argf(L, 1, 0.5f) * 256), 0, 230), kf(argf(L, 2, 0)), kf(argf(L, 3, 0)));
    return 0;
}
// post.bloom(a [, thresh, y0, h])
static int l_bloom(lua_State *L) {
    int y0, h;
    region(L, 3, &y0, &h);
    if (h <= 0) return 0;
    bloom_down(bq, y0, h, (int)argf(L, 2, 225));
    bloom_blur(clampi((int)(argf(L, 1, 0.4f) * 256), 0, 512));
    finish(y0, h, &(finish_opt){.bloom = true, .mul = 0xFFFFFF, .cx = W / 2, .cy = y0 + h / 2});
    return 0;
}
// post.godrays(sx, sy, a [, thresh]) – Lichtstrahlen von der Bildposition (sx, sy)
static int l_godrays(lua_State *L) {
    memset(bq, 0, sizeof bq);
    bloom_down(bsrc, 0, H, (int)argf(L, 4, 175));
    godrays_q(kf(argf(L, 1, (float)(W / 2) / dg_k)), kf(argf(L, 2, 40)), argf(L, 3, 0.5f));
    finish(0, H, &(finish_opt){.bloom = true, .bloom_dither = true, .mul = 0xFFFFFF, .cx = W / 2, .cy = H / 2});
    return 0;
}
static int l_ca(lua_State *L) { int y0, h; region(L, 2, &y0, &h); ca(y0, h, (int)kf(argf(L, 1, 2))); return 0; }
// post.vignette(a [, farbe, y0, h])
static int l_vignette(lua_State *L) {
    int y0, h;
    region(L, 3, &y0, &h);
    finish(y0, h, &(finish_opt){.vig = clampi((int)(argf(L, 1, 0.2f) * 256), 0, 256), .vig_c = lua_isnoneornil(L, 2) ? 0x2A1030 : dg_lua_color(L, 2),
                                .dither = !gfx_smooth_default, .mul = 0xFFFFFF, .cx = W / 2, .cy = y0 + h / 2});   // render.smooth: Verlauf
    return 0;
}
// post.tint(mul [, add, y0, h]) – Farbe multiplizieren (0xFFFFFF = neutral) und addieren
static int l_tint(lua_State *L) {
    int y0, h;
    region(L, 3, &y0, &h);
    finish(y0, h, &(finish_opt){.tint = true, .mul = dg_lua_color(L, 1), .add = lua_isnoneornil(L, 2) ? 0 : dg_lua_color(L, 2), .cx = W / 2, .cy = H / 2});
    return 0;
}
// post.haze(y0, h, amp, freq, phase)
static int l_haze(lua_State *L) {
    int y0, h;
    region(L, 1, &y0, &h);
    haze(y0, h, kf(clampf(argf(L, 3, 3), 0, 64)), argf(L, 4, 0.2f) / dg_k, argf(L, 5, 0));   // freq je Lua-Zeile
    return 0;
}
// post.shock(x, y, r, w, amp)
static int l_shock(lua_State *L) {
    shock(0, H, kf(argf(L, 1, (float)(W / 2) / dg_k)), kf(argf(L, 2, (float)(H / 2) / dg_k)), kf(clampf(argf(L, 3, 48), 0, 400)),
          kf(clampf(argf(L, 4, 8), 1, 64)), kf(clampf(argf(L, 5, 4), -24, 24)));
    return 0;
}
// post.xform(ang, zoom, dx, dy [, y0, h]) – Bild drehen/zoomen um die Mitte (kurze Kicks!)
static int l_xform(lua_State *L) {
    int y0, h;
    region(L, 5, &y0, &h);
    xform(y0, h, W / 2, y0 + h / 2, clampf(argf(L, 1, 0), -3.2f, 3.2f), clampf(argf(L, 2, 1), 0.2f, 8), kf(argf(L, 3, 0)), kf(argf(L, 4, 0)));
    return 0;
}
// post.speedlines{cx=, cy=, n=24, amount=0..1, color=, mode="radial"|"horizontal", dir=1|-1, y0=, h=}
static int l_speedlines(lua_State *L) {
    luaL_checktype(L, 1, LUA_TTABLE);
    int y0, h, mode = 0;
    tregion(L, 1, &y0, &h);
    lua_getfield(L, 1, "mode");
    if (lua_type(L, -1) == LUA_TSTRING) mode = strcmp(lua_tostring(L, -1), "horizontal") == 0;
    lua_pop(L, 1);
    float cx = kf(num(L, 1, "cx", (float)(W / 2) / dg_k)), cy = kf(num(L, 1, "cy", (float)(y0 + h / 2) / dg_k));
    speedlines(y0, h, cx, cy, (int)num(L, 1, "n", 24), num(L, 1, "amount", 1), col(L, 1, "color", 0xFFFFFF), mode, num(L, 1, "dir", 1));
    return 0;
}

// post.mosaic(n [, y0, h]) – SNES-Mosaik: n×n-Blöcke übernehmen ihr Pixel oben links (Übergänge, Treffer)
static int l_mosaic(lua_State *L) {
    int n = clampi((int)argf(L, 1, 2), 1, 64) * dg_k, y0, h;   // Blöcke in Lua-Pixeln
    region(L, 2, &y0, &h);
    if (n < 2) return 0;
    if (g2d_rec) { g2d_fx_mosaic(y0, h, n); return 0; }
    for (int by = y0; by < y0 + h; by += n) {
        uint32_t *src = dg_fb + by * W;
        for (int x = 0; x < W; x += n) {
            uint32_t c = src[x];
            int e = x + n < W ? x + n : W;
            for (int k = x + 1; k < e; k++) src[k] = c;
        }
        int bh = by + n <= y0 + h ? n : y0 + h - by;
        for (int r = 1; r < bh; r++) memcpy(dg_fb + (by + r) * W, src, (size_t)W * 4);
    }
    return 0;
}

// post.light{ dark = 0..255, color = 0x100820, soft = 24, y0 =, h =, {x, y, r}, … } – Dunkelheit mit Lichtkreisen
// (Höhlen, Iris-Blende mit soft = 0). Helligkeit in 2×2-Blöcken, Bayer-Raster je Pixel mit 9 Stufen (pixeltreu, billig).
// HD: Lichter, soft, y0/h in Lua-Pixeln; Blöcke 2·dg_k Bildpixel (Raster gleich groß wie in 320×240).
#define LIGHT_MAX 24
// Weiche Fassung (render.smooth): Deckkraft dark·(1 − best) je Pixel, Lichtrand über soft Bildpixel (soft 0: 1 px Kante)
typedef struct { int y0, h, dark; uint32_t c; float soft; int n; const float *lx, *ly, *lr; } dark_job;
static void dark_strip(int k, void *ctx) {
    const dark_job *J = ctx;
    const int ya = J->y0 + k * J->h / 8, yb = J->y0 + (k + 1) * J->h / 8;
    const int cr = (J->c >> 16) & 255, cg = (J->c >> 8) & 255, cb = J->c & 255;
    for (int y = ya; y < yb; y++) {
        const float py = y + 0.5f;
        int act[LIGHT_MAX], xa[LIGHT_MAX], xb[LIGHT_MAX], na = 0;
        for (int i = 0; i < J->n; i++) {
            const float dy = py - J->ly[i], r = J->lr[i] + 1;
            if (fabsf(dy) >= r) continue;
            const float hw = sqrtf(r * r - dy * dy);
            act[na] = i; xa[na] = clampi((int)(J->lx[i] - hw), 0, W); xb[na] = clampi((int)(J->lx[i] + hw) + 1, 0, W); na++;
        }
        uint32_t *d = dg_fb + y * W;
        for (int x = 0; x < W; x++) {
            float best = 0, px = x + 0.5f;
            for (int q = 0; q < na && best < 1; q++) {
                if (x < xa[q] || x >= xb[q]) continue;
                const int i = act[q];
                const float dx = px - J->lx[i], dy = py - J->ly[i], dist = sqrtf(dx * dx + dy * dy), r = J->lr[i];
                float v = J->soft > 0 ? (r - dist) / J->soft : r - dist + 0.5f;
                v = clampf(v, 0, 1);
                if (v > best) best = v;
            }
            const int al = (int)((float)J->dark * (1.0f - best) + 0.5f);
            if (al <= 0) continue;
            const uint32_t p = d[x];
            int pr = (p >> 16) & 255, pg = (p >> 8) & 255, pb = p & 255;
            pr += ((cr - pr) * al) >> 8; pg += ((cg - pg) * al) >> 8; pb += ((cb - pb) * al) >> 8;
            d[x] = (p & 0xFF000000u) | ((uint32_t)pr << 16) | ((uint32_t)pg << 8) | (uint32_t)pb;
        }
    }
}
static int l_light(lua_State *L) {
    luaL_checktype(L, 1, LUA_TTABLE);
    int dark = clampi((int)num(L, 1, "dark", 200), 0, 255);
    uint32_t c = col(L, 1, "color", 0x100820);
    float soft = kf(clampf(num(L, 1, "soft", 24), 0, 200));
    int y0, h;
    tregion(L, 1, &y0, &h);
    float lx[LIGHT_MAX], ly[LIGHT_MAX], lr[LIGHT_MAX];
    int n = 0;
    int len = (int)lua_rawlen(L, 1);
    for (int i = 1; i <= len && n < LIGHT_MAX; i++) {
        lua_rawgeti(L, 1, i);
        if (lua_istable(L, -1)) {
            lua_rawgeti(L, -1, 1); lua_rawgeti(L, -2, 2); lua_rawgeti(L, -3, 3);
            lx[n] = kf((float)luaL_optnumber(L, -3, 0)); ly[n] = kf((float)luaL_optnumber(L, -2, 0)); lr[n] = kf((float)luaL_optnumber(L, -1, 0));
            lua_pop(L, 3);
            if (lr[n] > 0) n++;
        }
        lua_pop(L, 1);
    }
    if (dark == 0) return 0;
    if (g2d_rec) { g2d_fx_dark(y0, h, dark, c, soft, n, lx, ly, lr); return 0; }   // GPU-2D: weich statt 2×2-Raster
    if (gfx_smooth_default) {   // game.json render.smooth: weicher Verlauf je Pixel statt 2×2-Blöcken mit Bayer-Raster
        dark_job J = {y0, h, dark, c, soft, n, lx, ly, lr};
        dg_par_for(8, dark_strip, &J);
        return 0;
    }
    static const uint8_t bayer[4][4] = {{0, 8, 2, 10}, {12, 4, 14, 6}, {3, 11, 1, 9}, {15, 7, 13, 5}};
    int cr = (c >> 16) & 255, cg = (c >> 8) & 255, cb = c & 255;
    const int B = 2 * dg_k;   // Blockgröße in Bildpixeln
    for (int y = y0; y < y0 + h; y += B) {
        float py = (float)y + (float)B * 0.5f;
        // Lichter, die diese Zeile berühren
        int act[LIGHT_MAX], na = 0;
        for (int i = 0; i < n; i++) if (fabsf(py - ly[i]) < lr[i]) act[na++] = i;
        int rows = y + B <= y0 + h ? B : y0 + h - y;
        for (int x = 0; x < W; x += B) {
            float best = 0, px = (float)x + (float)B * 0.5f;
            for (int k = 0; k < na && best < 1; k++) {
                int i = act[k];
                float dx = px - lx[i], dy = py - ly[i], d2 = dx * dx + dy * dy, r = lr[i];
                if (d2 < r * r) {
                    float v = soft > 0 ? (r - sqrtf(d2)) / soft : 1.0f;
                    if (v > 1) v = 1;
                    if (v > best) best = v;
                }
            }
            int a = (int)((float)dark * (1.0f - best));
            if (a <= 0) continue;
            // Helligkeit je 2×2-Block, Raster je Lua-Pixel mit 8 Stufen (vorher 4 Stufen im Blockraster = grobes Schachbrett)
            for (int r = 0; r < rows; r++) {
                uint32_t *d = dg_fb + (y + r) * W + x;
                for (int k = 0; k < B && x + k < W; k++) {
                    int al;
                    if (best <= 0) al = dark;   // volle Dunkelheit gleichmässig (kein Raster über der ganzen Fläche)
                    else {
                        int lv = ((a * 128) / dark + bayer[((y + r) / dg_k) & 3][((x + k) / dg_k) & 3]) >> 4;   // 0..8 relativ zu dark, nur am Lichtrand
                        if (lv <= 0) continue;
                        al = lv >= 8 ? dark : dark * lv / 8;
                    }
                    uint32_t p = d[k];
                    int pr = (p >> 16) & 255, pg = (p >> 8) & 255, pb = p & 255;
                    pr += ((cr - pr) * al) >> 8; pg += ((cg - pg) * al) >> 8; pb += ((cb - pb) * al) >> 8;
                    d[k] = (p & 0xFF000000u) | ((uint32_t)pr << 16) | ((uint32_t)pg << 8) | (uint32_t)pb;
                }
            }
        }
    }
    return 0;
}

static const luaL_Reg api[] = {
    {"preset", l_preset}, {"set", l_set}, {"get", l_get}, {"motion", l_motion}, {"kick", l_kick}, {"apply", l_apply},
    {"cut", l_cut}, {"ms", l_ms}, {"stats", l_stats}, {"active", l_active},
    {"dirblur", l_dirblur}, {"zoomblur", l_zoomblur}, {"ghost", l_ghost}, {"bloom", l_bloom}, {"godrays", l_godrays},
    {"ca", l_ca}, {"vignette", l_vignette}, {"tint", l_tint}, {"haze", l_haze}, {"shock", l_shock}, {"xform", l_xform},
    {"speedlines", l_speedlines}, {"mosaic", l_mosaic}, {"light", l_light}, {NULL, NULL},
};

void post_lua_open(lua_State *L) {
    luaL_newlib(L, api);
    lua_setglobal(L, "post");
}
