// dgcore – Erweiterungsmodule mit eigener Lua-API. Jedes Modul registriert seine Tabelle selbst
// (xxx_lua_open) und gibt beim Spielwechsel alles frei (xxx_reset). dg_lua.c ruft nur diese Funktionen,
// so bleiben die Module unabhängig voneinander (und parallel entwickelbar).
#pragma once
#include "../third_party/lua-5.4.9/src/lua.h"

void sky_lua_open(lua_State *L);   // dg_sky.c   – Himmel, Atmosphäre, volumetrische Wolken (sky.*)
void sky_reset(void);
void post_lua_open(lua_State *L);  // dg_post.c  – Nachbearbeitung, Bewegungsunschärfe, Glühen (post.*)
void post_reset(void);
void blk_lua_open(lua_State *L);   // dg_blk.c   – Block-Voxelwelt wie Minecraft (blk.*)
void blk_reset(void);
void m7_lua_open(lua_State *L);    // dg_m7.c    – Mode-7-Bodenebene mit Billboards (Kart) (m7.*)
void m7_reset(void);
void road_lua_open(lua_State *L);  // dg_road.c  – Pseudo-3D-Straße aus Segmenten (Runner) (road.*)
void road_reset(void);
void tmap_lua_open(lua_State *L);  // dg_tmap.c  – Kachelwelt mit Kollisionssensoren (Speed-2D) (tmap.*)
void g3d_lua_open(lua_State *L);   // dg_g3d.c   – Polygone für alle Renderer und 2D (g3d.*), siehe dg_g3d.h
void g3d_reset(void);
void g3d_end_tick(void);            // dg_g3d.c – Ende eines Spieltakts (Zähler, liegengebliebene Warteschlange)
int g3d_lua_mesh(lua_State *L, const char *who);   // dg_g3d.c – Modell aus Lua lesen (g3d.mesh und vox.mesh)
void tmap_reset(void);
void t3d_lua_open(lua_State *L);   // dg_t3d.c   – echte 3D-Welt auf der GPU (Polygone, Billboards, g3d) im GPU-2D-Pass (t3d.*)
void t3d_reset(void);
void edit_lua_open(lua_State *L);  // dg_edit.c – Editor: dg.pointer/inbox/outbox/decode/encode, vox.pick/patch, ray.pick
void edit_begin_tick(void);         // dg_edit.c – pro Tick (game_tick): Rad-Summe für dg.pointer

// Hilfen aus dg_lua.c für Module (Bilder nach Namen aus <spiel>/art, Farben wie in gfx.*)
#include "dg_gfx.h"
const dg_image *dg_lua_image(lua_State *L, const char *name);
uint32_t dg_lua_color(lua_State *L, int idx);
