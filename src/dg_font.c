// dgcore – weiche Schrift (Paket E3): Glyphen-Atlas laden, Text setzen, über gfx_blit_sub zeichnen.
// Format und Erzeugung: engine/tools/i18n/smoothfont.py, Überblick: docs/engine/SCHRIFT-HD.md.
//
// Metrik: Vorschübe in 1/64 logischen Pixeln (Stufe 1, für alle Größen gleich). Bei Bildpixel-Faktor f (= Stufe ×
// dg_k) steht Glyphe i bei x + round(stift_i · f / 64). Die Versal-Oberkante liegt bei y, die Versalhöhe ist
// cap · f (7 wie die 5×7-Schrift), daher passen Zeilenhöhen und Boxen von dg_ui.lua unverändert.
// Größen: der Atlas hat einige f (1× : 1, 2; HD: 2, 4). Passt keine genau, wird die nächstgrößere bilinear
// verkleinert; über der größten zeichnet das Distanzfeld vergrößert (Kanten bleiben scharf).
#include "dg_font.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define FONT_SIZES 4
#define FONT_MAXGLYPHS 20000
#define FONT_MAXTEXT 4096

typedef struct { int16_t x, y, w, h, ox, oy; } frect;
typedef struct { uint32_t cp; int32_t adv, ink; frect r[FONT_SIZES]; } fglyph;

static struct {
    bool on;
    char base[600];
    dg_image atlas;
    int k, pad, dist, cap, nsizes, sizes[FONT_SIZES];
    fglyph *g;
    int n;
} F;

void dg_font_clear(void) {
    if (F.atlas.px) gfx_free_image(&F.atlas);
    free(F.g);
    memset(&F, 0, sizeof F);
}

bool dg_font_on(void) { return F.on; }
const dg_image *dg_font_atlas(void) { return F.on ? &F.atlas : NULL; }

static char *read_text(const char *path) {
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    if (fseek(f, 0, SEEK_END) != 0) { fclose(f); return NULL; }
    long n = ftell(f);
    if (n <= 0 || n > 8 * 1024 * 1024) { fclose(f); return NULL; }
    rewind(f);
    char *buf = malloc((size_t)n + 1);
    if (buf && fread(buf, 1, (size_t)n, f) != (size_t)n) { free(buf); buf = NULL; }
    fclose(f);
    if (buf) buf[n] = 0;
    return buf;
}

static int cmp_glyph(const void *a, const void *b) {
    uint32_t x = ((const fglyph *)a)->cp, y = ((const fglyph *)b)->cp;
    return x < y ? -1 : x > y;
}

// <base><sfx>.txt + .png laden; bei Erfolg F füllen
static bool load_one(const char *base, const char *sfx) {
    char path[700];
    snprintf(path, sizeof path, "%s%s.txt", base, sfx);
    char *txt = read_text(path);
    if (!txt) return false;
    if (strncmp(txt, "dgfont 1", 8) != 0) { dg_log("font: %s: kein dgfont-1-Format", path); free(txt); return false; }
    int lines = 1;
    for (const char *c = txt; *c; c++) lines += *c == '\n';
    if (lines > FONT_MAXGLYPHS + 16) lines = FONT_MAXGLYPHS + 16;
    fglyph *g = calloc((size_t)lines, sizeof *g);
    if (!g) { free(txt); return false; }
    int n = 0, k = 1, pad = 0, dist = 12, cap = 7, nsizes = 0, sizes[FONT_SIZES] = {0};
    bool bad = false;
    for (char *line = txt; line && *line && !bad;) {
        char *next = strchr(line, '\n');
        if (next) *next++ = 0;
        if (line[0] >= '0' && line[0] <= '9') {
            if (n >= lines || nsizes == 0) { bad = true; break; }
            char *p = line, *e;
            long v[3 + 6 * FONT_SIZES];
            int want = 3 + 6 * nsizes;
            for (int i = 0; i < want; i++) {
                v[i] = strtol(p, &e, 10);
                if (e == p) { bad = true; break; }
                p = e;
            }
            if (bad) break;
            fglyph *G = &g[n++];
            G->cp = (uint32_t)v[0];
            G->adv = (int32_t)v[1];
            G->ink = (int32_t)v[2];
            for (int s = 0; s < nsizes; s++) {
                const long *r = v + 3 + 6 * s;
                if (r[2] < 0 || r[3] < 0 || r[2] > 4096 || r[3] > 4096 || r[4] < -4096 || r[4] > 4096 || r[5] < -4096 || r[5] > 4096) { bad = true; break; }
                G->r[s] = (frect){(int16_t)r[0], (int16_t)r[1], (int16_t)r[2], (int16_t)r[3], (int16_t)r[4], (int16_t)r[5]};
            }
        } else if (!strncmp(line, "k ", 2)) k = atoi(line + 2);
        else if (!strncmp(line, "pad ", 4)) pad = atoi(line + 4);
        else if (!strncmp(line, "dist ", 5)) dist = atoi(line + 5);
        else if (!strncmp(line, "cap ", 4)) cap = atoi(line + 4);
        else if (!strncmp(line, "sizes ", 6)) {
            char *p = line + 6, *e;
            nsizes = 0;
            for (long s; nsizes < FONT_SIZES && (s = strtol(p, &e, 10), e != p); p = e)
                if (s >= 1 && s <= 64 && (nsizes == 0 || s > sizes[nsizes - 1])) sizes[nsizes++] = (int)s;
        }
        line = next;
    }
    free(txt);
    if (bad || n == 0 || nsizes == 0 || dist < 1 || cap < 1) {
        dg_log("font: %s ungültig", path);
        free(g);
        return false;
    }
    snprintf(path, sizeof path, "%s%s.png", base, sfx);
    dg_image img = {0};
    if (!gfx_load_png(path, &img)) { dg_log("font: %s fehlt", path); free(g); return false; }
    for (int i = 0; i < n; i++)  // Rechtecke müssen im Atlas liegen
        for (int s = 0; s < nsizes; s++) {
            frect *r = &g[i].r[s];
            if (r->w > 0 && (r->x < 0 || r->y < 0 || r->x + r->w > img.w || r->y + r->h > img.h)) r->w = r->h = 0;
        }
    qsort(g, (size_t)n, sizeof *g, cmp_glyph);
    dg_font_clear();
    F.atlas = img;
    F.g = g;
    F.n = n;
    F.k = k;
    F.pad = pad;
    F.dist = dist;
    F.cap = cap;
    F.nsizes = nsizes;
    memcpy(F.sizes, sizes, sizeof sizes);
    F.on = true;
    return true;
}

bool dg_font_load(const char *base) {
    if (!base || !*base) { dg_font_clear(); return false; }
    if (F.on && strcmp(F.base, base) == 0) return true;
    bool ok = false;
#if DG_HD > 1
    ok = load_one(base, "@2x");
#endif
    if (!ok) ok = load_one(base, "");
    if (!ok) { dg_font_clear(); return false; }
    snprintf(F.base, sizeof F.base, "%s", base);
    return true;
}

static const fglyph *find(uint32_t cp) {
    int lo = 0, hi = F.n - 1;
    while (lo <= hi) {
        int mid = (lo + hi) / 2;
        if (F.g[mid].cp == cp) return &F.g[mid];
        if (F.g[mid].cp < cp) lo = mid + 1; else hi = mid - 1;
    }
    return NULL;
}

// UTF-8 → Codepunkt, Byte für Byte wie next_cp in dg_gfx.c (dg_ui.lua zählt Glyphen genauso)
static uint32_t next_cp(const unsigned char **ps) {
    const unsigned char *p = *ps;
    uint32_t c = *p++;
    int n = c < 0x80 ? 0 : (c >= 0xC2 && c <= 0xDF) ? 1 : (c >= 0xE0 && c <= 0xEF) ? 2 : (c >= 0xF0 && c <= 0xF4) ? 3 : -1;
    if (n < 0) { *ps = p; return 0xFFFD; }
    uint32_t cp = n == 0 ? c : n == 1 ? (c & 0x1F) : n == 2 ? (c & 0x0F) : (c & 0x07);
    for (int i = 0; i < n; i++) {
        if ((*p & 0xC0) != 0x80) { *ps = p; return 0xFFFD; }
        cp = cp << 6 | (*p++ & 0x3F);
    }
    *ps = p;
    return cp;
}

// Fehlt ein Zeichen im Atlas: Großbuchstabe bzw. ASCII-Ersatz wie fold_cp in dg_gfx.c
static uint32_t fold(uint32_t cp) {
    if (cp >= 'a' && cp <= 'z') return cp - 32;
    if (cp >= 0xE0 && cp <= 0xFE && cp != 0xF7) return cp - 32;
    switch (cp) {
    case 0x00FF: return 0x0178;
    case 0x011F: return 0x011E;
    case 0x0131: return 'I';
    case 0x0153: return 0x0152;
    case 0x015F: return 0x015E;
    case 0x00A0: case 0x202F: case 0x2009: case 0x3000: return ' ';
    case 0x00B7: return '.';
    case 0x2013: case 0x2014: case 0x2212: case 0x2015: return '-';
    case 0x2018: case 0x2019: case 0x201A: return '\'';
    case 0x201C: case 0x201D: case 0x201E: return '"';
    case 0x2039: return '<';
    case 0x203A: return '>';
    default: return cp;
    }
}

static const fglyph *glyph_of(uint32_t cp) {
    const fglyph *g = find(cp);
    if (!g) {
        uint32_t f = fold(cp);
        if (f != cp) g = find(f);
    }
    return g;
}

#define ADV_MISSING (6 * 64)  // unbekanntes Zeichen: leere Zelle wie in der Pixelschrift
#define INK_MISSING (5 * 64)

typedef struct { const fglyph *g; int32_t pen; } gpos;
static gpos GL[FONT_MAXTEXT];

// Glyphen und Stiftpositionen; Rückgabe: Anzahl, *w64 = Tintenbreite in 1/64 logischen Pixeln
static int layout(const char *s, int32_t *w64) {
    int n = 0;
    int32_t pen = 0, w = 0;
    for (const unsigned char *p = (const unsigned char *)s; *p && n < FONT_MAXTEXT;) {
        const fglyph *g = glyph_of(next_cp(&p));
        GL[n].g = g;
        GL[n].pen = pen;
        w = pen + (g ? g->ink : INK_MISSING);
        pen += g ? g->adv : ADV_MISSING;
        n++;
    }
    if (w64) *w64 = w < 0 ? 0 : w;
    return n;
}

int dg_font_width(const char *s, int scale) {
    if (!s || !*s) return 0;
    if (scale < 1) scale = 1;
    int32_t w64;
    layout(s, &w64);
    return (int)(((int64_t)w64 * scale + 63) / 64);
}

// Größe im Atlas für Bildpixel-Faktor f: genau, sonst die nächstgrößere (verkleinern), sonst die größte (vergrößern)
static int pick_size(int f) {
    for (int i = 0; i < F.nsizes; i++)
        if (F.sizes[i] >= f) return i;
    return F.nsizes - 1;
}

static uint32_t mix255(uint32_t a, uint32_t b, int t) {  // wie lerp255 in dg_gfx.c
    if (t <= 0) return a & 0xFFFFFF;
    if (t >= 255) return b & 0xFFFFFF;
    int ar = (a >> 16) & 255, ag = (a >> 8) & 255, ab = a & 255;
    int br = (b >> 16) & 255, bg = (b >> 8) & 255, bb = b & 255;
    return (uint32_t)(((ar + (br - ar) * t / 255) << 16) | ((ag + (bg - ag) * t / 255) << 8) | (ab + (bb - ab) * t / 255));
}

static uint32_t hue(int h) {  // wie hue255 in dg_gfx.c
    h &= 255;
    int seg = h / 43, up = (h - seg * 43) * 255 / 43, dn = 255 - up, r = 0, g = 0, b = 0;
    switch (seg) {
    case 0: r = 255; g = up; break;
    case 1: r = dn; g = 255; break;
    case 2: g = 255; b = up; break;
    case 3: g = dn; b = 255; break;
    case 4: r = up; b = 255; break;
    default: r = 255; b = dn; break;
    }
    return (uint32_t)((r << 16) | (g << 8) | b);
}

static int wave_of(int i, int phase, int amp) {  // wie in dg_gfx.c
    static const int pat[8] = {0, 1, 1, 0, 0, -1, -1, 0};
    if (amp <= 0) return 0;
    if (phase < 0) phase = 0;
    return pat[(i + phase) & 7] * amp;
}

static inline int clampv(int v, int lo, int hi) { return v < lo ? lo : v > hi ? hi : v; }

void dg_font_text_fx(const char *s, int x, int y, const dg_text_fx *fx) {
    if (!F.on || !s || !*s || !fx) return;
    int alpha = clampv(fx->alpha, 0, 255);
    if (alpha == 0) return;
    int f = clampv(fx->scale, 1, 32);
    int wave = clampv(fx->wave, 0, 4 * DG_HD);
    int shx = fx->shadow_on ? clampv(fx->shx, -32, 32) : 0;
    int shy = fx->shadow_on ? clampv(fx->shy, -32, 32) : 0;
    int32_t w64;
    int n = layout(s, &w64);
    int n_draw = fx->reveal < 0 || fx->reveal > n ? n : fx->reveal;
    if (n_draw <= 0) return;
    int si = pick_size(f);
    float r = (float)f / (float)F.sizes[si];  // Bildpixel je Atlaspixel
    float grow = (float)clampv(fx->grow, 0, 8);
    float grow_max = (float)(F.pad - 1) * r;   // mehr als der Rand im Atlas hergibt, wäre abgeschnitten
    if (grow > grow_max) grow = grow_max;
    int ink_w = (int)(((int64_t)w64 * f + 32) >> 6);
    int ink_h = F.cap * f;

    for (int pass = 0; pass < 3; pass++) {
        int is_shadow = pass == 0, is_outline = pass == 1;
        if (is_shadow && !fx->shadow_on) continue;
        if (is_outline && grow <= 0.0f) continue;
        float use_grow = pass < 2 ? grow : 0.0f;
        int ox = is_shadow ? shx : 0, oy = is_shadow ? shy : 0;
        int soft = alpha < 255 && pass < 2;
        if (soft) {  // Fläche aller Glyphen dieses Durchgangs
            int bx0 = 1 << 30, by0 = 1 << 30, bx1 = -(1 << 30), by1 = -(1 << 30);
            for (int i = 0; i < n_draw; i++) {
                const fglyph *g = GL[i].g;
                if (!g || g->r[si].w <= 0) continue;
                const frect *rc = &g->r[si];
                int px = x + (int)(((int64_t)GL[i].pen * f + 32) >> 6) + ox;
                int py = y + wave_of(i, fx->phase, wave) + oy;
                int gx0 = px + (int)floorf(rc->ox * r) - 1, gy0 = py + (int)floorf(rc->oy * r) - 1;
                int gx1 = px + (int)ceilf((rc->ox + rc->w) * r) + 1, gy1 = py + (int)ceilf((rc->oy + rc->h) * r) + 1;
                if (gx0 < bx0) bx0 = gx0;
                if (gy0 < by0) by0 = gy0;
                if (gx1 > bx1) bx1 = gx1;
                if (gy1 > by1) by1 = gy1;
            }
            if (bx0 >= bx1) continue;
            gfx_cover_begin(bx0, by0, bx1, by1);
        }
        for (int i = 0; i < n_draw; i++) {
            const fglyph *g = GL[i].g;
            if (!g || g->r[si].w <= 0) continue;
            const frect *rc = &g->r[si];
            int px = x + (int)(((int64_t)GL[i].pen * f + 32) >> 6) + ox;
            int py = y + wave_of(i, fx->phase, wave) + oy;
            dg_sub_opt o;
            memset(&o, 0, sizeof o);
            o.alpha = alpha;
            o.dist = (float)F.dist;
            o.grow = use_grow;
            o.chan = (use_grow > 0.0f || r > 1.0f) ? DG_SUB_DIST : DG_SUB_COVER;
            o.cover = soft;
            if (pass < 2) {
                o.rgb = is_shadow ? fx->shadow : fx->outline;
            } else if (fx->rainbow) {
                o.rgb = hue(i * 40 + (int)((unsigned)fx->phase * 16u));
            } else if (fx->grad == 3) {
                o.rgb = mix255(fx->ink, fx->ink2, n <= 1 ? 0 : i * 255 / (n - 1));
            } else if (fx->grad == 1 || fx->grad == 2) {
                o.rgb = fx->ink;
                o.rgb2 = fx->ink2;
                o.grad = fx->grad;
                o.g0 = fx->grad == 1 ? x : py;
                o.glen = fx->grad == 1 ? ink_w : ink_h;
            } else {
                o.rgb = fx->ink;
            }
            gfx_blit_sub(&F.atlas, rc->x, rc->y, rc->w, rc->h, (float)px + (float)rc->ox * r, (float)py + (float)rc->oy * r,
                         (float)rc->w * r, (float)rc->h * r, &o);
        }
        if (soft) gfx_cover_flush(is_shadow ? fx->shadow : fx->outline, alpha);
    }
}

void dg_font_text_plain(const char *s, int x, int y, uint32_t rgb, int scale, int k) {
    if (scale < 1) scale = 1;
    if (scale > 16) scale = 16;
    if (k < 1) k = 1;
    dg_text_fx fx;
    memset(&fx, 0, sizeof fx);
    int off = (scale <= 1 ? 1 : scale / 2 + 1) * k;  // Schlagschatten wie gfx_text_k
    fx.scale = scale * k;
    fx.shadow_on = 1;
    fx.shx = fx.shy = off;
    fx.shadow = 0x1A1C2C;
    fx.ink = fx.ink2 = rgb;
    fx.alpha = 255;
    fx.reveal = -1;
    dg_font_text_fx(s, x, y, &fx);
}

void dg_font_text_outline(const char *s, int x, int y, uint32_t rgb, uint32_t outline, int scale, int k) {
    if (scale < 1) scale = 1;
    if (scale > 16) scale = 16;
    if (k < 1) k = 1;
    dg_text_fx fx;
    memset(&fx, 0, sizeof fx);
    fx.scale = scale * k;
    fx.grow = k;                 // Umriss ein logisches Pixel, Schatten ein logisches Pixel tiefer (wie gfx.otext)
    fx.shadow_on = 1;
    fx.shy = k;
    fx.shadow = fx.outline = outline;
    fx.ink = fx.ink2 = rgb;
    fx.alpha = 255;
    fx.reveal = -1;
    dg_font_text_fx(s, x, y, &fx);
}
