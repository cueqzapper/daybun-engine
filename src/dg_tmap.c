// dgcore – Modul tmap: Kachelwelt mit Kollisionssensoren (Sonic-Physik) und „Fluchtblick“-Renderer.
// Siehe dg_mods.h und docs/research/KART-RUNNER-SPEED2D.md §4.
//
// Karte:     bis zu TM_MAXL Ebenen × w × h Kacheln (uint16, 0 = leer). Welche Ebene was bedeutet
//            (Grafik vorn/hinten, Kollision gemeinsam/Pfad A/Pfad B), entscheidet das Spiel.
// Grafik:    Kachelatlas 16×16 (ID = Index + 1, zeilenweise). Beim Laden auf eine 8-Bit-Palette
//            gebracht, spaltenweise abgelegt, mit horizontalen (1/2, 1/4) und vertikalen (1/2)
//            Mip-Stufen (Rip-Map: die Ebene wird im Fluchtblick waagerecht stärker gestaucht als senkrecht).
// Kollision: gemaltes Kollisionsblatt (weiß = fest, hellblau = nur von oben). Je Maske werden
//            Höhen (von oben/unten) und Breiten (von links/rechts) sowie ein Winkel je
//            Blickrichtung berechnet (Ausgleichsgerade über das Profil, SPG-Konvention:
//            0 = Boden, π/2 = rechte Wand, π = Decke, 3π/2 = linke Wand).
// Sensoren:  tmap.sense wie im Sonic Physics Guide: Anker-Kachel, Erweiterung (leer → nächste
//            Kachel), Rückschritt (voll → vorige Kachel), Reichweite 2 Kacheln.
// Bild:      pro Bildspalte eine Welt-x-Koordinate und ein Maßstab (Gier-Kamera vor der Ebene,
//            Held an φ = −Gier/2 hat Maßstab 1). Gier 0 = klassischer, pixelgenauer Side-Scroller.
//            Spalten werden in Blöcken zu 16 in einen L1-Puffer gerendert und zeilenweise
//            ausgeschrieben; Spaltenstreifen auf allen Kernen (dg_par_for).
// HD-Modus: Welteinheiten bleiben logische Pixel; eine Welteinheit ist dg_k Bildpixel (gleiche Kacheln, k-fach groß,
//            nearest; Kamera auf 1/k Einheit genau). Bildschirmwerte von/nach Lua sind logisch (× bzw. / dg_k).
//            Mit dg_k = 1 bleibt jede Rechnung bitgleich zum Gerät.
// Echtfarbe (HD-Modus mit @2x-Bild, 10.10.2026, docs/engine/TMAP-HD.md): Atlas und Hintergründe, die als
//            art/<name>@2x.png vorliegen, werden nicht quantisiert, sondern als vormultipliziertes 32-Bit-ARGB in voller
//            Dichte gerendert (Kachel = 32 Texel, 8-Bit-Alpha, Nebel als Farbmischung). Flache Kamera: Texel 1:1;
//            Fluchtblick: bilinear aus Rip-Map-Stufen (Flächenmittel). Sprites aus @2x-Bildern (oder smooth=true)
//            werden beim Drehen/Skalieren bilinear gezeichnet. Bilder ohne @2x laufen unverändert über die Palette.
#include <math.h>
#include <stdlib.h>
#include <string.h>

#include "../third_party/lua-5.4.9/src/lauxlib.h"
#include "dg_mods.h"
// GPU-2D (Paket E1, dg_g2d): fehlt der Kopf noch, bleibt nur der CPU-Weg
#if defined(__has_include)
#if __has_include("dg_g2d.h")
#include "dg_g2d.h"
#define TMAP_G2D 1
#endif
#endif
#ifndef TMAP_G2D
#define TMAP_G2D 0
#endif

#define TM_MAXL 8      // Kartenebenen
#define TS 16          // Kachelgröße
#define NFOG 16        // Nebelstufen
#define MAX_TEX 32     // quantisierte Bilder (Atlas + Hintergründe aller bisher gezeigten Welten)
#define MAX_BG 4       // Hintergrundebenen pro Render-Aufruf
#define MAX_LAYERS 8   // Kartenebenen pro Render-Aufruf

// --- 8-Bit-Textur mit Mip-Varianten ----------------------------------------------------------
typedef struct {
    const dg_image *src;          // Schlüssel (Bilder leben so lange wie das Spiel)
    int w, h, ncol;
    uint32_t pal[256];            // Index 0 = durchsichtig
    uint8_t *v[3][2];             // [hmip][vmip], spaltenweise: (w >> hm) Spalten × (h >> vm) Zeilen
    int16_t *otop[3];             // je Spalte (hmip): erste Zeile, ab der alles bis unten deckt (h = keine)
    int16_t *otop1[3];            // dasselbe in der Stufe vm = 1 (Zeilen der Stufe; h/2 = keine)
    int16_t *ofirst[3], *olast[3];// je Spalte (hmip): erste/letzte deckende Zeile (ofirst = h: leer)
    uint32_t fog[NFOG][256];      // Palette je Nebelstufe
    uint32_t fogkey;              // Nebelfarbe | Stärke (gültig, wenn fogok)
    bool fogok;
    // Echtfarbe (k > 1): statt v/pal vormultipliziertes ARGB, spaltenweise, Stufen [hm][vm] wie v (nur die benutzten,
    // siehe hd_level_used); w, h = Texel der Stufe 0 (Bildgröße des @2x-Bildes)
    int k;                        // 0/1 = 8-Bit-Palette (Pixelgrafik), sonst Texel je Welteinheit (= dg_k)
    uint32_t *c[3][2];
    int32_t *ctop[3][2], *cfirst[3][2], *clast[3][2];  // je Spalte der Stufe: ab hier deckend bis unten / erste / letzte sichtbare Zeile
} tex8;

static tex8 TX[MAX_TEX];
static int n_tex;
// Während eines Render-Aufrufs belegt: diese Einträge darf eine Verdrängung nicht freigeben.
static tex8 *protect_tex[MAX_BG];
static int n_protect;

// --- Kollisionsmaske -------------------------------------------------------------------------
typedef struct {
    uint8_t hd[TS], hu[TS], wr[TS], wl[TS];  // 0..16: Höhe von unten (Blick nach unten), von oben, ...
    float ang[4];                            // Oberflächenwinkel je Sensorrichtung (unten, rechts, oben, links)
    uint8_t flags;                           // 1 = fest, 2 = nur von oben
} tmask;

enum { DIR_DOWN, DIR_RIGHT, DIR_UP, DIR_LEFT };

static struct {
    int w, h, nl;
    uint16_t *lay[TM_MAXL];
    int16_t *rmin[TM_MAXL], *rmax[TM_MAXL];  // je Kartenspalte: erste/letzte belegte Zeile (rmin > rmax = leer)
    tex8 *atlas;
    int ntiles, tpr;              // Kacheln, Kacheln pro Atlaszeile
    tmask *mask;
    int nmask;
    uint8_t *tfull;               // je Kachel-ID: 1 = alle Texel deckend
    int32_t *tcol, *trow;         // je Kachel-ID: Atlas-Spalte und -Zeile (Texel) der linken oberen Ecke
    uint16_t *remap;              // Kachel-ID → Masken-ID (NULL = gleich)
    int nremap;
} M;

static bool tex_protected(const tex8 *t) {
    if (t && t == M.atlas) return true;
    for (int i = 0; i < n_protect; i++) if (protect_tex[i] == t) return true;
    return false;
}

// Kamera des letzten tmap.render (für project/sprite)
static struct {
    float cx, cy, yaw, F, D, hz;
    int k;                        // Bildpixel je Welteinheit bei Maßstab 1 (dg_k beim Rendern)
    bool valid;
} V;

static inline int fdiv16(int v) { return v >> 4; }  // arithmetischer Shift = Abrunden (auch negativ)
static inline int clampi(int v, int lo, int hi) { return v < lo ? lo : v > hi ? hi : v; }
static inline float finite_or(float v, float d) { return v == v && v < 1e7f && v > -1e7f ? v : d; }

static uint32_t mix_rgb(uint32_t a, uint32_t b, int t) {  // t 0..256
    int ar = (a >> 16) & 255, ag = (a >> 8) & 255, ab = a & 255;
    int br = (b >> 16) & 255, bg = (b >> 8) & 255, bb = b & 255;
    return (uint32_t)((ar + (((br - ar) * t) >> 8)) << 16 | (ag + (((bg - ag) * t) >> 8)) << 8 | (ab + (((bb - ab) * t) >> 8)));
}

// --- Quantisieren -----------------------------------------------------------------------------
static void tex8_free(tex8 *t) {
    for (int a = 0; a < 3; a++) {
        for (int b = 0; b < 2; b++) { free(t->v[a][b]); t->v[a][b] = NULL; }
        free(t->otop[a]); t->otop[a] = NULL;
        free(t->otop1[a]); t->otop1[a] = NULL;
        free(t->ofirst[a]); t->ofirst[a] = NULL;
        free(t->olast[a]); t->olast[a] = NULL;
        for (int b = 0; b < 2; b++) {
            free(t->c[a][b]); t->c[a][b] = NULL;
            free(t->ctop[a][b]); t->ctop[a][b] = NULL;
            free(t->cfirst[a][b]); t->cfirst[a][b] = NULL;
            free(t->clast[a][b]); t->clast[a][b] = NULL;
        }
    }
    t->src = NULL;
    t->k = 0;
}

// Farben zählen (offene Adressierung), mit Maske pro Kanal. -1 = mehr als 255 Farben.
static int count_colors(const dg_image *img, uint32_t cmask, uint32_t *out) {
    enum { HS = 4096 };
    static uint32_t keys[HS];
    static bool used[HS];
    memset(used, 0, sizeof used);
    int n = 0;
    for (int i = 0; i < img->w * img->h; i++) {
        uint32_t p = img->px[i];
        if ((p >> 24) < 128) continue;
        uint32_t c = p & cmask;
        uint32_t hsh = (c * 2654435761u) >> 20;
        while (used[hsh] && keys[hsh] != c) hsh = (hsh + 1) & (HS - 1);
        if (!used[hsh]) {
            if (n >= 255) return -1;
            used[hsh] = true;
            keys[hsh] = c;
            out[n++] = c;
        }
    }
    return n;
}

static int nearest_idx(const tex8 *t, uint32_t c) {
    int r = (c >> 16) & 255, g = (c >> 8) & 255, b = c & 255, best = 1, bd = 1 << 30;
    for (int i = 1; i <= t->ncol; i++) {
        uint32_t p = t->pal[i];
        int dr = r - (int)((p >> 16) & 255), dg = g - (int)((p >> 8) & 255), db = b - (int)(p & 255);
        int d = dr * dr * 3 + dg * dg * 4 + db * db * 2;
        if (d < bd) { bd = d; best = i; }
    }
    return best;
}

// --- Echtfarbe (HD-Modus, @2x-Bild) -----------------------------------------------------------
// Ein Bild in eigener Dichte dg_k wird nicht quantisiert: vormultipliziertes ARGB (8-Bit-Alpha, keine Palette),
// spaltenweise wie die 8-Bit-Texturen. Verkleinerte Stufen sind Flächenmittel (vormultipliziert, keine dunklen Säume).
// Benutzt werden nur [0][0], [1][0], [1][1], [2][1]: hm = 0 heißt waagerecht ≥ 0,72 (s² ≥ 0,72, also s ≥ 0,85 und vm = 0),
// hm = 2 heißt s < 0,6 (also vm = 1) – die Stufe [0][1] und [2][0] kommen nie vor und werden nicht angelegt.
static inline bool hd_level_used(int hm, int vm) { return hm == 1 || (hm == 0 && vm == 0) || (hm == 2 && vm == 1); }

static inline uint32_t premul(uint32_t p) {
    uint32_t a = p >> 24;
    if (a == 255) return p;
    if (!a) return 0;
    uint32_t r = ((p >> 16) & 255) * a + 128, g = ((p >> 8) & 255) * a + 128, b = (p & 255) * a + 128;
    r = (r + (r >> 8)) >> 8; g = (g + (g >> 8)) >> 8; b = (b + (b >> 8)) >> 8;  // genau c·a/255 gerundet
    return a << 24 | r << 16 | g << 8 | b;
}

static bool texhd_build(tex8 *t, const dg_image *img) {
    const int W = img->w, H = img->h;
    t->k = img_k(img);
    t->w = W;
    t->h = H;
    for (int hm = 0; hm < 3; hm++)
        for (int vm = 0; vm < 2; vm++) {
            if (!hd_level_used(hm, vm)) continue;
            int w2 = W >> hm, h2 = H >> vm;
            if (w2 < 1) w2 = 1;
            if (h2 < 1) h2 = 1;
            t->c[hm][vm] = malloc((size_t)w2 * h2 * 4);
            t->ctop[hm][vm] = malloc(sizeof(int32_t) * (size_t)w2);
            t->cfirst[hm][vm] = malloc(sizeof(int32_t) * (size_t)w2);
            t->clast[hm][vm] = malloc(sizeof(int32_t) * (size_t)w2);
            if (!t->c[hm][vm] || !t->ctop[hm][vm] || !t->cfirst[hm][vm] || !t->clast[hm][vm]) return false;
        }
    uint32_t *base = t->c[0][0];
    for (int y = 0; y < H; y++) {
        const uint32_t *row = img->px + (size_t)y * W;
        for (int x = 0; x < W; x++) base[(size_t)x * H + y] = premul(row[x]);
    }
    for (int hm = 0; hm < 3; hm++)
        for (int vm = 0; vm < 2; vm++) {
            if (!hd_level_used(hm, vm)) continue;
            int w2 = W >> hm, h2 = H >> vm, bw = 1 << hm, bh = 1 << vm, n = bw * bh;
            uint32_t *d = t->c[hm][vm];
            if (hm || vm) {
                if (w2 < 1 || h2 < 1) { memset(d, 0, 4); continue; }
                for (int x = 0; x < w2; x++)
                    for (int y = 0; y < h2; y++) {
                        uint32_t sa = 0, sr = 0, sg = 0, sb = 0;
                        for (int i = 0; i < bw; i++) {
                            const uint32_t *col = base + (size_t)(x * bw + i) * H + y * bh;
                            for (int j = 0; j < bh; j++) {
                                uint32_t p = col[j];
                                sa += p >> 24; sr += (p >> 16) & 255; sg += (p >> 8) & 255; sb += p & 255;
                            }
                        }
                        uint32_t h = (uint32_t)n / 2;
                        d[(size_t)x * h2 + y] = (sa + h) / n << 24 | (sr + h) / n << 16 | (sg + h) / n << 8 | (sb + h) / n;
                    }
            }
            for (int x = 0; x < w2; x++) {
                const uint32_t *col = d + (size_t)x * h2;
                int y = h2;
                while (y > 0 && (col[y - 1] >> 24) == 255) y--;
                t->ctop[hm][vm][x] = y;  // h2 = unterste Zeile nicht deckend
                int f = 0, l = h2 - 1;
                while (f < h2 && !col[f]) f++;
                while (l > 0 && !col[l]) l--;
                t->cfirst[hm][vm][x] = f;
                t->clast[hm][vm][x] = l;
            }
        }
    return true;
}

static tex8 *tex8_get(const dg_image *img) {
    if (!img || !img->px) return NULL;
    // HD-Modus und Bild in eigener Dichte: Echtfarbe; sonst (Gerät, Bild ohne @2x) die 8-Bit-Palette wie bisher
    const bool want_hd = dg_k > 1 && img_k(img) == dg_k;
    for (int i = 0; i < n_tex; i++)
        if (TX[i].src == img && (TX[i].k > 1) == want_hd) return &TX[i];
    // Voller Cache: einen Eintrag verdrängen, der in diesem Bild nicht gezeichnet wird.
    // Sonst scheitert die nächste Zone (tmap.tiles), sobald Atlas und Welten-Hintergründe
    // der vorherigen Zonen die Plätze belegt haben.
    int slot = -1;
    bool grow = false;
    if (n_tex < MAX_TEX) { slot = n_tex; grow = true; }
    else {
        for (int i = 0; i < n_tex; i++)
            if (!TX[i].src || !tex_protected(&TX[i])) { slot = i; break; }
        if (slot < 0) return NULL;
        tex8_free(&TX[slot]);
    }
    tex8 *t = &TX[slot];
    memset(t, 0, sizeof *t);
    if (want_hd) {
        if (!texhd_build(t, img)) { tex8_free(t); return NULL; }
        t->src = img;
        if (grow) n_tex++;
        return t;
    }
    // @2x-Bild (HD-Modus): der Renderer rechnet in logischen Texeln (Kachel = 16) – nearest auf 1× verkleinern
    dg_image lo = {0};
    const dg_image *key = img;
    if (img_k(img) > 1) {
        int k = img_k(img);
        lo.w = img->w / k; lo.h = img->h / k;
        lo.px = malloc((size_t)lo.w * lo.h * 4);
        if (!lo.px || !lo.w || !lo.h) { free(lo.px); return NULL; }
        for (int y = 0; y < lo.h; y++)
            for (int x = 0; x < lo.w; x++) lo.px[y * lo.w + x] = img->px[(y * k) * img->w + x * k];
        img = &lo;
    }
    uint32_t cols[256];
    int n = -1, bits = 8;
    uint32_t cmask = 0xFFFFFF;
    for (; bits >= 3; bits--) {
        uint32_t m = (0xFFu << (8 - bits)) & 0xFF;
        cmask = m << 16 | m << 8 | m;
        n = count_colors(img, cmask, cols);
        if (n >= 0) break;
    }
    if (n < 0) { free(lo.px); return NULL; }
    t->ncol = n;
    uint32_t half = bits < 8 ? (1u << (7 - bits)) : 0;  // Mitte der Rasterzelle
    for (int i = 0; i < n; i++) {
        uint32_t c = cols[i];
        if (half) c |= half << 16 | half << 8 | half;
        t->pal[i + 1] = c;
    }
    t->w = img->w;
    t->h = img->h;
    // Stufe 0: direkter Index (Tabelle über die maskierten Farben)
    int W = img->w, H = img->h;
    uint8_t *base = malloc((size_t)W * H);
    if (!base) { free(lo.px); return NULL; }
    for (int y = 0; y < H; y++)
        for (int x = 0; x < W; x++) {
            uint32_t p = img->px[y * W + x];
            uint8_t idx = 0;
            if ((p >> 24) >= 128) {
                uint32_t c = p & cmask;
                for (int i = 0; i < n; i++)
                    if (cols[i] == c) { idx = (uint8_t)(i + 1); break; }
            }
            base[x * H + y] = idx;
        }
    t->v[0][0] = base;
    // Mip-Varianten: Mittelwert der deckenden Texel, zurück auf die Palette (Zwischenspeicher 15 Bit)
    static int16_t lut[32768];
    for (int i = 0; i < 32768; i++) lut[i] = -1;
    for (int hm = 0; hm < 3; hm++)
        for (int vm = 0; vm < 2; vm++) {
            if (!hm && !vm) continue;
            int w2 = W >> hm, h2 = H >> vm, bw = 1 << hm, bh = 1 << vm;
            uint8_t *d = malloc((size_t)(w2 > 0 ? w2 : 1) * (h2 > 0 ? h2 : 1));
            if (!d) { tex8_free(t); free(lo.px); return NULL; }
            for (int x = 0; x < w2; x++)
                for (int y = 0; y < h2; y++) {
                    int r = 0, g = 0, b = 0, k = 0;
                    for (int i = 0; i < bw; i++)
                        for (int j = 0; j < bh; j++) {
                            uint8_t ix = base[(x * bw + i) * H + y * bh + j];
                            if (!ix) continue;
                            uint32_t c = t->pal[ix];
                            r += (c >> 16) & 255; g += (c >> 8) & 255; b += c & 255; k++;
                        }
                    uint8_t out = 0;
                    if (k * 2 >= bw * bh) {
                        r /= k; g /= k; b /= k;
                        int key = (r >> 3) << 10 | (g >> 3) << 5 | (b >> 3);
                        if (lut[key] < 0) lut[key] = (int16_t)nearest_idx(t, (uint32_t)(r << 16 | g << 8 | b));
                        out = (uint8_t)lut[key];
                    }
                    d[x * h2 + y] = out;
                }
            t->v[hm][vm] = d;
        }
    for (int hm = 0; hm < 3; hm++) {
        int w2 = W >> hm;
        size_t nb = sizeof(int16_t) * (size_t)(w2 > 0 ? w2 : 1);
        t->otop[hm] = malloc(nb);
        t->ofirst[hm] = malloc(nb);
        t->olast[hm] = malloc(nb);
        t->otop1[hm] = malloc(nb);
        if (!t->otop[hm] || !t->ofirst[hm] || !t->olast[hm] || !t->otop1[hm]) { tex8_free(t); free(lo.px); return NULL; }
        for (int x = 0; x < w2; x++) {
            const uint8_t *col = t->v[hm][0] + (size_t)x * H;
            int y = H;
            while (y > 0 && col[y - 1]) y--;
            t->otop[hm][x] = (int16_t)(col[H - 1] ? y : H);
            int f = 0, l = H - 1;
            while (f < H && !col[f]) f++;
            while (l > 0 && !col[l]) l--;
            t->ofirst[hm][x] = (int16_t)f;
            t->olast[hm][x] = (int16_t)l;
            // Stufe vm = 1 hat eigene Deckung (Mittel aus 2^hm × 2 Texeln): bg_cover darf nur zählen, was dort deckt
            const int H1 = H >> 1;
            const uint8_t *c1 = t->v[hm][1] + (size_t)x * H1;
            y = H1;
            while (y > 0 && c1[y - 1]) y--;
            t->otop1[hm][x] = (int16_t)(H1 > 0 && c1[H1 - 1] ? y : H1);
        }
    }
    t->src = key;
    free(lo.px);
    if (grow) n_tex++;
    return t;
}

static void tex8_fog(tex8 *t, uint32_t fog, float fogmax) {
    int fm = clampi((int)(fogmax * 255.0f + 0.5f), 0, 255);
    uint32_t key = (fog & 0xFFFFFF) | (uint32_t)fm << 24;
    if (t->k > 1 || (t->fogok && t->fogkey == key)) return;  // Echtfarbe: Nebel wird beim Zeichnen gemischt
    for (int l = 0; l < NFOG; l++) {
        int amt = l * fm / (NFOG - 1);
        amt += amt >> 7;
        for (int i = 0; i <= t->ncol; i++) t->fog[l][i] = mix_rgb(t->pal[i], fog, amt);
    }
    t->fogkey = key;
    t->fogok = true;
}

// --- Karte ------------------------------------------------------------------------------------
static void map_free(void) {
    for (int i = 0; i < TM_MAXL; i++) {
        free(M.lay[i]); M.lay[i] = NULL;
        free(M.rmin[i]); M.rmin[i] = NULL;
        free(M.rmax[i]); M.rmax[i] = NULL;
    }
    M.w = M.h = M.nl = 0;
}

// Belegung einer Kartenspalte neu bestimmen (nach set/map/load)
static void col_update(int l, int tx) {
    int a = M.h, b = -1;
    for (int ty = 0; ty < M.h; ty++)
        if (M.lay[l][ty * M.w + tx]) { if (ty < a) a = ty; b = ty; }
    M.rmin[l][tx] = (int16_t)a;
    M.rmax[l][tx] = (int16_t)b;
}

static void cols_update(int l) {
    for (int tx = 0; tx < M.w; tx++) col_update(l, tx);
}

static inline uint16_t tile_at(int l, int tx, int ty) {
    if ((unsigned)tx >= (unsigned)M.w || (unsigned)ty >= (unsigned)M.h) return 0;
    return M.lay[l][ty * M.w + tx];
}

static inline const tmask *mask_of(uint16_t id) {
    if (!id) return NULL;
    int m = id;
    if (M.remap) m = id < M.nremap ? M.remap[id] : 0;
    if (m <= 0 || m > M.nmask) return NULL;
    return &M.mask[m - 1];
}

// Profilwert einer Kachel für eine Sensorrichtung an Spalte/Zeile k (0..15); 0 = frei.
static inline int prof(const tmask *m, int dir, int k) {
    if (!m) return 0;
    if ((m->flags & 2) && dir != DIR_DOWN) return 0;  // nur von oben begehbar
    switch (dir) {
    case DIR_DOWN: return m->hd[k];
    case DIR_UP: return m->hu[k];
    case DIR_RIGHT: return m->wr[k];
    default: return m->wl[k];
    }
}

// Ausgleichsgerade über ein Profil → Oberflächenwinkel (SPG: 0 = Boden, gegen den Uhrzeigersinn).
static float profile_angle(const uint8_t *p, int dir) {
    float sx = 0, sy = 0, sxx = 0, sxy = 0;
    int n = 0;
    for (int k = 0; k < TS; k++) {
        if (!p[k]) continue;
        float s = (float)k + 0.5f, d;  // Lage der Oberfläche in Kachelkoordinaten (y nach unten)
        switch (dir) {
        case DIR_DOWN: d = (float)(TS - p[k]); break;  // Oberkante
        case DIR_UP: d = (float)p[k]; break;           // Unterkante
        case DIR_RIGHT: d = (float)(TS - p[k]); break; // linke Kante
        default: d = (float)p[k]; break;               // rechte Kante
        }
        sx += s; sy += d; sxx += s * s; sxy += s * d; n++;
    }
    float slope = 0;
    if (n >= 2) {
        float den = n * sxx - sx * sx;
        if (den > 1e-3f) slope = (n * sxy - sx * sy) / den;
    }
    // Tangente t und nach außen zeigende Normale n
    float tx, ty, nx, ny;
    if (dir == DIR_DOWN || dir == DIR_UP) { tx = 1; ty = slope; } else { tx = slope; ty = 1; }
    nx = ty; ny = -tx;                            // eine der beiden Normalen
    float want_x = 0, want_y = 0;                 // Normale soll gegen die Sensorrichtung zeigen
    switch (dir) {
    case DIR_DOWN: want_y = -1; break;
    case DIR_UP: want_y = 1; break;
    case DIR_RIGHT: want_x = -1; break;
    default: want_x = 1; break;
    }
    if (nx * want_x + ny * want_y < 0) { nx = -nx; ny = -ny; }
    float a = atan2f(-nx, -ny);
    if (a < 0) a += 6.2831853f;
    return a;
}

static bool build_masks(const dg_image *img) {
    const int k = img_k(img);  // @2x-Blatt: logische Pixel lesen (Kollision bleibt in Welteinheiten)
    int cols = img->w / k / TS, rows = img->h / k / TS;
    int n = cols * rows;
    if (n <= 0) return false;
    tmask *mk = calloc((size_t)n, sizeof *mk);
    if (!mk) return false;
    for (int i = 0; i < n; i++) {
        int ox = (i % cols) * TS, oy = (i / cols) * TS;
        bool s[TS][TS];
        int nsolid = 0, nblue = 0;
        for (int y = 0; y < TS; y++)
            for (int x = 0; x < TS; x++) {
                uint32_t p = img->px[(oy + y) * k * img->w + (ox + x) * k];
                int r = (p >> 16) & 255, g = (p >> 8) & 255, b = p & 255;
                s[y][x] = (p >> 24) >= 128 && r + g + b > 192;
                if (s[y][x]) { nsolid++; if (b - r > 60) nblue++; }
                (void)g;
            }
        tmask *m = &mk[i];
        for (int k = 0; k < TS; k++) {
            int f;
            for (f = 0; f < TS && !s[f][k]; f++) {}
            m->hd[k] = (uint8_t)(f < TS ? TS - f : 0);
            for (f = TS - 1; f >= 0 && !s[f][k]; f--) {}
            m->hu[k] = (uint8_t)(f >= 0 ? f + 1 : 0);
            for (f = 0; f < TS && !s[k][f]; f++) {}
            m->wr[k] = (uint8_t)(f < TS ? TS - f : 0);
            for (f = TS - 1; f >= 0 && !s[k][f]; f--) {}
            m->wl[k] = (uint8_t)(f >= 0 ? f + 1 : 0);
        }
        m->ang[DIR_DOWN] = profile_angle(m->hd, DIR_DOWN);
        m->ang[DIR_UP] = profile_angle(m->hu, DIR_UP);
        m->ang[DIR_RIGHT] = profile_angle(m->wr, DIR_RIGHT);
        m->ang[DIR_LEFT] = profile_angle(m->wl, DIR_LEFT);
        m->flags = nsolid ? (nblue * 2 > nsolid ? 2 : 1) : 0;
    }
    free(M.mask);
    M.mask = mk;
    M.nmask = n;
    return true;
}

// --- Sensor (SPG) -------------------------------------------------------------------------
typedef struct { int dist; float ang; int id; int flags; } hit;

// Mehrere Ebenen gelten als Vereinigung (z. B. Hauptebene + Looping-Pfad): pro Kachelposition zählt
// das größte Profil – bei Masken, die von ihrer Oberfläche bis zum Kachelrand fest sind, ist das
// genau die vereinigte Form. Die Ebene mit dem größten Profil liefert Winkel und ID.
typedef struct { const int *ls; int n; } layerset;

static inline int prof_u(const layerset *S, int tx, int ty, int dir, int k, const tmask **mo, int *id) {
    int best = 0;
    for (int i = 0; i < S->n; i++) {
        uint16_t t = tile_at(S->ls[i], tx, ty);
        const tmask *m = mask_of(t);
        int h = prof(m, dir, k);
        if (h > best) { best = h; *mo = m; *id = t; }
    }
    return best;
}

static hit sense_set(const layerset *S, int x, int y, int dir) {
    hit r = {32, (float)dir * 1.5707963f, 0, 0};
    int tx = fdiv16(x), ty = fdiv16(y);
    int k = (dir == DIR_DOWN || dir == DIR_UP) ? (x & 15) : (y & 15);
    int dx = 0, dy = 0;  // Schritt in Sensorrichtung (in Kacheln)
    switch (dir) {
    case DIR_DOWN: dy = 1; break;
    case DIR_UP: dy = -1; break;
    case DIR_RIGHT: dx = 1; break;
    default: dx = -1; break;
    }
    const tmask *m = NULL;
    int id = 0;
    int h = prof_u(S, tx, ty, dir, k, &m, &id);
    int ctx = tx, cty = ty;
    if (h == 0) {                  // Erweiterung: nächste Kachel in Sensorrichtung
        ctx += dx; cty += dy;
        h = prof_u(S, ctx, cty, dir, k, &m, &id);
        if (h == 0) {              // nichts in Reichweite: Abstand bis zum Ende der zweiten Kachel
            switch (dir) {
            case DIR_DOWN: r.dist = cty * TS + TS - y; break;
            case DIR_UP: r.dist = y - cty * TS + 1; break;
            case DIR_RIGHT: r.dist = ctx * TS + TS - x; break;
            default: r.dist = x - ctx * TS + 1; break;
            }
            return r;
        }
    } else if (h == TS) {          // Rückschritt: vorige Kachel, falls dort auch Boden ist
        const tmask *m2 = NULL;
        int id2 = 0;
        int h2 = prof_u(S, tx - dx, ty - dy, dir, k, &m2, &id2);
        if (h2 > 0) { m = m2; h = h2; id = id2; ctx = tx - dx; cty = ty - dy; }
    }
    // Abstand vom Sensorpixel zum ersten festen Pixel in Sensorrichtung (0 = schon darauf, < 0 = drin)
    switch (dir) {
    case DIR_DOWN: r.dist = (cty * TS + TS - h) - y; break;
    case DIR_UP: r.dist = y - (cty * TS + h - 1); break;
    case DIR_RIGHT: r.dist = (ctx * TS + TS - h) - x; break;
    default: r.dist = x - (ctx * TS + h - 1); break;
    }
    r.ang = m->ang[dir];
    r.id = id;
    r.flags = m->flags;
    return r;
}

static int check_dir(lua_State *L, int i) {
    if (lua_type(L, i) == LUA_TNUMBER) return (int)lua_tointeger(L, i) & 3;
    static const char *const names[] = {"down", "right", "up", "left", NULL};
    return luaL_checkoption(L, i, "down", names);
}

static int check_layer(lua_State *L, int i) {
    int l = (int)luaL_checkinteger(L, i);
    if (l < 1 || l > M.nl) luaL_error(L, "tmap: Ebene %d gibt es nicht (1..%d)", l, M.nl);
    return l - 1;
}

static inline int ifloor(float v) { int i = (int)v; return (float)i > v ? i - 1 : i; }

// tmap.sense(x, y, richtung, ebene [, ebene2 [, ebene3]]) -> abstand, winkel, id, flags
static int l_sense(lua_State *L) {
    if (!M.nl) return luaL_error(L, "tmap.sense: erst tmap.new");
    int x = ifloor(finite_or((float)luaL_checknumber(L, 1), 0));
    int y = ifloor(finite_or((float)luaL_checknumber(L, 2), 0));
    int dir = check_dir(L, 3);
    int ls[4], n = 0, top = lua_gettop(L);
    for (int i = 4; i <= top && i <= 7; i++)
        if (!lua_isnil(L, i)) ls[n++] = check_layer(L, i);
    layerset S = {ls, n};
    hit best = sense_set(&S, x, y, dir);
    lua_pushinteger(L, best.dist);
    lua_pushnumber(L, best.ang);
    lua_pushinteger(L, best.id);
    lua_pushinteger(L, best.flags);
    return 4;
}

// tmap.solid(x, y, ebene [, ebene2 ...]) -> 0 (frei), 1 (fest), 2 (nur von oben)
static int l_solid(lua_State *L) {
    if (!M.nl) return luaL_error(L, "tmap.solid: erst tmap.new");
    int x = ifloor(finite_or((float)luaL_checknumber(L, 1), 0));
    int y = ifloor(finite_or((float)luaL_checknumber(L, 2), 0));
    int res = 0, top = lua_gettop(L);
    for (int i = 3; i <= top && i <= 6 && !res; i++) {
        if (lua_isnil(L, i)) continue;
        int l = check_layer(L, i);
        const tmask *m = mask_of(tile_at(l, fdiv16(x), fdiv16(y)));
        if (m && m->hd[x & 15] && (TS - m->hd[x & 15]) <= (y & 15) && m->hu[x & 15] > (y & 15))
            res = (m->flags & 2) ? 2 : 1;
    }
    lua_pushinteger(L, res);
    return 1;
}

// --- Lua: Karte ---------------------------------------------------------------------------
// tmap.new(w, h [, ebenen=4])
static int l_new(lua_State *L) {
    int w = (int)luaL_checkinteger(L, 1), h = (int)luaL_checkinteger(L, 2);
    int nl = (int)luaL_optinteger(L, 3, 4);
    if (w < 1 || h < 1 || w > 4096 || h > 1024 || (long)w * h > 1 << 20) return luaL_error(L, "tmap.new: Größe %dx%d unzulässig", w, h);
    if (nl < 1 || nl > TM_MAXL) return luaL_error(L, "tmap.new: 1..%d Ebenen", TM_MAXL);
    map_free();
    for (int i = 0; i < nl; i++) {
        M.lay[i] = calloc((size_t)w * h, sizeof(uint16_t));
        M.rmin[i] = malloc(sizeof(int16_t) * (size_t)w);
        M.rmax[i] = malloc(sizeof(int16_t) * (size_t)w);
        if (!M.lay[i] || !M.rmin[i] || !M.rmax[i]) { map_free(); return luaL_error(L, "tmap.new: kein Speicher"); }
    }
    M.w = w; M.h = h; M.nl = nl;
    for (int i = 0; i < nl; i++) cols_update(i);
    return 0;
}

static int l_size(lua_State *L) {
    lua_pushinteger(L, M.w); lua_pushinteger(L, M.h); lua_pushinteger(L, M.nl);
    return 3;
}

static int l_set(lua_State *L) {
    int l = check_layer(L, 1);
    int tx = (int)luaL_checkinteger(L, 2), ty = (int)luaL_checkinteger(L, 3);
    int id = (int)luaL_checkinteger(L, 4);
    if ((unsigned)tx < (unsigned)M.w && (unsigned)ty < (unsigned)M.h) {
        M.lay[l][ty * M.w + tx] = (uint16_t)clampi(id, 0, 65535);
        col_update(l, tx);
    }
    return 0;
}

static int l_get(lua_State *L) {
    int l = check_layer(L, 1);
    lua_pushinteger(L, tile_at(l, (int)luaL_checkinteger(L, 2), (int)luaL_checkinteger(L, 3)));
    return 1;
}

// tmap.load(ebene, zeilen, legende [, x0=0, y0=0]) – ASCII-Karte: zeilen = { "..##", ... },
// legende = { ["#"] = id, ... }; unbekannte Zeichen = 0 (leer).
static int l_load(lua_State *L) {
    int l = check_layer(L, 1);
    luaL_checktype(L, 2, LUA_TTABLE);
    luaL_checktype(L, 3, LUA_TTABLE);
    int x0 = (int)luaL_optinteger(L, 4, 0), y0 = (int)luaL_optinteger(L, 5, 0);
    uint16_t lut[256];
    for (int c = 0; c < 256; c++) {
        char s[2] = {(char)c, 0};
        lua_getfield(L, 3, s);
        lut[c] = lua_isinteger(L, -1) ? (uint16_t)clampi((int)lua_tointeger(L, -1), 0, 65535) : 0;
        lua_pop(L, 1);
    }
    int n = (int)lua_rawlen(L, 2);
    for (int r = 0; r < n; r++) {
        lua_rawgeti(L, 2, r + 1);
        size_t len = 0;
        const char *s = lua_tolstring(L, -1, &len);
        int ty = y0 + r;
        if (s && (unsigned)ty < (unsigned)M.h)
            for (size_t i = 0; i < len; i++) {
                int tx = x0 + (int)i;
                if ((unsigned)tx < (unsigned)M.w) M.lay[l][ty * M.w + tx] = lut[(unsigned char)s[i]];
            }
        lua_pop(L, 1);
    }
    cols_update(l);
    return 0;
}

// tmap.map(ebene, bild [, x0, y0]) – Ebene aus PNG: ein Pixel pro Kachel, ID = R·256 + G (Alpha 0 = leer)
static int l_map(lua_State *L) {
    int l = check_layer(L, 1);
    const dg_image *img = dg_lua_image(L, luaL_checkstring(L, 2));
    if (!img) return luaL_error(L, "tmap.map: Bild '%s' fehlt", lua_tostring(L, 2));
    int x0 = (int)luaL_optinteger(L, 3, 0), y0 = (int)luaL_optinteger(L, 4, 0);
    const int k = img_k(img), iw = img->w / k, ih = img->h / k;  // Datenbild: logische Pixel (@2x: jedes k-te)
    for (int y = 0; y < ih; y++)
        for (int x = 0; x < iw; x++) {
            int tx = x0 + x, ty = y0 + y;
            if ((unsigned)tx >= (unsigned)M.w || (unsigned)ty >= (unsigned)M.h) continue;
            uint32_t p = img->px[y * k * img->w + x * k];
            M.lay[l][ty * M.w + tx] = (p >> 24) < 128 ? 0 : (uint16_t)(((p >> 16) & 255) << 8 | ((p >> 8) & 255));
        }
    cols_update(l);
    lua_pushinteger(L, iw);
    lua_pushinteger(L, ih);
    return 2;
}

// tmap.scan(bild) -> { tx, ty, r, g, b, tx, ty, r, g, b, ... } für alle deckenden Pixel mit r > 0
// (Objektlisten als PNG: Rot = Objektart, Grün/Blau = Parameter)
static int l_scan(lua_State *L) {
    const dg_image *img = dg_lua_image(L, luaL_checkstring(L, 1));
    lua_newtable(L);
    if (!img) return 1;
    int n = 0;
    const int k = img_k(img);  // Datenbild: logische Pixel (@2x: jedes k-te)
    for (int y = 0; y < img->h / k; y++)
        for (int x = 0; x < img->w / k; x++) {
            uint32_t p = img->px[y * k * img->w + x * k];
            if ((p >> 24) < 128 || !((p >> 16) & 255)) continue;
            lua_pushinteger(L, x); lua_rawseti(L, -2, ++n);
            lua_pushinteger(L, y); lua_rawseti(L, -2, ++n);
            lua_pushinteger(L, (p >> 16) & 255); lua_rawseti(L, -2, ++n);
            lua_pushinteger(L, (p >> 8) & 255); lua_rawseti(L, -2, ++n);
            lua_pushinteger(L, p & 255); lua_rawseti(L, -2, ++n);
        }
    return 1;
}

// tmap.tiles(bild) -> anzahl  (Kachelatlas 16×16, ID 1 = oben links, zeilenweise)
static int l_tiles(lua_State *L) {
    const dg_image *img = dg_lua_image(L, luaL_checkstring(L, 1));
    if (!img) return luaL_error(L, "tmap.tiles: Bild '%s' fehlt", lua_tostring(L, 1));
    const int aw = img->w / img_k(img), ah = img->h / img_k(img);  // logisch (@2x: HD-Echtfarbe bzw. am Gerät verkleinert)
    if (aw % TS || ah % TS) return luaL_error(L, "tmap.tiles: Atlas muss ein Vielfaches von 16 sein");
    // Neuer Kachelsatz (Zonenwechsel): alte Atlanten und Hintergründe freigeben. Dieselbe
    // Zone noch einmal (Respawn) trifft den Cache und behält ihre Hintergründe.
    n_protect = 0;
    bool have = false;
    for (int i = 0; i < n_tex; i++) if (TX[i].src == img) { have = true; break; }
    if (!have) {
        for (int i = 0; i < n_tex; i++) tex8_free(&TX[i]);
        n_tex = 0;
        M.atlas = NULL;
    }
    tex8 *t = tex8_get(img);
    if (!t) return luaL_error(L, "tmap.tiles: Atlas lässt sich nicht quantisieren");
    M.atlas = t;
    M.tpr = aw / TS;
    M.ntiles = M.tpr * (ah / TS);
    free(M.tfull);
    free(M.tcol);
    free(M.trow);
    M.tfull = calloc((size_t)M.ntiles + 1, 1);
    M.tcol = calloc((size_t)M.ntiles + 1, sizeof(int32_t));
    M.trow = calloc((size_t)M.ntiles + 1, sizeof(int32_t));
    if (!M.tfull || !M.tcol || !M.trow) return luaL_error(L, "tmap.tiles: kein Speicher");
    for (int id = 1; id <= M.ntiles; id++) {
        int a = id - 1, x0 = (a % M.tpr) * TS, y0 = (a / M.tpr) * TS;
        M.tcol[id] = x0;
        M.trow[id] = y0;
        bool full = true;
        if (t->k > 1) {  // Echtfarbe: alle k·16 × k·16 Texel ganz deckend
            const int kt = TS * t->k;
            for (int x = 0; x < kt && full; x++)
                for (int y = 0; y < kt; y++)
                    if ((t->c[0][0][(size_t)(x0 * t->k + x) * t->h + y0 * t->k + y] >> 24) != 255) { full = false; break; }
        } else
            for (int x = 0; x < TS && full; x++)
                for (int y = 0; y < TS; y++)
                    if (!t->v[0][0][(size_t)(x0 + x) * t->h + y0 + y]) { full = false; break; }
        M.tfull[id] = full;
    }
    lua_pushinteger(L, M.ntiles);
    return 1;
}

// tmap.masks(bild [, remap]) -> anzahl  (Kollisionsblatt; remap[kachel_id] = masken_id, sonst gleich)
static int l_masks(lua_State *L) {
    const dg_image *img = dg_lua_image(L, luaL_checkstring(L, 1));
    if (!img) return luaL_error(L, "tmap.masks: Bild '%s' fehlt", lua_tostring(L, 1));
    if (!build_masks(img)) return luaL_error(L, "tmap.masks: Blatt zu klein");
    free(M.remap);
    M.remap = NULL;
    M.nremap = 0;
    if (lua_istable(L, 2)) {
        int maxk = 0;
        lua_pushnil(L);
        while (lua_next(L, 2)) {
            if (lua_isinteger(L, -2)) { int k = (int)lua_tointeger(L, -2); if (k > maxk && k < 65536) maxk = k; }
            lua_pop(L, 1);
        }
        M.nremap = maxk + 1;
        M.remap = calloc((size_t)M.nremap, sizeof(uint16_t));
        lua_pushnil(L);
        while (lua_next(L, 2)) {
            if (lua_isinteger(L, -2) && lua_isinteger(L, -1)) {
                int k = (int)lua_tointeger(L, -2);
                if (k > 0 && k < M.nremap) M.remap[k] = (uint16_t)clampi((int)lua_tointeger(L, -1), 0, 65535);
            }
            lua_pop(L, 1);
        }
    }
    lua_pushinteger(L, M.nmask);
    return 1;
}

// tmap.mask(id) -> winkel_unten, flags, höhen-string (Fehlersuche/Werkzeuge)
static int l_mask(lua_State *L) {
    const tmask *m = mask_of((uint16_t)luaL_checkinteger(L, 1));
    if (!m) return 0;
    char s[TS + 1];
    for (int k = 0; k < TS; k++) s[k] = "0123456789abcdefg"[m->hd[k]];
    s[TS] = 0;
    lua_pushnumber(L, m->ang[DIR_DOWN]);
    lua_pushinteger(L, m->flags);
    lua_pushstring(L, s);
    return 3;
}

// --- Renderer -------------------------------------------------------------------------------
// Pro Spalte wird zuerst bestimmt, ab welcher Bildzeile alles verdeckt ist (volle Kacheln der
// Ebene "extend" bis zum Bildrand, deckende Hintergrund-Ebenen mit fill). Himmel und hintere
// Ebenen werden nur darüber gezeichnet – so wird fast jedes Pixel nur einmal geschrieben.
typedef struct { tex8 *t; const dg_image *img; float par, ox, oy; int haze; bool fill; } bg_layer;  // t: nur CPU-Weg

typedef struct {
    int u;             // Welt-x der Spalte (ganzzahlig)
    float uf;          // Welt-x für Hintergründe (dg_k = 1: genau u; HD: Spaltenmitte, halbe Einheiten)
    float inv;         // Welt-Einheiten pro Bildpixel (senkrecht)
    int hm, vm, lv;    // Mip-Stufen und Nebelstufe
    int32_t dv, v0;    // Welt-y-Schritt pro Zeile und Welt-y in Zeile y0 (16.16)
    float rdv;         // 1 / dv (Segmentlängen ohne Ganzzahl-Division)
    // Echtfarbe (Texturen in Dichte dg_k): eigene Mip-Stufen nach Bildpixeln je Texel, Nebel stufenlos
    int hhm, hvm;      // Stufen (nur [0][0], [1][0], [1][1], [2][1])
    float lvf;         // Nebelstufe 0..NFOG-1 ohne Rundung
} colinfo;

static struct {
    colinfo ci[DG_W];
    uint32_t sky[DG_H];
    bool has_sky;
    bg_layer bg[MAX_BG];
    int nbg;
    int layers[MAX_LAYERS], nlayers, extend;
    float cx, cy, hz;
    int y0, y1;
    uint32_t fog;
    float fogmax;
    int fmi;           // Echtfarbe: Nebelstärke 0..255 (0 = kein Nebel)
    bool hdflat;       // Echtfarbe: flache Kamera im HD-Modus – Texel 1:1, ganze Texel, nicht gefiltert
} R;

static inline int32_t tile_v0(const colinfo *c) { return c->v0; }

// Anzahl Zeilen, bis v (Schritt dv) die Grenze b erreicht (b > v): ceil((b - v) / dv) ohne Division
static inline int rows_to(int32_t b, int32_t v, const colinfo *c) {
    int32_t d = b - v;
    int n = (int)((float)d * c->rdv);
    while ((int64_t)n * c->dv < d) n++;
    while (n > 1 && (int64_t)(n - 1) * c->dv >= d) n--;
    return n;
}

// Bildspalte eines Hintergrunds: Spaltenzeiger und Texel-v (16.16) in Zeile y0
static inline const uint8_t *bg_col(const bg_layer *b, const colinfo *c, int *u_out, int32_t *v, int32_t *dv) {
    const tex8 *t = b->t;
    int hm = c->hm, w = t->w >> hm;
    int u = ifloor(c->uf - R.cx * (1.0f - b->par) + b->ox) >> hm;
    u %= w;
    if (u < 0) u += w;
    *u_out = u;
    float v0 = R.cy * b->par - b->oy + ((float)R.y0 + 0.5f - R.hz) * c->inv;
    *v = (int32_t)(v0 * 65536.0f);
    *dv = (int32_t)(c->inv * 65536.0f);
    if (*dv < 1) *dv = 1;
    return t->v[hm][c->vm] + (size_t)u * (t->h >> c->vm);
}

// erste Bildzeile, ab der dieser Hintergrund (mit fill) bis unten deckt; sonst y1
static int bg_cover(const bg_layer *b, const colinfo *c) {
    if (!b->fill) return R.y1;
    int u;
    int32_t v, dv;
    bg_col(b, c, &u, &v, &dv);
    int top = b->t->otop[c->hm][u];
    if (c->vm) {  // halbe Höhe: Deckung dieser Stufe (sonst bleiben Pixel aus dem Blockpuffer stehen)
        int t1 = b->t->otop1[c->hm][u];
        top = t1 >= (b->t->h >> 1) ? b->t->h : t1 << 1;
        if (top < b->t->ofirst[c->hm][u]) top = b->t->ofirst[c->hm][u];  // draw_bg_col beginnt erst dort
    }
    if (top >= b->t->h) return R.y1;
    int64_t need = ((int64_t)top << 16) - v;  // Zeilen bis v >= top
    if (need <= 0) return R.y0;
    int64_t k = (need + dv - 1) / dv;
    return k >= R.y1 - R.y0 ? R.y1 : R.y0 + (int)k;
}

#define BW 16  // Spalten pro Block

static void draw_bg_col(const bg_layer *b, const colinfo *c, uint32_t *buf, int ys, int ye) {
    const tex8 *t = b->t;
    const uint32_t *fp = t->fog[clampi(c->lv + b->haze, 0, NFOG - 1)];
    int vm = c->vm, H = t->h >> vm, u;
    int32_t v, dv;
    const uint8_t *col = bg_col(b, c, &u, &v, &dv);
    // nur den deckenden Teil der Bildspalte durchlaufen (durchsichtige Ränder überspringen)
    int first = t->ofirst[c->hm][u];
    if (first >= t->h) return;
    int32_t th = b->fill ? t->h << 16 : (t->olast[c->hm][u] + 1) << 16;
    int y = ys;
    v += (ys - R.y0) * dv;
    int32_t vf = first << 16;
    if (v < vf) {
        int64_t skip = ((int64_t)vf - v + dv - 1) / dv;
        if (skip >= ye - y) return;
        y += (int)skip; v += (int32_t)skip * dv;
    }
    if (v < th) {  // Zeilen bis zum Bildende vorab bestimmen: innere Schleife ohne Grenzprüfung
        int n = rows_to(th, v, c);
        if (n > ye - y) n = ye - y;
        uint32_t *dst = buf + y * BW;
        if (dv == 65536 && !vm) {
            const uint8_t *src = col + (v >> 16);
            for (int i = 0; i < n; i++, dst += BW) { uint8_t ix = src[i]; if (ix) *dst = fp[ix]; }
        } else {
            for (int i = 0; i < n; i++, v += dv, dst += BW) { uint8_t ix = col[(v >> 16) >> vm]; if (ix) *dst = fp[ix]; }
        }
        y += n;
    }
    if (b->fill && y < ye) {
        uint8_t ix = col[H - 1];
        if (ix) { uint32_t c2 = fp[ix]; for (uint32_t *dst = buf + y * BW; y < ye; y++, dst += BW) *dst = c2; }
    }
}

// erste Bildzeile, ab der Ebene l nur noch volle (deckende) Kacheln bis zum Bildrand zeigt
static int tile_cover(int l, const colinfo *c) {
    int tx = fdiv16(c->u);
    if (tx < 0 || tx >= M.w || !M.tfull) return R.y1;
    int32_t dv = (int32_t)(c->inv * 65536.0f);
    if (dv < 1) dv = 1;
    int32_t v0 = tile_v0(c);
    int32_t vb = v0 + (R.y1 - 1 - R.y0) * dv;  // Texel-v der untersten Zeile
    int ty = vb >> 20;
    if (ty < 0) return R.y1;
    if (ty >= M.h) {
        if (l != R.extend) return R.y1;
        uint16_t id = M.lay[l][(M.h - 1) * M.w + tx];
        if (!id || id > M.ntiles || !M.tfull[id]) return R.y1;
        ty = M.h - 1;
    }
    int top = ty + 1;
    for (; ty >= 0; ty--) {
        uint16_t id = M.lay[l][ty * M.w + tx];
        if (!id || id > M.ntiles || !M.tfull[id]) break;
        top = ty;
    }
    if (top > (vb >> 20)) return R.y1;
    int64_t need = ((int64_t)top << 20) - v0;
    if (need <= 0) return R.y0;
    int64_t k = (need + dv - 1) / dv;
    return k >= R.y1 - R.y0 ? R.y1 : R.y0 + (int)k;
}

// buf: Spaltenzeiger im Blockpuffer (Zeile y bei buf[y * BW]); direct: gleich in den Bildspeicher (Spalte sx)
static void draw_tile_col(int l, const colinfo *c, uint32_t *buf, bool direct, int sx, int ys, int ye) {
    const tex8 *t = M.atlas;
    const uint16_t *map = M.lay[l];
    int tx = fdiv16(c->u);
    if (tx < 0 || tx >= M.w || ys >= ye) return;
    int cu = c->u & 15;
    int hm = c->hm, vm = c->vm, H = t->h >> vm;
    const uint8_t *vdata = t->v[hm][vm];
    const uint32_t *fp = t->fog[c->lv];
    bool ext = (l == R.extend);
    int32_t dv = c->dv;
    int32_t v = tile_v0(c) + (ys - R.y0) * dv;
    int y = ys;
    int rmin = M.rmin[l][tx], rmax = M.rmax[l][tx];
    if (rmin > rmax) return;                               // Spalte leer
    if (!(ext && rmax == M.h - 1)) {                       // unterhalb der letzten Kachel: Schluss
        int64_t end = (((int64_t)rmax + 1) << 20) - v;
        if (end <= 0) return;
        int64_t k = (end + dv - 1) / dv;
        if (k < ye - y) ye = y + (int)k;
    }
    if (v < ((int32_t)rmin << 20)) {                       // bis zur ersten Kachel überspringen
        int64_t skip = ((((int64_t)rmin) << 20) - v + dv - 1) / dv;
        if (skip >= ye - y) return;
        y += (int)skip; v += (int32_t)skip * dv;
    }
    while (y < ye) {
        int ty = v >> 20;
        int n = dv == 65536 ? 16 - ((v >> 16) & 15) : rows_to((ty + 1) << 20, v, c);
        if (n > ye - y) n = ye - y;
        if (ty >= M.h) {
            if (!ext) break;
            ty = M.h - 1;
        }
        uint16_t id = map[ty * M.w + tx];
        if (id && id <= M.ntiles) {
            int colx = (M.tcol[id] + cu) >> hm;
            int rowy = M.trow[id] >> vm;
            const uint8_t *col = vdata + (size_t)colx * H + rowy;
            int32_t vv = v;
            if (direct) {
                uint32_t *dst = dg_fb + y * DG_W + sx;
                for (int i = 0; i < n; i++, vv += dv, dst += DG_W) {
                    uint8_t ix = col[((vv >> 16) & 15) >> vm];
                    if (ix) *dst = fp[ix];
                }
            } else if (dv == 65536 && !vm) {  // Maßstab 1: Texel der Reihe nach
                uint32_t *dst = buf + y * BW;
                const uint8_t *src = col + ((vv >> 16) & 15);
                if (M.tfull[id]) for (int i = 0; i < n; i++, dst += BW) *dst = fp[src[i]];
                else for (int i = 0; i < n; i++, dst += BW) { uint8_t ix = src[i]; if (ix) *dst = fp[ix]; }
            } else {
                uint32_t *dst = buf + y * BW;
                for (int i = 0; i < n; i++, vv += dv, dst += BW) {
                    uint8_t ix = col[((vv >> 16) & 15) >> vm];
                    if (ix) *dst = fp[ix];
                }
            }
        }
        v += n * dv;
        y += n;
    }
}

// --- Echtfarbe: Spalten zeichnen -----------------------------------------------------------
// Texel vormultipliziert (0xAARRGGBB, Farbe ≤ Alpha), Ziel 0x00RRGGBB deckend. Gepackt: Rot/Blau und Alpha/Grün je
// in zwei 16-Bit-Bahnen, also zwei Multiplikationen je Mischung.
static inline uint32_t pm_lerp(uint32_t p, uint32_t q, int f) {  // f 0..256 (Anteil q)
    uint32_t rb = (((p & 0xFF00FF) * (uint32_t)(256 - f) + (q & 0xFF00FF) * (uint32_t)f) >> 8) & 0xFF00FF;
    uint32_t ag = (((p >> 8) & 0xFF00FF) * (uint32_t)(256 - f) + ((q >> 8) & 0xFF00FF) * (uint32_t)f) & 0xFF00FF00;
    return rb | ag;
}

static inline uint32_t pm_scale(uint32_t c, uint32_t m) {  // Farbe × m (0..256)
    return (((c & 0xFF00FF) * m >> 8) & 0xFF00FF) | (((c & 0xFF00) * m >> 8) & 0xFF00);
}

// Texel s (vormultipliziert) mit Nebel amt (0..256, Nebelfarbe fogc) über das Ziel d legen
static inline uint32_t pm_put(uint32_t d, uint32_t s, int amt, uint32_t fogc) {
    uint32_t a = s >> 24;
    if (amt) s = pm_lerp(s, (a == 255 ? fogc : pm_scale(fogc, a + (a >> 7))) | (s & 0xFF000000), amt);
    if (a == 255) return s & 0xFFFFFF;
    return (s & 0xFFFFFF) + pm_scale(d, 256 - (a + (a >> 7)));  // Kanäle laufen nicht über (Farbe ≤ Alpha)
}

static const uint32_t ZERO_COL[64];  // leere Kachelspalte (bis 32 Texel + Nachbar)

// n Bildzeilen (Abstand stride) aus der Texelspalte A (und B mit Gewicht fx, 0 = nur A) ab Texelzeile y (16.16,
// Abtastpunkt schon um einen halben Texel verschoben) mit Schritt dy. Gelesen werden die Zeilen y>>16 und eine darunter
// (außer im 1:1-Fall) – der Aufrufer sorgt dafür, dass beide in A/B liegen.
static void span_hd(uint32_t *dst, int stride, int n, const uint32_t *A, const uint32_t *B, int fx, int32_t y, int32_t dy,
                    int amt, uint32_t fogc) {
    if (!fx && dy == 65536 && !(y & 0xFFFF)) {  // 1:1 (flache Kamera): Texel der Reihe nach
        const uint32_t *s = A + (y >> 16);
        if (!amt) {
            for (int i = 0; i < n; i++, dst += stride) {
                uint32_t p = s[i], a = p >> 24;
                if (a == 255) *dst = p & 0xFFFFFF;
                else if (a) *dst = (p & 0xFFFFFF) + pm_scale(*dst, 256 - (a + (a >> 7)));
            }
        } else
            for (int i = 0; i < n; i++, dst += stride) { uint32_t p = s[i]; if (p) *dst = pm_put(*dst, p, amt, fogc); }
        return;
    }
    if (!fx) {  // nur senkrecht gefiltert
        for (int i = 0; i < n; i++, y += dy, dst += stride) {
            int r = y >> 16;
            uint32_t a0 = A[r], a1 = A[r + 1];
            if (!(a0 | a1)) continue;
            uint32_t p = a0 == a1 ? a0 : pm_lerp(a0, a1, (y >> 8) & 255);
            if (p) *dst = pm_put(*dst, p, amt, fogc);
        }
        return;
    }
    // bilinear: erst waagerecht (Zeilen r und r+1 der beiden Spalten), dann senkrecht. Die waagerecht gemischten Zeilen
    // werden weitergereicht – bei ≤ 1 Texel je Bildzeile braucht ein Pixel höchstens eine neue Mischung statt zwei.
    int rc = (y >> 16) - 2;
    uint32_t h0 = 0, h1 = 0;
    for (int i = 0; i < n; i++, y += dy, dst += stride) {
        int r = y >> 16;
        if (r != rc) {
            uint32_t a1 = A[r + 1], b1 = B[r + 1];
            if (r == rc + 1) h0 = h1;
            else { uint32_t a0 = A[r], b0 = B[r]; h0 = a0 == b0 ? a0 : pm_lerp(a0, b0, fx); }
            h1 = a1 == b1 ? a1 : pm_lerp(a1, b1, fx);
            rc = r;
        }
        uint32_t p = h0 == h1 ? h0 : pm_lerp(h0, h1, (y >> 8) & 255);
        if (p) *dst = pm_put(*dst, p, amt, fogc);
    }
}

// Nebelmenge (0..256) zur stufenlosen Nebelstufe l (wie tex8_fog: l·fm/(NFOG−1), dann +1/128)
static inline int hd_fog(float l) {
    if (!R.fmi || l <= 0) return 0;
    if (l > NFOG - 1) l = NFOG - 1;
    int amt = (int)(l * (float)R.fmi / (NFOG - 1) + 0.5f);
    return amt + (amt >> 7);
}

static inline int64_t rows_until(int64_t b, int64_t v, int32_t dv) {  // Zeilen, bis v (Schritt dv) b erreicht: ⌈(b−v)/dv⌉
    return b <= v ? 0 : (b - v + dv - 1) / dv;
}

// Abtastung einer Echtfarb-Ebene in einer Bildspalte: Texelspalten u0/u1 (Stufe hm) mit Gewicht fx für u1,
// Texelzeile y (16.16, Stufe vm, minus halber Texel) in Bildzeile R.y0, Schritt dy
typedef struct { int u0, u1, fx; int64_t y; int32_t dy; } hsamp;

static void hd_samp(float xw, float yw, int k, const colinfo *c, hsamp *s) {
    if (R.hdflat) {  // 1:1: ganze Texel (wie bisher ganze Welteinheiten), nichts gefiltert
        s->u0 = ifloor(xw * k);
        s->fx = 0;
        s->y = (int64_t)floorf(yw * k) << 16;
        s->dy = 65536;
    } else {
        float X = xw * k / (float)(1 << c->hhm) - 0.5f;
        int u = ifloor(X);
        int fx = (int)((X - (float)u) * 256.0f + 0.5f);
        if (fx >= 256) { u++; fx = 0; }
        s->u0 = u;
        s->fx = fx;
        float sv = (float)k / (float)(1 << c->hvm);
        s->y = (int64_t)floorf((yw * sv - 0.5f) * 65536.0f);
        s->dy = (int32_t)(c->inv * sv * 65536.0f);
        if (s->dy < 1) s->dy = 1;
    }
    s->u1 = s->fx ? s->u0 + 1 : s->u0;
}

static void bg_samp_hd(const bg_layer *b, const colinfo *c, hsamp *s) {
    const tex8 *t = b->t;
    hd_samp(c->uf - R.cx * (1.0f - b->par) + b->ox, R.cy * b->par - b->oy + ((float)R.y0 + 0.5f - R.hz) * c->inv, t->k, c, s);
    int w = t->w >> c->hhm;  // waagerecht gekachelt
    s->u0 %= w;
    if (s->u0 < 0) s->u0 += w;
    s->u1 = s->fx ? (s->u0 + 1 == w ? 0 : s->u0 + 1) : s->u0;
}

static int bg_cover_hd(const bg_layer *b, const colinfo *c) {
    if (!b->fill) return R.y1;
    hsamp s;
    bg_samp_hd(b, c, &s);
    const int32_t *ct = b->t->ctop[c->hhm][c->hvm];
    int top = ct[s.u0] > ct[s.u1] ? ct[s.u0] : ct[s.u1];
    if (top >= (b->t->h >> c->hvm)) return R.y1;
    int64_t k = rows_until((int64_t)top << 16, s.y, s.dy);  // obere Abtastzeile deckend
    return k >= R.y1 - R.y0 ? R.y1 : R.y0 + (int)k;
}

// eine Texelzeile r einer Hintergrundspalte (oberhalb durchsichtig, unterhalb mit fill die letzte Zeile)
static inline uint32_t bg_tap(const uint32_t *col, int64_t r, int H, bool fill) {
    return r < 0 ? 0 : r < H ? col[r] : fill ? col[H - 1] : 0;
}

static void draw_bg_col_hd(const bg_layer *b, const colinfo *c, uint32_t *dst, int stride, int ys, int ye) {
    const tex8 *t = b->t;
    const int hm = c->hhm, vm = c->hvm, H = t->h >> vm;
    hsamp s;
    bg_samp_hd(b, c, &s);
    const uint32_t *A = t->c[hm][vm] + (size_t)s.u0 * H, *B = t->c[hm][vm] + (size_t)s.u1 * H;
    int first = t->cfirst[hm][vm][s.u0], last = t->clast[hm][vm][s.u0];
    if (t->cfirst[hm][vm][s.u1] < first) first = t->cfirst[hm][vm][s.u1];
    if (t->clast[hm][vm][s.u1] > last) last = t->clast[hm][vm][s.u1];
    if (first >= H) return;  // Spalte leer (mit fill auch die letzte Zeile)
    const int amt = hd_fog(c->lvf + (float)b->haze);
    const uint32_t fogc = R.fog & 0xFFFFFF;
    int y = ys;
    int64_t Y = s.y + (int64_t)(ys - R.y0) * s.dy;
    // bis zur ersten sichtbaren Zeile überspringen (auch die untere Abtastzeile noch leer)
    int64_t k0 = rows_until((int64_t)(first - 1) * 65536, Y, s.dy);
    if (k0 >= ye - y) return;
    y += (int)k0; Y += k0 * s.dy;
    // oberer Rand (obere Abtastzeile über dem Bild): einzeln
    for (; y < ye && Y < 0; y++, Y += s.dy) {
        int64_t r = Y >> 16;
        int f = (int)((Y >> 8) & 255);
        uint32_t p = pm_lerp(pm_lerp(bg_tap(A, r, H, b->fill), bg_tap(A, r + 1, H, b->fill), f),
                             pm_lerp(bg_tap(B, r, H, b->fill), bg_tap(B, r + 1, H, b->fill), f), s.fx);
        if (p) dst[y * stride] = pm_put(dst[y * stride], p, amt, fogc);
    }
    // Inneres: beide Abtastzeilen im Bild (ohne fill: nur bis zur letzten sichtbaren Zeile)
    const bool exact = !s.fx && s.dy == 65536 && !(Y & 0xFFFF);
    int lim = b->fill ? H - 1 : (last + 1 < H - 1 ? last + 1 : H - 1);
    if (exact && (b->fill || last == H - 1)) lim = H;  // 1:1 liest nur die obere Zeile
    if (y < ye && Y < ((int64_t)lim << 16)) {
        int64_t n = rows_until((int64_t)lim << 16, Y, s.dy);
        if (n > ye - y) n = ye - y;
        span_hd(dst + y * stride, stride, (int)n, A, B, s.fx, (int32_t)Y, s.dy, amt, fogc);
        y += (int)n; Y += n * s.dy;
    }
    if (y >= ye) return;
    if (b->fill) {  // unter dem Bild: letzte Zeile wiederholen
        uint32_t p = pm_lerp(A[H - 1], B[H - 1], s.fx);
        if (p) for (uint32_t *d = dst + y * stride; y < ye; y++, d += stride) *d = pm_put(*d, p, amt, fogc);
        return;
    }
    for (; y < ye && (Y >> 16) <= last; y++, Y += s.dy) {  // unterer Rand (obere Abtastzeile noch sichtbar)
        int64_t r = Y >> 16;
        int f = (int)((Y >> 8) & 255);
        uint32_t p = pm_lerp(pm_lerp(bg_tap(A, r, H, false), bg_tap(A, r + 1, H, false), f),
                             pm_lerp(bg_tap(B, r, H, false), bg_tap(B, r + 1, H, false), f), s.fx);
        if (p) dst[y * stride] = pm_put(dst[y * stride], p, amt, fogc);
    }
}

// Kachelebene in Echtfarbe: Texel-Größe einer Kachel je Stufe = TS·k >> hm bzw. >> vm (k Zweierpotenz)
static inline int ilog2i(int v) { int s = 0; while ((1 << (s + 1)) <= v) s++; return s; }

static void tile_samp_hd(const colinfo *c, hsamp *s) {
    hd_samp(c->uf, R.cy + ((float)R.y0 + 0.5f - R.hz) * c->inv, M.atlas->k, c, s);
}

// Spaltenanfang (Zeile 0 der Kachel) der Texelspalte cu in Kachel (tx, ty) der Ebene l, NULL = leer
static inline const uint32_t *tile_colp(int l, int tx, int ty, int cu, bool ext, int hm, int vm, int H) {
    if ((unsigned)tx >= (unsigned)M.w || ty < 0) return NULL;
    if (ty >= M.h) {
        if (!ext) return NULL;
        ty = M.h - 1;
    }
    uint16_t id = M.lay[l][ty * M.w + tx];
    if (!id || id > M.ntiles) return NULL;
    const int k = M.atlas->k;
    return M.atlas->c[hm][vm] + (size_t)(((M.tcol[id] * k) >> hm) + cu) * H + ((M.trow[id] * k) >> vm);
}

static inline uint32_t tile_tap(int l, int64_t u, int64_t r, bool ext, int hm, int vm, int H, int ws, int hs) {
    if (u < 0 || r < 0) return 0;
    const uint32_t *p = tile_colp(l, (int)(u >> ws), (int)(r >> hs), (int)(u & ((1 << ws) - 1)), ext, hm, vm, H);
    return p ? p[r & ((1 << hs) - 1)] : 0;
}

static void draw_tile_col_hd(int l, const colinfo *c, uint32_t *dst, int stride, int ys, int ye) {
    if (ys >= ye) return;
    const tex8 *t = M.atlas;
    const int hm = c->hhm, vm = c->hvm, H = t->h >> vm;
    const int ks = ilog2i(TS * t->k), ws = ks - hm, hs = ks - vm;  // Kachelbreite/-höhe der Stufe als Shift
    const bool ext = (l == R.extend);
    hsamp s;
    tile_samp_hd(c, &s);
    const int tx0 = s.u0 >> ws, tx1 = s.u1 >> ws, cu0 = s.u0 & ((1 << ws) - 1), cu1 = s.u1 & ((1 << ws) - 1);
    // belegte Kachelzeilen der beiden Kartenspalten
    int rmin = M.h, rmax = -1;
    for (int i = 0; i < 2; i++) {
        int tx = i ? tx1 : tx0;
        if ((unsigned)tx >= (unsigned)M.w) continue;
        if (M.rmin[l][tx] < rmin) rmin = M.rmin[l][tx];
        if (M.rmax[l][tx] > rmax) rmax = M.rmax[l][tx];
    }
    if (rmin > rmax) return;
    const int amt = hd_fog(c->lvf);
    const uint32_t fogc = R.fog & 0xFFFFFF;
    int y = ys;
    int64_t Y = s.y + (int64_t)(ys - R.y0) * s.dy;
    const bool exact = !s.fx && s.dy == 65536 && !(Y & 0xFFFF);
    if (!(ext && rmax == M.h - 1)) {  // unterhalb der letzten Kachel: Schluss
        int64_t k = rows_until((int64_t)(rmax + 1) << (hs + 16), Y, s.dy);
        if (k < ye - y) ye = y + (int)k;
    }
    {   // bis zur ersten Kachel überspringen (untere Abtastzeile erreicht sie)
        int64_t k = rows_until((((int64_t)rmin << hs) - (exact ? 0 : 1)) * 65536, Y, s.dy);
        if (k >= ye - y) return;
        y += (int)k; Y += k * s.dy;
    }
    const int th = 1 << hs;
    while (y < ye) {
        int64_t r0 = Y >> 16;
        int64_t ty = r0 >> hs;
        if (ty >= M.h && !ext) break;
        int64_t tbase = ty * th;
        int64_t bnd = (tbase + th - (exact ? 0 : 1)) * 65536;  // ab hier liegt die untere Abtastzeile in der nächsten Kachel
        int n;
        if (Y < bnd) {
            int64_t m = rows_until(bnd, Y, s.dy);
            n = m > ye - y ? ye - y : (int)m;
            const uint32_t *pa = tile_colp(l, tx0, (int)ty, cu0, ext, hm, vm, H);
            const uint32_t *pb = s.fx ? tile_colp(l, tx1, (int)ty, cu1, ext, hm, vm, H) : pa;
            if (pa || pb)
                span_hd(dst + y * stride, stride, n, pa ? pa : ZERO_COL, pb ? pb : ZERO_COL, s.fx, (int32_t)(Y - tbase * 65536),
                        s.dy, amt, fogc);
        } else {  // Kachelgrenze zwischen den beiden Abtastzeilen: einzeln, vier Kacheln nachschlagen
            int64_t m = rows_until(bnd + 65536, Y, s.dy);
            n = m > ye - y ? ye - y : (int)m;
            if (n < 1) n = 1;
            int64_t YY = Y;
            for (int i = 0; i < n; i++, YY += s.dy) {
                int64_t r = YY >> 16;
                int f = (int)((YY >> 8) & 255);
                uint32_t a0 = tile_tap(l, s.u0, r, ext, hm, vm, H, ws, hs), a1 = tile_tap(l, s.u0, r + 1, ext, hm, vm, H, ws, hs);
                uint32_t b0 = s.fx ? tile_tap(l, s.u1, r, ext, hm, vm, H, ws, hs) : a0;
                uint32_t b1 = s.fx ? tile_tap(l, s.u1, r + 1, ext, hm, vm, H, ws, hs) : a1;
                uint32_t p = pm_lerp(pm_lerp(a0, a1, f), pm_lerp(b0, b1, f), s.fx);
                if (p) dst[(y + i) * stride] = pm_put(dst[(y + i) * stride], p, amt, fogc);
            }
        }
        y += n;
        Y += (int64_t)n * s.dy;
    }
}

// erste Bildzeile, ab der die Echtfarb-Ebene l in beiden Abtastspalten nur volle Kacheln bis zum Bildrand zeigt
static int tile_full_top(int l, int tx, int64_t tyb) {  // oberste Kachelzeile der vollen Folge, die tyb enthält; -1 = keine
    if (tx < 0 || tx >= M.w || tyb < 0) return -1;
    int ty = (int)tyb;
    if (tyb >= M.h) {
        if (l != R.extend) return -1;
        uint16_t id = M.lay[l][(M.h - 1) * M.w + tx];
        if (!id || id > M.ntiles || !M.tfull[id]) return -1;
        ty = M.h - 1;
    }
    int top = ty + 1;
    for (; ty >= 0; ty--) {
        uint16_t id = M.lay[l][ty * M.w + tx];
        if (!id || id > M.ntiles || !M.tfull[id]) break;
        top = ty;
    }
    return top > (tyb < M.h ? tyb : M.h - 1) ? -1 : top;
}

static int tile_cover_hd(int l, const colinfo *c) {
    if (!M.tfull) return R.y1;
    const int ks = ilog2i(TS * M.atlas->k), ws = ks - c->hhm, hs = ks - c->hvm;
    hsamp s;
    tile_samp_hd(c, &s);
    int64_t Yb = s.y + (int64_t)(R.y1 - 1 - R.y0) * s.dy;
    int64_t tyb = ((Yb >> 16) + (R.hdflat ? 0 : 1)) >> hs;  // Kachelzeile der untersten Abtastzeile
    int top = tile_full_top(l, s.u0 >> ws, tyb);
    if (top < 0) return R.y1;
    if (s.fx) {
        int t2 = tile_full_top(l, s.u1 >> ws, tyb);
        if (t2 < 0) return R.y1;
        if (t2 > top) top = t2;
    }
    int64_t k = rows_until((int64_t)top << (hs + 16), s.y, s.dy);
    return k >= R.y1 - R.y0 ? R.y1 : R.y0 + (int)k;
}

typedef struct { int c0, c1; bool overlay; } render_job;

// Echtfarbe oder 8-Bit-Palette je Ebene
static inline bool atlas_hd(void) { return M.atlas && M.atlas->k > 1; }

static inline void draw_tile_any(int l, const colinfo *c, uint32_t *buf, bool direct, int sx, int ys, int ye) {
    if (atlas_hd()) {
        if (direct) draw_tile_col_hd(l, c, dg_fb + sx, DG_W, ys, ye);
        else draw_tile_col_hd(l, c, buf, BW, ys, ye);
    } else
        draw_tile_col(l, c, buf, direct, sx, ys, ye);
}

static void render_cols(void *arg) {
    const render_job *j = arg;
    uint32_t blk[DG_H * BW];
    for (int b = j->c0; b < j->c1; b += BW) {
        int n = j->c1 - b < BW ? j->c1 - b : BW;
        if (j->overlay) {  // nur deckende Texel direkt in den Bildspeicher (dünne Vordergrund-Ebenen)
            for (int k = 0; k < n; k++)
                for (int i = 0; i < R.nlayers; i++) draw_tile_any(R.layers[i], &R.ci[b + k], NULL, true, b + k, R.y0, R.y1);
            continue;
        }
        for (int k = 0; k < n; k++) {
            uint32_t *col = blk + k;  // Zeile y: col[y * BW]
            const colinfo *c = &R.ci[b + k];
            // Verdeckung: Hauptebene (extend) und deckende Hintergründe, von vorn nach hinten
            int cov_tiles = R.extend >= 0 ? (atlas_hd() ? tile_cover_hd(R.extend, c) : tile_cover(R.extend, c)) : R.y1;
            int lim[MAX_BG + 1];
            int m = cov_tiles;
            for (int i = R.nbg - 1; i >= 0; i--) {
                lim[i + 1] = m;           // Ebene i zeichnet nur bis zur Deckung der Ebenen davor
                int cv = R.bg[i].t->k > 1 ? bg_cover_hd(&R.bg[i], c) : bg_cover(&R.bg[i], c);
                if (cv < m) m = cv;
            }
            // Himmel (bzw. altes Bild) zuerst als unterste Schicht: Hintergründe und Kacheln liegen auch oberhalb
            // der Deckungsgrenze (Wolken, Loopings, hohe Plattformen) und dürfen nicht überschrieben werden
            if (R.has_sky) for (int y = R.y0; y < m; y++) col[y * BW] = R.sky[y];
            else for (int y = R.y0; y < m; y++) col[y * BW] = dg_fb[y * DG_W + b + k];
            for (int i = 0; i < R.nbg; i++) {
                if (R.bg[i].t->k > 1) draw_bg_col_hd(&R.bg[i], c, col, BW, R.y0, lim[i + 1]);
                else draw_bg_col(&R.bg[i], c, col, R.y0, lim[i + 1]);
            }
            for (int i = 0; i < R.nlayers; i++) {
                int l = R.layers[i];
                draw_tile_any(l, c, col, false, 0, R.y0, l == R.extend ? R.y1 : cov_tiles);
            }
        }
        // Ausschreiben: 64-Byte-Kopien
        for (int y = R.y0; y < R.y1; y++) {
            uint32_t *row = dg_fb + y * DG_W + b;
            const uint32_t *src = blk + y * BW;
            if (n == BW) memcpy(row, src, BW * 4);
            else for (int k = 0; k < n; k++) row[k] = src[k];
        }
    }
}

// Spaltenstreifen auf allen Kernen (dg_par_for, gemeinsamer Zähler): je Stück RCOLS Spalten (ganze Blöcke)
#define RCOLS (2 * BW)
static void render_strip(int i, void *ctx) {
    render_job j = {i * RCOLS, (i + 1) * RCOLS < DG_W ? (i + 1) * RCOLS : DG_W, *(const bool *)ctx};
    render_cols(&j);
}

#if TMAP_G2D
// --- GPU-Weg (dg_g2d, Paket E1) ----------------------------------------------------------------
// Kein Schreiben in dg_fb, kein Rücklesen: Himmel, Hintergründe und Kachelebenen als texturierte Vierecke in der
// Reihenfolge des CPU-Wegs (Himmel, Hintergründe 1..n, Ebenen wie in layers). Die Spielebene liegt im Fluchtblick
// perspektivisch: senkrechte Weltlinien bleiben senkrecht, waagerechte bleiben gerade. Jede Kachel wird darum ein Viereck
// mit den projizierten Ecken (innen affin – bei 16 Einheiten Breite unsichtbar), Hintergründe Streifen zu 32 Einheiten.
// Nebel als Tönung (dg_g2d mischt vormultipliziert wie pm_put), Stärke aus der Bildspalte der Viereckmitte.
// Bilder: @2x linear gefiltert, 1×-Pixelgrafik nächster Punkt; flache Kamera: Vierecke auf ganzen Bildpixeln (1:1).
static bool project(float wx, float wy, float depth, float *sx, float *sy, float *s, float *hs);

static uint32_t sky_px[DG_H];
static dg_image sky_img = {1, DG_H, sky_px, 1};

static void g2d_fog(g2d_paint *p, float sx, int haze) {
    const colinfo *c = &R.ci[clampi((int)sx, 0, DG_W - 1)];
    p->tint = R.fog & 0xFFFFFF;
    p->tintamt = hd_fog(c->lvf + (float)haze);
}

// senkrechte Weltlinie wx auf dem Bild: Spalte sx, Bildzeile = a + wy·b
static bool g2d_edge(float wx, float *sx, float *a, float *b) {
    float sy, s, hs;
    if (!project(wx, V.cy, 1.0f, sx, &sy, &s, &hs)) return false;
    *b = s;
    *a = sy - V.cy * s;
    return true;
}

// sichtbarer Bereich der Spielebene (Welt), etwas großzügig
static void g2d_view(float *wx0, float *wx1, float *wy0, float *wy1) {
    const colinfo *a = &R.ci[0], *b = &R.ci[DG_W - 1];
    *wx0 = a->uf - 1.0f;
    *wx1 = b->uf + 1.0f;
    float t0 = ((float)R.y0 - R.hz) * a->inv, t1 = ((float)R.y0 - R.hz) * b->inv;  // Bildrand oben/unten an beiden Rändern
    float b0 = ((float)R.y1 - R.hz) * a->inv, b1 = ((float)R.y1 - R.hz) * b->inv;
    *wy0 = R.cy + (t0 < t1 ? t0 : t1) - 1.0f;
    *wy1 = R.cy + (b0 > b1 ? b0 : b1) + 1.0f;
}

// Verdeckung auf der GPU (kein Tiefenpuffer, keine Spaltenlisten): Was unter der Hauptebene (extend) liegt, wird gar nicht
// erst gezeichnet. g2d_cover_wy liefert die Welt-y, ab der extend in allen Kartenspalten [wxa, wxb] nur volle Kacheln
// bis zum unteren Bildrand zeigt (1e30 = keine Deckung). Gilt nur für Ebenen, die vor extend gezeichnet werden.
static int g2d_ext;  // render_g2d: Position von extend in layers (-1 = nicht gezeichnet)

static float g2d_cover_wy(float wxa, float wxb, float wyb) {
    if (g2d_ext < 0 || !M.tfull) return 1e30f;
    int a = fdiv16(ifloor(wxa)), b = fdiv16(ifloor(wxb)), top = 0;
    int64_t tyb = fdiv16(ifloor(wyb));
    for (int tx = a; tx <= b; tx++) {
        int t = tile_full_top(R.extend, tx, tyb);
        if (t < 0) return 1e30f;
        if (t > top) top = t;
    }
    return (float)(top * TS);
}

static void g2d_tiles(int l, bool behind) {  // behind: wird vor extend gezeichnet (darf unter dessen Deckung enden)
    const dg_image *img = M.atlas->src;
    const int ik = img_k(img);
    const bool lin = ik > 1;
    g2d_texref tr;
    if (!g2d_image_ref(img, lin, &tr)) return;
    float wx0, wx1, wy0, wy1;
    g2d_view(&wx0, &wx1, &wy0, &wy1);
    int tx0 = clampi(fdiv16(ifloor(wx0)), 0, M.w - 1), tx1 = clampi(fdiv16(ifloor(wx1)), 0, M.w - 1);
    int ty0 = fdiv16(ifloor(wy0)), ty1 = fdiv16(ifloor(wy1));
    if (ty0 < 0) ty0 = 0;
    const bool ext = l == R.extend;
    const float in = lin && !R.hdflat ? 0.5f : 0.0f;  // Fluchtblick linear: einen halben Texel innen (keine Nachbarkachel)
    const float ts = (float)(TS * ik);
    g2d_paint p = G2D_PAINT_DEFAULT;
    for (int tx = tx0; tx <= tx1; tx++) {
        int rmin = M.rmin[l][tx], rmax = M.rmax[l][tx];
        if (rmin > rmax) continue;
        int a = ty0 > rmin ? ty0 : rmin, b = ext && rmax == M.h - 1 ? ty1 : (ty1 < rmax ? ty1 : rmax);
        if (behind) {
            float cw = g2d_cover_wy((float)(tx * TS), (float)(tx * TS + TS - 1), wy1);
            if (cw < 1e29f && (int)(cw / TS) - 1 < b) b = (int)(cw / TS) - 1;
        }
        if (a > b) continue;
        float xl, al, bl, xr, ar, br;
        if (!g2d_edge((float)(tx * TS), &xl, &al, &bl) || !g2d_edge((float)(tx * TS + TS), &xr, &ar, &br)) continue;
        if (xr < 0 || xl > DG_W) continue;
        g2d_fog(&p, (xl + xr) * 0.5f, 0);
        for (int ty = a; ty <= b; ty++) {
            uint16_t id = M.lay[l][(ty < M.h ? ty : M.h - 1) * M.w + tx];
            if (!id || id > M.ntiles) continue;
            float y0 = (float)(ty * TS), y1 = y0 + TS;
            float xy[8] = {xl, al + y0 * bl, xr, ar + y0 * br, xr, ar + y1 * br, xl, al + y1 * bl};
            float u0 = (float)(M.tcol[id] * ik) + in, v0 = (float)(M.trow[id] * ik) + in;
            float u1 = u0 + ts - 2 * in, v1 = v0 + ts - 2 * in;
            float uv[8] = {u0, v0, u1, v0, u1, v1, u0, v1};
            g2d_quad(&tr, xy, uv, &p);
        }
    }
}

static bool g2d_lastrow_opaque(const dg_image *img) {  // fill deckt nur, wenn die letzte Bildzeile ganz deckt
    const uint32_t *r = img->px + (size_t)(img->h - 1) * img->w;
    for (int x = 0; x < img->w; x++) if ((r[x] >> 24) != 255) return false;
    return true;
}

// cut: Welt-y, ab der Hintergründe davor (mit fill) schon alles verdecken
static void g2d_bg(const bg_layer *b, float cut) {
    const dg_image *img = b->img;
    const int ik = img_k(img);
    g2d_texref tr;
    if (!g2d_image_ref(img, ik > 1, &tr)) return;
    const float bw = (float)(img->w / ik), bh = (float)(img->h / ik);
    // Bild-u -> Welt-x: + xs, Bild-v -> Welt-y: + ys (wie bg_col: u = Welt-x − cx·(1−par) + ox)
    float xs = R.cx * (1.0f - b->par) - b->ox, ys = R.cy * (1.0f - b->par) + b->oy;
    if (R.hdflat) {  // 1:1 wie der CPU-Weg: ganze Bildpixel (sonst wird das Bild durch das lineare Filtern weich)
        const float k = (float)V.k;
        xs = (floorf((xs - V.cx) * k + 0.5f)) / k + V.cx;
        ys = (floorf((ys - V.cy) * k + 0.5f)) / k + V.cy;
    }
    float wx0, wx1, wy0, wy1;
    g2d_view(&wx0, &wx1, &wy0, &wy1);
    const float ch = V.yaw == 0 ? bw : 32.0f;  // Streifenbreite (Bildpixel, logisch)
    g2d_paint p = G2D_PAINT_DEFAULT;
    float u = floorf((wx0 - xs) / bw) * bw, ue = wx1 - xs;
    for (int guard = 0; u < ue && guard < 4096; guard++) {
        float per = floorf(u / bw) * bw, lu0 = u - per, lu1 = lu0 + ch < bw ? lu0 + ch : bw;
        float w = lu1 - lu0;
        if (w <= 0) { u = per + bw; continue; }
        float xl, al, bl, xr, ar, br;
        if (g2d_edge(u + xs, &xl, &al, &bl) && g2d_edge(u + w + xs, &xr, &ar, &br) && xr >= 0 && xl <= DG_W) {
            g2d_fog(&p, (xl + xr) * 0.5f, b->haze);
            // unten abschneiden, was die Hauptebene oder ein Hintergrund davor ohnehin verdeckt (1 Einheit Überlappung)
            float ca = u + xs > wx0 ? u + xs : wx0, cb = u + w + xs < wx1 ? u + w + xs : wx1;
            float cw = g2d_cover_wy(ca, cb, wy1);
            if (cut < cw) cw = cut;
            cw += 1.0f;
            float t = ys, d = ys + bh, dc = d < cw ? d : cw;
            if (dc > t) {
                float vb = (dc - t) * ik;
                float xy[8] = {xl, al + t * bl, xr, ar + t * br, xr, ar + dc * br, xl, al + dc * bl};
                float uv[8] = {lu0 * ik, 0, lu1 * ik, 0, lu1 * ik, vb, lu0 * ik, vb};
                g2d_quad(&tr, xy, uv, &p);
            }
            float fe = wy1 < cw ? wy1 : cw;
            if (b->fill && fe > d) {  // unter dem Bild: letzte Bildzeile gestreckt bis zum Bildrand (bzw. zur Deckung)
                float vl = bh * ik - 0.5f;
                float xy2[8] = {xl, al + d * bl, xr, ar + d * br, xr, ar + fe * br, xl, al + fe * bl};
                float uv2[8] = {lu0 * ik, vl, lu1 * ik, vl, lu1 * ik, vl, lu0 * ik, vl};
                g2d_quad(&tr, xy2, uv2, &p);
            }
        }
        u += w;
    }
}

static void render_g2d(bool overlay) {
    if (!overlay && R.has_sky) {
        bool dirty = false;
        for (int y = 0; y < DG_H; y++) {
            uint32_t c = R.sky[y] | 0xFF000000u;
            if (sky_px[y] != c) { sky_px[y] = c; dirty = true; }
        }
        if (dirty) g2d_image_dirty(&sky_img);
        g2d_texref tr;
        if (g2d_image_ref(&sky_img, true, &tr)) {
            float y0 = (float)R.y0, y1 = (float)R.y1;
            float xy[8] = {0, y0, DG_W, y0, DG_W, y1, 0, y1};
            float uv[8] = {0, y0, 1, y0, 1, y1, 0, y1};
            g2d_paint p = G2D_PAINT_DEFAULT;
            g2d_quad(&tr, xy, uv, &p);
        }
    }
    g2d_ext = -1;
    for (int i = 0; i < R.nlayers && M.atlas; i++) if (R.layers[i] == R.extend) g2d_ext = i;
    // Hintergründe von hinten nach vorn; cut = Beginn der deckenden Füllung eines Hintergrunds weiter vorn
    float cut[MAX_BG], c = 1e30f;
    for (int i = R.nbg - 1; i >= 0; i--) {
        cut[i] = c;
        const bg_layer *b = &R.bg[i];
        if (b->fill && g2d_lastrow_opaque(b->img)) {
            float d = R.cy * (1.0f - b->par) + b->oy + (float)(b->img->h / img_k(b->img));
            if (d < c) c = d;
        }
    }
    for (int i = 0; i < R.nbg; i++) g2d_bg(&R.bg[i], cut[i]);
    if (M.atlas && M.atlas->src)
        for (int i = 0; i < R.nlayers; i++) g2d_tiles(R.layers[i], g2d_ext >= 0 && i < g2d_ext);
}
#endif

static float opt_f(lua_State *L, int t, const char *k, float def) {
    lua_getfield(L, t, k);
    float v = lua_isnumber(L, -1) ? finite_or((float)lua_tonumber(L, -1), def) : def;
    lua_pop(L, 1);
    return v;
}

// tmap.render{ x=, y=, yaw=0, fov=1.047, hz=120, layers={...}, bg={ {img=, par=, x=, y=, haze=, fill=}, ... },
//              sky={oben, unten} | farbe, fog=farbe, fogk=1, fogmax=0.55, extend=ebene, y0=0, h=240,
//              overlay=false, par=true } -> ms
static int l_render(lua_State *L) {
    luaL_checktype(L, 1, LUA_TTABLE);
    double t0 = dg_time_ms();
    float yaw = opt_f(L, 1, "yaw", 0), fov = opt_f(L, 1, "fov", 1.0471976f);
    if (yaw > 0.9f) yaw = 0.9f;
    if (yaw < -0.9f) yaw = -0.9f;
    if (fov < 0.3f) fov = 0.3f;
    if (fov > 2.0f) fov = 2.0f;
    R.cx = opt_f(L, 1, "x", 0);
    R.cy = opt_f(L, 1, "y", 0);
    const int k = dg_k;  // Bildpixel je Welteinheit (HD-Modus 2); Pixelwerte aus Lua sind logisch
    if (k == 1) {
        R.hz = opt_f(L, 1, "hz", DG_H / 2);
        R.y0 = clampi((int)opt_f(L, 1, "y0", 0), 0, DG_H);
        R.y1 = clampi(R.y0 + (int)opt_f(L, 1, "h", DG_H), R.y0, DG_H);
    } else {
        lua_getfield(L, 1, "hz");
        R.hz = lua_isnumber(L, -1) ? opt_f(L, 1, "hz", 0) * k : DG_H / 2;
        lua_pop(L, 1);
        float y0 = opt_f(L, 1, "y0", 0);
        R.y0 = clampi((int)floorf(y0 * k), 0, DG_H);
        lua_getfield(L, 1, "h");
        int y1 = lua_isnumber(L, -1) ? (int)floorf((y0 + opt_f(L, 1, "h", 0)) * k) : R.y0 + DG_H;
        lua_pop(L, 1);
        R.y1 = clampi(y1, R.y0, DG_H);
    }
    // GPU-2D aktiv (dg_g2d): Vierecke statt dg_fb. Ein Ausschnitt (y0/h) bleibt in der CPU-Ebene des Wrappers.
    bool gpu = false;
#if TMAP_G2D
    if (R.y0 == 0 && R.y1 == DG_H) gpu = g2d_take_native();
#endif
    float fogk = opt_f(L, 1, "fogk", 1.0f);
    R.fogmax = opt_f(L, 1, "fogmax", 0.55f);
    lua_getfield(L, 1, "fog");
    R.fog = lua_isnoneornil(L, -1) ? 0xFFFFFF : dg_lua_color(L, lua_gettop(L));
    if (lua_isnoneornil(L, -1)) fogk = 0;
    lua_pop(L, 1);
    lua_getfield(L, 1, "overlay");
    bool overlay = lua_toboolean(L, -1);
    lua_pop(L, 1);
    lua_getfield(L, 1, "par");  // zwei Kerne: Vorgabe an, bei overlay (dünn, lohnt nicht) aus
    bool par = lua_isnil(L, -1) ? !overlay : lua_toboolean(L, -1);
    lua_pop(L, 1);
    R.extend = (int)opt_f(L, 1, "extend", 0) - 1;
    // Himmel: Verlauf über die Bildzeilen
    R.has_sky = false;
    lua_getfield(L, 1, "sky");
    if (lua_istable(L, -1)) {
        int t = lua_gettop(L);
        lua_rawgeti(L, t, 1); uint32_t a = dg_lua_color(L, lua_gettop(L)); lua_pop(L, 1);
        lua_rawgeti(L, t, 2); uint32_t b = lua_isnil(L, -1) ? a : dg_lua_color(L, lua_gettop(L)); lua_pop(L, 1);
        for (int y = 0; y < DG_H; y++) R.sky[y] = mix_rgb(a, b, y * 256 / (DG_H - 1));
        R.has_sky = true;
    } else if (!lua_isnil(L, -1)) {
        uint32_t a = dg_lua_color(L, lua_gettop(L));
        for (int y = 0; y < DG_H; y++) R.sky[y] = a;
        R.has_sky = true;
    }
    lua_pop(L, 1);
    // Kartenebenen
    R.nlayers = 0;
    lua_getfield(L, 1, "layers");
    if (lua_istable(L, -1)) {
        int t = lua_gettop(L), n = (int)lua_rawlen(L, t);
        for (int i = 1; i <= n && R.nlayers < MAX_LAYERS; i++) {
            lua_rawgeti(L, t, i);
            int l = (int)lua_tointeger(L, -1) - 1;
            lua_pop(L, 1);
            if (l >= 0 && l < M.nl) R.layers[R.nlayers++] = l;
        }
    }
    lua_pop(L, 1);
    if (!M.atlas) R.nlayers = 0;
    // Hintergründe
    R.nbg = 0;
    n_protect = 0;
    if (!overlay) {
        lua_getfield(L, 1, "bg");
        if (lua_istable(L, -1)) {
            int t = lua_gettop(L), n = (int)lua_rawlen(L, t);
            for (int i = 1; i <= n && R.nbg < MAX_BG; i++) {
                lua_rawgeti(L, t, i);
                int e = lua_gettop(L);
                if (lua_istable(L, e)) {
                    lua_getfield(L, e, "img");
                    const dg_image *img = lua_isstring(L, -1) ? dg_lua_image(L, lua_tostring(L, -1)) : NULL;
                    lua_pop(L, 1);
                    tex8 *tx = img && !gpu ? tex8_get(img) : NULL;  // GPU: Bild direkt als Textur
                    if (tx || (gpu && img)) {
                        if (tx && n_protect < MAX_BG) protect_tex[n_protect++] = tx;
                        bg_layer *b = &R.bg[R.nbg++];
                        b->t = tx;
                        b->img = img;
                        b->par = opt_f(L, e, "par", 0.5f);
                        b->ox = opt_f(L, e, "x", 0);
                        b->oy = opt_f(L, e, "y", 0);
                        b->haze = (int)opt_f(L, e, "haze", 0);
                        lua_getfield(L, e, "fill"); b->fill = lua_toboolean(L, -1); lua_pop(L, 1);
                    }
                }
                lua_pop(L, 1);
            }
        }
        lua_pop(L, 1);
    }
    // Nebel-Paletten
    float fm = fogk > 0 ? R.fogmax : 0;
    if (M.atlas && !gpu) tex8_fog(M.atlas, R.fog, fm);
    for (int i = 0; i < R.nbg && !gpu; i++) tex8_fog(R.bg[i].t, R.fog, fm > 0 ? fm : 0.0f);
    // Spaltentabellen
    // D = Abstand Kamera–Spielebene in Welteinheiten: dort k Bildpixel je Einheit (HD: halb so weit wie F)
    float F = (DG_W / 2) / tanf(fov / 2), D = F / k;
    bool flat = fabsf(yaw) < 1e-4f;
    int cxi = ifloor(R.cx);
    int cxk = ifloor(R.cx * k);  // HD: Kamera in Bildpixeln (1/k Einheit)
    float tg = tanf(yaw), cg = cosf(yaw), sg = sinf(yaw);
    for (int sx = 0; sx < DG_W; sx++) {
        colinfo *c = &R.ci[sx];
        if (flat && k == 1) {
            c->u = cxi + sx - DG_W / 2;
            c->inv = 1.0f;
            c->uf = (float)c->u;
        } else if (flat) {  // HD: k Bildspalten je Welteinheit
            int n = cxk + sx - DG_W / 2;
            c->u = n >= 0 ? n / k : -((k - 1 - n) / k);
            c->inv = 1.0f / k;
            c->uf = ((float)n + 0.5f) / k;
        } else {
            // tan(γ+φ) und cos φ / cos(γ+φ) über tan φ = (sx − 160) / F, ohne Winkelfunktion pro Spalte
            float tp = ((float)sx + 0.5f - DG_W / 2) / F;
            float wx = R.cx + D * (tg + tp) / (1.0f - tg * tp);
            c->u = ifloor(wx);
            c->uf = k == 1 ? (float)c->u : wx;
            c->inv = k == 1 ? 1.0f / (cg - sg * tp) : 1.0f / (k * (cg - sg * tp));
        }
        c->dv = (int32_t)(c->inv * 65536.0f);
        if (c->dv < 1) c->dv = 1;
        c->rdv = 1.0f / (float)c->dv;
        float s = 1.0f / c->inv, hs = s * s;
        c->hm = hs < 0.36f ? 2 : hs < 0.72f ? 1 : 0;
        c->vm = s < 0.72f ? 1 : 0;
        float f = (c->inv * k - 1.0f) * fogk;  // Nebel nach Maßstab relativ zur Spielebene
        c->lv = f <= 0 ? 0 : f >= 1 ? NFOG - 1 : (int)(f * (NFOG - 1) + 0.5f);
        // Echtfarbe: Stufen nach Bildpixeln je Texel (Texturdichte = k), waagerecht ≈ st² wie oben
        float st = 1.0f / (c->inv * k), hst = st * st;
        c->hhm = hst < 0.36f ? 2 : hst < 0.72f ? 1 : 0;
        c->hvm = st < 0.72f ? 1 : 0;
        if (c->hhm == 0) c->hvm = 0;  // nur angelegte Stufen (hd_level_used)
        if (c->hhm == 2) c->hvm = 1;
        c->lvf = f <= 0 ? 0 : f >= 1 ? (float)(NFOG - 1) : f * (NFOG - 1);
    }
    R.fmi = fm > 0 ? clampi((int)(fm * 255.0f + 0.5f), 0, 255) : 0;
    R.hdflat = flat && k > 1;
    if (flat && k == 1) R.cy = (float)ifloor(R.cy), R.hz = (float)ifloor(R.hz);
    else if (flat) R.cy = (float)ifloor(R.cy * k) / k, R.hz = (float)ifloor(R.hz);  // HD: auf ganze Bildpixel
    for (int sx = 0; sx < DG_W; sx++)
        R.ci[sx].v0 = (int32_t)((R.cy + ((float)R.y0 + 0.5f - R.hz) * R.ci[sx].inv) * 65536.0f);
    V.cx = flat ? (k == 1 ? (float)cxi : (float)cxk / k) : R.cx;
    V.cy = R.cy; V.yaw = flat ? 0 : yaw; V.F = F; V.D = D; V.hz = R.hz; V.k = k; V.valid = true;
#if TMAP_G2D
    if (gpu) {
        render_g2d(overlay);
        lua_pushnumber(L, dg_time_ms() - t0);
        return 1;
    }
#endif
    if (R.y1 > R.y0) {
        if (par) dg_par_for((DG_W + RCOLS - 1) / RCOLS, render_strip, &overlay);
        else { render_job all = {0, DG_W, overlay}; render_cols(&all); }
    }
    lua_pushnumber(L, dg_time_ms() - t0);
    return 1;
}

// --- Projektion und Sprites ---------------------------------------------------------------
// Welt → Bild. depth > 1: Ebene hinter der Spielebene (Parallaxe), < 1 davor.
static bool project(float wx, float wy, float depth, float *sx, float *sy, float *s, float *hs) {
    if (!V.valid) { *sx = wx * dg_k; *sy = wy * dg_k; *s = *hs = (float)dg_k; return true; }
    if (V.yaw == 0 && depth == 1.0f) {
        const float k = (float)V.k;
        *sx = (wx - V.cx) * k + DG_W / 2; *sy = (wy - V.cy) * k + V.hz; *s = *hs = k;
        return true;
    }
    float Dd = V.D * depth;
    float th = atanf((wx - V.cx) / Dd), phi = th - V.yaw;
    if (phi > 1.45f || phi < -1.45f) return false;
    float cth = cosf(th), cph = cosf(phi);
    *sx = DG_W / 2 + V.F * tanf(phi);
    float sc = V.F * cth / (Dd * cph);
    *s = sc;
    *hs = sc * cth / cph;  // waagerecht: F·cos²θ/(Dd·cos²φ) – die Ebene wird seitlich stärker gestaucht
    *sy = V.hz + (wy - V.cy) * sc;
    return true;
}

// tmap.project(wx, wy [, tiefe=1]) -> sx, sy, maßstab, waagerechter_maßstab  (nil außerhalb)
// Bildschirmwerte logisch (HD-Modus: Bildpixel / dg_k; Maßstab 1 = eine Einheit je logischem Pixel)
static int l_project(lua_State *L) {
    float sx, sy, s, hs;
    float depth = (float)luaL_optnumber(L, 3, 1);
    if (!(depth > 0.05f)) depth = 0.05f;
    if (!project(finite_or((float)luaL_checknumber(L, 1), 0), finite_or((float)luaL_checknumber(L, 2), 0), depth, &sx, &sy, &s, &hs))
        return 0;
    const float ik = 1.0f / dg_k;
    lua_pushnumber(L, sx * ik); lua_pushnumber(L, sy * ik); lua_pushnumber(L, s * ik); lua_pushnumber(L, hs * ik);
    return 4;
}

// tmap.unproject(sx) -> welt_x der Bildspalte (Spielebene)
static int l_unproject(lua_State *L) {
    float sx = (float)luaL_checknumber(L, 1);
    if (!V.valid) { lua_pushnumber(L, sx); return 1; }
    sx *= dg_k;  // logisch -> Bildpixel
    float phi = atanf((sx - DG_W / 2) / V.F);
    lua_pushnumber(L, V.cx + V.D * tanf(V.yaw + phi));
    return 1;
}

static inline uint32_t blend1(uint32_t d, uint32_t s, int a, bool add) {
    int dr = (d >> 16) & 255, dg = (d >> 8) & 255, db = d & 255;
    int sr = (s >> 16) & 255, sg = (s >> 8) & 255, sb = s & 255;
    if (add) {
        dr += (sr * a) >> 8; dg += (sg * a) >> 8; db += (sb * a) >> 8;
        return (uint32_t)((dr > 255 ? 255 : dr) << 16 | (dg > 255 ? 255 : dg) << 8 | (db > 255 ? 255 : db));
    }
    return (uint32_t)((dr + (((sr - dr) * a) >> 8)) << 16 | (dg + (((sg - dg) * a) >> 8)) << 8 | (db + (((sb - db) * a) >> 8)));
}

// Bild mit Pivot (px, py) an Bildposition (x, y) zeichnen: Maßstab waagerecht/senkrecht, Drehung,
// Spiegeln, Deckkraft, additiv, Tönung (tint mit tintamt 0..255).
static void blit_xf(const dg_image *img, float x, float y, float px, float py, float sw, float sh, float rot, bool flip,
                    int alpha, bool add, uint32_t tint, int tintamt) {
    if (!img || !img->px || sw <= 0.01f || sh <= 0.01f) return;
    int ga = clampi(alpha, 0, 255);
    ga += ga >> 7;
    if (!ga) return;
    int ta = clampi(tintamt, 0, 255);
    ta += ta >> 7;
    float c = cosf(rot), s = sinf(rot);
    // Bildecken relativ zum Pivot → Bildschirm-Begrenzung
    float xs[4] = {-px, img->w - px, img->w - px, -px}, ys[4] = {-py, -py, img->h - py, img->h - py};
    float minx = 1e9f, maxx = -1e9f, miny = 1e9f, maxy = -1e9f;
    for (int i = 0; i < 4; i++) {
        float ux = xs[i] * sw, uy = ys[i] * sh;
        float rx = ux * c - uy * s, ry = ux * s + uy * c;
        if (rx < minx) minx = rx;
        if (rx > maxx) maxx = rx;
        if (ry < miny) miny = ry;
        if (ry > maxy) maxy = ry;
    }
    int x0 = clampi(ifloor(x + minx), 0, DG_W), x1 = clampi(ifloor(x + maxx) + 1, 0, DG_W);
    int y0 = clampi(ifloor(y + miny), 0, DG_H), y1 = clampi(ifloor(y + maxy) + 1, 0, DG_H);
    float isw = 1.0f / sw, ish = 1.0f / sh;
    if (rot == 0) {  // nur skaliert: Quellspalten/-zeilen vorab, innen reine Ganzzahl-Arbeit
        int16_t sxs[DG_W];
        for (int xx = x0; xx < x1; xx++) {
            int ix = ifloor(((float)xx + 0.5f - x) * isw + px);
            sxs[xx] = (int16_t)((unsigned)ix < (unsigned)img->w ? (flip ? img->w - 1 - ix : ix) : -1);
        }
        for (int yy = y0; yy < y1; yy++) {
            int iy = ifloor(((float)yy + 0.5f - y) * ish + py);
            if ((unsigned)iy >= (unsigned)img->h) continue;
            uint32_t *row = dg_fb + yy * DG_W;
            const uint32_t *src = img->px + iy * img->w;
            for (int xx = x0; xx < x1; xx++) {
                int ix = sxs[xx];
                if (ix < 0) continue;
                uint32_t p = src[ix], pa = p >> 24;
                if (!pa) continue;
                int a = (int)(pa + (pa >> 7)) * ga >> 8;
                if (ta) p = mix_rgb(p, tint, ta);
                row[xx] = (a >= 256 && !add) ? (p & 0xFFFFFF) : blend1(row[xx], p, a, add);
            }
        }
        return;
    }
    for (int yy = y0; yy < y1; yy++) {
        uint32_t *row = dg_fb + yy * DG_W;
        float dy = (float)yy + 0.5f - y;
        for (int xx = x0; xx < x1; xx++) {
            float dx = (float)xx + 0.5f - x;
            // inverse Drehung, dann inverse Skalierung
            float ux = (dx * c + dy * s) * isw + px, uy = (-dx * s + dy * c) * ish + py;
            int ix = ifloor(ux), iy = ifloor(uy);
            if ((unsigned)ix >= (unsigned)img->w || (unsigned)iy >= (unsigned)img->h) continue;
            if (flip) ix = img->w - 1 - ix;
            uint32_t p = img->px[iy * img->w + ix];
            uint32_t pa = p >> 24;
            if (!pa) continue;
            int a = (int)(pa + (pa >> 7)) * ga >> 8;
            if (ta) p = mix_rgb(p, tint, ta);
            row[xx] = (a >= 256 && !add) ? (p & 0xFFFFFF) : blend1(row[xx], p, a, add);
        }
    }
}

// Weich (gemalte Grafik, @2x-Bilder oder smooth=true): bilinear, Gewichte × Alpha (gerades Alpha im Bild, keine dunklen
// Säume), Bildrand weich ausgeblendet, Lage subpixelgenau. Große Bilder in Zeilenbändern auf allen Kernen.
typedef struct {
    const dg_image *img;
    float x, y, px, py, isw, ish, c, s;
    bool flip, add;
    int ga, ta, x0, x1, y0, y1;
    uint32_t tint;
} xf_job;

static void xf_rows(const xf_job *J, int ya, int yb) {
    const dg_image *img = J->img;
    const int W = img->w, H = img->h;
    // Quellkoordinate (Texelmitten bei ganzen Zahlen) ist linear in xx: 16.16-Schritte je Bildspalte
    const float dux = J->c * J->isw * (J->flip ? -1.0f : 1.0f), duy = -J->s * J->ish;
    const int32_t dU = (int32_t)(dux * 65536.0f), dV = (int32_t)(duy * 65536.0f);
    for (int yy = ya; yy < yb; yy++) {
        uint32_t *row = dg_fb + yy * DG_W;
        float dy = (float)yy + 0.5f - J->y, dx = (float)J->x0 + 0.5f - J->x;
        float ux = (dx * J->c + dy * J->s) * J->isw + J->px, uy = (-dx * J->s + dy * J->c) * J->ish + J->py;
        if (J->flip) ux = (float)W - ux;
        int32_t U = (int32_t)floorf((ux - 0.5f) * 65536.0f), V = (int32_t)floorf((uy - 0.5f) * 65536.0f);
        // Zeile auf den Bereich beschneiden, in dem die Quelle im Bild liegt (−1 ≤ u < W, −1 ≤ v < H): gedrehte Ecken kosten nichts
        int xa = J->x0, xb = J->x1;
        for (int ax = 0; ax < 2; ax++) {
            int64_t p0 = ax ? V : U, lo = -65536, hi = (int64_t)(ax ? H : W) << 16;
            int32_t d = ax ? dV : dU;
            if (d == 0) { if (p0 < lo || p0 >= hi) xb = xa; continue; }
            // p0 + i·d in [lo, hi): i aus [ceil((lo−p0)/d), ...] je nach Vorzeichen
            double i0 = (double)(lo - p0) / d, i1 = (double)(hi - p0) / d;
            if (d < 0) { double t = i0; i0 = i1; i1 = t; }
            int s = J->x0 + (int)ceil(i0 - 1e-9), e = J->x0 + (int)ceil(i1 - 1e-9);
            if (s > xa) xa = s;
            if (e < xb) xb = e;
        }
        if (xa >= xb) continue;
        U += (xa - J->x0) * dU;
        V += (xa - J->x0) * dV;
        for (int xx = xa; xx < xb; xx++, U += dU, V += dV) {
            int iu = U >> 16, iv = V >> 16;
            if (iu < -1 || iu >= W || iv < -1 || iv >= H) continue;
            int fu = (U >> 8) & 255, fv = (V >> 8) & 255;
            bool in = iu >= 0 && iu < W - 1 && iv >= 0 && iv < H - 1;
            const uint32_t *p0 = img->px + iv * W + iu;
            uint32_t q[4];
            if (in) { q[0] = p0[0]; q[1] = p0[1]; q[2] = p0[W]; q[3] = p0[W + 1]; }
            else {
                bool cu0 = iu >= 0, cu1 = iu + 1 < W, cv0 = iv >= 0, cv1 = iv + 1 < H;
                q[0] = cu0 && cv0 ? p0[0] : 0;
                q[1] = cu1 && cv0 ? p0[1] : 0;
                q[2] = cu0 && cv1 ? p0[W] : 0;
                q[3] = cu1 && cv1 ? p0[W + 1] : 0;
            }
            if (!((q[0] | q[1] | q[2] | q[3]) >> 24)) continue;
            uint32_t wq[4] = {(uint32_t)((256 - fu) * (256 - fv)), (uint32_t)(fu * (256 - fv)), (uint32_t)((256 - fu) * fv),
                              (uint32_t)(fu * fv)};  // Summe 65536
            if ((q[0] & q[1] & q[2] & q[3]) >> 24 == 255) {  // alle deckend: Farben direkt mischen
                uint32_t sr = 0, sg = 0, sb = 0;
                for (int i = 0; i < 4; i++) {
                    sr += wq[i] * ((q[i] >> 16) & 255); sg += wq[i] * ((q[i] >> 8) & 255); sb += wq[i] * (q[i] & 255);
                }
                uint32_t p = (sr >> 16) << 16 | (sg >> 16) << 8 | (sb >> 16);
                if (J->ta) p = mix_rgb(p, J->tint, J->ta);
                row[xx] = (J->ga >= 256 && !J->add) ? p : blend1(row[xx], p, J->ga, J->add);
                continue;
            }
            // Kante: vormultipliziert mischen (Gewicht × Alpha), ohne Division – Farbe = Σ w·a·c / 2^16 ≈ c·A/256
            uint32_t sa = 0, sr = 0, sg = 0, sb = 0;
            for (int i = 0; i < 4; i++) {
                uint32_t wa = wq[i] * (q[i] >> 24) >> 8;  // ≤ 65280
                sa += wa;
                sr += wa * ((q[i] >> 16) & 255); sg += wa * ((q[i] >> 8) & 255); sb += wa * (q[i] & 255);
            }
            int a = (int)(sa >> 8);
            if (!a) continue;
            int r = (int)(sr >> 16), g = (int)(sg >> 16), b = (int)(sb >> 16);
            if (J->ta) {  // Tönung wie mix_rgb auf der geraden Farbe: c' = c·(1−t) + Tönung·A·t
                int tr = (J->tint >> 16) & 255, tg = (J->tint >> 8) & 255, tb = J->tint & 255, it = 256 - J->ta;
                r = (r * it + (tr * a >> 8) * J->ta) >> 8; g = (g * it + (tg * a >> 8) * J->ta) >> 8;
                b = (b * it + (tb * a >> 8) * J->ta) >> 8;
            }
            int ea = (a + (a >> 7)) * J->ga >> 8;  // Deckkraft 0..256
            r = r * J->ga >> 8; g = g * J->ga >> 8; b = b * J->ga >> 8;
            uint32_t d = row[xx];
            int dr = (d >> 16) & 255, dg = (d >> 8) & 255, db = d & 255;
            if (J->add) { dr += r; dg += g; db += b; if (dr > 255) dr = 255; if (dg > 255) dg = 255; if (db > 255) db = 255; }
            else { dr = r + (dr * (256 - ea) >> 8); dg = g + (dg * (256 - ea) >> 8); db = b + (db * (256 - ea) >> 8); }
            row[xx] = (uint32_t)(dr << 16 | dg << 8 | db);
        }
    }
}

static void xf_strip(int i, void *ctx) {
    const xf_job *J = ctx;
    int n = J->y1 - J->y0;
    xf_rows(J, J->y0 + n * i / 8, J->y0 + n * (i + 1) / 8);
}

static void blit_xf_smooth(const dg_image *img, float x, float y, float px, float py, float sw, float sh, float rot, bool flip,
                           int alpha, bool add, uint32_t tint, int tintamt) {
    if (!img || !img->px || img->w < 1 || img->h < 1 || sw <= 0.01f || sh <= 0.01f) return;
    int ga = clampi(alpha, 0, 255);
    ga += ga >> 7;
    if (!ga) return;
    int ta = clampi(tintamt, 0, 255);
    ta += ta >> 7;
    float c = cosf(rot), s = sinf(rot);
    float xs[4] = {-px, img->w - px, img->w - px, -px}, ys[4] = {-py, -py, img->h - py, img->h - py};
    float minx = 1e9f, maxx = -1e9f, miny = 1e9f, maxy = -1e9f;
    for (int i = 0; i < 4; i++) {
        float ux = xs[i] * sw, uy = ys[i] * sh;
        float rx = ux * c - uy * s, ry = ux * s + uy * c;
        if (rx < minx) minx = rx;
        if (rx > maxx) maxx = rx;
        if (ry < miny) miny = ry;
        if (ry > maxy) maxy = ry;
    }
    // ein Bildpixel Rand: die weich ausgeblendete Bildkante
    xf_job J = {img, x, y, px, py, 1.0f / sw, 1.0f / sh, c, s, flip, add, ga, ta,
                clampi(ifloor(x + minx) - 1, 0, DG_W), clampi(ifloor(x + maxx) + 2, 0, DG_W),
                clampi(ifloor(y + miny) - 1, 0, DG_H), clampi(ifloor(y + maxy) + 2, 0, DG_H), tint};
    if (J.x0 >= J.x1 || J.y0 >= J.y1) return;
    if ((J.x1 - J.x0) * (J.y1 - J.y0) >= 65536) dg_par_for(8, xf_strip, &J);
    else xf_rows(&J, J.y0, J.y1);
}

// tmap.sprite(name, wx, wy [, {flip=, alpha=, blend="add", pivot={px,py}, depth=1, rot=, scale=, xs=,
//             tint=, tintamt=, screen=false, smooth=}]) -> sx, sy (Bildposition des Pivots)
// Pivot-Vorgabe: Mitte unten (Fußpunkt). Maßstab 1 (±3 %) ohne Drehung wird pixelgenau geblittet.
// screen=true: wx, wy sind schon Bildkoordinaten (nur Zeichnen mit Drehung/Tönung).
// smooth: gedreht/skaliert bilinear statt nearest; Vorgabe an für @2x-Bilder im HD-Modus (gemalte Grafik), sonst aus.
static int l_sprite(lua_State *L) {
    const dg_image *img = dg_lua_image(L, luaL_checkstring(L, 1));
    float wx = finite_or((float)luaL_checknumber(L, 2), 0), wy = finite_or((float)luaL_checknumber(L, 3), 0);
    bool flip = false, add = false, screen = false, smooth = img_k(img) > 1;
    int alpha = 255, tintamt = 0;
    uint32_t tint = 0xFFFFFF;
    float depth = 1, rot = 0, scale = 1, xs = 1;
    float px = img ? img->w * 0.5f : 0, py = img ? (float)img->h : 0;
    if (lua_istable(L, 4)) {
        lua_getfield(L, 4, "flip"); flip = lua_toboolean(L, -1); lua_pop(L, 1);
        lua_getfield(L, 4, "screen"); screen = lua_toboolean(L, -1); lua_pop(L, 1);
        lua_getfield(L, 4, "smooth"); if (!lua_isnil(L, -1)) smooth = lua_toboolean(L, -1); lua_pop(L, 1);
        lua_getfield(L, 4, "blend");
        add = lua_isstring(L, -1) && !strcmp(lua_tostring(L, -1), "add");
        lua_pop(L, 1);
        alpha = (int)opt_f(L, 4, "alpha", 255);
        depth = opt_f(L, 4, "depth", 1);
        rot = opt_f(L, 4, "rot", 0);
        scale = opt_f(L, 4, "scale", 1);
        xs = opt_f(L, 4, "xs", 1);
        tintamt = (int)opt_f(L, 4, "tintamt", 0);
        lua_getfield(L, 4, "tint");
        if (!lua_isnil(L, -1)) { tint = dg_lua_color(L, lua_gettop(L)); if (!tintamt) tintamt = 160; }
        lua_pop(L, 1);
        lua_getfield(L, 4, "pivot");
        if (lua_istable(L, -1)) {
            // Pivot in logischen Bildpixeln; ein @2x-Bild hat img_k Bildpixel je logischem Pixel
            lua_rawgeti(L, -1, 1); px = finite_or((float)lua_tonumber(L, -1) * img_k(img), px); lua_pop(L, 1);
            lua_rawgeti(L, -1, 2); py = finite_or((float)lua_tonumber(L, -1) * img_k(img), py); lua_pop(L, 1);
        }
        lua_pop(L, 1);
    }
    if (!(depth > 0.05f)) depth = 0.05f;
    if (!img) return 0;
    float sx, sy, s, hs;
    if (screen) { sx = wx * dg_k; sy = wy * dg_k; s = hs = (float)dg_k; }  // logisch -> Bildpixel
    else if (!project(wx, wy, depth, &sx, &sy, &s, &hs)) return 0;
    s *= scale; hs *= scale * xs;
    if (img_k(img) > 1) { s /= img_k(img); hs /= img_k(img); }  // Bildschirmpixel je Bildpixel (@2x-Bild)
#if TMAP_G2D
    const float px0 = px;  // Anker ungespiegelt (g2d_sprite spiegelt selbst)
#endif
    if (flip) px = img->w - px;
    if (sx < -200.0f * dg_k || sx > DG_W + 200.0f * dg_k || sy < -200.0f * dg_k || sy > DG_H + 200.0f * dg_k) return 0;
    // Grundmaßstab nk (HD: 2 bei 1×-Bildern) ohne Drehung: ganzzahlig, pixelgenau geblittet
    const int nk = dg_k / img_k(img) > 1 ? dg_k / img_k(img) : 1;
#if TMAP_G2D
    if (g2d_take_native()) {  // GPU-2D: ein Viereck (1:1 auf ganzen Bildpixeln wie unten, sonst frei gedreht/skaliert)
        g2d_sprite_opt o = {px0, py, hs, s, rot, flip, smooth, G2D_PAINT_DEFAULT};
        o.paint.alpha = alpha;
        o.paint.tint = tint;
        o.paint.tintamt = tintamt ? clampi(tintamt, 0, 255) : 0;
        o.paint.mode = add ? DG_BLEND_ADD : DG_BLEND_ALPHA;
        float gx = sx, gy = sy;
        if (rot == 0 && fabsf(s - nk) < 0.03f * nk && fabsf(hs - nk) < 0.03f * nk && !tintamt && (!smooth || nk == 1)) {
            o.sx = o.sy = (float)nk;  // pixelgenau wie gfx_blit_scaled
            gx = (float)(ifloor(sx + 0.5f) - ifloor(px + 0.5f) * nk) + (flip ? (img->w - px0) : px0) * nk;
            gy = (float)(ifloor(sy + 0.5f) - ifloor(py + 0.5f) * nk) + py * nk;
        }
        g2d_sprite(img, gx, gy, &o);
        lua_pushnumber(L, sx / dg_k);
        lua_pushnumber(L, sy / dg_k);
        return 2;
    }
#endif
    if (rot == 0 && fabsf(s - nk) < 0.03f * nk && fabsf(hs - nk) < 0.03f * nk && !tintamt && (!smooth || nk == 1)) {
        int ix = ifloor(sx + 0.5f) - ifloor(px + 0.5f) * nk, iy = ifloor(sy + 0.5f) - ifloor(py + 0.5f) * nk;
        gfx_blit_scaled(img, ix, iy, flip, alpha, add ? DG_BLEND_ADD : DG_BLEND_ALPHA, nk);
    } else if (smooth) {
        blit_xf_smooth(img, sx, sy, px, py, hs, s, rot, flip, alpha, add, tint, tintamt);
    } else {
        float fx = rot == 0 ? (float)ifloor(sx + 0.5f) : sx, fy = rot == 0 ? (float)ifloor(sy + 0.5f) : sy;
        blit_xf(img, fx, fy, px, py, hs, s, rot, flip, alpha, add, tint, tintamt);
    }
    lua_pushnumber(L, sx / dg_k);
    lua_pushnumber(L, sy / dg_k);
    return 2;
}

static const luaL_Reg api[] = {
    {"new", l_new},       {"size", l_size},       {"set", l_set},       {"get", l_get},         {"load", l_load},
    {"map", l_map},       {"scan", l_scan},       {"tiles", l_tiles},   {"masks", l_masks},     {"mask", l_mask},
    {"sense", l_sense},   {"solid", l_solid},     {"render", l_render}, {"project", l_project}, {"unproject", l_unproject},
    {"sprite", l_sprite}, {NULL, NULL},
};

void tmap_lua_open(lua_State *L) {
    luaL_newlib(L, api);
    lua_setglobal(L, "tmap");
}

void tmap_reset(void) {
    map_free();
    for (int i = 0; i < n_tex; i++) tex8_free(&TX[i]);
    n_tex = 0;
    M.atlas = NULL;
    M.ntiles = M.tpr = 0;
    free(M.tfull); M.tfull = NULL;
    free(M.tcol); M.tcol = NULL;
    free(M.trow); M.trow = NULL;
    free(M.mask); M.mask = NULL; M.nmask = 0;
    free(M.remap); M.remap = NULL; M.nremap = 0;
    V.valid = false;
}
