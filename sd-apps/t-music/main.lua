-- T-Music -- a music player for the T-Deck Plus: plays the audio files of the /Music folder of the SD card
-- Copy to the T-Deck's SD card: /apps/t-music/main.lua   (+ name.txt = "T-Music" and icon.txt)
--
-- Needs the patched T-UI firmware (voc.* API, src/TDeckVoc.cpp + TDeckVocMus.cpp). T-Music does NOT need the
-- T-voc app: it only uses the audio engine that is built into the firmware.
--
--   Music list ......... the files of /Music (tap a row to select it, slide a finger up / down to scroll;
--                        while playing, tapping another file plays that one instead)
--   (>) / (||) ......... play the selected file / pause (play on from the same place)
--   ([]) ............... stop
--   (|<) / (>|) ........ previous / next file (|< restarts the current file when it has played for 3 s)
--   progress bar ....... shown while playing: slide its knob to jump anywhere in the file
--   VU meter ........... 8 frequency bands, the same as T-voc
--   Vol 1-5 ............ playback volume (drag the knob, or tap on the track)
--   Repeat ............. off / all (back to the first file after the last one) / one (the same file again)
--   Shuffle ............ random order
--   Infos .............. format, channels, rate, bit rate, length, size and date of the selected file
--
-- Formats: WAV (PCM 8/16/24/32-bit, float, IMA ADPCM, GSM 6.10), Codec2 (.c2), MP3, AAC (raw ADTS .aac),
-- FLAC and Ogg Opus (.opus, .ogg, .oga). NOT played: Ogg Vorbis (the firmware has no Vorbis decoder) and .m4a
-- (MP4 container). Files in sub-folders of /Music are not listed.
-- Look: Material 3 dark theme, like T-voc.

local MUSIC_DIR = "/Music" -- at the root of the SD card

-- states reported by voc.poll()
local ST_IDLE, ST_REC, ST_SAVE, ST_LOAD, ST_PLAY, ST_PAUSE, ST_CONV = 0, 1, 2, 3, 4, 5, 6 -- CONV: Codec2 file being decoded

local ERR_TXT = {
  [1] = "Not enough memory", [2] = "SD card error", [4] = "Cannot read this audio file",
  [5] = "Speaker busy - try again", [6] = "Bad file name", [7] = "Busy - try again",
  [11] = "SD: no card detected", [17] = "Ogg Vorbis is not supported", [18] = "M4A / MP4 is not supported",
}

-- ---- palette (Material 3, dark) ------------------------------------------------------------------
local C_SURFACE    = 0x1c1c1e -- empty list row
local C_SURFACE_HI = 0x2b2930 -- chips, buttons at rest, tracks
local C_OUTLINE    = 0x49454f
local C_TEXT       = 0xe6e0e9
local C_TEXT_DIM   = 0x938f99
local C_REC        = 0xff453a
local C_PLAY       = 0x0a84ff
local C_PLAY_C     = 0x0b3a6b -- selected row
local C_WARN       = 0xffb020
local C_OK         = 0x30d158
local C_WHITE      = 0xffffff
local C_NOW        = 0x64d2ff -- name of the file being played (readable on a selected row too)

-- ---- layout (320 x 240) ----------------------------------------------------------------------------
local SL_LBL_Y, SL_TRACK_Y, SL_KNOB = 26, 54, 14
local SL_ZONE_Y0, SL_ZONE_Y1 = 24, 64
local SLIDER = {x = 16, w = 88}                       -- Vol
local CHIPS = {{x = 116, y = 32, w = 88, h = 28}, {x = 216, y = 32, w = 88, h = 28}} -- Repeat, Shuffle
local LIST_X, LIST_Y, ROW_W, ROW_H, ROW_GAP, ROWS = 136, 84, 162, 28, 4, 3
local ROW_STEP = ROW_H + ROW_GAP
local LIST_H = ROWS * ROW_H + (ROWS - 1) * ROW_GAP
local SB_X, SB_W = 302, 4
local BAR_Y, BAR_H = 210, 28
local ACTS = {{16, 40}, {60, 40}, {104, 40}, {148, 40}, {196, 108}} -- (>), ([]), (|<), (>|), Infos
local MSG_Y = 187
-- VU meter (8 bands, 10 segments, the top 3 red): same numbers as T-voc
local VU_X, VU_BOTTOM, VU_BAR_W, VU_GAP, VU_SEG, VU_SEGS, VU_GREEN = 17, 164, 11, 2, 10, 10, 7
local VU_TIME_Y = 165
local PR_X0, PR_X1, PR_Y, PR_KNOB, PR_ZONE_Y0, PR_ZONE_Y1 = 16, 304, 196, 16, 182, 208

-- element ids (unique across labels, boxes and lines; at most ~80 elements)
local ID_TITLE, ID_STATUS = 1, 2
local ID_CHIP_BG, ID_CHIP_LBL = {3, 4}, {8, 9}
local ID_SL_TRACK, ID_SL_LBL, ID_SL_FILL, ID_SL_KNOB = 10, 13, 16, 5
local ID_TIMER = 23
local ID_HEADER = 30
local ID_ROW_BG = {31, 32, 33}
local ID_ROW_NAME = {34, 35, 36}
local ID_ROW_DUR = {37, 38, 39}
local ID_SB_THUMB = 41
local ID_ACT_BG = {44, 94, 95, 46, 45}   -- (>), ([]), (|<), (>|), Infos
local ID_ACT_LBL = 47                    -- "Infos"
local ID_MSG = 50
local ID_DLG_BOX, ID_DLG_TITLE, ID_DLG_SUB, ID_DLG_OK, ID_DLG_OK_L = 52, 53, 54, 58, 60
local DLG_IDS = {52, 53, 54, 58, 60}
local ID_VU_G = {62, 63, 64, 65, 66, 67, 68, 69}
local ID_VU_R = {70, 71, 72, 73, 74, 75, 76, 77}
local ID_VU_GAP = {78, 79, 80, 81, 82, 83, 84, 85, 86}
local ID_PR_TRACK, ID_PR_FILL, ID_PR_KNOB = 87, 88, 89
local IC = {pp = {90, 91, 92, 96}, stop = 93, prev = {19, 22, 28, 29}, next = {24, 25, 27, 40}}
local PR_IDS = {ID_PR_TRACK, ID_PR_FILL, ID_PR_KNOB}

-- ---- state ---------------------------------------------------------------------------------------------
local ready = false
local st, lastSt = ST_IDLE, ST_IDLE
local pa, pb = 0, 0             -- last voc.poll() values (ms played, ms total)
local files = {}                -- file names of /Music, sorted
local sel, top = 0, 0           -- selected index (0 = none), rows scrolled past
local dur = {}                  -- name -> duration in ms (false = unknown), filled a file at a time
local volStep, repMode, shuffle = 3, 0, false -- repMode: 0 off, 1 all, 2 one
local msgText, msgColor, msgUntil = "", C_TEXT_DIM, 0
local listTouch, listMoved, touchY0, touchTop0, touchRow = false, false, 0, 0, 0
local slider = false
local vu = {0, 0, 0, 0, 0, 0, 0, 0}
local prShown = false
local seeking, seekMs = false, 0
local playingName, playingIdx = nil, 0 -- file being played or paused
local pendingPlay = nil         -- file to start as soon as the current one has stopped
local chain, fails = false, 0   -- chain: go on with the next file when one ends; fails: files in a row that did not play
local startedAt = 0             -- device.time() when the current file started (for the |< button)
local dlg, entry = nil, ""      -- dialog: nil or "info"; its text
local folderOk = true

-- ---- helpers ----------------------------------------------------------------------------------------------
-- Exact text widths: the advance (px) of each character of the screen font (ASCII 32..126, no kerning)
local GLYPH_W = {4,4,6,11,10,14,11,3,5,5,6,9,4,6,4,6,11,6,9,9,11,9,10,10,10,10,4,4,9,9,9,9,17,12,12,12,13,11,10,12,13,5,8,12,10,15,13,13,12,13,12,10,9,13,11,18,11,10,11,5,6,5,9,8,10,11,11,9,11,10,6,11,11,4,5,10,4,17,11,10,11,11,7,8,7,11,9,14,9,9,8,6,5,6,9}
local function textW(s)
  local w = 0
  for i = 1, #s do
    local c = s:byte(i)
    if c >= 32 and c <= 126 then w = w + GLYPH_W[c - 31]
    elseif c >= 0xC0 then w = w + 9 end -- (UTF-8: one character per lead byte)
  end
  return w
end
local LINE_H = 22
local function centreX(x0, boxW, text) return x0 + (boxW - textW(text)) // 2 end
local function midY(y0, boxH) return y0 + (boxH - LINE_H) // 2 end
local function mmss(ms)
  local s = ms // 1000
  return string.format("%d:%02d", s // 60, s % 60)
end

-- Cached drawing: the screen keeps every element by id, so only send what actually changed.
local cacheB, cacheL = {}, {}
local function B(id, x, y, w, h, c, r)
  local k = cacheB[id]
  if k and k[1] == x and k[2] == y and k[3] == w and k[4] == h and k[5] == c and k[6] == r then return end
  if not k then k = {}; cacheB[id] = k end
  k[1], k[2], k[3], k[4], k[5], k[6] = x, y, w, h, c, r
  screen.box(id, x, y, w, h, c, r)
end
local function L(id, x, y, text, c)
  local k = cacheL[id]
  if k and k[1] == x and k[2] == y and k[3] == text and k[4] == c then return end
  if not k then k = {}; cacheL[id] = k end
  k[1], k[2], k[3], k[4] = x, y, text, c
  screen.label(id, x, y, text, c)
end
local function say(text, color)
  msgText = text
  msgColor = color or C_TEXT_DIM
  msgUntil = (text ~= "") and (device.time() + 3500) or 0
end
local function forget(id) cacheB[id] = nil; cacheL[id] = nil end
local function hideIds(list) for _, id in ipairs(list) do screen.hide(id); forget(id) end end

local function fit(text, w)
  if textW(text) <= w then return text end
  while #text > 1 and textW(text .. "..") > w do text = text:sub(1, -2) end
  return text .. ".."
end

-- Selected name too long for its row: it scrolls one character at a time, waits at both ends.
local MQ_HOLD, MQ_STEP = 1500, 220
local mqKey, mqT0 = nil, 0
local function nextChar(t, i)
  i = i + 1
  while i <= #t and t:byte(i) >= 0x80 and t:byte(i) < 0xC0 do i = i + 1 end
  return i
end
local function clip(t, w)
  local e = 0
  while e < #t do
    local n = nextChar(t, e + 1) - 1
    if textW(t:sub(1, n)) > w then break end
    e = n
  end
  return t:sub(1, e)
end
local function marquee(key, text, w)
  if textW(text) <= w then return text end
  local now = device.time()
  if key ~= mqKey then mqKey, mqT0 = key, now end
  local starts = {1}
  while textW(text:sub(starts[#starts])) > w do starts[#starts + 1] = nextChar(text, starts[#starts]) end
  local steps = #starts - 1
  local cycle = MQ_HOLD + steps * MQ_STEP + MQ_HOLD
  local t = (now - mqT0) % cycle
  local k = (t < MQ_HOLD) and 0 or math.min(steps, math.floor((t - MQ_HOLD) / MQ_STEP) + 1)
  if k == 0 then return fit(text, w) end
  return clip(text:sub(starts[k + 1]), w)
end

local function disp(nm) return (nm:gsub("%.%w+$", "")) end   -- name without its extension
local function path(nm) return MUSIC_DIR .. "/" .. nm end

-- ---- settings ----------------------------------------------------------------------------------------------
local function savePrefs()
  store.write("prefs.txt", string.format("vol=%d\nrep=%d\nshuf=%d\n", volStep, repMode, shuffle and 1 or 0))
end
local function loadPrefs()
  local data = store.read("prefs.txt")
  if data then
    local v = {}
    for k, val in data:gmatch("(%a+)=(%-?%d+)") do v[k] = tonumber(val) end
    if v.vol and v.vol >= 1 and v.vol <= 5 then volStep = math.floor(v.vol) end
    if v.rep and v.rep >= 0 and v.rep <= 2 then repMode = math.floor(v.rep) end
    shuffle = (v.shuf == 1)
  end
  volStep = voc.volume(volStep)
end

-- ---- the list ------------------------------------------------------------------------------------------------
local function maxTop()
  local m = #files - ROWS
  return m > 0 and m or 0
end
local function clampScroll()
  if sel > 0 then
    if sel <= top then top = sel - 1 end
    if sel > top + ROWS then top = sel - ROWS end
  end
  if top > maxTop() then top = maxTop() end
  if top < 0 then top = 0 end
end

-- the sorted list of /Music, read by pages of 200 names (the firmware keeps the sorted list in memory between pages)
local function scan()
  local keep = files[sel]
  local all, skip = {}, 0
  while skip < 1000 do
    local names, total = voc.list(MUSIC_DIR, skip, 200)
    if not names then
      folderOk = false
      files = {}
      sel, top = 0, 0
      return
    end
    for _, nm in ipairs(names) do all[#all + 1] = nm end
    skip = skip + #names
    if #names == 0 or skip >= total then break end
  end
  folderOk = true
  files = all
  sel = 0
  if keep then for i, nm in ipairs(files) do if nm == keep then sel = i end end end
  if sel == 0 and #files > 0 then sel = 1 end
  clampScroll()
end

-- duration of a file (ms), or nil when it was not looked up yet; one file per call at most (see on_tick)
local function durationOf(nm, lookup)
  local d = dur[nm]
  if d ~= nil or not lookup then return d or nil end
  local r = voc.details(path(nm))
  dur[nm] = (r and r.ok and r.ms and r.ms > 0) and r.ms or false
  return dur[nm] or nil
end

-- ---- playing ---------------------------------------------------------------------------------------------------
local function startPlay(idx)
  local nm = files[idx]
  if not nm then return end
  playingName, playingIdx = nm, idx
  startedAt = device.time()
  sel = idx
  clampScroll()
  if voc.play(path(nm)) then say("", C_TEXT_DIM) end -- on failure the reason arrives with voc.poll() (onError)
end

-- index of the file after (dir = 1) or before (dir = -1) the current one, nil when the list is over
local function neighbour(dir, auto)
  local n = #files
  if n == 0 then return nil end
  local cur = (playingName and playingIdx > 0) and playingIdx or sel
  if auto and repMode == 2 then return cur end -- repeat one (only when a file ends by itself)
  if shuffle and n > 1 then
    local i = cur
    while i == cur do i = math.random(1, n) end
    return i
  end
  local i = cur + dir
  if i > n then
    if repMode == 1 or not auto then i = 1 else return nil end
  elseif i < 1 then
    i = n
  end
  return i
end

-- go to another file: now when nothing plays, else after the current one has stopped
local function gotoFile(idx)
  if not idx then return end
  chain = true
  if st == ST_IDLE then
    startPlay(idx)
  else
    pendingPlay = idx
    voc.stop()
  end
end

local function playPause()
  if st == ST_PLAY or st == ST_LOAD then
    voc.pause()
  elseif st == ST_PAUSE and sel > 0 then
    if files[sel] == playingName then
      voc.resume()
    else
      chain = true
      pendingPlay = sel
      voc.stop()
    end
  elseif st == ST_IDLE and sel > 0 then
    chain, fails = true, 0
    startPlay(sel)
  end
end

local function stopAll()
  chain = false
  pendingPlay = nil
  if st == ST_PLAY or st == ST_LOAD or st == ST_PAUSE or st == ST_CONV then voc.stop() end
end

local function onState(prev, cur, err)
  if cur == ST_PLAY then fails = 0 end
  if cur == ST_IDLE and err == 0 and (prev == ST_PLAY or prev == ST_LOAD or prev == ST_PAUSE or prev == ST_CONV) then
    local ended = (prev == ST_PLAY and chain and not pendingPlay)
    playingName = nil
    if ended then -- the file ended by itself: the next one
      local nx = neighbour(1, true)
      if nx then startPlay(nx) else chain = false end
    end
  end -- (with an error, onError decides)
end

-- a file that could not play (unsupported, unreadable...): the reason is on screen, go on with the next one
-- (at most 3 in a row, so a folder full of unsupported files does not loop)
local function onError(err)
  say(ERR_TXT[err] or ("Error " .. err), C_WARN)
  if st ~= ST_IDLE then return end -- (an error while a file goes on playing: only the message)
  if chain and not pendingPlay and fails < 3 and playingName then
    fails = fails + 1
    local nx = neighbour(1, false)
    if nx then startPlay(nx) else chain = false; playingName = nil end
  else
    chain = false
    playingName = nil
  end
end

local function progressMs(x)
  local x0, x1 = PR_X0 + PR_KNOB // 2, PR_X1 - PR_KNOB // 2
  local f = (x - x0) / (x1 - x0)
  if f < 0 then f = 0 elseif f > 1 then f = 1 end
  return math.floor(f * pb)
end

-- ---- drawing -----------------------------------------------------------------------------------------------------
local FMT = {[1] = "PCM", [3] = "PCM float", [0x11] = "IMA ADPCM", [0x31] = "GSM 6.10", [0xC2] = "Codec2",
  [0x1001] = "MP3", [0x1002] = "AAC (ADTS)", [0x1003] = "FLAC", [0x1004] = "Ogg Opus"}
local REP_TXT = {[0] = "Repeat off", [1] = "Repeat all", [2] = "Repeat one"}

local function draw()
  local playing = (st == ST_PLAY or st == ST_LOAD)
  local paused = (st == ST_PAUSE)
  local active = playing or paused or st == ST_CONV

  -- 1) boxes ---------------------------------------------------------------------------------------
  -- Vol slider: grey track, blue part up to the knob, white knob
  local x0, x1 = SLIDER.x + SL_KNOB // 2, SLIDER.x + SLIDER.w - SL_KNOB // 2
  local kx = x0 + (x1 - x0) * (volStep - 1) // 4
  B(ID_SL_TRACK, x0, SL_TRACK_Y - 2, x1 - x0, 4, C_SURFACE_HI, 2)
  B(ID_SL_FILL, x0, SL_TRACK_Y - 2, math.max(2, kx - x0), 4, C_PLAY, 2)
  B(ID_SL_KNOB, kx - SL_KNOB // 2, SL_TRACK_Y - SL_KNOB // 2, SL_KNOB, SL_KNOB, C_WHITE, SL_KNOB)
  -- chips: Repeat, Shuffle (blue = on)
  local chipOn = {repMode ~= 0, shuffle}
  for i = 1, 2 do
    local c = CHIPS[i]
    B(ID_CHIP_BG[i], c.x, c.y, c.w, c.h, chipOn[i] and C_PLAY_C or C_SURFACE_HI, 10)
  end

  -- VU meter: bars first, then the black gap boxes on top of them, so every bar is cut at the same rows
  for i = 1, 8 do
    local x, n = VU_X + (i - 1) * (VU_BAR_W + VU_GAP), vu[i]
    local g, r = math.min(n, VU_GREEN), math.max(0, n - VU_GREEN)
    if g > 0 then B(ID_VU_G[i], x, VU_BOTTOM - g * VU_SEG, VU_BAR_W, g * VU_SEG - 2, C_OK, 0)
    else B(ID_VU_G[i], x, VU_BOTTOM - 2, VU_BAR_W, 2, 0x000000, 0) end
    if r > 0 then B(ID_VU_R[i], x, VU_BOTTOM - n * VU_SEG, VU_BAR_W, r * VU_SEG, C_REC, 0)
    else B(ID_VU_R[i], x, VU_BOTTOM - 2, VU_BAR_W, 2, 0x000000, 0) end
  end
  for k = 1, VU_SEGS - 1 do
    B(ID_VU_GAP[k], VU_X - 1, VU_BOTTOM - k * VU_SEG - 2, 8 * (VU_BAR_W + VU_GAP), 2, 0x000000, 0)
  end

  -- progress bar (playing / paused): a knob to drag. The message line makes room for it.
  if playing or paused then
    local pos = seeking and seekMs or pa
    local frac = (pb > 0) and (pos / pb) or 0
    if frac < 0 then frac = 0 elseif frac > 1 then frac = 1 end
    local bx0, bx1 = PR_X0 + PR_KNOB // 2, PR_X1 - PR_KNOB // 2
    local bk = bx0 + math.floor((bx1 - bx0) * frac)
    if not prShown then screen.hide(ID_MSG); forget(ID_MSG) end
    B(ID_PR_TRACK, bx0, PR_Y - 2, bx1 - bx0, 4, C_SURFACE_HI, 2)
    B(ID_PR_FILL, bx0, PR_Y - 2, math.max(2, bk - bx0), 4, C_PLAY, 2)
    B(ID_PR_KNOB, bk - PR_KNOB // 2, PR_Y - PR_KNOB // 2, PR_KNOB, PR_KNOB, seeking and C_PLAY or C_WHITE, PR_KNOB)
    prShown = true
  elseif prShown then
    hideIds(PR_IDS)
    prShown = false
  end

  for i = 1, ROWS do
    local idx = top + i
    local color = C_SURFACE
    if idx <= #files then color = (idx == sel) and C_PLAY_C or C_SURFACE_HI end
    B(ID_ROW_BG[i], LIST_X, LIST_Y + (i - 1) * ROW_STEP, ROW_W, ROW_H, color, 8)
  end

  local mt = maxTop()
  if mt > 0 then
    local th = math.max(14, LIST_H * ROWS // #files)
    local ty = LIST_Y + (LIST_H - th) * top // mt
    B(ID_SB_THUMB, SB_X, ty, SB_W, th, C_TEXT_DIM, 2)
  else
    B(ID_SB_THUMB, SB_X, LIST_Y, SB_W, LIST_H, C_SURFACE, 2)
  end

  -- bottom buttons: (>)/(||), ([]), (|<), (>|), Infos
  local canPlay = (#files > 0)
  local ppOn = active or (canPlay and sel > 0)
  local ppC = ppOn and C_PLAY or C_SURFACE_HI
  B(ID_ACT_BG[1], ACTS[1][1], BAR_Y, ACTS[1][2], BAR_H, ppC, 14)
  B(ID_ACT_BG[2], ACTS[2][1], BAR_Y, ACTS[2][2], BAR_H, active and C_REC or C_SURFACE_HI, 14)
  B(ID_ACT_BG[3], ACTS[3][1], BAR_Y, ACTS[3][2], BAR_H, C_SURFACE_HI, 14)
  B(ID_ACT_BG[4], ACTS[4][1], BAR_Y, ACTS[4][2], BAR_H, C_SURFACE_HI, 14)
  B(ID_ACT_BG[5], ACTS[5][1], BAR_Y, ACTS[5][2], BAR_H, C_SURFACE_HI, 14)
  -- their icons (created after the boxes -> drawn on top)
  local cy, cx = BAR_Y + BAR_H // 2, ACTS[1][1] + ACTS[1][2] // 2
  local gc = ppOn and C_WHITE or C_TEXT_DIM
  if playing then -- pause: 2 bars (the 3rd piece vanishes into the button)
    B(IC.pp[1], cx - 6, cy - 6, 4, 12, gc, 1)
    B(IC.pp[2], cx + 2, cy - 6, 4, 12, gc, 1)
    B(IC.pp[3], cx, cy, 1, 1, ppC, 0)
    B(IC.pp[4], cx, cy, 1, 1, ppC, 0)
  else            -- play: a triangle in 4 steps
    B(IC.pp[1], cx - 5, cy - 7, 3, 14, gc, 0)
    B(IC.pp[2], cx - 2, cy - 5, 3, 10, gc, 0)
    B(IC.pp[3], cx + 1, cy - 3, 3, 6, gc, 0)
    B(IC.pp[4], cx + 4, cy - 1, 3, 2, gc, 0)
  end
  B(IC.stop, ACTS[2][1] + ACTS[2][2] // 2 - 6, cy - 6, 12, 12, active and C_WHITE or C_TEXT_DIM, 2)
  local nc = canPlay and C_WHITE or C_TEXT_DIM
  local px = ACTS[3][1] + ACTS[3][2] // 2     -- (|<): a bar, then a triangle pointing left
  B(IC.prev[1], px - 7, cy - 6, 2, 12, nc, 0)
  B(IC.prev[2], px - 4, cy - 1, 3, 2, nc, 0)
  B(IC.prev[3], px - 1, cy - 4, 3, 8, nc, 0)
  B(IC.prev[4], px + 2, cy - 7, 3, 14, nc, 0)
  local nx = ACTS[4][1] + ACTS[4][2] // 2     -- (>|): a triangle pointing right, then a bar
  B(IC.next[1], nx - 5, cy - 7, 3, 14, nc, 0)
  B(IC.next[2], nx - 2, cy - 4, 3, 8, nc, 0)
  B(IC.next[3], nx + 1, cy - 1, 3, 2, nc, 0)
  B(IC.next[4], nx + 5, cy - 6, 2, 12, nc, 0)

  -- 2) labels ---------------------------------------------------------------------------------------------
  L(ID_TITLE, 16, 8, "T-Music", C_TEXT)
  local stText, stColor = "Ready", C_OK
  if st == ST_CONV then stText, stColor = "Loading...", C_WARN
  elseif playing then stText, stColor = "Playing", C_PLAY
  elseif paused then stText, stColor = "Paused", C_WARN end
  L(ID_STATUS, 304 - math.floor(textW(stText)), 8, stText, stColor)

  local vt = "Vol " .. volStep
  L(ID_SL_LBL, centreX(SLIDER.x, SLIDER.w, vt), SL_LBL_Y, vt, slider and C_WHITE or C_TEXT_DIM)
  local ct = {REP_TXT[repMode], "Shuffle"}
  for i = 1, 2 do
    local c = CHIPS[i]
    L(ID_CHIP_LBL[i], centreX(c.x, c.w, ct[i]), midY(c.y, c.h), ct[i], chipOn[i] and C_NOW or C_TEXT_DIM)
  end

  local t = "0:00"
  if st == ST_CONV then
    t = string.format("%d%%", pb > 0 and (pa * 100 // pb) or 0)
  elseif active then
    t = (pb > 0) and (mmss(seeking and seekMs or pa) .. " / " .. mmss(pb)) or mmss(pa)
  end
  L(ID_TIMER, centreX(VU_X, 8 * (VU_BAR_W + VU_GAP), t), VU_TIME_Y, t, active and ((seeking or paused) and C_TEXT or C_PLAY) or C_TEXT_DIM)

  local header = folderOk and ((#files > 0) and string.format("Music (%d)", #files) or "No audio file in /Music")
    or "No /Music folder on the card"
  L(ID_HEADER, LIST_X, 64, header, C_TEXT_DIM)
  for i = 1, ROWS do
    local idx = top + i
    local y = LIST_Y + (i - 1) * ROW_STEP + 5
    if idx <= #files then
      local nm = files[idx]
      local d = durationOf(nm, false)
      local ds = d and mmss(d) or ""
      local dw = textW(ds)
      L(ID_ROW_DUR[i], LIST_X + ROW_W - 8 - math.floor(dw), y, ds, C_TEXT_DIM)
      local nw = ROW_W - 24 - dw
      local shown = (idx == sel) and marquee(nm, disp(nm), nw) or fit(disp(nm), nw)
      L(ID_ROW_NAME[i], LIST_X + 8, y, shown, (nm == playingName) and C_NOW or C_TEXT)
    else
      L(ID_ROW_NAME[i], LIST_X + 8, y, "", C_TEXT)
      L(ID_ROW_DUR[i], LIST_X + 94, y, "", C_TEXT_DIM)
    end
  end

  L(ID_ACT_LBL, centreX(ACTS[5][1], ACTS[5][2], "Infos"), midY(BAR_Y, BAR_H), "Infos", sel > 0 and C_TEXT or C_TEXT_DIM)
  if not prShown then L(ID_MSG, 16, MSG_Y, fit(msgText, 288), msgColor) end
end

-- ---- Infos dialog ---------------------------------------------------------------------------------------------------
local IDLG = {x = 12, y = 4, w = 296, h = 204, ok = {x = 105, y = 168, w = 110, h = 34}}
local function inside(r, x, y) return x >= r.x and x < r.x + r.w and y >= r.y and y < r.y + r.h end

local function drawInfo()
  B(ID_DLG_BOX, IDLG.x, IDLG.y, IDLG.w, IDLG.h, 0x1c1c1e, 8)
  B(ID_DLG_OK, IDLG.ok.x, IDLG.ok.y, IDLG.ok.w, IDLG.ok.h, C_PLAY, 6)
  L(ID_DLG_TITLE, 24, 12, "File info", 0xffffff)
  L(ID_DLG_SUB, 24, 38, entry, C_TEXT)
  L(ID_DLG_OK_L, centreX(IDLG.ok.x, IDLG.ok.w, "OK"), midY(IDLG.ok.y, IDLG.ok.h), "OK", 0xffffff)
end

local function closeDialog()
  for _, id in ipairs(DLG_IDS) do screen.hide(id); forget(id) end
  dlg = nil
  draw()
end

local function openInfo()
  if sel == 0 then return end
  local nm = files[sel]
  local d = voc.details(path(nm))
  local lines = {fit(nm, 248)}
  if not d then
    lines[#lines + 1] = "Cannot read this file"
  else
    local f = FMT[d.format]
    if d.ok then
      lines[#lines + 1] = f or string.format("Format 0x%X", d.format)
      local ch = (d.chans == 1) and "mono" or ((d.chans == 2) and "stereo" or (d.chans .. " channels"))
      local rate = string.format("%.1f kHz", d.hz / 1000 + 0.0001)
      if d.format >= 0x1000 then -- music: bits = kbit/s
        lines[#lines + 1] = ch .. ", " .. rate .. ((d.bits > 0) and (", " .. d.bits .. " kbit/s") or "")
      elseif d.format == 0xC2 then
        lines[#lines + 1] = string.format("Codec2 %d bit/s, %s", d.bits, rate)
      else
        lines[#lines + 1] = ch .. ", " .. rate .. ", " .. d.bits .. " bit"
      end
      if d.ms > 0 then lines[#lines + 1] = "Length " .. mmss(d.ms) end
    elseif d.format == 0x1004 and d.chans == 2 then
      lines[#lines + 1] = "Ogg Vorbis: not supported"
    elseif d.format >= 0x1000 and d.chans == 3 then
      lines[#lines + 1] = "M4A / MP4: not supported"
    else
      lines[#lines + 1] = "Cannot read this file (format?)"
    end
    lines[#lines + 1] = string.format("Size %s", (d.size < 1048576) and string.format("%.0f KB", d.size / 1024)
      or string.format("%.1f MB", d.size / 1048576))
    if d.year and d.year > 0 then
      lines[#lines + 1] = string.format("Date %04d-%02d-%02d %02d:%02d", d.year, d.month, d.day, d.hour, d.min)
    end
  end
  entry = table.concat(lines, "\n")
  dlg = "info"
  drawInfo()
end

-- ---- lifecycle ------------------------------------------------------------------------------------------------------
function on_open()
  if not voc or not voc.list then
    screen.label(1, 16, 8, "T-Music", C_TEXT)
    screen.label(2, 16, 60, "This firmware has no voc.list API.", C_WARN)
    screen.label(3, 16, 90, "Flash the T-Music firmware first.", C_TEXT_DIM)
    return
  end
  math.randomseed(device.time())
  loadPrefs()
  scan()
  if not folderOk then say("Create a /Music folder on the SD card", C_WARN) end
  draw()
  ready = true
end

local lookupAt = 0
function on_tick(dt)
  if not ready then return end
  local s, a, b, lvl, err = voc.poll()
  st, pa, pb = s, a, b
  if s ~= lastSt then
    onState(lastSt, s, err)
    lastSt = s
  end
  if err ~= 0 then onError(err) end
  -- VU meter: a bar jumps up at once and falls back one segment per tick
  if st == ST_PLAY then
    local l = {voc.levels()}
    for i = 1, 8 do
      local n = math.floor((l[i] or 0) * VU_SEGS / 100 + 0.5)
      if n >= vu[i] then vu[i] = n else vu[i] = math.max(n, vu[i] - 1) end
    end
  else
    for i = 1, 8 do vu[i] = math.max(0, vu[i] - 1) end
  end
  if seeking and st ~= ST_PLAY and st ~= ST_LOAD and st ~= ST_PAUSE then seeking = false end
  if pendingPlay and st == ST_IDLE then
    local n = pendingPlay
    pendingPlay = nil
    startPlay(n)
  end
  local now = device.time()
  if msgUntil ~= 0 and now > msgUntil then msgText = ""; msgUntil = 0 end
  -- look up the length of one visible file at a time, only while nothing plays (the SD card shares its bus with the
  -- screen: reading it while music plays makes the app stutter)
  if not dlg and (st == ST_IDLE or st == ST_PAUSE) and now - lookupAt > 150 then
    for i = 1, ROWS do
      local nm = files[top + i]
      if nm and dur[nm] == nil then
        durationOf(nm, true)
        lookupAt = now
        break
      end
    end
  end
  if dlg then
    L(ID_MSG, 16, MSG_Y, fit(msgText, 288), msgColor)
  else
    draw()
  end
end

function on_touch(x, y)
  if not ready then return end
  listTouch = false
  slider = false
  seeking = false

  if dlg == "info" then
    closeDialog()
    return
  end

  -- progress bar (while playing): the knob follows the finger, the jump happens when it lifts
  if (st == ST_PLAY or st == ST_PAUSE) and pb > 0 and y >= PR_ZONE_Y0 and y < PR_ZONE_Y1 then
    seeking = true
    seekMs = progressMs(x)
    draw()
    return
  end

  -- Vol slider: the finger picks the nearest step at once, then on_drag follows it
  if y >= SL_ZONE_Y0 and y < SL_ZONE_Y1 and x >= SLIDER.x - 6 and x < SLIDER.x + SLIDER.w + 6 then
    slider = true
    local sx0, sx1 = SLIDER.x + SL_KNOB // 2, SLIDER.x + SLIDER.w - SL_KNOB // 2
    local v = math.floor((x - sx0) * 4 / (sx1 - sx0) + 0.5) + 1
    if v < 1 then v = 1 elseif v > 5 then v = 5 end
    if v ~= volStep then volStep = voc.volume(v) end
    draw()
    return
  end

  -- chips: Repeat (off -> all -> one), Shuffle
  if x >= CHIPS[1].x and x < CHIPS[2].x + CHIPS[2].w and y >= CHIPS[1].y - 4 and y < CHIPS[1].y + CHIPS[1].h + 4 then
    if x < CHIPS[2].x - 5 then
      repMode = (repMode + 1) % 3
    elseif x >= CHIPS[2].x then
      shuffle = not shuffle
    end
    savePrefs()
    draw()
    return
  end

  -- the list: remember where the finger landed; on_drag scrolls, on_release selects
  if x >= LIST_X and x < SB_X + SB_W + 10 and y >= LIST_Y and y < LIST_Y + LIST_H then
    listTouch, listMoved = true, false
    touchY0, touchTop0 = y, top
    touchRow = (y - LIST_Y) // ROW_STEP + 1
    return
  end

  -- bottom buttons (a tap in a gap counts for the nearest one)
  if y >= BAR_Y and y < BAR_Y + BAR_H then
    local b = 1
    for i = 2, 5 do if x >= ACTS[i][1] - 2 then b = i end end
    if b == 1 then
      playPause()
    elseif b == 2 then
      stopAll()
    elseif b == 3 then -- previous: this file again when it has played for a while
      if playingName and device.time() - startedAt > 3000 and playingIdx > 0 then
        gotoFile(playingIdx)
      else
        gotoFile(neighbour(-1, false))
      end
    elseif b == 4 then
      gotoFile(neighbour(1, false))
    else
      openInfo()
    end
    if not dlg then draw() end
    return
  end
end

function on_drag(x, y)
  if not ready or dlg then return end
  if seeking then
    seekMs = progressMs(x)
    draw()
    return
  end
  if slider then
    local sx0, sx1 = SLIDER.x + SL_KNOB // 2, SLIDER.x + SLIDER.w - SL_KNOB // 2
    local v = math.floor((x - sx0) * 4 / (sx1 - sx0) + 0.5) + 1
    if v < 1 then v = 1 elseif v > 5 then v = 5 end
    if v ~= volStep then volStep = voc.volume(v) end
    draw()
    return
  end
  if not listTouch then return end
  local dy = y - touchY0
  if not listMoved and math.abs(dy) > 8 then listMoved = true end
  if listMoved then
    local t = touchTop0 - math.floor(dy / ROW_STEP + 0.5)
    if t > maxTop() then t = maxTop() end
    if t < 0 then t = 0 end
    if t ~= top then top = t; draw() end
  end
end

function on_release(x, y)
  if not ready then return end
  if seeking then
    seeking = false
    if voc.seek(seekMs) then
      pa = seekMs -- shown at once, voc.poll() confirms on the next tick
    else
      say("Could not jump there", C_WARN)
    end
    draw()
    return
  end
  if slider then
    slider = false
    savePrefs()
    draw()
    return
  end
  if listTouch and not listMoved and not dlg then
    local idx = top + touchRow
    if touchRow >= 1 and touchRow <= ROWS and idx <= #files then
      sel = idx
      -- while a file plays, tapping another one plays that one instead
      if (st == ST_PLAY or st == ST_LOAD) and files[idx] ~= playingName then
        gotoFile(idx)
      end
      draw()
    end
  end
  listTouch = false
end

function on_key(k)
  if not ready then return end
  if dlg == "info" then
    if k == "enter" or k == "esc" then closeDialog() end
  elseif k == "up" and sel > 1 then
    sel = sel - 1; clampScroll(); draw()
  elseif k == "down" and sel < #files then
    sel = sel + 1; clampScroll(); draw()
  elseif k == "enter" or k == " " then
    playPause(); draw()
  elseif k == "n" then
    gotoFile(neighbour(1, false))
  elseif k == "p" then
    gotoFile(neighbour(-1, false))
  elseif k == "s" then
    stopAll()
  end
end

-- Back key: closes the dialog; otherwise the app closes as usual.
function on_back()
  if dlg == "info" then
    closeDialog()
    return true
  end
  return false
end

function on_close()
  if voc then voc.close() end
end
