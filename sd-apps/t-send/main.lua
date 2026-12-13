-- T-Send : envoi / reception de fichiers (tout type, 300 Ko max) en LoRa entre deux T-Deck Plus sous T-UI.
-- Installation : /apps/t-send/main.lua + /apps/t-send/name.txt (contenu : T-Send) sur la carte SD.
-- Necessite le firmware avec la lib pix.* (src/TDeckPix.cpp) sur les DEUX appareils.
--
-- PROTOCOLE (inspire des "Resources" de Reticulum, allege pour des paquets de 2 s) :
--   * le fichier est decoupe en parts de 200 octets, numerotees (Reticulum identifie chaque part
--     par un hash de 4 octets ; ici un index de 2 octets suffit, les deux cotes connaissent l'ordre)
--   * ADV  : l'emetteur annonce taille / nombre de parts / CRC-32 ; le recepteur accepte ou refuse
--   * fenetre : l'emetteur envoie au plus winOf(n) parts (~10 % de la photo), la derniere portant le drapeau "LAST"
--   * ACK  : le recepteur repond par "premiere part manquante + bitmap des 32 suivantes recues" ;
--     l'emetteur ne renvoie QUE les manquantes (retransmission selective, comme Reticulum)
--   * POLL : si l'ACK ne vient pas, l'emetteur redemande (delai croissant) ; aucune autre horloge
--   * DONE : preuve finale. Reticulum renvoie un SHA-256 ; ici le recepteur recalcule le CRC-32 du
--     fichier recu et dit ok / pas ok
--   * pas de compression : un JPEG est deja compresse (Reticulum n'essaie bz2 que s'il y gagne)
--   * pas de chiffrement applicatif : le paquet est deja chiffre par Meshtastic (PKC si les deux
--     noeuds ont echange leurs cles)
--   * le duty cycle est gere par le firmware (la file d'envoi attend le budget) : l'emetteur n'a
--     aucun delai a cabler, et une pause de plusieurs heures ne coute aucun paquet
--   * reprise : l'etat de chaque transfert est ecrit sur la SD ; fermer l'app ou eteindre le
--     T-Deck ne perd que ce qui n'est pas encore ecrit
--
-- Interface en anglais, commentaires en francais (comme les autres apps).

local PART      = 200        -- octets de photo par paquet radio
local WIN_MIN, WIN_MAX = 32, 160  -- taille d'une serie (paquets entre deux ACK) : ~10 % du fichier, borne entre 32 et 160
local MAX_BYTES = 307200     -- 300 Kio : taille maximale d'un fichier a envoyer (n'importe quel type)
local MAX_RX    = 311296     -- taille maximale acceptee en reception (300 Kio + marge)
local DIR       = "/DCIM"    -- dossier ouvert par defaut dans la liste d'envoi (ou Photo enregistre)
local RX_DIR    = "/LoRa Rx Files"   -- ou arrivent les fichiers recus (a la racine de la carte, cree au besoin)
local ACK_WAIT0, ACK_WAIT_MAX = 8000, 30000    -- ms : delai avant POLL (x1,5 a chaque echec), plafonne : un POLL ne coute que ~0,5 s d'antenne
local ADV0, ADV_MAX = 20000, 120000            -- ms : delai entre deux annonces

local T_ADV, T_ACK, T_REJECT, T_DATA, T_POLL, T_DONE, T_CANCEL = 1, 2, 3, 4, 5, 6, 7

local C = { text = 0xffffff, dim = 0x8e8e93, surf = 0x1c1c1e, surf2 = 0x3a3a3c,
            pri = 0x0a84ff, ok = 0x30d158, warn = 0xffb020, err = 0xff453a }

-- ---- etat ---------------------------------------------------------------------------------------
local scr = "home"            -- home | pickfile | picknode | confirm | sending | receiving | incoming | result | nofw
local ids, hits = {}, {}      -- elements dessines / zones tactiles de l'ecran courant
local dirty, lastDraw = true, 0
local cfg = { hops = 0, dc = false, polite = 0 }   -- polite : 0 (off), 75, 50 ou 25 = part max du temps d'antenne
local tx, rx = nil, nil       -- sessions d'envoi / de reception
local lastDone = nil          -- dernier transfert recu termine {sid, from, ok} : re-repondre DONE aux POLL
local outq = {}               -- paquets de controle en attente {dest=, data=}
local files, filePage = {}, 0
local curDir = "/DCIM"          -- dossier affiche dans la liste (on peut naviguer dans toute la carte)
local scrollY, lastScrollT = 0, 0   -- liste de photos : defilement (px) et dernier mouvement
local listTouch = nil               -- geste en cours { y0=, s0=, moved=, idx= }
local sizeCache = {}                -- taille des fichiers de la liste (evite de relire la SD a chaque pixel)
local nodes, nodePage = {}, 0
local pick = { path = nil, name = nil, size = 0 }
local resultTitle, resultLines, resultCol = "", {}, 0
local lastRecv = nil
local boot = nil              -- etape de demarrage en cours (nil = demarre) : voir BOOT plus bas

-- MIETTES DE DIAGNOSTIC : avant chaque etape risquee, on ecrit son nom dans dbg.txt. Si le T-Deck se
-- fige, le fichier dit sur quelle etape (store.write est synchrone, il est sur la SD des l'appel).
local DBG = false   -- store.write suspect sur la carte du T-Deck : on trace a l'ecran (voir on_tick) plutot que sur la SD
local function crumb(step)
  if DBG then store.write("dbg.txt", step .. "\n") end
end

local function now() return device.time() end

-- ---- utilitaires de texte -----------------------------------------------------------------------
local GLYPH_W = {
  a=582, b=635, c=546, d=635, e=593, f=345, g=635, h=637, i=270, j=270, k=582, l=270, m=982,
  n=637, o=629, p=635, q=635, r=399, s=505, t=366, u=637, v=546, w=862, x=539, y=546, z=497,
  [" "]=280, ["+"]=570, ["."]=285, ["_"]=500, ["-"]=380, ["/"]=380, ["("]=360, [")"]=360,
}
local function tw(s)                      -- largeur estimee en pixels
  local total = 0
  for i = 1, #s do
    local ch = s:sub(i, i)
    local w = GLYPH_W[ch]
    if not w then
      if ch:match("%d") then w = 650 elseif ch:match("%u") then w = 740 else w = 600 end
    end
    total = total + w
  end
  return math.floor(total * 16 / 1000 + 0.5)
end
local function fit(s, maxPx)
  if tw(s) <= maxPx then return s end
  local n = #s
  while n > 1 and tw(s:sub(1, n) .. "...") > maxPx do n = n - 1 end
  return s:sub(1, n) .. "..."
end
local function fmtSize(b)
  if b < 1024 then return b .. " B" end
  if b < 1048576 then return string.format("%d KB", math.floor(b / 1024 + 0.5)) end
  return string.format("%.1f MB", b / 1048576)
end
local function fmtClock(s)
  s = math.max(0, math.floor(s + 0.5))
  if s >= 3600 then return string.format("%d:%02d:%02d", s // 3600, (s % 3600) // 60, s % 60) end
  return string.format("%02d:%02d", s // 60, s % 60)
end
local function fmtDur(s)
  s = math.floor(s + 0.5)
  if s < 90 then return s .. " s" end
  if s < 5400 then return math.floor(s / 60 + 0.5) .. " min" end
  return string.format("%d h %02d", s // 3600, (s % 3600) // 60)
end

-- ---- dessin -------------------------------------------------------------------------------------
-- Le moteur identifie un objet par (id, type) mais screen.hide(id) masque le PREMIER objet portant cet id,
-- quel que soit son type : un libelle et une boite de meme id se marchent dessus (texte qui reste a l'ecran
-- apres un changement d'ecran). Les libelles vivent donc dans la plage 200+, les boites en dessous.
local LAB = 200
local function lab(id, x, y, text, col)
  screen.label(id + LAB, x, y, fit(text, 316 - x), col or C.text)    -- jamais plus large que l'ecran
  ids[id + LAB] = true
end
local function hideLab(id) screen.hide(id + LAB) end
local function bx(id, x, y, w, h, col, r) screen.box(id, x, y, w, h, col, r or 8); ids[id] = true end
local function clearUI()
  for id in pairs(ids) do screen.hide(id) end
  ids, hits = {}, {}
end
local function button(id, x, y, w, h, text, col, fn)
  bx(id, x, y, w, h, col, 10)
  lab(id + 1, x + (w - tw(text)) // 2, y + (h - 16) // 2, fit(text, w - 6), C.text)
  hits[#hits + 1] = { x = x, y = y, w = w, h = h, fn = fn }
end
local function bar(id, x, y, w, h, frac, col)
  bx(id, x, y, w, h, C.surf2, h // 2)
  local fw = math.floor(w * math.max(0, math.min(1, frac)))
  if fw >= 6 then bx(id + 1, x, y, fw, h, col, h // 2) else screen.hide(id + 1) end
end
-- Miniatures : meme mecanisme que l'app Gallery (canvas.image + cache .thumbs de la carte SD). Le canvas est
-- DERRIERE les libelles et les boites, donc sur l'ecran de choix de photo les fonds de lignes sont dessines
-- dans le canvas (une boite cacherait la miniature). Si le canvas n'est pas disponible, retour aux boites.
local PV_X, PV_Y, PV_W, PV_H = 204, 108, 104, 80   -- cadre de l'apercu en direct (ecran de reception)
local pvReady = false                              -- cadre deja dessine dans le canvas
local canvasOn, canvasTried = false, false
local thumbRows, thumbDone = {}, {}
local THUMB = 24
local function ensureCanvas()
  if canvasTried then return end
  canvasTried = true
  if type(canvas) == "table" and canvas.begin and sdcard.thumb_ready then
    local ok, r = pcall(canvas.begin)
    canvasOn = ok and r ~= false
  end
end
local function dropCanvas()
  if canvasOn then pcall(canvas.clear, 0x000000); pcall(canvas.flip) end
end
local function go(name)
  local was = scr
  scr = name; clearUI(); dirty = true
  if (was == "pickfile" or was == "receiving") and name ~= was then dropCanvas() end
  if name ~= "receiving" then pvReady = false end
end

-- ---- reglages / compteurs persistants ------------------------------------------------------------
local function kv(data)
  local t = {}
  if data then for k, v in data:gmatch("([%w_]+)=([^\n]*)") do t[k] = v end end
  return t
end
local function saveCfg() store.write("cfg.txt", "hops=" .. cfg.hops .. "\ndc=" .. (cfg.dc and 1 or 0) .. "\npolite=" .. cfg.polite .. "\n") end
local function loadCfg()
  local t = kv(store.read("cfg.txt"))
  cfg.hops = math.max(0, math.min(3, tonumber(t.hops) or 0))
  cfg.dc = (tonumber(t.dc) or 0) == 1
  local pl = tonumber(t.polite) or 0
  cfg.polite = (pl == 75 or pl == 50 or pl == 25) and pl or 0
end
-- Mode poli : apres chaque paquet le firmware laisse un silence de POL_MUL/3 x la duree du paquet (pix.polite).
-- 75 % -> 1/3 de paquet ; 50 % -> 1 paquet ; 25 % -> 3 paquets (antenne occupee ce % du temps au plus).
local POL_MUL = { [0] = 0, [75] = 1, [50] = 3, [25] = 9 }
local function politeMul() return POL_MUL[cfg.polite] or 0 end
local function nextRxName()
  local n = (tonumber(store.read("cnt.txt")) or 0) + 1
  store.write("cnt.txt", tostring(n))
  return string.format("tpix_%06d", n)
end

-- Nom de fichier recu : on garde le nom d'origine, seulement nettoye (pas de chemin, pas de caracteres
-- interdits sur FAT, ASCII, longueur bornee). nil si l'emetteur n'en a pas envoye.
local function isJpg(nm) return nm == nil or nm:lower():match("%.jpe?g$") ~= nil end
local function cleanName(nm)
  if not nm or nm == "" then return nil end
  nm = nm:match("[^/\\]*$") or nm
  nm = nm:gsub('[%c<>:"|%?%*\\/]', "_"):gsub("[\128-\255]", "_"):gsub("^[%.%s]+", ""):gsub("%s+$", "")
  if nm == "" then return nil end
  if #nm > 64 then
    local ext = nm:match("%.[^.]*$") or ""
    if #ext > 12 then ext = "" end
    nm = nm:sub(1, 60 - #ext) .. ext
  end
  return nm
end

-- Un fichier du meme nom existe deja : on ne l'ecrase jamais, on ajoute _1, _2... avant l'extension.
local function uniqueName(nm)
  if sdcard.size(RX_DIR .. "/" .. nm) == 0 then return nm end
  local base, ext = nm:match("^(.*)(%.[^.]*)$")
  base, ext = base or nm, ext or ""
  for i = 1, 99 do
    local cand = base .. "_" .. i .. ext
    if sdcard.size(RX_DIR .. "/" .. cand) == 0 then return cand end
  end
  return nextRxName() .. ".jpg"
end

-- ---- paquets ------------------------------------------------------------------------------------
local function pkAdv(t) return string.pack("<BHI4HBi4s1", T_ADV, t.sid, t.size, t.n, PART, t.crc, t.name:sub(1, 80)) end
-- Une serie = environ 10 % de la photo (entre WIN_MIN et WIN_MAX paquets) : un ACK tous les 10 %.
-- L'emetteur n'attend pas l'ACK d'une serie pour envoyer la suivante (2 series en vol au plus) : le bitmap de
-- l'ACK couvre donc les parts base+1 .. base+span, span >= 3 fenetres + 8, a un octet pres. Les deux cotes
-- le calculent a partir de n, rien d'autre n'est echange.
local function winOf(n) return math.max(WIN_MIN, math.min(WIN_MAX, (n + 9) // 10)) end
local function spanOf(n) return ((3 * winOf(n) + 8 + 7) // 8) * 8 end
-- ser = numero de la serie qui a declenche cet ACK (la derniere part d'une serie le porte) ; 255 = aucune,
-- 254 = reponse a un POLL ou reprise ("tout ce qui est parti est a jour").
local SER_MOD = 250
local function pkAck(sid, base, bm, ser) return string.pack("<BHHs1B", T_ACK, sid, base, bm, ser or 255) end
local function pkSimple(ty, sid) return string.pack("<BH", ty, sid) end
local function pkDone(sid, ok) return string.pack("<BHB", T_DONE, sid, ok and 1 or 0) end
local function pkData(last, sid, idx, data)
  return string.pack("<BHH", last and (T_DATA | 0x80) or T_DATA, sid, idx) .. data
end
local function ctl(dest, data) outq[#outq + 1] = { dest = dest, data = data } end
local function flushOut()
  while #outq > 0 do
    if not pix.send(outq[1].dest, outq[1].data, cfg.hops) then return end
    table.remove(outq, 1)
  end
end
local function partLen(size, idx) return math.min(PART, size - idx * PART) end
local function popcount(bm)
  local c = 0
  for i = 1, #bm do
    local v = bm:byte(i)
    while v ~= 0 do c = c + (v & 1); v = v >> 1 end
  end
  return c
end
local function bitAt(bm, b)          -- bit b (0 = part base+1) du bitmap
  local v = bm:byte(b // 8 + 1)
  return v and ((v >> (b % 8)) & 1) == 1
end

-- ---- estimation du temps -------------------------------------------------------------------------
-- Renvoie (temps sur l'air en s, duree reelle en s). La duree reelle tient compte du duty cycle :
-- passe le budget de l'heure glissante, on ne peut plus emettre que `limite %` du temps.
-- La duree reelle depasse toujours le temps sur l'air (marge entre paquets, attente de canal du routeur,
-- retransmissions...) : `calib` = duree reelle / temps sur l'air. Valeur de depart prudente, puis mesuree sur
-- les envois termines de CET appareil (cal.txt) pour que l'estimation colle a la realite.
local DEFAULT_CAL = 1.6
local calib, calibKnown = DEFAULT_CAL, false
local function loadCal()
  local v = tonumber(store.read("cal.txt"))
  if v and v >= 1.0 and v <= 4.0 then calib, calibKnown = v, true end
end
local function learnCal(eff)                         -- eff = duree reelle / temps sur l'air d'un envoi termine
  eff = math.max(1.0, math.min(4.0, eff))
  calib = calibKnown and (0.5 * calib + 0.5 * eff) or eff
  calibKnown = true
  store.write("cal.txt", string.format("%.3f", calib))
end
local function estimate(parts)
  local tpart = pix.airtime(PART + 5) / 1000
  local tack = pix.airtime(9) / 1000
  local rounds = math.ceil(parts / winOf(parts))
  local air = parts * tpart
  local wall = air * calib + rounds * tack + 3.0
  local used, limit = pix.tx_state()
  if limit < 100 then                               -- duty cycle : au dela du budget de l'heure, on emet `limite %` du temps
    local frac = limit / 100
    local avail = math.max(0, 3600 * (frac - used / 100))
    if air > avail then wall = wall + (air - avail) / frac - (air - avail) end
  end
  local mul = politeMul()
  if mul > 0 then                                   -- mode poli : un silence de mul x duree apres chaque paquet
    local wp = air * (calib + mul / 3) + rounds * tack + 3.0
    if wp > wall then wall = wp end                 -- le duty cycle et le silence se recouvrent : le plus lent decide
  end
  return air, wall
end

-- ======================================================================================
--  EMETTEUR
-- ======================================================================================
local function saveTx()
  if not tx or tx.state == "done" or tx.state == "failed" then store.write("tx.txt", ""); return end
  store.write("tx.txt", string.format("sid=%d\ndest=%d\nname=%s\npath=%s\nsize=%d\nn=%d\ncrc=%d\nhave=%d\n",
    tx.sid, tx.dest, tx.name, tx.path, tx.size, tx.n, tx.crc, tx.have))
end
-- Petite melodie de fin de transfert (envoi ET reception). Jouee depuis on_tick, un instant APRES l'affichage de
-- l'ecran de fin : device.rtttl() bloque ~0,6 s. Sur un firmware sans device.rtttl : simple bip.
local JINGLE = "tpix:d=16,o=6,b=160:c,e,g,8c7"
local jingleAt = nil
local function playJingle() jingleAt = now() + 250 end

local function endTx(title, lines, col)
  if tx then pix.close_read() end
  tx = nil
  store.write("tx.txt", "")
  resultTitle, resultLines, resultCol = title, lines, col
  go("result")
end

local function txInit(t)
  t.ser, t.acked, t.inWin = 0, -1, 0            -- serie en cours ; derniere serie accusee ; parts deja dans la serie
  t.retx, t.inRetx, t.sentSer, t.rcvset = {}, {}, {}, {}
  t.base, t.nextNew, t.sentMax, t.sentCount, t.paused = 0, 0, 0, 0, false
  t.W, t.span = winOf(t.n), spanOf(t.n)
  return t
end
local function isRcv(t, idx) return idx < t.base or t.rcvset[idx] == true end

-- Les deux prochaines parts a envoyer (sans rien consommer) : d'abord les renvois, puis les parts neuves,
-- sans depasser la zone que le bitmap d'un ACK peut decrire (base + span).
local function nextCands(t)
  local a, b
  for _, idx in ipairs(t.retx) do
    if not isRcv(t, idx) then
      if not a then a = idx else b = idx; return a, b end
    end
  end
  local lim = math.min(t.n, t.base + t.span)
  local i = math.max(t.nextNew, t.base)
  while i < lim do
    if not (isRcv(t, i) or t.sentSer[i] ~= nil or t.inRetx[i]) then
      if not a then a = i else b = i; return a, b end
    end
    i = i + 1
  end
  return a, b
end

local function startTx(dest, destName, path, name, size)
  local crc = pix.crc(path)
  local sz = pix.open_read(path)
  if not crc or not sz or sz ~= size then
    resultTitle, resultLines, resultCol = "Cannot read file", { "Check the SD card." }, C.err
    go("result"); return
  end
  tx = txInit({ sid = math.random(1, 65535), dest = dest, destName = destName, path = path, name = name,
         size = size, n = (size + PART - 1) // PART, crc = crc, state = "adv",
         have = 0, nextAdv = 0, advN = 0, polls = 0, deadline = 0, t0 = now() })
  if pix.stats then local _, r = pix.stats(); tx.refused0 = r end
  saveTx()
  go("sending")
end

local function txOnAck(from, sid, base, bm, ser)
  local t = tx
  if not t or from ~= t.dest or sid ~= t.sid then return end
  local tm = now()
  t.polls = 0
  t.lastAck = tm
  if t.state == "adv" then t.t0 = tm end        -- le chrono du transfert demarre a l'acceptation
  -- ce que le recepteur a deja (toujours valable, meme si l'ACK est en retard sur un plus recent)
  for b = 0, #bm * 8 - 1 do
    if bitAt(bm, b) then t.rcvset[base + 1 + b] = true end
  end
  local newer = base >= t.base
  if base > t.base then t.base = base end
  t.have = math.max(t.have, math.min(t.n, base + popcount(bm)))
  if base >= t.n then
    t.have = t.n
    t.state = "wait_ack"              -- tout est arrive : on attend le DONE (POLL si besoin)
    t.retx, t.carry = {}, nil
    t.deadline = tm + ACK_WAIT0
    dirty = true
    return
  end
  -- Quelles parts cet ACK couvre-t-il ? Celles envoyees dans sa serie ou avant. Les parts envoyees depuis
  -- (series suivantes, deja en vol) ne comptent pas comme perdues.
  local full = (ser == 254)
  local s
  if ser == 255 then s = -1
  elseif full then s = t.ser; t.acked = math.max(t.acked, t.ser - 1)
  else
    s = t.ser - ((t.ser - ser) % SER_MOD)
    t.acked = math.max(t.acked, s)
  end
  if newer and s >= 0 then
    local lim = math.min(t.n, base + t.span)
    for idx = base, lim - 1 do
      if not t.inRetx[idx] and not isRcv(t, idx) then
        local ss = t.sentSer[idx]
        if (ss ~= nil and ss <= s) or (full and ss == nil) then
          t.retx[#t.retx + 1] = idx
          t.inRetx[idx] = true
        end
      end
    end
  end
  for i = #t.retx, 1, -1 do                    -- renvois devenus inutiles
    if isRcv(t, t.retx[i]) then t.inRetx[t.retx[i]] = nil; table.remove(t.retx, i) end
  end
  if t.carry and isRcv(t, t.carry.idx) and not t.carry.last then t.carry = nil end
  if t.state == "adv" then
    t.state = "send"
  elseif t.state ~= "send" then
    if (t.ser - 1) - t.acked < 2 and nextCands(t) then t.state = "send"
    elseif t.state == "wait_ack" then t.deadline = tm + ACK_WAIT0 end
  end
  dirty = true
end

-- Le silence du mode poli ne s'applique QU'a cet appareil quand il envoie un fichier (jamais aux accuses d'un recepteur).
local lastPol = -1
local function applyPolite()
  if not pix.polite then return end
  local want = tx and politeMul() or 0
  if want ~= lastPol then pix.polite(want); lastPol = want end
end

local function txTick()
  local t = tx
  local tm = now()
  if pix.stats and t.refused0 then
    local _, refused, err = pix.stats()
    if err == 1 and refused > t.refused0 then
      endTx("No key for this node", { t.destName, "has not shared its public key,", "so nothing could be sent.", "Wait until it is heard, retry." }, C.warn)
      return
    end
  end
  if t.state ~= "adv" then
    local _, _, wS, pend = pix.tx_state()
    if wS > 5 and pend > 0 then t.paused = true end    -- le duty cycle a freine cet envoi : mesure de duree faussee
  end
  if t.state == "adv" then
    if tm >= t.nextAdv and #outq == 0 then
      ctl(t.dest, pkAdv(t))
      t.advN = t.advN + 1
      t.nextAdv = tm + math.min(ADV0 * (2 ^ math.min(t.advN - 1, 3)), ADV_MAX)
    end
  elseif t.state == "send" then
    if #outq > 0 then return end
    -- On enchaine les series sans attendre l'ACK de la precedente. On ne s'arrete que si, en arrivant a la
    -- demande d'ACK suivante, l'ACK d'avant n'est toujours pas la (2 series en vol au plus).
    while true do
      local pk = t.carry
      if not pk then
        local a, b = nextCands(t)
        if not a then break end
        local data = pix.read(a * PART, partLen(t.size, a))
        if not data then endTx("SD read error", { "File unreadable." }, C.err); return end
        local last = (t.inWin + 1 >= t.W) or (b == nil)
        if last then data = data .. string.char(t.ser % SER_MOD) end
        pk = { idx = a, last = last, data = pkData(last, t.sid, a, data) }
        t.carry = pk
      end
      if not pix.send(t.dest, pk.data, cfg.hops) then return end
      t.carry = nil
      local idx = pk.idx
      if t.retx[1] == idx then table.remove(t.retx, 1) else t.nextNew = idx + 1 end
      t.inRetx[idx] = nil
      t.sentSer[idx] = t.ser
      if idx + 1 > t.sentMax then t.sentMax = idx + 1 end
      t.sentCount = t.sentCount + 1
      t.inWin = t.inWin + 1
      dirty = true
      if pk.last then
        t.ser = t.ser + 1
        t.inWin = 0
        if (t.ser - 1) - t.acked >= 2 then t.state = "wait_idle"; return end
      end
    end
    t.state = "wait_idle"
  elseif t.state == "wait_idle" then
    local _, _, _, _, idle = pix.tx_state()
    if idle and #outq == 0 then
      t.state = "wait_ack"
      t.deadline = tm + math.min(ACK_WAIT0 * (1.5 ^ math.min(t.polls, 4)), ACK_WAIT_MAX)
    end
  elseif t.state == "wait_ack" then
    if tm >= t.deadline then
      t.polls = t.polls + 1
      ctl(t.dest, pkSimple(T_POLL, t.sid))
      t.state = "wait_idle"
      dirty = true
    end
  end
end

-- ======================================================================================
--  RECEPTEUR
-- ======================================================================================
local function saveRx()
  if not rx or rx.state ~= "recv" then store.write("rx.txt", ""); return end
  local bits = {}
  for i = 0, rx.n - 1 do bits[#bits + 1] = rx.have[i] and "1" or "0" end
  store.write("rx.txt", string.format("sid=%d\nfrom=%d\nname=%s\nsize=%d\nn=%d\ncrc=%d\npart=%s\nfname=%s\nbits=%s\n",
    rx.sid, rx.from, rx.name, rx.size, rx.n, rx.crc, rx.part, rx.fname or "", table.concat(bits)))
end

local function ackFor(r, ser)
  local bytes = {}
  for k = 0, spanOf(r.n) // 8 - 1 do
    local v = 0
    for b = 0, 7 do
      local idx = r.base + 1 + k * 8 + b
      if idx < r.n and r.have[idx] then v = v | (1 << b) end
    end
    bytes[#bytes + 1] = string.char(v)
  end
  return pkAck(r.sid, r.base, table.concat(bytes), ser)
end

local function endRx(title, lines, col)
  pix.wr_close()
  rx = nil
  store.write("rx.txt", "")
  resultTitle, resultLines, resultCol = title, lines, col
  go("result")
end

local function rxAccept()
  local r = rx
  if not r or r.state ~= "offer" then return end
  sdcard.mkdir(RX_DIR)                           -- sans effet si le dossier existe deja
  r.part = RX_DIR .. "/tpix_rx.part"
  if not pix.wr_open(r.part, r.size, false) then
    ctl(r.from, pkSimple(T_REJECT, r.sid))
    endRx("Cannot write", { "Check the SD card." }, C.err); return
  end
  r.state = "recv"
  r.have, r.cnt, r.base, r.lastRx = {}, 0, 0, now()
  r.t0 = now()
  saveRx()
  ctl(r.from, ackFor(r))
  go("receiving")
end

local function rxReject()
  if rx then ctl(rx.from, pkSimple(T_REJECT, rx.sid)) end
  rx = nil
  go("home")
end

local function rxFinish()
  local r = rx
  pix.wr_close()
  local crc = pix.crc(r.part)
  local ok = (crc == r.crc)
  local final = nil
  if ok then
    final = RX_DIR .. "/" .. uniqueName(r.fname or (nextRxName() .. ".jpg"))
    if not sdcard.move(r.part, final) then ok = false end
  end
  lastDone = { sid = r.sid, from = r.from, ok = ok }
  rx = nil
  ctl(r.from, pkDone(r.sid, ok))
  store.write("rx.txt", "")
  if ok then
    lastRecv = final
    playJingle()
    local l4 = "Saved in " .. RX_DIR .. "."
    resultTitle, resultLines, resultCol = "File received", { final, fmtSize(r.size) .. "  from " .. r.name,
                                         "Total time: " .. fmtClock((now() - r.t0) / 1000), l4 }, C.ok
  else
    sdcard.remove(r.part)
    resultTitle, resultLines, resultCol = "File corrupted", { "The check failed.", "Ask the sender to try again." }, C.err
  end
  go("result")
end

local function rxOnAdv(from, sid, size, n, psz, crc, fname)
  if rx and rx.sid == sid and rx.from == from then
    if rx.state == "recv" then ctl(from, ackFor(rx)) end           -- notre ACK s'est perdu
    return
  end
  if lastDone and lastDone.sid == sid and lastDone.from == from then
    ctl(from, pkDone(sid, lastDone.ok))                            -- notre DONE s'est perdu
    return
  end
  if psz ~= PART or size < 1 or size > MAX_RX or n ~= (size + PART - 1) // PART or (rx or tx) then
    ctl(from, pkSimple(T_REJECT, sid)); return
  end
  local name = string.format("!%08x", from)
  for _, nd in ipairs(pix.nodes()) do if nd.num == from then name = nd.name end end
  rx = { state = "offer", sid = sid, from = from, name = name, size = size, n = n, crc = crc, fname = cleanName(fname) }
  device.beep(true)
  go("incoming")
end

local function rxOnData(from, sid, idx, data, last)
  local r = rx
  if not r or r.state ~= "recv" or r.sid ~= sid or r.from ~= from then return end
  if idx >= r.n then return end
  local ser = 255
  if last then
    if #data ~= partLen(r.size, idx) + 1 then return end
    ser = data:byte(#data)                     -- la derniere part de chaque serie porte son numero
    data = data:sub(1, -2)
  elseif #data ~= partLen(r.size, idx) then return end
  r.lastRx = now()
  if not r.have[idx] then
    if not pix.write(idx * PART, data) then endRx("SD write error", { "Transfer stopped." }, C.err); return end
    r.have[idx] = true
    r.cnt = r.cnt + 1
    while r.base < r.n and r.have[r.base] do r.base = r.base + 1 end
    if r.cnt % 16 == 0 then pix.wr_sync(); saveRx() end
    dirty = true
  end
  if r.cnt >= r.n then rxFinish()
  elseif last then ctl(from, ackFor(r, ser)); r.previewDue = true end
end

-- ======================================================================================
--  RECEPTION DES PAQUETS
-- ======================================================================================
local function onCancel(from, sid)
  if tx and tx.sid == sid and tx.dest == from then
    endTx("Cancelled", { tx.destName .. " cancelled the transfer." }, C.warn)
  elseif rx and rx.sid == sid and rx.from == from then
    if rx.part then sdcard.remove(rx.part) end
    endRx("Cancelled", { rx.name .. " cancelled the transfer." }, C.warn)
  end
end

local function onPacket(from, s)
  if #s < 3 then return end
  local ty = s:byte(1)
  local last = (ty & 0x80) ~= 0
  ty = ty & 0x7F
  local sid = string.unpack("<H", s, 2)
  if ty == T_ADV then
    if #s >= 14 then
      local size, n, psz, crc = string.unpack("<I4HBi4", s, 4)
      local fname = nil
      if #s >= 16 then local okn, v = pcall(string.unpack, "<s1", s, 15); if okn then fname = v end end
      rxOnAdv(from, sid, size, n, psz, crc, fname)
    end
  elseif ty == T_ACK then
    if #s >= 7 then
      local okp, base, bm, ser = pcall(string.unpack, "<Hs1B", s, 4)
      if okp then txOnAck(from, sid, base, bm, ser) end
    end
  elseif ty == T_REJECT then
    if tx and tx.sid == sid and tx.dest == from then
      endTx("Not accepted", { tx.destName .. " refused the file", "or does not know this transfer." }, C.warn)
    end
  elseif ty == T_DATA then
    if #s > 5 then rxOnData(from, sid, string.unpack("<H", s, 4), s:sub(6), last) end
  elseif ty == T_POLL then
    if rx and rx.sid == sid and rx.from == from then
      if rx.state == "recv" then ctl(from, ackFor(rx, 254)) end
    elseif lastDone and lastDone.sid == sid and lastDone.from == from then
      ctl(from, pkDone(sid, lastDone.ok))
    else
      ctl(from, pkSimple(T_REJECT, sid))      -- on ne connait pas ce transfert
    end
  elseif ty == T_DONE then
    if #s >= 4 and tx and tx.sid == sid and tx.dest == from then
      if s:byte(4) == 1 then
        local el = (now() - tx.t0) / 1000
        local tpart = pix.airtime(PART + 5) / 1000
        if tx.n >= 40 and not tx.paused and politeMul() == 0 and tx.t0 > 0 and tx.sentCount >= tx.n then learnCal(el / (tx.n * tpart)) end
        local rate = (tx.sentCount > 0) and string.format("%.2f s per packet (air %.2f s)", el / tx.sentCount, tpart) or ""
        endTx("File sent", { tx.name .. "  (" .. fmtSize(tx.size) .. ")", "received by " .. tx.destName,
                              "Total time: " .. fmtClock(el), rate }, C.ok)
        playJingle()
      else
        endTx("Check failed", { "The file arrived damaged.", "Send it again." }, C.err)
      end
    end
  elseif ty == T_CANCEL then
    onCancel(from, sid)
  end
end

-- ======================================================================================
--  ECRANS
-- ======================================================================================
local function title(t, sub)
  lab(1, 12, 8, t, C.text)
  if sub then lab(2, 12, 30, fit(sub, 296), C.dim) else hideLab(2) end
end

local function cancelTx()
  if tx then
    ctl(tx.dest, pkSimple(T_CANCEL, tx.sid)); ctl(tx.dest, pkSimple(T_CANCEL, tx.sid)); flushOut()   -- 2x : un paquet peut se perdre (demi-duplex)
    pix.close_read(); tx = nil; store.write("tx.txt", "")
  end
  go("home")
end
local function cancelRx()
  if rx then
    ctl(rx.from, pkSimple(T_CANCEL, rx.sid)); ctl(rx.from, pkSimple(T_CANCEL, rx.sid)); flushOut()
    pix.wr_close(); if rx.part then sdcard.remove(rx.part) end
    rx = nil; store.write("rx.txt", "")
  end
  go("home")
end

-- Limite d'emission (duty cycle) : une bascule ON/OFF comme dans les reglages de T-UI. ON (vert, bouton a droite) =
-- limite de 10 % respectee ; OFF (gris, bouton a gauche) = limite ignoree (mode test). Meme bascule sur l'accueil,
-- l'envoi et la reception.
local function dutyButton(x, y, w, h)
  if not pix.duty_override then
    button(60, x, y, w, h, "Duty: reflash", C.surf2, function()
      resultTitle, resultLines, resultCol = "Firmware too old",
        { "This button needs the new", "T-Send firmware.", "Flash the T-Deck again." }, C.warn
      go("result")
    end)
    return
  end
  local on = not pix.duty_override()                 -- override = limite ignoree
  local SW, SH = 46, 24                              -- piste de la bascule
  local sx, sy = x + w - SW - 8, y + (h - SH) // 2
  bx(60, x, y, w, h, C.surf, 10)
  lab(61, x + 10, y + (h - 16) // 2, fit("Duty limit", sx - x - 14), C.text)
  bx(62, sx, sy, SW, SH, on and C.ok or C.surf2, SH // 2)
  bx(63, on and (sx + SW - SH + 3) or (sx + 3), sy + 3, SH - 6, SH - 6, 0xffffff, (SH - 6) // 2)
  hits[#hits + 1] = { x = x, y = y, w = w, h = h, fn = function()
    cfg.dc = not pix.duty_override()
    pix.duty_override(cfg.dc)
    saveCfg(); dirty = true
  end }
end

-- Mode poli : un bouton qui fait defiler off -> 50 % -> 25 % -> off (part maximale du temps d'antenne pendant l'envoi).
local function politeButton(id, x, y, w, h)
  if not pix.polite then
    button(id, x, y, w, h, "Polite mode: reflash", C.surf2, function()
      resultTitle, resultLines, resultCol = "Firmware too old",
        { "Polite mode needs the new", "T-Send firmware.", "Flash the T-Deck again." }, C.warn
      go("result")
    end)
    return
  end
  local txt = (cfg.polite == 0) and "Polite mode: off" or ("Polite mode: max " .. cfg.polite .. "% of air time")
  button(id, x, y, w, h, txt, (cfg.polite == 0) and C.surf2 or C.pri, function()
    cfg.polite = ({ [0] = 75, [75] = 50, [50] = 25, [25] = 0 })[cfg.polite]
    saveCfg(); dirty = true
  end)
end

-- Liste d'un dossier : ".." d'abord (sauf a la racine), puis les sous-dossiers ("/nom" comme les renvoie
-- sdcard.list), puis les fichiers (les plus recents/grands noms d'abord), tous types confondus.
local function joinDir(d, nm) if d == "/" then return "/" .. nm end return d .. "/" .. nm end
local function loadDir(dir)
  local raw = sdcard.list(dir)
  if not raw and dir ~= DIR then raw = sdcard.list("/"); dir = "/" end
  raw = raw or {}
  local dirs, fl = {}, {}
  for _, nm in ipairs(raw) do
    if nm:sub(1, 1) == "/" then
      if nm:sub(2, 2) ~= "." and nm ~= "/System Volume Information" then dirs[#dirs + 1] = nm end
    elseif nm:sub(1, 1) ~= "." and nm ~= "tpix_rx.part" then
      fl[#fl + 1] = nm
    end
  end
  table.sort(dirs)
  table.sort(fl, function(a, b) return a > b end)
  files = {}
  if dir ~= "/" then files[1] = ".." end
  for _, v in ipairs(dirs) do files[#files + 1] = v end
  for _, v in ipairs(fl) do files[#files + 1] = v end
  curDir = dir
  filePage, scrollY, sizeCache = 0, 0, {}
end

local function drawHome()
  title("T-Send", "Files over LoRa")
  local used, limit = pix.tx_state()
  lab(3, 12, 62, "Listening for incoming files", C.ok)
  local lim = (limit >= 100) and "none" or string.format("%d%%", math.floor(limit + 0.5))
  lab(4, 12, 86, string.format("Radio used: %.1f%% (max %s)", used, lim), C.dim)
  if lastRecv then lab(5, 12, 110, fit("Last received: " .. lastRecv:match("[^/]*$"), 296), C.dim) else hideLab(5) end
  button(10, 12, 140, 296, 44, "Send a file  (max " .. fmtSize(MAX_BYTES) .. ")", C.pri, function()
    loadDir(DIR)
    go("pickfile")
  end)
  local hopTxt = (cfg.hops == 0) and "Relays: off" or ("Relays: " .. cfg.hops .. " hop" .. (cfg.hops > 1 and "s" or ""))
  button(12, 12, 192, 144, 40, hopTxt, C.surf2, function()
    cfg.hops = (cfg.hops + 1) % 4; saveCfg(); dirty = true
  end)
  dutyButton(164, 192, 144, 40)
end

local PER = 5

-- ---- liste de photos : defilement au doigt, comme Gallery ----------------------------------------------------
local LIST_TOP, LIST_BOTTOM, ROW_H, VIS = 52, 202, 30, 6

local function isDirEntry(nm) return nm == ".." or nm:sub(1, 1) == "/" end
local function sizeOf(nm)
  local v = sizeCache[nm]
  if not v then v = sdcard.size(joinDir(curDir, nm)); sizeCache[nm] = v end
  return v
end
local function maxScroll() return math.max(0, #files * ROW_H - (LIST_BOTTOM - LIST_TOP)) end

local function openFile(nm)
  if isDirEntry(nm) then
    local target
    if nm == ".." then target = curDir:match("^(.*)/[^/]*$") or "/"; if target == "" then target = "/" end
    else target = joinDir(curDir, nm:sub(2)) end
    loadDir(target)
    go("pickfile")
    return
  end
  local size = sizeOf(nm)
  if size > MAX_BYTES then
    resultTitle, resultLines, resultCol = "File too big", { ((fmtSize(size) == fmtSize(MAX_BYTES)) and (size .. " bytes") or fmtSize(size)) .. " - the limit is " .. fmtSize(MAX_BYTES) .. ".", "For a photo, use the 1MP setting in Photo." }, C.warn
    go("result")
  elseif size > 0 then
    pick = { path = joinDir(curDir, nm), name = nm, size = size }
    nodes = pix.nodes(); nodePage = 0
    go("picknode")
  end
end

-- Dessine les lignes visibles a la position de defilement courante. Les fonds et les miniatures vont dans le
-- canvas (derriere les libelles) ; un libelle ne se decoupe pas : il est masque s'il n'est pas entierement visible.
local function drawRows()
  if canvasOn then canvas.rect(0, LIST_TOP, 320, LIST_BOTTOM - LIST_TOP, 0x000000) end
  thumbRows, thumbDone = {}, {}
  local top0 = scrollY // ROW_H
  local off = scrollY - top0 * ROW_H
  for i = 1, VIS + 1 do
    local nm = files[top0 + i]
    local id = 10 + i * 3
    local y = LIST_TOP + (i - 1) * ROW_H - off
    if nm and y < LIST_BOTTOM and y + 27 > LIST_TOP then
      local isDir = isDirEntry(nm)
      local size = isDir and 0 or sizeOf(nm)
      local tooBig = size > MAX_BYTES
      local tx0 = 14
      if canvasOn then
        canvas.rect(8, y, 304, 27, C.surf)
        canvas.rect(11, y + 1, THUMB, THUMB, isDir and 0x7a5c12 or 0x2c2c2e)   -- dossier : jaune ; fichier : miniature
        if not isDir and isJpg(nm) and y + 1 >= LIST_TOP and y + 1 + THUMB <= LIST_BOTTOM then
          thumbRows[#thumbRows + 1] = { path = joinDir(curDir, nm), x = 11, y = y + 1 }
        end
        tx0 = 41
      end
      local ty = y + 5
      if ty >= LIST_TOP and ty + 16 <= LIST_BOTTOM then
        local sz = isDir and "" or fmtSize(size)
        local shown = (nm == "..") and ".. (up)" or (isDir and (nm:sub(2) .. "/") or nm)
        lab(id + 1, tx0, ty, fit(shown, 296 - tw(sz) - tx0 - 4), (tooBig and C.dim) or (isDir and C.warn or C.text))
        if isDir then hideLab(id + 2) else lab(id + 2, 306 - tw(sz), ty, sz, tooBig and C.err or C.dim) end
      else
        hideLab(id + 1); hideLab(id + 2)
      end
    else
      hideLab(id + 1); hideLab(id + 2)
    end
  end
  if canvasOn then
    canvas.rect(0, 0, 320, LIST_TOP, 0x000000)
    canvas.rect(0, LIST_BOTTOM, 320, 240 - LIST_BOTTOM, 0x000000)
    canvas.flip()
  end
end

local function drawPickFile()
  title("Choose a file", fit(string.format("%s  -  max %s", curDir, fmtSize(MAX_BYTES)), 296))
  ensureCanvas()
  if canvasOn then canvas.clear(0x000000) end
  scrollY = math.max(0, math.min(scrollY, maxScroll()))
  drawRows()
  if #files == 0 or (#files == 1 and files[1] == "..") then lab(40, 12, 100, fit("No file in " .. curDir, 296), C.dim) else hideLab(40) end
  button(50, 8, 206, 96, 30, "Back", C.surf2, function() go("home") end)
  if #files > VIS then lab(52, 120, 212, "Slide to scroll", C.dim) else hideLab(52) end
end

local function drawPickNode()
  title("Send to...", "Nodes heard on the mesh")
  local first = nodePage * PER
  for i = 1, PER do
    local nd = nodes[first + i]
    local y = 54 + (i - 1) * 30
    local id = 10 + i * 3
    if nd then
      bx(id, 8, y, 304, 27, C.surf, 6)
      lab(id + 1, 14, y + 5, fit(nd.name, 200), C.text)
      local hasKey = (not pix.has_key) or pix.has_key(nd.num)
      local right, rcol = "", C.dim
      if not hasKey then right, rcol = "no key", C.err
      elseif nd.age and nd.age > 0 then right = fmtDur(nd.age) .. " ago" end
      if right ~= "" then lab(id + 2, 306 - tw(right), y + 5, right, rcol) else hideLab(id + 2) end
      hits[#hits + 1] = { x = 8, y = y, w = 304, h = 27, fn = function()
        if not hasKey then
          if pix.request_key then pix.request_key(nd.num) end
          local diag = ""
          if pix.key_state then
            local known, ksz = pix.key_state(nd.num)
            diag = string.format("db: %s, key size %d", known and "node known" or "node absent", ksz or 0)
          end
          resultTitle, resultLines, resultCol = "Key requested",
            { nd.name, "was asked for its public key.", "Wait about a minute, then open", "the list again.", diag }, C.warn
          go("result")
          return
        end
        pick.dest, pick.destName = nd.num, nd.name
        go("confirm")
      end }
    else
      screen.hide(id); hideLab(id + 1); hideLab(id + 2)
    end
  end
  if #nodes == 0 then lab(40, 12, 100, "No node heard yet.", C.dim) else hideLab(40) end
  button(50, 8, 206, 96, 30, "Back", C.surf2, function() go("pickfile") end)
  if nodePage > 0 then button(52, 112, 206, 96, 30, "Prev", C.surf2, function() nodePage = nodePage - 1; go("picknode") end) end
  if (nodePage + 1) * PER < #nodes then button(54, 216, 206, 96, 30, "Next", C.surf2, function() nodePage = nodePage + 1; go("picknode") end) end
end

local function drawConfirm()
  title("Send this file?")
  local parts = (pick.size + PART - 1) // PART
  local air, wall = estimate(parts)
  lab(3, 12, 36, fit(pick.name, 296), C.text)
  lab(4, 12, 58, fmtSize(pick.size) .. "  -  " .. parts .. " packets", C.dim)
  lab(5, 12, 80, fit("To: " .. pick.destName, 296), C.text)
  lab(6, 12, 104, "Air time: about " .. fmtDur(air), C.text)
  local _, limit = pix.tx_state()
  if politeMul() > 0 then
    lab(7, 12, 126, "Polite " .. cfg.polite .. "%: about " .. fmtDur(wall), C.warn)
  elseif limit < 100 and wall > air * 1.5 then
    lab(7, 12, 126, "Duty cycle " .. math.floor(limit + 0.5) .. "%: about " .. fmtDur(wall), C.warn)
  else
    lab(7, 12, 126, "Total: about " .. fmtDur(wall), C.warn)
  end
  lab(8, 12, 148, "Both T-Decks: keep the app open.", C.dim)   -- sinon le recepteur n'entend pas l'annonce
  politeButton(24, 12, 168, 296, 24)
  button(20, 12, 196, 140, 40, "Cancel", C.surf2, function() go("home") end)
  button(22, 168, 196, 140, 40, "Send", C.pri, function()
    startTx(pick.dest, pick.destName, pick.path, pick.name, pick.size)
  end)
end

local function drawSending()
  local t = tx
  if not t then go("home"); return end
  title("Sending", fit(t.name .. " to " .. t.destName, 296))
  -- La barre suit ce qui est PARTI ; "confirmed" = ce que le recepteur a deja accuse (il ne le fait
  -- qu'a la fin de chaque serie de 24 paquets, d'ou un retard normal sur son propre affichage).
  local used, limit, waitS, pending, idle = pix.tx_state()
  -- "sent" = vraiment parti sur l'air : on retire les paquets encore en file d'attente (ils attendent
  -- le duty cycle ou leur tour), sinon l'ecran annonce 211/211 alors que les derniers n'ont pas bouge.
  local shown = math.max(t.have, (t.sentMax or 0) - pending)
  local frac = shown / t.n
  bar(10, 12, 66, 296, 14, frac, C.pri)
  lab(12, 12, 88, string.format("%d / %d sent  (%d confirmed)", shown, t.n, t.have), C.text)
  local status, col = "", C.dim
  if t.state == "adv" then
    status = (t.advN == 0) and "Calling the other T-Deck..." or ("Waiting for an answer (" .. t.advN .. ")"); col = C.warn
  elseif waitS > 5 and pending > 0 then
    status = "Paused (duty cycle): " .. fmtDur(waitS); col = C.warn
  elseif (t.state == "wait_ack" or t.state == "wait_idle") and idle then
    -- vraiment au repos : file vide ET dernier paquet parti. Tant qu'il reste des paquets en file (jusqu'a 8),
    -- on est encore en train d'emettre, meme si toute la serie de 24 a deja ete confiee a la radio.
    status = (t.polls > 0) and ("No answer, asking again (" .. t.polls .. ")") or "Waiting for the receiver"
    if t.polls > 0 then col = C.warn end
  else
    status = (politeMul() > 0) and ("Sending...  (polite " .. cfg.polite .. "%)") or "Sending..."; col = C.pri
  end
  lab(13, 12, 112, fit(status, 296), col)
  local remain = t.n - t.have
  if t.state ~= "adv" and remain > 0 then
    local el = (now() - t.t0) / 1000
    local left
    if shown >= 24 and el >= 30 then
      left = (t.n - shown) * el / shown                  -- debit reellement observe depuis le debut
    else
      local _, wall = estimate(remain)
      left = wall
    end
    lab(14, 12, 136, "Elapsed " .. fmtClock(el) .. "  -  about " .. fmtDur(math.max(left, 3)) .. " left", C.dim)
  elseif t.state ~= "adv" then
    lab(14, 12, 136, "Elapsed " .. fmtClock((now() - t.t0) / 1000), C.dim)
  else
    hideLab(14)
  end
  lab(15, 12, 160, string.format("%s  -  radio %.1f%%  -  keep open", fmtSize(t.size), used), C.dim)
  button(20, 12, 196, 144, 40, "Cancel", C.err, cancelTx)
  dutyButton(164, 196, 144, 40)
end

local function drawReceiving()
  local r = rx
  if not r then go("home"); return end
  title("Receiving", fit((r.fname or "file") .. " from " .. r.name, 296))
  local jpg = isJpg(r.fname)                       -- l'apercu en direct n'a de sens que pour un JPEG
  local labW = jpg and (PV_X - 18) or 296
  local frac = r.cnt / r.n
  bar(10, 12, 66, 296, 14, frac, C.ok)
  lab(12, 12, 88, string.format("%d / %d packets  (%d%%)", r.cnt, r.n, math.floor(frac * 100)), C.text)
  local idle = math.floor((now() - r.lastRx) / 1000)
  lab(13, 12, 112, fit((idle < 60) and "Receiving..." or ("Nothing received for " .. fmtDur(idle)), labW), (idle < 60) and C.ok or C.warn)
  lab(14, 12, 136, fit("Elapsed " .. fmtClock((now() - r.t0) / 1000), labW), C.dim)
  lab(15, 12, 160, fit(fmtSize(r.size) .. "  -  keep open", labW), C.dim)
  -- Apercu en direct : le cadre est dessine UNE fois dans le canvas (qui est derriere les libelles et les
  -- boutons) ; l'image elle-meme est mise a jour dans on_tick apres chaque ACK.
  if jpg then ensureCanvas() end
  if jpg and canvasOn and not pvReady then
    canvas.clear(0x000000)
    canvas.rect(PV_X - 2, PV_Y - 2, PV_W + 4, PV_H + 4, C.surf2)
    canvas.rect(PV_X, PV_Y, PV_W, PV_H, 0x000000)
    canvas.flip()
    pvReady = true
    r.previewDue = r.base > 0                   -- reprise d'un transfert : montre ce qui est deja la
  end
  button(20, 12, 196, 144, 40, "Cancel", C.err, cancelRx)
  dutyButton(164, 196, 144, 40)
end

local function drawIncoming()
  local r = rx
  if not r then go("home"); return end
  title("Incoming file")
  lab(3, 12, 40, fit("From: " .. r.name, 296), C.text)
  lab(4, 12, 64, fmtSize(r.size) .. "  -  " .. r.n .. " packets", C.dim)
  lab(7, 12, 140, fit("File: " .. (r.fname or "(no name)"), 296), C.dim)
  local air, wall = estimate(r.n)
  lab(5, 12, 92, "Air time: about " .. fmtDur(air), C.text)
  local _, limit = pix.tx_state()
  if limit < 100 and wall > air * 1.5 then
    lab(6, 12, 116, "Duty cycle: about " .. fmtDur(wall), C.warn)
  else
    lab(6, 12, 116, "Total: about " .. fmtDur(wall), C.warn)
  end
  button(20, 12, 196, 140, 40, "Refuse", C.surf2, rxReject)
  button(22, 168, 196, 140, 40, "Accept", C.ok, rxAccept)
end

local function drawResult()
  title(resultTitle)
  for i = 1, 5 do
    local l = resultLines[i]
    if l then lab(2 + i, 12, 50 + (i - 1) * 24, fit(l, 296), (i == 1) and C.text or C.dim) else hideLab(2 + i) end
  end
  button(20, 12, 196, 296, 40, "OK", resultCol ~= 0 and resultCol or C.pri, function() go("home") end)
end

local function drawBoot()
  title("T-Send", "Starting...")
end

local function drawNoFw()
  title("T-Send", "Radio bridge missing")
  lab(3, 12, 60, "This firmware has no pix library.", C.warn)
  lab(4, 12, 84, "Flash the firmware that includes", C.dim)
  lab(5, 12, 104, "src/TDeckPix.cpp on both T-Decks.", C.dim)
end

local DRAW = { boot = drawBoot, home = drawHome, pickfile = drawPickFile, picknode = drawPickNode, confirm = drawConfirm,
               sending = drawSending, receiving = drawReceiving, incoming = drawIncoming,
               result = drawResult, nofw = drawNoFw }

local function render()
  dirty = false
  lastDraw = now()
  hits = {}
  local f = DRAW[scr]
  if f then f() end
end

-- ======================================================================================
--  CYCLE DE VIE
-- ======================================================================================
local function loadResume()
  -- Un envoi interrompu : on reprend en "interrogeant" le recepteur (POLL -> ACK -> la suite).
  local t = kv(store.read("tx.txt"))
  if t.sid and t.path and tonumber(t.size) then
    local size = tonumber(t.size)
    if pix.open_read(t.path) == size then
      tx = txInit({ sid = tonumber(t.sid), dest = tonumber(t.dest), destName = t.name or "?", path = t.path,
             name = t.path:match("[^/]*$"), size = size, n = tonumber(t.n), crc = tonumber(t.crc),
             state = "wait_ack", have = tonumber(t.have) or 0, nextAdv = 0,
             advN = 1, polls = 0, deadline = now() + 2000, t0 = now() })
      for _, nd in ipairs(pix.nodes()) do if nd.num == tx.dest then tx.destName = nd.name end end
      scr = "sending"
      return
    end
  end
  store.write("tx.txt", "")
  -- Une reception interrompue : on rouvre le fichier .part tel quel et on previent l'emetteur.
  local r = kv(store.read("rx.txt"))
  if r.sid and r.part and tonumber(r.size) and r.bits then
    local size, n = tonumber(r.size), tonumber(r.n)
    if #r.bits == n and pix.wr_open(r.part, size, true) then
      rx = { state = "recv", sid = tonumber(r.sid), from = tonumber(r.from), name = r.name or "?", size = size,
             n = n, crc = tonumber(r.crc), part = r.part, fname = (r.fname ~= "" and r.fname or nil), have = {}, cnt = 0, base = 0, lastRx = now(), t0 = now() }
      for i = 0, n - 1 do
        if r.bits:sub(i + 1, i + 1) == "1" then rx.have[i] = true; rx.cnt = rx.cnt + 1 end
      end
      while rx.base < n and rx.have[rx.base] do rx.base = rx.base + 1 end
      ctl(rx.from, ackFor(rx, 254))
      scr = "receiving"
      return
    end
  end
  store.write("rx.txt", "")
end

-- Demarrage en plusieurs etapes, UNE par tick (33 ms), au lieu de tout faire dans on_open :
-- l'ecran s'affiche tout de suite, et chaque etape laisse sa miette dans dbg.txt.
local BOOT = {
  { "pix.open", function()
      if not pix.open() then scr = "nofw"; boot = nil; clearUI(); dirty = true end
    end },
  { "cfg", function()
      math.randomseed(now()); loadCfg(); loadCal()
      if cfg.dc and pix.duty_override then pix.duty_override(true) end   -- mode test conserve d'une ouverture a l'autre
    end },
  { "nodes", function() nodes = pix.nodes() end },
  { "resume", function() loadResume() end },
  { "txstate", function() pix.tx_state() end },
}

function on_open()
  crumb("on_open")
  if type(pix) ~= "table" or not pix.open then scr = "nofw"; render(); return end
  scr = "boot"
  boot = 1
  render()
end

local function thumbTick()
  if not canvasOn then return end
  for _, r in ipairs(thumbRows) do
    if not thumbDone[r.path] then
      if sdcard.thumb_ready(r.path) then
        canvas.image(r.path, r.x, r.y, THUMB, THUMB)
        thumbDone[r.path] = true; canvas.flip(); return
      elseif sdcard.thumb_failed(r.path) then
        canvas.rect(r.x, r.y, THUMB, THUMB, 0x48484a)
        thumbDone[r.path] = true; canvas.flip(); return
      elseif sdcard.prewarm_thumb(r.path) then
        return                                   -- du vrai travail a ete fait/lance ce tick
      end
    end
  end
end

function on_tick(dt)
  if scr == "nofw" then return end
  if boot then
    local st = BOOT[boot]
    if st then
      -- On affiche le nom de l'etape, on laisse l'ecran se rafraichir (~0,3 s), PUIS on l'execute :
      -- si elle bloque, le nom reste affiche sur l'ecran gele.
      st[2]()
      if boot then boot = boot + 1 end
    else
      boot = nil
      crumb("boot:render")
      go(scr == "boot" and "home" or scr)
      render()
      crumb("ok")
    end
    return
  end
  for _ = 1, 4 do
    local from, s = pix.recv()
    if not from then break end
    onPacket(from, s)
  end
  flushOut()
  applyPolite()
  if tx then txTick() end
  if rx and rx.state == "recv" and scr == "receiving" and canvasOn and pvReady and pix.preview and isJpg(rx.fname) then
    -- L'apercu ne montre que le debut CONTINU recu (le decodeur JPEG s'arrete au premier trou) : on le
    -- rafraichit des que ce debut a avance d'au moins ~4 % (un paquet perdu le bloque jusqu'a son renvoi),
    -- et au plus toutes les 12 s car le decodage fige l'ecran 0,3 a 3 s.
    local adv = rx.base - (rx.pvBase or 0)
    local tn = now()
    if adv > 0 and (rx.previewDue or adv * PART >= math.max(3000, rx.size * 0.04)) and tn - (rx.pvT or -99999) >= 12000 then
      rx.previewDue = false
      rx.pvBase, rx.pvT = rx.base, tn
      pix.wr_sync()                                  -- ecrit sur la carte ce qui est encore en memoire
      local valid = math.min(rx.size, rx.base * PART)
      if valid >= 1500 and pix.preview(rx.part, valid, PV_X, PV_Y, PV_W, PV_H) then canvas.flip() end
    end
  end
  local t = now()
  if dirty or (t - lastDraw > 500 and (scr == "sending" or scr == "receiving" or scr == "home")) then render() end
  if scr == "pickfile" and not dirty and not listTouch and now() - lastScrollT > 300 then thumbTick() end
  if jingleAt and now() >= jingleAt and not dirty then   -- l'ecran de fin est deja affiche
    jingleAt = nil
    if device.rtttl then device.rtttl(JINGLE, 0.5) else device.beep(true) end
  end
end

function on_touch(x, y)
  if scr == "pickfile" and #files > 0 and y >= LIST_TOP and y < LIST_BOTTOM then
    listTouch = { y0 = y, s0 = scrollY, moved = false, idx = (scrollY + y - LIST_TOP) // ROW_H + 1 }
    return
  end
  for i = #hits, 1, -1 do
    local h = hits[i]
    if x >= h.x and x <= h.x + h.w and y >= h.y and y <= h.y + h.h then
      h.fn()
      return
    end
  end
end

function on_drag(x, y)
  local g = listTouch
  if scr ~= "pickfile" or not g then return end
  local dy = y - g.y0
  if not g.moved and math.abs(dy) > 8 then g.moved = true end
  if g.moved then
    local ns = math.max(0, math.min(maxScroll(), g.s0 - dy))
    if ns ~= scrollY then
      scrollY = ns
      lastScrollT = now()
      drawRows()
    end
  end
end

-- Un simple tap (le doigt n'a pas glisse) ouvre la photo ; un glissement ne fait que defiler.
function on_release(x, y)
  local g = listTouch
  listTouch = nil
  if scr == "pickfile" and g and not g.moved then
    local nm = files[g.idx]
    if nm then openFile(nm) end
  end
end

function on_close()
  if pix then
    if tx then saveTx() end
    if rx then pix.wr_sync(); saveRx() end
    if pix.polite then pix.polite(0) end
    pix.close()
  end
end
