#!/usr/bin/env python3
"""Make PlayStation-style button art from the game's own GameCube button textures.

Reads textures/dump/<hash>.tga (dumped by the game: PSO_TEXDUMP=1) and writes textures/ps/<hash>.tga
at four times the size, with the GameCube buttons swapped for the PS4 pad's buttons in the same
places (the PS4 build maps the pad by position):
    A -> cross, B -> circle, X -> square, Y -> triangle, Z -> L1, L -> L2, R -> R2,
    C (the C-stick) -> the d-pad.
Everything else in each texture is the original, scaled up.
    CBE29DD1  menu hints (B A X Z C) and the player banners
    D66C0884  HUD: the action palette's R, and A X Y L in the same column
    CA75E765  HUD: R and L in the shortcut row
    3439219D  HUD: the action palette's panels (R, L), an L R pair, and a B
The PS4 build loads textures/ps/ by default (psorecomp.cfg buttons=ps; buttons=gc for the
originals), from /data/psorecomp/textures/ps or the package.
"""
import os
import sys

import numpy as np
from scipy import ndimage
from PIL import Image, ImageDraw, ImageFont

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
DUMP = os.path.join(ROOT, "textures", "dump")
OUT_DIR = os.path.join(ROOT, "textures", "ps")
SCALE = 4
SS = 8  # each icon is drawn this much larger again, then shrunk, for smooth edges

# texture hash -> [(icon, x, y, w, h[, "cover"])] in the original texture's pixels; each box is
# cleared, then the icon drawn over it ("cover": the box sits on a panel, so it is filled with the
# panel's colour instead of cleared)
TEXTURES = {
    "CBE29DD1": [("circle", 190, 78, 20, 20), ("cross", 212, 78, 20, 20), ("square", 234, 78, 20, 20),
                 ("L1", 190, 100, 20, 20), ("dpad", 184, 122, 20, 20)],
    "D66C0884": [("cross", 217, 71, 14, 14), ("square", 217, 87, 14, 14), ("triangle", 217, 103, 14, 14),
                 ("L2", 217, 119, 14, 14), ("R2", 217, 135, 14, 14)],
    "CA75E765": [("R2", 197, 224, 18, 18), ("L2", 215, 224, 18, 18)],
    "3439219D": [("R2", 140, 24, 22, 22, "cover"), ("L2", 140, 80, 22, 22, "cover"),
                 ("L2", 202, 102, 14, 14), ("R2", 216, 102, 14, 14), ("circle", 178, 203, 18, 18)],
}
# the PS4's own symbol colours
COL = {"cross": (124, 178, 232), "circle": (255, 102, 102), "square": (230, 140, 200), "triangle": (64, 226, 160)}
DISC = (24, 24, 28, 255)
RIM = (235, 235, 235, 255)


def font(px):
    for f in ("arialbd.ttf", "segoeuib.ttf", "DejaVuSans-Bold.ttf"):
        try:
            return ImageFont.truetype(f, int(px))
        except OSError:
            pass
    return ImageFont.load_default()


def icon(kind, size):
    n = size * SS
    im = Image.new("RGBA", (n, n), (0, 0, 0, 0))
    d = ImageDraw.Draw(im)
    pad = n * 0.04
    rim = n * 0.07
    if kind in COL:
        d.ellipse([pad, pad, n - pad, n - pad], fill=RIM)
        d.ellipse([pad + rim, pad + rim, n - pad - rim, n - pad - rim], fill=DISC)
        c = COL[kind] + (255,)
        w = n * 0.085
        m = n * 0.3  # the symbol's inset from the icon's edge
        if kind == "cross":  # its arms reach the corners of its box: a smaller box looks the same size
            k = n * 0.345
            d.line([k, k, n - k, n - k], fill=c, width=int(w))
            d.line([k, n - k, n - k, k], fill=c, width=int(w))
        elif kind == "circle":
            r = n * 0.2
            d.ellipse([n / 2 - r, n / 2 - r, n / 2 + r, n / 2 + r], outline=c, width=int(w))
        elif kind == "triangle":  # centred on its area, not its box, so it sits level with the others
            r = n * 0.23
            cy = n * 0.54
            pts = [(n / 2, cy - r), (n / 2 + r * 0.866, cy + r * 0.5), (n / 2 - r * 0.866, cy + r * 0.5)]
            d.polygon(pts, outline=c, width=int(w))
        else:
            d.rectangle([m + w * 0.3, m + w * 0.3, n - m - w * 0.3, n - m - w * 0.3], outline=c, width=int(w))
    elif kind in ("L1", "L2", "R2"):
        if kind == "L1":  # a shoulder button: a rounded bar
            r = n * 0.22
            box = [pad, n * 0.14, n - pad, n * 0.86]
            d.rounded_rectangle(box, radius=r, fill=RIM)
            d.rounded_rectangle([box[0] + rim, box[1] + rim, box[2] - rim, box[3] - rim], radius=r - rim, fill=DISC)
        else:  # a trigger: rounded on top, like the GameCube's own L / R icons
            r = n * 0.38
            box = [pad, pad, n - pad, n - pad]
            d.rounded_rectangle(box, radius=r, fill=RIM, corners=(True, True, False, False))
            d.rounded_rectangle([box[0] + rim, box[1] + rim, box[2] - rim, box[3] - rim], radius=r - rim, fill=DISC,
                                corners=(True, True, False, False))
        d.text((n / 2, n * 0.53), kind, fill=RIM, font=font(n * 0.42), anchor="mm")
    elif kind == "dpad":
        # the PS4's d-pad: four arrow-ended arms, up and down lit (the texture's arrows say up/down)
        d.ellipse([pad, pad, n - pad, n - pad], fill=RIM)
        d.ellipse([pad + rim, pad + rim, n - pad - rim, n - pad - rim], fill=DISC)
        c, h = n / 2, n * 0.1  # centre, arm half-width
        lo, hi = n * 0.2, n * 0.8
        lit, dim = (255, 255, 255, 255), (120, 120, 130, 255)
        for (x0, y0, x1, y1, tip, col) in (
            (c - h, lo, c + h, c - h * 0.4, "up", lit),
            (c - h, c + h * 0.4, c + h, hi, "down", lit),
            (lo, c - h, c - h * 0.4, c + h, "left", dim),
            (c + h * 0.4, c - h, hi, c + h, "right", dim),
        ):
            if tip == "up":
                pts = [(x0, y1), (x0, y0 + h), (c, y0), (x1, y0 + h), (x1, y1)]
            elif tip == "down":
                pts = [(x0, y0), (x0, y1 - h), (c, y1), (x1, y1 - h), (x1, y0)]
            elif tip == "left":
                pts = [(x1, y0), (x0 + h, y0), (x0, c), (x0 + h, y1), (x1, y1)]
            else:
                pts = [(x0, y0), (x1 - h, y0), (x1, c), (x1 - h, y1), (x0, y1)]
            d.polygon(pts, fill=col)
    else:
        raise ValueError(kind)
    return im.resize((size, size), Image.LANCZOS)


def upscale(im, s):
    """Scale with the colours weighted by alpha, so transparent edges do not darken."""
    a = np.asarray(im, dtype=np.float32)
    pm = a.copy()
    pm[..., :3] *= a[..., 3:4] / 255.0
    w, h = im.size
    chans = [Image.fromarray(pm[..., i]).resize((w * s, h * s), Image.BICUBIC) for i in range(4)]
    big = np.stack([np.asarray(c) for c in chans], axis=-1)
    alpha = np.clip(big[..., 3], 0, 255)
    rgb = np.where(alpha[..., None] > 0, big[..., :3] * 255.0 / np.maximum(alpha[..., None], 1e-3), 0)
    out = np.concatenate([np.clip(rgb, 0, 255), alpha[..., None]], axis=-1)
    return Image.fromarray(out.round().astype(np.uint8), "RGBA")


def make(hash_, icons):
    src_path = os.path.join(DUMP, hash_ + ".tga")
    if not os.path.exists(src_path):
        sys.exit("%s is missing: run the game with PSO_TEXDUMP=1 (menus and the field)" % src_path)
    src = Image.open(src_path).convert("RGBA")
    a = np.asarray(src).astype(int)
    for (_, x, y, w, h, *mode) in icons:  # clear the GameCube buttons before scaling, so none bleeds in
        if mode == ["cover"]:  # the median of the panel just outside the box, without light grey
            ring = np.concatenate([a[y - 2, x - 2:x + w + 2], a[y + h + 1, x - 2:x + w + 2],
                                   a[y - 2:y + h + 2, x - 2], a[y - 2:y + h + 2, x + w + 1]])
            ring = ring[ring[:, :3].mean(1) < 110]
            fill = tuple(int(v) for v in np.median(ring, axis=0)) if len(ring) else (0, 0, 0, 255)
            # only the old tile itself (its light grey and what that encloses), so the stripes around
            # it stay
            box = a[y - 1:y + h + 1, x - 1:x + w + 1]
            light = (box[..., :3].mean(-1) > 110) & (box[..., 3] > 100)
            tile = ndimage.binary_dilation(ndimage.binary_fill_holes(light))
            px = src.load()
            for ty, tx in zip(*np.nonzero(tile)):
                px[x - 1 + int(tx), y - 1 + int(ty)] = fill
        else:
            src.paste((0, 0, 0, 0), (x, y, x + w, y + h))
    out = upscale(src, SCALE)
    for (kind, x, y, w, h, *_) in icons:
        size = min(w, h) * SCALE
        ic = icon(kind, size)
        out.alpha_composite(ic, (x * SCALE + (w * SCALE - size) // 2, y * SCALE + (h * SCALE - size) // 2))
    os.makedirs(OUT_DIR, exist_ok=True)
    path = os.path.join(OUT_DIR, hash_ + ".tga")
    # 32-bit TGA, top-left origin (what the runtime's loader expects)
    w, h = out.size
    hdr = bytes([0, 0, 2, 0, 0, 0, 0, 0, 0, 0, 0, 0, w & 255, w >> 8, h & 255, h >> 8, 32, 0x28])
    r, g, b, a = out.split()
    with open(path, "wb") as f:
        f.write(hdr + Image.merge("RGBA", (b, g, r, a)).tobytes())
    out.save(os.path.join(OUT_DIR, hash_ + "_preview.png"))
    print("wrote", path)


def main():
    for hash_, icons in TEXTURES.items():
        make(hash_, icons)


if __name__ == "__main__":
    main()
