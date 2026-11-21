"""make_icon.py: the port's icon - a big "35" on a starburst - drawn here, written to docs/icon (icon_1024.png, icon.ico
for the .exe, icon.icns for the Mac app) and android/app/src/main/res/mipmap-*/ic_launcher.png.

An original drawing (no game art): the numerals in Baloo 2 SemiBold (third_party/fonts, OFL), outlined thickly; the
colours after the game's menus - red, a yellow starburst, dark brown outlines. Run from the repo root:
    py -3 tools/make_icon.py
"""
import math
import os

from PIL import Image, ImageDraw, ImageFilter, ImageFont

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
FONT = os.path.join(ROOT, 'third_party', 'fonts', 'Baloo2', 'Baloo2-SemiBold.ttf')
S = 4096  # drawn 4x, scaled down
OUTLINE = (58, 22, 8)


def lerp(a, b, t):
    return tuple(int(a[i] + (b[i] - a[i]) * t) for i in range(len(a)))


def rounded_square(size, inset, radius):
    m = Image.new('L', (size, size), 0)
    ImageDraw.Draw(m).rounded_rectangle([inset, inset, size - inset, size - inset], radius=radius, fill=255)
    return m


def draw():
    img = Image.new('RGBA', (S, S), (0, 0, 0, 0))
    inset, radius = int(S * 0.098), int(S * 0.2)
    # the tile: red, lighter toward the top left
    bg = Image.new('RGBA', (S, S))
    px = bg.load()
    top, bottom = (238, 64, 44), (150, 22, 16)
    grad = Image.new('RGBA', (1, 256))
    for y in range(256):
        grad.putpixel((0, y), lerp(top, bottom, y / 255) + (255,))
    bg = grad.resize((S, S), Image.BILINEAR)
    glow = Image.new('L', (S, S), 0)
    ImageDraw.Draw(glow).ellipse([int(S * 0.15), int(S * 0.1), int(S * 0.85), int(S * 0.8)], fill=110)
    glow = glow.filter(ImageFilter.GaussianBlur(S * 0.08))
    bg = Image.composite(Image.new('RGBA', (S, S), (255, 120, 80, 255)), bg, glow)
    img.paste(bg, (0, 0), rounded_square(S, inset, radius))
    # the starburst: 20 points, yellow, outlined
    cx, cy, ro, ri, n = S / 2, S * 0.5, S * 0.37, S * 0.31, 20
    pts = []
    for i in range(2 * n):
        a = math.pi * i / n - math.pi / 2
        r = ro if i % 2 == 0 else ri
        pts.append((cx + r * math.cos(a), cy + r * math.sin(a)))
    d = ImageDraw.Draw(img)
    d.polygon(pts, fill=OUTLINE)
    inner = [(cx + (x - cx) * 0.95, cy + (y - cy) * 0.95) for x, y in pts]
    d.polygon(inner, fill=(255, 214, 40, 255))
    star_glow = Image.new('L', (S, S), 0)
    ImageDraw.Draw(star_glow).ellipse([cx - ri * 0.75, cy - ri * 0.85, cx + ri * 0.55, cy + ri * 0.35], fill=120)
    star_glow = star_glow.filter(ImageFilter.GaussianBlur(S * 0.05))
    star_mask = Image.new('L', (S, S), 0)
    ImageDraw.Draw(star_mask).polygon(inner, fill=255)
    hi = Image.new('RGBA', (S, S), (255, 248, 190, 255))
    img = Image.composite(hi, img, Image.composite(star_glow, Image.new('L', (S, S), 0), star_mask))
    # "35": white, a thick dark outline, a drop shadow
    font = ImageFont.truetype(FONT, int(S * 0.5))
    text = '35'
    box = ImageDraw.Draw(img).textbbox((0, 0), text, font=font, stroke_width=int(S * 0.03))
    tw, th = box[2] - box[0], box[3] - box[1]
    tx, ty = cx - tw / 2 - box[0], cy - th / 2 - box[1] + S * 0.005
    shadow = Image.new('L', (S, S), 0)
    ImageDraw.Draw(shadow).text((tx + S * 0.02, ty + S * 0.03), text, font=font, fill=150, stroke_width=int(S * 0.03),
                                stroke_fill=150)
    shadow = shadow.filter(ImageFilter.GaussianBlur(S * 0.012))
    img = Image.composite(Image.new('RGBA', (S, S), (60, 10, 0, 255)), img, shadow)
    d = ImageDraw.Draw(img)
    d.text((tx, ty), text, font=font, fill=(255, 255, 255, 255), stroke_width=int(S * 0.03), stroke_fill=OUTLINE)
    # a light edge on the tile
    edge = rounded_square(S, inset, radius)
    edge_in = rounded_square(S, inset + int(S * 0.008), radius - int(S * 0.008))
    ring = Image.new('L', (S, S), 0)
    ring.paste(edge, (0, 0))
    ring = Image.composite(Image.new('L', (S, S), 0), ring, edge_in)
    img = Image.composite(Image.new('RGBA', (S, S), (110, 20, 10, 255)), img, ring)
    return img.resize((1024, 1024), Image.LANCZOS)


def main():
    icon = draw()
    out = os.path.join(ROOT, 'docs', 'icon')
    icon.save(os.path.join(out, 'icon_1024.png'))
    icon.save(os.path.join(out, 'icon.ico'), sizes=[(16, 16), (24, 24), (32, 32), (48, 48), (64, 64), (128, 128), (256, 256)])
    icon.save(os.path.join(out, 'icon.icns'))
    for name, size in (('mdpi', 48), ('hdpi', 72), ('xhdpi', 96), ('xxhdpi', 144), ('xxxhdpi', 192)):
        p = os.path.join(ROOT, 'android', 'app', 'src', 'main', 'res', 'mipmap-' + name, 'ic_launcher.png')
        if os.path.isdir(os.path.dirname(p)):
            icon.resize((size, size), Image.LANCZOS).save(p)
    print('written: docs/icon/icon_1024.png, icon.ico, icon.icns, android mipmaps')


if __name__ == '__main__':
    main()
