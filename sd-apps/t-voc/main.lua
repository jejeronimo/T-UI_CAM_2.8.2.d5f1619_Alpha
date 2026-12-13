-- T-Voc -- a voice recorder for the T-Deck Plus: record with the on-board microphone, play it back
-- Copy to the T-Deck's SD card: /apps/t-voc/main.lua   (+ name.txt = "T-Voc" and icon.txt)
--
-- Needs the patched T-UI firmware (voc.* API, src/TDeckVoc.cpp).
--
--   Big red button ..... start / stop recording (no time limit: it stops when you stop it, or when the card is
--                        full - what was recorded is then kept)
--   Recordings list .... tap a row to select it, slide a finger up / down on the list to scroll;
--                        while playing, tapping another recording plays that one instead
--   (>) / (||) ......... plays the selected recording / pause (play on from the same place); while it plays,
--                        a VU meter (8 frequency bands) replaces the record button and the bar along the
--                        bottom shows where you are: slide its knob to jump anywhere in the recording
--   ([]) ............... stop: back to the recorder
--   Infos .............. folder and file, type, creation date and size of the selected recording, and its buttons:
--                        Convert (the list of formats it can become, with their size), Rename, OK
--   Rename (in Infos) .. new name typed on the keyboard (Enter = OK, Back = erase, Esc = cancel)
--   Delete ............. asks "Delete this recording?" Yes / No first
--   Gain / Quality / Vol ... sliders: drag the knob (or tap on the track)
--        Gain 1-5        microphone gain (the T-Deck microphone is very quiet: 3 is a good start)
--        quality         Codec2 1200 / 1600 / 2400 / 3200 (very small files, made for LoRa: 1200 = 150 bytes a
--                        second; recorded at 7.8 kHz, then converted when you stop), then Wav 3.9 / 7.8 / 15.6 / 31.3kHz
--        Vol 1-5         playback volume (works while playing; 5 can distort a loud recording)
--
-- Recordings are mono 16-bit WAV files (rec_0001.wav, rec_0002.wav ... until renamed) in /VocalRecords/ at the
-- root of the SD card (older versions kept them in /apps/t-voc/: they are moved over at the first start),
-- or Codec2 files (rec_0003.c2: the c2enc / c2dec format of the codec2 project, 8 kHz)
-- Other WAV files copied into that folder play too: PCM 8/16/24/32-bit or float, mono or stereo, any rate,
-- IMA ADPCM and GSM 6.10 (old phones and voice recorders). MP3 or AAC hidden in a .wav are not supported.
-- on the SD card: you can copy them to a computer as they are. order.txt keeps the list order.
--
-- Look: Material 3 dark theme, red for recording, blue for playback.

local REC_DIR = "/VocalRecords" -- the recordings, at the root of the SD card (voc.dir() says where)

-- states reported by voc.poll()
local ST_IDLE, ST_REC, ST_SAVE, ST_LOAD, ST_PLAY, ST_PAUSE, ST_CONV = 0, 1, 2, 3, 4, 5, 6 -- CONV: Codec2 at work

local ERR_TXT = {
  "Not enough memory", "SD card error", "Microphone not responding", "Unsupported audio format",
  "Speaker busy - try again", "Bad file name", "Busy - try again",
  "Mic: I2S driver error", "Mic: codec silent (I2C)", "Mic: no audio data",
  "SD: no card detected", "SD: /VocalRecords missing", "SD: cannot create file", "SD: write failed (full?)",
  "Mic: not enough memory", "SD card full - recording saved",
}

-- ---- palette (Material 3, dark) ------------------------------------------------------------------
local C_SURFACE    = 0x1c1c1e -- empty list row
local C_SURFACE_HI = 0x2b2930 -- chips, buttons at rest, tracks
local C_OUTLINE    = 0x49454f -- disabled glyphs
local C_TEXT       = 0xe6e0e9
local C_TEXT_DIM   = 0x938f99
local C_REC        = 0xff453a
local C_PLAY       = 0x0a84ff
local C_PLAY_C     = 0x0b3a6b -- selected row
local C_WARN       = 0xffb020
local C_OK         = 0x30d158
local C_WHITE      = 0xffffff
local C_NOW        = 0x64d2ff -- name of the recording being played (readable on a selected row too)

-- ---- layout (320 x 240) ----------------------------------------------------------------------------
-- sliders: value label on top, track below; the touch zone covers both (and a little more)
local SL_LBL_Y, SL_TRACK_Y, SL_KNOB = 26, 54, 14     -- label y, track centre y (knob 47..61, under its label)
local SL_ZONE_Y0, SL_ZONE_Y1 = 24, 64
local SLIDERS = {{x = 16, w = 88}, {x = 116, w = 88}, {x = 216, w = 88}} -- Gain, Quality, Vol
local SL_STEPS = {5, 4, 5} -- (quality: as many steps as the firmware offers, see loadPrefs)
local BTN_X, BTN_Y, BTN = 38, 66, 61                 -- the big round record button (centre 68, 96)
local COL_X, COL_W = 16, 104                         -- left column (caption, timer, meter)
local CAP_Y, TIMER_Y = 133, 150
local LIST_X, LIST_Y, ROW_W, ROW_H, ROW_GAP, ROWS = 136, 84, 162, 28, 4, 3
local ROW_STEP = ROW_H + ROW_GAP
local LIST_H = ROWS * ROW_H + (ROWS - 1) * ROW_GAP   -- 92
local SB_X, SB_W = 302, 4                            -- scroll bar
local BAR_Y, BAR_H = 210, 28                         -- Play / Rename / Delete, along the bottom edge
local ACTS = {{16, 40}, {60, 40}, {104, 98}, {206, 98}} -- {x, width}: (>), ([]), Infos, Delete (Rename is in Infos)
local MSG_Y = 187                                    -- message line (above the buttons, when no bar is shown)
-- playback: vertical VU meter (8 bands, 10 segments, the top 3 red) in place of the record button,
-- and a progress bar along the bottom of the screen, with a knob to drag (seek)
-- VU: segment k (1 = bottom) = rows VU_BOTTOM - k*VU_SEG .. VU_BOTTOM - (k-1)*VU_SEG - 3 (8 px), then a 2 px gap;
-- the time played is written under it (VU_TIME_Y)
local VU_X, VU_BOTTOM, VU_BAR_W, VU_GAP, VU_SEG, VU_SEGS, VU_GREEN = 17, 164, 11, 2, 10, 10, 7
local VU_TIME_Y = 165
-- progress bar (recording, saving, playing) just above the buttons; seekable while playing
local PR_X0, PR_X1, PR_Y, PR_KNOB, PR_ZONE_Y0, PR_ZONE_Y1 = 16, 304, 196, 16, 182, 208

-- element ids (unique across labels, boxes and lines)
local ID_TITLE, ID_STATUS = 1, 2
local ID_SL_TRACK = {10, 11, 12}
local ID_SL_LBL = {13, 14, 15}
local ID_SL_FILL = {16, 17, 18}
local ID_SL_KNOB = {5, 6, 7}
local ID_BTN, ID_GLYPH = 20, 21
local ID_TIMER, ID_CAPTION = 23, 26
local ID_HEADER = 30
local ID_ROW_BG = {31, 32, 33}
local ID_ROW_NAME = {34, 35, 36}
local ID_ROW_DUR = {37, 38, 39}
local ID_SB_THUMB = 41 -- (no track: T-UI has room for 80 elements only)
local ID_ACT_BG = {44, 94, 95, 46}       -- (>), ([]), Infos, Delete
local ID_ACT_LBL = {nil, nil, 47, 49}
-- (45 / 48: the Rename button of the Infos dialog)
local ID_MSG = 50
-- dialogs (Delete / Rename), shown on top of everything else
local ID_DLG_BOX, ID_DLG_TITLE, ID_DLG_SUB = 52, 53, 54
local ID_DLG_FIELD, ID_DLG_TEXT = 55, 56 -- (57: free, it went to the play icon's tip)
local ID_DLG_YES, ID_DLG_NO, ID_DLG_YES_L, ID_DLG_NO_L = 58, 59, 60, 61
local DLG_IDS = {52, 53, 54, 55, 56, 58, 59, 60, 61, 45, 48}
local ID_VU_G = {62, 63, 64, 65, 66, 67, 68, 69}           -- green part of each bar
local ID_VU_R = {70, 71, 72, 73, 74, 75, 76, 77}           -- red part
local ID_VU_GAP = {78, 79, 80, 81, 82, 83, 84, 85, 86}     -- black 2 px boxes between the segments
local ID_PR_TRACK, ID_PR_FILL, ID_PR_KNOB = 87, 88, 89
-- icons: play (triangle in 3 steps) / pause (2 bars) on button 1, a square on button 2
-- (one table: the main chunk is close to Lua's limit of 200 local variables)
local IC = {pp = {90, 91, 92, 96}, stop = 93}
local LEFT_IDS = {ID_BTN, ID_GLYPH, ID_CAPTION} -- (the timer label moves under the VU meter)
local VU_IDS, PR_IDS = {}, {ID_PR_TRACK, ID_PR_FILL, ID_PR_KNOB}
for i = 1, 8 do VU_IDS[#VU_IDS + 1] = ID_VU_G[i]; VU_IDS[#VU_IDS + 1] = ID_VU_R[i] end
for i = 1, 9 do VU_IDS[#VU_IDS + 1] = ID_VU_GAP[i] end

-- ---- state ---------------------------------------------------------------------------------------------
local ready = false
local st, lastSt = ST_IDLE, ST_IDLE
local pa, pb, plevel = 0, 0, 0 -- last voc.poll() values
local dispLvl = 0              -- smoothed microphone level
local recs = {}                -- file names, in list order (newest first)
local sel, top = 0, 0          -- selected index (0 = none), number of rows scrolled past
local durMs = {}               -- name -> duration in ms (cached)
local gainStep, micMode, volStep = 3, 0, 3 -- micMode 0 = MIC1 (the only microphone that gives a clean signal)
local rateStep = 2                         -- quality slider step (index in Q.opts)
local rateHz = 15625                       -- real sample rate of the microphone for that step (from the firmware)
-- Codec2: the quality choices (Codec2 modes first, then the firmware's sample rates), the Codec2 file a
-- recording becomes (rec), the conversion under way (conv) and the Info dialog's action ("c2" / "wav")
local Q = {oldDir = "/apps/t-voc", opts = {}, br = {[0] = 3200, [1] = 2400, [2] = 1600, [5] = 1200, [7] = 700}, rec = nil, recMode = 5, conv = nil, act = nil}
local pendingName = nil        -- file being recorded
local msgText, msgColor, msgUntil = "", C_TEXT_DIM, 0
-- finger on the list: a tap selects a row (on release), a slide scrolls
local listTouch, listMoved, touchY0, touchTop0, touchRow = false, false, 0, 0, 0
local slider = 0               -- slider being dragged (1..3), 0 = none
local vu = {0, 0, 0, 0, 0, 0, 0, 0} -- VU meter bars, in segments (0..10, falls back slowly)
local vuShown, prShown, leftHidden = false, false, false
local seeking, seekMs = false, 0 -- finger on the progress bar knob
local playingName = nil         -- recording being played or paused
local pendingPlay = nil         -- recording to start as soon as the current one has stopped
-- dialog: nil, "delete", "rename", "info" or "pick" (Infos -> Convert)
local dlg = nil
local dlgName = nil            -- the recording the dialog is about
local entry = ""               -- text typed in the Rename dialog
local ENTRY_MAX = 24

-- ---- helpers ----------------------------------------------------------------------------------------------
-- Exact text widths: the advance (px) of each character of the screen font (T-UI's ui_font_montserrat_16,
-- ASCII 32..126, no kerning), so labels can be centred to the pixel. Other characters: ~9 px.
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
local LINE_H = 22 -- line height of that font (a label in a box of height h: top at y + (h - LINE_H) // 2)

local function centreX(x0, boxW, text) -- (a text wider than the box overflows on both sides, still centred)
  return x0 + (boxW - textW(text)) // 2
end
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

-- forget what was sent for an element, so the next B/L call really redraws it (after screen.hide)
local function forget(id) cacheB[id] = nil; cacheL[id] = nil end
local function hideIds(list) for _, id in ipairs(list) do screen.hide(id); forget(id) end end

-- cut a name so it fits in w pixels
local function fit(text, w)
  if textW(text) <= w then return text end
  while #text > 1 and textW(text .. "..") > w do text = text:sub(1, -2) end
  return text .. ".."
end

-- Selected name too long for its row: it scrolls one character at a time, waits at both ends,
-- then starts over. The position follows the clock, so it does not depend on the tick rate.
local MQ_HOLD, MQ_STEP = 1500, 220 -- ms at each end, ms per character
local mqKey, mqT0 = nil, 0
local function nextChar(t, i) -- byte index after the character starting at i (UTF-8 safe)
  i = i + 1
  while i <= #t and t:byte(i) >= 0x80 and t:byte(i) < 0xC0 do i = i + 1 end
  return i
end
local function clip(t, w) -- longest beginning of t that fits in w, whole characters only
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
  local starts = {1} -- every character start until the end of the name fits
  while textW(text:sub(starts[#starts])) > w do starts[#starts + 1] = nextChar(text, starts[#starts]) end
  local steps = #starts - 1
  local cycle = MQ_HOLD + steps * MQ_STEP + MQ_HOLD
  local t = (now - mqT0) % cycle
  local k = (t < MQ_HOLD) and 0 or math.min(steps, math.floor((t - MQ_HOLD) / MQ_STEP) + 1)
  if k == 0 then return fit(text, w) end -- at rest: ".." shows there is more
  return clip(text:sub(starts[k + 1]), w)
end

-- ---- settings ----------------------------------------------------------------------------------------------
local function savePrefs()
  local o = Q.opts[rateStep]
  store.write("prefs.txt", string.format("gain=%d\nhz=%d\ncodec=%d\nvol=%d\n", gainStep, rateHz, o and o.c2 or -1, volStep))
end

-- Quality step i: a Codec2 mode records at the rate closest to 8 kHz (7.8 kHz), then converts.
-- Returns the microphone rate and the longest recording (s).
local function setQuality(i)
  local o = Q.opts[i]
  if not o or not voc.rate then return rateHz, 0 end
  local fw = o.fw
  if o.c2 then
    local bestHz
    for _, p in ipairs(Q.opts) do
      if p.hz and (not bestHz or math.abs(p.hz - 8000) < math.abs(bestHz - 8000)) then fw, bestHz = p.fw, p.hz end
    end
  end
  local _, hz, maxSec = voc.rate(fw or 1)
  rateStep, rateHz = i, hz
  return hz, maxSec
end

local function loadPrefs()
  local data = store.read("prefs.txt")
  local wantHz, wantC2 = 15625, nil
  if data then
    local v = {}
    for k, val in data:gmatch("(%a+)=(%-?%d+)") do v[k] = tonumber(val) end
    if v.gain and v.gain >= 1 and v.gain <= 5 then gainStep = math.floor(v.gain) end
    if v.vol and v.vol >= 1 and v.vol <= 5 then volStep = math.floor(v.vol) end
    if v.codec and v.codec >= 0 then wantC2 = v.codec end
    if v.hz and v.hz > 0 then wantHz = v.hz
    elseif v.rate == 2 then wantHz = 31250 end -- (older prefs: rate 1..2 = 15.6 / 31.3 kHz)
  end
  if voc.clock then voc.clock(0) end
  if voc.analog then voc.analog(0) end
  if voc.bias then voc.bias(7) end -- 2.87 V
  if voc.rate then
    -- ask the firmware which qualities it has (older firmware: 2), then pick the one closest to the saved one
    local hzs = {}
    for s = 1, 8 do
      local got, hz = voc.rate(s)
      if got ~= s then break end
      hzs[s] = hz
    end
    if #hzs < 2 then hzs = {select(2, voc.rate(1)), select(2, voc.rate(2))} end
    Q.opts = {}
    if voc.convert then -- (older firmware: no Codec2)
      for _, m in ipairs({5, 2, 1, 0}) do Q.opts[#Q.opts + 1] = {c2 = m} end -- 1200, 1600, 2400, 3200
    end
    local n0 = #Q.opts
    for s, hz in ipairs(hzs) do Q.opts[#Q.opts + 1] = {fw = s, hz = hz} end
    SL_STEPS[2] = #Q.opts
    local best
    -- saved Codec2 mode, or the offered one with the closest bit rate (older prefs: 700 -> 1200, 3200 -> 2400)
    local wantBr = wantC2 and Q.br[wantC2]
    for i, o in ipairs(Q.opts) do
      if wantBr and o.c2 and (not best or math.abs(Q.br[o.c2] - wantBr) < math.abs(Q.br[Q.opts[best].c2] - wantBr)) then best = i end
    end
    if not best then
      best = n0 + 1
      for i = n0 + 1, #Q.opts do
        if math.abs(Q.opts[i].hz - wantHz) < math.abs(Q.opts[best].hz - wantHz) then best = i end
      end
    end
    setQuality(best)
  else
    Q.opts = {{fw = 1, hz = 16000}}
    rateStep, rateHz = 1, 16000
  end
  voc.gain(gainStep)
  voc.mic(micMode)
  voc.volume(volStep)
end

-- ---- recordings list ---------------------------------------------------------------------------------------
-- order.txt keeps the list order (newest first), so a renamed recording stays where it was.
local order = {}

local function saveOrder()
  local out, size = {}, 0
  for i = 1, #order do
    size = size + #order[i] + 1
    if size > 3500 then break end -- keep the file small (store limit)
    out[#out + 1] = order[i]
  end
  store.write("order.txt", table.concat(out, "\n") .. "\n")
end

local function maxTop()
  local m = #recs - ROWS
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

local function scan(keep)
  local onCard, present = {}, {}
  local list = sdcard.list(REC_DIR)
  if list then
    for i = 1, #list do
      local nm = list[i]
      local lo = nm:lower()
      if nm:sub(1, 1) ~= "/" and (lo:match("%.wav$") or lo:match("%.c2$")) then onCard[#onCard + 1] = nm; present[nm] = true end
    end
  end
  if #order == 0 then
    local data = store.read("order.txt")
    if data then for nm in data:gmatch("[^\n]+") do order[#order + 1] = nm end end
  end
  recs = {}
  local listed = {}
  for i = 1, #order do
    local nm = order[i]
    if present[nm] and not listed[nm] then recs[#recs + 1] = nm; listed[nm] = true end
  end
  -- files the list does not know yet (older recordings, files copied onto the card): after, newest name first
  local extra = {}
  for i = 1, #onCard do if not listed[onCard[i]] then extra[#extra + 1] = onCard[i] end end
  table.sort(extra, function(a, b) return a:lower() > b:lower() end)
  for i = 1, #extra do recs[#recs + 1] = extra[i] end
  local changed = (#recs ~= #order)
  if not changed then for i = 1, #recs do if recs[i] ~= order[i] then changed = true; break end end end
  order = {}
  for i = 1, #recs do order[i] = recs[i] end
  if changed then saveOrder() end
  sel = 0
  if #recs > 0 then
    sel = 1
    if keep then
      for i = 1, #recs do
        if recs[i] == keep then sel = i; break end
      end
    end
  end
  clampScroll()
end

local function nextName(ext)
  local n = 0
  local list = sdcard.list(REC_DIR)
  if list then
    for i = 1, #list do
      local k = tonumber(list[i]:lower():match("^rec_(%d+)%.wav$") or list[i]:lower():match("^rec_(%d+)%.c2$"))
      if k and k > n then n = k end
    end
  end
  return string.format("rec_%04d", n + 1) .. (ext or ".wav")
end

-- shown name: without ".wav" (a Codec2 file keeps its ".c2") ; base: without any extension
local function disp(nm) return (nm:gsub("%.[wW][aA][vV]$", "")) end
Q.base = function(nm) return (nm:gsub("%.[wW][aA][vV]$", ""):gsub("%.[cC]2$", "")) end

-- a free file name: base .. ext, else base_2 .. ext ... (T-UI names: 32 characters at most)
Q.unique = function(base, ext)
  local have = {}
  for _, nm in ipairs(sdcard.list(REC_DIR) or {}) do have[nm:lower()] = true end
  base = base:sub(1, 32 - #ext - 3)
  local nm, k = base .. ext, 2
  while have[nm:lower()] do nm = base .. "_" .. k .. ext; k = k + 1 end
  return nm
end

local function durationOf(name)
  local d = durMs[name]
  if d == nil then
    local hz, ms
    if voc.info then hz, ms = voc.info(name) end
    if ms then
      d = ms                       -- read from the WAV header: right whatever the quality
    else
      local sz = sdcard.size(REC_DIR .. "/" .. name) or 0
      d = (sz > 44) and ((sz - 44) * 1000 // 32000) or 0 -- old firmware: assume 16 kHz
    end
    durMs[name] = d
  end
  return d
end

-- ---- drawing -------------------------------------------------------------------------------------------------
-- Hourglass (loading a Codec2 file, converting), drawn with the VU meter's boxes (hidden then): two caps,
-- the glass (two stepped bulbs and a neck) and the sand, which runs from the top bulb to the bottom one as
-- the work goes (p = 0..1).
Q.hourglass = function(p)
  if p < 0 then p = 0 elseif p > 1 then p = 1 end
  local n = 0
  local function box(x, y, w, h, c, r) n = n + 1; B(VU_IDS[n], x, y, w, h, c, r or 0) end
  local cx, y0, GL, SAND = BTN_X + BTN // 2, BTN_Y + 4, 0x5a5a5e, C_WARN
  local W = {28, 24, 18, 12, 6} -- top bulb, top to neck (the bottom bulb is the same, upside down)
  local yT, yN, yB = y0 + 5, y0 + 25, y0 + 28 -- top bulb, neck, bottom bulb
  box(cx - 17, y0, 34, 5, C_TEXT, 2)                 -- caps
  box(cx - 17, yB + 20, 34, 5, C_TEXT, 2)
  for i = 1, 5 do box(cx - W[i] // 2, yT + (i - 1) * 4, W[i], 4, GL) end
  box(cx - 2, yN, 4, 3, GL)
  for i = 1, 5 do box(cx - W[6 - i] // 2, yB + (i - 1) * 4, W[6 - i], 4, GL) end
  -- sand: what is left at the bottom of the top bulb, what has fallen at the bottom of the other one
  local top, bot = math.ceil(5 * (1 - p) - 0.001), math.ceil(5 * p - 0.001)
  for i = 1, 5 do
    local w = math.max(2, W[i] - 6)
    box(cx - w // 2, yT + (i - 1) * 4, w, 4, (i > 5 - top) and SAND or GL)
  end
  for i = 1, 5 do
    local w = math.max(2, W[6 - i] - 6)
    box(cx - w // 2, yB + (i - 1) * 4, w, 4, (i > 5 - bot) and SAND or GL)
  end
  local sy = yB + (5 - bot) * 4 -- top of the fallen sand
  box(cx - 1, yN - 2, 2, math.max(1, sy - yN + 3), (p > 0 and p < 1) and SAND or GL) -- the falling thread
end

local function draw()
  local canAct = (st == ST_IDLE and sel > 0)
  local playing = (st == ST_PLAY or st == ST_LOAD)
  local paused = (st == ST_PAUSE)
  local active = playing or paused -- VU meter + progress bar on screen

  -- 1) boxes ---------------------------------------------------------------------------------------
  -- sliders: grey track, blue part up to the knob, white knob (dimmed when the setting can't change now)
  local vals = {gainStep, rateStep, volStep}
  for i = 1, 3 do
    local sl, n = SLIDERS[i], SL_STEPS[i]
    local x0, x1 = sl.x + SL_KNOB // 2, sl.x + sl.w - SL_KNOB // 2
    local kx = x0 + (x1 - x0) * (vals[i] - 1) // (n - 1)
    local locked = (i == 2 and st == ST_REC)
    B(ID_SL_TRACK[i], x0, SL_TRACK_Y - 2, x1 - x0, 4, C_SURFACE_HI, 2)
    B(ID_SL_FILL[i], x0, SL_TRACK_Y - 2, math.max(2, kx - x0), 4, locked and C_OUTLINE or C_PLAY, 2)
    B(ID_SL_KNOB[i], kx - SL_KNOB // 2, SL_TRACK_Y - SL_KNOB // 2, SL_KNOB, SL_KNOB, locked and C_OUTLINE or C_WHITE, SL_KNOB)
  end

  if active then
    -- VU meter: bars first, then the black gap boxes on top of them, so every bar is cut at the same rows
    if Q.hg then hideIds(VU_IDS); Q.hg = false end -- (the hourglass used the same boxes)
    if not leftHidden then hideIds(LEFT_IDS); leftHidden = true end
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
    vuShown = true
    local t = mmss(seeking and seekMs or pa) .. " / " .. mmss(pb)
    L(ID_TIMER, centreX(VU_X, 8 * (VU_BAR_W + VU_GAP), t), VU_TIME_Y, t, (seeking or paused) and C_TEXT or C_PLAY)
  else
    if vuShown then hideIds(VU_IDS); vuShown = false end
    leftHidden = false
    if st == ST_CONV then -- loading / converting: an hourglass in place of the record button
      if not Q.hg then hideIds({ID_BTN, ID_GLYPH}); Q.hg = true end
      Q.hourglass(pb > 0 and pa / pb or 0)
    else
    if Q.hg then hideIds(VU_IDS); Q.hg = false end
    local btnColor = C_REC
    if st == ST_SAVE or st == ST_CONV then btnColor = C_SURFACE_HI end
    B(ID_BTN, BTN_X, BTN_Y, BTN, BTN, btnColor, BTN)
    if st == ST_REC then
      B(ID_GLYPH, BTN_X + 21, BTN_Y + 21, 20, 20, C_WHITE, 4)    -- stop square
    elseif st == ST_IDLE then
      B(ID_GLYPH, BTN_X + 20, BTN_Y + 20, 22, 22, C_WHITE, 22)   -- record dot
    else
      B(ID_GLYPH, BTN_X + 20, BTN_Y + 20, 22, 22, btnColor, 22)  -- hidden while busy
    end
    end
  end

  -- progress bar, full width just above the buttons: recording (red, time used / max), saving (amber),
  -- playing (blue, with a knob to drag). The message line makes room for it.
  if active or (st == ST_REC and pb > 0) or st == ST_SAVE or st == ST_CONV then -- (recording: no limit, no bar)
    local pos = (active and seeking) and seekMs or pa
    local frac = (pb > 0) and (pos / pb) or 0
    if frac < 0 then frac = 0 elseif frac > 1 then frac = 1 end
    local x0, x1 = PR_X0 + PR_KNOB // 2, PR_X1 - PR_KNOB // 2
    local kx = x0 + math.floor((x1 - x0) * frac)
    local col = active and C_PLAY or (st == ST_REC and C_REC or C_WARN)
    if not prShown then screen.hide(ID_MSG); forget(ID_MSG) end
    B(ID_PR_TRACK, x0, PR_Y - 2, x1 - x0, 4, C_SURFACE_HI, 2)
    B(ID_PR_FILL, x0, PR_Y - 2, math.max(2, kx - x0), 4, col, 2)
    if active then -- a big knob: it can be dragged
      B(ID_PR_KNOB, kx - PR_KNOB // 2, PR_Y - PR_KNOB // 2, PR_KNOB, PR_KNOB, seeking and C_PLAY or C_WHITE, PR_KNOB)
    else
      B(ID_PR_KNOB, kx - 5, PR_Y - 5, 10, 10, col, 10)
    end
    prShown = true
  elseif prShown then
    hideIds(PR_IDS)
    prShown = false
  end

  for i = 1, ROWS do
    local idx = top + i
    local color = C_SURFACE
    if idx <= #recs then color = (idx == sel) and C_PLAY_C or C_SURFACE_HI end
    B(ID_ROW_BG[i], LIST_X, LIST_Y + (i - 1) * ROW_STEP, ROW_W, ROW_H, color, 8)
  end

  -- scroll bar: the thumb shows which part of the list is visible (a dim full-height bar when it all fits)
  local mt = maxTop()
  if mt > 0 then
    local th = math.max(14, LIST_H * ROWS // #recs)
    local ty = LIST_Y + (LIST_H - th) * top // mt
    B(ID_SB_THUMB, SB_X, ty, SB_W, th, C_TEXT_DIM, 2)
  else
    B(ID_SB_THUMB, SB_X, LIST_Y, SB_W, LIST_H, C_SURFACE, 2)
  end

  -- bottom buttons: (>)/(||) blue when usable, ([]) red while playing, then Info, Rename, Delete
  local ppOn = active or canAct
  local ppC = ppOn and C_PLAY or C_SURFACE_HI
  B(ID_ACT_BG[1], ACTS[1][1], BAR_Y, ACTS[1][2], BAR_H, ppC, 14)
  local stopOn = active or st == ST_CONV
  B(ID_ACT_BG[2], ACTS[2][1], BAR_Y, ACTS[2][2], BAR_H, stopOn and C_REC or C_SURFACE_HI, 14)
  for i = 3, 4 do B(ID_ACT_BG[i], ACTS[i][1], BAR_Y, ACTS[i][2], BAR_H, C_SURFACE_HI, 14) end
  -- their icons (created after the boxes -> drawn on top)
  local cy, cx = BAR_Y + BAR_H // 2, ACTS[1][1] + ACTS[1][2] // 2
  local gc = ppOn and C_WHITE or C_TEXT_DIM
  if playing then -- pause: 2 bars (the 3rd piece vanishes into the button)
    B(IC.pp[1], cx - 6, cy - 6, 4, 12, gc, 1)
    B(IC.pp[2], cx + 2, cy - 6, 4, 12, gc, 1)
    B(IC.pp[3], cx, cy, 1, 1, ppC, 0)
    B(IC.pp[4], cx, cy, 1, 1, ppC, 0)
  else            -- play: a triangle in 4 steps, 3 px wide, 14 / 10 / 6 / 2 px high (the last one is the tip)
    B(IC.pp[1], cx - 5, cy - 7, 3, 14, gc, 0)
    B(IC.pp[2], cx - 2, cy - 5, 3, 10, gc, 0)
    B(IC.pp[3], cx + 1, cy - 3, 3, 6, gc, 0)
    B(IC.pp[4], cx + 4, cy - 1, 3, 2, gc, 0)
  end
  B(IC.stop, ACTS[2][1] + ACTS[2][2] // 2 - 6, cy - 6, 12, 12, stopOn and C_WHITE or C_TEXT_DIM, 2)

  -- 2) labels ---------------------------------------------------------------------------------------------
  L(ID_TITLE, 16, 8, "T-Voc", C_TEXT)
  local stText, stColor = "Ready", C_OK
  if st == ST_REC then stText, stColor = "Recording", C_REC
  elseif st == ST_SAVE then stText, stColor = "Saving...", C_WARN
  elseif st == ST_CONV then stText, stColor = playingName and "Loading..." or "Codec2...", C_WARN
  elseif playing then stText, stColor = "Playing", C_PLAY
  elseif paused then stText, stColor = "Paused", C_WARN end
  L(ID_STATUS, 304 - math.floor(textW(stText)), 8, stText, stColor)

  local qo = Q.opts[rateStep]
  local slTxt = {"Gain " .. gainStep, (qo and qo.c2) and ("Codec2 " .. Q.br[qo.c2]) or string.format("Wav %.1fkHz", rateHz / 1000 + 0.001),
    "Vol " .. volStep}
  for i = 1, 3 do
    L(ID_SL_LBL[i], centreX(SLIDERS[i].x, SLIDERS[i].w, slTxt[i]), SL_LBL_Y, slTxt[i], (slider == i) and C_WHITE or C_TEXT_DIM)
  end

  if not active then
  local cap, capColor = "Tap to record", C_TEXT_DIM
  if st == ST_REC then cap, capColor = "Tap to stop", C_REC
  elseif st == ST_SAVE then cap = string.format("Saving %d%%", pb > 0 and (pa * 100 // pb) or 0)
  elseif st == ST_CONV then cap = string.format(playingName and "Loading %d%%" or "Codec2 %d%%", pb > 0 and (pa * 100 // pb) or 0)
  elseif st == ST_LOAD then cap = "Loading..."
  elseif st == ST_PLAY then cap, capColor = "Playing", C_PLAY end
  L(ID_CAPTION, centreX(COL_X, COL_W, cap), CAP_Y, cap, capColor)

  local timer = "0:00"
  if st == ST_PLAY or (st == ST_REC and pb > 0) then timer = mmss(pa) .. " / " .. mmss(pb) -- (older firmware: a time limit)
  elseif st == ST_REC then timer = mmss(pa)
  elseif st == ST_CONV then timer = "" end
  L(ID_TIMER, centreX(COL_X, COL_W, timer), TIMER_Y, timer, (st == ST_IDLE) and C_TEXT_DIM or C_TEXT)
  end

  local header = (#recs > 0) and string.format("Recordings (%d)", #recs) or "No recordings yet"
  L(ID_HEADER, LIST_X, 64, header, C_TEXT_DIM)
  for i = 1, ROWS do
    local idx = top + i
    local y = LIST_Y + (i - 1) * ROW_STEP + 5
    if idx <= #recs then
      local nm = recs[idx]
      local dur = mmss(durationOf(nm))
      local dw = textW(dur)
      L(ID_ROW_DUR[i], LIST_X + ROW_W - 8 - math.floor(dw), y, dur, C_TEXT_DIM)
      local nw = ROW_W - 24 - dw
      local shown = (idx == sel) and marquee(nm, disp(nm), nw) or fit(disp(nm), nw)
      L(ID_ROW_NAME[i], LIST_X + 8, y, shown, (active and nm == playingName) and C_NOW or C_TEXT)
    else
      L(ID_ROW_NAME[i], LIST_X + 8, y, "", C_TEXT)
      L(ID_ROW_DUR[i], LIST_X + 94, y, "", C_TEXT_DIM)
    end
  end

  local acts = {nil, nil, "Infos", "Delete"}
  local infoOn = sel > 0 and st ~= ST_REC and st ~= ST_SAVE and st ~= ST_CONV
  local actC = {nil, nil, infoOn and C_TEXT or C_TEXT_DIM, canAct and C_REC or C_TEXT_DIM}
  for i = 3, 4 do
    L(ID_ACT_LBL[i], centreX(ACTS[i][1], ACTS[i][2], acts[i]), midY(BAR_Y, BAR_H), acts[i], actC[i])
  end

  if not prShown then L(ID_MSG, 16, MSG_Y, fit(msgText, 288), msgColor) end
end

-- ---- dialogs (same look as the Gallery app: dark box, red "Yes", grey "No") -------------------------------------
local DLG = {x = 50, y = 64, w = 220, h = 108}
local YES = {x = 66, y = 126, w = 88, h = 34}
local NO = {x = 166, y = 126, w = 88, h = 34}
local RDLG = {x = 12, y = 28, w = 296, h = 182}
local OK = {x = 40, y = 162, w = 110, h = 34}
local CANCEL = {x = 170, y = 162, w = 110, h = 34}

local function inside(r, x, y) return x >= r.x and x < r.x + r.w and y >= r.y and y < r.y + r.h end

local function hideDialog()
  for _, id in ipairs(DLG_IDS) do screen.hide(id); forget(id) end
  dlg = nil
  dlgName = nil
end

local function closeDialog()
  hideDialog()
  draw()
end

local function drawDelete()
  -- boxes first (created before the texts -> drawn under them)
  B(ID_DLG_BOX, DLG.x, DLG.y, DLG.w, DLG.h, 0x1c1c1e, 8)
  B(ID_DLG_YES, YES.x, YES.y, YES.w, YES.h, 0x8b1a1a, 6)
  B(ID_DLG_NO, NO.x, NO.y, NO.w, NO.h, 0x3a3a3c, 6)
  local t = "Delete this recording?"
  L(ID_DLG_TITLE, centreX(DLG.x, DLG.w, t), DLG.y + 10, t, 0xffffff)
  local n = fit(disp(dlgName), DLG.w - 20)
  L(ID_DLG_SUB, centreX(DLG.x, DLG.w, n), DLG.y + 32, n, C_TEXT_DIM)
  L(ID_DLG_YES_L, centreX(YES.x, YES.w, "Yes"), midY(YES.y, YES.h), "Yes", 0xffffff)
  L(ID_DLG_NO_L, centreX(NO.x, NO.w, "No"), midY(NO.y, NO.h), "No", 0xffffff)
end

local function drawRename()
  B(ID_DLG_BOX, RDLG.x, RDLG.y, RDLG.w, RDLG.h, 0x1c1c1e, 8)
  B(ID_DLG_FIELD, 24, 96, 272, 32, C_SURFACE_HI, 6)
  B(ID_DLG_YES, OK.x, OK.y, OK.w, OK.h, C_PLAY, 6)
  B(ID_DLG_NO, CANCEL.x, CANCEL.y, CANCEL.w, CANCEL.h, 0x3a3a3c, 6)
  L(ID_DLG_TITLE, 24, 48, fit("Rename " .. disp(dlgName), 272), 0xffffff)
  L(ID_DLG_SUB, 24, 70, "Enter = OK, Back = erase", C_TEXT_DIM)
  L(ID_DLG_TEXT, 32, midY(96, 32), entry .. "_", 0xffd60a)
  L(ID_DLG_YES_L, centreX(OK.x, OK.w, "OK"), midY(OK.y, OK.h), "OK", 0xffffff)
  L(ID_DLG_NO_L, centreX(CANCEL.x, CANCEL.w, "Cancel"), midY(CANCEL.y, CANCEL.h), "Cancel", 0xffffff)
end

-- Infos: one multi-line label for the details (T-UI labels take "\n"), then Convert / Rename / OK.
-- Convert opens the list of the formats this file can become (same dialog, another text).
local IDLG = {x = 12, y = 4, w = 296, h = 204, -- (above the bottom buttons)
  btn = {{x = 24, y = 172, w = 84, h = 32}, {x = 118, y = 172, w = 84, h = 32}, {x = 212, y = 172, w = 84, h = 32}},
  cancel = {x = 105, y = 172, w = 110, h = 32}, listY = 40}
local function drawInfo()
  B(ID_DLG_BOX, IDLG.x, IDLG.y, IDLG.w, IDLG.h, 0x1c1c1e, 8)
  if dlg == "pick" then -- the formats, one per line: a tap on a line converts
    local o = IDLG.cancel
    B(ID_DLG_NO, o.x, o.y, o.w, o.h, 0x3a3a3c, 6)
    L(ID_DLG_TITLE, 24, 12, "Convert to (tap one):", 0xffffff)
    L(ID_DLG_SUB, 24, IDLG.listY, entry, C_NOW)
    L(ID_DLG_NO_L, centreX(o.x, o.w, "Cancel"), midY(o.y, o.h), "Cancel", 0xffffff)
    return
  end
  local idle = (st == ST_IDLE)
  local on = {Q.act ~= nil and idle, idle, true}
  local ids = {{ID_DLG_YES, ID_DLG_YES_L}, {45, 48}, {ID_DLG_NO, ID_DLG_NO_L}}
  local txt = {"Convert", "Rename", "OK"}
  for k = 1, 3 do
    local b = IDLG.btn[k]
    B(ids[k][1], b.x, b.y, b.w, b.h, (k == 1 and on[k]) and C_PLAY or (on[k] and 0x3a3a3c or C_SURFACE_HI), 6)
  end
  L(ID_DLG_TITLE, 24, 12, "Recording info", 0xffffff)
  L(ID_DLG_SUB, 24, 38, entry, C_TEXT)
  for k = 1, 3 do
    local b = IDLG.btn[k]
    L(ids[k][2], centreX(b.x, b.w, txt[k]), midY(b.y, b.h), txt[k], on[k] and 0xffffff or C_TEXT_DIM)
  end
end

-- Infos -> Convert: every format this file can become (WAV -> the Codec2 modes ; Codec2 -> WAV 8 kHz),
-- with the size it would have
Q.sizeText = function(sz)
  return (sz < 1024) and (sz .. " bytes") or ((sz < 1048576) and string.format("%.0f KB", sz / 1024)
    or string.format("%.1f MB", sz / 1048576))
end
Q.openPick = function()
  local ms = Q.ms or 0
  Q.pick = {}
  if Q.act == "wav" then
    Q.pick[1] = {ext = ".wav", mode = 5, label = "WAV 16-bit, 8 kHz - " .. Q.sizeText(44 + ms * 16)}
  else -- Codec2 1200 / 1600 / 2400 / 3200
    for _, m in ipairs({{5, 1200, 320, 6}, {2, 1600, 320, 8}, {1, 2400, 160, 6}, {0, 3200, 160, 8}}) do
      local frames = (ms * 8 + m[3] - 1) // m[3] -- (8 samples a ms)
      Q.pick[#Q.pick + 1] = {ext = ".c2", mode = m[1], label = string.format("Codec2 %d - %s", m[2], Q.sizeText(7 + frames * m[4]))}
    end
  end
  local t = {}
  for i, p in ipairs(Q.pick) do t[i] = fit(p.label, 272) end
  entry = table.concat(t, "\n")
  hideDialog()
  dlg, dlgName = "pick", Q.picking
  drawInfo()
end

-- a format chosen in the list: a new file next to the old one (which stays)
Q.convertSel = function(p)
  local name = dlgName
  hideDialog()
  local dst = Q.unique(Q.base(name), p.ext)
  if voc.convert(name, dst, p.mode, false) then
    Q.conv = {name = dst}
    say("", C_TEXT_DIM)
  end -- on failure the reason arrives with voc.poll()
  draw()
end

local function openInfo()
  if sel == 0 or st == ST_REC or st == ST_SAVE or st == ST_CONV then return end
  local name = recs[sel]
  local d = voc.details and voc.details(name)
  if not d then -- older firmware (or no header): what voc.info and the card tell
    local hz, ms = voc.info(name)
    d = {ok = hz ~= nil, format = hz and 1 or 0, chans = 1, hz = hz or 0, bits = 16, ms = ms or 0,
         size = sdcard.size(REC_DIR .. "/" .. name) or 0, year = 0}
  end
  local W = 272
  local lines = {}
  -- where it is on the card: the folder, then the file name
  lines[1] = "Folder: " .. REC_DIR
  lines[2] = "File: " .. fit(name, W - textW("File: "))
  local fmts = {[1] = "PCM", [3] = "PCM float", [0x11] = "IMA ADPCM", [0x31] = "GSM 6.10"}
  Q.act = nil
  if d.ok then
    local t = "WAV, " .. (fmts[d.format] or "?")
    if d.format == 1 or d.format == 3 then t = t .. " " .. d.bits .. "-bit" end
    if d.format == 0xC2 then t = "Codec2, " .. d.bits .. " bit/s" end
    if voc.convert then Q.act = (d.format == 0xC2) and "wav" or "c2" end
    lines[#lines + 1] = "Type: " .. t
    local ch = (d.chans == 1) and "mono" or ((d.chans == 2) and "stereo" or (d.chans .. " channels"))
    lines[#lines + 1] = string.format("Sound: %s, %.1f kHz, %s", ch, d.hz / 1000 + 0.001, mmss(d.ms))
  elseif d.format and d.format ~= 0 then
    lines[#lines + 1] = string.format("Type: WAV, format 0x%X (not playable)", d.format)
  else
    lines[#lines + 1] = "Type: not a WAV file it can read"
  end
  if d.year and d.year > 0 then
    lines[#lines + 1] = string.format("Created: %04d-%02d-%02d %02d:%02d", d.year, d.month, d.day, d.hour, d.min)
  else
    lines[#lines + 1] = "Created: unknown"
  end
  local sz = d.size or 0
  lines[#lines + 1] = "Size: " .. Q.sizeText(sz)
  for i = 1, #lines do lines[i] = fit(lines[i], W) end
  Q.ms, Q.picking = d.ms or 0, name
  dlg, dlgName = "info", name
  entry = table.concat(lines, "\n") -- (the dialog text; entry is free outside Rename)
  drawInfo()
end

local function openDelete()
  if st ~= ST_IDLE or sel == 0 then return end
  dlg, dlgName = "delete", recs[sel]
  drawDelete()
end

local function openRename()
  if st ~= ST_IDLE or sel == 0 then return end
  dlg, dlgName = "rename", recs[sel]
  entry = Q.base(dlgName):sub(1, ENTRY_MAX)
  drawRename()
end

local function confirmDelete()
  local name = dlgName
  hideDialog()
  if sdcard.remove(REC_DIR .. "/" .. name) then
    say("Deleted " .. disp(name), C_TEXT_DIM)
  else
    say("Could not delete", C_WARN)
  end
  durMs[name] = nil
  local keep = sel
  scan(nil)
  if #recs == 0 then sel = 0 else sel = math.min(keep, #recs) end
  clampScroll()
  draw()
end

local function confirmRename()
  local base = entry:gsub("^%s+", ""):gsub("%s+$", "")
  if base == "" then
    say("Type a name first", C_WARN)
    L(ID_MSG, 16, MSG_Y, msgText, msgColor)
    return
  end
  local old = dlgName
  local new = base .. (old:match("%.[^.]+$") or ".wav") -- (the type stays)
  if new == old then closeDialog(); return end
  if sdcard.move(REC_DIR .. "/" .. old, REC_DIR .. "/" .. new) then
    for i = 1, #order do if order[i] == old then order[i] = new end end
    saveOrder()
    durMs[new], durMs[old] = durMs[old], nil
    hideDialog()
    scan(new)
    say("Renamed to " .. base, C_OK)
    draw()
  else
    say("This name is already used", C_WARN)
    L(ID_MSG, 16, MSG_Y, fit(msgText, 288), msgColor)
  end
end

-- ---- actions ---------------------------------------------------------------------------------------------------
local function startRec()
  local o = Q.opts[rateStep]
  if o and o.c2 then -- Codec2: a temporary WAV, converted when the recording stops
    Q.rec, Q.recMode = nextName(".c2"), o.c2
    pendingName = "~rec.tmp"
  else
    Q.rec = nil
    pendingName = nextName(".wav")
  end
  if voc.record(pendingName) then
    say("", C_TEXT_DIM)
  else
    pendingName = nil -- the reason arrives with the next voc.poll()
  end
end

local function startPlay(name)
  if voc.play(name) then
    playingName = name
    say("", C_TEXT_DIM)
  end -- on failure the reason arrives with voc.poll()
end

-- the round button left of the progress bar
local function playPause()
  if st == ST_PLAY or st == ST_LOAD then
    if voc.pause then voc.pause() end -- (older firmware: no pause)
  elseif st == ST_PAUSE and sel > 0 then
    if recs[sel] == playingName then
      voc.resume() -- same recording: go on from the pause
    else
      voc.stop()   -- another one selected meanwhile: play it from the start
      startPlay(recs[sel])
    end
  end
end

local function onState(prev, cur, err)
  if cur == ST_IDLE and (prev == ST_PLAY or prev == ST_LOAD or prev == ST_PAUSE or prev == ST_CONV) then
    playingName = nil
  end
  if cur == ST_IDLE and prev == ST_CONV and Q.conv then -- a Codec2 conversion is over
    if err == 0 then
      table.insert(order, 1, Q.conv.name) -- newest first
      saveOrder()
      scan(Q.conv.name)
      say("Saved " .. disp(Q.conv.name), C_OK)
    end
    Q.conv = nil
  end
  if cur == ST_IDLE and (prev == ST_SAVE or prev == ST_REC) and err == 16 and pendingName then
    -- the card got full: the recording stopped and what was written is kept (for Codec2: kept as a WAV,
    -- there is no room left to convert it)
    local nm = pendingName
    if Q.rec then
      nm = Q.unique(Q.base(Q.rec), ".wav")
      if not sdcard.move(REC_DIR .. "/" .. pendingName, REC_DIR .. "/" .. nm) then nm = nil end
      Q.rec = nil
    end
    if nm then
      table.insert(order, 1, nm)
      saveOrder()
      scan(nm)
    end
    pendingName = nil
  end
  if cur == ST_IDLE and (prev == ST_SAVE or prev == ST_REC) then
    if err == 0 and prev == ST_SAVE and pendingName and Q.rec then -- recorded for Codec2: convert now
      if voc.convert(pendingName, Q.rec, Q.recMode, true) then Q.conv = {name = Q.rec} end
      Q.rec = nil
    elseif err == 0 and prev == ST_SAVE and pendingName then
      table.insert(order, 1, pendingName) -- newest first
      saveOrder()
      scan(pendingName)
      local bits = voc.rate and select(4, voc.rate()) or 0
      say("Saved " .. disp(pendingName) .. ((bits == 16) and " (16-bit)" or ""), C_OK)
    elseif err == 0 and prev == ST_REC then
      say("Too short - not saved", C_WARN)
    end
    pendingName = nil
  end
end

-- position (ms) under a finger at x on the progress bar
local function progressMs(x)
  local x0, x1 = PR_X0 + PR_KNOB // 2, PR_X1 - PR_KNOB // 2
  local f = (x - x0) / (x1 - x0)
  if f < 0 then f = 0 elseif f > 1 then f = 1 end
  return math.floor(f * pb)
end

-- ---- sliders ----------------------------------------------------------------------------------------------------
-- Finger at x on slider i -> nearest step; the setting changes as soon as the step changes.
local function slideTo(i, x)
  local sl, n = SLIDERS[i], SL_STEPS[i]
  local x0, x1 = sl.x + SL_KNOB // 2, sl.x + sl.w - SL_KNOB // 2
  local v = math.floor((x - x0) * (n - 1) / (x1 - x0) + 0.5) + 1
  if v < 1 then v = 1 elseif v > n then v = n end
  if i == 1 and v ~= gainStep then
    gainStep = voc.gain(v)
  elseif i == 2 and v ~= rateStep then
    if st == ST_REC or not voc.rate then return end -- the quality can't change while recording
    local hz, maxSec = setQuality(v)
    local o = Q.opts[v]
    if o and o.c2 then
      say(string.format("Codec2 %d: %.1f KB a minute", Q.br[o.c2], Q.br[o.c2] * 60 / 8192), C_TEXT_DIM)
    elseif hz then
      say(string.format("Wav %.1fkHz: %s a minute", hz / 1000 + 0.001, Q.sizeText(hz * 120)), C_TEXT_DIM)
    end
  elseif i == 3 and v ~= volStep then
    volStep = voc.volume(v) -- immediate, even while playing
  end
end

-- ---- lifecycle ------------------------------------------------------------------------------------------------
function on_open()
  if not voc then
    screen.label(1, 16, 8, "T-Voc", C_TEXT)
    screen.label(2, 16, 60, "This firmware has no voc API.", C_WARN)
    screen.label(3, 16, 90, "Flash the T-Voc firmware first.", C_TEXT_DIM)
    return
  end
  loadPrefs()
  -- the recordings live in /VocalRecords (older firmware: still in the app's folder)
  if voc.dir then
    local d = voc.dir()
    if d then
      REC_DIR = d
      -- recordings made by older versions of T-Voc, in /apps/t-voc: moved over once
      local moved = 0
      local have = {}
      for _, nm in ipairs(sdcard.list(REC_DIR) or {}) do have[nm:lower()] = true end
      for _, nm in ipairs(sdcard.list(Q.oldDir) or {}) do
        local lo = nm:lower()
        if (lo:match("%.wav$") or lo:match("%.c2$")) and nm:sub(1, 1) ~= "~" and not have[lo]
          and sdcard.move(Q.oldDir .. "/" .. nm, REC_DIR .. "/" .. nm) then
          moved = moved + 1
        end
      end
      if moved > 0 then say(string.format("%d file%s moved to %s", moved, moved > 1 and "s" or "", REC_DIR), C_TEXT_DIM) end
    else
      say("SD: no card detected", C_WARN)
    end
  else
    REC_DIR = Q.oldDir
  end
  scan(nil)
  draw()
  ready = true
end

function on_tick(dt)
  if not ready then return end
  local s, a, b, lvl, err = voc.poll()
  st, pa, pb, plevel = s, a, b, lvl
  if err ~= 0 then say(ERR_TXT[err] or ("Error " .. err), C_WARN) end
  if s ~= lastSt then
    onState(lastSt, s, err)
    lastSt = s
  end
  if st == ST_REC then
    dispLvl = math.max(plevel, dispLvl * 0.8)
  else
    dispLvl = 0
  end
  -- VU meter: a bar jumps up at once and falls back one segment per tick
  if st == ST_PLAY and voc.levels then
    local l = {voc.levels()}
    for i = 1, 8 do
      local n = math.floor((l[i] or 0) * VU_SEGS / 100 + 0.5)
      if n >= vu[i] then vu[i] = n else vu[i] = math.max(n, vu[i] - 1) end
    end
  else
    for i = 1, 8 do vu[i] = 0 end
  end
  if seeking and st ~= ST_PLAY and st ~= ST_LOAD and st ~= ST_PAUSE then seeking = false end
  if pendingPlay and st == ST_IDLE then
    local n = pendingPlay
    pendingPlay = nil
    startPlay(n)
  end
  local now = device.time()
  if msgUntil ~= 0 and now > msgUntil then msgText = ""; msgUntil = 0 end
  if dlg then
    L(ID_MSG, 16, MSG_Y, fit(msgText, 288), msgColor) -- the message line stays visible under a dialog
  else
    draw()
  end
end

function on_touch(x, y)
  if not ready then return end
  listTouch = false
  slider = 0
  seeking = false

  if dlg == "delete" then
    if inside(YES, x, y) then confirmDelete()
    elseif inside(NO, x, y) or not inside(DLG, x, y) then closeDialog() end
    return
  elseif dlg == "rename" then
    if inside(OK, x, y) then confirmRename()
    elseif inside(CANCEL, x, y) then closeDialog() end
    return
  elseif dlg == "info" then -- Convert, Rename, OK (a tap outside the buttons closes it too)
    if Q.act and st == ST_IDLE and inside(IDLG.btn[1], x, y) then
      Q.openPick()
    elseif st == ST_IDLE and inside(IDLG.btn[2], x, y) then
      hideDialog()
      openRename()
    elseif not (inside(IDLG.btn[1], x, y) or inside(IDLG.btn[2], x, y)) then
      closeDialog()
    end
    return
  elseif dlg == "pick" then -- a line = a format ; Cancel (or outside the list) closes
    local k = (y - IDLG.listY) // LINE_H + 1
    if y >= IDLG.listY and Q.pick[k] and x >= IDLG.x and x < IDLG.x + IDLG.w then
      Q.convertSel(Q.pick[k])
    else
      closeDialog()
    end
    return
  end

  -- progress bar (while playing): the knob follows the finger, the jump happens when it lifts
  if (st == ST_PLAY or st == ST_LOAD or st == ST_PAUSE) and y >= PR_ZONE_Y0 and y < PR_ZONE_Y1 then
    seeking = true
    seekMs = progressMs(x)
    draw()
    return
  end

  -- sliders: the finger picks the nearest step at once, then on_drag follows it
  if y >= SL_ZONE_Y0 and y < SL_ZONE_Y1 then
    for i = 1, 3 do
      local sl = SLIDERS[i]
      if x >= sl.x - 6 and x < sl.x + sl.w + 6 then
        slider = i
        slideTo(i, x)
        draw()
        return
      end
    end
    return
  end

  -- big record button
  if x >= BTN_X and x < BTN_X + BTN and y >= BTN_Y and y < BTN_Y + BTN then
    if st == ST_IDLE then
      startRec()
    elseif st == ST_REC then
      voc.stop()
    end
    return
  end

  -- the list: remember where the finger landed; on_drag scrolls, on_release selects
  if x >= LIST_X and x < SB_X + SB_W + 10 and y >= LIST_Y and y < LIST_Y + LIST_H then
    listTouch, listMoved = true, false
    touchY0, touchTop0 = y, top
    touchRow = (y - LIST_Y) // ROW_STEP + 1
    return
  end

  -- bottom buttons: (>)/(||), ([]), Info, Rename, Delete (a tap in a gap counts for the nearest one)
  if y >= BAR_Y and y < BAR_Y + BAR_H then
    local b = 1
    for i = 2, 4 do if x >= ACTS[i][1] - 2 then b = i end end
    local active = (st == ST_PLAY or st == ST_LOAD or st == ST_PAUSE)
    if b == 1 then
      if active then playPause()
      elseif st == ST_IDLE and sel > 0 then startPlay(recs[sel]) end
    elseif b == 2 then
      if active or st == ST_CONV then
        pendingPlay = nil
        voc.stop() -- back to the recorder (a conversion is cancelled, its output deleted)
      end
    elseif b == 3 then
      openInfo()
    else
      openDelete()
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
  if slider > 0 then
    slideTo(slider, x)
    draw()
    return
  end
  if not listTouch then return end
  local dy = y - touchY0
  if not listMoved and math.abs(dy) > 8 then listMoved = true end
  if listMoved then
    -- finger up = the list moves up (later recordings come into view), one row per row height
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
    if not voc.seek then
      say("Jumping needs the latest firmware", C_WARN)
    elseif voc.seek(seekMs) then
      pa = seekMs -- shown at once, voc.poll() confirms on the next tick
    else
      say("Could not jump there", C_WARN)
    end
    draw()
    return
  end
  if slider > 0 then -- settings are written once, when the finger lifts
    slider = 0
    savePrefs()
    draw()
    return
  end
  if listTouch and not listMoved and not dlg and st ~= ST_REC and st ~= ST_SAVE then
    local idx = top + touchRow
    if touchRow >= 1 and touchRow <= ROWS and idx <= #recs then
      sel = idx
      -- while a recording plays, tapping another one plays that one instead (it starts once this one stops)
      if (st == ST_PLAY or st == ST_LOAD) and recs[idx] ~= playingName then
        pendingPlay = recs[idx]
        voc.stop()
      end
      draw()
    end
  end
  listTouch = false
end

function on_key(k)
  if not ready then return end
  if dlg == "rename" then
    if k == "enter" then
      confirmRename()
    elseif k == "esc" then
      closeDialog()
    elseif #k == 1 and k:match("[%w _%-]") and #entry < ENTRY_MAX then
      entry = entry .. k
      L(ID_DLG_TEXT, 32, midY(96, 32), entry .. "_", 0xffd60a)
    end
  elseif dlg == "delete" then
    if k == "enter" or k == "y" then confirmDelete()
    elseif k == "esc" or k == "n" then closeDialog() end
  elseif dlg == "info" or dlg == "pick" then
    if k == "enter" or k == "esc" then closeDialog() end
  elseif k == "up" and sel > 1 and (st == ST_IDLE or st == ST_PAUSE) then
    sel = sel - 1; clampScroll(); draw()
  elseif k == "down" and sel < #recs and (st == ST_IDLE or st == ST_PAUSE) then
    sel = sel + 1; clampScroll(); draw()
  end
end

-- Back key: erases a character while renaming, closes a dialog; otherwise the app closes as usual.
function on_back()
  if dlg == "rename" then
    if #entry > 0 then
      entry = entry:sub(1, -2)
      L(ID_DLG_TEXT, 32, midY(96, 32), entry .. "_", 0xffd60a)
    else
      closeDialog()
    end
    return true
  elseif dlg == "delete" or dlg == "info" or dlg == "pick" then
    closeDialog()
    return true
  end
  return false
end

function on_close()
  if voc then voc.close() end
end
