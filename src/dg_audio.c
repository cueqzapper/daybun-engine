// dgcore – Echtzeit-Synthesizer: 16 Stimmen, Mono-Mix, weiche Sättigung, SDL-Audio-Callback.
#define SDL_MAIN_HANDLED
#include "dg_audio.h"

#include <SDL2/SDL.h>
#include <math.h>
#include <string.h>
#ifdef __linux__
#include <fcntl.h>
#include <linux/soundcard.h>
#include <sys/ioctl.h>
#include <unistd.h>
#endif

#define MAX_VOICES 16
#define CTRL_BLOCK 32  // Frequenz/Hüllkurve alle 32 Samples neu berechnen

typedef struct {
    dg_sound s;
    int id;
    bool active, releasing;
    double phase;
    float t;            // Sekunden seit Start
    float rel_t;        // Sekunden seit Beginn des Ausklingens
    float rel_level;    // Pegel zu Beginn des Ausklingens
    float lp_state;
    uint32_t noise;
    float noise_val;
    float cur_freq, cur_env;
} voice;

static voice voices[MAX_VOICES];
static SDL_AudioDeviceID dev;
static SDL_AudioSpec have;
// OSS-Weg: eigener Thread schreibt in /dev/dsp (blockierendes write taktet den Mixer)
static int oss_fd = -1;
static SDL_mutex *oss_mutex;
#ifdef __linux__
static SDL_Thread *oss_thread;
static volatile int oss_running;
#endif

static bool ready(void) { return dev || oss_fd >= 0; }
static void lock(void) { if (dev) SDL_LockAudioDevice(dev); else if (oss_mutex) SDL_LockMutex(oss_mutex); }
static void unlock(void) { if (dev) SDL_UnlockAudioDevice(dev); else if (oss_mutex) SDL_UnlockMutex(oss_mutex); }
static int next_id = 1;
static float master = 0.7f;

static float envelope(voice *v) {
    const dg_sound *s = &v->s;
    float e = s->attack > 0 && v->t < s->attack ? v->t / s->attack : 1.0f;
    if (!v->releasing && !s->loop && v->t >= s->dur) {
        v->releasing = true;
        v->rel_t = 0;
        v->rel_level = e;
    }
    if (v->releasing) {
        float r = s->release > 0.001f ? s->release : 0.001f;
        e = v->rel_level * (1.0f - v->rel_t / r);
        if (e <= 0) { v->active = false; return 0; }
    }
    return e;
}

static float osc(voice *v, float inc) {
    float p = (float)v->phase;
    switch (v->s.wave) {
    case DG_WAVE_TRI: return p < 0.5f ? 4 * p - 1 : 3 - 4 * p;
    case DG_WAVE_SQUARE: return p < v->s.duty ? 0.7f : -0.7f;
    case DG_WAVE_SAW: return (2 * p - 1) * 0.7f;
    case DG_WAVE_NOISE:
        if (p < inc) {  // bei jedem Periodenwechsel neuer Zufallswert (Tonhöhe = "Körnung")
            v->noise ^= v->noise << 13; v->noise ^= v->noise >> 17; v->noise ^= v->noise << 5;
            v->noise_val = (int32_t)v->noise * (1.0f / 2147483648.0f);
        }
        return v->noise_val * 0.8f;
    default: return sinf(p * 6.2831853f);
    }
}

static void mix(void *ud, Uint8 *stream, int len) {
    (void)ud;
    int ch = have.channels, frames = len / (int)(sizeof(int16_t) * ch);
    int16_t *out = (int16_t *)stream;
    float rate = (float)have.freq, dt = 1.0f / rate;
    for (int f0 = 0; f0 < frames; f0 += CTRL_BLOCK) {
        int n = frames - f0 < CTRL_BLOCK ? frames - f0 : CTRL_BLOCK;
        float buf[CTRL_BLOCK] = {0};
        for (int i = 0; i < MAX_VOICES; i++) {
            voice *v = &voices[i];
            if (!v->active) continue;
            const dg_sound *s = &v->s;
            float env = envelope(v);
            if (!v->active) continue;
            float freq = s->freq;
            if (s->freq2 > 0 && s->freq2 != s->freq && !s->loop && s->dur > 0) {
                float k = v->t / s->dur;
                freq = s->freq * powf(s->freq2 / s->freq, k > 1 ? 1 : k);
            }
            if (s->vib_depth > 0) freq *= 1.0f + s->vib_depth * sinf(v->t * s->vib_rate * 6.2831853f);
            float inc = freq / rate;
            float amp = env * s->vol, lp = s->lowpass;
            for (int k = 0; k < n; k++) {
                v->phase += inc;
                if (v->phase >= 1.0) v->phase -= 1.0;
                float x = osc(v, inc) * amp;
                if (lp > 0) { v->lp_state += (x - v->lp_state) * lp; x = v->lp_state; }
                buf[k] += x;
            }
            v->t += n * dt;
            if (v->releasing) v->rel_t += n * dt;
        }
        for (int k = 0; k < n; k++) {
            float x = buf[k] * master;
            x = x * (27 + x * x) / (27 + 9 * x * x);  // weiche Sättigung statt hartem Clipping
            if (x > 1) x = 1;
            if (x < -1) x = -1;
            int16_t sv = (int16_t)(x * 30000);
            for (int c = 0; c < ch; c++) out[(f0 + k) * ch + c] = sv;
        }
    }
}

#ifdef __linux__
static volatile int oss_done;  // 1 = Schreib-Thread ist beendet

static int oss_loop(void *ud) {
    (void)ud;
    int16_t buf[512 * 2];
    while (oss_running) {
        SDL_LockMutex(oss_mutex);
        mix(NULL, (Uint8 *)buf, sizeof buf);
        SDL_UnlockMutex(oss_mutex);
        if (write(oss_fd, buf, sizeof buf) < 0) SDL_Delay(5);
    }
    oss_done = 1;
    return 0;
}

// Öffnen in einem Hilfs-Thread: Beim Kaltstart (Onion setzt die letzte App fort, bevor sein
// audioserver läuft) kann open()/ioctl() über libpadsp ewig blockieren. Dann lieber ohne Ton.
static struct { const char *path; volatile int state; int fd; } oss_try;  // state: 0 läuft, 1 fertig, 2 aufgegeben

static int oss_open_thread(void *ud) {
    (void)ud;
    int fd = open(oss_try.path, O_WRONLY);
    if (fd >= 0) {
        int frag = (4 << 16) | 10, fmt = AFMT_S16_LE, ch = 2, spd = 22050;
        ioctl(fd, SNDCTL_DSP_SETFRAGMENT, &frag);
        ioctl(fd, SNDCTL_DSP_SETFMT, &fmt);
        ioctl(fd, SNDCTL_DSP_CHANNELS, &ch);
        ioctl(fd, SNDCTL_DSP_SPEED, &spd);
    }
    if (oss_try.state == 2) { if (fd >= 0) close(fd); return 0; }  // zu spät: niemand wartet mehr
    oss_try.fd = fd;
    oss_try.state = 1;
    return 0;
}

static bool oss_probe(const char *path) {
    oss_try.path = path; oss_try.state = 0; oss_try.fd = -1;
    SDL_Thread *t = SDL_CreateThread(oss_open_thread, "dg_audio_open", NULL);
    if (!t) return true;  // kein Thread möglich: normal (blockierend) weiter
    for (int ms = 0; ms < 2000 && oss_try.state == 0; ms += 10) SDL_Delay(10);
    if (oss_try.state == 0) {
        oss_try.state = 2;
        SDL_DetachThread(t);
        dg_log("Audio (oss): %s antwortet nicht (Audiodienst noch nicht bereit?) – ohne Ton weiter", path);
        return false;
    }
    SDL_WaitThread(t, NULL);
    if (oss_try.fd >= 0) close(oss_try.fd);  // nur Probe; das richtige Öffnen folgt sofort
    return true;
}

static bool oss_open(int rate, const char *path) {
    if (!path || !*path) path = "/dev/dsp";
    if (!oss_probe(path)) return false;
    oss_fd = open(path, O_WRONLY);
    if (oss_fd < 0) { dg_log("Audio (oss): %s nicht zu oeffnen", path); return false; }
    int frag = (8 << 16) | 10;  // 8 Fragmente à 1 KB -> geringe Latenz
    ioctl(oss_fd, SNDCTL_DSP_SETFRAGMENT, &frag);
    int fmt = AFMT_S16_LE, ch = 2, spd = rate > 0 ? rate : 22050;
    if (ioctl(oss_fd, SNDCTL_DSP_SETFMT, &fmt) < 0 || fmt != AFMT_S16_LE ||
        ioctl(oss_fd, SNDCTL_DSP_CHANNELS, &ch) < 0 || ioctl(oss_fd, SNDCTL_DSP_SPEED, &spd) < 0) {
        dg_log("Audio (oss): Format nicht einstellbar");
        close(oss_fd); oss_fd = -1; return false;
    }
    have.freq = spd; have.channels = (Uint8)ch; have.format = AUDIO_S16SYS; have.samples = 512;
    oss_mutex = SDL_CreateMutex();
    oss_running = 1;
    oss_done = 0;
    oss_thread = SDL_CreateThread(oss_loop, "dg_audio", NULL);
    dg_log("Audio: oss (%s), %d Hz, %d Kanaele", path, spd, ch);
    return true;
}
#endif

bool audio_open(int rate, const char *backend, const char *device) {
#ifdef __linux__
    if (backend && !strcmp(backend, "oss")) return oss_open(rate, device);
#endif
    (void)device;
    if (SDL_InitSubSystem(SDL_INIT_AUDIO) != 0) { dg_log("Audio: kein Subsystem (%s)", SDL_GetError()); return false; }
    SDL_AudioSpec want = {0};
    want.freq = rate > 0 ? rate : 22050;
    want.format = AUDIO_S16SYS;
    want.channels = 2;
    want.samples = 512;
    want.callback = mix;
    dev = SDL_OpenAudioDevice(NULL, 0, &want, &have, SDL_AUDIO_ALLOW_FREQUENCY_CHANGE | SDL_AUDIO_ALLOW_CHANNELS_CHANGE);
    if (!dev) { dg_log("Audio: Geraet nicht verfuegbar (%s)", SDL_GetError()); return false; }
    if (have.format != AUDIO_S16SYS) {
        dg_log("Audio: Format 0x%x nicht unterstuetzt", have.format);
        SDL_CloseAudioDevice(dev); dev = 0; return false;
    }
    dg_log("Audio: %s, %d Hz, %d Kanaele, Puffer %d", SDL_GetCurrentAudioDriver(), have.freq, have.channels, have.samples);
    SDL_PauseAudioDevice(dev, 0);
    return true;
}

void audio_close(void) {
    if (dev) SDL_CloseAudioDevice(dev);
    dev = 0;
#ifdef __linux__
    if (oss_fd >= 0) {
        oss_running = 0;
        // ein blockierendes write() darf das Beenden nicht aufhalten: höchstens 0,5 s warten
        for (int ms = 0; ms < 500 && !oss_done; ms += 5) SDL_Delay(5);
        if (!oss_done) {
            dg_log("Audio (oss): Schreib-Thread blockiert – wird zurückgelassen");
            SDL_DetachThread(oss_thread);
            oss_fd = -1;
            return;
        }
        SDL_WaitThread(oss_thread, NULL);
        close(oss_fd);
        oss_fd = -1;
        SDL_DestroyMutex(oss_mutex);
        oss_mutex = NULL;
    }
#endif
}

int audio_play(const dg_sound *s) {
    if (!ready()) return 0;
    lock();
    int best = -1;
    for (int i = 0; i < MAX_VOICES && best < 0; i++) if (!voices[i].active) best = i;
    if (best < 0) {  // alle belegt: die älteste nicht-Schleifen-Stimme ersetzen
        float oldest = -1;
        for (int i = 0; i < MAX_VOICES; i++)
            if (!voices[i].s.loop && voices[i].t > oldest) { oldest = voices[i].t; best = i; }
    }
    int id = 0;
    if (best >= 0) {
        voice *v = &voices[best];
        memset(v, 0, sizeof *v);
        v->s = *s;
        if (v->s.duty <= 0) v->s.duty = 0.5f;
        v->noise = 0x12345u + (uint32_t)next_id * 7919u;
        v->active = true;
        v->id = id = next_id++;
    }
    unlock();
    return id;
}

void audio_set(int id, float freq, float vol) {
    if (!ready() || id <= 0) return;
    lock();
    for (int i = 0; i < MAX_VOICES; i++)
        if (voices[i].active && voices[i].id == id) {
            if (freq > 0) voices[i].s.freq = freq;
            if (vol >= 0) voices[i].s.vol = vol;
        }
    unlock();
}

void audio_stop(int id) {
    if (!ready() || id <= 0) return;
    lock();
    for (int i = 0; i < MAX_VOICES; i++) {
        voice *v = &voices[i];
        if (v->active && v->id == id && !v->releasing) {
            v->releasing = true;
            v->rel_t = 0;
            v->rel_level = 1;
            v->s.loop = false;
        }
    }
    unlock();
}

void audio_master(float vol) { master = vol < 0 ? 0 : vol > 1.5f ? 1.5f : vol; }

void audio_stop_all(void) {
    if (!ready()) return;
    lock();
    for (int i = 0; i < MAX_VOICES; i++) voices[i].active = false;
    unlock();
}
