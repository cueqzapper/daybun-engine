// dgcore – GPU-Pfad: Funktionen laden, Shader bauen, Bild anzeigen (siehe dg_gpu.h).
#include "dg_gpu.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "dg.h"

dg_gl_api dg_gl;
dg_gpu_stats dg_gpu_st;
dg_lighting dg_light;

static struct {
    bool on, es;
    float aniso;
    GLuint prog, tex, vao, lprog, rprog;
    GLint u_tex, u_dark, u_clear, u_nclear, u_size, u_swz;
    GLint l_c, l_col, l_size, l_clear, l_nclear;
    GLint r_va, r_vb, r_size, r_col;
    int tw, th;
    bool smooth;
} G;

const char *dg_gpu_header(void) {
    return G.es ? "#version 300 es\nprecision highp float;\nprecision highp int;\nprecision mediump sampler2DArray;\n"
                : "#version 330 core\n";
}

static bool has_ext(const char *name) {
    GLint n = 0;
    dg_gl.glGetIntegerv(GL_NUM_EXTENSIONS, &n);
    for (GLint i = 0; i < n; i++) {
        const char *e = (const char *)dg_gl.glGetStringi(GL_EXTENSIONS, (GLuint)i);
        if (e && !strcmp(e, name)) return true;
    }
    return false;
}

static const char *G_defs = "";
void dg_gpu_defines(const char *defs) { G_defs = defs ? defs : ""; }

static GLuint compile(const char *name, GLenum type, const char *src) {
    GLuint s = dg_gl.glCreateShader(type);
    const char *parts[3] = {dg_gpu_header(), G_defs, src};
    dg_gl.glShaderSource(s, 3, parts, NULL);
    dg_gl.glCompileShader(s);
    GLint ok = 0;
    dg_gl.glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
    if (!ok) {
        char log[2048] = "";
        dg_gl.glGetShaderInfoLog(s, sizeof log, NULL, log);
        dg_log("gpu: Shader %s (%s) fehlerhaft:\n%s", name, type == GL_VERTEX_SHADER ? "vs" : "fs", log);
        dg_gl.glDeleteShader(s);
        return 0;
    }
    return s;
}

GLuint dg_gpu_program(const char *name, const char *vs, const char *fs, const char *const *attribs) {
    GLuint v = compile(name, GL_VERTEX_SHADER, vs), f = v ? compile(name, GL_FRAGMENT_SHADER, fs) : 0;
    if (!v || !f) { if (v) dg_gl.glDeleteShader(v); return 0; }
    GLuint p = dg_gl.glCreateProgram();
    dg_gl.glAttachShader(p, v);
    dg_gl.glAttachShader(p, f);
    for (int i = 0; attribs && attribs[i]; i++) dg_gl.glBindAttribLocation(p, (GLuint)i, attribs[i]);
    dg_gl.glLinkProgram(p);
    dg_gl.glDeleteShader(v);
    dg_gl.glDeleteShader(f);
    GLint ok = 0;
    dg_gl.glGetProgramiv(p, GL_LINK_STATUS, &ok);
    if (!ok) {
        char log[2048] = "";
        dg_gl.glGetProgramInfoLog(p, sizeof log, NULL, log);
        dg_log("gpu: Programm %s nicht gelinkt:\n%s", name, log);
        dg_gl.glDeleteProgram(p);
        return 0;
    }
    return p;
}

// Anzeige: ein Dreieck über das Zielrechteck, Textur XRGB8888 als RGBA hochgeladen (Bytes B, G, R, X) -> .bgr
static const char *PRESENT_VS =
    "out vec2 uv;\n"
    "void main() {\n"
    "  vec2 p = vec2(float((gl_VertexID << 1) & 2), float(gl_VertexID & 2));\n"
    "  uv = p;\n"   // Dreieck reicht bis 2: sichtbar ist 0..1 (ganzes Bild)
    "  gl_Position = vec4(p.x * 2.0 - 1.0, 1.0 - p.y * 2.0, 0.0, 1.0);\n"
    "}\n";
static const char *PRESENT_FS =
    "in vec2 uv;\n"
    "uniform sampler2D tex;\n"
    "uniform vec4 dark;\n"                        // Dunkelheit (gfx.lights): rgb + Deckkraft, 0 = aus
    "uniform vec4 clr[8];\n"                      // Rechtecke ohne Dunkelheit (Bildpixel x0, y0, x1, y1), weicher Rand
    "uniform int nclr;\n"
    "uniform vec2 size;\n"
    "uniform int swz;\n"                          // 1 = Textur ist RGBA (GPU-2D-FBO, dg_g2d), 0 = XRGB-Bytes (dg_fb)
    "out vec4 o;\n"
    "void main() {\n"
    "  vec4 t = texture(tex, uv);\n"
    "  vec3 c = swz == 1 ? t.rgb : t.bgr;\n"
    "  if (dark.a <= 0.0) { o = vec4(c, 1.0); return; }\n"   // ohne Dunkelheit nur kopieren (Mali-G31 MC1: jeder Vollbild-Pass zählt)
    "  float a = dark.a;\n"
    "  vec2 p = uv * size;\n"
    "  for (int i = 0; i < 8; i++) {\n"
    "    if (i >= nclr) break;\n"
    "    vec4 r = clr[i];\n"
    "    a *= smoothstep(0.0, 24.0, length(max(max(r.xy - p, p - r.zw), 0.0)));\n"
    "  }\n"
    "  o = vec4(mix(c, dark.rgb, a), 1.0);\n"
    "}\n";
// Licht (gfx.lights): ein Quadrat um den Kreis (Ecken aus gl_VertexID), additiv geblendet; Abfall wie gfx_glow
static const char *LIGHT_VS =
    "uniform vec4 c;\n"                           // Mitte x, y, Radius (Bildpuffer-Pixel)
    "uniform vec2 size;\n"                        // Bildpuffer w, h
    "out vec2 p;\n"
    "void main() {\n"
    "  vec2 k = vec2(float(gl_VertexID & 1), float(gl_VertexID >> 1)) * 2.0 - 1.0;\n"
    "  p = c.xy + k * c.z;\n"
    "  vec2 uv = p / size;\n"
    "  gl_Position = vec4(uv.x * 2.0 - 1.0, 1.0 - uv.y * 2.0, 0.0, 1.0);\n"
    "}\n";
static const char *LIGHT_FS =
    "in vec2 p;\n"
    "uniform vec4 c;\n"
    "uniform vec4 col;\n"                         // rgb, Stärke 0..1
    "uniform vec2 size;\n"
    "uniform vec4 clr[8];\n"
    "uniform int nclr;\n"
    "out vec4 o;\n"
    "void main() {\n"
    "  vec2 d = p - c.xy;\n"
    "  float t = 1.0 - dot(d, d) / (c.z * c.z);\n"
    "  if (t <= 0.0) discard;\n"
    "  float m = 1.0;\n"
    "  for (int i = 0; i < 8; i++) {\n"
    "    if (i >= nclr) break;\n"
    "    vec4 r = clr[i];\n"
    "    m *= smoothstep(0.0, 24.0, length(max(max(r.xy - p, p - r.zw), 0.0)));\n"
    "  }\n"
    "  o = vec4(col.rgb * (t * t * col.a * m), 0.0);\n"
    "}\n";
// Lichtstrahl (gfx.lights polys): ein Dreieck, flache Farbe, additiv
static const char *RAY_VS =
    "uniform vec4 va;\n"                          // Ecken 1 und 2 (Bildpuffer-Pixel)
    "uniform vec4 vb;\n"                          // Ecke 3
    "uniform vec2 size;\n"
    "void main() {\n"
    "  vec2 q = gl_VertexID == 0 ? va.xy : (gl_VertexID == 1 ? va.zw : vb.xy);\n"
    "  vec2 uv = q / size;\n"
    "  gl_Position = vec4(uv.x * 2.0 - 1.0, 1.0 - uv.y * 2.0, 0.0, 1.0);\n"
    "}\n";
static const char *RAY_FS =
    "uniform vec4 col;\n"
    "out vec4 o;\n"
    "void main() { o = vec4(col.rgb * col.a, 0.0); }\n";

// Desktop-GL 3.3 kennt diese nicht (erst 4.1/4.3); wer sie nutzt, prüft auf NULL
static bool optional_fn(const char *n) { return !strcmp(n, "glInvalidateFramebuffer") || !strcmp(n, "glClearDepthf"); }

bool dg_gpu_init(void *(*getproc)(const char *name), bool es) {
    memset(&G, 0, sizeof G);
    G.es = es;
    bool ok = true;
#define DG_GL_LOAD(ret, name, args)                                    \
    dg_gl.name = (ret(DG_GLAPI *) args)getproc(#name);                   \
    if (!dg_gl.name && !optional_fn(#name)) {                            \
        dg_log("gpu: Funktion %s fehlt", #name);                         \
        ok = false;                                                      \
    }
    DG_GL_FUNCS(DG_GL_LOAD)
#undef DG_GL_LOAD
    if (!ok) return false;
    dg_log("gpu: %s | %s | %s | GLSL %s", (const char *)dg_gl.glGetString(GL_VENDOR), (const char *)dg_gl.glGetString(GL_RENDERER),
           (const char *)dg_gl.glGetString(GL_VERSION), (const char *)dg_gl.glGetString(GL_SHADING_LANGUAGE_VERSION));
    if (has_ext("GL_EXT_texture_filter_anisotropic") || has_ext("GL_ARB_texture_filter_anisotropic"))
        dg_gl.glGetFloatv(GL_MAX_TEXTURE_MAX_ANISOTROPY_EXT, &G.aniso);
    G.prog = dg_gpu_program("present", PRESENT_VS, PRESENT_FS, NULL);
    if (!G.prog) return false;
    G.u_tex = dg_gl.glGetUniformLocation(G.prog, "tex");
    G.u_dark = dg_gl.glGetUniformLocation(G.prog, "dark");
    G.u_clear = dg_gl.glGetUniformLocation(G.prog, "clr");
    G.u_nclear = dg_gl.glGetUniformLocation(G.prog, "nclr");
    G.u_size = dg_gl.glGetUniformLocation(G.prog, "size");
    G.u_swz = dg_gl.glGetUniformLocation(G.prog, "swz");
    G.lprog = dg_gpu_program("light", LIGHT_VS, LIGHT_FS, NULL);   // fehlt es, zeichnet gfx.lights in Software
    if (G.lprog) {
        G.l_c = dg_gl.glGetUniformLocation(G.lprog, "c");
        G.l_col = dg_gl.glGetUniformLocation(G.lprog, "col");
        G.l_size = dg_gl.glGetUniformLocation(G.lprog, "size");
        G.l_clear = dg_gl.glGetUniformLocation(G.lprog, "clr");
        G.l_nclear = dg_gl.glGetUniformLocation(G.lprog, "nclr");
    }
    G.rprog = dg_gpu_program("ray", RAY_VS, RAY_FS, NULL);
    if (G.rprog) {
        G.r_va = dg_gl.glGetUniformLocation(G.rprog, "va");
        G.r_vb = dg_gl.glGetUniformLocation(G.rprog, "vb");
        G.r_size = dg_gl.glGetUniformLocation(G.rprog, "size");
        G.r_col = dg_gl.glGetUniformLocation(G.rprog, "col");
    } else if (G.lprog) {   // ohne Strahlen-Programm alles in Software (gfx.lights zeichnet dann sofort)
        dg_gl.glDeleteProgram(G.lprog);
        G.lprog = 0;
    }
    dg_gl.glGenVertexArrays(1, &G.vao);
    dg_gl.glGenTextures(1, &G.tex);
    G.on = true;
    dg_log("gpu: an (%s, Anisotropie %.0f)", es ? "GLES" : "Desktop-GL", G.aniso);
    return true;
}

bool dg_gpu_on(void) { return G.on; }
bool dg_gpu_lights_on(void) { return G.on && G.lprog; }
float dg_gpu_max_aniso(void) { return G.aniso; }

void dg_gpu_shutdown(void) {
    if (!G.on) return;
    dg_gl.glDeleteTextures(1, &G.tex);
    dg_gl.glDeleteVertexArrays(1, &G.vao);
    dg_gl.glDeleteProgram(G.prog);
    if (G.lprog) dg_gl.glDeleteProgram(G.lprog);
    if (G.rprog) dg_gl.glDeleteProgram(G.rprog);
    G.on = false;
}

static void draw_present(int w, int h, int ow, int oh, int x, int y, int dw, int dh, bool rgba, GLuint fbo);

void dg_gpu_present(const uint32_t *fb, int w, int h, int ow, int oh, int x, int y, int dw, int dh, bool smooth) {
    if (!G.on) return;
    dg_gl.glActiveTexture(GL_TEXTURE0);
    dg_gl.glBindTexture(GL_TEXTURE_2D, G.tex);
    dg_gl.glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
    dg_gl.glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);
    if (w != G.tw || h != G.th) {
        dg_gl.glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, fb);
        dg_gl.glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        dg_gl.glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        G.tw = w; G.th = h; G.smooth = !smooth;
    } else {
        dg_gl.glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, w, h, GL_RGBA, GL_UNSIGNED_BYTE, fb);
    }
    if (G.smooth != smooth) {
        GLint f = smooth ? GL_LINEAR : GL_NEAREST;
        dg_gl.glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, f);
        dg_gl.glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, f);
        G.smooth = smooth;
    }
    draw_present(w, h, ow, oh, x, y, dw, dh, false, 0);
    dg_gpu_lights_done();
}

void dg_gpu_present_tex(GLuint tex, int w, int h, int ow, int oh, int x, int y, int dw, int dh, bool smooth, bool rgba, GLuint fbo) {
    if (!G.on) return;
    dg_gl.glActiveTexture(GL_TEXTURE0);
    dg_gl.glBindTexture(GL_TEXTURE_2D, tex);
    GLint f = smooth ? GL_LINEAR : GL_NEAREST;
    dg_gl.glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, f);
    dg_gl.glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, f);
    draw_present(w, h, ow, oh, x, y, dw, dh, rgba, fbo);
}

void dg_gpu_lights_done(void) {
    dg_light.set = false;
    dg_light.n = dg_light.nclear = dg_light.npoly = 0;
}

// Gebundene Textur (Einheit 0) samt Licht dieses Bildes in das Rechteck (x, y, dw, dh) des Ziels (ow×oh) zeichnen
static void draw_present(int w, int h, int ow, int oh, int x, int y, int dw, int dh, bool rgba, GLuint fbo) {
    dg_gl.glBindFramebuffer(GL_FRAMEBUFFER, fbo);
    dg_gl.glDisable(GL_DEPTH_TEST);
    dg_gl.glDisable(GL_BLEND);
    dg_gl.glDisable(GL_CULL_FACE);
    dg_gl.glDisable(GL_SCISSOR_TEST);
    dg_gl.glViewport(0, 0, ow, oh);
    dg_gl.glClearColor(0, 0, 0, 1);
    dg_gl.glClear(GL_COLOR_BUFFER_BIT);
    // Zielrechteck: Viewport aufs Rechteck (GL zählt y von unten), ein großes Dreieck deckt es ab
    dg_gl.glViewport(x, oh - y - dh, dw, dh);
    dg_gl.glUseProgram(G.prog);
    dg_gl.glUniform1i(G.u_tex, 0);
    dg_gl.glUniform1i(G.u_swz, rgba ? 1 : 0);
    // Licht dieses Bildes (gfx.lights): Dunkelheit im Anzeige-Shader, Lichtkreise additiv darüber
    const dg_lighting *L = &dg_light;
    float clr[DG_LIGHT_CLEAR_MAX * 4];
    int nc = L->set ? L->nclear : 0;
    for (int i = 0; i < nc; i++) {
        clr[i * 4 + 0] = L->clear[i][0]; clr[i * 4 + 1] = L->clear[i][1];   // Bildpixel x0, y0, x1, y1
        clr[i * 4 + 2] = L->clear[i][0] + L->clear[i][2]; clr[i * 4 + 3] = L->clear[i][1] + L->clear[i][3];
    }
    float da = L->set ? L->dark_a / 255.0f : 0.0f;
    dg_gl.glUniform4f(G.u_dark, ((L->dark >> 16) & 255) / 255.0f, ((L->dark >> 8) & 255) / 255.0f, (L->dark & 255) / 255.0f, da);
    dg_gl.glUniform1i(G.u_nclear, nc);
    if (nc) dg_gl.glUniform4fv(G.u_clear, nc, clr);
    dg_gl.glUniform2f(G.u_size, (float)w, (float)h);
    dg_gl.glBindVertexArray(G.vao);
    dg_gl.glDrawArrays(GL_TRIANGLES, 0, 3);
    if (L->set && L->npoly > 0 && G.rprog) {   // Lichtstrahlen zuerst (liegen hinter den Lichtkreisen)
        dg_gl.glEnable(GL_BLEND);
        dg_gl.glBlendFunc(GL_ONE, GL_ONE);
        dg_gl.glUseProgram(G.rprog);
        dg_gl.glUniform2f(G.r_size, (float)w, (float)h);
        for (int i = 0; i < L->npoly; i++) {
            const float *q = L->poly[i];
            uint32_t c = (uint32_t)q[6];
            dg_gl.glUniform4f(G.r_va, q[0], q[1], q[2], q[3]);
            dg_gl.glUniform4f(G.r_vb, q[4], q[5], 0.0f, 0.0f);
            dg_gl.glUniform4f(G.r_col, ((c >> 16) & 255) / 255.0f, ((c >> 8) & 255) / 255.0f, (c & 255) / 255.0f, q[7] / 255.0f);
            dg_gl.glDrawArrays(GL_TRIANGLES, 0, 3);
        }
        dg_gl.glDisable(GL_BLEND);
    }
    if (L->set && L->n > 0 && G.lprog) {
        dg_gl.glEnable(GL_BLEND);
        dg_gl.glBlendFunc(GL_ONE, GL_ONE);
        dg_gl.glUseProgram(G.lprog);
        dg_gl.glUniform2f(G.l_size, (float)w, (float)h);
        dg_gl.glUniform1i(G.l_nclear, nc);
        if (nc) dg_gl.glUniform4fv(G.l_clear, nc, clr);
        for (int i = 0; i < L->n; i++) {
            const float *l = L->l[i];
            uint32_t c = (uint32_t)l[3];
            dg_gl.glUniform4f(G.l_c, l[0], l[1], l[2], 0.0f);
            dg_gl.glUniform4f(G.l_col, ((c >> 16) & 255) / 255.0f, ((c >> 8) & 255) / 255.0f, (c & 255) / 255.0f, l[4] / 255.0f);
            dg_gl.glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
        }
        dg_gl.glDisable(GL_BLEND);
    }
    dg_gl.glBindVertexArray(0);
}
