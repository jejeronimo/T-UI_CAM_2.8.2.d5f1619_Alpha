// -----------------------------------------------------------------------------
// T-Deck launcher: camera bridge (firmware side)
//
// Same idea as TDeckGpsBridge.cpp / TDeckGpsControl.cpp, but for a companion
// ESP32-S3 + OV3660 camera board wired to the GPS Grove connector (GPIO43/44).
//
// WHY THIS EXISTS: the T-Deck Plus has no free GPIOs for a camera — every pin
// is already claimed by the screen, keyboard, trackball, SD, LoRa or the
// onboard GPS. The only way to add a camera without cutting traces is to
// TIME-SHARE the GPS's UART (Serial1, GPIO43/44) between the GPS driver and
// the camera link, only while the Photo app is actually open.
//
// THREADING (2026-08-09, v11): claim/release only set a pending flag and wait
// for tdeck_camera_service() — called once per main loop() iteration, the
// SAME cooperative thread the GPS OSThread's runOnce() is scheduled from —
// to actually perform gps->disable()/enable() + the Serial1 handoff. Calling
// gps->disable()/enable() directly from the LVGL task (v9/v10) caused
// intermittent T-Deck reboots (Guru Meditation, LoadProhibited) when
// reopening the Photo app, closed by following the exact pattern
// TDeckGpsControl.cpp already uses for the same class of problem. Requires
// tdeck_camera_service(); to be called once per loop() in main.cpp, right
// next to tdeck_gps_control_service() — already wired up as of this version.
//
// CAPTURE RESOLUTION (2026-08-18, v14): now 3 tiers instead of 2, since the
// camera board switched from an OV5640 (5MP native) to an OV3660 (3MP
// native) — see esp32s3_ov3660_uart_camera.ino. tdeck_camera_set_resolution()/
// get_resolution() now take/return a plain int tier (0..3; 0 = QVGA 320x240 added 2026-11-20), not a bool.
// What each tier actually captures at is entirely up to the camera board's
// firmware (this bridge only ever sends a tier number over the wire) — as of
// this version: 3 = QXGA 2048x1536, 2 = UXGA 1600x1200, 1 = XGA 1024x768.
//
// CAMERA INTRODUVABLE INTERMITTENT AU LANCEMENT (2026-08-18): camera.begin()
// (tdeck_camera_claim_uart() ci-dessous) ne verifie QUE le succes local du
// handoff UART (tdeck_camera_service() a bien tourne dans les
// SERVICE_WAIT_TIMEOUT_MS impartis) — il ne verifie PAS que la carte camera a
// repondu a quoi que ce soit. Le message affiche par l'appli ("camera
// introuvable") est donc trompeur : la cause la plus probable n'est pas un
// probleme materiel, mais une boucle main loop() occasionnellement plus
// longue que 500ms au moment precis ou l'appli s'ouvre (rendu LVGL, trafic
// mesh...), qui fait rater la fenetre d'attente. Corrige cote appli
// (main.lua reessaie camera.begin() jusqu'a 3 fois) plutot qu'en
// rallongeant ce timeout ici, pour ne pas toucher a la logique de threading
// GPS deja validee sur le materiel.
//
// PROTOCOL (T-Deck <-> camera board, 921600 baud, 8N1):
//   T-Deck -> camera, 1 byte command:
//     0x01  request a preview frame (raw RGB565, PREVIEW_W x PREVIEW_H)
//     0x02  request a full HD capture (JPEG)
//     0x03  sleep now (fire-and-forget, no reply)
//     0x04  horizontal mirror ON  (fire-and-forget, no reply) — applied at the
//           sensor (set_hmirror), so it affects BOTH the preview and the HD
//           capture, not just what's drawn on the T-Deck screen.
//     0x05  horizontal mirror OFF (fire-and-forget, no reply)
//     0x06  light ON  (fire-and-forget, no reply) — the camera board's own
//           white flash LED. MUST be immediately followed by 3 fixed
//           confirmation bytes (LIGHT_ON_MAGIC1/2/3 below) — see LAMP SAFETY
//           note further down. Without them, the camera board ignores it.
//     0x07  light OFF (fire-and-forget, no reply, no confirmation needed)
//     0x08  request the autofocus status (1-byte reply) — always 0xFF on the
//           current (OV3660, no AF coprocessor) camera board.
//     0x09  HD capture resolution = tier 3 (fire-and-forget)
//     0x0A  HD capture resolution = tier 2 (fire-and-forget)
//     0x0B  HD capture resolution = tier 1 (fire-and-forget)
//     0x15  capture resolution = tier 0, QVGA 320x240 (fire-and-forget)
//   camera -> T-Deck, one reply frame (only for 0x01/0x02/0x08):
//     [0xAA 0x55]                  2-byte sync marker (helps resync on noise)
//     [status]                     1 byte: 0x00 = OK, 0xFF = error
//     [len]                        4 bytes little-endian payload length
//     [payload]                    `len` bytes (raw RGB565, JPEG, or 1 AF byte)
//     [checksum]                   1 byte, XOR of every payload byte
//
// GPS restore values (T-Deck Plus, MIA-M10Q): 38400 baud, 8N1 — matches the
// value used by Meshtastic's own GPS driver. GPS_TX_PIN/GPS_RX_PIN below MUST
// match your variant.h — double-check before building; the T-Deck pin table
// has GPS TX=43 (ESP32 side), GPS RX=44.
//
// BAUD RATE (2026-08-08): briefly tried at 2,000,000 baud to shrink preview
// transmission time. Reverted to the proven-reliable 921600 (unreliable on
// jumper-wire/breadboard wiring at the higher rate).
//
// BAUD RATE DOUBLED, THEN REVERTED, THEN DOUBLED AGAIN (2026-08-19 v20 -> v21, 2026-08-20 v5):
// v20 tried 921600 -> 1843200 to speed up preview refresh; on real hardware this had NO
// measurable effect on preview smoothness (a preview frame is only 38408 bytes — wire time
// was never the bottleneck there, see the per-frame timing diagnostics in the camera board's
// handlePreviewRequest()), so v21 reverted to avoid the wiring-stability risk for no benefit.
//
// v5 goes back to 1843200 for a DIFFERENT reason: HD capture transfers, not preview. Measured
// on real hardware: a landscape capture is ~142800 bytes, a portrait one ~94000 — at 921600
// baud that's ~1.55s / ~1.0s of pure wire time, a big chunk of the ~2s / ~5s the user measured
// end-to-end for each. Doubling the baud roughly halves that specific cost. Same value v20
// already ran on this exact hardware without any reported instability — only its usefulness
// was in question before, not its reliability.
//
// TIMEOUTS: a preview frame is 38408 bytes on the wire. At 1843200 baud / 8N1 (10 bits/byte)
// that takes ~209ms to transmit (was ~417ms at 921600). PREVIEW_TIMEOUT_MS gives real margin
// over that either way, and drainStaleBytes() sweeps the RX buffer over a few short passes
// before every command, so a byte still in flight from an abandoned previous frame can never
// bleed into the next reply.
//
// CAPTURE_MAX_BYTES / CAPTURE_TIMEOUT_MS: sized for the largest tier's JPEGs.
// 900KB cap, 15000ms budget (900KB alone takes ~9.8s to transmit at 921600
// baud). Capture is only ever triggered from a deliberate shutter tap, so
// this generous budget costs nothing in perceived responsiveness elsewhere.
//
// CAPTURE DIAGNOSTIC LOGGING (2026-08-08, v9): every failure path in
// tdeck_camera_capture_to_sd() prints exactly where it died (frame reception,
// SDFs.open(), or the write itself).
//
// PREVIEW IS NON-BLOCKING (2026-08-19, v18): tdeck_camera_get_preview() no longer blocks
// for the ~417ms a preview frame takes to arrive at 921600 baud — that used to stall the
// WHOLE firmware (single cooperative loop(), no separate LVGL task), touch input included,
// which is what made icons feel like they needed a long hold to register. See the long
// comment right above that function for the full explanation. Capture and AF-status still
// block synchronously (readReplyFrame) — both are rare, deliberate one-shot actions, not
// worth the same rework.
//
// IMPORTANT: this baud rate MUST match LINK_BAUD in the camera board's own
// .ino sketch (esp32s3_ov3660_uart_camera.ino) exactly, or the link won't
// sync at all.
//
// LAMP SAFETY (2026-08-19): the white flash LED was occasionally turning on
// by itself, with nothing on the T-Deck side asking for it. Most likely
// cause: a single stray byte on this shared/noisy UART (electrical noise, or
// leftover bytes around the GPS<->camera handoff) landing on 0x06 by chance
// — before this version that alone was enough to trigger CAM_CMD_LIGHT_ON,
// no further check. Fixed by requiring 3 fixed confirmation bytes
// (LIGHT_ON_MAGIC1/2/3 below) immediately after 0x06; the camera board
// discards the command if they don't arrive within LIGHT_CONFIRM_TIMEOUT_MS
// or don't match exactly (esp32s3_ov3660_uart_camera.ino,
// readLightOnConfirm()). CAM_CMD_LIGHT_OFF deliberately stays a single,
// unconfirmed byte: a false OFF from noise is harmless (worst case a
// deliberate light-up gets missed, never the reverse), so it wasn't worth
// hardening that direction too.
// -----------------------------------------------------------------------------
#include <Arduino.h>
// SdFat via SDFs, comme le reste de T-UI (galerie, Lua). Surtout pas <SD.h> (FATFS d'Arduino) en parallele :
// deux pilotes FAT sur la meme carte, chacun avec son cache de la table FAT, finissent par l'abimer.
#include "graphics/common/SdCard.h"

#if !MESHTASTIC_EXCLUDE_GPS
#include "gps/GPS.h"
#endif

// ---- pins / constants — verify against variants/esp32s3/t-deck-plus/variant.h ----
#ifndef GPS_TX_PIN
#define GPS_TX_PIN 43 // ESP32 Serial1 TX -> GPS RX / camera board RX
#endif
#ifndef GPS_RX_PIN
#define GPS_RX_PIN 44 // ESP32 Serial1 RX <- GPS TX / camera board TX
#endif

#define GPS_RESTORE_BAUD 38400    // MIA-M10Q default, per TDeckGpsControl.cpp
// v5: 1843200 — see the BAUD RATE DOUBLED... note above. MUST match LINK_BAUD in the camera
// board's .ino exactly.
#define CAMERA_LINK_BAUD 1843200

#define CAM_CMD_PREVIEW     0x01
#define CAM_CMD_CAPTURE     0x02
#define CAM_CMD_SLEEP       0x03 // fire-and-forget: no reply frame follows this one
#define CAM_CMD_MIRROR_ON   0x04 // fire-and-forget
#define CAM_CMD_MIRROR_OFF  0x05 // fire-and-forget
#define CAM_CMD_LIGHT_ON    0x06 // fire-and-forget
#define CAM_CMD_LIGHT_OFF   0x07 // fire-and-forget
#define CAM_CMD_AF_STATUS   0x08 // 1-byte reply
#define CAM_CMD_RES_TIER3   0x09 // fire-and-forget
#define CAM_CMD_RES_TIER2   0x0A // fire-and-forget
#define CAM_CMD_RES_TIER1   0x0B // fire-and-forget
#define CAM_CMD_RES_TIER0   0x15 // fire-and-forget — QVGA 320x240 (photo legere pour LoRa)

// Octet de commande pour un palier de resolution 0..3.
static inline uint8_t camResCmd(int tier)
{
    return (uint8_t)(tier == 3 ? CAM_CMD_RES_TIER3 : tier == 2 ? CAM_CMD_RES_TIER2 : tier == 1 ? CAM_CMD_RES_TIER1 : CAM_CMD_RES_TIER0);
}
#define CAM_CMD_ORIENT_LANDSCAPE 0x0C // fire-and-forget — v20
#define CAM_CMD_ORIENT_PORTRAIT  0x0D // fire-and-forget — v20
#define CAM_CMD_ZOOM_BASE        0x0E // fire-and-forget — 0x0E..0x12 = digital zoom step 0..4 (2026-10-30)
#define CAM_CMD_WAKE_PAD         0x00 // ignored by the camera board; wakes it from light sleep (2026-10-30)
#define CAM_ZOOM_STEPS           5
// 2026-10-30 : the live preview travels as a small JPEG (~5 KB) instead of 38 KB of raw RGB565, and is
// decoded here (TJpgDec, see tdeck_gallery_decode_jpeg_mem in GalleryBridge.cpp). Set to 0 to go back to the raw
// RGB565 preview (the camera board still answers CAM_CMD_PREVIEW).
#define PREVIEW_USE_JPEG 1
#define CAM_CMD_PREVIEW_JPEG     0x13
#define PREVIEW_JPEG_MAX         24000

// 2026-10-30 : T-Torch (torche). Trame de 6 octets, voir la section TORCH plus bas et le .ino.
#define CAM_CMD_TORCH            0x14
#define TORCH_MAGIC              0xB7
#define TORCH_CHK_XOR            0x5A
#define TORCH_AWAKE_WINDOW_MS    150  // en dessous, la carte (torche eteinte) n'a pas encore pu s'endormir

// Confirmation bytes that MUST immediately follow CAM_CMD_LIGHT_ON on the
// wire — see LAMP SAFETY note above. MUST match LIGHT_ON_MAGIC1/2/3 in the
// camera board's .ino exactly.
#define LIGHT_ON_MAGIC1 0x9E
#define LIGHT_ON_MAGIC2 0x35
#define LIGHT_ON_MAGIC3 0x7C

#define PREVIEW_W 160
#define PREVIEW_H 120
#define PREVIEW_BYTES (PREVIEW_W * PREVIEW_H * 2) // RGB565

// Sized for the largest resolution tier's JPEGs — see file header.
#define CAPTURE_MAX_BYTES (900 * 1024)

#define PREVIEW_TIMEOUT_MS 700
#define CAPTURE_TIMEOUT_MS 15000
#define AF_STATUS_TIMEOUT_MS 300

// How long claim/release are willing to wait (LVGL task, polling) for
// tdeck_camera_service() (main loop task) to actually perform the handoff.
#define SERVICE_WAIT_TIMEOUT_MS 500
#define SERVICE_POLL_MS 2

// v18 RESPONSIVENESS: the UART's own hardware RX ring buffer, sized generously so the
// non-blocking preview state machine below (see tdeck_camera_get_preview()) can safely be
// drained only once per ~33ms Lua tick instead of continuously — see the long comment at
// that function for the full story. At 921600 baud / 8N1 the link delivers ~92 bytes/ms, so
// 33ms of Lua-tick jitter is ~3KB; this still leaves comfortable slack against occasional
// slower loop() iterations (mesh/GPS work) without overflowing and silently dropping bytes.
// Trivial cost on an ESP32-S3 (~320KB internal RAM), and only
// allocated while the camera link actually owns the port (see tdeck_camera_service()'s claim
// branch below) — the GPS gets its ordinary default-sized buffer back on release, it doesn't
// need this.
#define PREVIEW_RX_BUFFER_BYTES 16384

static bool s_uartIsOurs = false; // true while the camera link owns Serial1
static uint8_t *s_previewBuf = nullptr; // PSRAM-backed scratch for one preview frame
static uint8_t *s_pvJpeg = nullptr;     // PSRAM: the compressed preview frame as received (PREVIEW_USE_JPEG)
extern "C" bool tdeck_gallery_decode_jpeg_mem(const uint8_t *buf, uint32_t len, uint16_t *out, int w, int h);
extern "C" bool tdeck_gallery_make_icon_from_frame(const char *path, const uint16_t *rgb, int w, int h, int cropX, int cropW);
static bool s_pvHaveFrame = false; // s_previewBuf holds a complete, decoded viewfinder frame
static uint8_t *s_captureBuf = nullptr; // PSRAM-backed scratch for one JPEG capture
static uint32_t s_lastCaptureLen = 0;
// 2026-08-21 (v6 bug fix): this shadow flag and the CAM_CMD_MIRROR_ON/OFF re-assert that used
// to run on every tdeck_camera_claim_uart() (i.e. every camera.begin(), i.e. every time the
// Photo app opens) were found to be the actual cause of the preview "going back to upside
// down" after every app restart, even once the camera board's own hmirror/vflip registers
// were set correctly (this session's "solution 1" sensor-register 180 fix). Sequence: the
// mirror UI was removed from the Photo app back in v16, so nothing has called
// tdeck_camera_set_mirror() since — s_mirrorOn has sat at its default (false) forever. But the
// claim-time re-assert below kept firing regardless, unconditionally sending
// CAM_CMD_MIRROR_OFF to the camera board on every claim — which forces hmirror back to OFF on
// the sensor, silently overwriting whatever the camera board's own compiled default (or a
// live 'h' debug-key toggle) had just set it to. A debug-key fix would therefore only last
// until the NEXT time the Photo app was reopened. Since hmirror is now dedicated entirely to
// the fixed 180 correction (not a real user-facing feature — see the .ino's mirrorOn note),
// the claim-time re-assert has been removed outright: the camera board now owns hmirror
// exclusively via its own mirrorOn default. s_mirrorOn / tdeck_camera_set_mirror() /
// camera.mirror() are left in place (harmless, unused) only in case a real mirror-preview
// feature is ever added back — see the removed Serial1.write() below for what NOT to restore
// without re-solving this exact collision.
static bool s_mirrorOn = false; // shadow of the camera board's own mirror state
static bool s_lightOn = false;  // shadow of the camera board's own light state
static int s_resTier = 3;       // shadow of the camera board's own resolution tier (1, 2 or 3)
// v20: shadow of the camera board's HD capture orientation flag. v22: back in active use —
// the Photo app's landscape/portrait icon calls camera.orientation() again, but the camera
// board now interprets it as a PORTRAIT CROP (3:4, no rotation) rather than a 90-degree
// rotation — see processJpegCapture() in the .ino and the v22 header note in
// apps/photo/main.lua. The wire protocol (CAM_CMD_ORIENT_LANDSCAPE/PORTRAIT) is unchanged.
static bool s_orientationPortrait = false;
static int s_zoomIdx = 0; // 2026-10-30: digital zoom step 0..4 (1.0, 1.5, 2.0, 3.0, 4.0), shadow of the camera board's

// ---- v18: non-blocking preview fetch state machine — see tdeck_camera_get_preview() ----
enum PreviewFetchState : uint8_t { PV_IDLE, PV_SYNC, PV_STATUS, PV_LEN, PV_PAYLOAD, PV_CHECKSUM };
static PreviewFetchState s_pvState = PV_IDLE;
static uint32_t s_pvStart = 0;
static uint8_t s_pvSync0 = 0, s_pvSync1 = 0;
static uint8_t s_pvLenBytes[4];
static int s_pvLenGot = 0;
static uint32_t s_pvPayloadGot = 0;
static uint8_t s_pvChecksumCalc = 0;
static uint32_t s_pvExpect = 0;    // payload length announced by the frame header
static bool s_pvDirty = true;      // RX may hold stale bytes -> drain before the next request

// Called on every claim/release so a fetch that was mid-flight when the app closed (or the
// link was handed back to the GPS) can never bleed into the next session's UART stream.
static void resetPreviewFetch()
{
    s_pvState = PV_IDLE;
    s_pvDirty = true;
    s_pvHaveFrame = false;
}

// ---- LVGL task <-> main loop task handoff (see THREADING note above) --------
static volatile bool s_pendingClaim = false;
static volatile bool s_pendingRelease = false;
static volatile bool s_claimDone = false;
static volatile bool s_releaseDone = false;

// Called once per main loop() iteration — the SAME cooperative thread the GPS
// OSThread's runOnce() is scheduled from. This is the only place in this file
// allowed to touch gps->disable()/enable(); everything else only sets a
// pending flag from the LVGL task and waits for this to catch up.
extern "C" void tdeck_camera_service(void)
{
    if (s_pendingClaim) {
        s_pendingClaim = false;

#if !MESHTASTIC_EXCLUDE_GPS
        if (gps)
            gps->disable(); // safe here: same thread as GPS::runOnce(), so no in-flight call can be racing us
#endif
        Serial1.end(); // releases the UART peripheral + GPIO43/44 (Arduino HardwareSerial)
        delay(20);     // let the UART driver actually tear down before reopening
        // v18: must be set BEFORE begin() — see PREVIEW_RX_BUFFER_BYTES comment above.
        Serial1.setRxBufferSize(PREVIEW_RX_BUFFER_BYTES);
        Serial1.begin(CAMERA_LINK_BAUD, SERIAL_8N1, GPS_RX_PIN, GPS_TX_PIN);

        s_claimDone = true;
    }

    if (s_pendingRelease) {
        s_pendingRelease = false;

        Serial1.end();
        delay(20);
#if !MESHTASTIC_EXCLUDE_GPS
        Serial1.begin(GPS_RESTORE_BAUD, SERIAL_8N1, GPS_RX_PIN, GPS_TX_PIN);
        if (gps)
            gps->enable(); // resumes scheduling / search, same call TDeckGpsControl.cpp uses
#endif

        s_releaseDone = true;
    }
}

// ---- taking the port away from the GPS driver, and giving it back -----------

extern "C" bool tdeck_camera_claim_uart(void)
{
    if (s_uartIsOurs)
        return false;

    s_claimDone = false;
    s_pendingClaim = true;

    uint32_t start = millis();
    while (!s_claimDone && millis() - start < SERVICE_WAIT_TIMEOUT_MS)
        delay(SERVICE_POLL_MS);

    if (!s_claimDone) {
        Serial.println("[camera] ATTENTION : tdeck_camera_service() n'a jamais confirme la prise du port UART. "
                        "Verifier qu'il est bien appele une fois par tour de boucle principale (voir THREADING dans le fichier). "
                        "Occasionnel et sans gravite : main.lua reessaie automatiquement.");
        s_pendingClaim = false;
        return false;
    }

    if (!s_previewBuf)
        s_previewBuf = (uint8_t *)heap_caps_malloc(PREVIEW_BYTES, MALLOC_CAP_SPIRAM);
    if (!s_pvJpeg)
        s_pvJpeg = (uint8_t *)heap_caps_malloc(PREVIEW_JPEG_MAX, MALLOC_CAP_SPIRAM);
    if (!s_captureBuf)
        s_captureBuf = (uint8_t *)heap_caps_malloc(CAPTURE_MAX_BYTES, MALLOC_CAP_SPIRAM);

    if (!s_previewBuf || !s_captureBuf || !s_pvJpeg) {
        Serial.println("[camera] ATTENTION : echec allocation PSRAM pour les buffers preview/capture !");
    }

    s_uartIsOurs = true;
    resetPreviewFetch(); // v18: never resume mid-frame against a brand new UART session

    // Re-assert light/resolution state on every fresh claim — the camera board's own state
    // persists fine across our claim/release cycles (it doesn't reboot), but this keeps both
    // sides provably in sync even if that ever changes. Light defaults OFF on every claim:
    // never leave the torch lit by surprise just because it was on last time the app was open.
    //
    // 2026-08-21: mirror re-assert REMOVED here (used to be
    // Serial1.write(s_mirrorOn ? CAM_CMD_MIRROR_ON : CAM_CMD_MIRROR_OFF) right on this line) —
    // see the long comment above s_mirrorOn's declaration. This was unconditionally forcing
    // hmirror back to OFF on the sensor every time the Photo app opened, fighting the camera
    // board's own 180-correction default. hmirror is now the camera board's exclusively.
    s_lightOn = false;

    // 2026-10-30: the camera board sleeps (ESP32-S3 light sleep) between sessions and wakes on
    // the first edge of the RX line — the first byte(s) of that wake-up are lost. So: a short
    // run of 0x00 pad bytes (ignored by the camera board), then wait for it to be fully awake
    // BEFORE sending the real commands below.
    for (int i = 0; i < 12; i++)
        Serial1.write((uint8_t)CAM_CMD_WAKE_PAD);
    Serial1.flush();
    delay(35);

    Serial1.write((uint8_t)CAM_CMD_LIGHT_OFF);
    Serial1.write(camResCmd(s_resTier));
    Serial1.write((uint8_t)(s_orientationPortrait ? CAM_CMD_ORIENT_PORTRAIT : CAM_CMD_ORIENT_LANDSCAPE)); // v20
    // The Photo app always starts at 1.0x (it re-sends its own choice if different), so make
    // sure the camera board isn't still zoomed from the previous session.
    s_zoomIdx = 0;
    Serial1.write((uint8_t)CAM_CMD_ZOOM_BASE);
    Serial1.flush();

    return true;
}

extern "C" void tdeck_camera_release_uart(void)
{
    if (!s_uartIsOurs)
        return;

    resetPreviewFetch(); // v18: don't leave a half-received frame's state lying around

    // Make sure the torch can never stay lit after the app closes, then tell
    // the camera board to power its sensor down right now, instead of
    // waiting out its own IDLE_POWEROFF_MS idle timeout. Both fire-and-
    // forget: no reply frame follows either. This part still runs directly
    // on the LVGL task — it only talks to the camera board over the
    // ALREADY-CAMERA-OWNED port, never touches gps.
    if (s_lightOn) {
        Serial1.write((uint8_t)CAM_CMD_LIGHT_OFF);
        s_lightOn = false;
    }
    Serial1.write((uint8_t)CAM_CMD_SLEEP);
    Serial1.flush();

    s_releaseDone = false;
    s_pendingRelease = true;

    uint32_t start = millis();
    while (!s_releaseDone && millis() - start < SERVICE_WAIT_TIMEOUT_MS)
        delay(SERVICE_POLL_MS);

    if (!s_releaseDone) {
        Serial.println("[camera] ATTENTION : tdeck_camera_service() n'a jamais confirme la liberation du port UART.");
        s_pendingRelease = false;
    }

    s_uartIsOurs = false;

    // 2026-10-29: hand the ~1MB of PSRAM (preview 150KB + capture 900KB) back when the Photo app
    // closes. These were allocated on claim but never freed, so after using Photo the rest of
    // the device only had ~509KB free (359KB contiguous) — Gallery then failed to open any photo
    // ("Unreadable image: out of memory free 509KB / block 359KB"), since it needs a 600KB block.
    // claim_uart() already re-allocates both if they're null, so nothing else changes.
    if (s_previewBuf) {
        heap_caps_free(s_previewBuf);
        s_previewBuf = nullptr;
    }
    if (s_pvJpeg) {
        heap_caps_free(s_pvJpeg);
        s_pvJpeg = nullptr;
    }
    if (s_captureBuf) {
        heap_caps_free(s_captureBuf);
        s_captureBuf = nullptr;
    }
}

// ---- wire protocol ------------------------------------------------------------

// Sweeps anything currently sitting in the RX buffer, then does a few more
// short passes with a small pause in between. See file header for why this
// matters (bytes still in flight from an abandoned previous frame).
static void drainStaleBytes()
{
    for (int pass = 0; pass < 4; pass++) {
        while (Serial1.available())
            Serial1.read();
        delay(5);
    }
}

// Reads one reply frame into `dst` (capacity `dstCap`), budgeted at `timeoutMs`
// TOTAL for the whole frame. Returns the payload length on success, or a
// negative value on timeout/sync/checksum failure.
//
// Return codes (used for diagnostic logging by callers):
//   -1  sync marker (0xAA 0x55) never seen within the budget
//   -2  status byte never arrived
//   -3  camera board itself reported an error (status != 0x00)
//   -4  length field (4 bytes) never fully arrived
//   -5  length is 0 or bigger than the destination buffer
//   -6  payload didn't fully arrive within the budget
//   -7  checksum byte never arrived
//   -8  checksum mismatch (payload corrupted in transit)
static int32_t readReplyFrame(uint8_t *dst, uint32_t dstCap, uint32_t timeoutMs)
{
    uint32_t start = millis();
    Serial1.setTimeout(timeoutMs);

    auto remaining = [&]() -> uint32_t {
        uint32_t elapsed = millis() - start;
        return elapsed >= timeoutMs ? 0 : (timeoutMs - elapsed);
    };

    uint8_t sync0 = 0, sync1 = 0;
    while (millis() - start < timeoutMs) {
        if (Serial1.available()) {
            sync0 = sync1;
            sync1 = (uint8_t)Serial1.read();
            if (sync0 == 0xAA && sync1 == 0x55)
                break;
        }
    }
    if (!(sync0 == 0xAA && sync1 == 0x55))
        return -1;

    if (remaining() == 0)
        return -1;
    Serial1.setTimeout(remaining());
    uint8_t status = 0;
    if (Serial1.readBytes(&status, 1) != 1)
        return -2;
    if (status != 0x00)
        return -3;

    if (remaining() == 0)
        return -4;
    Serial1.setTimeout(remaining());
    uint8_t lenBytes[4];
    if (Serial1.readBytes(lenBytes, 4) != 4)
        return -4;
    uint32_t len = (uint32_t)lenBytes[0] | ((uint32_t)lenBytes[1] << 8) |
                   ((uint32_t)lenBytes[2] << 16) | ((uint32_t)lenBytes[3] << 24);

    if (len == 0 || len > dstCap)
        return -5;

    if (remaining() == 0)
        return -6;
    Serial1.setTimeout(remaining());
    uint32_t got = Serial1.readBytes(dst, len);
    if (got != len)
        return -6;

    if (remaining() == 0)
        return -7;
    Serial1.setTimeout(remaining());
    uint8_t checksum = 0;
    if (Serial1.readBytes(&checksum, 1) != 1)
        return -7;
    uint8_t calc = 0;
    for (uint32_t i = 0; i < len; i++)
        calc ^= dst[i];
    if (calc != checksum)
        return -8;

    return (int32_t)len;
}

// ---- public API used by TDeckLua.cpp ------------------------------------------

// v18 RESPONSIVENESS: used to be a straight blocking call — drainStaleBytes() (~20ms) then
// write the command then readReplyFrame(), which itself blocked (busy-spinning, not
// sleeping) until the full 38400-byte payload arrived or PREVIEW_TIMEOUT_MS ran out.
// Receiving that payload takes ~417ms on its own at 921600 baud (10 bits/byte -> ~92
// bytes/ms), REGARDLESS of code — that part is physics, not a bug. The bug was WHERE that
// wait happened: this firmware is single-threaded/cooperative (loop() drives
// lv_timer_handler() directly, LVGL doesn't get its own task), so every bit of that ~417ms
// stall — recurring on every preview refresh, i.e. most of every PREVIEW_INTERVAL cycle in
// apps/photo/main.lua — also stalled LVGL's touch polling. A tap landing inside that window
// was invisible until the block ended; holding a finger down bridged the gap, which is
// exactly the "have to hold for about a second" symptom that was reported.
//
// Fixed by turning this into a state machine that only ever drains bytes CURRENTLY sitting
// in the UART's hardware RX buffer and returns immediately either way — it never waits for
// more to arrive. main.lua's on_tick now calls this every ~33ms tick unconditionally; most
// calls just make incremental progress and return false (nothing new to show yet), and the
// call that happens to catch the final byte returns true with a freshly completed frame.
// Relies on PREVIEW_RX_BUFFER_BYTES (see above, set on every claim) being big enough that
// the hardware buffer can't overflow between two ~33ms-apart drains.
extern "C" bool tdeck_camera_get_preview(const uint8_t **outBuf, int *outW, int *outH)
{
    if (!s_uartIsOurs || !s_previewBuf)
        return false;
#if PREVIEW_USE_JPEG
    if (!s_pvJpeg)
        return false;
#endif

    if (s_pvState == PV_IDLE) {
        // Starting a fresh request. The RX buffer is only swept when the previous attempt did NOT
        // end cleanly (s_pvDirty) — after a complete frame it is known to be empty, so the ~20 ms
        // drainStaleBytes() no longer sits between two frames.
        if (s_pvDirty) {
            drainStaleBytes();
            s_pvDirty = false;
        }
#if PREVIEW_USE_JPEG
        Serial1.write((uint8_t)CAM_CMD_PREVIEW_JPEG);
#else
        Serial1.write((uint8_t)CAM_CMD_PREVIEW);
#endif
        s_pvState = PV_SYNC;
        s_pvStart = millis();
        s_pvSync0 = s_pvSync1 = 0;
        s_pvLenGot = 0;
        s_pvPayloadGot = 0;
        s_pvChecksumCalc = 0;
        return false; // just issued the request — nothing to show yet
    }

    if (millis() - s_pvStart > PREVIEW_TIMEOUT_MS) {
        // Abandoned: too slow, or the camera board never replied. Same failure behaviour as
        // before (this refresh is simply skipped) — just reached without ever blocking to
        // find out. The next call starts a fresh request from scratch.
        s_pvState = PV_IDLE;
        s_pvDirty = true;
        return false;
    }

    // Drain whatever's actually waiting right now — never wait for more.
    while (Serial1.available()) {
        uint8_t b = (uint8_t)Serial1.read();
        switch (s_pvState) {
        case PV_SYNC:
            s_pvSync0 = s_pvSync1;
            s_pvSync1 = b;
            if (s_pvSync0 == 0xAA && s_pvSync1 == 0x55)
                s_pvState = PV_STATUS;
            break;
        case PV_STATUS:
            if (b != 0x00) {
                s_pvState = PV_IDLE; // camera board itself reported an error — drop this frame
                s_pvDirty = true;
                return false;
            }
            s_pvLenGot = 0;
            s_pvState = PV_LEN;
            break;
        case PV_LEN:
            s_pvLenBytes[s_pvLenGot++] = b;
            if (s_pvLenGot == 4) {
                uint32_t len = (uint32_t)s_pvLenBytes[0] | ((uint32_t)s_pvLenBytes[1] << 8) |
                               ((uint32_t)s_pvLenBytes[2] << 16) | ((uint32_t)s_pvLenBytes[3] << 24);
#if PREVIEW_USE_JPEG
                if (len == 0 || len > PREVIEW_JPEG_MAX) {
#else
                if (len != PREVIEW_BYTES) {
#endif
                    // Out of sync (or an oversized frame) — drop it; the next request sweeps the RX buffer.
                    s_pvState = PV_IDLE;
                    s_pvDirty = true;
                    return false;
                }
                s_pvExpect = len;
                s_pvPayloadGot = 0;
                s_pvChecksumCalc = 0;
                s_pvState = PV_PAYLOAD;
            }
            break;
        case PV_PAYLOAD:
#if PREVIEW_USE_JPEG
            s_pvJpeg[s_pvPayloadGot++] = b;
#else
            s_previewBuf[s_pvPayloadGot++] = b;
#endif
            s_pvChecksumCalc ^= b;
            if (s_pvPayloadGot == s_pvExpect)
                s_pvState = PV_CHECKSUM;
            break;
        case PV_CHECKSUM: {
            uint8_t checksumByte = b;
            s_pvState = PV_IDLE;
            if (checksumByte != s_pvChecksumCalc) {
                s_pvDirty = true;
                return false; // corrupted in transit — drop it, the next tick tries again
            }
#if PREVIEW_USE_JPEG
            bool decoded = tdeck_gallery_decode_jpeg_mem(s_pvJpeg, s_pvExpect, (uint16_t *)s_previewBuf, PREVIEW_W, PREVIEW_H);
            if (!decoded)
                return false;
#endif
            s_pvHaveFrame = true;
            // Frame complete and the RX buffer is empty: ask for the NEXT frame right away, so the
            // camera board captures/encodes it while the app draws this one. (The Lua side blits
            // *outBuf immediately, before any later call can overwrite it.)
            if (!Serial1.available()) {
#if PREVIEW_USE_JPEG
                Serial1.write((uint8_t)CAM_CMD_PREVIEW_JPEG);
#else
                Serial1.write((uint8_t)CAM_CMD_PREVIEW);
#endif
                s_pvState = PV_SYNC;
                s_pvStart = millis();
                s_pvSync0 = s_pvSync1 = 0;
                s_pvLenGot = 0;
                s_pvPayloadGot = 0;
                s_pvChecksumCalc = 0;
            } else {
                s_pvDirty = true; // unexpected extra bytes: sweep before the next request
            }
            *outBuf = s_previewBuf;
            *outW = PREVIEW_W;
            *outH = PREVIEW_H;
            return true;
        }
        default:
            break;
        }
    }

    return false; // still waiting on more bytes — nothing new to show yet
}

extern "C" bool tdeck_camera_capture_to_sd(const char *fullPath)
{
    if (!s_uartIsOurs || !s_captureBuf) {
        Serial.println("[camera] capture: lien non actif ou buffer PSRAM absent");
        return false;
    }

    drainStaleBytes();

    Serial1.write((uint8_t)CAM_CMD_CAPTURE);

    int32_t n = readReplyFrame(s_captureBuf, CAPTURE_MAX_BYTES, CAPTURE_TIMEOUT_MS);
    if (n <= 0) {
        Serial.printf("[camera] capture: reception de la trame echouee (code %d)\n", (int)n);
        return false;
    }
    Serial.printf("[camera] capture: trame recue OK, %d octets. Ecriture sur %s...\n", (int)n, fullPath);

    FsFile f = SDFs.open(fullPath, O_WRONLY | O_CREAT | O_TRUNC);
    if (!f) {
        Serial.printf("[camera] capture: SDFs.open() a echoue pour '%s' (dossier manquant ? carte absente ? carte pleine ?)\n", fullPath);
        return false;
    }
    size_t written = f.write(s_captureBuf, (size_t)n);
    f.close();

    if (written != (size_t)n) {
        Serial.printf("[camera] capture: ecriture SD incomplete (%u/%d octets ecrits)\n", (unsigned)written, (int)n);
        s_lastCaptureLen = 0;
        return false;
    }

    Serial.printf("[camera] capture: OK, %u octets ecrits sur %s\n", (unsigned)written, fullPath);
    s_lastCaptureLen = (uint32_t)n;

    // 2026-10-30 : build the list thumbnail NOW from the last viewfinder frame (already in RAM), so the
    // new photo shows its icon in Gallery immediately instead of waiting ~15 s for a background decode.
    // Portrait mode saves a 3:4 centre crop of the 4:3 frame — use the same part of the frame.
    if (s_pvHaveFrame && s_previewBuf && (PREVIEW_USE_JPEG || s_pvState != PV_PAYLOAD)) {
        int cropW = s_orientationPortrait ? (PREVIEW_H * 3 / 4) : PREVIEW_W;
        int cropX = (PREVIEW_W - cropW) / 2;
        tdeck_gallery_make_icon_from_frame(fullPath, (const uint16_t *)s_previewBuf, PREVIEW_W, PREVIEW_H, cropX, cropW);
    }
    return true;
}

extern "C" uint32_t tdeck_camera_last_capture_len(void)
{
    return s_lastCaptureLen;
}

extern "C" bool tdeck_camera_is_active(void)
{
    return s_uartIsOurs;
}

extern "C" bool tdeck_camera_set_mirror(bool on)
{
    s_mirrorOn = on;
    if (s_uartIsOurs) {
        Serial1.write((uint8_t)(on ? CAM_CMD_MIRROR_ON : CAM_CMD_MIRROR_OFF));
        Serial1.flush();
    }
    return s_mirrorOn;
}

extern "C" bool tdeck_camera_get_mirror(void)
{
    return s_mirrorOn;
}

extern "C" bool tdeck_camera_set_light(bool on)
{
    s_lightOn = on;
    if (s_uartIsOurs) {
        if (on) {
            // See LAMP SAFETY note at the top of this file: the camera board
            // now requires this exact 4-byte sequence (command + 3
            // confirmation bytes) to actually switch the LED on, so a single
            // stray noise byte on the line can never do it by itself.
            uint8_t seq[4] = {CAM_CMD_LIGHT_ON, LIGHT_ON_MAGIC1, LIGHT_ON_MAGIC2, LIGHT_ON_MAGIC3};
            Serial1.write(seq, sizeof(seq));
        } else {
            Serial1.write((uint8_t)CAM_CMD_LIGHT_OFF);
        }
        Serial1.flush();
    }
    return s_lightOn;
}

extern "C" bool tdeck_camera_get_light(void)
{
    return s_lightOn;
}

// camera.resolution(tier) -> the new tier (0, 1, 2 or 3; 0 = QVGA 320x240), fire-and-forget over
// UART, same pattern as mirror/light. Values outside 0..3 are clamped.
extern "C" int tdeck_camera_set_resolution(int tier)
{
    if (tier < 0) tier = 0;
    if (tier > 3) tier = 3;
    s_resTier = tier;
    if (s_uartIsOurs) {
        Serial1.write(camResCmd(s_resTier));
        Serial1.flush();
    }
    return s_resTier;
}

extern "C" int tdeck_camera_get_resolution(void)
{
    return s_resTier;
}

// v20: camera.orientation(portrait) -> the new state, fire-and-forget over UART, same
// pattern as mirror/light/resolution. When portrait, the camera board decodes, rotates 90
// CW, and re-encodes each HD capture before sending it back (esp32s3_ov3660_uart_camera.ino,
// rotateJpegCapture()) — see apps/photo/main.lua's landscape/portrait icon, which is now the
// single source of truth for BOTH the live preview's rotation and the saved file's, instead
// of the old always-on fixed PREVIEW_ROTATION.
extern "C" bool tdeck_camera_set_orientation(bool portrait)
{
    s_orientationPortrait = portrait;
    if (s_uartIsOurs) {
        Serial1.write((uint8_t)(portrait ? CAM_CMD_ORIENT_PORTRAIT : CAM_CMD_ORIENT_LANDSCAPE));
        Serial1.flush();
    }
    return s_orientationPortrait;
}

extern "C" bool tdeck_camera_get_orientation(void)
{
    return s_orientationPortrait;
}

// camera.zoom(step) -> the new step (0..4 = 1.0x, 1.5x, 2.0x, 3.0x, 4.0x). 2026-10-30:
// fire-and-forget over UART like resolution/orientation. The camera board crops the centre of
// both the live preview and the saved HD capture accordingly (digital zoom).
extern "C" int tdeck_camera_set_zoom(int step)
{
    if (step < 0) step = 0;
    if (step >= CAM_ZOOM_STEPS) step = CAM_ZOOM_STEPS - 1;
    s_zoomIdx = step;
    if (s_uartIsOurs) {
        Serial1.write((uint8_t)(CAM_CMD_ZOOM_BASE + s_zoomIdx));
        Serial1.flush();
    }
    return s_zoomIdx;
}

extern "C" int tdeck_camera_get_zoom(void)
{
    return s_zoomIdx;
}

// ---- TORCH BEGIN ----------------------------------------------------------------------------
// T-Torch (2026-10-30) : la LED blanche de la carte camera utilisee comme torche autonome.
//
// La torche VIT SUR LA CARTE CAMERA (PWM + motifs SOS/strobe, voir le .ino). Le T-Deck ne fait
// qu'envoyer l'etat voulu ; quand l'appli est quittee, le port UART retourne au GPS et la LED
// continue toute seule. Pour cela le T-Deck garde un MIROIR de l'etat envoye (mode / niveau /
// frequence), valable tant que le T-Deck reste allume : T-Torch le relit a l'ouverture (torch.get()).
//
// Contrairement a camera.begin(), tdeck_torch_claim_uart() n'alloue AUCUN des ~1 Mo de buffers PSRAM
// de la camera, et n'envoie ni resolution, ni orientation, ni zoom : juste le port + l'etat torche.
// La liberation passe par tdeck_camera_release_uart() (appelee aussi automatiquement a la fermeture
// de toute appli) ; le CAM_CMD_SLEEP qu'elle envoie est sans effet hors session camera.
static int s_torchMode = 0;          // 0 = eteinte, 1 = fixe, 2 = SOS, 3 = stroboscope
static int s_torchLevel = 0;         // 0..100 %
static int s_torchRate = 5;          // stroboscope : 1..20 Hz
static int s_torchSentMode = 0;      // dernier mode reellement transmis a la carte
static uint32_t s_torchLastTxMs = 0; // instant de la derniere transmission

static uint8_t torchChecksum(uint8_t mode, uint8_t level, uint8_t rate)
{
    return (uint8_t)((CAM_CMD_TORCH + TORCH_MAGIC + mode + level + rate) ^ TORCH_CHK_XOR);
}

// Envoie l'etat miroir a la carte. `twice` : double l'envoi (changements de mode) -- la trame est
// idempotente cote carte, et une trame perdue sur des fils volants ne doit pas laisser la LED dans
// un autre etat que celui affiche.
static void torchTransmit(bool twice)
{
    // Torche eteinte => la carte fait du light sleep entre deux echanges ; elle se reveille sur le
    // premier front de la ligne RX en perdant les premiers octets (cf. tdeck_camera_claim_uart).
    // On la reveille donc avec des 0x00 avant la vraie trame, sauf si elle vient d'etre sollicitee.
    uint32_t now = millis();
    if (s_torchSentMode == 0 && (uint32_t)(now - s_torchLastTxMs) > TORCH_AWAKE_WINDOW_MS) {
        for (int i = 0; i < 12; i++)
            Serial1.write((uint8_t)CAM_CMD_WAKE_PAD);
        Serial1.flush();
        delay(35);
    }

    uint8_t f[6] = {CAM_CMD_TORCH, TORCH_MAGIC, (uint8_t)s_torchMode, (uint8_t)s_torchLevel, (uint8_t)s_torchRate, 0};
    f[5] = torchChecksum(f[2], f[3], f[4]);
    Serial1.write(f, sizeof(f));
    if (twice)
        Serial1.write(f, sizeof(f));
    Serial1.flush();

    s_torchLastTxMs = millis();
    s_torchSentMode = s_torchMode;
}

// torch.begin() : prend le port UART au GPS (meme poignee de main que camera.begin()) puis
// RESYNCHRONISE la carte sur le miroir. Si le T-Deck a redemarre alors que la torche brillait, le
// miroir est a "eteinte" : ouvrir T-Torch eteint donc proprement une LED restee allumee.
extern "C" bool tdeck_torch_claim_uart(void)
{
    if (s_uartIsOurs)
        return false;

    s_claimDone = false;
    s_pendingClaim = true;

    uint32_t start = millis();
    while (!s_claimDone && millis() - start < SERVICE_WAIT_TIMEOUT_MS)
        delay(SERVICE_POLL_MS);

    if (!s_claimDone) {
        Serial.println("[torch] ATTENTION : tdeck_camera_service() n'a pas confirme la prise du port UART "
                        "(occasionnel : l'appli reessaie).");
        s_pendingClaim = false;
        return false;
    }

    s_uartIsOurs = true;
    resetPreviewFetch();
    s_lightOn = false;

    s_torchSentMode = 0; // force le reveil de la carte
    s_torchLastTxMs = 0;
    torchTransmit(true);
    return true;
}

// torch.set(mode, level, rate) : memorise puis transmet. Retourne false si le port n'est pas pris.
extern "C" bool tdeck_torch_set(int mode, int level, int rate)
{
    if (mode < 0) mode = 0;
    if (mode > 3) mode = 3;
    if (level < 0) level = 0;
    if (level > 100) level = 100;
    if (rate < 1) rate = 1;
    if (rate > 20) rate = 20;

    bool modeChanged = (mode != s_torchMode) || (mode == 3 && rate != s_torchRate);
    s_torchMode = mode;
    s_torchLevel = level;
    s_torchRate = rate;

    if (!s_uartIsOurs)
        return false;
    torchTransmit(modeChanged);
    return true;
}

extern "C" void tdeck_torch_get(int *mode, int *level, int *rate)
{
    if (mode)
        *mode = s_torchMode;
    if (level)
        *level = s_torchLevel;
    if (rate)
        *rate = s_torchRate;
}
// ---- TORCH END ------------------------------------------------------------------------------

extern "C" int tdeck_camera_get_af_status(void)
{
    if (!s_uartIsOurs)
        return -1;

    drainStaleBytes();

    Serial1.write((uint8_t)CAM_CMD_AF_STATUS);

    uint8_t status = 0;
    int32_t n = readReplyFrame(&status, 1, AF_STATUS_TIMEOUT_MS);
    if (n != 1)
        return -1;

    return (int)status;
}
