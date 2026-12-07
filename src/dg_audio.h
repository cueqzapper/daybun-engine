// dgcore – Echtzeit-Synthesizer (keine Sounddateien nötig).
#pragma once
#include "dg.h"

typedef enum { DG_WAVE_SINE, DG_WAVE_TRI, DG_WAVE_SQUARE, DG_WAVE_SAW, DG_WAVE_NOISE } dg_wave;

typedef struct {
    dg_wave wave;
    float freq, freq2;      // Hz; Gleiten von freq nach freq2 über die Dauer (exponentiell)
    float dur;              // Sekunden bis zum Ausklingen (bei loop: ignoriert)
    float attack, release;  // Sekunden
    float vol;              // 0..1
    float duty;             // Rechteck-Pulsbreite 0..1
    float vib_rate, vib_depth;  // Vibrato: Hz, Anteil (0.02 = ±2 %)
    float lowpass;          // 0 = aus, sonst 0..1 (kleiner = dumpfer)
    bool loop;              // klingt bis audio_stop()
} dg_sound;

// backend: "sdl" (Standard) oder "oss" (/dev/dsp, z. B. über Onions audioserver per libpadsp)
bool audio_open(int rate, const char *backend, const char *device);
void audio_close(void);
// Alle Stimmen sofort aus (neues Programm im Web-Player: Gerät bleibt offen, siehe web/main.c open_game)
void audio_stop_all(void);
int audio_play(const dg_sound *s);                 // liefert Stimmen-ID (>0) oder 0
void audio_set(int id, float freq, float vol);     // laufende Stimme verändern (<0 = unverändert)
void audio_stop(int id);                           // ausklingen lassen
void audio_master(float vol);
