-- dg.lib("adventure") – Point-and-Click-Adventure ohne Zeiger: Räume, Laufflächen, Zielwahl, EINE Aktionstaste,
-- Schnell-Tasche, Dialoge, Skript-Koroutinen, Heft mit Hinweisen, Fortsetzen. Für native Auflösung (gfx.screen(640, 480)).
-- @version 1
--
-- Bedienung (docs/adventure/03-STEUERUNG-UND-SPIELDESIGN.md): Steuerkreuz läuft, A = die angekündigte Aktion am
-- markierten Ziel, Y = Tasche, B = Gegenstand wegstecken / Text ganz zeigen, X = Raum-Scan, L/R = nächstes Ziel,
-- START = Heft (Ziel, Hinweise). Kein Tod, keine Sackgassen: Fehlversuche verbrauchen nichts.
--
--   local ADV = dg.lib("adventure", 1)
--   local G = ADV.new{ id = "filibuster", T = i18n.t, rooms = ROOMS, items = ITEMS, actors = ACTORS, anims = ANIM,
--                      hero = "fili", start = {room = "dorfsteg", x = 300, y = 400, face = "right"},
--                      combos = { ["holzspule+loser_faden"] = function(g) … end }, goal = function(g) return key, {h1,h2,h3} end }
--   function init() G:init() end  function update() G:update() end  function draw() G:draw() end
--   function suspend() G:suspend() end
--
-- Raum: { bg = "bild", walk = { {x,y, x,y, …}, … } (Polygone, Vereinigung), block = {…} (Löcher),
--         scale = {y0, s0, y1, s1} (Figurgröße nach Tiefe), props = { {img, x, y, z = Fußlinie, when = fn} },
--         fg = { {img, x, y, z} } (vor Figuren, deren Fuß über z liegt), actors = { id = {x, y, face, when} },
--         hotspots = { {id, name, x, y, at = {x, y}, kind = "thing"|"npc"|"exit"|"deco", look, take = item,
--                       act = fn(g, h), use = { item = fn(g, h) | true }, verb = fn(g, h) -> verb, when = fn(g)} },
--         exits = { {id, x0, y0, x1, y1, to, at = {x, y, face}} }, enter = fn(g) }
-- Skripte laufen als Koroutinen (g:run(fn)); darin: g:say(who, key, vars), g:walk(who, x, y), g:face(who, dir),
-- g:wait(n), g:choose(list) -> i, g:play(who, anim), g:give(item), g:drop(item), g:set(flag[, v]), g:go(room, x, y, face).
-- Vertrag: Versionen nur additiv.

local A = { version = 1 }
local floor, max, min, abs, sqrt = math.floor, math.max, math.min, math.abs, math.sqrt
local insert, remove, sort = table.insert, table.remove, table.sort
local RESUME = dg.lib("resume", 1)
local BU = dg.lib("bubble", 1)

local SW, SH = 640, 480
local function clamp(v, a, b) return v < a and a or (v > b and b or v) end
local function sbtn(n) local ok, v = pcall(btn, n); return ok and v end
local function sbtnp(n) local ok, v = pcall(btnp, n); return ok and v end
-- Analogsticks (Anbernic & Co.): links stufenlos laufen, rechts kurz links/rechts antippen = Ziel wechseln (wie L/R)
local function sstick(i) if not stick then return 0, 0 end; return stick(i) end
local RFLICK = { armed = true }
local function rstick_flick()
  local x = sstick(2)
  if math.abs(x) < 0.3 then RFLICK.armed = true; return 0 end
  if RFLICK.armed and math.abs(x) >= 0.6 then RFLICK.armed = false; return x > 0 and 1 or -1 end
  return 0
end
local function blip(f, d) pcall(sfx.play, { wave = "tri", freq = f or 880, freq2 = (f or 880) * 1.25, dur = d or 0.04, vol = 0.08 }) end

-- --- Geometrie ------------------------------------------------------------------------------------------------------
local function in_poly(p, x, y)
  local inside, n = false, #p
  local j = n - 1
  for i = 1, n - 1, 2 do
    local xi, yi, xj, yj = p[i], p[i + 1], p[j], p[j + 1]
    if (yi > y) ~= (yj > y) and x < (xj - xi) * (y - yi) / (yj - yi) + xi then inside = not inside end
    j = i
  end
  return inside
end

-- --- Texte ----------------------------------------------------------------------------------------------------------
local function txt(self, key, vars)
  if key == nil then return "" end
  if type(key) == "table" then return key[i18n.code] or key.en or key.de or "" end
  local full = key:find("%.") and key:sub(1, #self.id + 1) == self.id .. "." and key or (self.id .. "." .. key)
  local s = self.T(full, vars)
  return s
end
A.txt = txt

-- --- Konstruktor ----------------------------------------------------------------------------------------------------
local G = {}
G.__index = G

function A.new(cfg)
  local g = setmetatable({}, G)
  for k, v in pairs(cfg) do g[k] = v end
  g.T = cfg.T or i18n.t
  g.reach = cfg.reach or 84
  g.text_scale = cfg.text_scale or 2
  g.carried = cfg.carried  -- { stimme = { on = figur, at = 0..1 (Höhe ab Fuß), dx } }: spricht aus der Tasche der Figur
  g.colors = cfg.colors or {}
  g.ver = cfg.save_version or 1
  return g
end

-- --- Zustand --------------------------------------------------------------------------------------------------------
function G:fresh()
  local s = self.start
  self.st = { room = s.room, flags = {}, seen = {}, inv = {}, held = nil, hints = {}, x = s.x, y = s.y, face = s.face or "right" }
end

function G:flag(f) return self.st.flags[f] end
function G:set(f, v) if v == nil then v = true end self.st.flags[f] = v end
function G:has(item) for _, i in ipairs(self.st.inv) do if i == item then return true end end return false end
function G:give(item)
  if self:has(item) then return end
  insert(self.st.inv, 1, item)  -- neue Dinge vorne
  self.inv_sel = 1
  self.toast = { item = item, t = 90 }
  blip(660, 0.08); blip(990, 0.1)
end
function G:drop(item)
  for i, v in ipairs(self.st.inv) do if v == item then remove(self.st.inv, i) break end end
  if self.st.held == item then self.st.held = nil end
end

function G:save_state()
  local h = self.hero_actor
  if h then self.st.x, self.st.y, self.st.face = floor(h.x), floor(h.y), h.face end
  return self.st
end

function G:suspend()
  if self.mode == "game" or self.mode == "heft" or self.mode == "map" or self.mode == "inv" or self.mode == "scan"
     or (self.mode == "end" and self.end_continue) then RESUME.save(self.ver, self:save_state())
  elseif self.mode == "title" and self.title_st then RESUME.save(self.ver, self.title_st)  -- Titelbild aus dem Heft: Stand bleibt
  else RESUME.clear() end
end

-- --- Figuren --------------------------------------------------------------------------------------------------------
local function new_actor(g, id, def, x, y, face)
  local d = g.actors[id] or {}
  return { id = id, x = x, y = y, face = face or d.face or "right", anim = "idle", t = 0, def = d, once = nil, talk = 0,
           solid = d.solid, color = d.color or 0xffffff }
end

-- Animationsname für Zustand + Blickrichtung: <figur>_<zustand>_<side|front|back>, Rückfall auf vorhandene
function G:anim_of(a)
  local A_ = self.anims
  local view = (a.face == "up" and "back") or (a.face == "down" and "front") or "side"
  local st = a.once or ((a.talk > 0 and a.anim ~= "walk") and "talk") or a.anim  -- beim Laufen bleiben die Beine dran
  local cands = { a.id .. "_" .. st .. "_" .. view, a.id .. "_" .. st .. "_side", a.id .. "_" .. st .. "_front", a.id .. "_" .. st,
                  a.id .. "_idle_" .. view, a.id .. "_idle_side", a.id .. "_idle_front", a.id .. "_idle" }
  if st == "idle" and view == "back" then insert(cands, 2, a.id .. "_walk_back") end  -- ohne idle_back: Lauf-Frame als Ersatz
  for _, n in ipairs(cands) do if A_[n] then return A_[n], n end end
  return nil
end

-- Raumlicht + Luftperspektive als EINE Tönung: erst zum Licht mischen (überall leicht), dann zum Dunst (mit der Ferne).
-- mix(mix(c, L, a1), H, a2) = mix(c, T, A) mit A = 1 - (1-a1)(1-a2), T = (L·a1(1-a2) + H·a2) / A. Kostet nichts extra.
-- room.light = { light = 0xRRGGBB, haze = 0xRRGGBB, light_amt = 0.10, haze_far = 0.35, y_far, y_near } (y aus scale)
function G:depth_tint(y)
  local L = self.room.light
  if not L then return nil, nil end
  local s = self.room.scale or { 200, 0.5, 440, 1 }
  local yf, yn = L.y_far or s[1], L.y_near or s[3]
  local far = clamp((yn - y) / math.max(1, yn - yf), 0, 1)
  local a1, a2 = L.light_amt or 0.10, (L.haze_far or 0.35) * far
  local A = 1 - (1 - a1) * (1 - a2)
  if A < 0.004 then return nil, nil end
  local function ch(c, sh) return (c >> sh) & 255 end
  local w1, w2 = a1 * (1 - a2) / A, a2 / A
  local lc, hc = L.light or 0xffffff, L.haze or 0x808080
  local r = floor(ch(lc, 16) * w1 + ch(hc, 16) * w2 + 0.5)
  local g = floor(ch(lc, 8) * w1 + ch(hc, 8) * w2 + 0.5)
  local b = floor(ch(lc, 0) * w1 + ch(hc, 0) * w2 + 0.5)
  return (r << 16) | (g << 8) | b, floor(A * 255 + 0.5)
end

function G:depth_scale(y)
  local s = self.room.scale
  if not s then return 1 end
  local t = clamp((y - s[1]) / (s[3] - s[1]), 0, 1)
  return s[2] + (s[4] - s[2]) * t
end

local function frame_of(an, a)
  local n = #an.frames
  local fps = an.fps or 12
  local f = floor(a.t * fps / 60)
  if an.once or a.once then
    if f >= n then return n, true end
    return f + 1, false
  end
  -- stehend: Standbild; auch wenn eine Laufanimation als Ersatz dient (z. B. walk_back für den Rücken), sonst läuft sie weiter
  if a.anim == "idle" and (an.still or an.stride) then return 1 end
  if an.stride and a.anim == "walk" and not a.once then  -- Schritt folgt dem Weg: Füße rutschen nicht
    local s = a.scale_now or 1
    return floor((a.dist or 0) / math.max(1, an.stride * s) * n) % n + 1, false
  end
  if an.pingpong and n > 1 then  -- vor und zurück (einmalige Videoaufnahme als ruhige Schleife)
    local m = f % (2 * n - 2)
    return (m < n and m or 2 * n - 2 - m) + 1, false
  end
  return f % n + 1, false
end

function G:draw_actor(a)
  local an = self:anim_of(a)
  local s = self:depth_scale(a.y) * (a.def.scale or 1)
  a.scale_now = s
  -- weicher Bodenschatten
  local sw = floor(34 * s * (a.def.shadow or 1))
  if sw > 2 then
    for k = 0, 2 do gfx.rect(floor(a.x - sw + k * 6 * s), floor(a.y - 3 + k), floor(2 * sw - k * 12 * s), 5 - 2 * k, 0x101018, 45) end
  end
  if not an then gfx.circfill(floor(a.x), floor(a.y - 60 * s), floor(20 * s), a.color) return end
  local fi = frame_of(an, a)
  local flip = (a.face == "left") ~= (an.faces == "left")
  if a.face == "up" or a.face == "down" then flip = false end
  if an.faces == "left" and (a.face == "up" or a.face == "down") then flip = false end
  local tint, tamt = self:depth_tint(a.y)
  gfx.spr(an.frames[fi], floor(a.x), floor(a.y), { pivot = { an.px, an.py }, sx = s, sy = s, smooth = true, flip = flip,
                                                     tint = tint, tintamt = tamt })
  a.top = a.y - (an.h or 160) * s
  if a == self.hero_actor and self.st.held and self.items[self.st.held] then  -- Gegenstand in der Pfote
    local it = self.items[self.st.held]
    local dir = (a.face == "left") and -1 or 1
    local hx = (a.face == "up" or a.face == "down") and a.x + 26 * s or a.x + dir * 40 * s
    local isz = it.held_size or 40
    gfx.spr(it.icon, floor(hx), floor(a.y - 62 * s), { pivot = true, sx = isz * s / 64, sy = isz * s / 64, smooth = true })
  end
end

-- --- Raum -----------------------------------------------------------------------------------------------------------
function G:walkable(x, y, who)
  local r = self.room
  local ok = false
  for _, p in ipairs(r.walk or {}) do if in_poly(p, x, y) then ok = true break end end
  if not ok then return false end
  for _, p in ipairs(r.block or {}) do if in_poly(p, x, y) then return false end end
  for _, a in pairs(self.cast) do
    if a ~= who and a.solid then
      local dx, dy = (x - a.x) / a.solid, (y - a.y) / (a.solid * 0.45)
      if dx * dx + dy * dy < 1 then return false end
    end
  end
  return true
end

function G:enter(room_id, x, y, face, silent)
  if self.room then gfx.unload(self.room.bg) end
  self:end_bark()
  self.st.room = room_id
  self.st.found = self.st.found or {}
  self.st.found[room_id] = true  -- entdeckt: erscheint auf der Karte
  self.room = self.rooms[room_id]
  self.cast = {}
  local h = new_actor(self, self.hero, nil, x, y, face)
  self.hero_actor = h
  self.cast[self.hero] = h
  for id, d in pairs(self.room.actors or {}) do
    if not d.when or d.when(self) then self.cast[id] = new_actor(self, id, d, d.x, d.y, d.face) end
  end
  self.target, self.manual = nil, nil
  self.arrive_x, self.arrive_y = x, y
  self.room._bounds = nil
  self:update_camera(true)
  self.fade = 24
  if not silent and self.room.enter then self:run(function() self.room.enter(self) end) end
end

-- Figuren mit Bedingung (room.actors.<id>.when) erscheinen/verschwinden, sobald sich der Zustand ändert
function G:refresh_cast()
  if not self.room then return end
  for id, d in pairs(self.room.actors or {}) do
    local want = not d.when or d.when(self)
    if want and not self.cast[id] then self.cast[id] = new_actor(self, id, d, d.x, d.y, d.face)
    elseif not want and self.cast[id] and id ~= self.hero then self.cast[id] = nil end
  end
end

function G:go(room_id, x, y, face)
  self.fade_out = 18
  if self.co then  -- aus einem Skript: Blende abwarten
    for _ = 1, 18 do coroutine.yield() end
  end
  self:enter(room_id, x, y, face)
end

-- --- Hotspots -------------------------------------------------------------------------------------------------------
function G:visible(h)
  if h.when and not h.when(self) then return false end
  if h.take and (self:has(h.take) or self:flag("took_" .. h.id)) then return false end
  return true
end

function G:hotspots()
  local out = {}
  for _, h in ipairs(self.room.hotspots or {}) do if self:visible(h) then out[#out + 1] = h end end
  return out
end

local function hpoint(h) local at = h.at or h return at.x or at[1], at.y or at[2] end

function G:verb(h)
  local held = self.st.held
  if h.verb then local v = h.verb(self, h, held) if v then return v end end
  if h.kind == "exit" then return "go" end  -- Ausgang: immer gehen, der Gegenstand bleibt in der Pfote
  if held then
    if h.kind == "npc" then return "show" end
    return "use"
  end
  if h.kind == "npc" then return "talk" end
  if h.take then return (self.st.seen[h.id] or not h.look_first) and "take" or "look" end
  if h.act then return h.act_verb or "use" end
  return "look"
end

-- Bewertung nach 03 §2 (Abstände in 640×480 = 2 × logisch)
function G:pick_target()
  local hero = self.hero_actor
  local best, bv = nil, -1e9
  local fx, fy = 0, 0
  if hero.face == "left" then fx = -1 elseif hero.face == "right" then fx = 1 elseif hero.face == "up" then fy = -1 else fy = 1 end
  -- Gerade angekommen: Der Rückweg ist nicht das Interessanteste im Raum, bis man sich etwas bewegt hat
  local just_in = self.arrive_x and (hero.x - self.arrive_x) ^ 2 + (hero.y - self.arrive_y) ^ 2 < 60 * 60
  if not just_in then self.arrive_x = nil end
  for _, h in ipairs(self:hotspots()) do
    local hx, hy = hpoint(h)
    local dx, dy = hx - hero.x, hy - hero.y
    local d = sqrt(dx * dx + dy * dy)
    local reach = (h.reach or (h.kind == "npc" and self.reach + 12 or self.reach))
    if d <= reach then
      local cosv = d > 1 and (dx * fx + dy * fy) / d or 1
      local look = cosv > 0.7 and 1 or (cosv > 0 and 0.5 or 0)
      local bonus = ({ npc = 8, thing = 6, exit = -18, deco = 0 })[h.kind or "deco"] or 0
      if h.take then bonus = bonus + 6 end  -- Aufnehmbares vor Kulisse, die am selben Fleck steht
      if just_in and h.kind == "exit" then bonus = bonus - 60 end
      local v = 100 - 0.75 * d + 24 * look + bonus
      if self.target == h then v = v + 20 end  -- Hysterese
      if v > bv then best, bv = h, v end
    end
  end
  return best
end

-- --- Skripte (Koroutinen) -------------------------------------------------------------------------------------------
function G:run(fn)
  if self.co then  -- Warteschlange: nach dem laufenden Skript
    self.queue = self.queue or {}
    insert(self.queue, fn)
    return
  end
  self.co = coroutine.create(fn)
  self:resume_co()
end

function G:resume_co()
  if not self.co then return end
  local ok, err = coroutine.resume(self.co)
  if not ok then dg.log("adventure: Skriptfehler: " .. tostring(err)); self.co = nil; self.say_line = nil; self.choice = nil end
  if self.co and coroutine.status(self.co) == "dead" then
    self.co = nil
    if self.queue and #self.queue > 0 then local f = remove(self.queue, 1); self:run(f) end
  end
end

function G:wait(n) for _ = 1, n or 1 do coroutine.yield() end end

function G:actor(who) return self.cast[who or self.hero] end

-- Sprechen: wartet auf A (bzw. B zeigt sofort alles)
-- kind: "say" (Standard), "think" (Wolke) oder "shout" (Zacken); ohne Angabe aus dem Text: "(…)" denken, "!…" schreien
function G:say(who, key, vars, kind)
  local a = self.cast[who]
  local s = txt(self, key, vars)
  if s == "" then return end
  local k2, s2 = BU.kind_of(s)
  if k2 ~= "say" then s = s2 end
  kind = kind or k2
  local line = { who = who, text = s, t = 0, n = utf8.len(s) or #s, kind = kind, bubble = {} }
  self:end_bark()
  self.say_line = line
  -- Mund bewegt sich nur, solange der Text erscheint (1 Zeichen je Tick + kurzer Nachlauf), nicht beim Warten auf A
  while true do
    a = self.cast[who]
    if a then a.talk = (line.t < line.n + 6) and 1 or 0 end
    coroutine.yield()
    line.t = line.t + 1
    if line.done then break end
  end
  a = self.cast[who]
  if a then a.talk = 0 end
  self.say_line = nil
end

function G:narrate(key, vars) self:say(nil, key, vars) end
function G:think(who, key, vars) self:say(who, key, vars, "think") end

-- Bemerkung ohne Warten: Blase bleibt eine Lesezeit lang stehen, man kann weiterlaufen (Zeiger läuft mit); B blendet aus
function G:bark(who, key, vars, kind)
  local s = txt(self, key, vars)
  if s == "" then return end
  local k2, s2 = BU.kind_of(s)
  if k2 ~= "say" then s = s2 end
  local n = utf8.len(s) or #s
  self:end_bark()
  self.bark_line = { who = who, text = s, t = 0, n = n, kind = kind or k2, bubble = {}, life = n + math.max(110, n * 3) }
end

function G:end_bark()
  local b = self.bark_line
  if not b then return end
  local a = self.cast[b.who]
  if a then a.talk = 0 end
  self.bark_line = nil
end

function G:update_bark()
  local b = self.bark_line
  if not b then return end
  b.t = b.t + 1
  local a = self.cast[b.who]
  if not a or b.t > b.life or (sbtnp("b") and b.t > 8) then return self:end_bark() end
  a.talk = (b.t < b.n + 6) and 1 or 0
end
function G:shout(who, key, vars) self:say(who, key, vars, "shout") end

-- Antwortauswahl: list = { {text = key, vars}, … } -> Index
function G:choose(list)
  local c = { items = list, sel = 1, t = 0 }
  self.choice = c
  while not c.done do coroutine.yield(); c.t = c.t + 1 end
  self.choice = nil
  return c.sel
end

function G:face(who, dir)
  local a = self.cast[who]
  if not a then return end
  if type(dir) == "table" then  -- zur Figur/zum Punkt
    local dx, dy = (dir.x or dir[1]) - a.x, (dir.y or dir[2]) - a.y
    if abs(dx) >= abs(dy) * 0.8 then dir = dx < 0 and "left" or "right" else dir = dy < 0 and "up" or "down" end
  end
  a.face = dir
end

-- play(who, name[, wait, on_grip]): einmalige Animation; on_grip läuft im Greif-Frame (an.grip, sonst ~55 %)
function G:play(who, name, wait, on_grip)
  local a = self.cast[who]
  if not a then if on_grip then on_grip() end return end
  a.once, a.t = name, 0
  local an = self:anim_of(a)
  if not an or (an ~= self.anims[a.id .. "_" .. name .. "_side"] and an ~= self.anims[a.id .. "_" .. name .. "_front"]
                and an ~= self.anims[a.id .. "_" .. name]) then
    a.once = nil
    if on_grip then on_grip() end
    return false
  end
  if wait ~= false then
    local fps = an.fps or 12
    local n = floor(#an.frames * 60 / fps)
    local gt = floor(((an.grip or floor(#an.frames * 0.55)) * 60) / fps)
    for i = 1, n do
      if i == gt and on_grip then on_grip(); on_grip = nil end
      coroutine.yield()
    end
    if on_grip then on_grip() end
    a.once = nil
  end
  return true
end

-- Aufnehmen: Höhe des Gegenstands zur Fußlinie -> take_floor / take_table / take_high (Rückfall: take)
function G:take_height(h)
  if h.take_at then return h.take_at end
  local hero = self.hero_actor
  local s = self:depth_scale(hero.y)
  local dy = (hero.y - (h.y or hero.y)) / math.max(0.3, s)
  return dy < 45 and "floor" or (dy < 125 and "table" or "high")
end

-- Weg für die Schrittkopplung: Tiefe (y) läuft perspektivisch 0,75× so schnell, zählt also als 1/0,75 Bodenweg
local function advance(a, dx, dy)
  a.dist = (a.dist or 0) + sqrt(dx * dx + (dy / 0.75) ^ 2)
  a.x, a.y = a.x + dx, a.y + dy
  return true
end

-- Blickrichtung beim Laufen mit Hysterese: Seite <-> vorne/hinten wechselt erst bei klar anderer Richtung. Sonst springt
-- die Animation bei schrägem Weg oder zitterndem Stick jedes Bild zwischen walk_side und walk_front/back (Ruckeln).
local function walk_face(a, vx, vy)
  local ax, ay = abs(vx), abs(vy)
  local side = a.face == "left" or a.face == "right"
  if ax > 0 and ax > ay * (side and 1.05 or 1.35) then a.face = vx < 0 and "left" or "right"  -- Schwelle 1,2 ± Band
  elseif ay > 0 then a.face = vy < 0 and "up" or "down" end
end

-- Laufen zu (x, y): gerade mit Gleiten; gibt false zurück, wenn es nicht weitergeht
function G:step_toward(a, x, y, speed)
  local dx, dy = x - a.x, y - a.y
  local d = sqrt(dx * dx + dy * dy)
  if d < speed then
    if self:walkable(x, y, a) then advance(a, x - a.x, y - a.y) end
    return true, true
  end
  local k = 1 / sqrt((dx / d) ^ 2 + (dy / d / 0.75) ^ 2)  -- gleiche Bodengeschwindigkeit in jede Richtung
  local vx, vy = dx / d * speed * k, dy / d * speed * k
  local moved = self:try_move(a, vx, vy)
  walk_face(a, vx, vy)
  return moved, false
end

function G:try_move(a, vx, vy)
  local nx, ny = a.x + vx, a.y + vy
  if self:walkable(nx, ny, a) then return advance(a, vx, vy) end
  if vx ~= 0 and self:walkable(a.x + vx, a.y, a) then return advance(a, vx, 0) end
  if vy ~= 0 and self:walkable(a.x, a.y + vy, a) then return advance(a, 0, vy) end
  -- an schrägen Kanten entlanggleiten
  for _, k in ipairs({ 0.7, -0.7 }) do
    local sx, sy = vx - vy * k, vy + vx * k
    if self:walkable(a.x + sx * 0.7, a.y + sy * 0.7, a) then return advance(a, sx * 0.7, sy * 0.7) end
  end
  return false
end

function G:speed_at(a) return (self.speed or 3.0) * self:depth_scale(a.y) end

-- Wegfindung: gerade Strecke, sonst Sichtgraph über die (leicht nach innen versetzten) Ecken der Laufflächen.
function G:clear_line(x0, y0, x1, y1, who)
  local dx, dy = x1 - x0, y1 - y0
  local n = floor(sqrt(dx * dx + dy * dy) / 5) + 1
  for i = 1, n do
    local t = i / n
    if not self:walkable(x0 + dx * t, y0 + dy * t, who) then return false end
  end
  return true
end

function G:nearest_walkable(x, y, who)
  if self:walkable(x, y, who) then return x, y end
  for r = 4, 120, 4 do
    for k = 0, 15 do
      local ang = k * 0.3927
      local px, py = x + math.cos(ang) * r, y + math.sin(ang) * r * 0.7
      if self:walkable(px, py, who) then return px, py end
    end
  end
  return x, y
end

function G:nav_nodes(who)
  local nodes = {}
  local function add_poly(p)
    for i = 1, #p - 1, 2 do
      for _, o in ipairs({ { 8, 8 }, { -8, 8 }, { 8, -8 }, { -8, -8 }, { 0, 10 }, { 0, -10 }, { 10, 0 }, { -10, 0 } }) do
        local x, y = p[i] + o[1], p[i + 1] + o[2]
        if self:walkable(x, y, who) then nodes[#nodes + 1] = { x, y } break end
      end
    end
  end
  for _, p in ipairs(self.room.walk or {}) do add_poly(p) end
  for _, p in ipairs(self.room.block or {}) do add_poly(p) end
  return nodes
end

function G:find_path(a, x1, y1)
  if self:clear_line(a.x, a.y, x1, y1, a) then return { { x1, y1 } } end
  local nodes = self:nav_nodes(a)
  local N = #nodes
  nodes[N + 1] = { a.x, a.y }
  nodes[N + 2] = { x1, y1 }
  local S, E = N + 1, N + 2
  local dist, prev, done = {}, {}, {}
  for i = 1, N + 2 do dist[i] = 1e9 end
  dist[S] = 0
  for _ = 1, N + 2 do
    local u, best = nil, 1e9
    for i = 1, N + 2 do if not done[i] and dist[i] < best then u, best = i, dist[i] end end
    if not u or u == E then break end
    done[u] = true
    local ux, uy = nodes[u][1], nodes[u][2]
    for v = 1, N + 2 do
      if not done[v] and v ~= u then
        local vx, vy = nodes[v][1], nodes[v][2]
        local d = sqrt((vx - ux) ^ 2 + (vy - uy) ^ 2)
        if dist[u] + d < dist[v] and self:clear_line(ux, uy, vx, vy, a) then dist[v] = dist[u] + d; prev[v] = u end
      end
    end
  end
  if dist[E] >= 1e9 then return nil end
  local path, v = {}, E
  while v and v ~= S do insert(path, 1, { nodes[v][1], nodes[v][2] }) v = prev[v] end
  return path
end

function G:walk(who, x, y)
  local a = self.cast[who]
  if not a then return false end
  x, y = self:nearest_walkable(x, y, a)
  local path = self:find_path(a, x, y) or { { x, y } }
  a.anim = "walk"
  local fast, first = 1, true  -- A beim Hinlaufen: doppelt so schnell (der Tastendruck, der den Weg startet, zählt nicht)
  for _, pt in ipairs(path) do
    local stuck = 0
    while true do
      if who == self.hero and not first and sbtnp("a") then fast = 2 end
      first = false
      local moved, arrived = self:step_toward(a, pt[1], pt[2], self:speed_at(a) * fast)
      if arrived then break end
      if not moved then stuck = stuck + 1 else stuck = 0 end
      if stuck > 12 then a.anim = "idle" return false end
      coroutine.yield()
    end
  end
  a.anim = "idle"
  return true
end

-- --- Aktionen -------------------------------------------------------------------------------------------------------
function G:fail(h, item)
  -- spezifische Fehltexte: h.fail[item] / h.fail.default / items[item].fail / allgemein
  local key
  local cnt = (self.st.seen["fail_" .. h.id .. "_" .. tostring(item)] or 0) + 1
  self.st.seen["fail_" .. h.id .. "_" .. tostring(item)] = cnt
  if h.fail then key = h.fail[item] or h.fail.default end
  if type(key) == "function" then return key(self, h, item) end
  if not key and self.fail_text then key = self.fail_text(self, h, item, cnt) end
  if type(key) == "table" then key = (cnt == 1) and key[1] or (key[2] or key[1]) end
  self:bark(self.hero, key or "fail.generic")
end

function G:interact(h)
  local hero = self.hero_actor
  local held = self.st.held
  if h.face then self:face(self.hero, h.face)
  elseif h.kind == "thing" or h.take then self:face(self.hero, ((h.x or hero.x) < hero.x) and "left" or "right")
  else self:face(self.hero, { x = (h.x or hpoint(h)), y = (h.y or select(2, hpoint(h))) }) end
  if held and h.kind ~= "exit" then
    local u = h.use and (h.use[held] or h.use.any)
    if u then
      if type(u) == "function" then u(self, h, held) end
    else
      self:fail(h, held)
    end
    return
  end
  if h.act then h.act(self, h) self.st.seen[h.id] = true return end
  if h.kind == "exit" and h.to then
    self:walk(self.hero, hpoint(h))
    self:go(h.to, h.dest[1], h.dest[2], h.dest[3])
    return
  end
  if h.take then
    if h.look_first and not self.st.seen[h.id] then
      self.st.seen[h.id] = true
      self:say(self.hero, h.look)
      return
    end
    -- seitlich zum Gegenstand schauen, Gegenstand verschwindet erst im Greif-Frame
    self:face(self.hero, ((h.x or hero.x) < hero.x) and "left" or "right")
    local function grip() self:set("took_" .. h.id); self:give(h.take) end
    local hgt = self:take_height(h)
    if not self:play(self.hero, "take_" .. hgt, true, grip) then  -- Rückfall: Boden = take, Tisch/oben = use (nach vorn)
      if not self:play(self.hero, hgt == "floor" and "take" or "use", true, grip) then grip() end
    end
    self.st.seen[h.id] = true
    if h.took then self:say(self.hero, h.took) end
    return
  end
  -- Ansehen: beim ersten Mal look, danach look2 (falls vorhanden)
  local k = (self.st.seen[h.id] and h.look2) or h.look
  self.st.seen[h.id] = true
  self:bark(self.hero, k)
end

function G:act_on(h)
  local hero = self.hero_actor
  self:run(function()
    local x, y = hpoint(h)
    local dx, dy = x - hero.x, y - hero.y
    local reach = (h.reach or (h.kind == "npc" and self.reach + 12 or self.reach))
    local exact = h.take or h.kind == "npc" or h.walk_to or (self.st.held ~= nil)  -- an den Standpunkt gehen
    if (exact and dx * dx + dy * dy > 14 * 14) or dx * dx + dy * dy > reach * reach then
      -- hinlaufen (Raum-Scan/L/R-Ziel außer Reichweite)
      local ok = self:walk(self.hero, x, y)
      dx, dy = x - hero.x, y - hero.y
      if not ok and dx * dx + dy * dy > (reach * 1.5) ^ 2 then self:bark(self.hero, "fail.cant_reach") return end
    end
    self:interact(h)
  end)
end

-- --- Tasche ---------------------------------------------------------------------------------------------------------
function G:combine(a, b)
  local f = self.combos and (self.combos[a .. "+" .. b] or self.combos[b .. "+" .. a])
  self:run(function()
    if f then f(self, a, b) else
      local k = self.combo_fail and self.combo_fail(self, a, b) or "fail.combine"
      self:bark(self.hero, k)
    end
  end)
end

-- --- Hauptschleife --------------------------------------------------------------------------------------------------
function G:init()
  gfx.screen(SW, SH)
  self.tick = 0
  self.mode = "title"
  local st = RESUME.load(self.ver)
  if dg.args and dg.args.skip == "1" then st = nil end
  if st and st.room and self.rooms[st.room] then
    self.st = st
    st.flags = st.flags or {}; st.seen = st.seen or {}; st.inv = st.inv or {}; st.hints = st.hints or {}
    self:sanitize_state(st)
    self.mode = "game"
    self:enter(st.room, st.x, st.y, st.face, true)
    self:snap_hero()
  elseif dg.args and (dg.args.skip == "1" or dg.args.room) then
    self:fresh()
    local r = dg.args.room and self.rooms[dg.args.room]
    if r then
      self.st.room = dg.args.room
      if r.start then self.st.x, self.st.y, self.st.face = r.start[1], r.start[2], r.start[3] or "right" end
    end
    self.mode = "game"
    self:enter(self.st.room, self.st.x, self.st.y, self.st.face)
  end
  if self.on_init then self.on_init(self) end
end

-- Nach dem Laden: Stand tolerant lesen (Gegenstand entfernt, Lauffläche geändert, Position gerundet)
function G:sanitize_state(st)
  local keep = {}
  for _, it in ipairs(st.inv) do if self.items[it] then keep[#keep + 1] = it end end
  st.inv = keep
  if st.held and not self.items[st.held] then st.held = nil end
  local r, s = self.rooms[st.room], self.start
  local home = (r and r.start) or { s.x, s.y, s.face }
  st.x, st.y = tonumber(st.x) or home[1], tonumber(st.y) or home[2]
end

function G:snap_hero()
  local h = self.hero_actor
  if not h or self:walkable(h.x, h.y, h) then return end
  local x, y = self:nearest_walkable(h.x, h.y, h)
  local home = self.room.start
  if not self:walkable(x, y, h) and home then x, y = home[1], home[2] end
  h.x, h.y = x, y
end

function G:new_game()
  self:fresh()
  self.mode = "game"
  self:enter(self.st.room, self.st.x, self.st.y, self.st.face, true)
  if self.intro then self:run(function() self.intro(self) end) end
end

local DIRS = { { "left", -1, 0 }, { "right", 1, 0 }, { "up", 0, -1 }, { "down", 0, 1 } }

function G:update_text()
  local l = self.say_line
  if l then
    local full = l.t >= l.n * 1.2
    if sbtnp("a") or sbtnp("b") then  -- erster Druck zeigt alles, zweiter geht weiter: nichts wird versehentlich übersprungen
      if not full then l.t = l.n * 2 else l.done = true; blip(1320, 0.02) end
    end
    -- automatisch weiter nach Lesezeit, wenn das Spiel es wünscht (aus: manuell, wie in 03 gefordert)
    return true
  end
  local c = self.choice
  if c then
    local n = #c.items
    if sbtnp("up") then c.sel = (c.sel - 2) % n + 1; blip(990) end
    if sbtnp("down") then c.sel = c.sel % n + 1; blip(990) end
    if sbtnp("a") and c.t > 6 then c.done = true; blip(1320, 0.03)
    elseif sbtnp("b") and c.t > 6 then  -- B = Tschüss-Karte (nur wenn es eine gibt, z. B. nicht im Wortgefecht)
      for i = n, 1, -1 do if c.items[i].bye then c.sel, c.done = i, true; blip(500) break end end
    end
    return true
  end
  return false
end

function G:update()
  self.tick = self.tick + 1
  if self.fade and self.fade > 0 then self.fade = self.fade - 1 end
  if self.fade_out and self.fade_out > 0 then self.fade_out = self.fade_out - 1 end
  if self.toast then self.toast.t = self.toast.t - 1 if self.toast.t <= 0 then self.toast = nil end end
  if self.mode == "title" then
    if self.title_update then self.title_update(self) end
    if self.title_st then  -- aus dem Heft hierher: A setzt fort, ein neues Spiel löscht den Stand erst nach Rückfrage
      if sbtnp("a") or sbtnp("start") then
        local st = self.title_st
        self.title_st, self.title_ask = nil, nil
        self.st, self.mode = st, "game"
        self:enter(st.room, st.x, st.y, st.face, true)
        self:snap_hero()
      elseif sbtnp("y") then
        if self.title_ask then self.title_st, self.title_ask = nil, nil; self:new_game()
        else self.title_ask = true; blip(330, 0.08) end
      elseif sbtnp("b") then self.title_ask = nil end
      return
    end
    if sbtnp("a") or sbtnp("start") then self:new_game() end
    return
  end
  if self.mode == "end" then
    if sbtnp("a") and (self.end_t or 0) > 90 then
      if self.end_continue then self.end_continue = nil; self.mode = "game"; self.fade = 24  -- Aktschluss: weiterspielen
      else RESUME.clear(); self.room = nil; self.mode = "title" end
    end
    self.end_t = (self.end_t or 0) + 1
    return
  end
  local l = self.say_line
  for id, a in pairs(self.cast) do
    a.t = a.t + 1
    local bk = self.bark_line
    if a.talk > 0 and (not l or l.who ~= id or l.t > l.n + 24) and not (bk and bk.who == id and bk.t <= bk.n + 24) then  -- darf nie hängen bleiben
      a.talk = 0
      if dg.args and (dg.args.dbg == "1" or dg.args.autoplay == "1") then dg.log("ADV talk_stuck " .. id) end
    end
  end
  self:update_bark()
  self:update_camera()
  if self.mode == "heft" then return self:update_heft() end
  if self.mode == "inv" then return self:update_inv() end
  if self.mode == "scan" then return self:update_scan() end
  if self.mode == "map" then return self:update_map() end

  if self.co then
    local text = self:update_text()
    self:resume_co()
    return
  end
  self:refresh_cast()

  -- freie Steuerung
  local hero = self.hero_actor
  local vx, vy = 0, 0
  for _, d in ipairs(DIRS) do if sbtn(d[1]) then vx, vy = vx + d[2], vy + d[3] end end
  local spk = 1
  local ax, ay = sstick(1)
  if ax ~= 0 or ay ~= 0 then   -- linker Stick: Richtung frei, Tempo nach Auslenkung
    local m = sqrt(ax * ax + ay * ay)
    vx, vy, spk = ax, ay, math.min(1, m * 1.15)
    if abs(vx) < 0.15 * m then vx = 0 end
  end
  if vx ~= 0 or vy ~= 0 then
    local sp = self:speed_at(hero) * spk
    local l = sqrt(vx * vx + vy * vy)
    local mx, my = vx / l * sp, vy / l * sp * 0.75  -- Tiefe läuft etwas langsamer (Perspektive)
    if ax ~= 0 or ay ~= 0 then walk_face(hero, vx, vy)  -- Stick: mit Hysterese
    elseif vx ~= 0 then hero.face = vx < 0 and "left" or "right" else hero.face = vy < 0 and "up" or "down" end
    if self:try_move(hero, mx, my) then hero.anim = "walk" else hero.anim = "idle" end
    self.manual = nil
    -- Ausgänge: hineinlaufen
    for _, e in ipairs(self.room.exits or {}) do
      if (not e.when or e.when(self)) and hero.x >= e.x0 and hero.x <= e.x1 and hero.y >= e.y0 and hero.y <= e.y1 then
        local dir = e.dir
        if not dir or (dir == "left" and vx < 0) or (dir == "right" and vx > 0) or (dir == "up" and vy < 0) or (dir == "down" and vy > 0) then
          self:run(function() self:go(e.to, e.at[1], e.at[2], e.at[3]) end)
          return
        end
      end
    end
  else
    hero.anim = "idle"
  end

  -- Ziel
  if self.manual and not self:visible(self.manual) then self.manual = nil end
  local t = self.manual or self:pick_target()
  if t ~= self.target and dg.args and dg.args.dbg == "1" then
    dg.log(string.format("ADV target=%s hero=%d,%d face=%s", t and t.id or "-", floor(hero.x), floor(hero.y), hero.face))
  end
  if t ~= self.target then self.target = t; self.target_t = 0 else self.target_t = (self.target_t or 0) + 1 end

  if sbtnp("a") and self.target then self:act_on(self.target) return end
  if sbtnp("b") and self.st.held then self.st.held = nil; blip(440) end
  if sbtnp("y") then self:open_inv() return end
  if sbtnp("x") or sbtnp("r3") then self:open_scan() return end   -- R3: Stick drücken = Scan
  if sbtnp("start") then self.mode = "heft"; self.heft_sel = 1; blip(700) return end
  if self.map and (sbtnp("l2") or sbtnp("r2")) then self:open_map() return end  -- Karte jederzeit
  local flick = rstick_flick()
  if sbtnp("l") or sbtnp("r") or flick ~= 0 then
    local list = self:near_list()
    if #list > 0 then
      local i = 1
      for k, h in ipairs(list) do if h == self.target then i = k end end
      i = (sbtnp("r") or flick > 0) and (i % #list + 1) or ((i - 2) % #list + 1)
      self.manual = list[i]; self.target = list[i]; blip(990)
    end
  end
end

function G:near_list()
  local hero = self.hero_actor
  local list = {}
  for _, h in ipairs(self:hotspots()) do
    local x, y = hpoint(h)
    local dx, dy = x - hero.x, y - hero.y
    if dx * dx + dy * dy < (self.reach * 2.2) ^ 2 then list[#list + 1] = h end
  end
  sort(list, function(a, b) return (a.x or 0) < (b.x or 0) end)
  return list
end

-- Tasche
function G:open_inv()
  if #self.st.inv == 0 then self:run(function() self:say(self.hero, "fail.empty_bag") end) return end
  self.mode = "inv"
  self.inv_sel = 1
  if self.st.held then for i, v in ipairs(self.st.inv) do if v == self.st.held then self.inv_sel = i end end end
  if self.st.held and self.inv_tried then  -- nach einem Fehlversuch steht die Auswahl auf dem probierten Ding
    for i, v in ipairs(self.st.inv) do if v == self.inv_tried and v ~= self.st.held then self.inv_sel = i end end
  end
  self.inv_t = 0
  blip(800)
end

function G:update_inv()
  local n = #self.st.inv
  self.inv_t = self.inv_t + 1
  if n == 0 then self.mode = "game" return end
  self.inv_sel = clamp(self.inv_sel or 1, 1, n)
  if sbtnp("left") then self.inv_sel = (self.inv_sel - 2) % n + 1; blip(990) end
  if sbtnp("right") then self.inv_sel = self.inv_sel % n + 1; blip(990) end
  if sbtnp("b") or sbtnp("y") then self.mode = "game"; blip(500) return end
  if sbtnp("a") then
    local it = self.st.inv[self.inv_sel]
    local held = self.st.held
    self.mode = "game"
    if held and held ~= it then
      local recipe = self.combos and (self.combos[held .. "+" .. it] or self.combos[it .. "+" .. held])
      if recipe or self.inv_tried ~= it then  -- erstes A: Kombinationsversuch
        self.inv_tried = it
        self:combine(held, it)
      else  -- zweites A auf dasselbe Ding: in die Pfote wechseln (03 §4)
        self.st.held, self.inv_tried = it, nil
        blip(1100)
      end
    else
      self.st.held = it
      blip(1100)
    end
  end
end

-- Raum-Scan
function G:open_scan()
  local list = self:hotspots()
  if #list == 0 then return end
  self.scan = { list = list, sel = 1 }
  for i, h in ipairs(list) do if h == self.target then self.scan.sel = i end end
  self.mode = "scan"
  blip(800)
end

function G:update_scan()
  local s = self.scan
  local n = #s.list
  if sbtnp("up") then s.sel = (s.sel - 2) % n + 1; blip(990) end
  if sbtnp("down") then s.sel = s.sel % n + 1; blip(990) end
  if sbtnp("b") or sbtnp("x") then self.mode = "game" return end
  if sbtnp("a") then
    local h = s.list[s.sel]
    self.mode = "game"
    self.manual, self.target = h, h
    self:act_on(h)
  end
end

-- Heft: alle Ziele (offene zuerst), je Ziel drei freiwillige Hinweisstufen. cfg.goals(g) -> { {key, hints = {…}, done}, … }
-- (Rückfall: cfg.goal(g) -> key, hints). Hinweisstufe je Ziel in st.hints[key].
function G:goal_list()
  local list = {}
  if self.goals then list = self.goals(self) or {}
  elseif self.goal then
    local k, h = self.goal(self)
    if k then list = { { key = k, hints = h or {} } } end
  end
  local open, done = {}, {}
  for _, gl in ipairs(list) do insert(gl.done and done or open, gl) end
  for _, gl in ipairs(done) do open[#open + 1] = gl end
  return open
end

function G:update_heft()
  local goals = self:goal_list()
  local items = {}
  for i, gl in ipairs(goals) do  -- höchstens 6 Zeilen: offene zuerst, erledigte nur, solange Platz ist
    if i <= 6 or not gl.done then items[#items + 1] = { goal = gl } end
  end
  if self.map then items[#items + 1] = { key = "heft.map" } end
  items[#items + 1] = { key = "heft.back" }
  items[#items + 1] = { key = "heft.title" }
  self.heft_items = items
  self.heft_sel = clamp(self.heft_sel or 1, 1, #items)
  if sbtnp("up") then self.heft_sel = (self.heft_sel - 2) % #items + 1; blip(990) end
  if sbtnp("down") then self.heft_sel = self.heft_sel % #items + 1; blip(990) end
  if items[self.heft_sel].key then  -- Menüzeile unten liegt waagrecht: auch links/rechts
    if sbtnp("left") then self.heft_sel = (self.heft_sel - 2) % #items + 1; blip(990) end
    if sbtnp("right") then self.heft_sel = self.heft_sel % #items + 1; blip(990) end
  end
  if sbtnp("b") or sbtnp("start") then self.mode = "game" return end
  if sbtnp("a") then
    local it = items[self.heft_sel]
    if it.goal then
      local gl = it.goal
      local lvl = self.st.hints[gl.key] or 0
      if not gl.done and lvl < #(gl.hints or {}) then self.st.hints[gl.key] = lvl + 1; blip(1200, 0.06) end
    elseif it.key == "heft.back" then self.mode = "game"
    elseif it.key == "heft.map" then self.mode = "game"; self:open_map()
    elseif it.key == "heft.title" then
      self.title_st, self.title_ask = self:save_state(), nil
      RESUME.save(self.ver, self.title_st)
      self.room = nil; self.mode = "title"
    end
  end
end

-- --- Zeichnen -------------------------------------------------------------------------------------------------------
local OUT = 0x1a1020

local function textbox(s, x, y, w, h, color, opts)
  local o = { scale = opts and opts.scale or 2, color = color or 0xffffff, shadow = opts and opts.shadow,
              outline = OUT,
              align = opts and opts.align or "center", valign = opts and opts.valign or "top", min = 1 }
  if opts and opts.outline ~= nil then o.outline = opts.outline end
  o.line_gap = (opts and opts.line_gap) or 3  -- false = ohne Umriss (nicht per and/or: false!)
  return ui.text(s, floor(x), floor(y), floor(w), floor(h), o)
end

-- --- Kamera: übergroße Räume ---------------------------------------------------------------------------------------
-- room.bg darf größer als 640×480 sein; room.bg_ext = { {img, x, y}, … } setzt weitere Bildteile an (auch negativ, z. B.
-- y = -240 über dem Original: alle bisherigen Koordinaten bleiben gültig). Die Kamera folgt dem Helden weich.
function G:room_bounds()
  local r = self.room
  if r._bounds then return r._bounds end
  local function size(img)
    local ok, w, h = pcall(gfx.size, img)
    if ok and w and w > 0 then return w, h end
  end
  local bw, bh = size(r.bg)
  if not bw then return { 0, 0, SW, SH } end  -- Bild noch nicht bereit: nächstes Mal
  local b = { 0, 0, max(SW, bw), max(SH, bh) }
  for _, e in ipairs(r.bg_ext or {}) do
    local w, h = size(e.img or e[1])
    if not w then return { 0, 0, SW, SH } end
    local x, y = e.x or e[2] or 0, e.y or e[3] or 0
    b[1], b[2], b[3], b[4] = min(b[1], x), min(b[2], y), max(b[3], x + w), max(b[4], y + h)
  end
  -- Laufbereich: die Kamera bildet ihn auf den ganzen Bildbereich ab (oben am Weg = oberer Bildrand sichtbar)
  local wx0, wy0, wx1, wy1 = 1e9, 1e9, -1e9, -1e9
  for _, p in ipairs(r.walk or {}) do
    for i = 1, #p - 1, 2 do
      wx0, wx1 = min(wx0, p[i]), max(wx1, p[i]); wy0, wy1 = min(wy0, p[i + 1]), max(wy1, p[i + 1])
    end
  end
  if wx1 > wx0 then b.walk = { wx0, wy0, wx1, wy1 } end
  r._bounds = b
  return b
end

function G:update_camera(snap)
  local hero = self.hero_actor
  if not hero or not self.room then return end
  local fresh = not self.room._bounds
  local b = self:room_bounds()
  if fresh and self.room._bounds then snap = true end  -- Bildgröße eben erst bekannt: einrasten statt schwenken
  if b[1] == 0 and b[2] == 0 and b[3] <= SW and b[4] <= SH then self.cam_x, self.cam_y = 0, 0 return end
  local function axis(v, lo, hi, w0, w1, view, fallback)
    if hi - lo <= view then return lo end
    if w1 and w1 - w0 > 8 then  -- proportional zum Laufbereich: an dessen Rand ist der Bildrand ganz zu sehen
      return lo + (hi - view - lo) * clamp((v - w0) / (w1 - w0), 0, 1)
    end
    return clamp(fallback, lo, hi - view)
  end
  local w = b.walk or {}
  local s = self:depth_scale(hero.y)
  local tx = axis(hero.x, b[1], b[3], w[1], w[3], SW, hero.x - SW / 2)
  local ty = axis(hero.y, b[2], b[4], w[2], w[4], SH, hero.y - 80 * s - SH * 0.5)
  if snap or not self.cam_x then self.cam_x, self.cam_y = tx, ty return end
  self.cam_x = self.cam_x + (tx - self.cam_x) * 0.10
  self.cam_y = self.cam_y + (ty - self.cam_y) * 0.10
  if abs(tx - self.cam_x) < 0.3 then self.cam_x = tx end
  if abs(ty - self.cam_y) < 0.3 then self.cam_y = ty end
end

function G:cam() return floor((self.cam_x or 0) + 0.5), floor((self.cam_y or 0) + 0.5) end

-- fn zeichnet in Raumkoordinaten; die gfx-Grundformen werden dafür um die Kamera verschoben
local CAM_XY = { "spr", "rect", "circ", "circfill", "pset", "glow", "orb" }
local CAM_SXY = { "text", "otext", "ttext" }
function G:with_cam(fn)
  local cx, cy = self:cam()
  if cx == 0 and cy == 0 then return fn() end
  local o = {}
  for _, n in ipairs(CAM_XY) do
    local f = gfx[n]; o[n] = f
    if f then gfx[n] = function(a, x, y, ...) if n == "spr" then return f(a, x - cx, y - cy, ...) end return f(a - cx, x - cy, y, ...) end end
  end
  for _, n in ipairs(CAM_SXY) do
    local f = gfx[n]; o[n] = f
    if f then gfx[n] = function(t, x, y, ...) return f(t, x - cx, y - cy, ...) end end
  end
  o.line = gfx.line
  gfx.line = function(x0, y0, x1, y1, ...) return o.line(x0 - cx, y0 - cy, x1 - cx, y1 - cy, ...) end
  o.poly = gfx.poly
  gfx.poly = function(p, ...)
    local q = {}
    for i = 1, #p, 2 do q[i] = p[i] - cx; q[i + 1] = p[i + 1] - cy end
    return o.poly(q, ...)
  end
  local ok, err = pcall(fn)
  for n, f in pairs(o) do gfx[n] = f end
  if not ok then error(err, 0) end
end

function G:draw_room()
  self:with_cam(function() self:draw_room_world() end)
end

function G:draw_room_world()
  local r = self.room
  for _, e in ipairs(r.bg_ext or {}) do gfx.spr(e.img or e[1], e.x or e[2] or 0, e.y or e[3] or 0) end
  gfx.spr(r.bg, 0, 0)
  if r.ambient then r.ambient(self, self.tick) end
  -- Requisiten + Figuren nach Fußlinie sortiert, Vordergrund danach
  local list = {}
  for _, p in ipairs(r.props or {}) do
    if not p.when or p.when(self) then list[#list + 1] = { z = p.z or p.y, prop = p } end
  end
  for _, a in pairs(self.cast) do list[#list + 1] = { z = a.y, actor = a } end
  for _, f in ipairs(r.fg or {}) do list[#list + 1] = { z = f.z or 9999, prop = f } end
  sort(list, function(a, b) return a.z < b.z end)
  for _, e in ipairs(list) do
    if e.actor then self:draw_actor(e.actor)
    else
      local p = e.prop
      if p.draw then p.draw(self, p, self.tick) else gfx.spr(p.img, p.x, p.y, p.opts) end
    end
  end
end

function G:draw_target()
  local h = self.target
  if not h or self.co or self.mode ~= "game" then return end
  local cx, cy = self:cam()
  local x, y = (h.x or hpoint(h)) - cx, (h.y or select(2, hpoint(h))) - cy
  -- ruhiger Glanzpunkt (Form + Kontur, nicht nur Farbe)
  local p = (self.tick % 90) / 90
  local r = 7 + floor(2 * math.sin(p * 6.283))
  gfx.glow(x, y, 22, 0xffe7a0, 90)
  gfx.line(x - r, y, x + r, y, 0xffffff); gfx.line(x, y - r, x, y + r, 0xffffff)
  gfx.line(x - 3, y - 3, x + 3, y + 3, 0xfff2c0); gfx.line(x - 3, y + 3, x + 3, y - 3, 0xfff2c0)
  -- Name + Aktion unten mittig
  local verb = self:verb(h)
  local name = txt(self, h.name)
  local s
  if self.st.held and (verb == "use" or verb == "show") then
    s = txt(self, "verb." .. verb .. "_item", { item = txt(self, self.items[self.st.held].name), target = name })
  else
    s = txt(self, "verb." .. verb, { target = name })
  end
  local w = 600
  gfx.rect(20, SH - 44, SW - 40, 34, 0x140c1c, 150)
  textbox("[A] " .. s, 20, SH - 38, w, 26, 0xfff4d0)
end

-- Was in der Pfote ist und wie es wieder weg kommt (ohne das spricht man sonst nur noch mit dem Gegenstand)
function G:draw_held()
  local it = self.st.held and self.items[self.st.held]
  if not it or self.co or self.mode ~= "game" then return end
  textbox(txt(self, "inv.held", { item = txt(self, it.name) }), 20, SH - 60, SW - 40, 14, 0xfff4d0, { scale = 1 })
end

function G:draw_speech()
  local l = self.say_line or self.bark_line
  if not l then return end
  local a = l.who and self.cast[l.who]
  local col = (a and a.def.color) or (l.who and self.colors[l.who]) or 0xffffff
  local show = l.text
  local n = floor(l.t * 1.0)  -- Schreibmaschine: 1 Zeichen je Tick
  local opts = { scale = self.text_scale, color = col, outline = OUT, align = "center", valign = "bottom", line_gap = 3 }
  local w = 440
  local x, y
  local carry = l.who and self.carried and self.carried[l.who]
  local c = carry and self.cast[carry.on]
  local cx, cy = self:cam()
  if not a and c then  -- Stimme aus der Tasche (Faltkarte): Blase neben der Figur, Zeiger auf die Tasche
    local top = (c.top or (c.y - 150)) - cy
    local sx, sy = c.x - cx, c.y - cy
    local side = (sx < SW / 2) and 1 or -1  -- auf die Seite mit mehr Platz
    local room = (side > 0 and SW - sx or sx) - 60 - 12 - 40 - (l.kind == "shout" and 90 or 0)
    BU.draw(l.bubble, { text = show, kind = l.kind, t = l.t, x = sx + (carry.dx or 0) * (c.scale_now or 1),
                        y = sy - (sy - top) * (carry.at or 0.45), side = side, at_y = top + 20,
                        max_w = clamp(room, 150, 380), scale = self.text_scale, waiting = not l.life and l.t >= l.n * 1.2 })
  elseif a then  -- Comic-Blase über der Figur, Zeiger folgt ihr (auch beim Laufen)
    local top = math.min(a.top or (a.y - 150), a.y - 40) - cy
    local hx = a.x - cx + ((a.face == "left") and -6 or (a.face == "right") and 6 or 0) * (a.scale_now or 1)
    BU.draw(l.bubble, { text = show, kind = l.kind, t = l.t, x = hx, y = top + 4, scale = self.text_scale,
                        waiting = not l.life and l.t >= l.n * 1.2 })
  else  -- Erzähler oder Stimme ohne Figur im Raum (z. B. die Faltkarte in der Tasche)
    gfx.rect(30, 20, SW - 60, 96, 0x140c1c, 190)
    opts.valign = "middle"
    if l.who then
      textbox(txt(self, "name." .. l.who), 40, 24, SW - 80, 18, col, { scale = 1, align = "left" })
      opts.t, opts.anim, opts.speed = l.t, "reveal", 1
    end
    ui.text(show, 40, 34, SW - 80, 78, opts)
  end
end

function G:draw_choice()
  local c = self.choice
  if not c then return end
  -- Antwortkarten: eine Zeile in Stufe 2; zu lange Karten brechen auf zwei Zeilen um (nie winzig verkleinert)
  local tw = SW - 56
  local rows, total = {}, 16
  for i, it in ipairs(c.items) do
    local s = txt(self, it.text or it[1], it.vars)
    local two = ui.measure(s, 2).ink_w > tw
    rows[i] = { s = s, h = two and 50 or 30 }
    total = total + rows[i].h
  end
  -- Figuren sichtbar halten: verdeckt die Leiste unten eine Figur im Raum zu mehr als 15 %, kommt sie nach oben
  local y0 = SH - total
  local _, cy = self:cam()
  for _, a in pairs(self.cast) do
    local ay = a.y - cy
    local top = (a.top or (a.y - 100)) - cy
    local hgt = math.max(1, ay - top)
    if ay > y0 and (ay - math.max(y0, top)) / hgt > 0.15 then y0 = 0 break end
  end
  self.choice_box = { y = y0, h = total }  -- für Spiel-Overlays (z. B. eine Karte über den Antworten ausweichen lassen)
  gfx.rect(0, y0, SW, total, 0x140c1c, 215)
  gfx.rect(0, y0 == 0 and total - 2 or y0, SW, 2, 0xff7ad9)
  local y = y0 + 8
  for i, r in ipairs(rows) do
    local sel = i == c.sel
    if sel then gfx.rect(8, y - 2, SW - 16, r.h - 2, 0xff7ad9, 60) end
    local col = sel and 0xffe7a0 or (c.items[i].asked and 0x9c90ac or 0xd8d0e8)  -- schon gefragt: gedämpft
    textbox(sel and ">" or " ", 14, y + 2, 16, 24, col, { align = "left" })
    textbox(r.s, 34, y + 2, tw, r.h - 4, col, { align = "left", line_gap = 2 })
    y = y + r.h
  end
end

function G:draw_inv()
  local inv = self.st.inv
  local n = #inv
  local slot = n > 7 and 78 or 84  -- ab 8 Dingen etwas enger, damit 8 Plätze passen
  local bh = 140
  gfx.rect(0, SH - bh, SW, bh, 0x140c1c, 225)
  gfx.rect(0, SH - bh, SW, 2, 0xff7ad9)
  local vis = min(n, 8)
  local first = clamp(self.inv_sel - 3, 1, max(1, n - vis + 1))
  local x0 = floor((SW - vis * slot) / 2)
  for k = 0, vis - 1 do
    local i = first + k
    local it = self.items[inv[i]]
    local x = x0 + k * slot
    local sel = i == self.inv_sel
    gfx.rect(x + 4, SH - bh + 44, slot - 8, slot - 8, sel and 0x5a3a70 or 0x2a1c38)
    if sel then
      gfx.rect(x + 4, SH - bh + 44, slot - 8, 2, 0xffe7a0); gfx.rect(x + 4, SH - bh + 42 + slot - 8, slot - 8, 2, 0xffe7a0)
    end
    if it then gfx.spr(it.icon, x + slot / 2, SH - bh + 44 + (slot - 8) / 2, { pivot = { 32, 32 }, sx = 1, sy = 1, smooth = true }) end
    if inv[i] == self.st.held then  -- in der Pfote: kräftiger Rahmen (Form, nicht nur Farbe)
      local fx, fy, fw = x + 4, SH - bh + 44, slot - 8
      gfx.rect(fx, fy, fw, 4, 0xff7ad9); gfx.rect(fx, fy + fw - 4, fw, 4, 0xff7ad9)
      gfx.rect(fx, fy, 4, fw, 0xff7ad9); gfx.rect(fx + fw - 4, fy, 4, fw, 0xff7ad9)
    end
  end
  if n > vis then  -- mehr Dinge als Plätze: Pfeile und Zählung
    if first > 1 then textbox("<", 2, SH - bh + 64, 14, 24, 0xffe7a0, { align = "left" }) end
    if first + vis - 1 < n then textbox(">", SW - 16, SH - bh + 64, 14, 24, 0xffe7a0, { align = "left" }) end
    textbox(self.inv_sel .. "/" .. n, SW - 80, SH - 20, 70, 16, 0xfff4d0, { scale = 1, align = "right" })
  end
  local it = self.items[inv[self.inv_sel]]
  if it then
    local held = self.st.held
    local head
    local recipe = held and self.combos and (self.combos[held .. "+" .. inv[self.inv_sel]] or self.combos[inv[self.inv_sel] .. "+" .. held])
    if held and held ~= inv[self.inv_sel] and (recipe or self.inv_tried ~= inv[self.inv_sel]) then
      head = txt(self, "inv.combine", { a = txt(self, self.items[held].name), b = txt(self, it.name) })
    else
      head = txt(self, it.name) .. ": " .. txt(self, it.look)
    end
    textbox(head, 16, SH - bh + 6, SW - 32, 36, 0xfff4d0)
  end
  textbox(txt(self, "inv.keys"), 16, SH - 18, SW - 32, 16, 0xa898c0, { scale = 1 })
end

function G:draw_scan()
  local s = self.scan
  local n = #s.list
  local lh = 30
  local h = n * lh + 56
  local y0 = floor((SH - h) / 2)
  -- Liste zur Seite schieben, wenn sie das gewählte Ziel verdecken würde
  local px = 120
  do
    local hs = s.list[s.sel]
    local cx0, cy0 = self:cam()
    local tx, ty = (hs.x or hpoint(hs)) - cx0, (hs.y or select(2, hpoint(hs))) - cy0
    if tx > 100 and tx < 540 and ty > y0 - 20 and ty < y0 + h + 20 then px = tx < 320 and 232 or 8 end
  end
  gfx.rect(px, y0, SW - 240, h, 0x140c1c, 225)
  textbox(txt(self, "scan.title"), px, y0 + 10, SW - 240, 24, 0xff7ad9)
  for i, hs in ipairs(s.list) do
    local sel = i == s.sel
    local y = y0 + 42 + (i - 1) * lh
    if sel then gfx.rect(px + 8, y - 2, SW - 256, lh - 2, 0xff7ad9, 60) end
    textbox(txt(self, hs.name), px + 16, y + 3, SW - 272, lh - 6, sel and 0xffe7a0 or 0xd8d0e8, { align = "left" })
    if sel then  -- Ziel im Bild zeigen
      local cx, cy = self:cam()
      local x, yy = (hs.x or hpoint(hs)) - cx, (hs.y or select(2, hpoint(hs))) - cy
      gfx.circ(x, yy, 18 + (self.tick // 8) % 4, 0xffe7a0)
    end
  end
end

function G:draw_heft()
  gfx.rect(0, 0, SW, SH, 0x0c0814, 170)
  local x0, y0, w, h = 24, 16, SW - 48, SH - 32
  gfx.rect(x0, y0, w, h, 0xf3e6c8)
  gfx.rect(x0, y0, w, 4, 0x8a5a3a); gfx.rect(x0, y0 + h - 4, w, 4, 0x8a5a3a)
  gfx.rect(x0 + 34, y0 + 8, 2, h - 16, 0xd88080, 120)  -- Heftrand
  local function tb(s, x, y, ww, hh, col, o)
    o = o or {}
    o.outline, o.shadow = false, false
    return textbox(s, x, y, ww, hh, col, o)
  end
  tb(txt(self, "heft.head"), x0, y0 + 10, w, 26, 0x5a2a4a, { scale = 3 })
  local items = self.heft_items or {}
  local sel = items[self.heft_sel or 1]
  local lx, lw = x0 + 46, w - 62
  local y = y0 + 44
  tb(txt(self, "heft.goal"), lx, y, lw, 18, 0x8a5a3a, { align = "left" })
  y = y + 22
  local shown
  for i, it in ipairs(items) do
    if it.goal then
      local gl = it.goal
      if i == self.heft_sel then gfx.rect(lx - 6, y - 3, lw + 8, 24, 0xff7ad9, 60); shown = gl end
      -- Kästchen (Form statt Farbe): offen = Rahmen, erledigt = Haken
      gfx.rect(lx, y + 2, 14, 14, 0x5a2a4a); gfx.rect(lx + 2, y + 4, 10, 10, 0xf3e6c8)
      if gl.done then
        gfx.line(lx + 3, y + 9, lx + 6, y + 12, 0x2a7a3a); gfx.line(lx + 6, y + 12, lx + 12, y + 4, 0x2a7a3a)
      end
      tb(txt(self, gl.key), lx + 22, y + 1, lw - 24, 20, gl.done and 0x9a8a8a or 0x2a1830, { align = "left" })
      y = y + 24
    end
  end
  shown = shown or (items[1] and items[1].goal)
  -- Hinweise des gewählten (sonst ersten) Ziels
  y = y + 6
  gfx.rect(lx, y, lw, 2, 0xc8a878)
  y = y + 10
  if shown then
    local hints = shown.hints or {}
    local lvl = min(self.st.hints[shown.key] or 0, #hints)  -- Hinweisliste kann mit dem Spielstand kürzer werden
    if shown.done then
      tb(txt(self, "heft.done"), lx, y, lw, 20, 0x2a7a3a, { align = "left" })
    else
      for i = 1, lvl do
        tb(txt(self, "heft.hintn", { n = i }) .. " " .. txt(self, hints[i]), lx, y, lw, 58, 0x3a5a8a, { align = "left" })
        y = y + 60
      end
      if sel and sel.goal == shown and lvl < #hints then
        tb("A: " .. txt(self, "heft.hint" .. (lvl + 1)), lx, y, lw, 20, 0x8a5a3a, { align = "left" })
      end
    end
  end
  -- Menü unten
  local sum, nk = 0, 0  -- Spalten nach Textbreite, damit jede Zeile in Stufe 2 bleibt, solange es passt
  for _, it in ipairs(items) do if it.key then sum = sum + ui.ink_width(txt(self, it.key), 2); nk = nk + 1 end end
  local by, cx, room = y0 + h - 36, x0 + 8, w - 16
  local pad = max(0, (room - sum) / max(1, nk))
  local k = sum + pad * nk > room and room / max(1, sum + pad * nk) or 1
  for i, it in ipairs(items) do
    if it.key then
      local s = txt(self, it.key)
      local cw = floor((ui.ink_width(s, 2) + pad) * k)
      local on = i == self.heft_sel
      if on then gfx.rect(cx + 2, by - 2, cw - 4, 26, 0xff7ad9, 70) end
      tb(s, cx + 2, by + 3, cw - 4, 22, on and 0x5a1a4a or 0x6a5a6a)
      cx = cx + cw
    end
  end
end

-- --- Seekarte (Reise zwischen Inseln) --------------------------------------------------------------------------------
-- cfg.map = { img = "bild", spots = fn(g) -> { {id, name, x, y, room, at = {x, y, face}, locked = key, here = bool,
--                                              land = "west" (gleiches Land: zu Fuß, sonst Bootsfahrt), small = bool (Ort-Pin:
--                                              Name nur, wenn gewählt), harbor = bool (hier liegt das Boot)} },
--             draw = fn(g, t, mapst) (Kurslinien u. Ä.), arrive = fn(g, spot) (Skript nach der Ankunft), boat = "bild" }
function G:open_map(from)
  local m = self.map
  if not m then return end
  local spots = m.spots(self)
  local sel = 1
  for i, sp in ipairs(spots) do if sp.here or sp.id == from then sel = i end end
  self.mapst = { spots = spots, sel = sel, here = sel, t = 0 }
  self.mode = "map"
  blip(700)
end

local function map_step(spots, cur, dx, dy)
  local c = spots[cur]
  -- Erst offene Orte in Richtung der Taste, dann gesperrte (die bleiben anwählbar), zuletzt alles in der Halbebene
  local function pick(want)
    local best, bv = nil, 1e9
    for i, sp in ipairs(spots) do
      if i ~= cur then
        local vx, vy = sp.x - c.x, sp.y - c.y
        local along = vx * dx + vy * dy
        if along > 0 and want(sp, along, sqrt(vx * vx + vy * vy)) then
          local v = along + 2.5 * abs(vx * dy - vy * dx)
          if v < bv then best, bv = i, v end
        end
      end
    end
    return best
  end
  return pick(function(sp, a, d) return not sp.locked and a >= 0.6 * d end)
      or pick(function(sp, a, d) return a >= 0.6 * d end)
      or pick(function(sp) return not sp.locked end)
      or pick(function() return true end) or cur
end

function G:update_map()
  local m = self.mapst
  m.t = m.t + 1
  if m.msg then m.msg_t = m.msg_t - 1 if m.msg_t <= 0 then m.msg = nil end end
  if m.travel then
    m.travel.t = m.travel.t + 1
    if m.travel.t >= m.travel.n then
      local sp = m.spots[m.sel]
      sp.by_walk = m.travel.walk  -- für arrive: zu Fuß angekommen (keine Hafen-Begrüßung)
      self.mode = "game"
      self.mapst = nil
      self:enter(sp.room, sp.at[1], sp.at[2], sp.at[3])
      if self.map.arrive then self:run(function() self.map.arrive(self, sp) end) end
    end
    return
  end
  local spots = m.spots
  for _, d in ipairs({ { "left", -1, 0 }, { "right", 1, 0 }, { "up", 0, -1 }, { "down", 0, 1 } }) do
    if sbtnp(d[1]) then
      local n = map_step(spots, m.sel, d[2], d[3])
      if n ~= m.sel then m.sel = n; blip(990) end
    end
  end
  if sbtnp("b") then self.mode = "game"; self.mapst = nil; blip(500) return end
  if sbtnp("a") and m.t > 6 then
    local sp = spots[m.sel]
    if sp.locked then m.msg, m.msg_t = sp.locked, 150; blip(330, 0.08)
    elseif m.sel == m.here then self.mode = "game"; self.mapst = nil
    else
      local a, b = spots[m.here], sp
      local d = sqrt((a.x - b.x) ^ 2 + (a.y - b.y) ^ 2)
      if a.land and a.land == b.land then  -- gleiches Land: kurzer Fußweg über die Karte
        m.travel = { t = 0, n = floor(18 + d / 8), walk = true }
        blip(880, 0.05)
      else
        m.travel = { t = 0, n = floor(50 + d / 3) }
        blip(660, 0.1); blip(880, 0.12)
      end
    end
  end
end

-- Für Bot/Tests: von der Karte zu einer Stelle reisen (true, wenn die Reise beginnt)
function G:travel_to(id)
  self:open_map()
  local m = self.mapst
  if not m then return false end
  for i, sp in ipairs(m.spots) do
    if sp.id == id and not sp.locked and i ~= m.here then m.sel = i; m.travel = { t = 0, n = 30 } return true end
  end
  self.mode, self.mapst = "game", nil
  return false
end

function G:draw_map()
  local m = self.mapst
  local mp = self.map
  gfx.clear(0x2a6a8a)
  if mp.img then pcall(gfx.spr, mp.img, 0, 0) end
  if mp.draw then mp.draw(self, self.tick, m) end
  local here = m.spots[m.here]
  for i, sp in ipairs(m.spots) do
    local on = i == m.sel
    local col = sp.locked and 0xb8b0c0 or 0xfff4d0
    local r = sp.small and 4 or 5
    if on then gfx.glow(sp.x, sp.y, 26, 0xffe7a0, 110) end
    if i == m.here and not here.harbor then  -- „Du bist hier“: pulsierender Ring
      gfx.circ(sp.x, sp.y, 10 + floor((self.tick // 6) % 4), 0xff7ad9)
    end
    if sp.small then gfx.circfill(sp.x, sp.y, (on and r + 5 or r + 3), 0xfff4d0) end
    gfx.circfill(sp.x, sp.y, on and r + 2 or r, sp.locked and 0x5a5060 or (sp.small and 0x2a7a6a or 0xb02a2a))
    gfx.circ(sp.x, sp.y, on and r + 6 or r + 4, 0x1a1020)
    if not sp.small then
      textbox(txt(self, sp.name), sp.x - 120, sp.y + 12, 240, 20, on and 0xffe7a0 or col, { scale = 2 })
    end
  end
  -- Namensschild des gewählten Orts über dem Pin (Inselpräfix „INSEL: “ weg, die Insel steht auf der Karte)
  local cur = m.spots[m.sel]
  if cur.small then
    local s = txt(self, cur.name):gsub("^[^:]+:%s*", "")
    local w = ui.ink_width(s, 2) + 20
    local x = clamp(cur.x - w / 2, 6, SW - 6 - w)
    gfx.rect(floor(x), cur.y - 42, floor(w), 26, 0x140c1c, 210)
    gfx.rect(floor(x), cur.y - 18, floor(w), 2, 0xff7ad9)
    textbox(s, x, cur.y - 37, w, 20, 0xffe7a0, { scale = 2 })
  end
  -- zu Fuß: Punkt wandert über die Karte
  if m.travel and m.travel.walk then
    local b = m.spots[m.sel]
    local t = m.travel.t / m.travel.n
    local e = t * t * (3 - 2 * t)
    gfx.circfill(floor(here.x + (b.x - here.x) * e), floor(here.y + (b.y - here.y) * e) - floor(math.abs(math.sin(t * 9)) * 4), 5, 0xfff4d0)
  end
  -- Boot: am Hafen bzw. unterwegs (Bogen über das Wasser)
  local a = here
  for _, sp in ipairs(m.spots) do if sp.harbor and sp.land == here.land then a = sp end end
  local bx, by = a.x, a.y
  if m.travel and not m.travel.walk then
    a = here; bx, by = a.x, a.y
    local b = m.spots[m.sel]
    local t = m.travel.t / m.travel.n
    local e = t * t * (3 - 2 * t)
    bx = a.x + (b.x - a.x) * e
    by = a.y + (b.y - a.y) * e - math.sin(t * math.pi) * 18
  end
  if mp.boat then
    local k = mp.boat_scale or 1
    gfx.spr(mp.boat, floor(bx), floor(by + 4), { pivot = true, smooth = true, sx = k, sy = k })
  else
    gfx.circfill(floor(bx), floor(by - 4), 6, 0x8a5a3a)
    gfx.line(floor(bx), floor(by - 4), floor(bx), floor(by - 22), 0x3a2a1a)
    gfx.circfill(floor(bx + 5), floor(by - 14), 6, 0xfff4d0)
  end
  gfx.rect(0, SH - 40, SW, 40, 0x140c1c, 190)
  local sp = m.spots[m.sel]
  local line
  if m.msg then line = txt(self, m.msg)
  elseif m.travel then line = txt(self, m.travel.walk and "map.going" or "map.sailing", { target = txt(self, sp.name) })
  elseif m.sel == m.here then line = txt(self, here.harbor and "map.here" or "map.you", { target = txt(self, sp.name) })
  elseif sp.locked then line = txt(self, "map.look")
  else line = txt(self, (here.land and here.land == sp.land) and "map.walk" or "map.keys", { target = txt(self, sp.name) }) end
  textbox(line, 16, SH - 32, SW - 32, 26, m.msg and 0xffc070 or 0xfff4d0)
  gfx.rect(0, 0, SW, 40, 0x140c1c, 150)
  textbox(txt(self, "map.head"), 0, 8, SW, 26, 0xfff4d0, { scale = 3 })
end

function G:draw_toast()
  local t = self.toast
  if not t or self.mode ~= "game" then return end
  local it = self.items[t.item]
  if not it then return end
  local a = min(255, t.t * 8)
  local y = 70 - max(0, 20 - (90 - t.t)) * 2
  gfx.rect(SW / 2 - 170, y - 6, 340, 76, 0x140c1c, floor(a * 0.8))
  gfx.spr(it.icon, SW / 2 - 130, y + 32, { pivot = { 32, 32 }, smooth = true })
  textbox(txt(self, "inv.new"), SW / 2 - 90, y + 6, 250, 20, 0xff7ad9, { align = "left" })
  textbox(txt(self, it.name), SW / 2 - 90, y + 32, 250, 26, 0xfff4d0, { align = "left" })
end

function G:draw()
  if self.mode == "title" or not self.room then
    if self.draw_title then self.draw_title(self, self.tick) else gfx.clear(0x101018) end
    return
  end
  if self.mode == "end" then
    if self.draw_end then self.draw_end(self, self.end_t or 0) end
    return
  end
  self:draw_room()
  self:draw_target()
  self:draw_held()
  self:draw_speech()
  self:draw_choice()
  self:draw_toast()
  if self.mode == "inv" then self:draw_inv() end
  if self.mode == "scan" then self:draw_scan() end
  if self.mode == "heft" then self:draw_heft() end
  if self.mode == "map" then self:draw_map() end
  -- Blenden
  if self.fade and self.fade > 0 then gfx.rect(0, 0, SW, SH, 0x000000, floor(self.fade * 10)) end
  if self.fade_out and self.fade_out > 0 then gfx.rect(0, 0, SW, SH, 0x000000, floor((18 - self.fade_out) * 14)) end
  if self.overlay then self.overlay(self, self.tick) end
  if dg.args and dg.args.dbg == "1" and self.room then self:draw_debug() end
end

-- Debug-Ansicht (--arg dbg=1): Laufflächen (grün), Sperrflächen (rot), Basislinien der Verdecker/Requisiten (gelb),
-- Interaktionspunkte (cyan) und Anker (weiß)
function G:draw_debug()
  self:with_cam(function() self:draw_debug_world() end)
end

function G:draw_debug_world()
  local function poly(p, c)
    for i = 1, #p - 1, 2 do
      local j = (i + 2 > #p) and 1 or i + 2
      gfx.line(floor(p[i]), floor(p[i + 1]), floor(p[j]), floor(p[j + 1]), c)
    end
  end
  for _, p in ipairs(self.room.walk or {}) do poly(p, 0x40ff60) end
  for _, p in ipairs(self.room.block or {}) do poly(p, 0xff4040) end
  for _, p in ipairs(self.room.props or {}) do
    if p.z and p.z < 900 then
      local x0, x1 = p.x or 0, (p.x or 0) + (p.w or 60)
      gfx.line(floor(x0), floor(p.z), floor(x1), floor(p.z), 0xffe040)
    end
  end
  for _, h in ipairs(self:hotspots()) do
    local x, y = hpoint(h)
    gfx.circ(floor(x), floor(y), 4, 0x40e0ff)
    if h.x then gfx.pset(floor(h.x), floor(h.y), 0xffffff) end
  end
  local hero = self.hero_actor
  if hero then gfx.line(floor(hero.x) - 6, floor(hero.y), floor(hero.x) + 6, floor(hero.y), 0xff40ff) end
end

return A
