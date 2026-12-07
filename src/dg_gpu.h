// dgcore – GPU-Pfad (OpenGL ES 3.0, z. B. Mali-G31 mit Panfrost unter ROCKNIX auf dem RG35XX Pro).
//
// Wer ihn nutzt: die Plattformschicht (main.c) legt einen GLES-3-Kontext an, wenn das Geräteprofil es will
// ([render] gpu = 1, Umgebung DG_GPU=0/1 übersteuert) und meldet ihn mit dg_gpu_init an. Dann
//   * zeigt dg_gpu_present das fertige Bild an (Textur + skaliertes Rechteck, ersetzt den SDL-Renderer) und
//   * rendert vox.render das Gelände auf der GPU (dg_vox_gpu.h), soweit die Karte es zulässt – sonst wie bisher auf der CPU.
// Ohne Kontext (Miyoo, Web, gpu = 0) ist dg_gpu_on() falsch und alles läuft unverändert in Software.
// Docs: docs/engine/GPU-PFAD.md
#pragma once
#include <stdbool.h>
#include <stdint.h>

#include "dg_gl.h"

// getproc: SDL_GL_GetProcAddress; es: Kontext ist GLES (sonst Desktop-GL ≥ 3.3 Core, gleiche Shader mit anderem Kopf)
bool dg_gpu_init(void *(*getproc)(const char *name), bool es);
bool dg_gpu_on(void);
// GPU zeichnet Dunkelheit und Lichter von gfx.lights beim Anzeigen (Licht-Programm gebaut)
bool dg_gpu_lights_on(void);
void dg_gpu_shutdown(void);
// Shader-Kopf passend zum Kontext ("#version 300 es" + precision bzw. "#version 330 core")
const char *dg_gpu_header(void);
// Zusätzliche #defines für die folgenden dg_gpu_program-Aufrufe (nach dem Kopf), z. B. Sparstufe "#define LITE 1\n"
void dg_gpu_defines(const char *defs);
// Programm aus Vertex- und Fragment-Quelltext (ohne Kopf); attribs: NULL-terminierte Namen für Attribut 0, 1, …; 0 = Fehler (im Log)
GLuint dg_gpu_program(const char *name, const char *vs, const char *fs, const char *const *attribs);
// Bild (XRGB8888, w×h) in das Rechteck (x, y, dw, dh) des Fensters (ow×oh, y von oben) zeichnen; smooth = bilinear statt nächster Punkt
void dg_gpu_present(const uint32_t *fb, int w, int h, int ow, int oh, int x, int y, int dw, int dh, bool smooth);
// Wie dg_gpu_present, aber aus einer fertigen Textur (GPU-2D-Weg dg_g2d: Bild liegt schon im FBO, kein Hochladen).
// rgba: Textur ist RGBA (sonst XRGB-Bytes wie dg_fb), fbo: Ziel (0 = Fenster; sonst ein FBO mit ow×oh, y von oben, Testbilder).
// Setzt das Licht (dg_light) NICHT zurück – das macht dg_gpu_lights_done nach dem letzten Zeichnen des Bildes.
void dg_gpu_present_tex(GLuint tex, int w, int h, int ow, int oh, int x, int y, int dw, int dh, bool smooth, bool rgba, GLuint fbo);
void dg_gpu_lights_done(void);
// Licht fürs nächste Bild (gfx.lights, 10.10.2026): Dunkelheit über das ganze Bild (außer clear-Rechtecken) und
// additive weiche Lichtkreise (Abfall wie gfx_glow: (1 - d²/r²)² · a). Koordinaten in Bildpuffer-Pixeln. dg_gpu_present
// wendet es an und setzt es zurück; ohne GPU zeichnet gfx.lights sofort in Software.
#define DG_LIGHTS_MAX 96
#define DG_LIGHT_CLEAR_MAX 8
#define DG_LIGHT_POLY_MAX 32
typedef struct {
    bool set;
    uint32_t dark; int dark_a;
    int n; float l[DG_LIGHTS_MAX][5];             // x, y, r, Farbe (0xRRGGBB), a (0..255)
    int nclear; float clear[DG_LIGHT_CLEAR_MAX][4]; // x, y, w, h
    int npoly; float poly[DG_LIGHT_POLY_MAX][8];   // additive Dreiecke (Lichtstrahlen): x1 y1 x2 y2 x3 y3, Farbe, a
} dg_lighting;
extern dg_lighting dg_light;
// Anisotropie-Erweiterung vorhanden (EXT_texture_filter_anisotropic): größter Wert, sonst 0
float dg_gpu_max_aniso(void);
// Zeitmessung fürs Profil (Log „gpu …“ in den Stats): Millisekunden der letzten Geländepässe
typedef struct { double draw_ms, gpu_ms, read_ms, nodes, sh_ms, ter_ms, cl_ms; } dg_gpu_stats;
extern dg_gpu_stats dg_gpu_st;
