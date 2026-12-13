#if HAS_TFT && defined(VIEW_320x240) || defined(VIEW_240x320)

#include "graphics/view/TFT/TuiLabel.h" // tui_one_line: LONG_DOT needs a height
#include "graphics/view/TFT/TuiStatusBar.h" // the persistent top bar (note item A4)
#include "graphics/view/TFT/UnreadCounts.h" // unread, counted per conversation
#include "graphics/view/TFT/TFTView_320x240.h"
#include "Arduino.h"
#include "filesystem/IFileSystem.h"
#include "graphics/common/BatteryLevel.h"
#include "graphics/common/LoRaPresets.h"
#include "graphics/common/Ringtones.h"
#include "graphics/common/ViewController.h"
#include "graphics/driver/DisplayDriver.h"
#include "graphics/driver/DisplayDriverFactory.h"
#include "graphics/map/AsyncTileService.h"
#include "graphics/map/CURLService.h"
#include "graphics/map/MapPanel.h"
#include "graphics/map/TileProvider.h"
#include "graphics/map/URLService.h"
#include "graphics/view/TFT/LockWidgets.h" // the three lock-screen widgets
#include "graphics/view/TFT/Themes.h"
#include "images.h"
#include "input/InputDriver.h"
#include "lv_i18n.h"
#include "lvgl_private.h"
#include "styles.h"
#include "ui.h"
#include "util/About.h"
#include "util/FileLoader.h"
#include "util/ILog.h"
#include "util/ISpiLock.h"
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <functional>
#include <new> // std::nothrow, so a failed GUI allocation can't abort the boot
#include <iomanip>
#include <list>
#include <locale>
#include <random>
#include <sstream>
#include <time.h>
#ifdef ARDUINO_ARCH_ESP32
#include <HTTPClient.h> // Maps: USGS region downloader (tile fetch over on-demand WiFi)
#include <WiFiClientSecure.h>
#endif

#if defined(ARCH_PORTDUINO)
#include "PortduinoFS.h"
fs::FS &fileSystem = PortduinoFS;
#else
#include "LittleFS.h"
fs::FS &fileSystem = LittleFS;
#endif

#if defined(ARCH_PORTDUINO)
#include "util/LinuxHelper.h"
// #include "graphics/map/LinuxFileSystemService.h"
#include "graphics/map/SDCardService.h"
#elif defined(SENSECAP_INDICATOR)
#include "graphics/map/RemoteSDService.h"
#elif defined(HAS_SD_MMC)
#if defined(CONFIG_IDF_TARGET_ESP32P4)
#include "graphics/map/SDMMCCardService.h"
#else
#include "graphics/map/SDCardService.h"
#endif
#elif defined(SDCARD_SHARE_SPI)
#include "graphics/map/SDCardService.h"
#else
#include "graphics/map/SdFatService.h"
#endif
#include "filesystem/SdCard.h"
#include "graphics/map/PMTileService.h"

#ifndef MAX_NUM_NODES_VIEW
#define MAX_NUM_NODES_VIEW 250
#endif

#ifndef PACKET_LOGS_MAX
#define PACKET_LOGS_MAX 200
#endif

#ifndef MAP_DRAG_FRACTION
#define MAP_DRAG_FRACTION 8 // drag panning step as fraction of the map panel size
#endif

LV_IMAGE_DECLARE(img_circle_image);
LV_IMAGE_DECLARE(img_no_tile_image);
LV_IMAGE_DECLARE(node_location_pin24_image);

#define CR_REPLACEMENT 0x0C              // dummy to record several lines in a one line textarea
#define THIS TFTView_320x240::instance() // need to use this in all static methods

// Mesh kill-switch bridge into the firmware (defined in src/TDeckMeshSwitch.cpp).
// Linked across the UI/mesh boundary as a free function (no shared header).
extern "C" void tdeck_set_mesh_enabled(bool on);
extern "C" bool tdeck_get_mesh_enabled(void);
// GPS status bridge (src/TDeckGpsBridge.cpp) — live sats-in-view / lock / fix from
// the GPS driver itself, available while acquiring, before any position packet.
extern "C" uint32_t tdeck_gps_num_sats(void);
extern "C" bool tdeck_gps_has_lock(void);
extern "C" bool tdeck_gps_position(int32_t *lat, int32_t *lon);
extern "C" bool tdeck_gps_altitude(int32_t *meters); // metres above sea level, 3D fix only
extern "C" void tdeck_coverage_sample(uint32_t fromNode, int32_t rssi, float snr); // TDeckCoverage.cpp
extern "C" bool tdeck_coverage_enabled(void);
extern "C" void tdeck_coverage_set_enabled(bool on);
extern "C" int tdeck_coverage_count(void);
extern "C" bool tdeck_coverage_cell(int i, int32_t *lat, int32_t *lon, int *snrQ, int *rssi, int *n);
extern "C" void tdeck_coverage_clear(void);
volatile bool tdeck_connstatus_due = false; // see the 10s block: sent from loop(), never the UI task
extern "C" void tdeck_coverage_inject(int32_t lat, int32_t lon, int snrQ, int rssi); // ⛔ test data only
extern "C" void tdeck_coverage_load(void);
// Node bridge (src/TDeckNodesBridge.cpp), so the pins search can find people too.
extern "C" int tdeck_nodes_list(uint32_t *out, int maxN);
extern "C" const char *tdeck_node_name(uint32_t num);
extern "C" bool tdeck_node_position(uint32_t num, int32_t *latI, int32_t *lonI);
extern "C" uint32_t tdeck_gps_dop(void); // PDOP x100, 0 = unknown
// GPS on/off + check-interval control bridge (src/TDeckGpsControl.cpp) — applied
// live with no reboot.
extern "C" void tdeck_gps_set_enabled(bool on);
extern "C" void tdeck_gps_set_interval(uint32_t secs);
extern "C" bool tdeck_gps_get_enabled(void);
extern "C" void tdeck_gps_kick(void); // re-arm the GPS search after a sleep
// Lock screen on/off (src/TDeckLockControl.cpp). Persisted in NVS; default ON. When OFF,
// effectiveLockPin() reports 0 (which every gate reads as "no lock") and the manual
// double-click lock is skipped, so the device never shows the PIN pad.
extern "C" bool tdeck_lock_enabled(void);
extern "C" void tdeck_lock_set_enabled(bool en);
// How long after locking before the PIN is asked for again (TDeckLockGrace.cpp). 0 = always ask.
extern "C" uint32_t tdeck_lock_grace_secs(void);
extern "C" void tdeck_lock_set_grace_secs(uint32_t secs);
// Lock settings (src/TDeckLockPrefs.cpp). Mode: 0 Off, 1 Swipe, 2 PIN.
extern "C" int tdeck_lock_mode(void);
extern "C" void tdeck_lock_set_mode(int mode);
extern "C" int tdeck_lock_widget(void);
extern "C" bool tdeck_units_metric(void);         // F/C, src/TDeckUnits.cpp
extern "C" void tdeck_units_set_metric(bool metric);
extern "C" void tdeck_lock_set_widget(int w);
extern "C" uint32_t tdeck_lock_wx_minutes(void);
// Keeping the lock screen lit (jeeab/t-ui#8, reshaped - see lockDevice).
extern "C" int tdeck_lock_stayon_mins(void);   // 0 off, 255 always, else minutes
extern "C" int tdeck_lock_dim_pct(void);       // 0-100
extern "C" int tdeck_lock_unlock_key(void);    // 0 slide only, 1 space, 2 Alt+W
extern "C" void tdeck_lock_set_stayon_mins(int m);
extern "C" void tdeck_lock_set_dim_pct(int pct);
extern "C" void tdeck_lock_set_unlock_key(int k);
// Battery log (src/TDeckBattLog.cpp). One line a minute, so the cost of keeping the screen
// lit can be MEASURED rather than guessed - this board has no current sensor.
extern "C" bool tdeck_battlog_sample(int *mv, int *pct, int *usb, int *charging);
extern "C" void tdeck_lock_set_wx_minutes(uint32_t mins);
// Screenshot (src/TDeckScreenshot.cpp): arm it, then ask what happened.
extern "C" bool tdeck_shot_begin(void);
extern "C" bool tdeck_shot_capturing(void);
extern "C" const char *tdeck_shot_last_path(void);
extern "C" bool tdeck_shot_failed(void);
// One-shot position broadcast (src/TDeckShareLocation.cpp).
extern "C" void tdeck_share_location_request(void);
extern "C" uint8_t tdeck_share_location_state(void);
extern "C" void tdeck_share_location_clear(void);
// Keyboard backlight follows the screen (src/TDeckKeyboardLight.cpp). Persisted in NVS;
// default OFF, so a device nobody has touched keeps its keys dark exactly as before.
extern "C" bool tdeck_trackball_nav_enabled(void);
extern "C" bool tdeck_trackball_click_enabled(void);
extern "C" void tdeck_trackball_click_set_enabled(bool en);
extern "C" void tdeck_trackball_nav_set_enabled(bool en);
extern "C" int tdeck_trackball_speed(void);            // 0 slow, 1 normal, 2 fast
extern "C" void tdeck_trackball_set_speed(int v);
extern "C" int tdeck_trackball_style(void);            // 0 see-through, 1 solid
extern "C" void tdeck_trackball_set_style(int v);
extern "C" void tdeck_trackball_cursor_restyle(void);  // repaint without a reboot
extern "C" void tdeck_trackball_cursor_off(void);      // put the arrow away
extern "C" bool tdeck_trackball_cursor_state(int *x, int *y); // where it is, if it is up
extern "C" bool tdeck_trackball_take_scroll(int *dx, int *dy); // roll that hit an edge
extern "C" bool tdeck_kbdlight_enabled(void);
extern "C" void tdeck_kbdlight_set_enabled(bool en);
// 12/24-hour clock (src/TDeckClockFormat.cpp). Drives Meshtastic's own
// config.display.use_12h_clock, so the phone app and the device stay in agreement.
extern "C" bool tdeck_clock_get_12h(void);
extern "C" void tdeck_clock_set_12h(bool on);
// Time zone (so the clock reads local, not UTC). Index into the list in TDeckTimeZone.cpp,
// which must stay in the same order as the dropdown built in createSettingsScreen().
extern "C" void tdeck_tz_set(int idx);
extern "C" int tdeck_tz_get(void);
// Channel import: the UI reads the file (SD belongs to this task), the main loop applies it.
extern "C" void tdeck_channel_import_submit(const char *text, int len);
extern "C" int tdeck_channel_import_status(void);
extern "C" int tdeck_channel_import_count(void);
extern "C" void tdeck_channel_import_clear(void);

// WiFi status bridge (src/TDeckWifi.cpp): 0=off/unconfigured, 1=connecting, 2=connected
extern "C" int tdeck_wifi_state(void);
extern "C" void tdeck_wifi_ip(char *buf, int len);
// WiFi network scan (for the pick-from-a-list chooser)
extern "C" void tdeck_wifi_scan_start(void);
extern "C" int tdeck_wifi_scan_done(void); // -2 failed, -1 running, >=0 count
extern "C" void tdeck_wifi_scan_get(int i, char *ssid, int len, int *rssi, int *secure);
extern "C" void tdeck_wifi_scan_free(void);
// On-demand WiFi (for the File Share screen — connect without a reboot, drop it after)
extern "C" bool tdeck_wifi_connect_now(const char *ssid, const char *psk);
extern "C" void tdeck_wifi_disconnect_now(void);
extern "C" bool tdeck_wifi_connected(void);
// Shut Bluetooth down before Wi-Fi comes up (src/modules/AdminModule.cpp). One 2.4 GHz radio, and
// the BT stack holds RAM that a TLS handshake needs. Safe to call when BT is already down.
void disableBluetooth();
// The reserved run of internal RAM a TLS handshake needs (src/TDeckNet.cpp). Released just before
// a secure fetch and taken back after, because by the time anyone opens Get Apps the heap is too
// fragmented to find an unbroken 16KB anywhere.
extern "C" void tdeck_tls_reserve_release(void);
extern "C" void tdeck_tls_reserve_take(void);
// Ask the allocator what size it actually failed on, instead of us inferring it (src/TDeckNet.cpp).
extern "C" void tdeck_tls_report_alloc_fail(void);
// FTP file-share engine (TDeckFtp.cpp)
extern "C" void tdeck_ftp_start(const char *user, const char *pass);
extern "C" void tdeck_ftp_stop(void);
extern "C" void tdeck_ftp_service(void);
extern "C" bool tdeck_ftp_running(void);
// Snake game module (SnakeGame.cpp) — opened from its launcher tile.
extern "C" void snake_open(void);
// Notification centre (NotificationCenter.cpp): who messaged you, visible from any app.
extern "C" void notif_add(uint32_t from, uint8_t ch, bool isChannel, const char *who, const char *text);
#include <esp_heap_caps.h> // free-internal-heap readout for @@info

extern "C" const char *tdeck_node_name(uint32_t num); // TDeckNodesBridge.cpp
// Remote control over the USB cable (src/TDeckRemote.cpp).
extern "C" int tdeck_remote_take(int *x, int *y, int *x2, int *y2);
extern "C" const char *tdeck_remote_arg(void); // the text after @@place
extern "C" void tdeck_remote_reply(const char *what);
extern "C" void notif_init(void);
// EmojiText.cpp: emoji have no glyph in this build and LV_USE_FONT_PLACEHOLDER is 0, so they
// would draw as NOTHING. Turn them into short readable tags on the way to the screen.
extern "C" void emoji_to_text(const char *in, char *out, size_t outN);
extern "C" void notif_open(void);
extern "C" int notif_count(void);
extern "C" void notif_clear(void);
extern "C" void notif_clear_one(uint32_t from, uint8_t ch, bool isChannel);
// Redraw the Conversations list if it happens to be the screen you are looking at.
extern "C" void channels_unread_changed(void);
extern "C" bool notif_peek(int i, char *who, size_t whoN, char *text, size_t textN, uint32_t *ageSecs);
// Stopwatch module (StopwatchApp.cpp) — opened from its launcher tile.
extern "C" void stopwatch_open(void);
// Nodes + Favorites (NodesApp.cpp). Two launcher screens over one list, fed by the
// extern "C" bridge in src/TDeckNodesBridge.cpp so that MUI's own node panels are
// left completely untouched — Jake wants future device-ui updates to merge cleanly.
extern "C" void nodes_open(void);
extern "C" void favorites_open(void);
// Channels (ChannelsApp.cpp): what this device listens to, and who it has heard there.
extern "C" void channels_open(void);
// Notes module (NotesApp.cpp) — .txt notes on the SD card.
extern "C" void notes_open(void);
extern "C" void gemini_open(void); // GeminiApp.cpp - ask Gemini a question over wi-fi
extern "C" void gemini_idle_check(void); // frees its screen + buffers when unused
extern "C" void chess_open(void);        // ChessApp.cpp - play the engine
extern "C" void tdeck_tile_cache_clear(void); // SdFatService.cpp - frees ~1.5MB of decoded tiles
extern "C" void chess_idle_check(void);  // 128 objects; hands them back when unused
extern "C" void mail_open(void);       // MailApp.cpp - Gmail setup form + inbox count
extern "C" void mail_service_ui(void); // polls the inbox check while that screen is up
extern "C" void notes_open_file(const char *path); // Files app opens .txt files with this
// Calculator module (CalculatorApp.cpp).
extern "C" void calculator_open(void);
extern "C" void lua_app_open(void);   // Lua app engine — hello demo (from SD)
extern "C" void breakout_open(void);  // Breakout game (Lua, from SD)
extern "C" void metronome_open(void);  // Metronome tool (Lua, from SD)
extern "C" void lua_seed_bundled(void); // first-run install of bundled SD apps (once, versioned)
extern "C" void lua_run_path(const char *path); // run a user app by its SD script path
// Live RAM figures from the firmware side (TDeckMemInfo.cpp), linked across the
// UI/firmware boundary — used by the launcher's memory readout.
extern "C" uint32_t tdeck_free_heap(void);
extern "C" uint32_t tdeck_min_free_heap(void);
extern "C" uint32_t tdeck_free_psram(void);
extern "C" uint32_t tdeck_min_free_psram(void);
extern "C" int tdeck_lua_selftest(void); // Stage-1 app-engine proof: runs a Lua script on-device
// Crash diagnostics (TDeckMemInfo.cpp): why the device last restarted + last
// session's worst memory lows, persisted across the reboot in NVS.
extern "C" void tdeck_diag_boot(void);
extern "C" void tdeck_diag_tick(void);
extern "C" const char *tdeck_prev_reason_str(void);
extern "C" bool tdeck_prev_reason_bad(void);
extern "C" uint32_t tdeck_prev_psram_low(void);
extern "C" uint32_t tdeck_prev_heap_low(void);
// Freeze detector: if the previous session's main loop stalled before the reboot,
// how long it was stuck and which OSThread it was stuck inside.
extern "C" uint32_t tdeck_prev_stall_ms(void);
extern "C" const char *tdeck_prev_stall_thread(void);
extern "C" const char *tdeck_prev_stall_lock(void); // spiLock holder + loop state at stall time
extern "C" void tdeck_diag_set_version(const char *ver);  // TDeckMemInfo.cpp - names the build in the fault log
extern "C" void tdeck_prev_when(char *buf, int cap);      // " up=..s seen=..Z fw=.." for the previous run
void playBeep(); // buzz.cpp (C++ linkage) — completion chirp for the map downloader
// Sound toggle (TDeckBeep.cpp): drives Meshtastic's buzzer_mode — one switch for game/timer
// beeps AND message-notification sounds. Persists in the device config (no reboot).
extern "C" bool tdeck_sound_get_enabled(void);
extern "C" void tdeck_sound_set_enabled(bool on);
#if defined(INPUTDRIVER_ENCODER_TYPE)
// Set by the trackball driver on a double-click; polled by the launcher to go Home.
extern volatile bool tb_home_request;
// Trackball rolled up/down: move a whole row (-1 up, +1 down). Handled here rather than in
// the driver because only the launcher knows its grid is 3 tiles across; everywhere else a
// row is just the next item.
extern volatile int tb_nav_rows;
#endif

// Lock/wake gating, shared with the display + input drivers (declared extern in LGFXDriver.h,
// EncoderInputDriver.cpp, I2CKeyboardInputDriver.cpp). Defined here.
//  tdeck_input_gated -> screen is dark: swallow touch/keyboard/trackball-roll so only a
//                       trackball double-click can wake it.
//  tdeck_hold_dark   -> manual lock: LGFXDriver snaps the backlight to black and holds it.
volatile bool tdeck_input_gated = false;
volatile bool tdeck_hold_dark = false;
// Keep the lock screen lit at this brightness rather than fading to black. 0 = off.
volatile uint8_t tdeck_dim_floor = 0;
// A key or the trackball was pressed while the lock screen is lit: brighten for three
// seconds, do NOT unlock. Consumed by the UI poll.
volatile bool tdeck_stayon_boost_request = false;
// What the "tft" task is doing right now. Read by the stall watcher (src/TDeckMemInfo.cpp)
// when it catches a freeze, so the record names the operation and not merely the task.
// Always a string LITERAL - one pointer store, nothing copied, safe to read from another
// task because the worst case is a stale but still-valid literal.
volatile const char *tdeck_tft_where = "boot";

// How long the PIN pad may sit untouched before the screen goes black again. Fixed rather
// than a setting: it is a lock screen, and ten seconds is long enough to type a six-digit
// code but short enough that waking the device by accident in a pocket costs nothing.
static const uint32_t kLockPadIdleMs = 10000;
volatile bool tdeck_prog_mode = false;     // BT programming-mode screen up: suppress dim/gate/lock
volatile bool tdeck_prog_key_exit = false; // a keypress in programming mode requests exit (set by kbd driver)
//  tdeck_wake_request -> a physical keyboard key was pressed while the screen was dark/gated.
//  Polled alongside the trackball double-click so the keyboard is an alternate, more reliable
//  wake (the trackball button is stiff in Jake's 3D case). Wakes + shows the PIN pad, same path.
volatile bool tdeck_wake_request = false;
//  tdeck_calib_request -> Alt+C was pressed (keyboard emits 0x0C). Polled by the launcher to run
//  touch-screen calibration from the lock pad — a touch-independent fix when the screen is
//  miscalibrated (set by the keyboard driver, see I2CKeyboardInputDriver.cpp).
volatile bool tdeck_calib_request = false;
//  tdeck_back_request -> the "erase" (backspace) key was pressed while nothing was being typed
//  into. A user asked for a Back key alongside the trackball double-click, which is stiff in a
//  case. The keyboard driver decides "is the user typing?" (it has the focused widget);
//  handleBackGesture() below decides whether Back is allowed at all.
volatile bool tdeck_back_request = false;
// I / O on the keyboard zoom the map (jeeab/t-ui#7): -1 out, +1 in, 0 nothing pending. Set by
// the keyboard driver, acted on by the UI poll below - never inside the indev read.
volatile int tdeck_map_zoom_request = 0;
extern "C" bool tdeck_lua_app_focused(void); // LuaApp.cpp — is a Lua app the screen in front?
extern "C" bool tdeck_lua_app_back(void);    // TDeckLua.cpp — offers Back to the app's on_back()

#define LV_COLOR_HEX(C) {.blue = (C >> 0) & 0xff, .green = (C >> 8) & 0xff, .red = (C >> 16) & 0xff}

#define VALID_TIME(T) (T > 1000000 && T < UINT32_MAX)

constexpr lv_color_t colorRed = LV_COLOR_HEX(0xff5555);
constexpr lv_color_t colorDarkRed = LV_COLOR_HEX(0xa70a0a);
constexpr lv_color_t colorOrange = LV_COLOR_HEX(0xff8c04);
constexpr lv_color_t colorYellow = LV_COLOR_HEX(0xdbd251);
constexpr lv_color_t colorBlueGreen = LV_COLOR_HEX(0x05f6cb);
constexpr lv_color_t colorBlue = LV_COLOR_HEX(0x436C70);
constexpr lv_color_t colorGray = LV_COLOR_HEX(0x757575);
constexpr lv_color_t colorLightGray = LV_COLOR_HEX(0xAAFBFF);
constexpr lv_color_t colorMidGray = LV_COLOR_HEX(0x808080);
constexpr lv_color_t colorDarkGray = LV_COLOR_HEX(0x303030);
constexpr lv_color_t colorMesh = LV_COLOR_HEX(0x67ea94);

// children index of nodepanel lv objects (see addNode)
enum NodePanelIdx {
    node_img_idx,
    node_btn_idx,
    node_lbl_idx,
    node_lbs_idx,
    node_bat_idx,
    node_lh_idx,
    node_sig_idx,
    node_pos1_idx,
    node_pos2_idx,
    node_tm1_idx,
    node_tm2_idx
};

enum ScrollDirection {
    scrollDownLeft = 1,
    scrollDown = 2,
    scrollDownRight = 3,
    scrollLeft = 4,
    scrollRight = 6,
    scrollUpLeft = 7,
    scrollUp = 8,
    scrollUpRight = 9,
};

extern const char *firmware_version;

// Our launcher's own version, shown at the bottom of Settings. Bump this on every release and
// keep it in step with t-ui-installer/manifest.json, so "what's on the device?" has an answer.
// DIAGNOSTIC BUILD SWITCH. Comment this out for anything that ships: it makes the device run
// the Get Apps fetch by itself at boot (and the version string say so, so a test build can
// never be mistaken for a release on the Settings screen).
// #define GETAPPS_SELFTEST 1   <-- diagnostics OFF for release

#ifdef GETAPPS_SELFTEST
#define TUI_VERSION "2026.09.30.4-test"
#else
#define TUI_VERSION "2026.09.30.4"
#endif

TFTView_320x240 *TFTView_320x240::gui = nullptr;
lv_obj_t *TFTView_320x240::currentPanel = nullptr;
lv_obj_t *TFTView_320x240::spinnerButton = nullptr;
uint32_t TFTView_320x240::currentNode = 0;
time_t TFTView_320x240::startTime = 0;
uint32_t TFTView_320x240::pinKeys = 0;
bool TFTView_320x240::screenLocked = false;
bool TFTView_320x240::screenUnlockRequest = false;
lv_obj_t *TFTView_320x240::share_overlay = nullptr;
uint32_t TFTView_320x240::sharing_pin_id = 0;
std::vector<TFTView_320x240::PendingRetract> TFTView_320x240::pendingRetracts;
time_t TFTView_320x240::retractLastService = 0;
lv_obj_t *TFTView_320x240::maps_marker_layer = nullptr;
lv_obj_t *TFTView_320x240::maps_nodes_btn = nullptr;
lv_obj_t *TFTView_320x240::maps_nodes_lbl = nullptr;
lv_obj_t *TFTView_320x240::confirm_overlay = nullptr;
uint32_t TFTView_320x240::confirm_pin_id = 0;
uint32_t TFTView_320x240::confirm_dest = 0;
uint8_t TFTView_320x240::confirm_kind = 0;
TFTView_320x240::KbdSlide TFTView_320x240::kbdSlideState = TFTView_320x240::eKbdHidden;
int32_t TFTView_320x240::kbdPanelBaseY = INT32_MIN;

// file scope so a running slide can be targeted for deletion by exec callback
static void kbdSlideAnimCB(void *var, int32_t v)
{
    lv_obj_set_y((lv_obj_t *)var, v);
}

#if LV_USE_GESTURE_RECOGNITION
static bool mapDragged = false; // suppresses the node click at the end of a drag
#endif

// Hand the TLS reserve back. Declared here the same way tdeck_free_heap() above is.
extern "C" void tdeck_tls_reserve_release(void);

// Building the GUI is one ~16.5KB allocation that must come out of a single contiguous run of
// internal RAM. The TLS reserve deliberately holds 36KB of exactly that from the first line of
// setup(), which leaves this allocation sitting on a knife edge -- 8 bytes of growth was enough to
// turn it into a boot loop (bad_alloc -> terminate -> abort, before the splash ever drew).
//
// So: never let that be fatal. If the run isn't there, give the reserve back and try again. The
// cost is that Get Apps loses its head start and can hit the old fragmentation problem; the
// alternative is a device that does not boot at all, which is not a trade worth making.
// (Inlined into both overloads rather than shared in a helper: the constructor is private.)
TFTView_320x240 *TFTView_320x240::instance(void)
{
    if (!gui) {
        DisplayDriver *driver = DisplayDriverFactory::create(320, 240);
        gui = new (std::nothrow) TFTView_320x240(nullptr, driver);
        if (!gui) {
            tdeck_tls_reserve_release();
            gui = new (std::nothrow) TFTView_320x240(nullptr, driver);
        }
    }
    return gui;
}

TFTView_320x240 *TFTView_320x240::instance(const DisplayDriverConfig &cfg)
{
    if (!gui) {
        DisplayDriver *driver = DisplayDriverFactory::create(cfg);
        gui = new (std::nothrow) TFTView_320x240(&cfg, driver);
        if (!gui) {
            tdeck_tls_reserve_release();
            gui = new (std::nothrow) TFTView_320x240(&cfg, driver);
        }
    }
    return gui;
}

TFTView_320x240::TFTView_320x240(const DisplayDriverConfig *cfg, DisplayDriver *driver)
    : MeshtasticView(cfg, driver, new ViewController), screensInitialised(false), nodesFiltered(0), nodesChanged(true),
      processingFilter(false), packetLogEnabled(false), detectorRunning(false), cardDetected(false), formatSD(false),
      packetCounter(0), actTime(0), uptime(0), lastHeard(0), hasPosition(false), myLatitude(0), myLongitude(0),
      topNodeLL(nullptr), scans(0), selectedHops(0), chooseNodeSignalScanner(false), chooseNodeTraceRoute(false), qr(nullptr),
      db{}
{
    filter.active = false;
    highlight.active = false;
    objects.main_screen = nullptr;
}

/**
 * @brief Initialize view and boot screen
 * Note: We'll wait until we got our persistent data and then initialize
 *       the remaining screens.
 */
void TFTView_320x240::init(IClientBase *client)
{
    ILOG_DEBUG("TFTView_320x240 init...");
    ILOG_DEBUG("TFTView_320x240 db size: %d", sizeof(TFTView_320x240));
    ILOG_DEBUG("### Images size in flash ###");
    uint32_t total_size = 0;
    for (int i = 0; i < sizeof(images) / sizeof(ext_img_desc_t); i++) {
        total_size += images[i].img_dsc->data_size;
        ILOG_DEBUG("    %s: %d", images[i].name, images[i].img_dsc->data_size);
    }
    ILOG_DEBUG("================================");
    ILOG_DEBUG("### Total size: %d bytes ###", total_size);

    MeshtasticView::init(client);

    ui_init_boot();
    FileLoader::init(&fileSystem);
    if (!FileLoader::loadBootImage(objects.boot_logo))
        lv_image_set_src(objects.boot_logo, &img_meshtastic_boot_logo_image);
    // if boot logo is too big remove the label and center the image
    lv_obj_update_layout(objects.boot_logo);
    if (lv_obj_get_height(objects.boot_logo) > lv_display_get_vertical_resolution(displaydriver->getDisplay()) / 2) {
        lv_obj_set_pos(objects.boot_logo, 0, 0);
        lv_obj_add_flag(objects.firmware_label, LV_OBJ_FLAG_HIDDEN);
    } else {
        lv_label_set_text(objects.firmware_label, "Booting...");
    }

    // ---- T-UI splash restyle (cosmetic only — the boot->launcher handoff logic is untouched) ----
    // Black screen, big "T-UI" title, "booting" below. The stock Meshtastic logo/URL are hidden,
    // not removed, so the reboot spinner and boot-message plumbing keep working.
    lv_obj_set_style_bg_color(objects.boot_screen, lv_color_hex(0x000000), LV_PART_MAIN);
    lv_obj_add_flag(objects.boot_logo, LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_flag(objects.meshtastic_url, LV_OBJ_FLAG_HIDDEN);
    splash_title = lv_label_create(objects.boot_screen);
    lv_label_set_text(splash_title, "T-UI");
    lv_obj_set_style_text_color(splash_title, lv_color_hex(0xffffff), LV_PART_MAIN);
    lv_obj_set_style_text_font(splash_title, &ui_font_montserrat_20, LV_PART_MAIN);
    lv_obj_set_style_text_letter_space(splash_title, 8, LV_PART_MAIN);
    lv_obj_align(splash_title, LV_ALIGN_CENTER, 0, -18);
    lv_obj_clear_flag(objects.firmware_label, LV_OBJ_FLAG_HIDDEN);
    lv_label_set_text(objects.firmware_label, "booting");
    lv_obj_set_style_text_color(objects.firmware_label, lv_color_hex(0x8e8e93), LV_PART_MAIN);
    lv_obj_align(objects.firmware_label, LV_ALIGN_CENTER, 0, 14);
    // reboot spinner arc: recolor for the black background
    lv_obj_set_style_arc_color(objects.boot_logo_arc, lv_color_hex(0xffffff), LV_PART_INDICATOR);
    lv_obj_set_style_arc_color(objects.boot_logo_arc, lv_color_hex(0x2c2c2e), LV_PART_MAIN);

    time(&lastrun60);
    time(&lastrun10);
    time(&lastrun5);
    time(&lastrun1);

    lv_obj_add_event_cb(objects.boot_logo_button, ui_event_LogoButton, LV_EVENT_ALL, NULL);
    lv_obj_add_event_cb(objects.blank_screen_button, ui_event_BlankScreenButton, LV_EVENT_ALL, NULL);

    lv_timer_create(timer_event_programming_mode, 3000, NULL); // timer for programming mode button active
}

/**
 * @brief initialize UI with persistent data
 */
bool TFTView_320x240::setupUIConfig(const meshtastic_DeviceUIConfig &uiconfig)
{
    if (uiconfig.version == 1) {
        ILOG_INFO("setupUIConfig version %d", uiconfig.version);
        db.uiConfig = uiconfig;
        if (db.uiConfig.screen_timeout == 1) {
            db.uiConfig.screen_timeout = 30;
            controller->storeUIConfig(db.uiConfig);
        }
    } else {
        ILOG_WARN("invalid uiconfig version %d, reset UI settings to default", uiconfig.version);
        db.uiConfig.version = 1;
        db.uiConfig.screen_brightness = 153;
        db.uiConfig.screen_timeout = 30;
        controller->storeUIConfig(db.uiConfig);
    }

    lv_i18n_init(lv_i18n_language_pack);
    setLocale(db.uiConfig.language);

    if (state == MeshtasticView::eEnterProgrammingMode || state == MeshtasticView::eProgrammingMode ||
        state == MeshtasticView::eWaitingForReboot) {
        enterProgrammingMode();
        return false;
    }

    state = MeshtasticView::eSetupUIConfig;

    // now we have set language, continue creating all screens
    if (!screensInitialised)
        init_screens();

    // set language
    setLanguage(db.uiConfig.language);

    // TODO: set virtual keyboard according language
    //  setKeyboard(db.uiConfig.language);

    // set theme
    setTheme(db.uiConfig.theme);

    // grey out bell until we got the ringtone (0 = silent)
    Themes::recolorButton(objects.home_bell_button, false);
    Themes::recolorText(objects.home_bell_label, false);

    lv_obj_set_style_bg_img_recolor(objects.home_button, colorMesh,
                                    ((lv_style_selector_t)LV_PART_MAIN | (lv_style_selector_t)LV_STATE_DEFAULT));

    // set brightness
    if (displaydriver->hasLight())
        THIS->setBrightness(db.uiConfig.screen_brightness);

    // set timeout
    THIS->setTimeout(db.uiConfig.screen_timeout);

    // set screen/settings lock
    char buf[40];
    lv_snprintf(buf, 40, _("Lock: %s/%s"), db.uiConfig.screen_lock ? _("on") : _("off"),
                db.uiConfig.settings_lock ? _("on") : _("off"));
    lv_label_set_text(objects.basic_settings_screen_lock_label, buf);

    // set node filter options
    meshtastic_NodeFilter &filter = db.uiConfig.node_filter;
    lv_obj_set_state(objects.nodes_filter_unknown_switch, LV_STATE_CHECKED, filter.unknown_switch);
    lv_obj_set_state(objects.nodes_filter_offline_switch, LV_STATE_CHECKED, filter.offline_switch);
    lv_obj_set_state(objects.nodes_filter_public_key_switch, LV_STATE_CHECKED, filter.public_key_switch);
    // lv_dropdown_set_selected(objects.nodes_filter_channel_dropdown, filter.channel);
    lv_dropdown_set_selected(objects.nodes_filter_hops_dropdown, filter.hops_away);
    // lv_obj_set_state(objects.nodes_filter_mqtt_switch, LV_STATE_CHECKED, filter.mqtt_switch);
    lv_obj_set_state(objects.nodes_filter_position_switch, LV_STATE_CHECKED, filter.position_switch);
    lv_textarea_set_text(objects.nodes_filter_name_area, filter.node_name);

    // set node highlight options
    meshtastic_NodeHighlight &highlight = db.uiConfig.node_highlight;
    lv_obj_set_state(objects.nodes_hl_active_chat_switch, LV_STATE_CHECKED, highlight.chat_switch);
    lv_obj_set_state(objects.nodes_hl_position_switch, LV_STATE_CHECKED, highlight.position_switch);
    lv_obj_set_state(objects.nodes_hl_telemetry_switch, LV_STATE_CHECKED, highlight.telemetry_switch);
    lv_obj_set_state(objects.nodes_hliaq_switch, LV_STATE_CHECKED, highlight.iaq_switch);
    lv_textarea_set_text(objects.nodes_hl_name_area, highlight.node_name);

    // initialize own node panel
    if (ownNode && objects.node_panel)
        nodes[ownNode] = objects.node_panel;

    // touch screen calibration data
    uint16_t *parameters = (uint16_t *)db.uiConfig.calibration_data.bytes;
    if (db.uiConfig.calibration_data.size == 16 && (parameters[0] || parameters[7])) {
#ifndef IGNORE_CALIBRATION_DATA
        bool done = displaydriver->calibrate(parameters);
        char buf[32];
        lv_snprintf(buf, sizeof(buf), _("Screen Calibration: %s"), done ? _("done") : _("default"));
        lv_label_set_text(objects.basic_settings_calibration_label, buf);
#endif
    }

    // update home panel bell text
    setBellText(db.uiConfig.alert_enabled, !db.silent);
    bool off = !db.uiConfig.alert_enabled && db.silent;
    Themes::recolorButton(objects.home_bell_button, !off);
    Themes::recolorText(objects.home_bell_label, !off);
    objects.home_bell_button->user_data = (void *)off;

    // check SD card
    updateSDCard();

    // function callback for the map panel node symbol
    drawObjectCB = [this](uint32_t id, uint16_t x, uint16_t y, uint8_t zoom) {
        auto img = nodeObjects[id];
        if (!x && !y && !zoom) {
            lv_obj_add_flag(img, LV_OBJ_FLAG_HIDDEN);
            return;
        }
        lv_obj_move_foreground(img);
        lv_obj_clear_flag(img, LV_OBJ_FLAG_HIDDEN);
        if (zoom >= 10 || (zoom >= 7 && nodeObjects.size() < 10)) {
            lv_obj_clear_flag(img->spec_attr->children[0], LV_OBJ_FLAG_HIDDEN);
        } else {
            // hide text
            lv_obj_add_flag(img->spec_attr->children[0], LV_OBJ_FLAG_HIDDEN);
        }
        if (zoom >= 4) {
            // pin location image
            lv_img_set_src(img, &img_node_location_pin24_image);
            lv_img_set_zoom(img, 256);
            lv_obj_set_pos(img, x - 20, y - 24); // img has 40x35 size, needle at 24
            lv_image_set_inner_align(img, LV_IMAGE_ALIGN_TOP_MID);
            // lv_obj_set_style_align(img->spec_attr->children[0], LV_ALIGN_BOTTOM_MID, ((lv_style_selector_t)LV_PART_MAIN |
            // (lv_style_selector_t)LV_STATE_DEFAULT));
        } else {
            // circle image
            lv_img_set_src(img, &img_circle_image);
            lv_img_set_zoom(img, (zoom - 1) * 50 + 80);
            lv_obj_set_pos(img, x - 20, y - 17); // img has 40x35 size, circle at center
            lv_image_set_inner_align(img, LV_IMAGE_ALIGN_CENTER);
            // lv_obj_set_style_align(img->spec_attr->children[0], LV_ALIGN_CENTER, ((lv_style_selector_t)LV_PART_MAIN |
            // (lv_style_selector_t)LV_STATE_DEFAULT));
        }
    };

    lv_disp_trig_activity(NULL);
    return true;
}

/**
 * @brief display custom message on boot screen
 *        Note: currently, the firmware version field is used and set in main()/setup()
 */
void TFTView_320x240::updateBootMessage(const char *msg)
{
    if (msg)
        lv_label_set_text(objects.firmware_label, msg);
}

// =====================================================================================
//  Custom iPhone-style app-grid launcher
//  Boots first; each tile loads MUI's main_screen and activates the matching panel.
//  To add an app: add one entry to kApps[] below. (name, icon, button, panel, topPanel)
// =====================================================================================
namespace {
struct LauncherApp {
    const char *name;
    const void *icon;      // reuse MUI's existing button images
    uint32_t color;        // per-app icon tint (iOS-style)
    lv_obj_t **button;     // &objects.* addresses are stable after ui_init()
    lv_obj_t **panel;
    lv_obj_t **topPanel;
    void (*action)();      // optional custom open action; if set, overrides panel logic
    const char *sdPath;    // if set, this is an SD-card app; its tile hides when the file is
                           // deleted (uninstall). nullptr = built-in firmware app.
};

static const LauncherApp kApps[] = {
    // Mesh opens the full Meshtastic MUI (nodes/map/messages/settings all live in there).
    // Purple, not the green it used to be: Chats is green too, and side by side on page one
    // the two tiles were indistinguishable at a glance now that the tint colours them.
    {"Mesh", &img_home_button_image, 0xbf5af2, &objects.home_button, &objects.home_panel, &objects.top_panel, nullptr},
    // Notes = self-contained module (NotesApp.cpp), .txt files in /notes on SD.
    {"Notes", &img_messages_button_image, 0xffd60a, nullptr, nullptr, nullptr, &notes_open},
    // Jake's ask. ⚠️ Using it drops Bluetooth until the next reboot (one antenna); the app says
    // so on screen rather than letting a lost phone link look like a bug.
    {"Gemini", &img_messages_button_image, 0x30d158, nullptr, nullptr, nullptr, &gemini_open},
    {"Mail", &img_messages_button_image, 0xff9f0a, nullptr, nullptr, nullptr, &mail_open},
    {"Chess", &img_messages_button_image, 0xf2f2f2, nullptr, nullptr, nullptr, &chess_open},
    // Calculator = self-contained module (CalculatorApp.cpp).
    {"Calculator", &img_nodes_button_image, 0xff9f0a, nullptr, nullptr, nullptr, &calculator_open},
    // Breakout = a Lua GAME loaded from /apps/breakout/main.lua on the SD card.
    {"Breakout", &img_nodes_button_image, 0x0a84ff, nullptr, nullptr, nullptr, &breakout_open, "/apps/breakout/main.lua"},
    // Metronome = a Lua TOOL loaded from /apps/metronome/main.lua on the SD card.
    // (Deleting its folder on the SD card uninstalls it — its tile then disappears on reboot.)
    {"Metronome", &img_messages_button_image, 0xbf5af2, nullptr, nullptr, nullptr, &metronome_open,
     "/apps/metronome/main.lua"},
    // Files = our own SD-card browser screen.
    {"Files", &img_map_button_image, 0x0a84ff, nullptr, nullptr, nullptr, &TFTView_320x240::openFilesAction},
    // Maps = our own standalone map app (same SD-card tiles as the mesh map, own screen).
    {"Maps", &img_map_button_image, 0x5ac8fa, nullptr, nullptr, nullptr, &TFTView_320x240::openMapsAction},
    // Settings = our own screen (mesh kill switch lives here), opened via a custom action.
    {"Settings", &img_settings_button_image, 0x8e8e93, nullptr, nullptr, nullptr, &TFTView_320x240::openSettingsAction},
    // Get Apps = browse the published catalog over Wi-Fi and install straight to the SD card.
    {"Get Apps", &img_nodes_button_image, 0xbf5af2, nullptr, nullptr, nullptr, &TFTView_320x240::openGetAppsAction},
    // Snake = self-contained game module (SnakeGame.cpp), WASD/swipe controls.
    {"Snake", &img_nodes_button_image, 0x30d158, nullptr, nullptr, nullptr, &snake_open},
    // Flashlight = full-white screen at max backlight (its own action).
    {"Flashlight", &img_nodes_button_image, 0xffd60a, nullptr, nullptr, nullptr, &TFTView_320x240::openFlashlightAction},
    // Stopwatch = self-contained count-up timer module (StopwatchApp.cpp).
    // Renamed from "Stopwatch": it is a stopwatch, a countdown and now an alarm, and Jake's
    // call on t-ui#9 was "we can add to the timer app and rename it clock".
    {"Clock", &img_messages_button_image, 0x64d2ff, nullptr, nullptr, nullptr, &stopwatch_open},
    // Nodes = our own node list (NodesApp.cpp), with a star on each row. Deliberately
    // NOT the Mesh app's node panel: keeping it separate is what makes a device-ui
    // update a clean merge.
    {"Nodes", &img_nodes_button_image, 0x5ac8fa, nullptr, nullptr, nullptr, &nodes_open},
    // Favorites = the same list filtered to the starred ones.
    {"Favorites", &img_nodes_button_image, 0xffd60a, nullptr, nullptr, nullptr, &favorites_open},
    // Conversations = who you are talking to, plus the channels you listen to.
    {"Chats", &img_nodes_button_image, 0x30d158, nullptr, nullptr, nullptr, &channels_open},
    // Notifications = what has come in while you were elsewhere. Tapping the unread count in
    // the top bar opens the same page; this tile is how you get there when the count is zero.
    {"Alerts", &img_messages_button_image, 0xff453a, nullptr, nullptr, nullptr, &notif_open},
};

// --- simple per-app icons, drawn from lv_obj primitives (no image assets needed) ---
// Mix an accent colour into a dark base. Each home-screen tile is tinted by its own app
// colour, top more than bottom, which is what turns a grid of identical grey squares into
// something you can find an app on without reading the labels. The percentages are low on
// purpose - 16 and 4 - and were picked by rendering the grid on the PC and looking at it
// (C:\tdsim, "home-old" and "home-new"). Anything stronger reads as six coloured boxes.
uint32_t tintAccent(uint32_t base, uint32_t accent, int pct)
{
    const int r = (int)(((base >> 16) & 0xff) * (100 - pct) + ((accent >> 16) & 0xff) * pct) / 100;
    const int g = (int)(((base >> 8) & 0xff) * (100 - pct) + ((accent >> 8) & 0xff) * pct) / 100;
    const int b = (int)((base & 0xff) * (100 - pct) + (accent & 0xff) * pct) / 100;
    return ((uint32_t)r << 16) | ((uint32_t)g << 8) | (uint32_t)b;
}

lv_obj_t *icBox(lv_obj_t *p, int x, int y, int w, int h, uint32_t color, int radius)
{
    lv_obj_t *o = lv_obj_create(p);
    lv_obj_remove_style_all(o);
    lv_obj_set_pos(o, x, y);
    lv_obj_set_size(o, w, h);
    lv_obj_set_style_bg_color(o, lv_color_hex(color), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(o, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_set_style_radius(o, radius, LV_PART_MAIN);
    lv_obj_clear_flag(o, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_clear_flag(o, LV_OBJ_FLAG_CLICKABLE);
    return o;
}
lv_obj_t *icRing(lv_obj_t *p, int x, int y, int d, uint32_t color, int borderW)
{
    lv_obj_t *o = icBox(p, x, y, d, d, color, LV_RADIUS_CIRCLE);
    lv_obj_set_style_bg_opa(o, LV_OPA_TRANSP, LV_PART_MAIN);
    lv_obj_set_style_border_color(o, lv_color_hex(color), LV_PART_MAIN);
    lv_obj_set_style_border_width(o, borderW, LV_PART_MAIN);
    return o;
}
// A five-pointed star outline, drawn with lv_line.
//
// ⚠️ lv_line does NOT copy its point array — the points must outlive the object. So the shape is
// built ONCE into a static array in the line object's own coordinate space, and every star just
// positions its object; they can all share the one array precisely because the points are relative.
lv_obj_t *icStar(lv_obj_t *p, int x, int y, int size, uint32_t color, int w)
{
    static lv_point_precise_t pts[11];
    static int builtFor = -1;
    if (builtFor != size) {
        builtFor = size;
        const double R = size / 2.0, r = R * 0.42, cx = R, cy = R;
        for (int i = 0; i < 10; i++) {
            const double ang = (-90.0 + i * 36.0) * M_PI / 180.0;
            const double rad = (i % 2 == 0) ? R : r;
            pts[i].x = (lv_value_precise_t)(cx + rad * cos(ang));
            pts[i].y = (lv_value_precise_t)(cy + rad * sin(ang));
        }
        pts[10] = pts[0]; // close it
    }
    lv_obj_t *l = lv_line_create(p);
    lv_line_set_points(l, pts, 11);
    lv_obj_set_pos(l, x, y);
    lv_obj_set_style_line_color(l, lv_color_hex(color), LV_PART_MAIN);
    lv_obj_set_style_line_width(l, w, LV_PART_MAIN);
    lv_obj_set_style_line_rounded(l, true, LV_PART_MAIN);
    return l;
}

void buildTileIcon(lv_obj_t *tile, const char *name, uint32_t color)
{
    lv_obj_t *ic = lv_obj_create(tile); // transparent 46x40 icon canvas near the tile top
    lv_obj_remove_style_all(ic);
    lv_obj_set_size(ic, 46, 40);
    lv_obj_align(ic, LV_ALIGN_TOP_MID, 0, 8);
    lv_obj_clear_flag(ic, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_clear_flag(ic, LV_OBJ_FLAG_CLICKABLE);

    if (!strcmp(name, "Snake")) { // green body squares + red food
        icBox(ic, 5, 22, 9, 9, 0x30d158, 2);
        icBox(ic, 14, 22, 9, 9, 0x30d158, 2);
        icBox(ic, 14, 13, 9, 9, 0x30d158, 2);
        icBox(ic, 23, 13, 9, 9, 0x30d158, 2);
        icBox(ic, 34, 4, 8, 8, 0xff453a, 4);
    } else if (!strcmp(name, "Deep Space")) {
        // Black sky, a scatter of stars, and your ship climbing up through it. Drawn in
        // creation order so the void goes down first and everything else lands on top.
        icBox(ic, 0, 0, 46, 40, 0x05050a, 6); // the void
        icBox(ic, 5, 6, 2, 2, 0xffffff, 1);   // stars
        icBox(ic, 38, 8, 2, 2, 0xffffff, 1);
        icBox(ic, 12, 31, 2, 2, 0x9ad0ff, 1);
        icBox(ic, 34, 29, 2, 2, 0xffffff, 1);
        icBox(ic, 41, 19, 2, 2, 0xffe9a8, 1);
        icBox(ic, 7, 18, 2, 2, 0xffffff, 1);
        icBox(ic, 29, 4, 2, 2, 0x9ad0ff, 1);
        icBox(ic, 18, 35, 2, 2, 0xffffff, 1);
        icBox(ic, 21, 13, 4, 7, 0xffffff, 1);  // nose
        icBox(ic, 18, 19, 10, 8, 0xc7c7cc, 2); // hull
        icBox(ic, 12, 23, 6, 4, 0x0a84ff, 1);  // wings
        icBox(ic, 28, 23, 6, 4, 0x0a84ff, 1);
        icBox(ic, 21, 27, 4, 6, 0xff9f0a, 2);  // thruster
    } else if (!strcmp(name, "Weather")) {
        // A sun in the top-left with a few rays, and a white cloud drifting across it. The
        // cloud is drawn AFTER the sun so it sits in front — "partly cloudy" in one glance.
        icBox(ic, 6, 3, 15, 15, 0xffd60a, LV_RADIUS_CIRCLE); // sun disc
        icBox(ic, 12, 0, 3, 2, 0xffd60a, 1);                 // rays around the top/left
        icBox(ic, 1, 2, 3, 3, 0xffd60a, 1);
        icBox(ic, 0, 10, 2, 3, 0xffd60a, 1);
        icBox(ic, 23, 2, 3, 3, 0xffd60a, 1);
        icBox(ic, 1, 18, 3, 3, 0xffd60a, 1);
        icBox(ic, 15, 20, 28, 12, 0xf2f2f7, 6);               // cloud base
        icBox(ic, 18, 14, 14, 14, 0xf2f2f7, LV_RADIUS_CIRCLE); // left puff
        icBox(ic, 28, 16, 14, 13, 0xf2f2f7, LV_RADIUS_CIRCLE); // right puff
    } else if (!strcmp(name, "Flashlight")) { // bulb + rays
        icBox(ic, 17, 17, 12, 15, 0xffd60a, 4);
        icBox(ic, 19, 13, 8, 5, 0xfff3b0, 2);
        icBox(ic, 21, 2, 4, 8, 0xffd60a, 2);
        icBox(ic, 7, 7, 9, 4, 0xffd60a, 2);
        icBox(ic, 30, 7, 9, 4, 0xffd60a, 2);
    } else if (!strcmp(name, "T-Torch")) { // flashlight lying on its side, beam to the right
        icBox(ic, 0, 14, 6, 12, 0x636366, 2);   // tail cap
        icBox(ic, 5, 16, 19, 8, 0x8e8e93, 2);   // body
        icBox(ic, 9, 16, 2, 8, 0x636366, 0);    // grip rings
        icBox(ic, 14, 16, 2, 8, 0x636366, 0);
        icBox(ic, 18, 12, 4, 4, 0xff9f0a, 2);   // switch
        icBox(ic, 23, 10, 10, 20, 0xffc247, 3); // head
        icBox(ic, 32, 11, 3, 18, 0xfff3b0, 1);  // lens
        icBox(ic, 38, 8, 8, 3, 0xffd60a, 1);    // beam
        icBox(ic, 38, 19, 8, 3, 0xffd60a, 1);
        icBox(ic, 38, 30, 8, 3, 0xffd60a, 1);
    } else if (!strcmp(name, "Pinball")) { // bumper ring + ball + two angled flippers
        icRing(ic, 15, 1, 16, 0xff2d55, 3);
        icBox(ic, 20, 19, 7, 7, 0xffffff, LV_RADIUS_CIRCLE);
        lv_obj_t *lf = icBox(ic, 5, 31, 17, 5, 0xff9f0a, 2);
        lv_obj_set_style_transform_pivot_x(lf, 0, LV_PART_MAIN);
        lv_obj_set_style_transform_pivot_y(lf, 2, LV_PART_MAIN);
        lv_obj_set_style_transform_rotation(lf, 200, LV_PART_MAIN); // 20 deg, tip slopes to center
        lv_obj_t *rf = icBox(ic, 25, 31, 17, 5, 0xff9f0a, 2);
        lv_obj_set_style_transform_pivot_x(rf, 17, LV_PART_MAIN);
        lv_obj_set_style_transform_pivot_y(rf, 2, LV_PART_MAIN);
        lv_obj_set_style_transform_rotation(rf, -200, LV_PART_MAIN);
    } else if (!strcmp(name, "Clock")) { // ring + top button + hand
        icRing(ic, 10, 8, 26, color, 3);
        icBox(ic, 20, 2, 6, 6, color, 1);
        icBox(ic, 22, 15, 2, 9, color, 1);
    } else if (!strcmp(name, "Nodes")) { // two upper-torso silhouettes, the back one offset
        icBox(ic, 6, 16, 16, 12, 0x6a6a70, 6);  // back shoulders
        icRing(ic, 9, 6, 10, 0x6a6a70, 5);      // back head (filled by a thick border)
        icBox(ic, 18, 18, 20, 14, color, 7);    // front shoulders
        icRing(ic, 23, 6, 12, color, 6);        // front head
    } else if (!strcmp(name, "Favorites")) { // five-pointed star outline
        icStar(ic, 8, 6, 30, color, 3);
    } else if (!strcmp(name, "Chats")) { // two speech bubbles, the front one active
        icBox(ic, 4, 4, 26, 18, 0x6a6a70, 6);  // back bubble
        icBox(ic, 8, 20, 6, 5, 0x6a6a70, 1);   // its tail
        icBox(ic, 14, 16, 26, 20, color, 6);   // front bubble
        icBox(ic, 30, 34, 7, 6, color, 1);     // its tail
    } else if (!strcmp(name, "Alerts")) { // a bell: dome, rim, clapper
        icBox(ic, 13, 8, 20, 18, color, 8);           // dome
        icBox(ic, 21, 3, 4, 5, color, 2);             // the little loop on top
        icBox(ic, 9, 25, 28, 5, color, 2);            // rim
        icBox(ic, 20, 31, 6, 5, color, LV_RADIUS_CIRCLE); // clapper
    } else if (!strcmp(name, "Files")) { // folder
        icBox(ic, 8, 7, 15, 5, color, 1);
        icBox(ic, 6, 11, 34, 24, color, 3);
    } else if (!strcmp(name, "Gemini")) { // a four-pointed spark, drawn like the rest
        icBox(ic, 19, 2, 6, 38, color, 3);  // vertical
        icBox(ic, 2, 19, 40, 6, color, 3);  // horizontal
        icBox(ic, 33, 5, 5, 5, color, LV_RADIUS_CIRCLE); // small spark off the shoulder
    } else if (!strcmp(name, "Chess")) { // a pawn: head, collar, waist, base
        icBox(ic, 16, 4, 10, 10, color, LV_RADIUS_CIRCLE); // head
        icBox(ic, 13, 15, 16, 4, color, 2);                // collar
        icBox(ic, 17, 19, 8, 10, color, 2);                // body
        icBox(ic, 10, 30, 22, 6, color, 2);                // base
    } else if (!strcmp(name, "Mail")) { // envelope: body, then the flap as two leaning bars
        icBox(ic, 4, 9, 36, 24, color, 3);                   // the envelope body
        icBox(ic, 8, 13, 16, 4, 0x1c1c1e, 1);                // flap, left half, sloping down
        icBox(ic, 10, 16, 14, 4, 0x1c1c1e, 1);               //  stepped rather than rotated -
        icBox(ic, 13, 19, 10, 4, 0x1c1c1e, 1);               //  icBox cannot rotate, and three
        icBox(ic, 20, 13, 16, 4, 0x1c1c1e, 1);               //  steps a side reads as a V at
        icBox(ic, 20, 16, 14, 4, 0x1c1c1e, 1);               //  40px without needing one.
        icBox(ic, 21, 19, 10, 4, 0x1c1c1e, 1);
    } else if (!strcmp(name, "Notes")) { // page with lines
        icBox(ic, 11, 3, 24, 34, 0xf2f2f2, 3);
        icBox(ic, 15, 10, 16, 2, 0x8e8e93, 1);
        icBox(ic, 15, 16, 16, 2, 0x8e8e93, 1);
        icBox(ic, 15, 22, 16, 2, 0x8e8e93, 1);
        icBox(ic, 15, 28, 10, 2, 0x8e8e93, 1);
    } else if (!strcmp(name, "Calculator")) { // screen + button grid
        icBox(ic, 12, 3, 22, 34, 0x3a3a3c, 4);
        icBox(ic, 15, 6, 16, 6, color, 1);
        icBox(ic, 16, 18, 4, 4, 0xffffff, 1);
        icBox(ic, 22, 18, 4, 4, 0xffffff, 1);
        icBox(ic, 28, 18, 4, 4, 0xffffff, 1);
        icBox(ic, 16, 25, 4, 4, 0xffffff, 1);
        icBox(ic, 22, 25, 4, 4, 0xffffff, 1);
        icBox(ic, 28, 25, 4, 4, 0xffffff, 1);
    } else if (!strcmp(name, "Settings")) { // gear = ring + 4 nubs
        icRing(ic, 11, 7, 26, color, 5);
        icBox(ic, 21, 0, 4, 6, color, 1);
        icBox(ic, 21, 34, 4, 6, color, 1);
        icBox(ic, 1, 18, 6, 4, color, 1);
        icBox(ic, 39, 18, 6, 4, color, 1);
    } else if (!strcmp(name, "Maps")) { // location pin on a patch of "map"
        icBox(ic, 4, 6, 38, 28, 0x2f4f34, 4);          // map background
        icBox(ic, 8, 22, 16, 3, 0x6b8e6b, 1);          // a faint road
        icBox(ic, 18, 8, 14, 14, 0xff453a, LV_RADIUS_CIRCLE); // pin head
        icBox(ic, 22, 12, 6, 6, 0xffffff, LV_RADIUS_CIRCLE);  // pin hole
        icBox(ic, 23, 20, 4, 8, 0xff453a, 1);          // pin point
    } else if (!strcmp(name, "Mesh")) { // three connected nodes
        icBox(ic, 15, 2, 9, 9, color, LV_RADIUS_CIRCLE);
        icBox(ic, 4, 26, 9, 9, color, LV_RADIUS_CIRCLE);
        icBox(ic, 33, 26, 9, 9, color, LV_RADIUS_CIRCLE);
    } else if (!strcmp(name, "Breakout")) { // brick rows + ball + paddle
        icBox(ic, 5, 3, 10, 4, 0xff453a, 1);
        icBox(ic, 17, 3, 10, 4, 0xff9f0a, 1);
        icBox(ic, 29, 3, 10, 4, 0xffd60a, 1);
        icBox(ic, 5, 9, 10, 4, 0x30d158, 1);
        icBox(ic, 17, 9, 10, 4, 0xff453a, 1);
        icBox(ic, 29, 9, 10, 4, 0xff9f0a, 1);
        icBox(ic, 21, 22, 5, 5, 0xffffff, 2);      // ball
        icBox(ic, 14, 33, 18, 4, 0x0a84ff, 2);     // paddle
    } else if (!strcmp(name, "Metronome")) { // pyramid body + swinging bob
        icBox(ic, 12, 31, 22, 5, color, 1);
        icBox(ic, 15, 23, 16, 8, color, 1);
        icBox(ic, 18, 15, 10, 8, color, 1);
        icBox(ic, 21, 6, 5, 9, color, 1);
        icBox(ic, 26, 13, 6, 6, 0xffffff, 2);      // the bob, off to one side
    } else if (!strcmp(name, "Dice")) { // white die showing 5, red die showing 3
        icBox(ic, 3, 2, 20, 20, 0xf2f2f2, 5);
        icBox(ic, 6, 5, 4, 4, 0x1c1c1e, LV_RADIUS_CIRCLE);
        icBox(ic, 16, 5, 4, 4, 0x1c1c1e, LV_RADIUS_CIRCLE);
        icBox(ic, 11, 10, 4, 4, 0x1c1c1e, LV_RADIUS_CIRCLE);
        icBox(ic, 6, 15, 4, 4, 0x1c1c1e, LV_RADIUS_CIRCLE);
        icBox(ic, 16, 15, 4, 4, 0x1c1c1e, LV_RADIUS_CIRCLE);
        icBox(ic, 23, 17, 20, 20, 0xff453a, 5);
        icBox(ic, 26, 20, 4, 4, 0xffffff, LV_RADIUS_CIRCLE);
        icBox(ic, 31, 25, 4, 4, 0xffffff, LV_RADIUS_CIRCLE);
        icBox(ic, 36, 30, 4, 4, 0xffffff, LV_RADIUS_CIRCLE);
    } else if (!strcmp(name, "Reaction")) { // lightning bolt (two slanted strokes)
        lv_obj_t *b1 = icBox(ic, 20, 1, 8, 19, 0xffd60a, 2);
        lv_obj_set_style_transform_pivot_x(b1, 4, LV_PART_MAIN);
        lv_obj_set_style_transform_pivot_y(b1, 9, LV_PART_MAIN);
        lv_obj_set_style_transform_rotation(b1, 250, LV_PART_MAIN); // 25 deg lean
        lv_obj_t *b2 = icBox(ic, 15, 20, 8, 19, 0xffd60a, 2);
        lv_obj_set_style_transform_pivot_x(b2, 4, LV_PART_MAIN);
        lv_obj_set_style_transform_pivot_y(b2, 9, LV_PART_MAIN);
        lv_obj_set_style_transform_rotation(b2, 250, LV_PART_MAIN);
    } else if (!strcmp(name, "Score")) { // scoreboard: two columns of tally marks
        icBox(ic, 5, 5, 16, 30, 0x1c1c20, 3);
        icBox(ic, 25, 5, 16, 30, 0x1c1c20, 3);
        icBox(ic, 8, 10, 3, 9, 0x30d158, 1);
        icBox(ic, 13, 10, 3, 9, 0x30d158, 1);
        icBox(ic, 8, 23, 3, 9, 0x30d158, 1);
        icBox(ic, 28, 10, 3, 9, 0x0a84ff, 1);
        icBox(ic, 33, 10, 3, 9, 0x0a84ff, 1);
    } else if (!strcmp(name, "Tally")) { // four gate marks, the fifth struck through
        icBox(ic, 8, 8, 3, 22, 0xffffff, 1);
        icBox(ic, 14, 8, 3, 22, 0xffffff, 1);
        icBox(ic, 20, 8, 3, 22, 0xffffff, 1);
        icBox(ic, 26, 8, 3, 22, 0xffffff, 1);
        lv_obj_t *sl = icBox(ic, 5, 18, 30, 3, 0xff453a, 1); // the diagonal fifth
        lv_obj_set_style_transform_pivot_x(sl, 15, LV_PART_MAIN);
        lv_obj_set_style_transform_pivot_y(sl, 1, LV_PART_MAIN);
        lv_obj_set_style_transform_rotation(sl, -200, LV_PART_MAIN);
    } else if (!strcmp(name, "Convert")) { // two arrows pointing opposite ways
        icBox(ic, 7, 11, 26, 4, 0x30d158, 2);
        icBox(ic, 27, 7, 8, 4, 0x30d158, 2); // upper arrow head
        icBox(ic, 31, 11, 4, 4, 0x30d158, 2);
        icBox(ic, 13, 25, 26, 4, 0x0a84ff, 2);
        icBox(ic, 11, 25, 8, 4, 0x0a84ff, 2); // lower arrow head
        icBox(ic, 11, 21, 4, 4, 0x0a84ff, 2);
    } else if (!strcmp(name, "Intervals")) { // timer ring split into work/rest halves
        icRing(ic, 9, 6, 28, 0x30d158, 3);
        icBox(ic, 23, 12, 3, 9, 0xffffff, 1); // hand
        icBox(ic, 20, 1, 6, 5, 0x30d158, 1);  // crown
        icBox(ic, 9, 18, 12, 3, 0x0a84ff, 1); // the rest half
    } else if (!strcmp(name, "Breathe")) { // nested squares = the box expanding
        icRing(ic, 5, 3, 34, 0x0a84ff, 2);
        icRing(ic, 12, 10, 20, 0x30d158, 2);
        icBox(ic, 20, 18, 5, 5, 0xffffff, LV_RADIUS_CIRCLE);
    } else if (!strcmp(name, "Stars")) { // scattered stars with a warp streak
        icBox(ic, 8, 6, 3, 3, 0xffffff, LV_RADIUS_CIRCLE);
        icBox(ic, 30, 9, 4, 4, 0x9ad0ff, LV_RADIUS_CIRCLE);
        icBox(ic, 16, 26, 3, 3, 0xffe9a8, LV_RADIUS_CIRCLE);
        icBox(ic, 35, 29, 3, 3, 0xffffff, LV_RADIUS_CIRCLE);
        icBox(ic, 6, 20, 4, 4, 0xffffff, LV_RADIUS_CIRCLE);
        lv_obj_t *st = icBox(ic, 18, 17, 16, 3, 0xffffff, 2); // the streak
        lv_obj_set_style_transform_pivot_x(st, 0, LV_PART_MAIN);
        lv_obj_set_style_transform_pivot_y(st, 1, LV_PART_MAIN);
        lv_obj_set_style_transform_rotation(st, 250, LV_PART_MAIN);
    } else if (!strcmp(name, "T-Photo") || !strcmp(name, "Photo")) { // camera: viewfinder hump + body + lens
        icBox(ic, 16, 6, 14, 8, color, 3);                       // viewfinder hump
        icBox(ic, 3, 12, 40, 24, color, 6);                      // body
        icBox(ic, 13, 14, 20, 20, 0x1c1c1e, LV_RADIUS_CIRCLE);   // lens (dark)
        icRing(ic, 17, 18, 12, color, 2);                        // lens accent ring
        icBox(ic, 26, 18, 4, 4, 0xffffff, LV_RADIUS_CIRCLE);     // glare highlight
        icBox(ic, 36, 15, 4, 4, 0xffffff, LV_RADIUS_CIRCLE);     // shutter/flash dot
    } else if (!strcmp(name, "T-Gallery") || !strcmp(name, "Gallery")) { // stack of photos, front one showing a sun-over-hill snapshot
        icBox(ic, 2, 14, 26, 22, 0x2c2c2e, 3);                   // back photo (shadow, peeking out)
        icBox(ic, 9, 9, 26, 22, 0x3a3a3c, 3);                    // middle photo
        icBox(ic, 15, 4, 28, 24, color, 4);                      // front photo frame
        icBox(ic, 18, 7, 22, 15, 0x1c1c1e, 2);                   // front photo's picture area (dark)
        icBox(ic, 21, 10, 5, 5, 0xffd60a, LV_RADIUS_CIRCLE);     // sun
        icBox(ic, 18, 17, 22, 5, 0x30d158, 1);                   // hill/horizon
    } else { // fallback: a colored rounded square
        icBox(ic, 11, 8, 24, 24, color, 6);
    }
}

// Draw an app's OWN icon from a little text file it shipped (via Get Apps), so a brand-new app
// can have an icon with NO firmware flash — the whole point of an open app store. Format of
// /apps/<id>/icon.txt:
//     X=RRGGBB        one palette line per colour: a single char, '=', then 6 hex digits
//     ...picture...   then the picture, one line per row, ONE CHARACTER per pixel
// A space, a '.', or any character with no palette entry is transparent. Grid up to 40x40; it
// is scaled up whole-pixel to fill and is centred on the 46x40 tile-icon area. Returns false
// (and draws nothing) if there's no file or it can't be parsed, so the caller falls back to the
// built-in icon. Consecutive same-colour pixels in a row are merged into one box, so a full
// icon is a few dozen objects, not hundreds.
bool buildTileIconFromFile(lv_obj_t *tile, const char *path)
{
#if HAS_SDCARD && !HAS_SD_MMC && !ARCH_PORTDUINO
    FsFile f = SDFs.open(path, O_RDONLY);
    if (!f)
        return false;
    // ⛔ PSRAM. 2,560 bytes of internal RAM held forever to read an icon file that is parsed
    // once per app tile at startup. A 40x40 grid plus its palette sits well under this.
    //
    // ⛔ kIconBuf, NEVER sizeof(buf). This was `static char buf[2560]` until the RAM audit moved
    // it to PSRAM, which made it a POINTER - and the sizeof(buf) left behind silently became 4.
    // Every app icon shipped on the card then read as 3 bytes, failed to parse, and fell back to
    // the built-in icon. That is how Jake's weather app "lost its icon". It compiles clean and
    // reads correctly; the only defence is not writing sizeof on something that can become a
    // pointer. Same mistake, same day, in tdeckgemini::service().
    static const int kIconBuf = 2560;
    static char *buf = nullptr;
    if (!buf) {
        buf = (char *)heap_caps_malloc(kIconBuf, MALLOC_CAP_SPIRAM);
        if (!buf)
            buf = (char *)malloc(kIconBuf);
        if (!buf)
            return false;
    }
    int n = (int)f.read((uint8_t *)buf, kIconBuf - 1);
    f.close();
    if (n <= 0)
        return false;
    buf[n] = 0;

    uint32_t palColor[128] = {0};
    bool palOpaque[128] = {false};
    const char *rows[40];
    int rowLen[40];
    int rowCount = 0;
    int width = 0;

    char *p = buf;
    while (*p && rowCount < 40) {
        char *line = p;
        while (*p && *p != '\n' && *p != '\r')
            p++;
        int llen = (int)(p - line);
        while (*p == '\n' || *p == '\r') // terminate + step over the newline(s)
            *p++ = 0;
        if (llen == 0 || line[0] == '#')
            continue;
        if (llen >= 8 && line[1] == '=') { // palette entry "X=RRGGBB"
            unsigned char c = (unsigned char)line[0];
            if (c < 128) {
                palColor[c] = (uint32_t)strtoul(line + 2, nullptr, 16);
                palOpaque[c] = true;
            }
            continue;
        }
        rows[rowCount] = line; // a pixel row
        rowLen[rowCount] = llen;
        if (llen > width)
            width = llen;
        rowCount++;
    }

    if (rowCount == 0 || width == 0)
        return false;
    if (width > 46)
        width = 46;
    int height = rowCount;

    int scale = 46 / width;         // fill the 46x40 area, whole pixels only
    int sy = 40 / height;
    if (sy < scale)
        scale = sy;
    if (scale < 1)
        scale = 1;
    int offX = (46 - width * scale) / 2; // centre it
    int offY = (40 - height * scale) / 2;

    lv_obj_t *ic = lv_obj_create(tile); // only now that we know the file is a valid icon
    lv_obj_remove_style_all(ic);
    lv_obj_set_size(ic, 46, 40);
    lv_obj_align(ic, LV_ALIGN_TOP_MID, 0, 8);
    lv_obj_clear_flag(ic, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_clear_flag(ic, LV_OBJ_FLAG_CLICKABLE);

    for (int y = 0; y < height; y++) {
        const char *row = rows[y];
        int rlen = rowLen[y];
        int x = 0;
        while (x < width) {
            unsigned char c = (x < rlen) ? (unsigned char)row[x] : ' ';
            if (c >= 128 || !palOpaque[c]) { // transparent pixel
                x++;
                continue;
            }
            int runStart = x; // merge a run of the same char into one box
            while (x < width && (x < rlen ? (unsigned char)row[x] : ' ') == c)
                x++;
            icBox(ic, offX + runStart * scale, offY + y * scale, (x - runStart) * scale, scale, palColor[c], 0);
        }
    }
    return true;
#else
    (void)tile;
    (void)path;
    return false;
#endif
}
} // namespace

/**
 * @brief Build the custom launcher home screen (grid of app tiles from kApps[]).
 *        Must be called after ui_init() so objects.* screens/panels exist.
 */
// ---------------------------------------------------------------------------------------
// Trackball navigation: make a screen focusable.
//
// This UI was built for touch, so almost nothing was ever put in an LVGL input group - only a
// handful of text boxes and the games' key catchers. Group membership is what PREV/NEXT move
// between, so sending navigation keys at these screens did nothing at all: there was no focus
// to move, nothing highlighted, and Enter had no target. Hence "up and down scroll but nothing
// selects".
//
// So when trackball navigation is on, walk the screen and put everything clickable into the
// group, and give each one a visible focus ring - without a highlight, moving the focus is
// invisible and the whole thing feels broken even when it is working.
//
// Deliberately NOT recursive into clickable things: a launcher tile owns a label and an icon,
// and those must not become separate stops. Containers that are not themselves clickable are
// walked through, which is how the tiles inside each launcher page are reached.
// True while the PIN screen is up. The trackball driver asks so it can swallow navigation and
// select keys there: the focus group still holds the launcher's tiles (we deliberately leave it
// alone on the lock screen), and without this a click could fire a tile sitting behind the PIN
// pad - on a locked device.
// Is the map the screen being looked at? The keyboard driver asks before it takes I and O,
// so those keys are ordinary letters everywhere else.
// Is the lock screen currently being kept lit? The input drivers ask, because a key means
// something different here: anything but the chosen unlock key only brightens it.
extern "C" bool tdeck_stayon_active(void)
{
    return TFTView_320x240::stayOnActive();
}

extern "C" bool tdeck_maps_active(void)
{
    return TFTView_320x240::mapsScreenActive();
}

extern "C" bool tdeck_lockscreen_active(void)
{
    return objects.lock_screen && lv_screen_active() == objects.lock_screen;
}

// Is the Home grid in front? The launcher screen is a MEMBER, and instance() is private, so
// it is mirrored into a file-scope pointer by createLauncher() - the same shim pattern the
// other extern "C" helpers here use.
lv_obj_t *tdeck_launcher_scr = nullptr;

extern "C" bool tdeck_on_home_screen(void)
{
    return tdeck_launcher_scr && lv_screen_active() == tdeck_launcher_scr;
}

// "Is this device locked", as opposed to "is the keypad the screen you are looking at".
// The Notifications page can now be opened FROM the lock screen, so something has to be able
// to tell that the code has not been given yet - otherwise a notification row would be a way
// straight into the conversation it came from, and the lock would be decorative.
//
// Static member, not a free function: lockState is private and instance() is too, so a free
// function can reach neither. Same reason as tuiOpenChatWith and the rest beside it.
// --- what the status bar needs from the view ----------------------------------------------
// Static members, then extern "C" wrappers: launcherBatPct and db are private, and a free
// function can reach neither. Same arrangement as every other bridge in this file.
int TFTView_320x240::tuiBatteryPct(void) { return instance() ? instance()->launcherBatPct : -1; }

bool TFTView_320x240::tuiBatteryPlugged(void) { return instance() && instance()->launcherBatPlugged; }

bool TFTView_320x240::tuiClockText(char *out, int outN)
{
    if (!out || outN <= 0)
        return false;
    out[0] = 0;
    TFTView_320x240 *self = instance();
    time_t now;
    time(&now);
    if (!self || !VALID_TIME(now))
        return false; // no satellites yet: say nothing rather than a confident 00:00
    tm *lt = localtime(&now);
    if (self->db.config.display.use_12h_clock) {
        strftime(out, (size_t)outN, "%I:%M %p", lt);
        if (out[0] == '0')
            memmove(out, out + 1, strlen(out));
    } else {
        strftime(out, (size_t)outN, "%H:%M", lt);
    }
    return true;
}

extern "C" int tdeck_battery_pct(void) { return TFTView_320x240::tuiBatteryPct(); }
extern "C" bool tdeck_battery_plugged(void) { return TFTView_320x240::tuiBatteryPlugged(); }
extern "C" bool tdeck_clock_text(char *out, int outN) { return TFTView_320x240::tuiClockText(out, outN); }

// Static, like every other shim here: instance() is private, so a free extern "C" function
// cannot reach it but a static member can. This file has taught me that more than once.
bool TFTView_320x240::stayOnActive(void)
{
    TFTView_320x240 *self = instance();
    return self && self->stayOnSinceMs != 0;
}

bool TFTView_320x240::mapsScreenActive(void)
{
    TFTView_320x240 *self = instance();
    return self && self->maps_screen && lv_screen_active() == self->maps_screen;
}

bool TFTView_320x240::tuiDeviceLocked(void)
{
    return instance() && instance()->lockState != LOCK_NONE;
}

// Recompute the device-wide total from the per-conversation counts and repaint the top bar.
// Static member, not a free function: unreadMessages and instance() are both private.
void TFTView_320x240::tuiUnreadRecount(void)
{
    if (!instance())
        return;
    instance()->unreadMessages = unread_total();
    instance()->updateUnreadMessages();
}

extern "C" void tui_unread_recount(void) { TFTView_320x240::tuiUnreadRecount(); }

extern "C" bool tdeck_device_locked(void)
{
    return TFTView_320x240::tuiDeviceLocked();
}

static void tdeckCollectFocusables(lv_obj_t *parent, lv_group_t *g, int depth = 0)
{
    if (!parent || depth > 6)
        return;
    uint32_t n = lv_obj_get_child_count(parent);
    for (uint32_t i = 0; i < n; i++) {
        lv_obj_t *c = lv_obj_get_child(parent, i);
        if (!c || lv_obj_has_flag(c, LV_OBJ_FLAG_HIDDEN))
            continue;
        // Match on the WIDGET TYPE, not on the clickable flag. In LVGL 9 a plain container is
        // clickable by default, so a flag test would stop at the launcher's page containers and
        // never reach the tiles inside them - the grid would look empty to the trackball.
        bool isControl = lv_obj_check_type(c, &lv_button_class) || lv_obj_check_type(c, &lv_switch_class) ||
                         lv_obj_check_type(c, &lv_checkbox_class) || lv_obj_check_type(c, &lv_dropdown_class) ||
                         lv_obj_check_type(c, &lv_slider_class) || lv_obj_check_type(c, &lv_textarea_class);
        if (isControl) {
            lv_group_add_obj(g, c);
            // The focus ring. Local styles, so repeated rebuilds just overwrite.
            lv_obj_set_style_outline_width(c, 3, LV_PART_MAIN | LV_STATE_FOCUSED);
            lv_obj_set_style_outline_color(c, lv_color_hex(0x0a84ff), LV_PART_MAIN | LV_STATE_FOCUSED);
            lv_obj_set_style_outline_opa(c, LV_OPA_COVER, LV_PART_MAIN | LV_STATE_FOCUSED);
            lv_obj_set_style_outline_pad(c, 2, LV_PART_MAIN | LV_STATE_FOCUSED);
            // Lift the background a little as well. A thin ring alone is easy to lose against
            // the near-black tiles, and if you cannot see where the focus is, working navigation
            // still feels broken - which was the whole complaint that started this.
            lv_obj_set_style_bg_color(c, lv_color_hex(0x2f2f33), LV_PART_MAIN | LV_STATE_FOCUSED);
        } else {
            tdeckCollectFocusables(c, g, depth + 1);
        }
    }
}

// Rebuild the group for whatever screen is on display. Called when the screen changes and when
// the setting is switched on. With navigation off this clears the group instead, so a device
// that never enables it behaves exactly as it always did.
static void tdeckRefreshNavGroup(lv_obj_t *scr)
{
    // Do NOTHING unless the user actually asked for trackball navigation.
    //
    // The first version of this cleared the group on EVERY screen change whether the feature was
    // on or not, and that is what broke unlocking. lv_group_remove_all_objs() is not a quiet
    // operation: it sends LV_EVENT_DEFOCUSED to whatever currently has focus. Do that in the
    // middle of a screen transition - which is exactly when this ran - and the object being
    // notified can already be on its way out. A device you cannot get past the PIN screen on is
    // the worst thing this feature could possibly cost, so it now touches nothing at all unless
    // it has been switched on, and it stays away from the lock screen entirely.
    // ---------------------------------------------------------------------------------------
    // DISABLED - this approach cannot work, and it crashed the device.
    //
    // The default LVGL group is NOT free for us to use: updateLastHeard() (search for
    // _lv_ll_move_before in this file) reaches into lv_group_get_default()->obj_ll and reorders
    // it by hand every time a packet arrives, so the node list can float the most recently heard
    // node to the top. It caches a reference node in that list.
    //
    // Clearing and repopulating the same group left that cached pointer dangling, and the next
    // incoming mesh packet dereferenced it: Guru Meditation / LoadProhibited, roughly 44 seconds
    // after boot, over and over - a device that looked bootlooping but was really crashing on
    // whatever packet arrived first. Decoded backtrace:
    //     lv_ll_move_before <- updateLastHeard <- packetReceived <- ViewController::runOnce
    //
    // Doing this properly means a SEPARATE lv_group for trackball navigation and switching the
    // keypad indev between it and the default one - not borrowing the group the node list owns.
    // Until that is built, this does nothing at all.
    return;

    if (!tdeck_trackball_nav_enabled() || !scr)
        return;
    // Never the lock screen. Its PIN pad is a button matrix, which is not a thing we would add to
    // the group anyway, so there is nothing to gain here and everything to lose.
    if (scr == objects.lock_screen)
        return;
    // Nor while the screen is dark or locking - focus should sit still until the user is back.
    if (tdeck_input_gated)
        return;
    lv_group_t *g = lv_group_get_default();
    if (!g)
        return;
    lv_group_remove_all_objs(g);
    tdeckCollectFocusables(scr, g);
    // Land on the first item so something is highlighted the moment you arrive.
    lv_obj_t *first = lv_group_get_focused(g);
    if (!first && lv_group_get_obj_count(g) > 0)
        lv_group_focus_next(g);
}

void TFTView_320x240::createLauncher(void)
{
    ILOG_DEBUG("createLauncher()");

    launcher_screen = lv_obj_create(NULL);
    tdeck_launcher_scr = launcher_screen; // so tdeck_on_home_screen() can see it
    lv_obj_set_style_bg_color(launcher_screen, lv_color_hex(0x000000), LV_PART_MAIN);
    lv_obj_clear_flag(launcher_screen, LV_OBJ_FLAG_SCROLLABLE);

    // ---- top status bar (~24px): mesh dot + label left, clock center, battery right ----
    // The centre label shows the time (from the GPS satellites, in the zone set in Settings).
    // Tap it for the full diagnostics popup — that's where the RAM figures live now; it used
    // to show "ram NNk/NNk" here permanently, which was crash-hunting scaffolding.
    // It still flips to a red "last: <reason>" for ~20s after a fault restart.
    tdeck_diag_boot();   // capture last restart reason + last session's memory lows (once)
    tdeck_diag_set_version(TUI_VERSION); // after the boot read, so the previous run's version survives
    lua_seed_bundled();  // install bundled SD apps on first run of this firmware (once, then user-owned)
    // The strip itself. Flat, not a gradient - Jake, 2026-09-19: "maybe no status bar
    // gradient". Same height, same colour and same hairline as TuiStatusBar draws on every
    // other screen, so Home does not look like a different device.
    {
        lv_obj_t *bar = lv_obj_create(launcher_screen);
        lv_obj_remove_style_all(bar);
        lv_obj_set_size(bar, 320, 22);
        lv_obj_align(bar, LV_ALIGN_TOP_LEFT, 0, 0);
        lv_obj_set_style_bg_color(bar, lv_color_hex(0x0a0a0c), LV_PART_MAIN);
        lv_obj_set_style_bg_opa(bar, LV_OPA_COVER, LV_PART_MAIN);
        lv_obj_set_style_border_side(bar, LV_BORDER_SIDE_BOTTOM, LV_PART_MAIN);
        lv_obj_set_style_border_color(bar, lv_color_hex(0x2c2c2e), LV_PART_MAIN);
        lv_obj_set_style_border_width(bar, 1, LV_PART_MAIN);
        lv_obj_clear_flag(bar, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_clear_flag(bar, LV_OBJ_FLAG_CLICKABLE); // the labels on top of it stay tappable
    }

    launcher_mem_label = lv_label_create(launcher_screen);
    lv_label_set_text(launcher_mem_label, "T-Deck");
    lv_obj_set_style_text_color(launcher_mem_label, lv_color_hex(0xffffff), LV_PART_MAIN);
    lv_obj_set_style_text_font(launcher_mem_label, &ui_font_montserrat_12, LV_PART_MAIN);
    // Dead centre, like the clock on every other screen. It used to be pushed 40px right to
    // clear the unread count; that count now lives in its own left-hand slot, so it does not
    // need to be dodged any more.
    lv_obj_align(launcher_mem_label, LV_ALIGN_TOP_MID, 0, 4);
    // Tap the readout for a full, readable diagnostics popup (the top-bar text is
    // cramped; this is the "hard to see the numbers" fix).
    lv_obj_add_flag(launcher_mem_label, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_ext_click_area(launcher_mem_label, 12);
    lv_obj_add_event_cb(
        launcher_mem_label, [](lv_event_t *) { THIS->showDiagnostics(); }, LV_EVENT_CLICKED, NULL);
    lv_timer_create(
        [](lv_timer_t *) {
            if (!THIS->launcher_mem_label)
                return;
            tdeck_diag_tick();      // record new memory low-water marks (persists worst to NVS)
            THIS->logDiagBoot();    // once SD is up, append a line if we restarted from a fault
            char buf[64];
            // For the first ~20s after a fault, flash WHY we last restarted (red) so
            // it can't be missed; then settle into the live heap/PSRAM readout.
            if (tdeck_prev_reason_bad() && lv_tick_get() < 20000) {
                if (tdeck_prev_stall_ms()) // freeze detector caught it in the act: name the culprit
                    snprintf(buf, sizeof(buf), "last: %s in %s (%lus)", tdeck_prev_reason_str(),
                             tdeck_prev_stall_thread(), (unsigned long)(tdeck_prev_stall_ms() / 1000));
                else
                    snprintf(buf, sizeof(buf), "last: %s  ps low %luk", tdeck_prev_reason_str(),
                             (unsigned long)(tdeck_prev_psram_low() / 1024));
                lv_obj_set_style_text_color(THIS->launcher_mem_label, lv_color_hex(0xff453a), LV_PART_MAIN);
            } else {
                // Normal case: the clock. The device gets accurate time from the GPS satellites,
                // and the time zone set in Settings makes localtime() local. Before any valid time
                // arrives (or with no GPS fix yet) fall back to the device name rather than
                // showing a confidently wrong 00:00. The RAM figures this replaced were a
                // leftover from the crash hunt and still live in the tap-to-open diagnostics.
                time_t now;
                time(&now);
                if (VALID_TIME(now)) {
                    tm *lt = localtime(&now);
                    // 12- or 24-hour, per Settings. This clock used to be hard-wired to 12-hour
                    // while the Meshtastic screens right next to it already honoured the setting,
                    // so a 24-hour user got both on one device (reported from Europe).
                    if (THIS->db.config.display.use_12h_clock) {
                        strftime(buf, sizeof(buf), "%I:%M %p", lt);
                        if (buf[0] == '0') // "07:05 PM" -> "7:05 PM"
                            memmove(buf, buf + 1, strlen(buf));
                    } else {
                        strftime(buf, sizeof(buf), "%H:%M", lt);
                    }
                } else {
                    strcpy(buf, "T-Deck");
                }
                lv_obj_set_style_text_color(THIS->launcher_mem_label, lv_color_hex(0xffffff), LV_PART_MAIN);
            }
            lv_label_set_text(THIS->launcher_mem_label, buf);
        },
        1000, NULL);

    // No "mesh" dot + label here any more (Jake, 2026-09-18: "header remove mesh with green
    // dot"). The radio being on is the normal state, so a permanent green dot was just clutter
    // in the one corner the notification count wants. mesh_status_icon stays null; setMeshEnabled
    // null-guards it and now drives the warning label below instead.
    //
    // Unread-message count, top-left. Green so a new message stands out; blank when there are
    // none. Fed by updateUnreadMessages() (incremented on arrival, cleared to 0 the moment the
    // messages are opened — so checking your messages clears this count).
    launcher_unread_label = lv_label_create(launcher_screen);
    lv_obj_set_style_text_color(launcher_unread_label, lv_color_hex(0x30d158), LV_PART_MAIN);
    lv_obj_set_style_text_font(launcher_unread_label, &ui_font_montserrat_12, LV_PART_MAIN);
    lv_obj_align(launcher_unread_label, LV_ALIGN_TOP_LEFT, 6, 4);
    // "Notifications" when there is nothing, exactly as the shared bar reads, rather than an
    // empty space that gives no hint there is anything to tap.
    lv_label_set_text(launcher_unread_label, "Notifications");
    lv_obj_set_style_text_color(launcher_unread_label, lv_color_hex(0x8e8e93), LV_PART_MAIN);
    // Jake: "then youd click the '1msg' it would take you to a notifications page". This is
    // that "1msg". The hit area is grown well past the text, because a 12px label is a
    // cruel tap target.
    lv_obj_add_flag(launcher_unread_label, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_ext_click_area(launcher_unread_label, 14);
    lv_obj_add_event_cb(
        launcher_unread_label, [](lv_event_t *) { lv_async_call([](void *) { notif_open(); }, nullptr); },
        LV_EVENT_CLICKED, NULL);

    // The dot is gone, but going off-grid silently would be worse than the clutter was: when the
    // radio is switched OFF, say so in words. Blank — and therefore invisible — the rest
    // of the time, which is nearly always.
    launcher_mesh_off_label = lv_label_create(launcher_screen);
    lv_obj_set_style_text_color(launcher_mesh_off_label, lv_color_hex(0x8e8e93), LV_PART_MAIN);
    lv_obj_set_style_text_font(launcher_mesh_off_label, &ui_font_montserrat_12, LV_PART_MAIN);
    lv_obj_align_to(launcher_mesh_off_label, launcher_unread_label, LV_ALIGN_OUT_RIGHT_MID, 0, 0);
    lv_label_set_text(launcher_mesh_off_label, meshEnabled ? "" : "mesh off");
    updateUnreadMessages(); // reflect any count that already accrued before the grid was built
    tui_statusbar_init();   // the persistent top bar, on the top layer, hidden until a screen asks
    notif_init();           // build the notification card NOW, on the UI task — a message can
                            // arrive on the mesh task at any moment and must not create objects

    // battery percentage (top-right); fed by updateMetrics()->updateLauncherBattery().
    launcher_battery_label = lv_label_create(launcher_screen);
    lv_obj_set_style_text_color(launcher_battery_label, lv_color_hex(0xffffff), LV_PART_MAIN);
    // montserrat_12 and -6, matching the shared bar. It was the default font, which is bigger
    // than everything beside it and made Home look like it had been laid out by someone else.
    lv_obj_set_style_text_font(launcher_battery_label, &ui_font_montserrat_12, LV_PART_MAIN);
    lv_obj_align(launcher_battery_label, LV_ALIGN_TOP_RIGHT, -6, 4);
    updateLauncherBattery();

    // ---- paged app grid (built into buildAppGrid so it can be rebuilt live) ----
    scanUserApps();  // discover any user apps on the SD card (once per boot)
    buildAppGrid();  // assemble the ordered list + build the tiles

    // NOTE: no on-screen "return to launcher" button. Home is reached exclusively by
    // trackball double-click (see the poll timer below + EncoderInputDriver). A focusable
    // button on main_screen would otherwise catch a normal single-click ENTER and jump
    // home unexpectedly while navigating the Meshtastic screens.

    // A config-sync event briefly loads main_screen right after boot. Re-assert the right
    // screen for the first few seconds so the device settles, then the timer self-stops.
    lv_timer_t *bootHome = lv_timer_create(
        [](lv_timer_t *) {
            // If we booted locked, keep the PIN pad up (don't let config-sync reveal the UI);
            // otherwise settle on the launcher grid.
            lv_obj_t *want = THIS->launcher_screen;
            // A finger on the glance brightens it for three seconds, exactly as a key does.
            // Jake: "it doesn't light up if I touch the screen" - the boost was requested from
            // the keyboard and trackball drivers only, which on a touchscreen showing a
            // "slide to unlock" control is the one input it ignored.
            if (THIS->lockState == LOCK_GLANCE)
                tdeck_stayon_boost_request = true;
            if (THIS->lockState == LOCK_GLANCE && THIS->lockglance_screen)
                want = THIS->lockglance_screen;
            else if (THIS->lockState != LOCK_NONE && THIS->lockpad_screen)
                want = THIS->lockpad_screen;
            if (want && lv_screen_active() != want)
                lv_screen_load_anim(want, LV_SCR_LOAD_ANIM_NONE, 0, 0, false);
        },
        400, NULL);
    lv_timer_set_repeat_count(bootHome, 15); // ~6s of boot settling (the config-sync can load
                                             // main_screen a few seconds in), then stop

#ifdef GETAPPS_SELFTEST
    // Diagnostic builds only: exercise the Get Apps catalog fetch unattended, ~20s after boot,
    // and log what happened. Never in a release build - see getappsSelfTest().
    lv_timer_create([](lv_timer_t *) { THIS->getappsSelfTest(); }, 1000, NULL);
#endif

#if defined(INPUTDRIVER_ENCODER_TYPE)
    // Poll the trackball double-click flag (~16x/sec, runs forever) and run the gesture:
    // wake / unlock / go Home / lock, depending on the current state (see handleHomeGesture).
    lv_timer_create(
        [](lv_timer_t *) {
            // Either the trackball double-click OR (when the screen is dark) a keyboard key
            // runs the gesture. The keyboard is the reliable wake for the stiff trackball.
            // The "erase" key asking to go back. Separate from the Home gesture below: Back
            // steps out of what you're in, it never sleeps the device the way a double-click
            // on Home does.
            if (tdeck_back_request) {
                tdeck_back_request = false;
                THIS->handleBackGesture();
            }

            // Remote control over USB. Costs one volatile read per tick when idle.
            THIS->remoteService();
            // Cursor against an edge scrolls the page. Returns immediately when the cursor is
            // off or hidden, which is almost always.
            THIS->trackballEdgeScroll();

            // I / O zoomed the map (jeeab/t-ui#7). Done here rather than in the keyboard read:
            // setZoom() rebuilds the tile layer, which is far too much work to do inside an
            // input callback.
            if (tdeck_map_zoom_request) {
                const int dir = tdeck_map_zoom_request;
                tdeck_map_zoom_request = 0;
                if (THIS->userMap && TFTView_320x240::mapsScreenActive()) {
                    THIS->userMap->setZoom(MapTileSettings::getZoomLevel() + dir);
                    THIS->updateMapsZoom();
                }
            }
            // The persistent top bar. Cheap: it returns immediately unless the screen showing
            // has asked for it, and lv_label_set_text skips unchanged strings.
            tui_statusbar_tick();
            // The PIN pad had no timeout of its own: wake the device, don't type the code, and
            // it sat there lit until the battery ran down. The main screen timeout does not cover
            // it, because the pad counts as an active screen. Ten seconds without a touch and it
            // goes back to black - the same state lockDevice() puts it in, so a double-click or a
            // key brings the pad straight back. Any partly-typed PIN is discarded on the way, which
            // is what you want anyway.
            // The lock screen being KEPT lit is its own state; the idle timeout below must not
            // treat it as "sitting there forgotten" and snap it black.
            THIS->serviceBattLog(); // self-throttled to once a minute
            if (tdeck_stayon_boost_request) {
                tdeck_stayon_boost_request = false;
                THIS->stayOnBoost();
            }
            if (THIS->stayOnSinceMs) {
                THIS->serviceStayOn();
            } else if ((THIS->lockState == LOCK_ENTRY || THIS->lockState == LOCK_GLANCE) &&
                       lv_display_get_inactive_time(NULL) > kLockPadIdleMs) {
                THIS->lockDevice();
            }

            // ⛔ THE LOCK IS AN INVARIANT, NOT A SIX-SECOND WINDOW.
            //
            // Jake, 2026-09-25: "seemed to boot into MUI instead of the pin screen. sometimes
            // normally the screen flashes to mui then back for some reason on boot." Both halves
            // are the same race. A config-sync event loads main_screen shortly after boot, and
            // the only thing putting the lock back was bootHome - a timer that re-asserts every
            // 400ms and then STOPS AFTER 15 REPEATS. Sync inside six seconds: you see the flash.
            // Sync after six seconds: the Meshtastic UI stays up and THE DEVICE IS UNLOCKED, with
            // his messages and settings reachable without the PIN he set.
            //
            // Widening the window would be the same bug with a bigger number. Ten call sites load
            // main_screen and more will be added, so this does not chase the writers: while the
            // device is locked, the lock screen IS the active screen, checked forever, for the
            // cost of one pointer compare a tick.
            //
            // ⚠️ LOCK_ENTRY and LOCK_GLANCE ONLY. LOCK_DARK is the screen-off state and has no
            // screen of its own to be "correct"; forcing one there would fight the wake path,
            // and this device has already been made unwakeable once by exactly that kind of
            // well-meant assertion. Assert only where the right answer is unambiguous.
            // ⛔ ONLY AGAINST main_screen, AND ONLY AFTER IT HAS PERSISTED. Jake, 2026-09-25:
            // "whenever im tpying in the pin, its just reboots and goes tot he t-ui logo".
            //
            // The first version asserted against ANY screen that was not the expected lock
            // screen. Waking runs glance -> pad, and for the instant between lockGlanceUnlocked()
            // setting LOCK_ENTRY and showLockPad() loading the pad, the active screen is still
            // the glance - so this fired and issued a SECOND lv_screen_load_anim() from the poll
            // timer, racing the one the button's own event handler was already doing. Two screen
            // loads for the same transition, one from inside an event, is the shape that has
            // frozen this device before.
            //
            // What it exists to stop is exactly one thing: a config-sync revealing the Meshtastic
            // UI while the device is locked. So watch for THAT, not for "anything unexpected" -
            // and require it to still be there on the next pass, so no transition can trip it.
            if (THIS->lockState == LOCK_ENTRY || THIS->lockState == LOCK_GLANCE) {
                static uint8_t strikes = 0;
                if (lv_screen_active() == objects.main_screen) {
                    if (++strikes >= 2) {
                        strikes = 0;
                        lv_obj_t *want =
                            (THIS->lockState == LOCK_GLANCE) ? THIS->lockglance_screen : THIS->lockpad_screen;
                        if (want) {
                            ILOG_WARN("lock: the Meshtastic UI appeared while locked - putting the lock back");
                            lv_screen_load_anim(want, LV_SCR_LOAD_ANIM_NONE, 0, 0, false);
                        }
                    }
                } else {
                    strikes = 0;
                }
            }

            mail_service_ui(); // no-op unless the Mail screen is up and a check is running
            gemini_idle_check(); // hands Gemini's memory back once it has been left alone
            chess_idle_check();  // and the chess board, which is the biggest of them

            // Coverage overlay: self-throttled by its own change check, so calling it on every
            // pass costs a handful of comparisons when nothing has moved.
            if (THIS->maps_screen && lv_screen_active() == THIS->maps_screen)
                THIS->refreshCoverageOverlay();

            // Keep the glance honest while it is up: its clock would otherwise be frozen at
            // whatever time it was built, and a message arriving would not appear. Cheap -
            // it only does anything on the one screen, and only twice a second.
            if (THIS->lockState == LOCK_GLANCE && THIS->lockglance_screen &&
                lv_screen_active() == THIS->lockglance_screen) {
                static uint32_t lastGlance = 0;
                uint32_t nowT = lv_tick_get();
                if (nowT - lastGlance > 500) {
                    lastGlance = nowT;
                    THIS->refreshLockGlance(false);
                }
            }

            // Keep the focus group pointed at the screen the user is actually looking at. There
            // is no central "screen changed" hook, and this poll already runs 16x a second, so
            // it is the natural place to notice. Cheap: the walk only happens on a change.
            {
                static lv_obj_t *lastNavScreen = nullptr;
                static lv_obj_t *pendingScreen = nullptr;
                static uint8_t settleTicks = 0;
                static bool lastNavOn = false;
                lv_obj_t *scr = lv_screen_active();
                bool navOn = tdeck_trackball_nav_enabled();
                if (scr != lastNavScreen || navOn != lastNavOn) {
                    // Wait for the screen to stop changing before touching focus. Screen loads
                    // here are animated, and rearranging the group while one is still running is
                    // how the lock screen got broken the first time. Three ticks of this 60ms
                    // poll is ~180ms - comfortably past the 100ms fade - and nobody can roll a
                    // trackball fast enough to notice the wait.
                    if (scr != pendingScreen) {
                        pendingScreen = scr;
                        settleTicks = 0;
                    } else if (++settleTicks >= 3) {
                        lastNavScreen = scr;
                        lastNavOn = navOn;
                        settleTicks = 0;
                        tdeckRefreshNavGroup(scr);
                    }
                }
            }

            // Rolled up or down with trackball navigation on. On the launcher that means the
            // tile above or below (the grid is 3 across, so three steps); on an ordinary list
            // or settings page it is simply the next line.
            if (tb_nav_rows) {
                int dir = tb_nav_rows;
                tb_nav_rows = 0;
                lv_group_t *g = lv_group_get_default();
                if (g) {
                    int steps = (THIS->launcher_screen && lv_screen_active() == THIS->launcher_screen) ? 3 : 1;
                    for (int i = 0; i < steps; i++) {
                        if (dir > 0)
                            lv_group_focus_next(g);
                        else
                            lv_group_focus_prev(g);
                    }
                }
            }
            if (!tb_home_request && !tdeck_wake_request)
                return;
            tb_home_request = false;
            tdeck_wake_request = false;
            THIS->handleHomeGesture();
        },
        60, NULL);
#endif

    // 250ms, not 60. This only reads one bool set by the keyboard driver, and it ran 16 times a
    // second for the whole life of the device to notice a key combo nobody presses in a normal
    // week. A fifth of a second later is imperceptible to a human reaching for Alt+C, and it is
    // ~13 fewer wake-ups per second on a chip that has plenty else to do.
    // Poll the Alt+C calibration request (keyboard-driven, so NOT gated on the trackball). When the
    // lock pad is up, Alt+C runs touch calibration then re-shows the pad — a reliable way to fix a
    // miscalibrated screen without needing a working touch to reach Settings.
    lv_timer_create(
        [](lv_timer_t *) {
            if (!tdeck_calib_request)
                return;
            tdeck_calib_request = false;
            // Only from the lock pad (the requested entry point, and the first screen after a wake).
            if (THIS->lockpad_screen && lv_screen_active() == THIS->lockpad_screen)
                THIS->startCalibrationFromLock();
        },
        250, NULL); // was 60ms - see note above

#if HAS_SDCARD && !HAS_SD_MMC && !ARCH_PORTDUINO
    // The SD card often isn't mounted yet the instant the grid first builds — which leaves
    // user apps unscanned, uninstalls not applied, and the saved /apps/order.txt ignored
    // (falls back to default order). Once the card shows up, rebuild the grid ONCE so all of
    // that takes effect. Gives up after ~10s if no card ever appears.
    lv_timer_create(
        [](lv_timer_t *t) {
            static int tries = 0;
            if (sdCard) {
                tries = 0;
                lv_timer_delete(t);
                // Seed bundled apps HERE, now that the card is actually mounted — the earlier
                // createLauncher call runs before SD is up and silently installs nothing, which
                // left deleted (or never-installed) bundled apps missing forever.
                lua_seed_bundled();
                THIS->scanUserApps();
                THIS->rebuildAppGrid();
            } else if (++tries > 20) {
                tries = 0;
                lv_timer_delete(t);
            }
        },
        500, NULL);
#endif

    // Require the PIN at boot. A code is always in effect (default 1234 until the user sets
    // their own), so effectiveLockPin() is non-zero and the device boots locked. Reuses the
    // normal unlock path; bootHome above keeps the pad up through the config-sync window.
    if (tdeck_lock_mode() == 1) {
        // Swipe: the glance is the whole lock. No keypad at boot or ever.
        showLockGlance();
    } else if (effectiveLockPin() != 0) {
        lockState = LOCK_ENTRY;
        lockLen = 0;
        lockDigits[0] = 0;
        tdeck_hold_dark = false;
        tdeck_input_gated = false;
        showLockPad(false);
    }
}

// Discover user-added apps on the SD card: any /apps/<folder>/main.lua that isn't one
// of our built-in bundled apps. Runs once at boot. Fills userAppDirs[].
void TFTView_320x240::scanUserApps(void)
{
    userAppCount = 0;
#if HAS_SDCARD && !HAS_SD_MMC && !ARCH_PORTDUINO
    if (!sdCard)
        return;
    FsFile dir = SDFs.open("/apps", O_RDONLY);
    if (!dir || !dir.isDirectory())
        return;
    FsFile entry;
    while (userAppCount < kMaxUserApps && (entry = dir.openNextFile())) {
        char nm[24];
        entry.getName(nm, sizeof(nm));
        bool isDir = entry.isDirectory();
        entry.close();
        if (!isDir || nm[0] == '.')
            continue;
        // our bundled apps already appear via kApps (with custom icons) — skip them here
        if (!strcmp(nm, "breakout") || !strcmp(nm, "metronome") || !strcmp(nm, "hello"))
            continue;
        char lp[48];
        snprintf(lp, sizeof(lp), "/apps/%s/main.lua", nm);
        if (SDFs.exists(lp)) {
            strncpy(userAppDirs[userAppCount], nm, sizeof(userAppDirs[0]) - 1);
            userAppDirs[userAppCount][sizeof(userAppDirs[0]) - 1] = 0;
            userAppCount++;
        }
    }
    // Say so if we ran out of room. Hitting the cap used to be completely silent - the extra
    // apps just were not there, with nothing anywhere to say why - and folders come back in
    // creation order, so the app that vanishes is the one you just installed. That is the worst
    // possible one to lose quietly.
    if (userAppCount >= kMaxUserApps)
        ILOG_WARN("[DeviceUI] user app limit reached (%d) - later apps in /apps were NOT loaded", kMaxUserApps);
    dir.close();
#endif
}

void TFTView_320x240::runUserApp(int userIdx)
{
    if (userIdx < 0 || userIdx >= userAppCount)
        return;
    char path[48];
    snprintf(path, sizeof(path), "/apps/%s/main.lua", userAppDirs[userIdx]);
    lua_run_path(path);
}

// Reorder launchList to match the chosen order. The order lives in RAM (appOrder) and is
// backed by /apps/order.txt when a card is present; the file is read once, the first time
// this runs. Apps not listed (newly added) keep their default position at the end. No order
// at all => no-op, default order preserved. Best-effort convenience, never a hard failure.
//
// The RAM copy is what makes reordering work on a device with NO SD card. buildAppGrid()
// reassembles launchList from kApps + userAppDirs on every rebuild, and the rebuild happens
// immediately after every move — so when the order could only be read back from a card,
// a cardless device threw the move away the moment the grid refreshed. That is the
// "Organize apps does not work" report.
void TFTView_320x240::applyAppOrder(void)
{
#if HAS_SDCARD && !HAS_SD_MMC && !ARCH_PORTDUINO
    // First run of the session with no order in RAM yet: seed it from the card if there is one.
    if (appOrderCount == 0 && sdCard && SDFs.exists("/apps/order.txt")) {
        FsFile f = SDFs.open("/apps/order.txt", O_RDONLY);
        if (f) {
            char key[24];
            while (appOrderCount < (int)(sizeof(appOrder) / sizeof(appOrder[0])) && f.fgets(key, sizeof(key)) > 0) {
                for (char *c = key; *c; c++)
                    if (*c == '\n' || *c == '\r') {
                        *c = 0;
                        break;
                    }
                if (!key[0])
                    continue;
                strncpy(appOrder[appOrderCount], key, sizeof(appOrder[0]) - 1);
                appOrder[appOrderCount][sizeof(appOrder[0]) - 1] = 0;
                appOrderCount++;
            }
            f.close();
        }
    }
#endif
    if (appOrderCount == 0)
        return;

    LaunchDesc ordered[40];
    bool placed[40] = {false};
    int oc = 0;
    for (int k = 0; k < appOrderCount && oc < launchCount; k++)
        for (int i = 0; i < launchCount; i++)
            if (!placed[i] && !strcmp(launchList[i].name, appOrder[k])) {
                ordered[oc++] = launchList[i];
                placed[i] = true;
                break;
            }
    // Anything the saved order does not mention is NEW - an app installed since the order was
    // last written. Those go to the FRONT, not the back. Appending them was quietly hostile: with
    // twenty-odd apps a newly installed one landed on the last page, behind several swipes, so it
    // looked like it had not installed at all. (Jake hit this with the Sun app: "I didn't see it,
    // maybe on a new page I can't get to".) Putting new apps first means the thing you just
    // installed is the thing you see. Rearranging the grid saves the order, which pins it wherever
    // you actually want it.
    int newCount = 0;
    for (int i = 0; i < launchCount; i++)
        if (!placed[i])
            newCount++;
    if (newCount > 0 && oc + newCount <= (int)(sizeof(ordered) / sizeof(ordered[0]))) {
        for (int i = oc - 1; i >= 0; i--) // shift the known order back to make room
            ordered[i + newCount] = ordered[i];
        int n = 0;
        for (int i = 0; i < launchCount; i++)
            if (!placed[i])
                ordered[n++] = launchList[i];
        oc += newCount;
    } else {
        for (int i = 0; i < launchCount && oc < launchCount; i++) // no room: fall back to appending
            if (!placed[i])
                ordered[oc++] = launchList[i];
    }
    for (int i = 0; i < oc; i++)
        launchList[i] = ordered[i];
    launchCount = oc;
}

// Snapshot the current order. RAM always (so it survives the grid rebuild even with no card),
// then the card as a best-effort so it also survives a reboot.
void TFTView_320x240::saveAppOrder(void)
{
    appOrderCount = 0;
    for (int i = 0; i < launchCount && i < (int)(sizeof(appOrder) / sizeof(appOrder[0])); i++) {
        strncpy(appOrder[appOrderCount], launchList[i].name, sizeof(appOrder[0]) - 1);
        appOrder[appOrderCount][sizeof(appOrder[0]) - 1] = 0;
        appOrderCount++;
    }
#if HAS_SDCARD && !HAS_SD_MMC && !ARCH_PORTDUINO
    if (!sdCard)
        return;
    SDFs.mkdir("/apps");
    FsFile f = SDFs.open("/apps/order.txt", O_WRONLY | O_CREAT | O_TRUNC);
    if (!f)
        return;
    for (int i = 0; i < launchCount; i++) {
        f.print(launchList[i].name);
        f.print("\n");
    }
    f.sync();
    f.close();
#endif
}

// Assemble launchList (built-in apps, SD-gated, then discovered user apps), apply the
// saved order, and build the pager + tiles + page dots. Long-press any tile to arrange.
// SAFETY: built-in apps are always included, so the grid is never empty even if the SD
// card is absent or misbehaving.
void TFTView_320x240::buildAppGrid(void)
{
    const int kPagerY = 26;
    const int kPagerH = 188;
    const int kPageW = 320;
    const int kPerPage = 6; // 3 columns × 2 rows
    const int kMax = (int)(sizeof(launchList) / sizeof(launchList[0]));

    launchCount = 0;
    for (size_t i = 0; i < sizeof(kApps) / sizeof(kApps[0]) && launchCount < kMax; i++) {
#if HAS_SDCARD && !HAS_SD_MMC && !ARCH_PORTDUINO
        if (kApps[i].sdPath && sdCard && !SDFs.exists(kApps[i].sdPath))
            continue; // uninstalled SD app -> hide its tile (fail-open if card unmounted)
#endif
        LaunchDesc &d = launchList[launchCount++];
        strncpy(d.name, kApps[i].name, sizeof(d.name) - 1);
        d.name[sizeof(d.name) - 1] = 0;
        d.color = kApps[i].color;
        d.builtinIdx = (int)i;
        d.userIdx = -1;
    }
    for (int u = 0; u < userAppCount && launchCount < kMax; u++) {
        LaunchDesc &d = launchList[launchCount++];
        d.name[0] = 0;
        // A proper title if the app shipped one. The FOLDER name has to stay a short,
        // lowercase, FAT-safe id ("stars") because it's what the catalog and Get Apps
        // address the app by - but that's a filing detail, not what the tile should say.
        // Get Apps writes name.txt from the catalog at install time; anything sideloaded
        // without one just falls back to the folder name as before.
#if HAS_SDCARD && !HAS_SD_MMC && !ARCH_PORTDUINO
        if (sdCard) {
            char np[64];
            snprintf(np, sizeof(np), "/apps/%s/name.txt", userAppDirs[u]);
            FsFile nf = SDFs.open(np, O_RDONLY);
            if (nf) {
                int n = nf.read((uint8_t *)d.name, sizeof(d.name) - 1);
                nf.close();
                if (n < 0)
                    n = 0;
                d.name[n] = 0;
                for (int c = 0; c < n; c++) // first line only, and no stray CR
                    if (d.name[c] == '\n' || d.name[c] == '\r') {
                        d.name[c] = 0;
                        break;
                    }
            }
        }
#endif
        if (!d.name[0]) {
            strncpy(d.name, userAppDirs[u], sizeof(d.name) - 1);
            d.name[sizeof(d.name) - 1] = 0;
            if (d.name[0] >= 'a' && d.name[0] <= 'z')
                d.name[0] = (char)(d.name[0] - 32); // capitalize the folder name for display
        }
        d.color = 0x5ac8fa; // generic tint for user apps
        d.builtinIdx = -1;
        d.userIdx = u;
    }
    applyAppOrder();

    size_t pageCount = (launchCount + kPerPage - 1) / kPerPage;
    if (pageCount == 0)
        pageCount = 1;

    lv_obj_t *pager = lv_obj_create(launcher_screen);
    lv_obj_remove_style_all(pager);
    lv_obj_set_size(pager, kPageW, kPagerH);
    lv_obj_set_pos(pager, 0, kPagerY);
    lv_obj_set_flex_flow(pager, LV_FLEX_FLOW_ROW);
    lv_obj_set_style_pad_all(pager, 0, LV_PART_MAIN);
    lv_obj_set_style_pad_column(pager, 0, LV_PART_MAIN);
    lv_obj_set_scroll_dir(pager, LV_DIR_HOR);
    lv_obj_set_scroll_snap_x(pager, LV_SCROLL_SNAP_CENTER);
    lv_obj_add_flag(pager, LV_OBJ_FLAG_SCROLL_ONE);
    lv_obj_set_scrollbar_mode(pager, LV_SCROLLBAR_MODE_OFF);
    launcher_pager = pager;

    // tap -> launch (built-in panel/action or a user Lua app); index into launchList
    auto tile_cb = [](lv_event_t *e) {
        if (THIS->suppressTileClick) { // a long-press just opened Arrange — swallow this click
            THIS->suppressTileClick = false;
            return;
        }
        int i = (int)(intptr_t)lv_event_get_user_data(e);
        if (i < 0 || i >= THIS->launchCount)
            return;
        TFTView_320x240::LaunchDesc &d = THIS->launchList[i];
        if (d.userIdx >= 0) {
            THIS->runUserApp(d.userIdx);
            return;
        }
        const LauncherApp *app = &kApps[d.builtinIdx];
        if (app->action) {
            app->action();
            return;
        }
        if (!app->panel)
            return;
        lv_screen_load_anim(objects.main_screen, LV_SCR_LOAD_ANIM_NONE, 0, 0, false);
        // Fresh install, no LoRa region yet: Meshtastic already locked its sidebar
        // and queued the first-run setup panel (requestSetup), but the launcher was
        // covering it. Re-present setup instead of Home, or the user lands on a
        // dead-sidebar Home with no way to ever set the region (brother's install).
        if (app->panel == &objects.home_panel &&
            THIS->db.config.lora.region == meshtastic_Config_LoRaConfig_RegionCode_UNSET) {
            THIS->requestSetup();
            return;
        }
        THIS->ui_set_active(*app->button, *app->panel, *app->topPanel);
    };
    // long-press any tile -> open the Arrange screen (reorder apps). Set the suppress flag
    // AFTER openArrange() (which calls closeArrange -> clears it), so the release-click that
    // follows the long-press doesn't also launch the app underneath.
    auto tile_long_cb = [](lv_event_t *) {
        THIS->openArrange();
        THIS->suppressTileClick = true;
    };

    lv_obj_t *page = nullptr;
    for (int i = 0; i < launchCount; i++) {
        if (i % kPerPage == 0) {
            page = lv_obj_create(pager);
            lv_obj_remove_style_all(page);
            lv_obj_set_size(page, kPageW, kPagerH);
            lv_obj_clear_flag(page, LV_OBJ_FLAG_SCROLLABLE);
            lv_obj_set_flex_flow(page, LV_FLEX_FLOW_ROW_WRAP);
            lv_obj_set_flex_align(page, LV_FLEX_ALIGN_SPACE_EVENLY, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
            lv_obj_set_style_pad_row(page, 12, LV_PART_MAIN);
            lv_obj_set_style_pad_hor(page, 12, LV_PART_MAIN);
        }
        lv_obj_t *tile = lv_btn_create(page);
        lv_obj_set_size(tile, 88, 84);
        lv_obj_clear_flag(tile, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_set_style_radius(tile, 18, LV_PART_MAIN);
        // A vertical gradient tinted with the app's own colour, and a lit top edge, so the
        // tile reads as a surface with light falling on it rather than a flat grey square.
        {
            const uint32_t a = launchList[i].color;
            // Lit from BELOW: dark at the top, lighter at the bottom.
            //
            // ⚠️ Jake asked for the Apple-style bottom-left angle, and it is not available.
            // LVGL has LV_GRAD_DIR_LINEAR, but only behind LV_USE_DRAW_SW_COMPLEX_GRADIENTS,
            // which is 0 here. Turning it on in the PC renderer, with a clean rebuild and the
            // proper lv_grad_linear_init()/lv_grad_init_stops() helpers in both orders, drew
            // nothing at all - the tiles came out transparent. Recorded so nobody repeats it.
            //
            // 8%, not the 16% first tried: "maybe just less vibrant". At 8 the tile is grey
            // with a hint of the app in it; at 16 it was six coloured boxes.
            lv_obj_set_style_bg_color(tile, lv_color_hex(tintAccent(0x131316, a, 4)), LV_PART_MAIN);
            lv_obj_set_style_bg_grad_color(tile, lv_color_hex(tintAccent(0x2e2e34, a, 8)), LV_PART_MAIN);
            lv_obj_set_style_bg_grad_dir(tile, LV_GRAD_DIR_VER, LV_PART_MAIN);
            lv_obj_set_style_bg_opa(tile, LV_OPA_COVER, LV_PART_MAIN);
            lv_obj_set_style_border_side(tile, LV_BORDER_SIDE_TOP, LV_PART_MAIN);
            lv_obj_set_style_border_color(tile, lv_color_hex(0x35353a), LV_PART_MAIN);
            lv_obj_set_style_border_width(tile, 1, LV_PART_MAIN);
            lv_obj_set_style_shadow_width(tile, 10, LV_PART_MAIN);
            lv_obj_set_style_shadow_color(tile, lv_color_hex(0x000000), LV_PART_MAIN);
            lv_obj_set_style_shadow_opa(tile, 110, LV_PART_MAIN);
            lv_obj_set_style_shadow_offset_y(tile, 4, LV_PART_MAIN);
            // Pressed: brighter and pushed down a couple of pixels, so a tap on a touchscreen
            // this size gives you something back before the app has finished opening.
            lv_obj_set_style_bg_color(tile, lv_color_hex(tintAccent(0x3a3a41, a, 14)),
                                      LV_PART_MAIN | LV_STATE_PRESSED);
            lv_obj_set_style_translate_y(tile, 2, LV_PART_MAIN | LV_STATE_PRESSED);
            lv_obj_set_style_shadow_opa(tile, 40, LV_PART_MAIN | LV_STATE_PRESSED);
        }
        lv_obj_add_event_cb(tile, tile_cb, LV_EVENT_CLICKED, (void *)(intptr_t)i);
        lv_obj_add_event_cb(tile, tile_long_cb, LV_EVENT_LONG_PRESSED, NULL);

        // A user app may ship its own icon at /apps/<id>/icon.txt (delivered by Get Apps) — try
        // that first, so new apps get an icon with no firmware flash. Fall back to the built-in
        // name-based icon (and, past that, a plain coloured square) when there's no file.
        bool drewIcon = false;
        if (launchList[i].userIdx >= 0) {
            char ip[80];
            snprintf(ip, sizeof(ip), "/apps/%s/icon.txt", userAppDirs[launchList[i].userIdx]);
            drewIcon = buildTileIconFromFile(tile, ip);
        }
        if (!drewIcon)
            buildTileIcon(tile, launchList[i].name, launchList[i].color);

        lv_obj_t *lbl = lv_label_create(tile);
        lv_label_set_text(lbl, launchList[i].name);
        lv_obj_set_style_text_color(lbl, lv_color_hex(0xffffff), LV_PART_MAIN);
        lv_obj_set_style_text_font(lbl, &ui_font_montserrat_12, LV_PART_MAIN);
        lv_obj_align(lbl, LV_ALIGN_BOTTOM_MID, 0, -6);
    }

    if (pageCount > 1) {
        lv_obj_t *dots = lv_obj_create(launcher_screen);
        lv_obj_remove_style_all(dots);
        lv_obj_set_size(dots, kPageW, 14);
        lv_obj_align(dots, LV_ALIGN_BOTTOM_MID, 0, -4);
        lv_obj_set_flex_flow(dots, LV_FLEX_FLOW_ROW);
        lv_obj_set_flex_align(dots, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
        lv_obj_set_style_pad_column(dots, 6, LV_PART_MAIN);
        lv_obj_clear_flag(dots, LV_OBJ_FLAG_SCROLLABLE);
        for (size_t p = 0; p < pageCount; p++) {
            lv_obj_t *d = lv_obj_create(dots);
            lv_obj_remove_style_all(d);
            // The page you are on is a PILL; the others stay dots. Five identical dots with
            // one of them slightly lighter is a thing you have to hunt for on a 320px screen.
            lv_obj_set_size(d, p == 0 ? 16 : 6, 6);
            lv_obj_set_style_radius(d, 3, LV_PART_MAIN);
            lv_obj_set_style_bg_opa(d, LV_OPA_COVER, LV_PART_MAIN);
            lv_obj_set_style_bg_color(d, lv_color_hex(p == 0 ? 0xffffff : 0x48484a), LV_PART_MAIN);
        }
        launcher_dots = dots;
        lv_obj_add_event_cb(
            pager,
            [](lv_event_t *) {
                if (!THIS->launcher_pager || !THIS->launcher_dots)
                    return;
                int32_t sx = lv_obj_get_scroll_x(THIS->launcher_pager);
                int cur = (sx + 160) / 320;
                uint32_t n = lv_obj_get_child_count(THIS->launcher_dots);
                if (cur < 0)
                    cur = 0;
                if (cur > (int)n - 1)
                    cur = (int)n - 1;
                for (uint32_t k = 0; k < n; k++) {
                    lv_obj_t *d = lv_obj_get_child(THIS->launcher_dots, k);
                    const bool on = ((int)k == cur);
                    lv_obj_set_style_bg_color(d, lv_color_hex(on ? 0xffffff : 0x48484a), LV_PART_MAIN);
                    lv_obj_set_width(d, on ? 16 : 6); // the pill follows the page
                }
            },
            LV_EVENT_SCROLL, NULL);
    } else {
        launcher_dots = nullptr;
    }
}

// Rebuild the grid in place (after a reorder). Old tiles are destroyed first, so the
// index-based tile callbacks never dangle.
void TFTView_320x240::rebuildAppGrid(void)
{
    if (launcher_pager) {
        lv_obj_delete(launcher_pager);
        launcher_pager = nullptr;
    }
    if (launcher_dots) {
        lv_obj_delete(launcher_dots);
        launcher_dots = nullptr;
    }
    buildAppGrid();
}

void TFTView_320x240::closeArrange(void)
{
    suppressTileClick = false;
    if (arrange_overlay) {
        lv_obj_delete_async(arrange_overlay);
        arrange_overlay = nullptr;
        arrange_list = nullptr; // deleted along with the overlay
    }
}

// Re-label the arrange rows from the current order, in place. Doing this instead of
// rebuilding the overlay keeps the list exactly where the user scrolled it.
void TFTView_320x240::refreshArrangeRows(void)
{
    if (!arrange_list)
        return;
    uint32_t n = lv_obj_get_child_count(arrange_list);
    for (uint32_t i = 0; i < n && (int)i < launchCount; i++) {
        lv_obj_t *row = lv_obj_get_child(arrange_list, i);
        if (!row)
            continue;
        lv_obj_t *name = lv_obj_get_child(row, 0); // first child is the name label
        if (name)
            lv_label_set_text(name, launchList[i].name);
    }
}

// Swap two apps in the order, persist it, and re-apply live on the home screen.
void TFTView_320x240::moveAppInArrange(int idx, int delta)
{
    int j = idx + delta;
    if (idx < 0 || idx >= launchCount || j < 0 || j >= launchCount)
        return;
    LaunchDesc tmp = launchList[idx];
    launchList[idx] = launchList[j];
    launchList[j] = tmp;
    saveAppOrder();
    // Update the home grid behind the overlay, then re-label the visible rows in place.
    // (No overlay rebuild -> the scroll position is preserved.)
    lv_async_call([](void *) { THIS->rebuildAppGrid(); }, nullptr);
    refreshArrangeRows();
}

// "Arrange apps" overlay: every app in a row with ▲ / ▼ to move it. Reached by
// long-pressing any home-screen tile. Changes apply live and persist to the SD card.
void TFTView_320x240::openArrange(void)
{
    closeArrange();
    arrange_overlay = lv_obj_create(lv_layer_top());
    lv_obj_remove_style_all(arrange_overlay);
    lv_obj_set_size(arrange_overlay, 320, 240);
    lv_obj_set_style_bg_color(arrange_overlay, lv_color_hex(0x000000), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(arrange_overlay, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_clear_flag(arrange_overlay, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t *title = lv_label_create(arrange_overlay);
    lv_label_set_text(title, "Arrange apps");
    lv_obj_set_style_text_color(title, lv_color_hex(0xffffff), LV_PART_MAIN);
    lv_obj_align(title, LV_ALIGN_TOP_LEFT, 12, 10);

    lv_obj_t *doneBtn = lv_btn_create(arrange_overlay);
    lv_obj_set_size(doneBtn, 62, 28);
    lv_obj_align(doneBtn, LV_ALIGN_TOP_RIGHT, -8, 6);
    lv_obj_add_event_cb(doneBtn, [](lv_event_t *) { THIS->closeArrange(); }, LV_EVENT_CLICKED, NULL);
    lv_obj_t *dl = lv_label_create(doneBtn);
    lv_label_set_text(dl, "Done");
    lv_obj_center(dl);

    lv_obj_t *list = lv_obj_create(arrange_overlay);
    arrange_list = list; // remembered so moves can re-label rows in place (keeps scroll)
    lv_obj_remove_style_all(list);
    lv_obj_set_size(list, 314, 194);
    lv_obj_align(list, LV_ALIGN_TOP_MID, 0, 42);
    lv_obj_set_flex_flow(list, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(list, 6, LV_PART_MAIN);
    lv_obj_set_scroll_dir(list, LV_DIR_VER);

    for (int i = 0; i < launchCount; i++) {
        lv_obj_t *row = lv_obj_create(list);
        lv_obj_remove_style_all(row);
        lv_obj_set_size(row, 302, 40);
        lv_obj_set_style_bg_color(row, lv_color_hex(0x1c1c1e), LV_PART_MAIN);
        lv_obj_set_style_bg_opa(row, LV_OPA_COVER, LV_PART_MAIN);
        lv_obj_set_style_radius(row, 8, LV_PART_MAIN);
        lv_obj_clear_flag(row, LV_OBJ_FLAG_SCROLLABLE);

        lv_obj_t *name = lv_label_create(row);
        lv_label_set_text(name, launchList[i].name);
        lv_obj_set_style_text_color(name, lv_color_hex(0xffffff), LV_PART_MAIN);
        lv_obj_set_width(name, 180);
        lv_label_set_long_mode(name, LV_LABEL_LONG_DOT);
        tui_one_line(name); // LONG_DOT needs a pinned height - see TuiLabel.h
        lv_obj_align(name, LV_ALIGN_LEFT_MID, 12, 0);

        lv_obj_t *up = lv_btn_create(row);
        lv_obj_set_size(up, 44, 30);
        lv_obj_align(up, LV_ALIGN_RIGHT_MID, -54, 0);
        lv_obj_add_event_cb(
            up,
            [](lv_event_t *e) { THIS->moveAppInArrange((int)(intptr_t)lv_event_get_user_data(e), -1); },
            LV_EVENT_CLICKED, (void *)(intptr_t)i);
        lv_obj_t *ul = lv_label_create(up);
        // Plain "<" text, not LV_SYMBOL_LEFT: the custom EEZ font has no FontAwesome glyphs, so
        // the symbol rendered as a blank blue square. "<" is in the font and reads as a left arrow.
        lv_label_set_text(ul, "<"); // move earlier in the order (left on the grid)
        lv_obj_set_style_text_font(ul, &ui_font_montserrat_20, LV_PART_MAIN);
        lv_obj_center(ul);

        lv_obj_t *dn = lv_btn_create(row);
        lv_obj_set_size(dn, 44, 30);
        lv_obj_align(dn, LV_ALIGN_RIGHT_MID, -6, 0);
        lv_obj_add_event_cb(
            dn,
            [](lv_event_t *e) { THIS->moveAppInArrange((int)(intptr_t)lv_event_get_user_data(e), +1); },
            LV_EVENT_CLICKED, (void *)(intptr_t)i);
        lv_obj_t *dnl = lv_label_create(dn);
        lv_label_set_text(dnl, ">"); // move later in the order (right on the grid)
        lv_obj_set_style_text_font(dnl, &ui_font_montserrat_20, LV_PART_MAIN);
        lv_obj_center(dnl);
    }
}

/**
 * @brief The mesh "kill switch". Single source of truth: updates the radio (via the
 *        firmware bridge), the status dot, and the settings switch so they never drift.
 */
void TFTView_320x240::setMeshEnabled(bool on)
{
    meshEnabled = on;
    tdeck_set_mesh_enabled(on); // park / restart the SX1262 in the firmware

    if (mesh_status_icon)
        lv_obj_set_style_bg_color(mesh_status_icon, lv_color_hex(on ? 0x30d158 : 0x8e8e93), LV_PART_MAIN);
    if (launcher_mesh_off_label) {
        lv_label_set_text(launcher_mesh_off_label, on ? "" : "mesh off");
        if (launcher_unread_label) // keep it tucked against the unread count, whatever that reads
            lv_obj_align_to(launcher_mesh_off_label, launcher_unread_label, LV_ALIGN_OUT_RIGHT_MID, 0, 0);
    }
    if (mesh_switch) {
        if (on)
            lv_obj_add_state(mesh_switch, LV_STATE_CHECKED);
        else
            lv_obj_remove_state(mesh_switch, LV_STATE_CHECKED);
    }
}

/**
 * @brief The GPS on/off switch. On = GPS always searching (continuous)
 *        (Continuous = always looking); off = GPS powered down (saves battery).
 *        Applied live in the firmware via the control bridge — no reboot. Keeps the
 *        local config mirror in sync so the Maps "N sats / GPS off" readout stays correct.
 */
void TFTView_320x240::setGpsEnabled(bool on)
{
    gpsEnabled = on;
    if (on)
        tdeck_gps_set_interval(10); // <= the driver's always-on threshold: on means ALWAYS searching
    tdeck_gps_set_enabled(on);      // enable/disable the GPS driver in the firmware (deferred, no reboot)

    // Mirror the firmware config locally so the Maps screen and switch don't drift.
    db.config.position.gps_mode = on ? meshtastic_Config_PositionConfig_GpsMode_ENABLED
                                     : meshtastic_Config_PositionConfig_GpsMode_DISABLED;
    if (on)
        db.config.position.gps_update_interval = 10;

    if (gps_switch) {
        if (on)
            lv_obj_add_state(gps_switch, LV_STATE_CHECKED);
        else
            lv_obj_remove_state(gps_switch, LV_STATE_CHECKED);
    }
}

/**
 * @brief Refresh the launcher's top-bar battery %. Values come from updateMetrics()
 *        (own node telemetry). White normally, green when charging/plugged, red when low.
 */
void TFTView_320x240::updateLauncherBattery(void)
{
    if (!launcher_battery_label)
        return;
    if (launcherBatPct < 0) { // no telemetry yet
        lv_label_set_text(launcher_battery_label, "--");
        lv_obj_set_style_text_color(launcher_battery_label, lv_color_hex(0x8e8e93), LV_PART_MAIN);
        return;
    }
    char buf[16];
    snprintf(buf, sizeof(buf), "%d%%%s", launcherBatPct, launcherBatPlugged ? "+" : "");
    lv_label_set_text(launcher_battery_label, buf);
    uint32_t col = 0xffffff;
    if (launcherBatPlugged)
        col = 0x30d158; // charging / external power
    else if (launcherBatPct <= 15)
        col = 0xff453a; // low
    lv_obj_set_style_text_color(launcher_battery_label, lv_color_hex(col), LV_PART_MAIN);
}

/**
 * @brief Build a minimal settings screen: title, a "Mesh radio" row with an on/off
 *        switch (the kill switch), and a Back button that returns to the grid.
 */
void TFTView_320x240::createSettingsScreen(void)
{
    settings_screen = lv_obj_create(NULL);
    tui_statusbar_reserve(settings_screen); // 20px of top padding moves every child down
    lv_obj_set_style_bg_color(settings_screen, lv_color_hex(0x000000), LV_PART_MAIN);
    lv_obj_set_scroll_dir(settings_screen, LV_DIR_VER); // scrollable now that there are more rows
    lv_obj_set_scrollbar_mode(settings_screen, LV_SCROLLBAR_MODE_AUTO);

    lv_obj_t *title = lv_label_create(settings_screen);
    lv_label_set_text(title, "Settings");
    lv_obj_set_style_text_color(title, lv_color_hex(0xffffff), LV_PART_MAIN);
    lv_obj_align(title, LV_ALIGN_TOP_MID, 0, 8);

    // Back, where every other screen keeps it. There is still one at the bottom of the page -
    // handy once you have scrolled - but reaching it used to mean scrolling all 994 pixels.
    lv_obj_t *topBack = lv_btn_create(settings_screen);
    lv_obj_set_size(topBack, 62, 28);
    lv_obj_align(topBack, LV_ALIGN_TOP_LEFT, 8, 4);
    lv_obj_set_style_radius(topBack, 8, LV_PART_MAIN);
    lv_obj_set_style_bg_color(topBack, lv_color_hex(0x2c2c2e), LV_PART_MAIN);
    lv_obj_add_event_cb(
        topBack,
        [](lv_event_t *) {
            if (THIS->launcher_screen)
                lv_screen_load_anim(THIS->launcher_screen, LV_SCR_LOAD_ANIM_NONE, 0, 0, false);
        },
        LV_EVENT_CLICKED, NULL);
    lv_obj_t *topBackLbl = lv_label_create(topBack);
    lv_label_set_text(topBackLbl, "Back");
    lv_obj_set_style_text_font(topBackLbl, &ui_font_montserrat_12, LV_PART_MAIN);
    lv_obj_center(topBackLbl);

    // Section headings. Twenty-four rows with nothing between them is a wall of text; these
    // are the boundaries the list already had, just made visible.
    {
        lv_obj_t *h = lv_label_create(settings_screen);
        lv_label_set_text(h, "DISPLAY");
        lv_obj_set_style_text_color(h, lv_color_hex(0x0a84ff), LV_PART_MAIN);
        lv_obj_set_style_text_font(h, &ui_font_montserrat_12, LV_PART_MAIN);
        lv_obj_align(h, LV_ALIGN_TOP_LEFT, 16, 48);
    }
    {
        lv_obj_t *h = lv_label_create(settings_screen);
        lv_label_set_text(h, "LOCATION");
        lv_obj_set_style_text_color(h, lv_color_hex(0x0a84ff), LV_PART_MAIN);
        lv_obj_set_style_text_font(h, &ui_font_montserrat_12, LV_PART_MAIN);
        lv_obj_align(h, LV_ALIGN_TOP_LEFT, 16, 164);
    }
    {
        lv_obj_t *h = lv_label_create(settings_screen);
        lv_label_set_text(h, "SOUND");
        lv_obj_set_style_text_color(h, lv_color_hex(0x0a84ff), LV_PART_MAIN);
        lv_obj_set_style_text_font(h, &ui_font_montserrat_12, LV_PART_MAIN);
        lv_obj_align(h, LV_ALIGN_TOP_LEFT, 16, 580);
    }
    {
        lv_obj_t *h = lv_label_create(settings_screen);
        lv_label_set_text(h, "MESH");
        lv_obj_set_style_text_color(h, lv_color_hex(0x0a84ff), LV_PART_MAIN);
        lv_obj_set_style_text_font(h, &ui_font_montserrat_12, LV_PART_MAIN);
        lv_obj_align(h, LV_ALIGN_TOP_LEFT, 16, 680);
    }
    {
        lv_obj_t *h = lv_label_create(settings_screen);
        lv_label_set_text(h, "SYSTEM");
        lv_obj_set_style_text_color(h, lv_color_hex(0x0a84ff), LV_PART_MAIN);
        lv_obj_set_style_text_font(h, &ui_font_montserrat_12, LV_PART_MAIN);
        lv_obj_align(h, LV_ALIGN_TOP_LEFT, 16, 786);
    }

    // Everything about the lock lives on its own page now (Jake: "hint hint for putting
    // everything into a lockscreen page on the settings"). Four rows used to sit here
    // between the PIN and the brightness slider; they are one subject, so this is one row.
    lv_obj_t *lockLbl = lv_label_create(settings_screen);
    lv_label_set_text(lockLbl, "Lock screen");
    lv_obj_set_style_text_color(lockLbl, lv_color_hex(0xffffff), LV_PART_MAIN);
    lv_obj_align(lockLbl, LV_ALIGN_TOP_LEFT, 16, 78);

    lv_obj_t *lockBtn = lv_btn_create(settings_screen);
    lv_obj_set_size(lockBtn, 116, 30);
    lv_obj_align(lockBtn, LV_ALIGN_TOP_RIGHT, -16, 72);
    lv_obj_set_style_radius(lockBtn, 8, LV_PART_MAIN);
    lv_obj_add_event_cb(
        lockBtn, [](lv_event_t *) { lv_async_call([](void *) { THIS->openLockSettings(); }, nullptr); },
        LV_EVENT_CLICKED, NULL);
    lv_obj_t *lockBtnLbl = lv_label_create(lockBtn);
    lv_label_set_text(lockBtnLbl, "Open");
    lv_obj_center(lockBtnLbl);


    // (The old "Mesh radio" kill-switch row was removed at Jake's request — mesh just stays on.
    // setMeshEnabled/tdeck bridge remain, null-guarded on mesh_switch, if it ever comes back.)





    // "Brightness" row — live slider; persisted on release
    lv_obj_t *briLbl = lv_label_create(settings_screen);
    lv_label_set_text(briLbl, "Brightness");
    lv_obj_set_style_text_color(briLbl, lv_color_hex(0xffffff), LV_PART_MAIN);
    lv_obj_align(briLbl, LV_ALIGN_TOP_LEFT, 16, 130);

    lv_obj_t *briSlider = lv_slider_create(settings_screen);
    lv_slider_set_range(briSlider, 10, 255); // never let it slide fully dark
    lv_slider_set_value(briSlider, db.uiConfig.screen_brightness ? db.uiConfig.screen_brightness : 153, LV_ANIM_OFF);
    lv_obj_set_size(briSlider, 150, 14);
    lv_obj_align(briSlider, LV_ALIGN_TOP_RIGHT, -20, 132);
    lv_obj_add_event_cb(
        briSlider,
        [](lv_event_t *e) {
            lv_event_code_t code = lv_event_get_code(e);
            if (code != LV_EVENT_VALUE_CHANGED && code != LV_EVENT_RELEASED)
                return;
            lv_obj_t *s = (lv_obj_t *)lv_event_get_target(e);
            uint32_t v = lv_slider_get_value(s);
            THIS->setBrightness(v); // live preview while dragging
            if (code == LV_EVENT_RELEASED) {
                THIS->db.uiConfig.screen_brightness = v;
                THIS->controller->storeUIConfig(THIS->db.uiConfig); // survives reboot
            }
        },
        LV_EVENT_ALL, NULL);

    // "GPS" row — on = always searching (continuous); off = powered down
    lv_obj_t *gpsLbl = lv_label_create(settings_screen);
    lv_label_set_text(gpsLbl, "GPS");
    lv_obj_set_style_text_color(gpsLbl, lv_color_hex(0xffffff), LV_PART_MAIN);
    lv_obj_align(gpsLbl, LV_ALIGN_TOP_LEFT, 16, 194);

    gpsEnabled = tdeck_gps_get_enabled(); // reflect the firmware's current GPS state
    gps_switch = lv_switch_create(settings_screen);
    lv_obj_set_size(gps_switch, 56, 28);
    lv_obj_align(gps_switch, LV_ALIGN_TOP_RIGHT, -16, 188);
    lv_obj_set_style_bg_color(gps_switch, lv_color_hex(0x30d158), LV_PART_INDICATOR | LV_STATE_CHECKED);
    if (gpsEnabled)
        lv_obj_add_state(gps_switch, LV_STATE_CHECKED);
    lv_obj_add_event_cb(
        gps_switch,
        [](lv_event_t *e) {
            lv_obj_t *sw = (lv_obj_t *)lv_event_get_target(e);
            THIS->setGpsEnabled(lv_obj_has_state(sw, LV_STATE_CHECKED));
        },
        LV_EVENT_VALUE_CHANGED, NULL);

    // "Share location" row — Meshtastic's own per-channel position precision (primary channel).
    // Exact = 32 bits, Rough = 13 (~1.5 km area, the Meshtastic default), Off = never send.
    // On public-key channels the firmware itself clamps anything finer than ~350 m — rule kept.
    lv_obj_t *locLbl = lv_label_create(settings_screen);
    lv_label_set_text(locLbl, "Share location");
    lv_obj_set_style_text_color(locLbl, lv_color_hex(0xffffff), LV_PART_MAIN);
    lv_obj_align(locLbl, LV_ALIGN_TOP_LEFT, 16, 228);

    lv_obj_t *locBtn = lv_btn_create(settings_screen);
    lv_obj_set_size(locBtn, 112, 32);
    lv_obj_align(locBtn, LV_ALIGN_TOP_RIGHT, -16, 222);
    lv_obj_set_style_radius(locBtn, 8, LV_PART_MAIN);
    lv_obj_add_event_cb(
        locBtn, [](lv_event_t *) { THIS->cycleLocPrecision(); }, LV_EVENT_CLICKED, NULL);
    loc_precision_label = lv_label_create(locBtn);
    lv_obj_center(loc_precision_label);
    updateLocPrecisionLabel();

    lv_obj_t *gpsHint = lv_label_create(settings_screen);
    lv_obj_set_width(gpsHint, 288); // bounded + wrapped so it never runs off-screen
    lv_label_set_long_mode(gpsHint, LV_LABEL_LONG_WRAP);
    lv_obj_set_style_text_font(gpsHint, &ui_font_montserrat_12, LV_PART_MAIN);
    lv_label_set_text(gpsHint, "GPS on = always searching, even while asleep. Share location = how exactly others on the mesh see you.");
    lv_obj_set_style_text_color(gpsHint, lv_color_hex(0x8e8e93), LV_PART_MAIN);
    lv_obj_align(gpsHint, LV_ALIGN_TOP_LEFT, 16, 264);

    // ---- WiFi section ----
    lv_obj_t *wifiHdr = lv_label_create(settings_screen);
    lv_label_set_text(wifiHdr, "NETWORK");
    lv_obj_set_style_text_color(wifiHdr, lv_color_hex(0x0a84ff), LV_PART_MAIN);
    lv_obj_set_style_text_font(wifiHdr, &ui_font_montserrat_12, LV_PART_MAIN);
    lv_obj_align(wifiHdr, LV_ALIGN_TOP_LEFT, 16, 308);

    // Network name -> keyboard (button shows the saved name)
    lv_obj_t *netLbl = lv_label_create(settings_screen);
    lv_label_set_text(netLbl, "Network");
    lv_obj_set_style_text_color(netLbl, lv_color_hex(0xffffff), LV_PART_MAIN);
    lv_obj_align(netLbl, LV_ALIGN_TOP_LEFT, 16, 340);

    lv_obj_t *netBtn = lv_btn_create(settings_screen);
    lv_obj_set_size(netBtn, 150, 30);
    lv_obj_align(netBtn, LV_ALIGN_TOP_RIGHT, -16, 334);
    lv_obj_set_style_radius(netBtn, 8, LV_PART_MAIN);
    lv_obj_add_event_cb(
        netBtn, [](lv_event_t *) { THIS->wifiScanOpen(); }, LV_EVENT_CLICKED, NULL);
    wifi_net_btn_lbl = lv_label_create(netBtn);
    lv_obj_set_width(wifi_net_btn_lbl, 134);
    lv_label_set_long_mode(wifi_net_btn_lbl, LV_LABEL_LONG_DOT);
    tui_one_line(wifi_net_btn_lbl); // LONG_DOT needs a pinned height - see TuiLabel.h
    lv_obj_center(wifi_net_btn_lbl);
    updateWifiNetLabel();

    // Password -> keyboard (masked)
    lv_obj_t *pwLbl = lv_label_create(settings_screen);
    lv_label_set_text(pwLbl, "Password");
    lv_obj_set_style_text_color(pwLbl, lv_color_hex(0xffffff), LV_PART_MAIN);
    lv_obj_align(pwLbl, LV_ALIGN_TOP_LEFT, 16, 372);

    lv_obj_t *pwBtn = lv_btn_create(settings_screen);
    lv_obj_set_size(pwBtn, 96, 30);
    lv_obj_align(pwBtn, LV_ALIGN_TOP_RIGHT, -16, 366);
    lv_obj_set_style_radius(pwBtn, 8, LV_PART_MAIN);
    lv_obj_add_event_cb(
        pwBtn, [](lv_event_t *) { THIS->wifiEntryPrompt(true); }, LV_EVENT_CLICKED, NULL);
    lv_obj_t *pwBtnLbl = lv_label_create(pwBtn);
    lv_label_set_text(pwBtnLbl, "Set");
    lv_obj_center(pwBtnLbl);

    // WiFi on/off — applying writes the network config (device reboots to connect)
    lv_obj_t *wifiLbl = lv_label_create(settings_screen);
    lv_label_set_text(wifiLbl, "Turn WiFi on");
    lv_obj_set_style_text_color(wifiLbl, lv_color_hex(0xffffff), LV_PART_MAIN);
    lv_obj_align(wifiLbl, LV_ALIGN_TOP_LEFT, 16, 408);

    wifi_switch = lv_switch_create(settings_screen);
    lv_obj_set_size(wifi_switch, 56, 28);
    lv_obj_align(wifi_switch, LV_ALIGN_TOP_RIGHT, -16, 402);
    lv_obj_set_style_bg_color(wifi_switch, lv_color_hex(0x30d158), LV_PART_INDICATOR | LV_STATE_CHECKED);
    if (db.config.network.wifi_enabled)
        lv_obj_add_state(wifi_switch, LV_STATE_CHECKED);
    lv_obj_add_event_cb(
        wifi_switch,
        [](lv_event_t *e) {
            lv_obj_t *sw = (lv_obj_t *)lv_event_get_target(e);
            THIS->wifiApplyEnabled(lv_obj_has_state(sw, LV_STATE_CHECKED));
        },
        LV_EVENT_VALUE_CHANGED, NULL);

    wifi_status_label = lv_label_create(settings_screen);
    lv_obj_set_width(wifi_status_label, 288);
    lv_label_set_long_mode(wifi_status_label, LV_LABEL_LONG_DOT);
    tui_one_line(wifi_status_label); // LONG_DOT needs a pinned height - see TuiLabel.h
    lv_obj_set_style_text_color(wifi_status_label, lv_color_hex(0x8e8e93), LV_PART_MAIN);
    lv_obj_align(wifi_status_label, LV_ALIGN_TOP_LEFT, 16, 436);
    updateWifiStatus();

    lv_obj_t *wifiHint = lv_label_create(settings_screen);
    lv_obj_set_width(wifiHint, 288);
    lv_label_set_long_mode(wifiHint, LV_LABEL_LONG_WRAP);
    lv_obj_set_style_text_font(wifiHint, &ui_font_montserrat_12, LV_PART_MAIN);
    lv_label_set_text(wifiHint, "Set the name + password, then turn WiFi on.\nIt restarts the device and pauses Bluetooth.");
    lv_obj_set_style_text_color(wifiHint, lv_color_hex(0x8e8e93), LV_PART_MAIN);
    lv_obj_align(wifiHint, LV_ALIGN_TOP_LEFT, 16, 460);

    // refresh the status line every couple seconds while this screen is up
    wifi_status_timer = lv_timer_create([](lv_timer_t *) { THIS->updateWifiStatus(); }, 2000, NULL);

    // File Share (FTP) — opens the on-demand share screen (turns WiFi on just for transfers)
    lv_obj_t *shareLbl = lv_label_create(settings_screen);
    lv_label_set_text(shareLbl, "Share files (Wi-Fi)");
    lv_obj_set_style_text_color(shareLbl, lv_color_hex(0xffffff), LV_PART_MAIN);
    lv_obj_align(shareLbl, LV_ALIGN_TOP_LEFT, 16, 502);

    lv_obj_t *shareBtn = lv_btn_create(settings_screen);
    lv_obj_set_size(shareBtn, 96, 30);
    lv_obj_align(shareBtn, LV_ALIGN_TOP_RIGHT, -16, 496);
    lv_obj_set_style_radius(shareBtn, 8, LV_PART_MAIN);
    lv_obj_add_event_cb(
        shareBtn, [](lv_event_t *) { THIS->openFileShare(); }, LV_EVENT_CLICKED, NULL);
    lv_obj_t *shareBtnLbl = lv_label_create(shareBtn);
    lv_label_set_text(shareBtnLbl, "Open");
    lv_obj_center(shareBtnLbl);

    // "Screen timeout" row — how long until the screen dims to dark (then PIN to wake).
    // Cycle button; persists in uiConfig like brightness.
    lv_obj_t *toLbl = lv_label_create(settings_screen);
    lv_label_set_text(toLbl, "Screen timeout");
    lv_obj_set_style_text_color(toLbl, lv_color_hex(0xffffff), LV_PART_MAIN);
    lv_obj_align(toLbl, LV_ALIGN_TOP_LEFT, 16, 542);

    lv_obj_t *toBtn = lv_btn_create(settings_screen);
    lv_obj_set_size(toBtn, 112, 32);
    lv_obj_align(toBtn, LV_ALIGN_TOP_RIGHT, -16, 536);
    lv_obj_set_style_radius(toBtn, 8, LV_PART_MAIN);
    lv_obj_add_event_cb(
        toBtn, [](lv_event_t *) { THIS->cycleScreenTimeout(); }, LV_EVENT_CLICKED, NULL);
    timeout_btn_label = lv_label_create(toBtn);
    lv_obj_center(timeout_btn_label);
    updateTimeoutBtnLabel();

    // "Sound" row — off = mute the beeps (games, metronome, timer alarm, Lua apps).
    lv_obj_t *sndLbl = lv_label_create(settings_screen);
    lv_label_set_text(sndLbl, "Sound");
    lv_obj_set_style_text_color(sndLbl, lv_color_hex(0xffffff), LV_PART_MAIN);
    lv_obj_align(sndLbl, LV_ALIGN_TOP_LEFT, 16, 610);

    mute_switch = lv_switch_create(settings_screen);
    lv_obj_align(mute_switch, LV_ALIGN_TOP_RIGHT, -16, 604);
    if (tdeck_sound_get_enabled())
        lv_obj_add_state(mute_switch, LV_STATE_CHECKED); // switch ON = sound ON
    lv_obj_add_event_cb(
        mute_switch,
        [](lv_event_t *e) {
            lv_obj_t *sw = (lv_obj_t *)lv_event_get_target(e);
            // drives Meshtastic's own buzzer_mode: covers game/timer beeps AND message alerts
            tdeck_sound_set_enabled(lv_obj_has_state(sw, LV_STATE_CHECKED));
        },
        LV_EVENT_VALUE_CHANGED, NULL);

    lv_obj_t *sndHint = lv_label_create(settings_screen);
    lv_obj_set_width(sndHint, 288);
    lv_label_set_long_mode(sndHint, LV_LABEL_LONG_WRAP);
    lv_obj_set_style_text_font(sndHint, &ui_font_montserrat_12, LV_PART_MAIN);
    lv_label_set_text(sndHint, "Off = silence everything, including message alerts.");
    lv_obj_set_style_text_color(sndHint, lv_color_hex(0x8e8e93), LV_PART_MAIN);
    lv_obj_align(sndHint, LV_ALIGN_TOP_LEFT, 16, 638);

    // "Add channel" row — reads a Meshtastic channel link from /channel.txt on the card.
    // Typing a 150-character link on the thumb keyboard isn't realistic, and there's no
    // camera for the usual QR code, so a file on the card is the practical route.
    lv_obj_t *chLbl = lv_label_create(settings_screen);
    lv_label_set_text(chLbl, "Add channel");
    lv_obj_set_style_text_color(chLbl, lv_color_hex(0xffffff), LV_PART_MAIN);
    lv_obj_align(chLbl, LV_ALIGN_TOP_LEFT, 16, 710);

    lv_obj_t *chBtn = lv_btn_create(settings_screen);
    lv_obj_set_size(chBtn, 110, 30);
    lv_obj_align(chBtn, LV_ALIGN_TOP_RIGHT, -16, 706);
    lv_obj_set_style_radius(chBtn, 8, LV_PART_MAIN);
    lv_obj_t *chBtnLbl = lv_label_create(chBtn);
    lv_obj_set_style_text_font(chBtnLbl, &ui_font_montserrat_12, LV_PART_MAIN);
    lv_label_set_text(chBtnLbl, "Read card");
    lv_obj_center(chBtnLbl);

    channel_import_label = lv_label_create(settings_screen);
    lv_obj_set_width(channel_import_label, 288);
    lv_label_set_long_mode(channel_import_label, LV_LABEL_LONG_WRAP);
    lv_obj_set_style_text_font(channel_import_label, &ui_font_montserrat_12, LV_PART_MAIN);
    lv_label_set_text(channel_import_label, "Put the channel link in channel.txt on the card, then tap.");
    lv_obj_set_style_text_color(channel_import_label, lv_color_hex(0x8e8e93), LV_PART_MAIN);
    lv_obj_align(channel_import_label, LV_ALIGN_TOP_LEFT, 16, 740);

    lv_obj_add_event_cb(
        chBtn, [](lv_event_t *) { THIS->importChannelFromCard(); }, LV_EVENT_CLICKED, NULL);

    // "Time zone" row — makes the clock on the home screen read local time. The device gets
    // UTC from the GPS satellites; without a zone the firmware falls back to GMT, which is
    // why the clock would otherwise be hours out. Order must match kTdeckZones[].
    lv_obj_t *tzLbl = lv_label_create(settings_screen);
    lv_label_set_text(tzLbl, "Time zone");
    lv_obj_set_style_text_color(tzLbl, lv_color_hex(0xffffff), LV_PART_MAIN);
    lv_obj_align(tzLbl, LV_ALIGN_TOP_LEFT, 16, 816);

    // When no zone is set the device silently runs on GMT. Showing the list's first entry in
    // that case made it look like Pacific was already chosen while the clock was really on
    // UTC — so an unset device gets an explicit "Not set" entry at the top instead, and the
    // zone indices shift by one while it's there.
    lv_obj_t *tzDd = lv_dropdown_create(settings_screen);
    int tzCur = tdeck_tz_get();
    bool tzUnset = (tzCur < 0);
    lv_dropdown_set_options(tzDd, tzUnset ? "Not set\nPacific\nMountain\nArizona\nCentral\nEastern\nAlaska\n"
                                            "Hawaii\nUTC\nUK\nCentral Europe"
                                          : "Pacific\nMountain\nArizona\nCentral\nEastern\nAlaska\nHawaii\n"
                                            "UTC\nUK\nCentral Europe");
    lv_obj_set_width(tzDd, 150);
    lv_obj_align(tzDd, LV_ALIGN_TOP_RIGHT, -16, 810);
    lv_dropdown_set_selected(tzDd, tzUnset ? 0 : (uint32_t)tzCur);
    // Keep the open list on-screen: this row sits at the bottom of a tall scrolling screen,
    // so let it drop upward rather than off the end.
    lv_dropdown_set_dir(tzDd, LV_DIR_TOP);
    lv_obj_set_user_data(tzDd, (void *)(intptr_t)(tzUnset ? 1 : 0));
    lv_obj_add_event_cb(
        tzDd,
        [](lv_event_t *e) {
            lv_obj_t *dd = (lv_obj_t *)lv_event_get_target(e);
            int sel = (int)lv_dropdown_get_selected(dd);
            int offset = (int)(intptr_t)lv_obj_get_user_data(dd); // 1 while "Not set" is present
            if (offset && sel == 0)
                return; // "Not set" isn't a choice you can apply
            // Records intent only — the main loop applies and persists it (see TDeckTimeZone.cpp).
            tdeck_tz_set(sel - offset);
        },
        LV_EVENT_VALUE_CHANGED, NULL);

    // "24-hour clock" — sits with Time zone because it's the same subject. This drives
    // Meshtastic's OWN display setting rather than a private copy, so the phone app and the
    // device can't disagree about it. Asked for by a European user; the launcher's clock used
    // to be hard-wired to 12-hour even when the Meshtastic screens beside it showed 24.
    lv_obj_t *clkLbl = lv_label_create(settings_screen);
    lv_label_set_text(clkLbl, "24-hour clock");
    lv_obj_set_style_text_color(clkLbl, lv_color_hex(0xffffff), LV_PART_MAIN);
    lv_obj_align(clkLbl, LV_ALIGN_TOP_LEFT, 16, 852);

    lv_obj_t *clk_switch = lv_switch_create(settings_screen);
    lv_obj_set_size(clk_switch, 56, 28);
    lv_obj_align(clk_switch, LV_ALIGN_TOP_RIGHT, -16, 846);
    lv_obj_set_style_bg_color(clk_switch, lv_color_hex(0x30d158), LV_PART_INDICATOR | LV_STATE_CHECKED);
    if (!tdeck_clock_get_12h()) // the switch reads "24-hour", the setting stores "12-hour"
        lv_obj_add_state(clk_switch, LV_STATE_CHECKED);
    lv_obj_add_event_cb(
        clk_switch,
        [](lv_event_t *e) {
            lv_obj_t *sw = (lv_obj_t *)lv_event_get_target(e);
            bool want12h = !lv_obj_has_state(sw, LV_STATE_CHECKED);
            tdeck_clock_set_12h(want12h); // persist via the main-loop service
            // Also update the copy the home-screen clock actually reads, so it flips within a
            // second instead of only after a reboot re-synced the two copies (Jake's report).
            THIS->db.config.display.use_12h_clock = want12h;
        },
        LV_EVENT_VALUE_CHANGED, NULL);

    // "Keyboard light" — no software switch. The keyboard's own chip ACCEPTS the I2C brightness
    // command (it ACKs, i2c_rc=0) but doesn't actually light the backlight from that path on this
    // hardware — only its built-in Alt+B shortcut drives it (likely a keyboard-firmware quirk:
    // the PWM write from the I2C callback context doesn't take effect). Rather than ship a switch
    // that silently does nothing, point people at the shortcut that works. Software control is
    // parked for a later deep-dive (see src/TDeckKeyboardLight.cpp, left dormant).
    lv_obj_t *kbdLbl = lv_label_create(settings_screen);
    lv_label_set_text(kbdLbl, "Keyboard light");
    lv_obj_set_style_text_color(kbdLbl, lv_color_hex(0xffffff), LV_PART_MAIN);
    lv_obj_align(kbdLbl, LV_ALIGN_TOP_LEFT, 16, 890);

    lv_obj_t *kbdHint = lv_label_create(settings_screen);
    lv_obj_set_width(kbdHint, 288);
    lv_label_set_long_mode(kbdHint, LV_LABEL_LONG_WRAP);
    lv_obj_set_style_text_font(kbdHint, &ui_font_montserrat_12, LV_PART_MAIN);
    lv_label_set_text(kbdHint, "Press Alt + B to turn the keyboard backlight on or off.");
    lv_obj_set_style_text_color(kbdHint, lv_color_hex(0x8e8e93), LV_PART_MAIN);
    lv_obj_align(kbdHint, LV_ALIGN_TOP_LEFT, 16, 914);

    // ---- Trackball cursor (t-ui-firmware#1) ----------------------------------------------
    // A T-Deck Plus owner reported the trackball dead in every direction. It is not broken -
    // rolling is deliberately inert - and Jake promised them this toggle on 2026-08-31.
    // Default OFF, as promised, so nothing changes for anyone used to the current behaviour.
    //
    // It is a CURSOR rather than focus navigation, because Jake asked for "every item on the
    // screen selectable" and an LVGL focus group cannot do that: it only ever reaches widgets
    // that were added to it, which leaves out the map, the games and every Lua app. A pointer
    // reaches everything, and it also avoids the crash that killed the first attempt (see
    // tdeckRefreshNavGroup for that story).
    lv_obj_t *tbLbl = lv_label_create(settings_screen);
    lv_label_set_text(tbLbl, "Trackball cursor");
    lv_obj_set_style_text_color(tbLbl, lv_color_hex(0xffffff), LV_PART_MAIN);
    lv_obj_align(tbLbl, LV_ALIGN_TOP_LEFT, 16, 966);

    lv_obj_t *tbSw = lv_switch_create(settings_screen);
    lv_obj_align(tbSw, LV_ALIGN_TOP_RIGHT, -16, 960); // 6px above its label, like every other row
    if (tdeck_trackball_nav_enabled())
        lv_obj_add_state(tbSw, LV_STATE_CHECKED);
    lv_obj_add_event_cb(
        tbSw,
        [](lv_event_t *e) {
            lv_obj_t *sw = (lv_obj_t *)lv_event_get_target(e);
            const bool on = lv_obj_has_state(sw, LV_STATE_CHECKED);
            tdeck_trackball_nav_set_enabled(on);
            if (!on)
                tdeck_trackball_cursor_off(); // put the arrow away immediately
            THIS->updateTrackballRows();
        },
        LV_EVENT_VALUE_CHANGED, NULL);

    // Speed. A trackball in a 3D-printed case rolls very differently from a bare one - Jake's
    // is stiff, somebody else's is loose - so one hard-coded number cannot suit both.
    settings_tb_speed_row = lv_obj_create(settings_screen);
    lv_obj_remove_style_all(settings_tb_speed_row);
    lv_obj_set_size(settings_tb_speed_row, 320, 36);
    lv_obj_align(settings_tb_speed_row, LV_ALIGN_TOP_LEFT, 0, 1000);
    lv_obj_clear_flag(settings_tb_speed_row, LV_OBJ_FLAG_SCROLLABLE);
    {
        lv_obj_t *l = lv_label_create(settings_tb_speed_row);
        lv_label_set_text(l, "Cursor speed");
        lv_obj_set_style_text_color(l, lv_color_hex(0xffffff), LV_PART_MAIN);
        lv_obj_align(l, LV_ALIGN_LEFT_MID, 16, 0);
        lv_obj_t *b = lv_btn_create(settings_tb_speed_row);
        lv_obj_set_size(b, 110, 30);
        lv_obj_align(b, LV_ALIGN_RIGHT_MID, -16, 0);
        lv_obj_set_style_radius(b, 8, LV_PART_MAIN);
        lv_obj_set_style_bg_color(b, lv_color_hex(0x2c2c2e), LV_PART_MAIN);
        lv_obj_add_event_cb(
            b,
            [](lv_event_t *) {
                tdeck_trackball_set_speed((tdeck_trackball_speed() + 1) % 5);
                THIS->updateTrackballRows();
            },
            LV_EVENT_CLICKED, NULL);
        settings_tb_speed_label = lv_label_create(b);
        lv_obj_set_style_text_font(settings_tb_speed_label, &ui_font_montserrat_12, LV_PART_MAIN);
        lv_obj_center(settings_tb_speed_label);
    }

    // Style: the two options Jake asked for.
    settings_tb_style_row = lv_obj_create(settings_screen);
    lv_obj_remove_style_all(settings_tb_style_row);
    lv_obj_set_size(settings_tb_style_row, 320, 36);
    lv_obj_align(settings_tb_style_row, LV_ALIGN_TOP_LEFT, 0, 1038);
    lv_obj_clear_flag(settings_tb_style_row, LV_OBJ_FLAG_SCROLLABLE);
    {
        lv_obj_t *l = lv_label_create(settings_tb_style_row);
        lv_label_set_text(l, "Cursor style");
        lv_obj_set_style_text_color(l, lv_color_hex(0xffffff), LV_PART_MAIN);
        lv_obj_align(l, LV_ALIGN_LEFT_MID, 16, 0);
        lv_obj_t *b = lv_btn_create(settings_tb_style_row);
        lv_obj_set_size(b, 110, 30);
        lv_obj_align(b, LV_ALIGN_RIGHT_MID, -16, 0);
        lv_obj_set_style_radius(b, 8, LV_PART_MAIN);
        lv_obj_set_style_bg_color(b, lv_color_hex(0x2c2c2e), LV_PART_MAIN);
        lv_obj_add_event_cb(
            b,
            [](lv_event_t *) {
                tdeck_trackball_set_style(tdeck_trackball_style() == 0 ? 1 : 0);
                tdeck_trackball_cursor_restyle(); // visible straight away, no reboot
                THIS->updateTrackballRows();
            },
            LV_EVENT_CLICKED, NULL);
        settings_tb_style_label = lv_label_create(b);
        lv_obj_set_style_text_font(settings_tb_style_label, &ui_font_montserrat_12, LV_PART_MAIN);
        lv_obj_center(settings_tb_style_label);
    }

    // ⚠️ The honest warning Jake asked for. Holding the ball used to go Home from anywhere,
    // and it was deliberately never a setting precisely because it always worked. With the
    // cursor on it cannot: a hold has to mean "keep pressing what I am pointing at", or
    // dragging a slider and scrolling a list would be impossible. Say so here rather than
    // letting somebody discover it while trying to get out of an app.
    settings_tb_hint = lv_label_create(settings_screen);
    lv_obj_set_width(settings_tb_hint, 288);
    lv_label_set_long_mode(settings_tb_hint, LV_LABEL_LONG_WRAP);
    lv_obj_set_style_text_font(settings_tb_hint, &ui_font_montserrat_12, LV_PART_MAIN);
    lv_obj_set_style_text_color(settings_tb_hint, lv_color_hex(0x8e8e93), LV_PART_MAIN);
    lv_obj_align(settings_tb_hint, LV_ALIGN_TOP_LEFT, 16, 1076);

    updateTrackballRows();

    lv_obj_t *backBtn = lv_btn_create(settings_screen);
    lv_obj_set_size(backBtn, 90, 34);
    lv_obj_align(backBtn, LV_ALIGN_TOP_MID, 0, 1276);
    lv_obj_set_style_radius(backBtn, 10, LV_PART_MAIN);
    lv_obj_add_event_cb(
        backBtn,
        [](lv_event_t *e) {
            if (THIS->launcher_screen)
                lv_screen_load_anim(THIS->launcher_screen, LV_SCR_LOAD_ANIM_NONE, 0, 0, false);
        },
        LV_EVENT_CLICKED, NULL);
    lv_obj_t *backLbl = lv_label_create(backBtn);
    lv_label_set_text(backLbl, "Back");
    lv_obj_center(backLbl);

    // Versions, last lines on the screen. Two of them, because there are two: this launcher
    // has its own version, and underneath it sits the Meshtastic firmware that does the radio.
    // A user asked "how do I know what Meshtastic version this is?" and there was genuinely
    // nowhere to look — firmware_version is the string Meshtastic itself reports.
    lv_obj_t *verLbl = lv_label_create(settings_screen);
    lv_obj_set_style_text_font(verLbl, &ui_font_montserrat_12, LV_PART_MAIN);
    static char verBuf[72];
    snprintf(verBuf, sizeof(verBuf), "Version %s\nMeshtastic %s", TUI_VERSION, firmware_version ? firmware_version : "?");
    lv_label_set_text(verLbl, verBuf);
    lv_obj_set_style_text_align(verLbl, LV_TEXT_ALIGN_CENTER, LV_PART_MAIN);
    lv_obj_set_style_text_color(verLbl, lv_color_hex(0x8e8e93), LV_PART_MAIN);
    lv_obj_align(verLbl, LV_ALIGN_TOP_MID, 0, 1320);

    // "Send my location" - Jake, 2026-09-18: "manua share location and info button?"
    //
    // Meshtastic broadcasts your position on a timer, deliberately slow (slower still when
    // you have not moved) because every broadcast is airtime everyone else sits through.
    // That is right until somebody needs to know where you are NOW - which, hunting, is the
    // moment that matters. One tap, one broadcast, no settings changed. The line underneath
    // is the "info" half: it reports the position that actually went out.
    lv_obj_t *shareNowLbl = lv_label_create(settings_screen);
    lv_label_set_text(shareNowLbl, "Send my location");
    lv_obj_set_style_text_color(shareNowLbl, lv_color_hex(0xffffff), LV_PART_MAIN);
    lv_obj_align(shareNowLbl, LV_ALIGN_TOP_LEFT, 16, 1140);

    lv_obj_t *shareNowBtn = lv_btn_create(settings_screen);
    lv_obj_set_size(shareNowBtn, 116, 30);
    lv_obj_align(shareNowBtn, LV_ALIGN_TOP_RIGHT, -16, 1136);
    lv_obj_set_style_radius(shareNowBtn, 8, LV_PART_MAIN);
    lv_obj_set_style_bg_color(shareNowBtn, lv_color_hex(0x30d158), LV_PART_MAIN);
    lv_obj_t *shareNowBtnLbl = lv_label_create(shareNowBtn);
    lv_label_set_text(shareNowBtnLbl, "Send now");
    lv_obj_set_style_text_font(shareNowBtnLbl, &ui_font_montserrat_12, LV_PART_MAIN);
    lv_obj_center(shareNowBtnLbl);
    lv_obj_add_event_cb(
        shareNowBtn, [](lv_event_t *) { THIS->sendLocationNow(); }, LV_EVENT_CLICKED, NULL);

    share_now_hint = lv_label_create(settings_screen);
    lv_obj_set_width(share_now_hint, 288);
    lv_label_set_long_mode(share_now_hint, LV_LABEL_LONG_WRAP);
    lv_obj_set_style_text_font(share_now_hint, &ui_font_montserrat_12, LV_PART_MAIN);
    lv_label_set_text(share_now_hint, "Broadcasts where you are right now, once.");
    lv_obj_set_style_text_color(share_now_hint, lv_color_hex(0x8e8e93), LV_PART_MAIN);
    lv_obj_align(share_now_hint, LV_ALIGN_TOP_LEFT, 16, 1166);

    // "Screenshot" - Jake, 2026-09-18: "debug: screen shot thar we can both trigger. saves
    // to sd". Five seconds of countdown, so there is time to leave Settings and get to the
    // thing worth capturing: a screenshot of the Screenshot button helps nobody. The shot is
    // whatever is on the glass at the moment it fires, overlays included.
    lv_obj_t *shotLbl = lv_label_create(settings_screen);
    lv_label_set_text(shotLbl, "Screenshot");
    lv_obj_set_style_text_color(shotLbl, lv_color_hex(0xffffff), LV_PART_MAIN);
    lv_obj_align(shotLbl, LV_ALIGN_TOP_LEFT, 16, 1204);

    shot_btn = lv_btn_create(settings_screen);
    lv_obj_set_size(shot_btn, 116, 30);
    lv_obj_align(shot_btn, LV_ALIGN_TOP_RIGHT, -16, 1200);
    lv_obj_set_style_radius(shot_btn, 8, LV_PART_MAIN);
    lv_obj_set_style_bg_color(shot_btn, lv_color_hex(0x0a84ff), LV_PART_MAIN);
    shot_btn_label = lv_label_create(shot_btn);
    lv_label_set_text(shot_btn_label, "In 5 seconds");
    lv_obj_set_style_text_font(shot_btn_label, &ui_font_montserrat_12, LV_PART_MAIN);
    lv_obj_center(shot_btn_label);
    lv_obj_add_event_cb(
        shot_btn, [](lv_event_t *) { THIS->startScreenshotCountdown(); }, LV_EVENT_CLICKED, NULL);

    shot_hint_label = lv_label_create(settings_screen);
    lv_obj_set_width(shot_hint_label, 288);
    lv_label_set_long_mode(shot_hint_label, LV_LABEL_LONG_WRAP);
    lv_obj_set_style_text_font(shot_hint_label, &ui_font_montserrat_12, LV_PART_MAIN);
    lv_label_set_text(shot_hint_label, "Tap, then go to the screen you want. Saved to /shots on the card.");
    lv_obj_set_style_text_color(shot_hint_label, lv_color_hex(0x8e8e93), LV_PART_MAIN);
    lv_obj_align(shot_hint_label, LV_ALIGN_TOP_LEFT, 16, 1230);
}

/**
 * @brief Open the settings screen (lazily built on first use).
 */
// Read /channel.txt off the card and hand it to the main loop to apply. The SD read has
// to happen here (this task owns SdFat); decoding and the channel/flash writes happen in
// TDeckChannelImport.cpp, on the thread that's allowed to do them.
void TFTView_320x240::importChannelFromCard(void)
{
#if HAS_SDCARD && !HAS_SD_MMC && !ARCH_PORTDUINO
    if (!channel_import_label)
        return;
    auto say = [&](const char *msg, uint32_t colour) {
        lv_label_set_text(channel_import_label, msg);
        lv_obj_set_style_text_color(channel_import_label, lv_color_hex(colour), LV_PART_MAIN);
    };

    if (!sdCard) {
        say("No SD card.", 0xff453a);
        return;
    }
    FsFile f = SDFs.open("/channel.txt", O_RDONLY);
    if (!f) {
        say("No channel.txt on the card. Put the link in that file.", 0xff453a);
        return;
    }
    char buf[512];
    int n = (int)f.read((uint8_t *)buf, sizeof(buf) - 1);
    f.close();
    if (n <= 0) {
        say("channel.txt is empty.", 0xff453a);
        return;
    }
    buf[n] = 0;

    tdeck_channel_import_clear();
    tdeck_channel_import_submit(buf, n);
    say("Reading...", 0xffd60a);

    // The main loop picks it up within a tick or two; poll briefly for the outcome.
    if (channel_import_timer)
        lv_timer_delete(channel_import_timer);
    channel_import_timer = lv_timer_create(
        [](lv_timer_t *t) {
            static int tries = 0;
            int st = tdeck_channel_import_status();
            const char *msg = nullptr;
            uint32_t colour = 0xff453a;
            if (st == 2) {
                static char okMsg[72];
                snprintf(okMsg, sizeof(okMsg), "Added %d channel(s). Restart to finish.", tdeck_channel_import_count());
                msg = okMsg;
                colour = 0x30d158;
            } else if (st == -1) {
                msg = "That file doesn't look like a channel link.";
            } else if (st == -2) {
                msg = "The link looks damaged - copy it again.";
            } else if (st == -3) {
                msg = "Couldn't read that as a channel.";
            } else if (st == -4) {
                msg = "The link contained no channels.";
            } else if (++tries > 40) { // ~4s
                msg = "Timed out applying the channel.";
            } else {
                return; // still pending
            }
            tries = 0;
            if (THIS->channel_import_label) {
                lv_label_set_text(THIS->channel_import_label, msg);
                lv_obj_set_style_text_color(THIS->channel_import_label, lv_color_hex(colour), LV_PART_MAIN);
            }
            tdeck_channel_import_clear();
            lv_timer_delete(t);
            THIS->channel_import_timer = nullptr;
        },
        100, NULL);
#endif
}

// Keep the trackball rows telling the truth: the speed and style only mean anything when the
// cursor is on, so they hide when it is off, and the hint changes with it.
// The deepest scrollable thing under a point. A list inside a screen should scroll before
// the screen does, which is what "deepest" buys - and an object that has nothing to scroll is
// skipped, so the cursor does not get stuck against a container that simply cannot move.
static lv_obj_t *tdeckScrollableAt(lv_obj_t *parent, int x, int y)
{
    lv_obj_t *best = nullptr;
    const uint32_t n = lv_obj_get_child_count(parent);
    for (uint32_t i = 0; i < n; i++) {
        lv_obj_t *c = lv_obj_get_child(parent, i);
        if (lv_obj_has_flag(c, LV_OBJ_FLAG_HIDDEN))
            continue;
        lv_area_t a;
        lv_obj_get_coords(c, &a);
        if (x < a.x1 || x > a.x2 || y < a.y1 || y > a.y2)
            continue;
        lv_obj_t *deeper = tdeckScrollableAt(c, x, y);
        if (deeper) {
            best = deeper;
        } else if (lv_obj_has_flag(c, LV_OBJ_FLAG_SCROLLABLE) &&
                   (lv_obj_get_scroll_bottom(c) > 0 || lv_obj_get_scroll_top(c) > 0 ||
                    lv_obj_get_scroll_left(c) > 0 || lv_obj_get_scroll_right(c) > 0)) {
            best = c;
        }
    }
    return best;
}

// Rolled into an edge -> scroll whatever is under the cursor. Called from the 60ms timer.
//
// ⚠️ Driven by the ROLL, not by the cursor's position: leaving the arrow parked near an edge
// does nothing at all. Jake asked for that explicitly, and he is right - a page that creeps
// because you left the cursor somewhere is a page fighting you.
void TFTView_320x240::trackballEdgeScroll(void)
{
    int dx = 0, dy = 0;
    if (!tdeck_trackball_take_scroll(&dx, &dy))
        return;
    int cx = 0, cy = 0;
    if (!tdeck_trackball_cursor_state(&cx, &cy))
        return;

    lv_obj_t *scr = lv_screen_active();
    if (!scr)
        return;
    lv_obj_t *target = tdeckScrollableAt(scr, cx, cy);
    if (!target)
        target = scr; // Settings scrolls the screen itself
    // Negative: moving the CONTENT the other way is what brings the next part into view.
    lv_obj_scroll_by(target, -dx, -dy, LV_ANIM_OFF);
}

void TFTView_320x240::updateTrackballRows(void)
{
    const bool on = tdeck_trackball_nav_enabled();
    for (lv_obj_t *row : {settings_tb_speed_row, settings_tb_style_row}) {
        if (!row)
            continue;
        if (on)
            lv_obj_clear_flag(row, LV_OBJ_FLAG_HIDDEN);
        else
            lv_obj_add_flag(row, LV_OBJ_FLAG_HIDDEN);
    }
    if (settings_tb_speed_label) {
        switch (tdeck_trackball_speed()) {
        case 0:  lv_label_set_text(settings_tb_speed_label, "Slow"); break;
        case 1:  lv_label_set_text(settings_tb_speed_label, "Normal"); break;
        case 3:  lv_label_set_text(settings_tb_speed_label, "Faster"); break;
        case 4:  lv_label_set_text(settings_tb_speed_label, "Max"); break;
        default: lv_label_set_text(settings_tb_speed_label, "Fast"); break;
        }
    }
    if (settings_tb_style_label)
        lv_label_set_text(settings_tb_style_label, tdeck_trackball_style() == 1 ? "Solid" : "Outline");
    if (settings_tb_hint) {
        // The two rows above are hidden when the cursor is off, and this layout is absolute -
        // so without this the hint sat marooned 80px below the switch with nothing between.
        // ⚠️ Must clear the style row, which ends at 1074. This literal was 1048, written
        // before the section-spacing pass moved these rows down - so every refresh put the
        // hint straight on top of "Cursor style". That is the overlap Jake saw.
        lv_obj_align(settings_tb_hint, LV_ALIGN_TOP_LEFT, 16, on ? 1076 : 1006);
        // The hold gesture is no longer traded away: at 1.5s it cannot be confused with a
        // click, so it works with the cursor on as well. Both modes read the same.
        lv_label_set_text(settings_tb_hint,
                          on ? "Roll to move the arrow, click to press what it is on.\n"
                               "Hold the ball 1.5s for Back. Double-click for Home, or to lock "
                               "from Home."
                             : "Off: rolling does nothing and everything is chosen by touch.\n"
                               "Hold the ball 1.5s for Back. Double-click for Home, or to lock "
                               "from Home.");
    }
}

void TFTView_320x240::openSettings(void)
{
    if (!settings_screen)
        createSettingsScreen();
    lv_screen_load_anim(settings_screen, LV_SCR_LOAD_ANIM_NONE, 0, 0, false);
}

// Public trampoline so file-scope launcher tiles can open Settings.
void TFTView_320x240::openSettingsAction(void)
{
    instance()->openSettings();
}

// -------------------------------------------------------------------------------------------
// File Share (FTP over WiFi), on-demand. Opening this screen brings WiFi up (no reboot) using
// the saved network, starts an FTP server on the SD card, and shows the address + login. Closing
// it (Back or double-click-Home) stops the server and powers WiFi back down, so WiFi's RAM cost
// is only paid while you're actually transferring. Login is a fixed tdeck / 1234 for now.
// -------------------------------------------------------------------------------------------
void TFTView_320x240::openFileShare(void)
{
    if (!fileshare_screen) {
        fileshare_screen = lv_obj_create(NULL);
        tui_statusbar_reserve(fileshare_screen); // 20px of top padding moves every child down
        lv_obj_set_style_bg_color(fileshare_screen, lv_color_hex(0x000000), LV_PART_MAIN);
        lv_obj_clear_flag(fileshare_screen, LV_OBJ_FLAG_SCROLLABLE);

        lv_obj_t *title = lv_label_create(fileshare_screen);
        lv_label_set_text(title, "Share files over Wi-Fi");
        lv_obj_set_style_text_color(title, lv_color_hex(0xffffff), LV_PART_MAIN);
        lv_obj_set_style_text_font(title, &ui_font_montserrat_20, LV_PART_MAIN);
        lv_obj_align(title, LV_ALIGN_TOP_MID, 0, 12);

        fileshare_status_label = lv_label_create(fileshare_screen);
        lv_obj_set_width(fileshare_status_label, 300);
        lv_obj_set_style_text_color(fileshare_status_label, lv_color_hex(0x30d158), LV_PART_MAIN);
        lv_obj_align(fileshare_status_label, LV_ALIGN_TOP_MID, 0, 46);

        fileshare_info_label = lv_label_create(fileshare_screen);
        lv_obj_set_width(fileshare_info_label, 300);
        lv_label_set_long_mode(fileshare_info_label, LV_LABEL_LONG_WRAP);
        lv_obj_set_style_text_color(fileshare_info_label, lv_color_hex(0xffffff), LV_PART_MAIN);
        lv_obj_align(fileshare_info_label, LV_ALIGN_TOP_LEFT, 12, 84);
        lv_label_set_text(fileshare_info_label, "");

        lv_obj_t *backBtn = lv_btn_create(fileshare_screen);
        lv_obj_set_size(backBtn, 140, 40);
        lv_obj_align(backBtn, LV_ALIGN_BOTTOM_MID, 0, -16);
        lv_obj_add_event_cb(
            backBtn,
            [](lv_event_t *) {
                THIS->closeFileShare();
                if (THIS->settings_screen)
                    lv_screen_load_anim(THIS->settings_screen, LV_SCR_LOAD_ANIM_NONE, 0, 0, false);
                else if (THIS->launcher_screen)
                    lv_screen_load_anim(THIS->launcher_screen, LV_SCR_LOAD_ANIM_NONE, 0, 0, false);
            },
            LV_EVENT_CLICKED, NULL);
        lv_obj_t *bl = lv_label_create(backBtn);
        lv_label_set_text(bl, "Done");
        lv_obj_center(bl);

        // Safety net: leaving via double-click-Home also tears WiFi + FTP down.
        lv_obj_add_event_cb(
            fileshare_screen, [](lv_event_t *) { THIS->closeFileShare(); }, LV_EVENT_SCREEN_UNLOADED, NULL);
    }

    lv_label_set_text(fileshare_info_label, "");
    lv_screen_load_anim(fileshare_screen, LV_SCR_LOAD_ANIM_NONE, 0, 0, false);

    // If WiFi is already up (e.g. the user turned it on in Settings), use it as-is and DON'T tear
    // it down on exit. Otherwise bring it up on-demand from the saved network and drop it on exit.
    bool already = tdeck_wifi_connected();
    fileshare_own_wifi = !already;
    if (!already && !tdeck_wifi_connect_now(db.config.network.wifi_ssid, db.config.network.wifi_psk)) {
        lv_label_set_text(fileshare_status_label, "No Wi-Fi network saved");
        lv_label_set_text(fileshare_info_label,
                          "Set one first: Settings -> Wi-Fi -> Network + Password, then come back here.");
        return;
    }

    fileshare_ftp_up = false;
    fileshare_deadline = lv_tick_get() + 25000; // ~25s to associate before we give up
    lv_label_set_text(fileshare_status_label,
                      already ? "Wi-Fi on, starting share..." : "Turning Wi-Fi on, connecting...");

    if (!fileshare_timer) {
        // One fast timer: pump the FTP server every tick AND advance the connect state machine.
        fileshare_timer = lv_timer_create(
            [](lv_timer_t *) {
                // Keep the screen awake for the WHOLE sharing session — otherwise it idle-dims,
                // locks, and waking it jumps to Home and tears the FTP server down mid-transfer.
                lv_display_trigger_activity(NULL);
                if (THIS->fileshare_ftp_up) {
                    tdeck_ftp_service(); // keep transfers moving
                    return;
                }
                if (tdeck_wifi_connected()) {
                    tdeck_ftp_start("tdeck", "1234");
                    THIS->fileshare_ftp_up = true;
                    char ip[24] = {0};
                    tdeck_wifi_ip(ip, sizeof(ip));
                    lv_label_set_text(THIS->fileshare_status_label, "Ready! Keep this screen open.");
                    char msg[160];
                    snprintf(msg, sizeof(msg),
                             "On your computer, open:\n  ftp://%s\n\nUser:  tdeck\nPass:  1234\n\n"
                             "Drag files to/from the SD card.",
                             ip[0] ? ip : "?");
                    lv_label_set_text(THIS->fileshare_info_label, msg);
                } else if (lv_tick_get() > THIS->fileshare_deadline) {
                    lv_label_set_text(THIS->fileshare_status_label, "Couldn't connect to Wi-Fi");
                    lv_label_set_text(THIS->fileshare_info_label,
                                      "Check the network + password in Settings -> Wi-Fi, then try again.");
                    if (THIS->fileshare_own_wifi)
                        tdeck_wifi_disconnect_now();
                    if (THIS->fileshare_timer) {
                        lv_timer_delete(THIS->fileshare_timer);
                        THIS->fileshare_timer = nullptr;
                    }
                }
            },
            40, NULL);
    }
}

void TFTView_320x240::closeFileShare(void)
{
    if (fileshare_timer) {
        lv_timer_delete(fileshare_timer);
        fileshare_timer = nullptr;
    }
    tdeck_ftp_stop();
    if (fileshare_own_wifi) // only drop WiFi if WE brought it up (leave the Settings toggle alone)
        tdeck_wifi_disconnect_now();
    fileshare_ftp_up = false;
}

// "Share location" — Meshtastic's own per-channel position precision, applied to the
// primary channel with the exact same admin path the channel-mute long-press uses (no
// reboot). Exact = 32 bits, Rough = 13 (~1.5 km area, the Meshtastic default), Off = 0
// (never send position). NOTE the firmware independently clamps public-key channels to
// ~350 m (MAX_POSITION_PRECISION_PUBLIC_KEY) — "Exact" is only truly exact on a private
// channel, which is Meshtastic's privacy rule, not ours to bypass.
void TFTView_320x240::updateLocPrecisionLabel(void)
{
    if (!loc_precision_label)
        return;
    uint32_t p = db.channel[0].settings.module_settings.position_precision;
    lv_label_set_text(loc_precision_label, p == 0 ? "Off" : (p >= 24 ? "Exact" : "Rough"));
}

void TFTView_320x240::cycleLocPrecision(void)
{
    uint32_t p = db.channel[0].settings.module_settings.position_precision;
    uint32_t next = (p >= 24) ? 13 : (p == 0 ? 32 : 0); // Exact -> Rough -> Off -> Exact
    db.channel[0].settings.module_settings.position_precision = next;
    db.channel[0].settings.has_module_settings = true;
    db.channel[0].has_settings = true;
    updateChannelConfig(db.channel[0]);
    controller->sendConfig(db.channel[0], ownNode);
    updateLocPrecisionLabel();
}

// Settings "Screen timeout" cycle. 0 = never dim.
namespace
{
constexpr uint32_t kTimeoutSecs[] = {15, 30, 60, 120, 300, 0};
constexpr const char *kTimeoutNames[] = {"15 sec", "30 sec", "1 min", "2 min", "5 min", "Never"};
constexpr int kTimeoutCount = sizeof(kTimeoutSecs) / sizeof(kTimeoutSecs[0]);

int timeoutIndexForSecs(uint32_t secs)
{
    for (int i = 0; i < kTimeoutCount; i++) {
        if (kTimeoutSecs[i] == secs)
            return i;
    }
    return 1; // unknown stored value -> treat as the 30s default
}
} // namespace

void TFTView_320x240::updateTimeoutBtnLabel(void)
{
    if (!timeout_btn_label)
        return;
    lv_label_set_text(timeout_btn_label, kTimeoutNames[timeoutIndexForSecs(db.uiConfig.screen_timeout)]);
}

void TFTView_320x240::cycleScreenTimeout(void)
{
    int idx = timeoutIndexForSecs(db.uiConfig.screen_timeout);
    idx = (idx + 1) % kTimeoutCount;
    db.uiConfig.screen_timeout = kTimeoutSecs[idx];
    setTimeout(kTimeoutSecs[idx]);          // live apply (display driver + MUI settings label)
    controller->storeUIConfig(db.uiConfig); // survives reboot
    updateTimeoutBtnLabel();
}

// -----------------------------------------------------------------------------
// Settings: WiFi. The network name + password are typed on-device (so the
// password never leaves the T-Deck). Turning WiFi on writes Meshtastic's network
// config and applies it — the firmware reboots to connect, and because WiFi and
// Bluetooth share the radio, enabling WiFi disables BT pairing (mesh is separate
// and unaffected). Live status comes from the TDeckWifi firmware bridge.
// -----------------------------------------------------------------------------
void TFTView_320x240::updateWifiNetLabel(void)
{
    if (!wifi_net_btn_lbl)
        return;
    const char *ssid = db.config.network.wifi_ssid;
    lv_label_set_text(wifi_net_btn_lbl, (ssid && ssid[0]) ? ssid : "Set name");
}

void TFTView_320x240::updateWifiStatus(void)
{
    if (!wifi_status_label)
        return;
    if (settings_screen && lv_screen_active() != settings_screen) // only while the screen is up
        return;
    char buf[80];
    int st = tdeck_wifi_state();
    if (!db.config.network.wifi_enabled || st == 0) {
        snprintf(buf, sizeof(buf), "Status: off");
    } else if (st == 2) {
        char ip[24] = {};
        tdeck_wifi_ip(ip, sizeof(ip));
        snprintf(buf, sizeof(buf), "Connected   %s", ip);
    } else {
        snprintf(buf, sizeof(buf), "Connecting to %s ...", db.config.network.wifi_ssid);
    }
    lv_label_set_text(wifi_status_label, buf);
    lv_obj_set_style_text_color(wifi_status_label, lv_color_hex(st == 2 ? 0x30d158 : 0x8e8e93), LV_PART_MAIN);
}

void TFTView_320x240::wifiApplyEnabled(bool enable)
{
    meshtastic_Config_NetworkConfig &net = db.config.network;
    if (enable && !net.wifi_ssid[0]) { // nothing to connect to — bounce the switch back
        messageAlert(_("Set a network name first"), true);
        if (wifi_switch)
            lv_obj_remove_state(wifi_switch, LV_STATE_CHECKED);
        return;
    }
    net.wifi_enabled = enable;

    // Applying network config restarts the device. That's normal Meshtastic behaviour, but
    // with no warning it looks exactly like a crash — Jake's brother thought the firmware
    // had died. Say what's about to happen, leave it on screen long enough to read, THEN
    // apply. The delay is the point: without it the reboot eats the message.
    if (wifi_status_label) {
        lv_label_set_text(wifi_status_label, enable ? "Restarting to turn Wi-Fi on. This is normal."
                                                    : "Restarting to turn Wi-Fi off. This is normal.");
        lv_obj_set_style_text_color(wifi_status_label, lv_color_hex(0xffd60a), LV_PART_MAIN);
    }
    messageAlert(enable ? _("Turning Wi-Fi on...\nThe device restarts - this is normal.")
                        : _("Turning Wi-Fi off...\nThe device restarts - this is normal."),
                 true);
    lv_refr_now(NULL); // make sure it's actually on screen before we hand over

    lv_timer_t *t = lv_timer_create(
        [](lv_timer_t *) {
            THIS->controller->sendConfig(meshtastic_Config_NetworkConfig{THIS->db.config.network});
        },
        1800, NULL);
    lv_timer_set_repeat_count(t, 1);
}

void TFTView_320x240::closeWifiEntry(void)
{
    if (wifi_entry_guard) { // stop the focus guard before the textarea it points at is gone
        lv_timer_delete(wifi_entry_guard);
        wifi_entry_guard = nullptr;
    }
    if (wifi_ovl) {
        lv_obj_delete_async(wifi_ovl);
        wifi_ovl = nullptr;
        wifi_ta = nullptr;
    }
}

// Save the typed value and close. Shared by the Enter key and the OK button.
void TFTView_320x240::wifiEntryCommit(void)
{
    if (!wifi_ta)
        return;
    const char *txt = lv_textarea_get_text(wifi_ta);
    if (wifi_entry_psk) {
        strncpy(db.config.network.wifi_psk, txt, sizeof(db.config.network.wifi_psk) - 1);
        db.config.network.wifi_psk[sizeof(db.config.network.wifi_psk) - 1] = 0;
    } else {
        strncpy(db.config.network.wifi_ssid, txt, sizeof(db.config.network.wifi_ssid) - 1);
        db.config.network.wifi_ssid[sizeof(db.config.network.wifi_ssid) - 1] = 0;
        updateWifiNetLabel();
    }
    closeWifiEntry();
}

// Type the network name (psk=false) or password (psk=true) on the T-Deck's PHYSICAL
// keyboard — no on-screen keyboard. The textarea joins LVGL's default input group
// (the same way the mesh chat input is typed into), with a guard that re-grabs focus
// if the trackball nudges it. Enter or the OK button confirms.
void TFTView_320x240::wifiEntryPrompt(bool psk)
{
    wifi_entry_psk = psk;

    wifi_ovl = lv_obj_create(lv_layer_top());
    lv_obj_remove_style_all(wifi_ovl);
    lv_obj_set_size(wifi_ovl, 320, 240);
    lv_obj_set_style_bg_color(wifi_ovl, lv_color_hex(0x000000), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(wifi_ovl, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_clear_flag(wifi_ovl, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t *title = lv_label_create(wifi_ovl);
    lv_label_set_text(title, psk ? "WiFi password" : "WiFi network name");
    lv_obj_set_style_text_color(title, lv_color_hex(0xffffff), LV_PART_MAIN);
    lv_obj_align(title, LV_ALIGN_TOP_LEFT, 14, 18);

    lv_obj_t *hint = lv_label_create(wifi_ovl);
    lv_label_set_text(hint, "Type on the keyboard, then Enter or OK");
    lv_obj_set_style_text_color(hint, lv_color_hex(0x8e8e93), LV_PART_MAIN);
    lv_obj_align(hint, LV_ALIGN_TOP_LEFT, 14, 44);

    wifi_ta = lv_textarea_create(wifi_ovl);
    lv_textarea_set_one_line(wifi_ta, true);
    lv_textarea_set_password_mode(wifi_ta, psk);
    lv_textarea_set_max_length(wifi_ta, psk ? sizeof(db.config.network.wifi_psk) - 1
                                            : sizeof(db.config.network.wifi_ssid) - 1);
    lv_textarea_set_text(wifi_ta, psk ? db.config.network.wifi_psk : db.config.network.wifi_ssid);
    lv_obj_set_width(wifi_ta, 292);
    lv_obj_align(wifi_ta, LV_ALIGN_TOP_MID, 0, 74);
    lv_obj_add_event_cb(wifi_ta, [](lv_event_t *) { THIS->wifiEntryCommit(); }, LV_EVENT_READY, NULL);

    // "Show password" (t-ui#12). Typing a long Wi-Fi key blind is bad enough; the same report
    // also said "the text is out of the screen", because a one-line box shows only as much as
    // fits and a long key runs off the end with no way to see what you typed. Both complaints
    // are really the same trip, so one control fixes both: ticking this unmasks the text AND
    // drops the one-line restriction, so the whole key wraps into view at once. Untick and it
    // goes back to a masked single line. Only offered for the password - the network name is
    // never masked, so it would do nothing there.
    if (psk) {
        lv_obj_t *showCb = lv_checkbox_create(wifi_ovl);
        lv_checkbox_set_text(showCb, "Show password");
        lv_obj_set_style_text_color(showCb, lv_color_hex(0xffffff), LV_PART_MAIN);
        lv_obj_align(showCb, LV_ALIGN_TOP_LEFT, 14, 116);
        lv_obj_add_event_cb(
            showCb,
            [](lv_event_t *e) {
                lv_obj_t *cb = (lv_obj_t *)lv_event_get_target(e);
                bool show = lv_obj_has_state(cb, LV_STATE_CHECKED);
                if (!THIS->wifi_ta)
                    return;
                lv_textarea_set_password_mode(THIS->wifi_ta, !show);
                // Wrapped while visible so the end of a long key is reachable; back to a
                // single line when masked, which is what the dots are sized for.
                lv_textarea_set_one_line(THIS->wifi_ta, !show);
                lv_obj_set_width(THIS->wifi_ta, 292);
                lv_obj_set_height(THIS->wifi_ta, show ? 76 : LV_SIZE_CONTENT);
                lv_obj_align(THIS->wifi_ta, LV_ALIGN_TOP_MID, 0, 74);
                // Keep typing where the user left off - changing the mode moves focus.
                lv_group_t *g = lv_group_get_default();
                if (g)
                    lv_group_focus_obj(THIS->wifi_ta);
            },
            LV_EVENT_VALUE_CHANGED, NULL);
    }

    if (lv_group_get_default()) {
        lv_group_add_obj(lv_group_get_default(), wifi_ta);
        lv_group_focus_obj(wifi_ta);
    }
    wifi_entry_guard = lv_timer_create(
        [](lv_timer_t *) {
            lv_group_t *g = lv_group_get_default();
            if (g && THIS->wifi_ta && lv_group_get_focused(g) != THIS->wifi_ta)
                lv_group_focus_obj(THIS->wifi_ta);
        },
        400, NULL);

    lv_obj_t *okBtn = lv_btn_create(wifi_ovl);
    lv_obj_set_size(okBtn, 96, 38);
    lv_obj_align(okBtn, LV_ALIGN_BOTTOM_RIGHT, -16, -26);
    lv_obj_set_style_radius(okBtn, 8, LV_PART_MAIN);
    lv_obj_set_style_bg_color(okBtn, lv_color_hex(0x0a84ff), LV_PART_MAIN);
    lv_obj_add_event_cb(okBtn, [](lv_event_t *) { THIS->wifiEntryCommit(); }, LV_EVENT_CLICKED, NULL);
    lv_obj_t *okl = lv_label_create(okBtn);
    lv_label_set_text(okl, "OK");
    lv_obj_center(okl);

    lv_obj_t *cxBtn = lv_btn_create(wifi_ovl);
    lv_obj_set_size(cxBtn, 96, 38);
    lv_obj_align(cxBtn, LV_ALIGN_BOTTOM_LEFT, 16, -26);
    lv_obj_set_style_radius(cxBtn, 8, LV_PART_MAIN);
    lv_obj_set_style_bg_color(cxBtn, lv_color_hex(0x3a3a3c), LV_PART_MAIN);
    lv_obj_add_event_cb(cxBtn, [](lv_event_t *) { THIS->closeWifiEntry(); }, LV_EVENT_CLICKED, NULL);
    lv_obj_t *cxl = lv_label_create(cxBtn);
    lv_label_set_text(cxl, "Cancel");
    lv_obj_center(cxl);
}

void TFTView_320x240::wifiScanClose(void)
{
    if (wifi_scan_timer) {
        lv_timer_delete(wifi_scan_timer);
        wifi_scan_timer = nullptr;
    }
    tdeck_wifi_scan_free();
    if (wifi_scan_ovl) {
        lv_obj_delete_async(wifi_scan_ovl);
        wifi_scan_ovl = nullptr;
        wifi_scan_list = nullptr;
        wifi_scan_status = nullptr;
    }
}

// Tap "Network" -> scan for nearby WiFi and show them to pick from. Falls back to
// typing (also the way to join a hidden network) via the "Type it in" button.
void TFTView_320x240::wifiScanOpen(void)
{
    wifi_scan_ovl = lv_obj_create(lv_layer_top());
    lv_obj_remove_style_all(wifi_scan_ovl);
    lv_obj_set_size(wifi_scan_ovl, 320, 240);
    lv_obj_set_style_bg_color(wifi_scan_ovl, lv_color_hex(0x000000), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(wifi_scan_ovl, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_clear_flag(wifi_scan_ovl, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t *title = lv_label_create(wifi_scan_ovl);
    lv_label_set_text(title, "Choose WiFi network");
    lv_obj_set_style_text_color(title, lv_color_hex(0xffffff), LV_PART_MAIN);
    lv_obj_align(title, LV_ALIGN_TOP_LEFT, 12, 10);

    wifi_scan_status = lv_label_create(wifi_scan_ovl);
    lv_label_set_text(wifi_scan_status, "Scanning...");
    lv_obj_set_style_text_color(wifi_scan_status, lv_color_hex(0x8e8e93), LV_PART_MAIN);
    lv_obj_align(wifi_scan_status, LV_ALIGN_TOP_LEFT, 12, 34);

    wifi_scan_list = lv_list_create(wifi_scan_ovl);
    lv_obj_set_size(wifi_scan_list, 300, 148);
    lv_obj_align(wifi_scan_list, LV_ALIGN_TOP_MID, 0, 54);
    lv_obj_set_style_bg_color(wifi_scan_list, lv_color_hex(0x0d0d0f), LV_PART_MAIN);
    lv_obj_set_style_border_width(wifi_scan_list, 0, LV_PART_MAIN);

    // Type it in (fallback + the only way to join a hidden network)
    lv_obj_t *manualBtn = lv_btn_create(wifi_scan_ovl);
    lv_obj_set_size(manualBtn, 130, 30);
    lv_obj_align(manualBtn, LV_ALIGN_BOTTOM_LEFT, 8, -6);
    lv_obj_set_style_radius(manualBtn, 8, LV_PART_MAIN);
    lv_obj_add_event_cb(
        manualBtn,
        [](lv_event_t *) {
            THIS->wifiScanClose();
            lv_async_call([](void *) { THIS->wifiEntryPrompt(false); }, nullptr);
        },
        LV_EVENT_CLICKED, NULL);
    lv_obj_t *mlbl = lv_label_create(manualBtn);
    lv_label_set_text(mlbl, "Type it in");
    lv_obj_center(mlbl);

    lv_obj_t *cancelBtn = lv_btn_create(wifi_scan_ovl);
    lv_obj_set_size(cancelBtn, 100, 30);
    lv_obj_align(cancelBtn, LV_ALIGN_BOTTOM_RIGHT, -8, -6);
    lv_obj_set_style_radius(cancelBtn, 8, LV_PART_MAIN);
    lv_obj_set_style_bg_color(cancelBtn, lv_color_hex(0x3a3a3c), LV_PART_MAIN);
    lv_obj_add_event_cb(
        cancelBtn, [](lv_event_t *) { THIS->wifiScanClose(); }, LV_EVENT_CLICKED, NULL);
    lv_obj_t *clbl = lv_label_create(cancelBtn);
    lv_label_set_text(clbl, "Cancel");
    lv_obj_center(clbl);

    tdeck_wifi_scan_start();
    wifi_scan_timer = lv_timer_create([](lv_timer_t *) { THIS->wifiScanPoll(); }, 700, NULL);
}

void TFTView_320x240::wifiScanPoll(void)
{
    int r = tdeck_wifi_scan_done();
    if (r == -1) // still scanning
        return;
    if (wifi_scan_timer) { // finished or failed — stop polling
        lv_timer_delete(wifi_scan_timer);
        wifi_scan_timer = nullptr;
    }
    if (r <= 0) {
        if (wifi_scan_status)
            lv_label_set_text(wifi_scan_status,
                              r == 0 ? "None found. Tap \"Type it in\"." : "Couldn't scan. Tap \"Type it in\".");
        return;
    }

    int shown = 0;
    for (int i = 0; i < r && shown < 16; i++) {
        char ssid[33] = {};
        int rssi = 0, secure = 0;
        tdeck_wifi_scan_get(i, ssid, sizeof(ssid), &rssi, &secure);
        if (!ssid[0])
            continue;
        bool dup = false; // mesh APs advertise the same SSID many times
        for (int k = 0; k < shown; k++)
            if (strcmp(wifi_scan_ssids[k], ssid) == 0) {
                dup = true;
                break;
            }
        if (dup)
            continue;
        snprintf(wifi_scan_ssids[shown], sizeof(wifi_scan_ssids[0]), "%s", ssid);

        lv_obj_t *btn = lv_list_add_button(wifi_scan_list, LV_SYMBOL_WIFI, wifi_scan_ssids[shown]);
        lv_obj_set_style_bg_color(btn, lv_color_hex(0x0d0d0f), LV_PART_MAIN);
        lv_obj_set_style_text_color(btn, lv_color_hex(0xffffff), LV_PART_MAIN);
        lv_obj_add_event_cb(
            btn,
            [](lv_event_t *e) {
                int idx = (int)(intptr_t)lv_event_get_user_data(e);
                strncpy(THIS->db.config.network.wifi_ssid, THIS->wifi_scan_ssids[idx],
                        sizeof(THIS->db.config.network.wifi_ssid) - 1);
                THIS->db.config.network.wifi_ssid[sizeof(THIS->db.config.network.wifi_ssid) - 1] = 0;
                THIS->updateWifiNetLabel();
                THIS->wifiScanClose();
            },
            LV_EVENT_CLICKED, (void *)(intptr_t)shown);
        shown++;
    }
    if (wifi_scan_status)
        lv_label_set_text(wifi_scan_status, shown ? "Tap your network:" : "None found. Tap \"Type it in\".");
}

// -----------------------------------------------------------------------------
// Files app — browse SD card + T-Deck internal memory, with copy & paste.
//
// SD access uses the same SdFat instance (SDFs) the map-tile loader reads from,
// on the UI task, so no new cross-thread hardware access is introduced. Internal
// flash is the same LittleFS the firmware stores its data on. Listing is HARD
// CAPPED at kFilesMaxEntries per directory: the card holds ~600k map tiles and
// enumerating a huge directory to the end would stall the UI. openNextFile()
// walks entries one at a time, so stopping early is cheap and safe.
// -----------------------------------------------------------------------------
void TFTView_320x240::openFilesAction(void)
{
    instance()->openFiles();
}

// -----------------------------------------------------------------------------
// Flashlight app — full-white screen at max backlight. Tap anywhere (or the usual
// double-click Home) to exit; brightness is restored on the way out. A slow timer
// keeps LVGL's inactivity clock reset so the screen never idle-dims while it's up.
// -----------------------------------------------------------------------------
void TFTView_320x240::openFlashlightAction(void)
{
    instance()->openFlashlight();
}

// -----------------------------------------------------------------------------
// Maps app — our OWN standalone map screen, fully separate from Meshtastic's map.
// Same SD-card x/y/z tiles (via a second MapPanel instance on our own screen), but
// its own top bar (Back / zoom / Me / Pins) and the pin features live only here.
// Swipe scrolls, long-press drops a pin, double-click Home exits like any app.
//
// Shared-state cautions (both maps coexist in one firmware):
//  - The SD tile service ctor registers a static LVGL fs driver -> sharedTileService()
//    guarantees exactly one instance, used by both this map and the mesh map.
//  - MapTileSettings (zoom/prefix/style) is global, and MapPanel::redraw() keeps
//    function-local statics. Each map therefore re-syncs with setZoom() + a full
//    tile rebuild when it comes back on screen (see meshMapStale / openMaps()).
// -----------------------------------------------------------------------------
void TFTView_320x240::openMapsAction(void)
{
    instance()->openMaps();
}

ITileService *TFTView_320x240::sharedTileService(void)
{
#if LV_USE_FS_ARDUINO_SD
    return nullptr;
#elif defined(HAS_SD_MMC)
    static ITileService *svc = new SDCardService();
    return svc;
#elif defined(HAS_SDCARD)
    static ITileService *svc = new SdFatService();
    return svc;
#elif defined(ARCH_PORTDUINO)
    static ITileService *svc = new SDCardService();
    return svc;
#else
    static ITileService *svc = new URLService();
    return svc;
#endif
}

// Same style/prefix detection the mesh map does in loadMap(), minus its dropdown UI,
// so the Maps app finds the tiles even if the mesh map was never opened this boot.
// Restore the map style the user last chose. Two traps this has to avoid:
//
//  1. The saved style arrives with the radio's UI config, which syncs several seconds AFTER
//     boot. Opening Maps before that lands used to read an EMPTY style, fail the lookup, fall
//     back to whichever folder sorts first alphabetically (e.g. "osm" beating "usgs"), and
//     then latch mapsStyleInited so it never corrected itself. Now: if the config hasn't
//     arrived yet we apply a provisional style but DON'T latch, so the next open gets it right.
//  2. A style is three things - the folder, its image format (.format) and its tile server
//     (.url). This used to restore only the folder, leaving format/server at defaults, so the
//     "right" map could still draw wrong. Routing through mapsApplyStyle restores all three.
void TFTView_320x240::mapsInitTileStyle(void)
{
    if (mapsStyleInited || !sdCard)
        return;
    std::set<std::string> mapStyles = sdCard->loadMapStyles(MapTileSettings::getPrefix());
    if (mapStyles.find("/map") != mapStyles.end()) {
        MapTileSettings::setPrefix("/map");
        MapTileSettings::setTileStyle("");
        mapsStyleInited = true;
        return;
    }
    if (mapStyles.empty())
        return; // no card / no styles yet - try again next time Maps opens

    // The prefix has to be right BEFORE mapsApplyStyle reads .format and .url from the card.
    MapTileSettings::setPrefix("/maps");

    const char *saved = db.uiConfig.map_data.style;
    bool haveSaved = (saved[0] != 0);
    bool savedOnCard = haveSaved && (mapStyles.find(saved) != mapStyles.end());

    // persist=false throughout: restoring a preference must never overwrite it. Otherwise a
    // fallback pick would quietly become the new saved choice.
    mapsApplyStyle(savedOnCard ? saved : mapStyles.begin()->c_str(), false);

    // Only consider this settled once we've actually honoured a saved choice. If the config
    // hasn't synced yet (no saved style at all), leave the door open to correct ourselves.
    mapsStyleInited = savedOnCard || haveSaved;
}

extern "C" void tdeck_url_tiles_hangup(bool onlyIfIdle); // URLService.cpp - hang up the tile server
extern "C" void tdeck_chess_release(void); // TDeckChess.cpp - no-op while it is thinking

void TFTView_320x240::openMaps(void)
{
    // Chess keeps its 1.25MB of tables for 5 seconds after you leave it; Maps wants ~2.4MB of the
    // same PSRAM for its decode arena and tile cache. Opened back to back, the two left 130KB for
    // everything else (stress test, 2026-09-29). Nothing needs chess's tables while Maps is up.
    tdeck_chess_release();
    if (!maps_screen) {
        maps_screen = lv_obj_create(NULL);
        lv_obj_set_style_bg_color(maps_screen, lv_color_hex(0x000000), LV_PART_MAIN);
        lv_obj_clear_flag(maps_screen, LV_OBJ_FLAG_SCROLLABLE);

        // tile canvas below the top bar; children outside its area are clipped
        maps_map_container = lv_obj_create(maps_screen);
        lv_obj_remove_style_all(maps_map_container);
        lv_obj_set_pos(maps_map_container, 0, 32);
        lv_obj_set_size(maps_map_container, 320, 208);
        lv_obj_set_style_bg_color(maps_map_container, lv_color_hex(0x111114), LV_PART_MAIN);
        lv_obj_set_style_bg_opa(maps_map_container, LV_OPA_COVER, LV_PART_MAIN);
        lv_obj_clear_flag(maps_map_container, LV_OBJ_FLAG_SCROLLABLE);

        // hold anywhere on the map to drop a pin at that geographic spot
        lv_obj_add_flag(maps_map_container, LV_OBJ_FLAG_CLICKABLE);

        // Marker layer: same geometry as the tile container, sits on top of it, holds every pin,
        // node ring, name tag and the "you are here" dot. It exists purely so that markers and
        // tiles never fight over z-order - tiles are created and destroyed constantly as you pan,
        // and they always land at the end of their parent's child list. It is created here, right
        // after the container and before the top bar, so the bar and the cog stay above it.
        // Not clickable and holding nothing clickable, so presses fall straight through to the
        // container underneath and panning still works.
        maps_marker_layer = lv_obj_create(maps_screen);
        lv_obj_remove_style_all(maps_marker_layer);
        lv_obj_set_pos(maps_marker_layer, 0, 32);
        lv_obj_set_size(maps_marker_layer, 320, 208);
        lv_obj_set_style_bg_opa(maps_marker_layer, LV_OPA_TRANSP, LV_PART_MAIN);
        lv_obj_clear_flag(maps_marker_layer, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_clear_flag(maps_marker_layer, LV_OBJ_FLAG_CLICKABLE);

        // Map attribution. TopPlusOpen is BKG open data under dl-de/by-2-0, which requires
        // credit wherever the tiles are displayed - so it belongs here on the device, not
        // only on the website. Kept small and out of the way, but always visible.
        maps_credit_label = lv_label_create(maps_screen);
        lv_obj_set_style_text_font(maps_credit_label, &ui_font_montserrat_12, LV_PART_MAIN);
        // White, not grey: this sits on top of map tiles that can be any colour at all,
        // and grey-on-terrain was hard to read. The dark translucent backing behind it is
        // what keeps it legible, so the text itself should be at full contrast.
        lv_obj_set_style_text_color(maps_credit_label, lv_color_hex(0xffffff), LV_PART_MAIN);
        lv_obj_set_style_bg_color(maps_credit_label, lv_color_hex(0x000000), LV_PART_MAIN);
        lv_obj_set_style_bg_opa(maps_credit_label, LV_OPA_50, LV_PART_MAIN);
        lv_obj_set_style_pad_all(maps_credit_label, 2, LV_PART_MAIN);
        lv_label_set_text(maps_credit_label, "");
        lv_obj_align(maps_credit_label, LV_ALIGN_BOTTOM_LEFT, 2, -1);
        lv_obj_clear_flag(maps_credit_label, LV_OBJ_FLAG_CLICKABLE);

        // Shown while a pin-drop hold is in progress, so three seconds of nothing doesn't
        // read as the device ignoring you.
        maps_hold_label = lv_label_create(maps_screen);
        lv_obj_set_style_text_font(maps_hold_label, &ui_font_montserrat_12, LV_PART_MAIN);
        lv_obj_set_style_bg_color(maps_hold_label, lv_color_hex(0x000000), LV_PART_MAIN);
        lv_obj_set_style_bg_opa(maps_hold_label, LV_OPA_70, LV_PART_MAIN);
        lv_obj_set_style_pad_all(maps_hold_label, 5, LV_PART_MAIN);
        lv_obj_set_style_radius(maps_hold_label, 6, LV_PART_MAIN);
        lv_label_set_text(maps_hold_label, "keep holding to drop a pin");
        lv_obj_set_style_text_color(maps_hold_label, lv_color_hex(0xffd60a), LV_PART_MAIN);
        // Just under the top bar: the bottom edge now has the zoom readout, the magnifier and the
        // cog along it, and this is wide enough to run into all three.
        lv_obj_align(maps_hold_label, LV_ALIGN_TOP_MID, 0, 38);
        lv_obj_add_flag(maps_hold_label, LV_OBJ_FLAG_HIDDEN);
        lv_obj_clear_flag(maps_hold_label, LV_OBJ_FLAG_CLICKABLE);

        // Placing a pin: tap the map after choosing "Add pin" in the Pins list.
        // The previous version needed a 3-second hold, which is genuinely hard to tell
        // apart from starting a pan - so it fired when you were panning, or never fired
        // at all. Note this hangs off the map CONTAINER, not the screen: presses land on
        // the object under the finger and LVGL doesn't pass them up to the parent.
        lv_obj_add_event_cb(
            maps_map_container,
            [](lv_event_t *) {
                if ((!THIS->mapsAwaitPinTap && !THIS->measureStep) || !THIS->userMap)
                    return;
                // A pan ends in a click too, so ignore one that travelled - otherwise
                // dragging the map while armed would drop a pin wherever you let go.
                if (THIS->mapsPanMoved > 12)
                    return;
                lv_indev_t *indev = lv_indev_active();
                if (!indev)
                    return;
                lv_point_t pt;
                lv_indev_get_point(indev, &pt);
                lv_area_t a;
                lv_obj_get_coords(THIS->maps_map_container, &a);
                float lat, lon;
                THIS->userMap->screenToGeo((int16_t)(pt.x - a.x1), (int16_t)(pt.y - a.y1), lat, lon);
                if (THIS->measureStep) { // the ruler is out: this tap is a point to measure
                    THIS->measureTap(lat, lon, (int16_t)(pt.x - a.x1), (int16_t)(pt.y - a.y1));
                    return;
                }
                THIS->mapsAwaitPinTap = false;
                if (THIS->maps_hold_label)
                    lv_obj_add_flag(THIS->maps_hold_label, LV_OBJ_FLAG_HIDDEN);
                THIS->dropPinAt(lat, lon);
            },
            LV_EVENT_CLICKED, NULL);

        // Drag to pan, following the finger. This replaced swipe-gestures, where one swipe
        // jumped a third of a screen and the map arrived somewhere you hadn't aimed at.
        //
        // Panning is cheap - every tile is an LVGL image being repositioned - so the only
        // costly moments are when a new tile scrolls in and has to be decoded. Deltas are
        // applied at most every 30ms so a fast drag can't queue up more work than the
        // screen can draw, and a drag never fetches over the network (touch is sacred).
        lv_obj_add_event_cb(
            maps_map_container,
            [](lv_event_t *e) {
                lv_event_code_t code = lv_event_get_code(e);

                // Handle EXACTLY three events and ignore the rest. Registering for
                // LV_EVENT_ALL and treating "not a press or release" as a drag was the
                // jump-on-tap: LVGL also sends CLICKED, SHORT_CLICKED, LONG_PRESSED_REPEAT
                // and a pile of draw events, and each one fell through to the pan path and
                // applied whatever leftover movement the anchor was holding.
                if (code != LV_EVENT_PRESSED && code != LV_EVENT_PRESSING && code != LV_EVENT_RELEASED &&
                    code != LV_EVENT_PRESS_LOST)
                    return;

                lv_indev_t *indev = lv_indev_active();
                if (!indev || !THIS->userMap)
                    return;
                lv_point_t pt;
                lv_indev_get_point(indev, &pt);

                if (code == LV_EVENT_PRESSED) {
                    THIS->mapsPanX = pt.x;
                    THIS->mapsPanY = pt.y;
                    THIS->mapsPanMoved = 0;
                    THIS->mapsPanLast = lv_tick_get();
                    THIS->mapsPanActive = true;
                    return;
                }
                if (code == LV_EVENT_RELEASED || code == LV_EVENT_PRESS_LOST) {
                    // Settle: pick up any tiles the throttle skipped over.
                    if (THIS->mapsPanMoved > 6)
                        THIS->userMap->forceRedraw(true);
                    THIS->mapsPanActive = false;
                    return;
                }
                // A drag that began somewhere else (the top bar, say) never gave us a
                // PRESSED here, so the anchor would be stale - don't pan from it.
                if (!THIS->mapsPanActive)
                    return;

                // PRESSING
                int dx = (int)pt.x - THIS->mapsPanX;
                int dy = (int)pt.y - THIS->mapsPanY;
                if (dx == 0 && dy == 0)
                    return;
                THIS->mapsPanMoved += abs(dx) + abs(dy);

                // Skip a step by RETURNING WITHOUT MOVING THE ANCHOR, so the movement is
                // still owed and gets applied next time. The first version consumed the
                // anchor before deciding to skip, which threw the movement away - the map
                // fell behind the finger and then resynced, which reads as snapping back.
                uint32_t now = lv_tick_get();
                if (now - THIS->mapsPanLast < 30)
                    return; // let the screen keep up
                if (!THIS->userMap->redrawComplete())
                    return; // still drawing the last step - don't pile on

                THIS->mapsPanLast = now;
                THIS->mapsPanX = pt.x; // consume the delta only now that we're applying it
                THIS->mapsPanY = pt.y;

                // A single step must stay under a tile (see scrollBy); clamp hard drags.
                if (dx > 120) dx = 120;
                if (dx < -120) dx = -120;
                if (dy > 120) dy = 120;
                if (dy < -120) dy = -120;
                // A refused scroll (edge of the world, or a tile not loaded yet) leaves the
                // panel and the stored centre disagreeing. The gesture version always
                // resynced here; dropping that is the other half of the snap-back.
                if (!THIS->userMap->scrollBy((int16_t)dx, (int16_t)dy))
                    THIS->userMap->forceRedraw();
            },
            LV_EVENT_ALL, NULL);

        // ---- top bar: Back · − · + · Me · Pins ----
        auto barBtn = [this](const char *txt, int32_t w, lv_align_t align, int32_t xofs, uint32_t color,
                             lv_event_cb_t cb) -> lv_obj_t * {
            lv_obj_t *btn = lv_btn_create(maps_screen);
            lv_obj_set_size(btn, w, 24);
            lv_obj_align(btn, align, xofs, 0);
            lv_obj_set_y(btn, 4);
            lv_obj_set_style_radius(btn, 8, LV_PART_MAIN);
            lv_obj_set_style_bg_color(btn, lv_color_hex(color), LV_PART_MAIN);
            lv_obj_add_event_cb(btn, cb, LV_EVENT_CLICKED, NULL);
            lv_obj_t *lbl = lv_label_create(btn);
            lv_label_set_text(lbl, txt);
            lv_obj_center(lbl);
            return btn;
        };
        barBtn("Back", 56, LV_ALIGN_TOP_LEFT, 4, 0x2c2c2e, [](lv_event_t *) {
            THIS->closePinsList();
            if (THIS->launcher_screen)
                lv_screen_load_anim(THIS->launcher_screen, LV_SCR_LOAD_ANIM_NONE, 0, 0, false);
        });
        barBtn("-", 34, LV_ALIGN_TOP_LEFT, 66, 0x2c2c2e, [](lv_event_t *) {
            if (THIS->userMap) {
                THIS->userMap->setZoom(MapTileSettings::getZoomLevel() - 1);
                THIS->updateMapsZoom();
            }
        });
        barBtn("+", 34, LV_ALIGN_TOP_LEFT, 104, 0x2c2c2e, [](lv_event_t *) {
            if (THIS->userMap) {
                THIS->userMap->setZoom(MapTileSettings::getZoomLevel() + 1);
                THIS->updateMapsZoom();
            }
        });
        barBtn("Me", 44, LV_ALIGN_TOP_RIGHT, -66, 0x30d158, [](lv_event_t *) {
            if (!THIS->userMap)
                return;
            int32_t lat, lon;
            if (tdeck_gps_position(&lat, &lon)) { // freshest: straight from the GPS driver
                THIS->userMap->setScrolledPosition(lat * 1e-7, lon * 1e-7);
            } else if (THIS->hasPosition) { // fallback: last own-position packet the UI saw
                THIS->userMap->setScrolledPosition(THIS->myLatitude * 1e-7, THIS->myLongitude * 1e-7);
            } else { // no fix at all — say so instead of silently doing nothing
                char buf[40];
                snprintf(buf, sizeof(buf), "No GPS fix yet (%u sats)", (unsigned)tdeck_gps_num_sats());
                THIS->mapsShowNotice(buf);
            }
        });
        // Pins always opens on ALL your pins. The box is shared with the magnifier's search, and
        // keeping its text meant Pins after a place search showed only that search's matches -
        // Jake searched "lake cavanough" and could not get back to his pins (2026-09-30).
        barBtn("Pins", 56, LV_ALIGN_TOP_RIGHT, -4, 0x0a84ff, [](lv_event_t *) {
            THIS->pinFilter[0] = 0;
            THIS->openPinsList();
        });

        // satellite readout in the top-bar gap between "+" and "Me" (green = locked)
        maps_sats_label = lv_label_create(maps_screen);
        lv_label_set_text(maps_sats_label, "");
        lv_obj_set_style_text_color(maps_sats_label, lv_color_hex(0x8e8e93), LV_PART_MAIN);
        lv_obj_align(maps_sats_label, LV_ALIGN_TOP_MID, 14, 9);
        maps_sats_timer = lv_timer_create([](lv_timer_t *) { THIS->updateMapsSats(); }, 1000, NULL);

        // Nodes on/off, sitting over the map just above the cog. This is the only corner with
        // room, and it puts "am I seeing other people" where you are actually looking when you
        // wonder it. The Pins list keeps its copy of the switch; both drive the same setting.
        maps_nodes_btn = lv_btn_create(maps_screen);
        lv_obj_set_size(maps_nodes_btn, 80, 26);
        lv_obj_align(maps_nodes_btn, LV_ALIGN_BOTTOM_RIGHT, -6, -48);
        lv_obj_set_style_radius(maps_nodes_btn, 13, LV_PART_MAIN);
        lv_obj_set_style_bg_opa(maps_nodes_btn, LV_OPA_80, LV_PART_MAIN);
        lv_obj_add_event_cb(
            maps_nodes_btn,
            [](lv_event_t *) {
                THIS->setShowNodesOnUserMap(!THIS->showNodesOnUserMap);
                THIS->updateMapsNodesBtn();
                // Say what actually happened. "On" with nothing on screen is the confusing case,
                // and it is usually not a fault: a node can only be drawn once it has sent a
                // position, and plenty of nodes never do.
                char msg[48];
                if (!THIS->showNodesOnUserMap)
                    snprintf(msg, sizeof(msg), "Nodes hidden");
                else if (THIS->nodeMarkerIdByNode.empty())
                    snprintf(msg, sizeof(msg), "Nodes on - none have sent a position yet");
                else
                    snprintf(msg, sizeof(msg), "Nodes on - %u on the map",
                             (unsigned)THIS->nodeMarkerIdByNode.size());
                THIS->mapsShowNotice(msg);
            },
            LV_EVENT_CLICKED, NULL);
        maps_nodes_lbl = lv_label_create(maps_nodes_btn);
        lv_obj_set_style_text_font(maps_nodes_lbl, &ui_font_montserrat_12, LV_PART_MAIN);
        lv_obj_center(maps_nodes_lbl);
        updateMapsNodesBtn();

        // gear cog, bottom-right over the map: style picker + region downloader
        maps_gear_btn = lv_btn_create(maps_screen);
        lv_obj_set_size(maps_gear_btn, 36, 36);
        lv_obj_set_style_radius(maps_gear_btn, LV_RADIUS_CIRCLE, LV_PART_MAIN);
        lv_obj_set_style_bg_color(maps_gear_btn, lv_color_hex(0x2c2c2e), LV_PART_MAIN);
        lv_obj_set_style_bg_opa(maps_gear_btn, LV_OPA_80, LV_PART_MAIN);
        lv_obj_align(maps_gear_btn, LV_ALIGN_BOTTOM_RIGHT, -6, -6);
        {
            // draw a mini gear, 8 teeth (4 cardinal + 4 diagonal), like a real cog —
            // this build's font has no symbol glyphs, so LV_SYMBOL_SETTINGS renders blank
            lv_obj_set_style_pad_all(maps_gear_btn, 0, LV_PART_MAIN);
            icRing(maps_gear_btn, 10, 10, 16, 0xffffff, 3);
            icBox(maps_gear_btn, 16, 5, 4, 6, 0xffffff, 1);  // top
            icBox(maps_gear_btn, 16, 25, 4, 6, 0xffffff, 1); // bottom
            icBox(maps_gear_btn, 5, 16, 6, 4, 0xffffff, 1);  // left
            icBox(maps_gear_btn, 25, 16, 6, 4, 0xffffff, 1); // right
            icBox(maps_gear_btn, 8, 8, 4, 4, 0xffffff, 1);   // diagonals
            icBox(maps_gear_btn, 24, 8, 4, 4, 0xffffff, 1);
            icBox(maps_gear_btn, 8, 24, 4, 4, 0xffffff, 1);
            icBox(maps_gear_btn, 24, 24, 4, 4, 0xffffff, 1);
        }
        lv_obj_add_event_cb(
            maps_gear_btn, [](lv_event_t *) { THIS->openMapsMenu(); }, LV_EVENT_CLICKED, NULL);

        // Magnifier, beside the cog: straight into search, with an empty box. Jake, 2026-09-30:
        // "make a shortcut to the search bar as a little magnifying glass in the corner". Drawn
        // like the cog, because this build's font has no symbol glyphs.
        maps_search_btn = lv_btn_create(maps_screen);
        lv_obj_set_size(maps_search_btn, 36, 36);
        lv_obj_set_style_radius(maps_search_btn, LV_RADIUS_CIRCLE, LV_PART_MAIN);
        lv_obj_set_style_bg_color(maps_search_btn, lv_color_hex(0x2c2c2e), LV_PART_MAIN);
        lv_obj_set_style_bg_opa(maps_search_btn, LV_OPA_80, LV_PART_MAIN);
        lv_obj_set_style_pad_all(maps_search_btn, 0, LV_PART_MAIN);
        lv_obj_align(maps_search_btn, LV_ALIGN_BOTTOM_RIGHT, -48, -6);
        icRing(maps_search_btn, 7, 6, 17, 0xffffff, 3);   // the lens
        icBox(maps_search_btn, 21, 21, 5, 5, 0xffffff, 2); // the handle, stepped down-right:
        icBox(maps_search_btn, 24, 24, 5, 5, 0xffffff, 2); //  icBox cannot rotate, and three
        icBox(maps_search_btn, 27, 27, 4, 4, 0xffffff, 2); //  steps read as a line at this size
        lv_obj_add_event_cb(
            maps_search_btn,
            [](lv_event_t *) {
                THIS->pinFilter[0] = 0; // a fresh search, not whatever was typed last time
                THIS->openPinsList(true);
            },
            LV_EVENT_CLICKED, NULL);

        // The ruler, left of the magnifier. Blue while it is out.
        maps_measure_btn = lv_btn_create(maps_screen);
        lv_obj_set_size(maps_measure_btn, 36, 36);
        lv_obj_set_style_radius(maps_measure_btn, LV_RADIUS_CIRCLE, LV_PART_MAIN);
        lv_obj_set_style_bg_color(maps_measure_btn, lv_color_hex(0x2c2c2e), LV_PART_MAIN);
        lv_obj_set_style_bg_opa(maps_measure_btn, LV_OPA_80, LV_PART_MAIN);
        lv_obj_set_style_pad_all(maps_measure_btn, 0, LV_PART_MAIN);
        lv_obj_align(maps_measure_btn, LV_ALIGN_BOTTOM_RIGHT, -90, -6);
        icBox(maps_measure_btn, 5, 12, 26, 11, 0xffffff, 2); // the ruler
        icBox(maps_measure_btn, 9, 12, 2, 5, 0x2c2c2e, 0);   // and its marks
        icBox(maps_measure_btn, 14, 12, 2, 3, 0x2c2c2e, 0);
        icBox(maps_measure_btn, 19, 12, 2, 5, 0x2c2c2e, 0);
        icBox(maps_measure_btn, 24, 12, 2, 3, 0x2c2c2e, 0);
        lv_obj_add_event_cb(
            maps_measure_btn, [](lv_event_t *) { THIS->measureToggle(); }, LV_EVENT_CLICKED, NULL);

        maps_measure_label = lv_label_create(maps_screen);
        lv_obj_set_style_text_font(maps_measure_label, &ui_font_montserrat_14, LV_PART_MAIN);
        lv_obj_set_style_text_color(maps_measure_label, lv_color_hex(0xffd60a), LV_PART_MAIN);
        lv_obj_set_style_text_align(maps_measure_label, LV_TEXT_ALIGN_CENTER, LV_PART_MAIN);
        lv_obj_set_style_bg_color(maps_measure_label, lv_color_hex(0x000000), LV_PART_MAIN);
        lv_obj_set_style_bg_opa(maps_measure_label, LV_OPA_70, LV_PART_MAIN);
        lv_obj_set_style_pad_all(maps_measure_label, 5, LV_PART_MAIN);
        lv_obj_set_style_radius(maps_measure_label, 6, LV_PART_MAIN);
        lv_obj_set_width(maps_measure_label, 300);
        lv_label_set_long_mode(maps_measure_label, LV_LABEL_LONG_WRAP);
        lv_obj_clear_flag(maps_measure_label, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_add_flag(maps_measure_label, LV_OBJ_FLAG_HIDDEN);

        // Height above sea level from the GPS, over the zoom readout. Only with a 3D fix.
        maps_alt_label = lv_label_create(maps_screen);
        lv_obj_set_style_text_color(maps_alt_label, lv_color_hex(0xffffff), LV_PART_MAIN);
        lv_obj_set_style_bg_color(maps_alt_label, lv_color_hex(0x2c2c2e), LV_PART_MAIN);
        lv_obj_set_style_bg_opa(maps_alt_label, LV_OPA_80, LV_PART_MAIN);
        lv_obj_set_style_pad_hor(maps_alt_label, 6, LV_PART_MAIN);
        lv_obj_set_style_pad_ver(maps_alt_label, 2, LV_PART_MAIN);
        lv_obj_set_style_radius(maps_alt_label, 6, LV_PART_MAIN);
        lv_obj_align(maps_alt_label, LV_ALIGN_BOTTOM_LEFT, 6, -34);
        lv_obj_clear_flag(maps_alt_label, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_add_flag(maps_alt_label, LV_OBJ_FLAG_HIDDEN);

        // zoom level readout, bottom-left over the map
        maps_zoom_label = lv_label_create(maps_screen);
        lv_obj_set_style_text_color(maps_zoom_label, lv_color_hex(0xffffff), LV_PART_MAIN);
        lv_obj_set_style_bg_color(maps_zoom_label, lv_color_hex(0x2c2c2e), LV_PART_MAIN);
        lv_obj_set_style_bg_opa(maps_zoom_label, LV_OPA_80, LV_PART_MAIN);
        lv_obj_set_style_pad_hor(maps_zoom_label, 6, LV_PART_MAIN);
        lv_obj_set_style_pad_ver(maps_zoom_label, 2, LV_PART_MAIN);
        lv_obj_set_style_radius(maps_zoom_label, 6, LV_PART_MAIN);
        lv_obj_align(maps_zoom_label, LV_ALIGN_BOTTOM_LEFT, 6, -6);
        updateMapsZoom();

        // Leaving the Maps app? Drop its tile cache to free RAM; it rebuilds on return.
        lv_obj_add_event_cb(
            maps_screen,
            [](lv_event_t *) {
                THIS->closeMapsMenu();
                THIS->mapsRememberView(); // "open where I left it" with no GPS fix
                placenames_release();     // the search's copy of the biggest cities
                if (THIS->userMap)
                    THIS->userMap->releaseTiles();
                // ...and the decoded-JPEG cache behind them, which is the 1.5MB part.
#if defined(HAS_SDCARD) && !defined(HAS_SD_MMC) && !defined(ARCH_PORTDUINO) // where SdFatService is built
                tdeck_tile_cache_clear();
                tdeck_url_tiles_hangup(false); // the browse-fill TLS line: ~40KB of internal RAM
#endif
            },
            LV_EVENT_SCREEN_UNLOADED, NULL);
    }

    lv_screen_load_anim(maps_screen, LV_SCR_LOAD_ANIM_NONE, 0, 0, false);
    updateMapsSats();
    // Every open, not just the first. Cheap (already-drawn nodes are a hash lookup), and it keeps
    // the pill honest if the switch was flipped from the Pins list. Deferred so it runs after the
    // block below has had its chance to create userMap.
    lv_async_call(
        [](void *) {
            THIS->drawAllNodesOnUserMap();
            THIS->updateMapsNodesBtn();
        },
        nullptr);

    if (!userMap) {
        mapsInitTileStyle();
#if LV_USE_FS_ARDUINO_SD
        userMap = new MapPanel(maps_map_container);
#elif defined(HAS_SD_MMC) || defined(HAS_SDCARD)
        ITileService *tileService = sharedTileService();
#if defined(HAS_SD_MMC)
        userMap = new MapPanel(maps_map_container, new PMTileService(tileService, new SDMapFileSystem()));
#else
        userMap = new MapPanel(maps_map_container, new PMTileService(tileService, new SdFatMapFileSystem()));
#endif
        // Since Meshtastic 2.8.2 the HTTP tile fetch runs on a background task: URLService is wrapped by
        // AsyncTileService (same as the mesh map in loadMap()).
        userMap->setBackupService(new AsyncTileService(new URLService(
            [tileService](const char *name, void *img, size_t len) { return tileService->save(name, img, len); })));
#else
        userMap = new MapPanel(maps_map_container, sharedTileService());
#endif
        userMap->setNoTileImage(&img_no_tile_image);

        // "you are here" dot (our own marker; the mesh map keeps its own images)
        if (db.config.position.gps_mode != meshtastic_Config_PositionConfig_GpsMode_NOT_PRESENT) {
            maps_gps_dot = lv_obj_create(markerParent());
            lv_obj_remove_style_all(maps_gps_dot);
            lv_obj_set_size(maps_gps_dot, 14, 14);
            lv_obj_set_style_radius(maps_gps_dot, LV_RADIUS_CIRCLE, LV_PART_MAIN);
            lv_obj_set_style_bg_color(maps_gps_dot, lv_color_hex(0x0a84ff), LV_PART_MAIN);
            lv_obj_set_style_bg_opa(maps_gps_dot, LV_OPA_COVER, LV_PART_MAIN);
            lv_obj_set_style_border_color(maps_gps_dot, lv_color_hex(0xffffff), LV_PART_MAIN);
            lv_obj_set_style_border_width(maps_gps_dot, 2, LV_PART_MAIN);
            lv_obj_add_flag(maps_gps_dot, LV_OBJ_FLAG_HIDDEN);
            lv_obj_clear_flag(maps_gps_dot, LV_OBJ_FLAG_CLICKABLE);
            userMap->setGpsPositionImage(maps_gps_dot);
        }

        // Where it opens. A live GPS fix wins. Without one - most boots, since the GPS takes a while
        // to find itself - it is what the gear menu says: the last place you were looking at (the
        // default) or home. Jake, 2026-09-30: "starting position (if there is no lock)".
        //
        // ⛔ NOT setHomeLocation() WITHOUT A FIX. It also moves `current`, which is where the blue
        // "you are here" dot is drawn - so the old code put that dot on home, or would have put it
        // on the last view, while the device had no idea where it was. setScrolledPosition() moves
        // the view and nothing else.
        loadPins(); // read saved pins from SD (once per boot) - the start choice rides in that file
        {
            int32_t gla = 0, glo = 0;
            const bool fix = tdeck_gps_position(&gla, &glo);
            const bool homeSet = db.uiConfig.map_data.has_home;
            if (fix) {
                userMap->setZoom(mapsLastValid && mapsLastZoom >= 10 ? mapsLastZoom : 13);
                userMap->setHomeLocation(gla * 1e-7, glo * 1e-7);
                userMap->setGpsPosition(gla * 1e-7, glo * 1e-7);
            } else if (mapsStartMode == 0 && mapsLastValid) {
                userMap->setZoom(mapsLastZoom);
                userMap->setScrolledPosition(mapsLastLat, mapsLastLon);
            } else if (homeSet) {
                userMap->setZoom(db.uiConfig.map_data.home.zoom);
                userMap->setScrolledPosition(db.uiConfig.map_data.home.latitude * 1e-7,
                                             db.uiConfig.map_data.home.longitude * 1e-7);
            } else if (hasPosition) {
                userMap->setZoom(13);
                userMap->setScrolledPosition(myLatitude * 1e-7, myLongitude * 1e-7);
            } else {
                userMap->setZoom(3);
            }
            // The last position the mesh has for us is still worth a dot - it is where we were.
            if (!fix && hasPosition)
                userMap->setGpsPosition(myLatitude * 1e-7, myLongitude * 1e-7);
        }

        drawAllPins();           // attach them to our map
        drawAllNodesOnUserMap(); // and every mesh node we already have a position for
        // Tell the user what came back from the card (temporary, while we chase the bug):
        // "N pins loaded" vs "no saved pins found" pinpoints save-vs-load at a glance.
        {
            char nb[32];
            if (mapPins.empty())
                snprintf(nb, sizeof(nb), "no saved pins found");
            else
                snprintf(nb, sizeof(nb), "%u pins loaded", (unsigned)mapPins.size());
            mapsShowNotice(nb);
        }
    } else {
        // the mesh map may have moved the shared zoom / redraw statics since we
        // were last on screen; setZoom() re-centers and forces a full tile rebuild
        userMap->setZoom(MapTileSettings::getZoomLevel());
    }

    meshMapStale = true; // and the mesh map re-syncs the same way, next time it loads
}

// 1 Hz while the Maps screen is up: sats-in-view from the GPS driver; also expires
// the transient notice so it needs no timer of its own.
// Bottom-left zoom readout. Cheap enough to refresh from the 1s sats timer as a
// catch-all (style switches, Me-button re-centers...) plus instantly from the +/-.
void TFTView_320x240::updateMapsZoom(void)
{
    if (maps_zoom_label)
        lv_label_set_text_fmt(maps_zoom_label, "z%u", (unsigned)MapTileSettings::getZoomLevel());
}

void TFTView_320x240::updateMapsSats(void)
{
    if (maps_alt_label) {
        int32_t m = 0;
        if (tdeck_gps_altitude(&m)) {
            if (mapsMetric())
                lv_label_set_text_fmt(maps_alt_label, "Elev %d m", (int)m);
            else
                lv_label_set_text_fmt(maps_alt_label, "Elev %d ft", (int)lround(m * 3.28084));
            lv_obj_clear_flag(maps_alt_label, LV_OBJ_FLAG_HIDDEN);
        } else {
            lv_obj_add_flag(maps_alt_label, LV_OBJ_FLAG_HIDDEN);
        }
    }
    // Once a second while Maps is up: hang up the tile server after a few quiet seconds, so the TLS
    // buffers are only held while squares are actually coming in.
#ifdef ARDUINO_ARCH_ESP32
    tdeck_url_tiles_hangup(true);
#endif
    updateMapsZoom();
    if (!maps_sats_label || lv_screen_active() != maps_screen)
        return;

    if (db.config.position.gps_mode == meshtastic_Config_PositionConfig_GpsMode_NOT_PRESENT) {
        lv_label_set_text(maps_sats_label, "no GPS");
        lv_obj_set_style_text_color(maps_sats_label, lv_color_hex(0x8e8e93), LV_PART_MAIN);
    } else if (db.config.position.gps_mode == meshtastic_Config_PositionConfig_GpsMode_DISABLED) {
        lv_label_set_text(maps_sats_label, "GPS off");
        lv_obj_set_style_text_color(maps_sats_label, lv_color_hex(0x8e8e93), LV_PART_MAIN);
    } else {
        bool lock = tdeck_gps_has_lock();
        uint32_t sats = tdeck_gps_num_sats();
        lv_label_set_text_fmt(maps_sats_label, "%u sats", (unsigned)sats);
        // Green only when the fix is trustworthy. A 3-sat "lock" (or bad satellite
        // geometry, PDOP > 5) is a marginal 2D fix that can sit blocks away — show
        // it AMBER so a wandering dot reads as "weak signal", not a broken map.
        uint32_t dop = tdeck_gps_dop();
        bool weak = sats < 4 || dop > 500;
        lv_obj_set_style_text_color(maps_sats_label, lv_color_hex(!lock ? 0x8e8e93 : (weak ? 0xff9f0a : 0x30d158)),
                                    LV_PART_MAIN);
        // Keep the "you are here" dot on the RAW GPS fix — the same source the "Me"
        // button uses — instead of the mesh node position, which Meshtastic snaps to
        // a privacy grid (that mismatch is why the dot sat in the wrong spot).
        if (lock && userMap) {
            int32_t glat = 0, glon = 0;
            if (tdeck_gps_position(&glat, &glon))
                userMap->setGpsPosition(glat * 1e-7, glon * 1e-7);
        }
    }
    lv_obj_align(maps_sats_label, LV_ALIGN_TOP_MID, 14, 9); // re-center after text change

    if (maps_notice && maps_notice_until && lv_tick_get() > maps_notice_until) {
        lv_obj_add_flag(maps_notice, LV_OBJ_FLAG_HIDDEN);
        maps_notice_until = 0;
    }
}

// Transient message over the map ("No GPS fix yet (3 sats)"); updateMapsSats hides it.
void TFTView_320x240::mapsShowNotice(const char *msg)
{
    if (!maps_screen)
        return;
    if (!maps_notice) {
        maps_notice = lv_label_create(maps_screen);
        lv_obj_set_style_bg_color(maps_notice, lv_color_hex(0x2c2c2e), LV_PART_MAIN);
        lv_obj_set_style_bg_opa(maps_notice, LV_OPA_90, LV_PART_MAIN);
        lv_obj_set_style_radius(maps_notice, 8, LV_PART_MAIN);
        lv_obj_set_style_pad_hor(maps_notice, 10, LV_PART_MAIN);
        lv_obj_set_style_pad_ver(maps_notice, 6, LV_PART_MAIN);
        lv_obj_set_style_text_color(maps_notice, lv_color_hex(0xffffff), LV_PART_MAIN);
    }
    lv_label_set_text(maps_notice, msg);
    lv_obj_align(maps_notice, LV_ALIGN_TOP_MID, 0, 60);
    lv_obj_clear_flag(maps_notice, LV_OBJ_FLAG_HIDDEN);
    maps_notice_until = lv_tick_get() + 2500;
}

// ===== Maps app: style picker (gear) + USGS region downloader =============================
namespace {
// slippy-map tile math (float is plenty at our zooms)
inline float lon2tx(float lon, uint8_t z) { return (lon + 180.0f) / 360.0f * exp2f(z); }
inline float lat2ty(float lat, uint8_t z)
{
    float r = lat * (float)M_PI / 180.0f;
    return (1.0f - asinhf(tanf(r)) / (float)M_PI) / 2.0f * exp2f(z);
}
inline float tx2lon(float x, uint8_t z) { return x / exp2f(z) * 360.0f - 180.0f; }
inline float ty2lat(float y, uint8_t z)
{
    float v = (float)M_PI * (1.0f - 2.0f * y / exp2f(z));
    return atanf(sinhf(v)) * 180.0f / (float)M_PI;
}
// x/y tile index ranges of a lat/lon box at zoom z (clamped to the world)
inline void boxTiles(float latN, float latS, float lonW, float lonE, uint8_t z, uint32_t &x0, uint32_t &x1, uint32_t &y0,
                     uint32_t &y1)
{
    float n = exp2f(z);
    auto clampf = [&](float v) { return v < 0 ? 0.0f : (v >= n ? n - 1 : v); };
    x0 = (uint32_t)clampf(floorf(lon2tx(lonW, z)));
    x1 = (uint32_t)clampf(floorf(lon2tx(lonE, z)));
    y0 = (uint32_t)clampf(floorf(lat2ty(latN, z)));
    y1 = (uint32_t)clampf(floorf(lat2ty(latS, z)));
}

// Downloadable tile sources. Only services whose terms allow bulk downloads make this
// list (government mapping agencies, basically). The template is {z}/{y}/{x} form —
// mapdlBuildUrl fills it — and doubles as the .url browse-fill line written to the
// card. estKB feeds the size/time estimate (USGS jpg ≈ 20KB, TopPlus png ≈ 35KB).
struct MapDlSource {
    const char *label;  // shown in the Source dropdown, region-prefixed
    const char *folder; // style folder under /maps
    const char *urlTemplate;
    const char *ext;    // tile format written to .format ("jpg"/"png")
    uint8_t estKB;      // typical tile size for the estimate
    const char *credit; // attribution the source's licence asks for
    uint8_t maxZoom;    // deepest zoom the SERVICE actually holds
};
// Each source carries the credit its licence asks for. USGS is US-government work and
// public domain, so its line is courtesy; TopPlusOpen is BKG open data published under
// dl-de/by-2-0, which REQUIRES attribution wherever the tiles are shown - so it has to
// appear on the device, not just on the website.
const MapDlSource kMapDlSources[] = {
    {"(US) USGS Topo", "USGS-Topo", "https://basemap.nationalmap.gov/arcgis/rest/services/USGSTopo/MapServer/tile/{z}/{y}/{x}",
     "jpg", 20, "Map: USGS The National Map (public domain)", 16},
    // Satellite/aerial photography, same National Map service and the same public-domain terms
    // as the topo above. Folder matches the style name the desktop downloader writes, so the two
    // fill the SAME set of tiles rather than making a second, competing satellite folder.
    // NOTE: this service has no imagery above zoom 16 - asking for 17 or 18 returns "not found",
    // not a sharper picture. Same is true of the topo layer.
    {"(US) USGS Satellite", "USGS-Imagery",
     "https://basemap.nationalmap.gov/arcgis/rest/services/USGSImageryOnly/MapServer/tile/{z}/{y}/{x}", "jpg", 24,
     "Imagery: USGS The National Map (public domain)", 16},
    {"(EU) TopPlusOpen", "TopPlusOpen",
     "https://sgx.geodatenzentrum.de/wmts_topplus_open/tile/1.0.0/web/default/WEBMERCATOR/{z}/{y}/{x}.png", "png", 35,
     "Map: (c) BKG TopPlusOpen, dl-de/by-2-0", 18},
};
// Detail levels offered on the download screen. Both dropdowns share this list; the value is
// the index + 1, so the last entry here is the deepest zoom the downloader will fetch.
const char *kMapDlDetailOpts = "1\n2\n3\n4\n5\n6\n7\n8\n9\n10\n11\n12\n13\n14\n15\n16\n17\n18";

// The Detail dropdowns used to offer 1-18 whatever the source was, but a service only holds the
// zoom levels it holds: ask USGS for 17 or 18 and every tile comes back "not found". That is a
// download that runs, takes time and quietly produces nothing - the worst kind of failure,
// because from the outside it looks like it worked. Each source now declares its real ceiling
// and the list stops there, so a level that cannot work is never offered.
static std::string mapdlDetailOpts(uint8_t maxZoom)
{
    if (maxZoom < 1 || maxZoom > 18)
        maxZoom = 18;
    std::string o;
    for (uint8_t z = 1; z <= maxZoom; z++) {
        if (z > 1)
            o += "\n";
        o += std::to_string((int)z);
    }
    return o;
}

int s_mapdlSrcIdx = 0; // which source the download screen has selected
inline const MapDlSource &mapdlSrc(void)
{
    return kMapDlSources[s_mapdlSrcIdx];
}

// Fill a {z}/{y}/{x} template with real numbers.
void mapdlBuildUrl(char *out, size_t cap, const char *tpl, uint8_t z, uint32_t x, uint32_t y)
{
    size_t o = 0;
    for (const char *p = tpl; *p && o + 12 < cap; p++) {
        if (p[0] == '{' && p[2] == '}') {
            unsigned long v = (p[1] == 'z') ? z : (p[1] == 'y') ? y : x;
            o += snprintf(out + o, cap - o, "%lu", v);
            p += 2;
        } else {
            out[o++] = *p;
        }
    }
    out[o] = 0;
}

// Place names come in 1x1 degree squares; this many covers the download box. Past
// kNamesMaxSquares (a view zoomed out over several states) they are skipped: that is tens of MB,
// and the website has the whole of the USA or Europe as one zip for exactly that.
const int kNamesMaxSquares = 100;
int namesSquareCount(float latN, float latS, float lonW, float lonE, int *la0 = nullptr, int *la1 = nullptr,
                     int *lo0 = nullptr, int *lo1 = nullptr)
{
    const int a0 = (int)floorf(latS), a1 = (int)floorf(latN), o0 = (int)floorf(lonW), o1 = (int)floorf(lonE);
    if (la0) {
        *la0 = a0;
        *la1 = a1;
        *lo0 = o0;
        *lo1 = o1;
    }
    return (a1 - a0 + 1) * (o1 - o0 + 1);
}

#ifdef ARDUINO_ARCH_ESP32
// One TLS connection reused for the whole download (a handshake per tile would be
// brutally slow and heap-hungry). Created on start, freed on stop — TLS holds ~45KB
// of heap while alive, which the mesh needs back afterwards.
WiFiClientSecure *mapdlClient = nullptr;
// ⭐ ONE HTTPClient FOR THE WHOLE DOWNLOAD, alongside the client. HTTPClient's destructor calls
// stop() on the connection, so the old one-per-tile HTTPClient on the stack hung up after every
// single tile, and every tile paid for a fresh TLS handshake - by far the slowest part of fetching
// a 20KB picture. setReuse(true) was there all along; it just never got the chance. Found reading
// the framework source, 2026-09-30. (Same host each time, so beginInternal keeps the connection.)
HTTPClient *mapdlHttp = nullptr;

void mapdlDropConnection(void)
{
    if (mapdlHttp) { // first: its destructor touches the client
        delete mapdlHttp;
        mapdlHttp = nullptr;
    }
    if (mapdlClient) {
        delete mapdlClient;
        mapdlClient = nullptr;
        tdeck_tls_reserve_take(); // and put the reserve back, now those buffers are gone
    }
}

void mapdlTilePath(char *buf, size_t cap, uint8_t z, uint32_t x, uint32_t y)
{
    snprintf(buf, cap, "%s/%s/%u/%lu/%lu.%s", MapTileSettings::getPrefix(), mapdlSrc().folder, (unsigned)z, (unsigned long)x,
             (unsigned long)y, mapdlSrc().ext);
}

// Why the last tile failed. The downloader used to report a bare count - "427 failed" - which
// says nothing about whether the server refused us, the wi-fi dropped, or the TLS handshake could
// not find memory. Get Apps had exactly this problem and it sent us chasing the wrong cause twice
// (see getappsFail), so the map downloader gets the same treatment.
char mapdlFail[24] = "";
static uint8_t mapdlFailStreak = 0;

bool mapdlFetch(uint8_t z, uint32_t x, uint32_t y)
{
    if (!mapdlClient) {
        // Third door onto the same problem. A TLS handshake needs one unbroken ~34KB run of
        // internal RAM, and by the time anyone downloads a map the heap is in pieces. Released
        // here rather than per-tile because this client is built once and kept alive across the
        // whole download; mapdlStop() takes the reserve back when it's deleted.
        tdeck_tls_reserve_release();
        mapdlClient = new WiFiClientSecure();
        mapdlClient->setInsecure(); // public map data; no room for a CA bundle
        mapdlClient->setHandshakeTimeout(15); // default 120s outlives the ~90s watchdog
    }
    if (!mapdlHttp) {
        mapdlHttp = new HTTPClient();
        mapdlHttp->setReuse(true); // keep-alive on the shared client
        mapdlHttp->setConnectTimeout(8000);
        mapdlHttp->setTimeout(8000);
    }
    char url[160];
    mapdlBuildUrl(url, sizeof(url), mapdlSrc().urlTemplate, z, x, y);
    HTTPClient &http = *mapdlHttp;
    if (!http.begin(*mapdlClient, url)) {
        strcpy(mapdlFail, "connect setup");
        mapdlFailStreak++;
        return false;
    }
    int code = http.GET();
    if (code != HTTP_CODE_OK) {
        // Negative codes are ours, not the server's: -1 is a refused connection or a failed TLS
        // handshake, -11 a timeout. A positive code is the server actually answering (404 = this
        // service has no tile at that zoom).
        snprintf(mapdlFail, sizeof(mapdlFail), "error %d", code);
        http.end();
        // Hang up too. The connection is kept between tiles now, and an error page's body that
        // has not fully arrived yet would be read as the start of the NEXT tile's reply.
        if (mapdlClient)
            mapdlClient->stop();
        // A shared keep-alive connection that has been closed by the far end fails every
        // subsequent tile, for ever, because the client is only built once. Throw it away after a
        // few failures in a row and let the next tile build a fresh one - and hand the TLS
        // reserve back so the new handshake has the contiguous internal RAM it needs.
        if (++mapdlFailStreak >= 4 && mapdlClient) {
            mapdlDropConnection();
            mapdlFailStreak = 0;
            ILOG_INFO("mapdl: connection reset after repeated failures, will rebuild TLS client");
        }
        return false;
    }
    int len = http.getSize();
    if (len <= 0 || len > 262144) {
        snprintf(mapdlFail, sizeof(mapdlFail), "bad size %d", len);
        mapdlFailStreak++;
        http.end();
        mapdlClient->stop(); // unread body: see above
        return false;
    }
    uint8_t *buf = (uint8_t *)heap_caps_malloc(len, MALLOC_CAP_SPIRAM);
    if (!buf) {
        strcpy(mapdlFail, "out of memory");
        mapdlFailStreak++;
        http.end();
        mapdlClient->stop(); // unread body: see above
        return false;
    }
    WiFiClient *stream = http.getStreamPtr();
    int got = 0;
    uint8_t idle = 0;
    while (got < len) {
        size_t avail = stream->available();
        if (!avail) {
            if (++idle > 100) // ~1s of silence mid-body = give up on this tile
                break;
            delay(10);
            continue;
        }
        idle = 0;
        size_t want = len - got;
        if (want > avail)
            want = avail;
        int r = stream->read(buf + got, want);
        if (r <= 0)
            break;
        got += r;
    }
    http.end();
    bool ok = (got == len);
    if (!ok && mapdlClient)
        mapdlClient->stop(); // half a body left on a kept-alive line would be read as the next reply
    if (ok)
        mapdlFailStreak = 0; // "four in a row" - it was never reset, so it counted every failure ever
    if (ok) {
        char dir[104], path[120];
        snprintf(dir, sizeof(dir), "%s/%s/%u/%lu", MapTileSettings::getPrefix(), mapdlSrc().folder, (unsigned)z,
                 (unsigned long)x);
        SDFs.mkdir(dir); // SdFat creates missing parents
        mapdlTilePath(path, sizeof(path), z, x, y);
        FsFile f = SDFs.open(path, O_WRONLY | O_CREAT | O_TRUNC);
        ok = false;
        if (f) {
            ok = (f.write(buf, (size_t)len) == (size_t)len);
            f.close();
        }
    }
    heap_caps_free(buf);
    return ok;
}

// Make the USGS style folder self-describing so the style picker (and the mesh map's
// picker) can wire it up from the card alone: .url = browse-fill server, .format = jpg.
void mapdlWriteMeta(void)
{
    char p[104];
    snprintf(p, sizeof(p), "%s/%s", MapTileSettings::getPrefix(), mapdlSrc().folder);
    SDFs.mkdir(p);
    snprintf(p, sizeof(p), "%s/%s/.url", MapTileSettings::getPrefix(), mapdlSrc().folder);
    FsFile f = SDFs.open(p, O_WRONLY | O_CREAT | O_TRUNC);
    if (f) {
        f.print(mapdlSrc().urlTemplate);
        f.print("\n");
        f.close();
    }
    snprintf(p, sizeof(p), "%s/%s/.format", MapTileSettings::getPrefix(), mapdlSrc().folder);
    f = SDFs.open(p, O_WRONLY | O_CREAT | O_TRUNC);
    if (f) {
        f.print(mapdlSrc().ext);
        f.print("\n");
        f.close();
    }
}

// ---- place names, fetched alongside the tiles ---------------------------------------------------
// Jake, 2026-09-30: "Would be nice to have this download alongside with the offline downloader on
// the tdeck. So that everyone that uses the software can do it" - "maybe if you could just link it
// with that". The 1x1 degree squares covering the download box, and the world-cities file once,
// come from jeeab.github.io/t-ui-names before the tiles start (see PlaceNames.h for the files).
//
// Streamed a slice per pump tick rather than one file per call: the biggest square is ~1MB and
// cities.tnm 2.5MB, and holding the UI task for the whole of one freezes the screen - and, since
// the UI task holds the SPI bus, the radio with it.
const char *kNamesBase = "https://jeeab.github.io/t-ui-names/names/";
struct NamesCell {
    int16_t la, lo; // the square's south-west corner, whole degrees
};
struct NamesDl {
    bool active;        // this download still has place names to fetch
    bool tooBig;        // a map box of more than kNamesMaxSquares: skipped (the region choices cover it)
    bool listPending;   // a whole region: its list of squares is still to be fetched
    bool listFailed;    // ...and fetching it failed
    char listRel[12];   // "us.lst" / "eu.lst"
    float cLat, cLon;   // nearest squares first, from here - a half-finished run is still useful
    NamesCell *cells;   // PSRAM
    int ncells, next;
    bool citiesChecked;
    uint16_t got, had, none, failed, total;
    uint32_t bytes;     // fetched so far, for the progress line
    bool open;          // a file is streaming
    FsFile f;
    int len, recv;
    uint32_t lastData;
    uint32_t tAsk, tGot; // when the request went out and when its headers came back - for the log
    char path[40], tmp[48];
    uint8_t *buf;       // 4KB, PSRAM, only while the phase runs
};
NamesDl s_names{};
WiFiClientSecure *namesClient = nullptr;
HTTPClient *namesHttp = nullptr; // one for the phase - see mapdlHttp for why

void namesEnd(bool ok)
{
    if (s_names.f)
        s_names.f.close();
    if (namesHttp)
        namesHttp->end();
    if (!ok && namesClient)
        namesClient->stop(); // an unread tail of body must not be taken for the next reply
    if (ok) {
        SDFs.remove(s_names.path); // rename will not replace
        ok = SDFs.rename(s_names.tmp, s_names.path);
    }
    if (!ok)
        SDFs.remove(s_names.tmp); // never leave half a file where the search would find it
    // One line per file: size, wait for the reply, and the whole time. Download speed was found
    // to be the problem on the device (2026-09-30), so it is measured, not guessed.
    ILOG_INFO("names: %s %s %d B, reply %lu ms, total %lu ms", s_names.path + 7, ok ? "ok" : "FAILED", s_names.recv,
              (unsigned long)(s_names.tGot - s_names.tAsk), (unsigned long)(millis() - s_names.tAsk));
    if (ok) {
        s_names.got++;
        s_names.bytes += (uint32_t)s_names.len;
    } else {
        s_names.failed++;
    }
    s_names.open = false;
}

// Phase over, or stopped: give back the TLS memory before the tiles build their own connection.
void namesFinish(void)
{
    if (s_names.open)
        namesEnd(false);
    if (namesHttp) { // before the client: its destructor calls stop() on it
        delete namesHttp;
        namesHttp = nullptr;
    }
    if (namesClient) {
        delete namesClient;
        namesClient = nullptr;
        tdeck_tls_reserve_take();
    }
    if (s_names.buf) {
        heap_caps_free(s_names.buf);
        s_names.buf = nullptr;
    }
    if (s_names.cells) {
        heap_caps_free(s_names.cells);
        s_names.cells = nullptr;
    }
    s_names.active = false;
}

void namesReset(void)
{
    namesFinish();
    s_names.tooBig = s_names.listPending = s_names.listFailed = s_names.citiesChecked = s_names.open = false;
    s_names.listRel[0] = 0;
    s_names.ncells = s_names.next = 0;
    s_names.got = s_names.had = s_names.none = s_names.failed = s_names.total = 0;
    s_names.bytes = 0;
    s_names.len = s_names.recv = 0;
}

// Nearest square first, measured from the middle of each square.
void namesSortCells(void)
{
    const float c = cosf(s_names.cLat * (float)M_PI / 180.0f);
    auto d2 = [c](const NamesCell &a) {
        const float dy = a.la + 0.5f - s_names.cLat, dx = (a.lo + 0.5f - s_names.cLon) * c;
        return dx * dx + dy * dy;
    };
    std::sort(s_names.cells, s_names.cells + s_names.ncells,
              [&d2](const NamesCell &a, const NamesCell &b) { return d2(a) < d2(b); });
}

// The squares covering a box. Returns false when there are more than kNamesMaxSquares.
bool namesSetBox(float latN, float latS, float lonW, float lonE)
{
    int la0, la1, lo0, lo1;
    const int sq = namesSquareCount(latN, latS, lonW, lonE, &la0, &la1, &lo0, &lo1);
    if (sq > kNamesMaxSquares || sq <= 0)
        return false;
    s_names.cells = (NamesCell *)heap_caps_malloc(sizeof(NamesCell) * sq, MALLOC_CAP_SPIRAM);
    if (!s_names.cells)
        return false;
    s_names.ncells = 0;
    for (int la = la0; la <= la1; la++)
        for (int lo = lo0; lo <= lo1; lo++) {
            int l = lo < -180 ? lo + 360 : (lo > 179 ? lo - 360 : lo);
            s_names.cells[s_names.ncells++] = {(int16_t)la, (int16_t)l};
        }
    namesSortCells();
    return true;
}

// Ask for one file. Leaves s_names.open set when there is a body to stream; a 404 is ordinary -
// the square is sea, or outside the USA and Europe - and just counts as "none".
void namesBegin(const char *rel)
{
    snprintf(s_names.path, sizeof(s_names.path), "/names/%s", rel);
    snprintf(s_names.tmp, sizeof(s_names.tmp), "%s.part", s_names.path);
    if (!namesClient) {
        tdeck_tls_reserve_release(); // the handshake needs the contiguous RAM set aside at boot
        namesClient = new WiFiClientSecure();
        namesClient->setInsecure(); // public data; no room for a CA bundle
        namesClient->setHandshakeTimeout(15);
    }
    if (!namesHttp) {
        namesHttp = new HTTPClient();
        namesHttp->setReuse(true);
        namesHttp->setConnectTimeout(8000);
        namesHttp->setTimeout(8000);
    }
    char url[96];
    snprintf(url, sizeof(url), "%s%s", kNamesBase, rel);
    if (!namesHttp->begin(*namesClient, url)) {
        s_names.failed++;
        return;
    }
    s_names.tAsk = millis();
    const int code = namesHttp->GET();
    s_names.tGot = millis();
    if (code == 404) {
        namesHttp->end();
        namesClient->stop(); // GitHub's 404 page is a body we did not read; do not reuse the line
        s_names.none++;
        return;
    }
    const int len = code == HTTP_CODE_OK ? namesHttp->getSize() : -1;
    if (code != HTTP_CODE_OK || len < 32 || len > 16 * 1024 * 1024) {
        ILOG_WARN("names: %s -> %d (len %d)", rel, code, len);
        namesHttp->end();
        namesClient->stop();
        s_names.failed++;
        return;
    }
    char dir[40];
    strncpy(dir, s_names.path, sizeof(dir) - 1);
    dir[sizeof(dir) - 1] = 0;
    char *sl = strrchr(dir, '/');
    if (sl && sl != dir) {
        *sl = 0;
        SDFs.mkdir(dir); // SdFat creates missing parents
    }
    s_names.f = SDFs.open(s_names.tmp, O_WRONLY | O_CREAT | O_TRUNC);
    if (!s_names.f) {
        namesHttp->end();
        namesClient->stop();
        s_names.failed++;
        return;
    }
    s_names.len = len;
    s_names.recv = 0;
    s_names.lastData = millis();
    s_names.open = true;
}

// A whole region: fetch its list of squares ("lat lon" per line, ~12KB) into memory, nearest first.
// Small enough to take in one go, so it is one blocking request rather than a streamed file.
void namesFetchList(void)
{
    s_names.listPending = false;
    if (!namesClient) {
        tdeck_tls_reserve_release();
        namesClient = new WiFiClientSecure();
        namesClient->setInsecure();
        namesClient->setHandshakeTimeout(15);
    }
    if (!namesHttp) {
        namesHttp = new HTTPClient();
        namesHttp->setReuse(true);
        namesHttp->setConnectTimeout(8000);
        namesHttp->setTimeout(8000);
    }
    char url[96];
    snprintf(url, sizeof(url), "%s%s", kNamesBase, s_names.listRel);
    const int kMaxList = 64 * 1024;
    char *text = nullptr;
    int got = 0;
    if (namesHttp->begin(*namesClient, url) && namesHttp->GET() == HTTP_CODE_OK) {
        const int len = namesHttp->getSize();
        if (len > 0 && len < kMaxList && (text = (char *)heap_caps_malloc(len + 1, MALLOC_CAP_SPIRAM))) {
            WiFiClient *st = namesHttp->getStreamPtr();
            const uint32_t t0 = millis();
            while (got < len && millis() - t0 < 8000) {
                const int avail = st->available();
                if (avail <= 0) {
                    delay(5);
                    continue;
                }
                const int r = st->read((uint8_t *)text + got, (avail < len - got) ? avail : len - got);
                if (r > 0)
                    got += r;
            }
            if (got != len)
                got = 0;
            text[got] = 0;
        }
    }
    namesHttp->end();
    if (!got) {
        namesClient->stop();
        if (text)
            heap_caps_free(text);
        ILOG_WARN("names: could not fetch %s", s_names.listRel);
        s_names.listFailed = true;
        namesFinish();
        return;
    }
    int lines = 0;
    for (int i = 0; i < got; i++)
        if (text[i] == '\n')
            lines++;
    s_names.cells = (NamesCell *)heap_caps_malloc(sizeof(NamesCell) * (lines + 1), MALLOC_CAP_SPIRAM);
    s_names.ncells = 0;
    if (s_names.cells) {
        char *p = text;
        while (*p && s_names.ncells <= lines) {
            char *e = nullptr;
            const long la = strtol(p, &e, 10);
            if (e == p)
                break;
            p = e;
            const long lo = strtol(p, &e, 10);
            if (e == p)
                break;
            p = e;
            if (la >= -90 && la <= 89 && lo >= -180 && lo <= 179)
                s_names.cells[s_names.ncells++] = {(int16_t)la, (int16_t)lo};
            while (*p == '\r' || *p == '\n' || *p == ' ')
                p++;
        }
        namesSortCells();
    }
    heap_caps_free(text);
    s_names.total = (uint16_t)(s_names.ncells + 1); // + cities.tnm
    if (!s_names.ncells) {
        s_names.listFailed = true;
        namesFinish();
    }
}

// Move what arrives from the connection to the card for up to ~30ms, then give the screen its
// turn. Reading only what happened to be waiting, once per 50ms tick, let the connection sit idle
// with its small receive window full for most of every tick.
void namesStream(void)
{
    WiFiClient *st = namesHttp->getStreamPtr();
    int moved = 0;
    const uint32_t t0 = millis();
    while (st && s_names.recv < s_names.len && moved < 65536 && millis() - t0 < 30) {
        const int avail = st->available();
        if (avail <= 0) {
            if (!st->connected())
                break;
            delay(1);
            continue;
        }
        int want = s_names.len - s_names.recv;
        if (want > avail)
            want = avail;
        if (want > 4096)
            want = 4096;
        const int r = st->read(s_names.buf, want);
        if (r <= 0)
            break;
        if (s_names.f.write(s_names.buf, r) != (size_t)r) {
            namesEnd(false); // card full or pulled
            return;
        }
        s_names.recv += r;
        moved += r;
    }
    if (s_names.recv >= s_names.len) {
        namesEnd(true);
        return;
    }
    if (moved)
        s_names.lastData = millis();
    else if (!st || !st->connected() || millis() - s_names.lastData > 10000) {
        ILOG_WARN("names: %s stopped at %d of %d bytes", s_names.path, s_names.recv, s_names.len);
        namesEnd(false);
    }
}

// One step of the place-name phase. True while it is still going (the tiles wait for it).
bool namesStep(void)
{
    if (!s_names.active)
        return false;
    if (s_names.open) {
        namesStream();
        return true;
    }
    if (s_names.listPending) {
        namesFetchList();
        return s_names.active;
    }
    for (int skip = 0; skip < 24; skip++) { // squares already on the card cost a directory lookup each
        char rel[24];
        if (s_names.next < s_names.ncells) {
            const NamesCell &c = s_names.cells[s_names.next++];
            snprintf(rel, sizeof(rel), "%d/%d.tnm", c.la, c.lo);
        } else if (!s_names.citiesChecked) {
            s_names.citiesChecked = true; // last: the biggest file, and the least local
            strcpy(rel, "cities.tnm");
        } else {
            namesFinish();
            return false;
        }
        char path[40];
        snprintf(path, sizeof(path), "/names/%s", rel);
        if (SDFs.exists(path)) {
            s_names.had++;
            continue;
        }
        namesBegin(rel);
        return true;
    }
    return true;
}
#endif // ARDUINO_ARCH_ESP32
} // namespace

// Switch the Maps app to a tile style (a folder under /maps). Reads the style's
// optional .format (jpg/png, default png) and .url (browse-fill server) files, so a
// downloaded style Just Works. persist=true remembers it across reboots.
// ---------------------------------------------------------------------------------------
// COVERAGE HEATMAP OVERLAY
//
// One translucent square per recorded grid cell, coloured by the best signal seen there. Green
// where the mesh is strong, red where it barely reaches, and nothing at all where no packet has
// ever been heard - which is itself the answer to "does it reach here".
//
// ⭐ A FIXED POOL OF PLAIN RECTANGLES, NOT ONE OBJECT PER CELL. The grid holds up to 6000 cells
// and LVGL will not thank you for 6000 objects - the node markers needed a layer of their own at
// 121. At most kCovPool are ever on screen and cells past that are skipped, because a heatmap of
// 120 squares instead of 130 reads identically and one that stutters does not. The rectangles
// are created once and reused, so panning re-positions instead of reallocating.
//
// ⚠ REFRESHED FROM THE POLL WITH A CHANGE CHECK, NOT FROM THE REDRAW CALL SITES. At least
// seven places move or redraw this map; hooking them is how you get an overlay that is right on
// six and quietly stale on the seventh. Comparing centre, zoom and cell count costs nothing and
// cannot be forgotten.
static const int kCovPool = 120;

// ⛔ SYNTHETIC COVERAGE, for proving the overlay draws. See tdeck_coverage_inject().
//
// The heatmap had never been looked at on a screen, because seeing it needs a survey and a survey
// needs driving around - so the first person to discover it was broken would have been Jake,
// after a wasted trip. This lays a 5x5 grid of cells on the map's CURRENT centre (guaranteed on
// screen, whatever he last panned to) stepping through the whole SNR range, so every colour band
// and the cell geometry can be checked at a desk.
//
// The pattern is deliberately a diagonal ramp rather than random: a gradient that runs the wrong
// way, or cells half a cell out of place, are both obvious in a photograph and neither would be
// obvious in noise.
void TFTView_320x240::coverageTestFill(void)
{
    if (!userMap) {
        LOG_INFO("coverage: Maps app has not been opened this boot, so there is no map to fill against");
        return;
    }
    float clat = 0, clon = 0;
    userMap->getCenter(clat, clon);
    const int32_t lat0 = (int32_t)lroundf(clat * 1e7f);
    const int32_t lon0 = (int32_t)lroundf(clon * 1e7f);
    const int32_t step = 4096; // one cell, matching kCellShift in TDeckCoverage.cpp

    for (int row = -2; row <= 2; row++) {
        for (int col = -2; col <= 2; col++) {
            // -18 dB in the bottom-left to +9 dB in the top-right, crossing every colour band.
            const float snr = -18.0f + ((row + 2) + (col + 2)) * 27.0f / 8.0f;
            tdeck_coverage_inject(lat0 + row * step, lon0 + col * step, (int)lroundf(snr * 4.0f),
                                  -120 + (int)((snr + 20.0f) * 2.0f));
        }
    }
    coverage_overlay_on = true;
    refreshCoverageOverlay();
    LOG_INFO("coverage: 25 SYNTHETIC cells at %.5f,%.5f - nothing will be saved until @@cov clear", clat, clon);
}

// ⛔ userMap, NOT map. THIS IS WHY THE HEATMAP NEVER WORKED.
//
// There are two MapPanels on this device: `map` is the mesh map on the Meshtastic screen, and
// `userMap` is the Maps app. This function drew into maps_marker_layer - a child of maps_screen,
// so the MAPS APP - while asking `map` where things were. Two different maps, at two different
// centres and zooms, and on a boot where the mesh map had never been opened `map` is null and
// the whole overlay silently returned.
//
// Found 2026-09-24 by trying to photograph it. It had never once been looked at on a screen,
// because looking at it needs a survey - so this would have been discovered by a user, after
// driving around collecting data that then drew in the wrong place or not at all.
// Verifying the thing you cannot easily verify is exactly where the bugs are.
void TFTView_320x240::refreshCoverageOverlay(void)
{
    if (!userMap || !maps_marker_layer)
        return;

    const int cells = tdeck_coverage_count();
    float clat = 0, clon = 0;
    userMap->getCenter(clat, clon);
    const uint8_t zoom = MapTileSettings::getZoomLevel();

    static float lastLat = 1e9f, lastLon = 1e9f;
    static uint8_t lastZoom = 255;
    static int lastCells = -1;
    static bool lastShown = false;
    const bool show = coverage_overlay_on && cells > 0;
    if (show == lastShown && clat == lastLat && clon == lastLon && zoom == lastZoom && cells == lastCells)
        return; // nothing moved and nothing new arrived
    lastLat = clat;
    lastLon = clon;
    lastZoom = zoom;
    lastCells = cells;
    lastShown = show;

    if (!coverage_cells && show)
        coverage_cells = (lv_obj_t **)heap_caps_calloc(kCovPool, sizeof(lv_obj_t *), MALLOC_CAP_SPIRAM);
    if (coverage_cells && !coverage_cells[0] && show) {
        for (int i = 0; i < kCovPool; i++) {
            lv_obj_t *r = lv_obj_create(maps_marker_layer);
            lv_obj_remove_style_all(r);
            lv_obj_clear_flag(r, (lv_obj_flag_t)(LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE));
            lv_obj_set_style_bg_opa(r, 110, LV_PART_MAIN); // see the map through it
            lv_obj_add_flag(r, LV_OBJ_FLAG_HIDDEN);
            coverage_cells[i] = r;
        }
    }
    if (!coverage_cells || !coverage_cells[0])
        return;
    if (!show) {
        for (int i = 0; i < kCovPool; i++)
            lv_obj_add_flag(coverage_cells[i], LV_OBJ_FLAG_HIDDEN);
        return;
    }

    // How big is one grid cell on screen at this zoom? MEASURED, not derived: ask the map where
    // two points one cell apart land. That stays correct through the Mercator stretch and
    // through any future change to the cell size, which a hand-computed constant would not.
    const int32_t kCellUnits = 4096; // must match kCellShift in TDeckCoverage.cpp (1 << 12)
    int16_t ax = 0, ay = 0, bx = 0, by = 0;
    userMap->geoToScreen(clat, clon, ax, ay);
    userMap->geoToScreen(clat - kCellUnits / 1e7f, clon + kCellUnits / 1e7f, bx, by);
    int w = bx - ax, h = by - ay;
    if (w < 2)
        w = 2;
    if (h < 2)
        h = 2;
    if (w > 120)
        w = 120;
    if (h > 120)
        h = 120;

    int used = 0;
    for (int i = 0; i < cells && used < kCovPool; i++) {
        int32_t la = 0, lo = 0;
        int q = 0, rssi = 0, n = 0;
        if (!tdeck_coverage_cell(i, &la, &lo, &q, &rssi, &n))
            continue;
        int16_t x = 0, y = 0;
        if (!userMap->geoToScreen(la / 1e7f, lo / 1e7f, x, y))
            continue; // off screen
        const float snr = q / 4.0f;
        // LoRa SNR runs from roughly -20 (barely decodable) to +10 (right beside it).
        uint32_t colour;
        if (snr >= 5)
            colour = 0x30d158; // green: strong
        else if (snr >= 0)
            colour = 0x9ede3a;
        else if (snr >= -5)
            colour = 0xffd60a; // yellow
        else if (snr >= -10)
            colour = 0xff9f0a; // orange
        else
            colour = 0xff453a; // red: marginal
        lv_obj_t *r = coverage_cells[used++];
        lv_obj_set_pos(r, x - w / 2, y - h / 2);
        lv_obj_set_size(r, w, h);
        lv_obj_set_style_bg_color(r, lv_color_hex(colour), LV_PART_MAIN);
        lv_obj_clear_flag(r, LV_OBJ_FLAG_HIDDEN);
    }
    for (int i = used; i < kCovPool; i++)
        lv_obj_add_flag(coverage_cells[i], LV_OBJ_FLAG_HIDDEN);
}

void TFTView_320x240::mapsApplyStyle(const char *style, bool persist)
{
    MapTileSettings::setTileStyle(style);

    char fmt[8] = "png";
    {
        char path[104];
        snprintf(path, sizeof(path), "%s/%s/.format", MapTileSettings::getPrefix(), style);
        FsFile f = SDFs.open(path, O_RDONLY);
        if (f) {
            int n = f.read((uint8_t *)fmt, sizeof(fmt) - 1);
            if (n > 0) {
                fmt[n] = 0;
                for (char *c = fmt; *c; c++) {
                    if (*c == '\r' || *c == '\n') {
                        *c = 0;
                        break;
                    }
                }
            }
            f.close();
        }
    }
    if (!fmt[0])
        strcpy(fmt, "png");
    MapTileSettings::setTileFormat(fmt);

    // browse-fill: point the backup fetcher at this style's own server, exactly like
    // the mesh map's style dropdown does. No .url file = no fetching, no SD writes.
    std::string url = sdCard ? sdCard->getUrlProvider(MapTileSettings::getPrefix(), style) : std::string{};
    if (!url.empty()) {
        std::string provider = std::string("URL: ") + style;
        int entry = TileProvider::addTemplate(provider, url);
        TileProvider::selectTemplate(entry);
    }
    MapTileSettings::setSaveOK(!url.empty());

    // Show the credit for whichever source these tiles came from.
    if (maps_credit_label) {
        const char *credit = "";
        for (size_t i = 0; i < sizeof(kMapDlSources) / sizeof(kMapDlSources[0]); i++) {
            if (!strcmp(kMapDlSources[i].folder, style)) {
                credit = kMapDlSources[i].credit;
                break;
            }
        }
        lv_label_set_text(maps_credit_label, credit);
    }

    if (persist) {
        strncpy(db.uiConfig.map_data.style, style, sizeof(db.uiConfig.map_data.style) - 1);
        db.uiConfig.map_data.style[sizeof(db.uiConfig.map_data.style) - 1] = 0;
        db.uiConfig.has_map_data = true;
        controller->storeUIConfig(db.uiConfig);
    }

    if (userMap)
        userMap->setZoom(MapTileSettings::getZoomLevel()); // re-center + full tile rebuild
    meshMapStale = true; // the mesh map shares this state; it re-syncs on next load
}

void TFTView_320x240::closeMapsMenu(void)
{
    if (maps_style_ovl) {
        // Async: every row in this menu closes it from inside its own click handler, and deleting
        // the parent of the object whose event is running is the shape that has frozen this device
        // before. Nulled at once, so the menu can be reopened straight away.
        lv_obj_delete_async(maps_style_ovl);
        maps_style_ovl = nullptr;
    }
}

namespace {
// One row of the Maps settings: a full-width button with its text on the left.
lv_obj_t *mapsMenuRow(lv_obj_t *parent, const char *txt, uint32_t color, lv_event_cb_t cb, void *ud)
{
    lv_obj_t *b = lv_btn_create(parent);
    lv_obj_set_width(b, LV_PCT(100));
    lv_obj_set_height(b, 34);
    lv_obj_set_style_bg_color(b, lv_color_hex(0x2c2c2e), LV_PART_MAIN);
    lv_obj_set_style_radius(b, 8, LV_PART_MAIN);
    lv_obj_t *l = lv_label_create(b);
    lv_label_set_text(l, txt);
    lv_obj_set_style_text_color(l, lv_color_hex(color), LV_PART_MAIN);
    lv_obj_set_width(l, LV_PCT(100));
    lv_label_set_long_mode(l, LV_LABEL_LONG_DOT);
    tui_one_line(l); // LONG_DOT needs a pinned height - see TuiLabel.h
    lv_obj_align(l, LV_ALIGN_LEFT_MID, 2, 0);
    lv_obj_add_event_cb(b, cb, LV_EVENT_CLICKED, ud);
    return b;
}

} // namespace

// Close the menu and build it again once this click is over, so a switch shows its new value.
void TFTView_320x240::mapsMenuReopen(void)
{
    closeMapsMenu();
    lv_async_call([](void *) { THIS->openMapsMenu(); }, nullptr);
}

// The empty overlay the settings and the style list both fill: titled, and scrolling when it has
// more rows than the screen has room for.
lv_obj_t *TFTView_320x240::mapsMenuShell(const char *title)
{
    maps_style_ovl = lv_obj_create(maps_screen);
    lv_obj_set_size(maps_style_ovl, 292, 228);
    lv_obj_center(maps_style_ovl);
    lv_obj_set_style_bg_color(maps_style_ovl, lv_color_hex(0x1c1c1e), LV_PART_MAIN);
    lv_obj_set_style_border_color(maps_style_ovl, lv_color_hex(0x3a3a3c), LV_PART_MAIN);
    lv_obj_set_style_radius(maps_style_ovl, 12, LV_PART_MAIN);
    lv_obj_set_flex_flow(maps_style_ovl, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_all(maps_style_ovl, 8, LV_PART_MAIN);
    lv_obj_set_style_pad_row(maps_style_ovl, 5, LV_PART_MAIN);
    lv_obj_set_scroll_dir(maps_style_ovl, LV_DIR_VER);
    lv_obj_t *t = lv_label_create(maps_style_ovl);
    lv_label_set_text(t, title);
    lv_obj_set_style_text_color(t, lv_color_hex(0x8e8e93), LV_PART_MAIN);
    return maps_style_ovl;
}

// The cog. Jake, 2026-09-30: "that settings gear on the bottom right, open more of a menu, with
// style being an option, offline downloader being an option, units, starting position (if there is
// no lock) and any other settings you think".
void TFTView_320x240::openMapsMenu(void)
{
    if (!maps_screen || maps_style_ovl)
        return;
    lv_obj_t *m = mapsMenuShell("Map settings");
    char txt[64];

    // Map style: which folder of tiles. Its own list, because a card can hold several.
    {
        char cur[28];
        strncpy(cur, MapTileSettings::getTileStyle(), sizeof(cur) - 1);
        cur[sizeof(cur) - 1] = 0;
        const size_t cl = strlen(cur);
        if (cl && cur[cl - 1] == '/')
            cur[cl - 1] = 0;
        snprintf(txt, sizeof(txt), "Map style: %s", cur[0] ? cur : "none");
        mapsMenuRow(m, txt, 0xffffff,
                    [](lv_event_t *) {
                        THIS->closeMapsMenu();
                        lv_async_call([](void *) { THIS->openMapsStyleMenu(); }, nullptr);
                    },
                    NULL);
    }

    // Offline: the tiles for what is on screen, and now its place names with them.
    mapsMenuRow(m, mapdl_running ? "Download: see progress..." : "Download this area...", 0x30d158,
                [](lv_event_t *) {
                    if (!THIS->mapdl_running)
                        THIS->mapdl_names_mode = 0;
                    THIS->closeMapsMenu();
                    // Async: this switches screens, which unloads the one this menu lives on.
                    lv_async_call([](void *) { THIS->openMapDownload(); }, nullptr);
                },
                NULL);

    // Place names on their own, for search - for a card that already has its maps.
    mapsMenuRow(m, "Place names for search...", 0x30d158,
                [](lv_event_t *) {
                    THIS->closeMapsMenu();
                    lv_async_call([](void *) { THIS->openNamesMenu(); }, nullptr);
                },
                NULL);

    // Units. The device has ONE switch for this (the weather's F/C is the same one), so it says
    // so rather than letting the map disagree with everything else.
    snprintf(txt, sizeof(txt), "Units: %s", mapsMetric() ? "km and metres" : "miles and feet");
    mapsMenuRow(m, txt, 0xffffff,
                [](lv_event_t *) {
                    const bool metric = !THIS->mapsMetric();
                    tdeck_units_set_metric(metric); // saved by the main loop
                    THIS->db.config.display.units = metric ? meshtastic_Config_DisplayConfig_DisplayUnits_METRIC
                                                           : meshtastic_Config_DisplayConfig_DisplayUnits_IMPERIAL;
                    THIS->mapsMenuReopen();
                },
                NULL);

    // Starting position when there is no GPS fix.
    const bool homeSet = db.uiConfig.map_data.has_home;
    snprintf(txt, sizeof(txt), "No GPS fix: open at %s",
             mapsStartMode == 0 ? "last view" : (homeSet ? "home" : "home (not set)"));
    mapsMenuRow(m, txt, 0xffffff,
                [](lv_event_t *) {
                    THIS->mapsStartMode = THIS->mapsStartMode ? 0 : 1;
                    THIS->savePins();
                    THIS->mapsMenuReopen();
                },
                NULL);
    mapsMenuRow(m, "Set home to this spot", 0xffffff,
                [](lv_event_t *) {
                    if (!THIS->userMap)
                        return;
                    float la = 0, lo = 0;
                    THIS->userMap->getCenter(la, lo);
                    THIS->db.uiConfig.has_map_data = true;
                    THIS->db.uiConfig.map_data.has_home = true;
                    THIS->db.uiConfig.map_data.home.latitude = (int32_t)(la * 1e7f);
                    THIS->db.uiConfig.map_data.home.longitude = (int32_t)(lo * 1e7f);
                    THIS->db.uiConfig.map_data.home.zoom = MapTileSettings::getZoomLevel();
                    THIS->controller->storeUIConfig(THIS->db.uiConfig);
                    // Setting a home is asking to start there, so say that is what happens now.
                    THIS->mapsStartMode = 1;
                    THIS->savePins();
                    THIS->closeMapsMenu();
                    THIS->mapsShowNotice("Home set - with no GPS fix, Maps opens here");
                },
                NULL);

    snprintf(txt, sizeof(txt), "Nodes on map: %s", showNodesOnUserMap ? "ON" : "off");
    mapsMenuRow(m, txt, showNodesOnUserMap ? 0x30d158 : 0x8e8e93,
                [](lv_event_t *) {
                    THIS->setShowNodesOnUserMap(!THIS->showNodesOnUserMap);
                    THIS->mapsMenuReopen();
                },
                NULL);

    // Coverage mapper. Two rows, deliberately separate: you want to record on a drive without the
    // overlay cluttering the map, and to study it afterwards without still recording.
    snprintf(txt, sizeof(txt), "Record coverage: %s", tdeck_coverage_enabled() ? "ON" : "off");
    mapsMenuRow(m, txt, tdeck_coverage_enabled() ? 0x30d158 : 0x8e8e93,
                [](lv_event_t *) {
                    tdeck_coverage_set_enabled(!tdeck_coverage_enabled());
                    THIS->mapsMenuReopen();
                },
                NULL);
    snprintf(txt, sizeof(txt), "Show coverage (%d): %s", tdeck_coverage_count(), coverage_overlay_on ? "ON" : "off");
    mapsMenuRow(m, txt, coverage_overlay_on ? 0x30d158 : 0x8e8e93,
                [](lv_event_t *) {
                    THIS->coverage_overlay_on = !THIS->coverage_overlay_on;
                    if (THIS->coverage_overlay_on)
                        tdeck_coverage_load(); // a survey may be on the card from a previous session
                    THIS->mapsMenuReopen();
                },
                NULL);

    if (foundActive)
        mapsMenuRow(m, "Clear the search marker", 0xffd60a,
                    [](lv_event_t *) {
                        THIS->clearFoundMarker();
                        THIS->closeMapsMenu();
                    },
                    NULL);

    mapsMenuRow(m, "Close", 0x8e8e93, [](lv_event_t *) { THIS->closeMapsMenu(); }, NULL);
}

// Gear > Place names for search: where to get them for. Downloads run on the map download screen.
void TFTView_320x240::openNamesMenu(void)
{
    if (!maps_screen || maps_style_ovl)
        return;
    if (mapdl_running) { // one download at a time: show the one that is going
        openMapDownload();
        return;
    }
    lv_obj_t *m = mapsMenuShell("Place names for search");
    auto choose = [](lv_event_t *e) {
        THIS->mapdl_names_mode = (uint8_t)(uintptr_t)lv_event_get_user_data(e);
        THIS->closeMapsMenu();
        lv_async_call([](void *) { THIS->openMapDownload(); }, nullptr); // it switches screens
    };
    mapsMenuRow(m, mapsMetric() ? "Near the map (150 km)" : "Near the map (100 miles)", 0xffffff, choose,
                (void *)(uintptr_t)1);
    mapsMenuRow(m, "All of the USA  (70 MB)", 0xffffff, choose, (void *)(uintptr_t)2);
    mapsMenuRow(m, "All of Europe  (130 MB)", 0xffffff, choose, (void *)(uintptr_t)3);
    lv_obj_t *note = lv_label_create(m);
    lv_label_set_text(note, "Over Wi-Fi. Areas already on the card\nare skipped, so it can stop and carry\non later. Download this area brings\nthem too, along with the map.");
    lv_obj_set_style_text_font(note, &ui_font_montserrat_12, LV_PART_MAIN);
    lv_obj_set_style_text_color(note, lv_color_hex(0x8e8e93), LV_PART_MAIN);
    mapsMenuRow(m, "Back", 0x8e8e93, [](lv_event_t *) { THIS->mapsMenuReopen(); }, NULL);
}

// Gear > Map style: one row per style folder on the card.
void TFTView_320x240::openMapsStyleMenu(void)
{
    if (!maps_screen || maps_style_ovl)
        return;
    lv_obj_t *m = mapsMenuShell("Map style");

    static char styleNames[6][24]; // callback user_data must outlive this function
    int i = 0;
    if (sdCard) {
        std::set<std::string> styles = sdCard->loadMapStyles(MapTileSettings::getPrefix());
        for (auto &s : styles) {
            if (i >= 6)
                break;
            strncpy(styleNames[i], s.c_str(), sizeof(styleNames[0]) - 1);
            styleNames[i][sizeof(styleNames[0]) - 1] = 0;
            char withSlash[26];
            snprintf(withSlash, sizeof(withSlash), "%s/", styleNames[i]);
            bool current = (strcmp(withSlash, MapTileSettings::getTileStyle()) == 0);
            // known downloadable sources get a region prefix so people know coverage
            const char *region = "";
            for (auto &s : kMapDlSources) {
                if (strcmp(styleNames[i], s.folder) == 0) {
                    region = s.label; // starts with "(US) " / "(EU) " — use just that bit
                    break;
                }
            }
            char pre[8] = "";
            if (region[0] == '(') {
                const char *close = strchr(region, ')');
                if (close && (size_t)(close - region) + 2 < sizeof(pre)) {
                    memcpy(pre, region, close - region + 1);
                    pre[close - region + 1] = ' ';
                    pre[close - region + 2] = 0;
                }
            }
            // The one in use is green and says so. It used to carry LV_SYMBOL_OK, but this build's
            // font has no symbol glyphs, so the tick drew as nothing and every row looked the same.
            char lbl[48];
            snprintf(lbl, sizeof(lbl), "%s%s%s", pre, styleNames[i], current ? "  - in use" : "");
            mapsMenuRow(m, lbl, current ? 0x30d158 : 0xffffff,
                        [](lv_event_t *e) {
                            const char *style = (const char *)lv_event_get_user_data(e);
                            THIS->closeMapsMenu();
                            THIS->mapsApplyStyle(style, true);
                            char msg[40];
                            snprintf(msg, sizeof(msg), "map: %s", style);
                            THIS->mapsShowNotice(msg);
                        },
                        styleNames[i]);
            i++;
        }
    }
    if (i == 0) {
        // ⛔ DO NOT SAY "no styles found on card" WHEN THE READ FAILED. Jake hit this: the card
        // was fine and full of maps, but a read at a busy moment came back empty and the app
        // told him his card had nothing on it. A restart "fixed" it, which is the tell - the
        // card never changed, only our ability to read it that instant did.
        const bool readFailed = !sdCard || sdCard->cardType() == ISdCard::eNone || tdeckMapStyleScanFailed();
        lv_obj_t *none = lv_label_create(m);
        lv_label_set_text(none, readFailed ? "couldn't read the card" : "no map styles on card");
        lv_obj_set_style_text_color(none, lv_color_hex(readFailed ? 0xff9f0a : 0x8e8e93), LV_PART_MAIN);
        if (readFailed) {
            // One tap to recover, instead of a reboot. Re-mounts the card and reopens the list.
            mapsMenuRow(m, "Retry card", 0xffffff,
                        [](lv_event_t *) {
                            THIS->closeMapsMenu();
                            // Async: updateSDCard() deletes and rebuilds the card object, and
                            // reopening builds a new overlay - neither belongs inside the event
                            // handler of the overlay being destroyed.
                            lv_async_call(
                                [](void *) {
                                    THIS->updateSDCard();
                                    THIS->mapsStyleInited = false; // let the style restore run again
                                    THIS->mapsInitTileStyle();
                                    THIS->openMapsStyleMenu();
                                },
                                nullptr);
                        },
                        NULL);
        }
    }
    mapsMenuRow(m, "Back", 0x8e8e93, [](lv_event_t *) { THIS->mapsMenuReopen(); }, NULL);
}

// Leaving Maps: note where it was, for "No GPS fix: open at last view". Written to the card only
// when it actually moved, so flicking in and out of the app does not rewrite the pins file.
void TFTView_320x240::mapsRememberView(void)
{
    if (!userMap)
        return;
    float la = 0, lo = 0;
    userMap->getCenter(la, lo);
    const uint8_t z = MapTileSettings::getZoomLevel();
    if (la < -85 || la > 85 || lo < -180 || lo > 180)
        return;
    const bool moved = !mapsLastValid || fabsf(la - mapsLastLat) > 0.0005f || fabsf(lo - mapsLastLon) > 0.0005f ||
                       z != mapsLastZoom;
    mapsLastLat = la;
    mapsLastLon = lo;
    mapsLastZoom = z;
    mapsLastValid = true;
    if (moved)
        savePins();
}

uint32_t TFTView_320x240::mapdlCountTiles(uint8_t zmin, uint8_t zmax) const
{
    uint32_t total = 0;
    for (uint8_t z = zmin; z <= zmax; z++) {
        uint32_t x0, x1, y0, y1;
        boxTiles(mapdl_latN, mapdl_latS, mapdl_lonW, mapdl_lonE, z, x0, x1, y0, y1);
        total += (x1 - x0 + 1) * (y1 - y0 + 1);
    }
    return total;
}

void TFTView_320x240::mapdlUpdateEstimate(void)
{
    if (!mapdl_screen || mapdl_running)
        return;
    mapdl_zmin = 1 + (uint8_t)lv_dropdown_get_selected(mapdl_zmin_dd);
    mapdl_zmax = 1 + (uint8_t)lv_dropdown_get_selected(mapdl_zmax_dd);
    if (mapdl_zmax < mapdl_zmin) { // keep the range sane instead of erroring
        mapdl_zmax = mapdl_zmin;
        lv_dropdown_set_selected(mapdl_zmax_dd, mapdl_zmax - 1);
    }
    uint32_t tiles = mapdlCountTiles(mapdl_zmin, mapdl_zmax);
    uint32_t mb10 = tiles * mapdlSrc().estKB / 102; // per-source typical KB/tile, shown in tenths of MB
    uint32_t mins = tiles / 180 + 1;                // ~3 tiles/s
    const int sq = namesSquareCount(mapdl_latN, mapdl_latS, mapdl_lonW, mapdl_lonE);
    char nb[48];
    if (sq <= kNamesMaxSquares)
        snprintf(nb, sizeof(nb), "\n+ place names (%d square%s)", sq, sq == 1 ? "" : "s");
    else
        snprintf(nb, sizeof(nb), "\nToo wide for place names");
    char buf[128];
    snprintf(buf, sizeof(buf), "%lu tiles  ~%lu.%lu MB  ~%lu min%s", (unsigned long)tiles, (unsigned long)(mb10 / 10),
             (unsigned long)(mb10 % 10), (unsigned long)mins, nb);
    lv_label_set_text(mapdl_status, buf);
}

// The download-area screen. The box is whatever the map was showing when this opened.
void TFTView_320x240::openMapDownload(void)
{
#ifdef ARDUINO_ARCH_ESP32
    if (!mapdl_running && userMap && maps_map_container) {
        float clat = 0, clon = 0;
        userMap->getCenter(clat, clon);
        uint8_t z = MapTileSettings::getZoomLevel();
        float xt = lon2tx(clon, z), yt = lat2ty(clat, z);
        float halfX = lv_obj_get_width(maps_map_container) / 2.0f / 256.0f;
        float halfY = lv_obj_get_height(maps_map_container) / 2.0f / 256.0f;
        mapdl_lonW = tx2lon(xt - halfX, z);
        mapdl_lonE = tx2lon(xt + halfX, z);
        mapdl_latN = ty2lat(yt - halfY, z);
        mapdl_latS = ty2lat(yt + halfY, z);
    }

    if (!mapdl_screen) {
        mapdl_screen = lv_obj_create(NULL);
        lv_obj_set_style_bg_color(mapdl_screen, lv_color_hex(0x000000), LV_PART_MAIN);
        lv_obj_clear_flag(mapdl_screen, LV_OBJ_FLAG_SCROLLABLE);

        mapdl_title = lv_label_create(mapdl_screen);
        lv_label_set_text(mapdl_title, "Download map area");
        lv_obj_set_style_text_color(mapdl_title, lv_color_hex(0xffffff), LV_PART_MAIN);
        lv_obj_align(mapdl_title, LV_ALIGN_TOP_MID, 0, 4);

        mapdl_status = lv_label_create(mapdl_screen);
        // wrap + center so a long progress line stays on screen instead of running
        // off both edges
        lv_obj_set_width(mapdl_status, 296);
        lv_label_set_long_mode(mapdl_status, LV_LABEL_LONG_WRAP);
        lv_obj_set_style_text_align(mapdl_status, LV_TEXT_ALIGN_CENTER, LV_PART_MAIN);
        lv_obj_set_style_text_color(mapdl_status, lv_color_hex(0x30d158), LV_PART_MAIN);
        lv_obj_align(mapdl_status, LV_ALIGN_TOP_MID, 0, 26);
        lv_label_set_text(mapdl_status, "");

        // NOTE this screen is a fixed 320x240 budget: title 4-25, status 26-72 (2 lines
        // max), info 76-116 (two SHORT lines — this font fits ~26 chars in 300px and a
        // wrapped third line slides under the rows below; keep every info string short),
        // Source row 120-155, Detail row 158-193, buttons 196-234.
        mapdl_info = lv_label_create(mapdl_screen);
        lv_obj_set_width(mapdl_info, 300);
        lv_label_set_long_mode(mapdl_info, LV_LABEL_LONG_WRAP);
        lv_obj_set_style_text_color(mapdl_info, lv_color_hex(0x8e8e93), LV_PART_MAIN);
        lv_obj_align(mapdl_info, LV_ALIGN_TOP_LEFT, 12, 76);
        lv_label_set_text(mapdl_info, "Area = what the map shows.\nSleep is OK once started.");

        lv_obj_t *ls = lv_label_create(mapdl_screen);
        mapdl_opt_lbls[0] = ls;
        lv_label_set_text(ls, "Source:");
        lv_obj_set_style_text_color(ls, lv_color_hex(0xffffff), LV_PART_MAIN);
        lv_obj_align(ls, LV_ALIGN_TOP_LEFT, 12, 128);

        mapdl_src_dd = lv_dropdown_create(mapdl_screen);
        {
            std::string opts;
            for (size_t i = 0; i < sizeof(kMapDlSources) / sizeof(kMapDlSources[0]); i++) {
                if (i)
                    opts += "\n";
                opts += kMapDlSources[i].label;
            }
            lv_dropdown_set_options(mapdl_src_dd, opts.c_str());
        }
        lv_dropdown_set_selected(mapdl_src_dd, (uint32_t)s_mapdlSrcIdx);
        lv_obj_set_width(mapdl_src_dd, 210);
        lv_obj_align(mapdl_src_dd, LV_ALIGN_TOP_LEFT, 98, 120);
        lv_obj_add_event_cb(
            mapdl_src_dd,
            [](lv_event_t *e) {
                s_mapdlSrcIdx = (int)lv_dropdown_get_selected((lv_obj_t *)lv_event_get_target(e));
                // Sources have different ceilings (USGS stops at 16, TopPlusOpen goes to 18), so
                // the Detail lists are rebuilt for whichever one is now selected. Clamp the two
                // selections too: coming down from 18 to a 16-max source must not leave the
                // dropdown pointing past the end of its own list.
                if (THIS->mapdl_zmin_dd && THIS->mapdl_zmax_dd) {
                    uint8_t mx = mapdlSrc().maxZoom ? mapdlSrc().maxZoom : 18;
                    uint32_t zmin = lv_dropdown_get_selected(THIS->mapdl_zmin_dd);
                    uint32_t zmax = lv_dropdown_get_selected(THIS->mapdl_zmax_dd);
                    std::string opts = mapdlDetailOpts(mx);
                    lv_dropdown_set_options(THIS->mapdl_zmin_dd, opts.c_str());
                    lv_dropdown_set_options(THIS->mapdl_zmax_dd, opts.c_str());
                    lv_dropdown_set_selected(THIS->mapdl_zmin_dd, zmin < mx ? zmin : (uint32_t)(mx - 1));
                    lv_dropdown_set_selected(THIS->mapdl_zmax_dd, zmax < mx ? zmax : (uint32_t)(mx - 1));
                }
                THIS->mapdlUpdateEstimate();
            },
            LV_EVENT_VALUE_CHANGED, NULL);

        lv_obj_t *l1 = lv_label_create(mapdl_screen);
        mapdl_opt_lbls[1] = l1;
        lv_label_set_text(l1, "Detail:");
        lv_obj_set_style_text_color(l1, lv_color_hex(0xffffff), LV_PART_MAIN);
        lv_obj_align(l1, LV_ALIGN_TOP_LEFT, 12, 166);

        mapdl_zmin_dd = lv_dropdown_create(mapdl_screen);
        // 1-15: low zooms are nearly free (a handful of tiles) and give the zoomed-out
        // view, so the default range includes them all
        lv_dropdown_set_options(mapdl_zmin_dd, mapdlDetailOpts(mapdlSrc().maxZoom).c_str());
        lv_dropdown_set_selected(mapdl_zmin_dd, 0);
        lv_obj_set_width(mapdl_zmin_dd, 66);
        lv_obj_align(mapdl_zmin_dd, LV_ALIGN_TOP_LEFT, 98, 158);
        lv_obj_add_event_cb(
            mapdl_zmin_dd, [](lv_event_t *) { THIS->mapdlUpdateEstimate(); }, LV_EVENT_VALUE_CHANGED, NULL);

        lv_obj_t *l2 = lv_label_create(mapdl_screen);
        mapdl_opt_lbls[2] = l2;
        lv_label_set_text(l2, "to");
        lv_obj_set_style_text_color(l2, lv_color_hex(0xffffff), LV_PART_MAIN);
        lv_obj_align(l2, LV_ALIGN_TOP_LEFT, 172, 166);

        mapdl_zmax_dd = lv_dropdown_create(mapdl_screen);
        lv_dropdown_set_options(mapdl_zmax_dd, mapdlDetailOpts(mapdlSrc().maxZoom).c_str());
        // Default stays at 15. Each extra level is ~4x the tiles, so 18 is ~64x a 15 -
        // it's there when you want a small area in close detail, not as a default.
        lv_dropdown_set_selected(mapdl_zmax_dd, 14);
        lv_obj_set_width(mapdl_zmax_dd, 66);
        lv_obj_align(mapdl_zmax_dd, LV_ALIGN_TOP_LEFT, 198, 158);
        lv_obj_add_event_cb(
            mapdl_zmax_dd, [](lv_event_t *) { THIS->mapdlUpdateEstimate(); }, LV_EVENT_VALUE_CHANGED, NULL);

        mapdl_btn = lv_btn_create(mapdl_screen);
        lv_obj_set_size(mapdl_btn, 90, 38);
        lv_obj_set_style_bg_color(mapdl_btn, lv_color_hex(0x30d158), LV_PART_MAIN);
        lv_obj_align(mapdl_btn, LV_ALIGN_BOTTOM_LEFT, 12, -6);
        mapdl_btn_lbl = lv_label_create(mapdl_btn);
        lv_label_set_text(mapdl_btn_lbl, "Start");
        lv_obj_set_style_text_color(mapdl_btn_lbl, lv_color_hex(0x000000), LV_PART_MAIN);
        lv_obj_center(mapdl_btn_lbl);
        lv_obj_add_event_cb(
            mapdl_btn,
            [](lv_event_t *) {
                if (THIS->mapdl_running)
                    THIS->mapdlStop(false);
                else
                    THIS->mapdlStart();
            },
            LV_EVENT_CLICKED, NULL);

        mapdl_use_btn = lv_btn_create(mapdl_screen);
        // 90+120+70 wide + margins: all three bottom buttons coexist without overlap
        lv_obj_set_size(mapdl_use_btn, 120, 38);
        lv_obj_set_style_bg_color(mapdl_use_btn, lv_color_hex(0x0a84ff), LV_PART_MAIN);
        lv_obj_align(mapdl_use_btn, LV_ALIGN_BOTTOM_LEFT, 110, -6);
        lv_obj_t *ubl = lv_label_create(mapdl_use_btn);
        lv_label_set_text(ubl, "Use this map");
        lv_obj_set_style_text_color(ubl, lv_color_hex(0xffffff), LV_PART_MAIN);
        lv_obj_center(ubl);
        lv_obj_add_flag(mapdl_use_btn, LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_event_cb(
            mapdl_use_btn,
            [](lv_event_t *) {
                THIS->mapsApplyStyle(mapdlSrc().folder, true);
                THIS->openMaps();
            },
            LV_EVENT_CLICKED, NULL);

        lv_obj_t *back = lv_btn_create(mapdl_screen);
        lv_obj_set_size(back, 70, 38);
        lv_obj_set_style_bg_color(back, lv_color_hex(0x2c2c2e), LV_PART_MAIN);
        lv_obj_align(back, LV_ALIGN_BOTTOM_RIGHT, -10, -6);
        lv_obj_t *bl = lv_label_create(back);
        lv_label_set_text(bl, "Back");
        lv_obj_set_style_text_color(bl, lv_color_hex(0xffffff), LV_PART_MAIN);
        lv_obj_center(bl);
        // Back just leaves the screen — a running download keeps going headless.
        lv_obj_add_event_cb(
            back, [](lv_event_t *) { THIS->openMaps(); }, LV_EVENT_CLICKED, NULL);
    }

    lv_screen_load_anim(mapdl_screen, LV_SCR_LOAD_ANIM_NONE, 0, 0, false);
    mapdlShowMode();
    if (mapdl_running) {
        lv_label_set_text(mapdl_btn_lbl, "Stop");
        lv_obj_add_flag(mapdl_use_btn, LV_OBJ_FLAG_HIDDEN);
    } else {
        lv_label_set_text(mapdl_btn_lbl, "Start");
        if (!mapdl_names_mode)
            mapdlUpdateEstimate();
    }
#endif // ARDUINO_ARCH_ESP32
}

// Map area, or place names on their own: the same screen, pump and Wi-Fi handling, minus the
// map-only controls. Sizes are from the published data (placenames/out/names/index.json,
// 2026-09-30); they only set expectations, nothing depends on them.
void TFTView_320x240::mapdlShowMode(void)
{
#ifdef ARDUINO_ARCH_ESP32
    if (!mapdl_screen)
        return;
    const bool namesOnly = mapdl_names_mode != 0;
    lv_label_set_text(mapdl_title, namesOnly ? "Download place names" : "Download map area");
    lv_obj_t *mapOnly[] = {mapdl_opt_lbls[0], mapdl_opt_lbls[1], mapdl_opt_lbls[2], mapdl_src_dd, mapdl_zmin_dd,
                           mapdl_zmax_dd};
    for (lv_obj_t *o : mapOnly) {
        if (!o)
            continue;
        if (namesOnly)
            lv_obj_add_flag(o, LV_OBJ_FLAG_HIDDEN);
        else
            lv_obj_clear_flag(o, LV_OBJ_FLAG_HIDDEN);
    }
    if (mapdl_running || !namesOnly)
        return;
    // Two SHORT lines each - see the layout note in openMapDownload.
    if (mapdl_names_mode == 1) {
        lv_label_set_text(mapdl_status, mapsMetric() ? "Place names for about 150 km\naround the middle of the map"
                                                     : "Place names for about 100 miles\naround the middle of the map");
        lv_label_set_text(mapdl_info, "Usually a few MB, a minute\nor two. Needs Wi-Fi.");
    } else if (mapdl_names_mode == 2) {
        lv_label_set_text(mapdl_status, "All of the USA: about 1,500\nareas, 70 MB on the card");
        lv_label_set_text(mapdl_info, "Nearest first. Stop any time;\nStart again carries on.");
    } else {
        lv_label_set_text(mapdl_status, "All of Europe: about 2,000\nareas, 130 MB on the card");
        lv_label_set_text(mapdl_info, "Nearest first. Stop any time;\nStart again carries on.");
    }
    lv_obj_add_flag(mapdl_use_btn, LV_OBJ_FLAG_HIDDEN);
#endif
}

void TFTView_320x240::mapdlStart(void)
{
#ifdef ARDUINO_ARCH_ESP32
    if (mapdl_running)
        return;
    mapdl_done = mapdl_failed = mapdl_skipped = 0;
    mapdl_total = 0;
    if (!mapdl_names_mode) {
        mapdl_zmin = 1 + (uint8_t)lv_dropdown_get_selected(mapdl_zmin_dd);
        mapdl_zmax = 1 + (uint8_t)lv_dropdown_get_selected(mapdl_zmax_dd);
        if (mapdl_zmax < mapdl_zmin)
            mapdl_zmax = mapdl_zmin;
        mapdl_total = mapdlCountTiles(mapdl_zmin, mapdl_zmax);
        mapdl_z = mapdl_zmin;
        uint32_t x0, x1, y0, y1;
        boxTiles(mapdl_latN, mapdl_latS, mapdl_lonW, mapdl_lonE, mapdl_z, x0, x1, y0, y1);
        mapdl_x = x0;
        mapdl_y = y0;
    }

    // WiFi: use it if it's already up, otherwise bring it up on-demand (fileshare pattern)
    bool already = tdeck_wifi_connected();
    mapdl_own_wifi = !already;
    mapdl_wifi_up = already;
    if (!already && !tdeck_wifi_connect_now(db.config.network.wifi_ssid, db.config.network.wifi_psk)) {
        lv_label_set_text(mapdl_status, "No Wi-Fi network saved");
        lv_label_set_text(mapdl_info, "Set one in Settings -> Wi-Fi,\nthen come back here.");
        return;
    }
    mapdl_deadline = lv_tick_get() + 25000;
    // Place names go first - small, and the search wants them. Which squares depends on the mode:
    // the map box, the squares around its middle, or a whole region's list from the website.
    namesReset();
    s_names.cLat = (mapdl_latN + mapdl_latS) / 2;
    s_names.cLon = (mapdl_lonW + mapdl_lonE) / 2;
    {
        bool ok = false;
        if (mapdl_names_mode == 0) {
            ok = namesSetBox(mapdl_latN, mapdl_latS, mapdl_lonW, mapdl_lonE);
            s_names.tooBig = !ok;
        } else if (mapdl_names_mode == 1) {
            ok = namesSetBox(s_names.cLat + 2, s_names.cLat - 2, s_names.cLon - 2, s_names.cLon + 2); // 5 x 5
        } else {
            strcpy(s_names.listRel, mapdl_names_mode == 2 ? "us.lst" : "eu.lst");
            s_names.listPending = ok = true;
        }
        if (ok) {
            s_names.buf = (uint8_t *)heap_caps_malloc(4096, MALLOC_CAP_SPIRAM);
            s_names.active = (s_names.buf != nullptr);
            s_names.total = (uint16_t)(s_names.ncells + 1); // + cities.tnm (a region's list sets its own)
        }
    }
    mapdl_running = true;
    // Two SHORT lines only — see the layout note in openMapDownload. Leaving this screen
    // currently stops the download (Jake hit this on 16.7); sleeping is safe, so say both.
    lv_label_set_text(mapdl_info, "Stay on this screen while\ndownloading. Sleep is OK.");
    lv_label_set_text(mapdl_btn_lbl, "Stop");
    lv_obj_add_flag(mapdl_use_btn, LV_OBJ_FLAG_HIDDEN);
    // lock the knobs while running — the cursor math depends on them
    if (mapdl_src_dd)
        lv_obj_add_state(mapdl_src_dd, LV_STATE_DISABLED);
    if (mapdl_zmin_dd)
        lv_obj_add_state(mapdl_zmin_dd, LV_STATE_DISABLED);
    if (mapdl_zmax_dd)
        lv_obj_add_state(mapdl_zmax_dd, LV_STATE_DISABLED);
    if (!already)
        lv_label_set_text(mapdl_status, "Turning Wi-Fi on...");

    if (!mapdl_names_mode)
        mapdlWriteMeta(); // style folder is self-describing even if we stop early

    if (!mapdl_timer)
        mapdl_timer = lv_timer_create([](lv_timer_t *) { THIS->mapdlPump(); }, 50, NULL);
#endif
}

void TFTView_320x240::mapdlStop(bool finished)
{
#ifdef ARDUINO_ARCH_ESP32
    if (mapdl_timer) {
        lv_timer_delete(mapdl_timer);
        mapdl_timer = nullptr;
    }
    namesFinish();          // a stop during the names phase: close the file, free that connection
    mapdlDropConnection();  // free the TLS heap (~45KB) the moment we're done with it
    if (mapdl_own_wifi && mapdl_wifi_up)
        tdeck_wifi_disconnect_now();
    if (mapdl_own_wifi && !mapdl_wifi_up)
        tdeck_wifi_disconnect_now(); // half-connected attempt: tear it down too
    mapdl_running = false;
    mapdl_wifi_up = false;
    if (mapdl_screen) {
        lv_label_set_text(mapdl_btn_lbl, "Start");
        if (mapdl_src_dd)
            lv_obj_remove_state(mapdl_src_dd, LV_STATE_DISABLED);
        if (mapdl_zmin_dd)
            lv_obj_remove_state(mapdl_zmin_dd, LV_STATE_DISABLED);
        if (mapdl_zmax_dd)
            lv_obj_remove_state(mapdl_zmax_dd, LV_STATE_DISABLED);
        char buf[96];
        if (finished)
            if (mapdl_failed && mapdlFail[0])
                snprintf(buf, sizeof(buf), "Done! %lu new, %lu had, %lu failed (%s)", (unsigned long)mapdl_done,
                         (unsigned long)mapdl_skipped, (unsigned long)mapdl_failed, mapdlFail);
            else
                snprintf(buf, sizeof(buf), "Done! %lu new, %lu had, %lu failed", (unsigned long)mapdl_done,
                         (unsigned long)mapdl_skipped, (unsigned long)mapdl_failed);
        else
            snprintf(buf, sizeof(buf), "Stopped at %lu of %lu tiles", (unsigned long)(mapdl_done + mapdl_skipped),
                     (unsigned long)mapdl_total);
        // short lines only - see the layout note in openMapDownload
        const char *info = "Progress is saved.\nStart continues it.";
        if (finished)
            info = s_names.tooBig                    ? "Saved. Too wide for place\nnames: Gear > Place names."
                   : (s_names.got || s_names.had)    ? "Saved, with place names.\nTap \"Use this map\"."
                   : s_names.failed                  ? "Saved. Place names failed:\nStart again to retry."
                                                     : "Saved to the card.\nTap \"Use this map\".";
        if (mapdl_names_mode) {
            // Place names on their own: count areas, not tiles.
            const unsigned seen = s_names.got + s_names.had + s_names.none + s_names.failed;
            if (s_names.listFailed)
                snprintf(buf, sizeof(buf), "Couldn't get the list of areas");
            else if (finished && s_names.failed)
                snprintf(buf, sizeof(buf), "Done: %u new, %u already here,\n%u failed", (unsigned)s_names.got,
                         (unsigned)s_names.had, (unsigned)s_names.failed);
            else if (finished)
                snprintf(buf, sizeof(buf), "Done: %u new, %u already here", (unsigned)s_names.got, (unsigned)s_names.had);
            else
                snprintf(buf, sizeof(buf), "Stopped at %u of %u areas", seen, (unsigned)s_names.total);
            info = s_names.listFailed ? "Check Wi-Fi, then Start\nagain."
                   : finished && !s_names.failed ? "Try the magnifier on the\nmap - it knows them now."
                                                 : "Start again carries on -\nit skips what it has.";
        }
        lv_label_set_text(mapdl_status, buf);
        lv_label_set_text(mapdl_info, info);
        if (!mapdl_names_mode)
            lv_obj_clear_flag(mapdl_use_btn, LV_OBJ_FLAG_HIDDEN);
    }
    if (finished)
        playBeep();
#endif
}

// One pump tick: advance WiFi bring-up, then fetch AT MOST one tile (each HTTP round
// trip blocks the UI task briefly; one per tick keeps touch/redraw usable). Runs on
// the LVGL task on purpose: ALL SdFat access stays on one task.
void TFTView_320x240::mapdlPump(void)
{
#ifdef ARDUINO_ARCH_ESP32
    if (!mapdl_running)
        return;

    if (!mapdl_wifi_up) {
        if (tdeck_wifi_connected()) {
            mapdl_wifi_up = true;
            if (lv_screen_active() == mapdl_screen)
                lv_label_set_text(mapdl_status, "Connected, downloading...");
        } else if (lv_tick_get() > mapdl_deadline) {
            if (mapdl_screen) {
                lv_label_set_text(mapdl_status, "Couldn't connect to Wi-Fi");
                lv_label_set_text(mapdl_info, "Check name + password in\nSettings -> Wi-Fi, then retry.");
            }
            mapdlStop(false);
        }
        return;
    }

    // each fetch blocks the UI task for its duration — while the user is actively
    // touching (dragging a map, playing a game), sit this tick out; idle ticks do
    // the fetching. Costs a little download speed only while the screen is in use.
    for (lv_indev_t *i = lv_indev_get_next(NULL); i; i = lv_indev_get_next(i)) {
        if (lv_indev_get_state(i) == LV_INDEV_STATE_PRESSED)
            return;
    }

    if (namesStep()) {
        if (mapdl_screen && lv_screen_active() == mapdl_screen) {
            char nbuf[64];
            unsigned at = s_names.got + s_names.had + s_names.none + s_names.failed + 1;
            if (at > s_names.total)
                at = s_names.total;
            const unsigned mb = (unsigned)((s_names.bytes + (s_names.open ? s_names.recv : 0)) / 1048576);
            if (s_names.listPending || (!s_names.ncells && !s_names.citiesChecked))
                snprintf(nbuf, sizeof(nbuf), "Getting the list of areas...");
            else if (s_names.open && s_names.len > 200000) // a big one: show it moving
                snprintf(nbuf, sizeof(nbuf), "Place names: %u of %u  (%d%%)", at, (unsigned)s_names.total,
                         (int)(100LL * s_names.recv / s_names.len));
            else if (mb)
                snprintf(nbuf, sizeof(nbuf), "Place names: %u of %u  (%u MB)", at, (unsigned)s_names.total, mb);
            else
                snprintf(nbuf, sizeof(nbuf), "Place names: %u of %u", at, (unsigned)s_names.total);
            lv_label_set_text(mapdl_status, nbuf);
        }
        return;
    }
    if (mapdl_names_mode) { // place names on their own: done when they are
        mapdlStop(true);
        return;
    }

    uint32_t x0, x1, y0, y1;
    boxTiles(mapdl_latN, mapdl_latS, mapdl_lonW, mapdl_lonE, mapdl_z, x0, x1, y0, y1);

    // skip already-downloaded tiles fast (up to 32 per tick), fetch at most one
    for (int step = 0; step < 32; step++) {
        if (mapdl_y > y1) { // advance the cursor: y fastest, then x, then zoom
            mapdl_y = y0;
            mapdl_x++;
        }
        if (mapdl_x > x1) {
            if (mapdl_z >= mapdl_zmax) {
                mapdlStop(true);
                return;
            }
            mapdl_z++;
            boxTiles(mapdl_latN, mapdl_latS, mapdl_lonW, mapdl_lonE, mapdl_z, x0, x1, y0, y1);
            mapdl_x = x0;
            mapdl_y = y0;
        }

        char path[120];
        mapdlTilePath(path, sizeof(path), mapdl_z, mapdl_x, mapdl_y);
        if (SDFs.exists(path)) {
            mapdl_skipped++;
            mapdl_y++;
            continue;
        }
        if (mapdlFetch(mapdl_z, mapdl_x, mapdl_y))
            mapdl_done++;
        else
            mapdl_failed++;
        mapdl_y++;
        break; // one HTTP fetch per tick
    }

    if (mapdl_screen && lv_screen_active() == mapdl_screen) {
        char buf[96];
        uint32_t seen = mapdl_done + mapdl_skipped + mapdl_failed;
        uint32_t left = (mapdl_total > seen) ? (mapdl_total - seen) : 0;
        snprintf(buf, sizeof(buf), "%lu / %lu tiles  (~%lu min left)", (unsigned long)seen, (unsigned long)mapdl_total,
                 (unsigned long)(left / 180 + 1));
        lv_label_set_text(mapdl_status, buf);
    }
#endif
}

// ===== Get Apps: install add-on apps from the web, over Wi-Fi ============================
//
// The catalog published at jeeab.github.io/t-ui/apps/catalog.json is the single source of
// truth (the web page renders from the same file). An app is one small main.lua, so
// installing is: fetch the catalog -> fetch one text file -> write /apps/<id>/main.lua ->
// rescan. No reboot: scanUserApps() + rebuildAppGrid() make the new tile appear live.
#ifdef ARDUINO_ARCH_ESP32
namespace {
const char *kGetAppsCatalogUrl = "https://jeeab.github.io/t-ui/apps/catalog.json";
const char *kGetAppsBaseUrl = "https://jeeab.github.io/t-ui/";
WiFiClientSecure *getappsClient = nullptr;

// Why the last fetch failed, in a few characters, so the on-screen message can say which of the
// five very different causes it hit. "Couldn't reach the app list" on its own sent us chasing the
// wrong one twice. Short strings only — the status label is one line on a 320px screen.
char getappsFail[24] = "";

// Download a whole (small) file into PSRAM. Returns nullptr on any failure; the caller
// frees with heap_caps_free. Timeouts are short on purpose: this runs on the UI task, so
// a stalled server must fail fast rather than freeze the screen the way map tiles used to.
//
// Use this for the CATALOG only. Apps go through getappsGetToFile below: a growing script
// needs one unbroken PSRAM block here, and that is what started failing once Deep Space
// passed ~46 KB - not a size limit anywhere, just no single free run of PSRAM that big.
uint8_t *getappsGet(const char *url, int *outLen)
{
    // Give the TLS handshake the contiguous internal RAM we set aside at boot. Without this
    // the connection fails with mbedTLS -32512 even though plenty of memory is free overall.
    tdeck_tls_reserve_release();
    if (!getappsClient) {
        getappsClient = new WiFiClientSecure();
        getappsClient->setInsecure(); // public, read-only content; no room for a CA bundle
        getappsClient->setHandshakeTimeout(15); // default 120s outlives the ~90s watchdog
    }
    HTTPClient http;
    http.setReuse(true);
    // 4 s was too short for a TLS handshake to GitHub Pages on this chip - Jake saw Get Apps fail
    // "immediately" even with wi-fi already connected and working. The handshake, not the download,
    // is the slow part, and it gets slower when memory is tight. Still bounded so a dead server
    // can't freeze the UI task, just not so tight that a healthy server looks dead.
    http.setConnectTimeout(12000);
    http.setTimeout(12000);
    // Every failure below used to return nullptr silently, so "Couldn't reach the app list"
    // covered five completely different causes and told us nothing. The internal-heap figure is
    // the one that matters most: a TLS handshake needs tens of KB of INTERNAL RAM (never PSRAM),
    // and when Meshtastic's own wi-fi + web server are already up there may not be that much left.
    ILOG_INFO("getapps: GET %s (after reserve release: free=%u, largest block=%u)", url,
              (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
              (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL));
    if (!http.begin(*getappsClient, url)) {
        ILOG_INFO("getapps: FAIL http.begin() - could not set up the connection");
        strcpy(getappsFail, "connect setup");
        return nullptr;
    }
    int code = http.GET();
    if (code != HTTP_CODE_OK) {
        // Negative codes are the client's own errors, not the server's: -1 connection refused/failed
        // (a failed TLS handshake looks like this), -3 send failed, -11 timeout.
        ILOG_INFO("getapps: FAIL http.GET() code=%d (internal heap free=%u)", code,
                  (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL));
        tdeck_tls_report_alloc_fail();
        snprintf(getappsFail, sizeof(getappsFail), "error %d", code);
        http.end();
        return nullptr;
    }
    int len = http.getSize();
    if (len <= 0 || len > 65536) { // a catalog or an app; anything bigger is wrong
        ILOG_INFO("getapps: FAIL bad length=%d (chunked reply, or a body over 64KB)", len);
        snprintf(getappsFail, sizeof(getappsFail), "bad size %d", len);
        http.end();
        return nullptr;
    }
    uint8_t *buf = (uint8_t *)heap_caps_malloc(len + 1, MALLOC_CAP_SPIRAM);
    if (!buf) {
        ILOG_INFO("getapps: FAIL no PSRAM for %d bytes", len + 1);
        strcpy(getappsFail, "out of memory");
        http.end();
        return nullptr;
    }
    WiFiClient *stream = http.getStreamPtr();
    int got = 0;
    uint16_t idle = 0;
    while (got < len) {
        size_t avail = stream->available();
        if (!avail) {
            if (++idle > 200) // ~2s of silence mid-body = give up
                break;
            delay(10);
            continue;
        }
        idle = 0;
        size_t want = (size_t)(len - got);
        if (want > avail)
            want = avail;
        int r = stream->read(buf + got, want);
        if (r <= 0)
            break;
        got += r;
    }
    http.end();
    if (got != len) {
        ILOG_INFO("getapps: FAIL short read, got %d of %d bytes", got, len);
        strcpy(getappsFail, "download cut off");
        heap_caps_free(buf);
        return nullptr;
    }
    ILOG_INFO("getapps: OK, %d bytes", len);
    buf[len] = 0; // the parser below is string-based
    *outLen = len;
    return buf;
}

// Download straight to a file on the card, a chunk at a time. Nothing bigger than the
// small stack buffer is ever held in RAM, so an app's size no longer has to be found as
// one contiguous run of PSRAM - which is the failure this replaces. A partial download
// deletes itself rather than leaving a half-written script that would fail to parse.
#if defined(ARDUINO_ARCH_ESP32) && HAS_SDCARD && !HAS_SD_MMC && !ARCH_PORTDUINO
bool getappsGetToFile(const char *url, const char *path, int *outLen)
{
    // Give the TLS handshake the contiguous internal RAM we set aside at boot. Without this
    // the connection fails with mbedTLS -32512 even though plenty of memory is free overall.
    tdeck_tls_reserve_release();
    if (!getappsClient) {
        getappsClient = new WiFiClientSecure();
        getappsClient->setInsecure(); // public, read-only content; no room for a CA bundle
        getappsClient->setHandshakeTimeout(15); // default 120s outlives the ~90s watchdog
    }
    HTTPClient http;
    http.setReuse(true);
    http.setConnectTimeout(12000); // same reasoning as getappsGet: the TLS handshake needs headroom
    http.setTimeout(12000);
    if (!http.begin(*getappsClient, url))
        return false;
    if (http.GET() != HTTP_CODE_OK) {
        http.end();
        return false;
    }
    int len = http.getSize();
    if (len <= 0 || len > 262144) { // an app script; anything bigger is wrong
        http.end();
        return false;
    }

    FsFile f = SDFs.open(path, O_WRONLY | O_CREAT | O_TRUNC);
    if (!f) {
        http.end();
        return false;
    }

    WiFiClient *stream = http.getStreamPtr();
    uint8_t chunk[1024];
    int got = 0;
    uint16_t idle = 0;
    while (got < len) {
        size_t avail = stream->available();
        if (!avail) {
            if (++idle > 300) // ~3s of silence mid-body = give up
                break;
            delay(10);
            continue;
        }
        idle = 0;
        size_t want = (size_t)(len - got);
        if (want > avail)
            want = avail;
        if (want > sizeof(chunk))
            want = sizeof(chunk);
        int r = stream->read(chunk, want);
        if (r <= 0)
            break;
        if (f.write(chunk, (size_t)r) != (size_t)r) {
            got = -1; // card write failed; treat as a failed download
            break;
        }
        got += r;
    }
    f.close();
    http.end();

    if (got != len) {
        SDFs.remove(path); // never leave a truncated script behind
        ILOG_WARN("getapps: %s stopped at %d of %d bytes", url, got, len);
        return false;
    }
    if (outLen)
        *outLen = len;
    return true;
}
#endif

// Minimal readers for the catalog. We publish that file ourselves and the PR check
// validates its shape, so this only has to handle the JSON we generate - not arbitrary
// JSON. Everything is bounds-checked against `end` so a malformed file can't run away.
bool jsonStrField(const char *obj, const char *end, const char *key, char *out, size_t cap)
{
    char pat[24];
    snprintf(pat, sizeof(pat), "\"%s\"", key);
    const char *p = strstr(obj, pat);
    if (!p || p >= end)
        return false;
    p = strchr(p + strlen(pat), ':');
    if (!p || p >= end)
        return false;
    while (p < end && *p != '"') { // skip to the opening quote of the value
        if (*p == ',' || *p == '}')
            return false;
        p++;
    }
    if (p >= end)
        return false;
    p++;
    size_t n = 0;
    while (p < end && *p != '"' && n + 1 < cap) {
        if (*p == '\\' && p + 1 < end)
            p++; // take the escaped character literally; our text has no fancy escapes
        out[n++] = *p++;
    }
    out[n] = 0;
    return n > 0;
}

uint32_t jsonIntField(const char *obj, const char *end, const char *key)
{
    char pat[24];
    snprintf(pat, sizeof(pat), "\"%s\"", key);
    const char *p = strstr(obj, pat);
    if (!p || p >= end)
        return 0;
    p = strchr(p + strlen(pat), ':');
    if (!p || p >= end)
        return 0;
    p++;
    while (p < end && *p == ' ')
        p++;
    return (uint32_t)strtoul(p, nullptr, 10);
}
} // namespace
#endif // ARDUINO_ARCH_ESP32

void TFTView_320x240::openGetAppsAction(void)
{
    instance()->openGetApps();
}

// Which version is actually on the card? Written by getappsInstall as a tiny marker
// beside the script. Empty when unknown - either installed before this existed, or
// copied on by hand - which we deliberately treat as "probably old, offer the update".
void TFTView_320x240::getappsInstalledVer(const char *id, char *out, size_t cap) const
{
    out[0] = 0;
#if HAS_SDCARD && !HAS_SD_MMC && !ARCH_PORTDUINO
    if (!sdCard)
        return;
    char path[72];
    snprintf(path, sizeof(path), "/apps/%s/.ver", id);
    FsFile f = SDFs.open(path, O_RDONLY);
    if (!f)
        return;
    int n = (int)f.read((uint8_t *)out, cap - 1);
    f.close();
    if (n < 0)
        n = 0;
    out[n] = 0;
    for (char *c = out; *c; c++) {
        if (*c == 0x0D || *c == 0x0A) { // trim a newline the file may carry
            *c = 0;
            break;
        }
    }
#else
    (void)id; (void)cap;
#endif
}

bool TFTView_320x240::getappsIsInstalled(const char *id) const
{
#if HAS_SDCARD && !HAS_SD_MMC && !ARCH_PORTDUINO
    char path[64];
    snprintf(path, sizeof(path), "/apps/%s/main.lua", id);
    return sdCard && SDFs.exists(path);
#else
    (void)id;
    return false;
#endif
}

// Parse catalog.json into storeApps[]. Returns the number of apps found.
int TFTView_320x240::getappsParseCatalog(const char *json, int len)
{
    storeAppCount = 0;
#ifdef ARDUINO_ARCH_ESP32
    const char *end = json + len;
    const char *arr = strstr(json, "\"apps\"");
    if (!arr)
        return 0;
    const char *p = strchr(arr, '[');
    if (!p)
        return 0;
    while (p < end && storeAppCount < kMaxStoreApps) {
        const char *ob = strchr(p, '{');
        if (!ob || ob >= end)
            break;
        const char *oe = strchr(ob, '}');
        if (!oe || oe >= end)
            break;
        StoreApp &a = storeApps[storeAppCount];
        // id + name are the two we can't do without; skip anything malformed rather than
        // showing the user a half-built row.
        if (jsonStrField(ob, oe, "id", a.id, sizeof(a.id)) && jsonStrField(ob, oe, "name", a.name, sizeof(a.name))) {
            if (!jsonStrField(ob, oe, "desc", a.desc, sizeof(a.desc)))
                a.desc[0] = 0;
            if (!jsonStrField(ob, oe, "kind", a.kind, sizeof(a.kind)))
                strcpy(a.kind, "tool"); // anything unlabelled lands under Tools
            if (!jsonStrField(ob, oe, "ver", a.ver, sizeof(a.ver)))
                strcpy(a.ver, "1");
            a.bytes = jsonIntField(ob, oe, "bytes");
            a.installed = getappsIsInstalled(a.id);
            a.have[0] = 0;
            a.outdated = false;
            if (a.installed) {
                getappsInstalledVer(a.id, a.have, sizeof(a.have));
                a.outdated = (strcmp(a.have, a.ver) != 0); // unknown counts as outdated
            }
            storeAppCount++;
        }
        p = oe + 1;
    }
#else
    (void)json;
    (void)len;
#endif
    return storeAppCount;
}

// Download one app's main.lua and write it to /apps/<id>/main.lua.
bool TFTView_320x240::getappsInstall(int idx)
{
#if defined(ARDUINO_ARCH_ESP32) && HAS_SDCARD && !HAS_SD_MMC && !ARCH_PORTDUINO
    if (idx < 0 || idx >= storeAppCount || !sdCard)
        return false;
    StoreApp &a = storeApps[idx];
    char url[160];
    snprintf(url, sizeof(url), "%sapps/%s/main.lua", kGetAppsBaseUrl, a.id);

    char dir[64], path[80];
    snprintf(dir, sizeof(dir), "/apps/%s", a.id);
    snprintf(path, sizeof(path), "/apps/%s/main.lua", a.id);
    SDFs.mkdir("/apps"); // no-op if it's already there
    SDFs.mkdir(dir);

    // Straight from the socket to the card. The old path pulled the whole script into one
    // contiguous PSRAM block first, which quietly stopped being findable once apps got
    // past roughly 46 KB and PSRAM had been fragmented by the map cache and LVGL.
    int len = 0;
    bool ok = getappsGetToFile(url, path, &len);
    if (ok) {
        // Record what we just installed, so the list can offer an update later.
        char vp[72];
        snprintf(vp, sizeof(vp), "/apps/%s/.ver", a.id);
        FsFile vf = SDFs.open(vp, O_WRONLY | O_CREAT | O_TRUNC);
        if (vf) {
            vf.write((const uint8_t *)a.ver, strlen(a.ver));
            vf.close();
        }
        // And its proper title, so the tile can read "Deep Space" rather than "Stars".
        // The folder has to stay the short lowercase id; this is the display name.
        char np[72];
        snprintf(np, sizeof(np), "/apps/%s/name.txt", a.id);
        FsFile nf = SDFs.open(np, O_WRONLY | O_CREAT | O_TRUNC);
        if (nf) {
            nf.write((const uint8_t *)a.name, strlen(a.name));
            nf.close();
        }
        // Best-effort: also grab the app's own icon if it ships one. A 404 just returns false
        // (most apps won't have one) and the launcher falls back to a built-in icon. This is
        // what lets any submitted app carry an icon without a firmware change.
        char iurl[160], ipath[80];
        snprintf(iurl, sizeof(iurl), "%sapps/%s/icon.txt", kGetAppsBaseUrl, a.id);
        snprintf(ipath, sizeof(ipath), "/apps/%s/icon.txt", a.id);
        int ilen = 0;
        getappsGetToFile(iurl, ipath, &ilen);
        a.installed = true;
        a.outdated = false;
        strncpy(a.have, a.ver, sizeof(a.have) - 1);
        a.have[sizeof(a.have) - 1] = 0;
        // Make the tile appear right now - no reboot. Both of these already run together
        // from the SD-mount timer at boot, so this is the same path the launcher uses.
        scanUserApps();
        rebuildAppGrid();
    }
    return ok;
#else
    (void)idx;
    return false;
#endif
}

// Delete an installed app: its script, anything it saved, then the folder itself.
//
// Installing was one tap while removing meant taking the SD card out to a computer —
// a door that only opened one way. An app's folder can't contain sub-folders (store
// names reject slashes), so a flat sweep is enough.
bool TFTView_320x240::getappsRemove(int idx)
{
#if defined(ARDUINO_ARCH_ESP32) && HAS_SDCARD && !HAS_SD_MMC && !ARCH_PORTDUINO
    if (idx < 0 || idx >= storeAppCount || !sdCard)
        return false;
    StoreApp &a = storeApps[idx];

    char dir[64];
    snprintf(dir, sizeof(dir), "/apps/%s", a.id);

    FsFile d = SDFs.open(dir, O_RDONLY);
    if (d && d.isDirectory()) {
        FsFile entry;
        while ((entry = d.openNextFile())) {
            char nm[40];
            entry.getName(nm, sizeof(nm));
            bool isDir = entry.isDirectory();
            entry.close();
            if (isDir || nm[0] == 0)
                continue; // nothing here should be a folder; leave it rather than recurse
            char f[110];
            snprintf(f, sizeof(f), "%s/%s", dir, nm);
            SDFs.remove(f);
        }
        d.close();
    }
    SDFs.rmdir(dir);

    // Gone only if the script is actually gone — an rmdir that quietly failed would
    // otherwise leave the row claiming success while the tile stayed on the grid.
    char main[80];
    snprintf(main, sizeof(main), "/apps/%s/main.lua", a.id);
    bool gone = !SDFs.exists(main);
    if (gone) {
        a.installed = false;
        scanUserApps();
        rebuildAppGrid(); // the tile disappears straight away, no reboot
    }
    return gone;
#else
    (void)idx;
    return false;
#endif
}

// Rebuild the rows AFTER the current event finishes. Calling getappsBuildList() directly
// from a button's own callback deletes the button that is still handling the event, which
// is a use-after-free waiting to happen; a one-shot timer runs once we're safely out.
void TFTView_320x240::getappsScheduleRebuild(void)
{
    lv_timer_t *t = lv_timer_create([](lv_timer_t *) { THIS->getappsBuildList(); }, 30, NULL);
    lv_timer_set_repeat_count(t, 1); // LVGL deletes it after the single run
}

// Build (or rebuild) the list of app rows on the screen.
void TFTView_320x240::getappsBuildList(void)
{
    if (!getapps_list)
        return;
    lv_obj_clean(getapps_list);

    int shown = 0;
    for (int i = 0; i < storeAppCount; i++) {
        StoreApp &a = storeApps[i];
        // Filter tabs: 1 = games only, 2 = everything that isn't a game (tools + toys).
        if (getapps_filter == 1 && strcmp(a.kind, "game") != 0)
            continue;
        if (getapps_filter == 2 && strcmp(a.kind, "game") == 0)
            continue;
        shown++;

        lv_obj_t *row = lv_obj_create(getapps_list);
        lv_obj_set_size(row, 286, 62);
        lv_obj_set_style_bg_color(row, lv_color_hex(0x1c1c20), LV_PART_MAIN);
        lv_obj_set_style_border_color(row, lv_color_hex(0x2a2a30), LV_PART_MAIN);
        lv_obj_set_style_border_width(row, 1, LV_PART_MAIN);
        lv_obj_set_style_radius(row, 10, LV_PART_MAIN);
        lv_obj_set_style_pad_all(row, 8, LV_PART_MAIN);
        lv_obj_clear_flag(row, LV_OBJ_FLAG_SCROLLABLE);

        lv_obj_t *nm = lv_label_create(row);
        lv_label_set_text(nm, a.name);
        lv_obj_set_style_text_color(nm, lv_color_hex(0xffffff), LV_PART_MAIN);
        lv_obj_align(nm, LV_ALIGN_TOP_LEFT, 0, 0);

        // Size, in the units a person thinks in.
        char meta[32];
        if (a.bytes >= 1024)
            snprintf(meta, sizeof(meta), "%lu KB", (unsigned long)((a.bytes + 512) / 1024));
        else
            snprintf(meta, sizeof(meta), "%lu bytes", (unsigned long)a.bytes);
        lv_obj_t *mt = lv_label_create(row);
        lv_obj_set_style_text_font(mt, &ui_font_montserrat_12, LV_PART_MAIN);
        lv_label_set_text(mt, meta);
        lv_obj_set_style_text_color(mt, lv_color_hex(0x8e8e93), LV_PART_MAIN);
        lv_obj_align(mt, LV_ALIGN_TOP_LEFT, 0, 20);

        // One line of description, clipped to the row rather than wrapping into the button.
        lv_obj_t *ds = lv_label_create(row);
        lv_obj_set_style_text_font(ds, &ui_font_montserrat_12, LV_PART_MAIN);
        lv_obj_set_width(ds, 262);
        lv_label_set_long_mode(ds, LV_LABEL_LONG_DOT);
        tui_one_line(ds); // LONG_DOT needs a pinned height - see TuiLabel.h
        lv_label_set_text(ds, a.desc);
        lv_obj_set_style_text_color(ds, lv_color_hex(0xdcdce2), LV_PART_MAIN);
        lv_obj_align(ds, LV_ALIGN_TOP_LEFT, 0, 36);

        lv_obj_t *btn = lv_btn_create(row);
        lv_obj_set_size(btn, 84, 30);
        lv_obj_align(btn, LV_ALIGN_TOP_RIGHT, 0, -2);
        lv_obj_set_style_radius(btn, 8, LV_PART_MAIN);
        // Three states: not installed, installed-and-current, installed-but-outdated.
        // An update is the one people would otherwise never notice, so it gets the
        // loud colour and the install action rather than the remove one.
        bool updatable = a.installed && a.outdated;
        lv_obj_set_style_bg_color(btn, lv_color_hex(updatable ? 0xff9f0a : (a.installed ? 0x2c2c2e : 0x30d158)),
                                  LV_PART_MAIN);
        lv_obj_t *bl = lv_label_create(btn);
        lv_obj_set_style_text_font(bl, &ui_font_montserrat_12, LV_PART_MAIN);
        lv_label_set_text(bl, updatable ? "Update" : (a.installed ? "Remove" : "Install"));
        lv_obj_set_style_text_color(bl, lv_color_hex(updatable ? 0x000000 : (a.installed ? 0xff453a : 0x000000)),
                                    LV_PART_MAIN);
        lv_obj_center(bl);

        if (a.installed && !updatable) {
            // Removing deletes saved data too (high scores, settings), so it asks first.
            // The confirmation lives on the button itself — there's no room for a dialog.
            lv_obj_set_user_data(btn, (void *)(intptr_t)i);
            lv_obj_add_event_cb(
                btn,
                [](lv_event_t *e) {
                    lv_obj_t *b = (lv_obj_t *)lv_event_get_target(e);
                    int idx = (int)(intptr_t)lv_obj_get_user_data(b);
                    lv_obj_t *lbl = lv_obj_get_child(b, 0);
                    if (!lbl)
                        return;
                    if (strcmp(lv_label_get_text(lbl), "Remove") == 0) {
                        lv_label_set_text(lbl, "Sure?");
                        lv_obj_set_style_bg_color(b, lv_color_hex(0x4a2326), LV_PART_MAIN);
                        THIS->getapps_confirm = idx; // only one row can be armed at a time
                        return;
                    }
                    bool okGone = THIS->getappsRemove(idx);
                    THIS->getapps_confirm = -1;
                    lv_label_set_text(THIS->getapps_status, okGone ? "Removed from your device"
                                                                  : "Couldn't remove it - card busy?");
                    if (okGone)
                        THIS->getappsScheduleRebuild(); // row flips back to Install
                    else
                        lv_label_set_text(lbl, "Remove");
                },
                LV_EVENT_CLICKED, NULL);
        }

        if (!a.installed || updatable) {
            lv_obj_set_user_data(btn, (void *)(intptr_t)i);
            lv_obj_add_event_cb(
                btn,
                [](lv_event_t *e) {
                    lv_obj_t *b = (lv_obj_t *)lv_event_get_target(e);
                    int idx = (int)(intptr_t)lv_obj_get_user_data(b);
                    lv_obj_t *lbl = lv_obj_get_child(b, 0);
                    // Downloading blocks this task for a moment; say so before it starts.
                    if (lbl)
                        lv_label_set_text(lbl, "...");
                    lv_refr_now(NULL);
                    bool ok = THIS->getappsInstall(idx);
                    if (lbl)
                        lv_label_set_text(lbl, ok ? "On device" : "Failed");
                    lv_obj_set_style_bg_color(b, lv_color_hex(ok ? 0x2c2c2e : 0xff453a), LV_PART_MAIN);
                    if (ok) {
                        lv_obj_set_style_text_color(lbl, lv_color_hex(0x8e8e93), LV_PART_MAIN);
                        lv_label_set_text(THIS->getapps_status, "Added to your home screen");
                        THIS->getappsScheduleRebuild(); // the row becomes a Remove button
                    } else {
                        lv_label_set_text(THIS->getapps_status, "Download failed - try again");
                    }
                },
                LV_EVENT_CLICKED, NULL);
        }
    }

    // An empty category should say so rather than looking like a failed download.
    if (shown == 0 && storeAppCount > 0) {
        lv_obj_t *none = lv_label_create(getapps_list);
        lv_obj_set_style_text_font(none, &ui_font_montserrat_12, LV_PART_MAIN);
        lv_label_set_text(none, "Nothing here yet.");
        lv_obj_set_style_text_color(none, lv_color_hex(0x8e8e93), LV_PART_MAIN);
    }
}

// Switch category and redraw. Highlights the chosen tab so it's obvious which is active.
void TFTView_320x240::getappsSetFilter(int which)
{
    getapps_filter = which;
    for (int i = 0; i < 3; i++) {
        if (!getapps_tabs[i])
            continue;
        bool on = (i == which);
        lv_obj_set_style_bg_color(getapps_tabs[i], lv_color_hex(on ? 0x30d158 : 0x2c2c2e), LV_PART_MAIN);
        lv_obj_t *lbl = lv_obj_get_child(getapps_tabs[i], 0);
        if (lbl)
            lv_obj_set_style_text_color(lbl, lv_color_hex(on ? 0x000000 : 0xffffff), LV_PART_MAIN);
    }
    getappsBuildList();
}

// Boot self-test (diagnostic builds only). Runs the SAME catalog fetch Get Apps runs, without
// anybody tapping the screen, and logs every step to the serial console. It exists because the
// failure only happens on the device: reproducing it needed a person to open Get Apps and read
// a one-line message back, which is a very slow way to test a guess. This closes the loop.
//
// Ticks once a second on the LVGL task — the same task the real fetch runs on, so it reproduces
// the true memory conditions rather than a friendlier version of them.
void TFTView_320x240::getappsSelfTest(void)
{
#if defined(ARDUINO_ARCH_ESP32) && defined(GETAPPS_SELFTEST)
    static int step = 0;
    static uint32_t deadline = 0;
    static int ticks = 0;

    if (step < 0)
        return; // finished

    ticks++;
    if (ticks < 20) // let the radio, wi-fi and UI settle first, like a real user would
        return;

    switch (step) {
    case 0: {
        ILOG_INFO("==== GETAPPS SELFTEST START ====");
        ILOG_INFO("selftest: internal heap free=%u largest=%u, PSRAM free=%u",
                  (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
                  (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL),
                  (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM));
        ILOG_INFO("selftest: bluetooth was %s", db.config.bluetooth.enabled ? "ENABLED in config" : "off in config");
        disableBluetooth();
        ILOG_INFO("selftest: after disableBluetooth() internal heap free=%u largest=%u",
                  (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
                  (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL));
        if (tdeck_wifi_connected()) {
            ILOG_INFO("selftest: wi-fi ALREADY connected (this is the case that kept failing)");
            step = 2;
        } else {
            ILOG_INFO("selftest: wi-fi not up; connecting to ssid='%s'", db.config.network.wifi_ssid);
            if (!tdeck_wifi_connect_now(db.config.network.wifi_ssid, db.config.network.wifi_psk)) {
                ILOG_INFO("selftest: RESULT no wi-fi configured - cannot test");
                step = -1;
                return;
            }
            deadline = lv_tick_get() + 25000;
            step = 1;
        }
        return;
    }
    case 1: {
        if (tdeck_wifi_connected()) {
            ILOG_INFO("selftest: wi-fi connected");
            step = 2;
        } else if (lv_tick_get() > deadline) {
            ILOG_INFO("selftest: RESULT wi-fi never connected");
            step = -1;
        }
        return;
    }
    case 2: {
        int len = 0;
        getappsFail[0] = 0;
        uint8_t *buf = getappsGet(kGetAppsCatalogUrl, &len);
        if (buf) {
            ILOG_INFO("selftest: RESULT SUCCESS - catalog fetched, %d bytes", len);
            int n = getappsParseCatalog((const char *)buf, len);
            ILOG_INFO("selftest: catalog parsed, %d apps", n);
            tdeck_tls_report_alloc_fail(); // did anything ELSE fail to allocate meanwhile?
            heap_caps_free(buf);
        } else {
            ILOG_INFO("selftest: RESULT FAILED - reason '%s'", getappsFail);
        }
        ILOG_INFO("selftest: internal heap free=%u largest=%u after the attempt",
                  (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
                  (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL));
        ILOG_INFO("==== GETAPPS SELFTEST END ====");
        step = -1;
        return;
    }
    }
#endif
}

// The pump: bring Wi-Fi up if we have to, then fetch the catalog once.
void TFTView_320x240::getappsPump(void)
{
#ifdef ARDUINO_ARCH_ESP32
    if (getapps_loaded)
        return;

    if (!tdeck_wifi_connected()) {
        if (lv_tick_get() > getapps_deadline) {
            lv_label_set_text(getapps_status, "Couldn't connect to Wi-Fi");
            if (getapps_timer) {
                lv_timer_delete(getapps_timer);
                getapps_timer = nullptr;
            }
        }
        return;
    }

    lv_label_set_text(getapps_status, "Getting the list...");
    lv_refr_now(NULL);

    int len = 0;
    getappsFail[0] = 0;
    uint8_t *buf = getappsGet(kGetAppsCatalogUrl, &len);
    getapps_loaded = true; // one attempt per screen visit either way
    if (getapps_timer) {
        lv_timer_delete(getapps_timer);
        getapps_timer = nullptr;
    }
    if (!buf) {
        // Say WHICH failure, not just that there was one.
        char m[64];
        snprintf(m, sizeof(m), "Couldn't reach the app list%s%s", getappsFail[0] ? ": " : "", getappsFail);
        lv_label_set_text(getapps_status, m);
        return;
    }
    int n = getappsParseCatalog((const char *)buf, len);
    heap_caps_free(buf);
    if (n <= 0) {
        lv_label_set_text(getapps_status, "No apps available right now");
        return;
    }
    int updates = 0;
    for (int i = 0; i < storeAppCount; i++)
        if (storeApps[i].installed && storeApps[i].outdated)
            updates++;
    char msg[64];
    if (updates > 0)
        snprintf(msg, sizeof(msg), "%d update%s available", updates, updates == 1 ? "" : "s");
    else
        snprintf(msg, sizeof(msg), "%d app%s available", n, n == 1 ? "" : "s");
    lv_label_set_text(getapps_status, msg);
    lv_obj_set_style_text_color(getapps_status, lv_color_hex(updates > 0 ? 0xff9f0a : 0x30d158), LV_PART_MAIN);
    getappsBuildList();
#endif
}

// Give back everything the screen was holding: the pump timer, the TLS client's ~45KB, and
// Wi-Fi itself if we were the ones who switched it on. Safe to call more than once.
void TFTView_320x240::closeGetApps(void)
{
#ifdef ARDUINO_ARCH_ESP32
    if (getapps_timer) {
        lv_timer_delete(getapps_timer);
        getapps_timer = nullptr;
    }
    if (getappsClient) {
        delete getappsClient;
        getappsClient = nullptr;
    }
    if (getapps_own_wifi) { // leave the Settings toggle alone if the user had it on already
        tdeck_wifi_disconnect_now();
        getapps_own_wifi = false;
    }
    // Claim the TLS block back now the secure client is gone, so the next visit has it too.
    // Deliberately after `delete getappsClient` — that is what frees the handshake buffers, and
    // taking the reserve before them would just fail.
    tdeck_tls_reserve_take();
#endif
}

void TFTView_320x240::openGetApps(void)
{
#ifdef ARDUINO_ARCH_ESP32
    if (!getapps_screen) {
        getapps_screen = lv_obj_create(NULL);
        tui_statusbar_reserve(getapps_screen); // 20px of top padding moves every child down
        lv_obj_set_style_bg_color(getapps_screen, lv_color_hex(0x000000), LV_PART_MAIN);
        lv_obj_clear_flag(getapps_screen, LV_OBJ_FLAG_SCROLLABLE);

        lv_obj_t *title = lv_label_create(getapps_screen);
        lv_label_set_text(title, "Get Apps");
        lv_obj_set_style_text_color(title, lv_color_hex(0xffffff), LV_PART_MAIN);
        lv_obj_align(title, LV_ALIGN_TOP_MID, 0, 8);

        getapps_status = lv_label_create(getapps_screen);
        lv_obj_set_style_text_font(getapps_status, &ui_font_montserrat_12, LV_PART_MAIN);
        lv_obj_set_style_text_color(getapps_status, lv_color_hex(0x30d158), LV_PART_MAIN);
        lv_obj_align(getapps_status, LV_ALIGN_TOP_MID, 0, 30);
        lv_label_set_text(getapps_status, "");

        // Category tabs. The catalog already labels every app game/tool/toy; this just
        // surfaces it so a growing list stays browsable.
        {
            const char *tabNames[3] = {"All", "Games", "Tools"};
            for (int i = 0; i < 3; i++) {
                lv_obj_t *tab = lv_btn_create(getapps_screen);
                lv_obj_set_size(tab, 96, 24);
                lv_obj_align(tab, LV_ALIGN_TOP_LEFT, 8 + i * 102, 44);
                lv_obj_set_style_radius(tab, 6, LV_PART_MAIN);
                lv_obj_set_style_bg_color(tab, lv_color_hex(i == 0 ? 0x30d158 : 0x2c2c2e), LV_PART_MAIN);
                lv_obj_t *tl = lv_label_create(tab);
                lv_obj_set_style_text_font(tl, &ui_font_montserrat_12, LV_PART_MAIN);
                lv_label_set_text(tl, tabNames[i]);
                lv_obj_set_style_text_color(tl, lv_color_hex(i == 0 ? 0x000000 : 0xffffff), LV_PART_MAIN);
                lv_obj_center(tl);
                lv_obj_set_user_data(tab, (void *)(intptr_t)i);
                lv_obj_add_event_cb(
                    tab,
                    [](lv_event_t *e) {
                        lv_obj_t *b = (lv_obj_t *)lv_event_get_target(e);
                        THIS->getappsSetFilter((int)(intptr_t)lv_obj_get_user_data(b));
                    },
                    LV_EVENT_CLICKED, NULL);
                getapps_tabs[i] = tab;
            }
        }

        // Scrolling list of apps, sitting between the tabs and the Back button.
        getapps_list = lv_obj_create(getapps_screen);
        lv_obj_set_size(getapps_list, 310, 102); // -20 for the bar: at 122 the list ran under the Back button at the bottom
        lv_obj_align(getapps_list, LV_ALIGN_TOP_MID, 0, 74);
        lv_obj_set_style_bg_opa(getapps_list, LV_OPA_TRANSP, LV_PART_MAIN);
        lv_obj_set_style_border_width(getapps_list, 0, LV_PART_MAIN);
        lv_obj_set_style_pad_all(getapps_list, 4, LV_PART_MAIN);
        lv_obj_set_flex_flow(getapps_list, LV_FLEX_FLOW_COLUMN);
        lv_obj_set_scroll_dir(getapps_list, LV_DIR_VER);
        lv_obj_set_scrollbar_mode(getapps_list, LV_SCROLLBAR_MODE_AUTO);

        lv_obj_t *back = lv_btn_create(getapps_screen);
        lv_obj_set_size(back, 80, 34);
        lv_obj_set_style_bg_color(back, lv_color_hex(0x2c2c2e), LV_PART_MAIN);
        lv_obj_align(back, LV_ALIGN_BOTTOM_MID, 0, -4);
        lv_obj_t *bl = lv_label_create(back);
        lv_label_set_text(bl, "Back");
        lv_obj_set_style_text_color(bl, lv_color_hex(0xffffff), LV_PART_MAIN);
        lv_obj_center(bl);
        lv_obj_add_event_cb(
            back,
            [](lv_event_t *) {
                if (THIS->launcher_screen)
                    lv_screen_load_anim(THIS->launcher_screen, LV_SCR_LOAD_ANIM_NONE, 0, 0, false);
            },
            LV_EVENT_CLICKED, NULL);

        // Safety net, same as the File Share screen: leaving by ANY route - Back, the
        // trackball double-click to Home, the screen locking - tears Wi-Fi back down.
        // Hanging it off the Back button alone left Wi-Fi running (and the battery
        // draining) whenever the user double-clicked out instead.
        lv_obj_add_event_cb(
            getapps_screen, [](lv_event_t *) { THIS->closeGetApps(); }, LV_EVENT_SCREEN_UNLOADED, NULL);
    }

    lv_screen_load_anim(getapps_screen, LV_SCR_LOAD_ANIM_NONE, 0, 0, false);

    // Fetch fresh every visit, so a newly published app shows up without a reboot.
    getapps_loaded = false;
    lv_obj_clean(getapps_list);

    bool already = tdeck_wifi_connected();
    getapps_own_wifi = !already;

    // Shut Bluetooth down BEFORE the fetch, whether or not we're the ones bringing wi-fi up. They
    // share one 2.4 GHz radio, and the BT stack also holds the internal RAM a TLS handshake needs.
    // This deliberately sits OUTSIDE the "we turned wi-fi on" branch: when wi-fi is enabled in
    // Settings the device joins at boot, so `already` is true, the branch never runs, and the
    // teardown never happened — which is exactly the case that was still failing. Latched, because
    // deinit on an already-down stack is pointless and a place double-frees could hide. BT stays
    // down until the next reboot.
    static bool s_getappsBtDown = false;
    if (!s_getappsBtDown) {
        disableBluetooth();
        s_getappsBtDown = true;
    }

    if (!already) {
        if (!tdeck_wifi_connect_now(db.config.network.wifi_ssid, db.config.network.wifi_psk)) {
            lv_label_set_text(getapps_status, "Set up Wi-Fi in Settings first");
            return;
        }
        lv_label_set_text(getapps_status, "Turning Wi-Fi on...");
    } else {
        lv_label_set_text(getapps_status, "Getting the list...");
    }
    getapps_deadline = lv_tick_get() + 25000;
    if (!getapps_timer)
        getapps_timer = lv_timer_create([](lv_timer_t *) { THIS->getappsPump(); }, 200, NULL);
#endif
}

// ===== Maps app: user pins (live only on the Maps app's own map) ==========================
namespace {
const uint32_t kPinColors[] = {0xff453a, 0xff9f0a, 0xffd60a, 0x30d158, 0x64d2ff, 0x0a84ff, 0xbf5af2};
const int kPinColorCount = 7;
} // namespace

TFTView_320x240::MapPin *TFTView_320x240::findPin(uint32_t id)
{
    for (auto &p : mapPins)
        if (p.id == id)
            return &p;
    return nullptr;
}

// Waypoint ids come off the mesh and have nothing to do with our local pin ids, so incoming
// updates and retractions have to be matched on this instead.
TFTView_320x240::MapPin *TFTView_320x240::findPinByWaypoint(uint32_t wpId)
{
    if (!wpId)
        return nullptr;
    for (auto &p : mapPins)
        if (p.wpId == wpId)
            return &p;
    return nullptr;
}

// Filled dot = a pin I dropped. Hollow ring = a pin somebody shared with me. Same distinction the
// mesh-node markers already make, so the map only ever teaches you one rule: solid is mine.
void TFTView_320x240::stylePinMarker(lv_obj_t *m, uint32_t color, bool theirs)
{
    if (!m)
        return;
    if (theirs) {
        lv_obj_set_style_bg_opa(m, LV_OPA_TRANSP, LV_PART_MAIN);
        lv_obj_set_style_border_color(m, lv_color_hex(color), LV_PART_MAIN);
        lv_obj_set_style_border_width(m, 3, LV_PART_MAIN);
        lv_obj_set_style_outline_color(m, lv_color_hex(0x000000), LV_PART_MAIN);
        lv_obj_set_style_outline_width(m, 1, LV_PART_MAIN);
        lv_obj_set_style_outline_opa(m, LV_OPA_60, LV_PART_MAIN);
    } else {
        lv_obj_set_style_bg_color(m, lv_color_hex(color), LV_PART_MAIN);
        lv_obj_set_style_bg_opa(m, LV_OPA_COVER, LV_PART_MAIN);
        lv_obj_set_style_border_color(m, lv_color_hex(0xffffff), LV_PART_MAIN);
        lv_obj_set_style_border_width(m, 2, LV_PART_MAIN);
        lv_obj_set_style_outline_width(m, 0, LV_PART_MAIN);
    }
}

lv_obj_t *TFTView_320x240::markerParent(void)
{
    // loadPins() can run from an arriving waypoint long before the Maps app has ever been built.
    return maps_marker_layer ? maps_marker_layer : maps_map_container;
}

// LVGL invalidates on every add/clear of HIDDEN and on every set_pos, whether or not the value
// actually changed. With 121 nodes that was hundreds of pointless invalidations per pan step, each
// one costing a re-render and an SPI flush of the tile underneath. Only touch what moved.
static inline void markerShow(lv_obj_t *o, int16_t x, int16_t y, int16_t &lastX, int16_t &lastY)
{
    if (lv_obj_has_flag(o, LV_OBJ_FLAG_HIDDEN))
        lv_obj_remove_flag(o, LV_OBJ_FLAG_HIDDEN);
    if (x != lastX || y != lastY) {
        lv_obj_set_pos(o, x, y);
        lastX = x;
        lastY = y;
    }
}

static inline void markerHide(lv_obj_t *o)
{
    if (o && !lv_obj_has_flag(o, LV_OBJ_FLAG_HIDDEN))
        lv_obj_add_flag(o, LV_OBJ_FLAG_HIDDEN);
}

lv_obj_t *TFTView_320x240::makePinMarker(uint32_t color, bool theirs)
{
    if (!markerParent()) // no Maps app yet; drawAllPins() builds the markers when it opens
        return nullptr;
    lv_obj_t *m = lv_obj_create(markerParent());
    lv_obj_remove_style_all(m);
    lv_obj_set_size(m, 14, 14);
    lv_obj_set_style_radius(m, LV_RADIUS_CIRCLE, LV_PART_MAIN);
    stylePinMarker(m, color, theirs);
    lv_obj_add_flag(m, LV_OBJ_FLAG_HIDDEN);
    lv_obj_clear_flag(m, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_clear_flag(m, LV_OBJ_FLAG_CLICKABLE);
    return m;
}

// The pin's name, shown as a small tag beside its dot. A dark, semi-transparent pill keeps it
// readable over any map tile; a thin border in the pin's own color ties it to the dot.
lv_obj_t *TFTView_320x240::makePinLabel(const char *name, uint32_t color)
{
    if (!markerParent())
        return nullptr;
    lv_obj_t *l = lv_label_create(markerParent());
    lv_label_set_text(l, name ? name : "");
    // ui_font_montserrat_14, not LVGL's built-in lv_font_montserrat_14: the built-in one is ASCII
    // only, so "Köln" came out as "Kln" and a node's emoji short name as nothing at all. Ours has
    // Latin-1, Latin Extended-A, Greek, Cyrillic and the emoji the rest of the UI already shows.
    lv_obj_set_style_text_font(l, &ui_font_montserrat_14, LV_PART_MAIN);
    lv_obj_set_style_text_color(l, lv_color_hex(0xffffff), LV_PART_MAIN);
    lv_obj_set_style_bg_color(l, lv_color_hex(0x000000), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(l, LV_OPA_60, LV_PART_MAIN);
    lv_obj_set_style_pad_hor(l, 4, LV_PART_MAIN);
    lv_obj_set_style_pad_ver(l, 2, LV_PART_MAIN);
    lv_obj_set_style_radius(l, 4, LV_PART_MAIN);
    lv_obj_set_style_border_color(l, lv_color_hex(color), LV_PART_MAIN);
    lv_obj_set_style_border_width(l, 1, LV_PART_MAIN);
    lv_obj_add_flag(l, LV_OBJ_FLAG_HIDDEN);
    lv_obj_clear_flag(l, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_clear_flag(l, LV_OBJ_FLAG_CLICKABLE);
    return l;
}

void TFTView_320x240::drawAllPins(void)
{
    if (!userMap)
        return;
    if (!drawPinCB) {
        drawPinCB = [this](uint32_t id, uint16_t x, uint16_t y, uint8_t zoom) {
            MapPin *p = findPin(id);
            if (!p || !p->marker)
                return;
            if (!x && !y && !zoom) { // hide (off-screen / filtered)
                markerHide(p->marker);
                markerHide(p->labelObj);
                return;
            }
            // No move_foreground: the marker layer is already above the tiles. That call was the
            // single most expensive thing on this screen - see maps_marker_layer.
            markerShow(p->marker, (int16_t)(x - 7), (int16_t)(y - 7), p->lastX, p->lastY);
            if (p->labelObj) // name tag sits just to the right of the dot
                markerShow(p->labelObj, (int16_t)(x + 10), (int16_t)(y - 8), p->lastLX, p->lastLY);
        };
    }
    for (auto &p : mapPins) {
        // Pins can be created while the app is closed (loaded from SD by an incoming waypoint, or
        // the waypoint itself), and those are still waiting for their on-map objects.
        if (!p.marker)
            p.marker = makePinMarker(p.color, p.fromNode != 0);
        if (!p.labelObj)
            p.labelObj = makePinLabel(p.label, p.color);
        userMap->add(p.id, p.lat, p.lon, drawPinCB);
    }
}

// ---- Mesh nodes on the Maps app -------------------------------------------------------------
// Node positions have always arrived here (addOrUpdateMap gets every one), but they were only ever
// handed to the Meshtastic mesh map. The Maps app drew your own dot and your pins and nothing else,
// which is why Jake could stare at his topo map and never see anybody. Same machinery as the pins,
// pointed at the other map.
//
// Drawn deliberately unlike a pin: a hollow ring rather than a filled dot, in the node's own colour.
// On a topo tile you need to tell "somebody is here" from "I marked this", at a glance, in the rain.
void TFTView_320x240::addOrUpdateUserMapNode(uint32_t nodeNum, float lat, float lon)
{
    if (!userMap || !showNodesOnUserMap)
        return;

    auto existing = nodeMarkerIdByNode.find(nodeNum);
    if (existing != nodeMarkerIdByNode.end()) {
        userMap->update(existing->second, lat, lon);
        return;
    }

    if (!drawNodeCB) {
        drawNodeCB = [this](uint32_t id, uint16_t x, uint16_t y, uint8_t zoom) {
            auto it = nodeMarkers.find(id);
            if (it == nodeMarkers.end() || !it->second.marker)
                return;
            NodeMarker &n = it->second;
            if (!x && !y && !zoom) { // off-screen or filtered out
                markerHide(n.marker);
                markerHide(n.labelObj);
                return;
            }
            markerShow(n.marker, (int16_t)(x - 7), (int16_t)(y - 7), n.lastX, n.lastY);
            // Names come off when you zoom out. Zoomed out is exactly when every node is on screen
            // at once, so it is both the moment the names become unreadable soup AND the moment
            // drawing them costs the most - the rings still tell you somebody is there.
            if (n.labelObj) {
                if (zoom >= kNodeNameZoom) {
                    markerShow(n.labelObj, (int16_t)(x + 10), (int16_t)(y - 8), n.lastLX, n.lastLY);
                } else {
                    markerHide(n.labelObj);
                }
            }
        };
    }

    uint32_t bgColor, fgColor;
    std::tie(bgColor, fgColor) = nodeColor(nodeNum);

    NodeMarker n{};
    n.nodeNum = nodeNum;

    // The ring: transparent middle, thick coloured edge, so the terrain underneath stays readable.
    n.marker = lv_obj_create(markerParent());
    lv_obj_remove_style_all(n.marker);
    lv_obj_set_size(n.marker, 14, 14);
    lv_obj_set_style_radius(n.marker, LV_RADIUS_CIRCLE, LV_PART_MAIN);
    lv_obj_set_style_bg_opa(n.marker, LV_OPA_TRANSP, LV_PART_MAIN);
    lv_obj_set_style_border_color(n.marker, lv_color_hex(bgColor), LV_PART_MAIN);
    lv_obj_set_style_border_width(n.marker, 3, LV_PART_MAIN);
    lv_obj_set_style_outline_color(n.marker, lv_color_hex(0x000000), LV_PART_MAIN);
    lv_obj_set_style_outline_width(n.marker, 1, LV_PART_MAIN);
    lv_obj_set_style_outline_opa(n.marker, LV_OPA_60, LV_PART_MAIN);
    lv_obj_add_flag(n.marker, LV_OBJ_FLAG_HIDDEN);
    lv_obj_clear_flag(n.marker, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_clear_flag(n.marker, LV_OBJ_FLAG_CLICKABLE);

    // Short name, taken from the node panel the rest of the UI already built.
    const char *shortName = "";
    auto np = nodes.find(nodeNum);
    if (np != nodes.end() && np->second)
        shortName = lv_label_get_text(np->second->LV_OBJ_IDX(node_lbs_idx));
    n.labelObj = makePinLabel(shortName, bgColor);
    // Your own pins stay on top of the mesh: node markers drop to the back of the layer once, when
    // they are made. Doing it here costs one reorder per node ever, instead of one per redraw.
    lv_obj_move_background(n.marker);
    if (n.labelObj)
        lv_obj_move_background(n.labelObj);

    uint32_t markerId = nextNodeMarkerId++;
    nodeMarkers[markerId] = n;
    nodeMarkerIdByNode[nodeNum] = markerId;
    userMap->add(markerId, lat, lon, drawNodeCB);
}

// Attach every node we already know a position for. Called when the Maps app is built, because
// most positions arrive long before the app is ever opened.
void TFTView_320x240::drawAllNodesOnUserMap(void)
{
    if (!userMap || !showNodesOnUserMap)
        return;
    for (auto &it : nodeObjects) {
        lv_obj_t *p = nodes[it.first];
        if (!p)
            continue;
        float lat = 1e-7 * (long)p->LV_OBJ_IDX(node_pos1_idx)->user_data;
        float lon = 1e-7 * (long)p->LV_OBJ_IDX(node_pos2_idx)->user_data;
        if (lat == 0 && lon == 0)
            continue;
        addOrUpdateUserMapNode(it.first, lat, lon);
    }
}

void TFTView_320x240::removeUserMapNode(uint32_t nodeNum)
{
    auto idIt = nodeMarkerIdByNode.find(nodeNum);
    if (idIt == nodeMarkerIdByNode.end())
        return;
    uint32_t markerId = idIt->second;
    if (userMap)
        userMap->remove(markerId);
    auto mIt = nodeMarkers.find(markerId);
    if (mIt != nodeMarkers.end()) {
        if (mIt->second.marker)
            lv_obj_delete(mIt->second.marker);
        if (mIt->second.labelObj)
            lv_obj_delete(mIt->second.labelObj);
        nodeMarkers.erase(mIt);
    }
    nodeMarkerIdByNode.erase(idIt);
}

// The Nodes switch. Off tears every marker down rather than hiding them, so a busy mesh costs
// nothing at all when you've turned it off to read the terrain.
void TFTView_320x240::updateMapsNodesBtn(void)
{
    if (!maps_nodes_btn || !maps_nodes_lbl)
        return;
    lv_label_set_text(maps_nodes_lbl, showNodesOnUserMap ? "Nodes ON" : "Nodes OFF");
    lv_obj_set_style_bg_color(maps_nodes_btn, lv_color_hex(showNodesOnUserMap ? 0x0a84ff : 0x2c2c2e), LV_PART_MAIN);
}

void TFTView_320x240::setShowNodesOnUserMap(bool on)
{
    if (showNodesOnUserMap == on)
        return;
    showNodesOnUserMap = on;
    if (on) {
        drawAllNodesOnUserMap();
    } else {
        while (!nodeMarkerIdByNode.empty())
            removeUserMapNode(nodeMarkerIdByNode.begin()->first);
    }
    savePins(); // the setting rides along in the pins file
    updateMapsNodesBtn(); // the pill on the map and the button in the Pins list are one setting
    if (userMap)
        userMap->forceRedraw(true);
}

void TFTView_320x240::dropPinAt(float lat, float lon)
{
    if (!userMap)
        return;
    MapPin p{};
    p.id = nextPinId++;
    p.lat = lat;
    p.lon = lon;
    p.color = kPinColors[p.id % kPinColorCount];
    p.whenEpoch = (uint32_t)actTime; // 0 until the node has a clock, which is the old behaviour
    snprintf(p.label, sizeof(p.label), "Pin %u", (unsigned)p.id);
    p.marker = makePinMarker(p.color);
    p.labelObj = makePinLabel(p.label, p.color);
    mapPins.push_back(p);
    userMap->add(p.id, lat, lon, drawPinCB); // draws it immediately
    // Confirm on-screen whether it actually persisted — this is how we're chasing the
    // "pins don't survive reboot" report without digging through files.
    mapsShowNotice(savePins() ? "Pin saved" : "Pin SAVE FAILED (SD?)");
}

void TFTView_320x240::deletePin(uint32_t id)
{
    for (auto it = mapPins.begin(); it != mapPins.end(); ++it) {
        if (it->id == id) {
            // Deleting a pin you're sharing retracts it on the way out. Without this the wpId goes
            // with the pin and there is no longer any way to ask the mesh to drop its copy.
            if (it->shareKind != ePinNotShared && !it->fromNode) {
                queueRetract(*it); // outlives the pin: the list is keyed by waypoint id, not pin id
                sendPinWaypoint(*it, true);
            }
            if (userMap)
                userMap->remove(id);
            if (it->marker)
                lv_obj_delete(it->marker);
            if (it->labelObj)
                lv_obj_delete(it->labelObj);
            mapPins.erase(it);
            savePins();
            return;
        }
    }
}

void TFTView_320x240::centerOnPin(uint32_t id)
{
    MapPin *p = findPin(id);
    if (p && userMap) {
        userMap->setScrolledPosition(p->lat, p->lon); // center() inside marks the map for redraw
    }
}

// ---- Sharing a pin over the mesh ------------------------------------------------------------
// Jake, 2026-08-13: "i want to be able to choose a person or a channel i want to share it to. I
// want to be able to see what pins are 'shared' or not shared. and control weather i want to
// unshare or share a pin."
//
// On the wire these are ordinary meshtastic_Waypoints, so a pin shared from here lands on a stock
// T-Deck and in the phone app too, not just on another T-UI.

// The friendliest name we have for a node: its long name, then its short name, then its number.
// Points into the node panel's own label, which outlives any overlay that displays it.
const char *TFTView_320x240::pinNodeName(uint32_t nodeNum)
{
    static char fallback[16];
    auto it = nodes.find(nodeNum);
    if (it != nodes.end() && it->second) {
        const char *lbl = lv_label_get_text(it->second->LV_OBJ_IDX(node_lbl_idx));
        if (lbl && lbl[0])
            return lbl;
        const char *lbs = lv_label_get_text(it->second->LV_OBJ_IDX(node_lbs_idx));
        if (lbs && lbs[0])
            return lbs;
    }
    snprintf(fallback, sizeof(fallback), "!%08x", (unsigned)nodeNum);
    return fallback;
}

// An unnamed channel shows as its modem preset ("LongFast"), which is what the settings screens
// already do — the name Jake sees here matches the name he sees there.
const char *TFTView_320x240::pinChannelName(uint8_t ch)
{
    if (ch >= c_max_channels)
        return "?";
    if (db.channel[ch].settings.name[0])
        return db.channel[ch].settings.name;
    return LoRaPresets::modemPresetToString(db.config.lora.modem_preset);
}

// The waypoint id for one of my pins. Derived rather than random so it survives a lost /pins.csv:
// re-deriving gives the same id, which means a retract still reaches the copies already out there.
static uint32_t waypointIdFor(uint32_t nodeNum, uint32_t pinId)
{
    uint32_t h = (nodeNum ^ (pinId * 2654435761u)) * 2246822519u;
    h ^= h >> 13;
    return h ? h : 1; // 0 means "no waypoint yet", so never hand back 0
}

void TFTView_320x240::sendPinWaypoint(const MapPin &p, bool retract)
{
    meshtastic_Waypoint wp = meshtastic_Waypoint_init_zero;
    wp.id = p.wpId ? p.wpId : waypointIdFor(ownNode, p.id);
    wp.has_latitude_i = true;
    wp.latitude_i = (int32_t)(p.lat * 1e7);
    wp.has_longitude_i = true;
    wp.longitude_i = (int32_t)(p.lon * 1e7);
    wp.locked_to = ownNode; // only I get to edit it
    strncpy(wp.name, p.label, sizeof(wp.name) - 1);
    // Retracting is the mesh convention: same waypoint id, expire already in the past. If the node
    // has no clock yet, 1 (one second past the epoch) is still unambiguously the past.
    if (retract)
        wp.expire = actTime > 60 ? (uint32_t)actTime - 60 : 1;

    uint32_t to = UINT32_MAX;
    uint8_t ch = 0;
    if (p.shareKind == ePinSharedToNode) {
        to = p.shareDest;
        auto it = nodes.find(to);
        if (it != nodes.end() && it->second)
            ch = (uint8_t)(unsigned long)it->second->user_data;
    } else if (p.shareKind == ePinSharedToChannel) {
        ch = (uint8_t)p.shareDest;
    }
    controller->sendWaypoint(to, ch, db.config.lora.hop_limit, wp);
}

// ---- Unshare that keeps trying ---------------------------------------------------------------
// An unshare used to be one packet, sent once, with nothing waiting on a reply. If the person it
// was aimed at was out of range or switched off at that moment, it was simply gone, and their copy
// of the pin was permanent - while our own screen cheerfully said "Not shared". So every
// retraction now goes on a list that survives the pin being deleted and survives a reboot, and
// comes off the list only when it times out.
//
// Two things drive the re-sends: a slow backoff, and hearing from somebody it is aimed at. The
// second is the one that actually lands - a packet from a node is proof they are in range right
// now, which is the only moment a retraction can possibly arrive.
static uint32_t retractInterval(uint16_t tries)
{
    if (tries < 2)
        return 60; // twice in the first couple of minutes, in case it was a momentary miss
    if (tries < 4)
        return 300;
    if (tries < 6)
        return 900;
    if (tries < 8)
        return 1800;
    if (tries < 12)
        return 3600;
    return 7200; // then a knock every couple of hours for the rest of the week
}

void TFTView_320x240::queueRetract(const MapPin &p)
{
    if (!p.wpId || p.shareKind == ePinNotShared || p.fromNode)
        return; // never shared, or it is theirs and was never ours to retract
    for (auto &r : pendingRetracts) {
        if (r.wpId == p.wpId) { // re-unsharing the same pin restarts the week, doesn't stack up
            r.kind = p.shareKind;
            r.dest = p.shareDest;
            r.lat = p.lat;
            r.lon = p.lon;
            r.giveUpAt = curtime + (time_t)kRetractDays * 86400;
            r.lastSend = curtime;
            r.tries = 1;
            return;
        }
    }
    PendingRetract r{};
    r.wpId = p.wpId;
    r.lat = p.lat;
    r.lon = p.lon;
    r.kind = p.shareKind;
    r.dest = p.shareDest;
    r.giveUpAt = curtime + (time_t)kRetractDays * 86400;
    r.lastSend = curtime; // the caller sends the first one immediately
    r.tries = 1;
    pendingRetracts.push_back(r);
}

// Sharing a pin again must clear any retraction still chasing it, or we would spend the week
// asking everybody to drop the pin we just handed them.
void TFTView_320x240::cancelRetract(uint32_t wpId)
{
    for (auto it = pendingRetracts.begin(); it != pendingRetracts.end(); ++it) {
        if (it->wpId == wpId) {
            pendingRetracts.erase(it);
            return;
        }
    }
}

bool TFTView_320x240::retractPendingFor(uint32_t wpId)
{
    if (!wpId)
        return false;
    for (auto &r : pendingRetracts)
        if (r.wpId == wpId)
            return true;
    return false;
}

void TFTView_320x240::sendRetract(PendingRetract &r)
{
    meshtastic_Waypoint wp = meshtastic_Waypoint_init_zero;
    wp.id = r.wpId;
    wp.has_latitude_i = true;
    wp.latitude_i = (int32_t)(r.lat * 1e7);
    wp.has_longitude_i = true;
    wp.longitude_i = (int32_t)(r.lon * 1e7);
    wp.locked_to = ownNode;
    wp.expire = actTime > 60 ? (uint32_t)actTime - 60 : 1;

    uint32_t to = UINT32_MAX;
    uint8_t ch = 0;
    if (r.kind == ePinSharedToNode) {
        to = r.dest;
        auto it = nodes.find(to);
        if (it != nodes.end() && it->second)
            ch = (uint8_t)(unsigned long)it->second->user_data;
    } else {
        ch = (uint8_t)r.dest;
    }
    controller->sendWaypoint(to, ch, db.config.lora.hop_limit, wp);
    r.lastSend = curtime;
    r.tries++;
    // Deliberately no savePins() here: this runs unattended for days and the count is not worth a
    // card write. What has to survive a reboot - the entry itself and its deadline - is already on
    // the card from queueRetract().
}

void TFTView_320x240::retractService(void)
{
    if (pendingRetracts.empty())
        return;

    // The clock can jump years forward the moment the mesh hands us real time. Slide the whole
    // schedule with it, or every deadline would look long past and the list would empty itself.
    if (retractLastService && curtime - retractLastService > 3600) {
        time_t jump = curtime - retractLastService;
        for (auto &r : pendingRetracts) {
            r.giveUpAt += jump;
            r.lastSend += jump;
        }
    }
    retractLastService = curtime;

    bool changed = false;
    for (auto it = pendingRetracts.begin(); it != pendingRetracts.end();) {
        if (curtime >= it->giveUpAt || it->tries >= kRetractMaxTries) {
            it = pendingRetracts.erase(it);
            changed = true;
        } else {
            ++it;
        }
    }
    if (changed)
        savePins();

    // One packet at a time, and never more than one every 30s across the whole list. This is a
    // shared radio channel; no unshare of ours is worth crowding it.
    static time_t lastAny = 0;
    if (curtime - lastAny < 30)
        return;
    for (auto &r : pendingRetracts) {
        if (curtime - r.lastSend >= (time_t)retractInterval(r.tries)) {
            sendRetract(r);
            lastAny = curtime;
            return;
        }
    }
}

// Somebody just spoke. If a retraction is aimed at them - or at a channel they are on - this is
// the best chance it will ever get, so take it regardless of where the backoff had got to.
void TFTView_320x240::retractOnNodeHeard(uint32_t nodeNum)
{
    if (pendingRetracts.empty() || nodeNum == ownNode)
        return;
    uint8_t ch = 0;
    auto it = nodes.find(nodeNum);
    if (it != nodes.end() && it->second)
        ch = (uint8_t)(unsigned long)it->second->user_data;
    for (auto &r : pendingRetracts) {
        bool aimedHere = (r.kind == ePinSharedToNode) ? (r.dest == nodeNum) : ((uint8_t)r.dest == ch);
        if (!aimedHere)
            continue;
        if (curtime - r.lastSend < 60) // a chatty node shouldn't turn into a transmitter
            continue;
        sendRetract(r);
        return; // one packet per thing we hear
    }
}

void TFTView_320x240::sharePin(uint32_t id, uint8_t kind, uint32_t dest)
{
    MapPin *p = findPin(id);
    if (!p || p->fromNode) // somebody else's pin isn't mine to hand around
        return;
    p->shareKind = kind;
    p->shareDest = dest;
    if (!p->wpId)
        p->wpId = waypointIdFor(ownNode, p->id);
    cancelRetract(p->wpId); // sharing it again calls off any retraction still chasing it
    sendPinWaypoint(*p, false);
    savePins();

    char msg[48];
    snprintf(msg, sizeof(msg), "Shared with %s",
             kind == ePinSharedToChannel ? pinChannelName((uint8_t)dest) : pinNodeName(dest));
    mapsShowNotice(msg);
}

void TFTView_320x240::unsharePin(uint32_t id)
{
    MapPin *p = findPin(id);
    if (!p || p->shareKind == ePinNotShared)
        return;
    if (!p->fromNode) {
        queueRetract(*p);          // remembered first: the send below is only the first attempt
        sendPinWaypoint(*p, true); // asks the mesh to drop it — cannot be forced, see the UI wording
    }
    p->shareKind = ePinNotShared;
    p->shareDest = 0;
    savePins();
    mapsShowNotice("Asked them to drop it - still asking");
}

// The plain-English line under each pin's name in the list.
void TFTView_320x240::pinShareText(const MapPin &p, char *out, size_t len)
{
    if (p.fromNode)
        snprintf(out, len, "From %s", pinNodeName(p.fromNode));
    else if (p.shareKind == ePinSharedToNode)
        snprintf(out, len, "Shared with %s", pinNodeName(p.shareDest));
    else if (p.shareKind == ePinSharedToChannel)
        snprintf(out, len, "Shared to %s", pinChannelName((uint8_t)p.shareDest));
    else
        snprintf(out, len, "Not shared");
}

// A waypoint arrived from somebody else. Same call handles a new pin, an update to one they
// already sent, and a retraction (expire set in the past).
void TFTView_320x240::handleWaypoint(uint32_t from, uint8_t ch, const meshtastic_Waypoint &wp)
{
    if (!wp.id)
        return;
    loadPins(); // the Maps app may never have been opened; don't let this be the thing that saves

    MapPin *p = findPinByWaypoint(wp.id);

    // Retraction. Only honour it from the node that shared it with us, so a stray packet can't
    // clear somebody else's pin off the map.
    bool expired = wp.expire && actTime > 0 && wp.expire <= (uint32_t)actTime;
    if (expired || (wp.expire && wp.expire <= 1)) {
        if (p && p->fromNode == from)
            deletePin(p->id);
        return;
    }

    float lat = wp.has_latitude_i ? wp.latitude_i * 1e-7f : 0.f;
    float lon = wp.has_longitude_i ? wp.longitude_i * 1e-7f : 0.f;
    if (lat == 0.f && lon == 0.f)
        return;

    if (p) {
        if (p->fromNode != from) // ours, or another node's — don't let a stranger move it
            return;
        p->lat = lat;
        p->lon = lon;
        if (wp.name[0]) {
            strncpy(p->label, wp.name, sizeof(p->label) - 1);
            p->label[sizeof(p->label) - 1] = 0;
            if (p->labelObj)
                lv_label_set_text(p->labelObj, p->label);
        }
        if (userMap)
            userMap->update(p->id, lat, lon);
        savePins();
        return;
    }

    MapPin np{};
    np.id = nextPinId++;
    np.lat = lat;
    np.lon = lon;
    np.color = kPinColors[np.id % kPinColorCount];
    np.whenEpoch = (uint32_t)actTime;
    np.fromNode = from;
    np.wpId = wp.id;
    np.shareKind = ePinNotShared; // it's shared *with* me; I'm not the one sharing it
    if (wp.name[0])
        strncpy(np.label, wp.name, sizeof(np.label) - 1);
    else
        snprintf(np.label, sizeof(np.label), "Pin from %s", pinNodeName(from));

    // The Maps app builds these on demand; with no map container yet there is nothing to parent
    // them to, so hold the pin and let loadPins/drawAllPins draw it when the app opens.
    if (maps_map_container) {
        np.marker = makePinMarker(np.color, true); // hollow ring: somebody else's
        np.labelObj = makePinLabel(np.label, np.color);
    }
    mapPins.push_back(np);
    if (userMap && np.marker)
        userMap->add(np.id, lat, lon, drawPinCB);
    savePins();

    char msg[64];
    snprintf(msg, sizeof(msg), "%s shared a pin", pinNodeName(from));
    mapsShowNotice(msg);
}

#if HAS_SDCARD && !HAS_SD_MMC && !ARCH_PORTDUINO
bool TFTView_320x240::savePins(void)
{
    // Both of these used to be reachable only from the Maps app, i.e. long after the card was
    // mounted. An incoming shared waypoint can now call them at any point after boot, so they have
    // to check the card is actually there first — same guard diagLog() already uses.
    if (!sdCard)
        return false;
    FsFile f = SDFs.open("/pins.csv", O_WRONLY | O_CREAT | O_TRUNC);
    if (!f)
        return false;
    char line[112];
    // The Nodes-on-map switch rides along here rather than in the protobuf config — one line, and
    // the old parser already skips anything that doesn't start with "<number>|", so a file written
    // by this build still loads on a build that predates it.
    snprintf(line, sizeof(line), "#nodes|%u\n", showNodesOnUserMap ? 1u : 0u);
    f.print(line);
    // Where Maps opens with no GPS fix, and the last view it opens at. Same trick as #nodes: a
    // build that does not know the line skips it.
    snprintf(line, sizeof(line), "#start|%u|%u|%.5f|%.5f|%u\n", (unsigned)mapsStartMode, mapsLastValid ? 1u : 0u,
             mapsLastLat, mapsLastLon, (unsigned)mapsLastZoom);
    f.print(line);
    for (auto &p : mapPins) {
        snprintf(line, sizeof(line), "%u|%.6f|%.6f|%u|%u|%s\n", (unsigned)p.id, p.lat, p.lon, (unsigned)p.color,
                 (unsigned)p.whenEpoch, p.label);
        f.print(line);
    }
    // Share state goes in its own "#share|" lines AFTER the pins, for two reasons: the loader has
    // to have the pin in hand before it can attach anything to it, and a build that predates
    // sharing skips every "#" line it doesn't know — so this file still opens cleanly there
    // instead of losing all the pins.
    for (auto &p : mapPins) {
        if (p.shareKind == ePinNotShared && !p.fromNode)
            continue;
        snprintf(line, sizeof(line), "#share|%u|%u|%u|%u|%u\n", (unsigned)p.id, (unsigned)p.shareKind, (unsigned)p.shareDest,
                 (unsigned)p.fromNode, (unsigned)p.wpId);
        f.print(line);
    }
    // Retractions still in flight. These outlive the pin they came from - a deleted shared pin
    // leaves one behind on purpose - so they are keyed by waypoint id and stand on their own.
    for (auto &r : pendingRetracts) {
        snprintf(line, sizeof(line), "#retract|%u|%u|%u|%.6f|%.6f|%u|%u\n", (unsigned)r.wpId, (unsigned)r.kind,
                 (unsigned)r.dest, r.lat, r.lon, (unsigned)r.giveUpAt, (unsigned)r.tries);
        f.print(line);
    }
    f.sync(); // force the write + directory entry out to the card before we drop the handle
    f.close();
    // Verify it actually landed: re-open and confirm content is there.
    FsFile v = SDFs.open("/pins.csv", O_RDONLY);
    bool ok = v && (mapPins.empty() || v.size() > 0);
    if (v)
        v.close();
    return ok;
}

void TFTView_320x240::loadPins(void)
{
    if (pinsLoaded)
        return;
    if (!sdCard) // no card mounted yet: stay unloaded so the Maps app still reads them later
        return;
    pinsLoaded = true;
    if (!SDFs.exists("/pins.csv")) {
        diagLog("pins load: /pins.csv MISSING (nothing was saved)");
        return;
    }
    FsFile f = SDFs.open("/pins.csv", O_RDONLY);
    if (!f) {
        diagLog("pins load: /pins.csv exists but open FAILED");
        return;
    }
    char line[160];
    while (f.fgets(line, sizeof(line)) > 0) { // SdFat line reader (keeps the trailing newline)
        // Settings line written by savePins(); everything else in the file is a pin.
        if (line[0] == '#') {
            if (!strncmp(line, "#nodes|", 7)) {
                showNodesOnUserMap = (line[7] != '0');
            } else if (!strncmp(line, "#start|", 7)) {
                // "#start|mode|valid|lat|lon|zoom"
                unsigned mode = 0, valid = 0, z = 0;
                float la = 0, lo = 0;
                if (sscanf(line + 7, "%u|%u|%f|%f|%u", &mode, &valid, &la, &lo, &z) == 5) {
                    mapsStartMode = mode ? 1 : 0;
                    mapsLastValid = valid && z >= 2 && z <= 20 && la >= -85 && la <= 85 && lo >= -180 && lo <= 180;
                    mapsLastLat = la;
                    mapsLastLon = lo;
                    mapsLastZoom = (uint8_t)z;
                }
            } else if (!strncmp(line, "#retract|", 9)) {
                // "#retract|wpid|kind|dest|lat|lon|giveup|tries"
                char *e = line + 9;
                unsigned wpid = strtoul(e, &e, 10);
                if (*e != '|')
                    continue;
                unsigned kind = strtoul(e + 1, &e, 10);
                if (*e != '|')
                    continue;
                unsigned dest = strtoul(e + 1, &e, 10);
                if (*e != '|')
                    continue;
                float rlat = strtof(e + 1, &e);
                if (*e != '|')
                    continue;
                float rlon = strtof(e + 1, &e);
                if (*e != '|')
                    continue;
                unsigned giveup = strtoul(e + 1, &e, 10);
                if (*e != '|')
                    continue;
                unsigned tries = strtoul(e + 1, &e, 10);
                if (!wpid)
                    continue;
                PendingRetract r{};
                r.wpId = wpid;
                r.kind = (uint8_t)kind;
                r.dest = dest;
                r.lat = rlat;
                r.lon = rlon;
                r.tries = (uint16_t)tries;
                // A deadline written before the mesh handed us real time is meaningless now, so
                // give it a fresh week rather than expiring it the instant it loads.
                r.giveUpAt =
                    (time_t)giveup > (time_t)1700000000 ? (time_t)giveup : curtime + (time_t)kRetractDays * 86400;
                // Try again shortly after boot: a device that just came on is often a device that
                // just went out, which is exactly when the missing node may be within reach again.
                r.lastSend = curtime - (time_t)retractInterval(r.tries) + 120;
                pendingRetracts.push_back(r);
            } else if (!strncmp(line, "#share|", 7)) {
                // "#share|id|kind|dest|from|wpid" — written after every pin, so the pin exists.
                char *e = line + 7;
                unsigned sid = strtoul(e, &e, 10);
                if (*e != '|')
                    continue;
                unsigned kind = strtoul(e + 1, &e, 10);
                if (*e != '|')
                    continue;
                unsigned dest = strtoul(e + 1, &e, 10);
                if (*e != '|')
                    continue;
                unsigned from = strtoul(e + 1, &e, 10);
                if (*e != '|')
                    continue;
                unsigned wpid = strtoul(e + 1, &e, 10);
                MapPin *sp = findPin(sid);
                if (sp) {
                    sp->shareKind = (uint8_t)kind;
                    sp->shareDest = dest;
                    sp->fromNode = from;
                    sp->wpId = wpid;
                    stylePinMarker(sp->marker, sp->color, sp->fromNode != 0); // ring if it's theirs
                }
            }
            continue;
        }
        // Parse "id|lat|lon|color|when|label" WITHOUT scanf %f. THE PINS BUG: on this
        // ESP32's newlib-nano, scanf's float conversion is compiled out, so sscanf("%f")
        // silently failed and EVERY saved pin was dropped on load (the file was fine — the
        // reader was broken). strtof/strtoul are unaffected.
        char *endp = line;
        unsigned id = strtoul(line, &endp, 10);
        if (*endp != '|')
            continue;
        float lat = strtof(endp + 1, &endp);
        if (*endp != '|')
            continue;
        float lon = strtof(endp + 1, &endp);
        if (*endp != '|')
            continue;
        unsigned color = strtoul(endp + 1, &endp, 10);
        if (*endp != '|')
            continue;
        unsigned when = strtoul(endp + 1, &endp, 10);
        if (*endp != '|')
            continue;
        // the label is everything after the 5th '|'
        const char *lbl = line;
        int bars = 0;
        while (*lbl && bars < 5) {
            if (*lbl == '|')
                bars++;
            lbl++;
        }
        MapPin p{};
        p.id = id;
        p.lat = lat;
        p.lon = lon;
        p.color = color ? color : kPinColors[id % kPinColorCount];
        p.whenEpoch = when;
        strncpy(p.label, lbl, sizeof(p.label) - 1);
        for (char *c = p.label; *c; c++)
            if (*c == '\n' || *c == '\r')
                *c = 0;
        // An arriving waypoint can pull the file in before the Maps app has ever been built, and
        // there is no container to parent a marker to yet. drawAllPins() fills them in on open.
        if (maps_map_container) {
            p.marker = makePinMarker(p.color);
            p.labelObj = makePinLabel(p.label, p.color);
        }
        mapPins.push_back(p);
        if (id >= nextPinId)
            nextPinId = id + 1;
    }
    f.close();
    char msg[48];
    snprintf(msg, sizeof(msg), "pins load: %u loaded from SD", (unsigned)mapPins.size());
    diagLog(msg);
}

// Append a line to /diaglog.txt (SD). Persistent, survives reboots — our only
// log channel on a board where serial resets the chip.
void TFTView_320x240::diagLog(const char *line)
{
    if (!sdCard)
        return;
    FsFile f = SDFs.open("/diaglog.txt", O_WRONLY | O_CREAT | O_APPEND);
    if (!f)
        return;
    f.print(line);
    f.print("\n");
    f.sync();
    f.close();
}
#else
bool TFTView_320x240::savePins(void) { return false; }
void TFTView_320x240::loadPins(void) { pinsLoaded = true; }
void TFTView_320x240::diagLog(const char *) {}
#endif

void TFTView_320x240::closePinsList(void)
{
    // Both are children of pins_overlay and die with it; null them so a stale pointer can
    // never be handed to lv_obj_clean() by a rebuild that arrives after the close.
    pins_list = nullptr;
    pins_search_ta = nullptr;
    if (places_timer)
        lv_timer_pause(places_timer); // nothing left to put results in
    if (pins_overlay) {
        lv_obj_delete_async(pins_overlay); // safe to call from within a child's event callback
        pins_overlay = nullptr;
    }
}

void TFTView_320x240::openPinsList(bool search)
{
    closePinsList();
    pinsSearchMode = search;
    pins_overlay = lv_obj_create(lv_layer_top());
    lv_obj_remove_style_all(pins_overlay);
    lv_obj_set_size(pins_overlay, 320, 240);
    lv_obj_set_style_bg_color(pins_overlay, lv_color_hex(0x000000), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(pins_overlay, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_clear_flag(pins_overlay, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t *title = lv_label_create(pins_overlay);
    lv_label_set_text(title, search ? "Find" : "Pins");
    lv_obj_set_style_text_color(title, lv_color_hex(0xffffff), LV_PART_MAIN);
    lv_obj_align(title, LV_ALIGN_TOP_LEFT, 12, 10);

    lv_obj_t *closeBtn = lv_btn_create(pins_overlay);
    lv_obj_set_size(closeBtn, 62, 28);
    lv_obj_align(closeBtn, LV_ALIGN_TOP_RIGHT, -8, 6);
    lv_obj_add_event_cb(closeBtn, [](lv_event_t *) { THIS->closePinsList(); }, LV_EVENT_CLICKED, NULL);
    lv_obj_t *cl = lv_label_create(closeBtn);
    lv_label_set_text(cl, "Close");
    lv_obj_center(cl);

    // "Add pin" — closes this list, then the next tap on the map places the pin.
    // This replaced holding the map: a hold has to be distinguished from a pan, so it
    // either fires while you're dragging or doesn't fire at all. Aiming a tap is
    // unambiguous, and you can see exactly where it's going.
    lv_obj_t *addBtn = lv_btn_create(pins_overlay);
    lv_obj_set_size(addBtn, 78, 28);
    lv_obj_align(addBtn, LV_ALIGN_TOP_RIGHT, -76, 6);
    lv_obj_set_style_bg_color(addBtn, lv_color_hex(0x30d158), LV_PART_MAIN);
    lv_obj_add_event_cb(
        addBtn,
        [](lv_event_t *) {
            THIS->closePinsList();
            if (THIS->measureStep)
                THIS->measureClear(); // one thing at a time: the next tap places the pin
            THIS->mapsAwaitPinTap = true;
            if (THIS->maps_hold_label) {
                lv_label_set_text(THIS->maps_hold_label, "tap the map to place a pin  (Pins to cancel)");
                lv_obj_clear_flag(THIS->maps_hold_label, LV_OBJ_FLAG_HIDDEN);
            }
        },
        LV_EVENT_CLICKED, NULL);
    lv_obj_t *al = lv_label_create(addBtn);
    lv_obj_set_style_text_font(al, &ui_font_montserrat_12, LV_PART_MAIN);
    lv_label_set_text(al, "Add pin");
    lv_obj_set_style_text_color(al, lv_color_hex(0x000000), LV_PART_MAIN);

    // Mesh nodes on/off. It lives here because this overlay is already "what gets drawn on my map",
    // and the top bar has no room left. Off by choice matters: on a busy mesh a few dozen rings will
    // bury the terrain the tiles were downloaded for.
    {
        // Header row, in the gap between the "Pins" title and "Add pin" — the list body starts at
        // y=42, so anything lower would sit on top of it.
        lv_obj_t *nodesBtn = lv_btn_create(pins_overlay);
        lv_obj_set_size(nodesBtn, 92, 28);
        lv_obj_align(nodesBtn, LV_ALIGN_TOP_LEFT, 56, 6);
        lv_obj_set_style_bg_color(nodesBtn, lv_color_hex(showNodesOnUserMap ? 0x0a84ff : 0x3a3a3c), LV_PART_MAIN);
        lv_obj_add_event_cb(
            nodesBtn,
            [](lv_event_t *) {
                THIS->setShowNodesOnUserMap(!THIS->showNodesOnUserMap);
                lv_async_call([](void *) { THIS->openPinsList(THIS->pinsSearchMode); }, nullptr); // rebuild so the label flips
            },
            LV_EVENT_CLICKED, NULL);
        lv_obj_t *nl = lv_label_create(nodesBtn);
        lv_obj_set_style_text_font(nl, &ui_font_montserrat_12, LV_PART_MAIN);
        lv_label_set_text(nl, showNodesOnUserMap ? "Nodes: ON" : "Nodes: OFF");
        lv_obj_center(nl);
    }
    lv_obj_center(al);

    // ---- the search box -------------------------------------------------------------------
    // Jake's note, D5: "Map: search possible offline?" Tiles are pictures and hold no text, so
    // searching the MAP offline cannot be done without a place-name database on the card. What
    // he is nearly always asking - where is my camp, where is Nick - is already in memory with
    // names and coordinates, so that is what this searches. Typed on the physical keyboard.
    pins_search_ta = lv_textarea_create(pins_overlay);
    lv_textarea_set_one_line(pins_search_ta, true);
    lv_textarea_set_max_length(pins_search_ta, sizeof(pinFilter) - 1);
    lv_textarea_set_placeholder_text(pins_search_ta, "Find a town, lake, peak, pin or node");
    lv_textarea_set_text(pins_search_ta, pinFilter); // survives the Nodes toggle rebuilding us
    lv_obj_set_size(pins_search_ta, 304, 34);
    lv_obj_align(pins_search_ta, LV_ALIGN_TOP_MID, 0, 40);
    lv_obj_set_style_text_font(pins_search_ta, &ui_font_montserrat_12, LV_PART_MAIN);
    // Dark, like everything else here. An unstyled lv_textarea is WHITE, which on this screen
    // looks like a rendering fault rather than a place to type. Seen on the device, not in a
    // build log.
    lv_obj_set_style_bg_color(pins_search_ta, lv_color_hex(0x1c1c1e), LV_PART_MAIN);
    lv_obj_set_style_border_color(pins_search_ta, lv_color_hex(0x3a3a3c), LV_PART_MAIN);
    lv_obj_set_style_border_width(pins_search_ta, 1, LV_PART_MAIN);
    lv_obj_set_style_radius(pins_search_ta, 8, LV_PART_MAIN);
    lv_obj_set_style_text_color(pins_search_ta, lv_color_hex(0xffffff), LV_PART_MAIN);
    lv_obj_set_style_text_color(pins_search_ta, lv_color_hex(0x6a6a70), LV_PART_TEXTAREA_PLACEHOLDER);
    lv_obj_set_style_bg_color(pins_search_ta, lv_color_hex(0x0a84ff), LV_PART_CURSOR);
    lv_obj_add_event_cb(
        pins_search_ta,
        [](lv_event_t *) {
            const char *t = lv_textarea_get_text(THIS->pins_search_ta);
            strncpy(THIS->pinFilter, t ? t : "", sizeof(THIS->pinFilter) - 1);
            THIS->pinFilter[sizeof(THIS->pinFilter) - 1] = 0;
            // Deferred: this handler belongs to the text box, and the rebuild empties the list
            // beside it. They are siblings rather than parent and child, so it would probably
            // survive - but "probably" is how this device learned to freeze mid-tap.
            lv_async_call([](void *) { THIS->rebuildPinRows(); }, nullptr);
            // Places come off the SD card, which takes a moment, so they wait until the typing
            // pauses. Pins and nodes above still answer every keystroke.
            if (THIS->places_timer) {
                lv_timer_reset(THIS->places_timer);
                lv_timer_resume(THIS->places_timer);
            }
        },
        LV_EVENT_VALUE_CHANGED, NULL);
    // Focused once, with no re-focusing guard: the guard would fight the trackball every
    // 400ms and you could never scroll the results. Tap the box to type again.
    {
        lv_group_t *g = lv_group_get_default();
        if (g) {
            lv_group_add_obj(g, pins_search_ta);
            lv_group_focus_obj(pins_search_ta);
        }
    }

    pins_list = lv_obj_create(pins_overlay);
    lv_obj_remove_style_all(pins_list);
    lv_obj_set_size(pins_list, 314, 158);
    lv_obj_align(pins_list, LV_ALIGN_TOP_MID, 0, 78);
    lv_obj_set_flex_flow(pins_list, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(pins_list, 6, LV_PART_MAIN);
    lv_obj_set_scroll_dir(pins_list, LV_DIR_VER);

    // One timer for the whole session, paused whenever there is nothing to search. Deleting and
    // recreating it on every open is how a stale pointer gets left behind.
    if (!places_timer) {
        places_timer = lv_timer_create(
            [](lv_timer_t *t) {
                lv_timer_pause(t);
                THIS->runPlaceSearch();
                THIS->rebuildPinRows();
            },
            350, NULL); // after typing pauses; a search takes a moment, so not on every key
    }
    lv_timer_pause(places_timer);
    if (pinFilter[0] && strcmp(placeQuery, pinFilter) != 0) { // a kept filter nobody has searched yet
        lv_timer_reset(places_timer);
        lv_timer_resume(places_timer);
    }

    rebuildPinRows();
}

// A quiet heading inside the results, so pins and nodes do not read as one jumbled list.
void TFTView_320x240::pinsSectionHeader(lv_obj_t *list, const char *text)
{
    lv_obj_t *h = lv_label_create(list);
    lv_label_set_text(h, text);
    lv_obj_set_style_text_font(h, &ui_font_montserrat_12, LV_PART_MAIN);
    lv_obj_set_style_text_color(h, lv_color_hex(0x8e8e93), LV_PART_MAIN);
}

// Does `hay` contain the already-lower-cased `needle`? Plain substring, no wildcards: on a
// four-inch screen with a thumb keyboard, "camp" should just work.
bool TFTView_320x240::nameContains(const char *hay, const char *needle)
{
    if (!needle[0])
        return true;
    if (!hay)
        return false;
    for (const char *h = hay; *h; h++) {
        const char *a = h;
        const char *b = needle;
        while (*a && *b) {
            const char ca = (*a >= 'A' && *a <= 'Z') ? *a + 32 : *a;
            if (ca != *b)
                break;
            a++;
            b++;
        }
        if (!*b)
            return true;
    }
    return false;
}

// One matched node: name, how far and which way, and a Go that puts the map on it.
void TFTView_320x240::pinsNodeRow(lv_obj_t *list, uint32_t num, const char *name, int32_t latI, int32_t lonI)
{
    lv_obj_t *row = lv_obj_create(list);
    lv_obj_remove_style_all(row);
    lv_obj_set_size(row, 302, 40);
    lv_obj_set_style_bg_color(row, lv_color_hex(0x16202c), LV_PART_MAIN); // blue-tinted: not a pin
    lv_obj_set_style_bg_opa(row, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_set_style_radius(row, 8, LV_PART_MAIN);
    lv_obj_clear_flag(row, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t *dot = lv_obj_create(row);
    lv_obj_remove_style_all(dot);
    lv_obj_set_size(dot, 12, 12);
    lv_obj_set_style_radius(dot, LV_RADIUS_CIRCLE, LV_PART_MAIN);
    lv_obj_set_style_border_color(dot, lv_color_hex(0x64d2ff), LV_PART_MAIN);
    lv_obj_set_style_border_width(dot, 2, LV_PART_MAIN);
    lv_obj_align(dot, LV_ALIGN_LEFT_MID, 8, 0);

    lv_obj_t *nm = lv_label_create(row);
    lv_label_set_text(nm, name);
    lv_obj_set_style_text_color(nm, lv_color_hex(0xffffff), LV_PART_MAIN);
    lv_obj_set_width(nm, 140);
    lv_label_set_long_mode(nm, LV_LABEL_LONG_DOT);
    tui_one_line(nm); // LONG_DOT needs a pinned height - see TuiLabel.h
    lv_obj_align(nm, LV_ALIGN_LEFT_MID, 28, -6);

    char away[40] = "";
    awayText(latI * 1e-7, lonI * 1e-7, away, sizeof(away));
    lv_obj_t *aw = lv_label_create(row);
    lv_label_set_text(aw, away[0] ? away : "node");
    lv_obj_set_style_text_font(aw, &ui_font_montserrat_12, LV_PART_MAIN);
    lv_obj_set_style_text_color(aw, lv_color_hex(0x8e8e93), LV_PART_MAIN);
    lv_obj_align(aw, LV_ALIGN_LEFT_MID, 28, 10);

    lv_obj_t *go = lv_btn_create(row);
    lv_obj_set_size(go, 44, 28);
    lv_obj_align(go, LV_ALIGN_RIGHT_MID, -8, 0);
    lv_obj_add_event_cb(
        go,
        [](lv_event_t *e) {
            // The node number is all we carry; look the position up again when the tap lands,
            // because a node can move between the list being drawn and the button being hit.
            const uint32_t n = (uint32_t)(uintptr_t)lv_event_get_user_data(e);
            lv_async_call(
                [](void *ud) {
                    const uint32_t nn = (uint32_t)(uintptr_t)ud;
                    int32_t la = 0, lo = 0;
                    if (!tdeck_node_position(nn, &la, &lo))
                        return;
                    THIS->closePinsList();
                    THIS->showNodeOnUserMap(nn, la, lo);
                },
                (void *)(uintptr_t)n);
        },
        LV_EVENT_CLICKED, (void *)(uintptr_t)num);
    lv_obj_t *gl = lv_label_create(go);
    lv_label_set_text(gl, "Go");
    lv_obj_set_style_text_font(gl, &ui_font_montserrat_12, LV_PART_MAIN);
    lv_obj_center(gl);
}

// "1.4 mi NE" / "320 ft S", or empty when we do not know where WE are. Same arithmetic the
// pin rows already use; pulled out so both say the same thing the same way.
void TFTView_320x240::awayText(double lat, double lon, char *out, size_t n)
{
    out[0] = 0;
    int32_t ourLat = 0, ourLon = 0;
    if (!tdeck_gps_position(&ourLat, &ourLon))
        return;
    const double a = ourLat * 1e-7 * M_PI / 180.0, b = ourLon * 1e-7 * M_PI / 180.0;
    const double c = lat * M_PI / 180.0, d = lon * M_PI / 180.0;
    const double dLat = c - a, dLon = d - b;
    const double hv = sin(dLat / 2) * sin(dLat / 2) + cos(a) * cos(c) * sin(dLon / 2) * sin(dLon / 2);
    const double m = 6371000.0 * 2 * atan2(sqrt(hv), sqrt(1 - hv));
    const double yy = sin(dLon) * cos(c), xx = cos(a) * sin(c) - sin(a) * cos(c) * cos(dLon);
    double brg = atan2(yy, xx) * 180.0 / M_PI;
    if (brg < 0)
        brg += 360.0;
    static const char *kPts[8] = {"N", "NE", "E", "SE", "S", "SW", "W", "NW"};
    const char *pt = kPts[(int)((brg + 22.5) / 45.0) % 8];
    char dist[20];
    fmtDistance(m, dist, sizeof(dist));
    snprintf(out, n, "%s %s", dist, pt);
}

// The device's one Units switch - Meshtastic's own config.display.units, the same setting the
// weather widget's F/C flips. The UI's copy updates the instant it is changed (see the Maps menu).
bool TFTView_320x240::mapsMetric(void) const
{
    return db.config.display.units == meshtastic_Config_DisplayConfig_DisplayUnits_METRIC;
}

void TFTView_320x240::fmtDistance(double m, char *out, size_t n)
{
    // Feet only up to 1,000 - "4903 ft" (the ruler's first result on the device) is hard to read at
    // a glance, "0.93 mi" is not. Two decimals under 10, one under 100, whole numbers beyond.
    if (mapsMetric()) {
        if (m < 1000)
            snprintf(out, n, "%d m", (int)(m + 0.5));
        else if (m < 10000)
            snprintf(out, n, "%.2f km", m / 1000.0);
        else if (m < 100000)
            snprintf(out, n, "%.1f km", m / 1000.0);
        else
            snprintf(out, n, "%d km", (int)(m / 1000.0 + 0.5));
    } else {
        if (m < 304.8)
            snprintf(out, n, "%d ft", (int)(m * 3.28084 + 0.5));
        else if (m < 16093.4)
            snprintf(out, n, "%.2f mi", m / 1609.34);
        else if (m < 160934)
            snprintf(out, n, "%.1f mi", m / 1609.34);
        else
            snprintf(out, n, "%d mi", (int)(m / 1609.34 + 0.5));
    }
}

// ---- places: the offline place-name search ---------------------------------------------------
// Jake, 2026-09-30: "How hard would it be to be able to search in cities, lakes, ponds, towns, etc
// on the TDeck maps?" - then "Do it for all usa", "Same goes for Europe". The data and the search
// are PlaceNames.cpp; this is the part you see. Searched around the MAP'S CENTRE, not the GPS: you
// pan to where you are going and ask what is there.
void TFTView_320x240::runPlaceSearch(void)
{
    if (!pins_overlay)
        return;
    strncpy(placeQuery, pinFilter, sizeof(placeQuery) - 1);
    placeQuery[sizeof(placeQuery) - 1] = 0;
    placeHitCount = 0;
    memset(&placeInfo, 0, sizeof(placeInfo));
    if (strlen(pinFilter) < 2 || !sdCard)
        return; // one letter matches half the world; PlaceNames decides what 2 and 3 letters get
    if (!placeHits) {
        placeHits = (PlaceHit *)heap_caps_malloc(sizeof(PlaceHit) * kMaxPlaceHits, MALLOC_CAP_SPIRAM);
        if (!placeHits)
            return;
    }
    float lat = 0, lon = 0;
    int32_t gla = 0, glo = 0;
    if (userMap)
        userMap->getCenter(lat, lon);
    else if (tdeck_gps_position(&gla, &glo)) {
        lat = gla * 1e-7f;
        lon = glo * 1e-7f;
    }
    // 1.5 seconds at most. A normal search takes a fraction of that; the budget is for a card
    // that is having a slow day, which must never become a frozen screen.
    placeHitCount = placenames_search(pinFilter, lat, lon, placeHits, kMaxPlaceHits, 1500, &placeInfo);
    ILOG_INFO("places: %d hits, %u files, %u reads, %lu ms%s", placeHitCount, (unsigned)placeInfo.files,
              (unsigned)placeInfo.reads, (unsigned long)placeInfo.ms, placeInfo.truncated ? " (time budget hit)" : "");
}

// One found place: name, what it is and how far, then Pin (keep it) and Go (show me).
void TFTView_320x240::placeRow(lv_obj_t *list, int idx)
{
    const PlaceHit &h = placeHits[idx];
    lv_obj_t *row = lv_obj_create(list);
    lv_obj_remove_style_all(row);
    lv_obj_set_size(row, 302, 40);
    lv_obj_set_style_bg_color(row, lv_color_hex(0x221d12), LV_PART_MAIN); // amber-tinted: a place
    lv_obj_set_style_bg_opa(row, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_set_style_radius(row, 8, LV_PART_MAIN);
    lv_obj_clear_flag(row, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t *dot = lv_obj_create(row); // the same yellow ring the map draws when you Go to it
    lv_obj_remove_style_all(dot);
    lv_obj_set_size(dot, 12, 12);
    lv_obj_set_style_radius(dot, LV_RADIUS_CIRCLE, LV_PART_MAIN);
    lv_obj_set_style_border_color(dot, lv_color_hex(0xffd60a), LV_PART_MAIN);
    lv_obj_set_style_border_width(dot, 3, LV_PART_MAIN);
    lv_obj_align(dot, LV_ALIGN_LEFT_MID, 8, 0);

    lv_obj_t *nm = lv_label_create(row);
    lv_label_set_text(nm, h.name);
    lv_obj_set_style_text_color(nm, lv_color_hex(0xffffff), LV_PART_MAIN);
    lv_obj_set_width(nm, 176);
    lv_label_set_long_mode(nm, LV_LABEL_LONG_DOT);
    tui_one_line(nm); // LONG_DOT needs a pinned height - see TuiLabel.h
    lv_obj_align(nm, LV_ALIGN_LEFT_MID, 28, -7);

    // "lake  1.4 mi NE" from where you are when there is a fix, else how far from the map's centre
    char where[40] = "", sub[64];
    awayText(h.lat, h.lon, where, sizeof(where));
    if (!where[0])
        fmtDistance(h.km * 1000.0, where, sizeof(where));
    snprintf(sub, sizeof(sub), "%s  %s", placenames_kind_name(h.kind), where);
    lv_obj_t *sb = lv_label_create(row);
    lv_label_set_text(sb, sub);
    lv_obj_set_style_text_font(sb, &ui_font_montserrat_12, LV_PART_MAIN);
    lv_obj_set_style_text_color(sb, lv_color_hex(0x8e8e93), LV_PART_MAIN);
    lv_obj_set_width(sb, 176);
    lv_label_set_long_mode(sb, LV_LABEL_LONG_DOT);
    tui_one_line(sb);
    lv_obj_align(sb, LV_ALIGN_LEFT_MID, 28, 10);

    lv_obj_t *pin = lv_btn_create(row);
    lv_obj_set_size(pin, 40, 28);
    lv_obj_align(pin, LV_ALIGN_RIGHT_MID, -56, 0);
    lv_obj_set_style_bg_color(pin, lv_color_hex(0x3a3a3c), LV_PART_MAIN);
    lv_obj_add_event_cb(
        pin,
        [](lv_event_t *e) {
            lv_async_call([](void *ud) { THIS->pinPlace((int)(uintptr_t)ud); }, lv_event_get_user_data(e));
        },
        LV_EVENT_CLICKED, (void *)(uintptr_t)idx);
    lv_obj_t *pl = lv_label_create(pin);
    lv_label_set_text(pl, "Pin");
    lv_obj_set_style_text_font(pl, &ui_font_montserrat_12, LV_PART_MAIN);
    lv_obj_center(pl);

    lv_obj_t *go = lv_btn_create(row);
    lv_obj_set_size(go, 44, 28);
    lv_obj_align(go, LV_ALIGN_RIGHT_MID, -8, 0);
    lv_obj_add_event_cb(
        go,
        [](lv_event_t *e) {
            // Deferred: Go closes this overlay, and this button is inside it.
            lv_async_call([](void *ud) { THIS->goToPlace((int)(uintptr_t)ud); }, lv_event_get_user_data(e));
        },
        LV_EVENT_CLICKED, (void *)(uintptr_t)idx);
    lv_obj_t *gl = lv_label_create(go);
    lv_label_set_text(gl, "Go");
    lv_obj_set_style_text_font(gl, &ui_font_montserrat_12, LV_PART_MAIN);
    lv_obj_center(gl);
}

void TFTView_320x240::goToPlace(int idx)
{
    if (!placeHits || idx < 0 || idx >= placeHitCount)
        return;
    const PlaceHit h = placeHits[idx]; // a copy: nothing below may touch the list, but be sure
    closePinsList();
    if (!userMap)
        return;
    userMap->setZoom(placenames_kind_zoom(h.kind)); // a city seen whole, a spring up close
    userMap->setScrolledPosition(h.lat, h.lon);
    updateMapsZoom();
    setFoundMarker(h.lat, h.lon, h.name);
}

// Keep a found place as a pin: then it has Share, and it is on the map for good.
void TFTView_320x240::pinPlace(int idx)
{
    if (!placeHits || idx < 0 || idx >= placeHitCount || !userMap)
        return;
    const PlaceHit &h = placeHits[idx];
    MapPin p{};
    p.id = nextPinId++;
    p.lat = h.lat;
    p.lon = h.lon;
    p.color = kPinColors[p.id % kPinColorCount];
    p.whenEpoch = (uint32_t)actTime;
    // The label holds 23 bytes. Cut on a character boundary: half of an "ü" is not a letter, and
    // LVGL draws it as a box.
    size_t n = strlen(h.name);
    if (n > sizeof(p.label) - 1) {
        n = sizeof(p.label) - 1;
        while (n > 0 && ((uint8_t)h.name[n] & 0xC0) == 0x80)
            n--;
    }
    memcpy(p.label, h.name, n);
    p.label[n] = 0;
    p.marker = makePinMarker(p.color);
    p.labelObj = makePinLabel(p.label, p.color);
    mapPins.push_back(p);
    userMap->add(p.id, p.lat, p.lon, drawPinCB);
    if (!savePins())
        mapsShowNotice("Pin SAVE FAILED (SD?)");
    // Redraw the list, where the new pin now heads the Pins section - that IS the confirmation.
    lv_async_call([](void *) { THIS->rebuildPinRows(); }, nullptr);
}

// The yellow ring and name tag on whatever you last searched for. One of them, reused.
void TFTView_320x240::setFoundMarker(float lat, float lon, const char *name)
{
    if (!userMap || !markerParent())
        return;
    if (!found_marker) {
        found_marker = lv_obj_create(markerParent());
        lv_obj_remove_style_all(found_marker);
        lv_obj_set_size(found_marker, 20, 20);
        lv_obj_set_style_radius(found_marker, LV_RADIUS_CIRCLE, LV_PART_MAIN);
        lv_obj_set_style_bg_opa(found_marker, LV_OPA_TRANSP, LV_PART_MAIN);
        lv_obj_set_style_border_color(found_marker, lv_color_hex(0xffd60a), LV_PART_MAIN);
        lv_obj_set_style_border_width(found_marker, 4, LV_PART_MAIN);
        lv_obj_set_style_outline_color(found_marker, lv_color_hex(0x000000), LV_PART_MAIN); // shows on pale tiles
        lv_obj_set_style_outline_width(found_marker, 1, LV_PART_MAIN);
        lv_obj_add_flag(found_marker, LV_OBJ_FLAG_HIDDEN);
        lv_obj_clear_flag(found_marker, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_clear_flag(found_marker, LV_OBJ_FLAG_CLICKABLE);
        found_label = makePinLabel(name, 0xffd60a);
    } else if (found_label) {
        lv_label_set_text(found_label, name);
    }
    if (!drawFoundCB) {
        drawFoundCB = [this](uint32_t, uint16_t x, uint16_t y, uint8_t zoom) {
            if (!found_marker)
                return;
            if (!x && !y && !zoom) {
                markerHide(found_marker);
                markerHide(found_label);
                return;
            }
            markerShow(found_marker, (int16_t)(x - 10), (int16_t)(y - 10), foundLastX, foundLastY);
            if (found_label)
                markerShow(found_label, (int16_t)(x + 13), (int16_t)(y - 9), foundLastLX, foundLastLY);
        };
    }
    if (foundActive)
        userMap->update(kFoundMarkerId, lat, lon);
    else
        userMap->add(kFoundMarkerId, lat, lon, drawFoundCB);
    foundActive = true;
    userMap->forceRedraw(true);
}

// ---- the ruler: distance and direction between two points --------------------------------------
// Jake, 2026-09-30: "can we do a measure button, inbetween two pins? idk how." Tap the ruler, tap
// one point, tap another. A tap near a pin snaps to the pin, so pin-to-pin is just two taps on the
// pins; anywhere else on the map works too. The line and its two dots are ordinary map objects, so
// they follow panning and zooming like the pins do.
namespace {
void bearingDistance(double la1, double lo1, double la2, double lo2, double &meters, const char *&dir)
{
    const double a = la1 * M_PI / 180.0, b = lo1 * M_PI / 180.0;
    const double c = la2 * M_PI / 180.0, d = lo2 * M_PI / 180.0;
    const double dLat = c - a, dLon = d - b;
    const double hv = sin(dLat / 2) * sin(dLat / 2) + cos(a) * cos(c) * sin(dLon / 2) * sin(dLon / 2);
    meters = 6371000.0 * 2 * atan2(sqrt(hv), sqrt(1 - hv));
    const double yy = sin(dLon) * cos(c), xx = cos(a) * sin(c) - sin(a) * cos(c) * cos(dLon);
    double brg = atan2(yy, xx) * 180.0 / M_PI;
    if (brg < 0)
        brg += 360.0;
    static const char *kPts[8] = {"N", "NE", "E", "SE", "S", "SW", "W", "NW"};
    dir = kPts[(int)((brg + 22.5) / 45.0) % 8];
}
} // namespace

void TFTView_320x240::measureShowText(void)
{
    if (!maps_measure_label)
        return;
    if (!measureStep) {
        lv_obj_add_flag(maps_measure_label, LV_OBJ_FLAG_HIDDEN);
        return;
    }
    char buf[120];
    if (measureStep == 1) {
        snprintf(buf, sizeof(buf), "Measure: tap the first point\n(tap a pin to start from it)");
    } else if (measureStep == 2) {
        snprintf(buf, sizeof(buf), "Now tap the second point");
    } else {
        double m = 0;
        const char *dir = "";
        bearingDistance(measALat, measALon, measBLat, measBLon, m, dir);
        char dist[20];
        fmtDistance(m, dist, sizeof(dist));
        if (measAName[0] && measBName[0])
            snprintf(buf, sizeof(buf), "%s %s  %s to %s\nTap the map to measure again", dist, dir, measAName, measBName);
        else if (measAName[0])
            snprintf(buf, sizeof(buf), "%s %s from %s\nTap the map to measure again", dist, dir, measAName);
        else if (measBName[0])
            snprintf(buf, sizeof(buf), "%s %s to %s\nTap the map to measure again", dist, dir, measBName);
        else
            snprintf(buf, sizeof(buf), "%s %s, straight line\nTap the map to measure again", dist, dir);
    }
    lv_label_set_text(maps_measure_label, buf);
    lv_obj_clear_flag(maps_measure_label, LV_OBJ_FLAG_HIDDEN);
    lv_obj_align(maps_measure_label, LV_ALIGN_TOP_MID, 0, 38);
}

// Put the dots and the line where the two points are now. Called by the map whenever it redraws
// its objects (the two dots are map objects), so it follows every pan and zoom.
void TFTView_320x240::measureRedraw(void)
{
    if (!userMap || !markerParent())
        return;
    if (!measure_line) {
        measure_line = lv_line_create(markerParent());
        lv_obj_set_style_line_width(measure_line, 3, LV_PART_MAIN);
        lv_obj_set_style_line_color(measure_line, lv_color_hex(0xffd60a), LV_PART_MAIN);
        lv_obj_set_style_line_rounded(measure_line, true, LV_PART_MAIN);
        lv_obj_clear_flag(measure_line, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_add_flag(measure_line, LV_OBJ_FLAG_HIDDEN);
        for (int i = 0; i < 2; i++) {
            measure_dot[i] = lv_obj_create(markerParent());
            lv_obj_remove_style_all(measure_dot[i]);
            lv_obj_set_size(measure_dot[i], 12, 12);
            lv_obj_set_style_radius(measure_dot[i], LV_RADIUS_CIRCLE, LV_PART_MAIN);
            lv_obj_set_style_bg_color(measure_dot[i], lv_color_hex(0xffd60a), LV_PART_MAIN);
            lv_obj_set_style_bg_opa(measure_dot[i], LV_OPA_COVER, LV_PART_MAIN);
            lv_obj_set_style_border_color(measure_dot[i], lv_color_hex(0x000000), LV_PART_MAIN);
            lv_obj_set_style_border_width(measure_dot[i], 2, LV_PART_MAIN);
            lv_obj_clear_flag(measure_dot[i], LV_OBJ_FLAG_CLICKABLE);
            lv_obj_clear_flag(measure_dot[i], LV_OBJ_FLAG_SCROLLABLE);
            lv_obj_add_flag(measure_dot[i], LV_OBJ_FLAG_HIDDEN);
        }
    }
    const int pts = measureStep >= 3 ? 2 : (measureStep == 2 ? 1 : 0);
    int16_t x[2] = {0, 0}, y[2] = {0, 0};
    bool known[2] = {false, false};
    for (int i = 0; i < pts; i++) {
        // geoToScreen fills in x/y even for a point off the edge (it only refuses absurd ones), so
        // the line still runs off the screen towards a far end you have panned away from.
        known[i] = userMap->geoToScreen(i ? measBLat : measALat, i ? measBLon : measALon, x[i], y[i]) ||
                   (x[i] || y[i]);
    }
    for (int i = 0; i < 2; i++) {
        const bool show = i < pts && known[i] && x[i] > -20 && x[i] < 340 && y[i] > -20 && y[i] < 230;
        if (show) {
            lv_obj_set_pos(measure_dot[i], x[i] - 6, y[i] - 6);
            lv_obj_clear_flag(measure_dot[i], LV_OBJ_FLAG_HIDDEN);
        } else {
            lv_obj_add_flag(measure_dot[i], LV_OBJ_FLAG_HIDDEN);
        }
    }
    if (pts == 2 && known[0] && known[1]) {
        // An lv_line's points are relative to the line object, so put the object at the corner of
        // the two ends - that also copes with an end above or left of the screen.
        const int16_t x0 = x[0] < x[1] ? x[0] : x[1], y0 = y[0] < y[1] ? y[0] : y[1];
        measurePts[0] = {(lv_value_precise_t)(x[0] - x0), (lv_value_precise_t)(y[0] - y0)};
        measurePts[1] = {(lv_value_precise_t)(x[1] - x0), (lv_value_precise_t)(y[1] - y0)};
        lv_line_set_points(measure_line, measurePts, 2);
        lv_obj_set_pos(measure_line, x0, y0);
        lv_obj_clear_flag(measure_line, LV_OBJ_FLAG_HIDDEN);
    } else {
        lv_obj_add_flag(measure_line, LV_OBJ_FLAG_HIDDEN);
    }
}

void TFTView_320x240::measureClear(void)
{
    if (userMap) {
        userMap->remove(kMeasureIdA);
        userMap->remove(kMeasureIdB);
    }
    measureStep = 0;
    measAName[0] = measBName[0] = 0;
    if (measure_line)
        lv_obj_add_flag(measure_line, LV_OBJ_FLAG_HIDDEN);
    for (lv_obj_t *d : measure_dot)
        if (d)
            lv_obj_add_flag(d, LV_OBJ_FLAG_HIDDEN);
    measureShowText();
    if (maps_measure_btn)
        lv_obj_set_style_bg_color(maps_measure_btn, lv_color_hex(0x2c2c2e), LV_PART_MAIN);
}

// The ruler button: start measuring, or put the ruler away.
void TFTView_320x240::measureToggle(void)
{
    if (measureStep) {
        measureClear();
        return;
    }
    mapsAwaitPinTap = false; // one thing at a time: the next tap is a measuring tap
    if (maps_hold_label)
        lv_obj_add_flag(maps_hold_label, LV_OBJ_FLAG_HIDDEN);
    measureStep = 1;
    if (maps_measure_btn)
        lv_obj_set_style_bg_color(maps_measure_btn, lv_color_hex(0x0a84ff), LV_PART_MAIN);
    measureShowText();
}

// A tap on the map while measuring. (sx, sy) is where on the map it landed, for snapping to a pin.
void TFTView_320x240::measureTap(float lat, float lon, int16_t sx, int16_t sy)
{
    if (!userMap)
        return;
    // Snap to the nearest pin within a fingertip (24px): pin to pin is what Jake asked for.
    const char *snapped = "";
    int best = 24 * 24 + 1;
    for (auto &p : mapPins) {
        int16_t px, py;
        if (!userMap->geoToScreen(p.lat, p.lon, px, py))
            continue;
        const int d2 = (px - sx) * (px - sx) + (py - sy) * (py - sy);
        if (d2 < best) {
            best = d2;
            lat = p.lat;
            lon = p.lon;
            snapped = p.label;
        }
    }
    if (!drawMeasureCB)
        drawMeasureCB = [this](uint32_t, uint16_t, uint16_t, uint8_t) { measureRedraw(); };
    if (measureStep == 1 || measureStep == 3) { // the first point - or a fresh start after a result
        userMap->remove(kMeasureIdB);
        measALat = lat;
        measALon = lon;
        strncpy(measAName, snapped, sizeof(measAName) - 1);
        measAName[sizeof(measAName) - 1] = 0;
        measBName[0] = 0;
        userMap->remove(kMeasureIdA);
        userMap->add(kMeasureIdA, lat, lon, drawMeasureCB);
        measureStep = 2;
    } else {
        measBLat = lat;
        measBLon = lon;
        strncpy(measBName, snapped, sizeof(measBName) - 1);
        measBName[sizeof(measBName) - 1] = 0;
        userMap->remove(kMeasureIdB);
        userMap->add(kMeasureIdB, lat, lon, drawMeasureCB);
        measureStep = 3;
    }
    measureRedraw();
    measureShowText();
}

void TFTView_320x240::clearFoundMarker(void)
{
    if (foundActive && userMap)
        userMap->remove(kFoundMarkerId);
    foundActive = false;
    markerHide(found_marker);
    markerHide(found_label);
}

// The results. Split out of openPinsList so a keystroke redraws the list WITHOUT tearing down
// the box you are typing into.
void TFTView_320x240::rebuildPinRows(void)
{

    if (!pins_list)
        return;
    lv_obj_t *list = pins_list;
    lv_obj_clean(list);

    // Lower-case a string into a small buffer, so matching is case-insensitive without
    // dragging in a locale. "camp" has to find "Camp Gate".
    char needle[24];
    {
        size_t i = 0;
        for (; pinFilter[i] && i < sizeof(needle) - 1; i++)
            needle[i] = (pinFilter[i] >= 'A' && pinFilter[i] <= 'Z') ? pinFilter[i] + 32 : pinFilter[i];
        needle[i] = 0;
    }
    const bool filtering = needle[0] != 0;

    if (mapPins.empty() && !filtering) {
        lv_obj_t *empty = lv_label_create(list);
        lv_label_set_text(empty, "No pins yet.\nTap Add pin, then tap the map.\n\nThe box above finds towns, lakes, peaks\nand your nodes too.");
        lv_obj_set_style_text_color(empty, lv_color_hex(0x8e8e93), LV_PART_MAIN);
        return;
    }

    // A-Z by name, which is the one ordering Jake asked for. Sorted by pointer so the pins vector
    // itself keeps its id order — everything else (findPin, the file, the map ids) leans on that.
    std::vector<MapPin *> sorted;
    sorted.reserve(mapPins.size());
    for (auto &p : mapPins)
        sorted.push_back(&p);
    std::sort(sorted.begin(), sorted.end(), [](const MapPin *a, const MapPin *b) {
        const char *x = a->label, *y = b->label;
        for (; *x && *y; ++x, ++y) {
            char cx = (*x >= 'A' && *x <= 'Z') ? *x + 32 : *x; // case-insensitive: "apple" by "Apple"
            char cy = (*y >= 'A' && *y <= 'Z') ? *y + 32 : *y;
            if (cx != cy)
                return cx < cy;
        }
        return *y != 0;
    });

    int shownPins = 0;
    for (MapPin *pp : sorted) {
        MapPin &p = *pp;
        if (filtering && !nameContains(p.label, needle))
            continue;
        shownPins++;
        lv_obj_t *row = lv_obj_create(list);
        lv_obj_remove_style_all(row);
        lv_obj_set_size(row, 302, 74); // share line, then the coordinates line, under the buttons
        lv_obj_set_style_bg_color(row, lv_color_hex(0x1c1c1e), LV_PART_MAIN);
        lv_obj_set_style_bg_opa(row, LV_OPA_COVER, LV_PART_MAIN);
        lv_obj_set_style_radius(row, 8, LV_PART_MAIN);
        lv_obj_clear_flag(row, LV_OBJ_FLAG_SCROLLABLE);

        // Matches the map: filled dot for my pin, hollow ring for one shared with me.
        lv_obj_t *dot = lv_obj_create(row);
        lv_obj_remove_style_all(dot);
        lv_obj_set_size(dot, 14, 14);
        lv_obj_set_style_radius(dot, LV_RADIUS_CIRCLE, LV_PART_MAIN);
        if (p.fromNode) {
            lv_obj_set_style_bg_opa(dot, LV_OPA_TRANSP, LV_PART_MAIN);
            lv_obj_set_style_border_color(dot, lv_color_hex(p.color), LV_PART_MAIN);
            lv_obj_set_style_border_width(dot, 3, LV_PART_MAIN);
        } else {
            lv_obj_set_style_bg_color(dot, lv_color_hex(p.color), LV_PART_MAIN);
            lv_obj_set_style_bg_opa(dot, LV_OPA_COVER, LV_PART_MAIN);
        }
        lv_obj_align(dot, LV_ALIGN_TOP_LEFT, 8, 8);

        bool mine = (p.fromNode == 0);
        bool shared = (p.shareKind != ePinNotShared);

        lv_obj_t *name = lv_label_create(row);
        lv_label_set_text(name, p.label);
        lv_obj_set_style_text_color(name, lv_color_hex(0xffffff), LV_PART_MAIN);
        lv_obj_set_width(name, 78); // pulled in to make room for Share; long names still ellipsize
        lv_label_set_long_mode(name, LV_LABEL_LONG_DOT);
        tui_one_line(name); // LONG_DOT needs a pinned height - see TuiLabel.h
        lv_obj_align(name, LV_ALIGN_TOP_LEFT, 30, 6);

        // Jake, 2026-08-26: sharing is a button now, sitting right after the name, and it flips to
        // Unshare once the pin is out there. The line underneath went back to just reporting the
        // state, because two things you can tap that do the same job is one thing too many.
        // Somebody else's pin gets no button at all — it isn't mine to hand around.
        if (mine) {
            lv_obj_t *shr = lv_btn_create(row);
            lv_obj_set_size(shr, 56, 28);
            lv_obj_align(shr, LV_ALIGN_TOP_LEFT, 112, 2);
            lv_obj_set_style_bg_color(shr, lv_color_hex(shared ? 0x5a5a5e : 0x0a84ff), LV_PART_MAIN);
            lv_obj_add_event_cb(
                shr,
                [](lv_event_t *e) {
                    uint32_t id = (uint32_t)(uintptr_t)lv_event_get_user_data(e);
                    MapPin *sp = THIS->findPin(id);
                    if (!sp)
                        return;
                    if (sp->shareKind != ePinNotShared) // already out there: ask before pulling it back
                        lv_async_call([](void *ud) { THIS->openPinConfirm((uint32_t)(uintptr_t)ud, ePinNotShared, 0); },
                                      (void *)(uintptr_t)id);
                    else
                        lv_async_call([](void *ud) { THIS->openSharePicker((uint32_t)(uintptr_t)ud); },
                                      (void *)(uintptr_t)id);
                },
                LV_EVENT_CLICKED, (void *)(uintptr_t)p.id);
            lv_obj_t *sl = lv_label_create(shr);
            lv_label_set_text(sl, shared ? "Unshare" : "Share");
            lv_obj_set_style_text_font(sl, &ui_font_montserrat_12, LV_PART_MAIN);
            lv_obj_center(sl);
        }

        // Name (rename), Go (center map), Del — the rest of the top row, right of Share.
        lv_obj_t *ren = lv_btn_create(row);
        lv_obj_set_size(ren, 40, 28);
        lv_obj_align(ren, LV_ALIGN_TOP_LEFT, 172, 2);
        lv_obj_set_style_bg_color(ren, lv_color_hex(0x3a3a3c), LV_PART_MAIN);
        lv_obj_add_event_cb(
            ren,
            [](lv_event_t *e) {
                uint32_t id = (uint32_t)(uintptr_t)lv_event_get_user_data(e);
                lv_async_call([](void *ud) { THIS->openRenamePin((uint32_t)(uintptr_t)ud); }, (void *)(uintptr_t)id);
            },
            LV_EVENT_CLICKED, (void *)(uintptr_t)p.id);
        lv_obj_t *rl = lv_label_create(ren);
        lv_label_set_text(rl, "Name");
        lv_obj_set_style_text_font(rl, &ui_font_montserrat_12, LV_PART_MAIN);
        lv_obj_center(rl);

        lv_obj_t *go = lv_btn_create(row);
        lv_obj_set_size(go, 40, 28);
        lv_obj_align(go, LV_ALIGN_TOP_LEFT, 216, 2);
        lv_obj_add_event_cb(
            go,
            [](lv_event_t *e) {
                uint32_t id = (uint32_t)(uintptr_t)lv_event_get_user_data(e);
                THIS->centerOnPin(id);
                THIS->closePinsList();
            },
            LV_EVENT_CLICKED, (void *)(uintptr_t)p.id);
        lv_obj_t *gl = lv_label_create(go);
        lv_label_set_text(gl, "Go");
        lv_obj_center(gl);

        lv_obj_t *del = lv_btn_create(row);
        lv_obj_set_size(del, 40, 28);
        lv_obj_align(del, LV_ALIGN_TOP_LEFT, 260, 2);
        lv_obj_set_style_bg_color(del, lv_color_hex(0x8a2a24), LV_PART_MAIN);
        lv_obj_add_event_cb(
            del,
            [](lv_event_t *e) {
                uint32_t id = (uint32_t)(uintptr_t)lv_event_get_user_data(e);
                THIS->deletePin(id);
                lv_async_call([](void *) { THIS->openPinsList(THIS->pinsSearchMode); }, nullptr); // rebuild after this event
            },
            LV_EVENT_CLICKED, (void *)(uintptr_t)p.id);
        lv_obj_t *dl = lv_label_create(del);
        lv_label_set_text(dl, "Del");
        lv_obj_center(dl);

        // The share line. Full width, plain English, and purely a readout now that the Share
        // button above does the acting — Jake liked the sentence, so it stays; it just no longer
        // pretends to be a control. Somebody else's pin reads "From <them>".
        char status[80];
        pinShareText(p, status, sizeof(status));
        // An unshare is not over when you tap it - it is over when it lands, or when we give up a
        // week later. Say so, rather than showing a flat "Not shared" that may not be true yet.
        bool asking = (mine && !shared && retractPendingFor(p.wpId));
        if (asking)
            strncat(status, " - still asking", sizeof(status) - strlen(status) - 1);

        lv_obj_t *strip = lv_obj_create(row);
        lv_obj_remove_style_all(strip);
        lv_obj_set_size(strip, 294, 20);
        lv_obj_align(strip, LV_ALIGN_TOP_LEFT, 4, 32);
        lv_obj_set_style_radius(strip, 5, LV_PART_MAIN);
        lv_obj_clear_flag(strip, LV_OBJ_FLAG_SCROLLABLE);
        if (mine) {
            lv_obj_set_style_bg_color(strip, lv_color_hex(shared ? 0x0a3a1c : 0x2c2c2e), LV_PART_MAIN);
            lv_obj_set_style_bg_opa(strip, LV_OPA_COVER, LV_PART_MAIN);
        }

        lv_obj_t *st = lv_label_create(strip);
        lv_label_set_text(st, status);
        lv_obj_set_style_text_font(st, &ui_font_montserrat_12, LV_PART_MAIN);
        lv_obj_set_style_text_color(st, lv_color_hex(mine ? (shared ? 0x30d158 : 0x8e8e93) : 0x64d2ff), LV_PART_MAIN);
        lv_obj_set_width(st, 286);
        lv_label_set_long_mode(st, LV_LABEL_LONG_DOT);
        tui_one_line(st); // LONG_DOT needs a pinned height - see TuiLabel.h
        lv_obj_align(st, LV_ALIGN_LEFT_MID, 6, 0);

        // Jake, 2026-09-18: "more info on pins. lat, long." Six decimal places is about 11 cm,
        // which is more than a hand-dropped pin is worth but is the form every map and GPS
        // expects, so it can be typed straight into anything else. How far away and which way
        // rides along when there is a fix: on a hillside that is the number you actually want.
        char coords[80];
        snprintf(coords, sizeof(coords), "%.6f, %.6f", (double)p.lat, (double)p.lon);
        int32_t ourLat, ourLon;
        if (tdeck_gps_position(&ourLat, &ourLon)) {
            const double a = ourLat * 1e-7 * M_PI / 180.0, b = ourLon * 1e-7 * M_PI / 180.0;
            const double c = p.lat * M_PI / 180.0, d = p.lon * M_PI / 180.0;
            const double dLat = c - a, dLon = d - b;
            const double hv = sin(dLat / 2) * sin(dLat / 2) + cos(a) * cos(c) * sin(dLon / 2) * sin(dLon / 2);
            const double m = 6371000.0 * 2 * atan2(sqrt(hv), sqrt(1 - hv));
            const double yy = sin(dLon) * cos(c), xx = cos(a) * sin(c) - sin(a) * cos(c) * cos(dLon);
            double brg = atan2(yy, xx) * 180.0 / M_PI;
            if (brg < 0)
                brg += 360.0;
            static const char *kPts[8] = {"N", "NE", "E", "SE", "S", "SW", "W", "NW"};
            const char *pt = kPts[(int)((brg + 22.5) / 45.0) % 8];
            char dist[20], away[32];
            fmtDistance(m, dist, sizeof(dist));
            snprintf(away, sizeof(away), "   %s %s", dist, pt);
            strncat(coords, away, sizeof(coords) - strlen(coords) - 1);
        }
        lv_obj_t *co = lv_label_create(row);
        lv_label_set_text(co, coords);
        lv_obj_set_style_text_font(co, &ui_font_montserrat_12, LV_PART_MAIN);
        lv_obj_set_style_text_color(co, lv_color_hex(0x8e8e93), LV_PART_MAIN);
        lv_obj_set_width(co, 286);
        lv_label_set_long_mode(co, LV_LABEL_LONG_DOT);
        tui_one_line(co); // LONG_DOT needs a pinned height - see TuiLabel.h
        lv_obj_align(co, LV_ALIGN_TOP_LEFT, 10, 54);
    }

    // ---- places: from the card - above the nodes, since this is mostly what the box is for now ----
    // Two groups, in whichever order PlaceNames decided (placenames_search): Cities are world-wide
    // suggestions, biggest first ("san" -> San Jose, San Francisco, San Diego - Jake, 2026-09-30),
    // and Nearby is everything around the map's centre. The hits arrive already in display order.
    int shownPlaces = 0;
    bool placesPending = false;
    if (filtering && strlen(pinFilter) >= 2) {
        if (strcmp(placeQuery, pinFilter) != 0) {
            placesPending = true; // the timer searches once the typing pauses
            pinsSectionHeader(list, "Places  (searching...)");
        } else if (placeHitCount > 0 && placeHits) {
            int lastGroup = -1;
            for (int i = 0; i < placeHitCount; i++) {
                if (placeHits[i].group != lastGroup) {
                    lastGroup = placeHits[i].group;
                    if (lastGroup)
                        pinsSectionHeader(list, "Cities");
                    else
                        pinsSectionHeader(list, placeInfo.truncated ? "Nearby  (nearest found so far)" : "Nearby");
                }
                placeRow(list, i);
            }
            shownPlaces = placeHitCount;
            // GeoNames is CC BY: credit it wherever its names are shown. USGS asks for the same.
            lv_obj_t *cr = lv_label_create(list);
            lv_label_set_text(cr, "Place names: USGS GNIS, GeoNames (CC BY 4.0)");
            lv_obj_set_style_text_font(cr, &ui_font_montserrat_12, LV_PART_MAIN);
            lv_obj_set_style_text_color(cr, lv_color_hex(0x5a5a5e), LV_PART_MAIN);
        }
    }

    // ---- nodes, but only while searching -------------------------------------------------
    // With an empty box this screen is exactly what it always was: your pins. Type something
    // and the people on your mesh join in, because "where is Nick" is the same question as
    // "where is my camp" and it would be strange to answer only one of them here.
    int shownNodes = 0, moreNodes = 0;
    if (filtering) {
        // 250 node numbers is a kilobyte. The tft task has a 16KB stack (measured headroom is
        // in @@mem), so it would fit - but this runs on every keystroke, nested inside LVGL's
        // own draw recursion, and PSRAM costs nothing for the length of one call.
        uint32_t *nums = (uint32_t *)heap_caps_malloc(sizeof(uint32_t) * 260, MALLOC_CAP_SPIRAM);
        if (nums) {
            const int n = tdeck_nodes_list(nums, 260);
            for (int i = 0; i < n; i++) {
                int32_t nlat = 0, nlon = 0;
                if (!tdeck_node_position(nums[i], &nlat, &nlon))
                    continue; // no position: nothing for a MAP search to show you
                const char *nm = tdeck_node_name(nums[i]);
                if (!nm || !nameContains(nm, needle))
                    continue;
                if (shownNodes >= 12) { // a long list of near-misses is not a search result
                    moreNodes++;
                    continue;
                }
                shownNodes++;
                if (shownNodes == 1)
                    pinsSectionHeader(list, "Nodes");
                pinsNodeRow(list, nums[i], nm, nlat, nlon);
            }
            heap_caps_free(nums);
        }
    }

    if (moreNodes) {
        lv_obj_t *more = lv_label_create(list);
        char msg[48];
        snprintf(msg, sizeof(msg), "and %d more node%s - type a bit more", moreNodes, moreNodes == 1 ? "" : "s");
        lv_label_set_text(more, msg);
        lv_obj_set_style_text_color(more, lv_color_hex(0x8e8e93), LV_PART_MAIN);
        lv_obj_set_style_text_font(more, &ui_font_montserrat_12, LV_PART_MAIN);
    }

    if (filtering && !shownPins && !shownNodes && !shownPlaces && !placesPending) {
        // Say WHY nothing came back - "no results" alone cannot tell a typo from a card with no
        // place names on it, and those need opposite things from you.
        char msg[200];
        if (strlen(pinFilter) < 2)
            snprintf(msg, sizeof(msg), "No pin or node called \"%s\".\nType 2 letters or more to search\ntowns, lakes and peaks too.", pinFilter);
        else if (!placeInfo.files)
            snprintf(msg, sizeof(msg), "Nothing called \"%s\".\n\nNo place names on this card yet:\nGear > Place names for search.", pinFilter);
        else if (!placeInfo.haveHere && strlen(pinFilter) >= 3)
            snprintf(msg, sizeof(msg), "Nothing called \"%s\" nearby.\n\nThis area's names are not on the\ncard: Gear > Place names for search.", pinFilter);
        else
            snprintf(msg, sizeof(msg), "Nothing called \"%s\" near here.\nSearches look around the map's\ncentre - pan there first.", pinFilter);
        lv_obj_t *none = lv_label_create(list);
        lv_label_set_text(none, msg);
        lv_obj_set_style_text_color(none, lv_color_hex(0x8e8e93), LV_PART_MAIN);
        lv_obj_set_style_text_font(none, &ui_font_montserrat_12, LV_PART_MAIN);
    }

    // Deleting a shared pin still leaves us asking the mesh to drop their copies, and that has no
    // row to sit on any more. One quiet line so it is never happening invisibly.
    int orphans = 0;
    for (auto &r : pendingRetracts) {
        bool hasRow = false;
        for (auto &p : mapPins)
            if (p.wpId == r.wpId)
                hasRow = true;
        if (!hasRow)
            orphans++;
    }
    if (orphans) {
        char foot[72];
        snprintf(foot, sizeof(foot), "Still asking the mesh to drop %d deleted pin%s", orphans, orphans == 1 ? "" : "s");
        lv_obj_t *fl = lv_label_create(list);
        lv_label_set_text(fl, foot);
        lv_obj_set_style_text_font(fl, &ui_font_montserrat_12, LV_PART_MAIN);
        lv_obj_set_style_text_color(fl, lv_color_hex(0x8e8e93), LV_PART_MAIN);
    }
}

// ---- Share picker: who do you want this pin to go to? ---------------------------------------
// Channels first (a channel reaches everybody on it), then every node we've heard from. Picking
// one opens the confirm card rather than sending straight away.
void TFTView_320x240::closeSharePicker(void)
{
    if (share_overlay) {
        lv_obj_delete_async(share_overlay);
        share_overlay = nullptr;
    }
}

void TFTView_320x240::openSharePicker(uint32_t id)
{
    closePinsList();
    closeSharePicker();
    sharing_pin_id = id;
    MapPin *p = findPin(id);
    if (!p)
        return;

    share_overlay = lv_obj_create(lv_layer_top());
    lv_obj_remove_style_all(share_overlay);
    lv_obj_set_size(share_overlay, 320, 240);
    lv_obj_set_style_bg_color(share_overlay, lv_color_hex(0x000000), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(share_overlay, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_clear_flag(share_overlay, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t *title = lv_label_create(share_overlay);
    char t[48];
    snprintf(t, sizeof(t), "Share \"%s\" with", p->label);
    lv_label_set_text(title, t);
    lv_obj_set_style_text_color(title, lv_color_hex(0xffffff), LV_PART_MAIN);
    lv_obj_set_width(title, 236);
    lv_label_set_long_mode(title, LV_LABEL_LONG_DOT);
    tui_one_line(title); // LONG_DOT needs a pinned height - see TuiLabel.h
    lv_obj_align(title, LV_ALIGN_TOP_LEFT, 12, 10);

    lv_obj_t *closeBtn = lv_btn_create(share_overlay);
    lv_obj_set_size(closeBtn, 62, 28);
    lv_obj_align(closeBtn, LV_ALIGN_TOP_RIGHT, -8, 6);
    lv_obj_add_event_cb(
        closeBtn,
        [](lv_event_t *) {
            THIS->closeSharePicker();
            lv_async_call([](void *) { THIS->openPinsList(THIS->pinsSearchMode); }, nullptr);
        },
        LV_EVENT_CLICKED, NULL);
    lv_obj_t *cl = lv_label_create(closeBtn);
    lv_label_set_text(cl, "Back");
    lv_obj_center(cl);

    lv_obj_t *list = lv_obj_create(share_overlay);
    lv_obj_remove_style_all(list);
    lv_obj_set_size(list, 314, 194);
    lv_obj_align(list, LV_ALIGN_TOP_MID, 0, 42);
    lv_obj_set_flex_flow(list, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(list, 6, LV_PART_MAIN);
    lv_obj_set_scroll_dir(list, LV_DIR_VER);

    // The destination is packed into the callback's user_data: high bit set = a channel index,
    // otherwise a nodenum. Nodenums never use the top bit, so the two can't be confused.
    auto addChoice = [&](const char *text, const char *sub, uint32_t packed, uint32_t accent) {
        lv_obj_t *row = lv_btn_create(list);
        lv_obj_set_size(row, 302, sub ? 42 : 34);
        lv_obj_set_style_bg_color(row, lv_color_hex(0x1c1c1e), LV_PART_MAIN);
        lv_obj_set_style_radius(row, 8, LV_PART_MAIN);
        lv_obj_add_event_cb(
            row,
            [](lv_event_t *e) {
                // Picking a destination no longer sends anything on its own — it asks first.
                uint32_t packed = (uint32_t)(uintptr_t)lv_event_get_user_data(e);
                uint32_t pinId = THIS->sharing_pin_id;
                if (packed & 0x80000000u)
                    THIS->openPinConfirm(pinId, ePinSharedToChannel, packed & 0x7fffffffu);
                else
                    THIS->openPinConfirm(pinId, ePinSharedToNode, packed);
            },
            LV_EVENT_CLICKED, (void *)(uintptr_t)packed);

        lv_obj_t *bar = lv_obj_create(row);
        lv_obj_remove_style_all(bar);
        lv_obj_set_size(bar, 4, sub ? 28 : 20);
        lv_obj_set_style_radius(bar, 2, LV_PART_MAIN);
        lv_obj_set_style_bg_color(bar, lv_color_hex(accent), LV_PART_MAIN);
        lv_obj_set_style_bg_opa(bar, LV_OPA_COVER, LV_PART_MAIN);
        lv_obj_align(bar, LV_ALIGN_LEFT_MID, 4, 0);

        lv_obj_t *lbl = lv_label_create(row);
        lv_label_set_text(lbl, text);
        lv_obj_set_style_text_color(lbl, lv_color_hex(0xffffff), LV_PART_MAIN);
        lv_obj_set_width(lbl, 272);
        lv_label_set_long_mode(lbl, LV_LABEL_LONG_DOT);
        tui_one_line(lbl); // LONG_DOT needs a pinned height - see TuiLabel.h
        lv_obj_align(lbl, LV_ALIGN_TOP_LEFT, 16, sub ? 3 : 7);
        if (sub) {
            lv_obj_t *s = lv_label_create(row);
            lv_label_set_text(s, sub);
            lv_obj_set_style_text_font(s, &ui_font_montserrat_12, LV_PART_MAIN);
            lv_obj_set_style_text_color(s, lv_color_hex(0x8e8e93), LV_PART_MAIN);
            lv_obj_align(s, LV_ALIGN_TOP_LEFT, 16, 22);
        }
    };

    for (uint8_t i = 0; i < c_max_channels; i++) {
        if (db.channel[i].role == meshtastic_Channel_Role_DISABLED)
            continue;
        addChoice(pinChannelName(i), "everyone on this channel", 0x80000000u | i, 0x0a84ff);
    }

    int nodeCount = 0;
    for (auto &it : nodes) {
        if (it.first == ownNode || !it.second)
            continue;
        addChoice(pinNodeName(it.first), nullptr, it.first, 0xbf5af2);
        nodeCount++;
    }

    if (!nodeCount) {
        lv_obj_t *none = lv_label_create(list);
        lv_label_set_text(none, "No other nodes heard yet.");
        lv_obj_set_style_text_font(none, &ui_font_montserrat_12, LV_PART_MAIN);
        lv_obj_set_style_text_color(none, lv_color_hex(0x8e8e93), LV_PART_MAIN);
    }
}

// ---- "Are you sure?" ------------------------------------------------------------------------
// Jake, 2026-08-26: "maybe a prompt after clicking a channel to share to... same when clicking the
// unshare button." Both directions get one. Sharing puts a place he cares about in front of other
// people, and unsharing is a *request* the mesh cannot be forced to honour — anybody out of range
// when it goes out keeps their copy. Neither belongs to a stray brush of the screen.
void TFTView_320x240::closePinConfirm(void)
{
    if (confirm_overlay) {
        lv_obj_delete_async(confirm_overlay);
        confirm_overlay = nullptr;
    }
}

void TFTView_320x240::openPinConfirm(uint32_t id, uint8_t kind, uint32_t dest)
{
    closePinConfirm();
    MapPin *p = findPin(id);
    if (!p)
        return;
    confirm_pin_id = id;
    confirm_kind = kind;
    confirm_dest = dest;

    // Unsharing reads who it is going out to off the pin; sharing reads it off the tapped row.
    bool unshare = (kind == ePinNotShared);
    const char *who = unshare ? (p->shareKind == ePinSharedToChannel ? pinChannelName((uint8_t)p->shareDest)
                                                                    : pinNodeName(p->shareDest))
                              : (kind == ePinSharedToChannel ? pinChannelName((uint8_t)dest) : pinNodeName(dest));

    char body[144];
    if (unshare)
        snprintf(body, sizeof(body), "Asks %s to drop it. Keeps asking for a week - if they never come back in range, they keep it.", who);
    else if (kind == ePinSharedToChannel)
        snprintf(body, sizeof(body), "\"%s\" goes out to everyone on %s.", p->label, who);
    else
        snprintf(body, sizeof(body), "\"%s\" goes out to %s.", p->label, who);

    // Dims whatever list is underneath and swallows taps, so the two buttons are the only way out.
    confirm_overlay = lv_obj_create(lv_layer_top());
    lv_obj_remove_style_all(confirm_overlay);
    lv_obj_set_size(confirm_overlay, 320, 240);
    lv_obj_set_style_bg_color(confirm_overlay, lv_color_hex(0x000000), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(confirm_overlay, LV_OPA_70, LV_PART_MAIN);
    lv_obj_clear_flag(confirm_overlay, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(confirm_overlay, LV_OBJ_FLAG_CLICKABLE);

    lv_obj_t *card = lv_obj_create(confirm_overlay);
    lv_obj_remove_style_all(card);
    lv_obj_set_size(card, 280, 140);
    lv_obj_center(card);
    lv_obj_set_style_bg_color(card, lv_color_hex(0x1c1c1e), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(card, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_set_style_radius(card, 10, LV_PART_MAIN);
    lv_obj_set_style_border_color(card, lv_color_hex(0x3a3a3c), LV_PART_MAIN);
    lv_obj_set_style_border_width(card, 1, LV_PART_MAIN);
    lv_obj_clear_flag(card, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t *title = lv_label_create(card);
    lv_label_set_text(title, unshare ? "Stop sharing this pin?" : "Share this pin?");
    lv_obj_set_style_text_color(title, lv_color_hex(0xffffff), LV_PART_MAIN);
    lv_obj_align(title, LV_ALIGN_TOP_LEFT, 14, 14);

    lv_obj_t *msg = lv_label_create(card);
    lv_label_set_long_mode(msg, LV_LABEL_LONG_WRAP);
    lv_obj_set_width(msg, 252);
    lv_label_set_text(msg, body);
    lv_obj_set_style_text_font(msg, &ui_font_montserrat_12, LV_PART_MAIN);
    lv_obj_set_style_text_color(msg, lv_color_hex(0x8e8e93), LV_PART_MAIN);
    lv_obj_align(msg, LV_ALIGN_TOP_LEFT, 14, 40);

    // Cancel on the left, where a mis-aimed tap is least costly.
    lv_obj_t *cancel = lv_btn_create(card);
    lv_obj_set_size(cancel, 120, 34);
    lv_obj_align(cancel, LV_ALIGN_BOTTOM_LEFT, 12, -12);
    lv_obj_set_style_bg_color(cancel, lv_color_hex(0x3a3a3c), LV_PART_MAIN);
    lv_obj_add_event_cb(cancel, [](lv_event_t *) { THIS->closePinConfirm(); }, LV_EVENT_CLICKED, NULL);
    lv_obj_t *cl = lv_label_create(cancel);
    lv_label_set_text(cl, "Cancel");
    lv_obj_center(cl);

    lv_obj_t *ok = lv_btn_create(card);
    lv_obj_set_size(ok, 120, 34);
    lv_obj_align(ok, LV_ALIGN_BOTTOM_RIGHT, -12, -12);
    lv_obj_set_style_bg_color(ok, lv_color_hex(unshare ? 0x8a5a24 : 0x0a84ff), LV_PART_MAIN);
    lv_obj_add_event_cb(
        ok,
        [](lv_event_t *) {
            uint32_t id = THIS->confirm_pin_id;
            uint8_t kind = THIS->confirm_kind;
            uint32_t dest = THIS->confirm_dest;
            THIS->closePinConfirm();
            if (kind == ePinNotShared)
                THIS->unsharePin(id);
            else
                THIS->sharePin(id, kind, dest);
            THIS->closeSharePicker(); // no-op when the unshare came from the pins list
            lv_async_call([](void *) { THIS->openPinsList(THIS->pinsSearchMode); }, nullptr);
        },
        LV_EVENT_CLICKED, NULL);
    lv_obj_t *okl = lv_label_create(ok);
    lv_label_set_text(okl, unshare ? "Unshare" : "Share");
    lv_obj_center(okl);
}

// Full-screen, readable memory/crash readout — the "hard to see the numbers" fix.
// Opened by tapping the top-bar readout. Tap anywhere to close.
void TFTView_320x240::showDiagnostics(void)
{
    lv_obj_t *ov = lv_obj_create(lv_layer_top());
    lv_obj_remove_style_all(ov);
    lv_obj_set_size(ov, 320, 240);
    lv_obj_set_style_bg_color(ov, lv_color_hex(0x000000), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(ov, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_clear_flag(ov, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(ov, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(
        ov, [](lv_event_t *e) { lv_obj_delete_async((lv_obj_t *)lv_event_get_target(e)); }, LV_EVENT_CLICKED, NULL);

    lv_obj_t *title = lv_label_create(ov);
    lv_label_set_text(title, "Diagnostics");
    lv_obj_set_style_text_color(title, lv_color_hex(0xffffff), LV_PART_MAIN);
    lv_obj_set_style_text_font(title, &ui_font_montserrat_20, LV_PART_MAIN);
    lv_obj_align(title, LV_ALIGN_TOP_MID, 0, 12);

    lv_obj_t *body = lv_label_create(ov);
    char stall[112] = "";
    if (tdeck_prev_stall_ms()) // the freeze detector's verdict from the previous session
        snprintf(stall, sizeof(stall), "\nLoop stalled in %s for %lus\nspiLock: %s", tdeck_prev_stall_thread(),
                 (unsigned long)(tdeck_prev_stall_ms() / 1000), tdeck_prev_stall_lock());
    char buf[384];
    snprintf(buf, sizeof(buf),
             "Last restart:  %s%s\n\n"
             "Fast RAM   free %luk   low %luk\n"
             "PSRAM      free %luk   low %luk\n\n"
             "Previous run's worst:\n"
             "   fast %luk    psram %luk",
             tdeck_prev_reason_str(), stall, (unsigned long)(tdeck_free_heap() / 1024),
             (unsigned long)(tdeck_min_free_heap() / 1024), (unsigned long)(tdeck_free_psram() / 1024),
             (unsigned long)(tdeck_min_free_psram() / 1024), (unsigned long)(tdeck_prev_heap_low() / 1024),
             (unsigned long)(tdeck_prev_psram_low() / 1024));
    lv_label_set_text(body, buf);
    lv_obj_set_style_text_color(body, lv_color_hex(0xffffff), LV_PART_MAIN);
    lv_obj_set_style_text_font(body, &ui_font_montserrat_14, LV_PART_MAIN);
    lv_obj_align(body, LV_ALIGN_TOP_LEFT, 16, 56);

    lv_obj_t *hint = lv_label_create(ov);
    lv_label_set_text(hint, "tap to close");
    lv_obj_set_style_text_color(hint, lv_color_hex(0x8e8e93), LV_PART_MAIN);
    lv_obj_align(hint, LV_ALIGN_BOTTOM_MID, 0, -12);
}

// Once per boot, when SD is up: append a line to /diaglog.txt if the last restart
// was a genuine fault. A persistent crash history that survives reboots (serial is
// dead on this board), decodable later.
void TFTView_320x240::logDiagBoot(void)
{
    static bool done = false;
    if (done)
        return;
#if HAS_SDCARD && !HAS_SD_MMC && !ARCH_PORTDUINO
    if (!sdCard) // wait until the card is mounted before writing
        return;
#endif
    done = true;
    if (!tdeck_prev_reason_bad()) // only log real faults, not clean power-ons/restarts
        return;
    char line[320]; // the stall text grew to name the loop service too
    char when[80];
    tdeck_prev_when(when, sizeof(when)); // uptime, last-seen time and firmware of the run that died
    if (tdeck_prev_stall_ms())
        snprintf(line, sizeof(line),
                 "restart=%s  stalled_in=%s  stalled_for=%lus  spilock=[%s]  psram_low=%luk  ram_low=%luk %s",
                 tdeck_prev_reason_str(), tdeck_prev_stall_thread(), (unsigned long)(tdeck_prev_stall_ms() / 1000),
                 tdeck_prev_stall_lock(), (unsigned long)(tdeck_prev_psram_low() / 1024),
                 (unsigned long)(tdeck_prev_heap_low() / 1024), when);
    else
        snprintf(line, sizeof(line), "restart=%s  psram_low=%luk  ram_low=%luk %s", tdeck_prev_reason_str(),
                 (unsigned long)(tdeck_prev_psram_low() / 1024), (unsigned long)(tdeck_prev_heap_low() / 1024), when);
    diagLog(line);
}

// Apply a new name to a pin and persist it.
void TFTView_320x240::renamePin(uint32_t id, const char *name)
{
    MapPin *p = findPin(id);
    if (!p || !name || !name[0])
        return;
    strncpy(p->label, name, sizeof(p->label) - 1);
    p->label[sizeof(p->label) - 1] = 0;
    for (char *c = p->label; *c; c++)
        if (*c == '|' || *c == '\n' || *c == '\r') // keep the CSV parseable
            *c = ' ';
    if (p->labelObj) // update the name tag shown on the map
        lv_label_set_text(p->labelObj, p->label);
    savePins();
}

void TFTView_320x240::closeRenamePin(void)
{
    endTextEntry(); // stop the focus guard before its textarea is deleted
    if (rename_overlay) {
        lv_obj_delete_async(rename_overlay);
        rename_overlay = nullptr;
        rename_ta = nullptr;
    }
}

// Focus a textarea for the T-Deck's PHYSICAL keyboard and keep it focused. The trackball's
// encoder can wander the LVGL focus, so a light guard timer re-grabs it. This is the same
// proven pattern the WiFi entry + Notes editor use — no on-screen (virtual) keyboard.
void TFTView_320x240::beginTextEntry(lv_obj_t *ta)
{
    // ⚠️ endTextEntry() FIRST. It clears text_entry_ta as well as deleting the timer, so
    // setting the field before calling it left text_entry_ta null - and the guard's callback
    // checks that field before re-focusing. The guard has therefore never actually guarded
    // anything since it was written; the rename box only kept focus because nothing on that
    // overlay competes for it. Found while adding the pins search, 2026-09-19.
    endTextEntry(); // never stack two guards
    text_entry_ta = ta;
    lv_group_t *g = lv_group_get_default();
    if (g) {
        lv_group_add_obj(g, ta);
        lv_group_focus_obj(ta);
    }
    text_entry_guard = lv_timer_create(
        [](lv_timer_t *) {
            lv_group_t *g = lv_group_get_default();
            if (g && THIS->text_entry_ta && lv_group_get_focused(g) != THIS->text_entry_ta)
                lv_group_focus_obj(THIS->text_entry_ta);
        },
        400, NULL);
}

void TFTView_320x240::endTextEntry(void)
{
    if (text_entry_guard) {
        lv_timer_delete(text_entry_guard);
        text_entry_guard = nullptr;
    }
    text_entry_ta = nullptr;
}

// Rename overlay: a text box pre-filled with the pin's name. Typed on the T-Deck's physical
// keyboard (Enter saves). OK saves, X cancels; either way we return to the pins list.
void TFTView_320x240::openRenamePin(uint32_t id)
{
    MapPin *p = findPin(id);
    if (!p)
        return;
    closePinsList();
    renaming_pin_id = id;

    rename_overlay = lv_obj_create(lv_layer_top());
    lv_obj_remove_style_all(rename_overlay);
    lv_obj_set_size(rename_overlay, 320, 240);
    lv_obj_set_style_bg_color(rename_overlay, lv_color_hex(0x000000), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(rename_overlay, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_clear_flag(rename_overlay, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t *title = lv_label_create(rename_overlay);
    lv_label_set_text(title, "Name this pin");
    lv_obj_set_style_text_color(title, lv_color_hex(0xffffff), LV_PART_MAIN);
    lv_obj_align(title, LV_ALIGN_TOP_LEFT, 12, 8);

    lv_obj_t *hint = lv_label_create(rename_overlay);
    lv_obj_set_width(hint, 296);
    lv_label_set_long_mode(hint, LV_LABEL_LONG_WRAP);
    lv_obj_set_style_text_font(hint, &ui_font_montserrat_12, LV_PART_MAIN);
    lv_label_set_text(hint, "Type on the keyboard, then Enter or OK");
    lv_obj_set_style_text_color(hint, lv_color_hex(0x8e8e93), LV_PART_MAIN);
    lv_obj_align(hint, LV_ALIGN_TOP_LEFT, 12, 32);

    rename_ta = lv_textarea_create(rename_overlay);
    lv_textarea_set_one_line(rename_ta, true);
    lv_textarea_set_max_length(rename_ta, sizeof(p->label) - 1);
    lv_textarea_set_text(rename_ta, p->label);
    lv_obj_set_width(rename_ta, 292);
    lv_obj_align(rename_ta, LV_ALIGN_TOP_MID, 0, 60);
    lv_obj_add_event_cb(
        rename_ta,
        [](lv_event_t *) {
            THIS->renamePin(THIS->renaming_pin_id, lv_textarea_get_text(THIS->rename_ta));
            THIS->closeRenamePin();
            lv_async_call([](void *) { THIS->openPinsList(THIS->pinsSearchMode); }, nullptr);
        },
        LV_EVENT_READY, NULL);

    lv_obj_t *okBtn = lv_btn_create(rename_overlay);
    lv_obj_set_size(okBtn, 120, 46);
    lv_obj_align(okBtn, LV_ALIGN_BOTTOM_LEFT, 20, -24);
    lv_obj_t *okl = lv_label_create(okBtn);
    lv_label_set_text(okl, "OK");
    lv_obj_center(okl);
    lv_obj_add_event_cb(
        okBtn,
        [](lv_event_t *) {
            THIS->renamePin(THIS->renaming_pin_id, lv_textarea_get_text(THIS->rename_ta));
            THIS->closeRenamePin();
            lv_async_call([](void *) { THIS->openPinsList(THIS->pinsSearchMode); }, nullptr);
        },
        LV_EVENT_CLICKED, NULL);

    lv_obj_t *cxBtn = lv_btn_create(rename_overlay);
    lv_obj_set_size(cxBtn, 120, 46);
    lv_obj_align(cxBtn, LV_ALIGN_BOTTOM_RIGHT, -20, -24);
    lv_obj_set_style_bg_color(cxBtn, lv_color_hex(0x3a3a3c), LV_PART_MAIN);
    lv_obj_t *cxl = lv_label_create(cxBtn);
    lv_label_set_text(cxl, "Cancel");
    lv_obj_center(cxl);
    lv_obj_add_event_cb(
        cxBtn,
        [](lv_event_t *) {
            THIS->closeRenamePin();
            lv_async_call([](void *) { THIS->openPinsList(THIS->pinsSearchMode); }, nullptr);
        },
        LV_EVENT_CLICKED, NULL);

    beginTextEntry(rename_ta);
}

void TFTView_320x240::openFlashlight(void)
{
    if (!flashlight_screen) {
        flashlight_screen = lv_obj_create(NULL);
        lv_obj_set_style_bg_color(flashlight_screen, lv_color_hex(0xffffff), LV_PART_MAIN);
        lv_obj_clear_flag(flashlight_screen, LV_OBJ_FLAG_SCROLLABLE);

        // full-size transparent button catches a tap anywhere -> back to the launcher
        lv_obj_t *tap = lv_btn_create(flashlight_screen);
        lv_obj_remove_style_all(tap);
        lv_obj_set_size(tap, LV_PCT(100), LV_PCT(100));
        lv_obj_add_event_cb(
            tap,
            [](lv_event_t *) {
                if (THIS->launcher_screen)
                    lv_screen_load_anim(THIS->launcher_screen, LV_SCR_LOAD_ANIM_NONE, 0, 0, false);
            },
            LV_EVENT_CLICKED, NULL);

        lv_obj_t *hint = lv_label_create(flashlight_screen);
        lv_label_set_text(hint, "Tap to turn off");
        lv_obj_set_style_text_color(hint, lv_color_hex(0xa0a0a0), LV_PART_MAIN);
        lv_obj_align(hint, LV_ALIGN_BOTTOM_MID, 0, -16);

        // restore brightness + stop the keep-awake whenever we leave (tap OR double-click Home)
        lv_obj_add_event_cb(
            flashlight_screen,
            [](lv_event_t *) {
                THIS->displaydriver->setBrightness((uint8_t)THIS->flashlight_saved_brightness);
                if (THIS->flashlight_keepawake)
                    lv_timer_pause(THIS->flashlight_keepawake);
            },
            LV_EVENT_SCREEN_UNLOADED, NULL);

        flashlight_keepawake = lv_timer_create([](lv_timer_t *) { lv_display_trigger_activity(NULL); }, 4000, NULL);
        lv_timer_pause(flashlight_keepawake);
    }

    flashlight_saved_brightness = db.uiConfig.screen_brightness ? db.uiConfig.screen_brightness : 153;
    displaydriver->setBrightness(255); // full brightness while the light is on
    lv_display_trigger_activity(NULL);
    lv_timer_resume(flashlight_keepawake);
    lv_screen_load_anim(flashlight_screen, LV_SCR_LOAD_ANIM_NONE, 0, 0, false);
}

namespace
{
// "12.3 GB" / "512 KB" / "97 B" into buf
void fmtBytes(uint64_t b, char *buf, size_t cap)
{
    if (b >= 1024ULL * 1024 * 1024)
        snprintf(buf, cap, "%.1f GB", (double)b / (1024.0 * 1024.0 * 1024.0));
    else if (b >= 1024ULL * 1024)
        snprintf(buf, cap, "%llu MB", b / (1024 * 1024));
    else if (b >= 1024)
        snprintf(buf, cap, "%llu KB", b / 1024);
    else
        snprintf(buf, cap, "%llu B", b);
}

// join dir + name -> dst ("/" + "foo" -> "/foo"; "/maps" + "0" -> "/maps/0")
void joinPath(char *dst, size_t cap, const char *dir, const char *name)
{
    if (strcmp(dir, "/") == 0)
        snprintf(dst, cap, "/%s", name);
    else
        snprintf(dst, cap, "%s/%s", dir, name);
}

#if defined(HAS_SDCARD) && !defined(HAS_SD_MMC) && !defined(ARCH_PORTDUINO)
// One read/write handle that can sit on either volume, so the copy loop below
// is written once instead of per SD/flash combination.
struct VolFile {
    FsFile sd;
    fs::File fl;
    bool isSd = false;

    bool openRead(bool onSd, const char *path)
    {
        isSd = onSd;
        if (isSd) {
            sd = SDFs.open(path, O_RDONLY);
            return (bool)sd;
        }
        fl = fileSystem.open(path, "r");
        return (bool)fl && !fl.isDirectory();
    }
    bool openWrite(bool onSd, const char *path)
    {
        isSd = onSd;
        if (isSd) {
            sd = SDFs.open(path, O_WRONLY | O_CREAT | O_TRUNC);
            return (bool)sd;
        }
        fl = fileSystem.open(path, "w");
        return (bool)fl;
    }
    int read(uint8_t *buf, size_t n) { return isSd ? sd.read(buf, n) : (int)fl.read(buf, n); }
    int write(const uint8_t *buf, size_t n) { return isSd ? (int)sd.write(buf, n) : (int)fl.write(buf, n); }
    uint64_t size() { return isSd ? sd.size() : fl.size(); }
    void close()
    {
        if (isSd)
            sd.close();
        else
            fl.close();
    }
};

bool volExists(bool onSd, const char *path)
{
    return onSd ? SDFs.exists(path) : fileSystem.exists(path);
}
void volRemove(bool onSd, const char *path)
{
    if (onSd)
        SDFs.remove(path);
    else
        fileSystem.remove(path);
}
bool volMkdir(bool onSd, const char *path)
{
    return onSd ? SDFs.mkdir(path) : fileSystem.mkdir(path);
}
bool volRename(bool onSd, const char *from, const char *to)
{
    return onSd ? SDFs.rename(from, to) : fileSystem.rename(from, to);
}

// Delete a folder and everything inside it. We snapshot each directory's entries
// before touching them (so we never mutate a directory while its iterator is open),
// recurse into sub-folders, then remove this folder itself. Depth-capped and guarded
// against ever operating on the volume root, so a stray call can't wipe the card.
bool volRemoveTree(bool onSd, const char *path, int depth)
{
    if (depth > 6)                                 // real folders here are 1-2 deep; cap runaway
        return false;
    if (!path || !path[0] || strcmp(path, "/") == 0)
        return false;

    static constexpr int kMax = 40;
    char names[kMax][40];
    bool dirs[kMax];
    int n = 0;

    if (onSd) {
        FsFile dir = SDFs.open(path, O_RDONLY);
        if (dir && dir.isDirectory()) {
            FsFile e;
            while ((e = dir.openNextFile()) && n < kMax) {
                e.getName(names[n], sizeof(names[0]));
                dirs[n] = e.isDirectory();
                e.close();
                if (names[n][0])
                    n++;
            }
            if (e)
                e.close();
            dir.close();
        }
    } else {
        fs::File dir = fileSystem.open(path);
        if (dir && dir.isDirectory()) {
            fs::File e;
            while ((e = dir.openNextFile()) && n < kMax) {
                const char *full = e.name();
                const char *nm = strrchr(full, '/');
                nm = nm ? nm + 1 : full;
                snprintf(names[n], sizeof(names[0]), "%s", nm);
                dirs[n] = e.isDirectory();
                e.close();
                if (names[n][0])
                    n++;
            }
            if (e)
                e.close();
            dir.close();
        }
    }

    for (int i = 0; i < n; i++) {
        char child[256];
        if (strcmp(path, "/") == 0)
            snprintf(child, sizeof(child), "/%s", names[i]);
        else
            snprintf(child, sizeof(child), "%s/%s", path, names[i]);
        if (dirs[i])
            volRemoveTree(onSd, child, depth + 1);
        else
            volRemove(onSd, child);
    }
    return onSd ? SDFs.rmdir(path) : fileSystem.rmdir(path);
}

// Each trashed file gets a tiny "<name>.where" note beside it holding its original
// full path, so Restore can put it back exactly where it came from.
void trashNotePath(char *dst, size_t cap, const char *trashName)
{
    snprintf(dst, cap, "/.trash/%s.where", trashName);
}
void writeTrashNote(bool onSd, const char *trashName, const char *origPath)
{
    char notePath[280];
    trashNotePath(notePath, sizeof(notePath), trashName);
    VolFile w;
    if (w.openWrite(onSd, notePath)) {
        w.write((const uint8_t *)origPath, strlen(origPath));
        w.close();
    }
}
void readTrashNote(bool onSd, const char *trashName, char *out, size_t cap)
{
    out[0] = 0;
    char notePath[280];
    trashNotePath(notePath, sizeof(notePath), trashName);
    VolFile r;
    if (r.openRead(onSd, notePath)) {
        int n = r.read((uint8_t *)out, cap - 1);
        r.close();
        if (n < 0)
            n = 0;
        out[n] = 0;
        char *nl = strchr(out, '\n');
        if (nl)
            *nl = 0;
    }
}
#endif
} // namespace

// Free space, measured at most ONCE per volume and then cached. SdFat's freeBytes()
// walks the card's entire allocation table — several seconds on a large card — and it
// was being called on every navigation, which made the whole browser feel broken.
// The cache is invalidated only by operations that change usage (paste, delete forever).
uint64_t TFTView_320x240::filesFreeBytes(bool onSd)
{
#if defined(HAS_SDCARD) && !defined(HAS_SD_MMC) && !defined(ARCH_PORTDUINO)
    int i = onSd ? 0 : 1;
    if (!filesFreeKnown[i]) {
        filesFreeCache[i] = onSd ? (sdCard ? sdCard->freeBytes() : 0)
                                 : (uint64_t)(LittleFS.totalBytes() - LittleFS.usedBytes());
        filesFreeKnown[i] = true;
    }
    return filesFreeCache[i];
#else
    return 0;
#endif
}

void TFTView_320x240::openFiles(void)
{
    if (!files_screen) {
        files_screen = lv_obj_create(NULL);
        tui_statusbar_reserve(files_screen); // 20px of top padding moves every child down
        lv_obj_set_style_bg_color(files_screen, lv_color_hex(0x000000), LV_PART_MAIN);
        lv_obj_clear_flag(files_screen, LV_OBJ_FLAG_SCROLLABLE);

        lv_obj_t *title = lv_label_create(files_screen);
        lv_label_set_text(title, "Files");
        lv_obj_set_style_text_color(title, lv_color_hex(0xffffff), LV_PART_MAIN);
        lv_obj_align(title, LV_ALIGN_TOP_MID, 0, 6);

        files_path_label = lv_label_create(files_screen);
        lv_obj_set_style_text_color(files_path_label, lv_color_hex(0x8e8e93), LV_PART_MAIN);
        lv_obj_set_width(files_path_label, 300);
        lv_label_set_long_mode(files_path_label, LV_LABEL_LONG_SCROLL_CIRCULAR);
        lv_obj_align(files_path_label, LV_ALIGN_TOP_LEFT, 10, 28);

        files_list = lv_list_create(files_screen);
        lv_obj_set_size(files_list, 320, 152);
        lv_obj_align(files_list, LV_ALIGN_TOP_MID, 0, 46);
        lv_obj_set_style_bg_color(files_list, lv_color_hex(0x0d0d0f), LV_PART_MAIN);
        lv_obj_set_style_border_width(files_list, 0, LV_PART_MAIN);

        // bottom bar: free space (left) · Back (center) · Copy/Paste + X (right)
        files_free_label = lv_label_create(files_screen);
        lv_label_set_text(files_free_label, "");
        lv_obj_set_style_text_color(files_free_label, lv_color_hex(0x8e8e93), LV_PART_MAIN);
        lv_obj_align(files_free_label, LV_ALIGN_BOTTOM_LEFT, 10, -12);

        // Back: up one folder -> volume root -> storage picker -> launcher
        lv_obj_t *backBtn = lv_btn_create(files_screen);
        lv_obj_set_size(backBtn, 70, 30);
        lv_obj_align(backBtn, LV_ALIGN_BOTTOM_MID, -14, -4);
        lv_obj_set_style_radius(backBtn, 10, LV_PART_MAIN);
        lv_obj_add_event_cb(
            backBtn,
            [](lv_event_t *e) {
                if (THIS->filesVol == VOL_ROOT) { // storage picker -> exit to Home
                    if (THIS->launcher_screen)
                        lv_screen_load_anim(THIS->launcher_screen, LV_SCR_LOAD_ANIM_NONE, 0, 0, false);
                    return;
                }
                if (strcmp(THIS->filesPath, "/") == 0) { // volume root -> storage picker
                    THIS->filesVol = VOL_ROOT;
                    THIS->filesRefresh();
                    return;
                }
                char *slash = strrchr(THIS->filesPath, '/'); // go up one level
                if (slash && slash != THIS->filesPath)
                    *slash = 0;
                else
                    strcpy(THIS->filesPath, "/");
                THIS->filesRefresh();
            },
            LV_EVENT_CLICKED, NULL);
        lv_obj_t *backLbl = lv_label_create(backBtn);
        lv_label_set_text(backLbl, "Back");
        lv_obj_center(backLbl);

        // Copy (a file is selected) / Paste here (a copy is armed)
        files_copy_btn = lv_btn_create(files_screen);
        lv_obj_set_size(files_copy_btn, 100, 30);
        lv_obj_align(files_copy_btn, LV_ALIGN_BOTTOM_RIGHT, -34, -4);
        lv_obj_set_style_radius(files_copy_btn, 10, LV_PART_MAIN);
        lv_obj_set_style_bg_color(files_copy_btn, lv_color_hex(0x0a84ff), LV_PART_MAIN);
        lv_obj_add_event_cb(
            files_copy_btn,
            [](lv_event_t *e) {
                if (THIS->filesVol == VOL_TRASH) { // in the trash this button is "Restore"
                    THIS->filesRestoreSelected();
                    return;
                }
                if (!THIS->filesCopyArmed) { // arm: remember the selected file as source
                    if (!THIS->filesSelName[0])
                        return;
                    joinPath(THIS->copySrcPath, sizeof(THIS->copySrcPath), THIS->filesPath, THIS->filesSelName);
                    THIS->copySrcVol = THIS->filesVol;
                    THIS->filesCopyArmed = true;
                    THIS->filesUpdateActionBar();
                } else {
                    THIS->filesCopyNow(); // paste into the current directory
                }
            },
            LV_EVENT_CLICKED, NULL);
        files_copy_lbl = lv_label_create(files_copy_btn);
        lv_label_set_text(files_copy_lbl, "Copy");
        lv_obj_center(files_copy_lbl);

        // Trash (browsing: move file to /.trash, instantly undoable) /
        // Delete (in the trash view: permanent, needs a second "Sure?" tap)
        files_del_btn = lv_btn_create(files_screen);
        lv_obj_set_size(files_del_btn, 64, 30);
        lv_obj_align(files_del_btn, LV_ALIGN_BOTTOM_RIGHT, -2, -4);
        lv_obj_set_style_radius(files_del_btn, 10, LV_PART_MAIN);
        lv_obj_set_style_bg_color(files_del_btn, lv_color_hex(0xff453a), LV_PART_MAIN);
        lv_obj_add_event_cb(
            files_del_btn,
            [](lv_event_t *e) {
                if (!THIS->filesSelName[0])
                    return;
                if (THIS->filesVol != VOL_TRASH) { // recoverable — no confirmation needed
                    THIS->filesTrashSelected();
                    return;
                }
                if (!THIS->filesDelConfirm) { // permanent — ask once
                    THIS->filesDelConfirm = true;
                    lv_label_set_text(THIS->files_del_lbl, "Sure?");
                    lv_obj_set_style_bg_color(THIS->files_del_btn, lv_color_hex(0x8b1a12), LV_PART_MAIN);
                    return;
                }
                THIS->filesDeleteForever();
            },
            LV_EVENT_CLICKED, NULL);
        files_del_lbl = lv_label_create(files_del_btn);
        lv_label_set_text(files_del_lbl, "Trash");
        lv_obj_center(files_del_lbl);

        // X — cancel a pending copy
        files_cancel_btn = lv_btn_create(files_screen);
        lv_obj_set_size(files_cancel_btn, 30, 30);
        lv_obj_align(files_cancel_btn, LV_ALIGN_BOTTOM_RIGHT, -2, -4);
        lv_obj_set_style_radius(files_cancel_btn, 10, LV_PART_MAIN);
        lv_obj_set_style_bg_color(files_cancel_btn, lv_color_hex(0x3a3a3c), LV_PART_MAIN);
        lv_obj_add_event_cb(
            files_cancel_btn,
            [](lv_event_t *e) {
                THIS->filesCopyArmed = false;
                THIS->copySrcPath[0] = 0;
                THIS->filesUpdateActionBar();
            },
            LV_EVENT_CLICKED, NULL);
        lv_obj_t *xLbl = lv_label_create(files_cancel_btn);
        lv_label_set_text(xLbl, "X");
        lv_obj_center(xLbl);

        // + Folder — make a new folder here (only shown when nothing is selected)
        files_newfolder_btn = lv_btn_create(files_screen);
        lv_obj_set_size(files_newfolder_btn, 100, 30);
        lv_obj_align(files_newfolder_btn, LV_ALIGN_BOTTOM_RIGHT, -2, -4);
        lv_obj_set_style_radius(files_newfolder_btn, 10, LV_PART_MAIN);
        lv_obj_set_style_bg_color(files_newfolder_btn, lv_color_hex(0x48484a), LV_PART_MAIN);
        lv_obj_add_event_cb(
            files_newfolder_btn, [](lv_event_t *) { THIS->filesNewFolderPrompt(); }, LV_EVENT_CLICKED, NULL);
        files_newfolder_lbl = lv_label_create(files_newfolder_btn);
        lv_label_set_text(files_newfolder_lbl, LV_SYMBOL_PLUS " Folder");
        lv_obj_set_style_text_font(files_newfolder_lbl, &lv_font_montserrat_14, LV_PART_MAIN);
        lv_obj_center(files_newfolder_lbl);
    }
    filesRefresh();
    lv_screen_load_anim(files_screen, LV_SCR_LOAD_ANIM_NONE, 0, 0, false);
}

// Show/hide the bottom-right action buttons to match the current state.
void TFTView_320x240::filesUpdateActionBar(void)
{
    // any re-render resets a pending "Sure?" back to a plain Delete
    filesDelConfirm = false;
    lv_label_set_text(files_del_lbl, filesVol == VOL_TRASH ? "Delete" : "Trash");
    lv_obj_set_style_bg_color(files_del_btn, lv_color_hex(0xff453a), LV_PART_MAIN);
    lv_obj_add_flag(files_newfolder_btn, LV_OBJ_FLAG_HIDDEN); // shown only in the idle branch below

    if (filesVol == VOL_TRASH) { // Restore + permanent Delete for the selected item
        lv_obj_add_flag(files_cancel_btn, LV_OBJ_FLAG_HIDDEN);
        if (filesSelName[0]) {
            lv_obj_clear_flag(files_copy_btn, LV_OBJ_FLAG_HIDDEN);
            lv_obj_set_size(files_copy_btn, 84, 30);
            lv_obj_align(files_copy_btn, LV_ALIGN_BOTTOM_RIGHT, -70, -4);
            lv_label_set_text(files_copy_lbl, "Restore");
            lv_obj_set_style_bg_color(files_copy_btn, lv_color_hex(0x30d158), LV_PART_MAIN);
            lv_obj_clear_flag(files_del_btn, LV_OBJ_FLAG_HIDDEN);
        } else {
            lv_obj_add_flag(files_copy_btn, LV_OBJ_FLAG_HIDDEN);
            lv_obj_add_flag(files_del_btn, LV_OBJ_FLAG_HIDDEN);
        }
    } else if (filesCopyArmed) {
        // pasting only makes sense inside a folder, not on the storage picker
        if (filesVol == VOL_ROOT)
            lv_obj_add_flag(files_copy_btn, LV_OBJ_FLAG_HIDDEN);
        else
            lv_obj_clear_flag(files_copy_btn, LV_OBJ_FLAG_HIDDEN);
        lv_obj_set_size(files_copy_btn, 100, 30);
        lv_obj_align(files_copy_btn, LV_ALIGN_BOTTOM_RIGHT, -36, -4);
        lv_label_set_text(files_copy_lbl, "Paste here");
        lv_obj_set_style_bg_color(files_copy_btn, lv_color_hex(0x30d158), LV_PART_MAIN);
        lv_obj_clear_flag(files_cancel_btn, LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_flag(files_del_btn, LV_OBJ_FLAG_HIDDEN);
    } else if (filesSelName[0]) { // a file or folder is selected
        if (filesSelIsDir) {
            // no single-file Copy for a folder — just offer Trash
            lv_obj_add_flag(files_copy_btn, LV_OBJ_FLAG_HIDDEN);
        } else {
            lv_obj_clear_flag(files_copy_btn, LV_OBJ_FLAG_HIDDEN);
            lv_obj_set_size(files_copy_btn, 64, 30);
            lv_obj_align(files_copy_btn, LV_ALIGN_BOTTOM_RIGHT, -70, -4);
            lv_label_set_text(files_copy_lbl, "Copy");
            lv_obj_set_style_bg_color(files_copy_btn, lv_color_hex(0x0a84ff), LV_PART_MAIN);
        }
        lv_obj_add_flag(files_cancel_btn, LV_OBJ_FLAG_HIDDEN);
        lv_obj_clear_flag(files_del_btn, LV_OBJ_FLAG_HIDDEN);
    } else {
        lv_obj_add_flag(files_copy_btn, LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_flag(files_cancel_btn, LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_flag(files_del_btn, LV_OBJ_FLAG_HIDDEN);
        // idle inside a real volume — offer to make a new folder here
        if (filesVol == VOL_SD || filesVol == VOL_FLASH)
            lv_obj_clear_flag(files_newfolder_btn, LV_OBJ_FLAG_HIDDEN);
    }
}

// Paste: copy the armed source file into filesPath on the current volume.
void TFTView_320x240::filesCopyNow(void)
{
#if defined(HAS_SDCARD) && !defined(HAS_SD_MMC) && !defined(ARCH_PORTDUINO)
    static constexpr uint64_t kMaxCopyBytes = 8ULL * 1024 * 1024; // keep the UI responsive
    // 4KB of INTERNAL RAM used to sit here permanently for something that runs for a few seconds
    // when you paste a file. Internal RAM is the scarce kind on this chip - it is what a TLS
    // handshake needs a contiguous run of - so it is worth not squatting on it. Taken from PSRAM
    // for the duration of the copy instead, and handed straight back.
    uint8_t *copyBuf = (uint8_t *)heap_caps_malloc(4096, MALLOC_CAP_SPIRAM);
    if (!copyBuf)
        return; // stays armed, same as the other early exits below
    struct CopyBufGuard { // freed however this function leaves, including the early returns below
        uint8_t *p;
        ~CopyBufGuard() { heap_caps_free(p); }
    } copyBufGuard{copyBuf};

    const char *base = strrchr(copySrcPath, '/');
    base = base ? base + 1 : copySrcPath;
    char dst[256];
    joinPath(dst, sizeof(dst), filesPath, base);

    bool srcSd = (copySrcVol == VOL_SD);
    bool dstSd = (filesVol == VOL_SD);

    if (srcSd == dstSd && strcmp(dst, copySrcPath) == 0) {
        messageAlert(_("Source and destination are the same"), true);
        return;
    }
    if (volExists(dstSd, dst)) {
        messageAlert(_("A file with this name is already here"), true);
        return; // stays armed — paste somewhere else or cancel
    }

    VolFile src;
    if (!src.openRead(srcSd, copySrcPath)) {
        messageAlert(_("Can't open the source file"), true);
        return;
    }
    uint64_t total = src.size();
    if (total > kMaxCopyBytes) {
        src.close();
        messageAlert(_("File too big to copy on-device"), true);
        return;
    }
    // destination must have room (flash especially — it holds device data)
    uint64_t freeBytes = filesFreeBytes(dstSd);
    if (total + 4096 > freeBytes) {
        src.close();
        messageAlert(_("Not enough space here"), true);
        return;
    }

    VolFile out;
    if (!out.openWrite(dstSd, dst)) {
        src.close();
        messageAlert(_("Can't create the file here"), true);
        return;
    }

    bool ok = true;
    int n;
    while ((n = src.read(copyBuf, 4096)) > 0) {
        if (out.write(copyBuf, n) != n) {
            ok = false;
            break;
        }
    }
    src.close();
    out.close();

    if (!ok) {
        volRemove(dstSd, dst); // don't leave a half-written file behind
        messageAlert(_("Copy failed"), true);
        return;
    }
    filesCopyArmed = false;
    copySrcPath[0] = 0;
    filesFreeKnown[dstSd ? 0 : 1] = false; // usage changed — re-measure lazily
    filesRefresh();                        // the new file appears in the listing
#else
    messageAlert(_("No storage support in this build"), true);
#endif
}

// Move the selected file into its volume's /.trash (a rename — instant, no data copied),
// leaving a note with its original path so Restore can undo it.
void TFTView_320x240::filesTrashSelected(void)
{
#if defined(HAS_SDCARD) && !defined(HAS_SD_MMC) && !defined(ARCH_PORTDUINO)
    bool onSd = (filesVol == VOL_SD);
    char src[256];
    joinPath(src, sizeof(src), filesPath, filesSelName);

    if (!volExists(onSd, "/.trash") && !volMkdir(onSd, "/.trash")) {
        messageAlert(_("Couldn't create the trash folder"), true);
        return;
    }

    // pick a free name inside the trash (same name may have been trashed before)
    char trashName[80], dst[280];
    snprintf(trashName, sizeof(trashName), "%s", filesSelName);
    snprintf(dst, sizeof(dst), "/.trash/%s", trashName);
    for (int i = 2; volExists(onSd, dst) && i < 100; i++) {
        snprintf(trashName, sizeof(trashName), "%s~%d", filesSelName, i);
        snprintf(dst, sizeof(dst), "/.trash/%s", trashName);
    }
    if (volExists(onSd, dst)) {
        messageAlert(_("Trash already has too many copies of this"), true);
        return;
    }

    if (!volRename(onSd, src, dst)) {
        messageAlert(_("Couldn't move it to the trash"), true);
        return;
    }
    writeTrashNote(onSd, trashName, src);

    // if this file was armed as a copy source, the source is gone — disarm
    if (filesCopyArmed && copySrcVol == filesVol && strcmp(copySrcPath, src) == 0) {
        filesCopyArmed = false;
        copySrcPath[0] = 0;
    }
    filesRefresh();
#endif
}

// Trash view: move the selected item back to the exact spot it was trashed from.
void TFTView_320x240::filesRestoreSelected(void)
{
#if defined(HAS_SDCARD) && !defined(HAS_SD_MMC) && !defined(ARCH_PORTDUINO)
    if (!filesSelName[1])
        return;
    bool onSd = (filesSelName[0] == 'S'); // trash rows are stored marker-first
    const char *name = &filesSelName[1];

    char src[280], dest[256];
    snprintf(src, sizeof(src), "/.trash/%s", name);
    readTrashNote(onSd, name, dest, sizeof(dest));
    if (!dest[0]) // note missing — restore to the volume root, minus any ~N suffix
        snprintf(dest, sizeof(dest), "/%s", name);

    if (volExists(onSd, dest)) {
        messageAlert(_("Its old spot already has a file with this name"), true);
        return;
    }
    if (!volRename(onSd, src, dest)) {
        messageAlert(_("Couldn't restore it (folder gone?)"), true);
        return;
    }
    char notePath[280];
    trashNotePath(notePath, sizeof(notePath), name);
    volRemove(onSd, notePath);
    filesRefresh();
#endif
}

// Trash view: permanently delete (reached only via the two-tap "Sure?" flow).
void TFTView_320x240::filesDeleteForever(void)
{
#if defined(HAS_SDCARD) && !defined(HAS_SD_MMC) && !defined(ARCH_PORTDUINO)
    if (!filesSelName[1])
        return;
    bool onSd = (filesSelName[0] == 'S');
    const char *name = &filesSelName[1];

    char path[280];
    snprintf(path, sizeof(path), "/.trash/%s", name);
    if (filesSelIsDir)
        volRemoveTree(onSd, path, 0); // a folder: wipe it and everything inside
    else
        volRemove(onSd, path);
    trashNotePath(path, sizeof(path), name);
    volRemove(onSd, path);
    filesFreeKnown[onSd ? 0 : 1] = false; // usage changed — re-measure lazily
    filesRefresh();
#endif
}

// Make a new folder named `name` inside the directory currently being browsed.
void TFTView_320x240::filesNewFolderCreate(const char *name)
{
#if defined(HAS_SDCARD) && !defined(HAS_SD_MMC) && !defined(ARCH_PORTDUINO)
    if (!name || (filesVol != VOL_SD && filesVol != VOL_FLASH))
        return;

    // keep it to a single, clean folder name — no path separators or line breaks
    char clean[40];
    int j = 0;
    for (const char *c = name; *c && j < (int)sizeof(clean) - 1; c++)
        if (*c != '/' && *c != '\\' && *c != '\n' && *c != '\r')
            clean[j++] = *c;
    clean[j] = 0;
    while (j > 0 && clean[j - 1] == ' ') // trim trailing spaces
        clean[--j] = 0;
    if (!clean[0])
        return;

    bool onSd = (filesVol == VOL_SD);
    char full[256];
    joinPath(full, sizeof(full), filesPath, clean);
    if (volExists(onSd, full)) {
        messageAlert(_("Something with that name is already here"), true);
        return;
    }
    if (!volMkdir(onSd, full)) {
        messageAlert(_("Couldn't create the folder"), true);
        return;
    }
    filesRefresh(); // the new folder appears in the listing
#endif
}

void TFTView_320x240::closeNewFolder(void)
{
    endTextEntry(); // stop the focus guard before its textarea is deleted
    if (files_newfolder_ovl) {
        lv_obj_delete_async(files_newfolder_ovl);
        files_newfolder_ovl = nullptr;
        files_newfolder_ta = nullptr;
    }
}

// Folder-name overlay: a text box typed on the T-Deck's PHYSICAL keyboard (Enter creates it).
// OK creates the folder; Cancel dismisses. Same physical-keyboard pattern as the pin rename.
void TFTView_320x240::filesNewFolderPrompt(void)
{
    if (filesVol != VOL_SD && filesVol != VOL_FLASH)
        return;

    files_newfolder_ovl = lv_obj_create(lv_layer_top());
    lv_obj_remove_style_all(files_newfolder_ovl);
    lv_obj_set_size(files_newfolder_ovl, 320, 240);
    lv_obj_set_style_bg_color(files_newfolder_ovl, lv_color_hex(0x000000), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(files_newfolder_ovl, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_clear_flag(files_newfolder_ovl, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t *title = lv_label_create(files_newfolder_ovl);
    lv_label_set_text(title, "New folder name");
    lv_obj_set_style_text_color(title, lv_color_hex(0xffffff), LV_PART_MAIN);
    lv_obj_align(title, LV_ALIGN_TOP_LEFT, 12, 8);

    lv_obj_t *hint = lv_label_create(files_newfolder_ovl);
    lv_obj_set_width(hint, 296);
    lv_label_set_long_mode(hint, LV_LABEL_LONG_WRAP);
    lv_obj_set_style_text_font(hint, &ui_font_montserrat_12, LV_PART_MAIN);
    lv_label_set_text(hint, "Type on the keyboard, then Enter or OK");
    lv_obj_set_style_text_color(hint, lv_color_hex(0x8e8e93), LV_PART_MAIN);
    lv_obj_align(hint, LV_ALIGN_TOP_LEFT, 12, 32);

    files_newfolder_ta = lv_textarea_create(files_newfolder_ovl);
    lv_textarea_set_one_line(files_newfolder_ta, true);
    lv_textarea_set_max_length(files_newfolder_ta, 38);
    lv_obj_set_width(files_newfolder_ta, 292);
    lv_obj_align(files_newfolder_ta, LV_ALIGN_TOP_MID, 0, 60);
    lv_obj_add_event_cb(
        files_newfolder_ta,
        [](lv_event_t *) {
            char nm[40];
            snprintf(nm, sizeof(nm), "%s", lv_textarea_get_text(THIS->files_newfolder_ta));
            THIS->closeNewFolder();
            THIS->filesNewFolderCreate(nm);
        },
        LV_EVENT_READY, NULL);

    lv_obj_t *okBtn = lv_btn_create(files_newfolder_ovl);
    lv_obj_set_size(okBtn, 120, 46);
    lv_obj_align(okBtn, LV_ALIGN_BOTTOM_LEFT, 20, -24);
    lv_obj_t *okl = lv_label_create(okBtn);
    lv_label_set_text(okl, "OK");
    lv_obj_center(okl);
    lv_obj_add_event_cb(
        okBtn,
        [](lv_event_t *) {
            char nm[40];
            snprintf(nm, sizeof(nm), "%s", lv_textarea_get_text(THIS->files_newfolder_ta));
            THIS->closeNewFolder();
            THIS->filesNewFolderCreate(nm);
        },
        LV_EVENT_CLICKED, NULL);

    lv_obj_t *cxBtn = lv_btn_create(files_newfolder_ovl);
    lv_obj_set_size(cxBtn, 120, 46);
    lv_obj_align(cxBtn, LV_ALIGN_BOTTOM_RIGHT, -20, -24);
    lv_obj_set_style_bg_color(cxBtn, lv_color_hex(0x3a3a3c), LV_PART_MAIN);
    lv_obj_t *cxl = lv_label_create(cxBtn);
    lv_label_set_text(cxl, "Cancel");
    lv_obj_center(cxl);
    lv_obj_add_event_cb(
        cxBtn, [](lv_event_t *) { THIS->closeNewFolder(); }, LV_EVENT_CLICKED, NULL);

    beginTextEntry(files_newfolder_ta);
}

namespace
{
// style a list row for the dark theme + make its icon glyph actually render
// (the app's default font lacks the symbol glyphs; the built-in one has them)
void filesStyleRow(lv_obj_t *btn, uint32_t iconColor)
{
    lv_obj_set_style_bg_color(btn, lv_color_hex(0x0d0d0f), LV_PART_MAIN);
    lv_obj_set_style_text_color(btn, lv_color_hex(0xffffff), LV_PART_MAIN);
    lv_obj_t *icon = lv_obj_get_child(btn, 0);
    if (icon) {
        lv_obj_set_style_text_font(icon, &lv_font_montserrat_14, LV_PART_MAIN);
        lv_obj_set_style_text_color(icon, lv_color_hex(iconColor), LV_PART_MAIN);
    }
}
} // namespace

void TFTView_320x240::filesRefresh(void)
{
    lv_obj_clean(files_list);
    files_sel_row = nullptr;
    filesSelName[0] = 0; // navigation clears the selection (an armed copy survives)
    filesSelIsDir = false;
    filesUpdateActionBar();

#if defined(HAS_SDCARD) && !defined(HAS_SD_MMC) && !defined(ARCH_PORTDUINO)
    char freeBuf[24], line[96];

    // ---------- storage picker ----------
    if (filesVol == VOL_ROOT) {
        lv_label_set_text(files_path_label, "Storage");
        lv_label_set_text(files_free_label, "");

        auto pick_cb = [](lv_event_t *e) {
            THIS->filesVol = (FilesVol)(intptr_t)lv_event_get_user_data(e);
            strcpy(THIS->filesPath, "/");
            THIS->filesRefresh();
        };

        if (sdCard) {
            fmtBytes(filesFreeBytes(true), freeBuf, sizeof(freeBuf));
            snprintf(line, sizeof(line), "SD card  —  %s free", freeBuf);
            lv_obj_t *btn = lv_list_add_button(files_list, LV_SYMBOL_SD_CARD, line);
            filesStyleRow(btn, 0x0a84ff);
            lv_obj_add_event_cb(btn, pick_cb, LV_EVENT_CLICKED, (void *)(intptr_t)VOL_SD);
        } else {
            lv_list_add_text(files_list, "No SD card found");
        }

        fmtBytes(filesFreeBytes(false), freeBuf, sizeof(freeBuf));
        snprintf(line, sizeof(line), "T-Deck memory  —  %s free", freeBuf);
        lv_obj_t *btn = lv_list_add_button(files_list, LV_SYMBOL_SAVE, line);
        filesStyleRow(btn, 0x30d158);
        lv_obj_add_event_cb(btn, pick_cb, LV_EVENT_CLICKED, (void *)(intptr_t)VOL_FLASH);

        lv_obj_t *tbtn = lv_list_add_button(files_list, LV_SYMBOL_TRASH, "Trash");
        filesStyleRow(tbtn, 0xff453a);
        lv_obj_add_event_cb(tbtn, pick_cb, LV_EVENT_CLICKED, (void *)(intptr_t)VOL_TRASH);
        return;
    }

    // ---------- trash view (both volumes' /.trash merged) ----------
    if (filesVol == VOL_TRASH) {
        lv_label_set_text(files_path_label, "Trash");
        lv_label_set_text(files_free_label, "");

        auto trash_cb = [](lv_event_t *e) { // tap: select for Restore / Delete
            intptr_t idx = (intptr_t)lv_event_get_user_data(e);
            lv_obj_t *row = (lv_obj_t *)lv_event_get_current_target(e);
            if (THIS->files_sel_row)
                lv_obj_set_style_bg_color(THIS->files_sel_row, lv_color_hex(0x0d0d0f), LV_PART_MAIN);
            lv_obj_set_style_bg_color(row, lv_color_hex(0x2c2c54), LV_PART_MAIN);
            THIS->files_sel_row = row;
            snprintf(THIS->filesSelName, sizeof(THIS->filesSelName), "%s", THIS->filesNames[idx]);
            THIS->filesSelIsDir = THIS->filesNameIsDir[idx];
            THIS->filesUpdateActionBar();
        };

        int count = 0;
        for (int pass = 0; pass < 2 && count < kFilesMaxEntries; pass++) {
            bool onSd = (pass == 0);
            if (onSd && !sdCard)
                continue;
            char freeB2[24];
            if (onSd) {
                FsFile dir = SDFs.open("/.trash", O_RDONLY);
                if (!dir || !dir.isDirectory())
                    continue;
                FsFile entry;
                while ((entry = dir.openNextFile()) && count < kFilesMaxEntries) {
                    char name[64];
                    entry.getName(name, sizeof(name));
                    size_t len = strlen(name);
                    bool isdir = entry.isDirectory();
                    if (!isdir && len > 6 && strcmp(name + len - 6, ".where") == 0) {
                        entry.close();
                        continue; // skip the origin notes themselves
                    }
                    filesNameIsDir[count] = isdir;
                    snprintf(filesNames[count], sizeof(filesNames[0]), "S%s", name);
                    if (isdir) {
                        snprintf(line, sizeof(line), "%s  (folder)  · SD", name);
                    } else {
                        fmtBytes(entry.size(), freeB2, sizeof(freeB2));
                        snprintf(line, sizeof(line), "%s  (%s)  · SD", name, freeB2);
                    }
                    lv_obj_t *btn = lv_list_add_button(files_list, isdir ? LV_SYMBOL_DIRECTORY : LV_SYMBOL_FILE, line);
                    filesStyleRow(btn, isdir ? 0xffd60a : 0x0a84ff);
                    lv_obj_add_event_cb(btn, trash_cb, LV_EVENT_CLICKED, (void *)(intptr_t)count);
                    count++;
                    entry.close();
                }
                if (entry)
                    entry.close();
                dir.close();
            } else {
                fs::File dir = fileSystem.open("/.trash");
                if (!dir || !dir.isDirectory())
                    continue;
                fs::File entry;
                while ((entry = dir.openNextFile()) && count < kFilesMaxEntries) {
                    const char *full = entry.name();
                    const char *name = strrchr(full, '/');
                    name = name ? name + 1 : full;
                    size_t len = strlen(name);
                    bool isdir = entry.isDirectory();
                    if (!isdir && len > 6 && strcmp(name + len - 6, ".where") == 0) {
                        entry.close();
                        continue;
                    }
                    filesNameIsDir[count] = isdir;
                    snprintf(filesNames[count], sizeof(filesNames[0]), "F%s", name);
                    if (isdir) {
                        snprintf(line, sizeof(line), "%s  (folder)  · T-Deck", name);
                    } else {
                        fmtBytes(entry.size(), freeB2, sizeof(freeB2));
                        snprintf(line, sizeof(line), "%s  (%s)  · T-Deck", name, freeB2);
                    }
                    lv_obj_t *btn = lv_list_add_button(files_list, isdir ? LV_SYMBOL_DIRECTORY : LV_SYMBOL_FILE, line);
                    filesStyleRow(btn, isdir ? 0xffd60a : 0x30d158);
                    lv_obj_add_event_cb(btn, trash_cb, LV_EVENT_CLICKED, (void *)(intptr_t)count);
                    count++;
                    entry.close();
                }
                if (entry)
                    entry.close();
                dir.close();
            }
        }
        if (count == 0)
            lv_list_add_text(files_list, "(trash is empty)");
        return;
    }

    // ---------- browsing a volume ----------
    bool onSd = (filesVol == VOL_SD);
    snprintf(line, sizeof(line), "%s%s", onSd ? "SD:" : "T-Deck:", filesPath);
    lv_label_set_text(files_path_label, line);

    fmtBytes(filesFreeBytes(onSd), freeBuf, sizeof(freeBuf));
    snprintf(line, sizeof(line), "%s free", freeBuf);
    lv_label_set_text(files_free_label, line);

    // entry tap: folders descend; a file becomes the highlighted selection.
    // (a long-press selected the row instead — swallow the release-click that follows)
    auto entry_cb = [](lv_event_t *e) {
        if (THIS->filesSuppressClick) {
            THIS->filesSuppressClick = false;
            return;
        }
        intptr_t idx = (intptr_t)lv_event_get_user_data(e);
        const char *name = THIS->filesNames[idx];
        if (name[0] == '/') { // '/' prefix marks a folder
            if (strlen(THIS->filesPath) + strlen(name) >= sizeof(THIS->filesPath) - 1)
                return; // path would overflow — stay put
            if (strcmp(THIS->filesPath, "/") != 0)
                strcat(THIS->filesPath, name);
            else
                strcpy(THIS->filesPath, name);
            THIS->filesRefresh();
            return;
        }
        // tapping the already-selected .txt again opens it in the Notes editor
        lv_obj_t *row = (lv_obj_t *)lv_event_get_current_target(e);
        size_t nlen = strlen(name);
        if (row == THIS->files_sel_row && THIS->filesVol == VOL_SD && nlen > 4 &&
            (strcmp(name + nlen - 4, ".txt") == 0 || strcmp(name + nlen - 4, ".TXT") == 0)) {
            char full[256];
            joinPath(full, sizeof(full), THIS->filesPath, name);
            notes_open_file(full);
            return;
        }
        // select the file (tap again elsewhere to move the highlight)
        if (THIS->files_sel_row)
            lv_obj_set_style_bg_color(THIS->files_sel_row, lv_color_hex(0x0d0d0f), LV_PART_MAIN);
        lv_obj_set_style_bg_color(row, lv_color_hex(0x2c2c54), LV_PART_MAIN);
        THIS->files_sel_row = row;
        snprintf(THIS->filesSelName, sizeof(THIS->filesSelName), "%s", name);
        THIS->filesSelIsDir = false;
        THIS->filesUpdateActionBar();
    };

    // long-press any row to select it (needed for folders — a plain tap just opens them).
    // Files can be long-pressed too; it selects them just like a tap.
    auto entry_long_cb = [](lv_event_t *e) {
        intptr_t idx = (intptr_t)lv_event_get_user_data(e);
        const char *name = THIS->filesNames[idx];
        const char *plain = (name[0] == '/') ? name + 1 : name; // strip the folder marker
        lv_obj_t *row = (lv_obj_t *)lv_event_get_current_target(e);
        if (THIS->files_sel_row)
            lv_obj_set_style_bg_color(THIS->files_sel_row, lv_color_hex(0x0d0d0f), LV_PART_MAIN);
        lv_obj_set_style_bg_color(row, lv_color_hex(0x2c2c54), LV_PART_MAIN);
        THIS->files_sel_row = row;
        snprintf(THIS->filesSelName, sizeof(THIS->filesSelName), "%s", plain);
        THIS->filesSelIsDir = THIS->filesNameIsDir[idx];
        THIS->filesSuppressClick = true; // don't let the release-click descend/re-select
        THIS->filesUpdateActionBar();
    };

    int count = 0;
    bool truncated = false;

    if (onSd) {
        if (!sdCard) {
            lv_list_add_text(files_list, "No SD card found");
            return;
        }
        FsFile dir = SDFs.open(filesPath, O_RDONLY);
        if (!dir || !dir.isDirectory()) {
            lv_list_add_text(files_list, "Can't open this folder");
            return;
        }
        FsFile entry;
        while ((entry = dir.openNextFile()) && count < kFilesMaxEntries) {
            char name[48];
            entry.getName(name, sizeof(name));
            if (name[0] == '.') { // skip hidden/system entries
                entry.close();
                continue;
            }
            lv_obj_t *btn;
            filesNameIsDir[count] = entry.isDirectory();
            if (entry.isDirectory()) {
                // '/' prefix doubles as the folder marker and the path segment
                snprintf(filesNames[count], sizeof(filesNames[0]), "/%s", name);
                btn = lv_list_add_button(files_list, LV_SYMBOL_DIRECTORY, name);
                filesStyleRow(btn, 0xffd60a);
            } else {
                snprintf(filesNames[count], sizeof(filesNames[0]), "%s", name);
                fmtBytes(entry.size(), freeBuf, sizeof(freeBuf));
                snprintf(line, sizeof(line), "%s  (%s)", name, freeBuf);
                btn = lv_list_add_button(files_list, LV_SYMBOL_FILE, line);
                filesStyleRow(btn, 0x8e8e93);
            }
            lv_obj_add_event_cb(btn, entry_cb, LV_EVENT_CLICKED, (void *)(intptr_t)count);
            lv_obj_add_event_cb(btn, entry_long_cb, LV_EVENT_LONG_PRESSED, (void *)(intptr_t)count);
            count++;
            entry.close();
        }
        if (entry) { // loop ended because of the cap, not the end of the directory
            truncated = true;
            entry.close();
        }
        dir.close();
    } else { // internal flash
        fs::File dir = fileSystem.open(filesPath);
        if (!dir || !dir.isDirectory()) {
            lv_list_add_text(files_list, "Can't open this folder");
            return;
        }
        fs::File entry;
        while ((entry = dir.openNextFile()) && count < kFilesMaxEntries) {
            const char *full = entry.name(); // some cores return the full path
            const char *name = strrchr(full, '/');
            name = name ? name + 1 : full;
            if (name[0] == '.') {
                entry.close();
                continue;
            }
            lv_obj_t *btn;
            filesNameIsDir[count] = entry.isDirectory();
            if (entry.isDirectory()) {
                snprintf(filesNames[count], sizeof(filesNames[0]), "/%s", name);
                btn = lv_list_add_button(files_list, LV_SYMBOL_DIRECTORY, name);
                filesStyleRow(btn, 0xffd60a);
            } else {
                snprintf(filesNames[count], sizeof(filesNames[0]), "%s", name);
                fmtBytes(entry.size(), freeBuf, sizeof(freeBuf));
                snprintf(line, sizeof(line), "%s  (%s)", name, freeBuf);
                btn = lv_list_add_button(files_list, LV_SYMBOL_FILE, line);
                filesStyleRow(btn, 0x8e8e93);
            }
            lv_obj_add_event_cb(btn, entry_cb, LV_EVENT_CLICKED, (void *)(intptr_t)count);
            lv_obj_add_event_cb(btn, entry_long_cb, LV_EVENT_LONG_PRESSED, (void *)(intptr_t)count);
            count++;
            entry.close();
        }
        if (entry) {
            truncated = true;
            entry.close();
        }
        dir.close();
    }

    if (count == 0 && !truncated)
        lv_list_add_text(files_list, "(empty)");
    if (truncated) {
        snprintf(line, sizeof(line), "... showing first %d only", kFilesMaxEntries);
        lv_list_add_text(files_list, line);
    }
#else
    lv_label_set_text(files_path_label, "Storage");
    lv_list_add_text(files_list, "No storage support in this build");
#endif
}

// -----------------------------------------------------------------------------
// Trackball double-click gesture + screen lock
//
// One gesture (double-click the trackball) does the natural thing for the state:
//   locked & dark   -> show the PIN pad to unlock
//   asleep (dimmed) -> just wake the screen (don't navigate)
//   awake, on Home  -> lock the device (black + PIN)
//   awake, in a app -> go Home to the grid
//   PIN pad showing -> cancel back to the locked/black state
// -----------------------------------------------------------------------------
void TFTView_320x240::handleHomeGesture(void)
{
    // A pins overlay (from the Maps app) must never linger over the launcher.
    if (pins_overlay)
        closePinsList();

    // FIRST, handle the screen being dark/gated — no matter WHY it went dark (manual lock,
    // idle timeout, and in any app). This is the single, deterministic wake path: relight,
    // and if a real PIN is set, always show the pad. Previously the "idle timeout" case was
    // decided separately from the "manual lock" case, which let some apps wake straight to
    // Home without the PIN. Unifying it here fixes that.
    if (tdeck_input_gated || tdeck_hold_dark || screenLocked) {
        tdeck_input_gated = false;
        tdeck_hold_dark = false; // stop forcing the backlight black
        // Waking also ends "kept lit": the floor must go, or the backlight would be pinned at
        // the dim level for the rest of the session.
        stayOnSinceMs = 0;
        stayOnBoostUntil = 0;
        tdeck_dim_floor = 0;
        // Belt and braces: isScreenLocked() also holds the backlight at 0, and its own way out
        // (the blank-screen button) is unreachable on a backlit device. Clear it here so this
        // stays the ONE wake path no matter which code raised the flag.
        screenLocked = false;
        screenUnlockRequest = false;
        lv_display_trigger_activity(NULL); // relight the backlight
        // Waking is also where the GPS gets re-armed: after the device sleeps, nothing else
        // restarts its search, so it would stay dark until the Settings switch was toggled.
        tdeck_gps_kick();
        // A code is always in effect (built-in default 1234 until the user sets their own), so
        // any wake — a deliberate lock OR an idle timeout, in any app — stops here. This is
        // the single, deterministic wake path.
        // Waking shows the GLANCE - time, battery, who has messaged, slide to unlock.
        // The keypad comes after the slide and only in PIN mode (see lockGlanceUnlocked).
        // Keyed off the MODE, not off effectiveLockPin(): in Swipe mode there is no code,
        // so asking "is there a PIN" would skip the glance and unlock the device outright.
        if (tdeck_lock_mode() != 0) {
            showLockGlance();
        } else {
            lockState = LOCK_NONE;
            lockedAtMs = 0;
            preLockScreen = nullptr; // see the note at the PIN-set path: every cycle starts empty
        }
        return;
    }

    // Screen is already lit and the PIN pad is up. A double-click here must NOT re-lock the
    // screen — doing that turned an impatient double-tap into an on/off toggle that felt like
    // "it took 6 taps to unlock". Instead just clear any half-typed digits so it's a fresh
    // start. The pad is left up; Jake unlocks by entering the PIN.
    if (lockState == LOCK_ENTRY) {
        lockLen = 0;
        lockDigits[0] = 0;
        updateLockDisplay();
        return;
    }

    // Jake's other suggestion was "(or ball click)". On the glance screen a double-click is
    // the same as completing the slide, for when the trackball is easier than the touchscreen.
    if (lockState == LOCK_GLANCE) {
        lv_display_trigger_activity(NULL);
        lockGlanceUnlocked();
        return;
    }

    // Lit but flagged locked-dark (shouldn't normally happen once the gate is cleared) —
    // show the pad rather than getting stuck.
    if (lockState == LOCK_DARK) {
        lv_display_trigger_activity(NULL);
        showLockGlance();
        return;
    }

    // Awake & unlocked. On the Home grid -> lock; anywhere else -> go Home.
    lv_display_trigger_activity(NULL);
    if (launcher_screen && lv_screen_active() == launcher_screen) {
        // Double-click on Home always sleeps the screen. Whether waking then asks for the PIN
        // is decided on the wake path by effectiveLockPin() — so with the lock off this still
        // sleeps, it just wakes straight to Home instead of to the pad.
        lockDevice();
    } else if (launcher_screen) {
        lv_screen_load_anim(launcher_screen, LV_SCR_LOAD_ANIM_NONE, 0, 0, false);
    }
}

// -----------------------------------------------------------------------------
// The "erase" key as Back. Steps OUT of whatever is in front of you — the overlay if
// there is one, otherwise the app/screen you're in — and stops at Home. On Home a single
// Back does nothing (nothing to go back to), but a DOUBLE Back sleeps the device — the same
// as a trackball double-click, for stiff trackballs. The double requirement keeps a stray
// backspace from making the T-Deck look like it died.
// -----------------------------------------------------------------------------
void TFTView_320x240::handleBackGesture(void)
{
    // The lock is not something Back gets to dismiss. While the screen is dark a keypress
    // is already a wake request (see the keyboard driver), handled on the gesture path.
    if (lockState != LOCK_NONE || tdeck_input_gated || tdeck_hold_dark)
        return;

    lv_display_trigger_activity(NULL);

    // Overlays sit on top of the screen behind them, so close the thing actually in front
    // of the user rather than jumping straight past it to Home.
    if (arrange_overlay) {
        closeArrange();
        return;
    }
    if (pins_overlay) {
        closePinsList();
        return;
    }
    // A Lua app may claim Back for itself (on_back() returning true), e.g. Gallery: photo ->
    // list. Only asked while that app's screen is the one in front.
    if (tdeck_lua_app_focused() && tdeck_lua_app_back())
        return;
    // Anywhere but Home: Back steps out to Home.
    if (launcher_screen && lv_screen_active() != launcher_screen) {
        lv_screen_load_anim(launcher_screen, LV_SCR_LOAD_ANIM_NONE, 0, 0, false);
        return;
    }
    // On Home: a DOUBLE Back within 700ms sleeps the device (same as the trackball
    // double-click). Jake asked for a 1.5s hold, but the T-Deck keyboard reports each key just
    // once with no auto-repeat, so a timed hold can't be detected — a double-tap is the
    // reliable equivalent, and needing two presses stops a stray erase from sleeping it.
    if (launcher_screen && lv_screen_active() == launcher_screen) {
        static uint32_t lastBackHome = 0;
        uint32_t now = lv_tick_get();
        if (lastBackHome != 0 && (now - lastBackHome) < 700) {
            lastBackHome = 0;
            lockDevice();
        } else {
            lastBackHome = now;
        }
    }
}

// Black out the screen and require the PIN to get back in.
// Runs once every 60ms while the lock screen is being kept lit. Three jobs: expire the
// window, run the three-second brightness boost, and drift the content.
// One line a minute to /battlog.csv. Written HERE, on the tft task, because this is where
// SDFs lives and task_handler() already holds the SPI lock - the same rule as every other
// card write in this file.
//
// The point of it: Jake asked what an always-on screen costs and the honest answer was that
// this board cannot report current. Voltage over time can still answer it - run the device
// unplugged for a few hours dark, then a few hours lit, and compare millivolts per hour.
void TFTView_320x240::serviceBattLog(void)
{
    static uint32_t lastMs = 0;
    const uint32_t now = lv_tick_get();
    if (lastMs && (now - lastMs) < 60000)
        return;

    int mv = 0, pct = 0, usb = 0, chg = 0;
    if (!tdeck_battlog_sample(&mv, &pct, &usb, &chg))
        return; // no reading yet - a zero row is worse than no row
    lastMs = now ? now : 1;

    // What state the screen was in, which is the whole independent variable.
    //   0 dark   1 lit-but-dimmed (lock screen kept on)   2 awake
    const int state = tdeck_hold_dark ? 0 : (stayOnSinceMs ? 1 : (tdeck_input_gated ? 0 : 2));

    char line[96];
    snprintf(line, sizeof(line), "%lu,%d,%d,%d,%d,%d,%d,%lu", (unsigned long)(now / 1000), mv, pct, usb, chg,
             state, (int)tdeck_dim_floor, (unsigned long)db.uiConfig.screen_brightness);

    tdeck_tft_where = "sd-battlog";
    FsFile f = SDFs.open("/battlog.csv", O_WRONLY | O_CREAT | O_APPEND);
    if (!f)
        return;
    if (f.fileSize() == 0)
        f.println("uptime_s,mv,pct,usb,chg,screen,dimfloor,brightness");
    f.println(line);
    f.close();
}

void TFTView_320x240::serviceStayOn(void)
{
    const uint32_t now = lv_tick_get();
    const int stay = tdeck_lock_stayon_mins();

    // Window expired -> go properly dark. 255 means never expire.
    if (stay != 255 && stay > 0 && (now - stayOnSinceMs) > (uint32_t)stay * 60000UL) {
        stayOnSinceMs = 0;
        tdeck_dim_floor = 0;
        tdeck_hold_dark = true;
        lockState = LOCK_DARK;
        return;
    }

    // jejeronimo's ask: "when a single press of the trackball or any key is pressed, the
    // brightness should go to 100% for 3 seconds, without exiting sleep mode. This will allow
    // you to read the time or battery status even in direct sunlight."
    const int pct = tdeck_lock_dim_pct();
    const uint8_t dim = (uint8_t)(pct <= 0 ? 1 : (pct * 255) / 100);
    if (stayOnBoostUntil) {
        if (now < stayOnBoostUntil) {
            tdeck_dim_floor = 255;
            setBrightness(255);
        } else {
            stayOnBoostUntil = 0;
            tdeck_dim_floor = dim;
            setBrightness(dim);
        }
    } else if (tdeck_dim_floor != dim) {
        tdeck_dim_floor = dim; // the setting changed under us
    }

    // Drift. ⚠️ This is NOT protecting the panel: it is an IPS LCD, and burn-in is an OLED
    // failure mode. LCDs show temporary image retention at worst and it fades on its own. The
    // drift is here because a frozen screen looks broken and a slowly moving one looks alive,
    // and because it costs one object move a minute. Said plainly so nobody later "fixes" a
    // burn-in problem this device does not have.
    if (now - stayOnDriftMs > 60000) {
        stayOnDriftMs = now;
        stayOnDriftIdx = (stayOnDriftIdx + 1) % 8;
        static const int8_t kDx[8] = {0, 4, 6, 4, 0, -4, -6, -4};
        static const int8_t kDy[8] = {-5, -3, 0, 3, 5, 3, 0, -3};
        const int dx = kDx[stayOnDriftIdx], dy = kDy[stayOnDriftIdx];
        for (lv_obj_t *o : {glance_clock_label, glance_date_label, glance_list}) {
            if (!o)
                continue;
            lv_obj_set_style_translate_x(o, dx, LV_PART_MAIN);
            lv_obj_set_style_translate_y(o, dy, LV_PART_MAIN);
        }
    }
}

// A key or the trackball was pressed while the lock screen is lit: brighten for three
// seconds, do NOT unlock. Called from the poll when the driver raises the flag.
void TFTView_320x240::stayOnBoost(void)
{
    if (!stayOnSinceMs)
        return;
    stayOnBoostUntil = lv_tick_get() + 3000;
}

// Put the glance into its "kept lit" state. This MUST run wherever the glance is shown, not
// just where it is locked from: the wake path clears stayOnSinceMs and the dim floor on its
// way out of the dark (rightly - it is waking) and then shows the glance, and for want of
// this call that glance faded to black on the general screen timeout with the 3-second
// brighten switched off. Jake: "it waits till screen timeout length ... then it dims".
void TFTView_320x240::armLockGlance(void)
{
    const int stay = tdeck_lock_stayon_mins();
    if (stay == 0) {
        // "Keep lit" is off: the glance is meant to fade all the way out on the normal
        // timeout, so leave the floor at 0 and do not touch the user's timeout.
        stayOnSinceMs = 0;
        stayOnBoostUntil = 0;
        tdeck_dim_floor = 0;
        return;
    }
    stayOnSinceMs = lv_tick_get();
    stayOnBoostUntil = 0;
    // The user's value is SAVED, not overwritten - it comes back on unlock, so Settings >
    // Screen Timeout still means what it says for the unlocked device.
    if (!stayOnSavedTimeout) {
        stayOnSavedTimeout = (int32_t)db.uiConfig.screen_timeout + 1; // +1: 0 is a real value
        displaydriver->setScreenTimeout(kLockFadeSecs);
    }
    // 0% would be indistinguishable from off, so the floor never goes below 1.
    const int pct = tdeck_lock_dim_pct();
    tdeck_dim_floor = (uint8_t)(pct <= 0 ? 1 : (pct * 255) / 100);
    tdeck_hold_dark = false;
    LOG_INFO("lock glance armed: floor=%d fade=%us stay=%d", (int)tdeck_dim_floor, (unsigned)kLockFadeSecs, stay);
}

// Put the user back where they were before the device locked itself.
//
// Jake, 2026-09-25: "when my device sleeps on its own and i unlock it again, can we have it go to
// the current app open ... it seems to close everything and go back to the homepage".
//
// ⛔ THE SAVED POINTER CAN BE DEAD BY NOW, and following it would be a crash, not a bug. The idle
// teardown hooks run WHILE THE DEVICE IS LOCKED - gemini_idle_check() and chess_idle_check() are
// in the same poll that notices the lock - and both delete their whole screen to hand memory back.
// So the one app most likely to be open when it sleeps is also the one most likely to have been
// freed underneath us. lv_obj_is_valid() is the check; Home is the answer when it fails.
// Remember the screen that is about to be covered by a lock screen.
//
// ⛔ CALLED FROM EVERY ROUTE INTO A LOCK SCREEN, not just lockDevice(). The first version only
// captured in lockDevice(), and Jake found the hole immediately: "i let it sleep with the mail
// app ... it did a breif flash on the mail app ... typed it in and i was at the homepage again".
// That brief flash of Mail is the whole diagnosis - the screen had been BLANKED by the display
// driver's own timeout without lockDevice() ever running, so nothing had been remembered, and the
// wake path went glance -> pad -> Home. Capture where the lock screens are SHOWN and it does not
// matter who decided to show them.
void TFTView_320x240::rememberScreenBeforeLock(void)
{
    // ⛔ ONLY ON THE WAY IN, i.e. from not-locked. MEASURED FAILING without this: open Maps, let
    // it sleep, wake it, slide, type the PIN -> landed on Home.
    //
    // The lock screens are shown on the way UP as well as on the way down. Waking goes
    // dark -> glance -> pad, and by then lockDevice() has already put Home underneath the black -
    // so those calls cheerfully recorded "the launcher" over the "Maps" captured when the device
    // actually went to sleep. The capture has to fire on the transition out of LOCK_NONE and
    // never again until the device is unlocked.
    //
    // This still covers the case the extra call sites were added for - Jake's Mail report, where
    // the display driver blanked the screen without lockDevice() ever running. Nothing set
    // lockState there, so it is still LOCK_NONE when the glance appears, and Mail gets recorded.
    // ⛔ FIRST RECORDER WINS. Gating on lockState was wrong and MEASURED INTERMITTENT - pass,
    // fail, fail, pass - because it depends on which sleep path ran, and there are two:
    //
    //   lockDevice()          sets lockState AND loads Home under the black. Captures correctly
    //                         on the way down, before Home replaces the app.
    //   the display timeout   just blanks the backlight. lockState is untouched and the APP IS
    //                         STILL THE ACTIVE SCREEN - which is exactly why Jake saw "a breif
    //                         flash on the mail app" before the PIN pad.
    //
    // The lock screens are then shown on the way UP as well, and in the first case Home is by
    // then the active screen - so a way-up capture would overwrite the good answer with "Home".
    // Gating on lockState tried to stop that and instead blocked the second path entirely,
    // whenever something had already set lockState on the way down.
    //
    // Whoever records first is the one that saw the real screen. restoreAfterUnlock() clears it,
    // so every lock cycle starts empty.
    if (preLockScreen)
        return;
    lv_obj_t *cur = lv_screen_active();
    // ⛔ NEVER THE SPLASH OR THE BLANK SCREEN. JAKE DIAGNOSED THIS ONE: "Could it be not
    // rebooting but just showing the splash screen?" - and that is exactly what it was.
    //
    // At boot the splash IS the active screen when showLockPad() puts the keypad over it. This
    // function then dutifully recorded "the screen he was on" as the splash, and the very first
    // unlock restored him to it. He typed his PIN and got the t-ui logo, every time, on every
    // fresh boot - which from the outside is indistinguishable from a crash and reboot. I spent
    // hours hunting a crash that was never happening; the device never restarted once, uptime
    // read 19,628s straight through it.
    //
    // ⚠️ And I could not reproduce it because my testing always opened an app first, which
    // overwrote the capture before I looked. It needed a FRESH BOOT then an unlock - the one
    // sequence a person does every morning and a test script never did.
    const bool notWorthIt = !cur || cur == lockpad_screen || cur == lockglance_screen ||
                            cur == objects.boot_screen || cur == objects.blank_screen;
    if (!notWorthIt) {
        preLockScreen = cur;
        ILOG_INFO("lock: remembered screen %p (launcher=%p)", (void *)cur, (void *)launcher_screen);
    } else {
        ILOG_INFO("lock: nothing worth remembering (cur=%p)", (void *)cur);
    }
}

void TFTView_320x240::restoreAfterUnlock(void)
{
    // ⛔ lv_obj_is_valid() IS NOT ENOUGH, AND THIS REBOOTED JAKE'S DEVICE.
    //
    // "on the color whenever im tpying in the pin, its just reboots" - on the OK press, i.e. right
    // here. lv_obj_is_valid() walks the whole tree and returns true for ANY live object, children
    // included. Gemini and chess DELETE THEIR ENTIRE SCREEN while the device is asleep, to hand
    // memory back - so the saved pointer can be freed, the allocator can hand that address to some
    // button on another screen, and is_valid() then cheerfully says yes. Passing a button to
    // lv_screen_load_anim() is what reboots it.
    //
    // A screen is an object with NO PARENT. Check validity FIRST - that call never dereferences
    // the candidate, it only compares pointers - and only then ask for its parent.
    //
    // ⚠️ This is also exactly why I could not reproduce it: I tested with Settings and Maps, which
    // are never freed. Jake uses Mail, Gemini and chess, which are. Choosing the convenient test
    // subject chose away the bug.
    // ⚠️ I DISABLED THIS ONCE ON EVIDENCE THAT TURNED OUT TO BE MY OWN TEST HARNESS. Two runs
    // "rebooted" on wake, so resume was neutralised to isolate it - and then the same test
    // rebooted with resume already off. The difference was that those runs CLOSED AND REOPENED
    // the serial port across the sleep, which can toggle the reset line on this chip. Keeping the
    // port open and silent, the same cycle passes and logs live=0 / isScreen=0: the freed Gemini
    // screen correctly rejected, fall back to Home, no crash. Re-enabled.
    lv_obj_t *want = launcher_screen;
    const bool live = preLockScreen && lv_obj_is_valid(preLockScreen);
    const bool isScreen = live && lv_obj_get_parent(preLockScreen) == NULL;
    if (isScreen && preLockScreen != lockpad_screen && preLockScreen != lockglance_screen)
        want = preLockScreen;
    ILOG_INFO("lock: restoring %p (saved=%p launcher=%p live=%d isScreen=%d)", (void *)want, (void *)preLockScreen,
              (void *)launcher_screen, (int)live, (int)isScreen);
    preLockScreen = nullptr; // one-shot: a later unlock must not resurrect an older screen
    if (want)
        lv_screen_load_anim(want, LV_SCR_LOAD_ANIM_NONE, 0, 0, false);
}

void TFTView_320x240::lockDevice(void)
{
    // Remember where we were, BEFORE any lock screen replaces it. Guarded on "not already a lock
    // screen" because this is also called from the PIN pad's own idle timeout to drop back to
    // black - and letting that overwrite the answer with "the lock screen" is how the feature
    // would quietly stop working after ten seconds of sitting there.
    rememberScreenBeforeLock();
    // ⛔ THERE IS NO SEPARATE SCREENSAVER, AND THAT IS DELIBERATE.
    // jeeab/t-ui#8 asked for one. Jake's call, and it is right: a screensaver and a lock
    // screen both showing the clock, date and battery is one screen too many, and having to
    // pass through both to get in is worse than either. The glance already IS the
    // screensaver, so it simply learns to stay lit instead of fading to black.
    //   "it just seems goofy to have the screensaver, then lock screen to open... make an
    //    option for the lock screen to always stay on"
    // Everything worth keeping from the original request survives: adjustable brightness, no
    // key waking it by accident, and a press bringing it to full for three seconds WITHOUT
    // unlocking, so the time is readable in direct sunlight.
    const int stay = tdeck_lock_stayon_mins();
    if (stay != 0 && tdeck_lock_mode() != 0) {
        lockState = LOCK_GLANCE;
        lockLen = 0;
        lockDigits[0] = 0;
        if (lockedAtMs == 0)
            lockedAtMs = lv_tick_get();
        showLockGlance(); // arms itself - see armLockGlance()
        // ⭐ THE LOCK SCREEN OWNS ITS OWN DIMMING while it is being kept lit. Jake: "the screen
        // keep awake in the general settings vs the lock screen settings seem to fight each
        // other" - and they did, because Settings > Screen Timeout drives the FADE while this
        // page only sets the floor the fade stops at. With the timeout off, the driver never
        // faded at all and the lock screen sat at full brightness with "Keep screen on"
        // apparently doing nothing; with it short, the page dimmed on a schedule that had
        // nothing to do with the minutes chosen here. That setup now lives in armLockGlance(),
        // called from showLockGlance(), because the WAKE path shows this same screen and was
        // getting none of it.
        //
        // ⛔ NOT GATED, whatever the unlock key is. This screen shows a slider and a caption
        // saying "slide to unlock", so the slide has to work - a visible control that ignores
        // you is worse than no control. tdeck_input_gated is not a keyboard gate, it gates
        // touch and the trackball too, and using it here made the lock screen unusable.
        // "No key wakes it from a pocket" is the keyboard driver's job, and it does it by
        // asking tdeck_stayon_active() rather than by having input switched off wholesale.
        tdeck_input_gated = false;
        return;
    }
    stayOnSinceMs = 0;
    tdeck_dim_floor = 0;
    lockState = LOCK_DARK;
    // Only start the grace clock on a FRESH lock. The pad's own idle timeout calls this to
    // drop back to black, and letting that restart the clock would quietly extend the window
    // every ten seconds for as long as the device sat there.
    if (lockedAtMs == 0)
        lockedAtMs = lv_tick_get();
    lockLen = 0;
    lockDigits[0] = 0;
    if (launcher_screen) // put Home under the black so unlock returns cleanly
        lv_screen_load_anim(launcher_screen, LV_SCR_LOAD_ANIM_NONE, 0, 0, false);
    tdeck_hold_dark = true;   // LGFXDriver snaps the backlight to 0 and holds it
    tdeck_input_gated = true; // ignore touch/keyboard/roll until a double-click
}

uint32_t TFTView_320x240::effectiveLockPin(void)
{
    // Jake, 2026-09-19: "can i have either or, pin or swipe? ... seems like i have to
    // have both." Only PIN mode has a code. In Swipe mode the glance still appears and
    // still has to be slid, but nothing ever asks for four digits.
    if (tdeck_lock_mode() != 2)
        return 0;
    // Lock switched off in Settings -> report 0. Every gate in this file already treats 0 as
    // "no lock" (boot and wake both skip the pad on 0), so one flag checked in one place
    // disables the whole lock cleanly. Default is ON, so untouched devices are unchanged.
    if (!tdeck_lock_enabled())
        return 0;
    // The PIN is stored as a NUMBER, and 0 doubles as "no PIN set" — so 0000 can never act as a
    // real lock (indistinguishable from unset, and unset used to mean "open"). We therefore use
    // 1234 as the built-in default: an unset device locks with 1234, which the user can change
    // to their own code in Settings. (Someone who explicitly picks 0000 just gets 1234 too.)
    return db.uiConfig.pin_code == 0 ? 1234 : db.uiConfig.pin_code;
}

void TFTView_320x240::updateLockDisplay(void)
{
    char masked[9];
    for (uint8_t i = 0; i < lockLen && i < 8; i++)
        masked[i] = '*';
    masked[lockLen] = 0;
    if (lock_digits_label)
        lv_label_set_text(lock_digits_label, lockLen ? masked : "----");
}

// -----------------------------------------------------------------------------
// The glance screen: what an old iPod touch did.
//
// Jake, 2026-09-18: "lockscreen. screen that shows notifications with an 'unlock'
// button(or ball click). then prompts for pin if set." Then: "maybe swipe to unlock",
// "like an old ipod touch".
//
// So waking no longer lands you straight on a keypad. It lands on a lit screen showing
// the time and WHO has messaged you, with a slider along the bottom. Slide it and you
// get the PIN pad - or, inside the grace period, straight in.
//
// Nothing here can read a message: the list shows who and the first few words, which is
// the whole point of a glance, and getting at anything still needs the code. The rows
// are deliberately NOT clickable - a tappable name would be a way round the lock.
// -----------------------------------------------------------------------------
// The "Ask for PIN" button's caption, in plain words rather than a number of seconds.
// Five seconds, then grab whatever is on the glass.
//
// The countdown is the whole point: a screenshot taken the instant the button is pressed is
// a picture of the Settings screen, which is never the thing anyone wants to show anybody.
// Five seconds is enough to get back to the launcher and into the app that is misbehaving.
// One deliberate position broadcast, and then say what happened - including the coordinates,
// so it is obvious whether the GPS had anything worth sending.
void TFTView_320x240::sendLocationNow(void)
{
    if (!share_now_hint)
        return;
    tdeck_share_location_request();
    lv_label_set_text(share_now_hint, "Sending...");
    // The send happens on the main loop, not here: transmitting from the LVGL task is how
    // the display's SPI lock ends up held while the radio wants it. Look back in a moment.
    lv_timer_t *check = lv_timer_create(
        [](lv_timer_t *t) {
            lv_timer_delete(t);
            if (!THIS->share_now_hint)
                return;
            const uint8_t st = tdeck_share_location_state();
            if (st == 2) {
                int32_t la = 0, lo = 0;
                static char msg[96];
                if (tdeck_gps_position(&la, &lo))
                    snprintf(msg, sizeof(msg), "Sent - you are at %.5f, %.5f", la * 1e-7, lo * 1e-7);
                else
                    snprintf(msg, sizeof(msg), "Sent.");
                lv_label_set_text(THIS->share_now_hint, msg);
            } else if (st == 3) {
                lv_label_set_text(THIS->share_now_hint,
                                  "No position yet - the GPS needs a fix before there is anything to send.");
            } else {
                lv_label_set_text(THIS->share_now_hint, "Broadcasts where you are right now, once.");
            }
            tdeck_share_location_clear();
        },
        700, nullptr);
    (void)check;
}

void TFTView_320x240::startScreenshotCountdown(void)
{
    static lv_timer_t *countdown = nullptr;
    static int left = 0;

    left = 5;
    if (shot_btn_label)
        lv_label_set_text(shot_btn_label, "5...");
    if (shot_hint_label)
        lv_label_set_text(shot_hint_label, "Go to the screen you want to capture.");

    if (!countdown) {
        countdown = lv_timer_create(
            [](lv_timer_t *t) {
                left--;
                if (left > 0) {
                    // The caption only exists while Settings is built; the capture does not
                    // depend on it, so a null label is not a reason to stop counting.
                    if (THIS->shot_btn_label) {
                        char b[8];
                        snprintf(b, sizeof(b), "%d...", left);
                        lv_label_set_text(THIS->shot_btn_label, b);
                    }
                    return;
                }
                lv_timer_pause(t);

                // Jake, 2026-09-19: "Can the screen or something flash when the screencap is
                // taken?" A white sheet over everything for ~90ms, on the top layer so it covers
                // whatever app is showing. It is put up BEFORE the capture is armed and taken
                // down after, and the capture itself waits for the next full frame - so the
                // flash is what you see, not what gets saved.
                {
                    lv_obj_t *flash = lv_obj_create(lv_layer_top());
                    lv_obj_remove_style_all(flash);
                    lv_obj_set_size(flash, LV_PCT(100), LV_PCT(100));
                    lv_obj_set_style_bg_color(flash, lv_color_hex(0xffffff), LV_PART_MAIN);
                    lv_obj_set_style_bg_opa(flash, LV_OPA_COVER, LV_PART_MAIN);
                    lv_obj_clear_flag(flash, LV_OBJ_FLAG_CLICKABLE);
                    lv_obj_move_foreground(flash);
                    lv_refr_now(NULL); // paint it NOW, before we start capturing
                    lv_timer_t *off = lv_timer_create(
                        [](lv_timer_t *ft) {
                            lv_obj_t *f = (lv_obj_t *)lv_timer_get_user_data(ft);
                            lv_timer_delete(ft);
                            if (f && lv_obj_is_valid(f))
                                lv_obj_delete(f);
                        },
                        90, flash);
                    (void)off;
                }
                tdeck_shot_begin();
                // LVGL only flushes what changed. On a screen that is just sitting there
                // nothing changes, so without this the capture would wait for a redraw that
                // never comes and quietly wedge. Invalidating the active screen forces a
                // full frame - which is also the only way to get a COMPLETE picture rather
                // than whichever corner happened to be dirty.
                if (lv_screen_active())
                    lv_obj_invalidate(lv_screen_active());
                lv_obj_invalidate(lv_layer_top());
                // The frame is captured by the flush callback and written on the main loop, so
                // the answer is not ready yet. Look again shortly and report what happened.
                lv_timer_create(
                    [](lv_timer_t *rt) {
                        lv_timer_delete(rt);
                        if (!THIS->shot_btn_label)
                            return;
                        lv_label_set_text(THIS->shot_btn_label, "In 5 seconds");
                        if (!THIS->shot_hint_label)
                            return;
                        const char *p = tdeck_shot_last_path();
                        if (tdeck_shot_failed() || !p || !p[0])
                            lv_label_set_text(THIS->shot_hint_label,
                                              "Could not save the screenshot. Is the card in?");
                        else {
                            static char msg[80];
                            snprintf(msg, sizeof(msg), "Saved %s", p);
                            lv_label_set_text(THIS->shot_hint_label, msg);
                        }
                    },
                    1500, nullptr);
            },
            1000, nullptr);
    }
    lv_timer_reset(countdown);
    lv_timer_resume(countdown);
}

void TFTView_320x240::updateLockGraceLabel(void)
{
    if (!lock_grace_label)
        return;
    switch (tdeck_lock_grace_secs()) {
    case 60:
        lv_label_set_text(lock_grace_label, "After 1 min");
        break;
    case 300:
        lv_label_set_text(lock_grace_label, "After 5 min");
        break;
    case 900:
        lv_label_set_text(lock_grace_label, "After 15 min");
        break;
    case 3600:
        lv_label_set_text(lock_grace_label, "After 1 hour");
        break;
    default:
        lv_label_set_text(lock_grace_label, "Always");
        break;
    }
}

// -----------------------------------------------------------------------------
// Remote control: the half that has to live on the UI task.
//
// Taps are injected through a SECOND LVGL pointer device rather than by poking the real
// touch driver. LVGL is happy to have several input devices, so this adds one that is
// idle except when a remote tap is pending - the touchscreen keeps working exactly as
// before and there is no shared state to corrupt.
//
// The press is held for a few read cycles before releasing. LVGL only turns a press into
// a CLICK once it has seen the pressed state, and a press+release inside a single read
// would be missed.
// -----------------------------------------------------------------------------
static lv_indev_t *s_remoteIndev = nullptr;
static lv_indev_t *s_remoteKeys = nullptr;
static int16_t s_remoteX = 0, s_remoteY = 0;
static int s_remoteHold = 0; // >0 = pressed for this many more reads
// A swipe is the same pointer walked along a line: press at the start, move a step per
// read, release at the end. LVGL's scroll/fling logic needs the intermediate points -
// jumping straight from start to end reads as a tap at the far end, not a drag.
static int16_t s_swipeFromX = 0, s_swipeFromY = 0, s_swipeToX = 0, s_swipeToY = 0;
static int s_swipeStep = 0, s_swipeSteps = 0;
static uint32_t s_remoteKey = 0;

static void remoteIndevRead(lv_indev_t *, lv_indev_data_t *data)
{
    if (s_swipeSteps > 0) {
        // Walk the line. The last step reports the end point still pressed; the read
        // after that releases, which is what turns it into a drag rather than a flick.
        const int i = s_swipeStep;
        const int n = s_swipeSteps;
        data->point.x = (lv_coord_t)(s_swipeFromX + (s_swipeToX - s_swipeFromX) * i / n);
        data->point.y = (lv_coord_t)(s_swipeFromY + (s_swipeToY - s_swipeFromY) * i / n);
        data->state = LV_INDEV_STATE_PRESSED;
        if (++s_swipeStep > n) {
            s_swipeSteps = 0;
            s_remoteX = s_swipeToX;
            s_remoteY = s_swipeToY;
        }
        return;
    }
    data->point.x = s_remoteX;
    data->point.y = s_remoteY;
    if (s_remoteHold > 0) {
        s_remoteHold--;
        data->state = LV_INDEV_STATE_PRESSED;
    } else {
        data->state = LV_INDEV_STATE_RELEASED;
    }
}

static void remoteKeyRead(lv_indev_t *, lv_indev_data_t *data)
{
    if (s_remoteKey) {
        data->key = s_remoteKey;
        data->state = LV_INDEV_STATE_PRESSED;
        s_remoteKey = 0;
    } else {
        data->state = LV_INDEV_STATE_RELEASED;
    }
}

void TFTView_320x240::remoteInit(void)
{
    if (s_remoteIndev)
        return;
    s_remoteIndev = lv_indev_create();
    lv_indev_set_type(s_remoteIndev, LV_INDEV_TYPE_POINTER);
    lv_indev_set_read_cb(s_remoteIndev, remoteIndevRead);
    s_remoteKeys = lv_indev_create();
    lv_indev_set_type(s_remoteKeys, LV_INDEV_TYPE_KEYPAD);
    lv_indev_set_read_cb(s_remoteKeys, remoteKeyRead);
    if (lv_group_get_default())
        lv_indev_set_group(s_remoteKeys, lv_group_get_default());
}

// ⭐ THE 10s CONNECTION-STATUS POLL, RUN FROM loop() INSTEAD OF THE UI TASK.
//
// See the note in the 10s block for why: PacketQueue::push takes a blocking std::mutex, and the
// "tft" task holds spiLock for the whole of task_handler() - so a contended mutex there stops
// the screen, the SD card and the radio together until the watchdog fires. Every one of the four
// newest stored freezes names that call.
//
// Here the same wait costs nothing but this function's own time. SharedQueue exists precisely to
// be used across tasks, so sending from loop() is what it is for.
void TFTView_320x240::connstatusService(void)
{
    if (!tdeck_connstatus_due)
        return;
    tdeck_connstatus_due = false;
    TFTView_320x240 *v = instance();
    if (v && v->controller)
        v->controller->requestDeviceConnectionStatus();
}

extern "C" void tdeck_connstatus_service(void)
{
    TFTView_320x240::connstatusService();
}

// Called from the UI poll timer. Does nothing at all until a command arrives.
void TFTView_320x240::remoteService(void)
{
    int x = 0, y = 0, x2 = 0, y2 = 0;
    const int cmd = tdeck_remote_take(&x, &y, &x2, &y2);
    if (!cmd)
        return;
    // Anything arriving over the cable counts as somebody using the device. Without this
    // the idle timeout fires between commands - driving it remotely meant watching it
    // re-lock every few seconds, and screens captured after a command were often the lock
    // screen rather than the thing just opened.
    lv_display_trigger_activity(NULL);
    char buf[176]; // @@info carries the LVGL pool figures too
    switch (cmd) {
    case 6: // ping
        tdeck_remote_reply("pong");
        break;
    case 5: { // info
        lv_obj_t *scr = lv_screen_active();
        const char *name = "?";
        if (scr == THIS->launcher_screen) name = "launcher";
        else if (scr == objects.main_screen) name = "mesh";
        else if (scr == THIS->lockglance_screen) name = "lock-glance";
        else if (scr == THIS->lockpad_screen) name = "lock-pad";
        else if (scr == THIS->settings_screen) name = "settings";
        else if (scr == THIS->maps_screen) name = "maps";
        else if (scr == THIS->lockpage_screen) name = "lock-settings";
        // Overlays live on the top LAYER rather than being screens of their own, so the
        // active screen is still whatever is behind them. The sweep needs to know which one
        // it is actually looking at, so say so.
        else if (THIS->pins_overlay) name = "pins";
        else if (THIS->rename_overlay) name = "rename";
        else if (THIS->share_overlay) name = "share-picker";
        // Free INTERNAL heap rides along: it is the number that predicts a crash on this
        // device, and I want to see it before asking for a screenshot, not after.
        // ⭐ WHY IT LAST RESTARTED, on every @@info. Jake's colour deck reboots when he types his
        // PIN and I cannot reproduce it over the cable - so the device has to be able to tell me
        // what happened after the fact. esp_reset_reason() is already captured at boot in
        // TDeckMemInfo; it just was not reachable from here. "panic" and "task watchdog" and
        // "brownout" want three completely different investigations, and guessing between them
        // has already cost a day.
        // ⭐ AND LVGL'S OWN POOL. Every screen, label and button lives in a 5MB block LVGL carved out
        // of PSRAM at boot, which heap_caps never sees - so an app that leaked its screen on every
        // open would fill it with the device's other numbers all reading healthy, and then LVGL
        // would hang on a failed allocation. Read HERE, on the UI task, because the pool is not
        // safe to walk while LVGL is allocating from it on another.
        lv_mem_monitor_t lvm;
        lv_mem_monitor(&lvm);
        snprintf(buf, sizeof(buf),
                 "info screen=%s uptime=%lus lock=%d heap=%uk lastreset=%s lvfree=%uk lvbig=%uk lvfrag=%u%%", name,
                 (unsigned long)(lv_tick_get() / 1000), (int)THIS->lockState,
                 (unsigned)(heap_caps_get_free_size(MALLOC_CAP_INTERNAL) / 1024), tdeck_prev_reason_str(),
                 (unsigned)(lvm.free_size / 1024), (unsigned)(lvm.free_biggest_size / 1024), (unsigned)lvm.frag_pct);
        tdeck_remote_reply(buf);
        break;
    }
    case 4: { // shot
        const bool armed = tdeck_shot_begin(); // may refuse - see the note on that function
        if (armed) {
            if (lv_screen_active())
                lv_obj_invalidate(lv_screen_active());
            lv_obj_invalidate(lv_layer_top());
        }
        tdeck_remote_reply(armed ? "shot armed" : "shot REFUSED - see the log line above");
        break;
    }
    case 3: // back
        THIS->handleBackGesture();
        tdeck_remote_reply("back");
        break;
    case 2: // home
        THIS->handleHomeGesture();
        tdeck_remote_reply("home");
        break;
    case 9: { // open a screen by name
        // Deferred: several of these load a screen, and we are inside the poll timer's
        // callback on objects that a screen change tears down.
        static int want = 0;
        want = x;
        lv_async_call(
            [](void *) {
                switch (want) {
                case 1: THIS->openLockSettings(); break;
                case 2: THIS->openSettings(); break;
                case 3: channels_open(); break;
                case 4: nodes_open(); break;
                case 5: notif_open(); break;
                case 6: notes_open(); break;
                case 7: THIS->showLockGlance(); break;
                case 8: favorites_open(); break;
                case 9: THIS->openMaps(); break;
                case 10: THIS->openMaps(); lv_async_call([](void *) { THIS->openPinsList(); }, nullptr); break;
                case 11: THIS->openGetApps(); break;
                case 12: THIS->showLockPad(false); break;
                case 13: chess_open(); break;
                case 14: mail_open(); break;
                default: break;
                }
            },
            nullptr);
        snprintf(buf, sizeof(buf), "open %d", x);
        tdeck_remote_reply(buf);
        break;
    }
    case 10: { // dump the tail of /diaglog.txt
        // PSRAM, and only the tail: the file grows for the life of the card and the whole of
        // it is neither wanted nor affordable.
        const int kTail = (x == 1) ? 6144 : 2048;
        char *tail = (char *)heap_caps_malloc(kTail + 1, MALLOC_CAP_SPIRAM);
        if (!tail) {
            tdeck_remote_reply("diag no memory");
            break;
        }
        int n = 0;
        // x picks the file: 0 = the fault log, 1 = the battery log.
        const char *path = (x == 1) ? "/battlog.csv" : "/diaglog.txt";
        FsFile f = SDFs.open(path, O_RDONLY);
        if (f) {
            const uint32_t sz = f.fileSize();
            if (sz > (uint32_t)kTail)
                f.seekSet(sz - kTail);
            n = f.read((uint8_t *)tail, kTail);
            f.close();
        }
        if (n <= 0) {
            heap_caps_free(tail);
            tdeck_remote_reply("diag empty or no card");
            break;
        }
        tail[n] = 0;
        // Skip the first partial line when we seeked into the middle of one.
        char *p = tail;
        if (n == kTail) {
            char *nl = strchr(tail, '\n');
            if (nl)
                p = nl + 1;
        }
        int lines = 0;
        while (*p) {
            char *nl = strchr(p, '\n');
            if (nl)
                *nl = 0;
            // println() writes CRLF, so each line arrives with a trailing carriage return
            // that the terminal renders as a stray character. Trim it.
            char *cr = strchr(p, '\r');
            if (cr)
                *cr = 0;
            if (*p) {
                LOG_INFO("@@dg %s", p);
                lines++;
            }
            if (!nl)
                break;
            p = nl + 1;
        }
        heap_caps_free(tail);
        snprintf(buf, sizeof(buf), "diagend %d", lines);
        tdeck_remote_reply(buf);
        break;
    }
    case 11: { // scroll the active screen to an absolute y
        lv_obj_t *scr = lv_screen_active();
        if (scr)
            lv_obj_scroll_to_y(scr, x, LV_ANIM_OFF);
        snprintf(buf, sizeof(buf), "scroll %d", x);
        tdeck_remote_reply(buf);
        break;
    }
    case 16: { // @@place <words>: the offline place search, timed on the real card
        static PlaceHit hits[4];
        PlaceSearchInfo inf;
        float lat = 0, lon = 0;
        int32_t gla = 0, glo = 0;
        if (THIS->userMap)
            THIS->userMap->getCenter(lat, lon);
        else if (tdeck_gps_position(&gla, &glo)) {
            lat = gla * 1e-7f;
            lon = glo * 1e-7f;
        }
        const int n = placenames_search(tdeck_remote_arg(), lat, lon, hits, 4, 1500, &inf);
        // Names and distances only - never a coordinate (the map centre is often home).
        int w = snprintf(buf, sizeof(buf), "place n=%d files=%u reads=%u ms=%lu%s here=%d cities=%d:", n,
                         (unsigned)inf.files, (unsigned)inf.reads, (unsigned long)inf.ms, inf.truncated ? " TRUNC" : "",
                         (int)inf.haveHere, (int)inf.haveCities);
        for (int i = 0; i < n && w > 0 && w < (int)sizeof(buf) - 8; i++)
            w += snprintf(buf + w, sizeof(buf) - w, " %.18s/%s/%.0fkm", hits[i].name, placenames_kind_name(hits[i].kind),
                          hits[i].km);
        tdeck_remote_reply(buf);
        break;
    }
    case 15: // ⛔ synthetic coverage cells. Queued rather than run on the serial task because it
        THIS->coverageTestFill(); // touches LVGL, which belongs to the "tft" task and nothing else.
        snprintf(buf, sizeof(buf), "cov test %d cells (SYNTHETIC - nothing saves until @@cov clear)",
                 tdeck_coverage_count());
        tdeck_remote_reply(buf);
        break;
    case 8: // key
        THIS->remoteInit();
        s_remoteKey = (uint32_t)x;
        snprintf(buf, sizeof(buf), "key %d", x);
        tdeck_remote_reply(buf);
        break;
    case 7: // swipe
        THIS->remoteInit();
        s_swipeFromX = (int16_t)x;
        s_swipeFromY = (int16_t)y;
        s_swipeToX = (int16_t)x2;
        s_swipeToY = (int16_t)y2;
        s_swipeStep = 0;
        s_swipeSteps = 12; // enough points that LVGL sees a drag, few enough to be quick
        snprintf(buf, sizeof(buf), "swipe %d %d -> %d %d", x, y, x2, y2);
        tdeck_remote_reply(buf);
        break;
    case 1: // tap
        THIS->remoteInit();
        s_remoteX = (int16_t)x;
        s_remoteY = (int16_t)y;
        s_remoteHold = 3; // a few reads, so LVGL registers a press then a release
        snprintf(buf, sizeof(buf), "tap %d %d", x, y);
        tdeck_remote_reply(buf);
        break;
    default:
        break;
    }
}

// ---------------------------------------------------------------------------
// Settings > Lock screen. Jake, 2026-09-19: "hint hint for putting everything into a
// lockscreen page on the settings."
//
// The four lock settings used to be scattered down the main Settings list between
// brightness and Wi-Fi. They are one subject, so they get one page, and the main list
// gets a single row that opens it.
//
// Every control here is a cycling BUTTON rather than a dropdown: lv_dropdown opens a
// list that has misbehaved on this screen before, and none of these has more than five
// choices. One tap moves to the next, which is faster than opening a list anyway.
// ---------------------------------------------------------------------------
static const char *lockModeName(int m)
{
    switch (m) {
    case 0:  return "Off";
    case 1:  return "Swipe";
    default: return "PIN";
    }
}

static const char *lockWidgetName(int w)
{
    switch (w) {
    case 0:  return "None";
    case 1:  return "Weather";
    case 2:  return "Satellites";
    default: return "Sun";
    }
}

static const char *stayOnName(int m)
{
    switch (m) {
    case 0:   return "Off";
    case 5:   return "5 min";
    case 10:  return "10 min";
    case 30:  return "30 min";
    default:  return "Always";
    }
}

static const char *unlockKeyName(int k)
{
    switch (k) {
    case 1:  return "Spacebar";
    case 2:  return "Alt + W";
    default: return "Slide only";
    }
}

static const char *wxPeriodName(uint32_t m)
{
    switch (m) {
    case 0:   return "Never";
    case 30:  return "30 min";
    case 180: return "3 hours";
    case 360: return "6 hours";
    default:  return "1 hour";
    }
}

void TFTView_320x240::updateLockPageLabels(void)
{
    if (lockpage_mode_label)
        lv_label_set_text(lockpage_mode_label, lockModeName(tdeck_lock_mode()));
    if (lockpage_widget_label)
        lv_label_set_text(lockpage_widget_label, lockWidgetName(tdeck_lock_widget()));
    if (lockpage_units_label)
        lv_label_set_text(lockpage_units_label, tdeck_units_metric() ? "C" : "F");
    if (lockpage_wx_label)
        lv_label_set_text(lockpage_wx_label, wxPeriodName(tdeck_lock_wx_minutes()));
    if (lockpage_grace_label) {
        switch (tdeck_lock_grace_secs()) {
        case 60:   lv_label_set_text(lockpage_grace_label, "After 1 min"); break;
        case 300:  lv_label_set_text(lockpage_grace_label, "After 5 min"); break;
        case 900:  lv_label_set_text(lockpage_grace_label, "After 15 min"); break;
        case 3600: lv_label_set_text(lockpage_grace_label, "After 1 hour"); break;
        default:   lv_label_set_text(lockpage_grace_label, "Always"); break;
        }
    }
    // Rows that only make sense for the mode you are in. A greyed-out PIN row on a
    // device with no PIN is a question the user should never have to answer.
    const bool pinMode = (tdeck_lock_mode() == 2);
    const bool weather = (tdeck_lock_widget() == 1);
    // The units row belongs to the weather widget, so it appears and disappears with it.
    if (lockpage_units_row) {
        if (weather)
            lv_obj_remove_flag(lockpage_units_row, LV_OBJ_FLAG_HIDDEN);
        else
            lv_obj_add_flag(lockpage_units_row, LV_OBJ_FLAG_HIDDEN);
    }
    const bool staying = (tdeck_lock_stayon_mins() != 0);
    if (lockpage_stay_label)
        lv_label_set_text(lockpage_stay_label, stayOnName(tdeck_lock_stayon_mins()));
    if (lockpage_dim_label) {
        char b[8];
        snprintf(b, sizeof(b), "%d%%", tdeck_lock_dim_pct());
        lv_label_set_text(lockpage_dim_label, b);
    }
    if (lockpage_unlock_label)
        lv_label_set_text(lockpage_unlock_label, unlockKeyName(tdeck_lock_unlock_key()));
    for (auto &pair : std::initializer_list<std::pair<lv_obj_t *, bool>>{
             {lockpage_pin_row, pinMode},
             {lockpage_grace_row, pinMode},
             {lockpage_wx_row, weather},
             {lockpage_dim_row, staying},
             {lockpage_unlock_row, staying}}) {
        if (!pair.first)
            continue;
        if (pair.second)
            lv_obj_clear_flag(pair.first, LV_OBJ_FLAG_HIDDEN);
        else
            lv_obj_add_flag(pair.first, LV_OBJ_FLAG_HIDDEN);
    }
}

// One row: a title on the left and a control on the right, in a container so the whole
// row can be hidden as a unit when it does not apply.
lv_obj_t *TFTView_320x240::lockPageRow(lv_obj_t *parent, const char *title, int y, const char *btnText,
                                       lv_obj_t **outLabel, lv_event_cb_t cb)
{
    lv_obj_t *row = lv_obj_create(parent);
    lv_obj_remove_style_all(row);
    lv_obj_set_size(row, 320, 40);
    lv_obj_align(row, LV_ALIGN_TOP_LEFT, 0, y);
    lv_obj_clear_flag(row, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t *t = lv_label_create(row);
    lv_label_set_text(t, title);
    lv_obj_set_style_text_color(t, lv_color_hex(0xffffff), LV_PART_MAIN);
    lv_obj_align(t, LV_ALIGN_LEFT_MID, 16, 0);

    lv_obj_t *b = lv_btn_create(row);
    lv_obj_set_size(b, 124, 30);
    lv_obj_align(b, LV_ALIGN_RIGHT_MID, -16, 0);
    lv_obj_set_style_radius(b, 8, LV_PART_MAIN);
    lv_obj_set_style_bg_color(b, lv_color_hex(0x2c2c2e), LV_PART_MAIN);
    lv_obj_add_event_cb(b, cb, LV_EVENT_CLICKED, NULL);
    lv_obj_t *l = lv_label_create(b);
    lv_label_set_text(l, btnText);
    lv_obj_set_style_text_font(l, &ui_font_montserrat_12, LV_PART_MAIN);
    lv_obj_center(l);
    if (outLabel)
        *outLabel = l;
    return row;
}

void TFTView_320x240::openLockSettings(void)
{
    if (!lockpage_screen) {
        lockpage_screen = lv_obj_create(NULL);
        tui_statusbar_reserve(lockpage_screen); // an ordinary settings page: you are already unlocked here
        lv_obj_set_style_bg_color(lockpage_screen, lv_color_hex(0x000000), LV_PART_MAIN);
        lv_obj_set_scroll_dir(lockpage_screen, LV_DIR_VER);
        lv_obj_set_scrollbar_mode(lockpage_screen, LV_SCROLLBAR_MODE_AUTO);

        lv_obj_t *back = lv_btn_create(lockpage_screen);
        lv_obj_set_size(back, 54, 26);
        lv_obj_align(back, LV_ALIGN_TOP_LEFT, 8, 5);
        lv_obj_set_style_radius(back, 8, LV_PART_MAIN);
        lv_obj_set_style_bg_color(back, lv_color_hex(0x2c2c2e), LV_PART_MAIN);
        lv_obj_add_event_cb(
            back, [](lv_event_t *) { lv_async_call([](void *) { THIS->openSettings(); }, nullptr); },
            LV_EVENT_CLICKED, NULL);
        lv_obj_t *bl = lv_label_create(back);
        lv_label_set_text(bl, "Back");
        lv_obj_set_style_text_font(bl, &ui_font_montserrat_12, LV_PART_MAIN);
        lv_obj_center(bl);

        lv_obj_t *title = lv_label_create(lockpage_screen);
        lv_label_set_text(title, "Lock screen");
        lv_obj_set_style_text_color(title, lv_color_hex(0xffffff), LV_PART_MAIN);
        lv_obj_align(title, LV_ALIGN_TOP_MID, 0, 8);

        int y = 44;
        lockPageRow(lockpage_screen, "Lock", y, "PIN", &lockpage_mode_label, [](lv_event_t *) {
            tdeck_lock_set_mode((tdeck_lock_mode() + 1) % 3);
            THIS->updateLockPageLabels();
        });
        y += 42;
        lockpage_pin_row = lockPageRow(lockpage_screen, "Change PIN", y, "Change", nullptr,
                                       [](lv_event_t *) { THIS->showLockPad(true); });
        y += 42;
        lockpage_grace_row = lockPageRow(lockpage_screen, "Ask for PIN", y, "Always", &lockpage_grace_label,
                                         [](lv_event_t *) {
                                             static const uint32_t kSteps[] = {0, 60, 300, 900, 3600};
                                             const uint32_t cur = tdeck_lock_grace_secs();
                                             int at = 0;
                                             for (int i = 0; i < 5; i++)
                                                 if (kSteps[i] == cur)
                                                     at = i;
                                             tdeck_lock_set_grace_secs(kSteps[(at + 1) % 5]);
                                             THIS->updateLockPageLabels();
                                         });
        y += 48;
        lockPageRow(lockpage_screen, "Widget", y, "Sun", &lockpage_widget_label, [](lv_event_t *) {
            tdeck_lock_set_widget((tdeck_lock_widget() + 1) % 4);
            THIS->updateLockPageLabels();
        });
        y += 42;
        lockpage_wx_row = lockPageRow(lockpage_screen, "Weather update", y, "1 hour", &lockpage_wx_label,
                                      [](lv_event_t *) {
                                          static const uint32_t kMins[] = {0, 30, 60, 180, 360};
                                          const uint32_t cur = tdeck_lock_wx_minutes();
                                          int at = 2;
                                          for (int i = 0; i < 5; i++)
                                              if (kMins[i] == cur)
                                                  at = i;
                                          tdeck_lock_set_wx_minutes(kMins[(at + 1) % 5]);
                                          THIS->updateLockPageLabels();
                                      });
        y += 42;
        // Jake: "can we have an option of F or C on the weather widget." Sits with the weather
        // rows because that is where he went looking, and hides with them when the widget is
        // something else.
        //
        // ⭐ It drives Meshtastic's OWN config.display.units, which the widget already read -
        // the units were never the problem, the missing switch was. A widget-local setting
        // would have been easier and worse: the widget saying 18C while the node list said 64F,
        // with no answer to which one the device is actually on.
        lockpage_units_row = lockPageRow(lockpage_screen, "Temperature", y, "F", &lockpage_units_label,
                                         [](lv_event_t *) {
                                             tdeck_units_set_metric(!tdeck_units_metric());
                                             // Update the copy the widget reads now, so it flips
                                             // immediately instead of after the next config sync -
                                             // the same reason the 12h switch does it.
                                             THIS->db.config.display.units =
                                                 tdeck_units_metric()
                                                     ? meshtastic_Config_DisplayConfig_DisplayUnits_IMPERIAL
                                                     : meshtastic_Config_DisplayConfig_DisplayUnits_METRIC;
                                             THIS->updateLockPageLabels();
                                         });
        y += 48;

        // ---- keeping the lock screen lit (jeeab/t-ui#8, reshaped) --------------------------
        // There is no separate screensaver: this IS the screensaver. See lockDevice().
        lockPageRow(lockpage_screen, "Keep screen on", y, "Off", &lockpage_stay_label, [](lv_event_t *) {
            static const int kSteps[] = {0, 5, 10, 30, 255};
            const int cur = tdeck_lock_stayon_mins();
            int at = 0;
            for (int i = 0; i < 5; i++)
                if (kSteps[i] == cur)
                    at = i;
            tdeck_lock_set_stayon_mins(kSteps[(at + 1) % 5]);
            THIS->updateLockPageLabels();
        });
        y += 42;
        lockpage_dim_row = // "Dim level: 60%" reads like "dimmed BY 60%", i.e. darker - Jake asked "so a higher
        // percent means brighter?", which is the question a bad label produces. Higher IS
        // brighter (the value becomes a brightness floor), so name it that way.
        lockPageRow(lockpage_screen, "Lock brightness", y, "15%", &lockpage_dim_label,
                                       [](lv_event_t *) {
                                           // Jake asked for brighter options. 80 and 100 matter outdoors: at 60% the glance is still
                                           // hard to read in daylight, and "keep the screen on" is
                                           // worth little if you cannot see it.
                                           static const int kPct[] = {5, 10, 15, 25, 40, 60, 80, 100};
                                           const int cur = tdeck_lock_dim_pct();
                                           int at = 2;
                                           // ⚠️ Bound by the ARRAY, not a literal. Adding 80 and
                                           // 100 while this still said 6 meant those two were
                                           // never matched, so the cycle jumped back to 25%.
                                           for (int i = 0; i < (int)(sizeof(kPct) / sizeof(kPct[0])); i++)
                                               if (kPct[i] == cur)
                                                   at = i;
                                           tdeck_lock_set_dim_pct(kPct[(at + 1) % (int)(sizeof(kPct) / sizeof(kPct[0]))]);
                                           THIS->updateLockPageLabels();
                                       });
        y += 42;
        lockpage_unlock_row = lockPageRow(lockpage_screen, "Unlock with", y, "Slide only",
                                          &lockpage_unlock_label, [](lv_event_t *) {
                                              tdeck_lock_set_unlock_key((tdeck_lock_unlock_key() + 1) % 3);
                                              THIS->updateLockPageLabels();
                                          });
        y += 48;

        lv_obj_t *hint = lv_label_create(lockpage_screen);
        lv_obj_set_width(hint, 288);
        lv_label_set_long_mode(hint, LV_LABEL_LONG_WRAP);
        lv_obj_set_style_text_font(hint, &ui_font_montserrat_12, LV_PART_MAIN);
        lv_obj_set_style_text_color(hint, lv_color_hex(0x8e8e93), LV_PART_MAIN);
        lv_label_set_text(hint,
                          "Off: wakes straight to Home.  Swipe: slide to unlock, no code.  "
                          "PIN: slide, then the keypad.\n\n"
                          "The widget fills the lock screen when nothing needs your attention. "
                          "Notifications take that space until you clear them.\n\n"
                          "Weather keeps its last reading when it cannot reach the internet.\n\n"
                          "Keep screen on leaves this screen showing the time, dimmed, instead of "
                          "going black. Any key or the trackball brightens it for 3 seconds "
                          "without unlocking. Only the unlock key gets you in - Alt + W is much "
                          "harder to press by accident in a pocket than the spacebar.");
        lv_obj_align(hint, LV_ALIGN_TOP_LEFT, 16, y);
    }
    updateLockPageLabels();
    lv_screen_load_anim(lockpage_screen, LV_SCR_LOAD_ANIM_NONE, 0, 0, false);
}

// The lock screen. Jake designed this one himself, 2026-09-19:
//
//   "Let's do battery top right, clock center, 'Notifications' top left. Which turns into
//    '1msg' or whatever when there is one. Have the notifications be a button that takes you
//    to the notifications page."
//
// and, for the space underneath:
//
//   "give the option of 'Lockscreen widget': Weather ... Satellites connected,
//    sundown/sunrise. Lets keep notifications prioitized on the lockscreen until you clear
//    the notifications."
//
// So: a thin top row of chrome, then ONE slot in the middle that belongs to whatever matters
// most at that moment - unread messages if there are any, otherwise the chosen widget - then
// slide to unlock along the bottom. Nothing competes for the same space.
//
// ⚠️ THE UNLOCK BUTTON IS GONE. It used to sit top-right; the battery lives there now. Two
// other ways in remain and both are deliberate: the slider, and a trackball double-click
// (handleHomeGesture). A tap near the slider's right-hand end also lands it, because that is
// how LVGL sliders behave - there is a PIN behind it either way.
void TFTView_320x240::showLockGlance(void)
{
    rememberScreenBeforeLock(); // whoever got us here, this is where the app disappears
    lockState = LOCK_GLANCE;
    lockLen = 0;
    lockDigits[0] = 0;
    armLockGlance(); // whoever is showing it, it is a kept-lit lock screen from here on

    if (!lockglance_screen) {
        lockglance_screen = lv_obj_create(NULL);
        lv_obj_set_style_bg_color(lockglance_screen, lv_color_hex(0x000000), LV_PART_MAIN);
        lv_obj_clear_flag(lockglance_screen, LV_OBJ_FLAG_SCROLLABLE);

        // ---- top left: Notifications, which is a button ----
        glance_notif_btn = lv_btn_create(lockglance_screen);
        lv_obj_set_size(glance_notif_btn, 104, 26);
        lv_obj_align(glance_notif_btn, LV_ALIGN_TOP_LEFT, 8, 6);
        lv_obj_set_style_radius(glance_notif_btn, 8, LV_PART_MAIN);
        lv_obj_set_style_border_width(glance_notif_btn, 1, LV_PART_MAIN);
        lv_obj_add_event_cb(
            glance_notif_btn,
            // Deferred: this handler belongs to a button on the screen that is about to be
            // replaced. The page it opens is READ-ONLY while the device is locked - tapping a
            // row there does not walk into the conversation, or the lock would be decorative.
            [](lv_event_t *) { lv_async_call([](void *) { notif_open(); }, nullptr); },
            LV_EVENT_CLICKED, NULL);
        glance_notif_label = lv_label_create(glance_notif_btn);
        lv_obj_set_style_text_font(glance_notif_label, &ui_font_montserrat_12, LV_PART_MAIN);
        lv_label_set_text(glance_notif_label, "Notifications");
        lv_obj_center(glance_notif_label);

        // ---- centre: the clock ----
        glance_clock_label = lv_label_create(lockglance_screen);
        lv_obj_set_style_text_color(glance_clock_label, lv_color_hex(0xffffff), LV_PART_MAIN);
        lv_obj_set_style_text_font(glance_clock_label, &ui_font_montserrat_20, LV_PART_MAIN);
        lv_obj_align(glance_clock_label, LV_ALIGN_TOP_MID, 0, 6);

        // ---- top right: the battery, as a figure AND a cell, so it reads without being read ----
        glance_bat_shell = lv_obj_create(lockglance_screen);
        lv_obj_remove_style_all(glance_bat_shell);
        lv_obj_set_size(glance_bat_shell, 24, 12);
        lv_obj_align(glance_bat_shell, LV_ALIGN_TOP_RIGHT, -10, 13);
        lv_obj_set_style_radius(glance_bat_shell, 3, LV_PART_MAIN);
        lv_obj_set_style_border_color(glance_bat_shell, lv_color_hex(0x8e8e93), LV_PART_MAIN);
        lv_obj_set_style_border_width(glance_bat_shell, 1, LV_PART_MAIN);
        lv_obj_clear_flag(glance_bat_shell, LV_OBJ_FLAG_SCROLLABLE);
        glance_bat_fill = lv_obj_create(glance_bat_shell);
        lv_obj_remove_style_all(glance_bat_fill);
        lv_obj_set_size(glance_bat_fill, 17, 8);
        lv_obj_align(glance_bat_fill, LV_ALIGN_LEFT_MID, 2, 0);
        lv_obj_set_style_radius(glance_bat_fill, 2, LV_PART_MAIN);
        lv_obj_set_style_bg_opa(glance_bat_fill, LV_OPA_COVER, LV_PART_MAIN);
        glance_bat_label = lv_label_create(lockglance_screen);
        lv_obj_set_style_text_font(glance_bat_label, &ui_font_montserrat_12, LV_PART_MAIN);
        lv_obj_set_style_text_color(glance_bat_label, lv_color_hex(0xffffff), LV_PART_MAIN);
        lv_obj_align(glance_bat_label, LV_ALIGN_TOP_RIGHT, -38, 13);

        glance_date_label = lv_label_create(lockglance_screen);
        lv_obj_set_style_text_color(glance_date_label, lv_color_hex(0x8e8e93), LV_PART_MAIN);
        lv_obj_set_style_text_font(glance_date_label, &ui_font_montserrat_12, LV_PART_MAIN);
        lv_obj_align(glance_date_label, LV_ALIGN_TOP_MID, 0, 36);

        // ---- the slot: notifications, or the widget, never both ----
        glance_list = lv_obj_create(lockglance_screen);
        lv_obj_remove_style_all(glance_list);
        lv_obj_set_size(glance_list, 300, 96);
        lv_obj_align(glance_list, LV_ALIGN_TOP_MID, 0, 62);
        lv_obj_set_flex_flow(glance_list, LV_FLEX_FLOW_COLUMN);
        lv_obj_set_style_pad_row(glance_list, 4, LV_PART_MAIN);
        lv_obj_set_style_pad_all(glance_list, 0, LV_PART_MAIN);
        lv_obj_set_scroll_dir(glance_list, LV_DIR_VER);

        // Slide to unlock. An lv_slider rather than a hand-rolled drag: it already handles the
        // press, the travel and the release, and the knob cannot be flicked past the end.
        glance_slider = lv_slider_create(lockglance_screen);
        lv_obj_set_size(glance_slider, 296, 44);
        lv_obj_align(glance_slider, LV_ALIGN_BOTTOM_MID, 0, -7);
        lv_slider_set_range(glance_slider, 0, 100);
        lv_slider_set_value(glance_slider, 0, LV_ANIM_OFF);
        lv_obj_set_style_bg_color(glance_slider, lv_color_hex(0x1c1c1e), LV_PART_MAIN);
        lv_obj_set_style_bg_opa(glance_slider, LV_OPA_COVER, LV_PART_MAIN);
        lv_obj_set_style_border_color(glance_slider, lv_color_hex(0x3a3a3c), LV_PART_MAIN);
        lv_obj_set_style_border_width(glance_slider, 1, LV_PART_MAIN);
        lv_obj_set_style_radius(glance_slider, 22, LV_PART_MAIN);
        // At value 0 an LVGL slider puts the knob's CENTRE on the track's left edge, so half
        // the knob hangs off the screen. Padding on MAIN insets the travel area and brings it
        // fully into view. Seen on the PC renderer; the build log has no opinion about this.
        lv_obj_set_style_pad_left(glance_slider, 22, LV_PART_MAIN);
        lv_obj_set_style_pad_right(glance_slider, 22, LV_PART_MAIN);
        // The filled part stays invisible: on the real thing the track does not fill in behind
        // the knob, the knob simply travels along it.
        lv_obj_set_style_bg_opa(glance_slider, LV_OPA_TRANSP, LV_PART_INDICATOR);
        lv_obj_set_style_bg_color(glance_slider, lv_color_hex(0xf2f2f7), LV_PART_KNOB);
        lv_obj_set_style_radius(glance_slider, LV_RADIUS_CIRCLE, LV_PART_KNOB);
        // ⚠️ NOT pad_all 15. An LVGL slider knob is sized from the TRACK's height plus its own
        // padding, so 15 on a 44px track gave a 74px knob - taller than the track it sits in,
        // hanging off the left edge and covering the notification above it. Caught by rendering
        // the screen on the PC (C:\tdsim); it is invisible in a build log.
        lv_obj_set_style_pad_all(glance_slider, -4, LV_PART_KNOB);

        glance_slide_label = lv_label_create(lockglance_screen);
        lv_label_set_text(glance_slide_label, "slide to unlock");
        lv_obj_set_style_text_color(glance_slide_label, lv_color_hex(0x8e8e93), LV_PART_MAIN);
        lv_obj_align(glance_slide_label, LV_ALIGN_BOTTOM_MID, 14, -20);

        lv_obj_add_event_cb(
            glance_slider,
            [](lv_event_t *e) {
                lv_event_code_t code = lv_event_get_code(e);
                lv_obj_t *sl = (lv_obj_t *)lv_event_get_target(e);
                if (code == LV_EVENT_VALUE_CHANGED) {
                    // Fade the caption out as the knob covers it, like the original did.
                    if (THIS->glance_slide_label) {
                        int v = lv_slider_get_value(sl);
                        lv_opa_t op = (v > 60) ? LV_OPA_TRANSP : (lv_opa_t)(LV_OPA_COVER - v * 3);
                        lv_obj_set_style_text_opa(THIS->glance_slide_label, op, LV_PART_MAIN);
                    }
                    lv_display_trigger_activity(NULL); // dragging counts as being awake
                } else if (code == LV_EVENT_RELEASED) {
                    if (lv_slider_get_value(sl) >= 92) {
                        // Deferred: this handler is running on the slider, and what happens
                        // next replaces the screen the slider lives on.
                        lv_async_call([](void *) { THIS->lockGlanceUnlocked(); }, nullptr);
                    } else {
                        lv_slider_set_value(sl, 0, LV_ANIM_ON); // springs back
                        if (THIS->glance_slide_label)
                            lv_obj_set_style_text_opa(THIS->glance_slide_label, LV_OPA_COVER, LV_PART_MAIN);
                    }
                }
            },
            LV_EVENT_ALL, NULL);
    }

    lv_slider_set_value(glance_slider, 0, LV_ANIM_OFF);
    lv_obj_set_style_text_opa(glance_slide_label, LV_OPA_COVER, LV_PART_MAIN);
    refreshLockGlance(true); // first draw: build the slot
    lv_screen_load_anim(lockglance_screen, LV_SCR_LOAD_ANIM_NONE, 0, 0, false);
}

// One notification, as a row in the slot.
void TFTView_320x240::glanceNotifRow(lv_obj_t *parent, const char *who, const char *text, const char *age)
{
    lv_obj_t *row = lv_obj_create(parent);
    lv_obj_remove_style_all(row);
    lv_obj_set_size(row, 300, 38);
    lv_obj_set_style_bg_color(row, lv_color_hex(0x14241a), LV_PART_MAIN); // a green-tinted card:
    lv_obj_set_style_bg_opa(row, LV_OPA_COVER, LV_PART_MAIN);             // unread reads at a glance
    lv_obj_set_style_radius(row, 9, LV_PART_MAIN);
    lv_obj_clear_flag(row, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t *dot = lv_obj_create(row);
    lv_obj_remove_style_all(dot);
    lv_obj_set_size(dot, 7, 7);
    lv_obj_align(dot, LV_ALIGN_TOP_LEFT, 10, 8);
    lv_obj_set_style_radius(dot, LV_RADIUS_CIRCLE, LV_PART_MAIN);
    lv_obj_set_style_bg_color(dot, lv_color_hex(0x30d158), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(dot, LV_OPA_COVER, LV_PART_MAIN);

    lv_obj_t *w = lv_label_create(row);
    lv_label_set_text(w, who);
    lv_obj_set_style_text_color(w, lv_color_hex(0xffffff), LV_PART_MAIN);
    lv_obj_set_style_text_font(w, &ui_font_montserrat_12, LV_PART_MAIN);
    lv_obj_set_width(w, 210);
    lv_obj_set_height(w, 16); // see glanceWidgetCard: LONG_DOT clips to the HEIGHT, and the
    lv_label_set_long_mode(w, LV_LABEL_LONG_DOT); // default height grows instead of clipping
    lv_obj_align(w, LV_ALIGN_TOP_LEFT, 24, 4);

    lv_obj_t *a = lv_label_create(row);
    lv_label_set_text(a, age);
    lv_obj_set_style_text_color(a, lv_color_hex(0x30d158), LV_PART_MAIN);
    lv_obj_set_style_text_font(a, &ui_font_montserrat_12, LV_PART_MAIN);
    lv_obj_align(a, LV_ALIGN_TOP_RIGHT, -10, 4);

    lv_obj_t *t = lv_label_create(row);
    lv_label_set_text(t, text);
    lv_obj_set_style_text_color(t, lv_color_hex(0xc7f5d2), LV_PART_MAIN);
    lv_obj_set_style_text_font(t, &ui_font_montserrat_12, LV_PART_MAIN);
    lv_obj_set_width(t, 266);
    lv_obj_set_height(t, 16);
    lv_label_set_long_mode(t, LV_LABEL_LONG_DOT);
    lv_obj_align(t, LV_ALIGN_TOP_LEFT, 24, 19);
}

// The widget card: whichever of the three is chosen, drawn in one shape.
void TFTView_320x240::glanceWidgetCard(lv_obj_t *parent, const LockWidgetText &w)
{
    lv_obj_t *card = lv_obj_create(parent);
    lv_obj_remove_style_all(card);
    lv_obj_set_size(card, 300, 96);
    lv_obj_set_style_bg_color(card, lv_color_hex(0x121214), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(card, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_set_style_radius(card, 12, LV_PART_MAIN);
    lv_obj_clear_flag(card, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t *big = lv_label_create(card);
    lv_label_set_text(big, w.big);
    lv_obj_set_style_text_color(big, lv_color_hex(0xffffff), LV_PART_MAIN);
    lv_obj_set_style_text_font(big, &ui_font_montserrat_20, LV_PART_MAIN);
    lv_obj_align(big, LV_ALIGN_TOP_LEFT, 14, 8);

    if (w.tag[0]) {
        lv_obj_t *tag = lv_label_create(card);
        lv_label_set_text(tag, w.tag);
        lv_obj_set_style_text_color(tag, lv_color_hex(w.tagColor), LV_PART_MAIN);
        lv_obj_set_style_text_font(tag, &ui_font_montserrat_12, LV_PART_MAIN);
        // Beside the headline rather than at a fixed x: "8 sats" and "Partly cloudy" are very
        // different widths, and a hard-coded column puts one of them on top of the other.
        lv_obj_align_to(tag, big, LV_ALIGN_OUT_RIGHT_BOTTOM, 10, -3);
    }

    if (w.line1[0]) {
        lv_obj_t *l1 = lv_label_create(card);
        lv_label_set_text(l1, w.line1);
        lv_obj_set_style_text_color(l1, lv_color_hex(0x8e8e93), LV_PART_MAIN);
        lv_obj_set_style_text_font(l1, &ui_font_montserrat_12, LV_PART_MAIN);
        lv_obj_set_width(l1, w.right[0] ? 190 : 272);
        // ⚠️ AN EXPLICIT HEIGHT, OR LONG_DOT DOES NOTHING. LVGL clips to the label's height,
        // and the default height is SIZE_CONTENT - so a long line simply grows a second row
        // and lands on top of whatever is underneath. A 31-character place name did exactly
        // that in the PC renderer; the dots only appear once the height is pinned to one line.
        lv_obj_set_height(l1, 16);
        lv_label_set_long_mode(l1, LV_LABEL_LONG_DOT);
        lv_obj_align(l1, LV_ALIGN_TOP_LEFT, 14, 44);
    }
    if (w.right[0]) {
        lv_obj_t *r = lv_label_create(card);
        lv_label_set_text(r, w.right);
        lv_obj_set_style_text_color(r, lv_color_hex(0x8e8e93), LV_PART_MAIN);
        lv_obj_set_style_text_font(r, &ui_font_montserrat_12, LV_PART_MAIN);
        lv_obj_align(r, LV_ALIGN_TOP_RIGHT, -14, 44);
    }
    if (w.line2[0]) {
        lv_obj_t *l2 = lv_label_create(card);
        lv_label_set_text(l2, w.line2);
        lv_obj_set_style_text_color(l2, lv_color_hex(0x6a6a70), LV_PART_MAIN);
        lv_obj_set_style_text_font(l2, &ui_font_montserrat_12, LV_PART_MAIN);
        lv_obj_set_width(l2, 272);
        lv_obj_set_height(l2, 16);
        lv_label_set_long_mode(l2, LV_LABEL_LONG_DOT);
        lv_obj_align(l2, LV_ALIGN_TOP_LEFT, 14, 62);
    }
}

// force = rebuild the slot too. Without it this only refreshes the clock and the battery,
// which is all that needs doing most of the time: tearing down and recreating three cards
// twice a second for a screen that is usually just sitting there is pure allocation churn on a
// device whose internal heap has been measured under 2KB free.
//
// The slot is rebuilt when its CONTENT changes, tracked as a 32-bit hash of the text that
// would be drawn. That is four bytes instead of keeping a copy of every string, and it covers
// both cases at once: a message arriving, and the minute ticking over on the sun widget.
void TFTView_320x240::refreshLockGlance(bool force)
{
    if (!lockglance_screen)
        return;

    char buf[48];
    time_t now;
    time(&now);
    if (VALID_TIME(now)) {
        tm *lt = localtime(&now);
        if (db.config.display.use_12h_clock) {
            strftime(buf, sizeof(buf), "%I:%M %p", lt);
            if (buf[0] == '0')
                memmove(buf, buf + 1, strlen(buf));
        } else {
            strftime(buf, sizeof(buf), "%H:%M", lt);
        }
        lv_label_set_text(glance_clock_label, buf);
        strftime(buf, sizeof(buf), "%a %d %b", lt);
        lv_label_set_text(glance_date_label, buf);
    } else {
        // No satellites yet, so no trustworthy time. Say nothing rather than a confident 00:00.
        lv_label_set_text(glance_clock_label, "T-Deck");
        lv_label_set_text(glance_date_label, "");
    }

    // ---- battery, top right ----
    if (glance_bat_label && glance_bat_fill) {
        if (launcherBatPct < 0) {
            lv_label_set_text(glance_bat_label, "--");
            lv_obj_set_style_text_color(glance_bat_label, lv_color_hex(0x8e8e93), LV_PART_MAIN);
            lv_obj_set_style_bg_opa(glance_bat_fill, LV_OPA_TRANSP, LV_PART_MAIN);
        } else {
            snprintf(buf, sizeof(buf), "%d%%%s", launcherBatPct, launcherBatPlugged ? "+" : "");
            lv_label_set_text(glance_bat_label, buf);
            uint32_t col = 0xf2f2f7;
            if (launcherBatPlugged)
                col = 0x30d158;
            else if (launcherBatPct <= 15)
                col = 0xff453a;
            lv_obj_set_style_text_color(glance_bat_label, lv_color_hex(col), LV_PART_MAIN);
            // The cell is 24 wide with a 1px border, so 20px of usable inside. Never below 2,
            // or a nearly-flat battery looks like a rendering fault instead of a warning.
            int w = (launcherBatPct * 20) / 100;
            lv_obj_set_width(glance_bat_fill, w < 2 ? 2 : w);
            lv_obj_set_style_bg_color(glance_bat_fill, lv_color_hex(col), LV_PART_MAIN);
            lv_obj_set_style_bg_opa(glance_bat_fill, LV_OPA_COVER, LV_PART_MAIN);
        }
    }

    // ---- the Notifications button's own label ----
    const int unread = notif_count();
    if (glance_notif_label) {
        if (unread == 0)
            snprintf(buf, sizeof(buf), "Notifications");
        else if (unread == 1)
            snprintf(buf, sizeof(buf), "1 msg");
        else
            snprintf(buf, sizeof(buf), "%d msgs", unread);
        lv_label_set_text(glance_notif_label, buf);
        lv_obj_set_style_text_color(glance_notif_label, lv_color_hex(unread ? 0x30d158 : 0x8e8e93), LV_PART_MAIN);
        lv_obj_set_style_bg_color(glance_notif_btn, lv_color_hex(unread ? 0x14401f : 0x1c1c1e), LV_PART_MAIN);
        lv_obj_set_style_border_color(glance_notif_btn, lv_color_hex(unread ? 0x30d158 : 0x3a3a3c), LV_PART_MAIN);
    }

    // ---- the slot: unread messages win it outright, exactly as Jake asked ----
    const int widget = unread ? 0 : tdeck_lock_widget();
    LockWidgetText w{};
    const bool haveWidget =
        widget && lockwidget_fill(widget, db.config.display.units == meshtastic_Config_DisplayConfig_DisplayUnits_METRIC,
                                  db.config.display.use_12h_clock, &w);

    // FNV-1a over what would be drawn. Cheap, and it catches every change that matters.
    uint32_t h = 2166136261u;
    auto mix = [&h](const char *p) {
        for (; p && *p; p++) {
            h ^= (uint8_t)*p;
            h *= 16777619u;
        }
        h ^= 0x5c;
        h *= 16777619u;
    };
    h ^= (uint32_t)unread;
    h *= 16777619u;
    if (haveWidget) {
        mix(w.big);
        mix(w.tag);
        mix(w.line1);
        mix(w.line2);
        mix(w.right);
    } else if (unread) {
        char who[24], text[56];
        uint32_t age = 0;
        for (int i = 0; i < 2 && notif_peek(i, who, sizeof(who), text, sizeof(text), &age); i++) {
            mix(who);
            mix(text);
        }
    }
    if (!force && h == glanceSlotHash)
        return;
    glanceSlotHash = h;

    lv_obj_clean(glance_list);

    if (unread) {
        // Two rows, not three: the slot is 96px and a row is 38 plus 4 of padding, so a third
        // would be cut in half by the slider. "and N more" says the rest are there.
        char who[24], text[56];
        uint32_t age = 0;
        int shown = 0;
        for (int i = 0; i < 2 && notif_peek(i, who, sizeof(who), text, sizeof(text), &age); i++) {
            char ageBuf[16];
            if (age < 60)
                snprintf(ageBuf, sizeof(ageBuf), "now");
            else if (age < 3600)
                snprintf(ageBuf, sizeof(ageBuf), "%um", (unsigned)(age / 60));
            else
                snprintf(ageBuf, sizeof(ageBuf), "%uh", (unsigned)(age / 3600));
            glanceNotifRow(glance_list, who, text, ageBuf);
            shown++;
        }
        if (unread > shown) {
            lv_obj_t *more = lv_label_create(glance_list);
            char m[32];
            snprintf(m, sizeof(m), "and %d more", unread - shown);
            lv_label_set_text(more, m);
            lv_obj_set_style_text_color(more, lv_color_hex(0x8e8e93), LV_PART_MAIN);
            lv_obj_set_style_text_font(more, &ui_font_montserrat_12, LV_PART_MAIN);
        }
    } else if (haveWidget) {
        glanceWidgetCard(glance_list, w);
    }
}

// The slider made it to the end.
void TFTView_320x240::lockGlanceUnlocked(void)
{
    // Leaving: stop keeping it lit, and put the drifted content back where it belongs.
    stayOnSinceMs = 0;
    stayOnBoostUntil = 0;
    tdeck_dim_floor = 0;
    // ⛔ CLEARING THE FLOOR IS NOT RESTORING THE BRIGHTNESS. The floor is only the level the
    // fade may stop at; the panel is already down at it, and clearing it just permits going
    // lower. Jake: "I had the dim set to 5 percent, slid to unlock, and the whole TDeck
    // remained at 5 percent brightness." Put the user's own setting back explicitly.
    tdeck_hold_dark = false;
    setBrightness(db.uiConfig.screen_brightness);
    for (lv_obj_t *o : {glance_clock_label, glance_date_label, glance_list}) {
        if (!o)
            continue;
        lv_obj_set_style_translate_x(o, 0, LV_PART_MAIN);
        lv_obj_set_style_translate_y(o, 0, LV_PART_MAIN);
    }

    // The PIN grace period. Having just put it in your pocket and taken it straight back
    // out, typing the code again is pure friction; an hour later it is the whole point.
    // 0 seconds (the default) means always ask, so nothing changes unless it is turned on.
    const uint32_t graceMs = tdeck_lock_grace_secs() * 1000UL;
    const bool withinGrace = graceMs > 0 && lockedAtMs != 0 && (lv_tick_get() - lockedAtMs) < graceMs;

    if (effectiveLockPin() != 0 && !withinGrace) {
        lockState = LOCK_ENTRY;
        showLockPad(false);
        return;
    }
    // Straight in. The wake path already cleared the input gate and the forced-dark flag,
    // so there is nothing left to undo except the grace clock itself.
    // Put the general Screen Timeout back: the lock screen borrowed it while it was being kept
    // lit (see lockDevice), and it governs the unlocked device again from here.
    if (stayOnSavedTimeout) {
        displaydriver->setScreenTimeout((uint16_t)(stayOnSavedTimeout - 1));
        stayOnSavedTimeout = 0;
    }
    lockState = LOCK_NONE;
    lockedAtMs = 0;
    lv_display_trigger_activity(NULL);
    restoreAfterUnlock(); // back to whatever was open when it went to sleep
}

void TFTView_320x240::showLockPad(bool setMode)
{
    rememberScreenBeforeLock(); // whoever got us here, this is where the app disappears
    lockSetMode = setMode;
    lockLen = 0;
    lockDigits[0] = 0;

    if (!lockpad_screen) {
        lockpad_screen = lv_obj_create(NULL);
        lv_obj_set_style_bg_color(lockpad_screen, lv_color_hex(0x000000), LV_PART_MAIN);
        lv_obj_clear_flag(lockpad_screen, LV_OBJ_FLAG_SCROLLABLE);

        lock_title_label = lv_label_create(lockpad_screen);
        lv_obj_set_style_text_color(lock_title_label, lv_color_hex(0x8e8e93), LV_PART_MAIN);
        lv_obj_align(lock_title_label, LV_ALIGN_TOP_MID, 0, 6);

        // Unread-message count in the pad's top-left corner (same green "N msgs" as the launcher
        // top bar) — so a glance at the locked device tells you if anything came in.
        lockpad_unread_label = lv_label_create(lockpad_screen);
        lv_obj_set_style_text_color(lockpad_unread_label, lv_color_hex(0x30d158), LV_PART_MAIN);
        lv_obj_set_style_text_font(lockpad_unread_label, &ui_font_montserrat_12, LV_PART_MAIN);
        lv_obj_align(lockpad_unread_label, LV_ALIGN_TOP_LEFT, 8, 6);
        lv_label_set_text(lockpad_unread_label, "");

        lock_digits_label = lv_label_create(lockpad_screen);
        lv_obj_set_style_text_color(lock_digits_label, lv_color_hex(0x30d158), LV_PART_MAIN);
        lv_obj_set_style_text_font(lock_digits_label, &ui_font_montserrat_20, LV_PART_MAIN);
        lv_obj_set_style_text_letter_space(lock_digits_label, 4, LV_PART_MAIN);
        lv_obj_align(lock_digits_label, LV_ALIGN_TOP_MID, 0, 24);

        // plain "<" / "OK" instead of symbol glyphs — the custom 20pt font's symbol
        // coverage is unverified, and a blank Enter key on a lock screen is a disaster
        static const char *const pinmap[] = {"1", "2", "3", "\n", "4", "5", "6", "\n", "7", "8", "9", "\n",
                                             "<", "0", "OK", ""};
        lv_obj_t *pad = lv_buttonmatrix_create(lockpad_screen);
        lv_buttonmatrix_set_map(pad, pinmap);
        // dark theme + big touch targets (fills the width, ~2/3 of the height)
        lv_obj_set_size(pad, 312, 178);
        lv_obj_align(pad, LV_ALIGN_BOTTOM_MID, 0, -4);
        lv_obj_set_style_bg_color(pad, lv_color_hex(0x000000), LV_PART_MAIN);
        lv_obj_set_style_border_width(pad, 0, LV_PART_MAIN);
        lv_obj_set_style_pad_all(pad, 4, LV_PART_MAIN);
        lv_obj_set_style_pad_row(pad, 6, LV_PART_MAIN);
        lv_obj_set_style_pad_column(pad, 6, LV_PART_MAIN);
        lv_obj_set_style_bg_color(pad, lv_color_hex(0x1c1c1e), LV_PART_ITEMS);
        lv_obj_set_style_text_color(pad, lv_color_hex(0xffffff), LV_PART_ITEMS);
        lv_obj_set_style_text_font(pad, &ui_font_montserrat_20, LV_PART_ITEMS);
        lv_obj_set_style_radius(pad, 12, LV_PART_ITEMS);
        lv_obj_set_style_shadow_width(pad, 0, LV_PART_ITEMS);
        lv_obj_set_style_bg_color(pad, lv_color_hex(0x3a3a3c), LV_PART_ITEMS | LV_STATE_PRESSED);
        lv_obj_add_event_cb(pad, lockpad_event, LV_EVENT_VALUE_CHANGED, NULL);
    }

    lv_label_set_text(lock_title_label, setMode ? "Set a new PIN, then OK" : "Enter PIN");
    updateLockDisplay();
    updateUnreadMessages(); // pad may have just been created — pull in any count that already accrued
    lv_screen_load_anim(lockpad_screen, LV_SCR_LOAD_ANIM_NONE, 0, 0, false);
}

// Alt+C shortcut from the lock pad: run the touch-screen calibration (same routine as the Settings
// button), then re-show the lock pad. This only bypasses the PIN to *reach* calibration — it does
// NOT unlock the device; the user still enters their PIN afterwards (now with a working touch).
void TFTView_320x240::startCalibrationFromLock(void)
{
    uint16_t *parameters = (uint16_t *)db.uiConfig.calibration_data.bytes;
    memset(parameters, 0, 16);                       // clear existing data so calibrate() runs the
    displaydriver->calibrate(parameters);            // interactive "tap the marker" routine (blocking)
    db.uiConfig.calibration_data.size = 16;
    controller->storeUIConfig(db.uiConfig);          // persist the fresh calibration across reboots

    // Back to the PIN pad (still locked). calibrate() drew straight to the panel BEHIND LVGL's
    // back — and since lockpad_screen is already the active screen, showLockPad()'s screen-load is
    // a no-op and LVGL sees nothing to repaint (the pad only reappeared on the next touch). So
    // explicitly invalidate everything and repaint NOW for a clean, instant handoff.
    lockState = LOCK_ENTRY;
    lockLen = 0;
    lockDigits[0] = 0;
    tdeck_hold_dark = false;
    tdeck_input_gated = false;
    showLockPad(false);
    lv_obj_invalidate(lockpad_screen); // full-screen damage: repaint over the calibration leftovers
    lv_refr_now(NULL);                 // ...and flush it to the panel immediately
}

void TFTView_320x240::lockpad_event(lv_event_t *e)
{
    lv_obj_t *pad = (lv_obj_t *)lv_event_get_target(e);
    uint32_t id = lv_buttonmatrix_get_selected_button(pad);
    const char *key = lv_buttonmatrix_get_button_text(pad, id);
    if (!key)
        return;

    if (strcmp(key, "OK") == 0) {
        THIS->submitLockPad();
    } else if (strcmp(key, "<") == 0) {
        if (THIS->lockLen > 0)
            THIS->lockDigits[--THIS->lockLen] = 0;
        THIS->updateLockDisplay();
    } else if (key[0] >= '0' && key[0] <= '9') {
        if (THIS->lockLen < 8) {
            THIS->lockDigits[THIS->lockLen++] = key[0];
            THIS->lockDigits[THIS->lockLen] = 0;
        }
        THIS->updateLockDisplay();
    }
}

void TFTView_320x240::submitLockPad(void)
{
    uint32_t entered = (uint32_t)atol(lockDigits);

    if (lockSetMode) { // choosing a new PIN from Settings
        if (lockLen < 4) {
            lv_label_set_text(lock_title_label, "Use at least 4 digits");
            lockLen = 0;
            lockDigits[0] = 0;
            updateLockDisplay();
            return;
        }
        db.uiConfig.pin_code = entered;
        controller->storeUIConfig(db.uiConfig); // persist across reboots
        lockState = LOCK_NONE;
        lockedAtMs = 0; // unlocked for real: the next lock starts a fresh grace window
        // ⛔ AND DROP THE REMEMBERED SCREEN. "First recorder wins" is only correct if every
        // cycle starts empty, and this unlock path does NOT go through restoreAfterUnlock()
        // - so without this the pointer survives into the next sleep, wins against the
        // screen actually being covered, and unlocking sends you to wherever you were two
        // cycles ago. THAT is the intermittency: it depended on which way you last woke up.
        preLockScreen = nullptr;
        openSettings(); // back to Settings; PIN saved
        return;
    }

    // Unlocking (require at least one digit so a blank OK can't slip through)
    if (lockLen > 0 && entered == effectiveLockPin()) {
    // Put the general Screen Timeout back: the lock screen borrowed it while it was being kept
    // lit (see lockDevice), and it governs the unlocked device again from here.
    if (stayOnSavedTimeout) {
        displaydriver->setScreenTimeout((uint16_t)(stayOnSavedTimeout - 1));
        stayOnSavedTimeout = 0;
    }
        lockState = LOCK_NONE;
        lockedAtMs = 0; // unlocked for real: the next lock starts a fresh grace window
        tdeck_hold_dark = false;
        tdeck_input_gated = false;
        // Same restore as the slide path: the PIN pad can also be reached from a dimmed glance,
        // and leaving through it must not strand the device at the lock brightness.
        tdeck_dim_floor = 0;
        setBrightness(db.uiConfig.screen_brightness);
        lv_display_trigger_activity(NULL);
        restoreAfterUnlock(); // back to whatever was open when it went to sleep
    } else {
        lockLen = 0;
        lockDigits[0] = 0;
        lv_label_set_text(lock_title_label, "Wrong PIN — try again");
        updateLockDisplay();
    }
}

/**
 * @brief Initialize all screens and apply customizations
 *
 */
void TFTView_320x240::init_screens(void)
{
    ILOG_DEBUG("init screens...");
    state = MeshtasticView::eInitScreens;
    ui_init();
    apply_hotfix();

    activeMsgContainer = objects.messages_container;
    // setup the two channel label panels with arrays that allow indexing
    channel = {objects.channel_label0, objects.channel_label1, objects.channel_label2, objects.channel_label3,
               objects.channel_label4, objects.channel_label5, objects.channel_label6, objects.channel_label7};
    ch_label = {objects.settings_channel0_label, objects.settings_channel1_label, objects.settings_channel2_label,
                objects.settings_channel3_label, objects.settings_channel4_label, objects.settings_channel5_label,
                objects.settings_channel6_label, objects.settings_channel7_label};

    channelGroup = {nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr};
    ui_set_active(objects.home_button, objects.home_panel, objects.top_panel);
    ui_events_init();

    // build our custom launcher and boot into it (tiles open the MUI screens)
    createLauncher();
    lv_screen_load_anim(launcher_screen, LV_SCR_LOAD_ANIM_NONE, 300, 0, false);

    // re-configuration based on capabilities
    if (!displaydriver->hasLight())
        lv_obj_add_flag(objects.basic_settings_brightness_button, LV_OBJ_FLAG_HIDDEN);

#ifndef CUSTOM_TOUCH_DRIVER
    if (!displaydriver->hasTouch())
#endif
        lv_obj_add_flag(objects.basic_settings_calibration_button, LV_OBJ_FLAG_HIDDEN);

#if LV_USE_LIBINPUT
    lv_obj_clear_flag(objects.basic_settings_input_button, LV_OBJ_FLAG_HIDDEN);
#endif

#if defined(USE_I2S_BUZZER) || defined(USE_PIN_BUZZER)
    lv_obj_clear_flag(objects.basic_settings_alert_button, LV_OBJ_FLAG_HIDDEN);
    db.uiConfig.ring_tone_id = 0;
#else
    lv_obj_add_flag(objects.basic_settings_alert_button, LV_OBJ_FLAG_HIDDEN);
#endif

#ifndef USE_ROUTER_ROLE
    lv_dropdown_set_options(objects.settings_device_role_dropdown,
                            _("Client\nClient Mute\nTracker\nSensor\nTAK\nClient Hidden\nLost & Found\nTAK Tracker"));
#endif

#ifdef HAS_SDCARD
    lv_obj_clear_flag(objects.basic_settings_backup_restore_button, LV_OBJ_FLAG_HIDDEN);
#endif

    if (controller->isStandalone()) {
        lv_obj_add_flag(objects.progmode_button, LV_OBJ_FLAG_HIDDEN);
    }

    // signal scanner scale
#if defined(USE_SX127x)
    lv_label_set_text(objects.signal_scanner_rssi_scale_label, "-50\n-60\n-70\n-80\n-90\n-100\n-110\n-120\n-130\n-140\n-150");
    lv_slider_set_range(objects.rssi_slider, -150, -50);
    lv_label_set_text(objects.signal_scanner_snr_scale_label,
                      "14.0\n12.0\n10.0\n8.0\n6.0\n4.0\n2.0\n0.0\n-2.0\n-4.0\n-8.0\n-10.0\n-12.0\n-14.0\n-16.0");
    lv_obj_set_style_text_line_space(objects.signal_scanner_snr_scale_label, -2,
                                     ((lv_style_selector_t)LV_PART_MAIN | (lv_style_selector_t)LV_STATE_DEFAULT));
    lv_slider_set_range(objects.snr_slider, -17, 15);
#else
    lv_label_set_text(objects.signal_scanner_rssi_scale_label, "-20\n-30\n-40\n-50\n-60\n-70\n-80\n-90\n-100\n-110\n-120");
    lv_slider_set_range(objects.rssi_slider, -125, -25);
    lv_label_set_text(objects.signal_scanner_snr_scale_label,
                      "8.0\n6.0\n4.0\n2.0\n0.0\n-2.0\n-4.0\n-8.0\n-10.0\n-12.0\n-14.0\n-16.0\n-18.0");
    lv_obj_set_style_text_line_space(objects.signal_scanner_snr_scale_label, -2,
                                     ((lv_style_selector_t)LV_PART_MAIN | (lv_style_selector_t)LV_STATE_DEFAULT));
    lv_slider_set_range(objects.snr_slider, -20, 9);
#endif

    setInputButtonLabel();
    lv_group_focus_obj(objects.home_button);

    // remember position of top node panel button for group linked list
    lv_ll_t *lv_group_ll = &lv_group_get_default()->obj_ll;
    for (lv_obj_t **obj_i = (lv_obj_t **)_lv_ll_get_head(lv_group_ll); obj_i != NULL;
         obj_i = (lv_obj_t **)_lv_ll_get_next(lv_group_ll, obj_i)) {
        if (*obj_i == objects.node_button) {
            topNodeLL = obj_i;
            break;
        }
    }

    // user data
    objects.home_time_button->user_data = (void *)0;
    objects.home_wlan_button->user_data = (void *)0;
    objects.home_memory_button->user_data = (void *)0;

    updateFreeMem();

    screensInitialised = true;
    state = MeshtasticView::eInitDone;
    ILOG_DEBUG("TFTView_320x240 init done.");
}

/**
 * @brief set active button, panel and top panel
 *
 * @param b button to set active
 * @param p main panel to set active
 * @param tp top panel to set active
 */
void TFTView_320x240::ui_set_active(lv_obj_t *b, lv_obj_t *p, lv_obj_t *tp)
{
    if (activeButton) {
        lv_obj_set_style_border_width(activeButton, 0,
                                      ((lv_style_selector_t)LV_PART_MAIN | (lv_style_selector_t)LV_STATE_DEFAULT));
        if (Themes::get() == Themes::eDark)
            lv_obj_set_style_bg_img_recolor_opa(activeButton, 0,
                                                ((lv_style_selector_t)LV_PART_MAIN | (lv_style_selector_t)LV_STATE_DEFAULT));
        lv_obj_set_style_bg_img_recolor(activeButton, colorGray,
                                        ((lv_style_selector_t)LV_PART_MAIN | (lv_style_selector_t)LV_STATE_DEFAULT));
    }
    lv_obj_set_style_border_width(b, 3, ((lv_style_selector_t)LV_PART_MAIN | (lv_style_selector_t)LV_STATE_DEFAULT));
    lv_obj_set_style_bg_img_recolor(b, colorMesh, ((lv_style_selector_t)LV_PART_MAIN | (lv_style_selector_t)LV_STATE_DEFAULT));
    lv_obj_set_style_bg_img_recolor_opa(b, 255, ((lv_style_selector_t)LV_PART_MAIN | (lv_style_selector_t)LV_STATE_DEFAULT));

    if (activePanel) {
        lv_obj_add_flag(activePanel, LV_OBJ_FLAG_HIDDEN);
        if (activePanel == objects.messages_panel) {
            lv_obj_remove_state(objects.message_input_area, LV_STATE_FOCUSED);
            resetKeyboardSlide();
            uint32_t channelOrNode = (unsigned long)activeMsgContainer->user_data;
            // remove empty messageContainer if we are leaving messages panel
            if (channelOrNode >= c_max_channels) {
                if (activeMsgContainer->spec_attr->child_cnt == 0) {
                    eraseChat(channelOrNode);
                    updateActiveChats();
                    activeMsgContainer = objects.messages_container;
                }
            }
            // ⚠️ ONLY the conversation that was actually open. This used to be
            // "unreadMessages = 0", carrying upstream's own "TODO: not all messages may be
            // actually read" - and that TODO is exactly the bug Jake hit: two messages in two
            // threads, open one, and the count for the other vanished with it.
            // channelOrNode is a channel index below c_max_channels, a node number above it.
            const bool wasChannel = (channelOrNode < c_max_channels);
            unread_clear(wasChannel ? unreadKeyForChannel((uint8_t)channelOrNode) : channelOrNode);
            unreadMessages = unread_total();
            // ...and only this conversation's notifications, for the same reason.
            notif_clear_one(channelOrNode, (uint8_t)channelOrNode, wasChannel);
            updateUnreadMessages();
        } else if (activePanel == objects.node_options_panel) {
            // we're moving away from node options panel, so save latest settings
            storeNodeOptions();
        }
    }

    lv_obj_clear_flag(p, LV_OBJ_FLAG_HIDDEN);

    if (tp) {
        if (activeTopPanel) {
            lv_obj_add_flag(activeTopPanel, LV_OBJ_FLAG_HIDDEN);
        }
        lv_obj_clear_flag(tp, LV_OBJ_FLAG_HIDDEN);
        activeTopPanel = tp;
    }

    activeButton = b;
    activePanel = p;
    if (activePanel == objects.messages_panel) {
        lv_group_focus_obj(objects.message_input_area);
    } else if (inputdriver->hasKeyboardDevice() || inputdriver->hasEncoderDevice()) {
        setGroupFocus(activePanel);
    }

    lv_obj_add_flag(objects.keyboard, LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_flag(objects.msg_popup_panel, LV_OBJ_FLAG_HIDDEN);
}

void TFTView_320x240::enterProgrammingMode(void)
{
    if (state == eEnterProgrammingMode && !db.config.bluetooth.enabled) {
        ILOG_INFO("rebooting into programming mode");
        lv_label_set_text(objects.meshtastic_url, _("Rebooting ..."));

        if (ownNode) {
            meshtastic_Config_NetworkConfig &network = THIS->db.config.network;
            if (network.wifi_enabled) {
                network.wifi_enabled = false;
                THIS->controller->sendConfig(meshtastic_Config_NetworkConfig{network});
            }
            meshtastic_Config_BluetoothConfig &bluetooth = THIS->db.config.bluetooth;
            bluetooth.mode = meshtastic_Config_BluetoothConfig_PairingMode_FIXED_PIN;
            bluetooth.fixed_pin = random(100000, 999999);
            bluetooth.enabled = true;
            THIS->controller->sendConfig(meshtastic_Config_BluetoothConfig{bluetooth}, ownNode);
            state = MeshtasticView::eWaitingForReboot;
        }
    } else {
        state = MeshtasticView::eProgrammingMode;

        // keep this screen lit and touchable: no idle-dim, no gate, no lock — otherwise the
        // screen goes dark, touch is swallowed, and the exit button becomes unreachable.
        tdeck_prog_mode = true;
        tdeck_input_gated = false;
        tdeck_hold_dark = false;

        // hide the "T-UI" boot title; present a clear programming-mode screen instead
        if (splash_title)
            lv_obj_add_flag(splash_title, LV_OBJ_FLAG_HIDDEN);

        // title at the top
        lv_obj_clear_flag(objects.meshtastic_url, LV_OBJ_FLAG_HIDDEN);
        lv_label_set_text(objects.meshtastic_url, _(">> Programming mode <<"));
        lv_obj_set_style_text_color(objects.meshtastic_url, lv_color_hex(0xffffff), LV_PART_MAIN);
        lv_obj_set_style_text_font(objects.meshtastic_url, &ui_font_montserrat_14, LV_PART_MAIN);
        lv_obj_align(objects.meshtastic_url, LV_ALIGN_TOP_MID, 0, 28);

        // pairing PIN below the (centered) bluetooth icon
        lv_label_set_text_fmt(objects.firmware_label, "PIN %06d", db.config.bluetooth.fixed_pin);
        lv_obj_set_style_text_font(objects.firmware_label, &ui_font_montserrat_20, LV_PART_MAIN | LV_STATE_DEFAULT);
        lv_obj_set_style_text_color(objects.firmware_label, lv_color_hex(0xffffff), LV_PART_MAIN);
        lv_obj_align(objects.firmware_label, LV_ALIGN_CENTER, 0, 62);

        // exit hint at the bottom (created once, reused on re-entry)
        static lv_obj_t *progHint = nullptr;
        if (!progHint) {
            progHint = lv_label_create(objects.boot_screen);
            lv_obj_set_style_text_color(progHint, lv_color_hex(0x8e8e93), LV_PART_MAIN);
            lv_obj_set_style_text_font(progHint, &ui_font_montserrat_14, LV_PART_MAIN);
        }
        lv_obj_clear_flag(progHint, LV_OBJ_FLAG_HIDDEN);
        lv_obj_set_style_text_align(progHint, LV_TEXT_ALIGN_CENTER, LV_PART_MAIN);
        lv_label_set_text(progHint, "Press any key to exit\n(or tap the Bluetooth icon)");
        lv_obj_align(progHint, LV_ALIGN_BOTTOM_MID, 0, -12);

        lv_obj_add_flag(objects.boot_logo, LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_flag(objects.boot_logo_button, LV_OBJ_FLAG_HIDDEN);
        lv_obj_remove_flag(objects.bluetooth_button, LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_event_cb(objects.bluetooth_button, ui_event_BluetoothButton, LV_EVENT_CLICKED, NULL);
        lv_obj_add_event_cb(objects.bluetooth_button, ui_event_BluetoothButton, LV_EVENT_LONG_PRESSED, NULL);

        // Touch-independent escapes: ANY keyboard key (tdeck_prog_key_exit, set by the keyboard
        // driver) OR a trackball double-click (tb_home_request) exits programming mode. The
        // launcher's own poll timer doesn't run on this screen, so add one here. Created once;
        // it only acts while tdeck_prog_mode is set, so it can't disturb normal use.
        // 250ms rather than 60: this lives for the rest of the session to watch a flag that is
        // false except during programming mode, and a quarter-second before the screen reacts to
        // a key press there is not something anyone can feel.
        static bool progExitTimerMade = false;
        if (!progExitTimerMade) {
            progExitTimerMade = true;
            lv_timer_create(
                [](lv_timer_t *) {
                    if (!tdeck_prog_mode)
                        return;
                    bool key = tdeck_prog_key_exit;
                    bool dbl = false;
#if defined(INPUTDRIVER_ENCODER_TYPE)
                    dbl = tb_home_request;
                    if (dbl)
                        tb_home_request = false;
#endif
                    if (key || dbl) {
                        tdeck_prog_key_exit = false;
                        THIS->exitProgrammingMode();
                    }
                },
                250, NULL);
        }
        ILOG_INFO("### MUI programming mode entered (nodeId=!%08x) ###", ownNode);
    }
}

/**
 * @brief fix quirks in the generated ui
 *
 */
void TFTView_320x240::apply_hotfix(void)
{
    // adapt screens to custom display resolution
    uint32_t h = lv_display_get_horizontal_resolution(displaydriver->getDisplay());
    uint32_t v = lv_display_get_vertical_resolution(displaydriver->getDisplay());

    // resize buttons on larger display (assuming 480x480)
    if (h > 320 && v > 320) {
        lv_obj_t *button[] = {objects.home_button,     objects.nodes_button, objects.groups_button,
                              objects.messages_button, objects.map_button,   objects.settings_button};
        for (int i = 0; i < 6; i++) {
            lv_obj_set_size(button[i], 72, 72);
        }
    }

    // On wide displays the button bar stops growing at its max width while the generated panels still start at 12%,
    // leaving a black stripe in between. Move every 12%-anchored panel onto the bar and grow it back to its right edge.
    if (h > 480) {
        int32_t generatedX = (int32_t)(h * 12) / 100;
        int32_t barWidth = LV_CLAMP(lv_obj_get_style_min_width(objects.button_panel, LV_PART_MAIN), generatedX,
                                    lv_obj_get_style_max_width(objects.button_panel, LV_PART_MAIN));
        uint32_t childCount = lv_obj_get_child_count(objects.main_screen);
        for (uint32_t i = 0; i < childCount; i++) {
            lv_obj_t *panel = lv_obj_get_child(objects.main_screen, i);
            int32_t x = lv_obj_get_style_x(panel, LV_PART_MAIN);
            if (!LV_COORD_IS_PCT(x) || LV_COORD_GET_PCT(x) != 12)
                continue;
            int32_t w = lv_obj_get_style_width(panel, LV_PART_MAIN);
            if (LV_COORD_IS_PCT(w))
                w = (int32_t)(h * LV_COORD_GET_PCT(w)) / 100;
            lv_obj_set_x(panel, barWidth);
            lv_obj_set_width(panel, generatedX + w - barWidth);
        }
    }

    // fix size for 480 pixel height displays
    if (v >= 480) {
        // keyboard size limit
        lv_obj_set_size(objects.keyboard, LV_PCT(100), LV_PCT(45));

        // resize channel buttons
        buttonSize = 40;
        lv_obj_set_height(objects.channel_button0, buttonSize);
        lv_obj_set_height(objects.channel_button1, buttonSize);
        lv_obj_set_height(objects.channel_button2, buttonSize);
        lv_obj_set_height(objects.channel_button3, buttonSize);
        lv_obj_set_height(objects.channel_button4, buttonSize);
        lv_obj_set_height(objects.channel_button5, buttonSize);
        lv_obj_set_height(objects.channel_button6, buttonSize);
        lv_obj_set_height(objects.channel_button7, buttonSize);

        lv_obj_set_height(objects.chats_button, buttonSize);
    } else {
        // chat button size
        buttonSize = 36;
    }
    if (h > 400) {
        lv_obj_set_style_text_font(objects.home_qr_label, &ui_font_montserrat_16,
                                   ((lv_style_selector_t)LV_PART_MAIN | (lv_style_selector_t)LV_STATE_DEFAULT));
    }

    lv_obj_move_foreground(objects.keyboard);
#if LV_USE_GESTURE_RECOGNITION
    // let map gestures started on a node image reach ui_screen_event_cb on the main screen
    lv_obj_add_flag(objects.map_panel, LV_OBJ_FLAG_EVENT_BUBBLE);
    lv_obj_add_flag(objects.raw_map_panel, LV_OBJ_FLAG_EVENT_BUBBLE);
    lv_obj_add_flag(objects.home_location_image, LV_OBJ_FLAG_EVENT_BUBBLE);
#endif
    lv_obj_add_flag(objects.detector_radar_panel, LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_flag(objects.detected_node_button, LV_OBJ_FLAG_HIDDEN);
    lv_label_set_text(objects.detector_start_label, _("Start"));
    lv_obj_clear_flag(objects.detector_start_button_panel, LV_OBJ_FLAG_HIDDEN);

    lv_textarea_set_placeholder_text(objects.message_input_area, _("Enter Text ..."));
    lv_textarea_set_placeholder_text(objects.nodes_filter_name_area, _("!Enter Filter ..."));
    lv_textarea_set_placeholder_text(objects.nodes_hl_name_area, _("Enter Filter ..."));

    auto applyStyle = [](lv_obj_t *tab_buttons) {
        for (int i = 0; i < lv_obj_get_child_count(tab_buttons); i++) {
            if (tab_buttons->spec_attr->children[i]->class_p == &lv_button_class) {
                lv_obj_add_style(tab_buttons->spec_attr->children[i], &style_btn_default, LV_STATE_DEFAULT);
                lv_obj_add_style(tab_buttons->spec_attr->children[i], &style_btn_active, LV_STATE_CHECKED);
                lv_obj_add_style(tab_buttons->spec_attr->children[i], &style_btn_pressed, LV_STATE_PRESSED);
            }
        }
    };

    lv_obj_t *tab_buttons = lv_tabview_get_tab_bar(objects.node_options_tab_view);
    applyStyle(tab_buttons);
    tab_buttons = lv_tabview_get_tab_bar(objects.controller_tab_view);
    applyStyle(tab_buttons);
    tab_buttons = lv_tabview_get_tab_bar(ui_SettingsTabView);
    applyStyle(tab_buttons);

    // add event callback to to apply custom drawing for statistics table
    lv_obj_add_event_cb(objects.statistics_table, ui_event_statistics_table, LV_EVENT_DRAW_TASK_ADDED, NULL);
    lv_obj_add_flag(objects.statistics_table, LV_OBJ_FLAG_SEND_DRAW_TASK_EVENTS);
    // statistics table item size
    int32_t width = 36;
    int32_t rows = 12;
    if (h > 320) {
        width = (h - 48 - 57) / 6;
    }
    if (v > 240) {
        rows = (v - 32) / 18;
    }
    statisticTableRows = rows;
    lv_table_set_row_count(objects.statistics_table, statisticTableRows);
    lv_table_set_column_count(objects.statistics_table, 7);
    lv_table_set_column_width(objects.statistics_table, 0, 57);
    lv_table_set_column_width(objects.statistics_table, 1, width);
    lv_table_set_column_width(objects.statistics_table, 2, width);
    lv_table_set_column_width(objects.statistics_table, 3, width);
    lv_table_set_column_width(objects.statistics_table, 4, width);
    lv_table_set_column_width(objects.statistics_table, 5, width);
    lv_table_set_column_width(objects.statistics_table, 6, width);
    // fill table heading
    lv_table_set_cell_value(objects.statistics_table, 0, 0, _("Name"));
    lv_table_set_cell_value(objects.statistics_table, 0, 1, "Tel");
    lv_table_set_cell_value(objects.statistics_table, 0, 2, "Pos");
    lv_table_set_cell_value(objects.statistics_table, 0, 3, "Inf");
    lv_table_set_cell_value(objects.statistics_table, 0, 4, "Trc");
    lv_table_set_cell_value(objects.statistics_table, 0, 5, "Nbr");
    lv_table_set_cell_value(objects.statistics_table, 0, 6, "All");

    // transform checkbox into radio button
    static lv_style_t style_radio;
    lv_style_init(&style_radio);
    lv_style_set_radius(&style_radio, LV_RADIUS_CIRCLE);

    lv_obj_add_style(objects.settings_backup_checkbox, &style_radio, LV_PART_INDICATOR);
    lv_obj_add_style(objects.settings_restore_checkbox, &style_radio, LV_PART_INDICATOR);

    // set about text
    auto createLabel = [](lv_obj_t *parent, const char *label) {
        lv_obj_t *obj = lv_label_create(parent);
        lv_obj_set_pos(obj, 0, 0);
        lv_obj_set_size(obj, LV_PCT(100), LV_SIZE_CONTENT);
        lv_obj_add_flag(obj, lv_obj_flag_t(LV_OBJ_FLAG_EVENT_BUBBLE | LV_OBJ_FLAG_CHECKABLE | LV_OBJ_FLAG_CLICKABLE));
        lv_obj_remove_flag(obj, lv_obj_flag_t(LV_OBJ_FLAG_PRESS_LOCK | LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_SCROLL_CHAIN_HOR |
                                              LV_OBJ_FLAG_SCROLL_ELASTIC | LV_OBJ_FLAG_SCROLL_MOMENTUM |
                                              LV_OBJ_FLAG_SCROLL_WITH_ARROW | LV_OBJ_FLAG_SNAPPABLE));
        lv_obj_set_scrollbar_mode(obj, LV_SCROLLBAR_MODE_AUTO);
        lv_obj_set_scroll_dir(obj, LV_DIR_VER);
        lv_obj_set_style_text_align(obj, LV_TEXT_ALIGN_CENTER, LV_PART_MAIN | LV_STATE_DEFAULT);
        lv_label_set_text(obj, label);
    };

    char fw[128];
    snprintf(fw, sizeof(fw), ABOUT_FIRMWARE_TEXT, firmware_version);
    createLabel(objects.settings_about_panel, fw);
    createLabel(objects.settings_about_panel, ABOUT_FRAMEWORK_TEXT);
    createLabel(objects.settings_about_panel, ABOUT_ICONS_TEXT);
    createLabel(objects.settings_about_panel, ABOUT_MAP_TEXT);
    createLabel(objects.settings_about_panel, ABOUT_PNGDEC_TEXT);
    createLabel(objects.settings_about_panel, ABOUT_PMTILES_TEXT);
    createLabel(objects.settings_about_panel, ABOUT_LIBDEFLATE_TEXT);
}

void TFTView_320x240::updateTheme(void)
{
    Themes::initStyles();
    Themes::recolorButton(objects.home_lora_button, db.config.lora.tx_enabled);
    Themes::recolorButton(objects.home_bell_button, db.uiConfig.alert_enabled || !db.silent);
    Themes::recolorButton(objects.home_location_button,
                          db.config.position.gps_mode == meshtastic_Config_PositionConfig_GpsMode_ENABLED);
    Themes::recolorButton(objects.home_wlan_button, db.config.network.wifi_enabled);
    Themes::recolorButton(objects.home_mqtt_button, db.module_config.mqtt.enabled);
    Themes::recolorButton(objects.home_sd_card_button, cardDetected);
    Themes::recolorButton(objects.home_memory_button, (bool)objects.home_memory_button->user_data);
    Themes::recolorText(objects.home_lora_label, db.config.lora.tx_enabled);
    Themes::recolorText(objects.home_bell_label, db.uiConfig.alert_enabled || !db.silent);
    Themes::recolorText(objects.home_location_label,
                        db.config.position.gps_mode == meshtastic_Config_PositionConfig_GpsMode_ENABLED);
    Themes::recolorText(objects.home_wlan_label, db.config.network.wifi_enabled);
    Themes::recolorText(objects.home_mqtt_label, db.module_config.mqtt.enabled);
    Themes::recolorText(objects.home_sd_card_label, cardDetected);
    Themes::recolorText(objects.home_memory_label, (bool)objects.home_memory_button->user_data);

    lv_opa_t opa = (Themes::get() == Themes::eDark) ? 0 : 255;
    lv_obj_set_style_bg_img_recolor_opa(objects.home_button, opa,
                                        ((lv_style_selector_t)LV_PART_MAIN | (lv_style_selector_t)LV_STATE_DEFAULT));
    lv_obj_set_style_bg_img_recolor_opa(objects.nodes_button, opa,
                                        ((lv_style_selector_t)LV_PART_MAIN | (lv_style_selector_t)LV_STATE_DEFAULT));
    lv_obj_set_style_bg_img_recolor_opa(objects.groups_button, opa,
                                        ((lv_style_selector_t)LV_PART_MAIN | (lv_style_selector_t)LV_STATE_DEFAULT));
    lv_obj_set_style_bg_img_recolor_opa(objects.messages_button, opa,
                                        ((lv_style_selector_t)LV_PART_MAIN | (lv_style_selector_t)LV_STATE_DEFAULT));
    lv_obj_set_style_bg_img_recolor_opa(objects.map_button, opa,
                                        ((lv_style_selector_t)LV_PART_MAIN | (lv_style_selector_t)LV_STATE_DEFAULT));
    lv_obj_set_style_bg_img_recolor_opa(objects.settings_button, opa,
                                        ((lv_style_selector_t)LV_PART_MAIN | (lv_style_selector_t)LV_STATE_DEFAULT));

    for (int i = 0; i < c_max_channels; i++) {
        if (db.channel[i].role != meshtastic_Channel_Role_DISABLED)
            updateGroupChannel(i);
    }
}

void TFTView_320x240::ui_events_init(void)
{
    // just a test to implement callback via non-static lambda function
    auto ui_event_HomeButton = [](lv_event_t *e) {
        lv_event_code_t event_code = lv_event_get_code(e);
        if (event_code == LV_EVENT_CLICKED && THIS->activeSettings == eNone) {
            TFTView_320x240 &view = *static_cast<TFTView_320x240 *>(e->user_data);
            view.ui_set_active(objects.home_button, objects.home_panel, objects.top_panel);
        } else if (event_code == LV_EVENT_LONG_PRESSED) {
            if (THIS->MeshtasticView::getState() >= THIS->MeshtasticView::eConfigComplete) {
                // force re-sync with node
                THIS->controller->setConfigRequested(true);
                THIS->notifyResync(true);
            }
        }
    };

    // main button events
    lv_obj_add_event_cb(objects.home_button, ui_event_HomeButton, LV_EVENT_ALL, this); // uses lambda above
    lv_obj_add_event_cb(objects.nodes_button, this->ui_event_NodesButton, LV_EVENT_ALL, NULL);
    lv_obj_add_event_cb(objects.groups_button, this->ui_event_GroupsButton, LV_EVENT_ALL, NULL);
    lv_obj_add_event_cb(objects.messages_button, this->ui_event_MessagesButton, LV_EVENT_ALL, NULL);
    lv_obj_add_event_cb(objects.map_button, this->ui_event_MapButton, LV_EVENT_ALL, NULL);
    lv_obj_add_event_cb(objects.settings_button, this->ui_event_SettingsButton, LV_EVENT_ALL, NULL);

    // home buttons
    lv_obj_add_event_cb(objects.home_mail_button, this->ui_event_EnvelopeButton, LV_EVENT_CLICKED, NULL);
    lv_obj_add_event_cb(objects.home_nodes_button, this->ui_event_OnlineNodesButton, LV_EVENT_ALL, NULL);
    lv_obj_add_event_cb(objects.home_time_button, this->ui_event_TimeButton, LV_EVENT_CLICKED, NULL);
    lv_obj_add_event_cb(objects.home_lora_button, this->ui_event_LoRaButton, LV_EVENT_LONG_PRESSED, NULL);
    lv_obj_add_event_cb(objects.home_bell_button, this->ui_event_BellButton, LV_EVENT_ALL, NULL);
    lv_obj_add_event_cb(objects.home_location_button, this->ui_event_LocationButton, LV_EVENT_LONG_PRESSED, NULL);
    lv_obj_add_event_cb(objects.home_wlan_button, this->ui_event_WLANButton, LV_EVENT_LONG_PRESSED, NULL);
    lv_obj_add_event_cb(objects.home_mqtt_button, this->ui_event_MQTTButton, LV_EVENT_ALL, NULL);
    lv_obj_add_event_cb(objects.home_sd_card_button, this->ui_event_SDCardButton, LV_EVENT_CLICKED, NULL);
    lv_obj_add_event_cb(objects.home_memory_button, this->ui_event_MemoryButton, LV_EVENT_CLICKED, NULL);
    lv_obj_add_event_cb(objects.home_qr_button, this->ui_event_QrButton, LV_EVENT_CLICKED, NULL);
    lv_obj_add_event_cb(objects.home_cancel_qr_button, this->ui_event_CancelQrButton, LV_EVENT_CLICKED, NULL);

    // node and channel buttons
    lv_obj_add_event_cb(objects.node_button, ui_event_NodeButton, LV_EVENT_ALL, (void *)ownNode);

    // 8 channel buttons
    lv_obj_add_event_cb(objects.channel_button0, ui_event_ChannelButton, LV_EVENT_ALL, (void *)0);
    lv_obj_add_event_cb(objects.channel_button1, ui_event_ChannelButton, LV_EVENT_ALL, (void *)1);
    lv_obj_add_event_cb(objects.channel_button2, ui_event_ChannelButton, LV_EVENT_ALL, (void *)2);
    lv_obj_add_event_cb(objects.channel_button3, ui_event_ChannelButton, LV_EVENT_ALL, (void *)3);
    lv_obj_add_event_cb(objects.channel_button4, ui_event_ChannelButton, LV_EVENT_ALL, (void *)4);
    lv_obj_add_event_cb(objects.channel_button5, ui_event_ChannelButton, LV_EVENT_ALL, (void *)5);
    lv_obj_add_event_cb(objects.channel_button6, ui_event_ChannelButton, LV_EVENT_ALL, (void *)6);
    lv_obj_add_event_cb(objects.channel_button7, ui_event_ChannelButton, LV_EVENT_ALL, (void *)7);

    // message popup
    lv_obj_add_event_cb(objects.msg_popup_button, this->ui_event_MsgPopupButton, LV_EVENT_CLICKED, NULL);
    lv_obj_add_event_cb(objects.msg_popup_panel, this->ui_event_MsgPopupButton, LV_EVENT_CLICKED, NULL);
    lv_obj_add_event_cb(objects.msg_restore_button, this->ui_event_MsgRestoreButton, LV_EVENT_CLICKED, NULL);
    lv_obj_add_event_cb(objects.msg_restore_panel, this->ui_event_MsgRestoreButton, LV_EVENT_CLICKED, NULL);
    lv_obj_add_event_cb(objects.alert_panel, this->ui_event_AlertButton, LV_EVENT_CLICKED, NULL);

    // keyboard
    lv_obj_add_event_cb(objects.keyboard, ui_event_Keyboard, LV_EVENT_CLICKED, this);
    lv_obj_add_event_cb(objects.keyboard_button_0, ui_event_KeyboardButton, LV_EVENT_CLICKED, (void *)0);
    lv_obj_add_event_cb(objects.keyboard_button_1, ui_event_KeyboardButton, LV_EVENT_CLICKED, (void *)1);
    lv_obj_add_event_cb(objects.keyboard_button_2, ui_event_KeyboardButton, LV_EVENT_CLICKED, (void *)2);
    lv_obj_add_event_cb(objects.keyboard_button_3, ui_event_KeyboardButton, LV_EVENT_CLICKED, (void *)3);
    lv_obj_add_event_cb(objects.keyboard_button_4, ui_event_KeyboardButton, LV_EVENT_CLICKED, (void *)4);
    lv_obj_add_event_cb(objects.keyboard_button_5, ui_event_KeyboardButton, LV_EVENT_CLICKED, (void *)5);
    lv_obj_add_event_cb(objects.keyboard_button_6, ui_event_KeyboardButton, LV_EVENT_CLICKED, (void *)6);
    lv_obj_add_event_cb(objects.keyboard_button_7, ui_event_KeyboardButton, LV_EVENT_CLICKED, (void *)7);
    lv_obj_add_event_cb(objects.keyboard_button_8, ui_event_KeyboardButton, LV_EVENT_CLICKED, (void *)8);
    lv_obj_add_event_cb(objects.keyboard_button_9, ui_event_KeyboardButton, LV_EVENT_CLICKED, (void *)9);
    lv_obj_add_event_cb(objects.keyboard_button_10, ui_event_KeyboardButton, LV_EVENT_CLICKED, (void *)10);
    lv_obj_add_event_cb(objects.keyboard_button_11, ui_event_KeyboardButton, LV_EVENT_CLICKED, (void *)11);
    lv_obj_add_event_cb(objects.keyboard_button_12, ui_event_KeyboardButton, LV_EVENT_CLICKED, (void *)12);

    // message text area
    lv_obj_add_event_cb(objects.message_input_area, ui_event_message_ready, LV_EVENT_ALL, NULL);

    // basic settings buttons
    lv_obj_add_event_cb(objects.basic_settings_user_button, ui_event_user_button, LV_EVENT_CLICKED, NULL);
    lv_obj_add_event_cb(objects.basic_settings_role_button, ui_event_role_button, LV_EVENT_CLICKED, NULL);
    lv_obj_add_event_cb(objects.basic_settings_region_button, ui_event_region_button, LV_EVENT_CLICKED, NULL);
    lv_obj_add_event_cb(objects.basic_settings_modem_preset_button, ui_event_preset_button, LV_EVENT_CLICKED, NULL);
    lv_obj_add_event_cb(objects.basic_settings_wifi_button, ui_event_wifi_button, LV_EVENT_CLICKED, NULL);
    lv_obj_add_event_cb(objects.basic_settings_language_button, ui_event_language_button, LV_EVENT_CLICKED, NULL);
    lv_obj_add_event_cb(objects.basic_settings_channel_button, ui_event_channel_button, LV_EVENT_CLICKED, NULL);
    lv_obj_add_event_cb(objects.basic_settings_timeout_button, ui_event_timeout_button, LV_EVENT_CLICKED, NULL);
    lv_obj_add_event_cb(objects.basic_settings_screen_lock_button, ui_event_screen_lock_button, LV_EVENT_CLICKED, NULL);
    lv_obj_add_event_cb(objects.basic_settings_brightness_button, ui_event_brightness_button, LV_EVENT_CLICKED, NULL);
    lv_obj_add_event_cb(objects.basic_settings_theme_button, ui_event_theme_button, LV_EVENT_CLICKED, NULL);
    lv_obj_add_event_cb(objects.basic_settings_calibration_button, ui_event_calibration_button, LV_EVENT_CLICKED, NULL);
    lv_obj_add_event_cb(objects.basic_settings_input_button, ui_event_input_button, LV_EVENT_CLICKED, NULL);
    lv_obj_add_event_cb(objects.basic_settings_alert_button, ui_event_alert_button, LV_EVENT_CLICKED, NULL);
    lv_obj_add_event_cb(objects.basic_settings_backup_restore_button, ui_event_backup_button, LV_EVENT_CLICKED, NULL);
    lv_obj_add_event_cb(objects.basic_settings_reset_button, ui_event_reset_button, LV_EVENT_CLICKED, NULL);
    lv_obj_add_event_cb(objects.basic_settings_reboot_button, ui_event_reboot_button, LV_EVENT_CLICKED, NULL);
    lv_obj_add_event_cb(objects.basic_settings_about_button, ui_event_about_button, LV_EVENT_CLICKED, NULL);

    lv_obj_add_event_cb(objects.reboot_button, ui_event_device_reboot_button, LV_EVENT_CLICKED, NULL);
    lv_obj_add_event_cb(objects.progmode_button, ui_event_device_progmode_button, LV_EVENT_ALL, NULL);
    lv_obj_add_event_cb(objects.shutdown_button, ui_event_device_shutdown_button, LV_EVENT_CLICKED, NULL);
    lv_obj_add_event_cb(objects.cancel_reboot_button, ui_event_device_cancel_button, LV_EVENT_CLICKED, NULL);

    // sliders
    lv_obj_add_event_cb(objects.screen_timeout_slider, ui_event_screen_timeout_slider, LV_EVENT_VALUE_CHANGED, NULL);
    lv_obj_add_event_cb(objects.brightness_slider, ui_event_brightness_slider, LV_EVENT_VALUE_CHANGED, NULL);
    lv_obj_add_event_cb(objects.frequency_slot_slider, ui_event_frequency_slot_slider, LV_EVENT_VALUE_CHANGED, NULL);

    // dropdown
    lv_obj_add_event_cb(objects.settings_modem_preset_dropdown, ui_event_modem_preset_dropdown, LV_EVENT_VALUE_CHANGED, NULL);
    lv_obj_add_event_cb(objects.setup_region_dropdown, ui_event_setup_region_dropdown, LV_EVENT_VALUE_CHANGED, NULL);

    // OK / Cancel widget for basic settings dialog
    lv_obj_add_event_cb(objects.obj2__ok_button_w, ui_event_ok, LV_EVENT_CLICKED, 0);
    lv_obj_add_event_cb(objects.obj2__cancel_button_w, ui_event_cancel, LV_EVENT_CLICKED, 0);
    lv_obj_add_event_cb(objects.obj3__ok_button_w, ui_event_ok, LV_EVENT_CLICKED, 0);
    lv_obj_add_event_cb(objects.obj3__cancel_button_w, ui_event_cancel, LV_EVENT_CLICKED, 0);
    lv_obj_add_event_cb(objects.obj4__ok_button_w, ui_event_ok, LV_EVENT_CLICKED, 0);
    lv_obj_add_event_cb(objects.obj4__cancel_button_w, ui_event_cancel, LV_EVENT_CLICKED, 0);
    lv_obj_add_event_cb(objects.obj5__ok_button_w, ui_event_ok, LV_EVENT_CLICKED, 0);
    lv_obj_add_event_cb(objects.obj5__cancel_button_w, ui_event_cancel, LV_EVENT_CLICKED, 0);
    lv_obj_add_event_cb(objects.obj6__ok_button_w, ui_event_ok, LV_EVENT_CLICKED, 0);
    lv_obj_add_event_cb(objects.obj6__cancel_button_w, ui_event_cancel, LV_EVENT_CLICKED, 0);
    lv_obj_add_event_cb(objects.obj7__ok_button_w, ui_event_ok, LV_EVENT_CLICKED, 0);
    lv_obj_add_event_cb(objects.obj7__cancel_button_w, ui_event_cancel, LV_EVENT_CLICKED, 0);
    lv_obj_add_event_cb(objects.obj8__ok_button_w, ui_event_ok, LV_EVENT_CLICKED, 0);
    lv_obj_add_event_cb(objects.obj8__cancel_button_w, ui_event_cancel, LV_EVENT_CLICKED, 0);
    lv_obj_add_event_cb(objects.obj9__ok_button_w, ui_event_ok, LV_EVENT_CLICKED, 0);
    lv_obj_add_event_cb(objects.obj9__cancel_button_w, ui_event_cancel, LV_EVENT_CLICKED, 0);
    lv_obj_add_event_cb(objects.obj10__ok_button_w, ui_event_ok, LV_EVENT_CLICKED, 0);
    lv_obj_add_event_cb(objects.obj10__cancel_button_w, ui_event_cancel, LV_EVENT_CLICKED, 0);
    lv_obj_add_event_cb(objects.obj11__ok_button_w, ui_event_ok, LV_EVENT_CLICKED, 0);
    lv_obj_add_event_cb(objects.obj11__cancel_button_w, ui_event_cancel, LV_EVENT_CLICKED, 0);
    lv_obj_add_event_cb(objects.obj12__ok_button_w, ui_event_ok, LV_EVENT_CLICKED, 0);
    lv_obj_add_event_cb(objects.obj12__cancel_button_w, ui_event_cancel, LV_EVENT_CLICKED, 0);
    lv_obj_add_event_cb(objects.obj13__ok_button_w, ui_event_ok, LV_EVENT_CLICKED, 0);
    lv_obj_add_event_cb(objects.obj13__cancel_button_w, ui_event_cancel, LV_EVENT_CLICKED, 0);
    lv_obj_add_event_cb(objects.obj14__ok_button_w, ui_event_ok, LV_EVENT_CLICKED, 0);
    lv_obj_add_event_cb(objects.obj14__cancel_button_w, ui_event_cancel, LV_EVENT_CLICKED, 0);
    lv_obj_add_event_cb(objects.obj15__ok_button_w, ui_event_ok, LV_EVENT_CLICKED, 0);
    lv_obj_add_event_cb(objects.obj15__cancel_button_w, ui_event_cancel, LV_EVENT_CLICKED, 0);
    lv_obj_add_event_cb(objects.obj16__ok_button_w, ui_event_ok, LV_EVENT_CLICKED, 0);
    lv_obj_add_event_cb(objects.obj16__cancel_button_w, ui_event_cancel, LV_EVENT_CLICKED, 0);
    lv_obj_add_event_cb(objects.obj17__ok_button_w, ui_event_ok, LV_EVENT_CLICKED, 0);
    lv_obj_add_event_cb(objects.obj17__cancel_button_w, ui_event_cancel, LV_EVENT_CLICKED, 0);
    lv_obj_add_event_cb(objects.obj18__ok_button_w, ui_event_ok, LV_EVENT_CLICKED, 0);
    lv_obj_add_event_cb(objects.obj18__cancel_button_w, ui_event_cancel, LV_EVENT_CLICKED, 0);
    lv_obj_add_event_cb(objects.obj21__ok_button_w, ui_event_ok, LV_EVENT_CLICKED, 0);
    lv_obj_add_event_cb(objects.obj21__cancel_button_w, ui_event_cancel, LV_EVENT_CLICKED, 0);
    lv_obj_add_event_cb(objects.obj27__ok_button_w, ui_event_ok, LV_EVENT_CLICKED, 0);
    lv_obj_add_event_cb(objects.obj27__cancel_button_w, ui_event_cancel, LV_EVENT_CLICKED, 0);

    // modify channel buttons
    lv_obj_add_event_cb(objects.settings_channel0_button, ui_event_modify_channel, LV_EVENT_ALL, (void *)0);
    lv_obj_add_event_cb(objects.settings_channel1_button, ui_event_modify_channel, LV_EVENT_ALL, (void *)1);
    lv_obj_add_event_cb(objects.settings_channel2_button, ui_event_modify_channel, LV_EVENT_ALL, (void *)2);
    lv_obj_add_event_cb(objects.settings_channel3_button, ui_event_modify_channel, LV_EVENT_ALL, (void *)3);
    lv_obj_add_event_cb(objects.settings_channel4_button, ui_event_modify_channel, LV_EVENT_ALL, (void *)4);
    lv_obj_add_event_cb(objects.settings_channel5_button, ui_event_modify_channel, LV_EVENT_ALL, (void *)5);
    lv_obj_add_event_cb(objects.settings_channel6_button, ui_event_modify_channel, LV_EVENT_ALL, (void *)6);
    lv_obj_add_event_cb(objects.settings_channel7_button, ui_event_modify_channel, LV_EVENT_ALL, (void *)7);
    // delete channel button
    lv_obj_add_event_cb(objects.settings_modify_trash_button, ui_event_delete_channel, LV_EVENT_CLICKED, NULL);
    // generate PSK
    lv_obj_add_event_cb(objects.settings_modify_channel_key_generate_button, ui_event_generate_psk, LV_EVENT_CLICKED, NULL);
    lv_obj_add_event_cb(objects.settings_modify_channel_qr_button, ui_event_qr_code, LV_EVENT_CLICKED, NULL);

    // screen
    lv_obj_add_event_cb(objects.calibration_screen, ui_event_calibration_screen_loaded, LV_EVENT_SCREEN_LOADED, (void *)7);
    lv_obj_add_event_cb(objects.screen_lock_button_matrix, ui_event_pin_screen_button, LV_EVENT_ALL, 0);

    lv_obj_add_event_cb(objects.settings_backup_checkbox, ui_event_backup_restore_radio_button, LV_EVENT_ALL, NULL);
    lv_obj_add_event_cb(objects.settings_restore_checkbox, ui_event_backup_restore_radio_button, LV_EVENT_ALL, NULL);

    // map settings and navigation
    lv_obj_add_event_cb(objects.main_screen, ui_screen_event_cb, LV_EVENT_GESTURE, NULL);
#if LV_USE_GESTURE_RECOGNITION
    lv_obj_add_event_cb(objects.main_screen, ui_event_mapDrag, LV_EVENT_PRESSED, NULL);
    lv_obj_add_event_cb(objects.main_screen, ui_event_mapDrag, LV_EVENT_PRESSING, NULL);
#endif
    lv_obj_add_event_cb(objects.arrow_up_button, ui_event_arrow, LV_EVENT_CLICKED, (void *)8);
    lv_obj_add_event_cb(objects.arrow_left_button, ui_event_arrow, LV_EVENT_CLICKED, (void *)4);
    lv_obj_add_event_cb(objects.arrow_right_button, ui_event_arrow, LV_EVENT_CLICKED, (void *)6);
    lv_obj_add_event_cb(objects.arrow_down_button, ui_event_arrow, LV_EVENT_CLICKED, (void *)2);
    lv_obj_add_event_cb(objects.nav_button, ui_event_navHome, LV_EVENT_ALL, NULL);
    lv_obj_add_event_cb(objects.zoom_slider, ui_event_zoomSlider, LV_EVENT_VALUE_CHANGED, NULL);
    lv_obj_add_event_cb(objects.zoom_in_button, ui_event_zoomIn, LV_EVENT_CLICKED, NULL);
    lv_obj_add_event_cb(objects.zoom_out_button, ui_event_zoomOut, LV_EVENT_CLICKED, NULL);
    lv_obj_add_event_cb(objects.gps_lock_button, ui_event_lockGps, LV_EVENT_CLICKED, NULL);
    lv_obj_add_event_cb(objects.map_brightness_slider, ui_event_mapBrightnessSlider, LV_EVENT_VALUE_CHANGED, NULL);
    lv_obj_add_event_cb(objects.map_contrast_slider, ui_event_mapContrastSlider, LV_EVENT_VALUE_CHANGED, NULL);
    lv_obj_add_event_cb(objects.map_style_dropdown, ui_event_map_style_dropdown, LV_EVENT_VALUE_CHANGED, NULL);
    lv_obj_add_event_cb(objects.map_url_dropdown, ui_event_map_url_dropdown, LV_EVENT_VALUE_CHANGED, NULL);
    lv_obj_add_event_cb(objects.map_url_textarea, ui_event_map_url_textarea, LV_EVENT_KEY, NULL);
    lv_obj_add_event_cb(objects.map_url_textarea, ui_event_map_url_textarea, LV_EVENT_READY, NULL);

    // tools buttons
    lv_obj_add_event_cb(objects.tools_mesh_detector_button, ui_event_mesh_detector, LV_EVENT_CLICKED, 0);
    lv_obj_add_event_cb(objects.tools_signal_scanner_button, ui_event_signal_scanner, LV_EVENT_CLICKED, 0);
    lv_obj_add_event_cb(objects.tools_trace_route_button, ui_event_trace_route, LV_EVENT_CLICKED, 0);
    lv_obj_add_event_cb(objects.tools_neighbors_button, ui_event_node_details, LV_EVENT_CLICKED, 0);
    lv_obj_add_event_cb(objects.tools_statistics_button, ui_event_statistics, LV_EVENT_ALL, 0);
    lv_obj_add_event_cb(objects.tools_packet_log_button, ui_event_packet_log, LV_EVENT_ALL, 0);
    // tools
    lv_obj_add_event_cb(objects.detector_start_button, ui_event_mesh_detector_start, LV_EVENT_CLICKED, 0);
    lv_obj_add_event_cb(objects.signal_scanner_node_button, ui_event_signal_scanner_node, LV_EVENT_CLICKED, 0);
    lv_obj_add_event_cb(objects.signal_scanner_start_button, ui_event_signal_scanner_start, LV_EVENT_ALL, 0);
    lv_obj_add_event_cb(objects.trace_route_to_button, ui_event_trace_route_to, LV_EVENT_CLICKED, 0);
    lv_obj_add_event_cb(objects.trace_route_start_button, ui_event_trace_route_start, LV_EVENT_CLICKED, 0);
}

#if 0 // defined above as lambda function for tests
void TDeckGUI::ui_event_HomeButton(lv_event_t * e) {
    lv_event_code_t event_code = lv_event_get_code(e);
    if (event_code == LV_EVENT_CLICKED) {
        TDeckGUI::instance()->ui_set_active(objects.home_button, objects.home_panel, objects.top_panel);
    }
}
#endif

void TFTView_320x240::timer_event_reboot(lv_timer_t *timer)
{
    ILOG_INFO("Rebooting...");
    THIS->controller->stop();
    delay(4000);
#if defined(ARCH_PORTDUINO)
    extern void reboot();
    reboot();
#elif defined(ARCH_ESP32)
    esp_restart();
#else
    // TODO: implement for other platforms
#endif
}

void TFTView_320x240::timer_event_shutdown(lv_timer_t *timer)
{
    ILOG_INFO("Shutdown...");
    THIS->controller->stop();
    delay(1000);
#if defined(ARCH_PORTDUINO)
    exit(2);
#elif defined(ARCH_ESP32)
    esp_deep_sleep_start();
#else
    // TODO: implement for other platforms
#endif
}

void TFTView_320x240::timer_event_programming_mode(lv_timer_t *timer)
{
    if (THIS->state == eBooting)
        THIS->state = MeshtasticView::eBootScreenDone;
    else if (THIS->state == eHoldingBootLogo) {
        lv_obj_add_flag(objects.boot_logo_arc, LV_OBJ_FLAG_HIDDEN);
        THIS->state = MeshtasticView::eEnterProgrammingMode;
        THIS->enterProgrammingMode();
    }
    lv_obj_remove_event_cb(objects.boot_logo_button, ui_event_LogoButton);
}

void TFTView_320x240::ui_event_LogoButton(lv_event_t *e)
{

    static uint32_t start = 0;
    static lv_anim_t anim;
    static auto animCB = [](void *var, int32_t v) { lv_arc_set_bg_end_angle((lv_obj_t *)var, v); };

    lv_event_code_t event_code = lv_event_get_code(e);
    if (event_code == LV_EVENT_CLICKED) {
        lv_anim_del(&objects.boot_logo_arc, animCB);
        lv_obj_add_flag(objects.boot_logo_arc, LV_OBJ_FLAG_HIDDEN);
        if (millis() - start > 800) {
            THIS->state = MeshtasticView::eEnterProgrammingMode;
            THIS->enterProgrammingMode();
        } else {
            lv_obj_add_flag(objects.boot_logo_arc, LV_OBJ_FLAG_HIDDEN);
            THIS->state = MeshtasticView::eBootScreenDone;
        }
    } else if (event_code == LV_EVENT_LONG_PRESSED) {
        if (THIS->state != MeshtasticView::eHoldingBootLogo) {
            THIS->state = MeshtasticView::eHoldingBootLogo;
            start = millis();

            lv_obj_clear_flag(objects.boot_logo_arc, LV_OBJ_FLAG_HIDDEN);
            lv_anim_init(&anim);
            lv_anim_set_var(&anim, objects.boot_logo_arc);
            lv_anim_set_values(&anim, 0, 360);
            lv_anim_set_duration(&anim, 800);
            lv_anim_set_exec_cb(&anim, animCB);
            lv_anim_set_path_cb(&anim, lv_anim_path_linear);
            lv_anim_start(&anim);
        }
    }
}

// Leave programming mode: turn Bluetooth off (which drops the PIN screen) and let the
// device reboot to the launcher. Reachable two independent ways — a touchscreen tap on the
// Bluetooth icon, OR a trackball double-click (different hardware, so it still works even if
// touch isn't reaching this screen). Idempotent-ish: guarded by tdeck_prog_mode.
void TFTView_320x240::exitProgrammingMode(void)
{
    if (!tdeck_prog_mode)
        return; // already leaving / not in programming mode
    ILOG_INFO("leaving programming mode");
    tdeck_prog_mode = false; // normal dim/lock behavior resumes
    lv_label_set_text(objects.meshtastic_url, _("Rebooting ..."));
    lv_label_set_text(objects.firmware_label, "");
    lv_obj_remove_flag(objects.boot_logo_button, LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_flag(objects.bluetooth_button, LV_OBJ_FLAG_HIDDEN);

    meshtastic_Config_BluetoothConfig &bluetooth = THIS->db.config.bluetooth;
    bluetooth.enabled = false;
    THIS->controller->sendConfig(meshtastic_Config_BluetoothConfig{bluetooth}, THIS->ownNode);
}

void TFTView_320x240::ui_event_BluetoothButton(lv_event_t *e)
{
    lv_event_code_t event_code = lv_event_get_code(e);
    // A simple tap OR a long press exits.
    if (event_code == LV_EVENT_CLICKED || event_code == LV_EVENT_LONG_PRESSED)
        THIS->exitProgrammingMode();
}

void TFTView_320x240::ui_event_NodesButton(lv_event_t *e)
{
    static bool ignoreClicked = false;
    static bool filterNeedsUpdate = false;
    lv_event_code_t event_code = lv_event_get_code(e);
    if (event_code == LV_EVENT_CLICKED && THIS->activeSettings == eNone) {
        if (ignoreClicked) { // prevent long press to enter this setting
            ignoreClicked = false;
            return;
        }
        THIS->ui_set_active(objects.nodes_button, objects.nodes_panel, objects.top_nodes_panel);
        // The list was not being updated while it was hidden (see updateAllLastHeard), so catch
        // it up now that it can actually be read.
        if (THIS->lastHeardStale) {
            THIS->lastHeardCursor = 0;
            THIS->onlineAccum = 0;
            THIS->updateAllLastHeard();
        }
        if (filterNeedsUpdate) {
            THIS->updateNodesFiltered(true);
            THIS->updateNodesStatus();
            lv_obj_scroll_to_view(objects.node_panel, LV_ANIM_ON);
            if (THIS->map) {
                THIS->map->forceRedraw(true);
            }
            filterNeedsUpdate = false;
        }
    } else if (event_code == LV_EVENT_LONG_PRESSED) {
        filterNeedsUpdate = true;
        ignoreClicked = true;
        THIS->ui_set_active(objects.nodes_button, objects.node_options_panel, objects.top_node_options_panel);
    }
}

void TFTView_320x240::ui_event_NodeButton(lv_event_t *e)
{
    static bool animRunning = false;
    static auto deleted_cb = [](_lv_anim_t *) { animRunning = false; };
    lv_event_code_t event_code = lv_event_get_code(e);
    if (event_code == LV_EVENT_CLICKED && !animRunning) {
        uint32_t nodeNum = (unsigned long)e->user_data;
        if (!nodeNum) // event-handler for own node has value 0 in user_data
            nodeNum = THIS->ownNode;
        lv_obj_t *panel = THIS->nodes[nodeNum];
        if (currentPanel) {
            // create animation to shrink other panel
            animRunning = true;
            static lv_anim_t a;
            int32_t height = lv_obj_get_height(currentPanel);
            lv_anim_init(&a);
            lv_anim_set_var(&a, currentPanel);
            lv_anim_set_values(&a, height, 136 - height);
            lv_anim_set_duration(&a, 200);
            lv_anim_set_exec_cb(&a, ui_anim_node_panel_cb);
            lv_anim_set_path_cb(&a, lv_anim_path_linear);
            lv_anim_set_deleted_cb(&a, deleted_cb);
            lv_anim_start(&a);
        }
        if (panel != currentPanel) {
            // create animation to enlarge node panel
            animRunning = true;
            static lv_anim_t a;
            int32_t height = lv_obj_get_height(panel);
            lv_anim_init(&a);
            lv_anim_set_var(&a, panel);
            lv_anim_set_values(&a, height, 136 - height);
            lv_anim_set_duration(&a, 200);
            lv_anim_set_exec_cb(&a, ui_anim_node_panel_cb);
            lv_anim_set_path_cb(&a, lv_anim_path_linear);
            lv_anim_set_deleted_cb(&a, deleted_cb);
            lv_anim_start(&a);
            currentPanel = panel;
            currentNode = nodeNum;
        } else {
            currentPanel = nullptr;
            currentNode = 0;
        }
        if (THIS->chooseNodeSignalScanner) {
            THIS->chooseNodeSignalScanner = false;
            ui_event_signal_scanner(NULL);
            // restore previous filter
            lv_dropdown_set_selected(objects.nodes_filter_hops_dropdown, THIS->selectedHops);
            THIS->updateNodesFiltered(true);
            THIS->updateNodesStatus();
        } else if (THIS->chooseNodeTraceRoute) {
            THIS->chooseNodeTraceRoute = false;
            ui_event_trace_route(NULL);
        }
    } else if (event_code == LV_EVENT_LONG_PRESSED) {
        //  set color and text of clicked node
        uint32_t nodeNum = (unsigned long)e->user_data;
        bool isMessagable = !((unsigned long)(THIS->nodes[nodeNum]->LV_OBJ_IDX(node_img_idx)->user_data) == eRole::unmessagable);
        if (nodeNum != THIS->ownNode && isMessagable)
            THIS->showMessages(nodeNum);
    }
}

void TFTView_320x240::ui_event_GroupsButton(lv_event_t *e)
{
    lv_event_code_t event_code = lv_event_get_code(e);
    if (event_code == LV_EVENT_CLICKED && THIS->activeSettings == eNone) {
        THIS->ui_set_active(objects.groups_button, objects.groups_panel, objects.top_groups_panel);
    }
}

void TFTView_320x240::ui_event_ChannelButton(lv_event_t *e)
{
    static bool ignoreClicked = false;
    lv_event_code_t event_code = lv_event_get_code(e);
    if (event_code == LV_EVENT_CLICKED && THIS->activeSettings == eNone) {
        if (ignoreClicked) { // prevent long press to enter this setting
            ignoreClicked = false;
            return;
        }
        uint8_t ch = (uint8_t)(unsigned long)e->user_data;
        if (THIS->db.channel[ch].role != meshtastic_Channel_Role_DISABLED) {
            if (THIS->messagesRestored) {
                THIS->showMessages(ch);
            } else {
                lv_obj_clear_flag(objects.msg_restore_panel, LV_OBJ_FLAG_HIDDEN);
                lv_group_focus_obj(objects.msg_restore_button);
            }
        }
    } else if (event_code == LV_EVENT_LONG_PRESSED) {
        // toggle mute channel
        uint8_t ch = (uint8_t)(unsigned long)e->user_data;
        bool mute = THIS->db.channel[ch].settings.module_settings.is_muted;
        THIS->db.channel[ch].settings.module_settings.is_muted = !mute;
        THIS->updateChannelConfig(THIS->db.channel[ch]);
        THIS->controller->sendConfig(THIS->db.channel[ch], THIS->ownNode);
        ignoreClicked = true;
    }
}

void TFTView_320x240::ui_event_MessagesButton(lv_event_t *e)
{
    lv_event_code_t event_code = lv_event_get_code(e);
    if (event_code == LV_EVENT_CLICKED && THIS->activeSettings == eNone) {
        if (THIS->messagesRestored) {
            THIS->ui_set_active(objects.messages_button, objects.chats_panel, objects.top_chats_panel);
        } else {
            lv_obj_clear_flag(objects.msg_restore_panel, LV_OBJ_FLAG_HIDDEN);
            lv_group_focus_obj(objects.msg_restore_button);
        }
    }
}

void TFTView_320x240::ui_event_MapButton(lv_event_t *e)
{
    static bool ignoreClicked = false;
    lv_event_code_t event_code = lv_event_get_code(e);
    if (event_code == LV_EVENT_CLICKED && THIS->activeSettings == eNone) {
        if (ignoreClicked) { // prevent long press to enter this setting
            ignoreClicked = false;
            return;
        }
        if (THIS->activePanel == objects.map_panel) {
            // toggle navigation and zoom slider
            static bool toggle = true;
            toggle = !toggle;
            if (toggle) {
                // lv_obj_clear_flag(objects.zoom_slider, LV_OBJ_FLAG_HIDDEN);
                lv_obj_clear_flag(objects.gps_lock_button, LV_OBJ_FLAG_HIDDEN);
                lv_obj_clear_flag(objects.zoom_in_button, LV_OBJ_FLAG_HIDDEN);
                lv_obj_clear_flag(objects.zoom_out_button, LV_OBJ_FLAG_HIDDEN);
                lv_obj_clear_flag(objects.navigation_panel, LV_OBJ_FLAG_HIDDEN);
            } else {
                lv_obj_add_flag(objects.zoom_slider, LV_OBJ_FLAG_HIDDEN);
                lv_obj_add_flag(objects.gps_lock_button, LV_OBJ_FLAG_HIDDEN);
                lv_obj_add_flag(objects.zoom_in_button, LV_OBJ_FLAG_HIDDEN);
                lv_obj_add_flag(objects.zoom_out_button, LV_OBJ_FLAG_HIDDEN);
                lv_obj_add_flag(objects.navigation_panel, LV_OBJ_FLAG_HIDDEN);
            }
        } else {
            THIS->ui_set_active(objects.map_button, objects.map_panel, objects.top_map_panel);
            THIS->loadMap();
            lv_group_focus_obj(objects.nav_button);
        }
        lv_obj_add_flag(objects.map_osd_panel, LV_OBJ_FLAG_HIDDEN);
    } else if (event_code == LV_EVENT_LONG_PRESSED && THIS->activeSettings == eNone) {
        lv_obj_clear_flag(objects.map_osd_panel, LV_OBJ_FLAG_HIDDEN);
        ignoreClicked = true;
    }
}

void TFTView_320x240::ui_event_SettingsButton(lv_event_t *e)
{
    static bool ignoreClicked = false;
    lv_event_code_t event_code = lv_event_get_code(e);
    static bool advancedMode = false;
    if (event_code == LV_EVENT_CLICKED && THIS->activeSettings == eNone) {
        if (ignoreClicked) { // prevent long press to enter this setting
            ignoreClicked = false;
            return;
        }
        if (THIS->db.uiConfig.settings_lock) {
            lv_obj_add_flag(objects.tab_page_basic_settings, LV_OBJ_FLAG_HIDDEN);
            THIS->ui_set_active(objects.settings_button, objects.controller_panel, objects.top_settings_panel);
            lv_screen_load_anim(objects.lock_screen, LV_SCR_LOAD_ANIM_NONE, 0, 0, false);
        } else {
            THIS->ui_set_active(objects.settings_button, objects.controller_panel, objects.top_settings_panel);
        }
    } else if (event_code == LV_EVENT_LONG_PRESSED && !advancedMode && THIS->activeSettings == eNone) {
        // Long-press = turn the screen off. Upstream did this by raising screenLocked, whose only
        // way back is a CLICK on objects.blank_screen_button — but that button lives on
        // objects.blank_screen, and on a device WITH a backlight LGFXDriver dims the backlight
        // instead of ever loading that screen. So the button was unreachable, isScreenLocked()
        // stayed true forever, and every wake was immediately re-dimmed: a dead screen until
        // reboot (reported by a web-installer user as "Black screen").
        // Route it through our own sleep instead, which the trackball double-click can wake.
        ILOG_DEBUG("screen off via settings long-press");
        THIS->lockDevice();
        ignoreClicked = true;
    } else if (event_code == LV_EVENT_LONG_PRESSED && advancedMode && THIS->activeSettings == eNone) {
        advancedMode = !advancedMode;
        THIS->ui_set_active(objects.settings_button, ui_AdvancedSettingsPanel, objects.top_advanced_settings_panel);
    }
}

void TFTView_320x240::ui_event_ChatButton(lv_event_t *e)
{
    static bool ignoreClicked = false;
    lv_event_code_t event_code = lv_event_get_code(e);
    lv_obj_t *target = lv_event_get_target_obj(e);
    if (event_code == LV_EVENT_LONG_PRESSED) {
        ignoreClicked = true;
        lv_obj_t *delBtn = target->LV_OBJ_IDX(1);
        lv_obj_clear_flag(delBtn, LV_OBJ_FLAG_HIDDEN);
    } else if (event_code == LV_EVENT_DEFOCUSED || event_code == LV_EVENT_LEAVE) {
        lv_obj_t *delBtn = target->LV_OBJ_IDX(1);
        lv_obj_add_flag(delBtn, LV_OBJ_FLAG_HIDDEN);
    } else if (event_code == LV_EVENT_CLICKED) {
        if (ignoreClicked) { // prevent long press to enter this setting
            ignoreClicked = false;
            return;
        }
        lv_obj_set_style_border_color(target, colorMidGray,
                                      ((lv_style_selector_t)LV_PART_MAIN | (lv_style_selector_t)LV_STATE_DEFAULT));

        uint32_t channelOrNode = (unsigned long)e->user_data;
        if (channelOrNode < c_max_channels) {
            uint8_t ch = (uint8_t)channelOrNode;
            THIS->showMessages(ch);
            THIS->ui_set_active(objects.messages_button, objects.messages_panel, objects.top_group_chat_panel);
        } else {
            uint32_t nodeNum = channelOrNode;
            THIS->showMessages(nodeNum);
            THIS->ui_set_active(objects.messages_button, objects.messages_panel, objects.top_messages_panel);
        }
    }
}

/**
 * @brief Del button pressed, handle deletion or clearance of chat and messages panel
 *
 * @param e
 */
void TFTView_320x240::ui_event_ChatDelButton(lv_event_t *e)
{
    lv_event_code_t event_code = lv_event_get_code(e);
    if (event_code == LV_EVENT_CLICKED) {
        lv_obj_t *target = lv_event_get_target_obj(e);
        lv_obj_add_flag(target, LV_OBJ_FLAG_HIDDEN);

        uint32_t channelOrNode = (unsigned long)e->user_data;
        if (channelOrNode < c_max_channels) {
            THIS->eraseChat(channelOrNode);
            THIS->controller->removeTextMessages(THIS->ownNode, UINT32_MAX, channelOrNode);
        } else {
            THIS->eraseChat(channelOrNode);
            THIS->applyNodesFilter(channelOrNode);
            THIS->controller->removeTextMessages(THIS->ownNode, channelOrNode, 0);
        }
        THIS->activeMsgContainer = objects.messages_container;
        THIS->updateActiveChats();
        if (THIS->chats.empty()) {
            // last chat was deleted, now we can get rid of all logs :)
            THIS->controller->removeTextMessages(0, 0, 0);
        }
    }
}

/**
 * @brief hide msgPopupPanel on touch; goto message on button press
 *
 */
void TFTView_320x240::ui_event_MsgPopupButton(lv_event_t *e)
{
    lv_obj_t *target = lv_event_get_target_obj(e);
    if (target == objects.msg_popup_panel) {
        THIS->hideMessagePopup();
    } else { // msg button was clicked
        uint32_t channelOrNode = (unsigned long)objects.msg_popup_button->user_data;
        if (channelOrNode < c_max_channels) {
            uint8_t ch = (uint8_t)channelOrNode;
            THIS->showMessages(ch);
        } else {
            uint32_t nodeNum = channelOrNode;
            THIS->showMessages(nodeNum);
        }
    }
}

/**
 * @brief hide msgRestorePanel on touch
 *
 */
void TFTView_320x240::ui_event_MsgRestoreButton(lv_event_t *e)
{
    lv_obj_add_flag(objects.msg_restore_panel, LV_OBJ_FLAG_HIDDEN);
}

void TFTView_320x240::ui_event_EnvelopeButton(lv_event_t *e)
{
    lv_event_code_t event_code = lv_event_get_code(e);
    if (event_code == LV_EVENT_CLICKED) {
        if (!THIS->messagesRestored) {
            lv_obj_clear_flag(objects.msg_restore_panel, LV_OBJ_FLAG_HIDDEN);
            return;
        }
        if (THIS->configComplete)
            THIS->ui_set_active(objects.messages_button, objects.chats_panel, objects.top_chats_panel);
    }
}

void TFTView_320x240::ui_event_AlertButton(lv_event_t *e)
{
    lv_obj_add_flag(objects.alert_panel, LV_OBJ_FLAG_HIDDEN);
}

void TFTView_320x240::ui_event_OnlineNodesButton(lv_event_t *e)
{
    static bool ignoreClicked = false;
    lv_event_code_t event_code = lv_event_get_code(e);
    if (event_code == LV_EVENT_CLICKED && THIS->configComplete) {
        if (ignoreClicked) { // prevent long press to enter this setting
            ignoreClicked = false;
            return;
        }
        lv_obj_set_state(objects.nodes_filter_offline_switch, LV_STATE_CHECKED, true);
        THIS->ui_set_active(objects.nodes_button, objects.nodes_panel, objects.top_nodes_panel);
        THIS->updateNodesFiltered(true);
    } else if (event_code == LV_EVENT_LONG_PRESSED) {
        // reset all filters
        lv_obj_set_state(objects.nodes_filter_unknown_switch, LV_STATE_CHECKED, false);
        lv_obj_set_state(objects.nodes_filter_offline_switch, LV_STATE_CHECKED, false);
        lv_obj_set_state(objects.nodes_filter_public_key_switch, LV_STATE_CHECKED, false);
        lv_obj_set_state(objects.nodes_filter_position_switch, LV_STATE_CHECKED, false);
        lv_dropdown_set_selected(objects.nodes_filter_channel_dropdown, 0);
        lv_dropdown_set_selected(objects.nodes_filter_hops_dropdown, 0);
        lv_textarea_set_text(objects.nodes_filter_name_area, "");
        THIS->ui_set_active(objects.nodes_button, objects.nodes_panel, objects.top_nodes_panel);
        THIS->updateNodesFiltered(true);
        THIS->storeNodeOptions();
        ignoreClicked = true;
    }
}

void TFTView_320x240::ui_event_TimeButton(lv_event_t *e)
{
    lv_event_code_t event_code = lv_event_get_code(e);
    if (event_code == LV_EVENT_CLICKED) {
        // toggle date/time <-> uptime display
        uint32_t toggle = (unsigned long)objects.home_time_button->user_data;
        objects.home_time_button->user_data = (void *)(1 - toggle);
        THIS->updateTime();
    }
}

void TFTView_320x240::ui_event_LoRaButton(lv_event_t *e)
{
    lv_event_code_t event_code = lv_event_get_code(e);
    if (event_code == LV_EVENT_LONG_PRESSED && THIS->db.config.has_lora) {
        // toggle lora tx on/off
        meshtastic_Config_LoRaConfig &lora = THIS->db.config.lora;
        lora.tx_enabled = !lora.tx_enabled;
        THIS->controller->sendConfig(meshtastic_Config_LoRaConfig{lora});
        THIS->showLoRaFrequency(lora);
    }
}

void TFTView_320x240::ui_event_BellButton(lv_event_t *e)
{
    static bool ignoreClicked = false;
    lv_event_code_t event_code = lv_event_get_code(e);
    if (event_code == LV_EVENT_CLICKED && THIS->db.module_config.has_external_notification) {
        if (ignoreClicked) { // prevent long press to enter this setting
            ignoreClicked = false;
            return;
        }
        // set banner and sound on
        if (THIS->db.silent && (bool)objects.home_bell_button->user_data) {
            if (THIS->db.uiConfig.ring_tone_id == 0) {
                THIS->db.uiConfig.ring_tone_id = 1;
            }
            THIS->db.silent = false;
            THIS->db.uiConfig.alert_enabled = true;
            THIS->controller->sendConfig(ringtone[THIS->db.uiConfig.ring_tone_id].rtttl, THIS->ownNode);
            objects.home_bell_button->user_data = (void *)false;
        }
        // toggle sound only
        else if (THIS->db.uiConfig.alert_enabled && !THIS->db.silent) {
            if (THIS->db.uiConfig.ring_tone_id == 0) {
                THIS->db.uiConfig.ring_tone_id = 1;
            }
            THIS->db.uiConfig.alert_enabled = false;
            THIS->controller->sendConfig(ringtone[THIS->db.uiConfig.ring_tone_id].rtttl, THIS->ownNode);
        }
        // toggle banner only
        else if (!THIS->db.uiConfig.alert_enabled && !THIS->db.silent) {
            THIS->db.silent = true;
            THIS->db.uiConfig.alert_enabled = true;
            THIS->controller->sendConfig(ringtone[0].rtttl, THIS->ownNode);
        }
        // toggle banner & sound
        else {
            if (THIS->db.uiConfig.ring_tone_id == 0) {
                THIS->db.uiConfig.ring_tone_id = 1;
            }
            THIS->db.silent = false;
            THIS->db.uiConfig.alert_enabled = true;
            THIS->controller->sendConfig(ringtone[THIS->db.uiConfig.ring_tone_id].rtttl, THIS->ownNode);
        }
        THIS->setBellText(THIS->db.uiConfig.alert_enabled, !THIS->db.silent);
        THIS->controller->storeUIConfig(THIS->db.uiConfig);
    } else if (event_code == LV_EVENT_LONG_PRESSED) {
        ignoreClicked = true;
        if ((bool)objects.home_bell_button->user_data) {
            if (THIS->db.uiConfig.ring_tone_id == 0) {
                THIS->db.uiConfig.ring_tone_id = 1;
            }
            THIS->db.silent = false;
            THIS->db.uiConfig.alert_enabled = true;
            THIS->controller->sendConfig(ringtone[THIS->db.uiConfig.ring_tone_id].rtttl, THIS->ownNode);
            objects.home_bell_button->user_data = (void *)false;
        } else {
            THIS->db.silent = true;
            THIS->db.uiConfig.alert_enabled = false;
            THIS->controller->sendConfig(ringtone[0].rtttl, THIS->ownNode);
            objects.home_bell_button->user_data = (void *)true;
        }
        THIS->setBellText(THIS->db.uiConfig.alert_enabled, !THIS->db.silent);
        THIS->controller->storeUIConfig(THIS->db.uiConfig);
    }
}

void TFTView_320x240::ui_event_LocationButton(lv_event_t *e)
{
    lv_event_code_t event_code = lv_event_get_code(e);
    if (event_code == LV_EVENT_PRESSED && THIS->configComplete) {
        // TODO: figure out if there is a way to enabled GPS without a reboot (ala triple-click)
        // over phone api and switch between enabled/disabled with short press
        // uint32_t toggle = (unsigned long)objects.home_location_button->user_data;
        // objects.home_location_button->user_data = (void *)(1 - toggle);
        // Themes::recolorButton(objects.home_location_button, toggle);
    } else if (event_code == LV_EVENT_LONG_PRESSED && THIS->configComplete) {
        // toggle GPS not_present <-> enabled
        uint32_t toggle = (unsigned long)objects.home_location_button->user_data;
        objects.home_location_button->user_data = (void *)(1 - toggle);

        meshtastic_Config_PositionConfig &position = THIS->db.config.position;
        if (position.gps_mode == meshtastic_Config_PositionConfig_GpsMode_NOT_PRESENT)
            position.gps_mode = meshtastic_Config_PositionConfig_GpsMode_ENABLED;
        else {
            position.gps_mode = meshtastic_Config_PositionConfig_GpsMode_NOT_PRESENT;
        }
        Themes::recolorButton(objects.home_location_button,
                              position.gps_mode == meshtastic_Config_PositionConfig_GpsMode_ENABLED);
        THIS->controller->sendConfig(meshtastic_Config_PositionConfig{position});
        THIS->notifyReboot(true);
    }
}

void TFTView_320x240::ui_event_WLANButton(lv_event_t *e)
{
    lv_event_code_t event_code = lv_event_get_code(e);
    if (event_code == LV_EVENT_LONG_PRESSED && THIS->db.config.has_network) {
        if ((THIS->db.config.network.wifi_ssid[0] == '\0' || THIS->db.config.network.wifi_psk[0] == '\0') &&
            !THIS->db.connectionStatus.wifi.status.is_connected &&
            !THIS->db.config.network.eth_enabled) { // TODO: this is a workaround for bug in portduino layer
            // open settings dialog
            lv_textarea_set_text(objects.settings_wifi_ssid_textarea, THIS->db.config.network.wifi_ssid);
            lv_textarea_set_text(objects.settings_wifi_password_textarea, THIS->db.config.network.wifi_psk);
            lv_obj_clear_flag(objects.settings_wifi_panel, LV_OBJ_FLAG_HIDDEN);
            lv_group_focus_obj(objects.settings_wifi_ssid_textarea);
            THIS->disablePanel(objects.home_panel);
            lv_obj_clear_state(objects.home_wlan_button, LV_STATE_PRESSED);
            THIS->activeSettings = eWifi;
        } else {
            // toggle WLAN on/off
            uint32_t toggle = (unsigned long)objects.home_wlan_button->user_data;
            objects.home_wlan_button->user_data = (void *)(1 - toggle);
            meshtastic_Config_NetworkConfig &network = THIS->db.config.network;
            network.wifi_enabled = !network.wifi_enabled;
            Themes::recolorButton(objects.home_wlan_button, network.wifi_enabled);
            THIS->controller->sendConfig(meshtastic_Config_NetworkConfig{network});
            THIS->notifyReboot(true);
        }
    }
}

void TFTView_320x240::ui_event_MQTTButton(lv_event_t *e)
{
    lv_event_code_t event_code = lv_event_get_code(e);
    if (event_code == LV_EVENT_LONG_PRESSED && THIS->configComplete) {
        // toggle MQTT on/off
        uint32_t toggle = (unsigned long)objects.home_mqtt_button->user_data;
        objects.home_mqtt_button->user_data = (void *)(1 - toggle);

        meshtastic_ModuleConfig_MQTTConfig &mqtt = THIS->db.module_config.mqtt;
        mqtt.enabled = !mqtt.enabled;
        Themes::recolorButton(objects.home_mqtt_button, mqtt.enabled);
        THIS->controller->sendConfig(meshtastic_ModuleConfig_MQTTConfig{mqtt});
        THIS->notifyReboot(true);
    }
}

void TFTView_320x240::ui_event_SDCardButton(lv_event_t *e)
{
    static bool ignoreClicked = false;
    lv_event_code_t event_code = lv_event_get_code(e);
    if (event_code == LV_EVENT_CLICKED) {
        if (ignoreClicked) { // prevent long press to enter this setting
            ignoreClicked = false;
            return;
        }
        THIS->updateSDCard();
    } else if (event_code == LV_EVENT_LONG_PRESSED) {
        if (THIS->formatSD) {
            ignoreClicked = true;
            THIS->formatSDCard();
        } else if (THIS->cardDetected) {
            // release a healthy card so it can be pulled without corrupting
            // it; a tap mounts it again
            ignoreClicked = true;
            THIS->ejectSDCard();
        }
    }
}

void TFTView_320x240::ui_event_MemoryButton(lv_event_t *e)
{
    lv_event_code_t event_code = lv_event_get_code(e);
    if (event_code == LV_EVENT_CLICKED) {
        // toggle memory display updates
        uint32_t toggle = (unsigned long)objects.home_memory_button->user_data;
        objects.home_memory_button->user_data = (void *)(1 - toggle);
        Themes::recolorButton(objects.home_memory_button, !toggle);
        Themes::recolorText(objects.home_memory_label, !toggle);
        if ((unsigned long)objects.home_memory_button->user_data) {
            THIS->updateFreeMem();
        }
    }
}

void TFTView_320x240::ui_event_QrButton(lv_event_t *e)
{
    meshtastic_SharedContact contact{.node_num = THIS->ownNode, .has_user = true, .user = THIS->db.user, .should_ignore = false};

    meshtastic_Data_payload_t payload;
    payload.size = pb_encode_to_bytes(payload.bytes, sizeof(payload.bytes), &meshtastic_SharedContact_msg, &contact);
    std::string base64Https = THIS->pskToBase64(payload.bytes, payload.size);
    for (char &c : base64Https) {
        if (c == '+')
            c = '-';
        else if (c == '/')
            c = '_';
        else if (c == '=')
            c = '\0';
    }
    std::string qr = "https://meshtastic.org/v/#" + base64Https;
    lv_obj_remove_flag(objects.home_show_qr_panel, LV_OBJ_FLAG_HIDDEN);
    THIS->qr = THIS->showQrCode(objects.home_show_qr_panel, qr.c_str());
}

void TFTView_320x240::ui_event_CancelQrButton(lv_event_t *e)
{
    lv_obj_add_flag(objects.home_show_qr_panel, LV_OBJ_FLAG_HIDDEN);
    lv_obj_delete(THIS->qr);
    THIS->qr = nullptr;
}

void TFTView_320x240::ui_event_BlankScreenButton(lv_event_t *e)
{
    lv_event_code_t event_code = lv_event_get_code(e);
    if (event_code == LV_EVENT_CLICKED) {
        ILOG_DEBUG("screen unlocked by button");
        screenUnlockRequest = true;
    }
}

void TFTView_320x240::ui_event_KeyboardButton(lv_event_t *e)
{
    lv_event_code_t event_code = lv_event_get_code(e);
    if (event_code == LV_EVENT_CLICKED) {
        uint32_t keyBtnIdx = (unsigned long)e->user_data;
        switch (keyBtnIdx) {
        case 0:
            if (kbdSlideState == eKbdHidden) {
                lv_obj_remove_flag(objects.keyboard, LV_OBJ_FLAG_HIDDEN);
                THIS->showKeyboard(objects.message_input_area);
            } else if (kbdSlideState == eKbdShown) {
                THIS->hideKeyboard(objects.messages_panel);
            }
            lv_group_focus_obj(objects.message_input_area);
            return; // continue play animation, don't hide keyboard immediately
        case 1:
            THIS->showKeyboard(objects.settings_user_short_textarea);
            lv_group_focus_obj(objects.settings_user_short_textarea);
            break;
        case 2:
            THIS->showKeyboard(objects.settings_user_long_textarea);
            lv_group_focus_obj(objects.settings_user_long_textarea);
            break;
        case 3:
            THIS->showKeyboard(objects.settings_modify_channel_name_textarea);
            lv_group_focus_obj(objects.settings_modify_channel_name_textarea);
            break;
        case 4:
            THIS->showKeyboard(objects.settings_modify_channel_psk_textarea);
            lv_group_focus_obj(objects.settings_modify_channel_psk_textarea);
            break;
        case 5:
            THIS->showKeyboard(objects.nodes_filter_name_area);
            lv_group_focus_obj(objects.nodes_filter_name_area);
            break;
        case 6:
            THIS->showKeyboard(objects.nodes_hl_name_area);
            lv_group_focus_obj(objects.nodes_hl_name_area);
            break;
        case 7:
            THIS->showKeyboard(objects.settings_screen_lock_password_textarea);
            lv_group_focus_obj(objects.settings_screen_lock_password_textarea);
            break;
        case 8:
            THIS->showKeyboard(objects.settings_wifi_ssid_textarea);
            lv_group_focus_obj(objects.settings_wifi_ssid_textarea);
            break;
        case 9:
            THIS->showKeyboard(objects.settings_wifi_password_textarea);
            lv_group_focus_obj(objects.settings_wifi_password_textarea);
            break;
        case 10:
            THIS->showKeyboard(objects.setup_user_short_textarea);
            lv_group_focus_obj(objects.setup_user_short_textarea);
            break;
        case 11:
            THIS->showKeyboard(objects.setup_user_long_textarea);
            lv_group_focus_obj(objects.setup_user_long_textarea);
            break;
        case 12:
            THIS->showKeyboard(objects.map_url_textarea);
            lv_group_focus_obj(objects.map_url_textarea);
            break;
        default:
            ILOG_ERROR("missing keyboard <-> textarea assignment");
        }
        lv_obj_has_flag(objects.keyboard, LV_OBJ_FLAG_HIDDEN) ? lv_obj_remove_flag(objects.keyboard, LV_OBJ_FLAG_HIDDEN)
                                                              : lv_obj_add_flag(objects.keyboard, LV_OBJ_FLAG_HIDDEN);
    }
}

/**
 * handle events for virtual keyboard
 */
void TFTView_320x240::ui_event_Keyboard(lv_event_t *e)
{
    lv_event_code_t event_code = lv_event_get_code(e);
    if (event_code == LV_EVENT_CLICKED) {
        lv_obj_t *kb = lv_event_get_target_obj(e);
        uint32_t btn_id = lv_keyboard_get_selected_button(kb);

        switch (btn_id) {
        case 22: { // enter (filtered out by one-liner text input area, so we replace it)
            // lv_obj_t *ta = lv_keyboard_get_textarea(kb);
            // lv_textarea_add_char(ta, ' ');
            // lv_textarea_add_char(ta, CR_REPLACEMENT);
            break;
        }
        case 35: { // keyboard
            lv_keyboard_set_popovers(objects.keyboard, !lv_keyboard_get_popovers(kb));
            break;
        }
        case 36: { // left
            break;
        }
        case 38: { // right
            break;
        }
        case 39: { // checkmark
            if (THIS->activePanel == objects.messages_panel) {
                THIS->hideKeyboard(objects.messages_panel);
            } else {
                lv_obj_add_flag(kb, LV_OBJ_FLAG_HIDDEN);
            }
            lv_group_focus_obj(objects.message_input_area);
            break;
        }
        default:
            break;
            // const char *txt = lv_keyboard_get_button_text(kb, btn_id);
        }
    }
}

void TFTView_320x240::ui_event_message_ready(lv_event_t *e)
{
    lv_event_code_t event_code = lv_event_get_code(e);
    if (event_code == LV_EVENT_KEY) {
        // LVGL's X11 driver maps only keypad enter to LV_KEY_ENTER; the main Return
        // key arrives as raw '\r' and is silently dropped by the one-line textarea.
        // Treat it as ready-to-send so a physical Enter submits the message.
        uint32_t *key = (uint32_t *)lv_event_get_param(e);
        if (!key || *key != '\r')
            return;
        event_code = LV_EVENT_READY;
    }
    if (event_code == LV_EVENT_READY) {
        char *txt = (char *)lv_textarea_get_text(objects.message_input_area);
        uint32_t len = strlen(txt);
        if (len) {
            if (txt[len - 1] == ' ') { // use space+return combo to start new line in same message
                lv_textarea_add_char(objects.message_input_area, CR_REPLACEMENT);
            } else {
                THIS->handleAddMessage(txt);
                lv_textarea_set_text(objects.message_input_area, "");
                THIS->hideKeyboard(objects.messages_panel);
                lv_group_focus_obj(objects.message_input_area);
            }
        }
    }
}

// basic settings buttons

void TFTView_320x240::ui_event_user_button(lv_event_t *e)
{
    lv_event_code_t event_code = lv_event_get_code(e);
    if (event_code == LV_EVENT_CLICKED && THIS->activeSettings == eNone) {
        lv_textarea_set_text(objects.settings_user_short_textarea, THIS->db.short_name);
        lv_textarea_set_text(objects.settings_user_long_textarea, THIS->db.long_name);
        lv_obj_clear_flag(objects.settings_username_panel, LV_OBJ_FLAG_HIDDEN);
        lv_group_focus_obj(objects.settings_user_short_textarea);
        THIS->disablePanel(objects.controller_panel);
        THIS->disablePanel(objects.tab_page_basic_settings);
        THIS->activeSettings = eUsername;
    }
}

void TFTView_320x240::ui_event_role_button(lv_event_t *e)
{
    lv_event_code_t event_code = lv_event_get_code(e);
    if (event_code == LV_EVENT_CLICKED && THIS->activeSettings == eNone && THIS->db.config.has_device) {
        lv_dropdown_set_selected(objects.settings_device_role_dropdown, THIS->role2val(THIS->db.config.device.role));
        lv_obj_clear_flag(objects.settings_device_role_panel, LV_OBJ_FLAG_HIDDEN);
        lv_group_focus_obj(objects.settings_device_role_dropdown);
        THIS->disablePanel(objects.controller_panel);
        THIS->disablePanel(objects.tab_page_basic_settings);
        THIS->activeSettings = eDeviceRole;
    }
}

void TFTView_320x240::ui_event_region_button(lv_event_t *e)
{
    lv_event_code_t event_code = lv_event_get_code(e);
    if (event_code == LV_EVENT_CLICKED && THIS->activeSettings == eNone && THIS->db.config.has_lora) {
        lv_dropdown_set_selected(objects.settings_region_dropdown, THIS->region2val(THIS->db.config.lora.region));
        lv_obj_clear_flag(objects.settings_region_panel, LV_OBJ_FLAG_HIDDEN);
        lv_group_focus_obj(objects.settings_region_dropdown);
        THIS->disablePanel(objects.controller_panel);
        THIS->disablePanel(objects.tab_page_basic_settings);
        THIS->activeSettings = eRegion;
    }
}

void TFTView_320x240::ui_event_preset_button(lv_event_t *e)
{
    lv_event_code_t event_code = lv_event_get_code(e);
    if (event_code == LV_EVENT_CLICKED && THIS->activeSettings == eNone && THIS->db.config.lora.use_preset) {
        THIS->activeSettings = eModemPreset;
        lv_dropdown_set_selected(objects.settings_modem_preset_dropdown, THIS->preset2val(THIS->db.config.lora.modem_preset));

        char buf[60];
        sprintf(buf, _("FrequencySlot: %d (%g MHz)"), THIS->db.config.lora.channel_num,
                LoRaPresets::getRadioFreq(THIS->db.config.lora.region, THIS->db.config.lora.modem_preset,
                                          THIS->db.config.lora.channel_num));
        lv_label_set_text(objects.frequency_slot_label, buf);

        uint32_t numChannels = LoRaPresets::getNumChannels(THIS->db.config.lora.region, THIS->db.config.lora.modem_preset);
        lv_slider_set_range(objects.frequency_slot_slider, 1, numChannels);
        lv_slider_set_value(objects.frequency_slot_slider, THIS->db.config.lora.channel_num, LV_ANIM_OFF);

        lv_obj_clear_flag(objects.settings_modem_preset_panel, LV_OBJ_FLAG_HIDDEN);
        lv_group_focus_obj(objects.settings_modem_preset_dropdown);
        THIS->disablePanel(objects.controller_panel);
    }
}

void TFTView_320x240::ui_event_wifi_button(lv_event_t *e)
{
    lv_event_code_t event_code = lv_event_get_code(e);
    if (event_code == LV_EVENT_CLICKED && THIS->db.config.has_network && THIS->activeSettings == eNone) {
        lv_textarea_set_text(objects.settings_wifi_ssid_textarea, THIS->db.config.network.wifi_ssid);
        lv_textarea_set_text(objects.settings_wifi_password_textarea, THIS->db.config.network.wifi_psk);
        lv_obj_clear_flag(objects.settings_wifi_panel, LV_OBJ_FLAG_HIDDEN);
        lv_group_focus_obj(objects.settings_wifi_ssid_textarea);
        THIS->disablePanel(objects.controller_panel);
        THIS->disablePanel(objects.tab_page_basic_settings);
        THIS->activeSettings = eWifi;
    }
}

void TFTView_320x240::ui_event_language_button(lv_event_t *e)
{
    lv_event_code_t event_code = lv_event_get_code(e);
    if (event_code == LV_EVENT_CLICKED && THIS->activeSettings == eNone) {
        lv_dropdown_set_selected(objects.settings_language_dropdown, THIS->language2val(THIS->db.uiConfig.language));
        lv_obj_clear_flag(objects.settings_language_panel, LV_OBJ_FLAG_HIDDEN);
        lv_group_focus_obj(objects.settings_language_dropdown);
        THIS->disablePanel(objects.controller_panel);
        THIS->disablePanel(objects.tab_page_basic_settings);
        THIS->activeSettings = eLanguage;
    }
}

void TFTView_320x240::ui_event_channel_button(lv_event_t *e)
{
    lv_event_code_t event_code = lv_event_get_code(e);
    if (event_code == LV_EVENT_CLICKED && THIS->activeSettings == eNone) {
        // primary channel is not necessarily channel[0], setup ui with primary on top
        int pos = 1;
        for (int i = 0; i < c_max_channels; i++) {
            meshtastic_Channel &ch = THIS->db.channel[i];
            if (ch.has_settings && ch.role != meshtastic_Channel_Role_DISABLED) {
                const char *channelName = ch.settings.name;
                if (ch.settings.name[0] == '\0' && ch.settings.psk.size == 1 && ch.settings.psk.bytes[0] == 0x01) {
                    channelName = LoRaPresets::modemPresetToString(THIS->db.config.lora.modem_preset);
                }
                if (ch.role == meshtastic_Channel_Role_PRIMARY) {
                    THIS->ch_label[0]->user_data = (void *)i;
                    lv_label_set_text(THIS->ch_label[0], channelName);
                } else {
                    THIS->ch_label[pos]->user_data = (void *)i;
                    lv_label_set_text(THIS->ch_label[pos++], channelName);
                }
            }
        }
        for (int i = pos; i < c_max_channels; i++) {
            THIS->ch_label[i]->user_data = (void *)-1;
            lv_label_set_text(THIS->ch_label[i], _("<unset>"));
        }
        lv_obj_clear_flag(objects.settings_channel_panel, LV_OBJ_FLAG_HIDDEN);
        lv_group_focus_obj(objects.settings_channel0_button);
        THIS->disablePanel(objects.controller_panel);
        THIS->disablePanel(objects.tab_page_basic_settings);
        THIS->activeSettings = eChannel;

        // create scratch channels to store temporary changes until cancelled or applied
        THIS->channel_scratch = new meshtastic_Channel[c_max_channels];
        for (int i = 0; i < c_max_channels; i++) {
            THIS->channel_scratch[i] = THIS->db.channel[i];
        }
    }
}

void TFTView_320x240::ui_event_brightness_button(lv_event_t *e)
{
    lv_event_code_t event_code = lv_event_get_code(e);
    if (event_code == LV_EVENT_CLICKED && THIS->activeSettings == eNone) {
        char buf[20];
        uint32_t brightness = round(THIS->db.uiConfig.screen_brightness * 100.0 / 255.0);
        lv_snprintf(buf, sizeof(buf), _("Brightness: %d%%"), brightness);
        lv_label_set_text(objects.settings_brightness_label, buf);
        lv_slider_set_value(objects.brightness_slider, brightness, LV_ANIM_OFF);
        lv_obj_clear_flag(objects.settings_brightness_panel, LV_OBJ_FLAG_HIDDEN);
        lv_group_focus_obj(objects.brightness_slider);
        THIS->disablePanel(objects.controller_panel);
        THIS->disablePanel(objects.tab_page_basic_settings);
        THIS->activeSettings = eScreenBrightness;
    }
}

void TFTView_320x240::ui_event_theme_button(lv_event_t *e)
{
    lv_event_code_t event_code = lv_event_get_code(e);
    if (event_code == LV_EVENT_CLICKED && THIS->activeSettings == eNone) {
        lv_dropdown_set_selected(objects.settings_theme_dropdown, THIS->db.uiConfig.theme);
        lv_obj_clear_flag(objects.settings_theme_panel, LV_OBJ_FLAG_HIDDEN);
        lv_group_focus_obj(objects.settings_theme_dropdown);
        THIS->disablePanel(objects.controller_panel);
        THIS->disablePanel(objects.tab_page_basic_settings);
        THIS->activeSettings = eTheme;
    }
}

void TFTView_320x240::ui_event_calibration_button(lv_event_t *e)
{
    lv_event_code_t event_code = lv_event_get_code(e);
    if (event_code == LV_EVENT_CLICKED) {
        lv_screen_load_anim(objects.calibration_screen, LV_SCR_LOAD_ANIM_NONE, 0, 0, false);
    }
}

void TFTView_320x240::ui_event_timeout_button(lv_event_t *e)
{
    lv_event_code_t event_code = lv_event_get_code(e);
    if (event_code == LV_EVENT_CLICKED && THIS->activeSettings == eNone) {
        uint32_t timeout = THIS->db.uiConfig.screen_timeout;
        char buf[32];
        if (timeout == 0)
            lv_snprintf(buf, sizeof(buf), _("Timeout: off"));
        else
            lv_snprintf(buf, sizeof(buf), _("Timeout: %ds"), timeout);
        lv_label_set_text(objects.settings_screen_timeout_label, buf);
        lv_obj_clear_flag(objects.settings_screen_timeout_panel, LV_OBJ_FLAG_HIDDEN);
        lv_slider_set_value(objects.screen_timeout_slider, timeout, LV_ANIM_OFF);
        lv_group_focus_obj(objects.screen_timeout_slider);
        THIS->disablePanel(objects.controller_panel);
        THIS->disablePanel(objects.tab_page_basic_settings);
        THIS->activeSettings = eScreenTimeout;
    }
}

void TFTView_320x240::ui_event_screen_lock_button(lv_event_t *e)
{
    lv_event_code_t event_code = lv_event_get_code(e);
    if (event_code == LV_EVENT_CLICKED && THIS->activeSettings == eNone) {
        char buf[10];
        lv_snprintf(buf, 7, "%06d", THIS->db.uiConfig.pin_code);
        lv_textarea_set_text(objects.settings_screen_lock_password_textarea, buf);
        if (THIS->db.uiConfig.screen_lock) {
            lv_obj_add_state(objects.settings_screen_lock_switch, LV_STATE_CHECKED);
        } else {
            lv_obj_remove_state(objects.settings_screen_lock_switch, LV_STATE_CHECKED);
        }
        if (THIS->db.uiConfig.settings_lock) {
            lv_obj_add_state(objects.settings_settings_lock_switch, LV_STATE_CHECKED);
        } else {
            lv_obj_remove_state(objects.settings_settings_lock_switch, LV_STATE_CHECKED);
        }

        lv_obj_clear_flag(objects.settings_screen_lock_panel, LV_OBJ_FLAG_HIDDEN);
        lv_group_focus_obj(objects.settings_screen_lock_switch);
        THIS->disablePanel(objects.controller_panel);
        THIS->disablePanel(objects.tab_page_basic_settings);
        THIS->activeSettings = eScreenLock;
    }
}

void TFTView_320x240::ui_event_input_button(lv_event_t *e)
{
    lv_event_code_t event_code = lv_event_get_code(e);
    if (event_code == LV_EVENT_CLICKED && THIS->activeSettings == eNone) {
        std::vector<std::string> ptr_events = THIS->inputdriver->getPointerDevices();
        std::string ptr_dropdown = _("none");
        for (std::string &s : ptr_events) {
            ptr_dropdown += '\n' + s;
        }
        lv_dropdown_set_options(objects.settings_mouse_input_dropdown, ptr_dropdown.c_str());
        std::string current_ptr = THIS->inputdriver->getCurrentPointerDevice();
        uint32_t ptrOption = lv_dropdown_get_option_index(objects.settings_mouse_input_dropdown, current_ptr.c_str());
        lv_dropdown_set_selected(objects.settings_mouse_input_dropdown, ptrOption);

        std::vector<std::string> kbd_events = THIS->inputdriver->getKeyboardDevices();
        std::string kbd_dropdown = _("none");
        for (std::string &s : kbd_events) {
            kbd_dropdown += '\n' + s;
        }
        lv_dropdown_set_options(objects.settings_keyboard_input_dropdown, kbd_dropdown.c_str());
        std::string current_kbd = THIS->inputdriver->getCurrentKeyboardDevice();
        uint32_t kbdOption = lv_dropdown_get_option_index(objects.settings_keyboard_input_dropdown, current_kbd.c_str());
        lv_dropdown_set_selected(objects.settings_keyboard_input_dropdown, kbdOption);

        lv_dropdown_get_selected_str(objects.settings_keyboard_input_dropdown, THIS->old_val1_scratch, sizeof(old_val1_scratch));
        lv_dropdown_get_selected_str(objects.settings_mouse_input_dropdown, THIS->old_val2_scratch, sizeof(old_val2_scratch));

        lv_obj_clear_flag(objects.settings_input_control_panel, LV_OBJ_FLAG_HIDDEN);
        lv_group_focus_obj(objects.settings_mouse_input_dropdown);
        THIS->disablePanel(objects.controller_panel);
        THIS->disablePanel(objects.tab_page_basic_settings);
        THIS->activeSettings = eInputControl;
    }
}

void TFTView_320x240::ui_event_alert_button(lv_event_t *e)
{
    lv_event_code_t event_code = lv_event_get_code(e);
    if (event_code == LV_EVENT_CLICKED && THIS->activeSettings == eNone && THIS->db.module_config.has_external_notification) {
        bool alert_enabled = THIS->db.module_config.external_notification.alert_message_buzzer &&
                             THIS->db.module_config.external_notification.enabled && !THIS->db.silent;
        if (alert_enabled) {
            lv_obj_add_state(objects.settings_alert_buzzer_switch, LV_STATE_CHECKED);
        } else {
            lv_obj_remove_state(objects.settings_alert_buzzer_switch, LV_STATE_CHECKED);
        }
        // populate dropdown
        if (lv_dropdown_get_option_count(objects.settings_ringtone_dropdown) <= 1) {
            for (int i = 2; i < numRingtones; i++) {
                lv_dropdown_add_option(objects.settings_ringtone_dropdown, ringtone[i].name, i);
            }
        }

        lv_dropdown_set_selected(objects.settings_ringtone_dropdown, THIS->db.uiConfig.ring_tone_id - 1);
        lv_obj_clear_flag(objects.settings_alert_buzzer_panel, LV_OBJ_FLAG_HIDDEN);
        lv_group_focus_obj(objects.settings_alert_buzzer_switch);
        THIS->disablePanel(objects.controller_panel);
        THIS->disablePanel(objects.tab_page_basic_settings);
        THIS->activeSettings = eAlertBuzzer;
    }
}

// backup & restore
void TFTView_320x240::ui_event_backup_button(lv_event_t *e)
{
    lv_event_code_t event_code = lv_event_get_code(e);
    if (event_code == LV_EVENT_CLICKED && THIS->activeSettings == eNone) {
        lv_obj_clear_flag(objects.settings_backup_restore_panel, LV_OBJ_FLAG_HIDDEN);
        lv_group_focus_obj(objects.settings_backup_restore_dropdown);
        THIS->disablePanel(objects.controller_panel);
        THIS->disablePanel(objects.tab_page_basic_settings);
        THIS->activeSettings = eBackupRestore;
    }
}

// configuration reset
void TFTView_320x240::ui_event_reset_button(lv_event_t *e)
{
    lv_event_code_t event_code = lv_event_get_code(e);
    if (event_code == LV_EVENT_CLICKED && THIS->activeSettings == eNone) {
        lv_obj_clear_flag(objects.settings_reset_panel, LV_OBJ_FLAG_HIDDEN);
        lv_group_focus_obj(objects.settings_reset_dropdown);
        THIS->disablePanel(objects.controller_panel);
        THIS->disablePanel(objects.tab_page_basic_settings);
        THIS->activeSettings = eReset;
    }
}

// reboot / shutdown
void TFTView_320x240::ui_event_reboot_button(lv_event_t *e)
{
    lv_event_code_t event_code = lv_event_get_code(e);
    if (event_code == LV_EVENT_CLICKED && THIS->activeSettings == eNone) {
        lv_obj_remove_flag(objects.boot_logo_button, LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_flag(objects.bluetooth_button, LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_flag(objects.boot_logo_arc, LV_OBJ_FLAG_HIDDEN);
        lv_screen_load_anim(objects.boot_screen, LV_SCR_LOAD_ANIM_FADE_IN, 1000, 0, false);
        lv_obj_clear_flag(objects.reboot_panel, LV_OBJ_FLAG_HIDDEN);
        lv_group_focus_obj(objects.cancel_reboot_button);
        THIS->disablePanel(objects.controller_panel);
        THIS->disablePanel(objects.tab_page_basic_settings);
        THIS->activeSettings = eReboot;
    }
}

void TFTView_320x240::ui_event_about_button(lv_event_t *e)
{
    lv_event_code_t event_code = lv_event_get_code(e);
    if (event_code == LV_EVENT_CLICKED && THIS->activeSettings == eNone) {
        THIS->ui_set_active(objects.settings_button, objects.settings_about_panel, objects.top_about_panel);
    }
}

void TFTView_320x240::ui_event_device_reboot_button(lv_event_t *e)
{
    lv_event_code_t event_code = lv_event_get_code(e);
    if (event_code == LV_EVENT_CLICKED) {
        THIS->controller->requestReboot(5, THIS->ownNode);
        lv_screen_load_anim(objects.blank_screen, LV_SCR_LOAD_ANIM_FADE_OUT, 4000, 1000, false);
        lv_obj_add_flag(objects.reboot_panel, LV_OBJ_FLAG_HIDDEN);
        if (THIS->controller->isStandalone()) {
            lv_timer_create(timer_event_reboot, 4000, NULL);
        }
    }
}

void TFTView_320x240::ui_event_device_progmode_button(lv_event_t *e)
{
    static bool ignoreClicked = false;
    lv_event_code_t event_code = lv_event_get_code(e);
    if (event_code == LV_EVENT_CLICKED) {
        if (ignoreClicked) { // prevent long press to enter this setting
            ignoreClicked = false;
            return;
        }

        meshtastic_Config_NetworkConfig &network = THIS->db.config.network;
        if (network.wifi_enabled) {
            network.wifi_enabled = false;
            THIS->controller->sendConfig(meshtastic_Config_NetworkConfig{network});
        }
        meshtastic_Config_BluetoothConfig &bluetooth = THIS->db.config.bluetooth;
        bluetooth.mode = meshtastic_Config_BluetoothConfig_PairingMode_FIXED_PIN;
        bluetooth.fixed_pin = random(100000, 999999);
        bluetooth.enabled = true;
        THIS->controller->sendConfig(meshtastic_Config_BluetoothConfig{bluetooth}, THIS->ownNode);
        lv_screen_load_anim(objects.blank_screen, LV_SCR_LOAD_ANIM_FADE_OUT, 4000, 1000, false);
        lv_obj_add_flag(objects.reboot_panel, LV_OBJ_FLAG_HIDDEN);
    } else if (event_code == LV_EVENT_LONG_PRESSED) {
        if (!THIS->controller->isStandalone()) {
#if defined(HAS_SCREEN) && HAS_SCREEN == 1
            ignoreClicked = true;
            // open dialog
            lv_obj_remove_flag(objects.settings_reboot_panel, LV_OBJ_FLAG_HIDDEN);
            lv_group_focus_obj(objects.settings_reboot_panel);
            THIS->activeSettings = eDisplayMode;
#endif
        }
    }
}

void TFTView_320x240::ui_event_device_shutdown_button(lv_event_t *e)
{
    lv_event_code_t event_code = lv_event_get_code(e);
    if (event_code == LV_EVENT_CLICKED) {
        THIS->controller->requestShutdown(5, THIS->ownNode);
        lv_screen_load_anim(objects.blank_screen, LV_SCR_LOAD_ANIM_FADE_OUT, 4000, 1000, false);
        lv_obj_add_flag(objects.reboot_panel, LV_OBJ_FLAG_HIDDEN);
        if (THIS->controller->isStandalone()) {
            lv_timer_create(timer_event_shutdown, 4000, NULL);
        }
    }
}

void TFTView_320x240::ui_event_device_cancel_button(lv_event_t *e)
{
    lv_event_code_t event_code = lv_event_get_code(e);
    if (event_code == LV_EVENT_CLICKED) {
        lv_screen_load_anim(objects.main_screen, LV_SCR_LOAD_ANIM_NONE, 0, 0, false);
        lv_obj_add_flag(objects.reboot_panel, LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_flag(objects.settings_reboot_panel, LV_OBJ_FLAG_HIDDEN);
        THIS->enablePanel(objects.controller_panel);
        THIS->enablePanel(objects.tab_page_basic_settings);
        lv_group_focus_obj(objects.basic_settings_reboot_button);
        THIS->activeSettings = eNone;
    }
}

void TFTView_320x240::ui_event_modify_channel(lv_event_t *e)
{
    static bool ignoreClicked = false;
    lv_event_code_t event_code = lv_event_get_code(e);
    if (event_code == LV_EVENT_CLICKED && THIS->activeSettings == eChannel) {
        if (ignoreClicked) { // prevent long press to enter this setting
            ignoreClicked = false;
            return;
        }
        uint32_t btn_id = (unsigned long)e->user_data;
        int8_t ch = (signed long)THIS->ch_label[btn_id]->user_data;
        if (ch != -1) {
            meshtastic_ChannelSettings_psk_t &psk = THIS->channel_scratch[ch].settings.psk;
            std::string base64 = THIS->pskToBase64(psk.bytes, psk.size);
            lv_textarea_set_text(objects.settings_modify_channel_psk_textarea, base64.c_str());
            lv_textarea_set_text(objects.settings_modify_channel_name_textarea, THIS->channel_scratch[ch].settings.name);
            objects.settings_modify_channel_name_textarea->user_data = (void *)btn_id;
        } else {
            for (int i = 0; i < c_max_channels; i++) {
                if (THIS->channel_scratch[i].role == meshtastic_Channel_Role_DISABLED) {
                    // the first created channel is PRIMARY
                    bool found = false;
                    for (int j = 0; j < c_max_channels; j++) {
                        if (THIS->channel_scratch[j].role == meshtastic_Channel_Role_PRIMARY) {
                            found = true;
                            break;
                        }
                    }
                    if (!found) {
                        THIS->channel_scratch[i].role = meshtastic_Channel_Role_PRIMARY;
                        if (i == 0) {
                            btn_id = 0; // place on top
                        } else {
                            // FIXME: swap ids as in long press
                            ILOG_ERROR("node does not have primary channel!");
                        }
                    } else
                        THIS->channel_scratch[i].role = meshtastic_Channel_Role_SECONDARY;

                    lv_textarea_set_text(objects.settings_modify_channel_psk_textarea, "");
                    lv_textarea_set_text(objects.settings_modify_channel_name_textarea, "");
                    THIS->ch_label[btn_id]->user_data = (void *)i;
                    objects.settings_modify_channel_name_textarea->user_data = (void *)btn_id;
                    break;
                }
            }
        }

        THIS->disablePanel(objects.settings_channel_panel);
        lv_obj_clear_flag(objects.settings_modify_channel_panel, LV_OBJ_FLAG_HIDDEN);
        lv_group_focus_obj(objects.settings_modify_channel_name_textarea);
        THIS->activeSettings = eModifyChannel;
    }
#if 0 // TODO: simple swap not allowed: primary channel must be id 0
    else if (event_code == LV_EVENT_LONG_PRESSED && THIS->activeSettings == eChannel) {
        ignoreClicked = true;
        // make channel primary on long press; swap with current primary (role, id and name)
        uint8_t btn_id = (uint8_t)(unsigned long)e->user_data;
        int8_t ch = (signed long)THIS->ch_label[btn_id]->user_data;
        if (btn_id != 0 && ch != -1) {
            int32_t primary_id = (signed long)THIS->ch_label[0]->user_data;
            THIS->channel_scratch[primary_id].role = meshtastic_Channel_Role_SECONDARY;
            THIS->channel_scratch[ch].role = meshtastic_Channel_Role_PRIMARY;
            THIS->ch_label[0]->user_data = (void *)(uint32_t)ch;
            THIS->ch_label[btn_id]->user_data = (void *)primary_id;
            lv_label_set_text(THIS->ch_label[0], THIS->channel_scratch[ch].settings.name);
            lv_label_set_text(THIS->ch_label[btn_id], THIS->channel_scratch[primary_id].settings.name);
        }
    }
#endif
}

void TFTView_320x240::ui_event_generate_psk(lv_event_t *e)
{
    std::string base64 = lv_textarea_get_text(objects.settings_modify_channel_psk_textarea);
    if (base64.size() == 0 || THIS->qr) {
        meshtastic_ChannelSettings_psk_t psk{.size = 32};
        std::mt19937 generator(millis() + psk.bytes[7]); // Mersenne Twister number generator
        for (int i = 0; i < 8; i++) {
            int r = generator();
            memcpy(&psk.bytes[i * 4], &r, 4);
        }
        base64 = THIS->pskToBase64(psk.bytes, psk.size);
        lv_textarea_set_text(objects.settings_modify_channel_psk_textarea, base64.c_str());
    }

    std::string base64Https = base64;
    for (char &c : base64Https) {
        if (c == '+')
            c = '-';
        else if (c == '/')
            c = '_';
        else if (c == '=')
            c = '\0'; // remove paddings at the end of the url
    }
    std::string qr = "https://meshtastic.org/e/#" + base64Https;
    lv_obj_remove_flag(objects.settings_modify_channel_qr_panel, LV_OBJ_FLAG_HIDDEN);
    THIS->qr = THIS->showQrCode(objects.settings_modify_channel_qr_panel, qr.c_str());
    lv_obj_add_state(objects.keyboard_button_3, LV_STATE_DISABLED);
    lv_obj_add_state(objects.keyboard_button_4, LV_STATE_DISABLED);
}

void TFTView_320x240::ui_event_qr_code(lv_event_t *e)
{
    lv_obj_remove_state(objects.keyboard_button_3, LV_STATE_DISABLED);
    lv_obj_remove_state(objects.keyboard_button_4, LV_STATE_DISABLED);
    lv_obj_add_flag(objects.settings_modify_channel_qr_panel, LV_OBJ_FLAG_HIDDEN);
    lv_obj_delete(THIS->qr);
    THIS->qr = nullptr;
}

void TFTView_320x240::ui_event_delete_channel(lv_event_t *e)
{
    lv_textarea_set_text(objects.settings_modify_channel_psk_textarea, "");
    lv_textarea_set_text(objects.settings_modify_channel_name_textarea, "");
}

void TFTView_320x240::ui_event_calibration_screen_loaded(lv_event_t *e)
{
    uint16_t *parameters = (uint16_t *)THIS->db.uiConfig.calibration_data.bytes;
    memset(parameters, 0, 16); // clear all calibration data
    bool done = THIS->displaydriver->calibrate(parameters);
    THIS->db.uiConfig.calibration_data.size = 16;
    char buf[32];
    lv_snprintf(buf, sizeof(buf), _("Screen Calibration: %s"), done ? _("done") : _("default"));
    lv_label_set_text(objects.basic_settings_calibration_label, buf);
    lv_screen_load_anim(objects.main_screen, LV_SCR_LOAD_ANIM_FADE_ON, 200, 0, false);
    THIS->controller->storeUIConfig(THIS->db.uiConfig);
}

void TFTView_320x240::ui_event_pin_screen_button(lv_event_t *e)
{
    lv_event_code_t event_code = lv_event_get_code(e);
    if (event_code == LV_EVENT_CLICKED && lv_scr_act() == objects.lock_screen) {
        static const char *hidden[7] = {"o o o o o o", "* o o o o o", "* * o o o o", "* * * o o o",
                                        "* * * * o o", "* * * * * o", "* * * * * *"};
        static char pinEntered[7]{};
        lv_obj_t *obj = (lv_obj_t *)lv_event_get_target(e);
        uint32_t id = lv_buttonmatrix_get_selected_button(obj);
        const char *key = lv_buttonmatrix_get_button_text(obj, id);
        switch (*key) {
        case 'X': {
            pinKeys = 0;
            lv_label_set_text(objects.lock_screen_digits_label, hidden[pinKeys]);
            if (!screenLocked) {
                lv_screen_load_anim(objects.main_screen, LV_SCR_LOAD_ANIM_FADE_IN, 100, 0, false);
            } else {
                // TODO: init screen saver
            }
            break;
        }
        case '0':
        case '1':
        case '2':
        case '3':
        case '4':
        case '5':
        case '6':
        case '7':
        case '8':
        case '9': {
            if (pinKeys < 6) {
                pinEntered[pinKeys++] = *key;
                lv_label_set_text(objects.lock_screen_digits_label, hidden[pinKeys]);

                char buf[10];
                lv_snprintf(buf, 7, "%06d", THIS->db.uiConfig.pin_code);
                if (pinKeys == 6 && strcmp(pinEntered, buf) == 0) {
                    // unlock screen
                    pinKeys = 0;
                    screenLocked = false;
                    lv_obj_clear_flag(objects.tab_page_basic_settings, LV_OBJ_FLAG_HIDDEN);
                    lv_screen_load_anim(objects.main_screen, LV_SCR_LOAD_ANIM_FADE_IN, 100, 0, false);
                    lv_label_set_text(objects.lock_screen_digits_label, hidden[pinKeys]);
                }
            }
            break;
        }
        case 'D': {
            if (pinKeys > 0) {
                pinEntered[--pinKeys] = '\0';
                lv_label_set_text(objects.lock_screen_digits_label, hidden[pinKeys]);
            }
            break;
        }
        default:
            break;
        }
    }
}

void TFTView_320x240::ui_event_backup_restore_radio_button(lv_event_t *e)
{
    lv_event_code_t event_code = lv_event_get_code(e);
    if (event_code == LV_EVENT_CLICKED) {
        lv_obj_remove_state(objects.settings_backup_checkbox, LV_STATE_CHECKED);
        lv_obj_remove_state(objects.settings_restore_checkbox, LV_STATE_CHECKED);
        lv_obj_add_state(lv_event_get_target_obj(e), LV_STATE_CHECKED);
    }
}

void TFTView_320x240::ui_event_zoomSlider(lv_event_t *e)
{
    THIS->map->setZoom(lv_slider_get_value(objects.zoom_slider));
    THIS->updateLocationMap(THIS->map->getObjectsOnMap());
}

void TFTView_320x240::ui_event_zoomIn(lv_event_t *e)
{
    THIS->map->setZoom(MapTileSettings::getZoomLevel() + 1);
    THIS->updateLocationMap(THIS->map->getObjectsOnMap());
}

void TFTView_320x240::ui_event_zoomOut(lv_event_t *e)
{
    THIS->map->setZoom(MapTileSettings::getZoomLevel() - 1);
    THIS->updateLocationMap(THIS->map->getObjectsOnMap());
}

/**
 * Two-finger pinch/spread: one zoom level per PINCH_ZOOM_STEP change of the finger distance
 */
void TFTView_320x240::ui_event_mapPinch(lv_event_t *e)
{
#if LV_USE_GESTURE_RECOGNITION
    static int applied = 0; // levels already zoomed during the ongoing pinch
    lv_indev_gesture_state_t state = lv_event_get_gesture_state(e, LV_INDEV_GESTURE_PINCH);
    float scale = lv_event_get_pinch_scale(e);
    if (!THIS->map || scale <= 0.0f)
        return;

    int levels = (int)floorf(fabsf(logf(scale)) / logf(PINCH_ZOOM_STEP));
    if (scale < 1.0f)
        levels = -levels;

    bool ended = state == LV_INDEV_GESTURE_STATE_ENDED;
#ifdef DEBUG_TOUCH_GESTURE
    ILOG_DEBUG("mapPinch state=%d scale=%.2f levels=%d applied=%d zoom=%d redrawComplete=%d", state, scale, levels, applied,
               MapTileSettings::getZoomLevel(), THIS->map->redrawComplete());
#endif
    if (levels != applied && (ended || THIS->map->redrawComplete())) {
        THIS->map->setZoom(MapTileSettings::getZoomLevel() + levels - applied);
        THIS->updateLocationMap(THIS->map->getObjectsOnMap());
        applied = levels;
    }
    if (ended) {
        applied = 0;
        // swallow the click the release would otherwise send to the first finger's object
        lv_indev_reset((lv_indev_t *)lv_event_get_param(e), NULL);
    }
#endif
}

void TFTView_320x240::ui_event_lockGps(lv_event_t *e)
{
    bool gpsLocked = lv_obj_has_state(objects.gps_lock_button, LV_STATE_CHECKED);
    THIS->map->setLocked(gpsLocked);
    THIS->db.uiConfig.map_data.follow_gps = gpsLocked;
    THIS->controller->storeUIConfig(THIS->db.uiConfig);
}

void TFTView_320x240::ui_event_mapBrightnessSlider(lv_event_t *e)
{
    uint32_t br = lv_slider_get_value(objects.map_brightness_slider);
    lv_obj_set_style_bg_color(objects.map_panel, lv_color_make(br, br, br),
                              ((lv_style_selector_t)LV_PART_MAIN | (lv_style_selector_t)LV_STATE_DEFAULT));
    lv_obj_set_style_bg_color(objects.raw_map_panel, lv_color_make(br, br, br),
                              ((lv_style_selector_t)LV_PART_MAIN | (lv_style_selector_t)LV_STATE_DEFAULT));
}

void TFTView_320x240::ui_event_mapContrastSlider(lv_event_t *e)
{
    uint32_t ct = lv_slider_get_value(objects.map_contrast_slider);
    lv_obj_set_style_opa(objects.raw_map_panel, ct, ((lv_style_selector_t)LV_PART_MAIN | (lv_style_selector_t)LV_STATE_DEFAULT));
}

void TFTView_320x240::ui_event_map_style_dropdown(lv_event_t *e)
{
    char style[MapTileSettings::TILE_STYLE_SIZE];
    lv_dropdown_get_selected_str(objects.map_style_dropdown, style, sizeof(style));
    if (strcmp(style, THIS->db.uiConfig.map_data.style) != 0) {
        strcpy(THIS->db.uiConfig.map_data.style, style);
        MapTileSettings::setTileStyle(THIS->db.uiConfig.map_data.style);
        std::string url = THIS->setUrlProvider(THIS->db.uiConfig.map_data.style);
        MapTileSettings::setSaveOK(!url.empty()); // enable SD save if .url exists
        THIS->showUrlInputArea(false);
        THIS->controller->storeUIConfig(THIS->db.uiConfig);
        lv_obj_add_flag(objects.map_osd_panel, LV_OBJ_FLAG_HIDDEN);
        THIS->map->forceRedraw();
    } else {
        // copy current url template into textarea for editing
        THIS->showUrlInputArea(true);
        std::string url = sdCard->getUrlProvider(MapTileSettings::getPrefix(), style);
        lv_textarea_set_text(objects.map_url_textarea, url.c_str());
        lv_group_focus_obj(objects.map_url_textarea);
    }
}

void TFTView_320x240::ui_event_map_url_dropdown(lv_event_t *e)
{
    char url[128];
    lv_dropdown_get_selected_str(objects.map_url_dropdown, url, sizeof(url));
    if (strcmp(url, _(URL_UNSET)) == 0) {
        lv_textarea_set_text(objects.map_url_textarea, "");
        lv_obj_set_style_border_color(objects.map_url_textarea, lv_color_hex(0xe0e0e0), LV_PART_MAIN | LV_STATE_DEFAULT);
        THIS->showUrlInputArea(true);
    } else {
        uint32_t urlId = lv_dropdown_get_selected(objects.map_url_dropdown);
        TileProvider::selectTemplate(urlId);
        MapTileSettings::setSaveOK(false);
        lv_obj_add_flag(objects.map_osd_panel, LV_OBJ_FLAG_HIDDEN);
        THIS->attribution(TileProvider::url());
        THIS->map->forceRedraw();
    }
}

/**
 * Check if url template is valid
 */
void TFTView_320x240::ui_event_map_url_textarea(lv_event_t *e)
{
    lv_event_code_t event_code = lv_event_get_code(e);
    if (event_code == LV_EVENT_KEY) {
        uint32_t *key = (uint32_t *)lv_event_get_param(e);
        if (!key || *key != '\r')
            return;
        event_code = LV_EVENT_READY;
    }
    if (event_code == LV_EVENT_READY) {
        std::string url = lv_textarea_get_text(objects.map_url_textarea);
        if (!url.empty()) {
            bool urlOk = (url.find("https://") == 0 || url.find("http://") == 0) && url.find("{x}") != std::string::npos &&
                         url.find("{y}") != std::string::npos && url.find("{z}") != std::string::npos;

            if (urlOk) {
                ILOG_DEBUG("using user url template: %s", url.c_str());
                std::string defaultStyle = "default";
                char style[40];
                lv_dropdown_get_selected_str(objects.map_style_dropdown, style, sizeof(style));
                if (strlen(style) > 0) {
                    defaultStyle = style;
                }
                lv_obj_set_style_border_color(objects.map_url_textarea, colorBlueGreen, LV_PART_MAIN | LV_STATE_DEFAULT);
                int entry = TileProvider::addTemplate("URL: " + defaultStyle, url);
                TileProvider::selectTemplate(entry);
                auto providers = TileProvider::providers();
                lv_dropdown_set_options(objects.map_url_dropdown, providers.c_str());
                lv_dropdown_set_selected(objects.map_url_dropdown, entry);
                if (sdCard) {
                    if (sdCard->setUrlProvider(MapTileSettings::getPrefix(), defaultStyle.c_str(), url.c_str())) {
                        THIS->showUrlInputArea(false);
                        MapTileSettings::setSaveOK(true);
                    } else
                        ILOG_ERROR("failed to write %s/%s/.url: %s", MapTileSettings::getPrefix(), defaultStyle.c_str(),
                                   url.c_str());
                }
                lv_obj_add_flag(objects.map_osd_panel, LV_OBJ_FLAG_HIDDEN);
                lv_obj_add_flag(objects.keyboard, LV_OBJ_FLAG_HIDDEN);
                THIS->map->forceRedraw();
                THIS->attribution(url);
            } else {
                ILOG_WARN("wrong user url: %s", url.c_str());
                lv_obj_set_style_border_color(objects.map_url_textarea, colorRed, LV_PART_MAIN | LV_STATE_DEFAULT);
                MapTileSettings::setSaveOK(false);
            }
        } else {
            if (lv_dropdown_get_option_count(objects.map_url_dropdown) > 0) {
                lv_obj_set_style_border_color(objects.map_url_textarea, lv_color_hex(0xe0e0e0), LV_PART_MAIN | LV_STATE_DEFAULT);
                lv_obj_add_flag(objects.keyboard, LV_OBJ_FLAG_HIDDEN);
                THIS->showUrlInputArea(false);
            }
        }
    }
}

void TFTView_320x240::ui_event_mapNodeButton(lv_event_t *e)
{
#if LV_USE_GESTURE_RECOGNITION
    if (mapDragged)
        return;
#endif
    // navigate to node in node list
    uint32_t nodeNum = (unsigned long)e->user_data;
    ILOG_DEBUG("map node %08x", nodeNum);
    lv_obj_t *panel = THIS->nodes[nodeNum];
    THIS->ui_set_active(objects.nodes_button, objects.nodes_panel, objects.top_nodes_panel);
    lv_obj_scroll_to_view(panel, LV_ANIM_ON);
    if (panel != currentPanel)
        ui_event_NodeButton(e);
}

void TFTView_320x240::showUrlInputArea(bool show)
{
    if (show) {
        lv_obj_remove_flag(objects.map_url_panel, LV_OBJ_FLAG_HIDDEN);
        //        lv_obj_remove_flag(objects.map_url_textarea, LV_OBJ_FLAG_HIDDEN);
        //        lv_obj_remove_flag(objects.keyboard_button_12, LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_flag(objects.map_url_dropdown, LV_OBJ_FLAG_HIDDEN);
    } else {
        lv_obj_add_flag(objects.map_url_panel, LV_OBJ_FLAG_HIDDEN);
        //        lv_obj_add_flag(objects.map_url_textarea, LV_OBJ_FLAG_HIDDEN);
        //        lv_obj_add_flag(objects.keyboard_button_12, LV_OBJ_FLAG_HIDDEN);
        lv_obj_remove_flag(objects.map_url_dropdown, LV_OBJ_FLAG_HIDDEN);
    }
}

void TFTView_320x240::ui_event_chatNodeButton(lv_event_t *e)
{
    uint32_t nodeNum = (unsigned long)e->user_data;
    auto it = THIS->nodes.find(nodeNum);
    if (it != THIS->nodes.end()) {
        lv_obj_t *panel = it->second;
        THIS->ui_set_active(objects.nodes_button, objects.nodes_panel, objects.top_nodes_panel);
        lv_obj_scroll_to_view(panel, LV_ANIM_ON);
        if (panel != currentPanel)
            ui_event_NodeButton(e);
    }
}

// --- shims for the Nodes/Favorites apps (NodesApp.cpp) -------------------------------------------
// Those apps are deliberately independent of MUI, so they reach these two actions through extern "C"
// rather than through this class — the same boundary the firmware bridges use. Both reuse the exact
// navigation MUI already performs for its own buttons, so behaviour cannot drift from the built-in
// paths.

// Envelope button: hand the node to MUI, the way its own chat shortcut does.
extern "C" void tui_open_chat_with(uint32_t nodeNum)
{
    TFTView_320x240::tuiOpenChatWith(nodeNum);
}

void TFTView_320x240::tuiOpenChatWith(uint32_t nodeNum)
{
    if (instance())
        instance()->openChatWithNode(nodeNum);
}

extern "C" void tui_open_channel_chat(uint8_t ch)
{
    TFTView_320x240::tuiOpenChannelChat(ch);
}

void TFTView_320x240::tuiOpenChannelChat(uint8_t ch)
{
    if (instance())
        instance()->openChannelChat(ch);
}

// Pin button: centre OUR Maps app on the node and open it. Deliberately userMap, not MUI's own
// `map` — Jake asked for "our map app".
extern "C" void tui_show_node_on_map(uint32_t nodeNum, int32_t latI, int32_t lonI)
{
    TFTView_320x240::tuiShowOnUserMap(nodeNum, latI, lonI);
}

void TFTView_320x240::tuiShowOnUserMap(uint32_t nodeNum, int32_t latI, int32_t lonI)
{
    if (instance() && (latI || lonI))
        instance()->showNodeOnUserMap(nodeNum, latI, lonI);
}

// Jake: "the message button ... brings you to the node list in the meshtastic app looking at it,
// but could it make a new message conversation with that node instead?"
//
// Yes — and MUI already does exactly this for its own chat rows: showMessages(nodeNum) opens the
// conversation and CREATES the container when there is not one yet (newMessageContainer), so a node
// never messaged before works the same as one you talk to daily. The first version of this only
// scrolled the node list to them, which is a different thing entirely.
//
// ui_set_active is called unconditionally rather than inside showMessages: that function only
// switches panels when MUI happens to have a node panel for this number, and a node we can see but
// it has not built a row for would otherwise leave the user staring at the previous screen.
void TFTView_320x240::openChatWithNode(uint32_t nodeNum)
{
    showMessages(nodeNum);
    ui_set_active(objects.messages_button, objects.messages_panel, objects.top_messages_panel);
    lv_screen_load_anim(objects.main_screen, LV_SCR_LOAD_ANIM_NONE, 0, 0, false);
}

// Jake, 2026-09-18: "request locaton trace route etc on node in fav and list (right arrow on
// each one?) opens sub menu with messagw, map, trace route etc."
//
// Trace route reuses MUI's OWN trace-route screen rather than reimplementing it: set the node
// it works from, then call the two handlers the Meshtastic UI calls itself. currentPanel and
// currentNode are static members of this class, which is what makes that possible without
// touching device-ui internals from outside.
void TFTView_320x240::tuiTraceRoute(uint32_t nodeNum)
{
    auto it = instance()->nodes.find(nodeNum);
    if (it == instance()->nodes.end() || !it->second)
        return; // no panel for this node: the trace-route screen has nothing to work from
    currentPanel = it->second;
    currentNode = nodeNum;
    lv_screen_load_anim(objects.main_screen, LV_SCR_LOAD_ANIM_NONE, 0, 0, false);
    ui_event_trace_route(NULL);       // build + show the panel, aimed at this node
    ui_event_trace_route_start(NULL); // and set it going, so it is one tap not three
}

// Ask a node where it is. The answer arrives as an ordinary position packet and updates the
// node everywhere - the map, the distance on its row - so there is nothing to show here beyond
// confirming that the question went out.
void TFTView_320x240::tuiRequestPosition(uint32_t nodeNum)
{
    TFTView_320x240 *self = instance();
    auto it = self->nodes.find(nodeNum);
    if (it == self->nodes.end() || !it->second)
        return;
    const uint8_t ch = (uint8_t)(unsigned long)it->second->user_data;
    const uint32_t requestId = self->requests.addRequest(nodeNum, ResponseHandler::PositionRequest);
    self->controller->requestPosition(nodeNum, ch, requestId);
}

extern "C" void tui_trace_route(uint32_t nodeNum)
{
    TFTView_320x240::tuiTraceRoute(nodeNum);
}

extern "C" void tui_request_position(uint32_t nodeNum)
{
    TFTView_320x240::tuiRequestPosition(nodeNum);
}

// -----------------------------------------------------------------------------
// The real list of conversations, for the Conversations app.
//
// ⛔ MY FIRST VERSION OF THIS WAS WRONG and Jake caught it the morning after:
// "chats app still doesnt show the actuall conversations i have with individual nodes,
// just the channels."
//
// It scanned MessageStore. MessageStore keeps MESSAGE_HISTORY_LIMIT messages - TWENTY,
// for every channel and every person put together. On a mesh as busy as Jake's, those
// twenty slots are filled with LongFast broadcast traffic within minutes, so every direct
// message had been evicted long before anything asked. The scan was correct and the source
// was useless.
//
// MUI already keeps the thing I actually wanted. `messages` is one container per node you
// have a conversation with, and `chats` is the list panel built from it - both survive a
// reboot, because notifyMessagesRestored() rebuilds them from flash. The chat panel is also
// ordered newest-first (addChat does lv_obj_move_to_index(chatBtn, 0)), so walking its
// children in order gives true conversation recency rather than "when did the radio last
// hear from them", which is a different question.
//
// Lesson worth keeping: when a list comes out empty, check that the SOURCE holds what you
// think it holds before checking the filter.
// -----------------------------------------------------------------------------
int TFTView_320x240::tuiDmConversations(uint32_t *out, int maxN)
{
    TFTView_320x240 *self = instance();
    if (!self || !out || maxN <= 0)
        return 0;
    int n = 0;

    // Preferred: the chat panel, in its own order (most recent conversation first).
    if (objects.chats_panel) {
        const uint32_t cnt = lv_obj_get_child_cnt(objects.chats_panel);
        for (uint32_t i = 0; i < cnt && n < maxN; i++) {
            const lv_obj_t *btn = lv_obj_get_child(objects.chats_panel, i);
            for (const auto &kv : self->chats) {
                if (kv.second != btn)
                    continue;
                // Keys below c_max_channels are channel indices, not node numbers - those
                // are the channel rows, which this app lists separately.
                if (kv.first >= c_max_channels)
                    out[n++] = kv.first;
                break;
            }
        }
    }

    // Fallback: the containers themselves. Covers the case where a conversation exists but
    // its chat row has not been built (restore ordering, or a purged node).
    if (n == 0) {
        for (const auto &kv : self->messages) {
            if (n >= maxN)
                break;
            if (kv.first && kv.second)
                out[n++] = kv.first;
        }
    }
    return n;
}

// The last thing said in a conversation, read straight off the last bubble in its container.
// Structure, from newMessage(nodeNum, container, ch, msg): container -> hiddenPanel -> label.
// The text carries MUI's own timestamp prefix, which is worth keeping in a preview.
bool TFTView_320x240::tuiDmLastText(uint32_t nodeNum, char *out, int outN)
{
    if (!out || outN <= 0)
        return false;
    out[0] = 0;
    TFTView_320x240 *self = instance();
    if (!self)
        return false;
    auto it = self->messages.find(nodeNum);
    if (it == self->messages.end() || !it->second)
        return false;
    lv_obj_t *container = it->second;
    const uint32_t cnt = lv_obj_get_child_cnt(container);
    if (cnt == 0)
        return false;
    lv_obj_t *panel = lv_obj_get_child(container, cnt - 1);
    if (!panel || lv_obj_get_child_cnt(panel) == 0)
        return false;
    lv_obj_t *label = lv_obj_get_child(panel, 0);
    if (!label || !lv_obj_check_type(label, &lv_label_class))
        return false;
    const char *txt = lv_label_get_text(label);
    if (!txt || !*txt)
        return false;
    // ⚠️ THE LABEL IS "timestamp\nmessage", NOT THE MESSAGE. addMessage() builds one label
    // holding both (see timestamp(), which ends its format with a newline), so copying the
    // label verbatim gave every row in the Conversations list a preview reading
    // "26/09/17 18:51..." - the message itself fell off the end of the ellipsis. Seen on the
    // device on 2026-09-19; it looks entirely correct in the source. Skip past the newline.
    // A message with no timestamp (the clock had no fix) has no newline, and is used whole.
    const char *nl = strchr(txt, '\n');
    if (nl && nl[1])
        txt = nl + 1;
    snprintf(out, (size_t)outN, "%s", txt);
    return true;
}

extern "C" int tui_dm_conversations(uint32_t *out, int maxN)
{
    return TFTView_320x240::tuiDmConversations(out, maxN);
}

extern "C" bool tui_dm_last_text(uint32_t nodeNum, char *out, int outN)
{
    return TFTView_320x240::tuiDmLastText(nodeNum, out, outN);
}

// Tapping a channel in the Channels app opens that channel's group conversation.
void TFTView_320x240::openChannelChat(uint8_t ch)
{
    // showMessages(uint8_t) dereferences channel[ch] for the title, so a slot MUI has not built a
    // label for would take the device down. Check before, not after.
    if (ch >= c_max_channels || !channel[ch])
        return;
    showMessages(ch);
    ui_set_active(objects.messages_button, objects.messages_panel, objects.top_group_chat_panel);
    lv_screen_load_anim(objects.main_screen, LV_SCR_LOAD_ANIM_NONE, 0, 0, false);
}

void TFTView_320x240::showNodeOnUserMap(uint32_t nodeNum, int32_t latI, int32_t lonI)
{
    (void)nodeNum;
    openMaps();
    if (userMap)
        userMap->setScrolledPosition(latI * 1e-7, lonI * 1e-7);
}

void TFTView_320x240::ui_event_positionButton(lv_event_t *e)
{
    // navigate to position in map
    lv_obj_t *p = (lv_obj_t *)e->user_data;
    int32_t lat = (long)p->LV_OBJ_IDX(node_pos1_idx)->user_data;
    int32_t lon = (long)p->LV_OBJ_IDX(node_pos2_idx)->user_data;
    if (lat && lon) {
        THIS->ui_set_active(objects.map_button, objects.map_panel, objects.top_map_panel);
        if (!THIS->map) {
            THIS->loadMap();
        }
        THIS->map->setScrolledPosition(lat * 1e-7, lon * 1e-7);
    }
}

void TFTView_320x240::ui_screen_event_cb(lv_event_t *e)
{
    if (THIS->activePanel == objects.map_panel) {
#if LV_USE_GESTURE_RECOGNITION
        // the indev's gesture type is sticky; only an attached recognizer marks a multi-touch event
        for (int type = LV_INDEV_GESTURE_PINCH; type < LV_INDEV_GESTURE_CNT; type++) {
            if (lv_event_get_gesture_state(e, (lv_indev_gesture_type_t)type) != LV_INDEV_GESTURE_STATE_NONE) {
                if (type == LV_INDEV_GESTURE_PINCH)
                    ui_event_mapPinch(e);
                return;
            }
        }
        return; // one-finger swipes are handled continuously by ui_event_mapDrag
#endif
        lv_dir_t dir = lv_indev_get_gesture_dir(lv_indev_active());
        switch (dir) {
        case LV_DIR_LEFT:
            e->user_data = (void *)6;
            break;
        case LV_DIR_RIGHT:
            e->user_data = (void *)4;
            break;
        case LV_DIR_TOP:
            e->user_data = (void *)2;
            break;
        case LV_DIR_BOTTOM:
            e->user_data = (void *)8;
            break;
        default:
            break;
        }
        ILOG_DEBUG("gesture: %d", (uint16_t)dir);
        THIS->ui_event_arrow(e);
    }
}

void TFTView_320x240::ui_event_arrow(lv_event_t *e)
{
    if (THIS->map && THIS->map->redrawComplete()) {
        uint16_t deltaX = 0;
        uint16_t deltaY = 0;
        ScrollDirection direction = (ScrollDirection)(unsigned long)e->user_data;
        switch (direction) {
        case scrollDownLeft:
            deltaX = 1;
            deltaY = -1;
            break;
        case scrollDown:
            deltaX = 0;
            deltaY = -1;
            break;
        case scrollDownRight:
            deltaX = -1;
            deltaY = -1;
            break;
        case scrollLeft:
            deltaX = 1;
            deltaY = 0;
            break;
        case scrollRight:
            deltaX = -1;
            deltaY = 0;
            break;
        case scrollUpLeft:
            deltaX = 1;
            deltaY = 1;
            break;
        case scrollUp:
            deltaX = 0;
            deltaY = 1;
            break;
        case scrollUpRight:
            deltaX = -1;
            deltaY = 1;
            break;
        default:
            break;
        };
        if (!THIS->map->scroll(deltaX, deltaY))
            THIS->map->forceRedraw();
    }
    THIS->updateLocationMap(THIS->map->getObjectsOnMap());
}

/**
 * Pan the map in steps while a finger drags over it
 */
void TFTView_320x240::ui_event_mapDrag(lv_event_t *e)
{
#if LV_USE_GESTURE_RECOGNITION
    static lv_point_t acc = {0, 0};
    lv_indev_t *indev = lv_indev_active();
    if (lv_event_get_code(e) == LV_EVENT_PRESSED) {
        acc = {0, 0};
        mapDragged = false;
        return;
    }
    if (THIS->activePanel != objects.map_panel || !THIS->map || !indev)
        return;

    lv_area_t area;
    lv_point_t point, vect;
    lv_obj_get_coords(objects.raw_map_panel, &area);
    lv_indev_get_point(indev, &point);
    if (!lv_area_is_point_on(&area, &point, 0))
        return;

    int32_t tileSize = MapTileSettings::getTileSize();
    int32_t stepX = LV_MIN(lv_area_get_width(&area) / MAP_DRAG_FRACTION, tileSize);
    int32_t stepY = LV_MIN(lv_area_get_height(&area) / MAP_DRAG_FRACTION, tileSize);
    lv_indev_get_vect(indev, &vect);
    // bounded so the map does not keep moving after the finger stopped while redraws lag behind
    acc.x = LV_CLAMP(-2 * stepX, acc.x + vect.x, 2 * stepX);
    acc.y = LV_CLAMP(-2 * stepY, acc.y + vect.y, 2 * stepY);

    int16_t dx = acc.x >= stepX ? 1 : (acc.x <= -stepX ? -1 : 0);
    int16_t dy = acc.y >= stepY ? 1 : (acc.y <= -stepY ? -1 : 0);
    if ((dx || dy) && THIS->map->redrawComplete()) {
        // one axis per call: scroll() rejects the whole request when either axis is at the map edge
        bool scrolled = false;
        if (dx) {
            if (THIS->map->scroll(dx, 0, MAP_DRAG_FRACTION)) {
                acc.x -= dx * stepX;
                scrolled = true;
            } else {
                acc.x = 0;
            }
        }
        if (dy && !scrolled) {
            if (THIS->map->scroll(0, dy, MAP_DRAG_FRACTION)) {
                acc.y -= dy * stepY;
                scrolled = true;
            } else {
                acc.y = 0;
            }
        }
        mapDragged = true;
        if (scrolled)
            THIS->updateLocationMap(THIS->map->getObjectsOnMap());
        else
            THIS->map->forceRedraw();
    }
#endif
}

void TFTView_320x240::ui_event_navHome(lv_event_t *e)
{
    static bool ignoreClicked = false;
    lv_event_code_t event_code = lv_event_get_code(e);
    if (event_code == LV_EVENT_CLICKED) {
        if (ignoreClicked) { // prevent long press to enter this setting
            ignoreClicked = false;
            return;
        }
        THIS->map->moveHome();
    } else if (event_code == LV_EVENT_LONG_PRESSED) {
        ignoreClicked = true;
        float lat, lon;
        THIS->map->setHomePosition();
        THIS->map->getHomeLocation(lat, lon);

        int32_t ilat = lat * 1e7f;
        int32_t ilon = lon * 1e7f;
        THIS->db.uiConfig.has_map_data = true;
        THIS->db.uiConfig.map_data.has_home = true;
        THIS->db.uiConfig.map_data.home.latitude = ilat;
        THIS->db.uiConfig.map_data.home.longitude = ilon;
        THIS->db.uiConfig.map_data.home.zoom = MapTileSettings::getZoomLevel();
        THIS->controller->storeUIConfig(THIS->db.uiConfig);

        meshtastic_Config_PositionConfig &position = THIS->db.config.position;
        if (position.fixed_position) {
            THIS->updatePosition(THIS->ownNode, ilat, ilon, 0, 0, 0);
            if (position.gps_mode != meshtastic_Config_PositionConfig_GpsMode_NOT_PRESENT) {
                // grey out text to indicate it's a fixed position vs. actual GPS position
                Themes::recolorText(objects.home_location_label, false);
                THIS->controller->sendConfig(meshtastic_Position{.latitude_i = ilat,
                                                                 .longitude_i = ilon,
                                                                 .time = uint32_t(VALID_TIME(THIS->actTime) ? THIS->actTime : 0),
                                                                 .location_source = meshtastic_Position_LocSource_LOC_MANUAL});
            }
        }
    }
}

void TFTView_320x240::loadMap(void)
{
    if (!map) {
        // the tile service must exist only ONCE (its ctor registers an LVGL fs driver),
        // and is shared with the Maps app's own MapPanel — see sharedTileService()
#if LV_USE_FS_ARDUINO_SD
        map = new MapPanel(objects.raw_map_panel);
#elif defined(SENSECAP_INDICATOR)
        // tiles live on the SD card behind the RP2040, fetched chunk-wise over the interdevice link
        auto tileService = new RemoteSDService();
        map = new MapPanel(objects.raw_map_panel, new PMTileService(tileService, new RemoteMapFileSystem()));
        map->setBackupService(new AsyncTileService(new URLService(
            [tileService](const char *name, void *img, size_t len) { return tileService->save(name, img, len); })));
#elif defined(HAS_SD_MMC) || defined(SDCARD_SHARE_SPI)
#if defined(HAS_SD_MMC) && defined(CONFIG_IDF_TARGET_ESP32P4)
        auto tileService = new SDMMCCardService();
#else
        auto tileService = new SDCardService();
#endif
        map = new MapPanel(objects.raw_map_panel, new PMTileService(tileService, new SDMapFileSystem()));
#if !defined(CONFIG_IDF_TARGET_ESP32P4) // requires esp-hosted networking for wifi
        map->setBackupService(new AsyncTileService(new URLService(
            [tileService](const char *name, void *img, size_t len) { return tileService->save(name, img, len); })));
#endif
#elif defined(CONFIG_IDF_TARGET_ESP32P4)
        map = new MapPanel(objects.raw_map_panel, nullptr);
#elif defined(HAS_SDCARD)
        // T-UI: ONE SdFatService for the whole firmware (its ctor registers an LVGL fs driver); the Maps app
        // shares it - see sharedTileService().
        ITileService *tileService = sharedTileService();
        map = new MapPanel(objects.raw_map_panel, new PMTileService(tileService, new SdFatMapFileSystem()));
        map->setBackupService(new AsyncTileService(new URLService(
            [tileService](const char *name, void *img, size_t len) { return tileService->save(name, img, len); })));
#elif defined(ARCH_PORTDUINO)
        auto tileService = new SDCardService();
        map = new MapPanel(objects.raw_map_panel,
                           new PMTileService(tileService, new SDMapFileSystem())); // TODO: LinuxFileSystemService
        map->setBackupService(new AsyncTileService(new CURLService(
            [tileService](const char *name, void *img, size_t len) { return tileService->save(name, img, len); })));
#else
        map = new MapPanel(objects.raw_map_panel, new AsyncTileService(new URLService()));
#endif
        map->setHomeLocationImage(objects.home_location_image);
        lv_obj_add_flag(objects.home_location_image, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_add_event_cb(objects.home_location_image, ui_event_mapNodeButton, LV_EVENT_CLICKED, (void *)ownNode);

        // Leaving the Meshtastic screen (to the launcher or one of our apps)? Drop the
        // mesh map's tiles to free RAM; the pump rebuilds them when it's back on screen.
        lv_obj_add_event_cb(
            objects.main_screen,
            [](lv_event_t *) {
                if (THIS->map)
                    THIS->map->releaseTiles();
            },
            LV_EVENT_SCREEN_UNLOADED, NULL);

        // center map to GPS > home > other nodes > default location
        if (db.config.position.gps_mode != meshtastic_Config_PositionConfig_GpsMode_NOT_PRESENT) {
            map->setGpsPositionImage(objects.gps_position_image);
            lv_obj_clear_flag(objects.gps_position_image, LV_OBJ_FLAG_HIDDEN);
        } else {
            lv_obj_add_flag(objects.gps_position_image, LV_OBJ_FLAG_HIDDEN);
            lv_obj_add_flag(objects.gps_lock_button, LV_OBJ_FLAG_HIDDEN);
        }
        if (hasPosition) {
            if (db.uiConfig.map_data.has_home) {
                map->setHomeLocation(db.uiConfig.map_data.home.latitude * 1e-7, db.uiConfig.map_data.home.longitude * 1e-7);
                map->setZoom(db.uiConfig.map_data.home.zoom);
            } else {
                map->setHomeLocation(myLatitude * 1e-7, myLongitude * 1e-7);
                map->setZoom(13);
            }
            map->setGpsPosition(myLatitude * 1e-7, myLongitude * 1e-7);
        } else if (db.uiConfig.map_data.has_home) {
            map->setHomeLocation(db.uiConfig.map_data.home.latitude * 1e-7, db.uiConfig.map_data.home.longitude * 1e-7);
            map->setZoom(db.uiConfig.map_data.home.zoom);
        } else if (nodeObjects.size() >= 1) {
            // no gps, no saved position then center the home location among other available nodes
            std::vector<int32_t> sortedLat;
            std::vector<int32_t> sortedLon;
            sortedLat.reserve(nodeObjects.size());
            sortedLon.reserve(nodeObjects.size());
            for (auto it : nodeObjects) {
                lv_obj_t *p = nodes[it.first];
                int32_t lat = (long)p->LV_OBJ_IDX(node_pos1_idx)->user_data;
                int32_t lon = (long)p->LV_OBJ_IDX(node_pos2_idx)->user_data;
                if (lat && lon) {
                    sortedLat.push_back(lat);
                    sortedLon.push_back(lon);
                }
            }
            std::sort(sortedLat.begin(), sortedLat.end());
            std::sort(sortedLon.begin(), sortedLon.end());
            int64_t latcenter = 0;
            int64_t loncenter = 0;
            int32_t count = 0;
            // select just the closest 60% of nodes, ignore the rest
            int pp = 100 / 20;
            for (int i = sortedLat.size() / pp; i < pp * sortedLat.size() / pp; i++) {
                latcenter += sortedLat[i];
                loncenter += sortedLon[i];
                count++;
            }
            latcenter /= count;
            loncenter /= count;
            map->setHomeLocation(latcenter * 1e-7, loncenter * 1e-7);

            // calculate optimal zoom factor to fit in all nodes of this range
            lv_obj_update_layout(objects.raw_map_panel);
            float rangeDeg = 1e-7 * (sortedLon[(pp - 1) * sortedLon.size() / pp] - sortedLon[sortedLon.size() / pp]);
            float distanceKm = abs(rangeDeg * 111.32 * cos(1e-7 * sortedLat[sortedLat.size() / 2]));
            uint32_t zoom = sqrt(156.543034f / distanceKm * abs(cos(1e-7 * sortedLat[sortedLat.size() / 2])) * 256) + 1;
            map->setZoom(zoom);
        } else {
            // use default location @theBigBentern
            map->setZoom(3);
        }

        if (db.uiConfig.map_data.follow_gps) {
            lv_obj_set_state(objects.gps_lock_button, LV_STATE_CHECKED, true);
            map->setLocked(true);
        }

        // finally add all node images to the map
        if (!nodeObjects.empty()) {
            for (auto it : nodeObjects) {
                lv_obj_t *p = nodes[it.first];
                float lat = 1e-7 * (long)p->LV_OBJ_IDX(node_pos1_idx)->user_data;
                float lon = 1e-7 * (long)p->LV_OBJ_IDX(node_pos2_idx)->user_data;
                map->add(it.first, lat, lon, drawObjectCB);
                lv_obj_add_flag(it.second, LV_OBJ_FLAG_CLICKABLE);
                lv_obj_add_event_cb(it.second, ui_event_mapNodeButton, LV_EVENT_CLICKED, (void *)it.first);
            }
        }
        updateLocationMap(map->getObjectsOnMap());
    }

    if (sdCard) {
        if (!sdCard->isUpdated()) {
            map->setNoTileImage(&img_no_tile_image);
            std::set<std::string> mapStyles = sdCard->loadMapStyles(MapTileSettings::getPrefix());
            if (mapStyles.find("/map") != mapStyles.end()) {
                // no styles found, but the /map directory, so use it
                MapTileSettings::setPrefix("/map");
                MapTileSettings::setTileStyle("");
                MapTileSettings::setPMTiles(false);
                lv_obj_add_flag(objects.map_style_dropdown, LV_OBJ_FLAG_HIDDEN);
                lv_obj_add_flag(objects.map_url_dropdown, LV_OBJ_FLAG_HIDDEN);
            } else if (!mapStyles.empty()) {
                // populate style dropdown
                bool savedStyleOK = false;
                char savedTileDir[MapTileSettings::TILE_STYLE_SIZE];
                MapTileSettings::styleToDir(db.uiConfig.map_data.style, savedTileDir, sizeof(savedTileDir));
                lv_dropdown_clear_options(objects.map_style_dropdown);
                lv_dropdown_clear_options(objects.map_url_dropdown);
                for (auto it : mapStyles) {
                    // add url provider if exist
                    int urlEntry = -1;
                    char tileDir[MapTileSettings::TILE_STYLE_SIZE];
                    MapTileSettings::styleToDir(it.c_str(), tileDir, sizeof(tileDir));
                    bool hasArchive = sdCard->hasMapArchive(MapTileSettings::getPrefix(), tileDir);
                    std::string url = sdCard->getUrlProvider(MapTileSettings::getPrefix(), tileDir);
                    if (!url.empty()) {
                        urlEntry = TileProvider::addTemplate("URL: " + it, url);
                        lv_dropdown_add_option(objects.map_url_dropdown, std::string("URL: " + it).c_str(), LV_DROPDOWN_POS_LAST);
                    }
                    lv_dropdown_add_option(objects.map_style_dropdown, it.c_str(), LV_DROPDOWN_POS_LAST);
                    if (it == savedTileDir) {
                        lv_dropdown_set_selected(objects.map_style_dropdown, LV_DROPDOWN_POS_LAST);
                        MapTileSettings::setTileStyle(it.c_str());
                        MapTileSettings::setPMTiles(hasArchive);
                        savedStyleOK = true;
                        if (urlEntry >= 0) {
                            // set provider url to current style
                            ILOG_DEBUG("set provider url to %s", it.c_str());
                            TileProvider::selectTemplate(urlEntry);
                            attribution(url);
                        }
                    }
                }
                auto providers = TileProvider::providers();
                if (!providers.empty()) {
                    lv_dropdown_set_options(objects.map_url_dropdown, providers.c_str());
                } else {
                    lv_dropdown_clear_options(objects.map_url_dropdown);
                }
                showUrlInputArea(providers.empty());

                char style[MapTileSettings::TILE_STYLE_SIZE];
                if (!savedStyleOK) {
                    // no such style on SD, pick first one we found
                    lv_dropdown_set_selected(objects.map_style_dropdown, 0);
                    lv_dropdown_get_selected_str(objects.map_style_dropdown, style, sizeof(style));
                    MapTileSettings::setTileStyle(style);
                } else {
                    strcpy(style, savedTileDir);
                }
                std::string url = setUrlProvider(style);
                if (!url.empty())
                    savedStyleOK = true;

                MapTileSettings::setSaveOK(savedStyleOK); // allow SD save only for identical style
                MapTileSettings::setPrefix("/maps");
            } else {
                MapTileSettings::setPMTiles(false);
                showUrlInputArea(true);
                // messageAlert(_("No map tiles found on SDCard!"), true);
            }
            map->forceRedraw();
        }
    } else {
        MapTileSettings::setPMTiles(false);
        showUrlInputArea(true);
        lv_dropdown_clear_options(objects.map_style_dropdown);
        lv_dropdown_clear_options(objects.map_url_dropdown);
    }

    MapTileSettings::setUniqueId(ownNode);

    lv_obj_clear_flag(objects.map_panel, LV_OBJ_FLAG_HIDDEN);
    lv_obj_clear_flag(objects.raw_map_panel, LV_OBJ_FLAG_HIDDEN);

    if (meshMapStale) {
        // the Maps app moved the shared zoom / redraw statics while we were away;
        // setZoom() with the current level re-centers and forces a full tile rebuild
        meshMapStale = false;
        map->setZoom(MapTileSettings::getZoomLevel());
    }
}

void TFTView_320x240::updateLocationMap(uint32_t num)
{
    lv_label_set_text_fmt(objects.top_map_label, _("Locations Map (%d/%d)"), num, nodeCount);
}

/**
 * add node location image for display on map
 */
void TFTView_320x240::addOrUpdateMap(uint32_t nodeNum, int32_t lat, int32_t lon)
{
    auto it = nodeObjects.find(nodeNum);
    if (it == nodeObjects.end()) {
        uint32_t bgColor, fgColor;
        std::tie(bgColor, fgColor) = nodeColor(nodeNum);
        lv_obj_t *img = lv_image_create(objects.raw_map_panel);
#if LV_USE_GESTURE_RECOGNITION
        lv_obj_add_flag(img, LV_OBJ_FLAG_EVENT_BUBBLE);
#endif
        lv_obj_set_size(img, 40, 35);
        lv_img_set_src(img, &img_circle_image);
        lv_image_set_inner_align(img, LV_IMAGE_ALIGN_TOP_MID);
        lv_obj_set_style_opa(img, 180, ((lv_style_selector_t)LV_PART_MAIN | (lv_style_selector_t)LV_STATE_DEFAULT));
        lv_obj_set_style_image_recolor(img, lv_color_hex(bgColor),
                                       ((lv_style_selector_t)LV_PART_MAIN | (lv_style_selector_t)LV_STATE_DEFAULT));
        lv_obj_set_style_image_recolor_opa(img, 255, ((lv_style_selector_t)LV_PART_MAIN | (lv_style_selector_t)LV_STATE_DEFAULT));
        lv_obj_set_style_pad_top(img, 0, ((lv_style_selector_t)LV_PART_MAIN | (lv_style_selector_t)LV_STATE_DEFAULT));
        lv_obj_set_style_pad_bottom(img, 0, ((lv_style_selector_t)LV_PART_MAIN | (lv_style_selector_t)LV_STATE_DEFAULT));
        lv_obj_set_style_pad_left(img, 0, ((lv_style_selector_t)LV_PART_MAIN | (lv_style_selector_t)LV_STATE_DEFAULT));
        lv_obj_set_style_pad_right(img, 0, ((lv_style_selector_t)LV_PART_MAIN | (lv_style_selector_t)LV_STATE_DEFAULT));

        lv_obj_t *lbl = lv_label_create(img);
        lv_obj_set_pos(lbl, 0, 0);
        lv_obj_set_size(lbl, LV_SIZE_CONTENT, LV_SIZE_CONTENT);
        lv_obj_set_style_text_color(lbl, lv_color_black(),
                                    ((lv_style_selector_t)LV_PART_MAIN | (lv_style_selector_t)LV_STATE_DEFAULT));
        lv_obj_set_style_opa(img, 255, ((lv_style_selector_t)LV_PART_MAIN | (lv_style_selector_t)LV_STATE_DEFAULT));
        lv_obj_set_style_image_recolor_opa(img, 255, ((lv_style_selector_t)LV_PART_MAIN | (lv_style_selector_t)LV_STATE_DEFAULT));
        lv_obj_set_style_text_font(lbl, &lv_font_montserrat_10,
                                   ((lv_style_selector_t)LV_PART_MAIN | (lv_style_selector_t)LV_STATE_DEFAULT));
        lv_obj_set_style_align(lbl, LV_ALIGN_BOTTOM_MID,
                               ((lv_style_selector_t)LV_PART_MAIN | (lv_style_selector_t)LV_STATE_DEFAULT));
        lv_obj_set_style_align(lbl, LV_ALIGN_BOTTOM_MID,
                               ((lv_style_selector_t)LV_PART_MAIN | (lv_style_selector_t)LV_STATE_DEFAULT));

        lv_obj_t *p = nodes[nodeNum];
        lv_label_set_text_fmt(lbl, "%s", lv_label_get_text(p->LV_OBJ_IDX(node_lbs_idx)));

        // position label callback
        lv_obj_add_flag(p->LV_OBJ_IDX(node_pos1_idx), LV_OBJ_FLAG_CLICKABLE);
        lv_obj_add_event_cb(p->LV_OBJ_IDX(node_pos1_idx), ui_event_positionButton, LV_EVENT_CLICKED, (void *)p);

        nodeObjects[nodeNum] = img;
        if (map) {
            map->add(nodeNum, lat * 1e-7, lon * 1e-7, drawObjectCB);
            lv_obj_add_flag(img, LV_OBJ_FLAG_CLICKABLE);
            lv_obj_add_event_cb(img, ui_event_mapNodeButton, LV_EVENT_CLICKED, (void *)nodeNum);
            updateLocationMap(map->getObjectsOnMap());
        }
    } else {
        if (map) {
            map->update(it->first, lat * 1e-7, lon * 1e-7);
        }
    }
    // Same position, also onto OUR map. This is the one line that was missing — every node
    // position already funnels through here, it just never reached the Maps app.
    addOrUpdateUserMapNode(nodeNum, lat * 1e-7, lon * 1e-7);
}

void TFTView_320x240::removeFromMap(uint32_t nodeNum)
{
    auto it = nodeObjects.find(nodeNum);
    if (it == nodeObjects.end())
        return;

    lv_obj_t *img = it->second;
    if (map) {
        map->remove(it->first);
        updateLocationMap(map->getObjectsOnMap());
    }
    nodeObjects.erase(nodeNum);
    lv_obj_remove_event_cb(img, ui_event_mapNodeButton);
    lv_obj_delete(img);
    removeUserMapNode(nodeNum); // take its ring off the Maps app too, or it hangs there forever
}

void TFTView_320x240::attribution(std::string url)
{
    // set google overlay attribution
    if (url.find("google") != std::string::npos) {
        lv_obj_remove_flag(objects.google_logo_image, LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_flag(objects.map_attribution_label, LV_OBJ_FLAG_HIDDEN);
    } else if (url.find("openstreetmap") != std::string::npos) {
        lv_label_set_text(objects.map_attribution_label, "\xC2\xA9 OpenStreetMap");
        lv_obj_remove_flag(objects.map_attribution_label, LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_flag(objects.google_logo_image, LV_OBJ_FLAG_HIDDEN);
    } else {
        lv_obj_add_flag(objects.google_logo_image, LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_flag(objects.map_attribution_label, LV_OBJ_FLAG_HIDDEN);
    }
}

std::string TFTView_320x240::setUrlProvider(const char *style)
{
    // set url provider if exist
    char tileDir[MapTileSettings::TILE_STYLE_SIZE];
    MapTileSettings::styleToDir(style, tileDir, sizeof(tileDir));
    MapTileSettings::setPMTiles(sdCard && sdCard->hasMapArchive(MapTileSettings::getPrefix(), tileDir));
    std::string url = sdCard->getUrlProvider(MapTileSettings::getPrefix(), tileDir);
    if (!url.empty()) {
        ILOG_DEBUG("set provider url to %s", url.c_str());
        std::string provider = std::string("URL: ") + style;
        int entry = TileProvider::addTemplate(provider, url);
        lv_dropdown_set_selected(objects.map_url_dropdown, entry);
        TileProvider::selectTemplate(entry);
        THIS->attribution(url);
    } else {
        // no .url found for current style; add a <unset>> field if not exist
        ILOG_DEBUG("set provider url to %s", _(URL_UNSET));
        int32_t option = lv_dropdown_get_option_index(objects.map_url_dropdown, _(URL_UNSET));
        uint32_t entries = lv_dropdown_get_option_count(objects.map_url_dropdown);
        if (option < 0) {
            lv_dropdown_add_option(objects.map_url_dropdown, _(URL_UNSET), LV_DROPDOWN_POS_LAST);
            lv_dropdown_set_selected(objects.map_url_dropdown, entries);
        } else {
            lv_dropdown_set_selected(objects.map_url_dropdown, option);
        }
    }
    return url;
}

void TFTView_320x240::ui_event_mesh_detector(lv_event_t *e)
{
    THIS->ui_set_active(objects.settings_button, objects.mesh_detector_panel, objects.top_mesh_detector_panel);
}

void TFTView_320x240::ui_event_mesh_detector_start(_lv_event_t *e)
{
    lv_obj_add_flag(objects.detector_contact_button, LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_flag(objects.detector_heard_label, LV_OBJ_FLAG_HIDDEN);
    if (!THIS->detectorRunning) {
        lv_label_set_text(objects.detector_start_label, _("Stop"));

        // create radar animation
        lv_anim_t &a = THIS->radar;
        lv_anim_init(&a);
        lv_anim_set_var(&a, objects.radar_beam);
        lv_anim_set_values(&a, 0, 3600);
        lv_anim_set_repeat_count(&a, 1800);
        lv_anim_set_duration(&a, 7200);
        lv_anim_set_exec_cb(&a, ui_anim_radar_cb);
        lv_anim_start(&a);
        lv_obj_clear_flag(objects.detector_radar_panel, LV_OBJ_FLAG_HIDDEN);
    } else {
        lv_label_set_text(objects.detector_start_label, _("Start"));
        lv_anim_del(&objects.radar_beam, ui_anim_radar_cb);
        lv_obj_add_flag(objects.detector_radar_panel, LV_OBJ_FLAG_HIDDEN);
    }
    THIS->detectorRunning = !THIS->detectorRunning;
    THIS->controller->sendPing();
}

void TFTView_320x240::ui_event_signal_scanner(lv_event_t *e)
{
    if (currentPanel) {
        THIS->setNodeImage(currentNode, (MeshtasticView::eRole)(unsigned long)currentPanel->LV_OBJ_IDX(node_img_idx)->user_data,
                           false, objects.signal_scanner_node_image);
        const char *lbs = lv_label_get_text(currentPanel->LV_OBJ_IDX(node_lbs_idx));
        lv_label_set_text(objects.signal_scanner_node_button_label, lbs);
        lv_obj_clear_state(objects.signal_scanner_start_button, LV_STATE_DISABLED);
    } else {
        lv_label_set_text(objects.signal_scanner_node_button_label, _("choose\nnode"));
        lv_obj_add_state(objects.signal_scanner_start_button, LV_STATE_DISABLED);
    }
    lv_label_set_text(objects.signal_scanner_start_label, _("Start"));
    THIS->ui_set_active(objects.settings_button, objects.signal_scanner_panel, objects.top_signal_scanner_panel);
}

void TFTView_320x240::ui_event_signal_scanner_node(lv_event_t *e)
{
    THIS->chooseNodeSignalScanner = true;
    THIS->selectedHops = lv_dropdown_get_selected(objects.nodes_filter_hops_dropdown);
    lv_dropdown_set_selected(objects.nodes_filter_hops_dropdown, 7); // 0 hops away
    THIS->ui_set_active(objects.nodes_button, objects.nodes_panel, objects.top_nodes_panel);
    THIS->updateNodesFiltered(true);
    THIS->updateNodesStatus();
}

void TFTView_320x240::ui_event_signal_scanner_start(lv_event_t *e)
{
    lv_event_code_t event_code = lv_event_get_code(e);
    if (currentNode) {
        static bool ignoreClicked = false;
        if (event_code == LV_EVENT_CLICKED) {
            if (ignoreClicked) {
                ignoreClicked = false;
                return;
            }
            if (spinnerButton) {
                lv_label_set_text(objects.signal_scanner_start_label, _("Start"));
                lv_obj_delete(spinnerButton);
                spinnerButton = nullptr;
                THIS->scans = 0;
            } else {
                THIS->scanSignal(0);
            }
        } else if (event_code == LV_EVENT_LONG_PRESSED) {
            ignoreClicked = true;
            lv_obj_t *obj = lv_spinner_create(objects.signal_scanner_panel);
            spinnerButton = obj;
            spinnerButton->user_data = (void *)objects.signal_scanner_panel;
            lv_spinner_set_anim_params(obj, 5000, 300);
            lv_obj_set_pos(obj, 0, -50);
            lv_obj_set_size(obj, 68, 68);
            lv_obj_set_style_align(obj, LV_ALIGN_CENTER,
                                   ((lv_style_selector_t)LV_PART_MAIN | (lv_style_selector_t)LV_STATE_DEFAULT));
            add_style_spinner_style(obj);
            lv_label_set_text(objects.signal_scanner_start_label, "30s");
            THIS->scans = 6 + 1;
        }
    }
}

void TFTView_320x240::ui_event_trace_route(lv_event_t *e)
{
    // show still old route setup while processing is ongoing
    time_t now;
    time(&now);
    if (spinnerButton && (now - startTime) < 30) {
        THIS->ui_set_active(objects.settings_button, objects.trace_route_panel, objects.top_trace_route_panel);
        return;
    }
    THIS->removeSpinner();

    // remove old route except first button and spinner panel
    ILOG_DEBUG("removing old route: %d %d %d", lv_obj_get_child_cnt(objects.trace_route_panel),
               lv_obj_get_child_cnt(objects.route_towards_panel), lv_obj_get_child_cnt(objects.route_back_panel));

    uint16_t children = lv_obj_get_child_cnt(objects.trace_route_panel) - 1;
    while (children > 1) {
        if (objects.trace_route_panel->spec_attr->children[children]->class_p == &lv_button_class) {
            lv_obj_delete(objects.trace_route_panel->spec_attr->children[children]);
        }
        children--;
    }

    // forward route
    children = lv_obj_get_child_cnt(objects.route_towards_panel);
    while (children > 0) {
        children--;
        if (objects.route_towards_panel->spec_attr->children[children]->class_p == &lv_button_class) {
            lv_obj_delete(objects.route_towards_panel->spec_attr->children[children]);
        }
    }

    // backward route
    children = lv_obj_get_child_cnt(objects.route_back_panel);
    while (children > 0) {
        children--;
        if (objects.route_back_panel->spec_attr->children[children]->class_p == &lv_button_class) {
            lv_obj_delete(objects.route_back_panel->spec_attr->children[children]);
        }
    }

    lv_obj_clear_flag(objects.start_button_panel, LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_flag(objects.hop_routes_panel, LV_OBJ_FLAG_HIDDEN);

    if (currentPanel) {
        THIS->setNodeImage(THIS->currentNode,
                           (MeshtasticView::eRole)(unsigned long)currentPanel->LV_OBJ_IDX(node_img_idx)->user_data, false,
                           objects.trace_route_to_image);
        const char *lbl = lv_label_get_text(currentPanel->LV_OBJ_IDX(node_lbl_idx));
        lv_label_set_text(objects.trace_route_to_button_label, lbl);
        lv_obj_clear_state(objects.trace_route_start_button, LV_STATE_DISABLED);
    } else {
        lv_label_set_text(objects.trace_route_to_button_label, _("choose target node"));
        lv_obj_add_state(objects.trace_route_start_button, LV_STATE_DISABLED);
    }
    lv_label_set_text(objects.trace_route_start_label, _("Start"));
    THIS->ui_set_active(objects.settings_button, objects.trace_route_panel, objects.top_trace_route_panel);
}

void TFTView_320x240::ui_event_trace_route_to(lv_event_t *e)
{
    if (!spinnerButton) {
        THIS->chooseNodeTraceRoute = true;
        THIS->ui_set_active(objects.nodes_button, objects.nodes_panel, objects.top_nodes_panel);
    }
}

void TFTView_320x240::ui_event_trace_route_start(lv_event_t *e)
{
    if (!spinnerButton) {
        if (currentPanel) {
            time(&startTime);
            lv_obj_t *obj = lv_spinner_create(objects.start_button_panel);
            spinnerButton = obj;
            lv_spinner_set_anim_params(obj, 5000, 300);
            lv_obj_set_pos(obj, 0, 0);
            lv_obj_set_size(obj, 68, 68);
            lv_obj_set_style_align(obj, LV_ALIGN_CENTER,
                                   ((lv_style_selector_t)LV_PART_MAIN | (lv_style_selector_t)LV_STATE_DEFAULT));
            add_style_spinner_style(obj);
            lv_label_set_text(objects.trace_route_start_label, "30s");

            // retrieve nodeNum from current node
            // FIXME: remove for loop
            for (auto &it : THIS->nodes) {
                if (it.second == currentPanel) {
                    uint32_t requestId;
                    uint32_t to = it.first;
                    uint8_t ch = (uint8_t)(unsigned long)currentPanel->user_data;
                    // trial: hoplimit optimization for direct messages
                    int8_t hopsAway = (signed long)THIS->nodes[to]->LV_OBJ_IDX(node_sig_idx)->user_data;
                    if (hopsAway < 0)
                        hopsAway = 5;
                    uint8_t hopLimit = (hopsAway < THIS->db.config.lora.hop_limit ? hopsAway + 1 : hopsAway);
                    requestId = THIS->requests.addRequest(to, ResponseHandler::TraceRouteRequest);
                    THIS->controller->traceRoute(to, ch, hopLimit, requestId);
                    break;
                }
            }
        }
    } else {
        // restart
        ui_event_trace_route(e);
    }
}

void TFTView_320x240::ui_event_trace_route_node(lv_event_t *e)
{
    // navigate to node in node list
    lv_obj_t *panel = (lv_obj_t *)e->user_data;
    THIS->ui_set_active(objects.nodes_button, objects.nodes_panel, objects.top_nodes_panel);
    lv_obj_scroll_to_view(panel, LV_ANIM_ON);
}

void TFTView_320x240::removeSpinner(void)
{
    if (spinnerButton) {
        lv_obj_delete(spinnerButton);
        spinnerButton = nullptr;
        startTime = 0;
    }
}

void TFTView_320x240::ui_event_node_details(lv_event_t *e)
{
    THIS->ui_set_active(objects.settings_button, objects.details_panel, objects.top_nodes_panel);
}

void TFTView_320x240::ui_event_statistics(lv_event_t *e)
{
    lv_event_code_t event_code = lv_event_get_code(e);
    if (event_code == LV_EVENT_CLICKED) {
        THIS->ui_set_active(objects.settings_button, objects.tools_statistics_panel, objects.top_statistics_panel);
    } else if (event_code == LV_EVENT_LONG_PRESSED) {
        // clear statistics table
        THIS->updateStatistics(meshtastic_MeshPacket{.from = 0});
    }
}

void TFTView_320x240::ui_event_packet_log(lv_event_t *e)
{
    lv_event_code_t event_code = lv_event_get_code(e);
    if (event_code == LV_EVENT_CLICKED) {
        THIS->ui_set_active(objects.settings_button, objects.tools_packet_log_panel, objects.top_packet_log_panel);
        THIS->packetLogEnabled = true;
    } else if (event_code == LV_EVENT_LONG_PRESSED) {
        THIS->packetCounter = 0;
        lv_obj_clean(objects.tools_packet_log_panel);
    }
}

void TFTView_320x240::packetDetected(const meshtastic_MeshPacket &p)
{
    uint32_t heard = 0;
    if (p.from != ownNode)
        heard = p.from;
    if (p.to != 0xffffffff && p.to != ownNode)
        heard = p.to;

    if (heard) {
        if (p.to == ownNode && p.decoded.portnum == meshtastic_PortNum_NODEINFO_APP) {
            // we finally sensed a two-way contact to us; stop the detector
            detectorRunning = false;
            lv_label_set_text(objects.detector_start_label, _("Start"));
            lv_anim_del(&objects.radar_beam, ui_anim_radar_cb);
            lv_obj_add_flag(objects.detector_radar_panel, LV_OBJ_FLAG_HIDDEN);
            lv_obj_add_flag(objects.detector_heard_label, LV_OBJ_FLAG_HIDDEN);

            setNodeImage(p.from, (MeshtasticView::eRole)(unsigned long)nodes[p.from]->LV_OBJ_IDX(node_img_idx)->user_data, false,
                         objects.detector_contact_image);
            const char *lbl = lv_label_get_text(nodes[p.from]->LV_OBJ_IDX(node_lbl_idx));

            char from[5];
            char *userShort = (char *)&(nodes[p.from]->LV_OBJ_IDX(node_lbs_idx)->user_data);
            int pos = 0;
            while (pos < 4 && userShort[pos] != 0) {
                from[pos] = userShort[pos];
                pos++;
            }
            from[pos] = '\0';

            char buf[64];
            lv_snprintf(buf, 64, "%s(%04x)\n%s", from, p.from & 0xffff, lbl);
            lv_label_set_text(objects.detector_contact_label, buf);
            lv_obj_clear_flag(objects.detector_contact_button, LV_OBJ_FLAG_HIDDEN);
        } else {
            char buf[20];
            lv_snprintf(buf, 20, _("heard: !%08x"), heard);
            lv_label_set_text(objects.detector_heard_label, buf);
            lv_obj_clear_flag(objects.detector_heard_label, LV_OBJ_FLAG_HIDDEN);
        }
    }
}

void TFTView_320x240::writePacketLog(const meshtastic_MeshPacket &p)
{
    static std::unordered_map<uint16_t, const char *> name = {
        {0, "unknown"},        {1, "text message"},    {2, "remote hardware"}, {3, "position"},    {4, "node info"},
        {5, "routing"},        {6, "admin"},           {7, "text message"},    {8, "waypoint"},    {9, "audio"},
        {10, "sensor"},        {32, "reply"},          {33, "ip tunnel"},      {34, "paxcounter"}, {64, "serial"},
        {65, "store forward"}, {66, "range test"},     {67, "telemetry"},      {68, "ZPS"},        {69, "simulator"},
        {70, "tracert"},       {71, "neighbor info"},  {72, "atax"},           {73, "map report"}, {74, "power stress"},
        {256, "private"},      {257, "atax forwarder"}};

    // ignore admin packages initiated by us
    if (p.from == ownNode && p.decoded.portnum == meshtastic_PortNum_ADMIN_APP)
        return;

    // get actual time
    char timebuf[16];
    time_t curr_time;
#ifdef ARCH_PORTDUINO
    time(&curr_time);
#else
    curr_time = actTime;
#endif
    tm *curr_tm = localtime(&curr_time);
    if (VALID_TIME(curr_time)) {
        strftime(timebuf, 16, "%T", curr_tm);
    } else {
        strcpy(timebuf, "??:??:??");
    }

    // get node name from
    char from[5];
    char *userShort = (char *)&(nodes[p.from]->LV_OBJ_IDX(node_lbs_idx)->user_data);
    int pos = 0;
    while (pos < 4 && userShort[pos] != 0) {
        from[pos] = userShort[pos];
        pos++;
    }
    from[pos] = '\0';

    char buf[256];
    if (p.to == 0xffffffff)
        sprintf(buf, "%s: ch%d %s:%04x->all: %s", timebuf, p.channel, from, p.from & 0xffff,
                name[p.decoded.portnum]); // note: this may crash if there's a new portnum not in this map...
    else
        sprintf(buf, "%s: ch%d %s:%04x->%s%04x: %s", timebuf, p.channel, from, p.from & 0xffff, p.to == ownNode ? "*" : "",
                p.to & 0xffff, name[p.decoded.portnum]);

    if (p.decoded.portnum == meshtastic_PortNum_TELEMETRY_APP) {
        meshtastic_Telemetry telemetry;
        if (pb_decode_from_bytes(p.decoded.payload.bytes, p.decoded.payload.size, &meshtastic_Telemetry_msg, &telemetry)) {
            switch (telemetry.which_variant) {
            case meshtastic_Telemetry_device_metrics_tag: {
                if (p.from == ownNode)
                    return; // suppress (internal) battery level packets
                strcat(buf, " dev");
                break;
            }
            case meshtastic_Telemetry_environment_metrics_tag: {
                strcat(buf, " env");
                break;
            }
            case meshtastic_Telemetry_air_quality_metrics_tag: {
                strcat(buf, " air");
                break;
            }
            case meshtastic_Telemetry_power_metrics_tag: {
                strcat(buf, " pow");
                break;
            }
            case meshtastic_Telemetry_local_stats_tag: {
                strcat(buf, " dev"); // bug in firmware that this is local?
            }
            default:
                break;
            }
        }
    } else if (p.decoded.portnum == meshtastic_PortNum_TRACEROUTE_APP) {
        // print the recorded route and add from/to manually
        strcat(buf, "\n");
        int pos = strlen(buf);
        if (p.to == ownNode) {
            pos += snprintf(&buf[pos], 16, "%04x", ownNode & 0xffff);
        }

        meshtastic_RouteDiscovery route;
        if (pb_decode_from_bytes(p.decoded.payload.bytes, p.decoded.payload.size, &meshtastic_RouteDiscovery_msg, &route)) {
            for (int i = 0; i < route.route_count; i++) {
                uint32_t nodeNum = route.route[i];
                if (nodeNum != UINT32_MAX) {
                    pos += snprintf(&buf[pos], 16, "->%04x", nodeNum & 0xffff);
                } else {
                    strcat(buf, "->unk");
                    pos += 6;
                }
            }
            if (p.to == ownNode) {
                pos += snprintf(&buf[pos], 16, "->%04x", p.from & 0xffff);
            }
        }
    }

    if (packetCounter >= PACKET_LOGS_MAX) {
        // delete oldest entry
        lv_obj_del(objects.tools_packet_log_panel->spec_attr->children[0]);
    } else {
        packetCounter++;
        char top[24];
        sprintf(top, _("Packet Log: %d"), packetCounter);
        lv_label_set_text(objects.top_packet_log_label, top);
    }
    lv_obj_t *pLabel = lv_label_create(objects.tools_packet_log_panel);
    lv_obj_set_pos(pLabel, 0, 0);
    lv_obj_set_size(pLabel, LV_PCT(100), LV_SIZE_CONTENT);
    uint32_t bgColor, fgColor;
    std::tie(bgColor, fgColor) = nodeColor(p.from);
    lv_obj_set_style_bg_color(pLabel, lv_color_hex(bgColor),
                              ((lv_style_selector_t)LV_PART_MAIN | (lv_style_selector_t)LV_STATE_DEFAULT));
    lv_obj_set_style_text_color(pLabel, lv_color_hex(fgColor),
                                ((lv_style_selector_t)LV_PART_MAIN | (lv_style_selector_t)LV_STATE_DEFAULT));
    lv_obj_set_style_bg_opa(pLabel, 255, ((lv_style_selector_t)LV_PART_MAIN | (lv_style_selector_t)LV_STATE_DEFAULT));
    lv_label_set_text(pLabel, buf);

    // auto-scroll if last item is visible
    if (lv_obj_get_scroll_bottom(objects.tools_packet_log_panel) < 20)
        lv_obj_scroll_to_view(pLabel, LV_ANIM_OFF);
}

void TFTView_320x240::updateStatistics(const meshtastic_MeshPacket &p)
{
    struct Stats {
        uint32_t id;
        uint16_t row;
        uint16_t tel;
        uint16_t pos;
        uint16_t inf;
        uint16_t trc;
        uint16_t txt;
        uint16_t nbr;
        uint32_t sum;

        bool operator==(const Stats &rhs) const { return id == rhs.id; }

        Stats &operator+=(const Stats &rhs)
        {
            this->tel += rhs.tel;
            this->pos += rhs.pos;
            this->inf += rhs.inf;
            this->trc += rhs.trc;
            this->txt += rhs.txt;
            this->nbr += rhs.nbr;
            this->sum += 1;
            return *this;
        }

        bool operator<(const Stats &rhs) const
        {
            return sum > rhs.sum; // sort reverse but skip equal values
        }
    };
    static std::list<Stats> stats;

    if (p.from == 0) {
        // clear table
        stats.clear();
        for (int i = 1; i < statisticTableRows; i++) {
            for (int j = 0; j < 7; j++) {
                lv_table_set_cell_value(objects.statistics_table, i, j, "");
            }
        }
        return;
    }

    // update statistic for node
    Stats stat = {p.from};
    switch (p.decoded.portnum) {
    case meshtastic_PortNum_TELEMETRY_APP: {
        meshtastic_Telemetry telemetry;
        if (pb_decode_from_bytes(p.decoded.payload.bytes, p.decoded.payload.size, &meshtastic_Telemetry_msg, &telemetry)) {
            if (telemetry.which_variant == meshtastic_Telemetry_device_metrics_tag) {
                if (p.from == ownNode)
                    return; // suppress (internal) battery level packets
            }
        }
        stat.tel++;
        break;
    }
    case meshtastic_PortNum_POSITION_APP: {
        stat.pos++;
        break;
    }
    case meshtastic_PortNum_NODEINFO_APP: {
        stat.inf++;
        break;
    }
    case meshtastic_PortNum_ROUTING_APP:
    case meshtastic_PortNum_TRACEROUTE_APP: {
        stat.trc++;
        break;
    }
    case meshtastic_PortNum_TEXT_MESSAGE_APP:
    case meshtastic_PortNum_RANGE_TEST_APP: {
        stat.txt++;
        break;
    }
    case meshtastic_PortNum_NEIGHBORINFO_APP: {
        stat.nbr++;
        break;
    }
    case meshtastic_PortNum_ADMIN_APP: {
        // ignore
        break;
    }
    default:
        ILOG_WARN("packet portnum in stats unhandled: %d", p.decoded.portnum);
        stat.sum++;
        return;
    }

    std::list<Stats>::iterator it = std::find(stats.begin(), stats.end(), stat);
    if (it == stats.end()) {
        stat.row = stats.size();
        stat.sum = 1;
        // TODO: stop if memory limit is reached
        stats.push_back(stat);
    } else {
        *it += stat;
    }

    stats.sort();

    // fill packet statistics table
    char buf[10];
    int row = 1;
    bool move = false;

    for (auto it2 : stats) {
        if (it2.id == p.from || move) {
            buf[0] = '\0';
            auto it = nodes.find(it2.id); // node may have been removed from nodes, so check if still there
            if (it != nodes.end() && it->second) {
                char *userData = (char *)&(it->second->LV_OBJ_IDX(node_lbs_idx)->user_data);
                if (userData) {
                    buf[0] = userData[0];
                    buf[1] = userData[1];
                    buf[2] = userData[2];
                    buf[3] = userData[3];
                    buf[4] = '\0';
                }
            }

            lv_table_set_cell_value(objects.statistics_table, row, 0, buf);
            sprintf(buf, "%d", it2.tel);
            lv_table_set_cell_value(objects.statistics_table, row, 1, buf);
            sprintf(buf, "%d", it2.pos);
            lv_table_set_cell_value(objects.statistics_table, row, 2, buf);
            sprintf(buf, "%d", it2.inf);
            lv_table_set_cell_value(objects.statistics_table, row, 3, buf);
            sprintf(buf, "%d", it2.trc);
            lv_table_set_cell_value(objects.statistics_table, row, 4, buf);
            sprintf(buf, "%d", it2.nbr);
            lv_table_set_cell_value(objects.statistics_table, row, 5, buf);
            sprintf(buf, "%d", it2.sum);
            lv_table_set_cell_value(objects.statistics_table, row, 6, buf);

            if (row != it2.row) {
                it2.row = row;
                move = true;
            } else {
                break;
            }
        }
        row++;
        if (row >= statisticTableRows) // fill rows till bottom of 320x240 display
            break;
    }
}

void TFTView_320x240::ui_event_statistics_table(lv_event_t *e)
{
    lv_draw_task_t *draw_task = lv_event_get_draw_task(e);
    lv_draw_dsc_base_t *base_dsc = (lv_draw_dsc_base_t *)lv_draw_task_get_draw_dsc(draw_task);
    // if the cells are drawn...
    if (base_dsc->part == LV_PART_ITEMS) {
        // make the texts in the first cell blueish
        lv_draw_fill_dsc_t *fill_draw_dsc = lv_draw_task_get_fill_dsc(draw_task);
        if (fill_draw_dsc) {
            uint32_t row = base_dsc->id1;
            if (row == 0) {
                fill_draw_dsc->color = lv_color_mix(lv_palette_main(LV_PALETTE_BLUE), fill_draw_dsc->color, LV_OPA_20);
            }
            // make every 2nd row grayish
            else {
                Themes::recolorTableRow(fill_draw_dsc, row % 2 == 0);
            }
        }
    }
}

void TFTView_320x240::requestSetup(void)
{
    ui_set_active(objects.settings_button, objects.initial_setup_panel, objects.top_setup_panel);
    lv_dropdown_set_selected(objects.setup_region_dropdown, 0);
    lv_obj_clear_flag(objects.initial_setup_panel, LV_OBJ_FLAG_HIDDEN);
    lv_group_focus_obj(objects.setup_region_dropdown);
    THIS->disablePanel(objects.controller_panel);
    THIS->activeSettings = eSetup;
}

/**
 * update signal strength text and image for home screen
 */
void TFTView_320x240::updateSignalStrength(int32_t rssi, float snr)
{
    // remember time we last heard a node
    time(&lastHeard);

    if (rssi != 0 || snr != 0.0) {
        char buf[40];
        sprintf(buf, "SNR: %.1f\nRSSI: %" PRId32, snr, rssi);
        lv_label_set_text(objects.home_signal_label, buf);

        uint32_t pct = signalStrength2Percent(rssi, snr);
        sprintf(buf, "(%d%%)", pct);
        lv_label_set_text(objects.home_signal_pct_label, buf);
        if (pct > 80) {
            lv_obj_set_style_bg_image_src(objects.home_signal_button, &img_home_signal_button_image,
                                          ((lv_style_selector_t)LV_PART_MAIN | (lv_style_selector_t)LV_STATE_DEFAULT));
        } else if (pct > 60) {
            lv_obj_set_style_bg_image_src(objects.home_signal_button, &img_home_strong_signal_image,
                                          ((lv_style_selector_t)LV_PART_MAIN | (lv_style_selector_t)LV_STATE_DEFAULT));
        } else if (pct > 40) {
            lv_obj_set_style_bg_image_src(objects.home_signal_button, &img_home_good_signal_image,
                                          ((lv_style_selector_t)LV_PART_MAIN | (lv_style_selector_t)LV_STATE_DEFAULT));
        } else if (pct > 20) {
            lv_obj_set_style_bg_image_src(objects.home_signal_button, &img_home_fair_signal_image,
                                          ((lv_style_selector_t)LV_PART_MAIN | (lv_style_selector_t)LV_STATE_DEFAULT));
        } else if (pct > 1) {
            lv_obj_set_style_bg_image_src(objects.home_signal_button, &img_home_weak_signal_image,
                                          ((lv_style_selector_t)LV_PART_MAIN | (lv_style_selector_t)LV_STATE_DEFAULT));
        } else {
            lv_obj_set_style_bg_image_src(objects.home_signal_button, &img_home_no_signal_image,
                                          ((lv_style_selector_t)LV_PART_MAIN | (lv_style_selector_t)LV_STATE_DEFAULT));
        }
    }
}

/**
 * Translate proto modem preset enum value to numerical position in dropdown menu
 */
uint32_t TFTView_320x240::preset2val(meshtastic_Config_LoRaConfig_ModemPreset preset)
{
    int32_t val[] = {0, -1, -1, 4, 3, 7, 6, 1, 8, 2, 9, 10, 11, 12, 13, 14, 5};

    if (preset > (sizeof(val) / sizeof(val[0]) - 1) || val[preset] == -1) {
        ILOG_WARN("unknown or deprecated preset value: %d", preset);
        return 0;
    }
    return uint32_t(val[preset]);
}

/**
 * Translate value from dropdown menu to modem preset proto enum
 */
meshtastic_Config_LoRaConfig_ModemPreset TFTView_320x240::val2preset(uint32_t val)
{
    meshtastic_Config_LoRaConfig_ModemPreset preset[] = {
        meshtastic_Config_LoRaConfig_ModemPreset_LONG_FAST,   meshtastic_Config_LoRaConfig_ModemPreset_LONG_MODERATE,
        meshtastic_Config_LoRaConfig_ModemPreset_LONG_TURBO,  meshtastic_Config_LoRaConfig_ModemPreset_MEDIUM_FAST,
        meshtastic_Config_LoRaConfig_ModemPreset_MEDIUM_SLOW, meshtastic_Config_LoRaConfig_ModemPreset_MEDIUM_TURBO,
        meshtastic_Config_LoRaConfig_ModemPreset_SHORT_FAST,  meshtastic_Config_LoRaConfig_ModemPreset_SHORT_SLOW,
        meshtastic_Config_LoRaConfig_ModemPreset_SHORT_TURBO, meshtastic_Config_LoRaConfig_ModemPreset_LITE_FAST,
        meshtastic_Config_LoRaConfig_ModemPreset_LITE_SLOW,   meshtastic_Config_LoRaConfig_ModemPreset_NARROW_FAST,
        meshtastic_Config_LoRaConfig_ModemPreset_NARROW_SLOW, meshtastic_Config_LoRaConfig_ModemPreset_TINY_FAST,
        meshtastic_Config_LoRaConfig_ModemPreset_TINY_SLOW};
    if (val > (sizeof(preset) / sizeof(preset[0]) - 1)) {
        ILOG_ERROR("unknown preset value: %d", val);
        return meshtastic_Config_LoRaConfig_ModemPreset_LONG_FAST;
    }
    return preset[val];
}

/**
 * Translate proto region enum value to numerical position in dropdown menu
 * US\nEU_433\nEU_868\nEU_866\nEU_868_NARROW\nCN\nJP\nANZ\nKR\nTW\nRU\nIN\nNZ_865\nTH\nLORA_24\n
 * UA_433\nMY_433\nMY_919\nSG_923\nPH_433\nPH_868\nPH_915\nANZ_433\nKZ_433\nKZ_863\nNP_865\nBR_902
 */
uint32_t TFTView_320x240::region2val(meshtastic_Config_LoRaConfig_RegionCode region)
{
    int32_t val[] = {0,  0,  1,  2,  5,  6,  7,  8,  9,  10, 11, 12, 13, 14, 15, -1, 16, 17, 18,
                     19, 20, 21, 22, 23, 24, 25, 26, -1, -1, 3,  -1, -1, 4,  -1, -1, -1, -1, -1};

    if (region > (sizeof(val) / sizeof(val[0]) - 1) || val[region] == -1) {
        ILOG_WARN("unknown or deprecated region value: %d", region);
        return 0;
    }
    return uint32_t(val[region]);
}

meshtastic_Config_LoRaConfig_RegionCode TFTView_320x240::val2region(uint32_t val)
{
    meshtastic_Config_LoRaConfig_RegionCode region[] = {
        meshtastic_Config_LoRaConfig_RegionCode_US,       meshtastic_Config_LoRaConfig_RegionCode_EU_433,
        meshtastic_Config_LoRaConfig_RegionCode_EU_868,   meshtastic_Config_LoRaConfig_RegionCode_EU_866,
        meshtastic_Config_LoRaConfig_RegionCode_EU_N_868, meshtastic_Config_LoRaConfig_RegionCode_CN,
        meshtastic_Config_LoRaConfig_RegionCode_JP,       meshtastic_Config_LoRaConfig_RegionCode_ANZ,
        meshtastic_Config_LoRaConfig_RegionCode_KR,       meshtastic_Config_LoRaConfig_RegionCode_TW,
        meshtastic_Config_LoRaConfig_RegionCode_RU,       meshtastic_Config_LoRaConfig_RegionCode_IN,
        meshtastic_Config_LoRaConfig_RegionCode_NZ_865,   meshtastic_Config_LoRaConfig_RegionCode_TH,
        meshtastic_Config_LoRaConfig_RegionCode_LORA_24,  meshtastic_Config_LoRaConfig_RegionCode_UA_433,
        meshtastic_Config_LoRaConfig_RegionCode_MY_433,   meshtastic_Config_LoRaConfig_RegionCode_MY_919,
        meshtastic_Config_LoRaConfig_RegionCode_SG_923,   meshtastic_Config_LoRaConfig_RegionCode_PH_433,
        meshtastic_Config_LoRaConfig_RegionCode_PH_868,   meshtastic_Config_LoRaConfig_RegionCode_PH_915,
        meshtastic_Config_LoRaConfig_RegionCode_ANZ_433,  meshtastic_Config_LoRaConfig_RegionCode_KZ_433,
        meshtastic_Config_LoRaConfig_RegionCode_KZ_863,   meshtastic_Config_LoRaConfig_RegionCode_NP_865,
        meshtastic_Config_LoRaConfig_RegionCode_BR_902};
    if (val > (sizeof(region) / sizeof(region[0]) - 1)) {
        ILOG_ERROR("unknown region value: %d", val);
        return meshtastic_Config_LoRaConfig_RegionCode_UNSET;
    }
    return region[val];
}

/**
 * Translate proto role enum value to numerical position in dropdown menu
 */
uint32_t TFTView_320x240::role2val(meshtastic_Config_DeviceConfig_Role role)
{
#ifdef USE_ROUTER_ROLE
    int32_t val[] = {0, 1, 2, -1, 3, 4, 5, 6, 7, 8, 9};
#else
    int32_t val[] = {0, 1, -1, -1, -1, 2, 3, 4, 5, 6, 7};
#endif
    if (role > 10 || val[role] == -1) {
        ILOG_WARN("unknown role value: %d", role);
        return 0;
    }
    return uint32_t(val[role]);
}

/**
 * Translate value from dropdown menu to role proto enum
 */
meshtastic_Config_DeviceConfig_Role TFTView_320x240::val2role(uint32_t val)
{
    meshtastic_Config_DeviceConfig_Role role[] = {meshtastic_Config_DeviceConfig_Role_CLIENT,
                                                  meshtastic_Config_DeviceConfig_Role_CLIENT_MUTE,
#ifdef USE_ROUTER_ROLE
                                                  meshtastic_Config_DeviceConfig_Role_ROUTER,
                                                  meshtastic_Config_DeviceConfig_Role_REPEATER,
#endif
                                                  meshtastic_Config_DeviceConfig_Role_TRACKER,
                                                  meshtastic_Config_DeviceConfig_Role_SENSOR,
                                                  meshtastic_Config_DeviceConfig_Role_TAK,
                                                  meshtastic_Config_DeviceConfig_Role_CLIENT_HIDDEN,
                                                  meshtastic_Config_DeviceConfig_Role_LOST_AND_FOUND,
                                                  meshtastic_Config_DeviceConfig_Role_TAK_TRACKER,
                                                  meshtastic_Config_DeviceConfig_Role_ROUTER_LATE};
    if (val > 10) {
        ILOG_WARN("unknown role value: %d", val);
        return meshtastic_Config_DeviceConfig_Role_CLIENT;
    }
    return role[val];
}

/**
 * Translate language proto enum value to (alphabetical) position in dropdown menu
 */
uint32_t TFTView_320x240::language2val(meshtastic_Language lang)
{
    switch (lang) {
    case meshtastic_Language_ENGLISH:
        return 0;
    case meshtastic_Language_FRENCH:
        return 7;
    case meshtastic_Language_GERMAN:
        return 4;
    case meshtastic_Language_ITALIAN:
        return 8;
    case meshtastic_Language_PORTUGUESE:
        return 12;
    case meshtastic_Language_SPANISH:
        return 6;
    case meshtastic_Language_SWEDISH:
        return 17;
    case meshtastic_Language_FINNISH:
        return 16;
    case meshtastic_Language_POLISH:
        return 11;
    case meshtastic_Language_TURKISH:
        return 18;
    case meshtastic_Language_SERBIAN:
        return 15;
    case meshtastic_Language_RUSSIAN:
        return 13;
    case meshtastic_Language_DUTCH:
        return 9;
    case meshtastic_Language_GREEK:
        return 5;
    case meshtastic_Language_NORWEGIAN:
        return 10;
    case meshtastic_Language_SLOVENIAN:
        return 14;
    case meshtastic_Language_UKRAINIAN:
        return 19;
    case meshtastic_Language_BULGARIAN:
        return 1;
    case meshtastic_Language_CZECH:
        return 2;
    case meshtastic_Language_DANISH:
        return 3;
    case meshtastic_Language_SIMPLIFIED_CHINESE:
        return 20;
    case meshtastic_Language_TRADITIONAL_CHINESE:
        return 21;
    default:
        ILOG_WARN("unknown language uiconfig: %d", lang);
    }
    return 0;
}

/**
 * Translate value from dropdown menu to language proto enum
 */
meshtastic_Language TFTView_320x240::val2language(uint32_t val)
{
    switch (val) {
    case 0:
        return meshtastic_Language_ENGLISH;
    case 7:
        return meshtastic_Language_FRENCH;
    case 4:
        return meshtastic_Language_GERMAN;
    case 8:
        return meshtastic_Language_ITALIAN;
    case 12:
        return meshtastic_Language_PORTUGUESE;
    case 6:
        return meshtastic_Language_SPANISH;
    case 17:
        return meshtastic_Language_SWEDISH;
    case 16:
        return meshtastic_Language_FINNISH;
    case 11:
        return meshtastic_Language_POLISH;
    case 18:
        return meshtastic_Language_TURKISH;
    case 15:
        return meshtastic_Language_SERBIAN;
    case 13:
        return meshtastic_Language_RUSSIAN;
    case 9:
        return meshtastic_Language_DUTCH;
    case 5:
        return meshtastic_Language_GREEK;
    case 10:
        return meshtastic_Language_NORWEGIAN;
    case 14:
        return meshtastic_Language_SLOVENIAN;
    case 19:
        return meshtastic_Language_UKRAINIAN;
    case 1:
        return meshtastic_Language_BULGARIAN;
    case 2:
        return meshtastic_Language_CZECH;
    case 3:
        return meshtastic_Language_DANISH;
    case 20:
        return meshtastic_Language_SIMPLIFIED_CHINESE;
    case 21:
        return meshtastic_Language_TRADITIONAL_CHINESE;
    default:
        ILOG_WARN("unknown language val: %d", val);
    }
    return meshtastic_Language_ENGLISH;
}

/**
 * @brief Set lv_i18n language
 */
void TFTView_320x240::setLocale(meshtastic_Language lang)
{
    const char *locale = "en_US.UTF-8";
    switch (lang) {
    case meshtastic_Language_ENGLISH:
        lv_i18n_set_locale("en");
        break;
    case meshtastic_Language_BULGARIAN:
        lv_i18n_set_locale("bg");
        locale = "bg_BG.UTF-8";
        break;
    case meshtastic_Language_GERMAN:
        lv_i18n_set_locale("de");
        locale = "de_DE.UTF-8";
        break;
    case meshtastic_Language_SPANISH:
        lv_i18n_set_locale("es");
        locale = "es_ES.UTF-8";
        break;
    case meshtastic_Language_FRENCH:
        lv_i18n_set_locale("fr");
        locale = "fr_FR.UTF-8";
        break;
    case meshtastic_Language_ITALIAN:
        lv_i18n_set_locale("it");
        locale = "it_IT.UTF-8";
        break;
    case meshtastic_Language_PORTUGUESE:
        lv_i18n_set_locale("pt");
        locale = "pt_PT.UTF-8";
        break;
    case meshtastic_Language_SWEDISH:
        lv_i18n_set_locale("se");
        locale = "sv_SE.UTF-8";
        break;
    case meshtastic_Language_FINNISH:
        lv_i18n_set_locale("fi");
        locale = "fi_FI.UTF-8";
        break;
    case meshtastic_Language_POLISH:
        lv_i18n_set_locale("pl");
        locale = "pl_PL.UTF-8";
        break;
    case meshtastic_Language_TURKISH:
        lv_i18n_set_locale("tr");
        locale = "tr_TR.UTF-8";
        break;
    case meshtastic_Language_SERBIAN:
        lv_i18n_set_locale("sr");
        locale = "sr_RS.UTF-8";
        break;
    case meshtastic_Language_DUTCH:
        lv_i18n_set_locale("nl");
        locale = "nl_NL.UTF-8";
        break;
    case meshtastic_Language_RUSSIAN:
        lv_i18n_set_locale("ru");
        locale = "ru_RU.UTF-8";
        break;
    case meshtastic_Language_GREEK:
        lv_i18n_set_locale("el");
        locale = "el_GR.UTF-8";
        break;
    case meshtastic_Language_NORWEGIAN:
        lv_i18n_set_locale("no");
        locale = "no_NO.UTF-8";
        break;
    case meshtastic_Language_SLOVENIAN:
        lv_i18n_set_locale("sl");
        locale = "sl_SI.UTF-8";
        break;
    case meshtastic_Language_UKRAINIAN:
        lv_i18n_set_locale("uk");
        locale = "uk_UA.UTF-8";
        break;
    case meshtastic_Language_CZECH:
        lv_i18n_set_locale("cs");
        locale = "cs_CZ.UTF-8";
        break;
    case meshtastic_Language_DANISH:
        lv_i18n_set_locale("da");
        locale = "da_DK.UTF-8";
        break;
    case meshtastic_Language_SIMPLIFIED_CHINESE:
        lv_i18n_set_locale("cn");
        locale = "zh_CN.UTF-8";
        break;
    case meshtastic_Language_TRADITIONAL_CHINESE:
        lv_i18n_set_locale("tw");
        locale = "zh_TW.UTF-8";
        break;
    default:
        ILOG_WARN("Language %d not implemented", lang);
        break;
    }

#if defined(LOCALE_SUPPORT)
    std::locale::global(std::locale(locale));
#else
    (void)locale;
#endif
}

/**
 * @brief Set language (using dropdown strings)
 */
void TFTView_320x240::setLanguage(meshtastic_Language lang)
{
    char buf1[20], buf2[40];
    lv_dropdown_set_selected(objects.settings_language_dropdown, language2val(lang));
    lv_dropdown_get_selected_str(objects.settings_language_dropdown, buf1, sizeof(buf1));
    lv_snprintf(buf2, sizeof(buf2), _("Language: %s"), buf1);
    lv_label_set_text(objects.basic_settings_language_label, buf2);
}

/**
 * @brief Set timeout
 */
void TFTView_320x240::setTimeout(uint32_t timeout)
{
    char buf[32];
    if (timeout == 0)
        lv_snprintf(buf, sizeof(buf), _("Screen Timeout: off"));
    else
        lv_snprintf(buf, sizeof(buf), _("Screen Timeout: %ds"), timeout);
    lv_label_set_text(objects.basic_settings_timeout_label, buf);
    THIS->displaydriver->setScreenTimeout(timeout);
}

/**
 * @brief Set brightness
 */
void TFTView_320x240::setBrightness(uint32_t brightness)
{
    char buf[32];
    lv_snprintf(buf, sizeof(buf), _("Screen Brightness: %d%%"), uint16_t(round((brightness * 100) / 255.0)));
    lv_label_set_text(objects.basic_settings_brightness_label, buf);
    THIS->displaydriver->setBrightness((uint8_t)brightness);
}

/**
 * @brief Set theme to new value
 */
void TFTView_320x240::setTheme(uint32_t value)
{
    char buf1[30], buf2[30];
    lv_dropdown_set_selected(objects.settings_theme_dropdown, value);
    lv_dropdown_get_selected_str(objects.settings_theme_dropdown, buf1, sizeof(buf1));
    lv_snprintf(buf2, sizeof(buf2), _("Theme: %s"), buf1);
    lv_label_set_text(objects.basic_settings_theme_label, buf2);

    // change theme and redraw UI
    Themes::set(Themes::Theme(value));
    updateTheme();
}

/**
 * @brief Save all data from node options panel
 */
void TFTView_320x240::storeNodeOptions(void)
{
    // store node filter options
    meshtastic_NodeFilter &filter = db.uiConfig.node_filter;
    db.uiConfig.has_node_filter = true;
    filter.unknown_switch = lv_obj_has_state(objects.nodes_filter_unknown_switch, LV_STATE_CHECKED);
    filter.offline_switch = lv_obj_has_state(objects.nodes_filter_offline_switch, LV_STATE_CHECKED);
    filter.public_key_switch = lv_obj_has_state(objects.nodes_filter_public_key_switch, LV_STATE_CHECKED);
    // filter.channel = lv_dropdown_get_selected(objects.nodes_filter_channel_dropdown);
    filter.hops_away = lv_dropdown_get_selected(objects.nodes_filter_hops_dropdown);
    // filter.mqtt_switch = lv_obj_has_state(objects.nodes_filter_mqtt_switch, LV_STATE_CHECKED);
    filter.position_switch = lv_obj_has_state(objects.nodes_filter_position_switch, LV_STATE_CHECKED);
    strncpy(filter.node_name, lv_textarea_get_text(objects.nodes_filter_name_area), sizeof(filter.node_name));

    // store node highlight options
    meshtastic_NodeHighlight &highlight = db.uiConfig.node_highlight;
    db.uiConfig.has_node_highlight = true;
    highlight.chat_switch = lv_obj_has_state(objects.nodes_hl_active_chat_switch, LV_STATE_CHECKED);
    highlight.position_switch = lv_obj_has_state(objects.nodes_hl_position_switch, LV_STATE_CHECKED);
    highlight.telemetry_switch = lv_obj_has_state(objects.nodes_hl_telemetry_switch, LV_STATE_CHECKED);
    highlight.iaq_switch = lv_obj_has_state(objects.nodes_hliaq_switch, LV_STATE_CHECKED);
    strncpy(highlight.node_name, lv_textarea_get_text(objects.nodes_hl_name_area), sizeof(highlight.node_name));

    controller->storeUIConfig(db.uiConfig);
}

/**
 * @brief erase chat and all its resources
 */
void TFTView_320x240::eraseChat(uint32_t channelOrNode)
{
    if (chats.find(channelOrNode) == chats.end()) {
        ILOG_WARN("eraseChat: channelOrNode %d not found", channelOrNode);
        return;
    }
    if (channelOrNode < c_max_channels) {
        uint8_t ch = (uint8_t)channelOrNode;
        if (state == MeshtasticView::eRunning) {
            lv_obj_delete_delayed(chats.at(ch), 500);
        } else {
            lv_obj_del(chats.at(ch));
        }
        lv_obj_t *chGrp = channelGroup.at(ch);
        if (chGrp) {
            lv_obj_del(chGrp);
            channelGroup[ch] = nullptr;
        }
        chats.erase(ch);
    } else {
        uint32_t nodeNum = channelOrNode;
        if (state == MeshtasticView::eRunning) {
            lv_obj_delete_delayed(chats.at(nodeNum), 500);
        } else {
            lv_obj_delete(chats.at(nodeNum));
        }
        lv_obj_del(messages.at(nodeNum));
        messages.erase(nodeNum);
        chats.erase(nodeNum);
    }
}

/**
 * @brief clears all (persistent) chat messages
 */
void TFTView_320x240::clearChatHistory(void)
{
    for (auto &it : chats) {
        lv_obj_delete(it.second);
        if (it.first < c_max_channels) {
            lv_obj_delete(channelGroup[it.first]);
            channelGroup[it.first] = nullptr;
        } else {
            lv_obj_delete(messages[it.first]);
        }
    }
    chats.clear();
    messages.clear();
    updateActiveChats();
    updateNodesFiltered(true);
    controller->removeTextMessages(0, 0, 0);
}

/**
 * @brief User widget OK button handling
 *
 * @param e
 */
void TFTView_320x240::ui_event_ok(lv_event_t *e)
{
    lv_event_code_t event_code = lv_event_get_code(e);
    if (event_code == LV_EVENT_CLICKED) {
        switch (THIS->activeSettings) {
        case eSetup: {
            meshtastic_Config_LoRaConfig &lora = THIS->db.config.lora;
            meshtastic_Config_LoRaConfig_RegionCode region =
                THIS->val2region(lv_dropdown_get_selected(objects.setup_region_dropdown));

            if (region != lora.region) {
                if (lora.use_preset)
                    lora.modem_preset = LoRaPresets::getDefaultPreset(region);

                char buf1[20], buf2[30];
                lv_dropdown_get_selected_str(objects.setup_region_dropdown, buf1, sizeof(buf1));
                lv_snprintf(buf2, sizeof(buf2), _("Region: %s"), buf1);
                lv_label_set_text(objects.basic_settings_region_label, buf2);
                lv_snprintf(buf2, sizeof(buf2), _("Modem Preset: %s"), LoRaPresets::modemPresetToString(lora.modem_preset));
                lv_label_set_text(objects.basic_settings_modem_preset_label, buf2);

                uint32_t defaultSlot = LoRaPresets::getDefaultSlot(region, lora.modem_preset, THIS->db.channel[0].settings.name);
                uint32_t numChannels = LoRaPresets::getNumChannels(region, lora.modem_preset);
                lora.region = region;
                lora.channel_num = (defaultSlot <= numChannels ? defaultSlot : 1);
                THIS->showLoRaFrequency(lora);
                THIS->controller->sendConfig(meshtastic_Config_LoRaConfig{lora}, THIS->ownNode);
            }

            char buf[30];
            const char *userShort = lv_textarea_get_text(objects.setup_user_short_textarea);
            const char *userLong = lv_textarea_get_text(objects.setup_user_long_textarea);
            if (userShort[0] == '\0' && userLong[0] == '\0') {
                THIS->ui_set_active(objects.home_button, objects.home_panel, objects.top_panel);
            } else if (strcmp(userShort, THIS->db.short_name) || strcmp(userLong, THIS->db.long_name)) {
                lv_snprintf(buf, sizeof(buf), _("User name: %s"), userShort);
                lv_label_set_text(objects.basic_settings_user_label, buf);
                lv_label_set_text(objects.user_name_short_label, userShort);
                lv_label_set_text(objects.user_name_label, userLong);
                strcpy(THIS->db.short_name, userShort);
                strcpy(THIS->db.long_name, userLong);
                meshtastic_User user{}; // TODO: don't overwrite is_licensed
                strcpy(user.short_name, userShort);
                strcpy(user.long_name, userLong);
                THIS->controller->sendConfig(user, THIS->ownNode);
                THIS->notifyReboot(true);
            }

            lv_obj_add_flag(objects.initial_setup_panel, LV_OBJ_FLAG_HIDDEN);
            lv_group_focus_obj(objects.home_button);
            break;
        }
        case eUsername: {
            char buf[30];
            const char *userShort = lv_textarea_get_text(objects.settings_user_short_textarea);
            const char *userLong = lv_textarea_get_text(objects.settings_user_long_textarea);
            if (strcmp(userShort, THIS->db.short_name) || strcmp(userLong, THIS->db.long_name)) {
                lv_snprintf(buf, sizeof(buf), _("User name: %s"), userShort);
                lv_label_set_text(objects.basic_settings_user_label, buf);
                lv_label_set_text(objects.user_name_short_label, userShort);
                lv_label_set_text(objects.user_name_label, userLong);
                strcpy(THIS->db.short_name, userShort);
                strcpy(THIS->db.long_name, userLong);
                meshtastic_User user{}; // TODO: don't overwrite is_licensed
                strcpy(user.short_name, userShort);
                strcpy(user.long_name, userLong);
                THIS->controller->sendConfig(user, THIS->ownNode);
                THIS->notifyReboot(true);
            }
            lv_obj_add_flag(objects.settings_username_panel, LV_OBJ_FLAG_HIDDEN);
            lv_group_focus_obj(objects.basic_settings_user_button);
            break;
        }
        case eDeviceRole: {
            meshtastic_Config_DeviceConfig &device = THIS->db.config.device;
            meshtastic_Config_DeviceConfig_Role role =
                THIS->val2role(lv_dropdown_get_selected(objects.settings_device_role_dropdown));

            if (role != device.role) {
                char buf1[30], buf2[40];
                lv_dropdown_get_selected_str(objects.settings_device_role_dropdown, buf1, sizeof(buf1));
                lv_snprintf(buf2, sizeof(buf2), _("Device Role: %s"), buf1);
                lv_label_set_text(objects.basic_settings_role_label, buf2);

                device.role = role;
                THIS->controller->sendConfig(meshtastic_Config_DeviceConfig{device}, THIS->ownNode);
                THIS->notifyReboot(true);
            }
            lv_obj_add_flag(objects.settings_device_role_panel, LV_OBJ_FLAG_HIDDEN);
            lv_group_focus_obj(objects.basic_settings_role_button);
            break;
        }
        case eRegion: {
            meshtastic_Config_LoRaConfig &lora = THIS->db.config.lora;
            meshtastic_Config_LoRaConfig_ModemPreset preset = lora.modem_preset;
            meshtastic_Config_LoRaConfig_RegionCode region =
                THIS->val2region(lv_dropdown_get_selected(objects.settings_region_dropdown));
            if (lora.use_preset) {
                preset = LoRaPresets::getDefaultPreset(region);
            }
            uint32_t numChannels = LoRaPresets::getNumChannels(region, preset);
            if (numChannels == 0) {
                // region not possible for selected preset, revert
                lv_dropdown_set_selected(objects.settings_region_dropdown, THIS->region2val(lora.region));
                return;
            }

            if (region != lora.region) {
                lora.modem_preset = preset;

                char buf1[20], buf2[30];
                lv_dropdown_get_selected_str(objects.settings_region_dropdown, buf1, sizeof(buf1));
                lv_snprintf(buf2, sizeof(buf2), _("Region: %s"), buf1);
                lv_label_set_text(objects.basic_settings_region_label, buf2);
                lv_snprintf(buf2, sizeof(buf2), _("Modem Preset: %s"), LoRaPresets::modemPresetToString(lora.modem_preset));
                lv_label_set_text(objects.basic_settings_modem_preset_label, buf2);

                meshtastic_Channel &ch = THIS->db.channel[0];
                uint32_t defaultSlot = lora.region == meshtastic_Config_LoRaConfig_RegionCode_UNSET ? lora.channel_num : 0;
                if (defaultSlot == 0) {
                    defaultSlot = LoRaPresets::getDefaultSlot(region, lora.modem_preset, ch.settings.name);
                }
                lora.region = region;
                lora.channel_num = (defaultSlot <= numChannels ? defaultSlot : 1);
                THIS->setChannelName(ch);
                THIS->controller->sendConfig(meshtastic_Config_LoRaConfig{lora}, THIS->ownNode);
                THIS->showLoRaFrequency(lora);
            }
            lv_obj_add_flag(objects.settings_region_panel, LV_OBJ_FLAG_HIDDEN);
            lv_group_focus_obj(objects.basic_settings_region_button);
            break;
        }
        case eModemPreset: {
            meshtastic_Config_LoRaConfig &lora = THIS->db.config.lora;
            meshtastic_Config_LoRaConfig_ModemPreset preset =
                THIS->val2preset(lv_dropdown_get_selected(objects.settings_modem_preset_dropdown));
            meshtastic_Channel &ch = THIS->db.channel[0];
            uint16_t channelNum = lv_slider_get_value(objects.frequency_slot_slider);
            if (preset != lora.modem_preset || lora.channel_num != channelNum) {
                char buf1[20], buf2[32];
                lv_dropdown_get_selected_str(objects.settings_modem_preset_dropdown, buf1, sizeof(buf1));
                lv_snprintf(buf2, sizeof(buf2), _("Modem Preset: %s"), buf1);
                lv_label_set_text(objects.basic_settings_modem_preset_label, buf2);

                lora.use_preset = true;
                lora.modem_preset = preset;
                lora.channel_num = channelNum;
                THIS->setChannelName(ch);
                THIS->showLoRaFrequency(lora);
                THIS->controller->sendConfig(meshtastic_Config_LoRaConfig{lora}, THIS->ownNode);
            }
            lv_obj_add_flag(objects.settings_modem_preset_panel, LV_OBJ_FLAG_HIDDEN);
            lv_group_focus_obj(objects.basic_settings_modem_preset_button);
            break;
        }
        case eChannel: {
            for (int i = 0; i < c_max_channels; i++) {
                // check if channel changed, then update and send to radio
                if (memcmp(&THIS->db.channel[i], &THIS->channel_scratch[i], sizeof(THIS->channel_scratch[i])) != 0) {
                    THIS->channel_scratch[i].has_settings = true;
                    THIS->updateChannelConfig(THIS->channel_scratch[i]);
                    THIS->controller->sendConfig(THIS->channel_scratch[i], THIS->ownNode);
                }
            }

            int8_t ch = (signed long)THIS->ch_label[0]->user_data;
            THIS->setChannelName(THIS->db.channel[ch]);
            lv_obj_clear_state(objects.settings_channel_panel, LV_STATE_DISABLED);
            lv_obj_add_flag(objects.settings_channel_panel, LV_OBJ_FLAG_HIDDEN);
            lv_group_focus_obj(objects.basic_settings_channel_button);
            delete[] THIS->channel_scratch;
            break;
        }
        case eWifi: {
            char buf[30];
            const char *ssid = lv_textarea_get_text(objects.settings_wifi_ssid_textarea);
            const char *psk = lv_textarea_get_text(objects.settings_wifi_password_textarea);
            if (strlen(ssid) == 0 || strlen(psk) == 0)
                return;
            lv_snprintf(buf, sizeof(buf), _("WiFi: %s"), ssid[0] ? ssid : _("<not set>"));
            lv_label_set_text(objects.basic_settings_wifi_label, buf);
            if (strcmp(THIS->db.config.network.wifi_ssid, ssid) != 0 || strcmp(THIS->db.config.network.wifi_psk, psk) != 0) {
                strcpy(THIS->db.config.network.wifi_ssid, ssid);
                strcpy(THIS->db.config.network.wifi_psk, psk);
                THIS->db.config.network.wifi_enabled = true;
                THIS->controller->sendConfig(meshtastic_Config_NetworkConfig{THIS->db.config.network}, THIS->ownNode);
                THIS->notifyReboot(true);
            }
            THIS->enablePanel(objects.home_panel);
            lv_obj_add_flag(objects.settings_wifi_panel, LV_OBJ_FLAG_HIDDEN);
            lv_group_focus_obj(objects.basic_settings_wifi_button);
            break;
        }
        case eLanguage: {
            uint32_t value = lv_dropdown_get_selected(objects.settings_language_dropdown);
            meshtastic_Language lang = THIS->val2language(value);
            if (lang != THIS->db.uiConfig.language) {
                THIS->db.uiConfig.language = lang;
                THIS->controller->storeUIConfig(THIS->db.uiConfig);
                THIS->controller->requestReboot(3, THIS->ownNode);
                THIS->notifyReboot(true);
            }

            lv_obj_add_flag(objects.settings_language_panel, LV_OBJ_FLAG_HIDDEN);
            lv_group_focus_obj(objects.basic_settings_language_button);
            break;
        }
        case eScreenTimeout: {
            uint32_t value = lv_slider_get_value(objects.screen_timeout_slider);
            if (value > 5)
                value -= value % 5;
            if (value != THIS->db.uiConfig.screen_timeout) {
                THIS->setTimeout(value);
                THIS->db.uiConfig.screen_timeout = value;
                THIS->controller->storeUIConfig(THIS->db.uiConfig);
            }
            lv_obj_add_flag(objects.settings_screen_timeout_panel, LV_OBJ_FLAG_HIDDEN);
            lv_group_focus_obj(objects.basic_settings_timeout_button);
            break;
        }
        case eScreenLock: {
            const char *pin = lv_textarea_get_text(objects.settings_screen_lock_password_textarea);
            bool screenLock = lv_obj_has_state(objects.settings_screen_lock_switch, LV_STATE_CHECKED);
            bool settingsLock = lv_obj_has_state(objects.settings_settings_lock_switch, LV_STATE_CHECKED);
            if ((screenLock || settingsLock) && (atol(pin) == 0 || strlen(pin) != 6))
                return; // require pin != "000000"
            if ((screenLock != THIS->db.uiConfig.screen_lock) || settingsLock != THIS->db.uiConfig.settings_lock ||
                atol(pin) != THIS->db.uiConfig.pin_code) {
                THIS->db.uiConfig.screen_lock = screenLock;
                THIS->db.uiConfig.settings_lock = settingsLock;
                THIS->db.uiConfig.pin_code = atol(pin);
                THIS->controller->storeUIConfig(THIS->db.uiConfig);
            }

            char buf[40];
            lv_snprintf(buf, 40, _("Lock: %s/%s"), screenLock ? _("on") : _("off"), settingsLock ? _("on") : _("off"));
            lv_label_set_text(objects.basic_settings_screen_lock_label, buf);
            lv_obj_add_flag(objects.settings_screen_lock_panel, LV_OBJ_FLAG_HIDDEN);

            break;
        }
        case eScreenBrightness: {
            int32_t value = lv_slider_get_value(objects.brightness_slider) * 255 / 100;
            if (value != THIS->db.uiConfig.screen_brightness) {
                THIS->setBrightness(value);
                THIS->db.uiConfig.screen_brightness = value;
                THIS->controller->storeUIConfig(THIS->db.uiConfig);
            }
            lv_obj_add_flag(objects.settings_brightness_panel, LV_OBJ_FLAG_HIDDEN);
            lv_group_focus_obj(objects.basic_settings_brightness_button);
            break;
        }
        case eTheme: {
            uint32_t value = lv_dropdown_get_selected(objects.settings_theme_dropdown);
            if (value != THIS->db.uiConfig.theme) {
                THIS->setTheme(value);
                THIS->db.uiConfig.theme = meshtastic_Theme(value);
                THIS->controller->storeUIConfig(THIS->db.uiConfig);
                lv_obj_set_style_bg_img_recolor(objects.settings_button, colorMesh,
                                                ((lv_style_selector_t)LV_PART_MAIN | (lv_style_selector_t)LV_STATE_DEFAULT));
            }

            lv_obj_add_flag(objects.settings_theme_panel, LV_OBJ_FLAG_HIDDEN);
            lv_group_focus_obj(objects.basic_settings_theme_button);
            lv_obj_invalidate(objects.main_screen);
            break;
        }
        case eInputControl: {
            char new_val_kbd[10], new_val_ptr[10];
            lv_dropdown_get_selected_str(objects.settings_keyboard_input_dropdown, new_val_kbd, sizeof(new_val_kbd));
            lv_dropdown_get_selected_str(objects.settings_mouse_input_dropdown, new_val_ptr, sizeof(new_val_ptr));

            bool error = false;
            if (strcmp(THIS->old_val1_scratch, new_val_kbd) != 0) {
                if (strcmp(THIS->old_val1_scratch, _("none")) != 0) {
                    THIS->inputdriver->releaseKeyboardDevice();
                }
                if (strcmp(new_val_kbd, _("none")) != 0) {
                    error &= THIS->inputdriver->useKeyboardDevice(new_val_kbd);
                }
            }
            if (strcmp(THIS->old_val2_scratch, new_val_ptr) != 0) {
                if (strcmp(THIS->old_val2_scratch, _("none")) != 0) {
                    THIS->inputdriver->releasePointerDevice();
                }
                if (strcmp(new_val_ptr, _("none")) != 0) {
                    error &= THIS->inputdriver->usePointerDevice(new_val_ptr);
                }
            }

            THIS->setInputButtonLabel();

            if (error) {
                ILOG_WARN("failed to use %s/%s", new_val_kbd, new_val_ptr);
                return;
            }

            std::string current_kbd = THIS->inputdriver->getCurrentKeyboardDevice();
            std::string current_ptr = THIS->inputdriver->getCurrentPointerDevice();
            if (strcmp(current_kbd.c_str(), _("none")) == 0 && strcmp(current_ptr.c_str(), _("none")) == 0 && THIS->input_group) {
                lv_group_delete(THIS->input_group);
                THIS->input_group = nullptr;
            } else if (strcmp(THIS->old_val1_scratch, current_kbd.c_str()) != 0 ||
                       strcmp(THIS->old_val2_scratch, current_ptr.c_str()) != 0) {
                THIS->setInputGroup();
            }

            lv_obj_add_flag(objects.settings_input_control_panel, LV_OBJ_FLAG_HIDDEN);
            lv_group_focus_obj(objects.basic_settings_input_button);
            break;
        }
        case eAlertBuzzer: {
            meshtastic_ModuleConfig_ExternalNotificationConfig &config = THIS->db.module_config.external_notification;
            int tone = lv_dropdown_get_selected(objects.settings_ringtone_dropdown) + 1;

            bool silent = false;
            bool alert_message = lv_obj_has_state(objects.settings_alert_buzzer_switch, LV_STATE_CHECKED);
            if ((!config.enabled || !config.alert_message_buzzer) && alert_message) {
                if (!config.enabled || !config.alert_message_buzzer || !config.use_pwm || !config.use_i2s_as_buzzer) {
                    config.enabled = true;
                    config.alert_message_buzzer = true;
                    config.use_pwm = true;
                    config.nag_timeout = 0;
#ifdef USE_I2S_BUZZER
                    config.use_i2s_as_buzzer = true;
                    config.use_pwm = false;
#endif
                }
                THIS->notifyReboot(true);
                THIS->controller->sendConfig(meshtastic_ModuleConfig_ExternalNotificationConfig{config}, THIS->ownNode);
            } else if (config.alert_message_buzzer && !alert_message) {
                silent = true;
            }

            THIS->controller->sendConfig(ringtone[silent ? 0 : tone].rtttl, THIS->ownNode);
            THIS->db.uiConfig.ring_tone_id = tone;
            THIS->db.silent = silent;
            THIS->db.uiConfig.alert_enabled = !silent;
            THIS->setBellText(THIS->db.uiConfig.alert_enabled, !silent);
            THIS->controller->storeUIConfig(THIS->db.uiConfig);

            lv_obj_add_flag(objects.settings_alert_buzzer_panel, LV_OBJ_FLAG_HIDDEN);
            lv_group_focus_obj(objects.basic_settings_alert_button);
            break;
        }
        case eBackupRestore: {
            uint32_t option = lv_dropdown_get_selected(objects.settings_backup_restore_dropdown);
            if (lv_obj_has_state(objects.settings_backup_checkbox, LV_STATE_CHECKED)) {
                THIS->backup(option);
            } else if (lv_obj_has_state(objects.settings_restore_checkbox, LV_STATE_CHECKED)) {
                THIS->restore(option);
            }
            lv_obj_add_flag(objects.settings_backup_restore_panel, LV_OBJ_FLAG_HIDDEN);
            lv_group_focus_obj(objects.basic_settings_backup_restore_button);
            break;
        }
        case eReset: {
            uint32_t option = lv_dropdown_get_selected(objects.settings_reset_dropdown);
            if (option == 2) {
                THIS->clearChatHistory();
            } else {
                THIS->notifyReboot(true);
                THIS->controller->requestReset(option, THIS->ownNode);
            }
            lv_obj_add_flag(objects.settings_reset_panel, LV_OBJ_FLAG_HIDDEN);
            lv_group_focus_obj(objects.basic_settings_reset_button);
            break;
        }
        case eDisplayMode: {
            meshtastic_Config_DisplayConfig &display = THIS->db.config.display;
            meshtastic_Config_BluetoothConfig &bluetooth = THIS->db.config.bluetooth;
            display.displaymode = meshtastic_Config_DisplayConfig_DisplayMode_DEFAULT;
            bluetooth.enabled = true;
            THIS->controller->sendConfig(meshtastic_Config_DisplayConfig{display}, THIS->ownNode);
            THIS->controller->sendConfig(meshtastic_Config_BluetoothConfig{bluetooth}, THIS->ownNode);
            THIS->controller->requestReboot(5, THIS->ownNode);
            lv_screen_load_anim(objects.blank_screen, LV_SCR_LOAD_ANIM_FADE_OUT, 4000, 1000, false);
            lv_obj_add_flag(objects.reboot_panel, LV_OBJ_FLAG_HIDDEN);
            lv_obj_add_flag(objects.settings_reboot_panel, LV_OBJ_FLAG_HIDDEN);
            break;
        }
        case eModifyChannel: {
            meshtastic_ChannelSettings_psk_t psk = {};
            const char *name = lv_textarea_get_text(objects.settings_modify_channel_name_textarea);
            const char *base64 = lv_textarea_get_text(objects.settings_modify_channel_psk_textarea);
            uint8_t btn_id = (unsigned long)objects.settings_modify_channel_name_textarea->user_data;
            int8_t ch = (signed long)THIS->ch_label[btn_id]->user_data;

            if (strlen(base64) == 0 && strlen(name) == 0) {
                // delete channel
                THIS->channel_scratch[ch].role = meshtastic_Channel_Role_DISABLED;
                THIS->channel_scratch[ch].settings.psk.size = 0;
                memset(THIS->channel_scratch[ch].settings.name, 0, sizeof(THIS->channel_scratch[ch].settings.name));
                memset(THIS->channel_scratch[ch].settings.psk.bytes, 0, sizeof(THIS->channel_scratch[ch].settings.psk.bytes));
                THIS->channel_scratch[ch].has_settings = false;
                lv_label_set_text(THIS->ch_label[btn_id], _("<unset>"));
                THIS->activeSettings = eChannel;
            } else {
                int paddings = (4 - strlen(base64) % 4) % 4;
                while (paddings-- > 0) {
                    lv_textarea_add_text(objects.settings_modify_channel_psk_textarea, "=");
                }

                if (THIS->base64ToPsk(lv_textarea_get_text(objects.settings_modify_channel_psk_textarea), psk.bytes, psk.size)) {
                    if (strlen(name) || psk.size) {
                        // TODO: fill temp storage -> user data
                        lv_label_set_text(THIS->ch_label[btn_id], name);
                        strcpy(THIS->channel_scratch[ch].settings.name, name);
                        memcpy(THIS->channel_scratch[ch].settings.psk.bytes, psk.bytes, 32);
                        THIS->channel_scratch[ch].settings.psk.size = psk.size;
                        THIS->activeSettings = eChannel;
                    }
                }
                THIS->channel_scratch[ch].role = (ch == 0) ? meshtastic_Channel_Role_PRIMARY : meshtastic_Channel_Role_SECONDARY;
            }
            if (THIS->activeSettings == eChannel) {
                lv_obj_add_flag(objects.settings_modify_channel_panel, LV_OBJ_FLAG_HIDDEN);
                THIS->enablePanel(objects.settings_channel_panel);
                lv_group_focus_obj(objects.settings_channel0_button);
            }
            return;
        }
        default:
            ILOG_ERROR("Unhandled ok event");
            break;
        }
        THIS->enablePanel(objects.controller_panel);
        THIS->enablePanel(objects.tab_page_basic_settings);
        THIS->activeSettings = eNone;
    }
}

/**
 * @brief Cancel button user widget handling
 *
 * @param e
 */
void TFTView_320x240::ui_event_cancel(lv_event_t *e)
{
    lv_event_code_t event_code = lv_event_get_code(e);
    if (event_code == LV_EVENT_CLICKED) {
        switch (THIS->activeSettings) {
        case TFTView_320x240::eSetup: {
            THIS->ui_set_active(objects.home_button, objects.home_panel, objects.top_panel);
            // lv_obj_add_flag(objects.initial_setup_panel, LV_OBJ_FLAG_HIDDEN);
            lv_group_focus_obj(objects.home_button);
            break;
        }
        case TFTView_320x240::eUsername: {
            lv_obj_add_flag(objects.settings_username_panel, LV_OBJ_FLAG_HIDDEN);
            lv_group_focus_obj(objects.basic_settings_user_button);
            break;
        }
        case TFTView_320x240::eDeviceRole: {
            lv_obj_add_flag(objects.settings_device_role_panel, LV_OBJ_FLAG_HIDDEN);
            lv_group_focus_obj(objects.basic_settings_role_button);
            break;
        }
        case TFTView_320x240::eRegion: {
            lv_obj_add_flag(objects.settings_region_panel, LV_OBJ_FLAG_HIDDEN);
            lv_group_focus_obj(objects.basic_settings_region_button);
            break;
        }
        case TFTView_320x240::eModemPreset: {
            lv_obj_add_flag(objects.settings_modem_preset_panel, LV_OBJ_FLAG_HIDDEN);
            lv_group_focus_obj(objects.basic_settings_modem_preset_button);
            break;
        }
        case TFTView_320x240::eChannel: {
            delete[] THIS->channel_scratch;
            lv_obj_add_flag(objects.settings_channel_panel, LV_OBJ_FLAG_HIDDEN);
            lv_group_focus_obj(objects.basic_settings_channel_button);
            break;
        }
        case TFTView_320x240::eWifi: {
            lv_obj_add_flag(objects.settings_wifi_panel, LV_OBJ_FLAG_HIDDEN);
            THIS->enablePanel(objects.home_panel);
            lv_group_focus_obj(objects.home_wlan_button);
            break;
        }
        case TFTView_320x240::eLanguage: {
            lv_obj_add_flag(objects.settings_language_panel, LV_OBJ_FLAG_HIDDEN);
            lv_group_focus_obj(objects.basic_settings_language_button);
            break;
        }
        case TFTView_320x240::eScreenTimeout: {
            lv_obj_add_flag(objects.settings_screen_timeout_panel, LV_OBJ_FLAG_HIDDEN);
            lv_group_focus_obj(objects.basic_settings_timeout_button);
            break;
        }
        case eScreenLock: {
            lv_obj_add_flag(objects.settings_screen_lock_panel, LV_OBJ_FLAG_HIDDEN);
            lv_group_focus_obj(objects.basic_settings_screen_lock_button);
            break;
        }
        case TFTView_320x240::eScreenBrightness: {
            lv_obj_add_flag(objects.settings_brightness_panel, LV_OBJ_FLAG_HIDDEN);
            lv_group_focus_obj(objects.basic_settings_brightness_button);
            // revert to old brightness value
            uint32_t old_brightness = THIS->db.uiConfig.screen_brightness;
            THIS->displaydriver->setBrightness((uint8_t)old_brightness);
            break;
        }
        case TFTView_320x240::eTheme: {
            lv_obj_add_flag(objects.settings_theme_panel, LV_OBJ_FLAG_HIDDEN);
            lv_group_focus_obj(objects.basic_settings_theme_button);
            break;
        }
        case TFTView_320x240::eInputControl: {
            lv_obj_add_flag(objects.settings_input_control_panel, LV_OBJ_FLAG_HIDDEN);
            lv_group_focus_obj(objects.basic_settings_input_button);
            break;
        }
        case TFTView_320x240::eAlertBuzzer: {
            lv_obj_add_flag(objects.settings_alert_buzzer_panel, LV_OBJ_FLAG_HIDDEN);
            lv_group_focus_obj(objects.basic_settings_alert_button);
            break;
        }
        case TFTView_320x240::eBackupRestore: {
            lv_obj_add_flag(objects.settings_backup_restore_panel, LV_OBJ_FLAG_HIDDEN);
            lv_group_focus_obj(objects.basic_settings_backup_restore_button);
            break;
        }
        case TFTView_320x240::eReset: {
            lv_obj_add_flag(objects.settings_reset_panel, LV_OBJ_FLAG_HIDDEN);
            lv_group_focus_obj(objects.basic_settings_reset_button);
            break;
        }
        case TFTView_320x240::eDisplayMode: {
            lv_obj_add_flag(objects.settings_reboot_panel, LV_OBJ_FLAG_HIDDEN);
            lv_group_focus_obj(objects.basic_settings_reset_button);
            break;
        }
        case TFTView_320x240::eModifyChannel: {
            lv_obj_add_flag(objects.settings_modify_channel_panel, LV_OBJ_FLAG_HIDDEN);
            lv_group_focus_obj(objects.settings_channel0_button);
            THIS->enablePanel(objects.settings_channel_panel);
            THIS->activeSettings = eChannel;
            return;
        }
        default:
            ILOG_ERROR("Unhandled cancel event");
            break;
        }

        THIS->enablePanel(objects.controller_panel);
        THIS->enablePanel(objects.tab_page_basic_settings);
        THIS->activeSettings = eNone;
    }
}

// end button event handlers

void TFTView_320x240::ui_event_screen_timeout_slider(lv_event_t *e)
{
    lv_obj_t *slider = lv_event_get_target_obj(e);
    char buf[20];
    uint32_t value = lv_slider_get_value(slider);
    if (value > 5)
        value -= value % 5;
    if (value == 0)
        lv_snprintf(buf, sizeof(buf), _("Timeout: off"));
    else
        lv_snprintf(buf, sizeof(buf), _("Timeout: %ds"), value);
    lv_label_set_text(objects.settings_screen_timeout_label, buf);
}

void TFTView_320x240::ui_event_brightness_slider(lv_event_t *e)
{
    lv_obj_t *slider = lv_event_get_target_obj(e);
    char buf[20];
    lv_snprintf(buf, sizeof(buf), _("Brightness: %d%%"), (int)lv_slider_get_value(slider));
    lv_label_set_text(objects.settings_brightness_label, buf);
    THIS->displaydriver->setBrightness((uint8_t)(lv_slider_get_value(slider) * 255 / 100));
}

void TFTView_320x240::ui_event_frequency_slot_slider(lv_event_t *e)
{
    lv_obj_t *slider = lv_event_get_target_obj(e);
    char buf[40];
    uint32_t channel = (uint32_t)lv_slider_get_value(slider);
    sprintf(buf, _("FrequencySlot: %d (%g MHz)"), channel,
            LoRaPresets::getRadioFreq(THIS->db.config.lora.region,
                                      THIS->val2preset(lv_dropdown_get_selected(objects.settings_modem_preset_dropdown)),
                                      channel));
    lv_label_set_text(objects.frequency_slot_label, buf);
}

void TFTView_320x240::ui_event_modem_preset_dropdown(lv_event_t *e)
{
    lv_obj_t *dropdown = lv_event_get_target_obj(e);
    meshtastic_Config_LoRaConfig_ModemPreset preset = THIS->val2preset(lv_dropdown_get_selected(dropdown));
    uint32_t numChannels = LoRaPresets::getNumChannels(THIS->db.config.lora.region, preset);
    if (numChannels == 0) {
        // preset not possible for this region, revert
        lv_dropdown_set_selected(dropdown, THIS->db.config.lora.modem_preset);
        numChannels = LoRaPresets::getNumChannels(THIS->db.config.lora.region, THIS->db.config.lora.modem_preset);
        return;
    }

    uint32_t channel = LoRaPresets::getDefaultSlot(THIS->db.config.lora.region, preset, THIS->db.channel[0].settings.name);
    if (channel > numChannels)
        channel = 1;
    lv_slider_set_range(objects.frequency_slot_slider, 1, numChannels);
    lv_slider_set_value(objects.frequency_slot_slider, channel, LV_ANIM_ON);

    char buf[40];
    sprintf(buf, _("FrequencySlot: %d (%g MHz)"), channel,
            LoRaPresets::getRadioFreq(THIS->db.config.lora.region, preset, channel));
    lv_label_set_text(objects.frequency_slot_label, buf);
}

void TFTView_320x240::ui_event_setup_region_dropdown(lv_event_t *e) {}

// animations
void TFTView_320x240::ui_anim_node_panel_cb(void *var, int32_t v)
{
    lv_obj_set_height((lv_obj_t *)var, v);
}

void TFTView_320x240::ui_anim_radar_cb(void *var, int32_t r)
{
    lv_img_set_angle(objects.radar_beam, r);
}

/**
 * @brief Dynamically show user widget
 *        First a panel is created where the widget is located in, then the widget is drawn.
 *        "active_widget" contains the surrounding panel which must be destroyed
 *        to remove the widget from the screen (e.g. by pressing OK/Cancel).
 *
 * @param func
 */
void TFTView_320x240::showUserWidget(UserWidgetFunc createWidget)
{
    lv_obj_t *obj = lv_obj_create(objects.main_screen);
    lv_obj_set_pos(obj, 39, 25);
    lv_obj_set_size(obj, LV_PCT(88), LV_PCT(90));
    lv_obj_add_flag(obj, LV_OBJ_FLAG_HIDDEN);
    lv_obj_clear_flag(obj, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_style_bg_color(obj, colorDarkGray, ((lv_style_selector_t)LV_PART_MAIN | (lv_style_selector_t)LV_STATE_DEFAULT));
    lv_obj_set_style_border_width(obj, 0, ((lv_style_selector_t)LV_PART_MAIN | (lv_style_selector_t)LV_STATE_DEFAULT));
    lv_obj_set_style_radius(obj, 0, ((lv_style_selector_t)LV_PART_MAIN | (lv_style_selector_t)LV_STATE_DEFAULT));
    activeWidget = obj;

    createWidget(activeWidget, NULL, 0);
}

void TFTView_320x240::handleAddMessage(char *msg)
{
    // retrieve nodeNum + channel from activeMsgContainer
    uint32_t to = UINT32_MAX;
    uint8_t ch = 0;
    uint8_t hopLimit = db.config.lora.hop_limit;
    uint32_t requestId;
    uint32_t channelOrNode = (unsigned long)activeMsgContainer->user_data;
    bool usePkc = false;

    auto callback = [this](const ResponseHandler::Request &req, ResponseHandler::EventType evt, int32_t pass) {
        this->onTextMessageCallback(req, evt, pass);
    };

    if (channelOrNode < c_max_channels) {
        ch = (uint8_t)channelOrNode;
        requestId = requests.addRequest(ch, ResponseHandler::TextMessageRequest, (void *)(long)ch, callback);
    } else {
        // Same hazard as showMessages: never dereference a node panel we do not have. Dropping the
        // message is bad; crashing with it half-typed is worse.
        auto destIt = nodes.find(channelOrNode);
        if (destIt == nodes.end() || !destIt->second) {
            ILOG_WARN("handleAddMessage: no node panel for 0x%08x, not sending", (unsigned)channelOrNode);
            return;
        }
        ch = (uint8_t)(unsigned long)destIt->second->user_data;
        to = channelOrNode;
        usePkc = (unsigned long)destIt->second->LV_OBJ_IDX(node_bat_idx)->user_data; // hasKey
        requestId = requests.addRequest(to, ResponseHandler::TextMessageRequest, (void *)to, callback);
        // trial: hoplimit optimization for direct text messages
        int8_t hopsAway = (signed long)destIt->second->LV_OBJ_IDX(node_sig_idx)->user_data;
        if (hopsAway < 0)
            hopsAway = db.config.lora.hop_limit;
        hopLimit = (hopsAway < db.config.lora.hop_limit ? hopsAway + 1 : hopsAway);
    }

    // tweak to allow multiple lines in single line text area
    for (int i = 0; i < strlen(msg); i++)
        if (msg[i] == CR_REPLACEMENT)
            msg[i] = '\n';

    controller->sendTextMessage(to, ch, hopLimit, actTime, requestId, usePkc, msg);
    addMessage(activeMsgContainer, actTime, requestId, msg, LogMessage::eNone);
}

/**
 * display message that has just been written and sent out
 */
void TFTView_320x240::addMessage(lv_obj_t *container, uint32_t msgTime, uint32_t requestId, char *msg,
                                 LogMessage::MsgStatus status)
{
    lv_obj_t *hiddenPanel = lv_obj_create(container);
    lv_obj_set_width(hiddenPanel, lv_pct(100));
    lv_obj_set_height(hiddenPanel, LV_SIZE_CONTENT);
    lv_obj_set_align(hiddenPanel, LV_ALIGN_CENTER);
    lv_obj_clear_flag(hiddenPanel, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_style_radius(hiddenPanel, 0, ((lv_style_selector_t)LV_PART_MAIN | (lv_style_selector_t)LV_STATE_DEFAULT));
    add_style_panel_style(hiddenPanel);

    lv_obj_set_style_border_width(hiddenPanel, 0, ((lv_style_selector_t)LV_PART_MAIN | (lv_style_selector_t)LV_STATE_DEFAULT));
    lv_obj_set_style_pad_left(hiddenPanel, 0, ((lv_style_selector_t)LV_PART_MAIN | (lv_style_selector_t)LV_STATE_DEFAULT));
    lv_obj_set_style_pad_right(hiddenPanel, 0, ((lv_style_selector_t)LV_PART_MAIN | (lv_style_selector_t)LV_STATE_DEFAULT));
    lv_obj_set_style_pad_top(hiddenPanel, 0, ((lv_style_selector_t)LV_PART_MAIN | (lv_style_selector_t)LV_STATE_DEFAULT));
    lv_obj_set_style_pad_bottom(hiddenPanel, 0, ((lv_style_selector_t)LV_PART_MAIN | (lv_style_selector_t)LV_STATE_DEFAULT));
    hiddenPanel->user_data = (void *)requestId;

    // add timestamp
    char buf[284]; // 237 + 4 + 40 + 2 + 1
    buf[0] = '\0';
    uint32_t len = timestamp(buf, msgTime, status == LogMessage::eNone);
    strcat(&buf[len], msg);

    lv_obj_t *textLabel = lv_label_create(hiddenPanel);
    // calculate expected size of text bubble, to make it look nicer
    lv_coord_t width = lv_txt_get_width(buf, strlen(buf), &ui_font_montserrat_12, 0);
    lv_obj_set_width(textLabel, std::max<int32_t>(std::min<int32_t>(width, 200) + 10, 40));
    lv_obj_set_height(textLabel, LV_SIZE_CONTENT);
    lv_obj_set_y(textLabel, 0);
    lv_obj_set_align(textLabel, LV_ALIGN_RIGHT_MID);
    lv_label_set_text(textLabel, buf);

    add_style_chat_message_style(textLabel);

    lv_obj_scroll_to_view(hiddenPanel, LV_ANIM_ON);
    lv_obj_move_foreground(objects.message_input_area);

    switch (status) {
    case LogMessage::eHeard:
        lv_obj_set_style_border_color(textLabel, colorYellow,
                                      ((lv_style_selector_t)LV_PART_MAIN | (lv_style_selector_t)LV_STATE_DEFAULT));
        break;
    case LogMessage::eAcked:
        lv_obj_set_style_border_color(textLabel, colorBlueGreen,
                                      ((lv_style_selector_t)LV_PART_MAIN | (lv_style_selector_t)LV_STATE_DEFAULT));
        break;
    case LogMessage::eFailed:
        lv_obj_set_style_border_color(textLabel, colorRed,
                                      ((lv_style_selector_t)LV_PART_MAIN | (lv_style_selector_t)LV_STATE_DEFAULT));
        break;
    default:
        break;
    }
}

void TFTView_320x240::addNode(uint32_t nodeNum, uint8_t ch, const char *userShort, const char *userLong, uint32_t lastHeard,
                              eRole role, bool hasKey, bool unmessagable)
{
    // lv_obj nodesPanel children  |  user data (4 bytes)
    // ==================================================
    // [0]: img                    | role
    // [1]: btn                    | ll group
    // [2]: lbl user long          | nodeNum
    // [3]: lbl user short         | userShort (4 chars)
    // [4]: lbl battery            | hasKey
    // [5]: lbl lastHeard          | lastHeard / curtime
    // [6]: lbl signal (or hops)   | hops away
    // [7]: lbl position 1         | lat
    // [8]: lbl position 2         | lon
    // [9]: lbl telemetry 1        |
    // [10]: lbl telemetry 2       | iaq
    // panel user_data: ch

    ILOG_DEBUG("addNode(%d): num=0x%08x, lastseen=%d, name=%s(%s), role=%d", nodeCount, nodeNum, lastHeard, userLong, userShort,
               role);
    // ⛔ CHURN LIMIT - this is the bug that has been crashing the device.
    //
    // Captured on 2026-09-19 with a twice-a-second heap ticker:
    //     addNode(60): num=0x0a58b148 ...   removing oldest node 0x2c50dd53
    //     addNode(60): num=0x2c50dd53 ...   removing oldest node 0x0a58b148
    //     addNode(60): num=0x0a58b148 ...   removing oldest node 0x2c50dd53
    // Two nodes evicting each other as fast as packets arrived, each cycle building and
    // tearing down a whole LVGL node panel. Free INTERNAL heap fell to 664 BYTES, and the
    // all-time low for a boot has been measured at 216. That is exactly where this
    // device's crash log sits (ram_low=1k / 2k, restart=CRASH).
    //
    // It happens whenever the view is full and an evicted node comes straight back on its
    // next packet, which on a busy mesh is constant. The cap itself is not the problem -
    // the unbounded rebuilding is. So: allow the list to turn over, but never more than a
    // few times a second. Past that, the newcomer is simply not shown until things settle.
    // A node missing from MUI's list for a few seconds is invisible; a device that reboots
    // is not.
    {
        static uint32_t churnWindowMs = 0;
        static uint8_t churnCount = 0;
        const uint32_t nowMs = lv_tick_get();
        if (nowMs - churnWindowMs > 1000) {
            churnWindowMs = nowMs;
            churnCount = 0;
        }
        if (nodeCount >= MAX_NUM_NODES_VIEW) {
            if (churnCount >= 4) {
                static uint32_t lastMoan = 0;
                if (nowMs - lastMoan > 10000) { // do not flood the log with this
                    lastMoan = nowMs;
                    ILOG_WARN("node list full and churning; not adding 0x%08x for now", (unsigned)nodeNum);
                }
                return;
            }
            churnCount++;
        }
    }
    // ⏱ TIME IT. pkt-v4 (node_info) showed up in two 30-second freeze records, and addNode
    // builds a whole LVGL panel - object, labels, images - per node, with 229 of them arriving
    // in one burst during a config sync. That is a plausible cause and NOT yet a proven one:
    // the breadcrumb persists after the last packet, so the stall could equally be after it.
    // The same trap already produced one wrong answer today (1s-tick actually covered a 60s
    // block), so this measures instead of assuming.
    const uint32_t addStart = millis();

    while (nodeCount >= MAX_NUM_NODES_VIEW) {
        purgeNode(nodeNum);
    }

    lv_obj_t *p = lv_obj_create(objects.nodes_panel);
    lv_ll_t *lv_group_ll = &lv_group_get_default()->obj_ll;

    p->user_data = (void *)(uint32_t)ch;
    nodes[nodeNum] = p;
    nodeCount++;

    // NodePanel
    lv_obj_set_pos(p, LV_PCT(0), 0);
    lv_obj_set_size(p, LV_PCT(100), 53);
    lv_obj_set_align(p, LV_ALIGN_CENTER);
    lv_obj_set_style_pad_top(p, 0, ((lv_style_selector_t)LV_PART_MAIN | (lv_style_selector_t)LV_STATE_DEFAULT));
    lv_obj_set_style_pad_bottom(p, 0, ((lv_style_selector_t)LV_PART_MAIN | (lv_style_selector_t)LV_STATE_DEFAULT));
    lv_obj_remove_flag(p, lv_obj_flag_t(LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_PRESS_LOCK | LV_OBJ_FLAG_CLICK_FOCUSABLE |
                                        LV_OBJ_FLAG_GESTURE_BUBBLE | LV_OBJ_FLAG_SNAPPABLE | LV_OBJ_FLAG_SCROLLABLE));
    add_style_node_panel_style(p);

    // NodeImage
    lv_obj_t *img = lv_img_create(p);
    setNodeImage(nodeNum, role, unmessagable, img);
    lv_obj_set_pos(img, -5, 3);
    lv_obj_set_size(img, 32, 32);
    lv_obj_clear_flag(img, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_style_radius(img, 6, ((lv_style_selector_t)LV_PART_MAIN | (lv_style_selector_t)LV_STATE_DEFAULT));
    lv_obj_set_style_bg_opa(img, 255, ((lv_style_selector_t)LV_PART_MAIN | (lv_style_selector_t)LV_STATE_DEFAULT));
    lv_obj_set_style_border_opa(img, 255, ((lv_style_selector_t)LV_PART_MAIN | (lv_style_selector_t)LV_STATE_DEFAULT));
    lv_obj_set_style_border_width(img, 2, ((lv_style_selector_t)LV_PART_MAIN | (lv_style_selector_t)LV_STATE_DEFAULT));
    if (!hasKey) {
        lv_obj_set_style_border_color(img, colorRed, ((lv_style_selector_t)LV_PART_MAIN | (lv_style_selector_t)LV_STATE_DEFAULT));
    }
    if (unmessagable) {
        // node role icon is not clickable and replaced with a cancelled icon
        img->user_data = (void *)eRole::unmessagable;
    } else {
        img->user_data = (void *)role;
    }

    // NodeButton
    lv_obj_t *nodeButton = lv_btn_create(p);
    lv_obj_set_pos(nodeButton, 0, 0);
    lv_obj_set_size(nodeButton, LV_PCT(106), LV_PCT(100));
    add_style_node_button_style(nodeButton);
    lv_obj_set_align(nodeButton, LV_ALIGN_CENTER);
    lv_obj_add_flag(nodeButton, LV_OBJ_FLAG_SCROLL_ON_FOCUS);
    lv_obj_set_style_shadow_width(nodeButton, 0, ((lv_style_selector_t)LV_PART_MAIN | (lv_style_selector_t)LV_STATE_DEFAULT));
    lv_obj_set_style_max_height(nodeButton, 132, ((lv_style_selector_t)LV_PART_MAIN | (lv_style_selector_t)LV_STATE_DEFAULT));
    lv_obj_set_style_min_height(nodeButton, 50, ((lv_style_selector_t)LV_PART_MAIN | (lv_style_selector_t)LV_STATE_DEFAULT));
    nodeButton->user_data = _lv_ll_get_tail(lv_group_ll);

    // UserNameLabel
    lv_obj_t *ln_lbl = lv_label_create(p);
    lv_obj_set_pos(ln_lbl, -5, 35);
    lv_obj_set_size(ln_lbl, LV_PCT(80), LV_SIZE_CONTENT);
    lv_label_set_long_mode(ln_lbl, LV_LABEL_LONG_SCROLL);
    lv_label_set_text(ln_lbl, userLong);
    ln_lbl->user_data = (void *)nodeNum;
    lv_obj_set_style_align(ln_lbl, LV_ALIGN_TOP_LEFT,
                           ((lv_style_selector_t)LV_PART_MAIN | (lv_style_selector_t)LV_STATE_DEFAULT));

    // UserNameShortLabel
    lv_obj_t *sn_lbl = lv_label_create(p);
    lv_obj_set_pos(sn_lbl, 30, 10);
    lv_obj_set_size(sn_lbl, LV_SIZE_CONTENT, LV_SIZE_CONTENT);
    lv_label_set_long_mode(sn_lbl, LV_LABEL_LONG_WRAP);
    lv_obj_set_style_align(sn_lbl, LV_ALIGN_TOP_LEFT,
                           ((lv_style_selector_t)LV_PART_MAIN | (lv_style_selector_t)LV_STATE_DEFAULT));
    lv_obj_set_style_text_font(sn_lbl, &ui_font_montserrat_14,
                               ((lv_style_selector_t)LV_PART_MAIN | (lv_style_selector_t)LV_STATE_DEFAULT));
    // if short name contains only non-printable glyphs replace with short id
    if (lv_txt_get_width(userShort, strlen(userShort), &ui_font_montserrat_14, 0) <= 4) {
        lv_label_set_text_fmt(sn_lbl, "%04x", nodeNum & 0xffff);
    } else {
        lv_label_set_text(sn_lbl, userShort);
    }
    char *modUserShort = lv_label_get_text(sn_lbl);

    // keep a copy of the (4-byte) short name for use in many other widgets
    char *userData = (char *)&(sn_lbl->user_data);
    userData[0] = modUserShort[0];
    if (userData[0] == 0x00)
        userData[0] = ' ';
    userData[1] = modUserShort[1];
    if (userData[1] == 0x00)
        userData[1] = ' ';
    userData[2] = modUserShort[2];
    if (userData[2] == 0x00)
        userData[2] = ' ';
    userData[3] = modUserShort[3];
    if (userData[3] == 0x00)
        userData[3] = ' ';

    //  BatteryLabel
    lv_obj_t *ui_BatteryLabel = lv_label_create(p);
    lv_obj_set_pos(ui_BatteryLabel, 8, 17);
    lv_obj_set_size(ui_BatteryLabel, LV_SIZE_CONTENT, LV_SIZE_CONTENT);
    lv_obj_set_align(ui_BatteryLabel, LV_ALIGN_TOP_RIGHT);
    lv_label_set_text(ui_BatteryLabel, "");
    lv_obj_set_style_text_align(ui_BatteryLabel, LV_TEXT_ALIGN_RIGHT,
                                ((lv_style_selector_t)LV_PART_MAIN | (lv_style_selector_t)LV_STATE_DEFAULT));
    ui_BatteryLabel->user_data = (void *)hasKey;
    // LastHeardLabel
    lv_obj_t *ui_lastHeardLabel = lv_label_create(p);
    lv_obj_set_pos(ui_lastHeardLabel, 8, 33);
    lv_obj_set_size(ui_lastHeardLabel, LV_SIZE_CONTENT, LV_SIZE_CONTENT);
    lv_obj_set_style_align(ui_lastHeardLabel, LV_ALIGN_TOP_RIGHT,
                           ((lv_style_selector_t)LV_PART_MAIN | (lv_style_selector_t)LV_STATE_DEFAULT));
    lv_label_set_long_mode(ui_lastHeardLabel, LV_LABEL_LONG_CLIP);

    // TODO: devices without actual time will report all nodes as lastseen = now
    if (lastHeard) {
        lastHeard = std::min(curtime, (time_t)lastHeard); // adapt values too large

        char buf[20];
        bool isOnline = lastHeardToString(lastHeard, buf);
        lv_label_set_text(ui_lastHeardLabel, buf);
        if (isOnline) {
            nodesOnline++;
        }
    } else {
        lv_label_set_text(ui_lastHeardLabel, "");
    }

    lv_obj_set_style_text_align(ui_lastHeardLabel, LV_TEXT_ALIGN_RIGHT,
                                ((lv_style_selector_t)LV_PART_MAIN | (lv_style_selector_t)LV_STATE_DEFAULT));
    ui_lastHeardLabel->user_data = (void *)lastHeard;
    // SignalLabel / hopsAway
    lv_obj_t *ui_SignalLabel = lv_label_create(p);
    lv_obj_set_width(ui_SignalLabel, LV_SIZE_CONTENT);
    lv_obj_set_height(ui_SignalLabel, LV_SIZE_CONTENT);
    lv_obj_set_pos(ui_SignalLabel, 8, 1);
    lv_obj_set_align(ui_SignalLabel, LV_ALIGN_TOP_RIGHT);
    lv_label_set_text(ui_SignalLabel, "");
    ui_SignalLabel->user_data = (void *)-1; // TODO viaMqtt; // used for filtering (applyNodesFilter)
    // PositionLabel
    lv_obj_t *ui_PositionLabel = lv_label_create(p);
    lv_obj_set_pos(ui_PositionLabel, -5, 49);
    lv_obj_set_size(ui_PositionLabel, 120, LV_SIZE_CONTENT);
    lv_label_set_long_mode(ui_PositionLabel, LV_LABEL_LONG_CLIP);
    lv_label_set_text(ui_PositionLabel, "");
    lv_obj_set_style_align(ui_PositionLabel, LV_ALIGN_TOP_LEFT,
                           ((lv_style_selector_t)LV_PART_MAIN | (lv_style_selector_t)LV_STATE_DEFAULT));
    lv_obj_set_style_text_color(ui_PositionLabel, colorBlueGreen,
                                ((lv_style_selector_t)LV_PART_MAIN | (lv_style_selector_t)LV_STATE_DEFAULT));
    ui_PositionLabel->user_data = 0; // store latitude
    // Position2Label
    lv_obj_t *ui_Position2Label = lv_label_create(p);
    lv_obj_set_pos(ui_Position2Label, -5, 63);
    lv_obj_set_size(ui_Position2Label, 108, LV_SIZE_CONTENT);
    lv_label_set_long_mode(ui_Position2Label, LV_LABEL_LONG_SCROLL);
    lv_label_set_text(ui_Position2Label, "");
    lv_obj_set_style_align(ui_Position2Label, LV_ALIGN_TOP_LEFT,
                           ((lv_style_selector_t)LV_PART_MAIN | (lv_style_selector_t)LV_STATE_DEFAULT));
    ui_Position2Label->user_data = 0; // store longitude
    // Telemetry1Label
    lv_obj_t *ui_Telemetry1Label = lv_label_create(p);
    lv_obj_set_pos(ui_Telemetry1Label, 8, 49);
    lv_obj_set_size(ui_Telemetry1Label, 130, LV_SIZE_CONTENT);
    lv_label_set_long_mode(ui_Telemetry1Label, LV_LABEL_LONG_CLIP);
    lv_label_set_text(ui_Telemetry1Label, "");
    lv_obj_set_style_align(ui_Telemetry1Label, LV_ALIGN_TOP_RIGHT,
                           ((lv_style_selector_t)LV_PART_MAIN | (lv_style_selector_t)LV_STATE_DEFAULT));
    lv_obj_set_style_text_align(ui_Telemetry1Label, LV_TEXT_ALIGN_RIGHT,
                                ((lv_style_selector_t)LV_PART_MAIN | (lv_style_selector_t)LV_STATE_DEFAULT));
    // Telemetry2Label
    lv_obj_t *ui_Telemetry2Label = lv_label_create(p);
    lv_obj_set_pos(ui_Telemetry2Label, 8, 63);
    lv_obj_set_size(ui_Telemetry2Label, 130, LV_SIZE_CONTENT);
    lv_label_set_long_mode(ui_Telemetry2Label, LV_LABEL_LONG_CLIP);
    lv_label_set_text(ui_Telemetry2Label, "");
    lv_obj_set_style_align(ui_Telemetry2Label, LV_ALIGN_TOP_RIGHT,
                           ((lv_style_selector_t)LV_PART_MAIN | (lv_style_selector_t)LV_STATE_DEFAULT));
    lv_obj_set_style_text_align(ui_Telemetry2Label, LV_TEXT_ALIGN_RIGHT,
                                ((lv_style_selector_t)LV_PART_MAIN | (lv_style_selector_t)LV_STATE_DEFAULT));

    // optimisation: hide all 6ix extended labels by default; enable only when set
    // lv_obj_add_flag(ui_lastHeardLabel, LV_OBJ_FLAG_HIDDEN); // lastHeard
    lv_obj_add_flag(ui_BatteryLabel, LV_OBJ_FLAG_HIDDEN); // Autohide battery
    lv_obj_add_flag(ui_SignalLabel, LV_OBJ_FLAG_HIDDEN);  // Autohide signal/hops
    lv_obj_add_flag(ui_PositionLabel, LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_flag(ui_Position2Label, LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_flag(ui_Telemetry1Label, LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_flag(ui_Telemetry2Label, LV_OBJ_FLAG_HIDDEN);

    lv_obj_add_event_cb(nodeButton, ui_event_NodeButton, LV_EVENT_ALL, (void *)nodeNum);

    // move node into new position within nodePanel
    if (lastHeard) {
        lv_obj_t **children = objects.nodes_panel->spec_attr->children;
        int i = objects.nodes_panel->spec_attr->child_cnt - 1;
        while (i > 1) {
            if (lastHeard <= (time_t)(children[i - 1]->LV_OBJ_IDX(node_lh_idx)->user_data))
                break;
            i--;
        }
        if (i >= 1 && i < objects.nodes_panel->spec_attr->child_cnt - 1) {
            lv_obj_move_to_index(p, i);
            // re-arrange the group linked list by moving the new button (now at the tail) into the right position
            void *after = children[i + 1]->LV_OBJ_IDX(node_btn_idx)->user_data;
            _lv_ll_move_before(lv_group_ll, nodeButton->user_data, after);
        }
    }

    if (!nodesChanged) {
        applyNodesFilter(nodeNum);
        updateNodesStatus();
    }

    const uint32_t addMs = millis() - addStart;
    if (addMs > 60)
        ILOG_WARN("addNode SLOW: %lums for 0x%08x (%d nodes)", (unsigned long)addMs, nodeNum, nodeCount);
}

void TFTView_320x240::setMyInfo(uint32_t nodeNum, meshtastic_MyNodeInfo_device_id_t device_id)
{
    ownNode = nodeNum;
    sprintf(db.device_str, "%02x%02x%02x%02x%02x%02x%02x%02x%02x%02x%02x%02x%02x%02x%02x%02x", device_id.bytes[0],
            device_id.bytes[1], device_id.bytes[2], device_id.bytes[3], device_id.bytes[4], device_id.bytes[5],
            device_id.bytes[6], device_id.bytes[7], device_id.bytes[8], device_id.bytes[9], device_id.bytes[10],
            device_id.bytes[11], device_id.bytes[12], device_id.bytes[13], device_id.bytes[14], device_id.bytes[15]);
    ILOG_INFO("own node: 0x%02x(%u) device_id: %s", nodeNum, nodeNum, db.device_str);
}

void TFTView_320x240::setDeviceMetaData(int hw_model, const char *version, bool has_bluetooth, bool has_wifi, bool has_eth,
                                        bool can_shutdown)
{
}

void TFTView_320x240::addOrUpdateNode(uint32_t nodeNum, uint8_t channel, uint32_t lastHeard, const meshtastic_User &cfg)
{
    if (nodes.find(nodeNum) == nodes.end()) {
        addNode(nodeNum, channel, cfg.short_name, cfg.long_name, lastHeard, (MeshtasticView::eRole)cfg.role,
                cfg.public_key.size != 0, cfg.has_is_unmessagable && cfg.is_unmessagable);
    } else {
        updateNode(nodeNum, channel, cfg);
    }
}

/**
 * @brief update node userName and image
 *
 * @param nodeNum
 * @param ch
 * @param userShort
 * @param userLong
 * @param lastHeard
 * @param role
 * @param viaMqtt
 */
// void TFTView_320x240::updateNode(uint32_t nodeNum, uint8_t ch, const char *userShort, const char *userLong, uint32_t lastHeard,
//                                  eRole role, bool hasKey, bool viaMqtt)
void TFTView_320x240::updateNode(uint32_t nodeNum, uint8_t ch, const meshtastic_User &cfg)
{
    db.user = cfg;
    auto it = nodes.find(nodeNum);
    if (it != nodes.end() && it->second) {
        if (it->first == ownNode) {
            // update related settings buttons and store role in image user data
            char buf[30];
            lv_snprintf(buf, sizeof(buf), _("User name: %s"), cfg.short_name);
            lv_label_set_text(objects.basic_settings_user_label, buf);

            char buf1[30], buf2[40];
            lv_dropdown_set_selected(objects.settings_device_role_dropdown,
                                     role2val(meshtastic_Config_DeviceConfig_Role(cfg.role)));
            lv_dropdown_get_selected_str(objects.settings_device_role_dropdown, buf1, sizeof(buf1));
            lv_snprintf(buf2, sizeof(buf2), _("Device Role: %s"), buf1);
            lv_label_set_text(objects.basic_settings_role_label, buf2);

            // update DB
            strcpy(db.short_name, cfg.short_name);
            strcpy(db.long_name, cfg.long_name);
            db.config.device.role = cfg.role;
        }
        lv_label_set_text(it->second->LV_OBJ_IDX(node_lbl_idx), cfg.long_name);
        it->second->LV_OBJ_IDX(node_lbl_idx)->user_data = (void *)nodeNum;
        lv_label_set_text(it->second->LV_OBJ_IDX(node_lbs_idx), cfg.short_name);
        char *userData = (char *)&(it->second->LV_OBJ_IDX(node_lbs_idx)->user_data);
        userData[0] = cfg.short_name[0];
        if (userData[0] == 0x00)
            userData[0] = ' ';
        userData[1] = cfg.short_name[1];
        if (userData[1] == 0x00)
            userData[1] = ' ';
        userData[2] = cfg.short_name[2];
        if (userData[2] == 0x00)
            userData[2] = ' ';
        userData[3] = cfg.short_name[3];
        if (userData[3] == 0x00)
            userData[3] = ' ';

        setNodeImage(nodeNum, (MeshtasticView::eRole)cfg.role, cfg.has_is_unmessagable && cfg.is_unmessagable,
                     it->second->LV_OBJ_IDX(node_img_idx));

        if (cfg.public_key.size != 0) {
            // set border color to bg color
            lv_color_t color =
                lv_obj_get_style_bg_color(it->second->LV_OBJ_IDX(node_img_idx),
                                          ((lv_style_selector_t)LV_PART_MAIN | (lv_style_selector_t)LV_STATE_DEFAULT));
            lv_obj_set_style_border_color(it->second->LV_OBJ_IDX(node_img_idx), color,
                                          ((lv_style_selector_t)LV_PART_MAIN | (lv_style_selector_t)LV_STATE_DEFAULT));
        } else {
            lv_obj_set_style_border_color(it->second->LV_OBJ_IDX(node_img_idx), colorRed,
                                          ((lv_style_selector_t)LV_PART_MAIN | (lv_style_selector_t)LV_STATE_DEFAULT));
        }

        // update chat name
        auto ct = chats.find(it->first);
        if (ct != chats.end()) {
            char buf[64];
            lv_snprintf(buf, sizeof(buf), "%s: %s", lv_label_get_text(it->second->LV_OBJ_IDX(node_lbs_idx)),
                        lv_label_get_text(it->second->LV_OBJ_IDX(node_lbl_idx)));
            lv_label_set_text(ct->second->spec_attr->children[0], buf);
        }
    }
}

void TFTView_320x240::updatePosition(uint32_t nodeNum, int32_t lat, int32_t lon, int32_t alt, uint32_t sats, uint32_t precision)
{
    int32_t altU = abs(alt) < 10000 ? alt : 0;
    char units[3] = {};
    if (db.config.display.units == meshtastic_Config_DisplayConfig_DisplayUnits_METRIC) {
        units[0] = 'm';
    } else {
        units[0] = 'f';
        units[1] = 't';
        altU = int32_t(float(altU) * 3.28084);
    }
    if (nodeNum == ownNode) {
        char buf[64];
        int latSeconds = (int)round(lat * 1e-7 * 3600);
        int latDegrees = latSeconds / 3600;
        latSeconds = abs(latSeconds % 3600);
        int latMinutes = latSeconds / 60;
        latSeconds %= 60;
        char latLetter = (lat > 0) ? 'N' : 'S';

        int lonSeconds = (int)round(lon * 1e-7 * 3600);
        int lonDegrees = lonSeconds / 3600;
        lonSeconds = abs(lonSeconds % 3600);
        int lonMinutes = lonSeconds / 60;
        lonSeconds %= 60;
        char lonLetter = (lon > 0) ? 'E' : 'W';

        if (sats)
            sprintf(buf, "%c%02i° %2i'%02i\"   %u sats\n%c%02i° %2i'%02i\"   %d%s", latLetter, abs(latDegrees), latMinutes,
                    latSeconds, sats, lonLetter, abs(lonDegrees), lonMinutes, lonSeconds, altU, units);
        else
            sprintf(buf, "%c%02i° %2i'%02i\"\n%c%02i° %2i'%02i\"   %d%s", latLetter, abs(latDegrees), latMinutes, latSeconds,
                    lonLetter, abs(lonDegrees), lonMinutes, lonSeconds, altU, units);

        lv_label_set_text(objects.home_location_label, buf);

        if (lat != 0 && lon != 0) {
            hasPosition = true;
            myLatitude = lat;
            myLongitude = lon;

            // go through existing node list and update distance
            // TODO: need incremental update!?
            for (auto &it : nodes) {
                if (it.first != ownNode) {
                    int32_t nlat = (long)it.second->LV_OBJ_IDX(node_pos1_idx)->user_data;
                    int32_t nlon = (long)it.second->LV_OBJ_IDX(node_pos2_idx)->user_data;
                    if (nlat != 0 && nlon != 0) {
                        updateDistance(it.first, nlat, nlon);
                    }
                }
            }
            // update own location on both maps (mesh map + our Maps app)
            if (map)
                map->setGpsPosition(lat * 1e-7, lon * 1e-7);
            if (userMap)
                userMap->setGpsPosition(lat * 1e-7, lon * 1e-7);
        }
    } else {
        if (lat != 0 && lon != 0) {
            if (hasPosition) {
                updateDistance(nodeNum, lat, lon);
            }
            addOrUpdateMap(nodeNum, lat, lon);
        }
    }

    if (lat != 0 && lon != 0) {
        char buf[32];
        sprintf(buf, "%.5f %.5f", lat * 1e-7, lon * 1e-7);
        lv_obj_t *panel = nodes[nodeNum];
        lv_label_set_text(panel->LV_OBJ_IDX(node_pos1_idx), buf);
        if (sats)
            sprintf(buf, "%d%s MSL  %u sats", altU, units, sats);
        sprintf(buf, "%d%s MSL", altU, units);
        lv_label_set_text(panel->LV_OBJ_IDX(node_pos2_idx), buf);
        // store lat/lon in user_data, because we need these values later to calculate the distance to us
        panel->LV_OBJ_IDX(node_pos1_idx)->user_data = (void *)lat;
        panel->LV_OBJ_IDX(node_pos2_idx)->user_data = (void *)lon;
        lv_obj_remove_flag(panel->LV_OBJ_IDX(node_pos1_idx), LV_OBJ_FLAG_HIDDEN);
        lv_obj_remove_flag(panel->LV_OBJ_IDX(node_pos2_idx), LV_OBJ_FLAG_HIDDEN);
    }

    applyNodesFilter(nodeNum);
}

void TFTView_320x240::updateDistance(uint32_t nodeNum, int32_t lat, int32_t lon)
{
    // if we know our position then calculate (simple) distance to other node in km
    float dx = 71.5 * 1e-7 * (myLongitude - lon);
    float dy = 111.3 * 1e-7 * (myLatitude - lat);
    float dist = sqrt(dx * dx + dy * dy);

    // add distance to user short field
    char buf[32];
    char *userData = (char *)&(nodes[nodeNum]->LV_OBJ_IDX(node_lbs_idx)->user_data);
    buf[0] = userData[0];
    buf[1] = userData[1];
    buf[2] = userData[2];
    buf[3] = userData[3];
    buf[4] = '\n';

    if (db.config.display.units == meshtastic_Config_DisplayConfig_DisplayUnits_METRIC) {
        if (dist > 1.0)
            sprintf(&buf[5], "%.1f km ", dist);
        else
            sprintf(&buf[5], "%d m ", (uint32_t)round(dist * 1000));
    } else {
        if (dist > 0.1)
            sprintf(&buf[5], "%.1f mi ", round(dist * 0.621371));
        else
            sprintf(&buf[5], "%d ft ", uint32_t(dist * 3280.84));
    }
    // we used the userShort label to add the distance, so re-arrange a bit the position
    lv_obj_t *userShort = nodes[nodeNum]->LV_OBJ_IDX(node_lbs_idx);
    lv_label_set_text(userShort, buf);
    lv_obj_set_pos(userShort, 30, -1);
}

/**
 * @brief Update battery level and air utilisation
 *
 * @param nodeNum
 * @param bat_level
 * @param voltage
 * @param chUtil
 * @param airUtil
 */
void TFTView_320x240::updateMetrics(uint32_t nodeNum, uint32_t bat_level, float voltage, float chUtil, float airUtil)
{
    auto it = nodes.find(nodeNum);
    if (it != nodes.end()) {
        char buf[48];
        if (it->first == ownNode) {
            sprintf(buf, _("Util %0.1f%%  Air %0.1f%%"), chUtil, airUtil);
            lv_label_set_text(it->second->LV_OBJ_IDX(node_sig_idx), buf);

            // update battery percentage and symbol
            if (bat_level != 0 || voltage != 0) {
                if (bat_level <= 100)
                    sprintf(buf, "%d%%", bat_level);
                else
                    buf[0] = '\0';

                bool alert = false;
                BatteryLevel level;
                BatteryLevel::Status status = level.calcStatus(bat_level, voltage);
                switch (status) {
                case BatteryLevel::Plugged:
                    lv_obj_set_style_bg_image_src(objects.battery_image, &img_battery_plug_image,
                                                  ((lv_style_selector_t)LV_PART_MAIN | (lv_style_selector_t)LV_STATE_DEFAULT));
                    break;
                case BatteryLevel::Charging:
                    lv_obj_set_style_bg_image_src(objects.battery_image, &img_battery_bolt_image,
                                                  ((lv_style_selector_t)LV_PART_MAIN | (lv_style_selector_t)LV_STATE_DEFAULT));
                    break;
                case BatteryLevel::Full:
                    lv_obj_set_style_bg_image_src(objects.battery_image, &img_battery_full_image,
                                                  ((lv_style_selector_t)LV_PART_MAIN | (lv_style_selector_t)LV_STATE_DEFAULT));
                    break;
                case BatteryLevel::Mid:
                    lv_obj_set_style_bg_image_src(objects.battery_image, &img_battery_mid_image,
                                                  ((lv_style_selector_t)LV_PART_MAIN | (lv_style_selector_t)LV_STATE_DEFAULT));
                    break;
                case BatteryLevel::Low:
                    lv_obj_set_style_bg_image_src(objects.battery_image, &img_battery_low_image,
                                                  ((lv_style_selector_t)LV_PART_MAIN | (lv_style_selector_t)LV_STATE_DEFAULT));
                    break;
                case BatteryLevel::Empty:
                    lv_obj_set_style_bg_image_src(objects.battery_image, &img_battery_empty_image,
                                                  ((lv_style_selector_t)LV_PART_MAIN | (lv_style_selector_t)LV_STATE_DEFAULT));
                    break;
                case BatteryLevel::Warn:
                    lv_obj_set_style_bg_image_src(objects.battery_image, &img_battery_empty_warn_image,
                                                  ((lv_style_selector_t)LV_PART_MAIN | (lv_style_selector_t)LV_STATE_DEFAULT));
                    buf[0] = '\0';
                    alert = true;
                    break;
                default:
                    ILOG_ERROR("unhandled battery level %d", status);
                    break;
                }
                Themes::recolorTopLabel(objects.battery_percentage_label, alert);
                lv_obj_set_style_bg_image_recolor_opa(
                    objects.battery_image, 255, ((lv_style_selector_t)LV_PART_MAIN | (lv_style_selector_t)LV_STATE_DEFAULT));
                lv_label_set_text(objects.battery_percentage_label, buf);

                // mirror the reading into the launcher's top-bar battery %
                launcherBatPct = (int)std::min(bat_level, (uint32_t)100); // upstream 57c7bc6 dropped 'shown_level'
                launcherBatPlugged = (status == BatteryLevel::Plugged || status == BatteryLevel::Charging);
                updateLauncherBattery();
            }
        }

        if (bat_level != 0 || voltage != 0) {
            if (bat_level > 100) {
                sprintf(buf, "%0.2fV", voltage);
            } else {
                sprintf(buf, "%d%% %0.2fV", bat_level, voltage);
            }
            lv_label_set_text(it->second->LV_OBJ_IDX(node_bat_idx), buf);
            lv_obj_remove_flag(it->second->LV_OBJ_IDX(node_bat_idx), LV_OBJ_FLAG_HIDDEN);
        }
    }
}

void TFTView_320x240::updateEnvironmentMetrics(uint32_t nodeNum, const meshtastic_EnvironmentMetrics &metrics)
{
    auto it = nodes.find(nodeNum);
    if (it != nodes.end()) {
        char buf[50];
        if (db.config.display.units == meshtastic_Config_DisplayConfig_DisplayUnits_METRIC) {
            if ((int)metrics.relative_humidity > 0) {
                sprintf(buf, "%2.1f°C %d%% %3.1fhPa", metrics.temperature, (int)metrics.relative_humidity,
                        metrics.barometric_pressure);
            } else {
                sprintf(buf, "%2.1f°C %3.1fhPa", metrics.temperature, metrics.barometric_pressure);
            }
        } else {
            if ((int)metrics.relative_humidity > 0) {
                sprintf(buf, "%2.1f°F %d%% %3.1finHg", metrics.temperature * 9 / 5 + 32, (int)metrics.relative_humidity,
                        metrics.barometric_pressure / 33.86f);
            } else {
                sprintf(buf, "%2.1f°F %3.1finHg", metrics.temperature * 9 / 5 + 32, metrics.barometric_pressure / 33.86f);
            }
        }
        lv_label_set_text(it->second->LV_OBJ_IDX(node_tm1_idx), buf);
        lv_obj_remove_flag(it->second->LV_OBJ_IDX(node_tm1_idx), LV_OBJ_FLAG_HIDDEN);

        if (metrics.iaq > 0 && metrics.iaq < 1000) {
            sprintf(buf, "IAQ: %d %.1fV %.1fmA", metrics.iaq, metrics.voltage, metrics.current);
            lv_label_set_text(it->second->LV_OBJ_IDX(node_tm2_idx), buf);
            it->second->LV_OBJ_IDX(node_tm2_idx)->user_data = (void *)(uint32_t)metrics.iaq;
            lv_obj_remove_flag(it->second->LV_OBJ_IDX(node_tm2_idx), LV_OBJ_FLAG_HIDDEN);
        }
        applyNodesFilter(nodeNum);
    }
}

void TFTView_320x240::updateAirQualityMetrics(uint32_t nodeNum, const meshtastic_AirQualityMetrics &metrics)
{
    auto it = nodes.find(nodeNum);
    if (it != nodes.end() && it->first != ownNode) {
        // TODO
        // char buf[32];
        // sprintf(buf, "%d %d", metrics.particles_03um, metrics.pm100_environmental);
        // lv_label_set_text(it->second->LV_OBJ_IDX(node_tm2_idx), buf);
    }
}

void TFTView_320x240::updatePowerMetrics(uint32_t nodeNum, const meshtastic_PowerMetrics &metrics)
{
    auto it = nodes.find(nodeNum);
    if (it != nodes.end() && it->first != ownNode) {
        // TODO
        // char buf[32];
        // sprintf(buf, "%0.1fmA %0.2fV", metrics.ch1_current, metrics.ch1_voltage);
        // lv_label_set_text(it->second->LV_OBJ_IDX(node_tm2_idx), buf);
    }
}

/**
 * update signal strength for direct neighbors
 */
void TFTView_320x240::updateSignalStrength(uint32_t nodeNum, int32_t rssi, float snr)
{
    if (nodeNum != ownNode) {
        auto it = nodes.find(nodeNum);
        if (it != nodes.end()) {
            char buf[32];
            if (rssi == 0 && snr == 0.0) {
                buf[0] = '\0';
            } else {
                sprintf(buf, "rssi: %d snr: %.1f", rssi, snr);
            }
            lv_label_set_text(it->second->LV_OBJ_IDX(node_sig_idx), buf);
            it->second->LV_OBJ_IDX(node_sig_idx)->user_data = 0;
            lv_obj_remove_flag(it->second->LV_OBJ_IDX(node_sig_idx), LV_OBJ_FLAG_HIDDEN);
        }
    }
}

void TFTView_320x240::updateHopsAway(uint32_t nodeNum, uint8_t hopsAway)
{
    if (nodeNum != ownNode) {
        auto it = nodes.find(nodeNum);
        if (it != nodes.end()) {
            char buf[32];
            sprintf(buf, _("hops: %d"), (int)hopsAway);
            lv_label_set_text(it->second->LV_OBJ_IDX(node_sig_idx), buf);
            it->second->LV_OBJ_IDX(node_sig_idx)->user_data = (void *)(unsigned long)hopsAway;
            lv_obj_remove_flag(it->second->LV_OBJ_IDX(node_sig_idx), LV_OBJ_FLAG_HIDDEN);
        }
    }
}

void TFTView_320x240::updateConnectionStatus(const meshtastic_DeviceConnectionStatus &status)
{
    db.connectionStatus = status;
    if (status.has_wifi) {
        if (db.config.network.wifi_enabled || db.config.network.eth_enabled) {
            if (status.wifi.has_status) {
                char buf[20];
                uint32_t ip = status.wifi.status.ip_address;
                sprintf(buf, "%d.%d.%d.%d", ip & 0xff, (ip & 0xff00) >> 8, (ip & 0xff0000) >> 16, (ip & 0xff000000) >> 24);
                lv_label_set_text(objects.home_wlan_label, buf);
                Themes::recolorButton(objects.home_wlan_button, true);
                Themes::recolorText(objects.home_wlan_label, true);
                if (status.wifi.status.is_connected) {
                    lv_obj_set_style_bg_img_src(objects.home_wlan_button, &img_home_wlan_button_image,
                                                ((lv_style_selector_t)LV_PART_MAIN | (lv_style_selector_t)LV_STATE_DEFAULT));
                } else {
                    lv_obj_set_style_bg_img_src(objects.home_wlan_button, &img_home_wlan_off_image,
                                                ((lv_style_selector_t)LV_PART_MAIN | (lv_style_selector_t)LV_STATE_DEFAULT));
                }

                if (status.wifi.status.is_mqtt_connected) {
                    Themes::recolorButton(objects.home_mqtt_button, true, 255);
                    Themes::recolorText(objects.home_mqtt_label, true);
                } else {
                    Themes::recolorButton(objects.home_mqtt_button, db.module_config.mqtt.enabled);
                    Themes::recolorText(objects.home_mqtt_label, false);
                }
            }
        } else {
            Themes::recolorButton(objects.home_wlan_button, false);
            Themes::recolorText(objects.home_wlan_label, false);
            if (status.wifi.status.is_mqtt_connected) {
                Themes::recolorButton(objects.home_mqtt_button, true, 255);
                Themes::recolorText(objects.home_mqtt_label, true);
            } else {
                Themes::recolorButton(objects.home_mqtt_button, db.module_config.mqtt.enabled, 100);
                Themes::recolorText(objects.home_mqtt_label, false);
            }
            lv_obj_set_style_bg_img_src(objects.home_wlan_button, &img_home_wlan_off_image,
                                        ((lv_style_selector_t)LV_PART_MAIN | (lv_style_selector_t)LV_STATE_DEFAULT));
        }
    } else {
        lv_obj_add_flag(objects.home_wlan_label, LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_flag(objects.home_wlan_button, LV_OBJ_FLAG_HIDDEN);
    }

    if (status.has_bluetooth) {
        if (db.config.bluetooth.enabled) {
            if (status.bluetooth.is_connected) {
                char buf[20];
                uint32_t mac = ownNode;
                lv_obj_set_style_text_color(objects.home_bluetooth_label, colorLightGray,
                                            ((lv_style_selector_t)LV_PART_MAIN | (lv_style_selector_t)LV_STATE_DEFAULT));
                sprintf(buf, "??:??:%02x:%02x:%02x:%02x", mac & 0xff, (mac & 0xff00) >> 8, (mac & 0xff0000) >> 16,
                        (mac & 0xff000000) >> 24);
                lv_label_set_text(objects.home_bluetooth_label, buf);
                lv_obj_set_style_bg_opa(objects.home_bluetooth_button, 0,
                                        ((lv_style_selector_t)LV_PART_MAIN | (lv_style_selector_t)LV_STATE_DEFAULT));
                lv_obj_set_style_bg_img_src(objects.home_bluetooth_button, &img_home_bluetooth_on_button_image,
                                            ((lv_style_selector_t)LV_PART_MAIN | (lv_style_selector_t)LV_STATE_DEFAULT));
            } else {
                lv_obj_set_style_text_color(objects.home_bluetooth_label, colorMidGray,
                                            ((lv_style_selector_t)LV_PART_MAIN | (lv_style_selector_t)LV_STATE_DEFAULT));
                lv_obj_set_style_bg_img_src(objects.home_bluetooth_button, &img_home_bluetooth_on_button_image,
                                            ((lv_style_selector_t)LV_PART_MAIN | (lv_style_selector_t)LV_STATE_DEFAULT));
                lv_obj_set_style_bg_img_recolor_opa(objects.home_bluetooth_button, 255,
                                                    ((lv_style_selector_t)LV_PART_MAIN | (lv_style_selector_t)LV_STATE_DEFAULT));
            }
        } else {
            lv_obj_set_style_text_color(objects.home_bluetooth_label, colorMidGray,
                                        ((lv_style_selector_t)LV_PART_MAIN | (lv_style_selector_t)LV_STATE_DEFAULT));
            lv_obj_set_style_bg_img_src(objects.home_bluetooth_button, &img_home_bluetooth_off_button_image,
                                        ((lv_style_selector_t)LV_PART_MAIN | (lv_style_selector_t)LV_STATE_DEFAULT));
            lv_obj_set_style_bg_img_recolor_opa(objects.home_bluetooth_button, 255,
                                                ((lv_style_selector_t)LV_PART_MAIN | (lv_style_selector_t)LV_STATE_DEFAULT));
        }
    } else {
        lv_obj_add_flag(objects.home_bluetooth_label, LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_flag(objects.home_bluetooth_button, LV_OBJ_FLAG_HIDDEN);
    }

    if (status.has_ethernet) {
        if (status.ethernet.status.is_connected) {
            char buf[20];
            uint32_t mac = ownNode;
            sprintf(buf, "??:??:%02x:%02x:%02x:%02x", mac & 0xff000000, mac & 0xff0000, mac & 0xff00, mac & 0xff);
            lv_label_set_text(objects.home_ethernet_label, buf);
            lv_obj_set_style_text_color(objects.home_ethernet_label, colorLightGray,
                                        ((lv_style_selector_t)LV_PART_MAIN | (lv_style_selector_t)LV_STATE_DEFAULT));
            lv_obj_set_style_bg_opa(objects.home_ethernet_button, 0,
                                    ((lv_style_selector_t)LV_PART_MAIN | (lv_style_selector_t)LV_STATE_DEFAULT));
        } else {
            lv_obj_set_style_bg_img_recolor_opa(objects.home_ethernet_button, 255,
                                                ((lv_style_selector_t)LV_PART_MAIN | (lv_style_selector_t)LV_STATE_DEFAULT));
            lv_obj_set_style_text_color(objects.home_ethernet_label, colorMidGray,
                                        ((lv_style_selector_t)LV_PART_MAIN | (lv_style_selector_t)LV_STATE_DEFAULT));
        }
    } else {
        lv_obj_add_flag(objects.home_ethernet_label, LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_flag(objects.home_ethernet_button, LV_OBJ_FLAG_HIDDEN);
    }
}

// ResponseHandler callbacks

void TFTView_320x240::onTextMessageCallback(const ResponseHandler::Request &req, ResponseHandler::EventType evt, int32_t result)
{
    ILOG_DEBUG("onTextMessageCallback: %d %d", evt, result);
    if (evt == ResponseHandler::found) {
        handleTextMessageResponse((unsigned long)req.cookie, req.id, false, result);
    } else if (evt == ResponseHandler::removed) {
        handleTextMessageResponse((unsigned long)req.cookie, req.id, true, result);
    } else {
        ILOG_DEBUG("onTextMessageCallback: timeout!");
    }
}

void TFTView_320x240::onPositionCallback(const ResponseHandler::Request &req, ResponseHandler::EventType evt, int32_t) {}

void TFTView_320x240::onTracerouteCallback(const ResponseHandler::Request &req, ResponseHandler::EventType evt, int32_t) {}

/**
 * handle response from routing
 */
void TFTView_320x240::handleResponse(uint32_t from, const uint32_t id, const meshtastic_Routing &routing,
                                     const meshtastic_MeshPacket &p)
{
    ResponseHandler::Request req{};
    bool ack = false;
    if (from == ownNode) {
        req = requests.findRequest(id);
    } else {
        req = requests.removeRequest(id);
        ack = true;
    }

    if (req.type == ResponseHandler::noRequest) {
        ILOG_WARN("request id 0x%08x not valid (anymore)", id);
    } else {
        ILOG_DEBUG("handleResponse request id 0x%08x", id);
    }
    ILOG_DEBUG("routing tag variant: %d, error: %d", routing.which_variant, routing.error_reason);
    switch (routing.which_variant) {
    case meshtastic_Routing_error_reason_tag: {
        if (routing.error_reason == meshtastic_Routing_Error_NONE) {
            if (req.type == ResponseHandler::TraceRouteRequest) {
                handleTraceRouteResponse(routing);
            } else if (req.type == ResponseHandler::TextMessageRequest) {
                handleTextMessageResponse((unsigned long)req.cookie, id, ack, false);
            } else if (req.type == ResponseHandler::PositionRequest) {
                handlePositionResponse(from, id, p.rx_rssi, p.rx_snr, p.hop_limit == p.hop_start);
            }
        } else if (routing.error_reason == meshtastic_Routing_Error_MAX_RETRANSMIT) {
            ResponseHandler::Request req = requests.removeRequest(id);
            if (req.type == ResponseHandler::TraceRouteRequest) {
                handleTraceRouteResponse(routing);
            } else if (req.type == ResponseHandler::TextMessageRequest) {
                handleTextMessageResponse((unsigned long)req.cookie, id, ack, true);
            }
        } else if (routing.error_reason == meshtastic_Routing_Error_NO_RESPONSE) {
            if (req.type == ResponseHandler::PositionRequest) {
                handlePositionResponse(from, id, p.rx_rssi, p.rx_snr, p.hop_limit == p.hop_start);
            }
        } else if (routing.error_reason == meshtastic_Routing_Error_NO_CHANNEL ||
                   routing.error_reason == meshtastic_Routing_Error_PKI_UNKNOWN_PUBKEY) {
            if (req.type == ResponseHandler::TextMessageRequest) {
                handleTextMessageResponse((unsigned long)req.cookie, id, ack, true);
                // we probably have a wrong key; mark it as bad and don't use in future
                if ((unsigned long)nodes[from]->LV_OBJ_IDX(node_bat_idx)->user_data == 1) {
                    ILOG_DEBUG("public key mismatch");
                    nodes[from]->LV_OBJ_IDX(node_bat_idx)->user_data = (void *)2;
                    lv_obj_set_style_border_color(nodes[from]->LV_OBJ_IDX(node_img_idx), colorRed,
                                                  ((lv_style_selector_t)LV_PART_MAIN | (lv_style_selector_t)LV_STATE_DEFAULT));
                    lv_obj_set_style_bg_image_src(objects.top_messages_node_image, &img_lock_slash_image,
                                                  ((lv_style_selector_t)LV_PART_MAIN | (lv_style_selector_t)LV_STATE_DEFAULT));
                }
            }
        } else {
            ILOG_DEBUG("got Routing_Error %d", routing.error_reason);
        }
        break;
    }
    case meshtastic_Routing_route_request_tag: {
        ILOG_ERROR("got meshtastic_Routing_route_request_tag");
        break;
    }
    case meshtastic_Routing_route_reply_tag: {
        ILOG_DEBUG("got meshtastic_Routing_route_reply_tag");
        handleResponse(from, id, routing.route_reply);
        break;
    }
    default:
        ILOG_ERROR("unhandled meshtastic_Routing tag");
        break;
    }
}

/**
 * Signal scanner
 */
void TFTView_320x240::scanSignal(uint32_t scanNo)
{
    if (scans == 1 && spinnerButton) {
        lv_label_set_text(objects.signal_scanner_start_label, _("Start"));
        removeSpinner();
    } else {
        uint32_t requestId;
        uint32_t to = currentNode;
        uint8_t ch = (uint8_t)(unsigned long)currentPanel->user_data;
        requestId = requests.addRequest(to, ResponseHandler::PositionRequest, (void *)to);
        controller->requestPosition(to, ch, requestId);
        objects.signal_scanner_panel->user_data = (void *)requestId;
    }
}

void TFTView_320x240::handlePositionResponse(uint32_t from, uint32_t request_id, int32_t rx_rssi, float rx_snr, bool isNeighbor)
{
    if (request_id == (unsigned long)objects.signal_scanner_panel->user_data) {
        requests.removeRequest(request_id);

        if (from == currentNode && isNeighbor) {
            char buf[20];
            sprintf(buf, "SNR\n%.1f", rx_snr);
            lv_label_set_text(objects.signal_scanner_snr_label, buf);
            sprintf(buf, "RSSI\n%d", rx_rssi);
            lv_label_set_text(objects.signal_scanner_rssi_label, buf);
            lv_slider_set_value(objects.snr_slider, rx_snr, LV_ANIM_ON);
            lv_slider_set_value(objects.rssi_slider, rx_rssi, LV_ANIM_ON);
            sprintf(buf, "%d%%", signalStrength2Percent(rx_rssi, rx_snr));
            lv_label_set_text(objects.signal_scanner_start_label, buf);
        }
    } else {
        ILOG_DEBUG("handlePositionResponse: drop reply with not matching request 0x%08x", request_id);
    }
}

/**
 * Trace Route: handle  ack or timeout
 */
void TFTView_320x240::handleTraceRouteResponse(const meshtastic_Routing &routing)
{
    ILOG_DEBUG("handleTraceRouteResponse: route has %d hops", routing.route_reply.route_count);
    if (routing.error_reason != meshtastic_Routing_Error_NONE) {
        lv_label_set_text(objects.trace_route_start_label, _("Start"));
        removeSpinner();
    } else {
        // we got a first ACK to our route request
        if (spinnerButton) {
            lv_obj_set_style_outline_color(objects.trace_route_start_button, lv_color_hex(0xDBD251),
                                           ((lv_style_selector_t)LV_PART_MAIN | (lv_style_selector_t)LV_STATE_DEFAULT));
        }
    }
}

void TFTView_320x240::handleResponse(uint32_t from, uint32_t id, const meshtastic_RouteDiscovery &route)
{
    ILOG_DEBUG("handleResponse: trace route has %d / %d hops", route.route_count, route.route_back_count);
    lv_obj_add_flag(objects.start_button_panel, LV_OBJ_FLAG_HIDDEN);
    lv_obj_clear_flag(objects.hop_routes_panel, LV_OBJ_FLAG_HIDDEN);

    if (id && requests.findRequest(id).type == ResponseHandler::TraceRouteRequest) {
        requests.removeRequest(id);
    }

    for (int i = route.route_count; i > 0; i--) {
        addNodeToTraceRoute(route.route[i - 1], objects.route_towards_panel);
    }

    for (int i = 0; i < route.route_back_count; i++) {
        addNodeToTraceRoute(route.route_back[i], objects.route_back_panel);
    }

    // route contains only intermediate nodes, so add our node
    addNodeToTraceRoute(ownNode, objects.trace_route_panel);
}

void TFTView_320x240::addNodeToTraceRoute(uint32_t nodeNum, lv_obj_t *panel)
{
    // check if node exists, and get its panel
    lv_obj_t *nodePanel = nullptr;
    auto it = nodes.find(nodeNum);
    if (it != nodes.end()) {
        nodePanel = it->second;
    }
    lv_obj_t *btn = lv_btn_create(panel);
    // objects.trace_route_to_button = btn;
    lv_obj_set_pos(btn, 0, 0);
    lv_obj_set_size(btn, LV_PCT(100), 38);
    add_style_settings_button_style(btn);
    lv_obj_set_style_align(btn, LV_ALIGN_TOP_MID, ((lv_style_selector_t)LV_PART_MAIN | (lv_style_selector_t)LV_STATE_DEFAULT));
    lv_obj_set_style_pad_top(btn, 0, ((lv_style_selector_t)LV_PART_MAIN | (lv_style_selector_t)LV_STATE_DEFAULT));
    lv_obj_set_style_pad_bottom(btn, 0, ((lv_style_selector_t)LV_PART_MAIN | (lv_style_selector_t)LV_STATE_DEFAULT));
    lv_obj_set_style_radius(btn, 6, ((lv_style_selector_t)LV_PART_MAIN | (lv_style_selector_t)LV_STATE_DEFAULT));
    lv_obj_set_style_shadow_width(btn, 0, ((lv_style_selector_t)LV_PART_MAIN | (lv_style_selector_t)LV_STATE_DEFAULT));
    lv_obj_set_style_shadow_ofs_y(btn, 0, ((lv_style_selector_t)LV_PART_MAIN | (lv_style_selector_t)LV_STATE_DEFAULT));
    lv_obj_set_style_border_width(btn, 1, ((lv_style_selector_t)LV_PART_MAIN | (lv_style_selector_t)LV_STATE_DEFAULT));
    lv_obj_set_style_border_color(btn, colorMidGray, ((lv_style_selector_t)LV_PART_MAIN | (lv_style_selector_t)LV_STATE_DEFAULT));
    {
        {
            lv_obj_t *img = lv_img_create(btn);
            if (nodePanel) {
                setNodeImage(nodeNum, (MeshtasticView::eRole)(unsigned long)nodePanel->LV_OBJ_IDX(node_img_idx)->user_data, false,
                             img);
            } else {
                setNodeImage(0, eRole::unknown, false, img);
            }
            lv_obj_set_pos(img, -5, 3);
            lv_obj_set_size(img, 32, 32);
            lv_obj_clear_flag(img, LV_OBJ_FLAG_SCROLLABLE);
            lv_obj_set_style_border_width(img, 3, ((lv_style_selector_t)LV_PART_MAIN | (lv_style_selector_t)LV_STATE_DEFAULT));
            lv_obj_set_style_image_recolor_opa(img, 255,
                                               ((lv_style_selector_t)LV_PART_MAIN | (lv_style_selector_t)LV_STATE_DEFAULT));
            lv_obj_set_style_align(img, LV_ALIGN_TOP_LEFT,
                                   ((lv_style_selector_t)LV_PART_MAIN | (lv_style_selector_t)LV_STATE_DEFAULT));
            lv_obj_set_style_radius(img, 6, ((lv_style_selector_t)LV_PART_MAIN | (lv_style_selector_t)LV_STATE_DEFAULT));
            lv_obj_set_style_bg_opa(img, 255, ((lv_style_selector_t)LV_PART_MAIN | (lv_style_selector_t)LV_STATE_DEFAULT));
        }
        {
            // TraceRouteToButtonLabel
            lv_obj_t *label = lv_label_create(btn);
            lv_obj_set_pos(label, 35, 10);
            lv_obj_set_size(label, LV_PCT(80), LV_SIZE_CONTENT);
            lv_label_set_long_mode(label, LV_LABEL_LONG_SCROLL);
            if (nodePanel) {
                if (nodeNum != ownNode) {
                    lv_obj_add_event_cb(btn, ui_event_trace_route_node, LV_EVENT_CLICKED, nodePanel);
                    lv_label_set_text(label, lv_label_get_text(nodePanel->LV_OBJ_IDX(node_lbs_idx)));
                    if (strlen(lv_label_get_text(label)) >= 5)
                        lv_obj_set_pos(label, 35, -1);
                } else {
                    lv_label_set_text(label, lv_label_get_text(nodePanel->LV_OBJ_IDX(node_lbl_idx)));
                }
            } else {
                char buf[20];
                if (nodeNum != UINT32_MAX) {
                    lv_snprintf(buf, 16, "!%08x", nodeNum);
                    lv_label_set_text(label, buf);
                } else
                    lv_label_set_text(label, _("unknown"));
            }
            lv_obj_set_style_align(label, LV_ALIGN_TOP_LEFT,
                                   ((lv_style_selector_t)LV_PART_MAIN | (lv_style_selector_t)LV_STATE_DEFAULT));
            lv_obj_set_style_text_align(label, LV_TEXT_ALIGN_LEFT,
                                        ((lv_style_selector_t)LV_PART_MAIN | (lv_style_selector_t)LV_STATE_DEFAULT));
        }
    }
}

/**
 * @brief purge oldest node from node list (and all its memory)
 * @param nodeNum node that is being added and already contained in nodes[], so don't remove it!
 */
void TFTView_320x240::purgeNode(uint32_t nodeNum)
{
    if (nodeCount <= 1)
        return;

    lv_obj_t **children = objects.nodes_panel->spec_attr->children;
    int last = objects.nodes_panel->spec_attr->child_cnt - 1;
    int i = last;

#ifndef ALWAYS_PURGE_OLDEST_NODE
    time_t curr_time;
#ifdef ARCH_PORTDUINO
    time(&curr_time);
#else
    curr_time = actTime;
#endif
    // prefer purging older unknown nodes first (but not the brand new ones)
    while ((eRole)(long)(children[i]->LV_OBJ_IDX(node_img_idx)->user_data) != eRole::unknown ||
           curr_time < (time_t)(children[i]->LV_OBJ_IDX(node_lh_idx)->user_data) + 120 ||
           (unsigned long)(children[i]->LV_OBJ_IDX(node_lbl_idx)->user_data) == nodeNum ||
           chats.find((unsigned long)(children[i]->LV_OBJ_IDX(node_lbl_idx)->user_data)) != chats.end()) {
        if (i < (last + 1) / 5) { // keep 80% named nodes and 20% unknown (not fresh) nodes
            i = last;
            break;
        }
        i--;
    }
#endif
    lv_obj_t *p = children[i];
    uint32_t oldest = (unsigned long)(p->LV_OBJ_IDX(node_lbl_idx)->user_data);
    uint32_t lastHeard = (unsigned long)p->LV_OBJ_IDX(node_lh_idx)->user_data;
    if (lastHeard > 0 && (curtime - lastHeard <= secs_until_offline))
        nodesOnline--;

    ILOG_INFO("removing oldest node 0x%08x", oldest);
    lv_obj_delete(p);
    {
        auto it = messages.find(oldest);
        if (it != messages.end()) {
            lv_obj_delete(it->second);
            messages.erase(oldest);
        }
    }

    {
        auto it = chats.find(oldest);
        if (it != chats.end()) {
            lv_obj_delete(it->second);
            chats.erase(oldest);
            updateActiveChats();
        }
    }
    removeFromMap(oldest);
    nodes.erase(oldest);
    nodeCount--;
    nodesChanged = true; // flag to force re-apply node filter
}

/**
 * @brief apply enabled filters and highlight node
 *
 * @param nodeNum
 * @param reset : set true when filter has changed (to recalculate number of filtered nodes)
 * @return true
 * @return false
 */
bool TFTView_320x240::applyNodesFilter(uint32_t nodeNum, bool reset)
{
    lv_obj_t *panel = nodes[nodeNum];
    bool hide = false;
    if (nodeNum != ownNode /* && filter.active*/) { // TODO
        if (lv_obj_has_state(objects.nodes_filter_unknown_switch, LV_STATE_CHECKED)) {
            if (lv_img_get_src(panel->LV_OBJ_IDX(node_img_idx)) == &img_circle_question_image) {
                hide = true;
            }
        }
        if (lv_obj_has_state(objects.nodes_filter_offline_switch, LV_STATE_CHECKED)) {
            time_t lastHeard = (time_t)panel->LV_OBJ_IDX(node_lh_idx)->user_data;
            if (lastHeard == 0 || curtime - lastHeard > secs_until_offline)
                hide = true;
        }
        if (lv_obj_has_state(objects.nodes_filter_public_key_switch, LV_STATE_CHECKED)) {
            bool hasKey = (unsigned long)panel->LV_OBJ_IDX(node_bat_idx)->user_data == 1;
            if (!hasKey)
                hide = true;
        }
        if (lv_dropdown_get_selected(objects.nodes_filter_channel_dropdown) != 0) {
            int selected = lv_dropdown_get_selected(objects.nodes_filter_channel_dropdown);
            if (selected != 0) {
                uint8_t ch = (uint8_t)(unsigned long)panel->user_data;
                if (selected - 1 != ch)
                    hide = true;
            }
        }
        if (lv_dropdown_get_selected(objects.nodes_filter_hops_dropdown) != 0) {
            int32_t hopsAway = (signed long)panel->LV_OBJ_IDX(node_sig_idx)->user_data;
            int selected = lv_dropdown_get_selected(objects.nodes_filter_hops_dropdown) - 7;
            if (hopsAway < 0)
                hide = true;
            else if (selected <= 0) {
                if (hopsAway > -selected)
                    hide = true;
            } else {
                if (hopsAway < selected)
                    hide = true;
            }
        }
#if 0
        if (lv_obj_has_state(objects.nodes_filter_mqtt_switch, LV_STATE_CHECKED)) {
            bool viaMqtt = false; // TODO (unsigned long)panel->LV_OBJ_IDX(node_sig_idx)->user_data;
            if (viaMqtt)
                hide = true;
        }
#endif
        if (lv_obj_has_state(objects.nodes_filter_position_switch, LV_STATE_CHECKED)) {
            if (lv_label_get_text(panel->LV_OBJ_IDX(node_pos1_idx))[0] == '\0')
                hide = true;
        }
        const char *name = lv_textarea_get_text(objects.nodes_filter_name_area);
        if (name[0] != '\0') {
            if (name[0] != '!') { // use '!' char to negate search result
                if (!strcasestr(lv_label_get_text(panel->LV_OBJ_IDX(node_lbl_idx)), name) &&
                    !strcasestr(lv_label_get_text(panel->LV_OBJ_IDX(node_lbs_idx)), name)) {
                    hide = true;
                }
            } else {
                if (strcasestr(lv_label_get_text(panel->LV_OBJ_IDX(node_lbl_idx)), &name[1]) ||
                    strcasestr(lv_label_get_text(panel->LV_OBJ_IDX(node_lbs_idx)), &name[1])) {
                    hide = true;
                }
            }
        }
    }
    if (hide) {
        if (reset || !lv_obj_has_flag(panel, LV_OBJ_FLAG_HIDDEN)) {
            lv_obj_add_flag(panel, LV_OBJ_FLAG_HIDDEN);
            nodesFiltered++;
        }
    } else {
        lv_obj_clear_flag(panel, LV_OBJ_FLAG_HIDDEN);
    }

    // hide node location if filtered
    if (map)
        map->update(nodeNum, hide);

    bool highlight = false;
    if (true /*highlight.active*/) { // TODO
        if (lv_obj_has_state(objects.nodes_hl_active_chat_switch, LV_STATE_CHECKED)) {
            auto it = chats.find(nodeNum);
            if (it != nodes.end()) {
                lv_obj_set_style_border_color(panel, colorOrange,
                                              ((lv_style_selector_t)LV_PART_MAIN | (lv_style_selector_t)LV_STATE_DEFAULT));
                highlight = true;
            }
        }
        if (lv_obj_has_state(objects.nodes_hl_position_switch, LV_STATE_CHECKED)) {
            if (lv_label_get_text(panel->LV_OBJ_IDX(node_pos1_idx))[0] != '\0') {
                lv_obj_set_style_border_color(panel, colorBlueGreen,
                                              ((lv_style_selector_t)LV_PART_MAIN | (lv_style_selector_t)LV_STATE_DEFAULT));
                highlight = true;
            }
        }
        if (lv_obj_has_state(objects.nodes_hl_telemetry_switch, LV_STATE_CHECKED)) {
            if (lv_label_get_text(panel->LV_OBJ_IDX(node_tm1_idx))[0] != '\0') {
                lv_obj_set_style_border_color(panel, colorBlue,
                                              ((lv_style_selector_t)LV_PART_MAIN | (lv_style_selector_t)LV_STATE_DEFAULT));
                lv_obj_set_style_border_width(panel, 2,
                                              ((lv_style_selector_t)LV_PART_MAIN | (lv_style_selector_t)LV_STATE_DEFAULT));
                highlight = true;
            }
        }
        if (lv_obj_has_state(objects.nodes_hliaq_switch, LV_STATE_CHECKED)) {
            if (lv_label_get_text(panel->LV_OBJ_IDX(node_tm2_idx))[0] != '\0') {
                uint32_t iaq = (unsigned long)panel->LV_OBJ_IDX(node_tm2_idx)->user_data;
                // IAQ color code
                lv_color_t fg, bg;
                if (iaq <= 50) {
                    fg = lv_color_hex(0x00000000);
                    bg = lv_color_hex(0x000ce810);
                } else if (iaq <= 100) {
                    fg = lv_color_hex(0x00000000);
                    bg = lv_color_hex(0x00faf646);
                } else if (iaq <= 150) {
                    fg = lv_color_hex(0x00000000);
                    bg = lv_color_hex(0x00f98204);
                } else if (iaq <= 200) {
                    fg = lv_color_hex(0x00000000);
                    bg = lv_color_hex(0x00e42104);
                } else if (iaq <= 300) {
                    fg = lv_color_hex(0xffffffff);
                    bg = lv_color_hex(0x009b2970);
                } else {
                    fg = lv_color_hex(0xffffffff);
                    bg = lv_color_hex(0x001d1414);
                }
                lv_obj_set_style_text_color(panel->LV_OBJ_IDX(node_tm2_idx), fg,
                                            ((lv_style_selector_t)LV_PART_MAIN | (lv_style_selector_t)LV_STATE_DEFAULT));
                lv_obj_set_style_bg_color(panel->LV_OBJ_IDX(node_tm2_idx), bg,
                                          ((lv_style_selector_t)LV_PART_MAIN | (lv_style_selector_t)LV_STATE_DEFAULT));
                lv_obj_set_style_bg_opa(panel->LV_OBJ_IDX(node_tm2_idx), 255,
                                        ((lv_style_selector_t)LV_PART_MAIN | (lv_style_selector_t)LV_STATE_DEFAULT));
                lv_obj_set_style_border_color(panel, bg,
                                              ((lv_style_selector_t)LV_PART_MAIN | (lv_style_selector_t)LV_STATE_DEFAULT));
                lv_obj_set_style_border_width(panel, 2,
                                              ((lv_style_selector_t)LV_PART_MAIN | (lv_style_selector_t)LV_STATE_DEFAULT));
                highlight = true;
            }
        }
        const char *name = lv_textarea_get_text(objects.nodes_hl_name_area);
        if (name[0] != '\0') {
            if (strcasestr(lv_label_get_text(panel->LV_OBJ_IDX(node_lbl_idx)), name) ||
                strcasestr(lv_label_get_text(panel->LV_OBJ_IDX(node_lbs_idx)), name)) {
                lv_obj_set_style_border_color(panel, colorMesh,
                                              ((lv_style_selector_t)LV_PART_MAIN | (lv_style_selector_t)LV_STATE_DEFAULT));
                highlight = true;
            }
        }
    }
    if (!highlight) {
        lv_obj_set_style_border_color(panel, colorMidGray,
                                      ((lv_style_selector_t)LV_PART_MAIN | (lv_style_selector_t)LV_STATE_DEFAULT));
        lv_obj_set_style_border_width(panel, 1, ((lv_style_selector_t)LV_PART_MAIN | (lv_style_selector_t)LV_STATE_DEFAULT));
    }
    return hide; // TODO || filter.active;
}

void TFTView_320x240::messageAlert(const char *alert, bool show)
{
    lv_label_set_text(objects.alert_label, alert);
    if (show)
        lv_obj_clear_flag(objects.alert_panel, LV_OBJ_FLAG_HIDDEN);
    else
        lv_obj_add_flag(objects.alert_panel, LV_OBJ_FLAG_HIDDEN);
}

/**
 * @brief mark the sent message as either heard or acknowledged or failed
 *
 * @param channelOrNode
 * @param id
 * @param ack
 */
void TFTView_320x240::handleTextMessageResponse(uint32_t channelOrNode, const uint32_t id, bool ack, bool err)
{
    lv_obj_t *msgContainer;
    if (channelOrNode < c_max_channels) {
        msgContainer = channelGroup[(uint8_t)channelOrNode];
        ack = true; // treat messages sent to group channel same as ack
    } else {
        msgContainer = messages[channelOrNode];
    }
    if (!msgContainer) {
        ILOG_WARN("received unexpected response nodeNum/channel 0x%08x for request id 0x%08x", channelOrNode, id);
        return;
    }
    // go through all hiddenPanels and search for requestId
    uint16_t i = msgContainer->spec_attr->child_cnt;
    while (i-- > 0) {
        lv_obj_t *panel = msgContainer->spec_attr->children[i];
        uint32_t requestId = (unsigned long)panel->user_data;
        if (requestId == id) {
            // now give the textlabel border another color
            lv_obj_t *textLabel = panel->spec_attr->children[0];
            lv_obj_set_style_border_color(textLabel,
                                          err   ? colorRed
                                          : ack ? colorBlueGreen
                                                : colorYellow,
                                          ((lv_style_selector_t)LV_PART_MAIN | (lv_style_selector_t)LV_STATE_DEFAULT));

            // store message
            break;
        }
    }
}

void TFTView_320x240::packetReceived(const meshtastic_MeshPacket &p)
{
    MeshtasticView::packetReceived(p);

    // try update time from packet
    if (!VALID_TIME(actTime) && VALID_TIME(p.rx_time))
        updateTime(p.rx_time);

    if (detectorRunning) {
        packetDetected(p);
    }
    if (packetLogEnabled) {
        writePacketLog(p);
    }
    if (p.from != ownNode) {
        updateSignalStrength(p.rx_rssi, p.rx_snr);
        // Coverage mapper: every packet the radio HEARD is one data point about where the mesh
        // reaches. Cheap by construction - a hash insert, no SD, no logging - because this is
        // the tft task holding spiLock. It does nothing at all unless recording is switched on.
        tdeck_coverage_sample(p.from, p.rx_rssi, p.rx_snr);
    }
    updateStatistics(p);
}

void TFTView_320x240::notifyConnected(const char *info)
{
    if (state == MeshtasticView::eBooting) {
        updateBootMessage(info);
    } else {
        if (state == MeshtasticView::eDisconnected) {
            messageAlert(_("Connected!"), true);
            // force re-sync with node
            THIS->controller->setConfigRequested(true);
        }
        state = MeshtasticView::eRunning;
    }
}

void TFTView_320x240::notifyDisconnected(const char *info)
{
    if (state == MeshtasticView::eBooting) {
        updateBootMessage(info);
    } else {
        if (state == MeshtasticView::eRunning) {
            messageAlert(_("Disconnected!"), true);
        }
        state = MeshtasticView::eDisconnected;
    }
}

void TFTView_320x240::notifyResync(bool show)
{
    if (controller->isStandalone()) {
        if (show)
            notifyReboot(true);
    } else {
        messageAlert(_("Resync ..."), show);
        if (!show) {
            lv_screen_load_anim(objects.main_screen, LV_SCR_LOAD_ANIM_NONE, 0, 0, false);
        }
    }
}

void TFTView_320x240::notifyReboot(bool show)
{
    messageAlert(_("Rebooting ..."), show);
    if (controller->isStandalone()) {
        lv_timer_create(timer_event_reboot, 8000, NULL);
    }
}

void TFTView_320x240::notifyShutdown(void)
{
    messageAlert(_("Shutting down ..."), true);
}

void TFTView_320x240::blankScreen(bool enable)
{
    ILOG_DEBUG("%s screen (%s)", enable ? "blank" : "unblank", screenLocked ? "locked" : "timeout");
    if (enable)
        lv_screen_load_anim(objects.blank_screen, LV_SCR_LOAD_ANIM_FADE_OUT, 1000, 0, false);
    else {
        if (launcher_screen) // return to our custom launcher home, not MUI's main_screen
            lv_screen_load_anim(launcher_screen, LV_SCR_LOAD_ANIM_NONE, 0, 0, false);
        else if (objects.main_screen)
            lv_screen_load_anim(objects.main_screen, LV_SCR_LOAD_ANIM_NONE, 0, 0, false);
        else
            lv_screen_load_anim(objects.boot_screen, LV_SCR_LOAD_ANIM_NONE, 0, 0, false);
    }
}

void TFTView_320x240::screenSaving(bool enabled)
{
    if (enabled) {
        // overlay main screen with blank screen to prevent accidentally pressing buttons
        lv_screen_load_anim(objects.blank_screen, LV_SCR_LOAD_ANIM_FADE_OUT, 0, 0, false);
        lv_group_focus_obj(objects.blank_screen_button);
        screenLocked = true;
        screenUnlockRequest = false;
    } else {
        if (THIS->db.uiConfig.screen_lock) {
            ILOG_DEBUG("showing lock screen");
            lv_screen_load_anim(objects.lock_screen, LV_SCR_LOAD_ANIM_NONE, 0, 0, false);
        } else if (launcher_screen || objects.main_screen) {
            ILOG_DEBUG("showing launcher screen");
            lv_screen_load_anim(launcher_screen ? launcher_screen : objects.main_screen, LV_SCR_LOAD_ANIM_NONE, 0, 0,
                                false);
            if (THIS->activeSettings != eNone) {
                lv_event_t e = {.code = LV_EVENT_CLICKED};
                ui_event_cancel(&e);
            }
            screenLocked = false;
        } else {
            ILOG_DEBUG("showing boot screen");
            lv_screen_load_anim(objects.boot_screen, LV_SCR_LOAD_ANIM_NONE, 0, 0, false);
            screenLocked = false;
        }
    }
}

bool TFTView_320x240::isScreenLocked(void)
{
    return screenLocked && !screenUnlockRequest;
}

void TFTView_320x240::updateChannelConfig(const meshtastic_Channel &ch)
{
    static lv_obj_t *btn[c_max_channels] = {objects.channel_button0, objects.channel_button1, objects.channel_button2,
                                            objects.channel_button3, objects.channel_button4, objects.channel_button5,
                                            objects.channel_button6, objects.channel_button7};
    db.channel[ch.index] = ch;

    if (ch.role != meshtastic_Channel_Role_DISABLED) {
        setChannelName(ch);

        lv_obj_set_width(btn[ch.index], lv_pct(80));
        lv_obj_set_style_pad_left(btn[ch.index], 8, ((lv_style_selector_t)LV_PART_MAIN | (lv_style_selector_t)LV_STATE_DEFAULT));

        lv_obj_t *lockImage = NULL;
        if (lv_obj_get_child_cnt(btn[ch.index]) == 1)
            lockImage = lv_img_create(btn[ch.index]);
        else
            lockImage = lv_obj_get_child(btn[ch.index], 1);

        uint32_t recolor = 0;

        if (memcmp(ch.settings.psk.bytes, "\001\000\000\000\000\000\000\000\000\000\000\000\000\000\000\000", 16) == 0) {
            lv_image_set_src(lockImage, &img_groups_key_image);
            recolor = 0xF2E459; // yellow
        } else if (memcmp(ch.settings.psk.bytes, "\000\000\000\000\000\000\000\000\000\000\000\000\000\000\000\000", 16) == 0) {
            lv_image_set_src(lockImage, &img_groups_unlock_image);
            recolor = 0xF72B2B; // reddish
        } else {
            lv_image_set_src(lockImage, &img_groups_lock_image);
            recolor = 0x1EC174; // green
        }
        lv_obj_set_width(lockImage, LV_SIZE_CONTENT);  /// 1
        lv_obj_set_height(lockImage, LV_SIZE_CONTENT); /// 1
        lv_obj_set_align(lockImage, LV_ALIGN_LEFT_MID);
        lv_obj_add_flag(lockImage, LV_OBJ_FLAG_ADV_HITTEST);  /// Flags
        lv_obj_clear_flag(lockImage, LV_OBJ_FLAG_SCROLLABLE); /// Flags
        lv_obj_set_style_img_recolor(lockImage, lv_color_hex(recolor),
                                     ((lv_style_selector_t)LV_PART_MAIN | (lv_style_selector_t)LV_STATE_DEFAULT));
        lv_obj_set_style_img_recolor_opa(lockImage, 255,
                                         ((lv_style_selector_t)LV_PART_MAIN | (lv_style_selector_t)LV_STATE_DEFAULT));

        lv_obj_t *bellImage = NULL;
        if (lv_obj_get_child_cnt(btn[ch.index]) < 3)
            bellImage = lv_img_create(btn[ch.index]);
        else
            bellImage = lv_obj_get_child(btn[ch.index], 2);
        lv_obj_set_width(bellImage, LV_SIZE_CONTENT);  /// 1
        lv_obj_set_height(bellImage, LV_SIZE_CONTENT); /// 1
        lv_obj_set_align(bellImage, LV_ALIGN_RIGHT_MID);
        lv_obj_add_flag(bellImage, LV_OBJ_FLAG_ADV_HITTEST);  /// Flags
        lv_obj_clear_flag(bellImage, LV_OBJ_FLAG_SCROLLABLE); /// Flags
        lv_obj_set_style_img_recolor_opa(bellImage, 255,
                                         ((lv_style_selector_t)LV_PART_MAIN | (lv_style_selector_t)LV_STATE_DEFAULT));
        updateGroupChannel(ch.index);
    } else {
        // display smaller button with just the channel number
        char buf[10];
        lv_snprintf(buf, sizeof(buf), "%d", ch.index);
        lv_label_set_text(channel[ch.index], buf);
        lv_obj_set_width(btn[ch.index], lv_pct(30));

        if (lv_obj_get_child_cnt(btn[ch.index]) == 2) {
            lv_obj_delete(lv_obj_get_child(btn[ch.index], 1));
        }
    }
}

// redraw bell icons and color
void TFTView_320x240::updateGroupChannel(uint8_t chId)
{
    static lv_obj_t *btn[c_max_channels] = {objects.channel_button0, objects.channel_button1, objects.channel_button2,
                                            objects.channel_button3, objects.channel_button4, objects.channel_button5,
                                            objects.channel_button6, objects.channel_button7};

    lv_obj_t *bellImage = lv_obj_get_child(btn[chId], 2);
    if (db.channel[chId].settings.module_settings.is_muted) {
        lv_obj_set_style_img_recolor(bellImage, lv_color_hex(0xffab0000),
                                     ((lv_style_selector_t)LV_PART_MAIN | (lv_style_selector_t)LV_STATE_DEFAULT));
        lv_image_set_src(bellImage, &img_groups_bell_slash_image);
    } else {
        Themes::recolorImage(bellImage, true);
        lv_image_set_src(bellImage, &img_groups_bell_image);
    }
}

void TFTView_320x240::updateDeviceConfig(const meshtastic_Config_DeviceConfig &cfg)
{
    db.config.device = cfg;
    db.config.has_device = true;

    char buf1[30], buf2[40];
    lv_dropdown_set_selected(objects.settings_device_role_dropdown, role2val(cfg.role));
    lv_dropdown_get_selected_str(objects.settings_device_role_dropdown, buf1, sizeof(buf1));
    lv_snprintf(buf2, sizeof(buf2), _("Device Role: %s"), buf1);
    lv_label_set_text(objects.basic_settings_role_label, buf2);
}

void TFTView_320x240::updatePositionConfig(const meshtastic_Config_PositionConfig &cfg)
{
    db.config.position = cfg;
    db.config.has_position = true;
    if (cfg.gps_mode != meshtastic_Config_PositionConfig_GpsMode_NOT_PRESENT) {
        if (cfg.fixed_position && db.uiConfig.map_data.has_home) {
            updatePosition(ownNode, db.uiConfig.map_data.home.latitude, db.uiConfig.map_data.home.longitude, 0, 0, 0);
        }
        // grey out text to indicate it's a fixed position vs. actual GPS position
        Themes::recolorText(objects.home_location_label, !cfg.fixed_position);
    }
    Themes::recolorButton(objects.home_location_button, cfg.gps_mode == meshtastic_Config_PositionConfig_GpsMode_ENABLED);
}

void TFTView_320x240::updatePowerConfig(const meshtastic_Config_PowerConfig &cfg)
{
    db.config.power = cfg;
    db.config.has_power = true;
}

void TFTView_320x240::updateNetworkConfig(const meshtastic_Config_NetworkConfig &cfg)
{
    db.config.network = cfg;
    db.config.has_network = true;

    char buf[40];
    lv_snprintf(buf, sizeof(buf), _("WiFi: %s"), cfg.wifi_ssid[0] ? cfg.wifi_ssid : _("<not set>"));
    lv_label_set_text(objects.basic_settings_wifi_label, buf);
}

void TFTView_320x240::updateDisplayConfig(const meshtastic_Config_DisplayConfig &cfg)
{
    db.config.display = cfg;
    db.config.has_display = true;
    if (!controller->isStandalone() && cfg.displaymode != meshtastic_Config_DisplayConfig_DisplayMode_COLOR) {
        meshtastic_Config_DisplayConfig &display = db.config.display;
        display.displaymode = meshtastic_Config_DisplayConfig_DisplayMode_COLOR;
        THIS->controller->sendConfig(meshtastic_Config_DisplayConfig{display}, THIS->ownNode);
    }
}

void TFTView_320x240::updateLoRaConfig(const meshtastic_Config_LoRaConfig &cfg)
{
    db.config.lora = cfg;
    db.config.has_lora = true;

    if (cfg.use_preset) {
        // This must be run before displaying LoRa frequency as channel of 0 ("calculate from hash") leads to an integer underflow
        if (!db.config.lora.channel_num) {
            db.config.lora.channel_num = LoRaPresets::getDefaultSlot(db.config.lora.region, THIS->db.config.lora.modem_preset,
                                                                     THIS->db.channel[0].settings.name);
        }
        char buf1[20], buf2[32];
        lv_dropdown_set_selected(objects.settings_modem_preset_dropdown, preset2val(cfg.modem_preset));
        lv_dropdown_get_selected_str(objects.settings_modem_preset_dropdown, buf1, sizeof(buf1));
        lv_snprintf(buf2, sizeof(buf2), _("Modem Preset: %s"), buf1);
        lv_label_set_text(objects.basic_settings_modem_preset_label, buf2);

        uint32_t numChannels = LoRaPresets::getNumChannels(cfg.region, cfg.modem_preset);
        lv_slider_set_range(objects.frequency_slot_slider, 1, numChannels);
        lv_slider_set_value(objects.frequency_slot_slider, db.config.lora.channel_num, LV_ANIM_OFF);
    } else {
        lv_label_set_text(objects.basic_settings_modem_preset_label, _("Modem Preset: custom"));
    }

    char region[30];
    lv_snprintf(region, sizeof(region), _("Region: %s"), LoRaPresets::loRaRegionToString(cfg.region));
    lv_label_set_text(objects.basic_settings_region_label, region);

    showLoRaFrequency(db.config.lora);

    if (db.config.lora.region != meshtastic_Config_LoRaConfig_RegionCode_UNSET) {
        // update channel names again now that region is known
        for (int i = 0; i < c_max_channels; i++) {
            if (db.channel[i].has_settings && db.channel[i].role != meshtastic_Channel_Role_DISABLED) {
                setChannelName(db.channel[i]);
            }
        }
    } else {
        requestSetup();
    }
}

void TFTView_320x240::showLoRaFrequency(const meshtastic_Config_LoRaConfig &cfg)
{
    char loraFreq[48];
    if (!cfg.region) {
        strcpy(loraFreq, _("region unset"));
    } else if (cfg.use_preset) {
        float frequency = LoRaPresets::getRadioFreq(cfg.region, cfg.modem_preset, cfg.channel_num) + cfg.frequency_offset;
        sprintf(loraFreq, "LoRa %g MHz\n[%s kHz]", frequency, LoRaPresets::getBandwidthString(cfg.modem_preset));
        lv_obj_remove_state(objects.basic_settings_modem_preset_button, LV_STATE_DISABLED);
    } else {
        float frequency = cfg.override_frequency + cfg.frequency_offset;
        sprintf(loraFreq, "LoRa %g MHz\n[%d kHz]", frequency, cfg.bandwidth);
        lv_obj_add_state(objects.basic_settings_modem_preset_button, LV_STATE_DISABLED);
    }

    lv_label_set_text(objects.home_lora_label, loraFreq);
    Themes::recolorButton(objects.home_lora_button, cfg.tx_enabled);
    Themes::recolorText(objects.home_lora_label, cfg.tx_enabled);
    if (!cfg.tx_enabled) {
        lv_obj_clear_flag(objects.top_lora_tx_panel, LV_OBJ_FLAG_HIDDEN);
    } else {
        lv_obj_add_flag(objects.top_lora_tx_panel, LV_OBJ_FLAG_HIDDEN);
    }
}

void TFTView_320x240::setBellText(bool banner, bool sound)
{
    if (banner && sound) {
        lv_label_set_text(objects.home_bell_label, _("Banner & Sound"));
    } else if (banner) {
        lv_label_set_text(objects.home_bell_label, _("Banner only"));
    } else if (sound) {
        lv_label_set_text(objects.home_bell_label, _("Sound only"));
    } else {
        lv_label_set_text(objects.home_bell_label, _("silent"));
    }

    char buf[40];
    lv_snprintf(buf, sizeof(buf), _("Message Alert: %s"),
                db.module_config.external_notification.alert_message_buzzer
                    ? (!sound ? _("silent") : ringtone[db.uiConfig.ring_tone_id].name)
                    : "off");
    lv_label_set_text(objects.basic_settings_alert_label, buf);

    Themes::recolorButton(objects.home_bell_button, banner || sound);
    Themes::recolorText(objects.home_bell_label, banner || sound);
}

/**
 * auto set primary(secondary) channel name (based on region)
 */
void TFTView_320x240::setChannelName(const meshtastic_Channel &ch)
{
    char buf[40];
    if (ch.role == meshtastic_Channel_Role_PRIMARY) {
        sprintf(buf, _("Channel: %s"),
                strlen(ch.settings.name) ? ch.settings.name
                : db.config.lora.region == meshtastic_Config_LoRaConfig_RegionCode_UNSET
                    ? ("<unset>")
                    : LoRaPresets::modemPresetToString(db.config.lora.modem_preset));
        lv_label_set_text(objects.basic_settings_channel_label, buf);

        sprintf(buf, "*%s",
                strlen(ch.settings.name) ? ch.settings.name
                : db.config.lora.region == meshtastic_Config_LoRaConfig_RegionCode_UNSET
                    ? ("<unset>")
                    : LoRaPresets::modemPresetToString(db.config.lora.modem_preset));
    } else {
        if (ch.settings.name[0] == '\0' && ch.settings.psk.size == 1 && ch.settings.psk.bytes[0] == 0x01) {
            sprintf(buf, "%s", LoRaPresets::modemPresetToString(db.config.lora.modem_preset));
        } else {
            strcpy(buf, ch.settings.name);
        }
    }

    lv_label_set_text(channel[ch.index], buf);

    // rename chat
    auto it = chats.find(ch.index);
    if (it != chats.end()) {
        char buf2[64];
        sprintf(buf2, "%d: %s", (int)ch.index, buf);
        lv_label_set_text(it->second->spec_attr->children[0], buf2);
    }
}

void TFTView_320x240::backup(uint32_t option)
{
#if defined(HAS_SDCARD) || defined(HAS_SD_MMC) || defined(ARCH_PORTDUINO)
    meshtastic_Config_SecurityConfig_public_key_t &pubkey = db.config.security.public_key;
    meshtastic_Config_SecurityConfig_private_key_t &privkey = db.config.security.private_key;

    std::stringstream path;
    path << "/keys/" << db.device_str << ".yml";

    auto fs = createFileSystem();
    if (!fs) {
        ILOG_ERROR("Failed to create file system");
        return;
    }

#if defined(HAS_SD_MMC) && defined(CONFIG_IDF_TARGET_ESP32P4)
    std::string fullPath = std::string("/sdcard") + path.str();
    std::string keyDir = "/sdcard/keys";
#else
    std::string fullPath = path.str();
    std::string keyDir = "/keys";
#endif

    // The bus is held for the card access only - messageAlert() below is LVGL work.
    bool written = false;
    std::string lastError;
    {
        ISpiLock::Guard bus;

        // Create keys directory
        if (!fs->mkdir(keyDir)) {
            ILOG_WARN("mkdir %s: %s", keyDir.c_str(), fs->getLastError().c_str());
        }

        // Write keys to file
        if (fs->open(fullPath, "w")) {
            bool result = true;
            result &= fs->printf("config:\n") > 0;
            result &= fs->printf("  security:\n") > 0;
            result &= fs->printf("      privateKey: base64:%s\n", pskToBase64(privkey.bytes, privkey.size).c_str()) > 0;
            result &= fs->printf("      publicKey: base64:%s\n", pskToBase64(pubkey.bytes, pubkey.size).c_str()) > 0;
            fs->close();
            written = result;
        } else {
            lastError = fs->getLastError();
        }
    }

    if (written) {
        ILOG_INFO("backup pub/priv keys done.");
    } else {
        ILOG_ERROR("open file %s for backup failed: %s", fullPath.c_str(), lastError.c_str());
        messageAlert(_("Failed to write keys!"), true);
    }
#endif
}

void TFTView_320x240::restore(uint32_t option)
{
#if defined(HAS_SDCARD) || defined(HAS_SD_MMC) || defined(ARCH_PORTDUINO)
    meshtastic_Config_SecurityConfig_public_key_t &pubkey = db.config.security.public_key;
    meshtastic_Config_SecurityConfig_private_key_t &privkey = db.config.security.private_key;

    std::stringstream path;
    path << "/keys/" << db.device_str << ".yml";

    auto fs = createFileSystem();
    if (!fs) {
        ILOG_ERROR("Failed to create file system");
        return;
    }

#if defined(HAS_SD_MMC) && defined(CONFIG_IDF_TARGET_ESP32P4)
    std::string fullPath = std::string("/sdcard") + path.str();
#else
    std::string fullPath = path.str();
#endif

    // Read the file out under the bus guard, then release it: sendConfig() goes to the
    // radio - which needs this same bus from another task - and messageAlert() is LVGL.
    bool opened = false;
    std::string lastError;
    std::string privateLine;
    std::string publicLine;
    {
        ISpiLock::Guard bus;

        // read and parse the YAML file for keys
        if (fs->open(fullPath, "r")) {
            opened = true;
            char line[320];

            // read file line by line
            while (fs->readLine(line, sizeof(line))) {
                if (strstr(line, "privateKey:") != nullptr) {
                    privateLine = line;
                } else if (strstr(line, "publicKey:") != nullptr) {
                    publicLine = line;
                }
            }
            fs->close();
        } else {
            lastError = fs->getLastError();
        }
    }

    if (!opened) {
        ILOG_ERROR("open file %s failed: %s", fullPath.c_str(), lastError.c_str());
        messageAlert(_("Failed to retrieve keys!"), true);
    } else if (!privateLine.empty() && !publicLine.empty()) {
        // trim whitespace and extract base64 values
        auto trim = [](std::string &s) {
            while (!s.empty() && (s.back() == '\n' || s.back() == '\r' || s.back() == ' ' || s.back() == '\t')) {
                s.pop_back();
            }
            size_t p = 0;
            while (p < s.size() && (s[p] == ' ' || s[p] == '\t')) {
                p++;
            }
            if (p > 0) {
                s.erase(0, p);
            }
        };

        std::string b64priv = privateLine.substr(privateLine.find_last_of(':') + 1);
        std::string b64pub = publicLine.substr(publicLine.find_last_of(':') + 1);
        trim(b64priv);
        trim(b64pub);

        // decode and send to radio
        if (base64ToPsk(b64priv.c_str(), privkey.bytes, privkey.size) && base64ToPsk(b64pub.c_str(), pubkey.bytes, pubkey.size) &&
            controller->sendConfig(meshtastic_Config_SecurityConfig{db.config.security})) {
            ILOG_INFO("restore pub/priv keys sent to radio");
        } else {
            ILOG_ERROR("decoding keys failed");
            messageAlert(_("Failed to restore keys!"), true);
        }
    } else {
        ILOG_ERROR("file %s contents don't match backup", fullPath.c_str());
        messageAlert(_("Failed to parse keys!"), true);
    }
#endif
}

/**
 * @brief write local time stamp into buffer
 *        if date is not current also add day/month
 *        Note: time string ends with linefeed
 *
 * @param buf allocated buffer
 * @param datetime date/time to write
 * @param update update with actual time, otherwise using time from parameter 'time'
 * @return length of time string
 */
uint32_t TFTView_320x240::timestamp(char *buf, uint32_t datetime, bool update)
{
    time_t local = datetime;
    if (update) {
#ifdef ARCH_PORTDUINO
        time(&local);
#else
        if (VALID_TIME(actTime))
            local = actTime;
#endif
    }
    if (VALID_TIME(local)) {
        std::tm date_tm{};
        localtime_r(&local, &date_tm);
        if (!update)
            return strftime(buf, 20, "%y/%m/%d %R\n", &date_tm);
        else
            return strftime(buf, 20, "%R\n", &date_tm);
    } else
        return 0;
}

/**
 * calculate percentage value from rssi and snr
 * Note: ranges are based on the axis values of the signal scanner
 */
int32_t TFTView_320x240::signalStrength2Percent(int32_t rx_rssi, float rx_snr)
{
#if defined(USE_SX127x)
    int p_snr = ((std::max<int32_t>(rx_snr, -19.0f) + 19.0f) / 33.0f) * 100.0f; // range -19..14
    int p_rssi = ((std::max<int32_t>(rx_rssi, -145L) + 145) * 100) / 90;        // range -145..-55
#else
    int p_snr = ((std::max<int32_t>(rx_snr, -18.0f) + 18.0f) / 26.0f) * 100.0f; // range -18..8
    int p_rssi = ((std::max<int32_t>(rx_rssi, -125) + 125) * 100) / 100;        // range -125..-25
#endif
    return std::min<int32_t>((p_snr + p_rssi * 2) / 3, 100);
}

void TFTView_320x240::updateBluetoothConfig(const meshtastic_Config_BluetoothConfig &cfg, uint32_t id)
{
    db.config.bluetooth = cfg;
    db.config.has_bluetooth = true;

    if (ownNode == 0) {
        ownNode = id;
    }

    if (state <= MeshtasticView::eBootScreenDone && state != MeshtasticView::eWaitingForReboot) {
        enterProgrammingMode();
    }
}

void TFTView_320x240::updateSecurityConfig(const meshtastic_Config_SecurityConfig &cfg)
{
    db.config.security = cfg;
    db.config.has_security = true;

    // display public key in qr code label
    char buf[64];
    lv_snprintf(buf, sizeof(buf), "%s", pskToBase64((uint8_t *)cfg.public_key.bytes, cfg.public_key.size).c_str());
    lv_label_set_text(objects.home_qr_label, buf);
}

void TFTView_320x240::updateSessionKeyConfig(const meshtastic_Config_SessionkeyConfig &cfg)
{
    // TODO
}

/// ---- module updates ----

void TFTView_320x240::updateMQTTModule(const meshtastic_ModuleConfig_MQTTConfig &cfg)
{
    db.module_config.mqtt = cfg;
    db.module_config.has_mqtt = true;

    char buf[32];
    lv_snprintf(buf, sizeof(buf), "%s", db.module_config.mqtt.root);
    lv_label_set_text(objects.home_mqtt_label, buf);

    if (!db.module_config.mqtt.enabled) {
        Themes::recolorButton(objects.home_mqtt_button, false);
        Themes::recolorText(objects.home_mqtt_label, false);
    }
}

void TFTView_320x240::updateExtNotificationModule(const meshtastic_ModuleConfig_ExternalNotificationConfig &cfg)
{
    db.module_config.external_notification = cfg;
    db.module_config.has_external_notification = true;

    char buf[32];
    lv_snprintf(buf, sizeof(buf), _("Message Alert: %s"),
                db.module_config.external_notification.alert_message_buzzer && db.module_config.external_notification.enabled
                    ? _("on")
                    : _("off"));
    lv_label_set_text(objects.basic_settings_alert_label, buf);
}

void TFTView_320x240::updateRingtone(const char rtttl[231])
{
    // retrieving ringtone index for dropdown
    uint16_t rtIndex = 0;
    for (int i = 0; i < numRingtones; i++) {
        if (strncmp(ringtone[i].rtttl, rtttl, 16) == 0) {
            rtIndex = i;
            break;
        }
    }
    if (rtIndex != 0)
        db.uiConfig.ring_tone_id = rtIndex;
    if (db.uiConfig.ring_tone_id == 0)
        db.uiConfig.ring_tone_id = 1;

    // update home panel bell text
    setBellText(db.uiConfig.alert_enabled, !db.silent);
    bool off = !db.uiConfig.alert_enabled && db.silent;
    Themes::recolorButton(objects.home_bell_button, !off);
    Themes::recolorText(objects.home_bell_label, !off);
    objects.home_bell_button->user_data = (void *)off;
}

void TFTView_320x240::updateTime(uint32_t timeVal)
{
    time_t localtime;
    time(&localtime);

    if (VALID_TIME(localtime)) {
        if (actTime != localtime) {
            ILOG_DEBUG("update (local)time: %d -> %d", actTime, localtime);
            actTime = localtime;
        }
    } else {
        if (timeVal > actTime) {
            ILOG_DEBUG("update (act)time: %d -> %d", actTime, timeVal);
            actTime = timeVal;
        }
    }
}

/**
 * @brief Create a new container for a node or group channel if it does not exist
 *
 * @param from
 * @param to: UINT32_MAX for broadcast, ownNode (= us) otherwise
 * @param channel
 */
lv_obj_t *TFTView_320x240::newMessageContainer(uint32_t from, uint32_t to, uint8_t ch)
{
    if (to == UINT32_MAX || from == 0) {
        if (channelGroup[ch] != nullptr)
            return channelGroup[ch];
    } else {
        auto it = messages.find(from);
        if (it != messages.end() && it->second)
            return it->second;
    }

    // create container for new messages
    lv_obj_t *container = lv_obj_create(objects.messages_panel);
    lv_obj_remove_style_all(container);
    lv_obj_set_width(container, lv_pct(100));
    lv_obj_set_height(container, lv_pct(88));
    lv_obj_set_x(container, 0);
    lv_obj_set_y(container, 0);
    lv_obj_set_align(container, LV_ALIGN_TOP_MID);
    lv_obj_set_flex_flow(container, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(container, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START);
    lv_obj_clear_flag(container, lv_obj_flag_t(LV_OBJ_FLAG_PRESS_LOCK | LV_OBJ_FLAG_CLICK_FOCUSABLE | LV_OBJ_FLAG_GESTURE_BUBBLE |
                                               LV_OBJ_FLAG_SNAPPABLE | LV_OBJ_FLAG_SCROLL_ELASTIC)); /// Flags
    lv_obj_set_scrollbar_mode(container, LV_SCROLLBAR_MODE_ACTIVE);
    lv_obj_set_scroll_dir(container, LV_DIR_VER);
    lv_obj_set_style_pad_left(container, 6, ((lv_style_selector_t)LV_PART_MAIN | (lv_style_selector_t)LV_STATE_DEFAULT));
    lv_obj_set_style_pad_right(container, 6, ((lv_style_selector_t)LV_PART_MAIN | (lv_style_selector_t)LV_STATE_DEFAULT));
    lv_obj_set_style_pad_top(container, 0, ((lv_style_selector_t)LV_PART_MAIN | (lv_style_selector_t)LV_STATE_DEFAULT));
    lv_obj_set_style_pad_bottom(container, 0, ((lv_style_selector_t)LV_PART_MAIN | (lv_style_selector_t)LV_STATE_DEFAULT));
    lv_obj_set_style_pad_row(container, 6, ((lv_style_selector_t)LV_PART_MAIN | (lv_style_selector_t)LV_STATE_DEFAULT));
    lv_obj_set_style_pad_column(container, 0, ((lv_style_selector_t)LV_PART_MAIN | (lv_style_selector_t)LV_STATE_DEFAULT));

    // store new message container
    if (to == UINT32_MAX || from == 0) {
        channelGroup[ch] = container;
    } else {
        messages[from] = container;
    }

    // optionally add chat to chatPanel to access the container
    addChat(from, to, ch);

    return container;
}

/**
 * @brief insert a mew message that arrived into a <channel group> or <from node> container
 *
 * @param from source node
 * @param to destination node
 * @param ch channel
 * @param size length of msg
 * @param msg text message
 * @param time in/out: message time (maybe overwritten when 0)
 * @param restore if restoring then skip banners and highlight
 */
void TFTView_320x240::newMessage(uint32_t from, uint32_t to, uint8_t ch, const char *msg, uint32_t &msgTime, bool restore)
{
    ILOG_DEBUG("newMessage: from:0x%08x, to:0x%08x, ch:%d, time:%d", from, to, ch, msgTime);
    int pos = 0;
    char buf[284]; // 237 + 4 + 40 + 2 + 1

    // Emoji first. Nothing in this build has a glyph for them and LV_USE_FONT_PLACEHOLDER is
    // 0, so "on my way 👍" would render as "on my way " and look like it lost its
    // ending. emoji_to_text turns each one into a short tag that the font we have can draw.
    // Display only - what gets SENT is never touched, so a phone at the far end still shows a
    // real emoji. 238 is what is left of buf after the longest name + timestamp prefix.
    char shown[238];
    emoji_to_text(msg, shown, sizeof(shown));
    msg = shown;
    lv_obj_t *container = nullptr;
    if (to == UINT32_MAX) { // message for group, prepend short name to msg
        if (nodes.find(from) == nodes.end()) {
            pos += sprintf(buf, "%04x ", from & 0xffff);
        } else {
            // original short name is held in userData, extract it and add msg
            char *userData = (char *)&(nodes[from]->LV_OBJ_IDX(node_lbs_idx)->user_data);
            while (pos < 4 && userData[pos] != 0) {
                buf[pos] = userData[pos];
                pos++;
            }
        }
        buf[pos++] = ' ';
        container = channelGroup[ch];
    } else { // message for us
        container = messages[from];
    }

    // if it's the first message we need a container
    if (!container) {
        container = newMessageContainer(from, to, ch);
    }

    pos += timestamp(&buf[pos], msgTime, !restore);
    // snprintf, not sprintf: the buffer is fixed and the tail is attacker-supplied text.
    snprintf(&buf[pos], sizeof(buf) - (size_t)pos, "%s", msg);

    // place message into container
    newMessage(from, container, ch, buf);

    if (!restore) {
        // "Viewing" a chat requires the Meshtastic screen to actually be on display AND lit.
        // The chat panel stays "active" behind the launcher/apps/lock screen after leaving the
        // Mesh app, so without these checks messages arriving for that chat were treated as
        // already read (unread counter + popup went dead after the first visit).
        bool onMeshScreen = lv_screen_active() == objects.main_screen && !tdeck_input_gated && !tdeck_hold_dark;
        bool viewingThisChat =
            onMeshScreen && activePanel == objects.messages_panel && container == activeMsgContainer;
        if (!viewingThisChat) {
            // Count it against the conversation it belongs to, not just against the device.
            // A broadcast belongs to its channel; anything else is a direct message from
            // `from` - the same test notif_add() below uses.
            unread_add(to == UINT32_MAX ? unreadKeyForChannel(ch) : from);
            unreadMessages = unread_total();
            updateUnreadMessages();
            channels_unread_changed(); // if that list is up, its badges just went stale
            // nodes[from] again: operator[] INSERTS a null for a key MUI has purged, and the
            // very next thing here dereferences it. Look it up once, safely, and share it.
            auto fromIt = nodes.find(from);
            lv_obj_t *fromPanel = (fromIt != nodes.end()) ? fromIt->second : nullptr;
            const char *senderName = fromPanel ? lv_label_get_text(fromPanel->LV_OBJ_IDX(node_lbl_idx)) : nullptr;
            const bool muted = db.channel[ch].settings.module_settings.is_muted;

            if ((!onMeshScreen || activePanel != objects.messages_panel) && db.uiConfig.alert_enabled && !muted &&
                senderName) {
                showMessagePopup(from, to, ch, senderName);
            }

            // Jake, 2026-09-18: a message arriving while you are in ANY other app was
            // invisible, because MUI's pop-up is a child of main_screen. The notification
            // centre keeps who it was from and floats its own card over whatever is on
            // screen. Muting a channel silences this too — a mute that only half works is
            // worse than none.
            if (db.uiConfig.alert_enabled && !muted) {
                char body[56];
                snprintf(body, sizeof(body), "%s", msg ? msg : "");
                notif_add(from, ch, to == UINT32_MAX, senderName ? senderName : "Someone", body);
            }
            lv_obj_add_flag(container, LV_OBJ_FLAG_HIDDEN);
        }
        if (container != activeMsgContainer)
            highlightChat(from, to, ch);
    } else {
        if (container != activeMsgContainer)
            lv_obj_add_flag(container, LV_OBJ_FLAG_HIDDEN);
    }
}

/**
 * @brief Display message bubble in related message container
 *
 * @param nodeNum
 * @param container
 * @param ch
 * @param msg
 */
void TFTView_320x240::newMessage(uint32_t nodeNum, lv_obj_t *container, uint8_t ch, const char *msg)
{
    lv_obj_t *hiddenPanel = lv_obj_create(container);
    lv_obj_set_width(hiddenPanel, lv_pct(100));
    lv_obj_set_height(hiddenPanel, LV_SIZE_CONTENT); /// 50
    lv_obj_set_align(hiddenPanel, LV_ALIGN_CENTER);
    lv_obj_clear_flag(hiddenPanel, LV_OBJ_FLAG_SCROLLABLE); /// Flags
    lv_obj_set_style_radius(hiddenPanel, 0, ((lv_style_selector_t)LV_PART_MAIN | (lv_style_selector_t)LV_STATE_DEFAULT));
    add_style_panel_style(hiddenPanel);
    lv_obj_set_style_pad_left(hiddenPanel, 0, ((lv_style_selector_t)LV_PART_MAIN | (lv_style_selector_t)LV_STATE_DEFAULT));
    lv_obj_set_style_pad_right(hiddenPanel, 0, ((lv_style_selector_t)LV_PART_MAIN | (lv_style_selector_t)LV_STATE_DEFAULT));
    lv_obj_set_style_pad_top(hiddenPanel, 0, ((lv_style_selector_t)LV_PART_MAIN | (lv_style_selector_t)LV_STATE_DEFAULT));
    lv_obj_set_style_pad_bottom(hiddenPanel, 0, ((lv_style_selector_t)LV_PART_MAIN | (lv_style_selector_t)LV_STATE_DEFAULT));

    lv_obj_t *msgLabel = lv_label_create(hiddenPanel);
    // calculate expected size of text bubble, to make it look nicer
    lv_coord_t width = lv_txt_get_width(msg, strlen(msg), &ui_font_montserrat_14, 0);
    lv_obj_set_width(msgLabel, std::max<int32_t>(std::min<int32_t>((int32_t)(width), 160) + 10, 40));
    lv_obj_set_height(msgLabel, LV_SIZE_CONTENT);
    lv_obj_set_align(msgLabel, LV_ALIGN_LEFT_MID);
    lv_label_set_text(msgLabel, msg);
    add_style_new_message_style(msgLabel);
    lv_obj_add_flag(msgLabel, LV_OBJ_FLAG_CLICK_FOCUSABLE);
    lv_obj_add_event_cb(msgLabel, ui_event_chatNodeButton, LV_EVENT_CLICKED, (void *)nodeNum);

    if (state == MeshtasticView::eRunning) {
        lv_obj_scroll_to_view(hiddenPanel, LV_ANIM_ON);
        lv_obj_move_foreground(objects.message_input_area);
    }
}

/**
 * restore messages from persistent log
 */
void TFTView_320x240::restoreMessage(const LogMessage &msg)
{
    //((uint8_t *)msg.bytes)[msg._size] = 0;
    // ILOG_DEBUG("restoring msg from:0x%08x, to:0x%08x, ch:%d, time:%d, status:%d, trash:%d, size:%d, '%s'", msg.from, msg.to,
    //           msg.ch, msg.time, (int)msg.status, msg.trashFlag, msg._size, msg.bytes);

    if (msg.from == ownNode) {
        lv_obj_t *container = nullptr;
        if (msg.to == UINT32_MAX) {
            if (msg.trashFlag && chats.find(msg.ch) != chats.end()) {
                ILOG_DEBUG("trashFlag set for channel %d", msg.ch);
                eraseChat(msg.ch);
                return;
            } else {
                container = newMessageContainer(msg.from, msg.to, msg.ch);
            }
        } else {
            if (nodes.find(msg.to) != nodes.end()) {
                if (msg.trashFlag && chats.find(msg.to) != chats.end()) {
                    ILOG_DEBUG("trashFlag set for node %08x", msg.to);
                    eraseChat(msg.to);
                    return;
                } else {
                    container = newMessageContainer(msg.to, msg.from, msg.ch);
                }
            } else {
                ILOG_DEBUG("to node 0x%08x not in db", msg.to);
                MeshtasticView::addOrUpdateNode(msg.to, msg.ch, 0, eRole::unknown, false, false);
            }
        }
        if (container) {
            if (container != activeMsgContainer)
                lv_obj_add_flag(container, LV_OBJ_FLAG_HIDDEN);
            addMessage(container, msg.time, 0, (char *)msg.bytes, msg.status);
        }
    } else if (nodes.find(msg.from) != nodes.end()) {
        if (msg.trashFlag && chats.find(msg.from) != chats.end()) {
            ILOG_DEBUG("trashFlag set for node %08x", msg.from);
            eraseChat(msg.from);
            return;
        } else {
            uint32_t time = msg.time ? msg.time : UINT32_MAX; // don't overwrite 0 with actual time
            newMessage(msg.from, msg.to, msg.ch, (const char *)msg.bytes, time);
        }
    } else {
        int pos = 0;
        char buf[284]; // 237 + 4 + 40 + 2 + 1
        if (msg.to != UINT32_MAX) {
            // from node not in db
            ILOG_DEBUG("from node 0x%08x not in db", msg.from);
            MeshtasticView::addOrUpdateNode(msg.from, msg.ch, 0, eRole::unknown, false, false);
        } else {
            ILOG_DEBUG("from node 0x%08x not in db and no need to insert", msg.from);
            pos += sprintf(buf, "%04x ", msg.from & 0xffff);
        }
        uint32_t len = timestamp(buf + pos, msg.time, false);
        memcpy(buf + pos + len, msg.bytes, msg.length());
        buf[pos + len + msg.length()] = 0;

        lv_obj_t *container = newMessageContainer(msg.from, msg.to, msg.ch);
        lv_obj_add_flag(container, LV_OBJ_FLAG_HIDDEN);
        newMessage(msg.from, container, msg.ch, buf);
    }
}

/**
 * @brief Add a new chat to the chat panel to access the message container
 *
 * @param from
 * @param to
 * @param ch
 */
void TFTView_320x240::addChat(uint32_t from, uint32_t to, uint8_t ch)
{
    uint32_t index = ((to == UINT32_MAX || from == 0) ? ch : from);
    auto it = chats.find(index);
    if (it != chats.end())
        return;

    lv_obj_t *chatDelBtn = nullptr;
    lv_obj_t *parent_obj = objects.chats_panel;

    // ChatsButton
    lv_obj_t *chatBtn = lv_btn_create(parent_obj);
    lv_obj_set_pos(chatBtn, 0, 0);
    lv_obj_set_size(chatBtn, LV_PCT(100), buttonSize);
    lv_obj_add_flag(chatBtn, LV_OBJ_FLAG_SCROLL_ON_FOCUS);
    lv_obj_clear_flag(chatBtn, LV_OBJ_FLAG_SCROLLABLE);
    add_style_home_button_style(chatBtn);
    lv_obj_set_style_align(chatBtn, LV_ALIGN_TOP_MID,
                           ((lv_style_selector_t)LV_PART_MAIN | (lv_style_selector_t)LV_STATE_DEFAULT));
    lv_obj_set_style_border_color(chatBtn, colorMidGray,
                                  ((lv_style_selector_t)LV_PART_MAIN | (lv_style_selector_t)LV_STATE_DEFAULT));
    lv_obj_set_style_border_width(chatBtn, 1, ((lv_style_selector_t)LV_PART_MAIN | (lv_style_selector_t)LV_STATE_DEFAULT));
    lv_obj_set_style_shadow_ofs_x(chatBtn, 1, ((lv_style_selector_t)LV_PART_MAIN | (lv_style_selector_t)LV_STATE_DEFAULT));
    lv_obj_set_style_shadow_ofs_y(chatBtn, 2, ((lv_style_selector_t)LV_PART_MAIN | (lv_style_selector_t)LV_STATE_DEFAULT));
    lv_obj_set_style_radius(chatBtn, 6, ((lv_style_selector_t)LV_PART_MAIN | (lv_style_selector_t)LV_STATE_DEFAULT));
    lv_obj_set_style_pad_left(chatBtn, 3, ((lv_style_selector_t)LV_PART_MAIN | (lv_style_selector_t)LV_STATE_DEFAULT));
    lv_obj_set_style_pad_right(chatBtn, 0, ((lv_style_selector_t)LV_PART_MAIN | (lv_style_selector_t)LV_STATE_DEFAULT));
    lv_obj_set_style_pad_top(chatBtn, 0, ((lv_style_selector_t)LV_PART_MAIN | (lv_style_selector_t)LV_STATE_DEFAULT));
    lv_obj_set_style_pad_bottom(chatBtn, 0, ((lv_style_selector_t)LV_PART_MAIN | (lv_style_selector_t)LV_STATE_DEFAULT));
    lv_obj_set_style_pad_row(chatBtn, 0, ((lv_style_selector_t)LV_PART_MAIN | (lv_style_selector_t)LV_STATE_DEFAULT));
    lv_obj_set_style_pad_column(chatBtn, 0, ((lv_style_selector_t)LV_PART_MAIN | (lv_style_selector_t)LV_STATE_DEFAULT));
    lv_obj_move_to_index(chatBtn, 0);

    char buf[64];
    if (to == UINT32_MAX || from == 0) {
        sprintf(buf, "%d: %s", (int)ch, lv_label_get_text(channel[ch]));
    } else {
        auto it = nodes.find(from);
        if (it != nodes.end()) {
            sprintf(buf, "%s: %s", lv_label_get_text(it->second->LV_OBJ_IDX(node_lbs_idx)),
                    lv_label_get_text(it->second->LV_OBJ_IDX(node_lbl_idx)));
        } else {
            sprintf(buf, "!%08x", from);
        }
    }

    {
        lv_obj_t *parent_obj = chatBtn;
        {
            // ChatsButtonLabel
            lv_obj_t *obj = lv_label_create(parent_obj);
            objects.chats_button_label = obj;
            lv_obj_set_pos(obj, 0, 0);
            lv_obj_set_size(obj, LV_PCT(100), LV_SIZE_CONTENT);
            lv_label_set_long_mode(obj, LV_LABEL_LONG_DOT);
            lv_label_set_text(obj, buf);
            lv_obj_set_style_align(obj, LV_ALIGN_LEFT_MID,
                                   ((lv_style_selector_t)LV_PART_MAIN | (lv_style_selector_t)LV_STATE_DEFAULT));
            lv_obj_set_style_text_align(obj, LV_TEXT_ALIGN_LEFT,
                                        ((lv_style_selector_t)LV_PART_MAIN | (lv_style_selector_t)LV_STATE_DEFAULT));
        }
        {
            // ChatDelButton
            lv_obj_t *obj = lv_btn_create(parent_obj);
            chatDelBtn = obj;
            lv_obj_set_pos(obj, -3, -1);
            lv_obj_set_size(obj, 40, 23);
            lv_obj_clear_flag(obj, LV_OBJ_FLAG_SCROLLABLE);
            lv_obj_set_style_align(obj, LV_ALIGN_RIGHT_MID,
                                   ((lv_style_selector_t)LV_PART_MAIN | (lv_style_selector_t)LV_STATE_DEFAULT));
            lv_obj_set_style_bg_color(obj, colorDarkRed,
                                      ((lv_style_selector_t)LV_PART_MAIN | (lv_style_selector_t)LV_STATE_DEFAULT));
            lv_obj_add_flag(obj, LV_OBJ_FLAG_HIDDEN);
            {
                lv_obj_t *parent_obj = obj;
                {
                    // DelLabel
                    lv_obj_t *chatDelBtn = lv_label_create(parent_obj);
                    lv_obj_set_pos(chatDelBtn, 0, 0);
                    lv_obj_set_size(chatDelBtn, LV_SIZE_CONTENT, LV_SIZE_CONTENT);
                    lv_label_set_text(chatDelBtn, _("DEL"));
                    lv_obj_set_style_align(chatDelBtn, LV_ALIGN_CENTER,
                                           ((lv_style_selector_t)LV_PART_MAIN | (lv_style_selector_t)LV_STATE_DEFAULT));
                }
            }
        }
    }

    chats[index] = chatBtn;
    updateActiveChats();
    if (index > c_max_channels) {
        if (nodes.find(index) != nodes.end())
            applyNodesFilter(index);
    }

    lv_obj_add_event_cb(chatBtn, ui_event_ChatButton, LV_EVENT_ALL, (void *)index);
    lv_obj_add_event_cb(chatDelBtn, ui_event_ChatDelButton, LV_EVENT_CLICKED, (void *)index);
}

void TFTView_320x240::highlightChat(uint32_t from, uint32_t to, uint8_t ch)
{
    uint32_t index = ((to == UINT32_MAX || from == 0) ? ch : from);
    auto it = chats.find(index);
    if (it != chats.end()) {
        // mark chat in color
        lv_obj_set_style_border_color(it->second, colorOrange,
                                      ((lv_style_selector_t)LV_PART_MAIN | (lv_style_selector_t)LV_STATE_DEFAULT));
    }
}

void TFTView_320x240::updateActiveChats(void)
{
    char buf[48];
    sprintf(buf, _p("%d active chat(s)", chats.size()), chats.size());
    lv_label_set_text(objects.top_chats_label, buf);
}

/**
 * @brief Display banner showing to be patient while restoring messages
 */
void TFTView_320x240::notifyRestoreMessages(int32_t percentage)
{
    lv_bar_set_value(objects.message_restore_bar, percentage, LV_ANIM_OFF);
}

void TFTView_320x240::notifyMessagesRestored(void)
{
    MeshtasticView::notifyMessagesRestored();
    lv_obj_add_flag(objects.msg_restore_panel, LV_OBJ_FLAG_HIDDEN);
    updateActiveChats();
    updateNodesFiltered(true);
}

/**
 * @brief display new message popup panel
 *
 * @param from sender (NULL for removing popup)
 * @param to individual or group message
 * @param ch received channel
 */
void TFTView_320x240::showMessagePopup(uint32_t from, uint32_t to, uint8_t ch, const char *name)
{
    if (name) {
        static char buf[64];
        sprintf(buf, _("New message from \n%s"), name);
        buf[38] = '\0'; // cut too long userName
        lv_label_set_text(objects.msg_popup_label, buf);
        if (to == UINT32_MAX)
            objects.msg_popup_button->user_data = (void *)(uint32_t)ch; // store the channel in the button's data
        else
            objects.msg_popup_button->user_data = (void *)from; // store the node in the button's data
        lv_obj_clear_flag(objects.msg_popup_panel, LV_OBJ_FLAG_HIDDEN);

        if (db.module_config.external_notification.alert_message)
            lv_disp_trig_activity(NULL);

        lv_group_focus_obj(objects.msg_popup_button);
    }
}

void TFTView_320x240::hideMessagePopup(void)
{
    lv_obj_add_flag(objects.msg_popup_panel, LV_OBJ_FLAG_HIDDEN);
}

/**
 * @brief Display messages of a group channel
 *
 * @param ch
 */
void TFTView_320x240::showMessages(uint8_t ch)
{
    if (!messagesRestored) {
        // display message restoration progress banner
        lv_obj_clear_flag(objects.msg_popup_panel, LV_OBJ_FLAG_HIDDEN);
        lv_group_focus_obj(objects.msg_popup_button);
        return;
    }

    lv_obj_add_flag(activeMsgContainer, LV_OBJ_FLAG_HIDDEN);
    activeMsgContainer = channelGroup[ch];
    if (!activeMsgContainer) {
        activeMsgContainer = newMessageContainer(0, UINT32_MAX, ch);
    }

    activeMsgContainer->user_data = (void *)(uint32_t)ch;
    lv_obj_clear_flag(activeMsgContainer, LV_OBJ_FLAG_HIDDEN);
    lv_label_set_text(objects.top_group_chat_label, lv_label_get_text(channel[ch]));
    ui_set_active(objects.messages_button, objects.messages_panel, objects.top_group_chat_panel);
}

/**
 * @brief Display messages from a node
 *
 * @param nodeNum
 */
void TFTView_320x240::showMessages(uint32_t nodeNum)
{
    // ⚠️ The node panel has to exist BEFORE the conversation is opened. handleAddMessage reads
    // the destination's channel and key straight off nodes[num], so a chat opened for a node MUI
    // has no panel for would take the device down the moment a message was typed into it. That is
    // reachable: MAX_NUM_NODES_VIEW caps the panels at 250 and purges the oldest, while the Nodes
    // app lists everything NodeDB holds — so the two CAN disagree.
    auto nodeIt = nodes.find(nodeNum);
    if (nodeIt == nodes.end() || !nodeIt->second) {
        ILOG_WARN("showMessages: no node panel for 0x%08x, refusing to open a chat", (unsigned)nodeNum);
        return;
    }
    lv_obj_add_flag(activeMsgContainer, LV_OBJ_FLAG_HIDDEN);
    activeMsgContainer = messages[nodeNum];
    if (!activeMsgContainer) {
        activeMsgContainer = newMessageContainer(nodeNum, 0, 0);
    }
    activeMsgContainer->user_data = (void *)nodeNum;
    lv_obj_clear_flag(activeMsgContainer, LV_OBJ_FLAG_HIDDEN);
    lv_obj_t *p = nodeIt->second;
    if (p) {
        lv_label_set_text(objects.top_messages_node_label, lv_label_get_text(p->LV_OBJ_IDX(node_lbl_idx)));
        ui_set_active(objects.messages_button, objects.messages_panel, objects.top_messages_panel);
        switch ((unsigned long)p->LV_OBJ_IDX(node_bat_idx)->user_data) {
        case 0:
            lv_obj_set_style_bg_image_src(objects.top_messages_node_image, &img_lock_channel_image,
                                          ((lv_style_selector_t)LV_PART_MAIN | (lv_style_selector_t)LV_STATE_DEFAULT));
            break;
        case 1:
            lv_obj_set_style_bg_image_src(objects.top_messages_node_image, &img_lock_secure_image,
                                          ((lv_style_selector_t)LV_PART_MAIN | (lv_style_selector_t)LV_STATE_DEFAULT));
            break;
        default:
            lv_obj_set_style_bg_image_src(objects.top_messages_node_image, &img_lock_slash_image,
                                          ((lv_style_selector_t)LV_PART_MAIN | (lv_style_selector_t)LV_STATE_DEFAULT));
            break;
        }
        // Only THIS node's conversation. The channel overload above does not clear anything
        // itself; channels are handled on the way out of the panel, from user_data.
        unread_clear(nodeNum);
        unreadMessages = unread_total();
        notif_clear_one(nodeNum, 0, false);
        updateUnreadMessages();
    } else {
        // TODO: log error
    }
}

/**
 * @brief Place keyboard at a suitable space above or below the text input area
 *
 * @param textArea
 */
void TFTView_320x240::showKeyboard(lv_obj_t *textArea)
{
    lv_area_t text_coords, kb_coords;
    lv_obj_get_coords(textArea, &text_coords);
    lv_obj_get_coords(objects.keyboard, &kb_coords);
    uint32_t kb_h = kb_coords.y2 - kb_coords.y1;
    uint32_t v = lv_display_get_vertical_resolution(displaydriver->getDisplay());

    if (textArea == objects.message_input_area) {
        if (kbdSlideState != eKbdHidden)
            return;

        // if keyboard is to be shown in message input area then scroll the panel using animation
        static auto shown_cb = [](_lv_anim_t *) { kbdSlideState = eKbdShown; };

        static lv_anim_t a1;
        int32_t panelY = lv_obj_get_y(objects.messages_panel);
        if (kbdPanelBaseY == INT32_MIN)
            kbdPanelBaseY = panelY;

        kbdSlideState = eKbdSliding;
        lv_anim_init(&a1);
        lv_anim_set_var(&a1, objects.messages_panel);
        lv_anim_set_exec_cb(&a1, kbdSlideAnimCB);
        lv_anim_set_values(&a1, panelY, kbdPanelBaseY - kb_h);
        lv_anim_set_duration(&a1, 300);
        lv_anim_set_path_cb(&a1, lv_anim_path_linear);
        lv_anim_start(&a1);

        static lv_anim_t a2;
        lv_anim_init(&a2);
        lv_anim_set_var(&a2, objects.keyboard);
        lv_anim_set_exec_cb(&a2, kbdSlideAnimCB);
        lv_anim_set_values(&a2, v, v - kb_h);
        lv_anim_set_duration(&a2, 300);
        lv_anim_set_path_cb(&a2, lv_anim_path_linear);
        lv_anim_set_deleted_cb(&a2, shown_cb);
        lv_anim_start(&a2);
    } else {
        if (text_coords.y1 > kb_h + 30) {
            // if enough place above put under top panel
            lv_obj_set_pos(objects.keyboard, 0, 28);
        } else if ((text_coords.y1 + 10) > v / 2) {
            // if text area is at lower half then place above text area
            lv_obj_set_pos(objects.keyboard, 0, text_coords.y1 - kb_h - 2);
        } else {
            // place below text area
            lv_obj_set_pos(objects.keyboard, 0, text_coords.y2 + 3);
        }
    }
    lv_keyboard_set_textarea(objects.keyboard, textArea);
}

void TFTView_320x240::hideKeyboard(lv_obj_t *panel)
{
    lv_area_t kb_coords;
    lv_obj_get_coords(objects.keyboard, &kb_coords);
    uint32_t kb_h = kb_coords.y2 - kb_coords.y1;
    uint32_t v = lv_display_get_vertical_resolution(displaydriver->getDisplay());

    if (panel == objects.messages_panel) {
        if (kbdSlideState != eKbdShown)
            return;

        static auto deleted_cb = [](_lv_anim_t *) {
            lv_obj_add_flag(objects.keyboard, LV_OBJ_FLAG_HIDDEN);
            kbdSlideState = eKbdHidden;
        };

        static lv_anim_t a1;

        kbdSlideState = eKbdSliding;
        lv_anim_init(&a1);
        lv_anim_set_var(&a1, panel);
        lv_anim_set_exec_cb(&a1, kbdSlideAnimCB);
        lv_anim_set_values(&a1, lv_obj_get_y(panel), kbdPanelBaseY);
        lv_anim_set_duration(&a1, 300);
        lv_anim_set_path_cb(&a1, lv_anim_path_linear);
        lv_anim_start(&a1);

        static lv_anim_t a2;
        lv_anim_init(&a2);
        lv_anim_set_var(&a2, objects.keyboard);
        lv_anim_set_exec_cb(&a2, kbdSlideAnimCB);
        lv_anim_set_values(&a2, lv_obj_get_y(objects.keyboard), v);
        lv_anim_set_duration(&a2, 300);
        lv_anim_set_path_cb(&a2, lv_anim_path_linear);
        lv_anim_set_deleted_cb(&a2, deleted_cb);
        lv_anim_start(&a2);
    }
}

/**
 * @brief Put keyboard and message panel back to their rest position without animating,
 *        e.g. when a menu button switches panels while a slide is still running.
 */
void TFTView_320x240::resetKeyboardSlide(void)
{
    lv_anim_delete(objects.messages_panel, kbdSlideAnimCB);
    lv_anim_delete(objects.keyboard, kbdSlideAnimCB);
    if (kbdPanelBaseY != INT32_MIN)
        lv_obj_set_y(objects.messages_panel, kbdPanelBaseY);
    lv_obj_set_y(objects.keyboard, lv_display_get_vertical_resolution(displaydriver->getDisplay()));
    lv_obj_add_flag(objects.keyboard, LV_OBJ_FLAG_HIDDEN);
    kbdSlideState = eKbdHidden;
}

lv_obj_t *TFTView_320x240::showQrCode(lv_obj_t *parent, const char *data)
{
    lv_color_t bg_color = colorMesh;
    lv_color_t fg_color = lv_palette_darken(LV_PALETTE_BLUE, 4);
    qr = lv_qrcode_create(parent);
    int32_t size = std::min<int32_t>(lv_obj_get_width(parent), lv_obj_get_height(parent)) - 8;
    lv_qrcode_set_size(qr, size);
    lv_qrcode_set_dark_color(qr, fg_color);
    lv_qrcode_set_light_color(qr, bg_color);
    lv_qrcode_update(qr, data, strlen(data));
    lv_obj_center(qr);
    lv_obj_set_style_border_color(qr, fg_color, 0);
    lv_obj_set_style_border_width(qr, 4, 0);
    return qr;
}

/**
 * Enable underlying panel, buttons and scrollbar after it was disabled
 */
void TFTView_320x240::enablePanel(lv_obj_t *panel)
{
    lv_obj_clear_state(panel, LV_STATE_DISABLED);
    lv_obj_set_scrollbar_mode(panel, LV_SCROLLBAR_MODE_AUTO);
    lv_obj_add_flag(panel, LV_OBJ_FLAG_SCROLLABLE);

    auto enableButtons = [](lv_obj_t *obj, void *) -> lv_obj_tree_walk_res_t {
        if (obj->class_p == &lv_button_class) {
            lv_obj_clear_state(obj, LV_STATE_DISABLED);
        }
        return LV_OBJ_TREE_WALK_NEXT;
    };

    lv_obj_tree_walk(panel, enableButtons, NULL);
}

/**
 * Disable underlying panel with it's children buttons and scrollbar
 */
void TFTView_320x240::disablePanel(lv_obj_t *panel)
{
    lv_obj_add_state(panel, LV_STATE_DISABLED);
    lv_obj_set_scrollbar_mode(panel, LV_SCROLLBAR_MODE_OFF);
    lv_obj_clear_flag(panel, LV_OBJ_FLAG_SCROLLABLE);

    auto disableButtons = [](lv_obj_t *obj, void *) -> lv_obj_tree_walk_res_t {
        if (obj->class_p == &lv_button_class) {
            lv_obj_add_state(obj, LV_STATE_DISABLED);
        }
        return LV_OBJ_TREE_WALK_NEXT;
    };

    lv_obj_tree_walk(panel, disableButtons, NULL);
}

/**
 * Set focus to first button of a panel
 */
void TFTView_320x240::setGroupFocus(lv_obj_t *panel)
{
    if (panel == objects.home_panel) {
        lv_group_focus_obj(objects.home_mail_button);
    } else if (panel == objects.nodes_panel) {
        lv_group_focus_obj(objects.node_button);
    } else if (panel == objects.groups_panel) {
        lv_group_focus_obj(objects.channel_button0);
    } else if (panel == objects.messages_panel) {
        lv_group_focus_obj(objects.message_input_area);
    } else if (panel == objects.chats_panel) {
        if (chats.size() > 0) {
            lv_group_focus_obj(panel->spec_attr->children[1]); // TODO: does not work
        }
    } else if (panel == objects.map_panel) {

    } else if (panel == objects.settings_screen_lock_panel) {
        lv_group_focus_obj(objects.screen_lock_button_matrix);
    } else if (panel == objects.controller_panel) {
        lv_group_focus_obj(objects.basic_settings_user_button);
    } else {
        for (int i = 0; i < lv_obj_get_child_count(panel); i++) {
            if (panel->spec_attr->children[i]->class_p == &lv_button_class) {
                lv_group_focus_obj(panel->spec_attr->children[i]);
                break;
            }
        }
    }
}

/**
 * input group used by keyboard and/or pointer for dynamic assignment
 */
void TFTView_320x240::setInputGroup(void)
{
    lv_group_t *group = lv_group_get_default();

    if (group && inputdriver->hasKeyboardDevice())
        lv_indev_set_group(inputdriver->getKeyboard(), group);

    if (group && inputdriver->hasPointerDevice())
        lv_indev_set_group(inputdriver->getPointer(), group);
}

void TFTView_320x240::setInputButtonLabel(void)
{
    // update input button label
    std::string current_kbd = inputdriver->getCurrentKeyboardDevice();
    std::string current_ptr = inputdriver->getCurrentPointerDevice();

    char label[40];
    lv_snprintf(label, sizeof(label), _("Input Control: %s/%s"), current_ptr.c_str(), current_kbd.c_str());
    lv_label_set_text(objects.basic_settings_input_label, label);
}
// -------- helpers --------

void TFTView_320x240::removeNode(uint32_t nodeNum)
{
    auto it = nodes.find(nodeNum);
    if (it != nodes.end()) {
    }
}

void TFTView_320x240::setNodeImage(uint32_t nodeNum, eRole role, bool unmessagable, lv_obj_t *img)
{
    uint32_t bgColor, fgColor;
    std::tie(bgColor, fgColor) = nodeColor(nodeNum);
    if (unmessagable) {
        lv_image_set_src(img, &img_unmessagable_image);
        lv_obj_set_style_border_color(img, lv_color_hex(bgColor),
                                      ((lv_style_selector_t)LV_PART_MAIN | (lv_style_selector_t)LV_STATE_DEFAULT));
        lv_obj_set_style_bg_color(img, lv_color_hex(0x202020),
                                  ((lv_style_selector_t)LV_PART_MAIN | (lv_style_selector_t)LV_STATE_DEFAULT));
        lv_obj_set_style_img_recolor(img, lv_color_hex(0xFF5555),
                                     ((lv_style_selector_t)LV_PART_MAIN | (lv_style_selector_t)LV_STATE_DEFAULT));
        lv_obj_set_style_img_recolor_opa(img, 255, ((lv_style_selector_t)LV_PART_MAIN | (lv_style_selector_t)LV_STATE_DEFAULT));
        return;
    } else {
        switch (role) {
        case client:
        case client_mute:
        case client_hidden:
        case tak: {
            lv_image_set_src(img, &img_node_client_image);
            break;
        }
        case router_client: {
            lv_image_set_src(img, &img_top_nodes_image);
            break;
        }
        case repeater:
        case router:
        case router_late: {
            lv_image_set_src(img, &img_node_router_image);
            break;
        }
        case tracker:
        case sensor:
        case lost_and_found:
        case tak_tracker: {
            lv_image_set_src(img, &img_node_sensor_image);
            break;
        }
        case unknown: {
            lv_image_set_src(img, &img_circle_question_image);
            break;
        }
        default:
            lv_image_set_src(img, &img_node_client_image);
            break;
        }
    }
    lv_obj_set_style_bg_color(img, lv_color_hex(bgColor),
                              ((lv_style_selector_t)LV_PART_MAIN | (lv_style_selector_t)LV_STATE_DEFAULT));
    lv_obj_set_style_border_color(img, lv_color_hex(bgColor),
                                  ((lv_style_selector_t)LV_PART_MAIN | (lv_style_selector_t)LV_STATE_DEFAULT));
    lv_obj_set_style_img_recolor_opa(img, fgColor ? 0 : 255,
                                     ((lv_style_selector_t)LV_PART_MAIN | (lv_style_selector_t)LV_STATE_DEFAULT));
}

void TFTView_320x240::updateNodesStatus(void)
{
    char buf[40];
    lv_snprintf(buf, sizeof(buf), _p("%d of %d nodes online", nodeCount), nodesOnline, nodeCount);
    lv_label_set_text(objects.home_nodes_label, buf);

    if (nodesFiltered)
        lv_snprintf(buf, sizeof(buf), _("Filter: %d of %d nodes"), nodeCount - nodesFiltered, nodeCount);
    lv_label_set_text(objects.top_nodes_online_label, buf);
}

/**
 * @brief Dynamically update all nodes filter and highlight
 *        Because the update can take quite some time (tens of ms) it is done in smaller
 *        chunks of 10 nodes per invocation, so it must be periodically called
 *        TODO: check for side effects if new nodes are inserted or removed during filter processing
 * @param reset indicates to start update from beginning of node list otherwise
 *        continue with iterator position or skip if done
 */
void TFTView_320x240::updateNodesFiltered(bool reset)
{
    static auto it = nodes.begin();
    if (reset || nodesChanged) {
        nodesFiltered = 0;
        nodesChanged = false;
        processingFilter = true;
        it = nodes.begin();
    }

    for (int i = 0; i < 10 && it != nodes.end(); i++) {
        applyNodesFilter(it->first, true);
        it++;
    }

    if (it == nodes.end()) {
        processingFilter = false;
    }
    updateNodesStatus();
}

/**
 * @brief Update last heard display/user_data/counter to current time
 *
 * @param nodeNum
 */
void TFTView_320x240::updateLastHeard(uint32_t nodeNum)
{
    // ⚠️ PRIME SUSPECT for the 15-second stalls. This runs on EVERY packet and reorders a
    // 229-entry list by hand, which also dirties the container and makes LVGL redraw it -
    // over the same SPI bus this task is holding the lock for. The code already carries a
    // scar from this path (see the _lv_ll_move_before note above). Broken into pieces so the
    // freeze record says which part, rather than just naming the function.
    tdeck_tft_where = "lh-retract";
    retractOnNodeHeard(nodeNum); // they are demonstrably in range this second - best chance we get
    auto it = nodes.find(nodeNum);
    if (it != nodes.end() && it->second) {
        time_t lastHeard = (time_t)it->second->LV_OBJ_IDX(node_lh_idx)->user_data;
        it->second->LV_OBJ_IDX(node_lh_idx)->user_data = (void *)curtime;
        lv_label_set_text(it->second->LV_OBJ_IDX(node_lh_idx), _("now"));
        if (it->first != ownNode) {
            if (lastHeard > 0 && curtime - lastHeard >= secs_until_offline) {
                nodesOnline++;
                tdeck_tft_where = "lh-filter";
                applyNodesFilter(nodeNum);
                updateNodesStatus();
            }
            // move to top position
            tdeck_tft_where = "lh-reorder";
            lv_obj_move_to_index(it->second, 1);

            // re-arrange the group linked list i.e. move the node after the top position
            lv_ll_t *lv_group_ll = &lv_group_get_default()->obj_ll;
            void *act = it->second->LV_OBJ_IDX(node_btn_idx)->user_data;
            if (lv_group_ll && act)
                _lv_ll_move_before(lv_group_ll, act, _lv_ll_get_next(lv_group_ll, topNodeLL));
        }
    }
}

/**
 * @brief update last heard display for all nodes; also update nodes online
 *
 */
// ⭐ THE FREEZE LIVED HERE. See the commit: 229 nodes x lv_label_set_text + a full re-filter,
// every 60 s, on the tft task, holding spiLock the whole time. The device's own breadcrumb
// caught it as a 73-second stall with ui=r - running flat out, not blocked.
//
// Two rules now:
//   * If the Nodes list is not on screen, do NOTHING. These labels are only ever read from that
//     panel, so updating them while it is hidden paints nothing anyone can see. The list is
//     marked stale and refreshed when it is actually opened.
//   * When it IS on screen, do a slice per pass instead of all of them, so the longest stall is
//     a fraction of a second rather than tens of seconds.
void TFTView_320x240::updateAllLastHeard(void)
{
    if (activePanel != objects.nodes_panel) {
        lastHeardStale = true; // catch up when the panel is opened - nobody can see it until then
        return;
    }
    lastHeardStale = false;

    uint16_t online = 0;
    time_t lastHeard;
    // Where the last pass stopped. Walking a slice per second keeps the readings live without
    // ever handing the panel a multi-second block of work.
    size_t idx = 0;
    size_t done = 0;
    for (auto it : nodes) {
        if (idx++ < lastHeardCursor)
            continue;
        if (done >= kNodesPerPass)
            break;
        done++;
        char buf[32];
        if (it.first == ownNode) { // own node is always now, so do update
            lastHeard = curtime;
            it.second->LV_OBJ_IDX(node_lh_idx)->user_data = (void *)lastHeard;
        } else {
            lastHeard = (time_t)it.second->LV_OBJ_IDX(node_lh_idx)->user_data;
        }
        if (lastHeard) {
            bool isOnline = lastHeardToString(lastHeard, buf);
            lv_label_set_text(it.second->LV_OBJ_IDX(node_lh_idx), buf);
            if (isOnline)
                online++;
        }
    }
    // ⚠️ The online count is only meaningful once a whole sweep has been made, so it is only
    // published at the end of one. A count from a partial slice would flicker every second.
    if (lastHeardCursor + done >= nodes.size()) {
        lastHeardCursor = 0;
        nodesOnline = onlineAccum + online;
        onlineAccum = 0;
        updateNodesFiltered(true); // the expensive re-filter: once per sweep, not once per slice
        updateNodesStatus();
    } else {
        lastHeardCursor += done;
        onlineAccum += online;
    }
}

void TFTView_320x240::updateUnreadMessages(void)
{
    char buf[64];
    if (unreadMessages > 0) {
        sprintf(buf, unreadMessages == 1 ? _("%d new message") : _("%d new messages"), unreadMessages);
        lv_obj_set_style_bg_img_src(objects.home_mail_button, &img_home_mail_unread_button_image,
                                    ((lv_style_selector_t)LV_PART_MAIN | (lv_style_selector_t)LV_STATE_DEFAULT));
    } else {
        strcpy(buf, _("no new messages"));
        lv_obj_set_style_bg_img_src(objects.home_mail_button, &img_home_mail_button_image,
                                    ((lv_style_selector_t)LV_PART_MAIN | (lv_style_selector_t)LV_STATE_DEFAULT));
    }
    lv_label_set_text(objects.home_mail_label, buf);

    // Mirror the count into the launcher top bar (next to "mesh") and the lock pad's top-left;
    // blank when there are none, so both clear the moment messages are opened (unreadMessages is
    // reset to 0 on that path).
    char top[24];
    if (unreadMessages > 0)
        snprintf(top, sizeof(top), unreadMessages == 1 ? "%lu msg" : "%lu msgs", (unsigned long)unreadMessages);
    else
        top[0] = '\0';
    if (launcher_unread_label) {
        // "Notifications" rather than blank when there is nothing, matching the shared top bar
        // on every other screen. Blank gave no hint that the corner was tappable at all.
        lv_label_set_text(launcher_unread_label, top[0] ? top : "Notifications");
        lv_obj_set_style_text_color(launcher_unread_label,
                                    lv_color_hex(unreadMessages > 0 ? 0x30d158 : 0x8e8e93), LV_PART_MAIN);
        // The "mesh off" warning sits immediately right of this count, so it has to move when the
        // count's width changes ("" -> "3 msgs"). align_to is one-shot, so redo it here.
        if (launcher_mesh_off_label) {
            lv_obj_update_layout(launcher_unread_label);
            lv_obj_align_to(launcher_mesh_off_label, launcher_unread_label, LV_ALIGN_OUT_RIGHT_MID,
                            unreadMessages > 0 ? 6 : 0, 0);
        }
    }
    // The PIN pad still wants the COUNT only - blank when there is nothing. A permanent
    // "Notifications" on a keypad is noise, and it opens nothing from there.
    if (lockpad_unread_label)
        lv_label_set_text(lockpad_unread_label, top);
}

/**
 * @brief Called once a second to update time label
 *
 */
void TFTView_320x240::updateTime(void)
{
    char buf[80];
    time_t curr_time;
    time(&curr_time);
    if (!VALID_TIME(curr_time))
        curr_time = actTime;

    int len = 0;
    tm *curr_tm = localtime(&curr_time);
    if (VALID_TIME(curr_time) && (unsigned long)objects.home_time_button->user_data == 0 && curr_tm) {
        if (db.config.display.use_12h_clock) {
            len = strftime(buf, 40, "%I:%M:%S %p\n%a %d-%b-%g", curr_tm);
        } else {
            len = strftime(buf, 40, "%T %Z%z\n%a %d-%b-%g", curr_tm);
        }
    } else {
        uint32_t uptime = millis() / 1000;
        int hours = uptime / 3600;
        uptime -= hours * 3600;
        int minutes = uptime / 60;
        int seconds = uptime - minutes * 60;

        sprintf(&buf[len], _("uptime: %02d:%02d:%02d"), hours, minutes, seconds);
    }
    lv_label_set_text(objects.home_time_label, buf);
}

bool TFTView_320x240::updateSDCard(void)
{
    formatSD = false;
    sdStatsPolls = 0; // a fresh detection gets a fresh poll budget
    if (sdCard) {
        delete sdCard;
        sdCard = nullptr;
    }
#if defined(HAS_SDCARD) || defined(SENSECAP_INDICATOR)
    char buf[64];
#if defined(SENSECAP_INDICATOR)
    sdCard = new RemoteSdCard; // SD card behind the co-processor
#elif defined(HAS_SD_MMC)
    sdCard = new SDCard;
#else
    sdCard = new SdFsCard;
#endif
    ISdCard::ErrorType err = ISdCard::ErrorType::eNoError;
    if (sdCard->init() && sdCard->cardType() != ISdCard::eNone) {
        ILOG_DEBUG("SdCard init successful, card type: %d", sdCard->cardType());
        cardDetected = true;
        ISdCard::CardType cardType = sdCard->cardType();
        ISdCard::FatType fatType = sdCard->fatType();
        uint32_t totalSpaceGB = (sdCard->cardSize() + 500000000ULL) / (1000ULL * 1000ULL * 1000ULL);

        // ⛔ NO "USED" FIGURE AT BOOT - IT FROZE THE DEVICE FOR 15 SECONDS EVERY START.
        // usedBytes() is not a stored number: SdFat works it out by reading the card's ENTIRE
        // allocation table, and this called it twice. Measured 2026-09-29: the log goes silent at
        // "SdCard init successful" and the stall watcher fires 15.8s later with the UI task
        // holding spiLock - which the SD card shares with the screen AND the LoRa radio, so every
        // boot began with a 15-second radio blackout. The same record, left uncleared, then
        // labelled a later crash as if it were the cause. Card size and format are instant; the
        // used-space line on the Meshtastic home page was not worth that.
        sprintf(buf, _("%s: %d GB (%s)"),
                cardType == ISdCard::eMMC    ? "MMC"
                : cardType == ISdCard::eSD   ? "SDSC"
                : cardType == ISdCard::eSDHC ? "SDHC"
                : cardType == ISdCard::eSDXC ? "SDXC"
                                             : "UNKN",
                totalSpaceGB,
                fatType == ISdCard::eExFat   ? "exFAT"
                : fatType == ISdCard::eFat32 ? "FAT32"
                : fatType == ISdCard::eFat16 ? "FAT16"
                                             : "???");
        Themes::recolorButton(objects.home_sd_card_button, true);
        Themes::recolorText(objects.home_sd_card_label, true);
    } else {
        ILOG_DEBUG("SdCard init failed");
        err = sdCard->errorType();
        delete sdCard;
        sdCard = nullptr;
        cardDetected = false; // a poll must not paint stats over the error
    }

    if (!cardDetected || err != ISdCard::ErrorType::eNoError) {
        switch (err) {
        case ISdCard::ErrorType::eSlotEmpty:
            ILOG_ERROR("SD card slot empty");
            lv_snprintf(buf, sizeof(buf), _("SD slot empty"));
            break;
        case ISdCard::ErrorType::eFormatError:
            ILOG_ERROR("SD invalid format");
            lv_snprintf(buf, sizeof(buf), _("SD invalid format"));
            formatSD = true;
            break;
        case ISdCard::ErrorType::eNoMbrError:
            ILOG_ERROR("SD mbr not found");
            lv_snprintf(buf, sizeof(buf), _("SD mbr not found"));
            formatSD = true;
            break;
        case ISdCard::ErrorType::eCardError:
            ILOG_ERROR("SD card error");
            lv_snprintf(buf, sizeof(buf), _("SD card error"));
            break;
        default:
            ILOG_ERROR("SD unknown error");
            lv_snprintf(buf, sizeof(buf), _("SD unknown error"));
            break;
        }
        Themes::recolorButton(objects.home_sd_card_button, false);
        Themes::recolorText(objects.home_sd_card_label, false);
        // allow backup/restore only if there is an SD card detected
        lv_obj_add_state(objects.basic_settings_backup_restore_button, LV_STATE_DISABLED);
    } else {
#if defined(SENSECAP_INDICATOR)
        // backup/restore writes locally, which the bridged SD does not support yet
        lv_obj_add_state(objects.basic_settings_backup_restore_button, LV_STATE_DISABLED);
#else
        // enable backup/restore
        lv_obj_clear_state(objects.basic_settings_backup_restore_button, LV_STATE_DISABLED);
#endif
    }
    lv_label_set_text(objects.home_sd_card_label, buf);
#else
    lv_obj_add_flag(objects.home_sd_card_button, LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_flag(objects.home_sd_card_label, LV_OBJ_FLAG_HIDDEN);
#if defined(ARCH_PORTDUINO)
    cardDetected = true; // use PortduinoFS instead
    sdCard = new SDCard;
#endif
#endif
    if (!sdCard)
        sdCard = new NoSdCard;
    return cardDetected;
}

/**
 * Poll the card statistics until the co-processor has finished computing
 * them. Only the numbers are re-read: recreating the card object would
 * reset its updated flag and make the next loadMap() rescan the styles.
 */
void TFTView_320x240::armSDCardStatsPoll(void)
{
    static bool pollPending = false;
    if (pollPending)
        return;
    // a scan of a large card takes a while, but not forever: give up rather
    // than block the UI thread with a link round trip every 10s for good
    if (++sdStatsPolls > 30) {
        ILOG_WARN("SD card statistics never became available");
        return;
    }
    lv_timer_t *poll = lv_timer_create(
        [](lv_timer_t *) {
            pollPending = false;
            TFTView_320x240::instance()->refreshSDCardStats();
        },
        10 * 1000, NULL);
    if (!poll)
        return; // out of timers, the label just keeps its placeholder
    pollPending = true;
    lv_timer_set_repeat_count(poll, 1);
}

void TFTView_320x240::refreshSDCardStats(void)
{
#if defined(HAS_SDCARD) || defined(SENSECAP_INDICATOR)
    if (!sdCard || !cardDetected)
        return;
    switch (sdCard->refreshStats()) {
    case ISdCard::eStatsPending:
        armSDCardStatsPoll();
        return;
    case ISdCard::eStatsUnavailable:
        // the card is gone or the link is down: re-detect, which paints the
        // proper error state instead of stale numbers
        updateSDCard();
        return;
    case ISdCard::eStatsValid:
        break;
    }
    char buf[64];
    formatSDCardLabel(buf, sizeof(buf));
    lv_label_set_text(objects.home_sd_card_label, buf);
#endif
}

#if defined(HAS_SDCARD) || defined(SENSECAP_INDICATOR)
// caller guarantees a detected card; used/free are only printed once the
// card knows them (a co-processor computes them in the background)
void TFTView_320x240::formatSDCardLabel(char *buf, size_t len)
{
    ISdCard::CardType cardType = sdCard->cardType();
    ISdCard::FatType fatType = sdCard->fatType();
    uint32_t usedSpace = sdCard->usedBytes() / (1024 * 1024);
    uint32_t totalSpace = sdCard->cardSize() / (1024 * 1024);
    uint32_t totalSpaceGB = (sdCard->cardSize() + 500000000ULL) / (1000ULL * 1000ULL * 1000ULL);
    const char *cardTypeStr = cardType == ISdCard::eMMC    ? "MMC"
                              : cardType == ISdCard::eSD   ? "SDSC"
                              : cardType == ISdCard::eSDHC ? "SDHC"
                              : cardType == ISdCard::eSDXC ? "SDXC"
                                                           : "UNKN";
    const char *fatTypeStr = fatType == ISdCard::eExFat   ? "exFAT"
                             : fatType == ISdCard::eFat32 ? "FAT32"
                             : fatType == ISdCard::eFat16 ? "FAT16"
                                                          : "???";
    if (sdCard->statsValid()) {
        // snprintf, not lv_snprintf: the LVGL one has no %f unless LVGL is
        // built with float support, and prints the conversion verbatim
        snprintf(buf, len, _("%s: %d GB (%s)\nUsed: %0.2f GB (%d%%)"), cardTypeStr, totalSpaceGB, fatTypeStr,
                 float(sdCard->usedBytes()) / 1024.0f / 1024.0f / 1024.0f,
                 totalSpace ? ((usedSpace * 100) + totalSpace / 2) / totalSpace : 0);
    } else {
        lv_snprintf(buf, len, "%s: %d GB (%s)\n%s", cardTypeStr, totalSpaceGB, fatTypeStr, _("Used: ..."));
    }
}
#endif

void TFTView_320x240::formatSDCard(void)
{
    if (sdCard) {
        delete sdCard;
        sdCard = nullptr;
    }
#if defined(SENSECAP_INDICATOR)
    sdCard = new RemoteSdCard;
#elif defined(HAS_SD_MMC)
    sdCard = new SDCard;
#elif defined(HAS_SDCARD)
    sdCard = new SdFsCard;
#endif
#if defined(HAS_SDCARD) || defined(SENSECAP_INDICATOR)
    ILOG_DEBUG("formatting SD card");
    if (sdCard->format()) {
        updateSDCard();
    } else {
        lv_label_set_text(objects.home_sd_card_label, "SD format failed");
    }
#endif
    if (!sdCard)
        sdCard = new NoSdCard;
}

/**
 * Release the card so it can be pulled without corrupting it. A tap on the
 * button mounts whatever is in the slot again.
 */
void TFTView_320x240::ejectSDCard(void)
{
#if defined(HAS_SDCARD) || defined(SENSECAP_INDICATOR)
    if (!sdCard || !sdCard->eject())
        return;
    ILOG_DEBUG("SD card ejected");
    cardDetected = false;
    formatSD = false;
    sdStatsPolls = 0;
    delete sdCard;
    sdCard = new NoSdCard;
    lv_label_set_text(objects.home_sd_card_label, _("SD ejected"));
    Themes::recolorButton(objects.home_sd_card_button, false);
    Themes::recolorText(objects.home_sd_card_label, false);
    lv_obj_add_state(objects.basic_settings_backup_restore_button, LV_STATE_DISABLED);
#endif
}

void TFTView_320x240::updateFreeMem(void)
{
    // only update if HomePanel is active (since this is some critical code that did crash sporadically)
    if (activePanel == objects.home_panel && (unsigned long)objects.home_memory_button->user_data) {
        char buf[64];
        uint32_t freeHeap = 0;
        uint32_t freeHeap_pct = 0;

        lv_mem_monitor_t mon;
        lv_mem_monitor(&mon);

#ifdef ARDUINO_ARCH_ESP32
        freeHeap = ESP.getFreeHeap();
        freeHeap_pct = 100 * freeHeap / ESP.getHeapSize();
        sprintf(buf, _("Heap: %d (%d%%)\nLVGL: %d (%d%%)"), freeHeap, freeHeap_pct, mon.free_size, 100 - mon.used_pct);
#elif defined(ARCH_PORTDUINO)
        static uint32_t totalMem = LinuxHelper::getTotalMem();
        if (totalMem != 0) {
            freeHeap = LinuxHelper::getAvailableMem();
            freeHeap_pct = 100 * freeHeap / totalMem;
        }
        sprintf(buf, _("Heap: %d (%d%%)\nLVGL: %d (%d%%)"), freeHeap, freeHeap_pct, mon.free_size / 1024, 100 - mon.used_pct);
#else
        buf[0] = '\0';
#endif
        lv_label_set_text(objects.home_memory_label, buf);
    }
}

void TFTView_320x240::task_handler(void)
{
    tdeck_tft_where = "mui";
    MeshtasticView::task_handler();

    if (screensInitialised) {
        // exactly ONE map may pump its redraws at a time (MapPanel::redraw() keeps
        // function-local statics), so gate each on its screen actually being visible
        // ⚠️ PRIME SUSPECTS. Both of these load map tiles from the SD card - which is on the
        // very SPI bus this task is holding the lock for - so a card that stalls stalls
        // everything behind it.
        if (map && activePanel == objects.map_panel && lv_screen_active() == objects.main_screen) {
            tdeck_tft_where = "map-tiles";
            map->task_handler();
        }
        if (userMap && maps_screen && lv_screen_active() == maps_screen) {
            tdeck_tft_where = "usermap-tiles";
            userMap->task_handler();
        }

        if (curtime - lastrun1 >= 1) { // call every 1s
            if (map) {
                updateLocationMap(THIS->map->getObjectsOnMap());
            }

            lastrun1 = curtime;
            actTime++;
            tdeck_tft_where = "1s-tick";

            // ⭐ TIME EVERY STEP IN HERE AND NAME THE SLOW ONE.
            //
            // 15 of the 16 stored freeze records say "in=1s-tick": the tft task burning 5-15s
            // inside this block while holding spiLock, which is what stops the screen, the SD
            // card and the radio all at once. The breadcrumb got us to the block and cannot get
            // us any further, because one label covers a dozen calls.
            //
            // Waiting for another full freeze to narrow it costs Jake a reboot each time. This
            // times each call instead, so a 400ms hiccup is reported the same as a 15s hang and
            // the cause is named without anything having to break. Two millis() calls and a
            // compare per step, once a second - nothing on the hot path.
            uint32_t stepT0 = millis();
#define TFT_STEP(name, call)                                                                                               do {                                                                                                                       tdeck_tft_where = name;                                                                                                call;                                                                                                                  const uint32_t took = millis() - stepT0;                                                                               if (took > 300)                                                                                                            ILOG_WARN("SLOWSTEP %s took %lums", name, (unsigned long)took);                                                    stepT0 = millis();                                                                                                 } while (0)

            TFT_STEP("1s-time", updateTime());

            if (curtime - lastrun5 >= 5) { // call every 5s
                lastrun5 = curtime;
                TFT_STEP("5s-retract", retractService()); // keep asking for unshared pins to be dropped
                if (scans > 0 && activePanel == objects.signal_scanner_panel) {
                    scanSignal(scans);
                    scans--;
                }
                if (startTime) {
                    if (curtime - startTime > 30) {
                        lv_label_set_text(objects.trace_route_start_label, _("Start"));
                        lv_obj_set_style_outline_color(
                            objects.trace_route_start_button, colorMesh,
                            ((lv_style_selector_t)LV_PART_MAIN | (lv_style_selector_t)LV_STATE_DEFAULT));
                        removeSpinner();
                    } else {
                        char buf[16];
                        sprintf(buf, "%ds", ((35 - (curtime - startTime)) / 5) * 5);
                        lv_label_set_text(objects.trace_route_start_label, buf);
                    }
                }
            }
            if (curtime - lastrun10 >= 10) { // call every 10s
                lastrun10 = curtime;
                TFT_STEP("10s-mem", updateFreeMem());

                // ⛔ DO NOT SEND FROM THE UI TASK. THIS IS THE FREEZE.
                //
                // Every one of the four newest stall records names this call:
                //     restart=FROZE (task) stalled_for=15s spilock=[tft 14s loop=B ui=B in=10s-connstatus]
                //
                // requestDeviceConnectionStatus -> sendAdminMessage -> send -> PacketClient::send
                // -> SharedQueue::clientSend -> PacketQueue::push, which takes a std::mutex with
                // a plain lock_guard. Blocking. And the "tft" task is holding spiLock the whole
                // time it runs, so when that mutex is contended the screen, the SD card and the
                // radio all stop together for as long as it takes - 6 to 14 seconds in the stored
                // records, which is past the watchdog. Jake sees the boot logo and calls it a
                // reboot; it is a freeze being put out of its misery.
                //
                // Nothing about a ten-second status poll needs to happen on the UI task. Flag it
                // and let the main loop send it, exactly as every other deferred service on this
                // device does. If the mutex is contended there, the loop waits - and the loop is
                // not holding spiLock, so nothing else stops.
                if ((db.config.network.wifi_enabled || db.module_config.mqtt.enabled) && !displaydriver->isPowersaving()) {
                    tdeck_connstatus_due = true;
                }
            }
            if (curtime - lastrun60 >= 60) { // call every 60s
                lastrun60 = curtime;
                TFT_STEP("60s-lastheard", updateAllLastHeard());

                if (detectorRunning) {
                    TFT_STEP("60s-ping", controller->sendPing());
                }

                // if we didn't hear any node for 1h assume we have no signal
                if (curtime - lastHeard > secs_until_offline) {
                    lv_obj_set_style_bg_image_src(objects.home_signal_button, &img_home_no_signal_image,
                                                  ((lv_style_selector_t)LV_PART_MAIN | (lv_style_selector_t)LV_STATE_DEFAULT));
                    lv_label_set_text(objects.home_signal_label, _("no signal"));
                    lv_label_set_text(objects.home_signal_pct_label, "");
                }
            }
        }
#undef TFT_STEP

        // Outside the 1s block, so it cannot borrow stepT0 - times itself.
        if (processingFilter || nodesChanged) {
            tdeck_tft_where = "node-filter";
            const uint32_t nfT0 = millis();
            updateNodesFiltered(nodesChanged);
            const uint32_t nfTook = millis() - nfT0;
            if (nfTook > 300)
                ILOG_WARN("SLOWSTEP node-filter took %lums", (unsigned long)nfTook);
        }
    }
}

// === lvgl C style callbacks ===

extern "C" {

void action_on_boot_screen_displayed(lv_event_t *e)
{
    ILOG_DEBUG("action_on_boot_screen_displayed()");
}
}

#endif
