# Camera board (ESP32-S3 + OV3660)

The T-Deck Plus has no free GPIO for a camera, so the camera is a separate ESP32-S3 board that acts as a
UART slave on the GPS port (GPIO43 / 44). The firmware's `camera.*` and `torch.*` Lua libraries
(`src/TDeckCameraBridge.cpp`) take the GPS UART over while an app uses the camera and give it back afterwards.

<img src="../docs/photos/camera-board-front.jpg" height="380"> <img src="../docs/photos/camera-board-in-case.jpg" height="380">

*Left: the board as received (silkscreen "ESP32-S3-CAM", camera flex marked "TY-OV3660-21MM-V3.0", microSD slot, white LED). Right: mounted in the case. My own photos.*

- **Board used:** ESP32-S3-CAM with an OV3660 sensor (no autofocus) —
  [AliExpress listing](https://fr.aliexpress.com/item/1005012028291118.html). The listing may change or disappear;
  I have not verified a datasheet for it, so check that your board matches the pin table below.
- **Sketch:** [`esp32s3_ov3660_uart_camera.ino`](esp32s3_ov3660_uart_camera.ino)
  (Arduino IDE, put it in a folder named `esp32s3_ov3660_uart_camera`; its header comment lists the Arduino settings: QIO flash, OPI PSRAM, USB CDC on boot enabled).

## Wiring to the T-Deck Plus (GPS Grove port)

Only **4 wires** link the two boards, all on the 4 pins of the T-Deck Plus external GPS connector:

| T-Deck Plus (GPS connector) | Camera board |
|---|---|
| GPIO43 (Serial1 TX) | GPIO0 (RX) — header pin marked `IO0` |
| GPIO44 (Serial1 RX) | GPIO2 (TX) — header pin marked `IO2` |
| GND | GND (**common ground is mandatory**) |
| Power pin of the connector | `3V3` — the board is powered at 3.3 V |

Nothing else is wired: the camera pins below are internal to the board.

Link speed: 1 843 200 baud, 8N1 (`LINK_BAUD` in the sketch and `CAMERA_LINK_BAUD` in `TDeckCameraBridge.cpp` must match).
The torch LED (the white LED next to the board name in the photo, the one T-Torch drives) is on GPIO1 of the camera board (active low, driven by PWM). The sensor has no PWDN wire on this board
(`PWDN_GPIO_NUM -1`).

## Camera pins used by the sketch (internal to the board — nothing to wire)

These are the connections between the OV3660 module and the ESP32-S3 on the camera board itself. They only matter if
your board uses a different pin map.

| Signal | GPIO | Signal | GPIO |
|---|---|---|---|
| XCLK | 15 | Y5 | 10 |
| SIOD (SDA) | 4 | Y4 | 8 |
| SIOC (SCL) | 5 | Y3 | 9 |
| Y9 | 16 | Y2 | 11 |
| Y8 | 17 | VSYNC | 6 |
| Y7 | 18 | HREF | 7 |
| Y6 | 12 | PCLK | 13 |

If your board uses another pin map, change the `#define`s at the top of the sketch.
