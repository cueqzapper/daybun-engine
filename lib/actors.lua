-- dg.lib("actors") – Figuren für Draufsicht-Spiele: NPCs (stehen, schlendern, Wege ablaufen, zum Spieler drehen,
-- ansprechen), Gegner (einfache KI-Zustände), Treffer mit Rückstoß, Geschosse. Läuft mit dg.lib("topdown") (Kollision,
-- Wege, Kamera) und zeichnet Bilder nach Namensschema "<sprite>_<down|up|side>_<bild>" (side schaut nach rechts, links
-- wird gespiegelt) – oder eigene Bildlisten.
-- @version 1
--
--   local AC = dg.lib("actors", 1)
--   local npc = AC.new{ x = 120, y = 80, sprite = "npc_oma", frames = 2, move = "wander", radius = 3, talk = "oma_hello" }
--   npc:update(map, { player = hero, blocked = fn }) ; npc:draw(cam)
--   local e = AC.new{ x =, y =, sprite = "en_slime", frames = 2, dirs = false, ai = "chaser", hp = 2, speed = 0.6 }
--   AC.hit(e, hero.x, hero.y, 1, 3)  -- Schaden, Rückstoß (px/Tick), Unverwundbarkeit, Blinken
--   AC.shoot(shots, x, y, vx, vy, { img = "fx_spit", life = 90, dmg = 1 }); AC.update_shots(shots, map, ziele, on_hit)
-- Bewegung (move): stand | wander (radius Zellen um den Start) | path (Punkte {{x,y}…} in Zellen, loop) | goto (Ziel-
--   zelle über TD.path). Gegner-KI (ai): wander | chaser (verfolgt in Sichtweite) | flyer (Sinusflug, prallt ab) |
--   shooter (hält Abstand, schießt) | still.
-- Vertrag: Versionen nur additiv (neue Funktionen); Verhalten bestehender Funktionen bleibt (Replays, Golden Frames).

local AC = { version = 1 }
local TD = dg.lib("topdown", 1)
local floor, max, min, abs, sqrt = math.floor, math.max, math.min, math.abs, math.sqrt
local random = math.random

AC.DIRV = { down = { 0, 1 }, up = { 0, -1 }, left = { -1, 0 }, right = { 1, 0 } }

-- Richtung aus einem Vektor (die größere Achse gewinnt)
function AC.dir_of(dx, dy, def)
  if dx == 0 and dy == 0 then return def or "down" end
  if abs(dx) > abs(dy) then return dx > 0 and "right" or "left" end
  return dy > 0 and "down" or "up"
end

local Actor = {}
Actor.__index = Actor
AC.Actor = Actor

-- AC.new{x, y, sprite, frames = 3 (0 stehen, 1/2 Schritte) | 2 (0/1), dirs = true (false: "<sprite>_<bild>"), hw = 5,
--   hh = 6, speed = 0.9, dir = "down", move, ai, hp, …} – alle weiteren Felder bleiben am Objekt (props, talk, kind …)
function AC.new(o)
  local a = setmetatable(o or {}, Actor)
  a.x, a.y = a.x or 0, a.y or 0
  a.hx, a.hy = a.x, a.y               -- Heimat
  a.hw, a.hh = a.hw or 5, a.hh or 6
  a.speed = a.speed or 0.8
  a.dir = a.dir or "down"
  a.frames = a.frames or 3
  a.anim_t, a.moving = 0, false
  a.vx, a.vy = 0, 0                   -- Rückstoß
  a.inv, a.flash, a.knock = 0, 0, 0
  a.hp = a.hp or 1
  a.state, a.state_t = a.state or "idle", 0
  a.wait = a.wait or 0
  a.alive = a.alive ~= false
  return a
end

function Actor:set_state(s) if self.state ~= s then self.state, self.state_t = s, 0 end end

function Actor:face(dir) if dir then self.dir = dir end end
function Actor:face_to(x, y) self.dir = AC.dir_of(x - self.x, y - self.y, self.dir) end

-- Bildname für den aktuellen Zustand
function Actor:image()
  if self.img then return self.img, self.flip end
  local f = 0
  if self.moving then
    if self.walk_cycle then
      f = self.walk_cycle[(self.anim_t // (self.anim_ticks or 7)) % #self.walk_cycle + 1]
    elseif self.frames >= 3 then
      local seq = (self.anim_t // (self.anim_ticks or 9)) % 4
      f = (seq == 1 and 1) or (seq == 3 and 2) or 0
    else
      f = (self.anim_t // (self.anim_ticks or 10)) % 2
    end
  elseif self.idle_anim and self.frames >= 2 then
    f = (self.anim_t // (self.idle_ticks or 30)) % 2
  end
  if self.dirs == false then return self.sprite .. "_" .. f, self.dir == "left" end
  local d = self.dir
  local flip = false
  if d == "left" then d, flip = "side", true elseif d == "right" then d = "side" end
  return self.sprite .. "_" .. d .. "_" .. f, flip
end

-- weicher Pixel-Schatten (flache Ellipse) unter dem Fußpunkt; r = halbe Breite
function AC.shadow(sx, sy, r, a)
  a = a or 80
  r = max(2, r)
  gfx.rect(sx - r + 2, sy - 3, 2 * r - 3, 1, 0x2a1030, a)
  gfx.rect(sx - r, sy - 2, 2 * r + 1, 2, 0x2a1030, a)
  gfx.rect(sx - r + 2, sy, 2 * r - 3, 1, 0x2a1030, a)
end

local SPR = {}
-- zeichnen (Fußpunkt = Pivot unten Mitte). o: {dy = Höhenversatz (Sprung), tint, alpha, shadow = true}
function Actor:draw(cam, o)
  if not self.alive and not self.dying then return end
  if self.flash > 0 and (self.flash // 2) % 2 == 1 and not (o and o.no_blink) then return end
  local sx, sy = cam:to_screen(self.x, self.y)
  local img, flip = self:image()
  local dy = (o and o.dy) or self.z or 0
  if (o == nil or o.shadow ~= false) and self.shadow ~= false then
    AC.shadow(sx, sy, max(4, self.hw + 2) - floor(dy / 6))
  end
  SPR.flip, SPR.pivot = flip, true
  SPR.tint, SPR.tintamt, SPR.alpha = nil, nil, nil
  if self.inv > 0 and self.hurt_tint ~= false and (self.inv // 3) % 2 == 0 then SPR.tint, SPR.tintamt = 0xffffff, 170 end
  if o and o.tint then SPR.tint, SPR.tintamt = o.tint, o.tintamt or 140 end
  if o and o.alpha then SPR.alpha = o.alpha end
  if self.sx then SPR.sx, SPR.sy = self.sx, self.sy else SPR.sx, SPR.sy = nil, nil end
  gfx.spr(img, sx, sy - floor(dy), SPR)
end

-- Kollisionsbox (für Treffer): x0, y0, x1, y1 in Weltpixeln
function Actor:box() return self.x - self.hw, self.y - self.hh - (self.tall or 8), self.x + self.hw, self.y end

function AC.overlap(a, b)
  local ax0, ay0, ax1, ay1 = a:box()
  local bx0, by0, bx1, by1
  if b.box then bx0, by0, bx1, by1 = b:box() else bx0, by0, bx1, by1 = b[1], b[2], b[3], b[4] end
  return ax0 < bx1 and bx0 < ax1 and ay0 < by1 and by0 < ay1
end

function AC.dist(a, b) local dx, dy = a.x - b.x, a.y - b.y; return sqrt(dx * dx + dy * dy) end

-- Schritt in Richtung (dx, dy) mit Kartenkollision; aktualisiert Blickrichtung/Animation
function Actor:step(map, dx, dy, ctx)
  if dx == 0 and dy == 0 then self.moving = false; return nil end
  local info = TD.move(map, self, dx, dy, ctx and ctx.move_opt)
  self.dir = AC.dir_of(dx, dy, self.dir)
  self.moving = (info.dx ~= 0 or info.dy ~= 0)
  return info
end

-- Ziel (Weltpixel) ansteuern, 4-Richtungen (erst die größere Achse): -> true, wenn angekommen
function Actor:walk_to(map, tx, ty, ctx)
  local dx, dy = tx - self.x, ty - self.y
  if abs(dx) <= self.speed and abs(dy) <= self.speed then self.x, self.y = tx, ty; self.moving = false; return true end
  local sx, sy = 0, 0
  if abs(dx) > self.speed then sx = dx > 0 and self.speed or -self.speed
  else sy = dy > 0 and self.speed or -self.speed end
  if abs(dx) > self.speed and abs(dy) > self.speed and abs(dy) > abs(dx) then sx, sy = 0, dy > 0 and self.speed or -self.speed end
  local info = self:step(map, sx, sy, ctx)
  if info and info.dx == 0 and info.dy == 0 then
    self.stuck = (self.stuck or 0) + 1
  else
    self.stuck = 0
  end
  return false
end

-- Rückstoß und Timer (für alle Figuren je Tick)
function Actor:tick_common(map, ctx)
  self.anim_t = self.anim_t + 1
  self.state_t = self.state_t + 1
  if self.inv > 0 then self.inv = self.inv - 1 end
  if self.flash > 0 then self.flash = self.flash - 1 end
  if self.knock > 0 then
    self.knock = self.knock - 1
    TD.move(map, self, self.vx, self.vy, ctx and ctx.move_opt)
    self.vx, self.vy = self.vx * 0.82, self.vy * 0.82
    return true
  end
  return false
end

-- --- NPC-Verhalten ------------------------------------------------------------------------------------------------
-- ctx = {player = {x, y}, blocked = fn(tx, ty), talking = bool (steht still und schaut zum Spieler)}
function Actor:update(map, ctx)
  ctx = ctx or {}
  if self.dying then
    self.dying = self.dying - 1
    if self.dying <= 0 then self.dying = nil end
    return
  end
  if not self.alive then return end
  if self:tick_common(map, ctx) then return end
  if self.ai then return AC.ai(self, map, ctx) end
  if self.talking or ctx.freeze then
    self.moving = false
    if ctx.player and self.turn ~= false then self:face_to(ctx.player.x, ctx.player.y) end
    return
  end
  local mv = self.move or "stand"
  if mv == "stand" then
    self.moving = false
    -- ab und zu umschauen
    if self.look and self.state_t % (self.look_every or 150) == 0 then
      local dirs = { "down", "left", "right", "down", "up" }
      self.dir = dirs[random(#dirs)]
    end
  elseif mv == "wander" then
    if not self.target then
      if self.wait > 0 then self.wait = self.wait - 1; self.moving = false; return end
      local r = self.radius or 3
      local hx, hy = floor(self.hx / 16), floor(self.hy / 16)
      local tx, ty = hx + random(-r, r), hy + random(-r, r)
      local f = map:flags_at(tx, ty)
      if f & (TD.F.SOLID | TD.F.WATER | TD.F.DYN | TD.F.HOLE) == 0 and not (ctx.blocked and ctx.blocked(tx, ty)) then
        self.target = { TD.cell_center(tx, ty) }
      else
        self.wait = 20
      end
    else
      local done = self:walk_to(map, self.target[1], self.target[2], ctx)
      if done or (self.stuck or 0) > 20 then self.target = nil; self.wait = 60 + random(0, 90); self.stuck = 0 end
    end
  elseif mv == "path" and self.path and #self.path > 0 then
    self.pi = self.pi or 1
    if self.wait > 0 then self.wait = self.wait - 1; self.moving = false; return end
    local p = self.path[self.pi]
    local tx, ty = TD.cell_center(p[1] or p.x, p[2] or p.y)
    if self:walk_to(map, tx, ty, ctx) then
      self.wait = self.pause or 20
      if self.pi >= #self.path then
        if self.loop == false then self.pi = #self.path; self.move = "stand" else self.pi = 1 end
      else self.pi = self.pi + 1 end
    elseif (self.stuck or 0) > 40 then self.wait = 30; self.stuck = 0 end
  elseif mv == "goto" and self.goal then
    -- Weg über die Karte (TD.path), einmal geplant
    if not self.route then
      local sx, sy = map:cell_of(self.x, self.y - 2)
      self.route = TD.path(map, sx, sy, self.goal[1], self.goal[2], { blocked = ctx.blocked, near = self.goal.near }) or {}
      self.ri = 1
    end
    local c = self.route[self.ri]
    if not c then self.moving = false; self.move = "stand"; self.route = nil; if self.on_arrive then self.on_arrive(self) end; return end
    local tx, ty = TD.cell_center(c.x, c.y)
    if self:walk_to(map, tx, ty, ctx) then self.ri = self.ri + 1 end
  else
    self.moving = false
  end
end

-- --- Gegner-KI ---------------------------------------------------------------------------------------------------
-- Zustände: idle (warten) -> wander -> chase (Spieler in Sicht) ; hurt läuft über knock/inv ; shooter: aim/fire
function AC.ai(a, map, ctx)
  local p = ctx.player
  local kind = a.ai
  local d = p and AC.dist(a, p) or 1e9
  local sight = (a.sight or 5) * 16
  if kind == "still" then a.moving = false; return end
  if kind == "flyer" then
    a.vxf = a.vxf or (random() < 0.5 and -1 or 1) * a.speed
    a.vyf = a.vyf or (random() < 0.5 and -1 or 1) * a.speed * 0.6
    if p and d < sight and a.state_t % 90 < 50 then   -- auf den Spieler zuflattern
      a.vxf = a.vxf + (p.x - a.x) * 0.002
      a.vyf = a.vyf + (p.y - a.y) * 0.002
      local s = sqrt(a.vxf * a.vxf + a.vyf * a.vyf)
      if s > a.speed * 1.4 then a.vxf, a.vyf = a.vxf / s * a.speed * 1.4, a.vyf / s * a.speed * 1.4 end
    end
    local info = TD.move(map, a, a.vxf, a.vyf + math.sin(a.anim_t * 0.15) * 0.3, ctx.move_opt)
    if info.hit_x then a.vxf = -a.vxf end
    if info.hit_y then a.vyf = -a.vyf end
    a.dir = a.vxf < 0 and "left" or "right"
    a.moving = true
    a.z = 6 + math.sin(a.anim_t * 0.12) * 2
    return
  end
  if kind == "shooter" and p and d < sight then
    a:face_to(p.x, p.y)
    a.moving = false
    if a.state_t > (a.fire_every or 100) then
      a.state_t = 0
      if a.on_fire then a.on_fire(a, p) end
    end
    return
  end
  if (kind == "chaser") and p and d < sight and not ctx.peaceful then
    a:set_state("chase")
    local dx, dy = p.x - a.x, p.y - a.y
    local s = sqrt(dx * dx + dy * dy)
    if s > 1 then
      local sp = a.chase_speed or a.speed
      -- kurze Pausen zwischen Hüpfern (Schleim)
      if a.hop and (a.state_t % 40) > 24 then a.moving = false; return end
      a:step(map, dx / s * sp, dy / s * sp, ctx)
    end
    return
  end
  -- umherwandern
  a:set_state(a.state == "chase" and "idle" or a.state)
  if not a.target then
    if a.wait > 0 then a.wait = a.wait - 1; a.moving = false; return end
    local r = a.radius or 3
    local hx, hy = floor(a.hx / 16), floor(a.hy / 16)
    local tx, ty = hx + random(-r, r), hy + random(-r, r)
    if map:flags_at(tx, ty) & (TD.F.SOLID | TD.F.WATER | TD.F.DYN | TD.F.HOLE) == 0 then a.target = { TD.cell_center(tx, ty) } else a.wait = 10 end
  else
    local done = a:walk_to(map, a.target[1], a.target[2], ctx)
    if done or (a.stuck or 0) > 12 then a.target = nil; a.wait = 30 + random(0, 60); a.stuck = 0 end
  end
end

-- --- Treffer -------------------------------------------------------------------------------------------------------
-- AC.hit(ziel, von_x, von_y, schaden, kraft = 3, {inv = 40, knock = 10, flash = 0}) -> true, wenn getroffen (nicht unverwundbar)
function AC.hit(t, fx, fy, dmg, power, o)
  if t.inv > 0 or not t.alive then return false end
  o = o or {}
  local dx, dy = t.x - fx, t.y - fy
  local s = sqrt(dx * dx + dy * dy)
  if s < 0.01 then dx, dy, s = 0, 1, 1 end
  power = power or 3
  t.vx, t.vy = dx / s * power, dy / s * power
  t.knock = o.knock or 10
  t.inv = o.inv or 40
  t.flash = o.flash or 0
  t.hp = t.hp - (dmg or 1)
  t.target = nil
  if t.hp <= 0 then t.alive = false; t.dying = o.dying or 18 end
  return true
end

-- --- Geschosse ---------------------------------------------------------------------------------------------------
-- AC.shoot(liste, x, y, vx, vy, {img, life = 120, dmg = 1, r = 4, owner, z = 6, spin}) -> geschoss
function AC.shoot(list, x, y, vx, vy, o)
  o = o or {}
  local s = { x = x, y = y, vx = vx, vy = vy, img = o.img, life = o.life or 120, dmg = o.dmg or 1, r = o.r or 4,
              owner = o.owner, z = o.z or 6, t = 0, color = o.color, wall = o.wall ~= false }
  list[#list + 1] = s
  return s
end

-- bewegen; ziele = Liste von Figuren; on_hit(geschoss, ziel) -> true = Geschoss weg. Wände löschen (wall ~= false).
function AC.update_shots(list, map, targets, on_hit)
  for i = #list, 1, -1 do
    local s = list[i]
    s.x, s.y, s.t, s.life = s.x + s.vx, s.y + s.vy, s.t + 1, s.life - 1
    local dead = s.life <= 0
    if not dead and s.wall then
      local f = map:flags_at(floor(s.x / 16), floor(s.y / 16))
      if f & (TD.F.SOLID | TD.F.DYN) ~= 0 then dead = true; s.hit_wall = true end
    end
    if not dead and targets then
      for _, t in ipairs(targets) do
        if t.alive and t ~= s.owner then
          local x0, y0, x1, y1 = t:box()
          if s.x + s.r > x0 and s.x - s.r < x1 and s.y + s.r > y0 and s.y - s.r < y1 + s.z then
            if on_hit == nil or on_hit(s, t) ~= false then dead = true; break end
          end
        end
      end
    end
    if dead then table.remove(list, i); if s.on_end then s.on_end(s) end end
  end
end

function AC.draw_shots(list, cam)
  for _, s in ipairs(list) do
    local sx, sy = cam:to_screen(s.x, s.y)
    gfx.circfill(sx, sy, 2, 0x2a1030, 70)
    if s.img then gfx.spr(s.img, sx, sy - s.z, { pivot = true })
    else
      gfx.circfill(sx, sy - s.z, s.r, 0x2a1030)
      gfx.circfill(sx, sy - s.z, s.r - 1, s.color or 0xff5fb4)
      gfx.pset(sx - 1, sy - s.z - 1, 0xffffff)
    end
  end
end

-- Ziel vor der Figur (Interaktion "A drücken"): Zelle in Blickrichtung -> tx, ty
function AC.facing_cell(a, reach)
  local d = AC.DIRV[a.dir] or AC.DIRV.down
  reach = reach or 14
  return floor((a.x + d[1] * reach) / 16), floor((a.y - (a.hh or 6) + d[2] * reach) / 16)
end

return AC
