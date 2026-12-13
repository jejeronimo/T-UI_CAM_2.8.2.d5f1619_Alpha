"""Mini T-UI emulator for the T-Deck Lua apps (Lua 5.4 via lupa + Pillow).

For documentation screenshots only: the font is Montserrat (not the device's LVGL font) and the
hardware (camera, audio, LoRa, SD card) is faked. See README.md in this folder."""
import os, math, random
from lupa.lua54 import LuaRuntime
from PIL import Image, ImageDraw, ImageFont, ImageFilter

W, H, S = 320, 240, 2
FONT = os.environ.get("EMU_FONT", "")
for _p in (FONT, "Montserrat[wght].ttf", "/usr/share/fonts/truetype/google-fonts/ofl/montserrat/Montserrat[wght].ttf",
           "/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf", "C:/Windows/Fonts/segoeui.ttf"):
    if _p and os.path.exists(_p):
        FONT = _p
        break
_f = {}
def font(px):
    if px not in _f:
        f = ImageFont.truetype(FONT, px)
        try: f.set_variation_by_name("Regular")
        except Exception: pass
        _f[px] = f
    return _f[px]
def rgb(c):
    c = int(c) & 0xFFFFFF
    return ((c >> 16) & 255, (c >> 8) & 255, c & 255)

def scene_image(w, h, seed=1, kind="shop"):
    """Fake photo (workshop-ish gradient + shapes) used for camera preview / gallery thumbnails."""
    rnd = random.Random(seed)
    im = Image.new("RGB", (w, h))
    d = ImageDraw.Draw(im)
    base = [(60, 70, 90), (90, 80, 60), (50, 90, 80), (100, 60, 60), (70, 70, 110)][seed % 5]
    for y in range(h):
        k = y / h
        d.line([0, y, w, y], fill=tuple(int(base[i] * (1.2 - 0.6 * k)) for i in range(3)))
    for _ in range(6):
        x, y = rnd.randint(0, w), rnd.randint(h // 3, h)
        r = rnd.randint(w // 14, w // 5)
        col = tuple(min(255, int(b * rnd.uniform(.6, 1.8))) for b in base)
        d.rectangle([x - r, y - r // 2, x + r, y + r], fill=col)
    d.ellipse([w * .7, h * .1, w * .7 + w * .12, h * .1 + w * .12], fill=(240, 220, 150))
    return im.filter(ImageFilter.GaussianBlur(1))

class Emu:
    def __init__(self, app_dir, world=None):
        self.app_dir = app_dir
        self.world = world or {}
        self.els = {}
        self.canvas = Image.new("RGB", (W, H), 0)
        self.cd = ImageDraw.Draw(self.canvas)
        self.canvas_on = False
        self.t = 600000
        self.log = []
        self.mem = dict(self.world.get("store", {}))
        self.lua = LuaRuntime(unpack_returned_tuples=True, register_eval=False, attribute_filter=None)
        self.G = self.lua.globals()
        self.touch_state = (0, 0, 0, 0, 0)
        self._build()

    # ---- helper to make a Lua table out of python callables
    def T(self, **kw):
        t = self.lua.table()
        for k, v in kw.items(): t[k] = v
        return t

    def _build(self):
        E = self; L = self.lua; G = self.G

        # ---- screen
        def label(i, x, y, text, color=0xFFFFFF):
            i = int(i); E.els.pop(i, None) if False else None
            E.els[i] = ("label", x, y, str(text), color)
        def box(i, x, y, w, h, color=0xFFFFFF, radius=4):
            E.els[int(i)] = ("box", x, y, w, h, color, 4 if radius is None else radius)
        def line(i, x1, y1, x2, y2, th=4, color=0xFFFFFF):
            E.els[int(i)] = ("line", x1, y1, x2, y2, 4 if th is None else th, color)
        def hide(i): E.els.pop(int(i), None)
        G.screen = self.T(label=label, box=box, line=line, hide=hide)

        # ---- canvas
        def begin(): E.canvas_on = True; return True
        def clear(c=0): E.cd.rectangle([0, 0, W, H], fill=rgb(c))
        def rect(x, y, w, h, c=0xFFFFFF):
            x, y, w, h = int(x), int(y), int(w), int(h)
            if w > 0 and h > 0: E.cd.rectangle([x, y, x + w - 1, y + h - 1], fill=rgb(c))
        def cline(x1, y1, x2, y2, c=0xFFFFFF): E.cd.line([int(x1), int(y1), int(x2), int(y2)], fill=rgb(c))
        def pixel(x, y, c=0xFFFFFF):
            x, y = int(x), int(y)
            if 0 <= x < W and 0 <= y < H: E.canvas.putpixel((x, y), rgb(c))
        def circle(x, y, r, c=0xFFFFFF, filled=False):
            bb = [x - r, y - r, x + r, y + r]
            E.cd.ellipse(bb, fill=rgb(c)) if filled else E.cd.ellipse(bb, outline=rgb(c))
        def sprite(x, y, w, pix, pal, scale=1):
            scale = int(scale or 1); w = int(w); x = int(x); y = int(y)
            lut = {k: int(v) for k, v in pal.items()}
            for idx, ch in enumerate(pix):
                if ch in lut:
                    px, py = idx % w, idx // w
                    E.cd.rectangle([x + px * scale, y + py * scale, x + (px + 1) * scale - 1, y + (py + 1) * scale - 1], fill=rgb(lut[ch]))
        def flip(): pass
        # photos
        E.view = None
        def image(path, x, y, w=None, h=None):
            w = int(w or W - x); h = int(h or H - y)
            im = E.world["photo"](str(path), w, h) if "photo" in E.world else None
            if im is None: return False
            im.thumbnail((w, h)); E.canvas.paste(im, (int(x) + (w - im.width) // 2, int(y) + (h - im.height) // 2)); return True
        def view_open(path):
            E.view = E.world["photo"](str(path), 1280, 960) if "photo" in E.world else None; return E.view is not None
        def view_draw(x, y, w, h, zoom=1.0, cx=.5, cy=.5, rot=0):
            if E.view is None: return False
            im = E.view.rotate(-90 * int(rot or 0), expand=True)
            sc = min(w / im.width, h / im.height)
            fw, fh = im.width * sc, im.height * sc          # fitted size at zoom 1
            vw, vh = min(w, fw * zoom), min(h, fh * zoom)   # visible window on screen
            sw, sh = vw / (sc * zoom), vh / (sc * zoom)     # source window size
            l = max(0, min(im.width - sw, cx * im.width - sw / 2)); t = max(0, min(im.height - sh, cy * im.height - sh / 2))
            crop = im.crop((int(l), int(t), int(l + sw), int(t + sh))).resize((max(1, int(vw)), max(1, int(vh))))
            E.cd.rectangle([x, y, x + w, y + h], fill=0)
            E.canvas.paste(crop, (int(x + (w - crop.width) // 2), int(y + (h - crop.height) // 2))); return True
        def view_close(): E.view = None
        def image_dims():
            return (4096, 3072) if E.view is not None else None
        G.canvas = self.T(begin=begin, clear=clear, rect=rect, line=cline, pixel=pixel, circle=circle, sprite=sprite,
                          flip=flip, flip_now=flip, image=image, view_open=view_open, view_draw=view_draw,
                          view_close=view_close, image_dims=image_dims,
                          last_error=lambda: "", mem_info=lambda: (4000000, 3000000), last_decode_mode=lambda: 0,
                          last_fast_timing=lambda: 0)

        # ---- device / store
        def beep(loud=False): E.log.append("beep")
        def dtime(): return int(E.t)
        def clock():
            c = E.world.get("clock", (2026, 12, 14, 10, 42, 17, 3600)); return c
        def touches():
            return E.touch_state
        G.device = self.T(beep=beep, time=dtime, clock=clock, touches=touches, rtttl=lambda s: True,
                          gps=lambda: E.world.get("gps", (45.7, 0.1, 120, 8)))
        def sread(n):
            v = E.mem.get(str(n)); return v
        def swrite(n, s): E.mem[str(n)] = str(s); return True
        G.store = self.T(read=sread, write=swrite)
        for name, api in E.world.get("libs", {}).items():
            G[name] = api(E)

    # ---- run control
    def load(self):
        path = os.path.join(self.app_dir, "main.lua")
        src = open(path, encoding="utf-8").read()
        self.lua.execute(src)
        return self
    def call(self, fn, *a):
        f = self.G[fn]
        if f is not None: return f(*a)
    def tick(self, n=1, step=33):
        for _ in range(n):
            self.t += step
            self.call("on_tick", step)
    def tap(self, x, y, wait=3):
        self.call("on_touch", x, y); self.tick(1); self.call("on_release", x, y); self.tick(wait)
    def render(self):
        img = self.canvas.resize((W * S, H * S), Image.NEAREST) if self.canvas_on else Image.new("RGB", (W * S, H * S), 0)
        d = ImageDraw.Draw(img)
        for el in self.els.values():
            k = el[0]
            if k == "box":
                _, x, y, w, h, c, r = el
                r = max(0, min(r, w / 2, h / 2))
                d.rounded_rectangle([x * S, y * S, (x + w) * S - 1, (y + h) * S - 1], radius=r * S, fill=rgb(c))
            elif k == "line":
                _, x1, y1, x2, y2, th, c = el
                d.line([x1 * S, y1 * S, x2 * S, y2 * S], fill=rgb(c), width=max(1, int(th * S)))
                rr = th * S / 2
                for px, py in ((x1, y1), (x2, y2)): d.ellipse([px * S - rr, py * S - rr, px * S + rr, py * S + rr], fill=rgb(c))
            elif k == "label":
                _, x, y, t, c = el
                d.text((x * S, y * S + 3), t, font=font(34), fill=rgb(c))
        return img
    def shot(self, path):
        self.render().save(path)
