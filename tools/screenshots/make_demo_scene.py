#!/usr/bin/env python3
"""Generates the clean demo desktop image used for documentation screenshots.

Usage: python3 tools/screenshots/make_demo_scene.py [output.png]
Requires Pillow. The image is shown full-screen on a virtual display and streamed
to the Android client; screenshots in docs/screenshots are real captures of that.
"""
from __future__ import annotations

import sys
from pathlib import Path
from PIL import Image, ImageDraw, ImageFilter, ImageFont

W, H = 1280, 720
ROOT = Path(__file__).resolve().parents[2]


def font(size: int, bold: bool = False):
    candidates = [
        "/System/Library/Fonts/SFNS.ttf",
        "/System/Library/Fonts/Helvetica.ttc",
        "/System/Library/Fonts/Supplemental/Arial.ttf",
        "/System/Library/Fonts/Supplemental/Arial Bold.ttf" if bold else "/System/Library/Fonts/Supplemental/Arial.ttf",
    ]
    for path in candidates:
        try:
            return ImageFont.truetype(path, size)
        except Exception:
            continue
    return ImageFont.load_default()


def gradient(size, top, bottom):
    img = Image.new("RGB", size)
    px = img.load()
    for y in range(size[1]):
        t = y / max(1, size[1] - 1)
        c = tuple(int(top[i] + (bottom[i] - top[i]) * t) for i in range(3))
        for x in range(size[0]):
            px[x, y] = c
    return img


def rounded(draw, box, radius, fill=None, outline=None, width=1):
    draw.rounded_rectangle(box, radius=radius, fill=fill, outline=outline, width=width)


def main() -> None:
    out = Path(sys.argv[1]) if len(sys.argv) > 1 else ROOT / "docs/screenshots/demo-scene.png"
    out.parent.mkdir(parents=True, exist_ok=True)

    img = gradient((W, H), (10, 13, 20), (20, 16, 32)).convert("RGBA")
    # Ambient neon glows.
    glow = Image.new("RGBA", (W, H), (0, 0, 0, 0))
    gd = ImageDraw.Draw(glow)
    gd.ellipse([-200, -260, 620, 420], fill=(200, 255, 0, 60))
    gd.ellipse([760, 380, 1560, 1120], fill=(120, 80, 255, 70))
    glow = glow.filter(ImageFilter.GaussianBlur(140))
    img = Image.alpha_composite(img, glow).convert("RGB")
    d = ImageDraw.Draw(img)

    # (The real macOS menu bar is visible above the window in the captured scene.)

    # Sidebar window (file tree).
    rounded(d, [28, 58, 300, 560], 14, fill=(18, 22, 32), outline=(48, 54, 70), width=1)
    d.text((46, 74), "PROJECT", font=font(10, True), fill=(120, 130, 150))
    items = ["src", "  host.swift", "  capture.swift", "  encoder.swift", "  network.swift", "  protocol.swift",
             "tests", "  rtp_tests.swift", "docs", "  protocol.md", "scripts", "  build-dmg.sh"]
    y = 98
    for i, item in enumerate(items):
        active = item.strip() == "encoder.swift"
        if active:
            rounded(d, [38, y - 4, 290, y + 18], 6, fill=(38, 48, 52))
        color = (200, 255, 0) if active else ((215, 220, 230) if item.endswith(".swift") else (140, 150, 165))
        d.text((46, y), item, font=font(12, active), fill=color)
        y += 24

    # Editor window.
    ex0, ey0, ex1, ey1 = 328, 58, 900, 452
    rounded(d, [ex0, ey0, ex1, ey1], 14, fill=(16, 20, 28), outline=(48, 54, 70), width=1)
    d.rectangle([ex0, ey0, ex1, ey0 + 34], fill=(22, 26, 36))
    for i, c in enumerate([(255, 95, 86), (255, 189, 46), (39, 201, 63)]):
        d.ellipse([ex0 + 16 + i * 18, ey0 + 11, ex0 + 28 + i * 18, ey0 + 23], fill=c)
    d.text((ex0 + 86, ey0 + 9), "stream.swift", font=font(12), fill=(170, 180, 195))

    code = [
        ("// Fluent Display – low latency pipeline", (110, 118, 135)),
        ("let display = VirtualDisplay(config: .hd720p60)", (215, 220, 230)),
        ("let capture = ScreenCaptureSession(display: display.id)", (215, 220, 230)),
        ("let encoder = VideoEncoder(codec: .h264, realtime: true)", (200, 255, 0)),
        ("encoder.bitrate = 12_000", (140, 200, 255)),
        ("for frame in capture.frames {", (215, 220, 230)),
        ("    encoder.encode(frame)", (215, 220, 230)),
        ("}", (215, 220, 230)),
        ("", (0, 0, 0)),
        ("rtp.packetize(accessUnit: encoder.output, maxPacket: 1400)", (230, 180, 120)),
        ("udp.send(rtp.packets, to: client.endpoint)", (230, 180, 120)),
        ("", (0, 0, 0)),
        ("// 1280x720 @ 60 fps · 12–20 Mbps · hardware H.264", (110, 118, 135)),
        ("// input-to-photon ≈ 1 ms (client side)", (110, 118, 135)),
    ]
    cy = ey0 + 56
    for i, (line, color) in enumerate(code):
        d.text((ex0 + 54, cy), f"{i + 1:>2}", font=font(11), fill=(70, 78, 95))
        d.text((ex0 + 92, cy), line, font=font(12), fill=color)
        cy += 23

    # Terminal window.
    tx0, ty0, tx1, ty1 = 356, 476, 900, 650
    rounded(d, [tx0, ty0, tx1, ty1], 14, fill=(10, 12, 18), outline=(48, 54, 70), width=1)
    d.text((tx0 + 18, ty0 + 14), "zsh — fluent-display", font=font(11), fill=(130, 140, 155))
    lines = [
        ("$ swift run fluent-display-cli --self-test --width 1280 --height 720", (215, 220, 230)),
        ("frames captured: 120  encoded: 120  decoded: 120  hardware=true", (200, 255, 0)),
        ("stream fps: 58.4   encode: 4.4 ms   decode errors: 0", (140, 200, 255)),
        ("SELF-TEST: PASS", (200, 255, 0)),
        ("$ ", (215, 220, 230)),
    ]
    ly = ty0 + 44
    for line, color in lines:
        d.text((tx0 + 18, ly), line, font=font(11), fill=color)
        ly += 23

    # Right panel: performance card.
    rx0, ry0, rx1, ry1 = 930, 58, 1252, 650
    rounded(d, [rx0, ry0, rx1, ry1], 14, fill=(16, 20, 28), outline=(48, 54, 70), width=1)
    d.text((rx0 + 20, ry0 + 18), "PERFORMANCE", font=font(11, True), fill=(120, 130, 150))
    stats = [("Resolution", "1280 × 720"), ("Refresh", "60 Hz"), ("Codec", "H.264 (HW)"),
             ("Bitrate", "18.4 Mbps"), ("Decode", "0.4 ms"), ("Render", "0.5 ms"),
             ("Input → photon", "1.2 ms"), ("Packet loss", "0.00 %")]
    sy = ry0 + 52
    for label, value in stats:
        d.text((rx0 + 20, sy), label, font=font(11), fill=(140, 150, 165))
        vf = font(13, True)
        tw = d.textlength(value, font=vf)
        d.text((rx1 - 20 - tw, sy - 2), value, font=vf, fill=(230, 235, 240))
        sy += 40
    # Latency bar chart.
    d.text((rx0 + 20, sy + 6), "FRAME PIPELINE", font=font(10, True), fill=(120, 130, 150))
    bars = [("Capture", 0.24, (200, 255, 0)), ("Encode", 0.28, (200, 255, 0)), ("Network", 0.18, (140, 200, 255)),
            ("Decode", 0.20, (140, 200, 255)), ("Render", 0.10, (190, 150, 255))]
    by = sy + 30
    for name, frac, color in bars:
        d.text((rx0 + 20, by - 2), name, font=font(10), fill=(150, 160, 175))
        rounded(d, [rx0 + 92, by + 2, rx1 - 24, by + 10], 4, fill=(32, 38, 50))
        rounded(d, [rx0 + 92, by + 2, rx0 + 92 + int((rx1 - 24 - rx0 - 92) * frac * 2.1), by + 10], 4, fill=color)
        by += 24

    # Dock-like pill at bottom.
    rounded(d, [520, 674, 760, 702], 14, fill=(24, 28, 38), outline=(52, 58, 74), width=1)
    for i, c in enumerate([(200, 255, 0), (140, 200, 255), (190, 150, 255), (230, 180, 120), (220, 225, 235)]):
        d.rounded_rectangle([542 + i * 40, 681, 570 + i * 40, 695], radius=6, fill=c)

    img.save(out)
    print(f"wrote {out}")


if __name__ == "__main__":
    main()
