// dgcore – Voxel Space (wie Comanche 1992 / Fury³ 1995, Algorithmus nach s-macke/VoxelSpace):
// Höhen- und Farbkarte, pro Bildspalte von vorn nach hinten abgetastet, mit Y-Puffer gegen Überzeichnen.
//
// Erweiterungen für dgcore:
//   * Deckenkarte (zweite Höhen-/Farbkarte, die von oben herabhängt) -> Höhlen und Dungeons.
//     Deckenhöhe 255 = offen (Himmel). Dort, wo Boden und Decke sich treffen, ist massiver Fels.
//   * Tiefenpuffer: Polygon-Modelle (flach schattiert, PS1-Look) und Billboards verdecken sich korrekt
//     mit dem Gelände.
//   * Neigen (Pitch) als Scherung wie bei Build/Comanche. Rollen als echte Drehung: die Welt wird ungerollt
//     in einen etwas größeren Zwischenpuffer gerendert und gedreht in den Framebuffer kopiert (roll = 0 kostet
//     nichts extra). Die alte Scherung (Klippen bleiben senkrecht) gibt es noch als rollmode = 1.
//   * Dynamischer Himmel (dg_sky.c): sky = "@sky" – Wolken, Sonne, Sterne; Nebelfarbe pro Spalte aus dem
//     Himmel, Wolkenschatten auf dem Gelände, Licht der Modelle aus Sonne/Mond.
//   * Mip-Stufen der Karte gegen Flimmern in der Ferne, linearer Nebel.
//   * Nie klotzig: überall bilinear, Farbverläufe zwischen den Tiefenschritten, Detailtextur
//     im Nahbereich, verdeckte Abtastungen per Max-Höhenkarte übersprungen (siehe dg_vox.c).
#pragma once
#include "dg_gfx.h"
#include "dg_g3d.h"

#define VOX_MAX_MESH G3D_MAX_MESH   // gemeinsames Modell-Register (dg_g3d.c)
#define VOX_MAX_INST 768
#define VOX_MAX_SPR 4096   // Laub der Pixel-Bäume (Prop-Teile) braucht viele kleine Sprites

typedef struct {
    float x, y, z;          // Kamera: Kartenkoordinaten (1 = ein Texel), z = Höhe in Welteinheiten
    float ang;              // Blickrichtung (Radiant, 0 = +x, positiv = nach rechts drehen)
    float pitch;            // Horizont-Verschiebung in Pixeln (+ = nach oben schauen)
    float roll;             // Rollwinkel (Radiant, + = rechts runter); bei rollmode 1: Scherung = tan(roll)
    int rollmode;           // 0 = echte Drehung um die Bildmitte, 1 = Scherung (alt, billiger)
    float fov;              // horizontales Sichtfeld (Radiant)
    float dist;             // Sichtweite (Welteinheiten)
    float detail;           // Schrittweite relativ zur Entfernung (kleiner = genauer, langsamer)
    float smooth;           // veraltet (ohne Wirkung): Höhe und Farbe sind jetzt überall bilinear
    float grain;            // Detailtextur im Nahbereich, 0..1 (0 = aus; ~0.2 = feine Körnung)
    uint32_t fog;           // Nebelfarbe
    float fogstart;
    int y0, h;              // Zielbereich im Framebuffer (volle Breite)
    const dg_image *sky;    // Panorama (NULL = Verlauf skytop -> Nebelfarbe)
    float skyrep;           // Wiederholungen pro 360° (quadratischer Modus: ganzzahlig, <= 0 = auto)
    int skyoff;
    uint32_t skytop;
    int skyscale;           // 0 = alte Winkel-Abbildung; N >= 1 = quadratische N×N-Texel (dg_skypano.h)
    float skyfov;           // Grund-FOV für skyrep="auto" (0 = fov)
    float sunx, suny, sunz; // Lichtrichtung für die Modelle (zur Sonne hin)
    int ambient;            // Grundhelligkeit der Modelle 0..256
    bool nowrap;            // Modelle/Sprites nicht über den Kartenrand wiederholen (geschlossene Karten, z. B. Höhlen)
    bool clip;              // nur Editor-Build (DG_EDITOR_VIEW): Gelände außerhalb der Karte nicht wiederholen (dunkler Grund)
    uint32_t skylight;      // Umgebungslicht der Modelle von oben (Himmel); 0 und bounce 0 = neutral weiß
    uint32_t bounce;        // Umgebungslicht von unten (vom Boden zurückgeworfen)
    int rim;                // Randlicht der Modelle 0..256 (streifende Flächen hellen auf)
    int spec;               // Glanzlicht der Modelle 0..256 (0 = aus)
    int ao;                 // weiche Tiefen-Umgebungsverdeckung 0..256 (0 = aus)
    int outline;            // Umriss an Tiefenkanten 0..256 (0 = aus), Farbe ink
    uint32_t ink;
    int saturation;         // Farbsättigung des 3D-Bildes (256 = unverändert, 0 = Standard)
    int contrast;           // S-Kurve 0..256 (0 = aus)
    int vignette;           // Randabdunklung 0..256 (0 = aus)
    int lamp;               // Laterne: Aufhellung nahe der Kamera 0..512 (0 = aus)
    float lamprange;        // deren Reichweite (Welteinheiten)
    uint32_t lampcolor;
    // dynamischer Himmel (sky = "@sky")
    bool dynsky;            // Himmel aus dg_sky statt Panorama/Verlauf
    bool fogsky;            // Nebelfarbe pro Bildspalte = Horizontfarbe des Himmels
    bool sunsky, ambsky;    // Lichtrichtung bzw. Grundhelligkeit der Modelle aus dem Himmel
    bool landsky;           // Gelände und Modelle mit dem Tageslicht tönen (Nacht, Abendrot)
    float cloud_h, cloud_texel;  // Wolkenbasis (Welt-z), Welteinheiten pro Wolkentexel
    float cloudshadow;      // 0..1 Stärke der Wolkenschatten auf dem Gelände
    float wtime;            // Wasser: Zeit in Sekunden für Wellen und Schaum (Lua: Spieltakt / 60)
    float walltex;          // Wandtextur: Stärke 0..1 (0 = aus, Standard); braucht vox_walltex_set (siehe unten)
    float surface;          // Oberflächen-Material überall: Stärke 0..1 (0 = aus); braucht vox_surftex_set (siehe unten)
} vox_view;

typedef struct {
    const dg_image *img;
    float x, y, z;          // Mittelpunkt
    float size;             // Höhe in Welteinheiten
    int alpha;
    bool add, bright, flip;
    uint32_t tint;          // Farbe multiplizieren (0x00RRGGBB, 0 = keine Tönung; nicht bei add)
    bool dither;            // alpha < 255 als Pixel-Raster (Bayer 4×4) statt Mischung: Ein-/Ausblenden im Pixel-Look
} vox_sprite;

typedef struct {
    int mesh;
    float x, y, z, yaw, pitch, roll, scale;
    uint32_t tint;
    int tintamt;            // 0..256
    bool bright;            // ohne Licht und Nebel
    float shadow;           // Schatten auf dem Gelände: Radius relativ zum Modellradius (0 = keiner)
    float sx, sy, sz;       // zusätzliche Streckung im Modellraum (vorn, rechts, oben); 0 = 1 (Stollenrahmen, Türen)
    uint8_t look;           // 0 = vox.model (stufenloses Licht), 1 = über g3d.draw angemeldet (Lichtstufen, g3d-Look)
    uint8_t alpha_inv;      // 255 − Deckkraft (0 = deckend)
} vox_inst;

// Karte: Höhe aus dem Rotkanal (0..255), Farbe RGB. Alle Bilder gleich groß (Zweierpotenzen empfohlen,
// sonst wird nächster Nachbar auf die Zweierpotenz skaliert). ceil/ceilcol dürfen NULL sein.
bool vox_map(const dg_image *height, const dg_image *color, const dg_image *ceil, const dg_image *ceilcol, float hscale);
int vox_map_w(void);
int vox_map_h(void);
// Boden- und Deckenhöhe (bilinear, Welteinheiten); Decke 1e9 = offen
void vox_height(float x, float y, float *floor_z, float *ceil_z);
// Senkrechte Wände für Höhlen (Boden- + Deckenkarte): Stellen mit einer Lücke <= gap (Höhenstufen) werden
// massiver Fels mit glatter, senkrechter Wand; Boden und Decke laufen flach bis an die Wand. Nach vox_map.
// depth > 0: Wandrelief bis zu depth Texel (zwei Wandtiefenkarten, triplanar) -> organische Röhre.
bool vox_walls(float gap, float depth);
// Querschnitt der Gänge (nach vox_walls): von eckig bis zur perfekten Röhre. round 0 = senkrechte Wände und flache
// Böden, 1 = Röhre (der Querschnitt füllt halbe Gangbreite und halbe Ganghöhe ganz aus: Ellipse, bei gleicher Breite
// und Höhe ein Kreis), dazwischen abgerundete Rechtecke. shape = Superellipsen-Exponent der Rundung (2 Kreisbogen,
// 1 Fase/Achteck, 4 Squircle, groß = eckig). roundmax > 0 begrenzt den waagrechten Radius (Texel), damit große Hallen
// keine Kuppeln werden. roundmap (Rotkanal 0..255) skaliert round pro Ort. Wird beim Zeichnen aus dem Distanzfeld
// berechnet, nicht in die 8-Bit-Höhen gebacken: die Rundung bleibt bis an die Kontur glatt.
bool vox_profile(float round, float shape, float roundmax, const dg_image *roundmap);
// Abstand (Texel) zur nächsten Wand in Höhe z (Welteinheiten; z < -1e8: Kontur), negativ im Fels; 1e9 ohne Wände
float vox_wall_dist(float x, float y, float z);
// Farbe um (x, y) im Radius r zu rgb hin mischen (0..256 in der Mitte, weich auslaufend)
void vox_tint(float x, float y, float r, uint32_t rgb, int amount, bool ceil);

// Modell: nv Punkte (x vor, y rechts, z oben), nf Flächen mit je 3 oder 4 Indizes (idx[4*i+3] = -1 bei Dreiecken)
bool vox_mesh(int id, const float *xyz, int nv, const int *idx, const uint32_t *col, const uint8_t *flags, int nf);
#define VOX_FACE_BRIGHT G3D_FACE_BRIGHT     // leuchtet (ohne Licht)
#define VOX_FACE_TWOSIDED G3D_FACE_TWOSIDED
// Texturen und UVs je Fläche: g3d_mesh_set / vox.mesh{…, tex=, uv=} (dg_g3d.h) – dasselbe Register
float vox_mesh_radius(int id);

void vox_model(const vox_inst *m);
void vox_sprite_add(const vox_sprite *s);
// Props (siehe dg_vox.c): Art 1..255 aus dem Rotkanal einer Props-Karte -> Modell. dz: Versatz in Welteinheiten
// (· Größe), jitter: Größenstreuung ±, yaw_free: Drehung zufällig (sonst yaw), far/lod: einfacheres Modell ab lod,
// shadow: Schatten (nur näher als lod), hit: Kollisionsradius relativ zum Modellradius (0 = keine), ceil: an der Decke
// stretch: Rahmen quer im Gang – Drehung aus dem Grünkanal (0..255 = 0..2π), Breite aus dem Blaukanal (Texel · 8),
// Höhe = Decke − Boden am Ort; das Modell ist dafür 1 breit (y −0.5..0.5) und 1 hoch (z 0..1) gebaut
// Teil eines Props: Sprite im Modellraum (x vorn, y rechts, z oben; mit Drehung und Größe des Props), z. B. Laubbüschel
// der Pixel-Bäume (lib/pixeltree.lua). tint: Schattierung des Teils (Höhe/Innen, 0x00RRGGBB), dazu das Tageslicht.
typedef struct {
    const dg_image *img;
    float x, y, z, size;
    uint32_t tint;
    bool flip;
} vox_part;
#define VOX_MAX_PARTS 8192
void vox_parts_clear(void);
int vox_parts_add(const vox_part *p);   // -> Index (−1 = voll)
typedef struct {
    int mesh, far;
    float scale, jitter, dz, yaw, lod, shadow, hit, fade;  // fade: optional radial fade width before prop_dist
    bool yaw_free, ceil, stretch;
    // Sprite-Teile: nah (näher als partlod) parts, sonst fparts (vereinfachte, größere Büschel); Indizes in vox_parts_add
    int part0, nparts, fpart0, nfparts;
    float partlod;
    // stufenlos statt Umschalten: ab partlod fallen die hinteren Teile (Reihenfolge = Wichtigkeit) bis partfar auf den Anteil
    // partmin weg, gerastert ausgeblendet; die übrigen wachsen, damit die Krone gleich voll bleibt (ohne farparts)
    float partfar, partmin;
    // Varianten: steht hier etwas, wählt jeder Standort per Hash eine dieser Arten (z. B. drei gewachsene Bäume je Baumart)
    uint8_t alt[8];
    int nalt;
} vox_prop_kind;
int vox_props(const dg_image *map, const vox_prop_kind *kinds /* [256] */, float dist, int budget);
bool vox_prop_hit(float x, float y, float z, float r, float *hx, float *hy);
// Streu: Dichte aus einem Kanal (0 = R, 1 = G, 2 = B) der Maske, Zellgröße in Texeln, Sichtweite, Sprites
#define VOX_MAX_SCATTER 8
typedef struct {
    const dg_image *mask;
    int channel, density, n_img;   // density: 256 = Maskenwert direkt
    float cell, near, dist, size, sink;
    uint32_t seed;
    const dg_image *img[8];
    uint16_t mats;          // erlaubte Materialien (Bit = ID, 0 = überall), z. B. Blumen nur auf Wiese, Kristalle auf Fels
    float zmin, zmax;       // erlaubte Bodenhöhe (Welt; zmax 0 = ohne Grenze)
} vox_scatter_layer;
void vox_scatter_clear(void);
bool vox_scatter_add(const vox_scatter_layer *s);
// Punktlicht für das nächste vox_render: Mittelpunkt, Radius (Welteinheiten), Farbe, Stärke 0..512
void vox_light_add(float x, float y, float z, float r, uint32_t rgb, int amount);
double vox_render(const vox_view *v);
bool vox_project(float x, float y, float z, float *sx, float *sy, float *scale, float *depth);
void vox_reset(void);
// Editor (dg_edit.c, docs/editor/EDITOR-3D.md). vox_pick: Bildpunkt (Framebuffer-Pixel) -> getroffener Kartenpunkt mit
// der Kamera des letzten vox_render (mx, my in [0, Kartengröße), mz = Welthöhe), what 0 Boden, 1 Decke, 2 Wand;
// false = Himmel/Nebel/außerhalb. Modelle und Sprites zählen nicht (man zielt aufs Gelände).
bool vox_pick(float sx, float sy, float *mx, float *my, float *mz, int *what);
// vox_ray: Sichtstrahl durch den Bildpunkt (letztes vox_render): Punkt = o + t·d, t = Tiefe entlang der Blickrichtung,
// o = Kamera (ohne Umbruch), d = (x, y, z) je Einheit Tiefe – z. B. für Werkzeuge, die auf einer Ebene ziehen.
bool vox_ray(float sx, float sy, float *o, float *d);
// vox_patch: w × h Texel ab (x0, y0) der Stufe 0 überschreiben (mit Umbruch), rgba zeilenweise, A = Höhe, layer 0 Boden,
// 1 Decke. Zieht Klippenglättung (+3 Texel), Mips, Verdeckungskarten, Grenzen und Props-Höhen nur dort nach.
// NULL = ok, sonst Fehlertext (u. a. Karten mit Wänden: neu laden).
const char *vox_patch(int layer, int x0, int y0, int w, int h, const uint8_t *rgba);

// --- Wandtextur (Material; dg_vox.c, Abschnitt „Wandtexturen“; docs/editor/LEVELS-AND-THEMES.md §3.2) ----------------
// Voxel Space zieht an Klippen die Farbe eines Texels über viele Bildzeilen. Mit Wandtexturen tastet jede steile Spanne
// stattdessen eine kleine Kachel des Materials ab (u waagrecht entlang der Wand, v = Welthöhe), getönt mit der Kartenfarbe.
// Material je Texel: Byte-Karte (vox_material_map), 0 = automatisch aus der Farbe (nächste Palettenfarbe). Ohne Karte gilt
// überall automatisch. Gezeichnet wird nur mit vox_view.walltex > 0 – bestehende Spiele bleiben unverändert.
#define VOX_MAT_NONE 0
#define VOX_MAT_GRASS 1
#define VOX_MAT_EARTH 2
#define VOX_MAT_ROCK 3
#define VOX_MAT_SAND 4
#define VOX_MAT_SNOW 5
#define VOX_MAT_ICE 6
#define VOX_MAT_CANDY 7
#define VOX_MAT_WOOD 8
#define VOX_MAT_FLOWERS 9   // Blumenwiese (ohne eigene Kacheln: Gras)
#define VOX_MAT_FIELD 10    // Acker/Karottenfeld (ohne eigene Kacheln: Erde)
#define VOX_MAT_GRAVEL 11   // Kies/Stollenboden (ohne eigene Kacheln: Fels)
#define VOX_MAT_MAX 16      // IDs 1..15
// Kachel für ein Material (Zweierpotenz 8..128, wird auf 64² gebracht; NULL = entfernen). contrast 0..2 (1 = wie gemalt).
bool vox_walltex_set(int id, const dg_image *img, float contrast);
// Texel der Kachel je Welteinheit (Zweierpotenz 1..16, Standard 4) und Lippe/Fuß-Schatten (0..1, Standard 1)
void vox_walltex_opts(int texels_per_unit, float lip, float foot);
// Palette der automatischen Zuordnung: n Farben für Material id (n = 0: Standardpalette)
void vox_walltex_palette(int id, const uint32_t *rgb, int n);
// Materialkarte (Rotkanal = ID 0..15, wird auf die Kartengröße gebracht); NULL = überall automatisch. Nach vox_map.
bool vox_material_map(const dg_image *img);
// --- Oberflächen: Material überall (dg_vox.c, Abschnitt „Oberflächen“; docs/research/TERRAIN-MATERIALS.md) -------------------
// Dieselben Material-IDs bekommen zusätzlich eine Boden-Kachel (von oben, u = x, v = y). Jede Spanne – Wiese, Hang, Wand,
// Höhlenboden und -decke – wird damit Pixel für Pixel aus ihrem Material texturiert: flach die Boden-Kachel, steil die Wand-
// Kachel (vox_walltex_set), dazwischen weltverankert gemischt. Die Kartenfarbe bleibt die Tönung (Licht, Nebel, Palette), die
// Kachel bringt die Struktur. Materialgrenzen verlaufen organisch (weltverankertes Zittern), nicht texelgenau.
// Gezeichnet wird mit vox_view.surface > 0 (Standard in Lua: wie walltex).
bool vox_surftex_set(int id, const dg_image *img, float contrast);   // NULL = entfernen
void vox_surftex_opts(int texels_per_unit);                          // Zweierpotenz 1..16, Standard 4
// Decals (dg_vox.c „Decals“): Pixelbild von oben aufs Gelände projiziert – Mitte (x, y), Breite size (Welteinheiten), Drehung ang
// (Radiant). Scharf bei jeder Nähe, folgt jeder Höhe; gezeichnet mit den Oberflächen (vox_view.surface). Höchstens 64; nach vox_map.
bool vox_decal_add(const dg_image *img, float x, float y, float size, float ang);
void vox_decal_clear(void);
// Filter beider Kachelarten nah: false (Standard) = Pixel-Look (nächster Texel, scharfe Klötzchen wie BUDDELBUN),
// true = weich (bilinear + feinere Oktave). Fern wird immer gemittelt (Rip-Map), sonst flimmerte es.
void vox_surftex_filter(bool smooth);
int vox_material_at(int x, int y);           // aufgelöste ID am Texel der Stufe 0 (automatisch zugeordnet), −1 ohne Karte
void vox_material_set(int x, int y, int id); // ID setzen (0 = automatisch); Wandinfo im Umkreis neu
// Live-Änderung (Editor): vox_patch(3, x0, y0, w, h, rgba) mit R = Material-ID, G/B/A egal

// Optional (Plattformschicht): run(job, a, b) führt job(a) auf einem zweiten Kern und job(b) im
// aufrufenden Thread aus und kehrt zurück, wenn beide fertig sind. Ohne Anmeldung: alles in einem Thread.
typedef void (*vox_job)(void *arg);
void vox_set_parallel(void (*run)(vox_job job, void *worker_arg, void *own_arg));
// Qualitätsstufe des Geräts (Geräteprofil [render] quality): 2 = voller Look (Standard, PC/Web),
// 1 = etwas gröbere Tiefenschritte und Rundungen (vox_profile), 0 = zusätzlich ohne Körnung, AO, Umriss und
// Wolkenschatten, noch gröber (Miyoo). Bilinear abgetastet wird auf jeder Stufe (sonst senkrechte Streifen). Das Spiel muss davon nichts wissen.
void vox_set_quality(int q);
// 3D-Maßstab: 2 = Welt in halber Auflösung, pixelgenau verdoppelt (Geräteprofil [render] voxscale; HUD bleibt voll)
void vox_set_scale(int s);
// Hybrid: Zielzeit je Bild für vox.render in ms (Geräteprofil [render] voxtarget, Standard 9)
void vox_set_target(float ms);
void vox_set_hybrid(bool on);   // [render] voxhybrid: zeilenweise Teilung voll/halb (Standard aus)
void vox_set_gpu_terrain(bool on);   // [render] gputerrain = 0: Gelände immer auf der CPU, GPU nur für die Ausgabe
// GPU-Gelände verfügbar (GLES-Kontext, dg_vox_gpu.h); Karten mit Decke/Wänden rechnet trotzdem die CPU
bool vox_gpu(void);

// --- Wasser (dg_vox.c, Abschnitt „Wasser“; docs/editor/LEVELS-AND-THEMES.md §3.2, EDITOR-3D.md § Wasser) ---------------
// Wasser ist eine eigene Schicht: je Texel die Höhe der Wasseroberfläche (Byte wie die Höhenkarte, 0 = kein Wasser) und
// eine Fließrichtung (Flüsse; Seen 0). Gezeichnet wird max(Boden, Wasser); wo das Wasser gewinnt, entsteht ein
// Wasserpixel: Farbe nach Tiefe (flach türkis mit sichtbarem Grund, tief dunkelblau), Spiegelung des Geländes und der
// Modelle derselben Bildspalte (Fresnel), Wellen, Sonnenglitzern, Schaum am Ufer und an Gefällen. Höhlen spiegeln die
// Decke. vox_height liefert über Wasser die Oberfläche (Kollision), vox_water_at Tiefe und Strömung.
typedef struct {
    uint32_t deep, shallow, foam;   // Farben (tiefes Wasser, flaches Wasser, Schaum)
    float clarity;                  // Sichttiefe in Welteinheiten: so tief ist der Grund noch etwa zur Hälfte zu sehen
    int reflect, ripple, glint, foamamt;   // Stärken 0..256 (Spiegelung, Wellen, Glitzern, Schaum)
} vox_water_look;
// map: Rotkanal = Oberfläche (0 = kein Wasser), Grün/Blau = Fließrichtung x/y (128 = still); oder überall level (> 0).
// map NULL und level <= 0: Wasser entfernen. Nach vox_map, vor vox_walls. false = keine Karte/kein Speicher.
bool vox_water(const dg_image *map, int level);
void vox_water_get_look(vox_water_look *o);
void vox_water_set_look(const vox_water_look *l);   // färbt das Wasser neu ein (ganze Karte)
// Oberfläche (Welt-z), Tiefe (Welteinheiten) und Strömung (−1..1) an (x, y); false = dort kein Wasser
bool vox_water_at(float x, float y, float *z, float *depth, float *flowx, float *flowy);
int vox_water_byte(int x, int y);   // Oberflächen-Byte am Texel der Stufe 0 (mit Umbruch), 0 = keins
// Live-Änderung (Editor): vox_patch(2, x0, y0, w, h, rgba) mit R = Oberfläche, G/B = Fließrichtung (128 = still), A egal
