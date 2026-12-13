// -----------------------------------------------------------------------------
// TDeckLua — the T-Deck Lua app engine (firmware side).
//
// Split so neither side has to include the other's headers:
//   • Firmware side (here): owns the lua_State, opens ONLY safe libraries, and
//     registers the toolbox (screen.*/device.*). The toolbox C functions pull
//     args off the Lua stack and forward to device-ui bridges (tdeck_ui_*),
//     which do the actual LVGL drawing. So this file needs lua.h, not lvgl.h.
//   • Device-ui side (LuaApp.cpp): owns the screen + objects + tick/touch, and
//     calls tdeck_lua_app_* here. So it needs lvgl.h, not lua.h.
//
// A buggy app can only reach the toolbox (the fence) and every hook runs inside
// lua_pcall, so a script error can't take the firmware down.
//
// CAMERA ADDITION (camera.*): exposes the companion ESP32-S3 camera board's
// live preview and HD capture to Lua apps. See src/TDeckCameraBridge.cpp for
// the UART link and the GPS/camera time-share it implements.
//
// CAMERA RESOLUTION (2026-08-18, v2 camera board / OV3660): camera.resolution(n)
// takes/returns a plain integer tier (1, 2 or 3), not a bool anymore — the
// camera board switched from a 5MP OV5640 to a 3MP OV3660, and the app now
// offers 3 choices instead of 2. Same fire-and-forget-over-UART pattern as
// mirror/light.
// -----------------------------------------------------------------------------
#include <Arduino.h>
#include <esp_heap_caps.h>
#include <math.h>

extern "C" {
#include "lua.h"
#include "lualib.h"
#include "lauxlib.h"
}

// --- bridges into the device-ui side (drawing + the app-folder file store) -----
extern "C" void tdeck_ui_label(int id, int x, int y, const char *text, uint32_t color);
extern "C" void tdeck_ui_box(int id, int x, int y, int w, int h, uint32_t color, int radius);
extern "C" void tdeck_ui_line(int id, int x1, int y1, int x2, int y2, int thickness, uint32_t color);
extern "C" void tdeck_ui_hide(int id);
extern "C" int tdeck_appfs_read(const char *name, char *buf, int cap);
extern "C" bool tdeck_appfs_write(const char *name, const char *data, int len);
// Multi-touch: read up to `max` fingers currently on the screen (the GT911 tracks
// several; LVGL only ever consumes one). Returns the count, or -1 if no reader is
// wired up (pre-16.4 device-ui). Lets games use both halves of the screen at once.
extern "C" int tdeck_touch_read(unsigned short *xs, unsigned short *ys, int max);
// GPS position for apps (src/TDeckGpsBridge.cpp). Read-only, cheap, safe to call anytime —
// the first of the "wider toolbox" doors. Returns false until there's a usable fix.
extern "C" bool tdeck_gps_position(int32_t *lat, int32_t *lon);
extern "C" uint32_t tdeck_gps_num_sats(void);
// Camera bridge (src/TDeckCameraBridge.cpp). begin()/close() time-share the GPS's
// own UART (GPIO43/44) with the camera link — see that file's header comment.
extern "C" bool tdeck_camera_claim_uart(void);
extern "C" void tdeck_camera_release_uart(void);
extern "C" bool tdeck_camera_get_preview(const uint8_t **outBuf, int *outW, int *outH);
extern "C" bool tdeck_camera_capture_to_sd(const char *fullPath);
extern "C" uint32_t tdeck_camera_last_capture_len(void);
extern "C" bool tdeck_camera_is_active(void);
// Horizontal mirror, applied at the sensor (affects preview AND capture).
extern "C" bool tdeck_camera_set_mirror(bool on);
extern "C" bool tdeck_camera_get_mirror(void);
// Torch: the camera board's own white flash LED.
extern "C" bool tdeck_camera_set_light(bool on);
extern "C" bool tdeck_camera_get_light(void);
// HD capture resolution tier: 1, 2 or 3 (meaning is up to the camera board's
// own firmware — see TDeckCameraBridge.cpp's protocol comment).
extern "C" int tdeck_camera_set_resolution(int tier);
extern "C" int tdeck_camera_get_resolution(void);
// v20: HD capture orientation — true = portrait (camera board rotates+re-encodes the
// capture before sending it back). See TDeckCameraBridge.cpp's protocol comment.
extern "C" bool tdeck_camera_set_orientation(bool portrait);
extern "C" int tdeck_camera_set_zoom(int step); // 2026-10-30 — digital zoom step 0..4
extern "C" int tdeck_camera_get_zoom(void);
extern "C" bool tdeck_camera_get_orientation(void);
// Autofocus status: raw OV5640AF FW_STATUS register (see TDeckCameraBridge.cpp's
// protocol comment for the value meanings), or a negative number if unknown.
extern "C" int tdeck_camera_get_af_status(void);
// T-Torch (2026-10-30) : torche autonome sur la carte camera -- voir TDeckCameraBridge.cpp (section TORCH).
extern "C" bool tdeck_torch_claim_uart(void);
extern "C" bool tdeck_torch_set(int mode, int level, int rate);
extern "C" void tdeck_torch_get(int *mode, int *level, int *rate);
// Draws a raw RGB565 block straight into the app's canvas — device-ui bridge,
// same family as tdeck_ui_canvas_*. Implemented in LuaApp.cpp.
extern "C" void tdeck_ui_canvas_blit565(int x, int y, int w, int h, const uint8_t *rgb565, int scale);
// v16/v17/v18: rotation-aware sibling of the blit above, used when the camera board is
// mounted rotated relative to the screen (photo app's landscape/portrait icon — v20: no
// longer a fixed always-on rotation, see apps/photo/main.lua). Ignores x/y/scale —
// it always fills the whole canvas, either scaled to COVER it (coverMode != 0: crops
// top/bottom, stays full-width/landscape) or fitted INSIDE it (coverMode == 0: letterboxed,
// full field of view kept). Implemented in LuaApp.cpp.
extern "C" void tdeck_ui_canvas_blit565_rotated(int srcW, int srcH, const uint8_t *rgb565, int rotation, int coverMode);
extern "C" void tdeck_ui_canvas_blit565_portrait(int srcW, int srcH, const uint8_t *rgb565); // v22
// Resolves a store-style filename to a full SD path inside the app's own folder
// (same jail as tdeck_appfs_read/write). Implemented in LuaApp.cpp.
extern "C" bool tdeck_appfs_resolve_path(const char *name, char *outPath, int outCap);
// GALLERY ADDITION (sdcard.*/canvas.image/video.*): browsing + drawing real image and
// video files off the SD card. Implemented in GalleryBridge.cpp (device-ui side, next to
// LuaApp.cpp) — see that file for the RIFF/AVI + LovyanGFX details. UNLIKE store.*, these
// are NOT jailed to the app's own folder: a gallery has to see the whole card (the
// user's photos live in /apps/photo, other images anywhere else) by design.
extern "C" int tdeck_sd_list_dir(const char *dir, char *outNames, int stride, int maxEntries);
extern "C" bool tdeck_gallery_draw_image(const char *path, int x, int y, int w, int h);
extern "C" bool tdeck_gallery_video_open(const char *path, int32_t *outW, int32_t *outH, uint32_t *outUsPerFrame);
extern "C" bool tdeck_gallery_video_frame(int x, int y, int w, int h);
extern "C" void tdeck_gallery_video_close(void);
// Stateful photo viewer (v5) — decode once (view_open), redraw cheaply for every zoom/pan
// step (view_draw, no file I/O / no JPEG decode), release when done (view_close). See the
// v5 header note in GalleryBridge.cpp.
extern "C" bool tdeck_gallery_view_open(const char *path);
// v15: rotation added (0=none, 1=90 CW, 2=180, 3=270 CW) — see GalleryBridge.cpp's v15 note.
extern "C" bool tdeck_gallery_view_draw(int x, int y, int w, int h, float zoom, float panCx, float panCy,
                                        int rotation);
extern "C" void tdeck_gallery_view_close(void);
// v15: file size (sdcard.size()) and the currently-viewed photo's real native pixel size
// (canvas.image_dims()) — see GalleryBridge.cpp's v15 note.
extern "C" uint32_t tdeck_gallery_file_size(const char *path);
// v21: decodes+caches a list thumbnail (and screen-size preview) for `path` without drawing
// anything — see the long comment on tdeck_gallery_prewarm_thumb() in GalleryBridge.cpp.
extern "C" bool tdeck_gallery_prewarm_thumb(const char *path);
extern "C" bool tdeck_gallery_thumb_ready(const char *path); // v22 — see its own comment in GalleryBridge.cpp
extern "C" bool tdeck_gallery_thumb_failed(const char *path); // v24 — see its own comment in GalleryBridge.cpp
extern "C" bool tdeck_gallery_last_image_dims(int32_t *outW, int32_t *outH);
// v6: hands the (file-buffer + scratch) session buffers back to the system — see the v6
// header note in GalleryBridge.cpp. Called once per app close, not per photo.
extern "C" void tdeck_gallery_release_buffers(void);
// v7: why the last view_open()/draw_image() failed — see GalleryBridge.cpp's v7 note.
extern "C" int tdeck_gallery_last_error_code(void);
extern "C" int tdeck_gallery_last_jpeg_result(void);
extern "C" uint32_t tdeck_gallery_last_file_size(void);
extern "C" int tdeck_gallery_last_decode_mode(void);
// v14: split read-vs-decode timing for the last esp_new_jpeg decode — see GalleryBridge.cpp's v14 note.
extern "C" uint32_t tdeck_gallery_last_read_ms(void);
extern "C" uint32_t tdeck_gallery_last_decode_ms(void);
// v8: free vs. largest-contiguous-block PSRAM, for telling "genuinely full" apart from
// "fragmented" — see GalleryBridge.cpp's v8 note.
extern "C" uint32_t tdeck_gallery_free_psram(void);
extern "C" uint32_t tdeck_gallery_largest_free_psram_block(void);
// v11: deletes a file outright — see GalleryBridge.cpp's v11 note. apps/gallery/main.lua
// requires an explicit two-tap confirm on-device before ever calling this.
extern "C" bool tdeck_gallery_delete(const char *path);
extern "C" bool tdeck_gallery_rmdir(const char *path);                 // 2026-10-30 — delete a folder + its files
extern "C" bool tdeck_gallery_mkdir(const char *path);                 // 2026-10-29 — see GalleryBridge.cpp
extern "C" bool tdeck_gallery_move(const char *src, const char *dst);  // 2026-10-29
extern "C" bool tdeck_gallery_rotate_file(const char *path, int steps); // 2026-10-29 (EXIF orientation)
extern "C" int tdeck_gallery_exif_display_rotation(const char *path);   // 2026-10-29
extern "C" int tdeck_gallery_convert(const char *src, const char *dst, int dstW, int dstH, int quality); // 2026-11-20
// Wall-clock date and time for apps (src/TDeckGpsBridge.cpp). device.time() only ever
// reported milliseconds since boot, which is fine for animation timing and useless for
// anything calendar-shaped - a sunrise calculation needs to know what day it is. Returns
// false until the device has a real time (it gets one from the GPS satellites).
extern "C" bool tdeck_wall_clock(int *year, int *mon, int *day, int *hour, int *min, int *sec, int *offset);
// Internet door for apps (src/TDeckNet.cpp). net.fetch starts a Wi-Fi fetch that runs on the
// main loop (never blocks the app); the app polls net.status()/net.body() on later frames.
extern "C" bool tdeck_net_fetch(const char *url);
extern "C" int tdeck_net_poll(void);
extern "C" int tdeck_net_result(char *buf, int cap);
extern "C" void tdeck_net_reset(void);
// --- other firmware helpers ---------------------------------------------------
void playBeep();                              // buzz.cpp (C++ linkage)
extern "C" void tdeck_beep_gain(float gain);  // TDeckBeep.cpp — temporarily boost buzzer volume

extern "C" void tdeck_lua_app_stop(void); // defined below; used by tdeck_lua_app_start

// T-VOC (2026-11-18) : dictaphone (micro ES7210 + lecture). Voir src/TDeckVoc.cpp et apps/t-voc/main.lua.
extern "C" bool tdeck_voc_record(const char *name);
extern "C" bool tdeck_voc_play(const char *name);
extern "C" void tdeck_voc_stop(bool discard);
extern "C" int tdeck_voc_poll(int32_t *a, int32_t *b, int *level, int *err);
extern "C" int tdeck_voc_gain(int step);
extern "C" int tdeck_voc_mic(int mode);
extern "C" int tdeck_voc_volume(int step);
extern "C" void tdeck_voc_close(void);
extern "C" int tdeck_voc_rate(int step, int *hz, int *maxSec);
extern "C" bool tdeck_voc_info(const char *name, int *hz, int *ms);
extern "C" bool tdeck_voc_details(const char *name, int out[12]);
extern "C" bool tdeck_voc_convert(const char *src, const char *dst, int mode, bool delSrc);
extern "C" bool tdeck_voc_dir(char *out, int cap);
extern "C" int tdeck_voc_list(const char *dir, char *buf, int stride, int max, int skip, int *total);
extern "C" int tdeck_voc_bits(void);
extern "C" int tdeck_voc_clock(int mode);
extern "C" int tdeck_voc_analog(int mode);
extern "C" int tdeck_voc_chans(void);
extern "C" void tdeck_voc_slots(int out[4]);
extern "C" int tdeck_voc_bias(int idx);
extern "C" bool tdeck_voc_seek(int32_t ms);
extern "C" bool tdeck_voc_pause(void);
extern "C" bool tdeck_voc_resume(void);
extern "C" bool tdeck_voc_section(int32_t fromMs, int32_t toMs);
extern "C" void tdeck_voc_levels(int out[8]);

// T-PIX (2026-11-17) : photos en LoRa. Radio = src/TDeckPix.cpp, SD = GalleryBridge.cpp,
// liste des noeuds = TDeckNodesBridge.cpp. Voir apps/t-pix/main.lua.
extern "C" bool tdeck_pix_open(void);
extern "C" void tdeck_pix_close(void);
extern "C" uint32_t tdeck_pix_my_num(void);
extern "C" bool tdeck_pix_send(uint32_t dest, const uint8_t *data, int len, int hops);
extern "C" bool tdeck_pix_recv(uint32_t *from, uint8_t *buf, int cap, int *len, int *rssi, int *snr);
extern "C" uint32_t tdeck_pix_airtime_ms(int payloadLen);
extern "C" void tdeck_pix_tx_state(float *usedPct, float *limitPct, uint32_t *waitS, uint32_t *pending, bool *idle);
extern "C" void tdeck_pix_stats(uint32_t *sent, uint32_t *refused, int *lastErr);
extern "C" bool tdeck_pix_has_key(uint32_t num);
extern "C" void tdeck_pix_request_key(uint32_t num);
extern "C" void tdeck_pix_set_duty_override(bool on);
extern "C" bool tdeck_pix_duty_override(void);
extern "C" void tdeck_pix_set_polite(int mul);
extern "C" int tdeck_pix_polite(void);
extern "C" void tdeck_pix_key_state(uint32_t num, bool *known, int *keySize, bool *hasKey);
extern "C" int32_t tdeck_pix_rd_open(const char *path);
extern "C" int tdeck_pix_rd_read(uint32_t off, uint8_t *buf, int n);
extern "C" void tdeck_pix_rd_close(void);
extern "C" bool tdeck_pix_wr_open(const char *path, uint32_t size, bool keep);
extern "C" bool tdeck_pix_wr_write(uint32_t off, const uint8_t *buf, int n);
extern "C" void tdeck_pix_wr_sync(void);
extern "C" void tdeck_pix_wr_close(void);
extern "C" int64_t tdeck_pix_file_crc(const char *path);
extern "C" bool tdeck_pix_preview(const char *path, uint32_t validBytes, int x, int y, int w, int h);
extern "C" int tdeck_nodes_list(uint32_t *out, int maxN);
extern "C" const char *tdeck_node_name(uint32_t num);
extern "C" uint32_t tdeck_node_age_secs(uint32_t num);

static lua_State *AppL = nullptr;
// An app can set the global keep_back=true to keep the erase/Back key for itself (so a stray
// press near its controls doesn't quit it). Read once at load; the keyboard driver checks it.
static bool s_appKeepsBack = false;

// Route ALL Lua allocations to PSRAM (the big 8MB pool) so apps never starve the
// scarce internal RAM the mesh stack lives in — this is how the engine scales.
static void *lua_psram_alloc(void *ud, void *ptr, size_t osize, size_t nsize)
{
    (void)ud;
    (void)osize;
    if (nsize == 0) {
        heap_caps_free(ptr);
        return nullptr;
    }
    return heap_caps_realloc(ptr, nsize, MALLOC_CAP_SPIRAM);
}

// ---- the toolbox: the ONLY things a Lua app can reach ------------------------
// Coordinates arrive from game maths, so they are routinely fractional (136.3, not 136).
// luaL_checkinteger THROWS on those in Lua 5.4 ("number has no integer representation"),
// which killed Starfield's whole draw loop the moment its ship drifted off a whole pixel -
// the app just stopped updating with no visible error. Take any number and floor it.
static inline int pixArg(lua_State *L, int i)
{
    return (int)floor(luaL_checknumber(L, i));
}
static inline uint32_t colArg(lua_State *L, int i, uint32_t dflt)
{
    return (uint32_t)luaL_optnumber(L, i, (lua_Number)dflt);
}

static int api_screen_label(lua_State *L)
{
    int id = pixArg(L, 1);
    int x = pixArg(L, 2);
    int y = pixArg(L, 3);
    const char *s = luaL_checkstring(L, 4);
    uint32_t color = colArg(L, 5, 0xFFFFFF);
    tdeck_ui_label(id, x, y, s, color);
    return 0;
}

static int api_screen_box(lua_State *L)
{
    int id = pixArg(L, 1);
    int x = pixArg(L, 2);
    int y = pixArg(L, 3);
    int w = pixArg(L, 4);
    int h = pixArg(L, 5);
    uint32_t color = colArg(L, 6, 0xFFFFFF);
    int radius = (int)luaL_optnumber(L, 7, 4); // pass w (or more) with w==h for a circle
    tdeck_ui_box(id, x, y, w, h, color, radius);
    return 0;
}

// store.read(name) -> file contents as a string, or nil if it doesn't exist.
// Jailed to the app's own /apps/<name>/ folder (enforced device-ui side).
static int api_store_read(lua_State *L)
{
    const char *name = luaL_checkstring(L, 1);
    // Was a permanent 4KB static. An app reads its saved data occasionally, so holding scarce
    // internal RAM for it the whole time the device is on is a poor trade - PSRAM for the length
    // of the call instead.
    char *buf = (char *)heap_caps_malloc(4096, MALLOC_CAP_SPIRAM);
    if (!buf) {
        lua_pushnil(L);
        return 1;
    }
    int n = tdeck_appfs_read(name, buf, 4096);
    if (n < 0)
        lua_pushnil(L);
    else
        lua_pushlstring(L, buf, (size_t)n);
    heap_caps_free(buf);
    return 1;
}

// store.write(name, content) -> true/false. Content capped at 4KB.
static int api_store_write(lua_State *L)
{
    const char *name = luaL_checkstring(L, 1);
    size_t len = 0;
    const char *data = luaL_checklstring(L, 2, &len);
    if (len > 4096) {
        lua_pushboolean(L, false);
        return 1;
    }
    lua_pushboolean(L, tdeck_appfs_write(name, data, (int)len));
    return 1;
}

// screen.line(id, x1, y1, x2, y2, thickness, color) — an angled thick bar.
// ---- canvas: pixel drawing for games ----------------------------------------
// The screen.* API above is capped at 80 UI objects. The canvas is one object holding
// a whole frame buffer, so an app can draw as much as it likes. Every call here lands
// in C, which is what keeps it fast enough to be worth having.
extern "C" int tdeck_ui_canvas_begin(void);
extern "C" void tdeck_ui_canvas_clear(uint32_t color);
extern "C" void tdeck_ui_canvas_rect(int x, int y, int w, int h, uint32_t color);
extern "C" void tdeck_ui_canvas_pixel(int x, int y, uint32_t color);
extern "C" void tdeck_ui_canvas_line(int x1, int y1, int x2, int y2, uint32_t color);
extern "C" void tdeck_ui_canvas_circle(int cx, int cy, int r, uint32_t color, int filled);
extern "C" void tdeck_ui_canvas_flip(void);
// v12: forces the flip to actually reach the panel synchronously before returning — see
// the note on tdeck_ui_canvas_flip_now() in LuaApp.cpp for why plain flip() alone isn't
// enough right before a long blocking call (a busy indicator that never gets flushed).
extern "C" void tdeck_ui_canvas_flip_now(void);

static int api_canvas_begin(lua_State *L)
{
    lua_pushboolean(L, tdeck_ui_canvas_begin());
    return 1;
}

static int api_canvas_clear(lua_State *L)
{
    tdeck_ui_canvas_clear((uint32_t)luaL_optinteger(L, 1, 0x000000));
    return 0;
}

static int api_canvas_rect(lua_State *L)
{
    tdeck_ui_canvas_rect(pixArg(L, 1), pixArg(L, 2), pixArg(L, 3),
                         pixArg(L, 4), colArg(L, 5, 0xFFFFFF));
    return 0;
}

static int api_canvas_pixel(lua_State *L)
{
    tdeck_ui_canvas_pixel(pixArg(L, 1), pixArg(L, 2),
                          colArg(L, 3, 0xFFFFFF));
    return 0;
}

static int api_canvas_line(lua_State *L)
{
    tdeck_ui_canvas_line(pixArg(L, 1), pixArg(L, 2), pixArg(L, 3),
                         pixArg(L, 4), colArg(L, 5, 0xFFFFFF));
    return 0;
}

static int api_canvas_circle(lua_State *L)
{
    tdeck_ui_canvas_circle(pixArg(L, 1), pixArg(L, 2), pixArg(L, 3),
                           colArg(L, 4, 0xFFFFFF), lua_toboolean(L, 5));
    return 0;
}

extern "C" void tdeck_ui_canvas_sprite(int x, int y, int w, int h, const char *pix, const uint32_t *lut,
                                       const uint8_t *opaque, int scale);

// canvas.sprite(x, y, width, pixels, palette, scale)
//
//   pixels  - one character per pixel, read left to right, top to bottom
//   palette - table mapping a character to 0xRRGGBB. Characters with no entry (space,
//             by convention) are transparent.
//   scale   - optional, draws each pixel as a block this many screen pixels across
//
// The palette is flattened into a 95-entry lookup here, ONCE per call, so the blit loop
// in C never has to reach back into Lua. That keeps a 16x16 sprite at 256 array reads
// instead of 256 Lua table lookups.
static int api_canvas_sprite(lua_State *L)
{
    int x = pixArg(L, 1);
    int y = pixArg(L, 2);
    int w = pixArg(L, 3);
    size_t len = 0;
    const char *pix = luaL_checklstring(L, 4, &len);
    luaL_checktype(L, 5, LUA_TTABLE);
    int scale = (int)luaL_optnumber(L, 6, 1);

    if (w <= 0 || len == 0)
        return 0;
    int h = (int)(len / (size_t)w);
    if (h <= 0)
        return 0;

    uint32_t lut[95];
    uint8_t opaque[95];
    memset(lut, 0, sizeof(lut));
    memset(opaque, 0, sizeof(opaque));
    for (int c = 32; c <= 126; c++) {
        char key[2] = {(char)c, 0};
        lua_pushstring(L, key);
        lua_gettable(L, 5);
        if (lua_isnumber(L, -1)) {
            lut[c - 32] = (uint32_t)lua_tointeger(L, -1);
            opaque[c - 32] = 1;
        }
        lua_pop(L, 1);
    }

    tdeck_ui_canvas_sprite(x, y, w, h, pix, lut, opaque, scale);
    return 0;
}

static int api_canvas_flip(lua_State *L)
{
    (void)L;
    tdeck_ui_canvas_flip();
    return 0;
}

// canvas.flip_now() -> nothing. Like canvas.flip(), but guarantees the frame is actually
// on the physical screen before this call returns — use this (not flip()) right before a
// long blocking native call (a JPEG decode), so a busy indicator drawn just before it is
// actually visible instead of sitting invalidated-but-unflushed the whole time the CPU is
// tied up decoding (v12 — see the note on tdeck_ui_canvas_flip_now() in LuaApp.cpp).
static int api_canvas_flip_now(lua_State *L)
{
    (void)L;
    tdeck_ui_canvas_flip_now();
    return 0;
}

// canvas.image(path, x, y, w, h) -> true/false. Decodes a .jpg/.jpeg/.png/.bmp file
// straight into the canvas, scaled down (never up) to fit inside the box while
// keeping its aspect ratio. w/h default to "the rest of the screen" from (x,y) if
// omitted. See GalleryBridge.cpp for the how (LovyanGFX, wrapping this same buffer).
static int api_canvas_image(lua_State *L)
{
    const char *path = luaL_checkstring(L, 1);
    int x = pixArg(L, 2);
    int y = pixArg(L, 3);
    int w = (int)luaL_optnumber(L, 4, 320 - x);
    int h = (int)luaL_optnumber(L, 5, 240 - y);
    lua_pushboolean(L, tdeck_gallery_draw_image(path, x, y, w, h));
    return 1;
}

// canvas.view_open(path) -> ok. Decodes once into a buffer this stays cached in (device-ui
// side) so canvas.view_draw() can zoom/pan cheaply afterwards — see GalleryBridge.cpp's v5
// header note. Call canvas.view_close() when leaving the viewer.
static int api_canvas_view_open(lua_State *L)
{
    const char *path = luaL_checkstring(L, 1);
    lua_pushboolean(L, tdeck_gallery_view_open(path));
    return 1;
}

// canvas.view_draw(x, y, w, h, zoom, panCx, panCy) -> ok. zoom >= 1.0 (1.0 = whole image
// fit to the box); panCx/panCy in [0,1] = normalized centre of the visible window within
// the image (0.5, 0.5 = centred). No decode happens here — safe to call every drag event.
// v15: 8th optional arg, rotation (0=none, 1=90 CW, 2=180, 3=270 CW), defaults to 0 so
// every existing caller keeps working unchanged.
static int api_canvas_view_draw(lua_State *L)
{
    int x = pixArg(L, 1);
    int y = pixArg(L, 2);
    int w = (int)luaL_optnumber(L, 3, 320 - x);
    int h = (int)luaL_optnumber(L, 4, 240 - y);
    float zoom = (float)luaL_optnumber(L, 5, 1.0);
    float panCx = (float)luaL_optnumber(L, 6, 0.5);
    float panCy = (float)luaL_optnumber(L, 7, 0.5);
    int rotation = (int)luaL_optnumber(L, 8, 0);
    lua_pushboolean(L, tdeck_gallery_view_draw(x, y, w, h, zoom, panCx, panCy, rotation));
    return 1;
}

// canvas.image_dims() -> w, h of the currently-open viewer photo's REAL native pixel size
// (not the possibly-downscaled decode), or nil if unknown (nothing open, non-JPEG, or the
// header didn't parse). See GalleryBridge.cpp's v15 note.
static int api_canvas_image_dims(lua_State *L)
{
    int32_t w = 0, h = 0;
    if (!tdeck_gallery_last_image_dims(&w, &h)) {
        lua_pushnil(L);
        return 1;
    }
    lua_pushinteger(L, w);
    lua_pushinteger(L, h);
    return 2;
}

static int api_canvas_view_close(lua_State *L)
{
    (void)L;
    tdeck_gallery_view_close();
    return 0;
}

// canvas.last_error() -> code, jpegResult, fileSize. Why the last view_open()/image() call
// failed (see the v7 note in GalleryBridge.cpp): code is a small int apps/gallery/main.lua
// maps to French text; jpegResult is the raw TJpgDec JRESULT when code is a JPEG-decode
// failure (-1 otherwise); fileSize is the actual file size in bytes when code says the file
// was too big for the buffer cap (0 otherwise).
static int api_canvas_last_error(lua_State *L)
{
    lua_pushinteger(L, tdeck_gallery_last_error_code());
    lua_pushinteger(L, tdeck_gallery_last_jpeg_result());
    lua_pushinteger(L, (lua_Integer)tdeck_gallery_last_file_size());
    return 3;
}

// canvas.mem_info() -> freePsramBytes, largestFreeBlockBytes. See the v8 note in
// GalleryBridge.cpp — lets a report say exactly how much PSRAM was actually free.
static int api_canvas_mem_info(lua_State *L)
{
    lua_pushinteger(L, (lua_Integer)tdeck_gallery_free_psram());
    lua_pushinteger(L, (lua_Integer)tdeck_gallery_largest_free_psram_block());
    return 2;
}

// canvas.last_decode_mode() -> mode. Which path the last preview decode (view_open() or
// image()) actually took — see the v12 note in GalleryBridge.cpp: 0 = pixel cache hit
// (no decode), 1 = esp_new_jpeg fast path, 2 = TJpgDec streaming fallback. Lets
// apps/gallery/main.lua show exactly what ran instead of guessing from timing alone.
static int api_canvas_last_decode_mode(lua_State *L)
{
    lua_pushinteger(L, tdeck_gallery_last_decode_mode());
    return 1;
}

// canvas.last_fast_timing() -> readMs, decodeMs. Split timing for the last successful
// esp_new_jpeg decode (mode==1 — see canvas.last_decode_mode()) — see the v14 note in
// GalleryBridge.cpp. Both 0 when the last decode wasn't an esp_new_jpeg one.
static int api_canvas_last_fast_timing(lua_State *L)
{
    lua_pushinteger(L, (lua_Integer)tdeck_gallery_last_read_ms());
    lua_pushinteger(L, (lua_Integer)tdeck_gallery_last_decode_ms());
    return 2;
}

static int api_screen_line(lua_State *L)
{
    int id = pixArg(L, 1);
    int x1 = pixArg(L, 2);
    int y1 = pixArg(L, 3);
    int x2 = pixArg(L, 4);
    int y2 = pixArg(L, 5);
    int thickness = (int)luaL_optnumber(L, 6, 4);
    uint32_t color = colArg(L, 7, 0xFFFFFF);
    tdeck_ui_line(id, x1, y1, x2, y2, thickness, color);
    return 0;
}

static int api_screen_hide(lua_State *L)
{
    tdeck_ui_hide((int)luaL_checkinteger(L, 1));
    return 0;
}

// device.rtttl(melody [, gain]) -> plays a short RTTTL melody (blocking, <= 3 s). Used by T-Pix for the
// "file transferred" jingle. Silent when the Settings sound switch is off.
extern "C" void tdeck_play_rtttl(const char *rtttl, float gain); // TDeckBeep.cpp
static int api_device_rtttl(lua_State *L)
{
    const char *m = luaL_checkstring(L, 1);
    float g = (float)luaL_optnumber(L, 2, 0.0);
    tdeck_play_rtttl(m, g);
    return 0;
}

static int api_device_beep(lua_State *L)
{
    // device.beep()      -> normal (gentle) beep
    // device.beep(true)  -> loud beep (e.g. a metronome tick). playBeep busy-waits,
    //                       so bracketing the gain around it is safe.
    if (lua_toboolean(L, 1)) {
        tdeck_beep_gain(1.0f);
        playBeep();
        tdeck_beep_gain(0.2f);
    } else {
        playBeep();
    }
    return 0;
}

static int api_device_time(lua_State *L)
{
    lua_pushinteger(L, (lua_Integer)millis());
    return 1;
}

// device.touches() -> n, x1, y1, x2, y2 — every finger on the screen right now (up
// to 2). n is 0 when nothing is touching. Poll it from on_tick for true multi-touch
// (e.g. pinball holding both flippers); on_touch/on_drag stay single-point.
static int api_device_touches(lua_State *L)
{
    unsigned short xs[2], ys[2];
    int n = tdeck_touch_read(xs, ys, 2);
    if (n < 0)
        n = 0;
    lua_pushinteger(L, n);
    for (int i = 0; i < n; i++) {
        lua_pushinteger(L, (lua_Integer)xs[i]);
        lua_pushinteger(L, (lua_Integer)ys[i]);
    }
    return 1 + 2 * n;
}

// device.gps() -> lat, lon, sats  — location as plain decimal degrees (e.g. 47.61, -122.33)
// plus the satellite count. Until there's a fix, lat and lon come back nil but sats still
// updates, so an app can show the search progressing rather than a dead screen:
//   local lat, lon, sats = device.gps()
//   if lat then ... have a position ... else ... still searching, watch sats climb ... end
// Read-only: it can't move the device or drain anything, which is why it's a safe door to open.
// device.clock() -> year, month, day, hour, min, sec, utc_offset  — the local date and time,
// with the timezone offset in seconds (daylight saving already applied). All nil until the
// device has heard the time from the GPS satellites, so an app can say "waiting for a fix"
// rather than printing a wrong answer confidently:
//
//   local y, mo, d, h, mi, s, off = device.clock()
//   if y then ... we know the date ... else ... still waiting ... end
static int api_device_clock(lua_State *L)
{
    int y, mo, d, h, mi, sec, off;
    if (!tdeck_wall_clock(&y, &mo, &d, &h, &mi, &sec, &off)) {
        for (int i = 0; i < 7; i++)
            lua_pushnil(L);
        return 7;
    }
    lua_pushinteger(L, y);
    lua_pushinteger(L, mo);
    lua_pushinteger(L, d);
    lua_pushinteger(L, h);
    lua_pushinteger(L, mi);
    lua_pushinteger(L, sec);
    lua_pushinteger(L, off);
    return 7;
}

static int api_device_gps(lua_State *L)
{
    int32_t lat = 0, lon = 0;
    if (tdeck_gps_position(&lat, &lon)) {
        lua_pushnumber(L, (lua_Number)lat / 1e7); // firmware keeps position in 1e-7 degree units
        lua_pushnumber(L, (lua_Number)lon / 1e7);
    } else {
        lua_pushnil(L); // no fix yet: lat/lon nil...
        lua_pushnil(L);
    }
    lua_pushinteger(L, (lua_Integer)tdeck_gps_num_sats()); // ...but sats always reports
    return 3;
}

// ---- camera.* : companion ESP32-S3 + OV5640 board over UART -------------------
// See src/TDeckCameraBridge.cpp for the protocol and the GPS/camera UART time-share.

// camera.begin() -> true/false. Claims the GPS's UART for the camera link.
// Call once from on_open(). Returns false if already claimed.
static int api_camera_begin(lua_State *L)
{
    lua_pushboolean(L, tdeck_camera_claim_uart());
    return 1;
}

// camera.close() -> nothing. Hands the UART back to the GPS. Call from on_close().
// Safe to call even if begin() was never called or already closed. Named "close"
// rather than "end" because `end` is a reserved word in Lua.
static int api_camera_close(lua_State *L)
{
    (void)L;
    tdeck_camera_release_uart();
    return 0;
}

// camera.preview(x, y [, portrait]) -> true/false. Fetches one frame from the
// camera board (v18: non-blocking — see the long comment on tdeck_camera_get_preview() in
// TDeckCameraBridge.cpp; most calls simply return false because the frame isn't fully in
// yet, which is expected and NOT an error) and blits it into the canvas at (x, y), scaled 2x
// to fill the whole screen. Call unconditionally from on_tick() every tick — the old
// interval-gating (only calling this every ~550ms) belongs to the pre-v18 blocking design
// and is gone; the native side now paces itself against how fast the UART link can actually
// deliver frames.
// v22: 3rd arg is now `portrait` (0/1), not a rotation — the old rotation-based orientation
// feature (v18/v20) was replaced by a portrait CROP (see tdeck_ui_canvas_blit565_portrait()
// in LuaApp.cpp and the CADRAGE PORTRAIT SANS ROTATION note in the camera board's .ino): no
// pixel is ever rotated, only cropped narrower, matching exactly what camera.capture() will
// save when the same portrait flag is set. The old 4th `cover` arg is gone — the portrait
// crop is always shown letterboxed (see tdeck_ui_canvas_blit565_portrait()'s own comment for
// why). tdeck_ui_canvas_blit565_rotated() itself is untouched/still available in LuaApp.cpp
// for any future use, just not called from here anymore.
static int api_camera_preview(lua_State *L)
{
    const uint8_t *buf = nullptr;
    int srcW = 0, srcH = 0;
    if (!tdeck_camera_get_preview(&buf, &srcW, &srcH)) {
        lua_pushboolean(L, false);
        return 1;
    }
    int x = pixArg(L, 1);
    int y = pixArg(L, 2);
    int portrait = (int)luaL_optnumber(L, 3, 0);
    if (portrait) {
        tdeck_ui_canvas_blit565_portrait(srcW, srcH, buf);
    } else {
        // scale=2: the preview frame is always 160x120 (PREVIEW_W x PREVIEW_H in
        // TDeckCameraBridge.cpp) and the canvas is 320x240 -> exactly double in
        // each direction, so the viewfinder fills the whole screen instead of
        // just the top-left quarter.
        tdeck_ui_canvas_blit565(x, y, srcW, srcH, buf, 2);
    }
    lua_pushboolean(L, true);
    return 1;
}

// camera.capture(filename) -> true/false. Triggers an HD capture and writes it as
// a JPEG to <app folder>/filename. Can block for several seconds (see
// CAPTURE_TIMEOUT_MS in TDeckCameraBridge.cpp) — call it from on_touch() (the
// shutter tap), never from on_tick().
static int api_camera_capture(lua_State *L)
{
    const char *name = luaL_checkstring(L, 1);
    char fullPath[160];
    // 2026-10-30: photos go to the shared /DCIM folder at the SD root (not the app's own folder)
    // so Gallery and the user find them in one standard place. Only the exact "DCIM/<file>" form
    // is allowed out of the app folder, and never with "..". Anything else keeps the old jail.
    if (strncmp(name, "DCIM/", 5) == 0 && strlen(name) < 120 && !strstr(name, "..") && !strchr(name + 5, '/')) {
        tdeck_gallery_mkdir("/DCIM"); // no-op (returns false) when it already exists
        snprintf(fullPath, sizeof(fullPath), "/%s", name);
    } else if (!tdeck_appfs_resolve_path(name, fullPath, sizeof(fullPath))) {
        lua_pushboolean(L, false);
        return 1;
    }
    lua_pushboolean(L, tdeck_camera_capture_to_sd(fullPath));
    return 1;
}

// camera.mirror(on) -> the new state (true/false). Sets the horizontal mirror
// at the sensor (fire-and-forget over UART) — affects both the live preview
// AND the saved HD capture, not just what's drawn on screen.
// camera.mirror() with no argument just reads the current state back.
static int api_camera_mirror(lua_State *L)
{
    if (lua_gettop(L) == 0) {
        lua_pushboolean(L, tdeck_camera_get_mirror());
        return 1;
    }
    bool on = lua_toboolean(L, 1);
    lua_pushboolean(L, tdeck_camera_set_mirror(on));
    return 1;
}

// camera.light(on) -> the new state (true/false). Turns the camera board's
// white flash LED into a torch (fire-and-forget over UART).
// camera.light() with no argument just reads the current state back. Always
// forced off by camera.begin()/camera.close() so it can't stay lit by
// surprise across app sessions.
static int api_camera_light(lua_State *L)
{
    if (lua_gettop(L) == 0) {
        lua_pushboolean(L, tdeck_camera_get_light());
        return 1;
    }
    bool on = lua_toboolean(L, 1);
    lua_pushboolean(L, tdeck_camera_set_light(on));
    return 1;
}

// camera.resolution(tier) -> the new tier (0 = QVGA 320x240, 1, 2 or 3). Fire-and-forget over
// UART, same pattern as mirror/light. camera.resolution() with no argument
// just reads the current tier back.
static int api_camera_resolution(lua_State *L)
{
    if (lua_gettop(L) == 0) {
        lua_pushinteger(L, tdeck_camera_get_resolution());
        return 1;
    }
    int tier = (int)luaL_checkinteger(L, 1);
    lua_pushinteger(L, tdeck_camera_set_resolution(tier));
    return 1;
}

// camera.orientation([portrait]) -> the current state (true = portrait). With no argument,
// just reads it back — same pattern as camera.resolution(). v20.
static int api_camera_orientation(lua_State *L)
{
    if (lua_gettop(L) == 0) {
        lua_pushboolean(L, tdeck_camera_get_orientation());
        return 1;
    }
    bool portrait = lua_toboolean(L, 1);
    lua_pushboolean(L, tdeck_camera_set_orientation(portrait));
    return 1;
}

// camera.zoom([step]) -> the current/new digital zoom step 0..4 (1.0x, 1.5x, 2.0x, 3.0x, 4.0x).
// With no argument just reads it back. 2026-10-30.
static int api_camera_zoom(lua_State *L)
{
    if (lua_gettop(L) == 0) {
        lua_pushinteger(L, tdeck_camera_get_zoom());
        return 1;
    }
    lua_pushinteger(L, tdeck_camera_set_zoom((int)luaL_checkinteger(L, 1)));
    return 1;
}

// ---- torch.* : la LED de la carte camera comme torche autonome (appli T-Torch) -----------
// La torche tourne SUR LA CARTE CAMERA : elle reste allumee (SOS / stroboscope compris) quand
// l'appli est quittee. Voir TDeckCameraBridge.cpp, section TORCH.

// torch.begin() -> true/false. Prend le port UART au GPS et resynchronise la carte. A appeler dans on_open().
static int api_torch_begin(lua_State *L)
{
    lua_pushboolean(L, tdeck_torch_claim_uart());
    return 1;
}

// torch.close() -> rien. Rend le port UART au GPS. NE TOUCHE PAS a la LED : elle reste dans son etat.
static int api_torch_close(lua_State *L)
{
    (void)L;
    tdeck_camera_release_uart();
    return 0;
}

// torch.set(mode, level [, rate]) -> true si la commande est partie (port pris), false sinon.
//   mode  : 0 = eteinte, 1 = fixe, 2 = SOS, 3 = stroboscope
//   level : luminosite 0..100 (%)
//   rate  : stroboscope, 1..20 Hz (defaut 5)
static int api_torch_set(lua_State *L)
{
    int mode = pixArg(L, 1);
    int level = pixArg(L, 2);
    int rate = (int)floor(luaL_optnumber(L, 3, 5));
    lua_pushboolean(L, tdeck_torch_set(mode, level, rate));
    return 1;
}

// torch.get() -> mode, level, rate : le dernier etat envoye (miroir cote T-Deck, valable jusqu'au redemarrage).
static int api_torch_get(lua_State *L)
{
    int mode = 0, level = 0, rate = 5;
    tdeck_torch_get(&mode, &level, &rate);
    lua_pushinteger(L, mode);
    lua_pushinteger(L, level);
    lua_pushinteger(L, rate);
    return 3;
}

// camera.autofocus() -> the raw AF status byte (0-255), or -1 if unknown (link
// not open, query timed out, or the sensor isn't recognized as an OV5640AF).
// See TDeckCameraBridge.cpp's protocol comment for what the byte values mean.
// Poll this occasionally from on_tick() to show live AF status — it costs one
// small UART round trip each time, so don't call it every single tick.
static int api_camera_autofocus(lua_State *L)
{
    lua_pushinteger(L, tdeck_camera_get_af_status());
    return 1;
}

// ---- sdcard.* : browsing (+ user-initiated deletion) of the WHOLE card, not jailed
// like store.* - A gallery has to see everything: the user's own photos in
// /apps/photo, and anything else they copied onto the card from a computer.
// remove() (v11) is the one non-read-only op: always user-initiated (a confirmed
// tap in the gallery viewer), never called automatically by this app.

// sdcard.list(path) -> an array of entry names, or nil if the folder can't be
// opened. Folders get a leading "/" (e.g. "/pictures") so Lua can tell them apart
// from files with `name:sub(1,1) == "/"` — no extra return value needed.
static int api_sdcard_list(lua_State *L)
{
    const char *dir = luaL_checkstring(L, 1);
    constexpr int kMax = 150, kStride = 48;
    // PSRAM, pris au premier appel : un tableau static restait en RAM interne en permanence (7 Ko).
    static char *buf = nullptr;
    if (!buf)
        buf = (char *)heap_caps_malloc(kMax * kStride, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!buf) {
        lua_pushnil(L);
        return 1;
    }
    int n = tdeck_sd_list_dir(dir, buf, kStride, kMax);
    if (n < 0) {
        lua_pushnil(L);
        return 1;
    }
    lua_newtable(L);
    for (int i = 0; i < n; i++) {
        lua_pushstring(L, buf + (size_t)i * kStride);
        lua_rawseti(L, -2, i + 1);
    }
    return 1;
}

// sdcard.remove(path) -> ok. Deletes a file outright — no undo. apps/gallery/main.lua only
// calls this after an explicit two-tap confirm on-device (see its DELETE_CONFIRM_MS), so by
// the time this runs the user has confirmed the deletion themselves (v11).
static int api_sdcard_remove(lua_State *L)
{
    const char *path = luaL_checkstring(L, 1);
    lua_pushboolean(L, tdeck_gallery_delete(path));
    return 1;
}

// sdcard.mkdir(path) -> true if the folder was created (false if it exists / failed).
static int api_sdcard_mkdir(lua_State *L)
{
    const char *path = luaL_checkstring(L, 1);
    lua_pushboolean(L, tdeck_gallery_mkdir(path));
    return 1;
}

// sdcard.rmdir(path) -> true if the folder (and the files inside it) was deleted. Refuses when it
// holds sub-folders. apps/gallery/main.lua only calls this after an explicit Yes/No confirmation.
static int api_sdcard_rmdir(lua_State *L)
{
    const char *path = luaL_checkstring(L, 1);
    lua_pushboolean(L, tdeck_gallery_rmdir(path));
    return 1;
}

// sdcard.move(src, dst) -> true if the file was moved/renamed (never overwrites).
static int api_sdcard_move(lua_State *L)
{
    const char *src = luaL_checkstring(L, 1);
    const char *dst = luaL_checkstring(L, 2);
    lua_pushboolean(L, tdeck_gallery_move(src, dst));
    return 1;
}

// sdcard.rotate(path, steps) -> true if the JPEG's EXIF orientation was updated by `steps`
// clockwise quarter turns (lossless; pixels are not re-encoded).
static int api_sdcard_rotate(lua_State *L)
{
    const char *path = luaL_checkstring(L, 1);
    int steps = (int)luaL_checkinteger(L, 2);
    lua_pushboolean(L, tdeck_gallery_rotate_file(path, steps));
    return 1;
}

// sdcard.exif_rotation(path) -> 0, 1 or 3: quarter turns the viewer must add for display.
static int api_sdcard_exif_rotation(lua_State *L)
{
    const char *path = luaL_checkstring(L, 1);
    lua_pushinteger(L, tdeck_gallery_exif_display_rotation(path));
    return 1;
}

// sdcard.convert(src, dst, w, h [, quality]) -> code. Writes a SMALLER copy of the JPEG `src` to `dst` (never
// overwrites; `src` is untouched) at exactly w x h pixels. Blocks for a few seconds — draw a busy indicator
// first. Codes: 0 ok, 1 can't open source, 2 not a readable JPEG, 3 bad request (not smaller / bad size),
// 4 out of memory, 5 decode failed, 6 write failed, 7 destination exists. See GalleryBridge.cpp.
static int api_sdcard_convert(lua_State *L)
{
    const char *src = luaL_checkstring(L, 1);
    const char *dst = luaL_checkstring(L, 2);
    int w = (int)luaL_checkinteger(L, 3);
    int h = (int)luaL_checkinteger(L, 4);
    int q = (int)luaL_optinteger(L, 5, 85);
    lua_pushinteger(L, tdeck_gallery_convert(src, dst, w, h, q));
    return 1;
}

// sdcard.size(path) -> size in bytes, or 0 if the file doesn't exist / can't be opened (v15).
static int api_sdcard_size(lua_State *L)
{
    const char *path = luaL_checkstring(L, 1);
    lua_pushinteger(L, (lua_Integer)tdeck_gallery_file_size(path));
    return 1;
}

// sdcard.prewarm_thumb(path) -> true if real work happened this call (consumed a finished
// background job, or started a new one), false otherwise. v21, made async on the second
// core in v22 — see the long comment on tdeck_gallery_prewarm_thumb() in GalleryBridge.cpp.
static int api_sdcard_prewarm_thumb(lua_State *L)
{
    const char *path = luaL_checkstring(L, 1);
    lua_pushboolean(L, tdeck_gallery_prewarm_thumb(path));
    return 1;
}

// sdcard.thumb_ready(path) -> true if the icon thumbnail cache already exists for `path`,
// with NO decode fallback (a cheap SD read, never a multi-second decode) — v22, lets the
// list screen poll a background prewarm_thumb() job without ever risking a blocking call.
static int api_sdcard_thumb_ready(lua_State *L)
{
    const char *path = luaL_checkstring(L, 1);
    lua_pushboolean(L, tdeck_gallery_thumb_ready(path));
    return 1;
}

// sdcard.thumb_failed(path) -> true if `path`'s decode has already been tried and genuinely
// failed (e.g. a progressive JPEG this firmware's decoders can't read) — v24, companion to
// thumb_ready() above so the list screen can show a distinct "unreadable" marker instead of
// waiting on a sablier forever for a file that will never become ready.
static int api_sdcard_thumb_failed(lua_State *L)
{
    const char *path = luaL_checkstring(L, 1);
    lua_pushboolean(L, tdeck_gallery_thumb_failed(path));
    return 1;
}

// ---- pix.* : photos en LoRa (app T-Pix) ---------------------------------------------------------
// pix.open() -> ok          pix.close()
// pix.me() -> numero de noeud (entier)
// pix.nodes() -> { {num=, name=, age=secondes}, ... } (noeuds connus, sans nous)
// pix.send(dest, data [, hops]) -> ok (false = file pleine, reessayer)   data = chaine binaire <= 231 o
// pix.recv() -> from, data, rssi, snr   (ou nil si rien)
// pix.tx_state() -> used%, limite%, attente_s, en_file, repos(bool)   (duty cycle sur l'heure glissante)
// pix.airtime(n) -> ms sur l'air pour n octets de charge utile
// pix.open_read(path) -> taille | nil     pix.read(offset, n) -> chaine | nil     pix.close_read()
// pix.wr_open(path, taille [, garder]) -> ok   pix.write(offset, data) -> ok   pix.wr_close()
// pix.crc(path) -> CRC-32 du fichier | nil
static int api_pix_open(lua_State *L)
{
    lua_pushboolean(L, tdeck_pix_open());
    return 1;
}
static int api_pix_close(lua_State *L)
{
    (void)L;
    tdeck_pix_close();
    tdeck_pix_rd_close();
    tdeck_pix_wr_close();
    return 0;
}
static int api_pix_me(lua_State *L)
{
    lua_pushinteger(L, (lua_Integer)tdeck_pix_my_num());
    return 1;
}
static int api_pix_nodes(lua_State *L)
{
    uint32_t nums[40];
    int n = tdeck_nodes_list(nums, 40);
    lua_newtable(L);
    for (int i = 0; i < n; i++) {
        lua_newtable(L);
        lua_pushinteger(L, (lua_Integer)nums[i]);
        lua_setfield(L, -2, "num");
        lua_pushstring(L, tdeck_node_name(nums[i])); // tampon statique : on copie tout de suite
        lua_setfield(L, -2, "name");
        lua_pushinteger(L, (lua_Integer)tdeck_node_age_secs(nums[i]));
        lua_setfield(L, -2, "age");
        lua_rawseti(L, -2, i + 1);
    }
    return 1;
}
static int api_pix_send(lua_State *L)
{
    lua_Integer dest = luaL_checkinteger(L, 1);
    size_t len = 0;
    const char *data = luaL_checklstring(L, 2, &len);
    int hops = (int)luaL_optinteger(L, 3, 0);
    if (dest == 0 || len == 0 || len > 231) { // entiers Lua 32 bits : un numero de noeud peut etre negatif
        lua_pushboolean(L, false);
        return 1;
    }
    lua_pushboolean(L, tdeck_pix_send((uint32_t)dest, (const uint8_t *)data, (int)len, hops));
    return 1;
}
static int api_pix_recv(lua_State *L)
{
    uint32_t from = 0;
    uint8_t buf[231];
    int len = 0, rssi = 0, snr = 0;
    if (!tdeck_pix_recv(&from, buf, sizeof(buf), &len, &rssi, &snr)) {
        lua_pushnil(L);
        return 1;
    }
    lua_pushinteger(L, (lua_Integer)from);
    lua_pushlstring(L, (const char *)buf, (size_t)len);
    lua_pushinteger(L, rssi);
    lua_pushinteger(L, snr);
    return 4;
}
static int api_pix_tx_state(lua_State *L)
{
    float used = 0, limit = 100;
    uint32_t waitS = 0, pending = 0;
    bool idle = true;
    tdeck_pix_tx_state(&used, &limit, &waitS, &pending, &idle);
    lua_pushnumber(L, used);
    lua_pushnumber(L, limit);
    lua_pushinteger(L, (lua_Integer)waitS);
    lua_pushinteger(L, (lua_Integer)pending);
    lua_pushboolean(L, idle);
    return 5;
}
// pix.stats() -> paquets remis au routeur, paquets refuses, derniere erreur (0 aucune, 1 pas de cle publique)
static int api_pix_stats(lua_State *L)
{
    uint32_t sent = 0, refused = 0;
    int err = 0;
    tdeck_pix_stats(&sent, &refused, &err);
    lua_pushinteger(L, (lua_Integer)sent);
    lua_pushinteger(L, (lua_Integer)refused);
    lua_pushinteger(L, err);
    return 3;
}
// pix.has_key(num) -> true si on peut envoyer un message prive a ce noeud (cle publique connue)
static int api_pix_has_key(lua_State *L)
{
    lua_Integer n = luaL_checkinteger(L, 1);
    lua_pushboolean(L, n != 0 && tdeck_pix_has_key((uint32_t)n)); // n peut etre negatif (entiers Lua 32 bits)
    return 1;
}
// pix.request_key(num) : demande au noeud de renvoyer ses infos (cle publique). Asynchrone.
static int api_pix_request_key(lua_State *L)
{
    lua_Integer n = luaL_checkinteger(L, 1);
    if (n != 0)
        tdeck_pix_request_key((uint32_t)n);
    return 0;
}
// pix.key_state(num) -> noeud connu de la base, taille de sa cle publique, cle utilisable (diagnostic)
static int api_pix_key_state(lua_State *L)
{
    lua_Integer n = luaL_checkinteger(L, 1);
    bool known = false, has = false;
    int ksz = 0;
    if (n != 0)
        tdeck_pix_key_state((uint32_t)n, &known, &ksz, &has);
    lua_pushboolean(L, known);
    lua_pushinteger(L, ksz);
    lua_pushboolean(L, has);
    return 3;
}
// pix.duty_override([on]) -> etat actuel (true = limite d'emission ignoree). Avec un argument, le change
// (en memoire seulement, remis a l'origine a la fermeture de l'app) ; mode test, voir TDeckPix.cpp.
static int api_pix_duty_override(lua_State *L)
{
    if (lua_gettop(L) >= 1)
        tdeck_pix_set_duty_override(lua_toboolean(L, 1) != 0);
    lua_pushboolean(L, tdeck_pix_duty_override());
    return 1;
}
// pix.polite([mul]) -> valeur actuelle (0, 1, 3 ou 9). Avec un argument, la change : silence de mul/3 x duree du paquet
// apres chaque paquet emis (mode poli, voir TDeckPix.cpp).
static int api_pix_polite(lua_State *L)
{
    if (lua_gettop(L) >= 1)
        tdeck_pix_set_polite((int)luaL_checkinteger(L, 1));
    lua_pushinteger(L, tdeck_pix_polite());
    return 1;
}
static int api_pix_airtime(lua_State *L)
{
    lua_pushinteger(L, (lua_Integer)tdeck_pix_airtime_ms((int)luaL_checkinteger(L, 1)));
    return 1;
}
static int api_pix_open_read(lua_State *L)
{
    int32_t sz = tdeck_pix_rd_open(luaL_checkstring(L, 1));
    if (sz < 0)
        lua_pushnil(L);
    else
        lua_pushinteger(L, sz);
    return 1;
}
static int api_pix_read(lua_State *L)
{
    lua_Integer off = luaL_checkinteger(L, 1);
    lua_Integer n = luaL_checkinteger(L, 2);
    if (off < 0 || n <= 0 || n > 4096) {
        lua_pushnil(L);
        return 1;
    }
    uint8_t buf[4096];
    int got = tdeck_pix_rd_read((uint32_t)off, buf, (int)n);
    if (got != (int)n)
        lua_pushnil(L);
    else
        lua_pushlstring(L, (const char *)buf, (size_t)got);
    return 1;
}
static int api_pix_close_read(lua_State *L)
{
    (void)L;
    tdeck_pix_rd_close();
    return 0;
}
static int api_pix_wr_open(lua_State *L)
{
    const char *path = luaL_checkstring(L, 1);
    lua_Integer size = luaL_checkinteger(L, 2);
    bool keep = lua_toboolean(L, 3) != 0;
    if (size <= 0 || size > 4 * 1024 * 1024) {
        lua_pushboolean(L, false);
        return 1;
    }
    lua_pushboolean(L, tdeck_pix_wr_open(path, (uint32_t)size, keep));
    return 1;
}
static int api_pix_write(lua_State *L)
{
    lua_Integer off = luaL_checkinteger(L, 1);
    size_t len = 0;
    const char *data = luaL_checklstring(L, 2, &len);
    if (off < 0 || len == 0 || len > 4096) {
        lua_pushboolean(L, false);
        return 1;
    }
    lua_pushboolean(L, tdeck_pix_wr_write((uint32_t)off, (const uint8_t *)data, (int)len));
    return 1;
}
static int api_pix_wr_sync(lua_State *L)
{
    (void)L;
    tdeck_pix_wr_sync();
    return 0;
}
static int api_pix_wr_close(lua_State *L)
{
    (void)L;
    tdeck_pix_wr_close();
    return 0;
}
// pix.preview(path, validBytes, x, y, w, h) -> true si un apercu a ete dessine dans le canvas
static int api_pix_preview(lua_State *L)
{
    const char *path = luaL_checkstring(L, 1);
    lua_Integer n = luaL_checkinteger(L, 2);
    lua_pushboolean(L, n > 0 && tdeck_pix_preview(path, (uint32_t)n, pixArg(L, 3), pixArg(L, 4), pixArg(L, 5), pixArg(L, 6)));
    return 1;
}
static int api_pix_crc(lua_State *L)
{
    int64_t c = tdeck_pix_file_crc(luaL_checkstring(L, 1));
    if (c < 0 || c > 0xFFFFFFFFLL)
        lua_pushnil(L);
    else
        lua_pushinteger(L, (lua_Integer)c);
    return 1;
}

// ---- video.* : Motion-JPEG playback from a ".avi" file -------------------------
// No audio, no real H.264/MP4 — see GalleryBridge.cpp's header comment for why
// this is genuinely the ceiling for "video" on this chip, and apps/gallery/main.lua
// for the ffmpeg command that produces a compatible file.

// video.open(path) -> ok [, width, height, msPerFrame]. Call once before the first
// video.frame(). msPerFrame comes from the file's own frame rate (falls back to a
// sane default if the header doesn't say) — use it to pace on_tick, the same way
// main.lua paces camera.preview() against PREVIEW_INTERVAL.
static int api_video_open(lua_State *L)
{
    const char *path = luaL_checkstring(L, 1);
    int32_t w = 0, h = 0;
    uint32_t usPerFrame = 33333;
    bool ok = tdeck_gallery_video_open(path, &w, &h, &usPerFrame);
    lua_pushboolean(L, ok);
    if (!ok)
        return 1;
    lua_pushinteger(L, w);
    lua_pushinteger(L, h);
    lua_pushinteger(L, (lua_Integer)(usPerFrame / 1000)); // ms — handier than microseconds in Lua
    return 4;
}

// video.frame(x, y, w, h) -> true if a frame was drawn (call canvas.flip() after,
// same as canvas.image()), false once playback reaches the end — reopen with
// video.open() to loop, or leave it stopped.
static int api_video_frame(lua_State *L)
{
    int x = pixArg(L, 1);
    int y = pixArg(L, 2);
    int w = (int)luaL_optnumber(L, 3, 320 - x);
    int h = (int)luaL_optnumber(L, 4, 240 - y);
    lua_pushboolean(L, tdeck_gallery_video_frame(x, y, w, h));
    return 1;
}

// video.close() -> nothing. Always safe to call, even if nothing is open. Call it
// from on_close() so a video left playing doesn't hold its SD file handle open.
static int api_video_close(lua_State *L)
{
    (void)L;
    tdeck_gallery_video_close();
    return 0;
}

// ---- net.* : fetch data from the internet over Wi-Fi, without freezing the app ----
// Usage in an app (never blocks — poll from on_tick):
//   net.fetch("https://api.open-meteo.com/...")   -- start; returns true if it began
//   local s = net.status()                        -- "idle"/"working"/"done"/"error"
//   if s == "done" then local text = net.body() ... end   -- body() also clears it
// Wi-Fi has to be set up in Settings first; net.fetch returns false if it isn't. Bringing
// Wi-Fi up drops Bluetooth until the next reboot (the radio can't do both) — see TDeckNet.cpp.
static int api_net_fetch(lua_State *L)
{
    const char *url = luaL_checkstring(L, 1);
    lua_pushboolean(L, tdeck_net_fetch(url));
    return 1;
}

static int api_net_status(lua_State *L)
{
    static const char *names[4] = {"idle", "working", "done", "error"};
    int s = tdeck_net_poll();
    if (s < 0 || s > 3)
        s = 0;
    lua_pushstring(L, names[s]);
    return 1;
}

// net.body() -> the fetched text once status is "done", else nil. Reading it clears the
// result and frees the door for the next fetch. Uses a scratch PSRAM buffer so nothing big
// sits in the scarce internal RAM.
static int api_net_body(lua_State *L)
{
    char *buf = (char *)heap_caps_malloc(8192, MALLOC_CAP_SPIRAM);
    if (!buf) {
        lua_pushnil(L);
        return 1;
    }
    int n = tdeck_net_result(buf, 8192);
    if (n <= 0)
        lua_pushnil(L);
    else
        lua_pushlstring(L, buf, (size_t)n);
    heap_caps_free(buf);
    return 1;
}

// net.reset() -> drop a done/error result without reading it, so the app can retry cleanly.
static int api_net_reset(lua_State *L)
{
    (void)L;
    tdeck_net_reset();
    return 0;
}

static void call_optional(const char *fn)
{
    if (!AppL)
        return;
    lua_getglobal(AppL, fn);
    if (lua_isfunction(AppL, -1)) {
        if (lua_pcall(AppL, 0, 0, 0) != LUA_OK)
            lua_pop(AppL, 1); // discard the error message
    } else {
        lua_pop(AppL, 1);
    }
}

// ---- lifecycle, driven by the device-ui side ---------------------------------

// ---- T-voc (2026-11-18) : dictaphone. Voir src/TDeckVoc.cpp et apps/t-voc/main.lua ---------------------
// voc.record(name) -> ok       enregistre dans <dossier de l'app>/<name> (un .wav mono 16 kHz)
// voc.play(name)   -> ok       charge <name> puis le joue
// voc.stop([discard])          arrete l'enregistrement (discard = true : on le jette) ou la lecture
// voc.poll() -> state, a, b, level, err
//      A appeler a chaque on_tick : c'est elle qui fait avancer les acces SD, par morceaux.
//      state : 0 repos, 1 enregistre, 2 ecrit sur la SD, 3 charge, 4 lit
//      a, b  : (ms ecoulees, ms maxi) en 1 et 4 ; (octets faits, octets total) en 2 et 3
//      level : 0..100 (crete du micro, en 1)
//      err   : 0 ou 1 memoire, 2 SD, 3 micro, 4 pas un WAV, 5 haut-parleur occupe, 6 nom invalide,
//              7 occupe, 17 Ogg Vorbis (non supporte), 18 .m4a (non supporte) -- rendu une seule fois
// voc.gain([1..5]) / voc.mic([0..2]) / voc.volume([1..5]) -> valeur courante
// voc.close()                  ferme tout (fait aussi automatiquement a la sortie de l'app)
static int api_voc_record(lua_State *L)
{
    lua_pushboolean(L, tdeck_voc_record(luaL_checkstring(L, 1)));
    return 1;
}

static int api_voc_play(lua_State *L)
{
    lua_pushboolean(L, tdeck_voc_play(luaL_checkstring(L, 1)));
    return 1;
}

static int api_voc_stop(lua_State *L)
{
    tdeck_voc_stop(lua_toboolean(L, 1));
    return 0;
}

static int api_voc_poll(lua_State *L)
{
    int32_t a = 0, b = 0;
    int level = 0, err = 0;
    int st = tdeck_voc_poll(&a, &b, &level, &err);
    lua_pushinteger(L, st);
    lua_pushinteger(L, a);
    lua_pushinteger(L, b);
    lua_pushinteger(L, level);
    lua_pushinteger(L, err);
    return 5;
}

static int api_voc_gain(lua_State *L)
{
    lua_pushinteger(L, tdeck_voc_gain((int)luaL_optinteger(L, 1, 0)));
    return 1;
}

static int api_voc_mic(lua_State *L)
{
    lua_pushinteger(L, tdeck_voc_mic((int)luaL_optinteger(L, 1, -1)));
    return 1;
}

static int api_voc_volume(lua_State *L)
{
    lua_pushinteger(L, tdeck_voc_volume((int)luaL_optinteger(L, 1, 0)));
    return 1;
}

// voc.rate([step]) -> step, hz, maxSeconds, bits : qualite 1..4 (3,9 / 7,8 / 15,6 / 31,3 kHz).
static int api_voc_rate(lua_State *L)
{
    int hz = 0, maxSec = 0;
    int st = tdeck_voc_rate((int)luaL_optinteger(L, 1, 0), &hz, &maxSec);
    lua_pushinteger(L, st);
    lua_pushinteger(L, hz);
    lua_pushinteger(L, maxSec);
    lua_pushinteger(L, tdeck_voc_bits()); // format micro du dernier enregistrement (32, 16, 0)
    return 4;
}

// voc.info(name) -> hz, ms (ou nil) : en-tete d'un enregistrement du dossier de l'app.
static int api_voc_info(lua_State *L)
{
    int hz = 0, ms = 0;
    if (!tdeck_voc_info(luaL_checkstring(L, 1), &hz, &ms)) {
        lua_pushnil(L);
        return 1;
    }
    lua_pushinteger(L, hz);
    lua_pushinteger(L, ms);
    return 2;
}

// voc.details(name) -> table ou nil : fiche d'un fichier du dossier de l'app (bouton Info de T-voc).
//   ok (en-tete WAV lisible), format (1 PCM, 3 flottant, 0x11 IMA ADPCM, 0x31 GSM 6.10...), chans, hz, bits,
//   size (octets), ms, et la date de creation year, month, day, hour, min (year = 0 : inconnue).
static int api_voc_details(lua_State *L)
{
    int o[12];
    if (!tdeck_voc_details(luaL_checkstring(L, 1), o)) {
        lua_pushnil(L);
        return 1;
    }
    static const char *const keys[12] = {"ok", "format", "chans", "hz", "bits", "size", "ms",
                                         "year", "month", "day", "hour", "min"};
    lua_createtable(L, 0, 12);
    lua_pushboolean(L, o[0] != 0);
    lua_setfield(L, -2, keys[0]);
    for (int k = 1; k < 12; k++) {
        lua_pushinteger(L, o[k]);
        lua_setfield(L, -2, keys[k]);
    }
    return 1;
}

// voc.convert(src, dst [, mode [, delSrc]]) -> bool : conversion Codec2 dans le dossier de l'app.
//   WAV -> .c2 dans le mode Codec2 `mode` (0 = 3200, 1 = 2400, 2 = 1600, 3 = 1400, 4 = 1300, 5 = 1200, 7 = 700B) ;
//   .c2 -> WAV 8 kHz. Etat 6 pendant le travail (voc.poll : ms faites, ms au total).
static int api_voc_convert(lua_State *L)
{
    lua_pushboolean(L, tdeck_voc_convert(luaL_checkstring(L, 1), luaL_checkstring(L, 2), (int)luaL_optinteger(L, 3, 5),
                                         lua_toboolean(L, 4) != 0));
    return 1;
}

// voc.list(dir [, skip [, max]]) -> names, total   (T-Music) fichiers audio de dir (un dossier sous "/Music"), tries
//      alphabetiquement : wav, c2, mp3, aac, flac, ogg, oga, opus. names = au plus max (100 par defaut, 200 au plus) noms a partir
//      du skip-ieme (0 = relit le dossier) ; total = nombre de fichiers audio du dossier. nil si le dossier n'existe pas.
//      voc.play("/Music/<nom>") lit un fichier de ce dossier (les autres noms restent ceux de /VocalRecords).
static int api_voc_list(lua_State *L)
{
    const char *dir = luaL_checkstring(L, 1);
    int skip = (int)luaL_optinteger(L, 2, 0), max = (int)luaL_optinteger(L, 3, 100);
    constexpr int kMax = 200, kStride = 64;
    // PSRAM, pris au premier appel : un tableau static restait en RAM interne en permanence (12,8 Ko).
    static char *buf = nullptr;
    if (!buf)
        buf = (char *)heap_caps_malloc(kMax * kStride, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!buf) {
        lua_pushnil(L);
        return 1;
    }
    if (max > kMax)
        max = kMax;
    if (max < 1)
        max = 1;
    int total = 0;
    int n = tdeck_voc_list(dir, buf, kStride, max, skip, &total);
    if (n < 0) {
        lua_pushnil(L);
        return 1;
    }
    lua_createtable(L, n, 0);
    for (int i = 0; i < n; i++) {
        lua_pushstring(L, buf + (size_t)i * kStride);
        lua_rawseti(L, -2, i + 1);
    }
    lua_pushinteger(L, total);
    return 2;
}

// voc.dir() -> chemin du dossier des enregistrements ("/VocalRecords", cree s'il manque), ou nil sans carte SD.
static int api_voc_dir(lua_State *L)
{
    char d[64];
    if (tdeck_voc_dir(d, sizeof(d)))
        lua_pushstring(L, d);
    else
        lua_pushnil(L);
    return 1;
}

// voc.clock([mode]) -> mode : reglage d'horloge du micro (test), 0 = nouveau, 1 = ancien.
static int api_voc_clock(lua_State *L)
{
    lua_pushinteger(L, tdeck_voc_clock((int)luaL_optinteger(L, 1, -1)));
    return 1;
}

// voc.analog([mode]) -> mode : TEST, reduction du gain analogique (0 = 0 dB, 1 = -12 dB, 2 = -24 dB).
static int api_voc_analog(lua_State *L)
{
    lua_pushinteger(L, tdeck_voc_analog((int)luaL_optinteger(L, 1, -1)));
    return 1;
}

// voc.bias([idx]) -> idx : tension des micros, 0..7 = 2.18 .. 2.87 V.
static int api_voc_bias(lua_State *L)
{
    lua_pushinteger(L, tdeck_voc_bias((int)luaL_optinteger(L, 1, -1)));
    return 1;
}

// voc.slots() -> chans, rms1, rms2, rms3, rms4 : diagnostic du dernier enregistrement (-1 = voie absente).
static int api_voc_slots(lua_State *L)
{
    int r[4];
    tdeck_voc_slots(r);
    lua_pushinteger(L, tdeck_voc_chans());
    for (int c = 0; c < 4; c++)
        lua_pushinteger(L, r[c]);
    return 5;
}

// voc.seek(ms) -> ok : saute a ms pendant la lecture.
static int api_voc_seek(lua_State *L)
{
    lua_pushboolean(L, tdeck_voc_seek((int32_t)luaL_checkinteger(L, 1)));
    return 1;
}

// voc.pause() -> ok : met la lecture en pause (etat 5), la position est gardee.
static int api_voc_pause(lua_State *L)
{
    lua_pushboolean(L, tdeck_voc_pause());
    return 1;
}

// voc.section(de_ms, a_ms) -> ok : le morceau du WAV en cours tourne en boucle depuis la memoire (voc.stop l'arrete).
// 1er appel juste apres voc.play, puis a tout moment pour changer de morceau.
static int api_voc_section(lua_State *L)
{
    lua_pushboolean(L, tdeck_voc_section((int32_t)luaL_optinteger(L, 1, 0), (int32_t)luaL_optinteger(L, 2, 0)));
    return 1;
}

// voc.resume() -> ok : reprend la lecture la ou elle a ete mise en pause.
static int api_voc_resume(lua_State *L)
{
    lua_pushboolean(L, tdeck_voc_resume());
    return 1;
}

// voc.levels() -> 8 entiers 0..100 : vumetre, bandes des graves vers les aigus (0 si rien ne joue).
static int api_voc_levels(lua_State *L)
{
    int v[8];
    tdeck_voc_levels(v);
    for (int k = 0; k < 8; k++)
        lua_pushinteger(L, v[k]);
    return 8;
}

static int api_voc_close(lua_State *L)
{
    (void)L;
    tdeck_voc_close();
    return 0;
}

// Load + run an app script (defines its on_* functions), then call on_open().
// Returns 0 on success, negative on failure.
extern "C" int tdeck_lua_app_start(const char *script)
{
    tdeck_lua_app_stop(); // tear down any previous app first

    AppL = lua_newstate(lua_psram_alloc, nullptr, 0); // apps live in PSRAM (3rd arg = hash seed)
    if (!AppL)
        return -1;

    // open ONLY the safe libraries — no io/os/package. That omission is the fence.
    luaL_requiref(AppL, LUA_GNAME, luaopen_base, 1);
    lua_pop(AppL, 1);
    luaL_requiref(AppL, LUA_STRLIBNAME, luaopen_string, 1);
    lua_pop(AppL, 1);
    luaL_requiref(AppL, LUA_MATHLIBNAME, luaopen_math, 1);
    lua_pop(AppL, 1);
    luaL_requiref(AppL, LUA_TABLIBNAME, luaopen_table, 1);
    lua_pop(AppL, 1);

    static const luaL_Reg screenLib[] = {{"label", api_screen_label},
                                         {"box", api_screen_box},
                                         {"line", api_screen_line},
                                         {"hide", api_screen_hide},
                                         {nullptr, nullptr}};
    static const luaL_Reg deviceLib[] = {{"rtttl", api_device_rtttl},
                                         {"beep", api_device_beep},
                                         {"time", api_device_time},
                                         {"touches", api_device_touches},
                                         {"gps", api_device_gps},
                                         {"clock", api_device_clock},
                                         {nullptr, nullptr}};
    static const luaL_Reg storeLib[] = {{"read", api_store_read}, {"write", api_store_write}, {nullptr, nullptr}};
    static const luaL_Reg netLib[] = {{"fetch", api_net_fetch},
                                      {"status", api_net_status},
                                      {"body", api_net_body},
                                      {"reset", api_net_reset},
                                      {nullptr, nullptr}};
    static const luaL_Reg canvasLib[] = {{"begin", api_canvas_begin}, {"clear", api_canvas_clear},
                                         {"rect", api_canvas_rect},   {"pixel", api_canvas_pixel},
                                         {"line", api_canvas_line},   {"circle", api_canvas_circle},
                                         {"sprite", api_canvas_sprite},
                                         {"image", api_canvas_image},
                                         {"view_open", api_canvas_view_open},
                                         {"view_draw", api_canvas_view_draw},
                                         {"view_close", api_canvas_view_close},
                                         {"image_dims", api_canvas_image_dims},
                                         {"last_error", api_canvas_last_error},
                                         {"mem_info", api_canvas_mem_info},
                                         {"last_decode_mode", api_canvas_last_decode_mode},
                                         {"last_fast_timing", api_canvas_last_fast_timing},
                                         {"flip", api_canvas_flip},   {"flip_now", api_canvas_flip_now},
                                         {nullptr, nullptr}};
    static const luaL_Reg cameraLib[] = {{"begin", api_camera_begin},
                                         {"close", api_camera_close},
                                         {"preview", api_camera_preview},
                                         {"capture", api_camera_capture},
                                         {"mirror", api_camera_mirror},
                                         {"light", api_camera_light},
                                         {"resolution", api_camera_resolution},
                                         {"orientation", api_camera_orientation},
                                         {"zoom", api_camera_zoom},
                                         {"autofocus", api_camera_autofocus},
                                         {nullptr, nullptr}};
    // GALLERY ADDITION: sdcard.* (browse the whole card) and video.* (Motion-JPEG
    // playback) — see the api_sdcard_*/api_video_* comments above and GalleryBridge.cpp.
    static const luaL_Reg torchLib[] = {{"begin", api_torch_begin},
                                        {"close", api_torch_close},
                                        {"set", api_torch_set},
                                        {"get", api_torch_get},
                                        {nullptr, nullptr}};
    static const luaL_Reg sdcardLib[] = {{"list", api_sdcard_list},
                                         {"remove", api_sdcard_remove},
                                         {"size", api_sdcard_size},
                                         {"prewarm_thumb", api_sdcard_prewarm_thumb},
                                         {"thumb_ready", api_sdcard_thumb_ready},
                                         {"thumb_failed", api_sdcard_thumb_failed},
                                         {"mkdir", api_sdcard_mkdir},
                                         {"rmdir", api_sdcard_rmdir},
                                         {"move", api_sdcard_move},
                                         {"rotate", api_sdcard_rotate},
                                         {"exif_rotation", api_sdcard_exif_rotation},
                                         {"convert", api_sdcard_convert},
                                         {nullptr, nullptr}};
    static const luaL_Reg videoLib[] = {{"open", api_video_open},
                                        {"frame", api_video_frame},
                                        {"close", api_video_close},
                                        {nullptr, nullptr}};
    static const luaL_Reg pixLib[] = {{"open", api_pix_open},
                                      {"close", api_pix_close},
                                      {"me", api_pix_me},
                                      {"nodes", api_pix_nodes},
                                      {"send", api_pix_send},
                                      {"recv", api_pix_recv},
                                      {"tx_state", api_pix_tx_state},
                                      {"airtime", api_pix_airtime},
                                      {"stats", api_pix_stats},
                                      {"has_key", api_pix_has_key},
                                      {"request_key", api_pix_request_key},
                                      {"key_state", api_pix_key_state},
                                      {"duty_override", api_pix_duty_override},
                                      {"polite", api_pix_polite},
                                      {"open_read", api_pix_open_read},
                                      {"read", api_pix_read},
                                      {"close_read", api_pix_close_read},
                                      {"wr_open", api_pix_wr_open},
                                      {"write", api_pix_write},
                                      {"wr_sync", api_pix_wr_sync},
                                      {"wr_close", api_pix_wr_close},
                                      {"crc", api_pix_crc},
                                      {"preview", api_pix_preview},
                                      {nullptr, nullptr}};
    static const luaL_Reg vocLib[] = {{"record", api_voc_record}, {"play", api_voc_play},
                                      {"stop", api_voc_stop},     {"poll", api_voc_poll},
                                      {"gain", api_voc_gain},     {"mic", api_voc_mic},
                                      {"volume", api_voc_volume}, {"close", api_voc_close},
                                      {"rate", api_voc_rate},     {"info", api_voc_info},
                                      {"clock", api_voc_clock},     {"analog", api_voc_analog},
                                      {"bias", api_voc_bias},       {"slots", api_voc_slots},
                                      {"seek", api_voc_seek},       {"levels", api_voc_levels},
                                      {"pause", api_voc_pause},     {"resume", api_voc_resume},
                                      {"details", api_voc_details}, {"convert", api_voc_convert},
                                      {"section", api_voc_section},
                                      {"dir", api_voc_dir},         {"list", api_voc_list},
                                      {nullptr, nullptr}};
    luaL_newlib(AppL, screenLib);
    lua_setglobal(AppL, "screen");
    luaL_newlib(AppL, deviceLib);
    lua_setglobal(AppL, "device");
    luaL_newlib(AppL, storeLib);
    lua_setglobal(AppL, "store");
    luaL_newlib(AppL, netLib);
    lua_setglobal(AppL, "net");
    luaL_newlib(AppL, canvasLib);
    lua_setglobal(AppL, "canvas");
    luaL_newlib(AppL, cameraLib);
    lua_setglobal(AppL, "camera");
    luaL_newlib(AppL, torchLib);
    lua_setglobal(AppL, "torch");
    luaL_newlib(AppL, sdcardLib);
    lua_setglobal(AppL, "sdcard");
    luaL_newlib(AppL, videoLib);
    lua_setglobal(AppL, "video");
    luaL_newlib(AppL, pixLib);
    lua_setglobal(AppL, "pix");
    luaL_newlib(AppL, vocLib);
    lua_setglobal(AppL, "voc");

    if (luaL_dostring(AppL, script) != LUA_OK) {
        lua_close(AppL);
        AppL = nullptr;
        return -2;
    }

    // Does this app want to keep the Back/erase key? (e.g. a game whose controls sit next to it.)
    lua_getglobal(AppL, "keep_back");
    s_appKeepsBack = lua_toboolean(AppL, -1);
    lua_pop(AppL, 1);

    call_optional("on_open");
    return 0;
}

// True when a Lua app is loaded and asked to keep the erase/Back key (keep_back=true). The
// keyboard driver uses this: instead of quitting the app, erase is delivered as on_key("back").
extern "C" bool tdeck_lua_app_keeps_back(void)
{
    return AppL != nullptr && s_appKeepsBack;
}

extern "C" void tdeck_lua_app_tick(uint32_t dt)
{
    if (!AppL)
        return;
    lua_getglobal(AppL, "on_tick");
    if (!lua_isfunction(AppL, -1)) {
        lua_pop(AppL, 1);
        return;
    }
    lua_pushinteger(AppL, (lua_Integer)dt);
    if (lua_pcall(AppL, 1, 0, 0) != LUA_OK)
        lua_pop(AppL, 1);
}

extern "C" void tdeck_lua_app_touch(int x, int y)
{
    if (!AppL)
        return;
    lua_getglobal(AppL, "on_touch");
    if (!lua_isfunction(AppL, -1)) {
        lua_pop(AppL, 1);
        return;
    }
    lua_pushinteger(AppL, x);
    lua_pushinteger(AppL, y);
    if (lua_pcall(AppL, 2, 0, 0) != LUA_OK)
        lua_pop(AppL, 1);
}

// Continuous finger position while dragging (fires many times per press). Apps
// opt in by defining on_drag(x, y) — used e.g. by Breakout to steer the paddle.
extern "C" void tdeck_lua_app_drag(int x, int y)
{
    if (!AppL)
        return;
    lua_getglobal(AppL, "on_drag");
    if (!lua_isfunction(AppL, -1)) {
        lua_pop(AppL, 1);
        return;
    }
    lua_pushinteger(AppL, x);
    lua_pushinteger(AppL, y);
    if (lua_pcall(AppL, 2, 0, 0) != LUA_OK)
        lua_pop(AppL, 1);
}

// v21: finger lifted (or the press was otherwise lost/cancelled — see LuaApp.cpp's
// LV_EVENT_RELEASED/LV_EVENT_PRESS_LOST hookup). Apps opt in by defining on_release(x, y) —
// added specifically so apps.gallery/main.lua can tell "still touching" apart from "not
// touching any more" reliably (on_touch/on_drag alone can't: there was previously no signal
// at all for a finger lift, only for a fresh press or a move), to avoid starting an
// expensive blocking JPEG decode right as/while the user might resume scrolling.
extern "C" void tdeck_lua_app_release(int x, int y)
{
    if (!AppL)
        return;
    lua_getglobal(AppL, "on_release");
    if (!lua_isfunction(AppL, -1)) {
        lua_pop(AppL, 1);
        return;
    }
    lua_pushinteger(AppL, x);
    lua_pushinteger(AppL, y);
    if (lua_pcall(AppL, 2, 0, 0) != LUA_OK)
        lua_pop(AppL, 1);
}

// A key from the physical keyboard. Apps opt in by defining on_key(k).
//
// Printable characters arrive as themselves ("a", "7", " "). The keys that aren't
// characters arrive as names — "left", "right", "up", "down", "enter", "back", "esc" —
// so an app can read `if k == "left"` instead of memorising control codes.
extern "C" void tdeck_lua_app_key(uint32_t key)
{
    if (!AppL)
        return;
    lua_getglobal(AppL, "on_key");
    if (!lua_isfunction(AppL, -1)) {
        lua_pop(AppL, 1);
        return;
    }

    char one[2] = {0, 0};
    const char *name = nullptr;
    switch (key) {
    case 17: name = "up"; break;
    case 18: name = "down"; break;
    case 19: name = "right"; break;
    case 20: name = "left"; break;
    case 27: name = "esc"; break;
    case 8:  name = "back"; break;  // backspace
    case 127: name = "back"; break; // delete — same intent to a player
    case 10:
    case 13: name = "enter"; break;
    default:
        if (key >= 32 && key < 127) {
            one[0] = (char)key;
            name = one;
        }
        break;
    }
    if (!name) { // something we don't have a name for: don't invent one
        lua_pop(AppL, 1);
        return;
    }

    lua_pushstring(AppL, name);
    if (lua_pcall(AppL, 1, 0, 0) != LUA_OK)
        lua_pop(AppL, 1);
}

// 2026-10-29: the keyboard's Back (backspace/erase) key never reaches on_key — the keyboard
// driver turns it into a global "Back" gesture (handleBackGesture(): leaves the app for Home).
// Apps that want to use Back themselves (go from a photo back to the list, delete a character
// while typing a folder name) define on_back(); if it returns true the gesture is consumed and
// the app stays open, otherwise Back behaves as before. Returns false if no app / no on_back.
extern "C" bool tdeck_lua_app_back(void)
{
    if (!AppL)
        return false;
    lua_getglobal(AppL, "on_back");
    if (!lua_isfunction(AppL, -1)) {
        lua_pop(AppL, 1);
        return false;
    }
    bool consumed = false;
    if (lua_pcall(AppL, 0, 1, 0) == LUA_OK)
        consumed = lua_toboolean(AppL, -1) != 0;
    lua_pop(AppL, 1); // the result, or the error message if the call failed
    return consumed;
}

extern "C" void tdeck_lua_app_stop(void)
{
    if (!AppL)
        return;
    call_optional("on_close");
    tdeck_camera_release_uart(); // belt-and-braces: never leave the GPS UART stolen,
                                 // even if the app crashed or forgot camera.close()
    tdeck_gallery_video_close(); // ditto: never leave a video file handle open on the SD card
    tdeck_gallery_view_close();  // ditto: don't leave the viewer thinking stale data is valid
    tdeck_pix_close();           // T-Pix: plus d'emission apres la fermeture de l'app
    tdeck_pix_rd_close();
    tdeck_pix_wr_close();
    tdeck_voc_close(); // T-voc: plus de micro ni de son apres la fermeture de l'app
    tdeck_gallery_release_buffers(); // v6: give back the ~2.8MB Gallery session buffers, if any
    lua_close(AppL);
    AppL = nullptr;
    s_appKeepsBack = false;
}

// ---- Stage-1 self-test (launcher shows "Lua:5050" if Lua runs on-device) ------
extern "C" int tdeck_lua_selftest(void)
{
    lua_State *L = luaL_newstate();
    if (!L)
        return -1;
    luaL_requiref(L, LUA_GNAME, luaopen_base, 1);
    lua_pop(L, 1);
    int result = -1;
    if (luaL_dostring(L, "local s=0; for i=1,100 do s=s+i end; return s") == LUA_OK) {
        if (lua_isinteger(L, -1))
            result = (int)lua_tointeger(L, -1);
        else if (lua_isnumber(L, -1))
            result = (int)lua_tonumber(L, -1);
    }
    lua_close(L);
    return result;
}
