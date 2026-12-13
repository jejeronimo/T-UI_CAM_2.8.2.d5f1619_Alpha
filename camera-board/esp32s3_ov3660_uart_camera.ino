/*
  Carte caméra ESP32-S3 + OV3660 (sans autofocus) — mode esclave UART pour le T-Deck Plus
  ------------------------------------------------------------------------------
  A copier dans : esp32s3_ov3660_uart_camera.ino (ton fichier de projet).

  CHANGEMENTS PAR RAPPORT A LA v1 :
    - Mise en veille via PWDN retiree : pas de fil PWDN soude sur cette carte,
      donc plus aucun GPIO pilote pour l'alimentation du capteur. La logique
      logicielle "cameraPoweredUp" est conservee (protection anti-bruit sur
      miroir/lampe/resolution + veille douce apres inactivite), mais elle ne
      touche plus de broche physique.
    - Resolution HD passee de 2 a 3 choix : 0x09 = 3MP (QXGA, 2048x1536),
      0x0A = 2MP (UXGA, 1600x1200), 0x0B = 1MP (XGA, 1024x768, nouveau).
    - LED "lampe" (GPIO1, active bas) et suppression de l'autofocus :
      inchange par rapport a la v1.

  FLIP 180 (2026-08-20, v4 — on retente le capteur, avec un diagnostic cette fois) :
  v3 (etiquette EXIF + flip logiciel cote T-Deck) fonctionne mais demande du calcul
  cote Gallery a chaque affichage/zoom. Le plus simple reste de loin de regler le
  CAPTEUR pour qu'il lise deja ses pixels dans le bon sens — gratuit, rien a
  calculer nulle part. C'est ce que v1 avait essaye (mirrorOn=true + SENSOR_VFLIP=1)
  et qui n'avait pas marche sur le materiel reel — apercu ET captures restaient a
  l'envers.

  HYPOTHESE SUR LA CAUSE (jamais testee, a verifier sur le materiel) : SENSOR_VFLIP
  n'a jamais ete une vraie constante decidee pour CETTE carte. Elle vient telle
  quelle de l'ancienne carte OV5640 (v19, voir le commentaire d'origine dans
  esp32s3_ov3660_uart_camera_v1.ino.old : "SENSOR_VFLIP laisse a 1 par defaut
  (valeur qui convenait a l'ancienne carte) : a re-tester sur la nouvelle").
  Autrement dit : le capteur de cette carte (OV3660, montage physique different)
  a peut-etre BESOIN d'une combinaison hmirror/vflip totalement differente pour un
  vrai 180 — et l'essai v1 n'a teste qu'UNE seule combinaison (les deux a 1), pas
  les 4 possibles. Si la bonne combinaison n'est pas celle-la, l'image reste
  visiblement "pas a l'endroit" meme si les registres sont bien ecrits (rien ne
  prouve que l'ecriture des registres echouait — juste que la combinaison testee
  n'etait probablement pas la bonne pour ce capteur-la).

  OUTIL DE TEST (nouveau, v4) : plutot que reflasher 4 fois pour essayer les 4
  combinaisons, un mini-controle par le port USB de debug (Serial, distinct du
  lien UART vers le T-Deck) — voir loop() plus bas. Ouvrir le moniteur serie de
  cette carte (PAS celui du T-Deck), avoir l'appli Photo ouverte sur le T-Deck
  pour voir l'apercu en direct, puis taper :
    h + Entree  -> bascule le miroir horizontal (hmirror)
    v + Entree  -> bascule le flip vertical (vflip)
  Chaque bascule est reappliquee immediatement et affiche l'etat courant des deux
  reglages. Essayer les 4 combinaisons (00, 01, 10, 11) en observant l'apercu a
  chaque fois : une seule doit donner une image droite (ni miroir, ni a l'envers).
  Une fois la bonne combinaison identifiee, la fixer en dur (mirrorOn/vflipOn) et
  retirer l'etiquette EXIF + le flip logiciel cote Gallery (v3, devenus inutiles).
  Si AUCUNE des 4 combinaisons ne donne une image correcte, c'est que le capteur
  ne peut vraiment pas faire ce flip lui-meme sur cette carte — dans ce cas v3
  (deja en place, fonctionnel) reste la solution.

  mirrorOn/vflipOn par defaut (2026-08-21, VALIDE sur le materiel reel) : true/false.
  Trouve via l'outil de debug ci-dessus. Un second bug, cote T-Deck (TDeckCameraBridge.cpp
  reenvoyait hmirror=OFF a chaque ouverture de l'appli Photo, ecrasant ce reglage), a ete
  corrige le meme jour — voir le commentaire pres de s_mirrorOn dans ce fichier-la.

  CADRAGE PORTRAIT SANS ROTATION (2026-08-19) : les commandes 0x0C/0x0D
  choisissent un RECADRAGE (largeur reduite au format portrait, 3:4, aucune
  rotation des pixels) plutot qu'une rotation 90 — voir cropJpegToPortrait()
  plus bas. Mecanisme separe du flip 180 ci-dessus : le recadrage reste le seul
  cas ou une capture est decodee/reencodee, et seulement quand l'utilisateur est
  explicitement en mode portrait cote appli Photo.

  DEBIT UART - RETOUR EN ARRIERE (2026-08-19) : le doublement a 1843200 tente
  precedemment n'a eu aucun effet mesurable sur la fluidite de l'apercu (donc
  ce n'etait pas le goulot d'etranglement) — repasse a 921600 pour ne plus
  courir le risque de stabilite pour rien. Des mesures de temps par frame ont
  ete ajoutees dans handlePreviewRequest() (voir plus bas) pour identifier le
  vrai goulot au prochain test materiel.

  SECURITE LAMPE (2026-08-19) : la lampe s'allumait parfois toute seule, sans
  qu'aucune appli n'ait rien demande. Cause probable : un seul octet de bruit
  de ligne (electrique, ou un reste de trafic pendant la bascule de l'UART
  entre le GPS et la camera) qui tombe par hasard sur 0x06. Avant cette
  version, un seul octet suffisait a declencher CAM_CMD_LIGHT_ON — plus aucune
  verification derriere. Desormais, allumer la lampe exige 0x06 SUIVI de 3
  octets de confirmation fixes (voir readLightOnConfirm() plus bas) qui
  doivent arriver dans les LIGHT_CONFIRM_TIMEOUT_MS qui suivent ; n'importe
  quel autre octet (ou rien du tout) et la commande est purement ignoree,
  lampe laissee eteinte. Eteindre (0x07) reste un octet unique et sans
  confirmation : un faux OFF declenche par du bruit n'est pas dangereux (au
  pire la lampe rate un allumage voulu, jamais l'inverse), donc pas besoin
  d'alourdir ce sens-la.

  BROCHAGE UART (a relier au connecteur GPS du T-Deck, TX/RX croises) :
    - Cette carte : broche IO2 = TX, broche IO0 = RX (Serial1, dedie a ce lien)
    - Le port USB-OTG (Serial, via USB CDC natif) reste libre pour le debug.
    - T-Deck GPIO43 (TX) -> cette carte IO0 (RX)
    - T-Deck GPIO44 (RX) <- cette carte IO2 (TX)
    - GND commun obligatoire entre les deux cartes.

  PROTOCOLE (921600 bauds, 8N1) — doit rester identique a TDeckCameraBridge.cpp :
    T-Deck -> camera, 1 octet commande :
      0x01  demande d'une image d'apercu (RGB565 brut, 160x120)
      0x02  demande d'une capture HD (JPEG)
      0x03  mise en veille immediate (aucune reponse attendue)
      0x04  active le miroir horizontal (aucune reponse attendue)
      0x05  desactive le miroir horizontal (aucune reponse attendue)
      0x06  allume la LED en blanc fixe - "lampe" (aucune reponse attendue) —
            DOIT etre immediatement suivi de 3 octets de confirmation fixes
            (voir LIGHT_ON_MAGIC1/2/3 ci-dessous et la note SECURITE LAMPE en
            tete de fichier) ; sans eux (ou avec de mauvaises valeurs), la
            commande est ignoree et la lampe reste eteinte.
      0x07  eteint la LED (aucune reponse attendue, pas de confirmation requise)
      0x08  demande l'etat de l'autofocus — reponse 1 octet, toujours 0xFF
            ("absent") sur cette carte OV3660
      0x09  resolution de capture HD = 3MP / QXGA  (aucune reponse attendue)
      0x0A  resolution de capture HD = 2MP / UXGA  (aucune reponse attendue)
      0x0B  resolution de capture HD = 1MP / XGA   (aucune reponse attendue)
      0x15  resolution de capture = QVGA 320x240 (palier 0, photo legere pour LoRa ; aucune reponse)
      0x0C  cadrage de capture = paysage (natif, pas de recadrage, defaut)
      0x0D  cadrage de capture = portrait (largeur recadree au format 3:4,
            AUCUNE rotation des pixels — voir CADRAGE PORTRAIT SANS ROTATION)
    camera -> T-Deck, une trame reponse (uniquement pour 0x01/0x02/0x08) :
      [0xAA 0x55]           marqueur de synchro
      [status]               0x00 = OK, 0xFF = erreur
      [len]                  4 octets little-endian, taille du payload
      [payload]              `len` octets (RGB565 brut, JPEG, ou 1 octet AF)
      [checksum]              1 octet, XOR de tous les octets du payload

  TORCHE (appli T-Torch, 2026-10-30) -- commande 0x14, trame de 6 octets, INDEPENDANTE de la session camera :
    [0x14] [0xB7] [mode] [niveau] [freq] [chk]
      mode   : 0 = eteinte, 1 = fixe, 2 = SOS, 3 = stroboscope
      niveau : luminosite 0..100 %
      freq   : frequence du stroboscope en Hz, 1..20 (ignoree dans les autres modes)
      chk    : (0x14 + 0xB7 + mode + niveau + freq) ^ 0x5A, sur 8 bits
    Toute trame invalide (bruit de ligne) est ignoree. Contrairement a la lampe de l'appli Photo
    (0x06/0x07), la torche SURVIT a la fin de session : la LED reste allumee, SOS/strobe continuent
    de tourner sur cette carte, et la carte ne passe pas en light sleep tant que la torche est active.

  Miroir horizontal : applique au niveau du capteur (s->set_hmirror), donc
  affecte a la fois l'apercu ET la capture HD. Reapplique a chaque changement
  de mode (ensureMode), comme le flip vertical.

  Reglages Arduino IDE (carte a port USB-OTG unique, pas de puce USB-serie
  separee) : Flash Mode QIO 80MHz, PSRAM OPI PSRAM, USB CDC On Boot ENABLED,
  Upload Mode USB-OTG CDC (TinyUSB).
*/

#include "esp_camera.h"
#include "img_converters.h"
#include "esp_sleep.h"
#include "driver/gpio.h"
#include "driver/ledc.h"   // T-Torch : PWM de la LED
#include "freertos/semphr.h" // T-Torch : verrou de la sortie PWM

// 2026-10-30 — VEILLE (quand l'appli Photo se ferme) :
//  1) le capteur est vraiment arrete : esp_camera_deinit() coupe l'horloge XCLK (20 MHz) et
//     libere les tampons ; la camera est re-initialisee (initCamera()) au premier apercu/capture
//     de la session suivante (~0,3 s de plus a l'ouverture de l'appli Photo).
//  2) l'ESP32-S3 passe en LIGHT SLEEP entre deux sessions et se reveille quand le T-Deck met la
//     ligne RX (IO0) a 0 (bit de start du premier octet). Le premier(s) octet(s) sont perdus ->
//     le T-Deck envoie un preambule d'octets 0x00 puis attend ~30 ms avant les vraies commandes
//     (voir tdeck_camera_claim_uart() dans TDeckCameraBridge.cpp). Les octets 0x00 sont ignores ici.
//     Garde-fous : jamais en veille tant qu'un moniteur serie USB est ouvert (debug) ni avant la
//     premiere session depuis le demarrage (reflashage/test faciles). Mettre 0 pour desactiver.
#define ENABLE_LIGHT_SLEEP 1
#define LIGHT_SLEEP_AFTER_MS 400   // inactivite avant de s'endormir (hors session)
#define WAKE_DISCARD_MS 12         // octets recus juste apres le reveil = parasites, jetes
#define WAKE_AWAKE_MS 120          // apres un reveil, reste eveille au moins ce delai (attente des vraies commandes)
#define IDLE_CPU_MHZ 80            // frequence CPU hors session
#define ACTIVE_CPU_MHZ 240         // frequence CPU pendant une session (apercu / capture)

// ---------- Brochage camera (a verifier si l'image ne s'affiche pas) ----------
#define PWDN_GPIO_NUM     -1   // pas de fil PWDN soude sur cette carte
#define RESET_GPIO_NUM    -1
#define XCLK_GPIO_NUM     15
#define SIOD_GPIO_NUM     4
#define SIOC_GPIO_NUM     5
#define Y9_GPIO_NUM       16
#define Y8_GPIO_NUM       17
#define Y7_GPIO_NUM       18
#define Y6_GPIO_NUM       12
#define Y5_GPIO_NUM       10
#define Y4_GPIO_NUM       8
#define Y3_GPIO_NUM       9
#define Y2_GPIO_NUM       11
#define VSYNC_GPIO_NUM    6
#define HREF_GPIO_NUM     7
#define PCLK_GPIO_NUM     13

// ---------- Lien UART vers le T-Deck ----------
#define LINK_TX_PIN 2
#define LINK_RX_PIN 0
// v5 (2026-08-20) : repasse a 1843200. v21 avait remis 921600 parce que doubler n'aidait pas
// L'APERCU (frames de 160x120 RGB565 = 38400 octets, jamais le facteur limitant — voir le
// diag timing plus bas). Mais une CAPTURE HD envoie un JPEG bien plus gros (~140Ko en
// paysage, ~94Ko en portrait mesures sur materiel reel) et le temps de transmission UART est
// directement proportionnel au debit : a 921600 bauds (8N1 = 92160 octets/s effectifs), 140Ko
// prend a lui seul ~1.55s — l'essentiel des ~2s d'attente mesurees pour une capture paysage.
// A 1843200, ~0.78s au lieu de ~1.55s. Valeur deja testee une fois sur ce materiel (v20) sans
// probleme de stabilite signale — seul son (in)utilite avait motive le retour en arriere, pas
// une panne. MUST match CAMERA_LINK_BAUD in TDeckCameraBridge.cpp exactly.
#define LINK_BAUD   1843200

#define CAM_CMD_PREVIEW    0x01
#define CAM_CMD_CAPTURE    0x02
#define CAM_CMD_SLEEP      0x03  // fire-and-forget
#define CAM_CMD_MIRROR_ON  0x04  // fire-and-forget
#define CAM_CMD_MIRROR_OFF 0x05  // fire-and-forget
#define CAM_CMD_LIGHT_ON   0x06  // fire-and-forget
#define CAM_CMD_LIGHT_OFF  0x07  // fire-and-forget
#define CAM_CMD_AF_STATUS  0x08  // reponse 1 octet, toujours 0xFF ici
#define CAM_CMD_RES_3MP    0x09  // fire-and-forget — QXGA
#define CAM_CMD_RES_2MP    0x0A  // fire-and-forget — UXGA
#define CAM_CMD_RES_1MP    0x0B  // fire-and-forget — XGA
#define CAM_CMD_RES_QVGA   0x15  // fire-and-forget — QVGA 320x240 (palier 0)
#define CAM_CMD_ORIENT_LANDSCAPE 0x0C // fire-and-forget — v20
#define CAM_CMD_ORIENT_PORTRAIT  0x0D // fire-and-forget — v20
#define CAM_CMD_ZOOM_BASE        0x0E // fire-and-forget — 0x0E..0x12 = palier de zoom 0..4 (2026-10-30)
#define CAM_CMD_ZOOM_LAST        0x12
#define CAM_CMD_PREVIEW_JPEG     0x13 // 2026-10-30 : apercu envoye en JPEG 160x120 (~5 Ko au lieu de 38 Ko) -> bien plus fluide
#define CAM_CMD_WAKE_PAD         0x00 // octet de reveil (ignore) envoye par le T-Deck avant ses commandes

// Paliers du zoom numerique avant capture (recadrage centre) — identiques cote T-Deck/appli Photo.
static const float kZoomLevels[5] = {1.0f, 1.5f, 2.0f, 3.0f, 4.0f};
static int zoomIdx = 0;

#define ORIENT_LANDSCAPE 0
#define ORIENT_PORTRAIT  1

// Confirmation sequence required right after CAM_CMD_LIGHT_ON — see the
// SECURITE LAMPE note at the top of this file. Arbitrary fixed bytes; only
// matters that they're specific enough that line noise essentially never
// reproduces all 3 in the right order right after a stray 0x06.
#define LIGHT_ON_MAGIC1 0x9E
#define LIGHT_ON_MAGIC2 0x35
#define LIGHT_ON_MAGIC3 0x7C
#define LIGHT_CONFIRM_TIMEOUT_MS 50

#define PREVIEW_W 160
#define PREVIEW_H 120

// Filet de securite si la commande 0x03 n'arrive jamais (deconnexion brutale,
// reset du T-Deck pendant que l'appli est ouverte...).
#define IDLE_POWEROFF_MS 8000

// Mode courant du capteur : simple int + constantes, PAS un enum.
#define MODE_NONE    0
#define MODE_PREVIEW 1
#define MODE_CAPTURE 2

// ---------- LED "lampe" — simple LED blanche sur transistor, GPIO1, ACTIVE BAS ----------
#define LAMP_GPIO_NUM 1
static bool lightOn = false; // legacy (appli Photo) : etat logique de la lampe pleine puissance

// ============================================================================================
// TORCH BEGIN -- appli T-Torch (2026-10-30)
// ============================================================================================
// La LED blanche (GPIO1, transistor, ACTIF BAS) est desormais pilotee en PWM par le peripherique
// LEDC (timer 2 / canal 4 : le timer 0 / canal 0 sont pris par l'horloge XCLK de la camera).
// La sortie est INVERSEE par le GPIO matrix : duty 0 = LED eteinte (broche a HIGH), duty max = pleine
// puissance. Une courbe quadratique rend le curseur 0..100 % lineaire a l'oeil.
//
// Deux demandeurs se partagent la LED :
//   - lampLegacy : appli Photo (CAM_CMD_LIGHT_ON/OFF, 0x06/0x07). Pleine puissance, liee a la session
//                  camera (eteinte a la fin de session, exactement comme avant).
//   - torch*     : appli T-Torch (CAM_CMD_TORCH, 0x14). Fixe / SOS / stroboscope + luminosite 0..100 %.
//                  INDEPENDANTE de la session camera : la LED reste allumee quand l'appli est quittee,
//                  que le T-Deck rend le port UART au GPS, ou que le capteur s'endort.
//
// Les motifs sont generes par une tache FreeRTOS (coeur 0), pas par loop() qui est bloquee pendant
// les captures. Tant que la torche est active, la carte ne passe PAS en light sleep (voir loop()).
// ============================================================================================
#define CAM_CMD_TORCH            0x14
#define TORCH_MAGIC              0xB7
#define TORCH_CHK_XOR            0x5A
#define TORCH_FRAME_TIMEOUT_MS   50

#define TORCH_OFF     0
#define TORCH_STEADY  1
#define TORCH_SOS     2
#define TORCH_STROBE  3
#define TORCH_RATE_MIN 1
#define TORCH_RATE_MAX 20

#define TORCH_LEDC_MODE     LEDC_LOW_SPEED_MODE
#define TORCH_LEDC_TIMER    LEDC_TIMER_2
#define TORCH_LEDC_CHANNEL  LEDC_CHANNEL_4
#define TORCH_PWM_BITS      LEDC_TIMER_10_BIT
#define TORCH_PWM_FULL      1024      // duty max = 2^10 : sortie constamment active
#define TORCH_PWM_HZ        5000

// TORCH-PURE BEGIN (aucun acces materiel ici : teste sur PC)
static uint8_t torchChecksum(uint8_t mode, uint8_t level, uint8_t rate) {
  return (uint8_t)((CAM_CMD_TORCH + TORCH_MAGIC + mode + level + rate) ^ TORCH_CHK_XOR);
}

// Luminosite 0..100 % -> rapport cyclique. Courbe en carre (gamma ~2) ; 1 % reste visible.
static uint32_t torchDutyForLevel(int level) {
  if (level <= 0) return 0;
  if (level >= 100) return TORCH_PWM_FULL;
  uint32_t d = ((uint32_t)level * (uint32_t)level * (uint32_t)TORCH_PWM_FULL) / 10000UL;
  return d < 1 ? 1 : d;
}

// SOS international : point = 1 unite (200 ms), trait = 3, espace entre signes = 1, entre lettres = 3,
// pause de fin de mot = 7. Les indices pairs sont des phases ALLUMEES, les impairs des phases eteintes.
static const uint16_t SOS_PATTERN_MS[] = {
  200, 200, 200, 200, 200, 600,    // S : . . .   puis espace de lettre
  600, 200, 600, 200, 600, 600,    // O : - - -   puis espace de lettre
  200, 200, 200, 200, 200, 1400    // S : . . .   puis pause de fin de mot
};
#define SOS_PATTERN_N (sizeof(SOS_PATTERN_MS) / sizeof(SOS_PATTERN_MS[0]))

static bool sosIsOn(uint32_t t) {
  uint32_t total = 0;
  for (size_t i = 0; i < SOS_PATTERN_N; i++) total += SOS_PATTERN_MS[i];
  uint32_t m = t % total;
  for (size_t i = 0; i < SOS_PATTERN_N; i++) {
    if (m < SOS_PATTERN_MS[i]) return (i % 2) == 0;
    m -= SOS_PATTERN_MS[i];
  }
  return false;
}

// Eclairs courts (30 % de la periode, 8 ms minimum) : plus net qu'un 50 % a haute frequence.
static bool strobeIsOn(uint32_t t, int hz) {
  if (hz < TORCH_RATE_MIN) hz = TORCH_RATE_MIN;
  if (hz > TORCH_RATE_MAX) hz = TORCH_RATE_MAX;
  uint32_t period = 1000UL / (uint32_t)hz;
  uint32_t onMs = period * 30UL / 100UL;
  if (onMs < 8) onMs = 8;
  return (t % period) < onMs;
}
// TORCH-PURE END

static volatile uint8_t  torchMode  = TORCH_OFF;
static volatile uint8_t  torchLevel = 100;
static volatile uint8_t  torchRate  = 5;
static volatile uint32_t torchEpoch = 0;      // instant (millis) de depart du motif courant
static volatile bool     lampLegacy = false;  // lampe de l'appli Photo (pleine puissance)

// Ces deux fonctions ne concernent QUE la lampe de l'appli Photo : elles ne touchent jamais la torche.
static void lampOff()   { lampLegacy = false; }
static void lampWhite() { lampLegacy = true; }

static void torchSetDuty(uint32_t d) {
  ledc_set_duty(TORCH_LEDC_MODE, TORCH_LEDC_CHANNEL, d);
  ledc_update_duty(TORCH_LEDC_MODE, TORCH_LEDC_CHANNEL);
}

// Rapport cyclique voulu a l'instant `now`, d'apres l'etat courant (lampe Photo, fixe, SOS, strobe).
static uint32_t torchWantedDuty(uint32_t now) {
  if (lampLegacy) return TORCH_PWM_FULL;
  uint8_t m = torchMode;
  if (m == TORCH_STEADY) return torchDutyForLevel(torchLevel);
  if (m == TORCH_SOS) return sosIsOn(now - torchEpoch) ? torchDutyForLevel(torchLevel) : 0;
  if (m == TORCH_STROBE) return strobeIsOn(now - torchEpoch, torchRate) ? torchDutyForLevel(torchLevel) : 0;
  return 0;
}

// Duty REELLEMENT programme dans le LEDC (0xFFFFFFFF = jamais ecrit depuis le demarrage).
static volatile uint32_t torchDutyNow = 0xFFFFFFFFUL;
static SemaphoreHandle_t torchLock = NULL;

// Programme la sortie PWM d'apres l'etat courant. Appelee par la tache des motifs ET, tout de suite,
// par handleTorchCommand(). Le verrou rend "calculer + ecrire + memoriser" indivisible, donc
// torchDutyNow ne ment jamais sur l'etat reel de la LED.
//
// BUG corrige (2026-10-30) : avant, seule la tache (1 ms plus tard) appliquait la commande. Or une
// trame torche ne comptait pas comme activite : apres une extinction la carte s'endormait (light sleep)
// IMMEDIATEMENT, avant que la tache ait ecrit duty = 0 -> PWM gele, LED restee allumee. Typique en
// allumant/eteignant plusieurs fois de suite.
static void torchApply() {
  xSemaphoreTake(torchLock, portMAX_DELAY);
  uint32_t duty = torchWantedDuty(millis());
  if (duty != torchDutyNow) {
    torchSetDuty(duty);
    torchDutyNow = duty;
  }
  xSemaphoreGive(torchLock);
}

// La carte n'a le droit de s'endormir que LED reellement eteinte (et plus personne ne la demande).
static bool torchMaySleep() {
  return torchMode == TORCH_OFF && !lampLegacy && torchDutyNow == 0;
}

static void torchTask(void *arg) {
  (void)arg;
  for (;;) {
    torchApply();
    vTaskDelay(1); // 1 tick minimum : un vTaskDelay(0) affamerait la tache idle du coeur 0
  }
}

static void torchInit() {
  torchLock = xSemaphoreCreateMutex();
  pinMode(LAMP_GPIO_NUM, OUTPUT);
  digitalWrite(LAMP_GPIO_NUM, HIGH); // etat sur (actif bas = eteinte) avant de confier la broche a LEDC

  ledc_timer_config_t tcfg = {};
  tcfg.speed_mode      = TORCH_LEDC_MODE;
  tcfg.duty_resolution = TORCH_PWM_BITS;
  tcfg.timer_num       = TORCH_LEDC_TIMER;
  tcfg.freq_hz         = TORCH_PWM_HZ;
  tcfg.clk_cfg         = LEDC_AUTO_CLK;
  ledc_timer_config(&tcfg);

  ledc_channel_config_t ccfg = {};
  ccfg.gpio_num   = LAMP_GPIO_NUM;
  ccfg.speed_mode = TORCH_LEDC_MODE;
  ccfg.channel    = TORCH_LEDC_CHANNEL;
  ccfg.intr_type  = LEDC_INTR_DISABLE;
  ccfg.timer_sel  = TORCH_LEDC_TIMER;
  ccfg.duty       = 0;
  ccfg.hpoint     = 0;
  ccfg.flags.output_invert = 1; // LED active a l'etat bas
  ledc_channel_config(&ccfg);
  torchApply(); // duty 0 ecrit et memorise tout de suite (torchDutyNow = 0)

  xTaskCreatePinnedToCore(torchTask, "torch", 4096, NULL, 2, NULL, 0);
}

// Lit les 5 octets qui suivent CAM_CMD_TORCH, les valide, puis applique l'etat IMMEDIATEMENT (torchApply).
// Toute trame incomplete, mal formee ou hors bornes est ignoree en silence (bruit de ligne).
// Resynchronisation : si les 5 octets lus sont invalides, un 0x14 parmi eux peut etre le debut de la
// trame suivante (cas d'une trame tronquee au reveil) : on repart de la.
static void handleTorchCommand() {
  uint8_t b[5];
  int have = 0;
  uint32_t t0 = millis();
  for (;;) {
    while (have < 5) {
      while (!Serial1.available()) {
        if (millis() - t0 > TORCH_FRAME_TIMEOUT_MS) return;
      }
      b[have++] = (uint8_t)Serial1.read();
    }

    uint8_t mode = b[1], level = b[2], rate = b[3];
    bool valid = b[0] == TORCH_MAGIC && b[4] == torchChecksum(mode, level, rate) &&
                 mode <= TORCH_STROBE && level <= 100 && rate >= TORCH_RATE_MIN && rate <= TORCH_RATE_MAX;
    if (valid) {
      // Le motif ne repart de zero que si le mode (ou la frequence du strobe) change : renvoyer la meme
      // trame (le T-Deck la double par securite) ou changer seulement la luminosite ne le perturbe pas.
      bool restart = (mode != torchMode) || (mode == TORCH_STROBE && rate != torchRate);
      if (restart) torchEpoch = millis();
      torchLevel = level;
      torchRate  = rate;
      torchMode  = mode;
      torchApply(); // la LED suit tout de suite, sans attendre la tache
      if (restart) Serial.printf("Torche : mode=%u niveau=%u%% freq=%uHz\n", mode, level, rate);
      return;
    }

    int s = -1;
    for (int i = 0; i < 5; i++) if (b[i] == CAM_CMD_TORCH) { s = i; break; }
    if (s < 0) return;
    have = 4 - s;                       // octets deja lus apres ce 0x14
    for (int i = 0; i < have; i++) b[i] = b[s + 1 + i];
  }
}
// ============================================================================================
// TORCH END
// ============================================================================================

static bool cameraPoweredUp = false;
static uint32_t lastCommandMillis = 0;
// v5 (2026-08-21, VALIDATED on real hardware): mirrorOn=true, vflipOn=false is the combination
// that gives a right-side-up image on THIS board — found via the Serial 'v' then 'h' debug
// toggle (starting from the old false/true defaults: 'v' -> vflipOn false, 'h' -> mirrorOn
// true). These are now the compiled defaults, not just a runtime toggle: the debug toggle is
// runtime-only state that resets to whatever is compiled in here on every reboot/reflash, so
// leaving the OLD (never-validated) defaults in place after confirming the right combo meant
// the fix silently reverted on every power cycle — reported back as "l'apercu est toujours a
// l'envers... depuis plusieurs modifs". (A SEPARATE bug compounded this: the T-Deck side was
// also unconditionally re-sending a stale hmirror=OFF command on every camera.begin() — fixed
// in TDeckCameraBridge.cpp the same day, see its s_mirrorOn comment. Both had to be fixed
// together; either alone would have kept the symptom visible.)
static bool mirrorOn = true;
static bool vflipOn = false;
// v4 (2026-08-20, CONFIRME) : corrige le bug de couleurs en mode portrait — voir la note
// dans cropJpegToPortrait(). Bascule 'c' gardee comme filet de securite (voir
// handleDebugSerial()), au cas ou.
static bool colorSwapOn = true;
static int resTier = 3; // 3 = QXGA (~3Mp), 2 = UXGA (~2Mp), 1 = XGA (~1Mp), 0 = QVGA 320x240
static int captureOrientation = ORIENT_LANDSCAPE; // v2 — see CADRAGE PORTRAIT SANS ROTATION note at top
static int currentMode = MODE_NONE;

// ---------- Session logique (pas de fil PWDN sur cette carte) ----------
// Ces deux fonctions ne pilotent plus aucun GPIO : elles gerent seulement
// l'etat logiciel "session active", utilise pour (a) ignorer le bruit de
// ligne quand l'appli Photo est fermee (miroir/lampe/resolution) et (b) la
// veille douce apres IDLE_POWEROFF_MS d'inactivite.
bool initCamera(); // definie plus bas

static bool cameraInitialized = false;     // esp_camera_init() actif (XCLK en marche)
static bool sessionSeen = false;           // une vraie session a eu lieu depuis le demarrage
static uint32_t lastActivityMs = 0;        // dernier octet recu / derniere fin de session

// 2026-10-30 : plus seulement un drapeau logiciel — le capteur est reellement arrete
// (esp_camera_deinit coupe XCLK et libere les tampons) et la lampe eteinte. Les reglages
// (miroir, flip, resolution, orientation, zoom) sont des variables et survivent.
void cameraPowerDown() {
  Serial.println("Fin de session camera : capteur arrete (deinit), lampe eteinte");
  lightOn = false;
  lampOff();
  if (cameraInitialized) {
    // Mise en veille logicielle du capteur OV3660 (registre SYSTEM_CTRL0 0x3008, bit 6 = power down)
    // AVANT de couper son horloge ; un nouveau esp_camera_init() le reveille (reset logiciel).
    sensor_t* s = esp_camera_sensor_get();
    if (s && s->id.PID == OV3660_PID) s->set_reg(s, 0x3008, 0xFF, 0x42);
    esp_camera_deinit();
    cameraInitialized = false;
  }
  cameraPoweredUp = false;
  currentMode = MODE_NONE;
  lastActivityMs = millis();
  setCpuFrequencyMhz(IDLE_CPU_MHZ); // CPU ralenti hors session (UART 1,8 Mbaud OK : l'APB reste a 80 MHz)
}

bool cameraPowerUp() {
  setCpuFrequencyMhz(ACTIVE_CPU_MHZ);
  if (!cameraInitialized) {
    if (!initCamera()) {
      Serial.println("Reveil camera : echec de initCamera()");
      return false;
    }
    cameraInitialized = true;
  }
  cameraPoweredUp = true;
  sessionSeen = true;
  return true;
}

bool initCamera() {
  camera_config_t config;
  config.ledc_channel = LEDC_CHANNEL_0;
  config.ledc_timer   = LEDC_TIMER_0;
  config.pin_d0 = Y2_GPIO_NUM;
  config.pin_d1 = Y3_GPIO_NUM;
  config.pin_d2 = Y4_GPIO_NUM;
  config.pin_d3 = Y5_GPIO_NUM;
  config.pin_d4 = Y6_GPIO_NUM;
  config.pin_d5 = Y7_GPIO_NUM;
  config.pin_d6 = Y8_GPIO_NUM;
  config.pin_d7 = Y9_GPIO_NUM;
  config.pin_xclk = XCLK_GPIO_NUM;
  config.pin_pclk = PCLK_GPIO_NUM;
  config.pin_vsync = VSYNC_GPIO_NUM;
  config.pin_href = HREF_GPIO_NUM;
  config.pin_sccb_sda = SIOD_GPIO_NUM;
  config.pin_sccb_scl = SIOC_GPIO_NUM;
  config.pin_pwdn = PWDN_GPIO_NUM;
  config.pin_reset = RESET_GPIO_NUM;
  config.xclk_freq_hz = 20000000;
  config.pixel_format = PIXFORMAT_JPEG; // toujours JPEG ; l'apercu est reconverti en RGB565 ci-dessous

  if (psramFound()) {
    config.frame_size = FRAMESIZE_QXGA; // ecrase de toute facon par ensureMode() au premier usage
    config.jpeg_quality = 10;
    config.fb_count = 1;
    config.fb_location = CAMERA_FB_IN_PSRAM;
    config.grab_mode = CAMERA_GRAB_LATEST;
  } else {
    config.frame_size = FRAMESIZE_SVGA;
    config.jpeg_quality = 12;
    config.fb_count = 1;
    config.fb_location = CAMERA_FB_IN_DRAM;
  }

  esp_err_t err = esp_camera_init(&config);
  if (err != ESP_OK) {
    Serial.printf("Echec init camera : 0x%x\n", err);
    return false;
  }

  sensor_t* s = esp_camera_sensor_get();
  if (s) {
    s->set_hmirror(s, mirrorOn ? 1 : 0);
    s->set_vflip(s, vflipOn ? 1 : 0);
  }
  currentMode = MODE_NONE;
  return true;
}

// S'assure que le capteur est dans le mode demande, sans le reconfigurer si
// c'est deja le cas.
void ensureMode(int wanted) {
  if (currentMode == wanted) return;

  sensor_t* s = esp_camera_sensor_get();
  if (!s) return;

  uint16_t wantW, wantH;
  if (wanted == MODE_PREVIEW) {
    // 2026-10-30 : qualite JPEG un peu meilleure pour l'apercu (6 au lieu de 10 ; plus petit = meilleur) :
    // moins d'artefacts de compression, pour quelques Ko de plus seulement (~+15 ms sur la liaison).
    s->set_quality(s, 6);
    s->set_framesize(s, FRAMESIZE_QQVGA); // 160x120
    wantW = PREVIEW_W;
    wantH = PREVIEW_H;
  } else { // MODE_CAPTURE
    s->set_quality(s, 10); // qualite des photos inchangee (voir config.jpeg_quality dans initCamera)
    if (psramFound()) {
      if (resTier == 3) {
        s->set_framesize(s, FRAMESIZE_QXGA); // 2048x1536, ~3Mp (max natif OV3660)
        wantW = 2048; wantH = 1536;
      } else if (resTier == 2) {
        s->set_framesize(s, FRAMESIZE_UXGA); // 1600x1200, ~1.9Mp
        wantW = 1600; wantH = 1200;
      } else if (resTier == 1) {
        s->set_framesize(s, FRAMESIZE_XGA);  // 1024x768, ~0.8Mp
        wantW = 1024; wantH = 768;
      } else {
        s->set_framesize(s, FRAMESIZE_QVGA); // 320x240, ~0.08Mp (photo legere, ~10-20 Ko)
        wantW = 320; wantH = 240;
      }
    } else {
      s->set_framesize(s, FRAMESIZE_SVGA);
      wantW = 800; wantH = 600;
    }
  }
  s->set_hmirror(s, mirrorOn ? 1 : 0); // reapplique au cas ou set_framesize() l'aurait reinitialise
  s->set_vflip(s, vflipOn ? 1 : 0);    // idem pour le flip vertical
  currentMode = wanted;

  // Le capteur met un ou deux frames a vraiment appliquer une nouvelle
  // resolution en interne. On vide donc activement les frames jusqu'a en
  // obtenir une aux bonnes dimensions (ou on abandonne apres quelques
  // essais, pour ne jamais bloquer indefiniment).
  // 2026-11-21 : en JPEG, fb->width/height sont ceux de la config, pas ceux reellement sortis par le
  // capteur : le test "bonnes dimensions" passait donc des la 1re image, prise alors que le capteur
  // changeait encore de mode -> photo 2MP parfois tassee et sombre a gauche, blanche a droite.
  // On jette maintenant toujours au moins 2 images apres un changement de taille (exposition et
  // timings stabilises), puis on garde la boucle de securite sur les dimensions.
  for (int tries = 0; tries < 6; tries++) {
    camera_fb_t* fb = esp_camera_fb_get();
    if (!fb) break;
    bool matches = (fb->width == wantW && fb->height == wantH);
    esp_camera_fb_return(fb);
    if (matches && tries >= 1) break;
  }
}

// ---------- Trame protocole ----------
void sendFrame(uint8_t status, const uint8_t* payload, uint32_t len) {
  Serial1.write((uint8_t)0xAA);
  Serial1.write((uint8_t)0x55);
  Serial1.write(status);

  uint8_t lenBytes[4] = {
    (uint8_t)(len & 0xFF), (uint8_t)((len >> 8) & 0xFF),
    (uint8_t)((len >> 16) & 0xFF), (uint8_t)((len >> 24) & 0xFF)
  };
  Serial1.write(lenBytes, 4);

  uint8_t checksum = 0;
  if (payload && len > 0) {
    Serial1.write(payload, len);
    for (uint32_t i = 0; i < len; i++) checksum ^= payload[i];
  }
  Serial1.write(checksum);
  Serial1.flush();
}

void sendError() {
  sendFrame(0xFF, nullptr, 0);
}

// Reads exactly the 3 bytes that must follow CAM_CMD_LIGHT_ON, within
// LIGHT_CONFIRM_TIMEOUT_MS total. Returns true only if all 3 match the magic
// sequence, in order. A timeout (nothing else arrives) or any mismatched
// byte is treated as line noise, not a real command — see SECURITE LAMPE
// note at the top of this file. Blocking, but bounded to a few tens of ms at
// most and only ever entered right after seeing 0x06, so it can't stall
// preview/capture handling in any noticeable way.
bool readLightOnConfirm() {
  const uint8_t need[3] = {LIGHT_ON_MAGIC1, LIGHT_ON_MAGIC2, LIGHT_ON_MAGIC3};
  uint32_t start = millis();
  for (int i = 0; i < 3; i++) {
    while (!Serial1.available()) {
      if (millis() - start > LIGHT_CONFIRM_TIMEOUT_MS) return false;
    }
    uint8_t b = (uint8_t)Serial1.read();
    if (b != need[i]) return false;
  }
  return true;
}

// ---------- Commandes ----------
// 2026-08-19: diagnostic timing — doubling LINK_BAUD didn't help preview smoothness, so the
// bottleneck must be elsewhere. This prints, every PREVIEW_DIAG_EVERY calls, how long
// esp_camera_fb_get() (sensor capture) and jpg2rgb565() (JPEG->RGB565 conversion) each took,
// plus the gap since the previous preview request (shows the real end-to-end frame interval
// as seen from this side, independent of anything the T-Deck does). Negligible overhead
// (a handful of millis() calls + an occasional Serial.printf), safe to leave in.
#define PREVIEW_DIAG_EVERY 15
static uint32_t sPreviewDiagCount = 0;
static uint32_t sPreviewLastRequestMs = 0;

void handlePreviewRequest() {
  uint32_t tRequest = millis();
  uint32_t sinceLastMs = sPreviewLastRequestMs ? (tRequest - sPreviewLastRequestMs) : 0;
  sPreviewLastRequestMs = tRequest;

  ensureMode(MODE_PREVIEW);

  uint32_t tFbStart = millis();
  camera_fb_t* fb = esp_camera_fb_get();
  uint32_t tFbEnd = millis();
  if (!fb) {
    Serial.println("Echec capture (preview)");
    sendError();
    return;
  }

  // Filet de securite critique. Ne JAMAIS decoder une frame dont les
  // dimensions ne correspondent pas au tampon fixe ci-dessous.
  if (fb->width != PREVIEW_W || fb->height != PREVIEW_H) {
    Serial.printf("Frame apercu de taille inattendue (%dx%d au lieu de %dx%d), ignoree\n",
                  fb->width, fb->height, PREVIEW_W, PREVIEW_H);
    esp_camera_fb_return(fb);
    sendError();
    return;
  }

  static uint8_t rgbBuf[PREVIEW_W * PREVIEW_H * 2]; // RGB565
  static uint8_t zoomBuf[PREVIEW_W * PREVIEW_H * 2]; // apercu zoome (voir plus bas)
  uint32_t tDecodeStart = millis();
  bool ok = jpg2rgb565(fb->buf, fb->len, rgbBuf, JPG_SCALE_NONE);
  uint32_t tDecodeEnd = millis();
  esp_camera_fb_return(fb);

  if (!ok) {
    Serial.println("Echec conversion RGB565 (preview)");
    sendError();
    return;
  }

  // v4 (2026-08-20) : le rotate180InPlace() qui etait ici a ete retire. Il masquait l'etat
  // reel du capteur — l'apercu semblait "deja a l'endroit" independamment de hmirror/vflip,
  // ce qui a fausse un premier test (l'utilisateur n'a pas eu besoin de toucher h/v car ce
  // correctif logiciel compensait silencieusement). Toute la logique d'orientation passe
  // maintenant PAR LE CAPTEUR (mirrorOn/vflipOn, voir le debug 'h'/'v' dans loop()) : une fois
  // la bonne combinaison trouvee, apercu ET capture sortent corrects sans aucun traitement
  // logiciel ici. rotate180InPlace() reste definie plus bas (utilisee nulle part pour le
  // moment) au cas ou le reglage capteur s'avererait insuffisant sur cette carte.

  sPreviewDiagCount++;
  if (sPreviewDiagCount % PREVIEW_DIAG_EVERY == 0) {
    Serial.printf("[preview diag] intervalle=%ums fb_get=%ums jpg2rgb565=%ums\n",
                  sinceLastMs, (unsigned)(tFbEnd - tFbStart), (unsigned)(tDecodeEnd - tDecodeStart));
  }

  if (zoomIdx > 0) {
    // Zoom numerique de l'apercu : recadre le centre de la frame 160x120 puis l'agrandit au
    // plus proche voisin a la taille complete (meme taille de trame -> protocole inchange). La
    // capture HD applique le MEME recadrage centre (voir handleCaptureRequest), donc ce qu'on
    // voit dans le viseur est ce qui sera enregistre.
    const float z = kZoomLevels[zoomIdx];
    const int cw = (int)(PREVIEW_W / z), ch = (int)(PREVIEW_H / z);
    const int x0 = (PREVIEW_W - cw) / 2, y0 = (PREVIEW_H - ch) / 2;
    const uint16_t* src = (const uint16_t*)rgbBuf;
    uint16_t* dst = (uint16_t*)zoomBuf;
    for (int dy = 0; dy < PREVIEW_H; dy++) {
      const uint16_t* srow = src + (size_t)(y0 + dy * ch / PREVIEW_H) * PREVIEW_W;
      uint16_t* drow = dst + (size_t)dy * PREVIEW_W;
      for (int dx = 0; dx < PREVIEW_W; dx++) drow[dx] = srow[x0 + dx * cw / PREVIEW_W];
    }
    sendFrame(0x00, zoomBuf, sizeof(zoomBuf));
    return;
  }

  sendFrame(0x00, rgbBuf, sizeof(rgbBuf));
}

// 2026-10-30 : apercu en JPEG. Le capteur fournit DEJA une image JPEG 160x120 (~4-8 Ko) : on
// l'envoie telle quelle (sans zoom) au lieu du RGB565 de 38 Ko -> la liaison UART n'est plus le
// goulot d'etranglement (~25 ms au lieu de ~210 ms par image). Le T-Deck decode le JPEG.
// Avec zoom numerique : decode -> recadrage centre + agrandissement -> reencodage (meme recette,
// y compris l'inversion d'octets colorSwapOn, que le recadrage de capture validee sur materiel).
void handlePreviewJpegRequest() {
  ensureMode(MODE_PREVIEW);

  camera_fb_t* fb = esp_camera_fb_get();
  if (!fb) {
    Serial.println("Echec capture (preview jpeg)");
    sendError();
    return;
  }
  if (fb->width != PREVIEW_W || fb->height != PREVIEW_H) {
    Serial.printf("Frame apercu de taille inattendue (%dx%d), ignoree\n", fb->width, fb->height);
    esp_camera_fb_return(fb);
    sendError();
    return;
  }

  if (zoomIdx == 0) {
    sendFrame(0x00, fb->buf, fb->len);
    esp_camera_fb_return(fb);
    return;
  }

  // Zoom : deux tampons RGB565 en PSRAM, alloues une fois.
  static uint8_t* zbuf = nullptr;
  const size_t one = (size_t)PREVIEW_W * PREVIEW_H * 2;
  if (!zbuf) zbuf = (uint8_t*)heap_caps_malloc(one * 2, MALLOC_CAP_SPIRAM);
  if (!zbuf) {
    esp_camera_fb_return(fb);
    sendError();
    return;
  }
  uint8_t* rgb = zbuf;
  uint8_t* zoomed = zbuf + one;
  bool ok = jpg2rgb565(fb->buf, fb->len, rgb, JPG_SCALE_NONE);
  esp_camera_fb_return(fb);
  if (!ok) {
    sendError();
    return;
  }

  const float z = kZoomLevels[zoomIdx];
  const int cw = (int)(PREVIEW_W / z), ch = (int)(PREVIEW_H / z);
  const int x0 = (PREVIEW_W - cw) / 2, y0 = (PREVIEW_H - ch) / 2;
  const uint16_t* src = (const uint16_t*)rgb;
  uint16_t* dst = (uint16_t*)zoomed;
  for (int dy = 0; dy < PREVIEW_H; dy++) {
    const uint16_t* srow = src + (size_t)(y0 + dy * ch / PREVIEW_H) * PREVIEW_W;
    uint16_t* drow = dst + (size_t)dy * PREVIEW_W;
    for (int dx = 0; dx < PREVIEW_W; dx++) drow[dx] = srow[x0 + dx * cw / PREVIEW_W];
  }
  if (colorSwapOn) {
    for (size_t i = 0; i < (size_t)PREVIEW_W * PREVIEW_H; i++)
      dst[i] = (uint16_t)((dst[i] >> 8) | (dst[i] << 8));
  }
  uint8_t* jpegOut = nullptr;
  size_t jpegOutLen = 0;
  if (!fmt2jpg(zoomed, one, PREVIEW_W, PREVIEW_H, PIXFORMAT_RGB565, 50, &jpegOut, &jpegOutLen) || !jpegOut) {
    sendError();
    return;
  }
  sendFrame(0x00, jpegOut, (uint32_t)jpegOutLen);
  free(jpegOut);
}

// Reverses an RGB565 buffer end-to-end (last pixel becomes the first, etc.) — a genuine,
// unambiguous 180-degree rotation. NOT currently called anywhere (v4: orientation is handled
// at the sensor via mirrorOn/vflipOn — see the FLIP 180 header note and the 'h'/'v' debug
// toggle in loop()) — kept in case the sensor-register approach turns out to be insufficient
// on this board after all, so a software fallback is one call away instead of rewritten from
// scratch. In place, no second buffer needed, since a 180 rotation doesn't change width/height.
void rotate180InPlace(uint16_t* buf, size_t pixelCount) {
  size_t i = 0, j = pixelCount - 1;
  while (i < j) {
    uint16_t tmp = buf[i];
    buf[i] = buf[j];
    buf[j] = tmp;
    i++;
    j--;
  }
}

// 2026-08-19 v3 : la version precedente decodait/retournait/reencodait CHAQUE capture (meme
// en mode paysage, sans recadrage) pour appliquer le flip 180 en pixels. Sur materiel reel,
// ca a fait deux degats : ~5 secondes d'attente par photo (decode+reencode JPEG a 3MP, cout
// documente ailleurs dans ce projet comme "plusieurs secondes", desormais paye a CHAQUE
// capture au lieu de seulement en mode portrait comme avant), ET des couleurs fausses (bug
// non explique dans le pipeline jpg2rgb565->fmt2jpg a pleine resolution — jamais valide
// couleur par couleur avant, car les tests precedents portaient sur la ROTATION, pas sur la
// justesse des couleurs). Les deux venaient de la meme decision de conception : rendre ce
// chemin couteux obligatoire pour toutes les captures.
//
// Le flip 180 passe donc a une metadonnee EXIF (insertExifOrientation180() ci-dessous) :
// aucun decodage, juste quelques dizaines d'octets ajoutes au JPEG existant — rapide et sans
// risque de corruption de couleurs, car les pixels ne sont jamais touches. Cote T-Deck,
// Gallery lit desormais cette meme etiquette avant d'afficher (voir
// readJpegExifOrientation180() dans GalleryBridge.cpp) donc l'affichage sur l'appareil reste
// correct sans repasser par ce pipeline couteux. Le recadrage portrait, lui, a besoin des
// pixels (on retire des colonnes) donc garde un decode+reencode — mais seulement quand
// l'utilisateur est explicitement en mode portrait, plus a chaque capture.
// 2026-10-30 : generalise en recadrage d'une zone quelconque (cropX, cropY, cropW x cropH) —
// sert au cadrage portrait ET au zoom numerique (qui ne sont plus que deux facons de calculer
// la zone a garder). Sortie : JPEG de cropW x cropH pixels (pas de re-agrandissement).
bool cropJpegRegion(const uint8_t* jpegIn, size_t jpegInLen, int w, int h, int cropX, int cropY, int cropW, int cropH,
                    uint8_t** outJpeg, size_t* outLen) {
  size_t rawBytes = (size_t)w * (size_t)h * 2;

  // v4 diag : le mode portrait a signale a la fois "a l'envers" ET "couleurs fausses" alors
  // que ce chemin n'a PAS change ce tour-ci (seul le mode paysage a ete simplifie) — ce qui
  // pointe vers un bug deja present dans jpg2rgb565/fmt2jpg a pleine resolution, independant
  // du reste. Ces logs servent a savoir, au prochain test, si le decodage ECHOUE franchement
  // (auquel cas on tombe dans le "envoi de la version paysage non recadree" plus bas, ce qui
  // expliquerait aussi le "pas affichees en portrait") ou s'il REUSSIT mais produit des
  // pixels corrompus (ce qui pointerait plutot vers jpg2rgb565/fmt2jpg eux-memes).
  Serial.printf("Recadrage portrait : decode %dx%d, %u octets JPEG source, PSRAM libre (plus "
                "grand bloc) = %u\n",
                w, h, (unsigned)jpegInLen, (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM));

  uint16_t* raw = (uint16_t*)heap_caps_malloc(rawBytes, MALLOC_CAP_SPIRAM);
  if (!raw) {
    Serial.println("Recadrage portrait : echec allocation buffer decode");
    return false;
  }
  if (!jpg2rgb565(jpegIn, jpegInLen, (uint8_t*)raw, JPG_SCALE_NONE)) {
    Serial.println("Recadrage portrait : echec decodage JPEG (jpg2rgb565 a renvoye false)");
    free(raw);
    return false;
  }
  Serial.println("Recadrage portrait : decodage jpg2rgb565 OK");

  if (cropW > w) cropW = w; // ne jamais elargir — seulement recadrer plus petit
  if (cropH > h) cropH = h;
  if (cropX < 0) cropX = 0;
  if (cropY < 0) cropY = 0;
  if (cropX + cropW > w) cropX = w - cropW;
  if (cropY + cropH > h) cropY = h - cropH;
  Serial.printf("Recadrage : zone x=%d y=%d %dx%d (source %dx%d)\n", cropX, cropY, cropW, cropH, w, h);
  // Compactage sur place, ligne par ligne : l'indice d'ecriture (r*cropW) est toujours <= celui
  // de lecture ((cropY+r)*w + cropX), donc memmove dans l'ordre croissant ne ronge jamais ce
  // qui reste a lire.
  for (int row = 0; row < cropH; row++) {
    const uint16_t* src = raw + (size_t)(cropY + row) * w + cropX;
    uint16_t* dst = raw + (size_t)row * cropW;
    memmove(dst, src, (size_t)cropW * 2);
  }

  // v4 (2026-08-20, CONFIRME sur materiel) : jpg2rgb565 produit du RGB565 en ordre d'octets
  // "ecran" (big-endian, pense pour un envoi direct au controleur TFT), alors que fmt2jpg
  // (PIXFORMAT_RGB565) attend du RGB565 natif petit-boutiste — l'inversion des deux octets de
  // CHAQUE pixel juste avant l'encodage corrige le bug de couleurs du mode portrait
  // (rotate180InPlace, lui, deplace des pixels ENTIERS et n'etait pas concerne). colorSwapOn
  // reste une variable (plutot qu'un simple retrait du test) pour garder la bascule 'c' comme
  // filet de securite si un futur changement de librairie inverse a nouveau la convention.
  if (colorSwapOn) {
    uint16_t* px = raw;
    size_t count = (size_t)cropW * (size_t)cropH;
    for (size_t i = 0; i < count; i++)
      px[i] = (uint16_t)((px[i] >> 8) | (px[i] << 8));
  }

  uint8_t* jpegOut = nullptr;
  size_t jpegOutLen = 0;
  // Qualite 10 : meme reglage que config.jpeg_quality dans initCamera(), pour ne pas
  // degrader la qualite visuelle par rapport a une capture non retraitee.
  bool ok = fmt2jpg((uint8_t*)raw, (size_t)cropW * cropH * 2, cropW, cropH, PIXFORMAT_RGB565, 10, &jpegOut, &jpegOutLen);
  free(raw);
  if (!ok) {
    Serial.println("Recadrage portrait : echec reencodage JPEG (fmt2jpg a renvoye false)");
    return false;
  }
  Serial.printf("Recadrage : reencodage OK, %dx%d -> %u octets JPEG\n", cropW, cropH, (unsigned)jpegOutLen);

  *outJpeg = jpegOut; // le caller doit faire free() dessus (alloue par fmt2jpg)
  *outLen = jpegOutLen;
  return true;
}

// Insere un segment EXIF APP1 minimal (une seule etiquette : Orientation=3, "180 degres")
// juste apres le marqueur SOI du JPEG. Aucun decodage d'image — copie d'octets uniquement,
// donc quasi instantane et sans aucun risque de corrompre les pixels. Structure fixe
// (toujours la meme, little-endian, une seule entree IFD0) : voir readJpegExifOrientation180()
// dans GalleryBridge.cpp, qui verifie EXACTEMENT cette structure plutot que de faire un vrai
// parseur EXIF general — les deux cotes se correspondent par construction.
bool insertExifOrientation180(const uint8_t* jpegIn, size_t jpegInLen, uint8_t** outJpeg, size_t* outLen) {
  if (jpegInLen < 4 || jpegIn[0] != 0xFF || jpegIn[1] != 0xD8) {
    Serial.println("EXIF orientation : SOI JPEG absent, insertion annulee");
    return false;
  }

  static const uint8_t kExifApp1[] = {
    0xFF, 0xE1, 0x00, 0x22,                                      // APP1, longueur = 34 (2 + 32)
    'E', 'x', 'i', 'f', 0x00, 0x00,                               // "Exif\0\0"
    'I', 'I', 0x2A, 0x00, 0x08, 0x00, 0x00, 0x00,                 // en-tete TIFF (little-endian), IFD0 @ 8
    0x01, 0x00,                                                   // IFD0 : 1 entree
    0x12, 0x01, 0x03, 0x00, 0x01, 0x00, 0x00, 0x00, 0x03, 0x00, 0x00, 0x00, // Orientation = 3 (180)
    0x00, 0x00, 0x00, 0x00                                        // fin de chaine IFD
  };

  size_t newLen = jpegInLen + sizeof(kExifApp1);
  uint8_t* buf = (uint8_t*)heap_caps_malloc(newLen, MALLOC_CAP_SPIRAM);
  if (!buf) {
    Serial.println("EXIF orientation : echec allocation");
    return false;
  }

  buf[0] = 0xFF;
  buf[1] = 0xD8; // SOI
  memcpy(buf + 2, kExifApp1, sizeof(kExifApp1));
  memcpy(buf + 2 + sizeof(kExifApp1), jpegIn + 2, jpegInLen - 2);

  *outJpeg = buf;
  *outLen = newLen;
  return true;
}

void handleCaptureRequest() {
  // v5 (2026-08-20) diag : decoupage du temps total d'une capture, pour savoir precisement ou
  // va le ~2s (paysage) / ~5s (portrait) mesure par l'utilisateur — voir la note sur
  // CAMERA_LINK_BAUD/LINK_BAUD pour la part deja expliquee par le temps de transmission UART.
  uint32_t t0 = millis();
  ensureMode(MODE_CAPTURE);
  uint32_t tMode = millis();

  camera_fb_t* fb = esp_camera_fb_get();
  uint32_t tFb = millis();
  if (!fb) {
    Serial.println("Echec capture (HD)");
    sendError();
    return;
  }

  Serial.printf("Capture HD : %dx%d, %u octets\n", fb->width, fb->height, fb->len);

  // v3 : le recadrage portrait reste le seul traitement pixel (voir la note plus haut) —
  // optionnel, uniquement si l'utilisateur est en mode portrait cote appli Photo.
  const uint8_t* srcBuf = fb->buf;
  size_t srcLen = fb->len;
  uint8_t* croppedJpeg = nullptr;
  size_t croppedLen = 0;
  bool haveCropped = false;
  // 2026-10-30 : une seule zone a garder, calculee a partir du cadrage (portrait 3:4 ou paysage
  // natif) ET du zoom numerique (recadrage centre de 1/zoom). Rien a faire (donc aucun
  // decode/reencode, capture rapide) en paysage sans zoom.
  const bool portrait = (captureOrientation == ORIENT_PORTRAIT);
  if (portrait || zoomIdx > 0) {
    const float z = kZoomLevels[zoomIdx];
    int rh = (int)(fb->height / z);
    int rw = portrait ? (rh * 3) / 4 : (int)(fb->width / z); // portrait : largeur = hauteur * 3/4
    if (rw > fb->width) rw = fb->width;
    rw &= ~1; // dimensions paires
    rh &= ~1;
    int rx = ((fb->width - rw) / 2) & ~1;
    int ry = ((fb->height - rh) / 2) & ~1;
    if (cropJpegRegion(fb->buf, fb->len, fb->width, fb->height, rx, ry, rw, rh, &croppedJpeg, &croppedLen)) {
      srcBuf = croppedJpeg;
      srcLen = croppedLen;
      haveCropped = true;
    } else {
      Serial.println("Recadrage impossible (memoire insuffisante ?) - envoi de l'image complete non recadree");
    }
  }
  uint32_t tCrop = millis();

  // 2026-10-29 : plus d'etiquette EXIF Orientation=3. Le capteur sort maintenant l'image DEJA a
  // l'endroit (mirrorOn/vflipOn, valides sur le materiel), donc l'etiquette EXIF 180 faisait
  // retourner la photo une SECONDE fois cote Gallery ("les photos apparaissent a l'envers").
  // insertExifOrientation180() reste definie plus haut mais n'est plus appelee.
  uint32_t tExif = millis();
  Serial.printf("Capture HD envoyee%s : %u octets\n", haveCropped ? " (recadrage portrait)" : "",
                (unsigned)srcLen);
  sendFrame(0x00, srcBuf, srcLen);
  uint32_t tSend = millis();

  Serial.printf("[capture diag] mode=%ums fb_get=%ums crop=%ums exif=%ums envoi_uart=%ums total=%ums\n",
                (unsigned)(tMode - t0), (unsigned)(tFb - tMode), (unsigned)(tCrop - tFb),
                (unsigned)(tExif - tCrop), (unsigned)(tSend - tExif), (unsigned)(tSend - t0));

  if (haveCropped)
    free(croppedJpeg);
  esp_camera_fb_return(fb);
}

void handleAfStatusRequest() {
  // Pas de coprocesseur autofocus sur cette carte (OV3660) : toujours "absent".
  uint8_t status = 0xFF;
  sendFrame(0x00, &status, 1);
}

void setup() {
  Serial.begin(115200); // debug via USB-OTG natif (USB CDC On Boot doit etre Enabled)
  delay(500);
  Serial.println("\n--- Carte camera ESP32-S3 / OV3660 - mode UART esclave ---");
  Serial.printf("PSRAM detectee : %s\n", psramFound() ? "OUI" : "NON");

  torchInit(); // LED eteinte (PWM LEDC, sortie inversee) + lancement de la tache des motifs de la torche

  if (!initCamera()) {
    Serial.println("ARRET : verifier le brochage/alimentation de la camera.");
    while (true) delay(1000);
  }
  Serial.println("Camera initialisee avec succes.");
  cameraInitialized = true;

  cameraPowerDown(); // capteur arrete par defaut, reveil (re-init) a la premiere commande (+ CPU a IDLE_CPU_MHZ)

  Serial1.begin(LINK_BAUD, SERIAL_8N1, LINK_RX_PIN, LINK_TX_PIN);
  Serial.printf("Lien UART pret sur broche %d(TX)/broche %d(RX) a %d bauds.\n",
                LINK_TX_PIN, LINK_RX_PIN, LINK_BAUD);

  Serial.printf("[debug flip] etat de depart : hmirror=%s vflip=%s\n", mirrorOn ? "ON" : "off",
                vflipOn ? "ON" : "off");
  Serial.println("[debug flip] tape 'h' pour basculer le miroir horizontal, 'v' pour le flip "
                  "vertical, en regardant l'apercu du T-Deck (appli Photo ouverte).");
  Serial.printf("[debug couleur] inversion d'octets avant fmt2jpg (mode portrait) : %s — "
                "tape 'c' pour basculer, puis reprends une photo en portrait\n",
                colorSwapOn ? "ON" : "off");
}

// v4: live hmirror/vflip test tool over the USB debug Serial port (completely separate from
// Serial1, the UART link to the T-Deck) — see the FLIP 180 header note. Open this board's OWN
// Serial Monitor, keep the Photo app's live preview open on the T-Deck, and type 'h'/'v' to
// try all 4 combinations without reflashing. Reapplies immediately regardless of
// cameraPoweredUp (unlike the CAM_CMD_MIRROR_ON/OFF path below, which is gated to ignore line
// noise while no app session is active) — debug input over USB isn't line noise, it's
// deliberate, so there's nothing to protect against here.
void handleDebugSerial() {
  if (!Serial.available())
    return;
  int c = Serial.read();

  if (c == 'c' || c == 'C') {
    // Pas un registre capteur — juste le drapeau logiciel teste dans cropJpegToPortrait().
    // Prend effet a la PROCHAINE capture portrait, aucun apercu ne le montre.
    colorSwapOn = !colorSwapOn;
    Serial.printf("[debug couleur] inversion d'octets avant fmt2jpg = %s — reprends une photo "
                  "en portrait pour voir l'effet\n",
                  colorSwapOn ? "ON" : "off");
    return;
  }

  if (c != 'h' && c != 'H' && c != 'v' && c != 'V')
    return; // caractere non reconnu (retour a la ligne, etc.) — rien a faire

  sensor_t* s = esp_camera_sensor_get();
  if (!s)
    return;
  if (c == 'h' || c == 'H') {
    mirrorOn = !mirrorOn;
    s->set_hmirror(s, mirrorOn ? 1 : 0);
  } else {
    vflipOn = !vflipOn;
    s->set_vflip(s, vflipOn ? 1 : 0);
  }
  Serial.printf("[debug flip] hmirror=%s vflip=%s — regarde l'apercu sur le T-Deck\n",
                mirrorOn ? "ON" : "off", vflipOn ? "ON" : "off");
}

// Light sleep entre deux sessions (voir l'en-tete ENABLE_LIGHT_SLEEP). Reveil : niveau bas sur
// la ligne RX (bit de start d'un octet du T-Deck). Retourne apres le reveil, les octets
// parasites du reveil etant jetes.
static void enterLightSleep() {
#if ENABLE_LIGHT_SLEEP
  if (Serial) return;                          // moniteur serie USB ouvert : on reste eveille (debug)
  if (digitalRead(LINK_RX_PIN) == LOW) return; // un octet est en cours de reception : pas maintenant
  Serial1.flush();
  gpio_wakeup_enable((gpio_num_t)LINK_RX_PIN, GPIO_INTR_LOW_LEVEL);
  esp_sleep_enable_gpio_wakeup();
  esp_light_sleep_start();
  gpio_wakeup_disable((gpio_num_t)LINK_RX_PIN);
  // Les premiers octets arrives pendant le reveil sont corrompus/partiels : on les jette.
  uint32_t t = millis();
  while (millis() - t < WAKE_DISCARD_MS) {
    while (Serial1.available()) Serial1.read();
  }
  // Fenetre d'attente des vraies commandes : WAKE_AWAKE_MS (et non LIGHT_SLEEP_AFTER_MS) -> si ce
  // reveil n'etait que du bruit (NMEA du GPS sur la ligne partagee), on se rendort vite.
  lastActivityMs = millis() - (LIGHT_SLEEP_AFTER_MS - WAKE_AWAKE_MS);
#endif
}

void loop() {
  handleDebugSerial();

  if (Serial1.available()) {
    uint8_t cmd = (uint8_t)Serial1.read();
    // Le bruit de ligne (trames NMEA du GPS quand la liaison lui est rendue : texte >= 0x20, CR/LF)
    // ne compte PAS comme activite, sinon la carte ne se rendormait presque jamais (tiede).
    if (cameraPoweredUp || ((cmd <= CAM_CMD_PREVIEW_JPEG || cmd == CAM_CMD_RES_QVGA) && cmd != 0x0A && cmd != 0x0D)) lastActivityMs = millis();

    if (cmd == CAM_CMD_WAKE_PAD) return; // octet de reveil du T-Deck : rien a faire

    if (cmd == CAM_CMD_SLEEP) {
      if (cameraPoweredUp) cameraPowerDown();
      return;
    }

    // T-Torch : honoree meme hors session (c'est tout son but : la torche n'a pas besoin du capteur).
    // La trame de 6 octets avec octet magique + somme de controle rend un faux declenchement par du
    // bruit de ligne (NMEA du GPS quand le port lui est rendu) pratiquement impossible.
    if (cmd == CAM_CMD_TORCH) {
      handleTorchCommand();
      lastActivityMs = millis(); // une commande torche est de l'activite : on reste eveille ~400 ms (doublons, enchainements rapides)
      return;
    }

    // 2026-10-30 : zoom, resolution et orientation sont de simples reglages memorises : ils sont
    // honores meme AVANT le premier apercu (le T-Deck les envoie a l'ouverture de l'appli, quand
    // la session n'est pas encore "reveillee" — avant, ils etaient ignores). Un octet de bruit
    // ne peut au pire que changer un reglage, jamais allumer la lampe ni reveiller le capteur.
    if (cmd >= CAM_CMD_ZOOM_BASE && cmd <= CAM_CMD_ZOOM_LAST) {
      zoomIdx = cmd - CAM_CMD_ZOOM_BASE;
      Serial.printf("Zoom numerique : x%.1f\n", kZoomLevels[zoomIdx]);
      return;
    }
    if (cmd == CAM_CMD_RES_3MP || cmd == CAM_CMD_RES_2MP || cmd == CAM_CMD_RES_1MP || cmd == CAM_CMD_RES_QVGA) {
      int wantTier = (cmd == CAM_CMD_RES_3MP) ? 3 : (cmd == CAM_CMD_RES_2MP) ? 2 : (cmd == CAM_CMD_RES_1MP) ? 1 : 0;
      if (wantTier != resTier) {
        resTier = wantTier;
        currentMode = MODE_NONE; // force ensureMode() a reappliquer la taille au prochain usage
      }
      Serial.printf("Resolution capture : %s\n",
                    resTier == 3 ? "3MP (QXGA)" : resTier == 2 ? "2MP (UXGA)" : resTier == 1 ? "1MP (XGA)" : "QVGA 320x240");
      return;
    }
    if (cmd == CAM_CMD_ORIENT_LANDSCAPE || cmd == CAM_CMD_ORIENT_PORTRAIT) {
      captureOrientation = (cmd == CAM_CMD_ORIENT_PORTRAIT) ? ORIENT_PORTRAIT : ORIENT_LANDSCAPE;
      Serial.printf("Orientation de capture : %s\n",
                    captureOrientation == ORIENT_PORTRAIT ? "portrait" : "paysage");
      return;
    }

    // Miroir et lampe ne sont honores QUE pendant une session
    // active (camera deja reveillee par un vrai apercu/capture) — protege
    // contre le bruit de ligne quand l'appli Photo est fermee et que le
    // T-Deck a rendu le fil au GPS.
    if (cmd == CAM_CMD_MIRROR_ON || cmd == CAM_CMD_MIRROR_OFF) {
      if (!cameraPoweredUp) return;
      mirrorOn = (cmd == CAM_CMD_MIRROR_ON);
      sensor_t* s = esp_camera_sensor_get();
      if (s) s->set_hmirror(s, mirrorOn ? 1 : 0);
      Serial.printf("Miroir horizontal : %s\n", mirrorOn ? "ON" : "OFF");
      return;
    }
    if (cmd == CAM_CMD_LIGHT_ON) {
      if (!cameraPoweredUp) return;
      // Voir la note SECURITE LAMPE en tete de fichier : un octet 0x06 seul
      // ne suffit plus, il faut la sequence de confirmation complete juste
      // derriere, sinon c'est traite comme du bruit de ligne et ignore.
      if (!readLightOnConfirm()) {
        Serial.println("Lampe ON ignoree : sequence de confirmation absente ou invalide (bruit de ligne ?)");
        return;
      }
      lightOn = true;
      lampWhite();
      Serial.println("Lampe : ON");
      return;
    }
    if (cmd == CAM_CMD_LIGHT_OFF) {
      if (!cameraPoweredUp) return;
      lightOn = false;
      lampOff();
      Serial.println("Lampe : OFF");
      return;
    }
    // Seules les vraies requetes (apercu / capture / AF) reveillent le capteur ; tout autre
    // octet inconnu (bruit de ligne, parasite de reveil) est ignore sans reponse.
    if (cmd != CAM_CMD_PREVIEW && cmd != CAM_CMD_PREVIEW_JPEG && cmd != CAM_CMD_CAPTURE && cmd != CAM_CMD_AF_STATUS) {
      if (cameraPoweredUp) Serial.printf("Commande inconnue ignoree : 0x%02x\n", cmd); // hors session : silence (bruit GPS)
      return;
    }

    if (!cameraPoweredUp && !cameraPowerUp()) {
      sendError(); // impossible de (re)demarrer le capteur : le T-Deck le saura tout de suite
      return;
    }
    lastCommandMillis = millis();

    switch (cmd) {
      case CAM_CMD_PREVIEW:
        handlePreviewRequest();
        break;
      case CAM_CMD_PREVIEW_JPEG:
        handlePreviewJpegRequest();
        break;
      case CAM_CMD_CAPTURE:
        handleCaptureRequest();
        break;
      case CAM_CMD_AF_STATUS:
        handleAfStatusRequest();
        break;
    }
    lastActivityMs = millis();
  }

  // Veille automatique si le T-Deck n'a rien demande depuis un moment.
  if (cameraPoweredUp && millis() - lastCommandMillis > IDLE_POWEROFF_MS) {
    cameraPowerDown();
  }

  // Hors session depuis un moment (et au moins une vraie session deja faite) : light sleep.
  // (jamais de light sleep tant que la torche tourne OU que la LED n'est pas reellement eteinte :
  //  le PWM gelerait dans son dernier etat)
  if (!cameraPoweredUp && torchMaySleep() && (sessionSeen || millis() > 15000) &&
      !Serial1.available() && millis() - lastActivityMs > LIGHT_SLEEP_AFTER_MS) {
    enterLightSleep();
  }
}
