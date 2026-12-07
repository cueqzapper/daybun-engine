// Browser adapter: the same dgcore renderer, sandbox and unmodified Lua games.
// It reproduces the console's app loop from launch.sh: the Daybun shell starts a game with
// dg.launch(id); when the game quits (dg.quit or MENU) the shell comes back.
#include <emscripten.h>
#include <emscripten/html5.h>
#include <SDL2/SDL.h>
#include <stdio.h>
#include <stdarg.h>
#include <string.h>
#include <unistd.h>
#include "../src/dg.h"
#include "../src/dg_gfx.h"
#include "../src/dg_lua.h"
#include "../src/dg_audio.h"
#include "../src/dg_edit.h"
#include "../src/dg_vox.h"
#include "../src/dg_ray.h"
#include "../src/dg_g3d.h"
#include <stdlib.h>

#define SHELL "daybun"
#define NEXT_FILE "/tmp/dg_next"

static dg_game *game;
static dg_input input;
static dg_stats stats;
static char current[32];
static const char *startup_error;
static float master = 0.7f;
static bool audio_ready;
// dg Studio: dg.args für den nächsten Start (web_set_args). Die Website ruft das nie auf,
// dann bleibt studio_argc 0 und alles verhält sich wie bisher.
static char studio_args[1024];
static char *studio_argv[16];
static int studio_argc;
// Level aus dg.launch(id, {level = …}) (Zeile 3 von NEXT_FILE): gilt nur für den nächsten Start
static char launch_level[64];
static char *launch_argv[2];
// Spielpaket fehlt noch (Web-Player lädt je Spiel ein eigenes Datenpaket, engine/web/build.py): web_tick gibt 3
// zurück, player.js lädt das Paket vollständig ins Dateisystem und startet dann web_launch_pending().
static char pending[32], pending_level[64];

void dg_log(const char *fmt, ...) {
    va_list ap; va_start(ap, fmt); vfprintf(stdout, fmt, ap); va_end(ap); fputc('\n', stdout);
}
void dg_rumble(int ms, int strength) {
    emscripten_vibrate(SDL_min(ms * strength / 2, 200));   // phones only, ignored elsewhere
}
double dg_time_ms(void) { return emscripten_get_now(); }

static bool game_exists(const char *id) {
    char path[64];
    snprintf(path, sizeof path, "/games/%s/main.lua", id);
    return access(path, F_OK) == 0;
}

// Every program starts fresh, like a new dgrun process on the console.
static bool open_game(const char *id) {
    if (game) { game_suspend(game); game_close(game); game = NULL; }   // Stand fürs Fortsetzen ablegen
    // Gerät offen lassen und nur die Stimmen leeren: Schließen + neu Öffnen ließ im Browser den alten
    // ScriptProcessor noch einmal in freigegebenen Speicher mischen ("memory access out of bounds" bei schnellem Neustart)
    if (audio_ready) audio_stop_all();
    else audio_ready = audio_open(22050, "sdl", NULL);
    audio_master(master);
    memset(&input, 0, sizeof input); memset(&stats, 0, sizeof stats);
    startup_error = NULL;
    bool shell = !strcmp(id, SHELL);
    game_set_system(shell, NEXT_FILE);
    // Fortsetzen wie auf der Konsole: nicht in der Shell/im Studio; Level-Wahl startet frisch, speichert aber beim Verlassen
    game_set_resume(shell || studio_argc ? 0 : launch_level[0] ? 1 : 2);
    if (studio_argc) game_set_args(studio_argc, studio_argv);
    else if (launch_level[0]) {   // wie launch.sh auf der Konsole: --arg level=<name> --arg skip=1
        launch_argv[0] = launch_level; launch_argv[1] = "skip=1";
        game_set_args(2, launch_argv);
    } else game_set_args(0, NULL);
    snprintf(current, sizeof current, "%s", id);
    char dir[64];
    snprintf(dir, sizeof dir, "/games/%s", id);
    game = game_open(dir);
    if (!game) { startup_error = "Could not start this game."; return false; }
    return game_error(game) == NULL;
}

// Boots the console: the Daybun shell, or a game directly (MENU still leads back to the shell).
EMSCRIPTEN_KEEPALIVE int web_boot(const char *id) {
    static bool sdl;
    if (!sdl) { SDL_Init(SDL_INIT_AUDIO); sdl = true; }
    remove(NEXT_FILE);
    return open_game(id && *id && game_exists(id) ? id : SHELL);
}

EMSCRIPTEN_KEEPALIVE void web_button(int button, int down) {
    if (button < 0 || button >= DG_BTN_COUNT) return;
    if (down && !input.down[button]) input.pressed[button] = true;
    input.down[button] = down != 0;
}

// Relative mouse motion and browser modifiers are sampled with the next simulation tick.
EMSCRIPTEN_KEEPALIVE void web_aim(float dx, float dy, int modifiers, int weapon) {
    input.look_x = dx;
    input.look_y = dy;
    input.sprint = (modifiers & 1) != 0;
    input.crouch = (modifiers & 2) != 0;
    input.weapon_select = weapon >= 1 && weapon <= 4 ? weapon : 0;
}

// 1 = running, 2 = switched program (shell <-> game), 3 = game package missing (web_pending), 0 = error (see web_error)
EMSCRIPTEN_KEEPALIVE int web_tick(void) {
    if (!game) return 0;
    // MENU leaves a game, as the platform does on the console. The shell has no OS to go back to.
    if (input.pressed[DG_BTN_MENU] && strcmp(current, SHELL)) { open_game(SHELL); return 2; }
    stats.fps = 60; stats.tick++;
    bool ok = game_tick(game, &input, &stats);
    input.look_x = input.look_y = 0;
    input.weapon_select = 0;
    memset(input.pressed, 0, sizeof input.pressed);
    if (game_wants_quit(game)) {
        char next[32] = {0}, where[16] = {0}, lvl[64] = {0};
        FILE *f = fopen(NEXT_FILE, "r");
        if (f) {
            if (!fgets(next, sizeof next, f)) next[0] = 0;
            if (!fgets(where, sizeof where, f)) where[0] = 0;   // "local" (Cloud-Spiele gibt es im Browser nicht)
            if (!fgets(lvl, sizeof lvl, f)) lvl[0] = 0;          // optional "level=<name>" (dg.launch)
            fclose(f); remove(NEXT_FILE);
        }
        next[strcspn(next, "\r\n")] = 0;
        lvl[strcspn(lvl, "\r\n")] = 0;
        bool lvl_ok = !strncmp(lvl, "level=", 6) && lvl[6];
        for (const char *c = lvl + 6; lvl_ok && *c; c++)
            if (!((*c >= 'a' && *c <= 'z') || (*c >= '0' && *c <= '9') || *c == '_' || *c == '-')) lvl_ok = false;
        bool id_ok = next[0] != 0;
        for (const char *c = next; *c; c++)
            if (!((*c >= 'a' && *c <= 'z') || (*c >= '0' && *c <= '9') || *c == '_')) id_ok = false;
        if (id_ok && strcmp(next, SHELL) && !game_exists(next)) {   // Paket nachladen lassen, Shell bleibt bis dahin offen
            snprintf(pending, sizeof pending, "%s", next);
            snprintf(pending_level, sizeof pending_level, "%s", lvl_ok ? lvl : "");
            return 3;
        }
        snprintf(launch_level, sizeof launch_level, "%s", lvl_ok ? lvl : "");
        open_game(next[0] && game_exists(next) ? next : SHELL);
        launch_level[0] = 0;
        return 2;
    }
    return ok ? 1 : 0;
}

// Nachzuladendes Spiel nach web_tick() == 3 ("" = keins)
EMSCRIPTEN_KEEPALIVE const char *web_pending(void) { return pending; }
// Paket liegt vollständig im Dateisystem (ok = 1) oder kam nicht (ok = 0, zurück in die Shell): Spiel starten wie dg.launch
EMSCRIPTEN_KEEPALIVE int web_launch_pending(int ok) {
    if (!pending[0]) return game != NULL && game_error(game) == NULL;
    const char *id = ok && game_exists(pending) ? pending : SHELL;
    snprintf(launch_level, sizeof launch_level, "%s", id == pending ? pending_level : "");
    bool started = open_game(id);
    launch_level[0] = 0;
    pending[0] = pending_level[0] = 0;
    return started;
}

// Seite wird verlassen/versteckt: Stand fürs Fortsetzen ablegen (das Spiel läuft danach normal weiter)
EMSCRIPTEN_KEEPALIVE void web_suspend(void) { if (game && strcmp(current, SHELL)) game_suspend(game); }

EMSCRIPTEN_KEEPALIVE uint32_t *web_framebuffer(void) { return dg_fb_main; }
// Bildgröße des laufenden Spiels: 320×240 oder native 640×480 (gfx.screen)
EMSCRIPTEN_KEEPALIVE int web_screen_w(void) { return dg_w; }
EMSCRIPTEN_KEEPALIVE int web_screen_h(void) { return dg_h; }
// Bildpixel je Spielpixel (HD-Modus: 2 bei Pixelspielen, 1 bei nativer Auflösung wie Filibuster) – Player: knackig vs. weich
EMSCRIPTEN_KEEPALIVE int web_screen_k(void) { return dg_k; }
EMSCRIPTEN_KEEPALIVE const char *web_current(void) { return current; }
EMSCRIPTEN_KEEPALIVE void web_mute(int mute) { master = mute ? 0.0f : 0.7f; audio_master(master); }
EMSCRIPTEN_KEEPALIVE const char *web_error(void) {
    return startup_error ? startup_error : game ? game_error(game) : "Game not loaded.";
}

// Sprache der Seite (en, de, fr, …) als Vorgabe für dg.deflang. Eine in der Shell gewählte
// Sprache (daybun/save.txt "lang") hat Vorrang, --arg lang=… (web_set_args) auch.
EMSCRIPTEN_KEEPALIVE void web_set_lang(const char *code) { game_set_lang(code); }

// dg Studio (additiv): "k=v"-Zeilen (getrennt durch \n) als dg.args für den nächsten web_boot.
// Leerer Text löscht die Argumente.
EMSCRIPTEN_KEEPALIVE void web_set_args(const char *lines) {
    snprintf(studio_args, sizeof studio_args, "%s", lines ? lines : "");
    studio_argc = 0;
    for (char *p = studio_args; *p && studio_argc < (int)(sizeof studio_argv / sizeof *studio_argv);) {
        char *end = strchr(p, '\n');
        if (end) *end = 0;
        if (strchr(p, '=')) studio_argv[studio_argc++] = p;
        if (!end) break;
        p = end + 1;
    }
}

// --- dg Studio: Live-3D-Editoren (additiv; docs/editor/EDITOR-3D.md „Engine-API“) -----------------------------
// Zeiger in Framebuffer-Pixeln (buttons 1 links, 2 rechts, 4 Mitte; wheel + = Rad nach vorn/oben, je Tick summiert)
EMSCRIPTEN_KEEPALIVE void web_pointer(float x, float y, int buttons, int wheel) { dg_pointer_set(x, y, buttons, wheel); }
// Postfach: web_send -> dg.inbox(); dg.outbox(text) -> web_recv() (alle seit dem letzten Aufruf, getrennt durch "\n\x1e")
EMSCRIPTEN_KEEPALIVE void web_send(const char *msg) { dg_mail_send(msg); }
EMSCRIPTEN_KEEPALIVE const char *web_recv(void) { return dg_mail_recv(); }
EMSCRIPTEN_KEEPALIVE int web_mail_dropped(int dir) { return dg_mail_dropped(dir); }   // 0 Eingang, 1 Ausgang
// Voxel: Bildpunkt -> Kartenpunkt (out: mx, my, z), 1 = Treffer, 0 = Himmel
EMSCRIPTEN_KEEPALIVE int web_vox_pick(float sx, float sy, float *out) {
    float x, y, z;
    int what;
    if (!vox_pick(sx, sy, &x, &y, &z, &what)) return 0;
    out[0] = x; out[1] = y; out[2] = z;
    return 1;
}
// Voxel: Sichtstrahl durch den Bildpunkt (out: ox, oy, oz, dx, dy, dz; Punkt = o + t·d), 1 = ok
EMSCRIPTEN_KEEPALIVE int web_vox_ray(float sx, float sy, float *out) { return vox_ray(sx, sy, out, out + 3); }
// Voxel: Weltpunkt -> Bildpunkt mit der Kamera des letzten Bildes (out: sx, sy, Pixel je Einheit, Tiefe), 0 = hinter der Kamera
EMSCRIPTEN_KEEPALIVE int web_vox_project(float x, float y, float z, float *out) { return vox_project(x, y, z, out, out + 1, out + 2, out + 3); }
// Voxel: Rechteck (RGBA, A = Höhe) in Stufe 0 schreiben, layer 0 Boden / 1 Decke. 1 = ok, 0 = Fehler (web_vox_error)
static const char *vox_err = "";
EMSCRIPTEN_KEEPALIVE int web_vox_patch(int layer, int x0, int y0, int w, int h, const uint8_t *rgba) {
    const char *e = vox_patch(layer, x0, y0, w, h, rgba);
    vox_err = e ? e : "";
    return e == NULL;
}
EMSCRIPTEN_KEEPALIVE const char *web_vox_error(void) { return vox_err; }
// Raycaster: Bildpunkt -> Zelle mit der Kamera des letzten ray.render (out: cx, cy, what 0 Wand/1 Boden/2 Decke, side
// 0 W/1 O/2 N/3 S/-1, u, v), 1 = Treffer. Weltpunkt -> Bildpunkt (out: sx, sy, Pixel je Einheit, Tiefe), 0 = hinter der Kamera.
EMSCRIPTEN_KEEPALIVE int web_ray_pick(float sx, float sy, float *out) {
    int cx, cy, what, side;
    float u, v;
    if (!ray_pick(sx, sy, &cx, &cy, &what, &side, &u, &v)) return 0;
    out[0] = (float)cx; out[1] = (float)cy; out[2] = (float)what; out[3] = (float)side; out[4] = u; out[5] = v;
    return 1;
}
EMSCRIPTEN_KEEPALIVE int web_ray_project(float x, float y, float z, float *out) { return ray_project(x, y, z, out, out + 1, out + 2, out + 3); }
// Höhen-Raycaster: Treffer mit Höhe und Bauteil (out 12 Floats: cx, cy, what, side, u, v, z, part 0 Boden/1 Platte/2 Decke/
// 3 Wand/4 Tür, x, y, nz, t). web_ray_pick3: Bildpunkt (wie gezeichnet); web_ray_trace: Strahl o + t·d (flags 1 = ohne Decken)
static void hit_out(const ray_hit3 *h, float *out) {
    out[0] = (float)h->cx; out[1] = (float)h->cy; out[2] = (float)h->what; out[3] = (float)(h->what ? -1 : h->side);
    out[4] = h->u; out[5] = h->v; out[6] = h->z; out[7] = (float)h->part; out[8] = h->x; out[9] = h->y; out[10] = h->nz; out[11] = h->t;
}
EMSCRIPTEN_KEEPALIVE int web_ray_pick3(float sx, float sy, float *out) {
    ray_hit3 h;
    if (!ray_pick3(sx, sy, &h)) return 0;
    hit_out(&h, out);
    return 1;
}
EMSCRIPTEN_KEEPALIVE int web_ray_trace(float ox, float oy, float oz, float dx, float dy, float dz, float maxt, int flags, float *out) {
    ray_hit3 h;
    if (!ray_trace_ex(ox, oy, oz, dx, dy, dz, maxt, flags, &h)) return 0;
    hit_out(&h, out);
    return 1;
}
// g3d: Weltpunkt -> Bildpunkt mit der Kamera des letzten g3d_begin (g3d.view, Modelle in ray/m7 …), 0 = hinter ihr
EMSCRIPTEN_KEEPALIVE int web_g3d_project(float x, float y, float z, float *out) { return g3d_project_point(x, y, z, out, out + 1, out + 2, out + 3); }
// Wiederverwendbarer Puffer für Bytes aus JS (wächst bei Bedarf; Zeiger gilt bis zum nächsten größeren Aufruf)
EMSCRIPTEN_KEEPALIVE uint8_t *web_buffer(int n) {
    static uint8_t *buf;
    static int cap;
    if (n > cap) {
        uint8_t *b = realloc(buf, (size_t)n);
        if (!b) return NULL;
        buf = b; cap = n;
    }
    return buf;
}
