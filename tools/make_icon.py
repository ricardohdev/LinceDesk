"""Gera o ícone do LinceDesk (assets/icon.png e src/icon.ico) sem dependências além do Pillow."""
from PIL import Image, ImageDraw
import math
import os

S = 1024
SS = 2  # supersampling
W = S * SS


def lerp(a, b, t):
    return tuple(int(round(a[i] + (b[i] - a[i]) * t)) for i in range(3))


def rounded_mask(size, radius):
    m = Image.new("L", (size, size), 0)
    d = ImageDraw.Draw(m)
    d.rounded_rectangle((0, 0, size - 1, size - 1), radius=radius, fill=255)
    return m


# Diagonal gradient teal -> sky/blue.
c1 = (45, 212, 191)
c2 = (59, 130, 246)
grad = Image.new("RGB", (W, W))
px = grad.load()
for y in range(W):
    for x in range(W):
        t = max(0.0, min(1.0, (x + y) / (2.0 * (W - 1))))
        px[x, y] = lerp(c1, c2, t)

img = Image.new("RGBA", (W, W), (0, 0, 0, 0))
mask = rounded_mask(W, int(W * 0.225))
img.paste(grad, (0, 0), mask)

# Soft highlight at the top.
hi = Image.new("RGBA", (W, W), (0, 0, 0, 0))
hd = ImageDraw.Draw(hi)
hd.ellipse((-W * 0.25, -W * 0.75, W * 1.25, W * 0.42), fill=(255, 255, 255, 30))
hi.putalpha(Image.composite(hi.getchannel("A"), Image.new("L", (W, W), 0), mask))
img = Image.alpha_composite(img, hi)

d = ImageDraw.Draw(img)
white = (255, 255, 255, 255)
u = W / 1024.0


def rr(box, r, fill=white):
    d.rounded_rectangle([int(v * u) for v in box], radius=int(r * u), fill=fill)


# Stylized "L" made of two rounded bars.
rr((270, 214, 412, 730), 30)
rr((270, 588, 746, 730), 30)

# Broadcast dot + arcs (remote signal) in the top-right.
cx, cy = 690, 300
r_dot = 58
d.ellipse([int((cx - r_dot) * u), int((cy - r_dot) * u), int((cx + r_dot) * u), int((cy + r_dot) * u)], fill=white)
for radius, width, a0, a1 in ((118, 36, -98, 8), (196, 36, -96, 6)):
    bbox = [int((cx - radius) * u), int((cy - radius) * u), int((cx + radius) * u), int((cy + radius) * u)]
    d.arc(bbox, start=a0, end=a1, fill=white, width=int(width * u))
    # round caps
    for ang in (a0, a1):
        rad = math.radians(ang)
        px_ = cx + radius * math.cos(rad)
        py_ = cy + radius * math.sin(rad)
        cap = width / 2.0
        d.ellipse([int((px_ - cap) * u), int((py_ - cap) * u), int((px_ + cap) * u), int((py_ + cap) * u)], fill=white)

# Reapply rounded mask to trim antialias outside corners.
alpha = img.getchannel("A")
alpha = Image.composite(alpha, Image.new("L", (W, W), 0), mask)
img.putalpha(alpha)

out = img.resize((S, S), Image.LANCZOS)
root = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
assets = os.path.join(root, "assets")
os.makedirs(assets, exist_ok=True)
out.resize((256, 256), Image.LANCZOS).save(os.path.join(assets, "icon.png"))
src_dir = os.path.join(root, "src")
sizes = [16, 20, 24, 32, 40, 48, 64, 128, 256]
out.save(os.path.join(src_dir, "icon.ico"), format="ICO", sizes=[(s, s) for s in sizes])
print("ok: assets/icon.png e src/icon.ico")
