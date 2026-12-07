-- dg.lib("items") – Inventar: Gegenstände, Truhen, Schlüssel je Gebiet, Herzen/Herzcontainer, Münzen, Item-Taste,
-- Laden (Shop) und Tasche als fertige Menüs, HUD-Herzen. Daten statt Code: Gegenstände sind eine Tabelle (z. B. aus
-- data/items.json eines Spiels).
-- @version 1
--
--   local IT = dg.lib("items", 1)
--   local inv = IT.new({ cookie = { kind = "consumable", icon = "ic_cookie", name = "item.cookie", price = 10, heal = 4, max = 9 },
--                        key = { kind = "key", icon = "ic_key", name = "item.key" }, … }, { hearts = 3 })
--   inv:add("cookie", 2); inv:take("cookie"); inv:count("cookie"); inv.coins = inv.coins + 5
--   inv:heal(2); inv:hurt(1); inv:container()           -- Leben in halben Herzen (hp, max)
--   if inv:chest_open("c3") == false then inv:open_chest("c3", { item = "key", n = 1 }) end
--   local shop = IT.shop(inv, { "cookie", "kuschelherz" }, { title = "shop.title" }); shop:update(); shop:draw(t)
--   IT.hearts(8, 6, inv.hp, inv.max)                     -- HUD
-- Gegenstand-Felder: kind = consumable|key|bosskey|tool|quest|ball|coin|heart, icon, name (i18n-Schlüssel oder {de,en}),
--   desc, price, max (Stapel), heal (halbe Herzen), area (Schlüssel gelten nur in diesem Gebiet), use (Name für das Spiel).
-- Vertrag: Versionen nur additiv (neue Funktionen); Verhalten bestehender Funktionen bleibt (Replays, Golden Frames).

local IT = { version = 1 }
local floor, max, min = math.floor, math.max, math.min

local function sbtnp(n) local ok, v = pcall(btnp, n); return ok and v end

local function txt(v, params)
  if v == nil then return "" end
  if type(v) == "table" then return v[i18n and i18n.code or "en"] or v.en or v.de or "" end
  if i18n and i18n.has and i18n.has(v) then return i18n.t(v, params) end
  return tostring(v)
end
IT.text = txt

local Inv = {}
Inv.__index = Inv

-- IT.new(defs [, {hearts = 3, coins = 0, max_coins = 999}]) -> inv
function IT.new(defs, o)
  o = o or {}
  local hearts = o.hearts or 3
  return setmetatable({ defs = defs or {}, bag = {}, keys = {}, chests = {}, flags = o.flags or {}, coins = o.coins or 0,
                        max_coins = o.max_coins or 999, hp = hearts * 2, max = hearts * 2, equip = o.equip, order = {} }, Inv)
end

function Inv:def(id) return self.defs[id] or {} end
function Inv:count(id) return self.bag[id] or 0 end
function Inv:has(id, n) return (self.bag[id] or 0) >= (n or 1) end

-- hinzufügen (Stapelgrenze def.max) -> tatsächlich hinzugefügt
function Inv:add(id, n)
  n = n or 1
  local d = self:def(id)
  if d.kind == "coin" then local before = self.coins; self.coins = min(self.max_coins, self.coins + n * (d.value or 1)); return self.coins - before end
  if d.kind == "heart" then self:container(); return 1 end
  if d.kind == "key" or d.kind == "bosskey" then
    local a = d.area or "_"
    self.keys[a] = self.keys[a] or {}
    self.keys[a][d.kind] = (self.keys[a][d.kind] or 0) + n
    return n
  end
  local have = self.bag[id] or 0
  local cap = d.max or 99
  local add = max(0, min(n, cap - have))
  if add > 0 then
    if have == 0 then self.order[#self.order + 1] = id end
    self.bag[id] = have + add
  end
  return add
end

-- wegnehmen -> true, wenn genug da war
function Inv:take(id, n)
  n = n or 1
  if (self.bag[id] or 0) < n then return false end
  self.bag[id] = self.bag[id] - n
  if self.bag[id] == 0 then
    self.bag[id] = nil
    for i, x in ipairs(self.order) do if x == id then table.remove(self.order, i); break end end
    if self.equip == id then self.equip = nil end
  end
  return true
end

-- Liste der Gegenstände in der Tasche (Reihenfolge des Erhalts), optional nur eine Art
function Inv:list(kind)
  local out = {}
  for _, id in ipairs(self.order) do
    if (self.bag[id] or 0) > 0 and (not kind or self:def(id).kind == kind) then out[#out + 1] = id end
  end
  return out
end

-- Schlüssel eines Gebiets
function Inv:keys_in(area, kind) local k = self.keys[area or "_"]; return k and k[kind or "key"] or 0 end
function Inv:use_key(area, kind)
  local k = self.keys[area or "_"]
  kind = kind or "key"
  if not k or (k[kind] or 0) <= 0 then return false end
  if kind == "key" then k[kind] = k[kind] - 1 end   -- der große Schlüssel bleibt
  return true
end

-- Münzen
function Inv:pay(n) if self.coins < n then return false end self.coins = self.coins - n; return true end

-- Leben (halbe Herzen)
function Inv:heal(n) local b = self.hp; self.hp = min(self.max, self.hp + (n or self.max)); return self.hp - b end
function Inv:hurt(n) self.hp = max(0, self.hp - (n or 1)); return self.hp <= 0 end
function Inv:container() self.max = self.max + 2; self.hp = self.max end

-- Truhen: false = zu, true = schon offen
function Inv:chest_open(id) return self.chests[id] == true end
-- öffnen: contents = {item, n} | {{item, n}, …} -> Liste {{id, n, def}} (bekommen)
function Inv:open_chest(id, contents)
  if self.chests[id] then return {} end
  self.chests[id] = true
  local got = {}
  if contents == nil then return got end
  if contents.item or contents[1] and type(contents[1]) == "string" then contents = { contents } end
  for _, c in ipairs(contents) do
    local item, n = c.item or c[1], c.n or c[2] or 1
    if item then self:add(item, n); got[#got + 1] = { id = item, n = n, def = self:def(item) } end
  end
  return got
end

-- Item-Taste: ausgerüsteter Gegenstand (Tasche) -> id oder nil
function Inv:equipped() return self.equip and (self.bag[self.equip] or 0) > 0 and self.equip or nil end

-- Verbrauchen (Heilung): -> true, wenn etwas passiert ist
function Inv:consume(id)
  local d = self:def(id)
  if not self:has(id) then return false end
  if d.heal and self.hp >= self.max then return false end
  self:take(id)
  if d.heal then self:heal(d.heal) end
  return true
end

-- Spielstand (reine Tabelle) und zurück
function Inv:state()
  local bag = {}
  for k, v in pairs(self.bag) do bag[k] = v end
  local keys = {}
  for a, k in pairs(self.keys) do keys[a] = { key = k.key, bosskey = k.bosskey } end
  local ch = {}
  for k in pairs(self.chests) do ch[#ch + 1] = k end
  table.sort(ch)
  return { bag = bag, order = { table.unpack(self.order) }, keys = keys, chests = ch, coins = self.coins, hp = self.hp, max = self.max,
           equip = self.equip }
end

function Inv:restore(s)
  if type(s) ~= "table" then return end
  self.bag, self.keys, self.chests = {}, {}, {}
  for k, v in pairs(s.bag or {}) do self.bag[k] = v end
  self.order = {}
  for _, k in ipairs(s.order or {}) do if self.bag[k] then self.order[#self.order + 1] = k end end
  for k in pairs(self.bag) do local seen = false; for _, x in ipairs(self.order) do if x == k then seen = true end end; if not seen then self.order[#self.order + 1] = k end end
  for a, k in pairs(s.keys or {}) do self.keys[a] = { key = k.key, bosskey = k.bosskey } end
  for _, k in ipairs(s.chests or {}) do self.chests[k] = true end
  self.coins, self.max = s.coins or self.coins, s.max or self.max
  self.hp = min(self.max, s.hp or self.max)
  self.equip = s.equip
end

-- --- HUD -----------------------------------------------------------------------------------------------------------
-- Herzen (halbe Herzen hp/max) mit Bildern ic_heart_full|half|empty (oder eigene icons = {full, half, empty});
-- pulse = Tick für ein kurzes Wackeln des letzten Herzens bei wenig Leben.
function IT.hearts(x, y, hp, maxhp, o)
  o = o or {}
  local full, half, empty = o.full or "ic_heart_full", o.half or "ic_heart_half", o.empty or "ic_heart_empty"
  local per_row, gap = o.row or 10, o.gap or 11
  local n = (maxhp + 1) // 2
  for i = 0, n - 1 do
    local v = hp - i * 2
    local img = v >= 2 and full or (v == 1 and half or empty)
    local dx, dy = (i % per_row) * gap, (i // per_row) * gap
    if o.t and hp <= 2 and i == (hp - 1) // 2 and (o.t // 8) % 2 == 0 then dy = dy - 1 end
    gfx.spr(img, x + dx, y + dy)
  end
end

-- Zähler mit Symbol: IT.counter("ic_coin", n, x, y [, Ziffern])
function IT.counter(icon, n, x, y, digits)
  gfx.spr(icon, x, y)
  local s = tostring(n)
  if digits then s = string.rep("0", max(0, digits - #s)) .. s end
  ui.text(s, x + 18, y + 3, 40, 12, { scale = 1, color = 0xffffff, outline = 0x2a1030 })
end

-- --- Menüs (Laden, Tasche) ----------------------------------------------------------------------------------------
local function panel(x, y, w, h)
  gfx.rect(x + 2, y, w - 4, h, 0x2a1030); gfx.rect(x, y + 2, w, h - 4, 0x2a1030); gfx.rect(x + 1, y + 1, w - 2, h - 2, 0x2a1030)
  gfx.rect(x + 2, y + 2, w - 4, h - 4, 0xff8fcf); gfx.rect(x + 3, y + 3, w - 6, h - 6, 0xfff8fc)
end
IT.panel = panel

local Menu = {}
Menu.__index = Menu

local function beep(f) sfx.play{ wave = "tri", freq = f or 880, dur = 0.03, vol = 0.12 } end

-- IT.shop(inv, liste, {title, on_buy = fn(id), money = "ic_coin"}) -> menu; menu:update() -> nil | "done"
function IT.shop(inv, list, o)
  o = o or {}
  return setmetatable({ inv = inv, list = list, o = o, sel = 1, t = 0, msg = nil, msg_t = 0, kind = "shop", top = 1 }, Menu)
end

-- IT.bag(inv, {title, filter = fn(id, def) -> bool, on_use = fn(id) -> bool}) -> menu (A benutzt, B zurück)
function IT.bag(inv, o)
  o = o or {}
  return setmetatable({ inv = inv, o = o, sel = 1, t = 0, msg = nil, msg_t = 0, kind = "bag", top = 1 }, Menu)
end

function Menu:items()
  if self.kind == "shop" then return self.list end
  local out = {}
  for _, id in ipairs(self.inv:list()) do
    if not self.o.filter or self.o.filter(id, self.inv:def(id)) then out[#out + 1] = id end
  end
  return out
end

function Menu:update()
  self.t = self.t + 1
  if self.msg_t > 0 then self.msg_t = self.msg_t - 1 end
  local items = self:items()
  local n = #items + (self.kind == "shop" and 1 or 0)   -- Laden: letzter Eintrag "Tschüss"
  if n == 0 then if sbtnp("b") or sbtnp("a") then return "done" end return nil end
  if self.sel > n then self.sel = n end
  if sbtnp("up") then self.sel = (self.sel - 2) % n + 1; beep() end
  if sbtnp("down") then self.sel = self.sel % n + 1; beep() end
  if sbtnp("b") then beep(660); return "done" end
  if sbtnp("a") and self.t > 3 then
    local id = items[self.sel]
    if not id then beep(660); return "done" end
    local d = self.inv:def(id)
    if self.kind == "shop" then
      local price = d.price or 0
      if self.inv:count(id) >= (d.max or 99) then
        self.msg, self.msg_t = "full", 60; beep(220)
      elseif self.inv:pay(price) then
        self.inv:add(id, 1)
        self.msg, self.msg_t = "bought", 50
        sfx.play{ wave = "square", duty = 0.25, freq = 1046, freq2 = 1568, dur = 0.1, vol = 0.12 }
        if self.o.on_buy then self.o.on_buy(id) end
      else
        self.msg, self.msg_t = "poor", 60
        sfx.play{ wave = "saw", freq = 180, freq2 = 120, dur = 0.15, vol = 0.1 }
      end
    else
      local ok = self.o.on_use and self.o.on_use(id) or (self.o.on_use == nil and self.inv:consume(id))
      if ok then
        sfx.play{ wave = "sine", freq = 660, freq2 = 1320, dur = 0.15, vol = 0.14 }
        if self.o.close_on_use then return "used", id end
      else
        self.msg, self.msg_t = "nope", 50; beep(220)
      end
    end
  end
  return nil
end

-- Texte: o.texts = {title, bye, bought, poor, full, nope, empty} (i18n-Schlüssel), sonst Vorgaben
local DEF = { title = "items.title", bye = "items.bye", bought = "items.bought", poor = "items.poor", full = "items.full",
              nope = "items.nope", empty = "items.empty", price = "items.price" }
local function T(self, k, p) local key = (self.o.texts or {})[k] or DEF[k]; return txt(key, p) end

function Menu:draw(t)
  local items = self:items()
  local x, y, w = 40, 26, 240
  local rows = #items + (self.kind == "shop" and 1 or 0)
  local h = 30 + max(1, rows) * 20 + 30
  panel(x, y, w, h)
  ui.text(txt(self.o.title or DEF.title), x + 8, y + 7, w - 16, 14, { align = "center", scale = 2, color = 0x2c3fd6, outline = false, shadow = 0xd8d0f0 })
  if self.kind == "shop" then IT.counter("ic_coin", self.inv.coins, x + w - 58, y + 6) end
  local ly = y + 28
  if #items == 0 and self.kind == "bag" then
    ui.text(T(self, "empty"), x + 10, ly + 4, w - 20, 12, { scale = 1, color = 0x7a6a8a, outline = false, shadow = false })
  end
  for i, id in ipairs(items) do
    local d = self.inv:def(id)
    local sel = i == self.sel
    if sel then gfx.rect(x + 6, ly - 2, w - 12, 19, 0xffe0f2) end
    if d.icon then gfx.spr(d.icon, x + 10, ly) end
    ui.text(txt(d.name or id), x + 30, ly + 4, 120, 10, { scale = 1, color = sel and 0xff3d9a or 0x2a1030, outline = false, shadow = false })
    if self.kind == "shop" then
      gfx.spr("ic_coin", x + w - 56, ly)
      ui.text(tostring(d.price or 0), x + w - 38, ly + 4, 30, 10, { scale = 1, color = 0x2a1030, outline = false, shadow = false })
    else
      ui.text("x" .. self.inv:count(id), x + w - 38, ly + 4, 30, 10, { scale = 1, color = 0x2a1030, outline = false, shadow = false })
    end
    if sel then
      local ax = x + 1 + ((t or 0) // 8) % 2
      gfx.poly({ ax, ly + 3, ax + 4, ly + 7, ax, ly + 11 }, 0xff3d9a)
    end
    ly = ly + 20
  end
  if self.kind == "shop" then
    local sel = self.sel == #items + 1
    if sel then gfx.rect(x + 6, ly - 2, w - 12, 19, 0xffe0f2) end
    ui.text(T(self, "bye"), x + 30, ly + 4, 160, 10, { scale = 1, color = sel and 0xff3d9a or 0x2a1030, outline = false, shadow = false })
    if sel then local ax = x + 1 + ((t or 0) // 8) % 2; gfx.poly({ ax, ly + 3, ax + 4, ly + 7, ax, ly + 11 }, 0xff3d9a) end
    ly = ly + 20
  end
  -- Beschreibung / Meldung
  local id = items[self.sel]
  local line
  if self.msg_t > 0 and self.msg then line = T(self, self.msg)
  elseif id then line = txt(self.inv:def(id).desc or "") end
  if line and line ~= "" then
    ui.text(line, x + 10, y + h - 24, w - 20, 18, { scale = 1, color = 0x5a3a7a, outline = false, shadow = false })
  end
end

return IT
