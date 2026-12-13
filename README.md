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
| `camera-board/` | Arduino sketch for the companion ESP32-S3 + OV3660 camera board (UART slave, wired to the GPS Grove connector). |
| `CHANGES.md` | Everything that differs from the official T-UI, file by file. |

## Differences from official T-UI in one paragraph

Official T-UI (`t-ui-firmware` @ `b3743da`, 2026-09-30) sits on Meshtastic `develop@8058caf` and offers a
Lua API with screen / device / store / net / canvas. This fork (1) moves to Meshtastic 2.8.2.d5f1619,
(2) extends the Lua engine with `camera`, `torch`, `sdcard`, `video`, `pix` and `voc` libraries plus
richer `canvas` image calls, `device.beep` (RTTTL) and a touch-release callback, (3) adds the C++ bridges
behind them (`TDeckCameraBridge`, `GalleryBridge`, `TDeckVoc*`, `TDeckPix`), (4) uses a dedicated
`tuispiffs` config partition so T-UI can live next to other firmwares, and (5) makes the keyboard
backlight follow key presses. Details and rationale: [CHANGES.md](CHANGES.md).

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
| T-Photo, T-Torch | the camera board from `camera-board/` on the GPS Grove port (GPIO43/44) |
| T-Gallery | SD card only |
| T-Voc, T-Music | T-Deck Plus microphone (ES7210) and speaker; SD card |
| T-Send | two T-Deck Plus running this firmware |
| Picou | T-Deck Plus speaker and SD card (touch screen or keyboard); firmware `voc.section` |

## Licence and credits

- Firmware: **GPL-3.0** (inherited from Meshtastic; see `LICENSE`). The upstream Meshtastic README is kept in `firmware/UPSTREAM_README.md`.
- T-UI launcher and Lua engine: © Jake Howe — <https://github.com/jeeab/t-ui-firmware>. This fork is not affiliated with or endorsed by him.
- Meshtastic® is a registered trademark of Meshtastic LLC.
- Lua 5.4.8 (MIT), Codec2, Helix MP3/AAC, libFLAC, libopus and Espressif's `esp_new_jpeg` are used under their own licences.
