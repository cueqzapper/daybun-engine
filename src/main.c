// dgrun – startet ein Spiel auf dgcore. Plattformschicht: SDL2 (Miyoo, RG35XX Pro, Desktop).
// Geräteunterschiede kommen aus device/<name>.ini, nicht aus #ifdefs.
#define SDL_MAIN_HANDLED
#include <SDL2/SDL.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#ifdef __linux__
#include <fcntl.h>
#include <linux/fb.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>
#include <errno.h>
#include <linux/input.h>
#endif
#ifdef _WIN32
// Nur diese zwei aus kernel32 – windows.h definiert near/far und bricht dg_g3d.h/dg_vox.h.
__declspec(dllimport) void *__stdcall GetCurrentProcess(void);
__declspec(dllimport) int __stdcall SetPriorityClass(void *process, unsigned long priority_class);
#define BELOW_NORMAL_PRIORITY_CLASS 0x00004000
#endif

#include "dg.h"
#include "dg_audio.h"
#include "dg_edit.h"
#include "dg_g2d.h"
#include "dg_gfx.h"
#include "dg_gpu.h"
#include "dg_lua.h"
#include "dg_vox.h"

// --- Log -------------------------------------------------------------------
void dg_log(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    vfprintf(stdout, fmt, ap);
    va_end(ap);
    fputc('\n', stdout);
    fflush(stdout);
}

// --- Geräteprofil (INI) ---------------------------------------------------------
typedef struct {
    char name[64];
    int width, height, scale;
    bool fullscreen, hotreload, stats;
    int watchdog_ms;                     // [dev] watchdog=ms: Hänger hart beenden (0 = aus)
    bool present_surface;                // true: Fensterfläche (CPU-Skalierung), false: SDL-Renderer
    bool accel, vsync;                   // Renderer-Flags
    bool present_fbdev;                  // direkt in /dev/fb0 (Linux-Handhelds, schnellster Weg)
    int rotate;                          // 0 oder 180 (Miyoo-Panel ist kopfüber eingebaut)
    bool pace_vsync;                     // Display-Refresh taktet die Schleife (blockierender Seitenwechsel)
    bool present_thread;                 // fbdev-Ausgabe im eigenen Thread (zweiter CPU-Kern)
    bool flip_vsync;                     // true: FBIO_WAITFORVSYNC + direkt in die sichtbare Seite schreiben
                                         // (Miyoo: FBIOPAN_DISPLAY dauert immer 2 Refresh-Perioden -> max. 30 fps)
    bool audio;                          // Synthesizer an
    int audio_rate;
    char audio_backend[8], audio_device[64];  // sdl | oss (+ Gerätedatei)
    char rumble_path[128];               // Vibration per sysfs (Miyoo: GPIO 48, aktiv low)
    char rumble_export[16];
    char rumble_on[8], rumble_off[8];
    SDL_Keycode keys[DG_BTN_COUNT][4];  // bis zu 4 Tasten pro Knopf
    int pad[DG_BTN_COUNT];               // SDL_GameControllerButton pro Knopf (-1 = keiner)
    int stick_deadzone;                  // Analogstick -> Steuerkreuz
    char evdev_path[64];                 // [evdev] device=…: Tasten direkt vom Linux-Eingabegerät lesen
    int evcode[DG_BTN_COUNT][4];         // Linux-Tastencodes (KEY_*) pro Knopf
    int quality;                         // [render] quality=0..2 (Voxel-Look; -1 = Standard der Engine)
    bool voxhybrid;                      // [render] voxhybrid=1: zeilenweise Teilung voll/halb (Standard aus)
    bool nogputerrain;                   // [render] gputerrain=0: GPU nur für die Ausgabe (Rücklesen zu langsam, z. B. Panfrost)
    float voxtarget;                     // [render] voxtarget=ms: Zielzeit des Hybrid-Reglers (0 = Standard 9 ms)
    int voxscale;                        // [render] voxscale=2: Voxel-Welt in halber Auflösung, verdoppelt (HUD voll)
    int g2dblur;                         // [render] g2dblur=n: GPU-2D-Unschärfe mit höchstens n Zugriffen (0 = aus, -1 = Standard 6)
    bool gpu;                            // [render] gpu=1: GLES-3-Kontext, GPU-Gelände + GL-Ausgabe (dg_gpu.h); Umgebung DG_GPU übersteuert
} device_cfg;

static char *trim(char *s) {
    while (*s == ' ' || *s == '\t') s++;
    char *e = s + strlen(s);
    while (e > s && (e[-1] == ' ' || e[-1] == '\t' || e[-1] == '\r' || e[-1] == '\n')) *--e = 0;
    return s;
}

static bool load_device(const char *path, device_cfg *d) {
    *d = (device_cfg){.width = 640, .height = 480, .scale = 2, .stats = true, .stick_deadzone = 12000,
                      .audio = true, .audio_rate = 22050, .rumble_on = "1", .rumble_off = "0", .quality = -1, .g2dblur = -1};
    // Standard-Gamepad-Belegung (SDL-Positionsnamen: a = unten, b = rechts, x = links, y = oben)
    static const int def_pad[DG_BTN_COUNT] = {
        SDL_CONTROLLER_BUTTON_DPAD_LEFT, SDL_CONTROLLER_BUTTON_DPAD_RIGHT, SDL_CONTROLLER_BUTTON_DPAD_UP,
        SDL_CONTROLLER_BUTTON_DPAD_DOWN, SDL_CONTROLLER_BUTTON_B, SDL_CONTROLLER_BUTTON_A, SDL_CONTROLLER_BUTTON_Y,
        SDL_CONTROLLER_BUTTON_X, SDL_CONTROLLER_BUTTON_LEFTSHOULDER, SDL_CONTROLLER_BUTTON_RIGHTSHOULDER, -1, -1,
        SDL_CONTROLLER_BUTTON_START, SDL_CONTROLLER_BUTTON_BACK, SDL_CONTROLLER_BUTTON_GUIDE,
        SDL_CONTROLLER_BUTTON_LEFTSTICK, SDL_CONTROLLER_BUTTON_RIGHTSTICK,
    };
    memcpy(d->pad, def_pad, sizeof def_pad);
    snprintf(d->name, sizeof d->name, "unbekannt");
    FILE *f = fopen(path, "r");
    if (!f) return false;
    char line[256], section[32] = "";
    while (fgets(line, sizeof line, f)) {
        char *s = trim(line);
        if (!*s || *s == '#' || *s == ';') continue;
        if (*s == '[') { snprintf(section, sizeof section, "%.*s", (int)strcspn(s + 1, "]"), s + 1); continue; }
        char *eq = strchr(s, '=');
        if (!eq) continue;
        *eq = 0;
        char *k = trim(s), *v = trim(eq + 1);
        if (!strcmp(section, "device") && !strcmp(k, "name")) snprintf(d->name, sizeof d->name, "%s", v);
        else if (!strcmp(section, "screen")) {
            if (!strcmp(k, "width")) d->width = atoi(v);
            else if (!strcmp(k, "height")) d->height = atoi(v);
            else if (!strcmp(k, "scale")) d->scale = atoi(v);
            else if (!strcmp(k, "fullscreen")) d->fullscreen = atoi(v);
            else if (!strcmp(k, "present")) {
                d->present_surface = !strcmp(v, "surface");
                d->present_fbdev = !strcmp(v, "fbdev");
            } else if (!strcmp(k, "rotate")) d->rotate = atoi(v);
            else if (!strcmp(k, "pacing")) d->pace_vsync = !strcmp(v, "vsync");
            else if (!strcmp(k, "present_thread")) d->present_thread = atoi(v);
            else if (!strcmp(k, "flip")) d->flip_vsync = !strcmp(v, "vsync");
            else if (!strcmp(k, "accelerated")) d->accel = atoi(v);
            else if (!strcmp(k, "vsync")) d->vsync = atoi(v);
        } else if (!strcmp(section, "render")) {
            if (!strcmp(k, "quality")) d->quality = atoi(v);
            else if (!strcmp(k, "gpu")) d->gpu = atoi(v) != 0;
            else if (!strcmp(k, "voxscale")) d->voxscale = atoi(v);
            else if (!strcmp(k, "voxtarget")) d->voxtarget = (float)atof(v);
            else if (!strcmp(k, "g2dblur")) d->g2dblur = atoi(v);
            else if (!strcmp(k, "voxhybrid")) d->voxhybrid = atoi(v) != 0;
            else if (!strcmp(k, "gputerrain")) d->nogputerrain = atoi(v) == 0;
        } else if (!strcmp(section, "dev")) {
            if (!strcmp(k, "hotreload")) d->hotreload = atoi(v);
            else if (!strcmp(k, "stats")) d->stats = atoi(v);
            else if (!strcmp(k, "watchdog")) d->watchdog_ms = atoi(v);
        } else if (!strcmp(section, "audio")) {
            if (!strcmp(k, "enable")) d->audio = atoi(v);
            else if (!strcmp(k, "rate")) d->audio_rate = atoi(v);
            else if (!strcmp(k, "backend")) snprintf(d->audio_backend, sizeof d->audio_backend, "%s", v);
            else if (!strcmp(k, "device")) snprintf(d->audio_device, sizeof d->audio_device, "%s", v);
        } else if (!strcmp(section, "rumble")) {
            if (!strcmp(k, "path")) snprintf(d->rumble_path, sizeof d->rumble_path, "%s", v);
            else if (!strcmp(k, "export")) snprintf(d->rumble_export, sizeof d->rumble_export, "%s", v);
            else if (!strcmp(k, "on")) snprintf(d->rumble_on, sizeof d->rumble_on, "%s", v);
            else if (!strcmp(k, "off")) snprintf(d->rumble_off, sizeof d->rumble_off, "%s", v);
        } else if (!strcmp(section, "pad")) {
            if (!strcmp(k, "deadzone")) { d->stick_deadzone = atoi(v); continue; }
            for (int b = 0; b < DG_BTN_COUNT; b++)
                if (!strcmp(k, dg_button_names[b])) d->pad[b] = !strcmp(v, "none") ? -1 : (int)SDL_GameControllerGetButtonFromString(v);
        } else if (!strcmp(section, "evdev")) {
            if (!strcmp(k, "device")) { snprintf(d->evdev_path, sizeof d->evdev_path, "%s", v); continue; }
            for (int b = 0; b < DG_BTN_COUNT; b++) {
                if (strcmp(k, dg_button_names[b])) continue;
                int n = 0;
                for (char *tok = strtok(v, ","); tok && n < 4; tok = strtok(NULL, ",")) d->evcode[b][n++] = atoi(tok);
            }
        } else if (!strcmp(section, "keys")) {
            for (int b = 0; b < DG_BTN_COUNT; b++) {
                if (strcmp(k, dg_button_names[b])) continue;
                int n = 0;
                for (char *tok = strtok(v, ","); tok && n < 4; tok = strtok(NULL, ",")) {
                    SDL_Keycode kc = SDL_GetKeyFromName(trim(tok));
                    if (kc == SDLK_UNKNOWN) dg_log("Unbekannte Taste '%s' fuer %s", trim(tok), k);
                    else d->keys[b][n++] = kc;
                }
            }
        }
    }
    fclose(f);
    return true;
}

// [env]-Abschnitt vor SDL_Init anwenden (z. B. SDL_VIDEODRIVER=mmiyoo auf dem Miyoo)
static void apply_env(const char *path) {
    FILE *f = fopen(path, "r");
    if (!f) return;
    char line[256], section[32] = "";
    while (fgets(line, sizeof line, f)) {
        char *s = trim(line);
        if (*s == '[') { snprintf(section, sizeof section, "%.*s", (int)strcspn(s + 1, "]"), s + 1); continue; }
        char *eq = strchr(s, '=');
        if (strcmp(section, "env") || !eq || *s == '#') continue;
        *eq = 0;
        SDL_setenv(trim(s), trim(eq + 1), 1);
        dg_log("env %s=%s", trim(s), trim(eq + 1));
    }
    fclose(f);
}

static int button_for_pad(const device_cfg *d, int pad_button) {
    for (int b = 0; b < DG_BTN_COUNT; b++)
        if (d->pad[b] == pad_button && pad_button >= 0) return b;
    return -1;
}

static void set_button(dg_input *in, int b, bool down) {
    if (b < 0) return;
    if (down && !in->down[b]) in->pressed[b] = true;
    in->down[b] = down;
}

static int button_for_key(const device_cfg *d, SDL_Keycode kc) {
    for (int b = 0; b < DG_BTN_COUNT; b++)
        for (int i = 0; i < 4 && d->keys[b][i]; i++)
            if (d->keys[b][i] == kc) return b;
    return -1;
}

// --- Test-Modus: Tastenskript und Bilder zu festen Ticks (Headless-Läufe, KI-Agenten, CI) -------
// Skript: pro Zeile "TICK taste+ taste- ..." (+ = drücken, - = loslassen, ohne Zeichen = drücken
// und nach einem Tick loslassen). Leerzeilen und # sind Kommentare. Beispiel:
//   60 a          # A kurz antippen
//   120 right+    # rechts halten ...
//   300 right-    # ... bis Tick 300
//   400 lx=0.5 ry=-1   # Analogsticks (lx, ly, rx, ry; -1..1) ab Tick 400 so halten, 0 = Mitte
typedef struct { long tick; int btn; int mode; float val; } script_ev;  // mode 1 = drücken, 0 = los, 2 = antippen, 3 = Stick
static script_ev *script;
static int n_script, script_pos;

static bool load_script(const char *path) {
    FILE *f = fopen(path, "r");
    if (!f) return false;
    char line[512];
    int cap = 0;
    while (fgets(line, sizeof line, f)) {
        char *hash = strchr(line, '#');
        if (hash) *hash = 0;
        char *tok = strtok(line, " \t\r\n");
        if (!tok) continue;
        long t = atol(tok);
        while ((tok = strtok(NULL, " \t\r\n"))) {
            size_t n = strlen(tok);
            int mode = 2;
            if (n > 1 && tok[n - 1] == '+') { mode = 1; tok[--n] = 0; }
            else if (n > 1 && tok[n - 1] == '-') { mode = 0; tok[--n] = 0; }
            int b = -1;
            static const char *const AX[4] = {"lx=", "ly=", "rx=", "ry="};
            for (int k = 0; k < 4; k++)
                if (!strncmp(tok, AX[k], 3)) {
                    if (n_script + 2 > cap) { cap = cap ? cap * 2 : 64; script = realloc(script, sizeof *script * cap); }
                    float v = (float)atof(tok + 3);
                    v = v < -1 ? -1 : v > 1 ? 1 : v;
                    script[n_script++] = (script_ev){t, k, 3, (float)(int)(v * 64.0f + (v < 0 ? -0.5f : 0.5f)) / 64.0f};
                    b = -2;
                }
            if (b == -2) continue;
            for (int k = 0; k < DG_BTN_COUNT; k++)
                if (!strcmp(tok, dg_button_names[k])) b = k;
            if (b < 0) { dg_log("Tastenskript: unbekannte Taste '%s'", tok); continue; }
            if (n_script + 2 > cap) { cap = cap ? cap * 2 : 64; script = realloc(script, sizeof *script * cap); }
            script[n_script++] = (script_ev){t, b, mode == 2 ? 1 : mode, 0};
            if (mode == 2) script[n_script++] = (script_ev){t + 1, b, 0, 0};
        }
    }
    fclose(f);
    // stabil nach Tick sortieren (Einfügesortierung, Skripte sind klein)
    for (int i = 1; i < n_script; i++) {
        script_ev e = script[i];
        int j = i - 1;
        while (j >= 0 && script[j].tick > e.tick) { script[j + 1] = script[j]; j--; }
        script[j + 1] = e;
    }
    dg_log("Tastenskript %s: %d Ereignisse", path, n_script);
    return true;
}

static void script_apply(long tick, dg_input *in) {
    while (script_pos < n_script && script[script_pos].tick <= tick) {
        script_ev *e = &script[script_pos++];
        if (e->mode == 3) { in->stick[e->btn] = e->val; continue; }
        set_button(in, e->btn, e->mode == 1);
    }
}

// GPU-Anzeige: Testbilder (--shot/--shots) zeigen das, was die GPU anzeigt (z. B. gfx.lights) – vor dem Tausch gelesen
static uint32_t *gl_shot;
static int gl_shot_w, gl_shot_h;
static void grab_gl(int x, int y, int w, int h, int oh) {
    if (w <= 0 || h <= 0) return;
    uint32_t *buf = realloc(gl_shot, (size_t)w * h * 4);
    if (!buf) return;
    gl_shot = buf; gl_shot_w = w; gl_shot_h = h;
    dg_gl.glPixelStorei(GL_PACK_ALIGNMENT, 4);
    dg_gl.glReadPixels(x, oh - y - h, w, h, GL_RGBA, GL_UNSIGNED_BYTE, gl_shot);
    for (int r = 0; r < h / 2; r++)   // GL zählt von unten
        for (int c = 0; c < w; c++) { uint32_t t = gl_shot[r * w + c]; gl_shot[r * w + c] = gl_shot[(h - 1 - r) * w + c]; gl_shot[(h - 1 - r) * w + c] = t; }
    for (int i = 0; i < w * h; i++) { uint32_t v = gl_shot[i]; gl_shot[i] = (v & 0xFF) << 16 | (v & 0xFF00) | ((v >> 16) & 0xFF); }
}

// GPU-2D: Testbild nur in den Bildern zurücklesen, die gespeichert werden (--shots-Ticks bzw. das letzte Bild bei --shot)
static bool shot_due(const char *shot, const char *shots, long tick, long max_ticks, bool quitting) {
    if (shots) {
        for (const char *p = shots; *p;) {
            long t = strtol(p, (char **)&p, 10);
            if (t == tick) return true;
            while (*p == ',' || *p == ' ') p++;
            if (*p && (*p < '0' || *p > '9')) p++;
        }
        return false;
    }
    return shot && (!max_ticks || tick >= max_ticks || quitting);
}

static void save_shot(const char *path) {
    SDL_Surface *fb = gl_shot ? SDL_CreateRGBSurfaceWithFormatFrom(gl_shot, gl_shot_w, gl_shot_h, 32, gl_shot_w * 4, SDL_PIXELFORMAT_XRGB8888)
                              : SDL_CreateRGBSurfaceWithFormatFrom(dg_fb_main, dg_w, dg_h, 32, dg_w * 4, SDL_PIXELFORMAT_XRGB8888);
    if (fb && SDL_SaveBMP(fb, path) == 0) dg_log("Bild gespeichert: %s", path);
    if (fb) SDL_FreeSurface(fb);
}

// --- Tasten direkt per evdev (Linux) ----------------------------------------------------
// Onions SDL2 (steward-fu, mmiyoo) liest /dev/input/event0 in einem eigenen Thread und kennt
// Sondermodi (Tasten/Stift) – Eingaben gingen dort zeitweise verloren. Wir lesen deshalb selbst,
// ohne Grab (keymon braucht Power/Lautstärke weiterhin).
#ifdef __linux__
static int ev_fd = -1;

static int button_for_evcode(const device_cfg *d, int code) {
    for (int b = 0; b < DG_BTN_COUNT; b++)
        for (int i = 0; i < 4 && d->evcode[b][i]; i++)
            if (d->evcode[b][i] == code) return b;
    return -1;
}

// Tatsächlichen Tastenzustand abfragen (nach dem Öffnen und nach SYN_DROPPED = Puffer übergelaufen)
static void evdev_resync(const device_cfg *d, dg_input *in) {
    unsigned char bits[KEY_MAX / 8 + 1] = {0};
    if (ioctl(ev_fd, EVIOCGKEY(sizeof bits), bits) < 0) return;
    for (int b = 0; b < DG_BTN_COUNT; b++) {
        bool down = false;
        for (int i = 0; i < 4 && d->evcode[b][i]; i++) {
            int c = d->evcode[b][i];
            if (c > 0 && c <= KEY_MAX && (bits[c / 8] & (1 << (c % 8)))) down = true;
        }
        if (!down) in->down[b] = false;  // nur Loslassen übernehmen (kein Phantom-Druck)
    }
}

static bool evdev_open(const device_cfg *d, dg_input *in) {
    if (!d->evdev_path[0]) return false;
    ev_fd = open(d->evdev_path, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
    if (ev_fd < 0) { dg_log("Eingabe: %s nicht zu oeffnen, nehme SDL", d->evdev_path); return false; }
    evdev_resync(d, in);
    return true;
}

// Liefert die Zahl der Tasten-Ereignisse; bei Fehlern (Gerät weg) wird später neu geöffnet.
static int evdev_poll(const device_cfg *d, dg_input *in) {
    if (ev_fd < 0) return 0;
    struct input_event ev[32];
    int n_keys = 0;
    for (;;) {
        ssize_t r = read(ev_fd, ev, sizeof ev);
        if (r < 0) {
            if (errno != EAGAIN && errno != EINTR) {
                dg_log("Eingabe: Lesefehler (%d), oeffne neu", errno);
                close(ev_fd);
                ev_fd = open(d->evdev_path, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
            }
            break;
        }
        int n = (int)(r / (ssize_t)sizeof ev[0]);
        for (int i = 0; i < n; i++) {
            if (ev[i].type == EV_SYN && ev[i].code == SYN_DROPPED) { evdev_resync(d, in); continue; }
            if (ev[i].type != EV_KEY || ev[i].value == 2) continue;  // 2 = Autorepeat
            set_button(in, button_for_evcode(d, ev[i].code), ev[i].value == 1);
            n_keys++;
        }
        if (n < 32) break;
    }
    return n_keys;
}
#else
static bool evdev_open(const device_cfg *d, dg_input *in) { (void)d; (void)in; return false; }
static int evdev_poll(const device_cfg *d, dg_input *in) { (void)d; (void)in; return 0; }
#endif

// --- Direkte Ausgabe in den Linux-Framebuffer (Doppelpuffer über yoffset) ------------
#ifdef __linux__
typedef struct {
    int fd;
    uint32_t *mem;
    size_t size;
    struct fb_var_screeninfo var;
    int page;        // Seite, in die als Nächstes gezeichnet wird
    bool vsync_mode; // direkt in die sichtbare Seite 0 schreiben, getaktet durch FBIO_WAITFORVSYNC
} fbdev_out;

#ifndef FBIO_WAITFORVSYNC
#define FBIO_WAITFORVSYNC _IOW('F', 0x20, uint32_t)
#endif

static bool fbdev_open(fbdev_out *f) {
    f->fd = open("/dev/fb0", O_RDWR);
    if (f->fd < 0) return false;
    if (ioctl(f->fd, FBIOGET_VSCREENINFO, &f->var) < 0 || f->var.bits_per_pixel != 32) { close(f->fd); return false; }
    f->size = (size_t)f->var.xres_virtual * f->var.yres_virtual * 4;
    f->mem = mmap(NULL, f->size, PROT_READ | PROT_WRITE, MAP_SHARED, f->fd, 0);
    if (f->mem == MAP_FAILED) { close(f->fd); return false; }
    f->page = f->var.yres_virtual >= f->var.yres * 2 ? 1 : 0;
    dg_log("Ausgabe: fbdev %ux%u (virtuell %ux%u), %s", f->var.xres, f->var.yres, f->var.xres_virtual,
           f->var.yres_virtual, f->page ? "Doppelpuffer" : "Einfachpuffer");
    return true;
}

// 320×240 -> Framebuffer: ganzzahlig skaliert, zentriert, optional 180° gedreht, dann Seitenwechsel.
// Schreibt die Framebuffer-Zeilen in aufsteigender Reihenfolge (= Abtastrichtung des Displays):
// direkt nach dem VSync ist der Schreibvorgang (~2,5 ms) dem Abtaststrahl (~16 ms) immer voraus.
static void fbdev_present_from(fbdev_out *f, const uint32_t *fb, int fw, int fh, int scale, int rotate) {
    int w = f->var.xres, h = f->var.yres;
    if (scale < 1 || fw * scale > w || fh * scale > h) scale = SDL_min(w / fw, h / fh);  // native Auflösung: 1
    if (scale < 1) scale = 1;
    uint32_t *page = f->mem + (size_t)(f->vsync_mode ? 0 : f->page) * f->var.xres_virtual * h;
    int pitch = f->var.xres_virtual;
    int ox = (w - fw * scale) / 2, oy = (h - fh * scale) / 2;
    // Zeile im (gecachten) RAM aufbauen und nur schreibend in den Framebuffer kopieren:
    // Lesen aus dem ungecachten Framebuffer-Speicher ist auf dem Miyoo extrem langsam.
    static uint32_t line[2048];
    int lw = fw * scale;
    if (lw > 2048) return;
    for (int fy = oy; fy < oy + fh * scale; fy += scale) {
        int sy = (fy - oy) / scale;
        if (rotate == 180) sy = fh - 1 - sy;
        const uint32_t *src = fb + sy * fw;
        uint32_t *o = line;
        if (rotate == 180) {
            for (int x = fw - 1; x >= 0; x--) {
                uint32_t c = src[x] | 0xFF000000u;
                for (int j = 0; j < scale; j++) *o++ = c;
            }
        } else {
            for (int x = 0; x < fw; x++) {
                uint32_t c = src[x] | 0xFF000000u;
                for (int j = 0; j < scale; j++) *o++ = c;
            }
        }
        for (int k = 0; k < scale; k++) memcpy(page + (size_t)(fy + k) * pitch + ox, line, (size_t)lw * 4);
    }
}

static void fbdev_present(fbdev_out *f, int scale, int rotate) { fbdev_present_from(f, dg_fb_main, dg_w, dg_h, scale, rotate); }

static void fbdev_flip(fbdev_out *f) {
    if (f->vsync_mode) return;  // sichtbare Seite wurde direkt beschrieben
    int h = f->var.yres;
    f->var.yoffset = (uint32_t)(f->page * h);
    ioctl(f->fd, FBIOPAN_DISPLAY, &f->var);  // wartet auf dem Miyoo auf den Bildwechsel
    if (f->var.yres_virtual >= (uint32_t)h * 2) f->page ^= 1;
}

static bool fbdev_wait_vsync(fbdev_out *f) {
    uint32_t arg = 0;
    return ioctl(f->fd, FBIO_WAITFORVSYNC, &arg) == 0;
}

static void fbdev_close(fbdev_out *f) {
    if (f->fd <= 0) return;
    memset(f->mem, 0, f->size);
    f->var.yoffset = 0;
    ioctl(f->fd, FBIOPAN_DISPLAY, &f->var);
    munmap(f->mem, f->size);
    close(f->fd);
    f->fd = 0;
}
#else
typedef struct { int fd; bool vsync_mode; } fbdev_out;
static bool fbdev_open(fbdev_out *f) { (void)f; return false; }
static void fbdev_present(fbdev_out *f, int scale, int rotate) { (void)f; (void)scale; (void)rotate; }
static void fbdev_present_from(fbdev_out *f, const uint32_t *fb, int fw, int fh, int scale, int rotate) { (void)f; (void)fb; (void)fw; (void)fh; (void)scale; (void)rotate; }
static void fbdev_flip(fbdev_out *f) { (void)f; }
static bool fbdev_wait_vsync(fbdev_out *f) { (void)f; return false; }
static void fbdev_close(fbdev_out *f) { (void)f; }
#endif

// --- Rechen-Helfer auf dem zweiten Kern (Voxel-Gelände: linke/rechte Bildhälfte parallel) -----------
static struct {
    SDL_Thread *thread;
    SDL_sem *go, *done;
    vox_job job;
    void *arg;
} wk;

static int worker_main(void *u) {
    (void)u;
    for (;;) {
        SDL_SemWait(wk.go);
        if (!wk.job) return 0;
        wk.job(wk.arg);
        SDL_SemPost(wk.done);
    }
}

static void par_run(vox_job job, void *worker_arg, void *own_arg) {
    wk.job = job;
    wk.arg = worker_arg;
    SDL_SemPost(wk.go);
    job(own_arg);
    SDL_SemWait(wk.done);
}

static void worker_start(void) {
    if (SDL_GetCPUCount() < 2) return;
    wk.go = SDL_CreateSemaphore(0);
    wk.done = SDL_CreateSemaphore(0);
    if (!wk.go || !wk.done) return;
    wk.thread = SDL_CreateThread(worker_main, "dg-worker", NULL);
    if (wk.thread) vox_set_parallel(par_run);
    dg_log("Rechen-Helfer: %s (%d Kerne)", wk.thread ? "an" : "aus", SDL_GetCPUCount());
}

// --- Ausgabe-Thread: skalieren, drehen, Seitenwechsel auf dem zweiten Kern -----------------
// Der Haupt-Thread übergibt nur eine Kopie des fertigen Bildes; der blockierende Seitenwechsel
// (auf dem Miyoo teils bis zu zwei Refresh-Perioden) bremst so nie die Spiellogik.
static struct {
    SDL_Thread *thread;
    SDL_mutex *mtx;
    SDL_cond *cond;
    uint32_t frame[DG_MAXW * DG_MAXH], work[DG_MAXW * DG_MAXH];
    int fw, fh, ww, wh;  // Größe von frame / work (native Auflösung oder 320×240)
    bool pending, quit;
    fbdev_out *f;
    int scale, rotate;
    int flips;  // angezeigte Bilder (für die Statistik)
    double wait_ms, write_ms;  // Summen für die Statistik
    volatile unsigned flips_total, submits_total;  // für den Watchdog (laufen nie zurück)
} pt;

// --- Watchdog ------------------------------------------------------------------------------
// Ein Handheld darf nie "einfrieren": Hängt die Hauptschleife, der Ausgabe-Thread oder das
// Beenden (z. B. ein blockierendes write() auf /dev/dsp), wird der Prozess hart beendet –
// die Startschleife der App kehrt dann zur Daybun-Oberfläche zurück. Ursache steht im Log.
static struct {
    SDL_Thread *thread;
    volatile unsigned beat;     // zählt jede Runde der Hauptschleife
    volatile int phase;         // wo die Hauptschleife gerade ist
    volatile int stop;          // 1 = Programmende läuft (dann gilt ein kurzes Zeitlimit)
    int limit_ms;               // 0 = aus
} wd;
static const char *const WD_PHASE[] = {"warten", "eingabe", "spiel", "ausgabe", "laden", "beenden"};

static int watchdog_loop(void *ud) {
    (void)ud;
    unsigned last_beat = wd.beat, last_flips = pt.flips_total, last_sub = pt.submits_total;
    int still_ms = 0, out_ms = 0, stop_ms = 0;
    for (;;) {
        Uint64 t_before = SDL_GetTicks64();
        SDL_Delay(250);
        // War der Prozess angehalten (Onion-Standby: SIGSTOP/SIGCONT) oder hing das ganze System, schläft
        // auch dieser Thread viel länger als 250 ms – das ist kein Hänger des Spiels: Zähler zurücksetzen.
        if (SDL_GetTicks64() - t_before > 1000) {
            still_ms = out_ms = 0;
            last_beat = wd.beat; last_flips = pt.flips_total; last_sub = pt.submits_total;
            continue;
        }
        if (wd.stop) {
            if ((stop_ms += 250) >= 2500) {
                dg_log("WATCHDOG: Beenden hängt seit %d ms – harter Abbruch", stop_ms);
                _Exit(0);
            }
            continue;
        }
        unsigned b = wd.beat;
        still_ms = (b == last_beat) ? still_ms + 250 : 0;
        last_beat = b;
        if (still_ms >= (wd.phase == 4 ? wd.limit_ms * 3 : wd.limit_ms)) {  // Start/Laden: großzügiger
            dg_log("WATCHDOG: Hauptschleife hängt seit %d ms (Phase: %s) – harter Abbruch", still_ms, WD_PHASE[wd.phase]);
            _Exit(3);
        }
        unsigned fl = pt.flips_total, sub = pt.submits_total;
        out_ms = (pt.thread && fl == last_flips && sub != last_sub) ? out_ms + 250 : 0;
        if (fl != last_flips) last_sub = sub;
        last_flips = fl;
        if (out_ms >= wd.limit_ms) {
            dg_log("WATCHDOG: Ausgabe-Thread hängt seit %d ms (Bildwechsel blockiert) – harter Abbruch", out_ms);
            _Exit(4);
        }
    }
    return 0;
}

static int present_loop(void *ud) {
    (void)ud;
    for (;;) {
        SDL_LockMutex(pt.mtx);
        while (!pt.pending && !pt.quit) SDL_CondWait(pt.cond, pt.mtx);
        if (pt.quit) { SDL_UnlockMutex(pt.mtx); break; }
        SDL_UnlockMutex(pt.mtx);
        double t0 = dg_time_ms();
        if (pt.f->vsync_mode) fbdev_wait_vsync(pt.f);  // erst den Refresh abwarten, dann das neueste Bild
        double t1 = dg_time_ms();
        SDL_LockMutex(pt.mtx);
        memcpy(pt.work, pt.frame, (size_t)pt.fw * pt.fh * 4);
        pt.ww = pt.fw; pt.wh = pt.fh;
        pt.pending = false;
        SDL_UnlockMutex(pt.mtx);
        fbdev_present_from(pt.f, pt.work, pt.ww, pt.wh, pt.scale, pt.rotate);
        fbdev_flip(pt.f);
        pt.wait_ms += t1 - t0;
        pt.write_ms += dg_time_ms() - t1;
        pt.flips++;
        pt.flips_total++;
    }
    return 0;
}

static void present_thread_start(fbdev_out *f, int scale, int rotate) {
    pt.f = f; pt.scale = scale; pt.rotate = rotate;
    pt.mtx = SDL_CreateMutex();
    pt.cond = SDL_CreateCond();
    pt.thread = SDL_CreateThread(present_loop, "dg_present", NULL);
    dg_log("Ausgabe-Thread aktiv (zweiter Kern)");
}

static void present_thread_submit(void) {
    SDL_LockMutex(pt.mtx);
    memcpy(pt.frame, dg_fb_main, (size_t)dg_w * dg_h * 4);  // ein noch nicht gezeigtes Bild wird einfach ersetzt
    pt.fw = dg_w; pt.fh = dg_h;
    pt.pending = true;
    pt.submits_total++;
    SDL_CondSignal(pt.cond);
    SDL_UnlockMutex(pt.mtx);
}

static void present_thread_stop(void) {
    if (!pt.thread) return;
    SDL_LockMutex(pt.mtx);
    pt.quit = true;
    SDL_CondSignal(pt.cond);
    SDL_UnlockMutex(pt.mtx);
    SDL_WaitThread(pt.thread, NULL);
    SDL_DestroyCond(pt.cond);
    SDL_DestroyMutex(pt.mtx);
    pt.thread = NULL;
}

// --- Vibration --------------------------------------------------------------------
// Gerät: ein Motor, nur an/aus -> Stärke über ein Tastverhältnis pro Tick (1: 1/3, 2: 2/3, 3: immer).
static struct {
    const device_cfg *dev;
    SDL_GameController *pad;
    int ticks_left, strength, phase;
    bool motor_on;
} rumble;

static void write_sysfs(const char *path, const char *val) {
    FILE *f = fopen(path, "w");
    if (f) { fputs(val, f); fclose(f); }
}

static void rumble_init(const device_cfg *d) {
    rumble.dev = d;
    if (!d->rumble_path[0]) return;
    if (d->rumble_export[0]) {
        write_sysfs("/sys/class/gpio/export", d->rumble_export);
        char dir[160];
        snprintf(dir, sizeof dir, "/sys/class/gpio/gpio%s/direction", d->rumble_export);
        write_sysfs(dir, "out");
    }
    write_sysfs(d->rumble_path, d->rumble_off);
    dg_log("Vibration: %s", d->rumble_path);
}

static void motor(bool on) {
    if (on == rumble.motor_on || !rumble.dev || !rumble.dev->rumble_path[0]) return;
    rumble.motor_on = on;
    write_sysfs(rumble.dev->rumble_path, on ? rumble.dev->rumble_on : rumble.dev->rumble_off);
}

double dg_time_ms(void) { return (double)SDL_GetPerformanceCounter() * 1000.0 / SDL_GetPerformanceFrequency(); }

void dg_rumble(int ms, int strength) {
    int ticks = (ms * DG_TICK_HZ + 999) / 1000;
    if (ticks > rumble.ticks_left) rumble.ticks_left = ticks;
    if (strength > rumble.strength || rumble.ticks_left == ticks) rumble.strength = strength < 1 ? 1 : strength > 3 ? 3 : strength;
    if (rumble.pad) {
        Uint16 amp = (Uint16)(rumble.strength * 21000);
        SDL_GameControllerRumble(rumble.pad, amp, amp, (Uint32)ms);
    }
}

static void rumble_tick(void) {
    if (rumble.ticks_left <= 0) { motor(false); rumble.strength = 0; return; }
    rumble.ticks_left--;
    rumble.phase = (rumble.phase + 1) % 3;
    motor(rumble.phase < rumble.strength);
}

// Zielrechteck des Bildes im Fenster: scale = 0 -> größte ganzzahlige Vergrößerung; native Auflösung (640×480) passt sich
// stufenlos ein, wenn keine ganze Stufe passt (z. B. 960×720-Fenster = 1,5×).
static SDL_Rect out_rect(int ow, int oh, int scale) {
    if (dg_w > DG_LW) {  // native Auflösung bzw. HD-Modus: Seitenverhältnis halten, stufenlos einpassen
        float k = SDL_min((float)ow / dg_w, (float)oh / dg_h);
        int w = (int)(dg_w * k + 0.5f), h = (int)(dg_h * k + 0.5f);
        SDL_Rect r = {(ow - w) / 2, (oh - h) / 2, w, h};
        return r;
    }
    int sc = scale > 0 ? scale : SDL_min(ow / dg_w, oh / dg_h);
    if (sc < 1 || dg_w * sc > ow || dg_h * sc > oh) sc = 1;
    SDL_Rect r = {(ow - dg_w * sc) / 2, (oh - dg_h * sc) / 2, dg_w * sc, dg_h * sc};
    return r;
}

// Lua kann auf dem Fehlerbildschirm nicht mehr laufen; dieselbe C-Textpipeline
// wie ui.draw bleibt auch für Fehler und Diagnose verfügbar.
static void draw_runtime_text(const char *s, int x, int y, uint32_t color) {
    dg_text_fx fx = {0};
    fx.scale = dg_k;  // HD-Modus: gleich große Schrift wie in 320×240 (x, y in logischen Pixeln)
    fx.ink = fx.ink2 = color;
    fx.shadow_on = 1;
    fx.shadow = 0x1A1C2C;
    fx.shx = fx.shy = dg_k;
    fx.alpha = 255;
    fx.reveal = -1;
    gfx_text_fx(s, x * dg_k, y * dg_k, &fx);
}

// --- Fehlerbildschirm --------------------------------------------------------------
static void draw_error(const char *msg) {
    gfx_clear(0x3A0D16);
    gfx_rect(0, 0, dg_w, 14 * dg_k, 0xD72638, 255, DG_BLEND_ALPHA);
    const int lw = dg_w / dg_k, lh = dg_h / dg_k;  // logische Bildgröße (HD-Modus)
    draw_runtime_text("LUA-FEHLER - SPEICHERN ODER A = NEU LADEN", 4, 4, 0xFFFFFF);
    int x = 4, y = 20;
    char word[64];
    for (const char *p = msg; *p && y < lh - 10;) {
        if (*p == '\n') { x = 4; y += 9; p++; continue; }
        if (*p == '\t') { p++; continue; }
        int n = 0;
        while (p[n] && p[n] != ' ' && p[n] != '\n' && n < 50) n++;
        snprintf(word, sizeof word, "%.*s", n, p);
        if (x + gfx_text_width(word) > lw - 4 && x > 4) { x = 4; y += 9; }
        draw_runtime_text(word, x, y, 0xFFD6DC);
        x += gfx_text_width(word) + 6;
        p += n;
        while (*p == ' ') p++;
    }
}

static long long file_mtime(const char *path) {
    struct stat st;
    return stat(path, &st) == 0 ? (long long)st.st_mtime : 0;
}

// --- Hauptprogramm ------------------------------------------------------------------
int main(int argc, char **argv) {
    const char *gamedir = "game", *devpath = "device/desktop.ini", *shot = NULL;
    long max_ticks = 0;
    char *kv[32];
    int n_kv = 0;
    bool fast = false;  // --fast: ohne Taktung (Tests, Aufnahmen, CI)
    bool system = false, print_outbox = false;
    const char *next_file = NULL, *input_file = NULL, *shots = NULL, *cloud_dir = NULL;
    int force_resume = -1;  // --resume 0|1|2: Fortsetzen-Modus erzwingen (Tests: Verlassen + Weiterspielen prüfen)
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--device") && i + 1 < argc) devpath = argv[++i];
        else if (!strcmp(argv[i], "--ticks") && i + 1 < argc) max_ticks = atol(argv[++i]);
        else if (!strcmp(argv[i], "--shot") && i + 1 < argc) shot = argv[++i];  // Bild beim Beenden (BMP, Bildgröße dg_w×dg_h)
        else if (!strcmp(argv[i], "--arg") && i + 1 < argc && n_kv < 32) kv[n_kv++] = argv[++i];
        else if (!strcmp(argv[i], "--fast")) fast = true;
        else if (!strcmp(argv[i], "--system")) system = true;   // Daybun-Oberfläche: darf Spiele starten
        else if (!strcmp(argv[i], "--next") && i + 1 < argc) next_file = argv[++i];
        else if (!strcmp(argv[i], "--cloud") && i + 1 < argc) cloud_dir = argv[++i];  // Ordner des Sync-Dienstes (Shell)
        else if (!strcmp(argv[i], "--input") && i + 1 < argc) input_file = argv[++i];  // Tastenskript (Test-Modus)
        else if (!strcmp(argv[i], "--shots") && i + 1 < argc) shots = argv[++i];      // "60,120,300": Bilder zu Ticks
        else if (!strcmp(argv[i], "--send") && i + 1 < argc) dg_mail_send(argv[++i]);  // Editor-Test: Nachricht für dg.inbox()
        else if (!strcmp(argv[i], "--outbox")) print_outbox = true;
        else if (!strcmp(argv[i], "--resume") && i + 1 < argc) force_resume = atoi(argv[++i]);                      // Editor-Test: dg.outbox ins Log
        else gamedir = argv[i];
    }
    setvbuf(stdout, NULL, _IOLBF, 0);
#ifdef _WIN32
    // Viele parallele Test-/QA-Läufe dürfen den Desktop nicht ausbremsen (erben auch Kindprozesse).
    if (fast) SetPriorityClass(GetCurrentProcess(), BELOW_NORMAL_PRIORITY_CLASS);
#endif

    apply_env(devpath);
    SDL_SetMainReady();
    if (SDL_Init(SDL_INIT_VIDEO | SDL_INIT_EVENTS | SDL_INIT_TIMER) != 0) {
        dg_log("SDL_Init fehlgeschlagen: %s", SDL_GetError());
        return 1;
    }
    // Gamepads optional: fehlt das Subsystem (z. B. Miyoo-SDL2), geht es mit Tastaturcodes weiter.
    if (SDL_InitSubSystem(SDL_INIT_GAMECONTROLLER) != 0) dg_log("Hinweis: kein Gamepad-Subsystem (%s)", SDL_GetError());

    device_cfg dev;  // nach SDL_Init, weil Tastennamen SDL brauchen
    if (!load_device(devpath, &dev)) dg_log("Geraeteprofil %s nicht gefunden, nutze Standardwerte", devpath);
    if (dev.quality >= 0) { vox_set_quality(dev.quality); g3d_set_quality(dev.quality); }   // g3d: 0 = affin, kleineres Dreiecksbudget
    if (dev.voxscale > 1) vox_set_scale(dev.voxscale);
    if (dev.voxtarget > 0) vox_set_target(dev.voxtarget);
    if (dev.g2dblur >= 0) g2d_blur_taps = dev.g2dblur;
    vox_set_hybrid(dev.voxhybrid);
    if (dev.nogputerrain) vox_set_gpu_terrain(false);
    dg_log("dgrun: Geraet=%s Spiel=%s Fenster=%dx%d Skalierung=%d", dev.name, gamedir, dev.width, dev.height, dev.scale);
    SDL_version ver;
    SDL_GetVersion(&ver);
    dg_log("SDL %d.%d.%d, Videotreiber: %s", ver.major, ver.minor, ver.patch, SDL_GetCurrentVideoDriver());
    SDL_ShowCursor(SDL_DISABLE);
    SDL_GameController *pad = NULL;
    for (int i = 0; i < SDL_NumJoysticks() && !pad; i++)
        if (SDL_IsGameController(i) && (pad = SDL_GameControllerOpen(i))) dg_log("Gamepad: %s", SDL_GameControllerName(pad));
    rumble.pad = pad;
    rumble_init(&dev);
    // Watchdog schon ab hier: auch Hänger beim Start (Audio, Bildausgabe, Laden) enden nicht schwarz
    wd.limit_ms = fast ? 0 : dev.watchdog_ms;
    wd.phase = 4;
    if (wd.limit_ms > 0) wd.thread = SDL_CreateThread(watchdog_loop, "dg_watchdog", NULL);
    if (dev.audio) audio_open(dev.audio_rate, dev.audio_backend, dev.audio_device);

    Uint32 wflags = SDL_WINDOW_SHOWN | (dev.fullscreen ? SDL_WINDOW_FULLSCREEN : 0);
    {   // DG_HIDE=1: Fenster unsichtbar (GPU-Tests am PC ohne aufspringendes Fenster; Testbilder kommen aus dem FBO)
        const char *eh = SDL_getenv("DG_HIDE");
        if (eh && *eh && atoi(eh)) wflags = (wflags & ~(Uint32)SDL_WINDOW_SHOWN) | SDL_WINDOW_HIDDEN;
    }
    // Bei direkter Framebuffer-Ausgabe kein SDL-Fenster: der Miyoo-Treiber würde sonst selbst
    // auf den Framebuffer zugreifen und mit uns um den Display-Takt konkurrieren.
    SDL_Window *win = NULL;
    // GPU-Pfad (dg_gpu.h): GLES 3.0, am PC ersatzweise Desktop-GL 3.3 Core. Klappt nichts davon, normales Fenster.
    SDL_GLContext glc = NULL;
    {
        const char *eg = SDL_getenv("DG_GPU");
        if (eg && *eg) dev.gpu = atoi(eg) != 0;
    }
    if (dev.gpu && !dev.present_fbdev) {
        static const int prof[2][3] = {{SDL_GL_CONTEXT_PROFILE_ES, 3, 0}, {SDL_GL_CONTEXT_PROFILE_CORE, 3, 3}};
        for (int k = 0; k < 2 && !glc; k++) {
            SDL_GL_ResetAttributes();
            SDL_GL_SetAttribute(SDL_GL_CONTEXT_PROFILE_MASK, prof[k][0]);
            SDL_GL_SetAttribute(SDL_GL_CONTEXT_MAJOR_VERSION, prof[k][1]);
            SDL_GL_SetAttribute(SDL_GL_CONTEXT_MINOR_VERSION, prof[k][2]);
            SDL_GL_SetAttribute(SDL_GL_DOUBLEBUFFER, 1);
            SDL_GL_SetAttribute(SDL_GL_DEPTH_SIZE, 0);
            win = SDL_CreateWindow("Daybun", SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED, dev.width, dev.height, wflags | SDL_WINDOW_OPENGL);
            if (win) glc = SDL_GL_CreateContext(win);
            if (glc && SDL_GL_MakeCurrent(win, glc) == 0 && dg_gpu_init(SDL_GL_GetProcAddress, k == 0)) {
                SDL_GL_SetSwapInterval(dev.vsync ? 1 : 0);
                break;
            }
            dg_log("gpu: %s-Kontext nicht verfügbar (%s)", k == 0 ? "GLES 3.0" : "GL 3.3", SDL_GetError());
            if (glc) SDL_GL_DeleteContext(glc);
            glc = NULL;
            if (win) SDL_DestroyWindow(win);
            win = NULL;
        }
        if (!glc) dg_log("gpu: aus, Software-Pfad");
    }
    if (!dev.present_fbdev && !win) {
        win = SDL_CreateWindow("Daybun", SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED, dev.width, dev.height, wflags);
        if (!win) { dg_log("Fenster fehlgeschlagen: %s", SDL_GetError()); SDL_Quit(); return 1; }
    }
    // Ausgabe: SDL-Renderer (Standard; skaliert ggf. per Hardware, z. B. MI_GFX auf dem Miyoo)
    // oder Fensterfläche (CPU-Skalierung) als Rückfalloption – wählbar im Geräteprofil.
    SDL_Renderer *ren = NULL;
    SDL_Texture *tex = NULL;
    int tex_w = 0, tex_h = 0;
    Uint32 tex_fmt = SDL_PIXELFORMAT_ARGB8888;
    SDL_Surface *screen = NULL, *stage = NULL;
    bool direct32 = false;
    fbdev_out fbo = {0};
    bool use_fbdev = dev.present_fbdev && fbdev_open(&fbo);
    if (dev.present_fbdev && !use_fbdev) dg_log("fbdev nicht verfuegbar, nutze SDL-Renderer");
    if (use_fbdev) {
        // SDL bleibt nur für Eingabe/Ereignisse zuständig.
#ifdef __linux__
        if (dev.flip_vsync) {
            fbo.vsync_mode = fbdev_wait_vsync(&fbo);
            fbo.var.yoffset = 0;
            ioctl(fbo.fd, FBIOPAN_DISPLAY, &fbo.var);  // einmalig Seite 0 anzeigen
            dg_log("Bildwechsel: %s", fbo.vsync_mode ? "VSync + direkt (ohne Seitenwechsel)" : "Seitenwechsel");
        }
#endif
        if (dev.present_thread) present_thread_start(&fbo, dev.scale, dev.rotate);
    } else if (glc) {
        int ow, oh;
        SDL_GL_GetDrawableSize(win, &ow, &oh);
        dg_log("Ausgabe: OpenGL %dx%d", ow, oh);
    } else if (!dev.present_surface) {
        SDL_SetHint(SDL_HINT_RENDER_SCALE_QUALITY, "0");  // nearest: scharfe Pixel
        for (int i = 0; i < SDL_GetNumRenderDrivers(); i++) {
            SDL_RendererInfo di;
            if (SDL_GetRenderDriverInfo(i, &di) == 0)
                dg_log("Render-Treiber %d: %s (flags 0x%x, %u Formate)", i, di.name, di.flags, di.num_texture_formats);
        }
        Uint32 rflags = (dev.accel ? SDL_RENDERER_ACCELERATED : 0) | (dev.vsync ? SDL_RENDERER_PRESENTVSYNC : 0);
        ren = SDL_CreateRenderer(win, -1, rflags);
        // Bevorzugt das erste native Format des Renderers mit 32 Bit (vermeidet Software-Konvertierung).
        Uint32 tfmt = SDL_PIXELFORMAT_ARGB8888;
        if (ren) {
            SDL_RendererInfo ri;
            SDL_GetRendererInfo(ren, &ri);
            for (Uint32 i = 0; i < ri.num_texture_formats; i++) {
                dg_log("  Texturformat %u: %s", i, SDL_GetPixelFormatName(ri.texture_formats[i]));
                Uint32 f = ri.texture_formats[i];
                if (f == SDL_PIXELFORMAT_ARGB8888 || f == SDL_PIXELFORMAT_RGB888) { tfmt = f; break; }
            }
            tex = SDL_CreateTexture(ren, tfmt, SDL_TEXTUREACCESS_STREAMING, dg_w, dg_h);
            tex_w = dg_w; tex_h = dg_h; tex_fmt = tfmt;
        }
        if (tex) {
            SDL_SetTextureBlendMode(tex, SDL_BLENDMODE_NONE);
            SDL_RendererInfo ri;
            SDL_GetRendererInfo(ren, &ri);
            int ow, oh;
            SDL_GetRendererOutputSize(ren, &ow, &oh);
            dg_log("Ausgabe: Renderer '%s' (flags 0x%x), Ausgabe %dx%d, Textur %s", ri.name, ri.flags, ow, oh,
                   SDL_GetPixelFormatName(tfmt));
        } else {
            dg_log("Renderer nicht verfuegbar (%s), nutze Fensterflaeche", SDL_GetError());
            if (ren) SDL_DestroyRenderer(ren);
            ren = NULL;
        }
    }
    if (!ren && !use_fbdev && !glc) {
        screen = SDL_GetWindowSurface(win);
        if (!screen) { dg_log("Fensterflaeche fehlgeschlagen: %s", SDL_GetError()); SDL_Quit(); return 1; }
        dg_log("Ausgabe: Fensterflaeche %dx%d, %s", screen->w, screen->h, SDL_GetPixelFormatName(screen->format->format));
        direct32 = screen->format->BytesPerPixel == 4 && screen->format->Rmask == 0x00FF0000 && screen->format->Bmask == 0x000000FF;
        // Andere Formate: Zwischenfläche in XRGB8888, SDL konvertiert beim Blit.
        stage = direct32 ? NULL : SDL_CreateRGBSurfaceWithFormat(0, screen->w, screen->h, 32, SDL_PIXELFORMAT_XRGB8888);
    }

    game_set_args(n_kv, kv);
    game_set_system(system, next_file);
    // Fortsetzen nur bei echten Starts: nie in der Shell, in Tests, Aufnahmen oder Editor-Läufen. Start mit Level-Wahl
    // (launch.sh: --arg level=… --arg skip=1) beginnt frisch, legt beim Verlassen aber den neuen Stand ab.
    int resume = (system || max_ticks || shot || shots || input_file || fast || print_outbox) ? 0 : 2;
    for (int i = 0; i < n_kv && resume; i++)
        resume = (!strncmp(kv[i], "level=", 6) || !strncmp(kv[i], "skip=", 5)) ? 1 : 0;
    game_set_resume(force_resume >= 0 ? force_resume : resume);
    if (system) game_set_cloud(cloud_dir);
    game_set_device(dev.name);
    worker_start();
    dg_game *game = game_open(gamedir);
    long long lua_mtime = game_sources_stamp(game);  // main.lua + alle per dg.include geladenen Dateien

    dg_input in = {0};
    if (input_file && !load_script(input_file)) {   // fehlendes Skript = Testfehler, nicht still ohne Eingaben weiterlaufen
        dg_log("Tastenskript %s nicht lesbar - Abbruch", input_file);
        return 2;
    }
    bool use_evdev = evdev_open(&dev, &in);
    if (use_evdev) dg_log("Eingabe: evdev %s (direkt, ohne SDL)", dev.evdev_path);
    dg_stats st = {0};
    bool running = true, show_stats = dev.stats;
    Uint64 freq = SDL_GetPerformanceFrequency(), period = freq / DG_TICK_HZ;
    Uint64 next = SDL_GetPerformanceCounter(), win_start = next;
    double win_work = 0, win_max = 0, win_game = 0, win_present = 0, win_wait = 0;
    int win_ticks = 0;

    int win_keys = 0;  // Tasten-Ereignisse pro Sekunde (Diagnose: kommt noch Eingabe an?)
    while (running) {
        wd.beat++;
        wd.phase = 1;
        SDL_Event e;
        while (SDL_PollEvent(&e)) {
            if (e.type == SDL_QUIT) running = false;
            else if ((e.type == SDL_KEYDOWN || e.type == SDL_KEYUP) && !e.key.repeat && !use_evdev) {
                set_button(&in, button_for_key(&dev, e.key.keysym.sym), e.type == SDL_KEYDOWN);
                win_keys++;
            }
            else if (e.type == SDL_CONTROLLERBUTTONDOWN || e.type == SDL_CONTROLLERBUTTONUP)
                set_button(&in, button_for_pad(&dev, e.cbutton.button), e.type == SDL_CONTROLLERBUTTONDOWN);
            else if (e.type == SDL_CONTROLLERAXISMOTION && e.caxis.axis <= SDL_CONTROLLER_AXIS_RIGHTY) {
                // Analogwerte für Spiele, die sie nutzen (Lua stick(1|2)): Totzone abziehen, in 1/64-Stufen (reproduzierbar)
                const int v = e.caxis.value, dz = dev.stick_deadzone * 2 / 3, a = v < 0 ? -v : v;
                const float f = a <= dz ? 0.0f : (float)(a - dz) / (float)(32767 - dz);
                in.stick[e.caxis.axis] = (v < 0 ? -1.0f : 1.0f) * (float)(int)((f > 1 ? 1 : f) * 64.0f + 0.5f) / 64.0f;
                // Linker Analogstick wirkt zusätzlich als Steuerkreuz (Menüs, Spiele ohne Analog; gemeinsamer Nenner mit dem Miyoo)
                if (e.caxis.axis <= SDL_CONTROLLER_AXIS_LEFTY) {
                    const int dz2 = dev.stick_deadzone;
                    bool x = e.caxis.axis == SDL_CONTROLLER_AXIS_LEFTX;
                    set_button(&in, x ? DG_BTN_LEFT : DG_BTN_UP, v < -dz2);
                    set_button(&in, x ? DG_BTN_RIGHT : DG_BTN_DOWN, v > dz2);
                }
            } else if (e.type == SDL_CONTROLLERAXISMOTION &&
                       (e.caxis.axis == SDL_CONTROLLER_AXIS_TRIGGERLEFT || e.caxis.axis == SDL_CONTROLLER_AXIS_TRIGGERRIGHT)) {
                // L2/R2 liefert SDL als Achse (auch digitale Trigger wie am RG35XX: 0 oder 32767)
                set_button(&in, e.caxis.axis == SDL_CONTROLLER_AXIS_TRIGGERLEFT ? DG_BTN_L2 : DG_BTN_R2, e.caxis.value > 8000);
            } else if ((ren || glc) && win && (e.type == SDL_MOUSEMOTION || e.type == SDL_MOUSEBUTTONDOWN || e.type == SDL_MOUSEBUTTONUP ||
                                              e.type == SDL_MOUSEWHEEL)) {
                // Maus -> Framebuffer-Pixel für dg.pointer (Editor am Desktop testen); gleiche Skalierung wie die Ausgabe unten
                int mx, my, ww, wh, ow, oh;
                Uint32 mb = SDL_GetMouseState(&mx, &my);
                SDL_GetWindowSize(win, &ww, &wh);
                if (ren) SDL_GetRendererOutputSize(ren, &ow, &oh);
                else SDL_GL_GetDrawableSize(win, &ow, &oh);
                SDL_Rect dr = out_rect(ow, oh, dev.scale);
                float px = ((float)mx * ow / (ww > 0 ? ww : 1) - dr.x) * dg_w / (dr.w > 0 ? dr.w : 1);
                float py = ((float)my * oh / (wh > 0 ? wh : 1) - dr.y) * dg_h / (dr.h > 0 ? dr.h : 1);
                int b = (mb & SDL_BUTTON_LMASK ? 1 : 0) | (mb & SDL_BUTTON_RMASK ? 2 : 0) | (mb & SDL_BUTTON_MMASK ? 4 : 0);
                dg_pointer_set(px, py, b, e.type == SDL_MOUSEWHEEL ? (e.wheel.y > 0 ? 1 : e.wheel.y < 0 ? -1 : 0) : 0);
            } else if (e.type == SDL_CONTROLLERDEVICEADDED && !pad) {
                pad = SDL_GameControllerOpen(e.cdevice.which);
                rumble.pad = pad;
                if (pad) dg_log("Gamepad: %s", SDL_GameControllerName(pad));
            }
        }
        if (use_evdev) win_keys += evdev_poll(&dev, &in);
        wd.phase = 0;
        Uint64 now = SDL_GetPerformanceCounter();
        if (!fast && !dev.pace_vsync && now < next) {
            double left_ms = (double)(next - now) * 1000.0 / freq;
            if (left_ms > 2.0) SDL_Delay((Uint32)(left_ms - 1.0));
            continue;
        }
        // Zu weit hinten? Nicht aufholen (keine Tick-Sprünge), das Spiel wird dann kurz langsamer.
        next = (now - next > period * 4) ? now + period : next + period;

        Uint64 t0 = SDL_GetPerformanceCounter();
        st.tick++;
        if (n_script) script_apply((long)st.tick, &in);

        // Plattform-Tasten
        if (in.pressed[DG_BTN_MENU]) running = false;
        if (in.pressed[DG_BTN_SELECT]) show_stats = !show_stats;
        bool reload = game_error(game) && in.pressed[DG_BTN_A];
        if (dev.hotreload && st.tick % 20 == 0) {
            if (game_sources_stamp(game) != lua_mtime) reload = true;
        }
        if (reload) {
            wd.phase = 4;
            dg_log("Spiel wird neu geladen");
            game_suspend(game);  // Neuladen beim Entwickeln: Stand mitnehmen
            game_close(game);
            game = game_open(gamedir);
            lua_mtime = game_sources_stamp(game);
        }

        wd.phase = st.tick <= 3 ? 4 : 2;   // erste Bilder: Laden (Bilder, GPU-Texturen) – großzügigere Grenze
        if (!game_tick(game, &in, &st) && game_error(game)) draw_error(game_error(game));
        if (print_outbox) {   // --outbox: Nachrichten aus dg.outbox (Editor-Tests), eine Zeile je Nachricht
            const char *o = dg_mail_recv();
            for (const char *p = o; *p;) {
                const char *e2 = strstr(p, "\n\x1e");
                int n = e2 ? (int)(e2 - p) : (int)strlen(p);
                dg_log("outbox: %.*s", n, p);
                p += n + (e2 ? 2 : 0);
            }
        }
        rumble_tick();
        Uint64 t_game = SDL_GetPerformanceCounter();
        memset(in.pressed, 0, sizeof in.pressed);

        if (show_stats) {
            char buf[80];
            snprintf(buf, sizeof buf, "%.0f FPS  %.1f MS  MAX %.1f", st.fps, st.work_ms, st.work_max);
            gfx_rect(0, dg_h - 10 * dg_k, (gfx_text_width(buf) + 6) * dg_k, 10 * dg_k, 0x000000, 150, DG_BLEND_ALPHA);
            draw_runtime_text(buf, 3, dg_h / dg_k - 9, 0x9DFF9D);
        }

        // Präsentation
        wd.phase = st.tick <= 3 ? 4 : 3;
        Uint64 t_wait = 0;
        if (use_fbdev && pt.thread) {
            present_thread_submit();
        } else if (use_fbdev) {
            fbdev_present(&fbo, dev.scale, dev.rotate);
            t_wait = SDL_GetPerformanceCounter();
            fbdev_flip(&fbo);
        } else if (glc && g2d_enabled()) {
            // GPU-2D (dg_g2d.h): aufgezeichnete Befehle ins FBO abspielen, dann wie sonst mit Licht anzeigen
            int ow, oh;
            SDL_GL_GetDrawableSize(win, &ow, &oh);
            SDL_Rect dst = out_rect(ow, oh, dev.scale);
            g2d_render();
            if (shot_due(shot, shots, (long)st.tick, max_ticks, game_wants_quit(game))) {
                uint32_t *buf = realloc(gl_shot, (size_t)DG_W * DG_H * 4);
                if (buf) { gl_shot = buf; gl_shot_w = DG_W; gl_shot_h = DG_H; g2d_grab(gl_shot); }
            }
            dg_gpu_present_tex(g2d_texture(), DG_W, DG_H, ow, oh, dst.x, dst.y, dst.w, dst.h, dst.w != DG_W || dst.h != DG_H, true, 0);
            dg_gpu_lights_done();
            t_wait = SDL_GetPerformanceCounter();
            SDL_GL_SwapWindow(win);
            g2d_frame_end();
        } else if (glc) {
            int ow, oh;
            SDL_GL_GetDrawableSize(win, &ow, &oh);
            SDL_Rect dst = out_rect(ow, oh, dev.scale);
            dg_gpu_present(dg_fb_main, dg_w, dg_h, ow, oh, dst.x, dst.y, dst.w, dst.h, dg_w > DG_W);
            if (shot || shots) grab_gl(dst.x, dst.y, dst.w, dst.h, oh);
            t_wait = SDL_GetPerformanceCounter();
            SDL_GL_SwapWindow(win);
        } else if (ren) {
            int ow, oh;
            SDL_GetRendererOutputSize(ren, &ow, &oh);
            if (tex_w != dg_w || tex_h != dg_h) {  // Spiel hat die Auflösung gewechselt (gfx.screen)
                SDL_Texture *t2 = SDL_CreateTexture(ren, tex_fmt, SDL_TEXTUREACCESS_STREAMING, dg_w, dg_h);
                if (t2) {
                    SDL_DestroyTexture(tex);
                    tex = t2; tex_w = dg_w; tex_h = dg_h;
                    SDL_SetTextureBlendMode(tex, SDL_BLENDMODE_NONE);
#if SDL_VERSION_ATLEAST(2, 0, 12)
                    // gemalte native Auflösung im größeren Fenster: weich skalieren; 320×240 bleibt pixelscharf
                    SDL_SetTextureScaleMode(tex, dg_w > DG_W ? SDL_ScaleModeLinear : SDL_ScaleModeNearest);
#endif
                }
            }
            SDL_Rect dst = out_rect(ow, oh, dev.scale);
            SDL_UpdateTexture(tex, NULL, dg_fb_main, dg_w * 4);
            SDL_SetRenderDrawColor(ren, 0, 0, 0, 255);
            SDL_RenderClear(ren);
            SDL_RenderCopy(ren, tex, NULL, &dst);
            SDL_RenderPresent(ren);
        } else {
            SDL_Surface *target = direct32 ? screen : stage;
            if (SDL_MUSTLOCK(target)) SDL_LockSurface(target);
            gfx_present_32((uint32_t *)target->pixels, target->w, target->h, target->pitch / 4, dev.scale);
            if (SDL_MUSTLOCK(target)) SDL_UnlockSurface(target);
            if (!direct32) SDL_BlitSurface(stage, NULL, screen, NULL);
            SDL_UpdateWindowSurface(win);
        }

        // Messung: Arbeit pro Tick (update + draw + present)
        Uint64 t_end = SDL_GetPerformanceCounter();
        if (!t_wait) t_wait = t_end;
        double work = (double)(t_wait - t0) * 1000.0 / freq;  // echte Arbeit, ohne Warten auf den Bildwechsel
        win_work += work;
        win_game += (double)(t_game - t0) * 1000.0 / freq;
        win_present += (double)(t_wait - t_game) * 1000.0 / freq;
        win_wait += (double)(t_end - t_wait) * 1000.0 / freq;
        if (work > win_max) win_max = work;
        win_ticks++;
        Uint64 tnow = SDL_GetPerformanceCounter();
        if (tnow - win_start >= freq) {
            double secs = (double)(tnow - win_start) / freq;
            st.fps = win_ticks / secs;
            st.work_ms = win_work / win_ticks;
            st.work_max = win_max;
            st.game_ms = win_game / win_ticks;
            st.present_ms = win_present / win_ticks;
            int flips = pt.flips;
            if (flips > 0) dg_log("ausgabe-thread: vsync-warten %.2fms schreiben %.2fms pro Bild", pt.wait_ms / flips, pt.write_ms / flips);
            pt.flips = 0;
            pt.wait_ms = pt.write_ms = 0;
            char g2s[260];
            g2d_stats(g2s, sizeof g2s);   // GPU-2D: Draw-Calls, Ecken, CPU-Ebenen, Abspielzeit je Bild (leer, wenn aus)
            dg_log("stats tick=%llu fps=%.1f work=%.2fms (spiel %.2f + ausgabe %.2f) max=%.2fms vsync-warten=%.2fms%s%d tasten=%d%s",
                   (unsigned long long)st.tick, st.fps, st.work_ms, st.game_ms, st.present_ms, st.work_max, win_wait / win_ticks,
                   pt.thread ? " angezeigt=" : "", pt.thread ? flips : 0, win_keys, g2s);
            win_keys = 0;
            win_start = tnow; win_work = win_max = win_game = win_present = win_wait = 0; win_ticks = 0;
        }
        if (shots) {
            // --shots 60,120: Bild nach diesen Ticks; Name aus --shot (Muster mit %ld) oder shot_<tick>.bmp
            for (const char *p = shots; *p;) {
                long t = strtol(p, (char **)&p, 10);
                if (t == (long)st.tick) {
                    char name[600];
                    if (shot && strstr(shot, "%ld")) snprintf(name, sizeof name, shot, t);
                    else snprintf(name, sizeof name, "shot_%05ld.bmp", t);
                    save_shot(name);
                }
                while (*p == ',' || *p == ' ') p++;
            }
        }
        if (max_ticks && (long)st.tick >= max_ticks) running = false;
        if (game_wants_quit(game)) running = false;
    }

    if (shot && !shots) save_shot(shot);
    wd.phase = 4;
    game_suspend(game);  // MENU, dg.quit, Fenster zu, SIGTERM (SDL_QUIT): Stand fürs Fortsetzen ablegen
    wd.phase = 5;
    wd.stop = 1;  // ab hier: spätestens nach 2,5 s ist Schluss, egal was blockiert
    int exit_code = game_error(game) ? 1 : 0;
    game_close(game);
    motor(false);
    audio_close();
    if (pad) SDL_GameControllerClose(pad);
    if (stage) SDL_FreeSurface(stage);
    present_thread_stop();
    if (use_fbdev) fbdev_close(&fbo);
    if (tex) SDL_DestroyTexture(tex);
    if (ren) SDL_DestroyRenderer(ren);
    if (glc) { g2d_shutdown(); dg_gpu_shutdown(); SDL_GL_DeleteContext(glc); }
    if (win) SDL_DestroyWindow(win);
    SDL_Quit();
    dg_log("dgrun beendet");
    return exit_code;
}
