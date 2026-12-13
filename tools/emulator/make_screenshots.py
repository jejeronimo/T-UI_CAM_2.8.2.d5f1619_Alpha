"""Renders the documentation screenshots of the seven apps into ../../screenshots/.

    pip install lupa pillow
    python make_screenshots.py                # all
    python make_screenshots.py music2 picou2  # some scenarios

Apps are read from ../../sd-apps/ (override with the APPS_DIR environment variable)."""
import sys, os, traceback
from emu import *
import worlds
A = os.environ.get("APPS_DIR") or os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "..", "sd-apps") + os.sep
OUT = os.environ.get("OUT_DIR") or os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "..", "screenshots"); os.makedirs(OUT, exist_ok=True)

MUSIC = ["01 - Neon Drive.mp3","02 - Late Shift.mp3","03 - Copper Sky.mp3","04 - Workshop Blues.wav","05 - Night Mesh.mp3","06 - Lathe Song.mp3"]
REC = ["note_atelier.wav","idee_boitier.wav","reunion_mardi.wav","rappel_devis.wav"]
DUR = {"note_atelier.wav": 42000, "idee_boitier.wav": 95000, "reunion_mardi.wav": 184000, "rappel_devis.wav": 23000}
for i, m in enumerate(MUSIC): DUR[m] = [214000, 187000, 242000, 168000, 205000, 231000][i]
FS = {"/DCIM": PHOTOS if False else worlds.PHOTOS, "/Music": MUSIC, "/VocalRecords": REC, "/apps/t-voc": [], "/apps/picou": [],
      "/": ["/DCIM", "/Music", "/VocalRecords", "/apps", "/Received"], "/Received": [], "/Music/": MUSIC}
SIZES = {"/Music/"+m: 4000000 for m in MUSIC}
_PS = [212345, 645000, 260000, 480000, 198000, 120000, 530000, 275000, 241000]
for _i, p in enumerate(worlds.PHOTOS): SIZES["/DCIM/"+p] = _PS[_i]
for r in REC: SIZES["/VocalRecords/"+r] = DUR[r]*32
for _n in ["intro","fast","yum","win","lose","game","game2","game3","game4","game5","game6","mix","mix2","mix3","mix4","mix5","mix6"]: SIZES["/Music/picou_%s.wav" % _n] = 1000000
NODES = [{"num": 0x1a2b3c01, "name": "Relais Nord", "age": 45}, {"num": 0x1a2b3c02, "name": "Marc T-Deck", "age": 120},
         {"num": 0x1a2b3c03, "name": "Atelier", "age": 400}, {"num": 0x1a2b3c04, "name": "Chantier-3", "age": 1500}]

def make(app, store=None, extra_fs=None, extra_sizes=None, torch=None):
    world = {"fs": dict(FS), "sizes": dict(SIZES), "durations": DUR, "nodes": NODES, "store": store or {}}
    if extra_fs: world["fs"].update(extra_fs)
    if extra_sizes: world["sizes"].update(extra_sizes)
    if torch: world["torch"] = torch
    e = Emu(A + app, {"photo": worlds.photo_fn, "store": store or {}})
    worlds.install(e, world)
    e.load()
    return e

def run(name, fn):
    try:
        fn()
    except Exception:
        print("FAILED", name); traceback.print_exc()


import sys
def save(e, name): e.shot(f"{OUT}/{name}.png"); print("shot", name)

def photo():
    e = make("t-photo"); e.call("on_open"); e.tick(6); save(e, "t-photo")
    e.tap(295, 195); e.tick(6); save(e, "t-photo-portrait")
def torch():
    e = make("t-torch"); e.call("on_open"); e.tick(5)
    e.tap(60, 60); e.tick(10); save(e, "t-torch")
    e.tap(185, 58); e.tick(12); save(e, "t-torch-strobe")
def gallery():
    e = make("t-gallery"); e.call("on_open"); e.tick(60); save(e, "t-gallery")
    return e
def voc():
    e = make("t-voc"); e.call("on_open"); e.tick(10); save(e, "t-voc")
    return e
def music():
    e = make("t-music"); e.call("on_open"); e.tick(10); return e
def send():
    e = make("t-send"); e.call("on_open"); e.tick(10); return e
def picou():
    e = make("picou"); e.call("on_open"); e.tick(10); return e

def gallery2():
    e = gallery()
    e.tap(100, 82); e.tick(40); save(e, "t-gallery-viewer")
    return e
def voc2():
    e = voc()
    # play the selected recording (play button bottom-left)
    e.tap(20, 224); e.tick(60); save(e, "t-voc-play")
    e.call("on_back") if False else None
    e.tap(20, 224)  # pause/stop
    e.tick(5)
    return e
def voc_rec():
    e = voc(); e.tap(52, 70); e.tick(120); save(e, "t-voc-rec")
def music2():
    e = music(); save(e, "t-music")
    e.tap(20, 224); e.tick(90); save(e, "t-music-play")
def send2():
    e = send(); save(e, "t-send")
    e.tap(160, 160); e.tick(20); save(e, "t-send-files")
def picou2():
    e = picou(); save(e, "picou-intro")
    e.tap(160, 120); e.tick(30); save(e, "picou-title")
    e.tap(160, 120); e.tick(30); save(e, "picou-ready")
    def swipe(dx, dy, n=60):
        x, y = 100, 100
        e.call("on_touch", x, y); e.tick(1)
        for k in range(1, 4): e.call("on_drag", x + dx * k // 3, y + dy * k // 3); e.tick(1)
        e.call("on_release", x + dx, y + dy); e.tick(n)
    for d in [(60, 0), (0, 60), (-60, 0), (0, -60)]:
        swipe(*d, n=45)
    save(e, "picou-game")
    return e


if __name__ == "__main__":
    names = sys.argv[1:] or ["photo", "torch", "gallery2", "voc2", "voc_rec", "music2", "send2", "picou2"]
    for n in names:
        run(n, globals()[n])
