// -----------------------------------------------------------------------------
// TDeckPix - pont radio pour l'app Lua T-Pix (photos en LoRa), cote firmware.
//
// POURQUOI CE FICHIER : le moteur Lua (TDeckLua.cpp) n'expose aucune API radio aux apps.
// T-Pix a besoin d'envoyer / recevoir de petits paquets binaires vers un noeud precis. Ce
// fichier fournit exactement ca et rien d'autre : une file d'envoi, une file de reception,
// et l'etat du duty cycle. Tout le protocole (fragmentation, accuses, reprise) vit dans
// apps/t-pix/main.lua.
//
// TRANSPORT : un module Meshtastic sur le port PRIVATE_APP (256), message unicast vers un noeud.
//   - Si les deux noeuds ont echange leurs cles publiques, Router::send chiffre en PKC
//     (de bout en bout, +12 octets) : une photo n'est alors lisible que par le destinataire.
//   - hop_limit = 0 par defaut (liaison directe, rien n'est relaye) : une photo = ~1250 paquets
//     de 2 s, on ne veut pas que tout le maillage les rediffuse. Reglable par l'app.
//   - priorite BACKGROUND : un vrai message texte passe devant les paquets de photo.
//
// THREADING (meme schema que TDeckShareLocation / TDeckBeep) : Lua tourne sur la tache LVGL, qui
// ne doit jamais emettre. tdeck_pix_send() ne fait que poser le paquet dans une file ; c'est
// tdeck_pix_service(), appele par loop() sur le thread principal, qui le remet au routeur.
// La reception fait le chemin inverse (module -> file -> Lua). Les deux files sont des anneaux
// a un producteur / un consommateur, sans verrou.
//
// DUTY CYCLE : en EU_868 (10 %), Router::send REFUSE (et perd) les paquets quand l'heure
// glissante depasse la limite. Pour ne rien perdre, tdeck_pix_service() applique la meme regle
// AVANT de remettre un paquet et le garde en file tant que le budget manque. Il ne contourne
// rien : si l'utilisateur a active override_duty_cycle dans sa config, la regle suit sa config.
// -----------------------------------------------------------------------------
#include "configuration.h"
#include "airtime.h"
#include "mesh/MeshRadio.h" // getEffectiveDutyCycle()
#include "mesh/MeshService.h"
#include "mesh/NodeDB.h"
#include "mesh/Router.h"
#include "mesh/SinglePortModule.h"
#include "modules/NodeInfoModule.h"
#include <Arduino.h>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <esp_heap_caps.h>

namespace
{
// Charge utile maximale par paquet. Data (protobuf) ajoute ~8 octets, l'entete radio 16, la
// PKC 12 : 200 + 5 (entete T-Pix) + 8 + 16 + 12 = 241 octets sur l'air, sous la limite de 255.
constexpr int kMaxPayload = 231;
constexpr uint32_t kTxN = 8;  // paquets en attente d'emission
constexpr uint32_t kRxN = 16; // paquets recus en attente de lecture par Lua

struct TxSlot {
    uint32_t dest;
    uint8_t hops;
    uint8_t len;
    uint8_t data[kMaxPayload];
};
struct RxSlot {
    uint32_t from;
    int16_t rssi;
    int8_t snr;
    uint8_t len;
    uint8_t data[kMaxPayload];
};

// Alloues UNE fois dans la PSRAM (ne pas manger la RAM interne), jamais liberes : ~4 Ko au total,
// et ca evite toute course entre un free() et le thread mesh qui ecrirait encore dedans.
TxSlot *s_tx = nullptr;
RxSlot *s_rx = nullptr;
std::atomic<uint32_t> s_txHead{0}, s_txTail{0}; // head: Lua (producteur), tail: loop() (consommateur)
std::atomic<uint32_t> s_rxHead{0}, s_rxTail{0}; // head: module (producteur), tail: Lua (consommateur)
std::atomic<bool> s_open{false};
uint32_t s_nextTxAt = 0; // millis() avant lequel on ne remet pas de nouveau paquet au routeur
// MODE POLI : apres chaque paquet on laisse un silence de (s_gapMul / 3 x duree du paquet) en plus. 0 = rien, 1 = l'antenne
// est occupee au plus ~75 % du temps, 3 = ~50 %, 9 = ~25 %. Les autres noeuds du maillage ont ainsi des occasions regulieres
// de parler. Regle par l'app (pix.polite) UNIQUEMENT pendant qu'elle envoie un fichier ; remis a 0 a l'ouverture/fermeture.
volatile uint8_t s_gapMul = 0;
// Ce qui s'est reellement passe cote radio, pour que l'ecran puisse le dire (ecrits par le thread
// principal, lus par Lua ; de simples compteurs, une lecture un peu perimee ne gene pas).
volatile uint32_t s_sentCount = 0;    // paquets remis au routeur
volatile uint32_t s_refusedCount = 0; // paquets jetes parce que le routeur les aurait refuses
std::atomic<uint32_t> s_keyReq{0};    // noeud dont on demande les infos (cle publique), traite par la boucle principale
volatile int s_lastErr = 0;           // 0 = rien ; 1 = pas de cle publique pour le destinataire

// Vrai si Router::send chiffrera ce message en PKC (message prive vers un seul noeud). Dans ce cas il
// REFUSE de partir sans la cle publique du destinataire ("refusing to send legacy DM").
bool pkcWouldApply()
{
    return config.security.private_key.size == 32 && !owner.is_licensed;
}

// ⛔ NE JAMAIS APPELER getPacketTime() DEPUIS LA TACHE LVGL (c'etait le gel de T-Pix au lancement).
// getPacketTime() -> SX126x::getTimeOnAir() lit le type de paquet DANS LA PUCE RADIO, par le bus SPI,
// donc prend spiLock. Or la tache "tft" tient deja spiLock pendant TOUT son passage (LVGL + Lua) :
// le verrou n'est pas recursif, la tache s'attend elle-meme pour toujours, le watchdog redemarre
// l'appareil 90 s plus tard (diaglog : "FROZE (task) stalled_in=ui(tft) spilock=[tft 90s ...]").
// Donc : la boucle principale (qui ne tient pas spiLock) calcule une table "longueur -> ms" et le
// cote Lua / ecran ne fait que la lire.
uint32_t s_airCache[kMaxPayload + 1]; // ms sur l'air par longueur de charge utile T-Pix ; 0 = pas encore calcule
uint32_t s_airStamp = 0;              // millis() du dernier calcul ; 0 = a refaire (mis a 0 a l'ouverture)

// THREAD PRINCIPAL UNIQUEMENT : interroge la radio.
uint32_t airtimeMsFromRadio(int payloadLen)
{
    // Pire cas : entete radio 16 + enveloppe Data 8 + PKC 12.
    const uint32_t total = (uint32_t)payloadLen + 8 + 16 + 12;
    if (router && router->getRadioIface())
        return router->getRadioIface()->getPacketTime(total);
    return 2200; // repli : ~LongFast, paquet presque plein
}

void refreshAirCache()
{
    for (int l = 1; l <= kMaxPayload; l++)
        s_airCache[l] = airtimeMsFromRadio(l);
    s_airStamp = millis() | 1;
}

// SANS DANGER depuis n'importe quelle tache : ne lit que la table.
uint32_t airtimeMsForPayload(int payloadLen)
{
    if (payloadLen < 1)
        payloadLen = 1;
    if (payloadLen > kMaxPayload)
        payloadLen = kMaxPayload;
    const uint32_t v = s_airCache[payloadLen];
    return v ? v : 600u + (uint32_t)payloadLen * 6u; // estimation grossiere, le temps que la boucle remplisse la table
}

// Meme regle que Router::send (duty cycle sur l'heure glissante) + politesse sur l'occupation du
// canal. Renvoie true si on peut emettre un paquet de `ms` millisecondes maintenant ; sinon met
// dans *waitS une estimation (en secondes) de l'attente.
bool txBudgetOk(uint32_t ms, uint32_t *waitS)
{
    if (waitS)
        *waitS = 0;
    if (!airTime)
        return true;
    // PAS de test "canal occupe a plus de 25 %" (isTxAllowedChannelUtil) : cette utilisation du canal
    // compte AUSSI nos propres emissions, sur une minute glissante. Un transfert qui emet en continu la
    // depasse donc tout seul, et retenait l'emetteur apres ~7 paquets ET les accuses du recepteur pendant
    // des dizaines de secondes (d'ou les "No answer, asking again"). Router::send ne l'applique pas
    // non plus : seule la limite legale (duty cycle) est controlee ici.
    const float duty = getEffectiveDutyCycle();
    if (!config.lora.override_duty_cycle && duty < 100.0f) {
        const float used = airTime->utilizationTXPercent();
        const float after = used + ms / 36000.0f; // ms / 3 600 000 ms * 100 %
        if (after > duty) {
            if (waitS)
                *waitS = (uint32_t)airTime->getSilentMinutes(after, duty) * 60u + 5u;
            return false;
        }
    }
    return true;
}

class TDeckPixModule : public SinglePortModule
{
  public:
    TDeckPixModule() : SinglePortModule("TDeckPix", meshtastic_PortNum_PRIVATE_APP) {}

    bool sendNow(uint32_t dest, const uint8_t *data, size_t len, uint8_t hops)
    {
        if (pkcWouldApply() && nodeDB) {
            meshtastic_NodeInfoLite_public_key_t key = {0, {0}};
            if (!nodeDB->copyPublicKey(dest, key)) {
                s_refusedCount = s_refusedCount + 1; // le routeur l'aurait jete sans rien dire a l'app
                s_lastErr = 1;
                return false;
            }
        }
        meshtastic_MeshPacket *p = allocDataPacket();
        if (!p)
            return false;
        p->to = dest;
        p->decoded.want_response = false;
        p->want_ack = false; // la fiabilite est geree par T-Pix (accuses selectifs), pas par le routeur
        p->hop_limit = hops;
        p->priority = meshtastic_MeshPacket_Priority_BACKGROUND;
        p->decoded.payload.size = len; // comme RangeTestModule : on precise le nombre d'octets valides
        memcpy(p->decoded.payload.bytes, data, len);
        service->sendToMesh(p);
        s_sentCount = s_sentCount + 1;
        return true;
    }

  protected:
    ProcessMessage handleReceived(const meshtastic_MeshPacket &mp) override
    {
        if (!s_open.load(std::memory_order_acquire) || !s_rx || !nodeDB)
            return ProcessMessage::CONTINUE;
        if (isFromUs(&mp) || mp.to != nodeDB->getNodeNum()) // uniquement ce qui nous est adresse
            return ProcessMessage::CONTINUE;
        const size_t n = mp.decoded.payload.size;
        if (n == 0 || n > (size_t)kMaxPayload)
            return ProcessMessage::CONTINUE;

        const uint32_t head = s_rxHead.load(std::memory_order_relaxed);
        const uint32_t tail = s_rxTail.load(std::memory_order_acquire);
        if (head - tail >= kRxN) // file pleine : on perd le paquet, le protocole le redemandera
            return ProcessMessage::STOP;
        RxSlot &s = s_rx[head % kRxN];
        s.from = getFrom(&mp);
        s.rssi = (int16_t)mp.rx_rssi;
        s.snr = (int8_t)mp.rx_snr;
        s.len = (uint8_t)n;
        memcpy(s.data, mp.decoded.payload.bytes, n);
        s_rxHead.store(head + 1, std::memory_order_release);
        return ProcessMessage::STOP; // c'est pour nous, personne d'autre n'a rien a en faire
    }
};

TDeckPixModule *s_module = nullptr;
} // namespace

// Appele UNE fois depuis setupModules() (src/modules/Modules.cpp).
extern "C" void tdeck_pix_module_init(void)
{
    if (!s_module)
        s_module = new TDeckPixModule();
}

// ---- cote Lua (tache LVGL) --------------------------------------------------------------------

// Mode test : ignorer la limite d'emission legale (duty cycle). C'est le reglage officiel
// config.lora.override_duty_cycle, que Router::send ET txBudgetOk() respectent deja. On ne le change
// qu'en memoire, et on remet la valeur d'origine a la fermeture de l'app ; au redemarrage c'est de toute
// facon la valeur enregistree qui revient (tant qu'une autre sauvegarde de la config n'a pas eu lieu).
static bool s_ovrActive = false, s_ovrOrig = false;
extern "C" void tdeck_pix_set_duty_override(bool on)
{
    if (on) {
        if (!s_ovrActive) {
            s_ovrOrig = config.lora.override_duty_cycle;
            s_ovrActive = true;
        }
        config.lora.override_duty_cycle = true;
    } else if (s_ovrActive) {
        config.lora.override_duty_cycle = s_ovrOrig;
        s_ovrActive = false;
    }
}
extern "C" bool tdeck_pix_duty_override(void)
{
    return config.lora.override_duty_cycle;
}

// Mode poli : mul = 0 (aucun), 1 (~75 % de l'air au plus), 3 (~50 %) ou 9 (~25 %). Voir s_gapMul.
extern "C" void tdeck_pix_set_polite(int mul)
{
    if (mul < 0)
        mul = 0;
    if (mul > 9)
        mul = 9;
    s_gapMul = (uint8_t)mul;
}
extern "C" int tdeck_pix_polite(void)
{
    return s_gapMul;
}

extern "C" bool tdeck_pix_open(void)
{
    if (!s_module)
        return false;
    if (!s_tx)
        s_tx = (TxSlot *)heap_caps_calloc(kTxN, sizeof(TxSlot), MALLOC_CAP_SPIRAM);
    if (!s_rx)
        s_rx = (RxSlot *)heap_caps_calloc(kRxN, sizeof(RxSlot), MALLOC_CAP_SPIRAM);
    if (!s_tx || !s_rx)
        return false;
    s_txTail.store(s_txHead.load());
    s_rxTail.store(s_rxHead.load());
    s_nextTxAt = 0;
    s_gapMul = 0;
    s_sentCount = 0;
    s_refusedCount = 0;
    s_lastErr = 0;
    s_airStamp = 0; // la boucle principale (tdeck_pix_service) recalcule la table des durees
    s_open.store(true, std::memory_order_release);
    return true;
}

extern "C" void tdeck_pix_close(void)
{
    tdeck_pix_set_duty_override(false); // le mode "test" ne survit pas a la fermeture de l'app
    s_gapMul = 0;                       // ni le mode poli
    s_open.store(false, std::memory_order_release); // tdeck_pix_service() videra la file d'envoi
}

// Vrai tant que T-Pix est ouvert (lu par RadioInterface::getTxDelayMsec, sur le thread radio).
extern "C" bool tdeck_pix_is_open(void)
{
    return s_open.load(std::memory_order_relaxed);
}

extern "C" uint32_t tdeck_pix_my_num(void)
{
    return nodeDB ? nodeDB->getNodeNum() : 0;
}

// Pose un paquet dans la file d'envoi. false = file pleine (reessayer au tick suivant) ou refus.
extern "C" bool tdeck_pix_send(uint32_t dest, const uint8_t *data, int len, int hops)
{
    if (!s_open.load(std::memory_order_acquire) || !data || len <= 0 || len > kMaxPayload)
        return false;
    if (dest == 0 || dest == NODENUM_BROADCAST) // jamais de diffusion : c'est une photo
        return false;
    const uint32_t head = s_txHead.load(std::memory_order_relaxed);
    const uint32_t tail = s_txTail.load(std::memory_order_acquire);
    if (head - tail >= kTxN)
        return false;
    TxSlot &s = s_tx[head % kTxN];
    s.dest = dest;
    s.hops = (uint8_t)(hops < 0 ? 0 : (hops > 3 ? 3 : hops));
    s.len = (uint8_t)len;
    memcpy(s.data, data, (size_t)len);
    s_txHead.store(head + 1, std::memory_order_release);
    return true;
}

// Depile un paquet recu. false = rien a lire.
extern "C" bool tdeck_pix_recv(uint32_t *from, uint8_t *buf, int cap, int *len, int *rssi, int *snr)
{
    if (!s_open.load(std::memory_order_acquire) || !s_rx)
        return false;
    const uint32_t tail = s_rxTail.load(std::memory_order_relaxed);
    const uint32_t head = s_rxHead.load(std::memory_order_acquire);
    if (tail == head)
        return false;
    const RxSlot &s = s_rx[tail % kRxN];
    const int n = s.len < cap ? s.len : cap;
    memcpy(buf, s.data, (size_t)n);
    *from = s.from;
    *len = n;
    *rssi = s.rssi;
    *snr = s.snr;
    s_rxTail.store(tail + 1, std::memory_order_release);
    return true;
}

// Duree sur l'air (ms) d'un paquet portant `payloadLen` octets de charge utile T-Pix.
extern "C" uint32_t tdeck_pix_airtime_ms(int payloadLen)
{
    if (payloadLen < 1)
        payloadLen = 1;
    if (payloadLen > kMaxPayload)
        payloadLen = kMaxPayload;
    return airtimeMsForPayload(payloadLen);
}

// Etat pour l'ecran : taux d'emission sur l'heure glissante, limite, attente estimee avant le
// prochain gros paquet, paquets en attente, et "radio au repos" (file vide ET dernier paquet parti).
extern "C" void tdeck_pix_tx_state(float *usedPct, float *limitPct, uint32_t *waitS, uint32_t *pending, bool *idle)
{
    const float duty = getEffectiveDutyCycle();
    *limitPct = (config.lora.override_duty_cycle || duty >= 100.0f) ? 100.0f : duty;
    *usedPct = airTime ? airTime->utilizationTXPercent() : 0.0f;
    uint32_t w = 0;
    txBudgetOk(airtimeMsForPayload(205), &w);
    const uint32_t head = s_txHead.load(std::memory_order_acquire);
    const uint32_t tail = s_txTail.load(std::memory_order_acquire);
    *pending = head - tail;
    const uint32_t now = millis();
    const bool pacing = (int32_t)(now - s_nextTxAt) < 0;
    // En mode poli le silence entre paquets (jusqu'a 3 x la duree du paquet) n'est PAS une pause du duty cycle : l'ecran
    // ne doit pas l'annoncer comme telle.
    if (pacing && w == 0 && s_gapMul == 0)
        w = (s_nextTxAt - now + 999) / 1000;
    *waitS = w;
    *idle = (head == tail) && !pacing;
}

// Compteurs : paquets remis au routeur, paquets refuses, derniere erreur (0 aucune, 1 pas de cle publique).
extern "C" void tdeck_pix_stats(uint32_t *sent, uint32_t *refused, int *lastErr)
{
    *sent = s_sentCount;
    *refused = s_refusedCount;
    *lastErr = s_lastErr;
}

// Vrai si on peut envoyer un message prive a ce noeud (sa cle publique est connue, ou le chiffrement
// par cle publique n'est pas utilise). Appelee par l'ecran de choix du destinataire.
extern "C" bool tdeck_pix_has_key(uint32_t num)
{
    if (!nodeDB || !pkcWouldApply())
        return true;
    meshtastic_NodeInfoLite_public_key_t key = {0, {0}};
    return nodeDB->copyPublicKey(num, key);
}

// Etat du noeud dans la base locale, pour diagnostiquer : known = la base le connait, keySize = taille
// de sa cle publique (32 = ok, 0 = jamais recue), hasKey = copyPublicKey (base + stockage tiede).
extern "C" void tdeck_pix_key_state(uint32_t num, bool *known, int *keySize, bool *hasKey)
{
    *known = false;
    *keySize = 0;
    *hasKey = false;
    if (!nodeDB)
        return;
    const meshtastic_NodeInfoLite *info = nodeDB->getMeshNode(num);
    if (info) {
        *known = true;
        *keySize = (int)info->public_key.size;
    }
    meshtastic_NodeInfoLite_public_key_t key = {0, {0}};
    *hasKey = nodeDB->copyPublicKey(num, key);
}

// Demande a un noeud de renvoyer ses infos (dont sa cle publique) : on lui envoie les notres en
// demandant une reponse. Execute plus tard par la boucle principale (jamais sur le thread ecran).
extern "C" void tdeck_pix_request_key(uint32_t num)
{
    if (num != 0 && num != NODENUM_BROADCAST)
        s_keyReq.store(num, std::memory_order_release);
}

// ---- boucle principale (thread mesh) ------------------------------------------------------------

extern "C" void tdeck_pix_service(void)
{
    if (!s_module || !s_tx)
        return;
    if (!s_open.load(std::memory_order_acquire)) {
        // L'app est fermee : on jette ce qui restait, rien ne doit partir "tout seul" plus tard.
        s_txTail.store(s_txHead.load(std::memory_order_acquire), std::memory_order_release);
        return;
    }
    // Table des durees sur l'air (voir airtimeMsFromRadio) : a l'ouverture, puis toutes les 30 s
    // (le preset ou la region ont pu changer). ~230 petites lectures de la puce, une fois.
    if (!s_airStamp || (int32_t)(millis() - s_airStamp) > 30000)
        refreshAirCache();
    // Demande de cle publique : on envoie nos infos a ce noeud en demandant les siennes en retour.
    // NODEINFO n'est jamais chiffre en PKC, donc ca part meme sans cle.
    const uint32_t keyReq = s_keyReq.exchange(0, std::memory_order_acq_rel);
    if (keyReq && nodeInfoModule)
        nodeInfoModule->sendOurNodeInfo(keyReq, true, 0, true);
    const uint32_t tail = s_txTail.load(std::memory_order_relaxed);
    const uint32_t head = s_txHead.load(std::memory_order_acquire);
    if (tail == head)
        return;
    const uint32_t now = millis();
    if ((int32_t)(now - s_nextTxAt) < 0)
        return; // le paquet precedent occupe encore l'antenne

    const TxSlot &s = s_tx[tail % kTxN];
    const uint32_t ms = airtimeMsForPayload(s.len);
    if (!txBudgetOk(ms, nullptr))
        return; // on garde le paquet en file : il partira des que le budget le permet

    const bool sent = s_module->sendNow(s.dest, s.data, s.len, s.hops);
    if (sent)
        s_nextTxAt = now + ms + 150 + ms * s_gapMul / 3; // duree sur l'air + petite marge CSMA + silence du mode poli
    s_txTail.store(tail + 1, std::memory_order_release); // refuse ou parti : dans les deux cas il quitte la file
}
