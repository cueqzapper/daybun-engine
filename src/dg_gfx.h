// dgcore – Grafik: 320×240-Echtfarben-Framebuffer (Farbmodell „PS1+“).
#pragma once
#include "dg.h"

typedef enum { DG_BLEND_ALPHA, DG_BLEND_ADD, DG_BLEND_SUB, DG_BLEND_MUL, DG_BLEND_HALF } dg_blend;

// Bild mit geradem (nicht vormultipliziertem) Alpha, Pixel 0xAARRGGBB.
typedef struct {
    int w, h;
    uint32_t *px;
    int k;  // Pixeldichte: 0/1 = normal, 2 = art/<name>@2x.png (HD-Modus); logische Größe = w/k × h/k
} dg_image;
static inline int img_k(const dg_image *im) { return im && im->k > 1 ? im->k : 1; }

// Aktuelles Zeichenziel, 0x00RRGGBB, Zeilenlänge dg_w. Normal 320×240; mit gfx.screen(640, 480) native Auflösung.
// Module mit festen 320×240-Puffern (vox, ray, blk, m7, road, tmap, g3d, sky, post) schreiben mit Zeilenlänge DG_W:
// in nativer Auflösung nur innerhalb von gfx_lores_begin/end (dann zeigt dg_fb auf den 320×240-Zwischenpuffer).
extern uint32_t *dg_fb;
extern uint32_t dg_fb_main[DG_MAXW * DG_MAXH];  // das eigentliche Bild (Ausgabe liest hier, dg_w×dg_h)

// Auflösung wählen (logisch, aus Sicht des Spiels): 320×240 oder 640×480. Liefert false bei anderen Größen.
// Setzt dg_w/dg_h (Bildpixel) und dg_k; im HD-Modus wird 320×240 zu 640×480 Bildpixeln mit dg_k = 2.
bool gfx_set_screen(int w, int h);
// Grundauflösung in nativer Auflösung: Bereich (lo-Pixel) wird aus dem Bild verkleinert, dg_fb zeigt danach auf
// einen 320×240-Puffer; gfx_lores_end vergrößert den Bereich 2× zurück. In 320×240 sind beide wirkungslos.
void gfx_lores_begin(int x, int y, int w, int h);
void gfx_lores_end(void);
bool gfx_in_lores(void);

void gfx_clear(uint32_t rgb);
void gfx_rect(int x, int y, int w, int h, uint32_t rgb, int alpha, dg_blend mode);
void gfx_blit(const dg_image *img, int x, int y, bool flip, int alpha, dg_blend mode);
void gfx_blit_scaled(const dg_image *img, int x, int y, bool flip, int alpha, dg_blend mode, int scale);  // ganzzahlig, nearest

// Erweiterter Blit (gfx.spr mit sx/sy/tint/silhouette/dither): nicht ganzzahlige X/Y-Skalierung (nearest) um
// einen Ankerpunkt, Tönung bis zur Silhouette, Bayer-Deckkraft. (x, y) ist die Bildschirmposition des Ankers
// (ax, ay) in Bildpixeln; beim Spiegeln wird der Anker mitgespiegelt. Zielgröße = round(w·sx) × round(h·sy),
// die Breite ändert sich also in ganzen Pixeln (Squash & Stretch bleibt pixeltreu).
typedef struct {
    float sx, sy;          // Skalierung (1 = normal)
    float ax, ay;          // Anker im Bild (Pixel)
    bool flip;
    int alpha;             // 0..255
    dg_blend mode;
    uint32_t tint;         // Tönungsfarbe
    int tintamt;           // 0..256: 0 = aus, 256 = Silhouette (Form in Vollfarbe)
    int dither;            // 0..255: Deckkraft per 4×4-Bayer-Muster (255 = alle Pixel, echte Pixel statt Mischfarben)
    bool smooth;           // bilinear statt nearest (gemalte Grafik in nativer Auflösung; Pixelart: aus lassen)
    float rot;             // Drehung um den Anker (Radiant, im Uhrzeigersinn); ≠ 0: immer bilinear (CPU: gedrehter Blit)
    float fx, fy;          // Subpixel-Anteil der Ankerposition (0..1 Bildpixel): GPU-2D bei linearer Filterung und Drehung
} dg_blit_opt;
// Spiel will weiche Skalierung (game.json "render": {"smooth": true}): gfx.spr/Kacheln mit Maßstab ≠ 1 standardmäßig bilinear
extern bool gfx_smooth_default;
void gfx_blit_ex(const dg_image *img, int x, int y, const dg_blit_opt *o);
extern const uint8_t dg_bayer4[4][4];  // 0..15
void gfx_glow(int cx, int cy, int r, uint32_t rgb, int alpha);
void gfx_text(const char *s, int x, int y, uint32_t rgb);
void gfx_text_scaled(const char *s, int x, int y, uint32_t rgb, int scale);
void gfx_text_outline(const char *s, int x, int y, uint32_t rgb, uint32_t outline, int scale);  // UI-Schrift mit Umriss

// Weiche UI-Schrift. grow ist die Umrissdicke in Bildschirmpixeln (0 = kein Umriss).
// Schatten ist die Silhouette (mit grow) um (shx, shy). grad: 0 fest, 1 quer, 2 hoch, 3 je Glyphe.
// reveal < 0 zeichnet alle Glyphen. wave ist die Amplitude in Pixeln, phase der Takt.
typedef struct dg_text_fx {
    int scale, grow, shx, shy, shadow_on;
    uint32_t ink, ink2, outline, shadow;
    int grad, rainbow, phase, alpha, reveal, wave;
} dg_text_fx;
void gfx_text_fx(const char *s, int x, int y, const dg_text_fx *fx);

int gfx_text_width(const char *s);
// Tintenbreite bei Stufe scale (logische Pixel). Pixelschrift: gfx_text_width(s) * scale; weiche Schrift (dg_font.c):
// aufgerundete Breite der proportionalen Glyphen bei genau dieser Stufe (gfx.textwidth(s, stufe), dg_ui.lua)
int gfx_text_width_s(const char *s, int scale);

// --- Weiche Schrift (Paket E3, dg_font.c, docs/engine/SCHRIFT-HD.md) ------------------------------------------
// Getönter Teilrechteck-Blit aus einem Glyphen-Atlas. Atlaspixel: Rotkanal = Deckung (0..255, kantengeglättet),
// Alphakanal = Distanzfeld (128 = Glyphenkante, dist Stufen je Atlaspixel, innen > 128).
// Quelle (sx, sy, sw, sh) im Atlas, Ziel (dx, dy, dw, dh) in Bildpixeln – Gleitkomma, ≠ Quellgröße = bilinear.
//   chan COVER: Deckung = Rotkanal.
//   chan DIST:  Deckung aus dem Distanzfeld, Kante um grow Zielpixel nach außen (Umriss, Schatten; grow 0 = Füllung
//               bei Vergrößerung, bleibt scharf).
// Farbe rgb, mit grad 1 (x) / 2 (y) Verlauf rgb → rgb2 von g0 über glen Zielpixel. alpha 0..255 Gesamtdeckkraft.
// cover = true: nicht mischen, sondern die größte Deckung in die Abdeckmaske schreiben (gfx_cover_begin/flush;
// halbtransparente Umrisse überlappender Glyphen mischen so jedes Pixel nur einmal) – nur CPU.
// GPU-Aufzeichnung (E1): jeder Aufruf ohne cover ist genau ein Quad (Textur = dg_font_atlas(), Shader: COVER =
// tex.r, DIST = clamp((tex.a·255 − 128) / dist · dw/sw + grow + 0,5, 0, 1); Verlauf = Eckfarben).
typedef enum { DG_SUB_COVER = 0, DG_SUB_DIST = 1 } dg_sub_chan;
typedef struct {
    dg_sub_chan chan;
    float grow;           // DIST: Kante nach außen in Zielpixeln
    float dist;           // DIST: Distanzstufen je Atlaspixel
    uint32_t rgb, rgb2;
    int grad, g0, glen;   // 0 = feste Farbe, 1 = Verlauf über x, 2 = über y
    int alpha;
    bool cover;
} dg_sub_opt;
void gfx_blit_sub(const dg_image *img, int sx, int sy, int sw, int sh, float dx, float dy, float dw, float dh,
                  const dg_sub_opt *o);
void gfx_cover_begin(int x0, int y0, int x1, int y1);  // Maske im Bereich leeren (Bildpixel, x1/y1 exklusiv)
void gfx_cover_flush(uint32_t rgb, int alpha);        // Maske einmal mit Farbe und Deckkraft einmischen

// HD-Modus (dg_k): dieselbe Schrift k-fach (Glyphenpixel, Schatten, Umriss); k = 1 ruft die normalen Funktionen
void gfx_text_k(const char *s, int x, int y, uint32_t rgb, int scale, int k);
void gfx_text_outline_k(const char *s, int x, int y, uint32_t rgb, uint32_t outline, int scale, int k);

// Nachgeladene Glyphen (Sprachpakete: CJK, 7 Zeilen, w ≤ 8 Spalten, Bit (w-1-k) = Spalte k).
// Die eingebaute 5×7-Schrift hat Vorrang; clear beim Spielende (leert auch die weiche Schrift, dg_font_clear).
bool gfx_glyph_add(uint32_t cp, int w, int adv, const uint8_t rows[7]);
void gfx_glyphs_clear(void);

// Formen (alle mit Deckkraft 0..255 und Blend-Modus)
void gfx_pset(int x, int y, uint32_t rgb, int alpha, dg_blend mode);
void gfx_line(int x0, int y0, int x1, int y1, uint32_t rgb, int alpha, dg_blend mode);
// Linie mit k Pixeln Stärke (HD-Modus: ein logisches Pixel); Endpunkte = linke obere Ecke des logischen Pixels
void gfx_line_k(int x0, int y0, int x1, int y1, uint32_t rgb, int alpha, dg_blend mode, int k);
void gfx_circ(int cx, int cy, int r, uint32_t rgb, int alpha, dg_blend mode);
void gfx_circfill(int cx, int cy, int r, uint32_t rgb, int alpha, dg_blend mode);
void gfx_poly(const int *xy, int n, uint32_t rgb, int alpha, dg_blend mode);  // gefüllt, gerade-ungerade-Regel
// Beleuchtete Kugel (Planeten): Licht von oben links, Glanzpunkt, Randleuchten in rim-Farbe.
void gfx_orb(int cx, int cy, int r, uint32_t rgb, uint32_t rim, int bright);

bool gfx_load_png(const char *path, dg_image *out);
void gfx_free_image(dg_image *img);

// Framebuffer ganzzahlig skaliert in ein 32-Bit-Ziel kopieren (XRGB8888), zentriert.
void gfx_present_32(uint32_t *dst, int dst_w, int dst_h, int dst_pitch_px, int scale);
