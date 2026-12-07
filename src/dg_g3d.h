// dgcore – g3d: EIN Polygon-Rasterer und EIN Modell-Register für alle Daybun-Renderer (vox, ray, m7, road) und 2D-Spiele.
// Siehe dg_g3d.c (Ablauf, Kosten) und docs/ARCHITEKTUR.md §2.9 „g3d“.
//
// Look: PS1-Stil mit Pixelkunst-Texturen – echte Polygone, Texel nächster Nachbar (nie bilinear), weiter weg vorgemittelte
// Mip-Stufen mit Palettenfarben, Licht pro Fläche in wenigen Stufen (wie vox: Sonne, Himmel/Boden, Rand, Glanz, Punktlichter,
// leuchtende Flächen), 1-Pixel-Tintenumriss an der Silhouette. 16-Bit-Tiefe, nur CPU, Festkomma in der Pixelschleife.
//
// Ein Modell = Punkte (x vorn, y rechts, z oben) + Flächen mit 3 oder 4 Ecken, je Fläche Farbe, Flags und optional
// Texturseite + UV (in Texeln der Seite). Dasselbe Format wie vox.mesh – vox.mesh/vox.model schreiben in dieses Register.
//
// Kamera: Jeder Renderer meldet beim Zeichnen seiner Billboards seine Kamera (g3d_begin) und zeichnet die Modelle,
// die das Spiel mit g3d.draw angemeldet hat, nach Tiefe zwischen seine Billboards (Maleralgorithmus); untereinander und
// gegen die Welt verdecken sie sich über einen 16-Bit-Tiefenpuffer, der aus der Welttiefe des Renderers vorbelegt wird
// (ray: Wandabstand je Spalte, m7: Boden je Zeile, road: Kuppen-Clip je Modell, vox: dessen eigener Z-Puffer).
#pragma once
#include "dg_gfx.h"

#define G3D_MAX_MESH 256
#define G3D_MAX_TEX 64          // Texturseiten 1..63
#define G3D_MAX_VERT 1024
#define G3D_MAX_FACE 2048
#define G3D_FACE_BRIGHT 1       // leuchtet (ohne Licht und Nebel)
#define G3D_FACE_TWOSIDED 2

typedef struct {
    int nv, nf;
    float *v;               // 3 pro Punkt
    int *idx;               // 4 pro Fläche (idx[4*i+3] = -1 bei Dreiecken)
    uint32_t *col;
    uint8_t *flags;
    float *n;               // Normale pro Fläche (nach außen)
    float radius;
    // Texturen (NULL = Modell ohne Texturen)
    uint8_t *tex;           // Texturseite je Fläche (0 = keine)
    float *uv;              // 8 pro Fläche: u, v je Ecke in Texeln der Seite (Stufe 0)
    float *uva;             // UV-Fläche je Fläche (Texel², für die Mip-Wahl)
} g3d_mesh;

// Register (gemeinsam für vox und g3d). uv/tex dürfen NULL sein.
bool g3d_mesh_set(int id, const float *xyz, int nv, const int *idx, const uint32_t *col, const uint8_t *flags, int nf,
                  const uint8_t *tex, const float *uv);
const g3d_mesh *g3d_mesh_get(int id);   // NULL = leer/ungültig
float g3d_mesh_radius(int id);
// Texturseite (Zweierpotenz 4..256 je Seite, sonst auf die nächstkleinere Zweierpotenz beschnitten); NULL = entfernen
bool g3d_texture(int page, const dg_image *img);
// GPU-Weg (dg_t3d.c, 28.10.2026): Texturseite lesen (Stufen lv[0..levels-1], ARGB, w×h halbiert je Stufe; k = Pixeldichte,
// UV der Modelle in Texeln von w/k × h/k) und Änderungszähler für Modelle/Texturseiten
bool g3d_texture_get(int page, int *w, int *h, int *k, int *levels, const uint32_t *const **lv);
unsigned g3d_serial(void);

// Eine Zeichnung eines Modells. Lage in den Weltkoordinaten des Renderers (a, b, c wie dessen sprite-Aufruf:
// vox/ray/m7: x, y, z; road: z (Strecke), x (seitlich, Straßenbreiten), y (Höhe)).
typedef struct {
    int mesh;
    float a, b, c;
    float yaw, pitch, roll, scale;
    float sx, sy, sz;       // Streckung im Modellraum (0 = 1)
    uint32_t tint;
    int tintamt;            // 0..256
    int alpha;              // 0..255 (255 = deckend)
    float shadow;           // Schatten am Boden: Radius relativ zum Modellradius (0 = keiner)
    bool bright;            // ohne Licht und Nebel
    uint8_t look;           // 0 = alter vox.model-Look (stufenloses Licht, bytegleich), 1 = g3d-Look (Lichtstufen)
    int8_t outline;         // -1 = Standard (g3d.light), 0 = aus, 1 = an
} g3d_inst;

// Punktlicht im Kameraraum (vox: Laternen, Schüsse)
typedef struct { float f, r, u, ir2; int cr, cg, cb; } g3d_lamp;

enum { G3D_NONE = 0, G3D_VOX = 1, G3D_RAY = 2, G3D_M7 = 3, G3D_ROAD = 4, G3D_2D = 5, G3D_FREE = 6 };   // FREE: g3d.view (eigene Kamera)

// Kamera eines Renderers. Kameraraum: f vorn (Tiefe), r rechts, u oben.
// Bild: sx = cx + r·focal/f, sy = hz + (sx − cx)·roll − u·focal/f.
typedef struct {
    int kind;
    float cx, hz, focal, roll;
    float cone;                     // halbe Bildbreite / focal (Sichtkegel)
    float near, far;
    // Welt -> Kamera für lineare Renderer: (p − o) · Achsen; ax/ay/az = Bild der Weltachsen X, Y, Z im Kameraraum
    float ox, oy, oz;
    float ax[3], ay[3], az[3];
    float ground;                   // Welt-z des Bodens (Schatten), lineare Renderer
    // nichtlinear (road): Mittelpunkt -> Kameraraum, Boden-u darunter und Clip-Zeile (Zeilen ab clip verdeckt)
    bool (*place)(float a, float b, float c, float *f, float *r, float *u, float *gu, int *clip);
    // Tiefe
    float zk;                       // f -> 16-Bit-Tiefe
    const float *zcol;              // ray: Wandabstand je Bildspalte
    const float *ovd;               // ray: halb offene Hochfahr-Tür je Spalte (Abstand) ...
    const int16_t *ovb;             //      ... und deren Unterkante (darüber verdeckt sie)
    float gh;                       // m7: Augenhöhe über dem Boden (Boden verdeckt alles darunter)
    // Nebel: fog = clamp((f − fogstart)·fogk) · fogmax256
    float fogstart, fogk, fogmax256;
    uint32_t fog;
    const uint32_t *fogc;           // Nebelfarbe je Spalte (NULL = fog)
    int fogcn;
    uint32_t daylight;              // Tageslicht (kanalweise multipliziert, 0xFFFFFF = aus)
    // Licht (lit = false: aus g3d.light)
    bool lit;
    float sunx, suny, sunz;
    int ambient, rim, spec;
    int hs[3], hg[3];               // Umgebungslicht oben/unten je Kanal (0..256)
    const g3d_lamp *lamps;
    int nlamps;
    // Ziel (zb = NULL: g3d-eigener Puffer, aus der Welttiefe vorbelegt)
    uint32_t *fb;
    uint16_t *zb;
    int stride, y0, y1;
} g3d_cam;

// Zeichenbereich (pro Kern ein Ausschnitt): Spalten [x0, x1), Zeilen [y0, y1)
typedef struct {
    uint32_t *fb;
    uint16_t *zb;
    uint16_t *id;           // NULL = keine Silhouetten-Kennung (vox: Umriss macht dessen Nachbearbeitung)
    uint16_t serial;
    int stride, x0, x1, y0, y1;
} g3d_target;

// Ein Modell zeichnen (Mittelpunkt schon im Kameraraum). Für vox (dg_vox.c draw_inst) und intern.
void g3d_draw_at(const g3d_cam *c, const g3d_target *t, const g3d_inst *in, float f0, float r0, float u0);

// --- Anbindung der Renderer ----------------------------------------------------------------------------------------------
// Renderer mit Billboards (ray, m7, road): beim Zeichnen der Billboards (fern -> nah)
//   if (g3d_begin(&cam)) { für jedes Billboard: g3d_until(tiefe); zeichnen; } g3d_end();
// g3d_begin merkt sich die Kamera immer (g3d.project/g3d.flush) und liefert false, wenn nichts angemeldet ist.
bool g3d_begin(const g3d_cam *c);
void g3d_until(float depth);        // alle angemeldeten Modelle zeichnen, deren Mitte weiter weg ist als depth
void g3d_end(void);                 // Rest zeichnen, Warteschlange leeren
// vox übernimmt die Warteschlange in seine eigene Modell-Liste (zwei Kerne, Schatten, Wasser-Spiegelung)
int g3d_take(const g3d_inst **list);
// Weltpunkt -> Bildpunkt mit der Kamera des letzten g3d_begin (g3d.view, ray, m7 …); false = hinter ihr / keine Kamera
bool g3d_project_point(float a, float b, float c, float *sx, float *sy, float *scale, float *depth);
void g3d_set_quality(int q);        // Geräteprofil [render] quality (0 = Miyoo: affin, kleineres Dreiecksbudget)
int g3d_quality(void);
void g3d_end_tick(void);            // Ende eines Spieltakts: Zähler zurück, liegengebliebene Warteschlange verwerfen
void g3d_reset(void);
