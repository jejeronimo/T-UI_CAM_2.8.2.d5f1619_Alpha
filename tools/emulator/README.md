# Mini emulator for the T-Deck Lua apps

Runs the real `main.lua` of an app under Lua 5.4 ([lupa](https://pypi.org/project/lupa/)), fakes the T-UI Lua
API (`screen`, `canvas`, `device`, `store`, `sdcard`, `camera`, `torch`, `voc`, `pix`, `video`) and draws each frame
with Pillow at 2× (640×480). It was written to produce the screenshots in this repository.

```
pip install lupa pillow
cd tools/emulator
python make_screenshots.py            # writes ../../screenshots/*.png
python make_screenshots.py music2     # one scenario (see the functions in make_screenshots.py)
```

Environment variables: `APPS_DIR` (folder holding `<app>/main.lua`, default `../../sd-apps/`), `OUT_DIR`, `EMU_FONT`
(a TrueType font; Montserrat is used if found).

## What it is, and what it is not

- Layout, colours, geometry and the app logic are the real ones. `screen.box` is a rounded rectangle, `screen.label`
  is text at (x, y), and the `canvas` calls draw into a 320×240 buffer, as in the firmware (`LuaApp.cpp`).
  The geometry was checked against the official T-UI screenshot of the *Dice* app.
- Fonts are not the device's LVGL font, so text is a few pixels off.
- Hardware is faked: the viewfinder shows a crop of a photo from `docs/photos`, the SD card holds made-up files,
  audio only advances a clock, LoRa nodes are invented. Nothing here proves an app works on the real device.
- Not implemented: timing accuracy (every tick is 33 ms), `video`, GPS values beyond fixed numbers.
- Scenarios drive the apps with `tap` / `drag` calls at pixel coordinates, so they break if an app's layout changes.
