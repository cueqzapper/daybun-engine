-- dg.lib("resume") – Fortsetzen: Spielstand beim Verlassen ablegen und beim nächsten Start dort weitermachen.
-- Die Engine ruft beim Verlassen (MENU, dg.quit, Fenster zu, Ausschalten, Browser-Tab weg) die globale suspend() auf.
-- Das Spiel legt dort seinen Stand als Tabelle ab und holt ihn in init() zurück:
-- @version 1
--
--   local RESUME = dg.lib("resume", 1)
--   function suspend()
--     if state == "play" then RESUME.save(3, { level = lvl, x = p.x, y = p.y, hp = p.hp }) else RESUME.clear() end
--   end
--   function init()
--     local st = RESUME.load(3)        -- Tabelle oder nil (kein Stand, andere Version, Level-Wahl/Test-Start)
--     if st then … weiter wie gespeichert … end
--   end
--
-- Die Zahl ist die Version des Stand-Formats des Spiels: ändert sich das Format, Zahl erhöhen – alte Stände werden dann
-- verworfen statt falsch gelesen (Geräte aktualisieren sich selbst). Gespeichert wird in <spiel>/resume.txt über
-- save.resume_get/save.resume_set (ein Schreibvorgang, Prüfsumme). Die Engine entscheidet, ob ein Start fortsetzt:
-- normaler Start ja; Start mit Level-Wahl (dg.args.level) frisch, legt beim Verlassen aber den neuen Stand ab;
-- Tests, Aufnahmen, Studio und Shell nie.
-- Vertrag: Versionen nur additiv (neue Funktionen); Verhalten bestehender Funktionen bleibt.

local R = { version = 1 }
local SG = dg.lib("savegame", 1)
local type, tostring, tonumber = type, tostring, tonumber

local function api(name) return save and save[name] end

-- Stand ablegen -> true | false (dieser Start darf nicht speichern / Schreibfehler)
function R.save(ver, t)
  local set = api("resume_set")
  if not set or type(t) ~= "table" then return false end
  local okb, body = pcall(SG.encode, t)
  if not okb then dg.log("resume: " .. tostring(body)) return false end
  local ok, res = pcall(set, "dgr1," .. tostring(ver or 0) .. "," .. SG.checksum(body) .. "\n" .. body)
  if not ok then dg.log("resume: " .. tostring(res)) return false end
  return res == true
end

-- Stand holen -> Tabelle | nil, grund
local function load(ver)
  local get = api("resume_get")
  if not get then return nil, "kein Speicher" end
  local ok, s = pcall(get)
  if not ok or type(s) ~= "string" then return nil, "leer" end
  local v, ck, body = s:match("^dgr1,([^,\n]*),(%d+)\n(.*)$")
  if not v then return nil, "kaputt" end
  if v ~= tostring(ver or 0) then return nil, "andere Version" end
  if SG.checksum(body) ~= tonumber(ck) then return nil, "Prüfsumme" end
  local t, err = SG.decode(body)
  if type(t) ~= "table" then return nil, err or "kaputt" end
  return t
end

function R.load(ver)
  local t, why = load(ver)
  if not t and why ~= "leer" and why ~= "kein Speicher" then dg.log("resume: Stand verworfen (" .. tostring(why) .. ")") end
  return t, why
end

-- Stand verwerfen (Titelbild, Spiel vorbei, Level geschafft und nichts Halbes offen)
function R.clear()
  local set = api("resume_set")
  if set then pcall(set, nil) end
end

-- Gibt es einen ladbaren Stand? (ohne ihn zu dekodieren)
function R.exists(ver)
  local get = api("resume_get")
  if not get then return false end
  local ok, s = pcall(get)
  return ok and type(s) == "string" and s:match("^dgr1,([^,\n]*),") == tostring(ver or 0) or false
end

return R
