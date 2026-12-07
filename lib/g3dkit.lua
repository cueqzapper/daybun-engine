-- dg.lib("g3dkit") – Bausteine für echte Polygone mit Pixelkunst-Texturen (g3d.*, engine/src/dg_g3d.c).
-- @version 2
--
-- Modelle bauen (Würfel/Item-Box, Möhre, Splitter), drehende/wippende Pickups zeichnen, Splitter-Explosionen.
-- Gleich für alle Renderer: g3d.draw(id, a, b, c, …) mit a, b, c wie im sprite-Aufruf des Renderers (c = Höhe),
-- und für 2D-Spiele g3d.draw2d(id, x, y, größe, …). Nutzung:
--   local G3 = dg.lib("g3dkit", 1)
--   g3d.texture(1, "g3d_atlas")                         -- Texturseite 1 = Atlas (64×64, siehe ATLAS)
--   G3.box(10, { tex = 1, uv = G3.ATLAS.qbox, size = 1 }) -- Modell 10: "?"-Box, Kante 2·size
--   G3.pickup(10, x, y, 1.5, t, { scale = 2, shadow = 1 })
-- Atlas-Konvention (docs/ARCHITEKTUR.md §2.9 „g3d“): eine Seite 64×64 aus vier 32×32-Feldern, UV in Texeln {x, y, w, h}.
-- Vertrag: Versionen nur additiv (neue Funktionen); Verhalten bestehender Funktionen bleibt (Replays, Golden Frames).
-- Version 2 (2026-10-01): G.extrude (2D-Umriss -> Körper mit Vorder-/Rückseite und Rand), G.heart (Herzcontainer).

local G = { version = 2 }
local cos, sin, pi, floor, random = math.cos, math.sin, math.pi, math.floor, math.random
local TAU = pi * 2

-- Feldlage im Standard-Atlas art/g3d_atlas.png (engine/art_src/g3d/build_atlas.py)
G.ATLAS = { qbox = { 0, 0, 32, 32 }, carrot = { 32, 0, 32, 32 }, gold = { 0, 32, 32, 32 }, leaf = { 32, 32, 32, 32 } }

-- Viereck mit Außennormale n (Einheitsachse), Mitte c, halbe Kante h; "oben" der Textur = up. Ecken: oben links,
-- oben rechts, unten rechts, unten links (so wie uv = {x, y, w, h} sie belegt) – von außen gesehen aufrecht.
local function quad(v, f, c, n, up, h, opt)
  local r = { n[2] * up[3] - n[3] * up[2], n[3] * up[1] - n[1] * up[3], n[1] * up[2] - n[2] * up[1] }   -- n × up
  local base = #v // 3
  local corners = { { -1, 1 }, { 1, 1 }, { 1, -1 }, { -1, -1 } }
  for _, k in ipairs(corners) do
    for a = 1, 3 do v[#v + 1] = c[a] + (r[a] * k[1] + up[a] * k[2]) * h end
  end
  local face = { base + 1, base + 2, base + 3, base + 4 }
  for kk, vv in pairs(opt) do face[kk] = vv end
  f[#f + 1] = face
end

-- G.box(id, {size=1, tex=, uv={x,y,w,h} (alle Seiten) | uvs={vorn, hinten, links, rechts, oben, unten}, c=farbe,
--   bright=false}) -> radius. Würfel mit Kante 2·size um den Ursprung; jede Seite trägt ihr Texturfeld aufrecht.
function G.box(id, o)
  o = o or {}
  local h = o.size or 1
  local v, f = {}, {}
  local X, Y, Z = { 1, 0, 0 }, { 0, 1, 0 }, { 0, 0, 1 }
  local nX, nY, nZ = { -1, 0, 0 }, { 0, -1, 0 }, { 0, 0, -1 }
  local sides = { { X, Z }, { nX, Z }, { nY, Z }, { Y, Z }, { Z, X }, { nZ, nX } }
  for i, s in ipairs(sides) do
    local n = s[1]
    quad(v, f, { n[1] * h, n[2] * h, n[3] * h }, n, s[2], h,
      { c = o.c, tex = o.tex, uv = (o.uvs and o.uvs[i]) or o.uv, bright = o.bright })
  end
  return g3d.mesh(id, v, f)
end

-- G.carrot(id, {tex=, skin=ATLAS.carrot, leaf=ATLAS.leaf, sides=6, len=1, c=farbe, leafc=farbe}) -> radius.
-- Möhre mit der Spitze nach unten (−z), Blätter nach oben; Länge über alles ≈ 2.3·len, Mitte im Ursprung.
-- Ohne tex: flach schattiert in Möhrenfarben.
function G.carrot(id, o)
  o = o or {}
  local N, L = o.sides or 6, o.len or 1
  local skin, leaf = o.skin or G.ATLAS.carrot, o.leaf or G.ATLAS.leaf
  local tex = o.tex
  local v, f = {}, {}
  local function vert(x, y, z) v[#v + 1] = x * L; v[#v + 1] = y * L; v[#v + 1] = z * L; return #v // 3 end
  local zt, zm, zb = 0.55, -0.05, -1.25   -- Deckel, Bauch, Spitze
  local rt, rm = 0.42, 0.34
  local top, mid = {}, {}
  for i = 0, N - 1 do
    local a = i * TAU / N
    top[i] = vert(cos(a) * rt, sin(a) * rt, zt)
    mid[i] = vert(cos(a + pi / N) * rm, sin(a + pi / N) * rm, zm)
  end
  local tip = vert(0, 0, zb)
  local sx, sy, sw, sh = skin[1], skin[2], skin[3], skin[4]
  local body = o.c or (tex and 0xffffff or 0xff8a1e)
  for i = 0, N - 1 do
    local j = (i + 1) % N
    local u0, u1 = sx + sw * i / N, sx + sw * (i + 1) / N
    local um = (u0 + u1) * 0.5
    -- oberer Ring -> Bauch: zwei Dreiecke (die Ringe sind gegeneinander verdreht)
    f[#f + 1] = { top[i], top[j], mid[i], c = body, tex = tex, uv = { u0, sy, u1, sy, um, sy + sh * 0.45 } }
    f[#f + 1] = { mid[i], top[j], mid[j], c = body, tex = tex, uv = { um, sy + sh * 0.45, u1, sy, um + sw / N, sy + sh * 0.45 } }
    -- Bauch -> Spitze
    f[#f + 1] = { mid[i], mid[j], tip, c = body, tex = tex, uv = { um, sy + sh * 0.45, um + sw / N, sy + sh * 0.45, um + sw / N * 0.5, sy + sh } }
  end
  -- Deckel (Fächer aus Vierecken/Dreiecken), etwas dunkler
  local capc = o.capc or (tex and 0xd8c0a8 or 0xf0731f)
  for i = 1, N - 2, 2 do
    local k = i + 1 < N - 1 and i + 2 or nil
    local cu = function(q) local a = q * TAU / N; return sx + sw * (0.5 + 0.4 * cos(a)), sy + sh * (0.5 + 0.4 * sin(a)) end
    local a0, b0 = cu(0)
    local a1, b1 = cu(i)
    local a2, b2 = cu(i + 1)
    if k then
      local a3, b3 = cu(k)
      f[#f + 1] = { top[0], top[i], top[i + 1], top[k], c = capc, tex = tex, uv = { a0, b0, a1, b1, a2, b2, a3, b3 } }
    else
      f[#f + 1] = { top[0], top[i], top[i + 1], c = capc, tex = tex, uv = { a0, b0, a1, b1, a2, b2 } }
    end
  end
  -- Blätter: drei schmale, beidseitige Vierecke vom Deckel nach oben außen
  local lc = o.leafc or (tex and 0xffffff or 0x3fcf9f)
  local lx, ly, lw, lh = leaf[1], leaf[2], leaf[3], leaf[4]
  for i = 0, 2 do
    local a = i * TAU / 3 + 0.4
    local ca, sa = cos(a), sin(a)
    local tilt, hgt = (i == 1) and 0.18 or 0.42, (i == 1) and 1.05 or 0.85
    local w = 0.16
    local b1 = vert(-sa * w, ca * w, zt - 0.02)
    local b2 = vert(sa * w, -ca * w, zt - 0.02)
    local t2 = vert(ca * tilt + sa * w * 1.6, sa * tilt - ca * w * 1.6, zt + hgt)
    local t1 = vert(ca * tilt - sa * w * 1.6, sa * tilt + ca * w * 1.6, zt + hgt)
    f[#f + 1] = { t1, t2, b2, b1, c = lc, two = true, tex = tex, uv = { lx + lw * 0.3, ly, lw * 0.4, lh } }
  end
  return g3d.mesh(id, v, f)
end

-- G.shards(first_id, {tex=, uv=ATLAS.qbox, size=1, c=}) -> Anzahl (4). Vier Splitter einer Box-Seite (Dreiecke aus den
-- Diagonalen, beidseitig, je um ihren Schwerpunkt) als Modelle first_id .. first_id + 3.
function G.shards(first, o)
  o = o or {}
  local h = o.size or 1
  local x, y, w, hh = table.unpack(o.uv or G.ATLAS.qbox)
  local C = { 0, 0 }
  local P = { { -h, h }, { h, h }, { h, -h }, { -h, -h } }       -- (y, z) der Ecken in der Ebene x = 0
  local T = { { x, y }, { x + w, y }, { x + w, y + hh }, { x, y + hh } }
  for k = 1, 4 do
    local a, b = P[k], P[k % 4 + 1]
    local cy, cz = (a[1] + b[1] + C[1]) / 3, (a[2] + b[2] + C[2]) / 3
    local v = { 0, a[1] - cy, a[2] - cz, 0, b[1] - cy, b[2] - cz, 0, C[1] - cy, C[2] - cz }
    local ta, tb = T[k], T[k % 4 + 1]
    g3d.mesh(first + k - 1, v, { { 1, 2, 3, c = o.c, two = true, tex = o.tex, uv = { ta[1], ta[2], tb[1], tb[2], x + w / 2, y + hh / 2 } } })
  end
  return 4
end

-- Drehen und Wippen eines Pickups (t = Spieltakt): yaw, Höhenversatz
function G.spin(t, speed, phase) return (t * (speed or 0.05) + (phase or 0)) % TAU end
function G.bob(t, amp, speed, phase) return sin(t * (speed or 0.08) + (phase or 0)) * (amp or 0.5) end

-- G.pickup(id, a, b, c, t, {speed=0.05, phase=0, bob=0.5, bobspeed=0.08, tilt=0, …g3d.draw-Optionen}) – drehend und wippend
-- anmelden (Welt-Renderer). Die Optionstabelle darf wiederverwendet werden (yaw/pitch werden überschrieben).
function G.pickup(id, a, b, c, t, o)
  o = o or {}
  local ph = o.phase or 0
  o.yaw = G.spin(t, o.speed, ph)
  o.pitch = o.tilt or 0
  g3d.draw(id, a, b, c + G.bob(t, o.bob, o.bobspeed, ph), o)
end

-- G.pickup2d(id, x, y, größe, t, {…wie pickup}) – dasselbe sofort im Bildschirmraum (2D-Spiele, g3d.draw2d)
function G.pickup2d(id, x, y, size, t, o)
  o = o or {}
  local ph = o.phase or 0
  o.yaw = G.spin(t, o.speed, ph)
  o.pitch = o.tilt or 0
  g3d.draw2d(id, x, y - G.bob(t, o.bob, o.bobspeed, ph) * size, size, o)
end

-- Splitter-Explosion: G.burst(liste, first_id, a, b, c, {n=8, speed=0.6, up=0.9, scale=1, life=50, kinds=4})
-- legt Teile in liste an; G.step(liste, {gravity=0.05, ground=0, bounce=0.35}) bewegt sie; G.draw_parts(liste [, opts])
-- meldet sie bei g3d.draw an (blinken am Lebensende). Achsen a, b waagrecht, c = Höhe (wie g3d.draw).
function G.burst(list, first, a, b, c, o)
  o = o or {}
  local n, sp, up = o.n or 8, o.speed or 0.6, o.up or 0.9
  for i = 1, n do
    local ang = (i / n) * TAU + random() * 0.6
    local s = sp * (0.6 + random() * 0.6)
    list[#list + 1] = {
      id = first + (i - 1) % (o.kinds or 4), a = a, b = b, c = c,
      va = cos(ang) * s, vb = sin(ang) * s, vc = up * (0.6 + random() * 0.7),
      yaw = random() * TAU, pitch = random() * TAU, roll = random() * TAU,
      wy = (random() - 0.5) * 0.5, wp = (random() - 0.5) * 0.5, wr = (random() - 0.5) * 0.5,
      scale = (o.scale or 1) * (0.8 + random() * 0.4), life = (o.life or 50) + floor(random() * 15), tint = o.tint,
    }
  end
end

function G.step(list, o)
  o = o or {}
  local g, ground, bounce = o.gravity or 0.05, o.ground or 0, o.bounce or 0.35
  for i = #list, 1, -1 do
    local p = list[i]
    p.a, p.b, p.c = p.a + p.va, p.b + p.vb, p.c + p.vc
    p.vc = p.vc - g
    p.yaw, p.pitch, p.roll = p.yaw + p.wy, p.pitch + p.wp, p.roll + p.wr
    if p.c < ground then
      p.c, p.vc = ground, -p.vc * bounce
      p.va, p.vb, p.wy, p.wp, p.wr = p.va * 0.6, p.vb * 0.6, p.wy * 0.5, p.wp * 0.5, p.wr * 0.5
    end
    p.life = p.life - 1
    if p.life <= 0 then table.remove(list, i) end
  end
end

local PART_OPT = {}
function G.draw_parts(list, o)
  local q = PART_OPT
  for _, p in ipairs(list) do
    if p.life > 12 or p.life % 4 < 2 then
      q.yaw, q.pitch, q.roll, q.scale = p.yaw, p.pitch, p.roll, p.scale
      q.tint, q.tintamt = p.tint, p.tint and 90 or 0
      q.outline, q.alpha = o and o.outline, o and o.alpha
      g3d.draw(p.id, p.a, p.b, p.c, q)
    end
  end
end

-- --- Version 2 ---------------------------------------------------------------------------------------------------
-- Fläche so ordnen, dass (v2 − v1) × (v3 − v1) nach außen zeigt (wie G.box); out = gewünschte Außenrichtung
local function orient(v, face, out)
  local function p(i) local k = (face[i] - 1) * 3; return v[k + 1], v[k + 2], v[k + 3] end
  local x1, y1, z1 = p(1)
  local x2, y2, z2 = p(2)
  local x3, y3, z3 = p(3)
  local ax, ay, az, bx, by, bz = x2 - x1, y2 - y1, z2 - z1, x3 - x1, y3 - y1, z3 - z1
  local nx, ny, nz = ay * bz - az * by, az * bx - ax * bz, ax * by - ay * bx
  if nx * out[1] + ny * out[2] + nz * out[3] < 0 then
    local n = #face
    for i = 1, n // 2 do face[i], face[n + 1 - i] = face[n + 1 - i], face[i] end
    if face.uv then
      local uv, r = face.uv, {}
      for i = 1, n do local j = n + 1 - i; r[(i - 1) * 2 + 1], r[(i - 1) * 2 + 2] = uv[(j - 1) * 2 + 1], uv[(j - 1) * 2 + 2] end
      face.uv = r
    end
  end
  return face
end

-- G.extrude(id, umriss, tiefe, {tex=, uv={x,y,w,h} (Vorder-/Rückseite: Umriss-Rechteck -> Feld), side_uv={x,y,w,h},
--   c=, side_c=, back_c=, center={y,z}, bright=}) -> radius. umriss = {y1, z1, y2, z2, …} in der Bildebene (y rechts,
-- z oben; Blick entlang +x wie bei g3d.draw2d), sternförmig um center (Fächer). Vorderseite schaut zum Betrachter (−x).
function G.extrude(id, pts, depth, o)
  o = o or {}
  local n = #pts // 2
  local d = (depth or 0.3) * 0.5
  local cy, cz = (o.center and o.center[1]) or 0, (o.center and o.center[2]) or 0
  local miny, maxy, minz, maxz = 1e9, -1e9, 1e9, -1e9
  for i = 1, n do
    local y, z = pts[i * 2 - 1], pts[i * 2]
    miny, maxy, minz, maxz = math.min(miny, y), math.max(maxy, y), math.min(minz, z), math.max(maxz, z)
  end
  local uv = o.uv
  local function fuv(y, z)
    if not uv then return 0, 0 end
    return uv[1] + (y - miny) / (maxy - miny) * uv[3], uv[2] + (maxz - z) / (maxz - minz) * uv[4]
  end
  local v, f = {}, {}
  local function vert(x, y, z) v[#v + 1] = x; v[#v + 1] = y; v[#v + 1] = z; return #v // 3 end
  local cf, cb = vert(-d, cy, cz), vert(d, cy, cz)
  local fr, bk = {}, {}
  for i = 1, n do fr[i] = vert(-d, pts[i * 2 - 1], pts[i * 2]); bk[i] = vert(d, pts[i * 2 - 1], pts[i * 2]) end
  local cu, cv = fuv(cy, cz)
  -- Umfang für die Rand-UVs
  local per, acc = 0, { 0 }
  for i = 1, n do
    local j = i % n + 1
    local dy, dz = pts[j * 2 - 1] - pts[i * 2 - 1], pts[j * 2] - pts[i * 2]
    per = per + math.sqrt(dy * dy + dz * dz)
    acc[i + 1] = per
  end
  local su = o.side_uv
  for i = 1, n do
    local j = i % n + 1
    local yi, zi, yj, zj = pts[i * 2 - 1], pts[i * 2], pts[j * 2 - 1], pts[j * 2]
    local ui, vi = fuv(yi, zi)
    local uj, vj = fuv(yj, zj)
    f[#f + 1] = orient(v, { cf, fr[i], fr[j], c = o.c, tex = o.tex, uv = uv and { cu, cv, ui, vi, uj, vj } or nil, bright = o.bright }, { -1, 0, 0 })
    f[#f + 1] = orient(v, { cb, bk[j], bk[i], c = o.back_c or o.c, tex = o.tex, uv = uv and { cu, cv, uj, vj, ui, vi } or nil, bright = o.bright }, { 1, 0, 0 })
    -- Rand: Außenrichtung senkrecht zur Kante in der Bildebene (vom Mittelpunkt weg)
    local my, mz = (yi + yj) * 0.5 - cy, (zi + zj) * 0.5 - cz
    local ey, ez = yj - yi, zj - zi
    local ny, nz = ez, -ey
    if ny * my + nz * mz < 0 then ny, nz = -ny, -nz end
    local sface = { fr[i], fr[j], bk[j], bk[i], c = o.side_c or o.c, tex = su and o.tex or nil, bright = o.bright }
    if su then
      local a, b = su[1] + su[3] * acc[i] / per, su[1] + su[3] * acc[i + 1] / per
      sface.uv = { a, su[2], b, su[2], b, su[2] + su[4], a, su[2] + su[4] }
    end
    f[#f + 1] = orient(v, sface, { 0, ny, nz })
  end
  return g3d.mesh(id, v, f)
end

-- G.heart(id, {size = 1, depth = 0.45, n = 20, tex=, uv=, side_uv=, c = 0xff3d9a, side_c = 0xffd23a}) -> radius.
-- Herz (Zelda-Herzcontainer) in der Bildebene, Höhe ≈ 2·size, Mitte im Ursprung; drehen mit yaw.
function G.heart(id, o)
  o = o or {}
  local s, n = (o.size or 1) / 16, o.n or 20
  local pts = {}
  for i = 0, n - 1 do
    local t = -i / n * TAU                      -- im Uhrzeigersinn (wie G.box von außen)
    local y = 16 * sin(t) ^ 3
    local z = 13 * cos(t) - 5 * cos(2 * t) - 2 * cos(3 * t) - cos(4 * t) + 2.5
    pts[#pts + 1] = y * s
    pts[#pts + 1] = z * s
  end
  return G.extrude(id, pts, (o.depth or 0.45) * (o.size or 1), { tex = o.tex, uv = o.uv, side_uv = o.side_uv,
    c = o.c or (o.tex and 0xffffff or 0xff3d9a), side_c = o.side_c or (o.side_uv and 0xffffff or 0xffd23a),
    back_c = o.back_c, center = { 0, 0.1 * (o.size or 1) }, bright = o.bright })
end

return G
