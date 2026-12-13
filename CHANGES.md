# Changes compared with official T-UI

**Reference (official):** [`jeeab/t-ui-firmware`](https://github.com/jeeab/t-ui-firmware) @ `b3743da`
(2026-09-30, "Maps: a ruler… (2026.09.30.4)") — Meshtastic `develop@8058caf`, device-ui `1c45ebc`.
**This fork:** Meshtastic `v2.8.2.d5f1619`, device-ui `57c7bc6`.

Counts below come from a file-by-file comparison of the two trees (excluding generated files and Meshtastic's own
changes between the two bases).

## 1. Port to Meshtastic 2.8.2.d5f1619

Three-way merge (official T-UI tree + these changes → upstream 2.8.2.d5f1619). Adaptations:

- `tftSetup.cpp` — keeps a coarse SPI lock around the UI cycle (via 2.8.2's reentrant lock). Upstream removed it,
  but Lua apps read and write the SD card from the UI task, and SD + screen + LoRa share one SPI bus on the T-Deck.
- `TDeckScreenshot.cpp` — bytes swapped at capture time (device-ui 2.8.2 no longer swaps at each flush).
- `SerialConsole.cpp` — the 10 ms TX timeout was dropped in favour of upstream's `setHostDraining`.
- `LGFXDriver.h` — keyboard backlight, wake/lock ports and fps/screenshot probe re-applied on the new
  `ISpiLock` structure and the `RGB565_SWAPPED` format.
- SD card — `SdCard` moved upstream to `filesystem/`; a compatibility header `graphics/common/SdCard.h` keeps the
  Lua apps compiling. Map style and zoom-folder fixes carried over; SD stats at boot still avoid `usedBytes()` (avoids a 15 s freeze).
- JPEG decoder for USGS map tiles — `ConvertPNG.c` replaced by `StbiDecoder.c` (`tdeck_decodeImg*`), because
  upstream moved to PNGdec (PNG only). `SdFatService` and `URLService` use it for `.jpg`.
- `URLService` — upstream version (background tile download) plus a guard for non-existent zoom levels. The old
  persistent TLS connection no longer exists (`tdeck_url_tiles_hangup` is a no-op).
- `bin/readprops.py` + `UPSTREAM_COMMIT` — firmware reports `2.8.2.d5f1619` even without a `.git` folder.
- `sdkconfig.t-deck-tft` is a generated file and is not committed.

## 2. Lua engine (`src/TDeckLua.cpp`, `LuaApp.cpp`)

Official API: `screen`, `device`, `store`, `net`, `canvas` (`rect`, `line`, `sprite`, `flip`). Added:

| Library | New functions |
|---|---|
| `device` | `beep` (respects the Settings sound switch), `rtttl` (play an RTTTL melody) |
| `canvas` | `image`, `image_dims`, `view_open`/`view_draw`/`view_close`, `last_error`, `mem_info`, `last_decode_mode`, `last_fast_timing` |
| `camera` | `begin`, `close`, `preview`, `capture`, `mirror`, `light`, `resolution`, `orientation`, `zoom`, `autofocus` |
| `torch` | `set`, `get`, `close` |
| `sdcard` | `remove`, `size`, `mkdir`, `rmdir`, `move`, `rotate`, `exif_rotation`, `convert`, `prewarm_thumb`, `thumb_ready`, `thumb_failed` |
| `video` | `frame`, `close` (Motion-JPEG in `.avi`) |
| `pix` | `me`, `nodes`, `send`, `recv`, `tx_state`, `airtime`, `stats`, `has_key`, `request_key`, `key_state`, `duty_override`, `polite`, `open_read`/`read`/`close_read`, `wr_open`/`write`/`wr_sync`/`wr_close`, `crc`, `preview`, `close` |
| `voc` | `record`, `play`, `stop`, `poll`, `pause`, `resume`, `seek`, `gain`, `mic`, `volume`, `rate`, `clock`, `analog`, `bias`, `slots`, `levels`, `info`, `details`, `convert`, `dir`, `list`, `section`, `close` |

Engine behaviour:

- New `on_release` callback: fired when the finger is lifted or the press is lost (previously apps only saw press / pressing).
- Touch is polled every 10 ms while a Lua app is on screen (LVGL's default is 40 ms, which dropped quick taps); restored on exit.
- An app can claim the Back action (`on_back()` returning true).
- `canvas.flip` can be forced to redraw before a long blocking native call (used for busy overlays).

## 3. New firmware modules

| File | Purpose |
|---|---|
| `src/TDeckCameraBridge.cpp` | Time-shares the GPS UART (`Serial1`, GPIO43/44) with an external ESP32-S3 + OV3660 camera board while T-Photo is open. Claim/release is deferred to the main loop (calling `gps->enable/disable` from the LVGL task caused reboots). 3 capture tiers (3 MP, 2 MP, 1 MP). |
| `src/TDeckGpsControl.cpp` | Backs off while the camera owns the UART (otherwise its 20 s watchdog stole the port and the preview went black). |
| `lib/meshtastic-device-ui/source/graphics/TFT/GalleryBridge.cpp` (+ `GalleryJpegEnc.h`) | Folder listing, JPEG/PNG/BMP decode scaled to fit (into a private buffer, never straight into the shared canvas), EXIF rotation, thumbnails, Motion-JPEG AVI playback (no audio). Uses Espressif's SIMD `esp_new_jpeg` (prebuilt static lib in `lib/esp_new_jpeg/`). |
| `src/TDeckVoc.cpp`, `TDeckVocDec.h` | ES7210 microphone (I2S), WAV recording (mono, 16 kHz, 16-bit), Codec2 encode/decode (1200 and 3200 bit/s), playback, pause/seek, level meter data. `voc.section(from_ms, to_ms)` loops one part of a WAV that fits in the PSRAM buffer (1 MB, 32 s at 16 kHz mono) without re-reading the SD card; used by Picou for seamless game music. |
| `src/TDeckVocMus.h/.cpp` | Music decoders in a separate task on core 0: MP3 and AAC (Helix), FLAC, Ogg Opus; WAV PCM 8–32-bit/float/IMA-ADPCM/GSM; stereo folded to mono. Ogg Vorbis and `.m4a` are not supported. |
| `src/TDeckPix.cpp` | LoRa bridge for T-Send: Meshtastic `PRIVATE_APP` (port 256), unicast, PKC-encrypted when keys were exchanged, `hop_limit=0` by default (a 250 KB photo ≈ 1250 packets, they must not be relayed), `BACKGROUND` priority so text messages overtake file packets, and EU_868 duty-cycle accounting before handing packets to the router. |
| `src/TDeckBeep.cpp` | `tdeck_play_rtttl()` — short RTTTL jingles (e.g. "transfer finished"). |
| `src/TDeckKeyboardLight.cpp` | Keyboard backlight lights for 5 s after every key press, driven from the UI task (same task as the keyboard read, so no two tasks on the I²C bus); one retry on NACK. |
| `src/AudioThread.h`, `src/main.cpp` | `stopWav()`, plus service hooks for the voice and pix modules. |

## 4. Launcher (`TFTView_320x240.cpp` / `.h`)

- Home-grid icons drawn for the **T-Torch**, **T-Photo** and **T-Gallery** tiles.
- Lua apps may claim the Back button.
- Merge adaptations to the 2.8.2 device-ui (`ISpiLock::Guard`, new SD/filesystem structure).

## 5. Build configuration

- `default_16MB_tui.csv` and `-D FS_PARTITION_LABEL="tuispiffs"` — the config partition is called `tuispiffs`
  instead of `spiffs`, so T-UI can be installed beside another firmware (e.g. MeshCore) through
  [bmorcelli's Launcher] without sharing configuration.
- `src/FSCommon.cpp/.h`: if no partition called `tuispiffs` exists the firmware falls back to the legacy `spiffs` label, and logs which partition it mounted.
- `platformio.ini` (env `t-deck-tft`): LovyanGFX `1.2.28` (was `1.2.24`), `-D CALIBRATE_TOUCH=0` enabled,
  `esp_new_jpeg` linked (`-L lib/esp_new_jpeg/lib/esp32s3 -l esp_new_jpeg`, this env only), `extra_scripts/ld_response_file.py`.

## 6. Lua apps (`sd-apps/`)

| App | Size | What it does | Needs |
|---|---|---|---|
| T-Photo | 22 KB | Live viewfinder and HD capture (3 / 2 / 1 MP), zoom, mirror, portrait crop; saves JPEG to `/DCIM`. | camera board |
| T-Torch | 14 KB | Flashlight on the camera board's LED: PWM brightness, SOS and strobe. Android-style UI. | camera board (sketch command `0x14`) |
| T-Gallery | 84 KB | Photo/video viewer for any SD folder: JPEG/PNG/BMP, zoom/pan, folders, rotate, delete, MJPEG `.avi`. | firmware `canvas`/`sdcard`/`video` APIs |
| T-Voc | 52 KB | Dictaphone, no time limit; WAV or Codec2 (1200/3200); level meter; list, play, delete, convert. | `voc` API |
| T-Music | 31 KB | Player for the `/Music` folder (wav, codec2, mp3, flac, aac, opus/ogg-opus), same UI as T-Voc. Independent of T-Voc. | `voc` API |
| T-Send | 54 KB | Send any file (≤ 300 KB) over LoRa between two T-Decks; receives into `/LoRa Rx Files`. Fixed-size numbered parts (200 B), acknowledgements and resume, inspired by Reticulum Resources. | `pix` API on both devices |
| Picou | 49 KB (+ about 24 MB of `.wav` tunes) | Maze chase for the touch screen or keyboard: Picou the hedgehog eats every berry in six gardens while three foxes hunt him; golden acorns make the foxes run for a few seconds. Five lives, a tunnel across the side hedges, original layouts, music all game long. On first launch it moves its tunes to `/Music/`. | `voc.section`, `device.rtttl` (optional, falls back to `device.beep`) |

These apps use firmware extensions and exceed the 16 KB limit of the official *Get Apps* store, so they are not
store candidates — they ship with this firmware.

## 7. Camera board (`camera-board/`)

`esp32s3_ov3660_uart_camera.ino`: UART slave for the T-Deck. Compared with the first version: no PWDN pin (soft
sleep only), three HD resolutions (QXGA, UXGA, XGA), torch command `0x14` with PWM/SOS/strobe, QVGA preview mode,
and a USB-serial test tool to try the four hmirror/vflip combinations (the sensor orientation is still being tuned).

## 8. Known limitations

- Alpha. Hardware coverage varies per feature; report problems as issues.
- Ogg Vorbis and `.m4a` playback are not supported; T-Voc's maximum length depends on free PSRAM/SD space.
- While recording, a notification beep can disturb the audio (GPIO21 is both microphone LRCK and the speaker "MCLK" in `variant.h`).
- Do not use the trackball press (GPIO0) during recording.
- Camera orientation (flip) may still depend on the sensor mounting.
- The I²C bus is shared between keyboard and microphone and HAL locks are disabled (`CONFIG_DISABLE_HAL_LOCKS`); transfers are retried 3 times.

## 9. Not included

Editor backup files (`*.avant-*`, `*.vNN`), the upstream demo map archives (`lib/meshtastic-device-ui/maps/`, ~70 MB,
ignored via `.gitignore`, same as upstream T-UI), generated `sdkconfig.t-deck-tft`, and the unmodified `t-ui` web-installer repo.

[bmorcelli's Launcher]: https://github.com/bmorcelli/Launcher
