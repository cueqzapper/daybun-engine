// dgcore – Lua-Spielumgebung (Sandbox + SDK-API).
#pragma once
#include "dg.h"

typedef struct dg_game dg_game;

void game_set_args(int n, char **kv);           // "k=v"-Paare, in Lua als dg.args
void game_set_system(bool on, const char *next_file);  // Systemoberfläche (Daybun-Shell): darf Spiele starten
void game_set_cloud(const char *dir);           // Cloud-Ordner des Sync-Dienstes (dgsync.sh), nur für die Shell
void game_set_device(const char *name);         // Gerätename aus der ini, in Lua als dg.device
void game_set_lang(const char *code);           // Sprachvorgabe der Plattform (dg.deflang), sonst $DG_LANG
void game_set_resume(int mode);                 // Fortsetzen: 0 aus, 1 nur speichern (Level-Wahl), 2 laden + speichern
void game_suspend(dg_game *g);                  // ruft suspend() des Spiels (Stand fürs Fortsetzen ablegen)
bool game_wants_quit(const dg_game *g);         // Spiel/Shell hat dg.quit()/dg.launch() aufgerufen
dg_game *game_open(const char *game_dir);       // lädt main.lua und ruft init()
void game_close(dg_game *g);
bool game_tick(dg_game *g, const dg_input *in, const dg_stats *st);  // update() + draw()
const char *game_error(const dg_game *g);        // NULL, wenn alles läuft
const char *game_dir(const dg_game *g);
long long game_sources_stamp(const dg_game *g);  // ändert sich, wenn main.lua oder eine per dg.include geladene Datei sich ändert
