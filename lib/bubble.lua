-- dg.lib("bubble") – Comic-Sprechblasen: sprechen (rund, geschwungener Zeiger), denken (Wolke, Gedankenbläschen),
-- schreien (Zacken, Blitz-Zeiger). Die Blase sitzt über der Figur, der Zeiger folgt ihr weich, auch wenn sie läuft.
-- @version 1
--
--   local BU = dg.lib("bubble", 1)
--   local st = {}                                   -- Zustand je Zeile (Glättung, Aufploppen); neue Zeile = neue Tabelle
--   BU.draw(st, { text = "AHOI!", kind = "say" | "think" | "shout", t = ticks_seit_start,
--                 x = kopf_x, y = kopf_y,            -- Zeigerspitze (z. B. Scheitel der Figur)
--                 scale = 2, ink = 0x2a1830, reveal = true, waiting = bool,   -- waiting: Weiter-Pfeil zeigen
--                 side = 1 | -1, at_y = y })                         -- seitlich neben der Figur (Höhe at_y), Zeiger zur Seite
-- Text-Markierung (für Sprachdateien): "(…)" ganz in Klammern = denken, "!…" mit führendem Ausrufezeichen = schreien.
--   local kind, text = BU.kind_of("(HM …)")  -> "think", "HM …"
-- Vertrag: Versionen nur additiv (neue Funktionen); Verhalten bestehender Funktionen bleibt (Golden Frames).

local BU = { version = 1 }
local floor, max, min, abs, sqrt, sin, cos, pi = math.floor, math.max, math.min, math.abs, math.sqrt, math.sin, math.cos, math.pi

local PAPER, LINE, SHADOW = 0xfffaf0, 0x2a1830, 0x140c1c
local SHOUT_PAPER = 0xfff6c8
local THINK_PAPER = 0xf4f6ff

local function clamp(v, a, b) return v < a and a or (v > b and b or v) end

function BU.kind_of(s)
  if type(s) ~= "string" then return "say", s end
  local inner = s:match("^%((.*)%)$")
  if inner then return "think", inner end
  local loud = s:match("^!%s*(.+)$")
  if loud then return "shout", loud end
  return "say", s
end

-- Eckpunkte eines abgerundeten Rechtecks (für gfx.poly, max. 64 Punkte)
local function rrect(x0, y0, x1, y1, r, seg)
  local p = {}
  seg = seg or 5
  r = min(r, (x1 - x0) / 2, (y1 - y0) / 2)
  local cs = { { x1 - r, y0 + r, -pi / 2 }, { x1 - r, y1 - r, 0 }, { x0 + r, y1 - r, pi / 2 }, { x0 + r, y0 + r, pi } }
  for _, c in ipairs(cs) do
    for i = 0, seg do
      local a = c[3] + (pi / 2) * i / seg
      p[#p + 1] = c[1] + cos(a) * r; p[#p + 1] = c[2] + sin(a) * r
    end
  end
  return p
end

local function offset(p, dx, dy)
  local q = {}
  for i = 1, #p, 2 do q[i] = p[i] + dx; q[i + 1] = p[i + 1] + dy end
  return q
end

-- Polygon um den Mittelpunkt (cx, cy) um d Pixel aufblasen (Umriss für sternförmige Blasen)
local function inflate(p, cx, cy, d)
  local q = {}
  for i = 1, #p, 2 do
    local dx, dy = p[i] - cx, p[i + 1] - cy
    local l = max(1e-3, sqrt(dx * dx + dy * dy))
    q[i] = p[i] + dx / l * d; q[i + 1] = p[i + 1] + dy / l * d
  end
  return q
end

-- Skalieren um einen Punkt (Aufploppen aus der Zeigerwurzel)
local function scale_about(p, ox, oy, k)
  if k == 1 then return p end
  local q = {}
  for i = 1, #p, 2 do q[i] = ox + (p[i] - ox) * k; q[i + 1] = oy + (p[i + 1] - oy) * k end
  return q
end

-- Geschwungener Zeiger: zwei quadratische Kurven von der Basis (bx ± w) zur Spitze (tx, ty)
local function curved_tail(bx, by, tx, ty, w, bend)
  local p = {}
  local mx, my = (bx + tx) / 2 + bend, (by + ty) / 2
  local n = 7
  for i = 0, n do  -- linke Flanke hin zur Spitze
    local t = i / n
    local ax = bx - w * (1 - t)
    local x = (1 - t) ^ 2 * ax + 2 * (1 - t) * t * (mx - w * 0.35) + t * t * tx
    local y = (1 - t) ^ 2 * by + 2 * (1 - t) * t * my + t * t * ty
    p[#p + 1] = x; p[#p + 1] = y
  end
  for i = n - 1, 0, -1 do  -- rechte Flanke zurück
    local t = i / n
    local ax = bx + w * (1 - t)
    local x = (1 - t) ^ 2 * ax + 2 * (1 - t) * t * (mx + w * 0.35) + t * t * tx
    local y = (1 - t) ^ 2 * by + 2 * (1 - t) * t * my + t * t * ty
    p[#p + 1] = x; p[#p + 1] = y
  end
  return p
end

-- Zacken-Blase: Ellipse um das Text-Rechteck mit gleichmäßigen Zacken (fest gewürfelt, kein Flackern)
local function burst(x0, y0, x1, y1, seed)
  local cx, cy = (x0 + x1) / 2, (y0 + y1) / 2
  local rx = (x1 - x0) / 2 * 1.22                     -- Text-Rechteck liegt sicher in der Ellipse
  local ry = max((y1 - y0) / 2 * 1.85, rx * 0.30)
  local p, n = {}, 30
  for i = 0, n - 1 do
    local a = (i / n) * 2 * pi - pi / 2 + 0.06
    local k = ((i * 7 + seed) * 2654435761) % 1000 / 1000
    local spike = 22 + k * 12
    local d = (i % 2 == 0) and spike or 0
    local ca, sa = cos(a), sin(a)
    p[#p + 1] = cx + ca * (rx + d); p[#p + 1] = cy + sa * (ry + d * 0.8)
  end
  return p, cx, cy
end

-- Wolke: Kreise entlang des Randes
local function cloud_puffs(x0, y0, x1, y1)
  local c = {}
  local function edge(ax, ay, bx, by, r0)
    local len = sqrt((bx - ax) ^ 2 + (by - ay) ^ 2)
    local n = max(1, floor(len / 30))
    for i = 0, n - 1 do
      local t = (i + 0.5) / n
      c[#c + 1] = { ax + (bx - ax) * t, ay + (by - ay) * t, r0 + ((i % 2 == 0) and 3 or -1) }
    end
  end
  edge(x0, y0, x1, y0, 17); edge(x1, y0, x1, y1, 15); edge(x1, y1, x0, y1, 17); edge(x0, y1, x0, y0, 15)
  c[#c + 1] = { x0, y0, 15 }; c[#c + 1] = { x1, y0, 15 }; c[#c + 1] = { x1, y1, 15 }; c[#c + 1] = { x0, y1, 15 }
  return c
end

-- Layout aus dem vollen Text (Blase wächst nicht beim Tippen)
local function layout(st, o)
  if st.lines and st.text == o.text then return end
  local scale = o.scale or 2
  if o.kind == "shout" and (utf8.len(o.text) or #o.text) <= 26 then scale = scale + 1 end  -- kurz geschrien: größer
  local maxw = o.max_w or 380
  local r = ui.wrap(o.text, maxw, scale)
  local lines = (type(r) == "table" and r.lines and #r.lines > 0) and r.lines or { o.text }
  local w = 0
  for _, l in ipairs(lines) do w = max(w, ui.ink_width(l, scale)) end
  local gap = 3 * scale                               -- Zeilenabstand: etwas luftiger als Fließtext
  local cap = 7 * scale                               -- Versalhöhe der Pixelschrift
  st.lines, st.text, st.scale = lines, o.text, scale
  local adv = ui.measure("A", scale, { outline = false, line_gap = gap }).h  -- Zeilenvorschub wie ui.text ihn setzt
  st.tw, st.th, st.gap = w, (#lines - 1) * adv + cap, gap
end

-- Platz der Blase: über dem Kopf (Zeigerlänge ~ 30), oben am Bildrand geklemmt; ist dort kein Platz, seitlich daneben
local function place(st, o, sw, sh)
  -- Innenabstand: unten immer 1 px mehr als oben (optisch mittig)
  local padx, pady = o.kind == "shout" and 14 or 18, o.kind == "shout" and 6 or 12
  local bw, bh = st.tw + 2 * padx, st.th + 1 + 2 * pady + 1  -- th + 1: die Tinte reicht 1 px unter die Versalhöhe
  local gap = o.kind == "think" and 66 or 46
  local mx, my = 12, 12
  if o.kind == "shout" then
    mx, my = bw * 0.11 + 40, max(bh * 0.43, bw * 0.15 - bh / 2) + 36
    gap = my + 22  -- Blitz-Zeiger sichtbar unter den Zacken
  end  -- Zacken ragen über das Rechteck
  local tx, ty = o.x, o.y
  local x0 = clamp(tx - bw / 2, mx, sw - mx - bw)
  local y0 = ty - gap - bh
  local side = 0
  if o.side then  -- seitlich neben der Figur (z. B. Stimme aus der Tasche): Höhe nach o.at_y (Kopf)
    side = o.side
    if side > 0 and tx + 60 + bw > sw - mx then side = -1 elseif side < 0 and tx - 60 - bw < mx then side = 1 end
    x0 = side > 0 and tx + 60 or tx - 60 - bw
    y0 = clamp((o.at_y or ty) - bh / 2, my, sh - my - bh)
  elseif y0 < my then
    y0 = my
    if ty - (y0 + bh) < 14 then  -- Kopf zu weit oben: Blase neben den Kopf
      side = (tx < sw / 2) and 1 or -1
      x0 = side > 0 and min(tx + 40, sw - mx - bw) or max(mx, tx - 40 - bw)
      y0 = clamp(ty - bh * 0.4, my, sh - my - bh)
    end
  end
  return x0, y0, bw, bh, padx, pady, side
end

function BU.draw(st, o)
  local sw, sh = gfx.screen()
  o.kind = o.kind or "say"
  layout(st, o)
  local x0, y0, bw, bh, padx, pady, side = place(st, o, sw, sh)
  -- weich nachführen (erste Zeile: sofort)
  if not st.x then st.x, st.y, st.tx, st.ty = x0, y0, o.x, o.y end
  local k = 0.22
  st.x = st.x + (x0 - st.x) * k; st.y = st.y + (y0 - st.y) * k
  st.tx = st.tx + (o.x - st.tx) * 0.35; st.ty = st.ty + (o.y - st.ty) * 0.35
  x0, y0 = floor(st.x + 0.5), floor(st.y + 0.5)
  local x1, y1 = x0 + bw, y0 + bh
  local tx, ty = st.tx, st.ty
  local t = o.t or 0

  -- Zeigerwurzel: unten (oder seitlich), so nah an der Figur wie möglich
  local bx, by
  if side == 0 then
    bx, by = clamp(tx, x0 + 26, x1 - 26), y1 - 2
    if ty < y1 then ty = y1 + 8 end
  elseif side > 0 then
    bx, by = x0 + 2, clamp(ty, y0 + 18, y1 - 18)
  else
    bx, by = x1 - 2, clamp(ty, y0 + 18, y1 - 18)
  end
  -- Spitze etwas vor dem Kopf enden lassen
  local dx, dy = tx - bx, ty - by
  local dl = max(1, sqrt(dx * dx + dy * dy))
  local stop = min(10, dl * 0.3)
  local px, py = tx - dx / dl * stop, ty - dy / dl * stop

  -- Aufploppen aus der Zeigerwurzel
  local pop = t >= 9 and 1 or (function(u) return 1 + 2.2 * (u - 1) ^ 3 + 1.2 * (u - 1) ^ 2 end)(t / 9)
  local function S(p) return scale_about(p, bx, by, pop) end
  local shx, shy = 5, 6

  if o.kind == "think" then
    local puffs = cloud_puffs(x0 + 10, y0 + 8, x1 - 10, y1 - 8)
    local body = rrect(x0 + 4, y0 + 4, x1 - 4, y1 - 4, 18)
    -- Gedankenbläschen zur Figur
    local dots = {}
    for i, f in ipairs({ { 0.22, 11 }, { 0.55, 7.5 }, { 0.84, 4.5 } }) do
      dots[i] = { bx + (px - bx) * f[1], by + (py - by) * f[1], f[2] }
    end
    local function circ(c, r, col, a, ox, oy)
      local cx, cy = bx + (c[1] - bx) * pop + (ox or 0), by + (c[2] - by) * pop + (oy or 0)
      gfx.circfill(floor(cx), floor(cy), max(1, floor(r * pop)), col, a)
    end
    -- Schatten
    gfx.poly(offset(S(body), shx, shy), SHADOW, 70)
    for _, c in ipairs(puffs) do circ(c, c[3], SHADOW, 70, shx, shy) end
    for _, d in ipairs(dots) do circ(d, d[3], SHADOW, 70, shx - 2, shy - 2) end
    -- Umriss
    gfx.poly(S(rrect(x0 + 1, y0 + 1, x1 - 1, y1 - 1, 21)), LINE)
    for _, c in ipairs(puffs) do circ(c, c[3] + 3, LINE) end
    for _, d in ipairs(dots) do circ(d, d[3] + 2.5, LINE) end
    -- Füllung
    gfx.poly(S(body), THINK_PAPER)
    for _, c in ipairs(puffs) do circ(c, c[3], THINK_PAPER) end
    for _, d in ipairs(dots) do circ(d, d[3], THINK_PAPER) end
  elseif o.kind == "shout" then
    local p, cx, cy = burst(x0, y0, x1, y1, (#o.text * 31) % 97)
    -- Blitz-Zeiger: Zickzack von der Wurzel zur Spitze
    local ux, uy = (px - bx) / dl, (py - by) / dl
    local nx, ny = -uy, ux
    local zig = { bx - nx * 16, by - ny * 16,
                  bx + (px - bx) * 0.45 + nx * 3, by + (py - by) * 0.45 + ny * 3,
                  bx + (px - bx) * 0.38 - nx * 10, by + (py - by) * 0.38 - ny * 10,
                  px, py,
                  bx + (px - bx) * 0.55 + nx * 13, by + (py - by) * 0.55 + ny * 13,
                  bx + (px - bx) * 0.62 + nx * 2, by + (py - by) * 0.62 + ny * 2,
                  bx + nx * 16, by + ny * 16 }
    -- Wackeln am Anfang (Schreck), dann ruhig
    local shake = t < 24 and floor(sin(t * 2.3) * (24 - t) / 8) or 0
    p = offset(p, shake, 0)
    gfx.poly(offset(S(p), shx, shy), SHADOW, 80)
    gfx.poly(offset(S(zig), shx, shy), SHADOW, 80)
    gfx.poly(S(inflate(zig, (bx + px) / 2, (by + py) / 2, 3)), LINE)
    gfx.poly(S(inflate(p, cx + shake, cy, 4)), LINE)
    gfx.poly(S(zig), SHOUT_PAPER)
    gfx.poly(S(p), SHOUT_PAPER)
    x0 = x0 + shake
  else
    local body = rrect(x0, y0, x1, y1, 16)
    local bend = clamp((px - bx) * 0.35, -26, 26)
    local tail = curved_tail(bx, by - 6, px, py, 16, bend)
    gfx.poly(offset(S(body), shx, shy), SHADOW, 70)
    gfx.poly(offset(S(tail), shx, shy), SHADOW, 70)
    gfx.poly(S(rrect(x0 - 3, y0 - 3, x1 + 3, y1 + 3, 19)), LINE)
    gfx.poly(S(inflate(tail, (bx + px) / 2 - bend * 0.3, (by + py) / 2, 3)), LINE)
    gfx.poly(S(body), PAPER)
    gfx.poly(S(curved_tail(bx, by - 9, px, py, 12, bend)), PAPER)
    -- feiner Glanz oben
    gfx.rect(x0 + 14, y0 + 5, max(0, floor((bw - 28) * pop)), 2, 0xffffff, 140)
  end

  if pop < 0.85 then return end
  -- Text: dunkle Tinte, Schreibmaschine
  local ink = o.ink or LINE
  local opts = { scale = st.scale, color = ink, outline = false, align = "center", valign = "top", line_gap = st.gap, min = st.scale, max = st.scale }
  if o.reveal ~= false then opts.t, opts.anim, opts.speed = t, "reveal", 1 end
  ui.text(o.text, x0 + padx - 4, y0 + pady, bw - 2 * padx + 8, st.th + 2 * st.gap + 8, opts)
  -- Weiter-Pfeil (wartet auf A)
  if o.waiting then
    local bob = floor(sin(t / 7) * 2 + 0.5)
    local ax, ay = x1 - 18, y1 - 12 + bob
    if o.kind == "shout" then ax, ay = floor((x0 + x1) / 2), y1 + 10 + bob end
    gfx.poly({ ax - 6, ay - 4, ax + 6, ay - 4, ax, ay + 3 }, 0xff7ad9)
  end
end

return BU
