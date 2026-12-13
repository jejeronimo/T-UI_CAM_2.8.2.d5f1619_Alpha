-- Picou -- a hedgehog maze chase for T-UI (LilyGo T-Deck Plus)
-- Copy the whole folder to the SD card: /apps/picou/ (main.lua, name.txt, icon.txt,
-- all the .wav files). On first launch the game moves the tunes to /Music/, the
-- only place the audio player reads them from.
-- Music plays all game long: six tunes, one per garden, then round again, and a
-- faster one while the foxes can be eaten. With voc.section (firmware addition) the
-- card is read once per garden; without it, again after each golden acorn.
--
-- Picou the hedgehog gathers every berry in the garden while three foxes hunt him.
-- A golden acorn makes him bristle: for a few seconds the foxes turn blue and run,
-- and he can send them back to their den. Five lives, all given back at each new
-- garden.
--
-- Touch controls:
--   keep a finger down .... and slide: Picou follows each change of direction. No need
--                           to lift it, and it works anywhere on the screen
--   flick ................. same thing, one stroke at a time
--   tap ................... go toward the tapped point, seen from Picou
--   tap the side panel .... pause / resume (swiping from there steers as usual)
-- "Ready?" ends as soon as you move (or by itself after a moment).
-- Keyboard:
--   W A S D ............... up, left, down, right
--   space / enter / P ..... pause / resume (space or enter also starts a game)
--   M ..................... music on / off (also the note button on the panel)
--
-- The gap in the left and right hedges is a tunnel: leave by one side, come back by the other.
---------------------------------------------------------------------------

local T = 15                      -- tile size in pixels
local COLS, ROWS = 17, 15
local OX, OY = 0, 7               -- maze origin on screen
local PX = 260                    -- side panel text column

-- ---- gardens (original layouts) ------------------------------------------
-- #  hedge     ~  pond      .  berry     o  golden acorn
-- D  fox den (3 x 3, in the middle)      H  Picou's start     (space) empty path
-- A row open at both ends is a tunnel.
local GARDENS = {
  { -- the clearing
    "#################",
    "#o.............o#",
    "#.##.#.###.#.##.#",
    "#.#..#.....#..#.#",
    "#...##.###.##...#",
    "###...........###",
    "#...##.DDD.##...#",
    " .#....DDD....#. ",
    "#.####.DDD.####.#",
    "#...............#",
    "#.##.###.###.##.#",
    "#.##.###.###.##.#",
    "#.##.#..H..#.##.#",
    "#o.....###.....o#",
    "#################",
  },
  { -- the orchard
    "#################",
    "#o.............o#",
    "#.#.#.##.##.#.#.#",
    "#...............#",
    "#.##.##.#.##.##.#",
    "#.#...........#.#",
    "#...##.DDD.##...#",
    " .#.##.DDD.##.#. ",
    "#...##.DDD.##...#",
    "#.#.#.......#.#.#",
    "#...#.##.##.#...#",
    "#.#...........#.#",
    "#.##.#.#H#.#.##.#",
    "#o...#.....#...o#",
    "#################",
  },
  { -- the two ponds
    "#################",
    "#o.............o#",
    "#.###.#.#.#.###.#",
    "#.....#...#.....#",
    "#.~~.##.#.##.~~.#",
    "#.~~.........~~.#",
    " ....#.DDD.#.... ",
    "####...DDD...####",
    "#....#.DDD.#....#",
    "#.##.........##.#",
    "#....##.#.##....#",
    "#.##.#.....#.##.#",
    "#.##...#H#...##.#",
    "#o...#.....#...o#",
    "#################",
  },
}

local DX = { 1, -1, 0, 0 }        -- 1 right, 2 left, 3 down, 4 up
local DY = { 0, 0, 1, -1 }
local BACK = { 2, 1, 4, 3 }

-- ---- state -----------------------------------------------------------------
local grid = {}                   -- [index] = character
local berries = 0
local hog, foxes = {}, {}
local LIVES = 5                   -- given back at every new level
local score, best, lives, level = 0, 0, LIVES, 1
local extraGiven = false
local state = "intro"             -- intro, title, ready, play, caught, clear, over, pause
local stateT = 0                  -- ms spent in the state
local playT = 0                   -- ms of play on this life
local catcher = nil               -- the fox that got Picou
local power = 0                   -- ms of golden acorn left
local chain = 0                   -- foxes sent home on the current acorn
local clock, last = 0, 0
local jingle = nil
local ready = false


local function idx(c, r) return (r - 1) * COLS + c end

local function wrap(c) return (c - 1) % COLS + 1 end

local function open(c, r)
  if r < 1 or r > ROWS then return false end
  c = wrap(c)
  local ch = grid[idx(c, r)]
  return ch ~= '#' and ch ~= '~' and ch ~= 'D'
end

-- while a character is half way through the tunnel it shows on both sides
local function twin(e)
  if e.p > 0 and e.c == COLS and e.d == 1 then return -COLS * T end
  if e.p > 0 and e.c == 1 and e.d == 2 then return COLS * T end
  return nil
end

local DOOR_C, DOOR_R = 9, 6       -- where a fox steps out of the den
local PACE = 0.81                 -- overall movement speed (hedgehog and foxes)
local EXIT_MS = 600 / PACE

local function centre(c, r)
  return OX + math.floor((c - 1) * T + 7.5), OY + math.floor((r - 1) * T + 7.5)
end

local function px(e)              -- pixel centre of a moving character
  if e.inside then                -- a fox waiting in the den, bobbing
    local x, y = centre(e.slot, 8)
    return x, y + 1 + (math.floor(clock / 300) + e.slot) % 2
  end
  if e.out then                   -- on its way from its place to the door
    local x0, y0 = centre(e.slot, 8)
    local x1, y1 = centre(DOOR_C, DOOR_R)
    local k = e.out
    local across = math.min(1, k * 2.5)
    local up = math.max(0, (k - 0.3) / 0.7)
    return math.floor(x0 + (x1 - x0) * across + 0.5), math.floor(y0 + (y1 - y0) * up + 0.5)
  end
  local c, r = e.c, e.r
  if e.p > 0 then c = c + DX[e.d] * e.p; r = r + DY[e.d] * e.p end
  return OX + math.floor((c - 1) * T + 7.5), OY + math.floor((r - 1) * T + 7.5)
end

-- ---- sound -------------------------------------------------------------------
local TUNES = {
  start = "s:d=16,o=5,b=200:g,8p,g,b,8d6",
  clear = "c:d=16,o=5,b=220:c,e,a,c6,p,a,8e6",
  caught = "d:d=16,o=5,b=180:g6,e6,c6,a,8p,e6,d6,8c6",
  extra = "x:d=32,o=6,b=200:c,f,a,16c7",
}

local function play(name)
  if device.rtttl then jingle = TUNES[name] else device.beep() end
end

-- ---- set-up ------------------------------------------------------------------
-- The tunes are WAV files played by the voice engine, in the background (the RTTTL
-- jingles and beeps freeze the screen, so they are silent while a tune plays). Six calm
-- tunes follow one another, one per garden, plus a faster one while the foxes can be
-- eaten. With voc.section (firmware addition) everything a garden needs is one file,
-- read once into memory during "Ready?", and the game jumps from part to part there:
-- the SD card is then left alone. Without it, each tune is read when it starts.
local TUNE_COUNT = 6
local CAUGHT_MS = 1800
local FEAST_MS = 2000             -- the game holds while Picou celebrates a fox
local TUNES_WAV = {
  intro = { file = "picou_intro.wav", volume = 3 },
  fast = { file = "picou_fast.wav", volume = 2 },
  yum = { file = "picou_yum.wav", volume = 2 },          -- a fox is gobbled
  win = { file = "picou_win.wav", volume = 3 },          -- the dance
  lose = { file = "picou_lose.wav", volume = 3 },        -- the tears
}
for i = 1, TUNE_COUNT do
  local n = (i == 1) and "" or tostring(i)
  TUNES_WAV["game" .. n] = { file = "picou_game" .. n .. ".wav", volume = 2 }
  TUNES_WAV["mix" .. n] = { file = "picou_mix" .. n .. ".wav", volume = 2 }   -- all its parts
end
local SECTIONS = {                                       -- ms in a mix
  calm = { 0, 22500 }, fast = { 22500, 28750 }, quiet = { 28750, 28950 }, caught = { 28950, 30250 },
  yum = { 30250, 32350 },
}
local playing, pending, stopping = nil, nil, false
local section = nil                            -- which part of the mix is looping
local mixThere, noMix = false, false
local polls, needed = 0, 0                     -- how much of the tune is in memory
local retryAt = 0                              -- after a failure, leave the card alone a while
local musicOn = true
local oldVolume = nil
local tuneError = nil                          -- shown on the title screen
local WHY = { [2] = "SD card error", [4] = "bad WAV file", [5] = "speaker busy",
              [7] = "player busy" }

local function hasPlayer() return voc and voc.play and voc.poll and true or false end

local function fileSize(path)
  if not (sdcard and sdcard.size) then return nil end
  return sdcard.size(path)
end

local function fetchTunes()
  if not (sdcard and sdcard.move and sdcard.mkdir) then return end
  for _, t in pairs(TUNES_WAV) do
    local here, there = "/apps/picou/" .. t.file, "/Music/" .. t.file
    if fileSize(here) > 0 then
      sdcard.mkdir("/Music")
      if fileSize(there) > 0 and sdcard.remove then sdcard.remove(there) end
      sdcard.move(here, there)
    end
  end
  mixThere = true
  for name, t in pairs(TUNES_WAV) do
    if name:sub(1, 3) == "mix" and (fileSize("/Music/" .. t.file) or 0) <= 0 then mixThere = false end
  end
end

local function tuneSuffix()                    -- tune 1 to 6, then round again
  local n = (level - 1) % TUNE_COUNT + 1
  return n == 1 and "" or tostring(n)
end
local function calmTune() return "game" .. tuneSuffix() end
local function mixTune() return "mix" .. tuneSuffix() end
local function isMix(name) return name:sub(1, 3) == "mix" end

-- the part of the mix that fits this moment (nil: none, the tune is stopped)
local function wanted()
  if state == "ready" or state == "play" then return power > 0 and "fast" or "calm" end
  if state == "caught" then return stateT < 1220 and "caught" or "quiet" end
  if state == "feast" then return "yum" end
  return nil
end

-- the voice engine reads at most 48 KB at each poll, and keeps at most 1 MB
local function musicLoaded()
  if pending then return false end
  if playing and not stopping then return polls >= needed end
  return true
end

local function useMix() return mixThere and not noMix and voc.section and true or false end

local function start(name)
  local t = TUNES_WAV[name]
  local path = "/Music/" .. t.file
  if fileSize(path) == 0 then
    tuneError, retryAt = t.file .. " not found", clock + 3000
    return
  end
  if voc.volume then
    oldVolume = oldVolume or voc.volume()
    voc.volume(t.volume)
  end
  if voc.play(path) then
    playing, stopping = name, false
    polls, needed = 0, math.ceil(math.min(fileSize(path) or 0, 1048576) / 49152) + 2
    if isMix(name) then
      local want = wanted() or "calm"
      if voc.section(SECTIONS[want][1], SECTIONS[want][2]) then section = want
      else noMix = true; voc.stop(); stopping = true end     -- use the two files instead
    end
  else
    local _, _, _, _, err = voc.poll()
    tuneError, retryAt = WHY[err] or ("player error " .. tostring(err)), clock + 3000
  end
end

local function silence()
  pending = nil
  if playing and not stopping then
    voc.stop()
    stopping = true
  end
end

local function playTune(name)
  if not (musicOn and hasPlayer()) then return false end
  if name == "game" then name = useMix() and mixTune() or (power > 0 and "fast" or calmTune()) end
  if (playing == name and not stopping) or pending == name then return true end
  silence()
  if clock < retryAt then return false end
  if fileSize("/Music/" .. TUNES_WAV[name].file) == 0 then
    tuneError, retryAt = TUNES_WAV[name].file .. " not found", clock + 3000
    return false
  end
  pending = name
  return true
end

-- every tick of a game: the right tune, without a gap when one runs out
local function followMusic()
  if not (musicOn and hasPlayer()) then return end
  local want = wanted()
  if not want then return end
  if playing == mixTune() and not stopping then
    if section ~= want then
      if voc.section(SECTIONS[want][1], SECTIONS[want][2]) then section = want
      else noMix = true; silence() end
    end
  elseif state == "feast" and not useMix() then
    if stateT >= FEAST_MS - 500 then playTune("game") end     -- reload while nothing moves
  elseif state ~= "caught" then
    playTune("game")
  end
end

-- must run every tick while a tune loads, plays and closes
local function pumpMusic()
  if playing then
    local st, _, _, _, err = voc.poll()
    polls = polls + 1
    if err and err ~= 0 then tuneError = WHY[err] or ("player error " .. err) end
    if st == 0 then playing, stopping = nil, false end
  end
  if pending and not playing then
    local name = pending
    pending = nil
    start(name)
  end
end

local function quiet() return not playing and not pending end

local function beep(loud)
  if quiet() then device.beep(loud) end
end

local function setState(s) state = s; stateT = 0 end

local function pause() silence(); setState("pause") end
local function resume() setState("ready"); playTune("game") end   -- a short countdown again

local function toggleMusic()
  musicOn = not musicOn
  store.write("music.txt", musicOn and "on" or "off")
  retryAt, tuneError = 0, nil
  if not musicOn then silence()
  elseif state == "title" then playTune("intro")
  elseif state == "play" or state == "ready" then playTune("game") end
end

-- the note button on the side panel
local function onNote(x, y) return x >= 256 and x < 289 and y >= 196 end

local function placeCharacters()
  hog.c, hog.r, hog.p, hog.d, hog.want = hog.sc, hog.sr, 0, 2, 2
  hog.moving = false
  local waits = { 300, 4000, 8500 }
  for i = 1, 3 do
    local f = foxes[i]
    f.c, f.r, f.p, f.d = DOOR_C, DOOR_R, 0, (i == 1) and 2 or 1
    f.inside, f.out = true, nil
    f.wait = waits[i]
    f.scared = false
  end
  power, chain, playT = 0, 0, 0
end

local function loadGarden()
  local g = GARDENS[(level - 1) % #GARDENS + 1]
  grid = {}
  berries = 0
  for i = 1, 3 do
    foxes[i] = foxes[i] or {}
    foxes[i].slot = 7 + i                        -- its place across the den
  end
  for r = 1, ROWS do
    for c = 1, COLS do
      local ch = g[r]:sub(c, c)
      if ch == 'H' then
        hog.sc, hog.sr = c, r
        ch = ' '
      elseif ch == '.' or ch == 'o' then
        berries = berries + 1
      end
      grid[idx(c, r)] = ch
    end
  end
  placeCharacters()
end

local function newGame()
  score, lives, level, extraGiven = 0, LIVES, 1, false
  retryAt = 0
  loadGarden()
  setState("ready")
  if not playTune("game") then silence(); play("start") end
end

local function saveBest()
  if score > best then
    best = score
    store.write("hiscore.txt", tostring(best))
  end
end

local function addScore(n)
  score = score + n
  if not extraGiven and score >= 5000 then
    extraGiven = true
    lives = lives + 1
    if quiet() then play("extra") end
  end
end

-- ---- movement ----------------------------------------------------------------
local function turnHog()
  local w = hog.want
  if not w or w == hog.d then return end
  if hog.p > 0 then
    if w == BACK[hog.d] then                      -- U-turn: allowed at any moment
      hog.c, hog.r = wrap(hog.c + DX[hog.d]), hog.r + DY[hog.d]
      hog.p, hog.d = 1 - hog.p, w
    elseif hog.p <= 0.45 and open(hog.c + DX[w], hog.r + DY[w]) then
      hog.p, hog.d = 0, w                         -- forgive a slightly late swipe
    end
  end
end

local function eat()
  local i = idx(hog.c, hog.r)
  local ch = grid[i]
  if ch == '.' then
    addScore(10)
  elseif ch == 'o' then
    addScore(50)
    power = math.max(3000, 8000 - (level - 1) * 700)
    chain = 0
    for k = 1, 3 do
      local f = foxes[k]
      f.scared = true
      if not f.inside and not f.out then          -- turn tail
        if f.p > 0 then
          f.c, f.r = wrap(f.c + DX[f.d]), f.r + DY[f.d]
          f.p = 1 - f.p
        end
        f.d = BACK[f.d]
      end
    end
    beep(true)
  else
    return
  end
  grid[i] = ' '
  berries = berries - 1
end

local function moveHog(dist)
  turnHog()
  hog.moving = false
  while dist > 0 do
    if hog.p == 0 then
      local w = hog.want
      if w and open(hog.c + DX[w], hog.r + DY[w]) then hog.d = w end
      if not open(hog.c + DX[hog.d], hog.r + DY[hog.d]) then return end
    end
    local step = math.min(dist, 1 - hog.p)
    hog.p = hog.p + step
    dist = dist - step
    hog.moving = true
    if hog.p >= 0.999 then
      hog.c, hog.r, hog.p = wrap(hog.c + DX[hog.d]), hog.r + DY[hog.d], 0
      eat()
    end
  end
end

-- shortest-path distance from every path tile to (tc, tr)
local function distances(tc, tr)
  local d = { [idx(tc, tr)] = 0 }
  local qc, qr, head = { tc }, { tr }, 1
  while head <= #qc do
    local c, r = qc[head], qr[head]
    head = head + 1
    local n = d[idx(c, r)] + 1
    for k = 1, 4 do
      local a, b = wrap(c + DX[k]), r + DY[k]
      if open(a, b) and not d[idx(a, b)] then
        d[idx(a, b)] = n
        qc[#qc + 1], qr[#qr + 1] = a, b
      end
    end
  end
  return d
end

-- Each fox has a temper: 1 Rusty follows the shortest path, 2 Ginger cuts ahead,
-- 3 Biscuit roams and only pounces when close. Now and then they all drift away.
local function chooseDir(i, f)
  local opts = {}
  for k = 1, 4 do
    if k ~= BACK[f.d] and open(f.c + DX[k], f.r + DY[k]) then opts[#opts + 1] = k end
  end
  if #opts == 0 then f.d = BACK[f.d]; return end
  if #opts == 1 then f.d = opts[1]; return end

  local hc, hr = hog.c, hog.r
  local roaming = (playT % 24000) > 17000
  local luck = math.max(4, 22 - level * 3)        -- % of random turns
  if math.random(100) <= luck then f.d = opts[math.random(#opts)]; return end

  local function near(tc, tr)
    local bk, bv = opts[1], 1e9
    for _, k in ipairs(opts) do
      local v = (wrap(f.c + DX[k]) - tc) ^ 2 + (f.r + DY[k] - tr) ^ 2
      if v < bv then bk, bv = k, v end
    end
    return bk
  end

  if f.scared then
    local bk, bv = opts[1], -1
    for _, k in ipairs(opts) do
      local v = (wrap(f.c + DX[k]) - hc) ^ 2 + (f.r + DY[k] - hr) ^ 2
      if v > bv then bk, bv = k, v end
    end
    f.d = bk
  elseif roaming then
    local corner = { { 2, 2 }, { COLS - 1, 2 }, { 2, ROWS - 1 } }
    f.d = near(corner[i][1], corner[i][2])
  elseif i == 1 then
    local d = distances(hc, hr)
    local bk, bv = opts[1], 1e9
    for _, k in ipairs(opts) do
      local v = d[idx(wrap(f.c + DX[k]), f.r + DY[k])] or 1e9
      if v < bv then bk, bv = k, v end
    end
    f.d = bk
  elseif i == 2 then
    f.d = near(hc + 3 * DX[hog.d], hr + 3 * DY[hog.d])
  else
    if math.abs(f.c - hc) + math.abs(f.r - hr) <= 6 then f.d = near(hc, hr)
    else f.d = opts[math.random(#opts)] end
  end
end

local function moveFox(i, f, dist)
  while dist > 0 do
    if f.p == 0 then chooseDir(i, f) end
    local step = math.min(dist, 1 - f.p)
    f.p = f.p + step
    dist = dist - step
    if f.p >= 0.999 then
      f.c, f.r, f.p = wrap(f.c + DX[f.d]), f.r + DY[f.d], 0
    end
  end
end

local function meet()
  local hx, hy = px(hog)
  local gobbled = false
  for i = 1, 3 do
    local f = foxes[i]
    local fx, fy = px(f)
    if f.inside or (f.out and f.out < 0.7) then fx = -100 end   -- safe in the den
    local gap = math.abs(hx - fx)
    if fx >= -20 then gap = math.min(gap, math.abs(COLS * T - gap)) end   -- through the tunnel too
    if gap < 10 and math.abs(hy - fy) < 10 then
      if f.scared then
        chain = chain + 1
        addScore(200 << (chain - 1))
        f.c, f.r, f.p, f.scared, f.wait = DOOR_C, DOOR_R, 0, false, 4000
        f.inside, f.out = true, nil
        gobbled = true
        beep(true)
      else
        catcher = f
        setState("caught")
        if not (playing == mixTune() and not stopping) then     -- else the mix has the jingle
          silence()
          play("caught")
        end
        return
      end
    end
  end
  if gobbled then
    setState("feast")
    if not useMix() then playTune("yum") end     -- once, else the mix has the jingle
  end
end

local function update(dt)
  local s = dt / 1000 * PACE        -- seconds of movement
  playT = playT + dt

  if power > 0 then
    power = power - dt
    if power <= 0 then
      power = 0
      for i = 1, 3 do foxes[i].scared = false end
    end
  end

  moveHog(4.2 * s)
  meet()
  if state ~= "play" then return end

  local fast = math.min(3.8, 1.9 + (level - 1) * 0.2)    -- Picou runs at 4.2
  for i = 1, 3 do
    local f = foxes[i]
    if f.inside then
      f.wait = f.wait - dt
      if f.wait <= 0 then f.inside, f.out = false, 0 end
    elseif f.out then
      f.out = f.out + dt / EXIT_MS
      if f.out >= 1 then f.out, f.d = nil, math.random(2) end     -- right or left
    else
      moveFox(i, f, (f.scared and 1.5 or fast) * s)
    end
  end
  meet()

  if state == "play" and berries <= 0 then
    addScore(500)
    saveBest()
    setState("clear")
    silence()
    if not playTune("win") then play("clear") end
  end
end

-- ---- drawing -------------------------------------------------------------------
local FOX_SPRITE = table.concat({
  ".k...........k.",
  ".kk.........kk.",
  ".kpk.......kpk.",
  ".kopk.....kpok.",
  ".koookkkkkoook.",
  ".koooooooooook.",
  "koooooooooooook",
  "koeeoooooooeeok",
  "koeeoooooooeeok",
  "wwoooooooooooww",
  "wwwwoooooooowww",
  ".wwwwwooowwwww.",
  "..wwwwwnwwwww..",
  "....wwnnnww....",
  "......wnw......",
})

local PAL_FOX = { k = 0x3a1c0a, o = 0xf2761d, p = 0xffc9a3, e = 0x111111, w = 0xfff1e0, n = 0x111111 }
local PAL_BLUE = { k = 0x17325c, o = 0x4f8fe8, p = 0x9cc4ff, e = 0xffffff, w = 0xd6e8ff, n = 0x17325c }
local PAL_FLASH = { k = 0x6e6e73, o = 0xf2f2f7, p = 0xd1d1d6, e = 0x17325c, w = 0xffffff, n = 0x17325c }

local HEDGE, LEAF, LEAF2 = 0x1f5c2a, 0x2f8a3c, 0x17461f

local function drawGarden()
  for r = 1, ROWS do
    local y = OY + (r - 1) * T
    for c = 1, COLS do
      local x = OX + (c - 1) * T
      local i = idx(c, r)
      local ch = grid[i]
      if ch == '#' then
        canvas.rect(x, y, T, T, HEDGE)
        local v = (c * 7 + r * 13) % 4            -- a little variety in the leaves
        canvas.circle(x + 4 + v, y + 4, 2, LEAF, true)
        canvas.circle(x + 10, y + 9 - v, 2, LEAF, true)
        canvas.circle(x + 4, y + 10, 1, LEAF2, true)
        canvas.pixel(x + 11, y + 3 + v, 0x6fcf5f)
      elseif ch == '~' then
        canvas.rect(x, y, T, T, 0x12507a)
        local w = (math.floor(clock / 400) + c + r) % 3
        canvas.line(x + 2 + w, y + 5, x + 7 + w, y + 5, 0x4aa8d8)
        canvas.line(x + 6 - w, y + 11, x + 11 - w, y + 11, 0x2f86bd)
      elseif ch == '.' then
        canvas.circle(x + 7, y + 8, 2, 0xe0355a, true)
        canvas.pixel(x + 8, y + 5, 0x6fcf5f)
        canvas.pixel(x + 6, y + 7, 0xffb3c1)
      elseif ch == 'o' then
        local b = (math.floor(clock / 250) % 2)
        canvas.circle(x + 7, y + 8, 4 + b, 0xffd23f, true)
        canvas.rect(x + 3 - b, y + 3 - b, 9 + 2 * b, 4, 0x9a5b1e)
        canvas.rect(x + 7, y + 1 - b, 2, 2, 0x9a5b1e)
      end
    end
  end
end

-- an earth mound over three by three tiles, with a dark hollow and a way out on top
local function drawDen()
  local x, y = OX + 7 * T, OY + 6 * T              -- columns 8-10, rows 7-9
  local w = 3 * T
  canvas.rect(x + 1, y + 4, w - 2, w - 5, 0x6b4a2b)
  for i = 0, 4 do
    canvas.circle(x + 6 + i * 8, y + 7, 5, 0x6b4a2b, true)
    canvas.circle(x + 6 + i * 8, y + w - 6, 5, 0x5a3d22, true)
  end
  canvas.rect(x + 1, y + 12, w - 2, 23, 0x1a0f08)                      -- the hollow
  canvas.circle(x + 5, y + 23, 8, 0x1a0f08, true)
  canvas.circle(x + w - 6, y + 23, 8, 0x1a0f08, true)
  canvas.rect(x + 16, y + 1, 13, 12, 0x1a0f08)                         -- the way out
  canvas.pixel(x + 7, y + 6, 0xc99a63); canvas.pixel(x + 36, y + 5, 0xc99a63)
  canvas.pixel(x + 11, y + 39, 0x8d6a44); canvas.pixel(x + 31, y + 41, 0x8d6a44)
  canvas.line(x + 3, y + 3, x + 6, y - 1, 0x6fcf5f)                    -- tufts of grass
  canvas.line(x + 7, y + 3, x + 6, y - 1, 0x6fcf5f)
  canvas.line(x + w - 8, y + 3, x + w - 6, y, 0x6fcf5f)
  canvas.line(x + w - 4, y + 3, x + w - 6, y, 0x6fcf5f)
end

local SPINES = { { 1, 0 }, { .87, .5 }, { .5, .87 }, { 0, 1 }, { -.5, .87 }, { -.87, .5 },
                 { -1, 0 }, { -.87, -.5 }, { -.5, -.87 }, { 0, -1 }, { .5, -.87 }, { .87, -.5 } }

-- Picou: a ball of spines, a tan snout pointing where he goes
local function drawHog(x, y, d, moving, bristle, scale)
  local fx, fy = DX[d], DY[d]
  local spine = 0xb98a5e
  local reach = 8
  if bristle then
    spine = (math.floor(clock / 100) % 2 == 0) and 0xffd23f or 0xfff0b0
    reach = 9
  end
  if scale then reach = reach + scale end
  -- spines all around except toward the snout
  for i = 1, #SPINES do
    local ax, ay = SPINES[i][1], SPINES[i][2]
    if ax * fx + ay * fy < 0.6 then
      canvas.line(x, y, x + math.floor(ax * reach + .5), y + math.floor(ay * reach + .5), spine)
    end
  end
  canvas.circle(x, y, 5, 0x7a5232, true)
  canvas.circle(x + 3 * fx, y + 3 * fy, 4, 0xf0cfa4, true)
  canvas.circle(x + 7 * fx, y + 7 * fy, 1, 0x111111, true)
  -- eye: on the upper side when walking sideways, both eyes when facing up or down
  if fy == 0 then
    canvas.rect(x + 3 * fx - 1, y - 2, 2, 2, 0x111111)
  else
    canvas.rect(x - 3, y + 2 * fy - 1, 2, 2, 0x111111)
    canvas.rect(x + 2, y + 2 * fy - 1, 2, 2, 0x111111)
  end
  if moving then                                   -- tiny paws
    local k = (math.floor(clock / 90) % 2 == 0) and 3 or -3
    if fy == 0 then canvas.rect(x + k - 1, y + 6, 2, 2, 0xf0cfa4)
    else canvas.rect(x + (k > 0 and 5 or -6), y + k - 1, 2, 2, 0xf0cfa4) end
  end
end

local function drawFox(f)
  local x, y = px(f)
  local other = twin(f)
  local pal = PAL_FOX
  if f.scared then
    pal = PAL_BLUE
    if power < 2000 and math.floor(clock / 160) % 2 == 0 then pal = PAL_FLASH end
  end
  canvas.sprite(x - 7, y - 7, 15, FOX_SPRITE, pal)
  if other then canvas.sprite(x + other - 7, y - 7, 15, FOX_SPRITE, pal) end
end

local FOX_HAPPY = table.concat({
  ".k...........k.",
  ".kk.........kk.",
  ".kpk.......kpk.",
  ".kopk.....kpok.",
  ".koookkkkkoook.",
  ".koooooooooook.",
  "kooeoooooooeook",       -- eyes closed with joy
  "koeoeoooooeoeok",
  "koooooooooooook",
  "wwoooonnnooooww",
  "wwwwwwwnwwwwwww",
  ".wnnnnnnnnnnnw.",       -- a wide grin, tongue out
  "..wnrrrrrrrnw..",
  "....wnrrrnw....",
  ".....wnnnw.....",
})
local PAL_HAPPY = { k = 0x3a1c0a, o = 0xf2761d, p = 0xffc9a3, e = 0x111111, w = 0xfff1e0,
                    n = 0x111111, r = 0xff6b7a }

local function heart(x, y)
  canvas.circle(x - 2, y, 2, 0xff5c8a, true)
  canvas.circle(x + 2, y, 2, 0xff5c8a, true)
  for i = 0, 4 do canvas.line(x - 4 + i, y + 1 + i, x + 4 - i, y + 1 + i, 0xff5c8a) end
end

-- twice the usual size, hopping where the catch happened
local function drawHappyFox(f)
  local x, y = px(f)
  x = math.max(20, math.min(236, x))
  y = math.max(30, math.min(218, y))
  local hop = math.floor(math.abs(math.sin(stateT / 130)) * 8)
  canvas.sprite(x - 15, y - 15 - hop, 15, FOX_HAPPY, PAL_HAPPY, 2)
  for i = 0, 2 do
    local k = (stateT / 900 + i / 3) % 1
    heart(x + (i - 1) * 16, y - 18 - math.floor(k * 22))
  end
end

local function drawNote()
  canvas.rect(262, 204, 24, 24, 0x2c352f)
  local col = musicOn and 0xf2f2f7 or 0x6e6e73
  canvas.circle(270, 222, 3, col, true)
  canvas.rect(272, 209, 2, 13, col)
  canvas.line(273, 209, 279, 213, col)
  canvas.line(273, 210, 279, 214, col)
  if not musicOn then
    canvas.line(265, 207, 283, 225, 0xff6b5e)
    canvas.line(266, 207, 284, 225, 0xff6b5e)
  end
end

local function drawPanel()
  canvas.rect(256, 0, 64, 240, 0x101512)
  canvas.line(256, 0, 256, 239, 0x2f8a3c)
  local n = math.min(lives - ((state == "title") and 0 or 1), 6)
  for i = 1, n do
    local col, row = (i - 1) % 3, (i - 1) // 3
    drawHog(270 + col * 19, 152 + row * 20, 1, false, false, -1)
  end
  if state == "play" or state == "ready" or state == "feast" then   -- the direction the game understood
    local dx, dy = DX[hog.want], DY[hog.want]
    local x, y = 288, 191
    for k = 0, 6 do
      local bx, by = x + dx * (6 - k), y + dy * (6 - k)
      canvas.line(bx - dy * k, by - dx * k, bx + dy * k, by + dx * k, 0xffd23f)
    end
  end
  drawNote()
  canvas.rect(292, 204, 24, 24, 0x2c352f)
  if state == "pause" then
    for k = 0, 6 do canvas.line(300 + k, 209 + k, 300 + k, 223 - k, 0xf2f2f7) end
  else
    canvas.rect(298, 210, 4, 12, 0xf2f2f7)
    canvas.rect(306, 210, 4, 12, 0xf2f2f7)
  end
end

local function textW(s)
  local w = 0
  for i = 1, #s do
    local ch = s:sub(i, i)
    if ch:match("[ilI!%.:' ]") then w = w + 4.5
    elseif ch:match("[mwMW]") then w = w + 12
    elseif ch:match("%u") then w = w + 9.5
    else w = w + 8 end
  end
  return math.floor(w * 1.15)
end

-- a sign over the garden: up to three centred lines
local function sign(lines, middle)
  if not lines then
    for i = 1, 3 do screen.hide(10 + i) end
    return
  end
  local h = #lines * 22 + 12
  local y = (middle or 120) - h // 2
  canvas.rect(26, y - 2, 204, h + 4, 0xc9a15a)
  canvas.rect(28, y, 200, h, 0x1c1408)
  for i = 1, 3 do
    local l = lines[i]
    if l then screen.label(10 + i, 128 - textW(l[1]) // 2, y + 8 + (i - 1) * 22, l[1], l[2])
    else screen.hide(10 + i) end
  end
end

local function hud()
  screen.label(1, PX, 8, "Score", 0x8e9a90)
  screen.label(2, PX, 26, tostring(score), 0xffffff)
  screen.label(3, PX, 54, "Best", 0x8e9a90)
  screen.label(4, PX, 72, tostring(math.max(best, score)), 0xffd23f)
  screen.label(5, PX, 108, "Lv " .. level, 0x6fcf5f)
end

-- ---- opening scene: night in the garden ---------------------------------------
local INTRO_MS = 6200
local LETTERS = {          -- 5 x 7 dots, one berry per dot
  { "####.", "#...#", "#...#", "####.", "#....", "#....", "#...." },   -- P
  { "#####", "..#..", "..#..", "..#..", "..#..", "..#..", "#####" },   -- I
  { ".###.", "#...#", "#....", "#....", "#....", "#...#", ".###." },   -- C
  { ".###.", "#...#", "#...#", "#...#", "#...#", "#...#", ".###." },   -- O
  { "#...#", "#...#", "#...#", "#...#", "#...#", "#...#", ".###." },   -- U
}

local function between(t, a, b)            -- 0 before a, 1 after b
  if t <= a then return 0 elseif t >= b then return 1 end
  return (t - a) / (b - a)
end

local function flr(v) return math.floor(v + 0.5) end

-- a big Picou: rolls as a ball (open = 0), then shows his face (open = 1)
local function bigHog(x, y, spin, open, bristle, blink)
  local spine = 0xb98a5e
  local long = 30
  if bristle then
    spine = (math.floor(clock / 90) % 2 == 0) and 0xffd23f or 0xfff0b0
    long = 36
  end
  for i = 0, 23 do
    local a = i * math.pi / 12 + spin
    local ax, ay = math.cos(a), math.sin(a)
    if open < 0.5 or ax < 0.55 then
      local r = (i % 2 == 0) and long or long - 5
      for w = -1, 1 do
        canvas.line(x + flr(-ay * w * 3 + ax * 14), y + flr(ax * w * 3 + ay * 14),
                    x + flr(ax * r), y + flr(ay * r), spine)
      end
    end
  end
  canvas.circle(x, y, 21, 0x7a5232, true)
  if open <= 0 then
    canvas.circle(x + flr(math.cos(spin) * 9), y + flr(math.sin(spin) * 9), 5, 0x8d6240, true)
    return
  end
  local fx = x + flr(16 * open)
  canvas.circle(fx, y + 3, flr(5 + 11 * open), 0xf0cfa4, true)
  canvas.circle(fx + flr(13 * open), y + 7, flr(3 + 5 * open), 0xf0cfa4, true)
  if open > 0.6 then
    canvas.circle(fx + 19, y + 7, 4, 0x111111, true)
    if blink then canvas.line(fx + 1, y - 2, fx + 8, y - 2, 0x111111)
    else
      canvas.circle(fx + 4, y - 2, 3, 0x111111, true)
      canvas.pixel(fx + 5, y - 3, 0xffffff)
    end
    canvas.rect(x - 9, y + 20, 8, 5, 0xf0cfa4)
    canvas.rect(x + 12, y + 20, 8, 5, 0xf0cfa4)
  end
end

local function renderIntro()
  local t = stateT
  canvas.clear(0x070d1c)
  -- moon and fireflies
  canvas.circle(300, 18, 12, 0xf5efc8, true)
  canvas.circle(305, 14, 10, 0x070d1c, true)
  for i = 1, 14 do
    local x = (i * 67 + flr(math.sin(clock / 700 + i) * 9)) % 320
    local y = 12 + (i * 41) % 140 + flr(math.cos(clock / 900 + i * 2) * 7)
    if (math.floor(clock / 260) + i) % 5 ~= 0 then canvas.circle(x, y, 1, 0xd8ff7a, true) end
  end

  -- the foxes: first only eyes in the dark, later they peek over the hedge
  local rise = between(t, 4300, 4800) - between(t, 5300, 5600)
  if rise > 0 then
    canvas.sprite(20, 176 - flr(42 * rise), 15, FOX_SPRITE, PAL_FOX, 3)
    canvas.sprite(255, 176 - flr(42 * rise), 15, FOX_SPRITE, PAL_FOX, 3)
  end

  canvas.rect(0, 172, 320, 68, HEDGE)
  for i = 0, 27 do
    canvas.circle(i * 12, 172, 7 + (i * 5) % 4, HEDGE, true)
    canvas.circle(i * 12 + 4, 184 + (i * 17) % 40, 3, LEAF, true)
    canvas.circle(i * 12 + 8, 196 + (i * 29) % 36, 2, LEAF2, true)
  end
  canvas.rect(0, 226, 320, 14, 0x123a19)

  if t < 1900 and (t % 800) < 620 then
    for _, ex in ipairs({ 36, 52, 268, 284 }) do
      canvas.circle(ex, 190, 3, 0xffb020, true)
      canvas.rect(ex, 188, 1, 5, 0x111111)
    end
  end

  -- Picou rolls in, uncurls, then bristles at the intruders
  local roll = between(t, 500, 2200)
  local x = flr(-40 + 190 * (1 - (1 - roll) ^ 2))
  local spin = (x - 150) / 26
  local bristle = t > 5000 and t < 5800
  local hop = bristle and flr(math.abs(math.sin((t - 5000) / 130)) * 7) or 0
  bigHog(x, 204 - hop, spin, between(t, 2250, 2700), bristle, t > 3100 and t < 3250)
  if t > 5350 and t < 5800 then
    canvas.rect(70, 122, 4, 14, 0xffd23f)
    canvas.rect(70, 140, 4, 4, 0xffd23f)
    canvas.rect(246, 122, 4, 14, 0xffd23f)
    canvas.rect(246, 140, 4, 4, 0xffd23f)
  end

  -- the name, one falling berry at a time
  for n = 1, #LETTERS do
    for row = 1, 7 do
      for col = 1, 5 do
        if LETTERS[n][row]:sub(col, col) == '#' then
          local k = between(t, 2600 + (n - 1) * 220 + (7 - row) * 55,
                               3150 + (n - 1) * 220 + (7 - row) * 55)
          if k > 0 then
            local tx = 26 + (n - 1) * 58 + (col - 1) * 9
            local ty = 40 + (row - 1) * 10
            local y
            if k < 0.75 then y = -8 + (ty + 8) * (k / 0.75) ^ 2
            else y = ty - math.sin((k - 0.75) / 0.25 * math.pi) * 6 end
            y = flr(y)
            canvas.circle(tx, y, 4, 0xe0355a, true)
            canvas.pixel(tx - 1, y - 2, 0xffb3c1)
            canvas.line(tx, y - 4, tx + 2, y - 6, 0x6fcf5f)
          end
        end
      end
    end
  end
  screen.label(20, 116, 4, "tap to skip", 0x5a6478)
  canvas.flip()
end

local tuned = false                              -- the opening tune did start

local function endIntro(skipped)
  screen.hide(20)
  setState("title")
  if skipped then silence() end
  if not tuned then play("start") end
end

-- ---- end of garden / end of game --------------------------------------------------
local WIN_MS, SKIP_MS, AGAIN_MS = 5000, 1200, 1500

-- Picou seen from the front, sitting up. mood: "happy" or "sad"
local function frontHog(x, y, mood, lean, armL, armR, stepL, stepR)
  for i = 0, 22 do                                    -- spines from one flank over to the other
    local a = math.pi * (0.82 + i * 1.36 / 22)
    local ax, ay = math.cos(a), math.sin(a)
    local r = (i % 2 == 0) and 42 or 36
    for w = -1, 1 do
      canvas.line(x + flr(-ay * w * 3 + ax * 20), y + flr(ax * w * 3 + ay * 20),
                  x + flr(ax * r), y + flr(ay * r), 0xb98a5e)
    end
  end
  canvas.circle(x, y, 27, 0x7a5232, true)
  canvas.circle(x - 13, y + 29 - stepL, 7, 0xf0cfa4, true)          -- feet
  canvas.circle(x + 13, y + 29 - stepR, 7, 0xf0cfa4, true)
  local fx, fy = x + lean, y + 5
  canvas.circle(fx - 14, fy - 15, 5, 0xf0cfa4, true)                -- ears
  canvas.circle(fx + 14, fy - 15, 5, 0xf0cfa4, true)
  canvas.circle(fx, fy, 19, 0xf0cfa4, true)
  for side = -1, 1, 2 do                                            -- arms
    local up = side < 0 and armL or armR
    local hx, hy = x + side * (33 + flr(up / 4)), y + 14 - up
    for w = -2, 2 do canvas.line(x + side * 18, y + 13 + w, hx, hy + w, 0xf0cfa4) end
    canvas.circle(hx, hy, 5, 0xf0cfa4, true)
  end
  for side = -1, 1, 2 do
    local ex, ey = fx + side * 8, fy - 5
    if mood == "happy" then                                         -- eyes closed with joy
      for w = 0, 1 do
        canvas.line(ex - 4, ey + 2 + w, ex, ey - 2 + w, 0x111111)
        canvas.line(ex, ey - 2 + w, ex + 4, ey + 2 + w, 0x111111)
      end
      canvas.circle(fx + side * 13, fy + 5, 3, 0xff8f8f, true)      -- cheeks
    else                                                            -- eyes squeezed shut
      for w = 0, 1 do
        canvas.line(ex - side * 4, ey + w, ex + side * 4, ey - 3 + w, 0x111111)
        canvas.line(ex - 4, ey + 2 + w, ex + 4, ey + 2 + w, 0x111111)
      end
    end
  end
  canvas.circle(fx, fy + 3, 4, 0x111111, true)                      -- nose
  if mood == "happy" then
    canvas.circle(fx, fy + 11, 5, 0x6b1f2a, true)                   -- open smile
    canvas.rect(fx - 6, fy + 5, 13, 5, 0xf0cfa4)
    canvas.circle(fx, fy + 3, 4, 0x111111, true)
  else                                                              -- wailing mouth
    local open = 3 + (math.floor(clock / 320) % 2)
    canvas.circle(fx, fy + 13, open, 0x3a1016, true)
    canvas.line(fx - 7, fy + 12, fx - 3, fy + 9, 0x111111)
    canvas.line(fx + 3, fy + 9, fx + 7, fy + 12, 0x111111)
  end
  return fx, fy
end

local function hideGame()                             -- labels of the maze screen
  for i = 1, 5 do screen.hide(i) end
  for i = 11, 13 do screen.hide(i) end
  screen.hide(21)
end

local function centred(id, y, text, color)
  if text then screen.label(id, 160 - textW(text) // 2, y, text, color) else screen.hide(id) end
end

local function note(x, y, col)
  canvas.circle(x, y, 3, col, true)
  canvas.line(x + 3, y, x + 3, y - 11, col)
  canvas.line(x + 3, y - 11, x + 8, y - 7, col)
end

local function renderWin()
  local t = stateT
  canvas.clear(0x2a6fb0)
  canvas.rect(0, 60, 320, 60, 0x3f8fd0)
  canvas.rect(0, 120, 320, 70, 0x6fb6e8)
  for i = 0, 11 do                                    -- a turning sun
    local a = i * math.pi / 6 + t / 900
    canvas.line(278 + flr(math.cos(a) * 20), 44 + flr(math.sin(a) * 20),
                278 + flr(math.cos(a) * 30), 44 + flr(math.sin(a) * 30), 0xffd23f)
  end
  canvas.circle(278, 44, 16, 0xffd23f, true)
  canvas.rect(0, 190, 320, 50, HEDGE)
  for i = 0, 26 do
    canvas.circle(i * 12 + 4, 190, 7, HEDGE, true)
    canvas.circle(i * 12, 202 + (i * 17) % 30, 3, LEAF, true)
    if i % 3 == 0 then canvas.circle(i * 12 + 6, 214 + (i * 7) % 20, 3, 0xff9ac1, true) end
  end
  for i = 1, 26 do                                    -- berries and petals raining
    local x = (i * 53 + flr(math.sin(t / 300 + i) * 6)) % 320
    local y = (i * 37 + flr(t / (7 + i % 4))) % 200
    local col = ({ 0xe0355a, 0xffd23f, 0xff9ac1, 0x6fcf5f })[i % 4 + 1]
    canvas.circle(x, y, 2, col, true)
  end
  -- the dance: hop on each beat, sway every two, arms in turn, then a roll
  local beat = t / 400
  local phase = math.floor(beat / 2) % 4
  local hop = flr(math.abs(math.sin(beat * math.pi)) * 14)
  local x = 160 + flr(math.sin(beat * math.pi / 2) * 34)
  local y = 148 - hop
  canvas.rect(x - 24 + hop // 2, 187, 48 - hop, 4, 0x143d18)
  if phase == 3 and t < 4200 then
    bigHog(x, y, beat * math.pi, 0, true, false)      -- curled up, spinning
  else
    local left = math.floor(beat) % 2 == 0
    local a1, a2 = left and 28 or -2, left and -2 or 28
    if t >= 4200 then a1, a2 = 30, 30 end             -- ta-da
    frontHog(x, y, "happy", flr(math.sin(beat * math.pi) * 4), a1, a2,
             left and 7 or 0, left and 0 or 7)
  end
  for i = 0, 3 do
    local k = (t / 1400 + i / 4) % 1
    local side = (i % 2 == 0) and -1 or 1
    note(x + side * (58 + flr(k * 22)), 150 - flr(k * 80), (i < 2) and 0xffffff or 0xffd23f)
  end
  hideGame()
  centred(30, 18, "Garden " .. level .. " cleared!", 0xffffff)
  centred(31, 42, "Bonus 500", 0xffd23f)
  centred(32, 216, t > SKIP_MS and "tap to go on" or nil, 0xcfeecf)
  canvas.flip()
end

local function renderOver()
  local t = stateT
  canvas.clear(0x0b1226)
  canvas.circle(270, 40, 14, 0xd8d8c0, true)
  canvas.circle(264, 36, 12, 0x0b1226, true)
  for _, c in ipairs({ { 60, 34 }, { 84, 28 }, { 108, 36 }, { 236, 56 }, { 258, 62 } }) do
    canvas.circle(c[1], c[2], 16, 0x2b3550, true)     -- clouds
  end
  canvas.rect(0, 192, 320, 48, 0x14301c)
  for i = 1, 34 do                                    -- rain
    local x = (i * 47) % 320
    local y = (i * 71 + flr(t / 3)) % 190
    canvas.line(x, y, x - 2, y + 7, 0x3d5a8a)
  end
  local sob = (t % 1600 < 700) and (math.floor(t / 90) % 2) * 2 - 1 or 0
  local x, y = 160 + sob, 160 + ((t % 1600 < 700) and 1 or 0)
  local puddle = 18 + math.min(52, flr(t / 90))
  canvas.rect(160 - puddle, 195, puddle * 2, 4, 0x3f8fd0)
  canvas.circle(160 - puddle, 197, 2, 0x3f8fd0, true)
  canvas.circle(160 + puddle, 197, 2, 0x3f8fd0, true)
  local fx, fy = frontHog(x, y, "sad", 0, -12, -12, 0, 0)
  for side = -1, 1, 2 do                              -- two streams of tears
    for i = 0, 3 do
      local k = (t / 620 + i / 4 + (side > 0 and 0.13 or 0)) % 1
      local tx = fx + side * (12 + flr(k * 30))
      local ty = fy - 2 - flr(math.sin(k * math.pi) * 14) + flr(k * k * 36)
      canvas.circle(tx, ty, 3, 0x6fc3ff, true)
      canvas.line(tx, ty - 6, tx, ty - 3, 0x6fc3ff)
      canvas.pixel(tx - 1, ty - 1, 0xe8f6ff)
    end
    canvas.rect(fx + side * 10 - 1, fy - 1, 3, 8, 0x6fc3ff)
  end
  hideGame()
  centred(30, 66, "Game over", 0xff6b5e)
  centred(31, 90, "Score " .. score .. (score >= best and score > 0 and "  (best!)" or ""), 0xffffff)
  centred(32, 214, t > AGAIN_MS and "Tap to play again" or nil, 0x6fcf5f)
  canvas.flip()
end

-- little jumps of joy, facing the player
local function drawJoy(x, y)
  local hop = math.floor(math.abs(math.sin(stateT * math.pi / 400)) * 11)
  canvas.rect(x - 6 + hop // 3, y + 7, 12 - 2 * (hop // 3), 2, 0x040a05)     -- shadow
  drawHog(x, y - hop, 3, false, false)
  local up = 2 + hop // 3                                                  -- arms in the air
  canvas.line(x - 5, y - hop + 3, x - 10, y - hop - up, 0xf0cfa4)
  canvas.line(x + 5, y - hop + 3, x + 10, y - hop - up, 0xf0cfa4)
  for i = 0, 1 do
    local k = (stateT / 700 + i / 2) % 1
    note(x + (i * 2 - 1) * (13 + math.floor(k * 6)), y - 4 - math.floor(k * 18), i == 0 and 0xffffff or 0xffd23f)
  end
end

local function render()
  if state == "intro" then
    renderIntro()
    return
  end
  if state == "clear" then renderWin() return end
  if state == "over" then renderOver() return end
  for i = 30, 32 do screen.hide(i) end
  canvas.clear(0x0b1a0e)
  drawGarden()
  drawDen()

  if state ~= "title" then
    local x, y = px(hog)
    if state == "caught" then
      drawHappyFox(catcher)                        -- only the winner is left
    elseif state == "feast" then
      for i = 1, 3 do drawFox(foxes[i]) end
      drawJoy(x, y)
    else
      local run, other = hog.moving and state == "play", twin(hog)
      drawHog(x, y, hog.d, run, power > 0)
      if other then drawHog(x + other, y, hog.d, run, power > 0) end
      for i = 1, 3 do drawFox(foxes[i]) end
    end
  end
  drawPanel()

  if state == "title" then
    sign({ { "PICOU", 0xffd23f }, { "Swipe, tap or WASD", 0xffffff }, { "Tap to play", 0x6fcf5f } })
  elseif state == "ready" then
    sign({ { "Ready?", 0xffd23f } }, 171)   -- below the den
  elseif state == "pause" then
    sign({ { "Paused", 0xffffff }, { "Tap to resume", 0x6fcf5f } })
  else
    sign(nil)
  end
  hud()
  if state == "title" and tuneError then
    canvas.rect(2, 214, 252, 24, 0x1c1408)
    screen.label(21, 6, 217, "Sound: " .. tuneError, 0xff9f0a)
  else
    screen.hide(21)
  end
  canvas.flip()
end

-- ---- callbacks -------------------------------------------------------------------
function on_open()
  if not canvas.begin() then
    screen.label(1, 16, 110, "Not enough memory for Picou", 0xff6b5e)
    return
  end
  ready = true
  math.randomseed(device.time())
  best = math.floor(tonumber(store.read("hiscore.txt") or "") or 0)
  last = device.time()
  loadGarden()
  render()
  musicOn = store.read("music.txt") ~= "off"
  if hasPlayer() then fetchTunes() elseif musicOn then tuneError = "no audio player in firmware" end
  tuned = playTune("intro")
  pumpMusic()
end

function on_close()
  if oldVolume then voc.volume(oldVolume) end    -- give T-Voc its volume back
end

function on_tick()
  if not ready then return end
  pumpMusic()
  followMusic()
  local now = device.time()
  local dt = math.min(now - last, 80)             -- never jump after a stall
  last = now
  if state ~= "pause" then
    clock = clock + dt
    stateT = stateT + dt
  end

  if state == "intro" then
    if stateT > INTRO_MS then endIntro() end
  elseif state == "ready" then
    if stateT > 1500 and (musicLoaded() or stateT > 6000) then setState("play") end
  elseif state == "play" then
    update(dt)
  elseif state == "feast" then
    if stateT > FEAST_MS and (musicLoaded() or stateT > FEAST_MS + 1000) then setState("play") end
  elseif state == "caught" then
    if stateT > CAUGHT_MS then
      lives = lives - 1
      if lives <= 0 then
        silence()
        saveBest()
        setState("over")
        playTune("lose")
      else
        placeCharacters()
        setState("ready")
        playTune("game")
      end
    end
  elseif state == "clear" then
    if stateT > WIN_MS then
      level = level + 1
      lives = math.max(lives, LIVES)         -- all lives back (a bonus one is kept)
      loadGarden()
      setState("ready")
      playTune("game")
    end
  end

  render()

  if jingle and quiet() then                       -- blocking: show the frame first
    if canvas.flip_now then canvas.flip_now() end
    device.rtttl(jingle)
    jingle = nil
    last = device.time()
  end
end

-- The finger steers like a stick that follows it around: each time it has travelled
-- STEP pixels from the last reference point, that stretch gives the direction and the
-- reference moves up to the finger. A finger held still keeps the current direction.
local STEP = 11
local ox, oy, ax, ay = 0, 0, 0, 0       -- where the finger landed, reference point
local steered, noTap = false, false

local function far(dx, dy) return math.max(math.abs(dx), math.abs(dy)) end

local function axis(dx, dy)
  if math.abs(dx) >= math.abs(dy) then return dx > 0 and 1 or 2 end
  return dy > 0 and 3 or 4
end

local function steer(dx, dy)
  local d = axis(dx, dy)
  -- close to 45 degrees, stay on the axis already chosen
  local major, minor = far(dx, dy), math.min(math.abs(dx), math.abs(dy))
  if steered and DX[d] * DX[hog.want] + DY[d] * DY[hog.want] == 0 and major < minor * 1.2 then
    return
  end
  hog.want = d
  steered = true
end

function on_touch(x, y)
  if not ready then return end
  ox, oy, ax, ay = x, y, x, y
  steered, noTap = false, false
  if onNote(x, y) and (state == "title" or state == "pause") then
    noTap = true
    toggleMusic()
    return
  end
  -- a touch that skips, starts or resumes is not a tap, but it may go on to steer
  if state == "intro" then
    noTap = true
    endIntro(true)
  elseif state == "title" or (state == "over" and stateT > AGAIN_MS) then
    noTap = true
    newGame()
  elseif state == "clear" and stateT > SKIP_MS then
    noTap = true
    stateT = WIN_MS + 1
  elseif state == "pause" then
    noTap = true
    resume()
  end
end

-- "Ready?" does not make the player wait: the first move starts the garden
local function firstMove() if state == "ready" then setState("play") end end

function on_drag(x, y)
  if not ready then return end
  if state ~= "play" and state ~= "ready" and state ~= "feast" then
    ax, ay = x, y
    return
  end
  local dx, dy = x - ax, y - ay
  if far(dx, dy) < STEP then return end
  steer(dx, dy)
  ax, ay = x, y
  firstMove()
end

function on_release(x, y)
  if not ready or noTap or steered then return end
  if state ~= "play" and state ~= "ready" and state ~= "feast" then return end
  local tx, ty = x - ox, y - oy
  if far(tx, ty) >= 8 then                         -- a flick too quick to be followed
    steer(tx, ty)
    firstMove()
  elseif onNote(ox, oy) then
    toggleMusic()
  elseif ox >= 256 then
    pause()
  else
    local hx, hy = px(hog)
    hog.want = axis(ox - hx, oy - hy)
    firstMove()
  end
end

local KEYS = { d = 1, a = 2, s = 3, w = 4 }       -- right, left, down, up

function on_key(k)
  if not ready then return end
  k = k:lower()
  local dir = KEYS[k]
  local go = (k == " " or k == "enter")
  if state == "intro" then
    endIntro(true)
  elseif k == "m" then
    toggleMusic()
  elseif state == "title" then
    if go or dir then newGame() end
  elseif state == "over" then                      -- not W A S D: still held when the game ends
    if go and stateT > AGAIN_MS then newGame() end
  elseif state == "clear" then
    if go and stateT > SKIP_MS then stateT = WIN_MS + 1 end
  elseif state == "pause" then
    if dir then hog.want = dir end
    if go or dir or k == "p" then resume() end
  elseif go or k == "p" then
    if state == "play" or state == "ready" or state == "feast" then pause() end
  elseif dir then
    hog.want = dir
    firstMove()
  end
end
