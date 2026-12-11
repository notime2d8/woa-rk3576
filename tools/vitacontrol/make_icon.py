#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
# Draws vitacontrol.ico: a white handheld on the panel's accent blue.
# Sizes up to 24 px get a plainer drawing (no d-pad, no buttons).
#   python3 make_icon.py [preview.png]
import sys
from pathlib import Path
from PIL import Image, ImageDraw

ACCENT, ACCENT_DARK, WHITE = (0x4c, 0x9a, 0xff), (0x1f, 0x5f, 0xd6), (0xff, 0xff, 0xff)
N = 1024  # drawing size, scaled down for each icon size


def draw(detail):
    grad = Image.new('RGB', (N, N))
    gd = ImageDraw.Draw(grad)
    for y in range(N):
        t = y / (N - 1)
        gd.line([(0, y), (N, y)], fill=tuple(round(a + (b - a) * t) for a, b in zip(ACCENT, ACCENT_DARK)))
    mask = Image.new('L', (N, N), 0)
    ImageDraw.Draw(mask).rounded_rectangle([16, 16, N - 16, N - 16], radius=220, fill=255)
    img = Image.new('RGBA', (N, N), (0, 0, 0, 0))
    img.paste(grad, (0, 0), mask)
    d = ImageDraw.Draw(img)
    # handheld body, then the screen cut back to the background
    bx0, bx1, by0, by1 = (96, 928, 330, 694) if detail else (70, 954, 300, 724)
    d.rounded_rectangle([bx0, by0, bx1, by1], radius=(by1 - by0) // 2 if detail else 150, fill=WHITE)
    sx0, sx1 = (330, 694) if detail else (300, 724)
    sy0, sy1 = by0 + (56 if detail else 90), by1 - (56 if detail else 90)
    screen = Image.new('L', (N, N), 0)
    ImageDraw.Draw(screen).rounded_rectangle([sx0, sy0, sx1, sy1], radius=30, fill=255)
    img.paste(grad, (0, 0), screen)
    if detail:
        cy = (by0 + by1) // 2
        cx, arm, half = 213, 62, 22             # d-pad
        d.rounded_rectangle([cx - arm, cy - half, cx + arm, cy + half], radius=10, fill=ACCENT_DARK)
        d.rounded_rectangle([cx - half, cy - arm, cx + half, cy + arm], radius=10, fill=ACCENT_DARK)
        for dx, dy in ((0, -46), (46, 0), (0, 46), (-46, 0)):   # four face buttons
            d.ellipse([811 + dx - 21, cy + dy - 21, 811 + dx + 21, cy + dy + 21], fill=ACCENT_DARK)
    return img


def main():
    here = Path(__file__).resolve().parent
    full, plain = draw(True), draw(False)
    sizes = [16, 20, 24, 32, 40, 48, 64, 256]
    frames = [(plain if s <= 24 else full).resize((s, s), Image.LANCZOS) for s in sizes]
    frames[-1].save(here / 'vitacontrol.ico', format='ICO', append_images=frames[:-1],
                    sizes=[(s, s) for s in sizes])
    if len(sys.argv) > 1:
        sheet = Image.new('RGBA', (256 + 16 + sum(s * (4 if s < 48 else 1) + 16 for s in sizes[:-1]), 288), (0x17, 0x19, 0x1e, 255))
        x = 16
        for f in [frames[-1]] + frames[:-1]:
            big = f if f.width >= 48 else f.resize((f.width * 4, f.height * 4), Image.NEAREST)
            sheet.alpha_composite(big, (x, 16)); x += big.width + 16
        sheet.save(sys.argv[1])


main()
