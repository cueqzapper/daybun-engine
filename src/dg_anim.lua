-- dgcore – anim-API: Sprite-Animationen aus art/<name>.anim.lua (erzeugt von "python dg.py pack").
-- Läuft beim Spielstart in der Sandbox (wie Spielcode, ohne Sonderrechte). Die Datendatei liest
-- anim.data() in C: Textmodus, leere Umgebung, Instruktionslimit, nur reine Tabellen.
-- Eingebettet als dg_anim_lua.h – nach Änderungen: python engine/tests/anim/run.py --embed
--
-- Zeit in Ticks (60/s), Pivot = Fußpunkt, Boxen/Punkte relativ zum Pivot, Frame-Indizes und
-- Clip-Positionen 0-basiert wie in *.anim.json. Siehe docs/editor/ANIM-API.md.

local anim, gfx = anim, gfx
local data, spr, size, pivot, gframe = anim.data, gfx.spr, gfx.size, gfx.pivot, gfx.frame
local type, pairs, ipairs, next, error, tostring, setmetatable, pcall = type, pairs, ipairs, next, error, tostring, setmetatable, pcall
local floor, mtype, tonumber = math.floor, math.type, tonumber
local sort, remove = table.sort, table.remove

local DIRS = { forward = true, reverse = true, pingpong = true, pingpong_reverse = true }
local KINDS = { body = true, hit = true, hurt = true, trigger = true }
local MAX_EVENTS = 32      -- ungelesene Ereignisse pro Objekt (älteste fallen weg)
local DEFAULT_TICKS = 6    -- 100 ms wie Aseprite, wenn ein Clip keine Ticks angibt
local NO_EVENTS = setmetatable({}, { __newindex = function() error("anim: Ereignisliste ist schreibgeschützt", 2) end })

-- --- Prüfen und Vorberechnen ----------------------------------------------------------------
local function int(v) return mtype(v) == "integer" or (type(v) == "number" and v == floor(v) and v > -1e9 and v < 1e9) end
local function point(v) return type(v) == "table" and int(v[1]) and int(v[2]) end
local function rect(v) return type(v) == "table" and int(v[1]) and int(v[2]) and int(v[3]) and int(v[4]) and v[3] >= 0 and v[4] >= 0 end
local function tag(s) return type(s) == "string" and #s > 0 and #s <= 48 and not s:find("[^%w_:%-%.]") end
local function imgname(s) return type(s) == "string" and #s > 0 and #s < 48 and not s:find("[^%w_%-]") end
local function list(t, maxn) -- echte Liste 1..n?
  if type(t) ~= "table" then return nil end
  local n = #t
  if n < 1 or n > maxn then return nil end
  for k in pairs(t) do if mtype(k) ~= "integer" or k < 1 or k > n then return nil end end
  return n
end

local function compile(name)
  local d, err = data(name)
  local function fail(msg) error("anim '" .. tostring(name) .. "': " .. msg, 0) end
  if not d then
    err = err or "unbekannter Fehler"
    fail(err:find("fehlt$") and err .. " – Animationen mit 'python dg.py pack <spiel>' erzeugen" or err)
  end

  -- Sprite-Blatt (optional): sheet = {image = "blatt", grid = {w, h}, margin = n, spacing = n}
  local sheet, grid, cols, margin, spacing = d.sheet, nil, nil, 0, 0
  if sheet ~= nil then
    if type(sheet) ~= "table" or not imgname(sheet.image) then fail("sheet.image muss ein Bildname aus art/ sein (ohne .png)") end
    margin, spacing = sheet.margin or 0, sheet.spacing or 0
    if not int(margin) or margin < 0 or not int(spacing) or spacing < 0 then fail("sheet: margin/spacing müssen ganze Zahlen >= 0 sein") end
    if sheet.grid ~= nil then
      grid = sheet.grid
      if not point(grid) or grid[1] < 1 or grid[2] < 1 then fail("sheet.grid braucht {w, h} > 0") end
      local sw = size(sheet.image)
      if sw == 0 then fail("Blatt art/" .. sheet.image .. ".png fehlt") end
      cols = (sw - 2 * margin + spacing) // (grid[1] + spacing)
      if cols < 1 then fail("sheet.grid ist breiter als das Blatt") end
    end
  end

  local function boxes(src, out, where)
    if src == nil then return end
    if type(src) ~= "table" then fail(where .. ": boxes muss eine Tabelle sein") end
    for k, b in pairs(src) do
      if not tag(k) then fail(where .. ": ungültiger Boxname '" .. tostring(k) .. "'") end
      if type(b) ~= "table" or not rect(b.rect) then fail(where .. ": Box '" .. k .. "' braucht rect = {x, y, w, h}") end
      local kind = b.kind or "body"
      if not KINDS[kind] then fail(where .. ": Box '" .. k .. "' hat unbekannte kind '" .. tostring(kind) .. "'") end
      out[k] = { kind = kind, b.rect[1], b.rect[2], b.rect[3], b.rect[4] }
    end
  end
  local function points(src, out, where)
    if src == nil then return end
    if type(src) ~= "table" then fail(where .. ": points muss eine Tabelle sein") end
    for k, p in pairs(src) do
      if not tag(k) or not point(p) then fail(where .. ": Punkt '" .. tostring(k) .. "' braucht {x, y}") end
      out[k] = { p[1], p[2] }
    end
  end
  local function opt_point(v, where, what)
    if v == nil then return nil end
    if not point(v) then fail(where .. ": " .. what .. " braucht {x, y}") end
    return v[1], v[2]
  end

  -- Frames: Bild, Pivot, Versatz, Boxen und Punkte (Standard + Überschreibung pro Frame)
  local nf = list(d.frames, 4096) or fail("frames muss eine Liste mit 1..4096 Einträgen sein")
  local dpx, dpy = opt_point(d.pivot, "pivot", "pivot")
  local frames = {}
  for i = 1, nf do
    local f, where = d.frames[i], "frames[" .. (i - 1) .. "]"
    if type(f) ~= "table" then fail(where .. " muss eine Tabelle sein") end
    -- Bild: Einzelbild (image), Rechteck im Blatt (rect, image = optionaler Name des Frames) oder Rasterzelle i-1
    local img, r, sname = f.image, f.rect, f.sheet or (sheet and sheet.image)
    if img ~= nil and not imgname(img) then fail(where .. ": image muss ein Bildname aus art/ sein (ohne .png)") end
    if f.sheet ~= nil and not imgname(f.sheet) then fail(where .. ": sheet muss ein Bildname aus art/ sein (ohne .png)") end
    if r == nil and img == nil and grid then
      local c = i - 1
      r = { margin + (c % cols) * (grid[1] + spacing), margin + (c // cols) * (grid[2] + spacing), grid[1], grid[2] }
    end
    if r ~= nil then
      if not rect(r) or r[3] < 1 or r[4] < 1 then fail(where .. ": rect braucht {x, y, w, h} mit w, h > 0") end
      if not sname then fail(where .. ": rect braucht ein Blatt (sheet.image oder frames[].sheet)") end
      local ok, res = pcall(gframe, sname, r[1], r[2], r[3], r[4], img)
      if not ok then fail(where .. ": " .. tostring(res)) end
      img = res
    elseif img == nil then
      fail(where .. ": image oder rect fehlt")
    end
    local px, py = opt_point(f.pivot, where, "pivot")
    if not px then px, py = dpx, dpy end
    local ox, oy = opt_point(f.offset, where, "offset")
    local bx, pt = {}, {}
    boxes(d.boxes, bx, "boxes"); boxes(f.boxes, bx, where)
    points(d.points, pt, "points"); points(f.points, pt, where)
    -- Suche nach Name, sonst nach Art (alphabetisch erste Box dieser Art)
    local names = {}
    for k in pairs(bx) do names[#names + 1] = k end
    sort(names)
    for _, k in ipairs(names) do local b = bx[k]; if not bx[b.kind] then bx[b.kind] = b end end
    frames[i] = { image = img, index = i - 1, px = px, py = py, ox = ox or 0, oy = oy or 0, box = bx, pt = pt }
  end

  -- Clips
  if type(d.clips) ~= "table" or next(d.clips) == nil then fail("clips fehlt oder ist leer") end
  local clips, names = {}, {}
  for cname, c in pairs(d.clips) do
    local where = "Clip '" .. tostring(cname) .. "'"
    if type(cname) ~= "string" or not cname:find("^[%w_]+%.?[%w_]*$") then fail("ungültiger Clipname " .. tostring(cname)) end
    if type(c) ~= "table" then fail(where .. " muss eine Tabelle sein") end
    names[#names + 1] = cname
  end
  sort(names)
  local function build(cname, c, where)
    local src = c
    if c.frames == nil and c.mirror_of ~= nil then src = d.clips[c.mirror_of] or fail(where .. ": mirror_of '" .. tostring(c.mirror_of) .. "' fehlt") end
    local n = list(src.frames, 4096) or fail(where .. ": frames muss eine Liste mit 1..4096 Frame-Indizes sein")
    local cf, ct = {}, {}
    for p = 1, n do
      local fi = src.frames[p]
      if not int(fi) or fi < 0 or fi >= nf then fail(where .. ": Frame-Index " .. tostring(fi) .. " außerhalb 0.." .. (nf - 1)) end
      cf[p] = frames[fi + 1]
    end
    local ticks = c.ticks
    if ticks == nil and src ~= c then ticks = src.ticks end
    if ticks == nil then ticks = DEFAULT_TICKS end
    for p = 1, n do
      local t = ticks
      if type(ticks) == "table" then
        if list(ticks, 4096) ~= n then fail(where .. ": ticks-Liste braucht genau " .. n .. " Einträge") end
        t = ticks[p]
      end
      if not int(t) or t < 1 or t > 3600 then fail(where .. ": ticks müssen ganze Zahlen 1..3600 sein") end
      ct[p] = t
    end
    local dir = c.direction or (src ~= c and src.direction) or "forward"
    if not DIRS[dir] then fail(where .. ": direction muss forward|reverse|pingpong|pingpong_reverse sein") end
    local rep = c["repeat"] or 0
    if not int(rep) or rep < 0 or rep > 1000000 then fail(where .. ": repeat muss eine ganze Zahl >= 0 sein") end
    if c.next ~= nil and (type(c.next) ~= "string" or not d.clips[c.next]) then fail(where .. ": next-Clip '" .. tostring(c.next) .. "' fehlt") end
    if c.mirror_of ~= nil and (type(c.mirror_of) ~= "string" or not d.clips[c.mirror_of]) then fail(where .. ": mirror_of-Clip '" .. tostring(c.mirror_of) .. "' fehlt") end
    local ev = {}
    if c.events ~= nil then
      local ne = type(c.events) == "table" and next(c.events) == nil and 0 or list(c.events, 4096)
      if not ne then fail(where .. ": events muss eine Liste sein") end
      for i = 1, ne do
        local e = c.events[i]
        if type(e) ~= "table" or not int(e.frame) or e.frame < 0 or e.frame >= n then fail(where .. ": events[" .. (i - 1) .. "].frame muss eine Clip-Position 0.." .. (n - 1) .. " sein") end
        if not tag(e.name) then fail(where .. ": events[" .. (i - 1) .. "].name fehlt oder ist ungültig") end
        if (e.int ~= nil and not int(e.int)) or (e.float ~= nil and type(e.float) ~= "number") or (e.string ~= nil and type(e.string) ~= "string") then
          fail(where .. ": events[" .. (i - 1) .. "] hat falsche Typen (int/float/string)")
        end
        local l = ev[e.frame] or {}
        ev[e.frame] = l
        l[#l + 1] = { name = e.name, frame = e.frame, clip = cname, int = e.int, float = e.float, string = e.string }
      end
    end
    return { name = cname, f = cf, t = ct, n = n, dir = dir, rep = rep, nxt = c.next, flip = c.mirror_of ~= nil, ev = ev }
  end
  for _, cname in ipairs(names) do clips[cname] = build(cname, d.clips[cname], "Clip '" .. cname .. "'") end

  local default = d.default_clip
  if default ~= nil and not clips[default] then fail("default_clip '" .. tostring(default) .. "' fehlt") end
  default = default or (clips.idle and "idle") or names[1]
  return { name = name, clips = clips, names = names, default = default, frames = frames }
end

local cache = {}
local function get(name)
  if type(name) ~= "string" then error("anim: Name muss ein String sein", 3) end
  local a = cache[name]
  if not a then a = compile(name); cache[name] = a end
  return a
end

-- --- Abspielen -------------------------------------------------------------------------------
local A = {}
A.__index = A

local function fire(a)
  local evs = a._c.ev[a._pos]
  if not evs then return end
  local l = a._ev
  if not l then l = {}; a._ev = l end
  for i = 1, #evs do
    if #l >= MAX_EVENTS then remove(l, 1) end
    l[#l + 1] = evs[i]
  end
end

local function start(a, c)
  a._c, a._done, a._pass, a._e = c, false, 0, 0
  if c.dir == "reverse" or c.dir == "pingpong_reverse" then a._pos, a._step = c.n - 1, -1 else a._pos, a._step = 0, 1 end
  fire(a)
end

-- Nächste Clip-Position; am Ende eines Durchlaufs: wiederholen, "next" folgen oder fertig.
local function advance(a)
  local c = a._c
  local p = a._pos + a._step
  if p >= 0 and p < c.n then a._pos = p; fire(a); return end
  a._pass = a._pass + 1
  if c.rep > 0 and a._pass >= c.rep then
    if c.nxt then start(a, a._d.clips[c.nxt]) else a._done = true end
    return
  end
  if c.dir == "forward" then a._pos = 0
  elseif c.dir == "reverse" then a._pos = c.n - 1
  else -- Pingpong: Richtung umkehren, den Endframe nicht doppelt zeigen (wie Aseprite)
    a._step = -a._step
    local q = a._pos + a._step
    if q >= 0 and q < c.n then a._pos = q end
  end
  fire(a)
end

function anim.new(name, clip)
  local d = get(name)
  local a = setmetatable({ _d = d }, A)
  a:play(clip or d.default, true)
  return a
end

-- Wechselt den Clip; derselbe Clip läuft weiter (außer restart oder er ist schon fertig).
function A:play(clip, restart)
  local c = self._d.clips[clip]
  if not c then error("anim '" .. self._d.name .. "': Clip '" .. tostring(clip) .. "' fehlt", 2) end
  if c ~= self._c or restart or self._done then start(self, c) end
  return self
end

-- Einmal pro Tick; speed = Ticks pro Tick (Standard 1, Bruchteile erlaubt, z. B. |vx| * k).
function A:update(speed)
  if self._done then return self end
  speed = speed or 1
  if type(speed) ~= "number" or not (speed > 0) then return self end
  if speed > 1000 then speed = 1000 end
  local e, guard = self._e + speed, 0
  while not self._done do
    local t = self._c.t[self._pos + 1]
    if e < t then break end
    e = e - t
    advance(self)
    guard = guard + 1
    if guard > 100000 then e = 0; break end
  end
  self._e = self._done and 0 or e
  return self
end

-- Springt ohne Ereignisse an eine Clip-Position (Editor-Vorschau, Synchronisieren).
function A:seek(pos)
  local c = self._c
  pos = floor(tonumber(pos) or 0)
  self._pos = pos < 0 and 0 or (pos >= c.n and c.n - 1 or pos)
  self._e, self._done = 0, false
  return self
end

function A:events()
  local l = self._ev
  if not l then return NO_EVENTS end
  self._ev = nil
  return l
end

function A:clip() return self._c.name end
function A:done() return self._done end
function A:frame() local f = self._c.f[self._pos + 1]; return self._pos, f.index, f.image end

local function eff_flip(a, flip) return (flip and true or false) ~= a._c.flip end

-- Bildrechteck des aktuellen Frames, wenn (x, y) der Pivot ist -> x, y, w, h
function A:rect(x, y, flip, scale)
  local f = self._c.f[self._pos + 1]
  local w, h = size(f.image)
  local px, py = f.px, f.py
  if not px then px, py = pivot(f.image) end
  local sc = scale or 1
  local dx = eff_flip(self, flip) and (x + (px - f.ox - w) * sc) or (x - (px - f.ox) * sc)
  return floor(dx), floor(y - (py - f.oy) * sc), w * sc, h * sc
end

local opt, piv = {}, {}
-- Zeichnet den aktuellen Frame so, dass (x, y) auf dem Pivot (Fußpunkt) liegt.
-- o = {flip=, alpha=, blend=, scale=, sx=, sy=, tint=, tintamt=, silhouette=, dither=, pal=}
-- sx/sy: Squash & Stretch um den Pivot (feel.squash); tint/silhouette/dither wie gfx.spr (pal ist reserviert)
function A:draw(x, y, o)
  local f = self._c.f[self._pos + 1]
  local flip, sc = false, 1
  if o then
    flip, sc = o.flip, o.scale or 1
    opt.alpha, opt.blend, opt.scale = o.alpha, o.blend, o.scale
    opt.tint, opt.tintamt, opt.silhouette, opt.dither = o.tint, o.tintamt, o.silhouette, o.dither
    if (o.sx and o.sx ~= 1) or (o.sy and o.sy ~= 1) then
      local px, py = f.px, f.py
      if not px then px, py = pivot(f.image) end
      piv[1], piv[2] = px - f.ox, py - f.oy
      opt.sx, opt.sy, opt.pivot, opt.flip = o.sx or 1, o.sy or 1, piv, eff_flip(self, flip)
      spr(f.image, floor(x), floor(y), opt)
      opt.sx, opt.sy, opt.pivot = nil, nil, nil
      return self
    end
  else
    opt.alpha, opt.blend, opt.scale = nil, nil, nil
    opt.tint, opt.tintamt, opt.silhouette, opt.dither = nil, nil, nil, nil
  end
  local dx, dy = self:rect(x, y, flip, sc)
  opt.flip = eff_flip(self, flip)
  spr(f.image, dx, dy, opt)
  return self
end

-- Bildname, linke obere Ecke und wirksame Spiegelung des aktuellen Frames, wenn (x, y) der Pivot ist
-- (z. B. für Nachbilder: feel.trail:push_anim)
function A:sprite(x, y, flip)
  local dx, dy = self:rect(x, y, flip)
  return self._c.f[self._pos + 1].image, dx, dy, eff_flip(self, flip)
end

-- Box des aktuellen Frames (Name, sonst Art) in Weltkoordinaten -> x, y, w, h (nil = keine)
function A:box(kind, x, y, flip)
  local b = self._c.f[self._pos + 1].box[kind]
  if not b then return nil end
  x, y = x or 0, y or 0
  if eff_flip(self, flip) then return x - b[1] - b[3], y + b[2], b[3], b[4] end
  return x + b[1], y + b[2], b[3], b[4]
end

-- Ankerpunkt des aktuellen Frames in Weltkoordinaten -> x, y (nil = keiner)
function A:point(name, x, y, flip)
  local p = self._c.f[self._pos + 1].pt[name]
  if not p then return nil end
  x, y = x or 0, y or 0
  return eff_flip(self, flip) and x - p[1] or x + p[1], y + p[2]
end

-- Clipnamen einer Animation (alphabetisch), z. B. für Editor/KI
function anim.clips(name)
  local d, out = get(name), {}
  for i, n in ipairs(d.names) do out[i] = n end
  return out
end
