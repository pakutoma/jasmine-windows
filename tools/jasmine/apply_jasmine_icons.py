#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""Applies a Jasmine source SVG icon and its 512x512 master PNG render to all
Jasmine Windows & GUI icon assets:
  - src/data/images/icon.svg
  - src/data/images/product_icon_32bpp-128.png
  - src/data/images/win/product_icon.ico
  - src/data/images/win/product_icon_langbar.ico
  - src/data/images/win/candidate_window_logo_PBGRA32_{100,125,150,200}.bmp
"""

import argparse
import os
import shutil
import struct
from PIL import Image, ImageDraw, ImageFont


def make_rounded_icon(src_512: Image.Image, crop_margin: int = 44, radius_ratio: float = 0.22) -> Image.Image:
    w, h = src_512.size
    cropped = src_512.crop((crop_margin, crop_margin, w - crop_margin, h - crop_margin)).convert("RGBA")
    # Supersample rounded mask for smooth antialiased corners.
    hi = cropped.resize((512, 512), Image.Resampling.LANCZOS)
    mask = Image.new("L", (512, 512), 0)
    draw = ImageDraw.Draw(mask)
    r = int(512 * radius_ratio)
    draw.rounded_rectangle((0, 0, 511, 511), radius=r, fill=255)
    out = Image.new("RGBA", (512, 512), (0, 0, 0, 0))
    out.paste(hi, (0, 0), mask)
    return out


def save_pbgra32_bmp(img: Image.Image, dest_path: str) -> None:
    rgba = img.convert("RGBA")
    width, height = rgba.size
    pixel_data_bytes = width * height * 4
    header = struct.pack(
        "<HIHHIIiiHHIIiiII",
        0x4D42,                # 'BM'
        54 + pixel_data_bytes, # file_size
        0, 0,                  # reserved1, reserved2
        54,                    # pixel_data_offset
        40,                    # header_size
        width,
        height,
        1,                     # num_planes
        32,                    # bit_count
        0,                     # compression (BI_RGB)
        pixel_data_bytes,      # pixel_data_size
        0, 0,                  # pixel_per_meter_x/y
        0, 0,                  # num_palette, important_color
    )
    assert len(header) == 54
    px = rgba.load()
    buf = bytearray(header)
    for y in range(height - 1, -1, -1):
        for x in range(width):
            r, g, b, a = px[x, y]
            buf.append(int(b * a / 255.0))
            buf.append(int(g * a / 255.0))
            buf.append(int(r * a / 255.0))
            buf.append(a)
    with open(dest_path, "wb") as f:
        f.write(buf)


def make_candidate_logo(rounded_icon: Image.Image, height: int) -> Image.Image:
    # Render at 4x supersampling and size width dynamically so "Jasmine" never clips.
    scale = 4
    H = height * scale
    icon_sz = int(H * 0.76)
    ix = int(H * 0.14)
    iy = (H - icon_sz) // 2
    gap = int(H * 0.16)
    right_pad = int(H * 0.22)

    font = None
    for fpath in [
        r"C:\Windows\Fonts\segoeuib.ttf",
        r"C:\Windows\Fonts\segoeui.ttf",
        r"C:\Windows\Fonts\arialbd.ttf",
    ]:
        if os.path.isfile(fpath):
            font = ImageFont.truetype(fpath, int(H * 0.56))
            break
    if font is None:
        font = ImageFont.load_default()

    probe = ImageDraw.Draw(Image.new("RGBA", (1, 1)))
    bbox = probe.textbbox((0, 0), "Jasmine", font=font)
    tw = bbox[2] - bbox[0]
    th = bbox[3] - bbox[1]

    W = ix + icon_sz + gap + tw + right_pad
    width = max(height * 3, (W + scale - 1) // scale)
    W = width * scale

    canvas = Image.new("RGBA", (W, H), (0, 0, 0, 0))
    icon_img = rounded_icon.resize((icon_sz, icon_sz), Image.Resampling.LANCZOS)
    canvas.alpha_composite(icon_img, (ix, iy))

    draw = ImageDraw.Draw(canvas)
    tx = ix + icon_sz + gap - bbox[0]
    ty = (H - th) // 2 - bbox[1]
    draw.text((tx, ty), "Jasmine", fill=(45, 106, 79, 240), font=font)
    return canvas.resize((width, height), Image.Resampling.LANCZOS)


def main() -> None:
    ap = argparse.ArgumentParser(
        description="Generate Jasmine Windows & GUI icon assets from source SVG and 512x512 PNG."
    )
    ap.add_argument("--src-svg", required=True, help="Path to source jasmine_icon.svg")
    ap.add_argument("--src-png", required=True, help="Path to source 512x512 master PNG")
    args = ap.parse_args()

    repo = os.path.abspath(os.path.join(os.path.dirname(__file__), "..", ".."))
    src_svg = os.path.abspath(args.src_svg)
    src_png = os.path.abspath(args.src_png)

    if not os.path.isfile(src_svg):
        raise FileNotFoundError(f"Missing source SVG: {src_svg}")
    if not os.path.isfile(src_png):
        raise FileNotFoundError(f"Missing source PNG: {src_png}")

    shutil.copyfile(src_svg, os.path.join(repo, "src", "data", "images", "icon.svg"))

    master = Image.open(src_png).convert("RGBA")
    rounded = make_rounded_icon(master)

    # 128x128 PNG for GUI / About dialog
    rounded.resize((128, 128), Image.Resampling.LANCZOS).save(
        os.path.join(repo, "src", "data", "images", "product_icon_32bpp-128.png")
    )

    # Multi-size ICOs matching official Mozc product_icon.ico sizes
    ico_sizes = [(16, 16), (20, 20), (24, 24), (32, 32), (48, 48), (64, 64), (128, 128), (256, 256)]
    for name in ["product_icon.ico", "product_icon_langbar.ico"]:
        dst = os.path.join(repo, "src", "data", "images", "win", name)
        rounded.save(dst, format="ICO", sizes=ico_sizes)
        print(f"Wrote {dst} ({os.path.getsize(dst)} bytes)")

    # Candidate window bottom-right logos (exact Mozc DPI heights, auto-fitted width)
    logo_specs = [
        ("candidate_window_logo_PBGRA32_100.bmp", 19),
        ("candidate_window_logo_PBGRA32_125.bmp", 24),
        ("candidate_window_logo_PBGRA32_150.bmp", 29),
        ("candidate_window_logo_PBGRA32_200.bmp", 38),
    ]
    for name, h in logo_specs:
        dst = os.path.join(repo, "src", "data", "images", "win", name)
        logo = make_candidate_logo(rounded, h)
        save_pbgra32_bmp(logo, dst)
        print(f"Wrote {dst} ({logo.size[0]}x{logo.size[1]}, {os.path.getsize(dst)} bytes)")


if __name__ == "__main__":
    main()
