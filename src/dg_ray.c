// dgcore – Höhen-Zellen-Raycaster (siehe dg_ray.h).
//
// Ablauf pro Bild:
//   1. Lichtkarte: bei Kartenänderung neu gebacken (Zelllicht weich über die Ecken, Eckschatten, statische Lichter mit
//      Schatten), pro Bild dynamische Lichter dazu (Mündungsfeuer, Explosionen) – nur im Umkreis, mit Wand-Verdeckung.
//   2. Spalten (beide Kerne): ein DDA-Strahl pro Bildspalte. Jede Zelle ist eine Liste von Festkörpern (Boden, Platte,
//      Decke bzw. Wand) mit Lufträumen dazwischen. Für das Strahlstück [t0, t1] durch die Zelle ergibt sich exakt, welche
//      Bildzeilen die Vorderseite (bei t0), eine Oberseite oder eine Unterseite treffen und welche durch einen Luftraum
//      weiterlaufen. Nur noch offene Zeilen werden gezeichnet (bis zu 8 offene Abschnitte je Spalte), dann geschlossen.
//      Ziel ist ein Spaltenpuffer (Spalte = zusammenhängender Speicher) mit 16-Bit-Tiefe je Pixel.
//   3. Umordnen in Kacheln ins Bild (+ Tiefe zeilenweise), Himmel in die markierten Pixel (dg_sky.c).
//   4. Sprites von hinten nach vorn, pixelgenau gegen die Tiefe; g3d-Modelle nach Tiefe dazwischen (gleicher Puffer).
// Schattierung je Pixel: Texel · Licht (RGB, 128 = neutral, bis 2× überhell) · Tageslicht, dann Nebel. Licht entlang
// einer Fläche linear zwischen zwei Abtastungen der Lichtkarte, wahlweise in Stufen mit Bayer-Raster (Quake-Look).
// Texturen: nächster Texel (Pixelkunst), Mip-Stufen mit Bayer-Übergang gegen Flimmern in der Ferne.
#include "dg_ray.h"
#include "dg_skypano.h"
#include "dg_sky.h"
#include "dg_g3d.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

#define RAY_MIPS 7   // 64×64 bis hinunter auf 1×1
typedef struct {
    int wbits, hbits;   // Größe als Zweierpotenzen
    int levels;         // Mip-Stufen (je halbe Größe, gegen Flimmern in der Ferne)
    uint32_t *mip[RAY_MIPS];  // spaltenweise: mip[l][(u << (hbits-l)) | v]
} ray_tex;

// --- Karte ---------------------------------------------------------------------------------------------------------
enum { CF_CDEF = 1 };   // Decke/Oberkante: Standard der Ansicht (wallh bzw. Dach)
typedef struct {
    float fz, cz, slo, shi, rise, open;   // Boden, Decke/Wand-Oberkante, Platte (slo < shi), Rampenanstieg, Tür offen
    float lz;                             // Flüssigkeit: Oberfläche (aktiv mit ltex)
    uint8_t wall, ftex, ctex, light, side, stex, ramp, door, flags, bslo, bshi, ltex;
} rcell;

static struct {
    int w, h;
    rcell *c;
    float wallh, roof;   // Standardhöhen (zuletzt von ray_render/ray.defaults gesetzt; auch für Kollision)
    float roof_set;      // gewünschtes Dach (0 = wallh); wirksam ist mindestens die höchste Decke der Karte
    bool tops_dirty;
    float maxc;          // höchste Decke (Standarddecken = wallh)
} M = {0, 0, NULL, 1.0f, 1.0f, 0, true, 1.0f};

// Dach = max(gewünscht, höchste Decke): Wände ohne eigene Oberkante reichen immer bis über jede Decke
static void roof_update(void) {
    if (M.tops_dirty) {
        float mx = -INFINITY;
        for (int i = 0; i < M.w * M.h; i++) {
            const rcell *c = &M.c[i];
            if ((c->wall && !c->door) || !c->ctex || (c->flags & CF_CDEF)) continue;
            if (c->cz > mx) mx = c->cz;
        }
        M.maxc = mx;
        M.tops_dirty = false;
    }
    float want = M.roof_set > 0.05f ? M.roof_set : M.wallh;
    M.roof = want > M.maxc ? want : M.maxc;
    if (M.wallh > M.roof) M.roof = M.wallh;
}

static ray_tex TEX[RAY_MAX_TEX];
static ray_sprite SPR[RAY_MAX_SPRITES];
static int n_spr;

#define ZREF 64.0f        // Texturzeilen hängen an ganzen Welthöhen (Stufen setzen das Muster fort)
#define BIG 1e7f

static inline int clampi(int v, int lo, int hi) { return v < lo ? lo : v > hi ? hi : v; }
static inline float minf(float a, float b) { return a < b ? a : b; }
static inline float maxf(float a, float b) { return a > b ? a : b; }
static inline bool inside(int x, int y) { return (unsigned)x < (unsigned)M.w && (unsigned)y < (unsigned)M.h; }

static void light_dirty(void);

static void free_map(void) {
    free(M.c);
    M.c = NULL;
    M.w = M.h = 0;
}

bool ray_map(int w, int h) {
    free_map();
    if (w <= 0 || h <= 0 || w > RAY_MAX_MAP || h > RAY_MAX_MAP) return false;
    M.c = calloc((size_t)w * h, sizeof(rcell));
    if (!M.c) return false;
    M.w = w; M.h = h;
    for (int i = 0; i < w * h; i++) {
        rcell *c = &M.c[i];
        c->light = 255;
        c->flags = CF_CDEF;
        c->slo = c->shi = NAN;
    }
    light_dirty();
    return true;
}

int ray_map_w(void) { return M.w; }
void ray_defaults(float wallh, float roof) {
    M.wallh = wallh > 0.05f ? wallh : 1.0f;
    M.roof_set = roof;
    roof_update();
}
int ray_map_h(void) { return M.h; }

static void slab_sync(rcell *c) {   // Platte aus den Bytes (vorzeichenbehaftet)
    if ((int8_t)c->bshi > (int8_t)c->bslo) { c->slo = ray_z_of_byte(c->bslo); c->shi = ray_z_of_byte(c->bshi); }
    else c->slo = c->shi = NAN;
}

static void cell_set(rcell *c, ray_layer l, int v) {
    uint8_t b = (uint8_t)clampi(v, 0, 255);
    switch (l) {
    case RAY_WALL: c->wall = b; break;
    case RAY_FLOOR: c->ftex = b; break;
    case RAY_CEIL: c->ctex = b; break;
    case RAY_LIGHT: c->light = b; break;
    case RAY_FH: c->fz = ray_z_of_byte(b); break;
    case RAY_CH:
        if (b) { c->cz = ray_z_of_byte(b); c->flags &= ~CF_CDEF; }
        else c->flags |= CF_CDEF;
        break;
    case RAY_SIDE: c->side = b; break;
    case RAY_SLO: c->bslo = b; slab_sync(c); break;
    case RAY_SHI: c->bshi = b; slab_sync(c); break;
    case RAY_STEX: c->stex = b; break;
    case RAY_RAMP: c->ramp = b & 7; c->rise = (b >> 3) * (1.0f / 16.0f); if (c->ramp > 4) c->ramp = 0; break;
    case RAY_LIQ: c->lz = ray_z_of_byte(b); break;
    case RAY_LTEX: c->ltex = b; break;
    default: break;
    }
}

static int cell_get(const rcell *c, ray_layer l) {
    switch (l) {
    case RAY_WALL: return c->wall;
    case RAY_FLOOR: return c->ftex;
    case RAY_CEIL: return c->ctex;
    case RAY_LIGHT: return c->light;
    case RAY_FH: return ray_byte_of_z(c->fz);
    case RAY_CH: return (c->flags & CF_CDEF) ? 0 : ray_byte_of_z(c->cz);
    case RAY_SIDE: return c->side;
    case RAY_SLO: return c->slo < c->shi ? ray_byte_of_z(c->slo) : 0;
    case RAY_SHI: return c->slo < c->shi ? ray_byte_of_z(c->shi) : 0;
    case RAY_STEX: return c->stex;
    case RAY_RAMP: { int r = (int)(c->rise * 16.0f + 0.5f); return c->ramp ? c->ramp | (r > 31 ? 31 : r) << 3 : 0; }
    case RAY_LIQ: return ray_byte_of_z(c->lz);
    case RAY_LTEX: return c->ltex;
    default: return 0;
    }
}

void ray_fill_layer(ray_layer l, const uint8_t *data, size_t n) {
    if (!M.w || l < 0 || l >= RAY_LAYERS) return;
    size_t max = (size_t)M.w * M.h;
    if (n > max) n = max;
    for (size_t i = 0; i < n; i++) cell_set(&M.c[i], l, data[i]);
    light_dirty();
}

void ray_set(int x, int y, ray_layer l, int v) {
    if (!inside(x, y) || l < 0 || l >= RAY_LAYERS) return;
    rcell *c = &M.c[y * M.w + x];
    if (cell_get(c, l) == clampi(v, 0, 255) && l != RAY_FH) return;
    cell_set(c, l, v);
    light_dirty();
}

int ray_get(int x, int y, ray_layer l) {
    if (!inside(x, y) || l < 0 || l >= RAY_LAYERS) return l == RAY_WALL ? 255 : 0;
    return cell_get(&M.c[y * M.w + x], l);
}

void ray_set_z(int x, int y, ray_zkind k, float z) {
    if (!inside(x, y)) return;
    rcell *c = &M.c[y * M.w + x];
    switch (k) {
    case RAY_Z_FLOOR: if (z == z) c->fz = z; break;
    case RAY_Z_CEIL:
        if (z == z) { c->cz = z; c->flags &= ~CF_CDEF; }
        else c->flags |= CF_CDEF;
        M.tops_dirty = true;
        roof_update();
        break;
    case RAY_Z_SLO: c->slo = z; if (!(z == z)) c->shi = NAN; c->bslo = z == z ? (uint8_t)ray_byte_of_z(z) : 0; break;
    case RAY_Z_SHI: c->shi = z; if (!(z == z)) c->slo = NAN; c->bshi = z == z ? (uint8_t)ray_byte_of_z(z) : 0; break;
    case RAY_Z_RISE: c->rise = z == z ? z : 0; break;
    case RAY_Z_LIQ: if (z == z) c->lz = z; else c->ltex = 0; break;
    }
}

float ray_get_z(int x, int y, ray_zkind k) {
    if (!inside(x, y)) return NAN;
    const rcell *c = &M.c[y * M.w + x];
    switch (k) {
    case RAY_Z_FLOOR: return c->fz;
    case RAY_Z_CEIL: return (c->flags & CF_CDEF) ? NAN : c->cz;
    case RAY_Z_SLO: return c->slo < c->shi ? c->slo : NAN;
    case RAY_Z_SHI: return c->slo < c->shi ? c->shi : NAN;
    case RAY_Z_RISE: return c->ramp ? c->rise : 0;
    case RAY_Z_LIQ: return c->ltex ? c->lz : NAN;
    }
    return NAN;
}

void ray_door(int x, int y, float open, ray_door_mode mode) {
    if (!inside(x, y)) return;
    rcell *c = &M.c[y * M.w + x];
    if (mode == RAY_DOOR_NONE) { c->door = 0; return; }
    // Ausrichtung: Wände links und rechts -> das Türblatt liegt quer (Ebene y = const)
    bool wx = ray_get(x - 1, y, RAY_WALL) && ray_get(x + 1, y, RAY_WALL);
    c->door = (uint8_t)(mode | (wx ? 0x10 : 0));
    c->open = open < 0 ? 0 : open > 1 ? 1 : open;
}

float ray_door_open(int x, int y) {
    if (!inside(x, y) || !M.c[y * M.w + x].door) return -1;
    return M.c[y * M.w + x].open;
}

// --- Texturen -------------------------------------------------------------------------------------------------------
static int log2_floor(int v) {
    int b = 0;
    while ((2 << b) <= v && b < 8) b++;
    return b;
}

static void free_tex(ray_tex *t) {
    for (int l = 0; l < RAY_MIPS; l++) { free(t->mip[l]); t->mip[l] = NULL; }
    t->levels = 0;
}

void ray_set_texture(int id, const dg_image *img) {
    if (id <= 0 || id >= RAY_MAX_TEX) return;
    ray_tex *t = &TEX[id];
    free_tex(t);
    if (!img || !img->px) return;
    int wb = log2_floor(img->w), hb = log2_floor(img->h);
    int tw = 1 << wb, th = 1 << hb;
    uint32_t *px = malloc((size_t)tw * th * 4);
    if (!px) return;
    t->wbits = wb; t->hbits = hb;
    for (int u = 0; u < tw; u++) {  // nächster Nachbar auf Zweierpotenz, dabei transponieren
        int sx = u * img->w / tw;
        for (int v = 0; v < th; v++) px[(u << hb) | v] = img->px[(v * img->h / th) * img->w + sx] & 0xFFFFFF;
    }
    t->mip[0] = px;
    t->levels = 1;
    for (int l = 1; l < RAY_MIPS && wb - l >= 0 && hb - l >= 0; l++) {   // Mip-Stufen: 2×2-Mittelwert
        int pw = wb - l + 1, ph = hb - l + 1;  // Bits der vorigen Stufe
        const uint32_t *src = t->mip[l - 1];
        uint32_t *dst = malloc((size_t)(1 << (pw - 1)) * (1 << (ph - 1)) * 4);
        if (!dst) break;
        for (int u = 0; u < 1 << (pw - 1); u++)
            for (int v = 0; v < 1 << (ph - 1); v++) {
                uint32_t a = src[((2 * u) << ph) | (2 * v)], b = src[((2 * u) << ph) | (2 * v + 1)];
                uint32_t c = src[((2 * u + 1) << ph) | (2 * v)], d = src[((2 * u + 1) << ph) | (2 * v + 1)];
                uint32_t rb = ((a & 0xFF00FF) + (b & 0xFF00FF) + (c & 0xFF00FF) + (d & 0xFF00FF) + 0x020002) >> 2 & 0xFF00FF;
                uint32_t g = ((a & 0xFF00) + (b & 0xFF00) + (c & 0xFF00) + (d & 0xFF00) + 0x200) >> 2 & 0xFF00;
                dst[(u << (ph - 1)) | v] = rb | g;
            }
        t->mip[l] = dst;
        t->levels = l + 1;
    }
}

// Stufenloser Detailgrad: zwischen zwei Mip-Stufen pixelweise nach einem 4×4-Bayer-Muster wählen (wie Unreal 1998).
#define LOD_BIAS 1.3f   // so viele Texel pro Pixel noch in voller Auflösung
static const uint8_t BAYER[4][4] = {{0, 8, 2, 10}, {12, 4, 14, 6}, {3, 11, 1, 9}, {15, 7, 13, 5}};
static inline int lod16(float foot) {
    foot *= 1.0f / LOD_BIAS;
    return foot <= 1.0f ? 0 : (int)(log2f(foot) * 16.0f);
}
// schneller log2·16 aus den Bits der Gleitkommazahl (Mantisse linear) – für die Pixelschleifen
static inline int lod16_fast(float foot) {
    union { float f; uint32_t i; } u = {foot * (1.0f / LOD_BIAS)};
    int l = (int)(u.i >> 19) - (127 << 4);
    return l < 0 ? 0 : l;
}
static inline int lod_pick(int lod, int x, int y) { return (lod >> 4) + ((lod & 15) > BAYER[y & 3][x & 3]); }

// --- Lichtkarte -----------------------------------------------------------------------------------------------------
// Punkte an den Zellecken ((w+1)×(h+1)) in Höhenschichten (dz ≥ 0,5). Wert 0x00RRGGBB, 128 = neutral.
typedef struct { float x, y, z, r; uint32_t col; float s; } rlight;
static struct {
    uint32_t *g, *d;     // gebacken / pro Bild mit dynamischen Lichtern (d == g ohne)
    int w, h, nz;
    float z0, dz, idz;
    bool dirty;
    int ao;
    float wallh, roof;   // Stand beim Backen
    uint64_t gen;
} LG = {.ao = 56, .dirty = true};
static rlight SL[256];
static int nsl;
static rlight DL[RAY_MAX_LIGHTS];
static int ndl;

static void light_dirty(void) { LG.dirty = true; M.tops_dirty = true; }

void ray_light_add(float x, float y, float z, float radius, uint32_t color, float strength) {
    if (ndl < RAY_MAX_LIGHTS && radius > 0.05f && strength > 0) DL[ndl++] = (rlight){x, y, z, radius, color & 0xFFFFFF, strength};
}
void ray_light_static(float x, float y, float z, float radius, uint32_t color, float strength) {
    if (nsl < (int)(sizeof SL / sizeof SL[0]) && radius > 0.05f && strength > 0) {
        SL[nsl++] = (rlight){x, y, z, radius, color & 0xFFFFFF, strength};
        light_dirty();
    }
}
void ray_light_clear(void) { nsl = 0; light_dirty(); }

// --- Zellgeometrie (gemeinsam für Bild, Kollision, Strahl) -------------------------------------------------------------
typedef struct {
    float a0, a1, b0, b1;     // Unter-/Oberkante bei t0 und t1 (±INF = unbegrenzt)
    uint8_t face, top, bot;   // Texturen: Vorderseite, Oberseite, Unterseite
    uint8_t part;             // 0 Boden, 1 Platte, 2 Decke, 3 Wandzelle, 5 Flüssigkeit
    bool ramp;                // Oberseite schräg: b(t) = A + B·t
    float A, B;
} solid_t;
#define RAY_SOLID_LIQUID 2    // cell_solids: Flüssigkeit als Oberseite des Bodens (Bild/Pick; Auge muss darüber sein)
static float liq_eye = 1e9f;   // Augenhöhe des Bildes (darunter: Flüssigkeit unsichtbar, man ist untergetaucht)

static inline float ceil_of(const rcell *c) { return (c->flags & CF_CDEF) ? M.wallh : c->cz; }
static inline float wall_top(const rcell *c) { return (c->flags & CF_CDEF) ? M.roof : c->cz; }
static inline float roof_of(float cz) { return cz >= M.roof ? cz + 0.25f : M.roof; }

// Rampe entlang o + t·d: Bodenhöhe = A + B·t
static inline void ramp_ab(const rcell *c, int mx, int my, float ox, float oy, float dx, float dy, float *A, float *B) {
    switch (c->ramp) {
    case 1: *A = c->fz + c->rise * (ox - mx); *B = c->rise * dx; return;
    case 2: *A = c->fz + c->rise * (mx + 1 - ox); *B = -c->rise * dx; return;
    case 3: *A = c->fz + c->rise * (oy - my); *B = c->rise * dy; return;
    case 4: *A = c->fz + c->rise * (my + 1 - oy); *B = -c->rise * dy; return;
    default: *A = c->fz; *B = 0; return;
    }
}

float ray_floor_at(float x, float y) {
    int cx = (int)floorf(x), cy = (int)floorf(y);
    if (!inside(cx, cy)) return 0;
    const rcell *c = &M.c[cy * M.w + cx];
    float A, B;
    ramp_ab(c, cx, cy, x, y, 0, 0, &A, &B);
    return A;
}

// Festkörper einer Zelle für das Strahlstück [t0, t1] (Strahl o + t·d). Liefert die Anzahl (sortiert von unten).
// Türzellen: ohne Blatt (das prüft der Aufrufer). Überlappende Teile werden zusammengelegt.
static int cell_solids(const rcell *c, int mx, int my, float ox, float oy, float dx, float dy, float t0, float t1, solid_t *S, int flags) {
    if (c->wall && !c->door) {
        float top = wall_top(c);
        uint8_t tt = c->ftex ? c->ftex : c->wall;
        S[0] = (solid_t){-INFINITY, -INFINITY, top, top, c->wall, tt, 0, 3, false, top, 0};
        return 1;
    }
    int n = 0;
    float A, B;
    ramp_ab(c, mx, my, ox, oy, dx, dy, &A, &B);
    bool rp = c->ramp && c->rise > 0;
    float b0 = A + B * t0, b1 = A + B * t1;
    S[n++] = (solid_t){-INFINITY, -INFINITY, b0, b1, c->side ? c->side : c->ftex, c->ftex, 0, 0, rp, A, B};
    if ((flags & RAY_SOLID_LIQUID) && c->ltex && c->lz > maxf(b0, b1) && c->lz < liq_eye) {   // Flüssigkeit füllt bis lz
        S[0] = (solid_t){-INFINITY, -INFINITY, c->lz, c->lz, c->ltex, c->ltex, 0, 5, false, c->lz, 0};
    }
    if (c->slo < c->shi) {
        uint8_t st = c->stex ? c->stex : c->ftex;
        float lo = c->slo, hi = c->shi;
        if (lo <= maxf(b0, b1)) {   // liegt auf dem Boden: Boden wird zur Platte
            if (hi > maxf(b0, b1)) { S[0].b0 = S[0].b1 = hi; S[0].top = st; S[0].face = st; S[0].ramp = false; S[0].A = hi; S[0].B = 0; }
        } else {
            S[n++] = (solid_t){lo, lo, hi, hi, st, st, st, 1, false, hi, 0};
        }
    }
    if (c->ctex && !(flags & RAY_TRACE_NOCEIL)) {
        float cz = ceil_of(c), top = roof_of(cz);
        const solid_t *below = &S[n - 1];
        uint8_t lip = c->side ? c->side : c->ctex;
        if (cz <= maxf(below->b0, below->b1)) {   // geschlossen: alles bis zum Dach fest
            S[n - 1].b0 = S[n - 1].b1 = top; S[n - 1].top = c->ctex; S[n - 1].ramp = false; S[n - 1].A = top; S[n - 1].B = 0;
            if (n == 1) S[0].face = lip;
        } else {
            S[n++] = (solid_t){cz, cz, top, top, lip, c->ctex, c->ctex, 2, false, top, 0};
        }
    }
    return n;
}

// Türblatt in der Zelle: Abstand td (Strahlparameter) und u, false = Strahl trifft das Blatt nicht (oder durch den
// offenen Teil). zlo/zhi: Höhe des Blatts. lift: Texturversatz (hochfahrend)
static bool door_blade(const rcell *c, int mx, int my, float ox, float oy, float dx, float dy, float *td, float *u,
                       int *dside, float *zlo, float *zhi, float *lift) {
    if (!(c->door & 0x10)) {  // Blatt in der Ebene x = mx + 0.5
        if (fabsf(dx) < 1e-6f) return false;
        *td = (mx + 0.5f - ox) / dx;
        float hy = oy + *td * dy;
        if (*td <= 0 || (int)floorf(hy) != my) return false;
        *u = hy - my; *dside = 0;
        if (dx < 0) *u = 1.0f - *u;
    } else {
        if (fabsf(dy) < 1e-6f) return false;
        *td = (my + 0.5f - oy) / dy;
        float hx = ox + *td * dx;
        if (*td <= 0 || (int)floorf(hx) != mx) return false;
        *u = hx - mx; *dside = 1;
        if (dy > 0) *u = 1.0f - *u;
    }
    float bot = c->fz, top = c->ctex ? ceil_of(c) : M.wallh;
    if (top <= bot) return false;
    *lift = 0;
    if ((c->door & 3) == RAY_DOOR_SIDE) {
        if (*u < c->open) return false;
        *u -= c->open;
    } else {
        if (c->open >= 0.999f) return false;
        *lift = c->open * (top - bot);
    }
    *zlo = bot + *lift; *zhi = top;
    return true;
}

// --- Kollision -------------------------------------------------------------------------------------------------------
// Lufträume einer Zelle am Punkt (x, y): bis zu 4 Paare lo/hi (aufsteigend). Wand/geschlossene Tür: nur über der Oberkante.
static int cell_gaps(int cx, int cy, float x, float y, float *lo, float *hi) {
    if (!inside(cx, cy)) return 0;
    const rcell *c = &M.c[cy * M.w + cx];
    if (c->door && c->open < 0.85f) {
        float top = roof_of(c->ctex ? ceil_of(c) : M.wallh);
        lo[0] = top; hi[0] = INFINITY;
        return 1;
    }
    solid_t S[3];
    int n = cell_solids(c, cx, cy, x, y, 0, 0, 0, 0, S, 0);
    int g = 0;
    for (int k = 0; k < n; k++) {
        float l = S[k].b0, h = k + 1 < n ? S[k + 1].a0 : INFINITY;
        if (h > l) { lo[g] = l; hi[g] = h; g++; }
    }
    return g;
}

bool ray_gap(float x, float y, float z, float step, float *lo, float *hi) {
    if (M.tops_dirty) roof_update();
    float L[4], H[4];
    int n = cell_gaps((int)floorf(x), (int)floorf(y), x, y, L, H);
    int best = -1;
    for (int k = 0; k < n; k++)
        if (L[k] <= z + step) best = k;
    if (best < 0) return false;
    *lo = L[best]; *hi = H[best];
    return true;
}

int ray_gaps(float x, float y, float *lo, float *hi) {
    if (M.tops_dirty) roof_update();
    return cell_gaps((int)floorf(x), (int)floorf(y), x, y, lo, hi);
}

// passt eine Figur (Füße z, Höhe h, Radius r) an die Stelle? Boden/Decke über alle berührten Zellen
static bool fits(float px, float py, float z, float r, float h, float step, float *ground, float *ceil) {
    int x0 = (int)floorf(px - r), x1 = (int)floorf(px + r), y0 = (int)floorf(py - r), y1 = (int)floorf(py + r);
    float g = -INFINITY, cl = INFINITY;
    for (int cy = y0; cy <= y1; cy++)
        for (int cx = x0; cx <= x1; cx++) {
            float L[4], H[4];
            float qx = px < cx ? cx + 0.001f : px > cx + 1 ? cx + 0.999f : px;
            float qy = py < cy ? cy + 0.001f : py > cy + 1 ? cy + 0.999f : py;
            int n = cell_gaps(cx, cy, qx, qy, L, H), best = -1;
            for (int k = 0; k < n; k++)
                if (L[k] <= z + step) best = k;
            if (best < 0) return false;
            if (H[best] - maxf(L[best], z) < h) return false;
            if (L[best] > g) g = L[best];
            if (H[best] < cl) cl = H[best];
        }
    if (cl - maxf(g, z) < h) return false;
    *ground = g; *ceil = cl;
    return true;
}

int ray_move(float *x, float *y, float z, float dx, float dy, float r, float h, float step, float *ground, float *ceil) {
    int blocked = 0;
    float g, c;
    if (M.tops_dirty) roof_update();
    if (!M.w) { *x += dx; *y += dy; *ground = 0; *ceil = INFINITY; return 0; }
    // lange Wege in Teilschritten (nie durch dünne Ecken tunneln)
    int n = (int)(maxf(fabsf(dx), fabsf(dy)) / (r > 0.05f ? r : 0.05f)) + 1;
    if (n > 8) n = 8;
    float sx = dx / n, sy = dy / n;
    for (int i = 0; i < n; i++) {
        if (sx != 0 && !(blocked & 1)) { if (fits(*x + sx, *y, z, r, h, step, &g, &c)) *x += sx; else blocked |= 1; }
        if (sy != 0 && !(blocked & 2)) { if (fits(*x, *y + sy, z, r, h, step, &g, &c)) *y += sy; else blocked |= 2; }
    }
    if (fits(*x, *y, z, r, h, step, &g, &c)) { *ground = g; *ceil = c; }
    else {  // steckt fest (z. B. Lift drückt): Boden direkt unter dem Mittelpunkt
        float lo, hi;
        if (ray_gap(*x, *y, z, step, &lo, &hi)) { *ground = lo; *ceil = hi; }
        else { *ground = z; *ceil = z + h; }
    }
    return blocked;
}

// --- 3D-Strahl -------------------------------------------------------------------------------------------------------
static int face_side(int side, float dx, float dy) { return side == 0 ? (dx > 0 ? 0 : 1) : (dy > 0 ? 2 : 3); }

bool ray_trace(float ox, float oy, float oz, float dx, float dy, float dz, float maxt, ray_hit3 *hit) {
    return ray_trace_ex(ox, oy, oz, dx, dy, dz, maxt, 0, hit);
}

bool ray_trace_ex(float ox, float oy, float oz, float dx, float dy, float dz, float maxt, int flags, ray_hit3 *hit) {
    if (!M.w) return false;
    if (M.tops_dirty) roof_update();
    int mx = (int)floorf(ox), my = (int)floorf(oy);
    float ddx = dx == 0 ? 1e30f : fabsf(1.0f / dx), ddy = dy == 0 ? 1e30f : fabsf(1.0f / dy);
    int sx, sy;
    float sdx, sdy;
    if (dx < 0) { sx = -1; sdx = (ox - mx) * ddx; } else { sx = 1; sdx = (mx + 1.0f - ox) * ddx; }
    if (dy < 0) { sy = -1; sdy = (oy - my) * ddy; } else { sy = 1; sdy = (my + 1.0f - oy) * ddy; }
    float t0 = 0;
    int eside = -1;   // Seite, über die der Strahl in die Zelle kam
    bool was_in = inside(mx, my);
    for (int guard = 0; guard < 4 * RAY_MAX_MAP + 4; guard++) {
        int nside;
        float t1;
        if (sdx < sdy) { t1 = sdx; nside = 0; } else { t1 = sdy; nside = 1; }
        bool last = t1 >= maxt;
        if (last) t1 = maxt;
        if (inside(mx, my)) {
            was_in = true;
            const rcell *c = &M.c[my * M.w + mx];
            solid_t S[3];
            int n = cell_solids(c, mx, my, ox, oy, dx, dy, t0, t1, S, flags);
            float z0 = oz + dz * t0;
            float best = INFINITY;
            ray_hit3 h = {0};
            // Vorderseite bei t0
            for (int k = 0; k < n; k++)
                if (z0 > S[k].a0 && z0 < S[k].b0) {
                    best = t0;
                    h.what = 0; h.part = S[k].part;
                    if (eside >= 0) {
                        h.side = face_side(eside, dx, dy);
                        h.nx = eside == 0 ? (dx > 0 ? -1.0f : 1.0f) : 0; h.ny = eside == 1 ? (dy > 0 ? -1.0f : 1.0f) : 0; h.nz = 0;
                    } else { h.side = -1; h.nz = 1; }
                    break;
                }
            if (best == INFINITY) {   // Ober-/Unterseiten im Luftraum von z0
                for (int k = 0; k < n; k++) {
                    float lo = S[k].b0, hi = k + 1 < n ? S[k + 1].a0 : INFINITY;
                    if (!(z0 >= lo && z0 <= hi)) continue;
                    // Boden: oz + dz·t = A + B·t
                    float den = dz - S[k].B;
                    if (den < 0) {
                        float tt = (S[k].A - oz) / den;
                        if (tt >= t0 && tt <= t1 && tt < best) {
                            best = tt; h.what = 1; h.part = S[k].part; h.side = -1;
                            float rl = sqrtf(S[k].B * S[k].B / (dx * dx + dy * dy + 1e-12f));
                            h.nz = 1; h.nx = h.ny = 0;
                            if (S[k].ramp && c->rise > 0) {   // Rampennormale
                                float gx = c->ramp == 1 ? -c->rise : c->ramp == 2 ? c->rise : 0;
                                float gy = c->ramp == 3 ? -c->rise : c->ramp == 4 ? c->rise : 0;
                                float l = sqrtf(gx * gx + gy * gy + 1);
                                h.nx = gx / l; h.ny = gy / l; h.nz = 1 / l;
                            }
                            (void)rl;
                        }
                    }
                    if (k + 1 < n && dz > 0) {   // Decke/Plattenunterseite
                        float tt = (S[k + 1].a0 - oz) / dz;
                        if (tt >= t0 && tt <= t1 && tt < best) { best = tt; h.what = 2; h.part = S[k + 1].part; h.side = -1; h.nz = -1; h.nx = h.ny = 0; }
                    }
                    break;
                }
            }
            if (c->door) {
                float td, u, zlo, zhi, lift;
                int ds;
                if (door_blade(c, mx, my, ox, oy, dx, dy, &td, &u, &ds, &zlo, &zhi, &lift) && td >= t0 && td <= t1 && td < best) {
                    float zt = oz + dz * td;
                    if (zt >= zlo && zt <= zhi) {
                        best = td; h.what = 0; h.part = 4; h.side = face_side(ds, dx, dy); h.u = u;
                        h.nx = ds == 0 ? (dx > 0 ? -1.0f : 1.0f) : 0; h.ny = ds == 1 ? (dy > 0 ? -1.0f : 1.0f) : 0; h.nz = 0;
                    }
                }
            }
            if (best < INFINITY) {
                h.t = best; h.cx = mx; h.cy = my;
                h.x = ox + dx * best; h.y = oy + dy * best; h.z = oz + dz * best;
                if (h.what) { h.u = h.x - mx; h.v = h.y - my; }
                else if (h.part != 4) {
                    float w = (h.side < 2) ? h.y : h.x;
                    h.u = w - floorf(w);
                    float tz = ZREF - h.z;
                    h.v = tz - floorf(tz);
                }
                if (hit) *hit = h;
                return true;
            }
        } else if (was_in) {
            return false;   // Karte verlassen
        }
        if (last) return false;
        if (nside == 0) { sdx += ddx; mx += sx; } else { sdy += ddy; my += sy; }
        eside = nside;
        t0 = t1;
    }
    return false;
}

// --- 2D-Strahl (wie früher: Wände und Türen, ohne Höhen) ----------------------------------------------------------------
static bool trace2d(float px, float py, float rdx, float rdy, float maxd, float *dist, int *cell) {
    int mx = (int)floorf(px), my = (int)floorf(py);
    float ddx = rdx == 0 ? 1e30f : fabsf(1.0f / rdx), ddy = rdy == 0 ? 1e30f : fabsf(1.0f / rdy);
    int sx, sy;
    float sdx, sdy;
    if (rdx < 0) { sx = -1; sdx = (px - mx) * ddx; } else { sx = 1; sdx = (mx + 1.0f - px) * ddx; }
    if (rdy < 0) { sy = -1; sdy = (py - my) * ddy; } else { sy = 1; sdy = (my + 1.0f - py) * ddy; }
    for (int guard = 0; guard < 2 * RAY_MAX_MAP + 4; guard++) {
        float t;
        if (sdx < sdy) { t = sdx; sdx += ddx; mx += sx; } else { t = sdy; sdy += ddy; my += sy; }
        if (t > maxd || !inside(mx, my)) return false;
        int i = my * M.w + mx;
        const rcell *c = &M.c[i];
        if (!c->wall) continue;
        if (c->door) {
            float td, u, zlo, zhi, lift;
            int ds;
            if ((c->door & 3) == RAY_DOOR_UP && c->open >= 0.7f) continue;
            if (!door_blade(c, mx, my, px, py, rdx, rdy, &td, &u, &ds, &zlo, &zhi, &lift)) continue;
            if (td > maxd) return false;
            *dist = td; *cell = i;
            return true;
        }
        *dist = t; *cell = i;
        return true;
    }
    return false;
}

bool ray_solid(float x, float y) {
    int cx = (int)floorf(x), cy = (int)floorf(y);
    if (!inside(cx, cy)) return true;
    const rcell *c = &M.c[cy * M.w + cx];
    if (!c->wall) return false;
    if (c->door) return c->open < 0.85f;
    return true;
}

float ray_cast(float x, float y, float ang, float maxd, int *cx, int *cy, int *id) {
    *cx = *cy = -1; *id = 0;
    if (!M.w) return maxd;
    float d;
    int i;
    if (!trace2d(x, y, cosf(ang), sinf(ang), maxd, &d, &i)) return maxd;
    *cx = i % M.w; *cy = i / M.w; *id = M.c[i].wall;
    return d;
}

// --- Lichtkarte backen ----------------------------------------------------------------------------------------------
static inline uint32_t lsat(int r, int g, int b) {
    return (uint32_t)(r > 255 ? 255 : r < 0 ? 0 : r) << 16 | (uint32_t)(g > 255 ? 255 : g < 0 ? 0 : g) << 8 | (uint32_t)(b > 255 ? 255 : b < 0 ? 0 : b);
}
static inline bool cell_open(int x, int y) {
    if (!inside(x, y)) return false;
    const rcell *c = &M.c[y * M.w + x];
    return !c->wall || c->door;
}
static inline float falloff(float d2, float r) {
    float q = 1.0f - sqrtf(d2) / r;
    return q <= 0 ? 0 : q * q;
}

static void light_bake(void) {
    LG.dirty = false;
    LG.wallh = M.wallh; LG.roof = M.roof;
    LG.gen++;
    if (!M.w) return;
    float zmin = INFINITY, zmax = -INFINITY;
    for (int i = 0; i < M.w * M.h; i++) {
        const rcell *c = &M.c[i];
        if (c->wall && !c->door) continue;
        zmin = minf(zmin, c->fz);
        zmax = maxf(zmax, c->fz + (c->ramp ? c->rise : 0));
        zmax = maxf(zmax, c->ctex ? ceil_of(c) : M.wallh);
        if (c->slo < c->shi) zmax = maxf(zmax, c->shi + 1.0f);
    }
    if (!(zmin < zmax)) { zmin = 0; zmax = M.wallh; }
    zmin -= 0.25f; zmax += 0.25f;
    int nz = (int)ceilf((zmax - zmin) / 0.5f) + 1;
    float dz = 0.5f;
    if (nz > 24) { nz = 24; dz = (zmax - zmin) / 23; }
    if (nz < 2) nz = 2;
    int gw = M.w + 1, gh = M.h + 1;
    size_t n = (size_t)gw * gh * nz;
    if (LG.d != LG.g) free(LG.d);
    free(LG.g);
    LG.g = malloc(n * 4);
    LG.d = LG.g;
    if (!LG.g) return;
    LG.w = gw; LG.h = gh; LG.nz = nz; LG.z0 = zmin; LG.dz = dz; LG.idz = 1.0f / dz;
    for (int iy = 0; iy < gh; iy++)
        for (int ix = 0; ix < gw; ix++) {
            // Umgebungslicht: Mittel der offenen Nachbarzellen, Eckschatten nach Zahl der Wandnachbarn
            int sum = 0, open = 0, ox = 0, oy = 0;
            for (int k = 0; k < 4; k++) {
                int cx = ix - 1 + (k & 1), cy = iy - 1 + (k >> 1);
                if (cell_open(cx, cy)) { sum += M.c[cy * M.w + cx].light; open++; ox += (k & 1) ? 1 : -1; oy += (k >> 1) ? 1 : -1; }
            }
            int amb = open ? sum / open : 0;
            int k = 256 - LG.ao * (4 - open) / 3;
            amb = amb * 128 / 255 * (k < 0 ? 0 : k) >> 8;
            // Prüfpunkt leicht in die offenen Nachbarn hinein (Ecken liegen genau auf Zellgrenzen)
            float px = ix + (open ? ox * 0.06f / open : 0), py = iy + (open ? oy * 0.06f / open : 0);
            int pcx = (int)floorf(px), pcy = (int)floorf(py);
            for (int iz = 0; iz < nz; iz++) {
                float z = zmin + iz * dz;
                int r = amb, g = amb, b = amb;
                if (open && nsl) {
                    // Höhe in einen Luftraum der Prüfzelle klemmen (Punkte im Boden/in der Decke)
                    float L[4], H[4], qz = z;
                    int ng = cell_gaps(pcx, pcy, px, py, L, H);
                    if (ng) {
                        int bk = 0;
                        float bd = INFINITY;
                        for (int q = 0; q < ng; q++) {
                            float d = z < L[q] ? L[q] - z : z > H[q] ? z - H[q] : 0;
                            if (d < bd) { bd = d; bk = q; }
                        }
                        qz = z < L[bk] + 0.05f ? L[bk] + 0.05f : z > H[bk] - 0.05f ? H[bk] - 0.05f : z;
                    }
                    for (int s = 0; s < nsl; s++) {
                        const rlight *l = &SL[s];
                        float ddx = l->x - px, ddy = l->y - py, ddz = l->z - qz;
                        float d2 = ddx * ddx + ddy * ddy + ddz * ddz;
                        if (d2 >= l->r * l->r) continue;
                        float f = falloff(d2, l->r) * l->s;
                        if (f < 0.01f) continue;
                        ray_hit3 hh;
                        if (ray_trace(px, py, qz, ddx, ddy, ddz, 0.98f, &hh)) continue;   // Schatten
                        r += (int)((l->col >> 16 & 255) * f * 0.5f);
                        g += (int)((l->col >> 8 & 255) * f * 0.5f);
                        b += (int)((l->col & 255) * f * 0.5f);
                    }
                }
                LG.g[((size_t)iz * gh + iy) * gw + ix] = lsat(r, g, b);
            }
        }
}

void ray_light_bake(int ao) {
    LG.ao = clampi(ao, 0, 255);
    light_bake();
}

// dynamische Lichter in eine Kopie (nur wenn es welche gibt)
static void light_frame(void) {
    if (!LG.g) { ndl = 0; return; }
    if (!ndl) {
        if (LG.d != LG.g) { free(LG.d); LG.d = LG.g; }
        return;
    }
    size_t n = (size_t)LG.w * LG.h * LG.nz;
    if (LG.d == LG.g) { LG.d = malloc(n * 4); if (!LG.d) { LG.d = LG.g; ndl = 0; return; } }
    memcpy(LG.d, LG.g, n * 4);
    for (int i = 0; i < ndl; i++) {
        const rlight *l = &DL[i];
        int x0 = clampi((int)ceilf(l->x - l->r), 0, LG.w - 1), x1 = clampi((int)floorf(l->x + l->r), 0, LG.w - 1);
        int y0 = clampi((int)ceilf(l->y - l->r), 0, LG.h - 1), y1 = clampi((int)floorf(l->y + l->r), 0, LG.h - 1);
        int z0 = clampi((int)ceilf((l->z - l->r - LG.z0) * LG.idz), 0, LG.nz - 1), z1 = clampi((int)floorf((l->z + l->r - LG.z0) * LG.idz), 0, LG.nz - 1);
        int cr = (int)((l->col >> 16 & 255) * l->s * 0.5f * 256), cg = (int)((l->col >> 8 & 255) * l->s * 0.5f * 256),
            cb = (int)((l->col & 255) * l->s * 0.5f * 256);
        for (int iy = y0; iy <= y1; iy++)
            for (int ix = x0; ix <= x1; ix++) {
                float ddx = ix - l->x, ddy = iy - l->y;
                float h2 = ddx * ddx + ddy * ddy;
                if (h2 >= l->r * l->r) continue;
                // Wände zwischen Licht und Ecke verdecken (2D, zum Licht hin leicht versetzt)
                float hd = sqrtf(h2);
                if (hd > 0.6f) {
                    float ex = ix - ddx / hd * 0.05f, ey = iy - ddy / hd * 0.05f;
                    float d;
                    int cell;
                    if (trace2d(l->x, l->y, ex - l->x, ey - l->y, 0.999f, &d, &cell)) continue;
                }
                for (int iz = z0; iz <= z1; iz++) {
                    float ddz = LG.z0 + iz * LG.dz - l->z;
                    float f = falloff(h2 + ddz * ddz, l->r);
                    if (f <= 0) continue;
                    int fi = (int)(f * 256);
                    uint32_t *p = &LG.d[((size_t)iz * LG.h + iy) * LG.w + ix];
                    uint32_t v = *p;
                    *p = lsat((int)(v >> 16 & 255) + (cr * fi >> 16), (int)(v >> 8 & 255) + (cg * fi >> 16), (int)(v & 255) + (cb * fi >> 16));
                }
            }
    }
    ndl = 0;
}

// Lichtkarte abtasten (trilinear, gepackt: zwei Kanäle je Multiplikation) -> je Kanal 0..255·256 (Festkomma 8.8)
static inline uint32_t plerp(uint32_t a, uint32_t b, uint32_t f) {   // f 0..256
    uint32_t g = 256 - f;
    return ((((a & 0xFF00FFu) * g + (b & 0xFF00FFu) * f) >> 8) & 0xFF00FFu) | ((((a & 0xFF00u) * g + (b & 0xFF00u) * f) >> 8) & 0xFF00u);
}
static inline void lsample(float x, float y, float z, int *o) {
    if (!LG.d) { o[0] = o[1] = o[2] = 128 << 8; return; }
    float fx = x < 0 ? 0 : x > LG.w - 1.001f ? LG.w - 1.001f : x;
    float fy = y < 0 ? 0 : y > LG.h - 1.001f ? LG.h - 1.001f : y;
    float fz = (z - LG.z0) * LG.idz;
    fz = fz < 0 ? 0 : fz > LG.nz - 1.001f ? LG.nz - 1.001f : fz;
    int ix = (int)fx, iy = (int)fy, iz = (int)fz;
    uint32_t ax = (uint32_t)((fx - ix) * 256), ay = (uint32_t)((fy - iy) * 256), az = (uint32_t)((fz - iz) * 256);
    const uint32_t *p = &LG.d[((size_t)iz * LG.h + iy) * LG.w + ix];
    const size_t sz = (size_t)LG.w * LG.h, sy = (size_t)LG.w;
    uint32_t lo = plerp(plerp(p[0], p[1], ax), plerp(p[sy], p[sy + 1], ax), ay);
    uint32_t hi = plerp(plerp(p[sz], p[sz + 1], ax), plerp(p[sz + sy], p[sz + sy + 1], ax), ay);
    uint32_t v = plerp(lo, hi, az);
    o[0] = (int)(v >> 16 & 255) << 8; o[1] = (int)(v >> 8 & 255) << 8; o[2] = (int)(v & 255) << 8;
}

uint32_t ray_light_at(float x, float y, float z) {
    if (LG.dirty) light_bake();
    int o[3];
    lsample(x, y, z, o);
    return lsat(o[0] >> 8, o[1] >> 8, o[2] >> 8);
}

// --- Kamera des letzten Bildes ----------------------------------------------------------------------------------------
static struct {
    float x, y, dirx, diry, plx, ply, proj, invproj, horizon, eye, wallh, roof, fogstart, fogdist;
    float zk, fq;               // Tiefe -> 16 Bit, Tiefe -> Nebeltabelle
    uint32_t fog;
    int lk;                     // Tageslicht: Helligkeit 0..256 (256 = aus) ...
    uint32_t la;                // ... plus Umgebungsfarbe
    int y0, y1;
    int bands, bshift;          // Lichtstufen (Bayer)
    int wphase;                 // Wabern der Flüssigkeiten (Phase in Tabellenschritten)
    bool valid, dyn, aniso;
    const dg_image *sky;
} C;

#define FOGN 1024
static uint16_t FOGT[FOGN];     // Tiefe·fq -> Nebel 0..256
static int KT[257];             // Nebel -> Faktor (mit Tageslicht)
static uint32_t FOGPRE[257];    // Nebel -> Nebelfarbe·f + Umgebung·(256−f)
static float RS[DG_H], RCP[DG_H];  // pro Zeile: (y + 0,5 − Horizont) / proj und Kehrwert
static int skyu[DG_W];
static const uint32_t *skyrow[DG_H];
static int skyn;

static uint32_t CB[DG_W * DG_H];   // Spaltenpuffer: CB[x·DG_H + y]
static uint16_t DB[DG_W * DG_H];   // Tiefe dazu
static uint16_t ZB[DG_W * DG_H];   // Tiefe zeilenweise (Sprites, g3d)
static int16_t SKYLIM[DG_W];       // je Spalte: unterste Himmelszeile + 1

static inline int fog_of(float d) {
    if (d <= C.fogstart) return 0;
    if (d >= C.fogdist) return 256;
    return (int)((d - C.fogstart) / (C.fogdist - C.fogstart) * 256.0f);
}
static inline uint16_t depth16(float t) {
    float z = t * C.zk;
    return z >= 65534.0f ? 65534 : (uint16_t)z;
}

// Texel·k/256 + vorberechneter Nebelanteil (k + f ≤ 256 -> kein Überlauf)
#define SHADE(t, k, fp) \
    (((((t) & 0xFF00FFu) * (k) >> 8) & 0xFF00FFu) + ((((t) & 0x00FF00u) * (k) >> 8) & 0x00FF00u) + (fp))

// Texel mit Licht (je Kanal 8.8, 128 = neutral, bis 2×), dann Nebel/Tageslicht
static inline uint32_t lit(uint32_t tx, int lr, int lg, int lb) {
    uint32_t r = ((tx >> 16) & 255) * (uint32_t)lr >> 7, g = ((tx >> 8) & 255) * (uint32_t)lg >> 7, b = (tx & 255) * (uint32_t)lb >> 7;
    return (r > 255 ? 255 : r) << 16 | (g > 255 ? 255 : g) << 8 | (b > 255 ? 255 : b);
}
// Lichtstufen: 8.8 -> 0..255 mit Bayer-Schwelle (Quake-artige Bänder, pixelscharf)
static inline int lq(int l, int bay) { return C.bands ? ((l + bay) >> C.bshift << C.bshift) >> 8 : l >> 8; }

// --- Spalten ---------------------------------------------------------------------------------------------------------
#define MAXWIN 8
typedef struct { int a, b; } rspan;

// Fläche, die eine Zelle in eine Spalte zeichnet
enum { SF_FACE, SF_FLAT, SF_RAMP };
typedef struct {
    int type, what, part, cx, cy, side;
    const ray_tex *tex;
    float t;            // Vorderseite: Tiefe
    float u, zoff, rda; // Vorderseite: Texturspalte, Versatz (Tür), Strahlanteil quer zur Ebene
    float A, B;         // Oberseite: Höhe A + B·t
    float hx, hy;       // Vorderseite: Weltpunkt
    bool dark;          // y-Seiten etwas dunkler
    bool liquid;        // Flüssigkeit: wabernd, leuchtend
} surf;

typedef struct {
    int x;
    float rdx, rdy, rdlen;
    rspan w[MAXWIN];
    int nw;
    uint32_t *cb;
    uint16_t *db;
    ray_hit3 *pr;       // Pick: nur Zeile prow erfassen
    int prow;
    int skylim;
    // gleiche waagrechte Flächen über mehrere Zellen zu einem Stück zusammenlegen (wie Visplanes bei Doom/Build):
    // [0] Oberseiten, [1] Unterseiten
    surf pend[2];
    int pa[2], pb[2];
    bool pv[2];
} col_t;

static inline float Yz(float z, float t) {   // Bildzeile (stetig) der Höhe z in Tiefe t
    if (t <= 0) return z > C.eye ? -BIG : BIG;
    float y = C.horizon - (z - C.eye) * C.proj / t;
    return y < -BIG ? -BIG : y > BIG ? BIG : y;
}
static inline float Yk(float z, float k) {   // dasselbe mit k = proj/t (k < 0: t = 0, Kamerazelle)
    if (k < 0) return z > C.eye ? -BIG : BIG;
    float y = C.horizon - (z - C.eye) * k;
    return y < -BIG ? -BIG : y > BIG ? BIG : y;
}
static inline int rowof(float y) {   // erste Zeile, deren Mitte ≥ y liegt
    if (y <= C.y0) return C.y0;
    if (y >= C.y1) return C.y1;
    int r = (int)ceilf(y - 0.5f);
    return r < C.y0 ? C.y0 : r > C.y1 ? C.y1 : r;
}

// Licht entlang einer Spalte: zwei Abtastungen, linear dazwischen. grau = alle Kanäle gleich (schneller Pfad)
typedef struct { int r, g, b, dr, dg, db; bool gray, over; } lspan;
static inline void lspan_init(lspan *L, const int *L0, const int *L1, int n) {
    if (n < 1) n = 1;
    L->r = L0[0]; L->g = L0[1]; L->b = L0[2];
    L->dr = (L1[0] - L0[0]) / n; L->dg = (L1[1] - L0[1]) / n; L->db = (L1[2] - L0[2]) / n;
    L->gray = L0[0] == L0[1] && L0[1] == L0[2] && L1[0] == L1[1] && L1[1] == L1[2];
    int mx = L0[0] > L1[0] ? L0[0] : L1[0];
    for (int c = 1; c < 3; c++) { if (L0[c] > mx) mx = L0[c]; if (L1[c] > mx) mx = L1[c]; }
    L->over = mx > (128 << 8);   // überhell: Sättigung nötig
}

// ein Pixel: Texel · Licht · Tageslicht + Nebel. Graues Licht ohne Überhelle: ein Faktor (2 Multiplikationen)
static inline uint32_t px_shade(uint32_t tx, const lspan *L, int q, int kf, uint32_t fp) {
    if (L->gray && !L->over) {
        int k = lq(L->r, q) * kf >> 7;
        return SHADE(tx, (uint32_t)k, fp);
    }
    tx = lit(tx, lq(L->r, q), lq(L->g, q), lq(L->b, q));
    return SHADE(tx, (uint32_t)kf, fp);
}

static void draw_face(col_t *c, int a, int b, const surf *s) {
    uint32_t *dst = c->cb + a;
    uint16_t *dz = c->db + a;
    const uint16_t zv = depth16(s->t);
    const ray_tex *t = s->tex;
    const int f = fog_of(s->t);
    if (!t || !t->levels || f >= 256) {
        for (int y = a; y < b; y++) { *dst++ = C.fog; *dz++ = zv; }
        return;
    }
    float lh = C.proj / s->t;  // Pixel pro Welteinheit
    int kf = KT[f];
    if (s->dark) kf = kf * 218 >> 8;
    const uint32_t fp = FOGPRE[f];
    // Detailgrad: größerer von senkrechtem und waagrechtem Texelschritt pro Pixel
    int th0 = 1 << t->hbits;
    float vfoot = th0 / lh, ra = fabsf(s->rda);
    float hfoot = (float)(1 << t->wbits) / (lh * (ra > 1e-3f ? ra : 1e-3f));
    int lod = lod16(hfoot > vfoot ? hfoot : vfoot), ml = lod >> 4;
    if (ml >= t->levels - 1) { ml = t->levels - 1; lod = ml << 4; }
    const uint32_t *col[2];
    int hbl[2];
    uint32_t hmask[2];
    for (int j = 0; j < 2; j++) {
        int l = ml + j < t->levels ? ml + j : ml;
        int hb = t->hbits - l, wb = t->wbits - l;
        int tu = (int)(s->u * (1 << wb)) & ((1 << wb) - 1);
        col[j] = t->mip[l] + (tu << hb);
        hbl[j] = 16 + l;
        hmask[j] = (1u << hb) - 1;
    }
    float za = C.eye - RS[a] * s->t, zb = C.eye - RS[b - 1] * s->t;   // Welthöhe der ersten/letzten Zeile
    int32_t v = (int32_t)((ZREF - (za - s->zoff)) * th0 * 65536.0f);
    int32_t dv = (int32_t)(th0 / lh * 65536.0f);
    int L0[3], L1[3];
    lsample(s->hx, s->hy, za, L0);
    if (b - a > 1) lsample(s->hx, s->hy, zb, L1); else memcpy(L1, L0, sizeof L0);
    lspan L;
    lspan_init(&L, L0, L1, b - a - 1);
    const int frac = lod & 15, x = c->x;
    const uint8_t *bx = &BAYER[0][x & 3];
    const int bq = C.bands ? (1 << C.bshift) / 16 : 0;
    if (frac == 0 && L.gray && !L.over && !C.bands) {   // häufigster Fall: eine Mip-Stufe, graues Licht
        const uint32_t *cl = col[0];
        const int hs = hbl[0];
        const uint32_t hm = hmask[0];
        int lr = L.r, dr = L.dr;
        for (int y = a; y < b; y++, v += dv, lr += dr) {
            uint32_t tx = cl[(uint32_t)(v >> hs) & hm];
            *dst++ = SHADE(tx, (uint32_t)((lr >> 8) * kf >> 7), fp);
            *dz++ = zv;
        }
        return;
    }
    int lr = L.r, lg = L.g, lb = L.b;
    const int dr = L.dr, dg = L.dg, db = L.db;
    const bool gray = L.gray && !L.over;
    for (int y = a; y < b; y++, v += dv, lr += dr, lg += dg, lb += db) {
        const int bay = bx[(y & 3) * 4];
        const int j = frac > bay;
        uint32_t tx = col[j][(uint32_t)(v >> hbl[j]) & hmask[j]];
        const int q = bay * bq;
        if (gray) *dst++ = SHADE(tx, (uint32_t)(lq(lr, q) * kf >> 7), fp);
        else *dst++ = SHADE(lit(tx, lq(lr, q), lq(lg, q), lq(lb, q)), (uint32_t)kf, fp);
        *dz++ = zv;
    }
}

// Oberseite/Unterseite: waagrecht (B = 0) oder Rampe. Exakte Perspektive alle 8 Zeilen, dazwischen linear (wie die
// Spans von Quake): Weltkoordinate, Tiefe und Nebel laufen pro Pixel mit Additionen. Mip-Stufe je Block.
#define FSUB 8
static inline float flat_t(const surf *s, int y) {
    float tt = s->type == SF_RAMP ? (C.eye - s->A) / (RS[y] + s->B) : (C.eye - s->A) * RCP[y];
    return tt > 1e-4f ? tt : 1e-4f;
}
// Wabern wie das Wasser im Software-Quake: Texturkoordinaten um eine Sinuswelle der jeweils anderen Achse versetzt
static int32_t WARP[256];   // 16.16, Amplitude 0,07 Zellen
static void warp_init(void) {
    if (WARP[64]) return;
    for (int i = 0; i < 256; i++) WARP[i] = (int32_t)(sinf(i * 6.2831853f / 256.0f) * 0.07f * 65536.0f);
}
static void draw_liquid(col_t *c, int a, int b, const surf *s) {
    uint32_t *dst = c->cb + a;
    uint16_t *dz = c->db + a;
    const ray_tex *t = s->tex;
    const float h = C.eye - s->A;
    const int ph = C.wphase;
    for (int y = a; y < b; y++) {
        float tt = h * RCP[y];
        if (!(tt > 0)) tt = 1e-4f;
        int fi = (int)(tt * C.fq);
        uint16_t zv = depth16(tt);
        if (fi >= FOGN || !t || !t->levels) { *dst++ = C.fog; *dz++ = zv; continue; }
        int f = FOGT[fi];
        int32_t fx = (int32_t)((C.x + tt * c->rdx) * 65536.0f), fy = (int32_t)((C.y + tt * c->rdy) * 65536.0f);
        int32_t wx = fx + WARP[((fy >> 10) + ph) & 255], wy = fy + WARP[((fx >> 10) + ph) & 255];
        int lod = lod16_fast(tt * C.invproj * (float)(1 << t->wbits) * 1.5f), ml = lod >> 4;
        if (ml > t->levels - 1) ml = t->levels - 1;
        int sh = 16 - (t->wbits - ml), sv = 16 - (t->hbits - ml), hb = t->hbits - ml;
        uint32_t tx = t->mip[ml][(((uint32_t)wx & 0xFFFF) >> sh << hb) | (((uint32_t)wy & 0xFFFF) >> sv)];
        // leuchtet (eigenes Licht, wie Lava): leicht überhell, Nebel wie überall
        *dst++ = SHADE(lit(tx, 150, 150, 150), (uint32_t)KT[f], FOGPRE[f]);
        *dz++ = zv;
    }
}

static void draw_flat(col_t *c, int a, int b, const surf *s) {
    if (s->liquid) { draw_liquid(c, a, b, s); return; }
    uint32_t *dst = c->cb + a;
    uint16_t *dz = c->db + a;
    const ray_tex *t = s->tex;
    float ta = flat_t(s, a), tb = flat_t(s, b - 1);
    int L0[3], L1[3];
    lsample(C.x + ta * c->rdx, C.y + ta * c->rdy, s->A + s->B * ta, L0);
    if (b - a > 1) lsample(C.x + tb * c->rdx, C.y + tb * c->rdy, s->A + s->B * tb, L1); else memcpy(L1, L0, sizeof L0);
    lspan L;
    lspan_init(&L, L0, L1, b - a - 1);
    if (!t || !t->levels) {
        for (int y = a; y < b; y++) { *dst++ = C.fog; *dz++ = depth16(flat_t(s, y)); }
        return;
    }
    const bool gray = L.gray && !L.over, fast = gray && !C.bands;
    const int x = c->x;
    const uint8_t *bx = &BAYER[0][x & 3];
    const int bq = C.bands ? (1 << C.bshift) / 16 : 0;
    const float tw = (float)(1 << t->wbits);
    const float h = fabsf(C.eye - s->A) > 0.02f ? fabsf(C.eye - s->A) : 0.02f;
    const float across = C.invproj * tw, along = C.invproj * c->rdlen * tw / h;   // ·t bzw. ·t² = Texel pro Pixel
    const int top = t->levels - 1;
    const bool aniso = C.aniso;   // ferne Böden: zwei Abtastungen längs der Tiefe (gegen Moiré)
    float t0 = ta;
    for (int y = a; y < b;) {
        int e = y + FSUB < b ? y + FSUB : b;
        int n = e - y;
        // Blockende: erste Zeile des nächsten Blocks (bzw. letzte Zeile des Stücks)
        int ye = e < b ? e : b - 1;
        int steps = ye - y > 0 ? ye - y : 1;
        float t1 = ye > y ? flat_t(s, ye) : t0;
        int32_t fx0 = (int32_t)((C.x + t0 * c->rdx) * 65536.0f), fy0 = (int32_t)((C.y + t0 * c->rdy) * 65536.0f);
        int32_t fx1 = (int32_t)((C.x + t1 * c->rdx) * 65536.0f), fy1 = (int32_t)((C.y + t1 * c->rdy) * 65536.0f);
        int32_t dfx = (fx1 - fx0) / steps, dfy = (fy1 - fy0) / steps;
        float zz0 = t0 * C.zk * 16.0f, zz1 = t1 * C.zk * 16.0f;
        int32_t zq0 = (int32_t)(zz0 < 1048000.0f ? zz0 : 1048000.0f), zq1 = (int32_t)(zz1 < 1048000.0f ? zz1 : 1048000.0f);
        int32_t dzq = (zq1 - zq0) / steps;
        float fq0 = t0 * C.fq, fq1 = t1 * C.fq;
        if (fq0 >= FOGN && fq1 >= FOGN) {   // ganz im Nebel
            for (int k = 0; k < n; k++, zq0 += dzq) { *dst++ = C.fog; *dz++ = (uint16_t)(zq0 >> 4 > 65534 ? 65534 : zq0 >> 4); }
            L.r += L.dr * n; L.g += L.dg * n; L.b += L.db * n;
            y = e; t0 = t1;
            continue;
        }
        int fi0 = fq0 < FOGN ? (int)fq0 : FOGN - 1, fi1 = fq1 < FOGN ? (int)fq1 : FOGN - 1;
        int f0 = FOGT[fi0] << 8, df = ((FOGT[fi1] << 8) - f0) / steps;
        float tm = (t0 + t1) * 0.5f;
        float al = tm * tm * along, ac = tm * across;
        float foot = aniso ? (ac > al * 0.5f ? ac : al * 0.5f) : (ac > al * 0.7f ? ac : al * 0.7f);
        int lod = lod16_fast(foot);
        int ml0 = lod >> 4;
        if (ml0 > top) { ml0 = top; lod = top << 4; }
        int ml1 = ml0 < top ? ml0 + 1 : top;
        const int frac = lod & 15;
        // zwei Mip-Stufen als Tabellen: Auswahl je Pixel ohne Verzweigung (Bayer ist für die Sprungvorhersage Rauschen)
        const uint32_t *MP[2] = {t->mip[ml0], t->mip[ml1]};
        const int SH[2] = {16 - (t->wbits - ml0), 16 - (t->wbits - ml1)}, SV[2] = {16 - (t->hbits - ml0), 16 - (t->hbits - ml1)};
        const int HB[2] = {t->hbits - ml0, t->hbits - ml1};
        // zweite Abtastung: ±¼ Fußabdruck längs des Strahls (nur wenn verkleinert wird)
        int32_t ox = 0, oy = 0;
        const bool two = aniso && al > 1.3f * LOD_BIAS;
        if (two) {
            float q = tm * tm * C.invproj / h * 0.25f * 65536.0f;   // Welt-Abstand je Zeile · ¼
            ox = (int32_t)(q * c->rdx); oy = (int32_t)(q * c->rdy);
        }
        int lr = L.r, lg = L.g, lb = L.b;
        const int dr = L.dr, dg = L.dg, db = L.db;
        uint32_t *o = dst;
        uint16_t *oz = dz;
        if (fast && !two && (frac == 0 || ml0 == ml1) && zq0 + dzq * n < 65534 * 16 && zq0 + dzq * n >= 0) {
            // häufigster Fall: eine Mip-Stufe, graues Licht, Nebel je Block – Register statt Tabellen
            const uint32_t *mp = MP[0];
            const int sh = SH[0], sv = SV[0], hb = HB[0];
            const int fg = (f0 + df * (n >> 1)) >> 8, kf = KT[fg];
            const uint32_t fp = FOGPRE[fg];
            for (int k = 0; k < n; k++) {
                uint32_t tu = ((uint32_t)fx0 & 0xFFFF) >> sh, tv = ((uint32_t)fy0 & 0xFFFF) >> sv;
                uint32_t tx = mp[(tu << hb) | tv];
                *o++ = SHADE(tx, (uint32_t)((lr >> 8) * kf >> 7), fp);
                *oz++ = (uint16_t)(zq0 >> 4);
                fx0 += dfx; fy0 += dfy; zq0 += dzq; lr += dr;
            }
            y += n;
            dst = o; dz = oz;
            L.r = lr; L.g += dg * n; L.b += db * n;
            t0 = t1;
            continue;
        }
        for (int k = 0; k < n; k++, y++) {
            const int bay = bx[(y & 3) * 4];
            const int j = frac > bay;
            const uint32_t *mp = MP[j];
            const int sh = SH[j], sv = SV[j], hb = HB[j];
            uint32_t tx;
            if (two) {
                uint32_t ua = ((uint32_t)(fx0 + ox) & 0xFFFF) >> sh, va = ((uint32_t)(fy0 + oy) & 0xFFFF) >> sv;
                uint32_t ub = ((uint32_t)(fx0 - ox) & 0xFFFF) >> sh, vb = ((uint32_t)(fy0 - oy) & 0xFFFF) >> sv;
                uint32_t p = mp[(ua << hb) | va], q = mp[(ub << hb) | vb];
                tx = (p & q) + ((p ^ q) >> 1 & 0x7F7F7F);
            } else {
                uint32_t tu = ((uint32_t)fx0 & 0xFFFF) >> sh, tv = ((uint32_t)fy0 & 0xFFFF) >> sv;
                tx = mp[(tu << hb) | tv];
            }
            const int fg = f0 >> 8;
            if (fast) *o++ = SHADE(tx, (uint32_t)((lr >> 8) * KT[fg] >> 7), FOGPRE[fg]);
            else {
                const int q = bay * bq;
                if (gray) *o++ = SHADE(tx, (uint32_t)(lq(lr, q) * KT[fg] >> 7), FOGPRE[fg]);
                else *o++ = SHADE(lit(tx, lq(lr, q), lq(lg, q), lq(lb, q)), (uint32_t)KT[fg], FOGPRE[fg]);
            }
            *oz++ = (uint16_t)(zq0 >> 4 > 65534 ? 65534 : zq0 >> 4);
            fx0 += dfx; fy0 += dfy; zq0 += dzq; f0 += df;
            lr += dr; lg += dg; lb += db;
        }
        dst = o; dz = oz;
        L.r = lr; L.g = lg; L.b = lb;
        t0 = t1;
    }
}

// Pick: Treffer in Zeile prow festhalten
static void probe_hit(col_t *c, const surf *s) {
    ray_hit3 *h = c->pr;
    int y = c->prow;
    float t;
    if (s->type == SF_FACE) t = s->t;
    else if (s->type == SF_RAMP) t = (C.eye - s->A) / (RS[y] + s->B);
    else t = (C.eye - s->A) * RCP[y];
    h->t = t; h->cx = s->cx; h->cy = s->cy; h->what = s->what; h->part = s->liquid ? 5 : s->part; h->side = s->side;
    h->x = C.x + t * c->rdx; h->y = C.y + t * c->rdy; h->z = C.eye - RS[y] * t;
    h->nx = h->ny = h->nz = 0;
    if (s->what == 0) {
        h->u = s->u;
        float tz = ZREF - (h->z - s->zoff);
        h->v = tz - floorf(tz);
        if (s->side == 0) h->nx = -1; else if (s->side == 1) h->nx = 1; else if (s->side == 2) h->ny = -1; else if (s->side == 3) h->ny = 1;
    } else {
        h->u = h->x - s->cx; h->v = h->y - s->cy;
        h->nz = s->what == 1 ? 1.0f : -1.0f;
    }
    c->nw = 0;
}

// Zeilen [a, b) einer Fläche, beschnitten auf die offenen Abschnitte. Waagrechte Flächen gleicher Höhe und Textur
// aus benachbarten Zellen werden zu einem Stück verbunden (bis MERGE Zeilen, damit Lichtverläufe erhalten bleiben).
#define MERGE 24
static void draw_flat(col_t *c, int a, int b, const surf *s);
static inline void flush_flat(col_t *c, int k) {
    if (c->pv[k]) { draw_flat(c, c->pa[k], c->pb[k], &c->pend[k]); c->pv[k] = false; }
}
static void emit(col_t *c, int a, int b, const surf *s) {
    if (a >= b) return;
    for (int k = 0; k < c->nw; k++) {
        int lo = a > c->w[k].a ? a : c->w[k].a, hi = b < c->w[k].b ? b : c->w[k].b;
        if (lo >= hi) continue;
        if (c->pr) {
            if (c->prow >= lo && c->prow < hi) { probe_hit(c, s); return; }
            continue;
        }
        if (s->type == SF_FACE) { draw_face(c, lo, hi, s); continue; }
        int q = s->what == 1 ? 0 : 1;
        if (c->pv[q] && s->type == SF_FLAT && c->pend[q].type == SF_FLAT && c->pend[q].A == s->A && c->pend[q].tex == s->tex && c->pend[q].liquid == s->liquid &&
            (hi == c->pa[q] || lo == c->pb[q]) && (c->pb[q] - c->pa[q]) + (hi - lo) <= MERGE) {
            if (lo < c->pa[q]) c->pa[q] = lo;
            if (hi > c->pb[q]) c->pb[q] = hi;
            continue;
        }
        flush_flat(c, q);
        c->pend[q] = *s; c->pa[q] = lo; c->pb[q] = hi; c->pv[q] = true;
    }
}

// offene Abschnitte mit der Vereinigung von pass[] schneiden
static void keep_only(col_t *c, const rspan *pass, int np) {
    rspan nw[MAXWIN];
    int n = 0;
    for (int k = 0; k < c->nw; k++)
        for (int p = 0; p < np; p++) {
            int lo = c->w[k].a > pass[p].a ? c->w[k].a : pass[p].a, hi = c->w[k].b < pass[p].b ? c->w[k].b : pass[p].b;
            if (lo >= hi) continue;
            if (n == MAXWIN) { nw[n - 1].b = hi; continue; }   // zu viele: zusammenlegen (nie offene Löcher)
            nw[n++] = (rspan){lo, hi};
        }
    // sortieren (pass kommt in beliebiger Reihenfolge)
    for (int i = 1; i < n; i++)
        for (int j = i; j > 0 && nw[j].a < nw[j - 1].a; j--) { rspan tmp = nw[j]; nw[j] = nw[j - 1]; nw[j - 1] = tmp; }
    memcpy(c->w, nw, sizeof(rspan) * (size_t)n);
    c->nw = n;
}

// Zeilen [a, b) schließen
static void close_rows(col_t *c, int a, int b) {
    if (a >= b) return;
    rspan pass[2] = {{C.y0, a}, {b, C.y1}};
    keep_only(c, pass, 2);
}

typedef struct {   // Angaben zur Vorderseite beim Eintritt
    float u, rda, hx, hy;
    int side, pside;   // 0 x-Seite, 1 y-Seite; pside = Seite für Pick (0 W, 1 O, 2 N, 3 S)
} entry_t;

// Strahlstück [t0, t1] durch eine Zelle mit den Festkörpern S
static void segment(col_t *c, const solid_t *S, int n, float t0, float t1, bool faces, const entry_t *e, int mx, int my) {
    surf s = {0};
    s.cx = mx; s.cy = my;
    const float k0 = t0 > 0 ? C.proj / t0 : -1.0f, k1 = t1 > 0 ? C.proj / t1 : -1.0f;
    for (int k = 0; k < n; k++) {
        const solid_t *o = &S[k];
        float gtop0 = k + 1 < n ? S[k + 1].a0 : INFINITY;
        float gbot0 = k > 0 ? S[k - 1].b0 : -INFINITY;
        s.part = o->part;
        if (faces && t0 > 0) {   // Vorderseite
            int ra = rowof(Yk(o->b0, k0)), rb = rowof(Yk(o->a0, k0));
            if (ra < rb) {
                s.type = SF_FACE; s.what = 0; s.tex = o->face ? &TEX[o->face] : NULL; s.t = t0; s.u = e->u; s.zoff = 0;
                s.rda = e->rda; s.hx = e->hx; s.hy = e->hy; s.side = e->pside; s.dark = e->side == 1;
                emit(c, ra, rb, &s);
            }
        }
        if (o->b0 < INFINITY) {   // Oberseite
            int ra = rowof(maxf(Yk(o->b1, k1), Yk(gtop0, k0))), rb = rowof(Yk(o->b0, k0));
            if (ra < rb) {
                s.type = o->ramp ? SF_RAMP : SF_FLAT; s.what = 1; s.tex = o->top ? &TEX[o->top] : NULL; s.A = o->A; s.B = o->B;
                s.side = -1; s.liquid = o->part == 5;
                emit(c, ra, rb, &s);
                s.liquid = false;
            }
        }
        if (o->a0 > -INFINITY) {  // Unterseite
            int ra = rowof(Yk(o->a0, k0)), rb = rowof(minf(Yk(o->a1, k1), Yk(gbot0, k0)));
            if (ra < rb) {
                s.type = SF_FLAT; s.what = 2; s.tex = o->bot ? &TEX[o->bot] : NULL; s.A = o->a0; s.B = 0; s.side = -1;
                emit(c, ra, rb, &s);
            }
        }
        if (!c->nw) return;
    }
    // durch die Lufträume weiter
    rspan pass[4];
    int np = 0;
    for (int k = 0; k < n; k++) {
        float lo0 = S[k].b0, lo1 = S[k].b1;
        float hi0 = k + 1 < n ? S[k + 1].a0 : INFINITY, hi1 = k + 1 < n ? S[k + 1].a1 : INFINITY;
        int ra = rowof(maxf(Yk(hi0, k0), Yk(hi1, k1))), rb = rowof(minf(Yk(lo0, k0), Yk(lo1, k1)));
        if (ra < rb && np < 4) pass[np++] = (rspan){ra, rb};
    }
    keep_only(c, pass, np);
}

static void column(col_t *c) {
    const float rdx = c->rdx, rdy = c->rdy;
    int mx = (int)floorf(C.x), my = (int)floorf(C.y);
    float ddx = rdx == 0 ? 1e30f : fabsf(1.0f / rdx), ddy = rdy == 0 ? 1e30f : fabsf(1.0f / rdy);
    int sx, sy;
    float sdx, sdy;
    if (rdx < 0) { sx = -1; sdx = (C.x - mx) * ddx; } else { sx = 1; sdx = (mx + 1.0f - C.x) * ddx; }
    if (rdy < 0) { sy = -1; sdy = (C.y - my) * ddy; } else { sy = 1; sdy = (my + 1.0f - C.y) * ddy; }
    float t0 = 0;
    int eside = -1;
    bool was_in = false;
    entry_t e = {0};
    for (int guard = 0; guard < 4 * RAY_MAX_MAP + 4 && c->nw; guard++) {
        int nside;
        float t1;
        if (sdx < sdy) { t1 = sdx; nside = 0; } else { t1 = sdy; nside = 1; }
        bool last = t1 >= C.fogdist;
        if (last) t1 = C.fogdist;
        if (inside(mx, my)) {
            was_in = true;
            const rcell *cl = &M.c[my * M.w + mx];
            // Schnellpfad: einfache Zelle (Boden, ggf. Decke; keine Rampe, Platte, Tür) und ein offener Abschnitt
            if (c->nw == 1 && !cl->wall && !(cl->slo < cl->shi) && !(cl->ramp && cl->rise > 0) && !(cl->ltex && cl->lz > cl->fz && cl->lz < liq_eye)) {
                const float F = cl->fz, Cz = cl->ctex ? ceil_of(cl) : INFINITY;
                if (Cz > F) {
                    const float k0 = t0 > 0 ? C.proj / t0 : -1.0f, k1 = C.proj / t1;
                    const float yF0 = Yk(F, k0), yF1 = Yk(F, k1), yC0 = Yk(Cz, k0), yC1 = Yk(Cz, k1);
                    const int rF0 = rowof(yF0), rC0 = rowof(yC0), wa = c->w[0].a, wb = c->w[0].b;
                    surf s;
                    s.cx = mx; s.cy = my; s.liquid = false;
                    if (t0 > 0 && (rC0 > wa || rF0 < wb)) {   // Vorderseiten: Sturz oben, Stufe unten
                        float hx = C.x + t0 * rdx, hy = C.y + t0 * rdy;
                        float w = eside == 0 ? hy : hx;
                        float u = w - floorf(w);
                        if ((eside == 0 && rdx < 0) || (eside == 1 && rdy > 0)) u = 1.0f - u;
                        s.type = SF_FACE; s.what = 0; s.t = t0; s.u = u; s.zoff = 0; s.rda = eside ? rdy : rdx;
                        s.side = face_side(eside, rdx, rdy); s.dark = eside == 1;
                        s.hx = hx - (eside == 0 ? sx * 0.02f : 0); s.hy = hy - (eside == 1 ? sy * 0.02f : 0);
                        if (rC0 > wa) {
                            uint8_t lip = cl->side ? cl->side : cl->ctex;
                            s.part = 2; s.tex = &TEX[lip];
                            emit(c, wa, rC0, &s);
                        }
                        if (rF0 < wb && c->nw) {
                            uint8_t st = cl->side ? cl->side : cl->ftex;
                            s.part = 0; s.tex = st ? &TEX[st] : NULL;
                            emit(c, rF0, wb, &s);
                        }
                    }
                    if (c->nw) {
                        s.type = SF_FLAT; s.side = -1; s.B = 0;
                        int ra = rowof(maxf(yF1, yC0));
                        if (ra < rF0) { s.what = 1; s.part = 0; s.A = F; s.tex = cl->ftex ? &TEX[cl->ftex] : NULL; emit(c, ra, rF0, &s); }
                        int rb = rowof(minf(yC1, yF0));
                        if (rC0 < rb && c->nw) { s.what = 2; s.part = 2; s.A = Cz; s.tex = &TEX[cl->ctex]; emit(c, rC0, rb, &s); }
                        if (c->nw) {
                            int pa = rowof(maxf(yC0, yC1)), pb = rowof(minf(yF0, yF1));
                            if (pa < c->w[0].a) pa = c->w[0].a;
                            if (pb > c->w[0].b) pb = c->w[0].b;
                            if (pa < pb) { c->w[0].a = pa; c->w[0].b = pb; } else c->nw = 0;
                        }
                    }
                    goto next;
                }
            }
            if (eside >= 0) {
                float hx = C.x + t0 * rdx, hy = C.y + t0 * rdy;
                float w = eside == 0 ? hy : hx;
                float u = w - floorf(w);
                if ((eside == 0 && rdx < 0) || (eside == 1 && rdy > 0)) u = 1.0f - u;
                e.u = u; e.rda = eside ? rdy : rdx; e.side = eside; e.pside = face_side(eside, rdx, rdy);
                // Lichtpunkt ein Stück vor der Fläche (in der Zelle davor)
                e.hx = hx - (eside == 0 ? sx * 0.02f : 0); e.hy = hy - (eside == 1 ? sy * 0.02f : 0);
            }
            solid_t S[3];
            int n = cell_solids(cl, mx, my, C.x, C.y, rdx, rdy, t0, t1, S, RAY_SOLID_LIQUID);
            float td, du, zlo, zhi, lift;
            int ds;
            if (cl->door && door_blade(cl, mx, my, C.x, C.y, rdx, rdy, &td, &du, &ds, &zlo, &zhi, &lift) && td > t0 && td < t1) {
                segment(c, S, n, t0, td, true, &e, mx, my);
                if (c->nw) {   // Blatt
                    int ra = rowof(Yz(zhi, td)), rb = rowof(Yz(zlo, td));
                    surf s = {0};
                    s.type = SF_FACE; s.what = 0; s.part = 4; s.cx = mx; s.cy = my; s.tex = &TEX[cl->wall]; s.t = td; s.u = du;
                    s.zoff = lift; s.rda = ds ? rdy : rdx; s.side = face_side(ds, rdx, rdy); s.dark = ds == 1;
                    s.hx = C.x + td * rdx - (ds == 0 ? sx * 0.02f : 0); s.hy = C.y + td * rdy - (ds == 1 ? sy * 0.02f : 0);
                    emit(c, ra, rb, &s);
                    if (c->nw) close_rows(c, ra, rb);
                    if (c->nw) segment(c, S, n, td, t1, false, &e, mx, my);
                }
            } else {
                segment(c, S, n, t0, t1, true, &e, mx, my);
            }
        } else if (was_in) {
            break;   // Karte verlassen
        }
    next:
        if (last) break;
        if (nside == 0) { sdx += ddx; mx += sx; } else { sdy += ddy; my += sy; }
        eside = nside;
        t0 = t1;
    }
    if (c->pr) return;
    flush_flat(c, 0);
    flush_flat(c, 1);
    // Rest: Himmel über dem Horizont, sonst Nebel
    for (int k = 0; k < c->nw; k++)
        for (int y = c->w[k].a; y < c->w[k].b; y++) {
            uint32_t v;
            if (y + 0.5f < C.horizon) {
                if (C.dyn) { v = SKY_MARK; if (y + 1 > c->skylim) c->skylim = y + 1; }
                else if (C.sky) v = skyrow[y][skyu[c->x]] & 0xFFFFFF;
                else v = C.fog;
            } else v = C.fog;
            c->cb[y] = v;
            c->db[y] = 0xFFFF;
        }
}

static void col_init(col_t *c, int x) {
    float camx = 2.0f * (x + 0.5f) / DG_W - 1.0f;
    c->x = x;
    c->rdx = C.dirx + C.plx * camx; c->rdy = C.diry + C.ply * camx;
    c->rdlen = sqrtf(c->rdx * c->rdx + c->rdy * c->rdy);
    c->nw = 1; c->w[0] = (rspan){C.y0, C.y1};
    c->cb = CB + x * DG_H; c->db = DB + x * DG_H;
    c->pr = NULL; c->prow = 0;
    c->skylim = 0;
    c->pv[0] = c->pv[1] = false;
}

#define COLS_PER_JOB 8
static void cols_job(int i, void *ctx) {
    (void)ctx;
    if (C.dyn) {
        if (i == 0) { sky_work(); return; }
        i--;
    }
    int x0 = i * COLS_PER_JOB, x1 = x0 + COLS_PER_JOB < DG_W ? x0 + COLS_PER_JOB : DG_W;
    for (int x = x0; x < x1; x++) {
        col_t c;
        col_init(&c, x);
        column(&c);
        SKYLIM[x] = (int16_t)c.skylim;
    }
}

// Spaltenpuffer -> Bild (Kacheln 8×8), Tiefe zeilenweise
#define TROWS 16
static void transpose_job(int i, void *ctx) {
    (void)ctx;
    int ya = C.y0 + i * TROWS, yb = ya + TROWS < C.y1 ? ya + TROWS : C.y1;
    for (int x0 = 0; x0 < DG_W; x0 += 8) {
        int x1 = x0 + 8 < DG_W ? x0 + 8 : DG_W;
        for (int y = ya; y < yb; y++) {
            uint32_t *o = dg_fb + y * DG_W;
            uint16_t *z = ZB + y * DG_W;
            for (int x = x0; x < x1; x++) { o[x] = CB[x * DG_H + y]; z[x] = DB[x * DG_H + y]; }
        }
    }
}

// --- Sprites ---------------------------------------------------------------------------------------------------------
void ray_sprite_add(const ray_sprite *s) {
    if (n_spr < RAY_MAX_SPRITES && s->img && s->img->px) SPR[n_spr++] = *s;
}

typedef struct { float depth; int i; } spr_order;

static int cmp_depth(const void *a, const void *b) {
    float da = ((const spr_order *)a)->depth, db = ((const spr_order *)b)->depth;
    return da < db ? 1 : da > db ? -1 : 0;  // weit weg zuerst
}

static void draw_sprite(const ray_sprite *s, float depth, float lat) {
    const dg_image *img = s->img;
    float ppu = C.proj / depth;  // Pixel pro Welteinheit
    const float ik = (float)img_k(img);  // @2x-Sprites: gleiche Weltgröße, doppelte Texeldichte
    float sw = img->w / ik / 64.0f * s->scale * ppu, sh = img->h / ik / 64.0f * s->scale * ppu;
    if (sw < 0.5f || sh < 0.5f) return;
    float cx = DG_W * 0.5f + lat * ppu;
    float left = cx - sw * 0.5f;
    float bot = C.horizon - (s->z - C.eye) * ppu, top = bot - sh;
    int x0 = (int)ceilf(left - 0.5f), x1 = (int)ceilf(left + sw - 0.5f);
    int y0 = (int)ceilf(top - 0.5f), y1 = (int)ceilf(bot - 0.5f);
    int cx0 = clampi(x0, 0, DG_W), cx1 = clampi(x1, 0, DG_W);
    int cy0 = clampi(y0, C.y0, C.y1), cy1 = clampi(y1, C.y0, C.y1);
    if (cx0 >= cx1 || cy0 >= cy1) return;
    int32_t du = (int32_t)(img->w / sw * 65536.0f), dv = (int32_t)(img->h / sh * 65536.0f);
    int32_t u0 = (int32_t)(((cx0 + 0.5f) - left) * img->w / sw * 65536.0f);
    int32_t v0 = (int32_t)(((cy0 + 0.5f) - top) * img->h / sh * 65536.0f);
    int f = s->bright ? 0 : fog_of(depth);
    int lr = 128, lg = 128, lb = 128;   // Licht am Ort (Lichtkarte, farbig) oder fest
    if (!s->bright) {
        if (s->light >= 0) { lr = lg = lb = (s->light + (s->light >> 7)) >> 1; }
        else {
            int L[3];
            float wx = C.x + C.dirx * depth - C.diry * lat, wy = C.y + C.diry * depth + C.dirx * lat;
            lsample(wx, wy, s->z + 0.25f, L);
            lr = L[0] >> 8; lg = L[1] >> 8; lb = L[2] >> 8;
        }
    }
    int k = s->bright ? 256 - f : KT[f];
    uint32_t fp = s->bright ? 0 : FOGPRE[f];
    int ga = clampi(s->alpha, 0, 255);
    ga += ga >> 7;
    if (s->add) { k = k * ga >> 8; fp = 0; }  // additiv: Nebel dimmt nur
    const bool neutral = lr == 128 && lg == 128 && lb == 128;
    const uint16_t zs = depth16(depth);
    int wmax = img->w - 1, hmax = img->h - 1;
    int32_t u = u0;
    for (int x = cx0; x < cx1; x++, u += du) {
        int tu = u >> 16;
        if (tu > wmax) tu = wmax;
        if (s->flip) tu = wmax - tu;
        const uint32_t *src = img->px + tu;
        uint32_t *dst = dg_fb + cy0 * DG_W + x;
        const uint16_t *zr = ZB + cy0 * DG_W + x;
        int32_t v = v0;
        for (int y = cy0; y < cy1; y++, v += dv, dst += DG_W, zr += DG_W) {
            if (zs >= *zr) continue;
            int tv = v >> 16;
            if (tv > hmax) tv = hmax;
            uint32_t t = src[tv * img->w];
            uint32_t a = t >> 24;
            if (!a) continue;
            if (!neutral) t = lit(t, lr, lg, lb);
            uint32_t c = SHADE(t, (uint32_t)k, fp);
            if (s->add) {
                uint32_t d = *dst;
                uint32_t sa = (a + (a >> 7));
                uint32_t r = (d >> 16 & 255) + ((c >> 16 & 255) * sa >> 8);
                uint32_t g = (d >> 8 & 255) + ((c >> 8 & 255) * sa >> 8);
                uint32_t b = (d & 255) + ((c & 255) * sa >> 8);
                *dst = (r > 255 ? 255 : r) << 16 | (g > 255 ? 255 : g) << 8 | (b > 255 ? 255 : b);
            } else {
                int aa = (int)(a + (a >> 7)) * ga >> 8;
                if (aa >= 256) { *dst = c; continue; }
                uint32_t d = *dst, ia = 256u - (uint32_t)aa;
                uint32_t rb = ((c & 0xFF00FFu) * (uint32_t)aa + (d & 0xFF00FFu) * ia) >> 8 & 0xFF00FFu;
                uint32_t g = ((c & 0x00FF00u) * (uint32_t)aa + (d & 0x00FF00u) * ia) >> 8 & 0x00FF00u;
                *dst = rb | g;
            }
        }
    }
}

void ray_flush(void) {
    if (!C.valid) { n_spr = 0; return; }
    static spr_order ord[RAY_MAX_SPRITES];
    static float lats[RAY_MAX_SPRITES];
    int n = 0;
    for (int i = 0; i < n_spr; i++) {
        float dx = SPR[i].x - C.x, dy = SPR[i].y - C.y;
        float depth = dx * C.dirx + dy * C.diry;
        if (depth < 0.08f || depth > C.fogdist) continue;
        lats[i] = dx * -C.diry + dy * C.dirx;
        ord[n].depth = depth; ord[n].i = i; n++;
    }
    qsort(ord, (size_t)n, sizeof ord[0], cmp_depth);
    // g3d-Modelle (g3d.draw) nach Tiefe zwischen die Sprites; die Welt verdeckt sie pixelgenau (gemeinsamer Z-Puffer)
    g3d_cam gc = {.kind = G3D_RAY, .cx = DG_W * 0.5f, .hz = C.horizon, .focal = C.proj, .cone = DG_W * 0.5f / C.proj,
                  .near = 0.05f, .far = C.fogdist, .ox = C.x, .oy = C.y, .oz = C.eye, .ax = {C.dirx, -C.diry, 0},
                  .ay = {C.diry, C.dirx, 0}, .az = {0, 0, 1}, .ground = 0, .zk = C.zk, .zcol = NULL,
                  .ovd = NULL, .ovb = NULL, .fogstart = C.fogstart, .fogk = 1.0f / (C.fogdist - C.fogstart + 1e-6f),
                  .fogmax256 = C.fogstart >= C.fogdist ? 0 : 256, .fog = C.fog, .daylight = (uint32_t)(C.lk > 255 ? 255 : C.lk) * 0x010101u,
                  .fb = dg_fb, .zb = ZB, .stride = DG_W, .y0 = C.y0, .y1 = C.y1};
    const bool g3 = g3d_begin(&gc);
    for (int j = 0; j < n; j++) {
        if (g3) g3d_until(ord[j].depth);
        draw_sprite(&SPR[ord[j].i], ord[j].depth, lats[ord[j].i]);
    }
    g3d_end();
    n_spr = 0;
}

bool ray_project(float x, float y, float z, float *sx, float *sy, float *scale, float *depth) {
    if (!C.valid) return false;
    float dx = x - C.x, dy = y - C.y;
    float d = dx * C.dirx + dy * C.diry;
    if (d < 0.05f) return false;
    float ppu = C.proj / d;
    *sx = DG_W * 0.5f + (dx * -C.diry + dy * C.dirx) * ppu;
    *sy = C.horizon - (z - C.eye) * ppu;
    *scale = ppu;
    *depth = d;
    return true;
}

// --- Bild ------------------------------------------------------------------------------------------------------------
double ray_render(const ray_view *v) {
    double t_start = dg_time_ms();
    int y0 = clampi(v->y0, 0, DG_H), y1 = clampi(v->y0 + v->h, 0, DG_H);
    if (!M.w || y0 >= y1) { n_spr = 0; ndl = 0; return 0; }
    float th = tanf(v->fov * 0.5f);
    C.x = v->x; C.y = v->y;
    C.dirx = cosf(v->ang); C.diry = sinf(v->ang);
    C.plx = -C.diry * th; C.ply = C.dirx * th;
    C.proj = DG_W * 0.5f / th;
    C.invproj = 1.0f / C.proj;
    C.horizon = (y0 + y1) * 0.5f + v->pitch;
    C.wallh = v->wallh > 0.05f ? v->wallh : 1.0f;
    M.wallh = C.wallh; M.roof_set = v->roof;
    roof_update();
    C.roof = M.roof;
    C.eye = v->eye;
    C.fog = v->fog & 0xFFFFFF;
    C.fogdist = v->fogdist > 0.5f ? v->fogdist : 64.0f;
    C.fogstart = v->fogstart < C.fogdist ? v->fogstart : 0;
#ifdef DG_EDITOR_VIEW
    C.fogstart = C.fogdist;
#endif
    C.zk = 60000.0f / C.fogdist;
    C.y0 = y0; C.y1 = y1;
    C.bands = v->bands > 0 ? v->bands : 0;
    if (C.bands) {   // Stufenweite in 8.8 als Zweierpotenz (128 = volle Helligkeit)
        int step = 128 * 256 / C.bands, b = 0;
        while ((2 << b) <= step) b++;
        C.bshift = b;
    }
    C.valid = true;
    C.aniso = g3d_quality() >= 1;
    C.wphase = (int)(v->time * 40.0f) & 255;
    liq_eye = C.eye;
    warp_init();
    C.dyn = v->dynsky;
    C.sky = v->sky && v->sky->px ? v->sky : NULL;
    if (C.dyn) {
        float ch = v->cloud_h > C.roof + 0.5f ? v->cloud_h : C.roof + 0.5f;
        sky_cam sc = {dg_fb, DG_W, 0, DG_W, y0, y1, DG_W * 0.5f, C.proj, C.horizon, NULL,
                      C.x, C.y, C.eye, v->ang, ch, v->cloud_texel > 0.01f ? v->cloud_texel : 0.25f, true, true};
        sky_begin(&sc);
    }
    if (v->fogsky) C.fog = sky_fog_avg();
    C.lk = 256; C.la = 0;
    if (v->landsky) sky_ray_light(&C.lk, &C.la);
    // Tabellen
    for (int f = 0; f <= 256; f++) {
        KT[f] = (256 - f) * C.lk >> 8;
        uint32_t c = C.fog, a = C.la;
        int g = 256 - f;
        FOGPRE[f] = (((c >> 16 & 255) * f + (a >> 16 & 255) * g) >> 8) << 16 | (((c >> 8 & 255) * f + (a >> 8 & 255) * g) >> 8) << 8 |
                    (((c & 255) * f + (a & 255) * g) >> 8);
    }
    C.fq = (FOGN - 1) / C.fogdist;
    for (int i = 0; i < FOGN; i++) FOGT[i] = (uint16_t)fog_of((i + 0.5f) / C.fq);
    for (int y = y0; y < y1; y++) {
        float s = ((y + 0.5f) - C.horizon) * C.invproj;
        RS[y] = s;
        RCP[y] = fabsf(s) > 1e-6f ? 1.0f / s : (s < 0 ? -1e6f : 1e6f);
    }
    // Panorama-Himmel
    skyn = 0;
    if (C.sky && !C.dyn) {
        const dg_image *sky = C.sky;
        skyn = v->skyscale > 0 ? skypano_n(v->skyscale) : 0;
        if (skyn) {
            int rep = skypano_rep(v->skyrep, v->skyfov > 0 ? v->skyfov : v->fov, sky->w, skyn, DG_W);
            long s0 = skypano_s0(v->ang, DG_W * 0.5f, sky->w, rep, skyn);
            for (int x = 0; x < DG_W; x++) skyu[x] = skypano_u(s0 + x, sky->w, rep, skyn);
        } else {
            float rep = v->skyrep > 0 ? v->skyrep : 1.0f;
            float ppr = sky->w * rep / 6.2831853f;
            float a0 = v->ang - v->fov * 0.5f;
            for (int x = 0; x < DG_W; x++) {
                float a = a0 + v->fov * (x + 0.5f) / DG_W;
                int u = (int)floorf(a * ppr);
                u %= sky->w;
                if (u < 0) u += sky->w;
                skyu[x] = u;
            }
        }
        // HD-Modus: alte Abbildung mit einer Bildzeile je logischem Pixel (gleich hoher Himmel wie in 320×240)
        const int skyk = dg_k / img_k(sky) > 1 ? dg_k / img_k(sky) : 1;
        for (int y = y0; y < y1; y++) {
            int sv = y - (int)(C.horizon + v->skyoff) + sky->h;
            if (skyn) { int dy = y - (int)(C.horizon + v->skyoff); sv = (dy >= 0 ? dy / skyn : -((skyn - 1 - dy) / skyn)) + sky->h; }
            else if (skyk > 1) { int dy = y - (int)(C.horizon + v->skyoff); sv = (dy >= 0 ? dy / skyk : -((skyk - 1 - dy) / skyk)) + sky->h; }
            skyrow[y] = sky->px + clampi(sv, 0, sky->h - 1) * sky->w;
        }
    }
    // Licht
    if (LG.dirty || LG.wallh != M.wallh || LG.roof != M.roof) light_bake();
    light_frame();

    // 1. Spalten (beim dynamischen Himmel zusätzlich dessen amortisierte Arbeit als ein Stück)
    int jobs = (DG_W + COLS_PER_JOB - 1) / COLS_PER_JOB + (C.dyn ? 1 : 0);
#ifdef DG_RAY_SERIAL   // Messungen: ein Kern
    for (int i = 0; i < jobs; i++) cols_job(i, NULL);
    for (int i = 0; i < (y1 - y0 + TROWS - 1) / TROWS; i++) transpose_job(i, NULL);
#else
    dg_par_for(jobs, cols_job, NULL);
    // 2. Umordnen ins Bild
    dg_par_for((y1 - y0 + TROWS - 1) / TROWS, transpose_job, NULL);
#endif
    // 3. Himmel in die markierten Pixel
    if (C.dyn) {
        int ylim = y0;
        for (int x = 0; x < DG_W; x++) if (SKYLIM[x] > ylim) ylim = SKYLIM[x];
        sky_fill_marked(ylim, SKYLIM);
    }
    // 4. Sprites und Modelle
    ray_flush();
    if (C.dyn) sky_end();
    return dg_time_ms() - t_start;
}

void ray_reset(void) {
    free_map();
    for (int i = 0; i < RAY_MAX_TEX; i++) free_tex(&TEX[i]);
    if (LG.d != LG.g) free(LG.d);
    free(LG.g);
    LG.g = LG.d = NULL;
    LG.dirty = true;
    nsl = ndl = 0;
    n_spr = 0;
    C.valid = false;
    M.wallh = M.roof = 1.0f;
    M.roof_set = 0;
    M.tops_dirty = true;
}

// --- Editor (dg_edit.c, docs/editor/EDITOR-3D.md) ------------------------------------------------------------
// Bildpunkt -> Fläche: dieselbe Spalte wie beim Zeichnen, nur die Zeile sy wird erfasst (was man sieht, wird gewählt).
bool ray_pick3(float sx, float sy, ray_hit3 *hit) {
    if (!C.valid || !M.w || !(sx >= 0 && sx < DG_W && sy >= C.y0 && sy < C.y1)) return false;
    col_t c;
    int x = (int)sx;
    col_init(&c, x);
    // genau durch den Bildpunkt (nicht nur die Spaltenmitte)
    float camx = 2.0f * sx / DG_W - 1.0f;
    c.rdx = C.dirx + C.plx * camx; c.rdy = C.diry + C.ply * camx;
    c.rdlen = sqrtf(c.rdx * c.rdx + c.rdy * c.rdy);
    ray_hit3 h;
    memset(&h, 0, sizeof h);
    h.cx = -1;
    c.pr = &h;
    c.prow = (int)sy;
    column(&c);
    if (h.cx < 0) return false;
    *hit = h;
    return true;
}

bool ray_pick(float sx, float sy, int *cx, int *cy, int *what, int *side, float *u, float *v) {
    ray_hit3 h;
    if (!ray_pick3(sx, sy, &h)) return false;
    *cx = h.cx; *cy = h.cy; *what = h.what; *side = h.what ? -1 : h.side; *u = h.u; *v = h.v;
    return true;
}
