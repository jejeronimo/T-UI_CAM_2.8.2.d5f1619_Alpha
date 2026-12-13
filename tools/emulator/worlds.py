import os
from emu import *
import emu as E

def mk_world_common():
    return {}

PHOTOS = ["IMG_20261208_141502.jpg","IMG_20261208_141733.jpg","IMG_20261209_093011.jpg","IMG_20261210_171845.jpg",
          "IMG_20261211_104420.jpg","IMG_20261212_160207.jpg","IMG_20261213_112938.jpg","IMG_20261213_113102.jpg",
          "IMG_20261214_080615.jpg"]
_cache = {}
HERE = os.path.dirname(os.path.abspath(__file__))
PHOTO_DIR = os.path.join(HERE, "..", "..", "docs", "photos")
# fake "photos" taken by the camera: crops (fractions of the picture) of the repository's own photos
SCENES = [("case-torch-on.jpg", (0.6405, 0.1294, 1, 0.4892)), ("case-t-torch.jpg", (0, 0.1294, 0.3339, 0.4632)),
          ("case-back.jpg", None), ("case-inside-board.jpg", None), ("case-inside-battery.jpg", None),
          ("case-side.jpg", None), ("case-torch-on.jpg", None), ("case-t-torch.jpg", None),
          ("case-torch-on.jpg", (0.4658, 0.5176, 1, 1))]
def _scene(i):
    if i not in _cache:
        f, box = SCENES[i]
        im = Image.open(os.path.join(PHOTO_DIR, f)).convert("RGB")
        if box:
            W_, H_ = im.size
            im = im.crop((int(box[0] * W_), int(box[1] * H_), int(box[2] * W_), int(box[3] * H_)))
        im.thumbnail((1280, 1280)); _cache[i] = im
    return _cache[i].copy()
def photo_fn(path, w, h):
    name = path.split("/")[-1]
    i = (len(PHOTOS) - 1 - PHOTOS.index(name)) if name in PHOTOS else 0
    im = _scene(i)
    im.thumbnail((max(w, 8), max(h, 8)))
    return im

def install(emu, world_tbl):
    """Push the python-side data into Lua (WORLD) and run prelude."""
    L = emu.lua
    def to_lua(v):
        if isinstance(v, dict):
            t = L.table()
            for k, x in v.items(): t[k] = to_lua(x)
            return t
        if isinstance(v, (list, tuple)):
            t = L.table()
            for i, x in enumerate(v): t[i + 1] = to_lua(x)
            return t
        return v
    emu.G.WORLD = to_lua(world_tbl)
    def cam_prev(portrait):
        im = _scene(0).resize((160, 120), Image.BILINEAR).resize((320, 240), Image.NEAREST)
        if portrait:
            im = im.crop((80, 0, 240, 240)).resize((180, 240))
            emu.canvas.paste(Image.new("RGB", (320, 240), 0)); emu.canvas.paste(im, (70, 0))
        else:
            emu.canvas.paste(im, (0, 0))
    emu.G.__camera_preview = cam_prev
    emu.lua.execute(open(os.path.join(HERE, "prelude.lua"), encoding="utf-8").read())
    emu.W = emu.G.WORLD
