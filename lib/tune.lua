-- dg.lib("tune") – Chiptune-Musik und Jingles auf sfx.play (wie die Lua-Sequenzer in knuddel/flitzer, als gemeinsame
-- Bibliothek): Lieder aus Takten zu 16 Schritten (Melodie als MIDI-Noten, Bass aus Grundtönen, Schlagzeug als Ebene),
-- Jingles (Truhe, Gegenstand, Stufenaufstieg) unterbrechen die Musik kurz.
-- @version 1
--
--   local TU = dg.lib("tune", 1)
--   local mus = TU.new{ village = { bpm = 120, roots = { 48, 53, 55, 48 }, wave = "square", duty = 0.25, vol = 0.07,
--                                    mel = { { 72, 0, 76, 0, … 16 Schritte }, … ein Takt je Grundton } } }
--   mus:play("village"); mus:tick(2)          -- je Tick; Ebenen: 1 Melodie+Bass, 2 + Schlagzeug, 3 + Oktav-Echo
--   mus:jingle({ 67, 71, 74, 79 }, { step = 6, hold = 20 })   -- kurze Fanfare (Musik pausiert solange)
-- Lied-Felder: bpm, roots (je Takt), mel (Takte à 16 Schritte, 0 = Pause), wave, duty, vol, echo (Hall), drive
--   (treibender Bass), bass_wave, swing, drums = false, lowpass.
-- Vertrag: Versionen nur additiv (neue Funktionen); Verhalten bestehender Funktionen bleibt (Replays, Golden Frames).

local TU = { version = 1 }

local function midi(n) return 440 * 2 ^ ((n - 69) / 12) end
TU.midi = midi
local play = function(t) return sfx.play(t) end

local M = {}
M.__index = M

function TU.new(songs)
  return setmetatable({ songs = songs or {}, song = nil, acc = 0, step = 0, volume = 1, jq = nil }, M)
end

function M:play(name)
  if self.song ~= name and (name == nil or self.songs[name]) then self.song, self.acc, self.step = name, 0, 0 end
end
function M:stop() self.song = nil end
function M:current() return self.song end

-- Fanfare: Noten (MIDI, 0 = Pause), o = {step = Ticks je Note, hold = Ticks am Ende, wave, vol, chord = true}
function M:jingle(notes, o)
  o = o or {}
  self.jq = { notes = notes, i = 0, t = 0, step = o.step or 7, hold = o.hold or 24, wave = o.wave or "square",
              vol = (o.vol or 0.1) * self.volume, chord = o.chord }
end
function M:jingling() return self.jq ~= nil end

function M:tick(lv)
  lv = lv or 2
  local v = self.volume
  if self.jq then
    local j = self.jq
    if j.t % j.step == 0 then
      j.i = j.i + 1
      local n = j.notes[j.i]
      if n and n > 0 then
        play{ wave = j.wave, duty = 0.25, freq = midi(n), dur = j.step / 60 * (j.i == #j.notes and 3 or 0.9), release = 0.08, vol = j.vol }
        play{ wave = "tri", freq = midi(n - 12), dur = j.step / 60, release = 0.05, vol = j.vol * 1.6 }
        if j.chord then play{ wave = "square", duty = 0.125, freq = midi(n + 4), dur = j.step / 60, vol = j.vol * 0.4 } end
      end
    end
    j.t = j.t + 1
    if j.t >= #j.notes * j.step + j.hold then self.jq = nil end
    return
  end
  local S = self.songs[self.song or ""]
  if not S or v <= 0 then return end
  local step_len = 3600 / (S.bpm * 4)
  self.acc = self.acc + 1
  while self.acc >= step_len do
    self.acc = self.acc - step_len
    local nbars = #S.mel
    local s, bar = self.step % 16, (self.step // 16) % nbars + 1
    local n = S.mel[bar][s + 1] or 0
    if lv >= 1 and n > 0 then
      play{ wave = S.wave or "square", duty = S.duty, freq = midi(n), dur = S.dur or 0.09, release = 0.07, vol = (S.vol or 0.07) * v,
            lowpass = S.lowpass or 0.45 }
      if S.echo then play{ wave = S.wave or "square", freq = midi(n), dur = 0.06, attack = 0.18, release = 0.1, vol = (S.vol or 0.07) * 0.4 * v } end
    end
    local roots = S.roots or { 48 }
    local root = roots[(bar - 1) % #roots + 1]
    local bw = S.bass_wave or "tri"
    if S.drive then
      if s % 2 == 0 then play{ wave = bw, freq = midi(root + ((s // 2) % 2) * 12), dur = 0.07, release = 0.04, vol = 0.26 * v } end
    elseif s % 4 == 0 then play{ wave = bw, freq = midi(root + ((s // 4) % 2) * 12), dur = 0.13, release = 0.08, vol = 0.28 * v } end
    if lv >= 2 and S.drums ~= false then
      if s % 8 == 0 then play{ wave = "sine", freq = 150, freq2 = 45, dur = 0.09, release = 0.04, vol = 0.32 * v } end
      if s % 8 == 4 then play{ wave = "noise", freq = 5000, dur = 0.05, release = 0.06, vol = 0.08 * v } end
      if s % 2 == 1 then play{ wave = "noise", freq = 11000, dur = 0.012, release = 0.02, vol = 0.03 * v } end
    end
    if lv >= 3 and n > 0 and s % 2 == 0 then
      play{ wave = "square", duty = 0.125, freq = midi(n + 12), dur = 0.05, release = 0.05, vol = 0.035 * v, lowpass = 0.6 }
    end
    self.step = self.step + 1
  end
end

return TU
