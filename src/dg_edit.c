// dgcore – Editor-Schnittstelle (siehe dg_edit.h): Zeiger, Postfach, sichere Text-Tabellen (dg.decode/dg.encode)
// und die Lua-Seite von vox.pick/vox.patch/ray.pick. m7.pick und road.pick liegen in ihren Modulen.
//
// Lua:
//   dg.pointer()          -> x, y, buttons, wheel, inside | nil (noch nie ein Zeiger gemeldet, z. B. Gerät)
//   dg.inbox()            -> {text, ...}, verworfen   (leert den Eingang)
//   dg.outbox(text)       -> true                     (hängt an den Ausgang an)
//   dg.decode(text)       -> wert | nil, fehler       (Lua-Tabellen-Literal, ohne Code auszuführen)
//   dg.encode(wert)       -> text                     (Gegenstück: Tabellen, Zahlen, Texte, Wahrheitswerte)
//   vox.pick(sx, sy)      -> mx, my, z, "floor"|"ceil"|"wall" | nil (Himmel)
//   vox.ray(sx, sy)       -> ox, oy, oz, dx, dy, dz (Sichtstrahl: Punkt = o + t·d, t = Tiefe) | nil
//   vox.patch{x=, y=, w=, h=, data="RGBA…" | height="…", color="RGB…" [, ceil=true | water=true]} -> true | nil, fehler
//   vox.waterpatch{x=, y=, w=, h=, data="RGBA…"} (Wasser: R = Oberfläche, G/B = Strömung) – siehe dg_vox.h „Wasser“
//   ray.pick(sx, sy)      -> cx, cy, "wall"|"floor"|"ceil", side, u, v | nil
#include "dg_edit.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "dg.h"
#include "dg_mods.h"
#include "dg_ray.h"
#include "dg_vox.h"
#include "../third_party/lua-5.4.9/src/lauxlib.h"

// --- Zeiger ------------------------------------------------------------------------------------
static struct {
    bool seen;
    float x, y;
    int buttons, wheel_acc, wheel;
} P;

void dg_pointer_set(float x, float y, int buttons, int wheel) {
    P.seen = true;
    P.x = x == x ? x : 0;
    P.y = y == y ? y : 0;
    P.buttons = buttons & 7;
    P.wheel_acc += wheel;
}

void edit_begin_tick(void) {
    P.wheel = P.wheel_acc;
    P.wheel_acc = 0;
}

// --- Postfach ----------------------------------------------------------------------------------
#define MAIL_CAP (64 * 1024)
#define MAIL_SEP "\n\x1e"

typedef struct {
    char **msg;
    size_t *len;
    int n, cap, head;   // Ringpuffer: msg[(head + i) % cap]
    size_t bytes;
    int dropped;
} mailbox;

static mailbox BOX[2];   // 0 = Eingang (Plattform -> Lua), 1 = Ausgang (Lua -> Plattform)
static char *recv_buf;

static void mail_drop_oldest(mailbox *b) {
    int i = b->head;
    b->bytes -= b->len[i];
    free(b->msg[i]);
    b->msg[i] = NULL;
    b->head = (b->head + 1) % b->cap;
    b->n--;
    b->dropped++;
}

static void mail_push(mailbox *b, const char *s, size_t n) {
    if (n > MAIL_CAP) { b->dropped++; return; }
    while (b->n && b->bytes + n > MAIL_CAP) mail_drop_oldest(b);
    if (b->n == b->cap) {   // wachsen: Ringpuffer linear umkopieren
        int nc = b->cap ? b->cap * 2 : 64;
        char **m = malloc(sizeof *m * (size_t)nc);
        size_t *l = malloc(sizeof *l * (size_t)nc);
        if (!m || !l) { free(m); free(l); b->dropped++; return; }
        for (int i = 0; i < b->n; i++) { m[i] = b->msg[(b->head + i) % b->cap]; l[i] = b->len[(b->head + i) % b->cap]; }
        free(b->msg); free(b->len);
        b->msg = m; b->len = l; b->cap = nc; b->head = 0;
    }
    char *c = malloc(n + 1);
    if (!c) { b->dropped++; return; }
    memcpy(c, s, n);
    c[n] = 0;
    int i = (b->head + b->n) % b->cap;
    b->msg[i] = c;
    b->len[i] = n;
    b->n++;
    b->bytes += n;
}

void dg_mail_send(const char *msg) {
    if (msg) mail_push(&BOX[0], msg, strlen(msg));
}

const char *dg_mail_recv(void) {
    mailbox *b = &BOX[1];
    free(recv_buf);
    recv_buf = NULL;
    size_t total = b->bytes + (size_t)(b->n ? b->n - 1 : 0) * 2 + 1;
    recv_buf = malloc(total);
    if (!recv_buf) return "";
    char *o = recv_buf;
    for (int k = 0; k < b->n; k++) {
        int i = (b->head + k) % b->cap;
        if (k) { memcpy(o, MAIL_SEP, 2); o += 2; }
        memcpy(o, b->msg[i], b->len[i]);
        o += b->len[i];
        free(b->msg[i]);
        b->msg[i] = NULL;
    }
    *o = 0;
    b->n = 0; b->head = 0; b->bytes = 0;
    return recv_buf;
}

int dg_mail_dropped(int dir) {
    mailbox *b = &BOX[dir ? 1 : 0];
    int d = b->dropped;
    b->dropped = 0;
    return d;
}

// --- Lua: Zeiger und Postfach ------------------------------------------------------------------
static int l_pointer(lua_State *L) {
    if (!P.seen) { lua_pushnil(L); return 1; }
    lua_pushnumber(L, P.x / dg_k);  // Plattform liefert Bildpixel; Lua sieht logische Koordinaten (HD-Modus)
    lua_pushnumber(L, P.y / dg_k);
    lua_pushinteger(L, P.buttons);
    lua_pushinteger(L, P.wheel);
    lua_pushboolean(L, P.x >= 0 && P.y >= 0 && P.x < dg_w && P.y < dg_h);
    return 5;
}

static int l_inbox(lua_State *L) {
    mailbox *b = &BOX[0];
    lua_createtable(L, b->n, 0);
    for (int k = 0; k < b->n; k++) {
        int i = (b->head + k) % b->cap;
        lua_pushlstring(L, b->msg[i], b->len[i]);
        lua_rawseti(L, -2, k + 1);
        free(b->msg[i]);
        b->msg[i] = NULL;
    }
    b->n = 0; b->head = 0; b->bytes = 0;
    lua_pushinteger(L, dg_mail_dropped(0));
    return 2;
}

static int l_outbox(lua_State *L) {
    size_t n;
    const char *s = luaL_checklstring(L, 1, &n);
    mail_push(&BOX[1], s, n);
    lua_pushboolean(L, 1);
    return 1;
}

// --- dg.decode: Lua-Tabellen-Literal ohne Ausführen ---------------------------------------------
// Grammatik (Teilmenge von Lua): wert = tabelle | "text" | 'text' | zahl | true | false | nil
// tabelle = { [feld {, | ; feld} [, | ;]] }, feld = name = wert | [wert] = wert | wert. Optional "return" davor.
#define DEC_DEPTH 32
#define DEC_NODES 200000

typedef struct {
    const char *p, *end, *start;
    int nodes;
    char err[96];
} dec;

static void dec_ws(dec *d) {
    for (;;) {
        while (d->p < d->end && (*d->p == ' ' || *d->p == '\t' || *d->p == '\n' || *d->p == '\r')) d->p++;
        if (d->end - d->p >= 2 && d->p[0] == '-' && d->p[1] == '-') {   // Kommentar bis Zeilenende
            while (d->p < d->end && *d->p != '\n') d->p++;
            continue;
        }
        return;
    }
}

static bool dec_fail(dec *d, const char *msg) {
    if (!d->err[0]) snprintf(d->err, sizeof d->err, "%s (Zeichen %d)", msg, (int)(d->p - d->start) + 1);
    return false;
}

static bool is_name0(char c) { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_'; }
static bool is_name1(char c) { return is_name0(c) || (c >= '0' && c <= '9'); }

static bool dec_value(lua_State *L, dec *d, int depth);

static bool dec_string(lua_State *L, dec *d) {
    char q = *d->p++;
    luaL_Buffer b;
    luaL_buffinit(L, &b);
    while (d->p < d->end && *d->p != q) {
        char c = *d->p++;
        if (c == '\n') return dec_fail(d, "Zeilenumbruch im Text");
        if (c != '\\') { luaL_addchar(&b, c); continue; }
        if (d->p >= d->end) break;
        c = *d->p++;
        switch (c) {
            case 'n': luaL_addchar(&b, '\n'); break;
            case 't': luaL_addchar(&b, '\t'); break;
            case 'r': luaL_addchar(&b, '\r'); break;
            case 'a': luaL_addchar(&b, '\a'); break;
            case 'b': luaL_addchar(&b, '\b'); break;
            case 'f': luaL_addchar(&b, '\f'); break;
            case 'v': luaL_addchar(&b, '\v'); break;
            case '\\': case '"': case '\'': case '\n': luaL_addchar(&b, c); break;
            case 'x': {
                int v = 0;
                for (int k = 0; k < 2; k++) {
                    char h = d->p < d->end ? *d->p++ : 0;
                    int x = h >= '0' && h <= '9' ? h - '0' : h >= 'a' && h <= 'f' ? h - 'a' + 10 : h >= 'A' && h <= 'F' ? h - 'A' + 10 : -1;
                    if (x < 0) return dec_fail(d, "\\x braucht zwei Hexziffern");
                    v = v * 16 + x;
                }
                luaL_addchar(&b, (char)v);
                break;
            }
            default:
                if (c >= '0' && c <= '9') {
                    int v = c - '0';
                    for (int k = 0; k < 2 && d->p < d->end && *d->p >= '0' && *d->p <= '9'; k++) v = v * 10 + (*d->p++ - '0');
                    if (v > 255) return dec_fail(d, "\\ddd zu groß");
                    luaL_addchar(&b, (char)v);
                } else return dec_fail(d, "unbekannte Escape-Folge");
        }
    }
    if (d->p >= d->end) return dec_fail(d, "Text nicht abgeschlossen");
    d->p++;
    luaL_pushresult(&b);
    return true;
}

static bool dec_number(lua_State *L, dec *d) {
    char buf[64];
    int n = 0;
    if (*d->p == '-' || *d->p == '+') buf[n++] = *d->p++;
    while (d->p < d->end && n < 62) {
        char c = *d->p;
        bool exp_sign = (c == '-' || c == '+') && n > 0 && (buf[n - 1] == 'e' || buf[n - 1] == 'E' || buf[n - 1] == 'p' || buf[n - 1] == 'P');
        if (!(is_name1(c) || c == '.' || exp_sign)) break;
        buf[n++] = c;
        d->p++;
    }
    buf[n] = 0;
    if (!lua_stringtonumber(L, buf)) return dec_fail(d, "ungültige Zahl");
    if (lua_type(L, -1) == LUA_TNUMBER && !lua_isinteger(L, -1)) {
        lua_Number v = lua_tonumber(L, -1);
        if (!(v > -1e15 && v < 1e15)) { lua_pop(L, 1); return dec_fail(d, "Zahl außerhalb des Bereichs"); }
    }
    return true;
}

static bool dec_table(lua_State *L, dec *d, int depth) {
    if (depth >= DEC_DEPTH) return dec_fail(d, "zu tief verschachtelt");
    d->p++;   // {
    lua_newtable(L);
    lua_Integer idx = 1;
    for (;;) {
        dec_ws(d);
        if (d->p >= d->end) return dec_fail(d, "'}' fehlt");
        if (*d->p == '}') { d->p++; return true; }
        if (++d->nodes > DEC_NODES) return dec_fail(d, "zu viele Einträge");
        if (*d->p == '[') {
            d->p++;
            dec_ws(d);
            if (!dec_value(L, d, depth + 1)) return false;
            if (lua_isnil(L, -1)) return dec_fail(d, "Schlüssel nil");
            if (lua_type(L, -1) == LUA_TNUMBER && lua_tonumber(L, -1) != lua_tonumber(L, -1)) return dec_fail(d, "Schlüssel NaN");
            dec_ws(d);
            if (d->p >= d->end || *d->p != ']') return dec_fail(d, "']' fehlt");
            d->p++;
            dec_ws(d);
            if (d->p >= d->end || *d->p != '=') return dec_fail(d, "'=' fehlt");
            d->p++;
            dec_ws(d);
            if (!dec_value(L, d, depth + 1)) return false;
            lua_rawset(L, -3);
        } else if (is_name0(*d->p)) {
            const char *s = d->p;
            while (d->p < d->end && is_name1(*d->p)) d->p++;
            size_t n = (size_t)(d->p - s);
            dec_ws(d);
            bool kw = (n == 4 && !memcmp(s, "true", 4)) || (n == 5 && !memcmp(s, "false", 5)) || (n == 3 && !memcmp(s, "nil", 3));
            if (d->p < d->end && *d->p == '=' && !(d->end - d->p >= 2 && d->p[1] == '=') && !kw) {
                d->p++;
                dec_ws(d);
                lua_pushlstring(L, s, n);
                if (!dec_value(L, d, depth + 1)) return false;
                lua_rawset(L, -3);
            } else {   // Wert true/false/nil an Position
                d->p = s;
                if (!dec_value(L, d, depth + 1)) return false;
                lua_rawseti(L, -2, idx++);
            }
        } else {
            if (!dec_value(L, d, depth + 1)) return false;
            lua_rawseti(L, -2, idx++);
        }
        dec_ws(d);
        if (d->p < d->end && (*d->p == ',' || *d->p == ';')) { d->p++; continue; }
        dec_ws(d);
        if (d->p < d->end && *d->p == '}') continue;
        return dec_fail(d, "',' oder '}' erwartet");
    }
}

static bool dec_value(lua_State *L, dec *d, int depth) {
    dec_ws(d);
    if (d->p >= d->end) return dec_fail(d, "Wert fehlt");
    if (!lua_checkstack(L, 4)) return dec_fail(d, "Stapel voll");
    char c = *d->p;
    if (c == '{') return dec_table(L, d, depth);
    if (c == '"' || c == '\'') return dec_string(L, d);
    if ((c >= '0' && c <= '9') || c == '-' || c == '+' || c == '.') return dec_number(L, d);
    if (is_name0(c)) {
        const char *s = d->p;
        while (d->p < d->end && is_name1(*d->p)) d->p++;
        size_t n = (size_t)(d->p - s);
        if (n == 4 && !memcmp(s, "true", 4)) { lua_pushboolean(L, 1); return true; }
        if (n == 5 && !memcmp(s, "false", 5)) { lua_pushboolean(L, 0); return true; }
        if (n == 3 && !memcmp(s, "nil", 3)) { lua_pushnil(L); return true; }
        d->p = s;
        return dec_fail(d, "unbekannter Name (nur true/false/nil)");
    }
    return dec_fail(d, "unerwartetes Zeichen");
}

static int l_decode(lua_State *L) {
    size_t n;
    const char *s = luaL_checklstring(L, 1, &n);
    dec d = {s, s + n, s, 0, {0}};
    int top = lua_gettop(L);
    dec_ws(&d);
    if (d.end - d.p >= 6 && !memcmp(d.p, "return", 6) && (d.end - d.p == 6 || !is_name1(d.p[6]))) d.p += 6;
    bool ok = dec_value(L, &d, 0);
    if (ok) {
        dec_ws(&d);
        if (d.p < d.end) ok = dec_fail(&d, "Text nach dem Wert");
    }
    if (!ok) {
        lua_settop(L, top);
        lua_pushnil(L);
        lua_pushstring(L, d.err);
        return 2;
    }
    return 1;
}

// --- dg.encode -----------------------------------------------------------------------------------
// Eigener Textpuffer statt luaL_Buffer: beim Durchlaufen der Tabellen liegen Schlüssel/Werte auf dem Stapel.
typedef struct { char *p; size_t n, cap; bool oom; } sbuf;

static void sb_add(sbuf *b, const char *s, size_t n) {
    if (b->oom) return;
    if (b->n + n + 1 > b->cap) {
        size_t nc = b->cap ? b->cap * 2 : 256;
        while (nc < b->n + n + 1) nc *= 2;
        char *q = realloc(b->p, nc);
        if (!q) { b->oom = true; return; }
        b->p = q; b->cap = nc;
    }
    memcpy(b->p + b->n, s, n);
    b->n += n;
}
static void sb_str(sbuf *b, const char *s) { sb_add(b, s, strlen(s)); }
static void sb_chr(sbuf *b, char c) { sb_add(b, &c, 1); }

static void enc_string(sbuf *b, const char *s, size_t n) {
    sb_chr(b, '"');
    for (size_t i = 0; i < n; i++) {
        unsigned char c = (unsigned char)s[i];
        if (c == '"' || c == '\\') { sb_chr(b, '\\'); sb_chr(b, (char)c); }
        else if (c == '\n') sb_str(b, "\\n");
        else if (c == '\r') sb_str(b, "\\r");
        else if (c == '\t') sb_str(b, "\\t");
        else if (c < 32 || c == 127) { char t[8]; snprintf(t, sizeof t, "\\%d", c); sb_str(b, t); }
        else sb_chr(b, (char)c);
    }
    sb_chr(b, '"');
}

static bool is_ident(const char *s, size_t n) {
    static const char *const kw[] = {"and", "break", "do", "else", "elseif", "end", "false", "for", "function", "goto", "if", "in",
                                     "local", "nil", "not", "or", "repeat", "return", "then", "true", "until", "while", NULL};
    if (!n || !is_name0(s[0])) return false;
    for (size_t i = 1; i < n; i++) if (!is_name1(s[i])) return false;
    for (const char *const *k = kw; *k; k++) if (strlen(*k) == n && !memcmp(*k, s, n)) return false;
    return true;
}

static void enc_value(lua_State *L, sbuf *b, int idx, int depth) {
    char t[48];
    switch (lua_type(L, idx)) {
        case LUA_TNUMBER:
            if (lua_isinteger(L, idx)) snprintf(t, sizeof t, LUA_INTEGER_FMT, (LUAI_UACINT)lua_tointeger(L, idx));
            else {
                lua_Number v = lua_tonumber(L, idx);
                if (v != v || v > 1e300 || v < -1e300) snprintf(t, sizeof t, "0");
                else snprintf(t, sizeof t, "%.9g", (double)v);
            }
            sb_str(b, t);
            break;
        case LUA_TBOOLEAN: sb_str(b, lua_toboolean(L, idx) ? "true" : "false"); break;
        case LUA_TSTRING: { size_t n; const char *s = lua_tolstring(L, idx, &n); enc_string(b, s, n); break; }
        case LUA_TTABLE: {
            if (depth >= DEC_DEPTH || !lua_checkstack(L, 4)) { sb_str(b, "nil"); break; }
            idx = lua_absindex(L, idx);
            sb_chr(b, '{');
            lua_Integer n = (lua_Integer)lua_rawlen(L, idx);
            bool first = true;
            for (lua_Integer i = 1; i <= n; i++) {
                if (!first) sb_chr(b, ',');
                first = false;
                lua_rawgeti(L, idx, i);
                enc_value(L, b, -1, depth + 1);
                lua_pop(L, 1);
            }
            lua_pushnil(L);
            while (lua_next(L, idx)) {
                int kt = lua_type(L, -2), vt = lua_type(L, -1);
                bool seq = kt == LUA_TNUMBER && lua_isinteger(L, -2) && lua_tointeger(L, -2) >= 1 && lua_tointeger(L, -2) <= n;
                bool ok_v = vt == LUA_TNUMBER || vt == LUA_TSTRING || vt == LUA_TBOOLEAN || vt == LUA_TTABLE;
                bool ok_k = kt == LUA_TNUMBER || kt == LUA_TSTRING || kt == LUA_TBOOLEAN;
                if (!seq && ok_v && ok_k) {
                    if (!first) sb_chr(b, ',');
                    first = false;
                    size_t kn = 0;
                    const char *ks = kt == LUA_TSTRING ? lua_tolstring(L, -2, &kn) : NULL;
                    if (ks && is_ident(ks, kn)) sb_add(b, ks, kn);
                    else { sb_chr(b, '['); enc_value(L, b, -2, depth + 1); sb_chr(b, ']'); }
                    sb_chr(b, '=');
                    enc_value(L, b, -1, depth + 1);
                }
                lua_pop(L, 1);   // Wert weg, Schlüssel bleibt für lua_next
            }
            sb_chr(b, '}');
            break;
        }
        default: sb_str(b, "nil");
    }
}

static int l_encode(lua_State *L) {
    luaL_checkany(L, 1);
    lua_settop(L, 1);
    sbuf b = {0};
    enc_value(L, &b, 1, 0);
    if (b.oom) { free(b.p); return luaL_error(L, "dg.encode: kein Speicher"); }
    lua_pushlstring(L, b.p ? b.p : "", b.n);
    free(b.p);
    return 1;
}

// --- vox.pick / vox.patch ----------------------------------------------------------------------
static float fin(lua_Number v) { return v == v && v < 1e7 && v > -1e7 ? (float)v : 0.0f; }

static int l_voxpick(lua_State *L) {
    float mx, my, mz;
    int what;
    if (!vox_pick(fin(luaL_checknumber(L, 1)) * dg_k, fin(luaL_checknumber(L, 2)) * dg_k, &mx, &my, &mz, &what)) { lua_pushnil(L); return 1; }
    lua_pushnumber(L, mx);
    lua_pushnumber(L, my);
    lua_pushnumber(L, mz);
    lua_pushstring(L, what == 1 ? "ceil" : what == 2 ? "wall" : "floor");
    return 4;
}

static int l_voxray(lua_State *L) {
    float o[3], d[3];
    if (!vox_ray(fin(luaL_checknumber(L, 1)), fin(luaL_checknumber(L, 2)), o, d)) { lua_pushnil(L); return 1; }
    for (int i = 0; i < 3; i++) lua_pushnumber(L, o[i]);
    for (int i = 0; i < 3; i++) lua_pushnumber(L, d[i]);
    return 6;
}

static int opt_int(lua_State *L, int t, const char *k, int def) {
    lua_getfield(L, t, k);
    int v = lua_isnumber(L, -1) ? (int)lua_tointeger(L, -1) : def;
    if (lua_isnumber(L, -1) && !lua_isinteger(L, -1)) v = (int)floor(lua_tonumber(L, -1));
    lua_pop(L, 1);
    return v;
}

static int l_voxpatch(lua_State *L) {
    luaL_checktype(L, 1, LUA_TTABLE);
    int x = opt_int(L, 1, "x", 0), y = opt_int(L, 1, "y", 0), w = opt_int(L, 1, "w", 0), h = opt_int(L, 1, "h", 0);
    lua_getfield(L, 1, "ceil");
    int layer = lua_toboolean(L, -1) ? 1 : 0;
    lua_pop(L, 1);
    lua_getfield(L, 1, "water");   // Wasser: data = RGBA (R = Oberfläche, G/B = Strömung, 128 = still)
    if (lua_toboolean(L, -1)) layer = 2;
    lua_pop(L, 1);
    if (w <= 0 || h <= 0 || w > 1024 || h > 1024) { lua_pushnil(L); lua_pushstring(L, "vox.patch: w/h ungültig"); return 2; }
    size_t n = (size_t)w * (size_t)h;
    const char *err = NULL;
    lua_getfield(L, 1, "material");   // Wandtextur: material = w·h Bytes (Material-ID je Texel, 0 = automatisch) -> Schicht 3
    if (lua_type(L, -1) == LUA_TSTRING) {
        size_t ml;
        const char *ms = lua_tolstring(L, -1, &ml);
        uint8_t *rgba = ml == n ? malloc(n * 4) : NULL;
        if (ml != n) err = "vox.patch: material muss w·h Bytes haben";
        else if (!rgba) err = "vox.patch: kein Speicher";
        else {
            for (size_t i = 0; i < n; i++) { rgba[4 * i] = (uint8_t)ms[i]; rgba[4 * i + 1] = rgba[4 * i + 2] = 0; rgba[4 * i + 3] = 255; }
            err = vox_patch(3, x, y, w, h, rgba);
            free(rgba);
        }
        lua_pop(L, 1);
        if (err) { lua_pushnil(L); lua_pushstring(L, err); return 2; }
        lua_pushboolean(L, 1);
        return 1;
    }
    lua_pop(L, 1);
    lua_getfield(L, 1, "data");
    if (lua_type(L, -1) == LUA_TSTRING) {
        size_t len;
        const char *s = lua_tolstring(L, -1, &len);
        err = len != n * 4 ? "vox.patch: data muss w·h·4 Bytes (RGBA) haben" : vox_patch(layer, x, y, w, h, (const uint8_t *)s);
    } else {
        lua_getfield(L, 1, "height");
        lua_getfield(L, 1, "color");
        size_t hl = 0, cl = 0;
        const char *hs = lua_type(L, -2) == LUA_TSTRING ? lua_tolstring(L, -2, &hl) : NULL;
        const char *cs = lua_type(L, -1) == LUA_TSTRING ? lua_tolstring(L, -1, &cl) : NULL;
        if (!hs || hl != n || !cs || cl != n * 3) err = "vox.patch: data (w·h·4) oder height (w·h) + color (w·h·3) fehlt";
        else {
            uint8_t *rgba = malloc(n * 4);
            if (!rgba) err = "vox.patch: kein Speicher";
            else {
                for (size_t i = 0; i < n; i++) {
                    rgba[4 * i] = (uint8_t)cs[3 * i]; rgba[4 * i + 1] = (uint8_t)cs[3 * i + 1]; rgba[4 * i + 2] = (uint8_t)cs[3 * i + 2];
                    rgba[4 * i + 3] = (uint8_t)hs[i];
                }
                err = vox_patch(layer, x, y, w, h, rgba);
                free(rgba);
            }
        }
        lua_pop(L, 2);
    }
    lua_pop(L, 1);
    if (err) { lua_pushnil(L); lua_pushstring(L, err); return 2; }
    lua_pushboolean(L, 1);
    return 1;
}

// vox.waterpatch{x=, y=, w=, h=, data="RGBA…"} = vox.patch{…, water=true}: Wasserschicht live ändern (Editor)
static int l_voxwaterpatch(lua_State *L) {
    luaL_checktype(L, 1, LUA_TTABLE);
    lua_pushboolean(L, 1);
    lua_setfield(L, 1, "water");
    return l_voxpatch(L);
}

// --- ray.pick ----------------------------------------------------------------------------------
// ray.pick(sx, sy) -> cx, cy, "wall"|"floor"|"ceil", side, u, v, z, teil ("floor"|"slab"|"ceil"|"wall"|"door"), wx, wy
static int l_raypick(lua_State *L) {
    static const char *const part[] = {"floor", "slab", "ceil", "wall", "door", "liquid"};
    ray_hit3 h;
    if (!ray_pick3(fin(luaL_checknumber(L, 1)) * dg_k, fin(luaL_checknumber(L, 2)) * dg_k, &h)) { lua_pushnil(L); return 1; }
    lua_pushinteger(L, h.cx);
    lua_pushinteger(L, h.cy);
    lua_pushstring(L, h.what == 1 ? "floor" : h.what == 2 ? "ceil" : "wall");
    lua_pushinteger(L, h.what ? -1 : h.side);
    lua_pushnumber(L, h.u);
    lua_pushnumber(L, h.v);
    lua_pushnumber(L, h.z);
    lua_pushstring(L, part[h.part < 0 || h.part > 5 ? 0 : h.part]);
    lua_pushnumber(L, h.x);
    lua_pushnumber(L, h.y);
    return 10;
}

// --- Anmelden ----------------------------------------------------------------------------------
static void add_fn(lua_State *L, const char *table, const char *name, lua_CFunction fn) {
    if (lua_getglobal(L, table) == LUA_TTABLE) {
        lua_pushcfunction(L, fn);
        lua_setfield(L, -2, name);
    }
    lua_pop(L, 1);
}

void edit_lua_open(lua_State *L) {
    add_fn(L, "dg", "pointer", l_pointer);
    add_fn(L, "dg", "inbox", l_inbox);
    add_fn(L, "dg", "outbox", l_outbox);
    add_fn(L, "dg", "decode", l_decode);
    add_fn(L, "dg", "encode", l_encode);
    add_fn(L, "vox", "pick", l_voxpick);
    add_fn(L, "vox", "ray", l_voxray);
    add_fn(L, "vox", "patch", l_voxpatch);
    add_fn(L, "vox", "waterpatch", l_voxwaterpatch);
    add_fn(L, "ray", "pick", l_raypick);
}
