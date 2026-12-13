-- T-Gallery — visionneuse photo/video pour la carte micro SD du T-Deck.
-- A copier sur la carte SD : /apps/t-gallery/main.lua
--
-- Parcourt n'importe quel dossier de la carte (par defaut /DCIM, la ou
-- l'appli "photo" enregistre ses JPEG), affiche JPEG/PNG/BMP en plein ecran, et
-- lit les videos au format Motion-JPEG dans un conteneur .avi.
--
-- CE QUE CA NE FAIT PAS, ET POURQUOI : pas de son, pas de vrai codec H.264/MP4.
-- Le T-Deck n'a pas de decodeur video materiel — decoder de la video, c'est
-- decoder une image JPEG a chaque frame, en logiciel, sur un microcontroleur.
-- Une .avi Motion-JPEG petite et sobre est donc la seule chose "video" qui a
-- une chance de rester fluide ici. Pour en fabriquer une a partir de n'importe
-- quelle video, sur un ordinateur avec ffmpeg :
--
--   ffmpeg -i entree.mp4 -vf "scale=320:240" -r 8 -c:v mjpeg -q:v 5 -an sortie.avi
--
-- (320x240 = plein ecran T-Deck, 8 images/seconde, qualite JPEG moyenne, -an =
-- sans son. Descendre encore la resolution/le framerate si la lecture saccade.)
--
-- Utilise sdcard.list / canvas.image / canvas.view_* / video.* — voir
-- src/TDeckLua.cpp et lib/meshtastic-device-ui/source/graphics/TFT/GalleryBridge.cpp.
--
-- LISTE A DEFILEMENT + MINIATURES (v2) : la pagination par pages a ete remplacee
-- par une liste qu'on fait defiler au doigt. Les vignettes sont de VRAIES photos
-- decodees en JPEG — sur ce microcontroleur, decoder une vignette prend a peu
-- pres aussi longtemps que decoder la photo en plein ecran (le decodage JPEG
-- coute surtout a l'etape "entropie", que la taille de sortie ne raccourcit
-- presque pas). Donc les vignettes n'apparaissent PAS instantanement : elles se
-- dessinent une par une, juste apres qu'on arrete de faire defiler la liste,
-- pour ne jamais bloquer le geste de defilement lui-meme.
--
-- VISIONNEUSE : fleches + glissement au doigt pour changer de photo, boutons
-- -/+ discrets pour zoomer, et glissement au doigt pour se deplacer une fois
-- zoome. canvas.view_open() decode la photo UNE fois ; chaque pas de zoom/
-- deplacement ne fait plus que recadrer ce qui est deja decode (canvas.view_draw),
-- ce qui reste rapide meme pendant un glissement continu.
--
-- v19 :
--   - Delete confirmation: the big centered "Tap to confirm" message is now itself a valid
--     confirm target (in addition to the small "Confirm?" button in the corner) — it was
--     confusing that tapping the text that says "tap to confirm" didn't actually do anything.
--   - Pan while zoomed + rotated: dragging was mapped straight from screen dx/dy onto the
--     image's own (unrotated) coordinates, which only lines up at rotation 0 — at 90/180/270
--     the drag direction looked wrong/swapped. Fixed with a rotation-aware mapping, see
--     on_drag()'s "view" branch.
--   - Info text (file size + resolution, id 63) and the "n/total" counter (id 52) switched
--     from gray to white for readability.
--
-- v11 : canvas.view_open() essaie d'abord un aperçu plein-ecran mis en cache (cote
-- firmware — voir GalleryBridge.cpp) avant de redecoder le JPEG en entier ; le
-- zoom declenche le decodage haute resolution seulement au moment ou on en a
-- besoin. Cote Lua ca ne change rien a l'usage — juste plus rapide pour ouvrir/
-- balayer, un peu plus lent la toute premiere fois qu'on zoome sur une photo.
-- Ajout aussi d'un bouton "Suppr" dans la visionneuse (photo ou video) — un
-- premier tap arme la suppression, il faut confirmer dans les DELETE_CONFIRM_MS
-- qui suivent, sinon ça se desarme tout seul (pas de suppression accidentelle
-- sur un tap perdu).

local ROOT = "/"
local DEFAULT_PATH = "/DCIM" -- 2026-10-30 : ou l'appli Photo enregistre desormais (racine de la carte SD)

-- ---- geometrie de la liste --------------------------------------------------------
local ROW_H = 34
local ICON = 24
local LIST_TOP = 28       -- bandeau du haut : chemin a gauche, "SD /" a droite
local LIST_BOTTOM = 240      -- bas de l'ecran : le dernier fichier finit pile au bord, plus de « fantome » dessous
-- 2026-10-30 : panneau de boutons a droite, sous "SD /" : "Add folder" puis "Delete folder" (2 lignes
-- chacun). Les noms de fichiers sont raccourcis (NAME_MAX_PX) pour ne jamais passer sous ce panneau.
local PANEL_X, PANEL_BOTTOM = 238, 76
local ADD_Y = 34                -- "+ Add / folder" (le dossier se supprime par appui long, plus de bouton dedie)
local MOVEHERE_Y = 34           -- selecteur de destination : "Move here", sous "Cancel"
local NAME_MAX_PX = PANEL_X - 42 - 4
local VISIBLE_ROWS = 7
local TAP_HOLDOFF_MS = 150   -- delai avant d'ouvrir une ligne, pour laisser une chance a un glissement

-- ---- geometrie de la visionneuse ---------------------------------------------------
-- 2026-10-30 : 5 paliers. 3.0 = NOUVEAU, entre 2.0 et 4.0 : fenetre decodee a demi-resolution
-- (1 pixel ecran = 2 pixels du fichier) ; 4.0 reste le 1:1 natif. Voir "native detail" dans
-- tdeck_gallery_view_draw() (GalleryBridge.cpp).
local ZOOM_LEVELS = {1.0, 1.5, 2.0, 3.0, 4.0} -- v9: 1.0/1.5/2.0 chosen to match kMaxScratchW/H
                                     -- in GalleryBridge.cpp (640x480: 640/2=320, 480/2=240).
                                     -- In practice the "upgrade to full resolution" decode
                                     -- often lands BELOW 640x480 (coarse JPEG scale steps
                                     -- don't divide evenly into most real capture
                                     -- resolutions), so tdeck_gallery_view_draw() silently
                                     -- clamps zoom to whatever the actually-decoded
                                     -- resolution supports without upscaling -- the 2.0 step
                                     -- may show less magnification than its label suggests
                                     -- on some photos, rather than a blurry upscale.
                                     -- v22: 4.0 is a DIFFERENT mechanism, not just "more of
                                     -- the same" -- crosses GalleryBridge.cpp's
                                     -- kNativeDetailZoomThreshold, which decodes a real
                                     -- native-resolution WINDOW around the pan position
                                     -- instead of the whole photo (see
                                     -- decodeJpegRoiFromFile() there), for photos where even
                                     -- the 2.0 step's downscaled whole-image detail isn't
                                     -- enough to read small text -- confirmed against a real
                                     -- photo where this was the case.
local SWIPE_THRESHOLD = 46
local DELETE_CONFIRM_MS = 10000 -- la boite "Delete this file? Yes/No" se referme toute seule apres ce delai

local mode = "browse" -- "browse" | "view" | "video"
local curPath = DEFAULT_PATH
local entries = {} -- ce qu'on affiche dans le dossier courant (".." + dossiers + fichiers media)

-- defilement de la liste
local scrollY = 0
local listTouchActive = false
local listDragStartY, listDragStartScroll = 0, 0
local listDragMoved = false
local pendingOpenIdx = nil
local pendingOpenTime = 0
local lastScrollChangeTime = 0
local SCROLL_QUIET_MS = 250 -- delai sans mouvement avant de charger les vignettes (voir on_tick)
local slotHourglass = {} -- slotHourglass[i] = chemin pour lequel le sablier est deja dessine au slot i
local slotThumbPath = {} -- slotThumbPath[i] = chemin dont la VRAIE vignette est dessinee au slot i
local fallbackTried = {} -- chemins deja retentes par decodage direct apres un echec d'arriere-plan (voir renderPendingThumbnail)
local prewarmIdx = 1 -- v21: curseur de pre-generation des miniatures en arriere-plan, voir prewarmNextThumbnail()

local viewFiles = {} -- fichiers media du dossier en cours de visionnage (pour precedent/suivant)
local viewIndex = 1

-- zoom/deplacement de la visionneuse
local zoomIndex = 1
local panCx, panCy = 0.5, 0.5
local rotation = 0 -- v15: 0/1/2/3 = 0/90/180/270 CW, cycled by the "Rotate" button, reset per photo
local viewerDragActive = false
local viewerDragStartX, viewerDragStartY = 0, 0
local viewerPanStartCx, viewerPanStartCy = 0.5, 0.5
local viewerSwipeFired = false

local videoPath = nil
local videoPlaying = true
local videoMsUntilNext = 0
local videoMsPerFrame = 100
local videoTapPending = false -- v11: distingue tap (pause/lecture) de glissement (fichier suivant), meme delai que TAP_HOLDOFF_MS
local videoTapTime = 0

-- v11: suppression du fichier affiche (photo ou video) — bouton "Suppr" arme/confirme
local deleteArmed = false
local deleteArmTime = 0

-- 2026-10-29 : vue plein ecran sans texte (tap au milieu), rotation memorisee dans le
-- fichier, nouveau dossier, deplacement de fichier.
local chromeHidden = false      -- true = tous les textes/boutons de la visionneuse sont caches
local viewerTapCandidate = false -- le geste en cours pourrait etre un simple tap au milieu
local viewerInfoText = ""       -- "123 KB . 3MP" de la photo affichee (redessine par drawChrome)
local viewerImageOk = false     -- la photo affichee a ete decodee (sinon pas de bouton Rotate)
local viewerPhotoPath = nil     -- chemin de la photo actuellement affichee (pour memoriser la rotation)
local rotationBase = 0          -- rotation deja presente dans le fichier (EXIF 90/270) a l'ouverture
-- 2026-11-20 : bouton "Convert" (copie reduite de la photo : 2MP / 1MP / 320x240)
local CV = {options = {}, open = false}  -- etat + constantes du bouton/dialogue Convert (une seule locale : limite Lua de 200)
local newFolderText = ""        -- texte en cours de saisie (modes "newfolder" et "rename")
local entryMax = 24             -- longueur max du texte saisi
local entryTitle, entrySub, entryOk = "", "", "OK" -- textes de l'ecran de saisie
-- Fichier sur lequel porte l'action en cours (Rename / Move / Delete / Rotate), que l'action
-- vienne de la visionneuse (boutons de droite) ou de la liste (menu d'appui long) :
local actFolder, actName, actIndex, actFromViewer = nil, nil, 1, false
local actIsDir = false            -- l'action en cours porte sur un DOSSIER (actName = nom sans "/")
local LONG_PRESS_MS = 600       -- appui long sur un fichier de la liste -> menu d'actions

-- ---- petits utilitaires de chemin/texte ----------------------------------------

local function isDir(name) return name:sub(1, 1) == "/" end

local function isImage(name)
  local n = name:lower()
  return n:match("%.jpe?g$") or n:match("%.png$") or n:match("%.bmp$")
end

-- Fichiers video reconnus dans la liste, meme ceux qu'on ne sait pas lire — mieux vaut
-- les montrer avec un message clair que les faire disparaitre comme si le fichier
-- n'existait pas (voir isPlayableVideo() et le commentaire d'en-tete sur le format video).
local function isVideo(name)
  return name:lower():match("%.avi$") or name:lower():match("%.mp4$")
      or name:lower():match("%.mov$") or name:lower():match("%.mkv$")
      or name:lower():match("%.webm$")
end

local function isPlayableVideo(name)
  return name:lower():match("%.avi$") ~= nil
end

local function joinPath(base, name) -- `name` sans le "/" marqueur de dossier
  if base == "/" then return "/" .. name end
  return base .. "/" .. name
end

local function parentOf(path)
  if path == "/" then return "/" end
  local trimmed = path:match("^(.*)/[^/]+$")
  if not trimmed or trimmed == "" then return "/" end
  return trimmed
end

local function truncate(s, n)
  if #s <= n then return s end
  return "..." .. s:sub(#s - n + 4)
end

-- 2026-10-30 : largeur estimee (en pixels) d'un texte, police des libelles = Montserrat ~16 px
-- (largeurs d'avance en 1/1000 d'em). Sert a CENTRER / ALIGNER A DROITE des libelles et a verifier
-- qu'un nom ne depasse pas de son cadre. Estimation : a ajuster si un mot est decale a l'ecran.
local GLYPH_W = {
  a=582, b=635, c=546, d=635, e=593, f=345, g=635, h=637, i=270, j=270, k=582, l=270, m=982,
  n=637, o=629, p=635, q=635, r=399, s=505, t=366, u=637, v=546, w=862, x=539, y=546, z=497,
  [" "]=280, ["+"]=570, ["."]=285, ["_"]=500, ["-"]=380, ["/"]=380, ["("]=360, [")"]=360,
}
local function textWidth(s)
  local total = 0
  for i = 1, #s do
    local ch = s:sub(i, i)
    local w = GLYPH_W[ch]
    if not w then
      if ch:match("%d") then w = 650
      elseif ch:match("%u") then w = 740
      else w = 600 end
    end
    total = total + w
  end
  return math.floor(total * 16 / 1000 + 0.5)
end

-- Raccourcit `s` (en gardant le debut, suivi de "...") pour qu'il tienne dans maxPx pixels.
local function fitText(s, maxPx)
  if textWidth(s) <= maxPx then return s end
  local n = #s
  while n > 1 and textWidth(s:sub(1, n) .. "...") > maxPx do n = n - 1 end
  return s:sub(1, n) .. "..."
end

-- v15: file size + capture-resolution readout shown alongside an opened photo (replaces the
-- old temporary decode-timing diagnostics). KNOWN_RESOLUTIONS matches the exact framesizes
-- the Photo app captures at (esp32s3_ov3660_uart_camera.ino: QXGA/UXGA/XGA) plus the older
-- OV5640-board sizes (QSXGA/UXGA), so photos taken on either camera board still get a label.
local KNOWN_RESOLUTIONS = {
  ["2592x1944"] = "5MP", -- old OV5640 board, high tier
  ["2048x1536"] = "3MP", -- current OV3660 board, high tier
  ["1600x1200"] = "2MP", -- both boards, mid tier
  ["1024x768"]  = "1MP", -- current OV3660 board, low tier
}

local function formatFileSize(bytes)
  if not bytes or bytes <= 0 then return nil end
  if bytes >= 1024 * 1024 then
    return string.format("%.1f MB", bytes / (1024 * 1024))
  end
  return math.floor(bytes / 1024 + 0.5) .. " KB"
end

local function photoInfoLine(path)
  local size = formatFileSize(sdcard.size(path))
  local w, h = canvas.image_dims()
  local res = w and KNOWN_RESOLUTIONS[w .. "x" .. h]
  if res then
    res = res .. " " .. w .. "x" .. h -- 2026-10-30 : « 3MP 2048x1536 » (format en pixels en plus du libelle)
  elseif w and w > 0 and h > 0 then
    -- portrait crop (e.g. 1152x1536) or a photo from elsewhere: show the real size, not nothing
    res = w .. "x" .. h
  end
  if size and res then return size .. " . " .. res end
  return size or res or ""
end

-- 2026-11-20 : formats de conversion ("Convert"). On ne propose que des formats STRICTEMENT plus
-- petits que la photo (une 1MP 1024x768 ne se voit proposer que 320x240). Le cadre cible est
-- retourne pour une photo en portrait (la copie garde les proportions : on tient dans le cadre).
CV.targets = {
  {tag = "2MP",     w = 1600, h = 1200},
  {tag = "1MP",     w = 1024, h = 768},
  {tag = "QVGA",    w = 320,  h = 240},
}
CV.quality = 85

function CV.fitDims(sw, sh, tw, th)
  if sh > sw then tw, th = th, tw end
  local s = math.min(tw / sw, th / sh)
  return math.floor(sw * s + 0.5), math.floor(sh * s + 0.5), s
end

-- Appele une fois la photo ouverte (canvas.image_dims() = taille native du JPEG affiche).
function CV.computeConvertOptions(name)
  local opts = {}
  if not name or not name:lower():match("%.jpe?g$") then return opts end
  local w, h = canvas.image_dims()
  if not w or w <= 0 or not h or h <= 0 then return opts end
  for _, t in ipairs(CV.targets) do
    local dw, dh, s = CV.fitDims(w, h, t.w, t.h)
    if s < 0.98 and dw >= 16 and dh >= 16 then
      local size = dw .. "x" .. dh
      table.insert(opts, {tag = t.tag, w = dw, h = dh,
                          label = t.tag .. "  " .. size}) -- "2MP  1600x1200", "QVGA  320x240" ; la copie s'appelle <nom>_<tag>.jpg
    end
  end
  return opts
end

-- ---- chargement d'un dossier ----------------------------------------------------

local function loadFolder(path)
  local raw = sdcard.list(path)
  if not raw then
    if path ~= ROOT then return loadFolder(ROOT) end
    curPath = ROOT
    entries = {}
    scrollY = 0
    return false
  end
  curPath = path

  local dirs, files = {}, {}
  for _, name in ipairs(raw) do
    if isDir(name) then
      table.insert(dirs, name)
    elseif isImage(name) or isVideo(name) then
      table.insert(files, name) -- les autres fichiers (.txt, .ver...) restent caches
    end
  end
  table.sort(dirs, function(a, b) return a:lower() < b:lower() end)
  -- 2026-10-30 : photos de la plus RECENTE a la plus ancienne. Pas de date de fichier dans l'API,
  -- mais les noms "photo_000123.jpg" sont numerotes dans l'ordre de prise -> tri decroissant.
  table.sort(files, function(a, b) return a:lower() > b:lower() end)

  entries = {}
  if path ~= ROOT then table.insert(entries, "..") end
  for _, d in ipairs(dirs) do table.insert(entries, d) end
  for _, f in ipairs(files) do table.insert(entries, f) end
  scrollY = 0
  prewarmIdx = 1 -- v21: new folder, new list — restart the background warm-up scan from the top
  return true
end

-- ---- ecran "liste" : defilement + vignettes --------------------------------------

local function hideBrowse()
  screen.hide(1); screen.hide(2); screen.hide(3); screen.hide(4); screen.hide(8)
  screen.hide(17); screen.hide(18)
  for i = 1, VISIBLE_ROWS do screen.hide(9 + i) end
end

-- Selecteur de destination (mode "movepick") : meme liste que le mode normal, mais seulement
-- ".." + les sous-dossiers (pas les fichiers, pas les dossiers caches comme .thumbs).
local function loadFolderDirsOnly(path)
  local ok = loadFolder(path)
  local only = {}
  for _, name in ipairs(entries) do
    if name == ".." or (isDir(name) and name:sub(2, 2) ~= ".") then table.insert(only, name) end
  end
  entries = only
  return ok
end

local function maxScroll()
  local total = #entries * ROW_H
  local visible = LIST_BOTTOM - LIST_TOP
  return math.max(0, total - visible)
end

local function clampScroll()
  local mx = maxScroll()
  if scrollY > mx then scrollY = mx end
  if scrollY < 0 then scrollY = 0 end
end

-- Sablier = celui de l'app T-Voc (deux bouchons, deux ampoules a paliers, sable qui coule), dessine avec
-- canvas.rect (pas de glyphe Unicode : la police embarquee ne couvre que l'ASCII). Signale qu'un decodage /
-- une conversion est en cours et que l'attente est normale, pas un blocage. Utilise en plein ecran
-- (visionneuse, Convert) et en miniature (une ligne de la liste). (cx, cy) = centre, `size` = hauteur en
-- pixels (53 = taille native de T-Voc), p = avancement du sable 0..1 (fige : ces attentes bloquent l'ecran).
local function drawHourglass(cx, cy, size, p)
  p = p or 0.4
  local s = size / 53
  local function R(x, y, w, h, c) -- coordonnees natives T-Voc (x relatif au centre, y depuis le haut)
    local x0, y0 = math.floor(x * s + 0.5), math.floor(y * s + 0.5)
    local x1, y1 = math.floor((x + w) * s + 0.5), math.floor((y + h) * s + 0.5)
    canvas.rect(cx + x0, cy - size // 2 + y0, math.max(1, x1 - x0), math.max(1, y1 - y0), c)
  end
  local GL, SAND, CAP = 0x5a5a5e, 0xffb020, 0xe6e0e9
  local W = {28, 24, 18, 12, 6}
  local yT, yN, yB = 5, 25, 28
  R(-17, 0, 34, 5, CAP)
  R(-17, yB + 20, 34, 5, CAP)
  for i = 1, 5 do R(-(W[i] // 2), yT + (i - 1) * 4, W[i], 4, GL) end
  R(-2, yN, 4, 3, GL)
  for i = 1, 5 do R(-(W[6 - i] // 2), yB + (i - 1) * 4, W[6 - i], 4, GL) end
  local top, bot = math.ceil(5 * (1 - p) - 0.001), math.ceil(5 * p - 0.001)
  for i = 1, 5 do
    local w = math.max(2, W[i] - 6)
    R(-(w // 2), yT + (i - 1) * 4, w, 4, (i > 5 - top) and SAND or GL)
  end
  for i = 1, 5 do
    local w = math.max(2, W[6 - i] - 6)
    R(-(w // 2), yB + (i - 1) * 4, w, 4, (i > 5 - bot) and SAND or GL)
  end
  local sy = yB + (5 - bot) * 4
  R(-1, yN - 2, 2, math.max(1, sy - yN + 3), (p > 0 and p < 1) and SAND or GL)
end

-- v24 : marque "illisible" pour une vignette dont le decodage a vraiment echoue (voir
-- sdcard.thumb_failed() / writeThumbFailMarker() dans GalleryBridge.cpp — le plus souvent une
-- photo importee d'ailleurs en JPEG progressif, un format que ce firmware ne sait pas
-- decoder). Point d'exclamation, deliberement different du sablier (qui veut dire "ca arrive
-- bientot") pour que l'utilisateur comprenne que CETTE vignette-la ne se generera jamais,
-- plutot que de la confondre avec un chargement qui traine.
local WARN_RED = 0xff453a
local function drawUnreadableMark(cx, cy, size, color)
  local barW = math.max(2, math.floor(size * 0.18))
  local barH = math.floor(size * 0.5)
  canvas.rect(cx - barW // 2, cy - size // 2, barW, barH, color)
  canvas.rect(cx - barW // 2, cy - size // 2 + barH + math.max(2, barW), barW, barW, color)
end

-- Icone bon marche (pas de decodage) : dossier, video, ou fond neutre en attendant
-- la vraie vignette d'une image.
local function drawRowIcon(px, py, name)
  if name == ".." or isDir(name) then
    canvas.rect(px, py + 7, ICON, ICON - 9, 0xffd60a)
    canvas.rect(px, py + 3, 11, 6, 0xffd60a)
  elseif isVideo(name) then
    canvas.rect(px, py, ICON, ICON, isPlayableVideo(name) and 0x30d5c8 or 0x48484a)
  else
    canvas.rect(px, py, ICON, ICON, 0x2c2c2e)
  end
end

-- Redessine tout ce qui est bon marche pour la fenetre actuellement visible : le
-- fond, les icones/vignettes-placeholder, et les libelles de nom de fichier. Les
-- VRAIES vignettes (decodage JPEG) sont laissees a renderPendingThumbnail(), qui
-- ne s'execute qu'une fois le defilement arrete — voir le commentaire d'en-tete.
-- Les icones/vignettes sont dessinees dans le canvas (non decoupees) : une ligne a moitie sortie
-- debordait sur le bandeau du haut. On repeint le bandeau (et le bas de l'ecran) en noir APRES
-- chaque dessin d'icone ; les textes du bandeau sont des libelles, ils restent au-dessus.
local function maskListEdges()
  canvas.rect(0, 0, 320, LIST_TOP, 0x000000)
  if LIST_BOTTOM < 240 then canvas.rect(0, LIST_BOTTOM, 320, 240 - LIST_BOTTOM, 0x000000) end
end

local function renderVisibleRows()
  clampScroll()
  canvas.rect(0, LIST_TOP, 320, 240 - LIST_TOP, 0x000000)
  slotThumbPath = {}
  slotHourglass = {}

  local topIndex0 = math.floor(scrollY / ROW_H) -- 0-based
  local rowOffset = scrollY - topIndex0 * ROW_H

  for i = 1, VISIBLE_ROWS do
    local idx = topIndex0 + i -- entries[idx], 1-based
    local name = entries[idx]
    local id = 9 + i
    local rowY = LIST_TOP + (i - 1) * ROW_H - rowOffset
    local ty = rowY + (ROW_H - 16) // 2
    if not name or rowY > LIST_BOTTOM or rowY < LIST_TOP - ROW_H then
      screen.label(id, 10, -40, "", 0xffffff) -- hors-champ : pas la peine d'afficher
    else
      drawRowIcon(10, rowY + (ROW_H - ICON) // 2, name)
      if ty < LIST_TOP then
        screen.label(id, 10, -40, "", 0xffffff) -- texte a moitie sous le bandeau : cache (un libelle ne se decoupe pas)
      elseif name == ".." then
        screen.label(id, 42, ty, "... (parent directory)", 0xffd60a)
      elseif isDir(name) then
        screen.label(id, 42, ty, fitText(name:sub(2), mode == "movepick" and 175 or NAME_MAX_PX), 0xffd60a)
      elseif isVideo(name) then
        -- teal = lisible (.avi Motion-JPEG) ; gris = vu mais pas lisible (voir isPlayableVideo)
        screen.label(id, 42, ty, fitText(name, NAME_MAX_PX), isPlayableVideo(name) and 0x30d5c8 or 0x6e6e73)
      else
        screen.label(id, 42, ty, fitText(name, NAME_MAX_PX), 0xffffff)
      end
    end
  end

  if #entries == 0 then
    screen.label(8, 14, LIST_TOP + 8, "(dossier vide)", 0x6e6e73)
  else
    screen.hide(8)
  end
  maskListEdges()
  canvas.flip()
end

-- v22: le decodage JPEG lui-meme tourne maintenant sur le second coeur (sdcard.
-- prewarm_thumb, voir le long commentaire dans GalleryBridge.cpp) — cette fonction ne
-- bloque donc plus jamais pour un decodage. Pour une vignette pas encore en cache : sablier
-- + sdcard.prewarm_thumb(path) pour demarrer/faire avancer le travail en tache de fond
-- (quelques microsecondes, jamais un vrai decodage ici). Une fois sdcard.thumb_ready(path)
-- vrai (verif SD bon marche, pas de decodage), canvas.image() devient un hit de cache quasi
-- instantane — c'est SEULEMENT a ce moment-la qu'on l'appelle.
local function renderPendingThumbnail()
  local topIndex0 = math.floor(scrollY / ROW_H)
  local rowOffset = scrollY - topIndex0 * ROW_H
  for i = 1, VISIBLE_ROWS do
    local idx = topIndex0 + i
    local name = entries[idx]
    if name and name ~= ".." and not isDir(name) and not isVideo(name) and isImage(name) then
      local rowY = LIST_TOP + (i - 1) * ROW_H - rowOffset
      if rowY >= LIST_TOP - ROW_H and rowY <= LIST_BOTTOM then
        local path = joinPath(curPath, name)
        if slotThumbPath[i] ~= path then
          local iconY = rowY + (ROW_H - ICON) // 2
          if sdcard.thumb_ready(path) then
            -- deja en cache (ou vient tout juste de finir en tache de fond) : lecture rapide
            canvas.image(path, 10, iconY, ICON, ICON)
            slotThumbPath[i] = path
            maskListEdges()
            canvas.flip()
          elseif sdcard.thumb_failed(path) then
            -- v24 : decodage deja tente et vraiment echoue (JPEG progressif, la plupart du
            -- temps une photo importee d'ailleurs) — ne redemandera plus jamais, donc on
            -- marque ce slot fait tout de suite, comme le cas "pret" ci-dessus.
            -- 2026-10-30 : FILET — avant d'afficher le point d'exclamation, UNE tentative de decodage
            -- direct (meme chemin que la visionneuse, sur le coeur principal : plus lent, quelques
            -- secondes, mais il lit des photos que le decodage d'arriere-plan refuse). Reussi -> la
            -- vignette est mise en cache et affichee normalement ; sinon le « ! » reste.
            local shown = false
            if not fallbackTried[path] and not listTouchActive and iconY >= LIST_TOP and iconY + ICON <= 240 then
              fallbackTried[path] = true
              if canvas.image(path, 10, iconY, ICON, ICON) and sdcard.thumb_ready(path) then
                shown = true
              end
            end
            if not shown then
              canvas.rect(10, iconY, ICON, ICON, 0x2c2c2e)
              drawUnreadableMark(10 + ICON // 2, iconY + ICON // 2, ICON - 4, WARN_RED)
            end
            slotThumbPath[i] = path
            maskListEdges()
            canvas.flip()
          else
            -- pas encore pret : sablier, et on fait avancer le decodage en tache de fond —
            -- on reviendra sur ce meme slot au prochain tick tant qu'il n'est pas marque
            -- 2026-10-29 (lenteur) : le sablier n'est dessine + flip() qu'UNE fois par slot
            -- (avant : redessine et flip() a CHAQUE tick pour chaque slot en attente, soit
            -- plusieurs flips d'ecran complets par tick pour rien tant que le decodage tourne).
            if slotHourglass[i] ~= path then
              drawHourglass(10 + ICON // 2, iconY + ICON // 2, ICON - 4)
              slotHourglass[i] = path
              maskListEdges()
              canvas.flip()
            end
            -- v25 : si prewarm_thumb() n'a RIEN fait ce tour-ci (false — le plus souvent faute
            -- de bloc PSRAM contigu assez grand LA MAINTENANT, voir le check dans
            -- GalleryBridge.cpp), NE PAS s'arreter ici. Avant ce correctif, cette fonction
            -- retournait toujours "true" des le premier slot pas encore pret, meme quand
            -- prewarm_thumb() n'avait rien pu demarrer — ce qui geleait TOUTE la liste sur ce
            -- seul fichier pour toujours (aucun autre slot n'etait plus jamais atteint tant
            -- que celui-la ne se debloquait pas), rapporte comme "le sablier reste bloque sur
            -- la premiere miniature, les autres restent grises". Si un vrai travail a
            -- demarre/fini (true), on s'arrete comme avant (un seul decodage lance par tick).
            if sdcard.prewarm_thumb(path) then
              return true
            end
          end
          if slotThumbPath[i] == path then
            return true -- un slot traite (pret/echoue) par tick
          end
        end
      end
    end
  end
  return false -- rien a faire : tout ce qui est visible est deja a jour
end

-- v21: pre-genere les miniatures pas encore en cache PENDANT que l'utilisateur regarde une
-- photo/video en plein ecran ("temps masque") — a son retour a la liste, elles sont deja
-- pretes au lieu de se decoder sous ses yeux. sdcard.prewarm_thumb() ne touche jamais le
-- canvas visible (voir GalleryBridge.cpp), donc rien ne clignote pendant l'appel ; seul le
-- COUT du decodage lui-meme (potentiellement plusieurs secondes) reste un vrai blocage —
-- appelee seulement quand rien d'autre n'est en train de se passer (voir son appel dans
-- on_tick) pour minimiser la chance de tomber en plein dessus.
local PREWARM_MAX_SCAN_PER_TICK = 8 -- combien d'entrees deja en cache on peut sauter par tick avant d'abandonner
local function prewarmNextThumbnail()
  if #entries == 0 then return end
  local scanned = 0
  while scanned < PREWARM_MAX_SCAN_PER_TICK and scanned < #entries do
    local name = entries[prewarmIdx]
    prewarmIdx = prewarmIdx + 1
    if prewarmIdx > #entries then prewarmIdx = 1 end
    scanned = scanned + 1
    if name and name ~= ".." and not isDir(name) and not isVideo(name) and isImage(name) then
      local path = joinPath(curPath, name)
      if sdcard.prewarm_thumb(path) then
        return -- vrai travail fait ce tick : on s'arrete la, on continuera au prochain tick
      end
      -- false = deja en cache (ou pas un JPEG) : on continue de chercher dans la meme passe
    end
  end
end

local function renderBrowse()
  screen.hide(60); screen.hide(61) -- efface un ancien message d'erreur
  if mode == "movepick" then
    -- selecteur de destination : "Move here" valide le dossier courant, "Cancel" annule
    screen.label(1, 8, 6, "To: " .. truncate(curPath, 18), 0xffd60a)
    -- 2026-10-30 : "Cancel" en haut a droite, "Move here" dessous (espace entre les deux), alignes a droite
    screen.label(2, 308 - textWidth("Cancel"), 6, "Cancel", 0xff453a)
    screen.label(3, 308 - textWidth("Move here"), MOVEHERE_Y, "Move here", 0x30d158)
    screen.hide(4); screen.hide(17); screen.hide(18)
  else
    -- 2026-10-30 : bandeau sur 2 lignes. Ligne 1 : chemin a gauche, "SD /" a droite. Ligne 2 (a
    -- droite, sous "SD /") : "-Folder" (supprime le dossier COURANT, pas a la racine) et "+Folder".
    screen.label(1, 8, 6, truncate(curPath, 22), 0x8e8e93)
    screen.label(2, 268, 6, "SD /", 0x0a84ff)
    -- les deux libelles partagent le meme x (lignes alignees a gauche) ; le bloc finit a x = 308,
    -- comme la colonne de boutons de la visionneuse (meme marge a droite)
    -- 2026-10-30 (v2) : chaque ligne ALIGNEE A DROITE (bord droit a x = 308, comme la visionneuse) ;
    -- une ligne = un libelle (ids 3/17 = Add, 4/18 = Del), 18 px entre les deux lignes.
    local function rl(id, y, txt, col) screen.label(id, 308 - textWidth(txt), y, txt, col) end
    rl(3, ADD_Y, "+ Add", 0x30d158)
    rl(17, ADD_Y + 18, "folder", 0x30d158)
    screen.hide(4); screen.hide(18) -- plus de bouton "Delete folder" : appui long sur le dossier
  end
  lastScrollChangeTime = device.time()
  renderVisibleRows()
end

-- ---- visionneuse plein ecran (photo ou video) --------------------------------------

-- Deux lignes, au milieu de l'ecran (pas en bas — loin des boutons de la visionneuse,
-- et une seule ligne a 320px de large deborde/tronque des qu'on ajoute un detail
-- chiffre, ce qui cachait justement l'info utile).
local function showMessage(text, detail)
  screen.label(60, 8, 100, text, 0xff453a)
  if detail and detail ~= "" then
    screen.label(61, 8, 120, detail, 0xff453a)
  else
    screen.hide(61)
  end
end

-- Traduit canvas.last_error() (voir le commentaire v7 dans GalleryBridge.cpp) en un
-- message qui dit CE QUI a rate, pas juste QUE ca a rate — pour ne plus avoir a deviner
-- a l'aveugle a chaque nouveau rapport. Renvoie (ligne1, ligne2) pour showMessage().
local ERROR_TEXT = {
  [1] = "invalid path",
  [2] = "out of memory",
  [3] = "file not found",
  [4] = "file too large",
  [5] = "incomplete read",
  [6] = "invalid JPEG header",
  [7] = "JPEG decode failed",
  [8] = "unsupported format",
  [9] = "PNG/BMP decode failed",
}

local function imageErrorMessage()
  local code, jd, size = canvas.last_error()
  local reason = ERROR_TEXT[code] or ("error " .. tostring(code))
  local detail = ""
  if code == 4 and size and size > 0 then
    detail = math.floor(size / 1024) .. " KB"
  elseif code == 2 then
    -- v8: distinguishes "genuinely full" from "fragmented" — see the comment in
    -- GalleryBridge.cpp. free = everything currently free; largest = the biggest
    -- CONTIGUOUS block available — if they're close, PSRAM is just full; if largest
    -- is much smaller than free, something else is fragmenting the firmware's heap.
    local free, largest = canvas.mem_info()
    if free then
      detail = "free " .. math.floor(free / 1024) .. "KB / block " .. math.floor((largest or 0) / 1024) .. "KB"
    end
  elseif (code == 6 or code == 7) and jd and jd >= 0 then
    detail = "code " .. tostring(jd)
  end
  return "Unreadable image: " .. reason, detail
end

-- Choix de format du bouton "Convert" (2026-11-20) : cadre 72, titre 58, lignes = cadres 75..78 +
-- textes 67/68/73/74 (les memes ids que le menu d'appui long de la liste : jamais affiches ensemble).
CV.boxes = {75, 76, 77, 78}
CV.lbls = {67, 68, 73, 74}
function CV.hideConvertDialog()
  CV.open = false
  screen.hide(72); screen.hide(58)
  for i = 1, 4 do screen.hide(CV.boxes[i]); screen.hide(CV.lbls[i]) end
end

local function hideViewerChrome()
  CV.hideConvertDialog()
  screen.hide(50); screen.hide(51); screen.hide(52); screen.hide(60); screen.hide(61); screen.hide(62)
  screen.hide(53); screen.hide(54); screen.hide(55); screen.hide(56); screen.hide(57)
  screen.hide(58); screen.hide(59); screen.hide(63); screen.hide(64); screen.hide(69); screen.hide(79)
  screen.hide(67); screen.hide(68); screen.hide(70); screen.hide(71); screen.hide(72)
end

-- Cache tout le texte/les boutons de la visionneuse SAUF les messages d'erreur (ids 60/61) —
-- utilise par le mode plein ecran (tap au milieu) ; drawChrome() les redessine.
local function hideViewerChromeKeepMessages()
  screen.hide(50); screen.hide(51); screen.hide(52); screen.hide(53); screen.hide(54)
  screen.hide(57); screen.hide(58); screen.hide(59)
  screen.hide(63); screen.hide(64); screen.hide(69); screen.hide(79)
  screen.hide(67); screen.hide(68); screen.hide(70); screen.hide(71); screen.hide(72)
  -- 2026-10-30 : les boutons de zoom - / + (ids 55/56) restent affiches en plein ecran
end

-- Colonne de boutons a DROITE de l'ecran (2026-10-30) : Delete / Rotate / Move, sous le
-- compteur "n/total". Meme zone de tap (x >= BTN_X) pour les trois, voir on_touch.
-- 2026-10-30 : ordre de haut en bas = Rename, Move, Delete, Rotate. Libelles a x = BTN_X + 7
-- (le "e" final de "Rotate" sortait de l'ecran quand ils etaient decales plus a droite).
-- Boutons de zoom - / + (plus ecartes qu'avant : 100 et 212 au lieu de 138 et 172). Zones de
-- tap : "-" = x 60..160, "+" = x 160..262 (les fleches < > occupent x < 50 et x >= 270).
local ZOOM_MINUS_X, ZOOM_PLUS_X = 100, 212
local ZOOM_MINUS_X0, ZOOM_SPLIT_X, ZOOM_PLUS_X1 = 60, 160, 262
local BTN_X = 238
-- 2026-10-30 : ordre de haut en bas = Rename, Move, Rotate, Delete ; libelles ALIGNES A DROITE
-- (bord droit ~ x = 310 ; largeur estimee de chaque mot ~ 8 px par lettre, d'ou un x par mot).
-- 2026-11-21 : ordre = Rename, Move, Rotate, Convert, Delete.
local BTN_RENAME_Y, BTN_MOVE_Y, BTN_ROTATE_Y, BTN_CONVERT_Y, BTN_DELETE_Y = 30, 56, 82, 108, 134   -- haut des libelles (zones de 26 px)
-- 2026-10-30 (v2) : x calcule avec textWidth() pour que le bord droit de chaque mot soit a x = 310
-- (le « e » de Rename sortait de l'ecran, celui de Rotate touchait le bord avec l'ancienne estimation).
local BTN_RIGHT = 308
local BTN_RENAME_X = BTN_RIGHT - textWidth("Rename")
local BTN_MOVE_X = BTN_RIGHT - textWidth("Move")
local BTN_ROTATE_X = BTN_RIGHT - textWidth("Rotate")
local BTN_DELETE_X = BTN_RIGHT - textWidth("Delete")
-- 2026-11-21 : "Convert" dans la colonne de droite, entre Rotate et Delete (photo JPEG uniquement).
CV.btnY = BTN_CONVERT_Y
CV.btnX = BTN_RIGHT - textWidth("Convert")

-- Suppression d'un fichier de la visionneuse : "Delete" ouvre une boite de dialogue avec deux
-- boutons Yes / No (avant : un texte "Tap to confirm"). Zones de tap : voir DLG_* et on_touch.
local DLG_X, DLG_Y, DLG_W, DLG_H = 40, 92, 200, 92   -- (x 40..240 : ne recouvre pas la colonne de droite)
local YES_X, YES_Y, YES_W, YES_H = 56, 136, 80, 36
local NO_X, NO_Y, NO_W, NO_H = 144, 136, 80, 36

local function drawDeleteButton()
  screen.label(57, BTN_DELETE_X, BTN_DELETE_Y, "Delete", 0xff453a)
  if deleteArmed then
    -- les cadres d'abord (crees avant les textes -> dessines dessous)
    screen.box(72, DLG_X, DLG_Y, DLG_W, DLG_H, 0x1c1c1e, 8)
    screen.box(70, YES_X, YES_Y, YES_W, YES_H, 0x8b1a1a, 6)
    screen.box(71, NO_X, NO_Y, NO_W, NO_H, 0x3a3a3c, 6)
    screen.label(58, DLG_X + 36, DLG_Y + 10, "Delete this file?", 0xffffff)
    screen.label(67, YES_X + 28, YES_Y + 9, "Yes", 0xffffff)
    screen.label(68, NO_X + 31, NO_Y + 9, "No", 0xffffff)
  else
    screen.hide(58); screen.hide(67); screen.hide(68)
    screen.hide(70); screen.hide(71); screen.hide(72)
  end
end

-- v15: bouton "Rotate" (colonne de droite). Photo uniquement (pas de sens pour une video).
local function drawRotateButton()
  screen.label(59, BTN_ROTATE_X, BTN_ROTATE_Y, "Rotate", 0x0a84ff)
end

-- (Re)dessine tout le texte/les boutons de la visionneuse pour le fichier affiche. Appele a
-- chaque changement de fichier ET quand on repasse du mode plein ecran au mode normal.
local function drawChrome()
  chromeHidden = false
  local name = viewFiles[viewIndex]
  if not name then return end
  screen.label(50, 8, 4, "< back", 0x0a84ff)
  -- le nom s'arrete avant l'indice « n/total » (x = 262) : marge de 8 px
  screen.label(51, 92, 4, fitText(name, 262 - 92 - 8), 0xffffff)
  screen.label(52, 262, 4, viewIndex .. "/" .. #viewFiles, 0xffffff)
  screen.label(53, 6, 210, "<", 0xffffff)
  screen.label(54, 300, 210, ">", 0xffffff)
  if mode == "view" then
    screen.label(55, ZOOM_MINUS_X, 212, "-", 0xffffff)
    screen.label(56, ZOOM_PLUS_X, 212, "+", 0xffffff)
    if viewerInfoText ~= "" then
      screen.label(63, 8, 188, viewerInfoText, 0xffffff)
    else
      screen.hide(63)
    end
    if viewerImageOk then drawRotateButton() else screen.hide(59) end
    if viewerImageOk and #CV.options > 0 then
      screen.label(79, CV.btnX, CV.btnY, "Convert", 0x0a84ff)
    else
      screen.hide(79) -- pas de format plus petit a proposer (ex. deja en 320x240), ou pas un JPEG
    end
  else
    screen.hide(55); screen.hide(56); screen.hide(59); screen.hide(63); screen.hide(79) -- video : pas de zoom/rotation/info/convert
  end
  screen.label(69, BTN_RENAME_X, BTN_RENAME_Y, "Rename", 0x0a84ff)
  screen.label(64, BTN_MOVE_X, BTN_MOVE_Y, "Move", 0x0a84ff)
  drawDeleteButton()
end

-- Plein ecran : plus aucune ecriture, seulement la photo.
local function hideChromeFullscreen()
  chromeHidden = true
  deleteArmed = false
  hideViewerChromeKeepMessages()
  if mode == "view" and viewerImageOk then
    screen.label(55, ZOOM_MINUS_X, 212, "-", 0xffffff) -- zoom - / + : toujours visibles
    screen.label(56, ZOOM_PLUS_X, 212, "+", 0xffffff)
  else
    screen.hide(55); screen.hide(56)
  end
end

local function toggleChrome()
  if chromeHidden then drawChrome() else hideChromeFullscreen() end
end

-- Memorise dans le FICHIER la rotation demandee avec "Rotate" (etiquette EXIF Orientation,
-- sans reencoder les pixels — voir tdeck_gallery_rotate_file() dans GalleryBridge.cpp).
-- A appeler quand on QUITTE une photo (autre photo, retour a la liste, deplacement, fermeture).
local function commitRotation()
  if viewerPhotoPath and mode == "view" and viewerImageOk then
    local delta = (rotation - rotationBase) % 4
    if delta ~= 0 then
      sdcard.rotate(viewerPhotoPath, delta)
    end
  end
  rotationBase = rotation
  viewerPhotoPath = nil
end

local function buildViewList()
  viewFiles = {}
  for _, name in ipairs(entries) do
    if name ~= ".." and not isDir(name) then table.insert(viewFiles, name) end
  end
end

local function redrawViewerImage()
  canvas.view_draw(0, 0, 320, 240, ZOOM_LEVELS[zoomIndex], panCx, panCy, rotation)
  canvas.flip()
end

-- v15: cycles the viewer's rotation 0 -> 90 -> 180 -> 270 -> 0. Purely a redraw (no file
-- I/O, no decode — see GalleryBridge.cpp's v15 note), so this is cheap to call on every tap.
local function rotateView()
  rotation = (rotation + 1) % 4
  redrawViewerImage()
end

-- v12: sablier plein ecran avant un decodage potentiellement long (canvas.view_open
-- sur un fichier jamais vu / pas encore dans le cache d'apercu — voir GalleryBridge.cpp).
-- Le sablier lui-meme (dessine sur le canvas) disparait tout seul au prochain canvas.clear ;
-- seul le texte (id 62, objet LVGL retenu) doit etre efface explicitement une fois fini.
local function showBusyOverlay(text)
  text = text or "Loading..."
  drawHourglass(160, 100, 53)
  screen.label(62, 160 - textWidth(text) // 2, 148, text, 0xffffff)
  -- v12 fix: flip() only marks the frame dirty; it doesn't reach the screen until LVGL's
  -- own redraw pass runs, which happens AFTER this Lua call returns — too late once the
  -- caller immediately starts a blocking decode. flip_now() forces it through synchronously
  -- so the hourglass is actually visible before the freeze, not swallowed by it.
  canvas.flip_now()
end

-- Affiche viewFiles[viewIndex] (photo ou video) — utilise a la fois pour l'ouverture
-- initiale et pour precedent/suivant.
local function renderCurrentViewerFile()
  local name = viewFiles[viewIndex]
  if not name then return end
  local path = joinPath(curPath, name)

  commitRotation() -- 2026-10-29 : memorise dans le fichier la rotation de la photo qu'on quitte
  viewerInfoText = ""
  viewerImageOk = false
  CV.options = {} -- 2026-11-20 : recalcule ci-dessous une fois la photo decodee
  CV.hideConvertDialog()
  screen.hide(60); screen.hide(61); screen.hide(62); screen.hide(63) -- efface un eventuel message/sablier/info du fichier precedent
  zoomIndex = 1
  panCx, panCy = 0.5, 0.5
  rotation = 0 -- v15: chaque nouveau fichier repart sans rotation (voir rotationBase pour l'EXIF)
  rotationBase = 0
  deleteArmed = false -- v11: un nouveau fichier desarme toujours la suppression precedente
  canvas.clear(0x000000)

  if isVideo(name) then
    canvas.view_close()
    if videoPath then video.close() end
    mode = "video"
    screen.hide(59) -- v15: pas de bouton Rotate en video
    if not isPlayableVideo(name) then
      -- Vu dans la liste (voir isVideo()) mais pas lisible : ce lecteur ne sait faire que
      -- du Motion-JPEG en conteneur .avi — pas de decodeur video materiel sur ce chip, donc
      -- pas de vrai .mp4/.mov/.mkv possible ici. Voir le commentaire d'en-tete pour la
      -- commande ffmpeg qui convertit. On le dit clairement plutot que de faire semblant.
      videoPath = nil
      showMessage("Unsupported format: only .avi (Motion-JPEG) is supported")
    else
      videoPath = path
      local ok, w, h, msPerFrame = video.open(path)
      if ok then
        videoMsPerFrame = math.max(33, msPerFrame or 100)
        videoPlaying = true
        videoMsUntilNext = 0
      else
        showMessage("Unreadable video")
      end
    end
    -- v11: on garde les fleches < > en video (navigation) mais pas +/- (pas de zoom video)
    -- (dessinees par drawChrome() ci-dessous)
  else
    if videoPath then video.close(); videoPath = nil end
    mode = "view"
    showBusyOverlay() -- v12: sablier vert le temps du decodage (peut etre instantane si deja en cache)
    local opened = canvas.view_open(path)
    screen.hide(62)
    if opened then
      -- 2026-10-29 : une photo deja etiquetee 90/270 (EXIF) s'ouvre deja tournee ; "Rotate"
      -- repart de cette valeur, et c'est l'ecart avec rotationBase qui sera ecrit a la sortie.
      rotationBase = sdcard.exif_rotation(path)
      rotation = rotationBase
      viewerPhotoPath = path
      viewerImageOk = true
      redrawViewerImage()
      -- v15: taille du fichier + resolution de capture (remplace l'ancien diagnostic de
      -- temps de decodage) — meme emplacement, en bas a gauche, au-dessus des boutons.
      viewerInfoText = photoInfoLine(path)
      CV.options = CV.computeConvertOptions(name) -- formats plus petits proposes par "Convert"
    else
      showMessage(imageErrorMessage())
    end
  end
  canvas.flip()
  if chromeHidden then
    hideChromeFullscreen() -- l'utilisateur a demande "juste la photo" : ca reste valable pour la suivante
  else
    drawChrome()
  end
end

local function openViewer(mediaIndex)
  buildViewList()
  if #viewFiles == 0 then return end
  hideBrowse()
  viewIndex = ((mediaIndex - 1) % #viewFiles) + 1
  renderCurrentViewerFile()
end

local function stepView(delta)
  if #viewFiles == 0 then return end
  viewIndex = ((viewIndex - 1 + delta) % #viewFiles) + 1
  renderCurrentViewerFile()
end

local function closeViewer()
  commitRotation() -- 2026-10-29 : ecrit la rotation demandee dans le fichier avant de le quitter
  canvas.view_close()
  if videoPath then video.close(); videoPath = nil end
  mode = "browse"
  chromeHidden = false
  hideViewerChrome()
  canvas.clear(0x000000)
  canvas.flip()
  renderBrowse()
end

local function disarmDelete()
  if not deleteArmed then return end
  deleteArmed = false
  drawDeleteButton()
end

local function armDelete()
  deleteArmed = true
  deleteArmTime = device.time()
  drawDeleteButton()
end

-- Supprime reellement le fichier affiche, puis affiche ce qui prend sa place (ou
-- referme la visionneuse si c'etait le dernier fichier du dossier).
local function confirmDeleteCurrent()
  deleteArmed = false
  local name = viewFiles[viewIndex]
  if not name then return end
  local path = joinPath(curPath, name)

  viewerPhotoPath = nil -- fichier supprime : rien a memoriser comme rotation
  sdcard.remove(path)
  table.remove(viewFiles, viewIndex)
  for i, n in ipairs(entries) do
    if n == name then table.remove(entries, i); break end
  end

  if #viewFiles == 0 then
    closeViewer()
  else
    if viewIndex > #viewFiles then viewIndex = #viewFiles end
    renderCurrentViewerFile()
  end
end

-- Tap sur le bouton "Suppr" : arme au 1er tap, confirme (supprime pour de vrai) au 2e.
local function onDeleteTap()
  if deleteArmed then
    confirmDeleteCurrent()
  else
    armDelete()
  end
end

local function zoomIn()
  if zoomIndex < #ZOOM_LEVELS then
    zoomIndex = zoomIndex + 1
    -- v12: le premier zoom sur une photo declenche un vrai decodage haute-resolution
    -- (voir GalleryBridge.cpp v11 — l'apercu mis en cache ne suffit plus pour zoomer).
    -- Sablier au cas ou ; instantane (pas de flash visible) si deja decode en pleine
    -- resolution dans cette session.
    showBusyOverlay()
    redrawViewerImage()
    screen.hide(62)
  end
end

local function zoomOut()
  if zoomIndex > 1 then
    zoomIndex = zoomIndex - 1
    if zoomIndex == 1 then panCx, panCy = 0.5, 0.5 end
    redrawViewerImage()
  end
end

-- ---- nouveau dossier (2026-10-29) --------------------------------------------------
-- Mode "newfolder" : saisie du nom au clavier (Enter = creer, touche Back = effacer un
-- caractere, Esc = annuler) ; ou boutons Create / Cancel au doigt.

-- Ecran de saisie de texte au clavier, commun a "newfolder" et "rename" (2026-10-30).
local function isTextMode() return mode == "newfolder" or mode == "rename" end

local function drawNewFolderScreen()
  canvas.clear(0x000000)
  canvas.flip()
  screen.label(5, 8, 40, entryTitle, 0x8e8e93)
  screen.label(6, 8, 60, truncate(entrySub, 36), 0xffffff)
  screen.label(7, 8, 110, newFolderText .. "_", 0xffd60a)
  screen.label(4, 8, 150, "Type the name. Back key = erase.", 0x8e8e93)
  screen.label(65, 40, 200, entryOk, 0x30d158)
  screen.label(66, 220, 200, "Cancel", 0xff453a)
end

local function hideNewFolderScreen()
  screen.hide(4); screen.hide(5); screen.hide(6); screen.hide(7)
  screen.hide(60); screen.hide(61); screen.hide(65); screen.hide(66)
end

local function startNewFolder()
  hideBrowse()
  mode = "newfolder"
  newFolderText = ""
  entryMax = 24
  entryTitle, entrySub, entryOk = "New folder in:", curPath, "Create"
  drawNewFolderScreen()
end

local function cancelNewFolder()
  hideNewFolderScreen()
  mode = "browse"
  canvas.clear(0x000000)
  canvas.flip()
  renderBrowse()
end

local function createNewFolder()
  local name = newFolderText:gsub("^%s+", ""):gsub("%s+$", "")
  if name == "" then
    showMessage("Enter a name first")
    return
  end
  if sdcard.mkdir(joinPath(curPath, name)) then
    hideNewFolderScreen()
    mode = "browse"
    loadFolder(curPath) -- relit le dossier : le nouveau dossier apparait dans la liste
    canvas.clear(0x000000)
    canvas.flip()
    renderBrowse()
  else
    showMessage("Could not create folder", "name already exists or is invalid")
  end
end

-- ---- supprimer le dossier courant (2026-10-30) --------------------------------------
-- "-Folder" (en-tete de la liste) -> ecran de confirmation Yes / No (mode "delfolder"). Supprime
-- le dossier et les fichiers qu'il contient ; refuse s'il contient des sous-dossiers.

local DF_YES_X, DF_YES_Y, DF_YES_W, DF_YES_H = 40, 150, 100, 44
local DF_NO_X, DF_NO_Y, DF_NO_W, DF_NO_H = 180, 150, 100, 44

local function hideDeleteFolderScreen()
  screen.hide(5); screen.hide(6); screen.hide(7); screen.hide(60); screen.hide(61)
  screen.hide(67); screen.hide(68); screen.hide(70); screen.hide(71)
end

local function startDeleteFolder()
  if curPath == ROOT then return end
  local files = 0
  for _, nm in ipairs(entries) do
    if nm ~= ".." then
      if isDir(nm) then
        showMessage("Folder has sub-folders", "delete or move them first")
        return
      end
      files = files + 1
    end
  end
  hideBrowse()
  mode = "delfolder"
  canvas.clear(0x000000)
  canvas.flip()
  screen.label(5, 8, 40, "Delete this folder?", 0xffffff)
  screen.label(6, 8, 62, truncate(curPath, 36), 0xffd60a)
  screen.label(7, 8, 90, files .. " file(s) inside will be deleted", 0xff453a)
  screen.box(70, DF_YES_X, DF_YES_Y, DF_YES_W, DF_YES_H, 0x8b1a1a, 6)
  screen.box(71, DF_NO_X, DF_NO_Y, DF_NO_W, DF_NO_H, 0x3a3a3c, 6)
  screen.label(67, DF_YES_X + 38, DF_YES_Y + 13, "Yes", 0xffffff)
  screen.label(68, DF_NO_X + 41, DF_NO_Y + 13, "No", 0xffffff)
end

local function cancelDeleteFolder()
  hideDeleteFolderScreen()
  mode = "browse"
  canvas.clear(0x000000)
  canvas.flip()
  renderBrowse()
end

local function confirmDeleteFolder()
  local target = curPath
  if sdcard.rmdir(target) then
    hideDeleteFolderScreen()
    mode = "browse"
    loadFolder(parentOf(target))
    canvas.clear(0x000000)
    canvas.flip()
    renderBrowse()
  else
    showMessage("Could not delete folder", "it may contain sub-folders")
  end
end

-- ---- deplacer le fichier affiche dans un autre dossier (2026-10-29) -----------------
-- Depuis la visionneuse, "Move" ouvre le meme explorateur en mode "movepick" (dossiers
-- seulement) ; "Move here" deplace le fichier dans le dossier affiche, "Cancel" annule.
-- Dans les deux cas on revient a la visionneuse, dans le dossier d'origine.

-- ---- actions sur un fichier : Rename / Move / Delete / Rotate (2026-10-30) ----------------
-- Memes actions depuis la visionneuse (colonne de boutons a droite) et depuis la liste (menu
-- d'appui long). Le fichier concerne est memorise dans actFolder / actName (/ actIndex et
-- actFromViewer pour savoir ou revenir ensuite).

-- Menu d'appui long (mode "menu") et boite de suppression de la liste (mode "delfile").
local MENU_X, MENU_Y, MENU_W = 70, 34, 180
local MENU_ROW_Y = {62, 96, 130, 164}   -- Rename, Move, Rotate, Delete (de haut en bas, comme la visionneuse)
local MENU_ROW_H = 30
local MENU_ROW_BOX = {75, 76, 77, 78}
local MENU_ROW_LBL = {67, 68, 73, 74}
local MENU_ROW_TXT = {"Rename", "Move", "Rotate", "Delete"}
local MENU_ROW_COL = {0x0a84ff, 0x0a84ff, 0x0a84ff, 0xff453a}

local function hideMenu()
  screen.hide(5); screen.hide(72)
  for i = 1, 4 do screen.hide(MENU_ROW_BOX[i]); screen.hide(MENU_ROW_LBL[i]) end
end

local function hideDeleteFileDialog()
  screen.hide(58); screen.hide(59); screen.hide(73); screen.hide(67); screen.hide(68)
  screen.hide(70); screen.hide(71); screen.hide(72)
end

-- Prepare l'action sur `name` (dans curPath). Depuis la visionneuse : memorise la rotation en
-- attente, libere l'image et cache les boutons ; depuis la liste : rien d'autre a faire.
local function beginAction(name, fromViewer, isDirFlag)
  actFolder, actName, actFromViewer = curPath, name, fromViewer
  actIsDir = isDirFlag == true
  actIndex = fromViewer and viewIndex or 1
  if fromViewer then
    commitRotation()
    canvas.view_close()
    if videoPath then video.close(); videoPath = nil end
    chromeHidden = false
    hideViewerChrome()
  end
end

-- Revient la ou l'action a ete lancee (visionneuse ou liste), en relisant le dossier d'origine.
-- removed = le fichier n'est plus dans ce dossier (supprime / deplace) ; newName = son nouveau
-- nom s'il a ete renomme.
local function returnFromAction(newName, removed)
  hideNewFolderScreen()
  hideMenu()
  hideDeleteFileDialog()
  screen.hide(60); screen.hide(61)
  hideBrowse()
  mode = "browse"
  loadFolder(actFolder) -- curPath / entries : retour au dossier d'origine
  canvas.clear(0x000000)
  if not actFromViewer then
    canvas.flip()
    renderBrowse()
    return
  end
  buildViewList()
  if #viewFiles == 0 then
    canvas.flip()
    renderBrowse()
    return
  end
  if removed then
    viewIndex = math.min(actIndex, #viewFiles) -- le suivant a pris l'index du fichier parti
  else
    viewIndex = 1
    local want = newName or actName
    for i, n in ipairs(viewFiles) do
      if n == want then viewIndex = i; break end
    end
  end
  renderCurrentViewerFile()
end

local function startMove(name, fromViewer, isDirFlag)
  name = name or viewFiles[viewIndex]
  if not name then return end
  if fromViewer == nil then fromViewer = true end
  beginAction(name, fromViewer, isDirFlag)
  if not fromViewer then hideMenu(); hideBrowse() end
  mode = "movepick"
  loadFolderDirsOnly(curPath)
  canvas.clear(0x000000)
  canvas.flip()
  renderBrowse()
end

local function leaveMovePick(moved)
  returnFromAction(nil, moved)
end

local function moveHere()
  if curPath == actFolder then
    showMessage("Already in this folder", "pick another one")
    return
  end
  local src = joinPath(actFolder, actName)
  local dst = joinPath(curPath, actName)
  if actIsDir and (curPath == src or curPath:sub(1, #src + 1) == src .. "/") then
    showMessage("Cannot move a folder", "into itself")
    return
  end
  if sdcard.move(src, dst) then
    leaveMovePick(true)
  else
    showMessage("Move failed", "a file with that name may already exist")
  end
end

-- ---- Convert (2026-11-20) : copie reduite de la photo affichee ------------------------------------
-- Le bouton "Convert" (a droite de la ligne taille/resolution) ouvre un choix de format : seuls les
-- formats STRICTEMENT plus petits que la photo sont proposes (2MP 1600x1200, 1MP 1024x768, 320x240 ;
-- cadres retournes pour une photo en portrait). La photo d'origine n'est jamais modifiee : la copie est
-- enregistree dans le meme dossier sous "<nom>_<format>.jpg" (puis affichee). Le decodage + reencodage
-- prend quelques secondes (sablier "Converting...") ; voir tdeck_gallery_convert() dans GalleryBridge.cpp.
CV.X, CV.W = 70, 180        -- meme cadre que le menu d'appui long (liste)
CV.titleY, CV.row0Y, CV.pitch, CV.rowH = 44, 70, 36, 30

CV.errors = {
  [1] = {"Convert failed", "cannot open the photo"},
  [2] = {"Convert failed", "not a readable JPEG"},
  [3] = {"Convert failed", "that size is not smaller"},
  [4] = {"Convert failed", "out of memory"},
  [5] = {"Convert failed", "JPEG decode error"},
  [6] = {"Convert failed", "cannot write (SD card full?)"},
  [7] = {"Convert failed", "a file with that name exists"},
}

function CV.openConvertDialog()
  if #CV.options == 0 then return end
  CV.open = true
  deleteArmed = false
  -- le choix est modal : on cache les textes de la visionneuse (sinon ils depassent sur le cadre)
  hideViewerChromeKeepMessages()
  screen.hide(55); screen.hide(56)
  local n = #CV.options
  local boxH = (CV.row0Y + n * CV.pitch + CV.rowH) - CV.titleY + 24 -- options + "Cancel"
  screen.box(72, CV.X, CV.titleY - 10, CV.W, boxH, 0x1c1c1e, 8)
  local title = "Convert to:"
  screen.label(58, CV.X + (CV.W - textWidth(title)) // 2, CV.titleY, title, 0xffffff)
  for i = 1, n + 1 do
    local ry = CV.row0Y + (i - 1) * CV.pitch
    local txt = i <= n and CV.options[i].label or "Cancel"
    screen.box(CV.boxes[i], CV.X + 10, ry, CV.W - 20, CV.rowH, 0x2c2c2e, 6)
    screen.label(CV.lbls[i], CV.X + (CV.W - textWidth(txt)) // 2, ry + 7, txt, i <= n and 0x0a84ff or 0x8e8e93)
  end
  canvas.flip()
end

function CV.closeConvertDialog()
  CV.hideConvertDialog()
  drawChrome() -- redessine tous les textes de la visionneuse
end

-- Nom libre pour la copie : "<base>_<format><ext>", puis "_2", "_3"... si ce nom existe deja.
-- Retire d'un nom (sans extension) les suffixes de format deja presents ("_3MP", "_2MP", "_1MP", "_QVGA",
-- "_320x240", et un compteur "_2" qui les suit) : "photo_000035_3MP_2MP" -> "photo_000035".
local function stripSizeTags(base)
  local function isTag(s) return s:match("^%d+[Mm][Pp]$") or s:upper() == "QVGA" or s:match("^%d+x%d+$") end
  local changed = true
  while changed do
    changed = false
    local pre, last = base:match("^(.+)_([^_]+)$")
    if pre and isTag(last) then
      base, changed = pre, true
    else
      local pre2, cnt = base:match("^(.+)_(%d%d?)$") -- compteur de doublon, seulement derriere un format
      if pre2 then
        local pre3, last2 = pre2:match("^(.+)_([^_]+)$")
        if pre3 and isTag(last2) then base, changed = pre3, true end
      end
    end
  end
  return base
end

function CV.convertTargetName(name, tag)
  local base = stripSizeTags(name:match("^(.*)%.[^.]*$") or name)
  local ext = name:match("(%.[^.]*)$") or ".jpg"
  local taken = {}
  for _, n in ipairs(viewFiles) do taken[n:lower()] = true end
  local cand = base .. "_" .. tag .. ext
  local k = 2
  while taken[cand:lower()] and k < 100 do
    cand = base .. "_" .. tag .. "_" .. k .. ext
    k = k + 1
  end
  return cand
end

function CV.startConvert(opt)
  local name = viewFiles[viewIndex]
  if not name or not opt then CV.closeConvertDialog(); return end
  local srcPath = joinPath(curPath, name)
  local newName = CV.convertTargetName(name, opt.tag)
  -- libere la visionneuse (et memorise une rotation en attente dans le fichier, que la copie reprend) :
  -- la conversion reutilise le meme gros tampon que l'affichage de la photo
  beginAction(name, true)
  canvas.clear(0x000000)
  showBusyOverlay("Converting...")
  local code = sdcard.convert(srcPath, joinPath(actFolder, newName), opt.w, opt.h, CV.quality)
  screen.hide(62)
  if code == 0 then
    returnFromAction(newName, false) -- recharge le dossier et affiche la copie
  else
    returnFromAction(nil, false)     -- retour a la photo d'origine
    local msg = CV.errors[code] or {"Convert failed", "error " .. tostring(code)}
    showMessage(msg[1], msg[2])
  end
end

function CV.convertDialogTouch(x, y)
  if x >= CV.X + 10 and x < CV.X + CV.W - 10 then
    for i = 1, #CV.options do
      local ry = CV.row0Y + (i - 1) * CV.pitch
      if y >= ry and y < ry + CV.rowH then
        CV.startConvert(CV.options[i])
        return
      end
    end
  end
  CV.closeConvertDialog() -- "Cancel", ou tap en dehors d'une ligne
end

-- Rename : saisie du nouveau nom (l'extension est conservee automatiquement).
local function startRename(name, fromViewer, isDirFlag)
  name = name or viewFiles[viewIndex]
  if not name then return end
  if fromViewer == nil then fromViewer = true end
  beginAction(name, fromViewer, isDirFlag)
  if not fromViewer then hideMenu(); hideBrowse() end
  mode = "rename"
  local base = name
  if not actIsDir then base = name:match("^(.*)%.[^.]*$") or name end -- fichier : l'extension est gardee
  newFolderText = base:sub(1, 36)
  entryMax = 36
  entryTitle, entrySub, entryOk = actIsDir and "Rename folder:" or "Rename file:", name, "OK"
  drawNewFolderScreen()
end

local function confirmRename()
  local ext = actIsDir and "" or (actName:match("(%.[^.]*)$") or "")
  local base = newFolderText:gsub("^%s+", ""):gsub("%s+$", "")
  if ext ~= "" and base:lower():sub(-#ext) == ext:lower() then
    base = base:sub(1, #base - #ext) -- l'utilisateur a retape l'extension : pas de doublon
  end
  if base == "" then
    showMessage("Enter a name first")
    return
  end
  local newName = base .. ext
  if newName == actName then
    returnFromAction(nil, false) -- rien a changer
    return
  end
  if sdcard.move(joinPath(actFolder, actName), joinPath(actFolder, newName)) then
    returnFromAction(newName, false)
  else
    showMessage("Rename failed", "a file with that name may already exist")
  end
end

local function cancelRename()
  returnFromAction(nil, false)
end

-- Delete depuis la liste (la visionneuse a sa propre boite Yes / No, voir drawDeleteButton).
local function startDeleteFile(name, isDirFlag)
  local countText = nil
  if isDirFlag then
    -- dossier : refuse s'il contient des sous-dossiers, sinon annonce combien de fichiers partiront
    local items = sdcard.list(joinPath(curPath, name))
    local files = 0
    for _, nm in ipairs(items or {}) do
      if isDir(nm) then
        hideMenu()
        mode = "browse"
        renderBrowse()
        showMessage("Folder has sub-folders", "delete or move them first")
        return
      end
      files = files + 1
    end
    countText = files .. " file(s) inside"
  end
  hideMenu()
  beginAction(name, false, isDirFlag)
  mode = "delfile"
  screen.box(72, DLG_X, DLG_Y, DLG_W, DLG_H, 0x1c1c1e, 8)
  screen.box(70, YES_X, YES_Y, YES_W, YES_H, 0x8b1a1a, 6)
  screen.box(71, NO_X, NO_Y, NO_W, NO_H, 0x3a3a3c, 6)
  if isDirFlag then
    -- boite plus haute (bas inchange) : titre + 2 lignes de message, tous au-dessus des boutons Yes/No
    screen.box(72, DLG_X, DLG_Y - 30, DLG_W, DLG_H + 30, 0x1c1c1e, 8)
    local t = "Delete this folder?"
    screen.label(58, DLG_X + (DLG_W - textWidth(t)) // 2, DLG_Y - 24, t, 0xffffff)
    local l1, l2 = countText, "will be deleted"
    screen.label(59, DLG_X + (DLG_W - textWidth(l1)) // 2, DLG_Y - 4, l1, 0xff453a)
    screen.label(73, DLG_X + (DLG_W - textWidth(l2)) // 2, DLG_Y + 14, l2, 0xff453a)
  else
    screen.label(58, DLG_X + 36, DLG_Y + 10, "Delete this file?", 0xffffff)
  end
  screen.label(67, YES_X + 28, YES_Y + 9, "Yes", 0xffffff)
  screen.label(68, NO_X + 31, NO_Y + 9, "No", 0xffffff)
end

local function rotateFromList(name)
  hideMenu()
  beginAction(name, false)
  sdcard.rotate(joinPath(actFolder, actName), 1) -- 90 deg horaire ; la vignette est regeneree
  returnFromAction(nil, false)
end

-- Menu d'appui long sur un fichier de la liste : Rename, Move, Delete, Rotate (de haut en bas).
-- `name` : nom d'un fichier, ou d'un DOSSIER (avec le "/" marqueur de la liste) -> menu a 3 lignes
-- Rename / Move / Delete (pas de Rotate). menuRows[pos] = index dans MENU_ROW_TXT/COL.
local menuRows = {1, 2, 3, 4}
local function startMenu(name)
  local isFolder = isDir(name)
  if isFolder then name = name:sub(2) end
  actFolder, actName, actFromViewer, actIsDir = curPath, name, false, isFolder
  mode = "menu"
  menuRows = isFolder and {1, 2, 4} or {1, 2, 3, 4}
  local n = #menuRows
  screen.box(72, MENU_X, MENU_Y, MENU_W, MENU_ROW_Y[n] + MENU_ROW_H + 14 - MENU_Y, 0x1c1c1e, 8)
  -- nom : raccourci pour tenir dans le cadre (marge 10 px de chaque cote) et centre
  local shown = fitText(name, MENU_W - 20)
  screen.label(5, MENU_X + (MENU_W - textWidth(shown)) // 2, MENU_Y + 6, shown, isFolder and 0xffd60a or 0x8e8e93)
  local rotatable = name:lower():match("%.jpe?g$") ~= nil
  for pos = 1, n do
    local i = menuRows[pos]
    screen.box(MENU_ROW_BOX[pos], MENU_X + 10, MENU_ROW_Y[pos], MENU_W - 20, MENU_ROW_H, 0x2c2c2e, 6)
    local col = MENU_ROW_COL[i]
    if i == 3 and not rotatable then col = 0x636366 end -- Rotate : photos JPEG seulement
    local txt = MENU_ROW_TXT[i]
    screen.label(MENU_ROW_LBL[pos], MENU_X + (MENU_W - textWidth(txt)) // 2, MENU_ROW_Y[pos] + 7, txt, col)
  end
end

local function closeMenu()
  hideMenu()
  mode = "browse"
  renderBrowse()
end

local function menuTouch(x, y)
  if x >= MENU_X + 10 and x < MENU_X + MENU_W - 10 then
    for pos = 1, #menuRows do
      if y >= MENU_ROW_Y[pos] and y < MENU_ROW_Y[pos] + MENU_ROW_H then
        local i, name, folder = menuRows[pos], actName, actIsDir
        if i == 1 then hideMenu(); startRename(name, false, folder)
        elseif i == 2 then startMove(name, false, folder)
        elseif i == 3 then
          if name:lower():match("%.jpe?g$") then rotateFromList(name) end
        else startDeleteFile(name, folder)
        end
        return
      end
    end
  end
  closeMenu() -- tap hors d'une ligne : ferme le menu
end

-- Boutons de la visionneuse (photo ET video). Retourne true si le tap a ete consomme.
-- Quand la boite "Delete this file?" est ouverte elle est modale : "Yes" supprime, tout autre
-- tap (No, ou ailleurs) la referme sans rien supprimer.
local function viewerButtonTouch(x, y, isPhoto)
  if CV.open then -- choix de format "Convert" : modal, tout tap est pour lui
    CV.convertDialogTouch(x, y)
    return true
  end
  if deleteArmed then
    if x >= YES_X and x < YES_X + YES_W and y >= YES_Y and y < YES_Y + YES_H then
      confirmDeleteCurrent()
    else
      disarmDelete()
    end
    return true
  end
  if y < 28 and x < 80 then
    closeViewer()
    return true
  end
  if x >= BTN_X then
    -- de haut en bas : Rename, Move, Rotate, Convert, Delete
    if y >= BTN_RENAME_Y - 2 and y < BTN_RENAME_Y + 24 then startRename(nil, true); return true end
    if y >= BTN_MOVE_Y - 2 and y < BTN_MOVE_Y + 24 then startMove(nil, true); return true end
    if isPhoto and y >= BTN_ROTATE_Y - 2 and y < BTN_ROTATE_Y + 24 then
      if viewerImageOk then rotateView() end
      return true
    end
    -- "Convert" : visible seulement s'il existe un format plus petit
    if isPhoto and y >= CV.btnY - 2 and y < CV.btnY + 24 then
      if viewerImageOk and #CV.options > 0 then CV.openConvertDialog() end
      return true
    end
    if y >= BTN_DELETE_Y - 2 and y < BTN_DELETE_Y + 24 then armDelete(); return true end
  end
  return false
end

-- ---- cycle de vie ------------------------------------------------------------------

function on_open()
  canvas.begin()
  if not loadFolder(DEFAULT_PATH) then loadFolder(ROOT) end
  canvas.clear(0x000000)
  canvas.flip()
  renderBrowse()
end

function on_touch(x, y)
  if mode == "newfolder" then
    if y >= 190 then
      if x < 160 then createNewFolder() else cancelNewFolder() end
    end
    return
  end

  if mode == "rename" then
    if y >= 190 then
      if x < 160 then confirmRename() else cancelRename() end
    end
    return
  end

  if mode == "menu" then
    menuTouch(x, y)
    return
  end

  if mode == "delfile" then
    if x >= YES_X and x < YES_X + YES_W and y >= YES_Y and y < YES_Y + YES_H then
      local target = joinPath(actFolder, actName)
      if actIsDir then
        if sdcard.rmdir(target) then
          returnFromAction(nil, true)
        else
          returnFromAction(nil, false)
          showMessage("Could not delete folder", "it may contain sub-folders")
        end
      else
        sdcard.remove(target)
        returnFromAction(nil, true)
      end
    else
      returnFromAction(nil, false) -- No / tap ailleurs : annule
    end
    return
  end

  if mode == "delfolder" then
    if y >= DF_YES_Y and y < DF_YES_Y + DF_YES_H then
      if x >= DF_YES_X and x < DF_YES_X + DF_YES_W then
        confirmDeleteFolder()
      elseif x >= DF_NO_X and x < DF_NO_X + DF_NO_W then
        cancelDeleteFolder()
      end
    end
    return
  end

  if mode == "browse" or mode == "movepick" then
    screen.hide(60); screen.hide(61) -- efface un ancien message d'erreur
    if y < LIST_TOP then
      if mode == "movepick" then
        if x >= 200 then
          leaveMovePick(false)          -- Cancel
        end
      elseif x >= 240 then              -- "SD /"
        loadFolder(ROOT)
        renderBrowse()
      end
      return
    end
    -- panneau de droite : "+ Add folder" (mode normal) / "Move here" (selecteur de destination)
    if mode == "browse" and x >= PANEL_X and y < PANEL_BOTTOM then
      startNewFolder()
      return
    end
    if mode == "movepick" and x >= 215 and y < PANEL_BOTTOM then
      moveHere()
      return
    end

    -- demarre le suivi d'un geste (glissement pour faire defiler OU tap pour ouvrir —
    -- on ne peut pas savoir lequel avant coup, voir le commentaire d'en-tete de on_tick)
    listTouchActive = true
    listDragMoved = false
    listDragStartY = y
    listDragStartScroll = scrollY
    pendingOpenTime = device.time()
    local topIndex0 = math.floor(scrollY / ROW_H)
    local row = math.floor((y - LIST_TOP + (scrollY - topIndex0 * ROW_H)) / ROW_H)
    pendingOpenIdx = topIndex0 + row + 1

  elseif mode == "view" then
    -- 2026-10-29 : en mode plein ecran (chromeHidden) les boutons sont invisibles donc inactifs ;
    -- seuls un tap au milieu (remet les textes) et le glissement (photo suivante/precedente,
    -- deplacement si zoome) restent actifs.
    if not chromeHidden then
      -- back / Delete (+ boite Yes/No) / Rotate / Move : voir viewerButtonTouch()
      if viewerButtonTouch(x, y, true) then return end
      if y >= 200 then
        if x < 50 then stepView(-1); return end
        if x >= 270 then stepView(1); return end
        if x >= ZOOM_MINUS_X0 and x < ZOOM_SPLIT_X then zoomOut(); return end
        if x >= ZOOM_SPLIT_X and x < ZOOM_PLUS_X1 then zoomIn(); return end
      end
    end
    if chromeHidden and y >= 200 and viewerImageOk then
      -- plein ecran : seuls les boutons de zoom - / + restent actifs (et visibles)
      if x >= ZOOM_MINUS_X0 and x < ZOOM_SPLIT_X then zoomOut(); return end
      if x >= ZOOM_SPLIT_X and x < ZOOM_PLUS_X1 then zoomIn(); return end
    end
    -- ni bouton ni fleche : demarre un geste (glissement = deplacement si zoome,
    -- sinon glissement horizontal = changement de photo)
    viewerDragActive = true
    viewerDragStartX, viewerDragStartY = x, y
    viewerPanStartCx, viewerPanStartCy = panCx, panCy
    viewerSwipeFired = false
    -- tap au milieu de l'ecran (sans glisser) = cacher/montrer tous les textes (voir on_release)
    viewerTapCandidate = (x >= 70 and x < 240 and y >= 40 and y < 195)

  elseif mode == "video" then
    if viewerButtonTouch(x, y, false) then return end
    if y >= 200 then
      if x < 50 then stepView(-1); return end
      if x >= 270 then stepView(1); return end
    end
    -- v11: meme logique de geste que la vue photo — on ne sait pas encore si c'est un tap
    -- (pause/lecture) ou un glissement (fichier suivant/precedent) tant que le doigt ne
    -- bouge pas ; on_drag decide en fonction de la distance parcourue, et on_tick confirme
    -- le tap (pause/lecture) si le delai passe sans qu'un glissement ne se soit produit.
    viewerDragActive = true
    viewerDragStartX, viewerDragStartY = x, y
    viewerSwipeFired = false
    videoTapPending = true
    videoTapTime = device.time()
  end
end

function on_drag(x, y)
  if mode == "browse" or mode == "movepick" then
    if not listTouchActive then return end
    local dy = y - listDragStartY
    if not listDragMoved and math.abs(dy) > 8 then listDragMoved = true end
    if listDragMoved then
      local newScroll = listDragStartScroll - dy
      local mx = maxScroll()
      if newScroll < 0 then newScroll = 0 end
      if newScroll > mx then newScroll = mx end
      if newScroll ~= scrollY then
        scrollY = newScroll
        lastScrollChangeTime = device.time()
        renderVisibleRows()
      end
    end

  elseif mode == "view" then
    if not viewerDragActive then return end
    -- un doigt qui a bouge de plus de 12 px n'est plus un simple tap (voir on_release)
    if viewerTapCandidate and (math.abs(x - viewerDragStartX) > 12 or math.abs(y - viewerDragStartY) > 12) then
      viewerTapCandidate = false
    end
    local zoom = ZOOM_LEVELS[zoomIndex]
    if zoom > 1.0 then
      -- zoome : le glissement deplace la vue sur l'image (voir canvas.view_draw)
      local dx = x - viewerDragStartX
      local dy = y - viewerDragStartY
      -- v19: panCx/panCy are fractions of the ORIGINAL (unrotated) image, but dx/dy are a
      -- finger movement on the ROTATED on-screen picture — screen axes only line up with
      -- source axes at rotation 0. Without accounting for that, dragging felt swapped/
      -- backwards as soon as "Rotate" had been tapped. The mapping below is the exact
      -- inverse of the sx/sy sampling formulas GalleryBridge.cpp's
      -- blitScratchRegionToCanvasRotated() uses for each rotation, so "content follows
      -- finger" holds regardless of which way the photo is currently rotated.
      -- v22: denomX/denomY — how many drag pixels correspond to the WHOLE image's width/
      -- height. For the lower zoom tiers the crop is zoom*320 x zoom*240 pixels of whatever
      -- resolution is currently decoded (still a fraction of the WHOLE decoded buffer, hence
      -- zoom*320/zoom*240). At the native-detail tier (canvas.view_draw's kNativeDetail
      -- ZoomThreshold, see GalleryBridge.cpp) the crop is ALWAYS exactly the 320x240
      -- viewport at true native resolution — a DIFFERENT fraction of the whole photo,
      -- origW/origH wide rather than zoom*320/zoom*240 — using the old formula there made
      -- panning roughly 2x too fast for a typical photo.
      local denomX, denomY = zoom * 320, zoom * 240
      if zoom >= 3.0 then
        local origW, origH = canvas.image_dims()
        if origW and origH and origW > 0 and origH > 0 then
          -- 4.0 = 1:1 native window (1 screen px = 1 file px); 3.0 = half-resolution window
          -- (1 screen px = 2 file px), so the same drag covers twice as much of the photo.
          local s = (zoom >= 3.5) and 1 or 2
          denomX, denomY = origW / s, origH / s
        end
      end
      local newCx, newCy
      if rotation == 1 then       -- 90 CW: screen-down -> source-right, screen-right -> source-up
        newCx = viewerPanStartCx - dy / denomY
        newCy = viewerPanStartCy + dx / denomX
      elseif rotation == 2 then   -- 180: both axes reversed
        newCx = viewerPanStartCx + dx / denomX
        newCy = viewerPanStartCy + dy / denomY
      elseif rotation == 3 then   -- 270 CW (90 CCW): screen-down -> source-left, screen-right -> source-down
        newCx = viewerPanStartCx + dy / denomY
        newCy = viewerPanStartCy - dx / denomX
      else
        newCx = viewerPanStartCx - dx / denomX
        newCy = viewerPanStartCy - dy / denomY
      end
      if newCx < 0 then newCx = 0 elseif newCx > 1 then newCx = 1 end
      if newCy < 0 then newCy = 0 elseif newCy > 1 then newCy = 1 end
      panCx, panCy = newCx, newCy
      redrawViewerImage()
    elseif not viewerSwipeFired then
      -- pas zoome : un glissement horizontal assez ample change de photo
      local totalDx = x - viewerDragStartX
      if math.abs(totalDx) > SWIPE_THRESHOLD then
        viewerSwipeFired = true
        stepView(totalDx > 0 and -1 or 1)
      end
    end

  elseif mode == "video" then
    -- v11: glissement horizontal = fichier suivant/precedent, meme en video (lisible ou
    -- non) — corrige le blocage signale quand on tombe sur un format non lu (ex .mp4)
    if not viewerDragActive or viewerSwipeFired then return end
    local totalDx = x - viewerDragStartX
    if math.abs(totalDx) > SWIPE_THRESHOLD then
      viewerSwipeFired = true
      videoTapPending = false -- c'etait un glissement, pas un tap : pas de pause/lecture
      stepView(totalDx > 0 and -1 or 1)
    end
  end
end

-- 2026-10-29 : ouvre l'entree `idx` de la liste (dossier, ".." ou fichier). Appelee au
-- RELACHEMENT du doigt (on_release) : avant, l'ouverture attendait que le doigt reste pose
-- TAP_HOLDOFF_MS, donc un tap rapide (relache avant ce delai) ne faisait rien.
local function openListEntry(idx)
  local name = entries[idx]
  if not name then return end
  local function enter(path)
    if mode == "movepick" then loadFolderDirsOnly(path) else loadFolder(path) end
    renderBrowse()
  end
  if name == ".." then
    enter(parentOf(curPath))
  elseif isDir(name) then
    enter(joinPath(curPath, name:sub(2)))
  elseif mode == "browse" then
    local mediaIdx = 0
    for i = 1, idx do
      if entries[i] ~= ".." and not isDir(entries[i]) then mediaIdx = mediaIdx + 1 end
    end
    openViewer(mediaIdx)
  end
end

function on_tick(dt)
  if mode == "movepick" then return end -- selecteur de destination : pas de vignettes a generer
  if mode == "browse" then
    -- (l'ouverture d'une ligne se fait maintenant dans on_release — voir openListEntry)

    -- appui long (doigt immobile) sur un fichier : menu Rename / Move / Delete / Rotate
    if listTouchActive and not listDragMoved and pendingOpenIdx
        and device.time() - pendingOpenTime >= LONG_PRESS_MS then
      local nm = entries[pendingOpenIdx]
      pendingOpenIdx = nil
      listTouchActive = false
      if nm and nm ~= ".." then -- fichier OU dossier
        startMenu(nm)
        return
      end
    end

    -- v23: plus aucun seuil d'attente ici — depuis que le decodage tourne sur le second
    -- coeur (voir renderPendingThumbnail() et sdcard.prewarm_thumb() dans GalleryBridge.cpp),
    -- cet appel ne bloque plus jamais, donc il n'y a plus besoin d'attendre que le
    -- defilement soit calme pour le declencher sans risque.
    -- 2026-10-29 : MAIS pas pendant le defilement. Chaque tick faisait des lectures SD (cache
    -- des vignettes, taille de fichier, lecture complete du JPEG avant de le confier a l'autre
    -- coeur) + un flip d'ecran, ce qui rendait le defilement saccade. Maintenant : rien tant
    -- que le doigt glisse, ni pendant SCROLL_QUIET_MS apres le dernier mouvement ; les
    -- vignettes apparaissent juste apres l'arret, une par tick.
    local scrolling = (listTouchActive and listDragMoved)
      or (device.time() - lastScrollChangeTime < SCROLL_QUIET_MS)
    if #entries > 0 and not scrolling then
      -- 2026-10-30 : quand tout ce qui est visible est pret (et sans doigt sur l'ecran), on genere
      -- aussi les vignettes du reste du dossier en arriere-plan -> elles sont deja la au defilement.
      if not renderPendingThumbnail() and not listTouchActive then
        prewarmNextThumbnail()
      end
    end
    return
  end

  if mode ~= "view" and mode ~= "video" then return end

  -- v11: desarme automatiquement "Suppr" si le delai de confirmation est depasse sans 2e tap
  if deleteArmed and device.time() - deleteArmTime > DELETE_CONFIRM_MS then
    disarmDelete()
  end

  -- v21: pre-genere les miniatures de la liste pendant qu'on regarde une photo — seulement en
  -- mode "view" (pas "video", pour ne jamais competer avec le budget de temps des frames video
  -- ci-dessous), et seulement si rien n'est en train de bouger sur cet ecran.
  if mode == "view" and not viewerDragActive then
    prewarmNextThumbnail()
  end

  if mode ~= "video" then return end

  -- confirme un tap (pas de glissement dans le delai) : bascule pause/lecture
  if videoTapPending and device.time() - videoTapTime > TAP_HOLDOFF_MS then
    videoTapPending = false
    if videoPath then videoPlaying = not videoPlaying end
  end

  if not videoPath or not videoPlaying then return end

  videoMsUntilNext = videoMsUntilNext - dt
  if videoMsUntilNext > 0 then return end
  videoMsUntilNext = videoMsPerFrame

  local ok = video.frame(0, 0, 320, 240)
  canvas.flip()

  if not ok then
    -- fin de la video : on reboucle depuis le debut
    video.close()
    local okOpen, _, _, msPerFrame = video.open(videoPath)
    if okOpen then
      videoMsPerFrame = math.max(33, msPerFrame or 100)
    else
      videoPath = nil -- le fichier a disparu entre-temps — on arrete plutot que de boucler sur une erreur
    end
  end
end

-- v21: le doigt vient d'etre leve (ou le glissement a ete perdu/annule) — voir la nouvelle
-- prise en charge LV_EVENT_RELEASED/LV_EVENT_PRESS_LOST dans LuaApp.cpp. Avant, il n'existait
-- AUCUN signal de relachement : listTouchActive restait "true" indefiniment des qu'un
-- glissement avait eu lieu (inoffensif pour l'ouverture d'une ligne, qui se base sur
-- listDragMoved, mais ca rendait ce booleen inutilisable comme "est-ce que ca touche encore
-- l'ecran en ce moment"). Desormais fiable, utilise pour ne jamais lancer un decodage de
-- miniature bloquant tant qu'un doigt est pose (voir on_tick).
function on_release(x, y)
  -- tap sur une ligne de la liste : le doigt n'a pas glisse -> ouvre, meme si le tap a ete tres bref
  if (mode == "browse" or mode == "movepick") and listTouchActive and not listDragMoved and pendingOpenIdx then
    local idx = pendingOpenIdx
    pendingOpenIdx = nil
    listTouchActive = false
    viewerDragActive = false
    openListEntry(idx)
    return
  end
  -- tap au milieu d'une photo (sans glisser) : cache / remet tous les textes
  if mode == "view" and viewerDragActive and viewerTapCandidate then
    viewerTapCandidate = false
    viewerDragActive = false
    toggleChrome()
    return
  end
  listTouchActive = false
  viewerDragActive = false
  viewerTapCandidate = false
end

-- Touches du clavier physique. Pour la saisie du nom d'un nouveau dossier uniquement
-- (la touche Back/effacer passe par on_back, voir plus bas).
function on_key(k)
  if isTextMode() then
    if k == "enter" then
      if mode == "rename" then confirmRename() else createNewFolder() end
    elseif k == "esc" then
      if mode == "rename" then cancelRename() else cancelNewFolder() end
    elseif #k == 1 and k:match("[%w _%-%.]") and #newFolderText < entryMax then
      newFolderText = newFolderText .. k
      drawNewFolderScreen()
    end
  elseif mode == "menu" and k == "esc" then
    closeMenu()
  elseif mode == "delfile" and (k == "esc" or k == "n") then
    returnFromAction(nil, false)
  elseif mode == "delfolder" and (k == "esc" or k == "n") then
    cancelDeleteFolder()
  elseif (mode == "view" or mode == "video") and k == "esc" then
    if CV.open then CV.closeConvertDialog() else closeViewer() end
  elseif mode == "movepick" and k == "esc" then
    leaveMovePick(false)
  end
end

-- Touche Back du clavier (le firmware la traite normalement comme "retour a l'accueil" ; on la
-- prend ici quand elle a un sens dans l'appli). Retourne true = geste consomme, l'appli reste ouverte.
function on_back()
  if CV.open then
    CV.closeConvertDialog() -- Back = "Cancel" du choix de format "Convert"
    return true
  end
  if mode == "view" or mode == "video" then
    closeViewer() -- photo/video -> liste des photos, comme le bouton "< back" a l'ecran
    return true
  end
  if isTextMode() then
    if #newFolderText > 0 then
      newFolderText = newFolderText:sub(1, #newFolderText - 1)
      drawNewFolderScreen()
    elseif mode == "rename" then
      cancelRename()
    else
      cancelNewFolder()
    end
    return true
  end
  if mode == "menu" then
    closeMenu()
    return true
  end
  if mode == "delfile" then
    returnFromAction(nil, false)
    return true
  end
  if mode == "delfolder" then
    cancelDeleteFolder() -- Back = "No"
    return true
  end
  if mode == "movepick" then
    -- navigation dans les dossiers : remonte d'un cran ; a la racine, annule le deplacement
    if curPath ~= ROOT then
      loadFolderDirsOnly(parentOf(curPath))
      renderBrowse()
    else
      leaveMovePick(false)
    end
    return true
  end
  if mode == "browse" then
    -- 2026-10-30 : comme l'entree ".. (remonter)" de la liste : dossier parent
    if curPath ~= ROOT then
      loadFolder(parentOf(curPath))
      renderBrowse()
      return true
    end
    return false -- a la racine : Back garde son comportement habituel (retour a l'accueil)
  end
  return false
end

function on_close()
  commitRotation()
  canvas.view_close()
  if videoPath then video.close() end
end
