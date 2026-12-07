-- dg.lib("battle") – Rundenkampf im Pokémon-Stil, nur lieb: Wesen mit Werten, Typen, Attacken und Stufen (EP-Kurve),
-- wilde Wesen werden nicht besiegt, sondern müde gespielt und BEFREUNDET (Knuddeln), Trainer-Duelle, kleine Gruppe,
-- Kampfbildschirm mit Animationen. Läuft als eigener Bildschirm (BT.start … :update() :draw()) – aus hohem Gras, von
-- Trainern oder als Arena. Daten statt Code: Typen, Tabelle, Wesen und Attacken kommen aus Tabellen (z. B. data/*.json).
-- @version 1
--
--   local BT = dg.lib("battle", 1)
--   local db = BT.db{ types = {…}, chart = {…}, species = {…}, moves = {…} }
--   local c = BT.creature(db, "funki", 5)                       -- {species, level, xp, hp, maxhp, atk, def, spd, moves}
--   local b = BT.start(db, { party = gruppe, foe = { BT.creature(db, "knuffel", 3) }, wild = true, bag = inv,
--                            bg = "bb_meadow", pad = "bb_pad", on = function(ereignis, daten) … end })
--   b:update() -> nil | "win" | "lose" | "run" | "befriend"      b:draw(t)
-- Daten: types[id] = {name, color}; chart[angreifer][verteidiger] = 2 | 0.5 (fehlt = 1);
--   species[id] = {name, type, base = {hp, atk, def, spd}, learn = {{stufe, attacke}, …}, front, back, xp = 40,
--                  friend = 1 (Knuddel-Leichtigkeit), cry = {freq, freq2}};
--   moves[id] = {name, type, power, acc = 100, kind = "hit"|"lower"|"raise"|"heal", stat, stages, amount, fx}.
-- Texte (i18n-Schlüssel im Spiel-Namensraum, Vorgaben unten in TXT): mit o.texts überschreibbar.
-- Vertrag: Versionen nur additiv (neue Funktionen); Verhalten bestehender Funktionen bleibt (Replays, Golden Frames).

local BT = { version = 1, MAX_PARTY = 4 }
local DL = dg.lib("dialog", 1)
local floor, max, min, abs, sin = math.floor, math.max, math.min, math.abs, math.sin
local random = math.random

local TXT = {
  wild = "battle.wild", trainer = "battle.trainer", trainer_send = "battle.trainer_send", go = "battle.go",
  used = "battle.used", super = "battle.super", weak = "battle.weak", miss = "battle.miss", tired = "battle.tired",
  foe_tired = "battle.foe_tired", xp = "battle.xp", level = "battle.level", learned = "battle.learned",
  hug_try = "battle.hug_try", hug_ok = "battle.hug_ok", hug_fail = "battle.hug_fail", hug_no = "battle.hug_no",
  stat_down = "battle.stat_down", stat_up = "battle.stat_up", heal = "battle.heal", run = "battle.run", no_run = "battle.no_run",
  win = "battle.win", lose = "battle.lose", reward = "battle.reward", item_used = "battle.item_used", come_back = "battle.come_back",
  box = "battle.box", nothing = "battle.nothing",
  m_play = "battle.m.play", m_hug = "battle.m.hug", m_bag = "battle.m.bag", m_swap = "battle.m.swap", m_run = "battle.m.run",
  lv = "battle.lv", hp = "battle.hp",
  stat_atk = "battle.stat.atk", stat_def = "battle.stat.def", stat_spd = "battle.stat.spd",
}

-- --- Daten ------------------------------------------------------------------------------------------------------
function BT.db(d)
  d.types = d.types or {}
  d.chart = d.chart or {}
  d.species = d.species or {}
  d.moves = d.moves or {}
  return d
end

-- Wirkung: Faktor des Angriffstyps gegen den Verteidigertyp
function BT.effect(db, atype, dtype)
  local row = db.chart[atype]
  return row and row[dtype] or 1
end

-- EP-Kurve (mittel-schnell): Gesamt-EP für Stufe L
function BT.xp_for(L) return floor(L * L * L * 0.8) end

local function stat(base, L) return floor(base * L / 50) + 5 end
local function hpstat(base, L) return floor(base * L / 50) + L + 10 end

-- Werte nach Stufe neu berechnen (HP-Verlust bleibt erhalten)
function BT.recalc(db, c)
  local sp = db.species[c.species]
  local b = sp.base or {}
  local lost = (c.maxhp or 0) - (c.hp or 0)
  c.maxhp = hpstat(b.hp or 40, c.level)
  c.atk, c.def, c.spd = stat(b.atk or 40, c.level), stat(b.def or 40, c.level), stat(b.spd or 40, c.level)
  c.hp = max(0, min(c.maxhp, c.maxhp - max(0, lost)))
end

-- neues Wesen: Attacken = die letzten vier bis zur Stufe gelernten
function BT.creature(db, id, L, o)
  local sp = db.species[id]
  if not sp then error("battle: unbekanntes Wesen '" .. tostring(id) .. "'", 2) end
  local c = { species = id, level = L, xp = BT.xp_for(L), moves = {} }
  for _, e in ipairs(sp.learn or {}) do
    if (e[1] or e.level) <= L then
      local mv = e[2] or e.move
      local have = false
      for _, m in ipairs(c.moves) do if m == mv then have = true end end
      if not have then c.moves[#c.moves + 1] = mv end
      if #c.moves > 4 then table.remove(c.moves, 1) end
    end
  end
  BT.recalc(db, c)
  c.hp = c.maxhp
  if o then for k, v in pairs(o) do c[k] = v end end
  return c
end

-- EP gutschreiben -> Liste der Ereignisse {{"level", L}, {"learn", attacke}}
function BT.gain_xp(db, c, n)
  local ev = {}
  c.xp = c.xp + n
  while c.level < 100 and c.xp >= BT.xp_for(c.level + 1) do
    c.level = c.level + 1
    local before = c.maxhp
    BT.recalc(db, c)
    c.hp = min(c.maxhp, c.hp + (c.maxhp - before))
    ev[#ev + 1] = { "level", c.level }
    for _, e in ipairs(db.species[c.species].learn or {}) do
      if (e[1] or e.level) == c.level then
        local mv = e[2] or e.move
        local have = false
        for _, m in ipairs(c.moves) do if m == mv then have = true end end
        if not have then
          c.moves[#c.moves + 1] = mv
          if #c.moves > 4 then table.remove(c.moves, 1) end
          ev[#ev + 1] = { "learn", mv }
        end
      end
    end
  end
  return ev
end

function BT.heal_party(party) for _, c in ipairs(party) do c.hp = c.maxhp end end
function BT.first_able(party) for i, c in ipairs(party) do if c.hp > 0 then return i, c end end end
function BT.name(db, c) return c.nick or DL.text(db.species[c.species].name or c.species) end

-- --- Kampf --------------------------------------------------------------------------------------------------------
local B = {}
B.__index = B

local W, H = 320, 240
local SCENE_H = 144

function BT.start(db, o)
  local b = setmetatable({ db = db, o = o, party = o.party, wild = o.wild ~= false and not o.trainer, trainer = o.trainer,
                           foes = o.foe or (o.trainer and o.trainer.party) or {}, fi = 1, pi = 1, t = 0, state = "intro",
                           steps = {}, cur = nil, sel = 1, msel = 1, result = nil, inv = o.bag, fx = {}, st = { {}, {} },
                           anim = { p = {}, f = {} }, texts = setmetatable(o.texts or {}, { __index = TXT }) }, B)
  b.pi = BT.first_able(b.party) or 1
  b.msg = DL.new{ x = 4, y = 168, w = 312, h = 68, scale = 2, auto = o.auto_msg or 80, vol = 0.05 }
  b.anim.p = { x = -90, y = 0, a = 255, sink = 0, flash = 0, shake = 0, scale = 1 }
  b.anim.f = { x = 140, y = 0, a = 255, sink = 0, flash = 0, shake = 0, scale = 1 }
  b.hpshow = { b.party[b.pi] and b.party[b.pi].hp or 0, b.foes[1] and b.foes[1].hp or 0 }
  -- Einleitung
  local foe = b.foes[1]
  if b.trainer then
    b:say(b.texts.trainer, { name = DL.text(b.trainer.name) })
    b:say(b.texts.trainer_send, { name = DL.text(b.trainer.name), foe = BT.name(db, foe) })
  else
    b:say(b.texts.wild, { foe = BT.name(db, foe) })
  end
  b:push{ fn = function() b:cry(foe) end }
  b:say(b.texts.go, { me = BT.name(db, b:me()) })
  b:push{ fn = function() b.show_me = true; b:cry(b:me()) end, wait = 16 }
  b:push{ fn = function() b.state = "menu"; b.sel = 1 end }
  return b
end

function B:me() return self.party[self.pi] end
function B:foe() return self.foes[self.fi] end
function B:T(k, p) return DL.text(self.texts[k] or k, p) end

-- Schritte: {say = text} | {fn = function, wait = ticks} | {anim = "lunge", side = 1|2} | {hp = side}
function B:push(s) self.steps[#self.steps + 1] = s end
function B:say(key, params) self:push{ say = DL.text(self.texts[key] or key, params) } end

function B:cry(c)
  local cry = (self.db.species[c.species] or {}).cry or {}
  local f = cry.freq or (400 + (c.species:byte(1) % 9) * 60)
  sfx.play{ wave = cry.wave or "square", duty = 0.25, freq = f, freq2 = cry.freq2 or f * 1.5, dur = 0.12, vibrate = 18, vib = 0.03, vol = 0.12 }
  sfx.play{ wave = "tri", freq = f * 0.5, freq2 = f * 0.8, dur = 0.16, attack = 0.04, vol = 0.12 }
end

-- Schadensformel (klein, kinderfreundlich): -> schaden, wirkung
function B:damage(atk, def, mv, stg_a, stg_d)
  local db = self.db
  local L = atk.level
  local function mult(s) s = s or 0; return s >= 0 and (1 + 0.5 * s) or (1 / (1 - 0.5 * s)) end
  local a = atk.atk * mult(stg_a)
  local d = max(1, def.def * mult(stg_d))
  local base = ((2 * L / 5 + 2) * (mv.power or 40) * a / d) / 50 + 2
  local eff = BT.effect(db, mv.type, db.species[def.species].type)
  local same = (mv.type == db.species[atk.species].type) and 1.25 or 1
  local dmg = max(1, floor(base * eff * same * (0.85 + random() * 0.15) + 0.5))
  return dmg, eff
end

-- eine Attacke als Schritte einreihen. side 1 = Spieler greift an, 2 = Gegner
function B:queue_move(side, mvid)
  local db = self.db
  local atk = side == 1 and self:me() or self:foe()
  local def = side == 1 and self:foe() or self:me()
  local mv = db.moves[mvid] or { name = mvid, power = 40, type = "kuschel" }
  local an = BT.name(db, atk)
  self:push{ say = self:T("used", { who = an, move = DL.text(mv.name or mvid) }), short = true }
  self:push{ anim = "lunge", side = side }
  self:push{ fn = function()
    if atk.hp <= 0 then return end
    if random(100) > (mv.acc or 100) then self:say("miss", { who = an }); return end
    local kind = mv.kind or "hit"
    local tc = (db.types[mv.type] or {}).color or 0xffffff
    if kind == "hit" then
      local dmg, eff = self:damage(atk, def, mv, self.st[side].atk, self.st[3 - side].def)
      def.hp = max(0, def.hp - dmg)
      self:fx_hit(3 - side, tc, eff)
      local after = { { anim = "hit", side = 3 - side, eff = eff }, { hp = 3 - side } }
      if eff > 1 then after[#after + 1] = { say = self:T("super") } elseif eff < 1 then after[#after + 1] = { say = self:T("weak") } end
      if mv.stat and def.hp > 0 and random() < (mv.chance or 0.3) then
        local tgt = (mv.target == "self") and side or 3 - side
        self:stage(tgt, mv.stat, mv.stages or -1, after)
      end
      for k = #after, 1, -1 do table.insert(self.steps, 1, after[k]) end
    elseif kind == "lower" or kind == "raise" then
      local tgt = kind == "raise" and side or 3 - side
      local after = {}
      self:fx_hit(tgt, tc, 1, true)
      self:stage(tgt, mv.stat or "atk", mv.stages or (kind == "raise" and 1 or -1), after)
      for k = #after, 1, -1 do table.insert(self.steps, 1, after[k]) end
    elseif kind == "heal" then
      local n = max(1, floor(atk.maxhp * (mv.amount or 0.4)))
      atk.hp = min(atk.maxhp, atk.hp + n)
      self:fx_heal(side)
      table.insert(self.steps, 1, { say = self:T("heal", { who = an }) })
    end
  end }
  self:push{ hp = 1 }
  self:push{ hp = 2 }
end

-- Wertstufe ändern (±, Grenze ±3) und Meldung anhängen
function B:stage(side, stat, n, out)
  local st = self.st[side]
  local before = st[stat] or 0
  st[stat] = max(-3, min(3, before + n))
  local who = BT.name(self.db, side == 1 and self:me() or self:foe())
  local sname = self:T("stat_" .. stat)
  if st[stat] ~= before then out[#out + 1] = { say = self:T(n < 0 and "stat_down" or "stat_up", { who = who, stat = sname }) }
  else out[#out + 1] = { say = self:T("nothing") } end
end

-- Effekte
function B:pos(side)
  if side == 1 then return 84 + self.anim.p.x, 140 + self.anim.p.y end
  return 236 + self.anim.f.x, 92 + self.anim.f.y
end

function B:fx_hit(side, color, eff, soft)
  local x, y = self:pos(side)
  local a = side == 1 and self.anim.p or self.anim.f
  a.flash, a.shake = 14, (eff or 1) > 1 and 16 or 10
  fx.burst{ x = x, y = y - 30, n = soft and 14 or (eff > 1 and 30 or 18), speed = 0.8, speed2 = 3.2, life = 20, life2 = 40,
            size = 3, size2 = 1, drag = 0.92, color = 0xffffff, color2 = color, blend = "add", shape = "glow" }
  if not soft then
    sfx.play{ wave = "noise", freq = 900, dur = 0.12, release = 0.1, vol = 0.18 }
    sfx.play{ wave = "square", duty = 0.5, freq = 260, freq2 = 90, dur = 0.12, vol = 0.12 }
    if eff > 1 then sfx.play{ wave = "saw", freq = 140, freq2 = 60, dur = 0.2, vol = 0.12 } end
  else
    sfx.play{ wave = "tri", freq = 900, freq2 = 300, dur = 0.18, vol = 0.12 }
  end
  if feel and feel.trauma and eff and eff > 1 then feel.trauma(0.35) end
end

function B:fx_heal(side)
  local x, y = self:pos(side)
  fx.burst{ x = x, y = y - 20, n = 20, speed = 0.3, speed2 = 1.2, angle = -1.57, spread = 1.2, life = 30, life2 = 60, size = 3,
            size2 = 1, drag = 0.96, gravity = -0.03, color = 0x9cffb0, color2 = 0xffffff, blend = "add", shape = "glow" }
  sfx.play{ wave = "sine", freq = 523, freq2 = 1046, dur = 0.3, vol = 0.14 }
end

-- Runde: Spielerwahl + Gegnerwahl, nach Tempo sortiert
function B:foe_move()
  local foe, me = self:foe(), self:me()
  local best, bestv = foe.moves[1], -1
  for _, id in ipairs(foe.moves) do
    local mv = self.db.moves[id] or {}
    local v
    if (mv.kind or "hit") == "hit" then v = (mv.power or 40) * BT.effect(self.db, mv.type, self.db.species[me.species].type)
    elseif mv.kind == "heal" then v = foe.hp < foe.maxhp * 0.4 and 80 or 0
    else v = 30 end
    v = v * (self.trainer and 1 or 0.4) + random() * 40
    if v > bestv then best, bestv = id, v end
  end
  return best
end

function B:round(player_action)
  local me, foe = self:me(), self:foe()
  local first = (me.spd * (1 + 0.5 * (self.st[1].spd or 0))) >= (foe.spd * (1 + 0.5 * (self.st[2].spd or 0)))
  local fm = self:foe_move()
  local function pa() player_action() end
  local function fa() if foe.hp > 0 and me.hp > 0 then self:queue_move(2, fm) end end
  if player_action == "skip" then
    fa()
  elseif first then
    pa()
    self:push{ fn = function() if self:foe().hp > 0 and self:me().hp > 0 then local mark = #self.steps; self:queue_move(2, fm); self:_move_front(mark) end end }
  else
    fa()
    self:push{ fn = function() if self:me().hp > 0 then local mark = #self.steps; player_action(); self:_move_front(mark) end end }
  end
  self:push{ fn = function() self:check_end() end }
end

-- Schritte, die ab mark angehängt wurden, an den Anfang der Warteschlange holen (gleich als Nächstes ausführen)
function B:_move_front(mark)
  local moved = {}
  while #self.steps > mark do table.insert(moved, 1, table.remove(self.steps)) end
  for k = #moved, 1, -1 do table.insert(self.steps, 1, moved[k]) end
end

function B:check_end()
  local me, foe = self:me(), self:foe()
  local front = {}
  if foe.hp <= 0 then
    front[#front + 1] = { anim = "faint", side = 2 }
    front[#front + 1] = { say = self:T("foe_tired", { foe = BT.name(self.db, foe) }) }
    -- EP für alle, die mitgespielt haben (hier: das aktive Wesen)
    local sp = self.db.species[foe.species]
    local xp = floor((sp.xp or 40) * foe.level / 5 * (self.trainer and 1.5 or 1))
    if me.hp > 0 then
      front[#front + 1] = { say = self:T("xp", { who = BT.name(self.db, me), n = xp }) }
      front[#front + 1] = { fn = function()
        local ev = BT.gain_xp(self.db, me, xp)
        local adds = {}
        for _, e in ipairs(ev) do
          if e[1] == "level" then
            adds[#adds + 1] = { fn = function() self:fx_heal(1); sfx.play{ wave = "square", duty = 0.25, freq = 784, freq2 = 1568, dur = 0.25, vol = 0.12 } end }
            adds[#adds + 1] = { say = self:T("level", { who = BT.name(self.db, me), n = e[2] }) }
          else adds[#adds + 1] = { say = self:T("learned", { who = BT.name(self.db, me), move = DL.text((self.db.moves[e[2]] or {}).name or e[2]) }) } end
        end
        if self.o.on then self.o.on("xp", { creature = me, xp = xp, events = ev }) end
        for k = #adds, 1, -1 do table.insert(self.steps, 1, adds[k]) end
      end }
    end
    -- nächster Gegner (Trainer) oder Sieg
    front[#front + 1] = { fn = function()
      if self.trainer and self.fi < #self.foes then
        self.fi = self.fi + 1
        self.anim.f = { x = 140, y = 0, a = 255, sink = 0, flash = 0, shake = 0, scale = 1 }
        self.hpshow[2] = self:foe().hp
        self.st[2] = {}
        table.insert(self.steps, 1, { fn = function() self:cry(self:foe()) end })
        table.insert(self.steps, 1, { say = self:T("trainer_send", { name = DL.text(self.trainer.name), foe = BT.name(self.db, self:foe()) }) })
        table.insert(self.steps, 3, { fn = function() self.state = "menu"; self.sel = 1 end })
      else
        self:finish("win")
      end
    end }
  elseif me.hp <= 0 then
    front[#front + 1] = { anim = "faint", side = 1 }
    front[#front + 1] = { say = self:T("tired", { who = BT.name(self.db, me) }) }
    front[#front + 1] = { fn = function()
      if BT.first_able(self.party) then
        self.state, self.sel, self.forced = "swap", 1, true
      else
        self:finish("lose")
      end
    end }
  else
    front[#front + 1] = { fn = function() self.state = "menu" end }
  end
  for k = #front, 1, -1 do table.insert(self.steps, 1, front[k]) end
end

function B:finish(res)
  local adds = {}
  if res == "win" then
    if self.trainer then
      adds[#adds + 1] = { say = self:T("win", { name = DL.text(self.trainer.name) }) }
      if self.trainer.reward and self.inv then
        adds[#adds + 1] = { fn = function() self.inv.coins = min(self.inv.max_coins or 999, self.inv.coins + self.trainer.reward) end }
        adds[#adds + 1] = { say = self:T("reward", { n = self.trainer.reward }) }
      end
    end
  elseif res == "lose" then
    adds[#adds + 1] = { say = self:T("lose") }
  end
  adds[#adds + 1] = { fn = function() self.result = res; self.state = "done"; if self.o.on then self.o.on(res, self) end end, wait = 20 }
  for k = #adds, 1, -1 do table.insert(self.steps, 1, adds[k]) end
end

-- Knuddeln (Befreunden): Chance aus Rest-HP, Wesen-Leichtigkeit, Kuschelherz-Bonus
function B:hug(bonus)
  local foe = self:foe()
  local sp = self.db.species[foe.species]
  local ratio = foe.hp / foe.maxhp
  local p = (0.25 + 0.75 * (1 - ratio)) * (sp.friend or 1) * (bonus or 1) * (self.o.hug_bonus or 1)
  p = min(0.97, p)
  local ok = random() < p
  local wobbles = ok and 3 or (p > 0.5 and 2 or (p > 0.25 and 1 or 0))
  self:push{ say = self:T("hug_try", { foe = BT.name(self.db, foe) }) }
  self:push{ anim = "throw", wobbles = wobbles, ok = ok }
  if ok then
    self:push{ fn = function()
      fx.burst{ x = 236, y = 70, n = 40, speed = 0.8, speed2 = 3, life = 30, life2 = 70, size = 3, size2 = 1, drag = 0.94,
                gravity = -0.02, color = 0xff5fb4, color2 = 0xffe23a, blend = "add", shape = "glow" }
      for k, f in ipairs({ 523, 659, 784, 1046 }) do sfx.play{ wave = "square", duty = 0.25, freq = f, dur = 0.08 + k * 0.03, vol = 0.1 } end
    end }
    self:push{ say = self:T("hug_ok", { foe = BT.name(self.db, foe) }) }
    self:push{ fn = function()
      foe.hp = max(1, foe.hp)
      if #self.party < (self.o.max_party or BT.MAX_PARTY) then self.party[#self.party + 1] = foe
      else
        if self.o.storage then self.o.storage[#self.o.storage + 1] = foe end
        table.insert(self.steps, 1, { say = self:T("box", { foe = BT.name(self.db, foe) }) })
      end
      if self.o.on then self.o.on("befriend_creature", foe) end
      table.insert(self.steps, 2, { fn = function() self.result = "befriend"; self.state = "done"; if self.o.on then self.o.on("befriend", self) end end, wait = 10 })
    end }
  else
    self:push{ fn = function() self.anim.f.hidden = false; sfx.play{ wave = "saw", freq = 300, freq2 = 160, dur = 0.2, vol = 0.1 } end }
    self:push{ say = self:T("hug_fail", { foe = BT.name(self.db, foe) }) }
    self:round("skip")
  end
end

-- --- Ablauf ------------------------------------------------------------------------------------------------------
local function sbtnp(n) local ok, v = pcall(btnp, n); return ok and v end
local function beep(f) sfx.play{ wave = "tri", freq = f or 880, dur = 0.03, vol = 0.12 } end

function B:_menu_items()
  local items = {
    { id = "play", text = self:T("m_play") },
    { id = "hug", text = self:T("m_hug"), off = not self.wild },
    { id = "bag", text = self:T("m_bag") },
    { id = "swap", text = self:T("m_swap"), off = #self.party < 2 },
    { id = "run", text = self:T("m_run"), off = not self.wild },
  }
  return items
end

function B:_bag_items()
  local out = {}
  if not self.inv then return out end
  for _, id in ipairs(self.inv:list()) do
    local d = self.inv:def(id)
    if d.cr_heal or d.kind == "ball" then out[#out + 1] = id end
  end
  return out
end

function B:_step_anim(s)
  s.t = (s.t or 0) + 1
  local side = s.side
  local a = side == 1 and self.anim.p or self.anim.f
  if s.anim == "lunge" then
    local k = s.t <= 8 and s.t / 8 or max(0, (16 - s.t) / 8)
    local d = side == 1 and 1 or -1
    a.x, a.y = d * 18 * k, -d * 8 * k
    if s.t == 6 then sfx.play{ wave = "noise", freq = 3000, freq2 = 800, dur = 0.08, vol = 0.07 } end
    return s.t >= 16
  elseif s.anim == "hit" then
    return s.t >= 18
  elseif s.anim == "faint" then
    a.sink = min(64, s.t * 3)
    if s.t == 1 then sfx.play{ wave = "tri", freq = 600, freq2 = 120, dur = 0.5, vol = 0.14 } end
    return s.t >= 30
  elseif s.anim == "throw" then
    -- Herz fliegt im Bogen, Wesen schrumpft hinein, wackelt, dann auf (ok = bleibt drin)
    local T1, T2 = 30, 46
    self.heart = self.heart or {}
    local h = self.heart
    if s.t <= T1 then
      local k = s.t / T1
      h.x, h.y, h.on = 70 + (236 - 70) * k, 150 + (62 - 150) * k - sin(k * math.pi) * 60, true
      h.spin = s.t * 0.25
      if s.t == 1 then sfx.play{ wave = "sine", freq = 300, freq2 = 900, dur = 0.4, vol = 0.12 } end
    elseif s.t <= T2 then
      local k = (s.t - T1) / (T2 - T1)
      self.anim.f.scale = 1 - k
      h.x, h.y = 236, 62 + k * 22
      if s.t == T1 + 1 then sfx.play{ wave = "square", duty = 0.125, freq = 1200, freq2 = 400, dur = 0.2, vol = 0.1 } end
    else
      local w = s.t - T2
      local n = s.wobbles or 0
      if w <= n * 30 then
        h.wob = (w % 30 < 12) and sin(w * 0.6) * 0.5 or 0
        if w % 30 == 1 then sfx.play{ wave = "tri", freq = 220, freq2 = 330, dur = 0.08, vol = 0.14 } end
        return false
      end
      if s.ok then h.glow = true; return w > n * 30 + 20 end
      -- ausbüxen
      self.anim.f.scale = 1
      h.on = false
      return true
    end
    return false
  end
  return true
end

function B:update()
  self.t = self.t + 1
  -- Einfahren
  local p, f = self.anim.p, self.anim.f
  if f.x > 0 and (#self.steps == 0 or not self.steps[1].anim) then f.x = max(0, floor(f.x * 0.86) - 1) end
  if self.show_me and p.x < 0 and (#self.steps == 0 or not self.steps[1].anim) then p.x = min(0, p.x + 8) end
  for _, a in ipairs({ p, f }) do
    if a.flash > 0 then a.flash = a.flash - 1 end
    if a.shake > 0 then a.shake = a.shake - 1 end
  end
  -- HP-Balken nachziehen
  for side = 1, 2 do
    local c = side == 1 and self:me() or self:foe()
    if c then
      local target = c.hp
      local cur = self.hpshow[side]
      if cur > target then self.hpshow[side] = max(target, cur - max(0.25, c.maxhp / 60))
      elseif cur < target then self.hpshow[side] = min(target, cur + max(0.25, c.maxhp / 60)) end
    end
  end
  if self.msg:active() then self.msg:update(); return nil end
  -- Schritte abarbeiten
  if #self.steps > 0 then
    local s = self.steps[1]
    if s.say then
      table.remove(self.steps, 1)
      self.msg:open({ { text = s.say, auto = s.short and 45 or nil } })
      return nil
    elseif s.anim then
      if self:_step_anim(s) then table.remove(self.steps, 1) end
      return nil
    elseif s.hp then
      local c = s.hp == 1 and self:me() or self:foe()
      if not c or abs(self.hpshow[s.hp] - c.hp) < 0.01 then table.remove(self.steps, 1) end
      return nil
    elseif s.fn then
      if not s.done then s.done = true; s.fn() end
      s.wait = (s.wait or 0) - 1
      if s.wait <= 0 then
        for i, x in ipairs(self.steps) do if x == s then table.remove(self.steps, i); break end end
      end
      return nil
    end
    table.remove(self.steps, 1)
    return nil
  end
  if self.state == "done" then return self.result end
  if self.state == "menu" then
    local items = self:_menu_items()
    if sbtnp("up") then self.sel = (self.sel - 2) % #items + 1; beep() end
    if sbtnp("down") then self.sel = self.sel % #items + 1; beep() end
    if sbtnp("a") then
      local it = items[self.sel]
      if it.off then beep(220)
      elseif it.id == "play" then self.state, self.msel = "moves", min(self.msel or 1, #self:me().moves); beep(1100)
      elseif it.id == "hug" then
        beep(1100)
        self.state = "busy"
        self:hug(1)
      elseif it.id == "bag" then self.state, self.bsel = "bag", 1; beep(1100)
      elseif it.id == "swap" then self.state, self.sel2, self.forced = "swap", 1, false; beep(1100)
      elseif it.id == "run" then
        self.state = "busy"
        self:say("run")
        self:push{ fn = function() self.result = "run"; self.state = "done"; sfx.play{ wave = "noise", freq = 2000, freq2 = 400, dur = 0.3, vol = 0.08 } end, wait = 8 }
      end
    end
  elseif self.state == "moves" then
    local mv = self:me().moves
    if sbtnp("up") then self.msel = (self.msel - 2) % #mv + 1; beep() end
    if sbtnp("down") then self.msel = self.msel % #mv + 1; beep() end
    if sbtnp("b") then self.state = "menu"; beep(660) end
    if sbtnp("a") then
      local id = mv[self.msel]
      self.state = "busy"
      beep(1100)
      self:round(function() self:queue_move(1, id) end)
    end
  elseif self.state == "bag" then
    local list = self:_bag_items()
    if #list == 0 then
      self.state = "busy"
      self:say("nothing")
      self:push{ fn = function() self.state = "menu" end }
      return nil
    end
    if sbtnp("up") then self.bsel = (self.bsel - 2) % #list + 1; beep() end
    if sbtnp("down") then self.bsel = self.bsel % #list + 1; beep() end
    if sbtnp("b") then self.state = "menu"; beep(660) end
    if sbtnp("a") then
      local id = list[self.bsel]
      local d = self.inv:def(id)
      if d.kind == "ball" then
        if not self.wild then beep(220); self.state = "busy"; self:say("hug_no"); self:push{ fn = function() self.state = "menu" end }
        else
          self.inv:take(id)
          self.state = "busy"
          self:hug(d.bonus or 2)
        end
      else
        local me = self:me()
        if me.hp >= me.maxhp then beep(220)
        else
          self.inv:take(id)
          self.state = "busy"
          local item_name = DL.text(d.name or id)
          self:round(function()
            self:push{ say = self:T("item_used", { item = item_name, who = BT.name(self.db, me) }) }
            self:push{ fn = function() me.hp = min(me.maxhp, me.hp + d.cr_heal); self:fx_heal(1) end }
            self:push{ hp = 1 }
          end)
        end
      end
    end
  elseif self.state == "swap" then
    local n = #self.party
    if sbtnp("up") then self.sel2 = ((self.sel2 or 1) - 2) % n + 1; beep() end
    if sbtnp("down") then self.sel2 = (self.sel2 or 1) % n + 1; beep() end
    if sbtnp("b") and not self.forced then self.state = "menu"; beep(660) end
    if sbtnp("a") then
      local c = self.party[self.sel2 or 1]
      if c.hp <= 0 or (self.sel2 == self.pi and not self.forced) or c == self:me() then beep(220)
      else
        local forced = self.forced
        self.state = "busy"
        beep(1100)
        local function swap()
          if not forced then self:push{ say = self:T("come_back", { who = BT.name(self.db, self:me()) }) } end
          self:push{ fn = function()
            self.pi = self.sel2
            self.st[1] = {}
            self.anim.p = { x = -90, y = 0, a = 255, sink = 0, flash = 0, shake = 0, scale = 1 }
            self.hpshow[1] = self:me().hp
          end }
          self:push{ say = self:T("go", { me = BT.name(self.db, c) }) }
          self:push{ fn = function() self:cry(self:me()) end, wait = 14 }
        end
        if forced then swap(); self:push{ fn = function() self.state = "menu" end }
        else self:round(swap) end
      end
    end
  end
  return nil
end

-- --- Zeichnen ----------------------------------------------------------------------------------------------------
local OPT = {}
local function bar(x, y, w, v, maxv)
  local k = maxv > 0 and v / maxv or 0
  gfx.rect(x - 1, y - 1, w + 2, 6, 0x2a1030)
  gfx.rect(x, y, w, 4, 0x5a4a6a)
  local c = k > 0.5 and 0x5fe08a or (k > 0.2 and 0xffd23a or 0xff4a6a)
  local fw = floor(w * k + 0.5)
  if fw > 0 then gfx.rect(x, y, fw, 4, c); gfx.rect(x, y, fw, 1, 0xffffff, 120) end
end

function B:_info(x, y, c, side, show_hp)
  local db = self.db
  local w, h = 132, show_hp and 40 or 32
  DL.box(x, y, w, h, { fill = 0xfff8fc })
  local sp = db.species[c.species]
  local tcol = (db.types[sp.type] or {}).color or 0xffffff
  gfx.circfill(x + 11, y + 11, 4, 0x2a1030)
  gfx.circfill(x + 11, y + 11, 3, tcol)
  ui.text(BT.name(db, c), x + 18, y + 6, 74, 10, { scale = 1, color = 0x2a1030, outline = false, shadow = false })
  ui.text(self:T("lv") .. c.level, x + 92, y + 6, 36, 10, { scale = 1, align = "right", color = 0x2c3fd6, outline = false, shadow = false })
  ui.text(self:T("hp"), x + 8, y + 18, 20, 9, { scale = 1, color = 0xff3d9a, outline = false, shadow = false })
  bar(x + 26, y + 20, 98, self.hpshow[side], c.maxhp)
  if show_hp then
    ui.text(floor(self.hpshow[side] + 0.5) .. "/" .. c.maxhp, x + 60, y + 27, 64, 9, { scale = 1, align = "right", color = 0x2a1030, outline = false, shadow = false })
    -- EP-Leiste
    local a, b = BT.xp_for(c.level), BT.xp_for(c.level + 1)
    local k = (c.xp - a) / max(1, b - a)
    gfx.rect(x + 8, y + h - 6, w - 16, 2, 0xd8d0e8)
    gfx.rect(x + 8, y + h - 6, floor((w - 16) * max(0, min(1, k))), 2, 0x6aa8ff)
  end
end

local function draw_creature(img, x, y, a, flip, t, phase)
  if a.hidden then return end
  local bob = ((t + (phase or 0)) // 30) % 2
  local sx = a.shake > 0 and ((a.shake % 4 < 2) and 2 or -2) or 0
  OPT.pivot, OPT.flip = true, flip
  OPT.tint, OPT.tintamt, OPT.dither, OPT.sx, OPT.sy = nil, nil, nil, nil, nil
  if a.flash > 0 and (a.flash // 2) % 2 == 0 then OPT.tint, OPT.tintamt = 0xffffff, 220 end
  if a.sink > 0 then OPT.dither = max(0, 255 - a.sink * 4) end
  if a.scale and a.scale < 1 then OPT.sx, OPT.sy = max(0.05, a.scale), max(0.05, a.scale) end
  if a.sink < 64 and (not a.scale or a.scale > 0.04) then gfx.spr(img, x + sx, y + a.sink - bob, OPT) end
end

function B:draw(t)
  t = t or self.t
  local o = self.o
  local db = self.db
  -- Szene
  if o.bg then gfx.spr(o.bg, 0, 0) else gfx.rect(0, 0, W, SCENE_H, 0xbfe6ff) end
  gfx.rect(0, SCENE_H, W, H - SCENE_H, o.ground or 0x8fd28a)
  local fx_, fy = self:pos(2)
  local px, py = self:pos(1)
  if o.pad then gfx.spr(o.pad, 236 - 48 + floor(self.anim.f.x), 92 - 14); gfx.spr(o.pad, 84 - 48 + floor(self.anim.p.x), 140 - 12) end
  local foe, me = self:foe(), self:me()
  if foe then draw_creature(db.species[foe.species].front, floor(fx_), floor(fy), self.anim.f, false, t, 0) end
  if me and self.show_me then draw_creature(db.species[me.species].back, floor(px), floor(py), self.anim.p, false, t, 15) end
  -- Herz (Knuddeln)
  if self.heart and self.heart.on then
    local h = self.heart
    if o.draw_heart then o.draw_heart(h.x, h.y, h, t)
    else gfx.spr("ic_kuschelherz", floor(h.x), floor(h.y), { pivot = true, sx = 1.5, sy = 1.5 }) end
    if h.glow and (t // 4) % 2 == 0 then gfx.circ(floor(h.x), floor(h.y) - 8, 12 + (t // 2) % 4, 0xffe23a) end
  end
  fx.draw(0, 0)
  -- Infokästen
  if foe and self.t > 20 then self:_info(8, 8, foe, 2, false) end
  if me and self.show_me then self:_info(180, 104, me, 1, true) end
  -- Text / Menüs
  if self.msg:active() then
    self.msg:draw(t)
  elseif self.state ~= "menu" and self.state ~= "moves" and self.state ~= "bag" and self.state ~= "swap" then
    DL.box(4, 168, 312, 68)   -- leerer Kasten während Animationen (kein Loch im Bild)
  elseif self.state == "menu" or self.state == "moves" or self.state == "bag" or self.state == "swap" then
    DL.box(4, 168, 312, 68)
    if self.state == "menu" then
      ui.text(DL.text("battle.what", { me = BT.name(db, me) }), 14, 178, 170, 48, { scale = 2, min = 1, color = 0x2a1030, outline = false, shadow = 0xe8c8e8 })
      local items = self:_menu_items()
      DL.box(196, 120, 120, 116, { fill = 0xffffff })
      for i, it in ipairs(items) do
        local y = 130 + (i - 1) * 20
        local col = it.off and 0xb8a8c8 or (i == self.sel and 0xff3d9a or 0x2a1030)
        if i == self.sel then gfx.rect(203, y - 3, 106, 17, 0xffe0f2); DL.arrow(206 + (t // 8) % 2, y + 1, "right") end
        ui.text(it.text, 216, y, 92, 12, { scale = 2, min = 1, color = col, outline = false, shadow = false })
      end
    elseif self.state == "moves" then
      local mv = me.moves
      for i, id in ipairs(mv) do
        local m = db.moves[id] or {}
        local col = (i == self.msel) and 0xff3d9a or 0x2a1030
        local x, y = 14 + ((i - 1) % 2) * 150, 178 + ((i - 1) // 2) * 24
        if i == self.msel then gfx.rect(x - 4, y - 3, 146, 20, 0xffe0f2); DL.arrow(x - 3 + (t // 8) % 2, y + 2, "right") end
        local tc = (db.types[m.type] or {}).color or 0xffffff
        gfx.circfill(x + 8, y + 6, 4, 0x2a1030); gfx.circfill(x + 8, y + 6, 3, tc)
        ui.text(DL.text(m.name or id), x + 16, y + 1, 124, 12, { scale = 2, min = 1, color = col, outline = false, shadow = false })
      end
      local m = db.moves[mv[self.msel]] or {}
      if m.type then
        local tname = DL.text((db.types[m.type] or {}).name or m.type)
        DL.box(196, 140, 120, 26, { fill = 0xffffff })
        ui.text(tname .. (m.power and ("  " .. m.power) or ""), 204, 149, 104, 10, { scale = 1, color = (db.types[m.type] or {}).color or 0x2a1030, outline = 0x2a1030 })
      end
    elseif self.state == "bag" then
      local list = self:_bag_items()
      for i, id in ipairs(list) do
        local d = self.inv:def(id)
        local y = 176 + (i - 1) * 18
        if y > 220 then break end
        local col = (i == self.bsel) and 0xff3d9a or 0x2a1030
        if i == self.bsel then gfx.rect(10, y - 2, 300, 17, 0xffe0f2); DL.arrow(12 + (t // 8) % 2, y + 2, "right") end
        if d.icon then gfx.spr(d.icon, 22, y - 1) end
        ui.text(DL.text(d.name or id), 42, y + 1, 200, 12, { scale = 2, min = 1, color = col, outline = false, shadow = false })
        ui.text("x" .. self.inv:count(id), 260, y + 1, 44, 12, { scale = 2, min = 1, color = 0x2a1030, outline = false, shadow = false })
      end
    elseif self.state == "swap" then
      for i, c in ipairs(self.party) do
        local x, y = 12 + ((i - 1) % 2) * 152, 174 + ((i - 1) // 2) * 30
        local sel = i == (self.sel2 or 1)
        if sel then gfx.rect(x - 4, y - 2, 148, 28, 0xffe0f2); DL.arrow(x - 3 + (t // 8) % 2, y + 6, "right") end
        local col = c.hp <= 0 and 0xb8a8c8 or (sel and 0xff3d9a or 0x2a1030)
        ui.text(BT.name(db, c) .. " " .. self:T("lv") .. c.level, x + 6, y + 1, 136, 10, { scale = 1, color = col, outline = false, shadow = false })
        bar(x + 6, y + 15, 120, c.hp, c.maxhp)
      end
    end
  end
end

return BT
