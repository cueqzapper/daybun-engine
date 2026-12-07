// dgcore – Voxel Space mit Decke, Tiefenpuffer, Polygon-Modellen und Billboards (siehe dg_vox.h).
//
// Ablauf pro Bild:
//   1. Gelände: Entfernung z läuft von vorn nach hinten (Schritt wächst mit z). Pro z liegt eine Linie
//      quer zur Blickrichtung auf der Karte; jede Bildspalte tastet ihren Punkt darauf ab.
//      Boden: Höhe -> Bildzeile; liegt sie über ybot[Spalte], wird das Stück bis ybot gefüllt.
//      Decke: dasselbe von oben (ytop). Treffen sich ytop und ybot, ist die Spalte fertig.
//      Jeder geschriebene Pixel bekommt seine Tiefe in den Z-Puffer.
//   2. Rest jeder Spalte: Himmel (Panorama, Verlauf oder dynamischer Himmel aus dg_sky.c).
//   3. Modelle: flach schattierte Dreiecke mit Z-Test (affine Tiefe, wie auf der PS1).
//   4. Sprites von hinten nach vorn mit Z-Test.
//   5. Nur beim Rollen: der ungerollte Zwischenpuffer wird gedreht in den Framebuffer kopiert.
// Karten liegen gepackt vor: Höhe im oberen Byte, Farbe in den unteren 24 Bit -> ein Speicherzugriff pro Abtastung.
//
// Rollen: Die Welt wird ungerollt in RB (bis 416×416) gerendert – so groß, dass das gedrehte Bildrechteck
// hineinpasst. Pro Spalte wird nur der Zeilenbereich gerechnet, den das gedrehte Rechteck wirklich abdeckt
// (ytop/ybot vorbelegt), darum kostet das Rollen vor allem die paar zusätzlichen Spalten und das Kopieren.
#include "dg_vox.h"
#include "dg_skypano.h"
#include "dg_sky.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>

#define VOX_MIPS 4
#define ZQ 32.0f          // Tiefenpuffer: 1/32 Welteinheit pro Stufe
#define NEAR 0.4f
#define LOD_ALONG 0.15f   // Anteil der Schrittweite am Fußabdruck (längs)
#define LOD_MAX 1.4f      // Texel pro Bildspalte, ab dem die nächste Mip-Stufe genommen wird

static struct {
    int w, h, wb, hb, levels;
    float hscale;
    float fmax, cmin;     // höchster Boden, tiefste geschlossene Decke (Byte-Einheiten), fürs frühe Ende
    uint32_t *fl[VOX_MIPS], *ce[VOX_MIPS];
    // pro Stufe: höchster Boden / tiefste Decke unter den 4 Texeln einer bilinearen Abtastung ab (x, y).
    // Ein Byte genügt, um zu wissen, dass eine Abtastung sicher verdeckt ist (Maximum-Mipmaps-Idee,
    // Tevs/Ihrke/Seidel 2008) – dann entfällt die teure bilineare Abtastung.
    uint8_t *fx[VOX_MIPS], *cn[VOX_MIPS];
    // senkrechte Wände (vox_walls): Distanzfeld in Texeln (> 0 offen, < 0 Fels) und Felsfarben der Wand
    float *sdf;
    uint32_t *wfl, *wce;
    // Wandrelief (Röhre): zwei Tiefenkarten für die Wände, triplanar – [0] für Wände mit Normale
    // entlang x (adressiert über y und Höhe), [1] entlang y (über x und Höhe); je 256 Höhenstufen.
    // Ein Byte pro Punkt (0..255 = −wamp..0 Texel, nur in den Fels hinein), Höhe läuft am schnellsten
    // ([u·256 + Höhe]): benachbarte Bildzeilen einer Spalte lesen benachbarte Bytes – cachefreundlich,
    // 64 KB pro Karte. Dazu Licht/Höhlung je Kartenpunkt (128 = 1), gleich angeordnet.
    uint8_t *wd[2];
    uint8_t *ws[2];
    float wamp;           // größte Auswölbung (Texel); 0 = glatte Wände
    float wsu, wsv;       // größte Reliefsteigung waagrecht (Texel/Texel) und senkrecht (Texel/Höhenstufe)
    // Querschnittsprofil (vox_profile), gepackt in 4 Byte pro Texel (der Wandabstand d steht in sdf):
    // 1/waagrechter Radius (4.12 Festkomma), senkrechter Radius (Höhenstufen · 2) und λ (Anteil des Radius an der
    // halben Ganghöhe: 1 = Röhre ohne senkrechtes Wandstück, · 255). Dazu die Wandfarbe am Ende des Bogens
    // (Boden- und Deckenseite). Klein, weil jeder Schritt nahe einer Wand darauf zugreift (Cache, Miyoo).
    uint32_t *prf;
    uint32_t *pef, *pec;
    // Je bilineare Zelle ab Texel (x, y) vier Byte: Verdeckungsschranke (höchster Boden und tiefste Decke samt
    // Rundung – die Maximum-Mipmaps-Idee auf das Profil übertragen; verdeckte Profilpunkte kosten so einen
    // Lesezugriff) und die Wandnormale (x, y als int8) fürs Wandlicht
    uint8_t *pbd;
    float rmax;           // größter waagrechter Radius: weiter weg von jeder Wand gibt es kein Profil
    // Wasser (vox_water, Abschnitt „Wasser“ am Dateiende): eigene Oberfläche je Texel. Gezeichnet wird max(Bett, Wasser):
    // fl[0] hält die Mischung (Höhe = Oberfläche, Farbe = Bett nach Tiefe gefärbt), bed das Bett ohne Wasser.
    uint32_t *bed;        // NULL = kein Wasser
    uint8_t *wlv;         // Wasseroberfläche je Texel (Byte, 0 = keins)
    int8_t *wfw;          // Fließrichtung x, y je Texel (−127..127)
    int8_t *wsd[VOX_MIPS];  // vorzeichenbehaftete Tiefe je Stufe (Wasser − Bett in Bytes, an Land ≤ 0): die Wasserlinie
    uint8_t *wnb[VOX_MIPS];   // je 8×8-Block der Stufe: 1 = Wasser(linie) in der Nähe (sonst überall WATER_FAR)
    int wnbw[VOX_MIPS];       // Blöcke je Zeile
    uint32_t *winf;       // je Texel: Schaum/2 | Schaum nah << 7 | Fluss x << 8 | Fluss y << 16 | Oberfläche << 24 (Durchgang)
    // Wandtextur (Abschnitt „Wandtexturen“): Material je Texel (0 = automatisch), aufgelöstes Material und Wandinfo
    // (Material der nächsten Wand | Wandachse << 8 | Oberkante << 16 | Fuß << 24), alles Stufe 0
    uint8_t *mat, *rmat;
    uint8_t *ws0, *wstr;  // Stärke der Kachel je Texel (Material · Sicherheit) roh und weich (bilinear abgetastet: keine Kante je Spalte)
    uint32_t *wi;
    // Oberflächen (Abschnitt „Oberflächen“): Material je Texel für Boden und Decke, Bit 7 = in der Nachbarschaft liegt ein
    // anderes Material (dann wählt die Spanne Pixel für Pixel)
    uint8_t *smat, *smatc;
    // Decals (vox_decal_add): je Texel Nummer des obersten Decals + 1 (0 = keins), je 8×8-Block 1 = Decal in der Nähe
    uint8_t *dec, *dblk;
    uint32_t *wcol;       // Farbe der Stufe 0, an Klippen entlang der Höhenlinie kräftiger geglättet (Grund der Kachel)
    uint32_t *wcm[VOX_MIPS];   // deren Mip-Stufen (Index ≥ 1; Höhenbyte wie fl[l])
} M;

// GPU-Pfad (dg_vox_gpu.h): was sich seit dem letzten Hochladen geändert hat
enum { VG_MAP = 1, VG_MAT = 2, VG_DEC = 4, VG_TILES = 8, VG_WATER = 16, VG_ALL = 31 };
static unsigned vg_dirty = VG_ALL;

#ifdef DG_EDITOR_VIEW
// Preserve unflattened cave layers; rebuild geometry in-place once per frame.
static struct {
    uint32_t *floor, *ceil;
    float gap, depth, round, shape, cap;
    const dg_image *roundmap;
    bool dirty, rebuilding, profile;
} EDIT;
static void editor_cave_flush(void);
#endif

typedef g3d_mesh mesh;   // Modelle liegen im gemeinsamen Register (dg_g3d.c), vox.mesh schreibt dorthin
static vox_inst INST[VOX_MAX_INST];
static int n_inst;
static vox_sprite SPR[VOX_MAX_SPR];
static int n_spr;

#define RMAX SKY_MAXW     // Zwischenpuffer beim Rollen (Seiten ≤ sqrt(320² + 240²) + Rand)
static uint16_t ZB[RMAX * RMAX];
static int VH = 1;      // Maßstab des laufenden Durchgangs (1 voll, 2 halb)
static int VHMAX = 1;   // Profil [render] voxscale: 2 = Hybrid (oben voll, unten dynamisch halb)
static uint32_t RB[RMAX * RMAX];
static uint32_t *FB = dg_fb_main;  // Ziel des Rasterns: dg_fb oder RB (beim Rendern gesetzt)
static int FW = DG_W;         // dessen Breite (Zeilenlänge)

// Kamera des letzten Bildes
static struct {
    float x, y, z, ca, sa, th, focal, hz, roll, dist, fogstart, fogk;
    float cx;               // optische Achse (Spalte im Ziel)
    float sunx, suny, sunz;
    float isl;            // 1 / waagrechte Länge der Sonnenrichtung (0: Sonne senkrecht)
    float rx, ry;         // Kameraort ohne Umbruch (für nowrap)
    int ambient, rim, outline, sat, lamp, grade, spec, ao, wgrain;
    int quality;          // Qualitätsstufe dieses Bildes (vox_set_quality)
    float stepk;          // Faktor auf die Tiefenschritte (gröber bei niedriger Stufe)
    float odo;            // Odometer: Weg entlang der Blickrichtung (Tiefenscheiben an der Welt verankern)
    float lamprange;
    uint32_t lampcol;
    uint32_t ink;
    int hs[3], hg[3];     // Umgebungslicht oben (Himmel) / unten (Boden), je Kanal 0..256
    uint32_t fog, tint;     // tint: Tageslicht für Gelände/Modelle (0xFFFFFF = aus)
    const uint32_t *fogc;   // Nebelfarbe pro Spalte (NULL = fog)
    int y0, y1;
    bool valid, nowrap;
#ifdef DG_EDITOR_VIEW
    bool clip;            // Gelände außerhalb der Karte nicht wiederholen (vox_view.clip)
#endif
    // echte Drehung: Bildschirm = R·(Puffer − Pufferzentrum) + Bildzentrum
    bool rot;
    float rc, rs, bcx, bcy, scx, scy;
} C;

// Nebelfarbe an einer Spalte des Ziels
static inline uint32_t fog_at(float x) {
    if (!C.fogc) return C.fog;
    int i = (int)x;
    return C.fogc[i < 0 ? 0 : i >= FW ? FW - 1 : i];
}

static inline int clampi(int v, int lo, int hi) { return v < lo ? lo : v > hi ? hi : v; }

// out = c·(256-f)/256 + fog·f/256
static inline uint32_t fogmix(uint32_t c, int f, uint32_t fog) {
    uint32_t k = (uint32_t)(256 - f), g = (uint32_t)f;
    return ((((c & 0xFF00FFu) * k + (fog & 0xFF00FFu) * g) >> 8) & 0xFF00FFu) |
           ((((c & 0x00FF00u) * k + (fog & 0x00FF00u) * g) >> 8) & 0x00FF00u);
}

static inline uint32_t scale_rgb(uint32_t c, int k) {  // k in 1/256, bis 512 (heller)
    int r = (int)(c >> 16 & 255) * k >> 8, g = (int)(c >> 8 & 255) * k >> 8, b = (int)(c & 255) * k >> 8;
    return (uint32_t)(r > 255 ? 255 : r) << 16 | (uint32_t)(g > 255 ? 255 : g) << 8 | (uint32_t)(b > 255 ? 255 : b);
}

static inline uint32_t mul_rgb(uint32_t c, uint32_t m) {  // kanalweise c·m/256 (m = 0x00RRGGBB, 255 ≈ 1)
    uint32_t r = (c >> 16 & 255) * ((m >> 16 & 255) + 1) >> 8, g = (c >> 8 & 255) * ((m >> 8 & 255) + 1) >> 8;
    uint32_t b = (c & 255) * ((m & 255) + 1) >> 8;
    return r << 16 | g << 8 | b;
}

// Bilinear zwischen vier gepackten Texeln: Farbe gemischt, Höhe (Byte-Einheiten) als float; Höhenbyte des Ergebnisses != 255
static inline uint32_t bilerp(uint32_t a, uint32_t b, uint32_t c, uint32_t d, int tx, int ty, float *h) {
    int ha = (int)(a >> 24), hb = (int)(b >> 24), hc = (int)(c >> 24), hd = (int)(d >> 24);
    int top = ha * (256 - tx) + hb * tx, bot = hc * (256 - tx) + hd * tx;
    *h = (float)(top * (256 - ty) + bot * ty) * (1.0f / 65536.0f);
    return fogmix(fogmix(a, tx, b), ty, fogmix(c, tx, d)) | 0x01000000u;
}

static inline int fog_of(float z) {
    float f = (z - C.fogstart) * C.fogk;
    if (f <= 0) return 0;
    if (f >= 1) return 256;
    return (int)(f * 256.0f);
}

// --- Karte ------------------------------------------------------------------------------
static void patch_free(void);   // vox_patch (Editor): ungeglättete Kopien der Stufe 0
static void water_free(void);   // Wasser (Abschnitt am Dateiende)
#define WATER_FAR (-24)         // Wasserlinien-Wert für Land ohne Wasser daneben (kleinster Wert der Wasserlinie)
static void water_rect(int x0, int y0, int w, int h);
static void wt_free(void);      // Wandtextur (Abschnitt „Wandtexturen“)
static void wt_rect(int x0, int y0, int w, int h);
static void free_map(void) {
    vg_dirty = VG_ALL;
#ifdef DG_EDITOR_VIEW
    free(EDIT.floor); free(EDIT.ceil); memset(&EDIT, 0, sizeof EDIT);
#endif
    water_free();
    wt_free();   // Wandtextur
    for (int l = 0; l < VOX_MIPS; l++) {
        free(M.fl[l]); free(M.ce[l]); free(M.fx[l]); free(M.cn[l]);
        M.fl[l] = M.ce[l] = NULL;
        M.fx[l] = M.cn[l] = NULL;
    }
    free(M.sdf); free(M.wfl); free(M.wce);
    M.sdf = NULL; M.wfl = M.wce = NULL;
    for (int a = 0; a < 2; a++) { free(M.wd[a]); free(M.ws[a]); M.wd[a] = NULL; M.ws[a] = NULL; }
    M.wamp = 0;
    free(M.prf); free(M.pef); free(M.pec); free(M.pbd);
    M.prf = NULL; M.pef = M.pec = NULL; M.pbd = NULL; M.rmax = 0;
    M.w = M.h = M.levels = 0;
    patch_free();
}

static int log2_floor(int v) {
    int b = 0;
    while ((2 << b) <= v && b < 11) b++;
    return b;
}

// Mip-Stufe l aus l-1: Farbe gemittelt, Boden gemittelt, Decke: offen (255) nur, wenn mindestens zwei offen sind.
static void build_mip(uint32_t *const *lay, int l, bool is_ceil, int rx0, int ry0, int rx1, int ry1) {
    int pw = M.w >> (l - 1), w = M.w >> l;
    const uint32_t *s = lay[l - 1];
    uint32_t *d = lay[l];
    for (int y = ry0 >> l; y <= (ry1 >> l) && y < (M.h >> l); y++)
        for (int x = rx0 >> l; x <= (rx1 >> l) && x < w; x++) {
            uint32_t q[4] = {s[(2 * y) * pw + 2 * x], s[(2 * y) * pw + 2 * x + 1], s[(2 * y + 1) * pw + 2 * x], s[(2 * y + 1) * pw + 2 * x + 1]};
            uint32_t r = 0, g = 0, b = 0, hs = 0;
            int open = 0, nh = 0;
            for (int i = 0; i < 4; i++) {
                r += q[i] >> 16 & 255; g += q[i] >> 8 & 255; b += q[i] & 255;
                uint32_t hv = q[i] >> 24;
                if (is_ceil && hv == 255) open++;
                else { hs += hv; nh++; }
            }
            uint32_t hv = (is_ceil && open >= 2) || !nh ? 255 : (hs + nh / 2) / (uint32_t)nh;
            if (is_ceil && hv > 254 && open < 2) hv = 254;
            d[y * w + x] = hv << 24 | ((r + 2) >> 2) << 16 | ((g + 2) >> 2) << 8 | ((b + 2) >> 2);
        }
}

static bool pack_layer(uint32_t **lay, const dg_image *himg, const dg_image *cimg, bool is_ceil) {
    for (int l = 0; l < M.levels; l++) {
        lay[l] = malloc((size_t)(M.w >> l) * (M.h >> l) * 4);
        if (!lay[l]) return false;
    }
    uint32_t *d = lay[0];
    for (int y = 0; y < M.h; y++) {
        int hy = y * himg->h / M.h, cy = y * cimg->h / M.h;
        for (int x = 0; x < M.w; x++) {
            uint32_t hv = himg->px[hy * himg->w + x * himg->w / M.w] >> 16 & 255;
            uint32_t cv = cimg->px[cy * cimg->w + x * cimg->w / M.w] & 0xFFFFFF;
            d[y * M.w + x] = hv << 24 | cv;
        }
    }
    for (int l = 1; l < M.levels; l++) build_mip(lay, l, is_ceil, 0, 0, M.w - 1, M.h - 1);
    return true;
}

// Farben einer Schicht weichzeichnen, so stark wie wgt (0..256) es pro Texel verlangt: zweimal ein
// 5×5-Kastenfilter (≈ Gauß mit ~1.4 Texeln), mit Umbruch. Das Höhenbyte bleibt unverändert.
static void soften(uint32_t *lay, const uint16_t *wgt) {
    const int w = M.w, h = M.h, n = w * h;
    uint32_t *a = malloc((size_t)n * 4), *b = malloc((size_t)n * 4);
    if (!a || !b) { free(a); free(b); return; }
    memcpy(a, lay, (size_t)n * 4);
    for (int pass = 0; pass < 4; pass++) {   // abwechselnd waagrecht und senkrecht
        const bool hor = !(pass & 1);
        for (int y = 0; y < h; y++)
            for (int x = 0; x < w; x++) {
                uint32_t r = 0, g = 0, bl = 0;
                for (int k = -2; k <= 2; k++) {
                    uint32_t p = hor ? a[y * w + ((x + k) & (w - 1))] : a[((y + k) & (h - 1)) * w + x];
                    r += p >> 16 & 255; g += p >> 8 & 255; bl += p & 255;
                }
                b[y * w + x] = (r + 2) / 5 << 16 | (g + 2) / 5 << 8 | (bl + 2) / 5;
            }
        uint32_t *t = a; a = b; b = t;
    }
    for (int i = 0; i < n; i++)
        if (wgt[i]) lay[i] = (lay[i] & 0xFF000000u) | fogmix(lay[i], wgt[i] > 256 ? 256 : wgt[i], a[i]);
    free(a); free(b);
}

// Steile Hänge: Eine Klippe liegt in der Karte auf ein, zwei Texeln; jede Bildspalte zieht deren Farbe
// über die ganze Wandhöhe. Springt die Farbe entlang der Klippe von Texel zu Texel, werden daraus
// senkrechte Streifen. Darum dort die Farbe entlang der Höhenlinie glätten (quer zum Gefälle): der
// Wechsel von oben nach unten (Wiese -> Fels -> Plateau) bleibt, nur das Streifenrauschen verschwindet.
// Die Struktur der Wand liefert die triplanare Körnung beim Zeichnen.
// Nur echte Wände: Bäume (bis ~3.4) und Berghänge (bis ~4) behalten ihre Farbe, Tafelberge und
// Schluchten (6..16) werden geglättet.
#define CLIFF_START 4.0f   // Steigung (Höhe pro Weite), ab der geglättet wird (~76°)
#define CLIFF_FULL 7.0f    // ab hier voll (~82°)
// Ein Texel (x, y in 0..w-1, 0..h-1) aus der ungeglätteten Schicht src: geglättete Farbe oder src unverändert
static inline uint32_t cliff_px(const uint32_t *src, int x, int y, bool is_ceil, float k) {
    const int w = M.w, h = M.h;
    int hl = (int)(src[y * w + ((x - 1) & (w - 1))] >> 24), hr = (int)(src[y * w + ((x + 1) & (w - 1))] >> 24);
    int hu = (int)(src[((y - 1) & (h - 1)) * w + x] >> 24), hd = (int)(src[((y + 1) & (h - 1)) * w + x] >> 24);
    if (is_ceil && ((src[y * w + x] >> 24) == 255 || hl == 255 || hr == 255 || hu == 255 || hd == 255)) return src[y * w + x];
    float gx = (float)(hr - hl) * k, gy = (float)(hd - hu) * k;
    float g = sqrtf(gx * gx + gy * gy);
    if (g <= CLIFF_START) return src[y * w + x];
    float t = (g - CLIFF_START) * (1.0f / (CLIFF_FULL - CLIFF_START));
    int wt = t >= 1 ? 230 : (int)(t * 230);
    // Höhenlinie: senkrecht zum Gefälle; 7 Abtastungen im Abstand von einem Texel (bilinear)
    float tx = -gy / g, ty = gx / g;
    uint32_t r = 0, gg = 0, b = 0, sum = 0;
    for (int j = -3; j <= 3; j++) {
        float px = x + tx * j, py = y + ty * j;
        float fx = floorf(px), fy = floorf(py);
        int ix = (int)fx, iy = (int)fy, ax = (int)((px - fx) * 256), ay = (int)((py - fy) * 256);
        uint32_t p = fogmix(fogmix(src[(iy & (h - 1)) * w + (ix & (w - 1))], ax, src[(iy & (h - 1)) * w + ((ix + 1) & (w - 1))]), ay,
                            fogmix(src[((iy + 1) & (h - 1)) * w + (ix & (w - 1))], ax, src[((iy + 1) & (h - 1)) * w + ((ix + 1) & (w - 1))]));
        uint32_t wj = (uint32_t)(4 - (j < 0 ? -j : j));   // Dreieck 1 2 3 4 3 2 1
        r += (p >> 16 & 255) * wj; gg += (p >> 8 & 255) * wj; b += (p & 255) * wj; sum += wj;
    }
    uint32_t avg = (r + sum / 2) / sum << 16 | (gg + sum / 2) / sum << 8 | (b + sum / 2) / sum;
    return (src[y * w + x] & 0xFF000000u) | fogmix(src[y * w + x], wt, avg);
}

static void smooth_cliffs(uint32_t *lay, bool is_ceil) {
    const int w = M.w, h = M.h, n = w * h;
    uint32_t *src = malloc((size_t)n * 4);
    if (!src) return;
    memcpy(src, lay, (size_t)n * 4);
    const float k = M.hscale * 0.5f;
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++) lay[y * w + x] = cliff_px(src, x, y, is_ceil, k);
    free(src);
}

// Naht zwischen Boden- und Deckenkarte schließen: Wo eine Felswand vom Boden aufsteigt und auf
// die herabhängende Decke trifft, kämen zwei verschiedene Farbkarten (und Beleuchtungen) hart
// aneinander – als waagrechte Linie quer durchs Bild. Drei Schritte, alle einmal beim Laden:
//   1. Je enger die Lücke zwischen Boden und Decke, desto mehr gleichen sich beide Farben an.
//   2. Massiver Fels (Lücke <= 0) ist nie als Fläche zu sehen, nur als Kante, an der beide Wände
//      sich treffen; seine Farbe wird aus den angrenzenden Wandtexeln aufgefüllt.
//   3. Rund um die Treffkante wird die Farbe geglättet. Sonst spiegelt sich jedes Farbdetail der
//      Wand an der Kante (Boden- und Deckenwand liegen dort über denselben Texeln) und die Kante
//      selbst nimmt die zufällige Farbe ihres Texels an – beides liest das Auge als Linie.
#define SEAM_RANGE 110  // Lücke (Höhenstufen), ab der Boden und Decke ihre eigene Farbe behalten
#define SEAM_SOFT 48    // Lücke, ab der die Farbe um die Treffkante nicht mehr geglättet wird
static void seal_seams(uint16_t *wf, uint16_t *wc) {
    const int n = M.w * M.h;
    uint8_t *solid = malloc((size_t)n), *rock = malloc((size_t)n);
    if (!solid || !rock) { free(solid); free(rock); return; }
    for (int i = 0; i < n; i++) {
        uint32_t f = M.fl[0][i], c = M.ce[0][i];
        int gap = (int)(c >> 24) - (int)(f >> 24);
        rock[i] = solid[i] = (c >> 24) != 255 && gap <= 0;
        if ((c >> 24) != 255 && gap < SEAM_SOFT) {
            int t = solid[i] ? 256 : 256 * (SEAM_SOFT - gap) / SEAM_SOFT;
            int ws = t * t / 256;
            if (ws > wf[i]) wf[i] = (uint16_t)ws;
            if (ws > wc[i]) wc[i] = (uint16_t)ws;
        }
        if ((c >> 24) == 255 || gap >= SEAM_RANGE || solid[i]) continue;
        int w = 128 * (SEAM_RANGE - gap) / SEAM_RANGE;  // 128 = halb/halb
        w = w * w / 128;   // weich einsetzen
        M.fl[0][i] = (f & 0xFF000000u) | fogmix(f, w, c);
        M.ce[0][i] = (c & 0xFF000000u) | fogmix(c, w, f);
    }
    // Fels von außen nach innen füllen: Mittel der schon bekannten Nachbarn (Boden und Decke gemischt)
    for (int pass = 0; pass < 4; pass++) {
        int changed = 0;
        for (int y = 0; y < M.h; y++)
            for (int x = 0; x < M.w; x++) {
                int i = y * M.w + x;
                if (solid[i] != 1) continue;
                uint32_t r = 0, g = 0, b = 0, k = 0;
                for (int dy = -1; dy <= 1; dy++)
                    for (int dx = -1; dx <= 1; dx++) {
                        int j = ((y + dy) & (M.h - 1)) * M.w + ((x + dx) & (M.w - 1));
                        if (solid[j] == 1) continue;
                        uint32_t a = M.fl[0][j], c = M.ce[0][j];
                        r += (a >> 16 & 255) + (c >> 16 & 255); g += (a >> 8 & 255) + (c >> 8 & 255); b += (a & 255) + (c & 255);
                        k += 2;
                    }
                if (!k) continue;
                uint32_t col = (r + k / 2) / k << 16 | (g + k / 2) / k << 8 | (b + k / 2) / k;
                M.fl[0][i] = (M.fl[0][i] & 0xFF000000u) | col;
                M.ce[0][i] = (M.ce[0][i] & 0xFF000000u) | col;
                solid[i] = 2 + pass;   // gilt ab dem nächsten Durchgang als bekannt
                changed++;
            }
        for (int i = 0; i < n; i++) if (solid[i] >= 2) solid[i] = 0;
        if (!changed) break;
    }
    free(solid);
    free(rock);
}

// Höhe über das 2×2-Feld ab jedem Texel (mit Umbruch): Maximum für den Boden, Minimum für die Decke
static inline uint8_t fp_at(const uint32_t *lay, int w, int h, int x, int y, bool is_min) {
    int x1 = (x + 1) & (w - 1), y1 = (y + 1) & (h - 1);
    int a = (int)(lay[y * w + x] >> 24), b = (int)(lay[y * w + x1] >> 24);
    int c = (int)(lay[y1 * w + x] >> 24), d = (int)(lay[y1 * w + x1] >> 24);
    int m = is_min ? (a < b ? a : b) : (a > b ? a : b), n = is_min ? (c < d ? c : d) : (c > d ? c : d);
    return (uint8_t)(is_min ? (m < n ? m : n) : (m > n ? m : n));
}
static uint8_t *footprint(const uint32_t *lay, int l, bool is_min) {
    int w = M.w >> l, h = M.h >> l;
    uint8_t *o = malloc((size_t)w * h);
    if (!o) return NULL;
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++) o[y * w + x] = fp_at(lay, w, h, x, y, is_min);
    return o;
}

// Nach dem Laden oder Ändern der Stufe 0: Mips, Verdeckungskarten und Grenzen fürs frühe Ende neu
static bool finish_map(void) {
    vg_dirty = VG_ALL;
    free(M.wi); M.wi = NULL;   // Wandtextur: Wandinfo beim nächsten Bild mit walltex neu (wt_ensure)
    for (int l = 1; l < M.levels; l++) {
        build_mip(M.fl, l, false, 0, 0, M.w - 1, M.h - 1);
        if (M.ce[0]) build_mip(M.ce, l, true, 0, 0, M.w - 1, M.h - 1);
    }
    for (int l = 0; l < M.levels; l++) {
        free(M.fx[l]); free(M.cn[l]);
        M.fx[l] = M.cn[l] = NULL;
        if (!(M.fx[l] = footprint(M.fl[l], l, false)) || (M.ce[0] && !(M.cn[l] = footprint(M.ce[l], l, true)))) { free_map(); return false; }
    }
    M.fmax = 0; M.cmin = 255;
    for (int i = 0; i < M.w * M.h; i++) {
        float f = (float)(M.fl[0][i] >> 24);
        if (f > M.fmax) M.fmax = f;
        if (M.ce[0]) { float c = (float)(M.ce[0][i] >> 24); if (c < M.cmin) M.cmin = c; }
    }
    return true;
}

bool vox_map(const dg_image *height, const dg_image *color, const dg_image *ceil, const dg_image *ceilcol, float hscale) {
    free_map();
    if (!height || !height->px || !color || !color->px) return false;
    M.wb = log2_floor(height->w); M.hb = log2_floor(height->h);
    if (M.wb > 10) M.wb = 10;
    if (M.hb > 10) M.hb = 10;
    M.w = 1 << M.wb; M.h = 1 << M.hb;
    M.levels = VOX_MIPS;
    while (M.levels > 1 && ((M.w >> (M.levels - 1)) < 4 || (M.h >> (M.levels - 1)) < 4)) M.levels--;
    M.hscale = hscale > 0 ? hscale : 1;
    if (!pack_layer(M.fl, height, color, false)) { free_map(); return false; }
    if (ceil && ceil->px) {
        if (!pack_layer(M.ce, ceil, ceilcol && ceilcol->px ? ceilcol : color, true)) { free_map(); return false; }
    }
    // Farben glätten, wo Voxel Space sie sonst verschmiert: an Klippen und rund um die Treffkante von
    // Boden und Decke. Danach die Mips neu.
    smooth_cliffs(M.fl[0], false);
    if (M.ce[0]) {
        smooth_cliffs(M.ce[0], true);
        uint16_t *wf = calloc((size_t)M.w * M.h, 2), *wc = calloc((size_t)M.w * M.h, 2);
        if (!wf || !wc) { free(wf); free(wc); free_map(); return false; }
        seal_seams(wf, wc);
        soften(M.fl[0], wf);
        soften(M.ce[0], wc);
        free(wf); free(wc);
    }
    return finish_map();
}

// --- Senkrechte Wände (Dungeons) --------------------------------------------------------------
// Problem: In einer Höhle aus Boden- und Deckenkarte steigt der Boden zum Fels hin an und die Decke
// hängt herab, bis beide sich treffen. Dort stoßen zwei Flächen mit eigener Farbe, eigenem Licht und
// eigener Abtastung aneinander – die Kante liegt (Kamera auf Felshöhe) genau auf dem Horizont und
// wird zur Linie quer durchs Bild.
// Lösung: Die Wand ist eine eigene, senkrechte Fläche. Beim Laden entsteht aus der Lücke zwischen
// Boden und Decke ein vorzeichenbehaftetes Distanzfeld (SDF, Texel; > 0 offen, < 0 Fels), in
// vierfacher Auflösung exakt berechnet (Felzenszwalb/Huttenlocher) und darum mit glatter Kontur.
// Boden und Decke werden bis an die Wand flach gezogen (Höhe und Farbe aus dem Ganginneren). Beim
// Zeichnen sucht jede Bildspalte den Nulldurchgang des SDF zwischen zwei Tiefenschritten, zeichnet
// Boden und Decke exakt bis dorthin und füllt den Rest der Spalte mit EINER Wandfläche – es gibt
// keine zwei Flächen mehr, die sich treffen müssten.
#define WALL_BAND 4.0f      // so weit (Texel) vor der Wand werden Boden und Decke flach gezogen (plus Relieftiefe)

// 1D-Distanztransformation (quadrierte Abstände) nach Felzenszwalb & Huttenlocher 2012
static void edt1(const float *f, int n, int stride, float *out, int *v, float *zz, float *tmp) {
    for (int q = 0; q < n; q++) tmp[q] = f[q * stride];
    int k = 0;
    v[0] = 0; zz[0] = -1e30f; zz[1] = 1e30f;
    for (int q = 1; q < n; q++) {
        double s = ((double)tmp[q] + (double)q * q - ((double)tmp[v[k]] + (double)v[k] * v[k])) / (2.0 * (q - v[k]));
        while (s <= zz[k]) {   // zz[0] = -unendlich: endet spätestens bei k = 0
            k--;
            s = ((double)tmp[q] + (double)q * q - ((double)tmp[v[k]] + (double)v[k] * v[k])) / (2.0 * (q - v[k]));
        }
        k++;
        v[k] = q; zz[k] = (float)s; zz[k + 1] = 1e30f;
    }
    k = 0;
    for (int q = 0; q < n; q++) {
        while (zz[k + 1] < q) k++;
        float d = (float)(q - v[k]);
        out[q * stride] = d * d + tmp[v[k]];
    }
}

// quadrierte Abstände zum nächsten Pixel mit feat != 0, n×n (in place in g)
static void edt2(float *g, int n, int *v, float *zz, float *tmp) {
    for (int x = 0; x < n; x++) edt1(g + x, n, n, g + x, v, zz, tmp);
    for (int y = 0; y < n; y++) edt1(g + y * n, n, 1, g + y * n, v, zz, tmp);
}

// floor für Kartenkoordinaten (|x| < 16384): ohne Bibliotheksaufruf
static inline int ifloor(float x) { return (int)(x + 16384.0f) - 16384; }

static inline float fbil(const float *a, float x, float y) {   // bilinear, Texelmitten bei +0.5
    float fx = x - 0.5f, fy = y - 0.5f;
    int ix = ifloor(fx), iy = ifloor(fy);
    float tx = fx - ix, ty = fy - iy;
    int wm = M.w - 1, hm = M.h - 1;
    int x0 = ix & wm, x1 = (ix + 1) & wm, y0 = (iy & hm) * M.w, y1 = ((iy + 1) & hm) * M.w;
    float t = a[y0 + x0] + (a[y0 + x1] - a[y0 + x0]) * tx, b = a[y1 + x0] + (a[y1 + x1] - a[y1 + x0]) * tx;
    return t + (b - t) * ty;
}
static inline uint32_t cbil(const uint32_t *a, float x, float y) {   // Farbe bilinear (ohne Höhenbyte)
    float fx = x - 0.5f, fy = y - 0.5f;
    int ix = ifloor(fx), iy = ifloor(fy);
    int tx = (int)((fx - ix) * 256.0f), ty = (int)((fy - iy) * 256.0f);
    int wm = M.w - 1, hm = M.h - 1;
    int x0 = ix & wm, x1 = (ix + 1) & wm, y0 = (iy & hm) * M.w, y1 = ((iy + 1) & hm) * M.w;
    return fogmix(fogmix(a[y0 + x0], tx, a[y0 + x1]), ty, fogmix(a[y1 + x0], tx, a[y1 + x1]));
}
static inline float sdf_at(float x, float y) { return M.sdf ? fbil(M.sdf, x, y) : 1e9f; }

// gap: Lücke (Höhenstufen) zwischen Boden und Decke, ab der eine Stelle als Wand gilt
// Wandrelief einer Achse erzeugen: Wertrauschen in Weltmaßen (u in Texeln, wiederholt sich über die
// Kartenbreite; v in Höhenstufen · hscale), drei Oktaven, kräftig geformt -> Beulen, Nischen,
// Überhänge. Dazu Licht von oben (Flächen, die mit der Höhe zurückweichen, schauen nach oben) und
// Höhlung (zurückliegende Stellen dunkler).
static void wall_relief(float *d, uint8_t *sh, int U, float A, uint32_t seed) {
    const int V = 256;
    const float hs = M.hscale;
    static const float per[3] = {20.0f, 8.0f, 3.5f}, wgt[3] = {0.55f, 0.30f, 0.15f};
    memset(d, 0, sizeof(float) * (size_t)U * V);
    for (int o = 0; o < 3; o++) {
        int gu = (int)(U / per[o]); if (gu < 1) gu = 1;
        int gv = (int)(V * hs / per[o]) + 2;
        float *lat = malloc(sizeof(float) * (size_t)gu * gv);
        if (!lat) continue;
        for (int i = 0; i < gu * gv; i++) { seed = seed * 1664525u + 1013904223u; lat[i] = (float)(seed >> 8) * (2.0f / 16777216.0f) - 1.0f; }
        for (int v = 0; v < V; v++) {
            float fv = v * hs / per[o];
            int iv = (int)fv; float tv = fv - iv; tv = tv * tv * (3 - 2 * tv);
            for (int u = 0; u < U; u++) {
                float fu = (float)u * gu / U;
                int iu = (int)fu; float tu = fu - iu; tu = tu * tu * (3 - 2 * tu);
                int u0 = iu % gu, u1 = (iu + 1) % gu;
                float a = lat[iv * gu + u0], b = lat[iv * gu + u1], c = lat[(iv + 1) * gu + u0], e = lat[(iv + 1) * gu + u1];
                d[v * U + u] += wgt[o] * ((a + (b - a) * tu) * (1 - tv) + (c + (e - c) * tu) * tv);
            }
        }
        free(lat);
    }
    float mx = 1e-6f;
    for (int i = 0; i < U * V; i++) if (fabsf(d[i]) > mx) mx = fabsf(d[i]);
    for (int i = 0; i < U * V; i++) {
        float x = d[i] / mx;
        x = x < 0 ? -powf(-x, 0.75f) : powf(x, 0.75f);   // kräftigere Buckel statt weichem Wabern
        d[i] = 0.5f * A * (x - 1.0f);   // nur in den Fels hinein (−A..0): die Kontur bleibt die Hülle
    }
    for (int v = 0; v < V; v++)
        for (int u = 0; u < U; u++) {
            int va = v > 1 ? v - 2 : 0, vb = v < V - 2 ? v + 2 : V - 1;
            float dv = (d[vb * U + u] - d[va * U + u]) / ((vb - va) * hs);   // Texel pro Welteinheit Höhe
            float lv = -dv * 0.9f;
            lv = lv < -1 ? -1 : lv > 1 ? 1 : lv;
            float k = 1.0f + 0.42f * lv + 0.24f * (2.0f * d[v * U + u] / A + 1.0f);
            int q = (int)(k * 128.0f);
            sh[v * U + u] = (uint8_t)(q < 64 ? 64 : q > 200 ? 200 : q);
            int un = (u + 1) & (U - 1);
            float su = fabsf(d[v * U + un] - d[v * U + u]), sv = v + 1 < V ? fabsf(d[(v + 1) * U + u] - d[v * U + u]) : 0;
            if (su > M.wsu) M.wsu = su;
            if (sv > M.wsv) M.wsv = sv;
        }
}

static inline float dmap(const uint8_t *m, int U, float u, float hb) {   // Wandrelief in Texeln, bilinear
    float fu = u - 0.5f, fv = hb;
    if (fv < 0) fv = 0;
    if (fv > 254.99f) fv = 254.99f;
    int iu = ifloor(fu), iv = (int)fv;
    float tu = fu - iu, tv = fv - iv;
    const uint8_t *c0 = m + (iu & (U - 1)) * 256 + iv, *c1 = m + ((iu + 1) & (U - 1)) * 256 + iv;
    float a = c0[0] + (c0[1] - c0[0]) * tv, b = c1[0] + (c1[1] - c1[0]) * tv;
    return (a + (b - a) * tu) * (M.wamp * (1.0f / 255.0f)) - M.wamp;
}
static inline int smap(const uint8_t *m, int U, float u, float hb) {   // Licht/Höhlung, nächster Punkt
    int iv = (int)hb;
    iv = iv < 0 ? 0 : iv > 255 ? 255 : iv;
    return m[(ifloor(u) & (U - 1)) * 256 + iv];
}

bool vox_walls(float gap, float depth) {
#ifdef DG_EDITOR_VIEW
    if (!EDIT.rebuilding && M.w && M.ce[0] && gap >= 0) {
        const size_t bytes = (size_t)M.w * M.h * sizeof(uint32_t);
        if (!EDIT.floor) EDIT.floor = malloc(bytes);
        if (!EDIT.ceil) EDIT.ceil = malloc(bytes);
        if (!EDIT.floor || !EDIT.ceil) return false;
        memcpy(EDIT.floor, M.fl[0], bytes); memcpy(EDIT.ceil, M.ce[0], bytes);
        EDIT.gap = gap; EDIT.depth = depth; EDIT.profile = false;
    }
#endif
    free(M.prf); free(M.pef); free(M.pec); free(M.pbd);
    M.prf = NULL; M.pef = M.pec = NULL; M.pbd = NULL; M.rmax = 0;
    free(M.sdf); free(M.wfl); free(M.wce);
    M.sdf = NULL; M.wfl = M.wce = NULL;
    for (int a = 0; a < 2; a++) { free(M.wd[a]); free(M.ws[a]); M.wd[a] = NULL; M.ws[a] = NULL; }
    M.wamp = M.wsu = M.wsv = 0;
    if (!M.w || !M.ce[0] || gap < 0) return false;
    if (depth < 0) depth = 0;
    if (depth > 6) depth = 6;
    const float band = WALL_BAND + depth;
    const int w = M.w, h = M.h, n = w * h;
    // Auflösung des Distanzfelds: 4× (höchstens 1024²), damit die Kontur glatt wird
    int ss = 1024 / (w > h ? w : h);
    if (ss > 4) ss = 4;
    if (ss < 1) ss = 1;
    const int N = (w > h ? w : h) * ss;
    float *g = malloc(sizeof(float) * (size_t)N * N), *res = malloc(sizeof(float) * (size_t)N * N);
    float *lap = malloc(sizeof(float) * (size_t)n), *zz = malloc(sizeof(float) * (N + 1)), *tmp = malloc(sizeof(float) * N);
    uint8_t *solid = malloc((size_t)N * N);
    int *v = malloc(sizeof(int) * N);
    M.sdf = malloc(sizeof(float) * (size_t)n);
    if (!g || !res || !lap || !zz || !tmp || !solid || !v || !M.sdf) {
        free(g); free(res); free(lap); free(zz); free(tmp); free(solid); free(v); free(M.sdf); M.sdf = NULL;
        return false;
    }
    // Lücke pro Texel (offene Decke = riesig), dann bilinear in die feine Auflösung
    for (int i = 0; i < n; i++) {
        int c = (int)(M.ce[0][i] >> 24), f = (int)(M.fl[0][i] >> 24);
        lap[i] = c == 255 ? 1000.0f : (float)(c - f);
    }
    for (int y = 0; y < N; y++)
        for (int x = 0; x < N; x++) {
            float gx = (x + 0.5f) / ss, gy = (y + 0.5f) / ss;
            solid[y * N + x] = (x / ss < w && y / ss < h) ? fbil(lap, gx, gy) <= gap : 1;
        }
    // Abstand offener Punkte zum Fels, dann felsiger Punkte zur Öffnung
    for (int i = 0; i < N * N; i++) g[i] = solid[i] ? 0.0f : 1e20f;
    edt2(g, N, v, zz, tmp);
    for (int i = 0; i < N * N; i++) res[i] = solid[i] ? 0.0f : sqrtf(g[i]) - 0.5f;
    for (int i = 0; i < N * N; i++) g[i] = solid[i] ? 1e20f : 0.0f;
    edt2(g, N, v, zz, tmp);
    for (int i = 0; i < N * N; i++) if (solid[i]) res[i] = -(sqrtf(g[i]) - 0.5f);
    // auf Texel verkleinern (Mittel des ss×ss-Blocks, in Texeln), begrenzt
    const float inv = 1.0f / ((float)ss * ss * ss);
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++) {
            float s = 0;
            for (int j = 0; j < ss; j++)
                for (int k = 0; k < ss; k++) s += res[(y * ss + j) * N + x * ss + k];
            s *= inv;
            M.sdf[y * w + x] = s < -16 ? -16 : s > 128 ? 128 : s;   // weit nach innen: Gangbreite fürs Profil
        }
    free(g); free(res); free(zz); free(tmp); free(solid); free(v);
    // Wandfarben: die Felsfarben vor dem Flachziehen (unten aus der Boden-, oben aus der Deckenkarte)
    M.wfl = malloc(sizeof(uint32_t) * (size_t)n); M.wce = malloc(sizeof(uint32_t) * (size_t)n);
    float *ofl = malloc(sizeof(float) * (size_t)n), *oce = malloc(sizeof(float) * (size_t)n);
    if (!M.wfl || !M.wce || !ofl || !oce) {
        free(M.wfl); free(M.wce); free(ofl); free(oce); free(lap); free(M.sdf);
        M.sdf = NULL; M.wfl = M.wce = NULL;
        return false;
    }
    for (int i = 0; i < n; i++) {
        M.wfl[i] = M.fl[0][i] & 0xFFFFFF; M.wce[i] = M.ce[0][i] & 0xFFFFFF;
        ofl[i] = (float)(M.fl[0][i] >> 24); oce[i] = (float)(M.ce[0][i] >> 24);
    }
    // Boden und Decke bis an die Wand flach ziehen: Höhe und Farbe von der Stelle WALL_BAND Texel
    // tief im Gang (entlang des SDF-Gefälles). Fels dahinter (bis 3 Texel) gleich mit, damit die
    // bilineare Abtastung an der Wand nichts vom Felsanstieg mitnimmt.
    uint32_t *nfl = malloc(sizeof(uint32_t) * (size_t)n), *nce = malloc(sizeof(uint32_t) * (size_t)n);
    if (nfl && nce) {
        memcpy(nfl, M.fl[0], sizeof(uint32_t) * (size_t)n);
        memcpy(nce, M.ce[0], sizeof(uint32_t) * (size_t)n);
        for (int y = 0; y < h; y++)
            for (int x = 0; x < w; x++) {
                const int i = y * w + x;
                float s = M.sdf[i];
                if (s >= band || s < -3.0f - depth) continue;
                float gx = M.sdf[y * w + ((x + 1) & (w - 1))] - M.sdf[y * w + ((x - 1) & (w - 1))];
                float gy = M.sdf[((y + 1) & (h - 1)) * w + x] - M.sdf[((y - 1) & (h - 1)) * w + x];
                float gl = sqrtf(gx * gx + gy * gy);
                if (gl < 1e-4f) continue;
                gx /= gl; gy /= gl;
                float t = band - s, px = 0, py = 0;
                bool ok = false;
                for (int k = 0; k < 5; k++, t *= 0.6f) {   // in engen Gängen nicht über die Mitte hinaus
                    px = x + 0.5f + gx * t; py = y + 0.5f + gy * t;
                    float st = fbil(M.sdf, px, py);
                    if (st > 0.75f && st >= s + 0.5f * t) { ok = true; break; }
                }
                if (!ok) continue;
                int fh = (int)(fbil(ofl, px, py) + 0.5f), ch = (int)(fbil(oce, px, py) + 0.5f);
                if (ch > 254) ch = 254;
                if (fh > ch) fh = ch;
                nfl[i] = (uint32_t)fh << 24 | cbil(M.fl[0], px, py);
                nce[i] = (uint32_t)ch << 24 | cbil(M.ce[0], px, py);
            }
        memcpy(M.fl[0], nfl, sizeof(uint32_t) * (size_t)n);
        memcpy(M.ce[0], nce, sizeof(uint32_t) * (size_t)n);
    }
    free(nfl); free(nce); free(ofl); free(oce); free(lap);
    if (depth > 0.05f) {
        for (int a = 0; a < 2; a++) {
            int U = a == 0 ? M.h : M.w;
            M.wd[a] = malloc((size_t)U * 256);
            M.ws[a] = malloc((size_t)U * 256);
            float *tf = malloc(sizeof(float) * (size_t)U * 256);
            uint8_t *ts = malloc((size_t)U * 256);
            if (!M.wd[a] || !M.ws[a] || !tf || !ts) { free(tf); free(ts); depth = 0; break; }   // ohne Speicher: glatte Wände
            wall_relief(tf, ts, U, depth, a ? 0xC0FFEEu : 0x51ED27u);
            // umordnen (Höhe zuletzt) und auf ein Byte bringen: 0..255 = −depth..0
            for (int u = 0; u < U; u++)
                for (int v = 0; v < 256; v++) {
                    int q = (int)((tf[v * U + u] + depth) / depth * 255.0f + 0.5f);
                    M.wd[a][u * 256 + v] = (uint8_t)(q < 0 ? 0 : q > 255 ? 255 : q);
                    M.ws[a][u * 256 + v] = ts[v * U + u];
                }
            free(tf); free(ts);
        }
        M.wamp = depth;
        if (depth <= 0) for (int a = 0; a < 2; a++) { free(M.wd[a]); free(M.ws[a]); M.wd[a] = NULL; M.ws[a] = NULL; }
    }
    return finish_map();
}

// --- Querschnittsprofil (runde bis eckige Gänge) ------------------------------------------------
// Ein Gang mit Boden- und Deckenkarte ist im Querschnitt durch zwei Höhenfelder begrenzt. Eine Röhre
// lässt sich damit genau beschreiben (unten Boden, oben Decke) – aber nicht als 8-Bit-Raster: am Rand
// wird die Röhre senkrecht, der ganze letzte Höhenanstieg fällt in den Bruchteil eines Texels. Gebacken
// gäbe das Stufen und einen Grat, wo Boden und Decke sich treffen.
// Darum wird der Querschnitt beim Zeichnen ausgerechnet. Aus dem Distanzfeld d (glatt, Subtexel-genau)
// und der Gangbreite wird u = d / Radius (0 an der Wand, 1 am Ende der Rundung). Der Anstieg ist eine
// Superellipse: p(u) = 1 − (1 − (1 − u)^n)^(1/n); n = 2 Kreisbogen (senkrechte Tangente an der Wand),
// n = 1 Fase, n groß fast eckig. Boden = F + rv·p, Decke = C − rv·p. Bei λ = 1 (rv = halbe Ganghöhe)
// treffen sich beide genau an der Kontur in derselben Höhe und mit derselben Farbe: es gibt keine
// Kante mehr. p ist eine Involution (die Kurve ist symmetrisch zur Diagonalen), darum dient dieselbe
// Tabelle auch für u(p), wenn die Spalte in gleich großen Bildschirmschritten über die Rundung läuft.
#define PL_N 1024
static float PL[PL_N + 2], PD[PL_N + 2];   // p(u) bzw. u(p) und dp/du
// Bogenlänge des Profils (0 am Ende der Rundung, 1 an der Wand) über u, und umgekehrt u über der Bogenlänge:
// Abtastpunkte gleichmäßig auf dem Bogen halten den Sehnenfehler überall gleich klein
static float SU[PL_N + 2], AU[PL_N + 2];

static void prof_lut(float n) {
    for (int k = 0; k <= PL_N; k++) {
        double a = 1.0 - (double)k / PL_N;   // 1 − u
        double q = 1.0 - pow(a, n);
        PL[k] = (float)(1.0 - pow(q > 0 ? q : 0, 1.0 / n));
    }
    PL[PL_N + 1] = PL[PL_N];
    for (int k = 0; k <= PL_N; k++) {
        int a = k > 0 ? k - 1 : 0, b = k < PL_N ? k + 1 : PL_N;
        float dv = (PL[b] - PL[a]) * (float)PL_N / (float)(b - a);
        PD[k] = dv < -64.0f ? -64.0f : dv;
    }
    PD[PL_N + 1] = PD[PL_N];
    double len = 0;
    SU[PL_N] = 0;
    for (int k = PL_N - 1; k >= 0; k--) {
        double du = 1.0 / PL_N, dp = (double)PL[k] - PL[k + 1];
        len += sqrt(du * du + dp * dp);
        SU[k] = (float)len;
    }
    for (int k = 0; k <= PL_N; k++) SU[k] = (float)(SU[k] / len);
    SU[PL_N + 1] = SU[PL_N];
    for (int k = 0, j = PL_N; k <= PL_N; k++) {   // SU fällt mit u: u zur Bogenlänge a = k/N suchen
        float a = (float)k / PL_N;
        while (j > 0 && SU[j - 1] <= a) j--;
        float s0 = SU[j], s1 = j > 0 ? SU[j - 1] : SU[j];
        float f = s1 > s0 ? (a - s0) / (s1 - s0) : 0;
        AU[k] = ((float)j - f) / PL_N;
    }
    AU[PL_N + 1] = AU[PL_N];
}

static inline float plut(const float *t, float u) {   // u in [0, 1], linear zwischen den Stützstellen
    if (u <= 0) return t[0];
    if (u >= 1) return t[PL_N];
    float f = u * PL_N;
    int k = (int)f;
    return t[k] + (t[k + 1] - t[k]) * (f - k);
}

// Profil an (x, y), bilinear: Wandabstand d, u, senkrechter Radius rv (Höhenstufen), λ und das Gefälle von d
typedef struct { float d, u, irh, rv, lam, gx, gy; } prof_pt;
static inline void prof_at_(float x, float y, prof_pt *o, const bool full) {
    float fx = x - 0.5f, fy = y - 0.5f;
    int ix = ifloor(fx), iy = ifloor(fy);
    float tx = fx - ix, ty = fy - iy;
    const int wm = M.w - 1, hm = M.h - 1;
    int x0 = ix & wm, x1 = (ix + 1) & wm, y0 = (iy & hm) * M.w, y1 = ((iy + 1) & hm) * M.w;
    const float *sd = M.sdf;
    const float da = sd[y0 + x0], db = sd[y0 + x1], dc = sd[y1 + x0], de = sd[y1 + x1];
    const uint32_t a = M.prf[y0 + x0], b = M.prf[y0 + x1], c = M.prf[y1 + x0], e = M.prf[y1 + x1];
    float w00 = (1 - tx) * (1 - ty), w10 = tx * (1 - ty), w01 = (1 - tx) * ty, w11 = tx * ty;
    o->d = da * w00 + db * w10 + dc * w01 + de * w11;
    o->irh = ((float)(a & 0xFFFF) * w00 + (float)(b & 0xFFFF) * w10 + (float)(c & 0xFFFF) * w01 + (float)(e & 0xFFFF) * w11) * (1.0f / 4096.0f);
    o->u = o->d * o->irh;
    o->rv = ((float)(a >> 16 & 255) * w00 + (float)(b >> 16 & 255) * w10 + (float)(c >> 16 & 255) * w01 + (float)(e >> 16 & 255) * w11) * 0.5f;
    if (!full) return;
    o->lam = ((float)(a >> 24) * w00 + (float)(b >> 24) * w10 + (float)(c >> 24) * w01 + (float)(e >> 24) * w11) * (1.0f / 255.0f);
    o->gx = (db - da) * (1 - ty) + (de - dc) * ty;
    o->gy = (dc - da) * (1 - tx) + (de - db) * tx;
}
static inline void prof_at(float x, float y, prof_pt *o) { prof_at_(x, y, o, true); }
// nur d, u, 1/rh und rv (genug für Höhe und Sichtbarkeit)
static inline void prof_at_h(float x, float y, prof_pt *o) { prof_at_(x, y, o, false); }

// Kastenfilter (Radius r, mit Umbruch) über ein Float-Feld, zweimal je Achse
static void fbox(float *a, int w, int h, int r) {
    float *t = malloc(sizeof(float) * (size_t)(w > h ? w : h));
    if (!t) return;
    const float k = 1.0f / (2 * r + 1);
    for (int pass = 0; pass < 2; pass++) {
        for (int y = 0; y < h; y++) {
            for (int x = 0; x < w; x++) {
                float s = 0;
                for (int j = -r; j <= r; j++) s += a[y * w + ((x + j) & (w - 1))];
                t[x] = s * k;
            }
            memcpy(a + y * w, t, sizeof(float) * (size_t)w);
        }
        for (int x = 0; x < w; x++) {
            for (int y = 0; y < h; y++) {
                float s = 0;
                for (int j = -r; j <= r; j++) s += a[((y + j) & (h - 1)) * w + x];
                t[y] = s * k;
            }
            for (int y = 0; y < h; y++) a[y * w + x] = t[y];
        }
    }
    free(t);
}

bool vox_profile(float round, float shape, float rcap, const dg_image *rmap) {
#ifdef DG_EDITOR_VIEW
    if (!EDIT.rebuilding) { EDIT.round = round; EDIT.shape = shape; EDIT.cap = rcap; EDIT.roundmap = rmap; EDIT.profile = true; }
#endif
    free(M.prf); free(M.pef); free(M.pec); free(M.pbd);
    M.prf = NULL; M.pef = M.pec = NULL; M.pbd = NULL; M.rmax = 0;
    if (!M.sdf || !M.ce[0]) return false;
    if (round <= 0 && !rmap) return true;   // eckig: nichts zu tun
    if (shape < 0.5f) shape = 0.5f;
    if (shape > 24.0f) shape = 24.0f;
    prof_lut(shape);
    const int w = M.w, h = M.h, n = w * h;
    float *thk = calloc((size_t)n, sizeof(float)), *rho = malloc(sizeof(float) * (size_t)n);
    float *o4 = malloc(sizeof(float) * 4 * (size_t)n);   // ungepackt: d, 1/rh, rv, λ
    M.prf = malloc(sizeof(uint32_t) * (size_t)n);
    M.pef = malloc(sizeof(uint32_t) * (size_t)n); M.pec = malloc(sizeof(uint32_t) * (size_t)n);
    M.pbd = malloc(4 * (size_t)n);
    if (!thk || !rho || !o4 || !M.prf || !M.pef || !M.pec || !M.pbd) {
        free(thk); free(rho); free(o4); free(M.prf); free(M.pef); free(M.pec); free(M.pbd);
        M.prf = NULL; M.pef = M.pec = NULL; M.pbd = NULL;
        return false;
    }
    const float *sd = M.sdf;
    // 1. Halbe Gangbreite: Radius des größten Inkreises, der den Punkt enthält ("local thickness",
    //    Hildebrand & Rüegsegger 1997). Nur Punkte der Mittelachse streuen ihren Kreis aus: ein Punkt,
    //    dessen Kreis fast ganz im Kreis eines Nachbarn liegt (d_nb >= d + 0.9·Abstand), liegt nicht
    //    auf der Achse – das sind fast alle, darum ist das schnell.
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++) {
            float d = sd[y * w + x];
            if (d < 0.5f) continue;
            bool inner = false;
            for (int j = -1; j <= 1 && !inner; j++)
                for (int k = -1; k <= 1; k++) {
                    if (!j && !k) continue;
                    float q = sd[((y + j) & (h - 1)) * w + ((x + k) & (w - 1))];
                    if (q >= d + ((j && k) ? 1.27f : 0.9f)) { inner = true; break; }
                }
            if (inner) continue;
            int r = (int)ceilf(d);
            float r2 = d * d;
            for (int j = -r; j <= r; j++)
                for (int k = -r; k <= r; k++) {
                    if ((float)(j * j + k * k) > r2) continue;
                    float *t = &thk[((y + j) & (h - 1)) * w + ((x + k) & (w - 1))];
                    if (d > *t) *t = d;
                }
        }
    // Lücken (nicht überdeckt) mit d füllen, den Fels von der Wand her (8 Texel tief) mit der Breite
    // der Nachbarn – die bilineare Abtastung an der Kontur braucht beide Seiten
    for (int i = 0; i < n; i++) if (thk[i] <= 0 && sd[i] > 0) thk[i] = sd[i] > 0.5f ? sd[i] : 0.5f;
    for (int pass = 0; pass < 8; pass++) {
        memcpy(rho, thk, sizeof(float) * (size_t)n);
        for (int y = 0; y < h; y++)
            for (int x = 0; x < w; x++) {
                if (rho[y * w + x] > 0) continue;
                float m = 0;
                for (int j = -1; j <= 1; j++)
                    for (int k = -1; k <= 1; k++) {
                        float q = rho[((y + j) & (h - 1)) * w + ((x + k) & (w - 1))];
                        if (q > m) m = q;
                    }
                thk[y * w + x] = m;
            }
    }
    for (int i = 0; i < n; i++) if (thk[i] <= 0) thk[i] = 1;
    fbox(thk, w, h, 2);   // Übergänge zwischen Inkreisen (Abzweig, Gang -> Halle) weich: sonst Wellen im Profil
    // 2. Rundung pro Ort (optional aus dem Bild, geglättet)
    for (int i = 0; i < n; i++) rho[i] = round > 0 ? round : 1.0f;
    if (rmap && rmap->px) {
        for (int y = 0; y < h; y++)
            for (int x = 0; x < w; x++)
                rho[y * w + x] *= (float)(rmap->px[(y * rmap->h / h) * rmap->w + x * rmap->w / w] >> 16 & 255) * (1.0f / 255.0f);
        fbox(rho, w, h, 2);
    }
    // 3. Radien: waagrecht rh = ρ·Breite (höchstens roundmax), senkrecht im selben Verhältnis zur halben Höhe
    for (int i = 0; i < n; i++) {
        int f = (int)(M.fl[0][i] >> 24), c = (int)(M.ce[0][i] >> 24);
        float H = c == 255 || c <= f ? 0.0f : (c - f) * 0.5f;
        float r = rho[i] < 0 ? 0 : rho[i] > 1 ? 1 : rho[i];
        float rh = r * thk[i];
        if (rcap > 0 && rh > rcap) rh = rcap;
        float lam = rh / thk[i];
        if (rh < 0.0625f) rh = 0.0625f;   // 1/rh <= 16 (4.12 Festkomma)
        float *o = o4 + 4 * i;
        o[0] = sd[i];
        o[1] = 1.0f / rh;
        o[2] = H * lam > 127.5f ? 127.5f : H * lam;
        o[3] = H > 0 ? lam : 0;
        if (rh > M.rmax && H > 0) M.rmax = rh;
    }
    M.rmax += 1.0f;
    // 4. Wandfarbe am Ende des Bogens: Felsfarbe gut einen Texel hinter der Kontur (wie die senkrechte
    //    Wand), zur gemeinsamen Mitte von Boden- und Deckenseite gemischt, so weit die Rundung reicht
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++) {
            const int i = y * w + x;
            float d = sd[i];
            uint32_t a = M.wfl[i], b = M.wce[i];
            if (d < M.rmax + 2) {
                float gx = sd[y * w + ((x + 1) & (w - 1))] - sd[y * w + ((x - 1) & (w - 1))];
                float gy = sd[((y + 1) & (h - 1)) * w + x] - sd[((y - 1) & (h - 1)) * w + x];
                float gl = sqrtf(gx * gx + gy * gy);
                if (gl > 1e-4f) {
                    float px = x + 0.5f - gx / gl * (d + 1.2f), py = y + 0.5f - gy / gl * (d + 1.2f);
                    a = cbil(M.wfl, px, py); b = cbil(M.wce, px, py);
                }
            }
            int l = (int)(o4[4 * i + 3] * 256.0f);
            uint32_t m = fogmix(a, 128, b);
            M.pef[i] = fogmix(a, l, m);
            M.pec[i] = fogmix(b, l, m);
        }
    // 5. Schranken: in der Zelle ist u >= kleinstes d · (kleinstes bzw. bei d < 0 größtes 1/rh) -> p höchstens
    //    p(u_min); Boden höchstens max F + max rv · p, Decke mindestens min C − max rv · p
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++) {
            int id[4] = {y * w + x, y * w + ((x + 1) & (w - 1)), ((y + 1) & (h - 1)) * w + x, ((y + 1) & (h - 1)) * w + ((x + 1) & (w - 1))};
            float fmx = 0, cmn = 255, dmn = 1e9f, imn = 1e9f, imx = 0, rvx = 0;
            for (int j = 0; j < 4; j++) {
                const float *o = o4 + 4 * id[j];
                float f = (float)(M.fl[0][id[j]] >> 24), c = (float)(M.ce[0][id[j]] >> 24);
                if (f > fmx) fmx = f;
                if (c < cmn) cmn = c;
                if (o[0] < dmn) dmn = o[0];
                if (o[1] < imn) imn = o[1];
                if (o[1] > imx) imx = o[1];
                if (o[2] > rvx) rvx = o[2];
            }
            float umin = dmn >= 0 ? dmn * imn : dmn * imx;
            float pmax = umin < 1 ? plut(PL, umin) : 0;
            int fb = (int)ceilf(fmx + rvx * pmax + 0.5f), cb = (int)floorf(cmn - rvx * pmax - 0.5f);
            uint8_t *o = M.pbd + 4 * (y * w + x);
            o[0] = (uint8_t)(fb > 255 ? 255 : fb);
            o[1] = (uint8_t)(cb < 0 ? 0 : cb);
            float gx = sd[y * w + ((x + 1) & (w - 1))] - sd[y * w + ((x - 1) & (w - 1))];
            float gy = sd[((y + 1) & (h - 1)) * w + x] - sd[((y - 1) & (h - 1)) * w + x];
            float gl = sqrtf(gx * gx + gy * gy);
            gl = gl > 1e-4f ? 127.0f / gl : 0;
            o[2] = (uint8_t)(int8_t)(int)(gx * gl); o[3] = (uint8_t)(int8_t)(int)(gy * gl);
        }
    // packen (die Rundung wird beim Zeichnen bilinear daraus gelesen)
    for (int i = 0; i < n; i++) {
        const float *o = o4 + 4 * i;
        int ir = (int)(o[1] * 4096.0f + 0.5f), rv = (int)(o[2] * 2.0f + 0.5f), la = (int)(o[3] * 255.0f + 0.5f);
        M.prf[i] = (uint32_t)(ir > 65535 ? 65535 : ir) | (uint32_t)(rv > 255 ? 255 : rv) << 16 | (uint32_t)(la > 255 ? 255 : la) << 24;
    }
    free(thk); free(rho); free(o4);
    return true;
}

int vox_map_w(void) { return M.w; }
int vox_map_h(void) { return M.h; }

static inline uint32_t at(const uint32_t *lay, int x, int y) { return lay[(y & (M.h - 1)) * M.w + (x & (M.w - 1))]; }

void vox_height(float x, float y, float *fz, float *cz) {
    *fz = 0; *cz = 1e9f;
    if (!M.w) return;
    float fx = floorf(x - 0.5f), fy = floorf(y - 0.5f);
    float tx = x - 0.5f - fx, ty = y - 0.5f - fy;
    int ix = (int)fx, iy = (int)fy;
    float h00 = (float)(at(M.fl[0], ix, iy) >> 24), h10 = (float)(at(M.fl[0], ix + 1, iy) >> 24);
    float h01 = (float)(at(M.fl[0], ix, iy + 1) >> 24), h11 = (float)(at(M.fl[0], ix + 1, iy + 1) >> 24);
    *fz = ((h00 * (1 - tx) + h10 * tx) * (1 - ty) + (h01 * (1 - tx) + h11 * tx) * ty) * M.hscale;
    if (M.ce[0]) {
        uint32_t c[4] = {at(M.ce[0], ix, iy) >> 24, at(M.ce[0], ix + 1, iy) >> 24, at(M.ce[0], ix, iy + 1) >> 24, at(M.ce[0], ix + 1, iy + 1) >> 24};
        // offen nur, wenn alle vier offen sind; offene Nachbarn zählen als sehr hoch
        if (c[0] == 255 && c[1] == 255 && c[2] == 255 && c[3] == 255) return;
        float v[4];
        for (int i = 0; i < 4; i++) v[i] = c[i] == 255 ? 400.0f : (float)c[i];
        *cz = ((v[0] * (1 - tx) + v[1] * tx) * (1 - ty) + (v[2] * (1 - tx) + v[3] * tx) * ty) * M.hscale;
    }
    // Rundung (vox_profile): Boden steigt, Decke sinkt zur Wand hin
    if (M.prf && *cz < 1e8f) {
        prof_pt q;
        prof_at(x, y, &q);
        if (q.u < 1) {
            float r = q.rv * plut(PL, q.u) * M.hscale;
            *fz += r; *cz -= r;
            if (*cz < *fz) *fz = *cz = (*fz + *cz) * 0.5f;
        }
    }
    // senkrechte Wand: dahinter ist massiver Fels (Boden = Decke), passend zur gezeichneten Kontur
    if (M.sdf && sdf_at(x, y) < 0) *fz = *cz = (*fz + *cz) * 0.5f;
}

// Abstand zur Wand (Texel) an (x, y) in Höhe z (Welteinheiten), mit Relief; z < -1e8: nur die Kontur
float vox_wall_dist(float x, float y, float z) {
    if (!M.sdf) return 1e9f;
    float s = sdf_at(x, y);
    if (M.prf && z > -1e8f && s < M.rmax) {
        // Rundung: in Höhe z liegt die Fläche dort, wo der Boden (bzw. die Decke) z erreicht – um u·Radius
        // vor der Kontur. Unter dem Rundungsbeginn ist es der Rand der Rundung, dazwischen die Kontur.
        prof_pt g;
        prof_at_h(x, y, &g);
        if (g.rv > 0.01f) {
            float fx = floorf(x - 0.5f), fy = floorf(y - 0.5f), tx = x - 0.5f - fx, ty = y - 0.5f - fy;
            int ix = (int)fx, iy = (int)fy;
            float F = ((float)(at(M.fl[0], ix, iy) >> 24) * (1 - tx) + (float)(at(M.fl[0], ix + 1, iy) >> 24) * tx) * (1 - ty) +
                      ((float)(at(M.fl[0], ix, iy + 1) >> 24) * (1 - tx) + (float)(at(M.fl[0], ix + 1, iy + 1) >> 24) * tx) * ty;
            float Cb = ((float)(at(M.ce[0], ix, iy) >> 24) * (1 - tx) + (float)(at(M.ce[0], ix + 1, iy) >> 24) * tx) * (1 - ty) +
                       ((float)(at(M.ce[0], ix, iy + 1) >> 24) * (1 - tx) + (float)(at(M.ce[0], ix + 1, iy + 1) >> 24) * tx) * ty;
            float zl = z / M.hscale, q = (zl - F < Cb - zl ? zl - F : Cb - zl) / g.rv;
            if (q < 1) s -= plut(PL, q > 0 ? q : 0) / g.irh;   // u zum Anteil q (Involution), mal Radius
        }
        return s;
    }
    if (M.wamp <= 0 || z < -1e8f || s > M.wamp + 1) return s;
    float gx = sdf_at(x + 0.5f, y) - sdf_at(x - 0.5f, y), gy = sdf_at(x, y + 0.5f) - sdf_at(x, y - 0.5f);
    float g2 = gx * gx + gy * gy, w = g2 > 1e-8f ? gx * gx / g2 : 0.5f;
    float hb = z / M.hscale;
    return s - (w * dmap(M.wd[0], M.h, y, hb) + (1 - w) * dmap(M.wd[1], M.w, x, hb));
}

void vox_tint(float x, float y, float r, uint32_t rgb, int amount, bool ceil) {
    vg_dirty |= VG_MAP;
    uint32_t **lay = ceil ? M.ce : M.fl;
    if (!M.w || !lay[0] || r <= 0) return;
    int x0 = (int)floorf(x - r), x1 = (int)ceilf(x + r), y0 = (int)floorf(y - r), y1 = (int)ceilf(y + r);
    for (int yy = y0; yy <= y1; yy++)
        for (int xx = x0; xx <= x1; xx++) {
            float d = sqrtf((xx + 0.5f - x) * (xx + 0.5f - x) + (yy + 0.5f - y) * (yy + 0.5f - y)) / r;
            if (d >= 1) continue;
            int a = (int)(amount * (1 - d * d));
            uint32_t *p = &(!ceil && M.bed ? M.bed : lay[0])[(yy & (M.h - 1)) * M.w + (xx & (M.w - 1))];   // Wasser: das Bett
            uint32_t c = *p & 0xFFFFFF;
            // Helligkeit des Originals behalten (Schattierung der Karte), Farbton zur Zielfarbe
            int lum = (int)((c >> 16 & 255) * 3 + (c >> 8 & 255) * 5 + (c & 255) * 2) / 10;
            uint32_t t = scale_rgb(rgb, 96 + lum * 160 / 255);
            *p = (*p & 0xFF000000u) | fogmix(c, clampi(a, 0, 256), t);
        }
    if (!ceil && M.bed) water_rect(x0, y0, x1 - x0 + 1 < M.w ? x1 - x0 + 1 : M.w, y1 - y0 + 1 < M.h ? y1 - y0 + 1 : M.h);   // Wasser
    int wrapx0 = x0 & (M.w - 1), wrapy0 = y0 & (M.h - 1);
    // Mips neu (bei Überlauf über den Kartenrand einfach die ganze Karte)
    bool whole = wrapx0 + (x1 - x0) >= M.w || wrapy0 + (y1 - y0) >= M.h;
    for (int l = 1; l < M.levels; l++)
        if (whole) build_mip(lay, l, ceil, 0, 0, M.w - 1, M.h - 1);
        else build_mip(lay, l, ceil, wrapx0, wrapy0, wrapx0 + (x1 - x0) + 1, wrapy0 + (y1 - y0) + 1);
}

// --- Modelle ----------------------------------------------------------------------------
// Register und Lesen der Modelle: dg_g3d.c (ein Register für vox, ray, m7, road und 2D)
bool vox_mesh(int id, const float *xyz, int nv, const int *idx, const uint32_t *col, const uint8_t *flags, int nf) {
    return id >= 0 && id < VOX_MAX_MESH && g3d_mesh_set(id, xyz, nv, idx, col, flags, nf, NULL, NULL);
}

float vox_mesh_radius(int id) { return id >= 0 && id < VOX_MAX_MESH ? g3d_mesh_radius(id) : 0; }

void vox_model(const vox_inst *m) {
    if (n_inst < VOX_MAX_INST && m->mesh >= 0 && m->mesh < VOX_MAX_MESH && g3d_mesh_get(m->mesh)) INST[n_inst++] = *m;
}

void vox_sprite_add(const vox_sprite *s) {
    if (n_spr < VOX_MAX_SPR && s->img && s->img->px) SPR[n_spr++] = *s;
}


// Abstand auf der (wiederholten) Karte
static inline float wrapd(float d, int n) {
    if (!n) return d;
    float h = n * 0.5f;
    if (d >= h || d < -h) d -= floorf((d + h) / n) * n;
    return d;
}

static inline void to_cam(float wx, float wy, float wz, float *f, float *r, float *u) {
    float dx = C.nowrap ? wx - C.rx : wrapd(wx - C.x, M.w), dy = C.nowrap ? wy - C.ry : wrapd(wy - C.y, M.h);
    *f = dx * C.ca + dy * C.sa;
    *r = -dx * C.sa + dy * C.ca;
    *u = wz - C.z;
}

typedef struct { float x, y, z; } sv;

static inline sv project(float f, float r, float u) {
    sv p;
    float k = C.focal / f;
    p.x = C.cx + r * k;
    p.y = C.hz + (p.x - C.cx) * C.roll - u * k;
    p.z = f;
    return p;
}

// --- Props und Streu (vox_props, vox_scatter) ------------------------------------------------------
// Wie bei Outcast: Was das Höhenfeld nicht gut kann, sind Polygone. Bäume, Häuschen, Grubenholz stehen als
// Modelle in einer Props-Karte (Rotkanal = Art 1..255, ein Pixel = ein Objekt); die Engine hält sie in einem
// Raster und reicht pro Bild nur die im Sichtkegel weiter, die nächsten zuerst (Budget). Kleine Hügelchen in der
// Höhenkarte waren dafür kein Ersatz: Ihre Kuppen fielen zwischen die Tiefenscheiben und sprangen beim Fliegen.
// Streu (Blumen, Büsche) braucht keine Liste: Auf einem festen Weltraster entscheidet ein Hash pro Zelle gegen die
// Dichtekarte, ob und welches Sprite dort steht – so steht jede Blume bei jedem Bild an derselben Stelle.
typedef struct { float x, y, z, yaw, scale, sy, sz; uint8_t kind; } vox_prop;
#define PROP_CELL 16
static vox_prop *PROPS;
static int n_props, prop_gw, prop_gh, *prop_start;   // Raster: Zelle k hat PROPS[prop_start[k] .. prop_start[k + 1])
static vox_prop_kind PKIND[256];
static float prop_dist = 120.0f;
static int prop_budget = 120;

static inline uint32_t hash32(uint32_t x) {
    x ^= x >> 16; x *= 0x7feb352dU; x ^= x >> 15; x *= 0x846ca68bU; x ^= x >> 16;
    return x;
}

int vox_props(const dg_image *map, const vox_prop_kind *kinds, float dist, int budget) {
    free(PROPS); free(prop_start);
    PROPS = NULL; prop_start = NULL; n_props = 0;
    memset(PKIND, 0, sizeof PKIND);
    if (!map || !map->px || !M.w) return 0;
    for (int k = 1; k < 256; k++) PKIND[k] = kinds[k];
    prop_dist = dist > 10 ? dist : 120.0f;
    prop_budget = budget > 0 ? budget : 120;
    // Props-Karte auf die Kartengröße beziehen (darf kleiner/größer sein)
    const float sx = (float)M.w / map->w, sy_ = (float)M.h / map->h;
    int n = 0;
    for (int i = 0; i < map->w * map->h; i++) n += PKIND[map->px[i] >> 16 & 255].mesh > 0;
    prop_gw = (M.w + PROP_CELL - 1) / PROP_CELL; prop_gh = (M.h + PROP_CELL - 1) / PROP_CELL;
    PROPS = malloc(sizeof(vox_prop) * (size_t)(n ? n : 1));
    prop_start = calloc((size_t)(prop_gw * prop_gh + 1), sizeof(int));
    vox_prop *tmp = malloc(sizeof(vox_prop) * (size_t)(n ? n : 1));
    int *cell = malloc(sizeof(int) * (size_t)(n ? n : 1));
    if (!PROPS || !prop_start || !tmp || !cell) { free(tmp); free(cell); free(PROPS); free(prop_start); PROPS = NULL; prop_start = NULL; return 0; }
    int m = 0;
    for (int y = 0; y < map->h; y++)
        for (int x = 0; x < map->w; x++) {
            int kind = map->px[y * map->w + x] >> 16 & 255;
            const vox_prop_kind *K = &PKIND[kind];
            if (K->mesh <= 0) continue;
            const uint32_t h = hash32((uint32_t)(y * 7919 + x) * 2654435761u + (uint32_t)kind);
            if (K->nalt > 0) {   // Variante je Standort (fest, aus dem Hash)
                const int a = K->alt[hash32(h ^ 0x9E3779B9u) % (uint32_t)K->nalt];
                if (a > 0 && PKIND[a].mesh > 0) { kind = a; K = &PKIND[kind]; }
            }
            // Lage innerhalb des Pixels leicht verstreut, Drehung und Größe aus dem Hash: kein Raster sichtbar
            float px = (x + 0.25f + 0.5f * (float)(h & 255) / 255.0f) * sx;
            float py = (y + 0.25f + 0.5f * (float)(h >> 8 & 255) / 255.0f) * sy_;
            float fz, cz;
            vox_height(px, py, &fz, &cz);
            float sc = K->scale * (1.0f + K->jitter * ((float)(h >> 16 & 255) / 127.5f - 1.0f));
            float yaw = K->yaw_free ? (float)(h >> 24) * (6.2831853f / 256.0f) : K->yaw, sy = 0, sz = 0;
            if (K->stretch) {   // Rahmen: genau an der Pixelmitte, quer zum Gang, so breit und hoch wie der Gang
                const uint32_t c = map->px[y * map->w + x];
                px = (x + 0.5f) * sx; py = (y + 0.5f) * sy_;
                vox_height(px, py, &fz, &cz);
                yaw = (float)(c >> 8 & 255) * (6.2831853f / 256.0f);
                sy = (float)(c & 255) * 0.125f * sx;
                sz = (cz < 1e8f ? cz - fz : 8.0f);
                sc = 1.0f;
            }
            tmp[m] = (vox_prop){px, py, (K->ceil ? cz : fz) + K->dz * sc, yaw, sc, sy, sz, (uint8_t)kind};
            const int cx = (int)(px / PROP_CELL) % prop_gw, cy = (int)(py / PROP_CELL) % prop_gh;
            cell[m] = cy * prop_gw + cx;
            prop_start[cell[m] + 1]++;
            m++;
        }
    for (int k = 0; k < prop_gw * prop_gh; k++) prop_start[k + 1] += prop_start[k];
    int *fill = calloc((size_t)(prop_gw * prop_gh), sizeof(int));
    for (int i = 0; i < m && fill; i++) PROPS[prop_start[cell[i]] + fill[cell[i]]++] = tmp[i];
    free(fill); free(tmp); free(cell);
    n_props = m;
    return m;
}

// Treffer mit einem Prop (Zylinder aus Modellradius · Größe · hit, Höhe wie der Radius): für die Spiel-Kollision
bool vox_prop_hit(float x, float y, float z, float r, float *hx, float *hy) {
    if (!n_props) return false;
    const int cx0 = (int)floorf((x - 24.0f) / PROP_CELL), cy0 = (int)floorf((y - 24.0f) / PROP_CELL);
    for (int cy = cy0; cy <= cy0 + 3; cy++)
        for (int cx = cx0; cx <= cx0 + 3; cx++) {
            const int k = ((cy % prop_gh + prop_gh) % prop_gh) * prop_gw + (cx % prop_gw + prop_gw) % prop_gw;
            for (int j = prop_start[k]; j < prop_start[k + 1]; j++) {
                const vox_prop *p = &PROPS[j];
                const vox_prop_kind *K = &PKIND[p->kind];
                const float pr = g3d_mesh_radius(K->mesh) * p->scale * K->hit;
                if (pr <= 0) continue;
                const float dx = wrapd(x - p->x, M.w), dy = wrapd(y - p->y, M.h);
                if (dx * dx + dy * dy > (pr + r) * (pr + r) || z > p->z + pr * 1.6f + r || z < p->z - pr - r) continue;
                if (hx) { *hx = p->x; *hy = p->y; }
                return true;
            }
        }
    return false;
}

static vox_part PARTS[VOX_MAX_PARTS];
static int n_parts;
void vox_parts_clear(void) { n_parts = 0; }
int vox_parts_add(const vox_part *p) {
    if (n_parts >= VOX_MAX_PARTS || !p->img || !p->img->px) return -1;
    PARTS[n_parts] = *p;
    return n_parts++;
}

// Dynamische Qualität (Geräteprofil [render] voxtarget, z. B. RG35XX Pro): wird vox zu langsam, wächst k (1 … 1,6):
// Ferne gröber abgetastet (detail · k; die Schritte bleiben am Weltraster, nur die Oktavgrenzen rücken – kein Kriechen)
// und Laub-Teile/Baum-Stufen gelten als k-mal so weit entfernt (stufenlos gerastert). Mit Luft sinkt k langsam auf 1.
static struct { float k; double avg; bool on; } DQ = {1.0f, 0, false};

// Sprite-Teile eines Props (Laub): im Modellraum gedreht und skaliert, Tönung · Tageslicht
static void parts_queue(const vox_prop_kind *K, float x, float y, float z, float yaw, float sc, float d2) {
    d2 *= DQ.k * DQ.k;
    int p0 = K->part0, n = K->nparts;
    float keep = 1.0f, grow = 1.0f;
    if (K->partfar > K->partlod && d2 > K->partlod * K->partlod) {
        // stufenlos: Anteil der Teile sinkt mit der Entfernung, die übrigen wachsen (gleiche Deckung ~ Anzahl · Größe²)
        float t = (sqrtf(d2) - K->partlod) / (K->partfar - K->partlod);
        t = t > 1 ? 1 : t;
        const float mn = K->partmin > 0.05f ? K->partmin : 0.05f;
        keep = 1.0f - t * (1.0f - mn);
        grow = powf(keep, -0.45f);
    } else if (K->nfparts > 0 && d2 > K->partlod * K->partlod) { p0 = K->fpart0; n = K->nfparts; }
    if (n <= 0) return;
    const float nk = (float)n * keep;
    const int full = (int)nk;
    const int last_a = (int)((nk - (float)full) * 255.0f);   // das Grenzteil wird gerastert ein-/ausgeblendet
    const float ca = cosf(yaw), sa = sinf(yaw);
    for (int k = 0; k < n && p0 + k < n_parts && n_spr < VOX_MAX_SPR; k++) {
        if (k > full || (k == full && last_a < 8)) break;
        const vox_part *q = &PARTS[p0 + k];
        vox_sprite s = {q->img, x + (q->x * ca - q->y * sa) * sc, y + (q->x * sa + q->y * ca) * sc, z + q->z * sc, q->size * sc * grow,
                        k == full ? last_a : 255, false, false, q->flip,
                        C.tint != 0xFFFFFF ? mul_rgb(q->tint ? q->tint : 0xFFFFFF, C.tint) : q->tint, true};
        SPR[n_spr++] = s;
    }
}

typedef struct { float d2; int i; } prop_cand;
static int cmp_near(const void *a, const void *b) {
    float da = ((const prop_cand *)a)->d2, db = ((const prop_cand *)b)->d2;
    return da < db ? -1 : da > db;
}
// Conservative projected sphere. Reject off-screen props before spending the
// model budget (especially important when flying high or looking down).
static bool prop_on_screen(float f, float r, float u, float rad) {
    if (f <= rad + NEAR) return true;
    const float vy = r * C.roll - u;
    const float vr = rad * (1.0f + fabsf(C.roll)), lo = vy - vr, hi = vy + vr;
    const float ylo = C.hz + lo * C.focal / (lo >= 0 ? f + rad : f - rad);
    const float yhi = C.hz + hi * C.focal / (hi >= 0 ? f - rad : f + rad);
    return yhi + 2.0f >= C.y0 && ylo - 2.0f < C.y1;
}
// pro Bild: Props im Sichtkegel als Modelle einreihen (die nächsten zuerst, höchstens prop_budget)
static void props_queue(void) {
    if (!n_props) return;
    static prop_cand cand[4096];
    int n = 0;
    const float D = prop_dist, thb = C.cx / C.focal * 1.05f + 0.02f;
    const bool wrap = !C.nowrap;
    const float camx = wrap ? C.x : C.rx, camy = wrap ? C.y : C.ry;
    const int c0x = (int)floorf((camx - D) / PROP_CELL), c0y = (int)floorf((camy - D) / PROP_CELL);
    int c1x = (int)floorf((camx + D) / PROP_CELL), c1y = (int)floorf((camy + D) / PROP_CELL);
    // A range wider than half the repeating map must not enqueue copies of
    // the same tree and let those copies consume the nearest-object budget.
    if (wrap && c1x - c0x >= prop_gw) c1x = c0x + prop_gw - 1;
    if (wrap && c1y - c0y >= prop_gh) c1y = c0y + prop_gh - 1;
    for (int cy = c0y; cy <= c1y; cy++) {
        if (!wrap && (cy < 0 || cy >= prop_gh)) continue;
        for (int cx = c0x; cx <= c1x; cx++) {
            if (!wrap && (cx < 0 || cx >= prop_gw)) continue;
            // ganze Zelle hinter der Kamera oder seitlich draußen?
            const float mx = wrap ? wrapd((cx + 0.5f) * PROP_CELL - camx, M.w) : (cx + 0.5f) * PROP_CELL - camx;
            const float my = wrap ? wrapd((cy + 0.5f) * PROP_CELL - camy, M.h) : (cy + 0.5f) * PROP_CELL - camy;
            const float cf = mx * C.ca + my * C.sa, cr = -mx * C.sa + my * C.ca, cell_r = PROP_CELL * 0.75f + 12.0f;
            if (cf < -cell_r || cf > D + cell_r || fabsf(cr) > (cf > 0 ? cf : 0) * thb + cell_r) continue;
            const int k = ((cy % prop_gh + prop_gh) % prop_gh) * prop_gw + (cx % prop_gw + prop_gw) % prop_gw;
            for (int j = prop_start[k]; j < prop_start[k + 1] && n < 4096; j++) {
                const vox_prop *p = &PROPS[j];
                const float rad = g3d_mesh_radius(PKIND[p->kind].mesh) * p->scale * (p->sz > p->sy ? (p->sz > 1 ? p->sz : 1) : (p->sy > 1 ? p->sy : 1));
                const float dx = wrap ? wrapd(p->x - camx, M.w) : p->x - camx;
                const float dy = wrap ? wrapd(p->y - camy, M.h) : p->y - camy;
                const float f = dx * C.ca + dy * C.sa, r = -dx * C.sa + dy * C.ca;
                if (f < NEAR - rad || f > D + rad || fabsf(r) > (f > 0 ? f : 0) * thb + rad) continue;
                if (!prop_on_screen(f, r, p->z - C.z, rad)) continue;
                const float d2 = dx * dx + dy * dy;
                if (PKIND[p->kind].fade > 0 && d2 >= D * D) continue;
                cand[n++] = (prop_cand){d2, j};
            }
        }
    }
    if (n > prop_budget) { qsort(cand, (size_t)n, sizeof cand[0], cmp_near); n = prop_budget; }
    for (int c = 0; c < n; c++) {
        const vox_prop *p = &PROPS[cand[c].i];
        const vox_prop_kind *K = &PKIND[p->kind];
        const bool distant = cand[c].d2 * DQ.k * DQ.k > K->lod * K->lod;
        const int mesh = K->far > 0 && distant ? K->far : K->mesh;
        vox_inst m = {mesh, wrap ? camx + wrapd(p->x - camx, M.w) : p->x,
                      wrap ? camy + wrapd(p->y - camy, M.h) : p->y, p->z, p->yaw, 0, 0, p->scale,
                      0xFFFFFF, 0, false, distant ? 0 : K->shadow, 0, p->sy, p->sz};
        if (K->fade > 0) {
            const float begin = K->fade < D ? D - K->fade : 0;
            if (cand[c].d2 > begin * begin)
                m.alpha_inv = (uint8_t)clampi((int)(255.0f * (cand[c].d2 - begin * begin) / (D * D - begin * begin)), 0, 255);
        }
        vox_model(&m);
        if (K->nparts > 0) parts_queue(K, m.x, m.y, m.z, p->yaw, p->scale, cand[c].d2);
    }
}

// Streu-Ebenen: Maske (Dichte 0..255 im gewählten Kanal), Zellgröße, Sichtweite, bis zu 8 Sprites
static vox_scatter_layer SCAT[VOX_MAX_SCATTER];
static int n_scat;
void vox_scatter_clear(void) { n_scat = 0; }
bool vox_scatter_add(const vox_scatter_layer *s) {
    if (n_scat >= VOX_MAX_SCATTER || (s->mask && !s->mask->px) || (!s->mask && !s->mats) || s->n_img <= 0) return false;   // ohne Maske: nur mit mats
    SCAT[n_scat++] = *s;
    return true;
}
static void scatter_queue(void) {
    for (int li = 0; li < n_scat; li++) {
        const vox_scatter_layer *S = &SCAT[li];
        const float cs = S->cell > 0.25f ? S->cell : 2.0f, thb = C.cx / C.focal * 1.05f;
        const float D = DQ.k > 1.0f ? S->dist / sqrtf(DQ.k) : S->dist;   // dynamische Qualität: Streu-Radius mit weichem Rand kürzer
        if (D <= 0) continue;
        const bool wrap = !C.nowrap;
        const float camx = wrap ? C.x : C.rx, camy = wrap ? C.y : C.ry;
        // Fit the grid to the repeating map, so a cell has one permanent hash
        // and position on either side of the seam, including non-divisor cells.
        const int gw = (int)ceilf(M.w / cs), gh = (int)ceilf(M.h / cs);
        const float sx = M.w / (float)gw, sy = M.h / (float)gh;
        const int shift = S->channel == 0 ? 16 : S->channel == 1 ? 8 : 0;
        const float mx = S->mask ? (float)S->mask->w / M.w : 0, my = S->mask ? (float)S->mask->h / M.h : 0;
        const int c0x = (int)floorf((camx - D) / sx), c0y = (int)floorf((camy - D) / sy);
        int c1x = (int)floorf((camx + D) / sx), c1y = (int)floorf((camy + D) / sy);
        if (wrap && c1x - c0x >= gw) c1x = c0x + gw - 1;
        if (wrap && c1y - c0y >= gh) c1y = c0y + gh - 1;
        const float fade2 = D * D * 0.49f, ifade = 1.0f / (D * D - fade2);
        const float near = S->near > 0 ? S->near : 0;
        const float in_end = near + cs * 2.0f, near2 = near * near;
        const float ifade_in = 1.0f / (in_end * in_end - near2);
        for (int cy = c0y; cy <= c1y; cy++) {
            if (!wrap && (cy < 0 || cy >= gh)) continue;
            int hy = cy % gh; if (hy < 0) hy += gh;
            const float wy = (hy + 0.5f) * sy;
            const float dy = wrap ? wrapd(wy - camy, M.h) : wy - camy;
            for (int cx = c0x; cx <= c1x; cx++) {
                if (!wrap && (cx < 0 || cx >= gw)) continue;
                int hx = cx % gw; if (hx < 0) hx += gw;
                const float wx = (hx + 0.5f) * sx;
                const float dx = wrap ? wrapd(wx - camx, M.w) : wx - camx;
                const float f = dx * C.ca + dy * C.sa;
                if (f < NEAR - cs || f > D + cs) continue;
                const float r = -dx * C.sa + dy * C.ca;
                if (fabsf(r) > f * thb + cs) continue;
                const int ux = (int)((float)((int)floorf(wx) & (M.w - 1)) * mx), uy = (int)((float)((int)floorf(wy) & (M.h - 1)) * my);
                const int dens = S->mask ? (int)(S->mask->px[uy * S->mask->w + ux] >> shift & 255) * S->density >> 8 : S->density;   // ohne Maske: gleichmäßig
                const uint32_t h = hash32((uint32_t)hx * 73856093u ^ (uint32_t)hy * 19349663u ^ S->seed);
                if ((int)(h & 255) >= dens) continue;
                const float jx = dx + ((float)(h >> 8 & 255) / 255.0f - 0.5f) * sx * 0.8f;
                const float jy = dy + ((float)(h >> 16 & 255) / 255.0f - 0.5f) * sy * 0.8f;
                const float d2 = jx * jx + jy * jy, sf = jx * C.ca + jy * C.sa;
                if (d2 > D * D || d2 < near2 || sf < NEAR) continue;
                const float px = camx + jx, py = camy + jy;
                if (S->mats) {   // nur auf passendem Material (Blumen nicht auf Fels und Schnee)
                    const int mt = vox_material_at((int)floorf(px), (int)floorf(py));
                    if (mt < 0 || !(S->mats >> mt & 1)) continue;
                }
                float fz, cz;
                vox_height(px, py, &fz, &cz);
                if (fz < S->zmin || (S->zmax > 0 && fz > S->zmax)) continue;
                const float size = S->size * (0.8f + 0.4f * (float)(h >> 24 & 15) / 15.0f);
                // Radial squared-distance fades stay unchanged when turning.
                // No square root, allocation or per-frame random state.
                float alpha = d2 > fade2 ? 255.0f * (D * D - d2) * ifade : 255.0f;
                if (near > 0 && d2 < in_end * in_end) alpha *= (d2 - near2) * ifade_in;
                vox_sprite sp = {S->img[(h >> 28) % (uint32_t)S->n_img], px, py, fz + size * 0.5f - S->sink * size, size,
                                 (int)alpha, false, false, (h >> 27 & 1) != 0, 0, true};   // gerastert ein-/ausblenden (Pixel-Look)
                if (sp.alpha <= 8) continue;
                const float k = C.focal / sf, sr = -jx * C.sa + jy * C.ca;
                const float sh = size * k, sw = sh * sp.img->w / sp.img->h;
                const float screenx = C.cx + sr * k, screeny = C.hz + sr * k * C.roll - (sp.z - C.z) * k;
                if (sh < 0.5f || screenx + sw * 0.5f < 0 || screenx - sw * 0.5f >= FW ||
                    screeny + sh * 0.5f < C.y0 || screeny - sh * 0.5f >= C.y1) continue;
                if (n_spr >= VOX_MAX_SPR - 64) return;
                vox_sprite_add(&sp);
            }
        }
    }
}

// --- Punktlichter (vox_light_add): Schiffslampe, Schüsse, Gegner, Explosionen ---------------------
// Licht wird dort gerechnet, wo ohnehin Farben entstehen: im Gelände an den beiden Enden jedes Verlaufs (span,
// gilt für Boden, Decke, Rundungen und Wände; dazwischen interpoliert der Verlauf), bei Modellen pro Fläche
// mit Ausrichtung zur Lampe. Das kostet einen Bruchteil eines Bildraum-Durchlaufs (auf dem Miyoo gemessen
// wäre der pro Pixel ~8 ms gewesen). Halb multiplikativ (die Farbe leuchtet auf), halb additiv (auch fast
// schwarzer Fels bekommt Licht), weich gesättigt; der Nebel schluckt das Licht mit. Die Liste gilt für ein Bild.
#define VOX_MAX_LIGHT 24
typedef struct { float x, y, z, r; uint32_t col; int amt; } vox_lamp;
static vox_lamp LIT[VOX_MAX_LIGHT];
static int n_lit;
void vox_light_add(float x, float y, float z, float r, uint32_t rgb, int amount) {
    if (n_lit < VOX_MAX_LIGHT && r > 0.5f && amount > 0)
        LIT[n_lit++] = (vox_lamp){x, y, z, r, rgb & 0xFFFFFF, amount > 512 ? 512 : amount};
}
// fürs laufende Bild vorbereitet (light_prep): Ort im Kartenrahmen der Abtastpunkte (wx, wy relativ zu C.x/C.y
// ungewickelt), im Kameraraum (Modelle), 1/R², Farbe·Stärke
typedef struct { float x, y, z, f, r, u, ir2; int cr, cg, cb; } lit_pt;
static lit_pt LP[VOX_MAX_LIGHT];
static int n_lp;
static float lp_zmax;   // keine Lampe reicht weiter als diese Kameratiefe
static void light_prep(void) {
    n_lp = 0; lp_zmax = 0;
    for (int k = 0; k < n_lit; k++) {
        const vox_lamp *L = &LIT[k];
        lit_pt *p = &LP[n_lp];
        to_cam(L->x, L->y, L->z, &p->f, &p->r, &p->u);
        if (p->f + L->r < NEAR || p->f - L->r > C.dist) continue;
        p->x = C.x + wrapd(L->x - C.x, M.w); p->y = C.y + wrapd(L->y - C.y, M.h); p->z = L->z;
        p->ir2 = 1.0f / (L->r * L->r);
        p->cr = (int)(L->col >> 16 & 255) * L->amt; p->cg = (int)(L->col >> 8 & 255) * L->amt; p->cb = (int)(L->col & 255) * L->amt;
        if (p->f + L->r > lp_zmax) lp_zmax = p->f + L->r;
        n_lp++;
    }
    n_lit = 0;
}
// Farbe c um die Summe der Lichtanteile kr, kg, kb (Lichtfarbe·Stärke·Abfall, 0..255·512) aufhellen
static inline uint32_t light_apply(uint32_t c, int kr, int kg, int kb) {
    int r = (int)(c >> 16 & 255), g = (int)(c >> 8 & 255), b = (int)(c & 255);
    r += ((r * (kr >> 8) >> 8) + (kr >> 10)) * (288 - r) >> 8;
    g += ((g * (kg >> 8) >> 8) + (kg >> 10)) * (288 - g) >> 8;
    b += ((b * (kb >> 8) >> 8) + (kb >> 10)) * (288 - b) >> 8;
    return (c & 0xFF000000u) | (uint32_t)(r > 255 ? 255 : r) << 16 | (uint32_t)(g > 255 ? 255 : g) << 8 | (uint32_t)(b > 255 ? 255 : b);
}
// Geländepunkt (Kartenort 16.16, Welthöhe 16.16, Kameratiefe z)
static __attribute__((noinline)) uint32_t light_at(uint32_t c, int32_t wx, int32_t wy, int32_t wh, float z) {
    const float x = (float)wx * (1.0f / 65536.0f), y = (float)wy * (1.0f / 65536.0f), h = (float)wh * (1.0f / 65536.0f);
    int kr = 0, kg = 0, kb = 0;
    for (int k = 0; k < n_lp; k++) {
        const lit_pt *p = &LP[k];
        const float dx = x - p->x, dy = y - p->y, dz = h - p->z;
        const float q = (dx * dx + dy * dy + dz * dz) * p->ir2;
        if (q >= 1.0f) continue;
        const int w = (int)((1.0f - q) * (1.0f - q) * 256.0f);
        kr += p->cr * w >> 8; kg += p->cg * w >> 8; kb += p->cb * w >> 8;
    }
    if (!(kr | kg | kb)) return c;
    const int fo = 256 - fog_of(z);
    return light_apply(c, kr * fo >> 8, kg * fo >> 8, kb * fo >> 8);
}

// >>> g3d-draw: Modelle rastert dg_g3d.c (ein Rasterer und ein Licht-Modell für vox, ray, m7, road und 2D, bytegleich mit
// dem früheren Rasterer an dieser Stelle). vox liefert nur die Kamera dieses Bildes und den Ausschnitt je Kern.
// Bereich, in den Modelle und ihre Schatten zeichnen: pro Kern eine Bildhälfte (Spalten, draw_models)
static _Thread_local int RY0, RY1, RX0, RX1;
static g3d_cam VCAM;
static g3d_lamp VLAMP[VOX_MAX_LIGHT];

// Kamera, Licht, Nebel und Ziel dieses Bildes für g3d (vor dem Zeichnen der Modelle; FB/FW = Zwischenpuffer beim Rollen)
static void vcam_setup(void) {
    g3d_cam *g = &VCAM;
    memset(g, 0, sizeof *g);
    g->kind = G3D_VOX;
    g->cx = C.cx; g->hz = C.hz; g->focal = C.focal; g->roll = C.roll; g->cone = C.cx / C.focal;
    g->near = NEAR; g->far = C.dist;
    g->ox = C.x; g->oy = C.y; g->oz = C.z;
    g->ax[0] = C.ca; g->ax[1] = -C.sa; g->ay[0] = C.sa; g->ay[1] = C.ca; g->az[2] = 1;
    g->zk = ZQ;
    g->fogstart = C.fogstart; g->fogk = C.fogk; g->fogmax256 = 256.0f; g->fog = C.fog; g->fogc = C.fogc; g->fogcn = FW;
    g->daylight = C.tint;
    g->lit = true;
    g->sunx = C.sunx; g->suny = C.suny; g->sunz = C.sunz;
    g->ambient = C.ambient; g->rim = C.rim; g->spec = C.spec;
    for (int i = 0; i < 3; i++) { g->hs[i] = C.hs[i]; g->hg[i] = C.hg[i]; }
    for (int i = 0; i < n_lp; i++) VLAMP[i] = (g3d_lamp){LP[i].f, LP[i].r, LP[i].u, LP[i].ir2, LP[i].cr, LP[i].cg, LP[i].cb};
    g->lamps = VLAMP; g->nlamps = n_lp;
    g->fb = FB; g->zb = ZB; g->stride = FW; g->y0 = C.y0; g->y1 = C.y1;
}

static void draw_inst(const vox_inst *in) {
    float f0, r0, u0;
    to_cam(in->x, in->y, in->z, &f0, &r0, &u0);   // Mittelpunkt einmal über den Kartenrand gewickelt
    const g3d_inst g = {in->mesh, 0, 0, 0, in->yaw, in->pitch, in->roll, in->scale, in->sx, in->sy, in->sz, in->tint, in->tintamt,
                        255 - in->alpha_inv, 0, in->bright, in->look, 0};
    const g3d_target t = {FB, ZB, NULL, 0, FW, RX0, RX1, RY0, RY1};
    g3d_draw_at(&VCAM, &t, &g, f0, r0, u0);
}
// <<< g3d-draw

// Schatten eines Modells auf dem Gelände (vor den Modellen gezeichnet, im Z-Puffer steht nur Gelände):
// Jeder Pixel im Umkreis wird aus seiner Tiefe in die Welt zurückgerechnet. Liegt der Punkt in der
// Scheibe unter dem Modell, wird er abgedunkelt – der Schatten legt sich so über Hügel und Kanten,
// statt als flaches Bild in der Luft zu stehen. Je höher das Modell, desto größer und blasser.
#define SHADOW_MAXH 70.0f
static void draw_shadow(const vox_inst *in) {
    float g, cz;
    vox_height(in->x, in->y, &g, &cz);
    float h = in->z - g;
    if (h < -2.0f || h > SHADOW_MAXH) return;
    if (h < 0) h = 0;
    float R = g3d_mesh_radius(in->mesh) * in->scale * in->shadow * (0.8f + h * (0.6f / SHADOW_MAXH));
    if (R < 0.2f) return;
    float f0, r0, u0;
    to_cam(in->x, in->y, g, &f0, &r0, &u0);
    if (f0 < NEAR + R || f0 - R > C.dist) return;
    float k = C.focal / (f0 - R);
    float cx = C.cx + r0 * C.focal / f0, cy = C.hz + (cx - C.cx) * C.roll - u0 * C.focal / f0;
    float rs = R * k * 1.2f + 1.0f;
    int x0 = clampi((int)(cx - rs), RX0, RX1), x1 = clampi((int)(cx + rs) + 1, RX0, RX1);
    int y0 = clampi((int)(cy - rs), RY0, RY1), y1 = clampi((int)(cy + rs) + 1, RY0, RY1);
    // Stärke: nah am Boden kräftig, oben blass; Nebel frisst den Schatten mit
    float str = 0.52f * (1.0f - h / SHADOW_MAXH);
    str *= (256 - fog_of(f0)) * (1.0f / 256.0f);
    if (str < 0.02f) return;
    const float ir2 = 1.0f / (R * R), inv_focal = 1.0f / C.focal, band = R * 1.5f + 1.0f;
    for (int y = y0; y < y1; y++) {
        uint32_t *d = FB + y * FW;
        const uint16_t *zb = ZB + y * FW;
        for (int x = x0; x < x1; x++) {
            if (zb[x] == 0xFFFF) continue;
            float f = zb[x] * (1.0f / ZQ);
            float sx = x + 0.5f - C.cx;
            float r = sx * f * inv_focal, u = (C.hz + sx * C.roll - (y + 0.5f)) * f * inv_focal;
            float du = u - u0;
            if (du > band || du < -band) continue;
            float df = f - f0, dr = r - r0;
            float q = (df * df + dr * dr) * ir2;
            if (q >= 1.0f) continue;
            float w = 1.0f - q;
            int a = (int)(str * w * w * (3.0f - 2.0f * w) * 256.0f);   // weicher Rand
            uint32_t c = d[x];
            int rr = (int)(c >> 16 & 255), gg = (int)(c >> 8 & 255), bb = (int)(c & 255);
            // kühl abdunkeln (Rot am stärksten), damit der Schatten nicht grau-schmutzig wirkt
            rr -= rr * a * 150 >> 16; gg -= gg * a * 135 >> 16; bb -= bb * a * 95 >> 16;
            d[x] = (uint32_t)rr << 16 | (uint32_t)gg << 8 | (uint32_t)bb;
        }
    }
}

// Tiefenkanten: Pixel, an die ein deutlich näherer Nachbar grenzt, liegen direkt hinter einer
// Silhouette (Hügelkante, Bergrücken vor dem Himmel, Modellumriss). Sie werden zur Tintenfarbe
// gezogen -> 1 Pixel Umriss wie in Pixelart, im Nebel entsprechend blasser. Farbe ändert sich,
// Tiefe nicht; darum geht es ohne Zwischenpuffer in zwei Hälften parallel.
typedef struct { int y0, y1; } vox_rows;

// Laterne (lamp > 0): Gelände und Modelle nahe der Kamera werden in der Lampenfarbe aufgehellt,
// quadratisch abfallend bis lamprange – in Höhlen wirft Filibusters Schiff so Licht auf die Wände.
static uint16_t LAMP[1024];   // Aufhellung (1/256) über 0..lamprange in 1024 Stufen
static int lamp_amt = -1, lamp_rng = -1;
// Ziel der Nachbearbeitung: Bildschirm (Standard) oder – bei halber 3D-Auflösung – der kleine Zwischenpuffer vor dem Verdoppeln
// (ein Viertel der Pixel). AW = halbe Breite für die AO-Stufe.
static uint32_t *PFB = dg_fb_main;
static int PW = DG_W, PH = DG_H, AW = DG_W / 2;
static void lamp_setup(void) {
    if (C.lamp == lamp_amt && (int)C.lamprange == lamp_rng) return;
    lamp_amt = C.lamp; lamp_rng = (int)C.lamprange;
    for (int i = 0; i < 1024; i++) {
        float z = i * (C.lamprange / 1023.0f);
        float t = 1.0f - z / C.lamprange;
        LAMP[i] = (uint16_t)(C.lamp * t * t);
    }
}
// Farbabstimmung des 3D-Bildes (vor Sprites und HUD): Sättigung um die Helligkeit herum, sanfte
// S-Kurve für Kontrast (Tabelle pro Kanalwert) und Vignette (Zeilen- mal Spaltenfaktor).
static uint8_t GLUT[256];
static uint16_t VROW[DG_H], VCOL[DG_W];
static int g_contrast = -1, g_vign = -1, g_vw, g_vh;
static void grade_setup(int contrast, int vign) {
    if (contrast != g_contrast) {
        g_contrast = contrast;
        float k = contrast * (1.0f / 256.0f);
        for (int i = 0; i < 256; i++) {
            float x = i * (1.0f / 255.0f);
            float sc = x * x * (3.0f - 2.0f * x);           // S-Kurve
            float y = x + (sc - x) * k * 1.6f;
            GLUT[i] = (uint8_t)clampi((int)(y * 255.0f + 0.5f), 0, 255);
        }
    }
    if (vign != g_vign || g_vw != PW || g_vh != PH) {
        g_vign = vign; g_vw = PW; g_vh = PH;
        float k = vign * (1.0f / 256.0f);
        for (int x = 0; x < PW; x++) { float u = (x + 0.5f) / PW * 2 - 1; VCOL[x] = (uint16_t)(256 * (1 - k * 0.55f * u * u * u * u)); }
        for (int y = 0; y < PH; y++) { float v = (y + 0.5f) / PH * 2 - 1; VROW[y] = (uint16_t)(256 * (1 - k * 0.75f * v * v * v * v)); }
    }
}
// Tiefen-Umgebungsverdeckung ("unsharp masking the depth buffer", Luft/Colditz/Deussen 2006):
// Die Tiefe wird halb aufgelöst weichgezeichnet. Liegt ein Pixel deutlich hinter seiner Umgebung
// (hinter einer Hügelkante, in einer Mulde, unter einem Modell), wird er sanft abgedunkelt – jede
// Silhouette bekommt einen weichen Schattensaum, die Ebenen staffeln sich.
#define AO_W (DG_W / 2)
#define AO_H (DG_H / 2)
#define AO_R 5                       // Radius des Kastenfilters (halbe Auflösung)
static uint16_t AOZ[AO_H * AO_W], AOT[AO_H * AO_W], AOD[AO_H * AO_W];
static uint8_t AOK[AO_H * AO_W];     // Abdunklung je halbem Pixel (0..255), vorab berechnet
// pro Tiefenstufe (Z-Puffer >> 6, also 2 Welteinheiten): Nebel 0..256 und 2^22 / Tiefe – spart im
// Nachbearbeitungsdurchlauf Division und Gleitkomma pro Pixel
static uint16_t ZFOG[1024];
static uint32_t ZINV[1024];
static void ztab_setup(void) {
    for (int i = 0; i < 1024; i++) {
        float z = (i * 64 + 32) * (1.0f / ZQ);
        ZFOG[i] = (uint16_t)fog_of(z);
        ZINV[i] = (uint32_t)(4194304.0f / (i * 64 + 32));
    }
}
static void (*par_run)(vox_job job, void *worker_arg, void *own_arg);   // siehe vox_set_parallel
// Stufe 1 (Zeilen aufgeteilt): 2×2 verkleinern (Himmel zählt als weit weg), waagrecht weichzeichnen
typedef struct { int a0, a1, hy0, hy1; } ao_part;
static void ao_rows(void *arg) {
    const ao_part *p = arg;
    const int rcp = 65536 / (2 * AO_R + 1);
    for (int y = p->a0; y < p->a1; y++) {
        const uint16_t *a = ZB + (2 * y) * PW, *b = 2 * y + 1 < PH ? a + PW : a;
        uint16_t *s = AOD + y * AW, *d = AOZ + y * AW;
        for (int x = 0; x < AW; x++) s[x] = (uint16_t)((a[2 * x] + a[2 * x + 1] + b[2 * x] + b[2 * x + 1] + 2) >> 2);
        // gleitende Summe, Rand wiederholt
        int sum = s[0] * (AO_R + 1);
        for (int k = 1; k <= AO_R; k++) sum += s[k];
        for (int x = 0; x < AW; x++) {
            d[x] = (uint16_t)(sum * rcp >> 16);
            sum += s[x + AO_R + 1 < AW ? x + AO_R + 1 : AW - 1] - s[x - AO_R > 0 ? x - AO_R : 0];
        }
    }
}
// Stufe 2 (Spalten aufgeteilt, zeilenweise mit laufenden Spaltensummen): senkrecht weichzeichnen und
// die Abdunklung je halbem Pixel bestimmen
static void ao_cols(void *arg) {
    const ao_part *p = arg;
    const int rcp = 65536 / (2 * AO_R + 1), hy0 = p->hy0, hy1 = p->hy1, ao = C.ao;
    int sum[AW];
    for (int x = p->a0; x < p->a1; x++) {
        int v = AOZ[hy0 * AW + x] * (AO_R + 1);
        for (int k = 1; k <= AO_R; k++) v += AOZ[(hy0 + k < hy1 ? hy0 + k : hy1 - 1) * AW + x];
        sum[x] = v;
    }
    for (int y = hy0; y < hy1; y++) {
        const uint16_t *zin = AOZ + (y + AO_R + 1 < hy1 ? y + AO_R + 1 : hy1 - 1) * AW;
        const uint16_t *zout = AOZ + (y - AO_R > hy0 ? y - AO_R : hy0) * AW;
        const uint16_t *zc = AOD + y * AW;
        uint16_t *t = AOT + y * AW;
        uint8_t *kk = AOK + y * AW;
        for (int x = p->a0; x < p->a1; x++) {
            int zb = sum[x] * rcp >> 16, z = zc[x];
            t[x] = (uint16_t)zb;
            // relativer Abstand hinter der Umgebung, gedeckelt; im Nebel blasser
            int k = 0;
            if (zb < z && z < 0xFFFF) {
                int rel = (int)((uint32_t)(z - zb) * ZINV[z >> 6] >> 14);   // 0..256
                k = ao * (rel > 64 ? 64 : rel) >> 7;                         // bis ao / 2
                k = k * (256 - ZFOG[z >> 6]) >> 8;
            }
            kk[x] = (uint8_t)(k > 255 ? 255 : k);
            sum[x] += zin[x] - zout[x];
        }
    }
}
static void ao_prepare(int y0, int y1) {
    const int hy0 = y0 / 2, hy1 = (y1 + 1) / 2;
    ao_part ra = {hy0, hy1, hy0, hy1}, rb = ra;
    if (par_run) { ra.a1 = rb.a0 = (hy0 + hy1) / 2; par_run(ao_rows, &rb, &ra); }
    else ao_rows(&ra);
    ao_part ca = {0, AW, hy0, hy1}, cb = ca;
    if (par_run) { ca.a1 = cb.a0 = AW / 2; par_run(ao_cols, &cb, &ca); }
    else ao_cols(&ca);
}

// Ein Durchlauf über das fertige Gelände-/Modellbild (vor den Sprites): Laterne, Tiefenkanten,
// Farbabstimmung – jeder Pixel wird nur einmal gelesen und geschrieben.
static void post_rows(void *arg);
static void post_strip(int k, void *ctx) {
    const vox_rows *r = ctx;
    vox_rows b = {r->y0 + k * (r->y1 - r->y0) / 8, r->y0 + (k + 1) * (r->y1 - r->y0) / 8};
    if (b.y0 < b.y1) post_rows(&b);
}
static void post_rows(void *arg) {
    const vox_rows *rw = arg;
    const int amt = C.outline;
    const uint32_t ink = C.ink;
    const int lamp = C.lamp;
    const int lr = (int)(C.lamprange * ZQ), lk = lr > 0 ? (1023 << 12) / lr : 0;
    const int lcr = (int)(C.lampcol >> 16 & 255), lcg = (int)(C.lampcol >> 8 & 255), lcb = (int)(C.lampcol & 255);
    const int sat = C.sat, grade = C.grade, ao = C.ao;
    for (int y = rw->y0; y < rw->y1; y++) {
        const uint16_t *az = AOT + (y >> 1) * AW;
        const uint8_t *ak = AOK + (y >> 1) * AW;
        uint32_t *d = PFB + y * PW;
        const uint16_t *z = ZB + y * PW;
        const uint16_t *zu = y > C.y0 ? z - PW : z, *zd = y + 1 < C.y1 ? z + PW : z;
        const int vr = VROW[y];
        for (int x = 0; x < PW; x++) {
            int zp = z[x];
            // erst nur aus der Tiefe entscheiden, was dieser Pixel braucht; Farbe nur anfassen, wenn nötig
            int kl = lamp && zp < lr ? LAMP[(zp * lk) >> 12] : 0;
            // Verdeckung nur, wer selbst hinter der Umgebung liegt (sprungfrei: die Bedingung wechselt
            // fast pixelweise und würde sonst ständig falsch vorhergesagt)
            int ka = ao ? ak[x >> 1] & -(int)(az[x >> 1] < zp) : 0;
            int ke = 0;
            if (amt) {
                // nächster Nachbar (kleinste Tiefe) der vier; deutlich näher = < 80 % der eigenen
                // Tiefe und mindestens 1,5 Welteinheiten davor
                int zn = zu[x];
                if (zd[x] < zn) zn = zd[x];
                if (x > 0 && z[x - 1] < zn) zn = z[x - 1];
                if (x + 1 < PW && z[x + 1] < zn) zn = z[x + 1];
                if (zn * 5 < zp * 4 && zp - zn >= (int)(1.5f * ZQ)) ke = amt * (256 - ZFOG[zn >> 6]) >> 8;
            }
            if (!(kl | ka | ke | grade)) continue;
            uint32_t c = d[x];
            int r = (int)(c >> 16 & 255), g = (int)(c >> 8 & 255), b = (int)(c & 255);
            if (kl) {
                r += r * lcr * kl >> 16; g += g * lcg * kl >> 16; b += b * lcb * kl >> 16;
                if (r > 255) r = 255;
                if (g > 255) g = 255;
                if (b > 255) b = 255;
            }
            if (ka) { r -= r * ka >> 8; g -= g * ka >> 8; b -= b * (ka * 3 >> 2) >> 8; }   // leicht kühl
            if (ke) {
                int ia = 256 - ke;
                r = (r * ia + (int)(ink >> 16 & 255) * ke) >> 8;
                g = (g * ia + (int)(ink >> 8 & 255) * ke) >> 8;
                b = (b * ia + (int)(ink & 255) * ke) >> 8;
            }
            if (grade) {
                if (sat != 256) {
                    int l = (r * 77 + g * 150 + b * 29) >> 8;
                    r = l + ((r - l) * sat >> 8); g = l + ((g - l) * sat >> 8); b = l + ((b - l) * sat >> 8);
                    r = r < 0 ? 0 : r > 255 ? 255 : r; g = g < 0 ? 0 : g > 255 ? 255 : g; b = b < 0 ? 0 : b > 255 ? 255 : b;
                }
                int v = vr * VCOL[x] >> 8;   // Kontrast-Tabelle und Vignette in einem Schritt
                r = GLUT[r] * v >> 8; g = GLUT[g] * v >> 8; b = GLUT[b] * v >> 8;
            }
            d[x] = (uint32_t)r << 16 | (uint32_t)g << 8 | (uint32_t)b;
        }
    }
}

// --- Sprites ----------------------------------------------------------------------------
typedef struct { float depth; int i; } order;
static int cmp_far_first(const void *a, const void *b) {
    float da = ((const order *)a)->depth, db = ((const order *)b)->depth;
    return da < db ? 1 : da > db ? -1 : 0;
}

// Stark verkleinerte Sprites: vorgefilterte halbe/viertel/… Fassungen (2×2-Mittel, nach Alpha gewichtet), einmal
// erzeugt und pro Bild zwischengespeichert (wie dg_m7.c). Punktweise verkleinert liest ein ferner Glow nur jeden
// n-ten Pixel und funkelt beim Bewegen.
#define SPR_MIPS 4
typedef struct { const dg_image *src; const uint32_t *px0; int n; dg_image lv[SPR_MIPS]; } spr_mips;
#define SMIP_N 1024   // Plätze im Mip-Speicher (Laub, Blumen, Partikel: viele Bilder – wenig Verdrängung)
static spr_mips SMIP[SMIP_N];
static int smip_evict;   // Verdrängungen im Mip-Speicher (paralleles Zeichnen nur, wenn im Vorlauf keine passiert)

static void spr_mips_free(void) {
    for (int i = 0; i < SMIP_N; i++) {
        for (int j = 0; j < SMIP[i].n; j++) free(SMIP[i].lv[j].px);
        memset(&SMIP[i], 0, sizeof SMIP[i]);
    }
}

static const dg_image *spr_level(const dg_image *img, int l) {
    spr_mips *e = &SMIP[(((uintptr_t)img >> 4) ^ ((uintptr_t)img >> 14) ^ ((uintptr_t)img >> 24)) & (SMIP_N - 1)];
    if (e->src != img || e->px0 != img->px) {   // anderes Bild auf dem Platz (oder neu geladen)
        if (e->src) smip_evict++;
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

static _Thread_local int SPX0 = 0, SPX1 = 1 << 30;   // Spaltenausschnitt dieses Threads (paralleles Zeichnen in Streifen)
// Mip-Stufe eines Sprites (mehr als 1,5 Bildpixel je Bildschirmpixel: vorgefilterte Fassung; Größe auf dem Schirm bleibt)
static const dg_image *spr_pick(const vox_sprite *s, float f) {
    const float sh = s->size * C.focal / f;
    float ratio = s->img->h / sh;
    int l = 0;
    while (ratio > 1.5f && l < SPR_MIPS) { ratio *= 0.5f; l++; }
    return l ? spr_level(s->img, l) : s->img;
}
static void draw_sprite(const vox_sprite *s, float f, float r, float u, const dg_image *lvl) {
    const dg_image *img = s->img;
    float k = C.focal / f;
    float sh = s->size * k, sw = sh * img->w / img->h;
    if (sh < 0.5f || sh >= 140) return;  // direkt vor der Kamera: weglassen statt bildschirmfüllend
    img = lvl ? lvl : spr_pick(s, f);
    float cx = C.cx + r * k;
    float cy = C.hz + (cx - C.cx) * C.roll - u * k;
    float left = cx - sw * 0.5f, top = cy - sh * 0.5f;
    int x0 = clampi((int)ceilf(left - 0.5f), SPX0 > 0 ? SPX0 : 0, FW), x1 = clampi((int)ceilf(left + sw - 0.5f), 0, SPX1 < FW ? SPX1 : FW);
    int y0 = clampi((int)ceilf(top - 0.5f), C.y0, C.y1), y1 = clampi((int)ceilf(top + sh - 0.5f), C.y0, C.y1);
    if (x0 >= x1 || y0 >= y1) return;
    int zq = (int)(f * ZQ);
    if (zq > 65535) return;
    int fog = s->bright ? 0 : fog_of(f);
    uint32_t fogcol = fog_at(cx);
    int ga = clampi(s->alpha, 0, 255);
    ga += ga >> 7;
    // Ab 60 Pixeln Höhe weich ausblenden: kleine Partikel würden sonst als grobe Klötze das Bild
    // zustellen und bei 140 Pixeln schlagartig verschwinden
    if (sh > 60) ga = (int)(ga * (140 - sh) * (1.0f / 80.0f));
    if (ga <= 0) return;
    float du = img->w / sw, dv = img->h / sh;
    if (s->add && (du < 0.8f || img != s->img)) {
        // Leuchtende Partikel stark vergrößert: bilinear statt nächster Nachbar, sonst werden aus
        // 5×5-Funken grobe Klötze. Farbe vormultipliziert mit Alpha gemischt (kein dunkler Saum).
        // Stark verkleinert ebenso (auf der vorgefilterten Fassung): sonst springt der ferne Glow beim
        // Drehen zwischen ihren wenigen groben Texeln.
        int gf = fog ? ga * (256 - fog) >> 8 : ga;
        for (int y = y0; y < y1; y++) {
            float fv = (y + 0.5f - top) * dv - 0.5f;
            if (fv < 0) fv = 0;
            if (fv > img->h - 1) fv = (float)(img->h - 1);
            int v0 = (int)fv, v1 = v0 + 1 < img->h ? v0 + 1 : v0, ty = (int)((fv - v0) * 256.0f);
            const uint32_t *s0 = img->px + v0 * img->w, *s1 = img->px + v1 * img->w;
            uint32_t *d = FB + y * FW;
            const uint16_t *zb = ZB + y * FW;
            for (int x = x0; x < x1; x++) {
                if (zq >= zb[x]) continue;
                float fu = (x + 0.5f - left) * du - 0.5f;
                if (fu < 0) fu = 0;
                if (fu > img->w - 1) fu = (float)(img->w - 1);
                int u0 = (int)fu, u1 = u0 + 1 < img->w ? u0 + 1 : u0, tx = (int)((fu - u0) * 256.0f);
                if (s->flip) { u0 = img->w - 1 - u0; u1 = img->w - 1 - u1; }
                uint32_t q[4] = {s0[u0], s0[u1], s1[u0], s1[u1]};
                int w4[4] = {(256 - tx) * (256 - ty), tx * (256 - ty), (256 - tx) * ty, tx * ty};
                int rr = 0, gg = 0, bb = 0;
                for (int j = 0; j < 4; j++) {
                    int a = (int)(q[j] >> 24) * w4[j] >> 8;   // Alpha · Gewicht (0..65280)
                    rr += (int)(q[j] >> 16 & 255) * a >> 8; gg += (int)(q[j] >> 8 & 255) * a >> 8; bb += (int)(q[j] & 255) * a >> 8;
                }
                if (!(rr | gg | bb)) continue;
                uint32_t o = d[x];
                // rr.. = Farbe·Alpha in 1/256 -> mit Gesamtdeckkraft gf addieren
                uint32_t r2 = (o >> 16 & 255) + ((uint32_t)rr * gf >> 16), g2 = (o >> 8 & 255) + ((uint32_t)gg * gf >> 16), b2 = (o & 255) + ((uint32_t)bb * gf >> 16);
                d[x] = (r2 > 255 ? 255 : r2) << 16 | (g2 > 255 ? 255 : g2) << 8 | (b2 > 255 ? 255 : b2);
            }
        }
        return;
    }
    for (int y = y0; y < y1; y++) {
        int tv = clampi((int)((y + 0.5f - top) * dv), 0, img->h - 1);
        const uint32_t *src = img->px + tv * img->w;
        uint32_t *d = FB + y * FW;
        const uint16_t *zb = ZB + y * FW;
        for (int x = x0; x < x1; x++) {
            if (zq >= zb[x]) continue;
            int tu = clampi((int)((x + 0.5f - left) * du), 0, img->w - 1);
            if (s->flip) tu = img->w - 1 - tu;
            uint32_t t = src[tu];
            uint32_t a = t >> 24;
            if (!a) continue;
            int aa = (int)(a + (a >> 7)) * ga >> 8;
            if (s->dither && aa < 256) {   // Pixel-Raster statt Mischung (fest am Bildschirm, Bayer 4×4)
                static const uint8_t BY[16] = {0, 8, 2, 10, 12, 4, 14, 6, 3, 11, 1, 9, 15, 7, 13, 5};
                if (aa <= BY[(y & 3) << 2 | (x & 3)] * 16 + 8) continue;
                aa = 256;
            }
            uint32_t c = t & 0xFFFFFF;
            if (s->tint) c = mul_rgb(c, s->tint);   // Laub: Schattierung des Teils · Tageslicht
            if (fog) c = fogmix(c, fog, fogcol);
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

#define SPR_STRIPS 8
typedef struct { const order *ord; int n; float (*cf)[3]; const dg_image **lv; } spr_job;
static void spr_strip(int k, void *ctx) {
    const spr_job *J = ctx;
    SPX0 = k * FW / SPR_STRIPS; SPX1 = (k + 1) * FW / SPR_STRIPS;
    for (int j = 0; j < J->n; j++) {
        const int i = J->ord[j].i;
        draw_sprite(&SPR[i], J->cf[i][0], J->cf[i][1], J->cf[i][2], J->lv[i]);
    }
    SPX0 = 0; SPX1 = 1 << 30;
}

static void flush_sprites(void) {
    static order ord[VOX_MAX_SPR];
    static float cf[VOX_MAX_SPR][3];
    int n = 0;
    for (int i = 0; i < n_spr; i++) {
        float f, r, u;
        to_cam(SPR[i].x, SPR[i].y, SPR[i].z, &f, &r, &u);
        if (f < NEAR || f > C.dist) continue;
        cf[i][0] = f; cf[i][1] = r; cf[i][2] = u;
        ord[n].depth = f; ord[n].i = i; n++;
    }
    qsort(ord, (size_t)n, sizeof ord[0], cmp_far_first);
    // Viele Sprites (Laub, Blumen) und mehrere Kerne: Mip-Stufen vorab wählen, dann in senkrechten Streifen parallel zeichnen –
    // jeder Streifen zeichnet alle Sprites in derselben Reihenfolge (fern -> nah), nur in seinen Spalten: bytegleich zum Einzelkern.
    // Verdrängt der Vorlauf Mips (gemeinsamer Speicher), lieber nacheinander.
    if (n >= 48 && dg_par_threads() > 1) {
        static const dg_image *lv[VOX_MAX_SPR];
        const int ev = smip_evict;
        for (int j = 0; j < n; j++) { const int i = ord[j].i; lv[i] = spr_pick(&SPR[i], cf[i][0]); }
        if (ev == smip_evict) {
            spr_job J = {ord, n, cf, lv};
            dg_par_for(SPR_STRIPS, spr_strip, &J);
            n_spr = 0;
            return;
        }
    }
    for (int j = 0; j < n; j++) {
        int i = ord[j].i;
        draw_sprite(&SPR[i], cf[i][0], cf[i][1], cf[i][2], NULL);
    }
    n_spr = 0;
}

bool vox_project(float x, float y, float z, float *sx, float *sy, float *scale, float *depth) {
    if (!C.valid) return false;
    float f, r, u;
    to_cam(x, y, z, &f, &r, &u);
    if (f < 0.05f) return false;
    sv p = project(f, r, u);
    if (C.rot) {  // Puffer -> Bildschirm (gedreht)
        const float k = VH > 1 ? (float)VH : 1.0f;   // Puffer in halber Auflösung: Bildschirm = k · Puffer
        float bx = p.x - C.bcx, by = p.y - C.bcy;
        p.x = C.scx + (C.rc * bx - C.rs * by) * k;
        p.y = C.scy + (C.rs * bx + C.rc * by) * k;
        *sx = p.x; *sy = p.y; *scale = C.focal / f * k; *depth = f;
        return true;
    }
    *sx = p.x; *sy = p.y; *scale = C.focal / f; *depth = f;
    return true;
}

// --- Wandtexturen (Material) ---------------------------------------------------------------------------------------------
// Das Problem: Voxel Space zeichnet jeden Kartentexel als senkrechtes Stück. An einer Klippe liegen Ober- und Unterkante
// in der Karte ein, zwei Texel auseinander, die Bildspalte zieht deren Farbe über Dutzende Zeilen – Schlieren. Ab einer
// gewissen Steilheit reicht die Karte also nicht mehr für die Fläche, die gemalt werden muss.
// Lösung: Jeder Texel hat ein Material (Karte oder automatisch: nächste Farbe einer Palette – braun = Erde, rosa = Zuckerfels
// …). Ist eine Spanne steil, tastet sie statt der gestreckten Farbe die kleine Kachel dieses Materials ab: u waagrecht
// entlang der Wand (x oder y nach der Wandrichtung, im Übergang pixelweise per Bayer-Raster in Weltkoordinaten gemischt),
// v = Welthöhe. Die Kachel wirkt relativ (Kachel / ihr Mittel, je Kanal) auf die schon beleuchtete und vernebelte Farbe der
// Spanne – Paletten, Tageslicht und Nebel bleiben, die Struktur kommt aus der Kachel. Zwischen flach und steil wird nach
// der Steigung der Spanne überblendet. Dazu: Lippe an der Oberkante (die Farbe von oben hängt ein paar Texel über, darunter
// eine Schattenkante), dunklerer Fuß. Nah nächster Texel (Pixelart), weiter weg vorgemittelte Stufen (kein Flimmern),
// ganz weit weg bleibt die normale Spanne.
// Kosten nur dort, wo eine Spanne steil ist; die Wandinfo je Texel (Material der nächsten Wand, Achse, Ober-/Unterkante)
// wird einmal vorberechnet (wt_ensure, nach jeder Kartenänderung beim nächsten Bild mit walltex; vox_patch nur im Rechteck).
#define WT_BITS 6
#define WT_N (1 << WT_BITS)            // Kachel 64²
#define WT_LV (WT_BITS + 1)            // Stufen 64² … 1²
#define WT_S0 2.0f                     // kleinste Steigung (Höhe/Weite) einer Spanne mit Kachel (~63°; je Material WT_MP)
#define WT_STEEP 2.0f                  // Kartentexel gilt als Wand (Material der Wand für die Nachbarschaft)
#define WT_R 2                         // Nachbarschaft der Wandinfo (Texel)
// Kacheln als Rip-Map: Stufe (a, b) = über 2^a Texel waagrecht (u) und 2^b senkrecht (v) gemittelt, (64 >> a) × (64 >> b).
// Bei streifendem Blick wird nur entlang u gemittelt – die waagrechten Schichten bleiben scharf statt zu senkrechten Schlieren.
static uint32_t *WTT[VOX_MAT_MAX];                    // eigene Kacheln: alle Stufen hintereinander, Modulation 0x00RRGGBB (128 = 1)
static const uint32_t *WTL[VOX_MAT_MAX][WT_LV][WT_LV];   // je Material die benutzte Kachel (eigene oder Ersatz), je Stufe u, v
static uint8_t *WTT8[VOX_MAT_MAX];                     // dieselbe Kachel nur als Helligkeit (Qualität 0: schneller, kleiner)
static const uint8_t *WTL8[VOX_MAT_MAX][WT_LV][WT_LV];
static int wt_rip_off(int a, int b) {   // Lage der Stufe (a, b) in WTT
    int o = 0;
    for (int i = 0; i < WT_LV; i++)
        for (int j = 0; j < WT_LV; j++) {
            if (i == a && j == b) return o;
            o += (WT_N >> i) * (WT_N >> j);
        }
    return o;
}
static int wt_dsh = 2;                                 // log2 Kacheltexel je Welteinheit
static int wt_lip = 256, wt_foot = 256;
static uint32_t WTPAL[VOX_MAT_MAX][12];
static int WTPN[VOX_MAT_MAX], wt_pal_set;              // wt_pal_set: Bitmaske eigener Paletten
static uint8_t *WTLUT;                                 // 15-Bit-Farbe -> Material (0xFF = noch nicht berechnet)
// je Material: Steigung, ab der die Kachel einsetzt (S0) und voll ist (S1), und ihr größter Anteil (1/256). Die Schwellen sind
// für alle gleich (sonst schaltete die Kachel an jeder Materialgrenze je Bildspalte hart um); Gras ist nur schwach (ein Wiesenhang
// bleibt ein Wiesenhang), Schnee/Eis etwas schwächer. Der Anteil geht über eine weiche Karte (wstr) in die Spanne ein.
static const struct { float s0, s1; int k; } WT_MP[VOX_MAT_MAX] = {
    {2.0f, 4.0f, 256}, {2.0f, 4.0f, 80}, {2.0f, 4.0f, 256}, {2.0f, 4.0f, 256}, {2.0f, 4.0f, 256}, {2.0f, 4.0f, 210}, {2.0f, 4.0f, 210},
    {2.0f, 4.0f, 256}, {2.0f, 4.0f, 256}, {2.0f, 4.0f, 256}, {2.0f, 4.0f, 256}, {2.0f, 4.0f, 256}, {2.0f, 4.0f, 256}, {2.0f, 4.0f, 256},
    {2.0f, 4.0f, 256}, {2.0f, 4.0f, 256}};
// Weltverankerte Verzerrung (Periode 256 Welteinheiten, 16.16): v je u (Schichten wellen sich) und u je v (übereinander
// liegende Wiederholungen verrutschen) – bricht das regelmäßige Kachelraster ohne Nähte
static int32_t WT_WV[257], WT_WU[257];
static struct { int k; bool on; int32_t hfix; } WTR;  // dieses Bild: Stärke (1/256), an, Höhenbyte -> Welt 16.16
static struct { int n, fresh, age; int r[8][4]; } WTD;   // gesammelte Rechtecke nach vox_patch (wt_rect); fresh: neue seit dem letzten Bild
static bool wt_lipfoot = true;                // Lippe/Fuß je Wandtexel berechnen (nur ohne Oberflächen, siehe wt_frame)

static void wt_free(void) {
    free(M.mat); free(M.rmat); free(M.wi); free(M.wcol); free(M.ws0); free(M.wstr); free(M.smat); free(M.smatc);
    free(M.dec); free(M.dblk); M.dec = M.dblk = NULL;
    M.mat = M.rmat = NULL; M.wi = NULL; M.wcol = NULL; M.ws0 = M.wstr = NULL; M.smat = M.smatc = NULL;
    WTD.n = 0;
    for (int l = 0; l < VOX_MIPS; l++) { free(M.wcm[l]); M.wcm[l] = NULL; }
}

// Ersatzkette, wenn ein Material keine eigene Kachel hat
// (9 Blumen -> Gras, 10 Acker -> Erde, 11 Kies -> Fels)
static const uint8_t WT_ALT[VOX_MAT_MAX] = {0, VOX_MAT_EARTH, VOX_MAT_ROCK, 0, VOX_MAT_EARTH, VOX_MAT_ICE, VOX_MAT_SNOW, VOX_MAT_ROCK,
                                            VOX_MAT_EARTH, VOX_MAT_GRASS, VOX_MAT_EARTH, VOX_MAT_ROCK, VOX_MAT_ROCK, VOX_MAT_ROCK,
                                            VOX_MAT_ROCK, VOX_MAT_ROCK};
static void wt_warp_init(void) {
    if (WT_WV[256] | WT_WV[0] | WT_WU[3]) return;
    for (int i = 0; i <= 256; i++) {
        const double t = 6.283185307179586 * i / 256.0;
        WT_WV[i] = (int32_t)(65536.0 * (1.8 * sin(5 * t + 0.4) + 0.7 * sin(11 * t + 2.1) + 0.25 * sin(23 * t + 4.0)));
        WT_WU[i] = (int32_t)(65536.0 * (3.0 * sin(5 * t + 1.3) + 1.6 * sin(13 * t + 5.2) + 0.7 * sin(29 * t + 0.9)));
    }
    if (!(WT_WV[256] | WT_WV[0] | WT_WU[3])) WT_WU[3] = 1;   // Merker „berechnet“
}
static inline int32_t wt_warp(const int32_t *t, int32_t x) {
    const int i = (int)((uint32_t)x >> 16 & 255), f = (int)((uint32_t)x >> 8 & 255);
    return t[i] + (((t[i + 1] - t[i]) * f) >> 8);   // Schritt je Welteinheit < 0,5 · 65536: passt in 32 Bit
}
static void wt_links(void) {
    wt_warp_init();
    for (int id = 1; id < VOX_MAT_MAX; id++) {
        int u = id;
        for (int k = 0; k < 4 && u && !WTT[u]; k++) u = WT_ALT[u];
        if (u && !WTT[u]) u = 0;
        for (int a = 0; a < WT_LV; a++)
            for (int b = 0; b < WT_LV; b++) {
                const int o = wt_rip_off(a, b);
                WTL[id][a][b] = u ? WTT[u] + o : NULL;
                WTL8[id][a][b] = u ? WTT8[u] + o : NULL;
            }
    }
}

// Kachel -> Rip-Map der Modulation (je Kanal Kachel / ihr Mittel, 128 = 1) und dieselbe als Helligkeit. false = kein Speicher
static bool rip_make(const dg_image *img, float contrast, uint32_t **out, uint8_t **out8) {
    *out = NULL; *out8 = NULL;
    {
        const int tot = wt_rip_off(WT_LV, 0);   // (2·64 − 1)²
        float *f = malloc(sizeof(float) * 3 * WT_N * WT_N);
        uint32_t *T = malloc(sizeof(uint32_t) * (size_t)tot);
        uint8_t *T8 = malloc((size_t)tot);
        if (!f || !T || !T8) { free(f); free(T); free(T8); return false; }
        *out = T; *out8 = T8;
        // auf 64² (größere Bilder flächengemittelt, kleinere nächster Punkt), Mittel je Kanal,
        // Modulation = 1 + contrast·(Farbe/Mittel − 1)
        double mean[3] = {0, 0, 0};
        for (int y = 0; y < WT_N; y++)
            for (int x = 0; x < WT_N; x++) {
                const int sx0 = x * img->w / WT_N, sy0 = y * img->h / WT_N;
                int sx1 = (x + 1) * img->w / WT_N, sy1 = (y + 1) * img->h / WT_N;
                if (sx1 <= sx0) sx1 = sx0 + 1;
                if (sy1 <= sy0) sy1 = sy0 + 1;
                float acc[3] = {0, 0, 0};
                for (int sy = sy0; sy < sy1; sy++)
                    for (int sx = sx0; sx < sx1; sx++) {
                        const uint32_t c = img->px[sy * img->w + sx];
                        for (int ch = 0; ch < 3; ch++) acc[ch] += (float)(c >> (16 - 8 * ch) & 255);
                    }
                const float iw = 1.0f / (float)((sx1 - sx0) * (sy1 - sy0));
                for (int ch = 0; ch < 3; ch++) { float v = acc[ch] * iw; f[3 * (y * WT_N + x) + ch] = v; mean[ch] += v; }
            }
        if (contrast < 0) contrast = 0;
        if (contrast > 2) contrast = 2;
        for (int ch = 0; ch < 3; ch++) mean[ch] = mean[ch] / (WT_N * WT_N) + 4.0;   // +4: fast schwarze Kanäle nicht aufblasen
        for (int i = 0; i < WT_N * WT_N; i++)
            for (int ch = 0; ch < 3; ch++) {
                float m = 1.0f + contrast * (f[3 * i + ch] / (float)mean[ch] - 1.0f);
                if (m < 1.0f && contrast < 1.0f) m = 1.0f - (1.0f - m) * 0.75f;   // gedämpft: dunkle Konturen der Pixelart etwas weicher
                f[3 * i + ch] = m < 0 ? 0 : m > 1.99f ? 1.99f : m;
            }
        // Rip-Map: Stufe (a, b) = Mittel über 2^a × 2^b Texel
        for (int a = 0; a < WT_LV; a++)
            for (int b = 0; b < WT_LV; b++) {
                const int w = WT_N >> a, h = WT_N >> b, o = wt_rip_off(a, b);
                for (int y = 0; y < h; y++)
                    for (int x = 0; x < w; x++) {
                        float acc[3] = {0, 0, 0};
                        for (int j = 0; j < (1 << b); j++)
                            for (int k = 0; k < (1 << a); k++)
                                for (int ch = 0; ch < 3; ch++) acc[ch] += f[3 * (((y << b) + j) * WT_N + (x << a) + k) + ch];
                        const float iw = 1.0f / (float)(1 << (a + b));
                        const float rr = acc[0] * iw, gg = acc[1] * iw, bb = acc[2] * iw;
                        T[o + y * w + x] = (uint32_t)clampi((int)(rr * 128.0f + 0.5f), 0, 255) << 16 |
                                           (uint32_t)clampi((int)(gg * 128.0f + 0.5f), 0, 255) << 8 | (uint32_t)clampi((int)(bb * 128.0f + 0.5f), 0, 255);
                        T8[o + y * w + x] = (uint8_t)clampi((int)((rr * 0.30f + gg * 0.59f + bb * 0.11f) * 128.0f + 0.5f), 0, 255);
                    }
            }
        free(f);
    }
    return true;
}

bool vox_walltex_set(int id, const dg_image *img, float contrast) {
    vg_dirty |= VG_TILES;
    if (id <= 0 || id >= VOX_MAT_MAX) return false;
    free(WTT[id]); WTT[id] = NULL;
    free(WTT8[id]); WTT8[id] = NULL;
    bool ok = true;
    if (img && img->px && img->w > 0 && img->h > 0) ok = rip_make(img, contrast, &WTT[id], &WTT8[id]);
    wt_links();
    return ok;
}

// --- Oberflächen: Boden-Kacheln (Material überall) ---------------------------------------------------------------------------
// Dieselbe Rip-Map wie die Wandkacheln, nur von oben projiziert (u = x, v = y). Rip-Map statt Mip-Map, weil der Boden fast
// immer streifend gesehen wird: längs des Strahls deckt ein Pixel viele Texel, quer nur wenige – entlang der Kachelachsen
// wird getrennt gemittelt (anisotrop), sonst wäre jede Wiese ab ein paar Metern verwaschen.
static uint32_t *STT[VOX_MAT_MAX];
static uint8_t *STT8[VOX_MAT_MAX];
static const uint32_t *STL[VOX_MAT_MAX][WT_LV][WT_LV];   // je Material die benutzte Boden-Kachel (eigene oder Ersatz)
static const uint8_t *STL8[VOX_MAT_MAX][WT_LV][WT_LV];
static int st_dsh = 2;                                     // log2 Kacheltexel je Welteinheit
#ifndef SR_ZTOP0
#define SR_ZTOP0 8.0f    // Gerät: Boden-Kacheln nur ganz nah (gemessen: bis 14 kostete am Grashang +3 ms auf dem Miyoo)
#endif
static bool st_smooth;                                     // false (Standard): Pixel-Look – nächster Texel, auch ganz nah scharfe Klötzchen
// Wand-Kacheln nur als Helligkeit (ein Kanal statt drei): ihre Struktur steckt fast ganz in der Helligkeit, die Farbe kommt aus der
// Karte – Wände füllen in Höhlen drei Viertel des Bildes, so sind sie gut ein Drittel billiger
#ifndef ST_SIDELUM
#define ST_SIDELUM 1
#endif
static const bool st_sidelum = ST_SIDELUM;
static struct { int k; bool on; float zmax, lt0, lt1, ztop; } SR;   // dieses Bild: Stärke (1/256), an, Sichtweite und Ausblendstufen
static void st_links(void) {
    for (int id = 1; id < VOX_MAT_MAX; id++) {
        int u = id;
        for (int k = 0; k < 4 && u && !STT[u]; k++) u = WT_ALT[u];
        if (u && !STT[u]) u = 0;
        for (int a = 0; a < WT_LV; a++)
            for (int b = 0; b < WT_LV; b++) {
                const int o = wt_rip_off(a, b);
                STL[id][a][b] = u ? STT[u] + o : NULL;
                STL8[id][a][b] = u ? STT8[u] + o : NULL;
            }
    }
}
bool vox_surftex_set(int id, const dg_image *img, float contrast) {
    vg_dirty |= VG_TILES;
    if (id <= 0 || id >= VOX_MAT_MAX) return false;
    free(STT[id]); STT[id] = NULL;
    free(STT8[id]); STT8[id] = NULL;
    bool ok = true;
    if (img && img->px && img->w > 0 && img->h > 0) ok = rip_make(img, contrast, &STT[id], &STT8[id]);
    st_links();
    return ok;
}
void vox_surftex_filter(bool smooth) { st_smooth = smooth; }
void vox_surftex_opts(int tpu) {
    int s = 0;
    while (s < 4 && (2 << s) <= tpu) s++;
    st_dsh = tpu >= 1 ? s : 2;
}

void vox_walltex_opts(int tpu, float lip, float foot) {
    int s = 0;
    while (s < 4 && (2 << s) <= tpu) s++;
    wt_dsh = tpu >= 1 ? s : 2;
    wt_lip = (int)((lip < 0 ? 0 : lip > 2 ? 2 : lip) * 256.0f);
    wt_foot = (int)((foot < 0 ? 0 : foot > 2 ? 2 : foot) * 256.0f);
}

// Standardpalette der automatischen Zuordnung (Farben aus den Themes: Wiese, Erde, Fels/Berge, Sand/Tafelberg, Schnee, Eis,
// Zuckerfels). Holz nie automatisch.
static void wt_pal_default(int id) {
    static const uint32_t P[VOX_MAT_MAX][12] = {
        {0},
        {0x7ed957, 0x5cc45a, 0x8ad66e, 0x3f8f3a, 0xa4e86a, 0x52b83a, 0x2f6a30},
        {0x8a5a3a, 0x6a4428, 0xa0703f, 0x5a3a2a, 0x7a5030, 0xa86a3c, 0x4a3020},
        {0x8a8a90, 0x6a6878, 0xa59cbf, 0xa58cc8, 0x4a3a5a, 0x5e4a78, 0x3a2a48, 0x8d74b8, 0x5a5a60},
        {0xffe6a8, 0xf2b36f, 0xe8985a, 0xff9a6a, 0xe8c890, 0xf27a8a},
        {0xffffff, 0xeef2fa, 0xd8e0f0},
        {0xa8e0f8, 0x80c8f0},
        {0xc26a7a, 0xff8fcf, 0xe070a0, 0xd65a8a, 0xb05070},
    };
    int n = 0;
    while (n < 12 && P[id][n]) n++;
    memcpy(WTPAL[id], P[id], sizeof P[id]);
    WTPN[id] = n;
}
void vox_walltex_palette(int id, const uint32_t *rgb, int n) {
    if (id <= 0 || id >= VOX_MAT_MAX) return;
    if (n <= 0 || !rgb) { wt_pal_set &= ~(1 << id); WTPN[id] = 0; }
    else {
        if (n > 12) n = 12;
        memcpy(WTPAL[id], rgb, sizeof(uint32_t) * (size_t)n);
        WTPN[id] = n;
        wt_pal_set |= 1 << id;
    }
    free(WTLUT); WTLUT = NULL;
    free(M.wi); M.wi = NULL;   // neu zuordnen
}

// Merkmale einer Farbe: Farbanteile unabhängig von der Helligkeit (eingebackene Schattierung soll das Material nicht
// wechseln) plus etwas Helligkeit (Schnee gegen grauen Fels)
static inline void wt_feat(uint32_t c, float *f) {
    float r = (float)(c >> 16 & 255), g = (float)(c >> 8 & 255), b = (float)(c & 255), l = (r + g + b) * (1.0f / 3.0f) + 8.0f;
    f[0] = r / l; f[1] = g / l; f[2] = b / l; f[3] = l * (0.5f / 255.0f);
}
static int wt_classify(uint32_t c) {
    if (!WTLUT) {
        WTLUT = malloc(32768);
        if (!WTLUT) return 0;
        memset(WTLUT, 0xFF, 32768);
        for (int id = 1; id < VOX_MAT_MAX; id++) if (!(wt_pal_set >> id & 1)) wt_pal_default(id);
    }
    const int q = (int)((c >> 9 & 0x7C00) | (c >> 6 & 0x3E0) | (c >> 3 & 0x1F));
    if (WTLUT[q] != 0xFF) return WTLUT[q];
    {   // deutlich grün (auch olivgrün, Hangschatten): Wiese – kein Fels auf Wiesenhängen
        const int r8 = (q >> 10 & 31) * 8 + 4, g8 = (q >> 5 & 31) * 8 + 4, b8 = (q & 31) * 8 + 4;
        if (g8 >= r8 + 6 && g8 >= b8 + 12 && WTPN[VOX_MAT_GRASS] && !(wt_pal_set >> VOX_MAT_GRASS & 1)) return WTLUT[q] = VOX_MAT_GRASS;
    }
    // Mitte der 5-Bit-Zelle
    uint32_t cc = (uint32_t)((q >> 10 & 31) * 8 + 4) << 16 | (uint32_t)((q >> 5 & 31) * 8 + 4) << 8 | (uint32_t)((q & 31) * 8 + 4);
    float f[4], best = 1e30f;
    int id = 0;
    wt_feat(cc, f);
    for (int m = 1; m < VOX_MAT_MAX; m++)
        for (int k = 0; k < WTPN[m]; k++) {
            float p[4];
            wt_feat(WTPAL[m][k], p);
            float d = (f[0] - p[0]) * (f[0] - p[0]) + (f[1] - p[1]) * (f[1] - p[1]) + (f[2] - p[2]) * (f[2] - p[2]) + (f[3] - p[3]) * (f[3] - p[3]);
            if (d < best) { best = d; id = m; }
        }
    WTLUT[q] = (uint8_t)id;
    return id;
}

static inline int wt_h(int x, int y) { return (int)(M.fl[0][(y & (M.h - 1)) * M.w + (x & (M.w - 1))] >> 24); }
// Farbe für Wände: unter Wasser die Farbe des Grundes ohne Wasser (fl[0] ist dort zur Tiefe hin blau getönt – eine Klippe ins
// Wasser zöge diesen Ton sonst die Wand hinauf), Höhenbyte wie fl[0]
static inline uint32_t wt_dry(int t) {
    const uint32_t c = M.fl[0][t];
    if (M.bed && M.wlv && M.wlv[t] && (int)(M.bed[t] >> 24) < (int)M.wlv[t]) return (c & 0xFF000000u) | (M.bed[t] & 0xFFFFFF);
    return c;
}

// Wandinfo für das Rechteck (x0, y0, w × h, mit Umbruch): erst das Material (aufgelöst) samt Rand, dann je Texel
// Material der steilsten Stelle im Umkreis WT_R, Wandachse (geglättetes Gefälle bzw. bei Höhlen das Distanzfeld),
// Oberkante (höchster Punkt, wenn er flach liegt: Lippe) und Fuß (tiefster, wenn flach: Schatten)
static void wt_region(int x0, int y0, int w, int h) {
    vg_dirty |= VG_MAT;
    const int W = M.w, H = M.h, wm = W - 1, hm = H - 1;
    if (w > W) w = W;
    if (h > H) h = H;
    // VR: Umkreis der Material-Mehrheit (eine Wandseite = ein Material). 4 genügt (vorher 6: 169 statt 81 Zugriffe je Wandtexel –
    // beim Formen im Editor wird das für jeden Pinselstrich nachgerechnet)
    const int R = WT_R, VR = 4, m = 7, bw = w + 2 * m, bh = h + 2 * m;
    float *g = malloc(sizeof(float) * 3 * (size_t)bw * bh);
    const bool cave = M.ce[0] != NULL;
    uint8_t *cid = cave ? malloc((size_t)bw * bh) : NULL;   // Oberflächen: Material der Decke (aus ihrer Farbe)
    uint8_t *raw = malloc((size_t)bw * bh);                  // Material vor der Mehrheitswahl (bit 7: ausdrücklich gesetzt)
    if (!g || !raw || (cave && !cid)) { free(g); free(cid); free(raw); return; }
    const float k = M.hscale * 0.5f;
    // 1. Material und Gefälle im Rechteck samt Rand
    for (int j = 0; j < bh; j++)
        for (int i = 0; i < bw; i++) {
            const int x = (x0 - m + i) & wm, y = (y0 - m + j) & hm, t = y * W + x;
            int id = M.mat ? M.mat[t] : 0;
            if (!id) {
                uint32_t c = M.fl[0][t];
                if (M.sdf && M.wfl && M.sdf[t] < 3.0f) c = M.wfl[t];   // Höhle: Felsfarbe der Wand, nicht der flach gezogene Boden
                id = wt_classify(c);
                if (M.wlv && M.bed) {   // Wasser: Bett und Ufer (bis 2 Stufen über dem Wasser) sind Sand
                    int lv = 0;
                    for (int dy = -1; dy <= 1; dy++)
                        for (int dx = -1; dx <= 1; dx++) { int v = M.wlv[((y + dy) & hm) * W + ((x + dx) & wm)]; if (v > lv) lv = v; }
                    if (lv && (int)(M.bed[t] >> 24) <= lv + 2) id = VOX_MAT_SAND;
                }
            }
            M.rmat[t] = (uint8_t)id;
            raw[j * bw + i] = (uint8_t)(id | (M.mat && M.mat[t] ? 0x80 : 0));
            if (cid) cid[j * bw + i] = (uint8_t)wt_classify(M.sdf && M.wce && M.sdf[t] < 3.0f ? M.wce[t] : M.ce[0][t]);
            float gx = (float)(wt_h(x + 1, y) - wt_h(x - 1, y)) * k, gy = (float)(wt_h(x, y + 1) - wt_h(x, y - 1)) * k;
            if (M.sdf) {   // Höhlenwand: Richtung aus dem Distanzfeld, steil, wo die Wand nah ist
                float sx = M.sdf[y * W + ((x + 1) & wm)] - M.sdf[y * W + ((x - 1) & wm)];
                float sy = M.sdf[((y + 1) & hm) * W + x] - M.sdf[((y - 1) & hm) * W + x];
                if (M.sdf[t] < 4.0f && sx * sx + sy * sy > 1e-6f) { gx = sx * 8.0f; gy = sy * 8.0f; }
            }
            float *o = g + 3 * (j * bw + i);
            o[0] = sqrtf(gx * gx + gy * gy); o[1] = gx; o[2] = gy;
        }
    // 1b. Automatisch zugeordnete Texel: Mehrheit im Umkreis 2 (nach Nähe gewichtet). Die Farbkarte ist verrauscht (Farbe 2
    // der Legende, eingebackene Schattierung): einzeln zugeordnet entstünde ein Flickenteppich aus Texel-Quadraten.
    for (int j = 2; j < bh - 2; j++)
        for (int i = 2; i < bw - 2; i++) {
            if (raw[j * bw + i] & 0x80) continue;
            int vote[VOX_MAT_MAX] = {0}, best = 0, id = raw[j * bw + i] & 15;
            for (int dy = -2; dy <= 2; dy++)
                for (int dx = -2; dx <= 2; dx++) vote[raw[(j + dy) * bw + i + dx] & 15] += 4 - (dx * dx + dy * dy) / 3;
            vote[id] += 1;   // Gleichstand: bleibt
            for (int k = 1; k < VOX_MAT_MAX; k++) if (vote[k] > best) { best = vote[k]; id = k; }
            M.rmat[((y0 - m + j) & hm) * W + ((x0 - m + i) & wm)] = (uint8_t)id;
        }
    if (cid) {   // Decke ebenso
        uint8_t *cv = malloc((size_t)bw * bh);
        if (cv) {
            memcpy(cv, cid, (size_t)bw * bh);
            for (int j = 2; j < bh - 2; j++)
                for (int i = 2; i < bw - 2; i++) {
                    int vote[VOX_MAT_MAX] = {0}, best = 0, id = cv[j * bw + i] & 15;
                    for (int dy = -2; dy <= 2; dy++)
                        for (int dx = -2; dx <= 2; dx++) vote[cv[(j + dy) * bw + i + dx] & 15] += 4 - (dx * dx + dy * dy) / 3;
                    vote[id] += 1;
                    for (int k = 1; k < VOX_MAT_MAX; k++) if (vote[k] > best) { best = vote[k]; id = k; }
                    cid[j * bw + i] = (uint8_t)id;
                }
            free(cv);
        }
    }
    // 2. Wandinfo je Texel
    for (int j = m; j < m + h; j++)
        for (int i = m; i < m + w; i++) {
            const int x = (x0 - m + i) & wm, y = (y0 - m + j) & hm;
            {   // Oberflächen: Material, Bit 7 = anderes Material im Umkreis 1 (Grenze: die Spanne wählt je Pixel; Zittern ±0,75)
                const int me = M.rmat[y * W + x], mc = cid ? cid[j * bw + i] : 0;
                int mix = 0, mixc = 0;
                for (int dy = -1; dy <= 1; dy++)
                    for (int dx = -1; dx <= 1; dx++) {
                        mix |= M.rmat[((y + dy) & hm) * W + ((x + dx) & wm)] != me;
                        if (cid) mixc |= cid[(j + dy) * bw + i + dx] != mc;
                    }
                M.smat[y * W + x] = (uint8_t)(me | mix << 7);
                if (cid) M.smatc[y * W + x] = (uint8_t)(mc | mixc << 7);
            }
            float sg = -1, ax = 0, ay = 0, vote[VOX_MAT_MAX] = {0};
            int wid = M.rmat[y * W + x], sx = 0, sy = 0;
            for (int dy = -R; dy <= R; dy++)
                for (int dx = -R; dx <= R; dx++) {
                    const float *q = g + 3 * ((j + dy) * bw + i + dx);
                    ax += q[1]; ay += q[2];
                    if (q[0] > sg) { sg = q[0]; sx = dx; sy = dy; }
                }
            // Material der Wand: Mehrheit der steilen Texel im Umkreis VR, nach Steilheit gewichtet – einzelne anders
            // eingefärbte Texel (Schattierung, Streifen) sollen keine Flicken aus anderen Kacheln ergeben
            if (sg > WT_STEEP)
                for (int dy = -VR; dy <= VR; dy++)
                    for (int dx = -VR; dx <= VR; dx++) {
                        const float q0 = g[3 * ((j + dy) * bw + i + dx)];
                        // Gewicht: Steilheit (gedeckelt – eine sehr steile Nachbarwand soll den eigenen Hang nicht übertönen)
                        // und Nähe
                        if (q0 > WT_STEEP) vote[M.rmat[((y + dy) & hm) * W + ((x + dx) & wm)] & (VOX_MAT_MAX - 1)] +=
                            (q0 < 5.0f ? q0 : 5.0f) * 8.0f / (float)(8 + dx * dx + dy * dy);
                    }
            int conf = 15;   // Sicherheit der Wahl 0..15: an Grenzen zweier Materialien blendet die Kachel aus (keine harte Naht)
            if (sg > WT_STEEP) {
                float best = 0, tot = 0;
                for (int m2 = 1; m2 < VOX_MAT_MAX; m2++) { tot += vote[m2]; if (vote[m2] > best) { best = vote[m2]; wid = m2; } }
                if (tot > 0) {
                    const float sh = best / tot;   // Anteil des Siegers: bis 0.4 -> 0, ab 0.7 voll
                    conf = sh <= 0.4f ? 0 : sh >= 0.7f ? 15 : (int)((sh - 0.4f) * (15.0f / 0.3f) + 0.5f);
                }
            }
            float a2 = ax * ax + ay * ay;
            int axw = a2 > 1e-6f ? (int)(ax * ax / a2 * 255.0f + 0.5f) : 128;
            // Lippe/Fuß (nicht in Höhlen): von der steilsten Stelle der Nachbarschaft bergauf bzw. bergab, bis das Gelände
            // flach wird – dort ist die Oberkante (Lippe) bzw. der Fuß (Schatten). Nur echte Kanten, keine runden Kuppen.
            int top = 0, foot = 0;
            if (wt_lipfoot && !cave && sg > WT_STEEP && a2 > 1e-6f) {   // nur die alte Wandtextur (span_wtex) braucht Lippe/Fuß
                const float il = 1.0f / sqrtf(a2), ux = ax * il, uy = ay * il;
                for (int dir = 1; dir >= -1; dir -= 2) {
                    float px = (float)(x + sx) + 0.5f, py = (float)(y + sy) + 0.5f;
                    for (int st = 0; st < 12; st++) {
                        px += ux * (float)dir; py += uy * (float)dir;
                        const int qx = ifloor(px), qy = ifloor(py);
                        const float gx = (float)(wt_h(qx + 1, qy) - wt_h(qx - 1, qy)) * k, gy = (float)(wt_h(qx, qy + 1) - wt_h(qx, qy - 1)) * k;
                        if (gx * gx + gy * gy < 0.8f * 0.8f) {
                            int hh = wt_h(qx, qy);
                            if (dir > 0) top = hh > 0 ? hh : 0;
                            else foot = hh > 0 ? hh : 0;
                            break;
                        }
                    }
                }
            }
            // flaches Gelände ohne steile Stelle in der Nachbarschaft: 0 -> span() fragt gar nicht erst nach
            M.wi[y * W + x] = sg < WT_S0 * 0.75f ? 0 : (uint32_t)wid | (uint32_t)conf << 4 | (uint32_t)axw << 8 | (uint32_t)top << 16 | (uint32_t)foot << 24;
            // Stärke roh: größter Anteil des Materials (Gras schwach) und Sicherheit der Wahl; flach = 0
            M.ws0[y * W + x] = (uint8_t)(sg < WT_S0 * 0.75f || !WTL[wid][0][0] ? 0 : WT_MP[wid].k * (120 + conf * 136 / 15) >> 8 > 255 ? 255
                                         : WT_MP[wid].k * (120 + conf * 136 / 15) >> 8);
            // Grundfarbe der Wand: Die Kachel bringt die Struktur, also darf die Farbe entlang der Höhenlinie kräftig
            // geglättet werden (±6 Texel statt ±3 wie smooth_cliffs) – sonst bleiben farbige senkrechte Streifen
            const float *o = g + 3 * (j * bw + i);
            uint32_t c0 = wt_dry(y * W + x);
            if (o[0] > 1.2f) {
                // ±6 Texel entlang der Höhenlinie und ±1 quer dazu (einzelne helle/dunkle Texel an Kanten zögen sonst
                // eine helle Linie über die ganze Wandhöhe)
                const float tx = -o[2] / o[0], ty = o[1] / o[0];
                uint32_t r = 0, gg = 0, bb = 0;
                for (int q = -2; q <= 2; q++)
                    for (int t = -5; t <= 5; t++) {
                        uint32_t c = wt_dry((ifloor(y + 0.5f + ty * t + tx * q) & hm) * W + (ifloor(x + 0.5f + tx * t - ty * q) & wm));
                        r += c >> 16 & 255; gg += c >> 8 & 255; bb += c & 255;
                    }
                const uint32_t avg = (r + 27) / 55 << 16 | (gg + 27) / 55 << 8 | (bb + 27) / 55;
                int wgt = (int)((o[0] - 1.2f) * 160.0f);
                c0 = (c0 & 0xFF000000u) | fogmix(c0, wgt > 256 ? 256 : wgt, avg);
            }
            M.wcol[y * W + x] = c0;
        }
    free(g);
    free(cid);
    free(raw);
    // Stärke weich: 5×5-Mittel; Nachbarn aus einem anderen Material zählen höchstens schwach – an Materialgrenzen und am
    // Rand der Wandzone läuft die Kachel über ein paar Texel aus, statt pro Texel (= pro Bildspalte) hart umzuschalten
    for (int j = 0; j < h; j++)
        for (int i = 0; i < w; i++) {
            const int x = (x0 + i) & wm, y = (y0 + j) & hm, me = (int)(M.wi[y * W + x] & 15);
            int sum = 0;
            for (int dy = -2; dy <= 2; dy++)
                for (int dx = -2; dx <= 2; dx++) {
                    const int t = ((y + dy) & hm) * W + ((x + dx) & wm);
                    int v = M.ws0[t];
                    if ((int)(M.wi[t] & 15) != me && v > 40) v = 40;
                    sum += v;
                }
            M.wstr[y * W + x] = (uint8_t)((sum + 12) / 25);
        }
}

// Mip-Stufen der Wand-Grundfarbe im Rechteck (Stufe-0-Koordinaten, mit Umbruch): Farbe gemittelt, Höhe wie fl[l]
static void wt_mips(int x0, int y0, int w, int h) {
    for (int l = 1; l < M.levels; l++) {
        if (!M.wcm[l]) continue;
        const int lw = M.w >> l, lh = M.h >> l, pw = M.w >> (l - 1), ph = M.h >> (l - 1);
        const uint32_t *s = l == 1 ? M.wcol : M.wcm[l - 1];
        const int xa = (x0 >> l) - 1, xb = ((x0 + w) >> l) + 1, ya = (y0 >> l) - 1, yb = ((y0 + h) >> l) + 1;
        for (int yy = ya; yy <= yb && yy - ya < lh; yy++)
            for (int xx = xa; xx <= xb && xx - xa < lw; xx++) {
                const int x = xx & (lw - 1), y = yy & (lh - 1);
                uint32_t q[4] = {s[(2 * y) * pw + 2 * x], s[(2 * y) * pw + ((2 * x + 1) & (pw - 1))],
                                 s[((2 * y + 1) & (ph - 1)) * pw + 2 * x], s[((2 * y + 1) & (ph - 1)) * pw + ((2 * x + 1) & (pw - 1))]};
                uint32_t r = 0, g = 0, b = 0;
                for (int k = 0; k < 4; k++) { r += q[k] >> 16 & 255; g += q[k] >> 8 & 255; b += q[k] & 255; }
                M.wcm[l][y * lw + x] = (M.fl[l][y * lw + x] & 0xFF000000u) | ((r + 2) >> 2) << 16 | ((g + 2) >> 2) << 8 | ((b + 2) >> 2);
            }
    }
}

// Wandinfo der ganzen Karte, falls noch nicht da. false = kein Speicher/keine Karte
static void wt_flush(void);
// Während eines Pinselstrichs (jedes Bild neue Patches) höchstens jedes vierte Bild nachziehen – die Wandinfo ist dann kurz
// ein paar Bilder alt (Grundfarbe an Wänden, Materialgrenzen), das Formen bleibt flüssig; ohne neue Patches sofort
static bool wt_ensure(void) {
    if (M.wi) {
        if (WTD.n && (!WTD.fresh || ++WTD.age >= 4)) { wt_flush(); WTD.age = 0; }
        WTD.fresh = 0;
        return true;
    }
    if (!M.w) return false;
    const size_t n = (size_t)M.w * M.h;
    if (!M.rmat) M.rmat = malloc(n);
    if (!M.ws0) M.ws0 = calloc(n, 1);
    if (!M.wstr) M.wstr = calloc(n, 1);
    M.wi = malloc(sizeof(uint32_t) * n);
    if (!M.wcol) M.wcol = malloc(sizeof(uint32_t) * n);
    if (!M.smat) M.smat = calloc(n, 1);
    if (!M.smatc && M.ce[0]) M.smatc = calloc(n, 1);
    for (int l = 1; l < M.levels; l++) if (!M.wcm[l]) M.wcm[l] = malloc(sizeof(uint32_t) * (n >> (2 * l)));
    bool ok = M.rmat && M.wi && M.wcol && M.ws0 && M.wstr && M.smat && (M.smatc || !M.ce[0]);
    for (int l = 1; l < M.levels; l++) ok = ok && M.wcm[l];
    if (!ok) { free(M.wi); M.wi = NULL; return false; }
    wt_region(0, 0, M.w, M.h);
    wt_mips(0, 0, M.w, M.h);
    return true;
}

// nach vox_patch: nur, wenn schon berechnet (sonst später ganz). Gesammelt und erst vor dem nächsten Bild nachgezogen
// (wt_flush): ein Pinselstrich schickt oft mehrere Patches je Bild, die sich überlappen – so wird jede Stelle einmal gerechnet.
static void wt_do(int x0, int y0, int w, int h) { wt_region(x0 - 7, y0 - 7, w + 14, h + 14); wt_mips(x0 - 7, y0 - 7, w + 14, h + 14); }
static void wt_flush(void) {
    if (!(M.wi && M.rmat && M.wcol)) { WTD.n = 0; return; }
#ifdef SURF_PROF
    const double t0_ = dg_time_ms();
    int area_ = 0;
    for (int k = 0; k < WTD.n; k++) area_ += WTD.r[k][2] * WTD.r[k][3];
#endif
    for (int k = 0; k < WTD.n; k++) wt_do(WTD.r[k][0], WTD.r[k][1], WTD.r[k][2], WTD.r[k][3]);
#ifdef SURF_PROF
    fprintf(stderr, "flush n=%d area=%d %.3f ms%c", WTD.n, area_, dg_time_ms() - t0_, 10);
#endif
    WTD.n = 0;
}
static void wt_rect(int x0, int y0, int w, int h) {
    if (!(M.wi && M.rmat && M.wcol)) return;
    WTD.fresh = 1;
    for (int k = 0; k < WTD.n; k++) {   // in einem gesammelten Rechteck enthalten oder es enthaltend -> zusammenfassen
        int *r = WTD.r[k];
        const int ax = x0 < r[0] ? x0 : r[0], ay = y0 < r[1] ? y0 : r[1];
        const int bx = x0 + w > r[0] + r[2] ? x0 + w : r[0] + r[2], by = y0 + h > r[1] + r[3] ? y0 + h : r[1] + r[3];
        // Vereinigung höchstens 1,5× so groß wie beide zusammen: dann lohnt das eine Rechteck
        if ((int64_t)(bx - ax) * (by - ay) * 2 <= ((int64_t)w * h + (int64_t)r[2] * r[3]) * 3) { r[0] = ax; r[1] = ay; r[2] = bx - ax; r[3] = by - ay; return; }
    }
    if (WTD.n == 8) wt_flush();
    int *r = WTD.r[WTD.n++];
    r[0] = x0; r[1] = y0; r[2] = w; r[3] = h;
}

bool vox_material_map(const dg_image *img) {
    vg_dirty |= VG_MAT;
    if (!M.w) return false;
    free(M.mat); M.mat = NULL;
    if (img && img->px) {
        M.mat = malloc((size_t)M.w * M.h);
        if (!M.mat) return false;
        for (int y = 0; y < M.h; y++)
            for (int x = 0; x < M.w; x++) {
                int v = (int)(img->px[(y * img->h / M.h) * img->w + x * img->w / M.w] >> 16 & 255);
                M.mat[y * M.w + x] = (uint8_t)(v < VOX_MAT_MAX ? v : 0);
            }
    }
    free(M.wi); M.wi = NULL;
    return true;
}

int vox_material_at(int x, int y) {
    if (!wt_ensure()) return -1;
    return M.rmat[(y & (M.h - 1)) * M.w + (x & (M.w - 1))];
}

void vox_material_set(int x, int y, int id) {
    vg_dirty |= VG_MAT;
    if (!M.w || id < 0 || id >= VOX_MAT_MAX) return;
    if (!M.mat) { M.mat = calloc((size_t)M.w * M.h, 1); if (!M.mat) return; }
    M.mat[(y & (M.h - 1)) * M.w + (x & (M.w - 1))] = (uint8_t)id;
    wt_rect(x, y, 1, 1);
}

// vox_patch(3, …): Material-IDs aus dem Rotkanal
static const char *wt_patch(int x0, int y0, int w, int h, const uint8_t *rgba) {
    if (!M.mat) { M.mat = calloc((size_t)M.w * M.h, 1); if (!M.mat) return "vox.patch: kein Speicher"; }
    for (int j = 0; j < h; j++)
        for (int i = 0; i < w; i++) {
            int v = rgba[4 * ((size_t)j * w + i)];
            M.mat[((y0 + j) & (M.h - 1)) * M.w + ((x0 + i) & (M.w - 1))] = (uint8_t)(v < VOX_MAT_MAX ? v : 0);
        }
    wt_rect(x0, y0, w, h);
    return NULL;
}

// Wandinfo am Kartenort (nächster Texel), 0 = aus (für Wand- und Rundungspunkte der Höhlen)
static inline uint32_t wt_at(float x, float y) {
    if (!WTR.on) return 0;
    const int t = (ifloor(y) & (M.h - 1)) * M.w + (ifloor(x) & (M.w - 1));
    return (M.wi[t] & ~0xF0u) | (uint32_t)(M.wstr[t] >> 4) << 4;   // Bits 4..7: Stärke (siehe wt_str)
}
// Wandinfo am Abtastpunkt (16.16): Bits 4..7 = Stärke der Kachel, bilinear aus der weichen Stärke-Karte (keine Kante je Spalte)
static inline uint32_t wt_str(uint32_t wi, int32_t fx, int32_t fy) {
    const int32_t qx = fx - 32768, qy = fy - 32768;
    const int wm = M.w - 1, hm = M.h - 1, ix = qx >> 16, iy = qy >> 16, tx = qx >> 8 & 255, ty = qy >> 8 & 255;
    const uint8_t *r0 = M.wstr + (iy & hm) * M.w, *r1 = M.wstr + ((iy + 1) & hm) * M.w;
    const int a = r0[ix & wm] * (256 - tx) + r0[(ix + 1) & wm] * tx, b = r1[ix & wm] * (256 - tx) + r1[(ix + 1) & wm] * tx;
    const int v = (a * (256 - ty) + b * ty) >> 20;   // 0..15
    return (wi & ~0xF0u) | (uint32_t)v << 4;
}

// Oberflächen-Material am Kartenort (nächster Texel; Bit 6 = Decke), 0 = aus
static inline uint8_t sf_at(float x, float y, bool ceil) {
    if (!SR.on) return 0;
    const int t = (ifloor(y) & (M.h - 1)) * M.w + (ifloor(x) & (M.w - 1));
    if (ceil) return M.smatc ? (uint8_t)(M.smatc[t] | 0x40) : 0;
    return M.smat[t];
}

// Pro Bild: an, wenn gewünscht, eine Kachel da und die Wandinfo berechnet. k: Wandkacheln, ks: Oberflächen (Boden-Kacheln;
// sie bringen die Wandkacheln mit, falls es welche gibt)
static void wt_frame(float k, float ks) {
    WTR.on = false; SR.on = false;
    bool anyw = false, anys = false;
    for (int id = 1; id < VOX_MAT_MAX; id++) { anyw |= WTT[id] != NULL; anys |= STT[id] != NULL; }
    const bool wantw = k > 0.001f && anyw, wants = ks > 0.001f && anys;
    if (wt_lipfoot == wants && M.wi) { free(M.wi); M.wi = NULL; }   // Art gewechselt: Wandinfo neu (mit bzw. ohne Lippe/Fuß)
    wt_lipfoot = !wants;
    if (!(wantw || wants) || !wt_ensure()) return;
    WTR.hfix = (int32_t)(M.hscale * 65536.0f);
    if (wantw) { WTR.k = (int)((k > 1 ? 1 : k) * 256.0f); WTR.on = true; }
    if (wants) {
        SR.k = (int)((ks > 1 ? 1 : ks) * 256.0f); SR.on = true;
        // Weiter als bis Stufe lt1 (2^lt1 Kacheltexel je Pixel) trägt eine Kachel nur noch ihr Mittel bei – die Kartenfarbe zeigt
        // dort schon alles. Ab lt0 blendet sie aus. Gerät (Qualität 0) früher. zmax: ab dieser Tiefe ist selbst quer zum Strahl
        // (der kleinste Fußabdruck) die Stufe lt1 erreicht -> Spanne sofort ohne Kachel (spart die Rechnung je Spanne).
        SR.lt0 = C.quality == 0 ? 0.75f : C.quality == 1 ? 1.75f : 2.25f; SR.lt1 = SR.lt0 + 1.0f;
        // zmax nach der feineren Kachel (Boden, meist 8 Texel je Einheit): quer zum Strahl ist dort Stufe lt1 erreicht – längs (streifend)
        // längst. Wände (gröbere Kachel) blenden über ihre eigene Stufe aus; viel weiter sieht man ihr Muster ohnehin nicht.
        SR.zmax = exp2f(SR.lt1) * C.focal / (float)(1 << st_dsh);
        // Gerät: Boden-Kacheln nur im Nahbereich (dort sind ihre Texel groß genug, um auf dem kleinen Bildschirm zu zählen);
        // Wände überall bis zmax – ihre Kachel ersetzt die gestreckten Schlieren und ist darum wichtiger
        SR.ztop = C.quality == 0 ? SR_ZTOP0 : 1e9f;
        if (!WTR.on && anyw) { WTR.k = SR.k; WTR.on = true; }   // Seiten der Oberflächen = Wandkacheln
    }
}

// --- Bild -------------------------------------------------------------------------------
static void (*par_run)(vox_job job, void *worker_arg, void *own_arg);
void vox_set_parallel(void (*run)(vox_job job, void *worker_arg, void *own_arg)) { par_run = run; }
// Für alle Module: job(worker_arg) auf dem zweiten Kern, job(own_arg) hier; ohne zweiten Kern nacheinander.
void dg_par_run(void (*job)(void *arg), void *worker_arg, void *own_arg) {
    if (par_run) par_run(job, worker_arg, own_arg);
    else { job(worker_arg); job(own_arg); }
}

// Wolkenschatten + Tageslicht aufs Gelände. Festkomma: Schattentexel (16.16) = fx·km >> 16 + o (fx = Karten-x 16.16);
// die Geländehöhe geht nur als Mittelwert ein (Versatz entlang der Sonne). Faktoren ≤ 256: nur abdunkeln/tönen.
// Tönung wie im Raycaster: Texel·(lk·Schatten)/65536 + Umgebung la + Schattenfarbe, zusammen mit dem Nebel in einem
// SHADE-Schritt (zwei gepackte Multiplikationen statt Kanal für Kanal).
typedef struct { const uint8_t *alpha; int32_t km, ox, oy; const uint16_t *sk; const uint32_t *sadd; int lk; uint32_t la; bool shadow; } land_shade;

// Gelände für die Spalten [i0, i1): eigene Schleife über z, darum auf zwei Kerne aufteilbar.
//
// Nie klotzig, nie verwaschen:
//   * Jede Abtastung ist bilinear (Höhe und Farbe) in der Mip-Stufe, die zum Fußabdruck einer
//     Bildspalte passt – nicht nur im Nahbereich. Es gibt keine Grenze mehr, ab der das Gelände
//     plötzlich in Texel-Blöcke zerfällt.
//   * Zwischen zwei Tiefenschritten wird kein flacher Block gemalt, sondern ein Verlauf: Farbe und
//     Tiefe laufen linear vom aktuellen zum vorigen Abtastpunkt der Spalte (Gouraud entlang der
//     Spalte, wie Outcast 1999). Die Fläche bleibt glatt, auch wenn ein Schritt mehrere Bildzeilen
//     überdeckt – die Schrittweite darf also grob bleiben (schnell).
//   * Frühes Ende pro Spalte: Kann selbst der höchste Boden (bzw. die tiefste Decke) der Karte
//     weiter hinten nicht mehr über die schon gezeichnete Kante ragen, ist die Spalte fertig.
//   * Gleichmäßige Schärfe: Über die Fläche legt sich eine feine, in der Welt verankerte
//     Detailtextur (Körnung). Ihr Maßstab folgt dem Fußabdruck des Pixels stufenlos (zwei Stufen
//     nach Bruchteil gemischt, wie trilineares Filtern): nah kommen feinere Oktaven dazu statt vergrößerter
//     Blöcke, in mittlerer Entfernung bleibt sie trotz flachem Blickwinkel erhalten (bis 3:1
//     anisotrop), erst wo die Karte selbst pixelgenau ist, blendet sie aus. So gibt es keine
//     Zone, die plötzlich scharf oder verwaschen wirkt.
//   * Triplanar (Geiss, GPU Gems 3, Kap. 1): Die Körnung wird aus drei Richtungen projiziert –
//     von oben (x, y) und von den Seiten (y, Höhe) bzw. (x, Höhe) –, gewichtet nach der
//     Flächenneigung. Steile Klippen bekommen so echte Struktur statt senkrechter Schlieren,
//     und weil Boden- und Deckenwand an ihrer Treffkante denselben 3D-Punkt abtasten, läuft die
//     Körnung dort nahtlos durch.
typedef struct {
    float detail, grain;
    int i0, i1;
    const land_shade *shadow;  // NULL = aus
} vox_pass;
// Abtastpunkt: Bildzeile, Tiefe, Farbe, Weltposition 16.16 (x, y, Höhe) und Hangneigung
// (Höhenänderung pro Welteinheit in x und y) für die triplanare Gewichtung
typedef struct { float y, z; uint32_t c; int32_t wx, wy, wh; float gx, gy; uint32_t wi; uint8_t mi; } vox_pt;   // wi: Wandtextur (0 = keine), mi: Oberfläche (Material | 0x40 Decke | 0x80 Grenze; 0 = keins)
static float hzc[RMAX];
static float cdx[RMAX], cdy[RMAX];   // Richtung jeder Spalte (Kartentexel je Entfernungseinheit) – Oberflächen im Nahbereich
static int16_t ytop[RMAX], ybot[RMAX];
static vox_pt pf[RMAX], pc[RMAX];   // voriger Abtastpunkt jeder Spalte (Boden, Decke); y = 1e9: keiner
static uint8_t fin[RMAX];

// Detailtextur: 128×128, vorzeichenbehaftet, nahtlos kachelnd, 8 Detailtexel pro Welteinheit
#define DT_BITS 7
#define DT_PER_TEXEL 3              // log2: 8 Detailtexel pro Welteinheit (Stufe 0)
#define DT_LEVELS 4                 // Mip-Stufen 0..3 (gleiche Weltgröße, gröber)
#define DT_FINE 4                   // zusätzliche feinere Oktaven (Stufe -1 .. -4) für den Nahbereich
#define DT_ANISO 3.0f               // so viel länger darf der Fußabdruck längs sein als quer
#define DT_TOP 2                    // ab dieser Stufe keine Körnung mehr (darunter eine Stufe lang ausblenden)
#define DT_AMP_MIN 6                // schwächere Körnung (Nebel) sieht man nicht: nicht zeichnen
static int8_t DT[DT_LEVELS][1 << (2 * DT_BITS)];   // Stufe l: (128 >> l)², gleiche Weltgröße
typedef struct { const int8_t *t; int sh, bits, m; int32_t ou, ov; } dlev;
static dlev DLV[DT_FINE + DT_LEVELS];               // Index = Stufe + DT_FINE
static bool dt_ready;

static void make_detail(void) {
    const int n = 1 << DT_BITS;
    static float acc[1 << (2 * DT_BITS)];
    memset(acc, 0, sizeof acc);
    uint32_t seed = 0x9E3779B9u;
    // vier Oktaven Wertrauschen (Gitter 16 … 128 Zellen über die Kachel, die feinste = ein Detailtexel),
    // jede für sich nahtlos: grobe Flecken plus pixelfeines Korn
    const int cells[4] = {16, 32, 64, 128};
    const float wgt[4] = {0.34f, 0.28f, 0.26f, 0.12f};
    static float lat[128 * 128];
    for (int o = 0; o < 4; o++) {
        int g = cells[o], cs = n / g;
        for (int i = 0; i < g * g; i++) { seed = seed * 1664525u + 1013904223u; lat[i] = (float)(seed >> 8) / 16777216.0f * 2 - 1; }
        for (int y = 0; y < n; y++)
            for (int x = 0; x < n; x++) {
                int gx = x / cs, gy = y / cs;
                float tx = (float)(x % cs) / cs, ty = (float)(y % cs) / cs;
                tx = tx * tx * (3 - 2 * tx); ty = ty * ty * (3 - 2 * ty);
                float a = lat[gy * g + gx], b = lat[gy * g + (gx + 1) % g];
                float c = lat[((gy + 1) % g) * g + gx], d = lat[((gy + 1) % g) * g + (gx + 1) % g];
                acc[y * n + x] += wgt[o] * ((a + (b - a) * tx) * (1 - ty) + (c + (d - c) * tx) * ty);
            }
    }
    // Mip-Stufen (2×2-Mittel), alle mit dem Kontrastfaktor der Stufe 0: Feine Oktaven verlieren mit der
    // Entfernung von selbst an Kontrast, wie es ein Mip soll. (Früher wurde jede Stufe auf volle Streuung
    // gebracht; dann flackerte die Körnung im Mittelbereich – VOXEL-MOIRE.md §5.2.)
    static float lv[1 << (2 * DT_BITS)], nx[1 << (2 * DT_BITS)];
    memcpy(lv, acc, sizeof lv);
    float k = 1;
    for (int l = 0; l < DT_LEVELS; l++) {
        int m = n >> l;
        if (l > 0) {
            int pm = m * 2;
            for (int y = 0; y < m; y++)
                for (int x = 0; x < m; x++)
                    nx[y * m + x] = (lv[2 * y * pm + 2 * x] + lv[2 * y * pm + 2 * x + 1] + lv[(2 * y + 1) * pm + 2 * x] + lv[(2 * y + 1) * pm + 2 * x + 1]) * 0.25f;
            memcpy(lv, nx, sizeof(float) * m * m);
        }
        double mean = 0, var = 0;
        for (int i = 0; i < m * m; i++) mean += lv[i];
        mean /= m * m;
        if (l == 0) {
            for (int i = 0; i < m * m; i++) var += (lv[i] - mean) * (lv[i] - mean);
            k = 42.0f / (float)sqrt(var / (m * m) + 1e-12);
        }
        for (int i = 0; i < m * m; i++) {
            float v = (float)(lv[i] - mean) * k;
            DT[l][i] = (int8_t)(v > 127 ? 127 : v < -127 ? -127 : v);
        }
    }
    // Stufen -DT_FINE .. DT_LEVELS-1: Tabelle, Verschiebung 16.16 -> Texel, Maske. Die feineren Oktaven
    // nutzen Stufe 0 in kleinerem Maßstab, jede um einen eigenen Versatz verschoben (sonst läge das
    // gleiche Muster in allen Größen deckungsgleich übereinander).
    for (int L = -DT_FINE; L < DT_LEVELS; L++) {
        dlev *d = &DLV[L + DT_FINE];
        int l = L < 0 ? 0 : L;
        d->t = DT[l];
        d->sh = 16 - DT_PER_TEXEL + L;
        d->bits = DT_BITS - l;
        d->m = (1 << d->bits) - 1;
        d->ou = L < 0 ? (int32_t)((uint32_t)(-L * 2897) << d->sh) : 0;
        d->ov = L < 0 ? (int32_t)((uint32_t)(-L * 1733) << d->sh) : 0;
    }
    dt_ready = true;
}

// log2 für positive Zahlen, auf ~0.01 genau (reicht für den Detailgrad)
static inline float fast_log2(float x) {
    union { float f; uint32_t u; } v = {x};
    float e = (float)((int)(v.u >> 23 & 255) - 127);
    v.u = (v.u & 0x007FFFFFu) | 0x3F800000u;   // Mantisse in [1, 2)
    float m = v.f;
    return e + (-0.34484843f * m + 2.02466578f) * m - 0.67487759f;
}

static inline int dsample(const dlev *L, int32_t u, int32_t v) {
    return L->t[(((v + L->ov) >> L->sh) & L->m) << L->bits | (((u + L->ou) >> L->sh) & L->m)];
}

// Wandtextur einer steilen Spanne (siehe Abschnitt „Wandtexturen“). Bekommt den schon vorbereiteten Verlauf (Farbe R/G/B
// 16.16 samt Schritt, Tiefe Z 16.8) und zeichnet die n Zeilen selbst; false = nicht steil genug oder zu weit weg, dann
// zeichnet span() wie gewohnt.
// 256 Zufallsbytes (fest): Mischung der Wandachsen und Lippenlänge, ohne Hash je Pixel
static const uint8_t WT_NOISE[256] = {
    226, 141, 27, 152, 93, 94, 77, 221, 89, 152, 227, 102, 95, 168, 160, 207, 144, 58, 66, 145, 196, 173, 91, 194, 9, 149, 61, 238, 207, 238, 107, 82,
    32, 229, 253, 230, 172, 83, 242, 22, 130, 89, 101, 27, 206, 191, 8, 66, 235, 238, 123, 157, 152, 188, 71, 235, 57, 96, 158, 177, 86, 52, 42, 208,
    210, 46, 137, 31, 138, 52, 61, 184, 82, 165, 48, 30, 132, 202, 25, 94, 145, 6, 94, 197, 79, 238, 54, 235, 243, 179, 53, 14, 234, 117, 133, 9,
    12, 112, 108, 109, 211, 30, 228, 120, 147, 182, 108, 243, 225, 170, 86, 63, 162, 14, 49, 5, 111, 2, 24, 103, 75, 137, 5, 156, 214, 116, 122, 74,
    121, 58, 5, 31, 56, 245, 145, 107, 36, 202, 118, 194, 155, 129, 182, 229, 209, 22, 237, 126, 82, 125, 208, 105, 105, 228, 70, 150, 184, 52, 120, 199,
    85, 157, 104, 168, 60, 93, 227, 14, 247, 36, 224, 85, 187, 181, 164, 53, 104, 178, 65, 117, 38, 166, 56, 92, 139, 199, 98, 216, 132, 0, 102, 149,
    116, 47, 94, 159, 57, 194, 108, 63, 20, 11, 110, 30, 157, 243, 0, 247, 64, 247, 143, 82, 238, 137, 28, 20, 1, 60, 248, 228, 130, 99, 157, 174,
    58, 8, 97, 190, 89, 80, 179, 66, 149, 200, 24, 48, 244, 41, 30, 216, 202, 132, 236, 163, 127, 247, 61, 196, 48, 78, 219, 225, 76, 48, 235, 242,
};
// Zeilen einer Wandtextur-Spanne. lum: Kachel nur als Helligkeit (ein Byte, Qualität 0), sonst je Kanal
typedef struct { int bits, msk, sh, shu, msku, sh0, amode, axd, w; int32_t htop, hlip, hft; int lipk, fk; int32_t FK, dFK, dR, dG, dB, dZ, dX, dY, dH, vw, uw; } wt_row;
static inline __attribute__((always_inline)) void wt_rows(uint32_t *d, uint16_t *zp, int fw, int n, const uint8_t *T8, const uint32_t *T,
                                                          const bool lum, const wt_row *p, int32_t R, int32_t G, int32_t B, int32_t Z,
                                                          int32_t X, int32_t Y, int32_t H) {
    // bits/msk/sh: v (Höhe, Zeilen der Kachelstufe); shu/msku: u (Rip-Map: waagrecht eigene Stufe)
    const int bits = p->bits, msk = p->msk, sh = p->sh, shu = p->shu, msku = p->msku, sh0 = p->sh0, amode = p->amode, axd = p->axd, w = p->w;
    const int32_t htop = p->htop, hlip = p->hlip, hft = p->hft, dFK = p->dFK;
    const int32_t dR = p->dR, dG = p->dG, dB = p->dB, dZ = p->dZ, dX = p->dX, dY = p->dY, dH = p->dH;
    const int lipk = p->lipk, kmin = 256 - p->fk;
    int32_t FK = p->FK;
    int lidx = -1, lww = -1, lk = 256;   // lum: letzter Kacheltexel und sein Faktor
    int y = 0;
    if (lum && amode != 2 && dH != 0) {
        // Qualität 0 (Miyoo), nah: Viele Zeilen liegen auf demselben Kacheltexel. Läufe gleichen Texels (ohne Lippe/Fuß)
        // in einem Zug: konstanter Faktor, ohne Begrenzung, wenn beide Enden unter 256 bleiben (der Verlauf ist linear).
        const int32_t dU = amode == 1 ? dY : dX, vw = p->vw, uw = p->uw;
        while (y < n) {
            const int32_t U = (amode == 1 ? Y : X) + uw, nH = -(H + vw);
            const int tv = nH >> sh;
            int run = n - y;
            if (dH < 0) { int64_t q = (((int64_t)(tv + 1) << sh) - nH - dH - 1) / -dH; if (q < run) run = (int)q; }
            else { int64_t q = (nH - ((int64_t)tv << sh)) / dH + 1; if (q < run) run = (int)q; }
            const int32_t Hl = H + dH * (run - 1), Ul = U + dU * (run - 1);
            if (run < 2 || (Ul >> shu) != (U >> shu) || H > hlip || Hl > hlip || H < hft || Hl < hft) break;   // Rest Zeile für Zeile
            const int m = T8[(tv & msk) << bits | ((U >> shu) & msku)];
            const int k = w >= 256 ? m << 1 : 256 + ((m - 128) * w >> 7);
            const int32_t Rl = R + dR * (run - 1), Gl = G + dG * (run - 1), Bl = B + dB * (run - 1);
            int mx = R > Rl ? R : Rl;
            if (G > mx) mx = G;
            if (Gl > mx) mx = Gl;
            if (B > mx) mx = B;
            if (Bl > mx) mx = Bl;
            if (((mx >> 16) * k >> 8) > 255) break;
            for (int e = y + run; y < e; y++, d += fw, zp += fw) {
                *d = (uint32_t)((R >> 16) * k >> 8) << 16 | (uint32_t)((G >> 16) * k >> 8) << 8 | (uint32_t)((B >> 16) * k >> 8);
                *zp = (uint16_t)(Z >> 8);
                R += dR; G += dG; B += dB; Z += dZ;
            }
            X += dX * run; Y += dY * run; H += dH * run; FK += dFK * run;
        }
    }
    for (; y < n; y++, d += fw, zp += fw) {
        int32_t U = amode == 1 ? Y : X;
        if (amode == 2) {   // je 2×2 Kacheltexel (in der Welt verankert) eine der beiden Projektionen, zufällig nach Anteil
            const int q = (int)(((-H) >> (sh0 + 1)) * 13 + ((X + Y) >> (sh0 + 1))) & 255;
            U = WT_NOISE[q] < axd ? Y : X;
        }
        int32_t V;   // Verzerrung: Qualität 0 je Spanne, sonst je Zeile
        if (lum) { V = -(H + p->vw); U += p->uw; }
        else { V = -(H + wt_warp(WT_WV, X + Y)); U += wt_warp(WT_WU, H); }   // v-Welle über x + y: läuft über Achsenwechsel durch
        const int idx = ((int)(V >> sh) & msk) << bits | ((U >> shu) & msku);
        int ww = w, kd = 256;
        if (H > hlip && H <= htop) {   // nahe der Oberkante: Lippe 1..4 Kacheltexel tief (je Kacheltexel), darunter ein Texel Schatten
            const int32_t dd = htop - H;
            const int lipn = 1 + (WT_NOISE[(U >> sh0) & 255] & 3);
            if (dd < (lipn << sh0)) ww = 0;
            else if (dd < ((lipn + 1) << sh0)) kd = lipk;
        }
        if (H < hft) kd = kd * (FK < kmin << 16 ? kmin : FK >> 16) >> 8;
        int r, g, bl;
        if (lum) {
            int k;
            if (idx == lidx && ww == lww && kd == 256) k = lk;   // nah: mehrere Zeilen je Kacheltexel
            else {
                const int m = T8[idx];
                k = ww >= 256 ? m << 1 : 256 + ((m - 128) * ww >> 7);
                if (kd != 256) k = k * kd >> 8;
                else { lidx = idx; lww = ww; lk = k; }
            }
            r = (R >> 16) * k >> 8; g = (G >> 16) * k >> 8; bl = (B >> 16) * k >> 8;
        } else {
            const uint32_t m = T[idx];
            int kr, kg, kb;
            if (ww >= 256) { kr = (int)(m >> 15 & 510); kg = (int)(m >> 7 & 510); kb = (int)(m << 1 & 510); }
            else {
                kr = 256 + (((int)(m >> 16 & 255) - 128) * ww >> 7); kg = 256 + (((int)(m >> 8 & 255) - 128) * ww >> 7);
                kb = 256 + (((int)(m & 255) - 128) * ww >> 7);
            }
            if (kd != 256) { kr = kr * kd >> 8; kg = kg * kd >> 8; kb = kb * kd >> 8; }
            r = (R >> 16) * kr >> 8; g = (G >> 16) * kg >> 8; bl = (B >> 16) * kb >> 8;
        }
        *d = (uint32_t)(r > 255 ? 255 : r) << 16 | (uint32_t)(g > 255 ? 255 : g) << 8 | (uint32_t)(bl > 255 ? 255 : bl);
        *zp = (uint16_t)(Z >> 8);
        FK += dFK;
        R += dR; G += dG; B += dB; Z += dZ; X += dX; Y += dY; H += dH;
    }
}

static __attribute__((noinline)) bool span_wtex(uint32_t *d, uint16_t *zp, int fw, int n, const vox_pt *a, const vox_pt *b, float len,
                                                float t0, float dtf, int32_t R, int32_t G, int32_t B, int32_t dR, int32_t dG,
                                                int32_t dB, int32_t Z, int32_t dZ, float across2) {
    const uint32_t wi = a->wi ? a->wi : b->wi;
    if (!WTL[wi & 15][0][0]) return false;
    const float ex = (float)(b->wx - a->wx) * (1.0f / 65536.0f), ey = (float)(b->wy - a->wy) * (1.0f / 65536.0f);
    const float eh = (float)(b->wh - a->wh) * (1.0f / 65536.0f);
    const float hor2 = ex * ex + ey * ey, eh2 = eh * eh;
    const float s0 = WT_MP[wi & 15].s0, s1 = WT_MP[wi & 15].s1;
    if (eh2 <= (s0 * s0) * hor2) return false;
    // Anteil der Kachel nach Steigung (weich: smoothstep über die Steigung), Material, Stärke und Nebel
    int w = 256;
    if (eh2 < (s1 * s1) * hor2) {
        float t = (sqrtf(eh2 / hor2) - s0) / (s1 - s0);
        w = (int)(t * t * (3.0f - 2.0f * t) * 256.0f);
    }
    w = w * ((int)(wi >> 4 & 15) * 17 + 1) >> 8;   // Stärke (Material, Sicherheit der Wahl; weich über die Karte)
    w = w * WTR.k >> 8;
    w = w * (256 - fog_of(a->z < b->z ? a->z : b->z)) >> 8;
    if (w < 6) return false;
    // Stufen der Rip-Map, getrennt je Richtung (höchstens ~1,2 Kacheltexel je Pixel -> kein Flimmern):
    //   senkrecht (v): Höhe je Bildzeile; waagrecht (u): Kacheltexel je Bildspalte entlang der Wand – bei streifendem Blick
    //   (Wand fast parallel zum Strahl) viel mehr als die Spaltenbreite. Dann wird nur entlang u gemittelt: die waagrechten
    //   Schichten bleiben, statt zu senkrechten Schlieren zu werden. Ausgeblendet wird nur nach v, weich über eine Stufe
    //   (keine harte Kante je Bildspalte).
    const float dens2 = (float)(1 << (2 * wt_dsh));
    const float fv2 = (dtf != 0 ? eh2 * dtf * dtf : eh2) * dens2;   // dtf = 1/Zeilen (bzw. etwas mehr am Rand)
    float fu2;
    {
        const float rx = (float)a->wx * (1.0f / 65536.0f) - C.x, ry = (float)a->wy * (1.0f / 65536.0f) - C.y;
        const int axw0 = (int)(wi >> 8 & 255);
        const float rl2 = rx * rx + ry * ry + 1e-6f, c = (axw0 >= 128 ? rx * rx : ry * ry) / rl2;   // cos² zwischen Strahl und Normale
        fu2 = across2 / (c > 0.01f ? c : 0.01f) * dens2;
    }
    const float lgv = fv2 > 1.0f ? 0.5f * fast_log2(fv2) : 0, lgu = fu2 > 1.0f ? 0.5f * fast_log2(fu2) : 0;
    const float vmax = C.quality == 0 ? 3.75f : 4.75f;   // ab hier (Stufe 4 bzw. 3) ausgeblendet
    if (lgv >= vmax) return false;
    if (lgv > vmax - 1.0f) w = (int)((float)w * (vmax - lgv));
    if (w < 6) return false;
    int L = (int)(lgv + 0.75f), La = (int)(lgu + 0.75f);
    if (L > 4) L = 4;
    if (La < L) La = L;
    if (La > WT_LV - 1) La = WT_LV - 1;
    static const int WLV[5] = {256, 224, 194, 170, 150};   // weiter weg weicher: die Wand soll zum weichen Gelände passen
    w = w * WLV[L] >> 8;
    const int sh = 16 - wt_dsh + L, bits = WT_BITS - La, msk = (1 << (WT_BITS - L)) - 1, sh0 = 16 - wt_dsh;
    const int shu = 16 - wt_dsh + La, msku = (1 << (WT_BITS - La)) - 1;
    int32_t X = a->wx + (int32_t)((b->wx - a->wx) * t0), Y = a->wy + (int32_t)((b->wy - a->wy) * t0);
    int32_t H = a->wh + (int32_t)((b->wh - a->wh) * t0);
    const int32_t dX = (int32_t)((b->wx - a->wx) * dtf), dY = (int32_t)((b->wy - a->wy) * dtf), dH = (int32_t)((b->wh - a->wh) * dtf);
    // Wandachse: Normale entlang x -> u = y; dazwischen pixelweise per Bayer-Schwelle in Weltkoordinaten (kein Doppelbild)
    const int axw = (int)(wi >> 8 & 255);
    // Harter Wechsel der Projektion: Die Kacheln sind waagrecht geschichtet, v (Höhe) läuft durch – ein Sprung in u fällt
    // kaum auf, eine pixelweise Mischung beider Projektionen sähe dagegen fleckig aus. Nur ein schmales Band wird gemischt.
    const int amode = axw >= 148 ? 1 : axw <= 108 ? 0 : 2;
    const int axd = (axw - 108) * 255 / 40;   // im Übergang: Anteil der Projektion entlang y
    // Lippe (Farbe von oben hängt 1..4 Kacheltexel über die Kante, darunter ein Texel Schatten) und Fuß (dunkler)
    const int top = (int)(wi >> 16 & 255), foot = (int)(wi >> 24);
    const int32_t frng = 3 << 16;                        // Fuß: 3 Welteinheiten
    const int fk = wt_foot * 70 >> 8;                   // bis ~27 % dunkler
    const int lipk = 256 - (wt_lip * 96 >> 8);          // Schattenkante
    int32_t htop = INT32_MAX, hlip = INT32_MAX, hft = INT32_MIN, FK = 0, dFK = 0;
    if (wt_lip && top) { htop = top * WTR.hfix; hlip = htop - (5 << sh0); }
    if (wt_foot && foot) {
        // Fuß-Abdunklung läuft linear mit H: Faktor (1/256 · 65536) und Schritt je Zeile statt einer Division je Pixel
        const float fkr = (float)fk * (1.0f / 3.0f);
        hft = foot * WTR.hfix + frng;
        FK = (int32_t)(65536.0f * 256.0f - fkr * (float)(hft - H)); dFK = (int32_t)(fkr * (float)dH);
    }
    const wt_row r = {bits, msk, sh, shu, msku, sh0, amode, axd, w, htop, hlip, hft, lipk, fk, FK, dFK, dR, dG, dB, dZ, dX, dY, dH,
                      wt_warp(WT_WV, X + Y), wt_warp(WT_WU, H + (dH >> 1) * (n - 1))};
    if (C.quality == 0) wt_rows(d, zp, fw, n, WTL8[wi & 15][La][L], NULL, true, &r, R, G, B, Z, X, Y, H);
    else wt_rows(d, zp, fw, n, NULL, WTL[wi & 15][La][L], false, &r, R, G, B, Z, X, Y, H);
    return true;
}

// --- Oberflächen zeichnen (Material überall) -------------------------------------------------------------------------------
// Jede Spanne wird Pixel für Pixel aus ihrem Material texturiert. Leitsatz: Alles, was das Aussehen eines Pixels bestimmt,
// hängt nur von seinem Weltort ab (x, y, Höhe) – nie davon, wo die Tiefenschritte seiner Bildspalte gerade liegen. Sonst zieht
// jede Spalte ihre eigene Entscheidung über viele Zeilen (senkrechte Striche an Hängen und Klippen):
//   * Projektion nach der Neigung der Spanne (triplanar, Geiss 2007): flach die Boden-Kachel (u = x, v = y), steil die
//     Wand-Kachel (u entlang der Wand, v = Höhe), dazwischen beide gemischt (Qualität 0: weltverankert gerastert).
//   * Material je Pixel nur an Grenzen (Bit 7 der Materialkarte), sonst eins je Spanne. Die Grenze wird pro Pixel mit einem
//     weichen, weltverankerten Versatz (±0,75 Texel) nachgeschlagen: organisch statt in Texelstufen.
//   * Stufe der Rip-Map je Achse aus dem Fußabdruck des Pixels (längs des Strahls ein Zeilenschritt, quer die Spaltenbreite).
//   * Die Kachel moduliert relativ (Kachel / ihr Mittel) die schon beleuchtete und vernebelte Farbe der Spanne.
#define SS0 1.0f   // Steigung (Höhe/Weite), ab der die Wand-Kachel einsetzt (45°) …
#define SS1 2.4f   // … und allein gilt (~67°)
static int8_t SJX[128 * 128], SJY[128 * 128];   // Grenz-Zittern je 1/8 Texel, in 1/128 Texel (Periode 16 Texel)
static bool sj_ready;
static void sj_init(void) {
    // zwei Oktaven Wertrauschen (Gitter 1 und 1/2 Texel), nahtlos über die Periode
    static float lat[2][2][32 * 32];
    uint32_t seed = 0x51F15EEDu;
    for (int ax = 0; ax < 2; ax++)
        for (int o = 0; o < 2; o++)
            for (int i = 0; i < 32 * 32; i++) { seed = seed * 1664525u + 1013904223u; lat[ax][o][i] = (float)(seed >> 8) / 16777216.0f * 2 - 1; }
    for (int y = 0; y < 128; y++)
        for (int x = 0; x < 128; x++) {
            float v[2] = {0, 0};
            for (int o = 0; o < 2; o++) {
                const int g = o ? 32 : 16, cs = 128 / g;
                const int gx = x / cs, gy = y / cs;
                float tx = (float)(x % cs) / cs, ty = (float)(y % cs) / cs;
                tx = tx * tx * (3 - 2 * tx); ty = ty * ty * (3 - 2 * ty);
                for (int ax = 0; ax < 2; ax++) {
                    const float *L = lat[ax][o];
                    float a = L[gy * g + gx], b = L[gy * g + (gx + 1) % g], c = L[((gy + 1) % g) * g + gx], d = L[((gy + 1) % g) * g + (gx + 1) % g];
                    v[ax] += (o ? 0.35f : 0.65f) * ((a + (b - a) * tx) * (1 - ty) + (c + (d - c) * tx) * ty);
                }
            }
            SJX[y * 128 + x] = (int8_t)clampi((int)(v[0] * 120.0f), -96, 96);
            SJY[y * 128 + x] = (int8_t)clampi((int)(v[1] * 120.0f), -96, 96);
        }
    sj_ready = true;
}
// Material am Weltort (16.16) mit Grenz-Zittern
static inline int sf_mat(const uint8_t *map, int32_t X, int32_t Y) {
    const int j = (int)((uint32_t)Y >> 13 & 127) << 7 | (int)((uint32_t)X >> 13 & 127);
    const int mx = (X + SJX[j] * 512) >> 16, my = (Y + SJY[j] * 512) >> 16;
    return map[(my & (M.h - 1)) * M.w + (mx & (M.w - 1))] & 15;
}

// Bilinear in einer Kachelstufe (Modulation gepackt bzw. Helligkeit); U, V 16.16 Welt, sh = Verschiebung auf Kacheltexel
static inline uint32_t sf_bil(const uint32_t *T, int32_t U, int32_t V, int shu, int mu, int shv, int mv, int bits) {
    U -= 1 << (shu - 1); V -= 1 << (shv - 1);   // Texelmitten
    const int u0 = (U >> shu) & mu, u1 = (u0 + 1) & mu, v0 = (V >> shv) & mv, v1 = (v0 + 1) & mv;
    const uint32_t fu = (uint32_t)(U >> (shu - 8)) & 255, fv = (uint32_t)(V >> (shv - 8)) & 255;
    const uint32_t a = T[v0 << bits | u0], b = T[v0 << bits | u1], c = T[v1 << bits | u0], d = T[v1 << bits | u1];
    const uint32_t ab_rb = (((a & 0xFF00FFu) * (256 - fu) + (b & 0xFF00FFu) * fu) >> 8) & 0xFF00FFu;
    const uint32_t ab_g = (((a & 0x00FF00u) * (256 - fu) + (b & 0x00FF00u) * fu) >> 8) & 0x00FF00u;
    const uint32_t cd_rb = (((c & 0xFF00FFu) * (256 - fu) + (d & 0xFF00FFu) * fu) >> 8) & 0xFF00FFu;
    const uint32_t cd_g = (((c & 0x00FF00u) * (256 - fu) + (d & 0x00FF00u) * fu) >> 8) & 0x00FF00u;
    return ((((ab_rb * (256 - fv) + cd_rb * fv) >> 8) & 0xFF00FFu) | (((ab_g * (256 - fv) + cd_g * fv) >> 8) & 0x00FF00u));
}
static inline int sf_bil8(const uint8_t *T, int32_t U, int32_t V, int shu, int mu, int shv, int mv, int bits) {
    U -= 1 << (shu - 1); V -= 1 << (shv - 1);
    const int u0 = (U >> shu) & mu, u1 = (u0 + 1) & mu, v0 = (V >> shv) & mv, v1 = (v0 + 1) & mv;
    const int fu = (U >> (shu - 8)) & 255, fv = (V >> (shv - 8)) & 255;
    const int ab = T[v0 << bits | u0] * (256 - fu) + T[v0 << bits | u1] * fu, cd = T[v1 << bits | u0] * (256 - fu) + T[v1 << bits | u1] * fu;
    return (ab * (256 - fv) + cd * fv) >> 16;
}

// --- Decals: scharfe Pixelbilder aufs Gelände (Startplatz, Pumpenplätze, Markierungen) -----------------------------------------
// Ein Decal ist ein Bild, das von oben in Weltkoordinaten aufs Gelände projiziert wird (Mitte x, y, Breite size, Drehung ang):
// es folgt jeder Höhe, bleibt bei jeder Nähe ein scharfes Pixelbild (nächster Bildpunkt) und braucht keine Farbkarte. Gezeichnet
// wird es in den Spannen der Oberflächen, die einen Decal-Block berühren (eigener kurzer Durchgang über deren Zeilen).
#define VOX_MAX_DECAL 64
typedef struct { const dg_image *img; float x, y, size, ca, sa; } vox_dec;
static vox_dec DEC[VOX_MAX_DECAL];
static int n_dec;
static void dec_raster(int k) {
    const vox_dec *q = &DEC[k];
    const float r = q->size * 0.7072f + 1.0f;
    const int x0 = ifloor(q->x - r), x1 = ifloor(q->x + r), y0 = ifloor(q->y - r), y1 = ifloor(q->y + r);
    const int bw = M.w >> 3;
    for (int y = y0; y <= y1; y++)
        for (int x = x0; x <= x1; x++) {
            const float dx = (float)x + 0.5f - q->x, dy = (float)y + 0.5f - q->y;
            const float u = (dx * q->ca + dy * q->sa) / q->size, v = (-dx * q->sa + dy * q->ca) / q->size;
            const float lim = 0.5f + 1.0f / q->size;   // ein Texel Rand: der Texel kann teilweise bedeckt sein
            if (u < -lim || u > lim || v < -lim || v > lim) continue;
            const int t = (y & (M.h - 1)) * M.w + (x & (M.w - 1));
            M.dec[t] = (uint8_t)(k + 1);
            M.dblk[((y & (M.h - 1)) >> 3) * bw + ((x & (M.w - 1)) >> 3)] = 1;
        }
}
void vox_decal_clear(void) {
    vg_dirty |= VG_DEC;
    n_dec = 0;
    if (M.dec) memset(M.dec, 0, (size_t)M.w * M.h);
    if (M.dblk) memset(M.dblk, 0, (size_t)(M.w >> 3) * (M.h >> 3));
}
bool vox_decal_add(const dg_image *img, float x, float y, float size, float ang) {
    if (!M.w || !img || !img->px || img->w <= 0 || img->h <= 0 || size < 0.25f || n_dec >= VOX_MAX_DECAL) return false;
    if (!M.dec) { n_dec = 0; M.dec = calloc((size_t)M.w * M.h, 1); }   // neue Karte: alte Decals sind weg
    if (!M.dblk) M.dblk = calloc((size_t)(M.w >> 3) * (M.h >> 3), 1);
    if (!M.dec || !M.dblk) return false;
    vg_dirty |= VG_DEC;
    DEC[n_dec] = (vox_dec){img, x, y, size, cosf(ang), sinf(ang)};
    dec_raster(n_dec++);
    return true;
}
// Decal-Bildpunkt am Weltort (16.16): 0x00RRGGBB | 0x01000000, oder 0 (keins / durchsichtig)
static inline uint32_t dec_px(int32_t X, int32_t Y) {
    const int t = ((Y >> 16) & (M.h - 1)) * M.w + ((X >> 16) & (M.w - 1));
    const int k = M.dec[t];
    if (!k) return 0;
    const vox_dec *q = &DEC[k - 1];
    const float dx = wrapd((float)X * (1.0f / 65536.0f) - q->x, M.w), dy = wrapd((float)Y * (1.0f / 65536.0f) - q->y, M.h);
    const float u = (dx * q->ca + dy * q->sa) / q->size + 0.5f, v = (-dx * q->sa + dy * q->ca) / q->size + 0.5f;
    if (!(u >= 0 && u < 1 && v >= 0 && v < 1)) return 0;
    const uint32_t c = q->img->px[(int)(v * (float)q->img->h) * q->img->w + (int)(u * (float)q->img->w)];
    return (c >> 24) >= 128 ? (c & 0xFFFFFF) | 0x01000000u : 0;
}
static inline bool dec_near(int32_t X, int32_t Y) {
    return M.dblk[(((Y >> 16) & (M.h - 1)) >> 3) * (M.w >> 3) + (((X >> 16) & (M.w - 1)) >> 3)] != 0;
}
// Decal über die schon gezeichneten Zeilen einer Spanne legen: Farbe des Bildes, Helligkeit wie das Gelände darunter (Verhältnis
// der Geländefarbe zur ungetönten Kartenfarbe wäre genauer – das Licht steckt aber schon in der Karte), Nebel der Spanne
// Perspektivisch richtig: Zeile y zeigt den Punkt s der Strecke a -> b, für den y − Horizont = focal · (Kamerahöhe − h(s)) / z(s)
// (z, h linear in s). Linear über die Zeilen verteilt (affin) sprünge ein großes Bild an jeder Spannengrenze um ein Stück.
static void dec_rows(int i, int ya, uint32_t *d, int fw, int n, const vox_pt *a, const vox_pt *b, int fog, uint32_t fogcol) {
    const float za = a->z, dz = b->z - a->z, ha = (float)a->wh * (1.0f / 65536.0f), dh = (float)(b->wh - a->wh) * (1.0f / 65536.0f);
    const float f = C.focal, num0 = f * (C.z - ha), den0 = f * dh;
    const float ax = (float)a->wx, ay = (float)a->wy, ex = (float)(b->wx - a->wx), ey = (float)(b->wy - a->wy);
    for (int k = 0; k < n; k++, d += fw) {
        const float e = (float)(ya + k) + 0.5f - hzc[i], den = e * dz + den0;
        float s = den != 0 ? (num0 - e * za) / den : 0;
        s = s < 0 ? 0 : s > 1 ? 1 : s;
        const uint32_t c = dec_px((int32_t)(ax + ex * s), (int32_t)(ay + ey * s));
        if (c) *d = fog ? fogmix(c, fog, fogcol) : c & 0xFFFFFF;
    }
}

typedef struct {
    // Boden-Kachel: Verschiebung/Maske für u (x) und v (y), Zeilenbreite (log2); Zeiger der Spanne bzw. Tabelle je Material
    int tsu, tmu, tsv, tmv, tbits;
    const uint32_t *tt; const uint8_t *tt8;
    const uint32_t *const *ttab; const uint8_t *const *ttab8;
    // Wand-Kachel
    int ssu, smu, ssv, smv, sbits, amode, axd, sh0;
    const uint32_t *ts; const uint8_t *ts8;
    const uint32_t *const *stab; const uint8_t *const *stab8;
    int ws, w;              // Anteil der Wand-Kachel (0..256), Stärke der Modulation (0..256)
    bool tbil, sbil;        // vergrößert (unter ~0,7 Kacheltexeln je Pixel): bilinear statt nächster Texel
    int tdet, sdet;         // dann zusätzlich eine 4× feinere Oktave derselben Kachel (Helligkeit), Stärke 0..128
    bool tdbil, sdbil;      // ganz nah: auch die feine Oktave bilinear
    bool tlum, slum;        // grobe Stufe (≥ 4 Kacheltexel gemittelt): Helligkeit genügt, Farbe ist dort schon ihr Mittel (schneller)
    const uint8_t *map;     // Materialkarte (je Pixel)
    int32_t dR, dG, dB, dZ, dX, dY, dH;
    int32_t tuw, tvw, svw, suw;   // Verzerrung je Spanne (Qualität 0)
} sf_row;
#define SF_STRIDE (WT_LV * WT_LV)   // Abstand zweier Materialien in STL/WTL (Zeiger)
static inline __attribute__((always_inline)) void sf_rows(uint32_t *d, uint16_t *zp, int fw, int n, const sf_row *p, const bool lum,
                                                          const int mode, const bool permat, int32_t R, int32_t G, int32_t B, int32_t Z,
                                                          int32_t X, int32_t Y, int32_t H) {
    // Alles in lokale Werte: die Schreibzugriffe aufs Bild könnten sonst (für den Compiler) *p ändern -> jedes Feld je Pixel neu laden
    const int32_t dR = p->dR, dG = p->dG, dB = p->dB, dZ = p->dZ, dX = p->dX, dY = p->dY, dH = p->dH;
    const int w = p->w, ws = p->ws, sh1 = p->sh0 + 1;
    const int tsu = p->tsu, tmu = p->tmu, tsv = p->tsv, tmv = p->tmv, tbits = p->tbits;
    const int ssu = p->ssu, smu = p->smu, ssv = p->ssv, smv = p->smv, sbits = p->sbits, amode = p->amode, axd = p->axd;
    const int32_t tuw = p->tuw, tvw = p->tvw, svw = p->svw, suw = p->suw;
    const bool tbil = p->tbil, sbil = p->sbil, tdbil = p->tdbil, sdbil = p->sdbil;
    const int tdet = p->tdet, sdet = p->sdet;
    const uint32_t *const tt0 = p->tt, *const ts0 = p->ts;
    const uint8_t *const tt80 = p->tt8, *const ts80 = p->ts8;
    const uint32_t *const *const ttab = p->ttab, *const *const stab = p->stab;
    const uint8_t *const *const ttab8 = p->ttab8, *const *const stab8 = p->stab8;
    const uint8_t *const map = p->map;
#define TIDX(U_, V_) (((int)((V_) >> tsv) & tmv) << tbits | (((U_) >> tsu) & tmu))
#define SIDX(U_, V_) (((int)((V_) >> ssv) & smv) << sbits | (((U_) >> ssu) & smu))
    for (int y = 0; y < n; y++, d += fw, zp += fw) {
        const uint32_t *tt = tt0, *ts = ts0;
        const uint8_t *tt8 = tt80, *ts8 = ts80;
        if (permat) {
            const int id = sf_mat(map, X, Y);
            if (mode != 1) { tt8 = ttab8[id * SF_STRIDE]; if (!lum) tt = ttab[id * SF_STRIDE]; }
            if (mode != 0) { ts8 = stab8[id * SF_STRIDE]; if (!lum) ts = stab[id * SF_STRIDE]; }
        }
        int32_t tU = 0, tV = 0, sU = 0, sV = 0;
        bool tv_ = false, sv_ = false;   // Boden- bzw. Wand-Kachel wird gelesen
        bool side = mode == 1;
        if (mode == 2 && lum) {   // Qualität 0: eine der beiden Projektionen je 2×2 Kacheltexel, weltverankert gerastert
            const int q = (int)(((-H) >> sh1) * 29 + (X >> sh1) * 13 + (Y >> sh1) * 7) & 255;
            side = WT_NOISE[q] < ws;
        }
        // Boden: u = x, v = y (leicht verzerrt: kein Kachelraster auf großen Wiesen)
        if (mode != 1 && !(mode == 2 && lum && side)) {
            tU = X + tuw; tV = Y + tvw;   // Verzerrung je Spanne (sie ändert sich erst über viele Welteinheiten)
            tv_ = true;
        }
        // Wand: u entlang der Wand, v = Höhe
        if (mode != 0 && !(mode == 2 && lum && !side)) {
            int32_t U = amode == 1 ? Y : X;
            if (amode == 2) {   // Wandrichtung im Übergang: eine der beiden Achsen, weltverankert gerastert
                const int q = (int)(((-H) >> sh1) * 13 + ((X + Y) >> sh1)) & 255;
                U = WT_NOISE[q] < axd ? Y : X;
            }
            sV = -(H + svw); sU = U + suw;
            sv_ = true;
        }
        int r, g, bl;
        if (lum) {
            int m = 128;
            if (tv_ && tt8) m = tbil ? sf_bil8(tt8, tU, tV, tsu, tmu, tsv, tmv, tbits) : tt8[TIDX(tU, tV)];
            else if (sv_ && ts8) m = sbil ? sf_bil8(ts8, sU, sV, ssu, smu, ssv, smv, sbits) : ts8[SIDX(sU, sV)];
            const int k = w >= 256 ? m << 1 : 256 + ((m - 128) * w >> 7);
            r = (R >> 16) * k >> 8; g = (G >> 16) * k >> 8; bl = (B >> 16) * k >> 8;
        } else {
            uint32_t m;
            const uint32_t mt = !(tv_ && tt) ? 0x808080u : tbil ? sf_bil(tt, tU, tV, tsu, tmu, tsv, tmv, tbits) : tt[TIDX(tU, tV)];
            const uint32_t ms = !(sv_ && ts) ? 0x808080u : sbil ? sf_bil(ts, sU, sV, ssu, smu, ssv, smv, sbits) : ts[SIDX(sU, sV)];
            if (mode == 0) m = mt;
            else if (mode == 1) m = ms;
            else m = ((((mt & 0xFF00FFu) * (uint32_t)(256 - ws) + (ms & 0xFF00FFu) * (uint32_t)ws) >> 8) & 0xFF00FFu) |
                     ((((mt & 0x00FF00u) * (uint32_t)(256 - ws) + (ms & 0x00FF00u) * (uint32_t)ws) >> 8) & 0x00FF00u);
            int kr, kg, kb;
            if (w >= 256) { kr = (int)(m >> 15 & 510); kg = (int)(m >> 7 & 510); kb = (int)(m << 1 & 510); }
            else {
                kr = 256 + (((int)(m >> 16 & 255) - 128) * w >> 7); kg = 256 + (((int)(m >> 8 & 255) - 128) * w >> 7);
                kb = 256 + (((int)(m & 255) - 128) * w >> 7);
            }
            // nah: feinere Oktave (vier Kacheltexel je Texel der Stufe 0) – scharf statt weich vergrößert
            if (tdet && tv_ && tt8 && mode != 1) {
                const int32_t du = (tU << 2) + 0x2A0000, dv = (tV << 2) + 0x170000;
                const int m8 = tdbil ? sf_bil8(tt8, du, dv, tsu, tmu, tsv, tmv, tbits) : tt8[TIDX(du, dv)];
                const int kd = 256 + ((m8 - 128) * tdet >> 7);
                kr = kr * kd >> 8; kg = kg * kd >> 8; kb = kb * kd >> 8;
            } else if (sdet && sv_ && ts8 && mode != 0) {
                const int32_t du = (sU << 2) + 0x2A0000, dv = (sV << 2) + 0x170000;
                const int m8 = sdbil ? sf_bil8(ts8, du, dv, ssu, smu, ssv, smv, sbits) : ts8[SIDX(du, dv)];
                const int kd = 256 + ((m8 - 128) * sdet >> 7);
                kr = kr * kd >> 8; kg = kg * kd >> 8; kb = kb * kd >> 8;
            }
            r = (R >> 16) * kr >> 8; g = (G >> 16) * kg >> 8; bl = (B >> 16) * kb >> 8;
        }
        *d = (uint32_t)(r > 255 ? 255 : r) << 16 | (uint32_t)(g > 255 ? 255 : g) << 8 | (uint32_t)(bl > 255 ? 255 : bl);
        *zp = (uint16_t)(Z >> 8);
        R += dR; G += dG; B += dB; Z += dZ; X += dX; Y += dY; H += dH;
    }
#undef TIDX
#undef SIDX
}

#ifdef SURF_PROF
static uint64_t SPC[8], SPN[8], SPS[8];   // Takte, Pixel, Spannen je Fall: 0 schlank, 1 allgemein, 2 Nahebene, 3 abgelehnt, 4 plain
static void sp_dump(void) {
    static const char *nm[] = {"top", "side", "plane", "permat", "mix"};
    for (int k = 0; k < 5; k++) fprintf(stderr, "prof %-8s spans=%llu px=%llu cyc=%llu cyc/px=%.1f%c", nm[k], (unsigned long long)SPS[k],
                                        (unsigned long long)SPN[k], (unsigned long long)SPC[k], SPN[k] ? (double)SPC[k] / SPN[k] : 0.0, 10);
}
#endif
// Stufe der Rip-Map aus dem Fußabdruck (Kacheltexel je Pixel, quadriert): knapp unter einem Texel je Pixel bleibt scharf
static inline float rip_lg2(float f2) { return f2 > 1.0f ? 0.5f * fast_log2(f2) : 0; }
// Pixel-Look: eine Stufe erst später gröber (schärfer, die Kacheltexel bleiben als Pixel lesbar); weich: früher (ruhiger)
static inline int rip_lv(float lg) { int L = (int)(lg + (st_smooth ? 0.6f : 0.35f)); return L > WT_LV - 1 ? WT_LV - 1 : L; }

// Oberfläche einer Spanne (Verlauf schon vorbereitet wie bei span_wtex). false = kein Material/zu weit: span() wie gewohnt
static __attribute__((noinline)) bool span_surf(int i, int ya, uint32_t *d, uint16_t *zp, int fw, int n, const vox_pt *a, const vox_pt *b,
                                                float len, float t0, float dtf, int32_t R, int32_t G, int32_t B, int32_t dR, int32_t dG,
                                                int32_t dB, int32_t Z, int32_t dZ, float across2) {
    const int ma = a->mi, mb = b->mi;
    const int id = (ma & 15) ? ma & 15 : mb & 15;
    if (!id || (a->z > SR.zmax && b->z > SR.zmax)) return false;
    // jenseits der Boden-Kacheln (Gerät: ztop) und keine Wand in der Nähe (Wandinfo 0 an beiden Enden): nichts zu tun – ohne die
    // Gleitkomma-Rechnung je Spanne (auf dem Miyoo der größere Teil der Kosten)
    if (a->z > SR.ztop && b->z > SR.ztop && !a->wi && !b->wi && !(n_dec && M.dblk && (dec_near(a->wx, a->wy) || dec_near(b->wx, b->wy))))
        return false;
    const bool ceil = (ma | mb) & 0x40;   // Bit 6: Decke (Materialkarte der Decke)
    bool permat = ((ma | mb) & 0x80) || ((ma & 15) && (mb & 15) && ((ma ^ mb) & 15));
    const float ex = (float)(b->wx - a->wx) * (1.0f / 65536.0f), ey = (float)(b->wy - a->wy) * (1.0f / 65536.0f);
    const float eh = (float)(b->wh - a->wh) * (1.0f / 65536.0f);
    const float hor2 = ex * ex + ey * ey, eh2 = eh * eh;
    const float gx = (a->gx + b->gx) * 0.5f, gy = (a->gy + b->gy) * 0.5f;
    // Neigung: über mehrere Zeilen die der Spanne selbst (sie IST die gezeichnete Fläche), in einer Zeile das Kartengefälle
    const float sl2 = len >= 1.0f || len <= -1.0f ? (hor2 > 1e-10f ? eh2 / hor2 : 1e6f) : gx * gx + gy * gy;
    // Gerät (Qualität 0): Wand-Kachel erst ab ~58° (wie die alte Wandtextur) – Wiesenhänge bleiben Boden, das spart die Mischung
    const float ss0 = C.quality == 0 ? 1.6f : SS0, ss1 = C.quality == 0 ? 3.0f : SS1;
    int ws = 0;
    if (sl2 > ss0 * ss0) {
        if (sl2 >= ss1 * ss1) ws = 256;
        else { const float t = (sqrtf(sl2) - ss0) / (ss1 - ss0); ws = (int)(t * t * (3.0f - 2.0f * t) * 256.0f); }
    }
    // Klippe ins Wasser: ein Ende liegt im Wasser und trägt die Farbe des Grundes (blau getönt). Über die Wand gezogen gäbe das
    // je Spalte andere blaue Schlieren – die Wand bekommt die Farbe ihres trockenen Endes.
    if (ws > 128 && ((ma ^ mb) & 0x20)) {
        const uint32_t c = (ma & 0x20) ? b->c : a->c;
        R = (int32_t)(c >> 16 & 255) << 16 | 0x8000; G = (int32_t)(c >> 8 & 255) << 16 | 0x8000; B = (int32_t)(c & 255) << 16 | 0x8000;
        dR = dG = dB = 0;
    }
    // Stärke: verblasst im Nebel
    int w = SR.k * (256 - fog_of(a->z < b->z ? a->z : b->z)) >> 8;
    if (w < 6) return false;
    const bool lum = C.quality == 0;
    const float rx = (float)a->wx * (1.0f / 65536.0f) - C.x, ry = (float)a->wy * (1.0f / 65536.0f) - C.y, rl2 = rx * rx + ry * ry + 1e-6f;
    sf_row p;
    p.tt = NULL; p.tt8 = NULL; p.ts = NULL; p.ts8 = NULL; p.tbil = p.sbil = p.tdbil = p.sdbil = false; p.tdet = p.sdet = 0;
    p.tlum = p.slum = lum;
    p.amode = 0; p.axd = 0; p.ws = 0;
    p.map = ceil && M.smatc ? M.smatc : M.smat;
    // --- Boden-Kachel: Fußabdruck je Achse (Zeilenschritt längs + Spaltenbreite quer, auf die Achsen projiziert) ---
    int wt = 256 - ws;   // Anteil der Boden-Kachel
    if (wt > 0 && a->z > SR.ztop && b->z > SR.ztop) wt = 0;
    if (wt > 0) {
        // Fußabdruck nur aus Weltgrößen (Entfernung, Blickrichtung, Flächenneigung) – nicht aus der Spanne: deren Länge
        // hängt davon ab, wo die Tiefenschritte der Spalte liegen, und eine Stufenwahl daraus springt von Spalte zu Spalte.
        // Quer: Spaltenbreite in der Welt; längs: dieselbe, geteilt durch den Sinus des Einfallswinkels.
        const float dens = (float)(1 << st_dsh);
        const vox_pt *q = (ma & 15) ? a : b;   // sichtbarer Abtastpunkt (verdeckte haben kein Gefälle)
        const float qgx = q->gx, qgy = q->gy;
        const float qx = (float)q->wx * (1.0f / 65536.0f) - C.x, qy = (float)q->wy * (1.0f / 65536.0f) - C.y;
        const float qh = (float)q->wh * (1.0f / 65536.0f) - C.z, ql2 = qx * qx + qy * qy + 1e-6f;
        const float cosi = fabsf(-qgx * qx - qgy * qy + qh) / sqrtf((qgx * qgx + qgy * qgy + 1.0f) * (ql2 + qh * qh));
        const float acr = sqrtf(across2), il = 1.0f / sqrtf(ql2);
        const float alg = acr / (cosi > 0.03f ? cosi : 0.03f);
        const float ux = fabsf(qx) * il, uy = fabsf(qy) * il;
        const float fu = (alg * ux + acr * uy) * dens, fv = (alg * uy + acr * ux) * dens;
        const float lu = rip_lg2(fu * fu), lv = rip_lg2(fv * fv), lmin = lu < lv ? lu : lv;
        if (lmin >= SR.lt1) wt = 0;   // so grob: die Kachel ist dort nur noch ihr Mittel
        else {
            if (lmin > SR.lt0) wt = (int)((float)wt * (SR.lt1 - lmin));
            const int Lu = rip_lv(lu), Lv = rip_lv(lv);
            p.tsu = 16 - st_dsh + Lu; p.tmu = (WT_N >> Lu) - 1; p.tbits = WT_BITS - Lu;
            p.tsv = 16 - st_dsh + Lv; p.tmv = (WT_N >> Lv) - 1;
            p.tt = STL[id][Lu][Lv]; p.tt8 = STL8[id][Lu][Lv];
            p.tlum = lum || (Lu >= 2 && Lv >= 2);
            // bilinear, sobald eine Achse vergrößert ist (streifend: längs gemittelt, quer vergrößert – sonst breite Blöcke)
            p.tbil = (fu < 0.7f || fv < 0.7f) && !lum && st_smooth;
            if (fu < 0.6f && fv < 0.6f && !lum && st_smooth) {   // Detail-Oktave blendet mit der Vergrößerung ein (stufenlos über die Entfernung)
                const float f = fu > fv ? fu : fv;
                p.tdet = f > 0.6f ? 0 : f < 0.2f ? 72 : (int)((0.6f - f) * 180.0f);
                if (f < 0.08f) p.tdet = (int)((float)p.tdet * (f > 0.02f ? (f - 0.02f) * (1.0f / 0.06f) : 0));   // extrem nah: ausblenden
                p.tdbil = f < 0.3f;
            }
            p.ttab = &STL[0][Lu][Lv]; p.ttab8 = &STL8[0][Lu][Lv];
        }
    }
    // --- Wand-Kachel ---
    int wsd = ws;
    if (wsd > 0 && WTR.on) {
        const float dens2 = (float)(1 << (2 * wt_dsh));
        // Wandrichtung: aus der Wandinfo, sonst aus dem Gefälle bzw. der Spanne (Normale ≈ ihr waagrechter Anteil)
        int axw;
        const uint32_t wi = a->wi ? a->wi : b->wi;
        if (wi) axw = (int)(wi >> 8 & 255);
        else {
            float nx = gx, ny = gy;
            if (nx * nx + ny * ny < 1e-6f) { nx = ex; ny = ey; }
            const float n2 = nx * nx + ny * ny;
            axw = n2 > 1e-8f ? (int)(nx * nx / n2 * 255.0f + 0.5f) : 128;
        }
        const float fv2 = (dtf != 0 ? eh2 * dtf * dtf : eh2) * dens2;
        const float c = (axw >= 128 ? rx * rx : ry * ry) / rl2;   // cos² zwischen Strahl und Wandnormale
        const float fu2 = across2 / (c > 0.01f ? c : 0.01f) * dens2;
        const float lgv = rip_lg2(fv2), lgu = rip_lg2(fu2);
        const float vmax = SR.lt1 + 0.5f;
        if (lgv >= vmax) wsd = 0;
        else {
            if (lgv > vmax - 1.0f) wsd = (int)((float)wsd * (vmax - lgv));
            int L = rip_lv(lgv), La = rip_lv(lgu);
            if (L > 4) L = 4;
            if (La < L) La = L;
            p.ssv = 16 - wt_dsh + L; p.smv = (WT_N >> L) - 1; p.sbits = WT_BITS - La;
            p.ssu = 16 - wt_dsh + La; p.smu = (WT_N >> La) - 1;
            p.amode = axw >= 148 ? 1 : axw <= 108 ? 0 : 2;
            p.axd = (axw - 108) * 255 / 40;
            p.ts = WTL[id][La][L]; p.ts8 = WTL8[id][La][L];
            p.slum = lum || st_sidelum || (La >= 2 && L >= 2);
            p.sbil = (fv2 < 0.49f || fu2 < 0.49f) && !lum && st_smooth;
            if (fv2 < 0.36f && fu2 < 0.36f && !lum && st_smooth) {
                const float f = sqrtf(fv2 > fu2 ? fv2 : fu2);
                p.sdet = f > 0.6f ? 0 : f < 0.2f ? 72 : (int)((0.6f - f) * 180.0f);
                if (f < 0.08f) p.sdet = (int)((float)p.sdet * (f > 0.02f ? (f - 0.02f) * (1.0f / 0.06f) : 0));
                p.sdbil = f < 0.3f;
            }
            p.stab = &WTL[0][La][L]; p.stab8 = &WTL8[0][La][L];
        }
    } else wsd = 0;
    p.sh0 = 16 - wt_dsh;
    // Materialgrenze je Pixel nur nah (feine Stufe): fern deckt ein Pixel ohnehin mehrere Kacheltexel, die Grenze darf dort an den
    // Abtastpunkten liegen (ein Material je Spanne) – sonst liefe ein Drittel der Wiese (Blumeninseln) durch die teure Schleife
    // Nur Boden: eine Wand zeigt ohnehin ein Material (die Grenze Kiesboden/Felswand läge sonst an jeder Stollenwand); Gerät nie
    if (permat && (lum || ws >= 128 || !(wt > 0 && p.tt && p.tsu - (16 - st_dsh) <= 1))) permat = false;
    // Ohne Wand-Kachel (keine, zu weit) trägt die Boden-Kachel nur ihren Anteil – nie die Boden-Kachel senkrecht über eine Wand
    // ziehen (dort wäre sie zu Strichen gestreckt)
    const bool hast = wt > 0 && (permat || p.tt), hass = wsd > 0 && (permat || p.ts);
    if (!hast && !hass) return false;
    int mode;
    if (hast && hass) {
        // Anteil der Seite an der Mischung; die Stärke folgt beiden Anteilen (ausgeblendete Teile modulieren nicht)
        const int tot = wt + wsd;
        mode = 2; p.ws = wsd * 256 / tot; w = w * (tot > 256 ? 256 : tot) >> 8;
        if (p.ws >= 250) mode = 1;
        else if (p.ws <= 6) mode = 0;
    } else if (hast) { mode = 0; w = w * wt >> 8; }
    else { mode = 1; w = w * wsd >> 8; }
    if (w < 6) return false;
    p.w = w;
    // Spanne kürzer als eine Zeile (fern): der Weltort der gezeichneten Zeile liegt zwischen den Enden, nicht auf a – sonst springt
    // das Muster (Kachel, Decal) von Tiefenschritt zu Tiefenschritt in Stufen
    if (dtf == 0 && (len > 1e-3f || len < -1e-3f)) {
        t0 = ((float)ya + 0.5f - a->y) / len;
        t0 = t0 < 0 ? 0 : t0 > 1 ? 1 : t0;
    }
    int32_t X = a->wx + (int32_t)((b->wx - a->wx) * t0), Y = a->wy + (int32_t)((b->wy - a->wy) * t0);
    int32_t H = a->wh + (int32_t)((b->wh - a->wh) * t0);
    p.dX = (int32_t)((b->wx - a->wx) * dtf); p.dY = (int32_t)((b->wy - a->wy) * dtf); p.dH = (int32_t)((b->wh - a->wh) * dtf);
    p.dR = dR; p.dG = dG; p.dB = dB; p.dZ = dZ;
    {   // Verzerrung je Spanne (Mitte)
        const int32_t Xm = X + (p.dX >> 1) * (n - 1), Ym = Y + (p.dY >> 1) * (n - 1), Hm = H + (p.dH >> 1) * (n - 1);
        p.tuw = wt_warp(WT_WV, Ym) >> 1; p.tvw = wt_warp(WT_WV, Xm + 0x530000) >> 1;
        p.svw = wt_warp(WT_WV, Xm + Ym); p.suw = wt_warp(WT_WU, Hm);
    }
    // Vor dem ersten Tiefenschritt einer Spalte (oder einer Spanne ohne Höhe): beide Enden fallen zusammen, die Spanne reicht aber
    // über viele Zeilen (Kamera nah am Gelände). Dann je Zeile den Weltort aus dem Strahl auf der Ebene des Abtastpunkts –
    // sonst stünde eine Spalte lang derselbe Texel (senkrechte Striche) und der Tiefenpuffer wäre flach.
    // nur Böden (Decken in Höhlen sind gerundet: die Ebene durch den Abtastpunkt läge dort falsch, und vox_pick liest die Tiefe)
    const bool plane = n > 2 && len > -1.0f && len < 1.0f && i >= 0 && !ceil;
    uint32_t *const d0 = d;   // die schlanken Schleifen schieben d weiter – der Decal-Durchgang braucht den Anfang
    const float hw = (float)a->wh * (1.0f / 65536.0f), zcap = a->z < b->z ? a->z : b->z;
#define SFR(L_, M_, P_) sf_rows(d_, zp_, fw, n_, &p, L_, M_, P_, R, G, B, Z_, X_, Y_, H)
#define SFALL()                                                                                                               if (lum) {                                                                                                                    if (permat) { if (mode == 0) SFR(true, 0, true); else if (mode == 1) SFR(true, 1, true); else SFR(true, 2, true); }         else { if (mode == 0) SFR(true, 0, false); else if (mode == 1) SFR(true, 1, false); else SFR(true, 2, false); }        } else {                                                                                                                      if (permat) { if (mode == 0) SFR(false, 0, true); else if (mode == 1) SFR(false, 1, true); else SFR(false, 2, true); }         else { if (mode == 0) SFR(false, 0, false); else if (mode == 1) SFR(false, 1, false); else SFR(false, 2, false); }      }
#ifdef SURF_PROF
    const uint64_t c0_ = __builtin_readcyclecounter();
    const int cat_ = plane ? 2 : permat ? 3 : mode == 0 ? 0 : mode == 1 ? 1 : 4;
#endif
    if (!plane && mode == 0 && !permat && !p.tbil && !p.tdet) {
        // häufigster Fall (Boden eines Materials, nicht vergrößert): schlanke Schleife – wenige Werte, keine Zweige
        const int32_t dX = p.dX, dY = p.dY, tuw = p.tuw, tvw = p.tvw;
        const int tsu = p.tsu, tmu = p.tmu, tsv = p.tsv, tmv = p.tmv, tbits = p.tbits;
        if (p.tlum) {
            const uint8_t *T = p.tt8;
            const int wk = w >= 256 ? 256 : w;
            for (int y = 0; y < n; y++, d += fw, zp += fw) {
                const int m = T[((int)((Y + tvw) >> tsv) & tmv) << tbits | (((X + tuw) >> tsu) & tmu)];
                const int k = 256 + ((m - 128) * wk >> 7);
                const int r = (R >> 16) * k >> 8, g = (G >> 16) * k >> 8, bl = (B >> 16) * k >> 8;
                *d = (uint32_t)(r > 255 ? 255 : r) << 16 | (uint32_t)(g > 255 ? 255 : g) << 8 | (uint32_t)(bl > 255 ? 255 : bl);
                *zp = (uint16_t)(Z >> 8);
                R += dR; G += dG; B += dB; Z += dZ; X += dX; Y += dY;
            }
        } else {
            const uint32_t *T = p.tt;
            const int wk = w >= 256 ? 256 : w;
            for (int y = 0; y < n; y++, d += fw, zp += fw) {
                const uint32_t m = T[((int)((Y + tvw) >> tsv) & tmv) << tbits | (((X + tuw) >> tsu) & tmu)];
                int kr, kg, kb;
                if (wk >= 256) { kr = (int)(m >> 15 & 510); kg = (int)(m >> 7 & 510); kb = (int)(m << 1 & 510); }
                else {
                    kr = 256 + (((int)(m >> 16 & 255) - 128) * wk >> 7); kg = 256 + (((int)(m >> 8 & 255) - 128) * wk >> 7);
                    kb = 256 + (((int)(m & 255) - 128) * wk >> 7);
                }
                const int r = (R >> 16) * kr >> 8, g = (G >> 16) * kg >> 8, bl = (B >> 16) * kb >> 8;
                *d = (uint32_t)(r > 255 ? 255 : r) << 16 | (uint32_t)(g > 255 ? 255 : g) << 8 | (uint32_t)(bl > 255 ? 255 : bl);
                *zp = (uint16_t)(Z >> 8);
                R += dR; G += dG; B += dB; Z += dZ; X += dX; Y += dY;
            }
        }
    } else if (!plane && mode == 0 && permat && !p.tbil && !p.tdet) {
        // Boden an einer Materialgrenze: Material je Pixel (mit Zittern), sonst wie oben – schlank
        const int32_t dX = p.dX, dY = p.dY, tuw = p.tuw, tvw = p.tvw;
        const int tsu = p.tsu, tmu = p.tmu, tsv = p.tsv, tmv = p.tmv, tbits = p.tbits;
        const uint8_t *map = p.map;
        const int wk = w >= 256 ? 256 : w;
        if (p.tlum) {
            const uint8_t *const *tab = p.ttab8;
            for (int y = 0; y < n; y++, d += fw, zp += fw) {
                const uint8_t *T = tab[sf_mat(map, X, Y) * SF_STRIDE];
                const int m = T ? T[((int)((Y + tvw) >> tsv) & tmv) << tbits | (((X + tuw) >> tsu) & tmu)] : 128;
                const int k = 256 + ((m - 128) * wk >> 7);
                const int r = (R >> 16) * k >> 8, g = (G >> 16) * k >> 8, bl = (B >> 16) * k >> 8;
                *d = (uint32_t)(r > 255 ? 255 : r) << 16 | (uint32_t)(g > 255 ? 255 : g) << 8 | (uint32_t)(bl > 255 ? 255 : bl);
                *zp = (uint16_t)(Z >> 8);
                R += dR; G += dG; B += dB; Z += dZ; X += dX; Y += dY;
            }
        } else {
            const uint32_t *const *tab = p.ttab;
            for (int y = 0; y < n; y++, d += fw, zp += fw) {
                const uint32_t *T = tab[sf_mat(map, X, Y) * SF_STRIDE];
                const uint32_t m = T ? T[((int)((Y + tvw) >> tsv) & tmv) << tbits | (((X + tuw) >> tsu) & tmu)] : 0x808080u;
                const int kr = 256 + (((int)(m >> 16 & 255) - 128) * wk >> 7), kg = 256 + (((int)(m >> 8 & 255) - 128) * wk >> 7);
                const int kb = 256 + (((int)(m & 255) - 128) * wk >> 7);
                const int r = (R >> 16) * kr >> 8, g = (G >> 16) * kg >> 8, bl = (B >> 16) * kb >> 8;
                *d = (uint32_t)(r > 255 ? 255 : r) << 16 | (uint32_t)(g > 255 ? 255 : g) << 8 | (uint32_t)(bl > 255 ? 255 : bl);
                *zp = (uint16_t)(Z >> 8);
                R += dR; G += dG; B += dB; Z += dZ; X += dX; Y += dY;
            }
        }
    } else if (!plane && !lum && !(p.slum && (mode == 1 || p.tlum)) && !permat && (mode == 1 || mode == 2) && !p.tbil && !p.sbil && !p.tdet && !p.sdet
               && (mode == 2 || !st_sidelum)) {
        // Wand bzw. Übergang (Mischung beider Kacheln) – schlank; Wandrichtung im Übergang (amode 2) je 2×2 Kacheltexel gerastert
        const int32_t dX = p.dX, dY = p.dY, dH = p.dH, svw = p.svw, suw = p.suw, tuw = p.tuw, tvw = p.tvw;
        const int ssu = p.ssu, smu = p.smu, ssv = p.ssv, smv = p.smv, sbits = p.sbits, ay = p.amode == 1, ws_ = p.ws;
        const int am2 = p.amode == 2, axd = p.axd, sh1 = p.sh0 + 1;
        const int tsu = p.tsu, tmu = p.tmu, tsv = p.tsv, tmv = p.tmv, tbits = p.tbits;
        const uint32_t *S = p.ts, *T = p.tt;
        const uint8_t *S8 = p.ts8;
        const int wk = w >= 256 ? 256 : w;
        int lidx = -1, kr = 256, kg = 256, kb = 256;   // nah liegen mehrere Zeilen auf einem Kacheltexel: Faktoren wiederverwenden
        for (int y = 0; y < n; y++, d += fw, zp += fw) {
            const bool uy = am2 ? WT_NOISE[(int)(((-H) >> sh1) * 13 + ((X + Y) >> sh1)) & 255] < axd : ay;
            const int sidx = ((int)((-(H + svw)) >> ssv) & smv) << sbits | ((((uy ? Y : X) + suw) >> ssu) & smu);
            if (mode == 1 && sidx == lidx) {
                const int r = (R >> 16) * kr >> 8, g = (G >> 16) * kg >> 8, bl = (B >> 16) * kb >> 8;
                *d = (uint32_t)(r > 255 ? 255 : r) << 16 | (uint32_t)(g > 255 ? 255 : g) << 8 | (uint32_t)(bl > 255 ? 255 : bl);
                *zp = (uint16_t)(Z >> 8);
                R += dR; G += dG; B += dB; Z += dZ; X += dX; Y += dY; H += dH;
                continue;
            }
            lidx = sidx;
            uint32_t m;
            // Übergang: je 2×2 Kacheltexel eine der beiden Projektionen, weltverankert gerastert (Pixelart-Dithering statt zwei Zugriffe
            // und Überblendung); die Wand-Kachel als Helligkeit (st_sidelum) bzw. Farbe
            if (mode == 2 && WT_NOISE[(int)(((-H) >> sh1) * 29 + (X >> sh1) * 13 + (Y >> sh1) * 7) & 255] >= ws_) {
                m = T ? T[((int)((Y + tvw) >> tsv) & tmv) << tbits | (((X + tuw) >> tsu) & tmu)] : 0x808080u;
                lidx = -1;
            } else if (st_sidelum && S8) { const uint32_t l = S8[sidx]; m = l << 16 | l << 8 | l; }
            else m = S[sidx];
            if (wk >= 256) { kr = (int)(m >> 15 & 510); kg = (int)(m >> 7 & 510); kb = (int)(m << 1 & 510); }   // volle Stärke: 2·Kachel
            else {
                kr = 256 + (((int)(m >> 16 & 255) - 128) * wk >> 7); kg = 256 + (((int)(m >> 8 & 255) - 128) * wk >> 7);
                kb = 256 + (((int)(m & 255) - 128) * wk >> 7);
            }
            const int r = (R >> 16) * kr >> 8, g = (G >> 16) * kg >> 8, bl = (B >> 16) * kb >> 8;
            *d = (uint32_t)(r > 255 ? 255 : r) << 16 | (uint32_t)(g > 255 ? 255 : g) << 8 | (uint32_t)(bl > 255 ? 255 : bl);
            *zp = (uint16_t)(Z >> 8);
            R += dR; G += dG; B += dB; Z += dZ; X += dX; Y += dY; H += dH;
        }
    } else if (!plane && (lum || (p.slum && (mode == 1 || p.tlum))) && !permat && (mode == 1 || mode == 2) && !p.tbil && !p.sbil) {
        // Gerät: Wand bzw. Übergang (eine Projektion je 2×2 Kacheltexel) – schlank
        const int32_t dX = p.dX, dY = p.dY, dH = p.dH, svw = p.svw, suw = p.suw, tuw = p.tuw, tvw = p.tvw;
        const int ssu = p.ssu, smu = p.smu, ssv = p.ssv, smv = p.smv, sbits = p.sbits, ay = p.amode == 1, sh1 = p.sh0 + 1, ws_ = p.ws;
        const int am2 = p.amode == 2, axd = p.axd;
        const int tsu = p.tsu, tmu = p.tmu, tsv = p.tsv, tmv = p.tmv, tbits = p.tbits;
        const uint8_t *S8 = p.ts8, *T8 = p.tt8;
        const int wk = w >= 256 ? 256 : w;
        for (int y = 0; y < n; y++, d += fw, zp += fw) {
            int m;
            if (mode == 2 && WT_NOISE[(int)(((-H) >> sh1) * 29 + (X >> sh1) * 13 + (Y >> sh1) * 7) & 255] >= ws_)
                m = T8 ? T8[((int)((Y + tvw) >> tsv) & tmv) << tbits | (((X + tuw) >> tsu) & tmu)] : 128;
            else {
                const bool uy = am2 ? WT_NOISE[(int)(((-H) >> sh1) * 13 + ((X + Y) >> sh1)) & 255] < axd : ay;
                m = S8[((int)((-(H + svw)) >> ssv) & smv) << sbits | ((((uy ? Y : X) + suw) >> ssu) & smu)];
            }
            const int k = 256 + ((m - 128) * wk >> 7);
            const int r = (R >> 16) * k >> 8, g = (G >> 16) * k >> 8, bl = (B >> 16) * k >> 8;
            *d = (uint32_t)(r > 255 ? 255 : r) << 16 | (uint32_t)(g > 255 ? 255 : g) << 8 | (uint32_t)(bl > 255 ? 255 : bl);
            *zp = (uint16_t)(Z >> 8);
            R += dR; G += dG; B += dB; Z += dZ; X += dX; Y += dY; H += dH;
        }
    } else if (!plane) {
        uint32_t *d_ = d; uint16_t *zp_ = zp;
        const int n_ = n;
        const int32_t Z_ = Z, X_ = X, Y_ = Y;
        SFALL();
    } else {
        p.dX = p.dY = p.dH = p.dZ = 0;
        const float ifo = 1.0f / C.focal, cx = C.x, cy = C.y, dxi = cdx[i], dyi = cdy[i];
        for (int k = 0; k < n; k++) {
            const float q = (hzc[i] - ((float)(ya + k) + 0.5f)) * ifo;   // Steigung des Strahls dieser Zeile
            float t = q != 0 ? (hw - C.z) / q : -1.0f;
            if (!(t > NEAR) || t > zcap) t = zcap;
            uint32_t *d_ = d + k * fw; uint16_t *zp_ = zp + k * fw;
            const int n_ = 1;
            const float zq = t * ZQ;
            const int32_t Z_ = (int32_t)((zq > 65535.0f ? 65535.0f : zq) * 256.0f);
            const int32_t X_ = (int32_t)((cx + t * dxi) * 65536.0f), Y_ = (int32_t)((cy + t * dyi) * 65536.0f);
            SFALL();
            if (n_dec && M.dblk && dec_near(X_, Y_)) {   // Decal auch hier (Weltort der Zeile ist exakt)
                const uint32_t c = dec_px(X_, Y_);
                if (c) { const int fg = fog_of(t); *d_ = fg ? fogmix(c, fg, C.fogc ? C.fogc[i] : C.fog) : c & 0xFFFFFF; }
            }
            R += dR; G += dG; B += dB;
        }
    }
#undef SFALL
#undef SFR
    if (n_dec && M.dblk && !plane && i >= 0 && (dec_near(a->wx, a->wy) || dec_near(b->wx, b->wy)))   // Decals (nur nah: wie die Kacheln)
        dec_rows(i, ya, d0, fw, n, a, b, fog_of(a->z < b->z ? a->z : b->z), C.fogc ? C.fogc[i] : C.fog);
#ifdef SURF_PROF
    SPC[cat_] += __builtin_readcyclecounter() - c0_; SPN[cat_] += (uint64_t)n; SPS[cat_]++;
    { static bool reg; if (!reg) { reg = true; atexit(sp_dump); } }
#endif
    return true;
}

// Senkrechter Verlauf in Spalte i (Zeilenlänge fw des Ziels FB) über die Zeilen [ya, yb) von Punkt a (Bildzeile a->y) zu b.
// amp > 0: Detailtextur mit dieser Stärke (1/256) darüberlegen; across2 = (Welteinheiten pro Bildspalte)².
// Punkte < 1 Zeile auseinander: einfarbig (die Körnung bleibt, sonst entstünden Streifen ohne sie).
static inline void span(int i, int fw, int ya, int yb, const vox_pt *a, const vox_pt *b, int amp, float across2) {
    uint32_t *d = FB + ya * fw + i;
    uint16_t *zp = ZB + ya * fw + i;
    const int n = yb - ya;
    float len = b->y - a->y;
    float t0 = 0, dtf = 0;
    if (len >= 1.0f || len <= -1.0f) {
        float inv = 1.0f / len;
        t0 = (ya + 0.5f - a->y) * inv;
        if (t0 < 0) t0 = 0;
        if (t0 > 1) t0 = 1;
        float tn = t0 + (n - 1) * inv;   // letzte Zeile: ebenfalls in [0, 1] halten
        dtf = inv;
        if (tn > 1 && n > 1) dtf = (1 - t0) / (n - 1);
        if (tn < 0 && n > 1) dtf = -t0 / (n - 1);
    }
    // Farbe 16.16 Festkomma, leicht abgerundet: der Verlauf schießt nie über seine Endfarbe hinaus
    int32_t t = (int32_t)(t0 * 65280.0f), dt = (int32_t)(dtf * 65280.0f);
    uint32_t c0 = a->c, c1 = b->c;
    if (n_lp) {   // Punktlichter an beiden Enden (siehe light_at)
        if (a->z < lp_zmax) c0 = light_at(c0, a->wx, a->wy, a->wh, a->z);
        if (b->z < lp_zmax) c1 = b == a ? c0 : light_at(c1, b->wx, b->wy, b->wh, b->z);
    }
    int r0 = (int)(c0 >> 16 & 255), g0 = (int)(c0 >> 8 & 255), b0 = (int)(c0 & 255);
    int dr = (int)(c1 >> 16 & 255) - r0, dg = (int)(c1 >> 8 & 255) - g0, db = (int)(c1 & 255) - b0;
    int32_t R = (r0 << 16) + dr * t + 0x8000, G = (g0 << 16) + dg * t + 0x8000, B = (b0 << 16) + db * t + 0x8000;
    int32_t dR = dr * dt, dG = dg * dt, dB = db * dt;
    // Tiefe in 16.8 Festkomma (Z-Puffer-Stufen); beide Enden auf den Pufferbereich begrenzt
    float za = (a->z + (b->z - a->z) * t0) * ZQ, ze = za + (b->z - a->z) * dtf * ZQ * (n - 1);
    if (za > 65535.0f) za = 65535.0f;
    if (ze > 65535.0f) ze = 65535.0f;
    int32_t Z = (int32_t)(za * 256.0f), dZ = n > 1 ? (int32_t)((ze - za) * 256.0f) / (n - 1) : 0;
    if (SR.on && (a->mi | b->mi) && span_surf(i, ya, d, zp, fw, n, a, b, len, t0, dtf, R, G, B, dR, dG, dB, Z, dZ, across2)) return;   // Oberfläche
    if (WTR.on && !SR.on && (a->wi | b->wi) && span_wtex(d, zp, fw, n, a, b, len, t0, dtf, R, G, B, dR, dG, dB, Z, dZ, across2)) return;   // Wandtextur
    int fr = 0, mode = 0, w2 = 0, L0 = 0, L1 = 0;
    if (amp >= DT_AMP_MIN) {
        float ex = (float)(b->wx - a->wx) * (1.0f / 65536.0f), ey = (float)(b->wy - a->wy) * (1.0f / 65536.0f);
        float eh = (float)(b->wh - a->wh) * (1.0f / 65536.0f);
        // Fußabdruck in Detailtexeln² (quadriert, spart die Wurzel): quer der Spaltenabstand, längs die
        // 3D-Strecke, die eine Bildzeile überstreicht – bis DT_ANISO-mal länger als quer ist erlaubt.
        // Geteilt wird nur, wenn längs überwiegt (bei langen Spannen mit dem schon bekannten 1/len).
        float hor2 = ex * ex + ey * ey, seg2 = hor2 + eh * eh;
        float al2 = len * len;
        if (al2 < 0.0625f) al2 = 0.0625f;
        float foot2 = across2;
        if (seg2 > foot2 * al2 * (DT_ANISO * DT_ANISO))
            foot2 = seg2 * (dtf != 0 && al2 >= 1.0f ? dtf * dtf : 1.0f / al2) * (1.0f / (DT_ANISO * DT_ANISO));
        // log2 aus dem Gleitkomma-Exponenten, Mantisse linear genähert (±0.09 Stufen, genügt fürs Muster)
        union { float f; uint32_t u; } fb = {foot2 * (float)(1 << (2 * DT_PER_TEXEL))};
        float lam = 0.5f * ((float)((int)(fb.u >> 23 & 255) - 127) + (float)(fb.u & 0x007FFFFFu) * (1.0f / 8388608.0f));
        if (lam >= DT_TOP) amp = 0;
        else {
            if (lam > DT_TOP - 1) amp = (int)(amp * (DT_TOP - lam));   // Karte ist hier schon fast pixelgenau
            if (lam < -DT_FINE) lam = (float)-DT_FINE;
            int L = (int)(lam + 16.0f) - 16;
            fr = (int)((lam - L) * 16.0f);
            L0 = L + DT_FINE;
            L1 = (L + 1 < DT_LEVELS ? L + 1 : L) + DT_FINE;
        }
        // Neigung: aus dem Kartengefälle beider Enden, bei steilen Spannen (Wand zwischen zwei
        // Abtastungen) aus der Spanne selbst. Flaches Gelände (fast alles) fällt beim ersten Test raus.
        float ax = (a->gx + b->gx) * 0.5f, ay = (a->gy + b->gy) * 0.5f;
        float qx = ax * ax, qy = ay * ay;
        if (amp >= DT_AMP_MIN && (qx + qy > 0.17f || eh * eh > 0.17f * hor2)) {
            if (eh * eh > (qx + qy) * hor2 && hor2 > 1e-8f) {
                float k = eh * eh / (hor2 * hor2); // (Steigung / horizontale Länge)²
                float sx = ex * ex * k, sy = ey * ey * k;
                if (sx > qx) qx = sx;
                if (sy > qy) qy = sy;
            }
            // Gewichte ~ Normalenanteil hoch 4 (Übergang zwischen ~25° und ~65° Neigung); an Wänden
            // höchstens zwei Projektionen: von oben und die stärkere Seite
            qx *= qx; qy *= qy;
            float qs = qx > qy ? qx : qy;
            int ws = (int)(qs * 256.0f / (1.0f + qs));   // Anteil der Seite
            int side = qx > qy ? 1 : 2;
            mode = ws >= 248 ? side : ws <= 8 ? 0 : side + 2;   // 3/4: oben + Seite x/y gemischt
            w2 = ws;
        }
    }
    if (amp < DT_AMP_MIN) {
        for (int y = ya; y < yb; y++, d += fw, zp += fw) {
            *d = (uint32_t)(R >> 16) << 16 | (uint32_t)(G >> 16) << 8 | (uint32_t)(B >> 16);
            *zp = (uint16_t)(Z >> 8);
            R += dR; G += dG; B += dB; Z += dZ;
        }
        return;
    }
    // Weltposition pro Zeile mitführen
    int32_t X = a->wx + (int32_t)((b->wx - a->wx) * t0), Y = a->wy + (int32_t)((b->wy - a->wy) * t0);
    int32_t H = a->wh + (int32_t)((b->wh - a->wh) * t0);
    int32_t dX = (int32_t)((b->wx - a->wx) * dtf), dY = (int32_t)((b->wy - a->wy) * dtf), dH = (int32_t)((b->wh - a->wh) * dtf);
    // Stufenlos: beide Stufen tragen nach dem Bruchteil fr bei (wie trilineares Filtern). Kein
    // Punktmuster und keine Auswahl pro Pixel; die Parameter beider Stufen bleiben in Registern.
    // Wände (zwei Projektionen) nehmen nur die nähere Stufe, sonst wären es vier Zugriffe.
    int a1 = amp * fr >> 4, a0 = amp - a1;
    if (mode >= 3 || L0 == L1 || a1 < 2 || a0 < 2) {
        if (L0 != L1 && (mode >= 3 ? fr >= 8 : a0 < 2)) L0 = L1;
        a0 = amp; a1 = 0;
    }
    const dlev *p0 = &DLV[L0], *p1 = &DLV[L1];
    const int8_t *ta = p0->t, *tb = p1->t;
    const int sa = p0->sh, ma = p0->m, ba = p0->bits, sb = p1->sh, mb = p1->m, bb_ = p1->bits;
    const int32_t oua = p0->ou, ova = p0->ov, oub = p1->ou, ovb = p1->ov;
#define DA(u, v) ta[((((v) + ova) >> sa) & ma) << ba | ((((u) + oua) >> sa) & ma)]
#define DB(u, v) tb[((((v) + ovb) >> sb) & mb) << bb_ | ((((u) + oub) >> sb) & mb)]
#define ROWS(EXPR)                                                                                          \
    for (int y = ya; y < yb; y++, d += fw, zp += fw) {                                                  \
        int k = 256 + ((EXPR) >> 8);                                                                        \
        int r = (R >> 16) * k >> 8, g = (G >> 16) * k >> 8, bl = (B >> 16) * k >> 8;                       \
        *d = (uint32_t)(r > 255 ? 255 : r) << 16 | (uint32_t)(g > 255 ? 255 : g) << 8 | (uint32_t)(bl > 255 ? 255 : bl); \
        *zp = (uint16_t)(Z >> 8);                                                                           \
        R += dR; G += dG; B += dB; Z += dZ; X += dX; Y += dY; H += dH;                                      \
    }
    if (!a1) {
        switch (mode) {
        case 0: ROWS(DA(X, Y) * a0); break;
        case 1: ROWS(DA(Y, H) * a0); break;
        case 2: ROWS(DA(X, H) * a0); break;
        case 3: ROWS((((DA(X, Y) << 8) + (DA(Y, H) - DA(X, Y)) * w2) >> 8) * a0); break;
        default: ROWS((((DA(X, Y) << 8) + (DA(X, H) - DA(X, Y)) * w2) >> 8) * a0); break;
        }
    } else {
        switch (mode) {
        case 0: ROWS(DA(X, Y) * a0 + DB(X, Y) * a1); break;
        case 1: ROWS(DA(Y, H) * a0 + DB(Y, H) * a1); break;
        default: ROWS(DA(X, H) * a0 + DB(X, H) * a1); break;
        }
    }
#undef ROWS
#undef DA
#undef DB
}

// Gefälle der bilinearen Fläche (Höhenstufen pro Texel, mal k -> Welteinheiten pro Welteinheit)
static inline void slope(uint32_t a, uint32_t b, uint32_t c, uint32_t d, int tx, int ty, float k, float *gx, float *gy) {
    int ha = (int)(a >> 24), hb = (int)(b >> 24), hc = (int)(c >> 24), hd = (int)(d >> 24);
    *gx = (float)((hb - ha) * (256 - ty) + (hd - hc) * ty) * k;
    *gy = (float)((hc - ha) * (256 - tx) + (hd - hb) * tx) * k;
}


// Wolkenschatten (Deckkraft der Wolkenkarte über dem Punkt, entlang der Sonne versetzt) + Tageslicht

static inline int shadow_level(const land_shade *s, int32_t fx, int32_t fy) {  // 0..15
    uint32_t tx = (uint32_t)((int32_t)(((int64_t)fx * s->km) >> 16) + s->ox) >> 16 & 127;
    uint32_t ty = (uint32_t)((int32_t)(((int64_t)fy * s->km) >> 16) + s->oy) >> 16 & 127;
    return s->alpha[ty << 7 | tx] >> 4;
}

#define LAND_SHADE(t, k, fp) \
    (((((t) & 0xFF00FFu) * (uint32_t)(k) >> 8) & 0xFF00FFu) + ((((t) & 0x00FF00u) * (uint32_t)(k) >> 8) & 0x00FF00u) + (fp))
static inline uint32_t fogpart(uint32_t fc, int f) {  // Nebelfarbe · f/256, gepackt
    return ((((fc & 0xFF00FFu) * (uint32_t)f) >> 8) & 0xFF00FFu) | ((((fc & 0x00FF00u) * (uint32_t)f) >> 8) & 0x00FF00u);
}

// Tageslicht kz, Umgebung laz und Nebel (Farbe fc, Anteil fog) auf einen Geländetexel; shz: mit Wolkenschatten
static inline uint32_t land_dyn(uint32_t p, int kz, uint32_t laz, int fog, uint32_t fc, const land_shade *shi, bool shz,
                                int32_t fx, int32_t fy) {
    uint32_t fp = laz + (fog ? fogpart(fc, fog) : 0);
    int k = kz;
    if (shz) {
        int a = shadow_level(shi, fx, fy);
        k = k * shi->sk[a] >> 8;
        fp += shi->sadd[a];
    }
    return LAND_SHADE(p & 0xFFFFFF, k, fp);
}

// Wandsuche je Spalte: letzter SDF-Wert (> 0) und dessen Tiefe
static uint8_t ppend[RMAX];   // Spalte hat sichtbare Schritte übersprungen (PROF_SKIP), Abschnitt noch offen
// deren Tiefe und Wandabstand: Stützstellen, damit die Punkte des langen Abschnitts an der richtigen Tiefe liegen
// (über mehrere Schritte ist der Wandabstand entlang eines streifenden Strahls nicht mehr linear)
#define PKN 4
static float pkz[RMAX][PKN], pkd[RMAX][PKN];
static uint8_t pkn[RMAX];
static float psd[RMAX], pzz[RMAX], pu[RMAX];   // pu: Profilkoordinate u (vox_profile; >= 1 außerhalb der Rundung)

// Bilinear in Stufe l an (x, y) in Texeln der Stufe 0 (Texelmitten bei +0.5)
static inline uint32_t lvl_bil(const uint32_t *lay, int l, float x, float y, float *h) {
    const float s = 1.0f / (float)(1 << l);
    float fx = x * s - 0.5f, fy = y * s - 0.5f;
    int ix = ifloor(fx), iy = ifloor(fy);
    int tx = (int)((fx - ix) * 256.0f), ty = (int)((fy - iy) * 256.0f);
    const int w = M.w >> l, wm = w - 1, hm = (M.h >> l) - 1;
    int x0 = ix & wm, x1 = (ix + 1) & wm, y0 = (iy & hm) * w, y1 = ((iy + 1) & hm) * w;
    return bilerp(lay[y0 + x0], lay[y0 + x1], lay[y1 + x0], lay[y1 + x1], tx, ty, h);
}

// Wie lvl_bil, aber nur die Höhe; die vier Texel und Gewichte bleiben für die Farbe (lvl_col), falls sichtbar
static inline float lvl_h(const uint32_t *lay, int l, float x, float y, uint32_t *q, int *tx, int *ty) {
    const float s = 1.0f / (float)(1 << l);
    float fx = x * s - 0.5f, fy = y * s - 0.5f;
    int ix = ifloor(fx), iy = ifloor(fy);
    *tx = (int)((fx - ix) * 256.0f); *ty = (int)((fy - iy) * 256.0f);
    const int w = M.w >> l, wm = w - 1, hm = (M.h >> l) - 1;
    int x0 = ix & wm, x1 = (ix + 1) & wm, y0 = (iy & hm) * w, y1 = ((iy + 1) & hm) * w;
    q[0] = lay[y0 + x0]; q[1] = lay[y0 + x1]; q[2] = lay[y1 + x0]; q[3] = lay[y1 + x1];
    int top = (int)(q[0] >> 24) * (256 - *tx) + (int)(q[1] >> 24) * *tx, bot = (int)(q[2] >> 24) * (256 - *tx) + (int)(q[3] >> 24) * *tx;
    return (float)(top * (256 - *ty) + bot * *ty) * (1.0f / 65536.0f);
}
static inline uint32_t lvl_col(const uint32_t *q, int tx, int ty) { return fogmix(fogmix(q[0], tx, q[1]), ty, fogmix(q[2], tx, q[3])); }

// Spalte i trifft zwischen dem letzten Schritt und z (SDF dort sv <= 0) auf eine Wand: Boden und
// Decke exakt bis zur Wand zeichnen, den Rest der Spalte mit der senkrechten Wandfläche füllen.
// Wand mit Relief, Zeile für Zeile: Ab der Kontur (Tiefe te, SDF = se ≈ 0; das Relief geht nur in den Fels,
// darum ist sie die Hülle und Boden und Decke laufen bis dorthin im normalen Durchgang) verläuft das SDF entlang des
// Strahls fast linear (Gefälle gs). Die Wand liegt dort, wo es gleich der Auswölbung D(Ort, Höhe) ist;
// jede Bildzeile hat ihre eigene Höhe am Strahl und damit ihre eigene Tiefe -> echte Beulen, Nischen
// und Überhänge in der Silhouette. Zwei Iterationen genügen, weil jede Zeile bei der Lösung der
// Nachbarzeile beginnt. Boden und Decke (bis an die Wand flach gezogen) werden in denselben Zeilen
// geschnitten: es gewinnt der nächste Treffer. Pro Pixel: Tiefe, Farbe und Licht.
static void wall_relief_rows(int i, int fw, float te, float ex, float ey, float dxi, float dyi, float fh, float ch,
                             uint32_t fogcol, int top, int bot) {
    const float hs = M.hscale, ihs = 1.0f / hs, A = M.wamp;
    const float cx = ex - te * dxi, cy = ey - te * dyi;   // Kameraort im Kartenraum dieser Spalte
    float se = sdf_at(ex, ey);
    float gs = (sdf_at(ex + dxi * 0.5f, ey + dyi * 0.5f) - se) * 2.0f;
    if (gs > -0.08f) gs = -0.08f;   // streifender Blick: nicht ins Unendliche
    if (se > 0.5f) se = 0.5f;
    // Wandnormale an der Kontur (dort, wo das SDF 0 wird) -> Gewichte der beiden Wandkarten, Licht
    float t0 = te - se / gs, tw0 = t0;
    float nxp = cx + t0 * dxi, nyp = cy + t0 * dyi;
    float gx = sdf_at(nxp + 0.5f, nyp) - sdf_at(nxp - 0.5f, nyp), gy = sdf_at(nxp, nyp + 0.5f) - sdf_at(nxp, nyp - 0.5f);
    float gl = sqrtf(gx * gx + gy * gy);
    if (gl < 1e-5f) { gx = -dxi; gy = -dyi; gl = sqrtf(gx * gx + gy * gy); }
    gx /= gl; gy /= gl;
    float wxw = gx * gx;          // Anteil der x-Wandkarte (Normale entlang x)
    wxw = wxw * wxw / (wxw * wxw + (1 - wxw) * (1 - wxw));   // schärfer überblenden, weniger Doppelbild
    const float wyw = 1.0f - wxw;
    const uint8_t *dx = M.wd[0], *dy = M.wd[1];
    const uint8_t *smp = wxw >= 0.5f ? M.ws[0] : M.ws[1];   // Licht/Höhlung aus der vorherrschenden Wandkarte
    const int US = wxw >= 0.5f ? M.h : M.w;
    const int UX = M.h, UY = M.w;
    // Felsfarben knapp hinter der Kontur (unten Boden-, oben Deckenkarte) und Wandlicht nach der Normalen
    uint32_t cb = cbil(M.wfl, nxp - gx, nyp - gy), ct = cbil(M.wce, nxp - gx, nyp - gy);
    const uint32_t fcol = cbil(M.fl[0], nxp, nyp) & 0xFFFFFF, ccol = cbil(M.ce[0], nxp, nyp) & 0xFFFFFF;
    float sl = sqrtf(C.sunx * C.sunx + C.suny * C.suny);
    float lam = sl > 1e-6f ? (gx * C.sunx + gy * C.suny) / sl : 0;
    const int kk = 150 + (int)(lam > 0 ? 80 * lam : 30 * lam);
    // Felskörnung auf der Wand: Detailtextur von der Seite (u entlang der Wand, v = Höhe), Stufe nach
    // Entfernung – wie auf Boden und Decke, damit große Flächen nicht glatt wirken
    const int gamp = C.wgrain;
    const int cbr = (int)(cb >> 16 & 255), cbg = (int)(cb >> 8 & 255), cbb = (int)(cb & 255);
    const int dcr = (int)(ct >> 16 & 255) - cbr, dcg = (int)(ct >> 8 & 255) - cbg, dcb = (int)(ct & 255) - cbb;
    const float fhw = fh * hs, chw = ch * hs, ifr = ch > fh + 0.5f ? 256.0f / (ch - fh) : 0;
    const float iq = 1.0f / C.focal;
    uint32_t *d = FB + top * fw + i;
    uint16_t *zp = ZB + top * fw + i;
    // Suche je Zeile (wie Parallax Occlusion Mapping): Die Wand liegt zwischen der Kontur (SDF = 0) und
    // der Stelle, an der das SDF −A erreicht. Alle Zeilen einer Spalte laufen im Grundriss über
    // dieselbe Linie, nur ihre Höhe ist anders. Darum einmal pro Spalte WN Stützpunkte vorberechnen:
    // SDF und die waagrechte Lage in beiden Wandkarten. Pro Zeile bleibt f = SDF − Relief(Höhe) an den
    // Stützpunkten; gesucht wird ab dem Treffer der Vorzeile (meist 1–3 Auswertungen), die Wand liegt
    // beim Vorzeichenwechsel (linear zwischen zwei Stützpunkten). Weiter als bis zum Boden- bzw.
    // Deckentreffer wird nicht gesucht.
#define WN 32
    float tend = te + (se + A + 0.75f) / -gs;   // bis SDF = −A (tiefste Nische)
    if (tend > te + 48.0f) tend = te + 48.0f;
    const float h = (tend - te) * (1.0f / (WN - 1)), ih = 1.0f / h;
    const bool use_x = wxw > 0.03f, use_y = wxw < 0.97f;   // fast achsparallel: nur eine Wandkarte lesen
    float ks[WN], kt[WN], kux[WN], kuy[WN];
    const uint8_t *kx0[WN], *kx1[WN], *ky0[WN], *ky1[WN];
    for (int k = 0; k < WN; k++) {
        float tk = te + h * k, px = cx + tk * dxi, py = cy + tk * dyi;
        kt[k] = tk;
        ks[k] = sdf_at(px, py);
        float fu = py - 0.5f; int iu = ifloor(fu);
        kux[k] = fu - iu; kx0[k] = dx + (iu & (UX - 1)) * 256; kx1[k] = dx + ((iu + 1) & (UX - 1)) * 256;
        fu = px - 0.5f; iu = ifloor(fu);
        kuy[k] = fu - iu; ky0[k] = dy + (iu & (UY - 1)) * 256; ky1[k] = dy + ((iu + 1) & (UY - 1)) * 256;
    }
    // Relief an Stützpunkt k in Zeilensteigung q: Bytes beider Karten gewichtet, dann in Texel
    const float wsx = use_x ? wxw : 0, wsy = use_y ? wyw : 0, wsc = A / (255.0f * (wsx + wsy));
#define WREL_F(k_, q_) ({ float hb_ = (C.z + (q_) * kt[k_]) * ihs;                                                  \
        if (hb_ < 0) hb_ = 0;                                                                                       \
        if (hb_ > 254.99f) hb_ = 254.99f;                                                                           \
        int iv_ = (int)hb_; float tv_ = hb_ - iv_, R_ = 0;                                                          \
        if (use_x) { const uint8_t *c0 = kx0[k_] + iv_, *c1 = kx1[k_] + iv_;                                         \
            float a_ = c0[0] + (c0[1] - c0[0]) * tv_, b_ = c1[0] + (c1[1] - c1[0]) * tv_;                             \
            R_ += wsx * (a_ + (b_ - a_) * kux[k_]); }                                                               \
        if (use_y) { const uint8_t *c0 = ky0[k_] + iv_, *c1 = ky1[k_] + iv_;                                         \
            float a_ = c0[0] + (c0[1] - c0[0]) * tv_, b_ = c1[0] + (c1[1] - c1[0]) * tv_;                             \
            R_ += wsy * (a_ + (b_ - a_) * kuy[k_]); }                                                               \
        ks[k_] - (R_ * wsc - A); })
    int kprev = 0;
    for (int y = top; y < bot; y++, d += fw, zp += fw) {
        const float q = (hzc[i] - (y + 0.5f)) * iq;   // Steigung des Strahls dieser Zeile
        float tlim = 1e9f;
        int what = 0;   // 0 Wand, 1 Boden, 2 Decke
        if (q < -1e-6f) { tlim = (fhw - C.z) / q; what = 1; }
        else if (q > 1e-6f) { tlim = (chw - C.z) / q; what = 2; }
        if (tlim < te) tlim = te;
        int kmax = (int)((tlim - te) * ih);
        if (kmax > WN - 1) kmax = WN - 1;
        int k = kprev > kmax ? kmax : kprev;
        float f = WREL_F(k, q), t;
        bool hit = false;
        if (f > 0) {   // vor der Wand: vorwärts bis zum Vorzeichenwechsel
            while (k < kmax) {
                float f2 = WREL_F(k + 1, q);
                if (f2 <= 0) { t = kt[k] + h * f / (f - f2); k++; hit = true; break; }
                k++; f = f2;
            }
            if (!hit && tlim < tend && tlim > kt[k] && k + 1 < WN) {
                // zwischen letztem Stützpunkt und Boden/Decke: f dort aus dem nächsten Stützpunkt
                // interpolieren, sonst gewänne blockweise der Boden (Treppen an der Fußlinie)
                float f2 = WREL_F(k + 1, q), fl_ = f + (f2 - f) * (tlim - kt[k]) * ih;
                if (fl_ <= 0) { t = kt[k] + (tlim - kt[k]) * f / (f - fl_); hit = true; }
            }
        } else {       // schon hinter der Wand: rückwärts bis davor
            hit = true;
            t = te;
            while (k > 0) {
                float f2 = WREL_F(k - 1, q);
                if (f2 > 0) { t = kt[k - 1] + h * f2 / (f2 - f); break; }
                k--; f = f2;
            }
        }
        kprev = k;
        if (hit && t < tlim) what = 0;
        else if (tlim <= tend) t = tlim;      // Boden bzw. Decke vor der Wand
        else { t = tend; what = 0; }          // nichts gefunden, dahinter ist nur noch Fels
        (void)tw0;
        const float px = cx + t * dxi, py = cy + t * dyi;
        uint32_t c;
        if (what == 0) {
            float hb = (C.z + q * t) * ihs;
            int f = (int)((hb - fh) * ifr);
            f = f < 0 ? 0 : f > 256 ? 256 : f;
            int k = kk * smap(smp, US, wxw >= 0.5f ? py : px, hb) >> 7;
            if (gamp) {
                // Detailtexel pro Pixel ~ t / focal · 8 -> Stufe; zu fein: ausblenden
                float foot = t * iq * (float)(1 << DT_PER_TEXEL);
                int lv = foot < 1.0f ? 0 : foot < 2.0f ? 1 : foot < 4.0f ? 2 : 9;   // nur nah: weiter weg verschluckt es der Nebel
                if (lv < DT_LEVELS) {
                    const dlev *L = &DLV[lv + DT_FINE];
                    int32_t uu = (int32_t)((wxw >= 0.5f ? py : px) * 65536.0f), vv = (int32_t)(hb * hs * 65536.0f);
                    int a = lv == 2 ? gamp >> 1 : gamp;
                    k += k * (dsample(L, uu, vv) * a >> 8) >> 8;
                }
            }
            int r = (cbr + (dcr * f >> 8)) * k >> 8, g = (cbg + (dcg * f >> 8)) * k >> 8, b = (cbb + (dcb * f >> 8)) * k >> 8;
            c = (uint32_t)(r > 255 ? 255 : r) << 16 | (uint32_t)(g > 255 ? 255 : g) << 8 | (uint32_t)(b > 255 ? 255 : b);
        } else {
            c = what == 1 ? fcol : ccol;   // Boden/Decke in der Nische: wenige Texel tief, Farbe der Kontur genügt
        }
        int fg = fog_of(t);
        *d = fg ? fogmix(c, fg, fogcol) : c;
        float zq = t * ZQ;
        *zp = (uint16_t)(zq > 65535.0f ? 65535.0f : zq);
    }
#undef WREL_F
#undef WN
}

// Wandlicht: waagrechter Anteil der Sonne auf die Wandnormale (gx, gy; normiert, zur Öffnung hin) -> 1/256
static inline int wall_light(float gx, float gy) {
    float lam = (gx * C.sunx + gy * C.suny) * C.isl;
    lam = lam > 1 ? 1 : lam < -1 ? -1 : lam;   // gx, gy dürfen das rohe SDF-Gefälle sein (Länge ≈ 1)
    return 176 + (int)(lam > 0 ? 96 * lam : 40 * lam);
}

// Voriger Abtastpunkt einer Spalte als zweites Ende eines Verlaufs zu s. PEND: verdeckt gewesen, Farbe nie
// berechnet – dann einfarbig in der Farbe von s (die Tiefe läuft trotzdem richtig).
#define PEND 0xFF000000u
static inline const vox_pt *prev_pt(vox_pt *p, const vox_pt *s) {
    if (p->y >= 1e8f) return s;
    if (p->c == PEND) p->c = s->c;
    return p;
}

// Spalte i schließt an der Kontur (Tiefe zh, Kartenort hx, hy): Boden und Decke exakt bis zur Wand zeichnen,
// den Rest der Spalte mit EINER senkrechten Wandfläche füllen. Mit Profil (vox_profile) enden Boden und Decke
// hier am Ende ihrer Rundung (F + rv bzw. C − rv) in Wandfarbe und Wandlicht; eine Röhre (λ = 1) ist damit zu.
static void wall_close(int i, int fw, float zh, float hx, float hy, float dxi, float dyi, int l, int amp, float across2,
                       uint32_t fogcol, int top, int bot) {
    const float hs = M.hscale, hfix = hs * 65536.0f, A = M.wamp;
    const int32_t wx = (int32_t)(hx * 65536.0f), wy = (int32_t)(hy * 65536.0f);
    const float k = C.focal / zh, base = C.z * k, hk = hs * k;
    const int wfog = fog_of(zh);
    float fh, ch;
    uint32_t fp = lvl_bil(M.fl[l], l, hx, hy, &fh), cp = lvl_bil(M.ce[l], l, hx, hy, &ch);
    if (ch < fh) ch = fh;
    // Wandnormale (zur Öffnung hin) aus dem SDF-Gefälle
    float gx = sdf_at(hx + 0.5f, hy) - sdf_at(hx - 0.5f, hy), gy = sdf_at(hx, hy + 0.5f) - sdf_at(hx, hy - 0.5f);
    float gl = sqrtf(gx * gx + gy * gy);
    if (gl < 1e-5f) { gx = -dxi; gy = -dyi; gl = sqrtf(gx * gx + gy * gy); }
    gx /= gl; gy /= gl;
    const int kk = wall_light(gx, gy);
    float lam = 0;
    uint32_t cb, ct;   // Felsfarben der Wand: unten (Bodenseite), oben (Deckenseite)
    if (M.prf) {
        prof_pt q;
        prof_at(hx, hy, &q);
        lam = q.lam < 0 ? 0 : q.lam > 1 ? 1 : q.lam;
        fh += q.rv; ch -= q.rv;
        if (ch < fh) fh = ch = (fh + ch) * 0.5f;
        cb = cbil(M.pef, hx, hy); ct = cbil(M.pec, hx, hy);
    } else {
        cb = cbil(M.wfl, hx - gx, hy - gy); ct = cbil(M.wce, hx - gx, hy - gy);
    }
    // Ecken (Boden/Wand, Wand/Decke) verdecken Licht; gerundet gibt es keine Ecke
    const int kc = kk * (190 + (int)(66 * lam)) >> 8;
    if (M.prf) { fp = scale_rgb(cb, kc); cp = scale_rgb(ct, kc); }
    // Boden und Decke bis an die Wand (Verlauf vom letzten Abtastpunkt der Spalte)
    const uint32_t wiw = wt_at(hx - gx * 0.5f, hy - gy * 0.5f);   // Wandtextur (gx, gy: Normale zur Öffnung)
    const uint8_t mif = sf_at(hx - gx * 0.5f, hy - gy * 0.5f, false), mic = sf_at(hx - gx * 0.5f, hy - gy * 0.5f, true);   // Oberflächen
    vox_pt s = {hzc[i] + base - fh * hk, zh, wfog ? fogmix(fp, wfog, fogcol) : fp & 0xFFFFFF, wx, wy, (int32_t)(fh * hfix), 0, 0, wiw, mif};
    if (s.y < bot) {
        int yy = s.y <= top ? top : (int)s.y;
        span(i, fw, yy, bot, &s, prev_pt(&pf[i], &s), amp, across2);
        bot = yy;
    }
    vox_pt e = {hzc[i] + base - ch * hk, zh, wfog ? fogmix(cp, wfog, fogcol) : cp & 0xFFFFFF, wx, wy, (int32_t)(ch * hfix), 0, 0, wiw, mic};
    if (e.y > top) {
        int yy = e.y >= bot ? bot : (int)e.y;
        span(i, fw, top, yy, prev_pt(&pc[i], &e), &e, amp, across2);
        top = yy;
    }
    if (top < bot && A > 0) {
        wall_relief_rows(i, fw, zh, hx, hy, dxi, dyi, fh, ch, fogcol, top, bot);
    } else if (top < bot) {
        // Mitte voll, zu Boden und Decke hin dunkler
        uint32_t cm = scale_rgb(fogmix(cb, 128, ct), kk);
        cb = scale_rgb(cb, kc);
        ct = scale_rgb(ct, kc);
        if (wfog) { cb = fogmix(cb, wfog, fogcol); ct = fogmix(ct, wfog, fogcol); cm = fogmix(cm, wfog, fogcol); }
        const float mh = (fh + ch) * 0.5f, ngx = gx * 8.0f, ngy = gy * 8.0f;   // steil: Körnung von der Seite
        vox_pt a = {e.y, zh, ct, wx, wy, (int32_t)(ch * hfix), ngx, ngy, wiw, mif};
        vox_pt m = {hzc[i] + base - mh * hk, zh, cm, wx, wy, (int32_t)(mh * hfix), ngx, ngy, wiw, mif};
        vox_pt b = {s.y, zh, cb, wx, wy, (int32_t)(fh * hfix), ngx, ngy, wiw, mif};
        int ym = m.y < top ? top : m.y > bot ? bot : (int)m.y;
        int wamp = amp * 7 >> 2;   // große glatte Flächen: Felsstruktur kräftiger als auf Boden und Decke
        if (wamp > 200) wamp = 200;
        if (ym > top) span(i, fw, top, ym, &a, &m, wamp, across2);
        if (bot > ym) span(i, fw, ym, bot, &m, &b, wamp, across2);
    }
    ytop[i] = ybot[i] = (int16_t)bot;
}

// Spalte i trifft zwischen dem letzten Schritt (z0, SDF d0) und z (SDF sv <= 0) auf eine Wand
static void wall_column(int i, int fw, float z, float sv, int32_t fx, int32_t fy, float dxi, float dyi, int l, int amp, float across2,
                        uint32_t fogcol, int top, int bot) {
    // Tiefe der Kontur (SDF = 0): die Wand selbst oder – mit Relief, das nur in den Fels geht – ihre Hülle
    float d0 = psd[i], z0 = pzz[i];
    float zh = d0 < 1e8f && d0 - sv > 1e-6f ? z0 + (z - z0) * d0 / (d0 - sv) : z;
    if (zh < NEAR) zh = NEAR;
    // Trefferpunkt (dxi, dyi: Richtung der Spalte, Kartentexel pro Entfernungseinheit)
    const float hx = (float)fx * (1.0f / 65536.0f) - (z - zh) * dxi, hy = (float)fy * (1.0f / 65536.0f) - (z - zh) * dyi;
    wall_close(i, fw, zh, hx, hy, dxi, dyi, l, amp, across2, fogcol, top, bot);
}

// --- Rundung abtasten -------------------------------------------------------------------------
// Der Tiefenschritt der Spalten wächst mit der Entfernung und kennt keine Wände. Über eine Rundung hinweg
// ändert sich die Höhe aber schnell (an der Kontur senkrecht). Darum läuft eine Spalte, die in die Rundung
// einer Wand kommt, dort in eigenen Schritten: gleich lange Stücke des Profilbogens, gerade so viele, dass die
// Sehne nirgends mehr als gut eine halbe Bildzeile vom Bogen abweicht (dazwischen glättet der Verlauf). Das sind
// nur ~sqrt(Bildhöhe der Rundung) Punkte, nicht eine pro paar Zeilen. Die Tiefe jedes Schritts folgt aus dem
// Distanzfeld, das entlang des Strahls fast linear ist. Kosten fallen nur nahe an Wänden an.
// Punkte auf einem Viertelbogen, der R Bildzeilen hoch ist: Sehnenfehler R·(1 − cos(π/4n)) ≈ R·(π/2n)²/8 –
// für ≤ 0.6 Zeilen genügen (π/2)·sqrt(R/4.8) ≈ 0.72·sqrt(R) Punkte (Miyoo etwas gröber)
#define PROF_K (C.quality >= 2 ? 0.72f : C.quality == 1 ? 0.6f : 0.5f)
typedef struct { bool dyn; int kz, fog; uint32_t laz; const land_shade *shi; bool draw; } prof_ctx;
// Gerät mit Qualität < 2 (Miyoo): in der Rundung zeichnen die Spalten nur jeden PROF_SKIP-ten Tiefenschritt einen
// Abschnitt (die Bogenabtastung füllt ihn trotzdem glatt; nur Farb- und Höhendetails der Karte werden gröber).
// Alle Spalten im selben Takt – sonst tasteten Nachbarspalten an verschiedenen Tiefen ab (senkrechte Streifen).
#define PROF_SKIP (C.quality >= 2 ? 1 : C.quality == 1 ? 2 : 3)

// Was für alle Punkte eines Abschnitts gilt (sein Ende; er ist höchstens PROF_SKIP Tiefenschritte lang): Grundhöhen und
// Kartenfarben von Boden und Decke, die Radien und – erst wenn ein Punkt darin sichtbar ist – Wandrichtung, Wandlicht
// samt Eckabdunklung (wie die senkrechte Wand, nahtlos zu wall_close) und die Wandfarben am Ende des Bogens. Die
// Zwischenpunkte kosten so keinen Speicherzugriff: ihr u ist durch die Schrittwahl schon bekannt.
typedef struct {
    float rv, irh, ex, ey, F, Ce, gx, gy;
    uint32_t qf[4], qc[4];
    int tx, ty, kc;
    bool open, wready, cready;
    uint32_t mf, mc, ef, ec;   // Kartenfarben (PEND = noch nicht gemischt), Wandfarben
    // langer Abschnitt (übersprungene Schritte): Grundhöhen und Kartenfarben auch am Anfang, dazwischen linear –
    // sonst zöge jede Spalte die Farbe ihres Endpunkts über viele Zeilen (senkrechte Streifen)
    bool two;
    float t0, it, F0, C0;
    uint32_t qf0[4], qc0[4];
    int tx0, ty0;
    uint32_t mf0, mc0;
} prof_seg;

// Wandrichtung, Wandlicht und Wandfarben eines Abschnitts (an seinem Ende) erst, wenn ein Punkt darin sichtbar
// ist; die Farben nur, wenn sie überhaupt beitragen. Licht aus Normale und λ der Zelle (ein Lesezugriff). Alles hängt
// nur vom Ort ab – nie von der Spalte, sonst entstünden senkrechte Streifen.
static inline void seg_wall(prof_seg *sg, bool col) {
    if (!sg->wready) {
        sg->wready = true;
        const int c = (ifloor(sg->ey) & (M.h - 1)) * M.w + (ifloor(sg->ex) & (M.w - 1));
        const uint8_t *b = M.pbd + 4 * c;
        sg->gx = (float)(int8_t)b[2] * (1.0f / 127.0f); sg->gy = (float)(int8_t)b[3] * (1.0f / 127.0f);
        sg->kc = wall_light(sg->gx, sg->gy) * (190 + (int)(66 * (float)(M.prf[c] >> 24) * (1.0f / 255.0f))) >> 8;
    }
    if (col && !sg->cready) {
        sg->cready = true;
        sg->ef = cbil(M.pef, sg->ex, sg->ey); sg->ec = cbil(M.pec, sg->ex, sg->ey);
    }
}

// Ein Punkt des Abschnitts bei Tiefe t mit Profilkoordinate u: Boden und Decke mit Rundung, Farbe zur Wandfarbe
// hin, Licht nach Neigung – Farbe und Licht nur für die sichtbare Seite. false: Spalte voll.
static inline bool prof_sample(int i, int fw, float t, float u, prof_seg *sg, float dxi, float dyi, int amp,
                               float across2, const prof_ctx *q, uint32_t fogcol) {
    const float hs = M.hscale, hfix = hs * 65536.0f;
    const float px = C.x + t * dxi, py = C.y + t * dyi;
    const int32_t wx = (int32_t)(px * 65536.0f), wy = (int32_t)(py * 65536.0f);
    const float k = C.focal / t, y0 = hzc[i] + C.z * k, hk = hs * k;
    int top = ytop[i], bot = ybot[i];
    const float p = u < 1 ? plut(PL, u) : 0, r = sg->rv * p;
    float fb = sg->F, cb = sg->Ce;
    int wt = 256;   // Anteil des Endpunkts (1/256)
    if (sg->two) {
        wt = (int)((t - sg->t0) * sg->it * 256.0f);
        wt = wt < 0 ? 0 : wt > 256 ? 256 : wt;
        fb = sg->F0 + (fb - sg->F0) * (float)wt * (1.0f / 256.0f);
        cb = sg->C0 + (cb - sg->C0) * (float)wt * (1.0f / 256.0f);
    }
    float fh = fb + r, ch = cb - r;
    if (ch < fh && !sg->open) fh = ch = (fh + ch) * 0.5f;
    const uint32_t wiw = wt_at(sg->ex, sg->ey);   // Wandtextur: Material/Achse der Wand dieses Abschnitts
    vox_pt s = {y0 - fh * hk, t, PEND, wx, wy, (int32_t)(fh * hfix), 0, 0, wiw, sf_at(px, py, false)};
    vox_pt e = {y0 - ch * hk, t, PEND, wx, wy, (int32_t)(ch * hfix), 0, 0, wiw, sf_at(px, py, true)};
    const bool fv = s.y < bot, cv = !sg->open && e.y > top;
    if (fv || cv) {
        int ks = 256, wc = 0;
        if (p > 0.002f) {
            // Neigung der Rundung (Höhe pro Welteinheit quer zur Wand): flach = Kartenfarbe und -licht,
            // senkrecht = Wandfarbe und Wandlicht. Auch die Farbe folgt der Neigung: auf steilen Stücken würde
            // jedes Kartendetail (Pilz, Kristall) über die ganze Höhe gezogen – dort zählt die Felsfarbe.
            float sl = sg->rv * hs * plut(PD, u) * sg->irh;
            float t2 = sl * sl / (1.0f + sl * sl), sp = p * p * (3.0f - 2.0f * p);
            wc = (int)((sp > t2 ? sp : t2) * 256.0f);
            seg_wall(sg, wc > 2);
            ks = 256 + (int)(t2 * (float)(sg->kc - 256));
            s.gx = e.gx = sl * sg->gx; s.gy = e.gy = sl * sg->gy;   // Gefälle für die triplanare Körnung
        }
        for (int side = 0; side < 2; side++) {
            if (!(side ? cv : fv)) continue;
            uint32_t *mc = side ? &sg->mc : &sg->mf;
            if (*mc == PEND) *mc = lvl_col(side ? sg->qc : sg->qf, sg->tx, sg->ty);
            uint32_t c = *mc;
            if (sg->two && wt < 256) {
                uint32_t *m0 = side ? &sg->mc0 : &sg->mf0;
                if (*m0 == PEND) *m0 = lvl_col(side ? sg->qc0 : sg->qf0, sg->tx0, sg->ty0);
                c = fogmix(*m0, wt, c);
            }
            if (wc > 2) c = fogmix(c, wc, side ? sg->ec : sg->ef);
            if (ks != 256) c = scale_rgb(c, ks);
            if (q->dyn) c = land_dyn(c, q->kz, q->laz, q->fog, fogcol, q->shi, false, wx, wy);
            else c = q->fog ? fogmix(c, q->fog, fogcol) : c & 0xFFFFFF;
            if (side) e.c = c; else s.c = c;
        }
    }
    if (fv) {
        int yy = s.y <= top ? top : (int)s.y;
        span(i, fw, yy, bot, &s, prev_pt(&pf[i], &s), amp, across2);
        bot = yy;
    }
    pf[i] = s;
    if (!sg->open) {
        if (e.y > top && top < bot) {
            int yy = e.y >= bot ? bot : (int)e.y;
            span(i, fw, top, yy, prev_pt(&pc[i], &e), &e, amp, across2);
            top = yy;
        }
        pc[i] = e;
    } else {
        pc[i].y = 1e9f;
    }
    ytop[i] = (int16_t)top; ybot[i] = (int16_t)bot;
    return top < bot;
}

// Spalte i vom letzten Schritt (z0; Wandabstand d0, Profil u0) bis z1 (d1; Profil dort g1), wenn eins davon in
// der Rundung liegt. true: Spalte fertig (voll oder an der Kontur geschlossen).
static bool prof_steps(int i, int fw, float z0, float d0, float u0, float z1, float d1, const prof_pt *g1,
                       float dxi, float dyi, int l, int amp, float across2, const prof_ctx *q, uint32_t fogcol) {
    // Stützstellen (Tiefe, Wandabstand): Anfang, übersprungene Schritte, Ende
    float KZ[PKN + 2], KD[PKN + 2];
    int m = 0;
    KZ[m] = z0; KD[m++] = d0;
    for (int k = 0; k < pkn[i]; k++) { KZ[m] = pkz[i][k]; KD[m++] = pkd[i][k]; }
    const bool cross = d1 <= 0;
    float te = z1, de = d1, ue = g1->u;
    if (cross) {   // Kontur: Nulldurchgang des Distanzfelds im letzten Intervall
        const float zl = KZ[m - 1], dl = KD[m - 1];
        te = dl > 0 && dl < 1e8f && dl - d1 > 1e-6f ? zl + (z1 - zl) * dl / (dl - d1) : zl;
        if (te < NEAR) te = NEAR;
        de = 0; ue = 0;
    }
    KZ[m] = te; KD[m++] = de;
    const float aa = u0 < 1 ? plut(SU, u0) : 0, ae = ue < 1 ? plut(SU, ue) : 0;   // Bogenlänge an beiden Enden
    const float zs = z0 > NEAR ? z0 : NEAR;
    const float rows = g1->rv * M.hscale * C.focal / zs;   // so hoch ist die ganze Rundung hier im Bild
    int n = (int)(fabsf(ae - aa) * PROF_K * sqrtf(rows)) + 1;
    if (n > 32) n = 32;
    prof_seg sg;
    sg.rv = g1->rv; sg.irh = g1->irh;
    sg.ex = C.x + te * dxi; sg.ey = C.y + te * dyi;
    sg.F = lvl_h(M.fl[l], l, sg.ex, sg.ey, sg.qf, &sg.tx, &sg.ty);
    sg.Ce = lvl_h(M.ce[l], l, sg.ex, sg.ey, sg.qc, &sg.tx, &sg.ty);
    sg.open = sg.Ce > 254.5f;
    sg.wready = sg.cready = false;
    sg.mf = sg.mc = PEND;
    sg.two = pkn[i] > 0 && d0 < 1e8f && te > z0 + 1e-3f;
    if (sg.two) {
        const float sx = C.x + z0 * dxi, sy = C.y + z0 * dyi;
        sg.t0 = z0; sg.it = 1.0f / (te - z0);
        sg.F0 = lvl_h(M.fl[l], l, sx, sy, sg.qf0, &sg.tx0, &sg.ty0);
        sg.C0 = lvl_h(M.ce[l], l, sx, sy, sg.qc0, &sg.tx0, &sg.ty0);
        if (sg.C0 > 254.5f) sg.two = false;
        sg.mf0 = sg.mc0 = PEND;
    }
    const float rh = g1->irh > 1e-6f ? 1.0f / g1->irh : 1e6f;
    const bool lin = d0 < 1e8f && fabsf(d0 - de) > 1e-5f;
    const float kn = (te - z0) / (float)n, da = (ae - aa) / (float)n;
    float tp = z0;
    int j = 0;   // aktuelles Stützintervall (die Punkte laufen nach vorn)
    for (int k = 1; k <= n; k++) {
        float t = te, u = ue;
        if (k < n) {
            u = plut(AU, aa + da * (float)k);   // gleich lange Stücke des Bogens
            if (lin) {   // Tiefe, an der der Wandabstand u·Radius ist: stückweise linear zwischen den Stützstellen
                const float dk = u * rh;
                while (j < m - 2 && !((KD[j] - dk) * (KD[j + 1] - dk) <= 0)) j++;
                const float a = KD[j], b = KD[j + 1];
                t = fabsf(a - b) > 1e-6f ? KZ[j] + (KZ[j + 1] - KZ[j]) * (a - dk) / (a - b) : KZ[j + 1];
            } else {
                t = z0 + kn * (float)k;
            }
            if (t < tp) t = tp;
            if (t > te) t = te;
        }
        tp = t;
        if (t < NEAR) continue;
        if (!prof_sample(i, fw, t, u, &sg, dxi, dyi, amp, across2, q, fogcol)) return true;
    }
    if (cross) {
        wall_close(i, fw, te, sg.ex, sg.ey, dxi, dyi, l, amp, across2, fogcol, ytop[i], ybot[i]);
        return true;
    }
    return false;
}

// Spalte i bei Tiefe z (SDF sv, Ort fx/fy 16.16) nahe einer Wand mit Profil, nicht sicher verdeckt. Eigene
// Funktion, damit die heiße Schleife für Gelände und eckige Wände schlank bleibt. 0 = keine Rundung hier (normal
// weiter), 1 = erledigt, 2 = Spalte fertig.
// force: der Punkt ist sicher verdeckt, aber übersprungene sichtbare Schritte davor müssen noch gezeichnet werden.
static __attribute__((noinline)) int prof_column(int i, int fw, float z, float sv, int32_t fx, int32_t fy, float dxi, float dyi,
                                                 int l, int amp, float across2, const prof_ctx *q, uint32_t fogcol, bool force) {
    prof_pt g;
    prof_at_h((float)fx * (1.0f / 65536.0f), (float)fy * (1.0f / 65536.0f), &g);
    if (g.u >= 1 && pu[i] >= 1 && sv > 0 && !ppend[i]) { pu[i] = g.u; return 0; }
    if (!q->draw && !force && sv > 0 && pkn[i] < PKN) {   // Abschnitt verlängern, diesen Schritt als Stützstelle merken
        pkz[i][pkn[i]] = z; pkd[i][pkn[i]] = sv; pkn[i]++;
        ppend[i] = 1;
        return 1;
    }
    bool done = prof_steps(i, fw, pzz[i], psd[i], pu[i], z, sv, &g, dxi, dyi, l, amp, across2, q, fogcol);
    ppend[i] = 0; pkn[i] = 0;
    psd[i] = sv; pzz[i] = z; pu[i] = g.u;
    return done || ytop[i] >= ybot[i] ? 2 : 1;
}

// Wasser (Abschnitt „Wasser“ am Dateiende): Das Gelände merkt sich, welche Pixel Wasseroberfläche sind – WZ hält deren
// Tiefe (= Z-Puffer beim Zeichnen; überzeichnet ein Modell den Pixel, stimmt sie nicht mehr), wy0/wy1 den Zeilenbereich
// je Spalte. wsp: vorzeichenbehaftete Wassertiefe des vorigen Bodenpunkts der Spalte (Wasserlinie zwischen zwei Punkten).
static uint16_t WZ[RMAX * RMAX];
static int16_t wy0[RMAX], wy1[RMAX];
static float wsp[RMAX];
static void water_pass(float t);
static const char *water_patch(int x0, int y0, int w, int h, const uint8_t *rgba);   // vox_patch(2, …)
static void water_mips(int x0, int y0, int x1, int y1);     // Wasserlinie der Mip-Stufen (Stück ohne Umbruch, inklusiv)
// span() hat in Spalte i die Zeilen [ya, yb) gezeichnet, von s (oben, Zeile sy, Tiefe ds) bis zum vorigen Punkt (unten,
// Zeile py, Tiefe dp). Nass ist, wo die linear dazwischen laufende Tiefe > 0 ist.
// hs, hp: Höhe der Enden (Welt). Die Wasserlinie liegt, wo die Tiefe 0 wird – aber nie über dem Wasserspiegel: Steigt die
// Spanne steil an (Klippe ins Wasser), ist sie oberhalb des Spiegels Fels, auch wenn die (bilineare) Tiefe dort noch nicht
// ganz 0 ist. Ohne das reichten Wasserpixel je Spalte verschieden weit die Wand hinauf (blaue senkrechte Striche).
static inline void water_mark(int i, int fw, int ya, int yb, float sy, float py, float ds, float dp, float hs, float hp) {
    if (ds <= 0 && dp <= 0) return;
    int a = ya, b = yb;
    if (ds <= 0 || dp <= 0) {
        float f = ds / (ds - dp);   // Anteil von s aus bis zur Wasserlinie (Tiefe)
        const float hw = ds > 0 ? hs : hp, hl = ds > 0 ? hp : hs;   // Wasserende: Spiegel; Landende
        if (hl > hw + 0.25f) {     // nur bis 0,25 Welteinheiten über den Spiegel
            const float fh = (hw + 0.25f - hw) / (hl - hw);   // Anteil vom Wasserende aus
            const float fs = ds > 0 ? fh : 1.0f - fh;          // von s aus gemessen
            f = ds > 0 ? (f < fs ? f : fs) : (f > fs ? f : fs);
        }
        const float yc = sy + (py - sy) * f;
        const int c = (int)(yc + 0.5f);
        if (ds > 0) { if (c < b) b = c; }
        else if (c > a) a = c;
    }
    if (a >= b) return;
    uint16_t *w = WZ + a * fw + i;
    const uint16_t *zz = ZB + a * fw + i;
    for (int y = a; y < b; y++, w += fw, zz += fw) *w = *zz;
    if (a < wy0[i]) wy0[i] = (int16_t)a;
    if (b - 1 > wy1[i]) wy1[i] = (int16_t)(b - 1);
}

// dyn = dynamischer Himmel (Nebel pro Spalte, Tageslicht, Wolkenschatten); als Konstante eingesetzt, damit der
// alte Weg keine zusätzlichen Zweige/Register in der heißen Schleife bezahlt
static inline __attribute__((always_inline)) void terrain_impl(const vox_pass *ps, const bool dyn, const bool rot) {
    const int i0 = ps->i0, i1 = ps->i1;
    int active = 0;  // Spalten mit offenem Bereich (beim Rollen sind Randspalten von Anfang an leer)
    for (int i = i0; i < i1; i++) active += ytop[i] < ybot[i];
    const bool has_ceil = M.ce[0] != NULL;
    const float detail = ps->detail;
    float z = 1.0f;
    const float cam_z = C.z, hs = M.hscale;
    const float thb = C.cx / C.focal;  // halbe Breite des Ziels (beim Rollen breiter als der Bildschirm)
    const float lxk = C.ca + C.sa * thb, lyk = C.sa - C.ca * thb;  // linker Rand pro Entfernung
    const float sxk = -C.sa / C.focal, syk = C.ca / C.focal;       // pro Spalte
    const uint32_t *fogc = C.fogc;
    const land_shade *shi = ps->shadow;
    const uint32_t fogcol = C.fog;
    const int fw = rot ? FW : DG_W;  // ohne Drehung konstante Zeilenlänge (schnellere Füllschleifen)
    // Frühes Ende: höchster Boden und tiefste Decke relativ zur Kamera (Welteinheiten)
    const float hi = M.fmax * hs - cam_z, lo = M.cmin * hs - cam_z;
    const bool ceil_closed = has_ceil && M.cmin < 255;
    const float kfar = C.focal / C.dist;
    const float grain = ps->grain * 256.0f;
    const float hfix = hs * 65536.0f;
    // beim Rollen leere Randspalten gleich als fertig markieren (active zählt nur offene)
    for (int i = i0; i < i1; i++) {
        pf[i].y = pc[i].y = 1e9f; fin[i] = ytop[i] >= ybot[i]; psd[i] = 1e9f;
        cdx[i] = lxk + (i + 0.5f) * sxk; cdy[i] = lyk + (i + 0.5f) * syk;
    }
    const bool wat = M.wsd[0] != NULL;   // Wasser: Wasserpixel markieren (water_mark)
    if (wat) for (int i = i0; i < i1; i++) { wy0[i] = 32767; wy1[i] = -1; wsp[i] = -127.0f; }
    // Mit Wänden kein frühes Ende über die Höhengrenzen: Boden und Decke sind bis an die Wand flach
    // gezogen, den offenen Rest der Spalte füllt erst die Wand
    const bool walls = M.sdf != NULL, prof = M.prf != NULL;
    const bool wtx = WTR.on || SR.on;   // Wandtextur/Oberflächen: Wandinfo und Material je sichtbarem Bodenpunkt
    const bool srf = SR.on;
    if (srf && !sj_ready) sj_init();
    if (prof) {   // Profil: jede Spalte beginnt am Kameraort (steht die Kamera selbst in einer Rundung)
        prof_pt g;
        prof_at_h(C.x, C.y, &g);
        for (int i = i0; i < i1; i++) { psd[i] = g.d; pzz[i] = NEAR; pu[i] = g.u; ppend[i] = 0; pkn[i] = 0; }
    }
    // Above the entire heightfield, near slices project below the viewport.
    // Retain the original depth-grid phase and the last hidden slice for interpolation.
    float empty_until = 0;
#ifdef DG_EDITOR_VIEW
    if (!has_ceil && !walls && hi < 0) {
        float below = 0;
        for (int i = i0; i < i1; i++) {
            float d = ybot[i] - hzc[i];
            if (d > below) below = d;
        }
        if (below > 0) empty_until = -hi * C.focal / below;
    }
#endif
    int zi = 0;   // Nummer des Tiefenschritts
    while (z < C.dist && active > 0) {
        int fog = fog_of(z);
        // Detail nach Sichtbarkeit: im Nebel dürfen die Schritte bis doppelt so weit sein
        float step = z * detail * C.stepk * (1.0f + fog * (1.0f / 256.0f));
        if (step < 0.3f) step = 0.3f;
        float znext = z + step;
        // Erst ab z = 48: Nah an der Kamera liegen viele Oktavwechsel der Zweierpotenz-Schritte (0,25 → 0,5 → 1 …),
        // deren Lücke zur ersten Scheibe des neuen Rasters jedes Bild anders ist – das pumpte (vorwärts nah +46–75 %).
        // Querschnittsprofil (PROF_SKIP > 1): welche Scheiben die Rundung voll rechnen, wählt davor die Nummer ab der
        // Kamera, ab hier die Nummer der Scheibe auf dem Raster – ebenfalls an der Welt verankert, sonst spränge die
        // Auswahl beim Fliegen (mit der Nummer ab der Kamera gemessen: Mine bei quality 0 mittel ×4).
        bool pdraw = zi % PROF_SKIP == 0;
        if (z >= 48.0f) {
            // An der Welt verankern: Schritt als Zweierpotenz, nächste Scheibe auf dessen Raster im Odometer-Weg.
            // Sonst liegen die Scheiben in jedem Bild im gleichen Kameraabstand, die Karte rutscht beim Fliegen
            // darunter durch und Farbbänder/Kuppen kriechen (VOXEL-MOIRE.md §5.1, fern −39 %). Für alle Spalten
            // und Streifen gleich: hängt nur von z, Odometer und Nebel ab.
            int e;
            float m = frexpf(step, &e);                       // step = m·2^e, m in [0,5, 1)
            float s2 = ldexpf(1.0f, m >= 0.70710678f ? e : e - 1);
            if (s2 < 0.25f) s2 = 0.25f;
            // jede 2. Scheibe des Rasters: verschachtelt sich mit den Zweierpotenz-Oktaven (gemessen ruhiger als jede 3.)
            if (prof) pdraw = PROF_SKIP == 1 || ((int)floorf((z + C.odo) / s2 + 0.5f) & 1) == 0;
            znext = (floorf((z + C.odo) / s2) + 1.0f) * s2 - C.odo;
            if (znext <= z + 1e-3f) znext += s2;
            step = s2;
        }
        if (znext < empty_until) { z = znext; zi++; continue; }
        // Mip-Stufe nach dem Fußabdruck: quer der Spaltenabstand, längs ein Teil der Schrittweite
        // (den Rest glättet der Verlauf zwischen den Schritten). Bilinear verträgt bis ~1 Texel pro Spalte.
        float foot0 = z / C.focal, foot = foot0, along = step * LOD_ALONG, across2 = foot0 * foot0;
        if (along > foot) foot = along;
        int l = 0;
        while (l < M.levels - 1 && foot > LOD_MAX) { foot *= 0.5f; l++; }
        // Abtastungen längs (wie FLAUSCH-KART): Ein Schritt überspringt step/2^l Texel der gewählten Stufe
        const float alt = step / (float)(1 << l);
        const int ntap = alt <= 1.5f ? 1 : alt <= 4.5f ? 3 : 5;
        const float tstep = step * 65536.0f;
        // Körnung: Stärke nach Nebel; welche Detailstufe (oder keine) entscheidet span() pro Spanne
        int amp = grain <= 0 ? 0 : (int)(grain * (256 - fog) / 256);
        const float gk = hs / (256.0f * (float)(1 << l));
        float k = C.focal / z, base = cam_z * k, hk = hs * k;
        // so weit hinauf kann der höchste Boden über alle restlichen z noch reichen, so weit herab die tiefste Decke
        float fl_lim = -hi * (hi >= 0 ? k : kfar);
        float ce_lim = ceil_closed ? -lo * (lo >= 0 ? kfar : k) : -1e9f;
        const bool shz = dyn && shi->shadow && fog < 150;  // Wolkenschatten nur, solange der Nebel sie nicht schluckt
        int kz = 0;
        uint32_t laz = 0;
        if (dyn) {  // pro Tiefe: Tageslicht mit Nebel verrechnet
            kz = (256 - fog) * shi->lk >> 8;
            laz = fogpart(shi->la, 256 - fog);
        }
        const prof_ctx pq = {dyn, kz, fog, laz, shi, pdraw};
        // Farbe eines Abtastpunkts: Nebel, beim dynamischen Himmel dazu Tageslicht (und am Boden Wolkenschatten).
        // Der Verlauf in span() mischt dann zwischen schon fertig schattierten Punkten.
#define LCOL(p_, sh_) (dyn ? land_dyn((p_), kz, laz, fog, fogc ? fogc[i] : fogcol, shi, (sh_) && shz, fx, fy)                            : fog ? fogmix((p_), fog, fogcol) : (p_) & 0xFFFFFF)
        int32_t fx = (int32_t)((C.x + z * lxk + z * sxk * 0.5f) * 65536.0f);
        int32_t fy = (int32_t)((C.y + z * lyk + z * syk * 0.5f) * 65536.0f);
        int32_t dfx = (int32_t)(z * sxk * 65536.0f), dfy = (int32_t)(z * syk * 65536.0f);
        const int sh = 16 + l, wb = M.wb - l;
        const uint32_t xm = (uint32_t)(M.w >> l) - 1, ym = (uint32_t)(M.h >> l) - 1;
        const uint32_t *fl = M.fl[l], *ce = has_ceil ? M.ce[l] : NULL;
        const uint8_t *fmx = M.fx[l], *cmn = has_ceil ? M.cn[l] : NULL;
        const int32_t half = 1 << (sh - 1);
        // Auf jeder Stufe bilinear: mit dem nächsten Texel zieht jede Spalte an steilen Hängen die Farbe eines
        // einzigen Texels über die ganze Höhe, und von Spalte zu Spalte wechselt er -> senkrechte Streifen.
        // Auf dem Miyoo kostet bilinear kaum etwas (gemessen < 1.6 ms samt gröberer Schritte, am PC ±3 %).
        fx += dfx * i0; fy += dfy * i0;
        for (int i = i0; i < i1; i++, fx += dfx, fy += dfy) {
            if (fin[i]) continue;
            int top = ytop[i], bot = ybot[i];
            if (top >= bot || (!walls && hzc[i] + fl_lim >= bot && hzc[i] + ce_lim <= top)) { fin[i] = 1; active--; continue; }
            if (walls) {
                // Wand: SDF bilinear an der Abtaststelle; Nulldurchgang seit dem letzten Schritt?
                int32_t qx = fx - 32768, qy = fy - 32768;
                int ix = qx >> 16, iy = qy >> 16;
                float wtx = (float)(qx & 0xFFFF) * (1.0f / 65536.0f), wty = (float)(qy & 0xFFFF) * (1.0f / 65536.0f);
                const int wm = M.w - 1, hm = M.h - 1;
                const float *sd = M.sdf;
                int r0 = (iy & hm) * M.w, r1 = ((iy + 1) & hm) * M.w, c0 = ix & wm, c1 = (ix + 1) & wm;
                float sa = sd[r0 + c0] + (sd[r0 + c1] - sd[r0 + c0]) * wtx, sb = sd[r1 + c0] + (sd[r1 + c1] - sd[r1 + c0]) * wtx;
                float sv = sa + (sb - sa) * wty;
                const int cell = (iy & hm) * M.w + (ix & wm);
                const float ue = prof && sv < M.rmax ? sv * (float)(M.prf[cell] & 0xFFFF) * (1.0f / 4096.0f) : 2.0f;   // u grob
                if (prof && (ue < 1.5f || pu[i] < 1)) {
                    // nahe einer Wand: erst die Schranke (sicher verdeckt -> nur Lage merken), sonst die Rundung in
                    // eigenen Schritten (außerhalb der heißen Schleife)
                    const uint8_t *bd = M.pbd + 4 * cell;
                    const float yf = hzc[i] + base - bd[0] * hk, yc = hzc[i] + base - bd[1] * hk;
                    const bool hid = sv > 0 && yf >= bot && yc <= top;
                    if (hid && !ppend[i]) {
                        pf[i] = (vox_pt){yf, z, PEND, fx, fy, (int32_t)(bd[0] * hfix), 0, 0};
                        pc[i] = (vox_pt){yc, z, PEND, fx, fy, (int32_t)(bd[1] * hfix), 0, 0};
                        psd[i] = sv; pzz[i] = z; pu[i] = ue;
                        continue;
                    }
                    int r = prof_column(i, fw, z, sv, fx, fy, lxk + (i + 0.5f) * sxk, lyk + (i + 0.5f) * syk, l, amp, across2,
                                        &pq, fogc ? fogc[i] : fogcol, hid);
                    if (r) {
                        if (r == 2) { fin[i] = 1; active--; }
                        continue;
                    }
                } else if (prof) {
                    pu[i] = ue;
                }
                if (sv <= 0) {
                    wall_column(i, fw, z, sv, fx, fy, lxk + (i + 0.5f) * sxk, lyk + (i + 0.5f) * syk, l, amp, across2,
                                fogc ? fogc[i] : fogcol, top, bot);
                    fin[i] = 1; active--;
                    continue;
                }
                psd[i] = sv; pzz[i] = z;
            }
            int32_t gx = fx - half, gy = fy - half;  // bilinear: auf Texelmitten beziehen
            uint32_t x0 = (uint32_t)(gx >> sh) & xm, y0 = (uint32_t)(gy >> sh) & ym;
            int tx = (gx >> (sh - 8)) & 255, ty = (gy >> (sh - 8)) & 255;
            vox_pt s = {0, z, 0, fx, fy, 0, 0, 0};
            if (hzc[i] + base - (float)fmx[y0 << wb | x0] * hk >= bot) {
                // sicher verdeckt: ein Texel genügt für den Verlauf zum nächsten sichtbaren Punkt (an Wänden aus der Wandfarbe wie
                // die sichtbaren Punkte – sonst zöge der Verlauf z. B. den Wasserton des Ufers eine Klippe hinauf)
                uint32_t p = fl[y0 << wb | x0];
                if (wtx && M.wi[((uint32_t)(fy >> 16) & (uint32_t)(M.h - 1)) * (uint32_t)M.w + ((uint32_t)(fx >> 16) & (uint32_t)(M.w - 1))])
                    p = (l ? M.wcm[l] : M.wcol)[y0 << wb | x0];
                s.c = LCOL(p, true);
                s.y = hzc[i] + base - (float)(p >> 24) * hk;
                s.wh = (int32_t)((float)(p >> 24) * hfix);
                if (wat) wsp[i] = 1e9f;   // Wasser: verdeckt, Tiefe unbekannt (kein Kartenzugriff)
            } else {
                float hb;
                uint32_t x1 = (x0 + 1) & xm, y1 = (y0 + 1) & ym;
                // Wandtextur: Wandinfo; nah (Stufe 0) an Wänden die längs geglättete Grundfarbe (gleiche Höhenbytes)
                const uint32_t *cl = fl;
                if (wtx) {
                    const uint32_t t = ((uint32_t)(fy >> 16) & (uint32_t)(M.h - 1)) * (uint32_t)M.w + ((uint32_t)(fx >> 16) & (uint32_t)(M.w - 1));
                    s.wi = M.wi[t];
                    if (s.wi) { cl = l ? M.wcm[l] : M.wcol; s.wi = wt_str(s.wi, fx, fy); }
                    if (srf) s.mi = M.smat[t];
                }
                uint32_t qa = cl[y0 << wb | x0], qb = cl[y0 << wb | x1], qc = cl[y1 << wb | x0], qd = cl[y1 << wb | x1];
                uint32_t p = bilerp(qa, qb, qc, qd, tx, ty, &hb);
                if (ntap > 1) {
                    // Überspringt ein Schritt mehr als 1,5 Texel, liest ein einzelner Punkt nur einen davon: beim
                    // Drehen und Fliegen springen Flecken und Streifen der Farbkarte. Darum 3 bzw. 5 Abtastungen
                    // gleichmäßig über die Schrittweite längs des Strahls, Farbe gemittelt (anisotrop wie bei
                    // FLAUSCH-KART). Die Mitte ist die schon gelesene; die Höhe bleibt ihre (Silhouetten).
                    static const float T3[2] = {-1.0f / 3, 1.0f / 3}, T5[4] = {-0.4f, -0.2f, 0.2f, 0.4f};
                    const float *tc = ntap == 3 ? T3 : T5;
                    const float ux = tstep * (lxk + (i + 0.5f) * sxk), uy = tstep * (lyk + (i + 0.5f) * syk);
                    uint32_t sr = p >> 16 & 255, sg = p >> 8 & 255, sb = p & 255;
                    for (int j = 0; j < ntap - 1; j++) {
                        int32_t hx = fx + (int32_t)(tc[j] * ux) - half, hy = fy + (int32_t)(tc[j] * uy) - half;
                        uint32_t u0 = (uint32_t)(hx >> sh) & xm, v0 = (uint32_t)(hy >> sh) & ym;
                        uint32_t u1 = (u0 + 1) & xm, v1 = (v0 + 1) & ym;
                        float h2;
                        uint32_t q = bilerp(cl[v0 << wb | u0], cl[v0 << wb | u1], cl[v1 << wb | u0], cl[v1 << wb | u1],
                                            (hx >> (sh - 8)) & 255, (hy >> (sh - 8)) & 255, &h2);
                        sr += q >> 16 & 255; sg += q >> 8 & 255; sb += q & 255;
                    }
                    const uint32_t m = ntap == 3 ? 342 : 205;   // 1/3 bzw. 1/5 in 1/1024
                    p = (sr * m >> 10) << 16 | (sg * m >> 10) << 8 | (sb * m >> 10) | (p & 0xFF000000u);
                }
#ifdef DG_EDITOR_VIEW
                if (C.clip) {   // Editor (Höhlen-Übersicht): außerhalb der Karte keine Kopie, sondern dunkler Grund auf Höhe 0
                    const float wx = (float)fx * (1.0f / 65536.0f) + (C.rx - C.x), wy = (float)fy * (1.0f / 65536.0f) + (C.ry - C.y);
                    if (wx < 0 || wy < 0 || wx >= (float)M.w || wy >= (float)M.h) { p = 0x0b0914u; hb = 0; }
                }
#endif
                if (amp > 0 || srf) slope(qa, qb, qc, qd, tx, ty, gk, &s.gx, &s.gy);
                s.c = LCOL(p, true);
                s.y = hzc[i] + base - hb * hk;
                s.wh = (int32_t)(hb * hfix);
                float wsd_ = 0;   // Wasser: Tiefe hier bilinear (Wasserlinie zwischen den Texeln)
                if (wat) {
                    // Blöcke ohne Wasser in der Nähe (8×8, kleine Karte im Cache): ohne Zugriff auf die Wasserlinie
                    if (M.wnb[l][(y0 >> 3) * (uint32_t)M.wnbw[l] + (x0 >> 3)]) {
                        const int8_t *ws = M.wsd[l];
                        const int wa = ws[y0 << wb | x0], wb_ = ws[y0 << wb | x1], wc = ws[y1 << wb | x0], wd = ws[y1 << wb | x1];
                        // weit weg von jedem Wasser (alle vier WATER_FAR, der kleinste Wert): ohne Rechnung
                        wsd_ = wa + wb_ + wc + wd == 4 * WATER_FAR ? (float)WATER_FAR
                             : (float)((wa * (256 - tx) + wb_ * tx) * (256 - ty) + (wc * (256 - tx) + wd * tx) * ty) * (1.0f / 65536.0f);
                    } else {
                        wsd_ = (float)WATER_FAR;
                    }
                }
                if (srf && wat && wsd_ > 0.0f) s.mi |= 0x20;   // Oberflächen: Punkt liegt im Wasser (Farbe = Gewässergrund)
                if (s.y < bot) {
                    int yy = s.y <= top ? top : (int)s.y;
                    span(i, fw, yy, bot, &s, prev_pt(&pf[i], &s), amp, across2);
                    if (wat) {   // Wasser
                        const bool pv = pf[i].y < 1e8f && wsp[i] < 1e8f;
                        water_mark(i, fw, yy, bot, s.y, pv ? pf[i].y : (float)bot, wsd_, pv ? wsp[i] : wsd_,
                                   (float)s.wh * (1.0f / 65536.0f), pv ? (float)pf[i].wh * (1.0f / 65536.0f) : (float)s.wh * (1.0f / 65536.0f));
                    }
                    bot = yy;
                    ybot[i] = (int16_t)bot;
                }
                if (wat) wsp[i] = wsd_;
            }
            pf[i] = s;
            if (ce && hzc[i] + base - (float)cmn[y0 << wb | x0] * hk <= top) {
                pc[i].y = 1e9f;   // Decke hier sicher verdeckt
            } else if (ce) {
                // Decke: bilinear, solange keine offene Stelle (Himmel) mitgemischt würde
                uint32_t x1 = (x0 + 1) & xm, y1 = (y0 + 1) & ym;
                uint32_t a = ce[y0 << wb | x0], b = ce[y0 << wb | x1], c2 = ce[y1 << wb | x0], d2 = ce[y1 << wb | x1];
                uint32_t q;
                float cb, cgx = 0, cgy = 0;
                if ((a >> 24) != 255 && (b >> 24) != 255 && (c2 >> 24) != 255 && (d2 >> 24) != 255) {
                    q = bilerp(a, b, c2, d2, tx, ty, &cb);
                    if (amp > 0 || srf) slope(a, b, c2, d2, tx, ty, gk, &cgx, &cgy);
                } else {
                    q = ce[((uint32_t)(fy >> sh) & ym) << wb | ((uint32_t)(fx >> sh) & xm)];
                    cb = (float)(q >> 24);
                }
                if ((q >> 24) != 255) {
                    vox_pt e = {hzc[i] + base - cb * hk, z, LCOL(q, false), fx, fy, (int32_t)(cb * hfix), cgx, cgy, 0, 0};
                    if (srf && M.smatc)
                        e.mi = (uint8_t)(M.smatc[((uint32_t)(fy >> 16) & (uint32_t)(M.h - 1)) * (uint32_t)M.w + ((uint32_t)(fx >> 16) & (uint32_t)(M.w - 1))] | 0x40);
                    if (e.y > top) {
                        int yy = e.y >= bot ? bot : (int)e.y;
                        // von oben (voriger, näherer Punkt) nach unten (dieser Punkt)
                        span(i, fw, top, yy, prev_pt(&pc[i], &e), &e, amp, across2);
                        top = yy;
                        ytop[i] = (int16_t)top;
                    }
                    pc[i] = e;
                } else {
                    pc[i].y = 1e9f;   // offen: kein Verlauf über die Lücke hinweg
                }
            }
            if (top >= bot) { fin[i] = 1; active--; }
        }
        z = znext;
        zi++;
    }
#undef LCOL
}

typedef struct { int y0, y1, x0, x1; } model_rows;
static void models_job(void *arg) {
    const model_rows *r = arg;
    RY0 = r->y0; RY1 = r->y1; RX0 = r->x0; RX1 = r->x1;
    for (int i = 0; i < n_inst; i++) if (INST[i].shadow > 0) draw_shadow(&INST[i]);
    for (int i = 0; i < n_inst; i++) draw_inst(&INST[i]);
}
// par: beide Kerne, jeder die linke bzw. rechte Bildhälfte. Modelle ganz in der anderen Hälfte überspringt
// draw_inst sofort, nur die über der Mitte rechnen beide (mit Props-Wäldern lohnt sich das). Ohne par (der andere
// Kern ist schon beschäftigt) zeichnet einer alles.
// Mehr als zwei Kerne: Spaltenstreifen über dg_par_for (MOD_STRIPS), optional mit der Himmelsarbeit als erstem Stück.
#define MOD_STRIPS 4
typedef struct { bool sky; } models_par;
static void models_strip(int k, void *ctx) {
    const models_par *mp = ctx;
    if (mp->sky && k-- == 0) { sky_work(); return; }   // Stück 0 zuerst vergeben: die längste Einzelarbeit
    const model_rows r = {C.y0, C.y1, k * FW / MOD_STRIPS, (k + 1) * FW / MOD_STRIPS};
    models_job((void *)&r);
}
static void post_job(void *arg);
static void draw_models_with(bool par, bool sky) {
    model_rows a = {C.y0, C.y1, 0, FW}, b = a;
    vcam_setup();
    g3d_begin(&VCAM);   // Kamera für g3d.project (die Anmeldungen hat vox_render schon übernommen)
    if (dg_par_threads() > 2 && (n_inst >= 8 || sky)) {
        models_par mp = {sky};
        if (n_inst > 0) dg_par_for(MOD_STRIPS + sky, models_strip, &mp);
        else sky_work();
    } else if (sky) {
        int w_sky = 0, w_draw = 1;
        dg_par_run(post_job, &w_sky, &w_draw);
    } else if (par && par_run && n_inst >= 8) {
        a.x1 = b.x0 = FW / 2;
        par_run(models_job, &b, &a);
    } else {
        models_job(&a);
    }
    n_inst = 0;
}
static void draw_models(bool par) { draw_models_with(par, false); }

// Himmel: Spalten [i0, i1) auf einem Kern, Z-Puffer der Himmelspixel = 0xFFFF (Modelle/Sprites davor)
typedef struct { int i0, i1, slot; } sky_pass;
static void sky_job(void *arg) {
    const sky_pass *p = arg;
    sky_cols(p->i0, p->i1, ytop, ybot, p->slot);
    for (int i = p->i0; i < p->i1; i++) {
        uint16_t *zp = ZB + ytop[i] * FW + i;
        for (int y = ytop[i]; y < ybot[i]; y++, zp += FW) *zp = 0xFFFF;
    }
}

static void post_job(void *arg) {
    if (*(const int *)arg == 0) sky_work();
    else { model_rows a = {C.y0, C.y1, 0, FW}; models_job(&a); }
}

static void terrain_cols(void *arg) {
    const vox_pass *ps = arg;
    bool dyn = ps->shadow != NULL;
    if (FW != DG_W) { if (dyn) terrain_impl(ps, true, true); else terrain_impl(ps, false, true); }
    else if (dyn) terrain_impl(ps, true, false);
    else terrain_impl(ps, false, false);
}

// Kamera ohne Umklappen für den Himmel: Wolken dürfen beim Sprung über den Kartenrand nicht mitspringen
static struct { double x, y; float lx, ly; bool ok; } U;

// Pro Spalte des gedrehten Zwischenpuffers: Zeilen, die im gedrehten Bildrechteck liegen (+1 Pixel Rand)
static void rot_ranges(int vw, int vh, int fh) {
    const float ik = VH > 1 ? 1.0f / (float)VH : 1.0f;   // Bildschirm -> Puffer (halbe Auflösung)
    float hw = vw * 0.5f * ik + 1.0f, hh = vh * 0.5f * ik + 1.0f, rc = C.rc, rs = C.rs;
    for (int i = 0; i < FW; i++) {
        float bx = i + 0.5f - C.bcx, lo = -1e9f, hi = 1e9f;
        // Bildschirm-x = rc·bx − rs·by ∈ [−hw, hw]
        if (fabsf(rs) > 1e-6f) {
            float a = (rc * bx - hw) / rs, b = (rc * bx + hw) / rs;
            if (a > b) { float t = a; a = b; b = t; }
            if (a > lo) lo = a;
            if (b < hi) hi = b;
        } else if (fabsf(rc * bx) > hw) lo = hi = 0;
        // Bildschirm-y = rs·bx + rc·by ∈ [−hh, hh]
        if (fabsf(rc) > 1e-6f) {
            float a = (-hh - rs * bx) / rc, b = (hh - rs * bx) / rc;
            if (a > b) { float t = a; a = b; b = t; }
            if (a > lo) lo = a;
            if (b < hi) hi = b;
        } else if (fabsf(rs * bx) > hh) lo = hi = 0;
        int t = lo < hi ? clampi((int)floorf(lo + C.bcy), 0, fh) : 0;
        int b = lo < hi ? clampi((int)ceilf(hi + C.bcy), 0, fh) : 0;
        ytop[i] = (int16_t)t; ybot[i] = (int16_t)(b > t ? b : t);
    }
}

// Zwischenpuffer gedreht (nächster Nachbar, Festkomma schrittweise) in den Framebuffer
static uint16_t ZS[DG_W * DG_H];
static void rot_blit(int y0, int y1);
static void blit_strip(int k, void *ctx) {
    const vox_rows *r = ctx;
    const int a = r->y0 + k * (r->y1 - r->y0) / 8, b = r->y0 + (k + 1) * (r->y1 - r->y0) / 8;
    if (a < b) rot_blit(a, b);
}
static void rot_blit(int y0, int y1) {
    const float ik = VH > 1 ? 1.0f / (float)VH : 1.0f;   // Puffer in halber Auflösung: je Bildschirmpixel ein halber Pufferpixel
    float rc = C.rc * ik, rs = C.rs * ik;
    int32_t du = (int32_t)(rc * 65536.0f), dv = (int32_t)(-rs * 65536.0f);
    if (VH > 1 && C.rs == 0.0f) {
        // halbe Auflösung ohne Rollen: jede Bildzeile ist eine verdoppelte Pufferzeile, die Zeile darunter oft dieselbe
        // (dann nur kopieren). Den Tiefenpuffer in Bildschirmauflösung braucht danach niemand (Nachbearbeitung lief im Puffer).
        int lastw = -1;
        for (int y = y0; y < y1; y++) {
            const float sx = 0.5f - C.scx, sy = y + 0.5f - C.scy;
            const int32_t u0 = (int32_t)((rc * sx + rs * sy + C.bcx) * 65536.0f);
            const int w = (int)((-rs * sx + rc * sy + C.bcy) * 65536.0f) >> 16;
            uint32_t *d = dg_fb + y * DG_W;
            if (w == lastw) { memcpy(d, d - DG_W, sizeof(uint32_t) * DG_W); continue; }
            lastw = w;
            const uint32_t *src = RB + w * FW;
            int32_t u = u0;
            for (int x = 0; x < DG_W; x++, u += du) d[x] = src[u >> 16];
        }
        return;
    }
    for (int y = y0; y < y1; y++) {
        float sx = 0.5f - C.scx, sy = y + 0.5f - C.scy;
        int32_t u = (int32_t)((rc * sx + rs * sy + C.bcx) * 65536.0f);
        int32_t w = (int32_t)((-rs * sx + rc * sy + C.bcy) * 65536.0f);
        uint32_t *d = dg_fb + y * DG_W;
        uint16_t *zs = ZS + y * DG_W;
        for (int x = 0; x < DG_W; x++, u += du, w += dv) {
            int k = (w >> 16) * FW + (u >> 16);
            d[x] = RB[k];
            zs[x] = ZB[k];
        }
    }
    // ZS -> ZB erst nach allen Bändern (blit_strip): ZB ist hier noch Quelle im Pufferformat
}

#define VOX_STRIPS 24   // Spaltenstreifen fürs Gelände: Himmelsspalten sind früh fertig, Bergspalten nicht – feiner verteilt (4 Kerne)
static vox_pass strips[VOX_STRIPS];
static void terrain_strip(int k, void *ctx) { terrain_cols(&((vox_pass *)ctx)[k]); }

static int QUALITY = 2;
void vox_set_quality(int q) { QUALITY = q < 0 ? 0 : q > 2 ? 2 : q; }
// 3D-Maßstab (Geräteprofil [render] voxscale): 2 = die Welt rendert in halber Auflösung in den Zwischenpuffer und wird
// pixelgenau verdoppelt (RG35XX Pro: 3D in 320×240, HUD in 640×480), 1 = volle Auflösung
void vox_set_scale(int s) { VHMAX = s >= 2 ? 2 : 1; }
static float vox_target = 9.0f;   // Hybrid: Zielzeit je Bild für vox (ms)
void vox_set_target(float ms) { vox_target = ms > 2 ? ms : 2; DQ.on = true; }
static bool vox_hybrid;   // [render] voxhybrid = 1: oben voll, unten halb (zeilenweise; lohnt bei Voxel Space wenig: Kosten je Spalte)
void vox_set_hybrid(bool on) { vox_hybrid = on; }
#if DG_HD > 1
// HD-Modus (PC/Web): die Qualitätsstufe folgt der gemessenen Renderzeit (Browser = ein Kern, 4× Pixel). Nur Darstellung –
// Spielzustand und Replays bleiben unberührt; auf dem Gerät (DG_HD = 1) gilt weiter allein QUALITY.
static struct { double avg; int q, hold; } AQ = {0, -1, 0};
static int auto_quality(void) {
    if (AQ.q < 0 || AQ.q > QUALITY) AQ.q = QUALITY;
    return AQ.q;
}
static void auto_quality_note(double ms) {
    AQ.avg = AQ.avg > 0 ? AQ.avg * 0.92 + ms * 0.08 : ms;
    if (AQ.hold > 0) { AQ.hold--; return; }
    if (AQ.avg > 13.0 && AQ.q > 0) { AQ.q--; AQ.hold = 90; AQ.avg = 0; }               // zu langsam: eine Stufe runter
    else if (AQ.avg < 6.0 && AQ.q < QUALITY) { AQ.q++; AQ.hold = 240; AQ.avg = 0; }    // viel Luft: wieder hoch
}
#define VOX_Q auto_quality()
#else
#define VOX_Q QUALITY
#endif

// Phasenmessung (Umgebung DG_VOXPROF=1): Mittel je 60 Bilder ins Log – Gerätevergleich CPU/GPU ohne Profiler
static struct { int on, n; double t[10]; } VP;
static const char *const VP_NAME[10] = {"himmel-tab", "props/streu", "gelaende", "himmel", "modelle", "wasser", "post", "sprites", "verdoppeln", "rest"};
#define VP_MARK(k) do { if (VP.on > 0) { const double t_ = dg_time_ms(); VP.t[k] += t_ - vp_t; vp_t = t_; } } while (0)
#include "dg_vox_gpu.h"   // Gelände auf der GPU (nutzt M, C, Kacheln, Decals, Licht, Wassermarken von oben)

bool vox_gpu(void) { return dg_gpu_on() && !VG.off; }
void vox_set_gpu_terrain(bool on) { VG.off = !on; }

// Laterne, AO, Umriss, Farbe auf ein Ziel (fb, w×h, Zeilen [y0, y1)); ohne Wirkung, wenn nichts davon an ist
static void post_pass(const vox_view *v, uint32_t *fb, int w, int h, int y0, int y1) {
    PFB = fb; PW = w; PH = h; AW = w / 2;
    C.grade = C.sat != 256 || v->contrast > 0 || v->vignette > 0;
    if (C.outline > 0 || C.lamp > 0 || C.grade || C.ao > 0) {
        if (C.lamp > 0) lamp_setup();
        ztab_setup();
        if (C.ao > 0) ao_prepare(y0, y1);
        grade_setup(clampi(v->contrast, 0, 256), clampi(v->vignette, 0, 256));
        vox_rows rr = {y0, y1};
        dg_par_for(8, post_strip, &rr);   // Zeilenbänder auf alle Kerne
    }
}

static struct { float f; bool init; int S; } HY;   // Hybrid-Regler: Anteil voller Auflösung von oben, letzte Trennzeile
static const g3d_inst *PGQ;   // g3d.draw-Anmeldungen dieses Bildes (einmal geholt, in jedem Durchgang gezeichnet)
static int PGN;
static double vox_band(const vox_view *v, int cy0, int cy1) {
    double t_start = dg_time_ms();
    if (!VP.on) { const char *e = getenv("DG_VOXPROF"); VP.on = e && *e == '1' ? 1 : -1; }
    double vp_t = t_start;
#ifdef DG_EDITOR_VIEW
    editor_cave_flush();
#endif
    // Qualitätsstufe des Geräts: teure Effekte deckeln, ohne dass das Spiel davon wissen muss
    vox_view lowq;
    const int quality = VOX_Q;
    C.quality = quality;
    C.stepk = quality >= 2 ? 1.0f : quality == 1 ? 1.12f : 1.3f;
    if (quality == 0) {
        lowq = *v;
        lowq.grain = 0; lowq.ao = 0; lowq.outline = 0; lowq.cloudshadow = 0;
        v = &lowq;
    }
    int y0 = clampi(v->y0, 0, DG_H), y1 = clampi(v->y0 + v->h, 0, DG_H);
    if (!M.w || y0 >= y1) { n_spr = n_inst = n_lit = 0; return 0; }
    float fov = v->fov > 0.3f && v->fov < 2.8f ? v->fov : 1.3f;
    C.th = tanf(fov * 0.5f);
    C.focal = DG_W * 0.5f / C.th;
    C.ca = cosf(v->ang); C.sa = sinf(v->ang);
    {   // Odometer: aufsummierter Weg entlang der aktuellen Blickrichtung. Die Tiefenscheiben liegen auf einem
        // Raster in diesem Weg (terrain_impl), also fest in der Welt statt im Kameraabstand. Nicht pos·dir: dann
        // verschöbe jede Drehung das Raster um |pos|·Δwinkel (gemessen: Drehen +63–126 % Flimmern).
        // Modulo 3072 = Vielfaches jeder Schrittweite (Zweierpotenzen ≤ 1024) und jedes PROF_SKIP-ten Schritts (2, 3):
        // kein Versatz, keine Float-Drift.
        static struct { float lx, ly, odo; bool ok; } od;
        if (od.ok) od.odo += wrapd(v->x - od.lx, M.w) * C.ca + wrapd(v->y - od.ly, M.h) * C.sa;
        od.odo -= 3072.0f * floorf(od.odo * (1.0f / 3072.0f));
        od.lx = v->x; od.ly = v->y; od.ok = true;
        C.odo = od.odo;
    }
    C.x = v->x - floorf(v->x / M.w) * M.w;
    C.y = v->y - floorf(v->y / M.h) * M.h;
    C.rx = v->x; C.ry = v->y;
    C.nowrap = v->nowrap;
#ifdef DG_EDITOR_VIEW
    C.clip = v->clip;
#endif
    C.z = v->z;
#ifdef DG_EDITOR_VIEW
    const float maxdist = 2040; // Keep depth below the 16-bit Z-buffer limit (65535 / ZQ).
#else
    const float maxdist = 1800;
#endif
    C.dist = v->dist > 8 ? (v->dist < maxdist ? v->dist : maxdist) : 300;
    C.fogstart = v->fogstart < C.dist ? v->fogstart : 0;
    C.fogk = 1.0f / (C.dist - C.fogstart);
#ifdef DG_EDITOR_VIEW
    // Arbeitsansicht klar, aber kein harter Abbruch an der Sichtweite: Dunst nur im letzten Drittel (das Spiel behält seinen Nebel)
    C.fogstart = C.dist * 0.68f;
    C.fogk = 1.0f / (C.dist - C.fogstart);
#endif
    C.fog = v->fog & 0xFFFFFF;
    C.fogc = NULL;
    C.tint = 0xFFFFFF;
    C.sunx = v->sunx; C.suny = v->suny; C.sunz = v->sunz;
    if (C.sunx == 0 && C.suny == 0 && C.sunz == 0) { C.sunx = -0.4f; C.suny = -0.5f; C.sunz = 0.75f; }
    C.ambient = clampi(v->ambient, 0, 256);
    C.rim = clampi(v->rim, 0, 256);
    C.outline = clampi(v->outline, 0, 256);
    C.spec = clampi(v->spec, 0, 256);
    C.ao = clampi(v->ao, 0, 256);
    C.wgrain = clampi((int)((v->grain > 0 ? v->grain : 0) * 256.0f * 1.4f), 0, 200);   // Körnung der Reliefwände
    wt_frame(v->walltex, v->surface);   // Wandtextur, Oberflächen
    C.ink = v->ink & 0xFFFFFF;
    C.lamp = clampi(v->lamp, 0, 512);
    C.lamprange = v->lamprange > 1 ? v->lamprange : 40;
    C.lampcol = v->lampcolor & 0xFFFFFF;
    C.sat = v->saturation > 0 ? clampi(v->saturation, 0, 512) : 256;
    for (int ch = 0; ch < 3; ch++) {
        int sh = 16 - 8 * ch;
        bool neutral = !(v->skylight & 0xFFFFFF) && !(v->bounce & 0xFFFFFF);
        // Kanalwert 0..255 -> 0..256; neutral = weiß von allen Seiten (altes Verhalten)
        C.hs[ch] = neutral ? 256 : (int)(v->skylight >> sh & 255) + ((int)(v->skylight >> sh & 255) >> 7);
        C.hg[ch] = neutral ? 256 : (int)(v->bounce >> sh & 255) + ((int)(v->bounce >> sh & 255) >> 7);
    }
    C.valid = true;

    if (!dt_ready) make_detail();
    // Rollen: echte Drehung (Zwischenpuffer) oder alte Scherung
    float ra = v->roll == v->roll ? v->roll : 0;
    int vw = DG_W, vh = y1 - y0, fh;
    C.roll = 0;
    C.rot = (v->rollmode == 0 && fabsf(ra) > 0.004f) || VH > 1;   // halbe Auflösung: immer über den Zwischenpuffer
    if (C.rot) {
        if (v->rollmode != 0 && VH > 1) ra = 0;   // Scherung (alt) gibt es im Zwischenpuffer nicht: ungerollt
        const float ik = VH > 1 ? 1.0f / (float)VH : 1.0f;
        C.rc = cosf(ra); C.rs = sinf(ra);
        float ac = fabsf(C.rc), as = fabsf(C.rs);
        FW = clampi((int)ceilf((vw * ac + vh * as) * ik) + 3, 1, RMAX);
        fh = clampi((int)ceilf((vw * as + vh * ac) * ik) + 3, 1, RMAX);
        FB = RB;
        C.bcx = FW * 0.5f; C.bcy = fh * 0.5f;
        C.scx = DG_W * 0.5f; C.scy = (y0 + y1) * 0.5f;
        C.y0 = 0; C.y1 = fh;
        C.focal *= ik;
        C.hz = C.bcy + v->pitch * ik;
    } else {
        FB = dg_fb; FW = DG_W; fh = cy1;
        C.y0 = cy0; C.y1 = cy1;   // nur diese Zeilen (Hybrid); Horizont vom ganzen Bild
        C.hz = (y0 + y1) * 0.5f + v->pitch;
        if (v->rollmode == 1) C.roll = tanf(ra < -1.1f ? -1.1f : ra > 1.1f ? 1.1f : ra);
    }
    C.cx = FW * 0.5f;
    for (int i = 0; i < FW; i++) hzc[i] = C.hz + (i + 0.5f - C.cx) * C.roll;
    if (C.rot) {
        rot_ranges(vw, vh, fh);
        if ((cy0 > y0 || cy1 < y1) && C.rc > 0.05f) {
            // Hybrid: nur Pufferzeilen, deren Bildzeile in [cy0, cy1) liegt (waagrechte Trennlinie, beim Rollen schräg im Puffer)
            const float k = (float)VH, a = 1.0f / (k * C.rc);
            for (int i = 0; i < FW; i++) {
                const float bx = i + 0.5f - C.bcx;
                const float b0 = (cy0 - C.scy) * a - C.rs * bx / C.rc + C.bcy - 0.5f;
                const float b1 = (cy1 - C.scy) * a - C.rs * bx / C.rc + C.bcy - 0.5f;
                const int lo = clampi((int)floorf(b0) - 1, 0, fh), hi = clampi((int)ceilf(b1) + 2, 0, fh);
                if (ytop[i] < lo) ytop[i] = (int16_t)lo;
                if (ybot[i] > hi) ybot[i] = (int16_t)hi;
                if (ybot[i] < ytop[i]) ybot[i] = ytop[i];
            }
        }
    }
    else for (int i = 0; i < FW; i++) { ytop[i] = (int16_t)C.y0; ybot[i] = (int16_t)C.y1; }

    // Dynamischer Himmel: Tabellen pro Bild vor dem Gelände (Nebelfarben, Wolkenschatten)
    static sky_shadow_info shi;
    static land_shade ls;
    const land_shade *shadow = NULL;
    if (v->dynsky) {
        if (!U.ok) { U.x = v->x; U.y = v->y; U.ok = true; }
        else { U.x += wrapd(v->x - U.lx, M.w); U.y += wrapd(v->y - U.ly, M.h); }
        U.lx = v->x; U.ly = v->y;
        vg_clouds_on = vg_supported();   // GPU: Wolken je Pixel auf der GPU (dg_vox_gpu.h), die CPU zeichnet nur die Atmosphäre
        sky_gpu_clouds(vg_clouds_on);
        sky_cam sc = {FB, FW, 0, FW, C.y0, C.y1, C.cx, C.focal, C.hz, C.roll != 0 ? hzc : NULL,
                      (float)U.x, (float)U.y, C.z, v->ang, v->cloud_h, v->cloud_texel, true, true};
        sky_begin(&sc);
        if (v->fogsky) C.fogc = sky_fog_cols();
        float lx, ly, lz;
        int amb;
        uint32_t tint;
        sky_light(&lx, &ly, &lz, &amb, &tint);
        if (v->sunsky) { C.sunx = lx; C.suny = ly; C.sunz = lz; }
        if (v->ambsky) C.ambient = amb;
        if (v->landsky) C.tint = tint;
        ls.shadow = false; ls.lk = 256; ls.la = 0;
        if (sky_shadow_setup(v->cloudshadow, v->landsky, &shi)) {
            // sky: tx = (Welt-x − Kamera-x)·k + ox + (zref − z)·sx; hier Kartenkoordinaten (Kamera bei C.x),
            // mittlere Geländehöhe ≈ Kamera − 25
            float dz = shi.zref - (C.z - 25.0f);
            float ox = shi.ox - C.x * shi.k + dz * shi.sx, oy = shi.oy - C.y * shi.k + dz * shi.sy;
            ox -= 128.0f * floorf(ox / 128.0f); oy -= 128.0f * floorf(oy / 128.0f);
            ls.alpha = shi.alpha; ls.sk = shi.sk; ls.sadd = shi.sadd; ls.lk = shi.lk; ls.la = shi.la;
            ls.shadow = v->cloudshadow > 0.001f;
            ls.km = (int32_t)(shi.k * 65536.0f);
            ls.ox = (int32_t)(ox * 65536.0f); ls.oy = (int32_t)(oy * 65536.0f);
        }
        if (C.fogc || ls.shadow || ls.lk < 256 || ls.la) shadow = &ls;  // dynamischer Weg: Nebel pro Spalte, Tönung, Schatten
    } else {
        U.ok = false;
        vg_clouds_on = false;
    }

    { float sl = sqrtf(C.sunx * C.sunx + C.suny * C.suny); C.isl = sl > 1e-6f ? 1.0f / sl : 0; }
    // Zwei Kerne: Spaltenstreifen über einen gemeinsamen Zähler (dg_par_for). Feste Bildhälften ließen
    // den Hauptkern bis zu 26 ms auf das Aufwachen des Helfers warten (Ruckler).
    for (int k = 0; k < VOX_STRIPS; k++)
        strips[k] = (vox_pass){(v->detail > 0.002f ? v->detail : 0.012f) * DQ.k, v->grain > 0 ? (v->grain < 1 ? v->grain : 1) : 0,
                               k * FW / VOX_STRIPS, (k + 1) * FW / VOX_STRIPS, shadow};
    VP_MARK(0);
    props_queue();    // feste Modelle (Bäume, Häuschen) im Sichtkegel
    scatter_queue();  // Blumen und Büsche auf dem Weltraster
    {   // g3d.draw-Anmeldungen: als Modelle in die eigene Liste (zwei Kerne, Schatten, Z-Puffer, Wasser-Spiegelung)
        const g3d_inst *gq = PGQ;
        const int gn = PGN;
        for (int i = 0; i < gn; i++) {
            const g3d_inst *g = &gq[i];
            vox_inst m = {g->mesh, g->a, g->b, g->c, g->yaw, g->pitch, g->roll, g->scale, g->tint, g->tintamt, g->bright,
                          g->shadow, g->sx, g->sy, g->sz, 1, (uint8_t)(255 - clampi(g->alpha, 0, 255))};
            vox_model(&m);
        }
    }
    light_prep();   // Punktlichter dieses Bildes (Gelände in span, Modelle pro Fläche)
    VP_MARK(1);
    // GPU (RG35XX Pro & Co.): dasselbe Gelände als Netz, zurückgelesen in FB/ZB; sonst die CPU-Spalten
    if (!(vg_supported() && vg_terrain(v, shadow))) dg_par_for(VOX_STRIPS, terrain_strip, strips);
    VP_MARK(2);

    // Himmel bzw. Nebel für den Rest jeder Spalte
    const dg_image *sky = v->sky && v->sky->px ? v->sky : NULL;
    float rep = v->skyrep > 0 ? v->skyrep : 1.0f;
    const int skyn = sky && v->skyscale > 0 ? skypano_n(v->skyscale) : 0;
    const int sky_rep = skyn ? skypano_rep(v->skyrep, v->skyfov > 0 ? v->skyfov : v->fov, sky->w, skyn, DG_W) : 0;
    const long sky_s0 = skyn ? skypano_s0(v->ang, C.cx, sky->w, sky_rep, skyn) : 0;
    uint32_t stop = v->skytop & 0xFFFFFF;
    if (v->dynsky) {  // dynamischer Himmel: zwei Hälften auf zwei Kernen (eigene Wolkenpuffer je Kern)
        sky_pass sa = {0, FW / 2, 0}, sb = {FW / 2, FW, 1};
        dg_par_run(sky_job, &sb, &sa);
        vg_clouds_put();   // GPU-Wolken über die Atmosphäre (vor Modellen und Sprites)
        VP_MARK(3);
    }
    for (int i = 0; i < FW && !v->dynsky; i++) {
        int top = ytop[i], bot = ybot[i];
        if (top >= bot) continue;
        uint32_t *d = FB + top * FW + i;
        uint16_t *zp = ZB + top * FW + i;
        if (sky && skyn) {  // quadratische N×N-Texel (skyrep="auto"/skyscale, dg_skypano.h)
            int u = skypano_u(sky_s0 + i, sky->w, sky_rep, skyn);
            int base = (int)(hzc[i] + v->skyoff) - sky->h * skyn;
            for (int y = top; y < bot; y++, d += FW, zp += FW) {
                int r = y - base, sv_ = r < 0 ? 0 : r / skyn;
                *d = sv_ >= sky->h ? C.fog : sky->px[sv_ * sky->w + u] & 0xFFFFFF;
                *zp = 0xFFFF;
            }
        } else if (sky) {
            float a = v->ang + atanf((i + 0.5f - C.cx) / C.focal);
            int u = (int)floorf(a * sky->w * rep / 6.2831853f) % sky->w;
            if (u < 0) u += sky->w;
            const int skyk = (VH > 1 && dg_k >= VH ? dg_k / VH : dg_k) / img_k(sky);  // HD-Modus: eine Bildzeile je logischem Pixel (gleich hoher Himmel)
            if (skyk > 1) {
                int base = (int)(hzc[i] + v->skyoff) - sky->h * skyk;
                for (int y = top; y < bot; y++, d += FW, zp += FW) {
                    int r = y - base, sv_ = r < 0 ? 0 : r / skyk;
                    *d = sv_ >= sky->h ? C.fog : sky->px[sv_ * sky->w + u] & 0xFFFFFF;
                    *zp = 0xFFFF;
                }
                continue;
            }
            int base = (int)(hzc[i] + v->skyoff) - sky->h;
            for (int y = top; y < bot; y++, d += FW, zp += FW) {
                int sv_ = clampi(y - base, 0, sky->h - 1);
                *d = y - base >= sky->h ? C.fog : sky->px[sv_ * sky->w + u] & 0xFFFFFF;
                *zp = 0xFFFF;
            }
        } else {
            float h0 = hzc[i];
            const float grad = 120.0f * dg_k / (VH > 1 ? (float)VH : 1.0f);  // Verlaufshöhe in Bildpixeln (HD-Modus: gleich hoch wie in 320×240)
            for (int y = top; y < bot; y++, d += FW, zp += FW) {
                float t = (h0 - y) / grad;
                int f = t <= 0 ? 256 : t >= 1 ? 0 : (int)((1 - t) * 256);
                *d = fogmix(stop, f, C.fog);
                *zp = 0xFFFF;
            }
        }
    }

    if (v->dynsky) {  // Modelle hier, derweil auf dem zweiten Kern die amortisierte Himmelsarbeit
        draw_models_with(false, true);
        VP_MARK(4);
        sky_end();
        sky_gpu_clouds(false);   // andere Renderer (ray, m7, sky.draw) zeichnen ihre Wolken wieder selbst
    } else {
        draw_models(true);
    }
    if (M.wsd[0]) water_pass(v->wtime);
    VP_MARK(5);
    // Beim Rollen: Sprites noch im Zwischenpuffer, dann Farbe und Tiefe gedreht in den Bildschirm
    // halbe Auflösung: Nachbearbeitung im kleinen Puffer (ein Viertel der Pixel), vor den Sprites
    const bool postbuf = C.rot && VH > 1;
    if (postbuf) post_pass(v, FB, FW, fh, C.y0, C.y1);
    VP_MARK(6);
    if (C.rot) {
        flush_sprites();
        VP_MARK(7);
        vox_rows rr = {cy0, cy1};
        dg_par_for(8, blit_strip, &rr);   // Zwischenpuffer -> Bildschirm, Zeilenbänder auf alle Kerne
        if (!(VH > 1 && C.rs == 0.0f)) memcpy(ZB + cy0 * DG_W, ZS + cy0 * DG_W, sizeof(uint16_t) * (size_t)(cy1 - cy0) * DG_W);
        VP_MARK(8);
    }
    y0 = cy0; y1 = cy1;   // Nachbearbeitung nur in den Zeilen dieses Durchgangs
    FB = dg_fb; FW = DG_W;
    C.y0 = y0; C.y1 = y1;  // Nachbearbeitung läuft im Bildraum
    if (!postbuf) post_pass(v, dg_fb, DG_W, DG_H, y0, y1);
    VP_MARK(6);
    flush_sprites();
    VP_MARK(7);
    VP_MARK(9);
    if (VP.on > 0 && ++VP.n == 60) {
        char b[400];
        int o = snprintf(b, sizeof b, "vox ms/bild:");
        for (int k = 0; k < 10; k++) { o += snprintf(b + o, sizeof b - (size_t)o, " %s %.2f", VP_NAME[k], VP.t[k] / 60.0); VP.t[k] = 0; }
        snprintf(b + o, sizeof b - (size_t)o,  " | teilung %d dyn %.2f | gpu schatten %.2f gelaende %.2f wolken %.2f rest %.2f lesen %.2f flecken %.0f", HY.S, DQ.k, dg_gpu_st.sh_ms, dg_gpu_st.ter_ms, dg_gpu_st.cl_ms, dg_gpu_st.gpu_ms, dg_gpu_st.read_ms, dg_gpu_st.nodes);
        dg_log("%s", b);
        VP.n = 0;
    }

    return dg_time_ms() - t_start;
}

// Ein Bild: ein Durchgang (Standard) oder Hybrid (Profil voxscale = 2, z. B. RG35XX Pro): oben – Himmel, Horizont, Ferne, wo die
// feinen Details sitzen – in voller Auflösung, unten – naher Boden, ein Kartentexel deckt dort ohnehin viele Bildpunkte – in
// halber Auflösung, pixelgenau verdoppelt (Raster fest am Bildschirm: keine krummen Pixel, kein Flimmern). Die Trennlinie folgt
// der gemessenen Zeit: Reicht sie, rutscht sie bis ganz unten (alles voll), wird es knapp, wandert sie nach oben.
double vox_render(const vox_view *v) {
    const double t0 = dg_time_ms();
    PGN = g3d_take(&PGQ);
    const int y0 = clampi(v->y0, 0, DG_H), y1 = clampi(v->y0 + v->h, 0, DG_H);
    double ms;
    if (VHMAX <= 1 || y1 - y0 < 16) {
        VH = 1;
        ms = vox_band(v, y0, y1);
    } else if (!vox_hybrid) {
        VH = VHMAX;   // ganze Welt in halber Auflösung (ein Durchgang)
        ms = vox_band(v, y0, y1);
    } else {
        if (!HY.init) { HY.f = 0.55f; HY.init = true; }
        // Lua-Anmeldungen (Modelle, Sprites, Lichter) für beide Durchgänge sichern: jeder Durchgang verbraucht sie
        static vox_inst si[VOX_MAX_INST];
        static vox_sprite ss[VOX_MAX_SPR];
        static vox_lamp sl[VOX_MAX_LIGHT];
        const int ni = n_inst, ns = n_spr, nl = n_lit;
        memcpy(si, INST, sizeof(vox_inst) * (size_t)ni);
        memcpy(ss, SPR, sizeof(vox_sprite) * (size_t)ns);
        memcpy(sl, LIT, sizeof(vox_lamp) * (size_t)nl);
        int S = y0 + ((int)(HY.f * (float)(y1 - y0)) & ~1);
        if (S > y1 - 8) S = y1;
        HY.S = S;
        ms = 0;
        if (S > y0) { VH = 1; ms += vox_band(v, y0, S); }
        if (S < y1) {
            memcpy(INST, si, sizeof(vox_inst) * (size_t)ni); n_inst = ni;
            memcpy(SPR, ss, sizeof(vox_sprite) * (size_t)ns); n_spr = ns;
            memcpy(LIT, sl, sizeof(vox_lamp) * (size_t)nl); n_lit = nl;
            VH = VHMAX;
            ms += vox_band(v, S, y1);
        }
        // Regler: über dem Ziel schnell nach oben (mehr halb), mit Luft langsam nach unten (mehr voll); ganz oben bleibt voll
        if (ms > vox_target * 1.05) HY.f -= (float)(0.06 * (ms / vox_target - 1.0) + 0.01);
        else if (ms < vox_target * 0.82) HY.f += 0.008f;
        HY.f = HY.f < 0.3f ? 0.3f : HY.f > 1.0f ? 1.0f : HY.f;
    }
    PGN = 0;
    ms = dg_time_ms() - t0;
    if (DQ.on && !vox_hybrid) {   // Regler der dynamischen Qualität: schnell gröber, langsam wieder fein
        DQ.avg = DQ.avg > 0 ? DQ.avg * 0.85 + ms * 0.15 : ms;
        if (DQ.avg > vox_target) DQ.k += (float)(0.05 * (DQ.avg / vox_target - 1.0)) + 0.004f;
        else if (DQ.avg < vox_target * 0.85) DQ.k -= 0.003f;
        DQ.k = DQ.k < 1.0f ? 1.0f : DQ.k > 1.6f ? 1.6f : DQ.k;
    }
#if DG_HD > 1
    auto_quality_note(ms);
#endif
    return ms;
}

void vox_reset(void) {
    free_map();
    spr_mips_free();
    free(PROPS); free(prop_start);
    PROPS = NULL; prop_start = NULL; n_props = 0; n_scat = 0;
    n_inst = n_spr = n_lit = 0;
    C.valid = false;
}

// --- Editor (dg_edit.c, docs/editor/EDITOR-3D.md) ---------------------------------------------------------------
// vox_pick: Strahl durch den Bildpunkt mit der Kamera des letzten vox_render – dieselbe Geometrie wie terrain_impl
// (Spalte -> Querversatz r, Zeile -> Steigung über die Scherung des Neigens, Rollen über den Zwischenpuffer) –
// über die Höhenkarte der Stufe 0 (bilinear wie vox_height), erst in festen Schritten, dann halbiert.
static int pick_test(float x, float y, float z) {
#ifdef DG_EDITOR_VIEW
    // vox_view.clip: außerhalb der Karte liegt nur dunkler Grund auf Höhe 0 (kein Treffer, Kennung 3)
    if (C.clip && (x < 0 || y < 0 || x >= (float)M.w || y >= (float)M.h)) return z <= 0 ? 3 : -1;
#endif
    float fz, cz;
    vox_height(x, y, &fz, &cz);
    if (fz >= z) return 0;
    if (cz <= z) return 1;
    if (M.sdf && vox_wall_dist(x, y, z) < 0) return 2;
    return -1;
}

bool vox_ray(float sx, float sy, float *o, float *d) {
    if (!C.valid || !M.w || !(sx >= 0 && sx < DG_W && sy >= C.y0 && sy < C.y1)) return false;
    float bx = sx, by = sy;
    if (C.rot) {   // Bildschirm -> ungerollter Zwischenpuffer (Umkehrung von rot_blit/vox_project)
        const float ik = VH > 1 ? 1.0f / (float)VH : 1.0f;
        float dx = sx - C.scx, dy = sy - C.scy;
        bx = C.bcx + (C.rc * dx + C.rs * dy) * ik;
        by = C.bcy + (-C.rs * dx + C.rc * dy) * ik;
    }
    const float r = (bx - C.cx) / C.focal;
    o[0] = C.rx; o[1] = C.ry; o[2] = C.z;
    d[0] = C.ca - C.sa * r; d[1] = C.sa + C.ca * r;
    d[2] = (C.hz + (bx - C.cx) * C.roll - by) / C.focal;   // Höhe pro Einheit Tiefe
    return true;
}

bool vox_pick(float sx, float sy, float *mx, float *my, float *mz, int *what) {
    float o[3], d[3];
    if (!vox_ray(sx, sy, o, d)) return false;
    const float dx = d[0], dy = d[1], slope = d[2], ox = o[0], oy = o[1];
    float f = 1.0f;   // terrain_impl beginnt bei z = 1
    int t = pick_test(ox + f * dx, oy + f * dy, C.z + f * slope);
    if (t < 0) {
        float a, b;
        for (;;) {
            float st = f * 0.004f;
            if (st < 0.125f) st = 0.125f;
            b = f + st;
            if (b > C.dist) return false;
            t = pick_test(ox + b * dx, oy + b * dy, C.z + b * slope);
            if (t >= 0) break;
            f = b;
        }
        a = f;
        for (int k = 0; k < 16; k++) {   // a: frei, b: Treffer
            float m = (a + b) * 0.5f;
            int tm = pick_test(ox + m * dx, oy + m * dy, C.z + m * slope);
            if (tm >= 0) { b = m; t = tm; } else a = m;
        }
        f = b;
    }
    if (t == 3) return false;   // Editor (clip): Grund außerhalb der Karte
    float x = ox + f * dx, y = oy + f * dy;
    *mx = x - floorf(x / M.w) * M.w;
    *my = y - floorf(y / M.h) * M.h;
    *mz = C.z + f * slope;
    *what = t;
    return true;
}

// vox_patch: Rechteck der Stufe 0 überschreiben und nur dort nachziehen, was vox_map beim Laden rechnet.
// Die Klippenglättung braucht die ungeglätteten Farben: RAW hält sie, angelegt beim ersten Patch aus der geladenen
// (schon geglätteten) Schicht – außerhalb gepatchter Stellen ist RAW darum eine Näherung (nur Klippen-Texel im Rand
// von 3 Texeln werden ein zweites Mal geglättet; kaum sichtbar). Seal/Soften der Höhlen (Decke) werden nicht
// nachgezogen; Karten mit Wänden (vox_walls: Distanzfeld, Profil) lehnt vox_patch ab – dort neu laden.
static uint32_t *RAW[2];

static void patch_free(void) {
    free(RAW[0]); free(RAW[1]);
    RAW[0] = RAW[1] = NULL;
}

// Rechteck ab (x0, y0), w × h (beliebige Lage, mit Umbruch) -> bis zu vier Stücke ohne Umbruch {xa, ya, xb, yb}, inklusiv
static int split_rect(int x0, int y0, int w, int h, int r[4][4]) {
    if (w > M.w) w = M.w;
    if (h > M.h) h = M.h;
    x0 &= M.w - 1; y0 &= M.h - 1;
    int xs[2][2], ys[2][2], nx = 1, ny = 1, n = 0;
    xs[0][0] = x0; xs[0][1] = x0 + w - 1 < M.w ? x0 + w - 1 : M.w - 1;
    if (x0 + w > M.w) { xs[1][0] = 0; xs[1][1] = x0 + w - 1 - M.w; nx = 2; }
    ys[0][0] = y0; ys[0][1] = y0 + h - 1 < M.h ? y0 + h - 1 : M.h - 1;
    if (y0 + h > M.h) { ys[1][0] = 0; ys[1][1] = y0 + h - 1 - M.h; ny = 2; }
    for (int j = 0; j < ny; j++)
        for (int i = 0; i < nx; i++) { r[n][0] = xs[i][0]; r[n][1] = ys[j][0]; r[n][2] = xs[i][1]; r[n][3] = ys[j][1]; n++; }
    return n;
}

const char *vox_patch(int layer, int x0, int y0, int w, int h, const uint8_t *rgba) {
    vg_dirty |= VG_MAP | VG_MAT | VG_WATER;
    if (!M.w) return "vox.patch: keine Karte (erst vox.map)";
    if (layer == 3) return !rgba || w <= 0 || h <= 0 || w > M.w || h > M.h ? "vox.patch: Rechteck ungültig (1..Kartengröße)"
                                                                           : wt_patch(x0, y0, w, h, rgba);   // Wandtextur: Material
    if (layer != 0 && layer != 1 && layer != 2) return "vox.patch: layer muss 0 (Boden), 1 (Decke) oder 2 (Wasser) sein";
    uint32_t **lay = layer == 1 ? M.ce : M.fl;
    if (!lay[0]) return "vox.patch: die Karte hat keine Decke";
    if (M.sdf || M.prf) {
#ifdef DG_EDITOR_VIEW
        if ((layer == 0 || layer == 1) && EDIT.floor && EDIT.ceil) {
            if (!rgba || w <= 0 || h <= 0 || w > M.w || h > M.h) return "vox.patch: Rechteck ungueltig";
            uint32_t *dst = layer ? EDIT.ceil : EDIT.floor;
            for (int j = 0; j < h; j++) for (int i = 0; i < w; i++) {
                const uint8_t *q = rgba + 4 * ((size_t)j * w + i);
                dst[((y0 + j) & (M.h - 1)) * M.w + ((x0 + i) & (M.w - 1))] =
                    (uint32_t)q[3] << 24 | (uint32_t)q[0] << 16 | (uint32_t)q[1] << 8 | q[2];
            }
            EDIT.dirty = true;
            return NULL;
        }
#endif
        return "vox.patch: Karte mit Wänden (walls) – kein Teil-Neubau, Karte neu laden (vox.map)";
    }
    if (!rgba || w <= 0 || h <= 0 || w > M.w || h > M.h) return "vox.patch: Rechteck ungültig (1..Kartengröße)";
    const int W = M.w, wm = M.w - 1, hm = M.h - 1;
    const bool is_ceil = layer == 1;
    int mx0 = x0 - 3, my0 = y0 - 3, mw = w + 6 < W ? w + 6 : W, mh = h + 6 < M.h ? h + 6 : M.h;
    uint32_t *l0 = lay[0];
    if (layer == 2) {   // Wasser: Oberfläche/Strömung schreiben, Bett und Wasser im Rechteck (+3) neu mischen
        const char *e = water_patch(x0, y0, w, h, rgba);
        if (e) return e;
        water_rect(mx0, my0, mw, mh);
    } else {
        // mit Wasser schreibt der Boden das Bett (M.bed); fl[0] entsteht danach neu aus Bett und Wasser
        uint32_t *dst = layer == 0 && M.bed ? M.bed : lay[0];
        if (!RAW[layer]) {
            RAW[layer] = malloc((size_t)M.w * M.h * 4);
            if (!RAW[layer]) return "vox.patch: kein Speicher";
            memcpy(RAW[layer], dst, (size_t)M.w * M.h * 4);
        }
        uint32_t *raw = RAW[layer];
        // 1. neue Texel (A = Höhe, RGB = Farbe)
        for (int j = 0; j < h; j++) {
            const uint8_t *q = rgba + (size_t)j * w * 4;
            uint32_t *row = raw + ((y0 + j) & hm) * W;
            for (int i = 0; i < w; i++, q += 4) row[(x0 + i) & wm] = (uint32_t)q[3] << 24 | (uint32_t)q[0] << 16 | (uint32_t)q[1] << 8 | q[2];
        }
        // 2. Klippenglättung im Rechteck + 3 Texel Rand (liest RAW bis 4 Texel weiter)
        const float k = M.hscale * 0.5f;
        for (int j = 0; j < mh; j++) {
            int y = (my0 + j) & hm;
            for (int i = 0; i < mw; i++) {
                int x = (mx0 + i) & wm;
                dst[y * W + x] = cliff_px(raw, x, y, is_ceil, k);
            }
        }
        if (dst != lay[0]) water_rect(mx0, my0, mw, mh);   // Wasser
    }
    // 3. Mips und Verdeckungskarten (Footprint ab Texel x hängt von x und x + 1 ab: ein Texel nach links/oben mehr)
    int r[4][4];
    int nr = split_rect(mx0, my0, mw, mh, r);
    for (int l = 1; l < M.levels; l++)
        for (int q = 0; q < nr; q++) build_mip(lay, l, is_ceil, r[q][0], r[q][1], r[q][2], r[q][3]);
    for (int l = 0; l < M.levels; l++) {
        uint8_t *fp = is_ceil ? M.cn[l] : M.fx[l];
        if (!fp) continue;
        const int lw = M.w >> l, lh = M.h >> l;
        for (int q = 0; q < nr; q++)
            for (int y = (r[q][1] >> l) - 1; y <= (r[q][3] >> l); y++)
                for (int x = (r[q][0] >> l) - 1; x <= (r[q][2] >> l); x++) {
                    int xx = x & (lw - 1), yy = y & (lh - 1);
                    fp[yy * lw + xx] = fp_at(lay[l], lw, lh, xx, yy, is_ceil);
                }
    }
    if (!is_ceil && M.wsd[0])   // Wasser: Wasserlinie der Mip-Stufen
        for (int q = 0; q < nr; q++) water_mips(r[q][0], r[q][1], r[q][2], r[q][3]);
    if (!is_ceil) wt_rect(mx0, my0, mw, mh);   // Wandtextur: Wandinfo im Rechteck (nur wenn schon berechnet)
    // 4. Grenzen fürs frühe Ende: nur nachgiebig anpassen (fmax darf zu hoch, cmin zu tief sein – kostet nur Zeit)
    for (int j = 0; j < h; j++)
        for (int i = 0; i < w; i++) {
            float v = (float)(l0[((y0 + j) & hm) * W + ((x0 + i) & wm)] >> 24);
            if (!is_ceil && v > M.fmax) M.fmax = v;
            if (is_ceil && v < M.cmin) M.cmin = v;
        }
    // 5. Props im Rechteck (+1 Texel für die bilineare Höhe) auf die neue Höhe setzen
    for (int i = 0; i < n_props; i++) {
        vox_prop *p = &PROPS[i];
        int px = (int)floorf(p->x), py = (int)floorf(p->y);
        if (((px - x0 + 1) & wm) >= w + 2 || ((py - y0 + 1) & hm) >= h + 2) continue;
        const vox_prop_kind *K = &PKIND[p->kind];
        float fz, cz;
        vox_height(p->x, p->y, &fz, &cz);
        if (K->stretch) p->sz = cz < 1e8f ? cz - fz : 8.0f;
        p->z = (K->ceil ? cz : fz) + K->dz * p->scale;
    }
    return NULL;
}

#ifdef DG_EDITOR_VIEW
static void editor_cave_flush(void) {
    if (!EDIT.dirty) return;
    EDIT.dirty = false;
    EDIT.rebuilding = true;
    const size_t bytes = (size_t)M.w * M.h * sizeof(uint32_t);
    memcpy(M.fl[0], EDIT.floor, bytes); memcpy(M.ce[0], EDIT.ceil, bytes);
    if (vox_walls(EDIT.gap, EDIT.depth) && EDIT.profile)
        vox_profile(EDIT.round, EDIT.shape, EDIT.cap, EDIT.roundmap);
    wt_rect(0, 0, M.w, M.h);
    EDIT.rebuilding = false;
}
#endif

// --- Wasser -----------------------------------------------------------------------------------------------------------
// Wasser ist eine eigene Schicht (Oberfläche je Texel + Fließrichtung, dg_vox.h). Beim Laden bzw. Ändern wird sie mit dem
// Bett gemischt: fl[0] bekommt die Oberfläche max(Bett, Wasser) und als Farbe das Bett, nach Tiefe zur Flach- und
// Tiefenfarbe hin gefärbt (Absorption). Damit läuft das Wasser ohne Mehrkosten durch die ganze Gelände-Abtastung (Mips,
// Verdeckungskarten, Verläufe, Nebel, Tageslicht). Dazu je Stufe die vorzeichenbehaftete Tiefe (wsd): Zwischen zwei
// Abtastpunkten einer Spalte liegt die Wasserlinie, wo sie 0 wird – dort markiert das Gelände die Wasserpixel (WZ).
// Nach den Modellen läuft ein Durchgang nur über diese Pixel (water_pass):
//   * Spiegelung in der Bildspalte (Bildraum, wie SSR, aber ohne Strahlmarsch): Ein Pixel in Zeile y, Tiefe f, Höhe u
//     erscheint im Wasser (Höhe w, Kamera H = z - w darüber) in Zeile y + 2(u - w)·focal/f, also e = y - Horizont
//     verschoben auf K = 2H·focal/f - e. Ein Wasserpixel im Abstand D unter dem Horizont zeigt den nächsten Pixel
//     darüber mit K > D. Von oben nach unten wächst D, darum genügt ein Stapel mit fallendem K (jede Zeile wird einmal
//     gelegt und höchstens einmal entfernt): O(Zeilen) je Spalte. Kein Treffer: Himmel in der gespiegelten Zeile.
//   * Wellen: drei schräge Sinuswellen + Rauschen in Weltkoordinaten, bei Flüssen mit der Strömung verschoben; sie
//     verschieben die Spiegelzeile (perspektivisch: proportional zu D), wackeln seitlich und schattieren leicht.
//   * Fresnel nach dem Blickwinkel (streifend = Spiegel, steil = Grund), Sonnenglitzern auf Wellenkämmen in Richtung
//     der Sonne, Schaum am Ufer (geringe Tiefe), an Gefällen (Wasserfälle, Stromschnellen) und leicht bei Strömung.
// Alles pro Pixel ohne Weichzeichnen (Pixel-Look); Nebel, Umriss, AO und Farbabstimmung laufen danach wie immer.
static vox_water_look WL = {0x1f56a6, 0x46d6cf, 0xf4fcff, 3.2f, 236, 256, 256, 256};
static uint16_t WA_SH[256], WA_DP[256];   // Anteil Flachwasser- bzw. Tiefenfarbe je Tiefe (Byte), 0..256
#define WATER_FOAMD 1.1f                  // so flach (Welteinheiten) ist Ufer-Schaum
#define WATER_TOL 2                       // ab diesem Höhenunterschied (Bytes) neuer Spiegel-Bezug in einer Spalte
#define WATER_FAR_D 9.0f                  // so wenige Zeilen unter dem Horizont: ferne Wasserpixel, vereinfacht

static void water_free(void) {
    free(M.bed); free(M.wlv); free(M.wfw); free(M.winf);
    M.bed = NULL; M.wlv = NULL; M.wfw = NULL; M.winf = NULL;
    for (int l = 0; l < VOX_MIPS; l++) { free(M.wsd[l]); M.wsd[l] = NULL; free(M.wnb[l]); M.wnb[l] = NULL; }
}

static void water_tables(void) {
    const float clar = WL.clarity > 0.05f ? WL.clarity : 0.05f;
    for (int d = 0; d < 256; d++) {
        const float dw = (float)d * M.hscale;
        float sh = 0.28f + dw * 0.22f;
        if (sh > 0.6f) sh = 0.6f;
        WA_SH[d] = (uint16_t)(d ? sh * 256.0f : 0);
        WA_DP[d] = (uint16_t)(d ? (1.0f - expf(-dw / clar)) * 256.0f : 0);
    }
}

static bool water_alloc(void) {
    if (M.bed) return true;
    const size_t n = (size_t)M.w * M.h;
    M.bed = malloc(n * 4); M.wlv = calloc(n, 1); M.wfw = calloc(n * 2, 1); M.winf = calloc(n, 4);
    bool ok = M.bed && M.wlv && M.wfw && M.winf;
    for (int l = 0; l < M.levels && ok; l++) {
        const int bw = ((M.w >> l) + 7) >> 3, bh = ((M.h >> l) + 7) >> 3;
        M.wnbw[l] = bw;
        ok = (M.wsd[l] = malloc((size_t)(M.w >> l) * (M.h >> l))) != NULL && (M.wnb[l] = calloc((size_t)bw * bh, 1)) != NULL;
    }
    if (!ok) { water_free(); return false; }
    memcpy(M.bed, M.fl[0], n * 4);
    return true;
}

static inline bool water_wet(int k) { return M.wlv[k] > (M.bed[k] >> 24); }

// Rechteck ab (x0, y0), w × h (mit Umbruch): fl[0] = Mischung aus Bett und Wasser, Wasserlinie (wsd[0]) und Schaum/Strömung
// (winf). Beides hängt von den 8 Nachbarn ab – wer etwas ändert, gibt das Rechteck mit einem Texel Rand an.
static void water_rect(int x0, int y0, int w, int h) {
    vg_dirty |= VG_MAP | VG_WATER;
    if (!M.bed) return;   // (winf: Schaum/2 | Schaum-in-der-Nähe << 7 | Fluss x << 8 | Fluss y << 16 | Oberfläche (nass) << 24)
    water_tables();
    const int W = M.w, wm = M.w - 1, hm = M.h - 1;
    const float hs = M.hscale;
    if (w > W) w = W;
    if (h > M.h) h = M.h;
    for (int j = 0; j < h; j++) {
        const int y = (y0 + j) & hm, yu = (y - 1) & hm, yd = (y + 1) & hm;
        for (int i = 0; i < w; i++) {
            const int x = (x0 + i) & wm, xl = (x - 1) & wm, xr = (x + 1) & wm;
            const int k = y * W + x;
            const uint32_t b = M.bed[k];
            const int hb = (int)(b >> 24), lv = M.wlv[k];
            const int n4[4] = {yu * W + x, yd * W + x, y * W + xl, y * W + xr};
            const int n8[4] = {yu * W + xl, yu * W + xr, yd * W + xl, yd * W + xr};
            int sd, d = 0, foam = 0;
            if (lv > hb) {
                d = lv - hb;
                M.fl[0][k] = (uint32_t)lv << 24 | fogmix(fogmix(b & 0xFFFFFF, WA_SH[d], WL.shallow), WA_DP[d], WL.deep);
                sd = d > 127 ? 127 : d;
                const float dw = (float)d * hs;
                if (dw < WATER_FOAMD) foam = (int)(255.0f * (1.0f - dw / WATER_FOAMD));
                int steep = 0;
                bool shore = false;
                for (int q = 0; q < 4; q++) {
                    if (!water_wet(n4[q])) { shore = true; continue; }
                    const int dl = abs((int)M.wlv[n4[q]] - lv);
                    if (dl > steep) steep = dl;
                }
                if (shore && foam < 150) foam = 150;
                const int fall = (int)(((float)steep * hs - 0.55f) * 320.0f);   // Wasserfall, Stromschnelle
                if (fall > foam) foam = fall;
                const int fa = (abs(M.wfw[2 * k]) + abs(M.wfw[2 * k + 1])) >> 2;   // Strömung: ein wenig Gischt
                if (fa > foam) foam = fa;
                if (foam > 255) foam = 255;
            } else {
                M.fl[0][k] = b;
                int nb = 0;
                for (int q = 0; q < 4; q++) {
                    if (water_wet(n4[q])) { foam = 255; if (M.wlv[n4[q]] > nb) nb = M.wlv[n4[q]]; }
                    if (water_wet(n8[q]) && M.wlv[n8[q]] > nb) nb = M.wlv[n8[q]];
                }
                sd = nb ? nb - hb : WATER_FAR;
                if (sd > 0) sd = 0;
                if (sd < WATER_FAR + 1 && nb) sd = WATER_FAR + 1;   // WATER_FAR bleibt „weit weg“ (kleinster Wert)
            }
            M.wsd[0][k] = (int8_t)sd;
            M.winf[k] = (uint32_t)(foam >> 1) | (uint32_t)(uint8_t)M.wfw[2 * k] << 8 | (uint32_t)(uint8_t)M.wfw[2 * k + 1] << 16 |
                        (uint32_t)(d ? lv : 0) << 24;
        }
    }
    // Bit 7: Schaum irgendwo im 2×2-Feld ab diesem Texel (bilineare Abtastung) – spart dem Durchgang drei Lesezugriffe
    for (int j = -1; j < h; j++) {
        const int y = (y0 + j) & hm, yd = (y + 1) & hm;
        for (int i = -1; i < w; i++) {
            const int x = (x0 + i) & wm, xr = (x + 1) & wm, k = y * W + x;
            const uint32_t any = (M.winf[k] | M.winf[y * W + xr] | M.winf[yd * W + x] | M.winf[yd * W + xr]) & 127;
            M.winf[k] = (M.winf[k] & ~0x80u) | (any ? 0x80u : 0);
        }
    }
}

// Blockkarte der Stufe l für die Blöcke über [x0, x1] × [y0, y1] (Texel der Stufe): 1, wenn im Block oder einen Texel
// daneben (bilineare Abtastung liest x + 1, y + 1) die Wasserlinie nicht überall WATER_FAR ist
static void water_blocks(int l, int x0, int y0, int x1, int y1) {
    const int w = M.w >> l, h = M.h >> l, bw = M.wnbw[l];
    const int8_t *s = M.wsd[l];
    for (int by = (y0 - 1) >> 3; by <= (y1 + 1) >> 3; by++)
        for (int bx = (x0 - 1) >> 3; bx <= (x1 + 1) >> 3; bx++) {
            const int qy = by & (((h + 7) >> 3) - 1), qx = bx & (bw - 1);
            uint8_t f = 0;
            for (int y = qy * 8; y <= qy * 8 + 8 && !f; y++)
                for (int x = qx * 8; x <= qx * 8 + 8; x++)
                    if (s[(y & (h - 1)) * w + (x & (w - 1))] != WATER_FAR) { f = 1; break; }
            M.wnb[l][qy * bw + qx] = f;
        }
}

// Wasserlinie der Mip-Stufen über dem Rechteck (Stufe 0, ohne Umbruch, inklusiv): Mittel der vier (vorzeichenbehaftet)
static void water_mips(int x0, int y0, int x1, int y1) {
    water_blocks(0, x0, y0, x1, y1);
    for (int l = 1; l < M.levels; l++) {
        const int pw = M.w >> (l - 1), w = M.w >> l, h = M.h >> l;
        const int8_t *s = M.wsd[l - 1];
        int8_t *d = M.wsd[l];
        for (int y = y0 >> l; y <= (y1 >> l) && y < h; y++)
            for (int x = x0 >> l; x <= (x1 >> l) && x < w; x++) {
                const int v = s[(2 * y) * pw + 2 * x] + s[(2 * y) * pw + 2 * x + 1] + s[(2 * y + 1) * pw + 2 * x] + s[(2 * y + 1) * pw + 2 * x + 1];
                d[y * w + x] = (int8_t)(v >= 0 ? (v + 2) >> 2 : -((-v + 2) >> 2));
            }
        water_blocks(l, x0 >> l, y0 >> l, x1 >> l, y1 >> l);
    }
}

bool vox_water(const dg_image *map, int level) {
    vg_dirty |= VG_MAP | VG_WATER;
    if (!M.w) return false;
    const size_t n = (size_t)M.w * M.h;
    if ((!map || !map->px) && level <= 0) {   // Wasser entfernen: Bett zurück
        if (!M.bed) return true;
        memcpy(M.fl[0], M.bed, n * 4);
        water_free();
        return finish_map();
    }
    if (!water_alloc()) return false;
    if (level > 255) level = 255;
    for (int y = 0; y < M.h; y++)
        for (int x = 0; x < M.w; x++) {
            const int k = y * M.w + x;
            int lv = level, fx = 0, fy = 0;
            if (map && map->px) {
                const uint32_t p = map->px[(y * map->h / M.h) * map->w + x * map->w / M.w];
                lv = (int)(p >> 16 & 255); fx = (int)(p >> 8 & 255) - 128; fy = (int)(p & 255) - 128;
                if (fx < -127) fx = -127;
                if (fy < -127) fy = -127;
            }
            M.wlv[k] = (uint8_t)lv;
            M.wfw[2 * k] = (int8_t)fx; M.wfw[2 * k + 1] = (int8_t)fy;
        }
    water_rect(0, 0, M.w, M.h);
    if (!finish_map()) return false;   // Mips, Verdeckungskarten und Grenzen der neuen Oberfläche
    water_mips(0, 0, M.w - 1, M.h - 1);
    return true;
}

void vox_water_get_look(vox_water_look *o) { *o = WL; }

void vox_water_set_look(const vox_water_look *l) {
    WL = *l;
    WL.clarity = WL.clarity > 0.05f ? WL.clarity : 0.05f;
    WL.reflect = clampi(WL.reflect, 0, 256); WL.ripple = clampi(WL.ripple, 0, 512);
    WL.glint = clampi(WL.glint, 0, 512); WL.foamamt = clampi(WL.foamamt, 0, 512);
    if (M.bed) { water_rect(0, 0, M.w, M.h); finish_map(); water_mips(0, 0, M.w - 1, M.h - 1); }
}

bool vox_water_at(float x, float y, float *z, float *depth, float *flowx, float *flowy) {
    if (!M.bed) return false;
    const int k = (ifloor(y) & (M.h - 1)) * M.w + (ifloor(x) & (M.w - 1));
    const int lv = M.wlv[k], hb = (int)(M.bed[k] >> 24);
    if (lv <= hb) return false;
    *z = (float)lv * M.hscale; *depth = (float)(lv - hb) * M.hscale;
    *flowx = (float)M.wfw[2 * k] * (1.0f / 127.0f); *flowy = (float)M.wfw[2 * k + 1] * (1.0f / 127.0f);
    return true;
}

int vox_water_byte(int x, int y) { return M.wlv ? M.wlv[(y & (M.h - 1)) * M.w + (x & (M.w - 1))] : 0; }

static const char *water_patch(int x0, int y0, int w, int h, const uint8_t *rgba) {
    const bool fresh = !M.bed;
    if (!water_alloc()) return "vox.patch: kein Speicher (Wasser)";
    if (fresh) { water_rect(0, 0, M.w, M.h); water_mips(0, 0, M.w - 1, M.h - 1); }
    const int wm = M.w - 1, hm = M.h - 1;
    for (int j = 0; j < h; j++) {
        const uint8_t *q = rgba + (size_t)j * w * 4;
        for (int i = 0; i < w; i++, q += 4) {
            const int k = ((y0 + j) & hm) * M.w + ((x0 + i) & wm);
            M.wlv[k] = q[0];
            M.wfw[2 * k] = (int8_t)clampi((int)q[1] - 128, -127, 127);
            M.wfw[2 * k + 1] = (int8_t)clampi((int)q[2] - 128, -127, 127);
        }
    }
    return NULL;
}

// --- Wasser: Durchgang über die Wasserpixel ---
static int16_t WFR[RMAX];              // Fresnel je Zeilenabstand zum Horizont (0..256)
static uint8_t WGC[RMAX], WGR[RMAX];   // Sonnenglitzern je Spalte bzw. je Zeilenabstand (0..255)
static uint32_t WTOP[RMAX];            // Himmel über dem Bild je Spalte (oberste Zeile, waagrecht gemittelt: keine Streifen)
static int8_t WSIN[256], WNZ[64 * 64], WTX[64 * 64];
static int16_t WCUR[64 * 64];          // Wellen dieses Bildes: zwei gegeneinander treibende Lagen von WTX (±254)
static bool wtab_ready;
static struct {
    int32_t u1, v1, u2, v2;       // Verschiebung der beiden Wellenlagen (Zellen · 256)
    int adv, pulse;               // Strömungsweg (1/256 Texel je Strömungseinheit), Schaum-Puls
    float rk;                     // Spiegelzeilen-Versatz je (Wellenwert · Zeilenabstand)
    bool glint;
    bool fast;                    // Gerät (Qualität 0): Spiegelung an der Wasserlinie statt Spalten-Stapel
    bool hq;                      // voller Look (Qualität >= 1); Gerät (0): ohne Glitzern und Neigungslicht, Wellen nächster Punkt
    float x0, y0;                 // Kamera · 256 (Weltort = x0 + Z-Puffer · kx)
    uint32_t sun, foam;           // Farben nach Tageslicht
} WP;

static void water_init_tables(void) {
    for (int k = 0; k < 256; k++) WSIN[k] = (int8_t)lrintf(127.0f * sinf((float)k * (6.2831853f / 256.0f)));
    static float acc[64 * 64];
    // Wertrauschen 64×64, nahtlos (Schaum-Muster): 8er-, 16er- und 64er-Gitter (geglättet)
    memset(acc, 0, sizeof acc);
    const int cells[3] = {8, 16, 64};
    const float wgt[3] = {0.5f, 0.32f, 0.18f};
    for (int o = 0; o < 3; o++) {
        const int g = cells[o], cs = 64 / g;
        for (int y = 0; y < 64; y++)
            for (int x = 0; x < 64; x++) {
                const int gx = x / cs, gy = y / cs;
                float tx = (float)(x % cs) / cs, ty = (float)(y % cs) / cs;
                tx = tx * tx * (3 - 2 * tx); ty = ty * ty * (3 - 2 * ty);
#define WH_(a, b) ((float)(hash32((uint32_t)((((b) % g) * g + ((a) % g)) * 7 + o * 7919 + 0x5eed)) & 1023) * (2.0f / 1023.0f) - 1.0f)
                const float a = WH_(gx, gy), b = WH_(gx + 1, gy), c = WH_(gx, gy + 1), d = WH_(gx + 1, gy + 1);
#undef WH_
                acc[y * 64 + x] += wgt[o] * ((a + (b - a) * tx) * (1 - ty) + (c + (d - c) * tx) * ty);
            }
    }
    for (int i = 0; i < 64 * 64; i++) WNZ[i] = (int8_t)clampi((int)lrintf(acc[i] * 190.0f), -127, 127);
    // Wellenfeld 64×64, nahtlos: 14 schräge Sinuswellen (ganzzahlige Wellenvektoren, 3..9 Perioden je Kachel, Richtung
    // und Phase aus dem Hash) – unregelmäßig wie echte Wellen, ohne Gitter
    memset(acc, 0, sizeof acc);
    float mx = 1e-6f;
    for (int k = 0; k < 14; k++) {
        const uint32_t h = hash32(0xA11CEu + (uint32_t)k * 2654435761u);
        const float ang = (float)(h & 1023) * (6.2831853f / 1024.0f), len = 3.0f + (float)(h >> 10 & 63) * (6.0f / 63.0f);
        const int kx = (int)lrintf(cosf(ang) * len), ky = (int)lrintf(sinf(ang) * len);
        if (!kx && !ky) continue;
        const float ph = (float)(h >> 16 & 1023) * (6.2831853f / 1024.0f), amp = 1.0f / sqrtf((float)(kx * kx + ky * ky));
        for (int y = 0; y < 64; y++)
            for (int x = 0; x < 64; x++) acc[y * 64 + x] += amp * sinf((float)(kx * x + ky * y) * (6.2831853f / 64.0f) + ph);
    }
    for (int i = 0; i < 64 * 64; i++) if (fabsf(acc[i]) > mx) mx = fabsf(acc[i]);
    for (int i = 0; i < 64 * 64; i++) WTX[i] = (int8_t)lrintf(acc[i] / mx * 127.0f);
    wtab_ready = true;
}

// Wellenfeld bilinear an (u, v) in Zellen · 256 (mit Umbruch)
static inline int wtx_bil(int32_t u, int32_t v) {
    const int iu = (u >> 8) & 63, iv = (v >> 8) & 63, iu1 = (iu + 1) & 63, iv1 = (iv + 1) & 63, fu = u & 255, fv = v & 255;
    const int a = WTX[iv << 6 | iu], b = WTX[iv << 6 | iu1], c = WTX[iv1 << 6 | iu], d = WTX[iv1 << 6 | iu1];
    return ((a * (256 - fu) + b * fu) * (256 - fv) + (c * (256 - fu) + d * fu) * fv) >> 16;
}
static inline int wcur_bil(int32_t u, int32_t v) {   // wie wtx_bil auf WCUR
    const int iu = (u >> 8) & 63, iv = (v >> 8) & 63, iu1 = (iu + 1) & 63, iv1 = (iv + 1) & 63, fu = u & 255, fv = v & 255;
    const int a = WCUR[iv << 6 | iu], b = WCUR[iv << 6 | iu1], c = WCUR[iv1 << 6 | iu], d = WCUR[iv1 << 6 | iu1];
    return ((a * (256 - fu) + b * fu) * (256 - fv) + (c * (256 - fu) + d * fu) * fv) >> 16;
}

// Zustand einer Spalte im Wasser-Durchgang. Vier Nachbarspalten laufen Zeile für Zeile gemeinsam: Bild-, Tiefen- und
// Markierungspuffer werden so zeilenweise gelesen (eine Cache-Zeile für alle vier) statt in Spaltenschritten.
// Stapel der Quellen: K = A / z, ohne Division verglichen (K1 <= K2 ⟺ A1·z2 <= A2·z1, K > T ⟺ A > T·z).
// Der Stapel nimmt an, dass hinter jedem Pixel massives Gelände liegt (beim Höhenfeld stimmt das). Schwebendes (das
// Schiff, Gegner, eine Brücke) würde sonst einen Vorhang bis zum Ufer spiegeln. Beim Boden wird eine Spalte nach unten
// nie tiefer (vorn nach hinten gezeichnet); wird sie es doch, lag darüber ein Modell vor dem Boden. Ein Stück, das mit
// einem Sprung nach vorn beginnt und mit einem Schritt nach hinten endet, kommt darum nicht auf den Stapel, sondern als
// Aufsteller bei seiner mittleren Tiefe in eine kleine Liste – gespiegelt wird es dort, wo der Strahl diese Tiefe hat.
#define WG 4
#define WAVE_MAX 230.0f                // größter Betrag des Wellenwerts (WCUR)
#define WSEG 48                        // so lang darf ein schwebendes Stück höchstens sein (Zeilen), sonst Gelände
#define WFLT 6                         // schwebende Stücke je Spalte
typedef struct {
    float h0, dxi, dyi, H2;
    float kx, ky, ihf;                 // Weltort je Z-Puffer-Stufe (1/256 Texel), 1 / (Kamerahöhe über dem Spiegel · focal)
    int i, refb, n, rebuilds, hprev, yprev, ys, yb;
    uint32_t fogcol, topc;
    float *sa, *sz;
    int16_t *sy;
    float tmin;                        // kleinste Schwelle eines Wasserpixels der Spalte: Quellen mit K <= tmin nie ein Treffer
    int nsrc;                          // alle Gelände-Quellen der Spalte (für den Neuaufbau des Stapels)
    int16_t *srow;
    uint16_t *szq;
    uint16_t zprev;                    // Tiefe der Zeile darüber (Sprungerkennung)
    int segn;                          // offenes Stück: gepufferte Zeilen (−1 = keins)
    int16_t br[WSEG];
    uint16_t bz[WSEG];
    int nf;                            // schwebende Stücke: Zeilen und 1 / mittlere Tiefe
    int16_t fr0[WFLT], fr1[WFLT];
    float fiz[WFLT];
} water_col;
static float WSA[2][WG][RMAX], WSZ[2][WG][RMAX];
static int16_t WSY[2][WG][RMAX], WSR[2][WG][RMAX];
static uint16_t WSQ[2][WG][RMAX];

static inline void water_push(water_col *s, int q, uint16_t zq) {
    const float z = (float)(zq ? zq : 1), A = s->H2 - ((float)q + 0.5f - s->h0) * z;
    int n = s->n;
    while (n && s->sa[n - 1] * z <= A * s->sz[n - 1]) n--;
    s->sa[n] = A; s->sz[n] = z; s->sy[n] = (int16_t)q;
    s->n = n + 1;
}
static inline void water_add(water_col *s, int q, uint16_t zq) {   // Gelände-Quelle: merken und auf den Stapel
    s->srow[s->nsrc] = (int16_t)q; s->szq[s->nsrc] = zq; s->nsrc++;
    const float z = (float)(zq ? zq : 1);
    if (s->H2 - ((float)q + 0.5f - s->h0) * z > s->tmin * z) water_push(s, q, zq);   // sonst nie ein Treffer
}
static void water_seg_end(water_col *s, bool floating) {
    if (floating && s->nf < WFLT) {
        float sum = 0;
        for (int k = 0; k < s->segn; k++) sum += (float)s->bz[k];
        s->fr0[s->nf] = s->br[0]; s->fr1[s->nf] = s->br[s->segn - 1];
        s->fiz[s->nf] = (float)s->segn / sum;
        s->nf++;
    } else {
        for (int k = 0; k < s->segn; k++) water_add(s, s->br[k], s->bz[k]);
    }
    s->segn = -1;
}
// Zeile ohne Wasser (Gelände, Modell oder Himmel = 0xFFFF): Sprünge erkennen, Quelle anlegen
static inline void water_src(water_col *s, int yy, uint16_t z) {
    const int zp = s->zprev;
    s->zprev = z;
    if (s->segn >= 0) {
        if ((int)z > zp + 8 + (zp >> 5)) water_seg_end(s, true);       // nach unten wieder tiefer: es schwebt
        else if (s->segn >= WSEG) water_seg_end(s, false);              // zu lang: doch Gelände
        else { s->br[s->segn] = (int16_t)yy; s->bz[s->segn] = z; s->segn++; return; }
    } else if (z != 0xFFFF && (int)z < zp - 16 - (zp >> 3)) {           // Sprung nach vorn: vielleicht schwebend
        s->br[0] = (int16_t)yy; s->bz[0] = z; s->segn = 1;
        return;
    }
    if (z != 0xFFFF) water_add(s, yy, z);
}

static inline bool water_is(int p) { return WZ[p] && WZ[p] == ZB[p]; }

// Ein Wasserpixel (Zeile yy, Tiefe z) der Spalte s: Spiegelung, Wellen, Fresnel, Glitzern, Schaum
static inline void water_px(water_col *s, int yy, int p, uint16_t z, const bool fast, int ytop) {
    const int fw = FW, yt = C.y0, W = M.w, wm = M.w - 1, hm = M.h - 1, i = s->i;
    const float rk = WP.rk;
    const float f = (float)z * (1.0f / ZQ), D = (float)yy + 0.5f - s->h0;   // D: Zeilen unter dem Horizont
    const int32_t X = (int32_t)(WP.x0 + (float)z * s->kx), Y = (int32_t)(WP.y0 + (float)z * s->ky);
    // Texel links oben im bilinearen Feld: Strömung, Oberfläche und „Schaum in der Nähe“. Fern (wenige Zeilen unter dem
    // Horizont) sieht man weder Schaum noch Strömung: kein Kartenzugriff, Wellen nur vom nächsten Punkt.
    const int32_t gx = X - 128, gy = Y - 128;
    const int r0 = ((gy >> 8) & hm) * W, c0 = (gx >> 8) & wm;
    const bool nearp = D >= WATER_FAR_D;
    const uint32_t inf = nearp ? M.winf[r0 + c0] : 0;
    const int fxv = (int8_t)(inf >> 8), fyv = (int8_t)(inf >> 16);
    // Wellenhöhe (WCUR: zwei gegeneinander treibende Lagen, 0,6 Texel je Zelle), bei Flüssen mit der Strömung -> ±222
    const int32_t Xa = (X - fxv * WP.adv) * 5 / 3, Ya = (Y - fyv * WP.adv) * 5 / 3;
    // (Gerät: ohne Tabelle WCUR, zwei nächste Punkte aus WTX)
    int wv = WP.fast ? WTX[(((Ya + WP.v1) >> 8) & 63) << 6 | (((Xa + WP.u1) >> 8) & 63)] +
                       (WTX[(((WP.v2 - Xa * 2) >> 8) & 63) << 6 | (((Ya * 2 + WP.u2) >> 8) & 63)] * 3 >> 2)
           : nearp ? wcur_bil(Xa, Ya) : WCUR[((Ya >> 8) & 63) << 6 | ((Xa >> 8) & 63)];
    const int wraw = wv;
    // Fern deckt eine Bildzeile mehr Wasser ab als eine Welle lang ist (f / D = f² / (H · focal) Welteinheiten): die
    // Wellen mitteln sich dort weg – ausblenden statt als Gittermuster flimmern zu lassen (das Glitzern bleibt)
    {
        const float fp = f * f * s->ihf;
        if (fp > 0.35f) wv = fp >= 1.1f ? 0 : (int)((float)wv * (1.1f - fp) * (1.0f / 0.75f));
    }
    // Neigung zur Kamera: Unterschied zur Zeile darüber (weiter weg) – Wellenrücken hell, Täler dunkel (Gerät: aus)
    const int dh = s->yprev == yy - 1 && WP.hq ? wv - s->hprev : 0;
    s->hprev = wv; s->yprev = yy;
    uint32_t c = FB[p] & 0xFFFFFF;
    const int fogp = ZFOG[z >> 6];
    if (D > 0.5f) {
        // Spiegel-Bezug nachführen (Fluss mit Gefälle, Stufen): Stapel mit der neuen Höhe neu aufbauen
        const int lvb = (int)(inf >> 24);
        if (!fast && lvb && abs(lvb - s->refb) >= WATER_TOL && s->rebuilds < 3) {
            s->rebuilds++;
            s->refb = lvb; s->H2 = 2.0f * (C.z - (float)lvb * M.hscale) * C.focal * ZQ;
            s->ihf = 1.0f / fmaxf((C.z - (float)lvb * M.hscale) * C.focal, 1e-3f);
            s->n = 0;
            for (int q = 0; q < s->nsrc; q++) {
                const float zq = (float)(s->szq[q] ? s->szq[q] : 1);
                if (s->H2 - ((float)s->srow[q] + 0.5f - s->h0) * zq > s->tmin * zq) water_push(s, s->srow[q], s->szq[q]);
            }
        }
        const float a = (float)wv * D * rk;       // Wellen: Spiegelzeile versetzen (perspektivisch)
        const float T = D + a;
        int src;
        if (fast) {
            // Gerät: gespiegelt an der Wasserlinie dieses Wasserstücks (ytop, oberste Zeile) – genau für alles, was dort
            // senkrecht am Ufer steht; Fernes wirkt etwas höher gespiegelt. Kein Stapel, nur die Wasserzeilen selbst.
            src = ifloor(2.0f * (float)ytop - (float)yy - a);
            const int mir = ifloor(2.0f * s->h0 - ((float)yy + 0.5f) - a);
            if (src < mir) src = mir;
        } else {
            const float lo = D - WAVE_MAX * D * rk;   // so klein kann die Schwelle hier höchstens werden
            int n = s->n;
            while (n && s->sa[n - 1] <= lo * s->sz[n - 1]) n--;   // nie mehr ein Treffer (D wächst nach unten)
            s->n = n;
            int j = n - 1;
            while (j >= 0 && s->sa[j] <= T * s->sz[j]) j--;
            // Treffer nur bis zur Spiegelzeile (darüber trifft alles; dort zeigt sie den Himmel)
            const int mir = ifloor(2.0f * s->h0 - ((float)yy + 0.5f) - a);
            src = j >= 0 && s->sy[j] >= mir ? s->sy[j] : mir;
            for (int q = 0; q < s->nf; q++) {   // Schwebendes davor? (Aufsteller: Strahl erreicht dessen Tiefe in Zeile r)
                const int r = ifloor(s->h0 + s->H2 * s->fiz[q] - T - 0.5f);
                if (r >= s->fr0[q] && r <= s->fr1[q] && r > src && r < yy) src = r;
            }
        }
        uint32_t refl;
        if (src < yt) refl = s->topc;
        else {
            if (src >= yy) src = yy - 1;
            int xs = i;
            if (!fast && dh) {   // seitliches Wackeln (nah, höchstens ±2; nicht auf Wasser der Nachbarspalte)
                xs = i + ((dh * (D < 64.0f ? (int)D : 64)) >> 11);
                if (xs < 0 || xs >= fw || water_is(src * fw + xs)) xs = i;
            }
            // Ein Spiegelstrahl läuft vom Wasser immer von der Kamera weg: was näher ist als dieser Wasserpunkt (das
            // Schiff, Partikel davor), kann er nicht treffen – sonst hing das Schiff als langer Streifen im ganzen See
            const uint16_t zs = ZB[src * fw + xs];
            refl = zs < z - (z >> 4) ? s->topc : FB[src * fw + xs] & 0xFFFFFF;
        }
        refl = fogmix(refl, 40, WL.shallow);           // ein Hauch Wasserfarbe im Spiegelbild
        const int di = (int)D;
        if (fogp) refl = fogmix(refl, fogp, s->fogcol);
        c = fogmix(c, WFR[di < RMAX ? di : RMAX - 1], refl);
        // Wellen schattieren: nah kräftiger (fern verschwinden sie im Raster), von oben gesehen ruhiger (dort zeigt
        // das Wasser vor allem seinen Grund), im Nebel blasser
        const int dk = D < 48.0f ? (int)D : 48, fr = WFR[di < RMAX ? di : RMAX - 1];
        const int ks = 256 + ((((((wv >> 3) + (dh >> 1)) * dk >> 6) * WL.ripple >> 8) * (256 - fogp) >> 8) * (fr + 64) >> 8);
        if (ks != 256) c = scale_rgb(c, ks < 170 ? 170 : ks);
        if (WP.glint && WP.hq) {   // Sonnenglitzern: einzelne Funken auf den Wellenkämmen in Richtung Sonne (Gerät: aus)
            int dg = (int)T;
            dg = dg < 0 ? 0 : dg >= RMAX ? RMAX - 1 : dg;
            const int g = WGC[i] * WGR[dg];
            if (g > 256) {
                const int32_t Xs = X * 5 + WP.u1 * 3, Ys = Y * 5 - WP.v2 * 2;   // feines Funkeln, schneller als die Wellen
                const int spark = wraw + (dh >> 1) + WNZ[((Ys >> 8) & 63) << 6 | ((Xs >> 8) & 63)] * 2 - 300 + (g >> 9);
                if (spark > 0) {
                    int amt = ((g >> 8) * spark >> 4) * WL.glint >> 8;
                    amt = amt * (256 - fogp) >> 8;
                    if (amt > 256) amt = 256;
                    const int rr = (int)(c >> 16 & 255) + ((int)(WP.sun >> 16 & 255) * amt >> 8);
                    const int gg = (int)(c >> 8 & 255) + ((int)(WP.sun >> 8 & 255) * amt >> 8);
                    const int bb = (int)(c & 255) + ((int)(WP.sun & 255) * amt >> 8);
                    c = (uint32_t)(rr > 255 ? 255 : rr) << 16 | (uint32_t)(gg > 255 ? 255 : gg) << 8 | (uint32_t)(bb > 255 ? 255 : bb);
                }
            }
        }
    }
    // Schaum: Feld bilinear (Ufer, Gefälle, Strömung), Muster aus Rauschen, mit der Strömung treibend
    if (inf & 0x80u) {
        const int ftx = gx & 255, fty = gy & 255;
        const int r1 = (((gy >> 8) + 1) & hm) * W, c1 = ((gx >> 8) + 1) & wm;
        const int f00 = (int)(inf & 127) * 2, f10 = (int)(M.winf[r0 + c1] & 127) * 2;
        const int f01 = (int)(M.winf[r1 + c0] & 127) * 2, f11 = (int)(M.winf[r1 + c1] & 127) * 2;
        const int ff = ((f00 * (256 - ftx) + f10 * ftx) * (256 - fty) + (f01 * (256 - ftx) + f11 * ftx) * fty) >> 16;
        const int pat = WNZ[((Ya * 6 >> 11) & 63) << 6 | ((Xa * 6 >> 11) & 63)];
        const int pulse = WSIN[(WP.pulse + ((X + Y) >> 6)) & 255] >> 2;
        // Saum an der Wasserlinie (Feld nahe 255) fast durchgehend, weiter draußen nur Flocken
        const int q = ff + (pat >> 1) + pulse + (wv >> 4) - 222;
        if (q > 0) {
            int amt = q >= 12 ? 256 : q * 21;
            amt = (amt * WL.foamamt >> 8) * (256 - fogp) >> 8;
            if (amt > 256) amt = 256;
            c = fogmix(c, amt, WP.foam);
        }
    }
    FB[p] = c;
}

typedef struct { int i0, i1, slot; } water_part;

// Spalten [i0, i1) in Gruppen zu WG. Liest von Nachbarspalten nur Pixel, die kein Wasser sind (die ändert dieser
// Durchgang nicht) -> auf zwei Kernen bytegleich.
static void water_cols(void *arg) {
    const water_part *pp = arg;
    const int fw = FW, yt = C.y0, W = M.w, wm = M.w - 1, hm = M.h - 1;
    const float ifoc = 1.0f / C.focal;
    if (WP.fast) {   // Gerät (Qualität 0): Spiegelung an der Wasserlinie je Wasserstück, nur über die Wasserzeilen
        for (int i = pp->i0; i < pp->i1; i++) {
            const int ya = wy0[i], yb = wy1[i];
            if (ya > yb) continue;
            water_col sc, *s = &sc;
            s->i = i;
            s->h0 = hzc[i];
            const float r = (i + 0.5f - C.cx) * ifoc;
            s->dxi = C.ca - C.sa * r; s->dyi = C.sa + C.ca * r;
            s->kx = s->dxi * (256.0f / ZQ); s->ky = s->dyi * (256.0f / ZQ);
            s->fogcol = fog_at((float)i);
            s->topc = WTOP[i];
            s->hprev = 0; s->yprev = -9; s->refb = 0; s->rebuilds = 0;
            float H = -1;
            int ytop = ya;
            bool prev = false;
            for (int yy = ya; yy <= yb; yy++) {
                const int p = yy * fw + i;
                const uint16_t z = ZB[p];
                if (!(WZ[p] && WZ[p] == z)) { prev = false; continue; }
                if (!prev) ytop = yy;   // neues Wasserstück: seine Wasserlinie
                prev = true;
                if (H < 0) {   // Kamerahöhe über dem Spiegel (für das Ausblenden ferner Wellen) aus dem ersten Wasserpixel
                    const float f = (float)z * (1.0f / ZQ);
                    H = (yy + 0.5f - s->h0) * f * ifoc;
                    s->ihf = 1.0f / fmaxf(H * C.focal, 1e-3f);
                }
                water_px(s, yy, p, z, true, ytop);
            }
        }
        return;
    }
    for (int g0 = pp->i0; g0 < pp->i1; g0 += WG) {
        water_col S[WG];
        int ns = 0, ylo = 1 << 30, yhi = -1;
        for (int i = g0; i < g0 + WG && i < pp->i1; i++) {
            const int ya = wy0[i], yb = wy1[i];
            if (ya > yb) continue;
            int y = ya;   // erster Wasserpixel der Spalte: Bezugshöhe des Spiegels
            while (y <= yb && !water_is(y * fw + i)) y++;
            if (y > yb) continue;
            water_col *s = &S[ns];
            s->i = i;
            s->h0 = hzc[i];
            const float r = (i + 0.5f - C.cx) * ifoc;
            s->dxi = C.ca - C.sa * r; s->dyi = C.sa + C.ca * r;
            s->fogcol = fog_at((float)i);
            // Bezug aus der Oberfläche des Texels (genau; die Tiefe im Z-Puffer ist zwischen den Abtastpunkten nur linear)
            const float f = (float)ZB[y * fw + i] * (1.0f / ZQ);
            s->refb = (int)(M.winf[(ifloor(C.y + f * s->dyi) & hm) * W + (ifloor(C.x + f * s->dxi) & wm)] >> 24);
            if (!s->refb) s->refb = (int)lrintf((C.z + (s->h0 - (y + 0.5f)) * f * ifoc) / M.hscale);
            s->H2 = 2.0f * (C.z - (float)s->refb * M.hscale) * C.focal * ZQ;
            s->ihf = 1.0f / fmaxf((C.z - (float)s->refb * M.hscale) * C.focal, 1e-3f);
            s->kx = s->dxi * (256.0f / ZQ); s->ky = s->dyi * (256.0f / ZQ);
            // Quellen ab der höchsten Zeile, die ein Wasserpixel dieser Spalte spiegeln kann (+ Wellenversatz)
            const float dmax = yb + 0.5f - s->h0;
            int ys = ifloor(2.0f * s->h0 - (yb + 0.5f) - WAVE_MAX * dmax * WP.rk) - 2;
            const float d0 = y + 0.5f - s->h0;   // oberster Wasserpixel: kleinste Schwelle der Spalte
            s->tmin = d0 > 0.5f ? d0 - WAVE_MAX * d0 * WP.rk - 1.0f : -1e30f;
            s->ys = ys < yt ? yt : ys > y ? y : ys;
            s->yb = yb;
            s->n = s->rebuilds = s->hprev = s->nsrc = s->nf = 0; s->yprev = -9; s->segn = -1; s->zprev = 0xFFFF;
            // Himmel über dem Bild (Spiegelzeile oberhalb): oberste Zeile, falls Himmel, sonst Nebel
            s->topc = WTOP[i];
            s->sa = WSA[pp->slot][ns]; s->sz = WSZ[pp->slot][ns]; s->sy = WSY[pp->slot][ns];
            s->srow = WSR[pp->slot][ns]; s->szq = WSQ[pp->slot][ns];
            if (s->ys < ylo) ylo = s->ys;
            if (yb > yhi) yhi = yb;
            ns++;
        }
        for (int yy = ylo; yy <= yhi; yy++)
            for (int k = 0; k < ns; k++) {
                water_col *s = &S[k];
                if (yy < s->ys || yy > s->yb) continue;
                const int p = yy * fw + s->i;
                const uint16_t z = ZB[p];
                if (WZ[p] && WZ[p] == z) {
                    if (s->segn >= 0) water_seg_end(s, (int)z > (int)s->zprev + 8 + (s->zprev >> 5));   // schwebt darüber?
                    s->zprev = z;
                    water_px(s, yy, p, z, false, 0);
                } else {
                    water_src(s, yy, z);   // Quelle (Himmel nicht: ohne Treffer gilt die Spiegelzeile)
                }
            }
    }
}

static void water_pass(float t) {
    if (!wtab_ready) water_init_tables();
    ztab_setup();
    const float focal = C.focal;
    for (int d = 0; d < RMAX; d++) {   // Fresnel (für den Look kräftiger als echt): streifend Spiegel, steil Grund
        const float cs = (float)d / sqrtf((float)d * d + focal * focal), m = 1.0f - cs;
        const float fr = 0.12f + 0.88f * m * m;
        WFR[d] = (int16_t)(fr * (float)WL.reflect);
    }
    // Sonnenglitzern: nur Richtung Sonne (Spalte) und bei passendem Spiegelwinkel (Zeile), Wellen streuen senkrecht weit
    const float sl = sqrtf(C.sunx * C.sunx + C.suny * C.suny), sn = sqrtf(sl * sl + C.sunz * C.sunz);
    WP.glint = WL.glint > 0 && sn > 1e-6f && C.sunz / sn > 0.03f && sl > 1e-5f && C.quality >= 1;   // Gerät: ohne
    if (WP.glint) {
        const float saz = atan2f(C.suny, C.sunx), sel = atan2f(C.sunz, sl), cam = atan2f(C.sa, C.ca);
        for (int i = 0; i < FW; i++) {
            const float da = remainderf(cam + atanf((i + 0.5f - C.cx) / focal) - saz, 6.2831853f) * (1.0f / 0.16f);
            WGC[i] = (uint8_t)(255.0f * expf(-da * da));
        }
        for (int d = 0; d < RMAX; d++) {
            const float de = (atanf((float)d / focal) - sel) * (1.0f / 0.35f);
            WGR[d] = (uint8_t)(255.0f * expf(-de * de));
        }
    }
    {   // Spiegelzeile über dem Bildrand: Himmel der obersten Zeile, über ±12 Spalten gemittelt (Wolkenkanten gäben sonst
        // senkrechte Streifen, weil alle nahen Wasserpixel einer Spalte dieselbe Farbe zeigten)
        const int y0 = C.y0;
        static uint32_t ps[4][RMAX + 1];
        ps[0][0] = ps[1][0] = ps[2][0] = ps[3][0] = 0;
        for (int i = 0; i < FW; i++) {
            const uint32_t c = FB[y0 * FW + i];
            const bool sky = ZB[y0 * FW + i] == 0xFFFF;
            ps[0][i + 1] = ps[0][i] + (sky ? c >> 16 & 255 : 0); ps[1][i + 1] = ps[1][i] + (sky ? c >> 8 & 255 : 0);
            ps[2][i + 1] = ps[2][i] + (sky ? c & 255 : 0); ps[3][i + 1] = ps[3][i] + sky;
        }
        for (int i = 0; i < FW; i++) {
            const int a = i - 12 < 0 ? 0 : i - 12, b = i + 13 > FW ? FW : i + 13, n = (int)(ps[3][b] - ps[3][a]);
            WTOP[i] = ZB[y0 * FW + i] != 0xFFFF ? FB[y0 * FW + i] & 0xFFFFFF   // Hohes (Tafelberg) spiegelt weiter
                    : n ? (ps[0][b] - ps[0][a]) / n << 16 | (ps[1][b] - ps[1][a]) / n << 8 | (ps[2][b] - ps[2][a]) / n : fog_at((float)i);
        }
    }
    WP.hq = C.quality >= 1;
    WP.fast = C.quality == 0;
    WP.x0 = C.x * 256.0f; WP.y0 = C.y * 256.0f;
    WP.sun = mul_rgb(0xfff4dc, C.tint);
    WP.foam = mul_rgb(WL.foam, C.tint);
    t = t - 1024.0f * floorf(t * (1.0f / 1024.0f));   // Phasen ohne Überlauf
    WP.u1 = (int32_t)(t * 180.0f); WP.v1 = (int32_t)(t * 70.0f);     // Lage 1 treibt schräg
    WP.u2 = (int32_t)(t * -150.0f); WP.v2 = (int32_t)(t * 110.0f);   // Lage 2 (um 90° gedreht) kreuzt sie
    for (int v = 0; v < 64 && C.quality >= 1; v++)   // Lage 2: halbe Wellenlänge, um 90° gedreht (Kachel zweimal)
        for (int u = 0; u < 64; u++)
            WCUR[v << 6 | u] = (int16_t)(wtx_bil(u * 256 + WP.u1, v * 256 + WP.v1) + (wtx_bil(v * 512 + WP.u2, WP.v2 - u * 512) * 3 >> 2));
    WP.adv = (int32_t)(t * 4.0f);       // Strömung 127 = 2 Texel/s
    WP.pulse = (int32_t)(t * 40.0f);
    WP.rk = (float)WL.ripple * (1.0f / 256.0f) * 0.00022f;
    water_part a = {0, (FW / 2) & ~(WG - 1), 0}, b = {(FW / 2) & ~(WG - 1), FW, 1};
    if (par_run) par_run(water_cols, &b, &a);
    else { water_cols(&a); water_cols(&b); }
    int ya = 1 << 30, yb = -1;   // Markierungen fürs nächste Bild löschen: zeilenweise (in Spalten wäre jede eine Cache-Zeile)
    for (int i = 0; i < FW; i++) {
        if (wy0[i] < ya) ya = wy0[i];
        if (wy1[i] > yb) yb = wy1[i];
    }
    if (ya <= yb) memset(WZ + (size_t)ya * FW, 0, sizeof(uint16_t) * (size_t)FW * (size_t)(yb - ya + 1));
}
