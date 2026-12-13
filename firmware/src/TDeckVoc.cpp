// -----------------------------------------------------------------------------
// TDeckVoc -- T-voc (2026-11-18) : dictaphone pour les apps Lua du T-Deck Plus.
//
//   ENREGISTRER : micro ES7210 (I2S port 0, 16 kHz, 16 bits) -> tampon PSRAM -> fichier WAV mono
//                 dans le dossier de l'app (/apps/t-voc/rec_0001.wav ...).
//   LIRE        : fichier WAV -> tampon PSRAM -> AudioThread::beginWav() (le meme chemin que le
//                 "pop" de nouveau message : I2S port 1 -> ampli MAX98357A du T-Deck).
//
// Cote Lua : voc.record / voc.play / voc.stop / voc.poll / voc.gain / voc.mic / voc.volume /
// voc.close  (liaison dans TDeckLua.cpp, app dans apps/t-voc/main.lua).
//
// Pourquoi cette architecture
// ---------------------------
//  * Le micro est un ES7210 (codec ADC) : il faut lui parler en I2C (adresse 0x40, meme bus que le
//    clavier : SDA 18 / SCL 8) pour le configurer, et lui fournir MCLK/SCK/LRCK en I2S
//    (GPIO 48 / 47 / 21, donnees sur GPIO 14). La sequence de registres est celle du pilote
//    ESPHome es7210 (16 kHz, MCLK = 256 x fs = 4,096 MHz, I2S 16 bits, esclave).
//  * Le haut-parleur utilise deja le pilote I2S "legacy" sur le PORT 1 (ESP8266Audio, installe a
//    chaque son puis desinstalle). Le micro prend donc le PORT 0 avec le meme pilote legacy : on ne
//    melange jamais l'ancien et le nouveau pilote I2S (ca fait planter au demarrage).
//  * SD + ecran + LoRa partagent le bus SPI, et la tache UI tient deja le verrou SPI pendant les
//    appels Lua. Donc TOUT acces SD se fait depuis voc.poll() / voc.record() / voc.play() (contexte
//    UI), par morceaux de 24 Ko : l'interface ne gele pas. La tache d'enregistrement, elle, ne
//    touche jamais la SD : elle ecrit dans la PSRAM.
//  * AudioThread n'est pas thread-safe : le DEMARRAGE et l'ARRET de la lecture se font dans
//    tdeck_voc_service(), appelee par la boucle principale (comme tdeck_pop_service), jamais depuis
//    la tache UI.
//
// Points a surveiller au premier essai (NON TESTE sur le materiel au moment de l'ecriture) :
//  * Sensibilite : le micro du T-Deck est tres peu sensible. Le gain a 5 niveaux (kGain) combine
//    gain analogique ES7210 (jusqu'a +37,5 dB) et gain numerique (x1 a x8).
//  * Quel micro est "A" et "B" : avec le pilote I2S legacy l'ordre gauche/droite peut etre inverse.
//    Le mode par defaut "A+B" (moyenne des deux) est donc le plus sur ; voir kMicMode.
//  * Rythme d'echantillonnage reel : mesure et ecrite dans le journal serie ("voc: ... Hz").
//  * GPIO 21 est a la fois LRCK du micro et "MCLK" declare pour le haut-parleur (variant.h) : un
//    bip de notification pendant un enregistrement perturbe ce moment-la de l'enregistrement.
// -----------------------------------------------------------------------------
#include "configuration.h"
#include "main.h"
#include <Arduino.h>
#include <esp_heap_caps.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

// Defini dans TDeckLua / LuaApp.cpp : nom de fichier -> chemin complet dans le dossier de l'app.
extern "C" bool tdeck_appfs_resolve_path(const char *name, char *outPath, int outCap); // (plus utilise : v21)
extern "C" bool tdeck_wall_clock(int *year, int *mon, int *day, int *hour, int *min, int *sec, int *offset);
extern "C" bool tdeck_voc_play(const char *name);

#if defined(HAS_I2S) && defined(ES7210_MCLK)

#include "AudioThread.h"
#include "TDeckVocDec.h" // lecture des WAV non T-voc : GSM 6.10, ADPCM IMA, PCM 8/24/32 bits, stereo
#include "TDeckVocMus.h" // T-Music : MP3, AAC (ADTS), FLAC, Ogg Opus decodes au vol (tache a part)
#include <codec2.h>      // bibliotheque "ESP32 Codec2" (deja dans lib_deps de l'ESP32-S3, module audio Meshtastic)
#if __has_include(<esp_idf_version.h>)
#include <esp_idf_version.h>
#if ESP_IDF_VERSION >= ESP_IDF_VERSION_VAL(5, 1, 0)
#include <freertos/idf_additions.h> // xTaskCreatePinnedToCoreWithCaps : pile en PSRAM si la RAM interne manque
#define VOC_STACK_CAPS 1
#endif
#endif
#ifndef VOC_STACK_CAPS
#define VOC_STACK_CAPS 0
#endif
// Meme pilote de carte que tout T-UI (Lua store/sdcard, galerie...) : SdFat via SDFs. NE PAS utiliser
// <SD.h> (pilote FATFS d'Arduino) : deux pilotes FAT sur la meme carte ont chacun leur cache de la
// table FAT et finissent par se contredire -> fichiers impossibles a creer, carte abimee.
#include "graphics/common/SdCard.h"
#include <Wire.h>
#include <driver/i2s.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

namespace
{
// ---- reglages ---------------------------------------------------------------------------------
// Qualite 1..4 = frequence d'echantillonnage du fichier (WAV mono 16 bits). Avec MCLK = 256 x fs, les
// registres d'horloge de l'ES7210 sont les memes pour les 4 (tableau Espressif : adc_div 1, doubler 1,
// dll 1, osr 0x20, lrck = 256) : seul le debit I2S change.
// Deux reglages d'horloge du micro (TEST de comparaison, choisi par voc.clock) :
//  0 = NOUVEAU : MCLK = 512 x fs, doubleur d'horloge de l'ES7210 coupe, et MCLK = 160 MHz / un diviseur PAIR
//      entier (20 ou 10) : horloge reguliere, rapport cyclique 50 %. D'ou les frequences 15 625 / 31 250 Hz
//      (le fichier WAV stocke la vraie frequence, la lecture est juste).
//  1 = ANCIEN : MCLK = 256 x fs avec doubleur, 16 000 / 32 000 Hz. Le diviseur est fractionnaire (39,06 / 19,53) :
//      MCLK irregulier. Sur un son pur, ce reglage donne des echantillons faux deux fois par periode, typiques
//      d'un decimateur numerique qui rate des fronts d'horloge.
// v19 : 4 qualites, chacune double de la precedente : 3 906 / 7 812 / 15 625 / 31 250 Hz (62 500 Hz retire :
// ne marchait pas sur le T-Deck).
//  * 7 812,5 Hz : MCLK = 512 x fs = 4 MHz = 160 MHz / 40 (pair). La frequence n'est pas entiere : le WAV
//    annonce 7 812 Hz (ecart 0,006 %, inaudible).
//  * 3 906 Hz : sous le minimum de l'ES7210 (8 kHz). Le micro tourne a 7 812,5 Hz et le logiciel divise par
//    deux : passe-bas (Butterworth ordre 6 a 1,6 kHz) puis un echantillon sur deux. Le WAV annonce 3 906 Hz.
constexpr int kNumRates = 4;
const int kRatesNew[kNumRates] = {3906, 7812, 15625, 31250};
const int kRatesOld[kNumRates] = {4000, 8000, 16000, 32000};
// frequence du micro pour une frequence de fichier (sous 5 kHz : le double, puis decimation par 2)
int hwRateFor(int fileRate) { return fileRate < 5000 ? fileRate * 2 : fileRate; }
constexpr int kRateDefault = 16000;
// MCLK exacte (Hz) pour une frequence du reglage "nouveau" ; et le rapport MCLK / fs (512 ou 256).
uint32_t mclkMultFor(int rate) { return rate > 40000 ? 256 : 512; }
uint32_t mclkFor(int rate) { return rate == 7812 ? 4000000u : (uint32_t)rate * mclkMultFor(rate); }
// v23 : plus de duree maxi. Un enregistrement s'arrete quand on l'arrete, ou quand la carte est pleine (ce qui
// est deja ecrit est alors garde). Seule borne : un WAV ne peut pas depasser 4 Go (taille sur 32 bits), soit
// ~9 h 30 a 31,3 kHz, 38 h a 7,8 kHz.
constexpr size_t kRecCapBytes = 0xFFF00000u; // 4 Go moins 1 Mo
constexpr uint32_t kRing = 1u << 20;         // tampon circulaire PSRAM : 1 Mo = 8 s a 62 kHz, 33 s a 16 kHz
constexpr size_t kWriteMin = 16 * 1024;      // on n'ecrit sur la SD que par blocs d'au moins 16 Ko (sauf a la fin)
constexpr size_t kPrefill = 128 * 1024;      // lecture : avance prise sur le son avant de demarrer (2 s a 31 kHz)
constexpr size_t kHdr = 44;                   // en-tete WAV canonique
constexpr size_t kIoChunk = 24 * 1024;        // octets de SD par appel de voc.poll()
constexpr size_t kPsramMargin = 768 * 1024;   // PSRAM laissee libre au reste du systeme
constexpr uint8_t kEsAddr = 0x40;             // ES7210 en I2C
constexpr i2s_port_t kPort = I2S_NUM_0;       // le haut-parleur est sur le port 1
constexpr int kBlkFrames = 512;               // trames lues par i2s_read (4 Ko en stereo 32 bits)

enum : int { V_IDLE = 0, V_REC = 1, V_SAVE = 2, V_LOAD = 3, V_PLAY = 4, V_PAUSE = 5, V_CONV = 6 }; // V_CONV : conversion Codec2
enum : int { E_NONE = 0, E_MEM = 1, E_SD = 2, E_MIC = 3, E_WAV = 4, E_AUDIO = 5, E_PATH = 6, E_BUSY = 7,
       E_I2S = 8,   // pilote I2S micro : installation ou broches
       E_I2C = 9,   // ES7210 ne repond pas en I2C (adresse 0x40)
       E_DATA = 10, // I2S tourne mais aucune donnee ne revient
       E_SD_NOCARD = 11, // pas de carte SD detectee
       E_SD_NODIR = 12,  // dossier de l'app absent sur la carte
       E_SD_CREATE = 13, // impossible de creer le fichier (carte pleine / verrouillee / systeme de fichiers abime)
       E_SD_WRITE = 14,  // ecriture echouee pendant la sauvegarde
       E_I2S_MEM = 15,   // pas assez de RAM interne pour les tampons DMA du micro
       E_SD_FULL = 16,   // carte pleine : l'enregistrement s'est arrete, ce qui etait ecrit est garde
       E_VORBIS = 17,    // T-Music : Ogg Vorbis (pas de decodeur dans le firmware)
       E_MP4 = 18        // T-Music : .m4a / .mp4 (conteneur MP4 non lu)
};

// Niveaux de gain 1..5 : gain analogique ES7210 (code registre 0..14, par pas de 3 dB, 14 = 37,5 dB)
// + gain numerique entier.
struct GainStep {
    uint8_t pga;
    uint8_t dig;
};
const GainStep kGain[5] = {{8, 1}, {10, 2}, {10, 4}, {12, 6}, {14, 8}};
// Volume de lecture 1..4 (gain de AudioOutputI2S ; 0,2 est la valeur par defaut du systeme).
const float kVol[5] = {0.25f, 0.5f, 1.0f, 1.5f, 2.0f}; // v19 : 5 crans (le 5e peut saturer un son deja fort)
constexpr float kDefaultGain = 0.2f;
// Micro : 0 = voie A, 1 = voie B, 2 = moyenne des deux.

// ---- etat partage -----------------------------------------------------------------------------
int s_rateStep = 3;        // qualite choisie (1..4 = 3,9 / 7,8 / 15,6 / 31,3 kHz), prise au prochain enregistrement
int s_rate = kRateDefault; // frequence du micro (I2S, ES7210) pendant l'enregistrement en cours / le dernier
int s_fileRate = kRateDefault; // frequence du fichier : s_rate, ou s_rate / 2 (decimation, sous 5 kHz)
int s_decim = 1;           // 1, ou 2 : un echantillon sur deux garde apres le passe-bas
int s_bits = 0;            // 32 ou 16 : format I2S obtenu au dernier enregistrement (0 = aucun)
int s_i2sErr = 0;          // dernier code esp_err du pilote I2S (diagnostic)
int s_clk = 0;             // reglage d'horloge : 0 = nouveau, 1 = ancien (voir kRatesNew)
// TEST : reduction du gain ANALOGIQUE (preampli de l'ES7210), compensee en numerique pour garder le meme niveau.
// 0 = comme avant, 1 = 12 dB de moins en analogique, 2 = 24 dB de moins. Si le grain vient d'un preampli qui
// sature, il doit disparaitre en 1 ou 2 ; s'il vient du micro lui-meme, rien ne changera.
int s_ana = 0;
// Tension d'alimentation (MICBIAS) des micros : index 0..7 = 2,18 / 2,26 / 2,36 / 2,45 / 2,55 / 2,66 / 2,78 / 2,87 V.
int s_bias = 7;
// Sifflement parasite mesure sur le T-Deck Plus : raie fixe a 2753,29 Hz (+ harmoniques), presente quelle que
// soit la frequence d'enregistrement -> source electrique de la carte, pas l'horloge audio. Un coupe-bande etroit
// (30 Hz) par harmonique sous 0,45 x fs l'efface sans toucher la voix. 0 = filtre coupe.
constexpr float kHumHz = 2753.29f;
constexpr float kHumBw = 30.0f;
constexpr int kMaxNotch = 6;
struct Notch {
    float b0, b1, b2, a1, a2, z1, z2;
    void set(float f, float fs, float bw)
    {
        float w0 = 2.0f * (float)M_PI * f / fs, al = sinf(w0) / (2.0f * (f / bw)), a0 = 1.0f + al;
        b0 = b2 = 1.0f / a0;
        b1 = a1 = -2.0f * cosf(w0) / a0;
        a2 = (1.0f - al) / a0;
        z1 = z2 = 0.0f;
    }
    float run(float x) // forme directe II transposee
    {
        float o = b0 * x + z1;
        z1 = b1 * x - a1 * o + z2;
        z2 = b2 * x - a2 * o;
        return o;
    }
};
// Passe-bas (RBJ) pour la decimation par 2 : 3 cellules = Butterworth d'ordre 6.
struct LowPass {
    float b0, b1, b2, a1, a2, z1, z2;
    void set(float f, float fs, float q)
    {
        float w0 = 2.0f * (float)M_PI * f / fs, al = sinf(w0) / (2.0f * q), c = cosf(w0), a0 = 1.0f + al;
        b0 = b2 = (1.0f - c) / 2.0f / a0;
        b1 = (1.0f - c) / a0;
        a1 = -2.0f * c / a0;
        a2 = (1.0f - al) / a0;
        z1 = z2 = 0.0f;
    }
    float run(float x)
    {
        float o = b0 * x + z1;
        z1 = b1 * x - a1 * o + z2;
        z2 = b2 * x - a2 * o;
        return o;
    }
};
constexpr float kDecimFc = 1600.0f;
// Mode TDM : l'ES7210 envoie ses 4 voies (MIC1..MIC4) sur la meme ligne. Sur le T-Deck, les deux micros sont
// MIC1 et MIC3 (MIC2 n'a rien de branche : c'etait la voie B qui ne donnait que du bruit). Sans TDM, MIC3 sort
// sur SDOUT2, qui n'arrive pas a l'ESP32.
int s_chans = 0;                 // 4 = TDM obtenu, 2 = repli stereo (MIC1 / MIC2 seulement)
volatile int s_slotRms[4] = {0}; // niveau efficace de chaque voie au dernier enregistrement (diagnostic)
int s_clkRec = 0;          // reglage utilise par l'enregistrement en cours
volatile int s_state = V_IDLE;
volatile int s_err = E_NONE;
volatile int s_level = 0; // 0..100, niveau crete du dernier bloc enregistre

int s_gainStep = 3;
int s_micMode = 0;
int s_volStep = 3;

// Tampon circulaire (PSRAM), commun a l'enregistrement et a la lecture (jamais les deux a la fois).
// Un seul producteur et un seul consommateur : compteurs d'octets libres de deborder (modulo 2^32).
//  - enregistrement : la tache micro produit, voc.poll() (tache UI) ecrit sur la SD ;
//  - lecture : voc.poll() lit la SD, la tache de lecture consomme (RingSource).
uint8_t *s_buf = nullptr;
volatile uint32_t s_wr = 0, s_rd = 0;
size_t s_cap = 0;               // enregistrement : octets PCM maxi (duree maxi)
volatile size_t s_len = 0;      // enregistrement : octets PCM produits par le micro
size_t s_total = 0;             // lecture : taille du fichier (en-tete compris)
size_t s_done = 0;              // octets deja ecrits sur la SD (enregistrement) / lus de la SD (lecture)
volatile uint32_t s_dropped = 0; // enregistrement : octets perdus (tampon plein, SD trop lente)
volatile bool s_eof = false;    // lecture : tout le fichier est passe dans le tampon
volatile bool s_writeFail = false;
// voc.section : un morceau du son tourne sans fin depuis la PSRAM (aucune relecture de la SD)
volatile bool s_loop = false, s_jump = false;    // s_jump : aller tout de suite au debut du morceau
volatile uint32_t s_loopA = 0, s_loopB = 0;      // debut et fin du morceau (octets dans le tampon)
volatile bool s_playEnded = false; // lecture finie (ou echouee) : voc.poll() range tout
size_t s_lastSync = 0;
// Saut dans le fichier pendant la lecture (voc.seek) : le son est arrete puis relance depuis ce point.
volatile bool s_seekReq = false;
uint32_t s_seekMs = 0;      // destination demandee
uint32_t s_seekBaseMs = 0;  // position (ms) du debut de la portion en cours de lecture
volatile bool s_pauseReq = false; // pause demandee : le son s'arrete, la position est gardee (V_PAUSE)
uint32_t s_pausedMs = 0;          // position de la pause (ms)
uint32_t s_musPauseAt = 0;        // position de la pause avant un eventuel voc.seek (musique : reprise sur place si inchangee)
uint8_t s_playHdr[44];      // en-tete PCM mono 16 bits fabrique pour le fichier lu (frequence...), recopie a chaque relance
// T-Music : MP3 / AAC / FLAC / Ogg Opus. Le fichier compresse est lu sur la SD par voc.poll() (tache UI) et envoye par
// un anneau a la tache de decodage (TDeckVocMus.cpp) ; elle ecrit du PCM mono 16 bits, en-tete WAV compris, dans
// l'anneau s_buf : la suite (RingSource -> AudioGeneratorWAV -> I2S) est celle des WAV.
bool s_mus = false;             // la lecture en cours est une musique compressee
vocmus::Probe s_mp;             // analyse du fichier (duree, table de saut...)
uint32_t s_musPos = 0;          // prochain octet du fichier a envoyer au decodeur
bool s_musIn = false;           // tout le fichier est parti vers le decodeur
bool s_musHeld = false;         // pause : decodeur fige, anneau PCM garde (reprise sur place possible)
bool s_musFailSaid = false;     // l'erreur "illisible" a deja ete rendue
// Lecture : le fichier (quel que soit son format) est converti au vol en PCM mono 16 bits dans l'anneau.
vocdec::Decoder s_dec;
uint8_t *s_inBuf = nullptr;     // octets lus sur la SD (blocs entiers)
int16_t *s_outBuf = nullptr;    // echantillons decodes, avant de passer dans l'anneau
// Sous 8 kHz (fichiers a 7 812 ou 3 906 Hz, vieux enregistrements a 6 kHz...), l'ampli du haut-parleur
// (MAX98357A, 8 a 96 kHz) n'est pas garanti : le son lu est alors multiplie par 2 ou 4 (interpolation
// lineaire) et joue a 2 x fs ou 4 x fs.
uint32_t s_up = 1;              // 1, 2 ou 4
int32_t s_upPrev = 0;           // dernier echantillon du morceau precedent (interpolation)
bool s_upFirst = true;

// Multiplie n echantillons par f sur place (le tampon doit en contenir f x n) : entre x[i-1] et x[i], f points
// regulierement espaces, le dernier = x[i] (f = 2 : le milieu puis x[i]). En partant de la fin, aucun echantillon
// n'est ecrase avant d'avoir ete lu.
void upsample(int16_t *b, uint32_t n, uint32_t f)
{
    if (!n)
        return;
    if (s_upFirst) {
        s_upPrev = b[0];
        s_upFirst = false;
    }
    int32_t last = b[n - 1];
    for (uint32_t i = n; i-- > 0;) {
        int32_t a = b[i];
        int32_t p = i ? b[i - 1] : s_upPrev;
        for (uint32_t j = 0; j < f; j++)
            b[f * i + j] = (int16_t)((p * (int32_t)(f - 1 - j) + a * (int32_t)(j + 1)) / (int32_t)f);
    }
    s_upPrev = last;
}
int16_t *s_imaTmp = nullptr;    // ADPCM IMA stereo : 2e voie d'un bloc
constexpr uint32_t kInBuf = 24 * 1024, kOutBuf = 64 * 1024; // octets
uint32_t s_inPos = 0;           // octets de donnees deja lus (depuis w.dataStart)
uint32_t s_outFrames = 0;       // echantillons deja produits (position dans le fichier)
// Derniers echantillons envoyes au haut-parleur, pour le vumetre (voc.levels, FFT 512 points).
constexpr int kTap = 512;
int16_t s_tap[kTap];
volatile uint32_t s_tapN = 0; // nombre d'echantillons deja ranges (s_tap[s_tapN % kTap] = le prochain)
uint8_t s_tapLo = 0;          // octet de poids faible en attente (un echantillon peut etre coupe entre deux lectures)
uint32_t s_totalMs = 0;
uint32_t s_byteRate = kRateDefault * 2;
char s_path[160];
FsFile s_file;

volatile bool s_taskRunning = false; // la tache micro tourne
volatile bool s_taskStop = false;    // demande d'arret (UI -> tache)
volatile bool s_recDone = false;     // la tache a fini (tache -> UI)
volatile bool s_recFail = false;
volatile bool s_discard = false;

volatile bool s_playReq = false;     // UI -> boucle principale : demarrer la lecture
volatile bool s_stopReq = false;     // UI -> boucle principale : arreter la lecture
volatile bool s_closeReq = false;    // UI -> boucle principale : liberer des que tout est arrete
volatile bool s_audioOn = false;     // la lecture a vraiment demarre
volatile bool s_pumpStop = false;    // demande d'arret -> tache de lecture
volatile bool s_pumpDone = false;    // la tache de lecture a fini (fin du fichier ou arret)
uint32_t s_pumpDoneAt = 0;           // fin naturelle : on laisse vider la memoire DMA avant de couper
uint32_t s_playReqAt = 0;
uint32_t s_playStart = 0;

// ---- utilitaires ------------------------------------------------------------------------------
size_t minz(size_t a, size_t b) { return a < b ? a : b; }
bool allocRing()
{
    s_buf = (uint8_t *)heap_caps_malloc(kRing, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    s_wr = s_rd = 0;
    return s_buf != nullptr;
}

void put16(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
}
void put32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)(v >> 16);
    p[3] = (uint8_t)(v >> 24);
}
uint16_t get16(const uint8_t *p) { return (uint16_t)(p[0] | (p[1] << 8)); }
uint32_t get32(const uint8_t *p) { return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24); }
// Frequence du son qui sort (avant interpolation) : celle du fichier, ou celle que le decodeur a annoncee dans son en-tete.
uint32_t playRate()
{
    uint32_t r = s_mus ? get32(s_playHdr + 24) : s_dec.w.rate;
    return r ? r : 44100;
}

void freeDecBufs();
void releaseBuf()
{
    if (s_mus || vocmus::active()) { // la tache de decodage ecrit dans s_buf : elle s'arrete avant qu'on le libere
        vocmus::stop();
        s_mus = false;
    }
    s_musHeld = false;
    if (s_buf) {
        heap_caps_free(s_buf);
        s_buf = nullptr;
    }
    freeDecBufs();
    s_wr = s_rd = 0;
    s_cap = 0;
    s_len = 0;
    s_total = 0;
    s_done = 0;
}

uint32_t ringUsed() { return s_wr - s_rd; }
uint32_t ringFree() { return kRing - (s_wr - s_rd); }

// Producteur : copie n octets (n <= ringFree(), verifie par l'appelant).
void ringPut(const uint8_t *src, uint32_t n)
{
    uint32_t off = s_wr % kRing, first = n < kRing - off ? n : kRing - off;
    memcpy(s_buf + off, src, first);
    if (n > first)
        memcpy(s_buf, src + first, n - first);
    __sync_synchronize(); // les donnees avant le compteur
    s_wr += n;
}

// Memoire PSRAM utilisable pour un tampon, en gardant une marge pour le reste.
size_t psramBudget()
{
    size_t big = heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM);
    return big > kPsramMargin ? big - kPsramMargin : 0;
}

void wavHeader(uint8_t *h, uint32_t pcmBytes)
{
    memcpy(h, "RIFF", 4);
    put32(h + 4, 36 + pcmBytes);
    memcpy(h + 8, "WAVEfmt ", 8);
    put32(h + 16, 16);
    put16(h + 20, 1); // PCM
    put16(h + 22, 1); // mono
    put32(h + 24, (uint32_t)s_fileRate);
    put32(h + 28, (uint32_t)s_fileRate * 2);
    put16(h + 32, 2);
    put16(h + 34, 16);
    memcpy(h + 36, "data", 4);
    put32(h + 40, pcmBytes);
}

// ---- ES7210 (I2C) -----------------------------------------------------------------------------
// Le bus I2C est partage avec le clavier ; les verrous HAL sont coupes dans ce firmware
// (CONFIG_DISABLE_HAL_LOCKS) : on reessaie donc chaque transfert quelques fois.
int s_failReg = -1; // premier registre ES7210 dont le transfert a echoue (diagnostic)

bool esWrite(uint8_t reg, uint8_t val)
{
    for (int attempt = 0; attempt < 3; attempt++) {
        Wire.beginTransmission(kEsAddr);
        Wire.write(reg);
        Wire.write(val);
        if (Wire.endTransmission() == 0)
            return true;
        delay(2);
    }
    if (s_failReg < 0)
        s_failReg = reg;
    return false;
}

bool esRead(uint8_t reg, uint8_t *val)
{
    for (int attempt = 0; attempt < 3; attempt++) {
        Wire.beginTransmission(kEsAddr);
        Wire.write(reg);
        if (Wire.endTransmission(false) == 0 && Wire.requestFrom((int)kEsAddr, 1) == 1) {
            *val = (uint8_t)Wire.read();
            return true;
        }
        delay(2);
    }
    if (s_failReg < 0)
        s_failReg = 0x100 | reg;
    return false;
}

bool esUpdate(uint8_t reg, uint8_t mask, uint8_t val)
{
    uint8_t v = 0;
    if (!esRead(reg, &v))
        return false;
    v = (uint8_t)((v & ~mask) | (val & mask));
    return esWrite(reg, v);
}

// Sequence du pilote ESPHome es7210 : esclave I2S, 16 bits, 16 kHz, MCLK = 256 x fs.
// Ligne du tableau de coefficients pour mclk 4096000 / lrck 16000 :
//   adc_div 1, dll 1, doubler 1, osr 0x20, lrck_h 0x01, lrck_l 0x00.
bool es7210Start(uint8_t pga, int bits)
{
    bool ok = true;
#define ES_W(r, v) ok = ok && esWrite((r), (v))
#define ES_U(r, m, v) ok = ok && esUpdate((r), (m), (v))
    ES_W(0x00, 0xFF); // reset
    delay(10);        // le codec a besoin d'un instant apres le reset
    ES_W(0x00, 0x32);
    ES_W(0x01, 0x3F); // horloges coupees pendant la configuration
    ES_W(0x09, 0x30);
    ES_W(0x0A, 0x30);
    ES_W(0x23, 0x2A); // filtres passe-haut
    ES_W(0x22, 0x0A);
    ES_W(0x20, 0x0A);
    ES_W(0x21, 0x2A);
    ES_U(0x08, 0x01, 0x00); // esclave I2S
    ES_W(0x40, 0xC3);       // alimentation analogique
    ES_W(0x41, (uint8_t)(s_bias << 4)); // tension d'alimentation des micros (MICBIAS)
    ES_W(0x42, (uint8_t)(s_bias << 4));
    ES_W(0x11, bits == 32 ? 0x80 : 0x60); // I2S 32 bits (24 bits utiles en haut du mot) ou 16 bits
    ES_W(0x12, s_chans == 4 ? 0x02 : 0x00); // 0x02 : TDM format I2S (MIC1..4 sur SDOUT1) ; 0x00 : MIC1-2 seulement
    // horloge interne de l'ADC = 512 x fs dans les deux cas ; lrck = MCLK / fs
    if (s_clkRec == 0) {
        ES_W(0x02, 0x01 | (0 << 6) | (1 << 7)); // adc_div 1 | doubleur COUPE | dll : ADC = MCLK
        ES_W(0x04, mclkMultFor(s_rate) == 256 ? 0x01 : 0x02); // lrck = MCLK / fs = 512 (ou 256 a 62,5 kHz)
    } else if (s_rate > 40000) {
        ES_W(0x02, 0x01 | (0 << 6) | (1 << 7)); // ancien a 64 kHz : sans doubleur (l'ADC serait a 32 MHz)
        ES_W(0x04, 0x01);
    } else {
        ES_W(0x02, 0x01 | (1 << 6) | (1 << 7)); // adc_div 1 | doubleur | dll : MCLK = 256 fs
        ES_W(0x04, 0x01);                       // lrck = 256
    }
    ES_W(0x07, 0x20); // osr
    ES_W(0x05, 0x00); // lrck_l
    for (uint8_t i = 0; i < 4; i++)
        ES_U(0x43 + i, 0x10, 0x00);
    ES_W(0x4B, 0xFF);
    ES_W(0x4C, 0xFF);
    // micros 1 et 2
    ES_U(0x01, 0x0B, 0x00);
    ES_W(0x4B, 0x00);
    ES_U(0x43, 0x10, 0x10);
    ES_U(0x43, 0x0F, pga);
    ES_U(0x44, 0x10, 0x10);
    ES_U(0x44, 0x0F, pga);
    // micros 3 et 4
    ES_U(0x01, 0x15, 0x00);
    ES_W(0x4C, 0x00);
    ES_U(0x45, 0x10, 0x10);
    ES_U(0x45, 0x0F, pga);
    ES_U(0x46, 0x10, 0x10);
    ES_U(0x46, 0x0F, pga);
    for (uint8_t r = 0x47; r <= 0x4A; r++)
        ES_W(r, 0x08);
    ES_W(0x06, 0x04); // DLL hors tension
    ES_W(0x4B, 0x0F);
    ES_W(0x4C, 0x0F);
    ES_W(0x00, 0x71); // validation
    ES_W(0x00, 0x41);
#undef ES_W
#undef ES_U
    if (ok) { // relecture de controle : le registre analogique devrait valoir 0xC3 (simple avertissement)
        uint8_t v = 0;
        if (esRead(0x40, &v) && v != 0xC3)
            LOG_WARN("voc: ES7210 reg 0x40 relu = 0x%02X (attendu 0xC3)", (unsigned)v);
    }
    return ok;
}

// Coupe polarisation, ADC et PGA, puis remet le codec en reset (consommation minimale).
void es7210Stop()
{
    esWrite(0x4B, 0xFF);
    esWrite(0x4C, 0xFF);
    esWrite(0x00, 0xFF);
}

// ---- I2S micro (pilote legacy, port 0) ----------------------------------------------------------
// Une configuration I2S a essayer. 32 bits par voie : l'ES7210 envoie ses 24 bits utiles en haut du mot,
// et le gain numerique est applique AVANT de reduire a 16 bits (moins de bruit d'arrondi amplifie).
// La memoire DMA vient de la RAM interne, tres chargee sur ce firmware : on essaie du plus confortable
// au plus econome, et en dernier recours l'ancien format 16 bits (16 Ko, qui a deja fonctionne).
struct I2sTry {
    int bits, chans, count, len;
};
const I2sTry kI2sTries[] = {
    {32, 4, 12, 240}, // TDM 4 voies 32 bits : 12 x 3,75 Ko = 45 Ko
    {32, 4, 8, 240},  // 30 Ko
    {32, 4, 6, 128},  // 12 Ko
    {16, 4, 8, 480},  // TDM 4 voies 16 bits : 30 Ko
    {16, 4, 6, 256},  // 12 Ko
    {32, 2, 8, 256},  // repli sans TDM (MIC1 / MIC2 seulement)
    {16, 2, 8, 512},
};

bool micI2sStartOne(const I2sTry &t)
{
    i2s_config_t cfg = {};
    cfg.mode = (i2s_mode_t)(I2S_MODE_MASTER | I2S_MODE_RX);
    cfg.sample_rate = s_rate;
    cfg.bits_per_sample = t.bits == 32 ? I2S_BITS_PER_SAMPLE_32BIT : I2S_BITS_PER_SAMPLE_16BIT;
    cfg.channel_format = I2S_CHANNEL_FMT_RIGHT_LEFT; // stereo entrelace
    cfg.communication_format = I2S_COMM_FORMAT_STAND_I2S;
#if SOC_I2S_SUPPORTS_TDM
    if (t.chans == 4) { // TDM "Philips" : LRCK a 50 %, 4 voies par trame, donnees decalees d'un bit (format I2S)
        cfg.channel_format = I2S_CHANNEL_FMT_MULTIPLE;
        cfg.chan_mask = (i2s_channel_t)(I2S_TDM_ACTIVE_CH0 | I2S_TDM_ACTIVE_CH1 | I2S_TDM_ACTIVE_CH2 | I2S_TDM_ACTIVE_CH3);
        cfg.total_chan = 4;
        cfg.left_align = false;
        cfg.big_edin = false;
        cfg.bit_order_msb = false;
        cfg.skip_msk = false;
    }
#else
    if (t.chans == 4)
        return false;
#endif
    cfg.intr_alloc_flags = ESP_INTR_FLAG_LEVEL1;
    cfg.dma_buf_count = t.count;
    cfg.dma_buf_len = t.len; // len x voies x octets <= 4092 (limite du pilote)
    cfg.use_apll = false;
    cfg.tx_desc_auto_clear = false;
    // nouveau : 4 MHz (160/40), 8 MHz (160/20), 16 MHz (160/10) ; le pilote en deduit BCLK = MCLK / entier
    cfg.fixed_mclk = s_clkRec == 0 ? (int)mclkFor(s_rate) : s_rate * 256;
    cfg.mclk_multiple = (s_clkRec == 0 && mclkMultFor(s_rate) == 512) ? I2S_MCLK_MULTIPLE_512 : I2S_MCLK_MULTIPLE_256;
    esp_err_t e = i2s_driver_install(kPort, &cfg, 0, nullptr);
    if (e == ESP_ERR_INVALID_STATE) { // un pilote est deja installe sur ce port (reste d'un echec) : on le retire
        i2s_driver_uninstall(kPort);
        e = i2s_driver_install(kPort, &cfg, 0, nullptr);
    }
    if (e != ESP_OK) {
        s_i2sErr = (int)e;
        LOG_WARN("voc: i2s_driver_install %d bits %d voies %dx%d a echoue (esp_err 0x%X), RAM DMA : plus gros bloc %u, total libre %u",
                 t.bits, t.chans, t.count, t.len, (unsigned)e, (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL),
                 (unsigned)heap_caps_get_free_size(MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL));
        return false;
    }

    i2s_pin_config_t pins = {};
    pins.mck_io_num = ES7210_MCLK;
    pins.bck_io_num = ES7210_SCK;
    pins.ws_io_num = ES7210_LRCK;
    pins.data_out_num = I2S_PIN_NO_CHANGE;
    pins.data_in_num = ES7210_DIN;
    e = i2s_set_pin(kPort, &pins);
    if (e != ESP_OK) {
        s_i2sErr = (int)e;
        LOG_WARN("voc: i2s_set_pin a echoue (esp_err 0x%X)", (unsigned)e);
        i2s_driver_uninstall(kPort);
        return false;
    }
    return true;
}

bool micI2sStart()
{
    s_bits = 0;
    s_chans = 0;
    s_i2sErr = 0;
    for (const I2sTry &t : kI2sTries) {
        if (micI2sStartOne(t)) {
            s_bits = t.bits;
            s_chans = t.chans;
            LOG_INFO("voc: I2S micro %d bits, %d voies, DMA %d x %d trames, %d Hz, MICBIAS index %d", t.bits, t.chans,
                     t.count, t.len, s_rate, s_bias);
            return true;
        }
    }
    return false;
}

void micI2sStop() { i2s_driver_uninstall(kPort); }

// ---- source audio pour AudioGeneratorWAV : lit l'anneau rempli par voc.poll() ---------------------
// read() est appelee par la tache de lecture (coeur 0). Si l'anneau est vide alors que le fichier n'est pas
// fini (la SD a pris du retard), elle attend un peu au lieu de rendre 0 : 0 octet = "fin du fichier" pour
// AudioGeneratorWAV, qui s'arreterait net.
volatile uint32_t s_underruns = 0;
class RingSource : public AudioFileSource
{
  public:
    bool open_ = false;
    uint32_t pos_ = 0;
    // Garde les echantillons qui partent vers le haut-parleur (apres les 44 octets d'en-tete).
    void tap(const uint8_t *p, uint32_t n)
    {
        for (uint32_t i = 0; i < n; i++) {
            uint32_t at = pos_ + i;
            if (at < 44)
                continue;
            if (((at - 44) & 1) == 0) {
                s_tapLo = p[i];
            } else {
                s_tap[s_tapN % kTap] = (int16_t)(s_tapLo | (p[i] << 8));
                s_tapN = s_tapN + 1;
            }
        }
    }
    uint32_t read(void *data, uint32_t len) override
    {
        uint8_t *d = (uint8_t *)data;
        uint32_t got = 0, waited = 0;
        while (got < len && open_) {
            // voc.section : seulement quand tout le son est en memoire et l'en-tete deja lu. s_rd n'est
            // modifie que par ce consommateur, et le producteur a fini (s_eof).
            bool looping = s_loop && s_eof && s_rd >= kHdr && s_wr >= s_loopB && s_wr <= kRing;
            if (looping && (s_jump || s_rd >= s_loopB)) {
                s_jump = false;
                s_rd = s_loopA;
            }
            uint32_t used = s_wr - s_rd;
            if (used) {
                uint32_t off = s_rd % kRing, n = len - got;
                if (n > used)
                    n = used;
                if (n > kRing - off)
                    n = kRing - off;
                if (looping && n > s_loopB - s_rd)
                    n = s_loopB - s_rd;
                memcpy(d + got, s_buf + off, n);
                __sync_synchronize(); // copie terminee avant de liberer la place
                s_rd += n;
                tap(d + got, n);
                got += n;
                pos_ += n;
                continue;
            }
            if (s_eof || s_pumpStop)
                break;
            if (waited >= 2000) { // 2 s sans donnees : on abandonne (la fin du son sera coupee)
                s_underruns = s_underruns + 1;
                break;
            }
            vTaskDelay(pdMS_TO_TICKS(5));
            waited += 5;
        }
        return got;
    }
    bool seek(int32_t pos, int dir) override
    {
        if (dir == SEEK_CUR && pos >= 0) { // saut vers l'avant (morceaux inconnus de l'en-tete) : on consomme
            uint8_t tmp[64];
            while (pos > 0) {
                uint32_t n = read(tmp, pos > 64 ? 64 : (uint32_t)pos);
                if (!n)
                    return false;
                pos -= (int32_t)n;
            }
            return true;
        }
        return dir == SEEK_SET && (uint32_t)pos == pos_;
    }
    bool close() override
    {
        open_ = false;
        return true;
    }
    bool isOpen() override { return open_; }
    uint32_t getSize() override { return (uint32_t)s_total; }
    uint32_t getPos() override { return pos_; }
};
RingSource s_src;

// ---- tache de lecture (coeur 0) -------------------------------------------------------------------
// Pompe AudioGeneratorWAV::loop() toutes les ~1 ms, sans dependre de la boucle principale.
void playTask(void *)
{
    while (!s_pumpStop && audioThread && audioThread->pumpWav())
        vTaskDelay(1);
    s_pumpDone = true;
    vTaskDelete(nullptr);
}

// ---- tache d'enregistrement (coeur 0) -----------------------------------------------------------
void recTask(void *)
{
    const GainStep g0 = kGain[s_gainStep - 1];
    // gain analogique du code PGA : 3 dB par pas jusqu'a 11 (33 dB), puis 34,5 / 36 / 37,5 dB
    auto pgaDb = [](int c) -> float { return c <= 11 ? 3.0f * c : 33.0f + 1.5f * (c - 11); };
    const int ana = s_ana;
    int pga = g0.pga;
    const float wantDb = pgaDb(g0.pga) - 12.0f * ana;
    while (pga > 0 && pgaDb(pga) > wantDb + 0.1f)
        pga--;
    const float makeup = powf(10.0f, (pgaDb(g0.pga) - pgaDb(pga)) / 20.0f);
    const int32_t digQ12 = (int32_t)lroundf(g0.dig * makeup * 4096.0f); // gain numerique total, virgule fixe Q12
    struct {
        uint8_t pga;
    } g = {(uint8_t)pga};
    LOG_INFO("voc: PGA %d/10 dB (code %d) + numerique x%d/100", (int)(pgaDb(pga) * 10), pga, (int)(digQ12 * 100 / 4096));
    const int mode = s_micMode;
    // en PSRAM : la RAM interne est gardee pour les tampons DMA du pilote I2S
    int32_t *blk = (int32_t *)heap_caps_malloc(kBlkFrames * 16, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT); // 4 voies x 32 bits
    bool ok = blk != nullptr;
    if (!ok)
        s_err = E_MEM;
    if (ok) {
        ok = micI2sStart();
        if (!ok)
            s_err = (s_i2sErr == ESP_ERR_NO_MEM) ? E_I2S_MEM : E_I2S;
    }
    if (ok) {
        vTaskDelay(pdMS_TO_TICKS(20)); // MCLK / SCK / LRCK tournent avant qu'on parle au codec
        // Le codec repond-il ? Registres d'identification 0x3D / 0x3E : 0x72 / 0x10 (voir ScanI2CTwoWire.cpp).
        uint8_t id1 = 0, id0 = 0;
        s_failReg = -1;
        bool seen = esRead(0x3D, &id1) && esRead(0x3E, &id0);
        LOG_INFO("voc: ES7210 @0x%02X ID=%02X%02X (attendu 7210) %s", (unsigned)kEsAddr, (unsigned)id1, (unsigned)id0,
                 seen ? "ok" : "PAS DE REPONSE I2C");
        ok = false;
        if (seen) {
            ok = es7210Start(g.pga, s_bits);
            if (!ok) { // une collision avec le clavier sur le bus partage est possible : un 2e essai complet
                LOG_WARN("voc: ES7210 echec au registre 0x%X, nouvel essai", (unsigned)s_failReg);
                vTaskDelay(pdMS_TO_TICKS(30));
                s_failReg = -1;
                ok = es7210Start(g.pga, s_bits);
            }
        }
        if (!ok) {
            LOG_WARN("voc: configuration ES7210 en echec (registre 0x%X)", (unsigned)s_failReg);
            micI2sStop();
            s_err = E_I2C;
        }
    }
    if (!ok) {
        if (blk)
            heap_caps_free(blk);
        s_recFail = true;
        s_recDone = true;
        s_taskRunning = false;
        vTaskDelete(nullptr);
        return;
    }

    const size_t capSamples = s_cap / 2;
    size_t n = 0;                   // echantillons produits
    static int16_t outb[kBlkFrames]; // un bloc converti, avant de passer dans l'anneau (une seule tache micro)
    int skip = s_rate * 3 / 10; // 0,3 s jetees au debut (stabilisation du codec : "pop")
    int32_t xPrev = 0, yPrev = 0; // bloqueur de composante continue (~0,996)
    uint32_t framesGot = 0, t0 = 0;
    int empty = 0;
    int64_t sum[4] = {0}, sq[4] = {0}; // diagnostic : niveau de chaque voie (echelle 16 bits)
    uint32_t cnt = 0;
    Notch notch[kMaxNotch];
    int nNotch = 0;
    while (kHumHz > 0 && nNotch < kMaxNotch && (nNotch + 1) * kHumHz < 0.45f * s_rate) {
        notch[nNotch].set((nNotch + 1) * kHumHz, (float)s_rate, kHumBw);
        nNotch++;
    }
    LowPass lp[3];
    const float kQ[3] = {0.5176f, 0.7071f, 1.9319f};
    for (int k = 0; k < 3; k++)
        lp[k].set(kDecimFc, (float)s_rate, kQ[k]);
    int phase = 0; // decimation : on garde un echantillon sur s_decim
    const float gainF = digQ12 / (4096.0f * 256.0f); // echelle 24 bits -> 16 bits, gain compris
    LOG_INFO("voc: %d coupe-bandes a %d Hz et harmoniques", nNotch, (int)kHumHz);

    while (!s_taskStop && n < capSamples) {
        size_t got = 0;
        const int ch = s_chans;
        const int fb = ch * (s_bits / 8); // octets par trame
        i2s_read(kPort, blk, (size_t)kBlkFrames * fb, &got, pdMS_TO_TICKS(250));
        int frames = (int)(got / fb);
        if (frames <= 0) {
            if (++empty > 8) { // 2 s sans la moindre donnee : le micro ne repond pas
                LOG_WARN("voc: i2s_read ne renvoie aucune donnee");
                s_err = E_DATA;
                break;
            }
            continue;
        }
        empty = 0;
        int32_t peak = 0;
        int no = 0;
        for (int i = 0; i < frames && n < capSamples; i++) {
            if (skip > 0) {
                if (--skip == 0)
                    t0 = millis();
                continue;
            }
            int32_t v[4] = {0, 0, 0, 0}; // voies ramenees a l'echelle 24 bits
            for (int c = 0; c < ch; c++)
                v[c] = s_bits == 32 ? (blk[ch * i + c] >> 8) : (int32_t)((const int16_t *)blk)[ch * i + c] * 256;
            for (int c = 0; c < ch; c++) {
                int32_t q = v[c] >> 8;
                sum[c] += q;
                sq[c] += (int64_t)q * q;
            }
            cnt++;
            // MIC1 = voie 0 ; MIC3 = voie 2 en TDM (sans TDM, la voie 1 est MIC2, qui n'a pas de micro)
            const int32_t a = v[0], b = ch == 4 ? v[2] : v[1];
            int32_t x = mode == 0 ? a : (mode == 1 ? b : (a + b) / 2);
            int32_t y = x - xPrev + yPrev - (yPrev >> 8);
            xPrev = x;
            yPrev = y;
            float f = (float)y;
            for (int k = 0; k < nNotch; k++)
                f = notch[k].run(f);
            framesGot++;
            if (s_decim > 1) {
                for (int k = 0; k < 3; k++)
                    f = lp[k].run(f);
                if (++phase < s_decim)
                    continue;
                phase = 0;
            }
            int32_t o = (int32_t)lroundf(f * gainF); // gain sur 24 bits, arrondi a 16 bits
            if (o > 32767)
                o = 32767;
            else if (o < -32768)
                o = -32768;
            outb[no++] = (int16_t)o;
            n++;
            int32_t m = o < 0 ? -o : o;
            if (m > peak)
                peak = m;
        }
        if (no) {
            uint32_t bytes = (uint32_t)no * 2;
            if (ringFree() >= bytes)
                ringPut((const uint8_t *)outb, bytes);
            else
                s_dropped = s_dropped + bytes; // SD en retard de plus de 16 s : ce bloc est perdu
        }
        s_len = n * 2;
        int lvl = (int)(sqrtf((float)peak / 32768.0f) * 100.0f);
        s_level = lvl > 100 ? 100 : lvl;
    }

    for (int c = 0; c < 4; c++) {
        double m = cnt ? (double)sum[c] / cnt : 0, var = cnt ? (double)sq[c] / cnt - m * m : 0;
        s_slotRms[c] = c < s_chans ? (int)sqrt(var > 0 ? var : 0) : -1;
    }
    LOG_INFO("voc: niveau des voies MIC1..4 = %d %d %d %d", s_slotRms[0], s_slotRms[1], s_slotRms[2], s_slotRms[3]);
    uint32_t dt = t0 ? millis() - t0 : 0;
    if (dt > 500)
        LOG_INFO("voc: %u trames en %u ms -> %u Hz mesures (nominal %d)", (unsigned)framesGot, (unsigned)dt,
                 (unsigned)((uint64_t)framesGot * 1000 / dt), s_rate);

    if (s_dropped)
        LOG_WARN("voc: %u octets perdus (SD trop lente)", (unsigned)s_dropped);
    es7210Stop();
    micI2sStop();
    heap_caps_free(blk);
    s_level = 0;
    s_recDone = true;
    s_taskRunning = false;
    vTaskDelete(nullptr);
}

// ---- jobs pilotes par voc.poll() (contexte UI) ----------------------------------------------------
// Diagnostic SD : quelle etape a echoue, type de carte, taille du volume (lecture rapide).
void sdWhy(const char *where)
{
    LOG_WARN("voc: SD echec (%s) '%s' fatType=%d sdErr=0x%02X/0x%X", where, s_path, (int)SDFs.fatType(),
             (unsigned)SDFs.sdErrorCode(), (unsigned)SDFs.sdErrorData());
}

// v21 : les enregistrements vont dans /VocalRecords a la racine de la carte SD (plus dans le dossier de l'app).
// Un nom = un fichier de ce dossier (pas de "/", pas de "..") ; le dossier est cree au besoin.
constexpr char kRecDir[] = "/VocalRecords";
constexpr char kMusDir[] = "/Music/"; // T-Music : les fichiers audio, a la racine de la carte
bool vocResolve(const char *name, char *out, int cap)
{
    if (name && !strncmp(name, kMusDir, sizeof(kMusDir) - 1)) { // chemin complet, uniquement sous /Music/
        size_t n = strlen(name);
        if (n <= sizeof(kMusDir) || n >= (size_t)cap || strchr(name, '\\') || strstr(name, ".."))
            return false;
        memcpy(out, name, n + 1);
        return true;
    }
    if (!name || !name[0] || strlen(name) > 48 || strchr(name, '/') || strchr(name, '\\') || strstr(name, ".."))
        return false;
    if (!SDFs.exists(kRecDir))
        SDFs.mkdir(kRecDir);
    int n = snprintf(out, cap, "%s/%s", kRecDir, name);
    return n > 0 && n < cap;
}

// Le WAV provisoire d'un .c2 lu (~play.tmp) est supprime des que sa lecture est finie.
bool s_playTmp = false;
void closePlayFile()
{
    if (s_file)
        s_file.close();
    if (s_playTmp) {
        SDFs.remove(s_path);
        s_playTmp = false;
    }
}

void failToIdle(int err)
{
    if (err == E_SD || err == E_SD_WRITE)
        sdWhy(s_state == V_SAVE ? "ecriture" : (s_state == V_LOAD ? "lecture" : "ouverture"));
    closePlayFile();
    s_src.open_ = false;
    s_err = err;
    releaseBuf();
    s_state = V_IDLE;
}

// Enregistrement : vide l'anneau vers le fichier, par blocs d'au moins kWriteMin (all = true : tout).
void drainRec(bool all)
{
    for (int k = 0; k < (all ? 4 : 2) && !s_writeFail; k++) {
        uint32_t used = ringUsed();
        if (!used || (!all && used < kWriteMin))
            break;
        uint32_t off = s_rd % kRing;
        size_t n = minz(minz(used, kIoChunk), kRing - off);
        size_t w = s_file.write(s_buf + off, n);
        if (w != n) { // carte pleine ou retiree : on arrete le micro
            s_writeFail = true;
            s_taskStop = true;
            break;
        }
        __sync_synchronize();
        s_rd += (uint32_t)n;
        s_done += n;
    }
    if (!s_writeFail && s_done - s_lastSync >= 512 * 1024) { // taille du fichier a jour en cas de coupure
        s_file.sync();
        s_lastSync = s_done;
    }
}

// Date et heure du fichier (heure locale du T-Deck, si elle est connue : GPS, telephone ou reseau Meshtastic).
// Sans heure valide, la carte garde la date par defaut de SdFat.
void stampFile(FsFile &f, uint8_t flags)
{
    int y, mo, d, h, mi, sec, off;
    if (!tdeck_wall_clock(&y, &mo, &d, &h, &mi, &sec, &off) || y < 1980 || y > 2107)
        return;
    f.timestamp(flags, (uint16_t)y, (uint8_t)mo, (uint8_t)d, (uint8_t)h, (uint8_t)mi, (uint8_t)sec);
}

// Fin d'enregistrement : le fichier est complet, on reecrit l'en-tete WAV avec les vraies tailles.
// Trop court, abandonne ou en echec : le fichier est supprime.
void finishRec()
{
    // carte pleine (une ecriture refusee) : on garde ce qui est deja sur la carte, si l'en-tete passe encore
    // (il reecrit les 44 premiers octets, pas besoin de place en plus)
    bool full = s_writeFail && !s_recFail && !s_discard && s_done >= (size_t)s_fileRate; // >= 0,5 s ecrite
    bool keep = full || (!s_writeFail && !s_recFail && !s_discard && s_len >= (size_t)s_fileRate / 2); // >= 0,25 s
    if (keep) {
        uint8_t h[kHdr];
        wavHeader(h, (uint32_t)s_done);
        bool ok = s_file.seekSet(0) && s_file.write(h, kHdr) == kHdr;
        stampFile(s_file, T_WRITE); // derniere modification = fin de l'enregistrement
        ok = s_file.close() && ok;
        if (!ok) {
            sdWhy("en-tete");
            SDFs.remove(s_path);
            s_err = E_SD_WRITE;
        } else if (full) {
            sdWhy("ecriture (carte pleine ?) - enregistrement garde");
            s_err = E_SD_FULL;
        }
    } else {
        if (s_writeFail) {
            sdWhy("ecriture");
            s_err = E_SD_WRITE;
        }
        if (s_file)
            s_file.close();
        SDFs.remove(s_path);
    }
    releaseBuf();
    s_state = V_IDLE;
}

// Lecture : remplit l'anneau depuis le fichier tant qu'il y a de la place.
void freeDecBufs()
{
    if (s_inBuf)
        heap_caps_free(s_inBuf);
    if (s_outBuf)
        heap_caps_free(s_outBuf);
    if (s_imaTmp)
        heap_caps_free(s_imaTmp);
    s_inBuf = nullptr;
    s_outBuf = nullptr;
    s_imaTmp = nullptr;
    s_dec.tmp = nullptr;
}

// En-tete PCM mono 16 bits, pour `frames` echantillons a la frequence du fichier lu.
void playHeader(uint8_t *h, uint32_t frames)
{
    uint32_t r = s_dec.w.rate * s_up;
    frames *= s_up;
    memcpy(h, "RIFF", 4);
    put32(h + 4, 36 + frames * 2);
    memcpy(h + 8, "WAVEfmt ", 8);
    put32(h + 16, 16);
    put16(h + 20, 1);
    put16(h + 22, 1);
    put32(h + 24, r);
    put32(h + 28, r * 2);
    put16(h + 32, 2);
    put16(h + 34, 16);
    memcpy(h + 36, "data", 4);
    put32(h + 40, frames * 2);
}

// T-Music : envoie au decodeur des morceaux du fichier compresse (tache UI : seule a toucher la SD).
void musFeed()
{
    if (!s_mus || s_musIn)
        return;
    for (int k = 0; k < 2; k++) {
        uint32_t room = 0;
        uint8_t *dst = vocmus::feedSpace(&room);
        if (!dst)
            break; // anneau compresse plein : on reviendra
        uint32_t left = s_mp.dataEnd > s_musPos ? s_mp.dataEnd - s_musPos : 0;
        uint32_t want = room < 24576u ? room : 24576u;
        if (want > left)
            want = left;
        int r = (want && s_file) ? s_file.read(dst, want) : 0;
        if (r <= 0) { // fin du fichier, ou erreur de lecture
            if (want && r < 0) {
                sdWhy("lecture musique");
                s_err = E_SD;
            }
            vocmus::feedDone(0, true);
            s_musIn = true;
            if (s_file)
                s_file.close();
            break;
        }
        s_musPos += (uint32_t)r;
        bool last = s_musPos >= s_mp.dataEnd;
        vocmus::feedDone((uint32_t)r, last);
        if (last) {
            s_musIn = true;
            if (s_file)
                s_file.close();
            break;
        }
    }
}

// Lecture : lit des blocs du fichier, les decode et remplit l'anneau tant qu'il y a de la place.
void fillPlay()
{
    if (s_mus) {
        musFeed();
        return;
    }
    const vocdec::WavInfo &w = s_dec.w;
    const uint32_t outPerBlock = vocdec::outBytesPerBlock(w);
    for (int k = 0; k < 2 && !s_eof; k++) {
        uint32_t inLeft = w.dataLen - s_inPos;
        uint32_t nb = minz(inLeft, kInBuf) / w.blockAlign;          // blocs entiers disponibles
        uint32_t byOut = minz(ringFree(), kOutBuf) / (outPerBlock * s_up); // blocs qui tiennent dans l'anneau
        if (byOut < nb)
            nb = byOut;
        if (s_outFrames >= w.totalFrames || inLeft < w.blockAlign) {
            s_eof = true;
            break;
        }
        if (!nb)
            break; // anneau plein : on reviendra
        int r = s_file.read(s_inBuf, nb * w.blockAlign);
        if (r < (int)(nb * w.blockAlign)) {
            sdWhy("lecture");
            s_err = E_SD;
            s_eof = true;
            break;
        }
        uint32_t frames = s_dec.run(s_inBuf, nb, s_outBuf);
        if (s_outFrames + frames > w.totalFrames) // dernier bloc partiellement rempli (morceau "fact")
            frames = w.totalFrames - s_outFrames;
        if (s_up > 1)
            upsample(s_outBuf, frames, s_up);
        ringPut((const uint8_t *)s_outBuf, frames * 2 * s_up);
        s_inPos += nb * w.blockAlign;
        s_outFrames += frames;
    }
    if (s_outFrames >= w.totalFrames || w.dataLen - s_inPos < w.blockAlign)
        s_eof = true;
    if (s_eof && s_file)
        s_file.close();
}

// T-Music : relance a ms. Le decodeur est arrete puis redemarre a l'octet estime (table Xing / SEEKTABLE FLAC, sinon
// proportion du fichier) ; le decodeur retrouve la synchro tout seul. Le saut n'est exact que pour FLAC (table).
void musRestartAt(uint32_t ms)
{
    vocmus::stop();
    s_musHeld = false;
    uint32_t landed = ms;
    uint32_t at = vocmus::seekByte(s_mp, ms, &landed);
    if (!s_file)
        s_file = SDFs.open(s_path, O_RDONLY); // deja refermee si tout avait ete lu
    if (!s_file || !s_file.seekSet(at)) {
        failToIdle(E_SD);
        return;
    }
    s_musPos = at;
    s_musIn = false;
    s_wr = s_rd = 0;
    s_eof = false;
    vocmus::Sink sk = {s_buf, (uint32_t)kRing, &s_wr, &s_rd, &s_eof, s_playHdr};
    if (!vocmus::start(s_mp, sk, at, ms > landed ? ms - landed : 0)) {
        failToIdle(E_MEM);
        return;
    }
    s_src.pos_ = 0;
    s_src.open_ = true;
    s_seekBaseMs = ms;
    s_audioOn = false;
    s_state = V_LOAD;
}

// Relance la lecture a ms (le son est arrete) : on repart du debut du bloc qui contient ce point, on vide
// l'anneau et on y remet un en-tete dont la taille est ce qui reste a jouer. AudioGeneratorWAV voit un
// nouveau fichier.
void restartAt(uint32_t ms)
{
    if (s_mus) {
        musRestartAt(ms);
        return;
    }
    const vocdec::WavInfo &w = s_dec.w;
    uint64_t frame = (uint64_t)ms * w.rate / 1000;
    if (frame >= w.totalFrames)
        frame = w.totalFrames ? w.totalFrames - 1 : 0;
    uint32_t block = (uint32_t)(frame / w.framesPerBlock);
    if (!s_file)
        s_file = SDFs.open(s_path, O_RDONLY); // deja refermee si tout avait ete lu
    if (!s_file || !s_file.seekSet((uint64_t)w.dataStart + (uint64_t)block * w.blockAlign)) {
        failToIdle(E_SD);
        return;
    }
    s_inPos = block * w.blockAlign;
    s_outFrames = block * w.framesPerBlock;
    s_dec.reset(); // GSM : le decodeur repart de zero (petit transitoire de quelques ms)
    s_upFirst = true;
    uint8_t h[kHdr];
    playHeader(h, w.totalFrames - s_outFrames);
    s_wr = s_rd = 0;
    ringPut(h, kHdr);
    s_eof = false;
    s_src.pos_ = 0;
    s_src.open_ = true;
    s_seekBaseMs = (uint32_t)((uint64_t)s_outFrames * 1000 / w.rate);
    s_audioOn = false;
    s_state = V_LOAD;
}


// =================================================================================================
// v20 : Codec2 (voix tres compressee, faite pour la radio : ~150 octets par seconde a 1200 bit/s)
// =================================================================================================
// Fichiers .c2 : le format de c2enc / c2dec (7 octets d'en-tete puis les trames), son a 8 000 Hz mono.
// Codec2 a besoin de ~25 Ko de pile : l'encodage / decodage tourne dans une tache a part (core 0,
// pile 32 Ko) ; voc.poll() (tache UI, la seule qui touche la SD) l'alimente par deux anneaux dans s_buf :
//   A (entree de la tache) : PCM 8 kHz a encoder, ou trames a decoder ;
//   B (sortie)             : trames encodees, ou PCM decode.
// Conversion : tout WAV lisible -> .c2 (passe-bas, reechantillonnage lineaire a 8 kHz) ; .c2 -> WAV 8 kHz.
// Lire un .c2 = le decoder dans un WAV provisoire (~play.tmp), puis lire ce WAV comme les autres.
constexpr uint32_t kC2Ring = kRing / 2; // chacun des deux anneaux
constexpr uint32_t kC2Stack = 32 * 1024;
constexpr char kPlayTmp[] = "~play.tmp";

struct C2Pipe {
    uint8_t *a = nullptr, *b = nullptr;
    volatile uint32_t aw = 0, ar = 0, bw = 0, br = 0;
    volatile bool inDone = false;  // UI -> tache : plus rien n'arrivera dans A
    volatile bool idle = false;    // tache -> UI : A est vide (moins d'une trame) apres inDone
    volatile bool quit = false;    // UI -> tache : s'arreter tout de suite
    volatile bool running = false; // la tache existe et n'a pas fini
    volatile bool failed = false;  // codec2_create a echoue (memoire)
    bool enc = true;
    int mode = 5;
    uint32_t inFrame = 0, outFrame = 0; // octets par trame, cote A et cote B
};
C2Pipe s_c2;
TaskHandle_t s_c2Task = nullptr;
bool s_c2Caps = false; // pile en PSRAM (a supprimer par vTaskDeleteWithCaps)

void pipePut(uint8_t *buf, volatile uint32_t &w, const uint8_t *src, uint32_t n)
{
    uint32_t off = w % kC2Ring, first = n < kC2Ring - off ? n : kC2Ring - off;
    memcpy(buf + off, src, first);
    if (n > first)
        memcpy(buf, src + first, n - first);
    __sync_synchronize();
    w = w + n;
}
void pipeGet(const uint8_t *buf, volatile uint32_t &r, uint8_t *dst, uint32_t n)
{
    uint32_t off = r % kC2Ring, first = n < kC2Ring - off ? n : kC2Ring - off;
    memcpy(dst, buf + off, first);
    if (n > first)
        memcpy(dst + first, buf, n - first);
    __sync_synchronize();
    r = r + n;
}

void c2Task(void *)
{
    struct CODEC2 *c = codec2_create(s_c2.mode);
    if (!c) {
        s_c2.failed = true;
    } else {
        static int16_t in[320], out[320]; // une seule tache Codec2 a la fois
        uint32_t n = 0;
        while (!s_c2.quit) {
            bool did = false;
            while (!s_c2.quit && s_c2.aw - s_c2.ar >= s_c2.inFrame && kC2Ring - (s_c2.bw - s_c2.br) >= s_c2.outFrame) {
                pipeGet(s_c2.a, s_c2.ar, (uint8_t *)in, s_c2.inFrame);
                if (s_c2.enc)
                    codec2_encode(c, (unsigned char *)out, in);
                else
                    codec2_decode(c, out, (const unsigned char *)in);
                pipePut(s_c2.b, s_c2.bw, (const uint8_t *)out, s_c2.outFrame);
                did = true;
                if (++n % 4 == 0)
                    vTaskDelay(1); // laisse respirer le core 0 (radio LoRa)
            }
            if (s_c2.inDone && s_c2.aw - s_c2.ar < s_c2.inFrame) {
                s_c2.idle = true;
                break;
            }
            if (!did)
                vTaskDelay(2);
        }
        codec2_destroy(c);
    }
    s_c2.running = false;
    for (;;)
        vTaskDelay(1000); // la tache UI la supprime (c2Reap) : une tache FreeRTOS ne doit pas finir
}

bool c2Start(bool enc, int mode)
{
    const vocdec::C2Mode &m = vocdec::kC2[mode];
    s_c2.a = s_buf;
    s_c2.b = s_buf + kC2Ring;
    s_c2.aw = s_c2.ar = s_c2.bw = s_c2.br = 0;
    s_c2.inDone = s_c2.idle = s_c2.quit = s_c2.failed = false;
    s_c2.enc = enc;
    s_c2.mode = mode;
    s_c2.inFrame = enc ? m.samples * 2u : m.bytes;
    s_c2.outFrame = enc ? m.bytes : m.samples * 2u;
    s_c2.running = true;
    s_c2Caps = false;
#if VOC_STACK_CAPS
    // v22 : pile en PSRAM d'abord. La RAM interne est rare et morcelee ; le micro en a besoin pour ses
    // tampons DMA ("Mic: not enough memory"), on ne lui prend donc pas 32 Ko pour Codec2.
    if (xTaskCreatePinnedToCoreWithCaps(c2Task, "vocc2", kC2Stack, nullptr, 3, &s_c2Task, 0,
                                        MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) == pdPASS) {
        s_c2Caps = true;
        return true;
    }
#endif
    if (xTaskCreatePinnedToCore(c2Task, "vocc2", kC2Stack, nullptr, 3, &s_c2Task, 0) == pdPASS)
        return true;
    s_c2Task = nullptr;
    s_c2.running = false;
    return false;
}

// Supprime la tache Codec2 une fois qu'elle a fini (tache UI ou boucle principale).
void c2Reap()
{
    if (!s_c2Task || s_c2.running)
        return;
#if VOC_STACK_CAPS
    if (s_c2Caps)
        vTaskDeleteWithCaps(s_c2Task);
    else
#endif
        vTaskDelete(s_c2Task);
    s_c2Task = nullptr;
}

// ---- conversion (tache UI) ----------------------------------------------------------------------
struct Conv {
    bool enc = true;      // true : -> .c2 ; false : .c2 -> WAV 8 kHz
    bool thenPlay = false; // decodage pour la lecture : on lit le WAV produit
    bool delSrc = false;  // supprimer la source a la fin (enregistrement direct en Codec2)
    bool abort = false;   // arret demande : on attend la tache, puis on range
    int mode = 5;
    char dst[96] = "";
    FsFile out;
    uint32_t outBytes = 0;  // octets ecrits apres l'en-tete
    uint32_t pushed = 0;    // encodage : echantillons 8 kHz mis dans A ; decodage : octets de trames
    uint32_t totalMs = 0;
    // reechantillonnage vers 8 kHz (encodage)
    uint64_t pos = 0, step = 0; // position du prochain echantillon de sortie, en echantillons source (32.32)
    uint64_t idx = 0;           // indice du prochain echantillon source
    int32_t prev = 0;
    LowPass pre[3], post[3];
    bool usePre = false, usePost = false;
};
Conv s_cv;

void pcmHeader(uint8_t *h, uint32_t rate, uint32_t dataBytes)
{
    memcpy(h, "RIFF", 4);
    put32(h + 4, 36 + dataBytes);
    memcpy(h + 8, "WAVEfmt ", 8);
    put32(h + 16, 16);
    put16(h + 20, 1);
    put16(h + 22, 1);
    put32(h + 24, rate);
    put32(h + 28, rate * 2);
    put16(h + 32, 2);
    put16(h + 34, 16);
    memcpy(h + 36, "data", 4);
    put32(h + 40, dataBytes);
}

// Fin (ou echec) : le fichier de sortie est ferme (supprime si incomplet), la tache supprimee, la memoire
// rendue. ok : on garde le resultat (et on lance la lecture si c'etait pour lire).
void convFinish(bool ok, int err)
{
    if (s_file)
        s_file.close();
    if (ok && !s_cv.enc) { // WAV : les vraies tailles dans l'en-tete
        uint8_t h[kHdr];
        pcmHeader(h, 8000, s_cv.outBytes);
        ok = s_cv.out.seekSet(0) && s_cv.out.write(h, kHdr) == kHdr;
        if (!ok)
            err = E_SD_WRITE;
    }
    if (s_cv.out) {
        if (ok && !s_cv.thenPlay)
            stampFile(s_cv.out, T_WRITE);
        ok = s_cv.out.close() && ok;
    }
    if (!ok) {
        SDFs.remove(s_cv.dst);
    } else if (s_cv.delSrc) {
        SDFs.remove(s_path);
    }
    c2Reap();
    releaseBuf();
    s_state = V_IDLE;
    if (!ok) {
        if (err != E_NONE)
            s_err = err;
        return;
    }
    LOG_INFO("voc: conversion finie '%s' (%u octets)", s_cv.dst, (unsigned)s_cv.outBytes);
    if (s_cv.thenPlay && !tdeck_voc_play(kPlayTmp))
        LOG_WARN("voc: lecture du decodage impossible (err %d)", (int)s_err);
}

// Met n echantillons PCM 8 kHz dans A (la place a ete verifiee).
void convPush(const int16_t *p, uint32_t n)
{
    pipePut(s_c2.a, s_c2.aw, (const uint8_t *)p, n * 2);
    s_cv.pushed += n;
}

// Encodage : une portion du fichier source -> passe-bas -> 8 kHz -> A.
void convFeedEnc()
{
    const vocdec::WavInfo &w = s_dec.w;
    static int16_t tmp[256];
    uint32_t nt = 0;
    for (int k = 0; k < 2 && !s_eof; k++) {
        if (s_outFrames >= w.totalFrames || w.dataLen - s_inPos < w.blockAlign) {
            s_eof = true;
            break;
        }
        // place dans A : de quoi ranger la sortie de nb blocs, plus une trame (bourrage final)
        uint32_t freeA = kC2Ring - (s_c2.aw - s_c2.ar);
        uint32_t room = freeA > s_c2.inFrame + 64 ? (freeA - s_c2.inFrame - 64) / 2 : 0; // echantillons 8 kHz
        uint64_t maxSrc = (uint64_t)room * w.rate / 8000;                                  // echantillons source
        uint32_t nb = (uint32_t)minz(minz(w.dataLen - s_inPos, kInBuf) / w.blockAlign, (size_t)(maxSrc / w.framesPerBlock));
        nb = (uint32_t)minz(nb, kOutBuf / vocdec::outBytesPerBlock(w));
        nb = (uint32_t)minz(nb, (8192 + w.framesPerBlock - 1) / w.framesPerBlock); // ~1 s de son par appel au plus
        if (!nb)
            break;
        int r = s_file.read(s_inBuf, nb * w.blockAlign);
        if (r < (int)(nb * w.blockAlign)) {
            s_cv.abort = true;
            s_c2.quit = true;
            s_err = E_SD;
            return;
        }
        uint32_t frames = s_dec.run(s_inBuf, nb, s_outBuf);
        if (s_outFrames + frames > w.totalFrames)
            frames = w.totalFrames - s_outFrames;
        s_inPos += nb * w.blockAlign;
        s_outFrames += frames;
        for (uint32_t i = 0; i < frames; i++) {
            float x = s_outBuf[i];
            if (s_cv.usePre)
                for (int q = 0; q < 3; q++)
                    x = s_cv.pre[q].run(x);
            int32_t xi = (int32_t)lroundf(x);
            if (s_cv.idx == 0)
                s_cv.prev = xi;
            uint64_t here = s_cv.idx << 32;
            while (s_cv.pos <= here) { // sorties entre l'echantillon precedent et celui-ci
                // t dans ]0, 1] : 1 = cet echantillon, presque 0 = le precedent
                float t = s_cv.idx ? (float)((double)(s_cv.pos - (here - (1ull << 32))) / 4294967296.0) : 1.0f;
                float y = (float)s_cv.prev + (float)(xi - s_cv.prev) * t;
                if (s_cv.usePost)
                    for (int q = 0; q < 3; q++)
                        y = s_cv.post[q].run(y);
                int32_t o = (int32_t)lroundf(y);
                tmp[nt++] = (int16_t)(o > 32767 ? 32767 : (o < -32768 ? -32768 : o));
                if (nt == 256) {
                    convPush(tmp, nt);
                    nt = 0;
                }
                s_cv.pos += s_cv.step;
            }
            s_cv.prev = xi;
            s_cv.idx++;
        }
    }
    if (nt)
        convPush(tmp, nt);
    if (s_outFrames >= w.totalFrames || w.dataLen - s_inPos < w.blockAlign)
        s_eof = true;
    if (s_eof && !s_c2.inDone) {
        // derniere trame incomplete : completee par du silence
        uint32_t spf = s_c2.inFrame / 2, pad = (spf - s_cv.pushed % spf) % spf;
        if (kC2Ring - (s_c2.aw - s_c2.ar) >= pad * 2) {
            memset(tmp, 0, sizeof(tmp));
            while (pad) {
                uint32_t m = pad < 256 ? pad : 256;
                convPush(tmp, m);
                pad -= m;
            }
            s_c2.inDone = true;
        }
    }
}

// Decodage : des trames du fichier .c2 -> A.
void convFeedDec()
{
    const vocdec::WavInfo &w = s_dec.w;
    if (s_c2.inDone)
        return;
    uint32_t left = w.dataLen - s_inPos;
    uint32_t freeA = kC2Ring - (s_c2.aw - s_c2.ar);
    uint32_t n = (uint32_t)minz(minz(left, kInBuf), freeA);
    n -= n % w.blockAlign;
    n = (uint32_t)minz(n, 50u * w.blockAlign); // ~2 s de son par appel
    if (n) {
        int r = s_file.read(s_inBuf, n);
        if (r < (int)n) {
            s_cv.abort = true;
            s_c2.quit = true;
            s_err = E_SD;
            return;
        }
        pipePut(s_c2.a, s_c2.aw, s_inBuf, n);
        s_inPos += n;
        s_cv.pushed += n;
    }
    if (w.dataLen - s_inPos < w.blockAlign)
        s_c2.inDone = true;
}

// Sortie de la tache (B) -> fichier.
bool convDrain()
{
    for (int k = 0; k < 4; k++) {
        uint32_t used = s_c2.bw - s_c2.br;
        if (!used)
            break;
        uint32_t off = s_c2.br % kC2Ring;
        uint32_t n = (uint32_t)minz(minz(used, kIoChunk), kC2Ring - off);
        if (s_cv.out.write(s_c2.b + off, n) != n)
            return false;
        __sync_synchronize();
        s_c2.br = s_c2.br + n;
        s_cv.outBytes += n;
    }
    return true;
}

// voc.poll(), etat V_CONV.
void convPoll()
{
    if (!s_cv.abort && s_c2.failed) {
        s_cv.abort = true;
        s_err = E_MEM;
    }
    if (s_cv.abort) {
        s_c2.quit = true;
        if (!s_c2.running) {
            int e = s_err;
            convFinish(false, e);
        }
        return;
    }
    if (s_cv.enc)
        convFeedEnc();
    else
        convFeedDec();
    if (s_cv.abort)
        return;
    if (!convDrain()) {
        s_cv.abort = true;
        s_c2.quit = true;
        s_err = E_SD_WRITE;
        return;
    }
    if (s_c2.idle && !s_c2.running && s_c2.bw == s_c2.br)
        convFinish(true, E_NONE);
}

// Progression (ms de son deja traites par Codec2, ms au total).
uint32_t convDoneMs()
{
    const vocdec::C2Mode &m = vocdec::kC2[s_cv.mode];
    uint32_t frames = s_c2.outFrame ? s_c2.bw / s_c2.outFrame : 0;
    uint32_t ms = (uint32_t)((uint64_t)frames * m.samples * 1000 / 8000);
    return ms > s_cv.totalMs ? s_cv.totalMs : ms;
}

// Prepare et lance une conversion de s_path (deja ouvert dans s_file, en-tete lu dans s_dec.w) vers dst.
bool convBegin(const char *dstName, int mode, bool delSrc, bool thenPlay)
{
    const vocdec::WavInfo &w = s_dec.w;
    bool dec = (w.fmt == vocdec::FMT_C2);
    s_cv.enc = !dec;
    s_cv.mode = dec ? w.c2mode : mode;
    s_cv.delSrc = delSrc;
    s_cv.thenPlay = thenPlay;
    s_cv.abort = false;
    s_cv.outBytes = 0;
    s_cv.pushed = 0;
    s_cv.totalMs = (uint32_t)((uint64_t)w.totalFrames * 1000 / w.rate);
    if (!vocResolve(dstName, s_cv.dst, sizeof(s_cv.dst)) || !strcmp(s_cv.dst, s_path)) {
        s_file.close();
        s_err = E_PATH;
        return false;
    }
    bool ok = allocRing();
    s_inBuf = (uint8_t *)heap_caps_malloc(kInBuf, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    s_outBuf = (int16_t *)heap_caps_malloc(kOutBuf, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!dec && w.fmt == vocdec::FMT_IMA && w.channels == 2) {
        s_imaTmp = (int16_t *)heap_caps_malloc(w.framesPerBlock * 2, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        ok = ok && s_imaTmp;
    }
    ok = ok && s_inBuf && s_outBuf && w.blockAlign <= kInBuf && (dec || vocdec::outBytesPerBlock(w) <= kOutBuf);
    if (!ok || !s_file.seekSet(w.dataStart)) {
        s_file.close();
        releaseBuf();
        s_err = ok ? E_SD : E_MEM;
        return false;
    }
    if (!dec) {
        s_dec.tmp = s_imaTmp;
        s_dec.reset();
        // vers 8 kHz : passe-bas a 3,4 kHz avant de reduire ; en montant, passe-bas sous l'ancienne moitie
        s_cv.step = ((uint64_t)w.rate << 32) / 8000;
        s_cv.pos = 0;
        s_cv.idx = 0;
        s_cv.prev = 0;
        const float kQ[3] = {0.5176f, 0.7071f, 1.9319f};
        s_cv.usePre = w.rate > 8200;
        s_cv.usePost = w.rate < 7000;
        for (int q = 0; q < 3; q++) {
            if (s_cv.usePre)
                s_cv.pre[q].set(3400.0f, (float)w.rate, kQ[q]);
            if (s_cv.usePost)
                s_cv.post[q].set(0.45f * (float)w.rate, 8000.0f, kQ[q]);
        }
    }
    if (SDFs.exists(s_cv.dst))
        SDFs.remove(s_cv.dst);
    s_cv.out = SDFs.open(s_cv.dst, O_WRONLY | O_CREAT | O_TRUNC);
    uint8_t h[kHdr];
    uint32_t hl = dec ? (uint32_t)kHdr : vocdec::kC2Hdr;
    if (dec)
        pcmHeader(h, 8000, 0);
    else
        vocdec::c2Header(h, s_cv.mode);
    if (s_cv.out && !thenPlay)
        stampFile(s_cv.out, T_CREATE | T_WRITE | T_ACCESS);
    if (!s_cv.out || s_cv.out.write(h, hl) != hl) {
        sdWhy("creation du fichier (conversion)");
        if (s_cv.out)
            s_cv.out.close();
        SDFs.remove(s_cv.dst);
        s_file.close();
        releaseBuf();
        s_err = E_SD_CREATE;
        return false;
    }
    s_inPos = 0;
    s_outFrames = 0;
    s_eof = false;
    if (!c2Start(!dec, s_cv.mode)) {
        s_cv.out.close();
        SDFs.remove(s_cv.dst);
        s_file.close();
        releaseBuf();
        s_err = E_MEM;
        return false;
    }
    s_state = V_CONV;
    LOG_INFO("voc: conversion '%s' -> '%s' (%s, Codec2 %u bit/s, %u ms)", s_path, s_cv.dst, dec ? "decodage" : "encodage",
             (unsigned)vocdec::kC2[s_cv.mode].bitrate, (unsigned)s_cv.totalMs);
    return true;
}

// T-Music : demarre la lecture d'un MP3 / AAC / FLAC / Ogg Opus (s_file est ouvert, sz = sa taille).
// false : voir le code d'erreur de poll() (17 Vorbis, 18 M4A, 4 illisible, 1 memoire, 2 SD).
bool musBegin(vocmus::Fmt f, uint32_t sz)
{
    auto rd = [](void *, uint32_t pos, void *buf, uint32_t n) -> int { return s_file.seekSet(pos) ? s_file.read(buf, n) : -1; };
    vocmus::Why why = vocmus::probe(f, rd, nullptr, sz, s_mp);
    if (why != vocmus::WHY_OK) {
        s_file.close();
        s_err = why == vocmus::WHY_VORBIS ? E_VORBIS : why == vocmus::WHY_MP4 ? E_MP4 : E_WAV;
        return false;
    }
    uint32_t first = vocmus::firstByte(s_mp);
    if (!allocRing() || !s_file.seekSet(first)) {
        bool mem = s_buf == nullptr;
        s_file.close();
        releaseBuf();
        s_err = mem ? E_MEM : E_SD;
        return false;
    }
    s_up = 1;
    s_upFirst = true;
    s_totalMs = s_mp.totalMs;
    s_byteRate = s_mp.rate * 2;
    s_total = (size_t)kHdr + 0x7FFFFF00u; // la taille n'est pas connue d'avance : l'en-tete en annonce une tres grande
    s_musPos = first;
    s_musIn = false;
    s_musFailSaid = false;
    s_eof = false;
    memset(s_playHdr, 0, sizeof(s_playHdr)); // (le decodeur y met l'en-tete qu'il fabrique)
    s_mus = true;
    vocmus::Sink sk = {s_buf, (uint32_t)kRing, &s_wr, &s_rd, &s_eof, s_playHdr};
    if (!vocmus::start(s_mp, sk, first, 0)) {
        s_file.close();
        releaseBuf();
        s_err = E_MEM;
        return false;
    }
    s_inPos = 0;
    s_outFrames = 0;
    s_seekReq = false;
    s_seekBaseMs = 0;
    s_tapN = 0;
    s_underruns = 0;
    s_playEnded = false;
    s_audioOn = false;
    s_src.pos_ = 0;
    s_src.open_ = true;
    s_state = V_LOAD;
    LOG_INFO("voc: musique '%s' format %u, %u voie(s), %u Hz, %u ms", s_path, (unsigned)f, (unsigned)s_mp.chans,
             (unsigned)s_mp.rate, (unsigned)s_totalMs);
    return true;
}

} // namespace

// =================================================================================================
// API C (appelee par TDeckLua.cpp)
// =================================================================================================

// Demarre un enregistrement dans <dossier de l'app>/<name>. false : voir le code d'erreur de poll().
extern "C" bool tdeck_voc_record(const char *name)
{
    if (s_closeReq || s_state != V_IDLE || s_buf || s_taskRunning || s_audioOn) {
        s_err = E_BUSY;
        return false;
    }
    if (!name || !vocResolve(name, s_path, sizeof(s_path))) {
        s_err = E_PATH;
        return false;
    }
    if (s_file)
        s_file.close();
    if (SDFs.exists(s_path))
        SDFs.remove(s_path);
    // Le fichier reste ouvert pendant tout l'enregistrement : le son y part au fil de l'eau (voc.poll()).
    s_clkRec = s_clk;
    s_fileRate = (s_clkRec == 0 ? kRatesNew : kRatesOld)[s_rateStep - 1];
    s_rate = hwRateFor(s_fileRate);
    s_decim = s_rate / s_fileRate;
    uint8_t h[kHdr];
    wavHeader(h, 0); // provisoire : reecrit a la fin avec les vraies tailles
    s_file = SDFs.open(s_path, O_WRONLY | O_CREAT | O_TRUNC);
    if (!s_file) { // un 2e essai : le bus SPI est partage avec l'ecran et la radio
        delay(50);
        s_file = SDFs.open(s_path, O_WRONLY | O_CREAT | O_TRUNC);
    }
    if (s_file)
        stampFile(s_file, T_CREATE | T_WRITE | T_ACCESS); // creation = debut de l'enregistrement
    if (!s_file || s_file.write(h, kHdr) != kHdr) {
        sdWhy("creation du fichier (enregistrement)");
        int e = E_SD_CREATE;
        if (SDFs.fatType() == 0) { // volume non monte : pas de carte
            e = E_SD_NOCARD;
        } else {
            char dir[sizeof(s_path)];
            strncpy(dir, s_path, sizeof(dir) - 1);
            dir[sizeof(dir) - 1] = 0;
            char *sl = strrchr(dir, '/');
            if (sl && sl != dir) {
                *sl = 0;
                if (!SDFs.exists(dir))
                    e = E_SD_NODIR;
            }
        }
        if (s_file) {
            s_file.close();
            SDFs.remove(s_path);
        }
        s_err = e;
        return false;
    }
    if (!allocRing()) {
        s_file.close();
        SDFs.remove(s_path);
        s_err = E_MEM;
        return false;
    }
    s_cap = kRecCapBytes;
    s_len = 0;
    s_done = 0;
    s_lastSync = 0;
    s_dropped = 0;
    s_writeFail = false;
    s_level = 0;
    s_taskStop = false;
    s_recDone = false;
    s_recFail = false;
    s_discard = false;
    s_taskRunning = true;
    s_state = V_REC;
    if (xTaskCreatePinnedToCore(recTask, "voc", 8192, nullptr, 5, nullptr, 0) != pdPASS) {
        s_taskRunning = false;
        s_file.close();
        SDFs.remove(s_path);
        releaseBuf();
        s_state = V_IDLE;
        s_err = E_MEM;
        return false;
    }
    return true;
}

// Lit <dossier de l'app>/<name> : voc.poll() remplit l'anneau depuis la SD, la lecture demarre quand
// une petite avance est prise (kPrefill), puis le fichier continue d'arriver pendant qu'il joue.
extern "C" bool tdeck_voc_play(const char *name)
{
    if (s_closeReq || s_state != V_IDLE || s_buf || s_taskRunning || s_audioOn) {
        s_err = E_BUSY;
        return false;
    }
    if (!audioThread) {
        s_err = E_AUDIO;
        return false;
    }
    if (!name || !vocResolve(name, s_path, sizeof(s_path))) {
        s_err = E_PATH;
        return false;
    }
    s_playTmp = !strcmp(name, kPlayTmp); // (le decodage d'un .c2 : supprime apres la lecture)
    s_loop = false;                      // la boucle se redemande a chaque lecture (voc.section)
    s_jump = false;
    s_mus = false;
    s_musHeld = false;
    if (s_file)
        s_file.close();
    s_file = SDFs.open(s_path, O_RDONLY);
    if (!s_file) {
        s_playTmp = false;
        sdWhy("ouverture du fichier (lecture)");
        s_err = E_SD;
        return false;
    }
    uint32_t sz = (uint32_t)s_file.fileSize();
    auto readAt = [](uint32_t pos, void *buf, uint32_t n) -> int { return s_file.seekSet(pos) ? s_file.read(buf, n) : -1; };
    s_dec.w = vocdec::WavInfo();
    vocmus::Fmt mf = vocmus::fmtOfName(name);
    if (mf != vocmus::F_NONE)
        return musBegin(mf, sz);
    if (vocdec::parseC2(readAt, sz, s_dec.w)) // Codec2 : decode d'abord dans un WAV provisoire, lu ensuite
        return convBegin(kPlayTmp, 0, false, true);
    if (!vocdec::parseWav(readAt, sz, s_dec.w)) {
        s_file.close();
        s_err = E_WAV; // format inconnu (MP3 dans un .wav, ADPCM Microsoft, A-law...)
        return false;
    }
    const vocdec::WavInfo &w = s_dec.w;
    s_up = w.rate < 4000 ? 4 : w.rate < 8000 ? 2 : 1;
    s_upFirst = true;
    bool ok = allocRing();
    s_inBuf = (uint8_t *)heap_caps_malloc(kInBuf, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    s_outBuf = (int16_t *)heap_caps_malloc(kOutBuf, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (w.fmt == vocdec::FMT_IMA && w.channels == 2) {
        s_imaTmp = (int16_t *)heap_caps_malloc(w.framesPerBlock * 2, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        ok = ok && s_imaTmp;
    }
    // un bloc doit tenir dans les tampons (ADPCM IMA a tres gros blocs : refuse plutot que deborder)
    ok = ok && s_inBuf && s_outBuf && w.blockAlign <= kInBuf && vocdec::outBytesPerBlock(w) * s_up <= kOutBuf;
    if (!ok || !s_file.seekSet(w.dataStart)) {
        s_file.close();
        releaseBuf();
        s_err = ok ? E_SD : E_MEM;
        return false;
    }
    s_dec.tmp = s_imaTmp;
    s_dec.reset();
    s_byteRate = w.rate * 2 * s_up;
    s_total = kHdr + (size_t)w.totalFrames * 2 * s_up;
    s_totalMs = (uint32_t)((uint64_t)w.totalFrames * 1000 / w.rate);
    playHeader(s_playHdr, w.totalFrames);
    ringPut(s_playHdr, kHdr); // AudioGeneratorWAV lit cet en-tete depuis l'anneau
    s_inPos = 0;
    s_outFrames = 0;
    s_eof = false;
    s_seekReq = false;
    s_seekBaseMs = 0;
    s_tapN = 0;
    s_underruns = 0;
    s_playEnded = false;
    s_audioOn = false;
    s_src.pos_ = 0;
    s_src.open_ = true;
    s_state = V_LOAD;
    LOG_INFO("voc: lecture '%s' format 0x%X, %u voie(s), %u Hz, %u bits, %u ms", s_path, (unsigned)w.fmt,
             (unsigned)w.channels, (unsigned)w.rate, (unsigned)w.bits, (unsigned)s_totalMs);
    return true;
}

// voc.section(de, a) en ms : le morceau [de, a[ du son tourne en boucle (a <= 0 : jusqu'a la fin). WAV seulement,
// qui doit tenir entier dans le tampon une fois decode (1 Mo, soit 32 s en 16 kHz mono). 1er appel juste apres
// voc.play (rien ne joue encore), ensuite a tout moment : le saut est immediat. false si impossible.
extern "C" bool tdeck_voc_section(int32_t fromMs, int32_t toMs)
{
    if (s_mus || !s_buf || s_total <= kHdr || s_total > kRing)
        return false;
    if (s_state != V_LOAD && !(s_loop && (s_state == V_PLAY || s_state == V_PAUSE)))
        return false;
    uint32_t end = (uint32_t)s_total;
    uint32_t a = kHdr + (uint32_t)(((uint64_t)(fromMs > 0 ? fromMs : 0) * s_byteRate / 1000) & ~1ull);
    uint32_t b = toMs > 0 ? kHdr + (uint32_t)(((uint64_t)toMs * s_byteRate / 1000) & ~1ull) : end;
    if (b > end)
        b = end;
    if (a >= b)
        return false;
    bool first = !s_loop;
    if (first) {
        // le lecteur WAV s'arrete apres la taille annoncee dans l'en-tete (octet 40 du tampon) : "infinie"
        put32(s_buf + 40, 0x7FFFFFFEu);
        put32(s_buf + 4, 0x7FFFFFFEu + 36u);
    }
    s_loopA = a;
    s_loopB = b;
    __sync_synchronize(); // les bornes avant les drapeaux
    s_jump = !(first && a == kHdr);
    s_loop = true;
    return true;
}

// Arrete l'enregistrement (le fichier est ecrit ; discard = true le jette) ou la lecture.
extern "C" void tdeck_voc_stop(bool discard)
{
    switch (s_state) {
    case V_REC:
        if (discard)
            s_discard = true;
        s_taskStop = true;
        break;
    case V_LOAD: // rien ne joue encore : on range tout de suite
        s_seekReq = false;
        closePlayFile();
        s_src.open_ = false;
        releaseBuf();
        s_state = V_IDLE;
        break;
    case V_PLAY:
        s_pauseReq = false;
        s_stopReq = true;
        break;
    case V_PAUSE: // rien ne joue : on range tout de suite
        closePlayFile();
        s_src.open_ = false;
        releaseBuf();
        s_state = V_IDLE;
        break;
    case V_CONV: // la tache Codec2 s'arrete, voc.poll() range ensuite (fichier de sortie supprime)
        s_cv.abort = true;
        break;
    default: // V_SAVE : on ne l'interrompt pas, l'en-tete doit etre ecrit
        break;
    }
}

// Fait avancer les jobs (a appeler a chaque on_tick, depuis la tache UI). Retourne l'etat (0 repos,
// 1 enregistre, 2 termine l'ecriture, 3 prepare la lecture, 4 lit) ; *a / *b = (ms ecoulees, ms maxi)
// en REC et PLAY, (octets faits, octets a faire) en SAVE et LOAD ; *level 0..100 en REC ; *err 0 ou code
// d'erreur (rendu une seule fois).
extern "C" int tdeck_voc_poll(int32_t *a, int32_t *b, int *level, int *err)
{
    switch (s_state) {
    case V_REC:
        drainRec(false);
        if (s_recDone) {
            s_recDone = false;
            if (s_recFail || s_discard || s_writeFail || s_len < (size_t)s_fileRate / 2)
                finishRec(); // rien a garder : directement au repos
            else
                s_state = V_SAVE;
        }
        break;
    case V_SAVE:
        drainRec(true);
        if (s_writeFail || ringUsed() == 0)
            finishRec();
        break;
    case V_LOAD:
        fillPlay();
        if (ringUsed() >= kPrefill || s_eof) {
            s_playReqAt = millis();
            s_state = V_PLAY;
            s_playReq = true; // la boucle principale demarre le son
        }
        break;
    case V_PLAY:
        if (s_playEnded && s_pauseReq && s_err == E_NONE && !(s_eof && ringUsed() == 0)) { // pause (pas la fin du fichier) : on garde tout
            s_playEnded = false;
            s_pauseReq = false;
            s_seekReq = false;
            // position exacte : ce que le lecteur a deja pris dans l'anneau (le peu reste en DMA est perdu)
            if (s_mus) { // musique : le decodeur se fige (l'anneau PCM garde ce qui n'a pas ete joue)
                vocmus::hold(true);
                s_musHeld = true;
            }
            uint32_t frames = s_src.pos_ > kHdr ? (s_src.pos_ - kHdr) / 2 / s_up : 0;
            s_pausedMs = s_seekBaseMs + (uint32_t)((uint64_t)frames * 1000 / playRate());
            if (s_totalMs && s_pausedMs >= s_totalMs)
                s_pausedMs = s_totalMs - 1;
            s_musPauseAt = s_pausedMs;
            s_src.open_ = false;
            s_state = V_PAUSE;
        } else if (s_playEnded && s_seekReq && s_err == E_NONE) { // son arrete pour un saut : on relance plus loin
            s_playEnded = false;
            s_seekReq = false;
            restartAt(s_seekMs);
        } else if (s_playEnded) { // fini, arrete ou echoue (tdeck_voc_service) : on range
            s_playEnded = false;
            s_seekReq = false;
            s_pauseReq = false;
            closePlayFile();
            s_src.open_ = false;
            if (s_underruns)
                LOG_WARN("voc: lecture privee de donnees %u fois (SD trop lente)", (unsigned)s_underruns);
            releaseBuf();
            s_state = V_IDLE;
        } else {
            fillPlay();
        }
        break;
    case V_CONV:
        convPoll();
        break;
    default:
        break;
    }
    c2Reap();
    if (s_mus && !s_musFailSaid && (s_state == V_LOAD || s_state == V_PLAY) && vocmus::failed()) { // rien n'a pu etre decode
        s_musFailSaid = true;
        s_err = E_WAV;
        tdeck_voc_stop(false);
    }

    int st = s_state;
    int32_t va = 0, vb = 0;
    int lvl = 0;
    switch (st) {
    case V_REC:
        va = (int32_t)((uint64_t)s_len * 1000 / (s_fileRate * 2));
        vb = 0; // (v23 : pas de duree maxi)
        lvl = s_level;
        break;
    case V_SAVE:
        va = (int32_t)s_done;
        vb = (int32_t)(s_done + ringUsed());
        break;
    case V_LOAD: // (ms, ms total) : la position de depart, le son va commencer
        va = (int32_t)(s_seekReq ? s_seekMs : s_seekBaseMs);
        vb = (int32_t)s_totalMs;
        break;
    case V_PAUSE:
        va = (int32_t)s_pausedMs;
        vb = (int32_t)s_totalMs;
        break;
    case V_CONV: // (ms deja passes par Codec2, ms au total)
        va = (int32_t)convDoneMs();
        vb = (int32_t)s_cv.totalMs;
        break;
    case V_PLAY: {
        vb = (int32_t)s_totalMs;
        uint32_t el = s_seekReq ? s_seekMs : s_seekBaseMs; // pendant un saut : deja la destination
        if (s_audioOn && !s_seekReq)
            el += millis() - s_playStart;
        va = (int32_t)((s_totalMs && el > s_totalMs) ? s_totalMs : el);
        break;
    }
    default:
        break;
    }
    if (a)
        *a = va;
    if (b)
        *b = vb;
    if (level)
        *level = lvl;
    if (err) {
        *err = s_err;
        s_err = E_NONE;
    }
    return st;
}

// Saute a ms pendant la lecture (ou sa preparation). false si rien ne joue.
extern "C" bool tdeck_voc_seek(int32_t ms)
{
    if (s_state != V_PLAY && s_state != V_LOAD && s_state != V_PAUSE)
        return false;
    if (ms < 0)
        ms = 0;
    if (s_totalMs && (uint32_t)ms >= s_totalMs)
        ms = (int32_t)s_totalMs - 1;
    if (s_state == V_PAUSE) { // en pause : on deplace seulement le point de reprise
        s_pausedMs = (uint32_t)ms;
        return true;
    }
    s_seekMs = (uint32_t)ms;
    if (s_state == V_LOAD && !s_playReq && !s_audioOn) { // le son n'a pas encore demarre : on repart tout de suite
        restartAt(s_seekMs);
        return s_state == V_LOAD;
    }
    s_seekReq = true;
    s_stopReq = true; // tdeck_voc_service arrete le son, voc.poll() relance a s_seekMs
    return true;
}

// Pause : le son s'arrete, le fichier et la position sont gardes (etat 5). false si rien ne joue.
extern "C" bool tdeck_voc_pause(void)
{
    if (s_state == V_LOAD && !s_playReq && !s_audioOn) { // le son n'a pas encore demarre
        s_pausedMs = s_seekReq ? s_seekMs : s_seekBaseMs;
        s_seekReq = false;
        s_src.open_ = false;
        s_state = V_PAUSE;
        return true;
    }
    if (s_state != V_PLAY && s_state != V_LOAD)
        return false;
    s_pauseReq = true;
    s_stopReq = true; // tdeck_voc_service arrete le son, voc.poll() passe en pause
    return true;
}

// Reprise apres une pause, au point de pause (ou la ou voc.seek l'a deplace).
extern "C" bool tdeck_voc_resume(void)
{
    if (s_state != V_PAUSE)
        return false;
    if (s_mus && s_musHeld && s_pausedMs == s_musPauseAt && s_buf && s_src.pos_ >= kHdr + 2) {
        // reprise sur place : on remet un en-tete WAV juste avant ce qui n'a pas ete joue (le decodeur garde 64 octets
        // de marge devant s_rd pour ca) et on laisse repartir le decodeur, sans relire la SD ni redecoder.
        s_rd = s_rd - (uint32_t)kHdr;
        for (uint32_t i = 0; i < kHdr; i++)
            s_buf[(s_rd + i) % kRing] = s_playHdr[i];
        s_src.pos_ = 0;
        s_src.open_ = true;
        s_seekBaseMs = s_pausedMs;
        s_audioOn = false;
        s_musHeld = false;
        s_state = V_LOAD;
        vocmus::hold(false);
        return true;
    }
    restartAt(s_pausedMs);
    return s_state == V_LOAD;
}

// Vumetre : niveau 0..100 de 8 bandes de frequence (graves -> aigus) du son qui sort en ce moment.
// FFT 512 points (fenetre de Hann) sur les derniers echantillons joues ; 0 quand rien ne joue.
extern "C" void tdeck_voc_levels(int out[8])
{
    for (int k = 0; k < 8; k++)
        out[k] = 0;
    if (!s_audioOn || s_tapN < (uint32_t)kTap)
        return;
    static float re[kTap], im[kTap];
    uint32_t n0 = s_tapN; // le plus ancien echantillon de la fenetre = s_tap[n0 % kTap]
    for (int i = 0; i < kTap; i++) {
        float w = 0.5f - 0.5f * cosf(2.0f * (float)M_PI * i / (kTap - 1));
        re[i] = s_tap[(n0 + i) % kTap] * w / 32768.0f;
        im[i] = 0.0f;
    }
    // FFT radix 2 en place
    for (int i = 1, j = 0; i < kTap; i++) {
        int bit = kTap >> 1;
        for (; j & bit; bit >>= 1)
            j ^= bit;
        j ^= bit;
        if (i < j) {
            float t = re[i];
            re[i] = re[j];
            re[j] = t;
        }
    }
    for (int len = 2; len <= kTap; len <<= 1) {
        float a = -2.0f * (float)M_PI / len, wr = cosf(a), wi = sinf(a);
        for (int i = 0; i < kTap; i += len) {
            float cr = 1.0f, ci = 0.0f;
            for (int k = 0; k < len / 2; k++) {
                int p = i + k, q = p + len / 2;
                float tr = re[q] * cr - im[q] * ci, ti = re[q] * ci + im[q] * cr;
                re[q] = re[p] - tr;
                im[q] = im[p] - ti;
                re[p] += tr;
                im[p] += ti;
                float ncr = cr * wr - ci * wi;
                ci = cr * wi + ci * wr;
                cr = ncr;
            }
        }
    }
    // 8 bandes logarithmiques de 80 Hz a 8 kHz (ou a la moitie de la frequence d'echantillonnage)
    uint32_t fs = get32(s_playHdr + 24);
    if (!fs)
        fs = kRateDefault;
    float top = fs / 2.0f < 8000.0f ? fs / 2.0f : 8000.0f;
    float binHz = (float)fs / kTap;
    int lo = (int)(80.0f / binHz);
    if (lo < 1)
        lo = 1;
    for (int k = 0; k < 8; k++) {
        float fHi = 80.0f * powf(top / 80.0f, (k + 1) / 8.0f);
        int hi = (int)(fHi / binHz);
        if (hi <= lo)
            hi = lo + 1;
        if (hi > kTap / 2)
            hi = kTap / 2;
        float pw = 0.0f;
        for (int b = lo; b < hi; b++)
            pw += re[b] * re[b] + im[b] * im[b];
        // puissance -> dB pleine echelle (fenetre de Hann : facteur 4/N^2 pour un sinus), puis -60..-6 dB -> 0..100
        float db = 10.0f * log10f(pw * 4.0f / ((float)kTap * kTap) * 2.0f + 1e-12f);
        int v = (int)((db + 60.0f) * 100.0f / 54.0f);
        out[k] = v < 0 ? 0 : (v > 100 ? 100 : v);
        lo = hi;
    }
}

// Gain du micro 1..5 (step <= 0 : on lit seulement). Prend effet au prochain enregistrement.
extern "C" int tdeck_voc_gain(int step)
{
    if (step >= 1)
        s_gainStep = step > 5 ? 5 : step;
    return s_gainStep;
}

// Qualite 1..4 = 16 / 24 / 32 / 48 kHz (step <= 0 : on lit seulement). Prend effet au prochain
// enregistrement. *hz recoit la frequence, *maxSec la duree maxi possible avec la PSRAM libre maintenant.
extern "C" int tdeck_voc_bits(void) { return s_bits; }
extern "C" int tdeck_voc_chans(void) { return s_chans; }
extern "C" void tdeck_voc_slots(int out[4])
{
    for (int c = 0; c < 4; c++)
        out[c] = s_slotRms[c];
}
// Tension des micros, index 0..7 (2,18 .. 2,87 V) ; idx < 0 : on lit seulement. Prochain enregistrement.
extern "C" int tdeck_voc_bias(int idx)
{
    if (idx >= 0)
        s_bias = idx > 7 ? 7 : idx;
    return s_bias;
}

// Reglage d'horloge du micro : 0 = nouveau, 1 = ancien (mode < 0 : on lit seulement). Prochain enregistrement.
// TEST : reduction du gain analogique 0 / 1 / 2 (mode < 0 : on lit seulement). Prochain enregistrement.
extern "C" int tdeck_voc_analog(int mode)
{
    if (mode >= 0)
        s_ana = mode > 2 ? 2 : mode;
    return s_ana;
}

extern "C" int tdeck_voc_clock(int mode)
{
    if (mode >= 0)
        s_clk = mode ? 1 : 0;
    return s_clk;
}

extern "C" int tdeck_voc_rate(int step, int *hz, int *maxSec)
{
    if (step >= 1)
        s_rateStep = step > kNumRates ? kNumRates : step;
    int r = (s_clk == 0 ? kRatesNew : kRatesOld)[s_rateStep - 1];
    if (hz)
        *hz = r;
    if (maxSec)
        *maxSec = 0; // v23 : pas de duree maxi (la place sur la carte seulement)
    return s_rateStep;
}

// Lit l'en-tete d'un enregistrement de l'app : frequence (Hz) et duree (ms). false si le fichier n'est
// pas un WAV PCM lisible. A appeler depuis la tache UI (verrou SPI deja tenu), comme le reste.
// Dossier des enregistrements (cree s'il manque). false : pas de carte SD utilisable.
extern "C" bool tdeck_voc_dir(char *out, int cap)
{
    if (SDFs.fatType() == 0)
        return false;
    if (!SDFs.exists(kRecDir))
        SDFs.mkdir(kRecDir);
    if (!SDFs.exists(kRecDir))
        return false;
    snprintf(out, cap, "%s", kRecDir);
    return true;
}

// T-Music : liste triee (ordre alphabetique, casse ignoree) des fichiers audio d'un dossier sous /Music : wav, c2, mp3, aac,
// flac, ogg / oga / opus. Les sous-dossiers, les noms de plus de 62 caracteres et les fichiers caches ne sont pas listes.
// buf recoit au plus max noms de stride octets, a partir du skip-ieme ; *total = nombre de fichiers audio du dossier.
// Rend le nombre de noms ecrits, ou -1 (dossier absent / pas de carte) / -2 (memoire). skip = 0 relit le dossier, sinon la
// liste gardee en memoire (PSRAM) est reprise : voc.close() la libere.
static constexpr int kListMax = 1500, kListNm = 64;
static char *s_listAll = nullptr;
static int s_listN = 0;
static char s_listDir[96] = "";
static void listFree()
{
    if (s_listAll)
        heap_caps_free(s_listAll);
    s_listAll = nullptr;
    s_listN = 0;
    s_listDir[0] = 0;
}
static bool isAudioName(const char *nm)
{
    if (vocmus::fmtOfName(nm) != vocmus::F_NONE)
        return true;
    const char *dot = strrchr(nm, '.');
    return dot && (!strcasecmp(dot + 1, "wav") || !strcasecmp(dot + 1, "c2"));
}
extern "C" int tdeck_voc_list(const char *dir, char *buf, int stride, int max, int skip, int *total)
{
    if (total)
        *total = 0;
    if (!dir || strncmp(dir, "/Music", 6) || strstr(dir, "..") || strlen(dir) >= sizeof(s_listDir) || !buf || stride < 8 ||
        max <= 0)
        return -1;
    if (skip < 0)
        skip = 0;
    if (skip == 0 || !s_listAll || strcmp(dir, s_listDir)) {
        listFree();
        if (SDFs.fatType() == 0)
            return -1;
        FsFile d = SDFs.open(dir, O_RDONLY);
        if (!d || !d.isDirectory()) {
            if (d)
                d.close();
            return -1;
        }
        char *all = (char *)heap_caps_malloc((size_t)kListMax * kListNm, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (!all) {
            d.close();
            return -2;
        }
        int n = 0;
        FsFile e;
        while (n < kListMax) {
            e = d.openNextFile();
            if (!e)
                break;
            char nm[kListNm];
            size_t len = e.getName(nm, sizeof(nm));
            bool isDir = e.isDirectory();
            e.close();
            if (!len || len >= (size_t)kListNm - 1 || isDir || nm[0] == '.' || nm[0] == '~' || !isAudioName(nm))
                continue;
            memcpy(all + (size_t)n * kListNm, nm, kListNm);
            n++;
        }
        d.close();
        qsort(all, (size_t)n, kListNm, [](const void *a, const void *b) -> int { return strcasecmp((const char *)a, (const char *)b); });
        s_listAll = all;
        s_listN = n;
        snprintf(s_listDir, sizeof(s_listDir), "%s", dir);
    }
    if (total)
        *total = s_listN;
    int n = 0;
    for (int i = skip; i < s_listN && n < max; i++, n++)
        snprintf(buf + (size_t)n * stride, stride, "%s", s_listAll + (size_t)i * kListNm);
    return n;
}

// Conversion Codec2 de src vers dst (noms dans le dossier de l'app) :
//  - src WAV (tout format lisible) -> dst .c2 dans le mode Codec2 `mode` (0 = 3200 ... 5 = 1200, 7 = 700B) ;
//  - src .c2 -> dst WAV 8 kHz 16 bits (mode ignore).
// delSrc : la source est supprimee si tout s'est bien passe (enregistrement direct en Codec2).
// Etat V_CONV pendant le travail (voc.poll : ms faites, ms au total), puis V_IDLE. false : voir le code d'erreur.
extern "C" bool tdeck_voc_convert(const char *src, const char *dst, int mode, bool delSrc)
{
    c2Reap();
    if (s_closeReq || s_state != V_IDLE || s_buf || s_taskRunning || s_audioOn || s_c2Task) {
        s_err = E_BUSY;
        return false;
    }
    if (mode < 0 || mode >= vocdec::kC2Modes)
        mode = 5;
    if (!src || !dst || !vocResolve(src, s_path, sizeof(s_path))) {
        s_err = E_PATH;
        return false;
    }
    if (s_file)
        s_file.close();
    s_file = SDFs.open(s_path, O_RDONLY);
    if (!s_file) {
        sdWhy("ouverture du fichier (conversion)");
        s_err = E_SD;
        return false;
    }
    uint32_t sz = (uint32_t)s_file.fileSize();
    auto readAt = [](uint32_t pos, void *buf, uint32_t n) -> int { return s_file.seekSet(pos) ? s_file.read(buf, n) : -1; };
    s_dec.w = vocdec::WavInfo();
    if (!vocdec::parseC2(readAt, sz, s_dec.w) && !vocdec::parseWav(readAt, sz, s_dec.w)) {
        s_file.close();
        s_err = E_WAV;
        return false;
    }
    return convBegin(dst, mode, delSrc, false);
}

extern "C" bool tdeck_voc_info(const char *name, int *hz, int *ms)
{
    char path[sizeof(s_path)];
    if (!name || !vocResolve(name, path, sizeof(path)))
        return false;
    if (s_file && !strcmp(path, s_path)) // fichier en cours d'ecriture / de lecture : on n'y touche pas
        return false;
    FsFile f = SDFs.open(path, O_RDONLY);
    if (!f)
        return false;
    auto readAt = [&f](uint32_t pos, void *buf, uint32_t n) -> int { return f.seekSet(pos) ? f.read(buf, n) : -1; };
    vocdec::WavInfo w;
    uint32_t fsz = (uint32_t)f.fileSize();
    bool ok = vocdec::parseC2(readAt, fsz, w) || vocdec::parseWav(readAt, fsz, w);
    f.close();
    if (!ok)
        return false;
    if (hz)
        *hz = (int)w.rate;
    if (ms)
        *ms = (int)((uint64_t)w.totalFrames * 1000 / w.rate);
    return true;
}

// Fiche d'un fichier du dossier de l'app (bouton Info). out[12] :
//   0 en-tete lisible (0/1), 1 format (1 PCM, 3 flottant, 0x11 IMA ADPCM, 0x31 GSM 6.10, 0xC2 Codec2, sinon le
//   code lu), 2 voies, 3 Hz, 4 bits par echantillon (Codec2 : bit/s), 5 taille en octets, 6 duree en ms,
//   7..11 date de creation (annee, mois, jour, heure, minute ; annee 0 = inconnue).
// false : fichier introuvable / illisible, ou en cours d'enregistrement.
extern "C" bool tdeck_voc_details(const char *name, int out[12])
{
    for (int k = 0; k < 12; k++)
        out[k] = 0;
    char path[sizeof(s_path)];
    if (!name || !vocResolve(name, path, sizeof(path)))
        return false;
    if ((s_state == V_REC || s_state == V_SAVE) && !strcmp(path, s_path))
        return false;
    FsFile f = SDFs.open(path, O_RDONLY); // (une 2e ouverture en lecture seule, meme pendant la lecture)
    if (!f)
        return false;
    uint32_t sz = (uint32_t)f.fileSize();
    out[5] = (int)(sz > 0x7FFFFFFF ? 0x7FFFFFFF : sz);
    uint16_t fd = 0, ft = 0;
    if ((f.getCreateDateTime(&fd, &ft) && fd) || (f.getModifyDateTime(&fd, &ft) && fd)) {
        int y = 1980 + (fd >> 9);
        if (y > 1980) { // 1980-01-01 = date par defaut, pas une vraie date
            out[7] = y;
            out[8] = (fd >> 5) & 15;
            out[9] = fd & 31;
            out[10] = ft >> 11;
            out[11] = (ft >> 5) & 63;
        }
    }
    auto readAt = [&f](uint32_t pos, void *buf, uint32_t n) -> int { return f.seekSet(pos) ? f.read(buf, n) : -1; };
    vocdec::WavInfo w;
    vocmus::Fmt mf = vocmus::fmtOfName(name);
    if (mf != vocmus::F_NONE) {
        // musique compressee : out[1] = 0x1000 + format (1 MP3, 2 AAC, 3 FLAC, 4 Opus), out[2] voies, out[3] Hz,
        // out[4] debit en kbit/s, out[6] duree. Illisible : out[0] = 0 et out[2] = la raison (2 Vorbis, 3 M4A, 1/4 autre).
        vocmus::Probe *mp = (vocmus::Probe *)heap_caps_malloc(sizeof(vocmus::Probe), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        out[1] = 0x1000 + (int)mf;
        if (mp) {
            auto rd = [](void *c, uint32_t pos, void *buf, uint32_t n) -> int {
                FsFile *ff = (FsFile *)c;
                return ff->seekSet(pos) ? ff->read(buf, n) : -1;
            };
            vocmus::Why why = vocmus::probe(mf, rd, &f, sz, *mp);
            if (why == vocmus::WHY_OK) {
                out[0] = 1;
                out[2] = mp->chans;
                out[3] = (int)mp->rate;
                out[4] = (int)((mp->bitrate + 500) / 1000);
                out[6] = (int)mp->totalMs;
            } else {
                out[2] = (int)why;
            }
            heap_caps_free(mp);
        }
        f.close();
        return true;
    }
    if (vocdec::parseC2(readAt, sz, w) || vocdec::parseWav(readAt, sz, w)) {
        out[0] = 1;
        out[1] = w.fmt;
        out[2] = w.channels;
        out[3] = (int)w.rate;
        out[4] = w.fmt == vocdec::FMT_C2 ? vocdec::kC2[w.c2mode].bitrate : w.bits; // Codec2 : bit/s
        out[6] = w.rate ? (int)((uint64_t)w.totalFrames * 1000 / w.rate) : 0;
    } else {
        // pas lisible par T-voc : on donne au moins le code de format de l'en-tete, s'il y en a un
        uint8_t h[24];
        if (f.seekSet(0) && f.read(h, 24) == 24 && !memcmp(h, "RIFF", 4) && !memcmp(h + 8, "WAVEfmt ", 8))
            out[1] = h[20] | h[21] << 8;
    }
    f.close();
    return true;
}

// Micro : 0 = A, 1 = B, 2 = A+B (mode < 0 : on lit seulement). Prend effet au prochain enregistrement.
extern "C" int tdeck_voc_mic(int mode)
{
    if (mode >= 0)
        s_micMode = mode > 2 ? 2 : mode;
    return s_micMode;
}

// Volume de lecture 1..5 (step <= 0 : on lit seulement). Immediat, meme pendant la lecture.
extern "C" int tdeck_voc_volume(int step)
{
    if (step >= 1) {
        s_volStep = step > 5 ? 5 : step;
        if (s_audioOn && audioThread)
            audioThread->setGain(kVol[s_volStep - 1]);
    }
    return s_volStep;
}

// Fermeture de l'app (appelee par tdeck_lua_app_stop) : arrete tout et rend la memoire des que la
// tache micro et le son sont reellement finis (tdeck_voc_service s'en charge).
extern "C" void tdeck_voc_close(void)
{
    listFree();
    switch (s_state) {
    case V_REC: // enregistrement en cours : on le jette (la tache micro s'arrete, la memoire suit)
        s_discard = true;
        s_taskStop = true;
        if (s_file)
            s_file.close();
        SDFs.remove(s_path);
        break;
    case V_SAVE: // fin d'ecriture interrompue : fichier incomplet
        if (s_file)
            s_file.close();
        SDFs.remove(s_path);
        releaseBuf();
        s_state = V_IDLE;
        break;
    case V_LOAD:
        closePlayFile();
        s_src.open_ = false;
        releaseBuf();
        s_state = V_IDLE;
        break;
    case V_PAUSE:
        closePlayFile();
        s_src.open_ = false;
        releaseBuf();
        s_state = V_IDLE;
        break;
    case V_CONV: // la tache Codec2 s'arrete ; la boucle principale rend la memoire ensuite
        s_cv.abort = true;
        s_c2.quit = true;
        if (s_file)
            s_file.close();
        if (s_cv.out) {
            s_cv.out.close();
            SDFs.remove(s_cv.dst);
        }
        break;
    case V_PLAY: // le son s'arrete dans la boucle principale ; l'anneau est libere ensuite
        s_seekReq = false;
        s_pauseReq = false;
        closePlayFile();
        s_eof = true;
        s_stopReq = true;
        break;
    default:
        if (s_file)
            s_file.close();
        break;
    }
    s_closeReq = true;
}

// Boucle principale (TDECK_LOOP_STEP "voc") : demarre / arrete le son et libere la memoire, dans le
// meme contexte que AudioThread (pas de course avec son runOnce()).
extern "C" void tdeck_voc_service(void)
{
    // Ici on ne touche ni a la SD ni a l'anneau (la tache UI les utilise en meme temps) : on demarre /
    // arrete le son et on le signale par s_playEnded ; voc.poll() range ensuite. Seule exception : apres
    // la fermeture de l'app (s_closeReq), plus personne n'appelle voc.poll(), on libere donc la memoire ici.
    if (s_playReq) {
        if (s_closeReq || !audioThread) {
            s_playReq = false;
            if (!s_closeReq)
                s_err = E_AUDIO;
            s_playEnded = true;
        } else if (audioThread->wavPlaying()) { // un autre son (pop) est en cours : on attend un peu
            if (millis() - s_playReqAt > 1500) {
                s_playReq = false;
                s_err = E_AUDIO;
                s_playEnded = true;
            }
        } else {
            s_playReq = false;
            audioThread->setGain(kVol[s_volStep - 1]);
            s_pumpStop = false;
            s_pumpDone = false;
            s_pumpDoneAt = 0;
            bool started = audioThread->beginWavSrc(&s_src);
            if (started && xTaskCreatePinnedToCore(playTask, "vocplay", 4096, nullptr, 5, nullptr, 0) != pdPASS) {
                audioThread->stopWav();
                started = false;
            }
            if (started) {
                s_playStart = millis();
                s_audioOn = true;
            } else {
                audioThread->setGain(kDefaultGain);
                s_err = E_AUDIO;
                s_playEnded = true;
            }
        }
    }

    if (s_audioOn) {
        if (s_stopReq)
            s_pumpStop = true; // la tache s'arrete d'elle-meme ; on nettoie des qu'elle a fini
        bool finish = false;
        if (!audioThread)
            finish = s_pumpDone; // (ne devrait pas arriver)
        else if (s_pumpDone) {
            if (s_pumpDoneAt == 0)
                s_pumpDoneAt = millis();
            // fin naturelle : ~70 ms de son restent dans la memoire DMA, on ne coupe pas avant
            finish = s_pumpStop || millis() - s_pumpDoneAt > 150;
        }
        if (finish) {
            if (audioThread) {
                audioThread->stopWav();
                audioThread->setGain(kDefaultGain);
            }
            s_audioOn = false;
            s_stopReq = false;
            s_playEnded = true;
        }
    } else if (s_stopReq && s_state == V_PLAY && !s_playReq) { // arret demande avant le debut du son
        s_stopReq = false;
        s_playEnded = true;
    }

    if (s_closeReq && !s_c2.running)
        c2Reap();
    if (s_closeReq && !s_taskRunning && !s_audioOn && !s_playReq && !s_c2.running) {
        s_closeReq = false;
        s_stopReq = false;
        s_recDone = false;
        s_playEnded = false;
        s_src.open_ = false;
        releaseBuf();
        s_state = V_IDLE;
    }
}

#else // pas de micro ES7210 / pas d'I2S sur cette carte : l'API existe mais echoue proprement

extern "C" bool tdeck_voc_record(const char *) { return false; }
extern "C" bool tdeck_voc_play(const char *) { return false; }
extern "C" void tdeck_voc_stop(bool) {}
extern "C" int tdeck_voc_poll(int32_t *a, int32_t *b, int *level, int *err)
{
    if (a)
        *a = 0;
    if (b)
        *b = 0;
    if (level)
        *level = 0;
    if (err)
        *err = 3;
    return 0;
}
extern "C" int tdeck_voc_gain(int) { return 3; }
extern "C" int tdeck_voc_mic(int) { return 0; }
extern "C" int tdeck_voc_rate(int, int *hz, int *maxSec)
{
    if (hz)
        *hz = 16000;
    if (maxSec)
        *maxSec = 0;
    return 1;
}
extern "C" bool tdeck_voc_info(const char *, int *, int *) { return false; }
extern "C" bool tdeck_voc_convert(const char *, const char *, int, bool) { return false; }
extern "C" bool tdeck_voc_dir(char *, int) { return false; }
extern "C" int tdeck_voc_list(const char *, char *, int, int, int, int *total)
{
    if (total)
        *total = 0;
    return -1;
}
extern "C" bool tdeck_voc_details(const char *, int out[12])
{
    for (int k = 0; k < 12; k++)
        out[k] = 0;
    return false;
}
extern "C" bool tdeck_voc_seek(int32_t) { return false; }
extern "C" bool tdeck_voc_section(int32_t, int32_t) { return false; }
extern "C" bool tdeck_voc_pause(void) { return false; }
extern "C" bool tdeck_voc_resume(void) { return false; }
extern "C" void tdeck_voc_levels(int out[8])
{
    for (int k = 0; k < 8; k++)
        out[k] = 0;
}
extern "C" int tdeck_voc_bits(void) { return 0; }
extern "C" int tdeck_voc_chans(void) { return 0; }
extern "C" void tdeck_voc_slots(int out[4])
{
    for (int c = 0; c < 4; c++)
        out[c] = -1;
}
extern "C" int tdeck_voc_bias(int) { return 7; }
extern "C" int tdeck_voc_clock(int) { return 0; }
extern "C" int tdeck_voc_analog(int) { return 0; }
extern "C" int tdeck_voc_volume(int) { return 3; }
extern "C" void tdeck_voc_close(void) {}
extern "C" void tdeck_voc_service(void) {}

#endif
