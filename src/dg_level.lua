-- dgcore – level- und theme-API: Leveldaten (art/<name>.level.lua, art/_levels.lua) und Theme-Slots
-- (art/_theme.lua), erzeugt von "python dg.py pack <spiel>". Läuft beim Spielstart in der Sandbox (wie Spielcode,
-- ohne Sonderrechte). Die Datendateien liest der C-Kern (level.data/level.index/theme.data in dg_lua.c) wie
-- anim.data: Textmodus, leere Umgebung, Instruktions- und Größenlimit, nur reine Tabellen; level.rle dekodiert in C.
-- Eingebettet als dg_level_lua.h – nach Änderungen: python engine/tests/levels/run.py --embed
--
-- Vertrag: docs/editor/LEVELS-AND-THEMES.md (§5, §11). Rasterkoordinaten 0-basiert, Kachelliste 1-basiert:
-- t[y * w + x + 1].

local level, theme, anim, dg = level, theme, anim, dg
local ldata, lindex, rle, tdata = level.data, level.index, level.rle, theme.data
local adata = anim and anim.data
local type, pairs, ipairs, error, tostring, tonumber, pcall, setmetatable = type, pairs, ipairs, error, tostring, tonumber, pcall, setmetatable
local floor, mtype = math.floor, math.type
local concat, char = table.concat, string.char
local ARGS = (dg and dg.args) or {}
local log = (dg and dg.log) or function() end

-- Tiefe Kopie (Daten sind geprüft: keine Zyklen, Tiefe ≤ 16)
local function copy(v)
  if type(v) ~= "table" then return v end
  local t = {}
  for k, x in pairs(v) do t[k] = copy(x) end
  return t
end

local function posint(v) return mtype(v) == "integer" and v > 0 end
local function isnum(v) return type(v) == "number" and v == v and v > -1e9 and v < 1e9 end

-- --- level -----------------------------------------------------------------------------------------------------
local function check_level(name, d)
  local function fail(msg) error("level '" .. name .. "': " .. msg, 0) end
  if d.format ~= "dg.level/1" then fail("format muss 'dg.level/1' sein") end
  if type(d.kind) ~= "string" then fail("kind fehlt") end
  local s = d.size
  if type(s) ~= "table" or not posint(s.w) or not posint(s.h) or s.w > 4096 or s.h > 4096 then fail("size = {w, h} fehlt oder ungültig") end
  if d.layers ~= nil and type(d.layers) ~= "table" then fail("layers muss eine Liste sein") end
  for i, ly in ipairs(d.layers or {}) do
    if type(ly) ~= "table" or type(ly.type) ~= "string" then fail("layers[" .. i .. "] braucht type") end
    if ly.data ~= nil and type(ly.data) ~= "string" then fail("layers[" .. i .. "].data muss RLE-Text sein") end
    if ly.name ~= nil and type(ly.name) ~= "string" then fail("layers[" .. i .. "].name muss Text sein") end
  end
  for _, key in ipairs({ "entities", "regions", "paths" }) do
    local l = d[key]
    if l ~= nil then
      if type(l) ~= "table" then fail(key .. " muss eine Liste sein") end
      for i, o in ipairs(l) do
        if type(o) ~= "table" or (o.id ~= nil and type(o.id) ~= "string" and mtype(o.id) ~= "integer") then fail(key .. "[" .. i .. "] ungültig") end
        if key ~= "paths" and (type(o.type) ~= "string" or not isnum(o.x) or not isnum(o.y)) then
          fail(key .. "[" .. i .. "] braucht type, x, y")
        end
        if o.props ~= nil and type(o.props) ~= "table" then fail(key .. "[" .. i .. "].props muss eine Tabelle sein") end
      end
    end
  end
  if d.spawn ~= nil and (type(d.spawn) ~= "table" or not isnum(d.spawn.x) or not isnum(d.spawn.y)) then fail("spawn = {x, y} ungültig") end
end

local checked = {}

-- Namen aller gepackten Levels (Reihenfolge aus game.json)
function level.list()
  local idx = lindex()
  local out = {}
  if idx and type(idx.levels) == "table" then
    for _, n in ipairs(idx.levels) do if type(n) == "string" then out[#out + 1] = n end end
  end
  -- A freshly synced level can predate the packed index. Never silently start the first story level.
  local requested = ARGS.level
  if type(requested) == "string" and requested ~= "" then
    local found = false
    for _, name in ipairs(out) do if name == requested then found = true; break end end
    if not found then out[#out + 1] = requested end
  end
  return out
end

-- Level aus --arg level=<name>, sonst def, sonst das erste Level
function level.current(def)
  local a = ARGS.level
  if type(a) == "string" and a ~= "" then return a end
  if def then return def end
  local idx = lindex()
  return idx and type(idx.default) == "string" and idx.default ~= "" and idx.default or level.list()[1]
end

-- Tabelle des Levels (frische Kopie; das Spiel darf sie ändern). Fehlt/ungültig -> Lua-Fehler mit Grund.
function level.load(name)
  name = name or level.current()
  if type(name) ~= "string" then error("level.load: kein Level (Name fehlt, keine Levels gepackt?)", 2) end
  local d, err = ldata(name)
  if not d then
    err = tostring(err or "unbekannter Fehler")
    error("level '" .. name .. "': " .. (err:find("fehlt$") and err .. " – Levels mit 'python dg.py pack <spiel>' erzeugen" or err), 2)
  end
  if not checked[name] then check_level(name, d); checked[name] = true end
  local lv = copy(d)
  lv.name = name
  return lv
end

local tcache = setmetatable({}, { __mode = "k" })

-- Dekodierte Rasterebene -> Liste (t[y * w + x + 1]) bzw. mit mode = "bytes" ein String (1 Byte/Zelle, für
-- gfx.tilemap/ray.map), dazu w, h. Wird pro geladener Level-Tabelle einmal dekodiert.
function level.tiles(lv, name, mode)
  if type(lv) ~= "table" or type(lv.size) ~= "table" then error("level.tiles: Level-Tabelle erwartet (level.load)", 2) end
  name = name or "main"
  local ly
  for _, l in ipairs(lv.layers or {}) do if l.name == name then ly = l; break end end
  if not ly then for _, l in ipairs(lv.layers or {}) do if l.type == name and l.data then ly = l; break end end end
  if not ly or type(ly.data) ~= "string" then error("level.tiles: Ebene '" .. tostring(name) .. "' fehlt", 2) end
  local w, h = lv.size.w, lv.size.h
  local n = w * h
  if ly.type == "voxels" then n = (ly.w or 0) * (ly.h or 0) * (ly.d or 0) end
  local per = tcache[lv]
  if not per then per = {}; tcache[lv] = per end
  local key = name .. (mode == "bytes" and "#b" or "")
  local v = per[key]
  if v == nil then
    local ok, res = pcall(rle, ly.data, n, mode == "bytes" and "bytes" or nil)
    if not ok then error("level '" .. tostring(lv.name) .. "', Ebene '" .. name .. "': " .. tostring(res), 2) end
    v = res
    per[key] = v
  end
  return v, w, h
end

-- Wert an Zelle (x, y), 0-basiert; außerhalb -> outside (Standard nil)
function level.at(t, w, h, x, y, outside)
  if x < 0 or y < 0 or x >= w or y >= h then return outside end
  return t[y * w + x + 1]
end

-- Entities eines Typs (auch Untertypen: "item.key" findet "item.key.pink"); ohne Typ alle
function level.find(lv, t)
  local out = {}
  for _, e in ipairs(lv.entities or {}) do
    if not t or e.type == t or e.type:sub(1, #t + 1) == t .. "." then out[#out + 1] = e end
  end
  return out
end

-- Test-Argumente (Vertrag §5): level=, theme=, start=x,y, autoplay=1, god=1
local function parse_start(s)
  if type(s) ~= "string" then return nil end
  local x, y = s:match("^%s*(%-?[%d%.]+)%s*,%s*(%-?[%d%.]+)%s*$")
  x, y = tonumber(x), tonumber(y)
  if x and y then return { x = x, y = y } end
  return nil
end
level.args = {
  level = ARGS.level, theme = ARGS.theme, start = parse_start(ARGS.start),
  autoplay = ARGS.autoplay == "1" or ARGS.autoplay == "true", god = ARGS.god == "1" or ARGS.god == "true",
}

-- Autotile-Rolle aus den Nachbarn gleicher Art (oben außerhalb = frei, sonst außerhalb = verbunden)
local ROLE = {}
do
  local function role(up, dn, lf, rt)
    if not up then
      if not dn then
        if lf and rt then return "platform_mid" elseif rt then return "platform_left" elseif lf then return "platform_right" end
        return "block"
      end
      if lf and rt then return "top" elseif rt then return "top_left" elseif lf then return "top_right" end
      return "pillar_top"
    end
    if not dn then
      if lf and rt then return "bottom" elseif rt then return "bottom_left" elseif lf then return "bottom_right" end
      return "pillar_bottom"
    end
    if lf and rt then return "mid" elseif rt then return "left" elseif lf then return "right" end
    return "pillar"
  end
  for m = 0, 15 do ROLE[m] = role(m & 1 ~= 0, m & 2 ~= 0, m & 4 ~= 0, m & 8 ~= 0) end
end

-- Eingaben für gfx.tilemap aus einer Kachelliste: spec[wert] = "slot" oder {slot = "…", autotile = true}.
-- -> map (1 Byte/Zelle), names (Bildliste). Werte ohne Slot/ohne Theme-Eintrag bleiben leer (0).
function level.tilemap(t, w, h, spec)
  local names, index, bytes = {}, {}, {}
  local function id(img)
    if not img then return 0 end
    local i = index[img]
    if not i then
      i = #names + 1
      if i > 255 then error("level.tilemap: mehr als 255 Kachelbilder", 3) end
      names[i], index[img] = img, i
    end
    return i
  end
  local res = {}
  for v, s in pairs(spec) do
    local slot = type(s) == "table" and s.slot or s
    local e = theme.info(slot)
    if e then
      res[v] = { e = e, auto = type(s) == "table" and s.autotile and e.tiles ~= nil, plain = id(e.image) }
    end
  end
  local n = w * h
  for i = 1, n do
    local v = t[i]
    local r = res[v]
    local b = 0
    if r then
      if r.auto then
        local x, y = (i - 1) % w, (i - 1) // w
        local m = 0
        if y > 0 and t[i - w] == v then m = m | 1 end
        if y == h - 1 or t[i + w] == v then m = m | 2 end
        if x == 0 or t[i - 1] == v then m = m | 4 end
        if x == w - 1 or t[i + 1] == v then m = m | 8 end
        b = id(r.e.tiles[ROLE[m]] or r.e.image)
      else
        b = r.plain
      end
    end
    bytes[i] = char(b)
  end
  return concat(bytes), names
end

-- --- theme -----------------------------------------------------------------------------------------------------
local TD -- art/_theme.lua (false = keins)
local function td()
  if TD == nil then
    local d, err = tdata()
    if not d and err and not tostring(err):find("fehlt$") then log("theme: " .. tostring(err)) end
    TD = (type(d) == "table" and type(d.themes) == "table") and d or false
  end
  return TD or nil
end

local current -- aktive Theme-ID (false = keins)
function theme.current()
  if current == nil then
    local d = td()
    current = false
    if d then
      local want = ARGS.theme
      if type(want) == "string" and d.themes[want] then current = want
      else
        if type(want) == "string" and want ~= "" then
          log("theme '" .. want .. "' ist nicht gepackt (python dg.py pack <spiel> --all-themes) – nutze '" .. tostring(d.default) .. "'")
        end
        if d.themes[d.default] then current = d.default
        elseif type(d.order) == "table" and d.order[1] then current = d.order[1] end
      end
    end
  end
  return current or nil
end

-- Theme zur Laufzeit wechseln (z. B. Editor-Vorschau) -> true, wenn gepackt
function theme.set(id)
  local d = td()
  if d and type(id) == "string" and d.themes[id] then current = id; return true end
  return false
end

function theme.list()
  local d, out = td(), {}
  if d and type(d.order) == "table" then for i, id in ipairs(d.order) do out[i] = id end end
  return out
end

local function parent(s)  -- item.key.pink -> item.key -> item
  return s:match("^(.+)%.[^%.]+$")
end

-- Eintrag eines Slots: aktives Theme (mit Elternslot-Rückfall), sonst das Standard-Theme des Spiels
-- (unvollständige Themes gestalten so nur um, was sie haben).
local function lookup(slots, slot)
  local s = slot
  while s do
    local e = slots[s]
    if e then return e end
    s = parent(s)
  end
  return nil
end

local function entry(slot)
  if type(slot) ~= "string" then return nil end
  local d, id = td(), theme.current()
  if not d or not id then return nil end
  local e = lookup(d.themes[id].slots or {}, slot)
  if not e and d.default ~= id and d.themes[d.default] then e = lookup(d.themes[d.default].slots or {}, slot) end
  return e
end

-- Name für gfx.spr (sprite/tileset) bzw. anim.new (anim) – mit Rückfall auf den Elternslot (item.key.pink -> item.key)
function theme.slot(name) local e = entry(name); return e and e.name or nil end
-- Immer ein Bildname für gfx.spr (bei Animationen das erste Bild des Standard-Clips)
function theme.image(name) local e = entry(name); return e and e.image or nil end
function theme.has(name) return entry(name) ~= nil end
-- Kopie des Eintrags: {type = "sprite|anim|tileset", name, image, w, h, tiles = {rolle = bild}, clips = {clip = frames}}
function theme.info(name) local e = entry(name); return e and copy(e) or nil end
-- Kachelbild einer Rolle (Tileset-Slots), sonst das Bild des Slots
function theme.tile(name, role)
  local e = entry(name)
  if not e then return nil end
  return (e.tiles and e.tiles[role]) or e.image
end

-- Farbe 0xRRGGBB des aktiven Themes (sonst def)
function theme.color(name, def)
  local d, id = td(), theme.current()
  local c = d and id and d.themes[id].colors and d.themes[id].colors[name]
  if mtype(c) ~= "integer" and d and d.themes[d.default] and d.themes[d.default].colors then c = d.themes[d.default].colors[name] end
  if mtype(c) == "integer" then return c end
  return def
end

function theme.music() local d, id = td(), theme.current(); return d and id and copy(d.themes[id].music) or {} end
function theme.title() local d, id = td(), theme.current(); return d and id and copy(d.themes[id].title) or nil end

-- Raycaster: Wert -> Bildname (für ray.textures), aus kinds/raycaster.json "textures"
function theme.textures()
  local d, id = td(), theme.current()
  local out = {}
  if d and id and type(d.themes[id].textures) == "table" then for k, v in pairs(d.themes[id].textures) do out[k] = v end end
  return out
end

-- Bilder eines Clips (für Spiele, die selbst takten): theme.frames(slot, "walk", "idle") -> {bild, …}, ticks
-- Der erste vorhandene der angegebenen Clips gewinnt, sonst der Standard-Clip. Einzelbilder: {bild}, 1.
function theme.frames(name, ...)
  local e = entry(name)
  if not e then return nil end
  if e.type ~= "anim" or not adata then return { e.image }, 1 end
  local a = adata(e.name)
  if not a or type(a.clips) ~= "table" then return { e.image }, 1 end
  local c
  for i = 1, select("#", ...) do
    local want = select(i, ...)
    if want and a.clips[want] then c = a.clips[want]; break end
  end
  c = c or a.clips[a.default_clip or e.default or "idle"]
  if not c then for _, x in pairs(a.clips) do c = x; break end end
  local out = {}
  for i, fi in ipairs(c.frames or {}) do
    local f = a.frames[fi + 1]
    out[i] = f and f.image or e.image
  end
  if #out == 0 then out[1] = e.image end
  local t = c.ticks
  if type(t) == "table" then t = t[1] end
  return out, (mtype(t) == "integer" and t > 0) and t or 6
end
