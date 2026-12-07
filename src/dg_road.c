// dgcore – Pseudo-3D-Straße aus Segmenten (road.*), Verfahren nach Lou's Pseudo 3D Page und Jake Gordon
// (javascript-racer v4): Ringpuffer aus Segmenten mit Kurve (ddx) und Höhe, Projektion pro Segmentkante,
// Zeilen vorn -> hinten mit maxy-Clipping (Kuppen verdecken), Sprites hinten -> vorn, an der Segmentkante
// geclippt. Blickrichtung dir = -1 schaut rückwärts (Verfolgungsjagd: der Held läuft auf die Kamera zu).
//
// Ablauf pro Bild:
//   1. Segmentschleife (seriell, billig): pro Bildzeile ein Eintrag (Segment, Mitte, halbe Breite, 1/Tiefe,
//      Welt-z, Nebel, Mip-Stufe) + pro Segment die Projektion für Sprites/road.project.
//   2. Zeilen rastern (Himmel/Kulissen oberhalb, Straße/Seiten unterhalb) – optional auf zwei Kerne verteilt
//      (dg_par_run, obere/untere Bildhälfte). Texturen: Zweierpotenzen, 16.16-Festkomma, eine Texturzeile
//      pro Bildzeile (v ist konstant) → cachefreundlich; Mip-Stufen gegen Flimmern in der Ferne.
//      Ferne Zeilen überdecken längs viele Texel und Streifen: dort wird die Texturzeile nach Anteil gemittelt
//      (Zeilenpuffer, kostet pro Zeile statt pro Pixel), Wechselstreifen anteilig gemischt, dünne Linien mit
//      Deckung gezeichnet (docs/research/VOXEL-MOIRE.md §9).
//   3. Sprites (road.sprite + feste Deko pro Segment, road.decor) nach Tiefe sortieren und zeichnen;
//      stark verkleinerte mit vorgefilterten Fassungen wie FLAUSCH-KART (kein Funkeln in der Ferne).
#include <math.h>
#include <stdlib.h>
#include <string.h>

#include "dg_mods.h"
#include "dg_g3d.h"
#include "../third_party/lua-5.4.9/src/lauxlib.h"

#define RING 2048            // Segmente im Ringpuffer (Zweierpotenz)
#define RMASK (RING - 1)
#define MAX_STYLE 32
#define MAX_DRAW 400         // höchstens so viele Segmente pro Bild
#define MAX_SPR 1024         // Sprites pro Bild (dynamisch + Deko)
#define MAX_DECO 3           // feste Deko-Sprites pro Segment
#define MAX_LAYER 6
#define MAX_MIP 5
#define DECO_IMGS 64

static inline int clampi(int v, int lo, int hi) { return v < lo ? lo : v > hi ? hi : v; }
static inline float clampf(float v, float lo, float hi) { return v < lo ? lo : v > hi ? hi : v; }

// HD-Modus (docs/engine/HD-MODUS.md): das Bild hat DG_W×DG_H Bildpixel, Lua-Werte in Pixeln sind logisch (× dg_k,
// Rückgaben / dg_k). MK = Bildpixel je Grundpixel (320×240): Kulissenbilder werden MK/img_k-fach vergrößert, feste
// Pixelmaße wachsen mit. Mit dg_k = 1 / MK = 1 bleibt jede Rechnung bitgleich zum Gerät.
#define MK DG_HD

// Farbe a -> b mischen, f = 0..256 (256 = ganz b). Zwei Multiplikationen pro Kanalpaar.
static inline uint32_t mixc(uint32_t a, uint32_t b, uint32_t f) {
    uint32_t g = 256 - f;
    uint32_t rb = ((a & 0xFF00FF) * g + (b & 0xFF00FF) * f) >> 8 & 0xFF00FF;
    uint32_t gg = ((a & 0x00FF00) * g + (b & 0x00FF00) * f) >> 8 & 0x00FF00;
    return rb | gg;
}

// --- Texturen (eigene XRGB-Kopie mit Mip-Stufen und abgedunkelter Wechselstreifen-Variante) ----------
typedef struct {
    int lw, lh, nmip;                 // log2 Breite/Höhe der Stufe 0
    int ka;                           // Helligkeit der Wechselstreifen-Variante (256 = gleich)
    uint32_t *mip[2][MAX_MIP];        // [0] normal, [1] Wechselstreifen (alt)
} rtex;

static int ilog2(int v) { int l = 0; while ((1 << l) < v) l++; return l; }

static void tex_free(rtex *t) {
    for (int a = 0; a < 2; a++)
        for (int m = 0; m < MAX_MIP; m++) { free(t->mip[a][m]); t->mip[a][m] = NULL; }
    t->nmip = 0;
}

static bool tex_make(rtex *t, const dg_image *img, float alt) {
    tex_free(t);
    if (!img || !img->px || img->w < 2 || img->h < 2 || img->w > 512 || img->h > 512) return false;
    if ((img->w & (img->w - 1)) || (img->h & (img->h - 1))) return false;  // nur Zweierpotenzen
    t->lw = ilog2(img->w);
    t->lh = ilog2(img->h);
    int w = img->w, h = img->h;
    t->mip[0][0] = malloc((size_t)w * h * 4);
    if (!t->mip[0][0]) return false;
    for (int i = 0; i < w * h; i++) t->mip[0][0][i] = img->px[i] & 0xFFFFFF;
    t->nmip = 1;
    for (int m = 1; m < MAX_MIP && w > 2 && h > 2; m++) {  // Kastenfilter 2×2
        int nw = w / 2, nh = h / 2;
        uint32_t *s = t->mip[0][m - 1], *d = malloc((size_t)nw * nh * 4);
        if (!d) break;
        for (int y = 0; y < nh; y++)
            for (int x = 0; x < nw; x++) {
                uint32_t c[4] = {s[(2 * y) * w + 2 * x], s[(2 * y) * w + 2 * x + 1], s[(2 * y + 1) * w + 2 * x], s[(2 * y + 1) * w + 2 * x + 1]};
                uint32_t r = 0, g = 0, b = 0;
                for (int k = 0; k < 4; k++) { r += c[k] >> 16 & 255; g += c[k] >> 8 & 255; b += c[k] & 255; }
                d[y * nw + x] = (r / 4) << 16 | (g / 4) << 8 | (b / 4);
            }
        t->mip[0][m] = d;
        t->nmip = m + 1;
        w = nw; h = nh;
    }
    int ka = (int)(clampf(alt, 0, 2) * 256);
    t->ka = ka;
    for (int m = 0; m < t->nmip; m++) {
        int n = (img->w >> m) * (img->h >> m);
        uint32_t *d = malloc((size_t)n * 4);
        if (!d) { t->mip[1][m] = NULL; continue; }
        for (int i = 0; i < n; i++) {
            uint32_t c = t->mip[0][m][i];
            int r = clampi((int)(c >> 16 & 255) * ka >> 8, 0, 255), g = clampi((int)(c >> 8 & 255) * ka >> 8, 0, 255),
                b = clampi((int)(c & 255) * ka >> 8, 0, 255);
            d[i] = (uint32_t)(r << 16 | g << 8 | b);
        }
        t->mip[1][m] = d;
    }
    return true;
}

// --- Stile, Segmente, Deko -------------------------------------------------------------------
typedef struct {
    bool used;
    rtex road, side;
    uint32_t road_c[2], side_c[2], rumble_c[2], lane_c, hole_c[2], edge_c;
    float rumble_w, lane_w, edge_w, vlen, side_scale;
    bool has_lane, has_edge, has_rumble, lane_dash;
} rstyle;

typedef struct {
    const dg_image *img;
    float x, y, size;
    uint8_t flip;
} rdeco;

typedef struct {
    float curve, y0, y1;
    uint8_t style, flags, ndeco;
    rdeco deco[MAX_DECO];
} rseg;

#define SEG_HOLE 1      // Loch: statt Straße die Lochfarbe (Abgrund)
#define SEG_NOLANE 2    // ohne Spurmarkierung und Rumpelstreifen

static struct {
    float seglen, width;
    int lanes, rumble, draw;
    float near;
    int par;                // 0 = ein Kern, 1 = zwei Kerne, 2 = automatisch (messen)
    float bgk;              // Kulissen-Versatz pro Kurve und Segment (Pixel)
} CFG = {200, 1000, 3, 3, 150, 10, 2, 0.6f};

static rseg SEG[RING];
static int64_t seg_first, seg_end;   // gültig: [seg_first, seg_end)
static rstyle STY[MAX_STYLE];

// --- Kamera- und Bildzustand des letzten road.render (für Sprites und road.project) ---------------
typedef struct {
    int64_t idx;
    float dn, df;          // Tiefe nahe/ferne Kante (Blickrichtung)
    float xn, xf, yn, yf;  // Straßenmitte (seitlich, relativ zur Kameraachse) und Höhe
    int clip;              // maxy vor diesem Segment: tiefer liegende Bildzeilen sind verdeckt
} dseg;

static struct {
    bool valid;
    float z, xw, y, focal, hz, fardist;
    int dir;
    uint32_t fog;
    float fogstart, fogmax;
    int ndraw, top;
    dseg ds[MAX_DRAW];
    float bgx, lastz;
    bool have_lastz;
} C;

typedef struct {
    int16_t seg;           // -1 = keine Straße in dieser Zeile
    uint8_t style, flags, alt, mip, smip;
    uint8_t rf, sf;        // Straße/Seite: Texturzeilen längs mitteln (Zeile überdeckt mehr als einen Texel)
    uint16_t fog;          // 0..256
    uint16_t falt;         // Anteil der Wechselstreifen (alt) an der Zeile, 0..256
    float cx, hw, inv, zw;
    float zlo, zhi;        // Welt-z, die die Zeile längs überdeckt (nahe/ferne Kante, aufsteigend)
} rowinfo;
static rowinfo ROW[DG_H];

// Kulissen
typedef struct lcache lcache;
typedef struct { const dg_image *img; float k, y; int haze; const lcache *c; } rlayer;
static struct {
    const dg_image *sky;
    const lcache *skyc;
    uint32_t sky_top, sky_bot;
    float sky_k, sky_y;
    rlayer lay[MAX_LAYER];
    int nlay;
} BG;

// --- Sprites ---------------------------------------------------------------------------------
typedef struct {
    const dg_image *img;
    float z, x, y, size, sx, sy;
    int alpha, tintamt, bias;
    uint32_t tint;
    dg_blend blend;
    bool flip, bright, noclip;
} rspr;
static rspr SPR[MAX_SPR];
static struct { double setup, rows, spr; int nspr, ndrawn, top; } ST;  // Messwerte des letzten Bildes
static struct { int frame; double ser, par; bool use; } PAR;             // par = "auto"
static int n_spr;

// --- Segmente --------------------------------------------------------------------------------
static inline rseg *seg_get(int64_t i) { return &SEG[i & RMASK]; }

static int64_t seg_index(float z) {
    int64_t i = (int64_t)floorf(z / CFG.seglen);
    if (i < seg_first) i = seg_first;
    if (i >= seg_end) i = seg_end - 1;
    return i;
}

static float last_y(void) { return seg_end > seg_first ? seg_get(seg_end - 1)->y1 : 0; }

static void push_seg(float curve, float y0, float y1, int style, int flags) {
    if (seg_end - seg_first >= RING) seg_first++;  // ältestes Segment überschreiben
    rseg *s = seg_get(seg_end++);
    s->curve = curve; s->y0 = y0; s->y1 = y1;
    s->style = (uint8_t)style; s->flags = (uint8_t)flags; s->ndeco = 0;
}

static float ease_in(float a, float b, float t) { return a + (b - a) * t * t; }
static float ease_inout(float a, float b, float t) { return a + (b - a) * (0.5f - 0.5f * cosf(t * 3.14159265f)); }

// --- Projektion ------------------------------------------------------------------------------
// Straßenmitte und Höhe an Welt-z aus den gezeichneten Segmenten; false = nicht im Bild.
static bool locate(float z, float *d, float *xr, float *yr, int *clip) {
    if (!C.valid || C.ndraw == 0) return false;
    float dd = (z - C.z) * C.dir;
    int64_t idx = (int64_t)floorf(z / CFG.seglen);
    int n = (int)((idx - C.ds[0].idx) * C.dir);
    if (n < 0 || n >= C.ndraw) return false;
    const dseg *s = &C.ds[n];
    if (dd < s->dn - 0.01f || dd < CFG.near) return false;
    float t = (dd - s->dn) / (s->df - s->dn);
    *d = dd;
    *xr = s->xn + (s->xf - s->xn) * t;
    *yr = s->yn + (s->yf - s->yn) * t;
    *clip = s->clip;
    return true;
}

static int fog_at(float d) {
    float f = (d / C.fardist - C.fogstart) / (1.0f - C.fogstart + 1e-4f);
    if (f <= 0) return 0;
    return (int)(clampf(f, 0, 1) * C.fogmax * 256);
}

// --- Zeilen rastern ------------------------------------------------------------------------------
static void fill(uint32_t *d, int x0, int x1, uint32_t c) {
    for (int x = x0; x < x1; x++) d[x] = c;
}

// Texturspanne: eine Texturzeile, u in 16.16, Maske statt Modulo (auch rückwärts korrekt).
static void span_tex(uint32_t *d, int x0, int x1, const uint32_t *trow, int lw, int32_t u, int32_t du) {
    uint32_t mask = (1u << lw) - 1;
    for (int x = x0; x < x1; x++) { d[x] = trow[((uint32_t)u >> 16) & mask]; u += du; }
}

// Längs gefilterte Texturzeile: Mittel der Zeilen (Stufe mit Breite 1 << lw, Höhe 1 << lh), die [va, vb)
// überdecken (Texel dieser Stufe, fortlaufend, wird umgebrochen), gewichtet nach Anteil, dann Helligkeit k/256
// (Wechselstreifen anteilig). Kostet Texturbreite × wenige Zeilen pro Bildzeile, nichts pro Pixel.
static const uint32_t *tex_row_avg(const uint32_t *tex, int lw, int lh, double va, double vb, int k, uint32_t *out) {
    const int w = 1 << lw, h = 1 << lh;
    uint32_t ar[512], ag[512], ab[512];
    memset(ar, 0, sizeof(uint32_t) * w); memset(ag, 0, sizeof(uint32_t) * w); memset(ab, 0, sizeof(uint32_t) * w);
    uint32_t tot = 0;
    if (vb - va >= h) {  // überdeckt die ganze Wiederholung: alle Zeilen gleich
        for (int r = 0; r < h; r++) {
            const uint32_t *s = tex + (r << lw);
            for (int x = 0; x < w; x++) { ar[x] += s[x] >> 16 & 255; ag[x] += s[x] >> 8 & 255; ab[x] += s[x] & 255; }
        }
        tot = (uint32_t)h;
    } else {
        double r0 = floor(va);
        for (double r = r0; r < vb; r += 1.0) {
            double lo = r > va ? r : va, hi = r + 1 < vb ? r + 1 : vb;
            uint32_t wt = (uint32_t)((hi - lo) * 256 + 0.5);
            if (!wt) continue;
            const uint32_t *s = tex + ((((int64_t)r) & (h - 1)) << lw);
            for (int x = 0; x < w; x++) { ar[x] += (s[x] >> 16 & 255) * wt; ag[x] += (s[x] >> 8 & 255) * wt; ab[x] += (s[x] & 255) * wt; }
            tot += wt;
        }
        if (!tot) { tot = 1; }
    }
    const uint64_t inv = ((uint64_t)(uint32_t)k << 16) / tot;   // Summe -> Farbe·k/256 ohne Division pro Texel
    for (int x = 0; x < w; x++) {
        uint32_t r = (uint32_t)(ar[x] * inv >> 24), g = (uint32_t)(ag[x] * inv >> 24), b = (uint32_t)(ab[x] * inv >> 24);
        out[x] = (r > 255 ? 255 : r) << 16 | (g > 255 ? 255 : g) << 8 | (b > 255 ? 255 : b);
    }
    return out;
}

// Quer glätten: liest die Zeile mehr als einen Texel pro Pixel (du Texel), springen bei Bewegung einzelne Texel
// ein und aus. Kastenfilter der Breite du über die Texturzeile (Mitte voll, Nachbarn mit (du-1)/2, umgebrochen).
static const uint32_t *tex_row_blur(const uint32_t *src, int lw, float du, uint32_t *out) {
    const int w = 1 << lw, m = w - 1;
    int ws = (int)((du - 1.0f) * 0.5f * 256 + 0.5f);
    if (ws > 256) ws = 256;
    const uint32_t inv = (1u << 24) / (256 + 2 * (uint32_t)ws);  // 1/Summe der Gewichte (Q24)
    uint32_t tmp[512];
    for (int x = 0; x < w; x++) {
        uint32_t a = src[(x - 1) & m], b = src[x], c = src[(x + 1) & m];
        uint32_t r = ((a >> 16 & 255) + (c >> 16 & 255)) * ws + (b >> 16 & 255) * 256;
        uint32_t g = ((a >> 8 & 255) + (c >> 8 & 255)) * ws + (b >> 8 & 255) * 256;
        uint32_t bb = ((a & 255) + (c & 255)) * ws + (b & 255) * 256;
        tmp[x] = (uint32_t)((uint64_t)r * inv >> 24) << 16 | (uint32_t)((uint64_t)g * inv >> 24) << 8 | (uint32_t)((uint64_t)bb * inv >> 24);
    }
    memcpy(out, tmp, sizeof(uint32_t) * w);
    return out;
}

// Spanne [xa, xb) (Bildpixel, Pixel i = [i, i+1)): ab 2 Pixeln Breite hart wie fill, schmaler mit Deckung pro
// Pixel gemischt (Spur- und Rumpelstreifen in der Ferne: unter einem Pixel breit, sonst 0 oder 1 Pixel im Wechsel)
static void fill_cov(uint32_t *d, float xa, float xb, uint32_t c, int a) {
    if (xb - xa >= 2.0f && a >= 256) {
        int i0 = clampi((int)ceilf(xa - 0.5f), 0, DG_W), i1 = clampi((int)ceilf(xb - 0.5f), 0, DG_W);
        for (int x = i0; x < i1; x++) d[x] = c;
        return;
    }
    if (xb <= xa) return;
    int i0 = (int)floorf(xa), i1 = (int)ceilf(xb);
    if (i0 < 0) i0 = 0;
    if (i1 > DG_W) i1 = DG_W;
    for (int x = i0; x < i1; x++) {
        float lo = xa > x ? xa : (float)x, hi = xb < x + 1 ? xb : (float)(x + 1);
        int cov = (int)((hi - lo) * a + 0.5f);
        if (cov > 0) d[x] = mixc(d[x], c, (uint32_t)(cov > 256 ? 256 : cov));
    }
}

// Kulissen-Cache: pro Bild eine XRGB-Kopie (Dunst schon eingerechnet) und pro Zeile Läufe
// "deckend" (memcpy) bzw. "mischen" (halbtransparent); durchsichtige Pixel kosten nichts.
typedef struct { uint16_t x, n; uint8_t op; } lrun;
struct lcache {
    const dg_image *img;
    int w, h;                  // Größe im Cache (HD-Modus: Bild MK/img_k-fach vergrößert, nearest)
    int haze;
    uint32_t fog;
    uint32_t *rgb;
    uint8_t *alpha;
    lrun *runs;
    int *row0;                 // Läufe der Zeile r: runs[row0[r] .. row0[r+1])
};
#define MAX_LCACHE 12
static lcache LC[MAX_LCACHE];
static int lc_next;

static void lc_free(lcache *c) {
    free(c->rgb); free(c->alpha); free(c->runs); free(c->row0);
    memset(c, 0, sizeof *c);
}

static const lcache *lc_get(const dg_image *im, int haze, uint32_t fog) {
    if (!haze) fog = 0;
    for (int i = 0; i < MAX_LCACHE; i++)
        if (LC[i].img == im && LC[i].haze == haze && LC[i].fog == fog) return &LC[i];
    lcache *c = &LC[lc_next];
    lc_next = (lc_next + 1) % MAX_LCACHE;
    lc_free(c);
    int sk = MK / img_k(im) > 1 ? MK / img_k(im) : 1;
    int W = im->w * sk, H = im->h * sk;
    int n = W * H;
    c->rgb = malloc((size_t)n * 4);
    c->alpha = malloc((size_t)n);
    c->runs = malloc((size_t)n * sizeof(lrun));  // höchstens ein Lauf pro Pixel
    c->row0 = malloc((size_t)(H + 1) * sizeof(int));
    if (!c->rgb || !c->alpha || !c->runs || !c->row0) { lc_free(c); return NULL; }
    c->img = im; c->haze = haze; c->fog = fog; c->w = W; c->h = H;
    int nr = 0;
    for (int r = 0; r < H; r++) {
        c->row0[r] = nr;
        int cur = -1;
        for (int x = 0; x < W; x++) {
            uint32_t s = im->px[(r / sk) * im->w + x / sk], a = s >> 24;
            uint32_t col = s & 0xFFFFFF;
            if (haze) col = mixc(col, fog, (uint32_t)haze);
            c->rgb[r * W + x] = col;
            c->alpha[r * W + x] = (uint8_t)a;
            int op = a < 16 ? -1 : a >= 240 ? 0 : 1;
            if (op < 0) { cur = -1; continue; }
            if (cur >= 0 && c->runs[cur].op == op) { c->runs[cur].n++; continue; }
            c->runs[nr] = (lrun){(uint16_t)x, 1, (uint8_t)op};
            cur = nr++;
        }
    }
    c->row0[H] = nr;
    return c;
}

// Eine Bildzeile eines Kulissenbildes, waagrecht wiederholt, Versatz off (Pixel)
static void layer_row(uint32_t *d, const lcache *c, int r, int off) {
    int w = c->w;
    int u = off % w; if (u < 0) u += w;
    const uint32_t *rgb = c->rgb + r * w;
    const uint8_t *al = c->alpha + r * w;
    for (int t0 = -u; t0 < DG_W; t0 += w) {
        for (int k = c->row0[r]; k < c->row0[r + 1]; k++) {
            const lrun *rn = &c->runs[k];
            int x0 = t0 + rn->x, x1 = x0 + rn->n;
            if (x1 <= 0) continue;
            if (x0 >= DG_W) break;
            if (x0 < 0) x0 = 0;
            if (x1 > DG_W) x1 = DG_W;
            if (rn->op == 0) memcpy(d + x0, rgb + (x0 - t0), (size_t)(x1 - x0) * 4);
            else
                for (int x = x0; x < x1; x++) { uint32_t a = al[x - t0]; d[x] = mixc(d[x], rgb[x - t0], a + (a >> 7)); }
        }
    }
}

static void draw_backdrop_row(int y, uint32_t *d) {
    // Himmel: Bild (waagrecht wiederholt, unten an Horizont + sky_y) oder Verlauf
    const lcache *sc = BG.skyc;
    if (sc) {  // Maße des Caches (HD: vergrößert), Versatz C.bgx logisch -> Bildpixel
        int base = (int)(C.hz + BG.sky_y) - sc->h;
        int r = clampi(y - base, 0, sc->h - 1);
        int w = sc->w, u = (int)floorf(C.bgx * BG.sky_k * MK) % w;
        if (u < 0) u += w;
        const uint32_t *src = sc->rgb + r * w;
        for (int x = 0; x < DG_W;) {
            int n = w - u < DG_W - x ? w - u : DG_W - x;
            memcpy(d + x, src + u, (size_t)n * 4);
            x += n; u = 0;
        }
    } else {
        int f = clampi((int)(y * 256 / (C.hz > 1 ? C.hz : 1)), 0, 256);
        fill(d, 0, DG_W, mixc(BG.sky_top, BG.sky_bot, (uint32_t)f));
    }
    for (int l = 0; l < BG.nlay; l++) {
        const rlayer *ly = &BG.lay[l];
        const lcache *c = ly->c;
        if (!c) continue;
        int base = (int)(C.hz + ly->y) - c->h;
        int r = y - base;
        if (r < 0) continue;
        if (r >= c->h) r = c->h - 1;  // unterste Zeile nach unten verlängern (bis zur Straße)
        layer_row(d, c, r, (int)floorf(C.bgx * ly->k * MK));
    }
}

static void draw_road_row(int y, uint32_t *d) {
    const rowinfo *ri = &ROW[y];
    const rstyle *st = &STY[ri->style];
    float cx = ri->cx, hw = ri->hw;
    float xl = cx - hw, xr = cx + hw;
    int il = clampi((int)ceilf(xl - 0.5f), 0, DG_W), ir = clampi((int)ceilf(xr - 0.5f), 0, DG_W);
    const uint32_t fa = ri->falt;               // Anteil Wechselstreifen 0..256 (Ferne: gemischt)
    int alt = fa >= 128;
    float pxw = 1.0f / (C.focal * ri->inv);   // Welteinheiten pro Pixel in dieser Zeile
    uint32_t rowbuf[512];

    // Seiten (Boden neben der Straße): Textur in Weltkoordinaten, an der Straßenmitte verankert
    if (st->side.nmip) {
        int m = ri->smip < st->side.nmip ? ri->smip : st->side.nmip - 1;
        int lw = st->side.lw - m, lh = st->side.lh - m;
        float tscale = (float)(1 << (st->side.lw - lw)) * st->side_scale;  // Welt pro Texel dieser Stufe
        const uint32_t *trow;
        if (ri->sf) {  // längs mehrere Texel oder Streifen: Zeilen nach Anteil mitteln
            int k = 256 + (int)(((int)st->side.ka - 256) * (int)fa / 256);
            trow = tex_row_avg(st->side.mip[0][m], lw, lh, ri->zlo / tscale, ri->zhi / tscale, k, rowbuf);
        } else {
            const uint32_t *tex = st->side.mip[alt][m] ? st->side.mip[alt][m] : st->side.mip[0][m];
            int v = ((int)floorf(ri->zw / tscale)) & ((1 << lh) - 1);
            trow = tex + (v << lw);
        }
        float ustep = C.dir * pxw / tscale;
        if (fabsf(ustep) > 1.0f) trow = tex_row_blur(trow, lw, fabsf(ustep), rowbuf);
        int32_t du = (int32_t)(ustep * 65536.0f);
        if (il > 0) span_tex(d, 0, il, trow, lw, (int32_t)((C.dir * (0.5f - cx) * pxw / tscale) * 65536.0f), du);
        if (ir < DG_W) span_tex(d, ir, DG_W, trow, lw, (int32_t)((C.dir * (ir + 0.5f - cx) * pxw / tscale) * 65536.0f), du);
    } else {
        uint32_t c = mixc(st->side_c[0], st->side_c[1], fa);
        fill(d, 0, il, c);
        fill(d, ir, DG_W, c);
    }

    // Straße
    if (il < ir) {
        if (ri->flags & SEG_HOLE) {
            fill(d, il, ir, mixc(st->hole_c[0], st->hole_c[1], fa));
        } else if (st->road.nmip) {
            int m = ri->mip < st->road.nmip ? ri->mip : st->road.nmip - 1;
            int lw = st->road.lw - m, lh = st->road.lh - m;
            const uint32_t *trow;
            if (ri->rf) {
                int k = 256 + (int)(((int)st->road.ka - 256) * (int)fa / 256);
                double sc = (double)(1 << lh) / st->vlen;
                trow = tex_row_avg(st->road.mip[0][m], lw, lh, ri->zlo * sc, ri->zhi * sc, k, rowbuf);
            } else {
                const uint32_t *tex = st->road.mip[alt][m] ? st->road.mip[alt][m] : st->road.mip[0][m];
                float vv = ri->zw / st->vlen;
                int v = ((int)floorf((vv - floorf(vv)) * (1 << lh))) & ((1 << lh) - 1);
                trow = tex + (v << lw);
            }
            float ustep = (float)(1 << lw) / (2 * hw);
            if (ustep > 1.0f) trow = tex_row_blur(trow, lw, ustep, rowbuf);
            int32_t du = (int32_t)(ustep * 65536.0f) * C.dir;
            float u0 = C.dir > 0 ? (il + 0.5f - xl) * ustep : (float)(1 << lw) - (il + 0.5f - xl) * ustep;
            span_tex(d, il, ir, trow, lw, (int32_t)(u0 * 65536.0f), du);
        } else {
            fill(d, il, ir, mixc(st->road_c[0], st->road_c[1], fa));
        }
        if (!(ri->flags & (SEG_HOLE | SEG_NOLANE))) {
            if (st->has_rumble) {
                float rw = hw * st->rumble_w;
                uint32_t rc = mixc(st->rumble_c[0], st->rumble_c[1], fa);
                fill_cov(d, xl, xl + rw, rc, 256);
                fill_cov(d, xr - rw, xr, rc, 256);
            }
            int vis = st->lane_dash ? 256 - (int)fa : 256;  // Strichlinie: nur in den geraden Streifen
            if (st->has_lane && CFG.lanes > 1 && vis > 0) {
                float lw2 = hw * st->lane_w;
                for (int k = 1; k < CFG.lanes; k++) {
                    float lx = xl + 2 * hw * k / CFG.lanes;
                    fill_cov(d, lx - lw2, lx + lw2, st->lane_c, vis);
                }
            }
        }
        if (st->has_edge) {  // dunkle Kante (Pixelart-Umriss) auch am Loch; schmal (Ferne) mit Pixelanteil statt Treppe
            float ew = hw * st->edge_w;
            if (ew < 1.0f * MK) ew = 1.0f * MK;  // mindestens ein Grundpixel
            fill_cov(d, xl - ew, xl, st->edge_c, 256);
            fill_cov(d, xr, xr + ew, st->edge_c, 256);
        }
    }
    if (ri->fog) {
        uint32_t f = ri->fog, fc = C.fog;
        for (int x = 0; x < DG_W; x++) d[x] = mixc(d[x], fc, f);
    }
}

typedef struct { int y0, y1; } rjob;
static void raster_rows(void *arg) {
    const rjob *j = arg;
    for (int y = j->y0; y < j->y1; y++) {
        uint32_t *d = dg_fb + y * DG_W;
        if (ROW[y].seg < 0) draw_backdrop_row(y, d);
        else draw_road_row(y, d);
    }
}

// --- Sprites zeichnen -----------------------------------------------------------------------------
// Skaliert (nächster Nachbar), Fußpunkt unten Mitte; clip_y1 = erste verdeckte Bildzeile.
static void blit_scaled(const dg_image *img, float left, float top, float w, float h, int clip_y1, bool flip,
                        int alpha, dg_blend blend, int fog, uint32_t tint, int tintamt) {
    if (!img || !img->px || w < 0.5f || h < 0.5f) return;
    int x0 = clampi((int)ceilf(left - 0.5f), 0, DG_W), x1 = clampi((int)ceilf(left + w - 0.5f), 0, DG_W);
    int y0 = clampi((int)ceilf(top - 0.5f), 0, DG_H), y1 = clampi((int)ceilf(top + h - 0.5f), 0, clip_y1);
    if (x0 >= x1 || y0 >= y1) return;
    int ga = clampi(alpha, 0, 255);
    ga += ga >> 7;
    if (!ga) return;
    int32_t du = (int32_t)(img->w / w * 65536.0f), dv = (int32_t)(img->h / h * 65536.0f);
    int32_t u0 = (int32_t)((x0 + 0.5f - left) * img->w / w * 65536.0f);
    int32_t v = (int32_t)((y0 + 0.5f - top) * img->h / h * 65536.0f);
    int tf = clampi(tintamt, 0, 256), ff = clampi(fog, 0, 256);
    bool plain = !tf && !ff;
    // Spaltentabelle einmal pro Sprite (statt Klemmen/Spiegeln pro Pixel)
    int16_t col[DG_W];
    for (int x = x0; x < x1; x++, u0 += du) {
        int tu = clampi(u0 >> 16, 0, img->w - 1);
        col[x] = (int16_t)(flip ? img->w - 1 - tu : tu);
    }
    bool fast = plain && ga >= 256 && blend == DG_BLEND_ALPHA;
    for (int y = y0; y < y1; y++, v += dv) {
        int tv = clampi(v >> 16, 0, img->h - 1);
        const uint32_t *src = img->px + tv * img->w;
        uint32_t *d = dg_fb + y * DG_W;
        if (fast) {  // häufigster Fall: deckend, ohne Nebel/Tönung
            for (int x = x0; x < x1; x++) {
                uint32_t s = src[col[x]], a = s >> 24;
                if (a >= 250) d[x] = s & 0xFFFFFF;
                else if (a >= 8) d[x] = mixc(d[x], s & 0xFFFFFF, a + (a >> 7));
            }
            continue;
        }
        for (int x = x0; x < x1; x++) {
            uint32_t s = src[col[x]];
            uint32_t a = s >> 24;
            if (a < 8) continue;
            uint32_t c = s & 0xFFFFFF;
            if (!plain) {
                if (tf) c = mixc(c, tint, (uint32_t)tf);
                if (ff) c = mixc(c, C.fog, (uint32_t)ff);
            }
            int aa = (int)(a + (a >> 7)) * ga >> 8;
            if (blend == DG_BLEND_ADD) {
                uint32_t o = d[x];
                uint32_t rr = (o >> 16 & 255) + ((c >> 16 & 255) * (uint32_t)aa >> 8);
                uint32_t gg = (o >> 8 & 255) + ((c >> 8 & 255) * (uint32_t)aa >> 8);
                uint32_t bb = (o & 255) + ((c & 255) * (uint32_t)aa >> 8);
                d[x] = (rr > 255 ? 255 : rr) << 16 | (gg > 255 ? 255 : gg) << 8 | (bb > 255 ? 255 : bb);
            } else if (aa >= 250) {
                d[x] = c;
            } else {
                d[x] = mixc(d[x], c, (uint32_t)aa);
            }
        }
    }
}

typedef struct { float depth; int i; } sorder;
static int cmp_far_first(const void *a, const void *b) {
    const sorder *p = a, *q = b;
    if (p->depth != q->depth) return p->depth < q->depth ? 1 : -1;
    return p->i - q->i;  // gleiche Tiefe: in Aufrufreihenfolge (Schatten vor Figur)
}

// Verkleinerte Fassungen eines Sprites (Prinzip wie FLAUSCH-KART, dg_m7.c): je Stufe halbe Größe aus 2×2,
// aber mit hartem Alpha und Palettenfarben statt gemittelter Deckung (sonst werden Stiele und Umrisse
// halbdurchsichtig und verwaschen). Beim ersten Bedarf gebaut und behalten.
// Ohne sie liest ein ferner Baum nur jeden n-ten Pixel, und beim Laufen funkeln Stamm, Umriss und Blüten.
#define SPR_MIPS 4
typedef struct { const dg_image *src; const uint32_t *px0; int n; dg_image lv[SPR_MIPS]; } spr_mips;
static spr_mips SMIP[256];

static void spr_mips_free(void) {
    for (int i = 0; i < 256; i++) {
        for (int j = 0; j < SMIP[i].n; j++) free(SMIP[i].lv[j].px);
        memset(&SMIP[i], 0, sizeof SMIP[i]);
    }
}

static const dg_image *spr_level(const dg_image *img, int l) {
    spr_mips *e = &SMIP[(((uintptr_t)img >> 4) ^ ((uintptr_t)img >> 12)) & 255];
    if (e->src != img || e->px0 != img->px) {   // anderes Bild auf dem Platz (oder neu geladen)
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
                uint32_t q[4], r = 0, g = 0, b = 0, n = 0;
                for (int j = 0; j < 4; j++) {
                    int sx = 2 * x + (j & 1), sy = 2 * y + (j >> 1);
                    if (sx >= p->w) sx = p->w - 1;
                    if (sy >= p->h) sy = p->h - 1;
                    uint32_t c = p->px[sy * p->w + sx];
                    if ((c >> 24) < 128) continue;
                    q[n++] = c;
                    r += c >> 16 & 255; g += c >> 8 & 255; b += c & 255;
                }
                // Pixel-Look: Alpha hart (mindestens 2 von 4 deckend), Farbe = der Originalpixel, der dem Mittel am
                // nächsten liegt (nur Palettenfarben, keine verwaschenen Zwischentöne an Stielen und Umrissen)
                uint32_t best = 0, bd = 0xFFFFFFFF;
                for (uint32_t j = 0; j < n; j++) {
                    int dr = (int)(q[j] >> 16 & 255) * (int)n - (int)r, dg = (int)(q[j] >> 8 & 255) * (int)n - (int)g,
                        db = (int)(q[j] & 255) * (int)n - (int)b;
                    uint32_t dd = (uint32_t)(dr * dr * 2 + dg * dg * 4 + db * db);
                    if (dd < bd) { bd = dd; best = q[j]; }
                }
                px[y * w + x] = n < 2 ? 0 : 0xFF000000u | (best & 0xFFFFFF);
            }
        e->lv[e->n].w = w; e->lv[e->n].h = h; e->lv[e->n].px = px;
        e->n++;
    }
    return l > e->n ? (e->n ? &e->lv[e->n - 1] : img) : (l ? &e->lv[l - 1] : img);
}

static void draw_sprite(const rspr *s, float d, float xr, float yr, int clip) {
    const dg_image *img = s->img;
    float k = C.focal / d;
    float h = s->size * k * s->sy, w = s->size * k * s->sx * img->w / img->h;
    {   // stark verkleinert (mehr als 1,5 Bildpixel je Bildschirmpixel): vorgefilterte Fassung nehmen
        float ratio = h > 0 ? img->h / h : 0;
        int l = 0;
        while (ratio > 1.5f && l < SPR_MIPS) { ratio *= 0.5f; l++; }
        if (l) img = spr_level(img, l);
    }
    if (h > DG_H * 3 || w > DG_W * 4) return;  // direkt vor der Kamera: weglassen
    float sx = DG_W * 0.5f + C.dir * (xr + s->x * CFG.width - C.xw) * k;
    float sy = C.hz - (yr + s->y - C.y) * k;
    int cy = s->noclip ? DG_H : clip;
    blit_scaled(img, sx - w * 0.5f, sy - h, w, h, cy, s->flip, s->alpha, s->blend, s->bright ? 0 : fog_at(d), s->tint, s->tintamt);
}

// g3d (g3d.draw(modell, z, x, y)): Mittelpunkt wie ein Sprite über die gezeichneten Segmente (Kurven, Kuppen); das Modell
// selbst liegt lokal gerade (vorn = Strecke). clip: Zeilen ab der Kuppenkante des Segments sind verdeckt.
static bool g3d_place(float z, float x, float y, float *f, float *r, float *u, float *gu, int *clip) {
    float d, xr, yr;
    if (!locate(z, &d, &xr, &yr, clip)) return false;
    *f = d;
    *r = C.dir * (xr + x * CFG.width - C.xw);
    *u = yr + y - C.y;
    *gu = yr - C.y;
    return true;
}

static void flush_sprites(void) {
    static sorder ord[MAX_SPR];
    static float pd[MAX_SPR], px[MAX_SPR], py[MAX_SPR];
    static int pc[MAX_SPR];
    int n = 0;
    for (int i = 0; i < n_spr; i++) {
        float d, xr, yr;
        int clip;
        if (!locate(SPR[i].z, &d, &xr, &yr, &clip)) continue;
        if (C.focal / d * SPR[i].size < 0.8f) continue;  // kleiner als ein Pixel
        pd[i] = d; px[i] = xr; py[i] = yr; pc[i] = clip;
        ord[n].depth = d - SPR[i].bias; ord[n].i = i; n++;
    }
    qsort(ord, (size_t)n, sizeof ord[0], cmp_far_first);
    float fs = clampf(C.fogstart, 0, 0.999f);
    g3d_cam gc = {.kind = G3D_ROAD, .cx = DG_W * 0.5f, .hz = C.hz, .focal = C.focal, .cone = DG_W * 0.5f / C.focal,
                  .near = CFG.near, .far = C.fardist, .ax = {(float)C.dir, 0, 0}, .ay = {0, (float)C.dir, 0}, .az = {0, 0, 1},
                  .place = g3d_place, .zk = 60000.0f / C.fardist, .fogstart = fs * C.fardist,
                  .fogk = 1.0f / (C.fardist * (1.0f - fs + 1e-4f)), .fogmax256 = C.fogmax * 256.0f, .fog = C.fog,
                  .daylight = 0xFFFFFF, .fb = dg_fb, .stride = DG_W, .y0 = 0, .y1 = DG_H};
    const bool g3 = C.valid && g3d_begin(&gc);   // g3d-Modelle nach Tiefe zwischen die Sprites
    for (int j = 0; j < n; j++) {
        int i = ord[j].i;
        if (g3) g3d_until(ord[j].depth);
        draw_sprite(&SPR[i], pd[i], px[i], py[i], pc[i]);
    }
    g3d_end();
    ST.ndrawn = n;
    n_spr = 0;
}

// --- Bild -------------------------------------------------------------------------------------
typedef struct {
    float z, x, y, h, fov, hz;
    bool has_y;
    int dir;
} rcam;

static void road_frame(const rcam *cam) {
    C.valid = false;
    C.ndraw = 0;
    C.dir = cam->dir < 0 ? -1 : 1;
    C.z = cam->z;
    C.xw = cam->x * CFG.width;
    C.focal = (DG_W * 0.5f) / tanf(clampf(cam->fov, 20, 160) * 3.14159265f / 360.0f);
    C.hz = cam->hz;
    C.fardist = CFG.draw * CFG.seglen;
    for (int y = 0; y < DG_H; y++) ROW[y].seg = -1;
    if (seg_end <= seg_first) { C.top = DG_H; C.y = cam->h; return; }

    int64_t base = seg_index(cam->z);
    float frac = cam->z / CFG.seglen - (float)base;
    frac = clampf(frac, 0, 1);
    rseg *bs = seg_get(base);
    float gy = bs->y0 + (bs->y1 - bs->y0) * frac;
    C.y = cam->has_y ? cam->y : gy + cam->h;

    // Hintergrund-Versatz: gegen die Kurve schieben (Lou/Jake)
    if (C.have_lastz) {
        float dz = clampf(cam->z - C.lastz, -4 * CFG.seglen, 4 * CFG.seglen);
        C.bgx += bs->curve * dz / CFG.seglen * CFG.bgk * C.dir;
    }
    C.lastz = cam->z;
    C.have_lastz = true;

    float pct = C.dir > 0 ? frac : 1 - frac;       // schon zurückgelegter Anteil in Blickrichtung
    float x = 0, dx = -bs->curve * pct;
    int maxy = DG_H;
    int draw = clampi(CFG.draw, 1, MAX_DRAW);
    for (int n = 0; n < draw; n++) {
        int64_t idx = base + (int64_t)C.dir * n;
        if (idx < seg_first || idx >= seg_end) break;
        rseg *s = seg_get(idx);
        float dn = C.dir > 0 ? idx * CFG.seglen - cam->z : cam->z - (idx + 1) * CFG.seglen;
        float df = dn + CFG.seglen;
        float yn = C.dir > 0 ? s->y0 : s->y1, yf = C.dir > 0 ? s->y1 : s->y0;
        float xn = x, xf = x + dx;
        x += dx;
        dx += s->curve;
        dseg *ds = &C.ds[C.ndraw++];
        ds->idx = idx;
        ds->clip = maxy;
        if (df <= CFG.near) { ds->dn = dn; ds->df = df; ds->xn = xn; ds->xf = xf; ds->yn = yn; ds->yf = yf; continue; }
        if (dn < CFG.near) {  // an der Nahebene abschneiden
            float t = (CFG.near - dn) / (df - dn);
            xn += (xf - xn) * t; yn += (yf - yn) * t; dn = CFG.near;
        }
        ds->dn = dn; ds->df = df; ds->xn = xn; ds->xf = xf; ds->yn = yn; ds->yf = yf;
        float in = 1.0f / dn, iff = 1.0f / df;
        float syn = C.hz - (yn - C.y) * C.focal * in, syf = C.hz - (yf - C.y) * C.focal * iff;
        if (syf >= maxy || syf >= syn) continue;       // hinter einer Kuppe oder Rückseite
        float sxn = DG_W * 0.5f + C.dir * (xn - C.xw) * C.focal * in;
        float sxf = DG_W * 0.5f + C.dir * (xf - C.xw) * C.focal * iff;
        int ya = (int)ceilf(syf - 0.5f), yb = (int)ceilf(syn - 0.5f);
        if (ya < 0) ya = 0;
        if (yb > maxy) yb = maxy;
        int alt = (int)((idx / (CFG.rumble > 0 ? CFG.rumble : 1)) & 1);
        float span = syn - syf;
        for (int yy = ya; yy < yb; yy++) {
            float t = (syn - (yy + 0.5f)) / span;      // 0 = nahe Kante, 1 = ferne Kante
            t = clampf(t, 0, 1);
            rowinfo *ri = &ROW[yy];
            float inv = in + (iff - in) * t;
            float d = 1.0f / inv;
            ri->seg = (int16_t)n;
            ri->style = s->style;
            ri->flags = s->flags;
            ri->alt = (uint8_t)alt;
            ri->inv = inv;
            ri->cx = sxn + (sxf - sxn) * t;
            ri->hw = CFG.width * C.focal * inv;
            ri->zw = cam->z + C.dir * d;
            ri->fog = (uint16_t)fog_at(d);
        }
        if (ya < maxy) maxy = ya;
        if (maxy <= 0) { maxy = 0; }
    }
    C.top = maxy;
    // Pro Zeile: welches Stück Welt-z sie längs überdeckt (halbe Abstände zu den Nachbarzeilen), daraus der
    // Anteil der Wechselstreifen und die Mip-Stufen. In der Ferne überdeckt eine Zeile längs viele Texel und
    // mehrere Streifen. Mit einer Abtastung pro Zeile springen sie beim Laufen (Flimmern am Horizont); deshalb
    // wird längs nach Anteil gemittelt (draw_road_row) und quer nur nach dem Fußabdruck quer verkleinert.
    for (int y = C.top; y < DG_H; y++) {
        rowinfo *ri = &ROW[y];
        if (ri->seg < 0) continue;
        const rstyle *st = &STY[ri->style];
        float df = y > 0 && ROW[y - 1].seg >= 0 ? fabsf(ROW[y - 1].zw - ri->zw) : -1;           // zur ferneren Zeile
        float dn = y + 1 < DG_H && ROW[y + 1].seg >= 0 ? fabsf(ROW[y + 1].zw - ri->zw) : -1;    // zur näheren Zeile
        if (df < 0) df = dn > 0 ? dn : 0;
        if (dn < 0) dn = df;
        if (df > 4 * dn + 1) df = 4 * dn + 1;  // Kuppe: dahinter liegt ein ferner Abschnitt, kein Teil dieser Zeile
        float za = ri->zw - C.dir * 0.5f * dn, zb = ri->zw + C.dir * 0.5f * df;
        ri->zlo = za < zb ? za : zb;
        ri->zhi = za < zb ? zb : za;
        // Anteil der ungeraden Streifengruppen (alt = (Segment / rumble) & 1) an [zlo, zhi]
        double G = (double)CFG.seglen * (CFG.rumble > 0 ? CFG.rumble : 1);
        double a = ri->zlo, b = ri->zhi;
#define ODD(z) (floor((z) / (2 * G)) * G + fmin(fmax((z) - floor((z) / (2 * G)) * 2 * G - G, 0.0), G))
        int fa = b - a > 1e-3 ? (int)((ODD(b) - ODD(a)) / (b - a) * 256 + 0.5) : ri->alt * 256;
#undef ODD
        ri->falt = (uint16_t)clampi(fa, 0, 256);
        int m = 0, sm = 0;
        ri->rf = ri->sf = 0;
        bool blend = ri->falt > 0 && ri->falt < 256;
        if (st->road.nmip) {
            float du = (float)(1 << st->road.lw) / (2 * ri->hw);                      // Texel quer pro Pixel
            float dv = (ri->zhi - ri->zlo) / st->vlen * (float)(1 << st->road.lh);    // Texel längs pro Zeile
            while (du > 1.5f && m < st->road.nmip - 1) { du *= 0.5f; m++; }
            if (dv >= 1.0f) {
                while (dv > 4.0f * (float)(1 << m) && m < st->road.nmip - 1) m++;
                ri->rf = 1;
            }
            if (blend) ri->rf = 1;
        }
        if (st->side.nmip) {
            float pxw = 1.0f / (C.focal * ri->inv);
            float du = pxw / st->side_scale, dv = (ri->zhi - ri->zlo) / st->side_scale;
            while (du > 1.5f && sm < st->side.nmip - 1) { du *= 0.5f; sm++; }
            if (dv >= 1.0f) {
                while (dv > 4.0f * (float)(1 << sm) && sm < st->side.nmip - 1) sm++;
                ri->sf = 1;
            }
            if (blend) ri->sf = 1;
        }
        ri->mip = (uint8_t)m;
        ri->smip = (uint8_t)sm;
    }
    C.valid = true;
}

static double road_render(const rcam *cam) {
    double t0 = dg_time_ms();
    road_frame(cam);
    // Zeilen aufteilen: Straßenzeilen kosten etwa doppelt so viel wie Himmelszeilen
    int top = C.top, total = top + 2 * (DG_H - top), acc = 0, split = DG_H / 2;
    for (int y = 0; y < DG_H; y++) {
        acc += y < top ? 1 : 2;
        if (acc * 2 >= total) { split = y + 1; break; }
    }
    rjob a = {0, split}, b = {split, DG_H};
    // Zwei Kerne lohnen sich nur, wenn das Aufwecken des Helfers billiger ist als die halbe Zeilenarbeit.
    // par = "auto": abwechselnd je 16 Bilder messen und die schnellere Variante 600 Bilder lang behalten.
    bool par = CFG.par == 1;
    if (CFG.par == 2) {
        int ph = PAR.frame % 632;
        par = ph < 16 ? false : ph < 32 ? true : PAR.use;
    }
    double t1 = dg_time_ms();
    if (par) dg_par_run(raster_rows, &a, &b);
    else { raster_rows(&a); raster_rows(&b); }
    double t2 = dg_time_ms();
    if (CFG.par == 2) {
        int ph = PAR.frame % 632;
        if (ph < 16) PAR.ser += t2 - t1;
        else if (ph < 32) PAR.par += t2 - t1;
        if (ph == 31) { PAR.use = PAR.par < PAR.ser * 0.9; PAR.ser = PAR.par = 0; }
        PAR.frame++;
    }
    // feste Deko der sichtbaren Segmente in die Sprite-Liste
    for (int n = 0; n < C.ndraw; n++) {
        rseg *s = seg_get(C.ds[n].idx);
        for (int k = 0; k < s->ndeco && n_spr < MAX_SPR; k++) {
            const rdeco *dc = &s->deco[k];
            rspr *p = &SPR[n_spr++];
            memset(p, 0, sizeof *p);
            p->img = dc->img;
            p->z = (C.ds[n].idx + 0.5f) * CFG.seglen;
            p->x = dc->x; p->y = dc->y; p->size = dc->size;
            p->sx = p->sy = 1;
            p->alpha = 255;
            p->blend = DG_BLEND_ALPHA;
            p->flip = dc->flip;
            p->bias = 0;
        }
    }
    int ns = n_spr;
    flush_sprites();
    double t3 = dg_time_ms();
    ST.setup = t1 - t0; ST.rows = t2 - t1; ST.spr = t3 - t2; ST.nspr = ns; ST.top = C.top;
    return t3 - t0;
}

// --- Lua-API ------------------------------------------------------------------------------------
static void push_px(lua_State *L, int v);
static float fnum(lua_State *L, int t, const char *k, float def) {
    lua_getfield(L, t, k);
    float v = lua_isnumber(L, -1) ? (float)lua_tonumber(L, -1) : def;
    lua_pop(L, 1);
    return v;
}
static bool fbool(lua_State *L, int t, const char *k, bool def) {
    lua_getfield(L, t, k);
    bool v = lua_isnil(L, -1) ? def : lua_toboolean(L, -1);
    lua_pop(L, 1);
    return v;
}

static dg_blend blend_of(lua_State *L, int idx) {
    static const char *const names[] = {"alpha", "add", "sub", "mul", "half", NULL};
    return (dg_blend)luaL_checkoption(L, idx, "alpha", names);
}

// road.config{seglen=200, width=1000, lanes=3, rumble=3, draw=150, near=10, par="auto"|true|false, bgk=0.6}
static int l_config(lua_State *L) {
    luaL_checktype(L, 1, LUA_TTABLE);
    CFG.seglen = clampf(fnum(L, 1, "seglen", CFG.seglen), 1, 1e6f);
    CFG.width = clampf(fnum(L, 1, "width", CFG.width), 1, 1e7f);
    CFG.lanes = clampi((int)fnum(L, 1, "lanes", (float)CFG.lanes), 1, 16);
    CFG.rumble = clampi((int)fnum(L, 1, "rumble", (float)CFG.rumble), 1, 1000);
    CFG.draw = clampi((int)fnum(L, 1, "draw", (float)CFG.draw), 1, MAX_DRAW);
    CFG.near = clampf(fnum(L, 1, "near", CFG.near), 0.01f, 1e6f);
    lua_getfield(L, 1, "par");
    if (lua_isboolean(L, -1)) CFG.par = lua_toboolean(L, -1) ? 1 : 0;
    else if (lua_isstring(L, -1) && strcmp(lua_tostring(L, -1), "auto") == 0) CFG.par = 2;
    lua_pop(L, 1);
    CFG.bgk = fnum(L, 1, "bgk", CFG.bgk);
    return 0;
}

// Farbe oder Textur für ein Stil-Feld: Zahl/"#rrggbb" = Farbe, sonst Bildname
static bool style_field(lua_State *L, int t, const char *k, rtex *tex, uint32_t *col, float alt, int *imk) {
    int ty = lua_getfield(L, t, k);
    if (imk) *imk = 1;
    bool ok = true;
    if (ty == LUA_TNUMBER || (ty == LUA_TSTRING && lua_tostring(L, -1)[0] == '#')) {
        *col = dg_lua_color(L, lua_gettop(L));
        tex_free(tex);
    } else if (ty == LUA_TSTRING) {
        const char *name = lua_tostring(L, -1);
        const dg_image *img = dg_lua_image(L, name);
        if (!tex_make(tex, img, alt)) ok = false;
        if (img && img->px) *col = img->px[0] & 0xFFFFFF;
        if (img && imk) *imk = img_k(img);
    }
    lua_pop(L, 1);
    return ok;
}

static uint32_t darken(uint32_t c, float k) {
    int r = clampi((int)((c >> 16 & 255) * k), 0, 255), g = clampi((int)((c >> 8 & 255) * k), 0, 255), b = clampi((int)((c & 255) * k), 0, 255);
    return (uint32_t)(r << 16 | g << 8 | b);
}

static uint32_t fcolor(lua_State *L, int t, const char *k, uint32_t def, bool *has) {
    lua_getfield(L, t, k);
    uint32_t v = def;
    bool h = !lua_isnoneornil(L, -1);
    if (h) v = dg_lua_color(L, lua_gettop(L));
    lua_pop(L, 1);
    if (has) *has = h;
    return v;
}

// Zweifarbig: {c1, c2} oder eine Farbe (dann abgedunkelt als zweite)
static void fpair(lua_State *L, int t, const char *k, uint32_t out[2], float alt, bool *has) {
    int ty = lua_getfield(L, t, k);
    if (has) *has = ty != LUA_TNIL;
    if (ty == LUA_TTABLE) {
        lua_rawgeti(L, -1, 1); out[0] = dg_lua_color(L, lua_gettop(L)); lua_pop(L, 1);
        lua_rawgeti(L, -1, 2); out[1] = lua_isnil(L, -1) ? darken(out[0], alt) : dg_lua_color(L, lua_gettop(L)); lua_pop(L, 1);
    } else if (ty != LUA_TNIL) {
        out[0] = dg_lua_color(L, lua_gettop(L));
        out[1] = darken(out[0], alt);
    }
    lua_pop(L, 1);
}

// road.style(id 1..31, {road="bild"|farbe, road2=farbe, side="bild"|farbe, side2=, rumble={c1,c2}, rumblew=0.1,
//            lane=farbe, lanew=0.025, dash=true, edge=farbe, edgew=0.012, hole={c1,c2}, alt=0.9,
//            vlen=Welteinheiten pro Texturwiederholung längs, sidescale=Welteinheiten pro Texel})
static int l_style(lua_State *L) {
    int id = (int)luaL_checkinteger(L, 1);
    luaL_argcheck(L, id >= 0 && id < MAX_STYLE, 1, "Stil-ID 0..31");
    luaL_checktype(L, 2, LUA_TTABLE);
    rstyle *s = &STY[id];
    float alt = fnum(L, 2, "alt", 0.9f);
    s->used = true;
    s->road_c[0] = 0x9a8a78; s->side_c[0] = 0x52b83a;
    int side_k;
    if (!style_field(L, 2, "road", &s->road, &s->road_c[0], alt, NULL)) return luaL_error(L, "road.style: Straßentextur fehlt oder ist keine Zweierpotenz");
    if (!style_field(L, 2, "side", &s->side, &s->side_c[0], alt, &side_k)) return luaL_error(L, "road.style: Seitentextur fehlt oder ist keine Zweierpotenz");
    s->road_c[1] = fcolor(L, 2, "road2", darken(s->road_c[0], alt), NULL);
    s->side_c[1] = fcolor(L, 2, "side2", darken(s->side_c[0], alt), NULL);
    s->rumble_c[0] = 0xffffff; s->rumble_c[1] = 0xff8fcf;
    fpair(L, 2, "rumble", s->rumble_c, alt, &s->has_rumble);
    s->hole_c[0] = 0x2a1030; s->hole_c[1] = 0x1c0a22;
    fpair(L, 2, "hole", s->hole_c, alt, NULL);
    s->lane_c = fcolor(L, 2, "lane", 0xffffff, &s->has_lane);
    s->edge_c = fcolor(L, 2, "edge", 0x2a1030, &s->has_edge);
    s->rumble_w = clampf(fnum(L, 2, "rumblew", 0.1f), 0, 1);
    s->lane_w = clampf(fnum(L, 2, "lanew", 0.02f), 0, 0.5f);
    s->edge_w = clampf(fnum(L, 2, "edgew", 0.012f), 0, 0.5f);
    s->lane_dash = fbool(L, 2, "dash", true);
    s->vlen = clampf(fnum(L, 2, "vlen", CFG.seglen * 2), 1, 1e7f);
    s->side_scale = clampf(fnum(L, 2, "sidescale", 16), 0.01f, 1e6f);
    if (side_k > 1) s->side_scale /= side_k;  // @2x-Seitentextur: sidescale gilt pro logischem Texel
    return 0;
}

// road.reset() – alle Segmente löschen (neues Spiel)
static int l_clear(lua_State *L) {
    (void)L;
    seg_first = seg_end = 0;
    C.valid = false;
    C.have_lastz = false;
    C.bgx = 0;
    n_spr = 0;
    return 0;
}

// road.push{n=, enter=, hold=, leave=, curve=0, hill=0, style=1, hole=false, nolane=false} -> Welt-z am Ende
// Kurve: enter Segmente einblenden (ease-in), hold halten, leave ausblenden (ease-in-out).
// Hügel: Höhenänderung hill (Welteinheiten) über alle Segmente, weich (ease-in-out).
static int l_push(lua_State *L) {
    luaL_checktype(L, 1, LUA_TTABLE);
    int enter = clampi((int)fnum(L, 1, "enter", 0), 0, RING);
    int hold = clampi((int)fnum(L, 1, "hold", fnum(L, 1, "n", 0)), 0, RING);
    int leave = clampi((int)fnum(L, 1, "leave", 0), 0, RING);
    float curve = fnum(L, 1, "curve", 0), hill = fnum(L, 1, "hill", 0);
    int style = clampi((int)fnum(L, 1, "style", 1), 0, MAX_STYLE - 1);
    int flags = (fbool(L, 1, "hole", false) ? SEG_HOLE : 0) | (fbool(L, 1, "nolane", false) ? SEG_NOLANE : 0);
    int total = enter + hold + leave;
    float y0 = last_y(), y1 = y0 + hill;
    float y = y0;
    for (int i = 0; i < total; i++) {
        float c = i < enter ? ease_in(0, curve, (float)i / enter) : i < enter + hold ? curve : ease_inout(curve, 0, (float)(i - enter - hold) / leave);
        float ny = ease_inout(y0, y1, (float)(i + 1) / total);
        push_seg(c, y, ny, style, flags);
        y = ny;
    }
    lua_pushnumber(L, (lua_Number)seg_end * CFG.seglen);
    return 1;
}

// road.at(z) -> kurve, höhe, stil, loch(bool), steigung (dy/dz)
static int l_at(lua_State *L) {
    float z = (float)luaL_checknumber(L, 1);
    if (seg_end <= seg_first) { lua_pushnumber(L, 0); lua_pushnumber(L, 0); lua_pushinteger(L, 0); lua_pushboolean(L, 0); lua_pushnumber(L, 0); return 5; }
    int64_t i = seg_index(z);
    rseg *s = seg_get(i);
    float t = clampf(z / CFG.seglen - (float)i, 0, 1);
    lua_pushnumber(L, s->curve);
    lua_pushnumber(L, s->y0 + (s->y1 - s->y0) * t);
    lua_pushinteger(L, s->style);
    lua_pushboolean(L, (s->flags & SEG_HOLE) != 0);
    lua_pushnumber(L, (s->y1 - s->y0) / CFG.seglen);
    return 5;
}

// road.range() -> erstes z, End-z (gültige Segmente)
static int l_range(lua_State *L) {
    lua_pushnumber(L, (lua_Number)seg_first * CFG.seglen);
    lua_pushnumber(L, (lua_Number)seg_end * CFG.seglen);
    return 2;
}

// road.trim(z) – Segmente vor z freigeben (z. B. Hasen-z minus Rückblick)
static int l_trim(lua_State *L) {
    int64_t i = (int64_t)floor(luaL_checknumber(L, 1) / CFG.seglen);
    if (i > seg_end) i = seg_end;
    if (i > seg_first) seg_first = i;
    return 0;
}

// road.decor(z, name, x [, {y=0, size=, flip=}]) – feste Deko am Segment von z (höchstens 3 pro Segment).
// Wird ohne Lua-Aufwand jedes Bild mitgezeichnet, bis das Segment freigegeben ist.
static int l_decor(lua_State *L) {
    float z = (float)luaL_checknumber(L, 1);
    const dg_image *img = dg_lua_image(L, luaL_checkstring(L, 2));
    float x = (float)luaL_checknumber(L, 3);
    int64_t i = (int64_t)floorf(z / CFG.seglen);
    if (!img || i < seg_first || i >= seg_end) { lua_pushboolean(L, 0); return 1; }
    rseg *s = seg_get(i);
    if (s->ndeco >= MAX_DECO) { lua_pushboolean(L, 0); return 1; }
    rdeco *d = &s->deco[s->ndeco++];
    d->img = img; d->x = x; d->y = 0; d->size = (float)(img->h / img_k(img)) * 10; d->flip = 0;  // logische Bildhöhe
    if (lua_istable(L, 4)) {
        d->y = fnum(L, 4, "y", 0);
        d->size = fnum(L, 4, "size", d->size);
        d->flip = fbool(L, 4, "flip", false);
    }
    lua_pushboolean(L, 1);
    return 1;
}

static void read_sprite_opts(lua_State *L, int t, rspr *p) {
    p->y = fnum(L, t, "y", p->y);
    p->size = fnum(L, t, "size", p->size);
    float sc = fnum(L, t, "scale", 1);
    p->sx = fnum(L, t, "sx", 1) * sc;
    p->sy = fnum(L, t, "sy", 1) * sc;
    p->alpha = (int)fnum(L, t, "alpha", 255);
    p->flip = fbool(L, t, "flip", false);
    p->bright = fbool(L, t, "bright", false);
    p->noclip = fbool(L, t, "noclip", false);
    p->bias = (int)fnum(L, t, "bias", 0);
    lua_getfield(L, t, "blend");
    p->blend = lua_isnil(L, -1) ? DG_BLEND_ALPHA : blend_of(L, lua_gettop(L));
    lua_pop(L, 1);
    p->tintamt = (int)fnum(L, t, "tintamt", 0);
    lua_getfield(L, t, "tint");
    if (!lua_isnil(L, -1)) { p->tint = dg_lua_color(L, lua_gettop(L)); if (!p->tintamt) p->tintamt = 256; }
    lua_pop(L, 1);
    float flash = fnum(L, t, "flash", 0);  // 0..255: zu Weiß aufhellen (Treffer)
    if (flash > 0) { p->tint = 0xffffff; p->tintamt = (int)(flash + 1); }
}

// road.sprite(name, z, x [, y, size] [, {y=, size=, scale=, sx=, sy=, flip=, alpha=, blend=, tint=, tintamt=,
//             flash=0..255, bright=, noclip=, bias=}])  – bis zum nächsten road.render.
// x in Straßenbreiten (−1..1 = Straße), y und size in Welteinheiten (Fußpunkt unten Mitte).
static int l_sprite(lua_State *L) {
    if (n_spr >= MAX_SPR) return 0;
    const dg_image *img = dg_lua_image(L, luaL_checkstring(L, 1));
    if (!img || !img->px) return 0;
    rspr *p = &SPR[n_spr];
    memset(p, 0, sizeof *p);
    p->img = img;
    p->z = (float)luaL_checknumber(L, 2);
    p->x = (float)luaL_checknumber(L, 3);
    p->size = (float)(img->h / img_k(img)) * 10;  // logische Bildhöhe (@2x-Bilder)
    p->sx = p->sy = 1;
    p->alpha = 255;
    p->blend = DG_BLEND_ALPHA;
    int t = 4;
    if (lua_isnumber(L, 4)) { p->y = (float)lua_tonumber(L, 4); t = 5; }
    if (lua_isnumber(L, 5)) { p->size = (float)lua_tonumber(L, 5); t = 6; }
    if (lua_istable(L, t)) read_sprite_opts(L, t, p);
    n_spr++;
    return 0;
}

// road.draw(name, x, y [, {scale=1, sx=, sy=, flip=, alpha=, blend=, tint=, flash=, center=true}])
// Bildschirm-Sprite mit beliebiger (Komma-)Skalierung; center=true: (x, y) ist der Fußpunkt unten Mitte.
static int l_draw(lua_State *L) {
    const dg_image *img = dg_lua_image(L, luaL_checkstring(L, 1));
    if (!img || !img->px) return 0;
    rspr p;
    memset(&p, 0, sizeof p);
    p.sx = p.sy = 1; p.alpha = 255; p.blend = DG_BLEND_ALPHA;
    float x = (float)luaL_checknumber(L, 2) * dg_k, y = (float)luaL_checknumber(L, 3) * dg_k;  // logisch -> Bildpixel
    bool center = false;
    if (lua_istable(L, 4)) { read_sprite_opts(L, 4, &p); center = fbool(L, 4, "center", false); }
    float f = (float)dg_k / img_k(img);  // Bildpixel des Bildes -> Bildschirmpixel
    float w = img->w * p.sx * f, h = img->h * p.sy * f;
    if (center) { x -= w * 0.5f; y -= h; }
    blit_scaled(img, x, y, w, h, DG_H, p.flip, p.alpha, p.blend, 0, p.tint, p.tintamt);
    return 0;
}

// road.project(z, x [, y]) -> bildschirm_x, bildschirm_y, pixel_pro_welteinheit, clip_y (nil = nicht sichtbar)
// Bildschirmwerte logisch (HD-Modus: Bildpixel / dg_k)
static int l_project(lua_State *L) {
    float z = (float)luaL_checknumber(L, 1), x = (float)luaL_checknumber(L, 2), yy = (float)luaL_optnumber(L, 3, 0);
    float d, xr, yr;
    int clip;
    if (!locate(z, &d, &xr, &yr, &clip)) { lua_pushnil(L); return 1; }
    float k = C.focal / d, ik = 1.0f / dg_k;
    lua_pushnumber(L, (DG_W * 0.5f + C.dir * (xr + x * CFG.width - C.xw) * k) * ik);
    lua_pushnumber(L, (C.hz - (yr + yy - C.y) * k) * ik);
    lua_pushnumber(L, k * ik);
    push_px(L, clip);
    return 4;
}

// Bildzeile -> Lua (logisch): ganzzahlig wie bisher, im HD-Modus als Zahl
static void push_px(lua_State *L, int v) {
    if (dg_k == 1) lua_pushinteger(L, v);
    else lua_pushnumber(L, (lua_Number)v / dg_k);
}

static const dg_image *opt_image(lua_State *L, int t, const char *k) {
    const dg_image *img = NULL;
    if (lua_getfield(L, t, k) == LUA_TSTRING) img = dg_lua_image(L, lua_tostring(L, -1));
    lua_pop(L, 1);
    return img && img->px ? img : NULL;
}

// road.render{z=, x=0, h=1000 | y=, dir=1, fov=100, horizon=120, fog=farbe, fogstart=0.6, fogmax=1,
//             sky="bild" | {oben, unten}, skyk=0.15, skyy=0, layers={{"bild", k, y [, dunst 0..255]}, ...}}
// -> Renderzeit in ms, oberste Straßenzeile
static int l_render(lua_State *L) {
    luaL_checktype(L, 1, LUA_TTABLE);
    rcam cam;
    cam.z = fnum(L, 1, "z", 0);
    cam.x = fnum(L, 1, "x", 0);
    cam.h = fnum(L, 1, "h", 1000);
    lua_getfield(L, 1, "y");
    cam.has_y = lua_isnumber(L, -1);
    cam.y = cam.has_y ? (float)lua_tonumber(L, -1) : 0;
    lua_pop(L, 1);
    cam.dir = fnum(L, 1, "dir", 1) < 0 ? -1 : 1;
    cam.fov = fnum(L, 1, "fov", 100);
    lua_getfield(L, 1, "horizon");  // logisch -> Bildpixel
    cam.hz = lua_isnumber(L, -1) ? (float)lua_tonumber(L, -1) * dg_k : DG_H * 0.5f;
    lua_pop(L, 1);
    C.fog = fcolor(L, 1, "fog", 0xf9ccb5, NULL);
    C.fogstart = clampf(fnum(L, 1, "fogstart", 0.6f), 0, 0.999f);
    C.fogmax = clampf(fnum(L, 1, "fogmax", 1), 0, 1);
    // Himmel
    BG.sky = NULL;
    BG.sky_top = 0x8fd8ff; BG.sky_bot = C.fog;
    if (lua_getfield(L, 1, "sky") == LUA_TTABLE) {
        lua_rawgeti(L, -1, 1); BG.sky_top = dg_lua_color(L, lua_gettop(L)); lua_pop(L, 1);
        lua_rawgeti(L, -1, 2); if (!lua_isnil(L, -1)) BG.sky_bot = dg_lua_color(L, lua_gettop(L)); lua_pop(L, 1);
    } else if (lua_type(L, -1) == LUA_TNUMBER) {
        BG.sky_top = BG.sky_bot = dg_lua_color(L, lua_gettop(L));
    }
    lua_pop(L, 1);
    BG.sky = opt_image(L, 1, "sky");
    BG.sky_k = fnum(L, 1, "skyk", 0.15f);
    BG.sky_y = fnum(L, 1, "skyy", 0) * dg_k;
    BG.nlay = 0;
    if (lua_getfield(L, 1, "layers") == LUA_TTABLE) {
        int n = (int)lua_rawlen(L, -1);
        for (int i = 1; i <= n && BG.nlay < MAX_LAYER; i++) {
            if (lua_rawgeti(L, -1, i) == LUA_TTABLE) {
                int t = lua_gettop(L);
                lua_rawgeti(L, t, 1);
                const dg_image *img = lua_type(L, -1) == LUA_TSTRING ? dg_lua_image(L, lua_tostring(L, -1)) : NULL;
                lua_pop(L, 1);
                lua_rawgeti(L, t, 2); float k = (float)luaL_optnumber(L, -1, 0.5); lua_pop(L, 1);
                lua_rawgeti(L, t, 3); float y = (float)luaL_optnumber(L, -1, 0) * dg_k; lua_pop(L, 1);
                lua_rawgeti(L, t, 4); int hz = (int)luaL_optinteger(L, -1, 0); lua_pop(L, 1);
                if (img && img->px) BG.lay[BG.nlay++] = (rlayer){img, k, y, clampi(hz, 0, 256), NULL};
            }
            lua_pop(L, 1);
        }
    }
    lua_pop(L, 1);
    // Kulissen-Caches seriell vorbereiten (die Zeilen laufen evtl. auf zwei Kernen)
    BG.skyc = BG.sky ? lc_get(BG.sky, 0, 0) : NULL;
    for (int l = 0; l < BG.nlay; l++) BG.lay[l].c = lc_get(BG.lay[l].img, BG.lay[l].haze, C.fog);
    double ms = road_render(&cam);
    lua_pushnumber(L, ms);
    push_px(L, C.top);
    return 2;
}

// road.bg([x]) -> Kulissen-Versatz (Pixel); mit Argument setzen
static int l_bg(lua_State *L) {
    if (lua_isnumber(L, 1)) C.bgx = (float)lua_tonumber(L, 1);
    lua_pushnumber(L, C.bgx);
    return 1;
}

// road.stats() -> ms Segmente, ms Zeilen, ms Sprites, Sprites (angefragt), Sprites (sichtbar), oberste Straßenzeile
static int l_stats(lua_State *L) {
    lua_pushnumber(L, ST.setup); lua_pushnumber(L, ST.rows); lua_pushnumber(L, ST.spr);
    lua_pushinteger(L, ST.nspr); lua_pushinteger(L, ST.ndrawn); push_px(L, ST.top);
    return 6;
}

// road.pick(sx, sy) -> z, x, segment (Straße unter dem Bildpunkt, Kamera des letzten road.render: z = Weg entlang der
// Strecke, x = seitlich wie road.project, ±1 = Straßenrand, segment = Index) | nil (Himmel, Kulisse, hinter einer Kuppe).
// Für den Pfad-Editor (docs/editor/EDITOR-3D.md); liest die Zeilentabelle, die das Bild gezeichnet hat.
static int l_pick(lua_State *L) {
    float sx = (float)luaL_checknumber(L, 1) * dg_k, sy = (float)luaL_checknumber(L, 2) * dg_k;  // logisch -> Bildpixel
    int y = (int)floorf(sy);
    if (!C.valid || !(sx >= 0 && sx < DG_W) || y < 0 || y >= DG_H || ROW[y].seg < 0 || !(ROW[y].hw > 0)) { lua_pushnil(L); return 1; }
    const rowinfo *ri = &ROW[y];
    lua_pushnumber(L, ri->zw);
    lua_pushnumber(L, C.dir * (sx - ri->cx) / ri->hw);
    lua_pushinteger(L, (lua_Integer)C.ds[ri->seg].idx);
    return 3;
}

static const luaL_Reg api[] = {
    {"config", l_config}, {"style", l_style}, {"reset", l_clear}, {"push", l_push}, {"at", l_at},
    {"range", l_range},   {"trim", l_trim},   {"decor", l_decor}, {"sprite", l_sprite}, {"draw", l_draw},
    {"project", l_project}, {"render", l_render}, {"bg", l_bg}, {"stats", l_stats}, {"pick", l_pick}, {NULL, NULL},
};

void road_lua_open(lua_State *L) {
    luaL_newlib(L, api);
    lua_setglobal(L, "road");
}

void road_reset(void) {
    for (int i = 0; i < MAX_LCACHE; i++) lc_free(&LC[i]);
    lc_next = 0;
    spr_mips_free();
    for (int i = 0; i < MAX_STYLE; i++) { tex_free(&STY[i].road); tex_free(&STY[i].side); STY[i].used = false; }
    seg_first = seg_end = 0;
    n_spr = 0;
    memset(&C, 0, sizeof C);
    memset(&BG, 0, sizeof BG);
    CFG.seglen = 200; CFG.width = 1000; CFG.lanes = 3; CFG.rumble = 3; CFG.draw = 150; CFG.near = 10; CFG.par = 2; CFG.bgk = 0.6f;
    memset(&PAR, 0, sizeof PAR);
}
