// dgcore – GPU-2D-Renderpfad: Aufzeichnung der gfx_*-Befehle, Texturen/Atlanten, CPU-Ebenen, Abspielen auf der GPU
// (siehe dg_g2d.h, docs/engine/GPU-2D.md).
//
// Ablauf je Bild: gfx_* hängen Ecken (vtx) und Indizes an zwei wachsende Listen und verlängern den letzten Befehl, wenn
// Textur und Blend-Modus passen (Formen ohne Textur passen zu jeder Textur). Bilder werden beim ersten Zeichnen hochgeladen
// (kleine in Atlasseiten, große als eigene Textur), so bleibt die Aufzeichnung gültig, auch wenn das Spiel ein Bild im selben
// Takt wieder freigibt. g2d_render lädt beide Listen einmal hoch und spielt die Befehle ins FBO ab; Post-Effekte, die das Bild
// lesen (Mosaik, Wellen, Schockring, Aberration, Kipp-/Zoom-Kick), kopieren ihren Bereich in eine Hilfstextur und zeichnen ihn
// mit einem Shader zurück. Das FBO bleibt zwischen den Bildern erhalten (wie dg_fb: Spiele ohne gfx.clear sehen das alte Bild).
#include "dg_g2d.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../third_party/lua-5.4.9/src/lauxlib.h"
#include "../third_party/lua-5.4.9/src/lua.h"
#include "dg_gpu.h"

bool g2d_rec;

#define W DG_W
#define H DG_H
#define ATLAS 2048          // Atlasseite (Texel)
#define ATLAS_PAD 2         // Rand je Bild (Kantenpixel wiederholt: keine Nähte bei linearer Filterung)
#define ATLAS_MAXSIDE 256   // größere Bilder bekommen eine eigene Textur
#define ATLAS_PAGES 4       // je Filterart (nächster Punkt / linear): höchstens 4 × 16 MB
#define STRIP_H 1024        // Streifentextur der CPU-Ebenen (W × STRIP_H), je Bild-Parität
#define STRIP_MAX 12
#define TEX_BUDGET (192u << 20)   // Einzeltexturen; darüber werden länger nicht benutzte verdrängt

enum { K_TEX, K_SOLID, K_DISC, K_GLOW, K_ORB, K_LAYER, K_VIG, K_SUB, K_FLOOR };   // Art je Ecke (Shader-Zweig)
enum { B_ALPHA, B_ADD, B_SUB, B_MUL, B_OPAQUE };
enum { C_DRAW, C_CLEAR, C_FX, C_CLIP, C_PASS };
enum { FX_MOSAIC, FX_HAZE, FX_SHOCK, FX_CA, FX_XFORM, FX_DARK, FX_BLUR };

typedef struct { float x, y, u, v; uint8_t c[4], t[4], m[4]; float q0, q1; } vtx;   // 36 Byte; q nur K_SUB (Schrift)
typedef struct { uint8_t type, blend; GLuint tex; uint32_t first, count; int fx; uint32_t kmask; float area; } cmd;   // kmask: Arten (1 << K_…)
typedef struct { int kind, n; float rect[4], clip[4]; float p[2][4]; float l[24][4]; } fxrec;

typedef struct { GLuint tex; int page; float u0, v0, su, sv; unsigned used; bool opaque; } tslot;   // opaque: alle Pixel deckend
// s[0] nächster Punkt, s[1] linear (beide vormultipliziert), s[2] linear und roh (Glyphen-Atlas der weichen Schrift, E3),
// s[3] linear + wiederholt (G2D_TEX_REPEAT, eigene Textur mit Mipmaps)
#define NSLOT 4
typedef struct { const uint32_t *px; int w, h; bool dirty; tslot s[NSLOT]; } tent;
typedef struct { GLuint tex; int x, y, sh; } apage;

static struct {
    bool want, on, gl_ok, gl_failed, sync;
    // Befehlsstrom
    vtx *v; uint32_t nv, cv;
    uint32_t *ix; uint32_t ni, ci;
    cmd *c; int nc, cc;
    fxrec *fx; int nfx, cfx;
    // GL
    GLuint prog, fxprog, vao, evao, vbo[3], ibo[3], fbo, tex, scratch, ffbo, ftex, white;
    size_t vcap[3], icap[3];   // Größe der Puffer (Bytes)
    GLint u_size, u_tex, u_mul;
    GLint f_rect, f_clip, f_size, f_src, f_kind, f_p, f_n;
    int maxtex;
    unsigned frame, last_atlas_reset;
    // Texturen
    tent *te; int nte, cte;
    int *th; int thcap;
    apage ap[2][ATLAS_PAGES]; int nap[2]; bool afull[2];
    GLuint *del; int ndel, cdel;
    size_t tbytes, abytes;
    uint8_t *conv; size_t cconv;
    // CPU-Ebene
    uint32_t *lay, *lay_saved;
    bool lay_on, lay_pending, lay_was_pending;
    GLuint strip[2][STRIP_MAX]; int strip_i, strip_y;
    // Zähler dieses Bildes und Summen fürs Log
    int f_draws, f_layers; double f_lay_ms, f_up_kb, f_lay_kb, f_fill;
    int clip[4]; bool clip_on;   // aktueller Ausschnitt (g2d_clip), gilt bis g2d_clip(0, 0, 0, 0) bzw. Bildende
    uint32_t kmask;   // Arten der Ecken seit dem letzten batch()
    float pend_area;   // Fläche seit dem letzten batch() (DG_G2D_DUMP)
    GLuint warm[64]; int nwarm;   // vorgeladene Texturen: beim nächsten Abspielen einmal benutzen (Panfrost bereitet erst dann vor)
    struct RG { uint32_t nv; float x0, x1, y1; int b, a, n; float ct[3], cb[3]; } rg;   // letzter Zeilenverlauf (g2d_rect)
    int dump;          // DG_G2D_DUMP=n: Befehlsliste von Bild n ins Log
    bool lay_full, lay_touch;     // Ebene ganz durchsuchen (ein Aufruf ohne g2d_layer_touch) / dieser Aufruf hat gemeldet
    int lbx0, lby0, lbx1, lby1;   // gemeldeter Bereich der Ebene (g2d_layer_touch)
    GLuint fast, fbo2;   // schnelles Programm (nur Bild/Fläche); zweites FBO für Post-Pässe (Pingpong, ohne Kopie)
    GLint fu_size, fu_tex, fu_mul, f_quad, cur_mul;
    GLuint blurprog, fast2;   // eigenes Unschärfe-Programm; schnelles Programm ohne Tönung
    GLuint ptex, psolid, pmix;  // schlanke Programme (vormultiplizierte Farbe, ohne MUL)
    GLuint blur4; GLint b4_quad, b4_size, b4_bl, b4_src;
    GLint pt_size, pt_tex, ps_size, pm_size, pm_tex;
    GLint b_quad, b_size, b_src, b_rect, b_bl, b_lim, b_inv, b_n, b_w, f2_size, f2_tex, f2_mul;
    // Eigene GPU-Pässe von Modulen (g2d_pass, z. B. 3D-Welt dg_t3d.c) und gemeinsamer Tiefenpuffer
    struct { g2d_pass_fn fn; void *ctx; } pass[16]; int npass;
    GLuint depth_rb; bool depth_used;
    unsigned skip;   // DG_G2D_SKIP (Messen): 1 = Post-Pässe, 2 = nur Unschärfe, 4 = alle Zeichenläufe
    struct { int frames; double draws, cmds, verts, layers, lay_kb, up_kb, rec_lay_ms, rep_ms, gpu_ms, fill, vbo_ms; } st;
} S;

// --- Shader ---------------------------------------------------------------------------------------------------------
// Bildpixel -> NDC so, dass Zeile 0 des FBO oben im Bild liegt (Textur = Bild von oben nach unten, wie dg_fb).
static const char *VS =
    "in vec2 a_pos;\n"
    "in vec2 a_uv;\n"
    "in vec4 a_col;\n"
    "in vec4 a_tint;\n"
    "in vec4 a_m;\n"
    "in vec2 a_q;\n"
    "uniform vec2 u_size;\n"
    "out vec2 v_uv;\n"
    "out vec4 v_col;\n"
    "out vec4 v_tint;\n"
    "flat out vec4 v_m;\n"
    "out vec2 v_q;\n"
    "void main() {\n"
    "  v_uv = a_uv; v_col = a_col; v_tint = a_tint; v_m = a_m; v_q = a_q;\n"
    "  gl_Position = vec4(a_pos / u_size * 2.0 - 1.0, 0.0, 1.0);\n"
    "}\n";
// Ausgabe vormultipliziert; u_mul: MUL-Blend (DST_COLOR, ZERO) braucht mix(1, Farbe, Deckkraft)
static const char *FS =
    "precision mediump float;\n"
    "in highp vec2 v_uv;\n"
    "in vec4 v_col;\n"
    "in vec4 v_tint;\n"
    "flat in vec4 v_m;\n"
    "in highp vec2 v_q;\n"
    "uniform sampler2D u_tex;\n"
    "uniform int u_mul;\n"
    "out vec4 o;\n"
    "void main() {\n"
    "  int k = int(v_m.x * 255.0 + 0.5);\n"
    "  vec4 c;\n"
    "  if (k == 0) {\n"                                         // Bild (vormultipliziert), Tönung, Farbe × Deckkraft
    "    c = texture(u_tex, v_uv);\n"
    "    c.rgb = mix(c.rgb, v_tint.rgb * c.a, v_tint.a);\n"
    "    c *= vec4(v_col.rgb, 1.0) * v_col.a;\n"
    "  } else if (k == 1) {\n"                                  // Fläche
    "    c = vec4(v_col.rgb, 1.0) * v_col.a;\n"
    "  } else if (k == 2) {\n"                                  // Scheibe, Rand 1 px weich
    "    highp float d = length(v_uv);\n"
    "    float s = clamp((1.0 - d) / max(fwidth(d), 1e-5) + 0.5, 0.0, 1.0);\n"
    "    c = vec4(v_col.rgb, 1.0) * (v_col.a * s);\n"
    "  } else if (k == 3) {\n"                                  // Leuchten wie gfx_glow: (1 - d²)²
    "    float t = max(1.0 - dot(v_uv, v_uv), 0.0);\n"
    "    c = vec4(v_col.rgb, 1.0) * (t * t * v_col.a);\n"
    "  } else if (k == 4) {\n"                                  // Kugel wie gfx_orb
    "    highp float d2 = dot(v_uv, v_uv), d = sqrt(d2);\n"
    "    float s = clamp((1.0 - d) / max(fwidth(d), 1e-5), 0.0, 1.0);\n"
    "    float nz = sqrt(max(1.0 - d2, 0.0));\n"
    "    float dif = max(dot(vec3(v_uv, nz), vec3(-0.48, -0.58, 0.66)), 0.0);\n"
    "    float sp = dif * dif; sp *= sp; sp *= sp; sp *= sp;\n"
    "    float rim = 1.0 - nz; rim = rim * rim * rim;\n"
    "    float lum = v_m.y;\n"
    "    vec3 col = clamp(v_col.rgb * (0.14 + 0.86 * dif) * lum + v_tint.rgb * (rim * 1.4) + vec3(sp * 0.55 * lum), 0.0, 1.0);\n"
    "    c = vec4(col, 1.0) * s;\n"
    "  } else if (k == 5) {\n"                                  // CPU-Ebene: Bytes B, G, R, 255 - Deckkraft
    "    vec4 t = texture(u_tex, v_uv);\n"
    "    c = vec4(t.bgr, 1.0 - t.a);\n"
    "  } else if (k == 6) {\n"                                  // Vignette wie dg_post: t = (d - 0.42) / 1.58, Gewicht t²
    "    float t = clamp((dot(v_uv, v_uv) - 0.42) / 1.58, 0.0, 1.0);\n"
    "    c = vec4(v_col.rgb, 1.0) * (t * t * v_col.a);\n"
    "  } else if (k == 8) {\n"                                  // Boden (m7): projektiv st = uv/q, Nebel aus 1/q, außerhalb Farbe
    "    highp vec2 st = v_uv / v_q.x;\n"
    "    vec4 t = texture(u_tex, st);\n"
    "    if (v_m.y > 0.5 && (st.x < 0.0 || st.y < 0.0 || st.x > 1.0 || st.y > 1.0)) t = vec4(v_tint.rgb, 1.0);\n"
    "    float f = clamp(1.0 / v_q.x - v_q.y, 0.0, 1.0);\n"
    "    c = vec4(mix(t.rgb, v_col.rgb, f), 1.0);\n"
    "  } else {\n"                                              // Glyphe (E3): Deckung = Rot oder aus dem Distanzfeld (Alpha)
    "    vec4 t = texture(u_tex, v_uv);\n"
    "    float cv = v_m.y > 0.5 ? clamp((t.a * 255.0 - 128.0) * v_q.x + v_q.y + 0.5, 0.0, 1.0) : t.r;\n"
    "    c = vec4(v_col.rgb, 1.0) * (cv * v_col.a);\n"
    "  }\n"
    "  if (u_mul == 1) c = vec4(vec3(1.0 - c.a) + c.rgb, 1.0);\n"
    "  o = c;\n"
    "}\n";
// Schnelles Programm für Läufe nur aus Bildern (K_TEX) und Flächen (K_SOLID): ohne Verzweigungskette
static const char *FS_FAST =
    "precision mediump float;\n"
    "in highp vec2 v_uv;\n"
    "in vec4 v_col;\n"
    "in vec4 v_tint;\n"
    "flat in vec4 v_m;\n"
    "uniform sampler2D u_tex;\n"
    "uniform int u_mul;\n"
    "out vec4 o;\n"
    "void main() {\n"
    "  vec4 c = v_m.x > 0.002 ? vec4(1.0) : texture(u_tex, v_uv);\n"
    "  c.rgb = mix(c.rgb, v_tint.rgb * c.a, v_tint.a);\n"
    "  c *= vec4(v_col.rgb, 1.0) * v_col.a;\n"
    "  if (u_mul == 1) c = vec4(vec3(1.0 - c.a) + c.rgb, 1.0);\n"
    "  o = c;\n"
    "}\n";
// Vormultiplizierte Farbe schon im Vertex-Shader (für die schlanken Programme unten)
static const char *VS_PM =
    "in vec2 a_pos;\n"
    "in vec2 a_uv;\n"
    "in vec4 a_col;\n"
    "in vec4 a_tint;\n"
    "in vec4 a_m;\n"
    "in vec2 a_q;\n"
    "uniform vec2 u_size;\n"
    "out vec2 v_uv;\n"
    "out mediump vec4 v_col;\n"
    "flat out mediump float v_k;\n"
    "void main() {\n"
    "  v_uv = a_uv; v_col = vec4(a_col.rgb * a_col.a, a_col.a); v_k = a_m.x;\n"
    "  gl_Position = vec4(a_pos / u_size * 2.0 - 1.0, 0.0, 1.0);\n"
    "}\n";
static const char *FS_TEXONLY =   // Lauf nur aus Bildern
    "precision mediump float;\n"
    "in highp vec2 v_uv;\n"
    "in vec4 v_col;\n"
    "uniform sampler2D u_tex;\n"
    "out vec4 o;\n"
    "void main() { o = texture(u_tex, v_uv) * v_col; }\n";
static const char *FS_SOLIDONLY =   // Lauf nur aus Flächen
    "precision mediump float;\n"
    "in vec4 v_col;\n"
    "out vec4 o;\n"
    "void main() { o = v_col; }\n";
static const char *FS_MIX =   // Bilder und Flächen gemischt (Fläche: Art 1)
    "precision mediump float;\n"
    "in highp vec2 v_uv;\n"
    "in vec4 v_col;\n"
    "flat in float v_k;\n"
    "uniform sampler2D u_tex;\n"
    "out vec4 o;\n"
    "void main() { o = (v_k > 0.002 ? vec4(1.0) : texture(u_tex, v_uv)) * v_col; }\n";
// Wie FS_FAST, ohne Tönung (eine Interpolation weniger je Pixel): Läufe ohne tint/silhouette
static const char *FS_FAST2 =
    "precision mediump float;\n"
    "in highp vec2 v_uv;\n"
    "in vec4 v_col;\n"
    "flat in vec4 v_m;\n"
    "uniform sampler2D u_tex;\n"
    "uniform int u_mul;\n"
    "out vec4 o;\n"
    "void main() {\n"
    "  vec4 c = v_m.x > 0.002 ? vec4(1.0) : texture(u_tex, v_uv);\n"
    "  c *= vec4(v_col.rgb, 1.0) * v_col.a;\n"
    "  if (u_mul == 1) c = vec4(vec3(1.0 - c.a) + c.rgb, 1.0);\n"
    "  o = c;\n"
    "}\n";
// Post-Pässe: Viereck u_quad (Dunkelheit: nur ihr Bereich, sonst ganzes Bild ins zweite FBO); Effekt im Rechteck u_rect,
// außerhalb unverändert durchgereicht; u_src = aktuelles Bild (nur innerhalb u_clip gelesen)
static const char *FXVS =
    "uniform vec4 u_quad;\n"
    "uniform vec2 u_size;\n"
    "void main() {\n"
    "  vec2 k = vec2(float(gl_VertexID & 1), float(gl_VertexID >> 1));\n"
    "  vec2 p = mix(u_quad.xy, u_quad.zw, k);\n"
    "  gl_Position = vec4(p / u_size * 2.0 - 1.0, 0.0, 1.0);\n"
    "}\n";
static const char *FXFS =
    "uniform vec4 u_rect;\n"
    "uniform sampler2D u_src;\n"
    "uniform int u_kind;\n"
    "uniform int u_n;\n"
    "uniform vec4 u_p[26];\n"
    "uniform vec4 u_clip;\n"
    "uniform vec2 u_size;\n"
    "out vec4 o;\n"
    "vec4 at(vec2 q) {\n"                                          // Pixel (q = beliebiger Punkt im Pixel), Rand wiederholt
    "  vec2 c = clamp(floor(q), u_clip.xy, u_clip.zw);\n"
    "  return texelFetch(u_src, ivec2(c), 0);\n"
    "}\n"
    "void main() {\n"
    "  vec2 p = gl_FragCoord.xy;\n"                                // Pixelmitte, Zeile 0 = oben
    "  if (u_kind != 5 && (p.x < u_rect.x || p.y < u_rect.y || p.x > u_rect.z || p.y > u_rect.w)) {\n"
    "    o = texelFetch(u_src, ivec2(p), 0);\n"
    "    return;\n"
    "  }\n"
    "  vec2 f = floor(p);\n"
    "  if (u_kind == 0) {\n"                                       // Mosaik: n, y0
    "    float n = u_p[0].x, y0 = u_p[0].y;\n"
    "    o = at(vec2(floor(f.x / n) * n, y0 + floor((f.y - y0) / n) * n) + 0.5);\n"
    "  } else if (u_kind == 1) {\n"                                // Wellen: amp, freq, phase, maxoff
    "    float off = clamp(floor(u_p[0].x * sin(f.y * u_p[0].y + u_p[0].z) + 0.5), -u_p[0].w, u_p[0].w);\n"
    "    o = at(vec2(f.x - off, f.y) + 0.5);\n"
    "  } else if (u_kind == 2) {\n"                                // Schockring: cx, cy, R, w | amp, Farbsaum
    "    vec2 d = p - u_p[0].xy;\n"
    "    float r = length(d), R = u_p[0].z, w = u_p[0].w, amp = u_p[1].x, kk = u_p[1].y;\n"
    "    if (r < max(R - w, 0.0) || r > R + w || r < 0.5) { o = at(p); return; }\n"
    "    float off = amp * sin(3.14159265 * (r - R) / w);\n"
    "    vec2 u = d / r;\n"
    "    vec4 q = at(p - u * off);\n"
    "    if (abs(off) >= 1.5 * kk) {\n"
    "      float s = off > 0.0 ? kk : -kk;\n"
    "      q.r = at(p - u * (off + s)).r;\n"
    "      q.b = at(p - u * (off - s)).b;\n"
    "    }\n"
    "    o = q;\n"
    "  } else if (u_kind == 3) {\n"                                // Aberration: px
    "    float off = floor(u_p[0].x * (f.x - u_size.x * 0.5 + 0.5) / (u_size.x * 0.5) + 0.5);\n"
    "    o = vec4(at(vec2(f.x + off, f.y) + 0.5).r, at(p).g, at(vec2(f.x - off, f.y) + 0.5).b, 1.0);\n"
    "  } else if (u_kind == 4) {\n"                                // Affin: cx, cy, cos/z, sin/z | dx, dy (bilinear)
    "    vec2 c = u_p[0].xy;\n"
    "    vec2 q = p - c - u_p[1].xy;\n"
    "    vec2 s = c + vec2(u_p[0].z * q.x - u_p[0].w * q.y, u_p[0].w * q.x + u_p[0].z * q.y);\n"
    "    s = clamp(s, u_clip.xy + 0.5, u_clip.zw + 0.5);\n"
    "    o = texture(u_src, s / u_size);\n"
    "  } else if (u_kind == 6) {\n"                               // Box-Unschärfe: Länge L, Richtung (1,0)/(0,1)
    "    float L = u_p[0].x;\n"
    "    vec2 dir = u_p[0].yz;\n"
    "    vec2 q0 = f + dir * (-floor(L * 0.5));\n"              // Box [q0, q0 + L) in Pixelkanten
    "    float n = min(ceil(L * 0.5), 6.0);\n"                   // höchstens 6 bilineare Zugriffe (Mali-G31: Füllrate)
    "    vec4 acc = vec4(0.0);\n"
    "    for (int j = 0; j < 6; j++) {\n"
    "      if (float(j) >= n) break;\n"
    "      vec2 m = clamp(q0 + dir * ((float(j) + 0.5) * L / n), u_clip.xy + 0.5, u_clip.zw + 0.5);\n"
    "      acc += texture(u_src, m / u_size);\n"
    "    }\n"
    "    o = vec4((acc / n).rgb, 1.0);\n"
    "  } else {\n"                                                 // Dunkelheit mit Lichtkreisen (post.light)
    "    float best = 0.0;\n"
    "    for (int i = 0; i < 24; i++) {\n"
    "      if (i >= u_n) break;\n"
    "      vec4 l = u_p[2 + i];\n"
    "      float dd = length(p - l.xy);\n"
    "      if (dd < l.z + 0.5) {\n"
    "        float v = u_p[1].x > 0.0 ? (l.z - dd) / u_p[1].x : clamp(l.z - dd + 0.5, 0.0, 1.0);\n"
    "        best = max(best, clamp(v, 0.0, 1.0));\n"
    "      }\n"
    "    }\n"
    "    float a = u_p[0].w * (1.0 - best);\n"
    "    o = vec4(u_p[0].rgb * a, a);\n"
    "  }\n"
    "}\n";

// Unschärfe mit genau 4 Zugriffen, Koordinaten fertig aus dem Vertex-Shader (keine Rechnung je Pixel: auf dem Mali-G31
// kostete die allgemeine Schleife ~5 ms je Bild). Rand über GL_CLAMP_TO_EDGE (wie die CPU am Zeilenende).
static const char *BLUR4VS =
    "uniform vec4 u_quad;\n"
    "uniform vec2 u_size;\n"
    "uniform vec4 u_bl;\n"                                      // Start (px), Schritt (px), Richtung
    "out vec2 v0;\n"
    "out vec2 v1;\n"
    "out vec2 v2;\n"
    "out vec2 v3;\n"
    "void main() {\n"
    "  vec2 k = vec2(float(gl_VertexID & 1), float(gl_VertexID >> 1));\n"
    "  vec2 p = mix(u_quad.xy, u_quad.zw, k);\n"
    "  vec2 inv = 1.0 / u_size, d = u_bl.zw * u_bl.y;\n"
    "  vec2 b = p + u_bl.zw * (u_bl.x - 0.5);\n"               // Pixelmitte i + 0.5 -> Pixelkante i + Start
    "  v0 = b * inv; v1 = (b + d) * inv; v2 = (b + 2.0 * d) * inv; v3 = (b + 3.0 * d) * inv;\n"
    "  gl_Position = vec4(p / u_size * 2.0 - 1.0, 0.0, 1.0);\n"
    "}\n";
static const char *BLUR4FS =
    "precision mediump float;\n"
    "in highp vec2 v0;\n"
    "in highp vec2 v1;\n"
    "in highp vec2 v2;\n"
    "in highp vec2 v3;\n"
    "uniform sampler2D u_src;\n"
    "out vec4 o;\n"
    "void main() {\n"
    "  vec4 a = texture(u_src, v0) + texture(u_src, v1) + texture(u_src, v2) + texture(u_src, v3);\n"
    "  o = vec4(a.rgb * 0.25, 1.0);\n"
    "}\n";
static const char *BLURFS =
    "precision mediump float;\n"
    "uniform sampler2D u_src;\n"
    "uniform highp vec4 u_rect;\n"                               // Bereich (nur y genutzt, Breite = Bild)
    "uniform highp vec4 u_bl;\n"                                 // Start (px längs), Schritt (px), Richtung x, y
    "uniform highp vec4 u_lim;\n"                                // Klemmung der Abtastpunkte (Pixelmitten)
    "uniform highp vec2 u_inv;\n"                                // 1 / Bildgröße
    "uniform int u_n;\n"
    "uniform float u_w;\n"                                       // 1 / n
    "out vec4 o;\n"
    "void main() {\n"
    "  highp vec2 p = gl_FragCoord.xy;\n"
    "  if (p.y < u_rect.y || p.y > u_rect.w) { o = texelFetch(u_src, ivec2(p), 0); return; }\n"
    "  highp vec2 d = u_bl.zw;\n"
    "  highp vec2 m = floor(p) + d * u_bl.x;\n"
    "  highp vec2 st = d * u_bl.y;\n"
    "  vec4 acc = vec4(0.0);\n"
    "  for (int j = 0; j < 6; j++) {\n"
    "    if (j >= u_n) break;\n"
    "    acc += texture(u_src, clamp(m, u_lim.xy, u_lim.zw) * u_inv);\n"
    "    m += st;\n"
    "  }\n"
    "  o = vec4(acc.rgb * u_w, 1.0);\n"
    "}\n";

// --- Hilfen ---------------------------------------------------------------------------------------------------------
static inline int clampi(int v, int lo, int hi) { return v < lo ? lo : v > hi ? hi : v; }
static inline float clampf(float v, float lo, float hi) { return v < lo ? lo : v > hi ? hi : v; }

void g2d_unsupported(const char *what) {
    static const char *seen[48];
    static int n;
    for (int i = 0; i < n; i++) if (seen[i] == what || !strcmp(seen[i], what)) return;
    if (n < 48) seen[n++] = what;
    dg_log("g2d: %s auf der GPU nicht umgesetzt – übersprungen", what);
}

static bool grow(void **p, int need, int *cap, size_t sz) {
    if (need <= *cap) return true;
    int c = *cap ? *cap : 256;
    while (c < need) c *= 2;
    void *q = realloc(*p, (size_t)c * sz);
    if (!q) return false;
    *p = q;
    *cap = c;
    return true;
}

static void defer_delete(GLuint t) {
    if (!t) return;
    if (!grow((void **)&S.del, S.ndel + 1, &S.cdel, sizeof *S.del)) return;
    S.del[S.ndel++] = t;
}

// --- GL-Ressourcen ----------------------------------------------------------------------------------------------------
static GLuint make_tex(int w, int h, bool linear, const void *px) {
    GLuint t = 0;
    dg_gl.glGenTextures(1, &t);
    dg_gl.glBindTexture(GL_TEXTURE_2D, t);
    dg_gl.glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
    dg_gl.glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);
    dg_gl.glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, px);
    dg_gl.glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, linear ? GL_LINEAR : GL_NEAREST);
    dg_gl.glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, linear ? GL_LINEAR : GL_NEAREST);
    dg_gl.glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    dg_gl.glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    return t;
}

static bool gl_init(void) {
    if (S.gl_ok) return true;
    if (S.gl_failed || !dg_gpu_on()) return false;
    static const char *const attrs[] = {"a_pos", "a_uv", "a_col", "a_tint", "a_m", "a_q", NULL};
    dg_gpu_defines("");
    S.prog = dg_gpu_program("g2d", VS, FS, attrs);
    S.fxprog = S.prog ? dg_gpu_program("g2d-fx", FXVS, FXFS, NULL) : 0;
    if (!S.prog || !S.fxprog) {
        if (S.prog) dg_gl.glDeleteProgram(S.prog);
        S.prog = 0;
        S.gl_failed = true;
        dg_log("g2d: Shader fehlen – bleibt aus");
        return false;
    }
    S.u_size = dg_gl.glGetUniformLocation(S.prog, "u_size");
    S.u_tex = dg_gl.glGetUniformLocation(S.prog, "u_tex");
    S.u_mul = dg_gl.glGetUniformLocation(S.prog, "u_mul");
    S.fast = dg_gpu_program("g2d-schnell", VS, FS_FAST, attrs);   // fehlt es, läuft alles über das volle Programm
    if (S.fast) {
        S.fu_size = dg_gl.glGetUniformLocation(S.fast, "u_size");
        S.fu_tex = dg_gl.glGetUniformLocation(S.fast, "u_tex");
        S.fu_mul = dg_gl.glGetUniformLocation(S.fast, "u_mul");
    }
    S.f_quad = dg_gl.glGetUniformLocation(S.fxprog, "u_quad");
    S.blur4 = dg_gpu_program("g2d-unschaerfe4", BLUR4VS, BLUR4FS, NULL);
    if (S.blur4) {
        S.b4_quad = dg_gl.glGetUniformLocation(S.blur4, "u_quad");
        S.b4_size = dg_gl.glGetUniformLocation(S.blur4, "u_size");
        S.b4_bl = dg_gl.glGetUniformLocation(S.blur4, "u_bl");
        S.b4_src = dg_gl.glGetUniformLocation(S.blur4, "u_src");
    }
    S.blurprog = dg_gpu_program("g2d-unschaerfe", FXVS, BLURFS, NULL);
    if (S.blurprog) {
        S.b_quad = dg_gl.glGetUniformLocation(S.blurprog, "u_quad");
        S.b_size = dg_gl.glGetUniformLocation(S.blurprog, "u_size");
        S.b_src = dg_gl.glGetUniformLocation(S.blurprog, "u_src");
        S.b_rect = dg_gl.glGetUniformLocation(S.blurprog, "u_rect");
        S.b_bl = dg_gl.glGetUniformLocation(S.blurprog, "u_bl");
        S.b_lim = dg_gl.glGetUniformLocation(S.blurprog, "u_lim");
        S.b_inv = dg_gl.glGetUniformLocation(S.blurprog, "u_inv");
        S.b_n = dg_gl.glGetUniformLocation(S.blurprog, "u_n");
        S.b_w = dg_gl.glGetUniformLocation(S.blurprog, "u_w");
    }
    S.ptex = dg_gpu_program("g2d-bild", VS_PM, FS_TEXONLY, attrs);
    S.psolid = dg_gpu_program("g2d-flaeche", VS_PM, FS_SOLIDONLY, attrs);
    S.pmix = dg_gpu_program("g2d-gemischt", VS_PM, FS_MIX, attrs);
    if (S.ptex) { S.pt_size = dg_gl.glGetUniformLocation(S.ptex, "u_size"); S.pt_tex = dg_gl.glGetUniformLocation(S.ptex, "u_tex"); }
    if (S.psolid) S.ps_size = dg_gl.glGetUniformLocation(S.psolid, "u_size");
    if (S.pmix) { S.pm_size = dg_gl.glGetUniformLocation(S.pmix, "u_size"); S.pm_tex = dg_gl.glGetUniformLocation(S.pmix, "u_tex"); }
    S.fast2 = dg_gpu_program("g2d-schnell2", VS, FS_FAST2, attrs);
    if (S.fast2) {
        S.f2_size = dg_gl.glGetUniformLocation(S.fast2, "u_size");
        S.f2_tex = dg_gl.glGetUniformLocation(S.fast2, "u_tex");
        S.f2_mul = dg_gl.glGetUniformLocation(S.fast2, "u_mul");
    }
    S.f_rect = dg_gl.glGetUniformLocation(S.fxprog, "u_rect");
    S.f_clip = dg_gl.glGetUniformLocation(S.fxprog, "u_clip");
    S.f_size = dg_gl.glGetUniformLocation(S.fxprog, "u_size");
    S.f_src = dg_gl.glGetUniformLocation(S.fxprog, "u_src");
    S.f_kind = dg_gl.glGetUniformLocation(S.fxprog, "u_kind");
    S.f_p = dg_gl.glGetUniformLocation(S.fxprog, "u_p");
    S.f_n = dg_gl.glGetUniformLocation(S.fxprog, "u_n");
    GLint mt = 0;
    dg_gl.glGetIntegerv(GL_MAX_TEXTURE_SIZE, &mt);
    S.maxtex = mt > 0 ? mt : 2048;
    dg_gl.glGenVertexArrays(1, &S.vao);
    dg_gl.glGenVertexArrays(1, &S.evao);
    dg_gl.glGenBuffers(3, S.vbo);
    dg_gl.glGenBuffers(3, S.ibo);
    S.tex = make_tex(W, H, true, NULL);
    S.scratch = make_tex(W, H, true, NULL);
    static const uint32_t white = 0xFFFFFFFFu;
    S.white = make_tex(1, 1, false, &white);
    dg_gl.glGenFramebuffers(1, &S.fbo);
    dg_gl.glBindFramebuffer(GL_FRAMEBUFFER, S.fbo);
    dg_gl.glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, S.tex, 0);
    dg_gl.glGenFramebuffers(1, &S.fbo2);
    dg_gl.glBindFramebuffer(GL_FRAMEBUFFER, S.fbo2);
    dg_gl.glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, S.scratch, 0);
    bool ok2 = dg_gl.glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE;
    dg_gl.glBindFramebuffer(GL_FRAMEBUFFER, S.fbo);
    if (!ok2 || dg_gl.glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) {
        dg_log("g2d: FBO unvollständig – bleibt aus");
        dg_gl.glBindFramebuffer(GL_FRAMEBUFFER, 0);
        S.gl_failed = true;
        return false;
    }
    dg_gl.glDisable(GL_SCISSOR_TEST);
    dg_gl.glClearColor(0, 0, 0, 1);
    dg_gl.glClear(GL_COLOR_BUFFER_BIT);
    dg_gl.glBindFramebuffer(GL_FRAMEBUFFER, 0);
    const char *sy = getenv("DG_G2D_SYNC");
    S.sync = sy && *sy && atoi(sy) != 0;
    const char *sk = getenv("DG_G2D_SKIP");   // Messen: Teile weglassen, z. B. DG_G2D_SKIP=fx | blur | draw (Komma-Liste)
    S.skip = 0;
    if (sk && strstr(sk, "fx")) S.skip |= 1;
    if (sk && strstr(sk, "blur")) S.skip |= 2;
    if (sk && strstr(sk, "draw")) S.skip |= 4;
    if (S.skip) dg_log("g2d: DG_G2D_SKIP=%s (nur zum Messen)", sk);
    const char *du = getenv("DG_G2D_DUMP");
    S.dump = du && *du ? atoi(du) : 0;
    S.gl_ok = true;
    dg_log("g2d: bereit (FBO %dx%d, max. Textur %d, Atlas %d², %s)", W, H, S.maxtex, ATLAS,
           S.sync ? "DG_G2D_SYNC: GPU-Zeit gemessen" : "ohne Synchronisierung");
    return true;
}

// --- Befehlsstrom ---------------------------------------------------------------------------------------------------
static void layer_flush(void);

// Platz für nv Ecken und ni Indizes; vorher wartende CPU-Ebene einreihen (Reihenfolge)
static bool reserve(int nv, int ni) {
    if (S.lay_pending) layer_flush();
    int cv = (int)S.cv, ci = (int)S.ci;
    if (!grow((void **)&S.v, (int)S.nv + nv, &cv, sizeof(vtx)) || !grow((void **)&S.ix, (int)S.ni + ni, &ci, sizeof(uint32_t))) return false;
    S.cv = (uint32_t)cv; S.ci = (uint32_t)ci;
    return true;
}

static void batch(GLuint tex, int blend, uint32_t first, uint32_t count) {
    cmd *l = S.nc ? &S.c[S.nc - 1] : NULL;
    const uint32_t km = S.kmask;
    S.kmask = 0;
    // Großflächige Arten mit teurem Shader (Vignette) nicht mit schnellen Läufen mischen: sonst rechnet der ganze Lauf das volle
    // Programm (Mali-G31 MC1: deutlich langsamer je Pixel)
    const uint32_t heavy = 1u << K_VIG;
    const bool split = l && ((km & heavy) != 0) != ((l->kmask & heavy) != 0);
    if (l && !split && l->type == C_DRAW && l->blend == blend && (!tex || !l->tex || l->tex == tex) && l->first + l->count == first) {
        if (tex) l->tex = tex;
        l->count += count;
        l->kmask |= km;
        l->area += S.pend_area;
        S.pend_area = 0;
        return;
    }
    if (!grow((void **)&S.c, S.nc + 1, &S.cc, sizeof(cmd))) return;
    S.c[S.nc++] = (cmd){C_DRAW, (uint8_t)blend, tex, first, count, -1, km, S.pend_area};
    S.pend_area = 0;
}

static inline void put(float x, float y, float u, float v, const uint8_t c[4], const uint8_t t[4], int kind, int p1) {
    vtx *q = &S.v[S.nv++];
    q->x = x; q->y = y; q->u = u; q->v = v;
    memcpy(q->c, c, 4);
    memcpy(q->t, t, 4);
    q->m[0] = (uint8_t)kind; q->m[1] = (uint8_t)p1; q->m[2] = q->m[3] = 0;
    q->q0 = q->q1 = 0;
    S.kmask |= 1u << kind | (t[3] ? 0x80000000u : 0);
}

// Deckende Vierecke ab dieser Fläche (Bildpixel) ohne Blending: Mali verwirft Verdecktes (Forward Pixel Kill) und spart das
// Mischen; kleinere bleiben im Lauf (jeder zusätzliche Draw-Call kostet auf Panfrost ~0,1 ms CPU)
#define OPAQUE_MIN 16384.0f
static float quad_area(const float xy[8]) {
    float a = 0;
    for (int i = 0, j = 3; i < 4; j = i++) a += xy[2 * j] * xy[2 * i + 1] - xy[2 * i] * xy[2 * j + 1];
    return fabsf(a) * 0.5f;
}

// Viereck: Ecken links oben, rechts oben, rechts unten, links unten
// Füllfläche (Begrenzungsrechteck im Bild) fürs Log: wie viele Bildschirme je Bild gezeichnet werden (Überzeichnung)
static void fill_add(const float xy[8]) {
    float x0 = xy[0], x1 = xy[0], y0 = xy[1], y1 = xy[1];
    for (int i = 1; i < 4; i++) {
        x0 = fminf(x0, xy[2 * i]); x1 = fmaxf(x1, xy[2 * i]); y0 = fminf(y0, xy[2 * i + 1]); y1 = fmaxf(y1, xy[2 * i + 1]);
    }
    x0 = fmaxf(x0, 0); y0 = fmaxf(y0, 0); x1 = fminf(x1, (float)W); y1 = fminf(y1, (float)H);
    if (x1 > x0 && y1 > y0) { S.f_fill += (double)(x1 - x0) * (y1 - y0); S.pend_area += (x1 - x0) * (y1 - y0); }
}

static void quad(GLuint tex, int blend, const float xy[8], const float uv[8], const uint8_t c[4], const uint8_t t[4], int kind, int p1) {
    if (!reserve(4, 6)) return;
    fill_add(xy);
    uint32_t b = S.nv, first = S.ni;
    for (int i = 0; i < 4; i++) put(xy[2 * i], xy[2 * i + 1], uv[2 * i], uv[2 * i + 1], c, t, kind, p1);
    uint32_t *ix = S.ix + S.ni;
    ix[0] = b; ix[1] = b + 1; ix[2] = b + 2; ix[3] = b; ix[4] = b + 2; ix[5] = b + 3;
    S.ni += 6;
    batch(tex, blend, first, 6);
}

static void rect_q(float x0, float y0, float x1, float y1, float u0, float v0, float u1, float v1, GLuint tex, int blend,
                   const uint8_t c[4], const uint8_t t[4], int kind, int p1) {
    const float xy[8] = {x0, y0, x1, y0, x1, y1, x0, y1}, uv[8] = {u0, v0, u1, v0, u1, v1, u0, v1};
    quad(tex, blend, xy, uv, c, t, kind, p1);
}

static const uint8_t T0[4] = {0, 0, 0, 0};

static inline void rgba(uint8_t o[4], uint32_t rgb, int a) {
    o[0] = (uint8_t)(rgb >> 16); o[1] = (uint8_t)(rgb >> 8); o[2] = (uint8_t)rgb; o[3] = (uint8_t)clampi(a, 0, 255);
}

// dg_blend -> GPU-Blend; HALF = ALPHA mit halber Deckkraft
static int bmode(dg_blend m, int *alpha) {
    switch (m) {
    case DG_BLEND_ADD: return B_ADD;
    case DG_BLEND_SUB: return B_SUB;
    case DG_BLEND_MUL: return B_MUL;
    case DG_BLEND_HALF: *alpha >>= 1; return B_ALPHA;
    default: return B_ALPHA;
    }
}

// --- Texturen -------------------------------------------------------------------------------------------------------
static uint32_t phash(const void *p) {
    uint64_t v = (uint64_t)(uintptr_t)p;
    v ^= v >> 29;
    return (uint32_t)(v * 0x9E3779B97F4A7C15ull >> 32);
}

static int te_find(const uint32_t *px) {
    if (!S.thcap || !px) return -1;
    uint32_t m = (uint32_t)S.thcap - 1;
    for (uint32_t h = phash(px) & m;; h = (h + 1) & m) {
        int i = S.th[h];
        if (i < 0) return -1;
        if (S.te[i].px == px) return i;
    }
}

// Tabelle neu aufbauen; gelöschte Einträge (px == NULL) fallen dabei weg
static bool th_rebuild(int cap) {
    int j = 0;
    for (int i = 0; i < S.nte; i++) if (S.te[i].px) S.te[j++] = S.te[i];
    S.nte = j;
    while (cap < (S.nte + 1) * 2) cap *= 2;
    int *h = malloc((size_t)cap * sizeof *h);
    if (!h) return false;
    for (int i = 0; i < cap; i++) h[i] = -1;
    uint32_t m = (uint32_t)cap - 1;
    for (int i = 0; i < S.nte; i++) {
        uint32_t k = phash(S.te[i].px) & m;
        while (h[k] >= 0) k = (k + 1) & m;
        h[k] = i;
    }
    free(S.th);
    S.th = h;
    S.thcap = cap;
    return true;
}

static int te_add(const dg_image *img) {
    if ((S.nte + 1) * 4 > S.thcap * 3 && !th_rebuild(S.thcap ? S.thcap * 2 : 512)) return -1;
    if (!grow((void **)&S.te, S.nte + 1, &S.cte, sizeof(tent))) return -1;
    int i = S.nte++;
    memset(&S.te[i], 0, sizeof(tent));
    S.te[i].px = img->px; S.te[i].w = img->w; S.te[i].h = img->h;
    uint32_t m = (uint32_t)S.thcap - 1, k = phash(img->px) & m;
    while (S.th[k] >= 0) k = (k + 1) & m;
    S.th[k] = i;
    return i;
}

static void slot_drop(tent *e, int lin) {
    tslot *s = &e->s[lin];
    if (s->tex && s->page < 0) {
        defer_delete(s->tex);
        S.tbytes -= (size_t)e->w * e->h * 4;
    }
    s->tex = 0;
}

void g2d_image_forget(const uint32_t *px) {
    int i = te_find(px);
    if (i < 0) return;
    for (int l = 0; l < NSLOT; l++) slot_drop(&S.te[i], l);
    S.te[i].px = NULL;   // bleibt als Grabstein in der Tabelle bis zum nächsten Neuaufbau
}

void g2d_image_dirty(const dg_image *img) {
    int i = img ? te_find(img->px) : -1;
    if (i >= 0) S.te[i].dirty = true;
}

// Bild vormultipliziert als RGBA-Bytes, mit pad Pixeln wiederholtem Rand
typedef struct { const dg_image *img; int pad, bw, bh; bool raw; uint8_t *out; bool transp[8]; } conv_job;

static void conv_rows(const conv_job *J, int ya, int yb, bool *transp) {
    const dg_image *img = J->img;
    uint32_t amin = 255;
    for (int y = ya; y < yb; y++) {
        const uint32_t *row = img->px + (size_t)clampi(y - J->pad, 0, img->h - 1) * img->w;
        uint8_t *o = J->out + (size_t)y * J->bw * 4;
        for (int x = 0; x < J->bw; x++, o += 4) {
            uint32_t p = row[J->pad ? clampi(x - J->pad, 0, img->w - 1) : x], a = p >> 24;
            if (a < amin) amin = a;
            if (a == 255 || J->raw) { o[0] = (uint8_t)(p >> 16); o[1] = (uint8_t)(p >> 8); o[2] = (uint8_t)p; o[3] = (uint8_t)a; }
            else {   // c·a/255 gerundet: ((c·a + 128)·257) >> 16
                o[0] = (uint8_t)(((((p >> 16) & 255) * a + 128) * 257) >> 16);
                o[1] = (uint8_t)(((((p >> 8) & 255) * a + 128) * 257) >> 16);
                o[2] = (uint8_t)((((p & 255) * a + 128) * 257) >> 16);
                o[3] = (uint8_t)a;
            }
        }
    }
    if (amin < 255) *transp = true;
}

static void conv_strip(int i, void *ctx) {
    conv_job *J = ctx;
    conv_rows(J, J->bh * i / 8, J->bh * (i + 1) / 8, &J->transp[i]);
}

static bool conv_opaque;   // letztes convert(): alle Pixel deckend

// Mipmaps auf der CPU (glGenerateMipmap kostet auf Panfrost über eine Sekunde für ein großes Atlasbild): je Stufe 2×2-Mittel
// der vormultiplizierten Bytes, Zeilen auf allen Kernen, dann glTexImage2D je Stufe. src wird überschrieben (Pingpong mit dst).
typedef struct { const uint8_t *src; uint8_t *dst; int sw, sh, dw, dh; } mip_job;

static void mip_strip(int i, void *ctx) {
    const mip_job *J = ctx;
    for (int y = J->dh * i / 8; y < J->dh * (i + 1) / 8; y++) {
        const int y0 = 2 * y < J->sh ? 2 * y : J->sh - 1, y1 = 2 * y + 1 < J->sh ? 2 * y + 1 : J->sh - 1;
        const uint8_t *r0 = J->src + (size_t)y0 * J->sw * 4, *r1 = J->src + (size_t)y1 * J->sw * 4;
        uint8_t *o = J->dst + (size_t)y * J->dw * 4;
        for (int x = 0; x < J->dw; x++, o += 4) {
            const int x0 = (2 * x < J->sw ? 2 * x : J->sw - 1) * 4, x1 = (2 * x + 1 < J->sw ? 2 * x + 1 : J->sw - 1) * 4;
            for (int c = 0; c < 4; c++) o[c] = (uint8_t)((r0[x0 + c] + r0[x1 + c] + r1[x0 + c] + r1[x1 + c] + 2) >> 2);
        }
    }
}

void g2d_tex_mips(int w, int h, uint8_t *lv0) {
    uint8_t *buf = malloc((size_t)((w + 1) / 2) * ((h + 1) / 2) * 4 + 16);
    if (!buf) { dg_gl.glGenerateMipmap(GL_TEXTURE_2D); return; }
    uint8_t *src = lv0, *dst = buf;
    for (int l = 1; w > 1 || h > 1; l++) {
        int dw = w > 1 ? w / 2 : 1, dh = h > 1 ? h / 2 : 1;
        mip_job J = {src, dst, w, h, dw, dh};
        if ((size_t)dw * dh >= 16384) dg_par_for(8, mip_strip, &J);
        else for (int i = 0; i < 8; i++) mip_strip(i, &J);
        dg_gl.glTexImage2D(GL_TEXTURE_2D, l, GL_RGBA8, dw, dh, 0, GL_RGBA, GL_UNSIGNED_BYTE, dst);
        uint8_t *t = src; src = dst; dst = t;   // nächste Stufe liest die eben berechnete (lv0 wird dabei Puffer)
        w = dw; h = dh;
    }
    free(buf);
}

// Bild vormultipliziert (raw: unverändert) als RGBA-Bytes, mit pad Pixeln wiederholtem Rand; große Bilder auf allen Kernen
static uint8_t *convert(const dg_image *img, int pad, bool raw) {
    int bw = img->w + 2 * pad, bh = img->h + 2 * pad;
    size_t need = (size_t)bw * bh * 4;
    if (need > S.cconv) {
        uint8_t *b = realloc(S.conv, need);
        if (!b) return NULL;
        S.conv = b;
        S.cconv = need;
    }
    conv_job J = {img, pad, bw, bh, raw, S.conv, {0}};
    if ((size_t)bw * bh >= 65536) dg_par_for(8, conv_strip, &J);
    else conv_rows(&J, 0, bh, &J.transp[0]);
    conv_opaque = !raw;
    for (int i = 0; i < 8; i++) if (J.transp[i]) conv_opaque = false;
    S.f_up_kb += (double)need / 1024.0;
    return S.conv;
}

static bool atlas_put(int lin, const dg_image *img, tslot *s) {
    int bw = img->w + 2 * ATLAS_PAD, bh = img->h + 2 * ATLAS_PAD;
    for (int i = 0; i <= S.nap[lin] && i < ATLAS_PAGES; i++) {
        if (i == S.nap[lin]) {
            S.ap[lin][i] = (apage){make_tex(ATLAS, ATLAS, lin, NULL), 0, 0, 0};
            S.nap[lin]++;
            S.abytes += (size_t)ATLAS * ATLAS * 4;
        }
        apage *a = &S.ap[lin][i];
        int x = a->x, y = a->y, sh = a->sh;
        if (x + bw > ATLAS) { y += sh; x = 0; sh = 0; }
        if (y + bh > ATLAS) continue;
        uint8_t *px = convert(img, ATLAS_PAD, false);
        if (!px) return false;
        dg_gl.glBindTexture(GL_TEXTURE_2D, a->tex);
        dg_gl.glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
        dg_gl.glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);
        dg_gl.glTexSubImage2D(GL_TEXTURE_2D, 0, x, y, bw, bh, GL_RGBA, GL_UNSIGNED_BYTE, px);
        a->x = x + bw; a->y = y; a->sh = sh > bh ? sh : bh;
        s->tex = a->tex; s->page = i; s->opaque = conv_opaque;
        s->u0 = (float)(x + ATLAS_PAD) / ATLAS; s->v0 = (float)(y + ATLAS_PAD) / ATLAS;
        s->su = s->sv = 1.0f / ATLAS;
        return true;
    }
    S.afull[lin] = true;   // nach diesem Bild neu packen (nicht mitten im Bild: die Aufzeichnung zeigt auf die Seiten)
    return false;
}

// Einzeltexturen über dem Budget: länger als ein Bild unbenutzte verdrängen (Löschen nach dem Bild)
static void budget(size_t need) {
    if (S.tbytes + need <= TEX_BUDGET) return;
    for (int i = 0; i < S.nte && S.tbytes + need > TEX_BUDGET; i++) {
        tent *e = &S.te[i];
        if (!e->px) continue;
        for (int l = 0; l < NSLOT; l++)
            if (e->s[l].tex && e->s[l].page < 0 && e->s[l].used + 1 < S.frame) slot_drop(e, l);
    }
}

// mode 0 = nächster Punkt, 1 = linear, 2 = linear roh (nicht vormultipliziert, eigene Textur), 3 = linear wiederholt.
// Eigene (nicht im Atlas liegende) lineare Texturen bekommen Mipmaps: 1:1 unverändert, verkleinert ohne Flimmern.
static const tslot *image_slot_m(const dg_image *img, int mode) {
    if (!img || !img->px || img->w <= 0 || img->h <= 0 || !gl_init()) return NULL;
    int i = te_find(img->px);
    if (i < 0 && (i = te_add(img)) < 0) return NULL;
    tent *e = &S.te[i];
    if (e->w != img->w || e->h != img->h || e->dirty) {
        for (int l = 0; l < NSLOT; l++) slot_drop(e, l);
        e->w = img->w; e->h = img->h; e->dirty = false;
    }
    const int lin = mode >= 1 ? 1 : 0;
    tslot *s = &e->s[mode];
    if (!s->tex) {
        if (img->w > S.maxtex || img->h > S.maxtex) { g2d_unsupported("Bild größer als GL_MAX_TEXTURE_SIZE"); return NULL; }
        if (mode < 2 && img->w + 2 * ATLAS_PAD <= ATLAS_MAXSIDE && img->h + 2 * ATLAS_PAD <= ATLAS_MAXSIDE && !S.afull[lin] &&
            atlas_put(lin, img, s)) {
            // im Atlas
        } else {
            size_t bytes = (size_t)img->w * img->h * 4;
            budget(bytes + bytes / 3);
            const double t0 = dg_time_ms();
            uint8_t *px = convert(img, 0, mode == 2);
            if (!px) return NULL;
            const double t1 = dg_time_ms();
            s->opaque = conv_opaque;
            s->tex = make_tex(img->w, img->h, lin, px);
            const double t2 = dg_time_ms();
            if (mode == 1 || mode == 3) {
                g2d_tex_mips(img->w, img->h, px);
                dg_gl.glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR_MIPMAP_LINEAR);
                if (mode == 3) {
                    dg_gl.glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_REPEAT);
                    dg_gl.glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_REPEAT);
                }
                bytes += bytes / 3;
            }
            s->page = -1;
            s->u0 = s->v0 = 0;
            s->su = 1.0f / img->w; s->sv = 1.0f / img->h;
            S.tbytes += bytes;
            const double t3 = dg_time_ms();
            if (t3 - t0 > 8.0)
                dg_log("g2d: Textur %dx%d hochgeladen: umwandeln %.1f ms, hochladen %.1f ms, Mipmaps %.1f ms", img->w, img->h,
                       t1 - t0, t2 - t1, t3 - t2);
        }
    }
    s->used = S.frame;
    return s;
}

static const tslot *image_slot(const dg_image *img, bool linear) { return image_slot_m(img, linear ? 1 : 0); }

bool g2d_image_ref_ex(const dg_image *img, unsigned flags, g2d_texref *out) {
    const tslot *s = g2d_rec || S.lay_on ? image_slot_m(img, (flags & G2D_TEX_REPEAT) ? 3 : (flags & G2D_TEX_LINEAR) ? 1 : 0) : NULL;
    if (!s) return false;
    *out = (g2d_texref){s->tex, s->u0, s->v0, s->su, s->sv, (flags & (G2D_TEX_LINEAR | G2D_TEX_REPEAT)) != 0, s->opaque};
    return true;
}

void g2d_warm(const dg_image *img, bool linear) {
    if (!S.on || !img) return;
    const tslot *s = image_slot(img, linear);
    if (s && S.nwarm < 64) {
        for (int i = 0; i < S.nwarm; i++) if (S.warm[i] == s->tex) return;
        S.warm[S.nwarm++] = s->tex;
    }
}

bool g2d_image_ref(const dg_image *img, bool linear, g2d_texref *out) {
    const tslot *s = g2d_rec || S.lay_on ? image_slot(img, linear) : NULL;
    if (!s) return false;
    *out = (g2d_texref){s->tex, s->u0, s->v0, s->su, s->sv, linear, s->opaque};
    return true;
}

// Atlas einer Filterart leeren (am Bildende; alle Einträge dort laden beim nächsten Zeichnen neu)
static void atlas_reset(int lin) {
    for (int i = 0; i < S.nte; i++) {
        tslot *s = &S.te[i].s[lin];
        if (s->tex && s->page >= 0) s->tex = 0;
    }
    for (int i = 0; i < S.nap[lin]; i++) S.ap[lin][i].x = S.ap[lin][i].y = S.ap[lin][i].sh = 0;
    S.afull[lin] = false;
    dg_log("g2d: Atlas (%s) voll – neu gepackt", lin ? "linear" : "Punkt");
}

static void textures_free(void) {
    for (int i = 0; i < S.nte; i++)
        for (int l = 0; l < NSLOT; l++)
            if (S.te[i].px) slot_drop(&S.te[i], l);
    S.nte = 0;
    if (S.thcap) for (int i = 0; i < S.thcap; i++) S.th[i] = -1;
    for (int l = 0; l < 2; l++) {
        for (int i = 0; i < S.nap[l]; i++) defer_delete(S.ap[l][i].tex);
        S.nap[l] = 0;
        S.afull[l] = false;
    }
    S.abytes = 0;
    S.tbytes = 0;
}

// --- CPU-Ebene ------------------------------------------------------------------------------------------------------
static void lay_fill(int y0, int y1) {
    for (size_t i = (size_t)y0 * W; i < (size_t)y1 * W; i++) S.lay[i] = G2D_LAYER_CLEAR;
}

void g2d_layer_begin(void) {
    if (!g2d_rec) return;   // aus oder schon in einer Ebene
    if (!S.lay) {
        S.lay = malloc((size_t)W * H * 4);
        if (!S.lay) return;
        lay_fill(0, H);
    }
    S.lay_saved = dg_fb;
    dg_fb = S.lay;
    if (!S.lay_pending) { S.lay_full = false; S.lbx0 = W; S.lby0 = H; S.lbx1 = S.lby1 = 0; }
    S.lay_touch = false;
    S.lay_was_pending = S.lay_pending;
    S.lay_pending = false;
    S.lay_on = true;
    g2d_rec = false;
}

void g2d_layer_touch(int x0, int y0, int x1, int y1) {
    if (!S.lay_on) return;
    S.lay_touch = true;
    x0 = clampi(x0, 0, W); x1 = clampi(x1, 0, W); y0 = clampi(y0, 0, H); y1 = clampi(y1, 0, H);
    if (x0 >= x1 || y0 >= y1) return;
    if (x0 < S.lbx0) S.lbx0 = x0;
    if (y0 < S.lby0) S.lby0 = y0;
    if (x1 > S.lbx1) S.lbx1 = x1;
    if (y1 > S.lby1) S.lby1 = y1;
}

void g2d_layer_end(void) {
    if (!S.lay_on) return;
    if (!S.lay_touch) S.lay_full = true;   // Bereich unbekannt: beim Einreihen ganz durchsuchen
    dg_fb = S.lay_saved;
    S.lay_on = false;
    S.lay_pending = true;
    g2d_rec = S.on;
}

bool g2d_take_native(void) {
    if (S.lay_on) {   // Ebene des Wrappers verwerfen; was vorher wartete, bleibt wartend
        dg_fb = S.lay_saved;
        S.lay_on = false;
        S.lay_pending = S.lay_was_pending;
        g2d_rec = S.on;
    }
    return g2d_rec;
}

static GLuint strip_alloc(int rows, int *y) {
    int par = S.frame & 1;
    if (S.strip_y + rows > STRIP_H) { S.strip_i++; S.strip_y = 0; }
    if (S.strip_i >= STRIP_MAX) {
        g2d_unsupported("mehr als 12 Streifen CPU-Ebenen je Bild");
        S.strip_i = STRIP_MAX - 1;
        S.strip_y = 0;
    }
    GLuint *t = &S.strip[par][S.strip_i];
    if (!*t) *t = make_tex(W, STRIP_H, false, NULL);
    *y = S.strip_y;
    S.strip_y += rows;
    return *t;
}

// Wartende CPU-Ebene: benutzte Zeilen finden, hochladen, als Viereck einreihen, Puffer wieder leeren
static void layer_flush(void) {
    if (!S.lay_pending) return;
    S.lay_pending = false;
    double t0 = dg_time_ms();
    const uint64_t c2 = (uint64_t)G2D_LAYER_CLEAR << 32 | G2D_LAYER_CLEAR;
    int y0 = -1, y1 = -1;
    const int ya = S.lay_full ? 0 : S.lby0, yb = S.lay_full ? H : S.lby1;   // gemeldeter Bereich (g2d_layer_touch)
    int sx0 = S.lay_full ? 0 : S.lbx0 / 2, sx1 = S.lay_full ? W / 2 : (S.lbx1 + 1) / 2;   // Spalten in Pixelpaaren
    if (sx0 < 0) sx0 = 0;
    if (sx1 > W / 2 || sx1 <= sx0) { sx0 = 0; sx1 = W / 2; }
    for (int y = ya; y < yb && y0 < 0; y++) {
        const uint64_t *r = (const uint64_t *)(S.lay + (size_t)y * W);
        for (int x = sx0; x < sx1; x++) if (r[x] != c2) { y0 = y; break; }
    }
    static int laylog = -1;
    if (laylog < 0) { const char *e = getenv("DG_G2D_LAYLOG"); laylog = e && *e ? atoi(e) : 0; }
    if (laylog > 0) { laylog--; dg_log("g2d-ebene: %s Bereich %d..%d gefunden ab %d (%.3f ms)", S.lay_full ? "ganz" : "gemeldet", ya, yb, y0, dg_time_ms() - t0); }
    if (y0 < 0) { S.f_lay_ms += dg_time_ms() - t0; return; }
    for (int y = yb - 1; y >= y0 && y1 < 0; y--) {
        const uint64_t *r = (const uint64_t *)(S.lay + (size_t)y * W);
        for (int x = sx0; x < sx1; x++) if (r[x] != c2) { y1 = y + 1; break; }
    }
    int rows = y1 - y0, sy = 0;
    // Gemeldeter Bereich: nur die Spalten x0..x1 hochladen (Text belegt meist einen schmalen Streifen; ganze Zeilen kosten
    // im HD-Modus 2,5 KB je Zeile). Ohne Meldung ganze Zeilen wie bisher.
    int x0 = S.lay_full ? 0 : S.lbx0, x1 = S.lay_full ? W : S.lbx1;
    if (x0 < 0) x0 = 0;
    if (x1 > W || x1 <= x0) { x0 = 0; x1 = W; }
    const int cols = x1 - x0;
    GLuint tex = strip_alloc(rows, &sy);
    dg_gl.glBindTexture(GL_TEXTURE_2D, tex);
    dg_gl.glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
    dg_gl.glPixelStorei(GL_UNPACK_ROW_LENGTH, cols == W ? 0 : W);
    dg_gl.glTexSubImage2D(GL_TEXTURE_2D, 0, 0, sy, cols, rows, GL_RGBA, GL_UNSIGNED_BYTE, S.lay + (size_t)y0 * W + x0);
    dg_gl.glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);
    static const uint8_t white[4] = {255, 255, 255, 255};
    rect_q((float)x0, (float)y0, (float)x1, (float)y1, 0, (float)sy / STRIP_H, (float)cols / W, (float)(sy + rows) / STRIP_H, tex,
           B_ALPHA, white, T0, K_LAYER, 0);
    lay_fill(y0, y1);
    S.f_layers++;
    S.f_lay_kb += (double)rows * cols * 4 / 1024.0;
    S.f_lay_ms += dg_time_ms() - t0;
}

// --- Aufzeichnung: Grundformen ----------------------------------------------------------------------------------------
static void clip_cmd(void) {
    if (!grow((void **)&S.c, S.nc + 1, &S.cc, sizeof(cmd))) return;
    // first/count tragen x, y (oben), w, h; tex = 1: an
    S.c[S.nc++] = (cmd){C_CLIP, 0, S.clip_on ? 1u : 0u, (uint32_t)(S.clip[0] & 0xFFFF) | (uint32_t)S.clip[1] << 16,
                        (uint32_t)(S.clip[2] & 0xFFFF) | (uint32_t)S.clip[3] << 16, -1};
}

void g2d_clip(int x, int y, int w, int h) {
    if (!g2d_rec) return;
    if (S.lay_pending) layer_flush();
    bool on = w > 0 && h > 0;
    if (on) {
        int x1 = x + w, y1 = y + h;
        x = clampi(x, 0, W); y = clampi(y, 0, H); x1 = clampi(x1, x, W); y1 = clampi(y1, y, H);
        S.clip[0] = x; S.clip[1] = y; S.clip[2] = x1 - x; S.clip[3] = y1 - y;
    }
    if (!on && !S.clip_on) return;
    S.clip_on = on;
    clip_cmd();
}

// Eigener Pass eines Moduls an dieser Stelle der Befehlsfolge (dg_g2d.h)
void g2d_pass(g2d_pass_fn fn, void *ctx) {
    if (!S.on || !fn) return;
    if (S.lay_pending) layer_flush();
    if (S.npass >= (int)(sizeof S.pass / sizeof S.pass[0])) return;
    if (!grow((void **)&S.c, S.nc + 1, &S.cc, sizeof(cmd))) return;
    S.pass[S.npass].fn = fn;
    S.pass[S.npass].ctx = ctx;
    S.c[S.nc++] = (cmd){C_PASS, 0, 0, 0, 0, S.npass, 0, 0};
    S.npass++;
}

// Tiefenpuffer (DG_W×DG_H, 24 Bit) an beide Bild-FBOs hängen – nur während eines Passes aufrufen
bool g2d_pass_depth(void) {
    if (!S.gl_ok) return false;
    if (!S.depth_rb) {
        dg_gl.glGenRenderbuffers(1, &S.depth_rb);
        dg_gl.glBindRenderbuffer(GL_RENDERBUFFER, S.depth_rb);
        dg_gl.glRenderbufferStorage(GL_RENDERBUFFER, GL_DEPTH_COMPONENT24, W, H);
        dg_gl.glBindRenderbuffer(GL_RENDERBUFFER, 0);
        GLuint f[2] = {S.fbo2, S.fbo};
        for (int i = 0; i < 2; i++) {
            dg_gl.glBindFramebuffer(GL_FRAMEBUFFER, f[i]);
            dg_gl.glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_RENDERBUFFER, S.depth_rb);
        }
        bool ok = dg_gl.glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE;
        dg_log("g2d: Tiefenpuffer %dx%d für 3D-Pässe %s", W, H, ok ? "angelegt" : "UNVOLLSTÄNDIG");
        if (!ok) {
            for (int i = 0; i < 2; i++) {
                dg_gl.glBindFramebuffer(GL_FRAMEBUFFER, f[i]);
                dg_gl.glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_RENDERBUFFER, 0);
            }
            dg_gl.glDeleteRenderbuffers(1, &S.depth_rb);
            S.depth_rb = 0;
            dg_gl.glBindFramebuffer(GL_FRAMEBUFFER, S.fbo);
            return false;
        }
    }
    dg_gl.glBindFramebuffer(GL_FRAMEBUFFER, S.fbo);
    S.depth_used = true;
    return true;
}

void g2d_clear(uint32_t rgb) {
    if (S.lay_pending) { S.lay_pending = false; lay_fill(0, H); }   // alles darunter wird ohnehin übermalt
    S.nv = S.ni = 0;
    S.nc = S.nfx = 0;
    S.rg.nv = 0;
    if (!grow((void **)&S.c, 1, &S.cc, sizeof(cmd))) return;
    S.c[S.nc++] = (cmd){C_CLEAR, 0, 0, rgb & 0xFFFFFF, 0, -1};
    if (S.clip_on) clip_cmd();   // Liste neu: laufenden Ausschnitt wieder setzen (das Leeren selbst gilt fürs ganze Bild)
}

void g2d_rect(float x, float y, float w, float h, uint32_t rgb, int alpha, dg_blend mode) {
    if (w <= 0 || h <= 0) return;
    int a = clampi(alpha, 0, 255);
    int b = bmode(mode, &a);
    if (a <= 0) return;
    uint8_t c[4];
    rgba(c, rgb, a);
    if (b == B_ALPHA && a >= 255 && w * h >= OPAQUE_MIN) b = B_OPAQUE;   // große deckende Fläche: ohne Blending
    // Zeilenverlauf (z. B. Himmel aus 240 Zeilen gfx.rect): schließt eine schmale Zeile genau unten an die vorige an (gleiche
    // Breite, Deckkraft, Blend) und liegt ihre Farbe auf der Geraden des bisherigen Verlaufs, wird das vorige Viereck nur
    // verlängert – ein Verlaufsviereck statt hunderter Zeilen.
    struct RG *g = &S.rg;
    if (h <= 4 && g->nv == S.nv && g->nv >= 4 && !S.lay_pending && g->x0 == x && g->x1 == x + w && g->y1 == y && g->b == b && g->a == a &&
        S.nc && S.c[S.nc - 1].type == C_DRAW) {
        bool ok = true;
        for (int k = 0; k < 3 && ok; k++) {
            float pred = g->n > 1 ? g->cb[k] + (g->cb[k] - g->ct[k]) / (g->n - 1) : (float)c[k];
            ok = fabsf(pred - c[k]) <= 2.5f;
        }
        if (ok) {
            vtx *v = &S.v[g->nv - 4];
            v[2].y = v[3].y = y + h;
            memcpy(v[2].c, c, 4);
            memcpy(v[3].c, c, 4);
            for (int k = 0; k < 3; k++) g->cb[k] = c[k];
            g->y1 = y + h;
            g->n++;
            S.f_fill += (double)w * h;
            S.c[S.nc - 1].area += w * h;
            return;
        }
    }
    rect_q(x, y, x + w, y + h, 0, 0, 0, 0, 0, b, c, T0, K_SOLID, 0);
    if (h <= 4) {
        g->nv = S.nv; g->x0 = x; g->x1 = x + w; g->y1 = y + h; g->b = b; g->a = a; g->n = 1;
        for (int k = 0; k < 3; k++) g->ct[k] = g->cb[k] = c[k];
    } else g->nv = 0;
}

// Bild als Viereck; uv in Bildpixeln
static void image_quad(const dg_image *img, bool linear, const float xy[8], const float uvpx[8], const uint8_t c[4],
                       const uint8_t t[4], int blend) {
    const tslot *s = image_slot(img, linear);
    if (!s) return;
    float uv[8];
    for (int i = 0; i < 4; i++) { uv[2 * i] = s->u0 + uvpx[2 * i] * s->su; uv[2 * i + 1] = s->v0 + uvpx[2 * i + 1] * s->sv; }
    if (blend == B_ALPHA && c[3] == 255 && s->opaque && quad_area(xy) >= OPAQUE_MIN) blend = B_OPAQUE;   // großes deckendes Bild
    quad(s->tex, blend, xy, uv, c, t, K_TEX, 0);
}

// Wie die CPU: bilinear nur auf Wunsch (smooth, game.json render.smooth, Drehung) – sonst nächster Punkt, auch für @2x-Bilder
static bool want_linear(const dg_image *img, bool smooth) { (void)img; return smooth || gfx_smooth_default; }

void g2d_blit(const dg_image *img, float x, float y, int scale, bool flip, int alpha, dg_blend mode) {
    if (!img || !img->px) return;
    int a = clampi(alpha, 0, 255);
    int b = bmode(mode, &a);
    if (a <= 0) return;
    if (scale < 1) scale = 1;
    uint8_t c[4];
    rgba(c, 0xFFFFFF, a);
    float x1 = x + (float)img->w * scale, y1 = y + (float)img->h * scale, u0 = flip ? (float)img->w : 0, u1 = flip ? 0 : (float)img->w;
    const float xy[8] = {x, y, x1, y, x1, y1, x, y1}, uv[8] = {u0, 0, u1, 0, u1, (float)img->h, u0, (float)img->h};
    image_quad(img, want_linear(img, false), xy, uv, c, T0, b);
}

// gfx_blit_ex: gleiche Geometrie wie die CPU (nächster Punkt: ganzzahlig gerundet), linear/gedreht mit Subpixel
void g2d_blit_ex(const dg_image *img, int x, int y, const dg_blit_opt *o) {
    if (!img || !img->px || img->w <= 0 || img->h <= 0) return;
    float sx = o->sx, sy = o->sy;
    if (!(sx > 0.01f)) sx = 0.01f;
    if (!(sy > 0.01f)) sy = 0.01f;
    if (sx > 16) sx = 16;
    if (sy > 16) sy = 16;
    int a = clampi(o->alpha, 0, 255), dith = clampi(o->dither, 0, 255), ta = clampi(o->tintamt, 0, 256);
    if (a == 0 || dith == 0) return;
    if (dith < 255) a = a * dith / 255;   // Bayer-Raster -> Deckkraft
    int b = bmode(o->mode, &a);
    if (a <= 0) return;
    uint8_t c[4], t[4];
    rgba(c, 0xFFFFFF, a);
    rgba(t, o->tint, ta >= 256 ? 255 : ta * 255 / 256);
    bool lin = want_linear(img, o->smooth) || o->rot != 0;
    float ax = o->flip ? img->w - o->ax : o->ax, w = (float)img->w, h = (float)img->h;
    float u0 = o->flip ? w : 0, u1 = o->flip ? 0 : w;
    const float uv[8] = {u0, 0, u1, 0, u1, h, u0, h};
    if (!lin) {
        int dw = (int)(img->w * sx + 0.5f), dh = (int)(img->h * sy + 0.5f);
        if (dw < 1) dw = 1;
        if (dh < 1) dh = 1;
        float x0 = (float)(x - (int)floorf(ax * sx + 0.5f)), y0 = (float)(y - (int)floorf(o->ay * sy + 0.5f));
        const float xy[8] = {x0, y0, x0 + dw, y0, x0 + dw, y0 + dh, x0, y0 + dh};
        image_quad(img, false, xy, uv, c, t, b);
        return;
    }
    float X = x + o->fx, Y = y + o->fy, cs = cosf(o->rot), sn = sinf(o->rot);
    float lx[4] = {-ax * sx, (w - ax) * sx, (w - ax) * sx, -ax * sx}, ly[4] = {-o->ay * sy, -o->ay * sy, (h - o->ay) * sy, (h - o->ay) * sy};
    float xy[8];
    for (int i = 0; i < 4; i++) { xy[2 * i] = X + lx[i] * cs - ly[i] * sn; xy[2 * i + 1] = Y + lx[i] * sn + ly[i] * cs; }
    image_quad(img, true, xy, uv, c, t, b);
}

void g2d_glow(int cx, int cy, int r, uint32_t rgb, int alpha) {
    if (r <= 0 || alpha <= 0) return;
    if (r > 4096) r = 4096;
    uint8_t c[4];
    rgba(c, rgb, alpha);
    float x = cx + 0.5f, y = cy + 0.5f;
    rect_q(x - r, y - r, x + r, y + r, -1, -1, 1, 1, 0, B_ADD, c, T0, K_GLOW, 0);
}

// Ellipse mit weichem Rand (m7-Schatten)
void g2d_ellipse(float cx, float cy, float rx, float ry, uint32_t rgb, int alpha, dg_blend mode) {
    if (!g2d_rec || rx <= 0 || ry <= 0) return;
    int a = clampi(alpha, 0, 255);
    int b = bmode(mode, &a);
    if (a <= 0) return;
    uint8_t c[4];
    rgba(c, rgb, a);
    float ex = rx + 1, ey = ry + 1;
    rect_q(cx - ex, cy - ey, cx + ex, cy + ey, -ex / rx, -ey / ry, ex / rx, ey / ry, 0, b, c, T0, K_DISC, 0);
}

// Senkrechter Verlauf: Farbe rgb, Deckkraft a0 oben (y0) bis a1 unten (y1), ALPHA-Blend
void g2d_vgrad(float x0, float y0, float x1, float y1, uint32_t rgb, int a0, int a1) {
    if (!g2d_rec || x1 <= x0 || y1 <= y0 || (a0 <= 0 && a1 <= 0)) return;
    uint8_t c0[4], c1[4];
    rgba(c0, rgb, a0);
    rgba(c1, rgb, a1);
    if (!reserve(4, 6)) return;
    uint32_t b = S.nv, first = S.ni;
    put(x0, y0, 0, 0, c0, T0, K_SOLID, 0);
    put(x1, y0, 0, 0, c0, T0, K_SOLID, 0);
    put(x1, y1, 0, 0, c1, T0, K_SOLID, 0);
    put(x0, y1, 0, 0, c1, T0, K_SOLID, 0);
    uint32_t *ix = S.ix + S.ni;
    ix[0] = b; ix[1] = b + 1; ix[2] = b + 2; ix[3] = b; ix[4] = b + 2; ix[5] = b + 3;
    S.ni += 6;
    batch(0, B_ALPHA, first, 6);
}

// Perspektivischer Boden (m7): Ecken xy, Texturkoordinaten st (0..1) und Gewicht q je Ecke; der Shader teilt st·q / q
// (perspektivisch richtig, Mip-Auswahl aus den echten Ableitungen). Nebel f = clamp(1/q − fogoff), außerhalb [0,1]² (wenn
// outside) die Farbe outcol. tex: eigene Textur des Moduls (Mipmaps, Wrap-Modus nach Wunsch).
void g2d_floor(unsigned tex, const float xy[8], const float st[8], const float q[4], float fogoff, uint32_t fogcol, bool outside,
               uint32_t outcol) {
    if (!g2d_rec || !tex) return;
    fill_add(xy);
    uint8_t c[4], t[4];
    rgba(c, fogcol, 255);
    rgba(t, outcol, 255);
    if (!reserve(4, 6)) return;
    uint32_t b = S.nv, first = S.ni;
    for (int i = 0; i < 4; i++) {
        put(xy[2 * i], xy[2 * i + 1], st[2 * i] * q[i], st[2 * i + 1] * q[i], c, t, K_FLOOR, outside ? 255 : 0);
        S.v[S.nv - 1].q0 = q[i];
        S.v[S.nv - 1].q1 = fogoff;
    }
    uint32_t *ix = S.ix + S.ni;
    ix[0] = b; ix[1] = b + 1; ix[2] = b + 2; ix[3] = b; ix[4] = b + 2; ix[5] = b + 3;
    S.ni += 6;
    batch(tex, B_ALPHA, first, 6);
}

void g2d_delete_texture_later(unsigned tex) { defer_delete(tex); }

void g2d_disc(float cx, float cy, float r, uint32_t rgb, int alpha, dg_blend mode) {
    if (r <= 0) return;
    int a = clampi(alpha, 0, 255);
    int b = bmode(mode, &a);
    if (a <= 0) return;
    uint8_t c[4];
    rgba(c, rgb, a);
    float e = r + 1, k = e / r;
    rect_q(cx - e, cy - e, cx + e, cy + e, -k, -k, k, k, 0, b, c, T0, K_DISC, 0);
}

void g2d_ring(float cx, float cy, float r, float w, uint32_t rgb, int alpha, dg_blend mode) {
    int a = clampi(alpha, 0, 255);
    int b = bmode(mode, &a);
    if (a <= 0) return;
    if (r < 0.75f) { g2d_rect(cx - 0.5f, cy - 0.5f, 1, 1, rgb, alpha, mode); return; }
    uint8_t c[4];
    rgba(c, rgb, a);
    float ri = r - w * 0.5f, ro = r + w * 0.5f;
    if (ri < 0) ri = 0;
    int n = clampi((int)(r * 0.8f) + 12, 12, 160);
    if (!reserve(2 * n, 6 * n)) return;
    uint32_t base = S.nv, first = S.ni;
    for (int i = 0; i < n; i++) {
        float t = 6.2831853f * i / n, cs = cosf(t), sn = sinf(t);
        put(cx + cs * ri, cy + sn * ri, 0, 0, c, T0, K_SOLID, 0);
        put(cx + cs * ro, cy + sn * ro, 0, 0, c, T0, K_SOLID, 0);
    }
    uint32_t *ix = S.ix + S.ni;
    for (int i = 0; i < n; i++) {
        uint32_t a0 = base + 2 * i, a1 = a0 + 1, b0 = base + 2 * ((i + 1) % n), b1 = b0 + 1;
        ix[0] = a0; ix[1] = a1; ix[2] = b1; ix[3] = a0; ix[4] = b1; ix[5] = b0;
        ix += 6;
    }
    S.ni += 6 * n;
    batch(0, b, first, 6 * n);
}

void g2d_line(float x0, float y0, float x1, float y1, float k, uint32_t rgb, int alpha, dg_blend mode) {
    if (k < 1) k = 1;
    float h = k * 0.5f, ax = x0 + h, ay = y0 + h, bx = x1 + h, by = y1 + h, dx = bx - ax, dy = by - ay, l = sqrtf(dx * dx + dy * dy);
    if (l < 0.01f) { g2d_rect(x0, y0, k, k, rgb, alpha, mode); return; }
    int a = clampi(alpha, 0, 255);
    int b = bmode(mode, &a);
    if (a <= 0) return;
    uint8_t c[4];
    rgba(c, rgb, a);
    float ux = dx / l * h, uy = dy / l * h;   // Richtung und Normale, halbe Stärke
    const float xy[8] = {ax - ux + uy, ay - uy - ux, bx + ux + uy, by + uy - ux, bx + ux - uy, by + uy + ux, ax - ux - uy, ay - uy + ux};
    static const float uv[8] = {0};
    quad(0, b, xy, uv, c, T0, K_SOLID, 0);
}

// Gefülltes Polygon (einfach, beliebig konkav): Ohren abschneiden; findet sich keins (Selbstüberschneidung), Fächer
void g2d_poly(const int *xy, int n, uint32_t rgb, int alpha, dg_blend mode) {
    if (n < 3 || n > 64) return;
    int a = clampi(alpha, 0, 255);
    int b = bmode(mode, &a);
    if (a <= 0) return;
    uint8_t c[4];
    rgba(c, rgb, a);
    if (!reserve(n, 3 * (n - 2))) return;
    uint32_t base = S.nv, first = S.ni;
    for (int i = 0; i < n; i++) put((float)xy[2 * i], (float)xy[2 * i + 1], 0, 0, c, T0, K_SOLID, 0);
    float area = 0;
    for (int i = 0, j = n - 1; i < n; j = i++) area += (float)xy[2 * j] * xy[2 * i + 1] - (float)xy[2 * i] * xy[2 * j + 1];
    float sgn = area >= 0 ? 1.0f : -1.0f;
    int idx[64], m = n;
    for (int i = 0; i < n; i++) idx[i] = i;
    uint32_t *ix = S.ix + S.ni;
    int nt = 0;
#define PX(i) ((float)xy[2 * (i)])
#define PY(i) ((float)xy[2 * (i) + 1])
    while (m > 3) {
        bool cut = false;
        for (int i = 0; i < m && !cut; i++) {
            int p = idx[(i + m - 1) % m], q = idx[i], r = idx[(i + 1) % m];
            float cr = (PX(q) - PX(p)) * (PY(r) - PY(p)) - (PY(q) - PY(p)) * (PX(r) - PX(p));
            if (cr * sgn <= 0) continue;   // nicht konvex
            bool inside = false;
            for (int j = 0; j < m && !inside; j++) {
                int s = idx[j];
                if (s == p || s == q || s == r) continue;
                float d1 = (PX(q) - PX(p)) * (PY(s) - PY(p)) - (PY(q) - PY(p)) * (PX(s) - PX(p));
                float d2 = (PX(r) - PX(q)) * (PY(s) - PY(q)) - (PY(r) - PY(q)) * (PX(s) - PX(q));
                float d3 = (PX(p) - PX(r)) * (PY(s) - PY(r)) - (PY(p) - PY(r)) * (PX(s) - PX(r));
                inside = d1 * sgn >= 0 && d2 * sgn >= 0 && d3 * sgn >= 0;
            }
            if (inside) continue;
            ix[0] = base + p; ix[1] = base + q; ix[2] = base + r;
            ix += 3; nt++;
            for (int j = i; j < m - 1; j++) idx[j] = idx[j + 1];
            m--;
            cut = true;
        }
        if (!cut) break;
    }
#undef PX
#undef PY
    for (int i = 1; i + 1 < m; i++) { ix[0] = base + idx[0]; ix[1] = base + idx[i]; ix[2] = base + idx[i + 1]; ix += 3; nt++; }
    S.ni += 3 * nt;
    batch(0, b, first, 3 * nt);
}

void g2d_orb(int cx, int cy, int r, uint32_t rgb, uint32_t rim, int bright) {
    if (r <= 0) return;
    if (r > 4096) r = 4096;
    uint8_t c[4], t[4];
    rgba(c, rgb, 255);
    rgba(t, rim, 255);
    float e = r + 1.0f, k = e / r;
    rect_q(cx - e, cy - e, cx + e, cy + e, -k, -k, k, k, 0, B_ALPHA, c, t, K_ORB, clampi(bright, 0, 255));
}

// Glyphe der weichen Schrift (gfx_blit_sub, E3): Teilrechteck des Atlas (roh), Deckung aus Rot oder Distanzfeld.
// cover (halbtransparente Umrisse) wird hier ein normales Viereck mit Deckkraft (Überlappungen mischen doppelt).
void g2d_sub(const dg_image *img, int sx, int sy, int sw, int sh, float dx, float dy, float dw, float dh, const dg_sub_opt *o) {
    int a = clampi(o->alpha, 0, 255);
    if (!a) return;
    const tslot *s = image_slot_m(img, 2);
    if (!s) return;
    uint8_t c0[4], c1[4];
    uint32_t ca = o->rgb, cb = o->rgb;
    if ((o->grad == 1 || o->grad == 2) && o->glen > 1) {   // Verlauf: Eckfarben (Mischung an den Kanten des Vierecks)
        float p0 = (o->grad == 1 ? dx : dy) - o->g0, p1 = p0 + (o->grad == 1 ? dw : dh);
        int t0 = clampi((int)(p0 * 255 / (o->glen - 1)), 0, 255), t1 = clampi((int)(p1 * 255 / (o->glen - 1)), 0, 255);
        uint32_t r0 = (o->rgb >> 16) & 255, g0 = (o->rgb >> 8) & 255, b0 = o->rgb & 255;
        uint32_t r1 = (o->rgb2 >> 16) & 255, g1 = (o->rgb2 >> 8) & 255, b1 = o->rgb2 & 255;
        ca = (r0 + (r1 - r0) * t0 / 255) << 16 | (g0 + (g1 - g0) * t0 / 255) << 8 | (b0 + (b1 - b0) * t0 / 255);
        cb = (r0 + (r1 - r0) * t1 / 255) << 16 | (g0 + (g1 - g0) * t1 / 255) << 8 | (b0 + (b1 - b0) * t1 / 255);
    }
    rgba(c0, ca, a);
    rgba(c1, cb, a);
    if (!reserve(4, 6)) return;
    const bool dist = o->chan == DG_SUB_DIST;
    const float dsc = dist ? (dw / (float)sw) / (o->dist > 0.0f ? o->dist : 12.0f) : 0.0f;
    const float u0 = s->u0 + sx * s->su, v0 = s->v0 + sy * s->sv, u1 = s->u0 + (sx + sw) * s->su, v1 = s->v0 + (sy + sh) * s->sv;
    const float xs[4] = {dx, dx + dw, dx + dw, dx}, ys[4] = {dy, dy, dy + dh, dy + dh}, us[4] = {u0, u1, u1, u0}, vs[4] = {v0, v0, v1, v1};
    uint32_t b = S.nv, first = S.ni;
    for (int i = 0; i < 4; i++) {
        const bool second = o->grad == 1 ? (i == 1 || i == 2) : o->grad == 2 ? i >= 2 : false;
        put(xs[i], ys[i], us[i], vs[i], second ? c1 : c0, T0, K_SUB, dist ? 255 : 0);
        S.v[S.nv - 1].q0 = dsc;
        S.v[S.nv - 1].q1 = o->grow;
    }
    uint32_t *ix = S.ix + S.ni;
    ix[0] = b; ix[1] = b + 1; ix[2] = b + 2; ix[3] = b; ix[4] = b + 2; ix[5] = b + 3;
    S.ni += 6;
    batch(s->tex, B_ALPHA, first, 6);
}

// --- Post -------------------------------------------------------------------------------------------------------------
void g2d_vignette(int y0, int h, float cx, float cy, int vig, uint32_t col) {
    if (vig <= 0 || h <= 0) return;
    uint8_t c[4];
    rgba(c, col, vig >= 256 ? 255 : vig * 255 / 256);
    float hw = W * 0.5f, hh = h * 0.5f;
    rect_q(0, (float)y0, (float)W, (float)(y0 + h), (0 - cx) / hw, (y0 - cy) / hh, (W - cx) / hw, (y0 + h - cy) / hh, 0, B_ALPHA, c,
           T0, K_VIG, 0);
}

void g2d_tint(int y0, int h, uint32_t mul, uint32_t add) {
    if (h <= 0) return;
    uint8_t c[4];
    if ((mul & 0xFFFFFF) != 0xFFFFFF) {
        rgba(c, mul, 255);
        rect_q(0, (float)y0, (float)W, (float)(y0 + h), 0, 0, 0, 0, 0, B_MUL, c, T0, K_SOLID, 0);
    }
    if (add & 0xFFFFFF) {
        rgba(c, add, 255);
        rect_q(0, (float)y0, (float)W, (float)(y0 + h), 0, 0, 0, 0, 0, B_ADD, c, T0, K_SOLID, 0);
    }
}

static fxrec *fx_add(int kind, float x0, float y0, float x1, float y1) {
    if (S.lay_pending) layer_flush();
    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    if (x1 > W) x1 = W;
    if (y1 > H) y1 = H;
    if (x0 >= x1 || y0 >= y1) return NULL;
    if (!grow((void **)&S.fx, S.nfx + 1, &S.cfx, sizeof(fxrec)) || !grow((void **)&S.c, S.nc + 1, &S.cc, sizeof(cmd))) return NULL;
    fxrec *f = &S.fx[S.nfx];
    memset(f, 0, sizeof *f);
    f->kind = kind;
    f->rect[0] = x0; f->rect[1] = y0; f->rect[2] = x1; f->rect[3] = y1;
    f->clip[0] = x0; f->clip[1] = y0; f->clip[2] = x1 - 1; f->clip[3] = y1 - 1;
    S.c[S.nc++] = (cmd){C_FX, 0, 0, 0, 0, S.nfx++};
    return f;
}

void g2d_fx_mosaic(int y0, int h, int n) {
    if (n < 2) return;
    fxrec *f = fx_add(FX_MOSAIC, 0, (float)y0, (float)W, (float)(y0 + h));
    if (f) { f->p[0][0] = (float)n; f->p[0][1] = (float)y0; }
}

void g2d_fx_haze(int y0, int h, float amp, float freq, float phase) {
    if (amp < 0.5f) return;
    fxrec *f = fx_add(FX_HAZE, 0, (float)y0, (float)W, (float)(y0 + h));
    if (f) { f->p[0][0] = amp; f->p[0][1] = freq; f->p[0][2] = phase; f->p[0][3] = (float)(W / 2); }
}

void g2d_fx_shock(int y0, int h, float cx, float cy, float R, float w, float amp) {
    if (w < 1 || R <= 0 || fabsf(amp) < 0.5f) return;
    float ra = R + w + fabsf(amp) + 2;
    fxrec *f = fx_add(FX_SHOCK, floorf(cx - ra), fmaxf((float)y0, floorf(cy - ra)), ceilf(cx + ra + 1), fminf((float)(y0 + h), ceilf(cy + ra + 1)));
    if (!f) return;
    f->p[0][0] = cx; f->p[0][1] = cy; f->p[0][2] = R; f->p[0][3] = w;
    f->p[1][0] = amp; f->p[1][1] = (float)dg_k;
}

void g2d_fx_ca(int y0, int h, int px) {
    if (px <= 0) return;
    fxrec *f = fx_add(FX_CA, 0, (float)y0, (float)W, (float)(y0 + h));
    if (f) f->p[0][0] = (float)px;
}

void g2d_fx_xform(int y0, int h, float cx, float cy, float ang, float z, float dx, float dy) {
    if (z < 0.2f) z = 0.2f;
    if (fabsf(ang) < 0.002f && fabsf(z - 1) < 0.002f && fabsf(dx) < 0.5f && fabsf(dy) < 0.5f) return;
    fxrec *f = fx_add(FX_XFORM, 0, (float)y0, (float)W, (float)(y0 + h));
    if (!f) return;
    f->p[0][0] = cx; f->p[0][1] = cy; f->p[0][2] = cosf(-ang) / z; f->p[0][3] = sinf(-ang) / z;
    f->p[1][0] = dx; f->p[1][1] = dy;
}

// Box-Unschärfe (post: Kamera-Bewegung, post.dirblur): Länge L Bildpixel, waagerecht (vert = false) oder senkrecht
int g2d_blur_taps = 6;

void g2d_fx_blur(int y0, int h, int L, bool vert) {
    if (L < 2 || g2d_blur_taps <= 0) return;
    if (L > 64) L = 64;
    fxrec *f = fx_add(FX_BLUR, 0, (float)y0, (float)W, (float)(y0 + h));
    if (!f) return;
    f->p[0][0] = (float)L; f->p[0][1] = vert ? 0.0f : 1.0f; f->p[0][2] = vert ? 1.0f : 0.0f;
}

void g2d_fx_dark(int y0, int h, int dark, uint32_t col, float soft, int n, const float *lx, const float *ly, const float *lr) {
    if (dark <= 0) return;
    fxrec *f = fx_add(FX_DARK, 0, (float)y0, (float)W, (float)(y0 + h));
    if (!f) return;
    f->p[0][0] = ((col >> 16) & 255) / 255.0f; f->p[0][1] = ((col >> 8) & 255) / 255.0f; f->p[0][2] = (col & 255) / 255.0f;
    f->p[0][3] = clampi(dark, 0, 255) / 255.0f;
    f->p[1][0] = soft;
    f->n = n > 24 ? 24 : n;
    for (int i = 0; i < f->n; i++) { f->l[i][0] = lx[i]; f->l[i][1] = ly[i]; f->l[i][2] = lr[i]; }
}

// --- Module mit eigenem GPU-Weg ---------------------------------------------------------------------------------------
static void paint_cols(const g2d_paint *p, uint8_t c[4], uint8_t t[4], int *blend) {
    int a = clampi(p->alpha, 0, 255);
    *blend = bmode(p->mode, &a);
    rgba(c, p->color, a);
    int ta = clampi(p->tintamt, 0, 256);
    rgba(t, p->tint, ta >= 256 ? 255 : ta * 255 / 256);
}

void g2d_quad(const g2d_texref *t, const float xy[8], const float uv[8], const g2d_paint *p) {
    if (!g2d_rec || !t) return;
    uint8_t c[4], tn[4];
    int b;
    paint_cols(p, c, tn, &b);
    if (c[3] == 0) return;
    float q[8];
    for (int i = 0; i < 4; i++) { q[2 * i] = t->u0 + uv[2 * i] * t->su; q[2 * i + 1] = t->v0 + uv[2 * i + 1] * t->sv; }
    if (b == B_ALPHA && c[3] == 255 && t->opaque && quad_area(xy) >= OPAQUE_MIN) b = B_OPAQUE;
    quad(t->tex, b, xy, q, c, tn, K_TEX, 0);
}

void g2d_sprite(const dg_image *img, float x, float y, const g2d_sprite_opt *o) {
    if (!g2d_rec || !img || !img->px) return;
    uint8_t c[4], t[4];
    int b;
    paint_cols(&o->paint, c, t, &b);
    if (c[3] == 0) return;
    float w = (float)img->w, h = (float)img->h, ax = o->flip ? w - o->ax : o->ax, cs = cosf(o->rot), sn = sinf(o->rot);
    float lx[4] = {-ax * o->sx, (w - ax) * o->sx, (w - ax) * o->sx, -ax * o->sx};
    float ly[4] = {-o->ay * o->sy, -o->ay * o->sy, (h - o->ay) * o->sy, (h - o->ay) * o->sy};
    float xy[8], u0 = o->flip ? w : 0, u1 = o->flip ? 0 : w;
    for (int i = 0; i < 4; i++) { xy[2 * i] = x + lx[i] * cs - ly[i] * sn; xy[2 * i + 1] = y + lx[i] * sn + ly[i] * cs; }
    const float uv[8] = {u0, 0, u1, 0, u1, h, u0, h};
    image_quad(img, o->linear, xy, uv, c, t, b);
}

// --- Abspielen ------------------------------------------------------------------------------------------------------
static void set_blend(int b) {
    dg_gl.glEnable(GL_BLEND);
    switch (b) {
    case B_ADD: dg_gl.glBlendEquation(GL_FUNC_ADD); dg_gl.glBlendFunc(GL_ONE, GL_ONE); break;
    case B_SUB: dg_gl.glBlendEquation(GL_FUNC_REVERSE_SUBTRACT); dg_gl.glBlendFunc(GL_ONE, GL_ONE); break;
    case B_MUL: dg_gl.glBlendEquation(GL_FUNC_ADD); dg_gl.glBlendFunc(GL_DST_COLOR, GL_ZERO); break;
    case B_OPAQUE: dg_gl.glDisable(GL_BLEND); break;
    default: dg_gl.glBlendEquation(GL_FUNC_ADD); dg_gl.glBlendFunc(GL_ONE, GL_ONE_MINUS_SRC_ALPHA); break;
    }
    dg_gl.glUniform1i(S.cur_mul, b == B_MUL ? 1 : 0);
}

static void bind_attribs(int vb) {
    dg_gl.glBindVertexArray(S.vao);
    dg_gl.glBindBuffer(GL_ARRAY_BUFFER, S.vbo[vb]);
    const size_t vb_bytes = S.nv * sizeof(vtx), ib_bytes = S.ni * sizeof(uint32_t);
    if (vb_bytes > S.vcap[vb]) {   // wachsen (mit Reserve), sonst nur überschreiben: Puffer vb war vor drei Bildern dran
        S.vcap[vb] = vb_bytes + vb_bytes / 2 + 4096;
        dg_gl.glBufferData(GL_ARRAY_BUFFER, (GLsizeiptr)S.vcap[vb], NULL, GL_DYNAMIC_DRAW);
    }
    dg_gl.glBufferSubData(GL_ARRAY_BUFFER, 0, (GLsizeiptr)vb_bytes, S.v);
    const GLsizei st = (GLsizei)sizeof(vtx);
    dg_gl.glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, st, (const void *)0);
    dg_gl.glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, st, (const void *)8);
    dg_gl.glVertexAttribPointer(2, 4, GL_UNSIGNED_BYTE, GL_TRUE, st, (const void *)16);
    dg_gl.glVertexAttribPointer(3, 4, GL_UNSIGNED_BYTE, GL_TRUE, st, (const void *)20);
    dg_gl.glVertexAttribPointer(4, 4, GL_UNSIGNED_BYTE, GL_TRUE, st, (const void *)24);
    dg_gl.glVertexAttribPointer(5, 2, GL_FLOAT, GL_FALSE, st, (const void *)28);
    for (GLuint i = 0; i < 6; i++) dg_gl.glEnableVertexAttribArray(i);
    dg_gl.glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, S.ibo[vb]);
    if (ib_bytes > S.icap[vb]) {
        S.icap[vb] = ib_bytes + ib_bytes / 2 + 4096;
        dg_gl.glBufferData(GL_ELEMENT_ARRAY_BUFFER, (GLsizeiptr)S.icap[vb], NULL, GL_DYNAMIC_DRAW);
    }
    dg_gl.glBufferSubData(GL_ELEMENT_ARRAY_BUFFER, 0, (GLsizeiptr)ib_bytes, S.ix);
}

// Post-Pass. Effekte, die das Bild lesen: ganzes Bild aus dem aktuellen FBO ins zweite zeichnen (Effekt im Bereich, sonst
// durchgereicht), dann tauschen – keine Kopie (glCopyTexSubImage2D zwingt Mali zu zusätzlichem Zurückschreiben/Laden).
// Liefert true, wenn das FBO gewechselt hat (Aufrufer bindet Ausschnitt neu).
static bool run_fx(const fxrec *f) {
    dg_gl.glBindVertexArray(S.evao);
    // 4 Zugriffe (Gerät: g2dblur = 4) und ganzes Bild bzw. waagerecht (Rand nur am Bildrand): schlankes Programm
    const bool full = f->rect[1] <= 0 && f->rect[3] >= H;
    if (f->kind == FX_BLUR && S.blur4 && g2d_blur_taps == 4 && (full || f->p[0][1] > 0.5f)) {
        const float L = f->p[0][0];
        dg_gl.glBindFramebuffer(GL_FRAMEBUFFER, S.fbo2);
        dg_gl.glDisable(GL_SCISSOR_TEST);
        dg_gl.glDisable(GL_BLEND);
        dg_gl.glActiveTexture(GL_TEXTURE0);
        dg_gl.glBindTexture(GL_TEXTURE_2D, S.tex);
        if (!full) {   // Zeilen außerhalb des Bereichs unverändert übernehmen (allgemeiner Post-Shader: durchreichen)
            dg_gl.glUseProgram(S.fxprog);
            dg_gl.glUniform1i(S.f_src, 0);
            dg_gl.glUniform1i(S.f_kind, FX_BLUR);
            dg_gl.glUniform2f(S.f_size, (float)W, (float)H);
            dg_gl.glUniform4f(S.f_rect, f->rect[0], f->rect[1], f->rect[2], f->rect[3]);
            if (f->rect[1] > 0) { dg_gl.glUniform4f(S.f_quad, 0, 0, (float)W, f->rect[1]); dg_gl.glDrawArrays(GL_TRIANGLE_STRIP, 0, 4); }
            if (f->rect[3] < H) { dg_gl.glUniform4f(S.f_quad, 0, f->rect[3], (float)W, (float)H); dg_gl.glDrawArrays(GL_TRIANGLE_STRIP, 0, 4); }
        }
        dg_gl.glUseProgram(S.blur4);
        dg_gl.glUniform4f(S.b4_quad, 0, f->rect[1], (float)W, f->rect[3]);
        dg_gl.glUniform2f(S.b4_size, (float)W, (float)H);
        dg_gl.glUniform1i(S.b4_src, 0);
        dg_gl.glUniform4f(S.b4_bl, -floorf(L * 0.5f) + 0.125f * L, L * 0.25f, f->p[0][1], f->p[0][2]);
        dg_gl.glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
        S.f_draws++;
        GLuint t = S.tex; S.tex = S.scratch; S.scratch = t;
        GLuint b = S.fbo; S.fbo = S.fbo2; S.fbo2 = b;
        dg_gl.glBindFramebuffer(GL_FRAMEBUFFER, S.fbo);
        return true;
    }
    if (f->kind == FX_BLUR && S.blurprog) {
        const float L = f->p[0][0], n = fminf(ceilf(L * 0.5f), (float)(g2d_blur_taps < 6 ? g2d_blur_taps : 6));
        dg_gl.glBindFramebuffer(GL_FRAMEBUFFER, S.fbo2);
        dg_gl.glDisable(GL_SCISSOR_TEST);
        dg_gl.glDisable(GL_BLEND);
        dg_gl.glActiveTexture(GL_TEXTURE0);
        dg_gl.glBindTexture(GL_TEXTURE_2D, S.tex);
        dg_gl.glUseProgram(S.blurprog);
        dg_gl.glUniform4f(S.b_quad, 0, 0, (float)W, (float)H);
        dg_gl.glUniform2f(S.b_size, (float)W, (float)H);
        dg_gl.glUniform1i(S.b_src, 0);
        dg_gl.glUniform4f(S.b_rect, f->rect[0], f->rect[1], f->rect[2], f->rect[3]);
        // Box [q0, q0 + L) mit q0 = Pixel − floor(L/2); n Zugriffe an den Mitten der Teilstücke (bilinear = 2 Pixel)
        dg_gl.glUniform4f(S.b_bl, -floorf(L * 0.5f) + 0.5f * L / n, L / n, f->p[0][1], f->p[0][2]);
        dg_gl.glUniform4f(S.b_lim, f->clip[0] + 0.5f, f->clip[1] + 0.5f, f->clip[2] + 0.5f, f->clip[3] + 0.5f);
        dg_gl.glUniform2f(S.b_inv, 1.0f / W, 1.0f / H);
        dg_gl.glUniform1i(S.b_n, (int)n);
        dg_gl.glUniform1f(S.b_w, 1.0f / n);
        dg_gl.glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
        S.f_draws++;
        GLuint t = S.tex; S.tex = S.scratch; S.scratch = t;
        GLuint b = S.fbo; S.fbo = S.fbo2; S.fbo2 = b;
        dg_gl.glBindFramebuffer(GL_FRAMEBUFFER, S.fbo);
        return true;
    }
    dg_gl.glUseProgram(S.fxprog);
    dg_gl.glActiveTexture(GL_TEXTURE0);
    const bool pp = f->kind != FX_DARK;
    if (pp) {
        dg_gl.glBindFramebuffer(GL_FRAMEBUFFER, S.fbo2);
        dg_gl.glDisable(GL_SCISSOR_TEST);
        dg_gl.glBindTexture(GL_TEXTURE_2D, S.tex);
        dg_gl.glDisable(GL_BLEND);
        dg_gl.glUniform4f(S.f_quad, 0, 0, (float)W, (float)H);
    } else {
        dg_gl.glBindTexture(GL_TEXTURE_2D, S.white);
        dg_gl.glEnable(GL_BLEND);
        dg_gl.glBlendEquation(GL_FUNC_ADD);
        dg_gl.glBlendFunc(GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
        dg_gl.glUniform4f(S.f_quad, f->rect[0], f->rect[1], f->rect[2], f->rect[3]);
    }
    float p[26][4];
    memset(p, 0, sizeof p);
    memcpy(p[0], f->p, sizeof f->p);
    for (int i = 0; i < f->n; i++) memcpy(p[2 + i], f->l[i], sizeof f->l[i]);
    dg_gl.glUniform1i(S.f_src, 0);
    dg_gl.glUniform1i(S.f_kind, f->kind);
    dg_gl.glUniform1i(S.f_n, f->n);
    dg_gl.glUniform2f(S.f_size, (float)W, (float)H);
    dg_gl.glUniform4f(S.f_rect, f->rect[0], f->rect[1], f->rect[2], f->rect[3]);
    dg_gl.glUniform4f(S.f_clip, f->clip[0], f->clip[1], f->clip[2], f->clip[3]);
    dg_gl.glUniform4fv(S.f_p, 2 + f->n, &p[0][0]);
    dg_gl.glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
    S.f_draws++;
    if (pp) {   // tauschen: das neue Bild ist ab jetzt das aktuelle
        GLuint t = S.tex; S.tex = S.scratch; S.scratch = t;
        GLuint b = S.fbo; S.fbo = S.fbo2; S.fbo2 = b;
        dg_gl.glBindFramebuffer(GL_FRAMEBUFFER, S.fbo);
    }
    return pp;
}

void g2d_render(void) {
    if (!S.on) return;
    if (S.lay_pending) layer_flush();
    if (!gl_init()) { S.nv = S.ni = 0; S.nc = S.nfx = 0; S.npass = 0; return; }
    if (S.sync) dg_gl.glFinish();   // Messen: Rest des vorigen Bildes (Anzeige) nicht mitzählen
    double t0 = dg_time_ms();
    dg_gl.glBindFramebuffer(GL_FRAMEBUFFER, S.fbo);
    dg_gl.glViewport(0, 0, W, H);
    dg_gl.glDisable(GL_DEPTH_TEST);
    dg_gl.glDisable(GL_CULL_FACE);
    dg_gl.glDisable(GL_SCISSOR_TEST);
    dg_gl.glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    dg_gl.glActiveTexture(GL_TEXTURE0);
    if (S.nwarm) {   // vorgeladene Texturen je ein Pixel ins Hilfs-FBO zeichnen: der Treiber erledigt seine Vorbereitung jetzt
        dg_gl.glBindFramebuffer(GL_FRAMEBUFFER, S.fbo2);
        dg_gl.glDisable(GL_BLEND);
        dg_gl.glBindVertexArray(S.evao);
        dg_gl.glUseProgram(S.fxprog);
        static const float id[2][4] = {{0, 0, 1, 0}, {0, 0, 0, 0}};   // Affin ohne Drehung: Pixel (0, 0)
        dg_gl.glUniform1i(S.f_src, 0);
        dg_gl.glUniform1i(S.f_kind, FX_XFORM);
        dg_gl.glUniform1i(S.f_n, 0);
        dg_gl.glUniform2f(S.f_size, (float)W, (float)H);
        dg_gl.glUniform4f(S.f_quad, 0, 0, 1, 1);
        dg_gl.glUniform4f(S.f_rect, 0, 0, 1, 1);
        dg_gl.glUniform4f(S.f_clip, 0, 0, 0, 0);
        dg_gl.glUniform4fv(S.f_p, 2, &id[0][0]);
        for (int i = 0; i < S.nwarm; i++) {
            dg_gl.glBindTexture(GL_TEXTURE_2D, S.warm[i]);
            dg_gl.glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
        }
        S.nwarm = 0;
        dg_gl.glBindFramebuffer(GL_FRAMEBUFFER, S.fbo);
    }
    if (S.nv && S.ni) bind_attribs((int)(S.frame % 3));
    S.st.vbo_ms += dg_time_ms() - t0;
    GLuint prog = 0;
    int blend = -1;
    bool sc_on = false;
    GLint sc[4] = {0, 0, 0, 0};
    GLuint tex = (GLuint)-1;
    int ncmd = 0;
    if (S.dump > 0 && (int)S.frame == S.dump) {
        for (int i = 0; i < S.nc; i++) {
            const cmd *c = &S.c[i];
            dg_log("g2d-dump %2d: %s tex=%u blend=%d arten=%08x ecken=%u flaeche=%.2f Bilder", i,
                   c->type == C_DRAW ? "zeichnen" : c->type == C_FX ? "post" : c->type == C_CLEAR ? "leeren" : c->type == C_PASS ? "pass" : "ausschnitt",
                   c->tex, c->blend, c->kmask, c->count, c->area / (W * H));
        }
    }
    for (int i = 0; i < S.nc; i++) {
        const cmd *c = &S.c[i];
        if (c->type == C_CLIP) {   // Ausschnitt: Zeile 0 des FBO = oben, also y direkt
            sc_on = c->tex != 0;
            sc[0] = (GLint)(c->first & 0xFFFF); sc[1] = (GLint)(c->first >> 16); sc[2] = (GLint)(c->count & 0xFFFF); sc[3] = (GLint)(c->count >> 16);
            if (sc_on) {
                dg_gl.glEnable(GL_SCISSOR_TEST);
                dg_gl.glScissor(sc[0], sc[1], sc[2], sc[3]);
            } else dg_gl.glDisable(GL_SCISSOR_TEST);
            continue;
        }
        if (c->type == C_PASS) {   // Modul zeichnet selbst (eigene Programme/Puffer), danach g2d-Zustand neu setzen
            dg_gl.glBindFramebuffer(GL_FRAMEBUFFER, S.fbo);
            S.pass[c->fx].fn(S.pass[c->fx].ctx);
            dg_gl.glBindFramebuffer(GL_FRAMEBUFFER, S.fbo);
            dg_gl.glViewport(0, 0, W, H);
            dg_gl.glDisable(GL_DEPTH_TEST);
            dg_gl.glDepthMask(GL_TRUE);
            dg_gl.glDisable(GL_CULL_FACE);
            dg_gl.glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
            dg_gl.glBlendEquation(GL_FUNC_ADD);
            dg_gl.glActiveTexture(GL_TEXTURE0);
            if (sc_on) { dg_gl.glEnable(GL_SCISSOR_TEST); dg_gl.glScissor(sc[0], sc[1], sc[2], sc[3]); }
            else dg_gl.glDisable(GL_SCISSOR_TEST);
            prog = 0;
            blend = -1;
            tex = (GLuint)-1;
            S.f_draws++;
            continue;
        }
        if (c->type == C_CLEAR) {
            dg_gl.glDisable(GL_BLEND);
            blend = -1;
            dg_gl.glClearColor(((c->first >> 16) & 255) / 255.0f, ((c->first >> 8) & 255) / 255.0f, (c->first & 255) / 255.0f, 1.0f);
            dg_gl.glClear(GL_COLOR_BUFFER_BIT);
            continue;
        }
        if (c->type == C_FX) {
            if ((S.skip & 1) || ((S.skip & 2) && S.fx[c->fx].kind == FX_BLUR)) continue;
            S.f_fill += (double)(S.fx[c->fx].rect[2] - S.fx[c->fx].rect[0]) * (S.fx[c->fx].rect[3] - S.fx[c->fx].rect[1]);
            if (run_fx(&S.fx[c->fx]) && sc_on) { dg_gl.glEnable(GL_SCISSOR_TEST); dg_gl.glScissor(sc[0], sc[1], sc[2], sc[3]); }
            prog = 0;
            blend = -1;
            tex = (GLuint)-1;
            continue;
        }
        if (!c->count || !S.nv || (S.skip & 4)) continue;
        const uint32_t KT = 1u << K_TEX, KS = 1u << K_SOLID, TINT = 0x80000000u;
        GLuint want = S.prog;
        GLint ls = S.u_size, lt = S.u_tex, lm = S.u_mul;
        if (!(c->kmask & ~(KT | KS | TINT))) {
            if ((c->kmask & TINT) || c->blend == B_MUL) { if (S.fast) { want = S.fast; ls = S.fu_size; lt = S.fu_tex; lm = S.fu_mul; } }
            else if (c->kmask == KT && S.ptex) { want = S.ptex; ls = S.pt_size; lt = S.pt_tex; lm = -1; }
            else if (c->kmask == KS && S.psolid) { want = S.psolid; ls = S.ps_size; lt = -1; lm = -1; }
            else if (S.pmix) { want = S.pmix; ls = S.pm_size; lt = S.pm_tex; lm = -1; }
        }
        if (want != prog) {
            dg_gl.glUseProgram(want);
            dg_gl.glBindVertexArray(S.vao);
            dg_gl.glUniform2f(ls, (float)W, (float)H);
            if (lt >= 0) dg_gl.glUniform1i(lt, 0);
            prog = want;
            S.cur_mul = lm;
            blend = -1;
        }
        if (c->blend != blend) { set_blend(c->blend); blend = c->blend; }
        GLuint t = c->tex ? c->tex : S.white;
        if (t != tex) { dg_gl.glBindTexture(GL_TEXTURE_2D, t); tex = t; }
        dg_gl.glDrawElements(GL_TRIANGLES, (GLsizei)c->count, GL_UNSIGNED_INT, (const void *)(uintptr_t)(c->first * sizeof(uint32_t)));
        S.f_draws++;
        ncmd++;
    }
    dg_gl.glDisable(GL_BLEND);
    dg_gl.glDisable(GL_SCISSOR_TEST);
    dg_gl.glBlendEquation(GL_FUNC_ADD);
    dg_gl.glBindVertexArray(0);
    if (S.depth_used) {   // Tiefe nur innerhalb des Bildes gebraucht: nicht in den Speicher zurückschreiben (Kachel-GPU)
        static const GLenum att = GL_DEPTH_ATTACHMENT;
        dg_gl.glBindFramebuffer(GL_FRAMEBUFFER, S.fbo);
        dg_gl.glInvalidateFramebuffer(GL_FRAMEBUFFER, 1, &att);
        S.depth_used = false;
    }
    S.npass = 0;
    double t1 = dg_time_ms();
    S.st.rep_ms += t1 - t0;
    if (S.sync) {
        dg_gl.glFinish();
        S.st.gpu_ms += dg_time_ms() - t1;
    }
    S.st.cmds += ncmd;
    S.st.verts += S.nv;
    S.nv = S.ni = 0;
    S.rg.nv = 0;
    S.nc = S.nfx = 0;
}

unsigned g2d_texture(void) { return S.tex; }

bool g2d_grab(uint32_t *out) {
    if (!S.on || !S.gl_ok || !out) return false;
    if (!S.ffbo) {
        S.ftex = make_tex(W, H, false, NULL);
        dg_gl.glGenFramebuffers(1, &S.ffbo);
        dg_gl.glBindFramebuffer(GL_FRAMEBUFFER, S.ffbo);
        dg_gl.glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, S.ftex, 0);
    }
    // Wie die Anzeige (Licht von gfx.lights inklusive), nur 1:1 in ein eigenes FBO; dg_gpu_present legt „oben“ in die letzte Zeile
    dg_gpu_present_tex(S.tex, W, H, W, H, 0, 0, W, H, false, true, S.ffbo);
    dg_gl.glBindFramebuffer(GL_FRAMEBUFFER, S.ffbo);
    dg_gl.glPixelStorei(GL_PACK_ALIGNMENT, 4);
    dg_gl.glReadPixels(0, 0, W, H, GL_RGBA, GL_UNSIGNED_BYTE, out);
    dg_gl.glBindFramebuffer(GL_FRAMEBUFFER, 0);
    for (int r = 0; r < H / 2; r++)
        for (int c = 0; c < W; c++) {
            uint32_t t = out[r * W + c];
            out[r * W + c] = out[(H - 1 - r) * W + c];
            out[(H - 1 - r) * W + c] = t;
        }
    for (int i = 0; i < W * H; i++) { uint32_t v = out[i]; out[i] = (v & 0xFF) << 16 | (v & 0xFF00) | ((v >> 16) & 0xFF); }
    return true;
}

void g2d_frame_end(void) {
    if (S.ndel) {
        if (S.gl_ok) dg_gl.glDeleteTextures(S.ndel, S.del);
        S.ndel = 0;
    }
    for (int l = 0; l < 2; l++)
        if (S.afull[l] && S.frame - S.last_atlas_reset > 120) { atlas_reset(l); S.last_atlas_reset = S.frame; }
    S.st.frames++;
    S.st.draws += S.f_draws;
    S.st.fill += S.f_fill / ((double)W * H);
    S.f_fill = 0;
    S.st.layers += S.f_layers;
    S.st.lay_kb += S.f_lay_kb;
    S.st.up_kb += S.f_up_kb;
    S.st.rec_lay_ms += S.f_lay_ms;
    S.f_draws = S.f_layers = 0;
    S.f_lay_kb = S.f_up_kb = S.f_lay_ms = 0;
    S.strip_i = 0;
    S.strip_y = 0;
    S.clip_on = false;
    S.frame++;
}

void g2d_stats(char *buf, int n) {
    if (!buf || n <= 0) return;
    buf[0] = 0;
    if (!S.on || !S.st.frames) return;
    double f = S.st.frames;
    int len = snprintf(buf, (size_t)n, " g2d draws=%.0f batches=%.0f ecken=%.0f ebenen=%.1f (%.0fKB, %.2fms) upload=%.0fKB abspielen=%.2fms (Puffer %.2f)",
                       S.st.draws / f, S.st.cmds / f, S.st.verts / f, S.st.layers / f, S.st.lay_kb / f, S.st.rec_lay_ms / f,
                       S.st.up_kb / f, S.st.rep_ms / f, S.st.vbo_ms / f);
    if (S.sync && len > 0 && len < n) snprintf(buf + len, (size_t)(n - len), " gpu=%.2fms", S.st.gpu_ms / f);
    len = (int)strlen(buf);
    if (len < n) snprintf(buf + len, (size_t)(n - len), " fill=%.1f tex=%.0fMB", S.st.fill / f, (double)(S.tbytes + S.abytes) / 1048576.0);
    memset(&S.st, 0, sizeof S.st);
}

// --- Zustand --------------------------------------------------------------------------------------------------------
static int env_force(void) {   // DG_G2D=0/1: -1 = keine Vorgabe
    const char *e = getenv("DG_G2D");
    return e && *e ? (atoi(e) != 0) : -1;
}

static void update_on(void) {
    bool on = S.want && dg_gpu_on() && dg_w == W && dg_h == H;
    if (on && !gl_init()) on = false;
    if (on != S.on) {
        dg_log("g2d: %s", on ? "an – 2D-Zeichnen auf der GPU" : "aus");
        if (!on) { S.nv = S.ni = 0; S.nc = S.nfx = 0; }
    }
    S.on = on;
    g2d_rec = on && !S.lay_on;
}

void g2d_game_open(bool want) {
    int f = env_force();
    S.want = f >= 0 ? f == 1 : want;
    update_on();
}

bool g2d_enable(bool on) {
    int f = env_force();
    S.want = f >= 0 ? f == 1 : on;
    update_on();
    return S.on;
}

bool g2d_enabled(void) { return S.on; }

void g2d_screen_changed(void) {
    if (S.want) update_on();
}

void g2d_game_close(void) {
    if (S.lay_on) { dg_fb = S.lay_saved; S.lay_on = false; }
    if (S.lay_pending) { S.lay_pending = false; lay_fill(0, H); }
    S.nv = S.ni = 0;
    S.nc = S.nfx = 0;
    S.npass = 0;
    S.nwarm = 0;
    textures_free();
    if (S.gl_ok && S.ndel) { dg_gl.glDeleteTextures(S.ndel, S.del); S.ndel = 0; }
    S.want = false;
    if (S.on) dg_log("g2d: aus (Spielende)");
    S.on = false;
    g2d_rec = false;
}

void g2d_shutdown(void) {
    g2d_game_close();
    if (!S.gl_ok) return;
    for (int p = 0; p < 2; p++)
        for (int i = 0; i < STRIP_MAX; i++)
            if (S.strip[p][i]) { dg_gl.glDeleteTextures(1, &S.strip[p][i]); S.strip[p][i] = 0; }
    GLuint t[4] = {S.tex, S.scratch, S.white, S.ftex};
    dg_gl.glDeleteTextures(S.ftex ? 4 : 3, t);
    dg_gl.glDeleteFramebuffers(1, &S.fbo);
    dg_gl.glDeleteFramebuffers(1, &S.fbo2);
    if (S.depth_rb) dg_gl.glDeleteRenderbuffers(1, &S.depth_rb);
    if (S.fast) dg_gl.glDeleteProgram(S.fast);
    if (S.fast2) dg_gl.glDeleteProgram(S.fast2);
    if (S.ptex) dg_gl.glDeleteProgram(S.ptex);
    if (S.psolid) dg_gl.glDeleteProgram(S.psolid);
    if (S.pmix) dg_gl.glDeleteProgram(S.pmix);
    if (S.blurprog) dg_gl.glDeleteProgram(S.blurprog);
    if (S.blur4) dg_gl.glDeleteProgram(S.blur4);
    if (S.ffbo) dg_gl.glDeleteFramebuffers(1, &S.ffbo);
    dg_gl.glDeleteBuffers(3, S.vbo);
    dg_gl.glDeleteBuffers(3, S.ibo);
    dg_gl.glDeleteVertexArrays(1, &S.vao);
    dg_gl.glDeleteVertexArrays(1, &S.evao);
    dg_gl.glDeleteProgram(S.prog);
    dg_gl.glDeleteProgram(S.fxprog);
    free(S.v); free(S.ix); free(S.c); free(S.fx); free(S.te); free(S.th); free(S.del); free(S.conv); free(S.lay);
    memset(&S, 0, sizeof S);
}

// --- Lua: Module, die direkt in dg_fb schreiben, laufen in einer CPU-Ebene ---------------------------------------------------
static int wrap_call(lua_State *L) {
    bool lay = g2d_rec;   // nur wenn gerade aufgezeichnet wird (verschachtelt: die äußere Ebene gilt)
    if (lay) g2d_layer_begin();
    lua_pushvalue(L, lua_upvalueindex(1));
    lua_insert(L, 1);
    int st = lua_pcall(L, lua_gettop(L) - 1, LUA_MULTRET, 0);
    if (lay && S.lay_on && !S.lay_touch && getenv("DG_G2D_LAYLOG"))
        dg_log("g2d-ebene von %s", (const char *)lua_touserdata(L, lua_upvalueindex(2)));
    if (lay) g2d_layer_end();
    if (st != LUA_OK) return lua_error(L);
    return lua_gettop(L);
}

void g2d_lua_wrap(lua_State *L) {
    if (lua_getfield(L, LUA_REGISTRYINDEX, "dg.g2dwrap") != LUA_TNIL) { lua_pop(L, 1); return; }
    lua_pop(L, 1);
    lua_pushboolean(L, 1);
    lua_setfield(L, LUA_REGISTRYINDEX, "dg.g2dwrap");
    static const char *const F[][2] = {
        {"tmap", "render"}, {"m7", "render"},   // tmap.sprite zeichnet mit GPU-2D immer selbst (E2)
        {"m7", "minimap"}, {"g3d", "draw2d"}, {"g3d", "flush"},
        {"ray", "render"},  {"ray", "flush"},   {"vox", "render"}, {"blk", "render"}, {"blk", "redraw"}, {"road", "render"},
        {"road", "draw"},   {"sky", "draw"},
    };
    int n = 0;
    for (size_t i = 0; i < sizeof F / sizeof F[0]; i++) {
        if (lua_getglobal(L, F[i][0]) == LUA_TTABLE) {
            if (lua_getfield(L, -1, F[i][1]) == LUA_TFUNCTION) {
                lua_pushlightuserdata(L, (void *)F[i][1]);   // Name (nur fürs Log DG_G2D_LAYLOG)
                lua_pushcclosure(L, wrap_call, 2);
                lua_setfield(L, -2, F[i][1]);
                n++;
            } else lua_pop(L, 1);
        }
        lua_pop(L, 1);
    }
    dg_log("g2d: %d Modulfunktionen zeichnen über CPU-Ebenen (tmap/m7/g3d/…)", n);
}
