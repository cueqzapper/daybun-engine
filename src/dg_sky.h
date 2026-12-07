// dgcore – dynamischer Himmel: Atmosphäre (gemaltes Pastell-Modell in OKLab), „volumetrische“ Wolken als
// 2,5D-Höhenfeld mit vorberechnetem Licht, Sonne/Mond/Sterne/Blitze, Tageszeit, Wetter.
// Entwurf: docs/research/SKY-VOLUMETRIC-CLOUDS.md.
//
// Ein Pixel-Kern für alle Renderer:
//   * vox (Voxel Space) spaltenweise:  sky_begin(cam) … sky_col(i, ya, yb) für den Rest jeder Spalte
//   * ray (Raycaster): Deckenzellen mit ID 0 werden mit SKY_MARK markiert, sky_fill_marked füllt sie spaltenweise
//   * sky.draw (Lua) für beliebige Bildbereiche (Mode 7, Straße, Menüs, 2D-Parallaxe)
// Die Kamera ist immer die Scherprojektion der Renderer: Bildzeile ⇔ tan(Elevation) linear, Horizont hz.
// Lua-API (sky.*) und Einbindung in vox.render/ray.render: siehe engine/README.md.
#pragma once
#include <stdbool.h>
#include <stdint.h>

#include "dg.h"

#define SKY_MAXW ((DG_W * 13 + 9) / 10)   // Spalten: vox rendert beim Rollen in einen breiteren Zwischenpuffer
#define SKY_MAXH ((DG_W * 13 + 9) / 10)   // Zeilen (dito; 416 bei 320×240, HD 832)

typedef struct {
    uint32_t *fb;          // Ziel (0x00RRGGBB)
    int stride;            // Pixel pro Zeile
    int x0, w;             // Spalten [x0, x0+w) im Ziel (w ≤ SKY_MAXW)
    int y0, y1;            // Zeilen [y0, y1)
    float cx;              // optische Achse: Spalte relativ zu x0 (meist w/2)
    float focal;           // Pixel (Brennweite der Scherprojektion)
    float hz;              // Horizontzeile (absolut im Ziel)
    const float *hzc;      // optional: Horizont pro Spalte (Roll-Scherung), sonst NULL
    float x, y, z, ang;    // Kamera in Welteinheiten des Renderers, Blickrichtung (0 = +x, + = rechts drehen)
    float cloud_h;         // Wolkenbasis (Welt-z)
    float texel;           // Welteinheiten pro Wolkentexel
    bool clouds;           // false = nur Atmosphäre, Sonne, Mond, Sterne
    bool defer;            // amortisierte Arbeit nicht in sky_begin, sondern später per sky_work()
} sky_cam;

// Zustand
bool sky_used(void);                         // ein Spiel hat sky.* oder "@sky" benutzt
void sky_sync(uint64_t tick);                // Spieltakt nachziehen (deterministisch, idempotent pro Tick)

// Bild
void sky_begin(const sky_cam *c);            // Tabellen pro Bild, amortisierte Arbeit (LUT, Wolkenkarte), Sterne
void sky_col(int i, int ya, int yb);         // Spalte i (relativ zu x0), Zeilen [ya, yb)
// Spalten [i0, i1) mit Zeilenbereichen top[i]..bot[i]; slot 0/1: je Kern ein eigener Wolkenpuffer, damit zwei
// Hälften gleichzeitig laufen können (dg_par_run)
void sky_cols(int i0, int i1, const int16_t *top, const int16_t *bot, int slot);
#define SKY_MARK 0xFF000000u                 // Raycaster: Himmelspixel so markieren, dann sky_fill_marked
// markierte Pixel in den Zeilen [y0, ylim) füllen (zwei Kerne); lim (optional): pro Spalte die erste Zeile, ab der
// sicher kein Himmel mehr kommt (Raycaster: Oberkante der Wand)
void sky_fill_marked(int ylim, const int16_t *lim);
void sky_end(void);                          // Linsenreflex (über allem, was bis dahin gezeichnet ist)
void sky_work(void);                         // amortisierte Arbeit (LUT, Wolkenkarte), bei cam.defer: nach den Kernen

// Für die Renderer
const uint32_t *sky_fog_cols(void);          // Horizontfarbe pro Spalte (nach sky_begin, w Werte)
uint32_t sky_fog_avg(void);                  // gemittelt über das Bild (Raycaster-Nebel)
uint32_t sky_fog_dir(float az);              // Horizontfarbe in Richtung az
void sky_light(float *lx, float *ly, float *lz, int *ambient, uint32_t *tint);  // Licht für Modelle + Geländetönung
// Wolkenschatten auf dem Boden: Tabelle der Tönung (16 Stufen, je 0x00RRGGBB-Faktoren 0..255 als r,g,b),
// Wolkenkarte (Mip-Stufe 1, 128×128 Deckkraft) und Abbildung Welt -> Texel relativ zur Kamera aus sky_begin:
// tx = (x − cam.x)·k + ox + (zref − z)·sx, ty = (y − cam.y)·k + oy + (zref − z)·sy (dann & 127).
typedef struct {
    const uint8_t *alpha;  // 128×128
    float k, ox, oy;
    float sx, sy;          // Versatz entlang der Sonne pro Höhenunterschied
    float zref;
    uint16_t mul[16][3];   // Faktoren (256 = unverändert) je Deckkraftstufe (alpha >> 4)
    // billige Form (ein Faktor + additive Farbe, wie sky_ray_light): Texel·lk·sk[a]/65536 + la + sadd[a]
    uint16_t sk[16];       // Abdunklung je Deckkraftstufe (256 = Sonne)
    uint32_t sadd[16];     // Schattenfarbe (lila) als kleiner Zusatz, passt in den freien Bereich
    int lk;
    uint32_t la;
} sky_shadow_info;
bool sky_shadow_setup(float strength, bool tint, sky_shadow_info *s);  // tint: Tageslicht mit einrechnen; false = aus
int sky_shadow_at(float x, float y, float z);                // 0..256 Durchlass (256 = kein Schatten)
// Tageslicht für Renderer ohne Tönung pro Kanal (Raycaster): out = Texel·lk/256 + la. lk = dunkelster Kanal der
// Tönung, la = Rest als Umgebungsfarbe (für einen mittleren Texel ≈ Tönung pro Kanal, nie Überlauf)
void sky_ray_light(int *lk, uint32_t *la);

// GPU-Wolken (dg_vox_gpu.h): on = die CPU zeichnet keine Wolken mehr (Atmosphäre, Sonne, Mond, Sterne bleiben; Wolkenkarte, Licht
// und Wolkenschatten laufen weiter). sky_gpu_cloud_info liefert nach sky_begin alles, was der Shader braucht.
typedef struct {
    const uint32_t *cm;        // 256² Wolkenkarte: Deckkraft | Licht oben << 8 | Licht unten << 16 | Säulenhöhe << 24
    float qx, qy;              // Kamera in Wolkentexeln (Wind schon abgezogen, + 65536)
    float texel, base, thick;  // Welteinheiten je Texel, Wolkenbasis (Welt-z), Schichtdicke (Welt)
    float znear, zfar, camz;   // Ausblenden ferner Wolken (Kartenperiode), Kamerahöhe (unter der Basis gehalten)
    const uint32_t *amb;       // 256 Umgebungsfarben, Basis -> Oberkante
    const uint32_t *ls;        // je Bildspalte 2 Werte (flach, steil): Wolkenlicht RGB, Silberrand im oberen Byte
    int bands;                 // Lichtstufen (0 = stufenlos)
    bool hard;                 // Pixelkante
    uint32_t flash;            // Blitz (additiv), 0 = keiner
} sky_gpu_cl;
void sky_gpu_clouds(bool on);
bool sky_gpu_cloud_info(sky_gpu_cl *o);

double sky_ms(void);                          // Rechenzeit des Himmels im letzten Bild (Profiling)
