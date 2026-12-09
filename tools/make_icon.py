#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Draw the ATSC TV app icon and write it as a macOS .icns (PNG entries).

  make_icon.py app/AppIcon.icns [--png preview.png]

Needs Pillow.
"""
import argparse
import io
import struct

from PIL import Image, ImageDraw


def lerp(a, b, t):
    return tuple(int(round(a[i] + (b[i] - a[i]) * t)) for i in range(len(a)))


def draw(size=1024):
    S = 4  # supersampling
    W = size * S
    k = W / 1024.0
    img = Image.new("RGBA", (W, W), (0, 0, 0, 0))

    # background: rounded square with a vertical gradient (macOS icon grid: 824 px body)
    grad = Image.new("RGBA", (W, W))
    gd = ImageDraw.Draw(grad)
    top, bot = (24, 44, 96, 255), (14, 116, 178, 255)
    for y in range(W):
        gd.line([(0, y), (W, y)], fill=lerp(top, bot, y / (W - 1)))
    mask = Image.new("L", (W, W), 0)
    ImageDraw.Draw(mask).rounded_rectangle([100 * k, 100 * k, 924 * k, 924 * k], radius=185 * k, fill=255)
    img.paste(grad, (0, 0), mask)
    d = ImageDraw.Draw(img)

    # antenna
    white = (236, 242, 250, 255)
    for tip in ((392, 214), (650, 196)):
        d.line([(512 * k, 356 * k), (tip[0] * k, tip[1] * k)], fill=white, width=int(22 * k))
        r = 22 * k
        d.ellipse([tip[0] * k - r, tip[1] * k - r, tip[0] * k + r, tip[1] * k + r], fill=white)
    r = 30 * k
    d.ellipse([512 * k - r, 350 * k - r, 512 * k + r, 350 * k + r], fill=white)

    # set: light frame, dark bezel, picture of colour bars
    d.rounded_rectangle([214 * k, 350 * k, 810 * k, 776 * k], radius=70 * k, fill=white)
    d.rounded_rectangle([244 * k, 380 * k, 780 * k, 746 * k], radius=48 * k, fill=(12, 18, 32, 255))
    sx0, sy0, sx1, sy1 = 274, 410, 750, 716
    bars = [(192, 192, 192), (192, 192, 0), (0, 192, 192), (0, 192, 0), (192, 0, 192), (192, 0, 0), (0, 0, 192)]
    screen = Image.new("RGBA", (int((sx1 - sx0) * k), int((sy1 - sy0) * k)))
    sd = ImageDraw.Draw(screen)
    bw = screen.width / len(bars)
    for i, c in enumerate(bars):
        sd.rectangle([i * bw, 0, (i + 1) * bw, screen.height * 0.72], fill=c + (255,))
    # lower strip: a blue-black-white pattern like the SMPTE bars
    low = [(0, 0, 192), (12, 18, 32), (192, 0, 192), (12, 18, 32), (0, 192, 192), (12, 18, 32), (192, 192, 192)]
    for i, c in enumerate(low):
        sd.rectangle([i * bw, screen.height * 0.72, (i + 1) * bw, screen.height * 0.80], fill=c + (255,))
    sd.rectangle([0, screen.height * 0.80, screen.width, screen.height], fill=(20, 26, 40, 255))
    sd.rectangle([bw * 1.0, screen.height * 0.80, bw * 2.4, screen.height], fill=(236, 242, 250, 255))
    smask = Image.new("L", screen.size, 0)
    ImageDraw.Draw(smask).rounded_rectangle([0, 0, screen.width - 1, screen.height - 1], radius=28 * k, fill=255)
    img.paste(screen, (int(sx0 * k), int(sy0 * k)), smask)

    return img.resize((size, size), Image.LANCZOS)


def png_bytes(im):
    b = io.BytesIO()
    im.save(b, "PNG", optimize=True)
    return b.getvalue()


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("out")
    ap.add_argument("--png")
    a = ap.parse_args()
    big = draw(1024)
    if a.png:
        big.save(a.png)
    # PNG-encoded icon families (macOS 10.7+)
    entries = [("icp4", 16), ("icp5", 32), ("ic11", 32), ("ic12", 64), ("ic07", 128), ("ic13", 256),
               ("ic08", 256), ("ic14", 512), ("ic09", 512), ("ic10", 1024)]
    body = b""
    cache = {}
    for typ, px in entries:
        if px not in cache:
            cache[px] = png_bytes(big if px == 1024 else big.resize((px, px), Image.LANCZOS))
        data = cache[px]
        body += typ.encode() + struct.pack(">I", 8 + len(data)) + data
    with open(a.out, "wb") as f:
        f.write(b"icns" + struct.pack(">I", 8 + len(body)) + body)
    print("%s: %d bytes" % (a.out, 8 + len(body)))


if __name__ == "__main__":
    main()
