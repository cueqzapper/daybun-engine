// dgcore – Block-Voxelwelt (Minecraft-artig): 3D-Gitter aus Blöcken, per Pixel geraycastet
// (Amanatides & Woo, Bricks 4×4×4 zum Überspringen), Licht 4+4 Bit, Schnittansicht, Tiefenpuffer für Sprites.
// Koordinaten wie vox: x, y horizontal, z oben. Zelle (i,j,k) = [i,i+1)×[j,j+1)×[k,k+1).
// Kamera wie vox: yaw 0 = Blick nach +x, + = rechts drehen (rechts von +x liegt +y); pitch < 0 = nach unten.
// Tiefe = planare Tiefe entlang der Blickrichtung (wie vox), Einheit Block.
#pragma once
#include <stddef.h>
#include "dg_gfx.h"

#define BLK_MAX_TYPES 256          // 0 = Luft
#define BLK_MAX_W 256              // Breite/Tiefe; Höhe max. BLK_MAX_H
#define BLK_MAX_H 64
#define BLK_MAX_SPR 256
#define BLK_MAX_BOX 32
#define BLK_MAX_TILES 256

enum {  // blk_type.flags
    BLK_SOLID = 1, BLK_OPAQUE = 2,   // Kollision · Licht blockiert (sichtbar ist jeder Typ != 0)
    BLK_CUTOUT = 4, BLK_LIQUID = 8,  // Texel-Alpha 0 = Loch (Glas, Blätter) · (reserviert)
    BLK_EMIT = 16, BLK_FALL = 32,    // Kunstlicht = light · fällt ohne Stütze (blk_step)
};

typedef struct {
    uint8_t tile[6];               // Atlas-Kachel je Fläche: oben, unten, +x, -x, +y, -y
    uint8_t flags, light, hardness;
    uint32_t rgb;                  // Mittelfarbe (Hologramm, Karte); 0 = aus der Textur
} blk_type;

typedef struct {
    float x, y, z;                 // Kamera (Welteinheiten = Blöcke)
    float yaw, pitch, fov;         // Radiant; fov horizontal
    float dist, fogstart;          // Sichtweite = Nebelende
    uint32_t fog, skytop, skylow;  // Horizont-, Zenit-, Tiefenfarbe (Himmel unter dem Horizont)
    bool bg;                       // false: Himmelspixel nicht schreiben (Hintergrund vorher selbst zeichnen)
    float day;                     // 0 = Nacht .. 1 = Mittag (nur LUT)
    float sun;                     // Azimut der Sonne (Seitenflächen-Helligkeit)
    uint32_t suncol, lampcol;      // Tönung Sonnen- und Lampenlicht
    float ambient;                 // Mindesthelligkeit 0..1
    int res;                       // 1 = 320×240, 2 = 160×120 hochskaliert
    bool exact;                    // true: jeder Pixel voller Strahl (Vergleich/Messung), sonst Kantenverfeinerung
    int threads;                   // 1 = nur dieser Kern (Messung), sonst zwei Kerne
    int refine;                    // Grobraster 8 oder 4 Pixel (0 = Standard: 8 bei res 1, 4 bei res 2)
    bool ao;                       // Umgebungsverdeckung + weiches Licht pro Fläche
    uint32_t outline; int outline_a;  // Umrisslinien an Tiefensprüngen (Deckkraft 0 = aus)
    bool cut; float cutx, cuty, cutz, cutr, cutabove, cutray;  // Schnittansicht (§3.5): Kreis r über z+above,
    float cutfront;                // Gang zur Kamera (Länge, Breite 2r), cutray: Zylinder Kamera -> Figur
    int ghost_a;                   // Deckkraft der Hologramme 0..255
    bool keep;                     // Welt+Tiefe für blk_redraw behalten
    int y0, h;                     // Zielbereich (volle Breite)
    int tick;                      // für Schimmern
    int skip;                      // diesen Blocktyp wie Luft zeichnen (Kamera taucht in Milch/Marmelade)
    float mipk;                    // Texel je Pixel, ab denen die Rip-Map mittelt (1 = Standard, größer = schärfer)
    bool mipnear;                  // Rip-Stufen nicht überblenden (blk.render{mipblend=false}: billiger, Stufenkanten)
    bool fogsky;                   // Nebel = Himmelsverlauf der Zeile statt fester Farbe
} blk_view;

typedef struct {
    const dg_image *img;
    float x, y, z, size;           // Fußpunkt, Höhe in Blöcken
    int alpha;
    bool add, bright, flip, shadow, snap;
    uint32_t xray;                 // Silhouettenfarbe hinter Wänden (0 = aus)
} blk_sprite;

// Welt
bool blk_world(int w, int d, int h);               // Vielfache von 4, alles Luft
int blk_w(void), blk_d(void), blk_h(void);
void blk_define(int id, const blk_type *t);
bool blk_atlas(const dg_image *img, int tile);     // tile = 16 (8 wird auf 16 vergrößert); Mips + Mittelfarben
int blk_get(int x, int y, int z);                  // außerhalb: -1
void blk_set(int x, int y, int z, int id);         // pflegt Bricks, Box, Licht, Fall-Kandidaten
void blk_fill(int x0, int y0, int z0, int x1, int y1, int z1, int id);  // inklusive; Licht danach neu
void blk_ghost(int x, int y, int z, int id);       // Hologramm (0 = weg)
int blk_ghost_get(int x, int y, int z);
void blk_ghost_clear(void);

// Generierung (nur Ganzzahl -> bitgleich auf allen Plattformen)
uint32_t blk_hash(int32_t x, int32_t y, int32_t z, uint32_t seed);
int32_t blk_noise(int32_t x, int32_t y, int32_t z, uint32_t seed, int scale);  // Value-Noise, Q16 0..65535
typedef struct {
    uint32_t seed; int cx, cy, radius, rim, base, hills, scale, octaves, bottom, drop;
    int n_layers, layer_id[8], layer_depth[8];     // an der Oberfläche (Tiefe in Blöcken)
    int n_strata, strata_id[16], strata_h[16];     // waagrechte Schichten ab base abwärts (Torte)
    int wave;                                      // Wellung der Schichten (Blöcke)
    int cave_id, cave_thresh, cave_scale, cave_top; // Höhlen: Q16-Schwelle, Mindesttiefe
    int floor_id, floor_h;                         // Unterseite (Wolkenwatte)
} blk_gen_island;
void blk_gen(const blk_gen_island *g);

// Offene Welt wie Minecraft (BUDDELBUN): Höhenfeld + Berge + Flüsse + Rand ins Meer, Biome aus Wärme × Feuchte,
// Spaghetti-Höhlen + Hallen, Erzadern. Nur Ganzzahl -> bitgleich. Biom je Säule: blk_biome().
#define BLK_MAX_BIOMES 16
#define BLK_MAX_ORES 12
typedef struct {
    uint32_t seed;
    int sea, sea_id, bed_id, stone_id, deep_id, deep_z, sand_id, sandstone_id;
    int base, amp, scale, octaves;                 // Grundhöhe, Hügel ±amp, Wellenlänge
    int mount, mount_scale, mount_bio, mount_at;   // Berge: Zusatzhöhe, Wellenlänge, Biom (-1 = keins), Schwelle Q16
    int river_w, river_scale;                      // Flüsse: halbe Breite (Q16 im Rauschen), Wellenlänge
    int edge;                                      // Randbreite: zur Weltkante hin ins Meer
    int snow_z, snow_id;                           // ab dieser Höhe Schnee-Deckblock
    int bio_scale, n_bio;
    int bio_top[BLK_MAX_BIOMES], bio_sub[BLK_MAX_BIOMES], bio_depth[BLK_MAX_BIOMES];
    uint8_t lut[16];                               // Wärme 0..3 × 4 + Feuchte 0..3 -> Biom
    int cave_scale, cave_w, cave_min, entrance;    // Spaghetti: halbe Breite Q16, Mindesttiefe, Eingang-Schwelle Q16
    int hall_scale, hall_thresh, hall_zmax;        // Hallen
    int lava_id, lava_z;                           // Höhlen unterhalb lava_z füllen sich mit lava_id
    int n_ore;
    int ore_id[BLK_MAX_ORES], ore_zmin[BLK_MAX_ORES], ore_zmax[BLK_MAX_ORES], ore_per[BLK_MAX_ORES], ore_size[BLK_MAX_ORES];
} blk_terrain_def;
void blk_terrain(const blk_terrain_def *g);
int  blk_biome(int x, int y);                      // Biom der Säule (0 außerhalb)
int  blk_coltop(int x, int y);                     // oberste belegte Zelle (auch Flüssigkeit), -1 = leer
bool blk_reach(int x0, int y0, int z0, int x1, int y1, int z1, int max_hard);  // grabend erreichbar?

// Anfragen und Physik
typedef struct { int x, y, z, id, face, px, py, pz; float dist; } blk_hit;  // p* = Zelle davor
bool blk_cast(float ox, float oy, float oz, float dx, float dy, float dz, float maxd, blk_hit *h);
int  blk_move(float *x, float *y, float *z, float hw, float h, float dx, float dy, float dz);  // 1=Boden 2=Decke 4=Wand
int  blk_group(int x, int y, int z, int max, int *out_xyz);  // verbundene gleiche Blöcke
int  blk_step(int *ev, int max_ev, int wobble, int fall);   // Fallblöcke: je 5 ints (typ,x,y,z,id)
int  blk_ztop(int x, int y, int zfrom);            // oberste feste Zelle <= zfrom (-1 = keine)

// Licht
void blk_light_all(void);
int  blk_light(int x, int y, int z);               // (sky<<4)|block

// Darstellung
void   blk_sprite_add(const blk_sprite *s);
void   blk_box(int x0, int y0, int z0, int x1, int y1, int z1, uint32_t rgb, int alpha);
double blk_render(const blk_view *v);              // Welt + Hologramme + Rahmen + Sprites, ms
double blk_redraw(void);                           // behaltene Welt + aktuelle Rahmen/Sprites
bool   blk_project(float x, float y, float z, float *sx, float *sy, float *scale, float *depth);

bool blk_save(const char *path);                   // ohne Zusatz (DGBLK1-kompatibel lesbar)
bool blk_load(const char *path);
bool blk_save_ex(const char *path, const char *extra, size_t n);   // DGBLK2: + Biome, Erkundet, Zusatztext
bool blk_load_ex(const char *path, char **extra, size_t *n);  // *extra: malloc (Aufrufer gibt frei), NULL = keiner
void blk_reveal(int x, int y, int r);              // Karte: Kreis als erkundet markieren
void blk_map(int sx, int sy, int w, int h, float cx, float cy, float zoom, bool seen_only, bool round, int alpha, int sea);
