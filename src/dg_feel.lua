-- dgcore – feel-API: Game-Feel-Bausteine. Trauma-Screenshake, Hit-Stop, Zeitlupe, Federn, Kamera mit Look-Ahead,
-- Squash & Stretch, Nachbilder, Staub, Treffer, FOV-Kick. Entwurf: docs/research/MOTION-POSTFX-JUICE.md §5.
-- Läuft beim Spielstart in der Sandbox (wie Spielcode, ohne Sonderrechte), wie dg_anim.lua.
-- Eingebettet als dg_feel_lua.h – nach Änderungen: python dg.py embed (dg.py native/build machen das automatisch).
--
-- Die Engine ruft die hier zurückgegebene Tick-Funktion vor jedem update() auf: Trauma klingt ab, Hit-Stop und
-- Zeitlupe zählen herunter. Hit-Stop und Zeitlupe sind bewusst Spiellogik (tickgenau, deterministisch, über
-- feel.steps()). Alles andere ist kosmetisch; Rauschen kommt aus dg.noise, nie aus math.random.
-- Zeiten in Ticks (60/s), Längen in Pixeln, Winkel in Radiant.

local feel = {}
local dg, fx, gfx, post = dg, fx, gfx, post
local noise, rumble = dg.noise, dg.rumble
local burst, spr = fx.burst, gfx.spr
local floor, sqrt, min, max, abs, cos, pi = math.floor, math.sqrt, math.min, math.max, math.abs, math.cos, math.pi
local type, pairs, setmetatable = type, pairs, setmetatable

local function clamp(v, a, b) return v < a and a or (v > b and b or v) end
local function round(v) return floor(v + 0.5) end
local function approach(v, t, d) if v < t then return min(v + d, t) end return max(v - d, t) end

local T = 0  -- Ticks seit Spielstart (nur feel)

-- Globale Regler (Systemmenü, Barrierefreiheit): shake = 0 schaltet Wackeln ab (Reisekrankheit),
-- flash = 0 Silhouetten-Blitze und post-Blitze aus feel.hit, hitstop = 0 den Hit-Stop.
local cfg = { shake = 1, flash = 1, hitstop = 1 }
function feel.set(t) for k, v in pairs(t) do if cfg[k] ~= nil then cfg[k] = v end end end
function feel.get(k) return cfg[k] end

-- --- Trauma-Screenshake (Eiserloh, GDC 2016) --------------------------------------------------------------
-- Trauma 0..1 wird addiert und klingt linear ab; Stärke = Trauma². Rauschen pro Achse mit eigenem Seed.
-- 2D: ganzzahlige Verschiebung (Pixelart springt in ganzen Pixeln). 3D: NUR Rotation (yaw, pitch-px, roll).
local SH = { x = 6, y = 5, freq = 0.35, yaw = 0.03, pitch = 6, roll = 0.04, decay = 1.2 / 60, pow = 2, seed = 7 }
local trauma = 0
local dirk = { x = 0, y = 0, a = 0, t = 0, t0 = 1 }  -- gerichteter Stoß (Celeste DirectionalShake)

function feel.shake_cfg(t) for k, v in pairs(t) do if SH[k] ~= nil then SH[k] = v end end end
function feel.trauma(a)
  if a then trauma = clamp(trauma + a, 0, 1) end
  return trauma
end
function feel.shake_dir(dx, dy, amount, ticks)
  local l = sqrt(dx * dx + dy * dy)
  if l < 1e-6 then return end
  dirk.x, dirk.y, dirk.a, dirk.t0 = dx / l, dy / l, amount or 3, ticks or 12
  dirk.t = dirk.t0
end
local function dir_off()
  if dirk.t <= 0 then return 0, 0 end
  local q = dirk.t / dirk.t0
  local o = dirk.a * q * cos((dirk.t0 - dirk.t) * 1.7)  -- Stoß, dann Nachzittern entlang der Richtung
  return dirk.x * o, dirk.y * o
end
local function amt() return trauma ^ SH.pow * cfg.shake end
-- -> dx, dy (ganze Pixel) für die 2D-Kamera
function feel.shake2d()
  local s, t = amt(), T * SH.freq
  local ox, oy = dir_off()
  return round(SH.x * s * noise(SH.seed, t) + ox * cfg.shake), round(SH.y * s * noise(SH.seed + 1, t) + oy * cfg.shake)
end
-- -> dyaw (rad), dpitch (px), droll (rad) für die 3D-Kamera
function feel.shake3d()
  local s, t = amt(), T * SH.freq
  local ox, oy = dir_off()
  return SH.yaw * s * noise(SH.seed + 2, t) + ox * 0.004 * cfg.shake, SH.pitch * s * noise(SH.seed + 3, t) + oy * cfg.shake,
         SH.roll * s * noise(SH.seed + 4, t)
end

-- --- Hit-Stop und Zeitlupe (Spiellogik) --------------------------------------------------------------------
-- feel.hitstop(n, {shake=px}): die nächsten n Ticks liefert feel.steps() 0 (Logik steht, Grafik darf zittern).
-- feel.slowmo(scale, ticks [, ease]): Zeitlupe, die letzten ease Ticks weich zurück auf 1.
-- Im Spiel:  for _ = 1, feel.steps() do update_play() end   (oder dt = feel.dt() für dt-basierte Physik)
local stop, stop_t0, stop_shake, frozen = 0, 1, 0, false
local slow = { s = 1, t = 0, t0 = 0, ease = 0 }
local acc, steps_now, dt_now = 0, 1, 1

function feel.hitstop(n, o)
  n = floor((n or 3) * cfg.hitstop)
  if n > stop then stop, stop_t0 = n, n end
  stop_shake = o and o.shake or stop_shake
end
function feel.frozen() return frozen end
-- Zittern des Opfers während des Hit-Stops (nur Grafik, Hitbox steht; Sakurai) -> dx, dy
function feel.hitshake(vertical)
  if not frozen or stop_shake == 0 then return 0, 0 end
  local a = round(stop_shake * (stop + 1) / stop_t0) * ((stop % 2 == 0) and 1 or -1)
  if vertical then return 0, a end
  return a, 0
end
function feel.slowmo(scale, ticks, ease)
  slow.s, slow.t0 = clamp(scale or 0.3, 0.05, 1), ticks or 30
  slow.t, slow.ease = slow.t0, ease or floor(slow.t0 / 4)
end
function feel.dt() return dt_now end
function feel.steps() return steps_now end
function feel.time() return T end

-- --- Federn (kritisch gedämpft, semi-implizit, feste 60 Hz) -------------------------------------------------
-- feel.spring(freq_hz, damping, start) -> s:to(ziel) s:kick(geschw./s) s:set(x) s:update() -> s.x
local Spring = {}
Spring.__index = Spring
function feel.spring(freq, zeta, x)
  return setmetatable({ x = x or 0, v = 0, target = x or 0, w = 2 * pi * (freq or 3), z = zeta or 0.8 }, Spring)
end
function Spring:to(t) self.target = t; return self end
function Spring:kick(v) self.v = self.v + v; return self end
function Spring:set(x) self.x, self.v, self.target = x, 0, x; return self end
function Spring:update(dt)
  local h, w = (dt or 1) / 60, self.w
  self.v = self.v + ((self.target - self.x) * w * w - 2 * self.z * w * self.v) * h
  self.x = self.x + self.v * h
  return self.x
end

-- FOV-Kick: feel.fovkick(basis [, {freq=, zeta=}]) -> f:set(extra) (Ziel, z. B. +0.18 beim Boost), f:kick(v), f:update() -> fov
local Fov = {}
Fov.__index = Fov
function feel.fovkick(base, o)
  o = o or {}
  return setmetatable({ base = base or 1.25, s = feel.spring(o.freq or 2.2, o.zeta or 0.75, 0), max = o.max or 0.35 }, Fov)
end
function Fov:set(extra) self.s:to(extra or 0); return self end
function Fov:kick(v) self.s:kick(v); return self end
function Fov:update() return self.base + clamp(self.s:update(), -self.max, self.max) end

-- --- 2D-Kamera: Totzone, Look-Ahead, asymmetrische Glättung (Eiserloh) ---------------------------------------
-- feel.cam{deadzone=12, lookahead=24, ahead_k=0.06, smooth_x=0.14, smooth_y=0.08, fall=0.22, x=, y=, bounds={x0,y0,x1,y1}}
-- c:follow(zx, zy, vx, vy) (Ziel = linke obere Bildschirmecke, die das Ziel zentrieren würde); c:pos() -> ganzzahlig mit Shake
local Cam = {}
Cam.__index = Cam
function feel.cam(o)
  o = o or {}
  return setmetatable({ x = o.x or 0, y = o.y or 0, ax = 0, dz = o.deadzone or 12, look = o.lookahead or 24, ak = o.ahead_k or 0.06,
                        sx = o.smooth_x or 0.14, sy = o.smooth_y or 0.08, fall = o.fall or 0.22, bounds = o.bounds, shake = o.shake ~= false,
                        vx = 0, vy = 0 }, Cam)
end
function Cam:follow(zx, zy, vx, vy)
  vx, vy = vx or 0, vy or 0
  self.ax = self.ax + (vx * self.look - self.ax) * self.ak
  local tx, ty = zx + self.ax, zy
  local d = tx - self.x
  if abs(d) > self.dz then tx = self.x + d - (d > 0 and self.dz or -self.dz) else tx = self.x end
  local ox, oy = self.x, self.y
  self.x = self.x + (tx - self.x) * self.sx
  self.y = self.y + (ty - self.y) * ((vy > 1 and ty > self.y) and self.fall or self.sy)  -- beim Fallen schneller folgen
  local b = self.bounds
  if b then self.x, self.y = clamp(self.x, b[1], b[3]), clamp(self.y, b[2], b[4]) end
  self.vx, self.vy = self.x - ox, self.y - oy
  return self
end
function Cam:pos()
  local dx, dy = 0, 0
  if self.shake then dx, dy = feel.shake2d() end
  return floor(self.x) + dx, floor(self.y) + dy
end

-- --- Squash & Stretch (Celeste-Werte, gedrosselt auf amount = 0.7 für 16–32-px-Figuren) ----------------------
-- q = feel.squash([amount]); q:jump() q:land(k 0..1) q:duck() q:set(sx, sy) q:update(); zeichnen mit
-- gfx.spr(bild, x, y, {pivot=true, sx=q.sx, sy=q.sy}) bzw. a:draw(x, y, {sx=q.sx, sy=q.sy})
local Sq = {}
Sq.__index = Sq
function feel.squash(amount) return setmetatable({ sx = 1, sy = 1, k = amount or 0.7, rate = 1.75 / 60 }, Sq) end
function Sq:set(sx, sy) self.sx, self.sy = 1 + (sx - 1) * self.k, 1 + (sy - 1) * self.k; return self end
function Sq:jump() return self:set(0.6, 1.4) end
function Sq:land(k) k = clamp(k or 1, 0, 1); return self:set(1 + 0.6 * k, 1 - 0.6 * k) end
function Sq:duck() return self:set(1.4, 0.6) end
function Sq:update() self.sx, self.sy = approach(self.sx, 1, self.rate), approach(self.sy, 1, self.rate); return self end

-- --- Nachbilder / Silhouetten-Trail -------------------------------------------------------------------------
-- tr = feel.trail{n=4, every=4, life=12, color=0xff8fd0, color2=, mode="silhouette"|"dither"|"sprite", blend="alpha"|"add", alpha=170}
-- (additiv leuchtet schön auf dunklem Grund, auf hellem Pastell wird es weiß – dort "alpha")
-- if tr:update(schnell) then tr:push(bild, x, y, flip) end   (Welt-Koordinaten der linken oberen Ecke)
-- tr:push_anim(a, fussx, fussy, flip)  – aktueller Frame einer anim;  tr:draw(camx, camy)
local Trail = {}
Trail.__index = Trail
function feel.trail(o)
  o = o or {}
  return setmetatable({ n = o.n or 4, every = o.every or 4, life = o.life or 12, color = o.color or 0xff8fd0, color2 = o.color2,
                        mode = o.mode or "silhouette", blend = o.blend or "alpha", alpha = o.alpha or 170, list = {}, cd = 0 }, Trail)
end
function Trail:update(on)
  local l = self.list
  for i = #l, 1, -1 do
    l[i].age = l[i].age + 1
    if l[i].age >= self.life then table.remove(l, i) end
  end
  if not on then self.cd = 0; return false end
  self.cd = self.cd - 1
  if self.cd <= 0 then self.cd = self.every; return true end
  return false
end
function Trail:push(img, x, y, flip, sx, sy)
  local l = self.list
  if #l >= self.n then table.remove(l, 1) end
  l[#l + 1] = { img = img, x = x, y = y, flip = flip, sx = sx, sy = sy, age = 0 }
end
function Trail:push_anim(a, x, y, flip)
  local img, dx, dy, fl = a:sprite(x, y, flip)
  self:push(img, dx, dy, fl)
end
function Trail:clear() self.list = {} end
local topt = {}
local function lerp_rgb(a, b, t)
  local ar, ag, ab = a >> 16 & 255, a >> 8 & 255, a & 255
  return (floor(ar + ((b >> 16 & 255) - ar) * t) << 16) | (floor(ag + ((b >> 8 & 255) - ag) * t) << 8) | floor(ab + ((b & 255) - ab) * t)
end
function Trail:draw(camx, camy)
  camx, camy = camx or 0, camy or 0
  for _, e in ipairs(self.list) do
    local q = 1 - e.age / self.life
    for k in pairs(topt) do topt[k] = nil end
    topt.flip = e.flip
    if e.sx or e.sy then topt.sx, topt.sy = e.sx or 1, e.sy or 1 end
    local c = self.color2 and lerp_rgb(self.color, self.color2, 1 - q) or self.color
    if self.mode == "dither" then
      topt.silhouette, topt.dither = c, floor(255 * q)
    elseif self.mode == "silhouette" then
      topt.silhouette, topt.alpha, topt.blend = c, floor(self.alpha * q), self.blend
    else
      topt.alpha, topt.blend = floor(self.alpha * q), self.blend
    end
    spr(e.img, floor(e.x - camx), floor(e.y - camy), topt)
  end
end

-- --- Treffer-Blitz: feel.flash(obj [, ticks]) merkt sich das Ende; feel.flashing(obj) -> true solange aktiv ------
function feel.flash(obj, n) if cfg.flash > 0 then obj._flash_until = T + (n or 4) end end
function feel.flashing(obj) return obj._flash_until ~= nil and T < obj._flash_until end

-- --- Staub und Aufprall (Presets über fx.burst; Welt-Koordinaten wie fx.draw) ---------------------------------
function feel.dust_jump(x, y, c)
  burst{ x = x, y = y, n = 5, angle = -pi / 2, spread = 1.2, speed = 0.3, speed2 = 1.1, life = 12, life2 = 20, size = 2, size2 = 0,
         drag = 0.85, gravity = -0.01, color = c or 0xffffff, color2 = c or 0xffffff, alpha = 210, shape = "disc" }
end
function feel.dust_land(x, y, k, c)
  k = clamp(k or 1, 0, 1)
  local n = 2 + floor(4 * k)
  for s = -1, 1, 2 do
    burst{ x = x + s * 3, y = y, n = n, angle = s > 0 and -0.25 or pi + 0.25, spread = 0.35, speed = 0.6 + k, speed2 = 1.2 + 1.6 * k,
           life = 12, life2 = 22, size = 2 + floor(k * 1.5), size2 = 0, drag = 0.84, gravity = -0.015, color = c or 0xffffff,
           color2 = c or 0xffffff, alpha = 220, shape = "disc" }
  end
end
function feel.dust_turn(x, y, dir, c)
  burst{ x = x, y = y, n = 3, angle = dir > 0 and pi + 0.5 or -0.5, spread = 0.4, speed = 0.4, speed2 = 1.0, life = 10, life2 = 16,
         size = 2, size2 = 0, drag = 0.85, gravity = -0.02, color = c or 0xffffff, alpha = 200, shape = "disc" }
end
-- feel.impact(x, y, dir, power [, {color=, screen={sx, sy}}]): Funken, Trauma, Rumble, Schockring (mit Bildschirmposition)
function feel.impact(x, y, dir, power, o)
  power = clamp(power or 0.5, 0, 1)
  o = o or {}
  local c = o.color or 0xffffff
  burst{ x = x, y = y, n = 6 + floor(power * 10), angle = dir and (dir > 0 and 0 or pi) or 0, spread = dir and 0.9 or pi,
         speed = 1, speed2 = 2.5 + power * 3, life = 8, life2 = 18, size = 1, size2 = 0, drag = 0.86, color = c, color2 = o.color2 or c,
         blend = "add", shape = "streak" }
  feel.trauma(0.12 + 0.3 * power)
  if power > 0.5 then rumble(40 + floor(power * 80), power > 0.8 and 3 or 2) end
  if post and o.screen and power > 0.3 then
    post.kick{ shock = { o.screen[1], o.screen[2], r = 24 + 40 * power, w = 6 + 4 * power, amp = 2 + 3 * power }, t = 14 }
  end
end

-- feel.hit{target=obj, dir=±1, power=0..1, x=, y=, screen={sx,sy}, knock=px/Tick, flash=ticks}
-- Bündelt alles für einen Treffer: Hit-Stop n(power), Silhouetten-Blitz am Ziel, Rückstoß, Trauma, Richtungs-Stoß,
-- Rumble, Funken und – bei power > 0.7 – chromatische Aberration. -> Hit-Stop-Ticks
function feel.hit(o)
  local p = clamp(o.power or 0.5, 0, 1)
  local n = floor(2 + p * 6)
  feel.hitstop(n, { shake = o.shake or (1 + floor(p * 2)) })
  local e = o.target
  if e then
    feel.flash(e, o.flash or 4)
    if o.dir and e.vx then e.vx = e.vx + o.dir * (o.knock or 2) * (0.5 + p) end
  end
  if o.dir then feel.shake_dir(o.dir, 0, 1.5 + p * 3, 10) end
  if o.x and o.y then feel.impact(o.x, o.y, o.dir, p, o) else feel.trauma(0.12 + 0.3 * p) end
  if post and p > 0.7 and cfg.flash > 0 then post.kick{ ca = 1 + 2 * p, t = 8 } end
  return n
end

-- --- Unschärfelänge mit Hysterese für 2D-Direktbefehle (post.dirblur) -------------------------------------------
-- b = feel.blurlen{shutter=0.5, min=3, max=12}; local L = b:update(geschwindigkeit_px)  -> ganzzahlig (0 = aus)
local BL = {}
BL.__index = BL
function feel.blurlen(o)
  o = o or {}
  return setmetatable({ shutter = o.shutter or 0.5, min = o.min or 3, max = o.max or 12, L = 0, on = false }, BL)
end
function BL:update(v)
  local t = min(abs(v) * self.shutter, self.max)
  self.L = self.L + (t - self.L) * (t > self.L and 0.6 or 0.35)
  self.on = self.on and self.L >= self.min * 0.7 or self.L >= self.min
  return self.on and floor(self.L + 0.5) or 0
end

function feel.reset()
  trauma, stop, frozen, acc, steps_now, dt_now = 0, 0, false, 0, 1, 1
  dirk.t, slow.t, slow.s = 0, 0, 1
end

feel.clamp, feel.round, feel.approach = clamp, round, approach
_ENV.feel = feel

-- Tick (von der Engine vor jedem update() gerufen)
return function()
  T = T + 1
  if trauma > 0 then trauma = max(0, trauma - SH.decay) end
  if dirk.t > 0 then dirk.t = dirk.t - 1 end
  frozen = stop > 0
  if frozen then
    stop = stop - 1
    steps_now, dt_now = 0, 0
    return
  end
  local s = 1
  if slow.t > 0 then
    slow.t = slow.t - 1
    s = slow.s
    if slow.ease > 0 and slow.t < slow.ease then s = s + (1 - s) * (1 - slow.t / slow.ease) end
  end
  dt_now = s
  acc = acc + s
  steps_now = floor(acc + 1e-9)
  acc = acc - steps_now
end
