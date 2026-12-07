-- dg.lib("dialog") – Textbox mit Porträt, Schreibmaschine, Auswahl, Sprachpaketen (i18n) und Hasen-„Blip“-Stimme.
-- @version 1
--
-- Daten statt Code: ein Gespräch ist eine Liste von Seiten (Lua-Tabelle oder aus Level-JSON "dialogs"), z. B.
--   { {who = "oma", text = "dlg.oma.hello"},                         -- i18n-Schlüssel (Spiel-Namensraum) …
--     {who = "fili", text = {de = "HALLO!", en = "HELLO!"}},          -- … oder Text direkt (Editor)
--     {who = "oma", text = "dlg.oma.ask", choices = { {text = "dlg.yes", go = "ja"}, {text = "dlg.no", go = "nein"} }},
--     {label = "ja", who = "oma", text = "dlg.oma.yes", give = "cookie", set = "got_cookie", ["end"] = true},
--     {label = "nein", who = "oma", text = "dlg.oma.no"} }
-- Seitenfelder: who, text, params ({name = …} für "{name}"), choices ({text, go | value}), label, go (Sprung danach),
--   ["end"] = true, ["if"] = "flag" | "!flag" (Seite nur wenn), set/clear = "flag" | {…}, give = "id" | {id, n},
--   call = "name" (Spiel-Haken), sfx = "name", shake = true.
--
--   local DL = dg.lib("dialog", 1)
--   local box = DL.new{ speakers = { oma = { name = "name.oma", portrait = "pt_oma", voice = 1.25 } },
--                       flags = SAVE.flags, on = function(kind, value, page) … end }   -- give/call/sfx an das Spiel
--   box:open(pages) ; if box:active() then box:update() end ; box:draw(t)
-- Tasten: A weiter (bzw. Text sofort ganz), B hält = schnell, Auswahl mit hoch/runter + A (B = letzte Wahl, wenn cancel).
-- Vertrag: Versionen nur additiv (neue Funktionen); Verhalten bestehender Funktionen bleibt (Replays, Golden Frames).

local DL = { version = 1 }
local floor, max, min = math.floor, math.max, math.min

local function sbtn(n) local ok, v = pcall(btn, n); return ok and v end
local function sbtnp(n) local ok, v = pcall(btnp, n); return ok and v end
DL.btn, DL.btnp = sbtn, sbtnp

-- Text auflösen: i18n-Schlüssel, {de=, en=, …} oder fertiger Text; {name}-Platzhalter aus params
function DL.text(v, params)
  if v == nil then return "" end
  if type(v) == "table" then
    local s = v[i18n and i18n.code or "en"] or v.en or v.de
    if not s then for _, x in pairs(v) do if type(x) == "string" then s = x; break end end end
    v = s or ""
    if params then v = v:gsub("{(%w+)}", function(k) return params[k] ~= nil and tostring(params[k]) or "{" .. k .. "}" end) end
    return v
  end
  v = tostring(v)
  if i18n and i18n.has and v:find("^[%w_]+%.[%w_.]+$") and i18n.has(v) then return i18n.t(v, params) end
  if params then v = v:gsub("{(%w+)}", function(k) return params[k] ~= nil and tostring(params[k]) or "{" .. k .. "}" end) end
  return v
end

local function count_glyphs(s)
  local n = 0
  for _ in s:gmatch("[^\128-\191]") do n = n + 1 end
  return n
end

-- Kasten im Daybun-Stil: weiß gefüllt, dunkler Rand, rosa Innenlinie, runde Ecken (Pixel)
function DL.box(x, y, w, h, o)
  o = o or {}
  local fill, ink, rim = o.fill or 0xfff8fc, o.ink or 0x2a1030, o.rim or 0xff8fcf
  gfx.rect(x + 2, y, w - 4, h, ink)
  gfx.rect(x, y + 2, w, h - 4, ink)
  gfx.rect(x + 1, y + 1, w - 2, h - 2, ink)
  gfx.rect(x + 2, y + 2, w - 4, h - 4, rim)
  gfx.rect(x + 3, y + 3, w - 6, h - 6, fill)
  if o.shade ~= false then gfx.rect(x + 3, y + h - 5, w - 6, 2, o.shade_c or 0xf0dcf0) end
end

-- kleines Dreieck (Weiter-Pfeil / Auswahlzeiger)
function DL.arrow(x, y, dir, c)
  c = c or 0xff3d9a
  if dir == "right" then gfx.poly({ x, y, x + 4, y + 4, x, y + 8 }, c)
  else gfx.poly({ x, y, x + 8, y, x + 4, y + 4 }, c) end
end

local Box = {}
Box.__index = Box

-- DL.new{speakers, flags, on, dialogs = {name = seiten}, x, y, w, h, scale = 2, speed = 1, blip = true,
--   auto = ticks (Seite ohne Auswahl blättert nach so vielen Ticks selbst weiter; auch je Seite: page.auto)}
function DL.new(o)
  o = o or {}
  local b = setmetatable({
    speakers = o.speakers or {}, flags = o.flags or {}, on = o.on, lib = o.dialogs or {},
    x = o.x or 4, y = o.y or 166, w = o.w or 312, h = o.h or 70, scale = o.scale or 2, speed = o.speed or 1,
    line_gap = o.line_gap or 0, paginate = o.paginate == true,
    blip = o.blip ~= false, vol = o.vol or 0.07, params = o.params or {}, auto = o.auto,
    pages = nil, i = 0, t = 0, shown = 0, n = 0, sel = 1, done_t = 0, last = nil, opened_t = 0, result = nil,
  }, Box)
  return b
end

-- Opt-in pagination uses exactly the same geometry as draw. Actions run once per story page.
function Box:_paginate(text, sp)
  if not self.paginate then return { text } end
  local width = self.w - 22
  if sp.portrait then local pw = gfx.size(sp.portrait); width = self.w - pw - 28 end
  local opts = { scale = self.scale, min = self.scale, max = self.scale, outline = false,
    shadow = 0xe8c8e8, shadow_dx = 0, shadow_dy = 1, line_gap = self.line_gap, ellipsis = false }
  local pages, current = {}, ''
  local function fits(s) return ui.fit(s, width, self.h - 20, opts).ok end
  for word in text:gmatch('%S+') do
    local candidate = current == '' and word or current .. ' ' .. word
    if fits(candidate) then current = candidate
    else
      if current ~= '' then pages[#pages + 1] = current; current = '' end
      if fits(word) then current = word
      else
        for glyph in word:gmatch('[%z\1-\127\194-\244][\128-\191]*') do
          if current ~= '' and not fits(current .. glyph) then pages[#pages + 1] = current; current = '' end
          current = current .. glyph
        end
      end
    end
  end
  if current ~= '' or #pages == 0 then pages[#pages + 1] = current end
  return pages
end

function Box:active() return self.pages ~= nil end

local function cond(flags, c)
  if c == nil then return true end
  if type(c) == "table" then for _, x in ipairs(c) do if not cond(flags, x) then return false end end return true end
  local neg = c:sub(1, 1) == "!"
  local v = flags[neg and c:sub(2) or c]
  if neg then return not v end
  return v and true or false
end
DL.cond = cond

function Box:_find(label)
  for k, p in ipairs(self.pages) do if p.label == label then return k end end
end

-- Seite k betreten (Bedingungen überspringen, Aktionen ausführen)
function Box:_enter(k)
  local guard = 0
  while self.pages[k] and not cond(self.flags, self.pages[k]["if"]) do
    local p = self.pages[k]
    k = p.go_else and self:_find(p.go_else) or k + 1
    guard = guard + 1
    if guard > 64 then break end
  end
  local p = self.pages[k]
  if not p then self:close(); return end
  self.i, self.t, self.sel, self.done_t, self.shown = k, 0, 1, 0, 0
  self.chunks, self.chunk = nil, nil
  local function flags_do(v, on)
    if type(v) == "string" then self.flags[v] = on or nil
    elseif type(v) == "table" then for _, f in ipairs(v) do self.flags[f] = on or nil end end
  end
  flags_do(p.set, true)
  flags_do(p.clear, false)
  if self.on then
    if p.give then self.on("give", p.give, p) end
    if p.call then self.on("call", p.call, p) end
    if p.sfx then self.on("sfx", p.sfx, p) end
  end
  if p.text == nil and not p.choices then   -- reine Aktionsseite
    return self:_next()
  end
  local sp = self.speakers[p.who or ""] or {}
  self.chunks = self:_paginate(DL.text(p.text, p.params or self.params), sp)
  self.chunk = 1
  self.text = self.chunks[1]
  self.n = count_glyphs(self.text)
  self.voice = sp.voice or 1
  self.shake = p.shake and 12 or 0
end

-- Gespräch öffnen: Liste von Seiten oder Name aus o.dialogs (DL.new) -> true
function Box:open(pages, params)
  if type(pages) == "string" then pages = self.lib[pages] end
  if type(pages) ~= "table" or #pages == 0 then return false end
  if type(pages[1]) == "string" then   -- Kurzform: {"schlüssel1", "schlüssel2"}
    local p2 = {}
    for k, s in ipairs(pages) do p2[k] = { text = s } end
    pages = p2
  end
  self.pages, self.params, self.result, self.opened_t = pages, params or self.params, nil, 0
  self:_enter(1)
  return self.pages ~= nil
end

function Box:close()
  self.pages = nil
  if self.on then self.on("close", self.result) end
end

function Box:_next(choice)
  if self.chunk and self.chunks and self.chunk < #self.chunks then
    self.chunk = self.chunk + 1
    self.text = self.chunks[self.chunk]
    self.n, self.t, self.shown, self.done_t = count_glyphs(self.text), 0, 0, 0
    return
  end
  local p = self.pages[self.i]
  local go = (choice and choice.go) or p.go
  if choice then
    self.result = choice.value ~= nil and choice.value or (choice.go or self.sel)
    if choice.set then self.flags[choice.set] = true end
    if self.on and choice.call then self.on("call", choice.call, p) end
  end
  if p["end"] and not go then self:close(); return end
  if go then
    local k = self:_find(go)
    if k then self:_enter(k) else self:close() end
    return
  end
  self:_enter(self.i + 1)
end

local function blip(self, k)
  local g = self.text:sub(k, k)
  if g == " " or g == "" then return end
  local base = 620 * self.voice
  local f = base * (1 + ((g:byte() or 65) % 7) * 0.035)
  sfx.play{ wave = "square", duty = 0.25, freq = f, freq2 = f * 0.82, dur = 0.035, attack = 0.002, release = 0.03,
            vol = self.vol, lowpass = 0.5 }
end

-- -> nil (läuft) | "closed" (in diesem Tick geschlossen)
function Box:update()
  if not self.pages then return nil end
  self.opened_t = self.opened_t + 1
  local p = self.pages[self.i]
  if not p then self:close(); return "closed" end
  local fast = sbtn("b") and 3 or 1
  local before = self.shown
  if self.shown < self.n then
    self.t = self.t + self.speed * fast
    self.shown = min(self.n, floor(self.t))
    if self.blip and self.shown > before then
      -- ein Blip je 2 Zeichen (bei Eile je 4)
      for k = before + 1, self.shown do if k % (fast > 1 and 4 or 2) == 1 then blip(self, k); break end end
    end
    if sbtnp("a") and self.opened_t > 2 then self.shown, self.t = self.n, self.n end
    if self.shake > 0 then self.shake = self.shake - 1 end
    return nil
  end
  self.done_t = self.done_t + 1
  if p.choices and (not self.chunks or self.chunk == #self.chunks) then
    local nc = #p.choices
    if sbtnp("up") then self.sel = (self.sel - 2) % nc + 1; sfx.play{ wave = "tri", freq = 880, dur = 0.03, vol = 0.12 } end
    if sbtnp("down") then self.sel = self.sel % nc + 1; sfx.play{ wave = "tri", freq = 880, dur = 0.03, vol = 0.12 } end
    if sbtnp("a") and self.done_t > 4 then
      sfx.play{ wave = "square", duty = 0.5, freq = 1040, freq2 = 1560, dur = 0.06, vol = 0.1 }
      self:_next(p.choices[self.sel])
    elseif sbtnp("b") and p.cancel ~= false and self.done_t > 4 then
      self.sel = nc
      self:_next(p.choices[nc])
    end
  elseif ((sbtnp("a") or (sbtnp("b") and self.done_t > 6)) and self.done_t > 3)
      or ((p.auto or self.auto) and self.done_t >= (p.auto or self.auto)) then
    sfx.play{ wave = "tri", freq = 1320, freq2 = 990, dur = 0.04, vol = 0.1 }
    self:_next()
  end
  if not self.pages then return "closed" end
  return nil
end

-- Zeichnen (t = Tick für Blinken). o.no_portrait = true blendet Porträts aus.
function Box:draw(t, o)
  if not self.pages then return end
  local p = self.pages[self.i]
  if not p then return end
  t = t or 0
  local sp = self.speakers[p.who or ""] or {}
  local x, y, w, h = self.x, self.y, self.w, self.h
  if self.shake and self.shake > 0 then x = x + ((self.shake % 4 < 2) and 1 or -1) end
  -- Einblenden: Kasten wächst in 6 Ticks
  local k = min(1, self.opened_t / 6)
  if k < 1 then
    local hh = max(6, floor(h * k))
    DL.box(x, y + (h - hh) // 2, w, hh)
    return
  end
  DL.box(x, y, w, h)
  local tx = x + 10
  local por = sp.portrait and not (o and o.no_portrait)
  if por then
    local pw, ph = gfx.size(sp.portrait)
    local px, py = x + 8, y + (h - ph) // 2
    gfx.rect(px - 1, py - 1, pw + 2, ph + 2, sp.color or 0xffd6ef)
    -- kleines Wippen beim Sprechen
    local bob = (self.shown < self.n and (self.t // 4) % 2 == 1) and 1 or 0
    gfx.spr(sp.portrait, px, py - bob)
    tx = px + pw + 8
  end
  -- Namensschild
  if sp.name then
    local nm = DL.text(sp.name)
    local mw = ui.measure(nm, 1, { outline = 0x2a1030 }).w + 10
    local nx, ny = x + 10, y - 11
    gfx.rect(nx + 1, ny, mw - 2, 14, 0x2a1030)
    gfx.rect(nx, ny + 1, mw, 12, 0x2a1030)
    gfx.rect(nx + 1, ny + 1, mw - 2, 12, sp.color or 0xff3d9a)
    gfx.rect(nx + 2, ny + 2, mw - 4, 1, 0xffffff, 90)
    ui.text(nm, nx + 2, ny + 1, mw - 4, 12, { align = "center", valign = "middle", scale = 1, color = 0xffffff, outline = 0x2a1030 })
  end
  -- Text (Schreibmaschine über ui.text reveal)
  local tw, th = x + w - 12 - tx, h - (self.paginate and 20 or 16)
  ui.text(self.text, tx, y + 8, tw, th, { scale = self.scale, min = self.paginate and self.scale or 1, line_gap = self.line_gap, color = 0x2a1030, outline = false, shadow = 0xe8c8e8,
                                          shadow_dx = 0, shadow_dy = 1, anim = "reveal", t = self.shown, speed = 1 })
  if self.shown >= self.n then
    if p.choices and (not self.chunks or self.chunk == #self.chunks) then
      -- Auswahl rechts über dem Kasten
      local labels, cw = {}, 0
      for i2, c in ipairs(p.choices) do labels[i2] = DL.text(c.text, p.params or self.params); cw = max(cw, ui.measure(labels[i2], 1).w) end
      local bw, bh = cw + 26, #labels * 13 + 10
      local bx, by = x + w - bw, y - bh - 2
      DL.box(bx, by, bw, bh)
      for i2, s in ipairs(labels) do
        local ly = by + 6 + (i2 - 1) * 13
        if i2 == self.sel then DL.arrow(bx + 7 + ((t // 8) % 2), ly + 1, "right") end
        ui.text(s, bx + 15, ly, cw + 4, 10, { scale = 1, color = i2 == self.sel and 0xff3d9a or 0x2a1030, outline = false, shadow = false })
      end
    elseif (t // 10) % 2 == 0 then
      DL.arrow(x + w - 16, y + h - 12, "down")
    end
  end
end

-- Kurzer Hinweis oben (Gebietsname, „Truhe geöffnet“): DL.toast(text, t, dauer) im draw aufrufen
function DL.banner(text, t, dur, y)
  dur = dur or 120
  if t < 0 or t > dur then return end
  local a = t < 10 and t / 10 or (t > dur - 15 and (dur - t) / 15 or 1)
  local wdt = ui.measure(text, 2).w + 24
  local bx, by = 160 - wdt // 2, (y or 20) - floor((1 - a) * 20)
  DL.box(bx, by, wdt, 24, { fill = 0x2c3fd6, rim = 0xffe23a, ink = 0x1a0f24, shade = false })
  ui.text(text, bx + 4, by + 5, wdt - 8, 16, { align = "center", scale = 2, color = 0xffffff, outline = 0x1a0f24 })
end

return DL
