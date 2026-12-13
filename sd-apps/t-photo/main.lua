-- T-Photo — live viewfinder + HD capture, OV3660 camera board over UART
-- Copy to the T-Deck's SD card: /apps/t-photo/main.lua
--
-- v22 :
--   - The landscape/portrait icon is BACK (it was mistakenly removed entirely in v21) -- but
--     it no longer rotates anything. Portrait mode now CROPS the width down to a 3:4 portrait
--     aspect ratio (instead of the sensor's native 4:3), centered, with every pixel kept in
--     its original orientation -- both in the live preview and in the saved HD capture. See
--     tdeck_ui_canvas_blit565_portrait() in LuaApp.cpp (preview) and processJpegCapture() in
--     esp32s3_ov3660_uart_camera.ino (capture) -- both use the exact same crop formula
--     (cropW = height * 3/4), so what's on screen always matches what gets saved.
--   - The fixed 180-degree correction (sensor physically mounted upside down) didn't actually
--     work via the sensor's own hmirror/vflip registers (v21's attempt) -- still upside down
--     on real hardware. It's now done in SOFTWARE instead, on the camera board, unconditionally
--     for both the preview and every capture (rotate180InPlace() in the .ino) -- deterministic,
--     independent of whatever the sensor registers do. Nothing changed on this (T-Deck) side
--     for that part; camera.preview()'s output already comes back right-side-up.
--
-- v21 (superseded, kept for history) :
--   - The landscape/portrait rotation feature from v20 is GONE — rotation (on screen or in
--     the saved file) turned out to be unwanted entirely, not a preference to toggle. Removed:
--     the orientation icon, landscapeMode, camera.orientation() calls, and the rotation
--     argument to camera.preview() (always unrotated now, camera.preview(0,0) as before v18).
--     The camera-board-side rotate/re-encode machinery (rotateJpegCapture(), CAM_CMD_ORIENT_*)
--     is left in place but unused — nothing in this app calls it anymore.
--   - The sensor is physically mounted upside down, so instead of a software rotation, the
--     camera board now applies a fixed 180-degree correction directly at the sensor (hmirror
--     + vflip together = a true 180 rotation of the raw readout, before JPEG encoding). This
--     is free (no decode/rotate/re-encode cost) and applies identically to the live preview
--     AND every saved capture, with no Lua-side involvement at all — see the mirrorOn default
--     note in esp32s3_ov3660_uart_camera.ino and s_mirrorOn in TDeckCameraBridge.cpp.
--   - UART baud reverted 1843200 -> 921600: doubling it didn't reduce preview choppiness at
--     all, so it wasn't the bottleneck — no point keeping the wiring-stability risk for zero
--     benefit. The camera board now prints per-frame timing (capture vs JPEG->RGB565 decode)
--     to Serial so the real bottleneck can be identified from a hardware test.
--
-- v20 (superseded, kept for history) :
--   - Forced 90-degree rotation replaced by a landscape/portrait toggle icon, saved capture
--     rotated to match on the camera board, UART baud doubled. All reverted in v21 above.
--
-- v16 :
--   - Gallery icon removed: an app can't launch another app in this engine,
--     so it only ever showed a "coming soon" placeholder. Open Gallery
--     directly from the launcher instead.
--   - Mirror icon/feature removed entirely (icon, touch zone, camera.mirror()
--     calls, persisted setting).
--
-- v15 :
--   - All user-facing text switched to English (was still partly French:
--     the "camera not found" error on open).
--   - camera.begin() now retried up to 3 times before showing an error.
--     It was occasionally failing right after opening the app then working
--     fine on a retry — root cause: camera.begin() only confirms the local
--     UART handoff completed within its internal timeout, not that the
--     camera board actually responded to anything. An occasional slow main
--     loop() tick (screen redraw, mesh traffic...) right when the app opens
--     can make that handoff miss its window. Retrying is cheap and safe.
--   - Resolution switched from a 2-way (5MP/2MP) to a 3-way (3MP/2MP/1MP)
--     toggle, matching the new camera board's OV3660 sensor (3MP native,
--     not 5MP). camera.resolution() now takes/returns a plain tier number
--     (1, 2 or 3) instead of a boolean.
--   - Parameters file: the old "res" boolean key is migrated once to a new
--     "restier" integer key (old true/5MP -> new tier 3, old false/2MP ->
--     new tier 2), so an existing parameters.txt from the previous camera
--     board doesn't silently reinterpret '1' as the new lowest tier.

local canvasOk = false
local cameraOk = false
local shutterFlashUntil = 0

local lightOn = false
local soundOn = true
local resTier = 3 -- 3 = 3MP, 2 = 2MP, 1 = 1MP, 0 = QVGA 320x240 (light photo, handy to send over LoRa)
-- QVGA (tier 0) is made on the T-Deck itself: the camera board is asked for a 1MP photo (tier 1, which
-- every camera firmware knows) and the saved file is then shrunk to 320x240 with sdcard.convert().
-- So the camera board needs no reflash for this mode.
local function wireTier(t)
  if t < 1 then return 1 end
  return t
end
-- v22: true = landscape (native 4:3, no crop), false = portrait (width cropped to 3:4,
-- no rotation -- see the v22 header note above). Live preview AND saved capture both follow it.
local landscapeMode = true

-- 2026-10-30: digital zoom before capture. 0..4 = 1.0x, 1.5x, 2.0x, 3.0x, 4.0x (centre crop done
-- by the camera board for both the live preview and the saved photo). Not persisted: every
-- session starts at 1.0x.
local zoomStep = 0
local ZOOM_TEXT = {"1.0x", "1.5x", "2.0x", "3.0x", "4.0x"}

local nextPhotoNum = 1 -- persistent counter, never reused

local captureArmed = false
local capturePending = false
local pendingFilename = nil

local msgHideAt = 0
local msgVisible = false

-- ---- persistent parameters (single file) -----------------------------------
local PARAMS_FILE = 'parameters.txt'

-- Writes the ENTIRE current state at once — since it's a single file now,
-- every change (even to just one setting) rewrites all of it.
local function saveParameters()
  local lines = {
    "sound=" .. (soundOn and '1' or '0'),
    "restier=" .. tostring(resTier),
    "landscape=" .. (landscapeMode and '1' or '0'),
    "counter=" .. tostring(nextPhotoNum),
  }
  store.write(PARAMS_FILE, table.concat(lines, "\n"))
end

local function loadParameters()
  local data = store.read(PARAMS_FILE)
  if data then
    local values = {}
    for line in data:gmatch("[^\n]+") do
      local k, v = line:match("^(%a+)=(.*)$")
      if k then
        values[k] = v
      end
    end
    soundOn = (values.sound ~= '0')   -- default ON if missing
    landscapeMode = (values.landscape ~= '0') -- default landscape/no-crop if missing
    nextPhotoNum = tonumber(values.counter) or 1

    if values.restier then
      resTier = tonumber(values.restier) or 3
      if resTier < 0 or resTier > 3 then resTier = 3 end
    elseif values.res then
      -- One-time migration from the old boolean "res" key (previous camera
      -- board, 2-way toggle): old true (5MP) -> new tier 3, old false
      -- (2MP) -> new tier 2. Never silently lands on the new tier 1, which
      -- didn't exist before.
      resTier = (values.res ~= '0') and 3 or 2
      saveParameters() -- persist under the new key right away
    else
      resTier = 3
    end
  else
    -- One-time migration from the old separate files (pre-parameters.txt
    -- versions), critical for not losing the photo counter already taken.
    local savedSound = store.read('sound.txt')
    soundOn = (savedSound ~= '0')
    local savedRes = store.read('res.txt')
    resTier = (savedRes ~= '0') and 3 or 2
    landscapeMode = true
    local savedCounter = store.read('photo_counter.txt')
    nextPhotoNum = tonumber(savedCounter) or 1
    saveParameters() -- write the new single file right away
  end
end

-- ---- icons ------------------------------------------------------------------
local ICON_SIZE = 26
local ICON_ON  = 0x30d5c8
local ICON_OFF = 0x8e8e93

local SPR_CAMERA = "                                                             XXXXXXXX                 XXXXXXXXXX          XXXXXXX        XXXXXXX   XXXXXXXX        XXXXXXXX XX                      XXXX  XXX                 XXXX XXXX   XXXXXX        XXXX  XX   XX    XX       XXXX      XX      XX      XXXX     XX        XX     XXXX     XX        XX     XXXX     XX        XX     XXXX     XX        XX     XXXX      XX      XX      XXXX       XX    XX       XXXX        XXXXXX        XXXX          XX          XXXX                      XX XXXXXXXXXXXXXXXXXXXXXXXX   XXXXXXXXXXXXXXXXXXXXXX                                                                                "
local SPR_FLASH_ON = "                                                                   XX                       XXX                      XXX                       XXX                      XXXX                     XX XX                    XX  X                    XX  XX                    XX  XX                   XX   XXXXXXX             XX         XX            XX         XX             XXXXXXX   XX                   XX  XX                    XX  XX                    XX XX                    XX XX                     XXXX                      XXX                       XXX                      XXX                       XX                                                                   "
local SPR_FLASH_OFF = "                                                                   XX             X         XXX            XXX       XXX              XXX      XXX               XXX    XXXX                XXX  XX XX                 XXXXX  X                   XXX  XX                    XXX XX                   X XXXXXXXXXX             XX  XXX    XX            XX    XXX  XX             XXXXXXXXXXXX                   XX XXX                    XX  XXX                   X  X XXX                 XX XX  XXX                XXXX    XXX               XXX      XXX              XXX       XXX            XXX         X             XX                                                                   "
local SPR_MUTE = "XX                        XXX         X              XXX      XXXX              XXX    XXX X     XX        XXX  XXX  X     XXX        XXXXXX   X       XX        XXXX    X   XX   XX        XXX    X    XX   XX XXXXXX XXX   X     XX  XX XXXXXX  XXX  X XX   XX  XXX   X    XXX X XXX  XX  XXX   X     XXXX   XX  X  XXX   X      XXX   XX  XX XXX   X       XXX  XX  XX  XX   X        XXX XX  X  XXX   X        XXXXX  XX  XXXXXXXX       X XXX  XX  XXXXXXXXX      X  XXXXX  XX      XXX     X   XXX   XX       XXX    X    XXX XX         XXX   X     XXXX           XXX  X      XXX            XXX X       XXX            XXXX        XXX             X          XXX                        XX"
local SPR_VOLUME = "                                      X                        XXX                      XX X      X              XX  X     XXX            XX   X       XX          XX    X   XX   XX        XX     X    XX   XX XXXXXXX      X     XX   X XXXXXX       X  X   XX  XXX   X        X XXX  XX  XXX   XX       X   XX  XX  XX   XX       X   XX  XX  XX   XX       X   XX  XX  XX   XX       X   XX  XX  XX   X        X XXX  XX  XXXXXXXX       X  X   XX  XXXXXXXXX      X     XX   X       XX     X    XX   XX        XX    X    X   XX          XX   X       XX            XX  X     XXX              XX X     XX                XXX                        X                                       "
-- v22: orientation toggle icon -- a simple wide/tall picture-frame outline, whichever
-- matches the CURRENT mode. Same sprites as the old v18 rotation feature (purely visual,
-- the crop-vs-rotate distinction lives entirely in how they are used, not how they look).
local SPR_ORIENT_LANDSCAPE = "                                                                                                                                                                                        XXXXXXXXXXXXXXXXXXXXXX    XXXXXXXXXXXXXXXXXXXXXX    XX                  XX    XX                  XX    XX                  XX    XX                  XX    XX                  XX    XX                  XX    XX                  XX    XXXXXXXXXXXXXXXXXXXXXX    XXXXXXXXXXXXXXXXXXXXXX                                                                                                                                                                                        "
local SPR_ORIENT_PORTRAIT = "                                                           XXXXXXXXXXXX              XXXXXXXXXXXX              XX        XX              XX        XX              XX        XX              XX        XX              XX        XX              XX        XX              XX        XX              XX        XX              XX        XX              XX        XX              XX        XX              XX        XX              XX        XX              XX        XX              XX        XX              XX        XX              XXXXXXXXXXXX              XXXXXXXXXXXX                                                           "
local function drawSprite(cx, cy, str, color)
  local half = ICON_SIZE / 2
  canvas.sprite(cx - half, cy - half, ICON_SIZE, str, {X = color}, 1)
end

-- Shutter: camera icon, bottom center. White at rest, orange while pending,
-- green right after a successful capture.
local CAP_CX, CAP_CY = 160, 213
local CAP_ZX, CAP_ZY, CAP_ZW, CAP_ZH = 125, 188, 70, 50

-- The 4 settings (resolution / sound / light / orientation), stacked vertically on the
-- right side, in this top-to-bottom order, evenly spaced. (v22: orientation icon back.)
local RES_CX, RES_CY = 292, 32
local SND_CX, SND_CY = 292, 87
local LIT_CX, LIT_CY = 292, 142
local ORI_CX, ORI_CY = 292, 197
local RIGHT_ZX, RIGHT_ZW = 267, 50
local RIGHT_ZH = 46
local RES_ZY, SND_ZY, LIT_ZY, ORI_ZY = 9, 64, 119, 174

-- Zoom buttons: "-" and "+" on each side of the camera icon, along the bottom. Plain text
-- labels (ids 5/6) with generous tap zones; ids 5/6/7 are free of the other labels used here.
local ZM_ZX, ZM_ZW = 55, 70   -- "-" zone: x 55..125
local ZP_ZX, ZP_ZW = 195, 67  -- "+" zone: x 195..262 (the right-hand icon column starts at 267)
local ZOOM_ZY = 188

local function drawZoomButtons()
  screen.label(5, 92, 205, "-", zoomStep > 0 and 0xffffff or 0x636366)
  screen.label(6, 222, 205, "+", zoomStep < 4 and 0xffffff or 0x636366)
  if zoomStep > 0 then
    screen.label(7, 144, 168, ZOOM_TEXT[zoomStep + 1], 0xffd60a)
  else
    screen.hide(7)
  end
end

local function drawResolutionLabel()
  local text = (resTier == 0) and "QVGA" or (resTier .. "MP")
  -- "QVGA" est plus large que "3MP" : decale a gauche pour ne pas depasser de l'ecran
  local dx = (resTier == 0) and 24 or 15
  screen.label(4, RES_CX - dx, RES_CY - 8, text, ICON_ON)
end

local function drawOrientationIcon()
  if landscapeMode then
    drawSprite(ORI_CX, ORI_CY, SPR_ORIENT_LANDSCAPE, ICON_ON)
  else
    drawSprite(ORI_CX, ORI_CY, SPR_ORIENT_PORTRAIT, ICON_ON)
  end
end

local function drawIcons()
  local capCol
  if device.time() < shutterFlashUntil then
    capCol = 0x30d158
  elseif capturePending then
    capCol = 0xff9f0a
  else
    capCol = 0xffffff
  end
  drawSprite(CAP_CX, CAP_CY, SPR_CAMERA, capCol)

  if soundOn then
    drawSprite(SND_CX, SND_CY, SPR_VOLUME, ICON_ON)
  else
    drawSprite(SND_CX, SND_CY, SPR_MUTE, ICON_OFF)
  end

  if lightOn then
    drawSprite(LIT_CX, LIT_CY, SPR_FLASH_ON, ICON_ON)
  else
    drawSprite(LIT_CX, LIT_CY, SPR_FLASH_OFF, ICON_OFF)
  end

  drawOrientationIcon()
end

local function beep(loud)
  if soundOn then
    device.beep(loud)
  end
end

local function setZoom(step)
  if step < 0 then step = 0 end
  if step > 4 then step = 4 end
  if step == zoomStep then return end
  zoomStep = step
  camera.zoom(zoomStep)
  beep()
  drawZoomButtons()
end

local function showMessage(text, color)
  screen.label(3, 8, 180, text, color)
  msgVisible = true
  msgHideAt = device.time() + 3000
end

-- Redraws just the icons and pushes the canvas right away, without waiting
-- for the next scheduled preview fetch.
local function refreshIconsNow()
  drawIcons()
  canvas.flip()
end

-- Reserves and returns the next photo filename, persisting the incremented
-- counter immediately: even if the capture that follows fails, or the app
-- crashes right after, this number is never handed out again.
local function nextPhotoFilename()
  local n = nextPhotoNum
  nextPhotoNum = nextPhotoNum + 1
  saveParameters()
  -- 2026-11-21: no leading zeros, and the resolution tier is part of the name: photo_12_3MP.jpg
  local tag = (resTier == 0) and "QVGA" or (resTier .. "MP")
  return string.format("DCIM/photo_%d_%s.jpg", n, tag) -- shared /DCIM folder at the SD root (Gallery's default)
end

function on_open()
  canvasOk = canvas.begin()
  if not canvasOk then
    screen.label(1, 20, 100, 'Not enough memory for', 0xff453a)
    screen.label(2, 20, 120, 'camera display.', 0xff453a)
    return
  end

  -- camera.begin() only confirms the T-Deck's own UART handoff completed in
  -- time, not that the camera board actually answered anything — it can
  -- occasionally miss its window if the main loop is briefly busy right
  -- when the app opens (see v15 note at the top of this file). A couple of
  -- quick retries clears that up without any noticeable delay in practice.
  cameraOk = camera.begin()
  if not cameraOk then
    cameraOk = camera.begin()
  end
  if not cameraOk then
    cameraOk = camera.begin()
  end
  if not cameraOk then
    screen.label(1, 20, 100, 'Camera not found', 0xff453a)
    screen.label(2, 20, 120, '(check UART link)', 0xff453a)
    return
  end

  loadParameters()

  -- Reapply the restored settings on the sensor side.
  camera.resolution(wireTier(resTier))
  camera.orientation(not landscapeMode) -- v22: tells the camera board to CROP HD captures too

  -- Light deliberately not persisted: always forced off on open
  -- (camera.begin() already does this board-side), never restored by
  -- surprise.
  lightOn = camera.light()

  zoomStep = 0
  camera.zoom(0)
  canvas.clear(0x000000)
  drawIcons()
  drawResolutionLabel()
  drawZoomButtons()
  canvas.flip()
end

function on_tick(dt)
  if not canvasOk or not cameraOk then
    return
  end

  if msgVisible and device.time() >= msgHideAt then
    screen.hide(3)
    msgVisible = false
  end

  if capturePending then
    if not captureArmed then
      captureArmed = true
      return
    end

    local ok
    if resTier == 0 and sdcard.convert then
      -- QVGA: take a 1MP photo into a temporary file, then shrink it into the real file name.
      local tmp = "DCIM/qv_tmp.jpg"
      ok = camera.capture(tmp)
      if ok then
        local w, h = 320, 240
        if not landscapeMode then w, h = 240, 320 end
        sdcard.remove("/" .. pendingFilename) -- never blocks convert() on a leftover file
        local code = sdcard.convert("/" .. tmp, "/" .. pendingFilename, w, h, 85)
        if code == 0 then
          sdcard.remove("/" .. tmp)
        else
          -- could not shrink (not enough memory, or already tiny from a strong zoom):
          -- keep the full-size photo rather than lose it
          ok = sdcard.move("/" .. tmp, "/" .. pendingFilename)
        end
      end
    else
      ok = camera.capture(pendingFilename)
    end
    shutterFlashUntil = device.time() + 400
    beep(true)

    if ok then
      showMessage("Saved: " .. pendingFilename, 0x30d158)
    else
      showMessage("Capture failed", 0xff453a)
    end

    capturePending = false
    captureArmed = false
    pendingFilename = nil
    return
  end

  -- v18: called every tick unconditionally now — camera.preview() itself decides whether a
  -- new frame is actually ready (see the v18 notes at the top of this file and on
  -- tdeck_camera_get_preview() in TDeckCameraBridge.cpp). Most calls just return false and
  -- there's nothing to redraw; no canvas.clear() needed either way, since a true result
  -- always repaints the whole canvas by itself.
  -- v22: 3rd arg is now a portrait CROP flag, not a rotation -- see the v22 header note.
  -- The sensor's own fixed 180-degree correction (camera board side, always on) means
  -- what comes back here is already right-side-up either way.
  local gotFrame = camera.preview(0, 0, not landscapeMode and 1 or 0)
  if gotFrame then
    drawIcons()
    canvas.flip()
  end
end

function on_touch(x, y)
  if not cameraOk then
    return
  end

  if x >= CAP_ZX and x <= CAP_ZX + CAP_ZW and y >= CAP_ZY and y <= CAP_ZY + CAP_ZH then
    if capturePending then
      return
    end
    pendingFilename = nextPhotoFilename()
    capturePending = true
    captureArmed = false
    showMessage("Capturing...", 0x8e8e93)
    refreshIconsNow()
    return
  end

  -- Zoom "-" / "+" either side of the camera icon (bottom row)
  if y >= ZOOM_ZY and not capturePending then
    if x >= ZM_ZX and x < ZM_ZX + ZM_ZW then
      setZoom(zoomStep - 1)
      return
    end
    if x >= ZP_ZX and x < ZP_ZX + ZP_ZW then
      setZoom(zoomStep + 1)
      return
    end
  end

  if x >= RIGHT_ZX and x <= RIGHT_ZX + RIGHT_ZW then
    if y >= RES_ZY and y <= RES_ZY + RIGHT_ZH then
      resTier = resTier - 1
      if resTier < 0 then resTier = 3 end
      camera.resolution(wireTier(resTier))
      saveParameters()
      beep()
      drawResolutionLabel()
      return
    end
    if y >= SND_ZY and y <= SND_ZY + RIGHT_ZH then
      soundOn = not soundOn
      saveParameters()
      beep()
      refreshIconsNow()
      return
    end
    if y >= LIT_ZY and y <= LIT_ZY + RIGHT_ZH then
      lightOn = camera.light(not lightOn)
      beep()
      refreshIconsNow()
      return
    end
    if y >= ORI_ZY and y <= ORI_ZY + RIGHT_ZH then
      landscapeMode = not landscapeMode
      camera.orientation(not landscapeMode) -- v22: also crops the saved HD capture, not just the preview
      saveParameters()
      beep()
      refreshIconsNow()
      return
    end
  end
end

function on_close()
  if cameraOk then
    if lightOn then
      camera.light(false)
    end
    camera.close()
  end
end
