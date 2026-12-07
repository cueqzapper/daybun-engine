// dgcore – Editor-Schnittstelle (dg_edit.c): Zeiger (Maus/Touch), Postfach in beide Richtungen und die
// Pick-/Patch-Funktionen der Renderer. Für die Live-3D-Editoren im Studio (docs/editor/EDITOR-3D.md, „Engine-API“).
// Alles additiv: Spiele, die nichts davon aufrufen, verhalten sich unverändert. Ohne gemeldeten Zeiger (Gerät)
// liefert dg.pointer() nil.
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

// Zeiger in Framebuffer-Pixeln (Kommazahlen, auch außerhalb des Bildes), buttons: Bitmaske 1 links, 2 rechts,
// 4 Mitte; wheel: Rasten-Delta, wird bis zum nächsten Tick aufsummiert (Lua sieht die Summe genau einen Tick lang).
void dg_pointer_set(float x, float y, int buttons, int wheel);

// Postfach (je Richtung höchstens 64 KB; älteste Nachrichten fallen weg und werden gezählt)
void dg_mail_send(const char *msg);      // Plattform -> Lua (dg.inbox)
const char *dg_mail_recv(void);          // Lua (dg.outbox) -> Plattform: alle Nachrichten, getrennt durch "\n\x1e";
                                         // "" wenn leer. Gültig bis zum nächsten Aufruf.
int dg_mail_dropped(int dir);            // verworfene Nachrichten seit dem letzten Aufruf (0 = Eingang, 1 = Ausgang)

// Pro Tick (game_tick): Rad-Summe übernehmen
void edit_begin_tick(void);
