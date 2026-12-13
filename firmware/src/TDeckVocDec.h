// TDeckVocDec.h -- T-voc : lecture de fichiers WAV "etrangers" (pas enregistres par T-voc).
//
// Tout est converti en PCM 16 bits MONO a la frequence d'origine, que la lecture en flux de TDeckVoc.cpp
// sait jouer (AudioGeneratorWAV). Formats reconnus :
//   - PCM entier 8 / 16 / 24 / 32 bits, PCM flottant 32 bits, mono ou stereo (stereo : moyenne des voies)
//   - ADPCM IMA (Intel/DVI, code 0x0011), mono ou stereo
//   - GSM 6.10 "Microsoft" (WAV49, code 0x0031), mono : blocs de 65 octets = 2 trames = 320 echantillons
//   - WAVE_FORMAT_EXTENSIBLE (0xFFFE) qui enveloppe l'un de ces formats
// Les morceaux inconnus de l'en-tete (LIST, fact, bext, JUNK...) sont sautes.
//
// Le decodeur GSM suit l'algorithme de la norme ETSI GSM 06.10 tel que l'implemente la bibliotheque libgsm
// (Jutta Degener et Carsten Bormann, TU Berlin), en arithmetique entiere 16 bits saturee. Il a ete verifie
// contre le decodeur de ffmpeg sur un vrai fichier (voir les notes T-voc).
//
// En-tete seul, sans dependance : inclus par TDeckVoc.cpp (une seule unite de compilation).
#pragma once
#include <stdint.h>
#include <string.h>

namespace vocdec
{

enum : uint16_t { FMT_PCM = 1, FMT_FLOAT = 3, FMT_IMA = 0x11, FMT_GSM = 0x31, FMT_EXT = 0xFFFE,
                  FMT_C2 = 0xC2 }; // FMT_C2 : fichier Codec2 .c2 (pas un WAV ; decode par TDeckVoc.cpp, pas ici)

struct WavInfo {
    uint16_t fmt = 0;         // FMT_PCM, FMT_FLOAT, FMT_IMA, FMT_GSM
    uint16_t channels = 0;
    uint32_t rate = 0;
    uint16_t bits = 0;        // bits par echantillon (PCM / flottant)
    uint16_t blockAlign = 0;  // octets par bloc (PCM : par trame multivoie)
    uint32_t framesPerBlock = 0;
    uint32_t dataStart = 0;   // position du premier octet de donnees dans le fichier
    uint32_t dataLen = 0;     // octets de donnees (blocs entiers seulement)
    uint32_t totalFrames = 0; // echantillons par voie
    bool canonical = false;   // deja du PCM 16 bits mono : copie directe
    uint8_t c2mode = 0;       // FMT_C2 : mode Codec2 (0 = 3200 ... 5 = 1200, 6 = 700, 7 = 700B)
};

inline uint16_t rd16(const uint8_t *p) { return (uint16_t)(p[0] | (p[1] << 8)); }
inline uint32_t rd32(const uint8_t *p) { return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24); }

// Analyse l'en-tete. readAt(pos, buf, n) lit n octets a la position pos du fichier (rend le nombre lu).
// fileSize : taille du fichier. Rend false si ce n'est pas un WAV lisible par T-voc.
template <typename ReadAt> bool parseWav(ReadAt readAt, uint32_t fileSize, WavInfo &w)
{
    uint8_t h[40];
    if (readAt(0, h, 12) != 12 || memcmp(h, "RIFF", 4) || memcmp(h + 8, "WAVE", 4))
        return false;
    uint32_t pos = 12, factFrames = 0;
    bool haveFmt = false, haveData = false;
    while (pos + 8 <= fileSize && !haveData) {
        if (readAt(pos, h, 8) != 8)
            return false;
        uint32_t sz = rd32(h + 4);
        if (!memcmp(h, "fmt ", 4)) {
            uint32_t n = sz < sizeof(h) ? sz : sizeof(h);
            if (n < 16 || readAt(pos + 8, h, n) != (int)n)
                return false;
            w.fmt = rd16(h);
            w.channels = rd16(h + 2);
            w.rate = rd32(h + 4);
            w.blockAlign = rd16(h + 12);
            w.bits = rd16(h + 14);
            if (w.fmt == FMT_EXT && n >= 26)
                w.fmt = rd16(h + 24); // les 2 premiers octets du GUID de sous-format = le code du format
            if (w.fmt == FMT_IMA && n >= 20)
                w.framesPerBlock = rd16(h + 18);
            if (w.fmt == FMT_GSM && n >= 20)
                w.framesPerBlock = rd16(h + 18);
            haveFmt = true;
        } else if (!memcmp(h, "fact", 4) && sz >= 4) {
            uint8_t f[4];
            if (readAt(pos + 8, f, 4) == 4)
                factFrames = rd32(f);
        } else if (!memcmp(h, "data", 4)) {
            w.dataStart = pos + 8;
            w.dataLen = sz;
            if (w.dataStart > fileSize)
                return false;
            // fichier coupe, ou taille 0 / provisoire (enregistrement interrompu par une coupure) : ce qui existe
            if (w.dataLen == 0 || w.dataLen > fileSize - w.dataStart)
                w.dataLen = fileSize - w.dataStart;
            haveData = true;
            break;
        }
        pos += 8 + sz + (sz & 1);
    }
    if (!haveFmt || !haveData || !w.rate || !w.channels || w.channels > 2 || !w.blockAlign)
        return false;
    switch (w.fmt) {
    case FMT_PCM:
        if (w.bits != 8 && w.bits != 16 && w.bits != 24 && w.bits != 32)
            return false;
        if (w.blockAlign != w.channels * (w.bits / 8))
            return false;
        w.framesPerBlock = 1;
        break;
    case FMT_FLOAT:
        if (w.bits != 32 || w.blockAlign != w.channels * 4)
            return false;
        w.framesPerBlock = 1;
        break;
    case FMT_IMA: {
        if (w.bits != 4 || w.blockAlign < 4 * w.channels + 1)
            return false;
        uint32_t spb = (uint32_t)(w.blockAlign - 4 * w.channels) * 8 / (4 * w.channels) + 1;
        if (!w.framesPerBlock || w.framesPerBlock > spb)
            w.framesPerBlock = spb;
        break;
    }
    case FMT_GSM:
        if (w.channels != 1 || w.blockAlign != 65)
            return false;
        w.framesPerBlock = 320;
        break;
    default:
        return false;
    }
    w.dataLen -= w.dataLen % w.blockAlign;
    w.totalFrames = w.dataLen / w.blockAlign * w.framesPerBlock;
    if (factFrames && factFrames < w.totalFrames && w.fmt != FMT_PCM && w.fmt != FMT_FLOAT)
        w.totalFrames = factFrames;
    w.canonical = (w.fmt == FMT_PCM && w.bits == 16 && w.channels == 1);
    return w.totalFrames > 0;
}

// ---- Codec2 (.c2) -----------------------------------------------------------------------------------
// Format de c2enc / c2dec : 7 octets d'en-tete (c0 de c2, version majeure, mineure, mode, drapeaux) puis les
// trames brutes. Son a 8 000 Hz. Modes de la bibliotheque ESP32 Codec2 (numeros de codec2 : 3200 = 0 ...).
struct C2Mode {
    uint16_t bitrate, samples, bytes; // bit/s, echantillons par trame, octets par trame
};
constexpr int kC2Modes = 8;
constexpr C2Mode kC2[kC2Modes] = {{3200, 160, 8}, {2400, 160, 6}, {1600, 320, 8}, {1400, 320, 7},
                                  {1300, 320, 7}, {1200, 320, 6}, {700, 320, 4},  {700, 320, 4}};
constexpr uint32_t kC2Hdr = 7;

inline void c2Header(uint8_t *h, int mode)
{
    h[0] = 0xC0;
    h[1] = 0xDE;
    h[2] = 0xC2;
    h[3] = 1; // version 1.2, comme le c2enc actuel
    h[4] = 2;
    h[5] = (uint8_t)mode;
    h[6] = 0;
}

template <typename ReadAt> bool parseC2(ReadAt readAt, uint32_t fileSize, WavInfo &w)
{
    uint8_t h[kC2Hdr];
    if (fileSize < kC2Hdr || readAt(0, h, kC2Hdr) != (int)kC2Hdr)
        return false;
    if (h[0] != 0xC0 || h[1] != 0xDE || h[2] != 0xC2 || h[5] >= kC2Modes)
        return false;
    const C2Mode &m = kC2[h[5]];
    w = WavInfo();
    w.fmt = FMT_C2;
    w.c2mode = h[5];
    w.channels = 1;
    w.rate = 8000;
    w.bits = 16;
    w.blockAlign = m.bytes;
    w.framesPerBlock = m.samples;
    w.dataStart = kC2Hdr;
    w.dataLen = (fileSize - kC2Hdr) / m.bytes * m.bytes;
    w.totalFrames = w.dataLen / m.bytes * m.samples;
    return w.totalFrames > 0;
}

// Octets de sortie (mono 16 bits) pour un bloc d'entree.
inline uint32_t outBytesPerBlock(const WavInfo &w) { return w.framesPerBlock * 2; }

// ---- PCM ------------------------------------------------------------------------------------------
inline int16_t pcmSample(const uint8_t *p, const WavInfo &w)
{
    switch (w.fmt == FMT_FLOAT ? 0 : w.bits) {
    case 8:
        return (int16_t)(((int)p[0] - 128) << 8);
    case 16:
        return (int16_t)rd16(p);
    case 24:
        return (int16_t)(p[1] | (p[2] << 8));
    case 32:
        return (int16_t)(p[2] | (p[3] << 8));
    default: { // flottant 32 bits
        float f;
        memcpy(&f, p, 4);
        float v = f * 32768.0f;
        return (int16_t)(v > 32767.0f ? 32767 : (v < -32768.0f ? -32768 : (int)v));
    }
    }
}

inline uint32_t decodePcm(const uint8_t *in, uint32_t nBlocks, const WavInfo &w, int16_t *out)
{
    const uint32_t bps = w.blockAlign / w.channels;
    for (uint32_t i = 0; i < nBlocks; i++, in += w.blockAlign) {
        int a = pcmSample(in, w);
        if (w.channels == 2)
            a = (a + pcmSample(in + bps, w)) / 2;
        out[i] = (int16_t)a;
    }
    return nBlocks;
}

// ---- ADPCM IMA ---------------------------------------------------------------------------------------
static const int16_t kImaStep[89] = {
    7,     8,     9,     10,    11,    12,    13,    14,    16,    17,    19,    21,    23,    25,    28,
    31,    34,    37,    41,    45,    50,    55,    60,    66,    73,    80,    88,    97,    107,   118,
    130,   143,   157,   173,   190,   209,   230,   253,   279,   307,   337,   371,   408,   449,   494,
    544,   598,   658,   724,   796,   876,   963,   1060,  1166,  1282,  1411,  1552,  1707,  1878,  2066,
    2272,  2499,  2749,  3024,  3327,  3660,  4026,  4428,  4871,  5358,  5894,  6484,  7132,  7845,  8630,
    9493,  10442, 11487, 12635, 13899, 15289, 16818, 18500, 20350, 22385, 24623, 27086, 29794, 32767};
static const int8_t kImaIdx[16] = {-1, -1, -1, -1, 2, 4, 6, 8, -1, -1, -1, -1, 2, 4, 6, 8};

struct ImaCh {
    int pred, idx;
    int16_t step(int nib)
    {
        int st = kImaStep[idx], d = ((2 * (nib & 7) + 1) * st) >> 3;
        pred += (nib & 8) ? -d : d;
        if (pred > 32767)
            pred = 32767;
        else if (pred < -32768)
            pred = -32768;
        idx += kImaIdx[nib & 15];
        if (idx < 0)
            idx = 0;
        else if (idx > 88)
            idx = 88;
        return (int16_t)pred;
    }
};

// Un bloc IMA -> framesPerBlock echantillons mono. tmp : 2 x framesPerBlock int16 (stereo seulement).
inline uint32_t decodeImaBlock(const uint8_t *in, const WavInfo &w, int16_t *out, int16_t *tmp)
{
    const int nc = w.channels;
    const uint32_t spb = w.framesPerBlock;
    ImaCh ch[2];
    int16_t *dst[2] = {out, tmp};
    for (int c = 0; c < nc; c++) {
        ch[c].pred = (int16_t)rd16(in + 4 * c);
        ch[c].idx = in[4 * c + 2] > 88 ? 88 : in[4 * c + 2];
        dst[c][0] = (int16_t)ch[c].pred;
    }
    const uint8_t *p = in + 4 * nc;
    uint32_t n = 1;
    // donnees : par paquets de 4 octets (8 echantillons) par voie, entrelaces
    while (n < spb) {
        for (int c = 0; c < nc; c++) {
            for (int b = 0; b < 4; b++) {
                uint8_t v = p[b];
                uint32_t k = n + 2 * b;
                if (k < spb)
                    dst[c][k] = ch[c].step(v & 15);
                if (k + 1 < spb)
                    dst[c][k + 1] = ch[c].step(v >> 4);
            }
            p += 4;
        }
        n += 8;
    }
    if (nc == 2)
        for (uint32_t i = 0; i < spb; i++)
            out[i] = (int16_t)((out[i] + tmp[i]) / 2);
    return spb;
}

// ---- GSM 6.10 (WAV49) ------------------------------------------------------------------------------------
// Arithmetique de la norme : mots de 16 bits satures.
typedef int16_t word;
typedef int32_t longword;
constexpr word MIN_WORD = -32768, MAX_WORD = 32767;

inline word sat(longword x) { return (word)(x < MIN_WORD ? MIN_WORD : (x > MAX_WORD ? MAX_WORD : x)); }
inline word gadd(word a, word b) { return sat((longword)a + b); }
inline word gsub(word a, word b) { return sat((longword)a - b); }
inline word multR(word a, word b)
{
    if (a == MIN_WORD && b == MIN_WORD)
        return MAX_WORD;
    return (word)(((longword)a * (longword)b + 16384) >> 15);
}
inline word asr(word a, int n)
{
    if (n >= 16)
        return (word)-(a < 0);
    if (n <= -16)
        return 0;
    if (n < 0)
        return (word)(a << -n);
    return (word)(a >> n);
}
inline word asl(word a, int n)
{
    if (n >= 16)
        return 0;
    if (n <= -16)
        return (word)-(a < 0);
    if (n < 0)
        return asr(a, -n);
    return (word)(a << n);
}

struct Gsm {
    word dp0[280];   // memoire de la synthese long terme (120 echantillons passes + trame)
    word LARpp[2][8];
    int j;
    word nrp;
    word v[9];       // memoire du filtre court terme
    word msr;        // memoire de la desaccentuation
    void reset()
    {
        memset(this, 0, sizeof(*this));
        nrp = 40;
    }
};

// Lecteur de bits, bit de poids faible d'abord (WAV49 : 2 trames de 260 bits dans 65 octets)
struct BitsLE {
    const uint8_t *p;
    uint32_t pos;
    int get(int n)
    {
        int v = 0;
        for (int i = 0; i < n; i++, pos++)
            v |= ((p[pos >> 3] >> (pos & 7)) & 1) << i;
        return v;
    }
};

inline void gsmDecodeFrame(Gsm &S, BitsLE &bs, int16_t *s)
{
    static const word FAC[8] = {18431, 20479, 22527, 24575, 26623, 28671, 30719, 32767};
    static const word QLB[4] = {3277, 11469, 21299, 32767};
    static const word B[8] = {0, 0, 2048, -2560, 94, -1792, -341, -1144};
    static const word MIC[8] = {-32, -32, -16, -16, -8, -8, -4, -4};
    static const word INVA[8] = {13107, 13107, 13107, 13107, 19223, 17476, 31454, 29708};
    static const int LARBITS[8] = {6, 6, 5, 5, 4, 4, 3, 3};

    word LARc[8];
    for (int i = 0; i < 8; i++)
        LARc[i] = (word)bs.get(LARBITS[i]);

    word wt[160];
    word *drp = S.dp0 + 120;
    for (int sub = 0; sub < 4; sub++) {
        word Nc = (word)bs.get(7), bc = (word)bs.get(2), Mc = (word)bs.get(2), xmaxc = (word)bs.get(6);
        word xMc[13];
        for (int i = 0; i < 13; i++)
            xMc[i] = (word)bs.get(3);

        // RPE : exposant / mantisse de xmaxc, puis quantification inverse
        word exp = 0, mant;
        if (xmaxc > 15)
            exp = (word)((xmaxc >> 3) - 1);
        mant = (word)(xmaxc - (exp << 3));
        if (mant == 0) {
            exp = -4;
            mant = 7;
        } else {
            while (mant <= 7) {
                mant = (word)(mant << 1 | 1);
                exp--;
            }
            mant -= 8;
        }
        word temp1 = FAC[mant], temp2 = gsub(6, exp), temp3 = asl(1, gsub(temp2, 1));
        word erp[40];
        memset(erp, 0, sizeof(erp));
        for (int i = 0; i < 13; i++) {
            word t = (word)((xMc[i] << 1) - 7);
            t = (word)(t << 12);
            t = multR(temp1, t);
            t = gadd(t, temp3);
            erp[Mc + 3 * i] = asr(t, temp2);
        }
        // synthese long terme
        word Nr = (Nc < 40 || Nc > 120) ? S.nrp : Nc;
        S.nrp = Nr;
        word brp = QLB[bc];
        for (int k = 0; k < 40; k++)
            drp[k] = gadd(erp[k], multR(brp, drp[k - Nr]));
        for (int k = 0; k < 40; k++)
            wt[sub * 40 + k] = drp[k];
        for (int k = 0; k < 120; k++)
            drp[-120 + k] = drp[-80 + k];
    }

    // synthese court terme
    word *LARpp_j = S.LARpp[S.j];
    S.j ^= 1;
    word *LARpp_j_1 = S.LARpp[S.j];
    for (int i = 0; i < 8; i++) {
        word t = (word)((LARc[i] + MIC[i]) << 10);
        t = gsub(t, (word)(B[i] << 1));
        t = multR(INVA[i], t);
        LARpp_j[i] = gadd(t, t);
    }
    auto toRp = [](word *LARp) {
        for (int i = 0; i < 8; i++) {
            word t = LARp[i];
            bool neg = t < 0;
            if (neg)
                t = (t == MIN_WORD) ? MAX_WORD : (word)-t;
            word r = t < 11059 ? (word)(t << 1) : (t < 20070 ? (word)(t + 11059) : gadd((word)(t >> 2), 26112));
            LARp[i] = neg ? (word)-r : r;
        }
    };
    auto filt = [&S](const word *rrp, int k, const word *wtp, int16_t *sr) {
        while (k--) {
            word sri = *wtp++;
            for (int i = 8; i--;) {
                word tmp1 = rrp[i], tmp2 = S.v[i];
                tmp2 = (tmp1 == MIN_WORD && tmp2 == MIN_WORD) ? MAX_WORD
                                                              : (word)(0x0FFFF & (((longword)tmp1 * (longword)tmp2 + 16384) >> 15));
                sri = gsub(sri, tmp2);
                tmp1 = (tmp1 == MIN_WORD && sri == MIN_WORD) ? MAX_WORD
                                                             : (word)(0x0FFFF & (((longword)tmp1 * (longword)sri + 16384) >> 15));
                S.v[i + 1] = gadd(S.v[i], tmp1);
            }
            *sr++ = S.v[0] = sri;
        }
    };
    word LARp[8];
    for (int i = 0; i < 8; i++)
        LARp[i] = gadd(gadd((word)(LARpp_j_1[i] >> 2), (word)(LARpp_j[i] >> 2)), (word)(LARpp_j_1[i] >> 1));
    toRp(LARp);
    filt(LARp, 13, wt, s);
    for (int i = 0; i < 8; i++)
        LARp[i] = gadd((word)(LARpp_j_1[i] >> 1), (word)(LARpp_j[i] >> 1));
    toRp(LARp);
    filt(LARp, 14, wt + 13, s + 13);
    for (int i = 0; i < 8; i++)
        LARp[i] = gadd(gadd((word)(LARpp_j_1[i] >> 2), (word)(LARpp_j[i] >> 2)), (word)(LARpp_j[i] >> 1));
    toRp(LARp);
    filt(LARp, 13, wt + 27, s + 27);
    for (int i = 0; i < 8; i++)
        LARp[i] = LARpp_j[i];
    toRp(LARp);
    filt(LARp, 120, wt + 40, s + 40);

    // desaccentuation, mise a l'echelle
    for (int k = 0; k < 160; k++) {
        word tmp = multR(S.msr, 28180);
        S.msr = gadd(s[k], tmp);
        s[k] = (int16_t)(gadd(S.msr, S.msr) & 0xFFF8);
    }
}

// Un bloc WAV49 (65 octets) -> 320 echantillons
inline uint32_t decodeGsmBlock(Gsm &S, const uint8_t *in, int16_t *out)
{
    BitsLE bs{in, 0};
    gsmDecodeFrame(S, bs, out);
    gsmDecodeFrame(S, bs, out + 160);
    return 320;
}

// Decode nBlocks blocs d'entree en mono 16 bits. Rend le nombre d'echantillons ecrits.
struct Decoder {
    WavInfo w;
    Gsm gsm;
    int16_t *tmp = nullptr; // IMA stereo : framesPerBlock echantillons
    void reset() { gsm.reset(); }
    uint32_t run(const uint8_t *in, uint32_t nBlocks, int16_t *out)
    {
        uint32_t n = 0;
        switch (w.fmt) {
        case FMT_PCM:
        case FMT_FLOAT:
            return decodePcm(in, nBlocks, w, out);
        case FMT_IMA:
            for (uint32_t b = 0; b < nBlocks; b++)
                n += decodeImaBlock(in + b * w.blockAlign, w, out + n, tmp);
            return n;
        case FMT_GSM:
            for (uint32_t b = 0; b < nBlocks; b++)
                n += decodeGsmBlock(gsm, in + b * 65, out + n);
            return n;
        }
        return 0;
    }
};

} // namespace vocdec
