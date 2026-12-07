// dgcore – g3d: ein Polygon-Rasterer und ein Modell-Register für alle Renderer (siehe dg_g3d.h, docs/ARCHITEKTUR.md §2.9).
//
// Ablauf:
//   * Register: g3d.mesh / vox.mesh legen Modelle an (Punkte, Flächen mit 3–4 Ecken, Farbe, Flags, optional Texturseite + UV).
//     g3d.texture legt Pixelkunst-Texturseiten an (Zweierpotenzen, Mip-Stufen mit Palettenfarben statt Mischfarben).
//   * Anmelden: g3d.draw(modell, a, b, c, {…}) stellt eine Zeichnung in die Warteschlange (wie ein Billboard).
//   * Zeichnen: der nächste Welt-Renderer meldet seine Kamera (g3d_begin) und zeichnet die Modelle nach Tiefe zwischen seine
//     Billboards (ray, m7, road) bzw. übernimmt sie in seine Modell-Liste (vox: g3d_take, zwei Kerne, Z-Puffer, Wasser).
//     2D-Spiele zeichnen sofort: g3d.draw2d (Bildschirmraum, Kamera g3d.camera2d mit Zoom).
//   * Pro Modell: Punkte in den Kameraraum, Flächen gegen die Blickrichtung verworfen (Rückseiten), an der nahen Ebene
//     geschnitten, Licht pro Fläche (vox-Lichtmodell: Sonne, Himmel/Boden, Rand, Glanz, Punktlichter; g3d-Look: in Stufen),
//     Dreiecke mit 16-Bit-Z-Test. Texturen: nächster Texel, perspektivisch korrigiert alle 8 Pixel (Qualität 0: affin wie die
//     PS1), Mip-Stufe pro Fläche nach Texel je Bildpixel. Danach 1-Pixel-Tintenumriss um die Silhouette (Kennungspuffer).
//   * Tiefe gegen die Welt: g3d-eigener Z-Puffer, pro Bild nur im Rechteck der Modelle aus der Welttiefe vorbelegt –
//     ray: Wandabstand je Spalte (+ halb offene Türen), m7: Bodenebene je Zeile, road: Zeilen ab dem Kuppen-Clip des
//     Segments sind verdeckt, vox: dessen Z-Puffer direkt. Gegen Billboards: Maleralgorithmus (Mittelpunkt-Tiefe).
//   * Budget: höchstens G3D-Dreiecke je Bild (Qualität 2/1/0: 6000/3000/1200); die fernsten Modelle fallen zuerst weg.
// Der Pfad ohne Texturen im alten Look (vox.model) rechnet bytegleich wie der frühere Rasterer in dg_vox.c.
#include "dg_g3d.h"
#include "dg_g2d.h"
#include "dg_mods.h"
#include "../third_party/lua-5.4.9/src/lauxlib.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

static inline int clampi(int v, int lo, int hi) { return v < lo ? lo : v > hi ? hi : v; }

// out = c·(256-f)/256 + fog·f/256
static inline uint32_t fogmix(uint32_t c, int f, uint32_t fog) {
    uint32_t k = (uint32_t)(256 - f), g = (uint32_t)f;
    return ((((c & 0xFF00FFu) * k + (fog & 0xFF00FFu) * g) >> 8) & 0xFF00FFu) |
           ((((c & 0x00FF00u) * k + (fog & 0x00FF00u) * g) >> 8) & 0x00FF00u);
}
static inline uint32_t mul_rgb(uint32_t c, uint32_t m) {  // kanalweise c·m/256 (m = 0x00RRGGBB, 255 ≈ 1)
    uint32_t r = (c >> 16 & 255) * ((m >> 16 & 255) + 1) >> 8, g = (c >> 8 & 255) * ((m >> 8 & 255) + 1) >> 8;
    uint32_t b = (c & 255) * ((m & 255) + 1) >> 8;
    return r << 16 | g << 8 | b;
}
// Farbe c um die Summe der Lichtanteile kr, kg, kb (Lichtfarbe·Stärke·Abfall, 0..255·512) aufhellen
static inline uint32_t light_apply(uint32_t c, int kr, int kg, int kb) {
    int r = (int)(c >> 16 & 255), g = (int)(c >> 8 & 255), b = (int)(c & 255);
    r += ((r * (kr >> 8) >> 8) + (kr >> 10)) * (288 - r) >> 8;
    g += ((g * (kg >> 8) >> 8) + (kg >> 10)) * (288 - g) >> 8;
    b += ((b * (kb >> 8) >> 8) + (kb >> 10)) * (288 - b) >> 8;
    return (c & 0xFF000000u) | (uint32_t)(r > 255 ? 255 : r) << 16 | (uint32_t)(g > 255 ? 255 : g) << 8 | (uint32_t)(b > 255 ? 255 : b);
}

// --- Register: Modelle -----------------------------------------------------------------------------------------------
static g3d_mesh MESH[G3D_MAX_MESH];
static unsigned SERIAL = 1;   // zählt jede Änderung an Modellen/Texturseiten (GPU-Zwischenspeicher dg_t3d.c)
unsigned g3d_serial(void) { return SERIAL; }

static void mesh_free(g3d_mesh *m) {
    free(m->v); free(m->idx); free(m->col); free(m->flags); free(m->n); free(m->tex); free(m->uv); free(m->uva);
    memset(m, 0, sizeof *m);
}

bool g3d_mesh_set(int id, const float *xyz, int nv, const int *idx, const uint32_t *col, const uint8_t *flags, int nf,
                  const uint8_t *tex, const float *uv) {
    if (id < 0 || id >= G3D_MAX_MESH || nv <= 0 || nv > G3D_MAX_VERT || nf <= 0 || nf > G3D_MAX_FACE) return false;
    g3d_mesh *m = &MESH[id];
    mesh_free(m);
    SERIAL++;
    m->v = malloc(sizeof(float) * 3 * nv); m->idx = malloc(sizeof(int) * 4 * nf);
    m->col = malloc(sizeof(uint32_t) * nf); m->flags = malloc((size_t)nf); m->n = malloc(sizeof(float) * 3 * nf);
    if (!m->v || !m->idx || !m->col || !m->flags || !m->n) { mesh_free(m); return false; }
    bool any_tex = false;
    if (tex && uv)
        for (int f = 0; f < nf; f++) any_tex |= tex[f] > 0 && tex[f] < G3D_MAX_TEX;
    if (any_tex) {
        m->tex = malloc((size_t)nf); m->uv = malloc(sizeof(float) * 8 * nf); m->uva = malloc(sizeof(float) * nf);
        if (!m->tex || !m->uv || !m->uva) { mesh_free(m); return false; }
        memcpy(m->uv, uv, sizeof(float) * 8 * nf);
        for (int f = 0; f < nf; f++) m->tex[f] = tex[f] < G3D_MAX_TEX ? tex[f] : 0;
    }
    memcpy(m->v, xyz, sizeof(float) * 3 * nv);
    memcpy(m->col, col, sizeof(uint32_t) * nf);
    memcpy(m->flags, flags, (size_t)nf);
    m->nv = nv; m->nf = nf;
    float cx = 0, cy = 0, cz = 0;
    for (int i = 0; i < nv; i++) { cx += xyz[3 * i]; cy += xyz[3 * i + 1]; cz += xyz[3 * i + 2]; }
    cx /= nv; cy /= nv; cz /= nv;
    float r2 = 0;
    for (int i = 0; i < nv; i++) {
        float d = xyz[3 * i] * xyz[3 * i] + xyz[3 * i + 1] * xyz[3 * i + 1] + xyz[3 * i + 2] * xyz[3 * i + 2];
        if (d > r2) r2 = d;
    }
    m->radius = sqrtf(r2);
    for (int f = 0; f < nf; f++) {
        int k = idx[4 * f + 3] >= 0 ? 4 : 3;
        for (int j = 0; j < 4; j++) {
            int v = j < k ? idx[4 * f + j] : -1;
            if (j < k && (v < 0 || v >= nv)) { mesh_free(m); return false; }
            m->idx[4 * f + j] = v;
        }
        // Normale nach Newell (auch für Vierecke robust), dann nach außen ausrichten
        float nx = 0, ny = 0, nz = 0, fx = 0, fy = 0, fz = 0;
        for (int j = 0; j < k; j++) {
            const float *a = &xyz[3 * m->idx[4 * f + j]], *b = &xyz[3 * m->idx[4 * f + (j + 1) % k]];
            nx += (a[1] - b[1]) * (a[2] + b[2]);
            ny += (a[2] - b[2]) * (a[0] + b[0]);
            nz += (a[0] - b[0]) * (a[1] + b[1]);
            fx += a[0]; fy += a[1]; fz += a[2];
        }
        fx /= k; fy /= k; fz /= k;
        float len = sqrtf(nx * nx + ny * ny + nz * nz);
        if (len < 1e-9f) { nx = 0; ny = 0; nz = 1; len = 1; }
        nx /= len; ny /= len; nz /= len;
        if (nx * (fx - cx) + ny * (fy - cy) + nz * (fz - cz) < 0) { nx = -nx; ny = -ny; nz = -nz; }
        m->n[3 * f] = nx; m->n[3 * f + 1] = ny; m->n[3 * f + 2] = nz;
        if (m->uva) {   // UV-Fläche (Schnürsenkel), für die Mip-Wahl
            const float *t = &m->uv[8 * f];
            float a = 0;
            for (int j = 0; j < k; j++) { int q = (j + 1) % k; a += t[2 * j] * t[2 * q + 1] - t[2 * q] * t[2 * j + 1]; }
            m->uva[f] = fabsf(a) * 0.5f;
        }
    }
    return true;
}

const g3d_mesh *g3d_mesh_get(int id) { return id >= 0 && id < G3D_MAX_MESH && MESH[id].nv ? &MESH[id] : NULL; }
float g3d_mesh_radius(int id) { return id >= 0 && id < G3D_MAX_MESH ? MESH[id].radius : 0; }

// --- Register: Texturseiten -------------------------------------------------------------------------------------------
#define TEX_LV 10
// lv[l]: (w >> l) × (h >> l), ARGB, zeilenweise. k: Pixeldichte des Bildes (art/<name>@2x.png im HD-Modus) – UV bleiben
// in Texeln der Grunddichte, die Seite ist k-mal so fein (bis 256·k).
typedef struct { int wb, hb, levels, k; uint32_t *lv[TEX_LV]; } gtex;
static gtex TEX[G3D_MAX_TEX];

static void tex_free(gtex *t) {
    for (int l = 0; l < TEX_LV; l++) free(t->lv[l]);
    memset(t, 0, sizeof *t);
}

static int log2_floor(int v) { int b = 0; while ((2 << b) <= v) b++; return b; }

bool g3d_texture_get(int page, int *w, int *h, int *k, int *levels, const uint32_t *const **lv) {
    if (page <= 0 || page >= G3D_MAX_TEX || !TEX[page].levels) return false;
    const gtex *t = &TEX[page];
    *w = 1 << t->wb; *h = 1 << t->hb; *k = t->k; *levels = t->levels; *lv = (const uint32_t *const *)t->lv;
    return true;
}

bool g3d_texture(int page, const dg_image *img) {
    if (page <= 0 || page >= G3D_MAX_TEX) return false;
    gtex *t = &TEX[page];
    tex_free(t);
    SERIAL++;
    if (!img || !img->px || img->w < 1 || img->h < 1) return img == NULL;
    const int k = img_k(img) >= 2 ? 2 : 1, cap = 8 + (k > 1);
    int wb = log2_floor(img->w), hb = log2_floor(img->h);
    if (wb > cap) wb = cap;
    if (hb > cap) hb = cap;
    int w = 1 << wb, h = 1 << hb;
    t->wb = wb; t->hb = hb; t->k = k;
    t->lv[0] = malloc(sizeof(uint32_t) * (size_t)w * h);
    if (!t->lv[0]) return false;
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++) {
            uint32_t c = img->px[y * img->w + x];
            t->lv[0][y * w + x] = (c >> 24) >= 128 ? 0xFF000000u | (c & 0xFFFFFF) : 0;
        }
    t->levels = 1;
    // Mip-Stufen für die Pixelkunst: aus je 2×2 deckenden Texeln die Originalfarbe, die dem Mittel am nächsten liegt
    // (nur Palettenfarben, keine verwaschenen Zwischentöne); weniger als zwei deckende -> durchsichtig
    for (int l = 1; l < TEX_LV && (w > 1 || h > 1); l++) {
        int pw = w, ph = h;
        w = w > 1 ? w / 2 : 1; h = h > 1 ? h / 2 : 1;
        const uint32_t *s = t->lv[l - 1];
        uint32_t *d = malloc(sizeof(uint32_t) * (size_t)w * h);
        if (!d) break;
        for (int y = 0; y < h; y++)
            for (int x = 0; x < w; x++) {
                uint32_t q[4], n = 0;
                int r = 0, g = 0, b = 0;
                for (int j = 0; j < 4; j++) {
                    int sx = 2 * x + (j & 1), sy = 2 * y + (j >> 1);
                    if (sx >= pw) sx = pw - 1;
                    if (sy >= ph) sy = ph - 1;
                    uint32_t c = s[sy * pw + sx];
                    if (!(c >> 24)) continue;
                    q[n++] = c;
                    r += (int)(c >> 16 & 255); g += (int)(c >> 8 & 255); b += (int)(c & 255);
                }
                uint32_t best = 0, bd = 0xFFFFFFFFu;
                for (uint32_t j = 0; j < n; j++) {
                    int dr = (int)(q[j] >> 16 & 255) * (int)n - r, dg = (int)(q[j] >> 8 & 255) * (int)n - g, db = (int)(q[j] & 255) * (int)n - b;
                    uint32_t dd = (uint32_t)(dr * dr * 2 + dg * dg * 4 + db * db);
                    if (dd < bd) { bd = dd; best = q[j]; }
                }
                d[y * w + x] = n < 2 ? 0 : best;
            }
        t->lv[l] = d;
        t->levels = l + 1;
    }
    return true;
}

// --- Zustand ----------------------------------------------------------------------------------------------------------
#define MAX_Q 512
static g3d_inst Q[MAX_Q];
static int nq;
typedef struct { int i; float f, r, u, gu; int clip, tris; } qent;
static qent QE[MAX_Q];
static int nqe, qpos;
static g3d_cam CAM;         // Kamera des letzten g3d_begin (g3d.project, g3d.flush)
static bool cam_ok;
static uint16_t GZ[DG_W * DG_H], GID[DG_W * DG_H];
static uint16_t serial;
static int QUAL = 2, budget_set;    // budget_set > 0: Dreiecksbudget von g3d.budget
static struct { int tris, inst, culled; double ms; int ptris, pinst, pculled; double pms; } ST;   // Zähler (p = letzter Takt)

// Look für g3d (g3d.light): Licht der nicht-vox-Renderer und von draw2d, Umriss, Lichtstufen
static struct {
    float sunx, suny, sunz;
    int ambient, rim, spec, outline, levels;
    int hs[3], hg[3];
    uint32_t ink;
} LOOK = {-0.45f, -0.55f, 0.72f, 195, 70, 110, 256, 8, {256, 256, 256}, {256, 256, 256}, 0x2a1030};

// 2D-Kamera (g3d.camera2d)
static struct { float x, y, zoom, ox, oy, persp; } CAM2 = {0, 0, 1, 0, 0, 1};

void g3d_set_quality(int q) { QUAL = q < 0 ? 0 : q > 2 ? 2 : q; }
int g3d_quality(void) { return QUAL; }
static int tri_budget(void) { return budget_set > 0 ? budget_set : QUAL >= 2 ? 6000 : QUAL == 1 ? 3000 : 1200; }

// Rechteck der zuletzt gezeichneten Pixel (Umriss); nur aus einem Thread benutzt (nicht vox)
static int BX0, BY0, BX1, BY1;

// --- Rasterer -----------------------------------------------------------------------------------------------------------
typedef struct { float x, y, z; } sv;

// Dreieck mit Z-Test, eine Farbe, Tiefe affin interpoliert (der frühere vox-Rasterer, bytegleich)
static void raster_flat(const g3d_target *T, float zk, sv a, sv b, sv c, uint32_t col) {
    sv t;
    if (b.y < a.y) { t = a; a = b; b = t; }
    if (c.y < a.y) { t = a; a = c; c = t; }
    if (c.y < b.y) { t = b; b = c; c = t; }
    if (c.y - a.y < 1e-5f) return;
    int ys = clampi((int)ceilf(a.y - 0.5f), T->y0, T->y1), ye = clampi((int)ceilf(c.y - 0.5f), T->y0, T->y1);
    float iac = 1.0f / (c.y - a.y);
    float iab = b.y - a.y > 1e-5f ? 1.0f / (b.y - a.y) : 0, ibc = c.y - b.y > 1e-5f ? 1.0f / (c.y - b.y) : 0;
    for (int y = ys; y < ye; y++) {
        float py = y + 0.5f;
        float tl = (py - a.y) * iac;
        float xl = a.x + (c.x - a.x) * tl, zl = a.z + (c.z - a.z) * tl, xr, zr;
        if (py < b.y) {
            float tr = (py - a.y) * iab;
            xr = a.x + (b.x - a.x) * tr; zr = a.z + (b.z - a.z) * tr;
        } else {
            float tr = (py - b.y) * ibc;
            xr = b.x + (c.x - b.x) * tr; zr = b.z + (c.z - b.z) * tr;
        }
        if (xl > xr) { float q = xl; xl = xr; xr = q; q = zl; zl = zr; zr = q; }
        int x0 = clampi((int)ceilf(xl - 0.5f), T->x0, T->x1), x1 = clampi((int)ceilf(xr - 0.5f), T->x0, T->x1);
        if (x0 >= x1) continue;
        float dz = xr - xl > 1e-5f ? (zr - zl) / (xr - xl) * zk : 0;
        float z = (zl + (x0 + 0.5f - xl) * (zr - zl) / (xr - xl > 1e-5f ? xr - xl : 1)) * zk;
        uint32_t *d = T->fb + y * T->stride;
        uint16_t *zb = T->zb + y * T->stride;
        for (int x = x0; x < x1; x++, z += dz) {
            int zq = (int)z;
            if (zq < 0) zq = 0;
            if (zq < zb[x]) { zb[x] = (uint16_t)zq; d[x] = col; }
        }
    }
}

// Allgemeiner Rasterer: Textur (nächster Texel, perspektivisch alle 8 Pixel) oder eine Farbe, Deckkraft, Kennung,
// Schatten-Modus (abdunkeln, ohne Z zu schreiben). Ecken: x, y Bild, z = Tiefe f, q = 1/f, s = u·q, t = v·q.
typedef struct { float x, y, z, q, s, t; } gv;
typedef struct {
    const uint32_t *tex;    // Textur der gewählten Stufe (NULL = Farbe flat)
    int wb;
    uint32_t wm, hm;
    float uvk;              // Texel der Stufe 0 -> 16.16 der Stufe
    int kr, kg, kb, ar, ag, ab;   // Texel·k/256 + a
    uint32_t flat;
    int alpha;              // 1..256
    int shadow;             // > 0: abdunkeln um shadow/256 (Schatten am Boden)
    bool affine;
} gface;

static void raster_gen(const g3d_target *T, float zk, const gv *A, const gv *B, const gv *Cv, const gface *F) {
    const gv *a = A, *b = B, *c = Cv, *t;
    if (b->y < a->y) { t = a; a = b; b = t; }
    if (c->y < a->y) { t = a; a = c; c = t; }
    if (c->y < b->y) { t = b; b = c; c = t; }
    if (c->y - a->y < 1e-5f) return;
    const float e1x = b->x - a->x, e1y = b->y - a->y, e2x = c->x - a->x, e2y = c->y - a->y;
    const float det = e1x * e2y - e2x * e1y;
    if (fabsf(det) < 1e-6f) return;
    const float id = 1.0f / det;
#define GRAD(F_, GX, GY) const float GX = ((b->F_ - a->F_) * e2y - (c->F_ - a->F_) * e1y) * id, \
                                     GY = ((c->F_ - a->F_) * e1x - (b->F_ - a->F_) * e2x) * id
    GRAD(q, dqx, dqy);
    GRAD(s, dsx, dsy);
    GRAD(t, dtx, dty);
#undef GRAD
    int ys = clampi((int)ceilf(a->y - 0.5f), T->y0, T->y1), ye = clampi((int)ceilf(c->y - 0.5f), T->y0, T->y1);
    float iac = 1.0f / (c->y - a->y);
    float iab = b->y - a->y > 1e-5f ? 1.0f / (b->y - a->y) : 0, ibc = c->y - b->y > 1e-5f ? 1.0f / (c->y - b->y) : 0;
    const uint32_t *tex = F->tex;
    const int wb = F->wb;
    const uint32_t wm = F->wm, hm = F->hm;
    const int alpha = F->alpha, ia = 256 - alpha;
    const bool blend = alpha < 256, shadow = F->shadow > 0;
    const int chunk = F->affine ? 1 << 20 : 8;
    for (int y = ys; y < ye; y++) {
        float py = y + 0.5f;
        float xl = a->x + (c->x - a->x) * ((py - a->y) * iac), xr;
        if (py < b->y) xr = a->x + (b->x - a->x) * ((py - a->y) * iab);
        else xr = b->x + (c->x - b->x) * ((py - b->y) * ibc);
        if (xl > xr) { float q = xl; xl = xr; xr = q; }
        int x0 = clampi((int)ceilf(xl - 0.5f), T->x0, T->x1), x1 = clampi((int)ceilf(xr - 0.5f), T->x0, T->x1);
        if (x0 >= x1) continue;
        const float px = x0 + 0.5f - a->x, pdy = py - a->y;
        // Perspective depth is 1/q. Interpolating camera distance z across screen-space
        // triangles lets distant faces cut through nearer roof/deck surfaces at close zoom.
        float qz = a->q + dqx * px + dqy * pdy;
        uint32_t *d = T->fb + y * T->stride;
        uint16_t *zb = T->zb + y * T->stride;
        uint16_t *idp = T->id ? T->id + y * T->stride : NULL;
        if (idp) {
            if (x0 < BX0) BX0 = x0;
            if (x1 > BX1) BX1 = x1;
            if (y < BY0) BY0 = y;
            if (y + 1 > BY1) BY1 = y + 1;
        }
        if (!tex) {
            const uint32_t col = F->flat;
            for (int x = x0; x < x1; x++, qz += dqx) {
                if (qz <= 0 || qz * zb[x] <= zk) continue;
                if (shadow) { d[x] = fogmix(d[x], F->shadow, 0x2a1438); continue; }
                int zq = (int)(zk / qz);
                d[x] = blend ? fogmix(col, ia, d[x]) : col;
                zb[x] = (uint16_t)zq;
                if (idp) idp[x] = T->serial;
            }
            continue;
        }
        float q = a->q + dqx * px + dqy * pdy, s = a->s + dsx * px + dsy * pdy, tt = a->t + dtx * px + dty * pdy;
        const float uvk = F->uvk;
        float iq = 1.0f / q;
        int32_t u = (int32_t)(s * iq * uvk), v = (int32_t)(tt * iq * uvk);
        for (int x = x0; x < x1;) {
            int n = x1 - x < chunk ? x1 - x : chunk;
            q += dqx * n; s += dsx * n; tt += dtx * n;
            iq = 1.0f / q;
            const int32_t u1 = (int32_t)(s * iq * uvk), v1 = (int32_t)(tt * iq * uvk);
            const int32_t du = (u1 - u) / n, dv = (v1 - v) / n;
            for (int e = x + n; x < e; x++, qz += dqx, u += du, v += dv) {
                if (qz <= 0 || qz * zb[x] <= zk) continue;
                const uint32_t tx = tex[((uint32_t)(v >> 16) & hm) << wb | ((uint32_t)(u >> 16) & wm)];
                if (!(tx >> 24)) continue;
                int zq = (int)(zk / qz);
                int r = ((int)(tx >> 16 & 255) * F->kr >> 8) + F->ar, g = ((int)(tx >> 8 & 255) * F->kg >> 8) + F->ag,
                    bb = ((int)(tx & 255) * F->kb >> 8) + F->ab;
                uint32_t col = (uint32_t)(r > 255 ? 255 : r) << 16 | (uint32_t)(g > 255 ? 255 : g) << 8 | (uint32_t)(bb > 255 ? 255 : bb);
                d[x] = blend ? fogmix(col, ia, d[x]) : col;
                zb[x] = (uint16_t)zq;
                if (idp) idp[x] = T->serial;
            }
            u = u1; v = v1;
        }
    }
}

// Vieleck gegen die nahe Ebene schneiden (Kamerakoordinaten f, r, u + st − 3 weitere Werte je Ecke)
static int clip_near(float nearz, const float *in, int n, int st, float *out) {
    int m = 0;
    for (int i = 0; i < n; i++) {
        const float *p = in + st * i, *q = in + st * ((i + 1) % n);
        bool pin = p[0] >= nearz, qin = q[0] >= nearz;
        if (pin) { for (int j = 0; j < st; j++) out[st * m + j] = p[j]; m++; }
        if (pin != qin) {
            float t = (nearz - p[0]) / (q[0] - p[0]);
            out[st * m] = nearz;
            for (int j = 1; j < st; j++) out[st * m + j] = p[j] + (q[j] - p[j]) * t;
            m++;
        }
    }
    return m;
}

static inline int fog_of(const g3d_cam *C, float z) {
    float f = (z - C->fogstart) * C->fogk;
    if (f <= 0) return 0;
    if (f >= 1) return (int)C->fogmax256;
    return (int)(f * C->fogmax256);
}
static inline uint32_t fog_at(const g3d_cam *C, float x) {
    if (!C->fogc) return C->fog;
    int i = (int)x;
    return C->fogc[i < 0 ? 0 : i >= C->fogcn ? C->fogcn - 1 : i];
}
static inline sv project(const g3d_cam *C, float f, float r, float u) {
    sv p;
    float k = C->focal / f;
    p.x = C->cx + r * k;
    p.y = C->hz + (p.x - C->cx) * C->roll - u * k;
    p.z = f;
    return p;
}

// Licht einer Fläche (das vox-Modell): Sonne + Halbkugel-Umgebungslicht + Randlicht + Glanz + Tageslicht + Punktlichter.
// n: Weltnormale (zur Kamera gedreht), nc*: im Kameraraum, fsum/rsum/usum: Summe der Ecken (k Ecken).
static uint32_t shade(const g3d_cam *C, uint32_t c, float nx, float ny, float nz, float ncf, float ncr, float ncu,
                      float fsum, float rsum, float usum, int k, float lx, float ly, float lz) {
    float d = nx * lx + ny * ly + nz * lz;
    int sun = (int)((256 - C->ambient) * (d > 0 ? d : 0) * 1.15f);
    int t = (int)((nz * 0.5f + 0.5f) * 256.0f);
    int rim = 0;
    if (C->rim > 0) {
        float pl = sqrtf(fsum * fsum + rsum * rsum + usum * usum);
        float nv = pl > 1e-6f ? -(ncf * fsum + ncr * rsum + ncu * usum) / pl : 1;
        float g = 1.0f - (nv < 0 ? 0 : nv > 1 ? 1 : nv);
        rim = (int)(C->rim * g * g * g);
    }
    int r = (int)(c >> 16 & 255), gg = (int)(c >> 8 & 255), b = (int)(c & 255);
    int kr = (C->ambient * (C->hg[0] + ((C->hs[0] - C->hg[0]) * t >> 8)) >> 8) + sun + rim;
    int kg = (C->ambient * (C->hg[1] + ((C->hs[1] - C->hg[1]) * t >> 8)) >> 8) + sun + rim;
    int kb = (C->ambient * (C->hg[2] + ((C->hs[2] - C->hg[2]) * t >> 8)) >> 8) + sun + rim;
    r = r * kr >> 8; gg = gg * kg >> 8; b = b * kb >> 8;
    if (C->spec > 0) {
        // Glanzlicht (Blinn, pro Fläche): Flächen, die die Sonne zur Kamera spiegeln, blitzen weiß auf
        float pl = sqrtf(fsum * fsum + rsum * rsum + usum * usum);
        if (pl > 1e-6f) {
            float vx = -(fsum * C->ax[0] + rsum * C->ax[1] + usum * C->ax[2]) / pl;
            float vy = -(fsum * C->ay[0] + rsum * C->ay[1] + usum * C->ay[2]) / pl;
            float vz = -(fsum * C->az[0] + rsum * C->az[1] + usum * C->az[2]) / pl;
            float hx = lx + vx, hy = ly + vy, hz_ = lz + vz, hl = sqrtf(hx * hx + hy * hy + hz_ * hz_);
            float nh = hl > 1e-6f ? (nx * hx + ny * hy + nz * hz_) / hl : 0;
            if (nh > 0.75f) {
                float q = nh * nh; q *= q; q *= q; q *= q; q *= q;   // nh^32
                int sp = (int)(C->spec * q);
                r += (255 - (r > 255 ? 255 : r)) * sp >> 8;
                gg += (255 - (gg > 255 ? 255 : gg)) * sp >> 8;
                b += (255 - (b > 255 ? 255 : b)) * sp >> 8;
            }
        }
    }
    c = (uint32_t)(r > 255 ? 255 : r) << 16 | (uint32_t)(gg > 255 ? 255 : gg) << 8 | (uint32_t)(b > 255 ? 255 : b);
    if (C->daylight != 0xFFFFFF) c = mul_rgb(c, C->daylight);
    if (C->nlamps) {
        // Punktlichter pro Fläche (Kameraraum): Abfall nach Abstand der Flächenmitte, abgewandte Seiten ein Viertel
        const float ik = 1.0f / k, mf = fsum * ik, mr = rsum * ik, mu = usum * ik;
        int lr = 0, lg = 0, lb = 0;
        for (int j = 0; j < C->nlamps; j++) {
            const g3d_lamp *p = &C->lamps[j];
            const float df = p->f - mf, dr = p->r - mr, du = p->u - mu, d2 = df * df + dr * dr + du * du;
            const float q = d2 * p->ir2;
            if (q >= 1.0f) continue;
            const float nl = (ncf * df + ncr * dr + ncu * du) / sqrtf(d2 + 1e-6f);
            const int w = (int)((1.0f - q) * (1.0f - q) * (nl > 0 ? 64.0f + 192.0f * nl : 64.0f));
            lr += p->cr * w >> 8; lg += p->cg * w >> 8; lb += p->cb * w >> 8;
        }
        if (lr | lg | lb) c = light_apply(c, lr, lg, lb);
    }
    return c;
}

// Kanalfaktor (1/256) einer Fläche für den g3d-Look: dasselbe Licht auf mittlerem Grau, in Stufen (pixelfreundlich)
static void face_gain(uint32_t lit, int levels, int *kr, int *kg, int *kb) {
    int r = (int)(lit >> 16 & 255) * 2, g = (int)(lit >> 8 & 255) * 2, b = (int)(lit & 255) * 2;
    if (levels > 0) {
        int l = (r * 77 + g * 150 + b * 29) >> 8;
        int step = 256 / levels;
        int ql = (l + step / 2) / step * step;
        if (ql < step / 2) ql = step / 2;
        if (l > 0) { r = r * ql / l; g = g * ql / l; b = b * ql / l; }
        else r = g = b = ql;
    }
    *kr = r; *kg = g; *kb = b;
}

// --- Ein Modell zeichnen -------------------------------------------------------------------------------------------------
void g3d_draw_at(const g3d_cam *C, const g3d_target *T, const g3d_inst *in, float f0, float r0, float u0) {
    if (in->mesh < 0 || in->mesh >= G3D_MAX_MESH) return;
    const g3d_mesh *m = &MESH[in->mesh];
    if (!m->nv) return;
    float s = in->scale;
    const float kx = in->sx > 0 ? in->sx : 1, ky = in->sy > 0 ? in->sy : 1, kz = in->sz > 0 ? in->sz : 1;
    const float kmax = kx > ky ? (kx > kz ? kx : kz) : (ky > kz ? ky : kz);
    float rad = m->radius * s * kmax;
    if (f0 < -rad || f0 - rad > C->far) return;
    if (fabsf(r0) - rad > (f0 + rad) * C->cone * 1.2f + rad) return;  // grob außerhalb des Sichtkegels
    if (f0 - rad > C->near) {   // ganz außerhalb des Zeichenbereichs (Bildhälfte dieses Kerns)?
        const float sx = C->cx + r0 * C->focal / f0, hw = rad * C->focal / (f0 - rad) * (1.0f + fabsf(C->roll)) + 2.0f;
        if (sx + hw < (float)T->x0 || sx - hw > (float)T->x1) return;
    }
    // Modell -> Welt: erst Rollen (um x), dann Neigen (um y), dann Gieren (um z)
    float cr = cosf(in->roll), sr = sinf(in->roll), cp = cosf(in->pitch), sp = sinf(in->pitch);
    float cy = cosf(in->yaw), sy = sinf(in->yaw);
    float R[9];
    {
        float ax[3] = {cp, 0, sp};
        float ay[3] = {-(-sr) * sp, cr, (-sr) * cp};
        float az[3] = {-cr * sp, sr, cr * cp};
        const float *ax_[3] = {ax, ay, az};
        for (int i = 0; i < 3; i++) {
            const float *a = ax_[i];
            R[i] = a[0] * cy - a[1] * sy;
            R[3 + i] = a[0] * sy + a[1] * cy;
            R[6 + i] = a[2];
        }
    }
    // Punkte relativ zum Mittelpunkt (der Renderer hat ihn schon in den Kameraraum gebracht, bei vox einmal gewickelt)
    static _Thread_local float cam[3 * G3D_MAX_VERT];
    for (int i = 0; i < m->nv; i++) {
        const float *p = &m->v[3 * i];
        const float px = p[0] * kx, py = p[1] * ky, pz = p[2] * kz;
        float ox = (R[0] * px + R[1] * py + R[2] * pz) * s;
        float oy = (R[3] * px + R[4] * py + R[5] * pz) * s;
        float oz = (R[6] * px + R[7] * py + R[8] * pz) * s;
        cam[3 * i] = f0 + ox * C->ax[0] + oy * C->ay[0] + oz * C->az[0];
        cam[3 * i + 1] = r0 + ox * C->ax[1] + oy * C->ay[1] + oz * C->az[1];
        cam[3 * i + 2] = u0 + ox * C->ax[2] + oy * C->ay[2] + oz * C->az[2];
    }
    float slen = sqrtf(C->sunx * C->sunx + C->suny * C->suny + C->sunz * C->sunz);
    float lx = C->sunx / slen, ly = C->suny / slen, lz = C->sunz / slen;
    uint32_t fogcol = C->fog;
    if (C->fogc && f0 > C->near) fogcol = fog_at(C, C->cx + r0 * C->focal / f0);  // Nebel in Richtung des Modells
    const bool g3dlook = in->look != 0, legacy_ok = !g3dlook && in->alpha >= 255 && !T->id;
    const int levels = g3dlook ? LOOK.levels : 0;
    const int alpha = in->alpha >= 255 ? 256 : in->alpha <= 0 ? 1 : in->alpha + 1;
    for (int fi = 0; fi < m->nf; fi++) {
        const int *ix = &m->idx[4 * fi];
        int k = ix[3] >= 0 ? 4 : 3;
        const float *n = &m->n[3 * fi];
        float ns[3];
        if (kmax != 1.0f || kx != 1.0f || ky != 1.0f || kz != 1.0f) {   // gestreckt: Normale mit der inversen Streckung
            ns[0] = n[0] / kx; ns[1] = n[1] / ky; ns[2] = n[2] / kz;
            const float il = 1.0f / sqrtf(ns[0] * ns[0] + ns[1] * ns[1] + ns[2] * ns[2] + 1e-12f);
            ns[0] *= il; ns[1] *= il; ns[2] *= il;
            n = ns;
        }
        float nx = R[0] * n[0] + R[1] * n[1] + R[2] * n[2];
        float ny = R[3] * n[0] + R[4] * n[1] + R[5] * n[2];
        float nz = R[6] * n[0] + R[7] * n[1] + R[8] * n[2];
        // Rückseite? Normale (Kameraraum) gegen Blick auf den ersten Punkt
        float ncf = nx * C->ax[0] + ny * C->ay[0] + nz * C->az[0], ncr = nx * C->ax[1] + ny * C->ay[1] + nz * C->az[1];
        float ncu = nx * C->ax[2] + ny * C->ay[2] + nz * C->az[2];
        const float *p0 = &cam[3 * ix[0]];
        float vis = ncf * p0[0] + ncr * p0[1] + ncu * p0[2];
        bool two = m->flags[fi] & G3D_FACE_TWOSIDED;
        if (vis >= 0) {
            if (!two) continue;
            nx = -nx; ny = -ny; nz = -nz; ncf = -ncf; ncr = -ncr; ncu = -ncu;
        }
        const int page = m->tex ? m->tex[fi] : 0;
        const gtex *tx = page ? &TEX[page] : NULL;
        if (tx && !tx->levels) tx = NULL;
        float fsum = 0, rsum = 0, usum = 0;
        bool bright = in->bright || (m->flags[fi] & G3D_FACE_BRIGHT);
        if (!tx && legacy_ok) {
            // alter Look (vox.model ohne Texturen): stufenloses Licht, bytegleich mit dem früheren vox-Rasterer
            float poly[12], clip[24];
            for (int j = 0; j < k; j++) {
                const float *p = &cam[3 * ix[j]];
                poly[3 * j] = p[0]; poly[3 * j + 1] = p[1]; poly[3 * j + 2] = p[2];
                fsum += p[0]; rsum += p[1]; usum += p[2];
            }
            int cn = clip_near(C->near, poly, k, 3, clip);
            if (cn < 3) continue;
            uint32_t c = m->col[fi];
            if (!bright) c = shade(C, c, nx, ny, nz, ncf, ncr, ncu, fsum, rsum, usum, k, lx, ly, lz);
            if (in->tintamt > 0) c = fogmix(c, clampi(in->tintamt, 0, 256), in->tint);
            if (!bright) c = fogmix(c, fog_of(C, fsum / k), fogcol);
            sv p[8];
            for (int j = 0; j < cn; j++) p[j] = project(C, clip[3 * j], clip[3 * j + 1], clip[3 * j + 2]);
            for (int j = 1; j + 1 < cn; j++) raster_flat(T, C->zk, p[0], p[j], p[j + 1], c);
            continue;
        }
        // g3d-Look / Textur / durchscheinend: Licht als Kanalfaktor auf Texel bzw. Flächenfarbe
        float poly[20], clip[40];
        const float *uv = tx ? &m->uv[8 * fi] : NULL;
        for (int j = 0; j < k; j++) {
            const float *p = &cam[3 * ix[j]];
            poly[5 * j] = p[0]; poly[5 * j + 1] = p[1]; poly[5 * j + 2] = p[2];
            poly[5 * j + 3] = uv ? uv[2 * j] : 0; poly[5 * j + 4] = uv ? uv[2 * j + 1] : 0;
            fsum += p[0]; rsum += p[1]; usum += p[2];
        }
        int cn = clip_near(C->near, poly, k, 5, clip);
        if (cn < 3) continue;
        int kr = 256, kg = 256, kb = 256, fog = 0;
        if (!bright) {
            uint32_t lit = shade(C, 0x808080, nx, ny, nz, ncf, ncr, ncu, fsum, rsum, usum, k, lx, ly, lz);
            face_gain(lit, levels, &kr, &kg, &kb);
            fog = fog_of(C, fsum / k);
        }
        const uint32_t fc = m->col[fi];
        if (tx && fc != 0xFFFFFF) {   // Flächenfarbe tönt die Textur (eine Textur, mehrere Farben)
            kr = kr * (int)((fc >> 16 & 255) + 1) >> 8; kg = kg * (int)((fc >> 8 & 255) + 1) >> 8; kb = kb * (int)((fc & 255) + 1) >> 8;
        }
        int ar = 0, ag = 0, ab = 0;
        const int ta = in->tintamt > 0 ? clampi(in->tintamt, 0, 256) : 0;
        if (ta) {
            kr = kr * (256 - ta) >> 8; kg = kg * (256 - ta) >> 8; kb = kb * (256 - ta) >> 8;
            ar = (int)(in->tint >> 16 & 255) * ta >> 8; ag = (int)(in->tint >> 8 & 255) * ta >> 8; ab = (int)(in->tint & 255) * ta >> 8;
        }
        if (fog) {
            const int kf = 256 - fog;
            kr = kr * kf >> 8; kg = kg * kf >> 8; kb = kb * kf >> 8;
            ar = (ar * kf >> 8) + ((int)(fogcol >> 16 & 255) * fog >> 8);
            ag = (ag * kf >> 8) + ((int)(fogcol >> 8 & 255) * fog >> 8);
            ab = (ab * kf >> 8) + ((int)(fogcol & 255) * fog >> 8);
        }
        gface F;
        memset(&F, 0, sizeof F);
        F.alpha = alpha;
        F.affine = QUAL == 0;
        F.kr = kr; F.kg = kg; F.kb = kb; F.ar = ar; F.ag = ag; F.ab = ab;
        gv p[8];
        for (int j = 0; j < cn; j++) {
            const float *q = &clip[5 * j];
            sv pp = project(C, q[0], q[1], q[2]);
            const float iq = 1.0f / q[0];
            p[j] = (gv){pp.x, pp.y, pp.z, iq, q[3] * iq, q[4] * iq};
        }
        if (tx) {
            // Mip-Stufe nach Texeln je Bildpixel (Fläche); geschnittene Flächen (ganz nah) immer Stufe 0
            int l = 0;
            if (cn == k) {
                float area = 0;
                for (int j = 0; j < cn; j++) { int q = (j + 1) % cn; area += p[j].x * p[q].y - p[q].x * p[j].y; }
                area = fabsf(area) * 0.5f;
                float ratio = m->uva[fi] * (float)(tx->k * tx->k) / (area > 0.25f ? area : 0.25f);   // Texel der Seite je Bildpixel
                while (ratio > 1.4f && l < tx->levels - 1) { ratio *= 0.25f; l++; }
            }
            int wb = tx->wb - l, hb = tx->hb - l;
            if (wb < 0) wb = 0;
            if (hb < 0) hb = 0;
            F.tex = tx->lv[l]; F.wb = wb; F.wm = (1u << wb) - 1; F.hm = (1u << hb) - 1;
            F.uvk = 65536.0f * (float)tx->k / (float)(1 << l);
        } else {
            int r = (int)(fc >> 16 & 255), g = (int)(fc >> 8 & 255), b = (int)(fc & 255);
            r = (r * kr >> 8) + ar; g = (g * kg >> 8) + ag; b = (b * kb >> 8) + ab;
            F.flat = (uint32_t)(r > 255 ? 255 : r) << 16 | (uint32_t)(g > 255 ? 255 : g) << 8 | (uint32_t)(b > 255 ? 255 : b);
        }
        for (int j = 1; j + 1 < cn; j++) raster_gen(T, C->zk, &p[0], &p[j], &p[j + 1], &F);
        ST.tris += cn - 2;
    }
}

// Schatten am Boden: Scheibe (12 Ecken) in der Bodenebene unter dem Modell, abgedunkelt, mit Z-Test gegen die Welt
static void draw_blob(const g3d_cam *C, const g3d_target *T, float f0, float r0, float gu, float R, int amt) {
    float poly[36], clip[72];
    for (int i = 0; i < 12; i++) {
        float a = i * (6.2831853f / 12), ca = cosf(a) * R, sa = sinf(a) * R;
        poly[3 * i] = f0 + ca * C->ax[0] + sa * C->ay[0];
        poly[3 * i + 1] = r0 + ca * C->ax[1] + sa * C->ay[1];
        poly[3 * i + 2] = gu + ca * C->ax[2] + sa * C->ay[2];
    }
    int cn = clip_near(C->near, poly, 12, 3, clip);
    if (cn < 3) return;
    gface F;
    memset(&F, 0, sizeof F);
    F.alpha = 256; F.shadow = amt;
    gv p[24];
    for (int j = 0; j < cn; j++) {
        sv pp = project(C, clip[3 * j], clip[3 * j + 1], clip[3 * j + 2]);
        p[j] = (gv){pp.x, pp.y, pp.z * 0.98f, 0, 0, 0};   // etwas vor dem Boden (kein Flimmern gegen die Bodentiefe)
    }
    for (int j = 1; j + 1 < cn; j++) raster_gen(T, C->zk, &p[0], &p[j], &p[j + 1], &F);
}

// 1-Pixel-Tintenumriss um alles, was die Zeichnung `serial` gerade belegt hat (Silhouette wie bei Pixelkunst-Sprites).
// HD (dg_k > 1): ein Lua-Pixel breit (Raute mit Radius dg_k), so dick wie die Umrisse der Sprites daneben.
static void outline_pass_r(const g3d_target *T, uint32_t ink, int x0, int y0, int x1, int y1, int r) {
    x0 = clampi(x0 - r, T->x0, T->x1); x1 = clampi(x1 + r, T->x0, T->x1);
    y0 = clampi(y0 - r, T->y0, T->y1); y1 = clampi(y1 + r, T->y0, T->y1);
    const uint16_t sr = T->serial;
    const int st = T->stride;
    for (int y = y0; y < y1; y++) {
        uint32_t *d = T->fb + y * st;
        uint16_t *zb = T->zb + y * st;
        const uint16_t *id = T->id + y * st;
        for (int x = x0; x < x1; x++) {
            if (id[x] == sr) continue;
            int zn = 0x10000;
            for (int dy = -r; dy <= r; dy++) {
                if (y + dy < T->y0 || y + dy >= T->y1) continue;
                const int e = r - (dy < 0 ? -dy : dy), o = dy * st;
                for (int dx = -e; dx <= e; dx++) {
                    if (x + dx < T->x0 || x + dx >= T->x1) continue;
                    if (id[o + x + dx] == sr && zb[o + x + dx] < zn) zn = zb[o + x + dx];
                }
            }
            if (zn >= zb[x]) continue;
            d[x] = ink;
            zb[x] = (uint16_t)zn;
        }
    }
}
static void outline_pass(const g3d_target *T, uint32_t ink, int x0, int y0, int x1, int y1) {
    if (dg_k > 1) { outline_pass_r(T, ink, x0, y0, x1, y1, dg_k); return; }
    x0 = clampi(x0 - 1, T->x0, T->x1); x1 = clampi(x1 + 1, T->x0, T->x1);
    y0 = clampi(y0 - 1, T->y0, T->y1); y1 = clampi(y1 + 1, T->y0, T->y1);
    const uint16_t sr = T->serial;
    const int st = T->stride;
    for (int y = y0; y < y1; y++) {
        uint32_t *d = T->fb + y * st;
        uint16_t *zb = T->zb + y * st;
        const uint16_t *id = T->id + y * st;
        for (int x = x0; x < x1; x++) {
            if (id[x] == sr) continue;
            int zn = 0x10000;
            if (x > T->x0 && id[x - 1] == sr && zb[x - 1] < zn) zn = zb[x - 1];
            if (x + 1 < T->x1 && id[x + 1] == sr && zb[x + 1] < zn) zn = zb[x + 1];
            if (y > T->y0 && id[x - st] == sr && zb[x - st] < zn) zn = zb[x - st];
            if (y + 1 < T->y1 && id[x + st] == sr && zb[x + st] < zn) zn = zb[x + st];
            if (zn >= zb[x]) continue;
            d[x] = ink;
            zb[x] = (uint16_t)zn;
        }
    }
}

// --- Warteschlange und Renderer-Anbindung -------------------------------------------------------------------------------
static inline uint16_t next_serial(void) {
    if (++serial == 0) { memset(GID, 0, sizeof GID); serial = 1; }
    return serial;
}

static void look_into(g3d_cam *c) {
    if (c->lit) return;
    c->sunx = LOOK.sunx; c->suny = LOOK.suny; c->sunz = LOOK.sunz;
    c->ambient = LOOK.ambient; c->rim = LOOK.rim; c->spec = LOOK.spec;
    for (int i = 0; i < 3; i++) { c->hs[i] = LOOK.hs[i]; c->hg[i] = LOOK.hg[i]; }
    if (!c->daylight) c->daylight = 0xFFFFFF;
}

static bool place_lin(const g3d_cam *C, float a, float b, float c, float *f, float *r, float *u, float *gu) {
    const float dx = a - C->ox, dy = b - C->oy, dz = c - C->oz, gz = C->ground - C->oz;
    *f = dx * C->ax[0] + dy * C->ay[0] + dz * C->az[0];
    *r = dx * C->ax[1] + dy * C->ay[1] + dz * C->az[1];
    *u = dx * C->ax[2] + dy * C->ay[2] + dz * C->az[2];
    *gu = dx * C->ax[2] + dy * C->ay[2] + gz * C->az[2];
    return true;
}

bool g3d_project_point(float a, float b, float c, float *sx, float *sy, float *scale, float *depth) {
    if (!cam_ok) return false;
    float f, r, u, gu;
    int clip = DG_H;
    if (CAM.place) { if (!CAM.place(a, b, c, &f, &r, &u, &gu, &clip)) return false; }
    else place_lin(&CAM, a, b, c, &f, &r, &u, &gu);
    if (f < 0.01f) return false;
    sv p = project(&CAM, f, r, u);
    *sx = p.x; *sy = p.y; *scale = CAM.focal / f; *depth = f;
    return true;
}

static int cmp_qe_near(const void *a, const void *b) {
    float da = ((const qent *)a)->f, db = ((const qent *)b)->f;
    return da < db ? -1 : da > db ? 1 : ((const qent *)a)->i - ((const qent *)b)->i;
}
static int cmp_qe_far(const void *a, const void *b) {
    float da = ((const qent *)a)->f, db = ((const qent *)b)->f;
    return da < db ? 1 : da > db ? -1 : ((const qent *)a)->i - ((const qent *)b)->i;
}

// Bildrechteck um ein Modell (grob, Radius); false = nicht sichtbar
static bool screen_box(const g3d_cam *C, float f, float r, float u, float rad, int *x0, int *y0, int *x1, int *y1) {
    if (f + rad < C->near) return false;
    if (f - rad <= C->near) { *x0 = 0; *x1 = DG_W; *y0 = C->y0; *y1 = C->y1; return true; }
    const float k = C->focal / (f - rad), sx = C->cx + r * C->focal / f, sy = C->hz + (sx - C->cx) * C->roll - u * C->focal / f;
    const float h = rad * k * (1.0f + fabsf(C->roll)) + 3.0f;
    *x0 = clampi((int)(sx - h), 0, DG_W); *x1 = clampi((int)(sx + h) + 1, 0, DG_W);
    *y0 = clampi((int)(sy - h), C->y0, C->y1); *y1 = clampi((int)(sy + h) + 1, C->y0, C->y1);
    return *x0 < *x1 && *y0 < *y1;
}

// eigenen Z-Puffer im Rechteck aus der Welttiefe des Renderers vorbelegen
static void zfill(const g3d_cam *C, int x0, int y0, int x1, int y1) {
    for (int y = y0; y < y1; y++) {
        uint16_t *z = GZ + y * DG_W;
        uint16_t row = 0xFFFF;
        if (C->kind == G3D_M7) {   // Bodenebene: Zeilen unter dem Horizont haben die Bodentiefe (3 % Luft gegen Flimmern)
            const float dy = y + 0.5f - C->hz;
            if (dy > 0) { float g = C->gh * C->focal / dy * 1.03f * C->zk; row = g < 65535.0f ? (uint16_t)g : 0xFFFF; }
        }
        for (int x = x0; x < x1; x++) {
            uint16_t v = row;
            if (C->zcol) {
                float w = C->zcol[x] * C->zk;
                if (w < (float)v) v = (uint16_t)(w < 0 ? 0 : w);
                if (C->ovd && y < C->ovb[x]) {
                    float o = C->ovd[x] * C->zk;
                    if (o < (float)v) v = (uint16_t)(o < 0 ? 0 : o);
                }
            }
            z[x] = v;
        }
    }
}

bool g3d_begin(const g3d_cam *cin) {
    CAM = *cin;
    look_into(&CAM);
    cam_ok = true;
    nqe = qpos = 0;
    if (!nq) return false;
    double t0 = dg_time_ms();
    const g3d_cam *C = &CAM;
    int bx0 = DG_W, by0 = DG_H, bx1 = 0, by1 = 0;
    for (int i = 0; i < nq; i++) {
        const g3d_inst *in = &Q[i];
        const g3d_mesh *m = g3d_mesh_get(in->mesh);
        if (!m) continue;
        qent e = {i, 0, 0, 0, 0, C->y1, 0};
        if (C->place) { if (!C->place(in->a, in->b, in->c, &e.f, &e.r, &e.u, &e.gu, &e.clip)) continue; }
        else place_lin(C, in->a, in->b, in->c, &e.f, &e.r, &e.u, &e.gu);
        const float kx = in->sx > 0 ? in->sx : 1, ky = in->sy > 0 ? in->sy : 1, kz = in->sz > 0 ? in->sz : 1;
        float rad = m->radius * in->scale * (kx > ky ? (kx > kz ? kx : kz) : (ky > kz ? ky : kz));
        if (e.f + rad < C->near || e.f - rad > C->far) continue;
        // direkt vor der Linse (größer als ein Dreiviertel-Bild): weglassen wie die Billboards der Renderer
        // (freie Kamera g3d.view: große Modelle wie ein Dungeon-Stück dürfen die Kamera umgeben – die nahe Ebene schneidet)
        if (C->kind != G3D_FREE && (e.f < rad * 0.5f || rad * C->focal / e.f > DG_H * 0.75f)) { ST.culled++; continue; }
        float srad = rad;
        if (in->shadow > 0) { float sh = g3d_mesh_radius(in->mesh) * in->scale * in->shadow; if (sh > srad) srad = sh; }
        int x0, y0, x1, y1;
        if (!screen_box(C, e.f, e.r, (e.u + e.gu) * 0.5f, srad + fabsf(e.u - e.gu) * 0.5f, &x0, &y0, &x1, &y1)) { ST.culled++; continue; }
        if (y1 > e.clip) y1 = e.clip;
        if (y0 >= y1) { ST.culled++; continue; }
        e.tris = 0;
        for (int f = 0; f < m->nf; f++) e.tris += m->idx[4 * f + 3] >= 0 ? 2 : 1;
        e.tris = (e.tris + 1) / 2;   // etwa die Hälfte zeigt zur Kamera
        if (x0 < bx0) bx0 = x0;
        if (y0 < by0) by0 = y0;
        if (x1 > bx1) bx1 = x1;
        if (y1 > by1) by1 = y1;
        QE[nqe++] = e;
    }
    // Budget: von nah nach fern zählen, die fernsten fallen weg
    qsort(QE, (size_t)nqe, sizeof QE[0], cmp_qe_near);
    int sum = ST.tris, keep = nqe;
    for (int i = 0; i < nqe; i++) {
        sum += QE[i].tris;
        if (sum > tri_budget()) { keep = i; break; }
    }
    ST.culled += nqe - keep;
    nqe = keep;
    qsort(QE, (size_t)nqe, sizeof QE[0], cmp_qe_far);
    if (nqe && !C->zb) zfill(C, bx0, by0, bx1, by1);
    ST.ms += dg_time_ms() - t0;
    return nqe > 0;
}

static void draw_entry(const qent *e) {
    const g3d_cam *C = &CAM;
    const g3d_inst *in = &Q[e->i];
    g3d_target T = {C->fb, C->zb ? C->zb : GZ, GID, 0, C->stride, 0, DG_W, C->y0, C->y1 < e->clip ? C->y1 : e->clip};
    if (C->kind == G3D_VOX) T.id = NULL;
    if (in->shadow > 0) {
        float R = g3d_mesh_radius(in->mesh) * in->scale * in->shadow;
        float h = e->u - e->gu;
        int amt = (int)(110.0f * (1.0f - h / (R * 6.0f + 1.0f))) * (256 - fog_of(C, e->f)) >> 8;
        if (in->alpha < 255) amt = amt * in->alpha / 255;
        if (amt > 4 && R > 0.05f) draw_blob(C, &T, e->f, e->r, e->gu, R * (0.9f + 0.3f * (h < R * 4 ? (h > 0 ? h : 0) / (R * 4) : 1)), amt);
    }
    bool ol = T.id && (in->outline > 0 || (in->outline < 0 && LOOK.outline > 0));
    if (!ol) T.id = NULL;
    else T.serial = next_serial();
    BX0 = DG_W; BY0 = DG_H; BX1 = BY1 = 0;
    g3d_draw_at(C, &T, in, e->f, e->r, e->u);
    ST.inst++;
    if (ol && BX0 < BX1) {
        uint32_t ink = LOOK.ink;
        int f = fog_of(C, e->f);
        if (f) ink = fogmix(ink, f, C->fog);
        outline_pass(&T, ink, BX0, BY0, BX1, BY1);
    }
}

void g3d_until(float depth) {
    if (qpos >= nqe) return;
    double t0 = dg_time_ms();
    while (qpos < nqe && QE[qpos].f > depth) draw_entry(&QE[qpos++]);
    ST.ms += dg_time_ms() - t0;
}

void g3d_end(void) {
    g3d_until(-1e30f);
    nq = nqe = qpos = 0;
}

int g3d_take(const g3d_inst **list) {
    int n = nq;
    *list = Q;
    nq = 0;
    return n;
}

void g3d_end_tick(void) {
    ST.ptris = ST.tris; ST.pinst = ST.inst; ST.pculled = ST.culled; ST.pms = ST.ms;
    ST.tris = ST.inst = ST.culled = 0; ST.ms = 0;
    nq = 0;
}

void g3d_reset(void) {
    SERIAL++;
    for (int i = 0; i < G3D_MAX_MESH; i++) mesh_free(&MESH[i]);
    for (int i = 0; i < G3D_MAX_TEX; i++) tex_free(&TEX[i]);
    nq = nqe = qpos = 0;
    cam_ok = false;
    budget_set = 0;
    CAM2.x = CAM2.y = CAM2.ox = CAM2.oy = 0; CAM2.zoom = 1; CAM2.persp = 1;
    LOOK.sunx = -0.45f; LOOK.suny = -0.55f; LOOK.sunz = 0.72f;
    LOOK.ambient = 195; LOOK.rim = 70; LOOK.spec = 110; LOOK.outline = 256; LOOK.levels = 8; LOOK.ink = 0x2a1030;
    for (int i = 0; i < 3; i++) LOOK.hs[i] = LOOK.hg[i] = 256;
    memset(&ST, 0, sizeof ST);
}

// --- 2D: sofort im Bildschirmraum ---------------------------------------------------------------------------------------
// Kameraraum = Bildschirm: f in den Bildschirm hinein, r nach rechts, u nach oben. Milde Perspektive (persp 0 = fast
// orthografisch): Mittelpunkt in der Tiefe focal/größe, damit eine Modelleinheit dort `größe` Pixel misst.
static void draw2d(const g3d_inst *in, float sx, float sy, float size) {
    const g3d_mesh *m = g3d_mesh_get(in->mesh);
    if (!m || !(size > 0.001f)) return;
    double t0 = dg_time_ms();
    g3d_cam C;
    memset(&C, 0, sizeof C);
    C.kind = G3D_2D;
    C.focal = (240.0f + 2400.0f * (1.0f - (CAM2.persp < 0 ? 0 : CAM2.persp > 1 ? 1 : CAM2.persp))) * dg_k;   // HD: gleiche Perspektive
    C.cx = sx; C.hz = sy; C.cone = 1e6f;
    C.ax[0] = 1; C.ay[1] = 1; C.az[2] = 1;
    const float f0 = C.focal / size;
    const float kx = in->sx > 0 ? in->sx : 1, ky = in->sy > 0 ? in->sy : 1, kz = in->sz > 0 ? in->sz : 1;
    const float rad = m->radius * in->scale * (kx > ky ? (kx > kz ? kx : kz) : (ky > kz ? ky : kz));
    C.near = f0 * 0.05f; C.far = f0 + rad * 4 + 10;
    C.zk = 60000.0f / C.far;
    C.fogk = 0; C.fogstart = 1e30f; C.fogmax256 = 256; C.daylight = 0xFFFFFF;
    look_into(&C);
    C.fb = dg_fb; C.stride = DG_W; C.y0 = 0; C.y1 = DG_H;
    int x0, y0, x1, y1;
    g2d_layer_touch(0, 0, 0, 0);   // GPU-2D-Ebene: nur das Rechteck unten wird beschrieben (sonst wirkungslos)
    if (!screen_box(&C, f0, 0, 0, rad, &x0, &y0, &x1, &y1)) return;
    bool ol = in->outline > 0 || (in->outline < 0 && LOOK.outline > 0);
    g3d_target T = {dg_fb, GZ, ol ? GID : NULL, ol ? next_serial() : 0, DG_W, 0, DG_W, 0, DG_H};
    // nur das Rechteck darf belegt werden (Umriss: +1 Pixel, HD +dg_k)
    if (dg_k == 1) { T.x0 = x0 > 0 ? x0 - 1 : 0; T.x1 = x1 < DG_W ? x1 + 1 : DG_W; T.y0 = y0 > 0 ? y0 - 1 : 0; T.y1 = y1 < DG_H ? y1 + 1 : DG_H; }
    else { T.x0 = clampi(x0 - dg_k, 0, DG_W); T.x1 = clampi(x1 + dg_k, 0, DG_W); T.y0 = clampi(y0 - dg_k, 0, DG_H); T.y1 = clampi(y1 + dg_k, 0, DG_H); }
    for (int y = T.y0; y < T.y1; y++) for (int x = T.x0; x < T.x1; x++) GZ[y * DG_W + x] = 0xFFFF;
    g2d_layer_touch(T.x0, T.y0, T.x1, T.y1);
    BX0 = DG_W; BY0 = DG_H; BX1 = BY1 = 0;
    g3d_draw_at(&C, &T, in, f0, 0, 0);
    ST.inst++;
    if (ol && BX0 < BX1) outline_pass(&T, LOOK.ink, BX0, BY0, BX1, BY1);
    ST.ms += dg_time_ms() - t0;
}

// --- Lua-API -------------------------------------------------------------------------------------------------------------
static float fnum(lua_State *L, int t, const char *k, float def) {
    lua_getfield(L, t, k);
    float v = lua_isnumber(L, -1) ? (float)lua_tonumber(L, -1) : def;
    lua_pop(L, 1);
    return v == v && v < 1e7f && v > -1e7f ? v : def;
}
static bool fbool(lua_State *L, int t, const char *k, bool def) {
    lua_getfield(L, t, k);
    bool v = lua_isnil(L, -1) ? def : lua_toboolean(L, -1);
    lua_pop(L, 1);
    return v;
}
static uint32_t fcolor(lua_State *L, int t, const char *k, uint32_t def) {
    lua_getfield(L, t, k);
    uint32_t c = lua_isnil(L, -1) ? def : dg_lua_color(L, lua_gettop(L));
    lua_pop(L, 1);
    return c & 0xFFFFFF;
}
static float argf(lua_State *L, int i) {
    float v = (float)luaL_checknumber(L, i);
    return v == v && v < 1e7f && v > -1e7f ? v : 0;
}

// Modell lesen (g3d.mesh und vox.mesh): (id, {x,y,z, ...}, {{1,2,3[,4], c=farbe, bright=, two=, tex=seite, uv={…}}, ...}
// [, {tex=seite}]). uv in Texeln der Seite: 2 Werte je Ecke, oder bei Vierecken {x, y, w, h} (Rechteck: Ecke 1 oben links,
// 2 oben rechts, 3 unten rechts, 4 unten links). tex ohne uv auf einem Viereck: die ganze Seite.
int g3d_lua_mesh(lua_State *L, const char *who) {
    int id = (int)luaL_checkinteger(L, 1);
    luaL_checktype(L, 2, LUA_TTABLE);
    luaL_checktype(L, 3, LUA_TTABLE);
    int nv = (int)lua_rawlen(L, 2) / 3, nf = (int)lua_rawlen(L, 3);
    if (nv <= 0 || nv > G3D_MAX_VERT || nf <= 0 || nf > G3D_MAX_FACE) return luaL_error(L, "%s: ungültige Größe", who);
    int deftex = lua_istable(L, 4) ? (int)fnum(L, 4, "tex", 0) : 0;
    float *v = malloc(sizeof(float) * 3 * nv);
    int *idx = malloc(sizeof(int) * 4 * nf);
    uint32_t *col = malloc(sizeof(uint32_t) * nf);
    uint8_t *fl = malloc((size_t)nf), *tex = calloc((size_t)nf, 1);
    float *uv = calloc((size_t)nf * 8, sizeof(float));
    if (!v || !idx || !col || !fl || !tex || !uv) {
        free(v); free(idx); free(col); free(fl); free(tex); free(uv);
        return luaL_error(L, "%s: kein Speicher", who);
    }
    for (int i = 0; i < 3 * nv; i++) {
        lua_rawgeti(L, 2, i + 1);
        float x = (float)lua_tonumber(L, -1);
        v[i] = x == x && x < 1e7f && x > -1e7f ? x : 0;
        lua_pop(L, 1);
    }
    for (int f = 0; f < nf; f++) {
        lua_rawgeti(L, 3, f + 1);
        int t = lua_gettop(L);
        bool tab = lua_istable(L, t);
        int k = tab ? (int)lua_rawlen(L, t) : 0;
        for (int j = 0; j < 4; j++) {
            idx[4 * f + j] = -1;
            if (j < k) { lua_rawgeti(L, t, j + 1); idx[4 * f + j] = (int)lua_tointeger(L, -1) - 1; lua_pop(L, 1); }
        }
        if (k < 3) idx[4 * f] = -2;  // ungültig -> abgelehnt
        col[f] = 0xFFFFFF;
        fl[f] = 0;
        if (tab) {
            col[f] = fcolor(L, t, "c", 0xFFFFFF);
            if (fbool(L, t, "bright", false)) fl[f] |= G3D_FACE_BRIGHT;
            if (fbool(L, t, "two", false)) fl[f] |= G3D_FACE_TWOSIDED;
            int page = (int)fnum(L, t, "tex", (float)deftex);
            lua_getfield(L, t, "uv");
            int nu = lua_istable(L, -1) ? (int)lua_rawlen(L, -1) : 0;
            if (page > 0 && page < G3D_MAX_TEX && (nu > 0 || k == 4)) {
                float q[8] = {0};
                for (int j = 0; j < nu && j < 8; j++) { lua_rawgeti(L, -1, j + 1); q[j] = (float)lua_tonumber(L, -1); lua_pop(L, 1); }
                float *o = &uv[8 * f];
                if (nu == 4 && k == 4) {   // Rechteck
                    o[0] = q[0]; o[1] = q[1]; o[2] = q[0] + q[2]; o[3] = q[1]; o[4] = q[0] + q[2]; o[5] = q[1] + q[3]; o[6] = q[0]; o[7] = q[1] + q[3];
                } else if (nu == 0) {      // ganze Seite
                    const gtex *tx = &TEX[page];
                    float w = (float)(tx->levels ? (1 << tx->wb) / tx->k : 16), h = (float)(tx->levels ? (1 << tx->hb) / tx->k : 16);
                    o[0] = 0; o[1] = 0; o[2] = w; o[3] = 0; o[4] = w; o[5] = h; o[6] = 0; o[7] = h;
                } else {
                    for (int j = 0; j < 8; j++) o[j] = q[j];
                }
                tex[f] = (uint8_t)page;
            }
            lua_pop(L, 1);
        }
        lua_pop(L, 1);
    }
    bool ok = g3d_mesh_set(id, v, nv, idx, col, fl, nf, tex, uv);
    free(v); free(idx); free(col); free(fl); free(tex); free(uv);
    if (!ok) return luaL_error(L, "%s: ungültiges Modell %d", who, id);
    lua_pushnumber(L, g3d_mesh_radius(id));
    return 1;
}

// g3d.mesh(id, {x,y,z, ...}, {{1,2,3[,4], c=farbe, bright=, two=, tex=seite, uv={u1,v1, u2,v2, ...} | {x,y,w,h}}, ...}
//   [, {tex=seite}]) -> radius. Modellraum: x vorn, y rechts, z oben; dasselbe Register wie vox.mesh (id 0..255).
static int l_mesh(lua_State *L) { return g3d_lua_mesh(L, "g3d.mesh"); }

// g3d.texture(seite, "bild" | false) -> breite, höhe. Pixelkunst-Texturseite 1..63 (Zweierpotenz bis 256, sonst beschnitten).
// Größe in Texeln der Grunddichte (ein @2x-Bild im HD-Modus meldet dieselbe Größe wie das normale).
static int l_texture(lua_State *L) {
    int page = (int)luaL_checkinteger(L, 1);
    if (page <= 0 || page >= G3D_MAX_TEX) return luaL_error(L, "g3d.texture: Seite 1..%d", G3D_MAX_TEX - 1);
    if (lua_isboolean(L, 2) && !lua_toboolean(L, 2)) { g3d_texture(page, NULL); return 0; }
    const dg_image *img = dg_lua_image(L, luaL_checkstring(L, 2));
    if (!img || !g3d_texture(page, img)) return luaL_error(L, "g3d.texture: Bild \"%s\" fehlt", lua_tostring(L, 2));
    lua_pushinteger(L, (1 << TEX[page].wb) / TEX[page].k);
    lua_pushinteger(L, (1 << TEX[page].hb) / TEX[page].k);
    return 2;
}

static void read_inst(lua_State *L, int t, g3d_inst *m) {
    m->yaw = m->pitch = m->roll = 0; m->scale = 1; m->sx = m->sy = m->sz = 0;
    m->tint = 0xFFFFFF; m->tintamt = 0; m->alpha = 255; m->shadow = 0; m->bright = false; m->look = 1; m->outline = -1;
    if (!lua_istable(L, t)) return;
    m->yaw = fnum(L, t, "yaw", 0); m->pitch = fnum(L, t, "pitch", 0); m->roll = fnum(L, t, "roll", 0);
    m->scale = fnum(L, t, "scale", 1);
    m->sx = fnum(L, t, "sx", 0); m->sy = fnum(L, t, "sy", 0); m->sz = fnum(L, t, "sz", 0);
    m->tintamt = clampi((int)fnum(L, t, "tintamt", 0), 0, 256);
    lua_getfield(L, t, "tint");
    if (!lua_isnil(L, -1)) { m->tint = dg_lua_color(L, lua_gettop(L)) & 0xFFFFFF; if (!m->tintamt) m->tintamt = 160; }
    lua_pop(L, 1);
    m->alpha = clampi((int)fnum(L, t, "alpha", 255), 0, 255);
    m->shadow = fnum(L, t, "shadow", 0);
    m->bright = fbool(L, t, "bright", false);
    lua_getfield(L, t, "outline");
    if (!lua_isnil(L, -1)) m->outline = lua_toboolean(L, -1) ? 1 : 0;
    lua_pop(L, 1);
}

// g3d.draw(id, a, b, c [, {yaw=, pitch=, roll=, scale=1, sx=, sy=, sz=, tint=, tintamt=, alpha=255, shadow=0, bright=,
//   outline=}]) – Modell für den nächsten Welt-Renderer anmelden (bis zu 512 pro Bild), Lage wie dessen sprite-Aufruf:
//   vox/ray/m7: x, y, z (z = Höhe des Modell-Ursprungs: vox Welt-z, ray über dem Boden in Wandhöhen, m7 über dem Boden);
//   road: z (Strecke), x (seitlich, Straßenbreiten), y (Höhe). Danach <renderer>.render zeichnet es nach Tiefe zwischen
//   die Billboards, mit Verdeckung durch Wände, Boden und Kuppen. Gieren um die Hochachse, 0 = Modell-x zeigt nach Welt +x.
static int l_draw(lua_State *L) {
    if (nq >= MAX_Q) return 0;
    g3d_inst *m = &Q[nq];
    m->mesh = (int)luaL_checkinteger(L, 1);
    m->a = argf(L, 2); m->b = argf(L, 3); m->c = (float)luaL_optnumber(L, 4, 0);
    read_inst(L, 5, m);
    if (g3d_mesh_get(m->mesh)) nq++;
    return 0;
}

// g3d.draw2d(id, x, y, größe [, {yaw=, pitch=, roll=, …wie g3d.draw}]) – sofort zeichnen, für 2D-Spiele: (x, y) Bildpunkt
// der Modellmitte (mit g3d.camera2d: Weltpunkt), größe = Pixel je Modelleinheit (alles in Lua-Pixeln, HD ×dg_k). Achsen: x in den Bildschirm, y rechts,
// z oben – yaw dreht um die Hochachse (Münze, Möhre), pitch kippt zum Betrachter.
static int l_draw2d(lua_State *L) {
    g3d_inst m;
    m.mesh = (int)luaL_checkinteger(L, 1);
    float x = argf(L, 2), y = argf(L, 3), size = (float)luaL_optnumber(L, 4, 1);
    read_inst(L, 5, &m);
    m.a = m.b = m.c = 0;
    float sx = (x - CAM2.x) * CAM2.zoom + CAM2.ox, sy = (y - CAM2.y) * CAM2.zoom + CAM2.oy;
    const float k = (float)dg_k;   // Lua-Pixel -> Bildpixel
    draw2d(&m, sx * k, sy * k, size * CAM2.zoom * k);
    return 0;
}

// g3d.camera2d{x=0, y=0, zoom=1, ox=0, oy=0, persp=1} – Abbildung für draw2d: Bild = (Welt − (x, y))·zoom + (ox, oy).
// persp 0..1: Stärke der Perspektive (0 = fast orthografisch). g3d.camera2d() = Bildschirmkoordinaten.
static int l_camera2d(lua_State *L) {
    if (!lua_istable(L, 1)) { CAM2.x = CAM2.y = CAM2.ox = CAM2.oy = 0; CAM2.zoom = 1; CAM2.persp = 1; return 0; }
    CAM2.x = fnum(L, 1, "x", 0); CAM2.y = fnum(L, 1, "y", 0); CAM2.zoom = fnum(L, 1, "zoom", 1);
    if (!(CAM2.zoom > 0.01f)) CAM2.zoom = 0.01f;
    CAM2.ox = fnum(L, 1, "ox", 0); CAM2.oy = fnum(L, 1, "oy", 0); CAM2.persp = fnum(L, 1, "persp", 1);
    return 0;
}

// g3d.view{x=, y=, z=, yaw=0, pitch=0, fov=1.25, near=0.05, far=64, fog=0x000000, fogstart=far·2, fogdist=far, ground=0,
//   y0=0, h=240 (Lua-Pixel)} -> ms – freie Kamera (z. B. Übersicht des Dungeon-Editors, docs/editor/EDITOR-3D.md „Schritt 3“): zeichnet die
//   mit g3d.draw angemeldeten Modelle sofort, mit eigenem Tiefenpuffer (die Modelle verdecken sich gegenseitig richtig).
//   Welt wie ray/vox: x, y waagrecht, z oben; yaw 0 = Blick nach +x, + = nach rechts (+y); pitch + = nach unten schauen.
//   Danach liefert g3d.project die Bildlage mit dieser Kamera. Der Hintergrund bleibt, wie er ist (vorher selbst füllen).
static int l_view(lua_State *L) {
    luaL_checktype(L, 1, LUA_TTABLE);
    double t0 = dg_time_ms();
    float fov = fnum(L, 1, "fov", 1.25f);
    if (!(fov > 0.05f && fov < 3.0f)) fov = 1.25f;
    const float yaw = fnum(L, 1, "yaw", 0), pitch = fnum(L, 1, "pitch", 0);
    int y0, y1;
    if (dg_k == 1) { y0 = clampi((int)fnum(L, 1, "y0", 0), 0, DG_H); y1 = clampi(y0 + (int)fnum(L, 1, "h", (float)DG_H), y0, DG_H); }
    else {   // HD: über den Endpunkt umgerechnet
        const float a = fnum(L, 1, "y0", 0), hh = fnum(L, 1, "h", (float)DG_H / dg_k);
        y0 = clampi((int)floorf(a * dg_k), 0, DG_H); y1 = clampi((int)floorf((a + hh) * dg_k), y0, DG_H);
    }
    g3d_cam c;
    memset(&c, 0, sizeof c);
    c.kind = G3D_FREE;
    c.focal = DG_W * 0.5f / tanf(fov * 0.5f);
    c.cx = DG_W * 0.5f; c.hz = (y0 + y1) * 0.5f; c.roll = 0;
    c.cone = DG_W * 0.5f / c.focal;
    c.near = fnum(L, 1, "near", 0.05f);
    c.far = fnum(L, 1, "far", 64);
    if (!(c.near > 0.001f)) c.near = 0.05f;
    if (!(c.far > c.near + 0.1f)) c.far = c.near + 64;
    c.ox = fnum(L, 1, "x", 0); c.oy = fnum(L, 1, "y", 0); c.oz = fnum(L, 1, "z", 0);
    // Achsen: vorn = (cp·cy, cp·sy, −sp), rechts = (−sy, cy, 0), oben = (sp·cy, sp·sy, cp); ax/ay/az = Bild der Weltachsen
    const float cy = cosf(yaw), sy = sinf(yaw), cp = cosf(pitch), sp = sinf(pitch);
    c.ax[0] = cp * cy; c.ax[1] = -sy; c.ax[2] = sp * cy;
    c.ay[0] = cp * sy; c.ay[1] = cy;  c.ay[2] = sp * sy;
    c.az[0] = -sp;     c.az[1] = 0;   c.az[2] = cp;
    c.ground = fnum(L, 1, "ground", 0);
    c.zk = 60000.0f / c.far;
    const float fd = fnum(L, 1, "fogdist", c.far), fs = fnum(L, 1, "fogstart", c.far * 2);
    c.fogstart = fs; c.fogk = 1.0f / (fd - fs > 1e-3f ? fd - fs : 1e-3f); c.fogmax256 = 256;
    c.fog = fcolor(L, 1, "fog", 0);
#ifdef DG_EDITOR_VIEW
    c.fogk = 0;
#endif
    c.daylight = 0xFFFFFF;
    c.fb = dg_fb; c.stride = DG_W; c.y0 = y0; c.y1 = y1;
    if (y0 < y1 && g3d_begin(&c)) g3d_end();
    else nq = 0;
    lua_pushnumber(L, dg_time_ms() - t0);
    return 1;
}

// g3d.light{sun={x,y,z}, ambient=195, skylight=, bounce=, rim=70, spec=110, outline=256 (0 = aus), ink=, levels=8} – Look der
// Modelle in ray, m7, road und 2D (vox nimmt das Licht aus vox.render). levels = Lichtstufen pro Fläche (0 = stufenlos).
static int l_light(lua_State *L) {
    luaL_checktype(L, 1, LUA_TTABLE);
    lua_getfield(L, 1, "sun");
    if (lua_istable(L, -1)) {
        int t = lua_gettop(L);
        float s[3];
        for (int i = 0; i < 3; i++) { lua_rawgeti(L, t, i + 1); s[i] = (float)lua_tonumber(L, -1); lua_pop(L, 1); }
        if (s[0] * s[0] + s[1] * s[1] + s[2] * s[2] > 1e-6f) { LOOK.sunx = s[0]; LOOK.suny = s[1]; LOOK.sunz = s[2]; }
    }
    lua_pop(L, 1);
    LOOK.ambient = clampi((int)fnum(L, 1, "ambient", (float)LOOK.ambient), 0, 256);
    LOOK.rim = clampi((int)fnum(L, 1, "rim", (float)LOOK.rim), 0, 256);
    LOOK.spec = clampi((int)fnum(L, 1, "spec", (float)LOOK.spec), 0, 256);
    LOOK.outline = clampi((int)fnum(L, 1, "outline", (float)LOOK.outline), 0, 256);
    LOOK.levels = clampi((int)fnum(L, 1, "levels", (float)LOOK.levels), 0, 64);
    LOOK.ink = fcolor(L, 1, "ink", LOOK.ink);
    lua_getfield(L, 1, "skylight");
    bool has = !lua_isnil(L, -1);
    lua_pop(L, 1);
    if (has) {
        uint32_t sk = fcolor(L, 1, "skylight", 0xFFFFFF), bo = fcolor(L, 1, "bounce", sk);
        for (int ch = 0; ch < 3; ch++) {
            int sh = 16 - 8 * ch;
            LOOK.hs[ch] = (int)(sk >> sh & 255) + ((int)(sk >> sh & 255) >> 7);
            LOOK.hg[ch] = (int)(bo >> sh & 255) + ((int)(bo >> sh & 255) >> 7);
        }
    }
    return 0;
}

// g3d.flush() – angemeldete Modelle jetzt mit der Kamera des letzten Renderers zeichnen (nach dessen render-Aufruf;
// vor ray/m7/road.render angemeldete zeichnet der Renderer selbst). Bei vox bleiben sie für das nächste vox.render stehen.
static int l_flush(lua_State *L) {
    (void)L;
    if (!cam_ok || CAM.kind == G3D_VOX || !nq) return 0;
    g3d_cam c = CAM;
    if (g3d_begin(&c)) g3d_end();
    else nq = 0;
    return 0;
}

// g3d.project(a, b, c) -> bildschirm_x, bildschirm_y, pixel_pro_einheit, tiefe (Kamera des letzten Renderers; nil = hinter ihr)
// Bildschirmwerte in Lua-Pixeln (HD: Bildpixel / dg_k)
static int l_project(lua_State *L) {
    if (!cam_ok) return 0;
    float f, r, u, gu;
    int clip = DG_H;
    float a = argf(L, 1), b = argf(L, 2), c = (float)luaL_optnumber(L, 3, 0);
    if (CAM.place) { if (!CAM.place(a, b, c, &f, &r, &u, &gu, &clip)) return 0; }
    else place_lin(&CAM, a, b, c, &f, &r, &u, &gu);
    if (f < 0.01f) return 0;
    sv p = project(&CAM, f, r, u);
    if (dg_k == 1) { lua_pushnumber(L, p.x); lua_pushnumber(L, p.y); lua_pushnumber(L, CAM.focal / f); }
    else { const double k = dg_k; lua_pushnumber(L, p.x / k); lua_pushnumber(L, p.y / k); lua_pushnumber(L, CAM.focal / f / k); }
    lua_pushnumber(L, f);
    return 4;
}

// g3d.budget([dreiecke]) -> budget – höchstens so viele Dreiecke je Bild (0 = Standard der Qualitätsstufe: 6000/3000/1200)
static int l_budget(lua_State *L) {
    if (lua_isnumber(L, 1)) budget_set = clampi((int)lua_tointeger(L, 1), 0, 1000000);
    lua_pushinteger(L, tri_budget());
    return 1;
}

// g3d.stats() -> dreiecke, modelle, weggelassen, ms (des letzten Spieltakts)
static int l_stats(lua_State *L) {
    lua_pushinteger(L, ST.ptris); lua_pushinteger(L, ST.pinst); lua_pushinteger(L, ST.pculled); lua_pushnumber(L, ST.pms);
    return 4;
}

// g3d.radius(id) -> Radius des Modells (0 = leer)
static int l_radius(lua_State *L) {
    lua_pushnumber(L, g3d_mesh_radius((int)luaL_checkinteger(L, 1)));
    return 1;
}

static const luaL_Reg api[] = {
    {"mesh", l_mesh},         {"texture", l_texture}, {"draw", l_draw},   {"draw2d", l_draw2d}, {"camera2d", l_camera2d},
    {"light", l_light},       {"flush", l_flush},     {"project", l_project}, {"budget", l_budget}, {"stats", l_stats},
    {"radius", l_radius},     {"view", l_view},       {NULL, NULL},
};

void g3d_lua_open(lua_State *L) {
    luaL_newlib(L, api);
    lua_setglobal(L, "g3d");
}
