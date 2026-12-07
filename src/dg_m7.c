// dgcore – Mode 7 (m7.*): unendliche texturierte Bodenebene wie Super Mario Kart, zwei Parallax-Himmel,
// tiefensortierte Billboards mit Schatten, Terrain-Karte für Kollision/Untergrund, Minikarte.
//
// Ablauf pro Bild (m7.render):
//   1. Zeilen über dem Horizont: Himmel (Panorama fern + nahe Hügel mit Alpha, seitlich nach Blickwinkel
//      verschoben) und ein Dunst-Verlauf zum Nebel hin.
//   2. Zeilen unter dem Horizont: Entfernung z = h·F/(y − Horizont) – eine Division pro Zeile – dann läuft
//      die Zeile affin (16.16-Festkomma) über die Textur. Die Textur liegt als 8-Bit-Palettenbild vor
//      (256 KB bei 512², passt in den L2-Cache), Nebel kostet nichts: pro Zeile eine vorgenebelte Palette.
//      Weit entfernte Zeilen (mehr als 1,5 Texel pro Pixel) lesen Mip-Stufen → kein Flimmern am Horizont.
//      Längs überdeckt eine Zeile viel mehr als quer: ab 1,5 Texeln Zeilentiefe 2–4 Abtastungen längs
//      der Blickrichtung, gemittelt (anisotrop) → kein Moiré an Bordsteinen, Fugen und Streifen.
//      Pro Zeile wird vorab der Bereich innerhalb der Karte berechnet; dort läuft eine Schleife ohne Prüfung.
//   3. Beide Teile auf zwei Kernen (dg_par_run): obere/untere Bildhälfte, nach Kosten aufgeteilt.
//   4. Schatten (Ellipsen am Boden), dann Billboards von fern nach nah, Fußpunkt auf dem Boden, mit Nebel.
//      Stark verkleinerte Billboards lesen vorgefilterte halbe/viertel/... Fassungen (kein Funkeln).
//   Echtfarbe (m7.map{truecolor=true} oder @2x-Farbkarte, 10.10.2026, gemalte Karten): 32-Bit-Texel statt Palette,
//      Mips als 2×2-Mittel, Boden bilinear (nah weich statt Klötzchen, fern Mip-Stufe mit ≤ 1 Texel je Pixel quer und
//      1/2/4 bilineare Abtastungen längs), Nebel je Pixel, Zeilen auf alle Kerne (dg_par_for); vergrößerte Billboards
//      ebenfalls bilinear. Ohne die Option läuft alles wie bisher (Gerät/alte Spiele bitgleich).
//   GPU-2D (dg_g2d.h, 10.10.2026): Ist der GPU-2D-Weg aktiv (Spiel mit game.json "render": {"gpu2d": true}), zeichnet
//      m7.render ohne CPU-Ebene: Himmel als Bild-Vierecke und Verläufe, Boden als EIN perspektivisches Viereck
//      (g2d_floor: Karte als eigene Textur mit Mipmaps, trilinear/anisotrop, Nebel je Pixel im Shader), Schatten als
//      weiche Ellipsen, Billboards über g2d_sprite (verkleinert mit denselben vorgefilterten Stufen). Nicht auf der GPU
//      (dann CPU-Ebene wie bisher): Teilbereiche (y0/h_px), Füllkachel außerhalb der Karte, g3d-Modelle, keine Karte.
#include <math.h>
#include <stdlib.h>
#include <string.h>

#include "dg_mods.h"
#include "dg_g2d.h"
#include "dg_g3d.h"
#include "dg_gpu.h"
#include "../third_party/lua-5.4.9/src/lauxlib.h"

#define M7_MIPS 6
#define FOGN 32            // Nebelstufen (vorgenebelte Paletten)
#define MAX_SPR 512        // Billboards pro Bild (m7.sprite)
#define MAX_PROPS 1024     // feste Deko (m7.props)

static inline int clampi(int v, int lo, int hi) { return v < lo ? lo : v > hi ? hi : v; }

// HD-Modus (docs/engine/HD-MODUS.md): das Bild hat DG_W×DG_H Bildpixel, Lua-Werte in Pixeln sind logisch (× dg_k).
// MK = Bildpixel je Grundpixel (320×240): feste Pixelmaße des Moduls (Verläufe, Grenzen) und Himmelsbilder wachsen mit.
// Mit dg_k = 1 / MK = 1 bleibt jede Rechnung bitgleich zum Gerät.
#define MK DG_HD
static inline int lpx(float v) { return dg_k == 1 ? (int)v : (int)floorf(v * dg_k); }  // Lua-Pixel -> Bildpixel

// out = c·(256-f)/256 + fog·f/256
static inline uint32_t fogmix(uint32_t c, int f, uint32_t fog) {
    uint32_t k = (uint32_t)(256 - f), g = (uint32_t)f;
    return ((((c & 0xFF00FFu) * k + (fog & 0xFF00FFu) * g) >> 8) & 0xFF00FFu) |
           ((((c & 0x00FF00u) * k + (fog & 0x00FF00u) * g) >> 8) & 0x00FF00u);
}

// --- Karte ------------------------------------------------------------------------------
static struct {
    int w, h, wb, levels;          // Texturgröße (Zweierpotenz), log2(w)
    float scale;                   // Welteinheiten pro Texel
    bool wrap;
    uint8_t *tex[M7_MIPS];
    uint32_t pal[256];
    int npal;
    uint8_t *otile;                // Füllkachel außerhalb der Karte (8 Bit, Zweierpotenz)
    int otb;                       // log2 Kachelgröße (0 = einfarbig: ocol)
    uint8_t ocol;
    uint8_t *ter;                  // Terrain-Typen
    int tw, th, tout;
    float tkx, tky;                // Welt -> Terrain-Pixel
    bool tc;                       // Echtfarbe: ctex statt tex/pal
    uint32_t *ctex[M7_MIPS];       // 0x00RRGGBB je Texel, Stufe l: (w>>l)²
    uint32_t *cotile;              // Füllkachel außerhalb (Echtfarbe)
    uint32_t ocolc;                // Füllfarbe außerhalb (Echtfarbe)
} M;

static uint32_t fogpal[FOGN][256];
static uint32_t fogpal_col = 0xFFFFFFFFu;
static int fogpal_n = -1;

// Nächste Palettenfarbe, gecacht über 15-Bit-RGB (nur beim Laden benutzt)
static uint16_t *near_cache;
static int nearest_idx(uint32_t c) {
    uint32_t key = (c >> 9 & 0x7C00) | (c >> 6 & 0x3E0) | (c >> 3 & 0x1F);
    if (near_cache[key] != 0xFFFF) return near_cache[key];
    int r = (int)(c >> 16 & 255), g = (int)(c >> 8 & 255), b = (int)(c & 255), best = 0, bd = 1 << 30;
    for (int i = 0; i < M.npal; i++) {
        int dr = r - (int)(M.pal[i] >> 16 & 255), dg = g - (int)(M.pal[i] >> 8 & 255), db = b - (int)(M.pal[i] & 255);
        int d = dr * dr * 3 + dg * dg * 4 + db * db * 2;
        if (d < bd) { bd = d; best = i; }
    }
    near_cache[key] = (uint16_t)best;
    return best;
}

// Palette aufbauen: exakte Farben, solange es höchstens 256 sind, sonst die 256 häufigsten (15 Bit).
static int pal_find(uint32_t c) {
    for (int i = 0; i < M.npal; i++) if (M.pal[i] == c) return i;
    return -1;
}
static bool pal_exact(const uint32_t *px, int n, const uint32_t *extra, int ne) {
    M.npal = 0;
    uint32_t last = 0xFFFFFFFFu;
    for (int i = 0; i < n + ne; i++) {
        uint32_t c = (i < n ? px[i] : extra[i - n]) & 0xFFFFFF;
        if (c == last) continue;
        last = c;
        if (pal_find(c) >= 0) continue;
        if (M.npal == 256) return false;
        M.pal[M.npal++] = c;
    }
    return true;
}
static void pal_popular(const uint32_t *px, int n) {
    uint32_t *hist = calloc(32768, 4);
    if (!hist) { M.npal = 1; M.pal[0] = px[0] & 0xFFFFFF; return; }
    for (int i = 0; i < n; i++) {
        uint32_t c = px[i];
        hist[(c >> 9 & 0x7C00) | (c >> 6 & 0x3E0) | (c >> 3 & 0x1F)]++;
    }
    M.npal = 0;
    while (M.npal < 256) {
        uint32_t bi = 0, bc = 0;
        for (uint32_t k = 0; k < 32768; k++) if (hist[k] > bc) { bc = hist[k]; bi = k; }
        if (!bc) break;
        hist[bi] = 0;
        uint32_t r = (bi >> 10 & 31) << 3 | 4, g = (bi >> 5 & 31) << 3 | 4, b = (bi & 31) << 3 | 4;
        M.pal[M.npal++] = r << 16 | g << 8 | b;
    }
    free(hist);
    dg_log("m7: Farbkarte hat mehr als 256 Farben, reduziert (besser: Palettenbild speichern)");
}

static int log2i(int v) { int b = 0; while ((1 << (b + 1)) <= v) b++; return b; }

static unsigned floor_gl;   // GPU-2D: Karte als GL-Textur (mit Mipmaps), 0 = noch nicht hochgeladen

static void free_map(void) {
    if (floor_gl) { g2d_delete_texture_later(floor_gl); floor_gl = 0; }
    for (int l = 0; l < M7_MIPS; l++) { free(M.tex[l]); M.tex[l] = NULL; free(M.ctex[l]); M.ctex[l] = NULL; }
    free(M.otile); free(M.ter); free(M.cotile);
    M.otile = M.ter = NULL;
    M.cotile = NULL;
    M.tc = false;
    M.w = M.h = M.levels = 0;
    fogpal_n = -1;
}

// Farbkarte (beliebige Größe bis 2048, wird auf eine Zweierpotenz gerundet) -> 8-Bit + Mips
static bool load_color(const dg_image *img, const dg_image *otile, uint32_t ocolor) {
    int wb = log2i(img->w), hb = log2i(img->h);
    if (wb != hb) { int m = wb < hb ? wb : hb; wb = hb = m; }  // quadratisch
    M.wb = wb; M.w = 1 << wb; M.h = 1 << hb;
    int n = img->w * img->h;
    static uint32_t extra[128 * 128 + 1];
    int ne = 0;
    if (otile) {
        int tb = log2i(otile->w < otile->h ? otile->w : otile->h);
        if (tb > 7) tb = 7;
        M.otb = tb;
        for (int y = 0; y < (1 << tb); y++)
            for (int x = 0; x < (1 << tb); x++) extra[ne++] = otile->px[y * otile->w + x];
    } else {
        M.otb = 0;
        extra[ne++] = ocolor;
    }
    near_cache = malloc(32768 * 2);
    if (!near_cache) return false;
    memset(near_cache, 0xFF, 32768 * 2);
    if (!pal_exact(img->px, n, extra, ne)) pal_popular(img->px, n);
    M.levels = 1;
    for (int l = 0; l < M7_MIPS && (M.w >> l) >= 16; l++) M.levels = l + 1;
    for (int l = 0; l < M.levels; l++) {
        M.tex[l] = malloc((size_t)(M.w >> l) * (M.h >> l));
        if (!M.tex[l]) { free(near_cache); return false; }
    }
    // Stufe 0: nächster Nachbar aus dem Bild
    uint8_t *t = M.tex[0];
    for (int y = 0; y < M.h; y++) {
        const uint32_t *src = img->px + (y * img->h / M.h) * img->w;
        int pi = -1;
        uint32_t last = 0xFFFFFFFFu;
        for (int x = 0; x < M.w; x++) {
            uint32_t c = src[x * img->w / M.w] & 0xFFFFFF;
            if (c != last) { last = c; pi = pal_find(c); if (pi < 0) pi = nearest_idx(c); }
            t[(y << wb) + x] = (uint8_t)pi;
        }
    }
    // Mips: Mittel der vier Farben, dann nächste Palettenfarbe
    for (int l = 1; l < M.levels; l++) {
        int pw = M.w >> (l - 1), w = M.w >> l;
        const uint8_t *s = M.tex[l - 1];
        uint8_t *d = M.tex[l];
        for (int y = 0; y < w; y++)
            for (int x = 0; x < w; x++) {
                uint32_t q[4] = {M.pal[s[(2 * y) * pw + 2 * x]], M.pal[s[(2 * y) * pw + 2 * x + 1]],
                                 M.pal[s[(2 * y + 1) * pw + 2 * x]], M.pal[s[(2 * y + 1) * pw + 2 * x + 1]]};
                uint32_t r = 0, g = 0, b = 0;
                for (int i = 0; i < 4; i++) { r += q[i] >> 16 & 255; g += q[i] >> 8 & 255; b += q[i] & 255; }
                d[y * w + x] = (uint8_t)nearest_idx(((r + 2) >> 2) << 16 | ((g + 2) >> 2) << 8 | ((b + 2) >> 2));
            }
    }
    if (otile) {
        int ts = 1 << M.otb;
        M.otile = malloc((size_t)ts * ts);
        if (M.otile)
            for (int y = 0; y < ts; y++)
                for (int x = 0; x < ts; x++) {
                    uint32_t c = otile->px[y * otile->w + x] & 0xFFFFFF;
                    int pi = pal_find(c);
                    M.otile[y * ts + x] = (uint8_t)(pi >= 0 ? pi : nearest_idx(c));
                }
        if (!M.otile) M.otb = 0;
    }
    int oi = pal_find(ocolor & 0xFFFFFF);
    M.ocol = (uint8_t)(oi >= 0 ? oi : nearest_idx(ocolor));
    free(near_cache);
    near_cache = NULL;
    fogpal_n = -1;
    return true;
}

// Echtfarb-Karte: Stufe 0 aus dem Bild (nächster Nachbar auf die Zweierpotenz), Mips als 2×2-Mittel (gerundet)
static bool load_color_tc(const dg_image *img, const dg_image *otile, uint32_t ocolor) {
    int wb = log2i(img->w), hb = log2i(img->h);
    if (wb != hb) { int m = wb < hb ? wb : hb; wb = hb = m; }
    M.wb = wb; M.w = 1 << wb; M.h = 1 << hb;
    M.levels = 1;
    for (int l = 0; l < M7_MIPS && (M.w >> l) >= 16; l++) M.levels = l + 1;
    for (int l = 0; l < M.levels; l++) {
        M.ctex[l] = malloc((size_t)(M.w >> l) * (M.h >> l) * 4);
        if (!M.ctex[l]) return false;
    }
    uint32_t *t = M.ctex[0];
    for (int y = 0; y < M.h; y++) {
        const uint32_t *src = img->px + (y * img->h / M.h) * img->w;
        for (int x = 0; x < M.w; x++) t[(y << wb) + x] = src[x * img->w / M.w] & 0xFFFFFF;
    }
    for (int l = 1; l < M.levels; l++) {
        int pw = M.w >> (l - 1), w = M.w >> l;
        const uint32_t *s = M.ctex[l - 1];
        uint32_t *d = M.ctex[l];
        for (int y = 0; y < w; y++)
            for (int x = 0; x < w; x++) {
                const uint32_t *a = s + (2 * y) * pw + 2 * x, *b = a + pw;
                uint32_t rb = (a[0] & 0xFF00FFu) + (a[1] & 0xFF00FFu) + (b[0] & 0xFF00FFu) + (b[1] & 0xFF00FFu) + 0x020002u;
                uint32_t g = (a[0] & 0x00FF00u) + (a[1] & 0x00FF00u) + (b[0] & 0x00FF00u) + (b[1] & 0x00FF00u) + 0x000200u;
                d[y * w + x] = ((rb >> 2) & 0xFF00FFu) | ((g >> 2) & 0x00FF00u);
            }
    }
    M.otb = 0;
    if (otile) {
        int tb = log2i(otile->w < otile->h ? otile->w : otile->h);
        if (tb > 7) tb = 7;
        int ts = 1 << tb;
        M.cotile = malloc((size_t)ts * ts * 4);
        if (M.cotile) {
            M.otb = tb;
            for (int y = 0; y < ts; y++)
                for (int x = 0; x < ts; x++) M.cotile[y * ts + x] = otile->px[y * otile->w + x] & 0xFFFFFF;
        }
    }
    M.ocolc = ocolor & 0xFFFFFF;
    M.npal = 0;
    M.tc = true;
    return true;
}

// Terrain: Pixel -> Typ über die Liste (Farbe, Typ), nächste Farbe gewinnt; ohne Liste Typ = Rotkanal.
static bool load_terrain(const dg_image *img, const uint32_t *cols, const uint8_t *types, int nt) {
    M.tw = img->w; M.th = img->h;
    M.ter = malloc((size_t)M.tw * M.th);
    if (!M.ter) return false;
    uint32_t last = 0xFFFFFFFFu;
    uint8_t lt = 0;
    for (int i = 0; i < M.tw * M.th; i++) {
        uint32_t c = img->px[i] & 0xFFFFFF;
        if (c != last) {
            last = c;
            if (!nt) lt = (uint8_t)(c >> 16);
            else {
                int bd = 1 << 30;
                for (int k = 0; k < nt; k++) {
                    int dr = (int)(c >> 16 & 255) - (int)(cols[k] >> 16 & 255), dg = (int)(c >> 8 & 255) - (int)(cols[k] >> 8 & 255),
                        db = (int)(c & 255) - (int)(cols[k] & 255);
                    int d = dr * dr + dg * dg + db * db;
                    if (d < bd) { bd = d; lt = types[k]; }
                }
            }
        }
        M.ter[i] = lt;
    }
    return true;
}

static int terrain_at(float x, float y) {
    if (!M.ter) return M.tout;
    int tx = (int)floorf(x * M.tkx), ty = (int)floorf(y * M.tky);
    if (M.wrap) { tx = ((tx % M.tw) + M.tw) % M.tw; ty = ((ty % M.th) + M.th) % M.th; }
    if (tx < 0 || ty < 0 || tx >= M.tw || ty >= M.th) return M.tout;
    return M.ter[ty * M.tw + tx];
}

// --- Kamera + Billboards ------------------------------------------------------------------
static struct {
    float x, y, h, ca, sa, F, hz, dist, fogstart, fogk, near;
    uint32_t fog;
    int y0, y1;
    bool valid;
} C;

typedef struct {
    const dg_image *img;
    float x, y, z, size, shadow, piv;   // piv: Fußzeile im Bild (Pixel von oben), Standard = Bildhöhe
    int alpha, tintamt;
    uint32_t tint;
    uint8_t flip, add, bright;
} m7_spr;

static m7_spr SPR[MAX_SPR], PROPS[MAX_PROPS];
static int n_spr, n_props;

static inline int fog_of(float z) {
    float f = (z - C.fogstart) * C.fogk;
    if (f <= 0) return 0;
    if (f >= 1) return 256;
    return (int)(f * 256.0f);
}

static void build_fogpal(void) {
    if (fogpal_n == M.npal && fogpal_col == C.fog) return;
    for (int f = 0; f < FOGN; f++) {
        int k = f * 256 / (FOGN - 1);
        for (int i = 0; i < M.npal; i++) fogpal[f][i] = fogmix(M.pal[i], k, C.fog);
        for (int i = M.npal; i < 256; i++) fogpal[f][i] = C.fog;
    }
    fogpal_n = M.npal;
    fogpal_col = C.fog;
}

// --- Himmel ------------------------------------------------------------------------------
typedef struct {
    const dg_image *sky, *sky2;
    int off1, off2;            // Panorama-Verschiebung in Pixeln (nach Blickwinkel)
    int base1, base2;          // Bildzeile, auf der die Unterkante des Panoramas liegt
    int haze, sky2fog;
    uint32_t top;              // Farbe über dem Panorama
} sky_cfg;
static sky_cfg S;

// Aufbereitete Himmelsbilder: fern ohne Alpha-Byte, nah vorgenebelt mit Deckungsmarke (Bit 24) –
// so ist jede Zeile eine einfache Kopierschleife. Neu gebaut, wenn Bild oder Nebel sich ändern.
// HD-Modus: sk-fach vergrößert (nearest), damit das Panorama dieselbe Bildfläche bedeckt wie in 320×240;
// w×h = Größe im Cache (Bildpixel), sk = 1: genau das Bild.
typedef struct { const dg_image *src; uint32_t fog; int fo, sk, w, h; uint32_t *px; } sky_cache;
static sky_cache SC1, SC2;

static int sky_scale(const dg_image *img) { int s = MK / img_k(img); return s > 1 ? s : 1; }

static const uint32_t *sky_prep(sky_cache *c, const dg_image *img, bool layer2, int fo) {
    int sk = sky_scale(img);
    if (c->src == img && c->px && c->sk == sk && (!layer2 || (c->fog == C.fog && c->fo == fo))) return c->px;
    free(c->px);
    c->px = malloc((size_t)img->w * img->h * sk * sk * 4);
    if (!c->px) { c->src = NULL; return NULL; }
    for (int i = 0; i < img->w * img->h; i++) {
        uint32_t t = img->px[i];
        if (!layer2) c->px[i] = t & 0xFFFFFF;
        else c->px[i] = (t >> 24) >= 128 ? 0x01000000u | (fo ? fogmix(t & 0xFFFFFF, fo, C.fog) : t & 0xFFFFFF) : 0;
    }
    if (sk > 1)  // von hinten nach vorn aufziehen (die Quelle liegt am Anfang desselben Puffers)
        for (int y = img->h * sk - 1; y >= 0; y--)
            for (int x = img->w * sk - 1; x >= 0; x--) c->px[(size_t)y * img->w * sk + x] = c->px[(y / sk) * img->w + x / sk];
    c->src = img; c->fog = C.fog; c->fo = fo; c->sk = sk; c->w = img->w * sk; c->h = img->h * sk;
    return c->px;
}

static void sky_row(int y, uint32_t *d) {
    if (S.sky && SC1.px) {
        const sky_cache *s = &SC1;  // Maße des Caches (HD: vergrößertes Panorama)
        int sy = y - (S.base1 - s->h);
        if (sy < 0) {
            uint32_t c = S.top;
            for (int x = 0; x < DG_W; x++) d[x] = c;
        } else if (sy >= s->h) {
            for (int x = 0; x < DG_W; x++) d[x] = C.fog;
        } else {
            const uint32_t *src = s->px + sy * s->w;
            int x = 0, u = S.off1;
            while (x < DG_W) {  // in Stücken bis zum Bildrand kopieren
                int n = s->w - u < DG_W - x ? s->w - u : DG_W - x;
                memcpy(d + x, src + u, (size_t)n * 4);
                x += n; u = 0;
            }
        }
    } else {
        float t = (C.hz - y) / (110.0f * MK);
        int f = t <= 0 ? 256 : t >= 1 ? 0 : (int)((1 - t) * 256);
        uint32_t c = fogmix(S.top, f, C.fog);
        for (int x = 0; x < DG_W; x++) d[x] = c;
    }
    if (S.sky2 && SC2.px) {
        const sky_cache *s2 = &SC2;
        int sy = y - (S.base2 - s2->h);
        if (sy >= 0 && sy < s2->h) {
            const uint32_t *src = s2->px + sy * s2->w;
            int x = 0, u = S.off2;
            while (x < DG_W) {
                int n = s2->w - u < DG_W - x ? s2->w - u : DG_W - x;
                const uint32_t *p = src + u;
                uint32_t *q = d + x;
                for (int i = 0; i < n; i++) if (p[i]) q[i] = p[i] & 0xFFFFFF;
                x += n; u = 0;
            }
        }
    }
    if (S.haze > 0) {
        float dh = C.hz - (y + 0.5f);
        if (dh < S.haze) {
            int f = (int)((1.0f - dh / S.haze) * 200.0f);
            if (f > 0) for (int x = 0; x < DG_W; x++) d[x] = fogmix(d[x], f, C.fog);
        }
    }
}

// --- Boden -------------------------------------------------------------------------------
static inline uint32_t outside_px(int32_t u, int32_t v, int l) {
    if (M.otb) {
        // Füllkachel in Texeln der Stufe 0 (Stufe l: Koordinaten zurückschieben)
        int m = (1 << M.otb) - 1;
        uint32_t tx = ((uint32_t)(u >> 16) << l) & (uint32_t)m, ty = ((uint32_t)(v >> 16) << l) & (uint32_t)m;
        return M.otile[(ty << M.otb) | tx];
    }
    return M.ocol;
}

// Bereich [xa, xb) einer Zeile, in dem (U0 + x·DU, V0 + x·DV) innerhalb [0, lim)² liegt
static void inner_range(float U0, float V0, float DU, float DV, float lim, float *xa, float *xb) {
    if (DU > 1e-7f) { *xa = fmaxf(*xa, (0 - U0) / DU); *xb = fminf(*xb, (lim - U0) / DU); }
    else if (DU < -1e-7f) { *xa = fmaxf(*xa, (lim - U0) / DU); *xb = fminf(*xb, (0 - U0) / DU); }
    else if (U0 < 0 || U0 >= lim) *xb = -1;
    if (DV > 1e-7f) { *xa = fmaxf(*xa, (0 - V0) / DV); *xb = fminf(*xb, (lim - V0) / DV); }
    else if (DV < -1e-7f) { *xa = fmaxf(*xa, (lim - V0) / DV); *xb = fminf(*xb, (0 - V0) / DV); }
    else if (V0 < 0 || V0 >= lim) *xb = -1;
}

static inline uint32_t avg2(uint32_t a, uint32_t b) { return ((a & 0xFEFEFEu) >> 1) + ((b & 0xFEFEFEu) >> 1); }

static inline uint32_t chk_tap(const uint8_t *t, int wb, uint32_t lim16, int32_t u, int32_t v, int l, const uint32_t *pal) {
    uint32_t tx = (uint32_t)(u >> 16), ty = (uint32_t)(v >> 16);
    return pal[(tx | ty) < lim16 ? t[(ty << wb) | tx] : outside_px(u, v, l)];
}

// Zeile mit nt (2 oder 4) Abtastungen je Pixel, versetzt um (ou[j], ov[j]) längs der Blickrichtung, gemittelt
static void floor_taps(uint32_t *d, const uint32_t *pal, int l, int32_t u, int32_t v, int32_t du, int32_t dv,
                       float U0, float V0, float DU, float DV, const int32_t *ou, const int32_t *ov, int nt) {
    const uint8_t *t = M.tex[l];
    const int wb = M.wb - l;
    const int32_t size = M.w >> l;
    const uint32_t lim16 = (uint32_t)size, m = (uint32_t)size - 1;
    // Innenbereich, in dem alle Abtastungen in der Karte liegen (die äußeren beiden genügen: der Versatz
    // ist linear); bei wiederholter Karte überall
    int ia = 0, ib = DG_W;
    if (!M.wrap) {
        float xa = 0, xb = DG_W;
        for (int j = 0; j < nt; j += nt - 1)
            inner_range(U0 + ou[j] * (1.0f / 65536.0f), V0 + ov[j] * (1.0f / 65536.0f), DU, DV, (float)size, &xa, &xb);
        ia = xa > 0 ? (int)xa + 1 : 0;
        ib = xb < DG_W ? (int)xb - 1 : DG_W;
        if (ib > DG_W) ib = DG_W;
        if (ia < 0) ia = 0;
        // Endpunkte in Festkomma prüfen (Rundung), notfalls einengen
        while (ia < ib) {
            bool ok = true;
            for (int j = 0; j < nt && ok; j += nt - 1) {
                int32_t ua = u + du * ia + ou[j], va = v + dv * ia + ov[j];
                int32_t ub = u + du * (ib - 1) + ou[j], vb = v + dv * (ib - 1) + ov[j];
                if ((uint32_t)(ua >> 16) >= lim16 || (uint32_t)(va >> 16) >= lim16) { ia++; ok = false; }
                else if ((uint32_t)(ub >> 16) >= lim16 || (uint32_t)(vb >> 16) >= lim16) { ib--; ok = false; }
            }
            if (ok) break;
        }
        if (ia >= ib) ia = ib = DG_W;
    }
    // innen: ohne Prüfung (die Maske ist dort wirkungslos, bei wiederholter Karte ist sie der Umbruch)
#define TAP(j) pal[t[(((uint32_t)((v + ov[j]) >> 16) & m) << wb) | ((uint32_t)((u + ou[j]) >> 16) & m)]]
#define TAPC(j) chk_tap(t, wb, lim16, u + ou[j], v + ov[j], l, pal)
    int x = 0;
    for (; x < ia; x++, u += du, v += dv)
        d[x] = nt == 2 ? avg2(TAPC(0), TAPC(1)) : avg2(avg2(TAPC(0), TAPC(1)), avg2(TAPC(2), TAPC(3)));
    if (nt == 2)
        for (; x < ib; x++, u += du, v += dv) d[x] = avg2(TAP(0), TAP(1));
    else
        for (; x < ib; x++, u += du, v += dv) d[x] = avg2(avg2(TAP(0), TAP(1)), avg2(TAP(2), TAP(3)));
    for (; x < DG_W; x++, u += du, v += dv)
        d[x] = nt == 2 ? avg2(TAPC(0), TAPC(1)) : avg2(avg2(TAPC(0), TAPC(1)), avg2(TAPC(2), TAPC(3)));
#undef TAP
#undef TAPC
}

static void floor_row(int y, uint32_t *d) {
    float dy = y + 0.5f - C.hz;
    float z = C.h * C.F / dy;
    if (z > C.dist) { for (int x = 0; x < DG_W; x++) d[x] = C.fog; return; }
    float k = z / C.F;                       // Welteinheiten pro Pixel
    float kt = k / M.scale;                  // Texel pro Pixel
    int l = 0;
    while (l < M.levels - 1 && kt > 1.5f) { kt *= 0.5f; l++; }
    // Längs der Blickrichtung überdeckt eine Zeile dz = z²/(h·F) – bei flachem Blick ein Vielfaches des
    // Pixels quer. Mit einer Abtastung pro Pixel überspringt die Zeile dann Texel; wandert die Kamera,
    // springen Bordsteine, Fugen und Mittelstreifen als Moiré. Darum, sobald eine Zeile mehr als 1,5
    // Texel der Stufe überdeckt, 2 bzw. 4 Abtastungen längs über die Zeilentiefe (gemittelt) und eine
    // gröbere Stufe, bis 4 Abtastungen die Tiefe lückenlos abdecken.
    const float alt = z * z / (C.h * C.F * M.scale);   // Texel (Stufe 0) pro Zeile längs
    int nt = alt <= 1.5f * (float)(1 << l) ? 1 : alt <= 3.0f * (float)(1 << l) ? 2 : 4;
    while (l < M.levels - 1 && alt > 6.0f * (float)(1 << l)) l++;
    float inv = 1.0f / (M.scale * (float)(1 << l));
    // Pixelmitte der linken Spalte
    float lx = C.x + C.ca * z + C.sa * (DG_W * 0.5f - 0.5f) * k;
    float ly = C.y + C.sa * z - C.ca * (DG_W * 0.5f - 0.5f) * k;
    float U0 = lx * inv, V0 = ly * inv, DU = -C.sa * k * inv, DV = C.ca * k * inv;
    int32_t u = (int32_t)floorf(U0 * 65536.0f), v = (int32_t)floorf(V0 * 65536.0f);
    int32_t du = (int32_t)(DU * 65536.0f), dv = (int32_t)(DV * 65536.0f);
    int f = fog_of(z);
    const uint32_t *pal = fogpal[(f * (FOGN - 1) + 128) >> 8];
    if (nt > 1) {
        // Versatz der Abtastungen: gleichmäßig über die Zeilentiefe, entlang der Blickrichtung
        int32_t ou[4], ov[4];
        const float dzt = z * z / (C.h * C.F) * inv;   // Zeilentiefe in Texeln der Stufe l
        for (int j = 0; j < nt; j++) {
            float o = dzt * ((j + 0.5f) / nt - 0.5f) * 65536.0f;
            ou[j] = (int32_t)(o * C.ca); ov[j] = (int32_t)(o * C.sa);
        }
        floor_taps(d, pal, l, u, v, du, dv, U0, V0, DU, DV, ou, ov, nt);
        return;
    }
    const uint8_t *t = M.tex[l];
    const int wb = M.wb - l;
    const int32_t size = (M.w >> l);
    if (M.wrap) {
        const uint32_t m = (uint32_t)size - 1;
        for (int x = 0; x < DG_W; x++, u += du, v += dv)
            d[x] = pal[t[(((uint32_t)(v >> 16) & m) << wb) | ((uint32_t)(u >> 16) & m)]];
        return;
    }
    // Bereich innerhalb der Karte: [xa, xb) ohne Prüfung
    float xa = 0, xb = DG_W;
    inner_range(U0, V0, DU, DV, (float)size, &xa, &xb);
    int ia = xa > 0 ? (int)xa + 1 : 0, ib = xb < DG_W ? (int)xb - 1 : DG_W;
    if (ib > DG_W) ib = DG_W;
    if (ia < 0) ia = 0;
    // Endpunkte in Festkomma prüfen (Rundung), notfalls einengen
    const uint32_t lim16 = (uint32_t)size;
    while (ia < ib) {
        int32_t ua = u + du * ia, va = v + dv * ia, ub = u + du * (ib - 1), vb = v + dv * (ib - 1);
        bool ok_a = (uint32_t)(ua >> 16) < lim16 && (uint32_t)(va >> 16) < lim16;
        bool ok_b = (uint32_t)(ub >> 16) < lim16 && (uint32_t)(vb >> 16) < lim16;
        if (ok_a && ok_b) break;
        if (!ok_a) ia++;
        if (!ok_b) ib--;
    }
    if (ia >= ib) ia = ib = DG_W;
    int x = 0;
    for (; x < ia; x++, u += du, v += dv) {
        uint32_t tx = (uint32_t)(u >> 16), ty = (uint32_t)(v >> 16);
        d[x] = pal[(tx | ty) < lim16 ? t[(ty << wb) | tx] : outside_px(u, v, l)];
    }
    if (fabsf(DU) + fabsf(DV) < 0.3f) {
        // Nahbereich: ein Texel ist ≥ 3 Pixel breit -> Pixelpaare aus einer Abtastung (Kante höchstens 1 px versetzt)
        int32_t du2 = du * 2, dv2 = dv * 2;
        int32_t uc = u + du / 2, vc = v + dv / 2;  // Mitte des Paars
        for (; x + 1 < ib; x += 2, uc += du2, vc += dv2) {
            uint32_t c = pal[t[((uint32_t)(vc >> 16) << wb) | (uint32_t)(uc >> 16)]];
            d[x] = c; d[x + 1] = c;
        }
        u = uc - du / 2; v = vc - dv / 2;
    }
    for (; x < ib; x++, u += du, v += dv) d[x] = pal[t[((uint32_t)(v >> 16) << wb) | (uint32_t)(u >> 16)]];
    for (; x < DG_W; x++, u += du, v += dv) {
        uint32_t tx = (uint32_t)(u >> 16), ty = (uint32_t)(v >> 16);
        d[x] = pal[(tx | ty) < lim16 ? t[(ty << wb) | tx] : outside_px(u, v, l)];
    }
}

// --- Boden in Echtfarbe (M.tc) ------------------------------------------------------------
// a·(256−t) + b·t, t = 0..256
static inline uint32_t lerp8(uint32_t a, uint32_t b, uint32_t t) {
    uint32_t k = 256 - t;
    return ((((a & 0xFF00FFu) * k + (b & 0xFF00FFu) * t) >> 8) & 0xFF00FFu) |
           ((((a & 0x00FF00u) * k + (b & 0x00FF00u) * t) >> 8) & 0x00FF00u);
}

static inline uint32_t tc_texel(int l, int32_t tx, int32_t ty) {
    const int32_t size = M.w >> l;
    if (M.wrap) { tx &= size - 1; ty &= size - 1; }
    else if ((uint32_t)tx >= (uint32_t)size || (uint32_t)ty >= (uint32_t)size) {
        if (M.otb && M.cotile) {  // Füllkachel in Texeln der Stufe 0
            int m = (1 << M.otb) - 1;
            return M.cotile[((((uint32_t)ty << l) & (uint32_t)m) << M.otb) | (((uint32_t)tx << l) & (uint32_t)m)];
        }
        return M.ocolc;
    }
    return M.ctex[l][((uint32_t)ty << (M.wb - l)) + (uint32_t)tx];
}

// bilinear mit Randprüfung; (u, v) 16.16, schon um ein halbes Texel zurückgesetzt (Texelmitte)
static inline uint32_t tc_bilin_chk(int l, int32_t u, int32_t v) {
    int32_t tx = u >> 16, ty = v >> 16;
    uint32_t fx = (uint32_t)(u >> 8) & 255, fy = (uint32_t)(v >> 8) & 255;
    return lerp8(lerp8(tc_texel(l, tx, ty), tc_texel(l, tx + 1, ty), fx),
                 lerp8(tc_texel(l, tx, ty + 1), tc_texel(l, tx + 1, ty + 1), fx), fy);
}

// bilinear ohne Prüfung (tx, ty ∈ [0, size−2] bzw. wiederholte Karte)
static inline uint32_t tc_bilin(const uint32_t *t, int wb, uint32_t m, int32_t u, int32_t v) {
    uint32_t tx = (uint32_t)(u >> 16) & m, ty = (uint32_t)(v >> 16) & m;
    uint32_t tx1 = (tx + 1) & m, ty1 = (ty + 1) & m;
    uint32_t fx = (uint32_t)(u >> 8) & 255, fy = (uint32_t)(v >> 8) & 255;
    const uint32_t *r0 = t + (ty << wb), *r1 = t + (ty1 << wb);
    return lerp8(lerp8(r0[tx], r0[tx1], fx), lerp8(r1[tx], r1[tx1], fx), fy);
}

static void floor_row_tc(int y, uint32_t *d) {
    float dy = y + 0.5f - C.hz;
    float z = C.h * C.F / dy;
    if (z > C.dist) { for (int x = 0; x < DG_W; x++) d[x] = C.fog; return; }
    float k = z / C.F;                        // Welteinheiten pro Pixel (quer)
    float kt = k / M.scale;                   // Texel (Stufe 0) pro Pixel quer
    float alt = z * z / (C.h * C.F * M.scale);   // Texel (Stufe 0) pro Zeile längs
    // Stufe: quer höchstens 1 Texel je Pixel (bilinear deckt dann lückenlos ab), längs höchstens 4 Abtastungen
    int l = 0;
    while (l < M.levels - 1 && (kt > 1.0f || alt > 2.4f)) { kt *= 0.5f; alt *= 0.5f; l++; }
    int nt = alt <= 1.2f ? 1 : 2;             // längs höchstens 2 bilineare Abtastungen (Kosten), sonst gröbere Stufe
    float inv = 1.0f / (M.scale * (float)(1 << l));
    float lx = C.x + C.ca * z + C.sa * (DG_W * 0.5f - 0.5f) * k;
    float ly = C.y + C.sa * z - C.ca * (DG_W * 0.5f - 0.5f) * k;
    float U0 = lx * inv - 0.5f, V0 = ly * inv - 0.5f, DU = -C.sa * k * inv, DV = C.ca * k * inv;
    int32_t u = (int32_t)floorf(U0 * 65536.0f), v = (int32_t)floorf(V0 * 65536.0f);
    int32_t du = (int32_t)(DU * 65536.0f), dv = (int32_t)(DV * 65536.0f);
    int32_t ou[4] = {0}, ov[4] = {0};
    if (nt > 1)
        for (int j = 0; j < nt; j++) {
            float o = alt * ((j + 0.5f) / nt - 0.5f) * 65536.0f;
            ou[j] = (int32_t)(o * C.ca); ov[j] = (int32_t)(o * C.sa);
        }
    const uint32_t *t = M.ctex[l];
    const int wb = M.wb - l;
    const int32_t size = M.w >> l;
    const uint32_t m = (uint32_t)size - 1;
    // Innenbereich: alle Abtastungen samt rechtem/unterem Nachbartexel in der Karte
    int ia = 0, ib = DG_W;
    if (!M.wrap) {
        float xa = 0, xb = DG_W;
        for (int j = 0; j < nt; j += (nt > 1 ? nt - 1 : 1))
            inner_range(U0 + ou[j] * (1.0f / 65536.0f), V0 + ov[j] * (1.0f / 65536.0f), DU, DV, (float)(size - 1), &xa, &xb);
        ia = xa > 0 ? (int)xa + 1 : 0;
        ib = xb < DG_W ? (int)xb - 1 : DG_W;
        if (ib > DG_W) ib = DG_W;
        if (ia < 0) ia = 0;
        const uint32_t lim = (uint32_t)size - 1;
        while (ia < ib) {
            bool ok = true;
            for (int j = 0; j < nt && ok; j += (nt > 1 ? nt - 1 : 1)) {
                int32_t ua = u + du * ia + ou[j], va = v + dv * ia + ov[j];
                int32_t ub = u + du * (ib - 1) + ou[j], vb = v + dv * (ib - 1) + ov[j];
                if ((uint32_t)(ua >> 16) >= lim || (uint32_t)(va >> 16) >= lim) { ia++; ok = false; }
                else if ((uint32_t)(ub >> 16) >= lim || (uint32_t)(vb >> 16) >= lim) { ib--; ok = false; }
            }
            if (ok) break;
        }
        if (ia >= ib) ia = ib = DG_W;
    }
    const int f = fog_of(z);
    const uint32_t fogc = C.fog;
#define TCC(j) tc_bilin_chk(l, u + ou[j], v + ov[j])
#define TCF(j) tc_bilin(t, wb, m, u + ou[j], v + ov[j])
#define TC_SAMPLE(S) (nt == 1 ? S(0) : nt == 2 ? avg2(S(0), S(1)) : avg2(avg2(S(0), S(1)), avg2(S(2), S(3))))
    int x = 0;
    for (; x < ia; x++, u += du, v += dv) d[x] = TC_SAMPLE(TCC);
    for (; x < ib; x++, u += du, v += dv) d[x] = TC_SAMPLE(TCF);
    for (; x < DG_W; x++, u += du, v += dv) d[x] = TC_SAMPLE(TCC);
#undef TCC
#undef TCF
#undef TC_SAMPLE
    if (f > 0) for (x = 0; x < DG_W; x++) d[x] = fogmix(d[x], f, fogc);
}

typedef struct { int ya, yb; } band;
static void rows_job(void *arg) {
    const band *b = arg;
    int fy = (int)ceilf(C.hz - 0.5f);  // erste Zeile mit dy > 0
    for (int y = b->ya; y < b->yb; y++) {
        uint32_t *d = dg_fb + y * DG_W;
        if (y < fy || !M.w) sky_row(y, d);
        else if (M.tc) floor_row_tc(y, d);
        else floor_row(y, d);
    }
}

// Echtfarbe: Zeilen in Stücken auf alle Kerne (dg_par_for), Bodenzeilen kosten hier deutlich mehr als Himmel
typedef struct { int y0, y1, n; } rows_ctx;
static void rows_chunk(int i, void *ctx) {
    const rows_ctx *c = ctx;
    int h = c->y1 - c->y0;
    band b = {c->y0 + h * i / c->n, c->y0 + h * (i + 1) / c->n};
    rows_job(&b);
}

// --- Billboards --------------------------------------------------------------------------
static void to_cam(float x, float y, float *f, float *r) {
    float dx = x - C.x, dy = y - C.y;
    *f = dx * C.ca + dy * C.sa;
    *r = -dx * C.sa + dy * C.ca;
}

static void draw_shadow(const m7_spr *s, float f, float r) {
    float k = C.F / f;
    float rx = s->shadow * 0.5f * k, ry = rx * C.h / f;
    if (rx < 1.0f || rx > 200.0f * MK) return;
    float cx = DG_W * 0.5f + r * k, cy = C.hz + C.h * k;
    int a = 110 * (256 - fog_of(f)) >> 8;
    if (s->alpha < 255) a = a * s->alpha / 255;
    if (a <= 4) return;
    int y0 = clampi((int)ceilf(cy - ry - 0.5f), C.y0, C.y1), y1 = clampi((int)ceilf(cy + ry - 0.5f), C.y0, C.y1);
    for (int y = y0; y < y1; y++) {
        float t = (y + 0.5f - cy) / ry;
        float w = rx * sqrtf(fmaxf(0.0f, 1.0f - t * t));
        int x0 = clampi((int)ceilf(cx - w - 0.5f), 0, DG_W), x1 = clampi((int)ceilf(cx + w - 0.5f), 0, DG_W);
        uint32_t *d = dg_fb + y * DG_W;
        for (int x = x0; x < x1; x++) d[x] = fogmix(d[x], a, 0x2a1438);  // abdunkeln mit einem Hauch Pflaume
    }
}

// Verkleinerte Fassungen eines Billboards: je Stufe halbe Größe, Mittel aus 2×2 (Farbe nach Alpha
// gewichtet, Alpha gemittelt -> weiche Ränder). Beim ersten Bedarf gebaut und behalten. Ohne sie liest
// ein ferner Baum nur jeden n-ten Pixel, und beim Fahren funkeln Stamm, Umriss und Blüten.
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
                uint32_t r = 0, g = 0, b = 0, a = 0;
                for (int j = 0; j < 4; j++) {
                    int sx = 2 * x + (j & 1), sy = 2 * y + (j >> 1);
                    if (sx >= p->w) sx = p->w - 1;
                    if (sy >= p->h) sy = p->h - 1;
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

static void draw_sprite(const m7_spr *s0, float f, float r) {
    const m7_spr *s = s0;
    m7_spr tmp;
    const dg_image *img = s->img;
    {   // stark verkleinert (mehr als 1,5 Bildpixel je Bildschirmpixel): vorgefilterte Fassung nehmen
        float ratio = img->h * f / (s->size * C.F);
        int l = 0;
        while (ratio > 1.5f && l < SPR_MIPS) { ratio *= 0.5f; l++; }
        const dg_image *mi = l ? spr_level(img, l) : img;
        if (mi != img) {
            tmp = *s0;
            tmp.piv = s0->piv * mi->h / img->h;
            tmp.img = mi;
            s = &tmp;
            img = mi;
        }
    }
    float k = C.F / f;
    float sh = s->size * k, sw = sh * img->w / img->h;
    if (sh < 0.75f || sh > 400.0f * MK) return;
    float cx = DG_W * 0.5f + r * k;
    float bottom = C.hz + (C.h - s->z) * k;
    float left = cx - sw * 0.5f, top = bottom - s->piv * sh / img->h;
    bottom = top + sh;
    int x0 = clampi((int)ceilf(left - 0.5f), 0, DG_W), x1 = clampi((int)ceilf(left + sw - 0.5f), 0, DG_W);
    int y0 = clampi((int)ceilf(top - 0.5f), C.y0, C.y1), y1 = clampi((int)ceilf(bottom - 0.5f), C.y0, C.y1);
    if (x0 >= x1 || y0 >= y1) return;
    int fog = s->bright ? 0 : fog_of(f);
    if (fog >= 256 && !s->add) fog = 255;
    int ga = clampi(s->alpha, 0, 255);
    ga += ga >> 7;
    // Spalten -> Bildspalte einmal pro Sprite vorab (gespiegelt oder nicht), dann pro Zeile nur Nachschlagen
    static int16_t colmap[DG_W];
    float ku = img->w / sw;
    for (int x = x0; x < x1; x++) {
        int tu = (int)((x + 0.5f - left) * ku);
        if (tu >= img->w) tu = img->w - 1;
        if (tu < 0) tu = 0;
        colmap[x] = (int16_t)(s->flip ? img->w - 1 - tu : tu);
    }
    const int tint = s->tintamt;
    const uint32_t tc = s->tint;
    if (M.tc && sh > img->h * 1.15f && img->w > 1 && img->h > 1) {
        // Echtfarb-Karte, Billboard vergrößert: bilinear mit vormultipliziertem Alpha (weich statt Klötzchen)
        const float kv = img->h / sh;
        for (int y = y0; y < y1; y++) {
            float fv = (y + 0.5f - top) * kv - 0.5f;
            if (fv < 0) fv = 0;
            if (fv > img->h - 1.001f) fv = img->h - 1.001f;
            int tv = (int)fv;
            uint32_t wy = (uint32_t)((fv - tv) * 256.0f);
            const uint32_t *r0 = img->px + tv * img->w, *r1 = r0 + img->w;
            uint32_t *d = dg_fb + y * DG_W;
            for (int x = x0; x < x1; x++) {
                float fu = (x + 0.5f - left) * ku - 0.5f;
                if (s->flip) fu = img->w - 1 - fu;
                if (fu < 0) fu = 0;
                if (fu > img->w - 1.001f) fu = img->w - 1.001f;
                int tu = (int)fu;
                uint32_t wx = (uint32_t)((fu - tu) * 256.0f);
                uint32_t q[4] = {r0[tu], r0[tu + 1], r1[tu], r1[tu + 1]};
                uint32_t w4[4] = {(256 - wx) * (256 - wy), wx * (256 - wy), (256 - wx) * wy, wx * wy};
                uint32_t A = 0, R = 0, G = 0, B = 0;
                for (int j = 0; j < 4; j++) {
                    uint32_t a = q[j] >> 24;
                    if (!a) continue;
                    uint32_t wa = (w4[j] >> 8) * a;   // ≤ 256·255
                    A += wa; R += (q[j] >> 16 & 255) * wa >> 8; G += (q[j] >> 8 & 255) * wa >> 8; B += (q[j] & 255) * wa >> 8;
                }
                uint32_t a = A >> 8;                  // 0..255
                if (a < 8) continue;
                uint32_t c = ((R << 8) / A) << 16 | ((G << 8) / A) << 8 | ((B << 8) / A);
                if (tint) c = fogmix(c, tint, tc);
                if (fog) c = fogmix(c, fog, C.fog);
                int aa = (int)(a + (a >> 7)) * ga >> 8;
                uint32_t o = d[x];
                if (s->add) {
                    if (fog) aa = aa * (256 - fog) >> 8;
                    uint32_t rr = (o >> 16 & 255) + ((c >> 16 & 255) * (uint32_t)aa >> 8);
                    uint32_t gg = (o >> 8 & 255) + ((c >> 8 & 255) * (uint32_t)aa >> 8);
                    uint32_t bb = (o & 255) + ((c & 255) * (uint32_t)aa >> 8);
                    d[x] = (rr > 255 ? 255 : rr) << 16 | (gg > 255 ? 255 : gg) << 8 | (bb > 255 ? 255 : bb);
                } else d[x] = aa >= 256 ? c : fogmix(c, 256 - aa, o);
            }
        }
        return;
    }
    const bool plain = !fog && !tint && ga >= 256 && !s->add;
    for (int y = y0; y < y1; y++) {
        int tv = clampi((int)((y + 0.5f - top) * img->h / sh), 0, img->h - 1);
        const uint32_t *src = img->px + tv * img->w;
        uint32_t *d = dg_fb + y * DG_W;
        if (plain) {  // häufigster Fall: deckend, ohne Nebel/Tönung -> nur Alpha-Test und Kopie
            for (int x = x0; x < x1; x++) {
                uint32_t t = src[colmap[x]];
                uint32_t a = t >> 24;
                if (a >= 248) d[x] = t & 0xFFFFFF;
                else if (a >= 8) d[x] = fogmix(t & 0xFFFFFF, 256 - (int)(a + (a >> 7)), d[x]);
            }
            continue;
        }
        for (int x = x0; x < x1; x++) {
            uint32_t t = src[colmap[x]];
            uint32_t a = t >> 24;
            if (a < 8) continue;
            uint32_t c = t & 0xFFFFFF;
            if (tint) c = fogmix(c, tint, tc);
            if (fog) c = fogmix(c, fog, C.fog);
            int aa = (int)(a + (a >> 7)) * ga >> 8;
            uint32_t o = d[x];
            if (s->add) {
                if (fog) aa = aa * (256 - fog) >> 8;
                uint32_t rr = (o >> 16 & 255) + ((c >> 16 & 255) * (uint32_t)aa >> 8);
                uint32_t gg = (o >> 8 & 255) + ((c >> 8 & 255) * (uint32_t)aa >> 8);
                uint32_t bb = (o & 255) + ((c & 255) * (uint32_t)aa >> 8);
                d[x] = (rr > 255 ? 255 : rr) << 16 | (gg > 255 ? 255 : gg) << 8 | (bb > 255 ? 255 : bb);
            } else if (aa >= 256) {
                d[x] = c;
            } else {
                d[x] = fogmix(c, 256 - aa, o);
            }
        }
    }
}

typedef struct { float f, r; const m7_spr *s; } order;
static int cmp_far_first(const void *a, const void *b) {
    float da = ((const order *)a)->f, db = ((const order *)b)->f;
    return da < db ? 1 : da > db ? -1 : 0;
}

static order ord[MAX_SPR + MAX_PROPS];

// Sichtbare Billboards (Deko + m7.sprite) nach Tiefe, fern zuerst -> Anzahl in ord
static int sort_sprites(void) {
    int n = 0;
    for (int pass = 0; pass < 2; pass++) {
        const m7_spr *arr = pass ? SPR : PROPS;
        int cnt = pass ? n_spr : n_props;
        for (int i = 0; i < cnt; i++) {
            float f, r;
            to_cam(arr[i].x, arr[i].y, &f, &r);
            if (f < C.near || f > C.dist) continue;
            if (fabsf(r) > f * (DG_W * 0.5f + 60.0f * MK) / C.F + arr[i].size) continue;  // seitlich außer Sicht
            ord[n].f = f; ord[n].r = r; ord[n].s = &arr[i]; n++;
        }
    }
    qsort(ord, (size_t)n, sizeof ord[0], cmp_far_first);
    return n;
}

// Kamera für g3d (Modelle zwischen den Billboards, g3d.project)
static g3d_cam m7_gcam(void) {
    g3d_cam gc = {.kind = G3D_M7, .cx = DG_W * 0.5f, .hz = C.hz, .focal = C.F, .cone = DG_W * 0.5f / C.F, .near = 0.3f,
                  .far = C.dist, .ox = C.x, .oy = C.y, .oz = C.h, .ax = {C.ca, -C.sa, 0}, .ay = {C.sa, C.ca, 0},
                  .az = {0, 0, 1}, .ground = 0, .zk = 60000.0f / C.dist, .gh = C.h, .fogstart = C.fogstart,
                  .fogk = C.fogk, .fogmax256 = 256, .fog = C.fog, .daylight = 0xFFFFFF, .fb = dg_fb, .stride = DG_W,
                  .y0 = C.y0, .y1 = C.y1};
    return gc;
}

static void flush_sprites(void) {
    int n = sort_sprites();
    for (int j = 0; j < n; j++) if (ord[j].s->shadow > 0) draw_shadow(ord[j].s, ord[j].f, ord[j].r);
    // g3d-Modelle (g3d.draw) nach Tiefe zwischen die Billboards; der Boden verdeckt, was darunter liegt (Splitter)
    g3d_cam gc = m7_gcam();
    const bool g3 = g3d_begin(&gc);
    for (int j = 0; j < n; j++) {
        if (g3) g3d_until(ord[j].f);
        draw_sprite(ord[j].s, ord[j].f, ord[j].r);
    }
    g3d_end();
    n_spr = 0;
}

// --- GPU-2D (dg_g2d) -----------------------------------------------------------------------------
// Nur für Spiele mit aktivem GPU-2D-Weg. Entscheidet vor jedem Zeichnen, ob m7.render auf der GPU läuft; sonst bleibt der
// CPU-Weg (in einer CPU-Ebene des Wrappers). Für alle anderen Spiele wird hier nichts aufgerufen (g2d_enabled() ist falsch).
static bool g2d_native(void) {
    if (!g2d_enabled() || !M.w || M.otb || C.y0 != 0 || C.y1 != DG_H) return false;
    if (n_spr || n_props) {   // g3d-Modelle zwischen den Billboards zeichnet nur die CPU
        g3d_cam gc = m7_gcam();
        if (g3d_begin(&gc)) return false;
    }
    return g2d_take_native();
}

// Karte als GL-Textur: Stufe 0 (Echtfarbe bzw. Palette aufgelöst), Mipmaps von der GPU, trilinear + anisotrop
static bool floor_texture(void) {
    if (floor_gl) return true;
    size_t n = (size_t)M.w * M.h;
    uint8_t *buf = malloc(n * 4);
    if (!buf) return false;
    for (size_t i = 0; i < n; i++) {
        uint32_t c = M.tc ? M.ctex[0][i] : M.pal[M.tex[0][i]];
        buf[4 * i] = (uint8_t)(c >> 16); buf[4 * i + 1] = (uint8_t)(c >> 8); buf[4 * i + 2] = (uint8_t)c; buf[4 * i + 3] = 255;
    }
    GLuint t = 0;
    dg_gl.glGenTextures(1, &t);
    dg_gl.glBindTexture(GL_TEXTURE_2D, t);
    dg_gl.glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
    dg_gl.glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);
    dg_gl.glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, M.w, M.h, 0, GL_RGBA, GL_UNSIGNED_BYTE, buf);
    g2d_tex_mips(M.w, M.h, buf);   // auf der CPU (glGenerateMipmap ist auf Panfrost sehr langsam)
    free(buf);
    dg_gl.glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR_MIPMAP_LINEAR);
    dg_gl.glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    GLint wrap = M.wrap ? GL_REPEAT : GL_CLAMP_TO_EDGE;
    dg_gl.glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, wrap);
    dg_gl.glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, wrap);
    if (dg_gpu_max_aniso() > 1) dg_gl.glTexParameterf(GL_TEXTURE_2D, GL_TEXTURE_MAX_ANISOTROPY_EXT, dg_gpu_max_aniso() < 4 ? dg_gpu_max_aniso() : 4);
    floor_gl = t;
    dg_log("m7: Karte als GPU-Textur %dx%d (%s, Mipmaps)", M.w, M.h, M.tc ? "Echtfarbe" : "Palette");
    return true;
}

// Senkrechter Verlauf von (ya, a) nach (yb, b), beschnitten auf [lo, hi)
static void vgrad_clip(float ya, float a, float yb, float b, float lo, float hi, uint32_t col) {
    float y0 = fmaxf(ya, lo), y1 = fminf(yb, hi);
    if (y1 <= y0 || yb <= ya) return;
    float a0 = a + (b - a) * (y0 - ya) / (yb - ya), a1 = a + (b - a) * (y1 - ya) / (yb - ya);
    g2d_vgrad(0, y0, (float)DG_W, y1, col, (int)(a0 + 0.5f), (int)(a1 + 0.5f));
}

// Panorama img (Cache-Maße: sk-fach), Unterkante auf Zeile base, waagerecht wiederholt ab Versatz off, Zeilen [lo, hi)
static void sky_band_g2d(const dg_image *img, int off, int base, float lo, float hi, uint32_t tint, int tintamt) {
    const int sk = sky_scale(img), w = img->w * sk, h = img->h * sk;
    float ya = fmaxf((float)(base - h), lo), yb = fminf((float)base, hi);
    g2d_texref t;
    if (ya >= yb || !g2d_image_ref(img, img_k(img) > 1, &t)) return;
    g2d_paint p = G2D_PAINT_DEFAULT;
    p.tint = tint; p.tintamt = tintamt;
    float v0 = (ya - (base - h)) / sk, v1 = (yb - (base - h)) / sk;
    for (int x = 0, u = off; x < DG_W; u = 0) {
        int n = w - u < DG_W - x ? w - u : DG_W - x;
        float u0 = (float)u / sk, u1 = (float)(u + n) / sk;
        const float xy[8] = {(float)x, ya, (float)(x + n), ya, (float)(x + n), yb, (float)x, yb};
        const float uv[8] = {u0, v0, u1, v0, u1, v1, u0, v1};
        g2d_quad(&t, xy, uv, &p);
        x += n;
    }
}

// Billboard wie draw_sprite (gleiche Größe, Lage, Mip-Stufe, Tönung, Nebel), als ein Viereck
static void sprite_g2d(const m7_spr *s, float f, float r) {
    const dg_image *img = s->img;
    float piv = s->piv;
    {
        float ratio = img->h * f / (s->size * C.F);
        int l = 0;
        while (ratio > 1.5f && l < SPR_MIPS) { ratio *= 0.5f; l++; }
        const dg_image *mi = l ? spr_level(img, l) : img;
        if (mi != img) { piv = s->piv * mi->h / img->h; img = mi; }
    }
    float k = C.F / f;
    float sh = s->size * k, sw = sh * img->w / img->h;
    if (sh < 0.75f || sh > 400.0f * MK) return;
    float cx = DG_W * 0.5f + r * k;
    float bottom = C.hz + (C.h - s->z) * k;
    float left = cx - sw * 0.5f, top = bottom - piv * sh / img->h;
    if (left >= DG_W || left + sw <= 0 || top >= DG_H || top + sh <= 0) return;
    int fog = s->bright ? 0 : fog_of(f);
    if (fog >= 256 && !s->add) fog = 255;
    g2d_sprite_opt o = {.ax = s->flip ? (float)img->w : 0, .ay = 0, .sx = sw / img->w, .sy = sh / img->h, .flip = s->flip,
                        .linear = M.tc || gfx_smooth_default, .paint = G2D_PAINT_DEFAULT};
    int ga = clampi(s->alpha, 0, 255);
    if (s->add) { o.paint.mode = DG_BLEND_ADD; if (fog) ga = ga * (256 - fog) >> 8; }
    o.paint.alpha = ga;
    // Tönung und Nebel in einer Mischung: mix(mix(c, T, ta), F, f) = mix(c, T', A)
    float ta = s->tintamt / 256.0f, fo = fog / 256.0f, A = 1 - (1 - ta) * (1 - fo);
    if (A > 0.002f) {
        uint32_t T = s->tint, F = C.fog, out = 0;
        for (int sft = 0; sft <= 16; sft += 8) {
            float c = (((T >> sft) & 255) * ta * (1 - fo) + ((F >> sft) & 255) * fo) / A;
            out |= (uint32_t)clampi((int)(c + 0.5f), 0, 255) << sft;
        }
        o.paint.tint = out;
        o.paint.tintamt = clampi((int)(A * 256 + 0.5f), 0, 256);
    }
    g2d_sprite(img, left, top, &o);
}

static void render_g2d(void) {
    const float W = (float)DG_W, y0 = (float)C.y0, y1 = (float)C.y1;
    const float fy = (float)clampi((int)ceilf(C.hz - 0.5f), C.y0, C.y1);   // erste Bodenzeile (wie rows_job)
    // 1. Himmel
    if (fy > y0) {
        if (S.sky && SC1.px) {
            const int h1 = S.sky->h * sky_scale(S.sky);
            float ptop = (float)(S.base1 - h1);
            if (ptop > y0) g2d_rect(0, y0, W, fminf(ptop, fy) - y0, S.top, 255, DG_BLEND_ALPHA);
            sky_band_g2d(S.sky, S.off1, S.base1, y0, fy, 0, 0);
            if ((float)S.base1 < fy) g2d_rect(0, fmaxf((float)S.base1, y0), W, fy - fmaxf((float)S.base1, y0), C.fog, 255, DG_BLEND_ALPHA);
        } else {   // Verlauf: oben S.top, zum Horizont hin Nebel (t = (hz − y) / 110 Grundpixel)
            g2d_rect(0, y0, W, fy - y0, S.top, 255, DG_BLEND_ALPHA);
            vgrad_clip(C.hz - 110.0f * MK + 0.5f, 0, C.hz + 0.5f, 255, y0, fy, C.fog);
        }
        if (S.sky2 && SC2.px) sky_band_g2d(S.sky2, S.off2, S.base2, y0, fy, C.fog, S.sky2fog);
        if (S.haze > 0) vgrad_clip(C.hz - S.haze, 0, C.hz, 200.0f * 255 / 256, y0, fy, C.fog);
    }
    // 2. Boden: Nebelband bis zur Sichtweite, dann ein perspektivisches Viereck bis unten
    if (fy < y1) {
        float yt = C.hz + C.h * C.F / C.dist;   // Bildzeile (Pixelmitte), auf der z = Sichtweite
        if (yt < fy) yt = fy;
        if (yt > y1) yt = y1;
        if (yt > fy) g2d_rect(0, fy, W, yt - fy, C.fog, 255, DG_BLEND_ALPHA);
        if (yt < y1 && floor_texture()) {
            float xy[8], st[8], q[4];
            for (int i = 0; i < 4; i++) {
                float xc = (i == 1 || i == 2) ? W : 0, yc = i < 2 ? yt : y1;
                float z = C.h * C.F / fmaxf(yc - C.hz, 1e-3f), kk = z / C.F;
                float wx = C.x + C.ca * z - C.sa * kk * (xc - W * 0.5f), wy = C.y + C.sa * z + C.ca * kk * (xc - W * 0.5f);
                xy[2 * i] = xc; xy[2 * i + 1] = yc;
                st[2 * i] = wx / (M.scale * M.w); st[2 * i + 1] = wy / (M.scale * M.h);
                q[i] = 1.0f / (z * C.fogk);
            }
            g2d_floor(floor_gl, xy, st, q, C.fogstart * C.fogk, C.fog, !M.wrap, M.tc ? M.ocolc : M.pal[M.ocol]);
        }
    }
    // 3. Schatten, dann Billboards von fern nach nah
    int n = sort_sprites();
    for (int j = 0; j < n; j++) {
        const m7_spr *s = ord[j].s;
        if (s->shadow <= 0) continue;
        float f = ord[j].f, kk = C.F / f, rx = s->shadow * 0.5f * kk, ry = rx * C.h / f;
        if (rx < 1.0f || rx > 200.0f * MK) continue;
        int a = 110 * (256 - fog_of(f)) >> 8;
        if (s->alpha < 255) a = a * s->alpha / 255;
        if (a <= 4) continue;
        g2d_ellipse(DG_W * 0.5f + ord[j].r * kk, C.hz + C.h * kk, rx, ry, 0x2a1438, a * 255 / 256, DG_BLEND_ALPHA);
    }
    g3d_cam gc = m7_gcam();   // Kamera für g3d.project merken (Modelle gibt es hier keine, siehe g2d_native)
    g3d_begin(&gc);
    for (int j = 0; j < n; j++) sprite_g2d(ord[j].s, ord[j].f, ord[j].r);
    g3d_end();
    n_spr = 0;
}

// --- Bild --------------------------------------------------------------------------------
static double last_floor_ms;

typedef struct {
    float x, y, h, ang, fov, pitch, dist, fogstart, near;
    int horizon, y0, hpx, haze, skyoff, sky2off, sky2fog;
    float skyrep, sky2rep;
    uint32_t fog, skytop;
    const dg_image *sky, *sky2;
    bool par;
} m7_view;

static double m7_render(const m7_view *v) {
    double t0 = dg_time_ms();
    int y0 = clampi(v->y0, 0, DG_H), y1 = clampi(v->y0 + v->hpx, 0, DG_H);
    if (y0 >= y1) { n_spr = 0; return 0; }
    float fov = v->fov > 0.3f && v->fov < 2.8f ? v->fov : 1.2f;
    C.F = DG_W * 0.5f / tanf(fov * 0.5f);
    C.ca = cosf(v->ang); C.sa = sinf(v->ang);
    C.x = v->x; C.y = v->y;
    C.h = v->h > 0.5f ? v->h : 0.5f;
    C.hz = y0 + v->horizon + v->pitch;
    C.dist = v->dist > 16 ? (v->dist < 4000 ? v->dist : 4000) : 600;
    C.fogstart = v->fogstart < C.dist ? v->fogstart : C.dist * 0.5f;
    C.fogk = 1.0f / (C.dist - C.fogstart);
    C.fog = v->fog & 0xFFFFFF;
    C.near = v->near > 0.5f ? v->near : 1.5f;
    C.y0 = y0; C.y1 = y1;
    C.valid = true;
    if (M.w) build_fogpal();

    // Himmel: Verschiebung nach Blickwinkel (fern × rep, nah × sky2rep – das ist der SMK-Parallax)
    S.sky = v->sky && v->sky->px ? v->sky : NULL;
    S.sky2 = v->sky2 && v->sky2->px ? v->sky2 : NULL;
    const float TAU = 6.2831853f;
    float a = v->ang / TAU;
    a -= floorf(a);
    if (S.sky) {  // Versatz in Pixeln des Caches (HD: vergrößertes Panorama)
        float rep = v->skyrep > 0 ? v->skyrep : 1;
        int w = S.sky->w * sky_scale(S.sky);
        S.off1 = ((int)floorf(a * w * rep) % w + w) % w;
        S.base1 = (int)floorf(C.hz) + v->skyoff;
    }
    if (S.sky2) {
        float rep = v->sky2rep > 0 ? v->sky2rep : (v->skyrep > 0 ? v->skyrep : 1) * 1.5f;
        int w = S.sky2->w * sky_scale(S.sky2);
        S.off2 = ((int)floorf(a * w * rep) % w + w) % w;
        S.base2 = (int)floorf(C.hz) + v->sky2off;
    }
    S.haze = v->haze;
    S.sky2fog = clampi(v->sky2fog, 0, 256);
    if (S.sky) sky_prep(&SC1, S.sky, false, 0);
    if (S.sky2) sky_prep(&SC2, S.sky2, true, S.sky2fog);
    S.top = v->skytop != 0xFFFFFFFFu ? v->skytop & 0xFFFFFF : (S.sky ? S.sky->px[S.off1 / sky_scale(S.sky)] & 0xFFFFFF : 0x8fd8ff);
    if (g2d_native()) {   // GPU-2D: alles als Vierecke auf der GPU (siehe oben), keine CPU-Ebene
        double tf = dg_time_ms();
        render_g2d();
        last_floor_ms = dg_time_ms() - tf;
        return dg_time_ms() - t0;
    }

    // Zeilen auf zwei Kerne: Bodenzeilen kosten ~3× so viel wie Himmelszeilen
    int fy = clampi((int)ceilf(C.hz - 0.5f), y0, y1);
    float cost_sky = (fy - y0) * 0.35f, cost_floor = (float)(y1 - fy), half = (cost_sky + cost_floor) * 0.5f;
    int split = half <= cost_sky ? y0 + (int)(half / 0.35f) : fy + (int)(half - cost_sky);
    split = clampi(split, y0, y1);
    band top = {y0, split}, bot = {split, y1};
    double tf = dg_time_ms();
    if (M.tc && v->par && y1 - y0 > 32) {
        rows_ctx rc = {y0, y1, (y1 - y0 + 15) / 16};
        dg_par_for(rc.n, rows_chunk, &rc);
    } else if (v->par && y1 - y0 > 32) dg_par_run(rows_job, &bot, &top);
    else { rows_job(&top); rows_job(&bot); }
    last_floor_ms = dg_time_ms() - tf;

    flush_sprites();
    return dg_time_ms() - t0;
}

// --- Lua-API -----------------------------------------------------------------------------
// Bildsuche mit kleinem Cache: kurze Lua-Strings sind interniert, derselbe Name hat meist dieselbe Adresse.
// Treffer werden per strcmp bestätigt (die Adresse könnte nach einer Müllabfuhr neu vergeben sein).
static struct { const char *key; char name[48]; const dg_image *img; } ICACHE[128];
static const dg_image *m7_image(lua_State *L, const char *name) {
    unsigned h = (unsigned)(((uintptr_t)name >> 4) ^ ((uintptr_t)name >> 11)) & 127;
    if (ICACHE[h].key == name && strcmp(ICACHE[h].name, name) == 0) return ICACHE[h].img;
    const dg_image *img = dg_lua_image(L, name);
    if (img && strlen(name) < sizeof ICACHE[h].name) {
        ICACHE[h].key = name;
        strcpy(ICACHE[h].name, name);
        ICACHE[h].img = img;
    }
    return img;
}

static float fnum(lua_State *L, int t, const char *k, float def) {
    lua_getfield(L, t, k);
    float v = lua_isnumber(L, -1) ? (float)lua_tonumber(L, -1) : def;
    lua_pop(L, 1);
    return v;
}
static const dg_image *fimg(lua_State *L, int t, const char *k) {
    lua_getfield(L, t, k);
    const dg_image *img = lua_type(L, -1) == LUA_TSTRING ? dg_lua_image(L, lua_tostring(L, -1)) : NULL;
    lua_pop(L, 1);
    return img;
}

// m7.map{color=, terrain=, scale=1, wrap=false, outside=farbe|bildname, outside_type=, types={{farbe, typ}, ...},
//         truecolor=false (true: Echtfarbe + bilinear; @2x-Farbkarten immer)}
//   -> Weltbreite, Welthöhe (Einheiten)
static int l_map(lua_State *L) {
    luaL_checktype(L, 1, LUA_TTABLE);
    free_map();
    lua_getfield(L, 1, "color");
    const dg_image *col = dg_lua_image(L, luaL_checkstring(L, -1));
    lua_pop(L, 1);
    if (!col) return luaL_error(L, "m7.map: Farbkarte fehlt");
    M.scale = fnum(L, 1, "scale", 1);
    if (!(M.scale > 0.01f && M.scale < 64)) M.scale = 1;
    lua_getfield(L, 1, "wrap"); M.wrap = lua_toboolean(L, -1); lua_pop(L, 1);
    const dg_image *otile = NULL;
    uint32_t ocol = 0x4a9a3a;
    lua_getfield(L, 1, "outside");
    if (lua_type(L, -1) == LUA_TSTRING && lua_tostring(L, -1)[0] != '#') otile = dg_lua_image(L, lua_tostring(L, -1));
    else if (!lua_isnil(L, -1)) ocol = dg_lua_color(L, lua_gettop(L));
    lua_pop(L, 1);
    double t0 = dg_time_ms();
    lua_getfield(L, 1, "truecolor");
    bool tc = lua_toboolean(L, -1) || img_k(col) > 1;   // gemalte Karten: keine Palette (Posterisierung)
    lua_pop(L, 1);
    if (!(tc ? load_color_tc(col, otile, ocol) : load_color(col, otile, ocol))) { free_map(); return luaL_error(L, "m7.map: zu wenig Speicher"); }
    if (img_k(col) > 1) M.scale /= img_k(col);  // @2x-Farbkarte: feinere Texel, gleiche Weltgröße
    M.tout = (int)fnum(L, 1, "outside_type", 0);
    const dg_image *ter = fimg(L, 1, "terrain");
    if (ter) {
        uint32_t cols[64];
        uint8_t types[64];
        int nt = 0;
        if (lua_getfield(L, 1, "types") == LUA_TTABLE) {
            int n = (int)lua_rawlen(L, -1);
            for (int i = 1; i <= n && nt < 64; i++) {
                if (lua_rawgeti(L, -1, i) == LUA_TTABLE) {
                    lua_rawgeti(L, -1, 1);
                    lua_rawgeti(L, -2, 2);
                    cols[nt] = dg_lua_color(L, lua_gettop(L) - 1);
                    types[nt] = (uint8_t)luaL_checkinteger(L, -1);
                    nt++;
                    lua_pop(L, 2);
                }
                lua_pop(L, 1);
            }
        }
        lua_pop(L, 1);
        if (!load_terrain(ter, cols, types, nt)) { free_map(); return luaL_error(L, "m7.map: zu wenig Speicher"); }
        M.tkx = M.tw / (M.w * M.scale);
        M.tky = M.th / (M.h * M.scale);
    }
    dg_log("m7.map: %dx%d, %s, %d Mips, Terrain %dx%d (%.1f ms)", M.w, M.h, M.tc ? "Echtfarbe" : "Palette", M.levels, M.tw, M.th, dg_time_ms() - t0);
    lua_pushnumber(L, M.w * M.scale);
    lua_pushnumber(L, M.h * M.scale);
    return 2;
}

// m7.terrain(x, y) -> Typ (ganzzahlig, ohne Filter)
static int l_terrain(lua_State *L) {
    lua_pushinteger(L, terrain_at((float)luaL_checknumber(L, 1), (float)luaL_checknumber(L, 2)));
    return 1;
}

static void read_spr(lua_State *L, m7_spr *s, int i_opt) {
    s->shadow = 0; s->alpha = 255; s->tintamt = 0; s->tint = 0xFFFFFF; s->piv = (float)s->img->h;
    s->flip = s->add = s->bright = 0;
    if (!lua_istable(L, i_opt)) return;
    lua_getfield(L, i_opt, "flip"); s->flip = (uint8_t)lua_toboolean(L, -1); lua_pop(L, 1);
    lua_getfield(L, i_opt, "bright"); s->bright = (uint8_t)lua_toboolean(L, -1); lua_pop(L, 1);
    lua_getfield(L, i_opt, "blend");
    s->add = (uint8_t)(lua_type(L, -1) == LUA_TSTRING && strcmp(lua_tostring(L, -1), "add") == 0);
    lua_pop(L, 1);
    s->alpha = (int)fnum(L, i_opt, "alpha", 255);
    lua_getfield(L, i_opt, "shadow");
    if (lua_isnumber(L, -1)) s->shadow = (float)lua_tonumber(L, -1);
    else if (lua_toboolean(L, -1)) s->shadow = -1;  // Breite folgt aus dem Bild
    lua_pop(L, 1);
    lua_getfield(L, i_opt, "pivot");  // logische Bildzeile; ein @2x-Bild hat img_k Zeilen je logischer Zeile
    if (lua_isnumber(L, -1)) s->piv = (float)lua_tonumber(L, -1) * img_k(s->img);
    lua_pop(L, 1);
    s->tintamt = clampi((int)fnum(L, i_opt, "tintamt", 0), 0, 256);
    lua_getfield(L, i_opt, "tint");
    if (!lua_isnil(L, -1)) { s->tint = dg_lua_color(L, lua_gettop(L)); if (!s->tintamt) s->tintamt = 160; }
    lua_pop(L, 1);
}

static void fix_shadow(m7_spr *s) {
    if (s->shadow < 0) s->shadow = s->size * s->img->w / s->img->h * 0.8f;
}

// m7.sprite(name, x, y, z, size [, {flip=, alpha=, blend="add", bright=, shadow=true|breite, tint=, tintamt=, pivot=zeile}])
// Fußpunkt (x, y) am Boden, z = Höhe darüber, size = Bildhöhe in Welteinheiten, pivot = Bildzeile des Fußpunkts
// (Standard: Unterkante). Gilt bis zum nächsten m7.render; die opts-Tabelle darf wiederverwendet werden.
static int l_sprite(lua_State *L) {
    const dg_image *img = m7_image(L, luaL_checkstring(L, 1));
    if (!img || n_spr >= MAX_SPR) return 0;
    m7_spr *s = &SPR[n_spr];
    s->img = img;
    s->x = (float)luaL_checknumber(L, 2); s->y = (float)luaL_checknumber(L, 3);
    s->z = (float)luaL_optnumber(L, 4, 0); s->size = (float)luaL_optnumber(L, 5, 8);
    read_spr(L, s, 6);
    fix_shadow(s);
    n_spr++;
    return 0;
}

// m7.props({{name, x, y, size [, z=, flip=, shadow=, bright=, alpha=]}, ...}) – feste Deko, bleibt bis zum nächsten Aufruf
static int l_props(lua_State *L) {
    n_props = 0;
    if (!lua_istable(L, 1)) return 0;
    int n = (int)lua_rawlen(L, 1);
    for (int i = 1; i <= n && n_props < MAX_PROPS; i++) {
        if (lua_rawgeti(L, 1, i) != LUA_TTABLE) { lua_pop(L, 1); continue; }
        int t = lua_gettop(L);
        lua_rawgeti(L, t, 1);
        const dg_image *img = lua_type(L, -1) == LUA_TSTRING ? dg_lua_image(L, lua_tostring(L, -1)) : NULL;
        lua_pop(L, 1);
        if (img) {
            m7_spr *s = &PROPS[n_props++];
            s->img = img;
            lua_rawgeti(L, t, 2); s->x = (float)lua_tonumber(L, -1); lua_pop(L, 1);
            lua_rawgeti(L, t, 3); s->y = (float)lua_tonumber(L, -1); lua_pop(L, 1);
            lua_rawgeti(L, t, 4); s->size = lua_isnumber(L, -1) ? (float)lua_tonumber(L, -1) : 8; lua_pop(L, 1);
            s->z = fnum(L, t, "z", 0);
            read_spr(L, s, t);
            fix_shadow(s);
        }
        lua_pop(L, 1);
    }
    lua_pushinteger(L, n_props);
    return 1;
}

// m7.render{x=, y=, h=16, ang=, fov=1.2, horizon=64, pitch=0, dist=600, fogstart=, fog=, sky=, sky2=, skyrep=2,
//           sky2rep=, skyoff=0, sky2off=0, sky2fog=0, skytop=, haze=0, near=1.5, y0=0, h_px=240, par=true} -> ms, boden_ms
// near: Billboards näher als das (Welteinheiten) werden weggelassen – spart riesige Sprites direkt vor der Kamera.
static int l_render(lua_State *L) {
    luaL_checktype(L, 1, LUA_TTABLE);
    m7_view v;
    v.x = fnum(L, 1, "x", 0); v.y = fnum(L, 1, "y", 0); v.h = fnum(L, 1, "h", 16);
    v.ang = fnum(L, 1, "ang", 0); v.fov = fnum(L, 1, "fov", 1.2f); v.pitch = fnum(L, 1, "pitch", 0);
    v.horizon = lpx(fnum(L, 1, "horizon", 64));  // Pixelwerte: logisch -> Bildpixel
    v.pitch *= dg_k;
    v.near = fnum(L, 1, "near", 1.5f);
    v.dist = fnum(L, 1, "dist", 600); v.fogstart = fnum(L, 1, "fogstart", v.dist * 0.45f);
    v.y0 = lpx(fnum(L, 1, "y0", 0));
    lua_getfield(L, 1, "h_px"); v.hpx = lua_isnumber(L, -1) ? lpx((float)lua_tonumber(L, -1)) : DG_H; lua_pop(L, 1);
    v.haze = lpx(fnum(L, 1, "haze", 0));
    v.skyoff = lpx(fnum(L, 1, "skyoff", 0)); v.sky2off = lpx(fnum(L, 1, "sky2off", 0));
    v.sky2fog = (int)fnum(L, 1, "sky2fog", 0);
    v.skyrep = fnum(L, 1, "skyrep", 2); v.sky2rep = fnum(L, 1, "sky2rep", 0);
    lua_getfield(L, 1, "fog"); v.fog = lua_isnil(L, -1) ? 0xf9ccb5 : dg_lua_color(L, lua_gettop(L)); lua_pop(L, 1);
    lua_getfield(L, 1, "skytop"); v.skytop = lua_isnil(L, -1) ? 0xFFFFFFFFu : dg_lua_color(L, lua_gettop(L)); lua_pop(L, 1);
    v.sky = fimg(L, 1, "sky");
    v.sky2 = fimg(L, 1, "sky2");
    lua_getfield(L, 1, "par"); v.par = lua_isnil(L, -1) ? true : lua_toboolean(L, -1); lua_pop(L, 1);
    lua_pushnumber(L, m7_render(&v));
    lua_pushnumber(L, last_floor_ms);
    return 2;
}

// m7.project(x, y [, z]) -> bildschirm_x, bildschirm_y, pixel_pro_einheit, tiefe (nil = hinter der Kamera)
// Bildschirmwerte logisch (HD-Modus: Bildpixel / dg_k)
static int l_project(lua_State *L) {
    float x = (float)luaL_checknumber(L, 1), y = (float)luaL_checknumber(L, 2), z = (float)luaL_optnumber(L, 3, 0);
    if (!C.valid) return 0;
    float f, r;
    to_cam(x, y, &f, &r);
    if (f < 0.1f) return 0;
    float k = C.F / f, ik = 1.0f / dg_k;
    lua_pushnumber(L, (DG_W * 0.5f + r * k) * ik);
    lua_pushnumber(L, (C.hz + (C.h - z) * k) * ik);
    lua_pushnumber(L, k * ik);
    lua_pushnumber(L, f);
    return 4;
}

// m7.minimap{x=, y=, w=, h=, colors={[typ]=farbe, ...}, alpha=255, bg=farbe, bgalpha=128, pad=2} – Terrain-Karte
// verkleinert, mit Umriss in bg; Typen ohne Farbe zeigen den Hintergrund bg mit bgalpha (0 = durchsichtig). Wird zwischengespeichert, solange Größe und Farben gleich bleiben.
static struct { int w, h; uint32_t cols[32]; uint8_t *px; } MM;
static int l_minimap(lua_State *L) {
    luaL_checktype(L, 1, LUA_TTABLE);
    if (!M.ter) return 0;
    // Lage, Größe und Rand logisch (HD-Modus: dg_k-fach feiner gerastert, Umriss dg_k Bildpixel dick)
    int x0 = lpx(fnum(L, 1, "x", 0)), y0 = lpx(fnum(L, 1, "y", 0));
    int w = clampi((int)fnum(L, 1, "w", 64), 4, 240) * dg_k, h = clampi((int)fnum(L, 1, "h", 64), 4, 240) * dg_k;
    int alpha = clampi((int)fnum(L, 1, "alpha", 255), 0, 255);
    int bga = (int)fnum(L, 1, "bgalpha", -1);
    uint32_t bg = 0x2a1030;
    lua_getfield(L, 1, "bg"); if (!lua_isnil(L, -1)) { bg = dg_lua_color(L, lua_gettop(L)); if (bga < 0) bga = 128; } lua_pop(L, 1);
    bga = clampi(bga, 0, 256);
    int pad = (int)fnum(L, 1, "pad", 2) * dg_k;
    uint32_t cols[32];
    for (int i = 0; i < 32; i++) cols[i] = 0xFFFFFFFFu;
    if (lua_getfield(L, 1, "colors") == LUA_TTABLE)
        for (int i = 0; i < 32; i++) {
            if (lua_rawgeti(L, -1, i) != LUA_TNIL) cols[i] = dg_lua_color(L, lua_gettop(L));
            lua_pop(L, 1);
        }
    lua_pop(L, 1);
    if (!MM.px || MM.w != w || MM.h != h || memcmp(MM.cols, cols, sizeof cols)) {
        free(MM.px);
        MM.px = malloc((size_t)w * h);
        if (!MM.px) return 0;
        MM.w = w; MM.h = h;
        memcpy(MM.cols, cols, sizeof cols);
        for (int y = 0; y < h; y++)
            for (int x = 0; x < w; x++) {
                // Mehrheit aus 2×2 Stichproben: dünne Straßen bleiben sichtbar
                int best = 255;
                for (int s = 0; s < 4 && best == 255; s++) {
                    int tx = (int)((x + 0.25f + 0.5f * (s & 1)) * M.tw / w), ty = (int)((y + 0.25f + 0.5f * (s >> 1)) * M.th / h);
                    int t = M.ter[clampi(ty, 0, M.th - 1) * M.tw + clampi(tx, 0, M.tw - 1)];
                    if (t < 32 && cols[t] != 0xFFFFFFFFu) best = t;
                }
                MM.px[y * w + x] = (uint8_t)best;
            }
        // Umriss (254) um alle farbigen Pixel: lesbar auf jedem Hintergrund
        for (int y = 0; y < h; y++)
            for (int x = 0; x < w; x++) {
                if (MM.px[y * w + x] != 255) continue;
                bool n = (x > 0 && MM.px[y * w + x - 1] < 254) || (x < w - 1 && MM.px[y * w + x + 1] < 254) ||
                         (y > 0 && MM.px[(y - 1) * w + x] < 254) || (y < h - 1 && MM.px[(y + 1) * w + x] < 254);
                if (n) MM.px[y * w + x] = 254;
            }
        // HD-Modus: Umriss auf ein logisches Pixel verbreitern (weitere Ringe erst als 253, dann zu 254)
        for (int r = 1; r < dg_k; r++) {
            for (int y = 0; y < h; y++)
                for (int x = 0; x < w; x++) {
                    if (MM.px[y * w + x] != 255) continue;
                    bool n = (x > 0 && MM.px[y * w + x - 1] == 254) || (x < w - 1 && MM.px[y * w + x + 1] == 254) ||
                             (y > 0 && MM.px[(y - 1) * w + x] == 254) || (y < h - 1 && MM.px[(y + 1) * w + x] == 254);
                    if (n) MM.px[y * w + x] = 253;
                }
            for (int i = 0; i < w * h; i++) if (MM.px[i] == 253) MM.px[i] = 254;
        }
    }
    int a = alpha + (alpha >> 7);
    for (int y = -pad; y < h + pad; y++) {
        int yy = y0 + y;
        if (yy < 0 || yy >= DG_H) continue;
        uint32_t *row = dg_fb + yy * DG_W;
        int xa = clampi(x0 - pad, 0, DG_W), xb = clampi(x0 + w + pad, 0, DG_W);
        if (y < 0 || y >= h) {
            if (bga) for (int xx = xa; xx < xb; xx++) row[xx] = fogmix(row[xx], bga, bg);
            continue;
        }
        const uint8_t *src = MM.px + y * w - x0;
        for (int xx = xa; xx < xb; xx++) {
            int x = xx - x0;
            int t = (x >= 0 && x < w) ? src[xx] : 255;
            if (t == 255) { if (bga) row[xx] = fogmix(row[xx], bga, bg); }
            else if (t == 254) row[xx] = bg;
            else row[xx] = a >= 256 ? MM.cols[t] & 0xFFFFFF : fogmix(row[xx], a, MM.cols[t] & 0xFFFFFF);
        }
    }
    return 0;
}

// m7.info() -> weltbreite, welthöhe, farben, mips, letzte Bodenzeit (ms)
static int l_info(lua_State *L) {
    lua_pushnumber(L, M.w * M.scale);
    lua_pushnumber(L, M.h * M.scale);
    lua_pushinteger(L, M.npal);
    lua_pushinteger(L, M.levels);
    lua_pushnumber(L, last_floor_ms);
    return 5;
}

// m7.pick(sx, sy) -> x, y, terrain (Bodenpunkt unter dem Bildpunkt, Kamera des letzten m7.render; gleiche Rechnung
// wie floor_row) | nil (über dem Horizont, jenseits der Sichtweite). Für den Strecken-Editor (docs/editor/EDITOR-3D.md).
static int l_pick(lua_State *L) {
    float sx = (float)luaL_checknumber(L, 1) * dg_k, sy = (float)luaL_checknumber(L, 2) * dg_k;  // logisch -> Bildpixel
    float dy = sy - C.hz;
    if (!C.valid || !(sx >= 0 && sx < DG_W && sy >= C.y0 && sy < C.y1) || !(dy > 1e-3f)) { lua_pushnil(L); return 1; }
    float z = C.h * C.F / dy;
    if (z > C.dist) { lua_pushnil(L); return 1; }
    float k = z / C.F, r = sx - DG_W * 0.5f;
    float x = C.x + C.ca * z - C.sa * r * k, y = C.y + C.sa * z + C.ca * r * k;
    lua_pushnumber(L, x);
    lua_pushnumber(L, y);
    lua_pushinteger(L, terrain_at(x, y));
    return 3;
}

static const luaL_Reg api[] = {
    {"map", l_map}, {"terrain", l_terrain}, {"sprite", l_sprite}, {"props", l_props}, {"render", l_render},
    {"project", l_project}, {"minimap", l_minimap}, {"info", l_info}, {"pick", l_pick}, {NULL, NULL},
};

void m7_lua_open(lua_State *L) {
    luaL_newlib(L, api);
    lua_setglobal(L, "m7");
}

void m7_reset(void) {
    free_map();
    memset(ICACHE, 0, sizeof ICACHE);
    free(SC1.px); free(SC2.px);
    SC1 = (sky_cache){0}; SC2 = (sky_cache){0};
    free(MM.px);
    MM.px = NULL;
    spr_mips_free();
    n_spr = n_props = 0;
    C.valid = false;
}
