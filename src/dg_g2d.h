// dgcore – GPU-2D-Renderpfad „dg_g2d“ (10.10.2026, Paket E1 der HD-Jump'n'Runs). Doku: docs/engine/GPU-2D.md
//
// Wozu: Ohne ihn zeichnet die CPU alles in dg_fb, die GPU zeigt das Bild nur an. Mit ihm werden die 2D-Befehle
// (gfx_clear/rect/blit/blit_scaled/blit_ex, Formen, Schrift, Partikel, Post-Effekte) AUFGEZEICHNET statt in dg_fb
// gerechnet und beim Anzeigen auf der GPU abgespielt: in ein FBO mit DG_W×DG_H, Reihenfolge exakt wie aufgerufen,
// eine dynamische Vertexliste, ein Draw-Call je Lauf mit gleicher Textur und gleichem Blend-Modus (Atlanten für kleine
// Bilder). Danach zeigt dg_gpu_present_tex das FBO samt gfx.lights an. Zurückgelesen wird nie (nur für --shot/--shots).
//
// Aktiv nur, wenn (1) ein GL-Kontext da ist (dg_gpu_on: Anbernic mit [render] gpu = 1, PC mit DG_GPU=1), (2) das Spiel es
// will – game.json "render": {"gpu2d": true} oder gfx.gpu2d(true) –, (3) die Umgebung nicht DG_G2D=0 setzt (DG_G2D=1 schaltet
// ihn für jedes Spiel ein, zum Testen) und (4) das Bild DG_W×DG_H groß ist. Sonst bleibt jeder Weg exakt wie bisher.
//
// Farben/Blending: vormultipliziertes Alpha. ALPHA = (ONE, 1-SRC_ALPHA), HALF = ALPHA mit halber Deckkraft, ADD = (ONE, ONE),
// SUB = umgekehrte Subtraktion, MUL = (DST_COLOR, ZERO) mit Ausgabe mix(1, Farbe, Deckkraft). Bilder: wie auf der CPU
// bilinear nur auf Wunsch (gfx.spr smooth, game.json "render": {"smooth": true}, Drehung), sonst nächster Punkt. Bei
// bilinearer Filterung gelten Subpixel-Positionen (gfx.spr mit Gleitkomma-Koordinaten).
//
// CPU-Ebene (Rückfall für Module, die selbst in dg_fb schreiben: tmap, m7, g3d.draw2d, ray, vox, blk, road, sky):
// Deren Lua-Funktionen werden beim Einschalten eingepackt (g2d_lua_wrap). Während des Aufrufs zeigt dg_fb auf einen
// eigenen Puffer DG_W×DG_H, gefüllt mit G2D_LAYER_CLEAR. Konvention „Durchsichtigkeits-Byte“: das oberste Byte eines Pixels
// ist 255 − Deckkraft, die Farbe ist vormultipliziert. Normale Modul-Schreibzugriffe (rgb & 0xFFFFFF, oberes Byte 0) sind
// damit deckend; unberührte Pixel (0xFF000000) durchsichtig. Was gfx_* innerhalb des Aufrufs zeichnen, landet per CPU in
// derselben Ebene (Reihenfolge bleibt richtig). Am Ende werden nur die benutzten Zeilen hochgeladen (kein Rücklesen) und als
// Viereck an dieser Stelle der Befehlsfolge gezeichnet; mehrere Modulaufrufe ohne GPU-Befehl dazwischen teilen sich eine
// Ebene. Grenzen: ein Modul sieht in seiner Ebene nicht, was vorher gezeichnet wurde (Mischen mit dem Untergrund – z. B.
// halbtransparente Kanten – geht gegen Schwarz, „overlay“-Ebenen, die den Untergrund lesen, sehen ihn nicht).
//
// ---------------------------------------------------------------------------------------------------------------------
// API für Module mit eigenem GPU-Weg (Paket E2: tmap) – statt der CPU-Ebene:
//
//   static int l_render(lua_State *L) {
//       if (g2d_take_native()) {                 // true: GPU-2D zeichnet; die CPU-Ebene des Wrappers ist verworfen
//           g2d_texref t;
//           if (g2d_image_ref(atlas_img, true, &t)) {
//               float xy[8] = {x0, y0, x1, y0, x1, y1, x0, y1};          // Ecken: links oben, rechts oben, rechts unten, links unten
//               float uv[8] = {u0, v0, u1, v0, u1, v1, u0, v1};          // in Bildpixeln des dg_image (nicht 0..1)
//               g2d_paint p = G2D_PAINT_DEFAULT;                        // Farbe/Deckkraft/Tönung/Blend
//               g2d_quad(&t, xy, uv, &p);                               // beliebiges Viereck (z. B. Kachelspalte mit Neigung)
//           }
//           g2d_sprite(img, sx, sy, &(g2d_sprite_opt){...});            // gedrehtes/skaliertes Sprite um einen Anker
//           return …;
//       }
//       … bisheriger CPU-Weg …
//   }
//
// - Koordinaten in Bildpixeln (DG_W×DG_H, y nach unten, Gleitkomma = Subpixel). uv in Pixeln des Bildes.
// - g2d_image_ref lädt das Bild beim ersten Gebrauch hoch (kleine Bilder in einen Atlas) und gilt bis zum Bildende.
//   Ändert ein Modul die Pixel eines dg_image später, muss es g2d_image_dirty(img) rufen; wer px selbst freigibt (nicht über
//   gfx_free_image), ruft vorher g2d_image_forget(img->px).
// - Lineare Filterung liest an Kanten eines Teilrechtecks die Nachbarpixel mit: Kachelatlanten brauchen 1–2 px Rand (oder
//   uv ein halbes Texel nach innen). Lineare Bilder über 252 px liegen in eigenen Texturen mit Mipmaps (trilinear).
// - g2d_clip(x, y, w, h): Ausschnitt (Scissor) für Teilbereiche, z. B. tmap.render mit y0/h.
// - g2d_layer_begin/g2d_layer_end: eigene CPU-Ebene um einen beliebigen Codeabschnitt (wie der Wrapper).
#pragma once
#include <stdbool.h>
#include <stdint.h>

#include "dg_gfx.h"

#define G2D_LAYER_CLEAR 0xFF000000u  // leerer Pixel einer CPU-Ebene (oberes Byte = 255 − Deckkraft)

// true: gfx_* zeichnen über die GPU (Aufzeichnung). false: wie bisher in dg_fb (auch innerhalb einer CPU-Ebene).
extern bool g2d_rec;

// --- Spiel / Zustand -------------------------------------------------------------------------------------------------
void g2d_game_open(bool want);   // vor main.lua: game.json render.gpu2d (DG_G2D=0/1 übersteuert)
void g2d_game_close(void);       // Spielende: Befehle, Texturen, Ebenen verwerfen
bool g2d_enable(bool on);        // gfx.gpu2d(on) -> aktiv?
bool g2d_enabled(void);          // aktiv (GPU da, Spiel will es, Bild DG_W×DG_H)
void g2d_screen_changed(void);   // gfx_set_screen: Bildgröße neu prüfen
struct lua_State;
void g2d_lua_wrap(struct lua_State *L);  // Modulfunktionen, die direkt in dg_fb schreiben, in CPU-Ebenen einpacken

// --- main.c ----------------------------------------------------------------------------------------------------------
void g2d_render(void);           // Befehle auf der GPU abspielen (ins FBO), danach ist die Liste leer
unsigned g2d_texture(void);      // GL-Textur des Bildes (RGBA, DG_W×DG_H, Zeile 0 = oben)
bool g2d_grab(uint32_t *out);    // Bild samt gfx.lights als XRGB DG_W×DG_H zurücklesen (nur Testbilder!)
void g2d_frame_end(void);        // nach dem Anzeigen: aufgeschobene Löschungen, Atlas-Neustart, Zähler
void g2d_stats(char *buf, int n);// Mittelwerte je Bild seit dem letzten Aufruf („g2d draws=… …“), leer wenn aus
void g2d_shutdown(void);

// --- Aufzeichnung (dg_gfx.c, dg_post.c; Koordinaten in Bildpixeln) ---------------------------------------------------------
void g2d_clear(uint32_t rgb);
void g2d_rect(float x, float y, float w, float h, uint32_t rgb, int alpha, dg_blend mode);
// Bild 1:1 bzw. ganzzahlig skaliert (gfx_blit/gfx_blit_scaled): linke obere Ecke (x, y)
void g2d_blit(const dg_image *img, float x, float y, int scale, bool flip, int alpha, dg_blend mode);
void g2d_blit_ex(const dg_image *img, int x, int y, const dg_blit_opt *o);   // gfx_blit_ex (mit rot, fx/fy)
void g2d_glow(int cx, int cy, int r, uint32_t rgb, int alpha);               // wie gfx_glow (additiv)
void g2d_disc(float cx, float cy, float r, uint32_t rgb, int alpha, dg_blend mode);   // gefüllter Kreis, weicher Rand
void g2d_ring(float cx, float cy, float r, float w, uint32_t rgb, int alpha, dg_blend mode);
void g2d_line(float x0, float y0, float x1, float y1, float k, uint32_t rgb, int alpha, dg_blend mode);
void g2d_poly(const int *xy, int n, uint32_t rgb, int alpha, dg_blend mode);
void g2d_orb(int cx, int cy, int r, uint32_t rgb, uint32_t rim, int bright);
// Glyphe der weichen Schrift (gfx_blit_sub, E3): Atlas roh hochgeladen, Deckung im Shader (Rot bzw. Distanzfeld)
void g2d_sub(const dg_image *img, int sx, int sy, int sw, int sh, float dx, float dy, float dw, float dh, const dg_sub_opt *o);
// Post (dg_post.c): Bereich y0..y0+h über die ganze Breite
void g2d_vignette(int y0, int h, float cx, float cy, int vig, uint32_t col);  // vig 0..256
void g2d_tint(int y0, int h, uint32_t mul, uint32_t add);
void g2d_fx_mosaic(int y0, int h, int n);
void g2d_fx_haze(int y0, int h, float amp, float freq, float phase);
void g2d_fx_shock(int y0, int h, float cx, float cy, float R, float w, float amp);
void g2d_fx_ca(int y0, int h, int px);
void g2d_fx_xform(int y0, int h, float cx, float cy, float ang, float z, float dx, float dy);
void g2d_fx_dark(int y0, int h, int dark, uint32_t col, float soft, int n, const float *lx, const float *ly, const float *lr);
void g2d_fx_blur(int y0, int h, int L, bool vert);
extern int g2d_blur_taps;   // Bewegungsunschärfe: höchstens so viele bilineare Zugriffe je Pixel (Geräteprofil [render] g2dblur, 0 = aus)   // Box-Unschärfe der Länge L (Bildpixel)
void g2d_unsupported(const char *what);   // einmal ins Log, dann still übergehen

// --- Bilder ----------------------------------------------------------------------------------------------------------
void g2d_image_forget(const uint32_t *px);  // gfx_free_image: Textur verwerfen (Löschen nach dem Bild)
void g2d_image_dirty(const dg_image *img);  // Pixel geändert: beim nächsten Zeichnen neu hochladen

// --- Module mit eigenem GPU-Weg (siehe oben) -------------------------------------------------------------------------------
typedef struct { unsigned tex; float u0, v0, su, sv; bool linear, opaque; } g2d_texref;   // Bildpixel (u, v) -> Textur u0 + u·su; opaque: Bild ganz deckend
typedef struct {
    uint32_t color;   // 0xRRGGBB, multipliziert (0xFFFFFF = unverändert)
    int alpha;        // 0..255
    uint32_t tint;    // Tönungsfarbe
    int tintamt;      // 0..256 (256 = Silhouette)
    dg_blend mode;
} g2d_paint;
#define G2D_PAINT_DEFAULT ((g2d_paint){0xFFFFFF, 255, 0, 0, DG_BLEND_ALPHA})
typedef struct {
    float ax, ay;     // Anker im Bild (Bildpixel), liegt auf (x, y)
    float sx, sy;     // Maßstab (Bildschirmpixel je Bildpixel)
    float rot;        // Drehung um den Anker (Radiant, im Uhrzeigersinn)
    bool flip;        // waagerecht gespiegelt (Anker mitgespiegelt)
    bool linear;      // bilinear
    g2d_paint paint;
} g2d_sprite_opt;
bool g2d_take_native(void);       // im Wrapper: CPU-Ebene verwerfen, Modul zeichnet selbst über g2d_*; false = GPU-2D aus
bool g2d_image_ref(const dg_image *img, bool linear, g2d_texref *out);
// Vorladen (gfx.preload): Textur jetzt hochladen und beim nächsten Abspielen einmal benutzen, damit ein späterer erster
// Gebrauch mitten im Spiel nicht hängt (Panfrost bereitet große Texturen erst beim ersten Zeichnen vor)
void g2d_warm(const dg_image *img, bool linear);
// Mit Flags: G2D_TEX_LINEAR (bilinear; große Bilder als eigene Textur mit Mipmaps), G2D_TEX_REPEAT (eigene Textur, GL_REPEAT,
// bilinear + Mipmaps; uv über die Bildgröße hinaus wiederholt das Bild – z. B. waagerecht laufende Hintergründe)
#define G2D_TEX_LINEAR 1u
#define G2D_TEX_REPEAT 2u
bool g2d_image_ref_ex(const dg_image *img, unsigned flags, g2d_texref *out);
// Ausschnitt (Bildpixel, y nach unten) für alle folgenden Befehle; g2d_clip(0, 0, 0, 0) hebt ihn auf (am Bildende ohnehin)
void g2d_clip(int x, int y, int w, int h);
void g2d_quad(const g2d_texref *t, const float xy[8], const float uv[8], const g2d_paint *p);
void g2d_sprite(const dg_image *img, float x, float y, const g2d_sprite_opt *o);
// Weitere Formen für Module (m7): weiche Ellipse, senkrechter Verlauf, perspektivischer Boden mit eigener Textur
void g2d_ellipse(float cx, float cy, float rx, float ry, uint32_t rgb, int alpha, dg_blend mode);
void g2d_vgrad(float x0, float y0, float x1, float y1, uint32_t rgb, int a0, int a1);
void g2d_floor(unsigned tex, const float xy[8], const float st[8], const float q[4], float fogoff, uint32_t fogcol, bool outside,
               uint32_t outcol);
void g2d_delete_texture_later(unsigned tex);
// Mipmap-Stufen 1.. der gebundenen GL-Textur aus Stufe 0 (RGBA-Bytes w×h, werden überschrieben) auf der CPU berechnen und
// hochladen – glGenerateMipmap braucht auf Panfrost für große Bilder über eine Sekunde
void g2d_tex_mips(int w, int h, uint8_t *rgba);   // eigene GL-Textur eines Moduls erst nach dem Abspielen dieses Bildes löschen
void g2d_layer_begin(void);
// Eigener GPU-Pass eines Moduls (28.10.2026, 3D-Welt dg_t3d.c): fn(ctx) läuft beim Abspielen genau an dieser Stelle der
// Befehlsfolge, mit dem Bild-FBO gebunden (DG_W×DG_H, Zeile 0 = oben, d. h. NDC-y nach unten). Das Modul setzt seinen
// GL-Zustand selbst (Programm, VAO, Blend, Tiefe); g2d stellt danach seinen eigenen wieder her. ctx muss bis zum Abspielen
// gültig bleiben (höchstens 16 Pässe je Bild). g2d_pass_depth (nur im Pass): gemeinsamer 24-Bit-Tiefenpuffer am Bild-FBO
// (wird nach dem Bild verworfen, nie zurückgeschrieben); false = keiner möglich.
typedef void (*g2d_pass_fn)(void *ctx);
void g2d_pass(g2d_pass_fn fn, void *ctx);
bool g2d_pass_depth(void);
// Ein Modul meldet, welchen Bereich (Bildpixel, x1/y1 exklusiv) es in der laufenden CPU-Ebene beschrieben hat; dann wird beim
// Einreihen nur dort gesucht (sonst das ganze Bild, ~1 ms auf dem A53). Ohne laufende Ebene wirkungslos. Wer meldet, muss
// ALLES melden, was er in diesem Aufruf zeichnet (auch leer: g2d_layer_touch(0, 0, 0, 0)).
void g2d_layer_touch(int x0, int y0, int x1, int y1);
void g2d_layer_end(void);
