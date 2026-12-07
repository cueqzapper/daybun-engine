-- dgcore – Sprachen: alle sichtbaren Texte kommen aus Sprachpaketen statt aus dem Spielcode.
-- Quelle: i18n/<code>.json im Repo (eine Datei pro Sprache, alle Spiele). Daraus erzeugt
-- "python tools/i18n/i18n.py build" pro Spiel games/<id>/lang/<code>.lua mit genau den Texten
-- dieses Spiels (Namensraum <id>.*), den gemeinsamen (common.*) und den Glyphen, die die
-- eingebaute 5×7-Schrift nicht hat (Japanisch, Chinesisch, Koreanisch).
-- Eingebettet als dg_i18n_lua.h – nach Änderungen: python engine/tests/i18n/run.py --embed
--
--   local T = i18n.t
--   T"hud.score"                      -> "<id>.hud.score", sonst "hud.score" (z. B. "common.pause")
--   T("hud.lap", {n = 2, total = 3})  -> "{n}/{total}" ersetzt; Pluralformen wählen nach n
--   i18n.list("idle"), i18n.pick("idle")   Listen (Sprüche, Wochentage)
--   i18n.num(12345)                   -> "12,345" / "12.345" / "12 345" je nach Sprache
--   i18n.code, i18n.locales, i18n.name(code), i18n.set(code)
--
-- Sprache: --arg lang=xx (Test) > dg.syslang (in der Shell gewählt) > dg.deflang (Website/Gerät) > en.
-- Fehlt ein Text in der Sprache, gilt Englisch, dann Deutsch, dann der Schlüssel selbst (einmal im Log).

local data = i18n.data
local gfx = gfx
local floor, tostring, type = math.floor, tostring, type
local ARGS = (dg and dg.args) or {}
local ID = (dg and dg.id) or ""
local FALLBACKS = { "en", "de" }

local PLURAL = {
  one = function(n) return n == 1 and "one" or "other" end,                  -- en de it es sv fi tr
  zero_one = function(n) return (n == 0 or n == 1) and "one" or "other" end, -- fr, pt-BR
  other = function() return "other" end,                                     -- ja zh ko
}

local cur = { code = "", s = {}, plural = PLURAL.one, group = ",", group_min = 1, decimal = "." }
local packs = {}   -- code -> Paket (oder false)
local warned = {}

local function pack_of(code)
  if type(code) ~= "string" or code == "" then return nil end
  local p = packs[code]
  if p == nil then
    local t, err = data(code)
    if not t and err and not err:find("fehlt", 1, true) then print("i18n: " .. err) end
    p = (type(t) == "table" and type(t.s) == "table") and t or false
    packs[code] = p
  end
  return p or nil
end

local function raw(p, key)
  if not p then return nil end
  local s = p.s
  local v = s[ID .. "." .. key]
  if v == nil then v = s[key] end
  return v
end

local function lookup(key)
  local v = raw(cur.pack, key)
  if v ~= nil then return v end
  for _, code in ipairs(FALLBACKS) do
    if code ~= cur.code then
      v = raw(pack_of(code), key)
      if v ~= nil then return v end
    end
  end
  if not warned[key] then
    warned[key] = true
    print("i18n: Text fehlt: " .. key .. " (" .. (cur.code ~= "" and cur.code or "-") .. ")")
  end
  return nil
end

local function num(n)
  if type(n) ~= "number" then return tostring(n) end
  local neg = n < 0
  if neg then n = -n end
  local int = floor(n)
  local frac = n - int
  local s = tostring(math.tointeger(int) or int)
  if #s > 3 and #s > 3 + (cur.group_min - 1) then  -- Spanisch: 1234, aber 12.345 (CLDR minimumGroupingDigits)
    local head = (#s - 1) % 3 + 1
    local out = s:sub(1, head)
    for i = head + 1, #s, 3 do out = out .. cur.group .. s:sub(i, i + 2) end
    s = out
  end
  if frac > 0 then
    local f = tostring(frac):match("^0%.(%d+)")
    if f then s = s .. (cur.decimal or ".") .. f:sub(1, 3) end
  end
  return neg and ("-" .. s) or s
end

local function fmt(s, vars)
  if type(vars) ~= "table" or not s:find("{", 1, true) then return s end
  return (s:gsub("{([%w_]+)}", function(name)
    local v = vars[name]
    if v == nil then return nil end
    if math.type(v) == "float" and v == floor(v) then v = floor(v) end
    return tostring(v)
  end))
end

local function count_of(vars)
  if type(vars) ~= "table" then return nil end
  if type(vars.n) == "number" then return vars.n end
  if type(vars.count) == "number" then return vars.count end
  return nil
end

-- T(key [, vars]) -> String. Pluraltabellen {one=, other=} wählen nach vars.n / vars.count.
local function t(key, vars)
  if type(key) ~= "string" then error("i18n.t: Schlüssel muss ein String sein", 2) end
  local v = lookup(key)
  if v == nil then return key end
  if type(v) == "table" then
    if v.other ~= nil or v.one ~= nil then
      local n = count_of(vars)
      local form = n and cur.plural(n) or "other"
      v = v[form] or v.other or v.one
    else
      v = v[1]
    end
  end
  if type(v) ~= "string" then return key end
  return fmt(v, vars)
end

-- Liste (Sprüche, Wochentage). Die Länge darf je Sprache abweichen, außer der Eintrag ist fest.
local function list(key, vars)
  local v = lookup(key)
  local out = {}
  if type(v) == "table" and v.other == nil and v.one == nil then
    for i, s in ipairs(v) do out[i] = fmt(s, vars) end
  elseif type(v) == "string" then
    out[1] = fmt(v, vars)
  end
  return out
end

-- Ein Eintrag einer Liste: i (ab 1, läuft im Kreis) oder zufällig mit math.random.
local function pick(key, i, vars)
  local l = list(key, vars)
  if #l == 0 then return key end
  if type(i) ~= "number" then i = math.random(#l) end
  return l[(floor(i) - 1) % #l + 1]
end

-- Gibt es den Text (in dieser Sprache oder im Rückfall en/de)? Ohne Logeintrag, z. B. für
-- optionale Texte eigener Level: if i18n.has(k) then s = T(k) end
local function has(key)
  if raw(cur.pack, key) ~= nil then return true end
  for _, code in ipairs(FALLBACKS) do
    if raw(pack_of(code), key) ~= nil then return true end
  end
  return false
end

local function set(code)
  local p = pack_of(code)
  if not p then return false end
  cur.pack = p
  cur.code = code
  cur.s = p.s
  cur.plural = PLURAL[p.plural] or PLURAL.one
  cur.group = type(p.group) == "string" and p.group or ","
  cur.decimal = type(p.decimal) == "string" and p.decimal or "."
  cur.group_min = math.type(p.group_min) == "integer" and p.group_min or 1
  gfx.glyphs()
  if type(p.glyphs) == "string" and p.glyphs ~= "" then gfx.glyphs(p.glyphs) end
  -- Weiche Schrift (game.json "font": "smooth"): Glyphen-Atlas der Sprache, sonst bleibt die Pixelschrift
  if gfx.font and type(p.font) == "string" then gfx.font(p.font) end
  i18n.code = code
  return true
end

local function name(code)
  local p = cur.pack or pack_of("en")
  local names = p and p.names
  return (type(names) == "table" and names[code]) or code
end

i18n.t = t
i18n.list = list
i18n.pick = pick
i18n.has = has
i18n.num = num
i18n.set = set
i18n.name = name
i18n.code = ""

do
  local want = { ARGS.lang or false, dg and dg.syslang or false, dg and dg.deflang or false, "en", "de" }
  for i = 1, #want do
    local code = want[i]
    if code and code ~= "" and set(code) then break end
  end
end

do  -- Sprachen, die das Paket kennt (Reihenfolge aus i18n/locales.json)
  local p = cur.pack
  local l = {}
  if p and type(p.locales) == "table" then
    for i, c in ipairs(p.locales) do l[i] = c end
  end
  i18n.locales = l
end
