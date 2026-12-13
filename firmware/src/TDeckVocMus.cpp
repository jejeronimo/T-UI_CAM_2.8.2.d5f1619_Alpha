// -----------------------------------------------------------------------------
// TDeckVocMus -- T-Music (19/11/2026) : decodeurs MP3, AAC (ADTS), FLAC et Ogg Opus pour le moteur audio de T-voc.
//
// Voir TDeckVocMus.h. Ce fichier ne touche JAMAIS la SD (elle est partagee avec l'ecran et la radio : seule la
// tache UI y accede, dans voc.poll()). Il recoit les octets compresses par feedSpace() / feedDone(), les decode
// dans une tache a part (coeur 0, grosse pile : libopus et libFLAC en demandent) et ecrit du PCM 16 bits MONO,
// precede d'un en-tete WAV, dans l'anneau PCM de TDeckVoc.cpp. A partir de la, c'est le chemin des WAV :
// AudioGeneratorWAV -> I2S -> MAX98357A.
//
// Decodeurs (tous deja compiles dans la bibliotheque ESP8266Audio du firmware, rien a ajouter dans lib_deps) :
//   MP3   libhelix-mp3 (MPEG 1 / 2 / 2.5, couche III)      -- l'appel direct, pas AudioGeneratorMP3 (libmad) : plus
//                                                              leger, et AudioGeneratorMP3a lit mal les MP3 mono
//   AAC   libhelix-aac, flux ADTS (.aac)                    -- PAS les .m4a (conteneur MP4)
//   FLAC  libFLAC (flux), 8 a 32 bits                       -- 24 bits ramenes a 16 ; au-dela de 96 kHz : 1 echantillon sur N
//   Opus  libopus (virgule fixe) + pages Ogg lues ici        -- Ogg Opus uniquement ; Ogg Vorbis n'existe pas dans le firmware
// -----------------------------------------------------------------------------
#include "TDeckVocMus.h"
#include "configuration.h"
#include "main.h"

#if defined(HAS_I2S) && defined(ES7210_MCLK)

#include <Arduino.h>
#include <esp_heap_caps.h>
#include <new>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#if __has_include(<esp_idf_version.h>)
#include <esp_idf_version.h>
#if ESP_IDF_VERSION >= ESP_IDF_VERSION_VAL(5, 1, 0)
#include <freertos/idf_additions.h> // xTaskCreatePinnedToCoreWithCaps : pile en PSRAM
#define MUS_STACK_CAPS 1
#endif
#endif
#ifndef MUS_STACK_CAPS
#define MUS_STACK_CAPS 0
#endif
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

#include "libhelix-aac/aacdec.h"
#include "libhelix-mp3/mp3dec.h"
extern "C" {
#include "libflac/FLAC/stream_decoder.h"
}
#include "libopus/opus.h"

namespace vocmus
{
namespace
{
constexpr uint32_t kCin = 96 * 1024;      // anneau compresse
constexpr uint32_t kStack = 32 * 1024;    // pile de la tache de decodage
constexpr uint32_t kLb = 512;             // echantillons mono groupes avant d'aller dans l'anneau PCM
constexpr uint32_t kPkt = 8192;           // Opus : paquet maxi
constexpr uint32_t kHdr = 44;

void *psAlloc(size_t n)
{
    void *p = heap_caps_malloc(n, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    return p ? p : heap_caps_malloc(n, MALLOC_CAP_8BIT);
}

inline uint32_t be32(const uint8_t *p) { return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3]; }
inline uint32_t le32(const uint8_t *p) { return ((uint32_t)p[3] << 24) | ((uint32_t)p[2] << 16) | ((uint32_t)p[1] << 8) | p[0]; }
inline uint16_t le16(const uint8_t *p) { return (uint16_t)(p[0] | (p[1] << 8)); }
inline void put32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)(v >> 16);
    p[3] = (uint8_t)(v >> 24);
}
inline void put16(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
}

// ---- etat de la tache de decodage (alloue au demarrage, en PSRAM) ---------------------------------
struct G {
    Probe p;
    Sink s;
    uint8_t *cb = nullptr; // anneau compresse
    uint32_t cap = 0;
    volatile uint32_t cw = 0, cr = 0; // compteurs d'octets (UI produit, tache consomme)
    volatile bool cEof = false;
    volatile bool quit = false, hold = false, heldAck = false;
    volatile bool running = false, failed = false;
    bool produced = false;
    uint32_t startByte = 0, trimMs = 0;
    uint32_t rate = 0, decim = 1;
    volatile uint32_t outRate = 0;
    bool hdrDone = false;
    uint32_t trimLeft = 0, decCnt = 0, flushes = 0;
    TaskHandle_t task = nullptr;
    bool caps = false;
    uint32_t lbN = 0;
    int16_t lb[kLb];
};
G *g = nullptr;

// ---- entree compressee ----------------------------------------------------------------------------
// Rend 1..n octets (ce qui est disponible), ou 0 : fin du fichier, arret, ou plus rien depuis 15 s.
uint32_t cinRead(uint8_t *dst, uint32_t n)
{
    uint32_t got = 0, t0 = millis();
    for (;;) {
        uint32_t used = g->cw - g->cr;
        if (used) {
            uint32_t off = g->cr % g->cap, k = n - got;
            if (k > used)
                k = used;
            if (k > g->cap - off)
                k = g->cap - off;
            memcpy(dst + got, g->cb + off, k);
            __sync_synchronize(); // copie finie avant de rendre la place
            g->cr = g->cr + k;
            got += k;
            if (got == n)
                return got;
            continue;
        }
        if (got)
            return got;
        if (g->cEof || g->quit)
            return 0;
        if (g->hold) {
            g->heldAck = true; // en pause et rien a decoder : on n'ecrit pas dans l'anneau PCM
            t0 = millis();     // (la pause peut durer : le delai de 15 s ne court pas)
        }
        if (millis() - t0 > 15000)
            return 0;
        vTaskDelay(1);
    }
}

// ---- sortie PCM -----------------------------------------------------------------------------------
// 64 octets restent toujours libres : au moment de la reprise apres une pause, TDeckVoc.cpp remet un en-tete WAV (44 octets)
// juste devant ce qui n'a pas ete joue, a la place de ce que le lecteur a deja pris.
inline uint32_t pcmFree()
{
    uint32_t used = *g->s.wr - *g->s.rd;
    return g->s.cap > used + 64 ? g->s.cap - used - 64 : 0;
}

void pcmPut(const uint8_t *src, uint32_t n)
{
    uint32_t cap = g->s.cap, off = *g->s.wr % cap, first = n < cap - off ? n : cap - off;
    memcpy(g->s.pcm + off, src, first);
    if (n > first)
        memcpy(g->s.pcm, src + first, n - first);
    __sync_synchronize(); // les donnees avant le compteur
    *g->s.wr = *g->s.wr + n;
}

// Attend n octets libres dans l'anneau PCM (le lecteur est plus lent que nous : c'est le cas normal).
// false : arret demande.
bool waitRoom(uint32_t n)
{
    while (!g->quit) {
        if (g->hold) {
            g->heldAck = true; // l'appelant peut remanier l'anneau PCM
            vTaskDelay(pdMS_TO_TICKS(5) ? pdMS_TO_TICKS(5) : 1);
            continue;
        }
        g->heldAck = false;
        if (pcmFree() >= n)
            return true;
        vTaskDelay(pdMS_TO_TICKS(5) ? pdMS_TO_TICKS(5) : 1);
    }
    return false;
}

void wavHeader(uint8_t *h, uint32_t rate)
{
    const uint32_t big = 0x7FFFFF00u; // taille inconnue d'avance : la fin se reconnait a la fin des donnees
    memcpy(h, "RIFF", 4);
    put32(h + 4, 36 + big);
    memcpy(h + 8, "WAVEfmt ", 8);
    put32(h + 16, 16);
    put16(h + 20, 1);
    put16(h + 22, 1);
    put32(h + 24, rate);
    put32(h + 28, rate * 2);
    put16(h + 32, 2);
    put16(h + 34, 16);
    memcpy(h + 36, "data", 4);
    put32(h + 40, big);
}

bool ensureHeader()
{
    if (g->hdrDone)
        return true;
    uint8_t h[kHdr];
    wavHeader(h, g->outRate ? g->outRate : 44100);
    memcpy(g->s.hdr, h, kHdr);
    if (!waitRoom(kHdr))
        return false;
    pcmPut(h, kHdr);
    g->hdrDone = true;
    return true;
}

bool flushLb()
{
    if (!ensureHeader())
        return false;
    const uint8_t *src = (const uint8_t *)g->lb;
    uint32_t bytes = g->lbN * 2;
    while (bytes) {
        if (!waitRoom(2))
            return false;
        uint32_t n = pcmFree();
        if (n > bytes)
            n = bytes;
        n &= ~1u;
        pcmPut(src, n);
        src += n;
        bytes -= n;
    }
    if (g->lbN)
        g->produced = true;
    g->lbN = 0;
    if ((++g->flushes & 3) == 0)
        vTaskDelay(1); // laisse la main au reste du coeur 0 (watchdog, WiFi...)
    return true;
}

// La frequence du morceau (le premier appel gagne). Au-dela de 96 kHz (limite du MAX98357A) : 1 sur N.
bool setRate(uint32_t hz)
{
    if (g->rate)
        return true;
    if (hz < 4000 || hz > 400000)
        return false;
    g->rate = hz;
    g->decim = hz > 96000 ? (hz + 95999) / 96000 : 1;
    g->outRate = hz / g->decim;
    g->trimLeft = (uint32_t)((uint64_t)g->trimMs * g->outRate / 1000);
    return true;
}

// n trames (1 ou 2 voies, entrelacees) -> mono. false : arret.
bool emit(const int16_t *pcm, uint32_t n, int nch)
{
    for (uint32_t i = 0; i < n; i++) {
        if (g->decim > 1 && (g->decCnt++ % g->decim))
            continue;
        if (g->trimLeft) {
            g->trimLeft--;
            continue;
        }
        int32_t v = nch == 1 ? pcm[i] : ((int32_t)pcm[2 * i] + (int32_t)pcm[2 * i + 1]) >> 1;
        g->lb[g->lbN++] = (int16_t)v;
        if (g->lbN == kLb && !flushLb())
            return false;
    }
    return !g->quit;
}

// ---- MP3 (helix) ----------------------------------------------------------------------------------
void runMp3()
{
    constexpr int kIn = 4096;
    HMP3Decoder dec = MP3InitDecoder();
    uint8_t *in = (uint8_t *)psAlloc(kIn);
    int16_t *out = (int16_t *)psAlloc(1152 * 2 * sizeof(int16_t));
    if (!dec || !in || !out) {
        if (dec)
            MP3FreeDecoder(dec);
        free(in);
        free(out);
        return;
    }
    int valid = 0;
    bool eof = false;
    while (!g->quit) {
        if (!eof && valid < 2048) {
            uint32_t n = cinRead(in + valid, kIn - valid);
            if (!n)
                eof = true;
            valid += (int)n;
        }
        if (valid < 4) {
            if (eof)
                break;
            continue;
        }
        int off = MP3FindSyncWord(in, valid);
        if (off < 0) { // pas de synchro : on garde le dernier octet (peut-etre la moitie d'un mot de synchro)
            in[0] = in[valid - 1];
            valid = 1;
            if (eof)
                break;
            continue;
        }
        if (off > 0) {
            memmove(in, in + off, valid - off);
            valid -= off;
        }
        if (valid < 1500 && !eof)
            continue; // une trame entiere d'abord
        unsigned char *p = in;
        int left = valid;
        int r = MP3Decode(dec, &p, &left, out, 0);
        if (r == 0) {
            MP3FrameInfo fi;
            MP3GetLastFrameInfo(dec, &fi);
            memmove(in, in + (valid - left), left);
            valid = left;
            if (fi.nChans >= 1 && fi.outputSamps > 0) {
                if (!setRate((uint32_t)fi.samprate) || !emit(out, (uint32_t)(fi.outputSamps / fi.nChans), fi.nChans))
                    break;
            }
        } else {
            in[0] = 0; // trame abimee (ou debut de fichier sans le "reservoir") : on saute ce mot de synchro
        }
    }
    MP3FreeDecoder(dec);
    free(in);
    free(out);
}

// ---- AAC ADTS (helix) -----------------------------------------------------------------------------
void runAac()
{
    constexpr int kIn = 4096;
    HAACDecoder dec = AACInitDecoder();
    uint8_t *in = (uint8_t *)psAlloc(kIn);
    int16_t *out = (int16_t *)psAlloc(2048 * 2 * sizeof(int16_t)); // SBR : 2048 echantillons par voie
    if (!dec || !in || !out) {
        if (dec)
            AACFreeDecoder(dec);
        free(in);
        free(out);
        return;
    }
    int valid = 0;
    bool eof = false;
    while (!g->quit) {
        if (!eof && valid < 2048) {
            uint32_t n = cinRead(in + valid, kIn - valid);
            if (!n)
                eof = true;
            valid += (int)n;
        }
        if (valid < 8) {
            if (eof)
                break;
            continue;
        }
        int off = AACFindSyncWord(in, valid);
        if (off < 0) {
            in[0] = in[valid - 1];
            valid = 1;
            if (eof)
                break;
            continue;
        }
        if (off > 0) {
            memmove(in, in + off, valid - off);
            valid -= off;
        }
        if (valid < 1600 && !eof)
            continue;
        unsigned char *p = in;
        int left = valid;
        int r = AACDecode(dec, &p, &left, out);
        if (r == 0) {
            AACFrameInfo fi;
            AACGetLastFrameInfo(dec, &fi);
            memmove(in, in + (valid - left), left);
            valid = left;
            if (fi.nChans >= 1 && fi.outputSamps > 0) {
                if (!setRate((uint32_t)fi.sampRateOut) || !emit(out, (uint32_t)(fi.outputSamps / fi.nChans), fi.nChans))
                    break;
            }
        } else {
            in[0] = 0;
        }
    }
    AACFreeDecoder(dec);
    free(in);
    free(out);
}

// ---- FLAC (libFLAC, en flux) ----------------------------------------------------------------------
FLAC__StreamDecoderReadStatus flacRead(const FLAC__StreamDecoder *, FLAC__byte buf[], size_t *bytes, void *)
{
    if (g->quit)
        return FLAC__STREAM_DECODER_READ_STATUS_ABORT;
    uint32_t n = cinRead(buf, (uint32_t)*bytes);
    *bytes = n;
    return n ? FLAC__STREAM_DECODER_READ_STATUS_CONTINUE : FLAC__STREAM_DECODER_READ_STATUS_END_OF_STREAM;
}

FLAC__StreamDecoderWriteStatus flacWrite(const FLAC__StreamDecoder *, const FLAC__Frame *fr, const FLAC__int32 *const buf[],
                                         void *)
{
    uint32_t n = fr->header.blocksize;
    int ch = (int)fr->header.channels, bps = (int)fr->header.bits_per_sample;
    if (!setRate(fr->header.sample_rate) || ch < 1 || !buf[0] || (ch > 1 && !buf[1]))
        return FLAC__STREAM_DECODER_WRITE_STATUS_ABORT;
    int16_t tmp[256 * 2];
    for (uint32_t i = 0; i < n;) {
        uint32_t k = n - i > 256 ? 256 : n - i;
        for (uint32_t j = 0; j < k; j++) {
            int32_t l = buf[0][i + j], r = ch > 1 ? buf[1][i + j] : l;
            if (bps > 16) {
                l >>= (bps - 16);
                r >>= (bps - 16);
            } else if (bps < 16) {
                l <<= (16 - bps);
                r <<= (16 - bps);
            }
            tmp[2 * j] = (int16_t)l;
            tmp[2 * j + 1] = (int16_t)r;
        }
        if (!emit(tmp, k, 2))
            return FLAC__STREAM_DECODER_WRITE_STATUS_ABORT;
        i += k;
    }
    return FLAC__STREAM_DECODER_WRITE_STATUS_CONTINUE;
}

void flacMeta(const FLAC__StreamDecoder *, const FLAC__StreamMetadata *, void *) {}
void flacErr(const FLAC__StreamDecoder *, FLAC__StreamDecoderErrorStatus, void *) {} // synchro perdue : libFLAC la retrouve seule

void runFlac()
{
    FLAC__StreamDecoder *d = FLAC__stream_decoder_new();
    if (!d)
        return;
    FLAC__stream_decoder_set_md5_checking(d, false);
    if (FLAC__stream_decoder_init_stream(d, flacRead, nullptr, nullptr, nullptr, nullptr, flacWrite, flacMeta, flacErr,
                                         nullptr) != FLAC__STREAM_DECODER_INIT_STATUS_OK) {
        FLAC__stream_decoder_delete(d);
        return;
    }
    while (!g->quit) {
        if (!FLAC__stream_decoder_process_single(d))
            break;
        FLAC__StreamDecoderState st = FLAC__stream_decoder_get_state(d);
        if (st == FLAC__STREAM_DECODER_END_OF_STREAM || st == FLAC__STREAM_DECODER_ABORTED)
            break;
    }
    FLAC__stream_decoder_finish(d);
    FLAC__stream_decoder_delete(d);
}

// ---- Ogg Opus (pages Ogg lues ici, paquets decodes par libopus) ----------------------------------
struct OggRd { // lecteur d'octets sur l'anneau compresse
    uint8_t b[2048];
    uint32_t i = 0, n = 0;
    bool get(uint8_t &c)
    {
        if (i == n) {
            n = cinRead(b, sizeof(b));
            i = 0;
            if (!n)
                return false;
        }
        c = b[i++];
        return true;
    }
    bool read(uint8_t *d, uint32_t len)
    {
        while (len) {
            if (i == n) {
                n = cinRead(b, sizeof(b));
                i = 0;
                if (!n)
                    return false;
            }
            uint32_t k = n - i < len ? n - i : len;
            memcpy(d, b + i, k);
            i += k;
            d += k;
            len -= k;
        }
        return true;
    }
};

void runOpus()
{
    const int nch = g->p.chans < 2 ? 1 : 2;
    int err = 0;
    OpusDecoder *od = opus_decoder_create(48000, nch, &err);
    OggRd *rd = (OggRd *)psAlloc(sizeof(OggRd));
    uint8_t *page = (uint8_t *)psAlloc(255 * 255);
    uint8_t *pk = (uint8_t *)psAlloc(kPkt);
    int16_t *pcm = (int16_t *)psAlloc(5760 * 2 * sizeof(int16_t));
    if (!od || err != OPUS_OK || !rd || !page || !pk || !pcm) {
        if (od)
            opus_decoder_destroy(od);
        free(rd);
        free(page);
        free(pk);
        free(pcm);
        return;
    }
    new (rd) OggRd();
    if (!setRate(48000)) { // (ne peut pas echouer)
        opus_decoder_destroy(od);
        free(rd);
        free(page);
        free(pk);
        free(pcm);
        return;
    }
    uint32_t dropLeft = g->startByte == 0 ? g->p.preSkip : 0; // 48 kHz : le "pre-skip" de l'en-tete OpusHead
    uint32_t plen = 0;
    bool havePartial = false, skipping = false, overflow = false, stop = false;
    while (!g->quit && !stop) {
        // capture "OggS"
        static const char kMagic[4] = {'O', 'g', 'g', 'S'};
        uint8_t c;
        uint32_t m = 0;
        while (m < 4) {
            if (!rd->get(c)) {
                stop = true;
                break;
            }
            m = (c == (uint8_t)kMagic[m]) ? m + 1 : (c == 'O' ? 1 : 0);
        }
        if (stop)
            break;
        uint8_t h[23];
        if (!rd->read(h, 23))
            break;
        uint8_t flags = h[1], nseg = h[22];
        uint8_t lac[255];
        if (nseg && !rd->read(lac, nseg))
            break;
        uint32_t total = 0;
        for (int i = 0; i < nseg; i++)
            total += lac[i];
        if (total && !rd->read(page, total))
            break;
        if (flags & 1) { // la page continue un paquet : si on n'en a pas vu le debut (apres un saut), on le jette
            if (!havePartial)
                skipping = true;
        } else if (havePartial) { // un paquet reste coupe : page perdue
            plen = 0;
            havePartial = false;
            overflow = false;
        }
        uint32_t pos = 0;
        for (int i = 0; i < nseg && !stop; i++) {
            uint32_t s = lac[i];
            if (!skipping) {
                if (plen + s <= kPkt) {
                    memcpy(pk + plen, page + pos, s);
                    plen += s;
                } else {
                    overflow = true;
                }
            }
            pos += s;
            if (s < 255) { // fin du paquet
                if (skipping) {
                    skipping = false;
                } else if (!overflow && plen > 0 && !(plen >= 8 && (!memcmp(pk, "OpusHead", 8) || !memcmp(pk, "OpusTags", 8)))) {
                    int n = opus_decode(od, pk, (opus_int32)plen, pcm, 5760, 0);
                    if (n > 0) {
                        uint32_t first = 0;
                        if (dropLeft) {
                            first = dropLeft < (uint32_t)n ? dropLeft : (uint32_t)n;
                            dropLeft -= first;
                        }
                        if ((uint32_t)n > first && !emit(pcm + (size_t)first * nch, (uint32_t)n - first, nch))
                            stop = true;
                    }
                }
                plen = 0;
                overflow = false;
                havePartial = false;
            } else {
                havePartial = true;
            }
        }
    }
    opus_decoder_destroy(od);
    free(rd);
    free(page);
    free(pk);
    free(pcm);
}

// ---- la tache -------------------------------------------------------------------------------------
void musTask(void *)
{
    switch (g->p.fmt) {
    case F_MP3:
        runMp3();
        break;
    case F_AAC:
        runAac();
        break;
    case F_FLAC:
        runFlac();
        break;
    case F_OPUS:
        runOpus();
        break;
    default:
        break;
    }
    if (!g->quit) {
        bool ok = flushLb();
        if (ok && !g->produced) { // rien n'est sorti : le fichier n'est pas ce qu'il annonce
            g->failed = true;
            ensureHeader(); // (un en-tete tout de meme, pour que le lecteur ne plante pas)
        }
        *g->s.eof = true;
    }
    g->running = false;
    for (;;)
        vTaskDelay(1000); // la tache UI nous supprime (stop()) : une tache FreeRTOS ne doit pas finir
}

// ---- analyse des fichiers -------------------------------------------------------------------------
uint32_t id3Size(ReadAt rd, void *ctx) // taille d'une etiquette ID3v2 en tete de fichier (0 s'il n'y en a pas)
{
    uint8_t b[10];
    if (rd(ctx, 0, b, 10) != 10 || memcmp(b, "ID3", 3))
        return 0;
    uint32_t sz = ((uint32_t)(b[6] & 0x7F) << 21) | ((uint32_t)(b[7] & 0x7F) << 14) | ((uint32_t)(b[8] & 0x7F) << 7) | (b[9] & 0x7F);
    return 10 + sz + ((b[5] & 0x10) ? 10 : 0);
}

struct Mp3H {
    int ver, br, sr, chMode, fsz, spf;
};
// En-tete de trame MP3 couche III valide ?
bool mp3Hdr(const uint8_t *h, Mp3H &o)
{
    static const int kBr1[16] = {0, 32, 40, 48, 56, 64, 80, 96, 112, 128, 160, 192, 224, 256, 320, 0};
    static const int kBr2[16] = {0, 8, 16, 24, 32, 40, 48, 56, 64, 80, 96, 112, 128, 144, 160, 0};
    static const int kSr[3][3] = {{11025, 12000, 8000}, {0, 0, 0}, {22050, 24000, 16000}};
    static const int kSr1[3] = {44100, 48000, 32000};
    if (h[0] != 0xFF || (h[1] & 0xE0) != 0xE0)
        return false;
    int ver = (h[1] >> 3) & 3, layer = (h[1] >> 1) & 3, bi = h[2] >> 4, si = (h[2] >> 2) & 3, pad = (h[2] >> 1) & 1;
    if (ver == 1 || layer != 1 || bi == 0 || bi == 15 || si == 3)
        return false;
    o.ver = ver;
    o.br = ver == 3 ? kBr1[bi] : kBr2[bi];
    o.sr = ver == 3 ? kSr1[si] : kSr[ver][si];
    o.chMode = h[3] >> 6;
    o.spf = ver == 3 ? 1152 : 576;
    o.fsz = (ver == 3 ? 144000 * o.br / o.sr : 72000 * o.br / o.sr) + pad;
    return o.fsz > 4;
}

Why probeMp3(ReadAt rd, void *ctx, uint32_t fs, Probe &p)
{
    uint32_t start = id3Size(rd, ctx), dataEnd = fs;
    uint8_t t[3];
    if (fs > 200 && rd(ctx, fs - 128, t, 3) == 3 && !memcmp(t, "TAG", 3))
        dataEnd = fs - 128;
    uint8_t buf[1024];
    uint32_t pos = start;
    Mp3H h = {};
    uint32_t f0 = 0;
    bool found = false;
    for (uint32_t scanned = 0; scanned < 96 * 1024 && !found; scanned += 1020) {
        int n = rd(ctx, pos, buf, sizeof(buf));
        if (n < 8)
            break;
        for (int i = 0; i + 4 <= n && !found; i++) {
            Mp3H a;
            if (buf[i] != 0xFF || !mp3Hdr(buf + i, a))
                continue;
            uint8_t nx[4];
            uint32_t after = pos + (uint32_t)i + (uint32_t)a.fsz;
            if (after + 4 <= dataEnd) { // la trame suivante doit etre du meme flux
                Mp3H b;
                if (rd(ctx, after, nx, 4) != 4 || !mp3Hdr(nx, b) || b.ver != a.ver || b.sr != a.sr)
                    continue;
            }
            h = a;
            f0 = pos + (uint32_t)i;
            found = true;
        }
        pos += (uint32_t)n - 3;
    }
    if (!found)
        return WHY_OTHER;
    p.fmt = F_MP3;
    p.chans = h.chMode == 3 ? 1 : 2;
    p.rate = (uint32_t)h.sr;
    p.dataStart = f0;
    p.dataEnd = dataEnd;
    p.fileSize = fs;
    // en-tete Xing / Info (VBR) dans la premiere trame
    uint8_t x[168];
    int xn = rd(ctx, f0, x, sizeof(x));
    uint32_t frames = 0, xbytes = 0;
    if (xn >= 48) {
        int side = h.ver == 3 ? (h.chMode == 3 ? 17 : 32) : (h.chMode == 3 ? 9 : 17);
        int xo = 4 + side;
        if (xo + 8 <= xn && (!memcmp(x + xo, "Xing", 4) || !memcmp(x + xo, "Info", 4))) {
            uint32_t flags = be32(x + xo + 4);
            int idx = xo + 8;
            if ((flags & 1) && idx + 4 <= xn) {
                frames = be32(x + idx);
                idx += 4;
            }
            if ((flags & 2) && idx + 4 <= xn) {
                xbytes = be32(x + idx);
                idx += 4;
            }
            if ((flags & 4) && idx + 100 <= xn) {
                memcpy(p.toc, x + idx, 100);
                p.hasToc = true;
            }
        }
    }
    uint32_t audioBytes = dataEnd > f0 ? dataEnd - f0 : 0;
    if (frames > 0) {
        p.totalMs = (uint32_t)((uint64_t)frames * h.spf * 1000 / (uint32_t)h.sr);
        if (xbytes > 0 && xbytes < audioBytes * 2)
            audioBytes = xbytes;
        p.bitrate = p.totalMs ? (uint32_t)((uint64_t)audioBytes * 8000 / p.totalMs) : (uint32_t)h.br * 1000;
    } else {
        p.hasToc = false;
        p.totalMs = (uint32_t)((uint64_t)audioBytes * 8 / (uint32_t)h.br); // octets x 8 / (kbit/s) = ms
        p.bitrate = (uint32_t)h.br * 1000;
    }
    return WHY_OK;
}

const uint32_t kAdtsRate[13] = {96000, 88200, 64000, 48000, 44100, 32000, 24000, 22050, 16000, 12000, 11025, 8000, 7350};
bool adtsHdr(const uint8_t *h, uint32_t &rate, int &ch, uint32_t &flen)
{
    if (h[0] != 0xFF || (h[1] & 0xF6) != 0xF0)
        return false;
    int sf = (h[2] >> 2) & 15;
    if (sf > 12)
        return false;
    rate = kAdtsRate[sf];
    ch = ((h[2] & 1) << 2) | (h[3] >> 6);
    flen = ((uint32_t)(h[3] & 3) << 11) | ((uint32_t)h[4] << 3) | (h[5] >> 5);
    return flen >= 7;
}

Why probeAac(ReadAt rd, void *ctx, uint32_t fs, Probe &p)
{
    uint8_t magic[8];
    if (rd(ctx, 0, magic, 8) != 8)
        return WHY_UNREADABLE;
    if (!memcmp(magic + 4, "ftyp", 4))
        return WHY_MP4;
    if (!memcmp(magic, "ADIF", 4))
        return WHY_OTHER;
    uint32_t start = id3Size(rd, ctx);
    uint8_t *buf = (uint8_t *)psAlloc(32 * 1024);
    if (!buf)
        return WHY_OTHER;
    int n = rd(ctx, start, buf, 32 * 1024);
    Why res = WHY_OTHER;
    for (int i = 0; i + 7 <= n && res != WHY_OK; i++) {
        uint32_t rate, flen;
        int ch;
        if (!adtsHdr(buf + i, rate, ch, flen))
            continue;
        // une chaine de trames valides, pas un faux mot de synchro
        int j = i, frames = 0;
        uint32_t r2, f2;
        int c2;
        while (j + 7 <= n && adtsHdr(buf + j, r2, c2, f2) && r2 == rate) {
            j += (int)f2;
            frames++;
        }
        if (frames < 3 && !(j + 7 > n && frames >= 1))
            continue;
        p.fmt = F_AAC;
        p.rate = rate;
        p.chans = ch == 1 ? 1 : 2;
        p.dataStart = start + (uint32_t)i;
        p.dataEnd = fs;
        p.fileSize = fs;
        p.avgFrame = (uint32_t)(j - i) / (uint32_t)frames;
        if (p.avgFrame < 7)
            p.avgFrame = 7;
        uint32_t audioBytes = fs > p.dataStart ? fs - p.dataStart : 0;
        uint64_t totalFrames = audioBytes / p.avgFrame;
        p.totalMs = (uint32_t)(totalFrames * 1024 * 1000 / rate);
        p.bitrate = (uint32_t)((uint64_t)p.avgFrame * 8 * rate / 1024);
        res = WHY_OK;
    }
    free(buf);
    return res;
}

Why probeFlac(ReadAt rd, void *ctx, uint32_t fs, Probe &p)
{
    uint32_t pos = id3Size(rd, ctx);
    uint8_t b[40];
    if (rd(ctx, pos, b, 4) != 4)
        return WHY_UNREADABLE;
    if (memcmp(b, "fLaC", 4))
        return WHY_OTHER;
    pos += 4;
    bool haveInfo = false;
    uint64_t total = 0;
    for (int blk = 0; blk < 128; blk++) {
        if (rd(ctx, pos, b, 4) != 4)
            return WHY_UNREADABLE;
        bool last = (b[0] & 0x80) != 0;
        int type = b[0] & 0x7F;
        uint32_t len = ((uint32_t)b[1] << 16) | ((uint32_t)b[2] << 8) | b[3];
        if (type == 0 && len >= 34) {
            uint8_t si[34];
            if (rd(ctx, pos + 4, si, 34) != 34)
                return WHY_UNREADABLE;
            p.rate = ((uint32_t)si[10] << 12) | ((uint32_t)si[11] << 4) | (si[12] >> 4);
            p.chans = (uint8_t)(((si[12] >> 1) & 7) + 1);
            p.bits = (uint8_t)((((si[12] & 1) << 4) | (si[13] >> 4)) + 1);
            total = ((uint64_t)(si[13] & 0xF) << 32) | be32(si + 14);
            haveInfo = true;
        } else if (type == 3 && len >= 18) { // SEEKTABLE : on en garde au plus kSeekPts points
            uint32_t cnt = len / 18, stride = (cnt + kSeekPts - 1) / kSeekPts;
            if (!stride)
                stride = 1;
            for (uint32_t k = 0; k < cnt && p.nSeek < kSeekPts; k += stride) {
                uint8_t e[18];
                if (rd(ctx, pos + 4 + k * 18, e, 18) != 18)
                    break;
                if (be32(e) != 0 || (e[4] == 0xFF && e[5] == 0xFF && e[6] == 0xFF && e[7] == 0xFF))
                    continue; // point vide, ou echantillon au-dela de 4 G
                p.seekSample[p.nSeek] = be32(e + 4);
                p.seekOff[p.nSeek] = be32(e + 12);
                p.nSeek++;
            }
        }
        pos += 4 + len;
        if (last)
            break;
    }
    if (!haveInfo || p.rate == 0)
        return WHY_OTHER;
    p.fmt = F_FLAC;
    p.dataStart = pos;
    p.dataEnd = fs;
    p.fileSize = fs;
    p.totalMs = total ? (uint32_t)(total * 1000 / p.rate) : 0;
    p.bitrate = p.totalMs ? (uint32_t)((uint64_t)(fs > pos ? fs - pos : 0) * 8000 / p.totalMs) : 0;
    return WHY_OK;
}

Why probeOpus(ReadAt rd, void *ctx, uint32_t fs, Probe &p)
{
    uint8_t h[27 + 255 + 32];
    int hn = rd(ctx, 0, h, sizeof(h));
    if (hn < 27 + 1 + 19 || memcmp(h, "OggS", 4))
        return WHY_OTHER;
    int nseg = h[26];
    uint32_t pl = 27 + (uint32_t)nseg;
    if (pl + 19 > (uint32_t)hn)
        return WHY_OTHER;
    if (!memcmp(h + pl, "\x01vorbis", 7))
        return WHY_VORBIS;
    if (memcmp(h + pl, "OpusHead", 8))
        return WHY_OTHER; // Ogg FLAC, Speex, Theora...
    int ch = h[pl + 9];
    if (ch < 1 || ch > 2 || h[pl + 18] != 0) // plusieurs voies (surround) : pas supporte
        return WHY_OTHER;
    p.fmt = F_OPUS;
    p.chans = (uint8_t)ch;
    p.rate = 48000;
    p.preSkip = le16(h + pl + 10);
    p.fileSize = fs;
    p.dataEnd = fs;
    // fin des pages d'en-tete (OpusHead, OpusTags : granule 0 ou -1) : la premiere page de son suit
    uint32_t pos = 0;
    bool found = false;
    for (int pg = 0; pg < 600; pg++) {
        uint8_t ph[27 + 255];
        int n = rd(ctx, pos, ph, sizeof(ph));
        if (n < 28 || memcmp(ph, "OggS", 4))
            break;
        uint32_t g0 = le32(ph + 6), g1 = le32(ph + 10);
        bool header = (g0 == 0 && g1 == 0) || (g0 == 0xFFFFFFFFu && g1 == 0xFFFFFFFFu);
        if (!header) {
            p.hdrEnd = pos;
            found = true;
            break;
        }
        uint32_t sz = 27 + (uint32_t)ph[26];
        for (int i = 0; i < ph[26] && 27 + i < n; i++)
            sz += ph[27 + i];
        pos += sz;
        if (pos >= fs)
            break;
    }
    if (!found)
        p.hdrEnd = pos < fs ? pos : 0;
    p.dataStart = p.hdrEnd;
    // duree : granule de la derniere page
    uint32_t tail = fs > 65536 ? 65536 : fs;
    uint8_t *tb = (uint8_t *)psAlloc(tail);
    if (tb && rd(ctx, fs - tail, tb, tail) == (int)tail) {
        for (int i = (int)tail - 27; i >= 0; i--) {
            if (tb[i] == 'O' && !memcmp(tb + i, "OggS", 4)) {
                uint32_t g0 = le32(tb + i + 6), g1 = le32(tb + i + 10);
                if (g1 == 0 && g0 != 0 && g0 != 0xFFFFFFFFu) { // (moins de 24 h de son : le mot haut est nul)
                    uint32_t gp = g0 > p.preSkip ? g0 - p.preSkip : 0;
                    p.totalMs = (uint32_t)((uint64_t)gp * 1000 / 48000);
                }
                break;
            }
        }
    }
    free(tb);
    p.bitrate = p.totalMs ? (uint32_t)((uint64_t)(fs > p.hdrEnd ? fs - p.hdrEnd : 0) * 8000 / p.totalMs) : 0;
    return WHY_OK;
}
} // namespace

// =================================================================================================
Fmt fmtOfName(const char *name)
{
    const char *dot = name ? strrchr(name, '.') : nullptr;
    if (!dot)
        return F_NONE;
    dot++;
    if (!strcasecmp(dot, "mp3"))
        return F_MP3;
    if (!strcasecmp(dot, "aac"))
        return F_AAC;
    if (!strcasecmp(dot, "flac"))
        return F_FLAC;
    if (!strcasecmp(dot, "ogg") || !strcasecmp(dot, "oga") || !strcasecmp(dot, "opus"))
        return F_OPUS;
    return F_NONE;
}

Why probe(Fmt f, ReadAt rd, void *ctx, uint32_t fileSize, Probe &p)
{
    memset((void *)&p, 0, sizeof(p)); // (pas de Probe() temporaire : 2 Ko de pile)
    p.chans = 2;
    p.bits = 16;
    p.rate = 44100;
    if (fileSize < 64)
        return WHY_UNREADABLE;
    switch (f) {
    case F_MP3:
        return probeMp3(rd, ctx, fileSize, p);
    case F_AAC:
        return probeAac(rd, ctx, fileSize, p);
    case F_FLAC:
        return probeFlac(rd, ctx, fileSize, p);
    case F_OPUS:
        return probeOpus(rd, ctx, fileSize, p);
    default:
        return WHY_OTHER;
    }
}

uint32_t firstByte(const Probe &p) { return (p.fmt == F_MP3 || p.fmt == F_AAC) ? p.dataStart : 0; }

uint32_t seekByte(const Probe &p, uint32_t ms, uint32_t *landedMs)
{
    if (landedMs)
        *landedMs = ms;
    if (ms == 0 || p.totalMs == 0) {
        if (landedMs)
            *landedMs = 0;
        return firstByte(p);
    }
    if (ms >= p.totalMs)
        ms = p.totalMs - 1;
    uint64_t from = p.fmt == F_OPUS ? p.hdrEnd : p.dataStart;
    uint64_t span = p.dataEnd > from ? p.dataEnd - from : 0;
    switch (p.fmt) {
    case F_MP3:
        if (p.hasToc) { // table Xing : 100 points, 0..255 de la longueur
            uint32_t pc = (uint32_t)((uint64_t)ms * 100 / p.totalMs);
            if (pc > 99)
                pc = 99;
            uint32_t t0 = p.toc[pc], t1 = pc < 99 ? p.toc[pc + 1] : 256;
            uint32_t frac = (uint32_t)(((uint64_t)ms * 100 * 256 / p.totalMs) & 0xFF); // partie fractionnaire du pourcent, /256
            uint32_t t = t0 + (t1 - t0) * frac / 256;
            return (uint32_t)(from + span * t / 256);
        }
        return (uint32_t)(from + span * ms / p.totalMs);
    case F_AAC:
        return (uint32_t)(from + (uint64_t)((uint64_t)ms * p.rate / 1000 / 1024) * p.avgFrame);
    case F_FLAC:
        if (p.nSeek > 0) {
            uint64_t want = (uint64_t)ms * p.rate / 1000;
            int best = -1;
            for (int i = 0; i < p.nSeek; i++)
                if (p.seekSample[i] <= want)
                    best = i;
            if (best >= 0) {
                if (landedMs)
                    *landedMs = (uint32_t)((uint64_t)p.seekSample[best] * 1000 / p.rate);
                return p.dataStart + p.seekOff[best];
            }
            if (landedMs)
                *landedMs = 0;
            return 0;
        }
        return (uint32_t)(from + span * ms / p.totalMs);
    case F_OPUS:
        return (uint32_t)(from + span * ms / p.totalMs);
    default:
        return 0;
    }
}

// ---- cycle de vie ---------------------------------------------------------------------------------
bool start(const Probe &p, const Sink &s, uint32_t firstByteOfs, uint32_t trimMs)
{
    stop();
    G *x = (G *)heap_caps_calloc(1, sizeof(G), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!x)
        x = (G *)calloc(1, sizeof(G));
    if (!x)
        return false;
    new (x) G();
    x->p = p;
    x->s = s;
    x->startByte = firstByteOfs;
    x->trimMs = trimMs;
    x->cap = kCin;
    x->cb = (uint8_t *)psAlloc(x->cap);
    if (!x->cb) {
        free(x);
        return false;
    }
    x->running = true;
    g = x;
#if MUS_STACK_CAPS
    // pile en PSRAM d'abord (la RAM interne est rare : voir la note de TDeckVoc.cpp sur Codec2)
    if (xTaskCreatePinnedToCoreWithCaps(musTask, "vocmus", kStack, nullptr, 3, &x->task, 0,
                                        MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) == pdPASS) {
        x->caps = true;
        return true;
    }
#endif
    if (xTaskCreatePinnedToCore(musTask, "vocmus", kStack, nullptr, 3, &x->task, 0) == pdPASS)
        return true;
    g = nullptr;
    free(x->cb);
    free(x);
    return false;
}

uint8_t *feedSpace(uint32_t *room)
{
    *room = 0;
    if (!g || !g->cb || g->cEof || g->quit)
        return nullptr;
    uint32_t used = g->cw - g->cr, off = g->cw % g->cap;
    uint32_t freeB = g->cap - used, contig = g->cap - off;
    *room = freeB < contig ? freeB : contig;
    return *room ? g->cb + off : nullptr;
}

void feedDone(uint32_t n, bool eof)
{
    if (!g)
        return;
    __sync_synchronize(); // les octets avant le compteur
    g->cw = g->cw + n;
    if (eof)
        g->cEof = true;
}

void hold(bool on)
{
    if (!g)
        return;
    if (!on) {
        g->hold = false;
        g->heldAck = false;
        return;
    }
    g->heldAck = false;
    g->hold = true;
    for (int i = 0; i < 100 && g->running && !g->heldAck; i++)
        vTaskDelay(1);
}

void stop()
{
    if (!g)
        return;
    G *x = g;
    x->quit = true;
    uint32_t t0 = millis();
    while (x->running && millis() - t0 < 3000)
        vTaskDelay(1);
    if (x->running) { // ne devrait pas arriver : on ne libere rien (la tache s'en sert encore)
        LOG_WARN("voc: tache de decodage encore active apres 3 s, memoire gardee");
        g = nullptr;
        return;
    }
#if MUS_STACK_CAPS
    if (x->caps)
        vTaskDeleteWithCaps(x->task);
    else
#endif
        vTaskDelete(x->task);
    g = nullptr;
    free(x->cb);
    free(x);
}

bool active() { return g != nullptr; }
bool failed() { return g && g->failed; }
uint32_t outRate() { return g ? g->outRate : 0; }
} // namespace vocmus

#else // pas de sortie son sur cette carte : interface vide

namespace vocmus
{
Fmt fmtOfName(const char *) { return F_NONE; }
Why probe(Fmt, ReadAt, void *, uint32_t, Probe &) { return WHY_OTHER; }
uint32_t seekByte(const Probe &, uint32_t, uint32_t *landedMs)
{
    if (landedMs)
        *landedMs = 0;
    return 0;
}
uint32_t firstByte(const Probe &) { return 0; }
bool start(const Probe &, const Sink &, uint32_t, uint32_t) { return false; }
uint8_t *feedSpace(uint32_t *room)
{
    *room = 0;
    return nullptr;
}
void feedDone(uint32_t, bool) {}
void hold(bool) {}
void stop() {}
bool active() { return false; }
bool failed() { return false; }
uint32_t outRate() { return 0; }
} // namespace vocmus

#endif
