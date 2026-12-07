// dgcore – dynamischer Himmel mit „volumetrischen“ Wolken (siehe dg_sky.h, Entwurf docs/research/SKY-VOLUMETRIC-CLOUDS.md).
//
// Bausteine:
//   1. Himmels-LUT 64×64: Spalte = Azimutabstand zur Sonne (sqrt-verdichtet an der Aureole), Zeile = tan(Elevation)
//      (horizontverdichtet). Eintrag: Himmelsfarbe S und Wolkenlicht Ls (Farbe der beleuchteten Wolkenseite in dieser
//      Blickrichtung + Silberrand-Stärke im oberen Byte). Gemaltes Pastell-Modell, gemischt in OKLab. Neubau nur bei
//      Änderung (Überblendung, Tageszeit), verteilt auf 4 Bilder mit Doppelpuffer.
//   2. Wolkenkarte 256×256 als 2,5D-Schicht (flache Basis, gewölbte Säulen): pro Texel Dichte, Licht oben, Licht unten,
//      Säulenhöhe. Licht = 5 Schritte durchs Höhenfeld Richtung Sonne (Beer + Nubis-Mehrfachstreuung). Pro Bild wird
//      jeder 16. Texel neu gerechnet (Nubis-Muster, aber im Wolkenraum – keine Reprojektion). Wind verschiebt nur die
//      Abtastung. Mip-Stufen bis 16×16 gegen Flimmern am Horizont.
//   3. Pixel-Kern: Blickstrahl -> Wolkenbasis (wie Decken-Floorcasting), bei flachem Blick 3 weitere Proben durch die
//      Schicht („Relief“: Säulenflanken, Türme am Horizont), Bayer-Dithering der Koordinaten statt bilinear.
// Stil: pastellig, Unterseiten lila statt grau, Stufen (bands), harte oder weiche Kanten (edge), Pixel-Disziplin.
#include "dg_sky.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../third_party/lua-5.4.9/src/lauxlib.h"
#include "dg_gfx.h"
#include "dg_mods.h"

#define PI 3.14159265f
#define TAU 6.2831853f
#define DEG (PI / 180.0f)

#define CN 256        // Wolkenkarte
#define CLV 5         // Mip-Stufen 256 .. 16
#define LN 64         // LUT
#define TMAX 1.6f     // größtes tan(Elevation) in der LUT
#define NLIM 1280     // Zeilen über/unter dem Horizont
#define MLIM 5200     // Viertelzeilen (n·c·4)
#define NSTARS 384
#define NSEL 255      // Stern-Einträge (Farbe × Funkeln)

static inline float sat(float v) { return v < 0 ? 0 : v > 1 ? 1 : v; }
static inline int clampi(int v, int lo, int hi) { return v < lo ? lo : v > hi ? hi : v; }
static inline float smooth(float a, float b, float x) { float t = sat((x - a) / (b - a)); return t * t * (3 - 2 * t); }
// HD-Modus: Bildpixel je Lua-Pixel. Sonne, Mond, Sterne, Linsenreflex und Regenbogen-Mindestbreite sind in Lua-Pixeln
// gestaltet und wachsen damit (Pixelraster gleich groß); Atmosphäre und Wolken rechnen pro Bildpixel (feiner).
static inline int ovl_k(void) { return dg_k < 1 ? 1 : dg_k > DG_HD ? DG_HD : dg_k; }
static inline float wrapf(float a) { return a - TAU * floorf((a + PI) / TAU); }
static inline uint32_t rgb(int r, int g, int b) { return (uint32_t)clampi(r, 0, 255) << 16 | (uint32_t)clampi(g, 0, 255) << 8 | (uint32_t)clampi(b, 0, 255); }
static inline uint32_t add_sat(uint32_t a, uint32_t b) {
    uint32_t r = (a >> 16 & 255) + (b >> 16 & 255), g = (a >> 8 & 255) + (b >> 8 & 255), l = (a & 255) + (b & 255);
    return (r > 255 ? 255 : r) << 16 | (g > 255 ? 255 : g) << 8 | (l > 255 ? 255 : l);
}
static inline uint32_t mix(uint32_t s, uint32_t c, int a) {  // s·(256−a) + c·a, a 0..256
    uint32_t k = (uint32_t)(256 - a), g = (uint32_t)a;
    return ((((s & 0xFF00FFu) * k + (c & 0xFF00FFu) * g) >> 8) & 0xFF00FFu) |
           ((((s & 0x00FF00u) * k + (c & 0x00FF00u) * g) >> 8) & 0x00FF00u);
}

// --- OKLab ---------------------------------------------------------------------------------------
static uint8_t L2S[4097];  // linear 0..1 (12 Bit) -> sRGB 8 Bit
static float s2l(float c) { return c <= 0.04045f ? c / 12.92f : powf((c + 0.055f) / 1.055f, 2.4f); }
static void rgb2lab(uint32_t c, float *o) {
    float r = s2l((c >> 16 & 255) / 255.0f), g = s2l((c >> 8 & 255) / 255.0f), b = s2l((c & 255) / 255.0f);
    float l = cbrtf(0.4122214708f * r + 0.5363325363f * g + 0.0514459929f * b);
    float m = cbrtf(0.2119034982f * r + 0.6806995451f * g + 0.1073969566f * b);
    float s = cbrtf(0.0883024619f * r + 0.2817188376f * g + 0.6299787005f * b);
    o[0] = 0.2104542553f * l + 0.7936177850f * m - 0.0040720468f * s;
    o[1] = 1.9779984951f * l - 2.4285922050f * m + 0.4505937099f * s;
    o[2] = 0.0259040371f * l + 0.7827717662f * m - 0.8086757660f * s;
}
static inline int l2s(float v) { return L2S[v <= 0 ? 0 : v >= 1 ? 4096 : (int)(v * 4096.0f + 0.5f)]; }
static uint32_t lab2rgb(const float *c) {
    float l = c[0] + 0.3963377774f * c[1] + 0.2158037573f * c[2];
    float m = c[0] - 0.1055613458f * c[1] - 0.0638541728f * c[2];
    float s = c[0] - 0.0894841775f * c[1] - 1.2914855480f * c[2];
    l = l * l * l; m = m * m * m; s = s * s * s;
    float r = 4.0767416621f * l - 3.3077115913f * m + 0.2309699292f * s;
    float g = -1.2684380046f * l + 2.6097574011f * m - 0.3413193965f * s;
    float b = -0.0041960863f * l - 0.7034186147f * m + 1.7076147010f * s;
    return (uint32_t)l2s(r) << 16 | (uint32_t)l2s(g) << 8 | (uint32_t)l2s(b);
}
static inline void lmix(float *o, const float *a, const float *b, float t) {
    o[0] = a[0] + (b[0] - a[0]) * t; o[1] = a[1] + (b[1] - a[1]) * t; o[2] = a[2] + (b[2] - a[2]) * t;
}

// Mischung in OKLCh (Farbton im Kreis statt quer durch Grau): Pfirsich -> Blau läuft über Rosa und Lila, nie über
// Grün – der Pastell-Verlauf ohne Grauschleier. Bei fast grauen Enden gilt der Farbton des anderen.
static void lch_mix(float *o, const float *a, const float *b, float t) {
    float ca = sqrtf(a[1] * a[1] + a[2] * a[2]), cb = sqrtf(b[1] * b[1] + b[2] * b[2]);
    if (ca < 0.02f || cb < 0.02f) { lmix(o, a, b, t); return; }
    float ha = atan2f(a[2], a[1]), hb = atan2f(b[2], b[1]);
    float dp = hb - ha;
    while (dp < 0) dp += 2 * 3.14159265f;  // Weg in positiver Richtung
    float dn = dp - 2 * 3.14159265f;       // Weg in negativer Richtung
    // Grün/Gelbgrün (≈ 100°..175°) meiden
    const float g0 = 100 * 3.14159265f / 180, g1 = 175 * 3.14159265f / 180;
    bool crossp = false, crossn = false;
    for (int k = 1; k < 16; k++) {
        float hp = ha + dp * k / 16.0f, hn = ha + dn * k / 16.0f;
        hp -= 2 * 3.14159265f * floorf(hp / (2 * 3.14159265f)); hn -= 2 * 3.14159265f * floorf(hn / (2 * 3.14159265f));
        if (hp > g0 && hp < g1) crossp = true;
        if (hn > g0 && hn < g1) crossn = true;
    }
    float d = crossp == crossn ? (dp < -dn ? dp : dn) : crossp ? dn : dp;
    float h = ha + d * t, c = ca + (cb - ca) * t;
    o[0] = a[0] + (b[0] - a[0]) * t; o[1] = c * cosf(h); o[2] = c * sinf(h);
}

// --- Paletten ------------------------------------------------------------------------------------
enum { C_ZEN, C_HOR, C_GLOW, C_ANTI, C_SUN, C_AMBT, C_AMBB, C_LAND, C_SHADE, NC };
enum {
    F_SUNI, F_EL, F_AZ, F_COVER, F_THICK, F_SIGMA, F_SILVER, F_STARS, F_EDGE, F_BANDS, F_GRAD, F_GLOWH, F_GLOWK,
    F_ANTIK, F_BELT, F_MOON, F_WIND, F_LITMIN, F_HAZE, F_FLARE, F_INSC, F_AMB, F_STORM, F_RAINBOW, F_HUE, F_LIFT, NF
};
static const char *const CNAMES[NC] = {"zenith", "horizon", "glow", "anti", "sun", "amb_top", "amb_base", "land", "shade"};
static const char *const FNAMES[NF] = {"sun_i", "sun_el", "sun_az", "cover", "thick", "sigma", "silver", "stars", "edge",
                                       "bands", "grad", "glow_h", "glow_k", "anti_k", "belt", "moon", "wind", "litmin",
                                       "haze", "flare", "insc", "ambient", "lightning", "rainbow", "hue", "lift"};

typedef struct { float c[NC][3]; float f[NF]; } pal;  // Farben in OKLab
typedef struct { const char *name; uint32_t c[NC]; float f[NF]; } pal_def;

// Pastell-„daybun“-Paletten. el/az in Grad (az relativ zu azbase, + = rechts/Westen), glow_h in Grad.
// Spalten der Zahlen: sun_i el az | cover thick sigma silver stars edge bands | grad glow_h glow_k anti_k belt moon |
//                     wind litmin haze flare insc ambient lightning rainbow | hue (Verlauf: 0 Lab über Weiß,
//                     1 OKLCh über den Farbkreis) lift (Aufhellung der Verlaufsmitte)
static const pal_def PRESETS[] = {
    //            zenith    horizon   glow      anti      sun       amb_top   amb_base  land      shade
    {"dawn",     {0x8fa8e0, 0xf7c6d9, 0xffd9b0, 0xc9b5e8, 0xffdcd4, 0xe4bce0, 0x8e84bc, 0xf2dff0, 0x9c90c8},
                 {0.95f, 5, -80, 0.38f, 0.8f, 0.9f, 0.8f, 0.25f, 0.35f, 0, 0.55f, 14, 0.85f, 0.55f, 0.9f, 0.4f,
                  1.0f, 0.55f, 1.0f, 0.3f, 0.35f, 120, 0, 0, 1, 0.02f}},
    {"noon",     {0x6fb6f0, 0xc8ecf6, 0xf4fbff, 0xb7e0f4, 0xfffcf2, 0xc4d6f2, 0x9fb4d6, 0xffffff, 0xa4b0d8},
                 {1.0f, 60, 20, 0.45f, 1.0f, 1.0f, 0.35f, 0, 0.35f, 0, 0.45f, 20, 0.6f, 0.35f, 0, 0,
                  1.0f, 0.62f, 1.0f, 0.15f, 0.35f, 150, 0, 0, 0, 0.03f}},
    {"golden",   {0x8cb0e8, 0xffd49a, 0xffb060, 0xecc0dc, 0xffcc88, 0xf0bcb8, 0x9c88c0, 0xfff0dc, 0xa890c8},
                 {1.15f, 12, 55, 0.42f, 1.0f, 0.8f, 0.9f, 0, 0.4f, 0, 0.85f, 16, 0.85f, 0.45f, 0.2f, 0,
                  1.0f, 0.5f, 1.0f, 0.45f, 0.4f, 140, 0, 0, 0, 0.07f}},
    {"sunset",   {0x5d6fb8, 0xff9fa0, 0xffb070, 0xb49ad8, 0xffc088, 0xe0a0b8, 0x8a70b0, 0xffd6cc, 0x8c78b8},
                 {1.2f, 1.5f, 75, 0.5f, 1.0f, 0.8f, 1.0f, 0.1f, 0.4f, 0, 0.55f, 13, 0.95f, 0.55f, 1.0f, 0.2f,
                  1.0f, 0.45f, 1.0f, 0.5f, 0.4f, 125, 0, 0, 1, 0}},
    {"dusk",     {0x3b3f86, 0xc89ac8, 0xf0a0a8, 0x8a78c0, 0xffa4cc, 0xc898d0, 0x8a70b8, 0xb8b0dc, 0x6c64a0},
                 {1.0f, -4, 95, 0.4f, 0.9f, 0.9f, 0.6f, 0.6f, 0.4f, 0, 0.6f, 12, 0.9f, 0.5f, 1.0f, 0.7f,
                  1.0f, 0.55f, 1.0f, 0, 0.3f, 100, 0, 0, 1, 0}},
    {"night",    {0x1d1a44, 0x4a3f86, 0x5a4a90, 0x2c2a5e, 0xdfe6ff, 0x5a5a9c, 0x2c2856, 0x7078c0, 0x40407a},
                 {0.45f, -25, 0, 0.3f, 0.8f, 1.0f, 0.5f, 1.0f, 0.45f, 0, 0.6f, 18, 0.5f, 0.3f, 0, 1.0f,
                  0.8f, 0.5f, 1.0f, 0, 0.35f, 85, 0, 0, 0, 0}},
    {"overcast", {0xc0bedc, 0xe4dcea, 0xeee6f0, 0xd4cfe4, 0xf2f0f8, 0xe2e0ee, 0xa8a4c8, 0xe4e4ee, 0xb4b4cc},
                 {0.45f, 35, 20, 0.93f, 0.35f, 1.3f, 0.15f, 0, 0.1f, 0, 0.45f, 25, 0.3f, 0.2f, 0, 0,
                  0.7f, 0.8f, 1.2f, 0, 0.3f, 135, 0, 0, 0, 0}},
    {"storm",    {0x4c4a6e, 0x86809e, 0xa497b8, 0x66628a, 0xd8d0e8, 0x9c98bc, 0x2a2644, 0x9c9cbc, 0x5c5a80},
                 {0.5f, 25, 20, 0.88f, 1.4f, 1.8f, 0.35f, 0, 0.25f, 0, 0.5f, 20, 0.3f, 0.2f, 0, 0,
                  2.0f, 0.7f, 1.2f, 0, 0.7f, 100, 0.5f, 0, 0, 0}},
    {"candy",    {0xa898f0, 0xffb8dc, 0xffeaa0, 0x98f0d0, 0xffeef4, 0xffb8e0, 0xc0a0f0, 0xfff4fc, 0xc4a8e0},
                 {0.95f, 20, 40, 0.5f, 1.1f, 0.8f, 1.2f, 0.3f, 0.6f, 0, 0.5f, 18, 0.8f, 0.7f, 0.3f, 0,
                  1.0f, 0.7f, 1.0f, 0.35f, 0.25f, 150, 0, 0.55f, 1, 0.03f}},
};
#define NPRESET ((int)(sizeof PRESETS / sizeof PRESETS[0]))
enum { P_DAWN, P_NOON, P_GOLDEN, P_SUNSET, P_DUSK, P_NIGHT, P_OVERCAST, P_STORM, P_CANDY };

#define MAX_CUSTOM 8
static struct { char name[24]; pal p; } CUSTOM[MAX_CUSTOM];
static int n_custom;
static pal PRE[NPRESET];

static void pal_from_def(pal *p, const pal_def *d) {
    for (int i = 0; i < NC; i++) rgb2lab(d->c[i], p->c[i]);
    memcpy(p->f, d->f, sizeof p->f);
}
static void pal_mix(pal *o, const pal *a, const pal *b, float t) {
    for (int i = 0; i < NC; i++) lmix(o->c[i], a->c[i], b->c[i], t);
    for (int i = 0; i < NF; i++) o->f[i] = a->f[i] + (b->f[i] - a->f[i]) * t;
}

// --- Zustand -----------------------------------------------------------------------------------------
typedef struct { uint32_t s, ls; } skylut;  // Himmel; Wolkenlicht rgb + Silberrand (Bit 24–31)
typedef struct {
    int16_t sh, u;         // Zeilenversatz (Scherung), LUT-Spalte 8.8
    float hzf;             // Horizontzeile dieser Spalte
    float qx, qy, hx, hy;  // Wolkentexel bei Tiefe z: q + h·z/texel (h = Blickrichtung, Vorwärtsanteil 1)
} skycol;
typedef struct {
    int on, x0, y0, w, h;
    float key;             // Zwischenspeicher: Pixel gelten für diese Parameter
    uint32_t px[48 * DG_HD * 48 * DG_HD];  // Farbe | Deckung<<24 (255 = deckend, sonst additiv); bis 48 Lua-Pixel
} overlay;

static struct {
    bool init, used, synced, begun;
    uint64_t tick, work_tick, style_tick;
    bool work_clouds;
    // Palette
    pal target, from, cur, lutpal;
    float fade_t, fade_len;   // Überblendung 0..1
    bool fading;
    int preset;               // -1 = eigene
    char pname[24];
    float time, timespeed;    // time < 0: feste Sonne aus der Palette
    float azbase;             // Richtung der Mittagssonne (Welt)
    float weather, storm;
    float ov[NF];             // Übersteuerungen aus sky.set (NaN = keine)
    float wind_x, wind_y, evolve, lightning;
    int quality;              // 0 = ohne Relief, 1 = mit
    float moon_phase;
    const dg_image *sunimg, *moonimg;
    // abgeleitet (pro Tick)
    float sun_az, sun_el, moon_az, moon_el, key_az, key_el, sunvis, moonvis;
    double off_x, off_y;      // Wind (Texel)
    double evo;               // Detail-Versatz (Texel)
    float flash;              // Blitz 0..1
    int flash2;               // Ticks bis zum Nachflackern
    bool bolt;                // in diesem Tick hat ein Blitz begonnen
    uint32_t rng;
    // LUT
    skylut lut[2][LN * LN];
    int front;                // aktive LUT
    int lut_row;              // nächste Zeile im Bau (−1 = nichts zu tun)
    bool lut_dirty;
    uint32_t amb[256], amb_f[256];  // Wolken-Umgebungslicht unten -> oben (ohne / mit Blitz)
    uint32_t land, shade;     // Tageslicht aufs Gelände, Wolkenschatten-Tönung
    int ambient;
    // Wolken
    int phase, mphase;        // 1-aus-64-Muster, Mip-Zeilen
    int pal_bands;
    bool full_rebuild;
    float lit_sig, lit_self;
    int32_t ldx, ldy, ldz;
    float cloud_cover;
    // pro Bild
    sky_cam cam;
    uint32_t *fb;
    int stride, x0, w, y0, y1, hzI;
    float frac, hz;
    bool clouds, hard, half;
    float tw;                 // Welteinheiten pro Höhenfeld-Einheit (Schichtdicke / 255)
    uint32_t flash_col;
    bool flash_on, ovl, stars_on;
    // Linsenreflex
    int sun_x, sun_y;
    bool sun_seen;
    uint32_t sun_val;
    float flare;
    double ms, prof_acc;
    int shadow_frame;
} K;

static skycol COL[SKY_MAXW];
static struct { float f, cx; int w; float e[SKY_MAXW], ci[SKY_MAXW], at[SKY_MAXW]; } CE;  // Spaltengeometrie
static uint32_t FOGC[SKY_MAXW];
// GPU-Wolken (sky_gpu_clouds): die CPU zeichnet dann nur Atmosphäre, Sonne, Mond, Sterne; Karte, Licht und Schatten laufen weiter
static struct { bool on; float qx, qy, texel, base, thick, znear, zfar, camz; uint32_t ls[SKY_MAXW * 2]; } GC;
static int16_t VT_[2 * MLIM + 1], *VT = VT_ + MLIM;
static uint16_t VRN_[(2 * NLIM + 1) * 16], *VRN = VRN_ + NLIM * 16;  // LUT-Zeile·LN je Zeilenabstand n und Bayer-Wert
static uint8_t VBN_[2 * NLIM + 1], *VBN = VBN_ + NLIM;              // Höhenband der Wolkenpalette je n
static uint8_t UCD[SKY_MAXW * 4];                                    // LUT-Spalte je Bildspalte und (y & 3)
static uint8_t OVC[SKY_MAXW];                                        // Spalte hat Sterne/Sonne/Mond/Regenbogen
static int16_t RBY[SKY_MAXW];                                        // Regenbogen: obere Zeile pro Spalte (-32768 = keiner)
static uint8_t RBA[SKY_MAXW];                                        // dessen Stärke pro Spalte
static int RBH;                                                      // Höhe des Bogens in Zeilen
static uint32_t RBC[64 * DG_HD];                                     // Farben von außen nach innen
#define PK 32                                                        // Lichtstufen der Wolkenpalette (0..2 in 1/16)
static uint32_t CPAL[LN * 2 * PK * 4];                               // Wolkenfarbe [u][Höhenband][Licht][w/64]
static uint8_t SILV[LN * 2];                                         // Silberrand-Stärke je u und Höhenband
static int8_t BK[16];                                                // Bayer-Versatz der Lichtstufe
static uint8_t POS64[64];  // Phase -> Versatz im 8×8-Raster der Wolkenkarte (Bayer-Reihenfolge: gleichmäßig verstreut)
#define KMAX 360
// Marsch-Schritte (für alle Spalten gleich): Tiefe z/texel, Basis EB und höchste mögliche Oberkante (Zeilen über
// dem Horizont), EB in 1/256 Zeilen, f/z, Ausblendung, Mip-Stufe mit Maske und Zeilenlänge
typedef struct { float zt, eb, etm, iz; int32_t eb8; uint16_t fd; uint8_t lv, sh; int32_t msk; } ksample;
static ksample KS[KMAX];
static int NK;
// Wolke einer Zeile (vom Marsch vorgerechnet): Licht kb = mix(unten, oben, w), Dünne (Silberrand), w/64, Deckung
typedef struct { uint8_t kb, th, wq, a; } clcell;
static clcell CLS[2][SKY_MAXH];           // je Kern ein Puffer, Index Zeile - y0
static struct { int i, ya, yb; } CLI[2];  // Spalte, deren Wolken im Puffer liegen (Sparstufe: Nachbar übernimmt)

static float vt_focal;
static uint16_t ATAB[256];
static uint8_t BAND[256 + 64];
static int8_t BO[16];
static const uint8_t B4[16] = {0, 8, 2, 10, 12, 4, 14, 6, 3, 11, 1, 9, 15, 7, 13, 5};
static uint8_t BD[16], BD2[16];

// Wolken
static uint8_t BASE[CN * CN], BASEH[CN * CN], DET[64 * 64], HGT[CN * CN];
static uint32_t CM0[CN * CN], CM1[128 * 128], CM2[64 * 64], CM3[32 * 32], CM4[16 * 16];
static uint32_t *const CMS[CLV] = {CM0, CM1, CM2, CM3, CM4};
static uint8_t SHA[128 * 128];  // Schattenkarte (Deckung, Stufe 1)
static uint8_t HPOW[256], EBEER[256], INSC[256];

// Sterne
static struct { float az, el, x, y, z; uint8_t col, big; float tw_f, tw_p, b; } STAR[NSTARS];
static uint8_t SP[SKY_MAXW * SKY_MAXH];
#define NSPL (NSTARS * 5 * DG_HD * DG_HD)   // HD: Sterne k×k
static int SPL[NSPL], n_spl;
static uint32_t STC[NSEL + 1];
static overlay OV[2];

// --- Rauschen (kachelbar) ------------------------------------------------------------------------
static inline uint32_t hash3(int x, int y, uint32_t s) {
    uint32_t h = (uint32_t)x * 0x8da6b343u ^ (uint32_t)y * 0xd8163841u ^ s * 0xcb1ab31fu;
    h ^= h >> 13; h *= 0x5bd1e995u; h ^= h >> 15; h *= 0x27d4eb2du; h ^= h >> 16;
    return h;
}
static inline float hf(uint32_t h) { return (h & 0xFFFFFF) * (1.0f / 16777216.0f); }
static float GRX[256], GRY[256];  // 256 Gradientenrichtungen (Winkelfunktionen nur einmal)
static float gnoise(float x, float y, int p, uint32_t s) {  // Gradientenrauschen, Periode p ≤ 64 Zellen (Zweierpotenz)
    static uint8_t G[64 * 64];  // Gradient je Gitterpunkt, einmal pro (p, s)
    static int cp = -1;
    static uint32_t cs;
    if (p != cp || s != cs) {
        cp = p; cs = s;
        for (int j = 0; j < p; j++)
            for (int i = 0; i < p; i++) G[j * p + i] = (uint8_t)(hash3(i, j, s) >> 16 & 255);
    }
    int xi = (int)x, yi = (int)y, m = p - 1;
    float fx = x - xi, fy = y - yi, n[4];
    for (int k = 0; k < 4; k++) {
        int dx = k & 1, dy = k >> 1;
        int h = G[((yi + dy) & m) * p + ((xi + dx) & m)];
        n[k] = GRX[h] * (fx - dx) + GRY[h] * (fy - dy);
    }
    float u = fx * fx * fx * (fx * (fx * 6 - 15) + 10), v = fy * fy * fy * (fy * (fy * 6 - 15) + 10);
    return (n[0] + (n[1] - n[0]) * u) + ((n[2] + (n[3] - n[2]) * u) - (n[0] + (n[1] - n[0]) * u)) * v;
}
// Worley F1, Periode p Zellen (x, y ≥ 0), 0..~1. Die Merkmalspunkte je Zelle werden einmal pro (p, s) berechnet.
static float worley(float x, float y, int p, uint32_t s) {
    static float PX[16 * 16], PY[16 * 16];
    static int cp = -1;
    static uint32_t cs;
    if (p != cp || s != cs) {
        cp = p; cs = s;
        for (int cy = 0; cy < p; cy++)
            for (int cx = 0; cx < p; cx++) {
                uint32_t h = hash3(cx, cy, s);
                PX[cy * p + cx] = 0.15f + 0.7f * hf(h); PY[cy * p + cx] = 0.15f + 0.7f * hf(h >> 7 ^ h * 0x9e3779b9u);
            }
    }
    int xi = (int)x, yi = (int)y;
    float best = 9;
    for (int dy = -1; dy <= 1; dy++)
        for (int dx = -1; dx <= 1; dx++) {
            int cx = xi + dx, cy = yi + dy;
            int k = (cy < 0 ? cy + p : cy >= p ? cy - p : cy) * p + (cx < 0 ? cx + p : cx >= p ? cx - p : cx);
            float ex = cx + PX[k] - x, ey = cy + PY[k] - y, d = ex * ex + ey * ey;
            if (d < best) best = d;
        }
    return sqrtf(best);
}

static void make_noise(void) {
    static float tmp[CN * CN];
    static int hist[4096];
    // Grundform: fBm (5 Oktaven) + „Blumenkohl“-Zellen (invertiertes Worley), dann Histogramm-Ausgleich,
    // damit die Bedeckung (cover) direkt dem Flächenanteil entspricht.
    memset(tmp, 0, sizeof tmp);
    for (int o = 0; o < 5; o++) {  // fBm, Oktave für Oktave
        int p = 4 << o;
        float a = 0.55f / (float)(1 << o) * 1.25f;
        for (int y = 0; y < CN; y++)
            for (int x = 0; x < CN; x++)
                tmp[y * CN + x] += gnoise((x + 0.5f) * p / CN, (y + 0.5f) * p / CN, p, 11 + o) * a;
    }
    for (int y = 0; y < CN; y++)  // Zellen getrennt (Merkmalspunkte je Periode zwischengespeichert)
        for (int x = 0; x < CN; x++) tmp[y * CN + x] += (1 - worley((x + 0.5f) * 6 / CN, (y + 0.5f) * 6 / CN, 6, 77)) * 0.42f;
    for (int y = 0; y < CN; y++)
        for (int x = 0; x < CN; x++) tmp[y * CN + x] += (1 - worley((x + 0.5f) * 12 / CN, (y + 0.5f) * 12 / CN, 12, 78)) * 0.16f;
    float lo = 1e9f, hi = -1e9f;
    for (int i = 0; i < CN * CN; i++) { if (tmp[i] < lo) lo = tmp[i]; if (tmp[i] > hi) hi = tmp[i]; }
    memset(hist, 0, sizeof hist);
    for (int i = 0; i < CN * CN; i++) hist[clampi((int)((tmp[i] - lo) / (hi - lo) * 4095), 0, 4095)]++;
    for (int i = 1; i < 4096; i++) hist[i] += hist[i - 1];
    for (int i = 0; i < CN * CN; i++) {
        int k = clampi((int)((tmp[i] - lo) / (hi - lo) * 4095), 0, 4095);
        BASE[i] = (uint8_t)clampi(hist[k] * 256 / (CN * CN + 1), 0, 255);
    }
    // Glatte Fassung für die Säulenhöhe (3× Kastenfilter 5×5, kachelbar): runde Kuppeln statt Nadeln
    static uint16_t t2[CN * CN];
    memcpy(BASEH, BASE, sizeof BASEH);
    for (int pass = 0; pass < 3; pass++) {
        for (int y = 0; y < CN; y++)
            for (int x = 0; x < CN; x++) {
                int a = 0;
                for (int k = -2; k <= 2; k++) a += BASEH[y * CN + ((x + k) & 255)];
                t2[y * CN + x] = (uint16_t)a;
            }
        for (int y = 0; y < CN; y++)
            for (int x = 0; x < CN; x++) {
                int a = 0;
                for (int k = -2; k <= 2; k++) a += t2[((y + k) & 255) * CN + x];
                BASEH[y * CN + x] = (uint8_t)(a / 25);
            }
    }
    // Detail 64×64: Quellwolken-Buckel (invertiertes Worley) + etwas fBm, kachelbar
    for (int y = 0; y < 64; y++)
        for (int x = 0; x < 64; x++) {
            float u = (x + 0.5f) / 64, v = (y + 0.5f) / 64;
            float w = 1 - worley(u * 5, v * 5, 5, 91) * 1.1f, g = gnoise(u * 8, v * 8, 8, 93) * 0.5f + 0.5f;
            DET[y * 64 + x] = (uint8_t)clampi((int)((w * 0.75f + g * 0.25f) * 290.0f), 0, 255);
        }
}

// --- Tabellen ----------------------------------------------------------------------------------------
static void make_stars(void) {
    uint32_t s = 0x5ca1ab1e;
    for (int i = 0; i < NSTARS; i++) {
        s = s * 1664525u + 1013904223u; float a = hf(s >> 4);
        s = s * 1664525u + 1013904223u; float e = hf(s >> 4);
        s = s * 1664525u + 1013904223u; float b = hf(s >> 4);
        s = s * 1664525u + 1013904223u;
        STAR[i].az = a * TAU;
        STAR[i].el = asinf(0.03f + 0.97f * e);
        STAR[i].x = cosf(STAR[i].el) * cosf(STAR[i].az); STAR[i].y = cosf(STAR[i].el) * sinf(STAR[i].az);
        STAR[i].z = sinf(STAR[i].el);
        STAR[i].b = 0.35f + 0.65f * b * b * b;  // wenige helle
        STAR[i].col = (uint8_t)(s >> 28 & 3);
        STAR[i].big = b > 0.93f;
        STAR[i].tw_f = 0.05f + 0.12f * hf(s >> 3);
        STAR[i].tw_p = hf(s * 2654435761u) * TAU;
    }
}

static void defaults(void);
static void sky_init(void) {
    if (K.init) return;
    K.init = true;
    for (int i = 0; i <= 4096; i++) {
        float v = i / 4096.0f;
        float s = v <= 0.0031308f ? v * 12.92f : 1.055f * powf(v, 1 / 2.4f) - 0.055f;
        L2S[i] = (uint8_t)clampi((int)(s * 255.0f + 0.5f), 0, 255);
    }
    for (int i = 0; i < NPRESET; i++) pal_from_def(&PRE[i], &PRESETS[i]);
    for (int k = 0; k < 256; k++) { GRX[k] = cosf(k * TAU / 256); GRY[k] = sinf(k * TAU / 256); }
    double t0 = dg_time_ms();
    make_noise();
    dg_log("sky: Wolkenrauschen in %.1f ms erzeugt", dg_time_ms() - t0);
    make_stars();
    for (int b = 0; b < 16; b++) {
        BD[b] = (uint8_t)(b * 16 + 8);
        BD2[b] = (uint8_t)(((b + 8) & 15) * 16 + 8);
    }
    for (int y = 0; y < 8; y++)  // Bayer 8×8
        for (int x = 0; x < 8; x++) {
            int v = 0, xx = x, yy = x ^ y;
            for (int bit = 0; bit < 3; bit++) v |= ((yy >> bit & 1) << (5 - 2 * bit)) | ((xx >> bit & 1) << (4 - 2 * bit));
            POS64[v] = (uint8_t)(y << 3 | x);
        }
    for (int t = 0; t < 256; t++) {  // Nubis 2017: Beer mit Mehrfachstreu-Anteil, τ = t/16
        float tau = t / 16.0f;
        float e = expf(-tau), m = 0.7f * expf(-0.25f * tau);
        EBEER[t] = (uint8_t)clampi((int)(255 * (e > m ? e : m) + 0.5f), 0, 255);
    }
    for (int h = 0; h < 256; h++) HPOW[h] = (uint8_t)clampi((int)(255 * powf(h / 255.0f, 0.7f) + 0.5f), 0, 255);
    defaults();
}

// --- Palette auswerten -------------------------------------------------------------------------------
static float ovf(int i, float v) { return K.ov[i] == K.ov[i] ? K.ov[i] : v; }

// Tageszeit -> Palette (OKLab-Überblendung zwischen Schlüsseln nach Sonnenhöhe)
static void tod_palette(pal *o, float time) {
    float el = sinf(PI * (time - 6.0f) / 12.0f) * 62.0f;  // Grad
    bool am = time < 12.0f;
    int lo_k, hi_k;
    float t;
    static const float E[] = {-14, -4, 2, 11, 34};
    int keys[5] = {P_NIGHT, P_DUSK, am ? P_DAWN : P_SUNSET, P_GOLDEN, P_NOON};
    if (am && el < 2) keys[1] = P_DUSK;
    if (el <= E[0]) { *o = PRE[P_NIGHT]; lo_k = hi_k = -1; t = 0; }
    else if (el >= E[4]) { *o = PRE[P_NOON]; lo_k = hi_k = -1; t = 0; }
    else {
        int k = 0;
        while (k < 3 && el > E[k + 1]) k++;
        lo_k = keys[k]; hi_k = keys[k + 1];
        t = smooth(0, 1, (el - E[k]) / (E[k + 1] - E[k]));
        pal_mix(o, &PRE[lo_k], &PRE[hi_k], t);
    }
    o->f[F_EL] = el;
    o->f[F_AZ] = (time - 12.0f) / 12.0f * 160.0f;  // Osten -> Süden -> Westen
}

static void weathered(pal *o, const pal *base, const pal *w, float amt) {
    // Wetter als zweite Achse: Farben des Wetters, aber so hell wie die Tageszeit (Gewitter nachts = dunkel)
    pal ws = *w;
    float lb = (base->c[C_ZEN][0] + base->c[C_HOR][0]) * 0.5f, lw = (w->c[C_ZEN][0] + w->c[C_HOR][0]) * 0.5f;
    float k = lw > 0.01f ? lb / lw : 1;
    if (k > 1) k = 1;
    for (int i = 0; i < NC; i++) ws.c[i][0] *= (i == C_LAND ? (0.5f + 0.5f * k) : k);
    ws.f[F_EL] = base->f[F_EL]; ws.f[F_AZ] = base->f[F_AZ]; ws.f[F_STARS] = base->f[F_STARS] * 0.2f;
    ws.f[F_MOON] = base->f[F_MOON] * 0.3f;
    pal_mix(o, base, &ws, amt);
}

static void eval_palette(void) {
    pal tgt;
    if (K.time >= 0) tod_palette(&tgt, K.time);
    else tgt = K.target;
    if (K.weather > 0) weathered(&tgt, &tgt, &PRE[P_OVERCAST], sat(K.weather));
    if (K.storm > 0) weathered(&tgt, &tgt, &PRE[P_STORM], sat(K.storm));
    if (K.fading) pal_mix(&K.cur, &K.from, &tgt, smooth(0, 1, K.fade_t));
    else K.cur = tgt;
    for (int i = 0; i < NF; i++) K.cur.f[i] = ovf(i, K.cur.f[i]);
    const float *f = K.cur.f;
    K.sun_el = f[F_EL] * DEG;
    K.sun_az = K.azbase + f[F_AZ] * DEG;
    K.moon_az = K.sun_az + PI;
    K.moon_el = K.time >= 0 ? (-K.sun_el > 0.35f ? -K.sun_el : 0.35f) : 0.62f;
    float ws = smooth(-8 * DEG, -2 * DEG, K.sun_el);
    K.sunvis = smooth(-2.5f * DEG, 0.5f * DEG, K.sun_el);
    K.moonvis = f[F_MOON];
    if (ws >= 0.5f) { K.key_az = K.sun_az; K.key_el = K.sun_el; }
    else { K.key_az = K.moon_az; K.key_el = K.moon_el; }
    // LUT neu, wenn sich etwas sichtbar geändert hat
    float d = fabsf(K.cur.f[F_EL] - K.lutpal.f[F_EL]) + fabsf(K.cur.f[F_AZ] - K.lutpal.f[F_AZ]) * 0.2f;
    for (int i = 0; i < NC; i++)
        d += (fabsf(K.cur.c[i][0] - K.lutpal.c[i][0]) + fabsf(K.cur.c[i][1] - K.lutpal.c[i][1]) +
              fabsf(K.cur.c[i][2] - K.lutpal.c[i][2])) * 40.0f;
    for (int i = F_SUNI; i < NF; i++)
        if (i != F_EL && i != F_AZ && i != F_COVER && i != F_THICK && i != F_SIGMA && i != F_EDGE && i != F_BANDS)
            d += fabsf(K.cur.f[i] - K.lutpal.f[i]) * 4.0f;
    if (d > 0.08f) K.lut_dirty = true;
}

// --- Himmels-LUT -------------------------------------------------------------------------------------
static inline float row_t(int v) {  // Zeile -> tan(Elevation); Zeile 0 = unter dem Horizont
    if (v <= 0) return 0;
    float q = (v - 0.5f) / (LN - 1.5f);
    return TMAX * q * q;
}
static inline float col_g(int u) { float q = (u + 0.5f) / LN; return PI * q * q; }  // Spalte -> Azimutabstand

static void lut_rows(skylut *dst, int v0, int v1) {
    const pal *P = &K.lutpal;
    const float *f = P->f;
    float els = K.sun_el, sels = sinf(els), cels = cosf(els);
    float elm = K.moon_el, selm = sinf(elm), celm = cosf(elm);
    float glowh = (f[F_GLOWH] > 1 ? f[F_GLOWH] : 1) * DEG;
    float tw = smooth(-10 * DEG, -6 * DEG, els) * (1 - smooth(2 * DEG, 8 * DEG, els));  // Dämmerungsfenster
    float sunv = K.sunvis, moonv = K.moonvis;
    float glowk = f[F_GLOWK] * (0.45f + 0.55f * (1 - smooth(5 * DEG, 40 * DEG, els))) * smooth(-12 * DEG, -3 * DEG, els);
    float sunglow[3], moonglow[3], earth[3];
    lmix(sunglow, P->c[C_SUN], P->c[C_GLOW], 0.3f);
    sunglow[0] = sunglow[0] + 0.06f > 1 ? 1 : sunglow[0] + 0.06f;
    lmix(moonglow, P->c[C_HOR], P->c[C_SUN], 0.35f);
    lmix(earth, P->c[C_ANTI], P->c[C_ZEN], 0.55f);
    earth[0] *= 0.82f;
    // Wolkenlicht: Farbe der Lichtquelle (Sonne oder Mond)
    float wsun = smooth(-8 * DEG, -2 * DEG, els);
    uint32_t kc = lab2rgb(P->c[C_SUN]);
    float ki = wsun >= 0.5f ? f[F_SUNI] * (0.62f + 0.38f * smooth(-6 * DEG, 4 * DEG, els)) : 0.55f + 0.45f * moonv;
    float kr = (kc >> 16 & 255) * ki, kg = (kc >> 8 & 255) * ki, kb = (kc & 255) * ki;
    float kel = K.key_el, skel = sinf(kel), ckel = cosf(kel);
    bool key_moon = wsun < 0.5f;
    float litmin = f[F_LITMIN], silver = f[F_SILVER];
    float cg_[LN], gp[LN], ap[LN], a2[LN];
    for (int u = 0; u < LN; u++) {
        float g = col_g(u), cg = cosf(g);
        cg_[u] = cg;
        gp[u] = powf(0.5f + 0.5f * cg, 1.6f);     // Glut zur Sonne
        ap[u] = powf(0.5f - 0.5f * cg, 1.5f);     // Gegenseite
        a2[u] = (0.5f - 0.5f * cg) * (0.5f - 0.5f * cg);
    }
    for (int v = v0; v < v1; v++) {
        float t = row_t(v), el = atanf(t), sel = sinf(el), cel = cosf(el);
        float base[3];
        float gt = powf(sat(el / (PI * 0.5f)), f[F_GRAD]);
        if (f[F_HUE] >= 0.5f) lch_mix(base, P->c[C_HOR], P->c[C_ZEN], gt);
        else lmix(base, P->c[C_HOR], P->c[C_ZEN], gt);
        base[0] += f[F_LIFT] * 4 * gt * (1 - gt);  // Verlaufsmitte aufhellen (Goldene Stunde: cremeweißes Band)
        float eh = expf(-el / glowh), ea = expf(-el / (glowh * 1.6f));
        float bw = tw * f[F_BELT] * expf(-((el - 9 * DEG) / (6 * DEG)) * ((el - 9 * DEG) / (6 * DEG)));
        float sw = tw * f[F_BELT] * sat((3 * DEG - el) / (4 * DEG)) * 0.7f;
        for (int u = 0; u < LN; u++) {
            float cg = cg_[u], c[3];
            c[0] = base[0]; c[1] = base[1]; c[2] = base[2];
            lmix(c, c, P->c[C_GLOW], sat(eh * gp[u] * glowk));
            lmix(c, c, P->c[C_ANTI], sat(ea * ap[u] * f[F_ANTIK]));
            lmix(c, c, earth, sat(sw * a2[u]));
            lmix(c, c, P->c[C_ANTI], sat(bw * a2[u] * 1.2f));
            float cth = sel * sels + cel * cels * cg;  // cos Winkel zur Sonne
            if (cth > 0 && sunv > 0) {
                float c2 = cth * cth, c4 = c2 * c2, c8 = c4 * c4, c16 = c8 * c8, c64 = c16 * c16 * c16 * c16;
                float au = (0.55f * c8 * c4 + 0.75f * c64 * c64) * sunv * (0.6f + 0.4f * f[F_SUNI]);
                lmix(c, c, sunglow, sat(au));
            }
            float cmo = sel * selm - cel * celm * cg;  // Mond gegenüber der Sonne
            if (cmo > 0 && moonv > 0) {
                float c2 = cmo * cmo, c4 = c2 * c2, c8 = c4 * c4, c16 = c8 * c8, c32 = c16 * c16;
                lmix(c, c, moonglow, sat((0.35f * c32 + 0.25f * c16 * c4) * moonv));
            }
            skylut *e = &dst[v * LN + u];
            e->s = lab2rgb(c);
            // Wolkenlicht: von der Sonne abgewandt sieht man die beleuchteten Flanken (hell), zur Sonne hin
            // die Schattenseiten mit hellem Silberrand an dünnen Stellen (Phasenfunktion, Nubis „silver lining“).
            float ck = key_moon ? cmo : cth;                    // cos Winkel zur Lichtquelle
            float ch = key_moon ? -cg : cg;                     // horizontal
            float front = sat(0.5f - 0.5f * ch * ckel);        // 1 = Licht im Rücken
            float lit = litmin + (1 - litmin) * front;
            float ckp = ck > 0 ? ck : 0, k2 = ckp * ckp, k4 = k2 * k2, k8 = k4 * k4;
            float sil = silver * (0.85f * k8 * k4 + 0.35f * k2) * (key_moon ? 0.6f : 1.0f);
            (void)skel;
            lit *= 1.18f;
            e->ls = (uint32_t)clampi((int)(kr * lit), 0, 255) << 16 | (uint32_t)clampi((int)(kg * lit), 0, 255) << 8 |
                    (uint32_t)clampi((int)(kb * lit), 0, 255) | (uint32_t)clampi((int)(sil * 200.0f), 0, 255) << 24;
        }
    }
}

// Abgeleitete Farben, sobald eine LUT fertig ist
static void lut_finish(void) {
    const pal *P = &K.lutpal;
    float c[3];
    for (int w = 0; w < 256; w++) {
        lmix(c, P->c[C_AMBB], P->c[C_AMBT], powf(w / 255.0f, 0.8f));
        K.amb[w] = lab2rgb(c);
    }
    K.land = lab2rgb(P->c[C_LAND]);
    K.shade = lab2rgb(P->c[C_SHADE]);
    K.ambient = clampi((int)P->f[F_AMB], 0, 256);
}

// Wolkenpalette: Farbe = Umgebung(w) -> Wolkenlicht(Richtung) mit Licht k (0..1), darüber Silberrand bis 2.
// Zwei Höhenbänder (flach / steil) je LUT-Spalte, damit die Aureole um eine hohe Sonne nicht verloren geht.
static void build_cpal(void) {
    const skylut *LUT = K.lut[K.front];
    int bands = clampi((int)(K.lutpal.f[F_BANDS] + 0.5f), 0, 8);
    K.pal_bands = bands;
    static const int VROW[2] = {LN / 3, LN * 2 / 3};
    for (int u = 0; u < LN; u++)
        for (int vb = 0; vb < 2; vb++) {
            uint32_t ls = LUT[VROW[vb] * LN + u].ls;
            SILV[u * 2 + vb] = (uint8_t)(ls >> 24);
            int r1 = ls >> 16 & 255, g1 = ls >> 8 & 255, b1 = ls & 255;
            for (int wq = 0; wq < 4; wq++) {
                uint32_t am = K.amb[wq * 85];
                int r0 = am >> 16 & 255, g0 = am >> 8 & 255, b0 = am & 255;
                for (int k = 0; k < PK; k++) {
                    int kk = k * 16 + 8, D = kk > 255 ? 255 : kk, ex = kk > 255 ? kk - 255 : 0;
                    if (bands >= 2) {  // weiche Stufen: halb Stufe, halb Verlauf
                        float step = 255.0f / (bands - 1);
                        D = (int)(floorf(D / step + 0.5f) * step * 0.7f + D * 0.3f);
                    }
                    int cr = r0 + ((r1 - r0) * D >> 8) + (r1 * ex >> 8);
                    int cg = g0 + ((g1 - g0) * D >> 8) + (g1 * ex >> 8);
                    int cb = b0 + ((b1 - b0) * D >> 8) + (b1 * ex >> 8);
                    CPAL[((u * 2 + vb) * PK + k) * 4 + wq] = rgb(cr, cg, cb);
                }
            }
        }
}

static void lut_step(bool all) {
    if (K.lut_row < 0) {
        if (!K.lut_dirty) return;
        K.lut_dirty = false;
        K.lutpal = K.cur;
        K.lut_row = 0;
    }
    int back = K.front ^ 1;
    int v1 = all ? LN : K.lut_row + LN / 4;
    lut_rows(K.lut[back], K.lut_row, v1);
    K.lut_row = v1;
    if (K.lut_row >= LN) {
        K.front = back;
        K.lut_row = -1;
        lut_finish();
        build_cpal();
        if (all && K.lut_dirty) lut_step(true);
    }
}

// --- Wolkenkarte ---------------------------------------------------------------------------------------
static inline int det_at(int x, int y, int ex, int ey) {  // Detail bilinear, Versatz 8.8 Texel
    int px = (x << 8) + ex, py = (y << 8) + ey;
    int x0 = px >> 8 & 63, y0 = py >> 8 & 63, fx = px & 255, fy = py & 255;
    int x1 = (x0 + 1) & 63, y1 = (y0 + 1) & 63;
    int a = DET[y0 << 6 | x0], b = DET[y0 << 6 | x1], c = DET[y1 << 6 | x0], d = DET[y1 << 6 | x1];
    int t = a + ((b - a) * fx >> 8), s = c + ((d - c) * fx >> 8);
    return t + ((s - t) * fy >> 8);
}

static struct { int cov, rcov, erode, ex, ey, sig, self, insc_k, under; float kh, lx, ly, lz; } CP;

static void cloud_params(void) {
    const float *f = K.cur.f;
    float cover = sat(f[F_COVER]);
    CP.cov = clampi((int)(cover * 255), 0, 255);
    CP.rcov = CP.cov > 0 ? 65536 / CP.cov : 0;
    CP.erode = clampi((int)(80 + 60 * (1 - cover)), 0, 255);
    CP.ex = (int)(fmod(K.evo, 64.0) * 256.0);
    CP.ey = (int)(fmod(K.evo * 0.61, 64.0) * 256.0);
    // Licht: Richtung der Lichtquelle, Schritte durchs Höhenfeld (Dicke in Texeln = thick·12)
    float ttex = 12.0f * (f[F_THICK] > 0.1f ? f[F_THICK] : 0.1f);
    float el = K.key_el < 5 * DEG ? 5 * DEG : K.key_el;
    float horiz = ttex / tanf(el);
    if (horiz > 11) horiz = 11;  // tiefe Sonne: nur die Nachbarschaft wirft Schatten (sonst alles grau)
    float st = horiz / 5.0f;
    K.ldx = (int32_t)(cosf(K.key_az) * st * 65536.0f);
    K.ldy = (int32_t)(sinf(K.key_az) * st * 65536.0f);
    K.ldz = (int32_t)(st * tanf(el) / ttex * 255.0f);
    float sig = f[F_SIGMA] * (0.9f + 0.5f * sat(f[F_STORM] * 2));
    CP.sig = clampi((int)(sig * 40.0f), 1, 4096);  // eine volle Schichtdicke im Weg ≈ τ 2,5 (Index = τ·16)
    CP.self = clampi((int)((1.0f / sinf(el) > 3 ? 3 : 1.0f / sinf(el)) * 0.55f * 256.0f), 0, 1024);
    CP.insc_k = clampi((int)(f[F_INSC] * 256), 0, 256);
    CP.under = clampi((int)((1 - smooth(-2 * DEG, 6 * DEG, K.sun_el)) * smooth(-10 * DEG, -3 * DEG, K.sun_el) * 256), 0, 256);
    CP.erode = clampi((int)(CP.erode * (1 - smooth(0.75f, 1.0f, cover))), 0, 255);
    CP.kh = ttex / 255.0f * 0.5f;  // Höhenfeld-Einheit -> Texel, Differenz über 2 Texel
    CP.lx = cosf(K.key_az) * cosf(el); CP.ly = sinf(K.key_az) * cosf(el); CP.lz = sinf(el);
    for (int h = 0; h < 256; h++) INSC[h] = (uint8_t)clampi((int)(255 * (1 - f[F_INSC] * powf(h / 255.0f, 0.7f))), 0, 255);
    K.cloud_cover = cover;
}

static void cloud_texel(int x, int y) {
    int i = y << 8 | x;
    int d = 0, d0 = 0, N = 0;
    if (CP.cov) {
        int B = BASE[i];
        N = det_at(x, y, CP.ex, CP.ey);
        d = (B - (255 - CP.cov)) * CP.rcov >> 8;
        d = d > 0 ? d - ((255 - N) * CP.erode >> 8) : 0;
        d = clampi(d, 0, 255);
        d0 = (BASEH[i] - (255 - CP.cov)) * CP.rcov >> 8;
    }
    // Höhe aus der glatten Grundform (runde Kuppeln), Deckung aus der ausgefransten Dichte
    if (d0 > d * 2) d0 = d * 2;  // zum Rand hin flach: runde Flanken statt Mauern
    int h = d && d0 > 0 ? HPOW[clampi(d0, 0, 255)] * (150 + (N * 105 >> 8)) >> 8 : 0;  // Blumenkohl-Buckel oben
    HGT[i] = (uint8_t)h;
    int tt = 0, tb = h * CP.self >> 8;
    int32_t px = x << 16, py = y << 16;
    for (int k = 1; k <= 5; k++) {
        px += K.ldx; py += K.ldy;
        int zk = k * K.ldz;
        int hn = HGT[(py >> 16 & 255) << 8 | (px >> 16 & 255)];
        int ot = hn - (h + zk); tt += ot > 0 ? ot : 0;
        int ob = hn - zk; tb += ob > 0 ? ob : 0;
    }
    int Dt = EBEER[clampi(tt * CP.sig >> 8, 0, 255)];
    int Db = EBEER[clampi(tb * CP.sig >> 8, 0, 255)] * INSC[h] >> 8;
    // Hangneigung der Kuppel zur Sonne (Lambert): jede Beule hat eine Licht- und eine Schattenseite
    int gx = HGT[y << 8 | ((x + 1) & 255)] - HGT[y << 8 | ((x - 1) & 255)];
    int gy = HGT[((y + 1) & 255) << 8 | x] - HGT[((y - 1) & 255) << 8 | x];
    float nx = -gx * CP.kh, ny = -gy * CP.kh;
    float lam = (nx * CP.lx + ny * CP.ly + CP.lz) / sqrtf(1 + nx * nx + ny * ny);
    Dt = clampi((int)(Dt * (0.62f + 0.38f * lam)), 48, 255);
    if (CP.under) Db += (Dt - Db) * CP.under >> 8;  // Sonne knapp unter dem Horizont: Unterseiten glühen
    int cv = d ? (ATAB[d] > 255 ? 255 : ATAB[d]) : 0;  // Deckung nach Kantenstil (Mips mitteln sie weich)
    CM0[i] = (uint32_t)cv | (uint32_t)Dt << 8 | (uint32_t)Db << 16 | (uint32_t)h << 24;
}

static inline uint32_t avg4(uint32_t a, uint32_t b, uint32_t c, uint32_t d) {
    uint32_t lo = ((a & 0x00FF00FFu) + (b & 0x00FF00FFu) + (c & 0x00FF00FFu) + (d & 0x00FF00FFu) + 0x00020002u) >> 2 & 0x00FF00FFu;
    uint32_t hi = (((a >> 8) & 0x00FF00FFu) + ((b >> 8) & 0x00FF00FFu) + ((c >> 8) & 0x00FF00FFu) + ((d >> 8) & 0x00FF00FFu) + 0x00020002u) >> 2 & 0x00FF00FFu;
    return lo | hi << 8;
}

static void mip_rows(int l, int r0, int r1) {  // Stufe l (1..4), Zeilen [r0, r1)
    int n = CN >> l, pn = n * 2;
    const uint32_t *s = CMS[l - 1];
    uint32_t *d = CMS[l];
    for (int y = r0; y < r1; y++)
        for (int x = 0; x < n; x++) {
            const uint32_t *p = s + (2 * y) * pn + 2 * x;
            d[y * n + x] = avg4(p[0], p[1], p[pn], p[pn + 1]);
            if (l == 1) {  // Schattenkarte: Deckung (Kantenstil) gemittelt
                SHA[y * 128 + x] = (uint8_t)(d[y * n + x] & 255);
            }
        }
}



// Pro Bild 1 von 64 Texeln (Umlauf ≈ 1 s), während Überblendungen 4 von 64. Die Karte lebt im Wolkenraum,
// Wind verschiebt nur die Abtastung – das Nachziehen ist unsichtbar, solange sich Formen langsam ändern.
static void cloud_step(bool all) {
    cloud_params();
    int per = all ? 64 : K.fading ? 4 : 1;
    for (int j = 0; j < per; j++) {
        int p = POS64[(K.phase + j) & 63], ox = p & 7, oy = p >> 3;
        for (int y = oy; y < CN; y += 8)
            for (int x = ox; x < CN; x += 8) cloud_texel(x, y);
    }
    K.phase = (K.phase + per) & 63;
    if (all) {
        for (int l = 1; l < CLV; l++) mip_rows(l, 0, CN >> l);
    } else {
        int f = K.mphase = (K.mphase + 1) & 15;
        for (int l = 1; l < CLV; l++) {
            int n = CN >> l, q = n / 16;
            mip_rows(l, f * q, f * q + q);
        }
    }
}

// Kantenstil und Stufen (billig, jedes Bild)
static void style_tables(void) {
    const float *f = K.cur.f;
    float edge = sat(f[F_EDGE]);
    float w = edge >= 0.5f ? 0.07f : 0.45f - 0.6f * edge, e0 = 0.02f + 0.06f * edge;  // hart: schmale Rampe + Bayer-Schwelle
    for (int a = 0; a < 256; a++) ATAB[a] = (uint16_t)(a ? clampi((int)(smooth(e0, e0 + w, a / 255.0f) * 256.0f + 0.5f), 0, 256) : 0);
    int bands = clampi((int)(f[F_BANDS] + 0.5f), 0, 8);
    for (int b = 0; b < 16; b++) BK[b] = (int8_t)((b - 7.5f) * (bands >= 2 ? 0.6f : 1.0f));
    if (bands != K.pal_bands && K.lut_row < 0) build_cpal();
    if (bands < 2) {
        for (int i = 0; i < 256 + 64; i++) BAND[i] = (uint8_t)clampi(i - 32, 0, 255);
        memset(BO, 0, sizeof BO);
    } else {
        float step = 255.0f / (bands - 1);
        for (int i = 0; i < 256 + 64; i++) {
            float d = (float)(i - 32);
            int q = (int)floorf(d / step + 0.5f);
            float v = q * step;
            // weiche Stufen: halb Stufe, halb Original (Pastell statt Plakat)
            BAND[i] = (uint8_t)clampi((int)(v * 0.7f + clampi(i - 32, 0, 255) * 0.3f), 0, 255);
        }
        for (int b = 0; b < 16; b++) BO[b] = (int8_t)clampi((int)((b - 7.5f) / 16.0f * step * 0.3f), -31, 31);
    }
}

// --- Tick ----------------------------------------------------------------------------------------------
static void advance(int n) {
    float dt = n / (float)DG_TICK_HZ;
    float ws = ovf(F_WIND, K.cur.f[F_WIND]);
    K.off_x += K.wind_x * ws * dt;
    K.off_y += K.wind_y * ws * dt;
    K.evo += K.evolve * dt;
    if (K.time >= 0 && K.timespeed != 0) {
        K.time += K.timespeed * dt;
        K.time -= 24.0f * floorf(K.time / 24.0f);
    }
    if (K.fading) {
        K.fade_t += K.fade_len > 0 ? dt / K.fade_len : 1;
        if (K.fade_t >= 1) { K.fading = false; K.fade_t = 1; }
    }
    K.bolt = false;
    float light = K.lightning >= 0 ? K.lightning : K.cur.f[F_STORM];
    for (int i = 0; i < n; i++) {
        K.flash *= 0.86f;
        if (light > 0) {
            K.rng = K.rng * 1664525u + 1013904223u;
            if (hf(K.rng >> 4) < light * 0.012f) {
                K.rng = K.rng * 1664525u + 1013904223u;
                K.flash = 0.55f + 0.45f * hf(K.rng >> 4);
                K.bolt = true;
                K.flash2 = 5 + (int)(K.rng >> 29);  // Nachflackern wie bei echten Blitzen
            }
        }
        if (K.flash2 > 0 && --K.flash2 == 0) K.flash = K.flash > 0.7f ? K.flash : 0.7f;
    }
    if (K.flash < 0.01f) K.flash = 0;
    eval_palette();
}

bool sky_used(void) { return K.used; }

void sky_sync(uint64_t tick) {
    sky_init();
    K.used = true;
    if (!K.synced) { K.synced = true; K.tick = tick; eval_palette(); return; }
    if (tick <= K.tick) return;
    uint64_t n = tick - K.tick;
    K.tick = tick;
    advance(n > 600 ? 600 : (int)n);
}

// --- Überlagerungen: Sonne, Mond, Sterne ------------------------------------------------------------------
// Bildposition einer Richtung (az, el) für die aktuelle Kamera; false = hinter der Kamera
static bool project_dir(float az, float el, float *sx, float *sy) {
    float d = wrapf(az - K.cam.ang);
    if (fabsf(d) > 1.45f) return false;
    float cd = cosf(d);
    *sx = K.cam.cx + K.cam.focal * tanf(d);
    *sy = K.hz - K.cam.focal * tanf(el) / cd;
    if (K.cam.hzc) {
        int i = clampi((int)*sx, 0, K.w - 1);
        *sy += K.cam.hzc[i] - K.hz;
    }
    return true;
}

// Überlagerung mit (2R+1)² Lua-Pixeln (HD: je k×k Bildpixel), Mitte (Pixel R) auf (sx, sy)
static void ovl_place(overlay *o, float sx, float sy, int R, int k) {
    o->w = o->h = (2 * R + 1) * k;
    if (k == 1) { o->x0 = (int)floorf(sx) - R; o->y0 = (int)floorf(sy) - R; }
    else { o->x0 = (int)floorf(sx - (R + 0.5f) * k + 0.5f); o->y0 = (int)floorf(sy - (R + 0.5f) * k + 0.5f); }
}

static void build_sun(overlay *o, float sx, float sy) {
    const pal *P = &K.lutpal;
    const int k = ovl_k();
    float r = 5.5f + 3.0f * (1 - smooth(0, 25 * DEG, K.sun_el));  // stilisierte Horizont-Vergrößerung (Lua-Pixel)
    int R = (int)ceilf(r * 2.4f);
    if (R > 23) R = 23;
    ovl_place(o, sx, sy, R, k);
    o->on = 1;
    float key = r * 1000.0f + K.sunvis * 7.0f + P->c[C_SUN][0] * 13.0f + P->c[C_SUN][1] * 17.0f + P->c[C_GLOW][2] * 19.0f + k * 100003.0f;
    if (key == o->key) return;  // Pixel unverändert
    o->key = key;
    float core[3], rim[3], mid[3];
    memcpy(core, P->c[C_SUN], sizeof core);
    core[0] = core[0] + 0.08f > 1 ? 1 : core[0] + 0.08f;
    core[1] *= 0.5f; core[2] *= 0.5f;
    lmix(rim, P->c[C_SUN], P->c[C_GLOW], 0.5f);
    lmix(mid, core, rim, 0.45f);
    uint32_t cc = lab2rgb(core), cm = lab2rgb(mid), cr = lab2rgb(rim), cg = lab2rgb(P->c[C_GLOW]);
    float vis = K.sunvis;
    for (int y = 0; y < o->h; y++)
        for (int x = 0; x < o->w; x++) {
            // in Lua-Pixeln; HD: Abstand ab der Bildpixelmitte (feinerer Rand), Bayer-Raster in Lua-Pixeln
            float fx = k == 1 ? (float)x : (x + 0.5f) / k - 0.5f, fy = k == 1 ? (float)y : (y + 0.5f) / k - 0.5f;
            float dx = fx - R, dy = fy - R, d = sqrtf(dx * dx + dy * dy);
            uint32_t v = 0;
            int bay = B4[((y / k) & 3) << 2 | ((x / k) & 3)];
            if (d <= r - 1.6f) v = (d <= r * 0.45f ? cc : cm) | 255u << 24;
            else if (d <= r) v = cr | 255u << 24;
            else {
                float g = 1 - (d - r) / (R - r);
                if (g > 0) {
                    // Pixel-Halo: zwei Stufen mit Bayer-Kante statt weichem Verlauf
                    float a = g * g * 150.0f;
                    int q = a > 70 + bay * 3 ? 90 : a > 18 + bay * 2 ? 40 : 0;
                    if (q) v = cg | (uint32_t)q << 24;
                }
            }
            if (v && vis < 1) {
                uint32_t a = v >> 24;
                v = (v & 0xFFFFFF) | (uint32_t)(a == 255 ? (vis > 0.5f ? 255 : (int)(vis * 2 * 250)) : (int)(a * vis)) << 24;
            }
            o->px[y * o->w + x] = v;
        }
    o->on = 1;
}

// Mond mit Phase und Hasen-Schatten (tsuki no usagi) – 15 px Pixelkunst, prozedural beleuchtet
static const char *const MOONBUN[15] = {
    "...............", "...............", "......#........", ".....##..#.....", ".....#..##.....",
    "....###.#......", "...######......", "..#######......", "..########.....", "...#######.....",
    "....#####......", "..........##...", ".........###...", "...............", "...............",
};

static void build_moon(overlay *o, float sx, float sy) {
    const pal *P = &K.lutpal;
    const int k = ovl_k();
    int R = 13;
    ovl_place(o, sx, sy, R, k);
    uint32_t lit = lab2rgb(P->c[C_SUN]);
    float sh[3];
    memcpy(sh, P->c[C_SUN], sizeof sh);
    sh[0] *= 0.78f; sh[2] -= 0.03f;
    uint32_t spot = lab2rgb(sh);
    uint32_t glow = lab2rgb(P->c[C_SUN]);
    float r = 7.2f, ph = K.moon_phase;  // 0 = Vollmond, ±1 = Neumond
    float vis = K.moonvis;
    for (int yy = 0; yy < o->h; yy++)
        for (int xx = 0; xx < o->w; xx++) {
            const int x = xx / k, y = yy / k;   // Lua-Pixel (HD: Pixelkunst k-fach)
            float dx = x - R, dy = y - R, d = sqrtf(dx * dx + dy * dy);
            uint32_t v = 0;
            if (d <= r) {
                float nx = dx / r, nz = sqrtf(sat(1 - (dx * dx + dy * dy) / (r * r)));
                float lx = sinf(ph * PI), lz = cosf(ph * PI);
                bool on = nx * lx + nz * lz > -0.05f;
                int bx = x - R + 7, by = y - R + 7;
                bool bun = bx >= 0 && bx < 15 && by >= 0 && by < 15 && MOONBUN[by][bx] == '#';
                if (on) v = (bun ? spot : lit) | 255u << 24;
                else v = glow | 28u << 24;  // Erdschein
            } else if (d <= r + 5) {
                float g = 1 - (d - r) / 5;
                int bay = B4[(y & 3) << 2 | (x & 3)];
                int q = g * 60 > 20 + bay * 2 ? 30 : 0;
                if (q) v = glow | (uint32_t)q << 24;
            }
            if (v && vis < 1) {
                uint32_t a = v >> 24;
                v = (v & 0xFFFFFF) | (uint32_t)(a == 255 ? (vis > 0.5f ? 255 : (int)(vis * 2 * 250)) : (int)(a * vis)) << 24;
            }
            o->px[yy * o->w + xx] = v;
        }
    o->on = 1;
}

static void build_img(overlay *o, const dg_image *img, float sx, float sy, float vis) {
    const int k = ovl_k(), ik = img_k(img);   // Bildpunkte je Lua-Pixel: Ziel k, Bild ik (@2x)
    int w = img->w / ik < 48 ? img->w / ik : 48, h = img->h / ik < 48 ? img->h / ik : 48;
    w *= k; h *= k;
    o->w = w; o->h = h;
    o->x0 = (int)floorf(sx) - w / 2; o->y0 = (int)floorf(sy) - h / 2;
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++) {
            uint32_t p = img->px[(y * ik / k) * img->w + x * ik / k];
            uint32_t a = (uint32_t)((p >> 24) * vis);
            o->px[y * w + x] = (p & 0xFFFFFF) | (a >= 250 ? 255u : a > 0 ? a : 0) << 24;
        }
    o->on = 1;
}

static const uint32_t STARCOLS[4] = {0xfff8f0, 0xffd0ec, 0xc8fff0, 0xe0d0ff};

static void place_star_px(int x, int y, int e) {
    if ((unsigned)x >= (unsigned)K.w || y < K.y0 || y >= K.y1 || n_spl >= NSPL) return;
    int i = (y - K.y0) * K.w + x;
    if (SP[i]) return;
    SP[i] = (uint8_t)e;
    SPL[n_spl++] = i;
}

static void place_star(int x, int y, int e, int k) {  // ein Lua-Pixel (HD: k×k Bildpixel ab x, y)
    for (int j = 0; j < k; j++)
        for (int i = 0; i < k; i++) place_star_px(x + i, y + j, e);
}

// Regenbogen: Kreis mit 42° um den Gegenpunkt der Sonne, 6 Pastellbänder (außen rot .. innen lila), über dem
// Himmel und hinter den Wolken. Pro Spalte nur die Zeile des Bogens – der Kern prüft einen Zeilenbereich.
static void build_rainbow(void) {
    float amt = K.cur.f[F_RAINBOW] * K.sunvis;
    RBH = 0;
    for (int i = 0; i < K.w; i++) RBY[i] = -32768;
    if (amt < 0.02f || K.sun_el > 40 * DEG) return;
    static const uint32_t BANDS[6] = {0xffa0b4, 0xffcc9c, 0xfff2a8, 0xb8f0b8, 0xa8d4ff, 0xd0b4ff};
    float f = K.cam.focal, bw = f * 0.95f * DEG;  // Bandbreite ≈ 0,95°
    if (bw < 2 * ovl_k()) bw = (float)(2 * ovl_k());
    RBH = (int)(bw * 6 + 0.5f);
    if (RBH > 63 * DG_HD) RBH = 63 * DG_HD;
    for (int k = 0; k < RBH; k++) RBC[k] = BANDS[clampi((int)(k / bw), 0, 5)];
    static float arc_t[129], arc_el = -99;  // tan(Bogenhöhe) über |Δaz| (0..π), -1 = kein Bogen
    float els = -K.sun_el, azs = K.sun_az + PI, c42 = cosf(42 * DEG);
    if (arc_el != els) {
        arc_el = els;
        for (int k = 0; k <= 128; k++) {
            float d = k * PI / 128;
            float A = cosf(d) * cosf(els), B = sinf(els), R = sqrtf(A * A + B * B);
            float el = R < c42 + 1e-4f ? -1 : atan2f(B, A) + acosf(c42 / R);  // obere Lösung
            arc_t[k] = el < 0 || el > 1.2f ? -1 : tanf(el);
        }
    }
    float azr = wrapf(K.cam.ang - azs);
    for (int i = 0; i < K.w; i++) {
        float d = azr + CE.at[i];
        d = fabsf(d > PI ? d - TAU : d < -PI ? d + TAU : d);
        float tel = arc_t[(int)(d * (128 / PI) + 0.5f)];
        if (tel < 0) continue;
        float el = atanf(tel), ci = CE.ci[i];
        float hz = K.cam.hzc ? K.cam.hzc[i] : K.hz;
        int y = (int)floorf(hz - f * tel / ci - bw * 3);  // Bandmitte auf dem Bogen
        if (y + RBH <= K.y0 || y >= K.y1) continue;
        RBY[i] = (int16_t)y;
        RBA[i] = (uint8_t)clampi((int)(amt * 150 * smooth(0, 6 * DEG, el)), 0, 255);
        OVC[i] |= 2;
    }
    if (RBH) K.ovl = true;
}

static void build_overlays(void) {
    for (int i = 0; i < n_spl; i++) SP[SPL[i]] = 0;
    n_spl = 0;
    OV[0].on = OV[1].on = 0;
    K.sun_x = K.sun_y = -9999;
    float sx, sy;
    if (K.sunvis > 0 && project_dir(K.sun_az, K.sun_el, &sx, &sy)) {
        if (K.sunimg) build_img(&OV[0], K.sunimg, sx, sy, K.sunvis);
        else build_sun(&OV[0], sx, sy);
        K.sun_x = (int)floorf(sx); K.sun_y = (int)floorf(sy);
    }
    if (K.moonvis > 0.02f && K.moon_el > -0.05f && project_dir(K.moon_az + 0.35f, K.moon_el, &sx, &sy)) {
        if (K.moonimg) build_img(&OV[1], K.moonimg, sx, sy, K.moonvis);
        else build_moon(&OV[1], sx, sy);
    }
    for (int o = 0; o < 2; o++)  // ganz außerhalb -> aus
        if (OV[o].on && (OV[o].x0 >= K.w || OV[o].x0 + OV[o].w <= 0 || OV[o].y0 >= K.y1 || OV[o].y0 + OV[o].h <= K.y0)) OV[o].on = 0;
    // Sterne
    float stars = K.cur.f[F_STARS];
    K.stars_on = false;
    if (stars > 0.01f) {
        float t = (float)K.tick;
        float rot = K.time >= 0 ? K.time / 24.0f * TAU : 0;
        // Kamera im Sternenraum (Himmel dreht sich mit der Tageszeit um die senkrechte Achse)
        float ca = cosf(K.cam.ang - rot), sa = sinf(K.cam.ang - rot), fo = K.cam.focal;
        const int k = ovl_k();
        const float ko = (k - 1) * 0.5f;   // HD: k×k-Stern um den Punkt
        for (int e = 1; e <= NSEL; e++) {
            int cls = (e - 1) % 3;
            const uint32_t c = STARCOLS[((e - 1) / 3) & 3];
            float tw = 0.72f + 0.28f * sinf(t * (0.04f + 0.09f * ((e * 37) % 17) / 17.0f) + e * 1.7f);
            float k = stars * tw * (cls == 0 ? 1.0f : cls == 1 ? 0.7f : 0.45f);
            STC[e] = rgb((int)((c >> 16 & 255) * k), (int)((c >> 8 & 255) * k), (int)((c & 255) * k));
        }
        for (int i = 0; i < NSTARS; i++) {
            float el = STAR[i].el;
            float fw = STAR[i].x * ca + STAR[i].y * sa;
            if (fw < 0.15f) continue;
            float rt = -STAR[i].x * sa + STAR[i].y * ca, kz = fo / fw;
            sx = K.cam.cx + rt * kz;
            int x = (int)floorf(sx - ko);
            if (x < -2 * k || x > K.w + k) continue;
            sy = (K.cam.hzc ? K.cam.hzc[clampi(x, 0, K.w - 1)] : K.hz) - STAR[i].z * kz;
            int y = (int)floorf(sy - ko);
            if (x < -2 * k || x > K.w + k || y < K.y0 - 2 * k || y > K.y1 + k) continue;
            float bright = STAR[i].b * smooth(2 * DEG, 12 * DEG, el);
            if (bright < 0.08f) continue;
            // Eintrag e = 1 + Gruppe·3 + Klasse: Gruppe & 3 = Farbe, Klasse 0 hell .. 2 schwach, Funkeln je Eintrag
            int cls = bright > 0.7f ? 0 : bright > 0.4f ? 1 : 2;
            int g = ((i / 4) * 4 + STAR[i].col) % 84;
            place_star(x, y, 1 + g * 3 + cls, k);
            if (STAR[i].big) {  // helle Sterne als kleines Funkelkreuz
                int ea = 1 + g * 3 + 2;
                place_star(x - k, y, ea, k); place_star(x + k, y, ea, k);
                place_star(x, y - k, ea, k); place_star(x, y + k, ea, k);
            }
        }
        K.stars_on = n_spl > 0;
    }
    K.ovl = K.stars_on || OV[0].on || OV[1].on;
    memset(OVC, 0, (size_t)K.w);
    build_rainbow();
    for (int i = 0; i < n_spl; i++) OVC[SPL[i] % K.w] |= 1;
    for (int o = 0; o < 2; o++)
        if (OV[o].on)
            for (int x = OV[o].x0 < 0 ? 0 : OV[o].x0; x < OV[o].x0 + OV[o].w && x < K.w; x++) OVC[x] |= 1;
}

// --- Bild: Tabellen -------------------------------------------------------------------------------------
static void build_vt(float focal) {  // Viertelzeilen über dem Horizont -> LUT-Zeile 8.8
    if (focal == vt_focal) return;
    vt_focal = focal;
    for (int m = -MLIM; m <= MLIM; m++) {
        float t = m / (4.0f * focal);
        float row = t <= 0 ? 0 : 0.5f + (LN - 1.5f) * sqrtf(t / TMAX);
        VT[m] = (int16_t)clampi((int)(row * 256.0f), 0, (LN - 1) * 256);
    }
}

void sky_work(void) {
    if (K.work_tick == K.tick + 1) return;
    K.work_tick = K.tick + 1;
    lut_step(false);
    if (K.work_clouds) cloud_step(false);
}

static void build_vt(float focal);
void sky_begin(const sky_cam *c) {
    double t0 = dg_time_ms();
    sky_init();
    if (!K.synced) sky_sync(0);
    K.used = true;
    K.cam = *c;
    K.fb = c->fb; K.stride = c->stride; K.x0 = c->x0;
    K.w = clampi(c->w, 0, SKY_MAXW);
    K.y0 = c->y0; K.y1 = c->y1 > c->y0 + SKY_MAXH ? c->y0 + SKY_MAXH : c->y1;
    float hz = c->hz;
    if (hz < K.y0 - 800) hz = (float)(K.y0 - 800);
    if (hz > K.y1 + 800) hz = (float)(K.y1 + 800);
    K.hz = hz;
    K.hzI = (int)floorf(hz);
    K.frac = hz - K.hzI;
    float f = c->focal > 10 ? c->focal : 10;
    K.cam.focal = f;
    K.begun = true;

    // amortisierte Arbeit einmal pro Tick (Neubau sofort, sonst hier oder – mit c->defer – in sky_work,
    // z. B. auf dem zweiten Kern, während der Renderer Modelle zeichnet)
    if (K.style_tick != K.tick + 1) { K.style_tick = K.tick + 1; style_tables(); }
    K.work_clouds = c->clouds;
    if (K.full_rebuild) {
        K.lut_dirty = true;
        K.lut_row = -1;
        lut_step(true);
        cloud_step(true);
        K.full_rebuild = false;
        K.work_tick = K.tick + 1;
    } else if (!c->defer) {
        sky_work();
    }
    const skylut *LUT = K.lut[K.front];
    build_vt(f);

    // Spalten
    float ca = cosf(c->ang), sa = sinf(c->ang);
    float texel = c->texel > 1e-4f ? c->texel : 1;
    float cz = c->z < c->cloud_h - 1e-3f ? c->z : c->cloud_h - 1e-3f;
    float dh = c->cloud_h - cz;
    double qx = c->x / texel - K.off_x, qy = c->y / texel - K.off_y;
    qx = qx - 256.0 * floor(qx / 256.0) + 65536.0;
    qy = qy - 256.0 * floor(qy / 256.0) + 65536.0;
    float hzmax = -1e9f;
    if (f != CE.f || c->cx != CE.cx || K.w != CE.w) {  // Spaltengeometrie nur bei neuer Brennweite
        CE.f = f; CE.cx = c->cx; CE.w = K.w;
        for (int i = 0; i < K.w; i++) {
            CE.e[i] = (i + 0.5f - c->cx) / f;
            CE.ci[i] = 1.0f / sqrtf(1 + CE.e[i] * CE.e[i]);
            CE.at[i] = atanf(CE.e[i]);
        }
    }
    float azr = wrapf(c->ang - K.sun_az);
    for (int i = 0; i < K.w; i++) {
        skycol *s = &COL[i];
        float e = CE.e[i];
        float g = azr + CE.at[i];
        g = fabsf(g > PI ? g - TAU : g < -PI ? g + TAU : g);
        s->u = (int16_t)clampi((int)((sqrtf(g / PI) * LN - 0.5f) * 256.0f), 0, (LN - 1) * 256);
        s->sh = (int16_t)(c->hzc ? (int)floorf(c->hzc[i] - hz + 0.5f) : 0);
        s->hzf = c->hzc ? c->hzc[i] : hz;
        if (s->hzf > hzmax) hzmax = s->hzf;
        s->qx = (float)qx; s->qy = (float)qy;
        s->hx = ca - sa * e; s->hy = sa + ca * e;
        FOGC[i] = LUT[s->u >> 8].s;  // Zeile 0 = Horizont
    }
    // Wolken: Tiefenschritte des Spaltenmarsches (für alle Spalten gleich, Tiefe = Vorwärtsabstand wie bei vox)
    const float *pf = K.cur.f;
    float T = 12.0f * (pf[F_THICK] > 0.1f ? pf[F_THICK] : 0.1f) * texel;  // Schichtdicke (Welt)
    K.tw = T / 255.0f;
    float haze = pf[F_HAZE] > 0.2f ? pf[F_HAZE] : 0.2f;
    float zfar = 256.0f * texel * 2.4f * haze, znear = zfar * 0.3f;  // Periode der Karte begrenzt die Sicht
    {   // für die GPU-Wolken: dieselbe Schicht, dieselbe Karte, Licht je Spalte (zwei Höhenbänder wie build_cpal)
        GC.qx = (float)qx; GC.qy = (float)qy; GC.texel = texel; GC.base = c->cloud_h; GC.thick = T;
        GC.znear = znear; GC.zfar = zfar; GC.camz = cz;
        for (int i = 0; i < K.w; i++) {
            GC.ls[2 * i] = LUT[(LN / 3) * LN + (COL[i].u >> 8)].ls;
            GC.ls[2 * i + 1] = LUT[(LN * 2 / 3) * LN + (COL[i].u >> 8)].ls;
        }
    }
    K.clouds = c->clouds && K.cloud_cover > 0.001f;
    K.half = K.quality <= 0;
    CLI[0].i = CLI[1].i = -9;
    NK = 0;
    float E0 = hzmax - K.y0;  // Zeilen über dem Horizont an der Oberkante
    if (K.clouds && E0 > 0.5f && !GC.on) {
        float z = dh * f / E0;
        float st0 = K.quality > 1 ? 0.016f : K.quality > 0 ? 0.024f : 0.03f;
        float emin = K.quality > 1 ? 0.7f : K.quality > 0 ? 1.1f : 1.4f;
        while (NK < KMAX && z < zfar) {
            float eb = dh * f / z, iz = f / z;
            float dz = z * (st0 > emin / eb ? st0 : emin / eb);
            ksample *ks = &KS[NK];
            ks->eb = eb; ks->iz = iz; ks->etm = eb + T * iz; ks->zt = z / texel;
            ks->eb8 = (int32_t)(eb * 256.0f + 0.5f);
            ks->fd = (uint16_t)((1 - smooth(znear, zfar, z)) * 256.0f);
            float across = z / f / texel, along = dz / texel * 0.6f;
            float fp = across > along ? across : along;
            int l = 0;
            while (l < CLV - 1 && fp > 1.1f) { fp *= 0.5f; l++; }
            ks->lv = (uint8_t)l; ks->sh = (uint8_t)(8 - l); ks->msk = (CN >> l) - 1;
            NK++;
            z += dz;
        }
    }
    // Atmosphäre pro Zeile (tan Elevation = n/f, Spaltenfaktor vernachlässigt) und pro Spalte (Azimut)
    {
        int nlo = clampi(K.hzI - K.y1 - 2, -NLIM, NLIM), nhi = clampi(K.hzI - K.y0 + 2, -NLIM, NLIM);
        int shmax = 0;
        if (c->hzc) for (int i = 0; i < K.w; i++) { int a = COL[i].sh < 0 ? -COL[i].sh : COL[i].sh; if (a > shmax) shmax = a; }
        nlo = clampi(nlo - shmax, -NLIM, NLIM); nhi = clampi(nhi + shmax, -NLIM, NLIM);
        for (int n = nlo; n <= nhi; n++) {
            int m = clampi((int)((n + K.frac - 0.5f) * 4.0f), -MLIM, MLIM);
            int v = VT[m];
            uint16_t *d = VRN + n * 16;
            for (int b = 0; b < 16; b++) d[b] = (uint16_t)(((v + BD[b]) >> 8) * LN);
            VBN[n] = (uint8_t)(n + K.frac - 0.5f > 0.45f * f);
        }
        for (int i = 0; i < K.w; i++)
            for (int q = 0; q < 4; q++) UCD[i * 4 + q] = (uint8_t)((COL[i].u + BD2[B4[q << 2 | (i & 3)]]) >> 8);
    }
    // Blitz
    K.flash_on = K.flash > 0.02f;
    if (K.flash_on) {
        int fl = (int)(K.flash * 90);
        K.flash_col = rgb(fl * 9 / 10, fl * 8 / 10, fl);
        for (int w = 0; w < 256; w++) K.amb_f[w] = add_sat(K.amb[w], rgb(fl * 2, fl * 2, (int)(fl * 2.3f)));
    }
    K.hard = pf[F_EDGE] >= 0.5f;
    K.sun_seen = false;
    K.flare = pf[F_FLARE];
    build_overlays();
    K.ms = dg_time_ms() - t0;
}

// --- Pixel-Kern ------------------------------------------------------------------------------------------
static uint32_t ovl_px(uint32_t out, int x, int y) {
    if (K.stars_on) {
        uint8_t s = SP[(y - K.y0) * K.w + x];
        if (s) out = add_sat(out, STC[s]);
    }
    for (int o = 0; o < 2; o++) {
        const overlay *v = &OV[o];
        if (v->on && (unsigned)(x - v->x0) < (unsigned)v->w && (unsigned)(y - v->y0) < (unsigned)v->h) {
            uint32_t p = v->px[(y - v->y0) * v->w + (x - v->x0)], a = p >> 24;
            if (a == 255) out = p & 0xFFFFFF;
            else if (a) out = add_sat(out, mix(0, p, (int)a));
        }
    }
    return out;
}

// Wolken einer Spalte wie Voxel Space, nur kopfüber: Tiefe z von nah nach fern; jede Probe (Säule mit flacher
// Basis und Höhe h) belegt auf dem Schirm [Oberkante, Basis]. Die Basislinie wandert monoton zum Horizont, der
// Streifen zwischen alter und neuer Basislinie ist Wolkenunterseite (oder Lücke). Flanken ferner, hoher Säulen
// füllen Lücken darüber (Türme hinter Löchern) – jede Zeile wird genau einmal belegt (nächste Wolke gewinnt).
// Ergebnis pro Zeile (CL): Texel, Höhe auf der Flanke w (0 = Basis .. 255 = Oberkante der Schicht), Deckung.
typedef struct { int16_t y0, y1; } hole;

static void cloud_column(clcell *CL, const skycol *c, int i, int ya, int yb) {
    clcell *C = CL - K.y0;
    float hz = c->hzf;
    float Etop = hz - ya, Ebot = hz - yb;  // Zeilenkanten
    if (!NK || Etop <= 0.5f) { for (int y = ya; y < yb; y++) C[y].a = 0; return; }
    // erste Probe, deren Basis nicht über der ersten Zeile liegt (EB fällt)
    int lo = 0, hi = NK;
    while (lo < hi) { int m = (lo + hi) >> 1; if (KS[m].eb > Etop + 1) lo = m + 1; else hi = m; }
    float yc = hz - 0.5f;
    int32_t yc8 = (int32_t)((yc + 16384.0f) * 256.0f);  // Festkomma, +16384 Zeilen gegen negatives floor
    const float qx = c->qx, qy = c->qy, hx = c->hx, hy = c->hy, tw = K.tw;
    hole H[8];
    int nh = 0, yB = ya;
    for (const ksample *s = KS + lo, *se = KS + NK; s < se; s++) {
        if (s->etm < Ebot) break;  // selbst die höchste Wolke läge unter dem sichtbaren Himmel
        int yto = ((yc8 - s->eb8) >> 8) - 16383;  // floor + 1
        if (yto > yb) yto = yb;
        const int lv = s->lv, msk = s->msk;
        const float zt = s->zt;
        int tx = (int)(qx + hx * zt) >> lv, ty = (int)(qy + hy * zt) >> lv;
        uint32_t m = CMS[lv][(ty & msk) << s->sh | (tx & msk)];
        int a = (int)(m & 255) * s->fd >> 8;
        if (a < 20) {  // keine Wolke: Streifen wird Lücke
            if (yto > yB) {
                if (nh && H[nh - 1].y1 == yB) H[nh - 1].y1 = (int16_t)yto;
                else {
                    if (nh == 8) {  // zu viele Lücken: die oberste bleibt leer
                        for (int y = H[0].y0; y < H[0].y1; y++) C[y].a = 0;
                        memmove(H, H + 1, 7 * sizeof(hole));
                        nh = 7;
                    }
                    H[nh].y0 = (int16_t)yB; H[nh].y1 = (int16_t)yto; nh++;
                }
                yB = yto;
            }
            if (yB >= yb && !nh) break;
            continue;
        }
        const clcell base = {(uint8_t)(m >> 16 & 255), (uint8_t)(255 - (m & 255)), 0, (uint8_t)a};
        for (int y = yB; y < yto; y++) C[y] = base;  // Unterseite
        int h = (int)(m >> 24);
        if (nh && h) {  // Flanke: Lücken darüber füllen, von unten nach oben
            float fh = h * tw * s->iz;
            int yfr = (int)(yc - s->eb - fh + 16384.0f) - 16383;
            float wk = 1.0f / (tw * s->iz), e0 = s->eb;  // w = Höhe über der Basis (ganze Schicht = 255)
            uint8_t af = (uint8_t)(s->fd > 255 ? 255 : s->fd);  // Flanke: langer Weg durch die Wolke -> deckend
            const int dt = m >> 8 & 255, db = m >> 16 & 255, th = 255 - (int)(m & 255);
            while (nh) {
                hole *q = &H[nh - 1];
                if (q->y1 <= yfr) break;
                int y0 = q->y0 > yfr ? q->y0 : yfr;
                float wy = (yc - y0 - e0) * wk;
                for (int y = y0; y < q->y1; y++, wy -= wk) {
                    int w = (int)wy;
                    w = w < 0 ? 0 : w > 255 ? 255 : w;
                    clcell *cc = &C[y];
                    cc->kb = (uint8_t)(db + ((dt - db) * w >> 8)); cc->th = (uint8_t)th; cc->wq = (uint8_t)(w >> 6); cc->a = af;
                }
                if (y0 > q->y0) { q->y1 = (int16_t)y0; break; }
                nh--;
            }
        }
        if (yto > yB) yB = yto;
        if (yB >= yb && !nh) break;
    }
    for (int j = 0; j < nh; j++)  // übrige Lücken und der Rest unter der letzten Basis: klarer Himmel
        for (int y = H[j].y0; y < H[j].y1; y++) C[y].a = 0;
    for (int y = yB; y < yb; y++) C[y].a = 0;
}

static inline __attribute__((always_inline)) uint32_t cloud_shade(uint32_t out, int pi, const clcell *q, int b, bool hard) {
    int a = q->a;
    if (a < 255) {
        if (hard) { if (a <= 88 + b * 5) return out; a = 256; }  // Pixelkante: harte Schwelle, nur schmal gedithert
    } else a = 256;
    int k = q->kb + (SILV[pi] * q->th >> 8) + BK[b];
    k = k < 0 ? 0 : k >> 4;
    uint32_t col = CPAL[(pi * PK + (k > PK - 1 ? PK - 1 : k)) * 4 + q->wq];
    return a >= 256 ? col : mix(out, col, a);
}

// Ein Himmelspixel: Atmosphäre (LUT, gedithert), Sonne/Mond/Sterne, Wolke der Zeile, Blitz
static inline __attribute__((always_inline)) uint32_t sky_px(const skylut *LUT, const uint8_t *ucd, const clcell *q,
                                                             int n, int b, int x, int y, int ovc, int fl) {
    int u = ucd[y & 3];
    uint32_t out = LUT[VRN[n * 16 + b] + u].s;
    if (ovc) {
        if ((ovc & 2) && (unsigned)(y - RBY[x]) < (unsigned)RBH) out = mix(out, RBC[y - RBY[x]], RBA[x]);
        if (ovc & 1) out = ovl_px(out, x, y);
    }
    if (q->a) out = cloud_shade(out, u * 2 + VBN[n], q, b, fl & 2);
    if (fl & 1) out = add_sat(out, K.flash_col);
    return out;
}

// Wolken der Spalte i in den Puffer des Kerns `slot` (Sparstufe: gerade Spalte rechnet, ungerade übernimmt)
static inline const clcell *col_clouds(int slot, const skycol *c, int i, int ya, int yb) {
    if (!(K.half && (i & 1) && CLI[slot].i == i - 1 && ya >= CLI[slot].ya && yb <= CLI[slot].yb)) {
        cloud_column(CLS[slot], c, i, ya, yb);
        CLI[slot].i = i; CLI[slot].ya = ya; CLI[slot].yb = yb;
    }
    return CLS[slot];
}

// Pixel [ya, yb) der Spalte i; mask != 0: nur Pixel, die SKY_MARK enthalten (Raycaster)
static inline __attribute__((always_inline)) void col_pixels(int i, int ya, int yb, const clcell *cl, const bool mask) {
    const skycol *c = &COL[i];
    const clcell *q = cl + (ya - K.y0);
    uint32_t *d = K.fb + ya * K.stride + K.x0 + i;
    int n = clampi(K.hzI + c->sh - ya, -NLIM + (yb - ya), NLIM);
    const skylut *LUT = K.lut[K.front];
    const uint8_t *ucd = UCD + i * 4, *bq = B4 + (i & 3);
    const int st = K.stride;
    const int ovc = OVC[i];
    const int fl = (K.flash_on ? 1 : 0) | (K.hard ? 2 : 0);  // Blitz, harte Kanten
    if ((ovc & 1) || (fl & 1)) {  // Sterne/Sonne/Mond (+ Regenbogen) oder Blitz: allgemeiner Weg
        for (int y = ya; y < yb; y++, n--, d += st, q++)
            if (!mask || *d == SKY_MARK) *d = sky_px(LUT, ucd, q, n, bq[(y & 3) << 2], i, y, ovc, fl);
        return;
    }
    int r0 = yb, r1 = yb;  // Zeilen des Regenbogens
    if (ovc & 2) { r0 = clampi(RBY[i], ya, yb); r1 = clampi(RBY[i] + RBH, ya, yb); }
    for (int y = ya; y < r0; y++, n--, d += st, q++)
        if (!mask || *d == SKY_MARK) *d = sky_px(LUT, ucd, q, n, bq[(y & 3) << 2], i, y, 0, fl);
    for (int y = r0; y < r1; y++, n--, d += st, q++)
        if (!mask || *d == SKY_MARK) *d = sky_px(LUT, ucd, q, n, bq[(y & 3) << 2], i, y, 2, fl);
    for (int y = r1; y < yb; y++, n--, d += st, q++)
        if (!mask || *d == SKY_MARK) *d = sky_px(LUT, ucd, q, n, bq[(y & 3) << 2], i, y, 0, fl);
}

static void col_impl(int i, int ya, int yb, int slot) {
    if ((unsigned)i >= (unsigned)K.w) return;
    if (ya < K.y0) ya = K.y0;
    if (yb > K.y1) yb = K.y1;
    if (ya >= yb) return;
    col_pixels(i, ya, yb, col_clouds(slot, &COL[i], i, ya, yb), false);
    if (i == K.sun_x && K.sun_y >= ya && K.sun_y < yb) {
        K.sun_seen = true;
        K.sun_val = K.fb[K.sun_y * K.stride + K.x0 + i];
    }
}

void sky_col(int i, int ya, int yb) {
    if (K.begun) col_impl(i, ya, yb, 0);
}

// Spalten [i0, i1) mit Zeilenbereichen top/bot (Index = Spalte); slot 0/1 = Kern (eigener Wolkenpuffer)
void sky_cols(int i0, int i1, const int16_t *top, const int16_t *bot, int slot) {
    if (!K.begun) return;
    slot &= 1;
    CLI[slot].i = -9;
    for (int i = i0; i < i1; i++) col_impl(i, top[i], bot[i], slot);
}

// Raycaster: Der Renderer schreibt SKY_MARK in die Himmelspixel (billiger als eine Maske); sky_fill_marked sucht
// sie danach spaltenweise, marschiert die Wolken über den markierten Bereich und füllt nur markierte Pixel.
static void fill_marked_cols(int i0, int i1, int ylim, const int16_t *lim, int slot) {
    CLI[slot].i = -9;
    for (int i = i0; i < i1; i++) {
        uint32_t *col = K.fb + K.x0 + i;
        int yb = lim && lim[i] < ylim ? lim[i] : ylim, ya = K.y0;
        while (ya < yb && col[ya * K.stride] != SKY_MARK) ya++;
        while (yb > ya && col[(yb - 1) * K.stride] != SKY_MARK) yb--;
        if (ya >= yb) continue;
        col_pixels(i, ya, yb, col_clouds(slot, &COL[i], i, ya, yb), true);
        if (i == K.sun_x && K.sun_y >= ya && K.sun_y < yb) { K.sun_seen = true; K.sun_val = col[K.sun_y * K.stride]; }
    }
}

typedef struct { int i0, i1, ylim, slot; const int16_t *lim; } fill_job_arg;
static void fill_job(void *arg) {
    const fill_job_arg *a = arg;
    fill_marked_cols(a->i0, a->i1, a->ylim, a->lim, a->slot);
}

void sky_fill_marked(int ylim, const int16_t *lim) {
    if (!K.begun) return;
    if (ylim > K.y1) ylim = K.y1;
    fill_job_arg a = {0, K.w / 2, ylim, 0, lim}, b = {K.w / 2, K.w, ylim, 1, lim};
    dg_par_run(fill_job, &b, &a);
}

// --- Linsenreflex ------------------------------------------------------------------------------------------
static void flare_disc(int cx, int cy, int r, uint32_t c, int a, int ring) {  // ring: Breite des hellen Randes (0 = Scheibe)
    for (int y = cy - r; y <= cy + r; y++) {
        if (y < K.y0 || y >= K.y1) continue;
        for (int x = cx - r; x <= cx + r; x++) {
            if ((unsigned)x >= (unsigned)K.w) continue;
            int dx = x - cx, dy = y - cy, d2 = dx * dx + dy * dy;
            if (d2 > r * r) continue;
            int aa = a;
            if (ring) aa = d2 >= (r - ring) * (r - ring) ? a : a / 3;
            uint32_t *p = &K.fb[y * K.stride + K.x0 + x];
            *p = add_sat(*p, mix(0, c, aa));
        }
    }
}

void sky_gpu_clouds(bool on) { GC.on = on; }

bool sky_gpu_cloud_info(sky_gpu_cl *o) {
    if (!K.begun || !K.clouds) return false;
    o->cm = CMS[0];
    o->qx = GC.qx; o->qy = GC.qy; o->texel = GC.texel; o->base = GC.base; o->thick = GC.thick;
    o->znear = GC.znear; o->zfar = GC.zfar; o->camz = GC.camz;
    o->amb = K.flash_on ? K.amb_f : K.amb;
    o->ls = GC.ls;
    o->bands = K.pal_bands;
    o->hard = K.hard;
    o->flash = K.flash_on ? K.flash_col : 0;
    return true;
}

void sky_end(void) {
    if (!K.begun) return;
    K.begun = false;
    if (K.flare <= 0.01f || !K.sun_seen || !OV[0].on) return;
    uint32_t now = K.fb[K.sun_y * K.stride + K.x0 + K.sun_x];
    if (now != K.sun_val) return;  // von Modell/Sprite verdeckt
    // Sonne von Wolken verdeckt? Helligkeit des Sonnenpixels gegen den Kern der Sonne
    int lum = (int)((now >> 16 & 255) + (now >> 8 & 255) + (now & 255));
    float k = K.flare * K.sunvis * sat((lum - 560) / 150.0f);
    if (k <= 0.02f) return;
    float cx = K.cam.cx, cy = (K.y0 + K.y1) * 0.5f;
    float vx = cx - K.sun_x, vy = cy - K.sun_y;
    static const float T[5] = {0.42f, 0.7f, 1.25f, 1.55f, 1.95f};
    static const int RR[5] = {2, 5, 3, 8, 2};
    static const uint32_t FC[5] = {0xffd0e8, 0xc8f0ff, 0xfff0c0, 0xe8d0ff, 0xc0ffe0};
    const int kp = ovl_k();   // Radien in Lua-Pixeln
    for (int i = 0; i < 5; i++)
        flare_disc((int)(K.sun_x + vx * T[i]), (int)(K.sun_y + vy * T[i]), RR[i] * kp, FC[i], (int)(k * (i == 3 ? 26 : 42)), i == 3 || i == 1 ? kp : 0);
}

// --- Abfragen ------------------------------------------------------------------------------------------------
const uint32_t *sky_fog_cols(void) { return FOGC; }

uint32_t sky_fog_avg(void) {
    if (!K.w) return 0;
    uint32_t r = 0, g = 0, b = 0;
    for (int i = 0; i < K.w; i++) { r += FOGC[i] >> 16 & 255; g += FOGC[i] >> 8 & 255; b += FOGC[i] & 255; }
    return rgb((int)(r / K.w), (int)(g / K.w), (int)(b / K.w));
}

uint32_t sky_fog_dir(float az) {
    sky_init();
    if (K.full_rebuild && K.lut_row < 0) {  // noch kein Bild mit Himmel: LUT jetzt bauen (Wolken folgen in sky_begin)
        K.lut_dirty = true;
        lut_step(true);
    }
    float g = fabsf(wrapf(az - K.sun_az));
    int u = clampi((int)(sqrtf(g / PI) * LN), 0, LN - 1);
    return K.lut[K.front][u].s;
}

void sky_light(float *lx, float *ly, float *lz, int *ambient, uint32_t *tint) {
    float el = K.key_el < 8 * DEG ? 8 * DEG : K.key_el;
    *lx = cosf(K.key_az) * cosf(el); *ly = sinf(K.key_az) * cosf(el); *lz = sinf(el);
    *ambient = K.ambient ? K.ambient : 130;
    *tint = K.land ? K.land : 0xFFFFFF;
    if (K.flash > 0.02f) {
        int f = (int)(K.flash * 110);
        *tint = add_sat(*tint, rgb(f, f, f + f / 4));
        *ambient = clampi(*ambient + f, 0, 256);
    }
}

bool sky_shadow_setup(float strength, bool tint, sky_shadow_info *s) {
    uint32_t land = tint ? (K.land ? K.land : 0xFFFFFF) : 0xFFFFFF;
    if (tint && K.flash > 0.02f) { int f = (int)(K.flash * 110); land = add_sat(land, rgb(f, f, f + f / 4)); }
    if (strength <= 0.001f || !K.clouds) {
        if (!tint || land == 0xFFFFFF) return false;
        strength = 0;
    }
    float texel = K.cam.texel > 1e-4f ? K.cam.texel : 1;
    s->alpha = SHA;
    s->k = 1.0f / (2 * texel);
    double qx = K.cam.x / texel - K.off_x, qy = K.cam.y / texel - K.off_y;
    s->ox = (float)((qx - 256.0 * floor(qx / 256.0)) * 0.5 + 128.0 * 64);
    s->oy = (float)((qy - 256.0 * floor(qy / 256.0)) * 0.5 + 128.0 * 64);
    float el = K.key_el < 12 * DEG ? 12 * DEG : K.key_el;
    float cot = cosf(el) / sinf(el);
    s->sx = cosf(K.key_az) * cot * s->k;
    s->sy = sinf(K.key_az) * cot * s->k;
    s->zref = K.cam.cloud_h;
    float sh[3] = {(K.shade >> 16 & 255) / 255.0f, (K.shade >> 8 & 255) / 255.0f, (K.shade & 255) / 255.0f};
    float lt[3] = {((land >> 16 & 255) + 1) / 256.0f, ((land >> 8 & 255) + 1) / 256.0f, ((land & 255) + 1) / 256.0f};
    for (int a = 0; a < 16; a++) {
        float k = strength * a / 15.0f;
        for (int ch = 0; ch < 3; ch++) s->mul[a][ch] = (uint16_t)clampi((int)(256 * lt[ch] * (1 - k + k * sh[ch])), 0, 512);
        float d = k * 0.62f;  // Abdunklung; die Schattenfarbe kommt als Zusatz in den frei gewordenen Bereich
        s->sk[a] = (uint16_t)clampi((int)(256 * (1 - d)), 0, 256);
        s->sadd[a] = rgb((int)(sh[0] * d * 90), (int)(sh[1] * d * 90), (int)(sh[2] * d * 90));
    }
    if (tint) sky_ray_light(&s->lk, &s->la);
    else { s->lk = 256; s->la = 0; }
    return true;
}

int sky_shadow_at(float x, float y, float z) {
    sky_shadow_info s;
    if (!K.init || !sky_shadow_setup(1, false, &s)) return 256;
    float dz = s.zref - z;
    int tx = (int)((x - K.cam.x) * s.k + s.ox + dz * s.sx) & 127, ty = (int)((y - K.cam.y) * s.k + s.oy + dz * s.sy) & 127;
    return 256 - SHA[ty << 7 | tx];
}

void sky_ray_light(int *lk, uint32_t *la) {  // (auch Gelände in vox, siehe sky_shadow_info)
    float lx, ly, lz;
    int amb;
    uint32_t t;
    sky_light(&lx, &ly, &lz, &amb, &t);
    int c[3] = {(int)(t >> 16 & 255) + 1, (int)(t >> 8 & 255) + 1, (int)(t & 255) + 1};
    int m = c[0] < c[1] ? c[0] : c[1];
    if (c[2] < m) m = c[2];
    *lk = m;
    *la = (uint32_t)((c[0] - m) * 150 >> 8) << 16 | (uint32_t)((c[1] - m) * 150 >> 8) << 8 | (uint32_t)((c[2] - m) * 150 >> 8);
}

double sky_ms(void) { return K.ms; }

// --- Lua-API ---------------------------------------------------------------------------------------------------
static void lua_sync(lua_State *L) {
    lua_getglobal(L, "dg");
    uint64_t t = 0;
    if (lua_istable(L, -1)) {
        lua_getfield(L, -1, "tick");
        t = (uint64_t)lua_tointeger(L, -1);
        lua_pop(L, 1);
    }
    lua_pop(L, 1);
    sky_sync(t);
}

static const pal *find_pal(const char *name, int *idx) {
    for (int i = 0; i < NPRESET; i++)
        if (!strcmp(name, PRESETS[i].name)) { if (idx) *idx = i; return &PRE[i]; }
    for (int i = 0; i < n_custom; i++)
        if (!strcmp(name, CUSTOM[i].name)) { if (idx) *idx = -1; return &CUSTOM[i].p; }
    return NULL;
}

static void start_fade(float secs) {
    if (secs > 0.01f) {
        K.from = K.cur;
        K.fading = true;
        K.fade_t = 0;
        K.fade_len = secs;
    } else {
        K.fading = false;
        K.full_rebuild = true;
    }
}

// sky.preset(name [, sekunden]) -> true/false
static int l_preset(lua_State *L) {
    lua_sync(L);
    const char *name = luaL_checkstring(L, 1);
    float secs = (float)luaL_optnumber(L, 2, 0);
    int idx = -1;
    const pal *p = find_pal(name, &idx);
    if (!p) { lua_pushboolean(L, 0); return 1; }
    start_fade(secs);
    K.target = *p;
    K.time = -1;
    K.preset = idx;
    snprintf(K.pname, sizeof K.pname, "%s", name);
    eval_palette();
    lua_pushboolean(L, 1);
    return 1;
}

static bool opt_f(lua_State *L, int t, const char *k, float *v) {
    lua_getfield(L, t, k);
    bool ok = lua_isnumber(L, -1);
    if (ok) *v = (float)lua_tonumber(L, -1);
    lua_pop(L, 1);
    return ok;
}

// sky.set{time=, timespeed=, cover=, thick=, ..., wind={x,y}, sun={az=, el=}, moon={phase=}, ...}
// Zahlenfelder der Palette (FNAMES) übersteuern die Palette; false setzt sie zurück.
static int l_set(lua_State *L) {
    lua_sync(L);
    luaL_checktype(L, 1, LUA_TTABLE);
    float v;
    float fade = 0;
    opt_f(L, 1, "fade", &fade);
    lua_getfield(L, 1, "time");
    if (lua_isnumber(L, -1)) {
        float t = (float)lua_tonumber(L, -1);
        if (K.time < 0 || fade > 0) start_fade(fade > 0 ? fade : 0);
        K.time = t < 0 ? -1 : t - 24.0f * floorf(t / 24.0f);
    } else if (lua_isboolean(L, -1) && !lua_toboolean(L, -1)) {
        K.time = -1;
    }
    lua_pop(L, 1);
    if (opt_f(L, 1, "timespeed", &v)) K.timespeed = v;
    if (opt_f(L, 1, "azbase", &v)) K.azbase = v;
    if (opt_f(L, 1, "weather", &v)) K.weather = sat(v);
    if (opt_f(L, 1, "storm", &v)) K.storm = sat(v);
    if (opt_f(L, 1, "evolve", &v)) K.evolve = v;
    if (opt_f(L, 1, "quality", &v)) K.quality = clampi((int)v, 0, 2);
    lua_getfield(L, 1, "lightning");
    if (lua_isnumber(L, -1)) K.lightning = (float)lua_tonumber(L, -1);
    else if (lua_isboolean(L, -1)) K.lightning = lua_toboolean(L, -1) ? 0.4f : 0;
    lua_pop(L, 1);
    for (int i = 0; i < NF; i++) {
        if (i == F_STORM) continue;
        lua_getfield(L, 1, FNAMES[i]);
        if (lua_isnumber(L, -1)) K.ov[i] = (float)lua_tonumber(L, -1);
        else if (lua_isboolean(L, -1) && !lua_toboolean(L, -1)) K.ov[i] = NAN;
        lua_pop(L, 1);
    }
    lua_getfield(L, 1, "wind");
    if (lua_istable(L, -1)) {
        lua_rawgeti(L, -1, 1); K.wind_x = (float)lua_tonumber(L, -1); lua_pop(L, 1);
        lua_rawgeti(L, -1, 2); K.wind_y = (float)lua_tonumber(L, -1); lua_pop(L, 1);
    }
    lua_pop(L, 1);
    lua_getfield(L, 1, "sun");
    if (lua_istable(L, -1)) {
        int t = lua_gettop(L);
        if (opt_f(L, t, "el", &v)) K.ov[F_EL] = v / DEG;
        if (opt_f(L, t, "az", &v)) K.ov[F_AZ] = (v - K.azbase) / DEG;
    } else if (lua_isboolean(L, -1) && !lua_toboolean(L, -1)) {
        K.ov[F_EL] = K.ov[F_AZ] = NAN;
    }
    lua_pop(L, 1);
    lua_getfield(L, 1, "moon");
    if (lua_istable(L, -1)) {
        int t = lua_gettop(L);
        if (opt_f(L, t, "phase", &v)) K.moon_phase = v;
        if (opt_f(L, t, "vis", &v)) K.ov[F_MOON] = v;
    }
    lua_pop(L, 1);
    lua_getfield(L, 1, "sunimg");
    if (lua_type(L, -1) == LUA_TSTRING) K.sunimg = dg_lua_image(L, lua_tostring(L, -1));
    else if (lua_isboolean(L, -1)) K.sunimg = NULL;
    lua_pop(L, 1);
    lua_getfield(L, 1, "moonimg");
    if (lua_type(L, -1) == LUA_TSTRING) K.moonimg = dg_lua_image(L, lua_tostring(L, -1));
    else if (lua_isboolean(L, -1)) K.moonimg = NULL;
    lua_pop(L, 1);
    bool now = false;
    lua_getfield(L, 1, "now");
    now = lua_toboolean(L, -1);
    lua_pop(L, 1);
    eval_palette();
    if (now) K.full_rebuild = true;
    return 0;
}

// sky.palette(name, {zenith=, horizon=, ..., cover=, base="noon"}) – eigenes Preset
static int l_palette(lua_State *L) {
    sky_init();
    const char *name = luaL_checkstring(L, 1);
    luaL_checktype(L, 2, LUA_TTABLE);
    pal p = PRE[P_NOON];
    lua_getfield(L, 2, "base");
    if (lua_type(L, -1) == LUA_TSTRING) { const pal *b = find_pal(lua_tostring(L, -1), NULL); if (b) p = *b; }
    lua_pop(L, 1);
    for (int i = 0; i < NC; i++) {
        lua_getfield(L, 2, CNAMES[i]);
        if (!lua_isnoneornil(L, -1)) rgb2lab(dg_lua_color(L, lua_gettop(L)), p.c[i]);
        lua_pop(L, 1);
    }
    for (int i = 0; i < NF; i++) opt_f(L, 2, FNAMES[i], &p.f[i]);
    int slot = -1;
    for (int i = 0; i < n_custom; i++) if (!strcmp(CUSTOM[i].name, name)) slot = i;
    for (int i = 0; i < NPRESET; i++) if (!strcmp(PRESETS[i].name, name)) return luaL_error(L, "sky.palette: '%s' ist ein festes Preset", name);
    if (slot < 0) {
        if (n_custom >= MAX_CUSTOM) return luaL_error(L, "sky.palette: zu viele Paletten (max. %d)", MAX_CUSTOM);
        slot = n_custom++;
    }
    snprintf(CUSTOM[slot].name, sizeof CUSTOM[slot].name, "%s", name);
    CUSTOM[slot].p = p;
    return 0;
}

// sky.get() -> {preset=, time=, sun={x,y,z}, sunaz=, sunel=, suncol=, fog=, ambient=, light=, cover=, flash=, bolt=}
static int l_get(lua_State *L) {
    lua_sync(L);
    lua_newtable(L);
    lua_pushstring(L, K.time >= 0 ? "time" : K.pname); lua_setfield(L, -2, "preset");
    lua_pushnumber(L, K.time); lua_setfield(L, -2, "time");
    float lx, ly, lz;
    int amb;
    uint32_t tint;
    sky_light(&lx, &ly, &lz, &amb, &tint);
    lua_createtable(L, 3, 0);
    lua_pushnumber(L, lx); lua_rawseti(L, -2, 1);
    lua_pushnumber(L, ly); lua_rawseti(L, -2, 2);
    lua_pushnumber(L, lz); lua_rawseti(L, -2, 3);
    lua_setfield(L, -2, "sun");
    lua_pushnumber(L, K.sun_az); lua_setfield(L, -2, "sunaz");
    lua_pushnumber(L, K.sun_el); lua_setfield(L, -2, "sunel");
    lua_pushinteger(L, lab2rgb(K.cur.c[C_SUN])); lua_setfield(L, -2, "suncol");
    lua_pushinteger(L, K.w ? sky_fog_avg() : sky_fog_dir(K.sun_az + PI * 0.5f)); lua_setfield(L, -2, "fog");
    lua_pushinteger(L, lab2rgb(K.cur.c[C_HOR])); lua_setfield(L, -2, "horizon");
    lua_pushinteger(L, lab2rgb(K.cur.c[C_ZEN])); lua_setfield(L, -2, "zenith");
    lua_pushinteger(L, amb); lua_setfield(L, -2, "ambient");
    lua_pushinteger(L, tint); lua_setfield(L, -2, "light");
    lua_pushnumber(L, K.cur.f[F_COVER]); lua_setfield(L, -2, "cover");
    lua_pushnumber(L, K.flash); lua_setfield(L, -2, "flash");
    lua_pushboolean(L, K.bolt); lua_setfield(L, -2, "bolt");
    lua_pushnumber(L, K.ms); lua_setfield(L, -2, "ms");
    return 1;
}

// sky.flash(stärke 0..1)
static int l_flash(lua_State *L) {
    lua_sync(L);
    float s = (float)luaL_optnumber(L, 1, 1);
    if (s > K.flash) K.flash = sat(s);
    return 0;
}

// sky.shadow(x, y, z) -> 0..1 Durchlass (1 = volle Sonne), Welt des letzten Renderers
static int l_shadow(lua_State *L) {
    lua_pushnumber(L, sky_shadow_at((float)luaL_checknumber(L, 1), (float)luaL_checknumber(L, 2), (float)luaL_optnumber(L, 3, 0)) / 256.0);
    return 1;
}

// sky.fog([az]) -> Horizontfarbe (ohne az: Mittel des letzten Bildes)
static int l_fog(lua_State *L) {
    lua_sync(L);
    lua_pushinteger(L, lua_isnoneornil(L, 1) ? (K.w ? sky_fog_avg() : sky_fog_dir(K.sun_az + PI * 0.5f)) : sky_fog_dir((float)luaL_checknumber(L, 1)));
    return 1;
}

static float tnum(lua_State *L, const char *k, float def) {
    lua_getfield(L, 1, k);
    float v = lua_isnumber(L, -1) ? (float)lua_tonumber(L, -1) : def;
    lua_pop(L, 1);
    return v == v && v > -1e7f && v < 1e7f ? v : def;
}

// sky.draw{x0=0, y0=0, w=320, h=240, yaw=0, pitch=0 | horizon=zeile, fov=1.25 | focal=, roll=0,
//          x=0, y=0, z=0, cloudh=230, cloudtexel=8, clouds=true} -> Horizontfarbe in Blickrichtung
// Bildschirmwerte (x0, y0, w, h, pitch, horizon, focal) in Lua-Pixeln (HD ×dg_k).
static int l_draw(lua_State *L) {
    lua_sync(L);
    if (!lua_istable(L, 1)) { lua_settop(L, 0); lua_newtable(L); }
    int x0, y0, w, h;
    if (dg_k == 1) {
        x0 = clampi((int)tnum(L, "x0", 0), 0, DG_W); y0 = clampi((int)tnum(L, "y0", 0), 0, DG_H);
        w = clampi((int)tnum(L, "w", (float)(DG_W - x0)), 0, DG_W - x0); h = clampi((int)tnum(L, "h", (float)(DG_H - y0)), 0, DG_H - y0);
    } else {  // HD: über die Endpunkte umgerechnet
        const float a = tnum(L, "x0", 0), b = tnum(L, "y0", 0), ww = tnum(L, "w", NAN), hh = tnum(L, "h", NAN);
        x0 = clampi((int)floorf(a * dg_k), 0, DG_W); y0 = clampi((int)floorf(b * dg_k), 0, DG_H);
        w = ww == ww ? clampi((int)floorf((a + ww) * dg_k) - x0, 0, DG_W - x0) : DG_W - x0;
        h = hh == hh ? clampi((int)floorf((b + hh) * dg_k) - y0, 0, DG_H - y0) : DG_H - y0;
    }
    if (w <= 0 || h <= 0) { lua_pushinteger(L, 0); return 1; }
    float fov = tnum(L, "fov", 1.25f);
    if (fov < 0.2f) fov = 0.2f;
    if (fov > 3.0f) fov = 3.0f;
    float focal = tnum(L, "focal", NAN), hz = tnum(L, "horizon", NAN);
    focal = focal == focal ? focal * dg_k : w * 0.5f / tanf(fov * 0.5f);
    hz = hz == hz ? hz * dg_k : y0 + h * 0.5f + tnum(L, "pitch", 0) * dg_k;
    float roll = tnum(L, "roll", 0);
    static float hzc[DG_W];
    for (int i = 0; i < w; i++) hzc[i] = hz + (i + 0.5f - w * 0.5f) * roll;
    lua_getfield(L, 1, "clouds");
    bool clouds = lua_isnil(L, -1) || lua_toboolean(L, -1);
    lua_pop(L, 1);
    sky_cam c = {dg_fb, DG_W, x0, w, y0, y0 + h, w * 0.5f, focal, hz, roll != 0 ? hzc : NULL,
                 tnum(L, "x", 0), tnum(L, "y", 0), tnum(L, "z", 0), tnum(L, "yaw", tnum(L, "ang", 0)),
                 tnum(L, "cloudh", 230), tnum(L, "cloudtexel", 8), clouds};
    sky_begin(&c);
    for (int i = 0; i < w; i++) sky_col(i, y0, y0 + h);
    sky_end();
    lua_pushinteger(L, FOGC[w / 2]);
    return 1;
}

static const luaL_Reg api[] = {
    {"preset", l_preset}, {"set", l_set}, {"palette", l_palette}, {"get", l_get}, {"flash", l_flash},
    {"shadow", l_shadow}, {"fog", l_fog}, {"draw", l_draw}, {NULL, NULL},
};

void sky_lua_open(lua_State *L) {
    luaL_newlib(L, api);
    lua_pushstring(L, "@sky");  // für vox.render{sky = sky.SKY} usw.
    lua_setfield(L, -2, "SKY");
    lua_setglobal(L, "sky");
}

static void defaults(void) {
    bool init = K.init;
    memset(&K, 0, sizeof K);
    K.init = init;
    for (int i = 0; i < NF; i++) K.ov[i] = NAN;
    K.preset = P_NOON;
    snprintf(K.pname, sizeof K.pname, "noon");
    K.time = -1;
    K.azbase = 3.9f;
    K.wind_x = 0.55f; K.wind_y = 0.18f;
    K.evolve = 0.35f;
    K.lightning = -1;
    K.quality = 0;
    K.moon_phase = 0.28f;
    K.rng = 0x1234567u;
    K.lut_row = -1;
    K.full_rebuild = true;
    K.work_tick = 0;
    if (K.init) { K.target = PRE[P_NOON]; K.cur = K.target; }
    for (int i = 0; i < n_spl; i++) SP[SPL[i]] = 0;
    n_spl = 0;
    n_custom = 0;
    vt_focal = 0;
}

void sky_reset(void) { defaults(); }
