// dgcore – weiche Schrift (Paket E3, docs/engine/SCHRIFT-HD.md).
//
// Spiele mit game.json "font": "smooth" bekommen beim i18n-Build (engine/tools/i18n/i18n.py build,
// smoothfont.py) je Sprache einen Glyphen-Atlas: lang/<code>.font.png/.txt (1×) und lang/<code>.font@2x.png/.txt
// (HD). Das Sprachpaket nennt ihn (font = "lang/<code>.font"); i18n.set lädt ihn mit gfx.font. Solange ein Atlas
// geladen ist, zeichnen gfx_text*, gfx_text_outline*, gfx_text_fx und gfx_text_width (dg_gfx.c) über dieses Modul:
// kantengeglättete Glyphen (Deckung) mit Umriss und Schatten aus dem Distanzfeld, getönt in die Textfarbe.
// Ohne Atlas (alle anderen Spiele) bleibt die 5×7-Pixelschrift unverändert (bitgleich).
//
// Gezeichnet wird ausschließlich über gfx_blit_sub (dg_gfx.c), je Glyphe und Durchgang ein Aufruf – ein GPU-
// Aufzeichner kann dort Glyphen-Quads mitschreiben (Atlas = dg_font_atlas()).
#pragma once
#include "dg_gfx.h"

// Atlas laden: base = "<spielordner>/lang/<code>.font" (ohne Endung). Im HD-Build (DG_HD ≥ 2) wird
// <base>@2x.png/.txt bevorzugt, sonst <base>.png/.txt. false, wenn nichts Brauchbares da ist (Pixelschrift bleibt).
bool dg_font_load(const char *base);
void dg_font_clear(void);
bool dg_font_on(void);
const dg_image *dg_font_atlas(void);   // NULL ohne Atlas

// Zeichnen wie gfx_text_fx (fx->scale = Bildpixel je Pixel der 5×7-Schrift, grow/Schatten/Welle in Bildpixeln)
void dg_font_text_fx(const char *s, int x, int y, const dg_text_fx *fx);
// gfx_text_k / gfx_text_scaled / gfx_text: Schlagschatten wie bisher (dunkel, versetzt), dann Schrift
void dg_font_text_plain(const char *s, int x, int y, uint32_t rgb, int scale, int k);
// gfx_text_outline(_k): Schatten (Umriss k nach unten), Umriss k, Schrift
void dg_font_text_outline(const char *s, int x, int y, uint32_t rgb, uint32_t outline, int scale, int k);
// Tintenbreite in logischen Pixeln bei Stufe scale (aufgerundet) – passt zu dem, was gezeichnet wird
int dg_font_width(const char *s, int scale);
