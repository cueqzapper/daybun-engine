// dgcore – Software-Renderer, Farbmodell „PS1+“:
// Echtfarben-Framebuffer, 8-Bit-Alpha pro Pixel, Blend-Modi alpha/add/sub/mul/half.
#include "dg_gfx.h"
#include "dg_font.h"  // weiche Schrift (E3): Einstieg oben in den Text-Funktionen

#include <math.h>
#include <stdlib.h>
#include <string.h>

#define STBI_ONLY_PNG
#define STBI_NO_STDIO_WARNINGS
#define STB_IMAGE_IMPLEMENTATION
#include "../third_party/stb/stb_image.h"
#include "dg_g2d.h"

uint32_t dg_fb_main[DG_MAXW * DG_MAXH];
uint32_t *dg_fb = dg_fb_main;
int dg_w = DG_W, dg_h = DG_H;
int dg_k = DG_HD;
bool gfx_smooth_default;  // game.json "render": {"smooth": true} (dg_lua.c game_open)

// --- Auflösung und Grundauflösungs-Zwischenpuffer ------------------------------
static uint32_t fb_lo[DG_W * DG_H];
// virt: HD-Modus in nativer Auflösung – die Module rendern ohnehin in 640×480, lores rechnet nur Koordinaten um
static struct { bool on, virt; int x, y, w, h, hw, hh, k; } lo;
static int hi_w = DG_W, hi_h = DG_H, hi_k = DG_HD;  // gewählte Bildgröße (dg_w/dg_h/dg_k außerhalb von lores)

bool gfx_set_screen(int w, int h) {
    int pw, ph;  // Bildpixel
    if (w == DG_LW && h == DG_LH) { pw = DG_W; ph = DG_H; }
    else if (w == DG_MAXW && h == DG_MAXH) { pw = DG_MAXW; ph = DG_MAXH; }
    else return false;
    if (lo.on || lo.virt) gfx_lores_end();
    if (pw != hi_w || ph != hi_h) memset(dg_fb_main, 0, sizeof dg_fb_main);
    hi_w = dg_w = pw; hi_h = dg_h = ph;
    hi_k = dg_k = pw / w;
    dg_fb = dg_fb_main;
    g2d_screen_changed();
    return true;
}

bool gfx_in_lores(void) { return lo.on || lo.virt; }

void gfx_lores_begin(int x, int y, int w, int h) {
    if (lo.on || lo.virt) return;
    if (hi_w == DG_W) {  // ohnehin Grundauflösung; im HD-Modus nativ: nur die Koordinaten der 2D-Aufrufe umrechnen
        if (hi_k != DG_HD) { lo.virt = true; dg_k = DG_HD; }
        return;
    }
    if (x < 0) { w += x; x = 0; }
    if (y < 0) { h += y; y = 0; }
    if (x + w > DG_W) w = DG_W - x;
    if (y + h > DG_H) h = DG_H - y;
    if (w <= 0 || h <= 0) return;
    lo.on = true; lo.x = x; lo.y = y; lo.w = w; lo.h = h;
    // Bisheriges Bild verkleinert übernehmen (Mittel aus 2×2), damit Module, die darüber mischen, den Grund sehen
    for (int yy = y; yy < y + h; yy++) {
        const uint32_t *a = dg_fb_main + (size_t)(2 * yy) * hi_w, *b = a + hi_w;
        uint32_t *o = fb_lo + (size_t)yy * DG_W;
        for (int xx = x; xx < x + w; xx++) {
            uint32_t p0 = a[2 * xx], p1 = a[2 * xx + 1], p2 = b[2 * xx], p3 = b[2 * xx + 1];
            uint32_t rb = ((p0 & 0xFF00FF) + (p1 & 0xFF00FF) + (p2 & 0xFF00FF) + (p3 & 0xFF00FF) + 0x020002) >> 2;
            uint32_t g = ((p0 & 0xFF00) + (p1 & 0xFF00) + (p2 & 0xFF00) + (p3 & 0xFF00) + 0x200) >> 2;
            o[xx] = (rb & 0xFF00FF) | (g & 0xFF00);
        }
    }
    dg_fb = fb_lo; dg_w = DG_W; dg_h = DG_H; dg_k = 1;
}

void gfx_lores_end(void) {
    if (lo.virt) { lo.virt = false; dg_k = hi_k; return; }
    if (!lo.on) return;
    lo.on = false;
    for (int yy = lo.y; yy < lo.y + lo.h; yy++) {
        const uint32_t *s = fb_lo + (size_t)yy * DG_W;
        uint32_t *a = dg_fb_main + (size_t)(2 * yy) * hi_w, *b = a + hi_w;
        for (int xx = lo.x; xx < lo.x + lo.w; xx++) {
            uint32_t c = s[xx];
            a[2 * xx] = a[2 * xx + 1] = b[2 * xx] = b[2 * xx + 1] = c;
        }
    }
    dg_fb = dg_fb_main; dg_w = hi_w; dg_h = hi_h; dg_k = hi_k;
}

static inline int clampi(int v, int lo, int hi) { return v < lo ? lo : v > hi ? hi : v; }

// Ein Kanal: d + (s - d) * a / 255 (a in 0..256, 256 = deckend)
#define MIX(d, s, a) ((d) + ((((int)(s) - (int)(d)) * (a)) >> 8))

static inline uint32_t blend_px(uint32_t d, uint32_t s, int a, dg_blend mode) {
    int dr = (d >> 16) & 255, dg = (d >> 8) & 255, db = d & 255;
    int sr = (s >> 16) & 255, sg = (s >> 8) & 255, sb = s & 255;
    switch (mode) {
    case DG_BLEND_ADD:
        dr += (sr * a) >> 8; dg += (sg * a) >> 8; db += (sb * a) >> 8;
        if (dr > 255) dr = 255; if (dg > 255) dg = 255; if (db > 255) db = 255;
        break;
    case DG_BLEND_SUB:
        dr -= (sr * a) >> 8; dg -= (sg * a) >> 8; db -= (sb * a) >> 8;
        if (dr < 0) dr = 0; if (dg < 0) dg = 0; if (db < 0) db = 0;
        break;
    case DG_BLEND_MUL:
        dr = MIX(dr, (dr * sr) / 255, a); dg = MIX(dg, (dg * sg) / 255, a); db = MIX(db, (db * sb) / 255, a);
        break;
    case DG_BLEND_HALF:  // PS1: B/2 + F/2, nur wo die Quelle sichtbar ist
        a >>= 1;
        /* fall through */
    case DG_BLEND_ALPHA:
    default:
        dr = MIX(dr, sr, a); dg = MIX(dg, sg, a); db = MIX(db, sb, a);
        break;
    }
    return (uint32_t)(dr << 16 | dg << 8 | db);
}

// Wie blend_px(…, DG_BLEND_ALPHA), ohne Fallunterscheidung: Flächen-Schleifen damit werden vektorisierbar
static inline uint32_t blend_alpha(uint32_t d, uint32_t s, int a) {
    const int dr = (d >> 16) & 255, dg = (d >> 8) & 255, db = d & 255;
    return (uint32_t)(MIX(dr, (s >> 16) & 255, a) << 16 | MIX(dg, (s >> 8) & 255, a) << 8 | MIX(db, s & 255, a));
}

void gfx_clear(uint32_t rgb) {
    if (g2d_rec) { g2d_clear(rgb); return; }   // GPU-2D (dg_g2d.h): aufzeichnen statt rechnen
    rgb &= 0xFFFFFF;
    for (int i = 0; i < dg_w * dg_h; i++) dg_fb[i] = rgb;
}

void gfx_rect(int x, int y, int w, int h, uint32_t rgb, int alpha, dg_blend mode) {
    if (g2d_rec) { g2d_rect((float)x, (float)y, (float)w, (float)h, rgb, alpha, mode); return; }
    int x0 = clampi(x, 0, dg_w), y0 = clampi(y, 0, dg_h);
    int x1 = clampi(x + w, 0, dg_w), y1 = clampi(y + h, 0, dg_h);
    int a = clampi(alpha, 0, 255);
    a += a >> 7;  // 255 -> 256
    for (int yy = y0; yy < y1; yy++) {
        uint32_t *row = dg_fb + yy * dg_w;
        if (a >= 256 && mode == DG_BLEND_ALPHA) {
            for (int xx = x0; xx < x1; xx++) row[xx] = rgb & 0xFFFFFF;
        } else if (mode == DG_BLEND_ALPHA) {
            for (int xx = x0; xx < x1; xx++) row[xx] = blend_alpha(row[xx], rgb, a);
        } else {
            for (int xx = x0; xx < x1; xx++) row[xx] = blend_px(row[xx], rgb, a, mode);
        }
    }
}

void gfx_blit(const dg_image *img, int x, int y, bool flip, int alpha, dg_blend mode) {
    if (!img || !img->px) return;
    if (g2d_rec) { g2d_blit(img, (float)x, (float)y, 1, flip, alpha, mode); return; }
    int ga = clampi(alpha, 0, 255);
    ga += ga >> 7;
    if (ga == 0) return;
    int sx0 = x < 0 ? -x : 0, sy0 = y < 0 ? -y : 0;
    int sx1 = img->w, sy1 = img->h;
    if (x + sx1 > dg_w) sx1 = dg_w - x;
    if (y + sy1 > dg_h) sy1 = dg_h - y;
    if (sx0 >= sx1 || sy0 >= sy1) return;
    bool fast = (ga == 256 && mode == DG_BLEND_ALPHA);
    for (int sy = sy0; sy < sy1; sy++) {
        const uint32_t *src = img->px + sy * img->w;
        uint32_t *dst = dg_fb + (y + sy) * dg_w + x;
        for (int sx = sx0; sx < sx1; sx++) {
            uint32_t s = src[flip ? (img->w - 1 - sx) : sx];
            uint32_t pa = s >> 24;
            if (pa == 0) continue;
            if (fast && pa == 255) { dst[sx] = s & 0xFFFFFF; continue; }
            int a = (int)(pa + (pa >> 7)) * ga >> 8;  // Pixel-Alpha × globale Deckkraft
            dst[sx] = blend_px(dst[sx], s, a, mode);
        }
    }
}

void gfx_blit_scaled(const dg_image *img, int x, int y, bool flip, int alpha, dg_blend mode, int scale) {
    if (scale <= 1) { gfx_blit(img, x, y, flip, alpha, mode); return; }
    if (scale > 16 * DG_HD) scale = 16 * DG_HD;
    if (!img || !img->px) return;
    if (g2d_rec) { g2d_blit(img, (float)x, (float)y, scale, flip, alpha, mode); return; }
    int ga = clampi(alpha, 0, 255);
    ga += ga >> 7;
    for (int sy = 0; sy < img->h; sy++) {
        const uint32_t *src = img->px + sy * img->w;
        for (int sx = 0; sx < img->w; sx++) {
            uint32_t s = src[flip ? (img->w - 1 - sx) : sx];
            uint32_t pa = s >> 24;
            if (pa == 0) continue;
            int a = (int)(pa + (pa >> 7)) * ga >> 8;
            int x0 = x + sx * scale, y0 = y + sy * scale;
            for (int yy = y0; yy < y0 + scale; yy++) {
                if (yy < 0 || yy >= dg_h) continue;
                uint32_t *row = dg_fb + yy * dg_w;
                for (int xx = x0; xx < x0 + scale; xx++) {
                    if (xx < 0 || xx >= dg_w) continue;
                    row[xx] = (a >= 256 && mode == DG_BLEND_ALPHA) ? (s & 0xFFFFFF) : blend_px(row[xx], s, a, mode);
                }
            }
        }
    }
}

const uint8_t dg_bayer4[4][4] = {{0, 8, 2, 10}, {12, 4, 14, 6}, {3, 11, 1, 9}, {15, 7, 13, 5}};

// 1:1-Bild ohne Tönung/Raster (Hintergründe, unskalierte HD-Sprites): Quelle zeilenweise statt Festkomma-Index pro Pixel,
// große Flächen auf allen Kernen (10.10.2026, Sternschnapp-Hintergrund auf dem Anbernic ~5 ms). Bitgleich zum
// allgemeinen Weg in gfx_blit_ex (dort ergibt Maßstab 1 genau sx = xx - x0, sy = yy - y0).
typedef struct {
    const dg_image *img;
    bool flip;
    int ga, x0, y0, cx0, cx1, cy0, cy1;
    dg_blend mode;
} blit1_job;

static void blit1_rows(const blit1_job *J, int ya, int yb) {
    const dg_image *img = J->img;
    bool fast = J->ga == 256 && J->mode == DG_BLEND_ALPHA;
    for (int yy = ya; yy < yb; yy++) {
        const uint32_t *src = img->px + (yy - J->y0) * img->w;
        uint32_t *dst = dg_fb + yy * dg_w;
        for (int xx = J->cx0; xx < J->cx1; xx++) {
            int sx = xx - J->x0;
            uint32_t s = src[J->flip ? img->w - 1 - sx : sx];
            uint32_t pa = s >> 24;
            if (pa == 0) continue;
            if (fast && pa == 255) { dst[xx] = s & 0xFFFFFF; continue; }
            int a = (int)(pa + (pa >> 7)) * J->ga >> 8;
            dst[xx] = blend_px(dst[xx], s, a, J->mode);
        }
    }
}

static void blit1_strip(int i, void *ctx) {
    const blit1_job *J = ctx;
    int n = J->cy1 - J->cy0;
    blit1_rows(J, J->cy0 + n * i / 8, J->cy0 + n * (i + 1) / 8);
}

// Gedrehter Blit (dg_blit_opt.rot ≠ 0, 10.10.2026): je Zielpixel zurück ins Bild gedreht, bilinear mit vormultipliziertem
// Alpha wie der smooth-Weg; außerhalb des Bildes durchsichtig (weiche Kanten). Große Flächen auf allen Kernen.
typedef struct {
    const dg_image *img;
    const dg_blit_opt *o;
    float X, Y, c, s, isx, isy, ax;
    int ga, dith, ta, cx0, cx1, cy0, cy1;
} rot_job;

static void rot_rows(const rot_job *J, int ya, int yb) {
    const dg_image *img = J->img;
    const dg_blit_opt *o = J->o;
    const bool fast = J->ga == 256 && o->mode == DG_BLEND_ALPHA;
    const int tr = (o->tint >> 16) & 255, tg = (o->tint >> 8) & 255, tb = o->tint & 255, iw = img->w, ih = img->h;
    for (int yy = ya; yy < yb; yy++) {
        uint32_t *dst = dg_fb + yy * dg_w;
        const uint8_t *bay = dg_bayer4[yy & 3];
        const float dy = yy + 0.5f - J->Y;
        for (int xx = J->cx0; xx < J->cx1; xx++) {
            if (J->dith < 255 && bay[xx & 3] * 16 + 8 >= J->dith) continue;
            const float dx = xx + 0.5f - J->X;
            float u = (dx * J->c + dy * J->s) * J->isx + J->ax, v = (-dx * J->s + dy * J->c) * J->isy + o->ay;
            if (o->flip) u = iw - u;
            const float fu = u - 0.5f, fv = v - 0.5f;   // Texelmitten
            if (!(fu > -1.0f && fv > -1.0f && fu < (float)iw && fv < (float)ih)) continue;
            const int x0 = (int)floorf(fu), y0 = (int)floorf(fv);
            const int fx = (int)((fu - x0) * 256.0f), fy = (int)((fv - y0) * 256.0f);
            uint32_t p[4];
            for (int k = 0; k < 4; k++) {
                const int tx = x0 + (k & 1), ty = y0 + (k >> 1);
                p[k] = (unsigned)tx < (unsigned)iw && (unsigned)ty < (unsigned)ih ? img->px[ty * iw + tx] : 0;
            }
            const int wq[4] = {(256 - fx) * (256 - fy), fx * (256 - fy), (256 - fx) * fy, fx * fy};
            uint32_t sa = 0, sr = 0, sg = 0, sb = 0;
            for (int k = 0; k < 4; k++) {
                const uint32_t pa = p[k] >> 24;
                if (!pa) continue;
                const uint32_t wa = (uint32_t)wq[k] * pa >> 8;
                sa += wa;
                sr += wa * ((p[k] >> 16) & 255); sg += wa * ((p[k] >> 8) & 255); sb += wa * (p[k] & 255);
            }
            if (sa < 256) continue;
            int r = (int)(sr / sa), g = (int)(sg / sa), b = (int)(sb / sa);
            if (J->ta) { r = MIX(r, tr, J->ta); g = MIX(g, tg, J->ta); b = MIX(b, tb, J->ta); }
            const uint32_t sc = (uint32_t)(r << 16 | g << 8 | b);
            const int pa = (int)(sa >> 8);
            if (fast && pa >= 255) { dst[xx] = sc; continue; }
            const int a = (pa + (pa >> 7)) * J->ga >> 8;
            dst[xx] = blend_px(dst[xx], sc, a, o->mode);
        }
    }
}

static void rot_strip(int i, void *ctx) {
    const rot_job *J = ctx;
    const int n = J->cy1 - J->cy0;
    rot_rows(J, J->cy0 + n * i / 8, J->cy0 + n * (i + 1) / 8);
}

static void blit_rot(const dg_image *img, int x, int y, const dg_blit_opt *o, float sx, float sy, int ga, int dith, int ta) {
    rot_job J = {.img = img, .o = o, .X = x + o->fx, .Y = y + o->fy, .c = cosf(o->rot), .s = sinf(o->rot), .isx = 1.0f / sx,
                 .isy = 1.0f / sy, .ax = o->flip ? img->w - o->ax : o->ax, .ga = ga, .dith = dith, .ta = ta};
    const float w = (float)img->w, h = (float)img->h;
    const float lx[4] = {-J.ax * sx, (w - J.ax) * sx, (w - J.ax) * sx, -J.ax * sx};
    const float ly[4] = {-o->ay * sy, -o->ay * sy, (h - o->ay) * sy, (h - o->ay) * sy};
    float minx = 1e9f, maxx = -1e9f, miny = 1e9f, maxy = -1e9f;
    for (int i = 0; i < 4; i++) {
        const float px = J.X + lx[i] * J.c - ly[i] * J.s, py = J.Y + lx[i] * J.s + ly[i] * J.c;
        minx = fminf(minx, px); maxx = fmaxf(maxx, px); miny = fminf(miny, py); maxy = fmaxf(maxy, py);
    }
    if (!(minx < 1e8f && maxx > -1e8f && miny < 1e8f && maxy > -1e8f)) return;   // NaN/unendlich
    J.cx0 = clampi((int)floorf(minx) - 1, 0, dg_w); J.cx1 = clampi((int)ceilf(maxx) + 1, 0, dg_w);
    J.cy0 = clampi((int)floorf(miny) - 1, 0, dg_h); J.cy1 = clampi((int)ceilf(maxy) + 1, 0, dg_h);
    if (J.cx0 >= J.cx1 || J.cy0 >= J.cy1) return;
    if ((J.cx1 - J.cx0) * (J.cy1 - J.cy0) >= 65536) dg_par_for(8, rot_strip, &J);
    else rot_rows(&J, J.cy0, J.cy1);
}

void gfx_blit_ex(const dg_image *img, int x, int y, const dg_blit_opt *o) {
    if (!img || !img->px || img->w <= 0 || img->h <= 0) return;
    if (g2d_rec) { g2d_blit_ex(img, x, y, o); return; }
    float sx = o->sx, sy = o->sy;
    if (!(sx > 0.01f)) sx = 0.01f;  // auch NaN
    if (!(sy > 0.01f)) sy = 0.01f;
    if (sx > 16) sx = 16;
    if (sy > 16) sy = 16;
    int ga = clampi(o->alpha, 0, 255), dith = clampi(o->dither, 0, 255), ta = clampi(o->tintamt, 0, 256);
    ga += ga >> 7;
    if (ga == 0 || dith == 0) return;
    if (o->rot != 0) { blit_rot(img, x, y, o, sx, sy, ga, dith, ta); return; }
    int dw = (int)(img->w * sx + 0.5f), dh = (int)(img->h * sy + 0.5f);
    if (dw < 1) dw = 1;
    if (dh < 1) dh = 1;
    float ax = o->flip ? img->w - o->ax : o->ax;
    int x0 = x - (int)floorf(ax * sx + 0.5f), y0 = y - (int)floorf(o->ay * sy + 0.5f);
    int cx0 = clampi(x0, 0, dg_w), cx1 = clampi(x0 + dw, 0, dg_w), cy0 = clampi(y0, 0, dg_h), cy1 = clampi(y0 + dh, 0, dg_h);
    if (cx0 >= cx1 || cy0 >= cy1) return;
    // Quellindex pro Zielpixel: Mitte des Zielpixels, 16.16-Festkomma (exakt w bzw. h Schritte über dw bzw. dh)
    uint32_t stx = (uint32_t)(((uint64_t)img->w << 16) / (uint32_t)dw), sty = (uint32_t)(((uint64_t)img->h << 16) / (uint32_t)dh);
    int tr = (o->tint >> 16) & 255, tg = (o->tint >> 8) & 255, tb = o->tint & 255;
    bool fast = ga == 256 && o->mode == DG_BLEND_ALPHA;
    if (!o->smooth && dw == img->w && dh == img->h && !ta && dith == 255) {
        blit1_job J = {img, o->flip, ga, x0, y0, cx0, cx1, cy0, cy1, o->mode};
        if ((cx1 - cx0) * (cy1 - cy0) >= 65536) dg_par_for(8, blit1_strip, &J);
        else blit1_rows(&J, cy0, cy1);
        return;
    }
    if (o->smooth) {
        // Bilinear mit vormultipliziertem Alpha (keine dunklen Säume an Kanten), 8-Bit-Gewichte. Quellpunkt der
        // Zielpixelmitte: u = (x + 0.5)·w/dw − 0.5 in 16.16.
        int W1 = img->w - 1, H1 = img->h - 1;
        for (int yy = cy0; yy < cy1; yy++) {
            int v = (int)(((int64_t)(yy - y0) * sty) + (sty >> 1)) - 32768;
            int vy = v < 0 ? 0 : v >> 16, fy = v < 0 ? 0 : (v >> 8) & 255;
            int vy1 = vy < H1 ? vy + 1 : H1;
            if (vy > H1) vy = vy1 = H1;
            const uint32_t *r0 = img->px + vy * img->w, *r1 = img->px + vy1 * img->w;
            uint32_t *dst = dg_fb + yy * dg_w;
            const uint8_t *bay = dg_bayer4[yy & 3];
            for (int xx = cx0; xx < cx1; xx++) {
                if (dith < 255 && bay[xx & 3] * 16 + 8 >= dith) continue;
                int u = (int)(((int64_t)(xx - x0) * stx) + (stx >> 1)) - 32768;
                int ux = u < 0 ? 0 : u >> 16, fx = u < 0 ? 0 : (u >> 8) & 255;
                int ux1 = ux < W1 ? ux + 1 : W1;
                if (ux > W1) ux = ux1 = W1;
                if (o->flip) { ux = W1 - ux; ux1 = W1 - ux1; }
                uint32_t p[4] = {r0[ux], r0[ux1], r1[ux], r1[ux1]};
                int wq[4] = {(256 - fx) * (256 - fy), fx * (256 - fy), (256 - fx) * fy, fx * fy};  // Summe 65536
                uint32_t sa = 0, sr = 0, sg = 0, sb = 0;
                for (int k = 0; k < 4; k++) {
                    uint32_t pa = p[k] >> 24;
                    if (!pa) continue;
                    uint32_t wa = (uint32_t)wq[k] * pa >> 8;  // Gewicht × Alpha (≤ 65280)
                    sa += wa;
                    sr += wa * ((p[k] >> 16) & 255); sg += wa * ((p[k] >> 8) & 255); sb += wa * (p[k] & 255);
                }
                if (sa < 256) continue;  // < 1/256 deckend
                int r = (int)(sr / sa), g = (int)(sg / sa), b = (int)(sb / sa);
                if (ta) { r = MIX(r, tr, ta); g = MIX(g, tg, ta); b = MIX(b, tb, ta); }
                uint32_t s = (uint32_t)(r << 16 | g << 8 | b);
                int pa = (int)(sa >> 8);  // 0..255
                if (fast && pa >= 255) { dst[xx] = s; continue; }
                int a = (pa + (pa >> 7)) * ga >> 8;
                dst[xx] = blend_px(dst[xx], s, a, o->mode);
            }
        }
        return;
    }
    for (int yy = cy0; yy < cy1; yy++) {
        int sy_ = (int)(((uint32_t)(yy - y0) * sty + (sty >> 1)) >> 16);
        if (sy_ >= img->h) sy_ = img->h - 1;
        const uint32_t *src = img->px + sy_ * img->w;
        uint32_t *dst = dg_fb + yy * dg_w;
        const uint8_t *bay = dg_bayer4[yy & 3];
        for (int xx = cx0; xx < cx1; xx++) {
            if (dith < 255 && bay[xx & 3] * 16 + 8 >= dith) continue;
            int sx_ = (int)(((uint32_t)(xx - x0) * stx + (stx >> 1)) >> 16);
            if (sx_ >= img->w) sx_ = img->w - 1;
            uint32_t s = src[o->flip ? img->w - 1 - sx_ : sx_];
            uint32_t pa = s >> 24;
            if (pa == 0) continue;
            if (ta) {
                int r = (s >> 16) & 255, g = (s >> 8) & 255, b = s & 255;
                s = (uint32_t)(MIX(r, tr, ta) << 16 | MIX(g, tg, ta) << 8 | MIX(b, tb, ta));
            }
            if (fast && pa == 255) { dst[xx] = s & 0xFFFFFF; continue; }
            int a = (int)(pa + (pa >> 7)) * ga >> 8;
            dst[xx] = blend_px(dst[xx], s, a, o->mode);
        }
    }
}

// Weiches additives Licht: Intensität fällt quadratisch zum Rand ab (ohne sqrt).
void gfx_glow(int cx, int cy, int r, uint32_t rgb, int alpha) {
    if (r <= 0 || alpha <= 0) return;
    if (g2d_rec) { g2d_glow(cx, cy, r, rgb, alpha); return; }
    if (r > 4096) r = 4096;
    int r2 = r * r;
    // Kehrwert statt Division pro Pixel: t = 256 - d2 * 256 / r2
    uint32_t inv = (256u << 16) / (uint32_t)r2;
    int a0 = clampi(alpha, 0, 255);
    int sr = (rgb >> 16) & 255, sg = (rgb >> 8) & 255, sb = rgb & 255;
    int y0 = clampi(cy - r, 0, dg_h), y1 = clampi(cy + r + 1, 0, dg_h);
    for (int y = y0; y < y1; y++) {
        int dy = y - cy, rem = r2 - dy * dy;
        if (rem <= 0) continue;
        int half = (int)sqrtf((float)rem);           // nur den Kreisbereich dieser Zeile durchlaufen
        int x0 = clampi(cx - half, 0, dg_w), x1 = clampi(cx + half + 1, 0, dg_w);
        uint32_t *row = dg_fb + y * dg_w;
        int dy2 = dy * dy;
        for (int x = x0; x < x1; x++) {
            int dx = x - cx;
            uint32_t d2 = (uint32_t)(dx * dx + dy2);
            int t = 256 - (int)((d2 * inv) >> 16);
            if (t <= 0) continue;
            int a = ((t * t) >> 8) * a0 >> 8;
            if (a <= 0) continue;
            uint32_t d = row[x];
            int r_ = ((d >> 16) & 255) + ((sr * a) >> 8);
            int g_ = ((d >> 8) & 255) + ((sg * a) >> 8);
            int b_ = (d & 255) + ((sb * a) >> 8);
            row[x] = (uint32_t)((r_ > 255 ? 255 : r_) << 16 | (g_ > 255 ? 255 : g_) << 8 | (b_ > 255 ? 255 : b_));
        }
    }
}

// --- 5×7-Bitmap-Schrift -------------------------------------------------------
// Jede Zeile ist ein 5-Bit-Muster (Bit 4 = linke Spalte). Nur Großbuchstaben: Kleinbuchstaben
// (auch à, é, ñ, ğ, ş …) faltet fold_cp auf den Großbuchstaben. Vorschub 6 px (5 Tinte + 1 Lücke).
static const uint8_t FONT[][7] = {
    ['A' - 32] = {14, 17, 17, 31, 17, 17, 17}, ['B' - 32] = {30, 17, 17, 30, 17, 17, 30},
    ['C' - 32] = {15, 16, 16, 16, 16, 16, 15}, ['D' - 32] = {30, 17, 17, 17, 17, 17, 30},
    ['E' - 32] = {31, 16, 16, 30, 16, 16, 31}, ['F' - 32] = {31, 16, 16, 30, 16, 16, 16},
    ['G' - 32] = {15, 16, 16, 19, 17, 17, 15}, ['H' - 32] = {17, 17, 17, 31, 17, 17, 17},
    ['I' - 32] = {31, 4, 4, 4, 4, 4, 31},      ['J' - 32] = {7, 2, 2, 2, 2, 18, 12},
    ['K' - 32] = {17, 18, 20, 24, 20, 18, 17}, ['L' - 32] = {16, 16, 16, 16, 16, 16, 31},
    ['M' - 32] = {17, 27, 21, 21, 17, 17, 17}, ['N' - 32] = {17, 25, 21, 19, 17, 17, 17},
    ['O' - 32] = {14, 17, 17, 17, 17, 17, 14}, ['P' - 32] = {30, 17, 17, 30, 16, 16, 16},
    ['Q' - 32] = {14, 17, 17, 17, 21, 18, 13}, ['R' - 32] = {30, 17, 17, 30, 20, 18, 17},
    ['S' - 32] = {15, 16, 16, 14, 1, 1, 30},   ['T' - 32] = {31, 4, 4, 4, 4, 4, 4},
    ['U' - 32] = {17, 17, 17, 17, 17, 17, 14}, ['V' - 32] = {17, 17, 17, 17, 17, 10, 4},
    ['W' - 32] = {17, 17, 17, 21, 21, 21, 10}, ['X' - 32] = {17, 17, 10, 4, 10, 17, 17},
    ['Y' - 32] = {17, 17, 10, 4, 4, 4, 4},     ['Z' - 32] = {31, 1, 2, 4, 8, 16, 31},
    ['0' - 32] = {14, 17, 19, 21, 25, 17, 14}, ['1' - 32] = {4, 12, 4, 4, 4, 4, 14},
    ['2' - 32] = {14, 17, 1, 2, 4, 8, 31},     ['3' - 32] = {30, 1, 1, 14, 1, 1, 30},
    ['4' - 32] = {2, 6, 10, 18, 31, 2, 2},     ['5' - 32] = {31, 16, 30, 1, 1, 17, 14},
    ['6' - 32] = {6, 8, 16, 30, 17, 17, 14},   ['7' - 32] = {31, 1, 2, 4, 8, 8, 8},
    ['8' - 32] = {14, 17, 17, 14, 17, 17, 14}, ['9' - 32] = {14, 17, 17, 15, 1, 2, 12},
    [':' - 32] = {0, 4, 4, 0, 4, 4, 0},        ['.' - 32] = {0, 0, 0, 0, 0, 4, 4},
    ['-' - 32] = {0, 0, 0, 14, 0, 0, 0},       ['!' - 32] = {4, 4, 4, 4, 4, 0, 4},
    ['/' - 32] = {1, 2, 2, 4, 8, 8, 16},       ['+' - 32] = {0, 4, 4, 31, 4, 4, 0},
    ['(' - 32] = {2, 4, 8, 8, 8, 4, 2},        [')' - 32] = {8, 4, 2, 2, 2, 4, 8},
    ['%' - 32] = {25, 25, 2, 4, 8, 19, 19},    ['=' - 32] = {0, 0, 31, 0, 31, 0, 0},
    ['?' - 32] = {14, 17, 1, 2, 4, 0, 4},      [',' - 32] = {0, 0, 0, 0, 4, 4, 8},
    ['\'' - 32] = {4, 4, 0, 0, 0, 0, 0},       ['_' - 32] = {0, 0, 0, 0, 0, 0, 31},
    ['@' - 32] = {0, 10, 31, 31, 14, 4, 0},     ['"' - 32] = {10, 10, 0, 0, 0, 0, 0},     // @ = Herz
    ['<' - 32] = {2, 4, 8, 16, 8, 4, 2},       ['>' - 32] = {8, 4, 2, 1, 2, 4, 8},
    ['*' - 32] = {0, 21, 14, 31, 14, 21, 0},   ['#' - 32] = {10, 31, 10, 10, 31, 10, 0},
    [';' - 32] = {0, 4, 4, 0, 4, 4, 8},        ['&' - 32] = {12, 18, 20, 8, 21, 18, 13},
    ['[' - 32] = {14, 8, 8, 8, 8, 8, 14},      [']' - 32] = {14, 2, 2, 2, 2, 2, 14},
    ['$' - 32] = {4, 15, 20, 14, 5, 30, 4},    ['\\' - 32] = {16, 8, 8, 4, 2, 2, 1},
    ['^' - 32] = {4, 10, 17, 0, 0, 0, 0},
    [64] = {12, 18, 18, 22, 17, 17, 22}, // ß
    [65] = {12, 2, 4, 2, 12, 0, 0},      // ³
};

// Satzzeichen und Sonderbuchstaben ohne Akzent (7 Zeilen wie FONT), nach Codepunkt sortiert.
static const struct { uint16_t cp; uint8_t rows[7]; } FONT_EXTRA[] = {
    {0x00A1, {4, 0, 4, 4, 4, 4, 4}},        // ¡
    {0x00AB, {0, 5, 10, 20, 10, 5, 0}},     // «
    {0x00B0, {12, 18, 18, 12, 0, 0, 0}},    // °
    {0x00B7, {0, 0, 0, 4, 0, 0, 0}},        // · (Mittelpunkt, nicht auf der Grundlinie)
    {0x00BB, {0, 20, 10, 5, 10, 20, 0}},    // »
    {0x00BF, {4, 0, 4, 8, 16, 17, 14}},     // ¿
    {0x00C6, {15, 20, 20, 31, 20, 20, 23}}, // Æ
    {0x00D7, {0, 17, 10, 4, 10, 17, 0}},    // ×
    {0x00D8, {1, 14, 19, 21, 25, 14, 16}},  // Ø
    {0x0152, {15, 20, 20, 23, 20, 20, 15}}, // Œ
    {0x2026, {0, 0, 0, 0, 0, 0, 21}},       // …
    {0x20AC, {7, 8, 30, 8, 30, 8, 7}},      // €
};

// Versalien mit Akzent (DE, FR, ES, PT, IT, SV, FI, TR): 9 Zeilen, Zeile -1 … 7. Der Akzent ragt eine Zeile über die
// Versalhöhe (Zeile -1, bei zweizeiligen Akzenten auch Zeile 0), der Buchstabe steht dann auf den Zeilen 1–6 (eine
// Zeile niedriger als A–Z, so wie in Pixelschriften üblich). Punkte (Ä Ö Ü Ë Ï Ÿ İ) stehen allein in Zeile -1 mit
// einer Zeile Luft. Cedille (Ç, Ş): voller Buchstabe, Haken eine Zeile unter der Grundlinie (Zeile 7).
// So bleibt zwischen zwei Textzeilen (Abstand 2 px) immer eine Zeile frei; Breite und Vorschub wie A–Z (5/6).
#define A6 14, 17, 17, 31, 17, 17
#define E6 31, 16, 30, 16, 16, 31
#define I6 14, 4, 4, 4, 4, 14
#define O6 14, 17, 17, 17, 17, 14
#define U6 17, 17, 17, 17, 17, 14
#define N6 17, 25, 21, 19, 17, 17
#define Y6 17, 17, 10, 4, 4, 4
#define G6 15, 16, 16, 19, 17, 15
#define GRAVE 8, 4
#define ACUTE 2, 4
#define CIRC 4, 10
#define TILDE 13, 22
#define DIAER 10, 0
#define LOW 0
static const struct { uint16_t cp; uint8_t rows[9]; } FONT_TALL[] = {
    {0x00C0, {GRAVE, A6, LOW}}, {0x00C1, {ACUTE, A6, LOW}}, {0x00C2, {CIRC, A6, LOW}}, {0x00C3, {TILDE, A6, LOW}},
    {0x00C4, {DIAER, A6, LOW}},
    {0x00C5, {4, 10, A6, LOW}},                         // Å: Ring sitzt auf dem A
    {0x00C7, {0, 15, 16, 16, 16, 16, 16, 15, 12}},      // Ç
    {0x00C8, {GRAVE, E6, LOW}}, {0x00C9, {ACUTE, E6, LOW}}, {0x00CA, {CIRC, E6, LOW}}, {0x00CB, {DIAER, E6, LOW}},
    {0x00CC, {GRAVE, I6, LOW}}, {0x00CD, {ACUTE, I6, LOW}}, {0x00CE, {CIRC, I6, LOW}}, {0x00CF, {DIAER, I6, LOW}},
    {0x00D1, {TILDE, N6, LOW}},
    {0x00D2, {GRAVE, O6, LOW}}, {0x00D3, {ACUTE, O6, LOW}}, {0x00D4, {CIRC, O6, LOW}}, {0x00D5, {TILDE, O6, LOW}},
    {0x00D6, {DIAER, O6, LOW}},
    {0x00D9, {GRAVE, U6, LOW}}, {0x00DA, {ACUTE, U6, LOW}}, {0x00DB, {CIRC, U6, LOW}}, {0x00DC, {DIAER, U6, LOW}},
    {0x00DD, {ACUTE, Y6, LOW}},
    {0x011E, {17, 14, G6, LOW}},                        // Ğ
    {0x0130, {4, 0, I6, LOW}},                          // İ
    {0x015E, {0, 15, 16, 16, 14, 1, 1, 30, 12}},        // Ş
    {0x0178, {DIAER, Y6, LOW}},                         // Ÿ
};
#undef A6
#undef E6
#undef I6
#undef O6
#undef U6
#undef N6
#undef Y6
#undef G6
#undef GRAVE
#undef ACUTE
#undef CIRC
#undef TILDE
#undef DIAER
#undef LOW

// Eine Glyphe: Zeilen r0 … r1-1 (meist 0 … 6; Akzent-Versalien -1 … 7), rows[r] mit Bit (w-1-k) = Spalte k.
// rows == NULL zeichnet nichts (leere Zelle).
typedef struct { const uint8_t *rows; int w, adv, r0, r1; } glyph_t;

// Nachgeladene Glyphen (Sprachpakete, z. B. Japanisch): offene Adressierung nach Codepunkt.
// Das Spiel lädt sie mit gfx.glyphs(); game_close leert die Tabelle über gfx_glyphs_clear.
#define DYN_BITS 13
#define DYN_SLOTS (1 << DYN_BITS)
#define DYN_MAX (DYN_SLOTS * 3 / 4)
typedef struct { uint32_t cp; uint8_t w, adv, rows[7]; } dyn_glyph;
static dyn_glyph dyn[DYN_SLOTS];  // cp == 0: frei
static int dyn_n;

static unsigned dyn_hash(uint32_t cp) { return (cp * 2654435761u) >> (32 - DYN_BITS); }

void gfx_glyphs_clear(void) {
    memset(dyn, 0, sizeof dyn);
    dyn_n = 0;
    dg_font_clear();  // E3: weiche Schrift gehört zum Sprachpaket (i18n.set lädt sie danach neu, game_close leert)
}

bool gfx_glyph_add(uint32_t cp, int w, int adv, const uint8_t rows[7]) {
    if (cp == 0 || cp > 0x10FFFF || w < 1 || w > 8 || adv < 1 || adv > 12) return false;
    for (unsigned h = dyn_hash(cp);; h = (h + 1) & (DYN_SLOTS - 1)) {
        if (dyn[h].cp == 0) {
            if (dyn_n >= DYN_MAX) return false;
            dyn_n++;
        } else if (dyn[h].cp != cp) {
            continue;
        }
        dyn[h].cp = cp;
        dyn[h].w = (uint8_t)w;
        dyn[h].adv = (uint8_t)adv;
        memcpy(dyn[h].rows, rows, 7);
        return true;
    }
}

static const dyn_glyph *dyn_find(uint32_t cp) {
    if (!dyn_n) return NULL;
    for (unsigned h = dyn_hash(cp);; h = (h + 1) & (DYN_SLOTS - 1)) {
        if (dyn[h].cp == cp) return &dyn[h];
        if (dyn[h].cp == 0) return NULL;
    }
}

// UTF-8 → Codepunkt. Ein Startbyte nimmt seine Folgebytes, solange es welche sind; eine
// abgebrochene oder ungültige Folge ergibt U+FFFD (eine leere Zelle). dg_ui.lua (take_glyph)
// zerlegt Byte für Byte gleich, sonst laufen Messen und Zeichnen auseinander.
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

// Klein → groß und typografische Varianten auf vorhandene Glyphen.
static uint32_t fold_cp(uint32_t cp) {
    if (cp >= 'a' && cp <= 'z') return cp - 32;
    if (cp < 0x80) return cp;
    if (cp >= 0xE0 && cp <= 0xFE && cp != 0xF7) return cp - 32;  // à…þ → À…Þ
    switch (cp) {
    case 0x00FF: return 0x0178;                  // ÿ → Ÿ
    case 0x011F: return 0x011E;                  // ğ → Ğ
    case 0x0131: return 'I';                     // ı (türkisch, punktlos) → I
    case 0x0153: return 0x0152;                  // œ → Œ
    case 0x015F: return 0x015E;                  // ş → Ş
    case 0x00A0: case 0x202F: case 0x2009: return ' ';  // geschützte und schmale Leerzeichen
    case 0x2013: case 0x2014: case 0x2212: return '-';  // – — −
    case 0x2018: case 0x2019: case 0x201A: return '\'';  // ‘ ’ ‚
    case 0x201C: case 0x201D: case 0x201E: return '"';  // “ ” „
    case 0x2039: return '<';                     // ‹
    case 0x203A: return '>';                     // ›
    default: return cp;
    }
}

// Eingebaute Glyphe: setzt rows/r0/r1 von g (rows bleibt NULL, wenn es keine gibt).
static void builtin_rows(uint32_t cp, glyph_t *g) {
    g->r0 = 0; g->r1 = 7;
    if (cp >= 32 && cp < 96) { g->rows = FONT[cp - 32]; return; }
    if (cp == 0xDF) { g->rows = FONT[64]; return; }
    if (cp == 0xB3) { g->rows = FONT[65]; return; }
    int lo = 0, hi = (int)(sizeof FONT_TALL / sizeof FONT_TALL[0]) - 1;
    while (lo <= hi) {
        int mid = (lo + hi) / 2;
        if (FONT_TALL[mid].cp == cp) { g->rows = FONT_TALL[mid].rows + 1; g->r0 = -1; g->r1 = 8; return; }
        if (FONT_TALL[mid].cp < cp) lo = mid + 1; else hi = mid - 1;
    }
    lo = 0, hi = (int)(sizeof FONT_EXTRA / sizeof FONT_EXTRA[0]) - 1;
    while (lo <= hi) {
        int mid = (lo + hi) / 2;
        if (FONT_EXTRA[mid].cp == cp) { g->rows = FONT_EXTRA[mid].rows; return; }
        if (FONT_EXTRA[mid].cp < cp) lo = mid + 1; else hi = mid - 1;
    }
}

// Nächste Glyphe des Strings. Unbekannte Zeichen sind eine leere Zelle mit lateinischem Vorschub.
static glyph_t next_glyph(const unsigned char **ps) {
    uint32_t cp = fold_cp(next_cp(ps));
    glyph_t g = {NULL, 5, 6, 0, 7};
    builtin_rows(cp, &g);
    if (g.rows) return g;
    const dyn_glyph *d = dyn_find(cp);
    if (d) { g.rows = d->rows; g.w = d->w; g.adv = d->adv; }
    return g;
}

static inline int glyph_bit(const glyph_t *g, int r, int k) { return g->rows[r] >> (g->w - 1 - k) & 1; }

static void glyph(const glyph_t *g, int x, int y, uint32_t rgb) {
    if (!g->rows) return;
    if (g2d_rec) {
        for (int r = g->r0; r < g->r1; r++)
            for (int k = 0; k < g->w; k++)
                if (glyph_bit(g, r, k)) g2d_rect((float)(x + k), (float)(y + r), 1, 1, rgb, 255, DG_BLEND_ALPHA);
        return;
    }
    for (int r = g->r0; r < g->r1; r++) {
        int yy = y + r;
        if (yy < 0 || yy >= dg_h) continue;
        for (int k = 0; k < g->w; k++) {
            int xx = x + k;
            if (xx >= 0 && xx < dg_w && glyph_bit(g, r, k)) dg_fb[yy * dg_w + xx] = rgb & 0xFFFFFF;
        }
    }
}

void gfx_text(const char *s, int x, int y, uint32_t rgb) {
    if (dg_font_on()) { dg_font_text_plain(s, x, y, rgb, 1, 1); return; }  // E3: weiche Schrift
    for (int pass = 0; pass < 2; pass++) {  // erst Schatten, dann Schrift
        const unsigned char *p = (const unsigned char *)s;
        for (int gx = x; *p;) {
            glyph_t g = next_glyph(&p);
            if (pass == 0) glyph(&g, gx + 1, y + 1, 0x1A1C2C);
            else glyph(&g, gx, y, rgb);
            gx += g.adv;
        }
    }
}

void gfx_text_scaled(const char *s, int x, int y, uint32_t rgb, int scale) {
    if (dg_font_on()) { dg_font_text_plain(s, x, y, rgb, scale, 1); return; }  // E3: weiche Schrift
    if (scale <= 1) { gfx_text(s, x, y, rgb); return; }
    if (scale > 16) scale = 16;
    for (int pass = 0; pass < 2; pass++) {  // erst Schatten, dann Schrift
        uint32_t col = pass ? rgb : 0x1A1C2C;
        int off = pass ? 0 : scale / 2 + 1;
        const unsigned char *p = (const unsigned char *)s;
        for (int gx = x; *p;) {
            glyph_t g = next_glyph(&p);
            if (g.rows)
                for (int r = g.r0; r < g.r1; r++)
                    for (int k = 0; k < g.w; k++)
                        if (glyph_bit(&g, r, k))
                            gfx_rect(gx + k * scale + off, y + r * scale + off, scale, scale, col, 255, DG_BLEND_ALPHA);
            gx += g.adv * scale;
        }
    }
}

static void glyph_block(const glyph_t *g, int x, int y, uint32_t rgb, int scale, int grow) {
    if (!g->rows) return;
    for (int r = g->r0; r < g->r1; r++)
        for (int k = 0; k < g->w; k++)
            if (glyph_bit(g, r, k))
                gfx_rect(x + k * scale - grow, y + r * scale - grow, scale + 2 * grow, scale + 2 * grow, rgb, 255, DG_BLEND_ALPHA);
}

// Schrift in k-facher Größe (HD-Modus): gleiche Glyphen, Schatten und Abstände wie gfx_text/gfx_text_scaled × k
void gfx_text_k(const char *s, int x, int y, uint32_t rgb, int scale, int k) {
    if (dg_font_on()) { dg_font_text_plain(s, x, y, rgb, scale, k); return; }  // E3: weiche Schrift
    if (k <= 1) { if (scale <= 1) gfx_text(s, x, y, rgb); else gfx_text_scaled(s, x, y, rgb, scale); return; }
    if (scale < 1) scale = 1;
    if (scale > 16) scale = 16;
    int b = scale * k;  // Kantenlänge eines Glyphenpixels
    for (int pass = 0; pass < 2; pass++) {  // erst Schatten, dann Schrift
        uint32_t col = pass ? rgb : 0x1A1C2C;
        int off = pass ? 0 : (scale <= 1 ? 1 : scale / 2 + 1) * k;
        const unsigned char *p = (const unsigned char *)s;
        for (int gx = x; *p;) {
            glyph_t g = next_glyph(&p);
            if (g.rows)
                for (int r = g.r0; r < g.r1; r++)
                    for (int c = 0; c < g.w; c++)
                        if (glyph_bit(&g, r, c)) gfx_rect(gx + c * b + off, y + r * b + off, b, b, col, 255, DG_BLEND_ALPHA);
            gx += g.adv * b;
        }
    }
}

void gfx_text_outline_k(const char *s, int x, int y, uint32_t rgb, uint32_t outline, int scale, int k) {
    if (dg_font_on()) { dg_font_text_outline(s, x, y, rgb, outline, scale, k); return; }  // E3: weiche Schrift
    if (k <= 1) { gfx_text_outline(s, x, y, rgb, outline, scale); return; }
    if (scale < 1) scale = 1;
    if (scale > 16) scale = 16;
    int b = scale * k;
    for (int pass = 0; pass < 3; pass++) {  // Schatten, Umriss, Schrift
        const unsigned char *p = (const unsigned char *)s;
        for (int gx = x; *p;) {
            glyph_t g = next_glyph(&p);
            if (pass == 0) glyph_block(&g, gx, y + k, outline, b, k);
            else if (pass == 1) glyph_block(&g, gx, y, outline, b, k);
            else glyph_block(&g, gx, y, rgb, b, 0);
            gx += g.adv * b;
        }
    }
}

void gfx_text_outline(const char *s, int x, int y, uint32_t rgb, uint32_t outline, int scale) {
    if (dg_font_on()) { dg_font_text_outline(s, x, y, rgb, outline, scale, 1); return; }  // E3: weiche Schrift
    if (scale < 1) scale = 1;
    if (scale > 16) scale = 16;
    for (int pass = 0; pass < 3; pass++) {  // Schatten, Umriss, Schrift
        const unsigned char *p = (const unsigned char *)s;
        for (int gx = x; *p;) {
            glyph_t g = next_glyph(&p);
            if (pass == 0) glyph_block(&g, gx, y + 1, outline, scale, 1);
            else if (pass == 1) glyph_block(&g, gx, y, outline, scale, 1);
            else glyph_block(&g, gx, y, rgb, scale, 0);
            gx += g.adv * scale;
        }
    }
}

// Deckkraft < 255: überlappende Umriss-Rechtecke dürfen ein Pixel nur einmal mischen.
static uint8_t dg_cover[DG_MAXW * DG_MAXH];
static int cov_x0, cov_y0, cov_x1, cov_y1;

static void cover_use(int x0, int y0, int x1, int y1) {
    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    if (x1 > dg_w) x1 = dg_w;
    if (y1 > dg_h) y1 = dg_h;
    if (x0 >= x1 || y0 >= y1) {
        cov_x0 = cov_y0 = cov_x1 = cov_y1 = 0;
        return;
    }
    cov_x0 = x0; cov_y0 = y0; cov_x1 = x1; cov_y1 = y1;
    for (int y = y0; y < y1; y++) memset(dg_cover + (size_t)y * dg_w + x0, 0, (size_t)(x1 - x0));
}

static void cover_rect(int x, int y, int w, int h) {
    if (w <= 0 || h <= 0 || cov_x0 >= cov_x1) return;
    int x0 = x < cov_x0 ? cov_x0 : x;
    int y0 = y < cov_y0 ? cov_y0 : y;
    int x1 = x + w > cov_x1 ? cov_x1 : x + w;
    int y1 = y + h > cov_y1 ? cov_y1 : y + h;
    if (x0 >= x1 || y0 >= y1) return;
    for (int yy = y0; yy < y1; yy++) memset(dg_cover + yy * dg_w + x0, 1, (size_t)(x1 - x0));
}

static void cover_flush(uint32_t rgb, int alpha) {
    if (g2d_rec) {   // GPU-2D: je Zeile zusammenhängende Läufe als Rechteck (jedes Pixel genau einmal gemischt)
        for (int y = cov_y0; y < cov_y1; y++) {
            const uint8_t *m = dg_cover + y * dg_w;
            for (int x = cov_x0; x < cov_x1;) {
                if (!m[x]) { x++; continue; }
                int e = x;
                while (e < cov_x1 && m[e]) e++;
                g2d_rect((float)x, (float)y, (float)(e - x), 1, rgb, alpha, DG_BLEND_ALPHA);
                x = e;
            }
        }
        return;
    }
    int a = clampi(alpha, 0, 255);
    a += a >> 7;
    rgb &= 0xFFFFFF;
    for (int y = cov_y0; y < cov_y1; y++) {
        uint32_t *row = dg_fb + y * dg_w;
        uint8_t *m = dg_cover + y * dg_w;
        for (int x = cov_x0; x < cov_x1; x++) {
            if (!m[x]) continue;
            row[x] = (a >= 256) ? rgb : blend_px(row[x], rgb, a, DG_BLEND_ALPHA);
        }
    }
}

// E3 (weiche Schrift): Maske mit Deckung 0..255 statt 0/1 – gleiche Fläche wie cover_use, eigenes Einmischen
void gfx_cover_begin(int x0, int y0, int x1, int y1) { cover_use(x0, y0, x1, y1); }

void gfx_cover_flush(uint32_t rgb, int alpha) {
    if (g2d_rec) return;   // GPU-2D (E1): gfx_blit_sub hat die cover-Glyphen schon als Vierecke mit Deckkraft aufgezeichnet
    int ga = clampi(alpha, 0, 255);
    rgb &= 0xFFFFFF;
    for (int y = cov_y0; y < cov_y1; y++) {
        uint32_t *row = dg_fb + (size_t)y * dg_w;
        const uint8_t *m = dg_cover + (size_t)y * dg_w;
        for (int x = cov_x0; x < cov_x1; x++) {
            if (!m[x]) continue;
            int a = (m[x] * ga + 127) / 255;
            a += a >> 7;
            row[x] = a >= 256 ? rgb : blend_alpha(row[x], rgb, a);
        }
    }
}

static void stamp_glyph(const glyph_t *g, int x, int y, int scale, int grow) {
    if (!g->rows) return;
    int side = scale + 2 * grow;
    for (int r = g->r0; r < g->r1; r++)
        for (int k = 0; k < g->w; k++)
            if (glyph_bit(g, r, k))
                cover_rect(x + k * scale - grow, y + r * scale - grow, side, side);
}

static uint32_t lerp255(uint32_t a, uint32_t b, int t) {
    if (t <= 0) return a & 0xFFFFFF;
    if (t >= 255) return b & 0xFFFFFF;
    int ar = (a >> 16) & 255, ag = (a >> 8) & 255, ab = a & 255;
    int br = (b >> 16) & 255, bg = (b >> 8) & 255, bb = b & 255;
    int r = ar + (br - ar) * t / 255;
    int g = ag + (bg - ag) * t / 255;
    int bl = ab + (bb - ab) * t / 255;
    return (uint32_t)((r << 16) | (g << 8) | bl);
}

// Farbkreis in 256 Schritten. h = 0 ist Rot. Division wie überall ganzzahlig gegen 0.
static uint32_t hue255(int h) {
    h &= 255;
    int seg = h / 43;
    int up = (h - seg * 43) * 255 / 43;
    int dn = 255 - up;
    int r = 0, g = 0, b = 0;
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

static int wave_of(int i, int phase, int amp) {
    static const int pat[8] = {0, 1, 1, 0, 0, -1, -1, 0};
    if (amp <= 0) return 0;
    if (phase < 0) phase = 0;
    return pat[(i + phase) & 7] * amp;
}

static uint32_t fx_color(const dg_text_fx *fx, int gi, int n, int col, int row, int ink_w, int ink_h) {
    if (fx->rainbow) return hue255(gi * 40 + (int)((unsigned)fx->phase * 16u));
    int t = 0;
    if (fx->grad == 1) t = ink_w <= 1 ? 0 : col * 255 / (ink_w - 1);
    else if (fx->grad == 2) t = ink_h <= 1 ? 0 : row * 255 / (ink_h - 1);
    else if (fx->grad == 3) t = n <= 1 ? 0 : gi * 255 / (n - 1);
    else return fx->ink & 0xFFFFFF;
    if (t < 0) t = 0;
    if (t > 255) t = 255;
    return lerp255(fx->ink, fx->ink2, t);
}

static void paint_ink(const glyph_t *g, int x, int y, int scale, const dg_text_fx *fx, int index, int n,
                      int origin_x, int ink_w, int ink_h) {
    if (!g->rows) return;
    int alpha = fx->alpha;
    int solid = !fx->rainbow && fx->grad != 1 && fx->grad != 2;
    uint32_t one = solid ? fx_color(fx, index, n, 0, 0, ink_w, ink_h) : 0;
    for (int r = g->r0; r < g->r1; r++)
        for (int k = 0; k < g->w; k++) {
            if (!glyph_bit(g, r, k)) continue;
            if (solid && alpha >= 255) {
                gfx_rect(x + k * scale, y + r * scale, scale, scale, one, 255, DG_BLEND_ALPHA);
                continue;
            }
            for (int sy = 0; sy < scale; sy++)
                for (int sx = 0; sx < scale; sx++) {
                    int px = x + k * scale + sx, py = y + r * scale + sy;
                    uint32_t col = solid ? one : fx_color(fx, index, n, px - origin_x, py - y, ink_w, ink_h);
                    gfx_pset(px, py, col, alpha, DG_BLEND_ALPHA);
                }
        }
}

// Schatten, Umriss und Tinte. Die Metrik (wie weit die Pixel über den Anker ragen)
// rechnet dg_ui.lua; hier wird nur gemalt, und zwar so, dass der Standard
// (grow 1, Schatten 0/+1, deckend, eine Farbe) dieselben Pixel wie gfx.otext setzt.
void gfx_text_fx(const char *s, int x, int y, const dg_text_fx *fx) {
    if (dg_font_on()) { dg_font_text_fx(s, x, y, fx); return; }  // E3: weiche Schrift
    if (!s || !*s || !fx || fx->alpha == 0) return;
    int scale = fx->scale < 1 ? 1 : fx->scale > 16 ? 16 : fx->scale;
    int grow = fx->grow < 0 ? 0 : fx->grow > 8 ? 8 : fx->grow;
    int wave = fx->wave < 0 ? 0 : fx->wave > 4 * DG_HD ? 4 * DG_HD : fx->wave;
    int shx = fx->shadow_on ? fx->shx : 0;
    int shy = fx->shadow_on ? fx->shy : 0;
    if (shx < -16) shx = -16;
    if (shx > 16) shx = 16;
    if (shy < -16) shy = -16;
    if (shy > 16) shy = 16;
    int alpha = fx->alpha < 0 ? 0 : fx->alpha > 255 ? 255 : fx->alpha;
    if (alpha == 0) return;

    int n = 0, n_draw = fx->reveal, adv_all = 0, adv_draw = 0;
    for (const unsigned char *p = (const unsigned char *)s; *p && n < 4096;) {
        glyph_t g = next_glyph(&p);
        adv_all += g.adv;
        n++;
        if (n_draw < 0 || n <= n_draw) adv_draw = adv_all;
    }
    if (n_draw < 0 || n_draw > n) n_draw = n;
    if (n_draw <= 0) return;
    int ink_w = (adv_all - 1) * scale;
    int ink_h = 7 * scale;
    int extra_l = grow + (shx < 0 ? -shx : 0);
    int extra_r = grow + (shx > 0 ? shx : 0);
    int extra_t = grow + (shy < 0 ? -shy : 0) + wave;
    int extra_b = grow + (shy > 0 ? shy : 0) + wave;
    int box_x0 = x - extra_l;
    int box_y0 = y - extra_t;
    int box_x1 = x + (adv_draw - 1) * scale + extra_r;
    int box_y1 = y + ink_h + extra_b;

    dg_text_fx inkfx = *fx;
    inkfx.scale = scale;
    inkfx.alpha = alpha;

    for (int pass = 0; pass < 3; pass++) {
        int is_shadow = pass == 0, is_outline = pass == 1;
        if (is_shadow && !fx->shadow_on) continue;
        if (is_outline && grow <= 0) continue;
        int use_grow = is_shadow || is_outline ? grow : 0;
        int ox = is_shadow ? shx : 0, oy = is_shadow ? shy : 0;
        // Auch grow 0 (reine Tinten-Silhouette) muss bei Transparenz einmalig gemischt werden.
        // Die Tinte selbst mischt gfx_pset; die Maske wäre dort leer und würde sonst
        // die Umrissfarbe noch einmal über das schon gezeichnete Bild legen.
        int soft = alpha < 255 && pass < 2;
        if (soft) cover_use(box_x0, box_y0, box_x1, box_y1);
        const unsigned char *p = (const unsigned char *)s;
        int pen = x;
        for (int i = 0; i < n_draw && *p; i++) {
            glyph_t g = next_glyph(&p);
            int gy = y + wave_of(i, fx->phase, wave) + oy;
            int gx = pen + ox;
            if (pass < 2) {
                uint32_t col = is_shadow ? fx->shadow : fx->outline;
                if (soft) stamp_glyph(&g, gx, gy, scale, use_grow);
                else glyph_block(&g, gx, gy, col, scale, use_grow);
            } else {
                paint_ink(&g, gx, gy, scale, &inkfx, i, n, x, ink_w, ink_h);
            }
            pen += g.adv * scale;
        }
        if (soft) cover_flush(is_shadow ? fx->shadow : fx->outline, alpha);
    }
}

// Summe der Vorschübe ohne die Lücke nach der letzten Glyphe: lateinisch n*6-1, eine
// CJK-Glyphe aus einem Sprachpaket zählt 8. ui.* in dg_ui.lua misst ausschließlich hiermit;
// Umriss ±1 und Zeilenhöhe 7*Stufe+3 stehen dort, nicht hier.
int gfx_text_width(const char *s) {
    if (dg_font_on()) return dg_font_width(s, 1);  // E3: weiche Schrift
    const unsigned char *p = (const unsigned char *)s;
    int w = 0;
    while (*p) w += next_glyph(&p).adv;
    return w ? w - 1 : 0;
}

int gfx_text_width_s(const char *s, int scale) {
    if (scale < 1) scale = 1;
    if (dg_font_on()) return dg_font_width(s, scale);
    return gfx_text_width(s) * scale;
}

// =============================================================================================================
// Weiche Schrift (Paket E3) – Zeichenweg für dg_font.c. Die Text-Funktionen oben springen mit einer Zeile
// „if (dg_font_on()) …“ nach dg_font.c, sobald das Spiel einen Glyphen-Atlas geladen hat (gfx.font, Opt-in über
// game.json "font": "smooth"). dg_font.c zeichnet jede Glyphe in jedem Durchgang (Schatten, Umriss, Schrift) mit
// genau einem gfx_blit_sub-Aufruf. Für den GPU-Weg (E1): diese Aufrufe als Quads aufzeichnen (Textur =
// dg_font_atlas(), Shader-Formel in dg_gfx.h). cover = true (nur halbtransparente Umrisse/Schatten) sammelt in
// dg_cover und mischt mit gfx_cover_flush einmal – auf der GPU genügt dafür ein normales Quad mit Deckkraft.
// Ohne geladenen Atlas wird hier nichts aufgerufen: alle anderen Spiele bleiben bitgleich.
// =============================================================================================================
static inline int sub_dist_cov(float val, float dscale, float grow) {
    float c = (val - 128.0f) * dscale + grow + 0.5f;
    if (c <= 0.0f) return 0;
    if (c >= 1.0f) return 255;
    return (int)(c * 255.0f + 0.5f);
}

void gfx_blit_sub(const dg_image *img, int sx, int sy, int sw, int sh, float dx, float dy, float dw, float dh,
                  const dg_sub_opt *o) {
    if (!img || !img->px || !o || sw <= 0 || sh <= 0 || !(dw > 0.0f) || !(dh > 0.0f)) return;
    if (sx < 0 || sy < 0 || sx + sw > img->w || sy + sh > img->h) return;
    if (g2d_rec) { g2d_sub(img, sx, sy, sw, sh, dx, dy, dw, dh, o); return; }   // GPU-2D (E1): ein Viereck je Aufruf
    int ga = clampi(o->alpha, 0, 255);
    if (!ga) return;
    if (!(dx > -100000.0f && dx < 100000.0f && dy > -100000.0f && dy < 100000.0f)) return;
    int ox0 = (int)floorf(dx), oy0 = (int)floorf(dy);
    int x0 = ox0, y0 = oy0, x1 = (int)ceilf(dx + dw), y1 = (int)ceilf(dy + dh);
    int cx0 = 0, cy0 = 0, cx1 = dg_w, cy1 = dg_h;
    if (o->cover) { cx0 = cov_x0; cy0 = cov_y0; cx1 = cov_x1; cy1 = cov_y1; }
    if (x0 < cx0) x0 = cx0;
    if (y0 < cy0) y0 = cy0;
    if (x1 > cx1) x1 = cx1;
    if (y1 > cy1) y1 = cy1;
    if (x0 >= x1 || y0 >= y1) return;
    const bool exact = dw == (float)sw && dh == (float)sh && dx == (float)ox0 && dy == (float)oy0;
    const bool dist = o->chan == DG_SUB_DIST;
    const float kx = (float)sw / dw, ky = (float)sh / dh;  // Atlaspixel je Zielpixel
    const float dscale = dist ? (dw / (float)sw) / (o->dist > 0.0f ? o->dist : 12.0f) : 0.0f;  // Zielpixel je Stufe
    const int chs = dist ? 24 : 16;                        // Kanal: Alpha (Distanz) bzw. Rot (Deckung)
    const uint32_t rgb = o->rgb & 0xFFFFFF;
    for (int y = y0; y < y1; y++) {
        uint32_t *row = dg_fb + (size_t)y * dg_w;
        uint8_t *mrow = dg_cover + (size_t)y * dg_w;
        int vi;
        float fv = 0.0f;
        if (exact) vi = y - oy0;
        else {
            float v = ((float)y + 0.5f - dy) * ky - 0.5f;
            vi = (int)floorf(v);
            fv = v - (float)vi;
        }
        for (int x = x0; x < x1; x++) {
            int c;
            if (exact) {
                int code = (int)(img->px[(size_t)(sy + vi) * img->w + sx + (x - ox0)] >> chs & 255);
                c = dist ? sub_dist_cov((float)code, dscale, o->grow) : code;
            } else {
                float u = ((float)x + 0.5f - dx) * kx - 0.5f;
                int ui = (int)floorf(u);
                float fu = u - (float)ui;
                int u0 = clampi(ui, 0, sw - 1), u1 = clampi(ui + 1, 0, sw - 1);
                int v0 = clampi(vi, 0, sh - 1), v1 = clampi(vi + 1, 0, sh - 1);
                const uint32_t *r0 = img->px + (size_t)(sy + v0) * img->w + sx;
                const uint32_t *r1 = img->px + (size_t)(sy + v1) * img->w + sx;
                float a00 = (float)(r0[u0] >> chs & 255), a01 = (float)(r0[u1] >> chs & 255);
                float a10 = (float)(r1[u0] >> chs & 255), a11 = (float)(r1[u1] >> chs & 255);
                float top = a00 + (a01 - a00) * fu, bot = a10 + (a11 - a10) * fu;
                float val = top + (bot - top) * fv;
                c = dist ? sub_dist_cov(val, dscale, o->grow) : (int)(val + 0.5f);
            }
            if (c <= 0) continue;
            if (o->cover) {
                if (c > mrow[x]) mrow[x] = (uint8_t)c;
                continue;
            }
            int a = (c * ga + 127) / 255;
            a += a >> 7;
            uint32_t col = rgb;
            if (o->grad == 1 || o->grad == 2) {
                int pos = (o->grad == 1 ? x : y) - o->g0;
                int t = o->glen <= 1 ? 0 : pos * 255 / (o->glen - 1);
                col = lerp255(o->rgb, o->rgb2, t);
            }
            row[x] = a >= 256 ? col : blend_alpha(row[x], col, a);
        }
    }
}

// --- Bilder -----------------------------------------------------------------
bool gfx_load_png(const char *path, dg_image *out) {
    int w, h, n;
    unsigned char *data = stbi_load(path, &w, &h, &n, 4);
    if (!data) return false;
    // Größen-Limit gegen Speicher-Bomben: je Seite 8192 (Kartenbilder großer Level: 1 Pixel je Zelle), höchstens
    // 16 Mio. Pixel (64 MB) je Bild
    if (w <= 0 || h <= 0 || w > 8192 || h > 8192 || (int64_t)w * h > 16 * 1024 * 1024) { stbi_image_free(data); return false; }
    uint32_t *px = malloc((size_t)w * h * 4);
    if (!px) { stbi_image_free(data); return false; }
    for (int i = 0; i < w * h; i++) {
        const unsigned char *p = data + i * 4;
        px[i] = (uint32_t)p[3] << 24 | (uint32_t)p[0] << 16 | (uint32_t)p[1] << 8 | p[2];
    }
    stbi_image_free(data);
    out->w = w; out->h = h; out->px = px; out->k = 1;
    return true;
}

void gfx_free_image(dg_image *img) {
    if (img->px) g2d_image_forget(img->px);   // GPU-2D: Textur verwerfen (sonst wirkungslos)
    free(img->px);
    img->px = NULL;
    img->w = img->h = img->k = 0;
}

// --- Ausgabe ----------------------------------------------------------------
void gfx_present_32(uint32_t *dst, int dst_w, int dst_h, int pitch, int scale) {
    if (scale < 1 || dg_w * scale > dst_w || dg_h * scale > dst_h) scale = dst_w / dg_w < dst_h / dg_h ? dst_w / dg_w : dst_h / dg_h;
    if (scale < 1) scale = 1;
    int ow = dg_w * scale, oh = dg_h * scale;
    if (ow > dst_w || oh > dst_h) return;
    int ox = (dst_w - ow) / 2, oy = (dst_h - oh) / 2;
    for (int y = 0; y < dg_h; y++) {
        const uint32_t *src = dg_fb_main + y * dg_w;
        uint32_t *row = dst + (oy + y * scale) * pitch + ox;
        if (scale == 2) {
            for (int x = 0; x < dg_w; x++) { uint32_t c = src[x] | 0xFF000000u; row[2 * x] = c; row[2 * x + 1] = c; }
        } else {
            for (int x = 0; x < dg_w; x++) {
                uint32_t c = src[x] | 0xFF000000u;
                for (int k = 0; k < scale; k++) row[x * scale + k] = c;
            }
        }
        for (int k = 1; k < scale; k++) memcpy(row + k * pitch, row, (size_t)ow * 4);
    }
}

// --- Formen -------------------------------------------------------------------
static inline void plot(int x, int y, uint32_t rgb, int a, dg_blend mode) {
    if ((unsigned)x >= dg_w || (unsigned)y >= dg_h) return;
    uint32_t *p = dg_fb + y * dg_w + x;
    *p = (a >= 256 && mode == DG_BLEND_ALPHA) ? (rgb & 0xFFFFFF) : blend_px(*p, rgb, a, mode);
}

static inline int alpha256(int alpha) {
    int a = clampi(alpha, 0, 255);
    return a + (a >> 7);
}

void gfx_pset(int x, int y, uint32_t rgb, int alpha, dg_blend mode) {
    if (g2d_rec) { g2d_rect((float)x, (float)y, 1, 1, rgb, alpha, mode); return; }
    plot(x, y, rgb, alpha256(alpha), mode);
}

void gfx_line(int x0, int y0, int x1, int y1, uint32_t rgb, int alpha, dg_blend mode) {
    if (g2d_rec) { g2d_line((float)x0, (float)y0, (float)x1, (float)y1, 1, rgb, alpha, mode); return; }
    int a = alpha256(alpha);
    int dx = abs(x1 - x0), sx = x0 < x1 ? 1 : -1, dy = -abs(y1 - y0), sy = y0 < y1 ? 1 : -1, err = dx + dy;
    for (int guard = 0; guard < 4096; guard++) {
        plot(x0, y0, rgb, a, mode);
        if (x0 == x1 && y0 == y1) break;
        int e2 = 2 * err;
        if (e2 >= dy) { err += dy; x0 += sx; }
        if (e2 <= dx) { err += dx; y0 += sy; }
    }
}

void gfx_line_k(int x0, int y0, int x1, int y1, uint32_t rgb, int alpha, dg_blend mode, int k) {
    if (k <= 1) { gfx_line(x0, y0, x1, y1, rgb, alpha, mode); return; }
    if (g2d_rec) { g2d_line((float)x0, (float)y0, (float)x1, (float)y1, (float)k, rgb, alpha, mode); return; }
    int a = alpha256(alpha);
    int dx = abs(x1 - x0), sx = x0 < x1 ? 1 : -1, dy = -abs(y1 - y0), sy = y0 < y1 ? 1 : -1, err = dx + dy;
    bool flat = dx >= -dy;  // je Schritt k Pixel quer zur Hauptrichtung: keine Doppelmischung bei Deckkraft < 255
    for (int guard = 0; guard < 4096 * DG_HD; guard++) {
        for (int i = 0; i < k; i++) plot(flat ? x0 : x0 + i, flat ? y0 + i : y0, rgb, a, mode);
        if (x0 == x1 && y0 == y1) break;
        int e2 = 2 * err;
        if (e2 >= dy) { err += dy; x0 += sx; }
        if (e2 <= dx) { err += dx; y0 += sy; }
    }
    // Endstück: der Endpunkt deckt sein ganzes logisches Pixel (wie bei k = 1 das eine Pixel)
    for (int j = 1; j < k; j++)
        for (int i = 0; i < k; i++) plot(flat ? x1 + j : x1 + i, flat ? y1 + i : y1 + j, rgb, a, mode);
}

static void hspan(int x0, int x1, int y, uint32_t rgb, int a, dg_blend mode) {
    if ((unsigned)y >= dg_h) return;
    x0 = clampi(x0, 0, dg_w); x1 = clampi(x1, 0, dg_w);
    uint32_t *row = dg_fb + y * dg_w;
    if (a >= 256 && mode == DG_BLEND_ALPHA) { for (int x = x0; x < x1; x++) row[x] = rgb & 0xFFFFFF; return; }
    if (mode == DG_BLEND_ALPHA) { for (int x = x0; x < x1; x++) row[x] = blend_alpha(row[x], rgb, a); return; }
    for (int x = x0; x < x1; x++) row[x] = blend_px(row[x], rgb, a, mode);
}

void gfx_circfill(int cx, int cy, int r, uint32_t rgb, int alpha, dg_blend mode) {
    if (r < 0) return;
    if (r > 4096) r = 4096;  // größer ist ohnehin bildschirmfüllend; schützt vor Überlauf/Endlosschleife
    if (g2d_rec) { g2d_disc(cx + 0.5f, cy + 0.5f, r + 0.5f, rgb, alpha, mode); return; }
    int a = alpha256(alpha);
    for (int dy = -r; dy <= r; dy++) {
        int w = (int)sqrtf((float)(r * r - dy * dy) + 0.25f);
        hspan(cx - w, cx + w + 1, cy + dy, rgb, a, mode);
    }
}

void gfx_circ(int cx, int cy, int r, uint32_t rgb, int alpha, dg_blend mode) {
    if (r < 0 || r > 4096) return;
    if (g2d_rec) { g2d_ring(cx + 0.5f, cy + 0.5f, (float)r, 1, rgb, alpha, mode); return; }
    int a = alpha256(alpha), x = r, y = 0, err = 1 - r;
    while (x >= y) {  // Mittelpunkt-Algorithmus; doppelte Punkte überspringen (wichtig für add-Blend)
        int pts[8][2] = {{x, y}, {y, x}, {-y, x}, {-x, y}, {-x, -y}, {-y, -x}, {y, -x}, {x, -y}};
        for (int i = 0; i < 8; i++) {
            bool dup = false;
            for (int j = 0; j < i; j++) dup |= pts[j][0] == pts[i][0] && pts[j][1] == pts[i][1];
            if (!dup) plot(cx + pts[i][0], cy + pts[i][1], rgb, a, mode);
        }
        y++;
        if (err < 0) err += 2 * y + 1;
        else { x--; err += 2 * (y - x) + 1; }
    }
}

void gfx_poly(const int *xy, int n, uint32_t rgb, int alpha, dg_blend mode) {
    if (n < 3 || n > 64) return;
    if (g2d_rec) { g2d_poly(xy, n, rgb, alpha, mode); return; }
    int a = alpha256(alpha), ymin = dg_h, ymax = -1;
    for (int i = 0; i < n; i++) {
        int y = xy[2 * i + 1];
        if (y < ymin) ymin = y;
        if (y > ymax) ymax = y;
    }
    ymin = clampi(ymin, 0, dg_h - 1); ymax = clampi(ymax, 0, dg_h - 1);
    int xs[64];
    for (int y = ymin; y <= ymax; y++) {
        int k = 0;
        float fy = y + 0.5f;
        for (int i = 0, j = n - 1; i < n; j = i++) {
            float yi = (float)xy[2 * i + 1], yj = (float)xy[2 * j + 1];
            if ((yi <= fy && yj > fy) || (yj <= fy && yi > fy)) {
                float t = (fy - yi) / (yj - yi);
                xs[k++] = (int)(xy[2 * i] + t * (xy[2 * j] - xy[2 * i]) + 0.5f);
            }
        }
        for (int i = 1; i < k; i++)  // Einfügesortierung (k ist klein)
            for (int j = i; j > 0 && xs[j - 1] > xs[j]; j--) { int t = xs[j]; xs[j] = xs[j - 1]; xs[j - 1] = t; }
        for (int i = 0; i + 1 < k; i += 2) hspan(xs[i], xs[i + 1], y, rgb, a, mode);
    }
}

void gfx_orb(int cx, int cy, int r, uint32_t rgb, uint32_t rim, int bright) {
    if (r <= 0) return;
    if (r > 4096) r = 4096;
    if (g2d_rec) { g2d_orb(cx, cy, r, rgb, rim, bright); return; }
    const float lx = -0.48f, ly = -0.58f, lz = 0.66f;  // Lichtrichtung (normiert)
    float cr = ((rgb >> 16) & 255) / 255.f, cg = ((rgb >> 8) & 255) / 255.f, cb = (rgb & 255) / 255.f;
    float rr = ((rim >> 16) & 255) / 255.f, rg = ((rim >> 8) & 255) / 255.f, rb = (rim & 255) / 255.f;
    float lum = clampi(bright, 0, 255) / 255.f, inv = 1.0f / r;
    int y0 = clampi(cy - r, 0, dg_h), y1 = clampi(cy + r + 1, 0, dg_h);
    int x0 = clampi(cx - r, 0, dg_w), x1 = clampi(cx + r + 1, 0, dg_w);
    for (int y = y0; y < y1; y++) {
        float ny = (y - cy + 0.5f) * inv;
        uint32_t *row = dg_fb + y * dg_w;
        for (int x = x0; x < x1; x++) {
            float nx = (x - cx + 0.5f) * inv, d2 = nx * nx + ny * ny;
            if (d2 >= 1.0f) continue;
            float nz = sqrtf(1.0f - d2);
            float dif = nx * lx + ny * ly + nz * lz;
            if (dif < 0) dif = 0;
            float spec = dif * dif; spec *= spec; spec *= spec; spec *= spec;  // ~dif^16
            float rimf = 1.0f - nz; rimf = rimf * rimf * rimf;
            float shade = (0.14f + 0.86f * dif) * lum;
            float o_r = cr * shade + rr * rimf * 1.4f + spec * 0.55f * lum;
            float o_g = cg * shade + rg * rimf * 1.4f + spec * 0.55f * lum;
            float o_b = cb * shade + rb * rimf * 1.4f + spec * 0.55f * lum;
            float edge = (1.0f - d2) * r * 0.5f;  // weiche Kante gegen den Hintergrund
            int a = edge >= 1.0f ? 256 : (int)(edge * 256);
            uint32_t col = (uint32_t)(clampi((int)(o_r * 255), 0, 255) << 16 | clampi((int)(o_g * 255), 0, 255) << 8 |
                                      clampi((int)(o_b * 255), 0, 255));
            row[x] = a >= 256 ? col : blend_px(row[x], col, a, DG_BLEND_ALPHA);
        }
    }
}
