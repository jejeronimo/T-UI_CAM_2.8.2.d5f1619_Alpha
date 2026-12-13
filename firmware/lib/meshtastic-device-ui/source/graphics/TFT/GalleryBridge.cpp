// -----------------------------------------------------------------------------
// GalleryBridge — device-ui side of the "Gallery" Lua app (src/TDeckLua.cpp
// exposes these as sdcard.*/canvas.image/video.* to Lua; see apps/gallery/main.lua).
//
// Three jobs, all read-only w.r.t. the SD card:
//   1. tdeck_sd_list_dir()      - list a folder's contents (sdcard.list()).
//   2. tdeck_gallery_draw_image() - decode a JPEG/PNG/BMP file (canvas.image()),
//      scaled to fit, then copy the result into the Lua canvas buffer — see the
//      v2/v3 notes below for why it's a two-step copy rather than a direct draw.
//   3. tdeck_gallery_video_*()  - play a Motion-JPEG ".avi" (video.open/frame/close):
//      a tiny RIFF/AVI reader that walks 'movi' chunks and hands each frame's raw
//      JPEG bytes to the same decoder as #2. No audio, no real H.264/MP4 - the
//      T-Deck has no hardware video decoder, so this is genuinely the ceiling for
//      "video" on this chip. See apps/gallery/main.lua's header comment for the
//      ffmpeg command that produces a compatible file.
//
// DECODE INTO OUR OWN BUFFER, NEVER THE SHARED CANVAS DIRECTLY (2026-08-09, v2):
// v1 wrapped the Lua canvas' own PSRAM buffer in an LGFX_Sprite (via setBuffer())
// and had LovyanGFX decode straight into it. That showed real photos with correct
// shapes/edges but scrambled, noisy colors — camera JPEGs are 5MP/2MP, so fitting
// them into a 320x240 box asks LovyanGFX's JPEG path to downscale by ~8x, which
// hits its most aggressive (and least exercised) reduced-scale decode path, AND
// it means the decoder's affine/scaling code is writing into someone else's
// framebuffer with someone else's stride — two ways for this to go wrong at once,
// and no easy way to tell which one it was without a debugger on real hardware.
//
// v2 sidesteps BOTH at once: every decode (image or video frame) lands in a small
// buffer THIS FILE allocates and fully owns (tightly packed, no stride ambiguity),
// sized to keep the decoder's own downscale ratio gentle (see kOversample below —
// never lets a JPEG decode ask for more than ~3x-4x reduction). The result is then
// copied into the real canvas ourselves with a plain box-average loop: dumb, slow-
// ish, but exactly as trustworthy as every other canvas.* primitive in LuaApp.cpp,
// which all use this same "buf + row*stride + x" arithmetic directly.
//
// NO DATUM / NO CENTERING: LovyanGFX can center a scaled image inside a box via
// its `datum_t` parameter, but that type lives in a nested inline namespace this
// file doesn't otherwise touch, so — to keep this file boring and safe to compile
// without chasing namespace lookup — a source whose aspect ratio doesn't match the
// box sits flush top-left with plain black filling the rest (the scratch buffer is
// zeroed before decoding into it), rather than centered. Cosmetic only.
//
// READ THE WHOLE FILE FIRST, DECODE FROM RAM (2026-08-09, v3): v2's gentler downscale
// made zero visible difference — same photo, same scrambled colors, confirmed against
// the original file opening fine on a computer. So it was never a scale/quality issue;
// something about decoding was wrong. LovyanGFX's own file-streaming DataWrapper feeds
// the JPEG entropy decoder one read() call at a time as it goes; SdFat's FsFile::read()
// is allowed to return short even mid-file, which a streaming decoder may not expect —
// a single short read partway through desyncs the Huffman bitstream from that point on,
// and desynced JPEG very characteristically keeps rough structure (luma survives) while
// color turns to noise, which is exactly what was on screen. readWholeFile() below reads
// the entire file into PSRAM up front (looping until every byte is really in hand). v3
// still made zero difference either ("ça ne change rien du tout") — ruling out streaming
// desync too.
//
// BYPASS LOVYANGFX'S AFFINE SCALER FOR JPEG ENTIRELY (2026-08-09, v4): with build/deploy,
// the base canvas pipeline (camera's raw RGB565 preview is correct on the same screen),
// and file-streaming all ruled out, the actual problem file (photo_000005.jpg, sent by
// the user) was inspected directly. It uses 4:2:2 chroma subsampling (Y h=2,v=1) — an
// unusual, less-tested mode compared to the near-universal 4:2:0. The vendored decoder
// (lgfx/utility/lgfx_tjpgd.c, LovyanGFX's fork of ChaN's TJpgDec) was extracted and run
// standalone against this exact file, calling lgfx_jd_prepare()/lgfx_jd_decomp() directly
// and capturing its raw RGB888 MCU output — both at full resolution and at the aggressive
// 1/8 (div=3) scale the old code effectively used. Both came out perfectly correct. That
// clears the core decoder (Huffman/IDCT/YCbCr, including its 4:2:2 handling) completely.
//
// Every draw in this file, though, always asks LovyanGFX to SCALE the source to fit a box
// (w,h passed to drawJpg are essentially never the source's native size), which routes
// LGFXBase::draw_jpg through lgfx_jd_decomp(..., jpg_push_image_affine, div) rather than
// the simpler jpg_push_image — a general-purpose rotate+scale pixel copier, and the one
// piece of the pipeline the standalone test above never exercised (it reads MCU output
// straight from the decoder, before any LovyanGFX pixelcopy_t/affine writing). That's the
// remaining suspect, so this version removes it from the JPEG path entirely: instead of
// sprite.drawJpg(), decodeJpegDirect() below calls lgfx_jd_prepare()/lgfx_jd_decomp() the
// same way the standalone test did, with our own output callback doing a plain, exact
// RGB888->RGB565 conversion straight into a buffer THIS FILE owns — no pixelcopy_t, no
// affine transform, nothing between the decoder's own output and our framebuffer except a
// three-line per-pixel bit-pack. blitScratchToCanvas() (unchanged) still does the final
// box-average resize into the canvas, exactly as it did for v2/v3's scratch buffers.
// PNG/BMP are untouched (still via LGFX_Sprite::drawPng/drawBmp) — nothing has shown them
// to have this problem, and there's no reason to change working code.
//
// PERSISTENT BUFFERS, NOT MALLOC/FREE PER PHOTO (2026-08-09, v5): after v4 shipped, two
// new symptoms came back from real hardware: 5MP photos always say "Image illisible", and
// some 2MP photos that opened FINE the first time say the same thing the second time you
// open them. Both point at the same underlying cause rather than two bugs: v4 still did a
// fresh heap_caps_malloc() for the whole-file buffer AND the decode scratch buffer on
// EVERY SINGLE decode (every photo, every video frame), each a different size depending on
// the file. PSRAM allocators are not immune to fragmentation, and a pattern of "malloc a
// different size, free it, over and over" is exactly what causes it — free space can add up
// fine while still having no single contiguous block big enough for the next (bigger, or
// just unluckily-shaped) request. That failure is inherently state-dependent, not
// per-file — matching "worked once, then didn't" exactly, and made worse (more likely to
// simply never find a big enough block) the larger the request, matching 5MP failing
// outright. v5 allocates the file buffer and the decode scratch buffer ONCE each, sized to
// the largest this app will ever ask for, and reuses them for every photo, every video
// frame, and every thumbnail — nothing in this file calls heap_caps_malloc for these
// anymore after the first use, so there is nothing left to fragment. (If 5MP photos still
// fail after this, the cause is something else — the SD card's own arbitrary MAX file-size
// margin, or a genuine decode error specific to those files — and the fastest way to pin it
// down, same as the color bug, is to send one over directly.)
//
// STATEFUL VIEWER FOR ZOOM/PAN (2026-08-09, v5): zooming/panning naively by re-decoding the
// JPEG on every frame of a drag would be unusably slow (JPEG decode time is dominated by
// entropy-decoding the whole compressed bitstream, which div/scale does NOT skip — a "small"
// decode is not meaningfully faster than a full one). So tdeck_gallery_view_open() decodes
// ONCE into the shared persistent scratch buffer and remembers its real (possibly div-
// reduced) pixel size; tdeck_gallery_view_draw() just re-crops/re-averages that already-
// decoded buffer for each zoom/pan step — cheap enough to call on every drag event. Photo
// browsing and photo viewing are mutually exclusive UI states in apps/gallery/main.lua, so
// sharing one scratch buffer between thumbnails and the viewer is safe: nothing reads it
// across a mode switch without a fresh decode happening first.
//
// v6 made the session buffers free-on-app-close instead of forever (holding ~5MB permanently
// starved the rest of the firmware). v7/v8 added tdeck_gallery_last_error_code() and free/
// largest-PSRAM-block reporting so failures stop being guesswork. That reporting is what
// found THIS: on the user's actual hardware, free PSRAM at the point Gallery opens a photo
// is only ~828KB, with an ~815KB largest contiguous block — genuinely little free, not
// fragmentation (the two numbers are close together). v5's buffers (1.5MB file + 1.3MB
// scratch) can never fit that, regardless of how carefully they're managed.
//
// STREAM THE JPEG STRAIGHT FROM THE SD CARD, NO WHOLE-FILE BUFFER (2026-08-09, v9): the
// only reason v3 read the whole file into RAM before decoding was to avoid SdFat's
// FsFile::read() returning short mid-file and desyncing a STREAMING decoder's Huffman
// bitstream — a real risk with LovyanGFX's own file DataWrapper, which trusts single reads
// to be complete. But decodeJpegDirect()'s own read callback has controlled that contract
// since v4: it already loops internally (see jpegDirectRead/jpegFileRead below) until it
// truly has every byte the decoder asked for, or hits a real EOF. So a short SdFat read was
// never actually a problem once WE own the read callback — only LovyanGFX's did the naive
// single-read thing. decodeJpegDirectFromFile() below reads straight from an open FsFile
// with that same loop-until-satisfied discipline, for the actual dominant case here (photos
// off the camera are always JPEG) — which means the ~1.5MB file buffer simply isn't needed
// for photos at all anymore, freeing that whole budget for the scratch buffer instead. PNG/
// BMP (rare — nothing on this camera ever produces them; only other files that happen to be
// on the card) keep the small whole-file-buffer path, since LGFX_Sprite::drawPng/drawBmp
// only take a memory pointer, not a streaming callback — but with a much smaller cap now
// that it doesn't have to share a budget with JPEG's file buffer too.
//
// v9 ADDENDUM — READ-AHEAD BUFFER: TJpgDec asks its input function for a fixed 512 bytes
// (JD_SZBUF) at a time. Read straight off the SD card at that granularity, EVERY one of
// those requests is its own SD access — likely a meaningful chunk of the ~5s/photo cost
// reported after this shipped (see the v10 note below), versus the old whole-file-in-RAM
// version's handful of large reads. jpegFileRead()'s sJpegReadAhead buffer refills 8KB at a
// time instead, so a ~1MB file costs ~128 SD reads, not ~2000 — memory-cheap (one small
// static buffer, not PSRAM) without bringing back the whole-file allocation v9 removed.
//
// THUMBNAIL PIXEL CACHE ON THE SD CARD (2026-08-09, v10): with photos finally decoding
// correctly, the next problem showed up: a full JPEG entropy-decode of a multi-hundred-KB
// camera photo takes ~5 SECONDS on this hardware, and — since it's one synchronous native
// call from Lua's on_tick — blocks everything else (touch, redraws) for that whole time.
// Worse, apps/gallery/main.lua's "one thumbnail per tick" pacing only spaces OUT the
// blocking, it doesn't remove it, and nothing was cached, so leaving the app and coming
// back re-paid the full cost for every photo, every time.
//
// The entropy-decode cost is unavoidable for the FULL-SIZE source file (see the v9 note —
// div doesn't skip it), but a THUMBNAIL doesn't need the full-size file's worth of decoding
// more than once, ever. readThumbCache()/writeThumbCache() below store the tiny (e.g.
// 24x24 = 1152 bytes) final RGB565 pixels tdeck_gallery_draw_image() already computes for a
// thumbnail-sized request, as a raw (uncompressed — no encoder available/needed for
// something this small) file next to the source photo, under a hidden ".thumbs" folder
// (sdcard.list() already skips dot-prefixed entries, so it won't show up as a "file" in the
// browser). The cache filename encodes the source file's size alongside its name and the
// requested WxH, so replacing a photo (almost always a different size) naturally misses
// the old cache instead of showing a stale thumbnail. First view of a folder still pays the
// ~5s/photo cost (nothing can avoid that first decode) — but every view after that, in this
// session or any future one, is a small file read instead of a JPEG decode: near-instant.
//
// SCREEN-SIZE PREVIEW CACHE + LAZY FULL-RES ON ZOOM (2026-08-09, v11): even with thumbnails
// cached, opening a photo full-screen or swiping to the next one still paid a fresh ~3-5s
// decode every time, because tdeck_gallery_view_open() always decoded at the FULL zoom
// budget (kMaxScratchW/H, 640x480) whether or not the user was ever going to zoom in. Most
// of the time they're just browsing at 1.0x (320x240, the screen's own size) — no reason to
// pay for pixels that get thrown away in blitScratchRegionToCanvas's box-average anyway.
//
// v11 adds a SECOND cache tier alongside the existing icon cache: a 320x240 ("kPreviewW/H")
// raw-pixel cache, written via writePreviewCache() the same places a thumbnail already gets
// generated (draw_image()'s cache-miss path — i.e. list scrolling already pre-warms this for
// any photo you've scrolled past — AND view_open()'s own cache-miss path, so even a photo
// opened before its list thumbnail finished still gets cached for next time). view_open()
// checks this cache FIRST: a hit is one small SD read, no JPEG decode at all. Zooming in
// (tdeck_gallery_view_draw(), zoom > 1.0) on a preview-only view triggers exactly one real
// full-resolution decode on demand — paying the ~3-5s cost only when the user actually asks
// to see more detail, never just to browse past a photo. writePreviewCache() resamples row-
// by-row straight to the SD file instead of needing a second ~150KB buffer — PSRAM here is
// too tight (see the v9 note: ~815KB largest free block measured) to spare one. Trade-off:
// this roughly doubles the SD space thumbnails already use per photo (an extra ~150KB/photo
// for the 320x240 cache, vs a few KB for the small icon) — worth mentioning since it adds up
// over a large photo library, but SD cards are typically GBs and this is still much smaller
// than the source JPEGs themselves.
//
// SIMD-DECODED PREVIEWS (2026-08-10, v12): TJpgDec's entropy decode is the dominant cost
// (see v9/v10) and is genuinely unavoidable with that decoder — but Espressif ships
// `esp_new_jpeg`, a SIMD-optimized codec for the S3 that decodes the same 640x480 image in
// their own published benchmarks in ~50ms and a 1920x1080 in ~270-300ms, vs. the several
// SECONDS TJpgDec takes here. `lib/esp_new_jpeg/` (vendored: prebuilt `libesp_new_jpeg.a`
// per chip + headers — Espressif doesn't ship this codec as portable C source, only as a
// binary) is linked in for the t-deck-tft build ONLY (see the -L/-l flags and
// ESP_NEW_JPEG_AVAILABLE define in variants/esp32s3/t-deck/platformio.ini's [env:t-deck-tft]
// — every other env in this repo never sees it).
//
// The real catch: unlike TJpgDec here, esp_new_jpeg has no streaming-read callback — it
// needs the WHOLE compressed file sitting in one RAM buffer before it can decode anything
// (jpeg_dec_io_t.inbuf/inbuf_len are set once, not refilled). That's exactly the "read the
// whole file first" approach v9 deliberately moved away from, because it doesn't fit this
// device's ~815KB largest-contiguous-PSRAM-block ceiling for anything but small files. So
// decodeJpegFastPreview() below is used ONLY to build/refresh the 320x240 preview cache
// (small, bounded output — see kPreviewW/H), checks ACTUAL free PSRAM right before
// attempting it (heap_caps_get_largest_free_block, not a guessed constant — this budget
// shifts depending on whether persistentScratch() happens to be allocated yet this
// session), and simply declines (falls back to decodeJpegDirectFromFile(), unchanged,
// always safe regardless of file size) whenever the file wouldn't fit alongside the output
// buffer right now.
//
// ZOOM DECODE INTO persistentScratch() DIRECTLY (2026-08-10, v13): the zoom-triggered full-
// resolution decode (view_draw()'s upgrade path, up to 640x480) originally stayed on TJpgDec
// unconditionally, because combining a fresh ~600KB output buffer with a whole-file input
// buffer would eat essentially the entire PSRAM budget for most real camera JPEGs. But that
// second output buffer was never actually necessary — persistentScratch() is already
// exactly 640x480 in size and already resident. decodeJpegFastPreview() now accepts an
// optional destBuf so this call can write straight into persistentScratch() instead of
// allocating a second buffer, which roughly DOUBLES the compressed-file-size the real-time
// budget check can accept (only fileSize + slack has to fit, not fileSize + outBytes +
// slack). Large full-resolution camera JPEGs (multi-MB) still won't fit and fall back to the
// unconditionally-safe TJpgDec path exactly as before — no regression — but smaller/
// downscaled files now get the ~50-300ms esp_new_jpeg speed instead of the ~3-5s TJpgDec
// entropy-decode cost. persistentScratch() itself was switched to a 16-byte aligned
// allocation for this (heap_caps_aligned_alloc — S3 SIMD requires 16-byte alignment on its
// output buffer; harmless for TJpgDec/LGFX's other uses of the same buffer).
// -----------------------------------------------------------------------------
#include "util/ILog.h" // v6 (2026-08-20) — LOG_INFO for the background-decode diagnostics below
#include "graphics/common/SdCard.h" // SDFs (SdFs) — must come before LovyanGFX.hpp, see note above
#include <LovyanGFX.hpp>
#include <lgfx/utility/lgfx_tjpgd.h> // lgfx_jd_prepare/lgfx_jd_decomp — see v4 note above
#include <Arduino.h>                // millis() — v14 read/decode split timing diag, same idiom as
                                    // StopwatchApp.cpp/TFTView_320x240_patched.cpp in this same dir
#include <cstdio>
#include <cstring>
#include <esp_heap_caps.h>
#include <strings.h> // strcasecmp
#include <freertos/FreeRTOS.h> // v22: background (second-core) thumbnail decode task, see the
#include <freertos/task.h>     // long note above tdeck_gallery_prewarm_thumb()
#include <freertos/semphr.h>
#include "GalleryJpegEnc.h" // 2026-11-20: streaming JPEG encoder for the viewer's "Convert" button

#if ESP_NEW_JPEG_AVAILABLE
#include "esp_jpeg_dec.h" // lib/esp_new_jpeg — v12, t-deck-tft only, see header note above
#endif

// Bridge into LuaApp.cpp: the canvas.* frame buffer, shared rather than duplicated.
extern "C" bool tdeck_ui_canvas_raw(uint16_t **outBuf, int32_t *outW, int32_t *outH, uint32_t *outStridePx);

namespace
{

bool endsWithNoCase(const char *s, const char *suffix)
{
    size_t ls = strlen(s), lf = strlen(suffix);
    if (lf > ls)
        return false;
    return strcasecmp(s + (ls - lf), suffix) == 0;
}

// Clip a requested (x,y,w,h) box to the canvas' real, visible size. Every entry point
// below goes through this so a careless caller (or a stale coordinate from a resized
// app) can never ask LovyanGFX to draw outside the buffer it was just handed.
bool clipToCanvas(int32_t cw, int32_t ch, int &x, int &y, int &w, int &h)
{
    if (x < 0) { w += x; x = 0; }
    if (y < 0) { h += y; y = 0; }
    if (x >= cw || y >= ch || w <= 0 || h <= 0)
        return false;
    if (x + w > cw)
        w = cw - x;
    if (y + h > ch)
        h = ch - y;
    return w > 0 && h > 0;
}

// Shared size caps (v5): one buffer of each of these sizes is allocated lazily on first
// use and reused for every decode within the SAME Gallery session — see the v5 header
// note. v6 (2026-08-09): these are no longer held forever. Holding ~5MB of PSRAM
// permanently from the app's first photo view onward left too little free for the rest
// of the firmware on real hardware — every photo started failing ("Image illisible"),
// worse than the fragmentation bug v5 set out to fix. tdeck_gallery_release_buffers()
// (called from tdeck_lua_app_stop(), i.e. whenever ANY app — not just Gallery — closes)
// frees both and resets the pointers to null, so persistentFileBuf()/persistentScratch()
// transparently re-allocate the next time Gallery is opened. Within one session this is
// exactly as fragmentation-proof as before (one allocation, reused for every photo you
// look at); between sessions the memory goes back to the rest of the device.
// v9: resized around the real measured budget (~828KB free / ~815KB largest block on the
// user's actual hardware — see the v9 header note). kMaxScratchW/H is now the ONLY thing
// JPEG decodes need at once (no more simultaneous file buffer — see
// decodeJpegDirectFromFile()), so it gets the lion's share: 640x480 is 2x the screen's
// 320x240 in each dimension (crisp up to 2.0x zoom — matches ZOOM_LEVELS' new max in
// main.lua: 640/2=320, 480/2=240, exactly native at the top step) at ~600KB, comfortably
// under the ~815KB ceiling with real margin. kMaxFileBufBytes now only serves the PNG/BMP
// path (which DOES still need file buffer + scratch at once, since LGFX_Sprite::drawPng/
// drawBmp only take a memory pointer) — see tdeck_gallery_view_open()'s PNG/BMP branch,
// which deliberately asks for a SMALLER scratch region there specifically so the two don't
// have to compete for the same ~800KB at once.
constexpr int32_t kMaxScratchW = 640, kMaxScratchH = 480;       // ~600KB RGB565 — JPEG's whole budget
constexpr uint32_t kMaxFileBufBytes = 350 * 1024;               // PNG/BMP only now — see above

// File-scope (not function-local) so tdeck_gallery_release_buffers() can free and null
// them out too — see the v6 note above.
uint8_t *gFileBuf = nullptr;
uint16_t *gScratchBuf = nullptr;

uint8_t *persistentFileBuf()
{
    if (!gFileBuf)
        gFileBuf = (uint8_t *)heap_caps_malloc(kMaxFileBufBytes, MALLOC_CAP_SPIRAM);
    return gFileBuf;
}

uint16_t *persistentScratch()
{
    if (!gScratchBuf) {
        // v13: 16-byte aligned (not just heap_caps_malloc's default alignment) so
        // decodeJpegFastPreview() can hand this buffer straight to esp_new_jpeg as its
        // output — the S3's SIMD path requires 16-byte alignment (see esp_jpeg_dec.h /
        // jpeg_calloc_align usage elsewhere in this file). Harmless for every other use of
        // this buffer (TJpgDec, LGFX blits) — a stricter alignment never hurts a reader.
        gScratchBuf =
            (uint16_t *)heap_caps_aligned_alloc(16, (size_t)kMaxScratchW * kMaxScratchH * 2, MALLOC_CAP_SPIRAM);
        if (!gScratchBuf) // extremely unlikely, but stay safe if the aligned allocator ever declines
            gScratchBuf = (uint16_t *)heap_caps_malloc((size_t)kMaxScratchW * kMaxScratchH * 2, MALLOC_CAP_SPIRAM);
    }
    return gScratchBuf;
}

// v22: dedicated buffers for the background (second-core) thumbnail decode — see the long
// safety note above tdeck_gallery_prewarm_thumb() near the bottom of this file for why these
// must be completely separate from jpegPool()/persistentScratch() above (both of which the
// MAIN core keeps using concurrently for its own decodes) rather than sharing them.
//
// 256x192 (~96KB PSRAM) is deliberately far below kMaxScratchW/H (640x480, ~600KB): this
// buffer has to coexist with persistentScratch(), which is very likely ALREADY resident by
// the time this ever runs (the background job only ever starts in Gallery's "view" mode,
// and opening a photo to get there already allocates persistentScratch() for the viewer
// itself) — see the real-time free-block check in tdeck_gallery_prewarm_thumb(). 256x192
// still comfortably covers TJpgDec's most aggressive scale step (div=3, 1/8) for every
// resolution tier this app's camera actually produces (even the full 2048x1536 3MP tier
// divides down to exactly 256x192 at that step).
constexpr int32_t kBgScratchW = 256, kBgScratchH = 192; // ~96KB RGB565

static uint8_t *sBgJpegPool = nullptr; // RAM interne 24 Ko — rendu par tdeck_gallery_release_buffers()
uint8_t *bgJpegPool()
{
    if (!sBgJpegPool)
        sBgJpegPool = (uint8_t *)heap_caps_malloc(24576, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    return sBgJpegPool;
}

static uint16_t *sBgScratchBuf = nullptr; // PSRAM ~96 Ko — rendu par tdeck_gallery_release_buffers()
uint16_t *bgScratchBuf()
{
    uint16_t *&buf = sBgScratchBuf;
    if (!buf)
        buf = (uint16_t *)heap_caps_aligned_alloc(16, (size_t)kBgScratchW * kBgScratchH * 2, MALLOC_CAP_SPIRAM); // 16-byte aligned: esp_new_jpeg (S3) needs it
    if (!buf)
        buf = (uint16_t *)heap_caps_malloc((size_t)kBgScratchW * kBgScratchH * 2, MALLOC_CAP_SPIRAM);
    return buf;
}

// ---- last-error reporting (v7) ---------------------------------------------------
// Three rounds of "Image illisible" with no more detail than that isn't a debuggable loop.
// This records WHICH step failed so the Lua side can show something more useful than a
// single generic message, and so the next report back says exactly what to fix instead of
// another guess. See tdeck_gallery_last_error() near the bottom of this file.
enum GalleryError {
    kErrNone = 0,
    kErrBadPath = 1,
    kErrOutOfMemory = 2,   // persistentFileBuf()/persistentScratch() couldn't allocate
    kErrFileOpen = 3,      // SDFs.open() failed — missing file, bad path, card issue
    kErrFileTooBig = 4,    // bigger than kMaxFileBufBytes
    kErrFileShortRead = 5, // read() returned less than the file's reported size
    kErrJpegHeader = 6,    // lgfx_jd_prepare() rejected it (not a JPEG it understands)
    kErrJpegDecode = 7,    // lgfx_jd_decomp() failed partway through
    kErrUnsupportedFormat = 8, // extension isn't .jpg/.jpeg/.png/.bmp
    kErrPngBmpDecode = 9,  // LGFX_Sprite::drawPng/drawBmp failed
};
GalleryError gLastError = kErrNone;
int gLastJdResult = -1;    // raw JRESULT from lgfx_jd_prepare/decomp when gLastError is kErrJpegHeader/kErrJpegDecode
uint32_t gLastFileSize = 0; // the file's actual size, set whenever kErrFileTooBig fires

// v12: which path the last JPEG preview decode actually took — 0 = pixel cache hit (no
// decode at all), 1 = esp_new_jpeg (fast path), 2 = TJpgDec streaming fallback (either
// ESP_NEW_JPEG_AVAILABLE isn't defined for this build, or decodeJpegFastPreview() declined
// because the file wouldn't fit in free PSRAM right now, or it failed outright). Exists
// purely so apps/gallery/main.lua can show which path ran instead of us guessing from
// timing numbers alone — see tdeck_gallery_last_decode_mode() near the bottom of this file.
int gLastDecodeMode = 0;

// v14: split timing for the LAST decodeJpegFastPreview() call — SD read of the whole
// compressed file vs. the actual esp_new_jpeg decode itself. Added after v13's SD-write
// batching fix still left first-time photo views/thumbnails at ~1-2s despite the fast
// decoder reporting success: the remaining cost had to be somewhere, and unlike TJpgDec
// (which streams from SD DURING decode, overlapping I/O with CPU work), esp_new_jpeg's
// whole-file-in-RAM requirement means the file read and the decode happen strictly one
// after the other, so a slow SD card shows up as pure added latency instead of being
// hidden behind the decode. These numbers let apps/gallery/main.lua show the actual split
// instead of guessing which one dominates.
uint32_t gLastReadMs = 0;
uint32_t gLastDecodeMs = 0;

// Reads the WHOLE file into the persistent file buffer (see persistentFileBuf() / the v6
// header note — one fixed-size buffer, reused every call for the whole Gallery session, so
// there is nothing left for repeated decodes to fragment). Loops on read() rather than
// trusting one call to return everything — SdFat's FsFile::read() is allowed to hand back
// less than asked for a single call even mid-file, and LovyanGFX's own file-streaming
// DataWrapper (which feeds the JPEG entropy decoder incrementally, one read() call per
// internal buffer refill) trusted single reads to be complete. That mismatch was the cause
// of the colour corruption seen with the original (file-streaming) version of this
// function: a short read mid-JPEG desyncs the Huffman-coded bitstream from there on —
// structure/edges can survive that (luma is redundant), colour rarely does, which matched
// exactly what was seen on real photos. Decoding from a complete in-memory copy sidesteps
// the question entirely.
bool readWholeFile(const char *path, uint8_t **outBuf, uint32_t *outLen)
{
    *outBuf = nullptr;
    *outLen = 0;
    uint8_t *buf = persistentFileBuf();
    if (!buf) {
        gLastError = kErrOutOfMemory;
        return false;
    }
    FsFile f = SDFs.open(path, O_RDONLY);
    if (!f) {
        gLastError = kErrFileOpen;
        return false;
    }
    uint32_t size = (uint32_t)f.fileSize();
    if (size == 0 || size > kMaxFileBufBytes) { // bigger than any file this app expects to open
        f.close();
        gLastError = kErrFileTooBig;
        gLastFileSize = size;
        return false;
    }
    uint32_t got = 0;
    while (got < size) {
        int n = f.read(buf + got, size - got);
        if (n <= 0)
            break; // real EOF/error — stop; caller sees a short buffer via *outLen
        got += (uint32_t)n;
    }
    f.close();
    if (got != size) {
        gLastError = kErrFileShortRead; // truncated read — don't hand a partial JPEG/PNG/BMP to the decoder
        return false;
    }
    *outBuf = buf;
    *outLen = size;
    return true;
}

// Decode a PNG or BMP `path` into a freshly black-filled, tightly-packed scratch buffer
// of exactly sw x sh pixels, scaled to fit inside it. JPEG is NOT handled here — see
// decodeJpegDirect() below and the v4 header note for why JPEG gets its own path that
// bypasses LGFX_Sprite entirely. The scratch buffer is entirely ours (allocated by the
// caller); LovyanGFX never touches the shared canvas in this function, and (see
// readWholeFile() above) never streams from the SD card mid-decode either: the whole
// source file is read up front, then decoded from RAM.
bool decodePngOrBmpToScratch(const char *path, uint16_t *scratch, int32_t sw, int32_t sh)
{
    uint8_t *fileBuf = nullptr;
    uint32_t fileLen = 0;
    if (!readWholeFile(path, &fileBuf, &fileLen)) // now the persistent buffer — see v5 note
        return false;

    lgfx::LGFX_Sprite sprite;
    sprite.setBuffer(scratch, sw, sh, 16); // 16 = RGB565; sw is BOTH the logical width and
                                            // the real row stride here — WE chose this buffer's
                                            // layout, so there's no padding to second-guess.
    sprite.fillScreen(0); // black backdrop for any letterboxing (aspect ratio mismatch)

    bool ok = false;
    if (endsWithNoCase(path, ".png"))
        ok = sprite.drawPng(fileBuf, fileLen, 0, 0, sw, sh, 0, 0, 0.0f, 0.0f);
    else if (endsWithNoCase(path, ".bmp"))
        ok = sprite.drawBmp(fileBuf, fileLen, 0, 0, sw, sh, 0, 0, 0.0f, 0.0f);
    // else: not a format we handle here — ok stays false
    if (!ok)
        gLastError = kErrPngBmpDecode;
    return ok; // fileBuf is the shared persistent buffer now — nothing to free
}

// ---- Direct JPEG decode, bypassing LovyanGFX's affine scaler (v4) -------------------
// Calls the vendored TJpgDec decoder (lgfx_jd_prepare/lgfx_jd_decomp) exactly the way the
// standalone diagnostic harness did against the user's actual problem file — same two
// functions, same calling convention — and does the RGB888->RGB565 conversion ourselves,
// straight into a buffer this file owns. No pixelcopy_t, no jpg_push_image_affine.
//
// The output buffer is sized to the decoder's OWN natural (width>>div, height>>div) for
// whichever div (0..3, i.e. 1/1, 1/2, 1/4, 1/8) is the largest scale that still keeps the
// result within (maxW, maxH) — mirrors the old kOversample budget, just computed from the
// decoder's real output size instead of an assumed one. blitScratchToCanvas() then box-
// averages that into the caller's target box, same as it always has.
struct JpegDirectCtx {
    const uint8_t *fileBuf;
    uint32_t fileLen;
    uint32_t filePos;
    uint16_t *scratch;
    int32_t scratchW;
    int32_t scratchH;
    // 2026-10-29 (background thumbnails only; 0 / nullptr = unused, the main-core paths
    // value-initialise this struct so they behave exactly as before):
    //  - decim: extra nearest-neighbour decimation on top of the decoder's own 1/1..1/8 scale.
    //    Needed because a big photo (e.g. 12MP from a phone: 4000x3000 -> 500x375 even at 1/8)
    //    is still larger than the small background scratch buffer; the old code memset()
    //    the full 500x375 area into a 256x192 buffer = ~280KB heap overflow -> random reboots.
    //  - beat: written with millis() on every read/output call, so the timeout can tell
    //    "slow but progressing" from "really hung".
    int32_t decim;
    volatile uint32_t *beat;
};

uint32_t jpegDirectRead(void *dev, uint8_t *buf, uint32_t len)
{
    auto *ctx = (JpegDirectCtx *)dev;
    if (ctx->beat)
        *ctx->beat = millis();
    uint32_t avail = ctx->fileLen - ctx->filePos;
    uint32_t n = len < avail ? len : avail;
    if (buf && n)
        memcpy(buf, ctx->fileBuf + ctx->filePos, n);
    ctx->filePos += n;
    return n;
}

// bitmap is packed RGB888 (JD_FORMAT==0 in lgfx_tjpgd.h), 3 bytes/pixel, row-major within
// the rect — exactly what the standalone harness's out_cb captured and wrote out as a
// (correct) .ppm. We do the same per-pixel read, just packing to RGB565 into our scratch
// buffer instead of writing a file.
uint32_t jpegDirectOutput(void *dev, void *bitmap, JRECT *rect)
{
    auto *ctx = (JpegDirectCtx *)dev;
    const uint8_t *src = (const uint8_t *)bitmap;
    int32_t left = (int32_t)rect->left, top = (int32_t)rect->top;
    int32_t bw = (int32_t)rect->right - left + 1;
    int32_t bh = (int32_t)rect->bottom - top + 1;
    if (ctx->beat) {
        uint32_t nowMs = millis();
        *ctx->beat = nowMs;
        // 2026-10-30 : only the background thumbnail decode has `beat`. It now runs at priority 1 (see
        // bgDecodeEnsureTask) and yields 1 tick every 40 ms here, so core 0's idle task still runs (task
        // watchdog stays fed) while the decode gets ~all the CPU instead of half of it.
        static uint32_t sLastYieldMs = 0;
        if (nowMs - sLastYieldMs >= 40) {
            sLastYieldMs = nowMs;
            vTaskDelay(1);
        }
    }
    const int32_t k = ctx->decim > 1 ? ctx->decim : 1; // 1 = no extra decimation (main-core paths)

    for (int32_t yy = 0; yy < bh; yy++) {
        int32_t dy = top + yy;
        if (k > 1) {
            if (dy % k)
                continue;
            dy /= k;
        }
        if (dy < 0 || dy >= ctx->scratchH)
            continue;
        uint16_t *dstRow = ctx->scratch + (size_t)dy * ctx->scratchW;
        const uint8_t *srcRow = src + (size_t)yy * bw * 3;
        for (int32_t xx = 0; xx < bw; xx++) {
            int32_t dx = left + xx;
            if (k > 1) {
                if (dx % k)
                    continue;
                dx /= k;
            }
            if (dx < 0 || dx >= ctx->scratchW)
                continue;
            uint8_t r = srcRow[xx * 3 + 0];
            uint8_t g = srcRow[xx * 3 + 1];
            uint8_t b = srcRow[xx * 3 + 2];
            dstRow[dx] = (uint16_t)(((r & 0xF8) << 8) | ((g & 0xFC) << 3) | (b >> 3));
        }
    }
    return 1; // non-zero = keep going; JDR_INTR only happens if this returns 0
}

// TJpgDec's own scratch pool for Huffman/quantization tables + its IDCT work buffer.
// Independent of image size (bounded by MCU/block counts, not pixel dimensions) — 24KB
// was comfortably enough for the 1600x1200 4:2:2 test file with room to spare. Lazily
// allocated once and kept for the life of the app; sz_pool in lgfxJdec is a uint16_t,
// so this MUST stay under 65536.
//
// v11 perf fix: this is the single hottest structure during decode — every Huffman
// symbol lookup and every IDCT/output pixel touches it — so it now comes from INTERNAL
// SRAM (MALLOC_CAP_INTERNAL) instead of PSRAM. PSRAM on the S3 is external, over
// OSPI, with meaningfully higher access latency than internal SRAM; for a buffer this
// hot, that latency was very likely a real chunk of the ~3-5s decode times reported.
// 24KB comfortably fits in internal SRAM. Falls back to PSRAM only if internal alloc
// somehow fails (should not happen at this size), so we degrade instead of crashing.
static uint8_t *sJpegPool = nullptr; // RAM interne 24 Ko — rendu par tdeck_gallery_release_buffers()
uint8_t *jpegPool()
{
    uint8_t *&pool = sJpegPool;
    if (!pool) {
        pool = (uint8_t *)heap_caps_malloc(24576, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
        if (!pool)
            pool = (uint8_t *)heap_caps_malloc(24576, MALLOC_CAP_SPIRAM);
    }
    return pool;
}

// Decodes a JPEG already sitting in RAM (fileBuf/fileLen) into `scratch` (the caller's
// buffer — v5: always the shared persistentScratch(), tightly packed, dw as its row
// stride) at the decoder's natural output size for whichever div (0..3) keeps that size
// within (maxW, maxH). *outW/*outH come back as that REAL size — not necessarily maxW/maxH
// — for the caller (tdeck_gallery_draw_image / tdeck_gallery_video_frame /
// tdeck_gallery_view_open) to hand to blitScratchToCanvas()/tdeck_gallery_view_draw().
bool decodeJpegDirect(const uint8_t *fileBuf, uint32_t fileLen, uint16_t *scratch, int32_t *outW, int32_t *outH,
                      int32_t maxW, int32_t maxH)
{
    uint8_t *pool = jpegPool();
    if (!pool || !scratch || !fileBuf || fileLen == 0) {
        gLastError = pool ? kErrBadPath : kErrOutOfMemory;
        return false;
    }

    JpegDirectCtx ctx{};
    ctx.fileBuf = fileBuf;
    ctx.fileLen = fileLen;
    ctx.filePos = 0;

    lgfxJdec jd;
    memset(&jd, 0, sizeof(jd));
    JRESULT r = lgfx_jd_prepare(&jd, jpegDirectRead, pool, (uint_fast16_t)24576, &ctx);
    if (r != JDR_OK) {
        gLastError = kErrJpegHeader;
        gLastJdResult = (int)r;
        return false;
    }

    int div = 0;
    int32_t dw = jd.width, dh = jd.height;
    while (div < 3 && (dw > maxW || dh > maxH)) {
        div++;
        dw = jd.width >> div;
        dh = jd.height >> div;
    }
    if (dw < 1)
        dw = 1;
    if (dh < 1)
        dh = 1;

    memset(scratch, 0, (size_t)dw * dh * 2); // edge MCUs at the image border may not fully cover it

    ctx.scratch = scratch;
    ctx.scratchW = dw;
    ctx.scratchH = dh;

    // filePos was advanced while lgfx_jd_prepare read the header — that's fine, jd_decomp
    // continues from wherever jd.dptr/dpend left off via the same infunc/ctx.
    JRESULT rd = lgfx_jd_decomp(&jd, jpegDirectOutput, (uint_fast8_t)div);
    if (rd != JDR_OK) {
        gLastError = kErrJpegDecode;
        gLastJdResult = (int)rd;
        return false;
    }

    *outW = dw;
    *outH = dh;
    return true;
}

// ---- Streaming variant (v9) — no whole-file buffer, reads straight off the SD card ----
// Same decoder, same calling convention as decodeJpegDirect() above, but the read callback
// pulls bytes directly from an open FsFile instead of a RAM copy — see the v9 header note
// for why this is safe (WE control the read loop's "keep asking until satisfied or real
// EOF" contract, unlike LovyanGFX's own file DataWrapper). This is what
// tdeck_gallery_draw_image()/tdeck_gallery_view_open() use for .jpg/.jpeg now; the in-RAM
// decodeJpegDirect() above is kept for video frames, which are already necessarily in RAM
// (extracted one MJPEG chunk at a time from inside the .avi container).
constexpr uint32_t kReadAheadSize = 8192;
// 2026-11-19 : etait un tableau statique (8 Ko de RAM interne en permanence, meme sans ouvrir Gallery).
// Maintenant alloue a la demande en PSRAM et rendu a la fermeture (tdeck_gallery_release_buffers()).
static uint8_t *sJpegReadAheadP = nullptr;
static inline void *galleryPsramAlloc(size_t n)
{
    void *p = heap_caps_malloc(n, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!p)
        p = heap_caps_malloc(n, MALLOC_CAP_8BIT);
    return p;
}
static inline uint8_t *jpegReadAheadBuf()
{
    if (!sJpegReadAheadP)
        sJpegReadAheadP = (uint8_t *)galleryPsramAlloc(kReadAheadSize);
    return sJpegReadAheadP;
}
#define sJpegReadAhead (jpegReadAheadBuf())

struct JpegFileCtx {
    FsFile *file;
    uint16_t *scratch;
    int32_t scratchW;
    int32_t scratchH;
    uint32_t raLen; // valid bytes currently sitting in sJpegReadAhead
    uint32_t raPos; // read position within those valid bytes
    // v22: origin (in the JPEG's own native pixel coordinates) of what scratch/scratchW/H
    // actually represent — 0,0 (the default) means "scratch starts at the image's own
    // top-left", i.e. exactly the old behavior, so every existing caller is unaffected.
    // decodeJpegRoiFromFile() below sets these to decode a native-resolution WINDOW rather
    // than the whole image — see its own comment.
    int32_t cropX = 0, cropY = 0;
};

uint32_t jpegFileRead(void *dev, uint8_t *buf, uint32_t len)
{
    auto *ctx = (JpegFileCtx *)dev;
    if (!buf) {
        // TJpgDec's "skip len bytes of stream" convention (used while walking past segments
        // it doesn't care about). Drop whatever's still buffered first, then seek the file
        // directly for the rest — cheaper than reading-and-discarding either way.
        uint32_t bufferedLeft = ctx->raLen - ctx->raPos;
        if (len <= bufferedLeft) {
            ctx->raPos += len;
            return len;
        }
        ctx->raPos = ctx->raLen; // drain the buffer
        ctx->file->seekCur((int32_t)(len - bufferedLeft));
        return len;
    }

    uint32_t got = 0;
    while (got < len) {
        if (ctx->raPos >= ctx->raLen) {
            int n = ctx->file->read(sJpegReadAhead, kReadAheadSize); // one bigger SD read...
            if (n <= 0)
                break; // real EOF/error
            ctx->raLen = (uint32_t)n;
            ctx->raPos = 0;
        }
        uint32_t avail = ctx->raLen - ctx->raPos; // ...served out in whatever chunks the decoder asks for
        uint32_t take = (len - got) < avail ? (len - got) : avail;
        memcpy(buf + got, sJpegReadAhead + ctx->raPos, take);
        ctx->raPos += take;
        got += take;
    }
    return got;
}

// Identical pixel-format handling to jpegDirectOutput() above (RGB888 -> RGB565), just
// reading ctx->scratch/scratchW/scratchH off the file-based context struct instead.
// v22: subtracts ctx->cropX/cropY before bounds-checking/writing — 0,0 for every existing
// caller (unchanged behavior), non-zero for decodeJpegRoiFromFile()'s windowed decode.
uint32_t jpegFileOutput(void *dev, void *bitmap, JRECT *rect)
{
    auto *ctx = (JpegFileCtx *)dev;
    const uint8_t *src = (const uint8_t *)bitmap;
    int32_t left = (int32_t)rect->left, top = (int32_t)rect->top;
    int32_t bw = (int32_t)rect->right - left + 1;
    int32_t bh = (int32_t)rect->bottom - top + 1;

    for (int32_t yy = 0; yy < bh; yy++) {
        int32_t dy = top + yy - ctx->cropY;
        if (dy < 0 || dy >= ctx->scratchH)
            continue;
        uint16_t *dstRow = ctx->scratch + (size_t)dy * ctx->scratchW;
        const uint8_t *srcRow = src + (size_t)yy * bw * 3;
        for (int32_t xx = 0; xx < bw; xx++) {
            int32_t dx = left + xx - ctx->cropX;
            if (dx < 0 || dx >= ctx->scratchW)
                continue;
            uint8_t r = srcRow[xx * 3 + 0];
            uint8_t g = srcRow[xx * 3 + 1];
            uint8_t b = srcRow[xx * 3 + 2];
            dstRow[dx] = (uint16_t)(((r & 0xF8) << 8) | ((g & 0xFC) << 3) | (b >> 3));
        }
    }
    return 1;
}

bool decodeJpegDirectFromFile(const char *path, uint16_t *scratch, int32_t *outW, int32_t *outH, int32_t maxW,
                              int32_t maxH)
{
    uint8_t *pool = jpegPool();
    if (!pool || !scratch) {
        gLastError = kErrOutOfMemory;
        return false;
    }

    FsFile f = SDFs.open(path, O_RDONLY);
    if (!f) {
        gLastError = kErrFileOpen;
        return false;
    }

    JpegFileCtx ctx{};
    ctx.file = &f;

    lgfxJdec jd;
    memset(&jd, 0, sizeof(jd));
    JRESULT r = lgfx_jd_prepare(&jd, jpegFileRead, pool, (uint_fast16_t)24576, &ctx);
    if (r != JDR_OK) {
        f.close();
        gLastError = kErrJpegHeader;
        gLastJdResult = (int)r;
        return false;
    }

    int div = 0;
    int32_t dw = jd.width, dh = jd.height;
    while (div < 3 && (dw > maxW || dh > maxH)) {
        div++;
        dw = jd.width >> div;
        dh = jd.height >> div;
    }
    if (dw < 1)
        dw = 1;
    if (dh < 1)
        dh = 1;

    memset(scratch, 0, (size_t)dw * dh * 2);

    ctx.scratch = scratch;
    ctx.scratchW = dw;
    ctx.scratchH = dh;

    JRESULT rd = lgfx_jd_decomp(&jd, jpegFileOutput, (uint_fast8_t)div);
    f.close();
    if (rd != JDR_OK) {
        gLastError = kErrJpegDecode;
        gLastJdResult = (int)rd;
        return false;
    }

    *outW = dw;
    *outH = dh;
    return true;
}

// v22: like decodeJpegDirectFromFile() above, but decodes at the JPEG's NATIVE resolution
// (div=0, always — never downscaled) and keeps only the pixels inside
// [cropX,cropX+cropW) x [cropY,cropY+cropH), in the image's OWN native pixel coordinates —
// everything else still gets decoded (JPEG's entropy stream is sequential, earlier rows
// can't be skipped) but is simply never written anywhere.
//
// WHY THIS EXISTS: kMaxScratchW/H (640x480, ~600KB) is already this app's whole PSRAM
// decode budget (see the header note above persistentScratch()), so the existing zoom path
// (decodeJpegFastPreview/decodeJpegDirectFromFile targeting the WHOLE image scaled to fit
// that buffer) can never show more real detail than 640x480 pixels' worth, spread across
// the ENTIRE photo — for a high-resolution capture with small text in it, that ceiling can
// land well short of legible, even once zoomed in (confirmed against a real photo: text
// readable when zoomed on a computer, still pixelated at this app's old zoom ceiling).
// Decoding a smaller WINDOW at full native resolution instead trades "the whole photo
// visible" for "this specific area at true pixel detail" — same ~600KB buffer, same
// decode-time cost as before (entropy decoding, not the output/IDCT step, is what
// dominates decode time — see the v11 header note above — so skipping DCT downscale
// doesn't meaningfully change how long this takes versus the existing full-image decode).
//
// Used by tdeck_gallery_view_draw()'s top zoom tier — see its own "native detail" note.
// 2026-10-30: `div` = JPEG scale step (0 = native, 1 = 1/2); cropX/Y/W/H are then in that
// scaled space (the decoder reports output rects already scaled), so nothing else changes.
bool decodeJpegRoiFromFile(const char *path, uint16_t *scratch, int32_t cropX, int32_t cropY, int32_t cropW,
                           int32_t cropH, int div = 0)
{
    uint8_t *pool = jpegPool();
    if (!pool || !scratch)
        return false;

    FsFile f = SDFs.open(path, O_RDONLY);
    if (!f)
        return false;

    JpegFileCtx ctx{};
    ctx.file = &f;

    lgfxJdec jd;
    memset(&jd, 0, sizeof(jd));
    JRESULT r = lgfx_jd_prepare(&jd, jpegFileRead, pool, (uint_fast16_t)24576, &ctx);
    if (r != JDR_OK) {
        f.close();
        return false;
    }

    memset(scratch, 0, (size_t)cropW * cropH * 2);
    ctx.scratch = scratch;
    ctx.scratchW = cropW;
    ctx.scratchH = cropH;
    ctx.cropX = cropX;
    ctx.cropY = cropY;

    JRESULT rd = lgfx_jd_decomp(&jd, jpegFileOutput, (uint_fast8_t)div); // div 0 = native, 1 = half
    f.close();
    return rd == JDR_OK;
}

// v15: header-only parse (lgfx_jd_prepare stops right after the JPEG header, well before
// the — expensive — entropy-coded pixel data) to get a photo's REAL native pixel size,
// regardless of which pixel path ends up serving view_open() (preview cache hit, fast
// esp_new_jpeg decode, or the TJpgDec fallback — none of those currently hand back the
// undivided/unscaled size). Used to show the actual capture resolution (apps/gallery/
// main.lua maps this back to "1MP"/"2MP"/"3MP" against the Photo app's known capture
// sizes) — see tdeck_gallery_last_image_dims() near the bottom of this file. Cheap: a
// header parse reads at most a few KB, nowhere near a full decode.
bool readJpegNativeDims(const char *path, int32_t *outW, int32_t *outH)
{
    uint8_t *pool = jpegPool();
    if (!pool)
        return false;
    FsFile f = SDFs.open(path, O_RDONLY);
    if (!f)
        return false;
    JpegFileCtx ctx{};
    ctx.file = &f;
    lgfxJdec jd;
    memset(&jd, 0, sizeof(jd));
    JRESULT r = lgfx_jd_prepare(&jd, jpegFileRead, pool, (uint_fast16_t)24576, &ctx);
    f.close();
    if (r != JDR_OK)
        return false;
    if (outW)
        *outW = (int32_t)jd.width;
    if (outH)
        *outH = (int32_t)jd.height;
    return true;
}

// Resamples the (cropX,cropY,cropW,cropH) region of a scratch buffer (row stride
// srcStride) into the (x,y,w,h) box of the real canvas, via a plain box average (every
// destination pixel is the mean of the source pixels that map to it) — smoother than
// nearest-neighbour, and simple enough to trust without a debugger. cropW==w && cropH==h
// degenerates to an exact per-pixel copy (the video path). blitScratchToCanvas() below is
// just this with the crop set to the whole buffer — kept as a separate name because most
// call sites (photo thumbnails, video frames, PNG/BMP) don't care about cropping at all.
void blitScratchRegionToCanvas(const uint16_t *scratch, int32_t srcStride, int32_t cropX, int32_t cropY,
                               int32_t cropW, int32_t cropH, uint16_t *canvasBuf, uint32_t stridePx, int x, int y,
                               int w, int h)
{
    int32_t cropRight = cropX + cropW, cropBottom = cropY + cropH;
    for (int dy = 0; dy < h; dy++) {
        int sy0 = cropY + (int)((int64_t)dy * cropH / h);
        int sy1 = cropY + (int)((int64_t)(dy + 1) * cropH / h);
        if (sy1 <= sy0)
            sy1 = sy0 + 1;
        if (sy1 > cropBottom)
            sy1 = cropBottom;

        uint16_t *dstRow = canvasBuf + (size_t)(y + dy) * stridePx + x;
        for (int dx = 0; dx < w; dx++) {
            int sx0 = cropX + (int)((int64_t)dx * cropW / w);
            int sx1 = cropX + (int)((int64_t)(dx + 1) * cropW / w);
            if (sx1 <= sx0)
                sx1 = sx0 + 1;
            if (sx1 > cropRight)
                sx1 = cropRight;

            uint32_t rs = 0, gs = 0, bs = 0, n = 0;
            for (int sy = sy0; sy < sy1; sy++) {
                const uint16_t *srcRow = scratch + (size_t)sy * srcStride;
                for (int sx = sx0; sx < sx1; sx++) {
                    uint16_t p = srcRow[sx];
                    rs += (p >> 11) & 0x1F;
                    gs += (p >> 5) & 0x3F;
                    bs += p & 0x1F;
                    n++;
                }
            }
            dstRow[dx] = n ? (uint16_t)(((rs / n) << 11) | ((gs / n) << 5) | (bs / n)) : 0;
        }
    }
}

void blitScratchToCanvas(const uint16_t *scratch, int32_t sw, int32_t sh, uint16_t *canvasBuf, uint32_t stridePx,
                         int x, int y, int w, int h)
{
    blitScratchRegionToCanvas(scratch, sw, 0, 0, sw, sh, canvasBuf, stridePx, x, y, w, h);
}

// v15: rotation-aware variant, used by the photo viewer's rotate feature (apps/gallery/
// main.lua) — rotation: 0 = none, 1 = 90 CW, 2 = 180, 3 = 270 CW (= 90 CCW). Unlike the
// unrotated path above, which always stretches to fill (x,y,w,h) exactly (fine since every
// photo this app produces is 4:3, matching the 320x240 viewer box), a 90/270 rotation swaps
// the source's effective aspect ratio relative to that box — so this letterboxes instead of
// stretching: the whole box is cleared to black, then the largest rectangle that preserves
// the ROTATED aspect ratio is drawn centered inside it. 180 keeps the box exactly as before
// (same aspect either way), just samples the source back-to-front on both axes.
//
// New, not yet exercised on real hardware — the coordinate mapping was worked out on paper
// (see the code comment mapping for each case) rather than tested against an actual rotated
// photo. Report back if a rotated photo looks mirrored/shifted rather than cleanly rotated.
void blitScratchRegionToCanvasRotated(const uint16_t *scratch, int32_t srcStride, int32_t cropX, int32_t cropY,
                                      int32_t cropW, int32_t cropH, uint16_t *canvasBuf, uint32_t stridePx, int x,
                                      int y, int w, int h, int rotation)
{
    if (rotation == 0) {
        blitScratchRegionToCanvas(scratch, srcStride, cropX, cropY, cropW, cropH, canvasBuf, stridePx, x, y, w, h);
        return;
    }

    if (rotation == 2) {
        // 180: same box/aspect as unrotated — just read the source back-to-front on both axes.
        int32_t cropRight = cropX + cropW, cropBottom = cropY + cropH;
        for (int dy = 0; dy < h; dy++) {
            int sy = cropBottom - 1 - (int)((int64_t)dy * cropH / h);
            if (sy < cropY) sy = cropY;
            if (sy >= cropBottom) sy = cropBottom - 1;
            uint16_t *dstRow = canvasBuf + (size_t)(y + dy) * stridePx + x;
            const uint16_t *srcRow = scratch + (size_t)sy * srcStride;
            for (int dx = 0; dx < w; dx++) {
                int sx = cropRight - 1 - (int)((int64_t)dx * cropW / w);
                if (sx < cropX) sx = cropX;
                if (sx >= cropRight) sx = cropRight - 1;
                dstRow[dx] = srcRow[sx];
            }
        }
        return;
    }

    // 90 (rotation==1) or 270 (rotation==3): output aspect = cropH:cropW (swapped). Fit the
    // largest rectangle with that aspect inside (w,h), centered; everything outside it in
    // the box stays black (letterbox bars).
    int64_t fitW = w, fitH = (int64_t)w * cropW / cropH;
    if (fitH > h) {
        fitH = h;
        fitW = (int64_t)h * cropH / cropW;
    }
    if (fitW < 1) fitW = 1;
    if (fitH < 1) fitH = 1;
    int offX = x + (int)((w - fitW) / 2);
    int offY = y + (int)((h - fitH) / 2);

    for (int dy = 0; dy < h; dy++) {
        uint16_t *dstRow = canvasBuf + (size_t)(y + dy) * stridePx + x;
        for (int dx = 0; dx < w; dx++)
            dstRow[dx] = 0; // letterbox bars
    }

    for (int64_t dy = 0; dy < fitH; dy++) {
        for (int64_t dx = 0; dx < fitW; dx++) {
            int sx, sy;
            if (rotation == 1) { // 90 CW
                sx = cropX + (int)((int64_t)dy * cropW / fitH);
                sy = cropY + (cropH - 1) - (int)((int64_t)dx * cropH / fitW);
            } else { // 270 CW (90 CCW)
                sx = cropX + (cropW - 1) - (int)((int64_t)dy * cropW / fitH);
                sy = cropY + (int)((int64_t)dx * cropH / fitW);
            }
            if (sx < cropX) sx = cropX;
            if (sx >= cropX + cropW) sx = cropX + cropW - 1;
            if (sy < cropY) sy = cropY;
            if (sy >= cropY + cropH) sy = cropY + cropH - 1;
            canvasBuf[(size_t)(offY + dy) * stridePx + (offX + dx)] = scratch[(size_t)sy * srcStride + sx];
        }
    }
}

// ---- Stateful photo viewer (v5) — decode once, redraw cheaply for zoom/pan --------
// See the v5 header note. tdeck_gallery_view_open() decodes `path` once into the shared
// persistentScratch(); tdeck_gallery_view_draw() (called on every zoom/pan step) only
// re-crops/re-averages that already-decoded buffer — no file I/O, no JPEG decode.
struct GalleryViewState {
    bool valid = false;
    int32_t natW = 0, natH = 0; // real size of whatever's currently sitting in persistentScratch()
    int32_t origW = 0, origH = 0; // v15: the photo's REAL native pixel size (header-parse only,
                                   // see readJpegNativeDims) — independent of natW/natH, which is
                                   // whatever got DECODED (preview-sized or full-res). 0,0 if unknown
                                   // (header parse failed, or the file isn't a JPEG).
    // v11: true if that buffer is only the cheap 320x240 preview (see kPreviewW/H below),
    // not a real full-resolution decode — view_draw() upgrades to a real decode the first
    // time zoom > 1.0 is actually requested. path is remembered so that upgrade decode
    // doesn't need Lua to pass it back in.
    bool isPreview = false;
    bool upgradeFailed = false; // set once an in-session upgrade attempt fails, so view_draw
                                 // doesn't retry a doomed decode on every subsequent drag frame
    // v22: true if persistentScratch() currently holds a NATIVE-resolution WINDOW (via
    // decodeJpegRoiFromFile()), not a whole-image decode — see the "native detail" note on
    // tdeck_gallery_view_draw(). winX/winY/winW/winH describe that window's position/size in
    // the photo's own native pixel coordinates (origW/origH above).
    bool nativeDetail = false;
    bool nativeDetailFailed = false; // same "don't retry every frame" idea as upgradeFailed
    int32_t winX = 0, winY = 0, winW = 0, winH = 0;
    // 2026-10-30: JPEG scale step of the current window: 0 = native 1:1, 1 = half resolution.
    // winX/winY/winW/winH are expressed in THAT scaled space (origW>>winDiv x origH>>winDiv).
    int winDiv = 0;
    // v23: cached once per view_open() (readJpegExifOrientation180() does a small SD read,
    // no need to repeat it every draw call). See the native-detail block in
    // tdeck_gallery_view_draw() for why the windowed decode needs this handled specially
    // (whole-buffer paths just call applyExifFlipIfNeeded() directly instead).
    bool exifFlip180 = false;
    char path[200] = {0};
};
GalleryViewState gView;

// ---- Thumbnail / preview pixel cache (v10 icons, v11 screen-size previews) --------
constexpr int32_t kIconMaxDim = 64;         // headroom above main.lua's current ICON=24 — how
                                             // draw_image() decides "this looks like a list icon"
constexpr int32_t kPixelCacheMaxDim = 320;  // shared safety cap inside readThumbCache()/
                                             // writeThumbCache() — covers icons AND previews
constexpr int32_t kPreviewW = 320, kPreviewH = 240; // v11: screen-size preview cache — see header note
// v19/v21: MUST match apps/gallery/main.lua's ICON constant exactly — used by
// tdeck_gallery_delete() (to find the right cache file to remove) and
// tdeck_gallery_prewarm_thumb() (to warm the exact cache draw_image() will later look for).
constexpr int32_t kIconThumbW = 24, kIconThumbH = 24;
// 2026-11-19 : tableau statique (8 Ko de RAM interne permanente) -> PSRAM a la demande.
static uint16_t *sThumbCacheBufP = nullptr;
static inline uint16_t *thumbCacheBuf()
{
    if (!sThumbCacheBufP)
        sThumbCacheBufP = (uint16_t *)galleryPsramAlloc((size_t)kIconMaxDim * kIconMaxDim * 2);
    return sThumbCacheBufP;
}
#define sThumbCacheBuf (thumbCacheBuf())

// v14: writePreviewCache() used to f.write() one row (640 bytes) at a time — 240 separate SD
// writes per photo. Measured on the user's actual hardware: this, not the JPEG decode itself,
// turned out to be the real ~2s cost (thumbnails reported the FAST esp_new_jpeg path yet still
// took ~2s — Espressif's own benchmark for a decode this size is under 300ms). Batching rows
// into fewer, bigger writes cuts the SD call count ~16x. 16 rows x kPreviewW x 2 bytes = 10KB,
// small static buffer (same "plain static, no PSRAM needed" idiom as sThumbCacheBuf above) —
// NOT the ~150KB full-frame buffer the v11 note already ruled out on PSRAM grounds.
constexpr int32_t kPreviewWriteBatchRows = 16;
static uint16_t *sPreviewRowBatchP = nullptr; // 10 Ko, etait statique en RAM interne
static inline uint16_t *previewRowBatchBuf()
{
    if (!sPreviewRowBatchP)
        sPreviewRowBatchP = (uint16_t *)galleryPsramAlloc((size_t)kPreviewW * kPreviewWriteBatchRows * 2);
    return sPreviewRowBatchP;
}
#define sPreviewRowBatch (previewRowBatchBuf())

uint32_t fileSizeOf(const char *path)
{
    FsFile f = SDFs.open(path, O_RDONLY);
    if (!f)
        return 0;
    uint32_t size = (uint32_t)f.fileSize();
    f.close();
    return size;
}

// "<dir>/.thumbs/<name>.<srcSize>.<w>x<h>.raw" — srcSize in the filename means replacing a
// photo (almost always a different byte size) naturally misses the old cache instead of
// showing a stale thumbnail, without needing to compare mtimes (not reliably available on
// FAT here). Dot-prefixed, so sdcard.list() (which skips '.' entries) never shows it as a
// browsable "file". Returns false (leaving *out untouched) if `path` doesn't look like an
// absolute SD path — callers should treat that as "no cache", not an error.
bool buildThumbCachePath(const char *path, uint32_t srcSize, int32_t w, int32_t h, char *out, size_t outSize)
{
    const char *slash = strrchr(path, '/');
    if (!slash)
        return false;
    const char *name = slash + 1;
    size_t dirLen = (size_t)(slash - path); // 0 for a root-level file ("/x.jpg") — fine, see below
    char dir[160];
    if (dirLen >= sizeof(dir))
        return false;
    memcpy(dir, path, dirLen);
    dir[dirLen] = 0;
    // 2026-10-30 : le cache "apercu plein ecran" (320x240) porte le suffixe "q" (qualite). Les anciens
    // apercus (« 320x240.raw ») venaient souvent d'un decodage 256x192 ETIRE ou d'une reduction
    // grossiere du codec rapide -> flous ; ils sont simplement ignores et regeneres en meilleure qualite.
    // Marqueurs d'echec (1x1) : suffixe "v2" -> les marqueurs ecrits par le chemin rapide defaillant
    // (points d'exclamation rouges) sont ignores, ces photos sont simplement retentees.
    const char *tag = (w == kPreviewW && h == kPreviewH) ? "q" : (w == 1 && h == 1) ? "v2" : "";
    int n = snprintf(out, outSize, "%s/.thumbs/%s.%u.%dx%d%s.raw", dir, name, (unsigned)srcSize, (int)w, (int)h, tag);
    return n > 0 && (size_t)n < outSize;
}

// v23: companion to insertExifOrientation180() in esp32s3_ov3660_uart_camera.ino — the
// camera board's software 180-degree flip used to be a real pixel rotation applied to every
// single capture (rotate180InPlace() + a JPEG decode/re-encode round trip), which turned out
// on real hardware to be both slow (~5s/photo) and to produce visibly wrong colors. It's now
// a cheap EXIF Orientation tag instead — no pixels touched on the camera board at all. This
// function is the T-Deck side of that: it reads back just that one tag, so Gallery can apply
// the SAME flip itself, cheaply, on the decoded pixel buffer (a plain in-RAM reversal, no
// different in cost from the rotate180InPlace() the camera board no longer needs to do).
//
// Deliberately NOT a general EXIF parser — it checks for the EXACT byte layout
// insertExifOrientation180() always writes (fixed offsets, little-endian, one IFD0 entry).
// Anything else (a photo imported from elsewhere, a JPEG with a different/no EXIF segment,
// a future firmware that writes EXIF differently) safely returns false — "no flip needed" —
// rather than trying to guess. Reads at most 38 bytes from the file, no decode involved.
//
// 2026-10-29: replaced by a small GENERAL parser (exifFindOrientation() below) so that the same
// code reads the tag whatever wrote it: this camera's old fixed-layout tag, a phone's full EXIF,
// or the tag Gallery itself writes when you press "Rotate" and leave the photo (see
// tdeck_gallery_rotate_file()). Orientation values map to clockwise quarter turns:
// 1 -> 0, 6 -> 1 (90 CW), 3 -> 2 (180), 8 -> 3 (270 CW); mirrored values are ignored (-> 0).
uint16_t exifRd16(const uint8_t *p, bool le)
{
    return le ? (uint16_t)(p[0] | (p[1] << 8)) : (uint16_t)((p[0] << 8) | p[1]);
}
uint32_t exifRd32(const uint8_t *p, bool le)
{
    return le ? ((uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24))
              : (((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | (uint32_t)p[3]);
}

struct ExifOrient {
    bool hasTag = false;
    bool le = true;
    uint32_t valuePos = 0; // absolute file offset of the 2-byte SHORT value (for in-place patching)
    int steps = 0;         // clockwise quarter turns
};

// Walks the JPEG's leading marker segments looking for APP1/Exif -> IFD0 -> tag 0x0112.
// Returns true only if the tag was found (then `out` is filled). Reads a few dozen bytes.
bool exifFindOrientation(FsFile &f, ExifOrient &out)
{
    out = ExifOrient();
    uint8_t b[4];
    if (!f.seekSet(0) || f.read(b, 2) != 2 || b[0] != 0xFF || b[1] != 0xD8)
        return false;
    uint32_t pos = 2;
    for (int seg = 0; seg < 12; seg++) {
        if (!f.seekSet(pos) || f.read(b, 4) != 4 || b[0] != 0xFF)
            return false;
        uint8_t marker = b[1];
        if (marker == 0xDA || marker == 0xD9)
            return false; // reached image data without finding an orientation tag
        uint32_t len = ((uint32_t)b[2] << 8) | b[3];
        if (len < 2)
            return false;
        if (marker == 0xE1 && len >= 16) {
            uint8_t hdr[14]; // "Exif\0\0" + 8-byte TIFF header
            if (f.read(hdr, 14) == 14 && memcmp(hdr, "Exif\0\0", 6) == 0 &&
                ((hdr[6] == 'I' && hdr[7] == 'I') || (hdr[6] == 'M' && hdr[7] == 'M'))) {
                bool le = hdr[6] == 'I';
                uint32_t tiff = pos + 4 + 6; // file offset of the TIFF header
                uint32_t ifd0 = exifRd32(hdr + 10, le);
                uint8_t cnt[2];
                if (ifd0 >= 8 && f.seekSet(tiff + ifd0) && f.read(cnt, 2) == 2) {
                    uint16_t n = exifRd16(cnt, le);
                    if (n > 64)
                        n = 64;
                    for (uint16_t i = 0; i < n; i++) {
                        uint8_t e[12];
                        uint32_t entryPos = tiff + ifd0 + 2 + 12u * i;
                        if (!f.seekSet(entryPos) || f.read(e, 12) != 12)
                            break;
                        if (exifRd16(e, le) == 0x0112 && exifRd16(e + 2, le) == 3) {
                            uint16_t v = exifRd16(e + 8, le);
                            out.hasTag = true;
                            out.le = le;
                            out.valuePos = entryPos + 8;
                            out.steps = v == 3 ? 2 : v == 6 ? 1 : v == 8 ? 3 : 0;
                            return true;
                        }
                    }
                }
            }
        }
        pos += 2 + len;
    }
    return false;
}

int readJpegExifRotationSteps(const char *path)
{
    FsFile f = SDFs.open(path, O_RDONLY);
    if (!f)
        return 0;
    ExifOrient eo;
    bool ok = exifFindOrientation(f, eo);
    f.close();
    return (ok && eo.hasTag) ? eo.steps : 0;
}

bool readJpegExifOrientation180(const char *path)
{
    return readJpegExifRotationSteps(path) == 2;
}

// 2026-10-30: quarter turns (1 = 90 CW, 3 = 270 CW) to apply when drawing a LIST ICON for this
// photo, 0 otherwise. 180 is already baked into the decoded pixels by applyExifFlipIfNeeded().
// The full-screen preview cache deliberately stays UNrotated for 90/270: the viewer applies that
// rotation itself as a display transform (sdcard.exif_rotation() in Lua) — rotating the cached
// preview too would turn it twice. Before this, a 90/270 "Rotate" regenerated the icon from the
// same unrotated pixels, so the thumbnail never changed (only 180 did).
int exifIconRotation(const char *path)
{
    int s = readJpegExifRotationSteps(path);
    return (s == 1 || s == 3) ? s : 0;
}

// v23: if `path` carries the 180-orientation EXIF tag, reverses the just-decoded buffer
// (w*h pixels, tightly packed) in place — same trick as the camera board's now-removed
// rotate180InPlace(), just applied here instead. Call this ONCE, right after decoding and
// BEFORE writing anything to the pixel cache (writeThumbCache()/writePreviewCache()), so
// cached files already contain correctly-oriented pixels and cache HITS never need to
// re-check EXIF.
void applyExifFlipIfNeeded(const char *path, uint16_t *buf, int32_t w, int32_t h)
{
    if (!buf || w <= 0 || h <= 0)
        return;
    if (!readJpegExifOrientation180(path))
        return;
    size_t count = (size_t)w * (size_t)h;
    size_t i = 0, j = count - 1;
    while (i < j) {
        uint16_t tmp = buf[i];
        buf[i] = buf[j];
        buf[j] = tmp;
        i++;
        j--;
    }
}

// dst must hold at least w*h uint16_t's. Fails (returns false) on any mismatch — wrong
// size, short read, whatever — treating "cache looks off" exactly like "no cache": fall
// back to a real decode rather than risk showing garbage pixels.
bool readThumbCache(const char *path, int32_t w, int32_t h, uint16_t *dst)
{
    if (w > kPixelCacheMaxDim || h > kPixelCacheMaxDim)
        return false;
    uint32_t srcSize = fileSizeOf(path);
    if (!srcSize)
        return false;
    char cachePath[220];
    if (!buildThumbCachePath(path, srcSize, w, h, cachePath, sizeof(cachePath)))
        return false;
    FsFile f = SDFs.open(cachePath, O_RDONLY);
    if (!f)
        return false;
    uint32_t expect = (uint32_t)w * (uint32_t)h * 2;
    if ((uint32_t)f.fileSize() != expect) {
        f.close();
        return false;
    }
    uint32_t got = 0;
    uint8_t *p = (uint8_t *)dst;
    while (got < expect) {
        int n = f.read(p + got, expect - got);
        if (n <= 0)
            break;
        got += (uint32_t)n;
    }
    f.close();
    return got == expect;
}

// Best-effort: a failure here (SD full, folder can't be created, whatever) just means the
// next view of this photo decodes again instead of hitting the cache — never worth failing
// the draw that's already succeeded over.
//
// v14: knownSrcSize lets a caller that already paid for one fileSizeOf(path) open (e.g.
// decodeJpegFastPreview() already reads the source file's size to size its buffers) pass it
// straight through instead of this function opening+closing the SAME source file again just
// to ask its size a second time. 0 (default) means "don't know it, look it up yourself" —
// every existing call site keeps working unchanged.
void writeThumbCache(const char *path, int32_t w, int32_t h, const uint16_t *src, uint32_t knownSrcSize = 0)
{
    if (w > kPixelCacheMaxDim || h > kPixelCacheMaxDim)
        return;
    uint32_t srcSize = knownSrcSize ? knownSrcSize : fileSizeOf(path);
    if (!srcSize)
        return;
    char cachePath[220];
    if (!buildThumbCachePath(path, srcSize, w, h, cachePath, sizeof(cachePath)))
        return;

    char dirPath[220];
    const char *slash = strrchr(cachePath, '/');
    if (!slash)
        return;
    size_t dl = (size_t)(slash - cachePath);
    if (dl >= sizeof(dirPath))
        return;
    memcpy(dirPath, cachePath, dl);
    dirPath[dl] = 0;
    if (!SDFs.exists(dirPath))
        SDFs.mkdir(dirPath);

    FsFile f = SDFs.open(cachePath, O_WRONLY | O_CREAT | O_TRUNC);
    if (!f)
        return;
    f.write((const uint8_t *)src, (size_t)w * (size_t)h * 2);
    f.close();
}

// v5 (2026-08-20) : marqueur "echec definitif" pour une photo dont le decodage JPEG a
// vraiment echoue (pas juste "pas encore essaye" ou "manque de PSRAM en ce moment", qui sont
// des echecs TEMPORAIRES qu'on veut reessayer plus tard). Avant ce marqueur,
// tdeck_gallery_prewarm_thumb() retentait le MEME decodage voue a l'echec a chaque fois que ce
// fichier repassait dans la rotation, indefiniment — et cote Lua, renderPendingThumbnail()
// affichait le sablier pour toujours sur ce slot puisque sdcard.thumb_ready() ne devenait
// jamais vrai. Symptome signale par l'utilisateur : des vignettes qui "n'arrivent pas a se
// generer", probablement des photos importees d'ailleurs (telephone, autre appareil) en JPEG
// PROGRESSIF — un format que ni TJpgDec ni esp_new_jpeg ne savent decoder (seul le JPEG
// "baseline" sequentiel est supporte ; c'est d'ailleurs le seul type que cette camera produit
// elle-meme, via fmt2jpg/le pipeline materiel, d'ou l'observation "seulement les photos qui ne
// viennent pas de cette camera"). Reutilise readThumbCache()/writeThumbCache() avec w=h=0 —
// un fichier de 0 octet est un marqueur valide et bon marche (aucune donnee de vignette a
// stocker), et ca beneficie gratuitement de toute la logique .thumbs/mkdir deja testee.
// 2026-10-29 : marker is now a 1x1 pixel file (".1x1.raw", 2 bytes) instead of the old 0x0
// (".0x0.raw"). Deliberate: the old 4-second timeout wrongly wrote 0x0 markers for photos that
// were merely slow to decode — those stale markers are now simply ignored (different name), so
// those photos get a fresh attempt without the user having to clean the .thumbs folders.
bool readThumbFailMarker(const char *path)
{
    return readThumbCache(path, 1, 1, sThumbCacheBuf);
}
void writeThumbFailMarker(const char *path, uint32_t knownSrcSize = 0)
{
    writeThumbCache(path, 1, 1, sThumbCacheBuf, knownSrcSize);
}

// v11: like writeThumbCache() above, but resamples `scratch` (srcW x srcH, tightly packed —
// whatever a full decode just produced) DOWN to exactly (dstW, dstH) first, one destination
// row at a time, then writes to the cache file in BATCHES of kPreviewWriteBatchRows rows (v14
// — see that constant's note: one row per f.write() call was the actual ~2s bottleneck, not
// the JPEG decode). A full (dstW x dstH) buffer would still cost ~150KB of PSRAM we don't
// have spare (see the v9 header note — ~815KB largest free block measured); the small
// per-batch static buffer avoids that without going back to one write per row. Same
// box-average math as blitScratchRegionToCanvas, just writing to a file instead of the
// canvas. Best-effort, same as writeThumbCache(). knownSrcSize: see the v14 note on
// writeThumbCache() above — same idea, same default (0 = look it up).
void writePreviewCache(const char *path, const uint16_t *scratch, int32_t srcW, int32_t srcH, int32_t dstW,
                       int32_t dstH, uint32_t knownSrcSize = 0)
{
    if (dstW > kPreviewW || dstH > kPreviewH || srcW <= 0 || srcH <= 0 || dstW <= 0 || dstH <= 0)
        return;
    uint32_t srcSize = knownSrcSize ? knownSrcSize : fileSizeOf(path);
    if (!srcSize)
        return;
    char cachePath[220];
    if (!buildThumbCachePath(path, srcSize, dstW, dstH, cachePath, sizeof(cachePath)))
        return;

    char dirPath[220];
    const char *slash = strrchr(cachePath, '/');
    if (!slash)
        return;
    size_t dl = (size_t)(slash - cachePath);
    if (dl >= sizeof(dirPath))
        return;
    memcpy(dirPath, cachePath, dl);
    dirPath[dl] = 0;
    if (!SDFs.exists(dirPath))
        SDFs.mkdir(dirPath);

    FsFile f = SDFs.open(cachePath, O_WRONLY | O_CREAT | O_TRUNC);
    if (!f)
        return;

    int32_t batched = 0; // rows currently sitting in sPreviewRowBatch, not yet flushed
    for (int32_t dy = 0; dy < dstH; dy++) {
        int32_t sy0 = (int32_t)((int64_t)dy * srcH / dstH);
        int32_t sy1 = (int32_t)((int64_t)(dy + 1) * srcH / dstH);
        if (sy1 <= sy0)
            sy1 = sy0 + 1;
        if (sy1 > srcH)
            sy1 = srcH;

        uint16_t *rowBuf = sPreviewRowBatch + (size_t)batched * dstW;
        for (int32_t dx = 0; dx < dstW; dx++) {
            int32_t sx0 = (int32_t)((int64_t)dx * srcW / dstW);
            int32_t sx1 = (int32_t)((int64_t)(dx + 1) * srcW / dstW);
            if (sx1 <= sx0)
                sx1 = sx0 + 1;
            if (sx1 > srcW)
                sx1 = srcW;

            uint32_t rs = 0, gs = 0, bs = 0, n = 0;
            for (int32_t sy = sy0; sy < sy1; sy++) {
                const uint16_t *srcRow = scratch + (size_t)sy * srcW;
                for (int32_t sx = sx0; sx < sx1; sx++) {
                    uint16_t p = srcRow[sx];
                    rs += (p >> 11) & 0x1F;
                    gs += (p >> 5) & 0x3F;
                    bs += p & 0x1F;
                    n++;
                }
            }
            rowBuf[dx] = n ? (uint16_t)(((rs / n) << 11) | ((gs / n) << 5) | (bs / n)) : 0;
        }
        batched++;

        // v14: flush once the batch buffer is full, or on the very last row (so a dstH not
        // evenly divisible by kPreviewWriteBatchRows still writes its final partial batch).
        if (batched == kPreviewWriteBatchRows || dy == dstH - 1) {
            f.write((const uint8_t *)sPreviewRowBatch, (size_t)batched * (size_t)dstW * 2);
            batched = 0;
        }
    }
    f.close();
}

#if ESP_NEW_JPEG_AVAILABLE
// v12: fast preview decode via Espressif's SIMD-optimized esp_new_jpeg codec — see the
// header note above for why this exists and its real constraint (needs the whole
// compressed file in RAM at once, unlike TJpgDec here). Decodes straight to (targetW,
// targetH) via the codec's own `scale` feature (must be multiples of 8 — see
// esp_jpeg_dec.h) so the output buffer stays small and bounded, never the full 640x480
// budget. Checks ACTUAL free PSRAM right now (not a guessed constant) before attempting
// anything, and returns false — not an error, just "declined" — if it wouldn't
// comfortably fit; gLastError is NOT set in that case so the caller's normal
// decodeJpegDirectFromFile() fallback error path stays the one the user sees on a REAL
// failure.
//
// v13 (2026-08-10): optional destBuf/destCapBytes — when provided, the decode writes
// STRAIGHT into that caller-owned buffer instead of allocating a fresh jpeg_calloc_align()'d
// one. Why this matters: tdeck_gallery_view_draw()'s zoom-upgrade decode (640x480, ~600KB)
// used to be the one case where trying esp_new_jpeg would have needed the whole compressed
// file PLUS a second ~600KB output buffer on top of the ~600KB persistentScratch() that's
// already resident — on this device's ~815KB largest-contiguous-block ceiling that budget
// essentially never clears, so the zoom path stayed on TJpgDec unconditionally (see the old
// v12 note below). Writing directly into persistentScratch() (already sized exactly
// kMaxScratchW x kMaxScratchH, i.e. always big enough for any target this app ever asks for)
// removes that second buffer from the equation entirely, roughly DOUBLING the file size the
// real-time budget check can accept. It's still bounded by the compressed file fitting in
// whatever's left after persistentScratch() — large full-resolution camera JPEGs (multi-MB)
// still won't fit and will decline exactly as before, falling back to the always-safe
// TJpgDec path with no regression — but smaller files (screenshots, downscaled exports, more
// modestly-sized camera photos) now get the ~50-300ms esp_new_jpeg speed instead of paying
// the ~3-5s entropy-decode cost. destBuf must be 16-byte aligned (S3 requirement — see
// persistentScratch()'s v13 aligned allocation) and at least destCapBytes wide enough for
// targetW*targetH*2; when destBuf is used the caller retains ownership (this function never
// frees it, on success or decline). outFileSize (v14, optional): the source file's byte size,
// already read to size this call's own buffers — handing it back lets the caller pass it into
// writeThumbCache()/writePreviewCache() instead of those functions opening the same source
// file again just to ask its size a second (and third) time.
bool decodeJpegFastPreview(const char *path, int32_t targetW, int32_t targetH, uint16_t **outBuf, int32_t *outW,
                           int32_t *outH, uint16_t *destBuf = nullptr, uint32_t destCapBytes = 0,
                           uint32_t *outFileSize = nullptr)
{
    *outBuf = nullptr;
    uint32_t fileSize = fileSizeOf(path);
    if (!fileSize)
        return false; // let the caller's own file-open attempt produce the real error

    int32_t scaleW = targetW - (targetW % 8);
    int32_t scaleH = targetH - (targetH % 8);
    if (scaleW <= 0 || scaleH <= 0)
        return false;
    uint32_t outBytes = (uint32_t)scaleW * (uint32_t)scaleH * 2; // RGB565
    bool useCallerBuf = destBuf != nullptr && destCapBytes >= outBytes;

    // Real-time check, not a guessed constant: this budget shifts a lot depending on
    // whether persistentScratch() (~600KB) happens to already be allocated this session —
    // see the header note. kSlack covers the codec's own internal working buffers plus
    // general heap fragmentation headroom. When writing into a caller-owned buffer, that
    // buffer is already resident (already counted as "not free" by heap_caps_get_largest_
    // free_block below), so only the compressed file itself needs to fit fresh — see the v13
    // note above.
    constexpr uint32_t kSlack = 64 * 1024;
    uint32_t needed = useCallerBuf ? (fileSize + kSlack) : (fileSize + outBytes + kSlack);
    uint32_t largestFree = (uint32_t)heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM);
    if (needed > largestFree)
        return false; // doesn't fit right now — caller falls back to the streaming decoder

    uint32_t tReadStart = millis(); // v14 diag: read-phase start — see gLastReadMs/gLastDecodeMs
    uint8_t *fileBuf = (uint8_t *)heap_caps_malloc(fileSize, MALLOC_CAP_SPIRAM);
    if (!fileBuf)
        return false;
    FsFile f = SDFs.open(path, O_RDONLY);
    if (!f) {
        heap_caps_free(fileBuf);
        return false;
    }
    uint32_t got = 0;
    while (got < fileSize) {
        int n = f.read(fileBuf + got, fileSize - got);
        if (n <= 0)
            break;
        got += (uint32_t)n;
    }
    f.close();
    if (got != fileSize) {
        heap_caps_free(fileBuf);
        return false;
    }
    uint32_t tReadEnd = millis(); // v14 diag: read phase (malloc + whole-file SD read) done

    jpeg_dec_config_t config = DEFAULT_JPEG_DEC_CONFIG();
    config.output_type = JPEG_PIXEL_FORMAT_RGB565_LE;
    config.scale.width = (uint16_t)scaleW;
    config.scale.height = (uint16_t)scaleH;

    jpeg_dec_handle_t dec = nullptr;
    jpeg_error_t jr = jpeg_dec_open(&config, &dec);
    if (jr != JPEG_ERR_OK) {
        heap_caps_free(fileBuf);
        return false;
    }

    jpeg_dec_io_t io = {};
    io.inbuf = fileBuf;
    io.inbuf_len = (int)fileSize;

    jpeg_dec_header_info_t info = {};
    jr = jpeg_dec_parse_header(dec, &io, &info);
    if (jr != JPEG_ERR_OK) {
        jpeg_dec_close(dec);
        heap_caps_free(fileBuf);
        return false;
    }

    int32_t dw = config.scale.width ? (int32_t)config.scale.width : (int32_t)info.width;
    int32_t dh = config.scale.height ? (int32_t)config.scale.height : (int32_t)info.height;
    uint32_t realOutBytes = (uint32_t)dw * (uint32_t)dh * 2;
    if (useCallerBuf && realOutBytes > destCapBytes) {
        // scale.width/height came back bigger than we sized for (shouldn't normally happen
        // since dw/dh <= scaleW/scaleH <= targetW/targetH, but stay safe) — bail out rather
        // than write past destBuf.
        jpeg_dec_close(dec);
        heap_caps_free(fileBuf);
        return false;
    }

    uint8_t *outBuf8;
    if (useCallerBuf) {
        outBuf8 = (uint8_t *)destBuf; // caller-owned — never allocated or freed here
    } else {
        outBuf8 = (uint8_t *)jpeg_calloc_align(realOutBytes, 16); // S3 needs 16-byte alignment — see esp_jpeg_dec.h
        if (!outBuf8) {
            jpeg_dec_close(dec);
            heap_caps_free(fileBuf);
            return false;
        }
    }
    io.outbuf = outBuf8;

    jr = jpeg_dec_process(dec, &io);
    uint32_t tDecodeEnd = millis(); // v14 diag: decode phase (parse_header + process) done
    jpeg_dec_close(dec);
    heap_caps_free(fileBuf); // input only needed transiently — free it before returning either way
    if (jr != JPEG_ERR_OK) {
        if (!useCallerBuf)
            jpeg_free_align(outBuf8);
        return false;
    }

    gLastReadMs = tReadEnd - tReadStart;    // v14 diag
    gLastDecodeMs = tDecodeEnd - tReadEnd;  // v14 diag
    *outBuf = (uint16_t *)outBuf8;
    *outW = dw;
    *outH = dh;
    if (outFileSize)
        *outFileSize = fileSize; // v14: hand back what we already paid to find out
    return true;
}
#endif // ESP_NEW_JPEG_AVAILABLE

} // namespace

// 2026-10-30 : decode a small JPEG held in RAM (the Photo app's live preview frame, sent by the camera
// board as JPEG) into `out` as w x h RGB565 in the canvas pixel format — same TJpgDec path and same
// pixel packing as every Gallery image, so colours match. Returns false unless the JPEG is exactly w x h.
extern "C" bool tdeck_gallery_decode_jpeg_mem(const uint8_t *buf, uint32_t len, uint16_t *out, int w, int h)
{
    int32_t ow = 0, oh = 0;
    if (!buf || !out || w <= 0 || h <= 0)
        return false;
    if (!decodeJpegDirect(buf, len, out, &ow, &oh, w, h))
        return false;
    return ow == w && oh == h;
}

// 2026-10-30 : thumbnail made at SHOOTING time. Right after a capture the Photo app already has the live
// viewfinder frame (what the user framed) decoded in RAM — so the list icon for the new photo is built
// from it in a few ms and cached, instead of re-decoding the 3 MP JPEG later (~15 s). `rgb` = w x h RGB565
// in the canvas pixel format; cropX/cropW select the part that was saved (portrait mode crops the width).
extern "C" bool tdeck_gallery_make_icon_from_frame(const char *path, const uint16_t *rgb, int w, int h, int cropX,
                                                  int cropW)
{
    if (!path || !path[0] || !rgb || w <= 0 || h <= 0 || cropW <= 0 || cropX < 0 || cropX + cropW > w)
        return false;
    uint32_t sz = fileSizeOf(path);
    if (!sz)
        return false;
    blitScratchRegionToCanvasRotated(rgb, w, cropX, 0, cropW, h, sThumbCacheBuf, kIconThumbW, 0, 0, kIconThumbW,
                                     kIconThumbH, 0);
    writeThumbCache(path, kIconThumbW, kIconThumbH, sThumbCacheBuf, sz);
    return true;
}

// ---- sdcard.list(path) --------------------------------------------------------
// Lists exactly the entries directly inside `dir` (no recursion). Directories get a
// leading '/' (same convention TFTView's own Files app uses), so the Lua side can
// tell a folder from a file with a single `name:sub(1,1) == "/"` check. Hidden/
// system entries (leading '.') are skipped. Returns the number of entries written
// (each a NUL-terminated string at outNames + i*stride), or -1 if the folder can't
// be opened at all.
extern "C" int tdeck_sd_list_dir(const char *dir, char *outNames, int stride, int maxEntries)
{
    if (!dir || !dir[0] || !outNames || stride < 2 || maxEntries <= 0)
        return -1;
    if (strstr(dir, "..")) // no reason for an app to ever need this, and it costs nothing to refuse
        return -1;

    FsFile d = SDFs.open(dir, O_RDONLY);
    if (!d || !d.isDirectory()) {
        if (d)
            d.close();
        return -1;
    }

    int count = 0;
    FsFile entry;
    while (count < maxEntries) {
        entry = d.openNextFile();
        if (!entry)
            break;
        char name[56];
        entry.getName(name, sizeof(name));
        bool dirEntry = entry.isDirectory();
        entry.close();
        if (name[0] == '.')
            continue; // hidden/system — never shown

        char *slot = outNames + (size_t)count * stride;
        if (dirEntry)
            snprintf(slot, stride, "/%s", name);
        else
            snprintf(slot, stride, "%s", name);
        count++;
    }
    d.close();
    return count;
}

// ---- sdcard.remove(path) (v11) -------------------------------------------------
// Deletes `path` outright — no undo, no recycle bin. apps/gallery/main.lua requires an
// explicit two-tap confirm (arm, then confirm within a few seconds) before ever calling
// this, so by the time this runs the user has confirmed on-device.
//
// v21: also sweeps up any cached thumbnail/preview for this file (previously deliberately
// left behind as "harmless clutter" — but requested since it does add up as real SD space
// over a large library). Best-effort: computed from the file's CURRENT size, which MUST run
// BEFORE the SDFs.remove() below actually deletes it (the cache filename embeds the source
// size — see buildThumbCachePath()). Covers both cache tiers this app ever writes (the list
// icon and the full-screen preview); a missing cache file for either is completely normal
// (most photos never got scrolled past or opened) and not treated as an error.
static void removeThumbCachesFor(const char *path)
{
    uint32_t srcSize = fileSizeOf(path);
    if (srcSize) {
        char cachePath[192];
        if (buildThumbCachePath(path, srcSize, kIconThumbW, kIconThumbH, cachePath, sizeof(cachePath)))
            SDFs.remove(cachePath);
        if (buildThumbCachePath(path, srcSize, kPreviewW, kPreviewH, cachePath, sizeof(cachePath)))
            SDFs.remove(cachePath);
        if (buildThumbCachePath(path, srcSize, 1, 1, cachePath, sizeof(cachePath))) // fail marker (1x1), see writeThumbFailMarker()
            SDFs.remove(cachePath);
    }

    // 2026-10-30: the exact-name removals above only catch caches matching the file's CURRENT size
    // and the current icon/preview/marker dimensions. Anything else left in <dir>/.thumbs for this
    // photo ("<name>.<size>.<w>x<h>.raw": older sizes, older marker formats, other dimensions) used
    // to stay behind after a delete. Sweep the folder for every "<name>.<digits>...raw" entry.
    const char *slash = strrchr(path, '/');
    if (!slash)
        return;
    const char *name = slash + 1;
    size_t nameLen = strlen(name);
    size_t dirLen = (size_t)(slash - path);
    char tdir[200];
    if (nameLen == 0 || dirLen + 9 >= sizeof(tdir))
        return;
    memcpy(tdir, path, dirLen);
    memcpy(tdir + dirLen, "/.thumbs", 9); // includes the terminating NUL
    FsFile d = SDFs.open(tdir, O_RDONLY);
    if (!d || !d.isDirectory())
        return;
    constexpr int kMaxDrop = 12;
    char drop[kMaxDrop][64];
    int nDrop = 0;
    FsFile e;
    int scanned = 0;
    while (nDrop < kMaxDrop && scanned++ < 2000 && (e = d.openNextFile())) {
        char nm[64];
        nm[0] = 0;
        e.getName(nm, sizeof(nm));
        bool isDir = e.isDirectory();
        e.close();
        if (isDir || nm[0] == 0)
            continue;
        size_t nl = strlen(nm);
        if (nl > nameLen + 2 && strncmp(nm, name, nameLen) == 0 && nm[nameLen] == '.' && nm[nameLen + 1] >= '0' &&
            nm[nameLen + 1] <= '9' && nl > 4 && strcmp(nm + nl - 4, ".raw") == 0) {
            strncpy(drop[nDrop], nm, sizeof(drop[nDrop]) - 1);
            drop[nDrop][sizeof(drop[nDrop]) - 1] = 0;
            nDrop++;
        }
    }
    d.close();
    for (int i = 0; i < nDrop; i++) {
        char full[270];
        snprintf(full, sizeof(full), "%s/%s", tdir, drop[i]);
        SDFs.remove(full);
    }
}

extern "C" bool tdeck_gallery_delete(const char *path)
{
    if (!path || !path[0])
        return false;
    removeThumbCachesFor(path);
    return SDFs.remove(path);
}

// ---- 2026-10-30: delete a whole folder ----------------------------------------------------
// Deletes every FILE directly inside `dirPath`, in batches (the directory is re-opened for each
// batch so removing entries never disturbs an iteration in progress). Sub-folders are not
// touched; `*foundSubdir` is set if any exist. Returns false only if the folder can't be opened.
static bool purgeDirFiles(const char *dirPath, bool *foundSubdir)
{
    constexpr int kBatch = 16;
    for (int round = 0; round < 600; round++) {
        FsFile d = SDFs.open(dirPath, O_RDONLY);
        if (!d || !d.isDirectory())
            return false;
        char names[kBatch][64];
        int n = 0, scanned = 0;
        FsFile e;
        while (n < kBatch && scanned++ < 4000 && (e = d.openNextFile())) {
            char nm[64];
            nm[0] = 0;
            e.getName(nm, sizeof(nm));
            bool isDir = e.isDirectory();
            e.close();
            if (!nm[0])
                continue;
            if (isDir) {
                if (foundSubdir)
                    *foundSubdir = true;
                continue;
            }
            strncpy(names[n], nm, sizeof(names[n]) - 1);
            names[n][sizeof(names[n]) - 1] = 0;
            n++;
        }
        d.close();
        if (n == 0)
            return true;
        for (int i = 0; i < n; i++) {
            char full[300];
            snprintf(full, sizeof(full), "%s/%s", dirPath, names[i]);
            SDFs.remove(full);
        }
    }
    return true;
}

// sdcard.rmdir(path): removes the folder, all the files in it and its .thumbs cache. Refuses
// (returns false, deleting NOTHING) if it contains any other sub-folder, and never touches "/".
extern "C" bool tdeck_gallery_rmdir(const char *path)
{
    if (!path || !path[0] || strcmp(path, "/") == 0 || strstr(path, ".."))
        return false;
    size_t pl = strlen(path);
    if (pl > 180)
        return false;

    // Pass 1 (read-only): any sub-folder other than .thumbs -> refuse before deleting anything.
    {
        FsFile d = SDFs.open(path, O_RDONLY);
        if (!d || !d.isDirectory())
            return false;
        FsFile e;
        int scanned = 0;
        while (scanned++ < 4000 && (e = d.openNextFile())) {
            char nm[64];
            nm[0] = 0;
            e.getName(nm, sizeof(nm));
            bool isDir = e.isDirectory();
            e.close();
            if (isDir && nm[0] && strcmp(nm, ".thumbs") != 0) {
                d.close();
                return false;
            }
        }
        d.close();
    }

    char thumbs[200];
    snprintf(thumbs, sizeof(thumbs), "%s/.thumbs", path);
    if (SDFs.exists(thumbs)) {
        purgeDirFiles(thumbs, nullptr);
        SDFs.rmdir(thumbs);
    }
    purgeDirFiles(path, nullptr);
    return SDFs.rmdir(path);
}

// ---- 2026-10-29: new folder / move / rotate-on-disk -----------------------------------
// sdcard.mkdir(path): false if it already exists or can't be created.
extern "C" bool tdeck_gallery_mkdir(const char *path)
{
    if (!path || !path[0] || SDFs.exists(path))
        return false;
    return SDFs.mkdir(path);
}

// sdcard.move(src, dst): rename across folders on the same card. Refuses to overwrite. The
// source's .thumbs cache files are dropped first (they live next to the OLD location and are
// keyed by name+size) so the photo simply gets fresh thumbnails in its new folder.
extern "C" bool tdeck_gallery_move(const char *src, const char *dst)
{
    if (!src || !dst || !src[0] || !dst[0] || SDFs.exists(dst))
        return false;
    // 2026-10-30 : un DOSSIER ne peut pas etre deplace dans lui-meme (ni dans un de ses sous-dossiers) —
    // FAT creerait une boucle. Compare "<src>/" au debut de dst.
    size_t sl = strlen(src);
    if (strncmp(dst, src, sl) == 0 && dst[sl] == '/')
        return false;
    removeThumbCachesFor(src);
    return SDFs.rename(src, dst);
}

// What the viewer should add as a display rotation for the file's EXIF orientation:
// 1 (90 CW) or 3 (270 CW). 180 deg is NOT reported here — it is already baked into the decoded
// pixels/caches by applyExifFlipIfNeeded(), so reporting it too would rotate twice.
extern "C" int tdeck_gallery_exif_display_rotation(const char *path)
{
    if (!path || !(endsWithNoCase(path, ".jpg") || endsWithNoCase(path, ".jpeg")))
        return 0;
    int s = readJpegExifRotationSteps(path);
    return (s == 1 || s == 3) ? s : 0;
}

// sdcard.rotate(path, steps): "rewrites the file with the requested rotation" by setting its
// EXIF Orientation tag (current orientation + `steps` clockwise quarter turns). The pixel data
// is NOT re-encoded: re-encoding a 3MP JPEG needs ~6MB of RAM this device doesn't have, and
// would lose quality; the tag is lossless, instant, and honoured by PC viewers/phones.
//  - tag already present  -> patched in place (2 bytes, file size unchanged);
//  - no tag               -> a minimal 36-byte EXIF segment is inserted right after SOI, by
//                            streaming the file into a temp file and swapping it in.
// The photo's cached thumbnail/preview are removed so they regenerate with the new orientation.
extern "C" bool tdeck_gallery_rotate_file(const char *path, int steps)
{
    if (!path || !(endsWithNoCase(path, ".jpg") || endsWithNoCase(path, ".jpeg")))
        return false;
    steps = ((steps % 4) + 4) % 4;
    if (steps == 0)
        return true;

    static const uint16_t kOrientVal[4] = {1, 6, 3, 8};

    FsFile f = SDFs.open(path, O_RDWR);
    if (!f)
        return false;
    ExifOrient eo;
    bool found = exifFindOrientation(f, eo) && eo.hasTag;
    int cur = found ? eo.steps : 0;
    uint16_t val = kOrientVal[(cur + steps) % 4];

    if (found) {
        // Caches are keyed by name+size and the size doesn't change here -> drop them explicitly.
        f.close();
        removeThumbCachesFor(path);
        FsFile g = SDFs.open(path, O_RDWR);
        if (!g)
            return false;
        uint8_t v[2];
        if (eo.le) {
            v[0] = (uint8_t)(val & 0xFF);
            v[1] = (uint8_t)(val >> 8);
        } else {
            v[0] = (uint8_t)(val >> 8);
            v[1] = (uint8_t)(val & 0xFF);
        }
        bool ok = g.seekSet(eo.valuePos) && g.write(v, 2) == 2;
        g.close();
        return ok;
    }
    f.close();

    // No tag yet: insert our minimal EXIF segment after SOI (same layout as the camera used to write).
    const uint8_t app1[36] = {0xFF, 0xE1, 0x00, 0x22,                                     // APP1, length 34
                              'E',  'x',  'i',  'f',  0x00, 0x00,                           // "Exif\0\0"
                              'I',  'I',  0x2A, 0x00, 0x08, 0x00, 0x00, 0x00,             // TIFF header (LE), IFD0 @ 8
                              0x01, 0x00,                                                 // 1 entry
                              0x12, 0x01, 0x03, 0x00, 0x01, 0x00, 0x00, 0x00,             // tag 0x0112, SHORT, count 1
                              (uint8_t)(val & 0xFF), (uint8_t)(val >> 8), 0x00, 0x00,     // value
                              0x00, 0x00, 0x00, 0x00};                                    // no next IFD

    uint32_t srcSize = fileSizeOf(path);
    if (srcSize < 4)
        return false;
    removeThumbCachesFor(path); // old-size caches would be orphaned after the rewrite
    char tmpPath[230];
    if (snprintf(tmpPath, sizeof(tmpPath), "%s.rot.tmp", path) >= (int)sizeof(tmpPath))
        return false;

    FsFile in = SDFs.open(path, O_RDONLY);
    if (!in)
        return false;
    uint8_t soi[2];
    if (in.read(soi, 2) != 2 || soi[0] != 0xFF || soi[1] != 0xD8) {
        in.close();
        return false;
    }
    uint8_t *chunk = (uint8_t *)heap_caps_malloc(8192, MALLOC_CAP_SPIRAM);
    if (!chunk) {
        in.close();
        return false;
    }
    FsFile out = SDFs.open(tmpPath, O_WRONLY | O_CREAT | O_TRUNC);
    bool ok = (bool)out && out.write(soi, 2) == 2 && out.write(app1, sizeof(app1)) == sizeof(app1);
    while (ok) {
        int n = in.read(chunk, 8192);
        if (n < 0) {
            ok = false;
            break;
        }
        if (n == 0)
            break;
        if (out.write(chunk, (size_t)n) != (size_t)n)
            ok = false;
    }
    in.close();
    if (out)
        out.close();
    heap_caps_free(chunk);
    if (ok && fileSizeOf(tmpPath) != srcSize + sizeof(app1))
        ok = false;
    if (!ok) {
        SDFs.remove(tmpPath);
        return false;
    }
    if (!SDFs.remove(path) || !SDFs.rename(tmpPath, path)) {
        // Worst case: original removed but rename failed -> leave the temp file (it IS the photo).
        return false;
    }
    return true;
}

// ---- sdcard.convert(src, dst, w, h, quality) (2026-11-20) -------------------------------------
// Makes a SMALLER copy of a JPEG (the viewer's "Convert" button: 2MP / 1MP / 320x240). The source is
// never modified. Streaming end to end because ~800KB of PSRAM can't hold even one 1600x1200 RGB image:
//   TJpgDec (streams from the SD card, optionally at 1/2, 1/4 or 1/8 size) hands us MCU blocks in
//   order -> each source pixel is added into a small ring of per-destination-pixel RGB sums (a plain
//   box filter) -> as soon as every source row feeding a destination row has been seen, that row is
//   averaged and appended to a 16-row band -> a full band goes to the streaming JPEG encoder
//   (GalleryJpegEnc.h), which writes bytes to the new file immediately. Peak memory ~280KB, all of it
//   inside persistentScratch() (so a view must not be live while this runs — gView is invalidated).
// The source's EXIF orientation is carried over (the pixels are NOT rotated, same as sdcard.rotate()).
// Returns 0 = ok, 1 = can't open source, 2 = not a readable JPEG, 3 = bad request (dst not smaller than
// the source, bad size/extension), 4 = out of memory, 5 = decode failed, 6 = write failed (partial file
// removed), 7 = destination already exists.
// ---- BEGIN CONVERT (extracted verbatim by the host test) ----
namespace
{
constexpr int32_t kConvRing = 20; // destination rows that can be "open" at once (see convOutput())

struct ConvCtx {
    int32_t srcW, srcH, dstW, dstH;
    uint16_t *xmap;   // source column -> destination column
    uint16_t *ymap;   // source row    -> destination row
    uint16_t *colCnt; // destination column -> how many source columns feed it
    uint16_t *acc;    // kConvRing rows x dstW x (R,G,B) running sums
    uint8_t *band;    // 16 finished destination rows (RGB888), waiting for the encoder
    int32_t nextDest; // first destination row not yet finished
    int32_t bandRows;
    gjenc::Encoder *enc;
    bool ok;
};

// TJpgDec's callback hands back its own `dev` pointer: jpegFileRead() wants a JpegFileCtx there, so
// ours starts with one (same address) and carries the converter state behind it.
struct ConvDev {
    JpegFileCtx jf;
    ConvCtx cv;
};

inline int32_t convLastSrcRow(const ConvCtx *c, int32_t dy) // last source row that feeds destination row dy
{
    return (int32_t)(((int64_t)(dy + 1) * c->srcH + c->dstH - 1) / c->dstH) - 1;
}

void convFinishRow(ConvCtx *c, int32_t dy)
{
    uint16_t *row = c->acc + (size_t)(dy % kConvRing) * c->dstW * 3;
    int32_t rc = convLastSrcRow(c, dy) - convLastSrcRow(c, dy - 1);
    if (rc < 1)
        rc = 1;
    uint8_t *out = c->band + (size_t)c->bandRows * c->dstW * 3;
    for (int32_t dx = 0; dx < c->dstW; dx++) {
        uint32_t n = (uint32_t)c->colCnt[dx] * (uint32_t)rc;
        if (!n)
            n = 1;
        uint32_t h = n >> 1;
        out[dx * 3 + 0] = (uint8_t)((row[dx * 3 + 0] + h) / n);
        out[dx * 3 + 1] = (uint8_t)((row[dx * 3 + 1] + h) / n);
        out[dx * 3 + 2] = (uint8_t)((row[dx * 3 + 2] + h) / n);
    }
    memset(row, 0, (size_t)c->dstW * 3 * sizeof(uint16_t));
    if (++c->bandRows == 16) {
        if (!gjenc::encodeMcuRow(*c->enc, c->band, c->dstW * 3))
            c->ok = false;
        c->bandRows = 0;
    }
}

uint32_t convOutput(void *dev, void *bitmap, JRECT *rect)
{
    ConvCtx *c = &((ConvDev *)dev)->cv;
    if (!c->ok)
        return 0;
    const int32_t left = (int32_t)rect->left, top = (int32_t)rect->top;
    const int32_t bw = (int32_t)rect->right - left + 1;
    const int32_t bh = (int32_t)rect->bottom - top + 1;
    if (left == 0) {
        // first block of a new MCU row: every source row above `top` has been seen, so every
        // destination row whose last source row is above it is complete.
        while (c->nextDest < c->dstH && convLastSrcRow(c, c->nextDest) < top) {
            convFinishRow(c, c->nextDest++);
            if (!c->ok)
                return 0;
        }
    }
    const uint8_t *src = (const uint8_t *)bitmap;
    for (int32_t yy = 0; yy < bh; yy++) {
        int32_t sy = top + yy;
        if (sy >= c->srcH)
            break;
        int32_t dy = c->ymap[sy];
        if (dy - c->nextDest >= kConvRing) { // can't happen for a reduction; refuse rather than corrupt memory
            c->ok = false;
            return 0;
        }
        uint16_t *rowAcc = c->acc + (size_t)(dy % kConvRing) * c->dstW * 3;
        const uint8_t *s = src + (size_t)yy * bw * 3;
        for (int32_t xx = 0; xx < bw; xx++) {
            int32_t sx = left + xx;
            if (sx >= c->srcW)
                break;
            uint16_t *p = rowAcc + (size_t)c->xmap[sx] * 3;
            p[0] += s[xx * 3 + 0];
            p[1] += s[xx * 3 + 1];
            p[2] += s[xx * 3 + 2];
        }
    }
    return 1;
}

bool convWrite(void *user, const uint8_t *data, size_t len)
{
    return ((FsFile *)user)->write(data, len) == len;
}
} // namespace

extern "C" int tdeck_gallery_convert(const char *src, const char *dst, int dstW, int dstH, int quality)
{
    if (!src || !dst || !(endsWithNoCase(src, ".jpg") || endsWithNoCase(src, ".jpeg")) ||
        !(endsWithNoCase(dst, ".jpg") || endsWithNoCase(dst, ".jpeg")) || dstW < 16 || dstH < 16 || dstW > 2048 ||
        dstH > 2048)
        return 3;
    if (SDFs.exists(dst))
        return 7;

    uint8_t *pool = jpegPool();
    uint16_t *scratch = persistentScratch();
    if (!pool || !scratch)
        return 4;
    gView.valid = false; // persistentScratch() is about to be overwritten: whatever it held is gone

    const int orient = readJpegExifRotationSteps(src);

    FsFile in = SDFs.open(src, O_RDONLY);
    if (!in)
        return 1;
    // `dev` is a ConvDev (JpegFileCtx first), allocated on the heap: it is not small and this runs deep
    // inside the Lua call stack.
    ConvDev *dev = (ConvDev *)heap_caps_calloc(1, sizeof(ConvDev), MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    if (!dev)
        dev = (ConvDev *)heap_caps_calloc(1, sizeof(ConvDev), MALLOC_CAP_SPIRAM);
    gjenc::Encoder *enc = (gjenc::Encoder *)heap_caps_malloc(sizeof(gjenc::Encoder), MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    if (!enc)
        enc = (gjenc::Encoder *)heap_caps_malloc(sizeof(gjenc::Encoder), MALLOC_CAP_SPIRAM);
    if (!dev || !enc) {
        in.close();
        if (dev)
            heap_caps_free(dev);
        if (enc)
            heap_caps_free(enc);
        return 4;
    }
    dev->jf.file = &in;

    int result = 0;
    bool created = false;
    FsFile out;
    lgfxJdec jd;
    memset(&jd, 0, sizeof(jd));
    JRESULT r = lgfx_jd_prepare(&jd, jpegFileRead, pool, (uint_fast16_t)24576, dev);
    do {
        if (r != JDR_OK) {
            result = 2;
            break;
        }
        const int32_t nativeW = jd.width, nativeH = jd.height;
        if (dstW > nativeW || dstH > nativeH || (dstW == nativeW && dstH == nativeH)) {
            result = 3; // only ever smaller
            break;
        }
        // Let the decoder shrink for free (1/2, 1/4, 1/8 — far fewer pixels to accumulate) while the result
        // stays at least destination-sized. The 1/4 and 1/8 steps are crude (nearly DC-only), so they are
        // only taken while the result is still >= 2x the destination in both directions; 1/2 is fine as is.
        int div = 0;
        while (div < 3) {
            const int nx = div + 1;
            const int32_t nw = nativeW >> nx, nh = nativeH >> nx;
            if (nw < dstW || nh < dstH || (nx > 1 && (nw < 2 * dstW || nh < 2 * dstH)))
                break;
            div = nx;
        }
        const int32_t srcW = nativeW >> div, srcH = nativeH >> div;
        // 16-bit running sums: one destination pixel may add at most 257 source pixels (255 * 257 < 65536)
        if ((int64_t)((srcW + dstW - 1) / dstW) * ((srcH + dstH - 1) / dstH) > 257 || srcW > 8192 || srcH > 8192) {
            result = 3;
            break;
        }

        // carve the working memory out of persistentScratch()
        const size_t accBytes = (size_t)kConvRing * dstW * 3 * sizeof(uint16_t);
        const size_t bandBytes = ((size_t)16 * dstW * 3 + 3) & ~(size_t)3;
        const size_t xBytes = ((size_t)srcW * 2 + 3) & ~(size_t)3;
        const size_t yBytes = ((size_t)srcH * 2 + 3) & ~(size_t)3;
        const size_t cBytes = ((size_t)dstW * 2 + 3) & ~(size_t)3;
        if (accBytes + bandBytes + xBytes + yBytes + cBytes > (size_t)kMaxScratchW * kMaxScratchH * 2) {
            result = 4;
            break;
        }
        uint8_t *base = (uint8_t *)scratch;
        ConvCtx *c = &dev->cv;
        c->srcW = srcW;
        c->srcH = srcH;
        c->dstW = dstW;
        c->dstH = dstH;
        c->acc = (uint16_t *)base;
        c->band = base + accBytes;
        c->xmap = (uint16_t *)(base + accBytes + bandBytes);
        c->ymap = (uint16_t *)(base + accBytes + bandBytes + xBytes);
        c->colCnt = (uint16_t *)(base + accBytes + bandBytes + xBytes + yBytes);
        memset(c->acc, 0, accBytes);
        memset(c->colCnt, 0, (size_t)dstW * 2);
        for (int32_t sx = 0; sx < srcW; sx++) {
            c->xmap[sx] = (uint16_t)((int64_t)sx * dstW / srcW);
            c->colCnt[c->xmap[sx]]++;
        }
        for (int32_t sy = 0; sy < srcH; sy++)
            c->ymap[sy] = (uint16_t)((int64_t)sy * dstH / srcH);
        c->nextDest = 0;
        c->bandRows = 0;
        c->enc = enc;
        c->ok = true;

        out = SDFs.open(dst, O_WRONLY | O_CREAT | O_TRUNC);
        if (!out) {
            result = 6;
            break;
        }
        created = true;
        if (!gjenc::begin(*enc, convWrite, &out, dstW, dstH, quality, orient)) {
            result = 6;
            break;
        }

        JRESULT rd = lgfx_jd_decomp(&jd, convOutput, (uint_fast8_t)div);
        if (rd != JDR_OK || !c->ok) {
            result = enc->ok ? 5 : 6;
            break;
        }
        while (c->nextDest < dstH && c->ok)
            convFinishRow(c, c->nextDest++);
        if (c->ok && c->bandRows > 0) { // partial last band: repeat the final row down to 16 rows
            const size_t rowBytes = (size_t)dstW * 3;
            for (int32_t k = c->bandRows; k < 16; k++)
                memcpy(c->band + (size_t)k * rowBytes, c->band + (size_t)(c->bandRows - 1) * rowBytes, rowBytes);
            if (!gjenc::encodeMcuRow(*enc, c->band, dstW * 3))
                c->ok = false;
            c->bandRows = 0;
        }
        if (!c->ok || !gjenc::finish(*enc))
            result = 6;
    } while (false);

    in.close();
    if (created) {
        out.close();
        if (result != 0)
            SDFs.remove(dst); // never leave a half-written photo behind
    }
    heap_caps_free(dev);
    heap_caps_free(enc);
    return result;
}
// ---- END CONVERT ----
// ---- canvas.image(path, x, y, w, h) --------------------------------------------
// Decodes path (by extension: .jpg/.jpeg, .png, .bmp), scaled down (never up) to fit
// inside the (x,y,w,h) box while keeping the original aspect ratio. Returns false if
// the canvas isn't open, the box is empty, the extension isn't one of the three, the
// scratch buffer can't be allocated, or the decode itself fails (corrupt file, wrong
// format despite the extension).
//
// kOversample: the (shared, persistent — v5) scratch buffer is used at up to this factor
// bigger than the final box, so a huge source photo (camera captures are 5MP/2MP) is
// decoded at a gentler ratio than "straight into a 320x240 box" would ask for — see the
// v2 header note up top for why that matters. 3x keeps a 2592x1944 (5MP) photo's PNG/BMP
// effective decode scale around 0.35 instead of ~0.12 (JPEG picks its own div — see
// decodeJpegDirect — since TJpgDec only offers four fixed scales, not an arbitrary one).
extern "C" bool tdeck_gallery_draw_image(const char *path, int x, int y, int w, int h)
{
    if (!path || !path[0] || w <= 0 || h <= 0)
        return false;

    uint16_t *buf = nullptr;
    int32_t cw = 0, ch = 0;
    uint32_t stridePx = 0;
    if (!tdeck_ui_canvas_raw(&buf, &cw, &ch, &stridePx))
        return false;
    if (!clipToCanvas(cw, ch, x, y, w, h))
        return false;

    uint16_t *scratch = persistentScratch(); // v5: shared, fixed-size, freed on app close — see header note
    if (!scratch) {
        gLastError = kErrOutOfMemory;
        return false;
    }

    if (endsWithNoCase(path, ".jpg") || endsWithNoCase(path, ".jpeg")) {
        // v10: a thumbnail-sized request checks the pixel cache first — a hit skips the
        // (~5s on this hardware) JPEG decode entirely. See the v10 header note.
        bool thumbSized = w <= kIconMaxDim && h <= kIconMaxDim;
        if (thumbSized && readThumbCache(path, w, h, sThumbCacheBuf)) {
            gLastDecodeMode = 0; // v12 diag: cache hit, no decode
            blitScratchToCanvas(sThumbCacheBuf, w, h, buf, stridePx, x, y, w, h);
            return true;
        }

        int32_t sw = 0, sh = 0;
        bool decoded = false;
#if ESP_NEW_JPEG_AVAILABLE
        // v12: try the fast SIMD decoder first, straight to preview size — see the header
        // note (decodeJpegFastPreview declines rather than failing when it wouldn't fit in
        // free PSRAM right now, so this is always safe to attempt).
        if (thumbSized) {
            uint16_t *fastBuf = nullptr;
            int32_t fw = 0, fh = 0;
            uint32_t knownSize = 0; // v14: filled in by decodeJpegFastPreview — see its note
            if (decodeJpegFastPreview(path, kPreviewW, kPreviewH, &fastBuf, &fw, &fh, nullptr, 0, &knownSize)) {
                gLastDecodeMode = 1; // v12 diag: fast (esp_new_jpeg) path
                applyExifFlipIfNeeded(path, fastBuf, fw, fh); // v23 — before blit/cache, see its note
                blitScratchRegionToCanvasRotated(fastBuf, fw, 0, 0, fw, fh, buf, stridePx, x, y, w, h,
                                                 exifIconRotation(path)); // 0 = same as the plain blit
                for (int row = 0; row < h; row++)
                    memcpy(sThumbCacheBuf + (size_t)row * w, buf + (size_t)(y + row) * stridePx + x, (size_t)w * 2);
                writeThumbCache(path, w, h, sThumbCacheBuf, knownSize);
                // 2026-10-30 : pas d'apercu plein ecran depuis ce decodage reduit (qualite) — voir view_open
                jpeg_free_align(fastBuf);
                decoded = true;
            }
        }
#endif
        if (!decoded) {
            gLastDecodeMode = 2; // v12 diag: TJpgDec streaming fallback
            // v9: streams straight from the SD card — see header note. No whole-file buffer.
            // Fallback when the fast decoder isn't available/didn't fit — always works
            // regardless of file size.
            if (!decodeJpegDirectFromFile(path, scratch, &sw, &sh, kMaxScratchW, kMaxScratchH))
                return false;
            applyExifFlipIfNeeded(path, scratch, sw, sh); // v23 — before blit/cache, see its note
            blitScratchRegionToCanvasRotated(scratch, sw, 0, 0, sw, sh, buf, stridePx, x, y, w, h,
                                             thumbSized ? exifIconRotation(path) : 0);

            if (thumbSized) {
                // Save exactly what was just drawn (already correctly resampled onto the
                // canvas) as the cache — cheap: w*h is at most 64x64, and this only runs once
                // per photo ever, not once per session.
                for (int row = 0; row < h; row++)
                    memcpy(sThumbCacheBuf + (size_t)row * w, buf + (size_t)(y + row) * stridePx + x, (size_t)w * 2);
                writeThumbCache(path, w, h, sThumbCacheBuf);

                // v11: piggyback the screen-size preview cache on this SAME decode — list
                // scrolling already pays the entropy-decode cost once per photo to build its
                // icon (see the v10 note), so writing the preview here too means opening a photo
                // already scrolled past in the list is instant, not just its icon. `scratch`
                // still holds the full decode result (sw x sh) at this point.
                writePreviewCache(path, scratch, sw, sh, kPreviewW, kPreviewH);
            }
        }
        return true;
    }

    // PNG/BMP: unchanged LGFX_Sprite path (kOversample budget as before), now writing into
    // the shared persistent scratch buffer instead of a fresh malloc.
    constexpr int kOversample = 3;
    int32_t sw = w * kOversample;
    int32_t sh = h * kOversample;
    if (sw > kMaxScratchW)
        sw = kMaxScratchW;
    if (sh > kMaxScratchH)
        sh = kMaxScratchH;
    if (sw < w)
        sw = w;
    if (sh < h)
        sh = h;

    bool ok = decodePngOrBmpToScratch(path, scratch, sw, sh);
    if (ok)
        blitScratchToCanvas(scratch, sw, sh, buf, stridePx, x, y, w, h);
    return ok;
}

// ---- v22: background (second-core) decode task and its cross-core handoff state -------
// Single-producer(main core)/single-consumer(background task) by construction: sBgBusy is
// the ONLY thing touched by both sides, and each side only ever writes it as its LAST action
// before handing control back to the other:
//   main core:  fills sBgFileBuf/sBgFileLen/sBgPath, THEN sets sBgBusy = true, THEN wakes
//               the task. It never touches those fields again until it later sees
//               sBgBusy == false.
//   bg task:    wakes up (sBgBusy already true, guaranteed by the above), reads
//               sBgFileBuf/sBgFileLen, writes sBgOutW/sBgOutH/sBgOk, THEN sets
//               sBgBusy = false as its last action before going back to sleep.
// Neither side ever writes a field the other side might still be reading at the same time —
// there's no window where that's true, so no mutex is needed for this struct specifically.
static TaskHandle_t sBgTaskHandle = nullptr;
static SemaphoreHandle_t sBgStartSem = nullptr;
static volatile bool sBgBusy = false;
static volatile bool sBgOk = false;
static uint8_t *sBgFileBuf = nullptr; // owned by the main core; malloc'd/freed per job
static uint32_t sBgFileLen = 0;
static int32_t sBgOutW = 0, sBgOutH = 0;
static char sBgPath[220];
static volatile uint32_t sBgBeatMs = 0; // last time the decode made progress (read/output callback)
static uint32_t sBgJobStartMs = 0; // v6 (2026-08-20) — see the timeout/recovery note in
                                    // tdeck_gallery_prewarm_thumb()'s first check

// 2026-10-30 (faster thumbnails) : try Espressif's SIMD decoder first, straight from the RAM copy of the
// file (no SD access — safe on core 0), scaled DOWN to at most 256x192. A 3 MP camera JPEG takes a few
// hundred ms this way instead of several seconds with TJpgDec. Any failure (progressive JPEG, odd
// scale...) just returns false and the caller falls back to the original TJpgDec path below.
// Sets sBgOutW/sBgOutH on success. Output is RGB565 in the same packing the TJpgDec path produces.
// 2026-10-30 : DESACTIVE (0) — sur le materiel, les photos jamais encore decodees se retrouvaient toutes
// avec le point d'exclamation rouge (echec/blocage de ce chemin). A remettre a 1 seulement pour un test
// avec le moniteur serie ouvert (messages "[gallery bg] decodage RAPIDE OK").
#define GALLERY_BG_FAST_DECODE 0
static bool bgFastTry(uint16_t *scratch)
{
#if ESP_NEW_JPEG_AVAILABLE && GALLERY_BG_FAST_DECODE
    if (!scratch || !sBgFileBuf || !sBgFileLen || (((uintptr_t)scratch) & 15))
        return false;

    // 1) header only, to learn the source size and keep its aspect ratio in the scaled output
    int32_t srcW = 0, srcH = 0;
    {
        jpeg_dec_config_t cfg = DEFAULT_JPEG_DEC_CONFIG();
        cfg.output_type = JPEG_PIXEL_FORMAT_RGB565_LE;
        jpeg_dec_handle_t dec = nullptr;
        if (jpeg_dec_open(&cfg, &dec) != JPEG_ERR_OK)
            return false;
        jpeg_dec_io_t io = {};
        io.inbuf = sBgFileBuf;
        io.inbuf_len = (int)sBgFileLen;
        jpeg_dec_header_info_t info = {};
        jpeg_error_t jr = jpeg_dec_parse_header(dec, &io, &info);
        jpeg_dec_close(dec);
        if (jr != JPEG_ERR_OK)
            return false;
        srcW = (int32_t)info.width;
        srcH = (int32_t)info.height;
    }
    if (srcW <= 0 || srcH <= 0)
        return false;

    // 2) output size: largest integer reduction that fits 256x192, both sides a multiple of 8 (codec rule)
    int32_t sc = 1;
    while (((srcW + sc - 1) / sc) > kBgScratchW || ((srcH + sc - 1) / sc) > kBgScratchH)
        sc++;
    int32_t ow = (srcW / sc) & ~7, oh = (srcH / sc) & ~7;
    if (ow < 8 || oh < 8)
        return false;
    if ((size_t)ow * oh * 2 > (size_t)kBgScratchW * kBgScratchH * 2)
        return false;

    // 3) decode
    jpeg_dec_config_t cfg = DEFAULT_JPEG_DEC_CONFIG();
    cfg.output_type = JPEG_PIXEL_FORMAT_RGB565_LE;
    cfg.scale.width = (uint16_t)ow;
    cfg.scale.height = (uint16_t)oh;
    jpeg_dec_handle_t dec = nullptr;
    if (jpeg_dec_open(&cfg, &dec) != JPEG_ERR_OK)
        return false;
    jpeg_dec_io_t io = {};
    io.inbuf = sBgFileBuf;
    io.inbuf_len = (int)sBgFileLen;
    jpeg_dec_header_info_t info = {};
    jpeg_error_t jr = jpeg_dec_parse_header(dec, &io, &info);
    if (jr == JPEG_ERR_OK) {
        memset(scratch, 0, (size_t)ow * oh * 2);
        io.outbuf = (uint8_t *)scratch;
        jr = jpeg_dec_process(dec, &io);
    }
    jpeg_dec_close(dec);
    if (jr != JPEG_ERR_OK)
        return false;
    sBgOutW = ow;
    sBgOutH = oh;
    ILOG_INFO("[gallery bg] decodage RAPIDE OK : %dx%d source -> %dx%d", (int)srcW, (int)srcH, (int)ow, (int)oh);
    return true;
#else
    (void)scratch;
    return false;
#endif
}

static void bgDecodeTaskFn(void *)
{
    for (;;) {
        xSemaphoreTake(sBgStartSem, portMAX_DELAY); // sleeps here — fine, this task has
                                                      // nothing else to do between jobs
        bool ok = false;
        uint16_t *scratch = bgScratchBuf();
        uint8_t *pool = bgJpegPool();
        // v6 (2026-08-20) diag : l'utilisateur signale que les vignettes ne fonctionnent
        // toujours pas et soupconne le decodage second-coeur lui-meme (task #13), pas un
        // format JPEG non supporte comme suppose avant — "ca marchait dans une ancienne
        // version". Ces logs (ILOG_INFO, visibles sur le port USB de debug du T-Deck) diront
        // EXACTEMENT ou ca coince au prochain test : allocation, lgfx_jd_prepare, ou
        // lgfx_jd_decomp.
        if (!scratch || !pool || !sBgFileBuf || !sBgFileLen) {
            ILOG_INFO("[gallery bg] job annule avant decodage : scratch=%d pool=%d fileBuf=%d fileLen=%u",
                     scratch ? 1 : 0, pool ? 1 : 0, sBgFileBuf ? 1 : 0, (unsigned)sBgFileLen);
        } else if (bgFastTry(scratch)) {
            ok = true; // decodage rapide (esp_new_jpeg) reussi : sBgOutW/H deja renseignes
        } else {
            // Same decoder/callbacks as decodeJpegDirect() above (jpegDirectRead/
            // jpegDirectOutput, both already fully self-contained via JpegDirectCtx —
            // no hidden global state besides the pool, which is THIS task's own copy).
            JpegDirectCtx ctx{};
            ctx.fileBuf = sBgFileBuf;
            ctx.fileLen = sBgFileLen;
            ctx.filePos = 0;
            ctx.beat = &sBgBeatMs;
            lgfxJdec jd;
            memset(&jd, 0, sizeof(jd));
            JRESULT prepResult = lgfx_jd_prepare(&jd, jpegDirectRead, pool, (uint_fast16_t)24576, &ctx);
            if (prepResult == JDR_OK) {
                int div = 0;
                int32_t dw = jd.width, dh = jd.height;
                while (div < 3 && (dw > kBgScratchW || dh > kBgScratchH)) {
                    div++;
                    dw = jd.width >> div;
                    dh = jd.height >> div;
                }
                if (dw < 1)
                    dw = 1;
                if (dh < 1)
                    dh = 1;
                // 2026-10-29 : still too big after the decoder's max 1/8 scale (any photo
                // above ~2048x1536, e.g. phone shots) -> extra nearest-neighbour decimation in
                // jpegDirectOutput() so the result ALWAYS fits kBgScratchW x kBgScratchH.
                // Before this, the memset() below wrote dw*dh*2 bytes (up to ~375KB for a 12MP
                // photo) into this 96KB buffer: heap corruption, the "reboots for no reason
                // while generating previews", and failures on photos not taken by this camera.
                int32_t k = 1;
                while (((dw + k - 1) / k) > kBgScratchW || ((dh + k - 1) / k) > kBgScratchH)
                    k++;
                int32_t ow = (dw + k - 1) / k, oh = (dh + k - 1) / k;
                memset(scratch, 0, (size_t)ow * oh * 2);
                ctx.decim = k;
                ctx.scratch = scratch;
                ctx.scratchW = ow;
                ctx.scratchH = oh;
                dw = ow;
                dh = oh;
                JRESULT decompResult = lgfx_jd_decomp(&jd, jpegDirectOutput, (uint_fast8_t)div);
                if (decompResult == JDR_OK) {
                    sBgOutW = dw;
                    sBgOutH = dh;
                    ok = true;
                    ILOG_INFO("[gallery bg] decodage OK : %ux%u source -> %dx%d (div=%d)", (unsigned)jd.width,
                             (unsigned)jd.height, dw, dh, div);
                } else {
                    ILOG_INFO("[gallery bg] echec lgfx_jd_decomp (code %d) sur %ux%u, div=%d", (int)decompResult,
                             (unsigned)jd.width, (unsigned)jd.height, div);
                }
            } else {
                ILOG_INFO("[gallery bg] echec lgfx_jd_prepare (code %d), fichier %u octets", (int)prepResult,
                         (unsigned)sBgFileLen);
            }
        }
        sBgOk = ok;
        sBgBusy = false; // MUST be the last write — see the struct comment above
    }
}

static void bgDecodeEnsureTask()
{
    if (sBgTaskHandle)
        return;
    sBgStartSem = xSemaphoreCreateBinary();
    if (!sBgStartSem)
        return;
    // Pinned to core 0: CONFIG_ARDUINO_RUNNING_CORE=1 (sdkconfig) pins Arduino's
    // loop()/lv_timer_handler() — and therefore every Lua app tick/touch dispatch — to core
    // 1, so core 0 is the one NOT already doing UI work. 8KB stack: TJpgDec's own working
    // memory is the 24KB pool passed in explicitly (bgJpegPool()), this stack only needs to
    // hold the decode call chain's own local frames.
    //
    // PRIORITY 0 (tskIDLE_PRIORITY), not 1 — this was the actual cause of a real-hardware
    // reboot: lgfx_jd_decomp() is a single call with no internal yield point, and per this
    // file's own earlier notes takes "several seconds" per full decode. At priority 1 (what
    // this was originally created with), that's several seconds where this task is always
    // the highest-priority READY task on core 0, so FreeRTOS's preemptive scheduler never
    // lets IDLE0 run at all during that whole stretch. IDLE0 not running means nothing feeds
    // core 0's task watchdog, which trips and resets the board — reported as "je supprime
    // .thumbs, ca reboot le T-Deck", i.e. exactly the case where many decodes run back to
    // back with nothing but this task to run on core 0. Priority 0 makes this task share
    // idle's own priority level, so FreeRTOS's round-robin time-slicing (enabled by default
    // on ESP32 Arduino) interleaves IDLE0 in regularly even while this task is otherwise
    // always ready to run — the decode still completes in the background, just no longer
    // able to fully starve the watchdog's own task.
    // 2026-10-30 : priority 1 (was idle=0, which gave the decode only ~half of core 0: ~15 s per 3 MP
    // thumbnail). Safe now because jpegDirectOutput() yields every 40 ms, so IDLE0 is never starved.
    xTaskCreatePinnedToCore(bgDecodeTaskFn, "gallery_bg_decode", 12288, nullptr, tskIDLE_PRIORITY + 1, &sBgTaskHandle, 0);
}

// ---- sdcard.prewarm_thumb(path) (v21, made async on the second core in v22) -----------
// v21: decoded `path` INLINE (on the main core) to populate the icon + preview caches
// tdeck_gallery_draw_image()/tdeck_gallery_view_open() would use, without touching the
// visible canvas. That's the SAME class of multi-second blocking call the rest of this file
// warns about repeatedly — moving WHEN it starts (only during "view" mode, only when idle)
// reduces how often it collides with a fresh touch, but can't stop an ALREADY-STARTED decode
// from blocking whatever the user does next. Real-hardware testing confirmed this: the list
// screen was still reported as freezing during thumbnail generation even after that
// mitigation, because a decode already running blocks the NEXT gesture too, not just the one
// that would have interrupted it.
//
// v22 actually removes the block instead of just making it rarer: the JPEG entropy decode —
// the expensive part, several seconds per Espressif's own docs for this decoder — now runs
// on a dedicated FreeRTOS task pinned to the SECOND core (see bgDecodeEnsureTask()/
// bgDecodeTaskFn() below). CONFIG_ARDUINO_RUNNING_CORE=1 in sdkconfig pins Arduino's
// loop()/lv_timer_handler() — and therefore every Lua app tick and touch dispatch — to core
// 1, so core 0 is free for this.
//
// WHY THE DECODE TASK NEVER TOUCHES THE SD CARD (the constraint that shapes everything
// below): the SD card sits on an SPI bus this firmware does not currently guard with any
// cross-core lock, and plenty of other code (GPS logging, mesh storage, Gallery's own other
// code paths) touches it from the main core all the time. Auditing and locking every
// existing SD call site across this whole firmware to make it safe to also touch from a
// second core is a much bigger and much harder to verify (without hardware access) change
// than this feature is worth. So instead: the MAIN core reads the whole JPEG file into a
// PSRAM buffer first (a plain sequential SD read — cheap relative to the decode, and no
// different in kind from what decodeJpegFastPreview() above already does inline), hands
// that buffer to the background task, and the background task decodes PURELY from RAM,
// never opening a file. All SD access — including writing the cache files once a decode
// completes — stays on the main core exactly as before; only the CPU-bound entropy decode
// itself moves.
//
// WHY IT'S SAFE FROM MEMORY CORRUPTION WITHOUT ANY LOCKING: every buffer the background
// task touches (bgJpegPool(), bgScratchBuf(), the per-job file copy) is its own dedicated
// allocation, never shared with anything the main core's OWN decode paths use
// (jpegPool(), persistentScratch(), video frame decode) — there's nothing to contend over.
// The only shared state is the small sBg* struct below, and it follows a strict
// single-producer/single-consumer handoff: the main core is the only writer while
// sBgBusy is false, the background task is the only writer while sBgBusy is true, and
// sBgBusy itself is always the LAST thing either side touches before handing control back —
// see bgDecodeTaskFn()'s comment.
//
// Bounded, not comprehensive: kBgScratchW/H (~96KB) plus each job's own file copy must fit
// a REAL-TIME PSRAM check (heap_caps_get_largest_free_block(), same defensive pattern as
// decodeJpegFastPreview() above) — persistentScratch() (~600KB) is very likely already
// resident by the time this runs (view mode always allocates it), so large/high-detail
// captures will often decline here and simply fall back to the existing on-demand decode
// whenever that photo is actually scrolled into view or opened — never worse than before
// this change, just not a guarantee for every single photo.
//
// Returns true if this call did something real (finished consuming a completed job, OR just
// started a new one) — the caller (prewarmNextThumbnail() in main.lua) treats that as "used
// up this tick's budget, try again next tick"; false means nothing happened (still running,
// nothing to warm, or this candidate didn't qualify) and the caller should try another
// candidate.
// v22: cheap cache-only check for the list screen (apps/gallery/main.lua's
// renderPendingThumbnail()) — a plain SD read of the small icon cache file if it exists, NO
// decode fallback at all, so this is always cheap (a KB-ish SD read) and never blocks for
// seconds like canvas.image() can on a cache miss. Lets the list screen poll "is it ready
// yet" every tick while a background prewarm_thumb() job is in flight, and only call
// canvas.image() (fast, guaranteed cache-hit at that point) once it actually is.
extern "C" bool tdeck_gallery_thumb_ready(const char *path)
{
    if (!path || !path[0])
        return false;
    return readThumbCache(path, kIconThumbW, kIconThumbH, sThumbCacheBuf);
}

// v5 (2026-08-20) : compagnon de thumb_ready() ci-dessus, pour que la liste (apps/gallery/
// main.lua) puisse distinguer "pas encore pret" (sablier, ca va arriver) de "n'arrivera
// jamais" (le decodage a vraiment echoue — voir writeThumbFailMarker()) et afficher autre
// chose qu'un sablier eternel pour ce cas.
extern "C" bool tdeck_gallery_thumb_failed(const char *path)
{
    if (!path || !path[0])
        return false;
    return readThumbFailMarker(path);
}

extern "C" bool tdeck_gallery_prewarm_thumb(const char *path)
{
    bgDecodeEnsureTask();

    // v25 (2026-08-21): claim persistentScratch()'s ~600KB block HERE, on this session's very
    // first prewarm call, instead of leaving it lazy until the user actually opens a photo.
    // Reported bug this was chasing: "Unreadable image: out of memory free 509KB / block
    // 359KB" right after deleting .thumbs and browsing the list a bit — free vs. largest-block
    // that far apart means fragmentation, not a genuinely full heap (the v9 header note above
    // measured ~815KB largest-block as the healthy baseline on this same hardware). Sequence:
    // browsing the list runs many prewarm_thumb() jobs below, each malloc'ing/freeing its own
    // differently-sized sBgFileBuf (one alloc/free cycle per not-yet-cached photo) — that
    // churn was never a problem for the SMALL fixed buffers (bgScratchBuf/bgJpegPool), but it
    // can leave the allocator without any single 600KB-contiguous run left by the time
    // persistentScratch() finally tries to grab one for the FIRST photo you open. Requesting
    // it here instead — before any sBgFileBuf churn has had a chance to run this session —
    // means it's carved out while PSRAM is still in its healthiest state. Cheap/idempotent:
    // persistentScratch() caches its pointer and returns instantly on every call after the
    // first, exactly like bgDecodeEnsureTask() above.
    persistentScratch();

    // 1) A job may still be running — check this FIRST, regardless of what `path` was
    //    passed this call. prewarmNextThumbnail() advances to a new candidate on every call
    //    whether or not the last one did anything, so `path` here is not reliably the job
    //    we started earlier.
    if (sBgBusy) {
        // v6 (2026-08-20) : filet de recuperation — l'utilisateur signale un sablier eternel
        // TOUJOURS present malgre le marqueur d'echec ajoute au tour precedent, ce qui n'est
        // explicable que si le decodage ne revient JAMAIS (bloque dans lgfx_jd_prepare/
        // lgfx_jd_decomp), pas s'il echoue proprement (auquel cas le marqueur aurait deja du
        // s'ecrire). Baisser la priorite de cette tache (fix precedent) a probablement change
        // le symptome : avant, un blocage assez long finissait par declencher le watchdog et
        // redemarrer la carte (recuperation "brutale" mais reelle) ; maintenant que la tache
        // partage le CPU avec IDLE0 au lieu de l'affamer, elle ne redemarre plus MAIS reste
        // bloquee indefiniment si le decodage lui-meme boucle sans jamais retourner — sBgBusy
        // ne repasse alors plus jamais a false, et TOUT le pipeline de vignettes est gele pour
        // le reste de la session (chaque appel ulterieur, meme pour un fichier different,
        // ressort ici immediatement). Ce filet detecte ce cas (job actif depuis trop longtemps)
        // et force la reprise : la tache bloquee est detruite et recreee, ce fichier est
        // marque en echec (evite de retomber dans le meme piege), et le pipeline redevient
        // utilisable. vTaskDelete() sur une tache prete/en cours de calcul (pas bloquee sur un
        // mutex qu'elle detiendrait — cette tache n'en detient aucun) est une operation FreeRTOS
        // standard, sans risque particulier ici.
        // v7 (2026-08-20) : 8000 -> 4000. Pendant qu'un job est bloque, TOUT le pipeline de
        // vignettes est gele (chaque appel ulterieur ressort au tout debut de ce bloc) — donc
        // meme si le reste de l'interface (defilement, touches) reste reactif, TOUTE vignette
        // pas encore en cache reste au sablier jusqu'a l'expiration du delai, pas seulement le
        // fichier en cause. 4s reste une marge confortable au-dessus du chemin normal (le
        // decodage rapide esp_new_jpeg est sous les 300ms par les mesures d'Espressif ; seul
        // TJpgDec, plus lent, tourne ici en tache de fond, d'ou une marge quand meme large) —
        // et le cout d'un faux positif (un decodage legitime mais inhabituellement lent,
        // interrompu puis marque en echec a tort) est faible et rare, contre un gain net en
        // reactivite perçue pour le cas frequent (fichier reellement bloque).
        // 2026-10-29 : le delai fixe de 4s depuis le DEBUT du job marquait a tort "echec
        // permanent" des photos simplement lentes a decoder (tache a priorite idle, donc
        // ralentie) -> "la generation ne marche pas pour toutes les photos". Maintenant :
        // bloque seulement si AUCUN progres (lecture/sortie du decodeur, voir sBgBeatMs) depuis
        // kBgNoProgressMs, avec un plafond absolu kBgJobTimeoutMs pour ne jamais geler a vie.
        constexpr uint32_t kBgNoProgressMs = 3000;
        constexpr uint32_t kBgJobTimeoutMs = 30000;
        uint32_t nowMs = millis();
        uint32_t lastProgress = sBgBeatMs > sBgJobStartMs ? sBgBeatMs : sBgJobStartMs;
        if (nowMs - sBgJobStartMs > kBgJobTimeoutMs || nowMs - lastProgress > kBgNoProgressMs) {
            ILOG_INFO("[gallery bg] job bloque depuis plus de %ums sur '%s' — abandon force, "
                     "tache recreee",
                     (unsigned)kBgJobTimeoutMs, sBgPath);
            if (sBgPath[0])
                writeThumbFailMarker(sBgPath, sBgFileLen);
            if (sBgTaskHandle) {
                vTaskDelete(sBgTaskHandle);
                sBgTaskHandle = nullptr;
            }
            if (sBgStartSem) {
                vSemaphoreDelete(sBgStartSem);
                sBgStartSem = nullptr;
            }
            if (sBgFileBuf) {
                heap_caps_free(sBgFileBuf);
                sBgFileBuf = nullptr;
            }
            sBgFileLen = 0;
            sBgBusy = false;
            return true; // budget de ce tick utilise a recuperer — on retentera au prochain
        }
        return false;
    }

    if (sBgFileBuf) {
        // sBgBusy just went false since a previous call saw it true — a job finished.
        // Consume it (this is where the actual cache WRITES happen, on the main core).
        if (sBgOk) {
            uint16_t *scratch = bgScratchBuf();
            applyExifFlipIfNeeded(sBgPath, scratch, sBgOutW, sBgOutH); // v23 — main core, SD read is fine here
            blitScratchRegionToCanvasRotated(scratch, sBgOutW, 0, 0, sBgOutW, sBgOutH, sThumbCacheBuf, kIconThumbW, 0,
                                             0, kIconThumbW, kIconThumbH,
                                             exifIconRotation(sBgPath)); // 0 = same as the plain blit
            writeThumbCache(sBgPath, kIconThumbW, kIconThumbH, sThumbCacheBuf, sBgFileLen);
            // 2026-10-30 : plus d'apercu plein ecran ecrit ici — ce decodage fait au plus 256x192,
            // l'etirer a 320x240 donnait des photos floues dans la visionneuse. Elle decode elle-meme.
        } else {
            // v5 : un VRAI decodage a ete tente (le fichier a bien ete lu, bgDecodeTaskFn() a
            // vraiment essaye) et a echoue — probablement un JPEG progressif (voir la note sur
            // writeThumbFailMarker()). Marque pour ne plus jamais retenter ce fichier.
            writeThumbFailMarker(sBgPath, sBgFileLen);
        }
        heap_caps_free(sBgFileBuf);
        sBgFileBuf = nullptr;
        sBgFileLen = 0;
        return true;
    }

    // 2) Idle — try to start a new job for the candidate we were just asked about.
    if (!path || !path[0])
        return false;
    if (!(endsWithNoCase(path, ".jpg") || endsWithNoCase(path, ".jpeg")))
        return false; // only photos get list thumbnails — see isImage()/isVideo() in main.lua

    if (readThumbCache(path, kIconThumbW, kIconThumbH, sThumbCacheBuf))
        return false; // already cached — nothing to warm
    if (readThumbFailMarker(path))
        return false; // v5 : deja tente et vraiment echoue — ne pas boucler dessus indefiniment

    uint32_t fileSize = fileSizeOf(path);
    if (!fileSize)
        return false;

    constexpr uint32_t kSlack = 32 * 1024;
    uint32_t needed = fileSize + (uint32_t)kBgScratchW * (uint32_t)kBgScratchH * 2 + kSlack;
    if (needed > (uint32_t)heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM))
        return false; // doesn't fit right now — see the "bounded, not comprehensive" note above

    uint8_t *buf = (uint8_t *)heap_caps_malloc(fileSize, MALLOC_CAP_SPIRAM);
    if (!buf)
        return false;
    FsFile f = SDFs.open(path, O_RDONLY);
    if (!f) {
        heap_caps_free(buf);
        return false;
    }
    uint32_t got = 0;
    while (got < fileSize) {
        int n = f.read(buf + got, fileSize - got);
        if (n <= 0)
            break;
        got += (uint32_t)n;
    }
    f.close();
    if (got != fileSize) {
        heap_caps_free(buf);
        return false;
    }

    snprintf(sBgPath, sizeof(sBgPath), "%s", path);
    sBgFileBuf = buf;
    sBgFileLen = fileSize;
    sBgOk = false;
    sBgJobStartMs = millis(); // v6 — see the timeout/recovery note in this function's first check
    sBgBeatMs = sBgJobStartMs;
    sBgBusy = true; // set LAST, right before waking the task — see bgDecodeTaskFn()'s comment
    xSemaphoreGive(sBgStartSem);
    return true;
}

// ---- canvas.view_open/view_draw/view_close: the stateful photo viewer (v5) -----------
// view_open() decodes `path` once into the shared persistentScratch(); view_draw() (called
// on every zoom/pan step from Lua) only re-crops/re-averages that buffer — see the v5
// header note for why re-decoding per frame would be too slow to feel like dragging.
extern "C" bool tdeck_gallery_view_open(const char *path)
{
    gView.valid = false;
    gView.isPreview = false;
    gView.upgradeFailed = false;
    gView.nativeDetail = false;
    gView.nativeDetailFailed = false;
    gView.origW = 0;
    gView.origH = 0;
    gLastError = kErrNone;
    gLastJdResult = -1;
    if (!path || !path[0]) {
        gLastError = kErrBadPath;
        return false;
    }
    snprintf(gView.path, sizeof(gView.path), "%s", path);
    gView.exifFlip180 = false;
    if (endsWithNoCase(path, ".jpg") || endsWithNoCase(path, ".jpeg")) {
        readJpegNativeDims(path, &gView.origW, &gView.origH); // v15: best-effort, see its own comment
        gView.exifFlip180 = readJpegExifOrientation180(path); // v23 — see the struct field's note
    }

    uint16_t *scratch = persistentScratch();
    if (!scratch) {
        gLastError = kErrOutOfMemory;
        return false;
    }

    int32_t sw = 0, sh = 0;
    bool ok = false;
    if (endsWithNoCase(path, ".jpg") || endsWithNoCase(path, ".jpeg")) {
        // v11: try the screen-size preview cache first — a hit is one small SD read, no
        // JPEG entropy decode at all (that decode is the ~3-5s/photo cost — see the v9/v11
        // header notes). Full resolution is only decoded lazily, on demand, the first time
        // the user actually zooms in — see tdeck_gallery_view_draw() below.
        if (readThumbCache(path, kPreviewW, kPreviewH, scratch)) {
            gLastDecodeMode = 0; // v12 diag: cache hit, no decode
            sw = kPreviewW;
            sh = kPreviewH;
            gView.isPreview = true;
            ok = true;
        } else {
            uint32_t knownSize = 0; // v14: filled in by decodeJpegFastPreview when it runs — see its note
#if ESP_NEW_JPEG_AVAILABLE
            // v12: try the fast SIMD decoder first, straight to preview size, before
            // falling back to the always-safe streaming decoder — see the header note.
            {
                uint16_t *fastBuf = nullptr;
                int32_t fw = 0, fh = 0;
                // 2026-10-30 (qualite) : decode a 640x480 DIRECTEMENT dans le tampon persistant, puis
                // moyenne en 320x240 (writePreviewCache = moyenne par blocs) au lieu de laisser le codec
                // reduire grossierement jusqu'a 320x240 (aliasing -> photo « degradee »).
                if (decodeJpegFastPreview(path, kMaxScratchW, kMaxScratchH, &fastBuf, &fw, &fh, scratch,
                                          (uint32_t)kMaxScratchW * kMaxScratchH * 2, &knownSize)) {
                    gLastDecodeMode = 1; // v12 diag: fast (esp_new_jpeg) path
                    sw = fw; // fastBuf == scratch (caller-owned destination)
                    sh = fh;
                    gView.isPreview = true;
                    ok = true;
                }
            }
#endif
            if (!ok) {
                gLastDecodeMode = 2; // v12 diag: TJpgDec streaming fallback
                // v9: streams straight from the SD card, no whole-file buffer — see header
                // note. Free to use the FULL scratch budget since nothing else needs PSRAM
                // alongside it.
                ok = decodeJpegDirectFromFile(path, scratch, &sw, &sh, kMaxScratchW, kMaxScratchH);
                gView.isPreview = false; // this decode is already full quality, no zoom upgrade needed
                knownSize = 0; // decodeJpegDirectFromFile doesn't hand this back — writePreviewCache looks it up
            }
            if (ok) {
                applyExifFlipIfNeeded(path, scratch, sw, sh); // v23 — before caching, see its note
                writePreviewCache(path, scratch, sw, sh, kPreviewW, kPreviewH, knownSize); // cache for next time
                if (gView.isPreview && (sw != kPreviewW || sh != kPreviewH)) {
                    // chemin rapide : on a decode plus grand que l'apercu ; relit l'apercu moyenne (320x240).
                    // Si la relecture echoue (SD), on garde le decodage 640x480 tel quel, sans « upgrade ».
                    if (readThumbCache(path, kPreviewW, kPreviewH, scratch)) {
                        sw = kPreviewW;
                        sh = kPreviewH;
                    } else {
                        gView.isPreview = false;
                    }
                }
            }
        }
    } else if (endsWithNoCase(path, ".png") || endsWithNoCase(path, ".bmp")) {
        // PNG/BMP (v9): LGFX_Sprite::drawPng/drawBmp only take a memory pointer, so this
        // path still needs the whole-file buffer AND the scratch buffer at once — asking for
        // less scratch here (480x360, still 1.5x the screen) leaves room for both inside the
        // measured ~800KB budget instead of competing with JPEG's full-size request above.
        sw = 480;
        sh = 360;
        ok = decodePngOrBmpToScratch(path, scratch, sw, sh);
    } else {
        gLastError = kErrUnsupportedFormat;
    }
    if (!ok)
        return false;

    gView.valid = true;
    gView.natW = sw;
    gView.natH = sh;
    return true;
}

// Short, stable machine-readable reason for the last tdeck_gallery_view_open() (or
// tdeck_gallery_draw_image()) failure — e.g. "oom", "filetoobig:512000/1572864" (actual
// size vs the cap), "jpeg:3" (raw TJpgDec JRESULT). apps/gallery/main.lua appends this to
// its "Image illisible" message so a failure report says exactly what to fix.
extern "C" int tdeck_gallery_last_error_code(void) { return (int)gLastError; }
extern "C" int tdeck_gallery_last_jpeg_result(void) { return gLastJdResult; }
extern "C" uint32_t tdeck_gallery_last_file_size(void) { return gLastFileSize; }

// v12 diag: which path the last JPEG preview decode actually took — see gLastDecodeMode's
// declaration near gLastFileSize above. 0 = pixel cache hit, 1 = esp_new_jpeg fast path,
// 2 = TJpgDec streaming fallback. apps/gallery/main.lua uses this to show the user exactly
// what ran instead of guessing from timing alone.
extern "C" int tdeck_gallery_last_decode_mode(void) { return gLastDecodeMode; }

// v14 diag: split timing for the last successful esp_new_jpeg (mode==1) decode — see
// gLastReadMs/gLastDecodeMs's declaration near gLastDecodeMode above. Both 0 if the last
// decode wasn't an esp_new_jpeg one (cache hit or TJpgDec fallback never touch these).
extern "C" uint32_t tdeck_gallery_last_read_ms(void) { return gLastReadMs; }
extern "C" uint32_t tdeck_gallery_last_decode_ms(void) { return gLastDecodeMs; }

// v15: the file size (bytes) of any path on the card — sdcard.size() in Lua. Used by the
// photo viewer to show "123 KB" / "1.4 MB" alongside the photo. Plain wrapper around the
// same fileSizeOf() the thumbnail/preview cache already uses internally.
extern "C" uint32_t tdeck_gallery_file_size(const char *path)
{
    if (!path || !path[0])
        return 0;
    return fileSizeOf(path);
}

// v15: the currently-viewed photo's REAL native pixel size (see readJpegNativeDims() and
// the origW/origH note on GalleryViewState) — apps/gallery/main.lua maps this back to
// "1MP"/"2MP"/"3MP" against the Photo app's known capture sizes. Returns false (leaving
// outW/outH untouched) if nothing is open or the size couldn't be determined (e.g. a
// non-JPEG file, or a JPEG whose header didn't parse).
extern "C" bool tdeck_gallery_last_image_dims(int32_t *outW, int32_t *outH)
{
    if (!gView.valid || gView.origW <= 0 || gView.origH <= 0)
        return false;
    if (outW)
        *outW = gView.origW;
    if (outH)
        *outH = gView.origH;
    return true;
}

// v8: "memoire insuffisante" alone doesn't say whether PSRAM is genuinely full or just
// fragmented (a big difference for what to do about it). free = total free PSRAM right
// now; largest = the biggest SINGLE contiguous block available — if free is comfortably
// bigger than what Gallery asked for but largest is much smaller than free, that's
// fragmentation (something else is interleaving allocations), not exhaustion.
extern "C" uint32_t tdeck_gallery_free_psram(void) { return (uint32_t)heap_caps_get_free_size(MALLOC_CAP_SPIRAM); }
extern "C" uint32_t tdeck_gallery_largest_free_psram_block(void)
{
    return (uint32_t)heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM);
}

// zoom >= 1.0 (1.0 = whole image); panCx/panCy in [0,1] = normalized centre of the visible
// window within the decoded image (0.5,0.5 = centred). Cheap: no file I/O, no JPEG decode.
// rotation (v15): 0=none, 1=90 CW, 2=180, 3=270 CW — see blitScratchRegionToCanvasRotated()
// above. Purely a display transform; never touches the source file or persistentScratch()'s
// contents, so it costs nothing extra to call on every redraw (zoom/pan/rotate all share
// this one call).
extern "C" bool tdeck_gallery_view_draw(int x, int y, int w, int h, float zoom, float panCx, float panCy,
                                        int rotation)
{
    if (!gView.valid || w <= 0 || h <= 0)
        return false;

    uint16_t *buf = nullptr;
    int32_t cw = 0, ch = 0;
    uint32_t stridePx = 0;
    if (!tdeck_ui_canvas_raw(&buf, &cw, &ch, &stridePx))
        return false;
    if (!clipToCanvas(cw, ch, x, y, w, h))
        return false;

    if (!(zoom >= 1.0f)) // also catches NaN
        zoom = 1.0f;
    if (!(panCx >= 0.0f && panCx <= 1.0f))
        panCx = 0.5f;
    if (!(panCy >= 0.0f && panCy <= 1.0f))
        panCy = 0.5f;

    // v22: top zoom tier ("native detail") — see decodeJpegRoiFromFile()'s header note for
    // why this exists: kMaxScratchW/H (~600KB) is this app's whole PSRAM decode budget, so
    // showing the WHOLE photo (even at the lower zoom tiers below) can never show more real
    // detail than that many pixels spread across the ENTIRE image — confirmed against a real
    // photo with small text: legible zoomed on a computer, still pixelated at the old zoom
    // ceiling here. This tier trades "the whole photo visible" for "this specific area at
    // true 1:1 native pixel detail" by decoding a WINDOW around the current pan position
    // instead of the whole image — same buffer, same decode-time cost, real detail instead
    // of upscaled softness. zoom no longer scales anything further once in this tier (1:1 is
    // already the most detail there is); ZOOM_LEVELS in main.lua reaching 4.0 is what
    // crosses kNativeDetailZoomThreshold to get here.
    // 2026-10-30: ZOOM_LEVELS in main.lua now has 5 steps (1.0, 1.5, 2.0, 3.0, 4.0). From 2.5 up
    // this windowed tier is used; 4.0 (>= 3.5) is native 1:1 as before, and the NEW 3.0 step is
    // the same window decoded at HALF resolution (1 screen pixel = 2 file pixels) — bridging the
    // big jump between the whole-image 2.0 step and native 1:1. All window math below is done in
    // the scaled space (origW>>div x origH>>div); panCx/panCy stay fractions of the whole photo.
    constexpr float kNativeDetailZoomThreshold = 2.5f; // between ZOOM_LEVELS' 2.0 and 3.0 steps
    // 2026-11-17: "le zoom retrecit au niveau 3" fix. This windowed tier shows w x h screen pixels
    // out of a (origW>>div) x (origH>>div) image, i.e. an effective magnification (vs. the
    // whole photo fitted to the viewer) of fitScale / 2^div, where fitScale = how many file pixels
    // per screen pixel the whole-photo view uses. For a photo that isn't big enough (e.g. 1024x768:
    // fitScale 3.2, half-res => 1.6x) that magnification is BELOW the previous 2.0 step, so the
    // image visibly shrank when zooming in. Only use a tier when it magnifies more than the 2.0
    // step it follows (kMinTierMag, with margin); half-res only if even half-res clears that bar,
    // otherwise native; and if even native can't (tiny photos), skip this tier entirely and let the
    // whole-image path below (which clamps zoom to what the decode can show crisply) handle it.
    constexpr float kMinTierMag = 2.25f;
    float fitScale = 0.0f;
    if (gView.origW > 0 && gView.origH > 0) {
        float sx = (float)gView.origW / (float)w, sy = (float)gView.origH / (float)h;
        fitScale = sx > sy ? sx : sy;
    }
    bool wantNativeDetail = zoom >= kNativeDetailZoomThreshold && fitScale >= kMinTierMag;
    int detDiv = (zoom >= 3.5f) ? 0 : 1;
    if (fitScale / 2.0f < kMinTierMag)
        detDiv = 0; // half-res wouldn't magnify more than the previous step: use native instead
    if (gView.origW > 0 && gView.origH > 0 && ((gView.origW >> detDiv) < w || (gView.origH >> detDiv) < h))
        detDiv = 0; // photo too small for a half-resolution window: fall back to native
    const int32_t detW = gView.origW >> detDiv, detH = gView.origH >> detDiv;

    if (wantNativeDetail && !gView.nativeDetailFailed) {
        int32_t winW = detW < kMaxScratchW ? detW : kMaxScratchW;
        int32_t winH = detH < kMaxScratchH ? detH : kMaxScratchH;
        // What we actually need to show right now: viewport-sized, native pixels, 1:1 —
        // positioned in the photo's own native coordinates via panCx/panCy (same "fraction
        // of the whole photo" meaning panCx/panCy always have, regardless of what's
        // currently decoded — see the function header comment).
        int32_t needX = (int32_t)(panCx * detW - w / 2.0f);
        int32_t needY = (int32_t)(panCy * detH - h / 2.0f);
        if (needX < 0)
            needX = 0;
        if (needY < 0)
            needY = 0;
        if (needX + w > detW)
            needX = detW - w;
        if (needY + h > detH)
            needY = detH - h;

        // Redecode only if the currently-decoded window (if any) doesn't already cover what
        // we need — i.e. only when panning far enough to approach its edge. The window is
        // deliberately much bigger than the viewport (up to kMaxScratchW/H), so this should
        // be rare in normal use, not a redecode on every drag frame.
        bool haveWindow = gView.nativeDetail && gView.winDiv == detDiv && gView.winW == winW && gView.winH == winH &&
                          needX >= gView.winX && needX + w <= gView.winX + winW && needY >= gView.winY &&
                          needY + h <= gView.winY + winH;
        if (!haveWindow) {
            int32_t winX = needX - (winW - w) / 2;
            int32_t winY = needY - (winH - h) / 2;
            if (winX < 0)
                winX = 0;
            if (winY < 0)
                winY = 0;
            if (winX + winW > detW)
                winX = detW - winW;
            if (winY + winH > detH)
                winY = detH - winH;

            // v23: when this photo carries the EXIF 180 tag, the FILE stores raw (unflipped)
            // sensor pixels but winX/winY above were computed in DISPLAY-space (matching what
            // apps/gallery/main.lua's pan tracks — where the user actually dragged on screen).
            // Decoding straight from winX/winY would grab the wrong region and, worse, a plain
            // whole-buffer reversal (like applyExifFlipIfNeeded uses elsewhere) doesn't work
            // for a WINDOWED decode — it would need the window's SELECTION mirrored too, not
            // just its pixels reversed. So: decode from the FILE-space MIRROR of this window
            // (still raw/unflipped pixels), and let the rotation-aware blit below do the
            // actual flip at render time using an equally-mirrored crop rect — see the
            // gView.exifFlip180 block a few lines down for the matching blit-side math. Worked
            // out by hand (mirroring is an involution: mirroring the window position AND
            // reading it back-to-front within that position composes to exactly one 180 flip
            // of the requested display region — not zero, not two).
            int32_t decodeX = gView.exifFlip180 ? (detW - winW - winX) : winX;
            int32_t decodeY = gView.exifFlip180 ? (detH - winH - winY) : winY;
            uint16_t *scratch = persistentScratch();
            if (scratch && gView.path[0] &&
                decodeJpegRoiFromFile(gView.path, scratch, decodeX, decodeY, winW, winH, detDiv)) {
                gView.nativeDetail = true;
                gView.winDiv = detDiv;
                gView.winX = winX;
                gView.winY = winY;
                gView.winW = winW;
                gView.winH = winH;
                gView.natW = winW; // kept in sync for consistency, not read while nativeDetail
                gView.natH = winH; // is true, but harmless to have it reflect reality
            } else {
                gView.nativeDetailFailed = true;
            }
        }
    } else if (gView.nativeDetail) {
        // Zoomed back out below the threshold — persistentScratch() holds a native WINDOW
        // now, not the whole-image decode the lower tiers expect. Restore the cheap 320x240
        // preview from its SD cache (view_open() always tries to write one) rather than
        // leaving stale/mismatched data in the buffer or forcing a fresh full decode.
        gView.nativeDetail = false;
        gView.upgradeFailed = false;
        uint16_t *scratch = persistentScratch();
        if (scratch && readThumbCache(gView.path, kPreviewW, kPreviewH, scratch)) {
            gView.natW = kPreviewW;
            gView.natH = kPreviewH;
        }
        gView.isPreview = true;
    }

    if (gView.nativeDetail) {
        // Crop is always exactly the viewport, 1:1 native pixels, no further zoom scaling —
        // see the comment above. WINDOW-relative coordinates: persistentScratch() only holds
        // the winX/winY..winX+winW/winY+winH sub-region, not the whole photo.
        const int32_t wdW = gView.origW >> gView.winDiv, wdH = gView.origH >> gView.winDiv; // window's scaled space
        int32_t cropX = (int32_t)(panCx * wdW - w / 2.0f) - gView.winX;
        int32_t cropY = (int32_t)(panCy * wdH - h / 2.0f) - gView.winY;
        if (cropX < 0)
            cropX = 0;
        if (cropY < 0)
            cropY = 0;
        if (cropX + w > gView.winW)
            cropX = gView.winW - w;
        if (cropY + h > gView.winH)
            cropY = gView.winH - h;
        // v23: scratch holds FILE-space (unflipped) pixels for a window that was itself
        // decoded from the MIRROR position when gView.exifFlip180 — see the matching note
        // above where decodeX/decodeY are computed. cropX/cropY just above are in
        // DISPLAY-space (relative to the nominal, unmirrored window), so they need mirroring
        // WITHIN the window before use, and rotation gets +180 composed in so the existing
        // rotation==2 back-to-front read performs the one flip that's actually needed.
        int32_t blitCropX = cropX, blitCropY = cropY;
        int blitRotation = rotation;
        if (gView.exifFlip180) {
            blitCropX = gView.winW - w - cropX;
            blitCropY = gView.winH - h - cropY;
            blitRotation = (rotation + 2) % 4;
        }
        blitScratchRegionToCanvasRotated(persistentScratch(), gView.winW, blitCropX, blitCropY, w, h, buf, stridePx,
                                         x, y, w, h, blitRotation);
        return true;
    }

    // ---- below: the existing whole-image path (zoom levels under the native-detail
    // threshold) — unchanged from before v22. ----

    // v11: the buffer currently in persistentScratch() might only be the 320x240 preview
    // (see view_open above) — cropping THAT further for zoom would just show blocky
    // enlarged pixels, not real detail. Upgrade to one real full-resolution decode the
    // first time zoom is actually requested, paying the entropy-decode cost only when the
    // user asks to see more detail rather than on every photo just to browse past it.
    // Best-effort: on failure, keep using the preview at whatever quality it has rather
    // than breaking the view, and don't retry every drag frame after a real failure.
    if (gView.isPreview && zoom > 1.0f && !gView.upgradeFailed) {
        uint16_t *scratch = persistentScratch();
        int32_t fw = 0, fh = 0;
        bool upgraded = false;
#if ESP_NEW_JPEG_AVAILABLE
        // v13: try esp_new_jpeg first, decoding straight into persistentScratch() (no extra
        // output allocation — see the v13 note on decodeJpegFastPreview() above) so the
        // real-time PSRAM check only needs the compressed file itself to fit, not the file
        // PLUS a second ~600KB buffer. Still declines gracefully (falls through to the
        // unconditionally-safe TJpgDec path below) for files too big to fit — most full-
        // resolution camera JPEGs still will, this mainly helps smaller/downscaled ones.
        if (scratch && gView.path[0]) {
            uint16_t *fastBuf = nullptr; // will just be set to `scratch` itself on success
            if (decodeJpegFastPreview(gView.path, kMaxScratchW, kMaxScratchH, &fastBuf, &fw, &fh, scratch,
                                       (uint32_t)kMaxScratchW * kMaxScratchH * 2)) {
                gLastDecodeMode = 1; // v12/v13 diag: fast (esp_new_jpeg) path
                gView.natW = fw;
                gView.natH = fh;
                gView.isPreview = false;
                upgraded = true;
            }
        }
#endif
        if (!upgraded) {
            if (scratch && gView.path[0] &&
                decodeJpegDirectFromFile(gView.path, scratch, &fw, &fh, kMaxScratchW, kMaxScratchH)) {
                gLastDecodeMode = 2; // v12/v13 diag: TJpgDec streaming fallback
                gView.natW = fw;
                gView.natH = fh;
                gView.isPreview = false;
            } else {
                gView.upgradeFailed = true;
            }
        }
    }

    // 2026-08-19: zoom quality bug. ZOOM_LEVELS' top step (2.0) assumed the "upgrade" decode
    // above always lands exactly on kMaxScratchW/H (640x480) — see the comment on ZOOM_LEVELS.
    // In practice esp_new_jpeg/TJpgDec only offer coarse scale steps (roughly powers of two),
    // and most real capture resolutions (2048x1536, 1600x1200, 1024x768...) don't divide
    // evenly into 640x480, so the scale step actually picked UNDERSHOOTS the 640x480 target —
    // gView.natW/H already reflects the REAL achieved size (fw/fh from the decode, not the
    // requested kMaxScratchW/H). Cropping to sw/zoom using the requested target while the
    // source is actually smaller means blitScratchRegionToCanvasRotated() below upscales
    // beyond the real decoded resolution, which is exactly the softness that was reported.
    // Fix: clamp zoom to what the ACTUAL decoded resolution can show without upscaling,
    // relative to the preview it's zooming from. If the upgrade never ran, or failed, natW/H
    // is still the kPreviewW/H-sized preview, so this clamps zoom back to 1.0 in that case too
    // — showing the sharpest available image rather than a blurry enlargement of the preview.
    int32_t sw = gView.natW, sh = gView.natH;
    if (kPreviewW > 0 && sw > 0) {
        float maxCrispZoom = (float)sw / (float)kPreviewW;
        if (zoom > maxCrispZoom)
            zoom = maxCrispZoom;
        if (zoom < 1.0f)
            zoom = 1.0f;
    }
    int32_t cropW = (int32_t)(sw / zoom + 0.5f);
    int32_t cropH = (int32_t)(sh / zoom + 0.5f);
    if (cropW < 1)
        cropW = 1;
    if (cropH < 1)
        cropH = 1;
    if (cropW > sw)
        cropW = sw;
    if (cropH > sh)
        cropH = sh;

    // panCx/panCy already clamped near the top of this function.
    int32_t cropX = (int32_t)(panCx * sw - cropW / 2.0f);
    int32_t cropY = (int32_t)(panCy * sh - cropH / 2.0f);
    if (cropX < 0)
        cropX = 0;
    if (cropY < 0)
        cropY = 0;
    if (cropX + cropW > sw)
        cropX = sw - cropW;
    if (cropY + cropH > sh)
        cropY = sh - cropH;

    // v6 (2026-08-20, corrige v5 ci-dessous qui ne marchait pas) : v5 utilisait cropW/cropH
    // (derives de gView.natW/natH) pour decider s'il fallait letterboxer — mais natW/natH,
    // des qu'un aperçu 320x240 est mis en cache (writePreviewCache(), quasiment toujours le
    // cas des qu'une photo a deja ete ouverte une fois), valent TOUJOURS 320x240 : le cache
    // lui-meme ETIRE deja la source dans ce format fixe a l'ECRITURE, bien avant que ce code
    // ne s'execute. cropW/cropH restent donc toujours dans un rapport 4:3, meme pour une
    // photo authentiquement portrait — la condition ne se declenchait jamais. gView.origW/
    // origH (lus une seule fois par tdeck_gallery_view_open() via readJpegNativeDims(), qui
    // parse directement l'en-tete JPEG du FICHIER) donnent le VRAI rapport, independamment
    // de ce qui est stocke dans le cache — c'est ce qu'il fallait utiliser depuis le debut.
    //
    // Pourquoi ca reste correct meme si scratch contient une image deja etiree en 320x240 :
    // etirer un contenu deja etire par un facteur qui recompose exactement le bon rapport
    // d'aspect annule la distorsion — demontre a la main : un pixel a la fraction (fx,fy) de
    // l'original se retrouve, apres l'etirement du cache (facteur kPreviewW/origW en X,
    // kPreviewH/origH en Y), a la position (fx*kPreviewW, fy*kPreviewH) dans le cache ; en
    // rewetirant ensuite ce cache entier vers une case fitW x fitH proportionnee a origW:origH,
    // ce meme pixel atterrit a (fx*fitW, fy*fitH) — exactement sa position correcte dans un
    // rendu proportionne de l'original. Fonctionne aussi si scratch N'EST PAS etire (decodage
    // frais qui preserve deja le vrai rapport, ex. le decodage "upgrade" plein zoom) : dans ce
    // cas cropW:cropH == origW:origH deja, donc fitW:fitH tombe sur le meme rapport — un
    // etirement uniforme normal, sans effet de composition a corriger.
    if (gView.origW > 0 && gView.origH > 0 && gView.origW < gView.origH && rotation == 0) {
        int64_t fitH = h, fitW = (int64_t)h * gView.origW / gView.origH;
        if (fitW > w) {
            fitW = w;
            fitH = (int64_t)w * gView.origH / gView.origW;
        }
        if (fitW < 1)
            fitW = 1;
        if (fitH < 1)
            fitH = 1;
        int offX = x + (int)((w - fitW) / 2);
        int offY = y + (int)((h - fitH) / 2);
        for (int dy = 0; dy < h; dy++) {
            uint16_t *dstRow = buf + (size_t)(y + dy) * stridePx + x;
            for (int dx = 0; dx < w; dx++)
                dstRow[dx] = 0; // letterbox bars
        }
        blitScratchRegionToCanvas(persistentScratch(), sw, cropX, cropY, cropW, cropH, buf, stridePx, offX, offY,
                                  (int)fitW, (int)fitH);
        return true;
    }

    blitScratchRegionToCanvasRotated(persistentScratch(), sw, cropX, cropY, cropW, cropH, buf, stridePx, x, y, w, h,
                                     rotation);
    return true;
}

extern "C" void tdeck_gallery_view_close(void)
{
    gView.valid = false; // the shared scratch buffer itself stays allocated for the session — see v6 note
}

// v6: called once from tdeck_lua_app_stop() — i.e. whenever ANY Lua app closes, not just
// Gallery — to hand the session buffers back to the rest of the device. Cheap/harmless if
// Gallery was never opened (both pointers are already null). Callers must invalidate
// gView/gVid first (tdeck_gallery_view_close()/tdeck_gallery_video_close()); this function
// doesn't touch that state itself, only the memory it may have been pointing at.
extern "C" void tdeck_gallery_release_buffers(void)
{
    if (gFileBuf) {
        heap_caps_free(gFileBuf);
        gFileBuf = nullptr;
    }
    if (gScratchBuf) {
        heap_caps_free(gScratchBuf);
        gScratchBuf = nullptr;
    }
    // 2026-11-19 : rend aussi la RAM INTERNE prise par Gallery (pools JPEG 2 x 24 Ko, pile de la tache
    // de decodage 12 Ko) — necessaire pour que le BLE (Bluetooth) trouve assez de RAM interne.
    // On ne touche a la tache de fond que si elle est au repos (sBgBusy == false).
    if (!sBgBusy) {
        if (sBgTaskHandle) {
            vTaskDelete(sBgTaskHandle);
            sBgTaskHandle = nullptr;
        }
        if (sBgStartSem) {
            vSemaphoreDelete(sBgStartSem);
            sBgStartSem = nullptr;
        }
        if (sBgFileBuf) {
            heap_caps_free(sBgFileBuf);
            sBgFileBuf = nullptr;
            sBgFileLen = 0;
        }
        if (sBgJpegPool) {
            heap_caps_free(sBgJpegPool);
            sBgJpegPool = nullptr;
        }
        if (sBgScratchBuf) {
            heap_caps_free(sBgScratchBuf);
            sBgScratchBuf = nullptr;
        }
        if (sThumbCacheBufP) {
            heap_caps_free(sThumbCacheBufP);
            sThumbCacheBufP = nullptr;
        }
        if (sPreviewRowBatchP) {
            heap_caps_free(sPreviewRowBatchP);
            sPreviewRowBatchP = nullptr;
        }
        if (sJpegReadAheadP) {
            heap_caps_free(sJpegReadAheadP);
            sJpegReadAheadP = nullptr;
        }
    }
    if (sJpegPool) {
        heap_caps_free(sJpegPool);
        sJpegPool = nullptr;
    }
}

// ---- video.open/frame/close: a minimal RIFF/AVI reader for Motion-JPEG ---------
//
// An AVI file is a RIFF container: chunks tagged with a 4-byte id + a 4-byte little-
// endian length. The pieces this reader actually needs:
//   RIFF <size> "AVI "
//     LIST <size> "hdrl"
//       "avih" <54 bytes>   - dwMicroSecPerFrame @0, dwWidth @32, dwHeight @36
//       LIST "strl" ...     - per-stream detail; SKIPPED (single-video-stream MJPEG
//                             is the only thing this player promises to handle)
//     LIST <size> "movi"    - the payload: a run of chunks, each either "##dc"
//                             (compressed video frame - what we want) or "##wb"
//                             (audio - skipped; this player is silent)
//     "idx1" ...            - an index we don't need (we just walk movi in order)
//
// Every chunk is padded to an even length on disk (if <size> is odd, one pad byte
// follows) — the `+ (size & 1)` below accounts for that everywhere a chunk is skipped.
namespace
{

struct GalleryVideoState {
    FsFile file;
    bool isOpen = false;
    uint32_t moviEnd = 0;
    uint8_t *frameBuf = nullptr;   // raw JPEG bytes for the chunk currently being read
    uint32_t frameBufCap = 0;
    // No separate decoded-pixel buffer here: decodeJpegDirect() writes into the shared
    // persistentScratch() (v5), same one canvas.image()/the viewer use — safe because
    // video playback and photo browsing/viewing are mutually exclusive UI states.
};
GalleryVideoState gVid;

// Frees just the raw-JPEG-bytes buffer (grows on demand as bigger frames turn up —
// see tdeck_gallery_video_frame()).
void videoFreeFrameBuf()
{
    if (gVid.frameBuf) {
        heap_caps_free(gVid.frameBuf);
        gVid.frameBuf = nullptr;
        gVid.frameBufCap = 0;
    }
}

bool readU32LE(FsFile &f, uint32_t &v)
{
    uint8_t b[4];
    if (f.read(b, 4) != 4)
        return false;
    v = (uint32_t)b[0] | ((uint32_t)b[1] << 8) | ((uint32_t)b[2] << 16) | ((uint32_t)b[3] << 24);
    return true;
}

bool readFourCC(FsFile &f, char out[5])
{
    if (f.read((uint8_t *)out, 4) != 4)
        return false;
    out[4] = 0;
    return true;
}

} // namespace

extern "C" void tdeck_gallery_video_close(void)
{
    if (gVid.isOpen)
        gVid.file.close();
    gVid.isOpen = false;
    gVid.moviEnd = 0;
    videoFreeFrameBuf();
}

// video.open(path) -> ok, width, height, msPerFrame (Lua side). Parses just enough
// of the AVI header to find the 'movi' data and (best-effort) the frame size/rate,
// then leaves the file positioned at the first frame chunk, ready for
// tdeck_gallery_video_frame() to start pulling frames.
extern "C" bool tdeck_gallery_video_open(const char *path, int32_t *outW, int32_t *outH, uint32_t *outUsPerFrame)
{
    tdeck_gallery_video_close();
    tdeck_gallery_view_close(); // about to reuse the shared scratch buffer for frames — invalidate any cached photo
    if (!path || !path[0] || strstr(path, ".."))
        return false;

    gVid.file = SDFs.open(path, O_RDONLY);
    if (!gVid.file)
        return false;

    char id[5];
    uint32_t sz;
    bool ok = readFourCC(gVid.file, id) && strcmp(id, "RIFF") == 0 && readU32LE(gVid.file, sz) &&
              readFourCC(gVid.file, id) && strcmp(id, "AVI ") == 0;
    if (!ok) {
        gVid.file.close();
        return false;
    }

    int32_t width = 0, height = 0;
    uint32_t usPerFrame = 33333; // ~30fps default if "avih" is missing/short
    bool foundMovi = false;

    for (int guard = 0; guard < 2000 && !foundMovi; guard++) {
        char cid[5];
        uint32_t csz;
        if (!readFourCC(gVid.file, cid) || !readU32LE(gVid.file, csz))
            break; // EOF / truncated before we ever found 'movi'

        if (strcmp(cid, "LIST") == 0) {
            char listType[5];
            if (!readFourCC(gVid.file, listType))
                break;
            uint32_t contentLeft = (csz >= 4) ? (csz - 4) : 0;
            uint32_t contentEnd = (uint32_t)gVid.file.position() + contentLeft;

            if (strcmp(listType, "movi") == 0) {
                gVid.moviEnd = contentEnd; // file position is already right at the first frame chunk
                foundMovi = true;
                break;
            }
            if (strcmp(listType, "hdrl") == 0) {
                for (int g2 = 0; g2 < 200 && (uint32_t)gVid.file.position() < contentEnd; g2++) {
                    char sid[5];
                    uint32_t ssz;
                    if (!readFourCC(gVid.file, sid) || !readU32LE(gVid.file, ssz))
                        break;
                    uint32_t next = (uint32_t)gVid.file.position() + ssz + (ssz & 1);
                    if (strcmp(sid, "avih") == 0 && ssz >= 40) {
                        uint32_t v;
                        if (readU32LE(gVid.file, v) && v)
                            usPerFrame = v;
                        gVid.file.seekCur(28); // skip to dwWidth (avih byte offset 32; 4 already read above)
                        uint32_t w32, h32;
                        if (readU32LE(gVid.file, w32))
                            width = (int32_t)w32;
                        if (readU32LE(gVid.file, h32))
                            height = (int32_t)h32;
                    }
                    gVid.file.seekSet(next);
                }
                gVid.file.seekSet(contentEnd);
                continue;
            }
            gVid.file.seekSet(contentEnd); // some other LIST type (e.g. "INFO") — not needed
            continue;
        }

        uint32_t next = (uint32_t)gVid.file.position() + csz + (csz & 1);
        if (!gVid.file.seekSet(next))
            break;
    }

    if (!foundMovi) {
        gVid.file.close();
        return false;
    }

    gVid.isOpen = true;
    if (outW)
        *outW = width;
    if (outH)
        *outH = height;
    if (outUsPerFrame)
        *outUsPerFrame = usPerFrame;
    return true;
}

// video.frame(x, y, w, h) -> true if a frame was decoded and drawn (or at least
// consumed — a single corrupt frame doesn't stop playback), false once the 'movi'
// data is exhausted (the caller decides whether to loop by calling video.open again).
extern "C" bool tdeck_gallery_video_frame(int x, int y, int w, int h)
{
    if (!gVid.isOpen)
        return false;

    for (int guard = 0; guard < 500; guard++) {
        if ((uint32_t)gVid.file.position() >= gVid.moviEnd)
            return false; // reached the end of the video data

        char cid[5];
        uint32_t csz;
        if (!readFourCC(gVid.file, cid) || !readU32LE(gVid.file, csz))
            return false; // truncated/corrupt — stop rather than spin

        uint32_t next = (uint32_t)gVid.file.position() + csz + (csz & 1);
        bool isVideoChunk = (cid[2] == 'd' && cid[3] == 'c'); // "##dc" = compressed video frame; "##wb" = audio, skipped

        if (!isVideoChunk || csz == 0 || csz > 400000) { // 400KB: generous ceiling, guards against a corrupt size
            gVid.file.seekSet(next);
            continue;
        }

        if (csz > gVid.frameBufCap) {
            videoFreeFrameBuf();
            gVid.frameBuf = (uint8_t *)heap_caps_malloc(csz, MALLOC_CAP_SPIRAM);
            if (!gVid.frameBuf) {
                gVid.frameBufCap = 0;
                gVid.file.seekSet(next);
                continue; // couldn't get memory for this one frame — skip it, try the next
            }
            gVid.frameBufCap = csz;
        }

        // Loop rather than trust one read() call to return the whole chunk — see the v3
        // header note: a short read here would feed a truncated JPEG to the decoder.
        uint32_t got = 0;
        while (got < csz) {
            int n = gVid.file.read(gVid.frameBuf + got, csz - got);
            if (n <= 0)
                break;
            got += (uint32_t)n;
        }
        gVid.file.seekSet(next); // always advance past this chunk, whether or not the rest below succeeds

        if (got != csz)
            return true; // short read: still counts as "consumed a frame", keeps playback moving

        uint16_t *buf = nullptr;
        int32_t cw = 0, ch = 0;
        uint32_t stridePx = 0;
        int dx = x, dy = y, dw = w, dh = h;
        if (tdeck_ui_canvas_raw(&buf, &cw, &ch, &stridePx) && clipToCanvas(cw, ch, dx, dy, dw, dh)) {
            // v4: same direct decodeJpegDirect() as the photo path — bypasses LGFX_Sprite's
            // affine scaler, which the diagnostic work identified as the actual suspect (the
            // raw decoder itself tested correct against the real hardware's JPEG output; see
            // the v4 header note up top). v5: writes into the shared persistentScratch() —
            // no per-frame malloc/free anymore, see the v5 header note.
            uint16_t *scratch = persistentScratch();
            int32_t sw = 0, sh = 0;
            if (scratch && decodeJpegDirect(gVid.frameBuf, csz, scratch, &sw, &sh, kMaxScratchW, kMaxScratchH)) {
                blitScratchToCanvas(scratch, sw, sh, buf, stridePx, dx, dy, dw, dh);
            }
        }
        return true;
    }
    return false; // guard tripped — something's wrong with this file; stop instead of looping forever
}


// =============================================================================================
// T-PIX (2026-11-17) : acces binaire a la carte SD pour l'app T-Pix (photos en LoRa).
// Un fichier ouvert en lecture (emetteur) et un en ecriture (recepteur) a la fois, jamais plus.
// Declares cote Lua dans TDeckLua.cpp (pix.open_read / read / wr_open / write / crc ...).
// Pas jailles a /apps/<app>/ : T-Pix lit une photo de /DCIM et y ecrit la photo recue, comme Photo.
// =============================================================================================
static FsFile gPixRd, gPixWr;

// Ouvre `path` en lecture. Renvoie sa taille, ou -1 si impossible.
extern "C" int32_t tdeck_pix_rd_open(const char *path)
{
    if (gPixRd)
        gPixRd.close();
    if (!path || !path[0])
        return -1;
    gPixRd = SDFs.open(path, O_RDONLY);
    if (!gPixRd)
        return -1;
    return (int32_t)gPixRd.fileSize();
}

// Lit jusqu'a n octets a partir de `off`. Renvoie le nombre d'octets lus, -1 en cas d'erreur.
// Boucle sur read() : SdFat a le droit de renvoyer moins que demande (voir readWholeFile).
extern "C" int tdeck_pix_rd_read(uint32_t off, uint8_t *buf, int n)
{
    if (!gPixRd || !buf || n <= 0 || !gPixRd.seekSet(off))
        return -1;
    int got = 0;
    while (got < n) {
        int r = gPixRd.read(buf + got, n - got);
        if (r <= 0)
            break;
        got += r;
    }
    return got;
}

extern "C" void tdeck_pix_rd_close(void)
{
    if (gPixRd)
        gPixRd.close();
}

// Ouvre/cree `path` pour des ecritures a des positions quelconques (les paquets LoRa arrivent
// dans le desordre). SdFat refuse un seek apres la fin du fichier : on le PRE-REMPLIT donc de
// zeros a la taille finale. keep=true : si le fichier existe deja avec exactement cette taille
// (reprise d'un transfert interrompu), on le garde tel quel.
extern "C" bool tdeck_pix_wr_open(const char *path, uint32_t size, bool keep)
{
    if (gPixWr)
        gPixWr.close();
    if (!path || !path[0] || size == 0)
        return false;
    if (keep && SDFs.exists(path)) {
        gPixWr = SDFs.open(path, O_RDWR);
        if (gPixWr && (uint32_t)gPixWr.fileSize() == size)
            return true;
        if (gPixWr)
            gPixWr.close();
    }
    gPixWr = SDFs.open(path, O_RDWR | O_CREAT | O_TRUNC);
    if (!gPixWr)
        return false;
    static const uint8_t zeros[1024] = {0};
    uint32_t left = size;
    while (left) {
        int n = left > sizeof(zeros) ? (int)sizeof(zeros) : (int)left;
        if (gPixWr.write(zeros, n) != n) {
            gPixWr.close();
            return false;
        }
        left -= (uint32_t)n;
    }
    gPixWr.sync();
    return true;
}

extern "C" bool tdeck_pix_wr_write(uint32_t off, const uint8_t *buf, int n)
{
    if (!gPixWr || !buf || n <= 0 || !gPixWr.seekSet(off))
        return false;
    return gPixWr.write(buf, n) == n;
}

extern "C" void tdeck_pix_wr_sync(void)
{
    if (gPixWr)
        gPixWr.sync();
}

extern "C" void tdeck_pix_wr_close(void)
{
    if (gPixWr) {
        gPixWr.sync();
        gPixWr.close();
    }
}

// CRC-32 (zlib / IEEE 802.3, identique a zlib.crc32 de Python) d'un fichier entier.
// Renvoie 0xFFFFFFFF + 1 (= 4294967296) si le fichier est illisible, pour ne jamais ressembler a un CRC.
extern "C" int64_t tdeck_pix_file_crc(const char *path)
{
    static uint32_t table[256];
    static bool ready = false;
    if (!ready) {
        for (uint32_t i = 0; i < 256; i++) {
            uint32_t c = i;
            for (int k = 0; k < 8; k++)
                c = (c & 1) ? (0xEDB88320u ^ (c >> 1)) : (c >> 1);
            table[i] = c;
        }
        ready = true;
    }
    if (!path || !path[0])
        return 0x100000000LL;
    FsFile f = SDFs.open(path, O_RDONLY);
    if (!f)
        return 0x100000000LL;
    uint8_t buf[512];
    uint32_t crc = 0xFFFFFFFFu;
    for (;;) {
        int n = f.read(buf, sizeof(buf));
        if (n < 0) {
            f.close();
            return 0x100000000LL;
        }
        if (n == 0)
            break;
        for (int i = 0; i < n; i++)
            crc = table[(crc ^ buf[i]) & 0xFF] ^ (crc >> 8);
    }
    f.close();
    return (int64_t)(crc ^ 0xFFFFFFFFu);
}

// ---- T-PIX : apercu EN DIRECT d'une photo en cours de reception ---------------------------------
// Le fichier recu est un JPEG de pleine taille dont seul le DEBUT est arrive (les paquets se suivent dans
// l'ordre). On lit ces `validBytes` premiers octets, on les donne au decodeur TJpgDec, qui s'arrete tout seul
// quand les donnees manquent (JDR_INP) : les lignes de blocs deja decodees sont dans le tampon, le reste reste
// noir. Le tout est reduit (1/1..1/8) puis ramene dans le cadre (x, y, w, h) du canvas, comme draw_image().
// Echoue sans rien dessiner si l'en-tete n'est pas encore complet ou si le JPEG est progressif.
// Appel bloquant (decodage ~ 0,3 a 3 s selon la quantite recue) : a appeler depuis on_tick, entre deux series.
extern "C" bool tdeck_pix_preview(const char *path, uint32_t validBytes, int x, int y, int w, int h)
{
    if (!path || !path[0] || validBytes < 600 || w <= 0 || h <= 0)
        return false;
    if (validBytes > 262144u)
        validBytes = 262144u;

    uint16_t *canvasBuf = nullptr;
    int32_t cw = 0, ch = 0;
    uint32_t stridePx = 0;
    if (!tdeck_ui_canvas_raw(&canvasBuf, &cw, &ch, &stridePx))
        return false;
    if (!clipToCanvas(cw, ch, x, y, w, h))
        return false;
    uint16_t *scratch = persistentScratch();
    uint8_t *pool = jpegPool();
    if (!scratch || !pool)
        return false;

    uint8_t *data = (uint8_t *)heap_caps_malloc(validBytes, MALLOC_CAP_SPIRAM);
    if (!data)
        return false;
    FsFile f = SDFs.open(path, O_RDONLY);
    if (!f) {
        heap_caps_free(data);
        return false;
    }
    uint32_t got = 0;
    while (got < validBytes) {
        int r = f.read(data + got, validBytes - got);
        if (r <= 0)
            break;
        got += (uint32_t)r;
    }
    f.close();
    if (got < 600) {
        heap_caps_free(data);
        return false;
    }

    JpegDirectCtx ctx{};
    ctx.fileBuf = data;
    ctx.fileLen = got;
    ctx.filePos = 0;
    lgfxJdec jd;
    memset(&jd, 0, sizeof(jd));
    bool drew = false;
    if (lgfx_jd_prepare(&jd, jpegDirectRead, pool, (uint_fast16_t)24576, &ctx) == JDR_OK) {
        int div = 0;
        int32_t dw = jd.width, dh = jd.height;
        while (div < 3 && (dw > 320 || dh > 240)) { // un apercu de 104x80 n'a pas besoin de plus
            div++;
            dw = jd.width >> div;
            dh = jd.height >> div;
        }
        if (dw >= 1 && dh >= 1 && dw <= kMaxScratchW && dh <= kMaxScratchH) {
            memset(scratch, 0, (size_t)dw * dh * 2); // ce qui n'est pas encore arrive reste noir
            ctx.scratch = scratch;
            ctx.scratchW = dw;
            ctx.scratchH = dh;
            lgfx_jd_decomp(&jd, jpegDirectOutput, (uint_fast8_t)div); // JDR_INP en fin de donnees : normal
            blitScratchRegionToCanvasRotated(scratch, dw, 0, 0, dw, dh, canvasBuf, stridePx, x, y, w, h, 0);
            drew = true;
        }
    }
    heap_caps_free(data);
    return drew;
}
