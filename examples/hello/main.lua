-- Hello: the smallest useful daybun game. Shapes and text only, no image files.
--   D-pad  move the bun      A  jump + sparkles + a beep      B  change colour
-- Screen is 320 x 240, (0, 0) is top left, colours are 0xRRGGBB. 60 ticks per second.

local W, H = 320, 240
local FLOOR = 200
local COLORS = { 0xffd27f, 0xff8fb1, 0x8fd3ff, 0xb8f28c }

local x, y, vy, color, jumps, best

function init()                         -- runs once after loading
  x, y, vy, color, jumps = 160, FLOOR, 0, 1, 0
  best = tonumber(save.get("best")) or 0
end

function update()                       -- runs every tick: input + logic
  if btn("left")  then x = x - 2 end
  if btn("right") then x = x + 2 end
  if btn("up")    then y = y - 1 end
  if btn("down")  then y = y + 1 end
  x = math.max(12, math.min(W - 12, x))

  if btnp("a") and y >= FLOOR then
    vy = -5
    jumps = jumps + 1
    if jumps > best then best = jumps; save.set("best", best) end
    sfx.play{ wave = "square", freq = 330, freq2 = 700, dur = 0.12, vol = 0.13 }
    fx.burst{ x = x, y = y, n = 14, speed = 0.6, speed2 = 2,
              life = 16, life2 = 28, color = 0xfff27a, shape = "disc" }
  end
  if btnp("b") then color = color % #COLORS + 1 end

  vy = vy + 0.25                        -- gravity
  y = math.min(FLOOR, y + vy)
  if y >= FLOOR then vy = 0 end
  fx.update()
end

function draw()                         -- runs every tick after update()
  gfx.clear(0x1d1840)                   -- always clear first
  gfx.circfill(268, 44, 13, 0xfff6d5)   -- moon
  gfx.rect(0, FLOOR + 12, W, H - FLOOR - 12, 0x5bbf6a)
  gfx.circfill(math.floor(x), math.floor(y), 12, COLORS[color])   -- the bun
  gfx.circfill(math.floor(x) - 4, math.floor(y) - 3, 2, 0x2a1030) -- eyes
  gfx.circfill(math.floor(x) + 4, math.floor(y) - 3, 2, 0x2a1030)
  fx.draw()
  ui.text("HELLO WORLD!", 20, 70, 280, 36, { mode = "fill", align = "center" })
  ui.label("JUMPS " .. jumps .. "  BEST " .. best, 8, 8, 0xffffff, 0x2a1030)
end
