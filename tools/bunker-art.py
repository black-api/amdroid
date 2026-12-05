#!/usr/bin/env python3
"""bunker-art.py - draws the soldier and rifle pictures for the Bunker game and packs them as the
colour-run strings the game's tex_rle() reads. Run: python3 tools/bunker-art.py [--png DIR] > art.fas-snippet
Everything is drawn at 4x and shrunk, shaded from the top left, then cut down to a small palette."""
import sys, random, math
from PIL import Image, ImageDraw, ImageFilter, ImageChops, ImageEnhance

SS = 4
random.seed(7)

def canvas(w, h): return Image.new("RGBA", (w * SS, h * SS), (0, 0, 0, 0))
def P(pts): return [(x * SS, y * SS) for x, y in pts]

def noise_field(w, h, scale, seed):
    r = random.Random(seed)
    small = Image.new("L", (max(2, w // scale), max(2, h // scale)))
    small.putdata([r.randrange(256) for _ in range(small.width * small.height)])
    return small.resize((w, h), Image.BICUBIC).filter(ImageFilter.GaussianBlur(scale * 0.35))

def multicam(w, h, seed, base=(124, 116, 88), cols=((92, 100, 68), (150, 134, 98), (78, 72, 56))):
    img = Image.new("RGB", (w, h), base)
    for i, c in enumerate(cols):
        f = noise_field(w, h, 14 + 4 * i, seed + i * 13)
        lo = 150 + i * 14
        m = f.point(lambda v, lo=lo: 255 if v > lo else 0)
        img.paste(Image.new("RGB", (w, h), c), (0, 0), m)
    return img

def shade_layer(img, mask, light=(-1, -1), amount=0.45):
    """top-left light: brighten one side, darken the other, darker rim, inside the mask"""
    w, h = img.size
    grad = Image.linear_gradient("L").resize((w, h))                 # top dark -> bottom light
    gx = grad.rotate(90 if light[0] < 0 else -90, expand=False)
    g = ImageChops.add(gx.point(lambda v: v // 2), grad.point(lambda v: v // 2))
    shade = Image.merge("RGB", (g, g, g))
    out = ImageChops.multiply(img, shade.point(lambda v: int(255 * (1 - amount) + v * amount)))
    rim = mask.filter(ImageFilter.MinFilter(SS * 2 + 1))
    edge = ImageChops.subtract(mask, rim).filter(ImageFilter.GaussianBlur(SS * 0.6))
    dark = Image.new("RGB", (w, h), (10, 10, 12))
    out = Image.composite(dark, out, edge.point(lambda v: int(v * 0.7)))
    return out

def part(base_img, draw_fn, fill=None, pattern=None, amount=0.45, grain=10):
    """draw_fn(draw) paints a white silhouette; filled with colour or pattern, shaded, added to base_img"""
    w, h = base_img.size
    mask = Image.new("L", (w, h), 0)
    draw_fn(ImageDraw.Draw(mask))
    src = pattern if pattern is not None else Image.new("RGB", (w, h), fill)
    shaded = shade_layer(src, mask, amount=amount)
    if grain:
        n = noise_field(w, h, SS, random.randrange(1000)).point(lambda v: int((v - 128) * grain / 128 + 128))
        shaded = ImageChops.add(shaded, Image.merge("RGB", (n, n, n)), 1.0, -128)
    base_img.paste(shaded, (0, 0), mask)
    return mask

def soldier(pose, W=80, H=160):
    w, h = W * SS, H * SS
    img = Image.new("RGB", (w, h), (0, 0, 0))
    alpha = Image.new("L", (w, h), 0)
    def add(fn, **kw):
        m = part(img, fn, **kw)
        alpha.paste(255, (0, 0), m)
    cam = multicam(w, h, 11)
    cam2 = multicam(w, h, 29, base=(112, 106, 80))
    lf = {"A": (0, 3), "B": (3, 0), "S": (1, 1)}[pose]     # how far each foot is forward (px)
    # legs
    def leg(cx, fwd, dr):
        top = 84; bot = 142 + fwd
        dr.polygon(P([(cx - 9, top), (cx + 9, top), (cx + 8, bot), (cx - 8, bot)]), fill=255)
    add(lambda d: leg(29, lf[0], d), pattern=cam, amount=0.5)
    add(lambda d: leg(51, lf[1], d), pattern=cam, amount=0.5)
    # knee pads
    add(lambda d: d.rounded_rectangle(P([(21, 112 + lf[0]), (37, 124 + lf[0])]), radius=3 * SS, fill=255), fill=(46, 46, 44))
    add(lambda d: d.rounded_rectangle(P([(43, 112 + lf[1]), (59, 124 + lf[1])]), radius=3 * SS, fill=255), fill=(46, 46, 44))
    # boots
    add(lambda d: d.polygon(P([(19, 140 + lf[0]), (38, 140 + lf[0]), (40, 156 + lf[0]), (16, 156 + lf[0]), (17, 148 + lf[0])]), fill=255), fill=(40, 34, 30), amount=0.6)
    add(lambda d: d.polygon(P([(42, 140 + lf[1]), (61, 140 + lf[1]), (63, 148 + lf[1]), (64, 156 + lf[1]), (40, 156 + lf[1])]), fill=255), fill=(40, 34, 30), amount=0.6)
    # belt + hips
    add(lambda d: d.rectangle(P([(19, 80), (61, 90)]), fill=255), fill=(60, 54, 44))
    # torso (plate carrier over a sleeve shirt)
    add(lambda d: d.polygon(P([(15, 40), (65, 40), (68, 52), (64, 84), (16, 84), (12, 52)]), fill=255), pattern=cam2, amount=0.5)
    add(lambda d: d.polygon(P([(20, 42), (60, 42), (61, 80), (19, 80)]), fill=255), fill=(148, 122, 84), amount=0.5)
    # vest details: pouches, straps
    for i in range(3):
        x = 22 + i * 13
        add(lambda d, x=x: d.rounded_rectangle(P([(x, 62), (x + 11, 78)]), radius=2 * SS, fill=255), fill=(118, 96, 64), amount=0.5)
        add(lambda d, x=x: d.rectangle(P([(x + 1, 62), (x + 10, 65)]), fill=255), fill=(92, 74, 50), grain=0)
    add(lambda d: d.rectangle(P([(36, 44), (44, 60)]), fill=255), fill=(126, 102, 70))          # admin panel
    add(lambda d: d.rectangle(P([(20, 42), (26, 52)]), fill=255), fill=(60, 56, 46))            # shoulder straps
    add(lambda d: d.rectangle(P([(54, 42), (60, 52)]), fill=255), fill=(60, 56, 46))
    # rifle over the vest: pointing at the viewer when shooting, low ready across the chest otherwise
    if pose == "S":
        add(lambda d: d.polygon(P([(35, 78), (45, 78), (44, 50), (36, 50)]), fill=255), fill=(48, 50, 54), amount=0.55)       # handguard
        add(lambda d: d.rectangle(P([(39, 52), (41, 76)]), fill=255), fill=(80, 82, 86), grain=0)                                # top rail
        add(lambda d: d.rounded_rectangle(P([(34, 76), (46, 92)]), radius=2 * SS, fill=255), fill=(36, 37, 40))               # receiver / stock
        add(lambda d: d.ellipse(P([(36, 44), (44, 52)]), fill=255), fill=(16, 16, 18), grain=0)                                  # muzzle
        add(lambda d: d.ellipse(P([(38, 46), (42, 50)]), fill=255), fill=(4, 4, 6), grain=0)
        add(lambda d: d.rectangle(P([(38, 70), (42, 73)]), fill=255), fill=(22, 24, 28), grain=0)                                # sight
    else:
        add(lambda d: d.polygon(P([(12, 80), (62, 56), (64, 61), (14, 87)]), fill=255), fill=(44, 46, 50), amount=0.6)         # body + handguard
        add(lambda d: d.polygon(P([(12, 80), (62, 56), (62, 57), (12, 81)]), fill=255), fill=(90, 92, 96), grain=0)             # top rail
        add(lambda d: d.rectangle(P([(60, 55), (74, 59)]), fill=255), fill=(24, 25, 28), grain=0)                                  # muzzle device
        add(lambda d: d.polygon(P([(26, 76), (36, 72), (38, 92), (30, 94)]), fill=255), fill=(26, 27, 30))                        # magazine
        add(lambda d: d.rectangle(P([(36, 66), (46, 71)]), fill=255), fill=(20, 21, 24))                                           # optic
        add(lambda d: d.rectangle(P([(6, 76), (16, 90)]), fill=255), fill=(34, 35, 38))                                            # stock
    # arms
    if pose == "S":
        add(lambda d: d.polygon(P([(9, 44), (22, 44), (30, 62), (36, 70), (30, 80), (16, 66)]), fill=255), pattern=cam, amount=0.5)
        add(lambda d: d.polygon(P([(58, 44), (71, 44), (66, 64), (48, 58), (46, 50)]), fill=255), pattern=cam, amount=0.5)
        add(lambda d: d.ellipse(P([(30, 70), (42, 84)]), fill=255), fill=(34, 33, 32), amount=0.6)
        add(lambda d: d.ellipse(P([(35, 52), (47, 64)]), fill=255), fill=(34, 33, 32), amount=0.6)
    else:
        add(lambda d: d.polygon(P([(8, 46), (21, 44), (24, 64), (18, 82), (8, 74)]), fill=255), pattern=cam, amount=0.5)
        add(lambda d: d.polygon(P([(59, 44), (72, 46), (66, 58), (60, 58)]), fill=255), pattern=cam, amount=0.5)
        add(lambda d: d.ellipse(P([(14, 76), (26, 90)]), fill=255), fill=(34, 33, 32), amount=0.6)
        add(lambda d: d.ellipse(P([(52, 52), (64, 64)]), fill=255), fill=(34, 33, 32), amount=0.6)
    # neck + gaiter
    add(lambda d: d.polygon(P([(31, 30), (49, 30), (52, 42), (28, 42)]), fill=255), fill=(60, 62, 56))
    # head: balaclava, ballistic glasses, helmet, NVG mount
    add(lambda d: d.ellipse(P([(28, 12), (52, 38)]), fill=255), fill=(36, 36, 38), amount=0.55)
    add(lambda d: d.rounded_rectangle(P([(31, 22), (49, 28)]), radius=2 * SS, fill=255), fill=(14, 16, 20), amount=0.3, grain=0)     # glasses
    add(lambda d: d.rectangle(P([(33, 23), (38, 26)]), fill=255), fill=(70, 100, 116), grain=0)
    add(lambda d: d.rectangle(P([(42, 23), (47, 26)]), fill=255), fill=(70, 100, 116), grain=0)
    add(lambda d: d.rectangle(P([(34, 32), (46, 34)]), fill=255), fill=(28, 28, 30), grain=0)                                          # mouth cover seam
    add(lambda d: d.pieslice(P([(24, 4), (56, 34)]), 180, 360, fill=255), fill=(62, 68, 56), amount=0.6)                                # helmet shell
    add(lambda d: d.rectangle(P([(25, 17), (55, 21)]), fill=255), fill=(54, 58, 48), amount=0.5)                                       # rim
    add(lambda d: d.rectangle(P([(37, 8), (43, 14)]), fill=255), fill=(30, 30, 32), grain=0)                                           # NVG mount
    add(lambda d: d.rectangle(P([(22, 15), (26, 24)]), fill=255), fill=(34, 34, 36), grain=0)                                          # ear cups
    add(lambda d: d.rectangle(P([(54, 15), (58, 24)]), fill=255), fill=(34, 34, 36), grain=0)
    small = ImageEnhance.Brightness(img.resize((W, H), Image.LANCZOS)).enhance(1.3)
    a = alpha.resize((W, H), Image.LANCZOS).point(lambda v: 255 if v > 110 else 0)
    out = small.convert("RGBA"); out.putalpha(a)
    if pose == "S":                                          # muzzle flash
        d = ImageDraw.Draw(out)
        d.polygon([(40, 38), (43, 44), (50, 46), (44, 49), (46, 56), (40, 52), (34, 56), (36, 49), (30, 46), (37, 44)], fill=(255, 220, 110, 255))
        d.polygon([(40, 43), (42, 47), (40, 51), (38, 47)], fill=(255, 255, 230, 255))
    return out

def rifle_view(fire, W=132, H=140):
    w, h = W * SS, H * SS
    img = Image.new("RGB", (w, h), (0, 0, 0)); alpha = Image.new("L", (w, h), 0)
    def add(fn, **kw):
        m = part(img, fn, **kw); alpha.paste(255, (0, 0), m)
    cam = multicam(w, h, 5)
    dy = 28                                   # room above for the flash
    X = 70                                    # the rifle's axis
    def T(pts): return P([(x, y + dy) for x, y in pts])
    # stock / buffer tube at the bottom, then the receiver
    add(lambda d: d.polygon(T([(X - 26, 112), (X - 17, 84), (X + 17, 84), (X + 26, 112)]), fill=255), fill=(40, 42, 46), amount=0.55)
    add(lambda d: d.polygon(T([(X - 20, 86), (X - 15, 62), (X + 15, 62), (X + 20, 86)]), fill=255), fill=(50, 52, 56), amount=0.55)
    add(lambda d: d.rectangle(T([(X - 3, 64), (X + 3, 112)]), fill=255), fill=(30, 31, 34), grain=0)                    # centre line of the top rail
    # long handguard narrowing to the front
    add(lambda d: d.polygon(T([(X - 15, 64), (X + 15, 64), (X + 6, 4), (X - 6, 4)]), fill=255), fill=(60, 62, 67), amount=0.6)
    for i in range(9):
        y = 8 + i * 6
        wd = 7 + (y - 4) * 0.13
        add(lambda d, y=y, wd=wd: d.rectangle(T([(X - wd, y), (X + wd, y + 2)]), fill=255), fill=(18, 19, 22), grain=0)
    add(lambda d: d.rectangle(T([(X - 1, 4), (X + 1, 64)]), fill=255), fill=(96, 98, 104), grain=0)                    # top rail highlight
    # front sight and muzzle device
    add(lambda d: d.rectangle(T([(X - 1, -8), (X + 1, 6)]), fill=255), fill=(22, 23, 26), grain=0)
    add(lambda d: d.polygon(T([(X - 6, 2), (X + 6, 2), (X + 5, -4), (X - 5, -4)]), fill=255), fill=(26, 27, 30), grain=0)
    # red dot sight
    add(lambda d: d.rounded_rectangle(T([(X - 15, 36), (X + 15, 62)]), radius=3 * SS, fill=255), fill=(26, 27, 30), amount=0.6)
    add(lambda d: d.rounded_rectangle(T([(X - 11, 39), (X + 11, 56)]), radius=2 * SS, fill=255), fill=(52, 84, 108), amount=0.15, grain=0)
    add(lambda d: d.ellipse(T([(X - 2, 45), (X + 2, 49)]), fill=255), fill=(255, 70, 60), amount=0, grain=0)
    # left hand: sleeve from the bottom left, glove behind the handguard, fingers wrapping across it
    add(lambda d: d.polygon(T([(6, 112), (12, 84), (34, 56), (58, 52), (62, 70), (44, 92), (40, 112)]), fill=255), pattern=cam, amount=0.5)
    add(lambda d: d.rounded_rectangle(T([(36, 50), (64, 80)]), radius=8 * SS, fill=255), fill=(62, 56, 48), amount=0.6)
    for i in range(4):
        add(lambda d, i=i: d.rounded_rectangle(T([(54, 46 + i * 7), (88, 52 + i * 7)]), radius=3 * SS, fill=255), fill=(70, 64, 54), amount=0.6, grain=6)
        add(lambda d, i=i: d.rectangle(T([(54, 52 + i * 7), (88, 53 + i * 7)]), fill=255), fill=(24, 22, 20), grain=0)
    # right forearm and hand at the grip
    add(lambda d: d.polygon(T([(126, 112), (122, 90), (104, 76), (84, 86), (92, 112)]), fill=255), pattern=cam, amount=0.5)
    add(lambda d: d.rounded_rectangle(T([(84, 76), (108, 102)]), radius=7 * SS, fill=255), fill=(62, 56, 48), amount=0.6)
    small = img.resize((W, H), Image.LANCZOS)
    a = alpha.resize((W, H), Image.LANCZOS).point(lambda v: 255 if v > 110 else 0)
    out = small.convert("RGBA"); out.putalpha(a)
    if fire:
        d = ImageDraw.Draw(out)
        c = X
        d.polygon([(c, -2 + dy - 26), (c + 5, dy - 16), (c + 16, dy - 20), (c + 8, dy - 8), (c + 20, dy), (c + 6, dy - 2), (c + 8, dy + 12), (c, dy + 2), (c - 8, dy + 12), (c - 6, dy - 2), (c - 20, dy), (c - 8, dy - 8), (c - 16, dy - 20), (c - 5, dy - 16)], fill=(255, 214, 90, 255))
        d.polygon([(c, dy - 16), (c + 4, dy - 6), (c, dy + 2), (c - 4, dy - 6)], fill=(255, 255, 235, 255))
    return out

def corpse(src):
    r = src.rotate(90, expand=True, resample=Image.BICUBIC)
    r = r.resize((r.width, int(r.height * 0.8)))
    px = r.load()
    for y in range(r.height):
        for x in range(r.width):
            c = px[x, y]
            if c[3]: px[x, y] = (int(c[0] * 0.8), int(c[1] * 0.74), int(c[2] * 0.74), 255)
    return r

BASE = "0123456789abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ"
def pack(img, ncolors=40):
    """-> (palette hex string, rle string). Colour 0 is see through."""
    rgb = Image.new("RGB", img.size, (0, 0, 0)); rgb.paste(img, (0, 0), img.split()[3])
    q = rgb.quantize(colors=ncolors, method=Image.MEDIANCUT, dither=Image.NONE)
    pal = q.getpalette()[: ncolors * 3]
    used = {}
    idx = []
    a = img.split()[3].load(); qp = q.load()
    for y in range(img.height):
        for x in range(img.width):
            idx.append(0 if a[x, y] < 128 else qp[x, y] + 1)
    maxc = max(idx)
    assert maxc <= 40, maxc
    runs = []
    i = 0
    while i < len(idx):
        j = i
        while j < len(idx) and idx[j] == idx[i] and j - i < 40: j += 1
        runs.append(chr(48 + idx[i]) + chr(48 + (j - i - 1)))
        i = j
    palstr = "".join("%02x%02x%02x" % tuple(pal[k * 3:k * 3 + 3]) for k in range(maxc))
    return palstr, "".join(runs)

def main():
    pngdir = None
    if "--png" in sys.argv: pngdir = sys.argv[sys.argv.index("--png") + 1]
    sprites = {}
    A, B, S = soldier("A"), soldier("B"), soldier("S")
    sprites["guard_a"], sprites["guard_b"], sprites["guard_s"] = A, B, S
    sprites["guard_dead"] = corpse(A)
    sprites["gun"] = rifle_view(False)
    sprites["gun_fire"] = rifle_view(True)
    for name, im in sprites.items():
        if pngdir:
            bg = Image.new("RGBA", im.size, (90, 80, 70, 255)); bg.alpha_composite(im)
            bg.resize((im.width * 4, im.height * 4), Image.NEAREST).save("%s/%s.png" % (pngdir, name))
        pal, data = pack(im)
        print("# %s %dx%d" % (name, im.width, im.height))
        print('art_%s = ["%s", "%s", %d, %d]' % (name, pal, data, im.width, im.height))

main()
