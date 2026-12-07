// dgcore – Voxel-Gelände auf der GPU (OpenGL ES 3.0). Nur von dg_vox.c eingebunden (braucht dessen Karte M, Kamera C, …).
//
// Warum so: Die CPU-Spalten von Voxel Space sind auf einem Miyoo das Schnellste, was geht. Ein Gerät mit GPU (RG35XX Pro:
// Mali-G31, Panfrost) rechnet dasselbe Höhenfeld als Dreiecksnetz in einem Bruchteil der Zeit und in voller Auflösung.
//
// Aufbau (docs/engine/GPU-PFAD.md):
//   * Netz: CDLOD (Strugar 2009). Ein Quadtree in Weltkoordinaten wählt pro Bild Flecken (16×16 Zellen) der Stufe L
//     (Zellweite 2^L Texel) nach Entfernung; ein Fleck ist eine Instanz desselben Gitters (ein Zeichenaufruf). Am Ende jedes
//     Bereichs gleiten die ungeraden Gitterpunkte stufenlos auf das Raster der nächsten Stufe (Geomorphing): keine Risse,
//     kein Springen. Höhe immer aus Stufe 0 der Karte (bilinear wie die CPU) – an der Grenze tasten beide Seiten denselben Ort ab.
//   * Projektion exakt wie die CPU (project(): Neigen = Scherung um den Horizont, Rollmodus 1 = Scherung, echtes Rollen über
//     den Zwischenpuffer RB). Damit passen Modelle, Sprites, vox_project und vox_pick ohne Änderung.
//   * Fragment: Kartenfarbe (Mips, anisotrop), Nebel (je Spalte beim dynamischen Himmel), Tageslicht und Wolkenschatten,
//     Punktlichter, Körnung (triplanar), Material-Kacheln (Boden/Wand nach Neigung, Pixel-Look), Decals, Wassermarke.
//   * Ausgabe: Farbe (BGRA = Framebuffer-Format) und Tiefe (16 Bit wie ZB, plus Wasser- und Deckungsbit) werden zurück-
//     gelesen. Ab da läuft alles wie bisher: Himmel in die freien Pixel, Modelle/Props/Sprites mit Z-Test, Wasser-Spiegelung,
//     AO/Umriss/Farbe, dann Lua (HUD, post.*). Rücklesen kostet etwas, hält aber alle Funktionen der Engine am Leben.
// Was die GPU noch nicht kann (Decke, Wände, Rundungen = Minen/Höhlen; Editor-Ansicht mit clip) rechnet weiter die CPU.
#include "dg_gpu.h"

static bool vg_clouds_on;
static bool vs_dirty = true;   // Sonnenschatten neu rechnen (Karte geändert)   // dieses Bild: Wolken zeichnet die GPU (dynamischer Himmel), die CPU nur die Atmosphäre

#define VG_N 16          // Zellen je Fleck und Achse
#define VG_LMAX 9        // Stufen 0..8
#define VG_MAXP 4096     // Flecken je Bild
#define VG_U(name) VG.u.name = dg_gl.glGetUniformLocation(VG.prog, #name)

static struct {
    bool tried, ok, off;
    GLuint prog, vao, vbo, ibo, ivbo, fbo, rb[3];
    GLuint t_map, t_fog, t_cloud, t_det, t_smat, t_jit, t_tiles, t_dec, t_decp, t_atlas, t_wsd, t_bed, t_wlv;
    int rbw, rbh, nidx;
    int map_w, map_h;
    bool has_wsd, has_smat, has_dec;
    float tlay[VOX_MAT_MAX], slay[VOX_MAT_MAX];
    float inst[VG_MAXP * 4];
    int np;
    float range[VG_LMAX + 1];
    int lmax;
    uint32_t *dep;
    GLuint pbo[2];
    int frames;
    double read_sum;
    int readmode;     // 1 direkt, 2 Pixel-Pack-Buffer (Standard)
    struct {
        GLint u_campos, u_cam, u_proj, u_vp, u_mapsz, u_morph, u_map, u_fog, u_fogcol, u_fogtex, u_dyn, u_la, u_cloud, u_cloudk,
            u_sk, u_sadd, u_nlit, u_lit, u_litc, u_det, u_grain, u_srf, u_smat, u_jit, u_tiles, u_tlay, u_slay, u_tdsh, u_dec,
            u_decp, u_atlas, u_ndec, u_wsd, u_water, u_aniso, u_shad, u_shk, u_bed, u_wlv;
    } u;
} VG;

// ---------------------------------------------------------------------------------------------------------------------
static const char *VG_VS =
    "layout(location = 0) in vec2 a_grid;\n"      // 0..VG_N
    "layout(location = 1) in vec4 a_node;\n"      // Ursprung (Welt, ganzzahlig, ohne Umbruch), Zellweite, Stufe
    "uniform vec2 u_campos;\n"                    // Kamera (Karte, umgebrochen)
    "uniform vec4 u_cam;\n"                       // cos, sin Blickrichtung, Kamerahöhe, Höhenmaßstab
    "uniform vec4 u_proj;\n"                      // focal, cx, Horizontzeile (im Ziel), roll (Scherung)
    "uniform vec4 u_vp;\n"                        // Breite, Höhe des Ziels, A, B (Tiefe: z_ndc = A + B / f)
    "uniform vec2 u_mapsz;\n"
    "uniform vec2 u_morph[10];\n"                 // je Stufe: Beginn, 1 / Länge der Gleitstrecke
    "uniform sampler2D u_map;\n"
    "out vec3 v_rel;\n"                           // Ort relativ zur Kamera (x, y), Welthöhe
    "out float v_f;\n"                            // Kameratiefe
    "out vec2 v_g;\n"                             // Gefälle (Welthöhe je Texel)
    "float hgt(vec2 p) { return textureLod(u_map, p / u_mapsz, 0.0).a * (255.0 * u_cam.w); }\n"
    "void main() {\n"
    "  vec2 pa = a_node.xy + a_grid * a_node.z;\n"
    "  vec2 rel = pa - u_campos;\n"
    "  float d = length(vec3(rel, hgt(pa) - u_cam.z));\n"
    "  vec2 m = u_morph[int(a_node.w + 0.5)];\n"
    "  float k = clamp((d - m.x) * m.y, 0.0, 1.0);\n"
    "  pa -= fract(a_grid * 0.5) * 2.0 * a_node.z * k;\n"
    "  rel = pa - u_campos;\n"
    "  float h = hgt(pa);\n"
    "  v_g = vec2(hgt(pa + vec2(0.5, 0.0)) - hgt(pa - vec2(0.5, 0.0)), hgt(pa + vec2(0.0, 0.5)) - hgt(pa - vec2(0.0, 0.5)));\n"
    "  float f = rel.x * u_cam.x + rel.y * u_cam.y;\n"
    "  float r = -rel.x * u_cam.y + rel.y * u_cam.x;\n"
    "  float X = u_proj.y * f + r * u_proj.x;\n"
    "  float Y = u_proj.z * f + u_proj.w * r * u_proj.x - (h - u_cam.z) * u_proj.x;\n"
    "  v_rel = vec3(rel, h);\n"
    "  v_f = f;\n"
    "  gl_Position = vec4(2.0 * X / u_vp.x - f, 2.0 * Y / u_vp.y - f, u_vp.z * f + u_vp.w, f);\n"
    "}\n";

static const char *VG_FS =
    "in vec3 v_rel;\n"
    "in float v_f;\n"
    "in vec2 v_g;\n"
    "uniform vec2 u_campos;\n"
    "uniform vec2 u_mapsz;\n"
    "uniform sampler2D u_map;\n"
    "uniform vec4 u_fog;\n"                       // Nebelbeginn, 1/Länge, Nebel je Spalte (0/1), –
    "uniform vec3 u_fogcol;\n"
    "uniform sampler2D u_fogtex;\n"
    "uniform vec4 u_dyn;\n"                       // dynamischer Himmel (0/1), lk, Wolkenschatten (0/1), –
    "uniform vec3 u_la;\n"
    "uniform sampler2D u_cloud;\n"
    "uniform vec4 u_cloudk;\n"                    // k, ox, oy (Schattentexel = Welt·k + o)
    "uniform float u_sk[16];\n"
    "uniform vec3 u_sadd[16];\n"
    "uniform int u_nlit;\n"
    "uniform vec4 u_lit[24];\n"                   // relativ x, y, Welt z, 1/R²
    "uniform vec3 u_litc[24];\n"                  // Farbe · Stärke / 256
    "uniform sampler2D u_det;\n"
    "uniform float u_grain;\n"                    // Körnung (Stärke ohne Nebel, 1/256-Einheiten der CPU)
    "uniform vec4 u_srf;\n"                       // Stärke der Kacheln, lt0, lt1, an (0/1)
    "uniform sampler2D u_smat;\n"
    "uniform sampler2D u_jit;\n"
    "uniform mediump sampler2DArray u_tiles;\n"
    "uniform float u_tlay[16];\n"
    "uniform float u_slay[16];\n"
    "uniform vec2 u_tdsh;\n"                      // Kacheltexel je Welteinheit: Boden, Wand
    "uniform sampler2D u_dec;\n"
    "uniform highp sampler2D u_decp;\n"
    "uniform sampler2D u_atlas;\n"
    "uniform int u_ndec;\n"
    "uniform sampler2D u_wsd;\n"
    "uniform vec4 u_water;\n"                     // Wasser an (0/1), Höhenmaßstab
    "uniform sampler2D u_bed;\n"                  // Bettfarbe ohne Wasser (trockene Ufer und Böschungen)
    "uniform sampler2D u_wlv;\n"                  // Wasserspiegel je Texel (am Ufer auf die Nachbarn ausgedehnt)
    "uniform sampler2D u_shad;\n"                 // Sonnenschatten (Licht 0..1 je Kartentexel)
    "uniform vec4 u_shk;\n"                       // Stärke, Richtung zur Sonne (normiert, Welt)
    "layout(location = 0) out vec4 o_col;\n"
    "layout(location = 1) out vec4 o_dep;\n"
    "const float PI2 = 6.2831853;\n"
    "float warpv(float x) { float t = PI2 * x / 256.0; return 1.8 * sin(5.0 * t + 0.4) + 0.7 * sin(11.0 * t + 2.1) + 0.25 * sin(23.0 * t + 4.0); }\n"
    "float warpu(float x) { float t = PI2 * x / 256.0; return 3.0 * sin(5.0 * t + 1.3) + 1.6 * sin(13.0 * t + 5.2) + 0.7 * sin(29.0 * t + 0.9); }\n"
    // Körnung: Stufe L (>= 0: Mip L, < 0: feinere Oktave aus Stufe 0 mit eigenem Versatz), nächster Texel wie die CPU
    "float dsamp(vec2 p, float L) {\n"
    "  if (L >= 0.0) return textureLod(u_det, p * (8.0 / 128.0), L).r * 255.0 - 128.0;\n"
    "  float s = exp2(-L);\n"
    "  return textureLod(u_det, (p * 8.0 * s + vec2(-L * 2897.0, -L * 1733.0)) / 128.0, 0.0).r * 255.0 - 128.0;\n"
    "}\n"
    "float dsamp2(vec2 p, float L0, float L1, float fr) { return L0 == L1 ? dsamp(p, L0) : mix(dsamp(p, L0), dsamp(p, L1), fr); }\n"
    "float lum(vec3 c) { return dot(c, vec3(0.30, 0.59, 0.11)); }\n"
    "void main() {\n"
    "  vec2 w = u_campos + v_rel.xy;\n"           // Kartenort (ohne Umbruch)
    "  float f = v_f;\n"
    "  vec3 c = texture(u_map, w / u_mapsz).bgr;\n"
    // Wasser wie water_mark der CPU: nass nur, wo Wasser liegt UND der Punkt nicht über dem Spiegel (+0,25) – sonst
    // färbte die Wasserlinie zwischen zwei Texeln die Böschung blau. Trockenes zeigt die Bettfarbe ohne Wassertönung.
    "  float wet = 0.0;\n"
    "  if (u_water.x > 0.5) {\n"
    "    float lvl = texture(u_wlv, w / u_mapsz).r * 255.0 * u_water.y;\n"
    "    float wsd = texture(u_wsd, w / u_mapsz).r * 255.0 - 128.0;\n"
    "    if (wsd > 0.0 && v_rel.z <= lvl + 0.25) wet = 1.0; else c = texture(u_bed, w / u_mapsz).bgr;\n"
    "  }\n"
    // Wellen (nur GPU): vier laufende Wellenzüge + Rauschen ergeben eine Normale; Licht auf Wellenrücken, Schatten in den
    // Tälern, pixelscharfe Sonnenfunken. Die Spiegelung der CPU (water_pass) legt sich danach mit Fresnel darüber.
    "  if (wet > 0.5) {\n"
    "    float t = u_water.w;\n"
    "    vec2 g = vec2(0.0);\n"
    "    float wh = 0.0;\n"
    "    const vec3 WD[4] = vec3[4](vec3(0.83, 0.55, 0.55), vec3(-0.42, 0.91, 0.8), vec3(0.97, -0.24, 1.25), vec3(-0.71, -0.7, 1.9));\n"
    "    for (int k = 0; k < 4; k++) {\n"
    "      float fq = WD[k].z, ph = dot(w, WD[k].xy) * fq + t * (1.0 + 0.7 * fq);\n"
    "      float a = 0.42 / (1.0 + float(k));\n"
    "      g += WD[k].xy * fq * cos(ph) * a;\n"   // Ableitung der Höhe a·sin(ph)
    "      wh += a * sin(ph);\n"
    "    }\n"
    "#if !LITE\n"
    "    g += (vec2(texture(u_det, w * 0.09 + vec2(t * 0.013, t * 0.007)).r, texture(u_det, w * 0.07 - vec2(t * 0.011, -t * 0.009) + 0.5).r) - 0.5) * 0.25;\n"
    "#endif\n"
    "    float fd = 1.0 - clamp((f - 10.0) / 160.0, 0.0, 0.8);\n"   // fern glätten sich die Wellen (Pixel decken viele)
    "    vec3 n = normalize(vec3(-g * fd, 1.0));\n"
    "    vec3 vdir = normalize(vec3(v_rel.xy, v_rel.z - u_water.z));\n"
    "    vec3 sun = u_shk.yzw;\n"
    "    if (dot(sun, sun) < 0.01) sun = normalize(vec3(-0.5, -0.6, 0.62));\n"
    "    vec3 ls = normalize(sun * vec3(1.0, 1.0, 0.6));\n"
    "    c *= clamp(1.0 + 1.5 * (dot(n, ls) - ls.z), 0.6, 1.45);\n"   // Licht gegenüber der flachen Fläche: Rücken hell, Täler dunkel
    "    if (wh > 0.36 && fd > 0.55) c = mix(c, vec3(0.85, 0.95, 1.0), 0.18);\n"   // helle Kämme nah (Pixel-Look: hart)
    "    float sp = max(dot(reflect(vdir, n), sun), 0.0);\n"
    "    float glint = step(0.985, sp) * 0.55 + step(0.995, sp) * 0.45;\n"   // zwei Stufen: Pixel-Funken statt Glanzfleck
    "    c += vec3(1.0, 0.95, 0.85) * glint * (1.0 - clamp((f - u_fog.x) * u_fog.y, 0.0, 1.0));\n"
    "  }\n"
    "  if (u_shk.x > 0.0) {\n"   // Schlagschatten: nur das direkte Licht fehlt (eingebacken: 0.5 + 0.72·N·L, make_maps.py)
    "    float lit = texture(u_shad, w / u_mapsz).r;\n"
    "    float ndl = max(dot(normalize(vec3(-v_g, 1.0)), u_shk.yzw), 0.0);\n"
    "    float sf = mix(1.0, (0.5 + 0.72 * ndl * lit) / (0.5 + 0.72 * ndl), u_shk.x);\n"
    "    c *= sf * mix(vec3(0.92, 0.95, 1.1), vec3(1.0), sf);\n"   // Schatten etwas kühler (Himmelslicht)
    "  }\n"
    "  float fog = clamp((f - u_fog.x) * u_fog.y, 0.0, 1.0);\n"
    "  fog = floor(fog * 256.0) / 256.0;\n"
    "  vec3 fc = u_fog.z > 0.5 ? texelFetch(u_fogtex, ivec2(int(gl_FragCoord.x), 0), 0).bgr : u_fogcol;\n"
    "  if (u_dyn.x > 0.5) {\n"
    "    float k = (1.0 - fog) * u_dyn.y;\n"
    "    vec3 add = u_la * (1.0 - fog) + fc * fog;\n"
    "    if (u_dyn.z > 0.5) {\n"
    "      float sh = clamp((150.0 / 256.0 - fog) * 12.0, 0.0, 1.0);\n"   // wie die CPU: unter dichtem Nebel kein Schatten
    "      vec2 st = w * u_cloudk.x + u_cloudk.yz;\n"
    "      int a = int(texelFetch(u_cloud, ivec2(mod(floor(st), 128.0)), 0).r * 255.0 + 0.5) >> 4;\n"
    "      k *= mix(1.0, u_sk[a], sh);\n"
    "      add += u_sadd[a] * sh;\n"
    "    }\n"
    "    c = c * k + add;\n"
    "  } else {\n"
    "    c = mix(c, fc, fog);\n"
    "  }\n"
    "  if (u_nlit > 0) {\n"                       // Punktlichter (wie light_at, nach dem Nebel, im Nebel schwächer)
    "    vec3 K = vec3(0.0);\n"
    "    for (int i = 0; i < u_nlit; i++) {\n"
    "      vec3 d = vec3(v_rel.xy - u_lit[i].xy, v_rel.z - u_lit[i].z);\n"
    "      float q = dot(d, d) * u_lit[i].w;\n"
    "      if (q < 1.0) K += u_litc[i] * (1.0 - q) * (1.0 - q);\n"
    "    }\n"
    "    K *= 1.0 - fog;\n"
    "    c = min(c + K * (c + 0.25) * (1.1294 - c), vec3(1.0));\n"
    "  }\n"
    // Fußabdruck eines Pixels in Welteinheiten (quer klein, längs groß)
    "  vec3 dx = dFdx(vec3(w, v_rel.z)), dy = dFdy(vec3(w, v_rel.z));\n"
    "  float fa = length(dx), fb = length(dy);\n"
    "  float fmin = min(fa, fb), fmax = max(fa, fb), fgeo = sqrt(fmin * fmax);\n"   // fgeo: Kachelstufe (streifend früher grob)
    "  float gx = v_g.x, gy = v_g.y;\n"
    "  float qx = gx * gx, qy = gy * gy;\n"
    "  qx *= qx; qy *= qy;\n"
    "  float qs = max(qx, qy), ws = qs / (1.0 + qs);\n"   // Anteil der Seitenprojektion (Körnung)
    "  vec2 sidep = qx > qy ? vec2(w.y, v_rel.z) : vec2(w.x, v_rel.z);\n"
    "  float kmul = 1.0;\n"
    "  bool decal = false, tiled = false;\n"
    "  if (u_ndec > 0) {\n"                       // Decals: scharfe Pixelbilder von oben (nächster Bildpunkt), nur Nebel darüber
    "    ivec2 t = ivec2(mod(floor(w), u_mapsz));\n"
    "    int k = int(texelFetch(u_dec, t, 0).r * 255.0 + 0.5);\n"
    "    if (k > 0) {\n"
    "      vec4 p = texelFetch(u_decp, ivec2(k - 1, 0), 0), r = texelFetch(u_decp, ivec2(k - 1, 1), 0);\n"
    "      vec2 d = w - p.xy;\n"
    "      d -= u_mapsz * floor(d / u_mapsz + 0.5);\n"
    "      vec2 uv = vec2(d.x * p.z + d.y * p.w, -d.x * p.w + d.y * p.z) + 0.5;\n"
    "      if (all(greaterThanEqual(uv, vec2(0.0))) && all(lessThan(uv, vec2(1.0)))) {\n"
    "        vec4 dc = texelFetch(u_atlas, ivec2(r.xy + floor(uv * r.zw)), 0);\n"
    "        if (dc.a >= 0.5) { c = mix(dc.bgr, fc, fog); decal = true; }\n"
    "      }\n"
    "    }\n"
    "  }\n"
    "  if (!decal && u_srf.w > 0.5) {\n"          // Material-Kacheln: Boden (u = x, v = y) und Wand (u entlang, v = Höhe)
    "#if LITE\n"
    "    vec2 j = vec2(0.0);\n"                       // Sparstufe: Materialgrenze ohne Zittern
    "#else\n"
    "    vec2 j = (texture(u_jit, w / 16.0).rg * 255.0 - 128.0) / 128.0;\n"
    "#endif\n"
    "    ivec2 t = ivec2(mod(floor(w + j), u_mapsz));\n"
    "    int id = int(texelFetch(u_smat, t, 0).r * 255.0 + 0.5) & 15;\n"
    "    float tl = u_tlay[id], sl = u_slay[id];\n"
    "    float slope = sqrt(gx * gx + gy * gy);\n"
    "    float wsd = smoothstep(1.0, 2.4, slope);\n"   // SS0..SS1
    "    float wt = 1.0 - wsd;\n"
    "    float str = u_srf.x * (1.0 - fog);\n"
    "    vec3 mt = vec3(1.0), ms = vec3(1.0);\n"
    "#if LITE\n"
    "    if (wsd >= 0.5) wt = 0.0; else wsd = 0.0;\n"   // Sparstufe: nur die vorherrschende Kachel (ein Zugriff)
    "#endif\n"
    "    if (wt > 0.0 && tl >= 0.0) {\n"
    "      vec2 uv = vec2(w.x + 0.5 * warpv(w.y), w.y + 0.5 * warpv(w.x + 83.0)) * u_tdsh.x;\n"
    "      float lg = log2(max(fgeo * u_tdsh.x, 1.0));\n"
    "      if (lg >= u_srf.z) wt = 0.0; else if (lg > u_srf.y) wt *= u_srf.z - lg;\n"
    "      if (wt > 0.0) mt = texture(u_tiles, vec3(uv / 64.0, tl)).bgr * (255.0 / 128.0);\n"
    "    } else wt = 0.0;\n"
    "    if (wsd > 0.0 && sl >= 0.0) {\n"
    "      float u = (qx > qy ? w.y : w.x) + warpu(v_rel.z);\n"
    "      vec2 uv = vec2(u, -(v_rel.z + warpv(w.x + w.y))) * u_tdsh.y;\n"
    "      float lg = log2(max(fgeo * u_tdsh.y, 1.0));\n"
    "      if (lg >= u_srf.z + 0.5) wsd = 0.0; else if (lg > u_srf.z - 0.5) wsd *= u_srf.z + 0.5 - lg;\n"
    "      if (wsd > 0.0) ms = vec3(lum(texture(u_tiles, vec3(uv / 64.0, sl)).bgr * (255.0 / 128.0)));\n"
    "    } else wsd = 0.0;\n"
    "    float tot = wt + wsd;\n"
    "    if (tot > 0.0) {\n"
    "      vec3 m = (mt * wt + ms * wsd) / tot;\n"
    "      str *= min(tot, 1.0);\n"
    "      c *= vec3(1.0) + (m - vec3(1.0)) * str;\n"
    "      tiled = str > 0.02;\n"
    "    }\n"
    "  }\n"
    "  if ((LITE == 0) && !decal && !tiled && u_grain > 0.0) {\n"   // Körnung, wo keine Kachel liegt (wie span(), wenn span_surf ablehnt); Sparstufe: ohne
    "    float amp = u_grain * (1.0 - fog);\n"
    "    float foot = max(fmin, fmax / 3.0);\n"
    "    float lam = log2(max(foot, 1e-6) * 8.0);\n"
    "    if (lam < 2.0 && amp >= 6.0) {\n"
    "      if (lam > 1.0) amp *= 2.0 - lam;\n"
    "      lam = max(lam, -4.0);\n"
    "      float L0 = floor(lam), fr = lam - L0, L1 = min(L0 + 1.0, 3.0);\n"
    "      float D = dsamp2(w, L0, L1, fr);\n"
    "      if (ws > 0.03) D = mix(D, dsamp2(sidep, L0, L1, fr), ws);\n"
    "      kmul = 1.0 + D * amp / 65536.0;\n"
    "    }\n"
    "  }\n"
    "  c = clamp(c * kmul, 0.0, 1.0);\n"
    "  o_col = vec4(c.bgr, 0.0);\n"
    "  float z = min(floor(f * 32.0), 65535.0);\n"
    "  o_dep = vec4(mod(z, 256.0) / 255.0, floor(z / 256.0) / 255.0, wet, 1.0);\n"
    "}\n";

// ---------------------------------------------------------------------------------------------------------------------
static void vg_tex_params(GLenum target, GLint minf, GLint magf, GLint wrap) {
    dg_gl.glTexParameteri(target, GL_TEXTURE_MIN_FILTER, minf);
    dg_gl.glTexParameteri(target, GL_TEXTURE_MAG_FILTER, magf);
    dg_gl.glTexParameteri(target, GL_TEXTURE_WRAP_S, wrap);
    dg_gl.glTexParameteri(target, GL_TEXTURE_WRAP_T, wrap);
}

static GLuint vg_tex2d(void) {
    GLuint t;
    dg_gl.glGenTextures(1, &t);
    return t;
}

// Sparstufe für schwache GPUs (Mali-G31 MC1: ein Kern): ab Gerätequalität <= 1 (Geräteprofil [render] quality)
static bool vg_lite(void) { return C.quality <= 1; }

static bool vg_init(void) {
    VG.tried = true;
    dg_gpu_defines(vg_lite() ? "#define LITE 1\n" : "#define LITE 0\n");
    const char *attrs[] = {"a_grid", "a_node", NULL};
    VG.prog = dg_gpu_program("vox-terrain", VG_VS, VG_FS, attrs);
    if (!VG.prog) return false;
    VG_U(u_campos); VG_U(u_cam); VG_U(u_proj); VG_U(u_vp); VG_U(u_mapsz); VG_U(u_morph); VG_U(u_map); VG_U(u_fog);
    VG_U(u_fogcol); VG_U(u_fogtex); VG_U(u_dyn); VG_U(u_la); VG_U(u_cloud); VG_U(u_cloudk); VG_U(u_sk); VG_U(u_sadd);
    VG_U(u_nlit); VG_U(u_lit); VG_U(u_litc); VG_U(u_det); VG_U(u_grain); VG_U(u_srf); VG_U(u_smat); VG_U(u_jit);
    VG_U(u_tiles); VG_U(u_tlay); VG_U(u_slay); VG_U(u_tdsh); VG_U(u_dec); VG_U(u_decp); VG_U(u_atlas); VG_U(u_ndec);
    VG_U(u_wsd); VG_U(u_water); VG_U(u_shad); VG_U(u_shk); VG_U(u_bed); VG_U(u_wlv);
    // Gitter: (VG_N+1)² Punkte, VG_N² Vierecke (Diagonale abwechselnd: kein Sägezahn an Hängen)
    static float grid[(VG_N + 1) * (VG_N + 1) * 2];
    static uint16_t idx[VG_N * VG_N * 6];
    for (int y = 0; y <= VG_N; y++)
        for (int x = 0; x <= VG_N; x++) { grid[2 * (y * (VG_N + 1) + x)] = (float)x; grid[2 * (y * (VG_N + 1) + x) + 1] = (float)y; }
    int n = 0;
    for (int y = 0; y < VG_N; y++)
        for (int x = 0; x < VG_N; x++) {
            uint16_t a = (uint16_t)(y * (VG_N + 1) + x), b = (uint16_t)(a + 1), c = (uint16_t)(a + VG_N + 1), d = (uint16_t)(c + 1);
            if ((x ^ y) & 1) { idx[n++] = a; idx[n++] = b; idx[n++] = d; idx[n++] = a; idx[n++] = d; idx[n++] = c; }
            else { idx[n++] = a; idx[n++] = b; idx[n++] = c; idx[n++] = b; idx[n++] = d; idx[n++] = c; }
        }
    VG.nidx = n;
    dg_gl.glGenVertexArrays(1, &VG.vao);
    dg_gl.glBindVertexArray(VG.vao);
    dg_gl.glGenBuffers(1, &VG.vbo);
    dg_gl.glBindBuffer(GL_ARRAY_BUFFER, VG.vbo);
    dg_gl.glBufferData(GL_ARRAY_BUFFER, sizeof grid, grid, GL_STATIC_DRAW);
    dg_gl.glEnableVertexAttribArray(0);
    dg_gl.glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 8, (const void *)0);
    dg_gl.glGenBuffers(1, &VG.ivbo);
    dg_gl.glBindBuffer(GL_ARRAY_BUFFER, VG.ivbo);
    dg_gl.glBufferData(GL_ARRAY_BUFFER, sizeof VG.inst, NULL, GL_STREAM_DRAW);
    dg_gl.glEnableVertexAttribArray(1);
    dg_gl.glVertexAttribPointer(1, 4, GL_FLOAT, GL_FALSE, 16, (const void *)0);
    dg_gl.glVertexAttribDivisor(1, 1);
    dg_gl.glGenBuffers(1, &VG.ibo);
    dg_gl.glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, VG.ibo);
    dg_gl.glBufferData(GL_ELEMENT_ARRAY_BUFFER, sizeof idx, idx, GL_STATIC_DRAW);
    dg_gl.glBindVertexArray(0);

    VG.t_map = vg_tex2d(); VG.t_fog = vg_tex2d(); VG.t_cloud = vg_tex2d(); VG.t_det = vg_tex2d(); VG.t_smat = vg_tex2d();
    VG.t_jit = vg_tex2d(); VG.t_tiles = vg_tex2d(); VG.t_dec = vg_tex2d(); VG.t_decp = vg_tex2d(); VG.t_atlas = vg_tex2d();
    VG.t_wsd = vg_tex2d(); VG.t_bed = vg_tex2d(); VG.t_wlv = vg_tex2d();
    // Nebel je Spalte (RMAX × 1), Wolkenschatten 128²
    dg_gl.glBindTexture(GL_TEXTURE_2D, VG.t_fog);
    dg_gl.glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, RMAX, 1, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
    vg_tex_params(GL_TEXTURE_2D, GL_NEAREST, GL_NEAREST, GL_CLAMP_TO_EDGE);
    dg_gl.glBindTexture(GL_TEXTURE_2D, VG.t_cloud);
    dg_gl.glTexImage2D(GL_TEXTURE_2D, 0, GL_R8, 128, 128, 0, GL_RED, GL_UNSIGNED_BYTE, NULL);
    vg_tex_params(GL_TEXTURE_2D, GL_NEAREST, GL_NEAREST, GL_REPEAT);
    // Körnung: die Detailtextur der CPU (int8 + 128), Stufen 0..3 (nächster Texel wie dsample)
    if (!dt_ready) make_detail();
    dg_gl.glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
    dg_gl.glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);
    dg_gl.glBindTexture(GL_TEXTURE_2D, VG.t_det);
    {
        static uint8_t b[1 << (2 * DT_BITS)];
        for (int l = 0; l < DT_LEVELS; l++) {
            const int s = (1 << DT_BITS) >> l;
            for (int i = 0; i < s * s; i++) b[i] = (uint8_t)(DT[l][i] + 128);
            dg_gl.glTexImage2D(GL_TEXTURE_2D, l, GL_R8, s, s, 0, GL_RED, GL_UNSIGNED_BYTE, b);
        }
    }
    dg_gl.glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAX_LEVEL, DT_LEVELS - 1);
    vg_tex_params(GL_TEXTURE_2D, GL_NEAREST_MIPMAP_NEAREST, GL_NEAREST, GL_REPEAT);
    // Grenz-Zittern der Materialien (SJX/SJY, 1/128 Texel, Periode 16 Texel)
    if (!sj_ready) sj_init();
    {
        static uint8_t b[128 * 128 * 2];
        for (int i = 0; i < 128 * 128; i++) { b[2 * i] = (uint8_t)(SJX[i] + 128); b[2 * i + 1] = (uint8_t)(SJY[i] + 128); }
        dg_gl.glBindTexture(GL_TEXTURE_2D, VG.t_jit);
        dg_gl.glTexImage2D(GL_TEXTURE_2D, 0, GL_RG8, 128, 128, 0, GL_RG, GL_UNSIGNED_BYTE, b);
        vg_tex_params(GL_TEXTURE_2D, GL_NEAREST, GL_NEAREST, GL_REPEAT);
    }
    dg_gl.glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
    dg_gl.glGenFramebuffers(1, &VG.fbo);
    dg_gl.glGenRenderbuffers(3, VG.rb);
    VG.dep = malloc(sizeof(uint32_t) * RMAX * RMAX);
    if (!VG.dep) return false;
    dg_log("gpu: Voxel-Gelände bereit (Fleck %d×%d)", VG_N, VG_N);
    return true;
}

static bool vg_fbo(int w, int h) {
    if (w <= VG.rbw && h <= VG.rbh) return true;
    w = w > VG.rbw ? w : VG.rbw;
    h = h > VG.rbh ? h : VG.rbh;
    static const GLenum fmt[3] = {GL_RGBA8, GL_RGBA8, GL_DEPTH_COMPONENT24};
    dg_gl.glBindFramebuffer(GL_FRAMEBUFFER, VG.fbo);
    for (int k = 0; k < 3; k++) {
        dg_gl.glBindRenderbuffer(GL_RENDERBUFFER, VG.rb[k]);
        dg_gl.glRenderbufferStorage(GL_RENDERBUFFER, fmt[k], w, h);
        dg_gl.glFramebufferRenderbuffer(GL_FRAMEBUFFER, k < 2 ? GL_COLOR_ATTACHMENT0 + (GLenum)k : GL_DEPTH_ATTACHMENT, GL_RENDERBUFFER, VG.rb[k]);
    }
    static const GLenum bufs[2] = {GL_COLOR_ATTACHMENT0, GL_COLOR_ATTACHMENT1};
    dg_gl.glDrawBuffers(2, bufs);
    GLenum st = dg_gl.glCheckFramebufferStatus(GL_FRAMEBUFFER);
    if (st != GL_FRAMEBUFFER_COMPLETE) { dg_log("gpu: Framebuffer unvollständig (0x%x)", st); return false; }
    VG.rbw = w; VG.rbh = h;
    return true;
}

// --- Hochladen, was sich geändert hat (vg_dirty) ----------------------------------------------------------------------
static void vg_upload(void) {
    dg_gl.glActiveTexture(GL_TEXTURE0);
    if (vg_dirty & (VG_MAP | VG_WATER)) {
        vs_dirty = true;
        // Karte: gepackt Höhe << 24 | RGB = Bytes B, G, R, Höhe; eigene Mips der CPU (Farbe und Höhe gemittelt)
        dg_gl.glBindTexture(GL_TEXTURE_2D, VG.t_map);
        if (VG.map_w != M.w || VG.map_h != M.h) {
            for (int l = 0; l < M.levels; l++)
                dg_gl.glTexImage2D(GL_TEXTURE_2D, l, GL_RGBA8, M.w >> l, M.h >> l, 0, GL_RGBA, GL_UNSIGNED_BYTE, M.fl[l]);
            dg_gl.glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAX_LEVEL, M.levels - 1);
            vg_tex_params(GL_TEXTURE_2D, GL_LINEAR_MIPMAP_LINEAR, GL_LINEAR, GL_REPEAT);
            if (dg_gpu_max_aniso() > 1) dg_gl.glTexParameterf(GL_TEXTURE_2D, GL_TEXTURE_MAX_ANISOTROPY_EXT, dg_gpu_max_aniso() < 8 ? dg_gpu_max_aniso() : 8);
            VG.map_w = M.w; VG.map_h = M.h;
        } else {
            for (int l = 0; l < M.levels; l++)
                dg_gl.glTexSubImage2D(GL_TEXTURE_2D, l, 0, 0, M.w >> l, M.h >> l, GL_RGBA, GL_UNSIGNED_BYTE, M.fl[l]);
        }
        // Wassertiefe (Wasser − Bett, int8): bilinear wie die Wasserlinie der CPU
        VG.has_wsd = M.wsd[0] != NULL;
        if (VG.has_wsd) {
            uint8_t *b = malloc((size_t)M.w * M.h);
            if (b) {
                for (int i = 0; i < M.w * M.h; i++) b[i] = (uint8_t)(M.wsd[0][i] + 128);
                dg_gl.glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
                dg_gl.glBindTexture(GL_TEXTURE_2D, VG.t_wsd);
                dg_gl.glTexImage2D(GL_TEXTURE_2D, 0, GL_R8, M.w, M.h, 0, GL_RED, GL_UNSIGNED_BYTE, b);
                vg_tex_params(GL_TEXTURE_2D, GL_LINEAR, GL_LINEAR, GL_REPEAT);
                // Wasserspiegel je Texel, trockene Texel bekommen den höchsten nassen Nachbarn (bilinear am Ufer ohne Absturz auf 0)
                for (int y = 0; y < M.h; y++)
                    for (int x = 0; x < M.w; x++) {
                        int lv = M.bed && M.wlv && M.wlv[y * M.w + x] > (int)(M.bed[y * M.w + x] >> 24) ? M.wlv[y * M.w + x] : 0;
                        for (int q = 0; q < 9 && !lv; q++) {
                            const int k = ((y + q / 3 - 1) & (M.h - 1)) * M.w + ((x + q % 3 - 1) & (M.w - 1));
                            if (M.bed && M.wlv && M.wlv[k] > (int)(M.bed[k] >> 24) && M.wlv[k] > lv) lv = M.wlv[k];
                        }
                        b[y * M.w + x] = (uint8_t)lv;
                    }
                dg_gl.glBindTexture(GL_TEXTURE_2D, VG.t_wlv);
                dg_gl.glTexImage2D(GL_TEXTURE_2D, 0, GL_R8, M.w, M.h, 0, GL_RED, GL_UNSIGNED_BYTE, b);
                vg_tex_params(GL_TEXTURE_2D, GL_LINEAR, GL_LINEAR, GL_REPEAT);
                dg_gl.glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
                free(b);
                // Bettfarbe ohne Wassertönung (gepackt wie die Karte), mit Mips
                dg_gl.glBindTexture(GL_TEXTURE_2D, VG.t_bed);
                dg_gl.glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, M.w, M.h, 0, GL_RGBA, GL_UNSIGNED_BYTE, M.bed ? M.bed : M.fl[0]);
                dg_gl.glGenerateMipmap(GL_TEXTURE_2D);
                vg_tex_params(GL_TEXTURE_2D, GL_LINEAR_MIPMAP_LINEAR, GL_LINEAR, GL_REPEAT);
                if (dg_gpu_max_aniso() > 1) dg_gl.glTexParameterf(GL_TEXTURE_2D, GL_TEXTURE_MAX_ANISOTROPY_EXT, dg_gpu_max_aniso() < 8 ? dg_gpu_max_aniso() : 8);
            } else VG.has_wsd = false;
        }
    }
    if ((vg_dirty & (VG_MAT | VG_MAP)) && M.smat) {
        dg_gl.glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
        dg_gl.glBindTexture(GL_TEXTURE_2D, VG.t_smat);
        dg_gl.glTexImage2D(GL_TEXTURE_2D, 0, GL_R8, M.w, M.h, 0, GL_RED, GL_UNSIGNED_BYTE, M.smat);
        vg_tex_params(GL_TEXTURE_2D, GL_NEAREST, GL_NEAREST, GL_REPEAT);
        dg_gl.glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
        VG.has_smat = true;
        vg_dirty &= ~VG_MAT;
    }
    if (!M.smat) VG.has_smat = false;
    if (vg_dirty & VG_TILES) {
        // Kacheln: Modulation (128 = 1), Stufe (0, 0) der Rip-Map; Schichten 0..15 Boden, 16..31 Wand. Fehlt eine, gilt die
        // Ersatzkette wie bei der CPU (STL/WTL zeigen schon auf die benutzte Kachel)
        static uint32_t layer[WT_N * WT_N];
        dg_gl.glBindTexture(GL_TEXTURE_2D_ARRAY, VG.t_tiles);
        dg_gl.glTexImage3D(GL_TEXTURE_2D_ARRAY, 0, GL_RGBA8, WT_N, WT_N, 2 * VOX_MAT_MAX, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
        for (int side = 0; side < 2; side++)
            for (int id = 0; id < VOX_MAT_MAX; id++) {
                const uint32_t *T = id ? (side ? WTL[id][0][0] : STL[id][0][0]) : NULL;
                (side ? VG.slay : VG.tlay)[id] = T ? (float)(side * VOX_MAT_MAX + id) : -1.0f;
                if (!T) continue;
                for (int i = 0; i < WT_N * WT_N; i++) layer[i] = T[i] | 0xFF000000u;
                dg_gl.glTexSubImage3D(GL_TEXTURE_2D_ARRAY, 0, 0, 0, side * VOX_MAT_MAX + id, WT_N, WT_N, 1, GL_RGBA, GL_UNSIGNED_BYTE, layer);
            }
        dg_gl.glGenerateMipmap(GL_TEXTURE_2D_ARRAY);
        vg_tex_params(GL_TEXTURE_2D_ARRAY, GL_LINEAR_MIPMAP_LINEAR, GL_NEAREST, GL_REPEAT);
        if (dg_gpu_max_aniso() > 1) dg_gl.glTexParameterf(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_MAX_ANISOTROPY_EXT, dg_gpu_max_aniso() < 8 ? dg_gpu_max_aniso() : 8);
    }
    if (vg_dirty & (VG_DEC | VG_MAP)) {
        VG.has_dec = n_dec > 0 && M.dec;
        if (VG.has_dec) {
            dg_gl.glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
            dg_gl.glBindTexture(GL_TEXTURE_2D, VG.t_dec);
            dg_gl.glTexImage2D(GL_TEXTURE_2D, 0, GL_R8, M.w, M.h, 0, GL_RED, GL_UNSIGNED_BYTE, M.dec);
            vg_tex_params(GL_TEXTURE_2D, GL_NEAREST, GL_NEAREST, GL_REPEAT);
            dg_gl.glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
            // Bilder in einen Atlas (Regale), Lage je Decal; Parameter als Gleitkomma-Textur (VOX_MAX_DECAL × 2)
            static float par[VOX_MAX_DECAL * 2 * 4];
            int aw = 256, ah = 0, x = 0, y = 0, row = 0;
            for (int k = 0; k < n_dec; k++) if (DEC[k].img->w > aw) aw = DEC[k].img->w;
            for (int k = 0; k < n_dec; k++) {
                const dg_image *im = DEC[k].img;
                if (x + im->w > aw) { x = 0; y += row; row = 0; }
                float *p = par + 4 * k, *r = par + 4 * (VOX_MAX_DECAL + k);
                p[0] = DEC[k].x; p[1] = DEC[k].y; p[2] = DEC[k].ca / DEC[k].size; p[3] = DEC[k].sa / DEC[k].size;
                r[0] = (float)x; r[1] = (float)y; r[2] = (float)im->w; r[3] = (float)im->h;
                x += im->w;
                if (im->h > row) row = im->h;
            }
            ah = y + row;
            dg_gl.glBindTexture(GL_TEXTURE_2D, VG.t_atlas);
            dg_gl.glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, aw, ah, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
            for (int k = 0; k < n_dec; k++) {
                const dg_image *im = DEC[k].img;
                const float *r = par + 4 * (VOX_MAX_DECAL + k);
                dg_gl.glTexSubImage2D(GL_TEXTURE_2D, 0, (int)r[0], (int)r[1], im->w, im->h, GL_RGBA, GL_UNSIGNED_BYTE, im->px);
            }
            vg_tex_params(GL_TEXTURE_2D, GL_NEAREST, GL_NEAREST, GL_CLAMP_TO_EDGE);
            dg_gl.glBindTexture(GL_TEXTURE_2D, VG.t_decp);
            dg_gl.glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA32F, VOX_MAX_DECAL, 2, 0, GL_RGBA, GL_FLOAT, par);
            vg_tex_params(GL_TEXTURE_2D, GL_NEAREST, GL_NEAREST, GL_CLAMP_TO_EDGE);
        }
    }
    vg_dirty &= VG_MAT;   // Materialkarte bleibt markiert, bis es sie gibt (wt_ensure legt sie beim ersten Bild mit Kacheln an)
}

// --- Auswahl der Flecken (CDLOD) ---------------------------------------------------------------------------------------
static struct { float thb, zt, cz, dist, ca, sa; } VS_;
static void vg_emit(float x0, float y0, int L) {
    if (VG.np >= VG_MAXP) return;
    float *p = VG.inst + 4 * VG.np++;
    p[0] = x0; p[1] = y0; p[2] = (float)(1 << L); p[3] = (float)L;
}
// Abstand² der Kamera (0, 0, cz relativ) zum Quader [x0, x0+s] × [y0, y0+s] × [0, zt] (relativ zur Kamera in x, y)
static float vg_d2(float x0, float y0, float s) {
    float dx = x0 > 0 ? x0 : x0 + s < 0 ? -(x0 + s) : 0;
    float dy = y0 > 0 ? y0 : y0 + s < 0 ? -(y0 + s) : 0;
    float dz = VS_.cz > VS_.zt ? VS_.cz - VS_.zt : VS_.cz < 0 ? -VS_.cz : 0;
    return dx * dx + dy * dy + dz * dz;
}
// außerhalb des waagrechten Sichtkeils (oder ganz hinter der Kamera)?
static bool vg_culled(float x0, float y0, float s) {
    const float cx[4] = {x0, x0 + s, x0, x0 + s}, cy[4] = {y0, y0, y0 + s, y0 + s};
    int right = 0, left = 0, back = 0;
    const float m = 1.5f;
    for (int k = 0; k < 4; k++) {
        const float f = cx[k] * VS_.ca + cy[k] * VS_.sa, r = -cx[k] * VS_.sa + cy[k] * VS_.ca;
        right += r - VS_.thb * f > m;
        left += -r - VS_.thb * f > m;
        back += f < -m;
    }
    return right == 4 || left == 4 || back == 4;
}
// Knoten der Stufe L (Größe 2·VG_N·2^L, Ursprung absolut ax, ay; relativ rx, ry): true = erledigt (gezeichnet oder unsichtbar)
static bool vg_select(float ax, float ay, float rx, float ry, int L) {
    const float s = (float)(2 * VG_N << L);
    const float d2 = vg_d2(rx, ry, s);
    if (d2 > VG.range[L] * VG.range[L]) return false;
    if (d2 > VS_.dist * VS_.dist || vg_culled(rx, ry, s)) return true;
    const float h = s * 0.5f;
    if (L == 0 || d2 > VG.range[L - 1] * VG.range[L - 1]) {
        for (int q = 0; q < 4; q++) vg_emit(ax + (q & 1) * h, ay + (q >> 1) * h, L);
        return true;
    }
    for (int q = 0; q < 4; q++) {
        const float ox = (q & 1) * h, oy = (q >> 1) * h;
        if (!vg_select(ax + ox, ay + oy, rx + ox, ry + oy, L - 1)) {
            if (vg_d2(rx + ox, ry + oy, h) <= VS_.dist * VS_.dist && !vg_culled(rx + ox, ry + oy, h)) vg_emit(ax + ox, ay + oy, L);
        }
    }
    return true;
}

static void vg_choose(void) {
    // Nahbereich der feinsten Stufe (Zellweite 1 Texel) nach Qualität; jede Stufe verdoppelt
    const float r0 = C.quality >= 2 ? 128.0f : C.quality == 1 ? 104.0f : 84.0f;
    VG.lmax = 0;
    for (int L = 0; L <= VG_LMAX; L++) {
        VG.range[L] = r0 * (float)(1 << L);
        VG.lmax = L;
        if (VG.range[L] >= C.dist * 1.05f) break;
    }
    VS_.thb = C.cx / C.focal + 0.02f;
    VS_.zt = (M.fmax + 1.0f) * M.hscale;
    VS_.cz = C.z;
    VS_.dist = C.dist + 4.0f;
    VS_.ca = C.ca; VS_.sa = C.sa;
    VG.np = 0;
    const float rs = (float)(2 * VG_N << VG.lmax), R = VG.range[VG.lmax];
    const float x0 = floorf((C.x - R) / rs) * rs, y0 = floorf((C.y - R) / rs) * rs;
    for (float ay = y0; ay < C.y + R; ay += rs)
        for (float ax = x0; ax < C.x + R; ax += rs) vg_select(ax, ay, ax - C.x, ay - C.y, VG.lmax);
}

// --- Sonnenschatten des Geländes ---------------------------------------------------------------------------------------
// Die Farbkarten haben das Licht einer festen Sonne eingebacken (make_maps.py: Hillshading), aber keine Schlagschatten. Die
// GPU rechnet je Kartentexel einen Strahl zur aktuellen Sonne durchs Höhenfeld (Schritte wachsen mit der Entfernung,
// Halbschatten wird mit dem Abstand zum Verdecker breiter) -> Licht 0..1 als Textur. Neu nur, wenn sich die Sonne merklich
// bewegt hat oder die Karte geändert wurde, und dann in vier Streifen über vier Bilder verteilt.
static const char *VG_SH_FS =
    "uniform sampler2D u_map;\n"
    "uniform vec4 u_sun;\n"       // Richtung zur Sonne (x, y waagrecht normiert), Anstieg je Texel, Höhenmaßstab
    "uniform vec2 u_mapsz;\n"
    "layout(location = 0) out vec4 o;\n"
    "float hgt(vec2 p) { return textureLod(u_map, p / u_mapsz, 0.0).a * 255.0 * u_sun.w; }\n"
    "void main() {\n"
    "  vec2 p = gl_FragCoord.xy;\n"   // Texelmitte
    "  float h0 = hgt(p) + 0.15;\n"
    "  float lit = 1.0, t = 0.75;\n"
    "  for (int k = 0; k < (LITE != 0 ? 22 : 40); k++) {\n"
    "    float d = hgt(p + u_sun.xy * t) - (h0 + u_sun.z * t);\n"
    "    lit = min(lit, clamp(1.0 - d / (0.35 + 0.09 * t), 0.0, 1.0));\n"   // Halbschatten: breiter mit dem Abstand
    "    if (lit <= 0.0) break;\n"
    "    t += LITE != 0 ? 0.9 + t * 0.15 : 0.6 + t * 0.085;\n"
    "    if (t > 220.0) break;\n"
    "  }\n"
    "  o = vec4(lit, 0.0, 0.0, 1.0);\n"
    "}\n";
static const char *VG_SH_VS =
    "void main() {\n"
    "  vec2 p = vec2(float((gl_VertexID << 1) & 2), float(gl_VertexID & 2));\n"
    "  gl_Position = vec4(p * 2.0 - 1.0, 0.0, 1.0);\n"
    "}\n";

static struct {
    bool tried, ok;
    GLuint prog, vao, fbo, tex;
    GLint u_map, u_sun, u_mapsz;
    int w, h, strip, ns;      // strip: nächster Streifen 0..ns-1, ns = fertig (ns: 4, Sparstufe 8)
    float sx, sy, sz;         // Sonne der fertigen bzw. gerade gerechneten Karte
    bool valid;               // es gibt eine fertige Karte (sonst: kein Schatten)
} VS;

static bool vs_init(void) {
    VS.tried = true;
    dg_gpu_defines(vg_lite() ? "#define LITE 1\n" : "#define LITE 0\n");
    VS.prog = dg_gpu_program("vox-sunshadow", VG_SH_VS, VG_SH_FS, NULL);
    if (!VS.prog) return false;
    VS.u_map = dg_gl.glGetUniformLocation(VS.prog, "u_map");
    VS.u_sun = dg_gl.glGetUniformLocation(VS.prog, "u_sun");
    VS.u_mapsz = dg_gl.glGetUniformLocation(VS.prog, "u_mapsz");
    dg_gl.glGenVertexArrays(1, &VS.vao);
    dg_gl.glGenFramebuffers(1, &VS.fbo);
    VS.tex = vg_tex2d();
    VS.ns = vg_lite() ? 8 : 4;
    VS.strip = VS.ns;
    return true;
}

// Pro Bild vor dem Gelände: ggf. einen Streifen der Schattenkarte rechnen. Liefert, ob eine Karte zum Abtasten bereit ist.
static bool vs_update(void) {
    if (C.quality < 1) return false;                 // Gerät auf Sparstufe: ohne
    if (!VS.tried && !vs_init()) return false;
    if (!VS.prog) return false;
    float sl = sqrtf(C.sunx * C.sunx + C.suny * C.suny), sn = sqrtf(sl * sl + C.sunz * C.sunz);
    if (sl < 1e-4f || sn < 1e-4f || C.sunz <= 0) return VS.valid && VS.strip == VS.ns;
    if (VS.w != M.w || VS.h != M.h) {
        dg_gl.glBindTexture(GL_TEXTURE_2D, VS.tex);
        dg_gl.glTexImage2D(GL_TEXTURE_2D, 0, GL_R8, M.w, M.h, 0, GL_RED, GL_UNSIGNED_BYTE, NULL);
        vg_tex_params(GL_TEXTURE_2D, GL_LINEAR, GL_LINEAR, GL_REPEAT);
        dg_gl.glBindFramebuffer(GL_FRAMEBUFFER, VS.fbo);
        dg_gl.glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, VS.tex, 0);
        static const GLenum b0[1] = {GL_COLOR_ATTACHMENT0};
        dg_gl.glDrawBuffers(1, b0);
        VS.w = M.w; VS.h = M.h; VS.valid = false; VS.strip = VS.ns;
    }
    const float ux = C.sunx / sl, uy = C.suny / sl, rise = C.sunz / sl;
    // neu anfangen, wenn die Sonne sich gedreht/gehoben hat (≈ 0,4°) oder die Karte neu ist
    const bool moved = fabsf(ux - VS.sx) + fabsf(uy - VS.sy) > 0.007f || fabsf(rise - VS.sz) > 0.007f * (1.0f + rise);
    if (VS.strip == VS.ns && (moved || !VS.valid || vs_dirty)) { VS.strip = 0; VS.sx = ux; VS.sy = uy; VS.sz = rise; vs_dirty = false; }
    if (VS.strip < VS.ns) {
        const int y0 = VS.strip * M.h / VS.ns, y1 = (VS.strip + 1) * M.h / VS.ns;
        dg_gl.glBindFramebuffer(GL_FRAMEBUFFER, VS.fbo);
        dg_gl.glViewport(0, 0, M.w, M.h);
        dg_gl.glEnable(GL_SCISSOR_TEST);
        dg_gl.glScissor(0, y0, M.w, y1 - y0);
        dg_gl.glDisable(GL_DEPTH_TEST);
        dg_gl.glDisable(GL_BLEND);
        dg_gl.glUseProgram(VS.prog);
        dg_gl.glActiveTexture(GL_TEXTURE0);
        dg_gl.glBindTexture(GL_TEXTURE_2D, VG.t_map);
        dg_gl.glUniform1i(VS.u_map, 0);
        // Sonne der neuen Karte (nicht die aktuelle: alle vier Streifen gehören zusammen); Anstieg tief nicht unter ~5°
        dg_gl.glUniform4f(VS.u_sun, VS.sx, VS.sy, VS.sz > 0.09f ? VS.sz : 0.09f, M.hscale);
        dg_gl.glUniform2f(VS.u_mapsz, (float)M.w, (float)M.h);
        dg_gl.glBindVertexArray(VS.vao);
        dg_gl.glDrawArrays(GL_TRIANGLES, 0, 3);
        dg_gl.glBindVertexArray(0);
        dg_gl.glDisable(GL_SCISSOR_TEST);
        if (++VS.strip == VS.ns) VS.valid = true;
    }
    return VS.valid;
}

// --- Wolken auf der GPU ------------------------------------------------------------------------------------------------
// Dieselbe Wolkenkarte wie die CPU (dg_sky.c: Deckkraft, Licht oben/unten, Säulenhöhe; 2,5D mit flacher Basis), aber je Pixel
// durch die Schicht gelaufen, bilinear und mit feiner Rand-Erosion: weiche, runde Formen statt Texelstufen, Flanken mit
// Lichtverlauf. Farbe nach dem Modell des Himmels (build_cpal): Umgebung(Höhe) -> Wolkenlicht(Richtung) mit Licht D, darüber
// Silberrand. Ergebnis: Farbe + Deckung je Himmelspixel; die CPU legt sie nach dem Himmel über die Atmosphäre (vg_clouds_put).
static const char *VG_CL_VS =
    "void main() {\n"
    "  vec2 p = vec2(float((gl_VertexID << 1) & 2), float(gl_VertexID & 2));\n"
    "  gl_Position = vec4(p * 2.0 - 1.0, 1.0, 1.0);\n"
    "}\n";

static const char *VG_CL_FS =
    "uniform sampler2D u_cm;\n"      // r = Deckkraft, g = Licht oben, b = Licht unten, a = Säulenhöhe
    "uniform sampler2D u_amb;\n"     // 256 × 1
    "uniform sampler2D u_ls;\n"      // Spalten × 2 (flach, steil); a = Silberrand
    "uniform sampler2D u_det;\n"
    "uniform vec4 u_c0;\n"           // Kamera in Texeln (x, y), 1/texel, Basis − Kamerahöhe
    "uniform vec4 u_c1;\n"           // Schichtdicke, znear, zfar, Lichtstufen
    "uniform vec4 u_c2;\n"           // focal, cx, Horizont (Zeile im Ziel), roll
    "uniform vec4 u_c3;\n"           // cos, sin, Pixelkante (0/1), Schritte
    "uniform vec3 u_flash;\n"
    "layout(location = 0) out vec4 o_col;\n"
    "layout(location = 1) out vec4 o_dep;\n"
    "vec4 cm(vec2 q, float t) {\n"   // Karte bilinear + feine Erosion an den Rändern (näher = feiner)
    "  vec4 m = texture(u_cm, q / 256.0);\n"
    "#if LITE\n"
    "  float n = textureLod(u_det, q * 0.5, 0.0).r - 0.5;\n"
    "#else\n"
    "  float n = textureLod(u_det, q * 0.5, 0.0).r - 0.5 + 0.5 * (textureLod(u_det, q * 0.13 + 0.37, 0.0).r - 0.5);\n"
    "#endif\n"
    "  float edge = 1.0 - abs(m.r * 2.0 - 1.0);\n"
    "  m.r = clamp(m.r + n * 0.45 * edge, 0.0, 1.0);\n"
    "  m.a = max(m.a + n * 0.05 * edge, 0.0);\n"
    "  return m;\n"
    "}\n"
    "void main() {\n"
    "  o_dep = vec4(0.0);\n"
    "  o_col = vec4(0.0);\n"
    "  float x = gl_FragCoord.x;\n"
    "  float hzc = u_c2.z + u_c2.w * (x - u_c2.y);\n"
    "  float E = hzc - gl_FragCoord.y;\n"   // Zeilen über dem Horizont (Pixelmitte)
    "  if (E <= 0.5) return;\n"
    "  float e = (x - u_c2.y) / u_c2.x, rise = E / u_c2.x;\n"
    "  vec2 h = vec2(u_c3.x - u_c3.y * e, u_c3.y + u_c3.x * e);\n"
    "  float th = u_c1.x, tb = u_c0.w / rise, tt = (u_c0.w + th) / rise;\n"
    "  float fd = 1.0 - smoothstep(u_c1.y, u_c1.z, tb);\n"
    "  if (fd <= 0.004) return;\n"
    "  vec2 q0 = u_c0.xy;\n"
    "  vec4 m = cm(q0 + h * tb * u_c0.z, tb);\n"
    "  float w = 0.0, a = 0.0;\n"
    "  if (m.r * 255.0 >= 20.0) {\n"   // Unterseite
    "    a = m.r * fd;\n"
    "  } else {\n"                      // Flanke: durch die Schicht nach oben, erste Säule, die höher reicht
    "    int N = int(u_c3.w);\n"
    "    float tp = tb;\n"
    "    for (int k = 1; k <= 24; k++) {\n"
    "      if (k > N) break;\n"
    "      float t = mix(tb, tt, float(k) / float(N));\n"
    "      vec4 s = cm(q0 + h * t * u_c0.z, t);\n"
    "      if (s.r * 255.0 >= 20.0 && (t - tb) * rise < s.a * th) {\n"
    // Treffer zwischen tp (frei) und t: Kante per Bisektion genau suchen (sonst Kämme aus den Schrittweiten)
    "        float lo = tp, hi = t;\n"
    "        for (int b = 0; b < (LITE != 0 ? 2 : 5); b++) {\n"
    "          float mi = 0.5 * (lo + hi);\n"
    "          vec4 sm = cm(q0 + h * mi * u_c0.z, mi);\n"
    "          if (sm.r * 255.0 >= 20.0 && (mi - tb) * rise < sm.a * th) { hi = mi; s = sm; } else lo = mi;\n"
    "        }\n"
    "        m = s; w = clamp((hi - tb) * rise / th, 0.0, 1.0);\n"
    "        a = (1.0 - smoothstep(u_c1.y, u_c1.z, hi)) * clamp(s.r * 2.5, 0.0, 1.0);\n"
    "        break;\n"
    "      }\n"
    "      tp = t;\n"
    "    }\n"
    "  }\n"
    "  if (a <= 0.004) return;\n"
    "  if (u_c3.z > 0.5) a = a > 0.35 ? 1.0 : 0.0;\n"   // Pixelkante wie die CPU (Schwelle statt Verlauf)
    "  vec4 ls = texelFetch(u_ls, ivec2(int(x), rise > 0.45 ? 1 : 0), 0);\n"
    "  vec3 amb = texelFetch(u_amb, ivec2(int(w * 255.0), 0), 0).bgr;\n"
    "  float D = mix(m.b, m.g, w) * 255.0 + ls.a * 255.0 * (1.0 - m.r) * (200.0 / 255.0);\n"
    "  { vec2 qs = q0 + h * tb * u_c0.z;\n"   // Struktur: grobe Ballen und feines Korn im Licht (weltverankert)
    "    D *= 0.9 + 0.2 * textureLod(u_det, qs * 0.21 + 0.11, 0.0).r + 0.08 * (textureLod(u_det, qs * 0.9, 0.0).r - 0.5); }\n"
    "  float d1 = min(D, 255.0), ex = max(D - 255.0, 0.0);\n"
    "  if (u_c1.w >= 2.0) { float st = 255.0 / (u_c1.w - 1.0); d1 = floor(d1 / st + 0.5) * st * 0.7 + d1 * 0.3; }\n"
    "  vec3 l = ls.bgr;\n"
    "  vec3 c = amb + (l - amb) * d1 / 256.0 + l * ex / 256.0 + u_flash;\n"
    "  o_col = vec4(clamp(c, 0.0, 1.0).bgr, a);\n"
    "}\n";

static struct {
    bool tried, ok;
    GLuint prog, vao, t_cm, t_amb, t_ls, t_noise;
    GLint u_cm, u_amb, u_ls, u_det, u_c0, u_c1, u_c2, u_c3, u_flash;
    bool drawn;                 // dieses Bild hat die GPU Wolken gezeichnet (vg_clouds_put legt sie auf)
    uint32_t *cld;              // Wolke je Himmelspixel (BGRA, Deckung im oberen Byte)
} VC;

static bool vc_init(void) {
    VC.tried = true;
    dg_gpu_defines(vg_lite() ? "#define LITE 1\n" : "#define LITE 0\n");
    VC.prog = dg_gpu_program("vox-clouds", VG_CL_VS, VG_CL_FS, NULL);
    if (!VC.prog) return false;
#define VC_U(n) VC.n = dg_gl.glGetUniformLocation(VC.prog, #n)
    VC_U(u_cm); VC_U(u_amb); VC_U(u_ls); VC_U(u_det); VC_U(u_c0); VC_U(u_c1); VC_U(u_c2); VC_U(u_c3); VC_U(u_flash);
#undef VC_U
    dg_gl.glGenVertexArrays(1, &VC.vao);
    VC.t_cm = vg_tex2d(); VC.t_amb = vg_tex2d(); VC.t_ls = vg_tex2d(); VC.t_noise = vg_tex2d();
    {   // Rauschen für Rand-Erosion und Struktur: die Detailtextur, aber bilinear (Wolken sind weich, nicht Pixel-Klötzchen)
        static uint8_t b[1 << (2 * DT_BITS)];
        for (int i = 0; i < (1 << (2 * DT_BITS)); i++) b[i] = (uint8_t)(DT[0][i] + 128);
        dg_gl.glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
        dg_gl.glBindTexture(GL_TEXTURE_2D, VC.t_noise);
        dg_gl.glTexImage2D(GL_TEXTURE_2D, 0, GL_R8, 1 << DT_BITS, 1 << DT_BITS, 0, GL_RED, GL_UNSIGNED_BYTE, b);
        vg_tex_params(GL_TEXTURE_2D, GL_LINEAR, GL_LINEAR, GL_REPEAT);
        dg_gl.glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
    }
    dg_gl.glBindTexture(GL_TEXTURE_2D, VC.t_cm);
    dg_gl.glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, 256, 256, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
    vg_tex_params(GL_TEXTURE_2D, GL_LINEAR, GL_LINEAR, GL_REPEAT);
    dg_gl.glBindTexture(GL_TEXTURE_2D, VC.t_amb);
    dg_gl.glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, 256, 1, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
    vg_tex_params(GL_TEXTURE_2D, GL_NEAREST, GL_NEAREST, GL_CLAMP_TO_EDGE);
    dg_gl.glBindTexture(GL_TEXTURE_2D, VC.t_ls);
    dg_gl.glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, RMAX, 2, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
    vg_tex_params(GL_TEXTURE_2D, GL_NEAREST, GL_NEAREST, GL_CLAMP_TO_EDGE);
    VC.cld = malloc(sizeof(uint32_t) * RMAX * RMAX);
    return VC.cld != NULL;
}

// Nach dem Gelände (gleicher Framebuffer, Tiefe des Geländes noch da): Wolken in alle Pixel ohne Gelände
static void vc_draw(int fw) {
    VC.drawn = false;
    sky_gpu_cl g;
    if (!vg_clouds_on || !sky_gpu_cloud_info(&g)) return;
    if (!VC.tried && !vc_init()) { VC.ok = false; return; }
    if (!VC.prog || !VC.cld) return;
    dg_gl.glActiveTexture(GL_TEXTURE0);
    dg_gl.glBindTexture(GL_TEXTURE_2D, VC.t_cm);
    dg_gl.glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
    dg_gl.glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, 256, 256, GL_RGBA, GL_UNSIGNED_BYTE, g.cm);
    dg_gl.glActiveTexture(GL_TEXTURE0 + 1);
    dg_gl.glBindTexture(GL_TEXTURE_2D, VC.t_amb);
    dg_gl.glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, 256, 1, GL_RGBA, GL_UNSIGNED_BYTE, g.amb);
    dg_gl.glActiveTexture(GL_TEXTURE0 + 2);
    dg_gl.glBindTexture(GL_TEXTURE_2D, VC.t_ls);
    {
        static uint32_t ls[RMAX * 2];
        for (int i = 0; i < fw; i++) { ls[i] = g.ls[2 * i]; ls[RMAX + i] = g.ls[2 * i + 1]; }
        dg_gl.glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, RMAX, 2, GL_RGBA, GL_UNSIGNED_BYTE, ls);
    }
    dg_gl.glActiveTexture(GL_TEXTURE0 + 3);
    dg_gl.glBindTexture(GL_TEXTURE_2D, VC.t_noise);
    dg_gl.glUseProgram(VC.prog);
    dg_gl.glUniform1i(VC.u_cm, 0); dg_gl.glUniform1i(VC.u_amb, 1); dg_gl.glUniform1i(VC.u_ls, 2); dg_gl.glUniform1i(VC.u_det, 3);
    dg_gl.glUniform4f(VC.u_c0, g.qx, g.qy, 1.0f / g.texel, g.base - g.camz);
    dg_gl.glUniform4f(VC.u_c1, g.thick, g.znear, g.zfar, (float)g.bands);
    dg_gl.glUniform4f(VC.u_c2, C.focal, C.cx, C.hz - (float)C.y0, C.roll);
    dg_gl.glUniform4f(VC.u_c3, C.ca, C.sa, g.hard ? 1.0f : 0.0f, vg_lite() ? 6.0f : 16.0f);
    dg_gl.glUniform3f(VC.u_flash, (float)(g.flash >> 16 & 255) / 255.0f, (float)(g.flash >> 8 & 255) / 255.0f, (float)(g.flash & 255) / 255.0f);
    dg_gl.glDepthFunc(GL_LEQUAL);
    dg_gl.glDepthMask(GL_FALSE);
    dg_gl.glBindVertexArray(VC.vao);
    dg_gl.glDrawArrays(GL_TRIANGLES, 0, 3);
    dg_gl.glBindVertexArray(0);
    dg_gl.glDepthMask(GL_TRUE);
    dg_gl.glDepthFunc(GL_LESS);
    VC.drawn = true;
}

// Nach dem Himmel der CPU (Atmosphäre, Sonne, Sterne in [ytop, ybot) jeder Spalte): Wolken darüberlegen
static void vg_clouds_put(void) {
    if (!VC.drawn) return;
    VC.drawn = false;
    const int fw = FW;
    for (int i = 0; i < fw; i++) {
        uint32_t *d = FB + (size_t)ytop[i] * fw + i;
        const uint32_t *c = VC.cld + (size_t)ytop[i] * fw + i;
        for (int y = ytop[i]; y < ybot[i]; y++, d += fw, c += fw) {
            const uint32_t a = *c >> 24;
            if (!a) continue;
            *d = a >= 255 ? *c & 0xFFFFFF : fogmix(*d, (int)(a + (a >> 7)), *c);
        }
    }
}

// --- Bild ------------------------------------------------------------------------------------------------------------
static bool vg_supported(void) {
    if (VG.off || !dg_gpu_on() || !M.w) return false;
    if (M.ce[0] || M.sdf || M.prf) return false;   // Decke/Wände/Rundung: noch CPU
#ifdef DG_EDITOR_VIEW
    if (C.clip) return false;
#endif
    if (!VG.tried) {
        VG.ok = vg_init();
        if (!VG.ok) dg_log("gpu: Voxel-Gelände nicht verfügbar, CPU-Pfad");
    }
    return VG.ok;
}

// Rendert das Gelände für Spalten [0, FW) und Zeilen [C.y0, C.y1) des Ziels FB und schreibt Farbe, ZB, ybot (und die
// Wassermarken) wie terrain_impl. shadow: dynamischer Himmel (wie terrain_cols), sonst NULL.
static bool vg_terrain(const vox_view *v, const land_shade *shadow) {
    const double t0 = dg_time_ms();
    const int fw = FW, fh = C.y1 - C.y0;
    if (fh <= 0 || !vg_fbo(fw, fh)) return false;
    vg_upload();
    vg_choose();

    double tp = 0;
    if (VP.on > 0) { dg_gl.glFinish(); tp = dg_time_ms(); }
    const bool shad = vs_update();   // Sonnenschatten (ggf. ein Streifen neu; eigenes Ziel – darum vor dem Gelände)
    if (VP.on > 0) { dg_gl.glFinish(); const double t = dg_time_ms(); dg_gpu_st.sh_ms = t - tp; tp = t; }
    dg_gl.glBindFramebuffer(GL_FRAMEBUFFER, VG.fbo);
    dg_gl.glViewport(0, 0, fw, fh);
    dg_gl.glDisable(GL_BLEND);
    dg_gl.glDisable(GL_CULL_FACE);
    dg_gl.glDisable(GL_SCISSOR_TEST);
    dg_gl.glEnable(GL_DEPTH_TEST);
    dg_gl.glDepthFunc(GL_LESS);
    dg_gl.glDepthMask(GL_TRUE);
    dg_gl.glClearColor(0, 0, 0, 0);
    if (dg_gl.glClearDepthf) dg_gl.glClearDepthf(1.0f);
    dg_gl.glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
    dg_gl.glUseProgram(VG.prog);

    const float nearz = NEAR, farz = C.dist * 1.5f + 64.0f;
    dg_gl.glUniform2f(VG.u.u_campos, C.x, C.y);
    dg_gl.glUniform4f(VG.u.u_cam, C.ca, C.sa, C.z, M.hscale);
    dg_gl.glUniform4f(VG.u.u_proj, C.focal, C.cx, C.hz - (float)C.y0, C.roll);
    dg_gl.glUniform4f(VG.u.u_vp, (float)fw, (float)fh, (farz + nearz) / (farz - nearz), -2.0f * farz * nearz / (farz - nearz));
    dg_gl.glUniform2f(VG.u.u_mapsz, (float)M.w, (float)M.h);
    {
        float mo[2 * (VG_LMAX + 1)];
        for (int L = 0; L <= VG_LMAX; L++) {
            const float end = VG.range[L > VG.lmax ? VG.lmax : L], prev = L ? VG.range[L - 1] : 0.0f;
            const float start = prev + (end - prev) * 0.7f;
            mo[2 * L] = start; mo[2 * L + 1] = 1.0f / (end - start > 1e-3f ? end - start : 1e-3f);
        }
        // oberste Stufe: kein Gleiten (es gibt keine gröbere)
        mo[2 * VG.lmax] = 1e9f;
        dg_gl.glUniform1fv(VG.u.u_morph, 2 * (VG_LMAX + 1), mo);
    }
    dg_gl.glUniform4f(VG.u.u_fog, C.fogstart, C.fogk, C.fogc ? 1.0f : 0.0f, 0);
    dg_gl.glUniform3f(VG.u.u_fogcol, (float)(C.fog >> 16 & 255) / 255.0f, (float)(C.fog >> 8 & 255) / 255.0f, (float)(C.fog & 255) / 255.0f);
    if (C.fogc) {
        dg_gl.glActiveTexture(GL_TEXTURE0 + 1);
        dg_gl.glBindTexture(GL_TEXTURE_2D, VG.t_fog);
        dg_gl.glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, fw, 1, GL_RGBA, GL_UNSIGNED_BYTE, C.fogc);
    }
    // dynamischer Himmel: Tageslicht (lk, la) und Wolkenschatten (16 Stufen)
    const bool dyn = shadow != NULL, shz = dyn && shadow->shadow;
    dg_gl.glUniform4f(VG.u.u_dyn, dyn ? 1.0f : 0.0f, dyn ? (float)shadow->lk / 256.0f : 1.0f, shz ? 1.0f : 0.0f, 0);
    if (dyn) {
        dg_gl.glUniform3f(VG.u.u_la, (float)(shadow->la >> 16 & 255) / 255.0f, (float)(shadow->la >> 8 & 255) / 255.0f, (float)(shadow->la & 255) / 255.0f);
    }
    if (shz) {
        float sk[16], sa[48];
        for (int a = 0; a < 16; a++) {
            sk[a] = (float)shadow->sk[a] / 256.0f;
            sa[3 * a] = (float)(shadow->sadd[a] >> 16 & 255) / 255.0f;
            sa[3 * a + 1] = (float)(shadow->sadd[a] >> 8 & 255) / 255.0f;
            sa[3 * a + 2] = (float)(shadow->sadd[a] & 255) / 255.0f;
        }
        dg_gl.glUniform1fv(VG.u.u_sk, 16, sk);
        dg_gl.glUniform3fv(VG.u.u_sadd, 16, sa);
        // Schattentexel = Welt·k + o (ls.ox enthält schon −C.x·k; C.x + rel = w)
        dg_gl.glUniform4f(VG.u.u_cloudk, (float)shadow->km / 65536.0f, (float)shadow->ox / 65536.0f, (float)shadow->oy / 65536.0f, 0);
        dg_gl.glActiveTexture(GL_TEXTURE0 + 2);
        dg_gl.glBindTexture(GL_TEXTURE_2D, VG.t_cloud);
        dg_gl.glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
        dg_gl.glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, 128, 128, GL_RED, GL_UNSIGNED_BYTE, shadow->alpha);
        dg_gl.glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
    }
    // Punktlichter (light_prep hat sie fürs Bild vorbereitet)
    {
        float lp[4 * VOX_MAX_LIGHT], lc[3 * VOX_MAX_LIGHT];
        for (int k = 0; k < n_lp; k++) {
            lp[4 * k] = LP[k].x - C.x; lp[4 * k + 1] = LP[k].y - C.y; lp[4 * k + 2] = LP[k].z; lp[4 * k + 3] = LP[k].ir2;
            lc[3 * k] = (float)LP[k].cr / (255.0f * 256.0f); lc[3 * k + 1] = (float)LP[k].cg / (255.0f * 256.0f);
            lc[3 * k + 2] = (float)LP[k].cb / (255.0f * 256.0f);
        }
        dg_gl.glUniform1i(VG.u.u_nlit, n_lp);
        if (n_lp) { dg_gl.glUniform4fv(VG.u.u_lit, n_lp, lp); dg_gl.glUniform3fv(VG.u.u_litc, n_lp, lc); }
    }
    // Körnung: wie terrain_impl (grain · 256, im Nebel schwächer)
    const float grain = v->grain > 0 ? (v->grain < 1 ? v->grain : 1) : 0;
    dg_gl.glUniform1f(VG.u.u_grain, grain * 256.0f);
    // Kacheln (Oberflächen; ohne Boden-Kacheln nur die Wand-Kacheln)
    const bool srf = (SR.on || WTR.on) && VG.has_smat;
    dg_gl.glUniform4f(VG.u.u_srf, (float)(SR.on ? SR.k : WTR.k) / 256.0f, SR.on ? SR.lt0 : 2.25f, SR.on ? SR.lt1 : 3.25f, srf ? 1.0f : 0.0f);
    dg_gl.glUniform1fv(VG.u.u_tlay, 16, VG.tlay);
    dg_gl.glUniform1fv(VG.u.u_slay, 16, VG.slay);
    dg_gl.glUniform2f(VG.u.u_tdsh, (float)(1 << st_dsh), (float)(1 << wt_dsh));
    dg_gl.glUniform1i(VG.u.u_ndec, VG.has_dec ? n_dec : 0);
    dg_gl.glUniform4f(VG.u.u_water, VG.has_wsd ? 1.0f : 0.0f, M.hscale, C.z, v->wtime);
    // Textureinheiten 0..10
    dg_gl.glUniform1i(VG.u.u_map, 0); dg_gl.glUniform1i(VG.u.u_fogtex, 1); dg_gl.glUniform1i(VG.u.u_cloud, 2);
    dg_gl.glUniform1i(VG.u.u_det, 3); dg_gl.glUniform1i(VG.u.u_smat, 4); dg_gl.glUniform1i(VG.u.u_jit, 5);
    dg_gl.glUniform1i(VG.u.u_tiles, 6); dg_gl.glUniform1i(VG.u.u_dec, 7); dg_gl.glUniform1i(VG.u.u_decp, 8);
    dg_gl.glUniform1i(VG.u.u_atlas, 9); dg_gl.glUniform1i(VG.u.u_wsd, 10); dg_gl.glUniform1i(VG.u.u_shad, 11);
    dg_gl.glUniform1i(VG.u.u_bed, 12); dg_gl.glUniform1i(VG.u.u_wlv, 13);
    {
        const float n = sqrtf(VS.sx * VS.sx + VS.sy * VS.sy + VS.sz * VS.sz) + 1e-6f;
        dg_gl.glUniform4f(VG.u.u_shk, shad ? 1.0f : 0.0f, VS.sx / n, VS.sy / n, VS.sz / n);
    }
    const GLuint tex[14] = {VG.t_map, VG.t_fog, VG.t_cloud, VG.t_det, VG.t_smat, VG.t_jit, VG.t_tiles, VG.t_dec, VG.t_decp, VG.t_atlas, VG.t_wsd, VS.tex,
                            VG.t_bed, VG.t_wlv};
    for (int k = 0; k < 14; k++) {
        dg_gl.glActiveTexture(GL_TEXTURE0 + (GLenum)k);
        dg_gl.glBindTexture(k == 6 ? GL_TEXTURE_2D_ARRAY : GL_TEXTURE_2D, tex[k]);
    }
    dg_gl.glActiveTexture(GL_TEXTURE0);

    dg_gl.glBindVertexArray(VG.vao);
    dg_gl.glBindBuffer(GL_ARRAY_BUFFER, VG.ivbo);
    dg_gl.glBufferData(GL_ARRAY_BUFFER, sizeof VG.inst, NULL, GL_STREAM_DRAW);   // verwaisen: kein Warten auf das letzte Bild
    dg_gl.glBufferSubData(GL_ARRAY_BUFFER, 0, (GLsizeiptr)(sizeof(float) * 4 * (size_t)VG.np), VG.inst);
    if (VG.np) dg_gl.glDrawElementsInstanced(GL_TRIANGLES, VG.nidx, GL_UNSIGNED_SHORT, (const void *)0, VG.np);
    dg_gl.glBindVertexArray(0);
    if (VP.on > 0) { dg_gl.glFinish(); const double t = dg_time_ms(); dg_gpu_st.ter_ms = t - tp; tp = t; }
    vc_draw(fw);   // Wolken in die Pixel ohne Gelände
    if (VP.on > 0) { dg_gl.glFinish(); const double t = dg_time_ms(); dg_gpu_st.cl_ms = t - tp; tp = t; }
    if (dg_gl.glInvalidateFramebuffer) {
        static const GLenum da[1] = {GL_DEPTH_ATTACHMENT};
        dg_gl.glInvalidateFramebuffer(GL_FRAMEBUFFER, 1, da);
    }
    double t1 = dg_time_ms();
    if (VP.on > 0) {   // Messung (DG_VOXPROF): GPU-Rechenzeit getrennt vom Rücklesen
        dg_gl.glFinish();
        const double tf = dg_time_ms();
        dg_gpu_st.gpu_ms = tf - t1;
        dg_gpu_st.draw_ms = t1 - t0;
        t1 = tf;
    }

    // Zurücklesen: Farbe direkt in die Zeilen des Ziels (gleiche Breite, oberste Zeile zuerst), Tiefe + Merker daneben
    dg_gl.glPixelStorei(GL_PACK_ALIGNMENT, 4);
    const size_t nb = (size_t)fw * (size_t)fh * 4;
    if (!VG.readmode) { const char *e = getenv("DG_GPUREAD"); VG.readmode = e && !strcmp(e, "direct") ? 1 : 2; }
    if (VG.readmode == 2) {
        // Über Pixel-Pack-Buffer: der Treiber kopiert auf der GPU in einen Puffer, den er als Lesepuffer (gecacht) anlegt –
        // direktes glReadPixels las auf Panfrost/Mali aus ungecachtem Speicher (gemessen ~20 MB/s, 120 ms je Bild)
        if (!VG.pbo[0]) {
            dg_gl.glGenBuffers(2, VG.pbo);
            for (int k = 0; k < 2; k++) {
                dg_gl.glBindBuffer(GL_PIXEL_PACK_BUFFER, VG.pbo[k]);
                dg_gl.glBufferData(GL_PIXEL_PACK_BUFFER, (GLsizeiptr)RMAX * RMAX * 4, NULL, GL_STREAM_READ);
            }
        }
        for (int k = 0; k < 2; k++) {
            dg_gl.glBindBuffer(GL_PIXEL_PACK_BUFFER, VG.pbo[k]);
            dg_gl.glReadBuffer(GL_COLOR_ATTACHMENT0 + (GLenum)k);
            dg_gl.glReadPixels(0, 0, fw, fh, GL_RGBA, GL_UNSIGNED_BYTE, (void *)0);
        }
        for (int k = 0; k < 2; k++) {
            dg_gl.glBindBuffer(GL_PIXEL_PACK_BUFFER, VG.pbo[k]);
            const void *src = dg_gl.glMapBufferRange(GL_PIXEL_PACK_BUFFER, 0, (GLsizeiptr)nb, GL_MAP_READ_BIT);
            if (src) memcpy(k ? (void *)VG.dep : (void *)(FB + (size_t)C.y0 * fw), src, nb);
            dg_gl.glUnmapBuffer(GL_PIXEL_PACK_BUFFER);
        }
        dg_gl.glBindBuffer(GL_PIXEL_PACK_BUFFER, 0);
    } else {
        dg_gl.glReadBuffer(GL_COLOR_ATTACHMENT0);
        dg_gl.glReadPixels(0, 0, fw, fh, GL_RGBA, GL_UNSIGNED_BYTE, FB + (size_t)C.y0 * fw);
        dg_gl.glReadBuffer(GL_COLOR_ATTACHMENT1);
        dg_gl.glReadPixels(0, 0, fw, fh, GL_RGBA, GL_UNSIGNED_BYTE, VG.dep);
    }
    dg_gl.glBindFramebuffer(GL_FRAMEBUFFER, 0);

    // Tiefe in ZB, oberste Geländezeile je Spalte -> ybot (Himmel darüber), Löcher darunter (Nahebene) von oben auffüllen,
    // Wasserpixel für water_pass markieren (WZ = Tiefe, wy0/wy1 je Spalte)
    static int16_t first[RMAX];
    const bool wat = M.wsd[0] != NULL;
    for (int i = 0; i < fw; i++) {
        first[i] = 32767;
        if (wat) { wy0[i] = 32767; wy1[i] = -1; }
    }
    for (int y = 0; y < fh; y++) {
        const int row = C.y0 + y;
        const uint32_t *d = VG.dep + (size_t)y * fw;
        uint32_t *cb = FB + (size_t)row * fw;
        uint16_t *zb = ZB + (size_t)row * fw;
        for (int i = 0; i < fw; i++) {
            const uint32_t q = d[i];
            if (q >> 24) {
                const uint16_t z = (uint16_t)(q & 0xFFFF);
                zb[i] = z;
                if (first[i] == 32767) first[i] = (int16_t)row;
                if (wat && (q >> 16 & 255)) {
                    WZ[(size_t)row * fw + i] = z;
                    if (row < wy0[i]) wy0[i] = (int16_t)row;
                    if (row > wy1[i]) wy1[i] = (int16_t)row;
                }
            } else if (first[i] != 32767) {
                cb[i] = cb[i - fw];
                zb[i] = zb[i - fw];
            } else if (VC.drawn) {
                VC.cld[(size_t)row * fw + i] = cb[i];   // Himmel: Wolke merken, der Himmel der CPU kommt darunter
            }
        }
    }
    for (int i = 0; i < fw; i++)
        if (first[i] < ybot[i]) ybot[i] = first[i] > ytop[i] ? first[i] : ytop[i];
    if (VP.on <= 0) dg_gpu_st.draw_ms = t1 - t0;
    dg_gpu_st.read_ms = dg_time_ms() - t1;
    // Selbstschutz: Auf manchen Geräten ist das Rücklesen extrem langsam (RG35XX Pro, Panfrost: ~120 ms für 640×480 – direkt
    // und über Pixel-Pack-Buffer). Dann lohnt die GPU fürs Gelände nicht: nach ein paar Bildern zurück auf die CPU-Spalten.
    if (++VG.frames > 3 && VG.frames <= 13) {
        VG.read_sum += dg_gpu_st.read_ms + dg_gpu_st.draw_ms;
        if (VG.frames == 13 && VG.read_sum / 10.0 > 12.0) {
            VG.off = true;
            dg_log("gpu: Gelände-Rücklesen zu langsam (%.0f ms je Bild) – Gelände wieder auf der CPU, GPU nur für die Ausgabe", VG.read_sum / 10.0);
        }
    }
    dg_gpu_st.nodes = VG.np;
    return true;
}
