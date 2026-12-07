// dgcore – Höhen-Zellen-Raycaster („ray“): Gitterwelt wie Wolfenstein, Architektur wie Build/Quake.
//
// Jede Zelle ist eine senkrechte Säule aus festen Abschnitten (Festkörpern) und Lufträumen dazwischen:
//   Boden      [−∞, Bodenhöhe]   – mit Rampe (Gefälle in eine Richtung) auch schräg
//   Platte     [unten, oben]     – Brücke, Balkon, Laufsteg, Dach, Sturz (Raum über Raum)
//   Decke      [Deckenhöhe, Dach] – fehlt bei Himmelszellen (Deckentextur 0)
//   Wandzelle  [−∞, Oberkante]   – Oberkante = eigene Deckenhöhe oder das Dach der Ansicht
// Daraus entstehen Treppen, Gruben, Podeste, Fenster (Boden hoch + Decke runter), Galerien, Brücken über Schluchten,
// Höfe mit Himmel, Türme, die man von oben sieht. Türen bleiben Blätter in der Zellmitte (seitlich/hochfahrend).
//
// Bild: pro Bildspalte ein Strahl durch das Gitter, von vorn nach hinten. Jede Zelle zeichnet nur in die Zeilen, die
// noch offen sind (bis zu 8 offene Abschnitte pro Spalte), und schließt die getroffenen. Gezeichnet wird spaltenweise in
// einen Spaltenpuffer (zusammenhängend im Speicher), danach in Kacheln ins Bild umgeordnet; beide Kerne teilen sich die
// Spalten. Jedes Pixel bekommt eine Tiefe (16 Bit), gegen die Billboards und g3d-Modelle pixelgenau verdeckt werden.
// Hoch/Runter-Blick per Y-Scherung (wie Build), Distanznebel, Licht pro Zelle, Mip-Stufen mit Bayer-Übergang.
#pragma once
#include <stddef.h>

#include "dg_gfx.h"

#define RAY_MAX_TEX 256      // Textur-IDs 1..255 (0 = leer / Himmel)
#define RAY_MAX_MAP 256      // max. Kartenbreite/-höhe in Zellen
#define RAY_MAX_SPRITES 512  // Sprites pro Bild
#define RAY_MAX_LIGHTS 64    // dynamische Punktlichter pro Bild

// Byte-Ebenen (Leveldateien, ray.map, ray.set/get). Höhen-Bytes vorzeichenbehaftet in 1/16: z = (int8) b / 16
// (−8 … +7,94; 0 = Höhe 0, eine fehlende/leere Ebene ist also immer „alles flach“).
//   fh    Bodenhöhe                                   ch    Deckenhöhe bzw. Oberkante einer Wandzelle (0 = Standard)
//   side  Textur der Stufen-/Sturzflächen (0 = Boden- bzw. Deckentextur)
//   slablo/slabhi  Platte (aktiv, wenn slabhi > slablo)  slabtex  Textur der Platte (0 = Bodentextur)
//   ramp  Rampe: Bit 0–2 Richtung (1 steigt nach +x, 2 nach −x, 3 nach +y, 4 nach −y), Bit 3–7 Anstieg in 1/16
//   liquid/liquidtex  Flüssigkeit (Schleim, Sahnesee): Oberfläche auf Höhe liquid, Textur liquidtex (0 = keine) – deckend,
//                     wabernd verzerrt und leuchtend wie Wasser/Lava im Software-Quake; für Kollision kein Festkörper
typedef enum {
    RAY_WALL, RAY_FLOOR, RAY_CEIL, RAY_LIGHT,
    RAY_FH, RAY_CH, RAY_SIDE, RAY_SLO, RAY_SHI, RAY_STEX, RAY_RAMP, RAY_LIQ, RAY_LTEX,
    RAY_LAYERS
} ray_layer;
typedef enum { RAY_DOOR_NONE = 0, RAY_DOOR_SIDE = 1, RAY_DOOR_UP = 2 } ray_door_mode;
// Höhen als Kommazahl (ray.z): Lifte, Fallen, Brücken fahren stufenlos
typedef enum { RAY_Z_FLOOR, RAY_Z_CEIL, RAY_Z_SLO, RAY_Z_SHI, RAY_Z_RISE, RAY_Z_LIQ } ray_zkind;

static inline float ray_z_of_byte(int b) { return (float)(int8_t)(uint8_t)b * (1.0f / 16.0f); }
static inline int ray_byte_of_z(float z) {
    float b = z * 16.0f;
    int i = (int)(b < 0 ? b - 0.5f : b + 0.5f);
    i = i < -128 ? -128 : i > 127 ? 127 : i;
    return (uint8_t)(int8_t)i;
}

typedef struct {
    float x, y;            // Kamera in Zellen (Zelle (i,j) = [i,i+1)×[j,j+1))
    float ang;             // Blickrichtung (Radiant, 0 = +x, positiv = nach rechts drehen)
    float pitch;           // Y-Scherung in Pixeln (+ = nach oben schauen)
    float fov;             // horizontales Sichtfeld (Radiant)
    float eye;             // Augenhöhe in Welt-z (Boden der Standardzellen = 0)
    float wallh;           // Standard-Deckenhöhe (Zellen mit ch = 0)
    float roof;            // Dach: Oberkante der Wände/Decken ohne eigene Angabe (0 = wallh)
    uint32_t fog;          // Nebelfarbe 0xRRGGBB
    float fogstart, fogdist;  // linearer Nebel von fogstart bis fogdist (ganz Nebel, Strahl endet dort)
    int y0, h;             // Zielbereich im Framebuffer (volle Breite)
    const dg_image *sky;   // Panorama für den Himmel (NULL = Nebelfarbe)
    float skyrep;          // Wiederholungen des Himmels pro 360°
    int skyoff;            // Unterkante des Himmels relativ zum Horizont (Pixel, + = tiefer)
    int skyscale;          // 0 = alte Winkel-Abbildung; N >= 1 = quadratische N×N-Texel (dg_skypano.h, skyrep <= 0 = auto)
    float skyfov;          // Grund-FOV für skyrep="auto" (0 = fov)
    bool dynsky;           // dynamischer Himmel (dg_sky.c) statt Panorama: echte Perspektive durchs Deckenloch
    bool fogsky;           // Nebelfarbe = Horizontfarbe des Himmels (über das Sichtfeld gemittelt)
    bool landsky;          // Wände, Boden, Sprites mit dem Tageslicht des Himmels tönen (Abendrot, Nacht)
    float cloud_h, cloud_texel;  // Wolkenbasis (Welteinheiten über dem Boden), Zellen pro Wolkentexel
    int bands;             // Licht in Stufen mit Bayer-Raster (Quake-Look): 0 = stufenlos, sonst Stufen je voller Helligkeit
    float time;            // Sekunden (Wabern der Flüssigkeiten)
} ray_view;

typedef struct {
    const dg_image *img;
    float x, y, z;         // Welt; z = Höhe der Unterkante (Welt-z)
    float scale;           // 64 Texel = 1 Welteinheit, mal scale
    int alpha;             // 0..255
    int light;             // -1 = Licht am Ort, sonst 0..255
    bool flip, add, bright;  // spiegeln, additiv (Leuchten), ohne Nebel/Licht
} ray_sprite;

// Treffer von ray_trace / ray_pick
typedef struct {
    int cx, cy;            // Zelle
    int what;              // 0 senkrechte Fläche, 1 Oberseite (begehbar), 2 Unterseite
    int part;              // 0 Boden, 1 Platte, 2 Decke, 3 Wandzelle, 4 Türblatt, 5 Flüssigkeit (nur Pick)
    int side;              // senkrechte Flächen: 0 Westseite (x = cx), 1 Ost (x = cx+1), 2 Nord (y = cy), 3 Süd; sonst -1
    float t;               // Strahlparameter (Punkt = o + t·d) bzw. Tiefe (Pick)
    float x, y, z;         // Weltpunkt
    float u, v;            // Texturkoordinaten 0..1 (Boden/Decke: Lage in der Zelle)
    float nx, ny, nz;      // Flächennormale
} ray_hit3;

bool ray_map(int w, int h);                          // Karte anlegen (Ebenen 0, Licht 255, Boden z = 0)
int ray_map_w(void);
void ray_defaults(float wallh, float roof);           // Standard-Deckenhöhe/Dach (sonst aus dem letzten ray_render)
int ray_map_h(void);
void ray_fill_layer(ray_layer l, const uint8_t *data, size_t n);  // n Bytes zeilenweise
void ray_set(int x, int y, ray_layer l, int v);
int ray_get(int x, int y, ray_layer l);
void ray_set_z(int x, int y, ray_zkind k, float z);  // Höhe stufenlos; Decke/Platte: NAN = Standard bzw. keine
float ray_get_z(int x, int y, ray_zkind k);          // NAN = Standard/keine
void ray_door(int x, int y, float open, ray_door_mode mode);  // Zelle als Tür (Wandtextur = Türblatt)
float ray_door_open(int x, int y);                  // -1, wenn keine Tür
void ray_set_texture(int id, const dg_image *img);   // kopiert (auf 2er-Potenz gebracht)
bool ray_solid(float x, float y);                    // Wandzelle oder geschlossene Tür (2D, wie früher)
// Sichtstrahl ab (x,y) in Richtung ang: Entfernung bis zur ersten Wand (max. maxd), Zelle, Wand-ID (2D, wie früher).
float ray_cast(float x, float y, float ang, float maxd, int *cx, int *cy, int *id);

// --- Höhen, Kollision, 3D-Strahl ----------------------------------------------------------------------------------
float ray_floor_at(float x, float y);                // Höhe der Bodenoberfläche (mit Rampe) am Punkt
// Luftraum am Punkt, in dem die Füße auf Höhe z stehen (mit step Stufenhöhe darüber): Boden lo, Decke hi.
// false = Wand/geschlossene Tür/außerhalb.
bool ray_gap(float x, float y, float z, float step, float *lo, float *hi);
int ray_gaps(float x, float y, float *lo, float *hi);  // alle Lufträume am Punkt (bis 4, aufsteigend); 0 = Wand
// Figur (Radius r, Höhe h, Füße z) um (dx, dy) bewegen, achsenweise gleitend, Stufen bis step hinauf.
// Liefert die Bits 1 (x blockiert), 2 (y blockiert); ground/ceil = Boden/Decke unter/über der neuen Stelle.
int ray_move(float *x, float *y, float z, float dx, float dy, float r, float h, float step, float *ground, float *ceil);
// Strahl o + t·d (t in [0, maxt]) gegen Wände, Böden, Platten, Decken, Türen: true + Treffer, false = frei.
bool ray_trace(float ox, float oy, float oz, float dx, float dy, float dz, float maxt, ray_hit3 *hit);
#define RAY_TRACE_NOCEIL 1   // Decken überspringen (Editor-Übersicht: von oben durchs offene Dach bauen)
bool ray_trace_ex(float ox, float oy, float oz, float dx, float dy, float dz, float maxt, int flags, ray_hit3 *hit);

// --- Licht -------------------------------------------------------------------------------------------------------
// Dynamisches Punktlicht für das nächste Bild (Mündungsfeuer, Explosion, leuchtende Teile): Farbe 0xRRGGBB, Radius,
// Stärke (1 = Farbe voll am Mittelpunkt). Wird nach ray_render verworfen.
void ray_light_add(float x, float y, float z, float radius, uint32_t color, float strength);
// Statisches Licht (baut die Lichtkarte mit Schatten, bis ray_light_clear/ray_map): wie oben, dauerhaft
void ray_light_static(float x, float y, float z, float radius, uint32_t color, float strength);
void ray_light_clear(void);
void ray_light_bake(int ao);                         // Lichtkarte neu (nach Kartenänderungen); ao 0..255 Eckschatten
uint32_t ray_light_at(float x, float y, float z);    // Lichtfarbe am Punkt (0x00RRGGBB, 128 = neutral)

void ray_sprite_add(const ray_sprite *s);
double ray_render(const ray_view *v);                // zeichnet Welt + Sprites, liefert Millisekunden
void ray_flush(void);                                // nur die Sprite-Warteschlange zeichnen
// Weltpunkt -> Bildschirm (mit der Kamera des letzten ray_render). false = hinter der Kamera.
bool ray_project(float x, float y, float z, float *sx, float *sy, float *scale, float *depth);
void ray_reset(void);                                // alles freigeben (beim Spielwechsel)
// Editor (dg_edit.c): Bildpunkt -> sichtbare Fläche (Kamera des letzten ray_render), genau wie gezeichnet. false = nichts.
bool ray_pick3(float sx, float sy, ray_hit3 *hit);
// alte Form: what 0 Wand (jede senkrechte Fläche, auch Türblatt), 1 Boden (Oberseite), 2 Decke (Unterseite)
bool ray_pick(float sx, float sy, int *cx, int *cy, int *what, int *side, float *u, float *v);
