// dgcore – t3d: echte 3D-Welt auf der GPU (28.10.2026, Kurvenkart „echte 3D-Strecken“; gemeinsam für alle Spiele).
//
// Wozu: Polygon-Welten (Straßenband mit Höhen und Überhöhung, Gelände, Tunnel, Brücken, Wasser) mit Tiefenpuffer, dazu
// herzige Pixel-Billboards (Karts mit Blickwinkeln, Deko, Items) und die g3d-Modelle (Item-Boxen, Möhren, Tunnel) – alles in
// EINEM GPU-Pass mitten im GPU-2D-Befehlsstrom (dg_g2d.h, g2d_pass): HUD, Schrift und Post-Effekte laufen davor/danach wie
// gewohnt, zurückgelesen wird nie. Nur mit GL-Kontext UND aktivem GPU-2D-Weg (game.json "render": {"gpu2d": true}) –
// t3d.ok() sagt es; sonst (Miyoo, Web, CPU) zeichnet das Spiel wie bisher (m7/vox) und alle t3d-Aufrufe sind wirkungslos.
//
// Welt: x, y wie die Karte (y nach unten), z oben – dieselben Einheiten wie das Spiel. Kamera: Position, Gierwinkel
// (0 = +x, + = zu +y, wie atan2(dy, dx)), Neigung (Radiant, + = nach unten), waagerechtes Blickfeld wie m7/vox.
//
// Lua-API (t3d.*), Doku: docs/engine/T3D.md
//   t3d.ok() -> bool
//   t3d.texture(seite, bild [, {repeat=true, smooth=false, mips=true}]) -> breite, höhe (logische Texel; @2x wird genutzt)
//   t3d.light{sun={x,y,z}, ambient=0.62, diffuse=0.48}        Licht (wird beim Hochladen in die Ecken gerechnet; Modelle live)
//   t3d.mesh(id, {pos={x,y,z,…}, idx={…} (1-basiert, Dreiecke), uv={u,v,…} (Texel der Seite), col={0xRRGGBB,…}|nil,
//                 tex=seite, alpha=1, cut=0, scroll={du,dv} (Texel je Tick), lit=true, fog=true, chunk=384}) -> dreiecke
//   t3d.grid(id, {x0, y0, nx, ny, cell, z={…} (nx·ny, zeilenweise), col={…}|nil, tex=, us=1, vs=1, uo=0, vo=0, chunk=16,
//                 lit=true}) -> dreiecke                          Höhenfeld (Gelände), in Blöcken für das Ausblenden
//   t3d.clear([id])                                              Netze verwerfen (ohne id: alle)
//   t3d.sprite(bild, x, y, z, höhe [, {pivot=, flip=, alpha=255, tint=, tintamt=, blend="add", bright=, shadow=r, sa=}])
//   t3d.shadow(x, y, z, r [, alpha=110])                          weiche Scheibe am Boden
//   t3d.lamp(x, y, z, r [, farbe=0xffd8a0, menge=1])              Punktlicht (höchstens 8 je Bild, je Ecke gerechnet)
//   t3d.render{x, y, z, yaw, pitch=0, roll=0, fov=1.2, near=0.5, far=1500, fog=, fogstart=, fogend=, fogmax=1,
//              sky=, skyrep=2, skyoff=0, sky2=, sky2rep=3, sky2off=0, skytop=, haze=0, ground=farbe, time=tick,
//              groups={von, bis}} -> ms                         zeichnet alles Angemeldete (Billboards, g3d.draw, Lampen)
//   t3d.project(x, y, z) -> sx, sy, pixel_je_einheit, tiefe       (Lua-Pixel, Kamera des letzten render; nil = dahinter)
//   t3d.stats() -> dreiecke, blöcke, billboards, modelle
#include <math.h>
#include <stdlib.h>
#include <string.h>

#include "dg_mods.h"
#include "dg_g2d.h"
#include "dg_g3d.h"
#include "dg_gpu.h"
#include "../third_party/lua-5.4.9/src/lauxlib.h"

#define T3_TEX 64
#define T3_GROUPS 256
#define T3_SNAPS 4
#define T3_MAXSPR 4096
#define T3_MAXLAMP 8
#define T3_MAXINST 512
#define T3_SKYTEX 8

typedef struct { float x, y, z, u, v; uint8_t c[4], t[4]; int8_t n[4]; } t3v;   // 32 Byte

typedef struct { GLuint tex; int w, h; float lw, lh; } t3tex;
typedef struct { uint32_t first, count, first1, count1; float bb[6]; } t3chunk;   // 1: grobe Stufe (jede 2. Ecke), count1 = 0: keine
typedef struct {
    GLuint vao, vbo, ibo;
    t3chunk *ch; int nch;
    int tex;
    float alpha, cut, scroll[2];
    bool fog, used, blend, lamps;   // blend: durchsichtig gemischt (Kanten), lamps: Punktlichter wirken
    int tris;
} t3group;

// g3d-Modell auf der GPU (Flächen nach Texturseite sortiert)
typedef struct { int page; uint32_t first, count; } t3range;
typedef struct { GLuint vao, vbo, ibo; t3range r[16]; int nr; unsigned serial; bool ok; } t3model;

typedef struct { GLuint tex; uint32_t first, count; uint8_t blend; float depth; } t3draw;   // blend: 0 Schnitt, 1 Alpha, 2 Add
typedef struct { int mesh; float m[16]; float mul[4], tint[4]; bool blend, lit; } t3inst;

typedef struct {
    bool used;
    float vp[16], eye[3], fog[4], fogk[2], amb[2], sun[3], time;
    uint32_t clear;
    int g0, g1;
    // sichtbare Blöcke je Gruppe: Liste von (Gruppe, Block)
    int *vis; int nvis, cvis;
    float *vd; int cvd;          // Abstand je sichtbarem Block (vorn nach hinten sortiert: früher Tiefentest)
    // dynamische Ecken (Himmel, Schatten, Billboards)
    t3v *v; int nv, cv;
    t3draw *d; int nd, cd;
    int sky0, nsky;              // Himmel: Draws [sky0, sky0 + nsky) (NDC)
    int shd0, nshd;              // Schatten
    int spr0, nspr;              // Billboards (geschnitten zuerst, dann durchsichtig nach Tiefe)
    t3inst *in; int nin;
    float lp[T3_MAXLAMP][4], lc[T3_MAXLAMP][4]; int nl;
    int tris, chunks;
} t3snap;

typedef struct { const dg_image *img; float x, y, z, h, piv; float alpha; uint32_t tint; int tintamt; uint8_t blend; bool flip, bright; } t3spr;

static struct {
    bool tried, ok;
    GLuint prog, white, disc, dvao, dvbo[3], qibo;
    GLint u_vp, u_m, u_eye, u_fog, u_fogk, u_scroll, u_light, u_amb, u_mul, u_tint, u_nl, u_lp, u_lc, u_tex, u_cut;
    int dyn_i; size_t dyn_cap[3];
    t3tex tex[T3_TEX];
    t3group grp[T3_GROUPS];
    t3model mdl[G3D_MAX_MESH];
    struct { const dg_image *img; GLuint tex; } sky[T3_SKYTEX];
    t3snap snap[T3_SNAPS]; int si;
    float sun[3], amb, dif;
    // Anmeldungen bis zum nächsten render
    t3spr *spr; int nspr;
    // feste Deko (t3d.props): einmal angemeldet, Auswahl je Bild in C (Sichtweite, vor der Kamera)
    t3spr *prop; float *prop_sh; int nprop;
    struct { float x, y, z, r, a; } shd[1024]; int nshd;
    float lp[T3_MAXLAMP][4], lc[T3_MAXLAMP][4]; int nl;
    // letzte Kamera (t3d.project)
    bool cam_ok; float cam_vp[16], cam_r[3], cam_u[3], cam_f[3], cam_eye[3], cam_focal;
    int st_tris, st_chunks, st_spr, st_inst;
} T = {.sun = {-0.35f, -0.45f, 0.82f}, .amb = 0.62f, .dif = 0.48f};

static inline float clampf(float v, float lo, float hi) { return v < lo ? lo : v > hi ? hi : v; }
static inline int clampi(int v, int lo, int hi) { return v < lo ? lo : v > hi ? hi : v; }

// --- Shader ---------------------------------------------------------------------------------------------------------------
// Ecken: Farbe (Licht schon eingerechnet), Tönung (rgb + Menge), Normale (0 = ohne Licht; w: 1 = beidseitig, −1 = ohne Nebel).
// Texturen vormultipliziert; Ausgabe vormultipliziert (Blend ONE, 1 − SRC_ALPHA wie dg_g2d).
static const char *VS =
    "in vec3 a_pos;\n"
    "in vec2 a_uv;\n"
    "in vec4 a_col;\n"
    "in vec4 a_tint;\n"
    "in vec4 a_nrm;\n"
    "uniform mat4 u_vp;\n"
    "uniform mat4 u_m;\n"
    "uniform vec3 u_eye;\n"
    "uniform vec4 u_fog;\n"
    "uniform vec2 u_fogk;\n"
    "uniform vec2 u_scroll;\n"
    "uniform vec4 u_light;\n"
    "uniform vec2 u_amb;\n"
    "uniform vec4 u_mul;\n"
    "uniform vec4 u_tint;\n"
    "uniform int u_nl;\n"
    "uniform vec4 u_lp[8];\n"
    "uniform vec4 u_lc[8];\n"
    "out vec2 v_uv;\n"
    "out vec4 v_col;\n"
    "out vec4 v_tint;\n"
    "out float v_fog;\n"
    "void main() {\n"
    "  vec4 w = u_m * vec4(a_pos, 1.0);\n"
    "  gl_Position = u_vp * w;\n"
    "  vec3 c = a_col.rgb * u_mul.rgb;\n"
    "  if (u_light.w > 0.5) {\n"
    "    vec3 n = mat3(u_m) * a_nrm.xyz;\n"
    "    float l = length(n);\n"
    "    if (l > 0.01) {\n"
    "      float d = dot(n / l, u_light.xyz);\n"
    "      c *= a_nrm.w > 0.5 ? u_amb.x * 0.62 : u_amb.x + u_amb.y * max(d, 0.0);\n"
    "    }\n"
    "  }\n"
    "  for (int i = 0; i < 8; i++) {\n"
    "    if (i >= u_nl) break;\n"
    "    vec3 dv = w.xyz - u_lp[i].xyz;\n"
    "    float q = max(0.0, 1.0 - dot(dv, dv) * u_lp[i].w);\n"
    "    c += u_lc[i].rgb * (q * q * u_lc[i].a);\n"
    "  }\n"
    "  v_col = vec4(c, a_col.a * u_mul.a);\n"
    "  v_tint = u_tint.a > 0.0 ? u_tint : a_tint;\n"
    "  v_uv = a_uv + u_scroll;\n"
    "  float fd = distance(w.xyz, u_eye);\n"
    "  v_fog = a_nrm.w < -0.5 ? 0.0 : clamp((fd - u_fogk.x) * u_fogk.y, 0.0, 1.0) * u_fog.a;\n"
    "}\n";
static const char *FS =
    "in highp vec2 v_uv;\n"
    "in mediump vec4 v_col;\n"
    "in mediump vec4 v_tint;\n"
    "in mediump float v_fog;\n"
    "uniform sampler2D u_tex;\n"
    "uniform vec4 u_fog;\n"
    "out vec4 o;\n"
    "void main() {\n"
    "  mediump vec4 t = texture(u_tex, v_uv);\n"
    "  mediump vec3 c = t.rgb * min(v_col.rgb, vec3(2.0));\n"
    "  c = mix(c, v_tint.rgb * t.a, v_tint.a);\n"
    "  c = mix(c, u_fog.rgb * t.a, v_fog);\n"
    "  o = vec4(c, t.a) * v_col.a;\n"
    "}\n";

static bool gl_setup(void) {
    if (T.tried) return T.ok;
    T.tried = true;
    if (!dg_gpu_on()) return false;
    static const char *const attrs[] = {"a_pos", "a_uv", "a_col", "a_tint", "a_nrm", NULL};
    dg_gpu_defines("");
    T.prog = dg_gpu_program("t3d", VS, FS, attrs);
    if (!T.prog) { dg_log("t3d: Shader fehlen – 3D-Welt bleibt aus"); return false; }
#define U(n) T.n = dg_gl.glGetUniformLocation(T.prog, #n)
    U(u_vp); U(u_m); U(u_eye); U(u_fog); U(u_fogk); U(u_scroll); U(u_light); U(u_amb); U(u_mul); U(u_tint); U(u_nl);
    U(u_lp); U(u_lc); U(u_tex);
#undef U
    // weiße 1×1-Textur (Flächen ohne Bild) und weiche Schattenscheibe 32×32 (vormultipliziert: schwarz mit Deckung)
    static const uint32_t white = 0xFFFFFFFFu;
    dg_gl.glGenTextures(1, &T.white);
    dg_gl.glBindTexture(GL_TEXTURE_2D, T.white);
    dg_gl.glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
    dg_gl.glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);
    dg_gl.glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, 1, 1, 0, GL_RGBA, GL_UNSIGNED_BYTE, &white);
    dg_gl.glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    dg_gl.glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    uint8_t disc[32 * 32 * 4];
    for (int y = 0; y < 32; y++)
        for (int x = 0; x < 32; x++) {
            float dx = (x + 0.5f) / 16.0f - 1, dy = (y + 0.5f) / 16.0f - 1, d = sqrtf(dx * dx + dy * dy);
            float a = d >= 1 ? 0 : (d < 0.55f ? 1 : 1 - (d - 0.55f) / 0.45f);
            uint8_t *p = &disc[4 * (y * 32 + x)];
            p[0] = p[1] = p[2] = 0; p[3] = (uint8_t)(a * a * (3 - 2 * a) * 255 + 0.5f);
        }
    dg_gl.glGenTextures(1, &T.disc);
    dg_gl.glBindTexture(GL_TEXTURE_2D, T.disc);
    dg_gl.glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, 32, 32, 0, GL_RGBA, GL_UNSIGNED_BYTE, disc);
    dg_gl.glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    dg_gl.glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    dg_gl.glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    dg_gl.glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    // dynamische Ecken (drei Puffer im Wechsel) und feste Viereck-Indizes
    dg_gl.glGenVertexArrays(1, &T.dvao);
    dg_gl.glGenBuffers(3, T.dvbo);
    dg_gl.glGenBuffers(1, &T.qibo);
    uint32_t *qi = malloc(sizeof(uint32_t) * 6 * T3_MAXSPR * 2);
    if (!qi) return false;
    for (uint32_t q = 0; q < T3_MAXSPR * 2; q++) {
        uint32_t b = q * 4, *p = qi + q * 6;
        p[0] = b; p[1] = b + 1; p[2] = b + 2; p[3] = b; p[4] = b + 2; p[5] = b + 3;
    }
    dg_gl.glBindVertexArray(T.dvao);
    dg_gl.glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, T.qibo);
    dg_gl.glBufferData(GL_ELEMENT_ARRAY_BUFFER, (GLsizeiptr)(sizeof(uint32_t) * 6 * T3_MAXSPR * 2), qi, GL_STATIC_DRAW);
    dg_gl.glBindVertexArray(0);
    free(qi);
    T.ok = true;
    dg_log("t3d: bereit (3D-Welt auf der GPU)");
    return true;
}

// DG_T3D_SKIP (nur Messen, Bitmaske): 1 Gelände (Gruppen 1..9), 2 Straße & Rest (10..), 4 Billboards, 8 Schatten, 16 Lampen,
// 32 g3d-Modelle, 64 Himmel, 128 grobe Stufe aus (immer fein)
static int skip_mask(void) {
    static int v = -1;
    if (v < 0) { const char *e = getenv("DG_T3D_SKIP"); v = e && *e ? atoi(e) : 0; if (v) dg_log("t3d: DG_T3D_SKIP=%d (nur Messen)", v); }
    return v;
}

// DG_T3D=0: Notbremse (z. B. Treiberproblem) – t3d.ok() falsch, Spiele nutzen ihren bisherigen Renderer
static bool t3_env_off(void) {
    static int v = -1;
    if (v < 0) { const char *e = getenv("DG_T3D"); v = e && *e && atoi(e) == 0; if (v) dg_log("t3d: aus (DG_T3D=0)"); }
    return v == 1;
}
static bool t3_on(void) { return !t3_env_off() && dg_gpu_on() && g2d_enabled() && gl_setup(); }

static void attribs(void) {
    const GLsizei st = (GLsizei)sizeof(t3v);
    dg_gl.glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, st, (const void *)0);
    dg_gl.glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, st, (const void *)12);
    dg_gl.glVertexAttribPointer(2, 4, GL_UNSIGNED_BYTE, GL_TRUE, st, (const void *)20);
    dg_gl.glVertexAttribPointer(3, 4, GL_UNSIGNED_BYTE, GL_TRUE, st, (const void *)24);
    dg_gl.glVertexAttribPointer(4, 4, GL_BYTE, GL_TRUE, st, (const void *)28);
    for (GLuint i = 0; i < 5; i++) dg_gl.glEnableVertexAttribArray(i);
}

// --- Texturen -------------------------------------------------------------------------------------------------------------
// ARGB (gerades Alpha) -> RGBA vormultipliziert
static void to_rgba_pm(const uint32_t *src, int n, uint8_t *dst) {
    for (int i = 0; i < n; i++) {
        uint32_t c = src[i], a = c >> 24;
        dst[4 * i] = (uint8_t)(((c >> 16) & 255) * a / 255); dst[4 * i + 1] = (uint8_t)(((c >> 8) & 255) * a / 255);
        dst[4 * i + 2] = (uint8_t)((c & 255) * a / 255); dst[4 * i + 3] = (uint8_t)a;
    }
}

static GLuint upload(const dg_image *img, bool repeat, bool smooth, bool mips) {
    size_t n = (size_t)img->w * img->h;
    uint8_t *buf = malloc(n * 4);
    if (!buf) return 0;
    to_rgba_pm(img->px, (int)n, buf);
    GLuint t = 0;
    dg_gl.glGenTextures(1, &t);
    dg_gl.glBindTexture(GL_TEXTURE_2D, t);
    dg_gl.glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
    dg_gl.glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);
    dg_gl.glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, img->w, img->h, 0, GL_RGBA, GL_UNSIGNED_BYTE, buf);
    // Mips nur für Zweierpotenzen (GLES 3 kann auch andere, aber g2d_tex_mips halbiert ganzzahlig)
    bool pot = (img->w & (img->w - 1)) == 0 && (img->h & (img->h - 1)) == 0;
    if (mips && pot) g2d_tex_mips(img->w, img->h, buf);
    free(buf);
    // Pixel-Look: nah nächster Texel (scharf), fern Mip-Stufen (kein Flimmern) – nur auf Wunsch weich
    dg_gl.glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, smooth ? GL_LINEAR : GL_NEAREST);
    dg_gl.glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER,
                          mips && pot ? (smooth ? GL_LINEAR_MIPMAP_LINEAR : GL_NEAREST_MIPMAP_LINEAR) : (smooth ? GL_LINEAR : GL_NEAREST));
    GLint wr = repeat && pot ? GL_REPEAT : GL_CLAMP_TO_EDGE;
    dg_gl.glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, wr);
    dg_gl.glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, wr);
    if (mips && pot && dg_gpu_max_aniso() > 1)
        dg_gl.glTexParameterf(GL_TEXTURE_2D, GL_TEXTURE_MAX_ANISOTROPY_EXT, dg_gpu_max_aniso() < 4 ? dg_gpu_max_aniso() : 4);
    return t;
}

static GLuint sky_tex(const dg_image *img) {
    for (int i = 0; i < T3_SKYTEX; i++) if (T.sky[i].img == img && T.sky[i].tex) return T.sky[i].tex;
    int slot = 0;
    for (int i = 0; i < T3_SKYTEX; i++) if (!T.sky[i].tex) { slot = i; break; }
    if (T.sky[slot].tex) g2d_delete_texture_later(T.sky[slot].tex);
    T.sky[slot].img = img;
    T.sky[slot].tex = upload(img, true, false, false);
    return T.sky[slot].tex;
}

// --- Netze ----------------------------------------------------------------------------------------------------------------
static void group_free(t3group *g) {
    if (g->vao) dg_gl.glDeleteVertexArrays(1, &g->vao);
    if (g->vbo) dg_gl.glDeleteBuffers(1, &g->vbo);
    if (g->ibo) dg_gl.glDeleteBuffers(1, &g->ibo);
    free(g->ch);
    memset(g, 0, sizeof *g);
}

static void rgb8(uint8_t o[4], uint32_t c, float k, uint8_t a) {
    o[0] = (uint8_t)clampf(((c >> 16) & 255) * k, 0, 255); o[1] = (uint8_t)clampf(((c >> 8) & 255) * k, 0, 255);
    o[2] = (uint8_t)clampf((c & 255) * k, 0, 255); o[3] = a;
}

// Ecken-Normalen aus den Dreiecken (gemittelt) -> Licht in die Farbe rechnen
static void bake_light(t3v *v, int nv, const uint32_t *ix, int ni, const uint32_t *col, bool lit) {
    float *n = calloc((size_t)nv * 3, sizeof(float));
    if (lit && n)
        for (int i = 0; i + 2 < ni; i += 3) {
            const t3v *a = &v[ix[i]], *b = &v[ix[i + 1]], *c = &v[ix[i + 2]];
            float ux = b->x - a->x, uy = b->y - a->y, uz = b->z - a->z, wx = c->x - a->x, wy = c->y - a->y, wz = c->z - a->z;
            float nx = uy * wz - uz * wy, ny = uz * wx - ux * wz, nz = ux * wy - uy * wx;
            if (nz < 0) { nx = -nx; ny = -ny; nz = -nz; }   // Welt: Flächen zeigen nach oben (Gelände, Straße)
            for (int k = 0; k < 3; k++) { float *p = &n[3 * ix[i + k]]; p[0] += nx; p[1] += ny; p[2] += nz; }
        }
    float sl = sqrtf(T.sun[0] * T.sun[0] + T.sun[1] * T.sun[1] + T.sun[2] * T.sun[2]);
    for (int i = 0; i < nv; i++) {
        float k = 1;
        if (lit && n) {
            float *p = &n[3 * i], l = sqrtf(p[0] * p[0] + p[1] * p[1] + p[2] * p[2]);
            if (l > 1e-9f) {
                float d = (p[0] * T.sun[0] + p[1] * T.sun[1] + p[2] * T.sun[2]) / (l * sl);
                k = T.amb + T.dif * (d > 0 ? d : 0);
            }
        }
        rgb8(v[i].c, col ? col[i] : 0xFFFFFF, k, v[i].c[3]);
    }
    free(n);
}

static void chunk_bb(t3chunk *c, const t3v *v, const uint32_t *ix) {
    float *b = c->bb;
    b[0] = b[1] = b[2] = 1e30f; b[3] = b[4] = b[5] = -1e30f;
    for (uint32_t i = c->first; i < c->first + c->count; i++) {
        const t3v *p = &v[ix[i]];
        if (p->x < b[0]) b[0] = p->x; if (p->y < b[1]) b[1] = p->y; if (p->z < b[2]) b[2] = p->z;
        if (p->x > b[3]) b[3] = p->x; if (p->y > b[4]) b[4] = p->y; if (p->z > b[5]) b[5] = p->z;
    }
}

static bool group_upload(t3group *g, const t3v *v, int nv, const uint32_t *ix) {
    {   // Schutz: kein Index außerhalb der Ecken, kein Block außerhalb der Indexliste
        uint32_t ni = 0;
        for (int c = 0; c < g->nch; c++) {
            uint32_t e = g->ch[c].first + g->ch[c].count, e1 = g->ch[c].first1 + g->ch[c].count1;
            if (e > ni) ni = e;
            if (g->ch[c].count1 && e1 > ni) ni = e1;
        }
        for (uint32_t i = 0; i < ni; i++)
            if (ix[i] >= (uint32_t)nv) { dg_log("t3d: Netz verworfen – Index %u >= %d Ecken", ix[i], nv); g->nch = 0; return false; }
    }
    dg_gl.glGenVertexArrays(1, &g->vao);
    dg_gl.glGenBuffers(1, &g->vbo);
    dg_gl.glGenBuffers(1, &g->ibo);
    dg_gl.glBindVertexArray(g->vao);
    dg_gl.glBindBuffer(GL_ARRAY_BUFFER, g->vbo);
    dg_gl.glBufferData(GL_ARRAY_BUFFER, (GLsizeiptr)(sizeof(t3v) * nv), v, GL_STATIC_DRAW);
    attribs();
    dg_gl.glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, g->ibo);
    uint32_t ni = 0;
    for (int c = 0; c < g->nch; c++) {
        if (g->ch[c].first + g->ch[c].count > ni) ni = g->ch[c].first + g->ch[c].count;
        if (g->ch[c].count1 && g->ch[c].first1 + g->ch[c].count1 > ni) ni = g->ch[c].first1 + g->ch[c].count1;
    }
    dg_gl.glBufferData(GL_ELEMENT_ARRAY_BUFFER, (GLsizeiptr)(sizeof(uint32_t) * ni), ix, GL_STATIC_DRAW);
    dg_gl.glBindVertexArray(0);
    dg_gl.glBindBuffer(GL_ARRAY_BUFFER, 0);
    g->used = true;
    return true;
}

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
static uint32_t fcolor(lua_State *L, int t, const char *k, uint32_t def) {
    lua_getfield(L, t, k);
    uint32_t v = lua_isnil(L, -1) ? def : (dg_lua_color(L, lua_gettop(L)) & 0xFFFFFF);   // def unverändert (Marker möglich)
    lua_pop(L, 1);
    return v;
}
// Zahlenliste t[k] -> neues Feld (n Werte, sonst NULL)
static float *farr(lua_State *L, int t, const char *k, int *n) {
    *n = 0;
    lua_getfield(L, t, k);
    if (!lua_istable(L, -1)) { lua_pop(L, 1); return NULL; }
    int len = (int)lua_rawlen(L, -1);
    float *a = len > 0 ? malloc(sizeof(float) * (size_t)len) : NULL;
    for (int i = 0; a && i < len; i++) {
        lua_rawgeti(L, -1, i + 1);
        a[i] = (float)lua_tonumber(L, -1);
        lua_pop(L, 1);
    }
    lua_pop(L, 1);
    *n = a ? len : 0;
    return a;
}
static uint32_t *carr(lua_State *L, int t, const char *k, int *n) {
    *n = 0;
    lua_getfield(L, t, k);
    if (!lua_istable(L, -1)) { lua_pop(L, 1); return NULL; }
    int len = (int)lua_rawlen(L, -1);
    uint32_t *a = len > 0 ? malloc(sizeof(uint32_t) * (size_t)len) : NULL;
    for (int i = 0; a && i < len; i++) {
        lua_rawgeti(L, -1, i + 1);
        a[i] = lua_isinteger(L, -1) ? (uint32_t)lua_tointeger(L, -1) & 0xFFFFFF : (uint32_t)lua_tonumber(L, -1) & 0xFFFFFF;
        lua_pop(L, 1);
    }
    lua_pop(L, 1);
    *n = a ? len : 0;
    return a;
}

static void group_opts(lua_State *L, int t, t3group *g) {
    g->tex = clampi((int)fnum(L, t, "tex", 0), 0, T3_TEX - 1);
    g->alpha = clampf(fnum(L, t, "alpha", 1), 0, 1);
    g->cut = clampf(fnum(L, t, "cut", 0), 0, 1);
    g->fog = fbool(L, t, "fog", true);
    g->lamps = fbool(L, t, "lamps", false);
    g->blend = g->alpha < 0.999f || fbool(L, t, "blend", false);
    g->scroll[0] = g->scroll[1] = 0;
    lua_getfield(L, t, "scroll");
    if (lua_istable(L, -1)) {
        lua_rawgeti(L, -1, 1); g->scroll[0] = (float)lua_tonumber(L, -1); lua_pop(L, 1);
        lua_rawgeti(L, -1, 2); g->scroll[1] = (float)lua_tonumber(L, -1); lua_pop(L, 1);
    }
    lua_pop(L, 1);
}

static float tex_lw(int tex) { return tex > 0 && T.tex[tex].tex && T.tex[tex].lw > 0 ? T.tex[tex].lw : 1; }
static float tex_lh(int tex) { return tex > 0 && T.tex[tex].tex && T.tex[tex].lh > 0 ? T.tex[tex].lh : 1; }

// t3d.mesh(id, {pos=, idx=, uv=, col=, tex=, alpha=, cut=, scroll=, lit=, fog=, chunk=}) -> dreiecke
static int l_mesh(lua_State *L) {
    int id = (int)luaL_checkinteger(L, 1);
    luaL_checktype(L, 2, LUA_TTABLE);
    if (id < 1 || id >= T3_GROUPS) return luaL_error(L, "t3d.mesh: id 1..%d", T3_GROUPS - 1);
    if (!t3_on()) { lua_pushinteger(L, 0); return 1; }
    t3group *g = &T.grp[id];
    group_free(g);
    group_opts(L, 2, g);
    int np, nu, nc, ni;
    float *pos = farr(L, 2, "pos", &np), *uv = farr(L, 2, "uv", &nu), *fix = farr(L, 2, "idx", &ni);
    uint32_t *col = carr(L, 2, "col", &nc);
    int na;
    float *al = farr(L, 2, "a", &na);   // Deckung je Ecke 0..1 (mit cut: glatte Ausschnitt-Kanten)
    int nv = np / 3;
    bool lit = fbool(L, 2, "lit", true);
    int per = clampi((int)fnum(L, 2, "chunk", 384), 16, 1 << 20);
    t3v *v = nv > 0 ? calloc((size_t)nv, sizeof(t3v)) : NULL;
    uint32_t *ix = ni >= 3 ? malloc(sizeof(uint32_t) * (size_t)ni) : NULL;
    int tris = 0;
    if (v && ix) {
        const float iw = 1.0f / tex_lw(g->tex), ih = 1.0f / tex_lh(g->tex);
        for (int i = 0; i < nv; i++) {
            v[i].x = pos[3 * i]; v[i].y = pos[3 * i + 1]; v[i].z = pos[3 * i + 2];
            if (uv && 2 * i + 1 < nu) { v[i].u = uv[2 * i] * iw; v[i].v = uv[2 * i + 1] * ih; }
            v[i].c[3] = al && i < na ? (uint8_t)clampf(al[i] * 255.0f + 0.5f, 0, 255) : 255;
            v[i].n[3] = g->fog ? 0 : -127;
        }
        int m = 0;
        for (int i = 0; i + 2 < ni; i += 3) {
            int a = (int)fix[i] - 1, b = (int)fix[i + 1] - 1, c = (int)fix[i + 2] - 1;
            if (a < 0 || b < 0 || c < 0 || a >= nv || b >= nv || c >= nv) continue;
            ix[m++] = (uint32_t)a; ix[m++] = (uint32_t)b; ix[m++] = (uint32_t)c;
        }
        tris = m / 3;
        bake_light(v, nv, ix, m, nc >= nv ? col : NULL, lit);
        g->nch = (tris + per - 1) / per;
        g->ch = calloc((size_t)(g->nch > 0 ? g->nch : 1), sizeof(t3chunk));
        for (int c = 0; g->ch && c < g->nch; c++) {
            g->ch[c].first = (uint32_t)(c * per * 3);
            g->ch[c].count = (uint32_t)((c + 1) * per <= tris ? per * 3 : (tris - c * per) * 3);
            chunk_bb(&g->ch[c], v, ix);
        }
        if (g->ch && tris > 0) group_upload(g, v, nv, ix);
        g->tris = tris;
    }
    free(pos); free(uv); free(fix); free(col); free(al); free(v); free(ix);
    lua_pushinteger(L, tris);
    return 1;
}

// t3d.grid(id, {x0, y0, nx, ny, cell, z=, col=, tex=, us=, vs=, uo=, vo=, chunk=16, lit=, alpha=, cut=, fog=}) -> dreiecke
static int l_grid(lua_State *L) {
    int id = (int)luaL_checkinteger(L, 1);
    luaL_checktype(L, 2, LUA_TTABLE);
    if (id < 1 || id >= T3_GROUPS) return luaL_error(L, "t3d.grid: id 1..%d", T3_GROUPS - 1);
    if (!t3_on()) { lua_pushinteger(L, 0); return 1; }
    t3group *g = &T.grp[id];
    group_free(g);
    group_opts(L, 2, g);
    const float x0 = fnum(L, 2, "x0", 0), y0 = fnum(L, 2, "y0", 0), cell = fnum(L, 2, "cell", 8);
    const int nx = (int)fnum(L, 2, "nx", 2), ny = (int)fnum(L, 2, "ny", 2), ck = clampi((int)fnum(L, 2, "chunk", 16), 2, 256);
    const float us = fnum(L, 2, "us", 1), vs = fnum(L, 2, "vs", 1), uo = fnum(L, 2, "uo", 0), vo = fnum(L, 2, "vo", 0);
    const bool lit = fbool(L, 2, "lit", true);
    int cmode = 0;   // 0 alle Zellen, 1 nur ganz deckende, 2 nur Kanten (gemischte Deckung)
    lua_getfield(L, 2, "mode");
    if (lua_type(L, -1) == LUA_TSTRING) cmode = !strcmp(lua_tostring(L, -1), "opaque") ? 1 : !strcmp(lua_tostring(L, -1), "edge") ? 2 : 0;
    lua_pop(L, 1);
    if (cmode == 2) g->blend = true;
    int nz, nc;
    float *z = farr(L, 2, "z", &nz);
    uint32_t *col = carr(L, 2, "col", &nc);
    int na;
    float *al = farr(L, 2, "a", &na);
    int tris = 0;
    if (nx >= 2 && ny >= 2 && (long)nx * ny < (1 << 22)) {
        int nv = nx * ny;
        const int cx = (nx - 1 + ck - 1) / ck, cy = (ny - 1 + ck - 1) / ck;
        const int skirt_cap = cx * cy * 4 * (ck + 2);   // Schürzen-Ecken der groben Stufe (gegen Risse an T-Stößen)
        t3v *v = calloc((size_t)(nv + skirt_cap), sizeof(t3v));
        uint32_t *ix = malloc(sizeof(uint32_t) * (6 * (size_t)(nx - 1) * (ny - 1) * 2 + (size_t)skirt_cap * 6));   // Stufe 0 + grobe Stufe + Schürzen
        g->ch = calloc((size_t)(cx * cy), sizeof(t3chunk));
        if (v && ix && g->ch) {
            const float iw = 1.0f / tex_lw(g->tex), ih = 1.0f / tex_lh(g->tex);
            for (int j = 0; j < ny; j++)
                for (int i = 0; i < nx; i++) {
                    t3v *p = &v[j * nx + i];
                    p->x = x0 + i * cell; p->y = y0 + j * cell; p->z = (z && j * nx + i < nz) ? z[j * nx + i] : 0;
                    p->u = (uo + p->x * us) * iw; p->v = (vo + p->y * vs) * ih;
                    p->c[3] = al && j * nx + i < na ? (uint8_t)clampf(al[j * nx + i] * 255.0f + 0.5f, 0, 255) : 255;
                    p->n[3] = g->fog ? 0 : -127;
                }
            uint32_t m = 0;
            int nch = 0;
            for (int by = 0; by < cy; by++)
                for (int bx = 0; bx < cx; bx++) {
                    t3chunk *c = &g->ch[nch++];
                    c->first = m;
                    for (int j = by * ck; j < (by + 1) * ck && j < ny - 1; j++)
                        for (int i = bx * ck; i < (bx + 1) * ck && i < nx - 1; i++) {
                            uint32_t a = (uint32_t)(j * nx + i), b = a + 1, d = a + (uint32_t)nx, e = d + 1;
                            if (al) {   // Deckung der vier Ecken: ganz durchsichtig weglassen, Kanten/deckend je nach Modus
                                const int na4 = (v[a].c[3] > 0) + (v[b].c[3] > 0) + (v[d].c[3] > 0) + (v[e].c[3] > 0);
                                const int nf4 = (v[a].c[3] == 255) + (v[b].c[3] == 255) + (v[d].c[3] == 255) + (v[e].c[3] == 255);
                                if (na4 == 0 || (cmode == 1 && nf4 < 4) || (cmode == 2 && nf4 == 4)) continue;
                            }
                            // Diagonale entlang der kleineren Höhendifferenz (weniger Knicke an Hängen)
                            if (fabsf(v[a].z - v[e].z) <= fabsf(v[b].z - v[d].z)) {
                                ix[m++] = a; ix[m++] = b; ix[m++] = e; ix[m++] = a; ix[m++] = e; ix[m++] = d;
                            } else {
                                ix[m++] = a; ix[m++] = b; ix[m++] = d; ix[m++] = b; ix[m++] = e; ix[m++] = d;
                            }
                        }
                    c->count = m - c->first;
                    // grobe Stufe: jede zweite Ecke (nur ganz deckende Gelände ohne Kantenmodus, gerade Blockgröße)
                    c->first1 = m; c->count1 = 0;
                    bool full = ((by + 1) * ck <= ny - 1) && ((bx + 1) * ck <= nx - 1);
                    if (!al && ck % 2 == 0 && full) {
                        for (int j = by * ck; j + 2 <= (by + 1) * ck && j + 2 <= ny - 1; j += 2)
                            for (int i = bx * ck; i + 2 <= (bx + 1) * ck && i + 2 <= nx - 1; i += 2) {
                                uint32_t a = (uint32_t)(j * nx + i), b = a + 2, d = a + (uint32_t)(2 * nx), e = d + 2;
                                ix[m++] = a; ix[m++] = b; ix[m++] = e; ix[m++] = a; ix[m++] = e; ix[m++] = d;
                            }
                        // Schürzen: an allen vier Rändern des Blocks senkrecht 3·Zellgröße/8 nach unten (deckt Ritzen zum feinen Nachbarn)
                        const int i0 = bx * ck, i1 = (bx + 1) * ck, j0 = by * ck, j1 = (by + 1) * ck;
                        const float drop = cell * 0.5f;
                        for (int side = 0; side < 4; side++) {
                            uint32_t prev = 0, prevd = 0;
                            for (int t = 0; t <= ck; t += 2) {
                                int ii = side == 0 ? i0 + t : side == 1 ? i0 + t : side == 2 ? i0 : i1;
                                int jj = side == 0 ? j0 : side == 1 ? j1 : side == 2 ? j0 + t : j0 + t;
                                uint32_t a = (uint32_t)(jj * nx + ii);
                                uint32_t ad = (uint32_t)nv;
                                v[nv] = v[a];
                                v[nv].z -= drop;
                                nv++;
                                if (t > 0) { ix[m++] = prev; ix[m++] = a; ix[m++] = ad; ix[m++] = prev; ix[m++] = ad; ix[m++] = prevd; }
                                prev = a; prevd = ad;
                            }
                        }
                        c->count1 = m - c->first1;
                    }
                    if (c->count) chunk_bb(c, v, ix);
                    else { c->bb[0] = c->bb[1] = c->bb[2] = 1e30f; c->bb[3] = c->bb[4] = c->bb[5] = -1e30f; }
                }
            g->nch = nch;
            tris = 0;
            for (int c = 0; c < nch; c++) tris += (int)g->ch[c].count / 3;
            bake_light(v, nv, ix, (int)m, nc >= nv ? col : NULL, lit);   // col nur ohne Schürzen-Ecken (nc >= nv)
            group_upload(g, v, nv, ix);
            g->tris = tris;
        }
        free(v); free(ix);
    }
    free(z); free(col); free(al);
    lua_pushinteger(L, tris);
    return 1;
}

static int l_clear(lua_State *L) {
    if (!T.ok) return 0;
    if (lua_isnumber(L, 1)) {
        int id = (int)lua_tointeger(L, 1);
        if (id >= 1 && id < T3_GROUPS) group_free(&T.grp[id]);
    } else
        for (int i = 1; i < T3_GROUPS; i++) group_free(&T.grp[i]);
    return 0;
}

static int l_texture(lua_State *L) {
    int slot = (int)luaL_checkinteger(L, 1);
    if (slot < 1 || slot >= T3_TEX) return luaL_error(L, "t3d.texture: Seite 1..%d", T3_TEX - 1);
    if (!t3_on()) return 0;
    t3tex *t = &T.tex[slot];
    if (t->tex) { g2d_delete_texture_later(t->tex); memset(t, 0, sizeof *t); }
    if (lua_isnoneornil(L, 2)) return 0;
    const dg_image *img = dg_lua_image(L, luaL_checkstring(L, 2));
    if (!img || !img->px) return 0;
    bool rep = true, smooth = false, mips = true;
    int crop[4] = {0, 0, 0, 0};
    if (lua_istable(L, 3)) {
        rep = fbool(L, 3, "repeat", true); smooth = fbool(L, 3, "smooth", false); mips = fbool(L, 3, "mips", true);
        lua_getfield(L, 3, "crop");   // {x, y, w, h} in logischen Pixeln: Ausschnitt als eigene (kachelbare) Textur
        if (lua_istable(L, -1))
            for (int i = 0; i < 4; i++) { lua_rawgeti(L, -1, i + 1); crop[i] = (int)lua_tonumber(L, -1); lua_pop(L, 1); }
        lua_pop(L, 1);
    }
    dg_image sub;
    if (crop[2] > 0 && crop[3] > 0) {
        const int k = img_k(img);
        int x0 = clampi(crop[0] * k, 0, img->w - 1), y0 = clampi(crop[1] * k, 0, img->h - 1);
        int w = clampi(crop[2] * k, 1, img->w - x0), h = clampi(crop[3] * k, 1, img->h - y0);
        sub.w = w; sub.h = h; sub.k = img->k;
        sub.px = malloc(sizeof(uint32_t) * (size_t)w * h);
        if (!sub.px) return 0;
        for (int y = 0; y < h; y++) memcpy(sub.px + (size_t)y * w, img->px + (size_t)(y0 + y) * img->w + x0, sizeof(uint32_t) * (size_t)w);
        t->tex = upload(&sub, rep, smooth, mips);
        free(sub.px);
        img = &sub;
    } else t->tex = upload(img, rep, smooth, mips);
    t->w = img->w; t->h = img->h;
    t->lw = (float)img->w / img_k(img); t->lh = (float)img->h / img_k(img);
    lua_pushinteger(L, (lua_Integer)t->lw);
    lua_pushinteger(L, (lua_Integer)t->lh);
    return 2;
}

static int l_light(lua_State *L) {
    luaL_checktype(L, 1, LUA_TTABLE);
    lua_getfield(L, 1, "sun");
    if (lua_istable(L, -1)) {
        for (int i = 0; i < 3; i++) { lua_rawgeti(L, -1, i + 1); T.sun[i] = (float)lua_tonumber(L, -1); lua_pop(L, 1); }
        float l = sqrtf(T.sun[0] * T.sun[0] + T.sun[1] * T.sun[1] + T.sun[2] * T.sun[2]);
        if (l > 1e-6f) for (int i = 0; i < 3; i++) T.sun[i] /= l;
        else { T.sun[0] = 0; T.sun[1] = 0; T.sun[2] = 1; }
    }
    lua_pop(L, 1);
    T.amb = fnum(L, 1, "ambient", T.amb);
    T.dif = fnum(L, 1, "diffuse", T.dif);
    return 0;
}

// --- Anmeldungen pro Bild -------------------------------------------------------------------------------------------------
static struct { const char *key; char name[48]; const dg_image *img; } ICACHE[128];
static const dg_image *img_of(lua_State *L, const char *name) {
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

static int l_sprite(lua_State *L) {
    if (!T.ok || !g2d_enabled()) return 0;
    const char *name = luaL_checkstring(L, 1);
    if (!T.spr) T.spr = malloc(sizeof(t3spr) * T3_MAXSPR);
    if (!T.spr || T.nspr >= T3_MAXSPR) return 0;
    const dg_image *img = img_of(L, name);
    if (!img || !img->px) return 0;
    t3spr *s = &T.spr[T.nspr];
    s->img = img;
    s->x = (float)luaL_checknumber(L, 2); s->y = (float)luaL_checknumber(L, 3); s->z = (float)luaL_optnumber(L, 4, 0);
    s->h = (float)luaL_optnumber(L, 5, 8);
    s->piv = -1; s->alpha = 1; s->tint = 0; s->tintamt = 0; s->blend = 0; s->flip = false; s->bright = false;
    if (lua_istable(L, 6)) {
        s->piv = fnum(L, 6, "pivot", -1);
        s->alpha = clampf(fnum(L, 6, "alpha", 255) / 255.0f, 0, 1);
        s->flip = fbool(L, 6, "flip", false);
        s->bright = fbool(L, 6, "bright", false);
        s->tintamt = clampi((int)fnum(L, 6, "tintamt", 0), 0, 256);
        lua_getfield(L, 6, "tint");
        if (!lua_isnil(L, -1)) { s->tint = dg_lua_color(L, lua_gettop(L)) & 0xFFFFFF; if (!s->tintamt) s->tintamt = 160; }
        else s->tintamt = 0;
        lua_pop(L, 1);
        lua_getfield(L, 6, "blend");
        if (lua_type(L, -1) == LUA_TSTRING && !strcmp(lua_tostring(L, -1), "add")) s->blend = 2;
        lua_pop(L, 1);
        float sr = fnum(L, 6, "shadow", 0);
        if (sr > 0 && T.nshd < 1024) {
            T.shd[T.nshd].x = s->x; T.shd[T.nshd].y = s->y; T.shd[T.nshd].z = s->z; T.shd[T.nshd].r = sr;
            T.shd[T.nshd].a = clampf(fnum(L, 6, "sa", 110) / 255.0f, 0, 1);
            T.nshd++;
        }
    }
    if (s->blend == 0 && s->alpha < 0.999f) s->blend = 1;
    if (s->h > 0) T.nspr++;
    return 0;
}

// t3d.props({{bild, x, y, z, höhe, flip=, bright=, shadow=r, pivot=}, …}) – feste Billboards (Deko), ersetzt die Liste;
// t3d.props() leert sie. Jedes render zeichnet die sichtbaren (≤ 0,8 · far, nicht hinter der Kamera) samt Schatten.
static int l_props(lua_State *L) {
    free(T.prop); free(T.prop_sh);
    T.prop = NULL; T.prop_sh = NULL; T.nprop = 0;
    if (!lua_istable(L, 1)) return 0;
    int n = (int)lua_rawlen(L, 1);
    if (n <= 0) return 0;
    T.prop = calloc((size_t)n, sizeof(t3spr));
    T.prop_sh = calloc((size_t)n, sizeof(float));
    if (!T.prop || !T.prop_sh) return 0;
    for (int i = 1; i <= n; i++) {
        lua_rawgeti(L, 1, i);
        if (lua_istable(L, -1)) {
            const int t = lua_gettop(L);
            lua_rawgeti(L, t, 1);
            const dg_image *img = lua_type(L, -1) == LUA_TSTRING ? dg_lua_image(L, lua_tostring(L, -1)) : NULL;
            lua_pop(L, 1);
            if (img && img->px) {
                t3spr *sp = &T.prop[T.nprop];
                float v[4];
                for (int k = 0; k < 4; k++) { lua_rawgeti(L, t, k + 2); v[k] = (float)lua_tonumber(L, -1); lua_pop(L, 1); }
                sp->img = img; sp->x = v[0]; sp->y = v[1]; sp->z = v[2]; sp->h = v[3];
                sp->piv = fnum(L, t, "pivot", -1); sp->alpha = 1; sp->tint = 0; sp->tintamt = 0; sp->blend = 1;
                sp->flip = fbool(L, t, "flip", false); sp->bright = fbool(L, t, "bright", false);
                T.prop_sh[T.nprop] = fnum(L, t, "shadow", 0);
                if (sp->h > 0) T.nprop++;
            }
        }
        lua_pop(L, 1);
    }
    lua_pushinteger(L, T.nprop);
    return 1;
}

static int l_shadow(lua_State *L) {
    if (!T.ok || T.nshd >= 1024) return 0;
    T.shd[T.nshd].x = (float)luaL_checknumber(L, 1); T.shd[T.nshd].y = (float)luaL_checknumber(L, 2);
    T.shd[T.nshd].z = (float)luaL_checknumber(L, 3); T.shd[T.nshd].r = (float)luaL_checknumber(L, 4);
    T.shd[T.nshd].a = clampf((float)luaL_optnumber(L, 5, 110) / 255.0f, 0, 1);
    T.nshd++;
    return 0;
}

static int l_lamp(lua_State *L) {
    if (!T.ok || T.nl >= T3_MAXLAMP) return 0;
    float r = (float)luaL_checknumber(L, 4);
    if (!(r > 0.01f)) return 0;
    uint32_t c = lua_isnoneornil(L, 5) ? 0xffd8a0 : dg_lua_color(L, 5);
    float *p = T.lp[T.nl], *q = T.lc[T.nl];
    p[0] = (float)luaL_checknumber(L, 1); p[1] = (float)luaL_checknumber(L, 2); p[2] = (float)luaL_checknumber(L, 3);
    p[3] = 1.0f / (r * r);
    q[0] = ((c >> 16) & 255) / 255.0f; q[1] = ((c >> 8) & 255) / 255.0f; q[2] = (c & 255) / 255.0f;
    q[3] = (float)luaL_optnumber(L, 6, 1);
    T.nl++;
    return 0;
}

// --- Kamera ---------------------------------------------------------------------------------------------------------------
// Spaltenweise 4×4 (GL). Bild: x nach rechts, y nach UNTEN (Zeile 0 des FBO oben) -> NDC-y = −oben.
static void camera_mats(float x, float y, float z, float yaw, float pitch, float roll, float fov, float nearz, float farz,
                        float *vp, float *R, float *U, float *F, float *focal) {
    const float cy = cosf(yaw), sy = sinf(yaw), cp = cosf(pitch), sp = sinf(pitch);
    float f[3] = {cp * cy, cp * sy, -sp}, r[3] = {-sy, cy, 0};
    float u[3] = {f[1] * r[2] - f[2] * r[1], f[2] * r[0] - f[0] * r[2], f[0] * r[1] - f[1] * r[0]};   // f × r
    if (roll != 0) {
        const float cr = cosf(roll), sr = sinf(roll);
        float r2[3], u2[3];
        for (int i = 0; i < 3; i++) { r2[i] = r[i] * cr + u[i] * sr; u2[i] = u[i] * cr - r[i] * sr; }
        memcpy(r, r2, sizeof r); memcpy(u, u2, sizeof u);
    }
    const float fo = DG_W * 0.5f / tanf(fov * 0.5f);
    const float kx = fo / (DG_W * 0.5f), ky = -fo / (DG_H * 0.5f);
    const float A = (farz + nearz) / (farz - nearz), B = -2 * farz * nearz / (farz - nearz);
    const float e[3] = {x, y, z};
    const float dr = -(r[0] * e[0] + r[1] * e[1] + r[2] * e[2]), du = -(u[0] * e[0] + u[1] * e[1] + u[2] * e[2]);
    const float df = -(f[0] * e[0] + f[1] * e[1] + f[2] * e[2]);
    // Zeilen: (r·kx, dr·kx), (u·ky, du·ky), (f·A, df·A + B), (f, df)
    float rows[4][4] = {{r[0] * kx, r[1] * kx, r[2] * kx, dr * kx},
                        {u[0] * ky, u[1] * ky, u[2] * ky, du * ky},
                        {f[0] * A, f[1] * A, f[2] * A, df * A + B},
                        {f[0], f[1], f[2], df}};
    for (int c = 0; c < 4; c++)
        for (int rr = 0; rr < 4; rr++) vp[c * 4 + rr] = rows[rr][c];
    memcpy(R, r, sizeof r); memcpy(U, u, sizeof u); memcpy(F, f, sizeof f);
    *focal = fo;
}

// Begrenzungsquader gegen die Sichtpyramide (Ebenen aus der Matrix)
static bool box_visible(const float *pl, const float *bb) {
    for (int i = 0; i < 6; i++) {
        const float *p = &pl[4 * i];
        float x = p[0] >= 0 ? bb[3] : bb[0], y = p[1] >= 0 ? bb[4] : bb[1], z = p[2] >= 0 ? bb[5] : bb[2];
        if (p[0] * x + p[1] * y + p[2] * z + p[3] < 0) return false;
    }
    return true;
}
static void frustum(const float *m, float *pl) {
    // Zeile i von m (spaltenweise gespeichert): m[i], m[4+i], m[8+i], m[12+i]
    for (int k = 0; k < 6; k++) {
        int row = k / 2;
        float s = (k & 1) ? -1.0f : 1.0f;
        for (int j = 0; j < 4; j++) pl[4 * k + j] = m[j * 4 + 3] + s * m[j * 4 + row];
    }
}

// --- Abspielen (im GPU-2D-Pass) -------------------------------------------------------------------------------------------
static void set_draw(const float *m, const float *mul, const float *tint, float cut, float sx, float sy, bool lit) {
    static const float I[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
    dg_gl.glUniformMatrix4fv(T.u_m, 1, GL_FALSE, m ? m : I);
    dg_gl.glUniform4f(T.u_mul, mul ? mul[0] : 1, mul ? mul[1] : 1, mul ? mul[2] : 1, mul ? mul[3] : 1);
    dg_gl.glUniform4f(T.u_tint, tint ? tint[0] : 0, tint ? tint[1] : 0, tint ? tint[2] : 0, tint ? tint[3] : 0);
    (void)cut;
    dg_gl.glUniform2f(T.u_scroll, sx, sy);
    dg_gl.glUniform4f(T.u_light, T.sun[0], T.sun[1], T.sun[2], lit ? 1.0f : 0.0f);
}

static void blend_mode(int b) {
    if (b == 0) { dg_gl.glDisable(GL_BLEND); return; }
    dg_gl.glEnable(GL_BLEND);
    dg_gl.glBlendEquation(GL_FUNC_ADD);
    if (b == 2) dg_gl.glBlendFunc(GL_ONE, GL_ONE);
    else dg_gl.glBlendFunc(GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
}

static GLuint gtex(int tex) { return tex > 0 && T.tex[tex].tex ? T.tex[tex].tex : T.white; }

// g3d-Modell -> GPU (Flächen ohne gemeinsame Ecken, Normale je Fläche, nach Seite gruppiert)
static GLuint pagetex[G3D_MAX_TEX];
static unsigned page_serial;
static GLuint page_gl(int page) {
    if (page <= 0 || page >= G3D_MAX_TEX) return T.white;
    if (page_serial != g3d_serial()) {   // Texturseiten könnten sich geändert haben: neu hochladen
        for (int i = 0; i < G3D_MAX_TEX; i++) if (pagetex[i]) { g2d_delete_texture_later(pagetex[i]); pagetex[i] = 0; }
        page_serial = g3d_serial();
    }
    if (pagetex[page]) return pagetex[page];
    int w, h, k, lv;
    const uint32_t *const *px;
    if (!g3d_texture_get(page, &w, &h, &k, &lv, &px)) return T.white;
    GLuint t = 0;
    dg_gl.glGenTextures(1, &t);
    dg_gl.glBindTexture(GL_TEXTURE_2D, t);
    dg_gl.glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
    dg_gl.glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);
    uint8_t *buf = malloc((size_t)w * h * 4);
    int lw = w, lh = h, used = 0;
    for (int l = 0; buf && l < lv && px[l]; l++) {   // Pixelkunst-Mips von g3d (nur Originalfarben)
        to_rgba_pm(px[l], lw * lh, buf);
        dg_gl.glTexImage2D(GL_TEXTURE_2D, l, GL_RGBA8, lw, lh, 0, GL_RGBA, GL_UNSIGNED_BYTE, buf);
        used = l + 1;
        if (lw == 1 && lh == 1) break;
        lw = lw > 1 ? lw / 2 : 1; lh = lh > 1 ? lh / 2 : 1;
    }
    free(buf);
    dg_gl.glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAX_LEVEL, used > 0 ? used - 1 : 0);
    dg_gl.glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    dg_gl.glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, used > 1 ? GL_NEAREST_MIPMAP_NEAREST : GL_NEAREST);
    dg_gl.glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_REPEAT);
    dg_gl.glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_REPEAT);
    pagetex[page] = t;
    return t;
}

static void model_free(t3model *m) {
    if (m->vao) dg_gl.glDeleteVertexArrays(1, &m->vao);
    if (m->vbo) dg_gl.glDeleteBuffers(1, &m->vbo);
    if (m->ibo) dg_gl.glDeleteBuffers(1, &m->ibo);
    memset(m, 0, sizeof *m);
}

static bool model_ready(int id) {
    t3model *m = &T.mdl[id];
    if (m->serial == g3d_serial() && (m->ok || m->serial)) return m->ok;
    model_free(m);
    m->serial = g3d_serial();
    const g3d_mesh *g = g3d_mesh_get(id);
    if (!g) return false;
    t3v *v = malloc(sizeof(t3v) * 4 * (size_t)g->nf);
    uint32_t *ix = malloc(sizeof(uint32_t) * 6 * (size_t)g->nf);
    if (!v || !ix) { free(v); free(ix); return false; }
    int nv = 0, ni = 0;
    for (int pass = 0; pass < 2 && m->nr < 16; pass++) {
        // Seiten in der Reihenfolge ihres Auftretens; je Seite ein Bereich
        for (int f = 0; f < g->nf; f++) {
            int page = g->tex ? g->tex[f] : 0;
            bool have = false;
            for (int r = 0; r < m->nr; r++) if (m->r[r].page == page) have = true;
            if (have || pass == 1) continue;
            if (m->nr >= 16) break;
            t3range *R = &m->r[m->nr++];
            R->page = page;
            R->first = (uint32_t)ni;
            int pw = 1, ph = 1, pk = 1, plv;
            const uint32_t *const *ppx;
            if (page > 0 && g3d_texture_get(page, &pw, &ph, &pk, &plv, &ppx)) { pw /= pk; ph /= pk; }
            for (int q = f; q < g->nf; q++) {
                if ((g->tex ? g->tex[q] : 0) != page) continue;
                const int *fi = &g->idx[4 * q];
                int k = fi[3] >= 0 ? 4 : 3, base = nv;
                const bool bright = g->flags[q] & G3D_FACE_BRIGHT, two = g->flags[q] & G3D_FACE_TWOSIDED;
                for (int j = 0; j < k; j++) {
                    t3v *p = &v[nv++];
                    const float *s = &g->v[3 * fi[j]];
                    p->x = s[0]; p->y = s[1]; p->z = s[2];
                    if (g->uv && page > 0) { p->u = g->uv[8 * q + 2 * j] / pw; p->v = g->uv[8 * q + 2 * j + 1] / ph; }
                    else { p->u = 0.5f; p->v = 0.5f; }
                    uint32_t c = g->col[q];
                    p->c[0] = (uint8_t)(c >> 16); p->c[1] = (uint8_t)(c >> 8); p->c[2] = (uint8_t)c; p->c[3] = 255;
                    memset(p->t, 0, 4);
                    if (bright) memset(p->n, 0, 4);
                    else {
                        p->n[0] = (int8_t)(g->n[3 * q] * 127); p->n[1] = (int8_t)(g->n[3 * q + 1] * 127);
                        p->n[2] = (int8_t)(g->n[3 * q + 2] * 127); p->n[3] = two ? 127 : 0;
                    }
                }
                for (int j = 1; j + 1 < k; j++) { ix[ni++] = (uint32_t)base; ix[ni++] = (uint32_t)(base + j); ix[ni++] = (uint32_t)(base + j + 1); }
            }
            R->count = (uint32_t)ni - R->first;
        }
    }
    dg_gl.glGenVertexArrays(1, &m->vao);
    dg_gl.glGenBuffers(1, &m->vbo);
    dg_gl.glGenBuffers(1, &m->ibo);
    dg_gl.glBindVertexArray(m->vao);
    dg_gl.glBindBuffer(GL_ARRAY_BUFFER, m->vbo);
    dg_gl.glBufferData(GL_ARRAY_BUFFER, (GLsizeiptr)(sizeof(t3v) * nv), v, GL_STATIC_DRAW);
    attribs();
    dg_gl.glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, m->ibo);
    dg_gl.glBufferData(GL_ELEMENT_ARRAY_BUFFER, (GLsizeiptr)(sizeof(uint32_t) * ni), ix, GL_STATIC_DRAW);
    dg_gl.glBindVertexArray(0);
    free(v); free(ix);
    m->ok = ni > 0;
    return m->ok;
}

static void pass_run(void *ctx) {
    t3snap *S = ctx;
    if (!S->used) return;
    const bool depth = g2d_pass_depth();
    dg_gl.glViewport(0, 0, DG_W, DG_H);
    dg_gl.glDisable(GL_SCISSOR_TEST);
    dg_gl.glDisable(GL_CULL_FACE);
    dg_gl.glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    dg_gl.glDepthMask(GL_TRUE);
    dg_gl.glClearColor(((S->clear >> 16) & 255) / 255.0f, ((S->clear >> 8) & 255) / 255.0f, (S->clear & 255) / 255.0f, 1);
    dg_gl.glClearDepthf(1.0f);
    dg_gl.glClear(GL_COLOR_BUFFER_BIT | (depth ? GL_DEPTH_BUFFER_BIT : 0));
    dg_gl.glUseProgram(T.prog);
    dg_gl.glActiveTexture(GL_TEXTURE0);
    dg_gl.glUniform1i(T.u_tex, 0);
    static const float I[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
    dg_gl.glUniform3f(T.u_eye, S->eye[0], S->eye[1], S->eye[2]);
    dg_gl.glUniform2f(T.u_fogk, S->fogk[0], S->fogk[1]);
    dg_gl.glUniform2f(T.u_amb, S->amb[0], S->amb[1]);
    dg_gl.glUniform1i(T.u_nl, 0);
    // dynamische Ecken hochladen
    const int di = T.dyn_i = (T.dyn_i + 1) % 3;
    dg_gl.glBindVertexArray(T.dvao);
    dg_gl.glBindBuffer(GL_ARRAY_BUFFER, T.dvbo[di]);
    size_t bytes = sizeof(t3v) * (size_t)S->nv;
    if (bytes > T.dyn_cap[di]) T.dyn_cap[di] = bytes + bytes / 2 + 4096;
    // jedes Bild neu vergeben (Treiber nimmt frischen Speicher, nie in einen Puffer schreiben, den die GPU noch liest)
    dg_gl.glBufferData(GL_ARRAY_BUFFER, (GLsizeiptr)T.dyn_cap[di], NULL, GL_STREAM_DRAW);
    if (bytes) dg_gl.glBufferSubData(GL_ARRAY_BUFFER, 0, (GLsizeiptr)bytes, S->v);
    attribs();
    // 1) Himmel (NDC, ohne Tiefe, ohne Nebel)
    dg_gl.glDisable(GL_DEPTH_TEST);
    dg_gl.glDepthMask(GL_FALSE);
    dg_gl.glUniformMatrix4fv(T.u_vp, 1, GL_FALSE, I);
    dg_gl.glUniform4f(T.u_fog, S->fog[0], S->fog[1], S->fog[2], 0);
    set_draw(NULL, NULL, NULL, 0, 0, 0, false);
    blend_mode(1);
    for (int i = S->sky0; i < S->sky0 + S->nsky && !(skip_mask() & 64); i++) {
        dg_gl.glBindTexture(GL_TEXTURE_2D, S->d[i].tex);
        dg_gl.glDrawElements(GL_TRIANGLES, (GLsizei)S->d[i].count, GL_UNSIGNED_INT, (const void *)(uintptr_t)(S->d[i].first * sizeof(uint32_t)));
    }
    if (!depth) { dg_gl.glBindVertexArray(0); return; }
    // 2) Welt: deckende Netze mit Tiefe
    dg_gl.glEnable(GL_DEPTH_TEST);
    dg_gl.glDepthFunc(GL_LESS);
    dg_gl.glDepthMask(GL_TRUE);
    dg_gl.glUniformMatrix4fv(T.u_vp, 1, GL_FALSE, S->vp);
    dg_gl.glUniform4fv(T.u_fog, 1, S->fog);
    if (S->nl) { dg_gl.glUniform4fv(T.u_lp, S->nl, &S->lp[0][0]); dg_gl.glUniform4fv(T.u_lc, S->nl, &S->lc[0][0]); }
    const int skip = skip_mask();
    blend_mode(0);
    for (int pass = 0; pass < 2; pass++) {   // 0 = deckend (vorn nach hinten), 1 = durchsichtig (Wasser, Kanten), ohne Tiefe schreiben
        if (pass == 1) { blend_mode(1); dg_gl.glDepthMask(GL_FALSE); }
        int last = -1;
        for (int kk = 0; kk < S->nvis; kk++) {
            const int k = pass == 0 ? kk : S->nvis - 1 - kk;   // durchsichtig von hinten nach vorn
            const int gi = S->vis[k] >> 16, ci = S->vis[k] & 0x7FFF, lod = (S->vis[k] >> 15) & 1;
            const t3group *g = &T.grp[gi];
            if (!g->used || ci >= g->nch || (g->blend != (pass == 1))) continue;
            if ((skip & 1) && gi < 10) continue;
            if ((skip & 2) && gi >= 10) continue;
            if (gi != last) {
                dg_gl.glBindVertexArray(g->vao);
                dg_gl.glBindTexture(GL_TEXTURE_2D, gtex(g->tex));
                const float mul[4] = {1, 1, 1, g->alpha};
                const float lw = tex_lw(g->tex), lh = tex_lh(g->tex);
                set_draw(NULL, mul, NULL, 0, g->scroll[0] * S->time / lw, g->scroll[1] * S->time / lh, false);
                dg_gl.glUniform1i(T.u_nl, g->lamps && !(skip & 16) ? S->nl : 0);
                last = gi;
            }
            const t3chunk *c = &g->ch[ci];
            if (lod && c->count1) dg_gl.glDrawElements(GL_TRIANGLES, (GLsizei)c->count1, GL_UNSIGNED_INT, (const void *)(uintptr_t)(c->first1 * sizeof(uint32_t)));
            else dg_gl.glDrawElements(GL_TRIANGLES, (GLsizei)c->count, GL_UNSIGNED_INT, (const void *)(uintptr_t)(c->first * sizeof(uint32_t)));
        }
        if (pass == 0 && !(skip & 32)) {   // g3d-Modelle (deckend)
            dg_gl.glUniform1i(T.u_nl, (skip & 16) ? 0 : S->nl);
            for (int i = 0; i < S->nin; i++) {
                const t3inst *in = &S->in[i];
                if (in->blend || !model_ready(in->mesh)) continue;
                const t3model *m = &T.mdl[in->mesh];
                dg_gl.glBindVertexArray(m->vao);
                set_draw(in->m, in->mul, in->tint, 0.5f, 0, 0, in->lit);
                for (int r = 0; r < m->nr; r++) {
                    dg_gl.glBindTexture(GL_TEXTURE_2D, page_gl(m->r[r].page));
                    dg_gl.glDrawElements(GL_TRIANGLES, (GLsizei)m->r[r].count, GL_UNSIGNED_INT, (const void *)(uintptr_t)(m->r[r].first * sizeof(uint32_t)));
                }
            }
        }
    }
    // 3) Schatten (weich, über dem Boden, schreiben keine Tiefe) – vor den Billboards: Karts stehen darauf
    dg_gl.glBindVertexArray(T.dvao);
    if (skip & 8) S->nshd = 0;
    if (skip & 4) S->nspr = 0;
    dg_gl.glUniform1i(T.u_nl, 0);
    set_draw(NULL, NULL, NULL, 0, 0, 0, false);
    dg_gl.glDepthMask(GL_FALSE);
    dg_gl.glDepthFunc(GL_LEQUAL);
    dg_gl.glEnable(GL_POLYGON_OFFSET_FILL);
    dg_gl.glPolygonOffset(-1.0f, -4.0f);
    blend_mode(1);
    for (int i = S->shd0; i < S->shd0 + S->nshd; i++) {
        dg_gl.glBindTexture(GL_TEXTURE_2D, S->d[i].tex);
        dg_gl.glDrawElements(GL_TRIANGLES, (GLsizei)S->d[i].count, GL_UNSIGNED_INT, (const void *)(uintptr_t)(S->d[i].first * sizeof(uint32_t)));
    }
    dg_gl.glDisable(GL_POLYGON_OFFSET_FILL);
    dg_gl.glDepthFunc(GL_LESS);
    // 4) Billboards: alle gemischt von fern nach nah (Pixelkunst hat harte Deckung: sieht aus wie geschnitten, ohne discard),
    //    Tiefe nur gelesen – davor liegende Welt/Modelle verdecken sie, untereinander gilt die Reihenfolge
    int cur = -1;
    dg_gl.glDepthMask(GL_FALSE);
    for (int i = S->spr0; i < S->spr0 + S->nspr; i++) {
        const t3draw *d = &S->d[i];
        const int bm = d->blend == 2 ? 2 : 1;
        if (bm != cur) { blend_mode(bm); cur = bm; }
        dg_gl.glBindTexture(GL_TEXTURE_2D, d->tex);
        dg_gl.glDrawElements(GL_TRIANGLES, (GLsizei)d->count, GL_UNSIGNED_INT, (const void *)(uintptr_t)(d->first * sizeof(uint32_t)));
    }
    // 5) durchsichtige g3d-Modelle
    dg_gl.glDepthMask(GL_FALSE);
    blend_mode(1);
    for (int i = 0; i < S->nin && !(skip & 32); i++) {
        const t3inst *in = &S->in[i];
        if (!in->blend || !model_ready(in->mesh)) continue;
        const t3model *m = &T.mdl[in->mesh];
        dg_gl.glBindVertexArray(m->vao);
        set_draw(in->m, in->mul, in->tint, 0.02f, 0, 0, in->lit);
        for (int r = 0; r < m->nr; r++) {
            dg_gl.glBindTexture(GL_TEXTURE_2D, page_gl(m->r[r].page));
            dg_gl.glDrawElements(GL_TRIANGLES, (GLsizei)m->r[r].count, GL_UNSIGNED_INT, (const void *)(uintptr_t)(m->r[r].first * sizeof(uint32_t)));
        }
    }
    blend_mode(0);
    dg_gl.glDepthMask(GL_TRUE);
    dg_gl.glDisable(GL_DEPTH_TEST);
    dg_gl.glBindVertexArray(0);
}

// --- Aufzeichnen (t3d.render) -----------------------------------------------------------------------------------------
static bool grow(void **p, int need, int *cap, size_t sz) {
    if (need <= *cap) return true;
    int nc = *cap ? *cap : 64;
    while (nc < need) nc *= 2;
    void *q = realloc(*p, (size_t)nc * sz);
    if (!q) return false;
    *p = q; *cap = nc;
    return true;
}

static t3v *quad_put(t3snap *S, GLuint tex, uint8_t blend, float depth) {
    if (!grow((void **)&S->v, S->nv + 4, &S->cv, sizeof(t3v)) || !grow((void **)&S->d, S->nd + 1, &S->cd, sizeof(t3draw))) return NULL;
    if (S->nv / 4 >= T3_MAXSPR * 2) return NULL;
    t3draw *l = S->nd ? &S->d[S->nd - 1] : NULL;
    uint32_t first = (uint32_t)(S->nv / 4) * 6;
    if (l && l->tex == tex && l->blend == blend && l->first + l->count == first) l->count += 6;   // gleiche Seite, gleiche Mischung: ein Draw
    else S->d[S->nd++] = (t3draw){tex, first, 6, blend, depth};
    t3v *v = &S->v[S->nv];
    memset(v, 0, sizeof(t3v) * 4);
    S->nv += 4;
    return v;
}

static void vset(t3v *p, float x, float y, float z, float u, float v, const uint8_t c[4], const uint8_t t[4], int8_t nw) {
    p->x = x; p->y = y; p->z = z; p->u = u; p->v = v;
    memcpy(p->c, c, 4); memcpy(p->t, t, 4);
    p->n[0] = p->n[1] = p->n[2] = 0; p->n[3] = nw;
}

// Himmel als Bildschirm-Vierecke (Pixel des Bildes, y nach unten) -> NDC
static void sky_quad(t3snap *S, GLuint tex, float x0, float y0, float x1, float y1, float u0, float v0, float u1, float v1,
                     const uint8_t ct[4], const uint8_t cb[4]) {
    t3v *q = quad_put(S, tex, 1, 0);
    if (!q) return;
    static const uint8_t T0[4] = {0, 0, 0, 0};
    const float X0 = x0 / DG_W * 2 - 1, X1 = x1 / DG_W * 2 - 1, Y0 = y0 / DG_H * 2 - 1, Y1 = y1 / DG_H * 2 - 1;
    vset(&q[0], X0, Y0, 0, u0, v0, ct, T0, -127); vset(&q[1], X1, Y0, 0, u1, v0, ct, T0, -127);
    vset(&q[2], X1, Y1, 0, u1, v1, cb, T0, -127); vset(&q[3], X0, Y1, 0, u0, v1, cb, T0, -127);
}

static int cmp_draw_far(const void *a, const void *b) {
    float da = ((const t3draw *)a)->depth, db = ((const t3draw *)b)->depth;
    return da < db ? 1 : da > db ? -1 : 0;
}
static int cmp_draw_tex(const void *a, const void *b) {
    GLuint ta = ((const t3draw *)a)->tex, tb = ((const t3draw *)b)->tex;
    return ta < tb ? -1 : ta > tb ? 1 : 0;
}

static const dg_image *fimg(lua_State *L, int t, const char *k) {
    lua_getfield(L, t, k);
    const dg_image *img = lua_type(L, -1) == LUA_TSTRING ? dg_lua_image(L, lua_tostring(L, -1)) : NULL;
    lua_pop(L, 1);
    return img;
}

static int l_render(lua_State *L) {
    luaL_checktype(L, 1, LUA_TTABLE);
    double t0 = dg_time_ms();
    if (!t3_on()) { T.nspr = T.nshd = T.nl = 0; lua_pushnumber(L, 0); return 1; }
    t3snap *S = &T.snap[T.si];
    T.si = (T.si + 1) % T3_SNAPS;
    S->used = true;
    S->nv = S->nd = S->nvis = S->nin = 0;
    S->tris = S->chunks = 0;
    const float x = fnum(L, 1, "x", 0), y = fnum(L, 1, "y", 0), z = fnum(L, 1, "z", 10);
    const float yaw = fnum(L, 1, "yaw", 0), pitch = fnum(L, 1, "pitch", 0), roll = fnum(L, 1, "roll", 0);
    float fov = fnum(L, 1, "fov", 1.2f);
    if (!(fov > 0.1f && fov < 3.0f)) fov = 1.2f;
    float nearz = fnum(L, 1, "near", 0.5f), farz = fnum(L, 1, "far", 1500);
    if (!(nearz > 0.01f)) nearz = 0.5f;
    if (!(farz > nearz + 1)) farz = nearz + 1000;
    float R[3], U[3], F[3], focal;
    camera_mats(x, y, z, yaw, pitch, roll, fov, nearz, farz, S->vp, R, U, F, &focal);
    memcpy(T.cam_vp, S->vp, sizeof S->vp);
    memcpy(T.cam_r, R, sizeof R); memcpy(T.cam_u, U, sizeof U); memcpy(T.cam_f, F, sizeof F);
    T.cam_eye[0] = x; T.cam_eye[1] = y; T.cam_eye[2] = z; T.cam_focal = focal; T.cam_ok = true;
    S->eye[0] = x; S->eye[1] = y; S->eye[2] = z;
    const uint32_t fog = fcolor(L, 1, "fog", 0xe6f6ff);
    const float fs = fnum(L, 1, "fogstart", farz * 0.45f), fe = fnum(L, 1, "fogend", farz * 0.97f);
    S->fog[0] = ((fog >> 16) & 255) / 255.0f; S->fog[1] = ((fog >> 8) & 255) / 255.0f; S->fog[2] = (fog & 255) / 255.0f;
    S->fog[3] = clampf(fnum(L, 1, "fogmax", 1), 0, 1);
    S->fogk[0] = fs; S->fogk[1] = 1.0f / (fe - fs > 1 ? fe - fs : 1);
    S->amb[0] = T.amb; S->amb[1] = T.dif;
    S->time = fnum(L, 1, "time", 0);
    S->clear = fcolor(L, 1, "skytop", 0xFFFFFFFFu);
    if (S->clear == 0xFFFFFFFFu) {   // wie m7: oberste Zeile des Himmelsbilds, sonst Nebelfarbe
        const dg_image *sk = fimg(L, 1, "sky");
        S->clear = sk && sk->px && (sk->px[0] >> 24) > 128 ? sk->px[0] & 0xFFFFFF : fog;
    }
    // Himmel: Horizont aus der Neigung; Panorama wie m7 (skyrep Wiederholungen je Umdrehung, Fuß skyoff über dem Horizont)
    const float MK = (float)DG_HD;
    const float hz = DG_H * 0.5f - focal * tanf(pitch);   // Bildzeile des Horizonts (ohne Rollen)
    const uint32_t ground = fcolor(L, 1, "ground", fog);
    S->sky0 = S->nd;
    {
        uint8_t ct[4], cb[4];
        // Boden-Füllung unter dem Horizont (falls das Gelände nicht bis zum Rand reicht) in Nebelfarbe
        rgb8(ct, ground, 1, 255); rgb8(cb, ground, 1, 255);
        if (hz < DG_H) sky_quad(S, T.white, 0, hz > 0 ? hz : 0, DG_W, DG_H, 0.5f, 0.5f, 0.5f, 0.5f, ct, cb);
        const dg_image *sk = fimg(L, 1, "sky"), *sk2 = fimg(L, 1, "sky2");
        const float a = yaw / (2 * 3.14159265f);
        if (sk && sk->px) {
            GLuint t = sky_tex(sk);
            const float rep = fnum(L, 1, "skyrep", 2), off = fnum(L, 1, "skyoff", 0) * MK;
            const float lw = (float)sk->w / img_k(sk), lh = (float)sk->h / img_k(sk);
            const float u0 = a * rep, u1 = u0 + DG_W / (lw * MK);
            const float yb = hz + off, yt = yb - lh * MK;
            rgb8(ct, 0xFFFFFF, 1, 255);
            if (t) sky_quad(S, t, 0, yt, DG_W, yb, u0, 0, u1, 1, ct, ct);
        }
        if (sk2 && sk2->px) {
            GLuint t = sky_tex(sk2);
            const float rep = fnum(L, 1, "sky2rep", 3), off = fnum(L, 1, "sky2off", 0) * MK;
            const float lw = (float)sk2->w / img_k(sk2), lh = (float)sk2->h / img_k(sk2);
            const float u0 = a * rep, u1 = u0 + DG_W / (lw * MK);
            const float yb = hz + off, yt = yb - lh * MK;
            rgb8(ct, 0xFFFFFF, 1, 255);
            if (t) sky_quad(S, t, 0, yt, DG_W, yb + 0.5f, u0, 0, u1, 1, ct, ct);
        }
        const float haze = fnum(L, 1, "haze", 0) * MK;
        if (haze > 0) {   // Dunst über dem Horizont: Nebelfarbe nach oben ausblenden
            rgb8(ct, fog, 1, 0); rgb8(cb, fog, 1, 255);
            sky_quad(S, T.white, 0, hz - haze, DG_W, hz + 1, 0.5f, 0.5f, 0.5f, 0.5f, ct, cb);
        }
    }
    S->nsky = S->nd - S->sky0;
    // sichtbare Blöcke der Netze
    float pl[24];
    frustum(S->vp, pl);
    int g0 = 1, g1 = T3_GROUPS - 1;
    lua_getfield(L, 1, "groups");
    if (lua_istable(L, -1)) {
        lua_rawgeti(L, -1, 1); g0 = clampi((int)lua_tointeger(L, -1), 1, T3_GROUPS - 1); lua_pop(L, 1);
        lua_rawgeti(L, -1, 2); g1 = clampi((int)lua_tointeger(L, -1), g0, T3_GROUPS - 1); lua_pop(L, 1);
    }
    lua_pop(L, 1);
    const float lod_d = fnum(L, 1, "lod", 260);   // ab diesem Abstand (Blockmitte) grobe Geländestufe
    const bool nolod = skip_mask() & 128;
    for (int gi = g0; gi <= g1; gi++) {
        const t3group *g = &T.grp[gi];
        if (!g->used) continue;
        for (int c = 0; c < g->nch && c < 0x8000; c++) {
            const t3chunk *ch = &g->ch[c];
            if (!ch->count || !box_visible(pl, ch->bb)) continue;
            if (!grow((void **)&S->vis, S->nvis + 1, &S->cvis, sizeof(int)) || !grow((void **)&S->vd, S->nvis + 1, &S->cvd, sizeof(float))) break;
            // Abstand: nächster Punkt des Quaders zur Kamera
            const float qx = clampf(x, ch->bb[0], ch->bb[3]), qy = clampf(y, ch->bb[1], ch->bb[4]), qz = clampf(z, ch->bb[2], ch->bb[5]);
            const float d = sqrtf((qx - x) * (qx - x) + (qy - y) * (qy - y) + (qz - z) * (qz - z));
            const int lod = (!nolod && ch->count1 && d > lod_d) ? 1 : 0;
            S->vd[S->nvis] = d;
            S->vis[S->nvis++] = gi << 16 | lod << 15 | c;
            S->chunks++;
            S->tris += (int)(lod ? ch->count1 : ch->count) / 3;
        }
    }
    // Reihenfolge: Straße & Bauten (Gruppen ≥ 10) zuerst – sie decken die nahe Bildmitte –, dann Gelände; je Gruppe vorn nach
    // hinten (früher Tiefentest, wenige Zustandswechsel). Schlüssel = Rang · 1e6 + Abstand. Einfügesortieren (~100 Blöcke).
    for (int i = 0; i < S->nvis; i++) {
        const int gi = S->vis[i] >> 16;
        S->vd[i] += (float)(gi >= 10 ? gi : 100 + gi) * 1e6f;
    }
    for (int i = 1; i < S->nvis; i++) {
        const float d = S->vd[i];
        const int v = S->vis[i];
        int j = i - 1;
        while (j >= 0 && S->vd[j] > d) { S->vd[j + 1] = S->vd[j]; S->vis[j + 1] = S->vis[j]; j--; }
        S->vd[j + 1] = d; S->vis[j + 1] = v;
    }
    // Lampen
    S->nl = T.nl;
    memcpy(S->lp, T.lp, sizeof T.lp);
    memcpy(S->lc, T.lc, sizeof T.lc);
    // feste Deko dazunehmen (Sichtweite, nicht hinter der Kamera)
    if (T.nprop) {
        if (!T.spr) T.spr = malloc(sizeof(t3spr) * T3_MAXSPR);
        const float v2 = farz * farz * 0.64f;
        for (int i = 0; T.spr && i < T.nprop && T.nspr < T3_MAXSPR; i++) {
            const t3spr *sp = &T.prop[i];
            const float dx = sp->x - x, dy = sp->y - y;
            if (dx * dx + dy * dy > v2 || dx * F[0] + dy * F[1] < -40) continue;
            T.spr[T.nspr++] = *sp;
            if (T.prop_sh[i] > 0 && T.nshd < 1024 && dx * dx + dy * dy < 250000) {
                T.shd[T.nshd].x = sp->x; T.shd[T.nshd].y = sp->y; T.shd[T.nshd].z = sp->z; T.shd[T.nshd].r = T.prop_sh[i];
                T.shd[T.nshd].a = 95 / 255.0f;
                T.nshd++;
            }
        }
    }
    // Schatten: waagerechte Scheiben
    S->shd0 = S->nd;
    {
        static const uint8_t C1[4] = {255, 255, 255, 255}, T0[4] = {0, 0, 0, 0};
        for (int i = 0; i < T.nshd; i++) {
            const float sx = T.shd[i].x, sy = T.shd[i].y, sz = T.shd[i].z + 0.05f, r = T.shd[i].r;
            const float dx = sx - x, dy = sy - y;
            if (dx * F[0] + dy * F[1] < -r * 2 || dx * dx + dy * dy > farz * farz) continue;
            uint8_t c[4] = {255, 255, 255, (uint8_t)(T.shd[i].a * 255)};
            (void)C1;
            t3v *q = quad_put(S, T.disc, 1, 0);
            if (!q) break;
            vset(&q[0], sx - r, sy - r, sz, 0, 0, c, T0, 0); vset(&q[1], sx + r, sy - r, sz, 1, 0, c, T0, 0);
            vset(&q[2], sx + r, sy + r, sz, 1, 1, c, T0, 0); vset(&q[3], sx - r, sy + r, sz, 0, 1, c, T0, 0);
        }
    }
    S->nshd = S->nd - S->shd0;
    // Billboards: aufrecht, zur Kamera gedreht (nur um die Hochachse wie Super Mario Kart / MK64)
    S->spr0 = S->nd;
    {
        const float rx = -sinf(yaw), ry = cosf(yaw);
        static const uint8_t T0[4] = {0, 0, 0, 0};
        // erst nach Tiefe sortieren (fern -> nah), dann erzeugen: gleiche Atlas-Seiten hintereinander werden zu einem Draw
        static int order[T3_MAXSPR];
        static float odep[T3_MAXSPR];
        int no = 0;
        for (int i = 0; i < T.nspr; i++) {
            const t3spr *s = &T.spr[i];
            const float depth = (s->x - x) * F[0] + (s->y - y) * F[1] + (s->z - z) * F[2];
            if (depth < nearz * 0.5f - s->h || depth > farz) continue;
            int j = no++;
            while (j > 0 && odep[j - 1] < depth) { odep[j] = odep[j - 1]; order[j] = order[j - 1]; j--; }
            odep[j] = depth; order[j] = i;
        }
        for (int oi = 0; oi < no; oi++) {
            const t3spr *s = &T.spr[order[oi]];
            const float depth = odep[oi];
            g2d_texref tr;
            if (!g2d_image_ref(s->img, false, &tr)) continue;
            const float iw = (float)s->img->w, ih = (float)s->img->h, k = (float)img_k(s->img);
            const float hh = s->h, ww = hh * iw / ih;
            const float piv = s->piv >= 0 ? s->piv * k : ih;    // Fußzeile (Bildpixel)
            const float zb = s->z - hh * (ih - piv) / ih, zt = zb + hh;
            float u0 = tr.u0, u1 = tr.u0 + iw * tr.su, v0 = tr.v0, v1 = tr.v0 + ih * tr.sv;
            if (s->flip) { float t = u0; u0 = u1; u1 = t; }
            uint8_t c[4] = {255, 255, 255, (uint8_t)(s->alpha * 255 + 0.5f)}, tn[4];
            if (s->tintamt > 0) rgb8(tn, s->tint, 1, (uint8_t)clampi(s->tintamt * 255 / 256, 0, 255));
            else memcpy(tn, T0, 4);
            t3v *q = quad_put(S, tr.tex, s->blend == 2 ? 2 : 1, depth);
            if (!q) break;
            const float hx = rx * ww * 0.5f, hy = ry * ww * 0.5f;
            const int8_t nw = s->bright ? -127 : 0;
            vset(&q[0], s->x - hx, s->y - hy, zt, u0, v0, c, tn, nw); vset(&q[1], s->x + hx, s->y + hy, zt, u1, v0, c, tn, nw);
            vset(&q[2], s->x + hx, s->y + hy, zb, u1, v1, c, tn, nw); vset(&q[3], s->x - hx, s->y - hy, zb, u0, v1, c, tn, nw);
        }
    }
    S->nspr = S->nd - S->spr0;
    // g3d-Modelle aus g3d.draw (Weltkoordinaten wie die Billboards)
    {
        const g3d_inst *list;
        int n = g3d_take(&list);
        if (!S->in) S->in = malloc(sizeof(t3inst) * T3_MAXINST);
        for (int i = 0; S->in && i < n && S->nin < T3_MAXINST; i++) {
            const g3d_inst *in = &list[i];
            const float rad = g3d_mesh_radius(in->mesh) * (in->scale > 0 ? in->scale : 1) * 2;
            const float dx = in->a - x, dy = in->b - y, dz = in->c - z;
            const float depth = dx * F[0] + dy * F[1] + dz * F[2];
            if (depth < -rad || depth > farz + rad) continue;
            t3inst *o = &S->in[S->nin++];
            o->mesh = in->mesh;
            const float s = in->scale;
            const float kx = in->sx > 0 ? in->sx : 1, ky = in->sy > 0 ? in->sy : 1, kz = in->sz > 0 ? in->sz : 1;
            // wie g3d_draw_at: erst Rollen (x), dann Neigen (y), dann Gieren (z)
            const float cr = cosf(in->roll), sr = sinf(in->roll), cp = cosf(in->pitch), sp = sinf(in->pitch);
            const float cy = cosf(in->yaw), sy = sinf(in->yaw);
            const float ax[3] = {cp, 0, sp}, ay[3] = {sr * sp, cr, -sr * cp}, az[3] = {-cr * sp, sr, cr * cp};
            const float *A[3] = {ax, ay, az};
            float Rm[9];
            for (int c = 0; c < 3; c++) {
                Rm[c] = A[c][0] * cy - A[c][1] * sy;
                Rm[3 + c] = A[c][0] * sy + A[c][1] * cy;
                Rm[6 + c] = A[c][2];
            }
            const float kk[3] = {kx * s, ky * s, kz * s};
            for (int c = 0; c < 3; c++) {   // Spalte c = Bild der Modellachse c
                o->m[c * 4 + 0] = Rm[c] * kk[c];
                o->m[c * 4 + 1] = Rm[3 + c] * kk[c];
                o->m[c * 4 + 2] = Rm[6 + c] * kk[c];
                o->m[c * 4 + 3] = 0;
            }
            o->m[12] = in->a; o->m[13] = in->b; o->m[14] = in->c; o->m[15] = 1;
            o->mul[0] = o->mul[1] = o->mul[2] = 1;
            o->mul[3] = in->alpha / 255.0f;
            o->blend = in->alpha < 255;
            o->lit = !in->bright;
            if (in->bright) o->mul[0] = o->mul[1] = o->mul[2] = 1.08f;   // leuchtend (Items): ohne Licht, minimal heller
            if (in->tintamt > 0) {
                o->tint[0] = ((in->tint >> 16) & 255) / 255.0f; o->tint[1] = ((in->tint >> 8) & 255) / 255.0f;
                o->tint[2] = (in->tint & 255) / 255.0f; o->tint[3] = in->tintamt / 256.0f;
            } else o->tint[0] = o->tint[1] = o->tint[2] = o->tint[3] = 0;
            S->tris += 12;
        }
    }
    T.st_tris = S->tris; T.st_chunks = S->chunks; T.st_spr = T.nspr; T.st_inst = S->nin;
    T.nspr = T.nshd = T.nl = 0;
    g2d_pass(pass_run, S);
    lua_pushnumber(L, dg_time_ms() - t0);
    return 1;
}

static int l_project(lua_State *L) {
    if (!T.cam_ok) return 0;
    const float px = (float)luaL_checknumber(L, 1) - T.cam_eye[0], py = (float)luaL_checknumber(L, 2) - T.cam_eye[1];
    const float pz = (float)luaL_optnumber(L, 3, 0) - T.cam_eye[2];
    const float f = px * T.cam_f[0] + py * T.cam_f[1] + pz * T.cam_f[2];
    if (f < 0.05f) return 0;
    const float r = px * T.cam_r[0] + py * T.cam_r[1] + pz * T.cam_r[2], u = px * T.cam_u[0] + py * T.cam_u[1] + pz * T.cam_u[2];
    const float sx = DG_W * 0.5f + r * T.cam_focal / f, sy = DG_H * 0.5f - u * T.cam_focal / f;
    const double k = dg_k;
    lua_pushnumber(L, sx / k);
    lua_pushnumber(L, sy / k);
    lua_pushnumber(L, T.cam_focal / f / k);
    lua_pushnumber(L, f);
    return 4;
}

static int l_ok(lua_State *L) {
    lua_pushboolean(L, t3_on());
    return 1;
}

static int l_stats(lua_State *L) {
    lua_pushinteger(L, T.st_tris); lua_pushinteger(L, T.st_chunks); lua_pushinteger(L, T.st_spr); lua_pushinteger(L, T.st_inst);
    return 4;
}

void t3d_reset(void) {
    T.nspr = T.nshd = T.nl = 0;
    free(T.prop); free(T.prop_sh); T.prop = NULL; T.prop_sh = NULL; T.nprop = 0;
    T.cam_ok = false;
    memset(ICACHE, 0, sizeof ICACHE);
    for (int i = 0; i < T3_SNAPS; i++) T.snap[i].used = false;
    T.sun[0] = -0.35f; T.sun[1] = -0.45f; T.sun[2] = 0.82f; T.amb = 0.62f; T.dif = 0.48f;
    {
        float l = sqrtf(T.sun[0] * T.sun[0] + T.sun[1] * T.sun[1] + T.sun[2] * T.sun[2]);
        for (int i = 0; i < 3; i++) T.sun[i] /= l;
    }
    if (!T.ok) return;
    for (int i = 1; i < T3_GROUPS; i++) group_free(&T.grp[i]);
    for (int i = 0; i < G3D_MAX_MESH; i++) model_free(&T.mdl[i]);
    for (int i = 0; i < T3_TEX; i++) if (T.tex[i].tex) { g2d_delete_texture_later(T.tex[i].tex); memset(&T.tex[i], 0, sizeof T.tex[i]); }
    for (int i = 0; i < T3_SKYTEX; i++) if (T.sky[i].tex) { g2d_delete_texture_later(T.sky[i].tex); T.sky[i].tex = 0; T.sky[i].img = NULL; }
    for (int i = 0; i < G3D_MAX_TEX; i++) if (pagetex[i]) { g2d_delete_texture_later(pagetex[i]); pagetex[i] = 0; }
}

static const luaL_Reg api[] = {
    {"ok", l_ok},         {"texture", l_texture}, {"light", l_light},   {"mesh", l_mesh},       {"grid", l_grid},
    {"clear", l_clear},   {"sprite", l_sprite},   {"shadow", l_shadow}, {"lamp", l_lamp},       {"render", l_render},
    {"project", l_project}, {"stats", l_stats},   {"props", l_props},   {NULL, NULL},
};

void t3d_lua_open(lua_State *L) {
    luaL_newlib(L, api);
    lua_setglobal(L, "t3d");
}
