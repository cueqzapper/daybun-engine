// dgcore – Block-Voxelwelt (blk.*): Minecraft-artiges 3D-Blockgitter, per Pixel geraycastet (siehe dg_blk.h,
// Entwurf in docs/research/VOXEL-BLOCK-ENGINE.md).
//
// Ablauf pro Bild:
//   1. Grobraster: alle 8 (res 1) bzw. 4 (res 2) Pixel ein voller Strahl. Festkomma-DDA (Amanatides & Woo),
//      leere 4×4×4-Bricks werden in einem Zug übersprungen, der Strahl startet am Eintritt in die belegte Box,
//      Schnittansicht und Aussparungen werden dabei beachtet. Ergebnis: welche Blockflächen sichtbar sind.
//   2. Flächenliste: getroffene Flächen + ihre freiliegenden Nachbarn (gleiche Zelle, gleiche Ebene) werden
//      einmal aufgesetzt (Projektion, affine Gradienten für Texel und Tiefe, Licht aus dem Flächen-Cache) und
//      in Zeilenbänder einsortiert.
//   3. Bänder auf allen Kernen (atomarer Zähler, dg_par_for): Flächen als Vierecke mit Tiefentest füllen.
//      Rein himmlische Grobblöcke werden direkt gefüllt.
//   4. Was danach noch leer ist (Lücken, Silhouetten zum Himmel, winzige Flächen), bekommt einen eigenen Strahl.
//   So bestimmt der Raycaster die Sichtbarkeit (auch Höhlen und Schnittansicht, ohne Meshes), die Pixel kosten
//   aber nur ~20 Instruktionen. Schattierung: Textur 16×16 (8×8-Mip in der Ferne / bei res 2) × Licht; Licht pro
//   Fläche als 4×4-Raster aus Eckenlicht (weich) und Umgebungsverdeckung (AO), zwischengespeichert.
//   5. Danach: Umrisslinien an Tiefensprüngen, Hologramme (Bauplan) mit Z-Test, [behalten], Rahmen, Sprites.
// Licht: 4 Bit Sonne + 4 Bit Lampe pro Zelle, Flutfüllung, beim Setzen inkrementell (Entfernen + Ausbreiten).
#include "dg_blk.h"

#include <math.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "../third_party/lua-5.4.9/src/lauxlib.h"
#include "../third_party/lua-5.4.9/src/lua.h"
#include "dg_lua.h"
#include "dg_mods.h"

#define QB 65536            // Festkomma Q16: 1 Block
#define ZSKY 0xFFFF         // Tiefe von Himmelspixeln
#define ZFOG 0xFFFE
#define BSMIN 4             // kleinste Grobraster-Weite (interne Pixel); Standard 8 bei res 1, 4 bei res 2
#define GW (DG_W / BSMIN + 1)  // Grobraster maximal
#define GH (DG_H / BSMIN + 1)
#define KC_BITS 12          // Flächen-Cache pro Thread: 4096 Einträge (2-fach assoziativ), gültig über Bilder hinweg
#define KC_N (1 << KC_BITS)
#define MAX_GHOST 4096
#define MAX_FALL 512
#define MAX_CAND 2048
#define NEAR 0.15f

static inline int clampi(int v, int lo, int hi) { return v < lo ? lo : v > hi ? hi : v; }
static inline int iceil(float v) { int i = (int)v; return i + (v > (float)i); }
static inline float fmn(float a, float b) { return a < b ? a : b; }
static inline float fmx(float a, float b) { return a > b ? a : b; }
static inline int mini(int a, int b) { return a < b ? a : b; }
static inline int maxi(int a, int b) { return a > b ? a : b; }

// out = c·(256-f)/256 + o·f/256
static inline uint32_t mix(uint32_t c, uint32_t o, int f) {
    uint32_t k = (uint32_t)(256 - f), g = (uint32_t)f;
    return ((((c & 0xFF00FFu) * k + (o & 0xFF00FFu) * g) >> 8) & 0xFF00FFu) |
           ((((c & 0x00FF00u) * k + (o & 0x00FF00u) * g) >> 8) & 0x00FF00u);
}

// Texel × Helligkeit k (0..256), zwei Multiplikationen (R und B gemeinsam)
static inline uint32_t mul1(uint32_t c, uint32_t k) {
    return ((((c & 0xFF00FFu) * k) >> 8) & 0xFF00FFu) | ((((c & 0x00FF00u) * k) >> 8) & 0x00FF00u);
}

// Texel × Farbe (gepackt 10:10:10, je Kanal 0..256)
static inline uint32_t mul3(uint32_t c, uint32_t k) {
    uint32_t r = ((c >> 16) & 255) * (k >> 20) >> 8;
    uint32_t g = ((c >> 8) & 255) * ((k >> 10) & 1023) >> 8;
    uint32_t b = (c & 255) * (k & 1023) >> 8;
    return r << 16 | g << 8 | b;
}
static inline uint32_t pack3(int r, int g, int b) {
    return (uint32_t)clampi(r, 0, 256) << 20 | (uint32_t)clampi(g, 0, 256) << 10 | (uint32_t)clampi(b, 0, 256);
}

// =====================================================================================================
// Welt
// =====================================================================================================
typedef struct { int x, y, z, id, state, timer; } faller;
static struct {
    int w, d, h, bx, by, bz, nb, ncell, qcap;  // qcap: Länge der Ringpuffer qa/qr (höchstens 1M, spart RAM)
    uint8_t *blk, *lit, *ghost;
    uint8_t *bio, *top, *seen;  // je Säule: Biom (blk_terrain), oberste belegte Zelle + 1 (0 = leer), erkundet (Karte)
    uint16_t *bcnt;          // belegte Zellen pro Brick
    uint8_t *bocc;           // Bit 0: Blöcke im Brick
    uint8_t *mark;           // Hilfsfeld (BFS), immer wieder auf 0 gebracht
    uint32_t *qa, *qr;       // Warteschlangen (Licht, BFS), je ncell Einträge
    bool bbox_dirty, light_stale;
    uint32_t *bep, gep;      // Epoche pro Brick (Block/Licht in der Nähe geändert) und global (Flächen-Cache)
    int bb[6];               // belegte Box (Brick-genau, in Zellen): x0,y0,z0,x1,y1,z1 (exklusiv)
    int ghost_n;
    uint32_t ghost_list[MAX_GHOST];  // gepackt x | y<<8 | z<<16
    // Fallblöcke
    int cand_n, fall_n, cand_wobble;  // cand_wobble: 255 = Standard, 0 = sofort fallen, -1 = kein Kandidat
    uint32_t cand[MAX_CAND];
    faller fall[MAX_FALL];
} W;

static blk_type T[BLK_MAX_TYPES];
static uint8_t TFL[BLK_MAX_TYPES], TEM[BLK_MAX_TYPES];  // Flags, Leuchtkraft
static bool TAUTO[BLK_MAX_TYPES];                        // Mittelfarbe aus der Textur
// Texturen mit 1 Texel Rand (Randtexel wiederholt): 16×16 als 18×18, Mip 8×8 als 10×10. So dürfen affine
// Texelkoordinaten um einen Texel über den Rand laufen, ohne Klemmen in der Pixelschleife.
#define P16 18
#define P8 10
static uint32_t TEX16[BLK_MAX_TILES][P16 * P16], TEX8[BLK_MAX_TILES][P8 * P8], TAVG[BLK_MAX_TILES];
// dieselben Texturen mit der Lichtfarbe des Bildes (Tag weiß, Abend warm, Nacht blau) – neu nur bei Farbwechsel
static uint32_t TTX16[BLK_MAX_TILES][P16 * P16], TTX8[BLK_MAX_TILES][P8 * P8];
// Rip-Map für die Ferne (wie die Kacheln in dg_vox.c): Stufe (a, b) = Mittel über 2^a Texel waagrecht (s) und 2^b
// senkrecht (r), (16 >> a) × (16 >> b) Texel, ungetönt (RIP, Leuchtblöcke) und getönt (TRIP). Getrennte Stufen je
// Richtung: Böden und Wände, die man schräg sieht, werden nur längs gemittelt und bleiben quer pixelscharf. Eine
// gewöhnliche Mip-Map müsste die ganze Fläche weichzeichnen oder ließe längs Texel aus (Moiré, Flimmern).
#define RIP_LV 5    // 16, 8, 4, 2, 1 Texel je Richtung
#define RIP_N 961   // (2·16 − 1)²
static uint16_t ROFF[RIP_LV][RIP_LV];
static uint32_t RIP[BLK_MAX_TILES][RIP_N], TRIP[BLK_MAX_TILES][RIP_N];
static uint32_t tint_cur = 0xFFFFFFFFu;
static inline uint32_t tx16(int tile, int r, int s) { return TEX16[tile][(r + 1) * P16 + s + 1]; }
static inline uint32_t tx8(int tile, int r, int s) { return TEX8[tile][(r + 1) * P8 + s + 1]; }
static const uint8_t KG[18] = {0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2, 3, 3, 3, 3, 3};  // Texel+1 -> Lichtgruppe
static int n_tiles;

static inline int BI(int x, int y, int z) { return ((z >> 2) * W.by + (y >> 2)) * W.bx + (x >> 2); }
static inline int CI(int x, int y, int z) { return (BI(x, y, z) << 6) | ((z & 3) << 4) | ((y & 3) << 2) | (x & 3); }
static inline bool inside(int x, int y, int z) {
    return (unsigned)x < (unsigned)W.w && (unsigned)y < (unsigned)W.d && (unsigned)z < (unsigned)W.h;
}
static inline uint32_t PK(int x, int y, int z) { return (uint32_t)x | (uint32_t)y << 8 | (uint32_t)z << 16; }
#define PX(p) ((int)((p) & 255))
#define PY(p) ((int)(((p) >> 8) & 255))
#define PZ(p) ((int)(((p) >> 16) & 63))

static inline bool opaque_id(int id) { return id && (TFL[id] & BLK_OPAQUE); }
static inline int idat(int x, int y, int z) { return inside(x, y, z) ? W.blk[CI(x, y, z)] : 0; }

static uint32_t *MAPC;   // Minimap: Farbe je Spalte (~0 = neu berechnen), siehe map_cell
static int mapc_sea;
static inline void mapc_dirty(int x, int y) {   // Spalte und ihr Hang-Nachbar (x+1, y+1) neu einfärben
    if (!MAPC) return;
    MAPC[y * W.w + x] = ~0u;
    if (x + 1 < W.w && y + 1 < W.d) MAPC[(y + 1) * W.w + x + 1] = ~0u;
}

static void world_free(void) {
    free(MAPC); MAPC = NULL;
    free(W.blk); free(W.lit); free(W.ghost); free(W.bio); free(W.top); free(W.seen); free(W.bcnt); free(W.bocc); free(W.mark); free(W.qa); free(W.qr); free(W.bep);
    memset(&W, 0, sizeof W);
}

bool blk_world(int w, int d, int h) {
    if (w < 4 || d < 4 || h < 4 || w > BLK_MAX_W || d > BLK_MAX_W || h > BLK_MAX_H || (w | d | h) & 3) return false;
    world_free();
    W.w = w; W.d = d; W.h = h;
    W.bx = w / 4; W.by = d / 4; W.bz = h / 4;
    W.nb = W.bx * W.by * W.bz;
    W.ncell = W.nb * 64;
    W.blk = calloc((size_t)W.ncell, 1);
    W.lit = malloc((size_t)W.ncell);
    W.ghost = calloc((size_t)W.ncell, 1);
    W.bio = calloc((size_t)(w * d), 1);
    W.top = calloc((size_t)(w * d), 1);
    W.seen = calloc((size_t)(w * d), 1);
    W.bcnt = calloc((size_t)W.nb, sizeof(uint16_t));
    W.bep = calloc((size_t)W.nb, sizeof(uint32_t));
    W.bocc = calloc((size_t)W.nb, 1);
    W.mark = calloc((size_t)W.ncell, 1);
    W.qcap = mini(W.ncell, 1 << 20);  // Licht-Front und BFS bleiben weit darunter; 256×256×48 spart so 17 MB
    W.qa = malloc(sizeof(uint32_t) * (size_t)W.qcap);
    W.qr = malloc(sizeof(uint32_t) * (size_t)W.qcap);
    if (!W.blk || !W.lit || !W.ghost || !W.bio || !W.top || !W.seen || !W.bcnt || !W.bocc || !W.mark || !W.qa || !W.qr || !W.bep) { world_free(); return false; }
    memset(W.lit, 0xF0, (size_t)W.ncell);  // alles Luft unter freiem Himmel
    W.cand_wobble = 255;
    W.bbox_dirty = true;
    return true;
}

int blk_w(void) { return W.w; }
int blk_d(void) { return W.d; }
int blk_h(void) { return W.h; }

static uint32_t tile_avg(int tile) { return tile >= 0 && tile < n_tiles ? TAVG[tile] : 0xC0C0C0; }

void blk_define(int id, const blk_type *t) {
    if (id <= 0 || id >= BLK_MAX_TYPES) return;
    T[id] = *t;
    TFL[id] = t->flags;
    TEM[id] = (t->flags & BLK_EMIT) ? (uint8_t)clampi(t->light, 0, 15) : 0;
    TAUTO[id] = !t->rgb;
    if (!t->rgb) T[id].rgb = tile_avg(t->tile[2]);
    if (MAPC) memset(MAPC, 0xFF, sizeof(uint32_t) * (size_t)W.w * (size_t)W.d);   // Farben neu
}

// Rip-Map einer 16×16-Kachel: jede Stufe als Kastenmittel über die deckenden Texel; deckend, wenn mindestens die
// Hälfte deckt (wie die 8×8-Stufe)
static void rip_make(const uint32_t *t, uint32_t *out) {
    int o = 0;
    for (int b = 0; b < RIP_LV; b++)
        for (int a = 0; a < RIP_LV; a++) { ROFF[a][b] = (uint16_t)o; o += (16 >> a) * (16 >> b); }
    for (int b = 0; b < RIP_LV; b++)
        for (int a = 0; a < RIP_LV; a++) {
            int w = 16 >> a, h = 16 >> b;
            uint32_t *dst = out + ROFF[a][b];
            for (int y = 0; y < h; y++)
                for (int x = 0; x < w; x++) {
                    uint32_t r = 0, g = 0, bl = 0, c = 0, n = 0;
                    for (int yy = y << b; yy < (y + 1) << b; yy++)
                        for (int xx = x << a; xx < (x + 1) << a; xx++) {
                            uint32_t p = t[yy * 16 + xx];
                            n++;
                            if (p >> 24) { r += p >> 16 & 255; g += p >> 8 & 255; bl += p & 255; c++; }
                        }
                    dst[y * w + x] = c ? (c * 2 >= n ? 0xFF000000u : 0) | (r / c) << 16 | (g / c) << 8 | (bl / c) : 0;
                }
        }
}

bool blk_atlas(const dg_image *img, int tile) {
    if (!img || (tile != 16 && tile != 8)) return false;
    int cols = img->w / tile, rows = img->h / tile;
    n_tiles = mini(cols * rows, BLK_MAX_TILES);
    for (int i = 0; i < n_tiles; i++) {
        int tx = (i % cols) * tile, ty = (i / cols) * tile;
        uint32_t t[256];
        for (int y = 0; y < 16; y++)
            for (int x = 0; x < 16; x++) {
                int sx = tile == 16 ? x : x >> 1, sy = tile == 16 ? y : y >> 1;
                uint32_t p = img->px[(ty + sy) * img->w + tx + sx];
                t[y * 16 + x] = (p >> 24) < 128 ? (p & 0xFFFFFF) : (p | 0xFF000000u);  // Alpha nur 0/255
            }
        for (int y = -1; y <= 16; y++)
            for (int x = -1; x <= 16; x++) TEX16[i][(y + 1) * P16 + x + 1] = t[clampi(y, 0, 15) * 16 + clampi(x, 0, 15)];
        // 8×8-Mip (Kastenfilter) und Mittelfarbe
        uint32_t m8[64];
        uint32_t sr = 0, sg = 0, sb = 0, n = 0;
        for (int y = 0; y < 8; y++)
            for (int x = 0; x < 8; x++) {
                uint32_t r = 0, g = 0, b = 0, a = 0, c = 0;
                for (int k = 0; k < 4; k++) {
                    uint32_t p = t[(y * 2 + (k >> 1)) * 16 + x * 2 + (k & 1)];
                    if (p >> 24) { r += p >> 16 & 255; g += p >> 8 & 255; b += p & 255; c++; }
                    a += p >> 24 ? 1 : 0;
                }
                m8[y * 8 + x] = c ? (a >= 2 ? 0xFF000000u : 0) | (r / c) << 16 | (g / c) << 8 | (b / c) : 0;
                sr += r; sg += g; sb += b; n += c;
            }
        for (int y = -1; y <= 8; y++)
            for (int x = -1; x <= 8; x++) TEX8[i][(y + 1) * P8 + x + 1] = m8[clampi(y, 0, 7) * 8 + clampi(x, 0, 7)];
        TAVG[i] = n ? (sr / n) << 16 | (sg / n) << 8 | (sb / n) : 0xC0C0C0;
        rip_make(t, RIP[i]);
    }
    for (int id = 1; id < BLK_MAX_TYPES; id++)
        if (TAUTO[id]) T[id].rgb = tile_avg(T[id].tile[2]);
    tint_cur = 0xFFFFFFFFu;
    return true;
}

int blk_get(int x, int y, int z) { return inside(x, y, z) ? W.blk[CI(x, y, z)] : -1; }

// --- Licht: 4 Bit Sonne (oben) + 4 Bit Lampe (unten) --------------------------------------------------
// Ausbreitung nur in nicht-opake Zellen; Sonne verlustfrei nach unten (15 bleibt 15), sonst −1 pro Schritt.
static const int DX6[6] = {0, 0, 1, -1, 0, 0}, DY6[6] = {0, 0, 0, 0, 1, -1}, DZ6[6] = {1, -1, 0, 0, 0, 0};
static int qa_head, qa_tail, qr_head, qr_tail;

// Flächenlicht hängt von den Zellen ±1 um die Zelle vor der Fläche ab: ändert sich eine Zelle (Block oder Licht),
// werden die Bricks ihrer ±1-Nachbarschaft neu gestempelt. So verfallen nur Cache-Einträge in der Nähe.
static void bump_around(int x, int y, int z) {
    int bx0 = maxi(x - 1, 0) >> 2, bx1 = mini(x + 1, W.w - 1) >> 2, by0 = maxi(y - 1, 0) >> 2, by1 = mini(y + 1, W.d - 1) >> 2;
    int bz0 = maxi(z - 1, 0) >> 2, bz1 = mini(z + 1, W.h - 1) >> 2;
    for (int bz = bz0; bz <= bz1; bz++)
        for (int by = by0; by <= by1; by++)
            for (int bx = bx0; bx <= bx1; bx++) W.bep[(bz * W.by + by) * W.bx + bx]++;
}

static inline int lget(int ci, int ch) { return ch ? W.lit[ci] >> 4 : W.lit[ci] & 15; }
static inline void lset(int ci, int ch, int v) {
    W.lit[ci] = ch ? (uint8_t)((W.lit[ci] & 0x0F) | v << 4) : (uint8_t)((W.lit[ci] & 0xF0) | v);
}
static inline void lsetb(int x, int y, int z, int ci, int ch, int v) { lset(ci, ch, v); bump_around(x, y, z); }
static inline void qa_push(uint32_t p) { W.qa[qa_tail] = p; if (++qa_tail == W.qcap) qa_tail = 0; }
static inline void qr_push(uint32_t p, int v) { W.qr[qr_tail] = p | (uint32_t)v << 24; if (++qr_tail == W.qcap) qr_tail = 0; }

static void light_spread(int ch) {
    while (qa_head != qa_tail) {
        uint32_t p = W.qa[qa_head];
        if (++qa_head == W.qcap) qa_head = 0;
        int x = PX(p), y = PY(p), z = PZ(p);
        int L = lget(CI(x, y, z), ch);
        if (L <= 1 && !(ch && L == 15)) continue;
        for (int k = 0; k < 6; k++) {
            int nx = x + DX6[k], ny = y + DY6[k], nz = z + DZ6[k];
            if (!inside(nx, ny, nz)) continue;
            int nc = CI(nx, ny, nz);
            if (opaque_id(W.blk[nc])) continue;
            int nl = (ch && k == 1 && L == 15) ? 15 : L - 1;
            if (lget(nc, ch) < nl) { lsetb(nx, ny, nz, nc, ch, nl); qa_push(PK(nx, ny, nz)); }
        }
    }
}

static void light_unspread(int ch) {
    while (qr_head != qr_tail) {
        uint32_t p = W.qr[qr_head];
        if (++qr_head == W.qcap) qr_head = 0;
        int x = PX(p), y = PY(p), z = PZ(p), val = (int)(p >> 24);
        for (int k = 0; k < 6; k++) {
            int nx = x + DX6[k], ny = y + DY6[k], nz = z + DZ6[k];
            if (!inside(nx, ny, nz)) continue;
            int nc = CI(nx, ny, nz);
            int nl = lget(nc, ch);
            if (nl && (nl < val || (ch && k == 1 && val == 15 && nl == 15))) {
                int own = ch ? 0 : TEM[W.blk[nc]];
                lsetb(nx, ny, nz, nc, ch, own);
                if (own) qa_push(PK(nx, ny, nz));
                qr_push(PK(nx, ny, nz), nl);
            } else if (nl >= val) {
                qa_push(PK(nx, ny, nz));
            }
        }
    }
}

void blk_light_all(void) {
    if (!W.blk) return;
    W.gep++;
    W.light_stale = false;
    memset(W.lit, 0, (size_t)W.ncell);
    // Sonne: Säulen von oben bis zum ersten opaken Block
    qa_head = qa_tail = 0;
    for (int y = 0; y < W.d; y++)
        for (int x = 0; x < W.w; x++)
            for (int z = W.h - 1; z >= 0; z--) {
                int c = CI(x, y, z);
                if (opaque_id(W.blk[c])) break;
                W.lit[c] = 0xF0;
            }
    // nur Sonnenzellen mit dunklem, durchlässigem Nachbarn breiten sich aus
    for (int z = 0; z < W.h; z++)
        for (int y = 0; y < W.d; y++)
            for (int x = 0; x < W.w; x++) {
                if (W.lit[CI(x, y, z)] != 0xF0) continue;
                for (int k = 2; k < 6; k++) {
                    int nx = x + DX6[k], ny = y + DY6[k];
                    if (!inside(nx, ny, z)) continue;
                    int nc = CI(nx, ny, z);
                    if (W.lit[nc] != 0xF0 && !opaque_id(W.blk[nc])) { qa_push(PK(x, y, z)); break; }
                }
            }
    light_spread(1);
    // Lampen
    qa_head = qa_tail = 0;
    for (int z = 0; z < W.h; z++)
        for (int y = 0; y < W.d; y++)
            for (int x = 0; x < W.w; x++) {
                int c = CI(x, y, z), e = TEM[W.blk[c]];
                if (e) { lset(c, 0, e); qa_push(PK(x, y, z)); }
            }
    light_spread(0);
}

static void light_update(int x, int y, int z, int old, int id) {
    int c = CI(x, y, z);
    bool oo = opaque_id(old), no = opaque_id(id);
    int oe = TEM[old], ne = TEM[id];
    for (int ch = 1; ch >= 0; ch--) {
        qa_head = qa_tail = qr_head = qr_tail = 0;
        int L = lget(c, ch);
        if (no && !oo) {                       // Licht wird jetzt blockiert
            int own = ch ? 0 : ne;
            lset(c, ch, own);
            if (L > own) qr_push(PK(x, y, z), L);
            if (own) qa_push(PK(x, y, z));
        } else if (!no && oo) {                // Öffnung: Nachbarn strahlen herein
            int own = ch ? 0 : ne;
            lset(c, ch, own);
            if (!ch && oe) qr_push(PK(x, y, z), oe);
            if (ch && z == W.h - 1) lset(c, ch, 15);
            qa_push(PK(x, y, z));
            for (int k = 0; k < 6; k++)
                if (inside(x + DX6[k], y + DY6[k], z + DZ6[k])) qa_push(PK(x + DX6[k], y + DY6[k], z + DZ6[k]));
        } else if (!ch && oe != ne) {          // gleiche Opazität, andere Leuchtkraft
            lset(c, 0, ne);
            if (oe) qr_push(PK(x, y, z), oe > L ? oe : L);
            if (ne) qa_push(PK(x, y, z));
            for (int k = 0; k < 6; k++)
                if (inside(x + DX6[k], y + DY6[k], z + DZ6[k])) qa_push(PK(x + DX6[k], y + DY6[k], z + DZ6[k]));
        } else {
            continue;
        }
        light_unspread(ch);
        light_spread(ch);
    }
}

int blk_light(int x, int y, int z) { return inside(x, y, z) ? W.lit[CI(x, y, z)] : 0xF0; }

// --- Säulenhöhe (Karte, Spawns): oberste belegte Zelle + 1 ------------------------------------------
static void col_top_update(int x, int y) {
    int z = W.h - 1;
    while (z >= 0 && !W.blk[CI(x, y, z)]) z--;
    W.top[y * W.w + x] = (uint8_t)(z + 1);
    mapc_dirty(x, y);
}
static void col_top_all(void) {
    for (int y = 0; y < W.d; y++)
        for (int x = 0; x < W.w; x++) col_top_update(x, y);
}

// --- Setzen -------------------------------------------------------------------------------------------
static void add_cand(int x, int y, int z) {
    if (W.cand_wobble >= 0 && W.cand_n < MAX_CAND) W.cand[W.cand_n++] = PK(x, y, z) | (uint32_t)clampi(W.cand_wobble, 0, 255) << 24;
}

static inline void raw_set(int x, int y, int z, int c, int b, int old, int id) {
    W.blk[c] = (uint8_t)id;
    bump_around(x, y, z);
    if (!old && id) { if (W.bcnt[b]++ == 0) { W.bocc[b] |= 1; W.bbox_dirty = true; } }
    else if (old && !id) { if (--W.bcnt[b] == 0) { W.bocc[b] &= (uint8_t)~1; W.bbox_dirty = true; } }
}

void blk_set(int x, int y, int z, int id) {
    if (!inside(x, y, z) || id < 0 || id >= BLK_MAX_TYPES) return;
    int c = CI(x, y, z), old = W.blk[c];
    if (old == id) return;
    raw_set(x, y, z, c, BI(x, y, z), old, id);
    int ti = y * W.w + x;
    mapc_dirty(x, y);
    if (id && z + 1 > W.top[ti]) W.top[ti] = (uint8_t)(z + 1);
    else if (!id && z + 1 == W.top[ti]) col_top_update(x, y);
    if (!W.light_stale) light_update(x, y, z, old, id);
    bump_around(x, y, z);
    // Fallblöcke: darüber liegender loser Block verliert die Stütze, neu gesetzter loser Block ohne Stütze
    if (!(TFL[id] & BLK_SOLID) && z + 1 < W.h && (TFL[W.blk[CI(x, y, z + 1)]] & BLK_FALL)) add_cand(x, y, z + 1);
    if ((TFL[id] & BLK_FALL) && (z == 0 || !(TFL[W.blk[CI(x, y, z - 1)]] & BLK_SOLID))) add_cand(x, y, z);
}

void blk_fill(int x0, int y0, int z0, int x1, int y1, int z1, int id) {
    if (!W.blk || id < 0 || id >= BLK_MAX_TYPES) return;
    x0 = maxi(x0, 0); y0 = maxi(y0, 0); z0 = maxi(z0, 0);
    x1 = mini(x1, W.w - 1); y1 = mini(y1, W.d - 1); z1 = mini(z1, W.h - 1);
    for (int z = z0; z <= z1; z++)
        for (int y = y0; y <= y1; y++)
            for (int x = x0; x <= x1; x++) {
                int c = CI(x, y, z);
                raw_set(x, y, z, c, BI(x, y, z), W.blk[c], id);
            }
    if (x0 <= x1 && y0 <= y1 && z0 <= z1) {
        W.light_stale = true;  // Licht beim nächsten Bild neu
        for (int y = y0; y <= y1; y++)
            for (int x = x0; x <= x1; x++) col_top_update(x, y);
    }
}

static void ghost_rebuild(void) {
    W.ghost_n = 0;
    for (int z = 0; z < W.h; z++)
        for (int y = 0; y < W.d; y++)
            for (int x = 0; x < W.w; x++)
                if (W.ghost[CI(x, y, z)] && W.ghost_n < MAX_GHOST) W.ghost_list[W.ghost_n++] = PK(x, y, z);
}

void blk_ghost(int x, int y, int z, int id) {
    if (!inside(x, y, z) || id < 0 || id >= BLK_MAX_TYPES) return;
    int c = CI(x, y, z);
    if (W.ghost[c] == id) return;
    bool was = W.ghost[c] != 0;
    W.ghost[c] = (uint8_t)id;
    if (!was && id && W.ghost_n < MAX_GHOST) W.ghost_list[W.ghost_n++] = PK(x, y, z);
    else if (was && !id) ghost_rebuild();
}
int blk_ghost_get(int x, int y, int z) { return inside(x, y, z) ? W.ghost[CI(x, y, z)] : 0; }
void blk_ghost_clear(void) { if (W.ghost) memset(W.ghost, 0, (size_t)W.ncell); W.ghost_n = 0; }

static void bbox_update(void) {
    if (!W.bbox_dirty) return;
    W.bbox_dirty = false;
    int x0 = W.bx, y0 = W.by, z0 = W.bz, x1 = -1, y1 = -1, z1 = -1;
    for (int bz = 0; bz < W.bz; bz++)
        for (int by = 0; by < W.by; by++)
            for (int bx = 0; bx < W.bx; bx++)
                if (W.bocc[(bz * W.by + by) * W.bx + bx] & 1) {
                    x0 = mini(x0, bx); y0 = mini(y0, by); z0 = mini(z0, bz);
                    x1 = maxi(x1, bx); y1 = maxi(y1, by); z1 = maxi(z1, bz);
                }
    if (x1 < 0) { memset(W.bb, 0, sizeof W.bb); return; }
    W.bb[0] = x0 * 4; W.bb[1] = y0 * 4; W.bb[2] = z0 * 4;
    W.bb[3] = (x1 + 1) * 4; W.bb[4] = (y1 + 1) * 4; W.bb[5] = (z1 + 1) * 4;
}

static void recount(void) {
    W.gep++;
    memset(W.bcnt, 0, sizeof(uint16_t) * (size_t)W.nb);
    for (int b = 0; b < W.nb; b++) {
        int n = 0;
        for (int k = 0; k < 64; k++) n += W.blk[b * 64 + k] != 0;
        W.bcnt[b] = (uint16_t)n;
        W.bocc[b] = n ? 1 : 0;
    }
    W.bbox_dirty = true;
    col_top_all();
}

// =====================================================================================================
// Rauschen und Inselgenerator (nur Ganzzahl -> bitgleich auf ARM, x86, wasm)
// =====================================================================================================
uint32_t blk_hash(int32_t x, int32_t y, int32_t z, uint32_t seed) {
    uint32_t h = seed ^ (uint32_t)x * 0x27d4eb2dU ^ (uint32_t)y * 0x165667b1U ^ (uint32_t)z * 0x9e3779b1U;
    h ^= h >> 15; h *= 0x85ebca6bU; h ^= h >> 13; h *= 0xc2b2ae35U; h ^= h >> 16;
    return h;
}

static inline int32_t floordiv(int32_t a, int32_t b) { int32_t q = a / b; return (a % b != 0 && (a < 0) != (b < 0)) ? q - 1 : q; }
static inline int32_t smooth16(int32_t f) { return (int32_t)(((int64_t)f * f >> 16) * (3 * 65536 - 2 * (int64_t)f) >> 16); }
static inline int32_t lerp16(int32_t a, int32_t b, int32_t t) { return a + (int32_t)(((int64_t)(b - a) * t) >> 16); }

int32_t blk_noise(int32_t x, int32_t y, int32_t z, uint32_t seed, int scale) {
    if (scale < 1) scale = 1;
    int32_t gx = floordiv(x, scale), gy = floordiv(y, scale), gz = floordiv(z, scale);
    int32_t fx = smooth16((x - gx * scale) * 65536 / scale);
    int32_t fy = smooth16((y - gy * scale) * 65536 / scale);
    int32_t fz = smooth16((z - gz * scale) * 65536 / scale);
    int32_t v[8];
    for (int i = 0; i < 8; i++) v[i] = (int32_t)(blk_hash(gx + (i & 1), gy + (i >> 1 & 1), gz + (i >> 2), seed) >> 16);
    int32_t a = lerp16(lerp16(v[0], v[1], fx), lerp16(v[2], v[3], fx), fy);
    int32_t b = lerp16(lerp16(v[4], v[5], fx), lerp16(v[6], v[7], fx), fy);
    return lerp16(a, b, fz);
}

static int32_t fbm2(int32_t x, int32_t y, uint32_t seed, int scale, int oct) {
    int64_t sum = 0, norm = 0;
    int amp = 256;
    for (int o = 0; o < oct; o++) {
        sum += (int64_t)blk_noise(x, y, 0, seed + (uint32_t)o * 7919u, scale) * amp;
        norm += amp;
        amp >>= 1;
        scale = maxi(1, scale >> 1);
    }
    return (int32_t)(sum / (norm ? norm : 1));
}

static uint32_t isqrt64(uint64_t v) {
    uint64_t r = 0, bit = (uint64_t)1 << 62;
    while (bit > v) bit >>= 2;
    while (bit) {
        if (v >= r + bit) { v -= r + bit; r = (r >> 1) + bit; } else r >>= 1;
        bit >>= 2;
    }
    return (uint32_t)r;
}

void blk_gen(const blk_gen_island *g) {
    if (!W.blk) return;
    int cx2 = g->cx * 2, cy2 = g->cy * 2;  // halbe Zellen: Mitte zwischen Zellen möglich
    int layer_sum = 0;
    for (int i = 0; i < g->n_layers; i++) layer_sum += g->layer_depth[i];
    for (int y = 0; y < W.d; y++)
        for (int x = 0; x < W.w; x++) {
            int64_t dx = x * 2 + 1 - cx2, dy = y * 2 + 1 - cy2;
            uint32_t dist = isqrt64((uint64_t)(dx * dx + dy * dy) << 32);         // Q16, halbe Zellen
            int32_t nr = blk_noise(x, y, 0, g->seed ^ 0xA5A5u, maxi(3, g->scale / 2)) - 32768;  // Rand ausfransen
            int64_t rad = ((int64_t)g->radius * 2 * 65536) * (65536 + (int64_t)g->rim * nr / 50) >> 16;
            if (rad <= 0) continue;
            int64_t t = ((int64_t)dist << 16) / rad;                               // 0..1 in Q16
            if (t >= 65536) continue;
            int64_t t2 = t * t >> 16, t4 = t2 * t2 >> 16;
            int32_t f = fbm2(x, y, g->seed, maxi(2, g->scale), maxi(1, g->octaves));
            int64_t top = (int64_t)g->base * 65536 + (int64_t)g->hills * (f - 32768) * 2 * (65536 - t2) / 65536
                          - ((int64_t)g->drop * t4 >> 16);
            int64_t s = isqrt64((uint64_t)((int64_t)65536 * 65536 - t2 * 65536));              // sqrt(1-t²) Q16
            int32_t nb = blk_noise(x, y, 0, g->seed ^ 0x5151u, maxi(2, g->scale / 3));
            int64_t bot = (int64_t)g->base * 65536 - (int64_t)g->bottom * s * (40000 + nb / 2) / 65536;
            int ztop = (int)(top >> 16), zbot = (int)((bot + 65535) >> 16);
            ztop = mini(ztop, W.h - 1); zbot = maxi(zbot, 0);
            if (ztop < zbot) ztop = zbot;
            int wav = g->wave ? (int)(((int64_t)blk_noise(x, y, 0, g->seed ^ 0x7777u, maxi(2, g->scale)) - 32768) * g->wave * 2 / 65536) : 0;
            for (int z = zbot; z <= ztop; z++) {
                int depth = ztop - z, id = 0;
                if (z - zbot < g->floor_h && g->floor_id) id = g->floor_id;
                else if (depth < layer_sum) {
                    int acc = 0;
                    for (int i = 0; i < g->n_layers; i++) { acc += g->layer_depth[i]; if (depth < acc) { id = g->layer_id[i]; break; } }
                } else {
                    int sd = g->base - z + wav, acc = 0;  // Tiefe unter der Grundlinie -> Schicht
                    id = g->n_strata ? g->strata_id[g->n_strata - 1] : 1;
                    if (sd < 0) id = g->n_strata ? g->strata_id[0] : 1;
                    else
                        for (int i = 0; i < g->n_strata; i++) { acc += g->strata_h[i]; if (sd < acc) { id = g->strata_id[i]; break; } }
                }
                if (g->cave_thresh > 0 && depth >= g->cave_top && z - zbot > g->floor_h + 1 &&
                    blk_noise(x, y, z * 2, g->seed ^ 0xC0DEu, maxi(2, g->cave_scale)) > g->cave_thresh)
                    id = g->cave_id;
                W.blk[CI(x, y, z)] = (uint8_t)id;
            }
        }
    recount();
    W.light_stale = true;
}

// --- Offene Welt (BUDDELBUN) ---------------------------------------------------------------------------
static inline int32_t absi32(int32_t v) { return v < 0 ? -v : v; }
static inline int stretch4(int32_t n) { return clampi((n - 22000) * 4 / 21536, 0, 3); }  // fBm ballt sich um die Mitte

void blk_terrain(const blk_terrain_def *g) {
    if (!W.blk) return;
    memset(W.blk, 0, (size_t)W.ncell);
    const uint32_t sd = g->seed;
    const int H = W.h;
    for (int y = 0; y < W.d; y++)
        for (int x = 0; x < W.w; x++) {
            // Höhe in Q16
            int32_t c = fbm2(x, y, sd, maxi(2, g->scale), maxi(1, g->octaves));
            int64_t cn = clampi((c - 32768) * 2, -65536, 65536);
            int64_t hgt = (int64_t)g->base * 65536 + (int64_t)g->amp * cn;
            int32_t mn = fbm2(x + 7001, y - 3001, sd ^ 0x3333u, maxi(2, g->mount_scale), 3);
            int64_t mm = mn > g->mount_at ? (int64_t)(mn - g->mount_at) * 65536 / (65536 - g->mount_at) * 2 : 0;
            if (mm > 65536) mm = 65536;
            int64_t mm2 = mm * mm >> 16;
            hgt += (int64_t)g->mount * mm2;
            // Flüsse: schmale Täler bis knapp unter den Meeresspiegel
            if (g->river_w > 0) {
                int32_t rv = fbm2(x - 9001, y + 5003, sd ^ 0x9999u, maxi(2, g->river_scale), 2);
                int32_t rd = absi32(rv - 32768);
                int64_t target = (int64_t)(g->sea - 2) * 65536;
                if (rd < g->river_w && hgt > target) {
                    int64_t k = (int64_t)(g->river_w - rd) * 65536 / g->river_w;
                    k = smooth16((int32_t)k);
                    if (k > 40000) k = 65536; else k = k * 65536 / 40000;  // flaches Flussbett, weiche Ufer
                    hgt -= (hgt - target) * k >> 16;
                }
            }
            // Rand: zur Weltkante hin ins Meer (gewellt)
            if (g->edge > 0) {
                int dmin = mini(mini(x, y), mini(W.w - 1 - x, W.d - 1 - y));
                int wig = (int)(((int64_t)blk_noise(x, y, 0, sd ^ 0xED6Eu, 24) - 32768) * g->edge / 2 / 32768);
                int de = dmin + wig;
                if (de < g->edge) {
                    int64_t k = de <= 0 ? 65536 : (int64_t)(g->edge - de) * 65536 / g->edge;
                    k = k * k >> 16;
                    int64_t target = (int64_t)(g->sea - 7) * 65536;
                    hgt -= (hgt - target) * k >> 16;
                }
            }
            int h = clampi((int)(hgt >> 16), 2, H - 3);
            // Biom
            int ti = stretch4(fbm2(x + 1234, y + 4321, sd ^ 0x7E3Fu, maxi(2, g->bio_scale), 2));
            int mi = stretch4(fbm2(x - 2222, y + 1111, sd ^ 0x31C7u, maxi(2, g->bio_scale), 2));
            int b = g->lut[ti * 4 + mi] % maxi(1, g->n_bio);
            if (g->mount_bio >= 0 && mm2 > 14000) b = g->mount_bio;
            W.bio[y * W.w + x] = (uint8_t)b;
            int top = g->bio_top[b], sub = g->bio_sub[b], sdep = maxi(1, g->bio_depth[b]);
            bool beach = h <= g->sea + 1;
            if (beach) { top = g->sand_id; sub = g->sand_id; sdep = 3; }
            if (g->snow_id && h >= g->snow_z) top = g->snow_id;
            bool entr = g->entrance > 0 && blk_noise(x, y, 0, sd ^ 0xE47Eu, 16) > g->entrance;
            for (int z = 0; z <= h; z++) {
                int depth = h - z, id;
                if (z == 0) { W.blk[CI(x, y, z)] = (uint8_t)g->bed_id; continue; }
                if (depth == 0) id = top;
                else if (depth <= sdep) id = sub;
                else if (beach && depth <= sdep + 2 && g->sandstone_id) id = g->sandstone_id;
                else id = z <= g->deep_z ? g->deep_id : g->stone_id;
                // Höhlen
                bool shallow_sea = h < g->sea + 2 && depth < 5;
                if (!shallow_sea && z > 1 && (depth >= g->cave_min || (entr && h > g->sea + 2))) {
                    bool hole = false;
                    if (g->cave_w > 0) {
                        int32_t n1 = blk_noise(x, y, z * 2, sd ^ 0xCA1Eu, maxi(2, g->cave_scale));
                        if (absi32(n1 - 32768) < g->cave_w) {
                            int32_t n2 = blk_noise(x + 5003, y - 7001, z * 2, sd ^ 0xCA2Eu, maxi(2, g->cave_scale));
                            hole = absi32(n2 - 32768) < g->cave_w;
                        }
                    }
                    if (!hole && g->hall_thresh > 0 && z <= g->hall_zmax && depth >= g->cave_min)
                        hole = blk_noise(x, y, z * 2, sd ^ 0xCA3Eu, maxi(2, g->hall_scale)) > g->hall_thresh;
                    if (hole) id = z <= g->lava_z ? g->lava_id : 0;
                }
                W.blk[CI(x, y, z)] = (uint8_t)id;
            }
            for (int z = h + 1; z <= g->sea && z < H; z++) W.blk[CI(x, y, z)] = (uint8_t)g->sea_id;
        }
    // Erzadern: je 16×16-Säulenstück 'per' Adern mit 'size' Zellen (Zufallsweg), nur in Stein
    for (int o = 0; o < g->n_ore; o++) {
        int zr = maxi(1, g->ore_zmax[o] - g->ore_zmin[o] + 1);
        for (int cy = 0; cy < (W.d + 15) / 16; cy++)
            for (int cx = 0; cx < (W.w + 15) / 16; cx++)
                for (int i = 0; i < g->ore_per[o]; i++) {
                    uint32_t hs = blk_hash(cx, cy, i * 16 + o, sd ^ 0x0E5Au);
                    int x = cx * 16 + (int)(hs & 15), y = cy * 16 + (int)(hs >> 4 & 15);
                    int z = g->ore_zmin[o] + (int)((hs >> 8) % (uint32_t)zr);
                    for (int k = 0; k < g->ore_size[o]; k++) {
                        if (inside(x, y, z)) {
                            int c = CI(x, y, z), cur = W.blk[c];
                            if (cur == g->stone_id || cur == g->deep_id) W.blk[c] = (uint8_t)g->ore_id[o];
                        }
                        uint32_t st = blk_hash(x, y, z * 31 + k, sd ^ 0x57E9u) % 6;
                        x += DX6[st]; y += DY6[st]; z += DZ6[st];
                    }
                }
    }
    recount();
    W.light_stale = true;
}

int blk_biome(int x, int y) { return W.bio && (unsigned)x < (unsigned)W.w && (unsigned)y < (unsigned)W.d ? W.bio[y * W.w + x] : 0; }
int blk_coltop(int x, int y) { return W.top && (unsigned)x < (unsigned)W.w && (unsigned)y < (unsigned)W.d ? W.top[y * W.w + x] - 1 : -1; }

void blk_reveal(int cx, int cy, int r) {
    if (!W.seen) return;
    for (int y = maxi(0, cy - r); y <= mini(W.d - 1, cy + r); y++)
        for (int x = maxi(0, cx - r); x <= mini(W.w - 1, cx + r); x++)
            if ((x - cx) * (x - cx) + (y - cy) * (y - cy) <= r * r) W.seen[y * W.w + x] = 1;
}

// Karte von oben in den Bildschirm: Farbe = Mittelfarbe des obersten Blocks, Höhe hellt auf, Hangschatten von NW.
// zoom = Blöcke pro Pixel. seen_only: Unerkundetes als Papier. round: Kreis. sea: Meereshöhe (Helligkeits-Null).
// Farbe einer Kartenzelle (Draufsicht: oberster Block, Höhe und Hang schattiert)
// Zwischengespeichert in MAPC (ungültig bei Blockänderung der Spalte oder des Hang-Nachbarn, neuer Welt, neuem Typ)
static uint32_t map_cell(int wx, int wy, bool seen_only, int sea) {
    if ((unsigned)wx >= (unsigned)W.w || (unsigned)wy >= (unsigned)W.d) return 0xe8f0ff;
    if (seen_only && !W.seen[wy * W.w + wx]) return ((wx ^ wy) & 1) ? 0xefe2c4 : 0xf6ead0;
    if (!MAPC || mapc_sea != sea) {
        if (!MAPC) MAPC = malloc(sizeof(uint32_t) * (size_t)W.w * (size_t)W.d);
        if (MAPC) memset(MAPC, 0xFF, sizeof(uint32_t) * (size_t)W.w * (size_t)W.d);
        mapc_sea = sea;
    }
    uint32_t *mc = MAPC ? &MAPC[wy * W.w + wx] : NULL;
    if (mc && *mc != ~0u) return *mc;
    uint32_t out;
    int t = W.top[wy * W.w + wx] - 1;
    if (t < 0) out = 0xe8f0ff;
    else {
        int id = W.blk[CI(wx, wy, t)];
        uint32_t col = T[id].rgb ? T[id].rgb : tile_avg(T[id].tile[0]);
        int tn = (wx > 0 && wy > 0) ? W.top[(wy - 1) * W.w + wx - 1] - 1 : t;
        int k = 214 + (t - sea) * 3 + (t - tn) * 16;
        out = mul1(col, (uint32_t)clampi(k, 140, 256));
    }
    if (mc) *mc = out;
    return out;
}

void blk_map(int sx, int sy, int w, int h, float cx, float cy, float zoom, bool seen_only, bool round, int alpha, int sea) {
    if (!W.blk || w <= 0 || h <= 0) return;
    alpha = clampi(alpha, 0, 256);
    const float r2 = (w * 0.5f) * (w * 0.5f);
    // Zeilenfarben einmal je Kartenzeile (HD: zoom < 1, dieselbe Zelle deckt mehrere Bildpunkte und Zeilen)
    static uint32_t rc[DG_W];
    int rc_wy = 0;
    bool rc_ok = false;
    if (w > DG_W) w = DG_W;
    for (int py = 0; py < h; py++) {
        int oy = sy + py;
        if (oy < 0 || oy >= DG_H) continue;
        int wy = (int)floorf(cy + (py - h * 0.5f + 0.5f) * zoom);
        if (!rc_ok || wy != rc_wy) {
            int lx = 0;
            uint32_t lc = 0;
            bool lok = false;
            for (int px = 0; px < w; px++) {
                int wx = (int)floorf(cx + (px - w * 0.5f + 0.5f) * zoom);
                if (!lok || wx != lx) { lc = map_cell(wx, wy, seen_only, sea); lx = wx; lok = true; }
                rc[px] = lc;
            }
            rc_wy = wy; rc_ok = true;
        }
        for (int px = 0; px < w; px++) {
            int ox = sx + px;
            if (ox < 0 || ox >= DG_W) continue;
            if (round) {
                float ddx = px - w * 0.5f + 0.5f, ddy = (py - h * 0.5f + 0.5f) * w / (float)h;
                if (ddx * ddx + ddy * ddy > r2) continue;
            }
            uint32_t col = rc[px];
            uint32_t *d = dg_fb + oy * DG_W + ox;
            *d = alpha >= 256 ? col : mix(*d, col, alpha);
        }
    }
}

// Grabend erreichbar: BFS über Luft und Blöcke mit Härte <= max_hard (6er-Nachbarschaft)
bool blk_reach(int x0, int y0, int z0, int x1, int y1, int z1, int max_hard) {
    if (!inside(x0, y0, z0) || !inside(x1, y1, z1)) return false;
    int head = 0, tail = 0, n_marked = 0;
    bool found = false;
    W.qa[tail++] = PK(x0, y0, z0);
    W.mark[CI(x0, y0, z0)] = 1;
    while (head < tail) {
        uint32_t p = W.qa[head++];
        int x = PX(p), y = PY(p), z = PZ(p);
        if (x == x1 && y == y1 && z == z1) { found = true; break; }
        for (int k = 0; k < 6; k++) {
            int nx = x + DX6[k], ny = y + DY6[k], nz = z + DZ6[k];
            if (!inside(nx, ny, nz)) continue;
            int c = CI(nx, ny, nz), id = W.blk[c];
            if (W.mark[c] || (id && T[id].hardness > max_hard)) continue;
            if (tail >= W.qcap) continue;  // Puffer voll: Rest gilt als unerreichbar
            W.mark[c] = 1;
            W.qa[tail++] = PK(nx, ny, nz);
        }
    }
    n_marked = tail;
    for (int i = 0; i < n_marked; i++) W.mark[CI(PX(W.qa[i]), PY(W.qa[i]), PZ(W.qa[i]))] = 0;
    return found;
}

// =====================================================================================================
// Anfragen und Physik
// =====================================================================================================
static bool cast_solid_only;  // blk.cast(..., true): nicht feste Blöcke (Milch, Marmelade) durchschauen
bool blk_cast(float ox, float oy, float oz, float dx, float dy, float dz, float maxd, blk_hit *h) {
    if (!W.blk) return false;
    float len = sqrtf(dx * dx + dy * dy + dz * dz);
    if (!(len > 1e-6f)) return false;
    dx /= len; dy /= len; dz /= len;
    int x = (int)floorf(ox), y = (int)floorf(oy), z = (int)floorf(oz);
    int sx = dx < 0 ? -1 : 1, sy = dy < 0 ? -1 : 1, sz = dz < 0 ? -1 : 1;
    float tdx = fabsf(dx) > 1e-9f ? 1.0f / fabsf(dx) : 1e30f, tdy = fabsf(dy) > 1e-9f ? 1.0f / fabsf(dy) : 1e30f,
          tdz = fabsf(dz) > 1e-9f ? 1.0f / fabsf(dz) : 1e30f;
    float tx = (sx > 0 ? x + 1 - ox : ox - x) * tdx, ty = (sy > 0 ? y + 1 - oy : oy - y) * tdy,
          tz = (sz > 0 ? z + 1 - oz : oz - z) * tdz;
    float t = 0;
    int face = 0, px = x, py = y, pz = z;
    for (int i = 0; i < 1024 && t <= maxd; i++) {
        int id = idat(x, y, z);
        if (id > 0 && (!cast_solid_only || (TFL[id] & BLK_SOLID))) {
            h->x = x; h->y = y; h->z = z; h->id = id; h->face = face; h->px = px; h->py = py; h->pz = pz; h->dist = t;
            return true;
        }
        px = x; py = y; pz = z;
        if (tx < ty && tx < tz) { x += sx; t = tx; tx += tdx; face = sx > 0 ? 3 : 2; }
        else if (ty < tz) { y += sy; t = ty; ty += tdy; face = sy > 0 ? 5 : 4; }
        else { z += sz; t = tz; tz += tdz; face = sz > 0 ? 1 : 0; }
        // weit außerhalb der Welt: Schluss
        if ((x < -1 && sx < 0) || (y < -1 && sy < 0) || (z < -1 && sz < 0) || (x > W.w && sx > 0) ||
            (y > W.d && sy > 0) || (z > W.h && sz > 0)) break;
    }
    return false;
}

// Die bewegte Achse wird exakt geprüft, die beiden anderen erst ab 1 mm Überlappung: Sonst entscheidet Float-Rauschen
// (56.3f - 0.3f) darüber, ob ein Kasten, der an einer Wand anliegt, in ihr steckt – dann bremst die Wand auch seitlich
// und nach unten, und man klebt an ihr fest.
#define BOX_EPS 1e-3f
static bool solid_box(float x0, float y0, float z0, float x1, float y1, float z1, int axis) {
    float ex = axis == 0 ? 0 : BOX_EPS, ey = axis == 1 ? 0 : BOX_EPS, ez = axis == 2 ? 0 : BOX_EPS;
    for (int z = (int)floorf(z0 + ez); z <= (int)floorf(z1 - fmaxf(ez, 1e-4f)); z++)
        for (int y = (int)floorf(y0 + ey); y <= (int)floorf(y1 - fmaxf(ey, 1e-4f)); y++)
            for (int x = (int)floorf(x0 + ex); x <= (int)floorf(x1 - fmaxf(ex, 1e-4f)); x++) {
                int id = idat(x, y, z);
                if (id && (TFL[id] & BLK_SOLID)) return true;
            }
    return false;
}

// AABB (Mitte x,y, Boden z, Halbbreite hw, Höhe h) achsenweise gegen das Gitter: erst z, dann x, dann y.
int blk_move(float *x, float *y, float *z, float hw, float h, float dx, float dy, float dz) {
    int fl = 0;
    float px = *x, py = *y, pz = *z;
    int steps = (int)ceilf(fmaxf(fmaxf(fabsf(dx), fabsf(dy)), fabsf(dz)) / 0.45f);
    if (steps < 1) steps = 1;
    if (steps > 64) steps = 64;
    float sx = dx / steps, sy = dy / steps, sz = dz / steps;
    for (int i = 0; i < steps; i++) {
        if (sz != 0) {
            float nz = pz + sz;
            if (solid_box(px - hw, py - hw, nz, px + hw, py + hw, nz + h, 2)) {
                if (sz < 0) { nz = floorf(pz + sz) + 1; fl |= 1; if (nz > pz) nz = pz; }
                else { nz = floorf(pz + h + sz) - h; fl |= 2; if (nz < pz) nz = pz; }
                sz = 0;
            }
            pz = nz;
        }
        if (sx != 0) {
            float nx = px + sx;
            if (solid_box(nx - hw, py - hw, pz, nx + hw, py + hw, pz + h, 0)) {
                nx = sx < 0 ? floorf(nx - hw) + 1 + hw + 1e-4f : floorf(nx + hw) - hw - 1e-4f;
                if ((sx < 0 && nx > px) || (sx > 0 && nx < px)) nx = px;
                fl |= 4; sx = 0;
            }
            px = nx;
        }
        if (sy != 0) {
            float ny = py + sy;
            if (solid_box(px - hw, ny - hw, pz, px + hw, ny + hw, pz + h, 1)) {
                ny = sy < 0 ? floorf(ny - hw) + 1 + hw + 1e-4f : floorf(ny + hw) - hw - 1e-4f;
                if ((sy < 0 && ny > py) || (sy > 0 && ny < py)) ny = py;
                fl |= 4; sy = 0;
            }
            py = ny;
        }
    }
    *x = px; *y = py; *z = pz;
    return fl;
}

int blk_group(int x, int y, int z, int max, int *out) {
    if (!inside(x, y, z)) return 0;
    int id = W.blk[CI(x, y, z)];
    if (!id) return 0;
    if (max < 1) max = 1;
    if (max > 4096) max = 4096;
    int head = 0, tail = 0;
    W.qa[tail++] = PK(x, y, z);
    W.mark[CI(x, y, z)] = 1;
    while (head < tail && tail < max) {
        uint32_t p = W.qa[head++];
        for (int k = 0; k < 6 && tail < max; k++) {
            int nx = PX(p) + DX6[k], ny = PY(p) + DY6[k], nz = PZ(p) + DZ6[k];
            if (!inside(nx, ny, nz)) continue;
            int c = CI(nx, ny, nz);
            if (W.mark[c] || W.blk[c] != id) continue;
            W.mark[c] = 1;
            W.qa[tail++] = PK(nx, ny, nz);
        }
    }
    for (int i = 0; i < tail; i++) {
        uint32_t p = W.qa[i];
        W.mark[CI(PX(p), PY(p), PZ(p))] = 0;
        if (out) { out[i * 3] = PX(p); out[i * 3 + 1] = PY(p); out[i * 3 + 2] = PZ(p); }
    }
    return tail;
}

int blk_ztop(int x, int y, int zfrom) {
    if ((unsigned)x >= (unsigned)W.w || (unsigned)y >= (unsigned)W.d) return -1;
    for (int z = mini(zfrom, W.h - 1); z >= 0; z--) {
        int id = W.blk[CI(x, y, z)];
        if (id && (TFL[id] & BLK_SOLID)) return z;
    }
    return -1;
}

// Fallblöcke: Kandidat -> Wackeln (wobble Ticks) -> alle fall Ticks eine Zelle tiefer -> Landen.
// Ereignisse: 0 = wobble, 1 = fall (neue Zelle), 2 = land, 3 = lost (aus der Welt)
int blk_step(int *ev, int max_ev, int wobble, int fall) {
    int n = 0;
    if (!W.blk) return 0;
#define EV(k, X, Y, Z, I) do { if (n < max_ev) { ev[n*5] = k; ev[n*5+1] = X; ev[n*5+2] = Y; ev[n*5+3] = Z; ev[n*5+4] = I; n++; } } while (0)
    // Kandidaten prüfen
    int nc = W.cand_n;
    W.cand_n = 0;
    for (int i = 0; i < nc; i++) {
        uint32_t p = W.cand[i];
        int x = PX(p), y = PY(p), z = PZ(p), wob = (int)(p >> 24);
        if (!inside(x, y, z)) continue;
        int id = W.blk[CI(x, y, z)];
        if (!(TFL[id] & BLK_FALL)) continue;
        if (z > 0 && (TFL[W.blk[CI(x, y, z - 1)]] & BLK_SOLID)) continue;
        bool dup = false;
        for (int k = 0; k < W.fall_n; k++)
            if (W.fall[k].x == x && W.fall[k].y == y && W.fall[k].z == z) { dup = true; break; }
        if (dup || W.fall_n >= MAX_FALL) continue;
        int w = wob == 255 ? wobble : wob;  // 255 = Standard-Wackeln
        W.fall[W.fall_n].x = x; W.fall[W.fall_n].y = y; W.fall[W.fall_n].z = z; W.fall[W.fall_n].id = id;
        W.fall[W.fall_n].state = w > 0 ? 0 : 1; W.fall[W.fall_n].timer = w > 0 ? w : 1;
        W.fall_n++;
        if (w > 0) EV(0, x, y, z, id);
    }
    // Bewegen (von unten nach oben, damit Stapel zusammen fallen)
    for (int pass = 0; pass < W.fall_n; pass++) {
        int best = -1;
        for (int k = 0; k < W.fall_n; k++)
            if (W.fall[k].state >= 0 && (best < 0 || W.fall[k].z < W.fall[best].z)) best = k;
        if (best < 0) break;
        faller *f = &W.fall[best];
        f->state = f->state == 0 ? -1 : -2;  // markiert als bearbeitet (−1 wackelt, −2 fällt)
        if (!inside(f->x, f->y, f->z) || W.blk[CI(f->x, f->y, f->z)] != f->id) { f->state = -9; continue; }
        if (--f->timer > 0) continue;
        if (f->state == -1) { f->state = -2; f->timer = 1; }
        if (f->z == 0) {
            W.cand_wobble = 0; blk_set(f->x, f->y, f->z, 0); W.cand_wobble = 255;
            EV(3, f->x, f->y, f->z, f->id);
            f->state = -9;
            continue;
        }
        int below = W.blk[CI(f->x, f->y, f->z - 1)];
        if (TFL[below] & BLK_SOLID) { EV(2, f->x, f->y, f->z, f->id); f->state = -9; continue; }
        W.cand_wobble = 0;                       // der Block darüber fällt ohne Wackeln mit
        blk_set(f->x, f->y, f->z, 0);
        f->z--;
        W.cand_wobble = -1;                      // der fallende Block selbst ist schon unterwegs
        blk_set(f->x, f->y, f->z, f->id);
        W.cand_wobble = 255;
        f->timer = maxi(1, fall);
        EV(1, f->x, f->y, f->z, f->id);
    }
    // aufräumen, Zustände zurück
    int m = 0;
    for (int k = 0; k < W.fall_n; k++) {
        if (W.fall[k].state == -9) continue;
        W.fall[m] = W.fall[k];
        W.fall[m].state = W.fall[m].state == -1 ? 0 : 1;
        m++;
    }
    W.fall_n = m;
#undef EV
    return n;
}

// =====================================================================================================
// Darstellung
// =====================================================================================================
static uint16_t ZB[DG_W * DG_H];                       // Tiefe 1/256 Block (planar), Vollbild
static uint32_t CB2[(DG_W / 2) * (DG_H / 2)];          // Zwischenpuffer für res 2
static uint16_t ZB2[(DG_W / 2) * (DG_H / 2)];
static uint32_t KEEPC[DG_W * DG_H];
static uint16_t KEEPZ[DG_W * DG_H];
static uint8_t OM[DG_W * (DG_H + 1)];                  // Umrissmaske
static const uint32_t AXMASK[3] = {0xFFu, 0xFF00u, 0x3F0000u};  // Achse -> Bits in PK
static uint8_t OB[GW * GH];                            // Grobblöcke mit gemischten Ecken (Umriss möglich)
static bool keep_valid;

// HD-Modus: Bildpixel je Lua-Koordinate (dg_k), nur wenn dg_fb die Welt-Puffergröße hat (sonst Grundauflösung wie
// bisher: Spiel in gfx.screen(640, 480) ohne gfx.lores)
static inline int blk_k(void) { return dg_w == DG_W && dg_k > 1 ? dg_k : 1; }

static uint32_t *OC;  // Ziel der Welt (intern)
static uint16_t *OZ;
static int OW;

typedef struct { uint32_t key, pk; int32_t t; } smp;  // key: 0 Himmel, 1 Nebel, sonst 2 + Fläche; pk = Zelle
static smp SM[GW * GH];

static struct {
    float ox, oy, oz;
    float fx, fy, fz, rx, ry, rz, ux, uy, uz;
    float focal, cxs, cys;
    float d0[3], ddx[3], ddy[3];            // Strahl(ix, iy) = d0 + ix·ddx + iy·ddy (interne Pixel)
    int res, rw, rh, iy0, iy1, y0, y1, nsx, nsy, nbx, nby, bs, bsh;
    float dist, fogstart;
    int fogs8, fogk;                         // Nebel: Beginn (1/256 Block), Steigung (Q16)
    uint32_t fog;
    bool bg, ao, exact;
    // Schnitt
    bool cut;
    float cutx, cuty, cutr2, sgx, sgy, sgz, sginv, sgmax, ray2, cfx, cfy, cfront, cutr;
    int cutz_above, ray_zmin;
    int mip_t8;
    float ripk;                              // Rip-Map: 1 / (Texel je Pixel, ab denen gemittelt wird)²
    bool ripblend;                           // Rip-Stufen stufenlos überblenden (sonst nächste Stufe)
    uint32_t skyrow[DG_H];
    int lk[256];                             // Licht-LUT: (Sonne<<4|Lampe) -> Helligkeit 0..256
    int ff[6];                               // Flächenfaktoren 0..256
    int cutk;                                // Schnittflächen-Helligkeit (ohne Flächenfaktor)
    uint32_t frame, lutep;
    bool ao_last;
    float bbf[6];
    uint32_t outline; int outline_a;
    int ol_far0, ol_far1;                    // Umriss: voll bis ol_far0, aus ab ol_far1 (1/256 Block)
    int pk, olw;                             // HD: Bildpixel je Lua-Pixel (blk_k) · Umrissbreite in internen Pixeln
    int ghost_a, tick;
    int skip;                                // Flüssigkeit, in der die Kamera steckt: wie Luft behandeln
    bool fogsky;                             // Nebelfarbe = Himmelsfarbe der Zeile (Ferngelände verschwindet nahtlos)
    bool valid;
} C;

// --- Projektion (Vollbild-Pixel) ---------------------------------------------------------------------
static inline void to_cam(float x, float y, float z, float *f, float *r, float *u) {
    float dx = x - C.ox, dy = y - C.oy, dz = z - C.oz;
    *f = dx * C.fx + dy * C.fy + dz * C.fz;
    *r = dx * C.rx + dy * C.ry + dz * C.rz;
    *u = dx * C.ux + dy * C.uy + dz * C.uz;
}

static const int FAX[6] = {2, 2, 0, 0, 1, 1}, FSG[6] = {1, -1, 1, -1, 1, -1};
static const int UAX[6] = {0, 0, 1, 1, 0, 0}, VAX[6] = {1, 1, 2, 2, 2, 2};

// Flächen-Cache pro Thread: (Zelle, Fläche) -> sichtbar?/Schnittfläche/Kachel (pro Bild bzw. Epoche) und das
// 4×4-Lichtraster (gültig, bis sich Blöcke oder Licht-LUT ändern)
typedef struct {
    uint32_t key, lep, gep, bep, vtag;  // LUT-, Welt- und Brick-Epoche; vtag: Bild der Sichtprüfung (mit Schnitt)
    uint8_t ok, fcut, tile, id, kvalid, cut;  // cut: Aussparungs-Block (Laub, Glas): Alphatest beim Füllen
    uint16_t K[16];               // Helligkeit je 4×4-Texelgruppe (0..256)
} fentry;
typedef struct {
    fentry fc[KC_N];
    int rays, fills, px, pone, pmulti, pgen, kmiss, kflip;
} tstate;
#define NT 4   // Thread-Zustände: bis zu 4 Kerne (RG35XX: 4× A53); weniger Kerne arbeiten die Zustände nacheinander ab
static tstate TS[NT];

// --- Schnittansicht ---------------------------------------------------------------------------------
static inline bool in_cut(int x, int y, int z) {
    float dx = x + 0.5f - C.cutx, dy = y + 0.5f - C.cuty;
    if (z >= C.cutz_above) {
        if (dx * dx + dy * dy < C.cutr2) return true;
        // Schlüsselloch: Gang von der Figur zur Kamera (Breite 2r), damit nichts Vorderes die Sicht verdeckt
        float along = dx * C.cfx + dy * C.cfy, side = dx * C.cfy - dy * C.cfx;
        if (along < 0 && along > -C.cfront && side * side < C.cutr2) return true;
    }
    if (C.ray2 > 0 && z >= C.ray_zmin) {
        float px = x + 0.5f - C.ox, py = y + 0.5f - C.oy, pz = z + 0.5f - C.oz;
        float s = (px * C.sgx + py * C.sgy + pz * C.sgz) * C.sginv;
        if (s > 0 && s < C.sgmax) {
            float qx = px - s * C.sgx, qy = py - s * C.sgy, qz = pz - s * C.sgz;
            if (qx * qx + qy * qy + qz * qz < C.ray2) return true;
        }
    }
    return false;
}

// --- Licht pro Fläche: 4×4-Raster (Texelgruppen) aus Eckenlicht und AO -----------------------------------
static inline int lit_at(int x, int y, int z) { return inside(x, y, z) ? W.lit[CI(x, y, z)] : 0xF0; }
static inline bool occ_at(int x, int y, int z) { return inside(x, y, z) && opaque_id(W.blk[CI(x, y, z)]); }

static void face_k(int x, int y, int z, int face, bool fcut, uint16_t *K) {
    int id = W.blk[CI(x, y, z)];
    int f = C.ff[face];
    if (TEM[id]) {  // Leuchtblock: voll hell
        for (int i = 0; i < 16; i++) K[i] = 256;
        return;
    }
    if (fcut) {  // Schnittfläche
        uint16_t k = (uint16_t)(C.cutk * f >> 8);
        for (int i = 0; i < 16; i++) K[i] = k;
        return;
    }
    int c[3] = {x, y, z};
    c[FAX[face]] += FSG[face];
    int L0 = lit_at(c[0], c[1], c[2]);
    if (!C.ao) {
        uint16_t k = (uint16_t)(C.lk[L0] * f >> 8);
        for (int i = 0; i < 16; i++) K[i] = k;
        return;
    }
    static const int AOF[4] = {140, 178, 218, 256};
    static const int RCP[5] = {0, 65536, 32768, 21846, 16384};
    int ua = UAX[face], va = VAX[face];
    int ck[4];  // Ecken (u,v) = (0,0), (1,0), (0,1), (1,1)
    for (int k = 0; k < 4; k++) {
        int du = (k & 1) ? 1 : -1, dv = (k & 2) ? 1 : -1;
        int s1[3] = {c[0], c[1], c[2]}, s2[3] = {c[0], c[1], c[2]}, cc[3] = {c[0], c[1], c[2]};
        s1[ua] += du; s2[va] += dv; cc[ua] += du; cc[va] += dv;
        bool o1 = occ_at(s1[0], s1[1], s1[2]), o2 = occ_at(s2[0], s2[1], s2[2]), oc = occ_at(cc[0], cc[1], cc[2]);
        int ao = (o1 && o2) ? 0 : 3 - (o1 + o2 + oc);
        int l = C.lk[L0], n = 1;  // weiches Licht: Mittel der freien Nachbarn
        if (!o1) { l += C.lk[lit_at(s1[0], s1[1], s1[2])]; n++; }
        if (!o2) { l += C.lk[lit_at(s2[0], s2[1], s2[2])]; n++; }
        if (!oc && !(o1 && o2)) { l += C.lk[lit_at(cc[0], cc[1], cc[2])]; n++; }
        ck[k] = (l * RCP[n] >> 16) * (AOF[ao] * f >> 8) >> 8;
    }
    bool side = FAX[face] != 2;
    for (int gy = 0; gy < 4; gy++)
        for (int gx = 0; gx < 4; gx++) {
            int wu = gx * 2 + 1, wv = side ? 7 - gy * 2 : gy * 2 + 1;  // Achtel
            int w00 = (8 - wu) * (8 - wv), w10 = wu * (8 - wv), w01 = (8 - wu) * wv, w11 = wu * wv;
            K[gy * 4 + gx] = (uint16_t)clampi((ck[0] * w00 + ck[1] * w10 + ck[2] * w01 + ck[3] * w11) >> 6, 0, 256);
        }
}

// Sichtbarkeit einer Fläche: Block sichtbar (keine Aussparung), nicht weggeschnitten, Zelle davor frei
// (Luft oder weggeschnitten -> Schnittfläche)
static inline void face_vis(fentry *e, int x, int y, int z, int face) {
    int id = W.blk[CI(x, y, z)];
    e->id = (uint8_t)id;
    e->tile = T[id].tile[face];
    e->fcut = 0;
    e->cut = (TFL[id] & BLK_CUTOUT) != 0;
    bool ok = id && id != C.skip && !(C.cut && in_cut(x, y, z));
    if (ok) {
        int f[3] = {x, y, z};
        f[FAX[face]] += FSG[face];
        int nid = inside(f[0], f[1], f[2]) ? W.blk[CI(f[0], f[1], f[2])] : 0;
        if (nid && nid != C.skip) {
            if (C.cut && in_cut(f[0], f[1], f[2])) e->fcut = 1; else ok = false;
        }
    }
    e->ok = ok;
}

// force: Licht auch für unsichtbare Flächen (Strahltreffer durch Glas o. Ä.)
static inline const fentry *fget(tstate *ts, int x, int y, int z, int face, bool force) {
    uint32_t key = (uint32_t)CI(x, y, z) << 3 | (uint32_t)face;
    uint32_t slot = ((key * 2654435761u) >> (32 - KC_BITS)) & ~1u;
    fentry *e = &ts->fc[slot];
    if (e->key != key) {
        fentry *e2 = e + 1;
        if (e2->key == key) e = e2;
        else {
            if ((ts->kflip ^= 1)) e = e2;
            e->key = key; e->lep = 0xFFFFFFFFu;
        }
    }
    int f[3] = {x, y, z};
    f[FAX[face]] += FSG[face];
    uint32_t be = inside(f[0], f[1], f[2]) ? W.bep[BI(f[0], f[1], f[2])] : W.bep[BI(x, y, z)];
    bool fresh = e->lep == C.lutep && e->gep == W.gep && e->bep == be;
    uint32_t vtag = C.cut || C.skip ? C.frame | 1u : 0u;
    if (!fresh || e->vtag != vtag) {  // Sichtbarkeit neu (Welt geändert oder Schnitt aktiv)
        uint8_t oc = e->fcut;
        face_vis(e, x, y, z, face);
        e->vtag = vtag;
        if (!fresh || oc != e->fcut) e->kvalid = 0;
        e->lep = C.lutep; e->gep = W.gep; e->bep = be;
    }
    if ((e->ok || force) && !e->kvalid) {
        face_k(x, y, z, face, e->fcut, e->K);
        e->kvalid = 1;
        ts->kmiss++;
    }
    return e;
}

// --- Strahl ------------------------------------------------------------------------------------------
typedef struct { int x, y, z, face, id; bool fcut; int32_t t; float u, v; } thit;

// 0 = Himmel (Box verlassen/verfehlt), 1 = Nebel (weiter als dist), 2 = Treffer
#ifdef BLK_STATS
long st_cell, st_brick, st_rays; int st_mark;
#endif
static bool dbg_mark;
static int trace(float dx, float dy, float dz, float tstart, thit *h) {
#ifdef BLK_STATS
    st_rays++;
#endif
    const float ox = C.ox, oy = C.oy, oz = C.oz;
    // winzige Komponenten anheben: keine Sonderfälle, 1/d bleibt endlich
    if (dx > -1e-6f && dx < 1e-6f) dx = dx < 0 ? -1e-6f : 1e-6f;
    if (dy > -1e-6f && dy < 1e-6f) dy = dy < 0 ? -1e-6f : 1e-6f;
    if (dz > -1e-6f && dz < 1e-6f) dz = dz < 0 ? -1e-6f : 1e-6f;
    const float ix = 1.0f / dx, iy = 1.0f / dy, iz = 1.0f / dz;
    float t0 = tstart, t1 = 1e30f;
    int eax = 2;
#define SLAB(o, inv, lo, hi, ax)                                                          \
    {                                                                                     \
        float ta_ = (lo - o) * inv, tb_ = (hi - o) * inv;                                 \
        if (ta_ > tb_) { float s_ = ta_; ta_ = tb_; tb_ = s_; }                           \
        if (ta_ > t0) { t0 = ta_; eax = ax; }                                             \
        if (tb_ < t1) t1 = tb_;                                                           \
    }
    SLAB(ox, ix, C.bbf[0], C.bbf[3], 0)
    SLAB(oy, iy, C.bbf[1], C.bbf[4], 1)
    SLAB(oz, iz, C.bbf[2], C.bbf[5], 2)
#undef SLAB
    if (t1 <= t0) return 0;
    int miss = 0;
    if (t1 > C.dist) { t1 = C.dist; miss = 1; }
    if (t0 >= t1) return 1;
    float te = t0 + 1e-4f;
    int x = clampi((int)(ox + dx * te), (int)C.bbf[0], (int)C.bbf[3] - 1);  // in der Box: >= 0, also (int) = floor
    int y = clampi((int)(oy + dy * te), (int)C.bbf[1], (int)C.bbf[4] - 1);
    int z = clampi((int)(oz + dz * te), (int)C.bbf[2], (int)C.bbf[5] - 1);
    const int sx = dx < 0 ? -1 : 1, sy = dy < 0 ? -1 : 1, sz = dz < 0 ? -1 : 1;
    const float ax = fabsf(ix), ay = fabsf(iy), az = fabsf(iz);  // |1/d|
    const int32_t BIG = 1 << 30, DMAX = 1 << 24;
    const float fQB = (float)QB, fBIG = (float)BIG;
    const int32_t ddx = ax < 256.0f ? (int32_t)(ax * fQB) : DMAX;
    const int32_t ddy = ay < 256.0f ? (int32_t)(ay * fQB) : DMAX;
    const int32_t ddz = az < 256.0f ? (int32_t)(az * fQB) : DMAX;
    float fx_ = (sx > 0 ? x + 1 - ox : ox - x) * ax * fQB, fy_ = (sy > 0 ? y + 1 - oy : oy - y) * ay * fQB,
          fz_ = (sz > 0 ? z + 1 - oz : oz - z) * az * fQB;
    int32_t tx = fx_ < fBIG ? (int32_t)fx_ : BIG, ty = fy_ < fBIG ? (int32_t)fy_ : BIG, tz = fz_ < fBIG ? (int32_t)fz_ : BIG;
    int32_t t = (int32_t)(t0 * QB);
    const int32_t T1 = (int32_t)(t1 * QB);
    int axis = eax;
    bool fcut = false;
    const uint8_t *B = W.blk, *BO = W.bocc;
    const bool cut = C.cut;
    if (!(t0 > tstart + 1e-3f || tstart <= 0) && B[CI(x, y, z)] && B[CI(x, y, z)] != C.skip)
        return trace(dx, dy, dz, 0, h);  // Startpunkt liegt in einem Block: sicherheitshalber ganz
    // Zellindex fortschreiben statt neu berechnen: innerhalb eines Bricks ±1/±4/±16, beim Übertritt Brick-Sprung
    const int wx = sx > 0 ? 0 : 3, wy = sy > 0 ? 0 : 3, wz = sz > 0 ? 0 : 3;
    const int bxs = W.bx * 64, bxys = W.bx * W.by * 64;
    const int ixn = sx, ixw = sx * 61, iyn = sy * 4, iyw = sy * (bxs - 12), izn = sz * 16, izw = sz * (bxys - 48);
    const unsigned uw = (unsigned)W.w, ud = (unsigned)W.d, uh = (unsigned)W.h;
    int ci = CI(x, y, z);
    for (;;) {
#ifdef BLK_STATS
        if (BO[ci >> 6] & 1) st_cell++; else st_brick++;
#endif
        if (BO[ci >> 6] & 1) {
            int id = B[ci];
            if (id && id != C.skip) {
                if (cut && in_cut(x, y, z)) {
                    fcut = true;
                } else {
                    int face = axis == 0 ? (sx > 0 ? 3 : 2) : axis == 1 ? (sy > 0 ? 5 : 4) : (sz > 0 ? 1 : 0);
                    float th = t * (1.0f / QB);
                    float u, v;
                    if (axis == 2) { u = ox + dx * th; v = oy + dy * th; }
                    else if (axis == 0) { u = oy + dy * th; v = oz + dz * th; }
                    else { u = ox + dx * th; v = oz + dz * th; }
                    bool ok = true;
                    if (TFL[id] & BLK_CUTOUT) {  // Loch im Texel? weiter
                        int cu = axis == 1 || axis == 2 ? x : y, cv = axis == 2 ? y : z;
                        int s = clampi((int)((u - cu) * 16), 0, 15), r = clampi((int)((v - cv) * 16), 0, 15);
                        if (axis != 2) r = 15 - r;
                        ok = (tx16(T[id].tile[face], r, s) >> 24) >= 128;
                    }
                    if (ok) {
                        h->x = x; h->y = y; h->z = z; h->face = face; h->id = id; h->fcut = fcut; h->t = t; h->u = u; h->v = v;
                        return 2;
                    }
                    fcut = false;
                }
            } else {
                fcut = false;
            }
            if (tx < ty) {
                if (tx < tz) {
                    x += sx; t = tx; tx += ddx; axis = 0;
                    if ((x & 3) == wx) { if ((unsigned)x >= uw) return miss; ci += ixw; } else ci += ixn;
                } else {
                    z += sz; t = tz; tz += ddz; axis = 2;
                    if ((z & 3) == wz) { if ((unsigned)z >= uh) return miss; ci += izw; } else ci += izn;
                }
            } else {
                if (ty < tz) {
                    y += sy; t = ty; ty += ddy; axis = 1;
                    if ((y & 3) == wy) { if ((unsigned)y >= ud) return miss; ci += iyw; } else ci += iyn;
                } else {
                    z += sz; t = tz; tz += ddz; axis = 2;
                    if ((z & 3) == wz) { if ((unsigned)z >= uh) return miss; ci += izw; } else ci += izn;
                }
            }
        } else {  // leerer Brick: in einem Zug zum Ausgang
            int32_t ex = tx + (sx > 0 ? 3 - (x & 3) : (x & 3)) * ddx;
            int32_t ey = ty + (sy > 0 ? 3 - (y & 3) : (y & 3)) * ddy;
            int32_t ez = tz + (sz > 0 ? 3 - (z & 3) : (z & 3)) * ddz;
            int32_t tm = ex < ey ? (ex < ez ? ex : ez) : (ey < ez ? ey : ez);
            while (tx <= tm) { x += sx; tx += ddx; }
            while (ty <= tm) { y += sy; ty += ddy; }
            while (tz <= tm) { z += sz; tz += ddz; }
            axis = tm == ex ? 0 : tm == ey ? 1 : 2;
            t = tm;
            fcut = false;
            if (t >= T1 || (unsigned)x >= uw || (unsigned)y >= ud || (unsigned)z >= uh) return miss;
            ci = CI(x, y, z);
            continue;
        }
        if (t >= T1) return miss;
    }
}

static inline int fog_of(int t8) {
    int f = (int)(((int64_t)(t8 - C.fogs8) * C.fogk) >> 16);
    return f < 0 ? 0 : f > 256 ? 256 : f;
}

// Stufe der Rip-Map je Richtung aus dem Fußabdruck des Pixels auf der Fläche (wie dg_vox.c): Ein Bildpixel-Schritt
// in der Tiefe t ist t·ddx bzw. t·ddy; entlang des Strahls d auf die Ebene geschoben (w − d·w_ax/d_ax) ergibt er die
// Texelschritte längs s und r. Bis 1 Texel je Pixel (C.ripk) bleibt eine Richtung bei vollen 16 Texeln, darüber
// wird nur diese Richtung gemittelt und zwischen den Stufen stufenlos übergeblendet: kein Moiré, keine Nähte
// zwischen den Stufen, quer und in der Nähe bleibt alles pixelscharf (Vergrößerung immer nächster Texel).
// Strahl und Füller rufen genau diese Funktion mit derselben Pixelrichtung auf – Flächen wechseln von Bild zu Bild
// zwischen beiden Wegen und müssen pixelgleich sein. Ergebnis: Stufe in 1/16 (0..64) für s | für r << 8.
static inline float rip_log2(float x) {  // wie fast_log2 in dg_vox.c
    union { float f; uint32_t u; } v = {x};
    float e = (float)((int)(v.u >> 23 & 255) - 127);
    v.u = (v.u & 0x007FFFFFu) | 0x3F800000u;
    float m = v.f;
    return e + (-0.34484843f * m + 2.02466578f) * m - 0.67487759f;
}
static inline int rip_q(float f2) {  // (Texel je Pixel)² -> Stufe in 1/16; NaN (Fläche genau von der Kante) -> Mittel
    if (!(f2 > 1.0f)) return f2 >= 0.0f ? 0 : 64;
    float l = 0.5f * rip_log2(f2);
    return l >= 4.0f ? 64 : (int)(l * 16.0f);
}
static inline int rip_lv(float dx, float dy, float dz, int ax, int t8) {
    static const int UA[3] = {1, 0, 0}, VA[3] = {2, 2, 1};  // Flächenachsen von s und r je Normalenachse
    const float d[3] = {dx, dy, dz};
    const int ua = UA[ax], va = VA[ax];
    const float t16 = (float)t8 * (16.0f / 256.0f), ia = 1.0f / d[ax];
    const float px = C.ddx[ax] * ia, py = C.ddy[ax] * ia;
    const float ux = t16 * (C.ddx[ua] - d[ua] * px), uy = t16 * (C.ddy[ua] - d[ua] * py);
    const float vx = t16 * (C.ddx[va] - d[va] * px), vy = t16 * (C.ddy[va] - d[va] * py);
    return rip_q(fmx(ux * ux, uy * uy) * C.ripk) | rip_q(fmx(vx * vx, vy * vy) * C.ripk) << 8;
}

// dieselbe Stufe für den internen Pixel (x, y) in der Tiefe t8
static inline int rip_px(int ax, float x, float y, int t8) {
    return rip_lv(C.d0[0] + x * C.ddx[0] + y * C.ddy[0], C.d0[1] + x * C.ddx[1] + y * C.ddy[1],
                  C.d0[2] + x * C.ddx[2] + y * C.ddy[2], ax, t8);
}

// Texel (r, s in -1..16) der Rip-Stufe lv (aus rip_lv): Bruchteile der Stufe blenden zur nächsten über
static inline uint32_t texel(int tile, bool em, int lv, int r, int s) {
    const uint32_t *R = (em ? RIP : TRIP)[tile];
    int qu = lv & 255, qv = lv >> 8;
    r = clampi(r, 0, 15); s = clampi(s, 0, 15);
#define RT(a, b) R[ROFF[a][b] + (r >> (b)) * (16 >> (a)) + (s >> (a))]
    if (!C.ripblend) return RT(mini((qu + 8) >> 4, 4), mini((qv + 8) >> 4, 4));  // nächste Stufe, ohne Überblenden
    const int la = qu >> 4, lb = qv >> 4, fu = (qu & 15) << 4, fv = (qv & 15) << 4;
    uint32_t c = RT(la, lb);
    if (fu) c = mix(c, RT(la + 1, lb), fu);
    if (fv) {
        uint32_t c2 = RT(la, lb + 1);
        if (fu) c2 = mix(c2, RT(la + 1, lb + 1), fu);
        c = mix(c, c2, fv);
    }
#undef RT
    return c;
}

static inline uint32_t shade(tstate *ts, const thit *h, int iy, float dx, float dy, float dz) {
    int face = h->face, ax = FAX[face];
    int cu = ax == 2 ? h->x : ax == 0 ? h->y : h->x;
    int cv = ax == 2 ? h->y : h->z;
    int s = clampi((int)((h->u - cu) * 16), 0, 15), r = clampi((int)((h->v - cv) * 16), 0, 15);
    if (ax != 2) r = 15 - r;
    int tile = T[h->id].tile[face];
    int t8 = h->t >> 8;
    bool em = TEM[h->id] != 0;  // Leuchtblöcke ohne Lichtfarbe
    uint32_t tex = texel(tile, em, rip_lv(dx, dy, dz, ax, t8), r, s);
    const fentry *e = fget(ts, h->x, h->y, h->z, face, true);
    uint32_t col = mul1(tex, e->K[(r >> 2) * 4 + (s >> 2)]);
    if (t8 > C.fogs8) col = mix(col, C.fogsky ? C.skyrow[iy] : C.fog, fog_of(t8));
    return col;
}

// Strahl für internen Pixel (ix, iy); schreibt den Pixel, wenn put
static void sample(tstate *ts, int ix, int iy, smp *s, bool put, float tstart) {
    float dx = C.d0[0] + ix * C.ddx[0] + iy * C.ddy[0];
    float dy = C.d0[1] + ix * C.ddx[1] + iy * C.ddy[1];
    float dz = C.d0[2] + ix * C.ddx[2] + iy * C.ddy[2];
    thit h = {0};
    int r = trace(dx, dy, dz, tstart, &h);
    ts->rays++;
    put = put && ix < C.rw && iy < C.iy1;
    int p = iy * OW + ix;
    if (r == 0) {
        s->key = 0;
        if (put) { if (C.bg) OC[p] = C.skyrow[iy]; OZ[p] = ZSKY; }
    } else if (r == 1 && (!C.bg || C.fogsky)) {  // nichts innerhalb der Sichtweite: Himmel (eigener Hintergrund oder Verlauf)
        s->key = 0;
        if (put) { if (C.bg) OC[p] = C.skyrow[iy]; OZ[p] = ZSKY; }
    } else if (r == 1) {
        s->key = 1;
        if (put) { OC[p] = C.fogsky ? C.skyrow[iy] : C.fog; OZ[p] = ZFOG; }
    } else {
        s->key = 2 + (uint32_t)h.face;
        s->pk = PK(h.x, h.y, h.z);
        s->t = h.t >> 8;
        if (put) { OC[p] = shade(ts, &h, iy, dx, dy, dz); OZ[p] = (uint16_t)mini(s->t, ZFOG - 1); }
    }
}

// --- Flächen ------------------------------------------------------------------------------------------
#define MAXF 8192
#define BANDH 16                 // Zeilen pro Band
#define MAXBAND (DG_H / BANDH + 1)
#define BANDCAP 4096
#define FHN 16384                // Hash-Menge der Flächen dieses Bildes
#define ZUNC 0xFFFD              // noch nicht gefüllt

typedef struct {
    float px[6], py[6], ex[6];   // Ecken (interne Pixel, Mitte = +0,5), Kehrwert-Steigung der Kanten; nv Ecken (3..5)
    float s0, sx, sy, t0, tx, ty, z0, zx, zy;  // affin: Texel (0..16) und Tiefe·256 über Bildkoordinaten
    float q0, qx, qy, a0, ax, ay, b0, bx, by;  // perspektivisch: 1/f, s/f, t/f (exakt linear im Bild)
    const uint32_t *tex, *tex8;  // 16×16 und 8×8 (gepolstert); Stufe und Nebel pro Pixel wie beim Strahl
    uint16_t K[16];              // Kopie des Lichtrasters: der Cache-Eintrag kann im selben Bild verdrängt werden
    int y0, y1, fog, zkey;
    uint8_t mip, persp, cut, nv, em, tile, fax;  // em: Leuchtblock (ungetönt), fax: Achse der Flächennormalen
                                 // persp: nahe Fläche mit großem Tiefenumfang (Ego-Perspektive) -> korrekt teilen
                                 // cut: Texel mit Alpha 0 bleiben offen (Restpixel bekommen Strahlen, die durchsehen)
} rface;
static rface RF[MAXF];
static int n_rf;
static uint32_t FH_KEY[FHN], FH_FR[FHN];
static uint16_t BAND[MAXBAND][BANDCAP];
static int n_band[MAXBAND], n_bands;

static void face_add(tstate *ts, int x, int y, int z, int face) {
    if (!inside(x, y, z) || n_rf >= MAXF) return;
    int ax = FAX[face];
    float pos = (float)((ax == 0 ? x : ax == 1 ? y : z) + (FSG[face] > 0 ? 1 : 0));
    float o = ax == 0 ? C.ox : ax == 1 ? C.oy : C.oz;
    if (FSG[face] > 0 ? o <= pos : o >= pos) return;  // Rückseite
    uint32_t key = (uint32_t)CI(x, y, z) << 3 | (uint32_t)face;
    uint32_t hs = (key * 2654435761u) >> 18;  // 14 Bit
    for (;;) {
        if (FH_FR[hs] != C.frame) break;
        if (FH_KEY[hs] == key) return;  // schon da
        hs = (hs + 1) & (FHN - 1);
    }
    FH_FR[hs] = C.frame;
    FH_KEY[hs] = key;
    const fentry *e = fget(ts, x, y, z, face, false);
    if (!e->ok) return;
    rface *F = &RF[n_rf];
    int ua = UAX[face], va = VAX[face];
    bool side = ax != 2;
    // Ecken in Kamerakoordinaten; Fläche an der Nahebene abschneiden (Ego-Perspektive: Boden unter den Füßen,
    // Laub direkt neben dem Kopf). Ergebnis: konvexes Vieleck mit bis zu 5 Ecken.
    float cf[4], cr[4], cu[4], cs[4], ct[4];
    int behind = 0;
    for (int k = 0; k < 4; k++) {
        float q[3] = {(float)x, (float)y, (float)z};
        q[ax] = pos;
        int du = (k == 1 || k == 2), dv = k >= 2;
        q[ua] += du; q[va] += dv;
        to_cam(q[0], q[1], q[2], &cf[k], &cr[k], &cu[k]);
        cs[k] = du ? 16.0f : 0.0f;
        ct[k] = side ? (dv ? 0.0f : 16.0f) : (dv ? 16.0f : 0.0f);
        behind += cf[k] < NEAR;
    }
    if (behind == 4) return;
    float vf[6], vr[6], vu[6], vs[6], vt[6];
    int nv = 0;
    for (int k = 0; k < 4; k++) {
        int j = (k + 1) & 3;
        bool ink = cf[k] >= NEAR, inj = cf[j] >= NEAR;
        if (ink) { vf[nv] = cf[k]; vr[nv] = cr[k]; vu[nv] = cu[k]; vs[nv] = cs[k]; vt[nv] = ct[k]; nv++; }
        if (ink != inj) {
            float t = (NEAR - cf[k]) / (cf[j] - cf[k]);
            vf[nv] = NEAR; vr[nv] = cr[k] + (cr[j] - cr[k]) * t; vu[nv] = cu[k] + (cu[j] - cu[k]) * t;
            vs[nv] = cs[k] + (cs[j] - cs[k]) * t; vt[nv] = ct[k] + (ct[j] - ct[k]) * t;
            nv++;
        }
    }
    if (nv < 3) return;
    float zz[6], ss[6], tt[6], qq[6], sa[6], tb[6];
    const float ir = 1.0f / C.res;
    for (int k = 0; k < nv; k++) {
        float kf = C.focal / vf[k];
        F->px[k] = (C.cxs + vr[k] * kf) * ir;
        F->py[k] = (C.cys - vu[k] * kf) * ir;
        zz[k] = vf[k] * 256.0f;
        ss[k] = vs[k]; tt[k] = vt[k];
        qq[k] = 1.0f / vf[k]; sa[k] = ss[k] * qq[k]; tb[k] = tt[k] * qq[k];
    }
    F->nv = (uint8_t)nv;
    // Gradienten aus dem am besten konditionierten Fächer-Dreieck (0, i, i+1)
    int b0 = 0, b1 = 1, b2 = 2;
    float det = 0;
    for (int i = 1; i + 1 < nv; i++)
        for (int j0 = 0; j0 < (nv == 4 ? 2 : 1); j0++) {
            int a0 = j0, a1 = (j0 + i) % nv, a2 = (j0 + i + 1) % nv;
            float d = (F->px[a1] - F->px[a0]) * (F->py[a2] - F->py[a0]) - (F->px[a2] - F->px[a0]) * (F->py[a1] - F->py[a0]);
            if (fabsf(d) > fabsf(det)) { det = d; b0 = a0; b1 = a1; b2 = a2; }
        }
    if (fabsf(det) < 0.25f) return;  // von der Kante gesehen: fast keine Pixel (Rest bekommt Strahlen)
    float ax1 = F->px[b1] - F->px[b0], ay1 = F->py[b1] - F->py[b0], ax3 = F->px[b2] - F->px[b0], ay3 = F->py[b2] - F->py[b0];
    float id = 1.0f / det;
#define GRAD(A, GX, GY, G0)                                                              \
    {                                                                                    \
        float d1 = A[b1] - A[b0], d3 = A[b2] - A[b0];                                   \
        GX = (d1 * ay3 - d3 * ay1) * id;                                                 \
        GY = (d3 * ax1 - d1 * ax3) * id;                                                 \
        G0 = A[b0] - GX * F->px[b0] - GY * F->py[b0];                                    \
    }
    GRAD(ss, F->sx, F->sy, F->s0)
    GRAD(tt, F->tx, F->ty, F->t0)
    GRAD(zz, F->zx, F->zy, F->z0)
    float zlo = zz[0], zhi = zz[0], zsum = 0;
    float ymin = F->py[0], ymax = F->py[0], xmin = F->px[0], xmax = F->px[0];
    for (int k = 0; k < nv; k++) {
        zlo = fmn(zlo, zz[k]); zhi = fmx(zhi, zz[k]); zsum += zz[k];
        ymin = fmn(ymin, F->py[k]); ymax = fmx(ymax, F->py[k]); xmin = fmn(xmin, F->px[k]); xmax = fmx(xmax, F->px[k]);
    }
    // Immer perspektivisch korrekt: Ob eine ferne Fläche gefüllt oder per Strahl nachgezeichnet wird, wechselt von Bild
    // zu Bild. Beide Wege müssen deshalb pixelgleich sein (Texel, Mip-Stufe, Nebel), sonst flimmern ganze Blöcke.
    F->persp = 1;
    (void)zhi;
    {
        GRAD(qq, F->qx, F->qy, F->q0)
        GRAD(sa, F->ax, F->ay, F->a0)
        GRAD(tb, F->bx, F->by, F->b0)
    }
#undef GRAD
    F->y0 = maxi(iceil(fmx(ymin, -4.0f) - 0.51f), C.iy0);  // kleine Überlappung statt Lücken (Z-Test klärt)
    F->y1 = mini(iceil(fmn(ymax, 4000.0f) - 0.49f), C.iy1);
    if (F->y0 >= F->y1) return;
    if (xmax < 0 || xmin > C.rw) return;
    for (int k = 0; k < nv; k++) {
        int j = k + 1 == nv ? 0 : k + 1;
        float dy = F->py[j] - F->py[k];
        F->ex[k] = fabsf(dy) > 1e-6f ? (F->px[j] - F->px[k]) / dy : 0.0f;
    }
    int t8 = (int)(zsum / nv);
    F->mip = t8 >= C.mip_t8;
    F->fog = t8 > C.fogs8 ? fog_of(t8) : 0;
    bool em = TEM[e->id] != 0;
    F->tex = (em ? TEX16 : TTX16)[e->tile];  // gepolstert
    F->tex8 = (em ? TEX8 : TTX8)[e->tile];
    F->em = em; F->tile = (uint8_t)e->tile; F->fax = (uint8_t)FAX[face];
    F->cut = e->cut;
    memcpy(F->K, e->K, sizeof F->K);
    F->zkey = mini(255, (int)(zlo * (1.0f / 64)));  // 1/4 Block  // 1/4 Block
    n_rf++;
}

// Flächenliste aus dem Grobraster: Treffer + freiliegende Nachbarn (fängt schmale Flächen zwischen Strahlen)
// Treffer eines Strahls: Fläche, die übrigen Flächen der Zelle und die 4 gleichen Nachbarflächen in die Liste
static void add_hit_faces(tstate *ts, const smp *m) {
    if (m->key < 2) return;
    int face = (int)m->key - 2, x = PX(m->pk), y = PY(m->pk), z = PZ(m->pk);
    uint32_t key = (uint32_t)CI(x, y, z) << 3 | (uint32_t)face;
    uint32_t hs = (key * 2654435761u) >> 18;
    for (;;) {
        if (FH_FR[hs] != C.frame) break;
        if (FH_KEY[hs] == key) return;  // schon da (samt Nachbarn)
        hs = (hs + 1) & (FHN - 1);
    }
    face_add(ts, x, y, z, face);
    for (int f2 = 0; f2 < 6; f2++) if (f2 != face) face_add(ts, x, y, z, f2);
    int ua = UAX[face], va = VAX[face];
    for (int k = 0; k < 4; k++) {
        int q[3] = {x, y, z};
        q[k < 2 ? ua : va] += (k & 1) ? 1 : -1;
        face_add(ts, q[0], q[1], q[2], face);
    }
}

static void build_faces(tstate *ts) {
    n_rf = 0;
    n_bands = (C.iy1 - C.iy0 + BANDH - 1) / BANDH;
    memset(n_band, 0, sizeof n_band);
    for (int i = 0; i < C.nsx * C.nsy; i++) add_hit_faces(ts, &SM[i]);
    // Grobblöcke mit verschiedenen Ecken (Kanten, Laub): ein Suchstrahl durch die Mitte findet kleine Flächen, die
    // zwischen den Eckstrahlen lagen. Fehlt eine nahe Fläche, scheint sonst eine fernere durch (Flimmern am Laubrand).
    smp tmp;
    for (int gy = 0; gy + 1 < C.nsy; gy++)
        for (int gx = 0; gx + 1 < C.nsx; gx++) {
            const smp *a = &SM[gy * C.nsx + gx], *b = a + 1, *c = a + C.nsx, *d = c + 1;
            if (a->key == b->key && a->key == c->key && a->key == d->key && a->pk == b->pk && a->pk == c->pk && a->pk == d->pk) continue;
            if ((a->key | b->key | c->key | d->key) < 2) continue;  // nur Himmel/Nebel
            int ix = gx * C.bs + C.bs / 2, iy = C.iy0 + gy * C.bs + C.bs / 2;
            if (ix >= C.rw || iy >= C.iy1) continue;
            sample(ts, ix, iy, &tmp, false, 0);
            add_hit_faces(ts, &tmp);
        }
    // von vorn nach hinten (Zählsortierung nach Tiefe): verdeckte Pixel scheitern früh am Tiefentest
    static int cnt[257];
    static uint16_t ord[MAXF];
    memset(cnt, 0, sizeof cnt);
    for (int i = 0; i < n_rf; i++) cnt[RF[i].zkey + 1]++;
    for (int i = 1; i < 257; i++) cnt[i] += cnt[i - 1];
    for (int i = 0; i < n_rf; i++) ord[cnt[RF[i].zkey]++] = (uint16_t)i;
    for (int j = 0; j < n_rf; j++) {
        const rface *F = &RF[ord[j]];
        int bi0 = (F->y0 - C.iy0) / BANDH, bi1 = (F->y1 - 1 - C.iy0) / BANDH;
        for (int bi = bi0; bi <= bi1; bi++)
            if (n_band[bi] < BANDCAP) BAND[bi][n_band[bi]++] = ord[j];
    }
}

// Fläche in den Zeilen [ya, yb) füllen (Tiefentest gegen OZ). Texelkoordinaten dürfen dank Polsterung um einen
// Texel überlaufen; Mip und Nebel sind pro Fläche fest (eigene Schleifen).
#define RASTER_LOOP(TEXEL, FOG)                                                                  \
    for (int x = x0; x < x1; x++, sq += dsq, tq += dtq, zq += dzq) {                             \
        int zz = zq >> 8;                                                                        \
        if (zz >= zo[x]) continue;                                                               \
        int ss = sq >> 16, rr = tq >> 16;                                                        \
        uint32_t col = mul1(TEXEL, K[KG[rr + 1] * 4 + KG[ss + 1]]);                              \
        o[x] = FOG;                                                                              \
        zo[x] = (uint16_t)zz;                                                                    \
    }
// Perspektivisch korrekte Spanne: 1/f, s/f, t/f exakt alle 8 Pixel, dazwischen linear (Quake-Prinzip).
static uint16_t HOLEF[DG_W * DG_H];  // Bild-Stempel: Pixel in einem Laub-/Glasloch -> volle Strahlverfolgung
static void raster_span_persp(const rface *F, int y, int x0, int x1) {
    const int cut = F->cut, fogs = C.fogs8;
    const uint32_t *restrict tex = F->tex, fogc = C.fogsky ? C.skyrow[y] : C.fog;
    const uint16_t *restrict K = F->K;
    uint32_t *restrict o = OC + y * OW;
    uint16_t *restrict zo = OZ + y * OW;
    const float yc = y + 0.5f;
    float qr = F->q0 + F->qy * yc, ar = F->a0 + F->ay * yc, br = F->b0 + F->by * yc;
    float xc = x0 + 0.5f;
    float q = qr + F->qx * xc, iq = 1.0f / q;
    float s = (ar + F->ax * xc) * iq, t = (br + F->bx * xc) * iq, z = 256.0f * iq;
    for (int x = x0; x < x1;) {
        int n = mini(8, x1 - x);
        float xe = xc + n, qe = qr + F->qx * xe, iqe = 1.0f / qe;
        float se = (ar + F->ax * xe) * iqe, te = (br + F->bx * xe) * iqe, ze = 256.0f * iqe;
        float in = 1.0f / n;
        int32_t sq = (int32_t)(s * 65536.0f), dsq = (int32_t)((se - s) * in * 65536.0f);
        int32_t tq = (int32_t)(t * 65536.0f), dtq = (int32_t)((te - t) * in * 65536.0f);
        int32_t zq = (int32_t)(z * 256.0f), dzq = (int32_t)((ze - z) * in * 256.0f);
        // Rip-Stufe an beiden Enden des Abschnitts, dazwischen linear (sie ändert sich glatt; überblendet ist eine
        // Abweichung von 1/256 Stufe zum Strahl unsichtbar)
        const int l0 = rip_px(F->fax, (float)x, (float)y, (int)z), l1 = rip_px(F->fax, (float)(x + n), (float)y, (int)ze);
        int32_t qu = (l0 & 255) << 8, qv = (l0 >> 8) << 8;
        const int32_t dqu = (((l1 & 255) - (l0 & 255)) << 8) / n, dqv = (((l1 >> 8) - (l0 >> 8)) << 8) / n;
        for (int i = 0; i < n; i++, x++, sq += dsq, tq += dtq, zq += dzq, qu += dqu, qv += dqv) {
            int zz = zq >> 8;
            if (zz >= zo[x] || zz < 0) continue;
            int ss = clampi(sq >> 16, -1, 16), rr = clampi(tq >> 16, -1, 16);
            if (cut && (tex[(rr + 1) * P16 + ss + 1] >> 24) < 128) {  // Loch (Alpha aus 16×16, wie der Strahl)
                zo[x] = (uint16_t)zz;  // fernere Flächen dürfen das Loch nicht füllen; der Strahl sieht später hindurch
                HOLEF[y * OW + x] = (uint16_t)C.frame;
                continue;
            }
            uint32_t tx = texel(F->tile, F->em, (qu >> 8) | (qv >> 8) << 8, rr, ss);
            uint32_t col = mul1(tx, K[KG[rr + 1] * 4 + KG[ss + 1]]);
            o[x] = zz > fogs ? mix(col, fogc, fog_of(zz)) : col;
            zo[x] = (uint16_t)zz;
        }
        xc = xe; s = se; t = te; z = ze;
    }
}

static void raster_face(const rface *F, int ya, int yb) {
    const int rw = C.rw, fg = F->fog, mip = F->mip;
    const uint32_t *restrict tex = F->tex, fogc = C.fog;
    const uint16_t *restrict K = F->K;
    for (int y = ya; y < yb; y++) {
        float yc = y + 0.5f, xl = 1e9f, xr = -1e9f;
        const int nv = F->nv;
        for (int k = 0; k < nv; k++) {
            int j = k + 1 == nv ? 0 : k + 1;
            float pa = F->py[k], pb = F->py[j];
            if ((yc >= pa) != (yc >= pb)) {
                float xx = F->px[k] + (yc - pa) * F->ex[k];
                xl = fmn(xl, xx); xr = fmx(xr, xx);
            }
        }
        int x0 = maxi(iceil(xl - 0.51f), 0), x1 = mini(iceil(xr - 0.49f), rw);
        if (x0 >= x1) continue;
        if (F->persp) { raster_span_persp(F, y, x0, x1); continue; }
        float xc = x0 + 0.5f;
        int32_t sq = (int32_t)((F->s0 + F->sx * xc + F->sy * yc) * 65536.0f), dsq = (int32_t)(F->sx * 65536.0f);
        int32_t tq = (int32_t)((F->t0 + F->tx * xc + F->ty * yc) * 65536.0f), dtq = (int32_t)(F->tx * 65536.0f);
        int32_t zq = (int32_t)((F->z0 + F->zx * xc + F->zy * yc) * 256.0f), dzq = (int32_t)(F->zx * 256.0f);
        uint32_t *restrict o = OC + y * OW;
        uint16_t *restrict zo = OZ + y * OW;
        if (F->cut) {  // Aussparung: Alphatest, offene Texel bleiben leer
            for (int x = x0; x < x1; x++, sq += dsq, tq += dtq, zq += dzq) {
                int zz = zq >> 8;
                if (zz >= zo[x]) continue;
                int ss = sq >> 16, rr = tq >> 16;
                uint32_t tx = mip ? tex[((rr >> 1) + 1) * P8 + (ss >> 1) + 1] : tex[(rr + 1) * P16 + ss + 1];
                if (!(tx >> 24)) continue;
                uint32_t col = mul1(tx, K[KG[rr + 1] * 4 + KG[ss + 1]]);
                o[x] = fg ? mix(col, fogc, fg) : col;
                zo[x] = (uint16_t)zz;
            }
        } else if (!mip && !fg) { RASTER_LOOP(tex[(rr + 1) * P16 + ss + 1], col) }
        else if (!mip) { RASTER_LOOP(tex[(rr + 1) * P16 + ss + 1], mix(col, fogc, fg)) }
        else if (!fg) { RASTER_LOOP(tex[((rr >> 1) + 1) * P8 + (ss >> 1) + 1], col) }
        else { RASTER_LOOP(tex[((rr >> 1) + 1) * P8 + (ss >> 1) + 1], mix(col, fogc, fg)) }
    }
}
#undef RASTER_LOOP

// Band: Himmelsblöcke füllen, Rest als „leer“ markieren, Flächen füllen
static void raster_band(tstate *ts, int bi) {
    int ya = C.iy0 + bi * BANDH, yb = mini(ya + BANDH, C.iy1);
    const int bs = C.bs;
    for (int y = ya; y < yb; y++) {  // Grobblock mit vier Himmelsecken -> Himmel, sonst leer
        int gy = (y - C.iy0) / bs;
        const smp *r0 = SM + gy * C.nsx, *r1 = r0 + C.nsx;
        uint32_t *o = OC + y * OW, sky = C.skyrow[y];
        uint16_t *z = OZ + y * OW;
        for (int gx = 0; gx < C.nbx; gx++) {
            int x0 = gx * bs, x1 = mini(x0 + bs, C.rw);
            uint32_t k = r0[gx].key | r0[gx + 1].key | r1[gx].key | r1[gx + 1].key;
            if (y == ((y - C.iy0) / bs) * bs + C.iy0) {  // einmal pro Block: Ecken gleich (Fläche+Zelle)?
                // gleiche Ebene: gleiche Fläche und gleiche Koordinate entlang ihrer Achse
                uint32_t km = r0[gx].key, am = km >= 2 ? AXMASK[FAX[km - 2]] : 0;
                bool same = km == r0[gx + 1].key && km == r1[gx].key && km == r1[gx + 1].key &&
                            ((r0[gx].pk ^ r0[gx + 1].pk) & am) == 0 && ((r0[gx].pk ^ r1[gx].pk) & am) == 0 &&
                            ((r0[gx].pk ^ r1[gx + 1].pk) & am) == 0;
                OB[gy * C.nbx + gx] = !same;
            }
            if (k == 0) {
                for (int x = x0; x < x1; x++) { if (C.bg) o[x] = sky; z[x] = ZSKY; }
            } else {
                for (int x = x0; x < x1; x++) z[x] = ZUNC;
            }
        }
    }
    for (int i = 0; i < n_band[bi]; i++) {
        const rface *F = &RF[BAND[bi][i]];
        raster_face(F, maxi(F->y0, ya), mini(F->y1, yb));
        ts->fills++;
    }
}

// leere Pixel eines Bandes: je ein voller Strahl
static void trace_band(tstate *ts, int bi) {
    int ya = C.iy0 + bi * BANDH, yb = mini(ya + BANDH, C.iy1);
    smp tmp;
    for (int y = ya; y < yb; y++) {
        uint16_t *z = OZ + y * OW;
        for (int x = 0; x < C.rw; x++) {
            if ((x & 3) == 0) {  // vier Tiefen auf einmal: kein ZUNC dabei -> weiter
                uint64_t w;
                memcpy(&w, z + x, 8);
                w ^= 0xFFFDFFFDFFFDFFFDull;
                if (!((w - 0x0001000100010001ull) & ~w & 0x8000800080008000ull)) { x += 3; continue; }
            }
            if (z[x] != ZUNC) continue;
            // Auch an der Silhouette zum Himmel ein echter Strahl: steil gesehene Seitenwände (Inselrand, Hauswand
            // von oben) sind zu schmal für die Flächenliste, als „Himmel“ geraten fehlten sie in Zacken.
            sample(ts, x, y, &tmp, true, 0);
            ts->px++;
            if (dbg_mark) OC[y * OW + x] = 0xFF00FF;  // blk.render{mark=true}: Reststrahl-Pixel sichtbar machen
        }
    }
    // Löcher in Laub/Glas: ganzer Strahl ab der Kamera (sieht durch das Loch auf das, was wirklich dahinter liegt)
    const uint16_t fr = (uint16_t)C.frame;
    for (int y = ya; y < yb; y++)
        for (int x = 0; x < C.rw; x++)
            if (HOLEF[y * OW + x] == fr) { HOLEF[y * OW + x] = (uint16_t)(fr - 1); sample(ts, x, y, &tmp, true, 0); }
}

static atomic_int next_row;
static void job_coarse(void *arg) {
    tstate *ts = arg;
    int r;
    while ((r = atomic_fetch_add(&next_row, 1)) < C.nsy)
        for (int i = 0; i < C.nsx; i++) sample(ts, i * C.bs, C.iy0 + r * C.bs, &SM[r * C.nsx + i], false, 0);
}
static void job_raster(void *arg) {
    tstate *ts = arg;
    int r;
    while ((r = atomic_fetch_add(&next_row, 1)) < n_bands) raster_band(ts, r);
}
static void job_trace(void *arg) {
    tstate *ts = arg;
    int r;
    while ((r = atomic_fetch_add(&next_row, 1)) < n_bands) trace_band(ts, r);
}
static void job_exact(void *arg) {
    tstate *ts = arg;
    int r;
    smp tmp;
    while ((r = atomic_fetch_add(&next_row, 1)) < C.iy1 - C.iy0)
        for (int x = 0; x < C.rw; x++) { sample(ts, x, C.iy0 + r, &tmp, true, 0); ts->px++; }
}

// Ein Stück je Thread-Zustand: jedes läuft die gemeinsame Zeilenschleife des Jobs (dg_par_for vergibt jedes Stück einmal)
static void (*par_job)(void *);
static void par_tramp(int i, void *ctx) { (void)ctx; par_job(&TS[i]); }

// Umrisslinien: an Tiefensprüngen wird der nähere Pixel eingefärbt (Pixel-Art-Kontur um Inselrand, Höhlen,
// Kanten, die etwas verdecken). Erst Maske, dann einfärben (sonst verschmieren die Linien).
static inline int ol_th(int z) { return 72 + (z >> 3); }
// HD (C.olw > 1): Linie vom Sprung weg in die nähere Fläche verbreitern (p ist markiert, Schritt dx/dy weg vom
// Sprung), solange dort kein eigener Sprung kommt – so dick wie in Grundauflösung
static void ol_widen(int p, int x, int y, int dx, int dy) {
    const int zp = OZ[p], th = zp + ol_th(zp);
    for (int i = 1; i < C.olw; i++) {
        x += dx; y += dy;
        if (x < 0 || x >= C.rw || y < C.iy0 || y >= C.iy1) return;
        int q = y * OW + x;
        if (OZ[q] > th) return;
        OM[q] = 1;
    }
}
// Zwei Phasen (erst markieren, dann einfärben), jede zeilenweise auf zwei Kernen
static void outline_mark_row(int gy) {
    const int w = C.rw, bs = C.bs, wide = C.olw > 1;
    for (int gx = 0; gx < C.nbx; gx++) {
        if (!OB[gy * C.nbx + gx]) continue;  // nur Blöcke mit gemischten Ecken: in einer Fläche gibt es keinen Sprung
        int y0 = C.iy0 + gy * bs, y1 = mini(y0 + bs, C.iy1), x0 = gx * bs, x1 = mini(x0 + bs, w);
        for (int y = y0; y < y1; y++)
            for (int x = x0; x < x1; x++) {
                // Paare nach rechts und unten; am linken/oberen Blockrand auch zum Nachbarn davor
                int p = y * OW + x;
// P liegt bei (PX, PY), Q = P + (DX, DY)
#define OLPAIR(P, Q, PX, PY, DX, DY)                                                                          \
    {                                                                                                         \
        int za = OZ[P], zb = OZ[Q];                                                                           \
        if (zb > za + ol_th(za)) { OM[P] = 1; if (wide) ol_widen(P, PX, PY, -(DX), -(DY)); }                  \
        else if (za > zb + ol_th(zb)) { OM[Q] = 1; if (wide) ol_widen(Q, (PX) + (DX), (PY) + (DY), DX, DY); } \
    }
                if (x + 1 < w) OLPAIR(p, p + 1, x, y, 1, 0)
                if (y + 1 < C.iy1) OLPAIR(p, p + OW, x, y, 0, 1)
                if (x == x0 && x > 0) OLPAIR(p - 1, p, x - 1, y, 1, 0)
                if (y == y0 && y > C.iy0) OLPAIR(p - OW, p, x, y - 1, 0, 1)
#undef OLPAIR
            }
    }
}
static void outline_apply_row(int gy) {  // Markierungen liegen in oder direkt neben markierten Blöcken
    const int w = C.rw, bs = C.bs, a = C.outline_a;
    const uint32_t oc = C.outline;
    int ya = C.iy0 + gy * bs, yb = mini(ya + bs, C.iy1);
    for (int y = ya; y < yb; y++) {
        uint32_t *o = OC + y * OW;
        uint8_t *m = OM + y * OW;
        const uint16_t *z = OZ + y * OW;
        for (int x = 0; x < w; x++)
            if (m[x]) {
                m[x] = 0;
                // Umriss mit Nebel und Entfernung ausblenden: Ferne Blöcke sind nur wenige Pixel groß, ihre 1-px-Kanten
                // sprangen bei jeder Bewegung (und malten im Nebel graue Linien in den Himmel).
                int zz = z[x], k = a;
                if (zz > C.fogs8) k = k * (256 - fog_of(zz)) >> 8;
                if (zz > C.ol_far0) k = zz >= C.ol_far1 ? 0 : k * (C.ol_far1 - zz) / (C.ol_far1 - C.ol_far0);
                if (k > 0) o[x] = mix(o[x], oc, k);
            }
    }
}
static void job_outline_mark(void *arg) {
    (void)arg;
    int r;
    while ((r = atomic_fetch_add(&next_row, 1)) < C.nby) outline_mark_row(r);
}
static void job_outline_apply(void *arg) {
    (void)arg;
    int r;
    while ((r = atomic_fetch_add(&next_row, 1)) < C.nby) outline_apply_row(r);
}

bool blk_project(float x, float y, float z, float *sx, float *sy, float *scale, float *depth) {
    if (!C.valid) return false;
    float f, r, u;
    to_cam(x, y, z, &f, &r, &u);
    if (f < NEAR) return false;
    float k = C.focal / f;
    *sx = C.cxs + r * k;
    *sy = C.cys - u * k;
    *scale = k;
    *depth = f;
    return true;
}

// 1/Tiefe einer achsparallelen Ebene (Achse a, Koordinate k) als affine Funktion der Bildschirmkoordinaten:
// invz(sx, sy) = A·sx + B·sy + Cc (Pixelmitte eingerechnet)
static bool plane_invz(int a, float k, float *A, float *Bc, float *Cc) {
    float o = a == 0 ? C.ox : a == 1 ? C.oy : C.oz;
    float den = k - o;
    if (den > -1e-5f && den < 1e-5f) return false;
    float fa = a == 0 ? C.fx : a == 1 ? C.fy : C.fz, ra = a == 0 ? C.rx : a == 1 ? C.ry : C.rz,
          ua = a == 0 ? C.ux : a == 1 ? C.uy : C.uz;
    // d_a(sx,sy) = fa + ((sx+0.5-cx)/focal)·ra + ((cy-sy-0.5)/focal)·ua
    *A = ra / C.focal / den;
    *Bc = -ua / C.focal / den;
    *Cc = (fa + (0.5f - C.cxs) / C.focal * ra + (C.cys - 0.5f) / C.focal * ua) / den;
    return true;
}

// Konvexes Polygon (Bildschirm) füllen, Tiefentest über 1/z: sichtbar, wenn Tiefe < ZB (+ bias)
static void fill_poly_z(const float *px, const float *py, int n, float A, float Bc, float Cc, uint32_t col, int alpha,
                        int shimmer, int bias) {
    float ymin = 1e9f, ymax = -1e9f;
    for (int i = 0; i < n; i++) { ymin = fmn(ymin, py[i]); ymax = fmx(ymax, py[i]); }
    int y0 = maxi((int)ceilf(ymin - 0.5f), C.y0), y1 = mini((int)ceilf(ymax - 0.5f), C.y1);
    for (int y = y0; y < y1; y++) {
        float yc = y + 0.5f, xl = 1e9f, xr = -1e9f;
        for (int i = 0; i < n; i++) {
            int j = (i + 1) % n;
            float ya = py[i], yb = py[j];
            if ((yc >= ya && yc < yb) || (yc >= yb && yc < ya)) {
                float xx = px[i] + (yc - ya) * (px[j] - px[i]) / (yb - ya);
                xl = fmn(xl, xx); xr = fmx(xr, xx);
            }
        }
        int x0 = maxi((int)ceilf(xl - 0.5f), 0), x1 = mini((int)ceilf(xr - 0.5f), DG_W);
        if (x0 >= x1) continue;
        int a = alpha;
        if (shimmer && ((y / C.pk + (C.tick >> 1)) & 3) == 0) a = mini(255, a + shimmer);  // Streifen je Lua-Pixel
        float iz = A * x0 + Bc * y + Cc;
        uint32_t *o = dg_fb + y * DG_W;
        const uint16_t *z = ZB + y * DG_W;
        for (int x = x0; x < x1; x++, iz += A)
            if (iz * (float)(z[x] + bias) > 256.0f) o[x] = mix(o[x], col, a);
    }
}

// Linie im Raum mit Tiefentest (Nahebenen-Clip)
static void line3(float x0, float y0, float z0, float x1, float y1, float z1, uint32_t col, int alpha, int bias) {
    float f0, r0, u0, f1, r1, u1;
    to_cam(x0, y0, z0, &f0, &r0, &u0);
    to_cam(x1, y1, z1, &f1, &r1, &u1);
    if (f0 < NEAR && f1 < NEAR) return;
    if (f0 < NEAR) { float s = (NEAR - f0) / (f1 - f0); f0 = NEAR; r0 += (r1 - r0) * s; u0 += (u1 - u0) * s; }
    if (f1 < NEAR) { float s = (NEAR - f1) / (f0 - f1); f1 = NEAR; r1 += (r0 - r1) * s; u1 += (u0 - u1) * s; }
    float ax = C.cxs + r0 * C.focal / f0, ay = C.cys - u0 * C.focal / f0;
    float bx = C.cxs + r1 * C.focal / f1, by = C.cys - u1 * C.focal / f1;
    float iza = 1.0f / f0, izb = 1.0f / f1;
    float dx = bx - ax, dy = by - ay;
    int n = (int)ceilf(fmaxf(fabsf(dx), fabsf(dy)));
    if (n > 2000) return;
    if (n < 1) n = 1;
    if (C.pk > 1) {  // HD: C.pk Pixel stark wie in Grundauflösung (quer zur Hauptrichtung, jeder Pixel einmal)
        const int t = C.pk;
        const float hw = (t - 1) * 0.5f;
        const bool xmaj = fabsf(dx) >= fabsf(dy);
        for (int i = 0; i <= n; i++) {
            float s = (float)i / n, iz = iza + (izb - iza) * s;
            int x = (int)floorf(ax + dx * s - (xmaj ? 0 : hw)), y = (int)floorf(ay + dy * s - (xmaj ? hw : 0));
            for (int j = 0; j < t; j++, xmaj ? y++ : x++) {
                if (x < 0 || x >= DG_W || y < C.y0 || y >= C.y1) continue;
                int p = y * DG_W + x;
                if (iz * (float)(ZB[p] + bias) > 256.0f) dg_fb[p] = mix(dg_fb[p], col, alpha);
            }
        }
        return;
    }
    for (int i = 0; i <= n; i++) {
        float s = (float)i / n;
        int x = (int)floorf(ax + dx * s), y = (int)floorf(ay + dy * s);
        if (x < 0 || x >= DG_W || y < C.y0 || y >= C.y1) continue;
        float iz = iza + (izb - iza) * s;
        int p = y * DG_W + x;
        if (iz * (float)(ZB[p] + bias) > 256.0f) dg_fb[p] = mix(dg_fb[p], col, alpha);
    }
}

// --- Hologramme (Bauplan) ------------------------------------------------------------------------------
static uint32_t lighten(uint32_t c, int k) { return mix(c, 0xFFFFFF, k); }

static void ghost_pass(void) {
    if (!W.ghost_n || C.ghost_a <= 0) return;
    for (int gi = 0; gi < W.ghost_n; gi++) {
        uint32_t p = W.ghost_list[gi];
        int x = PX(p), y = PY(p), z = PZ(p);
        int c = CI(x, y, z), gid = W.ghost[c];
        if (!gid || W.blk[c]) continue;
        uint32_t base = lighten(T[gid].rgb, 50);
        for (int face = 0; face < 6; face++) {
            int ax = FAX[face];
            float pos = (float)((ax == 0 ? x : ax == 1 ? y : z) + (FSG[face] > 0 ? 1 : 0));
            float o = ax == 0 ? C.ox : ax == 1 ? C.oy : C.oz;
            if (FSG[face] > 0 ? o <= pos : o >= pos) continue;  // Rückseite
            int n[3] = {x, y, z};
            n[ax] += FSG[face];
            if (inside(n[0], n[1], n[2])) {
                int nc = CI(n[0], n[1], n[2]);
                if ((W.ghost[nc] && !W.blk[nc]) || W.blk[nc]) continue;  // innen oder verdeckt
            }
            // Ecken der Fläche
            int ua = UAX[face], va = VAX[face];
            float sxv[4], syv[4];
            bool ok = true;
            float cq[4][3];
            for (int k = 0; k < 4; k++) {
                float q[3] = {(float)x, (float)y, (float)z};
                q[ax] = pos;
                q[ua] += (k == 1 || k == 2) ? 1.0f : 0.0f;
                q[va] += (k >= 2) ? 1.0f : 0.0f;
                cq[k][0] = q[0]; cq[k][1] = q[1]; cq[k][2] = q[2];
                float sc, dp;
                if (!blk_project(q[0], q[1], q[2], &sxv[k], &syv[k], &sc, &dp)) { ok = false; break; }
            }
            if (!ok) continue;
            float A, Bc, Cc;
            if (!plane_invz(ax, pos, &A, &Bc, &Cc)) continue;
            uint32_t col = face == 0 ? lighten(base, 70) : face == 1 ? base : mix(base, 0x5060c0, 40);
            fill_poly_z(sxv, syv, 4, A, Bc, Cc, col, C.ghost_a, 70, -6);
            // Kanten, die nicht an eine gleich ausgerichtete Nachbar-Hologrammfläche grenzen
            for (int k = 0; k < 4; k++) {
                int k2 = (k + 1) & 3;
                int e[3] = {x, y, z};  // Nachbar in der Ebene jenseits dieser Kante
                if (k == 0) e[va] -= 1; else if (k == 1) e[ua] += 1; else if (k == 2) e[va] += 1; else e[ua] -= 1;
                bool inner = false;
                if (inside(e[0], e[1], e[2])) {
                    int ec = CI(e[0], e[1], e[2]);
                    if (W.ghost[ec] && !W.blk[ec]) {
                        int f2[3] = {e[0], e[1], e[2]};
                        f2[ax] += FSG[face];
                        inner = !(inside(f2[0], f2[1], f2[2]) && (W.ghost[CI(f2[0], f2[1], f2[2])] || W.blk[CI(f2[0], f2[1], f2[2])]));
                    }
                }
                if (!inner) line3(cq[k][0], cq[k][1], cq[k][2], cq[k2][0], cq[k2][1], cq[k2][2], lighten(base, 170),
                                  mini(255, C.ghost_a + 110), 20);
            }
        }
    }
}

// --- Rahmen (Zielmarkierung) -------------------------------------------------------------------------
static struct { int x0, y0, z0, x1, y1, z1; uint32_t rgb; int alpha; } BOX[BLK_MAX_BOX];
static int n_box;

void blk_box(int x0, int y0, int z0, int x1, int y1, int z1, uint32_t rgb, int alpha) {
    if (n_box >= BLK_MAX_BOX) return;
    BOX[n_box].x0 = mini(x0, x1); BOX[n_box].y0 = mini(y0, y1); BOX[n_box].z0 = mini(z0, z1);
    BOX[n_box].x1 = maxi(x0, x1) + 1; BOX[n_box].y1 = maxi(y0, y1) + 1; BOX[n_box].z1 = maxi(z0, z1) + 1;
    BOX[n_box].rgb = rgb; BOX[n_box].alpha = clampi(alpha, 0, 255);
    n_box++;
}

static void box_pass(void) {
    for (int i = 0; i < n_box; i++) {
        float b0[3] = {(float)BOX[i].x0, (float)BOX[i].y0, (float)BOX[i].z0};
        float b1[3] = {(float)BOX[i].x1, (float)BOX[i].y1, (float)BOX[i].z1};
        float o[3] = {C.ox, C.oy, C.oz};
        bool vis[6];  // Fläche sichtbar: +z -z +x -x +y -y
        for (int f = 0; f < 6; f++) {
            int a = FAX[f];
            vis[f] = FSG[f] > 0 ? o[a] > b1[a] : o[a] < b0[a];
        }
        // 12 Kanten: entlang Achse a, an den beiden anderen Achsen je Min/Max
        for (int a = 0; a < 3; a++) {
            int p = (a + 1) % 3, q = (a + 2) % 3;
            for (int k = 0; k < 4; k++) {
                bool hp = k & 1, hq = k & 2;
                // angrenzende Flächen: Achse p Seite hp, Achse q Seite hq
                int fp = p == 2 ? (hp ? 0 : 1) : p == 0 ? (hp ? 2 : 3) : (hp ? 4 : 5);
                int fq = q == 2 ? (hq ? 0 : 1) : q == 0 ? (hq ? 2 : 3) : (hq ? 4 : 5);
                if (!vis[fp] && !vis[fq]) continue;
                float s[3], e[3];
                s[a] = b0[a]; e[a] = b1[a];
                s[p] = e[p] = hp ? b1[p] : b0[p];
                s[q] = e[q] = hq ? b1[q] : b0[q];
                line3(s[0], s[1], s[2], e[0], e[1], e[2], BOX[i].rgb, BOX[i].alpha, 24);
            }
        }
    }
    n_box = 0;
}

// --- Sprites ------------------------------------------------------------------------------------------
static blk_sprite SPR[BLK_MAX_SPR];
static int n_spr;

void blk_sprite_add(const blk_sprite *s) { if (n_spr < BLK_MAX_SPR && s->img) SPR[n_spr++] = *s; }

typedef struct { float depth; int i; } sorder;
static int cmp_far(const void *a, const void *b) {
    float da = ((const sorder *)a)->depth, db = ((const sorder *)b)->depth;
    return da < db ? 1 : da > db ? -1 : 0;
}

static void draw_shadow(const blk_sprite *s) {
    int g = blk_ztop((int)floorf(s->x), (int)floorf(s->y), (int)floorf(s->z - 0.01f));
    if (g < 0) return;
    float gz = (float)(g + 1);
    if (s->z - gz > 6) return;
    float sx, sy, k, dp;
    if (!blk_project(s->x, s->y, gz, &sx, &sy, &k, &dp)) return;
    float r = 0.34f * k * (1.0f - fminf(0.5f, (s->z - gz) * 0.12f));
    float ry = r * fmaxf(0.35f, fabsf(C.uz > 0 ? sqrtf(1 - C.uz * C.uz) : 0.6f));  // flach je nach Neigung
    int zq = (int)(dp * 256);
    int y0 = maxi((int)(sy - ry), C.y0), y1 = mini((int)(sy + ry) + 1, C.y1);
    for (int y = y0; y < y1; y++) {
        float fy = (y + 0.5f - sy) / ry;
        float w = 1 - fy * fy;
        if (w <= 0) continue;
        float hw = r * sqrtf(w);
        int x0 = maxi((int)(sx - hw + 0.5f), 0), x1 = mini((int)(sx + hw + 0.5f), DG_W);
        for (int x = x0; x < x1; x++) {
            int p = y * DG_W + x;
            int zb = ZB[p];
            if (zb + 40 >= zq && zb <= zq + 90) dg_fb[p] = mix(dg_fb[p], 0x2a1030, 90);
        }
    }
}

// Verkleinerte Fassungen eines Sprites (wie dg_m7.c): je Stufe halbe Größe, 2×2-Mittel (Farbe nach Alpha gewichtet).
// Beim ersten Bedarf gebaut und behalten. Ohne sie liest eine ferne Figur nur jeden n-ten Pixel und funkelt.
#define SPR_MIPS 4
typedef struct { const dg_image *src; const uint32_t *px0; int n; dg_image lv[SPR_MIPS]; } spr_mips;
static spr_mips SMIP[256];

static const dg_image *spr_level(const dg_image *img, int l) {
    spr_mips *e = &SMIP[(((uintptr_t)img >> 4) ^ ((uintptr_t)img >> 12)) & 255];
    if (e->src != img || e->px0 != img->px) {  // anderes Bild auf dem Platz (oder neu geladen)
        for (int j = 0; j < e->n; j++) free(e->lv[j].px);
        memset(e, 0, sizeof *e);
        e->src = img; e->px0 = img->px;
    }
    while (e->n < l) {
        const dg_image *p = e->n ? &e->lv[e->n - 1] : img;
        if (p->w < 2 || p->h < 2) break;
        int w = (p->w + 1) / 2, h = (p->h + 1) / 2;
        uint32_t *px = malloc((size_t)w * h * 4);
        if (!px) break;
        for (int y = 0; y < h; y++)
            for (int x = 0; x < w; x++) {
                uint32_t r = 0, g = 0, b = 0, a = 0;
                for (int j = 0; j < 4; j++) {
                    int sx = mini(2 * x + (j & 1), p->w - 1), sy = mini(2 * y + (j >> 1), p->h - 1);
                    uint32_t c = p->px[sy * p->w + sx], ca = c >> 24;
                    r += (c >> 16 & 255) * ca; g += (c >> 8 & 255) * ca; b += (c & 255) * ca; a += ca;
                }
                px[y * w + x] = a ? (a / 4) << 24 | (r / a) << 16 | (g / a) << 8 | (b / a) : 0;
            }
        e->lv[e->n].w = w; e->lv[e->n].h = h; e->lv[e->n].px = px;
        e->n++;
    }
    return l > e->n ? (e->n ? &e->lv[e->n - 1] : img) : (l ? &e->lv[l - 1] : img);
}

static void draw_sprite(const blk_sprite *s, float f, float r, float u) {
    const dg_image *img = s->img;
    float k = C.focal / f;
    {   // stark verkleinert (mehr als 1,5 Bildpixel je Bildschirmpixel): vorgefilterte Fassung
        float ratio = img->h / (k * s->size);
        int l = 0;
        while (ratio > 1.5f && l < SPR_MIPS) { ratio *= 0.5f; l++; }
        if (l) img = spr_level(img, l);
    }
    float sc = k * s->size / img->h;  // Bildschirmpixel pro Bildpixel
    // HD: q Bildschirmpixel je Bildpixel bei Maßstab 1 (C.pk / Pixeldichte des Bildes); ganzzahlig in Lua-Pixeln
    const int q = C.pk / img_k(s->img);
    if (s->snap && q > 1) { float sl = sc / q; if (sl >= 0.75f) sc = fmaxf(1.0f, floorf(sl + 0.3f)) * q; }
    else if (s->snap && sc >= 0.75f) sc = fmaxf(1.0f, floorf(sc + 0.3f));  // ganzzahlig, erst ab 1,7 doppelt
    // Größe auf ganze Pixel, Lage auf ganze Pixel: Welche Bildzeile auf welche Bildschirmzeile fällt, hängt dann nur
    // von der Größe ab. Mit Bruchteilen verschob schon das Kamera-Wippen das Muster jedes Bild – die Figur
    // „ribbelte“ von oben nach unten (doppelte/verschluckte Zeilen wanderten).
    float sh = floorf(img->h * sc + 0.5f), sw = floorf(img->w * sc + 0.5f);
    if (sh < 1 || sh > DG_H * 5 / 3) return;  // 400 bei 240 Zeilen
    if (sw < 1) sw = 1;
    float cx = C.cxs + r * k, cy = C.cys - u * k;
    float left = floorf(cx - sw * 0.5f + 0.5f), top = floorf(cy + 0.5f) - sh;
    sc = sh / img->h;
    int x0 = clampi((int)ceilf(left - 0.5f), 0, DG_W), x1 = clampi((int)ceilf(left + sw - 0.5f), 0, DG_W);
    int y0 = clampi((int)ceilf(top - 0.5f), C.y0, C.y1), y1 = clampi((int)ceilf(top + sh - 0.5f), C.y0, C.y1);
    if (x0 >= x1 || y0 >= y1) return;
    int zq = (int)((f - 0.3f) * 256);
    int fog = s->bright ? 0 : (zq >> 0) > C.fogs8 ? fog_of(zq) : 0;
    int ga = clampi(s->alpha, 0, 255);
    ga += ga >> 7;
    float du = img->h / sh, duw = img->w / sw;
    for (int y = y0; y < y1; y++) {
        int tv = clampi((int)((y + 0.5f - top) * du), 0, img->h - 1);
        const uint32_t *src = img->px + tv * img->w;
        uint32_t *d = dg_fb + y * DG_W;
        const uint16_t *zb = ZB + y * DG_W;
        for (int x = x0; x < x1; x++) {
            int tu = clampi((int)((x + 0.5f - left) * duw), 0, img->w - 1);
            if (s->flip) tu = img->w - 1 - tu;
            uint32_t t = src[tu], a = t >> 24;
            if (!a) continue;
            if (zq >= zb[x]) {  // verdeckt
                if (s->xray) d[x] = mix(d[x], s->xray, 110);
                continue;
            }
            uint32_t c = fog ? mix(t & 0xFFFFFF, C.fog, fog) : t & 0xFFFFFF;
            int aa = (int)(a + (a >> 7)) * ga >> 8;
            uint32_t o = d[x];
            if (s->add) {
                uint32_t rr = (o >> 16 & 255) + ((c >> 16 & 255) * (uint32_t)aa >> 8);
                uint32_t gg = (o >> 8 & 255) + ((c >> 8 & 255) * (uint32_t)aa >> 8);
                uint32_t bb = (o & 255) + ((c & 255) * (uint32_t)aa >> 8);
                d[x] = (rr > 255 ? 255 : rr) << 16 | (gg > 255 ? 255 : gg) << 8 | (bb > 255 ? 255 : bb);
            } else {
                d[x] = aa >= 256 ? c : mix(c, o, 256 - aa);
            }
        }
    }
}

static void sprite_pass(void) {
    static sorder ord[BLK_MAX_SPR];
    static float cf[BLK_MAX_SPR][3];
    int n = 0;
    for (int i = 0; i < n_spr; i++) {
        if (SPR[i].shadow) draw_shadow(&SPR[i]);
        float f, r, u;
        to_cam(SPR[i].x, SPR[i].y, SPR[i].z, &f, &r, &u);
        if (f < NEAR + 0.3f || f > C.dist) continue;
        cf[i][0] = f; cf[i][1] = r; cf[i][2] = u;
        ord[n].depth = f; ord[n].i = i; n++;
    }
    qsort(ord, (size_t)n, sizeof ord[0], cmp_far);
    for (int j = 0; j < n; j++) draw_sprite(&SPR[ord[j].i], cf[ord[j].i][0], cf[ord[j].i][1], cf[ord[j].i][2]);
    n_spr = 0;
}

// --- Bild ---------------------------------------------------------------------------------------------
static struct { double ms, ms_coarse, ms_blocks, ms_post, ms_ol, ms_ghost, ms_spr, ms_setup, ms_up; int rays, fills, px, res; } ST;

// Licht-LUT (Helligkeit) und Lichtfarbe (getönter Atlas). Rückgabe: hat sich etwas geändert (Flächen-Cache)?
static bool setup_luts(const blk_view *v) {
    int old[256], oldff[6], oldcut = C.cutk;
    memcpy(old, C.lk, sizeof old);
    memcpy(oldff, C.ff, sizeof oldff);
    float day = floorf(fmaxf(0.0f, fminf(1.0f, v->day)) * 64 + 0.5f) / 64, amb = fmaxf(0.0f, fminf(1.0f, v->ambient));
    float curve[16];
    for (int i = 0; i < 16; i++) curve[i] = powf(0.8f, (float)(15 - i));
    float dk = 0.30f + 0.70f * day;  // Nacht bleibt pastell, nie schwarz
    for (int L = 0; L < 256; L++) {
        float sl = curve[L >> 4] * dk, bl = (L & 15) ? curve[L & 15] : 0.0f;
        C.lk[L] = (int)(fmaxf(fmaxf(sl, bl), amb) * 256);
    }
    C.cutk = C.lk[0xF0] * 215 >> 8;  // Schnittfläche: hell wie ein angeschnittenes Tortenstück
    // Flächenfaktoren: oben 1, unten 0,5, Seiten nach Sonnen-Azimut 0,6..0,9
    C.ff[0] = 256; C.ff[1] = 128;
    static const float nang[4] = {0.0f, 3.14159265f, 1.5707963f, -1.5707963f};  // +x -x +y -y
    for (int i = 0; i < 4; i++) C.ff[2 + i] = (int)(256 * (0.75f + 0.15f * cosf(nang[i] - v->sun)));
    // Lichtfarbe auf 5 Bit je Kanal gerundet: Atlas nur bei spürbarer Änderung neu tönen
    uint32_t tint = v->suncol & 0xF8F8F8u;
    if (tint != tint_cur) {
        tint_cur = tint;
        uint32_t k = (uint32_t)((tint >> 16 & 255) + 8) << 20 | (uint32_t)((tint >> 8 & 255) + 8) << 10 | ((tint & 255) + 8);
        for (int i = 0; i < n_tiles; i++) {
            for (int j = 0; j < P16 * P16; j++) TTX16[i][j] = mul3(TEX16[i][j], k) | (TEX16[i][j] & 0xFF000000u);
            for (int j = 0; j < P8 * P8; j++) TTX8[i][j] = mul3(TEX8[i][j], k) | (TEX8[i][j] & 0xFF000000u);
            for (int j = 0; j < RIP_N; j++) TRIP[i][j] = mul3(RIP[i][j], k) | (RIP[i][j] & 0xFF000000u);
        }
    }
    return memcmp(old, C.lk, sizeof old) || memcmp(oldff, C.ff, sizeof oldff) || oldcut != C.cutk;
}

static void setup_sky(const blk_view *v) {
    for (int iy = C.iy0; iy < C.iy1; iy++) {
        float dx = C.d0[0] + (C.rw * 0.5f) * C.ddx[0] + iy * C.ddy[0];
        float dy = C.d0[1] + (C.rw * 0.5f) * C.ddx[1] + iy * C.ddy[1];
        float dz = C.d0[2] + (C.rw * 0.5f) * C.ddx[2] + iy * C.ddy[2];
        float e = dz / sqrtf(dx * dx + dy * dy + dz * dz);
        uint32_t c;
        if (e >= 0) c = mix(v->fog, v->skytop, (int)(256 * fminf(1.0f, sqrtf(e) * 1.25f)));
        else c = mix(v->fog, v->skylow, (int)(256 * fminf(1.0f, sqrtf(-e) * 1.2f)));
        C.skyrow[iy] = c;
    }
}

static void up2_rows(int ya, int yb) {
    if (C.bg) {   // Himmel wird mitgezeichnet: jede Zeile doppelt breit schreiben (64-Bit-Paare), zweite Zeile kopieren
        for (int iy = ya; iy < yb; iy++) {
            const uint32_t *s = CB2 + iy * OW;
            const uint16_t *sz = ZB2 + iy * OW;
            uint32_t *d0 = dg_fb + iy * 2 * DG_W;
            uint16_t *z0 = ZB + iy * 2 * DG_W;
            for (int ix = 0; ix < C.rw; ix++) {
                const uint64_t c = s[ix];
                const uint32_t zz = sz[ix];
                const uint64_t cc = c | c << 32;
                const uint32_t z2 = zz | zz << 16;
                memcpy(d0 + 2 * ix, &cc, 8);
                memcpy(z0 + 2 * ix, &z2, 4);
            }
            memcpy(d0 + DG_W, d0, sizeof(uint32_t) * 2 * (size_t)C.rw);
            memcpy(z0 + DG_W, z0, sizeof(uint16_t) * 2 * (size_t)C.rw);
        }
        return;
    }
    for (int iy = ya; iy < yb; iy++) {
        const uint32_t *s = CB2 + iy * OW;
        const uint16_t *sz = ZB2 + iy * OW;
        uint32_t *d0 = dg_fb + iy * 2 * DG_W, *d1 = d0 + DG_W;
        uint16_t *z0 = ZB + iy * 2 * DG_W, *z1 = z0 + DG_W;
        for (int ix = 0; ix < C.rw; ix++) {
            uint16_t zz = sz[ix];
            z0[2 * ix] = z0[2 * ix + 1] = z1[2 * ix] = z1[2 * ix + 1] = zz;
            if (zz == ZSKY && !C.bg) continue;
            uint32_t c = s[ix];
            d0[2 * ix] = d0[2 * ix + 1] = d1[2 * ix] = d1[2 * ix + 1] = c;
        }
    }
}
static void up2_strip(int k, void *ctx) {
    (void)ctx;
    const int n = C.iy1 - C.iy0;
    up2_rows(C.iy0 + k * n / 8, C.iy0 + (k + 1) * n / 8);
}

double blk_render(const blk_view *v) {
    double t_start = dg_time_ms();
    // Kamera
    C.res = v->res == 2 ? 2 : 1;
    C.rw = DG_W / C.res; C.rh = DG_H / C.res;
    int y0 = clampi(v->y0, 0, DG_H), h = clampi(v->h, 0, DG_H - y0);
    C.bs = v->refine == 4 || (v->refine != 8 && C.res == 2) ? 4 : 8;
    C.bsh = C.bs == 8 ? 3 : 2;
    int unit = C.bs * C.res;
    y0 = y0 / unit * unit;
    h = (h + unit - 1) / unit * unit;
    if (y0 + h > DG_H) h = (DG_H - y0) / unit * unit;
    C.y0 = y0; C.y1 = y0 + h;
    C.iy0 = y0 / C.res; C.iy1 = (y0 + h) / C.res;
    C.nsx = C.rw / C.bs + 1; C.nby = (C.iy1 - C.iy0) / C.bs; C.nsy = C.nby + 1; C.nbx = C.rw / C.bs;
    float cp = cosf(v->pitch), sp = sinf(v->pitch), cyw = cosf(v->yaw), syw = sinf(v->yaw);
    C.ox = v->x; C.oy = v->y; C.oz = v->z;
    C.fx = cyw * cp; C.fy = syw * cp; C.fz = sp;
    C.rx = -syw; C.ry = cyw; C.rz = 0;
    C.ux = -cyw * sp; C.uy = -syw * sp; C.uz = cp;
    float fov = v->fov > 0.2f && v->fov < 3.0f ? v->fov : 1.2f;
    C.focal = (DG_W * 0.5f) / tanf(fov * 0.5f);
    C.cxs = DG_W * 0.5f; C.cys = y0 + h * 0.5f;
    float R = (float)C.res, ik = R / C.focal;
    float a0 = (0.5f * R - C.cxs) / C.focal, b0 = (C.cys - 0.5f * R) / C.focal;
    float fw[3] = {C.fx, C.fy, C.fz}, rt[3] = {C.rx, C.ry, C.rz}, up[3] = {C.ux, C.uy, C.uz};
    for (int i = 0; i < 3; i++) {
        C.d0[i] = fw[i] + a0 * rt[i] + b0 * up[i];
        C.ddx[i] = rt[i] * ik;
        C.ddy[i] = -up[i] * ik;
    }
    C.dist = fmaxf(4.0f, fminf(v->dist, 250.0f));
    C.fogstart = fminf(v->fogstart, C.dist - 1);
    C.fogs8 = (int)(C.fogstart * 256);
    C.fogk = (int)(256.0f * 65536.0f / ((C.dist - C.fogstart) * 256.0f));
    C.fog = v->fog;
    C.bg = v->bg; C.ao = v->ao; C.exact = v->exact;
    C.outline = v->outline; C.outline_a = clampi(v->outline_a, 0, 255);
    C.ghost_a = clampi(v->ghost_a, 0, 255);
    C.tick = v->tick;
    C.skip = v->skip;
    C.fogsky = v->fogsky;
    C.frame++;
    // Mip: unter ~12 Pixel pro Block die 8×8-Stufe
    C.mip_t8 = (int)(C.focal / (C.res * 12.0f) * 256 * v->mipk);
    // Rip-Map: bis 1 Texel je Pixel und Richtung scharf (mipk > 1: später mitteln, schärfer, eher Moiré)
    { float th = v->mipk > 0.1f ? v->mipk : 1.0f; C.ripk = 1.0f / (th * th); }
    C.ripblend = !v->mipnear;
    // Umriss ab ~6 px pro Block (2·mip_t8) ausblenden, ab ~3 px (4·mip_t8) ganz weg. HD: Linie C.pk Bildpixel breit,
    // Pixelmaß und Ausblenden wie in Grundauflösung
    C.pk = blk_k();
    C.olw = maxi(1, C.pk / C.res);
    int olt = C.pk == 1 ? C.mip_t8 : (int)(C.focal / (maxi(C.res, C.pk) * 12.0f) * 256 * v->mipk);
    C.ol_far0 = 2 * olt; C.ol_far1 = 4 * olt;
    // Schnitt
    C.cut = v->cut;
    if (C.cut) {
        C.cutx = v->cutx; C.cuty = v->cuty;
        C.cutr2 = v->cutr * v->cutr;
        C.cutr = v->cutr;
        float hl = sqrtf(C.fx * C.fx + C.fy * C.fy);
        C.cfx = hl > 1e-4f ? C.fx / hl : 1; C.cfy = hl > 1e-4f ? C.fy / hl : 0;
        C.cfront = v->cutfront;
        C.cutz_above = (int)floorf(v->cutz) + (int)floorf(v->cutabove + 0.5f);
        if (v->cutr <= 0) C.cutz_above = 1 << 20;
        C.ray2 = v->cutray * v->cutray;
        float gx = v->cutx - C.ox, gy = v->cuty - C.oy, gz = v->cutz + 0.5f - C.oz;
        float l2 = gx * gx + gy * gy + gz * gz;
        C.sgx = gx; C.sgy = gy; C.sgz = gz; C.sginv = l2 > 1e-6f ? 1.0f / l2 : 0;
        C.sgmax = l2 > 1e-6f ? 1.0f - 0.35f / sqrtf(l2) : 0;  // kurz vor der Figurmitte aufhören (Zelle davor wird frei)
        C.ray_zmin = (int)floorf(v->cutz);
    }
    bool lut_changed = setup_luts(v);
    if (W.blk && W.light_stale) blk_light_all();
    if (lut_changed || C.ao_last != C.ao) { C.lutep++; C.ao_last = C.ao; }
    if (W.blk) bbox_update();
    C.bbf[0] = (float)W.bb[0]; C.bbf[1] = (float)W.bb[1]; C.bbf[2] = (float)W.bb[2];
    C.bbf[3] = (float)W.bb[3]; C.bbf[4] = (float)W.bb[4]; C.bbf[5] = (float)W.bb[5];
    if (!W.blk) { memset(C.bbf, 0, sizeof C.bbf); }
    setup_sky(v);
    C.valid = true;
    // Ziel
    if (C.res == 1) { OC = dg_fb; OZ = ZB; OW = DG_W; } else { OC = CB2; OZ = ZB2; OW = DG_W / 2; }
    for (int i = 0; i < NT; i++) TS[i].rays = TS[i].fills = TS[i].px = TS[i].pone = TS[i].pmulti = TS[i].pgen = TS[i].kmiss = 0;
    // 1. Grobraster, 2. Blöcke – je auf allen Kernen
    double t1 = dg_time_ms(), t2, t3;
    ST.ms_setup = t1 - t_start;
    bool one = v->threads == 1;
#define PAR(job) do { atomic_store(&next_row, 0); if (one) job(&TS[0]); else { par_job = job; dg_par_for(NT, par_tramp, NULL); } } while (0)
    if (C.exact) {
        memset(OB, 1, sizeof OB);
        PAR(job_exact);
        t2 = t3 = dg_time_ms();
    } else {
        PAR(job_coarse);          // 1. Grobraster: Sichtbarkeit
        build_faces(&TS[0]);      // 2. Flächenliste
        t2 = dg_time_ms();
        PAR(job_raster);          // 3. Flächen füllen
        PAR(job_trace);           // 4. Reste mit Strahlen
        t3 = dg_time_ms();
    }
    double t4 = dg_time_ms();
    if (C.outline_a > 0) { PAR(job_outline_mark); PAR(job_outline_apply); }
    ST.ms_ol = dg_time_ms() - t4;
#undef PAR
    ST.ms_coarse = t2 - t1; ST.ms_blocks = t3 - t2;
    t4 = dg_time_ms();
    if (C.res == 2) {  // hochskalieren (Farbe + Tiefe), Zeilenbänder auf allen Kernen
        if (one) up2_rows(C.iy0, C.iy1);
        else dg_par_for(8, up2_strip, NULL);
    }
    ST.ms_up = dg_time_ms() - t4;
    t4 = dg_time_ms();
    if (W.blk) ghost_pass();
    ST.ms_ghost = dg_time_ms() - t4;
    ST.rays = ST.fills = ST.px = 0;
    for (int i = 0; i < NT; i++) ST.rays += TS[i].rays, ST.fills += TS[i].fills, ST.px += TS[i].px;
    ST.res = C.res;
    keep_valid = v->keep;
    if (keep_valid) {
        memcpy(KEEPC + C.y0 * DG_W, dg_fb + C.y0 * DG_W, sizeof(uint32_t) * (size_t)(C.y1 - C.y0) * DG_W);
        memcpy(KEEPZ + C.y0 * DG_W, ZB + C.y0 * DG_W, sizeof(uint16_t) * (size_t)(C.y1 - C.y0) * DG_W);
    }
    t4 = dg_time_ms();
    box_pass();
    sprite_pass();
    ST.ms_spr = dg_time_ms() - t4;
    ST.ms = dg_time_ms() - t_start;
    ST.ms_post = ST.ms - ST.ms_coarse - ST.ms_blocks;
    return ST.ms;
}

double blk_redraw(void) {
    double t_start = dg_time_ms();
    if (!keep_valid || !C.valid) { n_spr = 0; n_box = 0; return 0; }
    memcpy(dg_fb + C.y0 * DG_W, KEEPC + C.y0 * DG_W, sizeof(uint32_t) * (size_t)(C.y1 - C.y0) * DG_W);
    memcpy(ZB + C.y0 * DG_W, KEEPZ + C.y0 * DG_W, sizeof(uint16_t) * (size_t)(C.y1 - C.y0) * DG_W);
    box_pass();
    sprite_pass();
    return dg_time_ms() - t_start;
}

// =====================================================================================================
// Speichern: Kopf + Größe + RLE der Blöcke und Hologramme (in x,y,z-Reihenfolge, unabhängig vom Swizzle)
// =====================================================================================================
static bool rle_write(FILE *f, const uint8_t *arr) {
    int run = 0, cur = -1;
    for (int z = 0; z < W.h; z++)
        for (int y = 0; y < W.d; y++)
            for (int x = 0; x < W.w; x++) {
                int v = arr[CI(x, y, z)];
                if (v == cur && run < 65535) { run++; continue; }
                if (run) { uint8_t b[3] = {(uint8_t)(run & 255), (uint8_t)(run >> 8), (uint8_t)cur}; if (fwrite(b, 1, 3, f) != 3) return false; }
                cur = v; run = 1;
            }
    if (run) { uint8_t b[3] = {(uint8_t)(run & 255), (uint8_t)(run >> 8), (uint8_t)cur}; if (fwrite(b, 1, 3, f) != 3) return false; }
    return true;
}

static bool rle_read(FILE *f, uint8_t *arr) {
    int n = W.w * W.d * W.h, i = 0;
    while (i < n) {
        uint8_t b[3];
        if (fread(b, 1, 3, f) != 3) return false;
        int run = b[0] | b[1] << 8;
        if (!run || i + run > n) return false;
        for (int k = 0; k < run; k++, i++) {
            int x = i % W.w, y = (i / W.w) % W.d, z = i / (W.w * W.d);
            arr[CI(x, y, z)] = b[2];
        }
    }
    return true;
}

static bool rle2_write(FILE *f, const uint8_t *arr, int n) {
    int run = 0, cur = -1;
    for (int i = 0; i < n; i++) {
        int v = arr[i];
        if (v == cur && run < 65535) { run++; continue; }
        if (run) { uint8_t b[3] = {(uint8_t)(run & 255), (uint8_t)(run >> 8), (uint8_t)cur}; if (fwrite(b, 1, 3, f) != 3) return false; }
        cur = v; run = 1;
    }
    if (run) { uint8_t b[3] = {(uint8_t)(run & 255), (uint8_t)(run >> 8), (uint8_t)cur}; if (fwrite(b, 1, 3, f) != 3) return false; }
    return true;
}
static bool rle2_read(FILE *f, uint8_t *arr, int n) {
    int i = 0;
    while (i < n) {
        uint8_t b[3];
        if (fread(b, 1, 3, f) != 3) return false;
        int run = b[0] | b[1] << 8;
        if (!run || i + run > n) return false;
        memset(arr + i, b[2], (size_t)run);
        i += run;
    }
    return true;
}

// DGBLK2: wie DGBLK1, danach Biome + Erkundet (RLE je Säule) und ein Zusatztext (u32 Länge + Bytes)
bool blk_save_ex(const char *path, const char *extra, size_t n) {
    if (!W.blk) return false;
    char tmp[700];
    snprintf(tmp, sizeof tmp, "%s.tmp", path);
    FILE *f = fopen(tmp, "wb");
    if (!f) return false;
    uint8_t hd[14] = {'D', 'G', 'B', 'L', 'K', '2', 0, 0, (uint8_t)(W.w & 255), (uint8_t)(W.w >> 8),
                      (uint8_t)(W.d & 255), (uint8_t)(W.d >> 8), (uint8_t)W.h, 0};
    uint8_t ln[4] = {(uint8_t)(n & 255), (uint8_t)(n >> 8 & 255), (uint8_t)(n >> 16 & 255), (uint8_t)(n >> 24 & 255)};
    bool ok = fwrite(hd, 1, sizeof hd, f) == sizeof hd && rle_write(f, W.blk) && rle_write(f, W.ghost) &&
              rle2_write(f, W.bio, W.w * W.d) && rle2_write(f, W.seen, W.w * W.d) && fwrite(ln, 1, 4, f) == 4 &&
              (n == 0 || fwrite(extra, 1, n, f) == n);
    ok = fclose(f) == 0 && ok;
    if (!ok) { remove(tmp); return false; }
    remove(path);
    return rename(tmp, path) == 0;
}

bool blk_load_ex(const char *path, char **extra, size_t *n) {
    *extra = NULL; *n = 0;
    FILE *f = fopen(path, "rb");
    if (!f) return false;
    uint8_t hd[14];
    bool ok = fread(hd, 1, sizeof hd, f) == sizeof hd && (!memcmp(hd, "DGBLK1", 6) || !memcmp(hd, "DGBLK2", 6));
    if (ok) {
        int w = hd[8] | hd[9] << 8, d = hd[10] | hd[11] << 8, h = hd[12];
        ok = blk_world(w, d, h) && rle_read(f, W.blk) && rle_read(f, W.ghost);
        if (ok && hd[5] == '2') {
            uint8_t ln[4];
            ok = rle2_read(f, W.bio, W.w * W.d) && rle2_read(f, W.seen, W.w * W.d) && fread(ln, 1, 4, f) == 4;
            size_t m = ok ? (size_t)ln[0] | (size_t)ln[1] << 8 | (size_t)ln[2] << 16 | (size_t)ln[3] << 24 : 0;
            if (ok && m > 0 && m < (64u << 20)) {
                char *buf = malloc(m + 1);
                if (buf && fread(buf, 1, m, f) == m) { buf[m] = 0; *extra = buf; *n = m; }
                else { free(buf); ok = false; }
            }
        }
    }
    fclose(f);
    if (!ok) { if (W.blk) memset(W.blk, 0, (size_t)W.ncell); free(*extra); *extra = NULL; *n = 0; return false; }
    recount();
    ghost_rebuild();
    blk_light_all();
    return true;
}

bool blk_save(const char *path) {
    if (!W.blk) return false;
    char tmp[700];
    snprintf(tmp, sizeof tmp, "%s.tmp", path);
    FILE *f = fopen(tmp, "wb");
    if (!f) return false;
    uint8_t hd[14] = {'D', 'G', 'B', 'L', 'K', '1', 0, 0, (uint8_t)(W.w & 255), (uint8_t)(W.w >> 8),
                      (uint8_t)(W.d & 255), (uint8_t)(W.d >> 8), (uint8_t)W.h, 0};
    bool ok = fwrite(hd, 1, sizeof hd, f) == sizeof hd && rle_write(f, W.blk) && rle_write(f, W.ghost);
    ok = fclose(f) == 0 && ok;
    if (!ok) { remove(tmp); return false; }
    remove(path);
    return rename(tmp, path) == 0;
}

bool blk_load(const char *path) {
    FILE *f = fopen(path, "rb");
    if (!f) return false;
    uint8_t hd[14];
    bool ok = fread(hd, 1, sizeof hd, f) == sizeof hd && !memcmp(hd, "DGBLK1", 6);
    if (ok) {
        int w = hd[8] | hd[9] << 8, d = hd[10] | hd[11] << 8, h = hd[12];
        ok = blk_world(w, d, h) && rle_read(f, W.blk) && rle_read(f, W.ghost);
    }
    fclose(f);
    if (!ok) { if (W.blk) memset(W.blk, 0, (size_t)W.ncell); return false; }
    recount();
    ghost_rebuild();
    blk_light_all();
    return true;
}

// =====================================================================================================
// Lua-API
// =====================================================================================================
static float finite_or(float v, float def) { return v == v && v < 1e7f && v > -1e7f ? v : def; }
static float opt_num(lua_State *L, int t, const char *k, float def) {
    lua_getfield(L, t, k);
    float v = lua_isnumber(L, -1) ? finite_or((float)lua_tonumber(L, -1), def) : def;
    lua_pop(L, 1);
    return v;
}
static bool opt_bool(lua_State *L, int t, const char *k, bool def) {
    lua_getfield(L, t, k);
    bool v = lua_isnil(L, -1) ? def : lua_toboolean(L, -1);
    lua_pop(L, 1);
    return v;
}
static uint32_t opt_color(lua_State *L, int t, const char *k, uint32_t def) {
    lua_getfield(L, t, k);
    uint32_t v = lua_isnoneornil(L, -1) ? def : dg_lua_color(L, lua_gettop(L));
    lua_pop(L, 1);
    return v;
}
static int ci_arg(lua_State *L, int i) {
    lua_Number v = luaL_checknumber(L, i);
    if (!(v > -1e6)) return -1000000;
    if (v > 1e6) return 1000000;
    return (int)floor(v);
}
static float cf_arg(lua_State *L, int i) { return finite_or((float)luaL_checknumber(L, i), 0); }

static int l_world(lua_State *L) {
    lua_pushboolean(L, blk_world((int)luaL_checkinteger(L, 1), (int)luaL_checkinteger(L, 2), (int)luaL_checkinteger(L, 3)));
    return 1;
}
static int l_size(lua_State *L) { lua_pushinteger(L, W.w); lua_pushinteger(L, W.d); lua_pushinteger(L, W.h); return 3; }

static int l_atlas(lua_State *L) {
    const dg_image *img = dg_lua_image(L, luaL_checkstring(L, 1));
    if (!blk_atlas(img, (int)luaL_optinteger(L, 2, 16))) return luaL_error(L, "blk.atlas: Bild fehlt oder Kachelgröße ungültig");
    lua_pushinteger(L, n_tiles);
    return 1;
}

// blk.types{ [id] = {all=, top=, side=, bottom=, px=, nx=, py=, ny=, solid=true, opaque=, cutout=, fall=, emit=, hard=, color=} }
static int l_types(lua_State *L) {
    luaL_checktype(L, 1, LUA_TTABLE);
    lua_pushnil(L);
    while (lua_next(L, 1)) {
        if (lua_isinteger(L, -2) && lua_istable(L, -1)) {
            int id = (int)lua_tointeger(L, -2), t = lua_gettop(L);
            if (id > 0 && id < BLK_MAX_TYPES) {
                blk_type bt;
                memset(&bt, 0, sizeof bt);
                int all = (int)opt_num(L, t, "all", 0);
                int side = (int)opt_num(L, t, "side", (float)all);
                bt.tile[0] = (uint8_t)clampi((int)opt_num(L, t, "top", (float)all), 0, 255);
                bt.tile[1] = (uint8_t)clampi((int)opt_num(L, t, "bottom", (float)all), 0, 255);
                bt.tile[2] = (uint8_t)clampi((int)opt_num(L, t, "px", (float)side), 0, 255);
                bt.tile[3] = (uint8_t)clampi((int)opt_num(L, t, "nx", (float)side), 0, 255);
                bt.tile[4] = (uint8_t)clampi((int)opt_num(L, t, "py", (float)side), 0, 255);
                bt.tile[5] = (uint8_t)clampi((int)opt_num(L, t, "ny", (float)side), 0, 255);
                bool solid = opt_bool(L, t, "solid", true);
                bt.flags = (uint8_t)((solid ? BLK_SOLID : 0) | (opt_bool(L, t, "opaque", solid) ? BLK_OPAQUE : 0) |
                                     (opt_bool(L, t, "cutout", false) ? BLK_CUTOUT : 0) | (opt_bool(L, t, "fall", false) ? BLK_FALL : 0));
                int emit = clampi((int)opt_num(L, t, "emit", 0), 0, 15);
                if (emit) { bt.flags |= BLK_EMIT; bt.light = (uint8_t)emit; }
                bt.hardness = (uint8_t)clampi((int)opt_num(L, t, "hard", 1), 0, 255);
                bt.rgb = opt_color(L, t, "color", 0);
                blk_define(id, &bt);
            }
        }
        lua_pop(L, 1);
    }
    if (W.blk) W.light_stale = true;
    return 0;
}

static int l_get(lua_State *L) { lua_pushinteger(L, blk_get(ci_arg(L, 1), ci_arg(L, 2), ci_arg(L, 3))); return 1; }
static int l_set(lua_State *L) { blk_set(ci_arg(L, 1), ci_arg(L, 2), ci_arg(L, 3), (int)luaL_checkinteger(L, 4)); return 0; }
static int l_fill(lua_State *L) {
    blk_fill(ci_arg(L, 1), ci_arg(L, 2), ci_arg(L, 3), ci_arg(L, 4), ci_arg(L, 5), ci_arg(L, 6), (int)luaL_checkinteger(L, 7));
    return 0;
}
static int l_ghost(lua_State *L) { blk_ghost(ci_arg(L, 1), ci_arg(L, 2), ci_arg(L, 3), (int)luaL_checkinteger(L, 4)); return 0; }
static int l_ghostget(lua_State *L) { lua_pushinteger(L, blk_ghost_get(ci_arg(L, 1), ci_arg(L, 2), ci_arg(L, 3))); return 1; }
static int l_ghostclear(lua_State *L) { (void)L; blk_ghost_clear(); return 0; }

// blk.gen{seed=, cx=, cy=, radius=, rim=, base=, hills=, scale=, octaves=, bottom=, drop=, layers={{id,tiefe},...},
//         strata={{id,dicke},...}, wave=, cave={id=0, thresh=0.62, scale=6, top=3}, floor={id, dicke}}
static int l_gen(lua_State *L) {
    luaL_checktype(L, 1, LUA_TTABLE);
    if (!W.blk) return luaL_error(L, "blk.gen: erst blk.world");
    blk_gen_island g;
    memset(&g, 0, sizeof g);
    lua_getfield(L, 1, "seed");
    g.seed = (uint32_t)(lua_isinteger(L, -1) ? lua_tointeger(L, -1) : (lua_Integer)finite_or((float)lua_tonumber(L, -1), 1));
    lua_pop(L, 1);
    g.cx = (int)opt_num(L, 1, "cx", W.w / 2.0f); g.cy = (int)opt_num(L, 1, "cy", W.d / 2.0f);
    g.radius = (int)opt_num(L, 1, "radius", mini(W.w, W.d) / 2.0f - 2);
    g.rim = (int)opt_num(L, 1, "rim", 12);
    g.base = (int)opt_num(L, 1, "base", W.h * 0.6f);
    g.hills = (int)opt_num(L, 1, "hills", 4);
    g.scale = (int)opt_num(L, 1, "scale", 16);
    g.octaves = (int)opt_num(L, 1, "octaves", 3);
    g.bottom = (int)opt_num(L, 1, "bottom", W.h * 0.4f);
    g.drop = (int)(opt_num(L, 1, "drop", 3) * 65536);
    g.wave = (int)opt_num(L, 1, "wave", 1);
    const char *lists[2] = {"layers", "strata"};
    for (int li = 0; li < 2; li++) {
        lua_getfield(L, 1, lists[li]);
        if (lua_istable(L, -1)) {
            int n = (int)lua_rawlen(L, -1), maxn = li ? 16 : 8;
            for (int i = 0; i < n && i < maxn; i++) {
                lua_rawgeti(L, -1, i + 1);
                if (lua_istable(L, -1)) {
                    lua_rawgeti(L, -1, 1); int id = (int)lua_tointeger(L, -1); lua_pop(L, 1);
                    lua_rawgeti(L, -1, 2); int dd = (int)lua_tointeger(L, -1); lua_pop(L, 1);
                    if (li == 0) { g.layer_id[g.n_layers] = id; g.layer_depth[g.n_layers++] = dd; }
                    else { g.strata_id[g.n_strata] = id; g.strata_h[g.n_strata++] = dd; }
                }
                lua_pop(L, 1);
            }
        }
        lua_pop(L, 1);
    }
    lua_getfield(L, 1, "cave");
    if (lua_istable(L, -1)) {
        int t = lua_gettop(L);
        g.cave_id = (int)opt_num(L, t, "id", 0);
        g.cave_thresh = (int)(opt_num(L, t, "thresh", 0.7f) * 65536);
        g.cave_scale = (int)opt_num(L, t, "scale", 6);
        g.cave_top = (int)opt_num(L, t, "top", 3);
    }
    lua_pop(L, 1);
    lua_getfield(L, 1, "floor");
    if (lua_istable(L, -1)) {
        lua_rawgeti(L, -1, 1); g.floor_id = (int)lua_tointeger(L, -1); lua_pop(L, 1);
        lua_rawgeti(L, -1, 2); g.floor_h = lua_isinteger(L, -1) ? (int)lua_tointeger(L, -1) : 1; lua_pop(L, 1);
    }
    lua_pop(L, 1);
    blk_gen(&g);
    return 0;
}

// blk.noise(x, y [, z], seed, scale) -> 0..1
static int l_noise(lua_State *L) {
    int n = lua_gettop(L);
    int32_t x = (int32_t)luaL_checkinteger(L, 1), y = (int32_t)luaL_checkinteger(L, 2), z = 0;
    int si = 3;
    if (n >= 5) { z = (int32_t)luaL_checkinteger(L, 3); si = 4; }
    uint32_t seed = (uint32_t)luaL_checkinteger(L, si);
    int scale = (int)luaL_checkinteger(L, si + 1);
    lua_pushnumber(L, blk_noise(x, y, z, seed, scale) / 65536.0);
    return 1;
}
// blk.hash(x, y, z, seed) -> 0..65535 (ganzzahlig, bitgleich)
static int l_hash(lua_State *L) {
    lua_pushinteger(L, blk_hash((int32_t)luaL_checkinteger(L, 1), (int32_t)luaL_checkinteger(L, 2), (int32_t)luaL_checkinteger(L, 3),
                                (uint32_t)luaL_checkinteger(L, 4)) >> 16);
    return 1;
}
static int l_reach(lua_State *L) {
    lua_pushboolean(L, blk_reach(ci_arg(L, 1), ci_arg(L, 2), ci_arg(L, 3), ci_arg(L, 4), ci_arg(L, 5), ci_arg(L, 6),
                                 (int)luaL_optinteger(L, 7, 255)));
    return 1;
}

static int l_cast(lua_State *L) {
    blk_hit h;
    cast_solid_only = lua_toboolean(L, 8);
    bool hit = blk_cast(cf_arg(L, 1), cf_arg(L, 2), cf_arg(L, 3), cf_arg(L, 4), cf_arg(L, 5), cf_arg(L, 6),
                        finite_or((float)luaL_optnumber(L, 7, 64), 64), &h);
    cast_solid_only = false;
    if (!hit) { lua_pushnil(L); return 1; }
    lua_pushinteger(L, h.x); lua_pushinteger(L, h.y); lua_pushinteger(L, h.z); lua_pushinteger(L, h.face);
    lua_pushinteger(L, h.px); lua_pushinteger(L, h.py); lua_pushinteger(L, h.pz); lua_pushinteger(L, h.id);
    lua_pushnumber(L, h.dist);
    return 9;
}

static int l_move(lua_State *L) {
    float x = cf_arg(L, 1), y = cf_arg(L, 2), z = cf_arg(L, 3);
    int fl = blk_move(&x, &y, &z, cf_arg(L, 4), cf_arg(L, 5), cf_arg(L, 6), cf_arg(L, 7), cf_arg(L, 8));
    lua_pushnumber(L, x); lua_pushnumber(L, y); lua_pushnumber(L, z); lua_pushinteger(L, fl);
    return 4;
}

static int l_group(lua_State *L) {
    static int out[3 * 4096];
    int n = blk_group(ci_arg(L, 1), ci_arg(L, 2), ci_arg(L, 3), (int)luaL_optinteger(L, 4, 64), out);
    lua_pushinteger(L, n);
    lua_createtable(L, n * 3, 0);
    for (int i = 0; i < n * 3; i++) { lua_pushinteger(L, out[i]); lua_rawseti(L, -2, i + 1); }
    return 2;
}

// blk.step([wobble=12, fall=4]) -> { {"wobble"|"fall"|"land"|"lost", x, y, z, id}, ... }
static int l_step(lua_State *L) {
    static int ev[5 * 256];
    static const char *const names[] = {"wobble", "fall", "land", "lost"};
    int n = blk_step(ev, 256, (int)luaL_optinteger(L, 1, 12), (int)luaL_optinteger(L, 2, 4));
    lua_createtable(L, n, 0);
    for (int i = 0; i < n; i++) {
        lua_createtable(L, 5, 0);
        lua_pushstring(L, names[ev[i * 5]]); lua_rawseti(L, -2, 1);
        for (int k = 1; k < 5; k++) { lua_pushinteger(L, ev[i * 5 + k]); lua_rawseti(L, -2, k + 1); }
        lua_rawseti(L, -2, i + 1);
    }
    return 1;
}

static int l_top(lua_State *L) {
    int z = blk_ztop(ci_arg(L, 1), ci_arg(L, 2), (int)luaL_optinteger(L, 3, W.h - 1));
    if (z < 0) lua_pushnil(L); else lua_pushinteger(L, z);
    return 1;
}
static int l_lightall(lua_State *L) { (void)L; blk_light_all(); return 0; }
static int l_light(lua_State *L) { (void)L; lua_pushinteger(L, 0); return 1; }  // Licht wird sofort nachgezogen
static int l_lightat(lua_State *L) {
    int v = blk_light(ci_arg(L, 1), ci_arg(L, 2), ci_arg(L, 3));
    lua_pushinteger(L, v >> 4); lua_pushinteger(L, v & 15);
    return 2;
}

// blk.sprite(name, x, y, z [, {size=1, flip=, shadow=, xray=farbe|true, alpha=, blend="add", bright=, snap=}])
static int l_sprite(lua_State *L) {
    blk_sprite s;
    memset(&s, 0, sizeof s);
    s.img = dg_lua_image(L, luaL_checkstring(L, 1));
    s.x = cf_arg(L, 2); s.y = cf_arg(L, 3); s.z = cf_arg(L, 4);
    s.size = 1; s.alpha = 255;
    if (lua_istable(L, 5)) {
        s.size = opt_num(L, 5, "size", 1);
        s.alpha = (int)opt_num(L, 5, "alpha", 255);
        s.flip = opt_bool(L, 5, "flip", false);
        s.shadow = opt_bool(L, 5, "shadow", false);
        s.bright = opt_bool(L, 5, "bright", false);
        s.snap = opt_bool(L, 5, "snap", false);
        lua_getfield(L, 5, "xray");
        if (lua_isboolean(L, -1)) s.xray = lua_toboolean(L, -1) ? 0x01c38cffu : 0;
        else if (!lua_isnil(L, -1)) s.xray = dg_lua_color(L, lua_gettop(L)) | 0x01000000u;
        lua_pop(L, 1);
        lua_getfield(L, 5, "blend");
        s.add = lua_isstring(L, -1) && !strcmp(lua_tostring(L, -1), "add");
        lua_pop(L, 1);
    }
    if (s.img && s.size > 0) blk_sprite_add(&s);
    return 0;
}

// blk.box(x, y, z, farbe [, alpha=255, x1, y1, z1]) – Umriss einer Zelle (oder eines Quaders), nur für das nächste Bild
static int l_box(lua_State *L) {
    int x = ci_arg(L, 1), y = ci_arg(L, 2), z = ci_arg(L, 3);
    uint32_t c = dg_lua_color(L, 4);
    int a = (int)luaL_optinteger(L, 5, 255);
    int x1 = lua_isnoneornil(L, 6) ? x : ci_arg(L, 6), y1 = lua_isnoneornil(L, 7) ? y : ci_arg(L, 7), z1 = lua_isnoneornil(L, 8) ? z : ci_arg(L, 8);
    blk_box(x, y, z, x1, y1, z1, c, a);
    return 0;
}

static void box_from(lua_State *L, int t, const char *k, uint32_t def) {
    lua_getfield(L, t, k);
    if (lua_istable(L, -1)) {
        int b = lua_gettop(L), v[4];
        for (int i = 0; i < 4; i++) { lua_rawgeti(L, b, i + 1); v[i] = lua_isnumber(L, -1) ? (int)floor(lua_tonumber(L, -1)) : -1; lua_pop(L, 1); }
        lua_rawgeti(L, b, 4);
        uint32_t c = lua_isnil(L, -1) ? def : dg_lua_color(L, lua_gettop(L));
        lua_pop(L, 1);
        blk_box(v[0], v[1], v[2], v[0], v[1], v[2], c, 255);
    }
    lua_pop(L, 1);
}

// blk.render{x=, y=, z=, yaw=, pitch=, fov=1.2, dist=48, fogstart=32, fog=, skytop=, skylow=, bg=true, day=1, sun=0.8,
//            suncol=, lampcol=, ambient=0.22, res=1, exact=false, ao=true, outline=0x2a1030, outlinea=0 ,
//            cut={x=,y=,z=, r=6, above=1, ray=0}, cursor={x,y,z,farbe}, cursor2=..., ghost=150, keep=false, y0=0, h=240, tick=}
static int l_render(lua_State *L) {
    luaL_checktype(L, 1, LUA_TTABLE);
    blk_view v;
    memset(&v, 0, sizeof v);
    v.x = opt_num(L, 1, "x", W.w * 0.5f); v.y = opt_num(L, 1, "y", -8); v.z = opt_num(L, 1, "z", W.h * 0.8f);
    v.yaw = opt_num(L, 1, "yaw", 1.5708f); v.pitch = opt_num(L, 1, "pitch", -0.7f);
    if (v.pitch > 1.55f) v.pitch = 1.55f;
    if (v.pitch < -1.55f) v.pitch = -1.55f;
    v.fov = opt_num(L, 1, "fov", 1.2f);
    v.dist = opt_num(L, 1, "dist", 48); v.fogstart = opt_num(L, 1, "fogstart", 32);
    v.fog = opt_color(L, 1, "fog", 0xf9d8e8); v.skytop = opt_color(L, 1, "skytop", 0x9fd4ff);
    v.skylow = opt_color(L, 1, "skylow", 0xfff0f6);
    v.bg = opt_bool(L, 1, "bg", true);
    v.day = opt_num(L, 1, "day", 1); v.sun = opt_num(L, 1, "sun", 0.8f);
    v.suncol = opt_color(L, 1, "suncol", 0xffffff); v.lampcol = opt_color(L, 1, "lampcol", 0xffd8a0);
    v.ambient = opt_num(L, 1, "ambient", 0.22f);
    v.res = (int)opt_num(L, 1, "res", 1);
    v.exact = opt_bool(L, 1, "exact", false);
    v.threads = (int)opt_num(L, 1, "threads", 2);
    v.refine = (int)opt_num(L, 1, "refine", 0);
    v.ao = opt_bool(L, 1, "ao", true);
    v.outline = opt_color(L, 1, "outline", 0x2a1030);
    v.outline_a = (int)opt_num(L, 1, "outlinea", 0);
    v.ghost_a = (int)opt_num(L, 1, "ghost", 150);
    v.keep = opt_bool(L, 1, "keep", false);
    const int k = blk_k();
    if (k == 1) { v.y0 = (int)opt_num(L, 1, "y0", 0); v.h = (int)opt_num(L, 1, "h", DG_H); }
    else {  // HD: Zielbereich in Lua-Pixeln
        float y0 = opt_num(L, 1, "y0", 0), h = opt_num(L, 1, "h", (float)DG_H / k);
        v.y0 = (int)floorf(y0 * k); v.h = (int)floorf((y0 + h) * k) - v.y0;
    }
    v.tick = (int)opt_num(L, 1, "tick", (float)(C.frame & 0xFFFF));
    v.skip = clampi((int)opt_num(L, 1, "skip", 0), 0, BLK_MAX_TYPES - 1);
    dbg_mark = opt_bool(L, 1, "mark", false);
    v.mipk = opt_num(L, 1, "mipk", 1);
    v.mipnear = !opt_bool(L, 1, "mipblend", true);
    v.fogsky = opt_bool(L, 1, "fogsky", false);
    lua_getfield(L, 1, "cut");
    if (lua_istable(L, -1)) {
        int t = lua_gettop(L);
        v.cut = true;
        v.cutx = opt_num(L, t, "x", 0); v.cuty = opt_num(L, t, "y", 0); v.cutz = opt_num(L, t, "z", 0);
        v.cutr = opt_num(L, t, "r", 6); v.cutabove = opt_num(L, t, "above", 1); v.cutray = opt_num(L, t, "ray", 0);
        v.cutfront = opt_num(L, t, "front", 0);
    }
    lua_pop(L, 1);
    box_from(L, 1, "cursor", 0xffffff);
    box_from(L, 1, "cursor2", 0x9fd8ff);
    lua_pushnumber(L, blk_render(&v));
    return 1;
}

static int l_redraw(lua_State *L) { lua_pushnumber(L, blk_redraw()); return 1; }

static int l_project(lua_State *L) {
    float sx, sy, sc, d;
    if (!blk_project(cf_arg(L, 1), cf_arg(L, 2), cf_arg(L, 3), &sx, &sy, &sc, &d)) { lua_pushnil(L); return 1; }
    const int k = blk_k();
    if (k > 1) { const float ik = 1.0f / k; sx *= ik; sy *= ik; sc *= ik; }  // HD: Lua-Pixel
    lua_pushnumber(L, sx); lua_pushnumber(L, sy); lua_pushnumber(L, sc); lua_pushnumber(L, d);
    return 4;
}

// blk.depth(sx, sy) -> Tiefe der Welt am Bildschirmpixel (nil = Himmel)
static int l_depth(lua_State *L) {
    int x = ci_arg(L, 1), y = ci_arg(L, 2);
    const int k = blk_k();
    if (k > 1) {  // HD: Lua-Pixel -> Bildpixel (oben links im k×k-Block)
        lua_Number fx = luaL_checknumber(L, 1) * k, fy = luaL_checknumber(L, 2) * k;
        x = fx > -1e6 && fx < 1e6 ? (int)floor(fx) : -1; y = fy > -1e6 && fy < 1e6 ? (int)floor(fy) : -1;
    }
    if (x < 0 || x >= DG_W || y < 0 || y >= DG_H || ZB[y * DG_W + x] >= ZFOG) { lua_pushnil(L); return 1; }
    lua_pushnumber(L, ZB[y * DG_W + x] / 256.0);
    return 1;
}

static int l_stats(lua_State *L) {
    lua_createtable(L, 0, 5);
    lua_pushnumber(L, ST.ms); lua_setfield(L, -2, "ms");
    lua_pushinteger(L, ST.rays); lua_setfield(L, -2, "rays");
    lua_pushinteger(L, ST.fills); lua_setfield(L, -2, "fills");
    lua_pushinteger(L, ST.px); lua_setfield(L, -2, "px");
    lua_pushinteger(L, ST.res); lua_setfield(L, -2, "res");
    lua_pushnumber(L, ST.ms_coarse); lua_setfield(L, -2, "coarse");
    lua_pushnumber(L, ST.ms_blocks); lua_setfield(L, -2, "blocks");
    lua_pushnumber(L, ST.ms_post); lua_setfield(L, -2, "post");
    lua_pushnumber(L, ST.ms_ol); lua_setfield(L, -2, "outline");
    lua_pushnumber(L, ST.ms_setup); lua_setfield(L, -2, "setup");
    lua_pushnumber(L, ST.ms_up); lua_setfield(L, -2, "upscale");
    lua_pushnumber(L, ST.ms_ghost); lua_setfield(L, -2, "ghost");
    lua_pushnumber(L, ST.ms_spr); lua_setfield(L, -2, "sprites");
    lua_pushinteger(L, TS[0].pone + TS[1].pone + TS[2].pone + TS[3].pone); lua_setfield(L, -2, "pone");
    lua_pushinteger(L, TS[0].pmulti + TS[1].pmulti + TS[2].pmulti + TS[3].pmulti); lua_setfield(L, -2, "pmulti");
    lua_pushinteger(L, TS[0].pgen + TS[1].pgen + TS[2].pgen + TS[3].pgen); lua_setfield(L, -2, "pgen");
    lua_pushinteger(L, TS[0].kmiss + TS[1].kmiss + TS[2].kmiss + TS[3].kmiss); lua_setfield(L, -2, "kmiss");
    return 1;
}

// Pfad <spiel>/blk_<slot>.bin (Slotname wie save.*-Schlüssel)
static bool slot_path(lua_State *L, const char *slot, char *out, size_t n) {
    if (!*slot || strlen(slot) > 32) return false;
    for (const char *c = slot; *c; c++)
        if (!((*c >= 'a' && *c <= 'z') || (*c >= 'A' && *c <= 'Z') || (*c >= '0' && *c <= '9') || *c == '_')) return false;
    void *ud;
    lua_getallocf(L, &ud);
    const char *dir = ud ? game_dir((const dg_game *)ud) : NULL;
    if (!dir) return false;
    snprintf(out, n, "%s/blk_%s.bin", dir, slot);
    return true;
}
// blk.save(slot [, zusatz]) -> ok · mit Zusatztext: Format DGBLK2 (Biome, Erkundet, Text)
static int l_save(lua_State *L) {
    char p[640];
    bool ok = slot_path(L, luaL_checkstring(L, 1), p, sizeof p);
    if (ok && lua_isstring(L, 2)) {
        size_t n;
        const char *ex = lua_tolstring(L, 2, &n);
        ok = blk_save_ex(p, ex, n);
    } else if (ok) ok = blk_save(p);
    lua_pushboolean(L, ok);
    return 1;
}
// blk.load(slot) -> ok, zusatz|nil
static int l_load(lua_State *L) {
    char p[640];
    char *ex = NULL;
    size_t n = 0;
    bool ok = slot_path(L, luaL_checkstring(L, 1), p, sizeof p) && blk_load_ex(p, &ex, &n);
    lua_pushboolean(L, ok);
    if (ex) lua_pushlstring(L, ex, n); else lua_pushnil(L);
    free(ex);
    return 2;
}
// blk.exists(slot) -> bool (Spielstand vorhanden?)
static int l_exists(lua_State *L) {
    char p[640];
    bool ok = slot_path(L, luaL_checkstring(L, 1), p, sizeof p);
    FILE *f = ok ? fopen(p, "rb") : NULL;
    lua_pushboolean(L, f != NULL);
    if (f) fclose(f);
    return 1;
}

// blk.terrain{seed=, sea=, sea_id=, bed=, stone=, deep=, deep_z=, sand=, sandstone=, base=, amp=, scale=, octaves=,
//   mount=, mount_scale=, mount_biome=, river=0..1, river_scale=, edge=, snow_z=, snow=, biome_scale=,
//   biomes={{top=, sub=, depth=}, ...} (Index ab 1), lut={16 Biome (Wärme 0..3 × 4 + Feuchte 0..3), ab 1},
//   cave={scale=, w=0..1, min=, entrance=0..1}, hall={scale=, thresh=0..1, zmax=}, lava={id, z},
//   ores={{id=, zmin=, zmax=, per=, size=}, ...}}
static int l_terrain(lua_State *L) {
    luaL_checktype(L, 1, LUA_TTABLE);
    if (!W.blk) return luaL_error(L, "blk.terrain: erst blk.world");
    static blk_terrain_def g;
    memset(&g, 0, sizeof g);
    lua_getfield(L, 1, "seed");
    g.seed = (uint32_t)(lua_isinteger(L, -1) ? lua_tointeger(L, -1) : 1);
    lua_pop(L, 1);
    g.sea = (int)opt_num(L, 1, "sea", W.h * 0.4f);
    g.sea_id = (int)opt_num(L, 1, "sea_id", 0);
    g.bed_id = (int)opt_num(L, 1, "bed", 1);
    g.stone_id = (int)opt_num(L, 1, "stone", 1);
    g.deep_id = (int)opt_num(L, 1, "deep", (float)g.stone_id);
    g.deep_z = (int)opt_num(L, 1, "deep_z", 0);
    g.sand_id = (int)opt_num(L, 1, "sand", (float)g.stone_id);
    g.sandstone_id = (int)opt_num(L, 1, "sandstone", 0);
    g.base = (int)opt_num(L, 1, "base", W.h * 0.5f);
    g.amp = (int)opt_num(L, 1, "amp", 6);
    g.scale = (int)opt_num(L, 1, "scale", 48);
    g.octaves = (int)opt_num(L, 1, "octaves", 4);
    g.mount = (int)opt_num(L, 1, "mount", 0);
    g.mount_scale = (int)opt_num(L, 1, "mount_scale", 64);
    g.mount_bio = (int)opt_num(L, 1, "mount_biome", 0) - 1;
    g.mount_at = clampi((int)(opt_num(L, 1, "mount_at", 0.55f) * 65536), 1000, 64000);
    g.river_w = (int)(opt_num(L, 1, "river", 0) * 65536);
    g.river_scale = (int)opt_num(L, 1, "river_scale", 96);
    g.edge = (int)opt_num(L, 1, "edge", 0);
    g.snow_z = (int)opt_num(L, 1, "snow_z", W.h);
    g.snow_id = (int)opt_num(L, 1, "snow", 0);
    g.bio_scale = (int)opt_num(L, 1, "biome_scale", 64);
    lua_getfield(L, 1, "biomes");
    if (lua_istable(L, -1)) {
        int t = lua_gettop(L), n = (int)lua_rawlen(L, t);
        for (int i = 0; i < n && i < BLK_MAX_BIOMES; i++) {
            lua_rawgeti(L, t, i + 1);
            if (lua_istable(L, -1)) {
                int b = lua_gettop(L);
                g.bio_top[i] = (int)opt_num(L, b, "top", 1);
                g.bio_sub[i] = (int)opt_num(L, b, "sub", (float)g.bio_top[i]);
                g.bio_depth[i] = (int)opt_num(L, b, "depth", 3);
                g.n_bio = i + 1;
            }
            lua_pop(L, 1);
        }
    }
    lua_pop(L, 1);
    if (!g.n_bio) { g.n_bio = 1; g.bio_top[0] = g.bio_sub[0] = g.stone_id; g.bio_depth[0] = 1; }
    lua_getfield(L, 1, "lut");
    for (int i = 0; i < 16; i++) {
        int v = 0;
        if (lua_istable(L, -1)) { lua_rawgeti(L, -1, i + 1); v = (int)lua_tointeger(L, -1) - 1; lua_pop(L, 1); }
        g.lut[i] = (uint8_t)clampi(v, 0, g.n_bio - 1);
    }
    lua_pop(L, 1);
    lua_getfield(L, 1, "cave");
    if (lua_istable(L, -1)) {
        int t = lua_gettop(L);
        g.cave_scale = (int)opt_num(L, t, "scale", 14);
        g.cave_w = (int)(opt_num(L, t, "w", 0.05f) * 65536);
        g.cave_min = (int)opt_num(L, t, "min", 6);
        g.entrance = (int)(opt_num(L, t, "entrance", 0) * 65536);
    }
    lua_pop(L, 1);
    lua_getfield(L, 1, "hall");
    if (lua_istable(L, -1)) {
        int t = lua_gettop(L);
        g.hall_scale = (int)opt_num(L, t, "scale", 20);
        g.hall_thresh = (int)(opt_num(L, t, "thresh", 0) * 65536);
        g.hall_zmax = (int)opt_num(L, t, "zmax", 12);
    }
    lua_pop(L, 1);
    g.lava_z = -1;
    lua_getfield(L, 1, "lava");
    if (lua_istable(L, -1)) {
        lua_rawgeti(L, -1, 1); g.lava_id = (int)lua_tointeger(L, -1); lua_pop(L, 1);
        lua_rawgeti(L, -1, 2); g.lava_z = (int)lua_tointeger(L, -1); lua_pop(L, 1);
    }
    lua_pop(L, 1);
    lua_getfield(L, 1, "ores");
    if (lua_istable(L, -1)) {
        int t = lua_gettop(L), n = (int)lua_rawlen(L, t);
        for (int i = 0; i < n && g.n_ore < BLK_MAX_ORES; i++) {
            lua_rawgeti(L, t, i + 1);
            if (lua_istable(L, -1)) {
                int b = lua_gettop(L), o = g.n_ore++;
                g.ore_id[o] = (int)opt_num(L, b, "id", 1);
                g.ore_zmin[o] = (int)opt_num(L, b, "zmin", 1);
                g.ore_zmax[o] = (int)opt_num(L, b, "zmax", 16);
                g.ore_per[o] = clampi((int)opt_num(L, b, "per", 4), 0, 64);
                g.ore_size[o] = clampi((int)opt_num(L, b, "size", 4), 1, 32);
            }
            lua_pop(L, 1);
        }
    }
    lua_pop(L, 1);
    blk_terrain(&g);
    return 0;
}

// blk.biome(x, y) -> Biom (ab 1), oberste belegte Zelle (auch Flüssigkeit) oder -1
static int l_biome(lua_State *L) {
    int x = ci_arg(L, 1), y = ci_arg(L, 2);
    lua_pushinteger(L, blk_biome(x, y) + 1);
    lua_pushinteger(L, blk_coltop(x, y));
    return 2;
}
// blk.reveal(x, y, r) – Karte: Kreis erkundet
static int l_reveal(lua_State *L) { blk_reveal(ci_arg(L, 1), ci_arg(L, 2), (int)luaL_optinteger(L, 3, 8)); return 0; }
// blk.seen(x, y) -> bool
static int l_seen(lua_State *L) {
    int x = ci_arg(L, 1), y = ci_arg(L, 2);
    lua_pushboolean(L, W.seen && (unsigned)x < (unsigned)W.w && (unsigned)y < (unsigned)W.d && W.seen[y * W.w + x]);
    return 1;
}
// blk.map{x=, y=, w=, h=, cx=, cy=, zoom=1, seen=false, round=false, alpha=256, sea=0}
static int l_map(lua_State *L) {
    luaL_checktype(L, 1, LUA_TTABLE);
    int x = (int)opt_num(L, 1, "x", 0), y = (int)opt_num(L, 1, "y", 0), w = (int)opt_num(L, 1, "w", 64), h = (int)opt_num(L, 1, "h", 64);
    float zoom = fmaxf(0.05f, opt_num(L, 1, "zoom", 1));
    const int k = blk_k();
    if (k > 1) {  // HD: Rahmen in Lua-Pixeln, zoom = Blöcke je Lua-Pixel
        float fx = opt_num(L, 1, "x", 0), fy = opt_num(L, 1, "y", 0);
        x = (int)floorf(fx * k); y = (int)floorf(fy * k);
        w = (int)floorf((fx + opt_num(L, 1, "w", 64)) * k) - x; h = (int)floorf((fy + opt_num(L, 1, "h", 64)) * k) - y;
        zoom /= k;
    }
    blk_map(x, y, w, h, opt_num(L, 1, "cx", W.w * 0.5f), opt_num(L, 1, "cy", W.d * 0.5f), zoom,
            opt_bool(L, 1, "seen", false), opt_bool(L, 1, "round", false), (int)opt_num(L, 1, "alpha", 256),
            (int)opt_num(L, 1, "sea", 0));
    return 0;
}

// blk.today() -> JJJJMMTT (Gerätedatum; Tages-Seed. Später vom Server.)
static int l_today(lua_State *L) {
    time_t t = time(NULL);
    struct tm *tm = localtime(&t);
    lua_pushinteger(L, tm ? (tm->tm_year + 1900) * 10000 + (tm->tm_mon + 1) * 100 + tm->tm_mday : 20260930);
    return 1;
}

static const luaL_Reg api[] = {
    {"world", l_world}, {"size", l_size}, {"atlas", l_atlas}, {"types", l_types}, {"get", l_get}, {"set", l_set},
    {"fill", l_fill}, {"ghost", l_ghost}, {"ghostget", l_ghostget}, {"ghostclear", l_ghostclear}, {"gen", l_gen},
    {"noise", l_noise}, {"hash", l_hash}, {"reach", l_reach}, {"cast", l_cast}, {"move", l_move}, {"group", l_group},
    {"step", l_step}, {"top", l_top}, {"lightall", l_lightall}, {"light", l_light}, {"lightat", l_lightat},
    {"sprite", l_sprite}, {"box", l_box}, {"render", l_render}, {"redraw", l_redraw}, {"project", l_project},
    {"depth", l_depth}, {"stats", l_stats}, {"save", l_save}, {"load", l_load}, {"today", l_today},
    {"exists", l_exists}, {"terrain", l_terrain}, {"biome", l_biome}, {"reveal", l_reveal}, {"seen", l_seen}, {"map", l_map},
    {NULL, NULL},
};

void blk_lua_open(lua_State *L) {
    luaL_newlib(L, api);
    lua_setglobal(L, "blk");
}

void blk_reset(void) {
    world_free();
    memset(T, 0, sizeof T);
    memset(TFL, 0, sizeof TFL);
    memset(TEM, 0, sizeof TEM);
    memset(TAUTO, 0, sizeof TAUTO);
    n_tiles = 0;
    n_spr = n_box = 0;
    keep_valid = false;
    C.valid = false;
}
