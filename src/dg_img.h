// dgcore – Bildverwaltung eines Spiels: Namen -> Bilder, ohne feste Obergrenze.
//
// - Hash-Suche (FNV-1a, offene Adressierung) statt linearer Suche über alle Namen.
// - Einträge liegen in Blöcken zu DG_IMG_CHUNK: Zeiger auf ein Bild bleiben gültig, solange das Spiel läuft
//   (Renderer wie ray/vox/m7 merken sich dg_image-Zeiger über mehrere Takte).
// - Sprite-Blätter: ein Eintrag kann ein Rechteck in einem anderen Eintrag (dem Blatt) sein. Beim ersten Zugriff
//   lädt die Lua-Anbindung (dg_lua.c) das Blatt einmal, schneidet ALLE angemeldeten Frames dieses Blatts als
//   eigene Bilder heraus und gibt das Blatt wieder frei. Frames sind danach gewöhnliche Bilder: gfx.spr,
//   gfx.tilemap, ray/vox/m7/g3d-Texturen, smooth, Spiegeln … funktionieren ohne Sonderfall.
// Reines C ohne Lua; die Lua-API (gfx.frame, gfx.unload, gfx.images) steht in dg_lua.c.
#pragma once
#include <stddef.h>

#include "dg_gfx.h"

#define DG_IMG_NAME 64        // Länge eines Bildnamens inkl. Nullbyte (auch "blatt@x,y,w,h")
#define DG_IMG_CHUNK 256      // Einträge pro Block
#define DG_IMG_MAX 65536      // Notbremse gegen Endlosschleifen im Spielcode (Speicher begrenzt vorher)

typedef struct {
    char name[DG_IMG_NAME];
    dg_image img;             // px == NULL: (noch) nicht geladen bzw. mit gfx.unload freigegeben
    bool missing;             // Datei fehlt / Blatt fehlt -> NULL ohne erneuten Versuch
    bool hushed;              // fehlt, bisher nur von gfx.size geprüft: „Bild fehlt“ erst beim ersten Zeichnen
    bool indexed;             // nur Blätter: Frames aus art/_index.lua schon angemeldet
    int sheet;                // -1 = eigenes PNG (art/<name>.png); sonst Eintrag des Blatts
    int rx, ry, rw, rh;       // Rechteck im Blatt (nur Frames)
    int first;                // nur Blätter: erster Frame (Liste über next), -1 = keiner
    int next;                 // nur Frames: nächster Frame desselben Blatts, -1 = Ende
} dg_imgslot;

typedef struct {
    dg_imgslot **chunks;
    int n_chunks;
    int n;                    // belegte Einträge
    int *hash;                // Eintragsindex oder -1; Größe hcap (Zweierpotenz)
    int hcap;
} dg_imgreg;

dg_imgslot *imgreg_at(dg_imgreg *r, int i);
// Index des Namens oder -1
int imgreg_find(const dg_imgreg *r, const char *name);
// Neuer leerer Eintrag (nicht geladen, sheet = -1). -1 bei Speichermangel, Limit oder zu langem Namen.
int imgreg_add(dg_imgreg *r, const char *name);
// Frame im Blatt sheet anmelden bzw. einen ungeladenen Eintrag dazu machen (Liste des Blatts).
void imgreg_link(dg_imgreg *r, int frame, int sheet, int x, int y, int w, int h);
// Alle Pixel freigeben und die Tabellen leeren.
void imgreg_free(dg_imgreg *r);
// Belegter Bildspeicher (Pixel) und Anzahl geladener Bilder.
size_t imgreg_bytes(const dg_imgreg *r, int *loaded);

// Rechteck aus src kopieren (Teile außerhalb von src bleiben durchsichtig). false bei Speichermangel/leerem Rechteck.
bool img_cut(const dg_image *src, int x, int y, int w, int h, dg_image *out);
// Breite/Höhe aus dem PNG-Kopf lesen, ohne zu dekodieren.
bool img_png_size(const char *path, int *w, int *h);
