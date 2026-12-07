-- dg.lib("track3d") – Strecken und Landschaft als echte 3D-Polygone für das GPU-Modul t3d (engine/src/dg_t3d.c).
-- @version 1
--
-- Baut aus einer Mittellinie (Querschnitte) ein Straßenband mit Rand, Schulter und Überhöhung, Seitenwände (schwebende
-- Straßen, Brücken), Leitplanken, Brückenpfeiler, Höhenfeld-Gelände in Blöcken, Außenhügel rund um die Karte und
-- Wasserflächen. Alles in Welteinheiten des Spiels (x, y wie die Karte, z oben). Genutzt von Kurvenkart (flauschkart);
-- jedes Spiel mit t3d kann es nutzen (Rennstrecken, Wege, Flüsse).
--
--   local TK = dg.lib("track3d", 1)
--   TK.ribbon(id, S, { z = function(q, lat, x, y) return … end, kerb = 4, shoulder = 2, tex = 1 })
--   S = { {x=, y=, rx=, ry= (Einheitsvektor nach rechts), w= (halbe Breite ohne Rand), s= (Bogenlänge), dark=0..1}, … }
--
-- Vertrag: Versionen nur additiv (neue Funktionen); Verhalten bestehender Funktionen bleibt.

local TK = { version = 1 }
local sqrt, floor, min, max, abs, sin, cos = math.sqrt, math.floor, math.min, math.max, math.abs, math.sin, math.cos

local function lerp(a, b, t) return a + (b - a) * t end
local function mixc(c, k)   -- Farbe abdunkeln (k = 0..1 Helligkeit)
  local r, g, b = (c >> 16) & 255, (c >> 8) & 255, c & 255
  return (floor(r * k) << 16) | (floor(g * k) << 8) | floor(b * k)
end
TK.mixc = mixc

-- Querschnitt-Lagen (seitlich, + = rechts): Schulter, Randstreifen, Fahrbahn, Mitte
local function lats(w, kerb, sh)
  return { -(w + kerb + sh), -(w + kerb), -w, 0, w, w + kerb, w + kerb + sh }
end
TK.lats = lats

-- TK.ribbon(id, S, o) -> dreiecke, Höhen je Querschnitt (für skirts/rails)
--   o.z(q, lat, x, y) -> Höhe der Fahrbahn an dieser Stelle (Pflicht), o.kerb = 4, o.shoulder = 2, o.drop = 0.3 (Schulter
--   fällt nach außen), o.lift = 0.05 (über dem Gelände), o.closed = true, o.tex, o.us/o.vs (Texel je Welteinheit, Welt-UV wie
--   die Bodenkarte), o.light (Farbe der Straße, 0xffffff), o.dark (Farbe im Tunnel), o.chunk
function TK.ribbon(id, S, o)
  local kerb, sh, drop, lift = o.kerb or 4, o.shoulder or 2, o.drop or 0.3, o.lift or 0.05
  local us, vs = o.us or 1, o.vs or 1
  local base_c, dark_c = o.light or 0xffffff, o.dark or 0x7a6890
  local pos, uv, col, idx = {}, {}, {}, {}
  local Z = {}
  local n = #S
  for k = 1, n do
    local q = S[k]
    local L = lats(q.w, kerb, sh)
    local zk = {}
    for j = 2, 6 do
      local lat = L[j]
      zk[j] = o.z(q, lat, q.x + q.rx * lat, q.y + q.ry * lat) + lift
    end
    zk[1], zk[7] = zk[2] - drop, zk[6] - drop
    Z[k] = zk
    local c = q.dark and q.dark > 0 and (lerp(1, 0, q.dark) > 0.5 and base_c or dark_c) or base_c
    if q.dark and q.dark > 0 then
      local t = q.dark
      c = (floor(lerp((base_c >> 16) & 255, (dark_c >> 16) & 255, t)) << 16) | (floor(lerp((base_c >> 8) & 255, (dark_c >> 8) & 255, t)) << 8)
          | floor(lerp(base_c & 255, dark_c & 255, t))
    end
    for j = 1, 7 do
      local lat = L[j]
      local x, y = q.x + q.rx * lat, q.y + q.ry * lat
      local p = #pos
      pos[p + 1], pos[p + 2], pos[p + 3] = x, y, zk[j]
      local u = #uv
      uv[u + 1], uv[u + 2] = x * us, y * vs
      col[#col + 1] = c
    end
  end
  local last = (o.closed == false) and n - 1 or n
  for k = 1, last do
    local a0, b0 = (k - 1) * 7, (k % n) * 7
    for j = 1, 6 do
      local A, B, C, D = a0 + j, a0 + j + 1, b0 + j + 1, b0 + j
      local m = #idx
      idx[m + 1], idx[m + 2], idx[m + 3], idx[m + 4], idx[m + 5], idx[m + 6] = A, B, C, A, C, D
    end
  end
  local tris = t3d.mesh(id, { pos = pos, uv = uv, col = col, idx = idx, tex = o.tex, chunk = o.chunk or 336, lit = o.lit })
  return tris, Z
end

-- TK.ribbon_zones(S, o) -> dreiecke, Höhen je Querschnitt: wie TK.ribbon, aber je Zone ein eigenes Netz mit eigener Kachel
--   o.road = {id, tex, d} (Fahrbahn, Welt-UV: d Texel je Einheit), o.curb = {id, tex, d} (Randstein, entlang der Strecke:
--   u = Bogenlänge · d, v quer), o.side = {id, tex, d} (Schulter, Welt-UV). Übrige Felder wie TK.ribbon (z, kerb, shoulder, drop,
--   lift, closed, light, dark, lit).
function TK.ribbon_zones(S, o)
  local kerb, sh, drop, lift = o.kerb or 4, o.shoulder or 2, o.drop or 0.3, o.lift or 0.05
  local base_c, dark_c = o.light or 0xffffff, o.dark or 0x7a6890
  local n = #S
  local Z, C = {}, {}
  for k = 1, n do
    local q = S[k]
    local L = lats(q.w, kerb, sh)
    local zk = {}
    for j = 2, 6 do
      local lat = L[j]
      zk[j] = o.z(q, lat, q.x + q.rx * lat, q.y + q.ry * lat) + lift
    end
    zk[1], zk[7] = zk[2] - drop, zk[6] - drop
    Z[k] = zk
    local c = base_c
    if q.dark and q.dark > 0 then
      local t = q.dark
      c = (floor(lerp((base_c >> 16) & 255, (dark_c >> 16) & 255, t)) << 16) | (floor(lerp((base_c >> 8) & 255, (dark_c >> 8) & 255, t)) << 8)
          | floor(lerp(base_c & 255, dark_c & 255, t))
    end
    C[k] = c
  end
  local last = (o.closed == false) and n - 1 or n
  -- Zone = Liste von Spaltenpaaren (j, j+1) im Querschnitt
  local function zone(z, pairs, along)
    if not z then return 0 end
    local pos, uv, col, idx = {}, {}, {}, {}
    local d = z.d or 4
    for k = 1, n do
      local q = S[k]
      local L = lats(q.w, kerb, sh)
      for _, pr in ipairs(pairs) do
        for e = 0, 1 do
          local j = pr + e
          local lat = L[j]
          local x, y = q.x + q.rx * lat, q.y + q.ry * lat
          local p = #pos
          pos[p + 1], pos[p + 2], pos[p + 3] = x, y, Z[k][j]
          local u = #uv
          if along then   -- Randstein: u entlang (Bogenlänge), v quer ab Innenkante
            local inner = pr < 4 and L[pr + 1] or L[pr]
            uv[u + 1], uv[u + 2] = (q.s or 0) * d, abs(lat - inner) * d
          else
            uv[u + 1], uv[u + 2] = x * d, y * d
          end
          col[#col + 1] = C[k]
        end
      end
    end
    local per = #pairs * 2
    for k = 1, last do
      local a0, b0 = (k - 1) * per, (k % n) * per
      for pi = 0, #pairs - 1 do
        local A, B, Cc, D = a0 + pi * 2 + 1, a0 + pi * 2 + 2, b0 + pi * 2 + 2, b0 + pi * 2 + 1
        local m = #idx
        idx[m + 1], idx[m + 2], idx[m + 3], idx[m + 4], idx[m + 5], idx[m + 6] = A, B, Cc, A, Cc, D
      end
    end
    return t3d.mesh(z.id, { pos = pos, uv = uv, col = col, idx = idx, tex = z.tex, chunk = o.chunk or 336, lit = o.lit, lamps = true })
  end
  local tris = zone(o.road, { 3, 4 }, false) + zone(o.curb, { 2, 5 }, true) + zone(o.side, { 1, 6 }, false)
  return tris, Z
end

-- TK.decals(id, S, list, o): Belag-Flächen über der Fahrbahn. list = {{s0, s1, lat, w, tex, mode, tile}, …} in Bogenlänge;
--   mode "world" (Welt-UV · o.d, z. B. Bodenkarte 1:1) oder "pad" (Kachel quer über w, längs wiederholt, Spitze nach vorn).
--   o.z(q, lat, x, y), o.lift = 0.08, o.at(s) -> Querschnitt q an Bogenlänge s. Je Textur ein Netz: ids id, id+1, …
function TK.decals(id, list, o)
  local by = {}
  local lift = o.lift or 0.08
  for _, dl in ipairs(list) do
    local key = dl.tex .. ":" .. dl.mode
    local g = by[key]
    if not g then g = { tex = dl.tex, mode = dl.mode, pos = {}, uv = {}, idx = {} }; by[key] = g; by[#by + 1] = g end
    local s0, s1 = dl.s0, dl.s1
    local steps = math.max(1, math.ceil((s1 - s0) / 3))
    local base = #g.pos // 3
    local nl = 3
    for i = 0, steps do
      local s = s0 + (s1 - s0) * i / steps
      local q = o.at(s)
      for jj = 0, nl - 1 do
        local lat = dl.lat - dl.w * 0.5 + dl.w * jj / (nl - 1)
        local x, y = q.x + q.rx * lat, q.y + q.ry * lat
        local p = #g.pos
        g.pos[p + 1], g.pos[p + 2], g.pos[p + 3] = x, y, o.z(q, lat, x, y) + lift
        local u = #g.uv
        if dl.mode == "pad" then
          local t = dl.tile or 32
          g.uv[u + 1], g.uv[u + 2] = jj / (nl - 1) * t, (s1 - s) / dl.w * t
        else
          g.uv[u + 1], g.uv[u + 2] = x * (o.d or 1), y * (o.d or 1)
        end
      end
    end
    for i = 0, steps - 1 do
      for jj = 0, nl - 2 do
        local A = base + i * nl + jj + 1
        local B, Cc, D = A + 1, A + nl + 1, A + nl
        local m = #g.idx
        g.idx[m + 1], g.idx[m + 2], g.idx[m + 3], g.idx[m + 4], g.idx[m + 5], g.idx[m + 6] = A, B, Cc, A, Cc, D
      end
    end
  end
  local tris = 0
  for i, g in ipairs(by) do
    tris = tris + t3d.mesh(id + i - 1, { pos = g.pos, uv = g.uv, idx = g.idx, tex = g.tex, lit = true, lamps = true, chunk = 200 })
  end
  return tris, #by
end

-- TK.skirts(id, S, Z, o): Seitenwände vom Schulterrand nach unten (schwebende Straße, Brücke, Schanzen-Stirn).
--   o.depth = 3 (oder function(q) -> Tiefe), o.kerb, o.shoulder (wie ribbon), o.tex (Kante, entlang der Strecke: u = Bogenlänge
--   · o.us, v = Tiefe · o.vs), o.closed, o.col, o.filter(q) -> nur diese Abschnitte
function TK.skirts(id, S, Z, o)
  local kerb, sh = o.kerb or 4, o.shoulder or 2
  local us, vs = o.us or 1, o.vs or 1
  local pos, uv, col, idx = {}, {}, {}, {}
  local n = #S
  local cc = o.col or 0xffffff
  for k = 1, n do
    local q = S[k]
    local L = lats(q.w, kerb, sh)
    local d = type(o.depth) == "function" and o.depth(q) or (o.depth or 3)
    for _, j in ipairs({ 1, 7 }) do
      local lat = L[j]
      local x, y = q.x + q.rx * lat, q.y + q.ry * lat
      local z = Z[k][j]
      for e = 0, 1 do
        local p = #pos
        pos[p + 1], pos[p + 2], pos[p + 3] = x, y, z - e * d
        local u = #uv
        if o.world then uv[u + 1], uv[u + 2] = x * us, y * vs   -- Welt-UV (z. B. Bodenkarte: Wand trägt den Boden daneben)
        else uv[u + 1], uv[u + 2] = (q.s or 0) * us, e * d * vs end
        col[#col + 1] = cc
      end
    end
  end
  local last = (o.closed == false) and n - 1 or n
  for k = 1, last do
    local a0, b0 = (k - 1) * 4, (k % n) * 4
    local q = S[k]
    if not q.noskirt and (not o.filter or o.filter(q)) then
      for side = 0, 1 do
        local A, B, C, D = a0 + side * 2 + 1, a0 + side * 2 + 2, b0 + side * 2 + 2, b0 + side * 2 + 1
        local m = #idx
        idx[m + 1], idx[m + 2], idx[m + 3], idx[m + 4], idx[m + 5], idx[m + 6] = A, B, C, A, C, D
      end
    end
  end
  if #idx == 0 then t3d.clear(id); return 0 end
  return t3d.mesh(id, { pos = pos, uv = uv, col = col, idx = idx, tex = o.tex, chunk = o.chunk or 300, lit = o.lit })
end

-- TK.rails(id, S, Z, o): Leitplanken/Geländer an beiden Rändern, nur wo q.rail gesetzt ist (Brücken, Kurven).
--   o.h = 2.2 (Höhe), o.lat = Abstand von der Mitte (function(q) oder Zahl, Standard Rand + 0.5), o.col = 0xffffff, o.tex
function TK.rails(id, S, Z, o)
  local pos, uv, col, idx = {}, {}, {}, {}
  local n = #S
  local h = o.h or 2.2
  local kerb = o.kerb or 4
  local function add(k, side)
    local q = S[k]
    local lat = side * (q.w + kerb - 0.3)
    local x, y = q.x + q.rx * lat, q.y + q.ry * lat
    local z = Z[k][side < 0 and 2 or 6]
    local p = #pos
    pos[p + 1], pos[p + 2], pos[p + 3] = x, y, z
    pos[p + 4], pos[p + 5], pos[p + 6] = x, y, z + h
    local u = #uv
    uv[u + 1], uv[u + 2], uv[u + 3], uv[u + 4] = (q.s or 0) * (o.us or 1), h * (o.vs or 1), (q.s or 0) * (o.us or 1), 0
    col[#col + 1] = o.col or 0xffffff
    col[#col + 1] = o.col or 0xffffff
    return #pos // 3 - 1
  end
  for k = 1, n do
    local q, q2 = S[k], S[k % n + 1]
    if q.rail and q2.rail and (o.closed ~= false or k < n) then
      for _, side in ipairs({ -1, 1 }) do
        local a = add(k, side)
        local b = add(k % n + 1, side)
        local m = #idx
        idx[m + 1], idx[m + 2], idx[m + 3], idx[m + 4], idx[m + 5], idx[m + 6] = a, a + 1, b + 1, a, b + 1, b
      end
    end
  end
  if #idx == 0 then t3d.clear(id); return 0 end
  return t3d.mesh(id, { pos = pos, uv = uv, col = col, idx = idx, tex = o.tex, chunk = 300, lit = false })
end

-- TK.pillars(id, list, o): senkrechte Pfeiler (Brücken) – list = {{x, y, top, bottom, r}, …}, achteckig
function TK.pillars(id, list, o)
  local pos, uv, col, idx = {}, {}, {}, {}
  local seg = o.sides or 6
  for _, pl in ipairs(list) do
    local x, y, top, bot, r = pl[1], pl[2], pl[3], pl[4], pl[5] or 2
    local b = #pos // 3
    for i = 0, seg do
      local a = i / seg * math.pi * 2
      local cx, cy = x + cos(a) * r, y + sin(a) * r
      local p = #pos
      pos[p + 1], pos[p + 2], pos[p + 3], pos[p + 4], pos[p + 5], pos[p + 6] = cx, cy, top, cx, cy, bot
      local u = #uv
      uv[u + 1], uv[u + 2], uv[u + 3], uv[u + 4] = i / seg * r * 6 * (o.us or 1), 0, i / seg * r * 6 * (o.us or 1), (top - bot) * (o.vs or 1)
      col[#col + 1] = o.col or 0xffffff
      col[#col + 1] = mixc(o.col or 0xffffff, 0.7)
    end
    for i = 0, seg - 1 do
      local A, B = b + i * 2 + 1, b + (i + 1) * 2 + 1
      local m = #idx
      idx[m + 1], idx[m + 2], idx[m + 3], idx[m + 4], idx[m + 5], idx[m + 6] = A, B, B + 1, A, B + 1, A + 1
    end
  end
  if #idx == 0 then t3d.clear(id); return 0 end
  return t3d.mesh(id, { pos = pos, uv = uv, col = col, idx = idx, tex = o.tex, chunk = 600, lit = true })
end

-- Weiches Rauschen (Summe von Sinuswellen, deterministisch) für Hügel
function TK.noise(x, y, seed)
  local s = seed or 0
  return 0.5 + 0.22 * sin(x * 0.0123 + s) * cos(y * 0.0097 - s * 0.7) + 0.16 * sin((x + y) * 0.0211 + s * 1.3)
         + 0.12 * cos(x * 0.0377 - y * 0.0291 + s * 2.1)
end

-- TK.outer(id0, o): Landschaft rund um die Karte (4 Streifen, ids id0..id0+3), nicht befahrbar.
--   o.W, o.H (Karte), o.margin = 640, o.cell = 32, o.overlap = 16 (Streifen reichen so weit in die Karte, 1 Einheit tiefer:
--   keine Ritzen zum inneren Gelände), o.edge(x, y) -> Höhe am Kartenrand, o.hills = {h = 70, r = 260, seed},
--   o.flat = Höhe (statt Hügeln, z. B. Wolkenmeer), o.tex, o.us/o.vs, o.col
function TK.outer(id0, o)
  local W, H, M, cell, ov = o.W, o.H, o.margin or 640, o.cell or 32, o.overlap or 16
  local hl = o.hills or {}
  local hh, hr, seed = hl.h or 70, hl.r or 260, hl.seed or 1
  local function height(x, y)
    local ex, ey = min(max(x, 0), W), min(max(y, 0), H)
    local dx, dy = x - ex, y - ey
    local d = sqrt(dx * dx + dy * dy)
    if o.flat then return d <= 0 and (o.edge(ex, ey) - 1) or o.flat end
    local base = o.edge(ex, ey)
    if d <= 0 then return base - 1 end
    local t = min(1, d / hr)
    t = t * t * (3 - 2 * t)
    return base + hh * t * (0.45 + 0.9 * TK.noise(x, y, seed))
  end
  local tris = 0
  local function strip(id, x0, y0, x1, y1)
    local nx, ny = max(2, floor((x1 - x0) / cell + 0.5) + 1), max(2, floor((y1 - y0) / cell + 0.5) + 1)
    local cx, cy = (x1 - x0) / (nx - 1), (y1 - y0) / (ny - 1)
    local z = {}
    for j = 0, ny - 1 do
      for i = 0, nx - 1 do z[#z + 1] = height(x0 + i * cx, y0 + j * cy) end
    end
    -- t3d.grid kennt nur quadratische Zellen: Zellgröße cx, Zeilen mit cy über eigenes Netz
    if abs(cx - cy) < 1e-6 then
      tris = tris + t3d.grid(id, { x0 = x0, y0 = y0, nx = nx, ny = ny, cell = cx, z = z, tex = o.tex, us = o.us or 1, vs = o.vs or 1,
                                   chunk = 8 })
    else
      local pos, uv, idx = {}, {}, {}
      for j = 0, ny - 1 do
        for i = 0, nx - 1 do
          local x, y = x0 + i * cx, y0 + j * cy
          local p = #pos
          pos[p + 1], pos[p + 2], pos[p + 3] = x, y, z[j * nx + i + 1]
          uv[#uv + 1], uv[#uv + 1] = x * (o.us or 1), y * (o.vs or 1)
        end
      end
      for j = 0, ny - 2 do
        for i = 0, nx - 2 do
          local a = j * nx + i + 1
          local m = #idx
          idx[m + 1], idx[m + 2], idx[m + 3], idx[m + 4], idx[m + 5], idx[m + 6] = a, a + 1, a + nx + 1, a, a + nx + 1, a + nx
        end
      end
      tris = tris + t3d.mesh(id, { pos = pos, uv = uv, idx = idx, tex = o.tex, chunk = 128 })
    end
  end
  strip(id0, -M, -M, W + M, ov)
  strip(id0 + 1, -M, H - ov, W + M, H + M)
  strip(id0 + 2, -M, ov, ov, H - ov)
  strip(id0 + 3, W - ov, ov, W + M, H - ov)
  return tris
end

-- TK.water(id, cells, o): Wasserflächen über Zellen {x0, y0, x1, y1} in Höhe o.z, halbtransparent, Textur läuft (o.scroll)
function TK.water(id, cells, o)
  local pos, uv, idx = {}, {}, {}
  local z = o.z or -1
  for _, c in ipairs(cells) do
    local b = #pos // 3
    for _, p in ipairs({ { c[1], c[2] }, { c[3], c[2] }, { c[3], c[4] }, { c[1], c[4] } }) do
      local n = #pos
      pos[n + 1], pos[n + 2], pos[n + 3] = p[1], p[2], z
      uv[#uv + 1], uv[#uv + 1] = p[1] * (o.us or 1), p[2] * (o.vs or 1)
    end
    local m = #idx
    idx[m + 1], idx[m + 2], idx[m + 3], idx[m + 4], idx[m + 5], idx[m + 6] = b + 1, b + 2, b + 3, b + 1, b + 3, b + 4
  end
  if #idx == 0 then t3d.clear(id); return 0 end
  local col = {}
  for i = 1, #pos // 3 do col[i] = o.col or 0x8fd8ff end
  return t3d.mesh(id, { pos = pos, uv = uv, col = col, idx = idx, tex = o.tex, alpha = o.alpha or 0.55, scroll = o.scroll,
                        lit = false, chunk = 256 })
end

-- Blickwinkel-Sprite (Super-Mario-Kart-Art): 9 Bilder von hinten (0) über rechts (4) nach vorn (8), die anderen 7 gespiegelt.
-- ang = Blickrichtung des Objekts, (dx, dy) = Objekt minus Kamera. -> bild (0..8), gespiegelt
function TK.frame16(ang, dx, dy)
  local rel = ang - math.atan(dy, dx)
  rel = (rel + math.pi) % (math.pi * 2) - math.pi
  local f = floor(rel / (math.pi / 8) + 0.5) % 16
  if f <= 8 then return f, false end
  return 16 - f, true
end

return TK
