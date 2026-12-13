-- T-Torch -- a torch for the T-Deck Plus, driving the white LED of the ESP32-S3 camera board
-- Copy to the T-Deck's SD card: /apps/t-torch/main.lua   (and /apps/t-toch/name.txt = "T-Torch")
--
-- Needs the patched T-UI firmware (torch.* API) and the patched camera board sketch (command 0x14).
--
-- How it works: the torch lives ON THE CAMERA BOARD (PWM brightness, SOS and strobe patterns are
-- generated there). This app only sends the wanted state, so the LED keeps shining -- SOS and strobe
-- included -- when you leave the app. To switch it off, open T-Torch again and tap the Torch tile.
--
--   Torch tile ........ on / off
--   Steady/SOS/Strobe . mode (tapping a mode switches the torch on)
--   Vertical bar ...... brightness 0-100 % (dragging it up from 0 switches the torch on,
--                       dragging it down to 0 switches it off)
--   - / + ............. strobe frequency (Strobe mode only)
--
-- Look: Material 3 dark theme (amber accent), rounded tiles, filter chips and a big vertical slider.

-- ---- torch modes: must match the camera board ---------------------------------------------------
local MODE_STEADY, MODE_SOS, MODE_STROBE = 1, 2, 3
local RATES = {1, 2, 3, 4, 5, 6, 8, 10, 12, 15, 20} -- strobe frequencies in Hz (the board accepts 1..20)

-- ---- palette (Material 3, dark) ------------------------------------------------------------------
local C_BG          = 0x000000
local C_SURFACE_HI  = 0x2b2930 -- tile at rest, slider track, round buttons
local C_OUTLINE     = 0x49454f -- unselected chip border, disabled glyphs
local C_ON_SURF     = 0xe6e0e9
local C_ON_SURF_V   = 0xcac4d0
local C_PRIMARY     = 0xffc247 -- amber: tile when on, slider fill
local C_ON_PRIMARY  = 0x3d2e00
local C_ON_PRIMARY2 = 0x5c4600
local C_PRIMARY_C   = 0x4f3d00 -- selected chip container
local C_ON_PRIMARY_C= 0xffe0a0
local C_FILL_OFF    = 0x6d5d2f -- slider fill while the torch is off
local C_WARN        = 0xffb4ab

-- ---- layout (320 x 240, 16 px margins) -----------------------------------------------------------
local COL_X, COL_W = 16, 204
local CHIP_Y, CHIP_H, CHIP_W, CHIP_GAP = 40, 34, 66, 3
local TILE_X, TILE_Y, TILE_W, TILE_H = 16, 86, 204, 72
local ICON_CX, ICON_CY = TILE_X + 38, TILE_Y + 36
local HINT_Y = 166
local STEP_Y, STEP_H = 186, 38
local GX, GY, GW, GH = 232, 16, 72, 208 -- the big vertical gauge

local CHIP_NAMES = {"Steady", "SOS", "Strobe"}
local HINTS = {"Drag the bar to dim", "Repeats ... --- ...", "Flashing - take care"}

-- element ids (unique across labels, boxes and lines: screen.hide() looks them up by id only)
local ID_TITLE = 1
local ID_CHIP_LBL = {2, 3, 4}
local ID_TILE_TITLE, ID_TILE_SUB, ID_HINT, ID_STEP_VAL, ID_PCT = 5, 6, 7, 8, 11
local ID_ERR1, ID_ERR2 = 12, 13
local ID_CHIP_OUT = {20, 22, 24}
local ID_CHIP_IN  = {21, 23, 25}
local ID_TILE, ID_RING_OUT, ID_RING_IN, ID_RING_GAP = 26, 27, 28, 29
local ID_STEP_MINUS_BG, ID_STEP_PLUS_BG = 30, 31
local ID_TRACK, ID_FILL = 32, 33
local ID_MINUS_H, ID_PLUS_H, ID_PLUS_V = 34, 35, 36
local ID_STEM = 40

-- ---- state ----------------------------------------------------------------------------------------
local ready = false
local isOn = false
local mode = MODE_STEADY
local level = 100 -- brightness, integer 0..100
local rateIdx = 5 -- index in RATES (5 Hz)
local dragging = false
local lastBeat = 0
local offResendAt = 0 -- device.time() at which the Off command is repeated once (0 = nothing pending)

local PREFS = "prefs.txt"

-- ---- helpers ----------------------------------------------------------------------------------------
-- The screen font is proportional and its metrics are not exposed: rough per-character widths are
-- good enough to centre short labels.
local FONT_SCALE = 1.2 -- the screen font is bigger than a 14 px Montserrat: measured on the device
local function textW(s)
  local w = 0
  for i = 1, #s do
    local c = s:byte(i)
    if c == 32 or c == 105 or c == 108 or c == 106 or c == 46 or c == 44 or c == 58 or c == 33 or c == 73 or c == 124 then
      w = w + 4
    elseif c == 102 or c == 116 or c == 114 then
      w = w + 5.5
    elseif c == 109 or c == 119 or c == 77 or c == 87 or c == 37 then
      w = w + 12
    elseif c >= 65 and c <= 90 then
      w = w + 9.5
    elseif c >= 48 and c <= 57 then
      w = w + 8.5
    else
      w = w + 8
    end
  end
  return w * FONT_SCALE
end

-- x that centres a text of width w in [x0, x0+boxW], never starting left of x0 + 2
local function centreX(x0, boxW, w)
  local x = x0 + math.floor((boxW - w) / 2)
  if x < x0 + 2 then x = x0 + 2 end
  return x
end

local function clampLevel(v)
  v = math.floor(v + 0.5)
  if v < 0 then v = 0 end
  if v > 100 then v = 100 end
  return v
end

local function nearestRateIdx(hz)
  local best, bestD = 1, 1e9
  for i = 1, #RATES do
    local d = math.abs(RATES[i] - hz)
    if d < bestD then best, bestD = i, d end
  end
  return best
end

local function savePrefs()
  store.write(PREFS, string.format("mode=%d\nlevel=%d\nrate=%d\n", mode, level, RATES[rateIdx]))
end

local function loadPrefs()
  local data = store.read(PREFS)
  if not data then return end
  local v = {}
  for k, val in data:gmatch("(%a+)=(%-?%d+)") do
    v[k] = tonumber(val)
  end
  if v.mode and v.mode >= MODE_STEADY and v.mode <= MODE_STROBE then mode = math.floor(v.mode) end
  if v.level then level = clampLevel(v.level) end
  if v.rate then rateIdx = nearestRateIdx(v.rate) end
end

-- Sends the wanted state to the camera board. The firmware keeps a mirror of it, and the board
-- applies it on its own: this is what makes the LED survive leaving the app.
local function apply()
  local m = 0
  if isOn and level > 0 then m = mode end
  torch.set(m, level, RATES[rateIdx])
  -- Switching off: repeat the command once 0.7 s later. The board may be asleep or may have missed the
  -- first one; sending Off twice costs nothing and a lit LED that "will not go out" is the worst bug.
  if m == 0 then
    offResendAt = device.time() + 700
  else
    offResendAt = 0
  end
end

-- ---- drawing -----------------------------------------------------------------------------------------
-- Everything is redrawn on every change. The firmware skips objects whose geometry and colour did not
-- change, so this is cheap. Objects are created bottom-to-top on the first call, which fixes the
-- stacking order (a box must exist before the label that sits on top of it).
local function subtitleText()
  if not isOn then return "Off" end
  if mode == MODE_STEADY then return string.format("On - %d%%", level) end
  if mode == MODE_SOS then return "On - SOS" end
  return string.format("On - %d Hz", RATES[rateIdx])
end

local function render()
  screen.label(ID_TITLE, COL_X, 12, "T-Torch", C_ON_SURF)

  -- mode chips (Material filter chips)
  for i = 1, 3 do
    local x = COL_X + (i - 1) * (CHIP_W + CHIP_GAP)
    local sel = (mode == i)
    screen.box(ID_CHIP_OUT[i], x, CHIP_Y, CHIP_W, CHIP_H, sel and C_PRIMARY_C or C_OUTLINE, 10)
    screen.box(ID_CHIP_IN[i], x + 1, CHIP_Y + 1, CHIP_W - 2, CHIP_H - 2, sel and C_PRIMARY_C or C_BG, 9)
    screen.label(ID_CHIP_LBL[i], centreX(x, CHIP_W, textW(CHIP_NAMES[i])), CHIP_Y + 8,
                 CHIP_NAMES[i], sel and C_ON_PRIMARY_C or C_ON_SURF_V)
  end

  -- the Torch tile: one big tap target, amber when the torch is on
  local tileCol = isOn and C_PRIMARY or C_SURFACE_HI
  local fg  = isOn and C_ON_PRIMARY or C_ON_SURF
  local fg2 = isOn and C_ON_PRIMARY2 or C_ON_SURF_V
  screen.box(ID_TILE, TILE_X, TILE_Y, TILE_W, TILE_H, tileCol, 26)
  -- power glyph: a ring with a gap at the top and a stem through it
  screen.box(ID_RING_OUT, ICON_CX - 14, ICON_CY - 14, 28, 28, fg, 14)
  screen.box(ID_RING_IN, ICON_CX - 10, ICON_CY - 10, 20, 20, tileCol, 10)
  screen.box(ID_RING_GAP, ICON_CX - 5, ICON_CY - 16, 10, 14, tileCol, 0)
  screen.line(ID_STEM, ICON_CX, ICON_CY - 15, ICON_CX, ICON_CY + 1, 4, fg)
  screen.label(ID_TILE_TITLE, TILE_X + 68, TILE_Y + 16, "Torch", fg)
  screen.label(ID_TILE_SUB, TILE_X + 68, TILE_Y + 38, subtitleText(), fg2)

  screen.label(ID_HINT, COL_X, HINT_Y, HINTS[mode], mode == MODE_STROBE and C_WARN or C_ON_SURF_V)

  -- strobe frequency stepper (only in Strobe mode)
  if mode == MODE_STROBE then
    local cy = STEP_Y + STEP_H // 2
    local lx = COL_X + STEP_H // 2
    local rx = COL_X + COL_W - STEP_H // 2
    local canDown = rateIdx > 1
    local canUp = rateIdx < #RATES
    screen.box(ID_STEP_MINUS_BG, COL_X, STEP_Y, STEP_H, STEP_H, C_SURFACE_HI, STEP_H)
    screen.box(ID_STEP_PLUS_BG, COL_X + COL_W - STEP_H, STEP_Y, STEP_H, STEP_H, C_SURFACE_HI, STEP_H)
    screen.box(ID_MINUS_H, lx - 7, cy - 1, 14, 3, canDown and C_ON_SURF or C_OUTLINE, 1)
    screen.box(ID_PLUS_H, rx - 7, cy - 1, 14, 3, canUp and C_ON_SURF or C_OUTLINE, 1)
    screen.box(ID_PLUS_V, rx - 1, cy - 7, 3, 14, canUp and C_ON_SURF or C_OUTLINE, 1)
    local txt = string.format("%d Hz", RATES[rateIdx])
    screen.label(ID_STEP_VAL, centreX(COL_X, COL_W, textW(txt)), cy - 8, txt, C_ON_SURF)
  else
    screen.hide(ID_STEP_MINUS_BG)
    screen.hide(ID_STEP_PLUS_BG)
    screen.hide(ID_MINUS_H)
    screen.hide(ID_PLUS_H)
    screen.hide(ID_PLUS_V)
    screen.hide(ID_STEP_VAL)
  end

  -- the big vertical gauge: track, fill from the bottom, percentage on top.
  -- The fill is never hidden (re-showing would put it above the label): at 0 % it takes the track colour.
  screen.box(ID_TRACK, GX, GY, GW, GH, C_SURFACE_HI, 28)
  local fillH = math.floor(GH * level / 100 + 0.5)
  local fillCol = isOn and C_PRIMARY or C_FILL_OFF
  if level == 0 then
    fillH, fillCol = 8, C_SURFACE_HI
  elseif fillH < 8 then
    fillH = 8
  end
  screen.box(ID_FILL, GX, GY + GH - fillH, GW, fillH, fillCol, 28)
  local pct = string.format("%d%%", level)
  local covered = (GY + GH - fillH) <= (GY + 12)
  screen.label(ID_PCT, centreX(GX, GW, textW(pct)), GY + 14, pct,
               (covered and isOn) and C_ON_PRIMARY or (covered and C_ON_SURF or C_ON_SURF_V))
end

local function showError(line1, line2)
  screen.label(ID_ERR1, 20, 96, line1, C_WARN)
  screen.label(ID_ERR2, 20, 118, line2, C_WARN)
end

-- ---- lifecycle ---------------------------------------------------------------------------------------
function on_open()
  if type(torch) ~= "table" or not torch.set then
    showError("This firmware has no torch API.", "Update T-UI (torch.* missing).")
    return
  end

  -- torch.begin() only confirms that the UART handoff happened in time (see the Photo app): retry.
  local linked = torch.begin()
  if not linked then linked = torch.begin() end
  if not linked then linked = torch.begin() end
  if not linked then
    showError("Torch link not found", "(check UART link)")
    return
  end

  loadPrefs()

  -- If the torch is already shining (the app was left with it on), show its real state.
  local m, l, r = torch.get()
  if m and m ~= 0 then
    isOn = true
    mode = m
    level = clampLevel(l)
    rateIdx = nearestRateIdx(r)
  else
    isOn = false
  end

  ready = true
  lastBeat = device.time()
  render()
end

-- The touch zones are deliberately a little larger than what is drawn.
function on_touch(x, y)
  if not ready then return end
  dragging = false

  -- the gauge (whole right-hand column)
  if x >= GX - 12 then
    dragging = true
    level = clampLevel((GY + GH - y) * 100 / GH)
    isOn = level > 0
    apply()
    render()
    return
  end

  -- mode chips
  if y >= CHIP_Y - 4 and y <= CHIP_Y + CHIP_H + 4 then
    for i = 1, 3 do
      local cx = COL_X + (i - 1) * (CHIP_W + CHIP_GAP)
      if x >= cx - 2 and x < cx + CHIP_W + 2 then
        mode = i
        if level == 0 then level = 100 end
        isOn = true
        apply()
        render()
        savePrefs()
        return
      end
    end
    return
  end

  -- the Torch tile
  if y >= TILE_Y and y <= TILE_Y + TILE_H and x >= TILE_X and x <= TILE_X + TILE_W then
    isOn = not isOn
    if isOn and level == 0 then level = 100 end
    apply()
    render()
    savePrefs()
    return
  end

  -- strobe frequency - / +
  if mode == MODE_STROBE and y >= STEP_Y - 4 then
    if x < COL_X + STEP_H + 8 then
      if rateIdx > 1 then rateIdx = rateIdx - 1 end
    elseif x > COL_X + COL_W - STEP_H - 8 then
      if rateIdx < #RATES then rateIdx = rateIdx + 1 end
    else
      return
    end
    if isOn then apply() end
    render()
    savePrefs()
  end
end

function on_drag(x, y)
  if not ready or not dragging then return end
  local v = clampLevel((GY + GH - y) * 100 / GH)
  if v == level then return end
  level = v
  isOn = level > 0
  apply()
  render()
end

-- Finger lifted: send the final value once more (frames are not acknowledged, and the last one of a
-- fast drag is the one that matters) and remember the settings.
function on_release(x, y)
  if not ready then return end
  if dragging then
    dragging = false
    apply()
    savePrefs()
  end
end

-- While the app is open and the torch is on, repeat the state every 2 s (and the Off command once, after Off). It is idempotent on the
-- camera board (a repeat never restarts a pattern) and heals a frame lost on the wires.
function on_tick(dt)
  if not ready then return end
  local now = device.time()
  if offResendAt ~= 0 and now >= offResendAt then
    offResendAt = 0
    torch.set(0, level, RATES[rateIdx])
    return
  end
  if not isOn then return end
  if now - lastBeat >= 2000 then
    lastBeat = now
    apply()
  end
end

-- Leaving the app only hands the serial port back to the GPS. The LED is NOT touched: it keeps its
-- state on the camera board.
function on_close()
  if not ready then return end
  savePrefs()
  torch.close()
end
