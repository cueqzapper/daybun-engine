-- dg.lib("savegame") – Spielstände als Lua-Tabellen auf der save-API (save.get/save.set: Schlüssel [A-Za-z0-9_],
-- Werte ≤ 200 Zeichen ohne Zeilenumbruch). Kodiert eine Tabelle (Zahlen, Texte, Wahrheitswerte, verschachtelte Tabellen)
-- ohne load/Bytecode in einen Text, teilt ihn in Stücke und prüft beim Laden eine Prüfsumme. Mehrere Speicherplätze.
-- @version 1
--
--   local SG = dg.lib("savegame", 1)
--   SG.save("slot1", { map = "dorf", x = 12, y = 9, flags = { oma = true }, party = { … } })   -- -> true
--   local st = SG.load("slot1")          -- Tabelle oder nil (kein/defekter Stand)
--   SG.exists("slot1"); SG.erase("slot1"); SG.encode(t) / SG.decode(s) (auch ohne save, z. B. für Tests)
-- In ranked/demo/challenge ist save abgeschaltet: save liefert nil, SG.save gibt dann false zurück.
-- Vertrag: Versionen nur additiv (neue Funktionen); Verhalten bestehender Funktionen bleibt (Replays, Golden Frames).

local SG = { version = 1, CHUNK = 180, MAX_CHUNKS = 300 }
local concat, sort, type, tostring, tonumber = table.concat, table.sort, type, tostring, tonumber
local mtype = math.type

-- --- Kodieren ----------------------------------------------------------------------------------------------------
-- Format: i<ganz>;  f<komma>;  s<länge>:<bytes>  T  F  { schlüssel wert … }   (Schlüssel = Zahl oder Text)
local function enc(v, out, depth)
  local t = type(v)
  if t == "number" then
    if mtype(v) == "integer" then out[#out + 1] = "i" .. tostring(v) .. ";"
    elseif v ~= v or v == math.huge or v == -math.huge then out[#out + 1] = "i0;"
    else out[#out + 1] = "f" .. string.format("%.17g", v) .. ";" end
  elseif t == "string" then
    out[#out + 1] = "s" .. #v .. ":" .. v
  elseif t == "boolean" then
    out[#out + 1] = v and "T" or "F"
  elseif t == "table" then
    if depth > 24 then error("savegame: Tabelle zu tief verschachtelt", 3) end
    out[#out + 1] = "{"
    -- feste Reihenfolge (gleicher Stand -> gleicher Text): erst 1..n, dann übrige Schlüssel sortiert
    local n = #v
    for i = 1, n do
      local x = v[i]
      local tx = type(x)
      if tx == "number" or tx == "string" or tx == "boolean" or tx == "table" then enc(i, out, depth); enc(x, out, depth + 1) end
    end
    local keys = {}
    for k in pairs(v) do
      if not (mtype(k) == "integer" and k >= 1 and k <= n) then
        local tk = type(k)
        if tk == "string" or tk == "number" then keys[#keys + 1] = k end
      end
    end
    sort(keys, function(a, b)
      local ta, tb = type(a), type(b)
      if ta ~= tb then return ta == "number" end
      return a < b
    end)
    for _, k in ipairs(keys) do
      local x = v[k]
      local tx = type(x)
      if tx == "number" or tx == "string" or tx == "boolean" or tx == "table" then enc(k, out, depth); enc(x, out, depth + 1) end
    end
    out[#out + 1] = "}"
  end
  -- Funktionen, userdata, nil: werden ausgelassen
end

function SG.encode(v)
  local out = {}
  enc(v, out, 0)
  return concat(out)
end

-- --- Dekodieren (eigener Parser, kein load) -------------------------------------------------------------------------
function SG.decode(s)
  if type(s) ~= "string" then return nil, "kein Text" end
  local pos, len = 1, #s
  local function fail(msg) error({ msg = msg .. " an Stelle " .. pos }, 0) end
  local val
  local function num(prefix)
    local e = s:find(";", pos, true)
    if not e then fail("Zahl ohne Ende") end
    local x = tonumber(s:sub(pos, e - 1))
    if x == nil then fail("ungültige Zahl") end
    if prefix == "i" then x = math.tointeger(x) or math.floor(x) else x = x + 0.0 end   -- "f3;" bleibt Kommazahl 3.0
    pos = e + 1
    return x
  end
  val = function(depth)
    if depth > 26 then fail("zu tief") end
    local c = s:sub(pos, pos)
    pos = pos + 1
    if c == "i" or c == "f" then return num(c)
    elseif c == "s" then
      local e = s:find(":", pos, true)
      if not e then fail("Text ohne Länge") end
      local n = tonumber(s:sub(pos, e - 1))
      if not n or n < 0 or e + n > len then fail("Textlänge") end
      local str = s:sub(e + 1, e + n)
      pos = e + n + 1
      return str
    elseif c == "T" then return true
    elseif c == "F" then return false
    elseif c == "{" then
      local t = {}
      while true do
        if pos > len then fail("Tabelle ohne Ende") end
        if s:sub(pos, pos) == "}" then pos = pos + 1; return t end
        local k = val(depth + 1)
        if type(k) ~= "number" and type(k) ~= "string" then fail("ungültiger Schlüssel") end
        t[k] = val(depth + 1)
      end
    end
    fail("unerwartetes Zeichen '" .. c .. "'")
  end
  local ok, res = pcall(val, 0)
  if not ok then return nil, type(res) == "table" and res.msg or tostring(res) end
  if pos <= len then return nil, "Rest nach dem Ende" end
  return res
end

-- Zeilenumbrüche/NUL/Backslash für die save-Datei maskieren
local function esc(s) return (s:gsub("[\\\n\r\0]", { ["\\"] = "\\\\", ["\n"] = "\\n", ["\r"] = "\\r", ["\0"] = "\\0" })) end
local function unesc(s) return (s:gsub("\\(.)", { ["\\"] = "\\", n = "\n", r = "\r", ["0"] = "\0" })) end
SG.escape, SG.unescape = esc, unesc

-- kleine Prüfsumme (Adler-32-artig, ganzzahlig, plattformgleich)
local function sum(s)
  local a, b = 1, 0
  for i = 1, #s do a = (a + s:byte(i)) % 65521; b = (b + a) % 65521 end
  return b * 65536 + a
end
SG.checksum = sum

local function key_ok(slot) return type(slot) == "string" and slot:match("^[A-Za-z0-9_]+$") and #slot <= 40 end

local function sset(k, v)
  local ok = pcall(save.set, k, v)
  return ok
end
local function sget(k)
  local ok, v = pcall(save.get, k)
  if ok then return v end
  return nil
end

-- Speichern -> true | false (save abgeschaltet, Tabelle zu groß)
function SG.save(slot, t)
  if not key_ok(slot) then error("savegame: ungültiger Platzname '" .. tostring(slot) .. "' (nur A-Z a-z 0-9 _)", 2) end
  if not save or not save.set then return false end
  local body = esc(SG.encode(t))
  local n = (#body + SG.CHUNK - 1) // SG.CHUNK
  if n > SG.MAX_CHUNKS then return false end
  for i = 0, n - 1 do
    if not sset(slot .. "_" .. i, body:sub(i * SG.CHUNK + 1, (i + 1) * SG.CHUNK)) then return false end
  end
  -- Kopf zuletzt: ein halb geschriebener Stand bleibt ungültig (Prüfsumme), der alte Kopf zeigt nie auf neue Stücke
  return sset(slot, "dgs1," .. n .. "," .. sum(body))
end

-- Laden -> Tabelle | nil, grund
function SG.load(slot)
  if not key_ok(slot) or not save or not save.get then return nil, "kein Speicher" end
  local head = sget(slot)
  if not head then return nil, "leer" end
  local n, ck = head:match("^dgs1,(%d+),(%d+)$")
  n, ck = tonumber(n), tonumber(ck)
  if not n or n > SG.MAX_CHUNKS then return nil, "leer" end
  local parts = {}
  for i = 0, n - 1 do
    local p = sget(slot .. "_" .. i)
    if not p then return nil, "Stück " .. i .. " fehlt" end
    parts[#parts + 1] = p
  end
  local body = concat(parts)
  if sum(body) ~= ck then return nil, "Prüfsumme" end
  return SG.decode(unesc(body))
end

function SG.exists(slot)
  if not key_ok(slot) or not save or not save.get then return false end
  local h = sget(slot)
  return h ~= nil and h:sub(1, 5) == "dgs1," or false
end

-- löschen (Kopf ungültig machen; Stücke bleiben liegen und werden beim nächsten Speichern überschrieben)
function SG.erase(slot)
  if not key_ok(slot) or not save or not save.set then return false end
  return sset(slot, "-")
end

return SG
