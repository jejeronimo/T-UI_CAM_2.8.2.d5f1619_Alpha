# T-UI + camera, audio and LoRa file transfer — a T-Deck Plus fork

An unofficial fork of **[T-UI](https://github.com/jeeab/t-ui-firmware)** (the phone-style launcher for the
LilyGo T-Deck, by Jake Howe / [jeeab](https://github.com/jeeab)), ported to **Meshtastic 2.8.2.d5f1619**
and extended with a camera, a flashlight, a photo/video gallery, a voice recorder, a music player and
LoRa file transfer — all as Lua apps on the SD card, backed by new firmware bridges.

> Status: **alpha**. Built and used on a T-Deck Plus. The 2.8.2 port is a three-way merge of the
> T-UI tree into Meshtastic 2.8.2.d5f1619; expect rough edges (see "Known limitations" in
> [CHANGES.md](CHANGES.md)). Much of the code was written with AI assistance (Claude).

## What is in this repository

| Folder | What |
|---|---|
| `firmware/` | Complete buildable firmware source (PlatformIO, env `t-deck-tft`). T-UI tree rebased on Meshtastic `v2.8.2.d5f1619` and `meshtastic-device-ui` `57c7bc6`. |
| `sd-apps/` | Seven Lua apps to copy to the SD card under `/apps/<name>/`: **T-Photo, T-Torch, T-Gallery, T-Voc, T-Music, T-Send** and the game **Picou**. |
| `camera-board/` | Arduino sketch for the companion ESP32-S3 + OV3660 camera board (UART slave, wired to the GPS Grove connector) and its [wiring / board notes](camera-board/README.md). |
| `case/` | 3D-printable case for the T-Deck Plus with the camera board (`.3mf`) — see [case/README.md](case/README.md). |
| `screenshots/`, `docs/photos/` | Screenshots of the apps and photos of the finished hardware (this README). |
| `tools/emulator/` | A small Lua emulator used to render the screenshots ([how](tools/emulator/README.md)). |
| `CHANGES.md` | Everything that differs from the official T-UI, file by file. |

## Differences from official T-UI in one paragraph

Official T-UI (`t-ui-firmware` @ `b3743da`, 2026-09-30) sits on Meshtastic `develop@8058caf` and offers a
Lua API with screen / device / store / net / canvas. This fork (1) moves to Meshtastic 2.8.2.d5f1619,
(2) extends the Lua engine with `camera`, `torch`, `sdcard`, `video`, `pix` and `voc` libraries plus
richer `canvas` image calls, `device.beep` (RTTTL) and a touch-release callback, (3) adds the C++ bridges
behind them (`TDeckCameraBridge`, `GalleryBridge`, `TDeckVoc*`, `TDeckPix`), (4) uses a dedicated
`tuispiffs` config partition so T-UI can live next to other firmwares, and (5) makes the keyboard
backlight follow key presses. Details and rationale: [CHANGES.md](CHANGES.md).

## The apps

Seven Lua apps for the SD card. The screenshots below are rendered by the emulator in
[`tools/emulator`](tools/emulator/README.md) running the real `main.lua` files: the layout is exactly what the
apps draw, but the font is slightly different from the device's, and the camera viewfinder and the photos
are stand-ins (crops of the pictures in `docs/photos/`).

| App | What it does | Screenshots |
|---|---|---|
| **T-Photo** | Camera viewfinder and shutter with selectable resolution (3 / 2 / 1 MP), zoom, torch, shutter sound, landscape / portrait crop. | <img src="screenshots/t-photo.png" width="260"> <img src="screenshots/t-photo-portrait.png" width="260"> |
| **T-Torch** | Flashlight on the camera board's LED: steady, SOS or strobe (1–20 Hz), dimmable. The light stays on after you leave the app. | <img src="screenshots/t-torch.png" width="260"> <img src="screenshots/t-torch-strobe.png" width="260"> |
| **T-Gallery** | File browser with thumbnails and a zoom / pan viewer for photos in `/DCIM`; rename, move, rotate, convert, delete. | <img src="screenshots/t-gallery.png" width="260"> <img src="screenshots/t-gallery-viewer.png" width="260"> |
| **T-Voc** | Voice recorder (WAV at several sample rates, Codec2 conversion) and player with a level meter and seek bar. | <img src="screenshots/t-voc.png" width="260"> <img src="screenshots/t-voc-rec.png" width="260"> |
| **T-Music** | Music player for `/Music` (WAV, MP3, AAC, FLAC, Opus; not Ogg Vorbis) with repeat / shuffle and a spectrum meter. | <img src="screenshots/t-music.png" width="260"> <img src="screenshots/t-music-play.png" width="260"> |
| **T-Send** | Send files over LoRa to another node running this firmware (duty-cycle limit, optional relaying). | <img src="screenshots/t-send.png" width="260"> <img src="screenshots/t-send-files.png" width="260"> |
| **Picou** | A Pac-Man-style maze game: a hedgehog collects apples and avoids foxes, with music (needs the firmware's `voc.section`). | <img src="screenshots/picou-title.png" width="260"> <img src="screenshots/picou-game.png" width="260"> |

## Hardware

<img src="docs/photos/case-t-torch.jpg" width="31%"> <img src="docs/photos/case-torch-on.jpg" width="31%"> <img src="docs/photos/case-side.jpg" width="31%">

*A T-Deck Plus in the 3D-printed case, running T-Torch (left); the back with the camera window and the torch LED lit (middle); side view (right).*

### Camera board

The camera is a separate ESP32-S3 board with an OV3660 sensor, talking to the T-Deck Plus over the GPS UART
(GPIO43 / 44), so it needs no free GPIO on the T-Deck.

- Board used: **ESP32-S3-CAM** — [AliExpress listing](https://fr.aliexpress.com/item/1005012028291118.html)
  (listings change; the sketch only needs an ESP32-S3 with an OV3660 and the pins listed in
  [camera-board/README.md](camera-board/README.md)).
- Firmware: `camera-board/esp32s3_ov3660_uart_camera.ino` (the Arduino IDE wants it inside a folder of the same name).

<img src="docs/photos/camera-board-front.jpg" height="300"> <img src="docs/photos/camera-board-in-case.jpg" height="300"> <img src="docs/photos/case-inside-board.jpg" height="300">

*The board (front: OV3660 camera, microSD slot, white LED) and as mounted in the case — my own photos.*

### Case

[`case/tdeck-plus-126090-cam.3mf`](case/tdeck-plus-126090-cam.3mf) is a back shell for the T-Deck Plus with a
window for the camera lens and the torch LED, a hole for the antenna, and room for the camera board.
Free for personal, non-commercial use (CC BY-NC 4.0). Print settings and notes are in [case/README.md](case/README.md).

<img src="case/preview.png" width="22%"> <img src="docs/photos/case-back.jpg" width="38%"> <img src="docs/photos/case-inside-battery.jpg" height="250">

## Building

Same as upstream T-UI. From `firmware/`, with a T-Deck connected:

```
platformio run --environment t-deck-tft --target upload
```

Then copy the folders of `sd-apps/` to the SD card (`/apps/t-photo/`, `/apps/t-torch/`, …) and reboot.
Copy **Picou** as a whole folder (`/apps/picou/`, about 24 MB because of its `.wav` tunes); on first launch it moves its tunes to `/Music/`.
The SD card must be FAT32 (smallest allocation unit).

Hardware needed per app:

| App | Needs |
|---|---|
| T-Photo, T-Torch | the [camera board](#camera-board) from `camera-board/` on the GPS Grove port (GPIO43/44) |
| T-Gallery | SD card only |
| T-Voc, T-Music | T-Deck Plus microphone (ES7210) and speaker; SD card |
| T-Send | two T-Deck Plus running this firmware |
| Picou | T-Deck Plus speaker and SD card (touch screen or keyboard); firmware `voc.section` |

## Licence and credits

- 3D case (`case/`): © jejeronimo, **CC BY-NC 4.0** — personal, non-commercial use only; see `case/LICENSE.md`. This folder is the only exception to the GPL below.
- Picou's music and sound effects (`sd-apps/picou/*.wav`) are original tunes written for this project with AI assistance (Claude); they are part of the repository and under GPL-3.0 like the rest.
- Firmware: **GPL-3.0** (inherited from Meshtastic; see `LICENSE`). The upstream Meshtastic README is kept in `firmware/UPSTREAM_README.md`.
- T-UI launcher and Lua engine: © Jake Howe — <https://github.com/jeeab/t-ui-firmware>. This fork is not affiliated with or endorsed by him.
- Meshtastic® is a registered trademark of Meshtastic LLC.
- Lua 5.4.8 (MIT), Codec2, Helix MP3/AAC, libFLAC, libopus and Espressif's `esp_new_jpeg` are used under their own licences.
