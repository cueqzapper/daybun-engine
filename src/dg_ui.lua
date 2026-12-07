-- dgcore – UI-Text: misst einen Text und wählt sofort eine ganzzahlige, pixelgenaue Stufe,
-- damit er in eine Box passt. Für Knöpfe, Menüs, Dialoge und Icon+Text in allen Spielen.
-- Läuft beim Spielstart in der Sandbox (wie Spielcode). Eingebettet als dg_ui_lua.h –
-- nach Änderungen: python engine/tests/ui/run.py --embed  und Desktop neu bauen.
--
-- Metrik der 5×7-Schrift (dg_gfx.c). Standard, identisch zu gfx.otext:
--   Vorschub 6 px je Glyphe (5 Tinte + 1 Lücke). Tintenbreite = gfx.textwidth * Stufe.
--   Umriss 1 px, Schatten 0 px seitlich und 1 px nach unten in der Umrissfarbe.
--   Sichtbare Zeilenhöhe = 7*Stufe + 3. Zeilen stoßen aneinander, ohne Überlappung.
-- Dicke, Schattenversatz, Verlauf und Animation sind optional und vergrößern die Box
-- um genau die Pixel, die sie brauchen. Stufe 1..8, nie gebrochen.
--
-- Animationen lesen opts.t (Tick), nicht die Uhr. Damit bleibt ein Standbild bestimmt.
--   reveal, blink, pulse, shake, bob, slide, fade, rainbow, wave, flash

local gfx = gfx
local utf8 = utf8
local floor, max, min = math.floor, math.max, math.min
local textwidth = gfx.textwidth
local screen = gfx.screen
local concat = table.concat

local MAX_SCALE = 8
local MAX_LINES = 256
local GLYPH_INK = 5  -- eine Glyphe, Stufe 1
local MAX_GROW = 4
local MAX_SHADOW = 8

local function num(v, def)
  if type(v) ~= "number" or v ~= v or v > 1e9 or v < -1e9 then return def end
  return floor(v)
end

-- Animations-Tick. Ganze Zahlen bleiben erhalten (ein Spiel zählt leicht über 1e9),
-- Kommazahlen nur bis 2^53, darüber ist der Tick nicht mehr eindeutig.
local function tick(v)
  if math.type(v) == "integer" then
    if v < 0 then return 0 end
    return v
  end
  if type(v) ~= "number" or v ~= v or v < 0 or v > 9007199254740992 then return 0 end
  return floor(v)
end

local function clamp_scale(v)
  v = num(v, 1)
  if v < 1 then v = 1 end
  if v > MAX_SCALE then v = MAX_SCALE end
  return v
end

local function clamp_i(v, lo, hi, def)
  v = num(v, def)
  if v < lo then v = lo end
  if v > hi then v = hi end
  return v
end

-- 0 ist Schwarz und darf nicht zur Vorgabe werden. "#rrggbb" wie gfx.*.
local function color_int(v, def)
  local tv = type(v)
  if tv == "number" then
    if v ~= v or v < 0 or v > 0xffffff then return def end
    return floor(v)
  end
  if tv == "string" then
    local h = v:match("^#?([0-9A-Fa-f]+)$")
    if h and #h <= 6 then
      local n = tonumber(h, 16)
      if n then return n end
    end
  end
  return def
end

-- Division gegen 0, wie der C-Renderer mischt. Negative Werte runden nicht nach unten.
local function toward0(n, t)
  if n < 0 then return -((-n) * t // 255) end
  return n * t // 255
end

local function lerp_color(a, b, t)
  if t <= 0 then return a end
  if t >= 255 then return b end
  local ar, ag, ab = (a >> 16) & 255, (a >> 8) & 255, a & 255
  local br, bg, bb = (b >> 16) & 255, (b >> 8) & 255, b & 255
  return ((ar + toward0(br - ar, t)) << 16)
       | ((ag + toward0(bg - ag, t)) << 8)
       | (ab + toward0(bb - ab, t))
end

-- --- Chrom: Umriss, Schatten, Welle. Standard = gfx.otext. ------------------------------------

local function chrome_of(opts)
  opts = opts or {}
  local grow = 0
  if opts.outline ~= false and opts.outline_px ~= 0 then
    grow = clamp_i(opts.outline_px == nil and 1 or opts.outline_px, 0, MAX_GROW, 1)
  end
  local shadow_on = opts.shadow ~= false
  local shx, shy = 0, 0
  if shadow_on then
    shx = clamp_i(opts.shadow_dx, -MAX_SHADOW, MAX_SHADOW, 0)
    shy = clamp_i(opts.shadow_dy, -MAX_SHADOW, MAX_SHADOW, 1)
  end
  local wave = 0
  if opts.anim == "wave" then
    wave = clamp_i(opts.amp, 0, 2, 1)
  end
  local function pos(v) return v > 0 and v or 0 end
  local function neg(v) return v < 0 and -v or 0 end
  return {
    grow = grow, shx = shx, shy = shy, shadow_on = shadow_on, wave = wave,
    line_gap = clamp_i(opts.line_gap, 0, 16, 0),
    pad_l = grow + neg(shx), pad_r = grow + pos(shx),
    pad_t = grow + neg(shy) + wave, pad_b = grow + pos(shy) + wave,
  }
end

local function line_px(scale, ch)
  return 7 * scale + ch.pad_t + ch.pad_b + (ch.line_gap or 0)
end

local function line_height(scale, opts)
  return line_px(clamp_scale(scale), chrome_of(opts))
end

-- Mit Stufe gemessen: Pixelschrift = textwidth(s) * scale (bitgleich), weiche Schrift (gfx.font, docs/engine/
-- SCHRIFT-HD.md) misst die proportionalen Glyphen genau bei dieser Stufe.
local function ink_px(s, scale)
  if s == nil or s == "" then return 0 end
  return textwidth(s, scale)
end

local function visual_w(ink, ch)
  if ink <= 0 then return 0 end
  return ink + ch.pad_l + ch.pad_r
end

-- --- Glyphen, Byte für Byte wie next_cp in dg_gfx.c ------------------------------------------
-- UTF-8: ein Startbyte nimmt seine Folgebytes, solange es welche sind (C2–DF eins, E0–EF zwei,
-- F0–F4 drei). Ein ungültiges Byte ist eine Glyphe für sich (in C eine leere Zelle).
-- Ein Nullbyte beendet den C-String, also auch die Messung.

local function take_glyph(s, i)
  local n = #s
  if i > n then return nil, i end
  local c = s:byte(i)
  if c == 0 then return nil, i end
  local need
  if c < 0x80 then need = 0
  elseif c >= 0xC2 and c <= 0xDF then need = 1
  elseif c >= 0xE0 and c <= 0xEF then need = 2
  elseif c >= 0xF0 and c <= 0xF4 then need = 3
  else return s:sub(i, i), i + 1 end
  local j = i + 1
  for _ = 1, need do
    if j > n or (s:byte(j) & 0xC0) ~= 0x80 then break end
    j = j + 1
  end
  return s:sub(i, j - 1), j
end

-- Zeilenumbruch ohne Leerzeichen (Japanisch, Chinesisch): zwischen zwei Zeichen darf
-- umbrochen werden, wenn eines davon ab U+3000 liegt (Startbyte E3 und höher). Satzzeichen,
-- die nicht am Zeilenanfang stehen dürfen, und öffnende Klammern am Zeilenende bleiben haften
-- (Kinsoku, vereinfacht).
local NO_START = {}
for ch in ("、。，．・：；？！ー）」』】〉》〕ぁぃぅぇぉっゃゅょゎァィゥェォッャュョヮヵヶ々〜…‥!?.,:;)]"):gmatch(utf8.charpattern) do
  NO_START[ch] = true
end
local NO_END = {}
for ch in ("（「『【〈《〔([“‘"):gmatch(utf8.charpattern) do NO_END[ch] = true end

local function wide(gs) return gs:byte(1) >= 0xE3 and #gs >= 3 end

local function cjk_break(a, b)
  if a == nil or b == nil or b == " " or a == " " then return false end
  if not (wide(a) or wide(b)) then return false end
  return not NO_START[b] and not NO_END[a]
end

local function glyphs(s)
  local g = {}
  if s == nil or s == "" then return g end
  local i = 1
  while i <= #s do
    local gs, j = take_glyph(s, i)
    if not gs or j <= i then break end
    g[#g + 1] = gs
    i = j
  end
  return g
end

local function join(g, a, b)
  if b < a then return "" end
  return concat(g, "", a, b)
end

-- Umbruch einer Zeile ohne Newlines. Weich an Leerzeichen, zwischen CJK-Zeichen, hart mitten
-- im Wort, wenn ein Wort allein nicht passt. Weiche Trennung verwirft das trennende Leerzeichen.
local function wrap_glyphs(g, max_ink, scale)
  local lines = {}
  local i, n = 1, #g
  while i <= n do
    if ink_px(g[i], scale) > max_ink then return nil end
    local lo, hi, best = i, n, i
    while lo <= hi do
      local mid = (lo + hi) // 2
      if ink_px(join(g, i, mid), scale) <= max_ink then best, lo = mid, mid + 1 else hi = mid - 1 end
    end
    local break_at, soft = best, false
    if best < n then
      if g[best + 1] == " " and g[best] ~= " " then
        soft = true   -- das letzte Wort passt genau, das Leerzeichen danach fällt weg
      else
        local sp, cj
        for k = best, i, -1 do
          if g[k] == " " then sp = k break end
          if cjk_break(g[k], g[k + 1]) then cj = k break end
        end
        if sp and sp > i then
          local t = sp - 1
          while t >= i and g[t] == " " do t = t - 1 end
          if t >= i then break_at, soft = t, true end
        elseif cj then
          break_at = cj
        elseif g[best + 1] == " " then
          soft = true
        end
      end
    end
    lines[#lines + 1] = { text = join(g, i, break_at), i0 = i }
    i = break_at + 1
    if soft then
      while i <= n and g[i] == " " do i = i + 1 end
    end
  end
  return lines
end

-- Ein \n erzwingt eine neue Zeile; \n\n eine leere Zeile. Ein einzelnes \n am Ende
-- erzeugt keine zusätzliche Leerzeile. Ab MAX_LINES ist der Rest abgeschnitten.
local function flow(text, max_ink, scale)
  if text == "" then return {}, false, false end
  local lines, truncated = {}, false
  local pos, n = 1, #text
  while true do
    if #lines >= MAX_LINES then truncated = true break end
    local nl = text:find("\n", pos, true)
    local pend = nl and (nl - 1) or n
    local para = text:sub(pos, pend)
    if para == "" then
      lines[#lines + 1] = { text = "", byte = pos }
    else
      local g = glyphs(para)
      local wrapped = wrap_glyphs(g, max_ink, scale)
      if not wrapped then return nil, true, false end
      local acc, offsets = 1, {}
      for gi, gs in ipairs(g) do offsets[gi] = acc; acc = acc + #gs end
      for _, ln in ipairs(wrapped) do
        if #lines >= MAX_LINES then truncated = true break end
        lines[#lines + 1] = { text = ln.text, byte = pos + offsets[ln.i0] - 1 }
      end
      if truncated then break end
    end
    if not nl then break end
    pos = nl + 1
    if pos > n then break end
  end
  return lines, false, truncated
end

local function ellipsize(s, max_ink, scale)
  s = (s:gsub("\n", " "))
  local function fits(t) return t == "" or ink_px(t, scale) <= max_ink end
  local dots = "..."
  if not fits(dots) then
    if fits("..") then dots = ".."
    elseif fits(".") then dots = "."
    else return nil end
  end
  if fits(s) then return s end
  local g = glyphs(s)
  local lo, hi, best = 0, #g, 0
  while lo <= hi do
    local mid = (lo + hi) // 2
    if fits(join(g, 1, mid) .. dots) then best, lo = mid, mid + 1 else hi = mid - 1 end
  end
  return join(g, 1, best) .. dots
end

local function layout_lines(text, max_ink, scale, max_lines, do_ellipsis)
  if text == "" then return {}, false, false end
  if max_lines < 1 or max_ink < GLYPH_INK * scale then
    if do_ellipsis and max_lines >= 1 then
      local e = ellipsize(text, max_ink, scale)
      if e and e ~= "" then return { e }, true, true end
    end
    return {}, true, false
  end
  local flowed, failed, truncated = flow(text, max_ink, scale)
  if failed or not flowed then
    if do_ellipsis then
      local e = ellipsize(text, max_ink, scale)
      if e and e ~= "" then return { e }, true, true end
    end
    return {}, true, false
  end
  if not truncated and #flowed <= max_lines then
    local ls = {}
    for i, ln in ipairs(flowed) do ls[i] = ln.text end
    return ls, false, false
  end
  local ls = {}
  local keep = max_lines - 1
  for i = 1, keep do
    if flowed[i] then ls[i] = flowed[i].text end
  end
  if do_ellipsis and flowed[max_lines] then
    local rest = text:sub(flowed[max_lines].byte)
    local e = ellipsize(rest, max_ink, scale)
    if e and e ~= "" then ls[max_lines] = e return ls, true, true end
  elseif flowed[max_lines] then
    ls[max_lines] = flowed[max_lines].text
  end
  return ls, true, false
end

local function bounds(lines, scale, ch)
  local w, ink = 0, 0
  for _, line in ipairs(lines) do
    local iw = ink_px(line, scale)
    local vw = visual_w(iw, ch)
    if vw > w then w = vw end
    if iw > ink then ink = iw end
  end
  if #lines == 0 then return 0, 0, 0 end
  return w, #lines * line_px(scale, ch), ink
end

-- --- Icon -------------------------------------------------------------------------------------------------

local function make_icon(spec, scale)
  if spec == nil then return nil end
  local name, w, h
  if type(spec) == "string" then
    name = spec
  elseif type(spec) == "table" then
    name, w, h = spec.name, spec.w, spec.h
  else
    error("ui: icon muss ein Name oder eine Tabelle sein", 3)
  end
  if type(name) == "string" and (w == nil or h == nil or w == 0 or h == 0) then
    local sw, sh = gfx.size(name)
    if sw > 0 and sh > 0 then w, h = sw, sh end
  end
  w, h = num(w or 7, 7), num(h or 7, 7)
  if w < 1 then w = 1 end
  if h < 1 then h = 1 end
  local missing = true
  if type(name) == "string" then
    local sw = gfx.size(name)
    missing = sw == 0
  else
    name = nil
  end
  return { name = name, w = w * scale, h = h * scale, nat_w = w, nat_h = h, scale = scale, missing = missing }
end

-- --- Stufe wählen -----------------------------------------------------------------------------------------

local function limits(opts)
  local mode = (opts.mode == "fill") and "fill" or "shrink"
  local min_s = clamp_scale(opts.min or 1)
  local pref = clamp_scale(opts.scale or 2)
  local max_s = clamp_scale(opts.max or (mode == "fill" and 5 or pref))
  if mode == "shrink" and max_s > pref then max_s = pref end
  if max_s < min_s then max_s = min_s end
  return min_s, max_s, pref
end

local function align_of(v, a, b, c, def)
  if v == a or v == b or v == c then return v end
  return def
end

local function colors_of(opts)
  local color = 0xffffff
  if opts.color ~= nil then color = color_int(opts.color, 0xffffff) end
  local on = opts.outline ~= false and opts.outline_px ~= 0
  local outline = 0x2a1030
  if on and opts.outline ~= nil then outline = color_int(opts.outline, 0x2a1030) end
  local shadow_on = opts.shadow ~= false
  local shadow = 0
  if shadow_on then
    if opts.shadow == nil then
      if on then shadow = outline else shadow = 0x1A1C2C end
    else
      shadow = color_int(opts.shadow, 0x1A1C2C)
    end
  end
  local c2, grad = color, 0
  if type(opts.gradient) == "table" then
    color = color_int(opts.gradient[1], color)
    c2 = color_int(opts.gradient[2], color)
    if opts.gradient_dir == "v" then grad = 2
    elseif opts.gradient_dir == "glyph" then grad = 3
    else grad = 1 end
  end
  if opts.anim == "flash" then
    local t = tick(opts.t)
    local p = t % 8
    if p > 4 then p = 8 - p end
    local amt = p * 48
    if amt > 255 then amt = 255 end
    color = lerp_color(color, 0xffffff, amt)
    c2 = lerp_color(c2, 0xffffff, amt)
  end
  if opts.anim == "rainbow" then grad = 0 end
  return color, outline, on, shadow, shadow_on, c2, grad
end

local function anim_alpha(opts)
  local a = opts.alpha == nil and 255 or num(opts.alpha, 255)
  if a < 0 then a = 0 end
  if a > 255 then a = 255 end
  local t = tick(opts.t)
  local anim = opts.anim
  if anim == "blink" then
    local period = num(opts.frames, 8)
    if period < 1 then period = 1 end
    if (t // period) % 2 == 1 then return 0 end
  elseif anim == "pulse" then
    local p = t % 8
    if p > 4 then p = 8 - p end
    a = a - p * 32
    if a < 0 then a = 0 end
  elseif anim == "fade" then
    local frames = num(opts.frames, 8)
    if frames < 1 then frames = 1 end
    if t < frames then a = a * t // frames end
  end
  return a
end

local function anim_shift(vx, vy, vw, vh, bw, bh, opts)
  local anim = opts.anim
  if anim ~= "shake" and anim ~= "bob" and anim ~= "slide" then return 0, 0 end
  local t = tick(opts.t)
  local amp = clamp_i(opts.amp, 0, 4, 1)
  local dx, dy = 0, 0
  if anim == "shake" then
    local seq = {
      {1, 0}, {1, 1}, {0, 1}, {-1, 1},
      {-1, 0}, {-1, -1}, {0, -1}, {1, -1},
    }
    local p = seq[(t % 8) + 1]
    dx, dy = p[1] * amp, p[2] * amp
  elseif anim == "bob" then
    local seq = {0, 1, 0, -1}
    dy = seq[(t % 4) + 1] * amp
  else
    local frames = num(opts.frames, 8)
    if frames < 1 then frames = 1 end
    local u = t >= frames and frames or t
    local rest = frames - u
    local from = opts.from
    if from == "right" then dx = (bw - (vx + vw)) * rest // frames
    elseif from == "top" then dy = -vy * rest // frames
    elseif from == "bottom" then dy = (bh - (vy + vh)) * rest // frames
    else dx = -vx * rest // frames end
  end
  if dx < -vx then dx = -vx end
  local max_dx = bw - (vx + vw)
  if dx > max_dx then dx = max_dx end
  if dy < -vy then dy = -vy end
  local max_dy = bh - (vy + vh)
  if dy > max_dy then dy = max_dy end
  return dx, dy
end

local function apply_reveal(lines, opts, scale, line_x, text_y, line_h, ch, color)
  if opts.anim ~= "reveal" then return nil, nil end
  local t = tick(opts.t)
  local speed = num(opts.speed, 1)
  if speed < 1 then speed = 1 end
  local left = t * speed
  local show, caret = {}, nil
  for i, line in ipairs(lines) do
    local n = #glyphs(line)
    local take = left
    if take > n then take = n end
    if take < 0 then take = 0 end
    show[i] = take
    if not caret and left < n and line ~= "" then caret = { line = i, glyph = take } end
    left = left - take
  end
  local caret_px = nil
  if caret and (t % 8) < 4 then
    local i = caret.line
    local gx = line_x[i] + caret.glyph * 6 * scale
    if caret.glyph > 0 and gfx.font and gfx.font() then  -- weiche Schrift: hinter dem gezeigten Anfang
      gx = line_x[i] + ink_px(join(glyphs(lines[i]), 1, caret.glyph), scale) + scale
    end
    local gy = text_y + (i - 1) * line_h
    local gw, gh = scale, 7 * scale
    local vis_r = line_x[i] + ink_px(lines[i], scale) + ch.pad_r
    if gx + gw <= vis_r then
      caret_px = { x = gx, y = gy, w = gw, h = gh, color = color }
    end
  end
  return show, caret_px
end

-- Eine Stufe durchrechnen. Die Geometrie liegt in der Box; was nicht passt, fällt weg.
local function compose(text, bw, bh, scale, opts)
  bw, bh = max(0, num(bw, 0)), max(0, num(bh, 0))
  scale = clamp_scale(scale)
  local align = align_of(opts.align, "left", "center", "right", "left")
  local valign = align_of(opts.valign, "top", "middle", "bottom", "top")
  local do_ellipsis = opts.ellipsis ~= false
  local ch = chrome_of(opts)
  local color, outline, outline_on, shadow, shadow_on, color2, grad = colors_of(opts)
  local alpha = anim_alpha(opts)

  local function attempt(icon)
    local gap = (icon and text ~= "") and scale or 0
    local budget = bw - (icon and icon.w or 0) - gap
    local max_ink = budget - ch.pad_l - ch.pad_r
    local lh = line_px(scale, ch)
    local max_lines = lh > 0 and floor(bh / lh) or 0
    if max_lines > MAX_LINES then max_lines = MAX_LINES end
    local lines, cut, did_ell = layout_lines(text, max_ink, scale, max_lines, do_ellipsis)
    local tw, th, ink = bounds(lines, scale, ch)
    local row_gap = (icon and #lines > 0) and gap or 0
    local iw = icon and icon.w or 0
    local ih = icon and icon.h or 0
    local row_w = iw + row_gap + tw
    local row_h = max(ih, th)
    return {
      lines = lines, cut = cut, ellipsis = did_ell, tw = tw, th = th, ink = ink,
      gap = row_gap, row_w = row_w, row_h = row_h, icon = icon, lh = lh,
    }
  end

  local icon = make_icon(opts.icon, scale)
  local a = attempt(icon)
  local dropped = false
  local function fits_row(r) return r.row_w <= bw and r.row_h <= bh end
  if not fits_row(a) and icon then
    dropped = true
    a = attempt(nil)
  end
  if not fits_row(a) then
    a = {
      lines = {}, cut = true, ellipsis = false, tw = 0, th = 0, ink = 0,
      gap = 0, row_w = 0, row_h = 0, icon = nil, lh = line_px(scale, ch),
    }
  end
  if dropped then a.cut = true end

  local row_w, row_h = a.row_w, a.row_h
  local row_x, row_y = 0, 0
  if align == "right" then row_x = bw - row_w
  elseif align == "center" then row_x = (bw - row_w) // 2 end
  if valign == "bottom" then row_y = bh - row_h
  elseif valign == "middle" then row_y = (bh - row_h) // 2 end
  if row_x < 0 then row_x = 0 end
  if row_y < 0 then row_y = 0 end

  local col_x = row_x + (a.icon and a.icon.w or 0) + a.gap
  local col_w = a.tw
  local line_x = {}
  for i, line in ipairs(a.lines) do
    local vw = visual_w(ink_px(line, scale), ch)
    local left = col_x
    if align == "right" then left = col_x + col_w - vw
    elseif align == "center" then left = col_x + (col_w - vw) // 2 end
    line_x[i] = left + (vw > 0 and ch.pad_l or 0)
  end
  local text_top = row_y + (row_h - a.th) // 2
  local text_y = text_top + (a.th > 0 and ch.pad_t or 0)
  local icon_out = nil
  if a.icon and row_h > 0 then
    icon_out = {
      name = a.icon.name, w = a.icon.w, h = a.icon.h, scale = a.icon.scale, missing = a.icon.missing,
      x = row_x, y = row_y + (row_h - a.icon.h) // 2,
    }
  end

  local shift_x, shift_y = 0, 0
  if row_w > 0 and row_h > 0 then
    shift_x, shift_y = anim_shift(row_x, row_y, row_w, row_h, bw, bh, opts)
  end
  local show, caret = apply_reveal(a.lines, opts, scale, line_x, text_y, a.lh, ch, color)
  local phase = tick(opts.t) % 256
  local outline_field = false
  if outline_on then outline_field = outline end

  local ok = not a.cut and not dropped and fits_row({ row_w = row_w, row_h = row_h })
  return {
    scale = scale, ok = ok, overflow = not ok, ellipsis = a.ellipsis and #a.lines > 0,
    lines = a.lines, line_x = line_x, text_y = text_y, line_h = a.lh,
    ink_w = a.ink, w = row_w, h = row_h,
    vis_x = row_x, vis_y = row_y, vis_w = row_w, vis_h = row_h,
    icon = icon_out, color = color, outline = outline_field,
    align = align, valign = valign,
    pad_l = ch.pad_l, pad_r = ch.pad_r, pad_t = ch.pad_t, pad_b = ch.pad_b,
    shift_x = shift_x, shift_y = shift_y, alpha = alpha, show = show, caret = caret,
    fx = {
      color = color, color2 = color2, grad = grad,
      outline = outline, grow = ch.grow,
      shadow = shadow, shadow_on = shadow_on, shx = ch.shx, shy = ch.shy,
      alpha = alpha, wave = ch.wave, phase = phase, rainbow = opts.anim == "rainbow",
    },
  }
end

local function fit(text, bw, bh, opts)
  if type(text) ~= "string" then error("ui: Text muss ein String sein", 2) end
  opts = opts or {}
  local min_s, max_s = limits(opts)
  local best, lo, hi = nil, min_s, max_s
  while lo <= hi do
    local mid = (lo + hi) // 2
    local L = compose(text, bw, bh, mid, opts)
    if L.ok then best, lo = L, mid + 1 else hi = mid - 1 end
  end
  if best then return best end
  return compose(text, bw, bh, min_s, opts)
end

-- Felder, die die Box verändern, müssen bei der gemeinsamen Stufe mitgezählt werden.
local function metric_opts(opts, extra)
  local o = extra or {}
  o.outline = opts.outline
  o.outline_px = opts.outline_px
  o.shadow = opts.shadow
  o.shadow_dx = opts.shadow_dx
  o.shadow_dy = opts.shadow_dy
  o.line_gap = opts.line_gap
  if opts.anim == "wave" then o.anim, o.amp = "wave", opts.amp end
  return o
end

local function shared(items, opts)
  if type(items) ~= "table" then error("ui.shared: Liste erwartet", 2) end
  opts = opts or {}
  local min_s, max_s = limits(opts)
  local best, lo, hi, found = min_s, min_s, max_s, false
  while lo <= hi do
    local mid = (lo + hi) // 2
    local all = true
    for _, it in ipairs(items) do
      local o = metric_opts(opts, {
        icon = it.icon or opts.icon, ellipsis = false, align = "left", valign = "top",
      })
      if not compose(it.text or "", it.w or 0, it.h or 0, mid, o).ok then all = false break end
    end
    if all then found, best, lo = true, mid, mid + 1 else hi = mid - 1 end
  end
  return found and best or min_s
end

-- --- Zeichnen ------------------------------------------------------------------------------------------------

local function use_otext(fx, nshow, ng)
  if not fx then return true end
  if fx.alpha ~= 255 or fx.grad ~= 0 or fx.rainbow or fx.wave ~= 0 then return false end
  if fx.grow ~= 1 or not fx.shadow_on or fx.shx ~= 0 or fx.shy ~= 1 then return false end
  if fx.shadow ~= fx.outline then return false end
  if nshow and nshow ~= ng then return false end
  return true
end

local function draw(L, x, y)
  if type(L) ~= "table" then error("ui.draw: Layout erwartet", 2) end
  x = num(x, 0) + (L.shift_x or 0)
  y = num(y, 0) + (L.shift_y or 0)
  local fx = L.fx
  local alpha = 255
  if fx and type(fx.alpha) == "number" then alpha = fx.alpha end
  local col = L.color
  if type(col) ~= "number" then col = 0xffffff end
  local ic = L.icon
  if ic and ic.w > 0 and ic.h > 0 and alpha > 0 then
    if ic.name and not ic.missing then
      local spr = { scale = ic.scale }
      if alpha < 255 then spr.alpha = alpha end
      gfx.spr(ic.name, x + ic.x, y + ic.y, spr)
    else
      gfx.rect(x + ic.x, y + ic.y, ic.w, ic.h, col, alpha)
    end
  end
  local outline = L.outline
  if type(outline) ~= "number" then outline = 0x2a1030 end
  local ty = y + (L.text_y or 0)
  local step = L.line_h or line_height(L.scale or 1)
  local scale = L.scale or 1
  for i, line in ipairs(L.lines or {}) do
    if line ~= "" then
      local nshow = nil
      if L.show then nshow = L.show[i] or 0 end
      if nshow ~= 0 then
        local px = x + (L.line_x[i] or 0)
        local py = ty + (i - 1) * step
        if fx and not use_otext(fx, nshow, #glyphs(line)) then
          gfx.ttext(line, px, py, {
            scale = scale, color = fx.color, color2 = fx.color2, grad = fx.grad,
            outline = fx.outline, grow = fx.grow,
            shadow = fx.shadow, shadow_on = fx.shadow_on and true or false,
            shadow_dx = fx.shx, shadow_dy = fx.shy,
            alpha = fx.alpha, reveal = nshow or -1,
            wave = fx.wave, phase = fx.phase, rainbow = fx.rainbow and true or false,
          })
        else
          gfx.otext(line, px, py, col, outline, scale)
        end
      end
    end
  end
  local caret = L.caret
  if caret and alpha > 0 then
    gfx.rect(x + caret.x, y + caret.y, caret.w, caret.h, caret.color, alpha)
  end
end

local function text(s, x, y, w, h, opts)
  local L = fit(s, w, h, opts)
  draw(L, x, y)
  return L
end

local function icon(name, x, y, scale)
  if type(name) ~= "string" then error("ui.icon: Name erwartet", 2) end
  scale = clamp_scale(scale or 1)
  local w, h = gfx.size(name)
  if w == 0 or h == 0 then w, h = 7, 7 end
  gfx.spr(name, num(x, 0), num(y, 0), { scale = scale })
  return w * scale, h * scale
end

local function panel(x, y, w, h, fill, border)
  x, y, w, h = num(x, 0), num(y, 0), num(w, 0), num(h, 0)
  if w <= 0 or h <= 0 then return end
  if fill == nil then fill = 0x241830 end
  gfx.rect(x, y, w, h, color_int(fill, 0x241830))
  if border == nil then border = 0xff7ad9 end
  border = color_int(border, 0xff7ad9)
  if w >= 2 and h >= 2 then
    gfx.rect(x, y, w, 1, border)
    gfx.rect(x, y + h - 1, w, 1, border)
    gfx.rect(x, y, 1, h, border)
    gfx.rect(x + w - 1, y, 1, h, border)
  end
end

local function copy_opts(opts)
  local t = {}
  if type(opts) == "table" then
    for k, v in pairs(opts) do t[k] = v end
  end
  return t
end

local function button(x, y, w, h, label, opts)
  if type(label) ~= "string" then error("ui.button: Text muss ein String sein", 2) end
  x, y, w, h = num(x, 0), num(y, 0), num(w, 0), num(h, 0)
  opts = opts or {}
  panel(x, y, w, h, opts.fill, opts.border)
  local o = copy_opts(opts)
  o.align = o.align or "center"
  o.valign = o.valign or "middle"
  local L = fit(label, max(0, w - 2), max(0, h - 2), o)
  draw(L, x + 1, y + 1)
  return L
end

local function stack(x, y, w, row_h, gap, labels, opts)
  if type(labels) ~= "table" then error("ui.stack: Liste erwartet", 2) end
  x, y, w, row_h, gap = num(x, 0), num(y, 0), num(w, 0), num(row_h, 0), num(gap, 0)
  opts = opts or {}
  local items = {}
  for i, label in ipairs(labels) do
    items[i] = { text = label, w = max(0, w - 2), h = max(0, row_h - 2), icon = opts.icon }
  end
  local scale = shared(items, opts)
  local o = copy_opts(opts)
  o.scale, o.min, o.max = scale, scale, scale
  o.align = o.align or "center"
  o.valign = o.valign or "middle"
  for i, label in ipairs(labels) do
    button(x, y + (i - 1) * (row_h + gap), w, row_h, label, o)
  end
  return scale
end

local function measure(text, scale, opts)
  if type(text) ~= "string" then error("ui.measure: Text muss ein String sein", 2) end
  scale = clamp_scale(scale or 1)
  local ch = chrome_of(opts)
  local ink = ink_px(text, scale)
  return {
    scale = scale, ink_w = ink, w = visual_w(ink, ch),
    h = text == "" and 0 or line_px(scale, ch),
    pad_l = ch.pad_l, pad_r = ch.pad_r, pad_t = ch.pad_t, pad_b = ch.pad_b,
  }
end

-- Eine einzelne Beschriftung an der bisherigen Tintenposition. Alle Spiele gehen so
-- durch dieselbe Messung, Passform und Zeichenstrecke wie ui.text.
local function label(s, x, y, color, outline, scale, kind)
  if type(s) ~= "string" then error("ui.label: Text muss ein String sein", 2) end
  x, y = num(x, 0), num(y, 0)
  scale = clamp_scale(scale or 1)
  local opts = { color = color, outline = outline, scale = scale }
  if kind == "plain" or kind == "big" then
    opts.outline = false
    opts.shadow = 0x1A1C2C
    local shift = kind == "big" and scale // 2 + 1 or 1
    opts.shadow_dx, opts.shadow_dy = shift, shift
  end
  local m = measure(s, scale, opts)
  local bx, by = max(0, x - m.pad_l), max(0, y - m.pad_t)
  local sw, sh = screen()  -- 320×240 oder native 640×480 (gfx.screen)
  local w, h = min(m.w, max(0, sw - bx)), min(m.h, max(0, sh - by))
  if w == 0 or h == 0 then return nil end
  return text(s, bx, by, w, h, opts)
end

local function wrap(text, max_ink, scale)
  if type(text) ~= "string" then error("ui.wrap: Text muss ein String sein", 2) end
  scale = clamp_scale(scale or 1)
  max_ink = num(max_ink, 0)
  local flowed, failed, truncated = flow(text, max_ink, scale)
  local lines = {}
  if flowed and not failed then
    for i, ln in ipairs(flowed) do lines[i] = ln.text end
  end
  local ch = chrome_of(nil)
  local w, h, ink = bounds(lines, scale, ch)
  return { lines = lines, ink_w = ink, w = w, h = h, scale = scale, ok = not failed and not truncated }
end

local function reserve(n)
  n = num(n, 0)
  if n <= 10 then return 100, 200 end
  if n <= 20 then return 80, 100 end
  if n <= 30 then return 60, 80 end
  if n <= 50 then return 40, 60 end
  if n <= 70 then return 31, 40 end
  return 30, 30
end

local function pseudoloc(s, extra)
  if type(s) ~= "string" then error("ui.pseudoloc: Text muss ein String sein", 2) end
  local n = utf8.len(s) or #s
  local add = floor(n * (extra or 0.4) + 0.5)
  if add < 1 then add = 1 end
  return "[" .. s .. string.rep("Ä", add) .. "]"
end

ui = {
  measure = measure, wrap = wrap, fit = fit, draw = draw, text = text,
  label = label,
  plain = function(s, x, y, color) return label(s, x, y, color, nil, 1, "plain") end,
  big = function(s, x, y, color, scale) return label(s, x, y, color, nil, scale or 2, "big") end,
  ink_width = function(s, scale) return ink_px(s, clamp_scale(scale or 1)) end,
  icon = icon, panel = panel, button = button, shared = shared, stack = stack,
  reserve = reserve, pseudoloc = pseudoloc, line_height = line_height,
  glyph_w = 5, glyph_h = 7, advance = 6, max_scale = MAX_SCALE,
}
