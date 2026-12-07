// dgcore – Lua-Spielumgebung: Sandbox, Speicher- und Instruktionsgrenzen, SDK-API v0.
#include "dg_lua.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>

#include "../third_party/lua-5.4.9/src/lauxlib.h"
#include "../third_party/lua-5.4.9/src/lua.h"
#include "../third_party/lua-5.4.9/src/lualib.h"
#include "dg_anim_lua.h"
#include "dg_level_lua.h"
#include "dg_ui_lua.h"
#include "dg_i18n_lua.h"
#include "dg_audio.h"
#include "dg_feel_lua.h"
#include "dg_lib_lua.h"
#include "dg_fx.h"
#include "dg_gfx.h"
#include "dg_font.h"
#include "dg_g2d.h"
#include "dg_gpu.h"
#include "dg_img.h"
#include "dg_ray.h"
#include "dg_vox.h"
#include "dg_mods.h"
#include "dg_post.h"
#include "dg_sky.h"

#define MEM_LIMIT (16u * 1024u * 1024u)   // Lua-Heap pro Spiel
#define HOOK_STEP 100000                   // Instruktionen pro Hook-Aufruf
#define HOOK_LIMIT 400                     // → max. 40 Mio. Instruktionen pro Aufruf
#define MOD_MAX 64     // Lua-Dateien pro Spiel (dg.include), für das Neuladen gemerkt
#define MOD_NAME 64    // Länge eines Modulnamens ("src/gegner")
#define MOD_SEGS 4     // Ordnerebenen im Modulnamen
#define MOD_DEPTH 16   // Module ineinander (A lädt B lädt C …)

struct dg_game {
    lua_State *L;
    char dir[512];
    char error[1024];
    size_t mem_used;
    int hook_count;
    const dg_input *in;
    const dg_stats *st;
    dg_imgreg images;  // Bilder nach Namen (dg_img.c): ohne feste Obergrenze, Hash-Suche, Sprite-Blätter
    bool quit;
    int feel_tick;   // Registry-Referenz auf den Tick von dg_feel.lua (LUA_NOREF = keiner)
    int data_hooks;  // Instruktionszähler beim Laden von Datendateien (art/*.lua)
    char mods[MOD_MAX][MOD_NAME];  // geladene Lua-Dateien außer main.lua (dg.include), für game_sources_stamp
    int n_mods;
    char mod_stack[MOD_DEPTH][MOD_NAME + 8];  // gerade ladende Module (Zyklus-Meldung)
    int mod_depth;
};

bool game_wants_quit(const dg_game *g) { return g && g->quit; }

const char *const dg_button_names[DG_BTN_COUNT] = {
    "left", "right", "up", "down", "a", "b", "x", "y", "l", "r", "l2", "r2", "start", "select", "menu", "l3", "r3",
};

static int n_args;
static char **arg_kv;
static bool system_mode;
static const char *next_file = "/tmp/dg_next";
void game_set_args(int n, char **kv) { n_args = n; arg_kv = kv; }
void game_set_system(bool on, const char *nf) { system_mode = on; if (nf && *nf) next_file = nf; }
static char cloud_dir[512];  // leer = kein Cloud-Sync (Web-Konsole, Desktop ohne --cloud)
void game_set_cloud(const char *dir) { snprintf(cloud_dir, sizeof cloud_dir, "%s", dir ? dir : ""); }
static char device_name[64] = "desktop";
void game_set_device(const char *name) { if (name && *name) snprintf(device_name, sizeof device_name, "%s", name); }
static char default_lang[16];  // Vorgabe der Plattform (Website: Sprache der Seite); sonst DG_LANG aus der ini [env]
void game_set_lang(const char *code) { snprintf(default_lang, sizeof default_lang, "%s", code ? code : ""); }
// Fortsetzen (save.resume_*): 0 aus (Tests, Studio, Aufnahmen), 1 nur schreiben (Start mit Level-Wahl),
// 2 lesen + schreiben (normaler Start aus der Shell). Die Plattform setzt das vor game_open.
static int resume_mode;
void game_set_resume(int mode) { resume_mode = mode; }

static dg_game *G(lua_State *L) {
    dg_game *g;
    lua_getallocf(L, (void **)&g);
    return g;
}

// --- Speichergrenze ----------------------------------------------------------
static void *limited_alloc(void *ud, void *ptr, size_t osize, size_t nsize) {
    dg_game *g = ud;
    if (ptr == NULL) osize = 0;
    if (nsize == 0) {
        g->mem_used -= osize;
        free(ptr);
        return NULL;
    }
    if (nsize > osize && g->mem_used + (nsize - osize) > MEM_LIMIT) return NULL;  // Lua meldet "not enough memory"
    void *p = realloc(ptr, nsize);
    if (p) g->mem_used += nsize - osize;
    return p;
}

// --- Schutz gegen Endlosschleifen ----------------------------------------------
static void count_hook(lua_State *L, lua_Debug *ar) {
    (void)ar;
    if (++G(L)->hook_count > HOOK_LIMIT)
        luaL_error(L, "Zeitlimit ueberschritten (Endlosschleife?)");
}

// --- Hilfen -----------------------------------------------------------------
// Koordinaten/Größen aus Lua: NaN und ±unendlich wären als int undefiniert (ARM sättigt auf
// INT_MAX, x86 liefert INT_MIN) und ließen Zeichenschleifen praktisch endlos laufen.
static int check_int(lua_State *L, int i) {
    lua_Number v = luaL_checknumber(L, i);
    if (!(v > -1e6)) return -1000000;  // auch NaN
    if (v > 1e6) return 1000000;
    return (int)v;
}

// --- HD-Modus (dg.h): Lua-2D-Koordinaten sind logisch (320×240), dg_k rechnet sie in Bildpixel um. Mit dg_k = 1
// bleibt alles bitgenau wie vorher (Gerät). Positionen werden abgerundet: im HD-Modus also auf halbe Pixel genau.
static double check_num(lua_State *L, int i) {
    lua_Number v = luaL_checknumber(L, i);
    if (!(v > -1e6)) return -1e6;  // auch NaN
    if (v > 1e6) return 1e6;
    return v;
}
static inline int to_px(double v) { return dg_k == 1 ? (int)v : (int)floor(v * dg_k); }
static int check_px(lua_State *L, int i) { return dg_k == 1 ? check_int(L, i) : to_px(check_num(L, i)); }
// Größe ab einer Position: über den Endpunkt umgerechnet, damit aneinanderliegende Rechtecke lückenlos bleiben
static int check_len(lua_State *L, int ipos, int ilen) {
    if (dg_k == 1) return check_int(L, ilen);
    double p = check_num(L, ipos);
    return to_px(p + check_num(L, ilen)) - to_px(p);
}
// Mittelpunkt (Kreise, Linien, Leuchten): Mitte des logischen Pixels
static int check_mid(lua_State *L, int i) { return dg_k == 1 ? check_int(L, i) : to_px(check_num(L, i)) + dg_k / 2; }
static int check_r(lua_State *L, int i) { return check_int(L, i) * dg_k; }

static uint32_t check_color(lua_State *L, int i) {
    if (lua_type(L, i) == LUA_TSTRING) {
        const char *s = lua_tostring(L, i);
        if (*s == '#') s++;
        return (uint32_t)strtoul(s, NULL, 16) & 0xFFFFFF;
    }
    return (uint32_t)luaL_checkinteger(L, i) & 0xFFFFFF;
}

static dg_blend check_blend(lua_State *L, int i) {
    static const char *const names[] = {"alpha", "add", "sub", "mul", "half", NULL};
    return (dg_blend)luaL_checkoption(L, i, "alpha", names);
}

static int check_button(lua_State *L, int i) {
    const char *s = luaL_checkstring(L, i);
    for (int b = 0; b < DG_BTN_COUNT; b++)  // START = Pause im Spiel; select/menu gehören der Plattform
        if ((b <= DG_BTN_START || b >= DG_BTN_L3) && strcmp(s, dg_button_names[b]) == 0) return b;
    return luaL_error(L, "unbekannte Taste '%s'", s);
}

// Bilder: art/<name>.png oder Frames aus Sprite-Blättern (gfx.frame, art/_index.lua vom Packer). Geladen wird
// erst beim Zeichnen; danach liegt das Bild im Cache (dg_img.c), bis gfx.unload es freigibt.
static bool safe_name(const char *s);
static void data_get(lua_State *L, const char *file);

static void image_path(const dg_game *g, const char *name, char *path, size_t n) {
    snprintf(path, n, "%s/art/%s.png", g->dir, name);
}

// Bild laden; im HD-Modus zuerst art/<name>@2x.png (doppelte Pixeldichte, gleiche logische Größe wie <name>.png)
static bool load_image(const dg_game *g, const char *name, dg_image *out, char *path, size_t n) {
#if DG_HD > 1
    snprintf(path, n, "%s/art/%s@2x.png", g->dir, name);
    if (gfx_load_png(path, out)) { out->k = 2; return true; }
#endif
    image_path(g, name, path, n);
    return gfx_load_png(path, out);
}

// Alle angemeldeten, noch nicht geladenen Frames des Blatts si herausschneiden. War das Blatt selbst nicht geladen,
// wird es danach wieder freigegeben (Speicher = Summe der Frames, nicht Blatt + Frames).
static void sheet_cut(dg_game *g, int si) {
    dg_imgslot *s = imgreg_at(&g->images, si);
    bool had = s->img.px != NULL;
    if (!had && !s->missing) {
        char path[640];
        if (!load_image(g, s->name, &s->img, path, sizeof path)) {
            s->missing = true;
            dg_log("Blatt fehlt: %s", path);
        }
    }
    int k = img_k(&s->img);  // Rechtecke sind logisch; ein @2x-Blatt wird mit doppelten Koordinaten geschnitten
    for (int f = s->first; f >= 0;) {
        dg_imgslot *fr = imgreg_at(&g->images, f);
        if (!fr->img.px) {
            if (!s->img.px || !img_cut(&s->img, fr->rx * k, fr->ry * k, fr->rw * k, fr->rh * k, &fr->img)) fr->missing = true;
            else fr->img.k = k;
        }
        f = fr->next;
    }
    if (!had) gfx_free_image(&s->img);
}

// Pixel eines Eintrags (lädt bzw. schneidet bei Bedarf); NULL = fehlt. quiet: nur prüfen (gfx.size), ein fehlendes
// Bild wird dann erst gemeldet, wenn es wirklich gezeichnet werden soll (optionale Bilder erzeugen kein Log-Rauschen).
static const dg_image *slot_image_q(dg_game *g, int i, bool quiet) {
    dg_imgslot *s = imgreg_at(&g->images, i);
    if (s->missing) {
        if (s->hushed && !quiet) {
            char path[640];
            s->hushed = false;
            image_path(g, s->name, path, sizeof path);
            dg_log("Bild fehlt: %s", path);
        }
        return NULL;
    }
    if (!s->img.px) {
        if (s->sheet >= 0) {
            sheet_cut(g, s->sheet);
        } else {
            char path[640];
            if (!load_image(g, s->name, &s->img, path, sizeof path)) {
                s->missing = true;
                s->hushed = quiet;
                image_path(g, s->name, path, sizeof path);
                if (!quiet) dg_log("Bild fehlt: %s", path);
            }
        }
    }
    return s->img.px ? &s->img : NULL;
}
static const dg_image *slot_image(dg_game *g, int i) { return slot_image_q(g, i, false); }

// Eintrag eines Blatts (Datei art/<sheet>.png), ohne zu laden
static int sheet_slot(lua_State *L, const char *sheet, const char *who) {
    dg_game *g = G(L);
    if (!safe_name(sheet) || strlen(sheet) >= DG_IMG_NAME) luaL_error(L, "%s: ungültiger Blattname '%s'", who, sheet);
    int si = imgreg_find(&g->images, sheet);
    if (si < 0 && (si = imgreg_add(&g->images, sheet)) < 0) luaL_error(L, "%s: kein Speicher für weitere Bilder", who);
    if (imgreg_at(&g->images, si)->sheet >= 0) luaL_error(L, "%s: '%s' ist selbst ein Frame", who, sheet);
    return si;
}

// Frame name = Rechteck in Blatt si anmelden. Ein bisher als Einzelbild bekannter Name wird zum Frame; ein schon
// anders definierter Frame ist ein Fehler. Rückgabe: Eintrag.
static int frame_define(lua_State *L, const char *name, int si, int x, int y, int w, int h, const char *who) {
    dg_game *g = G(L);
    if (w <= 0 || h <= 0 || w > 8192 || h > 8192) luaL_error(L, "%s: Frame '%s' hat ungültige Größe %dx%d", who, name, w, h);
    int fi = imgreg_find(&g->images, name);
    if (fi == si) luaL_error(L, "%s: Frame und Blatt heißen beide '%s'", who, name);
    if (fi >= 0) {
        dg_imgslot *f = imgreg_at(&g->images, fi);
        if (f->sheet == si && f->rx == x && f->ry == y && f->rw == w && f->rh == h) return fi;
        if (f->sheet >= 0) luaL_error(L, "%s: '%s' ist schon ein anderer Frame", who, name);
        if (f->first >= 0) luaL_error(L, "%s: '%s' ist ein Blatt", who, name);
        gfx_free_image(&f->img);  // bisher Einzelbild (bzw. fehlend) -> ab jetzt Frame
    } else if ((fi = imgreg_add(&g->images, name)) < 0) {
        luaL_error(L, "%s: kein Speicher für weitere Bilder", who);
    }
    imgreg_link(&g->images, fi, si, x, y, w, h);
    return fi;
}

// Frame aus einem Index-Eintrag (Tabelle an t: sheet = "blatt", rect = {x, y, w, h}); -1 = kein gültiger Eintrag
static int index_entry(lua_State *L, const char *name, int t, int si) {
    if (!safe_name(name) || strlen(name) >= DG_IMG_NAME) return -1;
    if (lua_getfield(L, t, "rect") != LUA_TTABLE) { lua_pop(L, 1); return -1; }
    int r[4];
    for (int k = 0; k < 4; k++) {
        lua_rawgeti(L, -1, k + 1);
        r[k] = lua_isinteger(L, -1) ? (int)lua_tointeger(L, -1) : -1;
        lua_pop(L, 1);
    }
    lua_pop(L, 1);
    if (r[2] <= 0 || r[3] <= 0) return -1;
    return frame_define(L, name, si, r[0], r[1], r[2], r[3], "art/_index.lua");
}

// art/_index.lua (Packer): images[name] = {sheet = "blatt", rect = {x, y, w, h}, px =, py =} -> Frame. Beim ersten
// Frame eines Blatts werden alle Frames dieses Blatts aus dem Index angemeldet, damit es nur einmal geladen wird.
// So bleiben Bildnamen gültig, nachdem tools/assetdb/sheets.py Einzelbilder zu einem Blatt zusammengefasst hat.
static int index_frame(lua_State *L, const char *name) {
    dg_game *g = G(L);
    int top = lua_gettop(L), res = -1;
    data_get(L, "_index.lua");
    if (lua_istable(L, -1) && lua_getfield(L, -1, "images") == LUA_TTABLE) {
        int imgs = lua_gettop(L);
        if (lua_getfield(L, imgs, name) == LUA_TTABLE && lua_getfield(L, -1, "sheet") == LUA_TSTRING) {
            int entry = lua_gettop(L) - 1;
            const char *sheet = lua_tostring(L, -1);
            int si = sheet_slot(L, sheet, "art/_index.lua");
            dg_imgslot *ss = imgreg_at(&g->images, si);
            if (!ss->indexed) {
                ss->indexed = true;
                lua_pushnil(L);
                while (lua_next(L, imgs)) {  // Schlüssel -2, Eintrag -1
                    if (lua_type(L, -2) == LUA_TSTRING && lua_istable(L, -1)) {
                        bool same = lua_getfield(L, -1, "sheet") == LUA_TSTRING && strcmp(lua_tostring(L, -1), sheet) == 0;
                        lua_pop(L, 1);
                        if (same && imgreg_find(&g->images, lua_tostring(L, -2)) < 0)
                            index_entry(L, lua_tostring(L, -2), lua_gettop(L), si);
                    }
                    lua_pop(L, 1);
                }
            }
            res = imgreg_find(&g->images, name);
            if (res < 0 || imgreg_at(&g->images, res)->sheet < 0) res = index_entry(L, name, entry, si);
        }
    }
    lua_settop(L, top);
    return res;
}

// Eintrag zum Namen (legt ihn an, lädt aber nicht)
static int image_slot_of(lua_State *L, const char *name) {
    dg_game *g = G(L);
    int i = imgreg_find(&g->images, name);
    if (i >= 0) return i;
    if (!safe_name(name)) luaL_error(L, "ungueltiger Bildname '%s'", name);  // nur sichere Namen, kein Pfad-Ausbruch
    if (strlen(name) >= DG_IMG_NAME) luaL_error(L, "Bildname zu lang (max. %d Zeichen)", DG_IMG_NAME - 1);
    if ((i = index_frame(L, name)) >= 0) return i;
    if ((i = imgreg_add(&g->images, name)) < 0) luaL_error(L, "zu viele Bilder (%d) oder kein Speicher", g->images.n);
    return i;
}

static const dg_image *get_image(lua_State *L, const char *name) {
    return slot_image(G(L), image_slot_of(L, name));
}

const dg_image *dg_lua_image(lua_State *L, const char *name) { return get_image(L, name); }
uint32_t dg_lua_color(lua_State *L, int idx) { return check_color(L, idx); }

// --- Datendateien (art/<name>.anim.lua, art/_index.lua; erzeugt von "python dg.py pack") --------
// Eine Datendatei ist eine reine Lua-Tabelle ("return { ... }"). Sie hat keinerlei Rechte:
//  - nur Quelltext (Modus "t"), kein Bytecode; höchstens DATA_MAX_BYTES groß,
//  - läuft in einer LEEREN Umgebung (_ENV = {}): kein _G, keine Bibliotheken, kein print/load,
//  - String-Methoden ("x"):rep(...) sind währenddessen gesperrt,
//  - eigenes Instruktionslimit (Endlosschleifen brechen ab), Speicher über das Spiel-Limit,
//  - angenommen wird nur eine zurückgegebene Tabelle aus Zahlen (endlich), Strings, Booleans und
//    Untertabellen (ohne Metatabellen, Zyklen, Funktionen); das Spiel erhält eine frische Kopie.
#define DATA_MAX_BYTES (512u * 1024u)
#define DATA_HOOK_STEP 1000
#define DATA_HOOK_LIMIT 2000   // → max. 2 Mio. Instruktionen pro Datei
#define DATA_MAX_DEPTH 16
#define DATA_MAX_NODES 200000
#define DATA_CACHE "dg.data"   // Registry: Dateiname -> geprüfte Tabelle oder Fehlertext

static bool safe_name(const char *s) {
    if (!*s) return false;
    for (; *s; s++)
        if (!((*s >= 'a' && *s <= 'z') || (*s >= 'A' && *s <= 'Z') || (*s >= '0' && *s <= '9') || *s == '_' || *s == '-'))
            return false;
    return true;
}

static void data_hook(lua_State *L, lua_Debug *ar) {
    (void)ar;
    if (++G(L)->data_hooks > DATA_HOOK_LIMIT) luaL_error(L, "Instruktionslimit überschritten");
}

// Kopiert die Tabelle an Index src rekursiv in eine neue Tabelle (oben auf dem Stack).
// false = unzulässiger Inhalt, Grund in err.
static bool data_copy(lua_State *L, int src, int depth, int *nodes, char *err, size_t n) {
    if (depth > DATA_MAX_DEPTH) { snprintf(err, n, "zu tief verschachtelt (Zyklus?)"); return false; }
    if (lua_getmetatable(L, src)) { lua_pop(L, 1); snprintf(err, n, "Metatabellen sind nicht erlaubt"); return false; }
    if (!lua_checkstack(L, 8)) { snprintf(err, n, "zu tief verschachtelt"); return false; }
    lua_newtable(L);
    int dst = lua_gettop(L);
    lua_pushnil(L);
    while (lua_next(L, src)) {  // Schlüssel -2, Wert -1
        if (++*nodes > DATA_MAX_NODES) { snprintf(err, n, "zu viele Einträge"); return false; }
        int kt = lua_type(L, -2), vt = lua_type(L, -1);
        if (!(kt == LUA_TSTRING || (kt == LUA_TNUMBER && lua_isinteger(L, -2)))) {
            snprintf(err, n, "unzulässiger Schlüssel (%s)", lua_typename(L, kt));
            return false;
        }
        if (vt == LUA_TNUMBER) {
            lua_Number v = lua_tonumber(L, -1);
            if (!(v > -1e15 && v < 1e15)) { snprintf(err, n, "Zahl außerhalb des Bereichs (NaN/unendlich?)"); return false; }
        } else if (vt != LUA_TSTRING && vt != LUA_TBOOLEAN && vt != LUA_TTABLE) {
            snprintf(err, n, "unzulässiger Wert (%s)", lua_typename(L, vt));
            return false;
        }
        lua_pushvalue(L, -2);  // Schlüssel
        if (vt == LUA_TTABLE) {
            if (!data_copy(L, lua_gettop(L) - 1, depth + 1, nodes, err, n)) return false;
        } else {
            lua_pushvalue(L, -2);
        }
        lua_rawset(L, dst);    // dst[Schlüssel] = Kopie; übrig: Schlüssel, Wert
        lua_pop(L, 1);         // Wert weg, Schlüssel bleibt für lua_next
    }
    return true;
}

// Lädt <spiel>/<sub>/<file> (sub = "art" oder "lang") sicher und legt genau einen Wert auf den Stack:
// die geprüfte Tabelle oder einen Fehlertext. Rückgabe: 0 = ok, 1 = Datei fehlt, 2 = ungültig.
static int data_load(lua_State *L, const char *sub, const char *file) {
    dg_game *g = G(L);
    char path[640], chunk[96], rel[80];
    snprintf(rel, sizeof rel, "%s/%s", sub, file);
    snprintf(path, sizeof path, "%s/%s", g->dir, rel);
    snprintf(chunk, sizeof chunk, "=%s", rel);
    size_t rl = strlen(rel) - strlen(file);  // Länge von "<sub>/": Lua-Meldungen beginnen damit
    FILE *f = fopen(path, "rb");
    if (!f) { lua_pushfstring(L, "%s fehlt", rel); return 1; }
    char *buf = malloc(DATA_MAX_BYTES + 1);
    size_t len = buf ? fread(buf, 1, DATA_MAX_BYTES + 1, f) : 0;
    fclose(f);
    if (!buf || len > DATA_MAX_BYTES) {
        free(buf);
        lua_pushfstring(L, "%s: zu groß (max. %d KB)", rel, (int)(DATA_MAX_BYTES / 1024));
        return 2;
    }
    int top = lua_gettop(L);
    int st = luaL_loadbufferx(L, buf, len, chunk, "t");  // nur Text, niemals Bytecode
    free(buf);
    if (st != LUA_OK) {  // Syntaxfehler nennen Datei und Zeile schon, "binary chunk" nicht
        const char *msg = lua_tostring(L, -1);
        if (msg && strncmp(msg, rel, rl) != 0) {
            lua_pushfstring(L, "%s: %s", rel, msg);
            lua_remove(L, -2);
        }
        return 2;
    }
    // Leere Umgebung: das erste (einzige) Upvalue eines Hauptchunks ist _ENV.
    lua_newtable(L);
    if (!lua_setupvalue(L, -2, 1)) lua_pop(L, 1);
    // String-Methoden sperren: __index der String-Metatabelle vorübergehend durch {} ersetzen.
    lua_pushliteral(L, "");
    bool has_mt = lua_getmetatable(L, -1);          // top+2 "", top+3 mt
    if (has_mt) {
        lua_getfield(L, -1, "__index");              // top+4 altes __index
        lua_newtable(L);
        lua_setfield(L, top + 3, "__index");
    }
    // Eigenes Instruktionslimit, danach den Spiel-Hook wiederherstellen.
    lua_Hook old_hook = lua_gethook(L);
    int old_mask = lua_gethookmask(L), old_count = lua_gethookcount(L);
    g->data_hooks = 0;
    lua_sethook(L, data_hook, LUA_MASKCOUNT, DATA_HOOK_STEP);
    lua_pushvalue(L, top + 1);                       // Funktion
    st = lua_pcall(L, 0, 1, 0);                      // -> Ergebnis oder Fehlertext
    lua_sethook(L, old_hook, old_mask, old_count);
    if (has_mt) {
        lua_pushvalue(L, top + 4);
        lua_setfield(L, top + 3, "__index");
    }
    if (st != LUA_OK) {
        const char *msg = lua_tostring(L, -1);
        if (!msg) msg = "Fehler";
        if (strncmp(msg, rel, rl) == 0) lua_pushstring(L, msg);  // Lua nennt Datei und Zeile schon
        else lua_pushfstring(L, "%s: %s", rel, msg);
        lua_replace(L, top + 1);
        lua_settop(L, top + 1);
        return 2;
    }
    if (!lua_istable(L, -1)) {
        lua_pushfstring(L, "%s: muss eine Tabelle zurückgeben (return { ... })", rel);
        lua_replace(L, top + 1);
        lua_settop(L, top + 1);
        return 2;
    }
    char err[160];
    int nodes = 0;
    if (!data_copy(L, lua_gettop(L), 0, &nodes, err, sizeof err)) {
        lua_pushfstring(L, "%s: %s", rel, err);
        lua_replace(L, top + 1);
        lua_settop(L, top + 1);
        return 2;
    }
    lua_replace(L, top + 1);                         // Kopie an die Stelle der Funktion
    lua_settop(L, top + 1);
    return 0;
}

// Legt die (gecachte) Tabelle aus <sub>/<file> oder einen Fehlertext auf den Stack.
// Jede Datei wird pro Spielstart höchstens einmal gelesen; Fehler werden einmal protokolliert.
static void data_get_at(lua_State *L, const char *sub, const char *file) {
    char key[80];
    snprintf(key, sizeof key, "%s/%s", sub, file);
    if (lua_getfield(L, LUA_REGISTRYINDEX, DATA_CACHE) != LUA_TTABLE) {
        lua_pop(L, 1);
        lua_newtable(L);
        lua_pushvalue(L, -1);
        lua_setfield(L, LUA_REGISTRYINDEX, DATA_CACHE);
    }
    int cache = lua_gettop(L);
    if (lua_getfield(L, cache, key) == LUA_TNIL) {
        lua_pop(L, 1);
        if (data_load(L, sub, file) == 2) dg_log("Datendatei abgelehnt: %s", lua_tostring(L, -1));
        lua_pushvalue(L, -1);
        lua_setfield(L, cache, key);
    }
    lua_remove(L, cache);
}

static void data_get(lua_State *L, const char *file) { data_get_at(L, "art", file); }

// Pivot eines Bildes: aus art/_index.lua (Packer), sonst Mitte unten (Fußpunkt).
static void image_pivot(lua_State *L, const char *name, const dg_image *img, int *px, int *py) {
    *px = img ? img->w / img_k(img) / 2 : 0;  // logische Bildpixel (auch bei @2x-Bildern)
    *py = img ? img->h / img_k(img) : 0;
    int top = lua_gettop(L);
    data_get(L, "_index.lua");
    if (lua_istable(L, -1) && lua_getfield(L, -1, "images") == LUA_TTABLE && lua_getfield(L, -1, name) == LUA_TTABLE) {
        lua_getfield(L, -1, "px");
        lua_getfield(L, -2, "py");
        if (lua_isinteger(L, -2) && lua_isinteger(L, -1)) {
            *px = (int)lua_tointeger(L, -2);
            *py = (int)lua_tointeger(L, -1);
        }
    }
    lua_settop(L, top);
}

// anim.data(name) -> Tabelle aus art/<name>.anim.lua | nil, Fehlertext (Grundlage der anim-API)
static int l_animdata(lua_State *L) {
    const char *name = luaL_checkstring(L, 1);
    if (!safe_name(name) || strlen(name) > 40) {
        lua_pushnil(L);
        lua_pushfstring(L, "ungültiger Animationsname '%s'", name);
        return 2;
    }
    char file[64];
    snprintf(file, sizeof file, "%s.anim.lua", name);
    data_get(L, file);
    if (lua_istable(L, -1)) return 1;
    lua_pushnil(L);
    lua_insert(L, -2);
    return 2;
}

// --- Level- und Theme-Daten (art/<name>.level.lua, art/_levels.lua, art/_theme.lua; "python dg.py pack") ---------
// Gleiche Sicherheit wie anim.data (data_get: Textmodus, leere Umgebung, Limits, nur reine Tabellen, Cache).
// Der Rest der API (level.load/tiles/tilemap, theme.slot/color/…) ist Lua: dg_level.lua (dg_level_lua.h).
#define LEVEL_MAX_CELLS (1 << 22)

static int data_result(lua_State *L, const char *file) {
    data_get(L, file);
    if (lua_istable(L, -1)) return 1;
    lua_pushnil(L);
    lua_insert(L, -2);
    return 2;
}

// level.data(name) -> Tabelle aus art/<name>.level.lua | nil, Fehlertext
static int l_leveldata(lua_State *L) {
    const char *name = luaL_checkstring(L, 1);
    if (!safe_name(name) || strlen(name) > 40) {
        lua_pushnil(L);
        lua_pushfstring(L, "ungültiger Levelname '%s'", name);
        return 2;
    }
    char file[64];
    snprintf(file, sizeof file, "%s.level.lua", name);
    return data_result(L, file);
}

static int l_levelindex(lua_State *L) { return data_result(L, "_levels.lua"); }  // level.index()
static int l_themedata(lua_State *L) { return data_result(L, "_theme.lua"); }    // theme.data()

// i18n.data(code) -> Tabelle aus lang/<code>.lua | nil, Fehlertext (Sprachpaket, "python tools/i18n/i18n.py build").
// Gleiche Sicherheit wie anim.data. Der Rest der API (i18n.t, i18n.set, …) ist Lua: dg_i18n.lua.
static int l_i18ndata(lua_State *L) {
    const char *code = luaL_checkstring(L, 1);
    if (!safe_name(code) || strlen(code) > 12) {
        lua_pushnil(L);
        lua_pushfstring(L, "ungültiger Sprachcode '%s'", code);
        return 2;
    }
    char file[32];
    snprintf(file, sizeof file, "%s.lua", code);
    data_get_at(L, "lang", file);
    if (lua_istable(L, -1)) return 1;
    lua_pushnil(L);
    lua_insert(L, -2);
    return 2;
}

// level.rle(text, n [, "bytes"]) -> Liste mit n Werten oder (bytes) String mit n Bytes.
// Format "<wert>*<anzahl>,…" (Vertrag LEVELS-AND-THEMES §11); Fehler bei jeder Abweichung.
static lua_Integer rle_num(lua_State *L, const char **p, const char *end, lua_Integer max, const char *what) {
    const char *s = *p;
    lua_Integer v = 0;
    while (s < end && *s >= '0' && *s <= '9') {
        v = v * 10 + (*s - '0');
        if (v > max) luaL_error(L, "RLE: %s zu groß", what);
        s++;
    }
    if (s == *p) luaL_error(L, "RLE: Zahl erwartet an Stelle %d", (int)(s - *p));
    *p = s;
    return v;
}

static int l_levelrle(lua_State *L) {
    size_t len;
    const char *s = luaL_checklstring(L, 1, &len);
    lua_Integer n = luaL_checkinteger(L, 2);
    bool bytes = lua_type(L, 3) == LUA_TSTRING && strcmp(lua_tostring(L, 3), "bytes") == 0;
    if (n < 1 || n > LEVEL_MAX_CELLS) return luaL_error(L, "RLE: Zellenzahl %d ungültig", (int)n);
    const char *p = s, *end = s + len;
    lua_Integer pos = 0;
    luaL_Buffer b;
    if (bytes) luaL_buffinit(L, &b);
    else lua_createtable(L, (int)n, 0);
    while (p < end) {
        lua_Integer v = rle_num(L, &p, end, bytes ? 255 : 65535, "Wert"), c = 1;
        if (p < end && *p == '*') {
            p++;
            c = rle_num(L, &p, end, LEVEL_MAX_CELLS, "Anzahl");
            if (c < 1) return luaL_error(L, "RLE: Anzahl muss >= 1 sein");
        }
        if (pos + c > n) return luaL_error(L, "RLE: mehr als %d Zellen", (int)n);
        if (bytes) {
            while (c > 0) {
                size_t k = c > 4096 ? 4096 : (size_t)c;
                memset(luaL_prepbuffsize(&b, k), (int)v, k);
                luaL_addsize(&b, k);
                c -= (lua_Integer)k;
                pos += (lua_Integer)k;
            }
        } else {
            for (; c > 0; c--) { lua_pushinteger(L, v); lua_rawseti(L, -2, ++pos); }
        }
        if (p < end) {
            if (*p != ',' || p + 1 == end) return luaL_error(L, "RLE: unerwartetes Zeichen an Stelle %d", (int)(p - s));
            p++;
        }
    }
    if (pos != n) return luaL_error(L, "RLE hat %d Zellen, erwartet %d", (int)pos, (int)n);
    if (bytes) luaL_pushresult(&b);
    return 1;
}

// --- API: Eingabe --------------------------------------------------------------
// Vor dem ersten Tick (z. B. in init) gibt es noch keinen Eingabezustand: dann "nicht gedrückt".
static int l_btn(lua_State *L) { int b = check_button(L, 1); lua_pushboolean(L, G(L)->in && G(L)->in->down[b]); return 1; }
static int l_btnp(lua_State *L) { int b = check_button(L, 1); lua_pushboolean(L, G(L)->in && G(L)->in->pressed[b]); return 1; }
// stick(1|2) -> x, y (−1..1; links/rechts, oben = −1 wie am Bildschirm). Ohne Sticks (Miyoo, Tastatur, Web) immer 0, 0:
// Spiele nehmen dann wie bisher das Steuerkreuz.
static int l_stick(lua_State *L) {
    const int s = (int)luaL_optinteger(L, 1, 1) == 2 ? 2 : 0;
    const dg_input *in = G(L)->in;
    lua_pushnumber(L, in ? in->stick[s] : 0);
    lua_pushnumber(L, in ? in->stick[s + 1] : 0);
    return 2;
}
static int l_aim(lua_State *L) {
    const dg_input *in = G(L)->in;
    lua_pushnumber(L, in ? in->look_x : 0);
    lua_pushnumber(L, in ? in->look_y : 0);
    lua_pushboolean(L, in && in->sprint);
    lua_pushboolean(L, in && in->crouch);
    lua_pushinteger(L, in ? in->weapon_select : 0);
    return 5;
}

// --- API: Grafik ---------------------------------------------------------------
static int l_clear(lua_State *L) { gfx_clear(check_color(L, 1)); return 0; }

static int l_rect(lua_State *L) {
    gfx_rect(check_px(L, 1), check_px(L, 2), check_len(L, 1, 3),
             check_len(L, 2, 4), check_color(L, 5), (int)luaL_optinteger(L, 6, 255), check_blend(L, 7));
    return 0;
}

// gfx.spr(name, x, y [, {flip=bool, alpha=0..255, blend="add", scale=n, pivot=true|{px,py},
//                        sx=, sy=, tint=farbe, tintamt=0..255, silhouette=farbe, dither=0..255}])
// pivot=true: (x, y) ist der Pivot des Bildes (art/_index.lua, sonst Mitte unten = Fußpunkt);
// beim Spiegeln wird der Pivot mitgespiegelt.
// sx/sy: nicht ganzzahlige Skalierung (nearest) um den Pivot – mit pivot liegt er auf (x, y), ohne pivot bleibt er
// dort, wo er unskaliert läge (Squash & Stretch um die Füße). tint/tintamt: Richtung Farbe mischen,
// silhouette: Form in Vollfarbe (Treffer-Blitz, Nachbilder). dither: Deckkraft per Bayer-Muster (echte Pixel).
static float opt_numf(lua_State *L, int t, const char *k, float def);
// x, y in Bildpixeln, scale logisch; f = Bildpixel des Bildes -> Bildschirmpixel (HD-Modus, @2x-Bilder)
// rot: Drehung um den Anker (Radiant, im Uhrzeigersinn, immer bilinear); smooth fehlt -> game.json render.smooth.
// fx, fy: Subpixel-Anteil der Position (GPU-2D mit linearer Filterung und Drehung; sonst ohne Wirkung)
static int l_spr_ex(lua_State *L, const char *name, const dg_image *img, int x, int y, float fx, float fy, bool flip, int alpha,
                    dg_blend mode, int scale) {
    const int ik = img_k(img);
    const float f = (float)(scale * dg_k) / (float)ik;
    dg_blit_opt o = {.sx = opt_numf(L, 4, "sx", 1) * f, .sy = opt_numf(L, 4, "sy", 1) * f, .flip = flip, .alpha = alpha,
                     .mode = mode, .dither = (int)opt_numf(L, 4, "dither", 255), .rot = opt_numf(L, 4, "rot", 0), .fx = fx, .fy = fy};
    lua_getfield(L, 4, "smooth"); o.smooth = lua_isnil(L, -1) ? gfx_smooth_default : lua_toboolean(L, -1); lua_pop(L, 1);
    lua_getfield(L, 4, "silhouette");
    if (!lua_isnil(L, -1)) { o.tint = check_color(L, lua_gettop(L)); o.tintamt = 256; }
    lua_pop(L, 1);
    lua_getfield(L, 4, "tint");
    if (!o.tintamt && !lua_isnil(L, -1)) {
        o.tint = check_color(L, lua_gettop(L));
        int ta = (int)opt_numf(L, 4, "tintamt", 255);
        o.tintamt = ta < 0 ? 0 : ta > 255 ? 256 : ta;
    }
    lua_pop(L, 1);
    int px = 0, py = 0;
    bool at_pivot = false;
    if (lua_getfield(L, 4, "pivot") != LUA_TNIL) {
        if (lua_istable(L, -1)) {
            lua_rawgeti(L, -1, 1); lua_rawgeti(L, -2, 2);
            px = check_int(L, lua_gettop(L) - 1); py = check_int(L, lua_gettop(L));
            lua_pop(L, 2);
            at_pivot = true;
        } else if (lua_toboolean(L, -1)) {
            image_pivot(L, name, img, &px, &py);
            at_pivot = true;
        }
    }
    lua_pop(L, 1);
    if (!at_pivot) {  // Anker = Pivot des Bildes; (x, y) bleibt die linke obere Ecke des unskalierten Bildes
        if (o.sx != f || o.sy != f || o.rot != 0) image_pivot(L, name, img, &px, &py);
        x += (flip ? img->w / ik - px : px) * scale * dg_k;
        y += py * scale * dg_k;
    }
    o.ax = (float)(px * ik); o.ay = (float)(py * ik);
    gfx_blit_ex(img, x, y, &o);
    return 0;
}

// Bild an Bildpixel (x, y) in logischer Ganzzahl-Skalierung: im HD-Modus doppelt, @2x-Bilder in eigener Dichte
// game.json render.smooth: Maßstab ≠ Bilddichte bilinear. GPU-2D: Subpixel-Position (fx, fy) über gfx_blit_ex.
static void blit_logical(const dg_image *img, int x, int y, float fx, float fy, bool flip, int alpha, dg_blend mode, int scale) {
    if (!img) return;
    int s = (scale < 1 ? 1 : scale > 16 ? 16 : scale) * dg_k, ik = img_k(img);
    const bool smooth = gfx_smooth_default && s != ik;
    if (s % ik == 0 && !smooth && !(g2d_rec && (fx != 0 || fy != 0))) { gfx_blit_scaled(img, x, y, flip, alpha, mode, s / ik); return; }
    dg_blit_opt o = {.sx = (float)s / ik, .sy = (float)s / ik, .ax = flip ? (float)img->w : 0, .flip = flip, .alpha = alpha,
                     .mode = mode, .dither = 255, .smooth = smooth, .fx = fx, .fy = fy};
    gfx_blit_ex(img, x, y, &o);
}

// Wie check_px, dazu der Anteil unter einem Bildpixel (HD-Modus; dg_k = 1: 0)
static int check_pxf(lua_State *L, int i, float *frac) {
    if (dg_k == 1) { *frac = 0; return check_int(L, i); }
    const double v = check_num(L, i) * dg_k, fl = floor(v);
    *frac = (float)(v - fl);
    return (int)fl;
}

static int l_spr(lua_State *L) {
    const char *name = luaL_checkstring(L, 1);
    const dg_image *img = get_image(L, name);
    float fx = 0, fy = 0;
    int x = check_pxf(L, 2, &fx), y = check_pxf(L, 3, &fy);
    bool flip = false;
    int alpha = 255, scale = 1;
    dg_blend mode = DG_BLEND_ALPHA;
    if (lua_istable(L, 4)) {
        lua_getfield(L, 4, "flip"); flip = lua_toboolean(L, -1); lua_pop(L, 1);
        lua_getfield(L, 4, "alpha"); alpha = (int)luaL_optinteger(L, -1, 255); lua_pop(L, 1);
        lua_getfield(L, 4, "blend"); mode = check_blend(L, lua_gettop(L)); lua_pop(L, 1);
        lua_getfield(L, 4, "scale"); scale = (int)luaL_optinteger(L, -1, 1); lua_pop(L, 1);
        static const char *const ex_keys[] = {"sx", "sy", "tint", "silhouette", "dither", "smooth", "rot", NULL};
        for (const char *const *k = ex_keys; *k && img; k++) {  // erweiterte Optionen -> gfx_blit_ex
            bool any = lua_getfield(L, 4, *k) != LUA_TNIL;
            lua_pop(L, 1);
            if (any) return l_spr_ex(L, name, img, x, y, fx, fy, flip, alpha, mode, scale < 1 ? 1 : scale > 16 ? 16 : scale);
        }
        if (lua_getfield(L, 4, "pivot") != LUA_TNIL && img) {
            int px = 0, py = 0;
            if (lua_istable(L, -1)) {
                lua_rawgeti(L, -1, 1); lua_rawgeti(L, -2, 2);
                px = check_int(L, lua_gettop(L) - 1); py = check_int(L, lua_gettop(L));
                lua_pop(L, 2);
            } else if (lua_toboolean(L, -1)) {
                image_pivot(L, name, img, &px, &py);
            }
            if (lua_toboolean(L, -1)) {
                int s = (scale < 1 ? 1 : scale > 16 ? 16 : scale) * dg_k;  // wie blit_logical
                x -= (flip ? img->w / img_k(img) - px : px) * s;
                y -= py * s;
            }
        }
        lua_pop(L, 1);
    }
    blit_logical(img, x, y, fx, fy, flip, alpha, mode, scale);
    return 0;
}

// gfx.pivot(name) -> px, py (Pivot aus art/_index.lua, sonst Mitte unten; 0, 0 wenn das Bild fehlt)
static int l_pivot(lua_State *L) {
    const char *name = luaL_checkstring(L, 1);
    const dg_image *img = get_image(L, name);
    int px = 0, py = 0;
    if (img) image_pivot(L, name, img, &px, &py);
    lua_pushinteger(L, px);
    lua_pushinteger(L, py);
    return 2;
}

static int l_glow(lua_State *L) {
    gfx_glow(check_mid(L, 1), check_mid(L, 2), check_r(L, 3),
             check_color(L, 4), (int)luaL_optinteger(L, 5, 160));
    return 0;
}

// gfx.lights{dark = farbe, alpha = 0..255, lights = {x, y, r, farbe, a, x, y, r, farbe, a, …}, clear = {x, y, w, h, …}}
// -> true (GPU: wird beim Anzeigen über das fertige Bild gelegt; clear-Rechtecke bleiben unverdunkelt und unbeleuchtet)
// |  false (Software: sofort gezeichnet – Dunkelheit über den ganzen Puffer, dann die Lichter additiv wie gfx.glow).
// Koordinaten logisch (HD: ×dg_k). Höchstens DG_LIGHTS_MAX Lichter und DG_LIGHT_CLEAR_MAX Rechtecke.
static float opt_num(lua_State *L, int t, const char *k, float def);
static uint32_t opt_color(lua_State *L, int t, const char *k, uint32_t def);
static int l_lights(lua_State *L) {
    luaL_checktype(L, 1, LUA_TTABLE);
    uint32_t dark = opt_color(L, 1, "dark", 0x000000);
    int da = (int)opt_num(L, 1, "alpha", 0);
    da = da < 0 ? 0 : da > 255 ? 255 : da;
    bool gpu = dg_gpu_lights_on();
    dg_lighting *D = &dg_light;
    if (gpu) { D->set = true; D->dark = dark; D->dark_a = da; D->n = 0; D->nclear = 0; D->npoly = 0; }
    else if (da > 0) gfx_rect(0, 0, dg_w, dg_h, dark, da, DG_BLEND_ALPHA);
    const float k = (float)dg_k;
    if (lua_getfield(L, 1, "lights") == LUA_TTABLE) {
        int n = (int)luaL_len(L, -1) / 5;
        for (int i = 0; i < n; i++) {
            float v[5];
            for (int j = 0; j < 5; j++) { lua_rawgeti(L, -1, i * 5 + j + 1); v[j] = (float)lua_tonumber(L, -1); lua_pop(L, 1); }
            if (v[2] <= 0 || v[4] <= 0) continue;
            float x = v[0] * k + k / 2, y = v[1] * k + k / 2, r = v[2] * k;
            if (gpu) {
                if (D->n < DG_LIGHTS_MAX) { float *l = D->l[D->n++]; l[0] = x; l[1] = y; l[2] = r; l[3] = v[3]; l[4] = v[4] > 255 ? 255 : v[4]; }
            } else {
                gfx_glow((int)x, (int)y, (int)r, (uint32_t)v[3] & 0xFFFFFF, (int)v[4]);
            }
        }
    }
    lua_pop(L, 1);
    // Lichtstrahlen: polys = {x1, y1, x2, y2, x3, y3, farbe, a, …} – additive Dreiecke
    if (lua_getfield(L, 1, "polys") == LUA_TTABLE) {
        int n = (int)luaL_len(L, -1) / 8;
        for (int i = 0; i < n; i++) {
            float q[8];
            for (int j = 0; j < 8; j++) { lua_rawgeti(L, -1, i * 8 + j + 1); q[j] = (float)lua_tonumber(L, -1); lua_pop(L, 1); }
            if (q[7] <= 0) continue;
            for (int j = 0; j < 6; j++) q[j] *= k;
            if (gpu) {
                if (D->npoly < DG_LIGHT_POLY_MAX) { memcpy(D->poly[D->npoly++], q, sizeof q); }
            } else {
                int xy[6];
                for (int j = 0; j < 6; j++) xy[j] = (int)floorf(q[j]);
                gfx_poly(xy, 3, (uint32_t)q[6] & 0xFFFFFF, (int)q[7], DG_BLEND_ADD);
            }
        }
    }
    lua_pop(L, 1);
    if (gpu && lua_getfield(L, 1, "clear") == LUA_TTABLE) {
        int n = (int)luaL_len(L, -1) / 4;
        for (int i = 0; i < n && D->nclear < DG_LIGHT_CLEAR_MAX; i++) {
            float *c = D->clear[D->nclear++];
            for (int j = 0; j < 4; j++) { lua_rawgeti(L, -1, i * 4 + j + 1); c[j] = (float)lua_tonumber(L, -1) * k; lua_pop(L, 1); }
        }
        lua_pop(L, 1);
    } else if (gpu) lua_pop(L, 1);
    lua_pushboolean(L, gpu);
    return 1;
}

// Pixelschrift unter GPU-2D: Jedes Glyphenpixel wäre ein eigenes Viereck (Umriss + Schatten: dreifach), bei viel Text
// zehntausende Ecken je Bild (Kanonenhase, Anbernic: ~30 000 Ecken, 38–43 fps). Darum zeichnet Text mit voller Deckkraft
// in eine CPU-Ebene (dg_g2d.h): Pixel im Speicher, ein Viereck je Ebene. Reihenfolge bleibt (Ebene wird vor dem nächsten
// GPU-Befehl eingereiht). Gemeldet wird ein grosszügiger Rahmen (x0, y0, x1, y1). DG_G2D_TEXTLAYER=0 schaltet es ab.
static bool text_layer_begin(void) {
    static int on = -1;
    if (on < 0) { const char *e = getenv("DG_G2D_TEXTLAYER"); on = !(e && *e == '0'); }
    if (!on || !g2d_rec || dg_font_on()) return false;
    g2d_layer_begin();
    return !g2d_rec;   // nur wenn die Ebene wirklich begonnen hat (sonst schon in einer Ebene oder kein Speicher)
}

static void text_layer_end(bool own, const char *s, int x, int y, int scale, int pad) {
    if (!own) return;
    if (scale < 1) scale = 1;
    int w = gfx_text_width(s) * scale * dg_k, h = 8 * scale * dg_k;
    g2d_layer_touch(x - pad, y - pad, x + w + pad, y + h + pad);
    g2d_layer_end();
}

static int l_text(lua_State *L) {
    const char *s = luaL_checkstring(L, 1);
    int x = check_px(L, 2), y = check_px(L, 3);
    uint32_t c = lua_isnoneornil(L, 4) ? 0xFFFFFF : check_color(L, 4);
    bool own = text_layer_begin();
    gfx_text_k(s, x, y, c, 1, dg_k);
    text_layer_end(own, s, x, y, 1, 4 * dg_k);
    return 0;
}

static int l_textscaled(lua_State *L) {
    const char *s = luaL_checkstring(L, 1);
    int x = check_px(L, 2), y = check_px(L, 3), sc = (int)luaL_optinteger(L, 5, 2);
    uint32_t c = lua_isnoneornil(L, 4) ? 0xFFFFFF : check_color(L, 4);
    bool own = text_layer_begin();
    gfx_text_k(s, x, y, c, sc, dg_k);
    text_layer_end(own, s, x, y, sc, (sc + 4) * dg_k);
    return 0;
}

static int l_pset(lua_State *L) {
    if (dg_k == 1) gfx_pset(check_int(L, 1), check_int(L, 2), check_color(L, 3), (int)luaL_optinteger(L, 4, 255), check_blend(L, 5));
    else gfx_rect(check_px(L, 1), check_px(L, 2), dg_k, dg_k, check_color(L, 3), (int)luaL_optinteger(L, 4, 255), check_blend(L, 5));
    return 0;
}

static int l_line(lua_State *L) {
    gfx_line_k(check_px(L, 1), check_px(L, 2), check_px(L, 3),
               check_px(L, 4), check_color(L, 5), (int)luaL_optinteger(L, 6, 255), check_blend(L, 7), dg_k);
    return 0;
}

static int l_circ(lua_State *L) {
    int cx = check_mid(L, 1), cy = check_mid(L, 2), r = check_r(L, 3);
    uint32_t c = check_color(L, 4);
    int a = (int)luaL_optinteger(L, 5, 255);
    dg_blend m = check_blend(L, 6);
    for (int i = 0; i < dg_k && r - i >= 0; i++) gfx_circ(cx, cy, r - i, c, a, m);  // Ringstärke = ein logisches Pixel
    return 0;
}

static int l_circfill(lua_State *L) {
    gfx_circfill(check_mid(L, 1), check_mid(L, 2), check_r(L, 3),
                 check_color(L, 4), (int)luaL_optinteger(L, 5, 255), check_blend(L, 6));
    return 0;
}

// gfx.poly({x1,y1,x2,y2,...}, farbe [, alpha, blend])
static int l_poly(lua_State *L) {
    luaL_checktype(L, 1, LUA_TTABLE);
    int n = (int)lua_rawlen(L, 1) / 2, xy[128];
    if (n > 64) n = 64;
    for (int i = 0; i < n * 2; i++) {
        lua_rawgeti(L, 1, i + 1);
        lua_Number v = lua_tonumber(L, -1);
        xy[i] = to_px(v > -1e6 && v < 1e6 ? v : 0);
        lua_pop(L, 1);
    }
    gfx_poly(xy, n, check_color(L, 2), (int)luaL_optinteger(L, 3, 255), check_blend(L, 4));
    return 0;
}

// gfx.orb(x, y, r, farbe [, randfarbe, helligkeit 0..255])
static int l_orb(lua_State *L) {
    gfx_orb(check_mid(L, 1), check_mid(L, 2), check_r(L, 3), check_color(L, 4),
            lua_isnoneornil(L, 5) ? 0x6080ff : check_color(L, 5), (int)luaL_optinteger(L, 6, 255));
    return 0;
}

// --- API: Partikel ------------------------------------------------------------
static float opt_num(lua_State *L, int t, const char *k, float def) {
    lua_getfield(L, t, k);
    float v = lua_isnumber(L, -1) ? (float)lua_tonumber(L, -1) : def;
    lua_pop(L, 1);
    return v;
}

static float opt_numf(lua_State *L, int t, const char *k, float def) {  // wie opt_num, NaN/unendlich -> def
    float v = opt_num(L, t, k, def);
    return v == v && v > -1e6f && v < 1e6f ? v : def;
}

static uint32_t opt_color(lua_State *L, int t, const char *k, uint32_t def) {
    lua_getfield(L, t, k);
    uint32_t v = lua_isnoneornil(L, -1) ? def : check_color(L, lua_gettop(L));
    lua_pop(L, 1);
    return v;
}

// Feld == "@sky" (dynamischer Himmel aus dg_sky.c statt Bild/Farbe/Zahl)
static bool is_sky(lua_State *L, int t, const char *k) {
    lua_getfield(L, t, k);
    bool r = lua_type(L, -1) == LUA_TSTRING && strcmp(lua_tostring(L, -1), "@sky") == 0;
    lua_pop(L, 1);
    return r;
}

// Panorama mit quadratischen Texeln (dg_skypano.h): skyrep="auto" und/oder skyscale=N schalten ihn ein, skyfov= ist
// die Grund-FOV für "auto". Liefert N (0 = alte Abbildung, dann bleiben *rep und *fov unberührt).
static int sky_square(lua_State *L, int t, float *rep, float *fov) {
    lua_getfield(L, t, "skyrep");
    bool aut = lua_type(L, -1) == LUA_TSTRING && strcmp(lua_tostring(L, -1), "auto") == 0;
    lua_pop(L, 1);
    float n = opt_numf(L, t, "skyscale", 0);
    if (!aut && !(n >= 1)) return 0;
    if (aut) *rep = 0;
    *fov = opt_numf(L, t, "skyfov", 0);
    return n >= 1 ? (int)(n + 0.5f) : 1;
}

// fx.burst{x=, y=, n=, angle=, spread=, speed=, speed2=, vx=, vy=, life=, life2=, size=, size2=,
//          drag=, gravity=, color=, color2=, alpha=, blend="add", shape="pixel|disc|glow|streak"}
static int l_burst(lua_State *L) {
    luaL_checktype(L, 1, LUA_TTABLE);
    dg_fx_emit e;
    e.x = opt_num(L, 1, "x", 0); e.y = opt_num(L, 1, "y", 0);
    e.n = (int)opt_num(L, 1, "n", 10);
    if (e.n > 512) e.n = 512;
    e.angle = opt_num(L, 1, "angle", 0); e.spread = opt_num(L, 1, "spread", 3.1416f);
    e.speed_min = opt_num(L, 1, "speed", 1); e.speed_max = opt_num(L, 1, "speed2", e.speed_min);
    e.vx = opt_num(L, 1, "vx", 0); e.vy = opt_num(L, 1, "vy", 0);
    e.life_min = opt_num(L, 1, "life", 30); e.life_max = opt_num(L, 1, "life2", e.life_min);
    e.size0 = opt_num(L, 1, "size", 1); e.size1 = opt_num(L, 1, "size2", e.size0);
    e.drag = opt_num(L, 1, "drag", 0.97f); e.gravity = opt_num(L, 1, "gravity", 0);
    e.color0 = opt_color(L, 1, "color", 0xFFFFFF); e.color1 = opt_color(L, 1, "color2", e.color0);
    e.alpha = (int)opt_num(L, 1, "alpha", 255);
    lua_getfield(L, 1, "blend"); e.blend = check_blend(L, lua_gettop(L)); lua_pop(L, 1);
    static const char *const shapes[] = {"pixel", "disc", "glow", "streak", NULL};
    lua_getfield(L, 1, "shape"); e.shape = (dg_fx_shape)luaL_checkoption(L, lua_gettop(L), "pixel", shapes); lua_pop(L, 1);
    fx_emit(&e);
    return 0;
}

static int l_fxupdate(lua_State *L) { fx_update((float)luaL_optnumber(L, 1, 1)); return 0; }
static int l_fxdraw(lua_State *L) { fx_draw((float)luaL_optnumber(L, 1, 0), (float)luaL_optnumber(L, 2, 0)); return 0; }
static int l_fxcount(lua_State *L) { lua_pushinteger(L, fx_count()); return 1; }
static int l_fxclear(lua_State *L) { (void)L; fx_clear(); return 0; }

// --- API: Sound ----------------------------------------------------------------
// sfx.play{wave="sine|tri|square|saw|noise", freq=, freq2=, dur=, attack=, release=, vol=, duty=,
//          vib=, vibrate=, lowpass=, loop=bool} -> id
static int l_sfxplay(lua_State *L) {
    luaL_checktype(L, 1, LUA_TTABLE);
    static const char *const waves[] = {"sine", "tri", "square", "saw", "noise", NULL};
    dg_sound s;
    lua_getfield(L, 1, "wave"); s.wave = (dg_wave)luaL_checkoption(L, lua_gettop(L), "sine", waves); lua_pop(L, 1);
    s.freq = opt_num(L, 1, "freq", 440); s.freq2 = opt_num(L, 1, "freq2", 0);
    s.dur = opt_num(L, 1, "dur", 0.2f);
    s.attack = opt_num(L, 1, "attack", 0.005f); s.release = opt_num(L, 1, "release", 0.08f);
    s.vol = opt_num(L, 1, "vol", 0.3f); s.duty = opt_num(L, 1, "duty", 0.5f);
    s.vib_rate = opt_num(L, 1, "vibrate", 6); s.vib_depth = opt_num(L, 1, "vib", 0);
    s.lowpass = opt_num(L, 1, "lowpass", 0);
    lua_getfield(L, 1, "loop"); s.loop = lua_toboolean(L, -1); lua_pop(L, 1);
    lua_pushinteger(L, audio_play(&s));
    return 1;
}

static int l_sfxset(lua_State *L) {
    audio_set((int)luaL_checkinteger(L, 1), (float)luaL_optnumber(L, 2, -1), (float)luaL_optnumber(L, 3, -1));
    return 0;
}
static int l_sfxstop(lua_State *L) { audio_stop((int)luaL_checkinteger(L, 1)); return 0; }
static int l_sfxmaster(lua_State *L) { audio_master((float)luaL_checknumber(L, 1)); return 0; }

// dg.rumble(ms [, stärke 1..3])
static int l_rumble(lua_State *L) {
    dg_rumble((int)luaL_checkinteger(L, 1), (int)luaL_optinteger(L, 2, 2));
    return 0;
}

// gfx.textwidth(s [, stufe]) – Tintenbreite in logischen Pixeln; mit Stufe genau für diese Stufe (weiche Schrift
// proportional, Pixelschrift = Breite × Stufe)
static int l_textwidth(lua_State *L) {
    lua_pushinteger(L, gfx_text_width_s(luaL_checkstring(L, 1), (int)luaL_optinteger(L, 2, 1)));
    return 1;
}

// gfx.font("lang/<code>.font") – weiche Schrift laden (E3, dg_font.c; i18n.set ruft das für Spiele mit
// game.json "font": "smooth"). gfx.font(false|nil) zurück zur Pixelschrift. gfx.font() -> ist sie aktiv?
static int l_font(lua_State *L) {
    if (lua_gettop(L) == 0) { lua_pushboolean(L, dg_font_on()); return 1; }
    if (!lua_isstring(L, 1)) { dg_font_clear(); lua_pushboolean(L, 0); return 1; }
    const char *rel = lua_tostring(L, 1);
    if (!*rel || strstr(rel, "..") || rel[0] == '/' || rel[0] == '\\' || strchr(rel, ':'))
        return luaL_error(L, "gfx.font: Pfad relativ zum Spielordner erwartet");
    char path[800];
    snprintf(path, sizeof path, "%s/%s", G(L)->dir, rel);
    lua_pushboolean(L, dg_font_load(path));
    return 1;
}

// gfx.glyphs(hex) – Glyphen aus einem Sprachpaket (lang/<code>.lua, "glyphs") nachladen.
// Je Glyphe 22 Hexziffern: 6 Codepunkt, 1 Vorschub, 1 Breite, 14 für 7 Zeilen (Bit w-1-k = Spalte k).
// gfx.glyphs() ohne Argument leert die Tabelle. -> Anzahl übernommener Glyphen
static int hexval(int c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}
static int l_glyphs(lua_State *L) {
    if (lua_isnoneornil(L, 1)) { gfx_glyphs_clear(); lua_pushinteger(L, 0); return 1; }
    size_t n;
    const char *s = luaL_checklstring(L, 1, &n);
    if (n % 22) return luaL_error(L, "gfx.glyphs: je Glyphe 22 Hexziffern erwartet");
    int added = 0;
    for (size_t i = 0; i < n; i += 22) {
        int v[22];
        for (int k = 0; k < 22; k++)
            if ((v[k] = hexval((unsigned char)s[i + k])) < 0) return luaL_error(L, "gfx.glyphs: keine Hexziffer an Stelle %d", (int)(i + k + 1));
        uint32_t cp = 0;
        for (int k = 0; k < 6; k++) cp = cp << 4 | (uint32_t)v[k];
        uint8_t rows[7];
        for (int r = 0; r < 7; r++) rows[r] = (uint8_t)(v[8 + 2 * r] << 4 | v[9 + 2 * r]);
        if (gfx_glyph_add(cp, v[7], v[6], rows)) added++;
    }
    lua_pushinteger(L, added);
    return 1;
}

// gfx.size(name) -> w, h (0, 0 wenn das Bild fehlt). Liest bei ungeladenen Bildern nur den PNG-Kopf bzw. das
// Frame-Rechteck – ein großes Blatt wird dafür nicht dekodiert.
static int l_size(lua_State *L) {
    dg_game *g = G(L);
    int i = image_slot_of(L, luaL_checkstring(L, 1));
    dg_imgslot *s = imgreg_at(&g->images, i);
    int w = 0, h = 0;
    if (s->img.px) {
        w = s->img.w / img_k(&s->img); h = s->img.h / img_k(&s->img);
    } else if (s->sheet >= 0 && !s->missing) {
        w = s->rw; h = s->rh;
    } else if (!s->missing) {
        char path[640];
        image_path(g, s->name, path, sizeof path);
        if (!img_png_size(path, &w, &h)) {
            const dg_image *img = slot_image_q(g, i, true);
            w = img ? img->w / img_k(img) : 0;
            h = img ? img->h / img_k(img) : 0;
        }
    }
    lua_pushinteger(L, w);
    lua_pushinteger(L, h);
    return 2;
}

// gfx.tilemap(map, w, h, tile, camx, camy, names [, oy])
// map: String, ein Byte pro Kachel (0 = leer); names[id] = Bildname der Kachel. Zeichnet nur den sichtbaren Ausschnitt.
static int l_tilemap(lua_State *L) {
    size_t n;
    const unsigned char *map = (const unsigned char *)luaL_checklstring(L, 1, &n);
    int w = (int)luaL_checkinteger(L, 2), h = (int)luaL_checkinteger(L, 3), ts = (int)luaL_checkinteger(L, 4);
    int cx = check_int(L, 5), cy = check_int(L, 6);
    luaL_checktype(L, 7, LUA_TTABLE);
    int oy = (int)luaL_optinteger(L, 8, 0);
    if (ts <= 0 || (size_t)w * h > n) return luaL_error(L, "tilemap: Kartengröße passt nicht zum String");
    const dg_image *img[256] = {0};
    bool resolved[256] = {0};
    int tx0 = cx / ts, ty0 = cy / ts;
    if (cx < 0) tx0--;
    if (cy < 0) ty0--;
    const int lw = dg_w / dg_k, lh = dg_h / dg_k;  // logische Bildgröße
    for (int ty = ty0; ty <= ty0 + (lh - oy) / ts + 1; ty++) {
        if (ty < 0 || ty >= h) continue;
        for (int tx = tx0; tx <= tx0 + lw / ts + 1; tx++) {
            if (tx < 0 || tx >= w) continue;
            int id = map[ty * w + tx];
            if (!id) continue;
            if (!resolved[id]) {
                resolved[id] = true;
                lua_rawgeti(L, 7, id);
                if (lua_isstring(L, -1)) img[id] = get_image(L, lua_tostring(L, -1));
                lua_pop(L, 1);
            }
            if (img[id]) blit_logical(img[id], (tx * ts - cx) * dg_k, (ty * ts - cy + oy) * dg_k, 0, 0, false, 255, DG_BLEND_ALPHA, 1);
        }
    }
    return 0;
}

// gfx.otext(text, x, y [, farbe, umriss, skalierung]) – Schrift mit Umriss (UI)
static int l_otext(lua_State *L) {
    const char *s = luaL_checkstring(L, 1);
    int x = check_px(L, 2), y = check_px(L, 3), sc = (int)luaL_optinteger(L, 6, 1);
    uint32_t c = lua_isnoneornil(L, 4) ? 0xFFFFFF : check_color(L, 4), o = lua_isnoneornil(L, 5) ? 0x2A1030 : check_color(L, 5);
    bool own = text_layer_begin();
    gfx_text_outline_k(s, x, y, c, o, sc, dg_k);
    text_layer_end(own, s, x, y, sc, (sc + 4) * dg_k);
    return 0;
}

static int field_int(lua_State *L, int t, const char *k, int def) {
    int v = def;
    if (lua_getfield(L, t, k) != LUA_TNIL && lua_isnumber(L, -1)) {
        lua_Number n = lua_tonumber(L, -1);
        if (n == n && n > -1000000 && n < 1000000) v = (int)n;
    }
    lua_pop(L, 1);
    return v;
}

static int field_bool(lua_State *L, int t, const char *k, int def) {
    lua_getfield(L, t, k);
    int v = lua_isnil(L, -1) ? def : lua_toboolean(L, -1);
    lua_pop(L, 1);
    return v;
}

// gfx.ttext(text, x, y, {scale, color, color2, grad, outline, grow, shadow, shadow_on,
//          shadow_dx, shadow_dy, alpha, reveal, wave, phase, rainbow})
static int l_ttext(lua_State *L) {
    const char *s = luaL_checkstring(L, 1);
    dg_text_fx fx;
    memset(&fx, 0, sizeof fx);
    fx.scale = 1;
    fx.grow = 1;
    fx.ink = 0xFFFFFF;
    fx.ink2 = 0xFFFFFF;
    fx.outline = 0x2A1030;
    fx.shadow = 0x2A1030;
    fx.shadow_on = 1;
    fx.shy = 1;
    fx.alpha = 255;
    fx.reveal = -1;
    if (lua_istable(L, 4)) {
        fx.scale = field_int(L, 4, "scale", 1);
        fx.grow = field_int(L, 4, "grow", 1);
        fx.ink = opt_color(L, 4, "color", 0xFFFFFF);
        fx.ink2 = opt_color(L, 4, "color2", fx.ink);
        fx.outline = opt_color(L, 4, "outline", 0x2A1030);
        fx.shadow_on = field_bool(L, 4, "shadow_on", 1);
        fx.shadow = opt_color(L, 4, "shadow", fx.outline);
        fx.shx = field_int(L, 4, "shadow_dx", 0);
        fx.shy = field_int(L, 4, "shadow_dy", 1);
        fx.alpha = field_int(L, 4, "alpha", 255);
        fx.reveal = field_int(L, 4, "reveal", -1);
        fx.wave = field_int(L, 4, "wave", 0);
        fx.phase = field_int(L, 4, "phase", 0);
        fx.grad = field_int(L, 4, "grad", 0);
        fx.rainbow = field_bool(L, 4, "rainbow", 0);
    }
    if (dg_k > 1) {  // HD: dieselbe Schrift in doppelter Größe (Umriss, Schatten, Welle mit)
        fx.scale *= dg_k; fx.grow *= dg_k; fx.shx *= dg_k; fx.shy *= dg_k; fx.wave *= dg_k;
    }
    int x = check_px(L, 2), y = check_px(L, 3);
    bool own = fx.alpha >= 255 && text_layer_begin();   // halbtransparenter Text bleibt auf der GPU (Ebene mischt nicht)
    gfx_text_fx(s, x, y, &fx);
    if (own) {
        int pad = fx.scale + fx.grow + abs(fx.shx) + abs(fx.shy) + abs(fx.wave) + 4 * dg_k;
        text_layer_end(own, s, x, y, fx.scale / dg_k, pad);
    }
    return 0;
}

// --- API: Spielstand (eine kleine key=value-Datei pro Spiel) -------------------------------
static void save_path(dg_game *g, const char *game, char *out, size_t n) {
    if (game) snprintf(out, n, "%s/../%s/save.txt", g->dir, game);
    else snprintf(out, n, "%s/save.txt", g->dir);
}

static bool save_lookup(const char *path, const char *key, char *val, size_t n) {
    FILE *f = fopen(path, "r");
    if (!f) return false;
    char line[512];
    size_t kl = strlen(key);
    bool found = false;
    while (fgets(line, sizeof line, f)) {
        if (!strncmp(line, key, kl) && line[kl] == '=') {
            snprintf(val, n, "%s", line + kl + 1);
            val[strcspn(val, "\r\n")] = 0;
            found = true;
        }
    }
    fclose(f);
    return found;
}

static bool safe_key(const char *k) {
    if (!*k || strlen(k) > 48) return false;
    for (; *k; k++) if (!((*k >= 'a' && *k <= 'z') || (*k >= 'A' && *k <= 'Z') || (*k >= '0' && *k <= '9') || *k == '_')) return false;
    return true;
}

static int l_saveget(lua_State *L) {
    const char *k = luaL_checkstring(L, 1);
    char path[640], val[256];
    save_path(G(L), NULL, path, sizeof path);
    if (safe_key(k) && save_lookup(path, k, val, sizeof val)) lua_pushstring(L, val); else lua_pushnil(L);
    return 1;
}

static int l_saveset(lua_State *L) {
    const char *k = luaL_checkstring(L, 1);
    const char *v = luaL_tolstring(L, 2, NULL);
    if (!safe_key(k) || strchr(v, '\n') || strlen(v) > 200) return luaL_error(L, "save.set: ungültiger Schlüssel/Wert");
    char path[640], tmp[660];
    save_path(G(L), NULL, path, sizeof path);
    snprintf(tmp, sizeof tmp, "%s.tmp", path);
    FILE *in = fopen(path, "r"), *out = fopen(tmp, "w");
    if (!out) { if (in) fclose(in); return 0; }
    char line[512];
    size_t kl = strlen(k);
    if (in) {
        while (fgets(line, sizeof line, in))
            if (!(strncmp(line, k, kl) == 0 && line[kl] == '=')) {
                fputs(line, out);
                if (line[strlen(line) - 1] != '\n') fputc('\n', out);  // abgeschnittene Datei: sonst klebt der neue Wert an dieser Zeile
            }
        fclose(in);
    }
    fprintf(out, "%s=%s\n", k, v);
    fclose(out);
    remove(path);
    rename(tmp, path);  // atomar ersetzen
    return 0;
}

// --- API: Fortsetzen – Spielstand beim Verlassen (MENU, Beenden, Ausschalten) -------------------------------------
// Eine Datei <spiel>/resume.txt mit beliebigem Text (bis 1 MiB). Die Engine ruft beim Verlassen die globale Funktion
// suspend() auf; das Spiel schreibt dort seinen Stand (dg.lib("resume")) und liest ihn in init() wieder.
// Leere Datei = kein Stand (Löschen per Leerschreiben: der Browser spiegelt nur geschriebene Dateien).
#define RESUME_MAX (1024 * 1024)
static void resume_path(dg_game *g, const char *game, char *out, size_t n) {
    if (game) snprintf(out, n, "%s/../%s/resume.txt", g->dir, game);
    else snprintf(out, n, "%s/resume.txt", g->dir);
}

static bool resume_present(const char *path) {
    FILE *f = fopen(path, "rb");
    if (!f) return false;
    bool any = fgetc(f) != EOF;
    fclose(f);
    return any;
}

// save.resume_get() -> text | nil (nil auch, wenn dieser Start nicht fortsetzen soll, z. B. Level-Wahl oder Test)
static int l_resumeget(lua_State *L) {
    char path[640];
    resume_path(G(L), NULL, path, sizeof path);
    FILE *f = resume_mode >= 2 ? fopen(path, "rb") : NULL;
    if (!f) { lua_pushnil(L); return 1; }
    luaL_Buffer b;
    char *p = luaL_buffinitsize(L, &b, RESUME_MAX);
    size_t n = fread(p, 1, RESUME_MAX, f);
    fclose(f);
    luaL_pushresultsize(&b, n);
    if (n == 0) { lua_pop(L, 1); lua_pushnil(L); }
    return 1;
}

// save.resume_set(text) -> ok · save.resume_set(nil) löscht den Stand. false, wenn dieser Start nicht speichern darf.
static int l_resumeset(lua_State *L) {
    size_t n = 0;
    const char *text = lua_isnoneornil(L, 1) ? "" : luaL_checklstring(L, 1, &n);
    if (n > RESUME_MAX) return luaL_error(L, "save.resume_set: Stand zu groß (%d KiB, höchstens 1024)", (int)(n / 1024));
    if (resume_mode < 1) { lua_pushboolean(L, false); return 1; }
    char path[640], tmp[660];
    resume_path(G(L), NULL, path, sizeof path);
    if (n == 0 && !resume_present(path)) { lua_pushboolean(L, true); return 1; }  // nichts zu löschen, nichts schreiben
    snprintf(tmp, sizeof tmp, "%s.tmp", path);
    FILE *f = fopen(tmp, "wb");
    if (!f) { lua_pushboolean(L, false); return 1; }
    bool ok = fwrite(text, 1, n, f) == n;
    ok = (fclose(f) == 0) && ok;
    if (ok) { remove(path); ok = rename(tmp, path) == 0; }  // atomar ersetzen
    else remove(tmp);
    lua_pushboolean(L, ok);
    return 1;
}

// --- API: nur für die Systemoberfläche (Daybun-Shell) ---------------------------------------
static void require_system(lua_State *L) { if (!system_mode) luaL_error(L, "nur für die Systemoberfläche erlaubt"); }

static bool safe_level(const char *s) {  // Level-Namen wie im Editor: a–z, 0–9, _ und -, beginnt mit Buchstabe/Ziffer
    size_t n = strlen(s);
    if (n == 0 || n > 47 || *s == '-' || *s == '_') return false;
    for (; *s; s++) if (!((*s >= 'a' && *s <= 'z') || (*s >= '0' && *s <= '9') || *s == '_' || *s == '-')) return false;
    return true;
}

// dg.launch("stella") – startet nach dem Beenden dieses Spiel.
// dg.launch("mein_spiel", { cloud = true, level = "wolke" }) – Spiel aus dem Cloud-Ordner, optional direkt ein Level.
// Datei für launch.sh: Zeile 1 ID, Zeile 2 "cloud" oder "local", Zeile 3 optional "level=<name>".
static int l_launch(lua_State *L) {
    require_system(L);
    const char *id = luaL_checkstring(L, 1);
    if (!safe_key(id)) return luaL_error(L, "ungültige Spiel-ID");
    bool cloud = false;
    const char *level = NULL;
    if (lua_istable(L, 2)) {
        lua_getfield(L, 2, "cloud"); cloud = lua_toboolean(L, -1); lua_pop(L, 1);
        lua_getfield(L, 2, "level"); level = lua_tostring(L, -1); lua_pop(L, 1);  // String lebt in Tabelle 2 weiter
        if (level && !safe_level(level)) return luaL_error(L, "ungültiger Level-Name");
    }
    if (cloud && !cloud_dir[0]) return luaL_error(L, "kein Cloud-Ordner");
    FILE *f = fopen(next_file, "w");
    if (f) {
        fprintf(f, "%s\n%s\n", id, cloud ? "cloud" : "local");
        if (level) fprintf(f, "level=%s\n", level);
        fclose(f);
    }
    G(L)->quit = true;
    return 0;
}

// --- API: Cloud (nur Shell) ---------------------------------------------------------------------
// Der Sync-Dienst (platform/sync/dgsync.sh) spricht mit daybun.com und schreibt <cloud>/status und <cloud>/index.txt.
// Die Shell liest nur diese Dateien und legt Aufträge als Dateien ab – Lua selbst bekommt nie Netz oder Dateisystem.
static void cloud_push_file(lua_State *L, const char *name, size_t max) {
    char path[600];
    snprintf(path, sizeof path, "%s/%s", cloud_dir, name);
    FILE *f = fopen(path, "rb");
    if (!f) { lua_pushliteral(L, ""); return; }
    luaL_Buffer b;
    char *p = luaL_buffinitsize(L, &b, max);
    size_t n = fread(p, 1, max, f);
    fclose(f);
    luaL_pushresultsize(&b, n);
}

static bool cloud_write(const char *name, const char *text) {
    char path[600], tmp[620];
    snprintf(path, sizeof path, "%s/%s", cloud_dir, name);
    snprintf(tmp, sizeof tmp, "%s.tmp", path);
    FILE *f = fopen(tmp, "w");
    if (!f) return false;
    fputs(text, f);
    fclose(f);
    remove(path);
    return rename(tmp, path) == 0;
}

// --- Module: weitere Lua-Dateien des Spiels (dg.include / require) und Engine-Bibliotheken (dg.lib) ----------
// Ein Spiel darf aus mehreren Lua-Dateien bestehen und gemeinsamen Engine-Code nutzen (docs/ARCHITEKTUR.md §3.4).
// Sandbox bleibt dicht: nur Namen (keine Pfade) aus dem EIGENEN Spielordner, nur Quelltext ("t"), gleiche Umgebung,
// gleiche Instruktions-/Speichergrenzen; load/loadfile/dofile bleiben weg. Jedes Modul läuft genau einmal, der
// Rückgabewert wird zwischengespeichert (wie require). Zyklen und zu tiefe Verschachtelung brechen mit Fehler ab.
static const char mod_loading = 0;  // Platzhalter im Modul-Cache, solange ein Modul lädt (Zyklus-Erkennung)

// "src.enemies", "src/enemies" und "src/enemies.lua" -> Schlüssel "src/enemies". Erlaubt: a–z A–Z 0–9 _ -,
// Segmente durch '.' oder '/', höchstens MOD_SEGS Ebenen. Kein "..", kein führender Trenner, kein '\', ':' oder NUL,
// keine Windows-Gerätenamen (con, nul, com1 …: fopen würde sonst an der Konsole hängen).
static bool module_key(const char *s, size_t len, char *out, size_t cap) {
    if (len == 0 || strlen(s) != len) return false;  // leer oder NUL im Namen
    if (len > 4 && !memcmp(s + len - 4, ".lua", 4)) len -= 4;
    if (len >= cap) return false;
    size_t seg = 0, seg_start = 0;
    int segs = 1;
    for (size_t i = 0; i <= len; i++) {
        char c = i < len ? s[i] : '/';
        if (c == '.' || c == '/') {
            if (seg == 0 || (i < len && ++segs > MOD_SEGS)) return false;  // leeres Segment, "..", führender Trenner
            static const char *const dev[] = {"con", "prn", "aux", "nul", "com", "lpt", NULL};
            for (const char *const *d = dev; *d; d++) {
                size_t n = strlen(*d);
                bool numbered = n == 3 && (!strcmp(*d, "com") || !strcmp(*d, "lpt"));
                if (seg != n + numbered) continue;
                bool same = true;
                for (size_t k = 0; k < n; k++) if ((out[seg_start + k] | 0x20) != (*d)[k]) same = false;
                if (same && (!numbered || (out[seg_start + n] >= '0' && out[seg_start + n] <= '9'))) return false;
            }
            if (i < len) out[i] = '/';
            seg = 0;
            seg_start = i + 1;
            continue;
        }
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_' || c == '-')) return false;
        out[i] = c;
        seg++;
    }
    out[len] = 0;
    return true;
}

// Beim Verlassen von module_get (auch bei Fehlern, als to-be-closed-Wert): Ladestapel abbauen und einen
// liegengebliebenen Platzhalter entfernen, damit ein späteres pcall(dg.include, …) wieder laden kann.
static int module_guard_close(lua_State *L) {
    dg_game *g = G(L);
    if (g->mod_depth <= 0) return 0;
    const char *key = g->mod_stack[--g->mod_depth];
    lua_getfield(L, LUA_REGISTRYINDEX, "dg.modules");
    if (lua_getfield(L, -1, key) == LUA_TLIGHTUSERDATA && lua_touserdata(L, -1) == (void *)&mod_loading) {
        lua_pushnil(L);
        lua_setfield(L, -3, key);
    }
    lua_pop(L, 2);
    return 0;
}

// Liefert das Modul `key` aus dem Cache oder lädt es: lib = Engine-Bibliothek (eingebettet), sonst Datei im Spielordner.
static int module_get(lua_State *L, const char *fn, const char *key, const dg_lib_src *lib) {
    dg_game *g = G(L);
    char ckey[MOD_NAME + 8];
    snprintf(ckey, sizeof ckey, "%s%s", lib ? "dg.lib:" : "", key);   // ':' kommt in Spielnamen nicht vor
    lua_getfield(L, LUA_REGISTRYINDEX, "dg.modules");
    int cache = lua_gettop(L);
    int t = lua_getfield(L, cache, ckey);
    if (t == LUA_TLIGHTUSERDATA && lua_touserdata(L, -1) == (void *)&mod_loading) {
        luaL_Buffer b;   // Zyklus: Kette für die Fehlermeldung
        luaL_buffinit(L, &b);
        for (int i = 0; i < g->mod_depth; i++) { luaL_addstring(&b, g->mod_stack[i]); luaL_addstring(&b, " -> "); }
        luaL_addstring(&b, ckey);
        luaL_pushresult(&b);
        return luaL_error(L, "%s: zyklisches Laden (%s)", fn, lua_tostring(L, -1));
    }
    if (t != LUA_TNIL) return 1;
    lua_pop(L, 1);
    if (g->mod_depth >= MOD_DEPTH) return luaL_error(L, "%s(\"%s\"): mehr als %d Module ineinander", fn, key, MOD_DEPTH);
    if (!lib) {  // Datei für das Neuladen merken (auch wenn sie gleich mit einem Fehler abbricht)
        int i = 0;
        while (i < g->n_mods && strcmp(g->mods[i], key)) i++;
        if (i == g->n_mods) {
            if (g->n_mods >= MOD_MAX) return luaL_error(L, "%s: mehr als %d Lua-Dateien", fn, MOD_MAX);
            snprintf(g->mods[g->n_mods++], MOD_NAME, "%s", key);
        }
    }
    // Laden: Platzhalter setzen, Wächter (to-be-closed) räumt bei Fehlern auf
    lua_pushlightuserdata(L, (void *)&mod_loading);
    lua_setfield(L, cache, ckey);
    lua_newuserdatauv(L, 0, 0);
    luaL_setmetatable(L, "dg.modguard");
    int guard = lua_gettop(L);
    snprintf(g->mod_stack[g->mod_depth++], sizeof g->mod_stack[0], "%s", ckey);
    lua_toclose(L, guard);
    int st;
    if (lib) {
        char chunk[MOD_NAME + 24];
        snprintf(chunk, sizeof chunk, "=engine/lib/%s.lua", lib->name);
        st = luaL_loadbufferx(L, lib->src, lib->len, chunk, "t");
    } else {
        char path[640];
        snprintf(path, sizeof path, "%s/%s.lua", g->dir, key);
        st = luaL_loadfilex(L, path, "t");   // nur Quelltext, niemals Bytecode
        if (st == LUA_ERRFILE) return luaL_error(L, "%s(\"%s\"): %s.lua fehlt im Spielordner", fn, key, key);
    }
    if (st != LUA_OK) return lua_error(L);
    lua_call(L, 0, 1);   // gleiche Umgebung (_ENV = Globale des Spiels), gleiche Grenzen
    if (lua_isnil(L, -1)) { lua_pop(L, 1); lua_pushboolean(L, 1); }   // wie require: nil -> true
    lua_pushvalue(L, -1);
    lua_setfield(L, cache, ckey);
    lua_closeslot(L, guard);
    return 1;
}

// dg.include("src/enemies") -> Rückgabewert von <spiel>/src/enemies.lua (einmal ausgeführt, danach aus dem Cache).
// Auch als require("src.enemies"). Name: Segmente aus a–z A–Z 0–9 _ - , getrennt durch '.' oder '/'; nur der eigene Spielordner.
static int l_include(lua_State *L) {
    size_t len;
    const char *name = luaL_checklstring(L, 1, &len);
    char key[MOD_NAME];
    if (!module_key(name, len, key, sizeof key))
        return luaL_error(L, "dg.include: ungültiger Modulname (erlaubt: \"src/gegner\" oder \"src.gegner\", ohne .. und Laufwerk)");
    if (!strcmp(key, "main")) return luaL_error(L, "dg.include: main.lua lädt die Engine selbst");
    lua_settop(L, 1);
    return module_get(L, "dg.include", key, NULL);
}

// dg.lib("juice") oder dg.lib("juice", 1) -> gemeinsame Engine-Bibliothek aus engine/lib/juice.lua (eingebettet).
// Die Zahl ist die mindestens nötige Version der Bibliothek; ist die Engine älter, gibt es einen klaren Fehler.
static int l_lib(lua_State *L) {
    size_t len;
    const char *name = luaL_checklstring(L, 1, &len);
    lua_Integer need = luaL_optinteger(L, 2, 0);
    const dg_lib_src *lib = NULL;
    for (const dg_lib_src *l = dg_libs; l->name; l++) if (strlen(l->name) == len && !strcmp(l->name, name)) lib = l;
    if (!lib) return luaL_error(L, "dg.lib: keine Engine-Bibliothek \"%s\" (siehe engine/lib/)", name);
    if (need > lib->version)
        return luaL_error(L, "dg.lib(\"%s\", %d): diese Engine hat nur Version %d", lib->name, (int)need, lib->version);
    lua_settop(L, 2);
    return module_get(L, "dg.lib", lib->name, lib);
}

// dg.cloud() -> status, index (Texte mit Zeilen "art<TAB>feld…") oder nil, wenn es keinen Cloud-Ordner gibt
static int l_cloud(lua_State *L) {
    require_system(L);
    if (!cloud_dir[0]) { lua_pushnil(L); return 1; }
    cloud_push_file(L, "status", 4096);
    cloud_push_file(L, "index.txt", 128 * 1024);
    cloud_push_file(L, "rating.pending", 2048);
    return 3;
}

// dg.cloud_pair("ABC-DEF") – Connect-Key an den Sync-Dienst übergeben (der koppelt das Gerät mit dem Konto)
static int l_cloudpair(lua_State *L) {
    require_system(L);
    const char *key = luaL_checkstring(L, 1);
    size_t n = strlen(key);
    if (n < 4 || n > 16) return luaL_error(L, "ungültiger Key");
    for (const char *c = key; *c; c++)
        if (!((*c >= 'A' && *c <= 'Z') || (*c >= 'a' && *c <= 'z') || (*c >= '0' && *c <= '9') || *c == '-')) return luaL_error(L, "ungültiger Key");
    if (!cloud_dir[0]) return luaL_error(L, "kein Cloud-Ordner");
    char text[32];
    snprintf(text, sizeof text, "%s\n", key);
    lua_pushboolean(L, cloud_write("pair.req", text));
    return 1;
}

// dg.cloud_forget() – Gerät vom Konto trennen (der Sync-Dienst meldet es ab und löscht die Cloud-Spiele)
// Queue a rating durably before allowing another community session (system shell only).
// score 0 = skipped: the session still counts, without a rating, and the question does not return.
static int l_cloudrate(lua_State *L) {
    require_system(L);
    int score = (int)luaL_checkinteger(L, 1);
    if (!cloud_dir[0] || score < 0 || score > 5) return luaL_error(L, "ungueltige Bewertung");
    char path[600], session[97], publication[25], title[256];
    int seconds = 0;
    snprintf(path, sizeof path, "%s/rating.pending", cloud_dir);
    FILE *f = fopen(path, "r");
    if (!f) { lua_pushboolean(L, false); return 1; }
    int n = fscanf(f, "%96s\n%24s\n%d\n%255[^\n]", session, publication, &seconds, title);
    fclose(f);
    if (n < 3 || !safe_key(session) || !safe_key(publication) || strlen(publication) != 24 || seconds < 0 || seconds > 86400)
        return luaL_error(L, "ungueltige Spielsitzung");
    char name[128], body[256];
    snprintf(name, sizeof name, "outbox/%s.req", session);
    snprintf(body, sizeof body, "session=%s&publication=%s&seconds=%d&score=%d", session, publication, seconds, score);
    bool ok = cloud_write(name, body);
    if (ok) remove(path);
    lua_pushboolean(L, ok);
    return 1;
}

static int l_cloudforget(lua_State *L) {
    require_system(L);
    if (!cloud_dir[0]) return luaL_error(L, "kein Cloud-Ordner");
    lua_pushboolean(L, cloud_write("unpair.req", "1\n"));
    return 1;
}

static int l_quit(lua_State *L) { G(L)->quit = true; return 0; }

static int l_date(lua_State *L) {  // Read-only local date, also available to daily-challenge games.
    time_t t = time(NULL);
    struct tm *tm = localtime(&t);
    char buf[16];
    strftime(buf, sizeof buf, "%Y-%m-%d", tm);
    lua_pushstring(L, buf);
    lua_pushinteger(L, (lua_Integer)(t / 86400));  // Tag-Nummer für die Rotation
    return 2;
}

static int l_saveof(lua_State *L) {  // dg.save_of("stella", "best")
    require_system(L);
    const char *id = luaL_checkstring(L, 1), *k = luaL_checkstring(L, 2);
    char path[640], val[256];
    if (safe_key(id) && safe_key(k)) {
        save_path(G(L), id, path, sizeof path);
        if (save_lookup(path, k, val, sizeof val)) { lua_pushstring(L, val); return 1; }
    }
    lua_pushnil(L);
    return 1;
}

static int l_resumeof(lua_State *L) {  // dg.resume_of("knuddel") -> true, wenn das Spiel einen Fortsetzungsstand hat
    require_system(L);
    const char *id = luaL_checkstring(L, 1);
    char path[640];
    if (!safe_key(id)) { lua_pushboolean(L, false); return 1; }
    resume_path(G(L), id, path, sizeof path);
    lua_pushboolean(L, resume_present(path));
    return 1;
}

// --- API: Plattform --------------------------------------------------------------
static int l_log(lua_State *L) {
    int n = lua_gettop(L);  // vor luaL_buffinit zählen: der Puffer belegt in 5.4 einen Stack-Platz
    luaL_Buffer b;
    luaL_buffinit(L, &b);
    for (int i = 1; i <= n; i++) {
        if (i > 1) luaL_addchar(&b, ' ');
        luaL_tolstring(L, i, NULL);
        luaL_addvalue(&b);
    }
    luaL_pushresult(&b);
    dg_log("[lua] %s", lua_tostring(L, -1));
    return 0;
}

// dg.clock(): Millisekunden, nur zum Messen (Profiling) – Spiellogik darf nie davon abhängen
static int l_clock(lua_State *L) { lua_pushnumber(L, dg_time_ms()); return 1; }

// dg.noise(seed, t) -> -1..1: glattes 1D-Wertrauschen (kosmetisch: Screenshake, Flackern). Eigener Hash statt
// math.random, damit Replays der Spiellogik unberührt bleiben. Ganzzahlige t sind Gitterpunkte.
static float noise_hash(uint32_t seed, int32_t i) {
    uint32_t h = seed * 0x9E3779B1u ^ (uint32_t)i * 0x85EBCA77u;
    h ^= h >> 15; h *= 0x2C1B3C6Du; h ^= h >> 12; h *= 0x297A2D39u; h ^= h >> 15;
    return (float)(h >> 8) * (2.0f / 16777215.0f) - 1.0f;
}
static int l_noise(lua_State *L) {
    uint32_t seed = (uint32_t)luaL_checkinteger(L, 1);
    double t = luaL_checknumber(L, 2);
    if (!(t > -1e9 && t < 1e9)) t = 0;
    double fl = floor(t);
    float f = (float)(t - fl), u = f * f * (3 - 2 * f), a = noise_hash(seed, (int32_t)fl), b = noise_hash(seed, (int32_t)fl + 1);
    lua_pushnumber(L, a + (b - a) * u);
    return 1;
}

static int l_stats(lua_State *L) {
    const dg_stats *st = G(L)->st;
    lua_pushnumber(L, st ? st->fps : 0);
    lua_pushnumber(L, st ? st->work_ms : 0);
    lua_pushnumber(L, st ? st->work_max : 0);
    return 3;
}

// gfx.screen() -> w, h; gfx.screen(w, h): Auflösung wählen – 320×240 (Standard) oder 640×480 (nativ, Miyoo Mini Plus).
// Am besten einmal beim Laden von main.lua (vor init) aufrufen; game.json "screen" dokumentiert sie für Werkzeuge.
static int l_screen(lua_State *L) {
    if (!lua_isnoneornil(L, 1)) {
        int w = (int)luaL_checkinteger(L, 1), h = (int)luaL_checkinteger(L, 2);
        if (gfx_in_lores()) return luaL_error(L, "gfx.screen: nicht innerhalb von gfx.lores()");
        if (!gfx_set_screen(w, h)) return luaL_error(L, "gfx.screen: nur %dx%d oder %dx%d", DG_LW, DG_LH, DG_MAXW, DG_MAXH);
    }
    lua_pushinteger(L, dg_w / dg_k);  // logisch (HD-Modus: 320×240 bei 640×480 Bildpixeln)
    lua_pushinteger(L, dg_h / dg_k);
    return 2;
}

// gfx.lores(fn [, x, y, w, h]): fn zeichnet in Grundauflösung 320×240 (Bereich in diesen Pixeln, Standard: alles) –
// für vox/ray/blk/m7/road/tmap/g3d/sky/post in Spielen mit nativer Auflösung. Danach wird der Bereich 2× vergrößert.
// In 320×240-Spielen ruft es fn einfach auf.
static int l_lores(lua_State *L) {
    luaL_checktype(L, 1, LUA_TFUNCTION);
    if (gfx_in_lores()) return luaL_error(L, "gfx.lores: nicht verschachteln");
    int x = (int)luaL_optinteger(L, 2, 0), y = (int)luaL_optinteger(L, 3, 0);
    int w = (int)luaL_optinteger(L, 4, DG_LW - x), h = (int)luaL_optinteger(L, 5, DG_LH - y);
    gfx_lores_begin(x, y, w, h);
    lua_pushvalue(L, 1);
    int st = lua_pcall(L, 0, 0, 0);
    gfx_lores_end();
    if (st != LUA_OK) return lua_error(L);
    return 0;
}

// gfx.unload(name | "prefix*") -> Anzahl: Pixel freigeben (z. B. Hintergründe beim Raumwechsel); beim nächsten
// Zeichnen wird das Bild wieder geladen. Der Name eines Sprite-Blatts gibt auch alle seine Frames frei.
static int l_unload(lua_State *L) {
    dg_game *g = G(L);
    size_t n;
    const char *name = luaL_checklstring(L, 1, &n);
    bool prefix = n > 0 && name[n - 1] == '*';
    int cnt = 0;
    for (int i = 0; i < g->images.n; i++) {
        dg_imgslot *sl = imgreg_at(&g->images, i);
        if (!(prefix ? strncmp(sl->name, name, n - 1) == 0 : strcmp(sl->name, name) == 0)) continue;
        if (sl->img.px) { gfx_free_image(&sl->img); cnt++; }
        for (int f = sl->first; f >= 0;) {  // Blatt: seine Frames
            dg_imgslot *fr = imgreg_at(&g->images, f);
            if (fr->img.px) { gfx_free_image(&fr->img); cnt++; }
            f = fr->next;
        }
    }
    lua_pushinteger(L, cnt);
    return 1;
}

// gfx.frame(blatt, x, y, w, h [, name]) -> name: Rechteck eines Sprite-Blatts (art/<blatt>.png) als eigenes Bild
// anmelden. Ohne name heißt es "<blatt>@x,y,w,h". Der Name gilt danach überall, wo ein Bildname gilt (gfx.spr,
// gfx.size, gfx.pivot, gfx.tilemap, Texturen der 3D-Module). Geladen wird erst beim Zeichnen: dann das Blatt einmal,
// alle seine angemeldeten Frames werden herausgeschnitten und das Blatt wieder freigegeben.
static int l_frame(lua_State *L) {
    const char *sheet = luaL_checkstring(L, 1);
    int x = check_int(L, 2), y = check_int(L, 3), w = check_int(L, 4), h = check_int(L, 5);
    char autoname[DG_IMG_NAME + 48];
    const char *name;
    if (lua_isnoneornil(L, 6)) {
        snprintf(autoname, sizeof autoname, "%s@%d,%d,%d,%d", sheet, x, y, w, h);
        if (strlen(autoname) >= DG_IMG_NAME) return luaL_error(L, "gfx.frame: Blattname '%s' zu lang für einen Frame-Namen", sheet);
        name = autoname;
    } else {
        name = luaL_checkstring(L, 6);
        if (!safe_name(name) || strlen(name) >= DG_IMG_NAME) return luaL_error(L, "gfx.frame: ungültiger Bildname '%s'", name);
    }
    int si = sheet_slot(L, sheet, "gfx.frame");
    frame_define(L, name, si, x, y, w, h, "gfx.frame");
    lua_pushstring(L, name);
    return 1;
}

// gfx.images() -> Namen, geladen, Bytes: Bildverwaltung des Spiels (angemeldete Namen inkl. Blätter und Frames,
// davon gerade im Speicher, deren Pixelspeicher). Für Speicherbudgets (Miyoo Mini Plus: ~50 MB frei).
static int l_images(lua_State *L) {
    dg_game *g = G(L);
    int loaded = 0;
    size_t bytes = imgreg_bytes(&g->images, &loaded);
    lua_pushinteger(L, g->images.n);
    lua_pushinteger(L, loaded);
    lua_pushinteger(L, (lua_Integer)bytes);
    return 3;
}

// gfx.gpu2d([an]) -> aktiv? – GPU-2D-Renderpfad (dg_g2d.h) ein-/ausschalten. Besser über game.json "render": {"gpu2d": true}:
// dann sind auch Module, deren Funktionen sich das Spiel beim Laden in lokale Variablen merkt, schon eingepackt.
// gfx.preload(name, …) -> Anzahl geladener Bilder: Bilder jetzt laden (PNG dekodieren) und mit GPU-2D auch hochladen – für
// Bilder, die erst später im Spiel erscheinen (Weltwechsel). Lineare Filterung für @2x-Bilder wie die Hintergründe von tmap.
static int l_preload(lua_State *L) {
    int n = 0;
    for (int i = 1; i <= lua_gettop(L); i++) {
        if (!lua_isstring(L, i)) continue;
        const dg_image *img = get_image(L, lua_tostring(L, i));
        if (!img) continue;
        n++;
        if (g2d_enabled()) g2d_warm(img, img_k(img) > 1);
    }
    lua_pushinteger(L, n);
    return 1;
}

static int l_gpu2d(lua_State *L) {
    if (!lua_isnoneornil(L, 1) && g2d_enable(lua_toboolean(L, 1))) g2d_lua_wrap(L);
    lua_pushboolean(L, g2d_enabled());
    return 1;
}

static const luaL_Reg gfx_api[] = {
    {"clear", l_clear}, {"rect", l_rect}, {"spr", l_spr}, {"glow", l_glow}, {"lights", l_lights},
    {"text", l_text}, {"textwidth", l_textwidth}, {"size", l_size}, {"bigtext", l_textscaled},
    {"pset", l_pset}, {"line", l_line}, {"circ", l_circ}, {"circfill", l_circfill}, {"poly", l_poly},
    {"orb", l_orb}, {"tilemap", l_tilemap}, {"otext", l_otext}, {"ttext", l_ttext}, {"pivot", l_pivot},
    {"glyphs", l_glyphs}, {"screen", l_screen}, {"lores", l_lores}, {"unload", l_unload},
    {"frame", l_frame}, {"images", l_images}, {"font", l_font}, {"gpu2d", l_gpu2d}, {"preload", l_preload}, {NULL, NULL},
};
static const luaL_Reg anim_api[] = {{"data", l_animdata}, {NULL, NULL}};  // Rest: dg_anim.lua
static const luaL_Reg level_api[] = {{"data", l_leveldata}, {"index", l_levelindex}, {"rle", l_levelrle}, {NULL, NULL}};  // Rest: dg_level.lua
static const luaL_Reg theme_api[] = {{"data", l_themedata}, {NULL, NULL}};  // Rest: dg_level.lua
static const luaL_Reg i18n_api[] = {{"data", l_i18ndata}, {NULL, NULL}};     // Rest: dg_i18n.lua
static const luaL_Reg save_api[] = {{"get", l_saveget}, {"set", l_saveset}, {"resume_get", l_resumeget}, {"resume_set", l_resumeset}, {NULL, NULL}};
static const luaL_Reg dg_api[] = {{"log", l_log},     {"stats", l_stats}, {"rumble", l_rumble}, {"clock", l_clock}, {"aim", l_aim},
                                   {"launch", l_launch}, {"quit", l_quit},   {"date", l_date},     {"save_of", l_saveof}, {"resume_of", l_resumeof},
                                   {"noise", l_noise},   {"cloud", l_cloud}, {"cloud_pair", l_cloudpair},
                                   {"cloud_rate", l_cloudrate}, {"cloud_forget", l_cloudforget}, {"include", l_include}, {"lib", l_lib}, {NULL, NULL}};
static const luaL_Reg fx_api[] = {
    {"burst", l_burst}, {"update", l_fxupdate}, {"draw", l_fxdraw}, {"count", l_fxcount}, {"clear", l_fxclear}, {NULL, NULL},
};
static const luaL_Reg sfx_api[] = {
    {"play", l_sfxplay}, {"set", l_sfxset}, {"stop", l_sfxstop}, {"master", l_sfxmaster}, {NULL, NULL},
};

// --- API: Höhen-Zellen-Raycaster (dg_ray.c) -----------------------------------------------------------
// Zellkoordinaten sind 0-basiert; Weltkoordinaten in Zellen (Zelle (i,j) = [i,i+1)×[j,j+1)), z nach oben.
static const char *const RAY_LAYER_NAMES[] = {"wall", "floor", "ceil", "light", "fh", "ch", "side", "slablo", "slabhi",
                                              "slabtex", "ramp", "liquid", "liquidtex", NULL};
static ray_layer ray_check_layer(lua_State *L, int i) { return (ray_layer)luaL_checkoption(L, i, NULL, RAY_LAYER_NAMES); }

// ray.map(w, h, wände [, böden, decken, licht [, {fh=, ch=, side=, slablo=, slabhi=, slabtex=, ramp=, liquid=, liquidtex=}]])
// Strings, ein Byte pro Zelle, zeilenweise (Höhen-Bytes vorzeichenbehaftet: z = (int8) b / 16)
static int l_raymap(lua_State *L) {
    if (!ray_map((int)luaL_checkinteger(L, 1), (int)luaL_checkinteger(L, 2))) return luaL_error(L, "ray.map: ungültige Größe");
    for (int l = 0; l < 4; l++) {
        size_t n;
        const char *s = lua_type(L, 3 + l) == LUA_TSTRING ? lua_tolstring(L, 3 + l, &n) : NULL;
        if (s) ray_fill_layer((ray_layer)l, (const uint8_t *)s, n);
    }
    if (lua_istable(L, 7))
        for (int l = 4; l < RAY_LAYERS; l++) {
            lua_getfield(L, 7, RAY_LAYER_NAMES[l]);
            size_t n;
            const char *s = lua_type(L, -1) == LUA_TSTRING ? lua_tolstring(L, -1, &n) : NULL;
            if (s) ray_fill_layer((ray_layer)l, (const uint8_t *)s, n);
            lua_pop(L, 1);
        }
    return 0;
}

// ray.textures{ [1] = "wand_bild", ... } – IDs 1..255 für Wände/Böden/Decken
static int l_raytextures(lua_State *L) {
    luaL_checktype(L, 1, LUA_TTABLE);
    lua_pushnil(L);
    while (lua_next(L, 1)) {
        if (lua_isinteger(L, -2) && lua_type(L, -1) == LUA_TSTRING)
            ray_set_texture((int)lua_tointeger(L, -2), get_image(L, lua_tostring(L, -1)));
        lua_pop(L, 1);
    }
    return 0;
}

static int l_rayset(lua_State *L) {  // ray.set(x, y, "wall|floor|ceil|light|fh|ch|side|slablo|slabhi|slabtex|ramp", wert)
    ray_set((int)luaL_checkinteger(L, 1), (int)luaL_checkinteger(L, 2), ray_check_layer(L, 3), (int)luaL_checkinteger(L, 4));
    return 0;
}

static int l_rayget(lua_State *L) {
    lua_pushinteger(L, ray_get((int)luaL_checkinteger(L, 1), (int)luaL_checkinteger(L, 2), ray_check_layer(L, 3)));
    return 1;
}

// ray.z(x, y, "floor|ceil|slablo|slabhi|rise" [, z]) – Höhe stufenlos lesen/setzen (Lifte, Fallen). nil = Standard/keine
static int l_rayz(lua_State *L) {
    static const char *const kinds[] = {"floor", "ceil", "slablo", "slabhi", "rise", "liquid", NULL};
    int x = (int)luaL_checkinteger(L, 1), y = (int)luaL_checkinteger(L, 2);
    ray_zkind k = (ray_zkind)luaL_checkoption(L, 3, NULL, kinds);
    if (lua_gettop(L) >= 4) {
        ray_set_z(x, y, k, lua_isnil(L, 4) ? NAN : (float)luaL_checknumber(L, 4));
        return 0;
    }
    float z = ray_get_z(x, y, k);
    if (z == z) lua_pushnumber(L, z); else lua_pushnil(L);
    return 1;
}

// ray.defaults{wallh=, roof=} – Standardhöhen auch vor dem ersten ray.render (Kollision, Lichtkarte)
static int l_raydefaults(lua_State *L) {
    luaL_checktype(L, 1, LUA_TTABLE);
    ray_defaults(opt_num(L, 1, "wallh", 1), opt_num(L, 1, "roof", 0));
    return 0;
}

// ray.door(x, y, offen 0..1 [, "side"|"up"|"none"]) – Wandtextur der Zelle ist das Türblatt
static int l_raydoor(lua_State *L) {
    static const char *const modes[] = {"none", "side", "up", NULL};
    int x = (int)luaL_checkinteger(L, 1), y = (int)luaL_checkinteger(L, 2);
    float open = (float)luaL_checknumber(L, 3);
    int m = luaL_checkoption(L, 4, "side", modes);
    ray_door(x, y, open, (ray_door_mode)m);
    return 0;
}

static int l_raydooropen(lua_State *L) {  // -> 0..1 oder nil
    float o = ray_door_open((int)luaL_checkinteger(L, 1), (int)luaL_checkinteger(L, 2));
    if (o < 0) lua_pushnil(L); else lua_pushnumber(L, o);
    return 1;
}

static int l_raysolid(lua_State *L) {
    lua_pushboolean(L, ray_solid((float)luaL_checknumber(L, 1), (float)luaL_checknumber(L, 2)));
    return 1;
}

// ray.cast(x, y, winkel [, maxdist]) -> entfernung, zelle_x, zelle_y, wand_id (0 = nichts getroffen) – 2D, nur Wände/Türen
static int l_raycast(lua_State *L) {
    int cx, cy, id;
    float d = ray_cast((float)luaL_checknumber(L, 1), (float)luaL_checknumber(L, 2), (float)luaL_checknumber(L, 3),
                       (float)luaL_optnumber(L, 4, 64), &cx, &cy, &id);
    lua_pushnumber(L, d); lua_pushinteger(L, cx); lua_pushinteger(L, cy); lua_pushinteger(L, id);
    return 4;
}

static const char *const RAY_WHAT[] = {"wall", "floor", "ceil"};
static const char *const RAY_PART[] = {"floor", "slab", "ceil", "wall", "door", "liquid"};
int ray_push_hit3(lua_State *L, const ray_hit3 *h) {
    lua_createtable(L, 0, 16);
    lua_pushnumber(L, h->t); lua_setfield(L, -2, "t");
    lua_pushnumber(L, h->x); lua_setfield(L, -2, "x");
    lua_pushnumber(L, h->y); lua_setfield(L, -2, "y");
    lua_pushnumber(L, h->z); lua_setfield(L, -2, "z");
    lua_pushinteger(L, h->cx); lua_setfield(L, -2, "cx");
    lua_pushinteger(L, h->cy); lua_setfield(L, -2, "cy");
    lua_pushstring(L, RAY_WHAT[h->what < 0 || h->what > 2 ? 0 : h->what]); lua_setfield(L, -2, "what");
    lua_pushstring(L, RAY_PART[h->part < 0 || h->part > 5 ? 0 : h->part]); lua_setfield(L, -2, "part");
    lua_pushinteger(L, h->side); lua_setfield(L, -2, "side");
    lua_pushnumber(L, h->u); lua_setfield(L, -2, "u");
    lua_pushnumber(L, h->v); lua_setfield(L, -2, "v");
    lua_pushnumber(L, h->nx); lua_setfield(L, -2, "nx");
    lua_pushnumber(L, h->ny); lua_setfield(L, -2, "ny");
    lua_pushnumber(L, h->nz); lua_setfield(L, -2, "nz");
    return 1;
}

// ray.trace(x, y, z, dx, dy, dz [, maxt [, "noceil"]]) -> Treffer {t, x, y, z, cx, cy, what, part, side, u, v, nx, ny, nz} oder nil
// Punkt = o + t·d, t in [0, maxt] (Standard 1: genau bis zum Endpunkt o + d)
static int l_raytrace(lua_State *L) {
    ray_hit3 h;
    float a[6];
    for (int i = 0; i < 6; i++) a[i] = (float)luaL_checknumber(L, i + 1);
    int flags = lua_type(L, 8) == LUA_TSTRING && !strcmp(lua_tostring(L, 8), "noceil") ? RAY_TRACE_NOCEIL : 0;
    if (!ray_trace_ex(a[0], a[1], a[2], a[3], a[4], a[5], (float)luaL_optnumber(L, 7, 1), flags, &h)) { lua_pushnil(L); return 1; }
    return ray_push_hit3(L, &h);
}

// ray.move(x, y, z, dx, dy [, {r=0.22, h=0.6, step=0.3}]) -> x, y, boden, decke, blockiert_x, blockiert_y
static int l_raymove(lua_State *L) {
    float x = (float)luaL_checknumber(L, 1), y = (float)luaL_checknumber(L, 2), z = (float)luaL_checknumber(L, 3);
    float dx = (float)luaL_checknumber(L, 4), dy = (float)luaL_checknumber(L, 5);
    float r = 0.22f, h = 0.6f, step = 0.3f;
    if (lua_istable(L, 6)) { r = opt_num(L, 6, "r", r); h = opt_num(L, 6, "h", h); step = opt_num(L, 6, "step", step); }
    float g, c;
    int b = ray_move(&x, &y, z, dx, dy, r, h, step, &g, &c);
    lua_pushnumber(L, x); lua_pushnumber(L, y); lua_pushnumber(L, g);
    lua_pushnumber(L, c < 1e30f ? c : 1e9);
    lua_pushboolean(L, b & 1); lua_pushboolean(L, b & 2);
    return 6;
}

// ray.gap(x, y, z [, step]) -> boden, decke des Luftraums, in dem z steht (nil = Wand)
static int l_raygap(lua_State *L) {
    float lo, hi;
    if (!ray_gap((float)luaL_checknumber(L, 1), (float)luaL_checknumber(L, 2), (float)luaL_checknumber(L, 3),
                 (float)luaL_optnumber(L, 4, 0), &lo, &hi)) { lua_pushnil(L); return 1; }
    lua_pushnumber(L, lo);
    lua_pushnumber(L, hi < 1e30f ? hi : 1e9);
    return 2;
}

// ray.gaps(x, y) -> {lo1, hi1, lo2, hi2, …} alle Lufträume am Punkt (Wege über mehrere Ebenen), {} = Wand
static int l_raygaps(lua_State *L) {
    float lo[4], hi[4];
    int n = ray_gaps((float)luaL_checknumber(L, 1), (float)luaL_checknumber(L, 2), lo, hi);
    lua_createtable(L, 2 * n, 0);
    for (int i = 0; i < n; i++) {
        lua_pushnumber(L, lo[i]); lua_rawseti(L, -2, 2 * i + 1);
        lua_pushnumber(L, hi[i] < 1e30f ? hi[i] : 1e9); lua_rawseti(L, -2, 2 * i + 2);
    }
    return 1;
}

static int l_rayfloor(lua_State *L) {  // ray.floor(x, y) -> Höhe der Bodenoberfläche (mit Rampe)
    lua_pushnumber(L, ray_floor_at((float)luaL_checknumber(L, 1), (float)luaL_checknumber(L, 2)));
    return 1;
}

// ray.light(x, y, z, radius, farbe [, stärke [, statisch]]) – Punktlicht: dynamisch nur für das nächste Bild,
// statisch (true) dauerhaft in der Lichtkarte mit Schatten (bis ray.lightclear/ray.map)
static int l_raylight(lua_State *L) {
    float x = (float)luaL_checknumber(L, 1), y = (float)luaL_checknumber(L, 2), z = (float)luaL_checknumber(L, 3);
    float r = (float)luaL_checknumber(L, 4);
    uint32_t col = (uint32_t)luaL_checkinteger(L, 5);
    float s = (float)luaL_optnumber(L, 6, 1);
    if (lua_toboolean(L, 7)) ray_light_static(x, y, z, r, col, s);
    else ray_light_add(x, y, z, r, col, s);
    return 0;
}
static int l_raylightclear(lua_State *L) { (void)L; ray_light_clear(); return 0; }
static int l_raylightbake(lua_State *L) { ray_light_bake((int)luaL_optinteger(L, 1, 56)); return 0; }
static int l_raylightat(lua_State *L) {   // ray.lightat(x, y, z) -> 0xRRGGBB (128 = neutral)
    lua_pushinteger(L, ray_light_at((float)luaL_checknumber(L, 1), (float)luaL_checknumber(L, 2), (float)luaL_checknumber(L, 3)));
    return 1;
}

// ray.sprite(name, x, y [, {z=, scale=, flip=, alpha=, blend="add", light=, bright=}]) – bis ray.render/ray.flush
static int l_raysprite(lua_State *L) {
    ray_sprite s;
    s.img = get_image(L, luaL_checkstring(L, 1));
    s.x = (float)luaL_checknumber(L, 2); s.y = (float)luaL_checknumber(L, 3);
    s.z = 0; s.scale = 1; s.alpha = 255; s.light = -1; s.flip = s.add = s.bright = false;
    if (lua_istable(L, 4)) {
        s.z = opt_num(L, 4, "z", 0); s.scale = opt_num(L, 4, "scale", 1);
        s.alpha = (int)opt_num(L, 4, "alpha", 255); s.light = (int)opt_num(L, 4, "light", -1);
        lua_getfield(L, 4, "flip"); s.flip = lua_toboolean(L, -1); lua_pop(L, 1);
        lua_getfield(L, 4, "bright"); s.bright = lua_toboolean(L, -1); lua_pop(L, 1);
        lua_getfield(L, 4, "blend"); s.add = check_blend(L, lua_gettop(L)) == DG_BLEND_ADD; lua_pop(L, 1);
    }
    if (s.img) ray_sprite_add(&s);
    return 0;
}

// ray.render{x=, y=, ang=, pitch=, fov=, eye=, wallh=, roof=, bands=, fog=, fogstart=, fogdist=, y0=, h=, sky="bild", skyrep=, skyoff=}
// -> Renderzeit in ms. eye = Augenhöhe in Welt-z. roof = Oberkante der Wände/Decken ohne eigene Höhe (Standard wallh).
// bands = Lichtstufen mit Bayer-Raster (0 = stufenlos). Dynamischer Himmel: sky="@sky" (Wolken über allen Zellen ohne
// Decke), fog="@sky" (gemittelte Horizontfarbe), light="@sky" (Tageslicht auf Wände/Boden/Sprites), cloudh= (Wolkenbasis
// in Welteinheiten, Standard 9), cloudtexel= (Zellen pro Texel, 0.25).
// Quadratische Himmelstexel (Pixelkunst): skyrep="auto" [, skyscale=N, skyfov=Grund-FOV] – siehe dg_skypano.h.
static int l_rayrender(lua_State *L) {
    luaL_checktype(L, 1, LUA_TTABLE);
    ray_view v;
    v.x = opt_num(L, 1, "x", 1.5f); v.y = opt_num(L, 1, "y", 1.5f); v.ang = opt_num(L, 1, "ang", 0);
    v.pitch = opt_num(L, 1, "pitch", 0) * dg_k; v.fov = opt_num(L, 1, "fov", 1.3f);
    v.eye = opt_num(L, 1, "eye", 0.5f); v.wallh = opt_num(L, 1, "wallh", 1); v.roof = opt_num(L, 1, "roof", 0);
    v.bands = (int)opt_num(L, 1, "bands", 0);
    v.time = opt_num(L, 1, "time", G(L)->st ? (float)G(L)->st->tick / 60.0f : 0);
    v.fogsky = is_sky(L, 1, "fog");
    v.fog = v.fogsky ? 0 : opt_color(L, 1, "fog", 0x000000);
    v.fogstart = opt_num(L, 1, "fogstart", 0); v.fogdist = opt_num(L, 1, "fogdist", 16);
    v.y0 = (int)opt_num(L, 1, "y0", 0) * dg_k; v.h = (int)opt_num(L, 1, "h", DG_LH) * dg_k;
    v.skyrep = opt_num(L, 1, "skyrep", 1); v.skyoff = (int)opt_num(L, 1, "skyoff", 0) * dg_k;
    v.skyfov = 0; v.skyscale = sky_square(L, 1, &v.skyrep, &v.skyfov);
    v.dynsky = is_sky(L, 1, "sky");
    v.sky = NULL;
    if (!v.dynsky) {
        lua_getfield(L, 1, "sky");
        v.sky = lua_type(L, -1) == LUA_TSTRING ? get_image(L, lua_tostring(L, -1)) : NULL;
        lua_pop(L, 1);
        // HD: Panorama-Texel bleiben gleich groß (Bildpunkte je Texel × dg_k, @2x-Himmel in eigener Dichte)
        if (v.sky && v.skyscale > 0 && dg_k / img_k(v.sky) > 1) v.skyscale *= dg_k / img_k(v.sky);
    }
    v.cloud_h = opt_num(L, 1, "cloudh", 9); v.cloud_texel = opt_num(L, 1, "cloudtexel", 0.25f);
    v.landsky = is_sky(L, 1, "light");
    if (v.dynsky || v.fogsky || v.landsky) sky_sync(G(L)->st ? G(L)->st->tick : 0);
    if (v.fogsky && !v.dynsky) { v.fog = sky_fog_dir(v.ang); v.fogsky = false; }  // Nebel ohne Himmel: Horizontfarbe
    lua_pushnumber(L, ray_render(&v));
    post_note_view(&(post_view){.kind = 1, .x = v.x, .y = v.y, .z = v.eye, .ang = v.ang, .pitch = v.pitch, .fov = v.fov, .y0 = v.y0, .h = v.h});
    return 1;
}

static int l_rayflush(lua_State *L) { (void)L; ray_flush(); return 0; }

// ray.project(x, y [, z]) -> bildschirm_x, bildschirm_y, pixel_pro_einheit, tiefe (nil = hinter der Kamera)
static int l_rayproject(lua_State *L) {
    float sx, sy, sc, d;
    if (!ray_project((float)luaL_checknumber(L, 1), (float)luaL_checknumber(L, 2), (float)luaL_optnumber(L, 3, 0), &sx, &sy, &sc, &d)) {
        lua_pushnil(L);
        return 1;
    }
    if (dg_k > 1) { sx /= dg_k; sy /= dg_k; sc /= dg_k; }  // Bildpixel -> logische Koordinaten
    lua_pushnumber(L, sx); lua_pushnumber(L, sy); lua_pushnumber(L, sc); lua_pushnumber(L, d);
    return 4;
}

static const luaL_Reg ray_api[] = {
    {"map", l_raymap}, {"textures", l_raytextures}, {"set", l_rayset}, {"get", l_rayget}, {"z", l_rayz},
    {"defaults", l_raydefaults}, {"door", l_raydoor}, {"dooropen", l_raydooropen}, {"solid", l_raysolid},
    {"cast", l_raycast}, {"trace", l_raytrace}, {"move", l_raymove}, {"gap", l_raygap}, {"gaps", l_raygaps}, {"floor", l_rayfloor},
    {"light", l_raylight}, {"lightclear", l_raylightclear}, {"lightbake", l_raylightbake}, {"lightat", l_raylightat},
    {"sprite", l_raysprite}, {"render", l_rayrender}, {"flush", l_rayflush}, {"project", l_rayproject}, {NULL, NULL},
};

// --- API: Voxel Space (dg_vox.c) ---------------------------------------------------------------
// Kartenkoordinaten in Texeln (die Karte wiederholt sich), z = Höhe in Welteinheiten (Kartenbyte × hscale).
static float finite_or(float v, float def) { return v == v && v < 1e7f && v > -1e7f ? v : def; }

// vox.map{height="bild", color="bild" [, ceil="bild", ceilcolor="bild", hscale=1, walls=lücke]} -> breite, höhe
//   water = "bild" (Wasserschicht: Rot = Oberfläche 0 = keins, Grün/Blau = Strömung, 128 = still) oder waterlevel = Byte
//   walls (nur mit Decke): Stellen mit einer Lücke <= walls (Höhenstufen) werden Fels mit senkrechter Wand;
//   walldepth = Relief der Wände in Texeln (0 = glatt) -> organische Röhre aus vier Tiefenkarten
//   round = 0 (eckig) .. 1 (Röhre), shape = Superellipsen-Exponent (2 rund, 1 Fase, 4 Squircle), roundmax = größter
//   Radius in Texeln (0 = Gangbreite), roundmap = "bild" (Rotkanal skaliert round pro Ort) – siehe vox_profile
static int l_voxmap(lua_State *L) {
    luaL_checktype(L, 1, LUA_TTABLE);
    const dg_image *img[4] = {0};
    static const char *const keys[4] = {"height", "color", "ceil", "ceilcolor"};
    for (int i = 0; i < 4; i++) {
        lua_getfield(L, 1, keys[i]);
        if (lua_type(L, -1) == LUA_TSTRING) img[i] = get_image(L, lua_tostring(L, -1));
        lua_pop(L, 1);
    }
    if (!vox_map(img[0], img[1], img[2], img[3], opt_num(L, 1, "hscale", 1))) return luaL_error(L, "vox.map: Karte fehlt");
    {   // Wasser (vor den Wänden): water = "bild" (Rot = Oberfläche, Grün/Blau = Strömung) oder waterlevel = Byte
        lua_getfield(L, 1, "water");
        const dg_image *wimg = lua_type(L, -1) == LUA_TSTRING ? get_image(L, lua_tostring(L, -1)) : NULL;
        lua_pop(L, 1);
        int wlv = (int)opt_num(L, 1, "waterlevel", 0);
        if ((wimg || wlv > 0) && !vox_water(wimg, wlv)) return luaL_error(L, "vox.map: Wasser nicht möglich");
    }
    lua_getfield(L, 1, "walls");
    if (lua_isnumber(L, -1) && img[2] && !vox_walls((float)lua_tonumber(L, -1), opt_num(L, 1, "walldepth", 0))) return luaL_error(L, "vox.map: Wände nicht möglich");
    bool walls = lua_isnumber(L, -1) && img[2];
    lua_pop(L, 1);
    const dg_image *rmap = NULL;
    lua_getfield(L, 1, "roundmap");
    if (lua_type(L, -1) == LUA_TSTRING) rmap = get_image(L, lua_tostring(L, -1));
    lua_pop(L, 1);
    float round = opt_num(L, 1, "round", rmap ? 1 : 0);
    if (walls && (round > 0 || rmap) && !vox_profile(round, opt_num(L, 1, "shape", 2), opt_num(L, 1, "roundmax", 0), rmap))
        return luaL_error(L, "vox.map: Rundung nicht möglich");
    lua_getfield(L, 1, "material");   // Wandtextur: Materialkarte (Rotkanal = ID, 0 = automatisch aus der Farbe)
    if (lua_type(L, -1) == LUA_TSTRING && !vox_material_map(get_image(L, lua_tostring(L, -1)))) return luaL_error(L, "vox.map: Materialkarte nicht möglich");
    lua_pop(L, 1);
    lua_pushinteger(L, vox_map_w());
    lua_pushinteger(L, vox_map_h());
    return 2;
}

// vox.water{map="bild" | level=Byte | false, deep=, shallow=, foam= (Farben), clarity= (Sichttiefe, Welteinheiten),
//   reflect=, ripple=, glint=, foamamt= (0..256)} – Wasserschicht setzen/entfernen (map/level) und Aussehen ändern.
//   vox.water(false) entfernt das Wasser. Siehe dg_vox.h „Wasser“.
static int l_voxwater(lua_State *L) {
    if (lua_isboolean(L, 1) && !lua_toboolean(L, 1)) { vox_water(NULL, 0); return 0; }
    luaL_checktype(L, 1, LUA_TTABLE);
    vox_water_look w;
    vox_water_get_look(&w);
    bool look = false;
    static const char *const ck[3] = {"deep", "shallow", "foam"};
    uint32_t *cv[3] = {&w.deep, &w.shallow, &w.foam};
    for (int i = 0; i < 3; i++) {
        lua_getfield(L, 1, ck[i]);
        if (!lua_isnil(L, -1)) { *cv[i] = opt_color(L, 1, ck[i], *cv[i]); look = true; }
        lua_pop(L, 1);
    }
    static const char *const nk[5] = {"clarity", "reflect", "ripple", "glint", "foamamt"};
    for (int i = 0; i < 5; i++) {
        lua_getfield(L, 1, nk[i]);
        bool has = lua_isnumber(L, -1);
        lua_pop(L, 1);
        if (!has) continue;
        look = true;
        float v = opt_numf(L, 1, nk[i], 0);
        if (i == 0) w.clarity = v;
        else *(i == 1 ? &w.reflect : i == 2 ? &w.ripple : i == 3 ? &w.glint : &w.foamamt) = (int)v;
    }
    if (look) vox_water_set_look(&w);
    lua_getfield(L, 1, "map");
    const dg_image *img = lua_type(L, -1) == LUA_TSTRING ? get_image(L, lua_tostring(L, -1)) : NULL;
    lua_pop(L, 1);
    lua_getfield(L, 1, "level");
    bool has_level = lua_isnumber(L, -1);
    int lv = has_level ? (int)lua_tonumber(L, -1) : 0;
    lua_pop(L, 1);
    if (img || has_level) lua_pushboolean(L, vox_water(img, lv));
    else lua_pushboolean(L, 1);
    return 1;
}

// vox.water_at(x, y) -> oberfläche (Welt-z), tiefe (Welteinheiten), strömung_x, strömung_y (−1..1) | nil (kein Wasser)
static int l_voxwaterat(lua_State *L) {
    float z, d, fx, fy;
    if (!vox_water_at(finite_or((float)luaL_checknumber(L, 1), 0), finite_or((float)luaL_checknumber(L, 2), 0), &z, &d, &fx, &fy)) {
        lua_pushnil(L);
        return 1;
    }
    lua_pushnumber(L, z); lua_pushnumber(L, d); lua_pushnumber(L, fx); lua_pushnumber(L, fy);
    return 4;
}

// vox.height(x, y [, z]) -> boden, decke (nil = offen), wandabstand (nur mit walls: Texel, negativ im Fels;
//   mit z: in dieser Höhe, samt Wandrelief bzw. Rundung)
static int l_voxheight(lua_State *L) {
    float f, c;
    vox_height(finite_or((float)luaL_checknumber(L, 1), 0), finite_or((float)luaL_checknumber(L, 2), 0), &f, &c);
    lua_pushnumber(L, f);
    if (c > 1e8f) lua_pushnil(L); else lua_pushnumber(L, c);
    float wd = vox_wall_dist(finite_or((float)luaL_checknumber(L, 1), 0), finite_or((float)luaL_checknumber(L, 2), 0),
                             lua_isnumber(L, 3) ? finite_or((float)lua_tonumber(L, 3), 0) : -1e9f);
    if (wd > 1e8f) return 2;
    lua_pushnumber(L, wd);
    return 3;
}

// vox.tint(x, y, radius, farbe [, stärke 0..256, decke]) – färbt die Karte um (z. B. Blumen nach einem Sieg)
static int l_voxtint(lua_State *L) {
    float r = finite_or((float)luaL_checknumber(L, 3), 0);
    if (r > 128) r = 128;
    vox_tint(finite_or((float)luaL_checknumber(L, 1), 0), finite_or((float)luaL_checknumber(L, 2), 0), r,
             check_color(L, 4), (int)luaL_optinteger(L, 5, 256), lua_toboolean(L, 6));
    return 0;
}

// vox.mesh(id, {x,y,z, x,y,z, ...}, {{1,2,3[,4], c=farbe, bright=true, two=true, tex=seite, uv={…}}, ...} [, {tex=seite}]) -> radius
// Modellraum: x vorn, y rechts, z oben. Die Drehrichtung der Flächen ist egal (Normalen zeigen nach außen).
static int l_voxmesh(lua_State *L) { return g3d_lua_mesh(L, "vox.mesh"); }   // ein Register und ein Leser: dg_g3d.c

// vox.model(id, x, y, z [, {yaw=, pitch=, roll=, scale=, tint=, tintamt=0..256, bright=, shadow=Radiusfaktor,
//   sx=, sy=, sz= (Streckung im Modellraum vorn/rechts/oben)}])
static int l_voxmodel(lua_State *L) {
    vox_inst m = {0};
    m.mesh = (int)luaL_checkinteger(L, 1);
    m.x = finite_or((float)luaL_checknumber(L, 2), 0); m.y = finite_or((float)luaL_checknumber(L, 3), 0);
    m.z = finite_or((float)luaL_checknumber(L, 4), 0);
    m.yaw = m.pitch = m.roll = 0; m.scale = 1; m.tint = 0xFFFFFF; m.tintamt = 0; m.bright = false; m.shadow = 0;
    m.sx = m.sy = m.sz = 0;
    if (lua_istable(L, 5)) {
        m.yaw = finite_or(opt_num(L, 5, "yaw", 0), 0); m.pitch = finite_or(opt_num(L, 5, "pitch", 0), 0);
        m.roll = finite_or(opt_num(L, 5, "roll", 0), 0); m.scale = finite_or(opt_num(L, 5, "scale", 1), 1);
        m.tint = opt_color(L, 5, "tint", 0xFFFFFF); m.tintamt = (int)finite_or(opt_num(L, 5, "tintamt", 0), 0);
        lua_getfield(L, 5, "bright"); m.bright = lua_toboolean(L, -1); lua_pop(L, 1);
        m.shadow = finite_or(opt_num(L, 5, "shadow", 0), 0);
        m.sx = finite_or(opt_num(L, 5, "sx", 0), 0); m.sy = finite_or(opt_num(L, 5, "sy", 0), 0);
        m.sz = finite_or(opt_num(L, 5, "sz", 0), 0);
    }
    vox_model(&m);
    return 0;
}

// vox.sprite(name, x, y, z [, {size=1, alpha=, blend="add", bright=, flip=}])  (x, y, z = Mittelpunkt)
static int l_voxsprite(lua_State *L) {
    vox_sprite s;
    s.img = get_image(L, luaL_checkstring(L, 1));
    s.x = finite_or((float)luaL_checknumber(L, 2), 0); s.y = finite_or((float)luaL_checknumber(L, 3), 0);
    s.z = finite_or((float)luaL_checknumber(L, 4), 0);
    s.size = 1; s.alpha = 255; s.add = s.bright = s.flip = false; s.tint = 0; s.dither = false;
    if (lua_istable(L, 5)) {
        s.size = finite_or(opt_num(L, 5, "size", 1), 1); s.alpha = (int)finite_or(opt_num(L, 5, "alpha", 255), 255);
        s.tint = (uint32_t)opt_num(L, 5, "tint", 0) & 0xFFFFFF;
        lua_getfield(L, 5, "bright"); s.bright = lua_toboolean(L, -1); lua_pop(L, 1);
        lua_getfield(L, 5, "flip"); s.flip = lua_toboolean(L, -1); lua_pop(L, 1);
        lua_getfield(L, 5, "blend"); s.add = check_blend(L, lua_gettop(L)) == DG_BLEND_ADD; lua_pop(L, 1);
    }
    if (s.img) vox_sprite_add(&s);
    return 0;
}

// vox.props{map="props", dist=120, budget=120, kinds={[1]={mesh=id, far=id, lod=60, fade=0, scale=1, jitter=0.2, dz=0,
//   yaw=0, yawfree=true, shadow=0, hit=0.5, ceil=false, stretch=false}, ...}} -> Anzahl. stretch: Gangrahmen (Drehung aus
//   Grün, Breite aus Blau · 1/8 Texel, Höhe Decke − Boden; Modell 1 breit und 1 hoch). Props-Karte: Rotkanal = Art (ein Pixel ein
//   Objekt); Höhe vom Boden (bzw. der Decke) der aktuellen Karte, also nach vox.map aufrufen. vox.props{} leert.
static int l_voxprops(lua_State *L) {
    luaL_checktype(L, 1, LUA_TTABLE);
    static vox_prop_kind kinds[256];
    memset(kinds, 0, sizeof kinds);
    const dg_image *map = NULL;
    lua_getfield(L, 1, "map");
    if (lua_isstring(L, -1)) map = get_image(L, lua_tostring(L, -1));
    lua_pop(L, 1);
    lua_getfield(L, 1, "kinds");
    vox_parts_clear();
    if (lua_istable(L, -1)) {
        int t = lua_gettop(L);
        for (int k = 1; k < 256; k++) {
            lua_rawgeti(L, t, k);
            if (lua_istable(L, -1)) {
                int e = lua_gettop(L);
                vox_prop_kind *K = &kinds[k];
                K->mesh = (int)opt_num(L, e, "mesh", 0); K->far = (int)opt_num(L, e, "far", 0);
                K->lod = finite_or(opt_num(L, e, "lod", 1e9f), 1e9f); K->scale = finite_or(opt_num(L, e, "scale", 1), 1);
                K->fade = finite_or(opt_num(L, e, "fade", 0), 0);
                K->jitter = finite_or(opt_num(L, e, "jitter", 0.15f), 0.15f); K->dz = finite_or(opt_num(L, e, "dz", 0), 0);
                K->yaw = finite_or(opt_num(L, e, "yaw", 0), 0); K->shadow = finite_or(opt_num(L, e, "shadow", 0), 0);
                K->hit = finite_or(opt_num(L, e, "hit", 0), 0);
                lua_getfield(L, e, "yawfree"); K->yaw_free = lua_isnil(L, -1) ? true : lua_toboolean(L, -1); lua_pop(L, 1);
                lua_getfield(L, e, "ceil"); K->ceil = lua_toboolean(L, -1); lua_pop(L, 1);
                lua_getfield(L, e, "stretch"); K->stretch = lua_toboolean(L, -1); lua_pop(L, 1);
                // parts / farparts: Sprite-Teile {img=, x=, y=, z=, size=, tint=, flip=} im Modellraum (Laub der Pixel-Bäume)
                K->partlod = finite_or(opt_num(L, e, "partlod", 1e9f), 1e9f);
                K->partfar = finite_or(opt_num(L, e, "partfar", 0), 0); K->partmin = finite_or(opt_num(L, e, "partmin", 0.3f), 0.3f);
                lua_getfield(L, e, "alt");   // alt = {Art, …}: Variante je Standort
                if (lua_istable(L, -1)) {
                    const int na = (int)lua_rawlen(L, -1);
                    for (int j = 1; j <= na && K->nalt < 8; j++) {
                        lua_rawgeti(L, -1, j);
                        const int a = (int)lua_tointeger(L, -1);
                        if (a > 0 && a < 256) K->alt[K->nalt++] = (uint8_t)a;
                        lua_pop(L, 1);
                    }
                }
                lua_pop(L, 1);
                for (int far = 0; far < 2; far++) {
                    lua_getfield(L, e, far ? "farparts" : "parts");
                    if (lua_istable(L, -1)) {
                        const int pt = lua_gettop(L), np = (int)lua_rawlen(L, pt);
                        int first = -1, cnt = 0;
                        for (int j = 1; j <= np; j++) {
                            lua_rawgeti(L, pt, j);
                            if (lua_istable(L, -1)) {
                                const int q = lua_gettop(L);
                                vox_part P = {0};
                                lua_getfield(L, q, "img");
                                if (lua_isstring(L, -1)) P.img = get_image(L, lua_tostring(L, -1));
                                lua_pop(L, 1);
                                P.x = finite_or(opt_num(L, q, "x", 0), 0); P.y = finite_or(opt_num(L, q, "y", 0), 0);
                                P.z = finite_or(opt_num(L, q, "z", 0), 0); P.size = finite_or(opt_num(L, q, "size", 1), 1);
                                P.tint = (uint32_t)opt_num(L, q, "tint", 0) & 0xFFFFFF;
                                lua_getfield(L, q, "flip"); P.flip = lua_toboolean(L, -1); lua_pop(L, 1);
                                const int ix = vox_parts_add(&P);
                                if (ix >= 0) { if (first < 0) first = ix; cnt++; }
                            }
                            lua_pop(L, 1);
                        }
                        if (far) { K->fpart0 = first; K->nfparts = cnt; } else { K->part0 = first; K->nparts = cnt; }
                    }
                    lua_pop(L, 1);
                }
            }
            lua_pop(L, 1);
        }
    }
    lua_pop(L, 1);
    int n = vox_props(map, kinds, finite_or(opt_num(L, 1, "dist", 120), 120), (int)opt_num(L, 1, "budget", 120));
    lua_pushinteger(L, n);
    return 1;
}

// vox.prop_hit(x, y, z, r) -> nil | px, py (Ort des getroffenen Props)
static int l_voxprophit(lua_State *L) {
    float hx = 0, hy = 0;
    if (!vox_prop_hit(finite_or((float)luaL_checknumber(L, 1), 0), finite_or((float)luaL_checknumber(L, 2), 0),
                      finite_or((float)luaL_checknumber(L, 3), 0), finite_or((float)luaL_optnumber(L, 4, 1), 1), &hx, &hy))
        return 0;
    lua_pushnumber(L, hx); lua_pushnumber(L, hy);
    return 2;
}

// vox.scatter{mask="props", channel="g", density=256, cell=2, near=0, dist=36, size=0.8, sink=0.1, seed=1,
//   sprites={"fl_a", "fl_b", ...}} fügt eine Streu-Ebene hinzu (höchstens 4), vox.scatter() leert alle.
//   Blumen/Büsche auf festem Weltraster: Hash pro Zelle gegen die Maskendichte; nah dran voll, am Rand ausgeblendet.
//   near > 0: Fernschicht, die ab near über zwei Zellen radial einblendet. dist blendet radial aus.
static int l_voxscatter(lua_State *L) {
    if (!lua_istable(L, 1)) { vox_scatter_clear(); return 0; }
    vox_scatter_layer S = {0};
    lua_getfield(L, 1, "mask");
    if (lua_isstring(L, -1)) S.mask = get_image(L, lua_tostring(L, -1));
    lua_pop(L, 1);
    lua_getfield(L, 1, "channel");
    const char *ch = lua_isstring(L, -1) ? lua_tostring(L, -1) : "g";
    S.channel = ch[0] == 'r' ? 0 : ch[0] == 'b' ? 2 : 1;
    lua_pop(L, 1);
    S.density = (int)finite_or(opt_num(L, 1, "density", 256), 256);
    S.cell = finite_or(opt_num(L, 1, "cell", 2), 2); S.near = finite_or(opt_num(L, 1, "near", 0), 0);
    S.dist = finite_or(opt_num(L, 1, "dist", 36), 36);
    S.size = finite_or(opt_num(L, 1, "size", 0.8f), 0.8f); S.sink = finite_or(opt_num(L, 1, "sink", 0.1f), 0.1f);
    S.seed = (uint32_t)opt_num(L, 1, "seed", 1);
    S.zmin = finite_or(opt_num(L, 1, "zmin", -1e9f), -1e9f); S.zmax = finite_or(opt_num(L, 1, "zmax", 0), 0);
    lua_getfield(L, 1, "mats");   // mats = {Material-ID, …}: nur dort streuen
    if (lua_istable(L, -1)) {
        const int nm = (int)lua_rawlen(L, -1);
        for (int j = 1; j <= nm; j++) {
            lua_rawgeti(L, -1, j);
            const int id = (int)lua_tointeger(L, -1);
            if (id > 0 && id < 16) S.mats |= (uint16_t)(1u << id);
            lua_pop(L, 1);
        }
    }
    lua_pop(L, 1);
    lua_getfield(L, 1, "sprites");
    if (lua_istable(L, -1)) {
        int t = lua_gettop(L);
        for (int k = 1; k <= 8; k++) {
            lua_rawgeti(L, t, k);
            const dg_image *im = lua_isstring(L, -1) ? get_image(L, lua_tostring(L, -1)) : NULL;
            lua_pop(L, 1);
            if (!im) break;
            S.img[S.n_img++] = im;
        }
    }
    lua_pop(L, 1);
    lua_pushboolean(L, vox_scatter_add(&S));
    return 1;
}

// vox.light(x, y, z, {r=12, color=0xffd8a0, amount=200}): Punktlicht fürs nächste vox.render (höchstens 24).
//   Hellt Gelände, Wände und Modelle in der Kugel auf (Bildraum, nach Tiefe), z. B. Schiffslampe in Höhlen,
//   Schüsse, glimmende Gegner, Explosionsblitze. amount 0..512 (256 = Farbe etwa verdoppelt + Lichtfarbe/4).
static int l_voxlight(lua_State *L) {
    float x = finite_or((float)luaL_checknumber(L, 1), 0), y = finite_or((float)luaL_checknumber(L, 2), 0);
    float z = finite_or((float)luaL_checknumber(L, 3), 0), r = 12;
    uint32_t col = 0xffd8a0;
    int amt = 200;
    if (lua_istable(L, 4)) {
        r = finite_or(opt_num(L, 4, "r", 12), 12);
        col = opt_color(L, 4, "color", col);
        amt = (int)finite_or(opt_num(L, 4, "amount", 200), 200);
    }
    vox_light_add(x, y, z, r, col, amt);
    return 0;
}

// vox.render{x=, y=, z=, ang=, pitch=, roll=, rollang=, rollmode="rotate|shear", fov=, dist=, detail=, fog=,
//            fogstart=, y0=, h=, grain=0..1, sky="bild", skyrep=, skyoff=, skytop=, sun={x,y,z}, ambient=, wrap=true} -> ms
//   roll = Neigung des Horizonts (tan des Rollwinkels, wie bisher), rollang = Rollwinkel in Radiant (auch > 90°).
//   Standard: echte Drehung; rollmode="shear" = alte Scherung (Klippen bleiben senkrecht, etwas billiger).
//   wrap=false: Modelle und Sprites nicht über den Kartenrand wiederholen (geschlossene Karten)
//            skylight=, bounce= (Umgebungslicht der Modelle von oben/unten), rim=0..256 (Randlicht), spec=0..256 (Glanzlicht),
//            outline=0..256 (Umriss an Tiefenkanten), ink= (dessen Farbe), ao=0..256 (Tiefen-Umgebungsverdeckung),
//            saturation=256 (neutral), contrast=0..256, vignette=0..256 (Farbabstimmung des 3D-Bildes),
//            lamp=0..512, lamprange=, lampcolor= (Laterne: Licht nahe der Kamera, z. B. in Höhlen)
// Dynamischer Himmel: sky="@sky", fog="@sky" (Nebel pro Spalte = Horizontfarbe), sun="@sky", ambient="@sky",
//   light="@sky" (Gelände/Modelle mit dem Tageslicht tönen), cloudh=230 (Wolkenbasis, Welt-z),
//   cloudtexel=8 (Welteinheiten pro Wolkentexel), cloudshadow=0..1 (Wolkenschatten auf dem Gelände).
// Panorama mit quadratischen Texeln (Pixelkunst): skyrep="auto" (ganzzahlige Wiederholung passend zur FOV), skyscale=N
//   (Texel = N×N Bildpunkte), skyfov= (Grund-FOV bei FOV-Kick, damit nichts schwimmt) – siehe dg_skypano.h.
static int l_voxrender(lua_State *L) {
    luaL_checktype(L, 1, LUA_TTABLE);
    vox_view v = {0};
    v.x = finite_or(opt_num(L, 1, "x", 0), 0); v.y = finite_or(opt_num(L, 1, "y", 0), 0);
    v.z = finite_or(opt_num(L, 1, "z", 50), 50); v.ang = finite_or(opt_num(L, 1, "ang", 0), 0);
    v.pitch = finite_or(opt_num(L, 1, "pitch", 0), 0) * dg_k;  // Bildpixel (HD-Modus)
    {   // Grenze mit der Bildhöhe (Spiel 240: wie bisher ±400; scharfe Editor-Ansicht 480: ±800)
        const float plim = 400.0f * (float)DG_H / 240.0f;
        if (v.pitch > plim) v.pitch = plim;
        if (v.pitch < -plim) v.pitch = -plim;
    }
    float shear = finite_or(opt_num(L, 1, "roll", 0), 0);
    if (shear > 2) shear = 2;
    if (shear < -2) shear = -2;
    v.roll = atanf(shear);
    lua_getfield(L, 1, "rollang");
    if (lua_isnumber(L, -1)) v.roll = finite_or((float)lua_tonumber(L, -1), 0);
    lua_pop(L, 1);
    v.roll = remainderf(v.roll, 6.2831853f);
    lua_getfield(L, 1, "rollmode");
    v.rollmode = lua_type(L, -1) == LUA_TSTRING && strcmp(lua_tostring(L, -1), "shear") == 0 ? 1 : 0;
    lua_pop(L, 1);
    v.fov = finite_or(opt_num(L, 1, "fov", 1.3f), 1.3f); v.dist = finite_or(opt_num(L, 1, "dist", 300), 300);
    v.detail = finite_or(opt_num(L, 1, "detail", 0.012f), 0.012f);
    v.smooth = finite_or(opt_num(L, 1, "smooth", 40), 40);
    v.grain = finite_or(opt_num(L, 1, "grain", 0), 0);
    v.fogsky = is_sky(L, 1, "fog");
    v.fog = v.fogsky ? 0 : opt_color(L, 1, "fog", 0x000000);
    v.fogstart = finite_or(opt_num(L, 1, "fogstart", 0), 0);
    v.y0 = (int)finite_or(opt_num(L, 1, "y0", 0), 0) * dg_k; v.h = (int)finite_or(opt_num(L, 1, "h", DG_LH), DG_LH) * dg_k;
    v.skyrep = finite_or(opt_num(L, 1, "skyrep", 1), 1); v.skyoff = (int)finite_or(opt_num(L, 1, "skyoff", 0), 0) * dg_k;
    v.skyscale = sky_square(L, 1, &v.skyrep, &v.skyfov);
    v.skytop = opt_color(L, 1, "skytop", v.fog);
    v.ambsky = is_sky(L, 1, "ambient");
    v.ambient = v.ambsky ? 110 : (int)finite_or(opt_num(L, 1, "ambient", 110), 110);
    v.skylight = opt_color(L, 1, "skylight", 0); v.bounce = opt_color(L, 1, "bounce", 0);
    v.rim = (int)finite_or(opt_num(L, 1, "rim", 0), 0); v.spec = (int)finite_or(opt_num(L, 1, "spec", 0), 0);
    v.ao = (int)finite_or(opt_num(L, 1, "ao", 0), 0);
    v.outline = (int)finite_or(opt_num(L, 1, "outline", 0), 0); v.ink = opt_color(L, 1, "ink", 0x2a1030);
    v.saturation = (int)finite_or(opt_num(L, 1, "saturation", 256), 256);
    v.contrast = (int)finite_or(opt_num(L, 1, "contrast", 0), 0); v.vignette = (int)finite_or(opt_num(L, 1, "vignette", 0), 0);
    v.lamp = (int)finite_or(opt_num(L, 1, "lamp", 0), 0); v.lamprange = finite_or(opt_num(L, 1, "lamprange", 40), 40);
    v.lampcolor = opt_color(L, 1, "lampcolor", 0xffd8a0);
    lua_getfield(L, 1, "wrap"); v.nowrap = lua_type(L, -1) == LUA_TBOOLEAN && !lua_toboolean(L, -1); lua_pop(L, 1);
    lua_getfield(L, 1, "clip"); v.clip = lua_toboolean(L, -1); lua_pop(L, 1);   // Editor-Build: Gelände nur innerhalb der Karte
    v.sunsky = is_sky(L, 1, "sun");
    v.landsky = is_sky(L, 1, "light");
    v.dynsky = is_sky(L, 1, "sky");
    v.cloud_h = finite_or(opt_num(L, 1, "cloudh", 230), 230);
    v.cloud_texel = finite_or(opt_num(L, 1, "cloudtexel", 8), 8);
    v.cloudshadow = finite_or(opt_num(L, 1, "cloudshadow", 0), 0);
    lua_getfield(L, 1, "walltex");   // Wandtextur: true = 1, Zahl 0..1 (Stärke), fehlt/false = aus
    v.walltex = lua_isboolean(L, -1) ? (lua_toboolean(L, -1) ? 1.0f : 0.0f) : finite_or((float)lua_tonumber(L, -1), 0);
    lua_pop(L, 1);
    lua_getfield(L, 1, "surface");   // Oberflächen-Material überall: wie walltex; fehlt = Wert von walltex
    v.surface = lua_isnil(L, -1) ? v.walltex
              : lua_isboolean(L, -1) ? (lua_toboolean(L, -1) ? 1.0f : 0.0f) : finite_or((float)lua_tonumber(L, -1), 0);
    lua_pop(L, 1);
    if (v.dynsky || v.fogsky) sky_sync(G(L)->st ? G(L)->st->tick : 0);
    v.wtime = finite_or(opt_num(L, 1, "time", G(L)->st ? (float)(G(L)->st->tick % 61440) * (1.0f / 60.0f) : 0), 0);   // Wasser
    if (!v.dynsky) {  // "@sky" für Licht nur mit dem dynamischen Himmel; Nebel allein: Horizontfarbe in Blickrichtung
        if (v.fogsky) { v.fog = sky_fog_dir(v.ang); v.skytop = v.fog; }
        v.fogsky = v.sunsky = v.ambsky = v.landsky = false;
    }
    v.sunx = v.suny = v.sunz = 0;
    lua_getfield(L, 1, "sun");
    if (lua_istable(L, -1)) {
        int t = lua_gettop(L);
        lua_rawgeti(L, t, 1); v.sunx = finite_or((float)lua_tonumber(L, -1), 0); lua_pop(L, 1);
        lua_rawgeti(L, t, 2); v.suny = finite_or((float)lua_tonumber(L, -1), 0); lua_pop(L, 1);
        lua_rawgeti(L, t, 3); v.sunz = finite_or((float)lua_tonumber(L, -1), 0); lua_pop(L, 1);
    }
    lua_pop(L, 1);
    v.sky = NULL;
    if (!v.dynsky) {
        lua_getfield(L, 1, "sky");
        v.sky = lua_type(L, -1) == LUA_TSTRING ? get_image(L, lua_tostring(L, -1)) : NULL;
        lua_pop(L, 1);
        // HD: Panorama-Texel bleiben gleich groß (Bildpunkte je Texel × dg_k, @2x-Himmel in eigener Dichte)
        if (v.sky && v.skyscale > 0 && dg_k / img_k(v.sky) > 1) v.skyscale *= dg_k / img_k(v.sky);
    }
    lua_pushnumber(L, vox_render(&v));
    post_note_view(&(post_view){.kind = 2, .x = v.x, .y = v.y, .z = v.z, .ang = v.ang, .pitch = v.pitch, .roll = v.roll, .fov = v.fov,
                                .sunx = v.sunx, .suny = v.suny, .sunz = v.sunz, .y0 = v.y0, .h = v.h});
    return 1;
}

// vox.project(x, y, z) -> bildschirm_x, bildschirm_y, pixel_pro_einheit, tiefe (nil = hinter der Kamera)
static int l_voxproject(lua_State *L) {
    float sx, sy, sc, d;
    if (!vox_project(finite_or((float)luaL_checknumber(L, 1), 0), finite_or((float)luaL_checknumber(L, 2), 0),
                     finite_or((float)luaL_checknumber(L, 3), 0), &sx, &sy, &sc, &d)) {
        lua_pushnil(L);
        return 1;
    }
    if (dg_k > 1) { sx /= dg_k; sy /= dg_k; sc /= dg_k; }  // Bildpixel -> logische Koordinaten
    lua_pushnumber(L, sx); lua_pushnumber(L, sy); lua_pushnumber(L, sc); lua_pushnumber(L, d);
    return 4;
}

// --- Wandtextur und Oberflächen (dg_vox.h „Wandtextur“, „Oberflächen“) ---
// vox.walltex{[id] = "bild", … [, scale = 4 (Kacheltexel je Welteinheit), contrast = 1, lip = 1, foot = 1,
//   top = {[id] = "bild", …} (Boden-Kacheln: Material überall), topscale = 4, topcontrast = 1,
//   colors = {[id] = {0xrrggbb, …}} (Palette der automatischen Zuordnung)]} – Kacheln setzen (nicht genannte IDs bleiben);
//   vox.walltex(false) entfernt alle. IDs: 1 grass, 2 earth, 3 rock, 4 sand, 5 snow, 6 ice, 7 candy, 8 wood, 9 flowers,
//   10 field, 11 gravel (bis 15). Gezeichnet wird nur mit vox.render{walltex = true | 0..1} (surface = Boden-Kacheln, Standard
//   wie walltex).
static int l_voxwalltex(lua_State *L) {
    if (lua_isboolean(L, 1) && !lua_toboolean(L, 1)) {
        for (int id = 1; id < VOX_MAT_MAX; id++) { vox_walltex_set(id, NULL, 1); vox_surftex_set(id, NULL, 1); }
        return 0;
    }
    luaL_checktype(L, 1, LUA_TTABLE);
    const float con = opt_num(L, 1, "contrast", 1);
    for (int id = 1; id < VOX_MAT_MAX; id++) {
        lua_rawgeti(L, 1, id);
        if (lua_type(L, -1) == LUA_TSTRING) {
            const dg_image *img = get_image(L, lua_tostring(L, -1));
            if (!img) return luaL_error(L, "vox.walltex: Bild '%s' fehlt", lua_tostring(L, -1));
            vox_walltex_set(id, img, con);
        } else if (lua_isboolean(L, -1) && !lua_toboolean(L, -1)) {
            vox_walltex_set(id, NULL, 1);
        }
        lua_pop(L, 1);
    }
    vox_walltex_opts((int)opt_num(L, 1, "scale", 4), opt_num(L, 1, "lip", 1), opt_num(L, 1, "foot", 1));
    lua_getfield(L, 1, "top");   // Boden-Kacheln (Oberflächen)
    if (lua_istable(L, -1)) {
        const int t = lua_gettop(L);
        const float tcon = opt_num(L, 1, "topcontrast", con);
        for (int id = 1; id < VOX_MAT_MAX; id++) {
            lua_rawgeti(L, t, id);
            if (lua_type(L, -1) == LUA_TSTRING) {
                const dg_image *img = get_image(L, lua_tostring(L, -1));
                if (!img) return luaL_error(L, "vox.walltex: Bild '%s' fehlt", lua_tostring(L, -1));
                vox_surftex_set(id, img, tcon);
            } else if (lua_isboolean(L, -1) && !lua_toboolean(L, -1)) {
                vox_surftex_set(id, NULL, 1);
            }
            lua_pop(L, 1);
        }
        vox_surftex_opts((int)opt_num(L, 1, "topscale", 4));
    }
    lua_pop(L, 1);
    lua_getfield(L, 1, "filter");   // "pixel" (Standard) | "smooth"
    if (lua_type(L, -1) == LUA_TSTRING) vox_surftex_filter(!strcmp(lua_tostring(L, -1), "smooth"));
    lua_pop(L, 1);
    lua_getfield(L, 1, "colors");
    if (lua_istable(L, -1)) {
        int t = lua_gettop(L);
        for (int id = 1; id < VOX_MAT_MAX; id++) {
            lua_rawgeti(L, t, id);
            if (lua_istable(L, -1)) {
                uint32_t c[12];
                int n = 0;
                for (int k = 1; k <= 12; k++) {
                    lua_rawgeti(L, -1, k);
                    if (lua_isnumber(L, -1)) c[n++] = (uint32_t)lua_tointeger(L, -1) & 0xFFFFFF;
                    lua_pop(L, 1);
                }
                vox_walltex_palette(id, c, n);
            }
            lua_pop(L, 1);
        }
    }
    lua_pop(L, 1);
    return 0;
}

// vox.material(x, y) -> ID (aufgelöst, 0 = keins; nil ohne Karte); vox.material(x, y, id) setzt (0 = automatisch)
static int l_voxmaterial(lua_State *L) {
    int x = (int)floor(finite_or((float)luaL_checknumber(L, 1), 0)), y = (int)floor(finite_or((float)luaL_checknumber(L, 2), 0));
    if (lua_isnumber(L, 3)) { vox_material_set(x, y, (int)lua_tointeger(L, 3)); return 0; }
    int id = vox_material_at(x, y);
    if (id < 0) lua_pushnil(L); else lua_pushinteger(L, id);
    return 1;
}

// vox.decal{img = "bild", x =, y =, size = Breite (Welteinheiten), ang = Drehung (Radiant)} -> true | false (voll/keine Karte);
//   vox.decal(false) entfernt alle. Pixelbild von oben aufs Gelände (scharf, folgt der Höhe), siehe dg_vox.h „Decals“.
static int l_voxdecal(lua_State *L) {
    if (lua_isboolean(L, 1) && !lua_toboolean(L, 1)) { vox_decal_clear(); return 0; }
    luaL_checktype(L, 1, LUA_TTABLE);
    lua_getfield(L, 1, "img");
    const dg_image *img = lua_type(L, -1) == LUA_TSTRING ? get_image(L, lua_tostring(L, -1)) : NULL;
    lua_pop(L, 1);
    if (!img) return luaL_error(L, "vox.decal: Bild fehlt");
    lua_pushboolean(L, vox_decal_add(img, finite_or(opt_num(L, 1, "x", 0), 0), finite_or(opt_num(L, 1, "y", 0), 0),
                                     finite_or(opt_num(L, 1, "size", 8), 8), finite_or(opt_num(L, 1, "ang", 0), 0)));
    return 1;
}

// vox.gpu() -> true: das Gelände rechnet die GPU (RG35XX Pro unter ROCKNIX, PC mit DG_GPU=1). Spiele können dann z. B. weiter
// sehen lassen; Höhlen mit Decke/Wänden rechnet trotzdem die CPU (dg_vox_gpu.h).
static int l_voxgpu(lua_State *L) { lua_pushboolean(L, vox_gpu()); return 1; }

static const luaL_Reg vox_api[] = {
    {"gpu", l_voxgpu},
    {"walltex", l_voxwalltex}, {"material", l_voxmaterial}, {"decal", l_voxdecal},   // Wandtextur, Decals
    {"map", l_voxmap}, {"height", l_voxheight}, {"tint", l_voxtint}, {"mesh", l_voxmesh}, {"model", l_voxmodel},
    {"sprite", l_voxsprite}, {"light", l_voxlight}, {"props", l_voxprops}, {"prop_hit", l_voxprophit},
    {"scatter", l_voxscatter}, {"render", l_voxrender}, {"project", l_voxproject},
    {"water", l_voxwater}, {"water_at", l_voxwaterat}, {NULL, NULL},
};

// --- Sandbox -----------------------------------------------------------------------
static void open_sandbox(lua_State *L) {
    static const luaL_Reg libs[] = {
        {LUA_GNAME, luaopen_base}, {LUA_TABLIBNAME, luaopen_table}, {LUA_STRLIBNAME, luaopen_string},
        {LUA_MATHLIBNAME, luaopen_math}, {LUA_UTF8LIBNAME, luaopen_utf8}, {LUA_COLIBNAME, luaopen_coroutine},
        {NULL, NULL},
    };
    for (const luaL_Reg *l = libs; l->func; l++) {
        luaL_requiref(L, l->name, l->func, 1);
        lua_pop(L, 1);
    }
    // Kein Laden von Code/Dateien aus Spielcode, kein io/os/debug/package.
    static const char *const removed[] = {"dofile", "loadfile", "load", "collectgarbage", NULL};
    for (const char *const *n = removed; *n; n++) { lua_pushnil(L); lua_setglobal(L, *n); }
    lua_pushcfunction(L, l_log); lua_setglobal(L, "print");
    // Module: Cache (Registry) + Wächter-Metatabelle; require ist dg.include (nur der eigene Spielordner)
    lua_newtable(L); lua_setfield(L, LUA_REGISTRYINDEX, "dg.modules");
    luaL_newmetatable(L, "dg.modguard");
    lua_pushcfunction(L, module_guard_close); lua_setfield(L, -2, "__close");
    lua_pop(L, 1);
    lua_pushcfunction(L, l_include); lua_setglobal(L, "require");

    lua_pushcfunction(L, l_btn); lua_setglobal(L, "btn");
    lua_pushcfunction(L, l_btnp); lua_setglobal(L, "btnp");
    lua_pushcfunction(L, l_stick); lua_setglobal(L, "stick");
    luaL_newlib(L, gfx_api); lua_setglobal(L, "gfx");
    luaL_newlib(L, dg_api);
    lua_newtable(L);  // dg.args aus der Kommandozeile (--arg k=v)
    for (int i = 0; i < n_args; i++) {
        const char *eq = strchr(arg_kv[i], '=');
        if (!eq) continue;
        lua_pushlstring(L, arg_kv[i], (size_t)(eq - arg_kv[i]));
        lua_pushstring(L, eq + 1);
        lua_settable(L, -3);
    }
    lua_setfield(L, -2, "args");
    lua_pushboolean(L, system_mode);
    lua_setfield(L, -2, "system");
    lua_pushstring(L, device_name);  // dg.device: Name aus device/*.ini (z. B. "miyoo-mini-plus") – für Qualitätsstufen
    lua_setfield(L, -2, "device");
    {   // dg.id = Ordnername des Spiels; Sprache: dg.syslang (in der Shell gewählt, daybun/save.txt "lang"),
        // dg.deflang (Vorgabe der Plattform). Auflösung und --arg lang=… in dg_i18n.lua.
        dg_game *g = G(L);
        const char *id = g->dir + strlen(g->dir);
        while (id > g->dir && id[-1] != '/' && id[-1] != '\\') id--;
        lua_pushstring(L, id);
        lua_setfield(L, -2, "id");
        char path[640], val[256];
        snprintf(path, sizeof path, "%s/../daybun/save.txt", g->dir);
        if (save_lookup(path, "lang", val, sizeof val) && safe_name(val) && strlen(val) <= 12) {
            lua_pushstring(L, val);
            lua_setfield(L, -2, "syslang");
        }
        const char *def = default_lang[0] ? default_lang : getenv("DG_LANG");
        if (def && safe_name(def) && strlen(def) <= 12) {
            lua_pushstring(L, def);
            lua_setfield(L, -2, "deflang");
        }
    }
    lua_setglobal(L, "dg");
    luaL_newlib(L, fx_api); lua_setglobal(L, "fx");
    luaL_newlib(L, save_api); lua_setglobal(L, "save");
    luaL_newlib(L, sfx_api); lua_setglobal(L, "sfx");
    luaL_newlib(L, ray_api); lua_setglobal(L, "ray");
    luaL_newlib(L, vox_api); lua_setglobal(L, "vox");
    luaL_newlib(L, anim_api); lua_setglobal(L, "anim");
    luaL_newlib(L, level_api); lua_setglobal(L, "level");
    luaL_newlib(L, theme_api); lua_setglobal(L, "theme");
    luaL_newlib(L, i18n_api); lua_setglobal(L, "i18n");
    sky_lua_open(L);
    post_lua_open(L);
    blk_lua_open(L);
    m7_lua_open(L);
    road_lua_open(L);
    tmap_lua_open(L);
    g3d_lua_open(L);
    t3d_lua_open(L);
    edit_lua_open(L);   // nach vox/ray/dg: ergänzt deren Tabellen (dg_edit.c)
}

// anim-API (dg_anim.lua, eingebettet als dg_anim_lua.h): läuft wie Spielcode in der Sandbox.
static int traceback(lua_State *L);
static bool open_anim(dg_game *g) {
    lua_State *L = g->L;
    lua_pushcfunction(L, traceback);
    g->hook_count = 0;
    if (luaL_loadbufferx(L, dg_anim_lua, sizeof dg_anim_lua - 1, "=dg_anim.lua", "t") != LUA_OK ||
        lua_pcall(L, 0, 0, -2) != LUA_OK) {
        snprintf(g->error, sizeof g->error, "anim-API: %s", lua_tostring(L, -1));
        dg_log("Lua-Fehler in dg_anim.lua: %s", g->error);
        lua_settop(L, 0);
        return false;
    }
    lua_settop(L, 0);
    return true;
}

// level-/theme-API (dg_level.lua, eingebettet als dg_level_lua.h): läuft wie Spielcode in der Sandbox.
static bool open_level(dg_game *g) {
    lua_State *L = g->L;
    lua_pushcfunction(L, traceback);
    g->hook_count = 0;
    if (luaL_loadbufferx(L, dg_level_lua, sizeof dg_level_lua - 1, "=dg_level.lua", "t") != LUA_OK ||
        lua_pcall(L, 0, 0, -2) != LUA_OK) {
        snprintf(g->error, sizeof g->error, "level-API: %s", lua_tostring(L, -1));
        dg_log("Lua-Fehler in dg_level.lua: %s", g->error);
        lua_settop(L, 0);
        return false;
    }
    lua_settop(L, 0);
    return true;
}

// Sprachen (dg_i18n.lua): lädt lang/<code>.lua und dessen Glyphen. Wie Spielcode in der Sandbox.
static bool open_i18n(dg_game *g) {
    lua_State *L = g->L;
    lua_pushcfunction(L, traceback);
    g->hook_count = 0;
    if (luaL_loadbufferx(L, dg_i18n_lua, sizeof dg_i18n_lua - 1, "=dg_i18n.lua", "t") != LUA_OK ||
        lua_pcall(L, 0, 0, -2) != LUA_OK) {
        snprintf(g->error, sizeof g->error, "i18n-API: %s", lua_tostring(L, -1));
        dg_log("Lua-Fehler in dg_i18n.lua: %s", g->error);
        lua_settop(L, 0);
        return false;
    }
    lua_settop(L, 0);
    return true;
}

// UI-Text (dg_ui.lua): misst und wählt die pixelgenaue Stufe. Wie Spielcode in der Sandbox.
static bool open_ui(dg_game *g) {
    lua_State *L = g->L;
    lua_pushcfunction(L, traceback);
    g->hook_count = 0;
    if (luaL_loadbufferx(L, dg_ui_lua, sizeof dg_ui_lua - 1, "=dg_ui.lua", "t") != LUA_OK ||
        lua_pcall(L, 0, 0, -2) != LUA_OK) {
        snprintf(g->error, sizeof g->error, "ui-API: %s", lua_tostring(L, -1));
        dg_log("Lua-Fehler in dg_ui.lua: %s", g->error);
        lua_settop(L, 0);
        return false;
    }
    lua_settop(L, 0);
    return true;
}

// feel-API (dg_feel.lua, eingebettet als dg_feel_lua.h): gibt ihre Tick-Funktion zurück; die ruft game_tick
// vor jedem update() (Trauma, Hit-Stop, Zeitlupe laufen so ohne Zutun des Spiels).
static bool open_feel(dg_game *g) {
    lua_State *L = g->L;
    lua_pushcfunction(L, traceback);
    g->hook_count = 0;
    if (luaL_loadbufferx(L, dg_feel_lua, sizeof dg_feel_lua - 1, "=dg_feel.lua", "t") != LUA_OK ||
        lua_pcall(L, 0, 1, -2) != LUA_OK) {
        snprintf(g->error, sizeof g->error, "feel-API: %s", lua_tostring(L, -1));
        dg_log("Lua-Fehler in dg_feel.lua: %s", g->error);
        lua_settop(L, 0);
        return false;
    }
    g->feel_tick = lua_isfunction(L, -1) ? luaL_ref(L, LUA_REGISTRYINDEX) : LUA_NOREF;
    lua_settop(L, 0);
    return true;
}

static int traceback(lua_State *L) {
    luaL_traceback(L, L, lua_tostring(L, 1), 1);
    return 1;
}

// Ruft eine globale Funktion geschützt auf; Fehler landen in g->error.
static bool call_global(dg_game *g, const char *fn) {
    lua_State *L = g->L;
    lua_pushcfunction(L, traceback);
    if (lua_getglobal(L, fn) != LUA_TFUNCTION) { lua_pop(L, 2); return true; }
    g->hook_count = 0;
    if (lua_pcall(L, 0, 0, -2) != LUA_OK) {
        snprintf(g->error, sizeof g->error, "%s", lua_tostring(L, -1));
        dg_log("Lua-Fehler in %s(): %s", fn, g->error);
        lua_pop(L, 2);
        return false;
    }
    lua_pop(L, 1);
    return true;
}

// game.json "render": {…}: Schalter gpu2d und smooth (true/false). Kleiner Leser ohne JSON-Bibliothek: sucht das Objekt
// "render" und darin die Schlüssel; alles andere bleibt unberührt.
static bool json_true_in(const char *a, const char *b, const char *key) {
    char k[48];
    snprintf(k, sizeof k, "\"%s\"", key);
    size_t kl = strlen(k);
    for (const char *p = a; p + kl <= b; p++) {
        if (memcmp(p, k, kl) != 0) continue;
        const char *q = p + kl;
        while (q < b && (*q == ' ' || *q == '\t' || *q == '\r' || *q == '\n')) q++;
        if (q >= b || *q != ':') continue;
        q++;
        while (q < b && (*q == ' ' || *q == '\t' || *q == '\r' || *q == '\n')) q++;
        return b - q >= 4 && memcmp(q, "true", 4) == 0;
    }
    return false;
}

static void render_flags(const char *dir, bool *g2d, bool *smooth, bool *gcgen) {
    char path[640];
    snprintf(path, sizeof path, "%s/game.json", dir);
    FILE *f = fopen(path, "rb");
    if (!f) return;
    static char buf[256 * 1024];
    size_t n = fread(buf, 1, sizeof buf - 1, f);
    fclose(f);
    buf[n] = 0;
    const char *r = strstr(buf, "\"render\"");
    if (!r || !(r = strchr(r, '{'))) return;
    const char *e = r;
    for (int depth = 0; *e; e++) {   // passende schließende Klammer
        if (*e == '{') depth++;
        else if (*e == '}' && --depth == 0) break;
    }
    *g2d = json_true_in(r, e, "gpu2d");
    *smooth = json_true_in(r, e, "smooth");
    *gcgen = json_true_in(r, e, "gcgen");
}

dg_game *game_open(const char *dir) {
    dg_game *g = calloc(1, sizeof *g);
    if (!g) return NULL;
    snprintf(g->dir, sizeof g->dir, "%s", dir);
    bool gcgen = false;   // game.json "render": {"gcgen": true}: generationelle Müllabfuhr (kürzere Spitzen im Bildtakt)
    gfx_set_screen(DG_LW, DG_LH);  // jedes Spiel beginnt in Grundauflösung, gfx.screen() schaltet um
    {   // game.json "render": {"gpu2d": true, "smooth": true} – Opt-in je Spiel (GPU-2D-Weg, weiche Skalierung)
        bool g2d = false, smooth = false;
        render_flags(dir, &g2d, &smooth, &gcgen);
        const char *es = getenv("DG_SMOOTH");   // Tests: DG_SMOOTH=0/1 übersteuert render.smooth (wie DG_G2D für gpu2d)
        if (es && *es) smooth = atoi(es) != 0;
        gfx_smooth_default = smooth;
        g2d_game_open(g2d);
    }
    g->L = lua_newstate(limited_alloc, g);
    if (!g->L) { snprintf(g->error, sizeof g->error, "Lua-Start fehlgeschlagen"); return g; }
    lua_sethook(g->L, count_hook, LUA_MASKCOUNT, HOOK_STEP);
    {   // DG_LUA_GC=gen | inc:<pause>:<stepmul> übersteuert (Messen); Anbernic: generationell halbiert die Spitzen
        const char *gc = getenv("DG_LUA_GC");
        if (gc && !strcmp(gc, "gen")) lua_gc(g->L, LUA_GCGEN, 0, 0);
        else if (gcgen && !(gc && *gc)) lua_gc(g->L, LUA_GCGEN, 0, 0);
        else if (gc && !strncmp(gc, "inc:", 4)) {
            int pause = 0, mul = 0;
            sscanf(gc + 4, "%d:%d", &pause, &mul);
            lua_gc(g->L, LUA_GCINC, pause, mul, 0);
        }
    }
    open_sandbox(g->L);
    if (g2d_enabled()) g2d_lua_wrap(g->L);   // tmap/m7/g3d … zeichnen dann in CPU-Ebenen (dg_g2d.h)
    g->feel_tick = LUA_NOREF;
    if (!open_anim(g) || !open_feel(g)) return g;
    if (!open_ui(g)) return g;
    if (!open_level(g)) return g;
    if (!open_i18n(g)) return g;

    char path[640];
    snprintf(path, sizeof path, "%s/main.lua", dir);
    lua_pushcfunction(g->L, traceback);
    // Nur Quelltext ("t"), niemals vorkompilierter Bytecode.
    if (luaL_loadfilex(g->L, path, "t") != LUA_OK || lua_pcall(g->L, 0, 0, -2) != LUA_OK) {
        snprintf(g->error, sizeof g->error, "%s", lua_tostring(g->L, -1));
        dg_log("Lua-Fehler beim Laden: %s", g->error);
        lua_settop(g->L, 0);
        return g;
    }
    lua_settop(g->L, 0);
    call_global(g, "init");
    return g;
}

bool game_tick(dg_game *g, const dg_input *in, const dg_stats *st) {
    if (g->error[0] || !g->L) return false;
    edit_begin_tick();  // dg.pointer: Rad-Summe seit dem letzten Tick
    g->in = in;
    g->st = st;
    lua_getglobal(g->L, "dg");
    lua_pushinteger(g->L, (lua_Integer)(st ? st->tick : 0));
    lua_setfield(g->L, -2, "tick");
    lua_pop(g->L, 1);
    if (g->feel_tick != LUA_NOREF) {
        lua_State *L = g->L;
        lua_pushcfunction(L, traceback);
        lua_rawgeti(L, LUA_REGISTRYINDEX, g->feel_tick);
        g->hook_count = 0;
        if (lua_pcall(L, 0, 0, -2) != LUA_OK) {
            snprintf(g->error, sizeof g->error, "feel: %s", lua_tostring(L, -1));
            dg_log("Lua-Fehler in feel: %s", g->error);
            lua_pop(L, 2);
            return false;
        }
        lua_pop(L, 1);
    }
    bool ok = call_global(g, "update") && call_global(g, "draw");
    gfx_lores_end();  // offen gebliebenes gfx.lores (Fehler im Zeichnen) schließen
    if (!ok) return false;
    post_end_tick();  // Post automatisch, falls aktiv und nicht schon im draw() angewendet (vor der Statistik)
    g3d_end_tick();   // g3d: Zähler des Takts, liegengebliebene Anmeldungen verwerfen
    return true;
}

// Fingerabdruck aller Lua-Quellen des Spiels (main.lua + per dg.include geladene Dateien): Summe der Änderungszeiten.
// main.c lädt neu, sobald er sich ändert – so wirkt das Neuladen beim Speichern auch für eingebundene Dateien.
long long game_sources_stamp(const dg_game *g) {
    if (!g) return 0;
    char path[640];
    struct stat st;
    snprintf(path, sizeof path, "%s/main.lua", g->dir);
    unsigned long long sum = stat(path, &st) == 0 ? (unsigned long long)st.st_mtime : 0;  // unsigned: Überlauf definiert
    for (int i = 0; i < g->n_mods; i++) {
        snprintf(path, sizeof path, "%s/%s.lua", g->dir, g->mods[i]);
        sum = sum * 31 + (stat(path, &st) == 0 ? (unsigned long long)st.st_mtime : 0);
    }
    return (long long)sum;
}

// Beim Verlassen (MENU, dg.quit, Fenster zu, SIGTERM, Seite verlassen): globale suspend() des Spiels aufrufen,
// damit es seinen Stand für das Fortsetzen ablegt. Nicht nach einem Lua-Fehler (der Stand könnte kaputt sein).
void game_suspend(dg_game *g) {
    if (!g || !g->L || g->error[0]) return;
    call_global(g, "suspend");
}

const char *game_error(const dg_game *g) { return g->error[0] ? g->error : NULL; }
const char *game_dir(const dg_game *g) { return g->dir; }

void game_close(dg_game *g) {
    if (!g) return;
    g2d_game_close();   // GPU-2D: Befehle und Texturen verwerfen (vor dem Freigeben der Bilder)
    gfx_smooth_default = false;
    fx_clear();
    ray_reset();
    vox_reset();
    sky_reset();
    post_reset();
    blk_reset();
    m7_reset();
    road_reset();
    tmap_reset();
    g3d_reset();
    t3d_reset();
    gfx_glyphs_clear();
    if (g->L) lua_close(g->L);
    imgreg_free(&g->images);
    free(g);
}
