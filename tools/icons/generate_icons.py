#!/usr/bin/env python3
"""Generates the Fluent Display icon set for macOS, Windows and Android.

Usage: python3 tools/icons/generate_icons.py  (requires Pillow)
Design: neon lime (#C8FF00) wave mark with five rounded bars.
Outputs are committed:
  assets/icons/icon_app.png, icon_circle.png, icon_lime.png
  host/macos/Resources/AppIcon.icns
  client/windows/resources/icon.ico
  client/android/app/src/main/res/mipmap-*/ic_launcher*.png
"""
from __future__ import annotations

import os
import shutil
import subprocess
import sys
from pathlib import Path

from PIL import Image, ImageDraw

ROOT = Path(__file__).resolve().parents[2]
LIME = (200, 255, 0, 255)
BLACK = (0, 0, 0, 255)
CLEAR = (0, 0, 0, 0)


def draw_bars(draw: ImageDraw.ImageDraw, size: int, center_x: float, center_y: float,
              bar_w: float, gap: float, heights: list[float], color) -> None:
    """Draws 5 rounded vertical bars centered on (center_x, center_y)."""
    n = len(heights)
    total_w = n * bar_w + (n - 1) * gap
    start_x = center_x - total_w / 2
    for i, h in enumerate(heights):
        x0 = start_x + i * (bar_w + gap)
        y0 = center_y - h / 2
        draw.rounded_rectangle([x0, y0, x0 + bar_w, y0 + h], radius=bar_w / 2, fill=color)


def render_app_icon(size: int) -> Image.Image:
    """Rounded lime tile with black bars on a transparent background (macOS/Windows/Android legacy)."""
    ss = 4
    s = size * ss
    img = Image.new("RGBA", (s, s), CLEAR)
    d = ImageDraw.Draw(img)
    margin = s * 0.07
    radius = s * 0.22
    d.rounded_rectangle([margin, margin, s - margin, s - margin], radius=radius, fill=LIME)
    draw_bars(d, s, s / 2, s / 2,
              bar_w=s * 0.088, gap=s * 0.045,
              heights=[s * 0.24, s * 0.38, s * 0.52, s * 0.38, s * 0.24], color=BLACK)
    return img.resize((size, size), Image.LANCZOS)


def render_circle_icon(size: int) -> Image.Image:
    """Black square with lime ring and lime bars (brand/readme icon)."""
    ss = 4
    s = size * ss
    img = Image.new("RGBA", (s, s), BLACK)
    d = ImageDraw.Draw(img)
    ring = s * 0.022
    margin = s * 0.115
    d.ellipse([margin, margin, s - margin, s - margin], outline=LIME, width=int(ring))
    draw_bars(d, s, s / 2, s / 2,
              bar_w=s * 0.052, gap=s * 0.027,
              heights=[s * 0.15, s * 0.23, s * 0.31, s * 0.23, s * 0.15], color=LIME)
    return img.resize((size, size), Image.LANCZOS)


def render_lime_square(size: int) -> Image.Image:
    """Full-bleed lime square with black bars (launcher/splash style)."""
    ss = 4
    s = size * ss
    img = Image.new("RGBA", (s, s), LIME)
    d = ImageDraw.Draw(img)
    draw_bars(d, s, s / 2, s / 2,
              bar_w=s * 0.092, gap=s * 0.045,
              heights=[s * 0.30, s * 0.46, s * 0.62, s * 0.46, s * 0.30], color=BLACK)
    return img.resize((size, size), Image.LANCZOS)


def render_adaptive_foreground(size: int) -> Image.Image:
    """Transparent foreground for the Android adaptive icon (black bars in the safe zone)."""
    ss = 4
    s = size * ss
    img = Image.new("RGBA", (s, s), CLEAR)
    d = ImageDraw.Draw(img)
    draw_bars(d, s, s / 2, s / 2,
              bar_w=s * 0.075, gap=s * 0.034,
              heights=[s * 0.20, s * 0.30, s * 0.40, s * 0.30, s * 0.20], color=BLACK)
    return img.resize((size, size), Image.LANCZOS)


def write_png(img: Image.Image, path: Path) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    img.save(path, "PNG")


def build_macos_icns() -> None:
    resources = ROOT / "host/macos/Resources"
    iconset = resources / "AppIcon.iconset"
    if iconset.exists():
        shutil.rmtree(iconset)
    iconset.mkdir(parents=True)
    specs = [(16, "icon_16x16.png"), (32, "icon_16x16@2x.png"), (32, "icon_32x32.png"),
             (64, "icon_32x32@2x.png"), (128, "icon_128x128.png"), (256, "icon_128x128@2x.png"),
             (256, "icon_256x256.png"), (512, "icon_256x256@2x.png"), (512, "icon_512x512.png"),
             (1024, "icon_512x512@2x.png")]
    for size, name in specs:
        render_app_icon(size).save(iconset / name, "PNG")
    if sys.platform == "darwin" and shutil.which("iconutil"):
        subprocess.run(["iconutil", "-c", "icns", str(iconset), "-o", str(resources / "AppIcon.icns")], check=True)
    for child in iconset.iterdir():
        child.unlink()
    iconset.rmdir()


def build_windows_ico() -> None:
    out = ROOT / "client/windows/resources/icon.ico"
    out.parent.mkdir(parents=True, exist_ok=True)
    base = render_app_icon(256)
    base.save(out, format="ICO", sizes=[(16, 16), (24, 24), (32, 32), (48, 48), (64, 64), (128, 128), (256, 256)])


def build_android() -> None:
    res = ROOT / "client/android/app/src/main/res"
    densities = [("mdpi", 1.0), ("hdpi", 1.5), ("xhdpi", 2.0), ("xxhdpi", 3.0), ("xxxhdpi", 4.0)]
    for name, scale in densities:
        folder = res / f"mipmap-{name}"
        write_png(render_app_icon(int(48 * scale)), folder / "ic_launcher.png")
        write_png(render_app_icon(int(48 * scale)), folder / "ic_launcher_round.png")
        write_png(render_adaptive_foreground(int(108 * scale)), folder / "ic_launcher_foreground.png")


def main() -> None:
    assets = ROOT / "assets/icons"
    write_png(render_app_icon(1024), assets / "icon_app.png")
    write_png(render_circle_icon(1024), assets / "icon_circle.png")
    write_png(render_lime_square(1024), assets / "icon_lime.png")
    build_macos_icns()
    build_windows_ico()
    build_android()
    print("Icons generated.")


if __name__ == "__main__":
    main()
