-- dg.lib("util") – kleine Hilfen, die fast jedes Daybun-Spiel braucht (Mathe, Zufall, Töne, Knöpfe).
-- @version 1
--
-- Gemeinsame Engine-Bibliothek: eingebettet in dgrun (python dg.py embed -> src/dg_lib_lua.h), läuft in der
-- Sandbox des Spiels wie dessen eigener Code und wird pro Spiel nur einmal geladen. Nutzung:
--   local U = dg.lib("util", 1)                 -- 1 = mindestens nötige Version
--   local clamp, lerp, midi = U.clamp, U.lerp, U.midi
-- Vertrag: Versionen sind nur additiv (neue Funktionen). Ändert sich das Verhalten einer Funktion, bekommt sie einen
-- neuen Namen – Spiele, die v1 nutzen, laufen bit-genau weiter (Replays, Golden Frames).
-- Die Funktionen sind wortgleich mit den Kopien, die bisher in den Spielen standen (Umfrage: docs/ARCHITEKTUR.md §3.4).

local U = { version = 1 }
local pi = math.pi
local TAU = pi * 2

-- clamp(v, a, b): v in [a, b]. Bewusst mit and/or (NaN bleibt NaN, bei a > b gewinnt a für v < a).
function U.clamp(v, a, b) return v < a and a or (v > b and b or v) end
-- lerp(a, b, t): linear zwischen a und b (t = 0..1, nicht begrenzt; Ganzzahlen bleiben Ganzzahlen).
function U.lerp(a, b, t) return a + (b - a) * t end
-- sign(v): -1, 0 oder 1
function U.sign(v) return v > 0 and 1 or (v < 0 and -1 or 0) end
-- wrap_angle(a): Winkel nach [-pi, pi)
function U.wrap_angle(a) return (a + pi) % TAU - pi end
-- ease_out(t): kubisch abbremsend, t wird auf 0..1 begrenzt
function U.ease_out(t) t = U.clamp(t, 0, 1); return 1 - (1 - t) ^ 3 end
-- ease_back(t): mit kleinem Überschwinger am Ende, t wird auf 0..1 begrenzt
function U.ease_back(t)
  t = U.clamp(t, 0, 1)
  local c = 1.70158
  return 1 + (c + 1) * (t - 1) ^ 3 + c * (t - 1) ^ 2
end

-- rnd(a, b): Kommazahl in [a, b) aus math.random (zur Laufzeit nachgeschlagen, wie in den Spielen)
function U.rnd(a, b) return a + math.random() * (b - a) end
-- pick(t): zufälliges Element einer Liste (leere Liste: Fehler wie math.random(0))
function U.pick(t) return t[math.random(#t)] end

-- midi(n): Frequenz in Hz der MIDI-Note n (69 = A4 = 440 Hz) – für sfx.play
function U.midi(n) return 440 * 2 ^ ((n - 69) / 12) end

-- safe_btn(name) / safe_btnp(name): wie btn/btnp, aber false statt Fehler, wenn die Plattform die Taste nicht
-- anbietet (z. B. START/MENU gehören auf manchen Geräten dem System).
function U.safe_btn(n) local ok, v = pcall(btn, n); return ok and v end
function U.safe_btnp(n) local ok, v = pcall(btnp, n); return ok and v end

return U
