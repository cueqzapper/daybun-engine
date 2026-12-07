-- dg.lib("pixeltree") – Pixel-Bäume für vox (Voxel Space): Stamm und Hauptäste als Polygone, Zweige als gekreuzte
-- Pixelkarten, Laub als kamerazugewandte Pixel-Büschel (vox.props-Teile). Wie ein echter Baum gewachsen, aber im Pixel-Look.
-- @version 1
--
--   local TREE = dg.lib("pixeltree", 1)
--   g3d.texture(56, "tr_branch"); g3d.texture(59, "tr_bark")     -- Zweigkarten (4 × 16×64) und Rinde (Graustufen)
--   local t = TREE.oak{ seed = 3, leaves = { "tr_lf_g1", "tr_lf_g2", "tr_lf_g3", "tr_lf_g4" } }
--   vox.mesh(30, t.mesh.v, t.mesh.f); vox.mesh(31, t.far.v, t.far.f)
--   vox.props{ …, kinds = { [3] = { mesh = 30, far = 31, lod = 70, parts = t.parts, farparts = t.farparts, partlod = 70 } } }
--
-- Arten: TREE.oak{…} (Laub- oder Blütenbaum: runde Krone aus Büscheln an den Astenden), TREE.pine{…} (Kiefer: Etagen).
-- Gemeinsame Optionen: seed, height (Stamm bis Kronenansatz), bark (Rindenfarbe), barkpage (59), branchpage (56),
-- leaves (Liste von Bildnamen), size (Büschelgröße in Welteinheiten), dark (Schattierung innen/unten 0..1).
-- Ergebnis: { mesh = {v, f}, far = {v, f}, parts = {…}, farparts = {…}, radius }
-- Eigener Zufall (Hash): ändert nie math.random – Spiele und Replays bleiben deterministisch.
-- Vertrag: Versionen nur additiv; gleiche Optionen ergeben denselben Baum.

local T = { version = 1 }
local sin, cos, sqrt, floor, pi, max, min = math.sin, math.cos, math.sqrt, math.floor, math.pi, math.max, math.min
local TAU = pi * 2

local function rng(seed)
  local s = (floor(seed or 1) * 2654435761 + 12345) & 0x7fffffff
  return function(a, b)
    s = (s * 1103515245 + 12345) & 0x7fffffff
    local r = (s >> 8) / 8388608
    if a then return a + (b - a) * r end
    return r
  end
end

local function norm(x, y, z) local l = sqrt(x * x + y * y + z * z) + 1e-9; return x / l, y / l, z / l end
local function cross(ax, ay, az, bx, by, bz) return ay * bz - az * by, az * bx - ax * bz, ax * by - ay * bx end
local function gray(k) k = floor(max(0, min(1, k)) * 255 + 0.5); return k << 16 | k << 8 | k end

-- Prisma von a nach b (n Seiten, Radius ra -> rb), Rinde mit UV in Texeln (5 je Welteinheit, wie PROPMESH.texture_tree)
local function limb(m, ax, ay, az, bx, by, bz, ra, rb, n, col, page)
  local dx, dy, dz = norm(bx - ax, by - ay, bz - az)
  local ux, uy, uz = cross(dx, dy, dz, 0, 0, 1)
  if ux * ux + uy * uy + uz * uz < 1e-6 then ux, uy, uz = 1, 0, 0 end
  ux, uy, uz = norm(ux, uy, uz)
  local vx, vy, vz = cross(dx, dy, dz, ux, uy, uz)
  local base = #m.v // 3
  for _, ring in ipairs({ { ax, ay, az, ra }, { bx, by, bz, rb } }) do
    for i = 0, n - 1 do
      local a = i / n * TAU
      local c, s = cos(a) * ring[4], sin(a) * ring[4]
      local v = m.v
      v[#v + 1] = ring[1] + ux * c + vx * s; v[#v + 1] = ring[2] + uy * c + vy * s; v[#v + 1] = ring[3] + uz * c + vz * s
    end
  end
  local len = sqrt((bx - ax) ^ 2 + (by - ay) ^ 2 + (bz - az) ^ 2)
  local D = 5
  for i = 0, n - 1 do
    local j = (i + 1) % n
    local u0, u1 = i / n * TAU * ra * D, (i + 1) / n * TAU * ra * D
    -- von außen gesehen gegen den Uhrzeigersinn: unten i, unten j, oben j, oben i
    m.f[#m.f + 1] = { base + i + 1, base + j + 1, base + n + j + 1, base + n + i + 1, c = col, tex = page,
                      uv = { u0, len * D, u1, len * D, u1, 0, u0, 0 } }
  end
end

-- gekreuzte Zweigkarten: Fuß (ax, ay, az), Richtung d, Länge len, Breite w; Variante 0..3 auf der Seite (16×64 je Zweig)
local function card(m, ax, ay, az, dx, dy, dz, len, w, var, page, twist)
  dx, dy, dz = norm(dx, dy, dz)
  local sx, sy, sz = cross(dx, dy, dz, 0, 0, 1)
  if sx * sx + sy * sy + sz * sz < 1e-6 then sx, sy, sz = 1, 0, 0 end
  sx, sy, sz = norm(sx, sy, sz)
  local ca, sa = cos(twist), sin(twist)
  local px, py, pz = cross(dx, dy, dz, sx, sy, sz)
  for k = 0, 1 do
    local cx, cy, cz = sx, sy, sz
    if k == 1 then cx, cy, cz = px, py, pz end
    -- Drehung um die Zweigachse (sonst stünden alle Karten gleich)
    local ex, ey, ez = cx * ca + (k == 0 and px or -sx) * sa, cy * ca + (k == 0 and py or -sy) * sa, cz * ca + (k == 0 and pz or -sz) * sa
    local h = w * 0.5
    local tx, ty, tz = ax + dx * len, ay + dy * len, az + dz * len
    local base = #m.v // 3
    local v = m.v
    for _, p in ipairs({ { tx - ex * h, ty - ey * h, tz - ez * h }, { tx + ex * h, ty + ey * h, tz + ez * h },
                         { ax + ex * h, ay + ey * h, az + ez * h }, { ax - ex * h, ay - ey * h, az - ez * h } }) do
      v[#v + 1] = p[1]; v[#v + 1] = p[2]; v[#v + 1] = p[3]
    end
    m.f[#m.f + 1] = { base + 1, base + 2, base + 3, base + 4, c = 0xFFFFFF, tex = page, two = true, uv = { var * 16, 0, 16, 64 } }
  end
end

local function part(list, img, x, y, z, size, shade, flip)
  list[#list + 1] = { img = img, x = x, y = y, z = z, size = size, tint = gray(shade), flip = flip }
end

-- Reihenfolge = Wichtigkeit für die stufenlose Ferne (vox.props partlod/partfar): große und außen liegende Büschel zuerst
-- (sie tragen die Silhouette), kleine innere fallen zuerst weg. Stabil (Index als Gleichstand), also deterministisch.
local function rank(list, cx, cy, cz, rad)
  for i, q in ipairs(list) do
    local out = sqrt((q.x - cx) ^ 2 + (q.y - cy) ^ 2 + (q.z - cz) ^ 2) / (rad + 1)
    q.rank, q.i = q.size * (0.55 + out), i
  end
  table.sort(list, function(a, b) if a.rank ~= b.rank then return a.rank > b.rank end return a.i < b.i end)
  for _, q in ipairs(list) do q.rank, q.i = nil, nil end
end

-- Laub-/Blütenbaum
function T.oak(o)
  o = o or {}
  local R = rng(o.seed or 1)
  local H = (o.height or 2.9) * R(0.92, 1.08)
  local bark, bp, brp = o.bark or 0x8a5a3a, o.barkpage or 59, o.branchpage or 56
  local leaves = o.leaves or { "tr_lf_g1" }
  local size, dark = o.size or 1.85, o.dark or 0.45
  local m, far = { v = {}, f = {} }, { v = {}, f = {} }
  local parts, farparts = {}, {}
  -- Stamm in zwei Stücken mit leichter Neigung
  local lx, ly = R(-0.25, 0.25), R(-0.25, 0.25)
  local mx, my, mz = lx * 0.5, ly * 0.5, H * 0.55
  local tx, ty, tz = lx, ly, H
  limb(m, 0, 0, 0, mx, my, mz, 0.44, 0.34, 6, bark, bp)
  limb(m, mx, my, mz, tx, ty, tz, 0.34, 0.24, 6, bark, bp)
  limb(far, 0, 0, 0, tx, ty, tz, 0.42, 0.26, 4, bark, bp)
  -- Hauptäste: Spirale (goldener Winkel), schräg nach oben, oben kürzer
  local crown = {}   -- Astenden für das Laub: x, y, z, Richtung
  local na = o.limbs or 5
  local az0 = R() * TAU
  for i = 1, na do
    local t = (i - 1) / na
    local sz = H * (0.62 + 0.38 * t) + R(-0.15, 0.15)
    local k = sz / H
    local sx, sy = lx * k, ly * k
    local a = az0 + i * 2.39996 + R(-0.3, 0.3)
    local el = R(0.55, 0.85) + t * 0.35
    local L = (o.reach or 2.3) * (1.05 - t * 0.35) * R(0.85, 1.12)
    local dx, dy, dz = cos(a) * cos(el), sin(a) * cos(el), sin(el)
    local ex, ey, ez = sx + dx * L, sy + dy * L, sz + dz * L
    limb(m, sx, sy, sz, ex, ey, ez, 0.2, 0.09, 4, bark, bp)
    -- Zweigkarten am Astende: weiter in Astrichtung, etwas gestreut
    local cl = R(1.6, 2.2)
    card(m, ex, ey, ez, dx + R(-0.3, 0.3), dy + R(-0.3, 0.3), dz + 0.35, cl, cl * 0.25, (i - 1) % 4, brp, R() * pi)
    crown[#crown + 1] = { ex, ey, ez, dx, dy, dz, cl }
  end
  -- Leittrieb nach oben
  local top = H + (o.top or 1.9) * R(0.9, 1.1)
  limb(m, tx, ty, tz, tx * 1.2, ty * 1.2, top, 0.22, 0.08, 4, bark, bp)
  card(m, tx * 1.2, ty * 1.2, top - 0.3, R(-0.2, 0.2), R(-0.2, 0.2), 1, 1.8, 0.45, 3, brp, R() * pi)
  crown[#crown + 1] = { tx * 1.2, ty * 1.2, top, 0, 0, 1, 1.4 }
  -- Kronenmitte und -radius (fürs Schattieren: oben/außen hell, unten/innen dunkel)
  local cx, cy, cz, n = 0, 0, 0, 0
  for _, e in ipairs(crown) do cx, cy, cz, n = cx + e[1], cy + e[2], cz + e[3], n + 1 end
  cx, cy, cz = cx / n, cy / n, cz / n
  local rad = 0.1
  for _, e in ipairs(crown) do rad = max(rad, sqrt((e[1] - cx) ^ 2 + (e[2] - cy) ^ 2 + (e[3] - cz) ^ 2)) end
  local zlo, zhi = cz - rad, cz + rad + 1.2
  local function shade_at(x, y, z)
    local up = (z - zlo) / (zhi - zlo)
    local out = sqrt((x - cx) ^ 2 + (y - cy) ^ 2 + (z - cz) ^ 2) / (rad + 0.8)
    return 1 - dark + dark * min(1, 0.6 * up + 0.55 * out)
  end
  -- Büschel: an jedem Astende eine Traube, dazu ein paar innen (dunkler) – von innen nach außen
  local li = 0
  local function bunch(x, y, z, s)
    li = li + 1
    part(parts, leaves[(li - 1) % #leaves + 1], x, y, z, s, shade_at(x, y, z), R() < 0.5)
  end
  for k = 1, (o.inner or 4) do
    local a = R() * TAU
    bunch(cx + cos(a) * rad * 0.4, cy + sin(a) * rad * 0.4, cz + R(-0.4, 0.6), size * 1.15)
  end
  for _, e in ipairs(crown) do
    local x, y, z, dx, dy, dz, cl = e[1], e[2], e[3], e[4], e[5], e[6], e[7]
    local tipx, tipy, tipz = x + dx * cl * 0.7, y + dy * cl * 0.7, z + dz * cl * 0.7 + 0.4
    for k = 1, (o.per or 5) do
      local a = R() * TAU
      local r = R(0.25, 1.15)
      bunch(tipx + cos(a) * r, tipy + sin(a) * r, tipz + R(-0.7, 0.7), size * R(0.75, 1.1))
    end
    -- entlang des Asts: kleinere Büschel (die Krone hängt nicht nur an den Enden)
    bunch(x - dx * 0.6 + R(-0.3, 0.3), y - dy * 0.6 + R(-0.3, 0.3), z - dz * 0.4 + 0.3, size * 0.8)
  end
  -- Fern: ein Ring mittelgroßer Büschel um die Kronenmitte, dazu oben und innen (gleiche Silhouette wie nah)
  for k = 1, 7 do
    local a = k / 7 * TAU + R(-0.3, 0.3)
    local x, y, z = cx + cos(a) * rad * 0.7, cy + sin(a) * rad * 0.7, cz + R(-0.4, 0.5)
    part(farparts, leaves[(k - 1) % #leaves + 1], x, y, z, size * 1.5, shade_at(x, y, z), k % 2 == 0)
  end
  part(farparts, leaves[2 % #leaves + 1], cx, cy, cz, size * 1.7, shade_at(cx, cy, cz) * 0.95, true)
  part(farparts, leaves[1], cx, cy, cz + rad * 0.75, size * 1.5, shade_at(cx, cy, cz + rad), false)
  rank(parts, cx, cy, cz, rad)
  return { mesh = m, far = far, parts = parts, farparts = farparts, radius = rad + size }
end

-- Kiefer: durchgehender Stamm, Nadeletagen als Büschel um den Stamm (unten breit und dunkel, oben schmal und hell)
function T.pine(o)
  o = o or {}
  local R = rng(o.seed or 1)
  local Ht = (o.height or 8.4) * R(0.9, 1.1)
  local bark, bp = o.bark or 0x7a4a32, o.barkpage or 59
  local tiers = o.leaves or { "tr_pn_1", "tr_pn_2", "tr_pn_3" }
  local m, far = { v = {}, f = {} }, { v = {}, f = {} }
  local parts, farparts = {}, {}
  limb(m, 0, 0, 0, 0, 0, Ht * 0.92, 0.36, 0.08, 5, bark, bp)
  limb(far, 0, 0, 0, 0, 0, Ht * 0.6, 0.34, 0.16, 4, bark, bp)
  local nt = o.tiers or 6
  for i = 1, nt do
    local t = (i - 1) / (nt - 1)
    local z = 1.6 + t * (Ht - 2.4)
    local h = (o.size or 2.1) * (1.0 - 0.5 * t)        -- Sprite-Höhe (Breite folgt dem Bild, ~1,9×)
    local sh = 0.62 + 0.38 * t
    -- drei versetzte Büschel je Etage: hinten dunkler, vorne heller (Volumen von jeder Seite)
    local a0 = R() * TAU
    for k = 0, 2 do
      local a = a0 + k * TAU / 3
      local r = h * 0.38
      part(parts, tiers[(i + k - 1) % #tiers + 1], cos(a) * r, sin(a) * r, z + R(-0.15, 0.15), h * R(0.92, 1.08), sh * (0.88 + 0.12 * k / 2), R() < 0.5)
    end
    if i % 2 == 1 then part(farparts, tiers[(i - 1) % #tiers + 1], 0, 0, z + h * 0.2, h * 1.5, sh, i % 4 == 1) end
  end
  part(parts, tiers[1], 0, 0, Ht - 0.3, 1.0, 1.0, false)
  rank(parts, 0, 0, Ht * 0.5, Ht * 0.5)
  return { mesh = m, far = far, parts = parts, farparts = farparts, radius = (o.size or 2.1) * 1.4 }
end

return T
