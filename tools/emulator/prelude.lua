-- Fake hardware for the emulator. `WORLD` is a Lua table filled by the Python side.
local W = WORLD

-- ---------- sdcard
local function norm(p) return (p:gsub("/+$", "")) end
sdcard = {}
function sdcard.list(p)
  local l = W.fs[norm(p)] or W.fs[p]
  if not l then return nil end
  local out = {}
  for i, v in ipairs(l) do out[i] = v end
  return out
end
function sdcard.size(p) return W.sizes[p] or 0 end
function sdcard.remove(p) return true end
function sdcard.move(a, b) return true end
function sdcard.mkdir(p) return true end
function sdcard.rmdir(p) return true end
function sdcard.rotate(p, d) return true end
function sdcard.exif_rotation(p) return 0 end
function sdcard.convert(...) return 0 end
function sdcard.prewarm_thumb(p) return true end
function sdcard.thumb_ready(p) return true end
function sdcard.thumb_failed(p) return false end

-- ---------- camera / torch / video
camera = {}
local cam = {light = false, res = 2}
function camera.begin() return true end
function camera.close() end
function camera.resolution(t) if t then cam.res = t end return cam.res end
function camera.orientation(p) return true end
function camera.light(on) if on ~= nil then cam.light = on end return cam.light end
function camera.zoom(z) return z end
function camera.mirror() return false end
function camera.autofocus() return false end
function camera.preview(x, y, portrait) __camera_preview(portrait and portrait ~= 0) return true end
function camera.capture(name) return true end

torch = {}
local tor = {mode = W.torch and W.torch.mode or 0, level = W.torch and W.torch.level or 100, rate = W.torch and W.torch.rate or 5}
function torch.begin() return true end
function torch.close() end
function torch.set(m, l, r) tor.mode, tor.level, tor.rate = m, l, r or tor.rate return true end
function torch.get() return tor.mode, tor.level, tor.rate end

video = {}
function video.open() return false end
function video.frame() return false end
function video.close() end

-- ---------- voc (audio)
voc = {}
local V = {st = 0, a = 0, b = 0, lvl = 0, err = 0, vol = 5, gain = 3, mic = 0, step = 3, paused = false}
W.vocstate = V
local last = nil
function voc.dir() return "/VocalRecords" end
function voc.list(dir, skip, max)
  local l = W.fs[dir] or {}
  local out = {}
  for i = (skip or 0) + 1, math.min(#l, (skip or 0) + (max or 100)) do out[#out + 1] = l[i] end
  return out, #l
end
function voc.info(name)
  local d = W.durations[name]
  if d then return 16000, d end
  return nil
end
function voc.details(name)
  local n = name:match("[^/]+$")
  local d = W.durations[n]
  if not d then return nil end
  return {ok = true, format = 1, chans = 1, hz = 16000, bits = 16, size = d * 32, ms = d, year = 2026, month = 12, day = 11, hour = 18, min = 30}
end
function voc.rate(s)
  if s and s > 0 then V.step = s end
  local hz = ({3900, 7800, 15600, 31300})[V.step] or 15600
  return V.step, hz, 120 * 1000 // (hz // 1000 + 1), 16
end
function voc.gain(g) if g and g > 0 then V.gain = g end return V.gain end
function voc.mic(m) if m then V.mic = m end return V.mic end
function voc.volume(v) if v and v > 0 then V.vol = v end return V.vol end
function voc.clock() end
function voc.analog() end
function voc.bias() end
function voc.record(name) V.st = 1; V.a = 0; V.b = 0; return true end
function voc.play(path)
  local n = path:match("[^/]+$")
  V.st = 4; V.a = 0; V.b = W.durations[n] or 60000; V.paused = false; return true
end
function voc.stop() V.st = 0; V.a = 0 end
function voc.pause() V.st = 5; return true end
function voc.resume() V.st = 4; return true end
function voc.seek(ms) V.a = ms; return true end
function voc.section() return true end
function voc.close() end
function voc.convert() return true end
function voc.poll()
  if V.st == 4 then V.a = math.min(V.b, V.a + 33) end
  if V.st == 1 then V.a = V.a + 33; V.lvl = 20 + ((V.a // 70) * 37) % 60 end
  return V.st, V.a, V.b, V.lvl, V.err
end
function voc.levels()
  if V.st ~= 4 then return 0,0,0,0,0,0,0,0 end
  local t = V.a // 90
  local r = {}
  for i = 1, 8 do r[i] = 25 + ((t * (i + 3) * 17 + i * 31) % 70) end
  -- bass-heavy shape
  for i = 1, 8 do r[i] = math.floor(r[i] * (1.1 - i * 0.07)) end
  return table.unpack(r)
end

-- ---------- pix (LoRa file transfer)
pix = {}
local P = {used = 3.2, limit = 10, wait = 0, pending = 0, idle = true, sent = 0, refused = 0}
function pix.open() return true end
function pix.close() end
function pix.me() return 0x4a21c9f3 end
function pix.nodes() return W.nodes end
function pix.tx_state() return P.used, P.limit, P.wait, P.pending, P.idle end
function pix.stats() return P.sent, P.refused, 0 end
function pix.polite() end
function pix.duty_override(v) if v ~= nil then P.dc = v end return P.dc and true or false end
function pix.has_key() return true end
function pix.key_state() return true, 32 end
function pix.request_key() end
function pix.airtime(n) return 40 + n * 9 end
function pix.send() return true end
function pix.recv() return nil end
function pix.open_read(p) return W.sizes[p] or 0 end
function pix.read() return "" end
function pix.close_read() end
function pix.wr_open() return true end
function pix.write() return true end
function pix.wr_sync() end
function pix.wr_close() end
function pix.crc() return 0x1234abcd end
function pix.preview() return false end
