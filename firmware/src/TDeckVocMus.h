// TDeckVocMus.h -- T-Music (19/11/2026) : MP3, AAC (ADTS), FLAC et Ogg Opus pour le moteur audio de T-voc.
//
// Interface seule (aucune dependance lourde) : le code est dans TDeckVocMus.cpp, inclus a part pour que les
// en-tetes des decodeurs (helix, libFLAC, libopus) ne se melangent pas a ceux de TDeckVoc.cpp.
//
// Principe : TDeckVoc.cpp lit le fichier sur la SD (tache UI, voc.poll()) et pose les octets COMPRESSES dans un
// petit anneau (feedSpace / feedDone) ; une tache de decodage (coeur 0) les decode et ecrit le PCM 16 bits MONO
// dans l'anneau PCM de TDeckVoc.cpp, precede d'un en-tete WAV : tout le reste (lecture, pause, vumetre FFT,
// fin de morceau) est le chemin deja utilise pour les WAV.
#pragma once
#include <stdint.h>

namespace vocmus
{
enum Fmt : uint8_t { F_NONE = 0, F_MP3 = 1, F_AAC = 2, F_FLAC = 3, F_OPUS = 4 };
// Pourquoi probe() a refuse un fichier
enum Why : uint8_t { WHY_OK = 0, WHY_UNREADABLE = 1, WHY_VORBIS = 2, WHY_MP4 = 3, WHY_OTHER = 4 };

constexpr int kSeekPts = 256; // points de la table de recherche FLAC gardes

struct Probe {
    Fmt fmt = F_NONE;
    uint8_t chans = 2;
    uint8_t bits = 16;      // FLAC : bits par echantillon
    uint32_t rate = 44100;  // Hz du fichier
    uint32_t totalMs = 0;   // 0 = inconnue
    uint32_t fileSize = 0;
    uint32_t dataStart = 0; // premier octet de son (apres les etiquettes ID3)
    uint32_t dataEnd = 0;   // fin du son (avant une etiquette ID3v1)
    uint32_t bitrate = 0;   // bit/s (moyen)
    bool hasToc = false;    // MP3 : table Xing
    uint8_t toc[100];
    uint32_t avgFrame = 0;  // AAC : octets par trame (moyenne)
    uint16_t preSkip = 0;   // Opus
    uint32_t hdrEnd = 0;    // Opus : fin des pages d'en-tete
    uint16_t nSeek = 0;     // FLAC : table de recherche
    uint32_t seekSample[kSeekPts];
    uint32_t seekOff[kSeekPts];
};

// Format d'apres l'extension du nom (.mp3 .aac .flac .ogg .oga .opus), F_NONE sinon.
Fmt fmtOfName(const char *name);

// Lecture du fichier : rend le nombre d'octets lus a pos, ou -1.
typedef int (*ReadAt)(void *ctx, uint32_t pos, void *buf, uint32_t n);

// Analyse le fichier (en-tete, duree, table de recherche). WHY_OK : p est rempli.
Why probe(Fmt f, ReadAt rd, void *ctx, uint32_t fileSize, Probe &p);

// Octet du fichier ou reprendre le decodage pour jouer a partir de ms ; *landedMs = l'instant ou l'on
// arrive vraiment (ms si la recherche est approximative).
uint32_t seekByte(const Probe &p, uint32_t ms, uint32_t *landedMs);
// Octet ou commencer pour jouer depuis le debut.
uint32_t firstByte(const Probe &p);

// Ou la tache de decodage depose son PCM (l'anneau de TDeckVoc.cpp).
struct Sink {
    uint8_t *pcm;           // l'anneau PCM
    uint32_t cap;           // sa taille
    volatile uint32_t *wr;  // compteurs d'octets produits / consommes (libres de deborder, modulo 2^32)
    volatile uint32_t *rd;
    volatile bool *eof;     // mis a vrai quand tout est produit
    uint8_t *hdr;           // 44 octets : l'en-tete WAV ecrit au debut de l'anneau (pour le reecrire apres une pause)
};

// Demarre le decodage a partir de l'octet firstByte du fichier (le fichier est lu par l'appelant, qui alimente
// l'anneau par feedSpace / feedDone). trimMs : son a jeter au debut (apres un saut : Opus a besoin de
// quelques dizaines de ms pour se "chauffer"). false : memoire.
bool start(const Probe &p, const Sink &s, uint32_t firstByte, uint32_t trimMs);

// Place libre (contigue) dans l'anneau compresse ; NULL si rien ne tourne ou plein.
uint8_t *feedSpace(uint32_t *room);
// n octets ont ete ecrits dans feedSpace() ; eof = la fin du fichier est atteinte.
void feedDone(uint32_t n, bool eof);

// Pause : fige (on = true) ou relance (on = false) la production de PCM. En figeant, attend (au plus ~100 ms)
// que la tache soit vraiment arretee dans son attente : l'appelant peut alors remanier l'anneau PCM.
void hold(bool on);

// Arrete la tache et rend la memoire (bloque quelques ms au plus).
void stop();
bool active();       // une tache de decodage existe
bool failed();       // le decodage n'a rien produit (decodeur inutilisable / fichier illisible)
uint32_t outRate();  // frequence reellement ecrite dans l'en-tete WAV (0 tant qu'elle n'est pas connue)
} // namespace vocmus
