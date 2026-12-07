-- dg.lib("wind") – verankerter Wind für Pflanzen: Böen laufen als Welle über die Karte, der Held biegt Halme beiseite.
-- Grundregel (docs/research/HASENHAIN-ANIMATIONEN.md, Kap. 1.4): Fuß, Stamm, Stiel und Schatten bewegen sich NIE.
-- Bewegt werden nur gebackene Biegebilder <bild>_wl1, _wl2, _wr1, _wr2 (Stufe 1 = leichte, 2 = volle Biegung nach
-- links/rechts; bei kleinen Pflanzen darf 2 = 1 sein), in denen allein die oberen Pixelzeilen um ganze Pixel verschoben
-- sind (Bake: z. B. engine/art_src/hasenhain/build_wind.py). Bilder ohne Biegebilder (Pilze, Kästen, Briefkasten, Steine …) bleiben starr – es wird nie ein ganzes Sprite verschoben.
-- @version 1
--
--   local WIND = dg.lib("wind", 1)
--   local wind = WIND.new{ dir = { 1, 0.35 } }        -- Windrichtung (Böen-Front wandert in diese Richtung)
--   -- je Bild und Objekt (o.x, o.y = Fußpunkt in Weltpixeln):
--   wind:touch(o, held.x, held.y, t, held.moving)     -- Held läuft durch: Pflanze weicht aus, federt zurück
--   gfx.spr(wind:image("adv_flowers", o, t), sx, sy, { pivot = true })
--
-- Optionen von WIND.new: dir {x, y}, speed (px/Tick der Böen-Front, 1.1), period (Ticks zwischen Böen-Fenstern, 360),
--   gust (Dauer einer Böe in Ticks, 84), settle (Zurückschwingen, 40), jitter (Zufall je Objekt in Ticks, 28),
--   levels {bild = 0 | 2} (ohne Nachschauen festlegen: 0 = starr, 2 = hat Biegebilder).
-- wind:bend(x, y, t, seed) -> -1..1 (Böe an dieser Stelle; meist 0 = Ruhe, wie Stardew Valley)
-- wind:levels(img) -> 0 | 2 (hat das Bild Biegebilder? einmal über <bild>_wr1 nachgeschaut und gemerkt)
-- Kosten: ein paar sin/Ganzzahl-Operationen je sichtbarer Pflanze und Bild, keine Zusatz-Zeichenaufrufe.
-- Vertrag: Versionen nur additiv (neue Funktionen); Verhalten bestehender Funktionen bleibt.

local Wind = { version = 1 }
Wind.__index = Wind

local floor, sin, cos, exp, abs, sqrt, pi = math.floor, math.sin, math.cos, math.exp, math.abs, math.sqrt, math.pi

-- deterministischer Ganzzahl-Hash -> 0..1 (gleiche Böen auf PC, Gerät und im Editor)
local function hash(n)
  n = floor(n) & 0x7fffffff
  n = (n * 374761393 + 668265263) & 0x7fffffff
  n = ((n ~ (n >> 13)) * 1274126177) & 0x7fffffff
  return (n ~ (n >> 16)) / 0x7fffffff
end
Wind.hash = hash

function Wind.new(o)
  o = o or {}
  local d = o.dir or { 1, 0.35 }
  local l = sqrt(d[1] * d[1] + d[2] * d[2])
  if l == 0 then l, d = 1, { 1, 0 } end
  local w = setmetatable({
    dx = d[1] / l, dy = d[2] / l, sign = d[1] < 0 and -1 or 1,
    speed = o.speed or 1.1, period = o.period or 360, gust = o.gust or 84, settle = o.settle or 40,
    jitter = o.jitter or 28, known = {},
  }, Wind)
  for k, v in pairs(o.levels or {}) do w.known[k] = v end
  return w
end

-- Böe an (x, y) zur Zeit t: Die Front läuft mit `speed` in Windrichtung, jede Böe hat eigene Stärke und Startzeit.
function Wind:bend(x, y, t, seed)
  local along = x * self.dx + y * self.dy
  local tau = t - along / self.speed + (seed or 0)
  local P = self.period
  local n = floor(tau / P)
  local u = tau - n * P
  local g, st = self.gust, self.settle
  u = u - hash(n) * (P - g - st)                 -- Böen kommen unregelmäßig (alle ≈ 4–8 s)
  if u < 0 or u >= g + st then return 0 end
  local s = 0.6 + 0.4 * hash(n + 101)            -- Stärke dieser Böe
  if u < g then
    local flutter = 0.8 + 0.2 * sin(u * 0.45 + (seed or 0))
    return self.sign * s * sin(pi * u / g) * flutter
  end
  return -self.sign * 0.5 * s * sin(pi * (u - g) / st)  -- kurz zurückschwingen, dann Ruhe
end

-- Biegestufen eines Bildes: 2 (Biegebilder da) oder 0 (starr). Fehlende Bilder liefern bei gfx.pivot 0, 0.
function Wind:levels(img)
  local k = self.known[img]
  if k then return k end
  k = 0
  if gfx and gfx.pivot then
    local px, py = gfx.pivot(img .. "_wr1")
    if px ~= 0 or py ~= 0 then k = 2 end
  end
  self.known[img] = k
  return k
end

-- Held in der Nähe des Fußpunkts (r px seitlich, 7 px in der Tiefe) und in Bewegung: Pflanze weicht zur Seite aus.
function Wind:touch(o, hx, hy, t, moving, r)
  if not moving then return end
  r = r or 9
  local dx = o.x - hx
  if abs(dx) < r and abs(o.y - hy) < 7 then
    o._wind_t = t
    o._wind_d = dx > 0 and 1 or (dx < 0 and -1 or (o._wind_d or 1))
  end
end

-- Ausweichen und gedämpftes Zurückfedern nach dem Durchlaufen (1 = ganz gebogen)
local function push(o, t)
  local t0 = o._wind_t
  if not t0 then return 0 end
  local dt = t - t0
  if dt > 60 then o._wind_t = nil; return 0 end
  return (o._wind_d or 1) * exp(-dt / 13) * cos(dt * 0.2)
end

-- Bildname für Objekt o (Fußpunkt o.x, o.y) zur Zeit t: Grundbild oder eine Biegestufe.
function Wind:image(img, o, t)
  local k = self:levels(img)
  if k == 0 then return img end
  local seed = o._wind_seed
  if not seed then
    seed = hash(floor(o.x) * 7 + floor(o.y) * 131) * self.jitter
    o._wind_seed = seed
  end
  local b = self:bend(o.x, o.y, t, seed) + push(o, t)
  if b > 1 then b = 1 elseif b < -1 then b = -1 end
  local lv = floor(abs(b) * k + 0.5)
  if lv == 0 then return img end
  if lv > k then lv = k end
  return img .. (b > 0 and "_wr" or "_wl") .. lv
end

return Wind
