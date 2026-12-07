-- dg.lib("topdown") – Kachelwelt von oben (Zelda/Pokémon): Ebenen, Autotiles, Kollision, Kamera, Warps, Y-Sortierung.
-- @version 1
--
-- Baut auf dem C-Renderer tmap.* auf (engine/src/dg_tmap.c: ein Kachelatlas, bis 8 Ebenen, Gier 0 = pixelgenau) –
-- kein eigener Rasterer, keine Einzelbilder je Kachel (gfx.tilemap bräuchte ein Bild pro Kachel, max. 256 Bilder).
-- Daten kommen aus einem Level der Spielart "topdown" (docs/editor/LEVELS-AND-THEMES.md §13): Rasterebenen
-- ground / objects / overhead (logische Kachelwerte aus game.json tile_values), Entities, Regionen.
--
--   local TD = dg.lib("topdown", 1)
--   local ts = TD.tileset(TILESET, TILE_VALUES)          -- Atlas-Namen (data/tileset.json) + Kachelwerte (game.json)
--   local m  = TD.load(level.load("dorf"), ts)            -- tmap aufbauen, Autotiles, Kollisionsraster
--   local cam = TD.camera(m, { mode = "rooms" })           -- "scroll" (Pokémon) | "rooms" (Zelda, Bildschirm-Umblättern)
--   TD.move(m, hero, dx, dy)                               -- Körper {x, y (Fußpunkt), hw, hh} gegen die Karte
--   cam:follow(hero.x, hero.y); m:update(dg.tick)
--   TD.render(m, cam) … Figuren y-sortiert zeichnen (TD.ysort) … TD.render_over(m, cam)
--
-- Kachelwert-Regeln (tile_values[wert]): { name, collision = none|solid|water|grass|ledge_s|ledge_n|ledge_e|ledge_w|hole,
--   layer = ground|objects|overhead, render = { mode = single|variants|dual|quad|a4|ledge, tiles = "<name|präfix>" | {…},
--   under = <wert>, alt = "<name>" (zweites Bild, Map:rustle), frames = 2 (animiertes Dual-Set), z = Reihenfolge } }. Atlas-Namen: dual "<set>_dg_<1..15>" (Ecken TL 1, TR 2, BL 4, BR 8; 15 mit Varianten
--   "_v1", "_v2"; animiert "_f0"/"_f1"), quad "<set>_q_<0..3>" (2×2-Motiv nach Zellparität), a4 "<set>_a4_<0..15>"
--   (Nachbarn N 1, O 2, S 4, W 8), ledge "<set>_l|_m|_r", Stempel "<name>_<x>_<y>".
-- Vertrag: Versionen nur additiv (neue Funktionen); Verhalten bestehender Funktionen bleibt (Replays, Golden Frames).

local TD = { version = 1, CELL = 16 }
local floor, max, min, abs = math.floor, math.max, math.min, math.abs
local CELL = 16

-- Kollisionsklassen -> Bits
local F = { SOLID = 1, WATER = 2, GRASS = 4, LEDGE_S = 8, LEDGE_N = 16, LEDGE_E = 32, LEDGE_W = 64, HOLE = 128, DYN = 256 }
TD.F = F
TD.COLLISION = { none = 0, solid = F.SOLID, water = F.WATER, grass = F.GRASS, ledge_s = F.LEDGE_S, ledge_n = F.LEDGE_N,
                 ledge_e = F.LEDGE_E, ledge_w = F.LEDGE_W, hole = F.HOLE, door = F.SOLID }
local LEDGES = F.LEDGE_S | F.LEDGE_N | F.LEDGE_E | F.LEDGE_W
local BLOCK = F.SOLID | F.WATER | F.HOLE | F.DYN
TD.DIRS = { down = { 0, 1 }, up = { 0, -1 }, left = { -1, 0 }, right = { 1, 0 } }
TD.DIR_OF_LEDGE = { [F.LEDGE_S] = "down", [F.LEDGE_N] = "up", [F.LEDGE_E] = "right", [F.LEDGE_W] = "left" }

-- tmap-Ebenen (1-basiert): Boden, vier Dual-Grid-Ebenen, Objekte, Überkopf
local L_BASE, L_DUAL0, N_DUAL, L_OBJ, L_OVER = 1, 2, 4, 6, 7

-- deterministischer Zellen-Hash (Varianten), gleich auf allen Plattformen
local function hash(x, y)
  local h = (x * 374761393 + y * 668265263) & 0xffffffff
  h = ((h ~ (h >> 13)) * 1274126177) & 0xffffffff
  return h ~ (h >> 16)
end
TD.hash = hash

-- --- Tileset -----------------------------------------------------------------------------------------------------
-- TD.tileset(names, values) -> ts. names = {atlas = "bild", tiles = {name = id}}; values = {[wert] = regel} (Schlüssel
-- dürfen Strings sein, wie in JSON). Fehlende Atlas-Namen sind kein Fehler (Kachel bleibt leer), sie stehen in ts.missing.
function TD.tileset(names, values)
  local ts = { atlas = names.atlas, ids = names.tiles or {}, rules = {}, missing = {}, dual_sets = {}, dual_order = {} }
  local function id(n)
    if not n then return 0 end
    local v = ts.ids[n]
    if not v then ts.missing[n] = true end
    return v or 0
  end
  ts.id = id
  for k, r in pairs(values or {}) do
    local v = math.tointeger(tonumber(k))
    if v then
      local rr = { name = r.name, layer = r.layer or "ground", flags = TD.COLLISION[r.collision or "none"] or F.SOLID,
                   mode = "single", ids = {}, under = r.render and math.tointeger(tonumber(r.render.under or "")) }
      local rd = r.render or {}
      local mode, t = rd.mode or "single", rd.tiles or r.name
      rr.mode = mode
      if mode == "single" then rr.ids[1] = id(t)
      elseif mode == "variants" then for i, n in ipairs(type(t) == "table" and t or { t }) do rr.ids[i] = id(n) end
      elseif mode == "quad" then for i = 0, 3 do rr.ids[i] = id(t .. "_q_" .. i) end
      elseif mode == "a4" then for i = 0, 15 do rr.ids[i] = id(t .. "_a4_" .. i) end
      elseif mode == "ledge" then rr.ids.l, rr.ids.m, rr.ids.r = id(t .. "_l"), id(t .. "_m"), id(t .. "_r")
      elseif mode == "dual" then
        rr.set = t
        if not ts.dual_sets[t] then
          local d = { name = t, z = rd.z or 0, ids = {}, full = {}, anim = rd.frames and rd.frames > 1 and rd.frames or nil }
          for m = 1, 15 do
            if d.anim then
              d.ids[m] = {}
              for f = 0, d.anim - 1 do d.ids[m][f] = id(t .. "_dg_" .. m .. "_f" .. f) end
            else
              d.ids[m] = id(t .. "_dg_" .. m)
            end
          end
          if not d.anim then
            d.full = { d.ids[15] }
            for k2 = 1, 3 do local x = ts.ids[t .. "_dg_15_v" .. k2]; if x then d.full[#d.full + 1] = x end end
          end
          ts.dual_sets[t] = d
          ts.dual_order[#ts.dual_order + 1] = d
        end
      end
      if rd.alt then rr.alt = id(rd.alt) end   -- zweites Bild (Gras rascheln: Map:rustle)
      ts.rules[v] = rr
    end
  end
  table.sort(ts.dual_order, function(a, b) if a.z ~= b.z then return a.z < b.z end return a.name < b.name end)
  return ts
end

-- --- Karte -------------------------------------------------------------------------------------------------------
local Map = {}
Map.__index = Map

local function grid(lv, name, n)
  for _, ly in ipairs(lv.layers or {}) do
    if ly.name == name and ly.data then
      local t = level.tiles(lv, name)
      return t
    end
  end
  local t = {}
  for i = 1, n do t[i] = 0 end
  return t
end

-- TD.load(lv, ts [, {stamps = {{name, x, y, open = {{dx,dy}…}, layer = "objects"}…}, void = farbe}]) -> map
-- lv: Level-Tabelle (level.load) der Spielart topdown. Baut tmap (w+1 × h+1, Ebenen siehe oben) und das Flaggenraster.
function TD.load(lv, ts, opt)
  opt = opt or {}
  local W, H = lv.size.w, lv.size.h
  local n = W * H
  local m = setmetatable({ lv = lv, ts = ts, w = W, h = H, cell = CELL, pw = W * CELL, ph = H * CELL,
                           ground = grid(lv, "ground", n), objects = grid(lv, "objects", n), overhead = grid(lv, "overhead", n),
                           flags = {}, dyn = {}, stamp_at = {}, anim = {}, frame = 0, rustle_t = {},
                           props = lv.props or {}, void = opt.void or 0x1a0f24 }, Map)
  tmap.new(W + 1, H + 1, 7)
  tmap.tiles(ts.atlas)
  m:retile_all()
  for _, s in ipairs(opt.stamps or {}) do m:stamp(s.name or s[1], s.x or s[2], s.y or s[3], s) end
  return m
end

function Map:value(layer, tx, ty)
  if tx < 0 or ty < 0 or tx >= self.w or ty >= self.h then return nil end
  return self[layer][ty * self.w + tx + 1]
end

-- Flaggen der Zelle (außerhalb = fest)
function Map:flags_at(tx, ty)
  if tx < 0 or ty < 0 or tx >= self.w or ty >= self.h then return F.SOLID end
  return self.flags[ty * self.w + tx + 1] | (self.dyn[ty * self.w + tx + 1] or 0)
end

function Map:cell_of(px, py) return floor(px / CELL), floor(py / CELL) end

-- dynamische Sperre (Türen, Truhen, Schilder …): on = true/false
function Map:block(tx, ty, on)
  if tx < 0 or ty < 0 or tx >= self.w or ty >= self.h then return end
  self.dyn[ty * self.w + tx + 1] = on and F.DYN or nil
end

local function rule_of(m, v) return v and v ~= 0 and m.ts.rules[v] or nil end

-- Bodenkachel (einschließlich "under" für Dual-Werte)
function Map:_base_id(tx, ty)
  local v = self.ground[ty * self.w + tx + 1]
  local r = rule_of(self, v)
  if r and r.mode == "dual" then r = rule_of(self, r.under or 1) end
  return self:_cell_id(r, tx, ty, "ground")
end

function Map:_cell_id(r, tx, ty, layer)
  if not r then return 0 end
  local mode = r.mode
  if mode == "single" then
    if r.alt and self.rustle_t[ty * self.w + tx + 1] then return r.alt end
    return r.ids[1]
  elseif mode == "variants" then
    local k = #r.ids
    return k > 0 and r.ids[hash(tx, ty) % k + 1] or 0
  elseif mode == "quad" then
    return r.ids[(tx & 1) + 2 * (ty & 1)]
  elseif mode == "a4" then
    local same = function(x, y)
      local v = self:value(layer, x, y)
      return v and self.ts.rules[v] == r
    end
    local k = (same(tx, ty - 1) and 1 or 0) | (same(tx + 1, ty) and 2 or 0) | (same(tx, ty + 1) and 4 or 0) | (same(tx - 1, ty) and 8 or 0)
    return r.ids[k]
  elseif mode == "ledge" then
    local lf = self:value(layer, tx - 1, ty)
    local rt = self:value(layer, tx + 1, ty)
    lf, rt = lf and self.ts.rules[lf] == r, rt and self.ts.rules[rt] == r
    if lf and rt then return r.ids.m elseif rt then return r.ids.l elseif lf then return r.ids.r end
    return r.ids.m
  end
  return 0
end

-- Dual-Grid: Zelle (cx, cy) des versetzten Rasters (0..w, 0..h) für das Set d
function Map:_dual_id(d, cx, cy)
  local W, H = self.w, self.h
  local function on(x, y)
    x = x < 0 and 0 or (x >= W and W - 1 or x)
    y = y < 0 and 0 or (y >= H and H - 1 or y)
    local i = y * W + x + 1
    local r = rule_of(self, self.ground[i]) or nil
    if r and r.set == d.name then return true end
    r = rule_of(self, self.objects[i])
    return r ~= nil and r.set == d.name
  end
  local k = (on(cx - 1, cy - 1) and 1 or 0) | (on(cx, cy - 1) and 2 or 0) | (on(cx - 1, cy) and 4 or 0) | (on(cx, cy) and 8 or 0)
  if k == 0 then return 0, 0 end
  if d.anim then return d.ids[k][self.frame % d.anim] or 0, k end
  if k == 15 and #d.full > 1 then return d.full[hash(cx, cy) % #d.full + 1], k end
  return d.ids[k], k
end

-- Flaggen einer Zelle aus Boden + Objekt (+ Stempel)
function Map:_flags(tx, ty)
  local i = ty * self.w + tx + 1
  local f = 0
  local rg, ro = rule_of(self, self.ground[i]), rule_of(self, self.objects[i])
  if rg then f = f | rg.flags end
  if ro then
    f = f | ro.flags
    if ro.flags == 0 and (rg and rg.flags & F.WATER ~= 0) then f = f & ~F.WATER end   -- Steg/Brücke als Objekt
  end
  local st = self.stamp_at[i]
  if st ~= nil then f = st and (f | F.SOLID) or (f & ~(F.SOLID | F.WATER)) end
  return f
end

-- eine Zelle neu kacheln (Boden, Objekt, Überkopf); Dual-Zellen ringsum mit
function Map:retile(tx, ty)
  if tx < 0 or ty < 0 or tx >= self.w or ty >= self.h then return end
  local i = ty * self.w + tx + 1
  tmap.set(L_BASE, tx, ty, self:_base_id(tx, ty))
  if self.stamp_at[i] == nil then
    tmap.set(L_OBJ, tx, ty, self:_cell_id(rule_of(self, self.objects[i]), tx, ty, "objects"))
  end
  tmap.set(L_OVER, tx, ty, self:_cell_id(rule_of(self, self.overhead[i]), tx, ty, "overhead"))
  self.flags[i] = self:_flags(tx, ty)
end

function Map:retile_all()
  local W, H = self.w, self.h
  self.anim = {}
  for ty = 0, H - 1 do for tx = 0, W - 1 do self:retile(tx, ty) end end
  self.dual_layers = {}
  local used = {}
  -- Dual-Sets dieser Karte bekommen der Reihe nach (z) eine eigene tmap-Ebene (höchstens N_DUAL Sets je Karte)
  local present = {}
  for i = 1, W * H do
    local r = rule_of(self, self.ground[i]); if r and r.set then present[r.set] = true end
    r = rule_of(self, self.objects[i]); if r and r.set then present[r.set] = true end
  end
  self.dual_sets = {}
  for _, d in ipairs(self.ts.dual_order) do
    if present[d.name] and #self.dual_sets < N_DUAL then
      self.dual_sets[#self.dual_sets + 1] = d
      self.dual_layer = self.dual_layer or {}
      self.dual_layer[d.name] = L_DUAL0 + #self.dual_sets - 1
    end
  end
  for _, d in ipairs(self.dual_sets) do
    for cy = 0, H do
      for cx = 0, W do
        local id, k = self:_dual_id(d, cx, cy)
        if id ~= 0 then
          local l = self.dual_layer[d.name]
          tmap.set(l, cx, cy, id)
          used[l] = true
          if d.anim then local a = self.anim; a[#a + 1] = l; a[#a + 1] = cx; a[#a + 1] = cy; a[#a + 1] = d.ids[k]; a[#a + 1] = d.anim end
        end
      end
    end
  end
  for l = L_DUAL0, L_DUAL0 + N_DUAL - 1 do if used[l] then self.dual_layers[#self.dual_layers + 1] = l end end
  -- Ebenen, auf denen etwas liegt (leere Ebenen nicht rendern)
  self.has_over = false
  for i = 1, W * H do if self.overhead[i] ~= 0 then self.has_over = true; break end end
end

-- Kachelwert ändern (Editor-Vorschau, Spiel: Busch weg, Brücke ausgefahren …) und Umgebung neu kacheln
function Map:set(layer, tx, ty, v)
  if tx < 0 or ty < 0 or tx >= self.w or ty >= self.h then return end
  self[layer][ty * self.w + tx + 1] = v
  for y = ty - 1, ty + 1 do for x = tx - 1, tx + 1 do self:retile(x, y) end end
  for _, d in ipairs(self.dual_sets or {}) do
    for cy = ty, ty + 1 do
      for cx = tx, tx + 1 do
        local id = self:_dual_id(d, cx, cy)
        tmap.set(self.dual_layer[d.name], cx, cy, id)
      end
    end
  end
  if layer == "overhead" and v ~= 0 then self.has_over = true end
end

-- Stempel (Haus, Höhle, Möbel): Atlas-Kacheln "<name>_<x>_<y>" ab Zelle (tx, ty); fest außer o.open = {{dx, dy}, …}.
-- o.layer = "objects" (Standard) | "overhead"; o.solid = false: begehbar. -> w, h in Zellen
function Map:stamp(name, tx, ty, o)
  o = o or {}
  local ids = self.ts.ids
  local w, h = 0, 0
  while ids[name .. "_" .. w .. "_0"] do w = w + 1 end
  while ids[name .. "_0_" .. h] do h = h + 1 end
  local open = {}
  for _, p in ipairs(o.open or {}) do open[(p[1] or p.x) .. "," .. (p[2] or p.y)] = true end
  local layer = o.layer == "overhead" and L_OVER or L_OBJ
  for dy = 0, h - 1 do
    for dx = 0, w - 1 do
      local x, y = tx + dx, ty + dy
      if x >= 0 and y >= 0 and x < self.w and y < self.h then
        tmap.set(layer, x, y, ids[name .. "_" .. dx .. "_" .. dy] or 0)
        if layer == L_OBJ then
          local i = y * self.w + x + 1
          self.stamp_at[i] = (o.solid ~= false) and not open[dx .. "," .. dy]
          self.flags[i] = self:_flags(x, y)
        else
          self.has_over = true
        end
      end
    end
  end
  return w, h
end

-- Animationen (animierte Dual-Sets wie Wasser) – einmal je Tick aufrufen; every = Ticks je Bild
function Map:update(t, every)
  every = every or 30
  local f = (t // every)
  if f ~= self.frame then
    self.frame = f
    local a = self.anim
    for i = 1, #a, 5 do
      tmap.set(a[i], a[i + 1], a[i + 2], a[i + 3][f % a[i + 4]] or 0)
    end
  end
  for i, left in pairs(self.rustle_t) do
    if left <= 1 then
      self.rustle_t[i] = nil
      local tx, ty = (i - 1) % self.w, (i - 1) // self.w
      tmap.set(L_BASE, tx, ty, self:_base_id(tx, ty))
    else
      self.rustle_t[i] = left - 1
    end
  end
end

-- Gras rascheln lassen (Kachelwert mit render.alt: zweites Bild für ticks)
function Map:rustle(tx, ty, ticks)
  if tx < 0 or ty < 0 or tx >= self.w or ty >= self.h then return end
  local i = ty * self.w + tx + 1
  self.rustle_t[i] = ticks or 14
  tmap.set(L_BASE, tx, ty, self:_base_id(tx, ty))
end

-- Entities eines Typs (auch Untertypen) aus dem Level
function Map:find(t) return level.find(self.lv, t) end

-- Region an Weltpixel (px, py) vom Typ t (Zellkoordinaten der Regionen) -> region | nil
function Map:region_at(px, py, t)
  local cx, cy = px / CELL, py / CELL
  for _, r in ipairs(self.lv.regions or {}) do
    if (not t or r.type == t) and cx >= r.x and cy >= r.y and cx < r.x + (r.w or 1) and cy < r.y + (r.h or 1) then return r end
  end
end

-- --- Bewegung ------------------------------------------------------------------------------------------------------
-- Körper b = {x, y (Fußpunkt, Weltpixel), hw (halbe Breite), hh (Höhe der Box über dem Fußpunkt)}.
-- TD.move(m, b, dx, dy [, {blocked = fn(tx, ty) -> bool, nudge = 6, ledges = true}]) -> info
-- info = {dx, dy (bewegt), hit_x, hit_y, ledge = "down"|… (Kante in Laufrichtung: Spiel springt), tx, ty}
local function box_cells(b, x, y)
  local x0, x1 = floor((x - b.hw) / CELL), floor((x + b.hw - 0.001) / CELL)
  local y0, y1 = floor((y - b.hh) / CELL), floor((y - 0.001) / CELL)
  return x0, x1, y0, y1
end

local INFO = {}
local function blocked_cell(m, tx, ty, dirbit, o)
  local f = m:flags_at(tx, ty)
  if f & BLOCK ~= 0 then return true, nil end
  if f & LEDGES ~= 0 then
    if o and o.ledges == false then return true, nil end
    if f & dirbit ~= 0 then return true, f & dirbit end   -- Kante in Laufrichtung: Spiel entscheidet (Sprung)
    return true, nil
  end
  if o and o.blocked and o.blocked(tx, ty) then return true, nil end
  return false, nil
end

local function axis_free(m, b, x, y, dirbit, o)
  local x0, x1, y0, y1 = box_cells(b, x, y)
  local ledge, lx, ly
  for ty = y0, y1 do
    for tx = x0, x1 do
      local bl, lg = blocked_cell(m, tx, ty, dirbit, o)
      if bl then
        if lg then ledge, lx, ly = lg, tx, ty else return false, nil end
      end
    end
  end
  if ledge then return false, ledge, lx, ly end
  return true
end

function TD.move(m, b, dx, dy, o)
  local info = INFO
  info.dx, info.dy, info.hit_x, info.hit_y, info.ledge, info.tx, info.ty = 0, 0, false, false, nil, nil, nil
  local nudge = o and o.nudge or 6
  -- in Teilschritten ≤ 4 px (Rückstoß, schnelle Figuren)
  local steps = max(1, math.ceil(max(abs(dx), abs(dy)) / 4))
  local sx, sy = dx / steps, dy / steps
  for _ = 1, steps do
    if sx ~= 0 then
      local nx = b.x + sx
      local ok, lg, lx, ly = axis_free(m, b, nx, b.y, sx > 0 and F.LEDGE_E or F.LEDGE_W, o)
      if ok then b.x = nx; info.dx = info.dx + sx
      else
        info.hit_x = true
        if lg then info.ledge, info.tx, info.ty = TD.DIR_OF_LEDGE[lg], lx, ly end
        -- an die Kante heranrücken
        if sx > 0 then b.x = min(nx, floor((b.x + b.hw) / CELL + 1) * CELL - b.hw - 0.001)
        else b.x = max(nx, floor((b.x - b.hw) / CELL) * CELL + b.hw) end
        -- Ecken-Schubs (Zelda): nur eine Zellreihe blockiert und wenig Überlappung -> seitlich vorbeigleiten
        if sy == 0 and nudge > 0 and not lg then
          for _, dir in ipairs({ -1, 1 }) do
            local ny = b.y + dir * nudge
            if axis_free(m, b, nx, ny, 0, o) then
              local step = dir * min(1, abs(sx))
              if axis_free(m, b, b.x, b.y + step, 0, o) then b.y = b.y + step; info.dy = info.dy + step end
              break
            end
          end
        end
      end
    end
    if sy ~= 0 then
      local ny = b.y + sy
      local ok, lg, lx, ly = axis_free(m, b, b.x, ny, sy > 0 and F.LEDGE_S or F.LEDGE_N, o)
      if ok then b.y = ny; info.dy = info.dy + sy
      else
        info.hit_y = true
        if lg then info.ledge, info.tx, info.ty = TD.DIR_OF_LEDGE[lg], lx, ly end
        if sy > 0 then b.y = min(ny, floor((b.y - 0.001) / CELL + 1) * CELL - 0.001)
        else b.y = max(ny, floor((b.y - b.hh) / CELL) * CELL + b.hh) end
        if sx == 0 and nudge > 0 and not lg then
          for _, dir in ipairs({ -1, 1 }) do
            local nx = b.x + dir * nudge
            if axis_free(m, b, nx, ny, 0, o) then
              local step = dir * min(1, abs(sy))
              if axis_free(m, b, b.x + step, b.y, 0, o) then b.x = b.x + step; info.dx = info.dx + step end
              break
            end
          end
        end
      end
    end
  end
  return info
end

-- Ist der Körper an (x, y) frei?
function TD.free(m, b, x, y, o) return (axis_free(m, b, x, y, 0, o)) end

-- --- Wege (Breitensuche, 4er-Nachbarschaft, Kanten nur bergab) -----------------------------------------------------
-- TD.path(m, sx, sy, tx, ty [, {blocked = fn, max = 4000, near = false}]) -> {{x, y}, …} Zellen ohne Start, oder nil.
-- near = true: endet neben dem Ziel (z. B. vor einer Figur).
function TD.path(m, sx, sy, gx, gy, o)
  o = o or {}
  local W, H = m.w, m.h
  local function idx(x, y) return y * W + x + 1 end
  local function walk(x, y)
    if x < 0 or y < 0 or x >= W or y >= H then return false end
    local f = m:flags_at(x, y)
    if f & (BLOCK | LEDGES) ~= 0 then return false end
    if o.blocked and o.blocked(x, y) then return false end
    return true
  end
  local function goal(x, y)
    if o.near then return abs(x - gx) + abs(y - gy) == 1 end
    return x == gx and y == gy
  end
  local prev, q, head = { [idx(sx, sy)] = 0 }, { sx, sy }, 1
  local limit, found = o.max or 6000, nil
  while head < #q and limit > 0 do
    local x, y = q[head], q[head + 1]
    head = head + 2
    limit = limit - 1
    if goal(x, y) then found = idx(x, y); break end
    for k = 1, 4 do
      local dx, dy = (k == 1 and 1) or (k == 2 and -1) or 0, (k == 3 and 1) or (k == 4 and -1) or 0
      local nx, ny = x + dx, y + dy
      local f = (nx >= 0 and ny >= 0 and nx < W and ny < H) and m:flags_at(nx, ny) or F.SOLID
      local hop = nil
      if f & LEDGES ~= 0 and f & BLOCK == 0 and TD.DIR_OF_LEDGE[f & LEDGES] then   -- Kante: zwei Zellen in ihrer Richtung
        local d = TD.DIRS[TD.DIR_OF_LEDGE[f & LEDGES]]
        if d[1] == dx and d[2] == dy and walk(nx + dx, ny + dy) then hop = true; nx, ny = nx + dx, ny + dy end
      end
      if (hop or walk(nx, ny)) and not prev[idx(nx, ny)] then
        prev[idx(nx, ny)] = idx(x, y)
        q[#q + 1] = nx; q[#q + 1] = ny
      end
    end
  end
  if not found then return nil end
  local out, i = {}, found
  while i ~= idx(sx, sy) do
    table.insert(out, 1, { x = (i - 1) % W, y = (i - 1) // W })
    i = prev[i]
  end
  return out
end

-- --- Kamera -----------------------------------------------------------------------------------------------------
-- TD.camera(m, {mode = "scroll"|"rooms", room = {w, h} (Zellen, Standard 20×15), view_w = 320, view_h = 240,
--   slide = 36 (Ticks fürs Umblättern), deadzone = 12}) -> cam. Räume auch als Regionen vom Typ "room" (Zellen).
local Cam = {}
Cam.__index = Cam

function TD.camera(m, o)
  o = o or {}
  local props = m.props or {}
  local room = o.room or props.room or {}
  local c = setmetatable({ m = m, mode = o.mode or props.camera or "scroll", vw = o.view_w or 320, vh = o.view_h or 240,
                           rw = (room.w or room[1] or 20) * CELL, rh = (room.h or room[2] or 15) * CELL,
                           slide_t = o.slide or 36, dead = o.deadzone or 12, x = 0, y = 0, sliding = false, rx = nil, ry = nil,
                           shake_x = 0, shake_y = 0 }, Cam)
  return c
end

-- Grenzen des Raums, in dem (px, py) liegt: x0, y0, x1, y1 (Weltpixel)
function Cam:bounds(px, py)
  local m = self.m
  if self.mode == "rooms" then
    for _, r in ipairs(m.lv.regions or {}) do
      if r.type == "room" then
        local x0, y0 = r.x * CELL, r.y * CELL
        local x1, y1 = x0 + (r.w or 1) * CELL, y0 + (r.h or 1) * CELL
        if px >= x0 and py >= y0 and px < x1 and py < y1 then return x0, y0, x1, y1, r.id end
      end
    end
    local rx, ry = floor(px / self.rw), floor(py / self.rh)
    return rx * self.rw, ry * self.rh, min(m.pw, (rx + 1) * self.rw), min(m.ph, (ry + 1) * self.rh), rx .. "," .. ry
  end
  return 0, 0, m.pw, m.ph, "all"
end

local function clamp_view(c, tx, x0, x1, vw)
  if x1 - x0 <= vw then return x0 - (vw - (x1 - x0)) // 2 end
  return max(x0, min(x1 - vw, tx))
end

-- sofort auf (px, py) setzen
function Cam:snap(px, py)
  local x0, y0, x1, y1, id = self:bounds(px, py)
  self.room_id = id
  self.x = clamp_view(self, floor(px - self.vw / 2), x0, x1, self.vw)
  self.y = clamp_view(self, floor(py - self.vh / 2), y0, y1, self.vh)
  self.sliding = false
end

-- folgen; liefert true, solange ein Raumwechsel läuft (das Spiel pausiert dann seine Logik)
function Cam:follow(px, py)
  local x0, y0, x1, y1, id = self:bounds(px, py)
  if self.sliding then
    local s = self.sliding
    s.t = s.t + 1
    local k = s.t / self.slide_t
    k = k * k * (3 - 2 * k)
    self.x = floor(s.fx + (s.tx - s.fx) * k + 0.5)
    self.y = floor(s.fy + (s.ty - s.fy) * k + 0.5)
    if s.t >= self.slide_t then self.sliding = false; self.x, self.y = s.tx, s.ty end
    return self.sliding ~= false
  end
  if self.mode == "rooms" and id ~= self.room_id and self.room_id ~= nil then
    local tx = clamp_view(self, floor(px - self.vw / 2), x0, x1, self.vw)
    local ty = clamp_view(self, floor(py - self.vh / 2), y0, y1, self.vh)
    self.room_id = id
    self.sliding = { t = 0, fx = self.x, fy = self.y, tx = tx, ty = ty }
    return true
  end
  self.room_id = id
  -- weich folgen mit Totzone
  local cx, cy = self.x + self.vw / 2, self.y + self.vh / 2
  local dz = self.dead
  local nx, ny = self.x, self.y
  if px > cx + dz then nx = nx + (px - cx - dz) elseif px < cx - dz then nx = nx + (px - cx + dz) end
  if py > cy + dz then ny = ny + (py - cy - dz) elseif py < cy - dz then ny = ny + (py - cy + dz) end
  self.x = clamp_view(self, floor(nx + 0.5), x0, x1, self.vw)
  self.y = clamp_view(self, floor(ny + 0.5), y0, y1, self.vh)
  return false
end

function Cam:shake(dx, dy) self.shake_x, self.shake_y = dx or 0, dy or 0 end

-- linke obere Ecke der Ansicht (ganze Pixel, mit Wackeln)
function Cam:view() return self.x + self.shake_x, self.y + self.shake_y end

-- Welt -> Bildschirm
function Cam:to_screen(wx, wy)
  local x, y = self:view()
  return floor(wx - x + 0.5), floor(wy - y + 0.5)
end

-- Weltpunkt sichtbar (mit Rand)?
function Cam:visible(wx, wy, pad)
  pad = pad or 32
  local x, y = self:view()
  return wx >= x - pad and wy >= y - pad and wx < x + self.vw + pad and wy < y + self.vh + pad
end

-- --- Zeichnen -----------------------------------------------------------------------------------------------------
local R1 = { x = 0, y = 0, hz = 0, layers = { L_BASE } }
local R2 = { x = 0, y = 0, hz = 0, layers = {}, overlay = true, par = true }
local R3 = { x = 0, y = 0, hz = 0, layers = { L_OBJ }, overlay = true, par = true }
local R4 = { x = 0, y = 0, hz = 0, layers = { L_OVER }, overlay = true, par = true }

-- Boden, Übergänge (Dual-Grid, halb versetzt) und Objekte. opt.y0/h: Bildbereich (HUD freilassen)
function TD.render(m, cam, opt)
  local x, y = cam:view()
  gfx.clear(m.void)
  local y0, h = opt and opt.y0 or 0, opt and opt.h or 240
  R1.x, R1.y, R1.y0, R1.h = x + 160, y, y0, h
  tmap.render(R1)
  if #m.dual_layers > 0 then
    R2.x, R2.y, R2.layers, R2.y0, R2.h = x + 168, y + 8, m.dual_layers, y0, h
    tmap.render(R2)
  end
  R3.x, R3.y, R3.y0, R3.h = x + 160, y, y0, h
  tmap.render(R3)
end

-- Überkopf-Ebene (Dächer, Baumkronen) nach den Figuren
function TD.render_over(m, cam, opt)
  if not m.has_over then return end
  local x, y = cam:view()
  R4.x, R4.y, R4.y0, R4.h = x + 160, y, opt and opt.y0 or 0, opt and opt.h or 240
  tmap.render(R4)
end

-- Zoom des fertigen Bildes um den Bildpunkt (fx, fy) (post.xform; 1 = aus)
function TD.zoom(z, fx, fy)
  if not post or not z or z == 1 then return end
  post.xform(0, z, ((fx or 160) - 160) * (1 - z), ((fy or 120) - 120) * (1 - z))
end

-- Y-Sortierung: Liste von Objekten mit Feld y (Fußpunkt); stabil (Einfügesortierung, kleine Listen, jeden Tick)
function TD.ysort(list, n)
  n = n or #list
  for i = 2, n do
    local v = list[i]
    local y = v.sort_y or v.y
    local j = i - 1
    while j >= 1 and (list[j].sort_y or list[j].y) > y do list[j + 1] = list[j]; j = j - 1 end
    list[j + 1] = v
  end
  return list
end

-- Warp/Tür an Zelle: Entity vom Typ "warp" (props.to, props.at, props.dir) -> e | nil
function Map:warp_at(tx, ty)
  for _, e in ipairs(self.lv.entities or {}) do
    if e.type == "warp" and floor(e.x) == tx and floor(e.y) == ty then return e end
  end
end

-- Entity mit ID
function Map:entity(id)
  for _, e in ipairs(self.lv.entities or {}) do if e.id == id then return e end end
end

-- Zellmitte -> Weltpixel (Fußpunkt unten in der Zelle: +14)
function TD.cell_center(tx, ty) return tx * CELL + CELL / 2, ty * CELL + CELL - 2 end

return TD
