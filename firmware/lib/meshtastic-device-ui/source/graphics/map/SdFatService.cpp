#if defined(HAS_SDCARD) && not defined(HAS_SD_MMC) && not defined(ARCH_PORTDUINO) && not defined(SDCARD_SHARE_SPI)

#include "lvgl.h"
#include "util/ISpiLock.h"

#include "filesystem/SdCard.h"
#include "graphics/map/MapTileSettings.h"
#include "graphics/map/SdFatService.h"
#include "util/ILog.h"
#include "util/PNGDecoder.h"
#include <cstring>
#include <string>
#include <utility>

// from StbiDecoder.c (T-UI; the old ConvertPNG.c) — JPEG-capable decoders, same ones the online tile fetcher uses
extern "C" {
bool tdeck_decodeImgGrey(const void *data, size_t size, lv_img_dsc_t **img);
bool tdeck_decodeImgColor(const void *data, size_t size, lv_img_dsc_t **img);
}

#ifdef ARDUINO_ARCH_ESP32
#include <esp_heap_caps.h>
#endif

namespace {
// Decoded-tile cache for the STBI path. A JPEG decode costs ~100ms of UI time and
// panning reloads tiles constantly (MAP_FULL_REDRAW), which made JPEG maps crawl.
// Keep the last few tiles' decoded pixels in PSRAM; a repeat load hands out a fresh
// COPY (a few ms of memcpy) so ownership stays exactly like a fresh decode: MapTile
// frees its copy, the cache owns its own buffers outright, lifetimes never tangle.
struct TileCacheEntry {
    char key[112];
    uint8_t *px = nullptr;
    uint32_t size = 0;
    lv_image_header_t header;
    uint32_t stamp = 0;
};
// 12, not 18. Each slot is a decoded 256x256 tile - 128KB - so 18 slots reserve 2.3MB of a
// 2.4MB PSRAM pool, and the device's own low-water records show PSRAM getting down to 65KB free
// in map-heavy sessions. A cache that leaves no room for the thing it is caching for is not
// helping. 12 still holds a full screen (~9 visible) plus three, so panning back a step is still
// instant, while handing ~768KB back to everything else that needs PSRAM - not least the decode
// buffer each new tile has to allocate before it can be cached at all.
constexpr int kTileCacheSlots = 12;
TileCacheEntry s_tileCache[kTileCacheSlots];
uint32_t s_tileStamp = 0;

uint8_t *tileCacheAlloc(size_t sz)
{
#ifdef ARDUINO_ARCH_ESP32
    return (uint8_t *)heap_caps_malloc(sz, MALLOC_CAP_SPIRAM);
#else
    return (uint8_t *)lv_malloc(sz);
#endif
}

void tileCacheFree(uint8_t *p)
{
#ifdef ARDUINO_ARCH_ESP32
    heap_caps_free(p);
#else
    lv_free(p);
#endif
}

// Build a MapTile-ownable dsc (USER1 flag, lv_malloc'd) from cached pixels.
lv_img_dsc_t *tileCacheMakeDsc(const TileCacheEntry &e)
{
    uint8_t *data = (uint8_t *)lv_malloc(e.size);
    if (!data)
        return nullptr;
    memcpy(data, e.px, e.size);
    lv_img_dsc_t *dsc = (lv_img_dsc_t *)lv_malloc_zeroed(sizeof(lv_img_dsc_t));
    if (!dsc) {
        lv_free(data);
        return nullptr;
    }
    dsc->header = e.header;
    dsc->data = data;
    dsc->data_size = e.size;
    return dsc;
}

lv_img_dsc_t *tileCacheGet(const char *key)
{
    for (auto &e : s_tileCache) {
        if (e.px && strcmp(e.key, key) == 0) {
            e.stamp = ++s_tileStamp;
            return tileCacheMakeDsc(e);
        }
    }
    return nullptr;
}

void tileCachePut(const char *key, const lv_img_dsc_t *dsc)
{
    if (strlen(key) >= sizeof(s_tileCache[0].key))
        return;
    // ⛔ ONLY GROW WHILE THERE IS ROOM TO SPARE. Twelve full slots is 1.5MB, and with the decode
    // arena and anything else resident that took PSRAM to within a few KB of empty - and the next
    // ordinary allocation elsewhere (a node-DB save wants 80KB in one piece) failed and crashed the
    // device. The old /diaglog.txt CRASH records show exactly that: psram_low=64k. Below the
    // headroom mark the cache stops growing and recycles its least recently used slot instead.
    bool roomToGrow = true;
#ifdef ARDUINO_ARCH_ESP32
    roomToGrow = heap_caps_get_free_size(MALLOC_CAP_SPIRAM) > (768u * 1024u + dsc->data_size);
#endif
    TileCacheEntry *slot = nullptr;
    TileCacheEntry *lru = nullptr;
    for (auto &e : s_tileCache) {
        if (!e.px) {
            if (!slot && roomToGrow)
                slot = &e; // a free slot, and room to fill it
            continue;
        }
        if (!lru || e.stamp < lru->stamp)
            lru = &e;
    }
    if (!slot)
        slot = lru; // full, or tight: recycle the least recently used
    if (!slot)
        return; // nothing cached yet and no room to start - just do not cache this one
    if (slot->px && !roomToGrow) {
        // Free the old pixels FIRST so the new ones can take their place rather than stack on top.
        tileCacheFree(slot->px);
        slot->px = nullptr;
    }
    uint8_t *px = tileCacheAlloc(dsc->data_size);
    if (!px)
        return; // PSRAM tight — just skip caching this one
    if (slot->px)
        tileCacheFree(slot->px);
    memcpy(px, dsc->data, dsc->data_size);
    strcpy(slot->key, key);
    slot->px = px;
    slot->size = dsc->data_size;
    slot->header = dsc->header;
    slot->stamp = ++s_tileStamp;
}
} // namespace

// ⛔ HAND THE DECODED-TILE CACHE BACK WHEN MAPS CLOSES. Twelve 128KB slots is 1.5MB of PSRAM -
// measured 2026-09-29 as the whole drop from 2.5MB free to 1.0MB on opening Maps - and it was
// kept for the rest of the session. Chess then could not get the 1MB table it thinks with
// (largest free block 1,015,796 bytes), so its search silently failed and left the game with
// Black to move and nobody to move it. A cache is only worth what it saves, and nothing is
// panning a map that is not on screen; reopening costs one decode per visible tile.
extern "C" void tdeck_stbi_arena_release(void); // StbiDecoder.c - the 920KB decode arena

extern "C" void tdeck_tile_cache_clear(void)
{
    tdeck_stbi_arena_release(); // and the decoder's scratch arena, which is the other 920KB
    for (auto &e : s_tileCache) {
        if (e.px)
            tileCacheFree(e.px);
        e.px = nullptr;
        e.size = 0;
        e.key[0] = 0;
        e.stamp = 0;
    }
}


#define DRIVE_LETTER "S"

static bool ensureParentDirectories(const char *path)
{
    std::string fullPath(path);
    const size_t lastSlash = fullPath.rfind('/');
    if (lastSlash == std::string::npos || lastSlash == 0) {
        return true;
    }

    const std::string directory = fullPath.substr(0, lastSlash);
    size_t searchPos = 1;
    while (searchPos <= directory.size()) {
        const size_t slashPos = directory.find('/', searchPos);
        const std::string currentDir = slashPos == std::string::npos ? directory : directory.substr(0, slashPos);
        if (!currentDir.empty() && !SDFs.exists(currentDir.c_str()) && !SDFs.mkdir(currentDir.c_str())) {
            ILOG_ERROR("failed to create directory %s", currentDir.c_str());
            return false;
        }
        if (slashPos == std::string::npos) {
            break;
        }
        searchPos = slashPos + 1;
    }

    return true;
}

SdFatService::SdFatService() : ITileService(DRIVE_LETTER ":")
{
#if LV_USE_FS_ARDUINO_SD
    static lv_fs_drv_t drv;
    lv_fs_drv_init(&drv);
    drv.letter = DRIVE_LETTER[0];
    drv.cache_size = MapTileSettings::getCacheSize();
    drv.ready_cb = nullptr;
    drv.open_cb = fs_open;
    drv.close_cb = fs_close;
    drv.read_cb = fs_read;
    drv.write_cb = fs_write;
    drv.seek_cb = fs_seek;
    drv.tell_cb = fs_tell;
    drv.dir_open_cb = fs_dir_open;
    drv.dir_read_cb = fs_dir_read;
    drv.dir_close_cb = fs_dir_close;
    lv_fs_drv_register(&drv);
#else
    initPNGDecoder();
#endif
}

SdFatService::~SdFatService()
{
    ISpiLock::Guard bus;
    SDFs.end();
}

bool SdFatService::load(const char *name, void *img)
{
    uint32_t start = millis();
    size_t len = 0;
#if LV_USE_FS_ARDUINO_SD
    // JPEG tiles (the on-device USGS download writes these): LVGL's built-in TJPGD
    // decoder draws them black on this device, so read the file ourselves and decode
    // through STBI — the exact path the online fetcher uses for the same tiles.
    // decodeImg* tags the dsc LV_IMAGE_FLAGS_USER1, so MapTile::removeImage frees it
    // like any fetched tile. PNG stays on LVGL's LODEPNG path, which works.
    const char *ext = strrchr(name, '.');
    if (ext && strcmp(ext, ".jpg") == 0) {
        lv_img_dsc_t *cached = tileCacheGet(name);
        if (cached) {
            lv_image_set_src((lv_obj_t *)img, cached);
            return true;
        }
        size_t len = 0;
        uint8_t *raw = nullptr;
        bool ok = false;
        {
            ISpiLock::Guard bus;
            FsFile f = SDFs.open(name, O_RDONLY);
            if (!f)
                return false;
            len = f.size();
            raw = (len && len < 512u * 1024u) ? (uint8_t *)lv_malloc(len) : nullptr;
            if (!raw) {
                f.close();
                return false;
            }
            ok = (size_t)f.read(raw, len) == len;
            f.close();
        }
        lv_img_dsc_t *dsc = nullptr;
        if (ok)
            ok = MapTileSettings::color() ? tdeck_decodeImgColor(raw, len, &dsc) : tdeck_decodeImgGrey(raw, len, &dsc);
        lv_free(raw);
        if (!ok || !dsc) {
            ILOG_DEBUG("STBI decode failed for SD tile %s", name);
            return false;
        }
        tileCachePut(name, dsc);
        lv_image_set_src((lv_obj_t *)img, dsc);
        return true;
    }

    char tilePath[128] = DRIVE_LETTER ":";
    strncat(&tilePath[2], name, sizeof(tilePath) - 3);
    // ILOG_DEBUG("SdFatService::load(): %s", tilePath);
    lv_image_set_src((lv_obj_t *)img, tilePath);
    if (!lv_image_get_src((lv_obj_t *)img)) {
        ILOG_DEBUG("Failed to load tile %s from SD", tilePath);
        return false;
    }
#else
    uint8_t *pngImage = nullptr;
    {
        ISpiLock::Guard bus;
        FsFile file = SDFs.open(name, O_RDONLY);
        if (!file) {
            ILOG_DEBUG("Failed to open tile %s from SD", name);
            return false;
        }

        len = (size_t)file.size();
        if (len == 0) {
            ILOG_DEBUG("Tile %s is empty", name);
            file.close();
            return false;
        }

        pngImage = (uint8_t *)lv_malloc(len);
        if (!pngImage) {
            ILOG_ERROR("lv_malloc failed for %s (%u bytes)", name, (unsigned int)len);
            file.close();
            return false;
        }

        size_t bytesRead = file.read(pngImage, len);
        file.close();
        if (bytesRead != len) {
            ILOG_ERROR("read error %s : %u != %u", name, (unsigned int)bytesRead, (unsigned int)len);
            lv_free(pngImage);
            return false;
        }
    }
    lv_img_dsc_t *img_dsc = nullptr;
    bool decoded = MapTileSettings::color() ? decodeImgColor(pngImage, len, &img_dsc) : decodeImgGrey(pngImage, len, &img_dsc);
    lv_free(pngImage);

    if (decoded) {
        lv_obj_t *img_obj = (lv_obj_t *)img;
        lv_image_set_src(img_obj, img_dsc);
        if (lv_image_get_src(img_obj) != img_dsc) {
            ILOG_ERROR("lv_image_set_src failed for tile %s", name);
            if (img_dsc->data && img_dsc->data_size > 0) {
                lv_free((void *)img_dsc->data);
            }
            lv_free(img_dsc);
            return false;
        }
    } else {
        ILOG_ERROR("Failed to decode tile image %s", name);
        return false;
    }
#endif
    ILOG_DEBUG("Tile %s loaded in %d ms.", name, millis() - start);
    return true;
}

bool SdFatService::save(const char *name, void *img, size_t len)
{
    ILOG_DEBUG("SdFatService::save(%s): %d", name, len);
    ISpiLock::Guard bus;
    if (!ensureParentDirectories(name)) {
        return false;
    }

    // write image
    FsFile file = SDFs.open(name, O_RDWR | O_CREAT);
    if (file) {
        size_t written = file.write(static_cast<uint8_t *>(img), len);
        file.close();
        return written == len;
    } else {
        ILOG_ERROR("failed to write %s", name);
    }
    return false;
}

void *SdFatService::fs_open(lv_fs_drv_t *drv, const char *path, lv_fs_mode_t mode)
{
    ISpiLock::Guard bus;
    String s(path);
    SdFile *lf = new SdFile;
    lf->file = SDFs.open(path, mode == LV_FS_MODE_RD ? O_RDONLY : O_WRONLY); // NOTE: O_RDWR
    if (!lf->file) {
        // ILOG_DEBUG("SDFs.open() %s failed!", path);
        delete lf;
        return nullptr;
    } else {
        return static_cast<void *>(lf);
    }
}

lv_fs_res_t SdFatService::fs_close(lv_fs_drv_t *drv, void *file_p)
{
    ISpiLock::Guard bus;
    // ILOG_DEBUG("SDFs.close()");
    SdFile *lf = static_cast<SdFile *>(file_p);
    lf->file.close();
    delete lf;
    return LV_FS_RES_OK;
}

lv_fs_res_t SdFatService::fs_read(lv_fs_drv_t *drv, void *file_p, void *buf, uint32_t btr, uint32_t *br)
{
    ISpiLock::Guard bus;
    *br = static_cast<SdFile *>(file_p)->file.read((uint8_t *)buf, btr);
    // ILOG_DEBUG("SDFs.read(): %d/%d bytes", *br, btr);
    return (*br <= 0) ? LV_FS_RES_UNKNOWN : LV_FS_RES_OK;
}

lv_fs_res_t SdFatService::fs_write(lv_fs_drv_t *drv, void *file_p, const void *buf, uint32_t btw, uint32_t *bw)
{
    ISpiLock::Guard bus;
    *bw = static_cast<SdFile *>(file_p)->file.write((uint8_t *)buf, btw);
    // ILOG_DEBUG("SDFs.write(): %d/btw bytes", *bw, btw);
    return (*bw <= 0) ? LV_FS_RES_UNKNOWN : LV_FS_RES_OK;
}

lv_fs_res_t SdFatService::fs_seek(lv_fs_drv_t *drv, void *file_p, uint32_t pos, lv_fs_whence_t whence)
{
    ISpiLock::Guard bus;
    // ILOG_DEBUG("SDFs.seek(): pos %d", pos);
    if (whence == LV_FS_SEEK_SET) {
        return static_cast<SdFile *>(file_p)->file.seekSet(pos) ? LV_FS_RES_OK : LV_FS_RES_UNKNOWN;
    } else if (whence == LV_FS_SEEK_END) {
        return static_cast<SdFile *>(file_p)->file.seekEnd() ? LV_FS_RES_OK : LV_FS_RES_UNKNOWN;
    } else {
        return static_cast<SdFile *>(file_p)->file.seekCur(pos) ? LV_FS_RES_OK : LV_FS_RES_UNKNOWN;
    }
}

lv_fs_res_t SdFatService::fs_tell(lv_fs_drv_t *drv, void *file_p, uint32_t *pos_p)
{
    ISpiLock::Guard bus;
    *pos_p = static_cast<SdFile *>(file_p)->file.position();
    // ILOG_DEBUG("SDFs.tell(): pos %d", *pos_p);
    return (int32_t)(*pos_p) < 0 ? LV_FS_RES_UNKNOWN : LV_FS_RES_OK;
}

void *SdFatService::fs_dir_open(lv_fs_drv_t *drv, const char *path)
{
    return nullptr; // TODO
}

lv_fs_res_t SdFatService::fs_dir_read(lv_fs_drv_t *drv, void *rddir_p, char *fn, uint32_t fn_len)
{
    return LV_FS_RES_NOT_IMP; // TODO
}

lv_fs_res_t SdFatService::fs_dir_close(lv_fs_drv_t *drv, void *rddir_p)
{
    return LV_FS_RES_NOT_IMP; // TODO
}

#endif