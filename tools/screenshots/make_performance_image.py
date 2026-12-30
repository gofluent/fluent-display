#!/usr/bin/env python3
"""Generates docs/screenshots/performance.png (measured CPU/memory/latency overview).

Usage: python3 tools/screenshots/make_performance_image.py [output.png]  (requires Pillow)
All numbers are from docs/resources.md and docs/benchmarks.md.
"""
from __future__ import annotations

import sys
from pathlib import Path
from PIL import Image, ImageDraw, ImageFont

ROOT = Path(__file__).resolve().parents[2]
W, H = 1600, 1000
LIME = (200, 255, 0)
WHITE = (238, 242, 248)
GREY = (150, 160, 178)
CARD = (16, 20, 29)
BORDER = (44, 50, 66)
BG = (10, 12, 18)


def font(size: int, bold: bool = False):
    candidates = [
        "/System/Library/Fonts/SFNS.ttf",
        "/System/Library/Fonts/Helvetica.ttc",
        "/System/Library/Fonts/Supplemental/Arial Bold.ttf" if bold else "/System/Library/Fonts/Supplemental/Arial.ttf",
        "/System/Library/Fonts/Supplemental/Arial.ttf",
    ]
    for p in candidates:
        try:
            return ImageFont.truetype(p, size)
        except Exception:
            pass
    return ImageFont.load_default()


def main() -> None:
    out = Path(sys.argv[1]) if len(sys.argv) > 1 else ROOT / "docs/screenshots/performance.png"
    img = Image.new("RGB", (W, H), BG)
    d = ImageDraw.Draw(img)

    # Header with logo icon.
    try:
        icon = Image.open(ROOT / "assets/icons/icon_circle.png").convert("RGBA").resize((104, 104), Image.LANCZOS)
        img.paste(icon, (56, 34), icon)
    except Exception:
        pass
    d.text((182, 44), "FLUENT DISPLAY", font=font(46), fill=WHITE)
    d.text((184, 100), "Measured performance & resource usage  ·  2 × 720p60 H.264  ·  local network", font=font(22), fill=LIME)

    x0, y0, gap = 56, 168, 28
    cw = (W - x0 * 2 - gap * 2) // 3
    ch = 770

    def card(index: int, title: str) -> tuple[int, int]:
        cx = x0 + index * (cw + gap)
        d.rounded_rectangle([cx, y0, cx + cw, y0 + ch], radius=22, fill=CARD, outline=BORDER, width=2)
        d.text((cx + 28, y0 + 24), title, font=font(20), fill=LIME)
        d.line([cx + 28, y0 + 58, cx + cw - 28, y0 + 58], fill=BORDER, width=1)
        return cx, y0

    def stat(cx: int, y: int, label: str, value: str, sub: str = "", value_color=WHITE) -> int:
        d.text((cx + 28, y), label, font=font(17), fill=GREY)
        vf = font(42)
        vw = d.textlength(value, font=vf)
        d.text((cx + cw - 28 - vw, y - 8), value, font=vf, fill=value_color)
        if sub:
            d.text((cx + 28, y + 30), sub, font=font(15), fill=GREY)
            return y + 66
        return y + 58

    def bar(cx: int, y: int, label: str, fraction: float, value: str, color=LIME) -> None:
        d.text((cx + 28, y), label, font=font(15), fill=WHITE)
        vf = font(15)
        vw = d.textlength(value, font=vf)
        d.text((cx + cw - 28 - vw, y), value, font=vf, fill=color)
        bx0, bx1 = cx + 28, cx + cw - 28
        by = y + 28
        d.rounded_rectangle([bx0, by, bx1, by + 12], radius=6, fill=(30, 36, 48))
        d.rounded_rectangle([bx0, by, bx0 + max(14, int((bx1 - bx0) * max(0.0, min(1.0, fraction)))), by + 12], radius=6, fill=color)

    # Card 1: host resources.
    cx, cy = card(0, "HOST RESOURCES  ·  macOS M5")
    y = cy + 84
    y = stat(cx, y, "Host CPU (active motion)", "9.6 %", "2.0 % with static desktop", LIME)
    y = stat(cx, y, "Host memory (phys_footprint)", "24.6 MB", "~85 MB RSS incl. shared caches")
    y = stat(cx, y, "VideoToolbox hardware encoder", "45 MB", "~11 % CPU while encoding", WHITE)
    y += 12
    d.text((cx + 28, y), "CPU split (active)", font=font(16), fill=LIME)
    y += 34
    bar(cx, y, "Host process", 0.47, "9.6 %")
    y += 62
    bar(cx, y, "VTEncoderXPCService", 0.54, "10.9 %", (140, 200, 255))
    y += 78
    d.text((cx + 28, y), "Hardware encoding only — no software fallback.", font=font(15), fill=GREY)
    d.text((cx + 28, y + 24), "Each client gets its own virtual display, capture", font=font(15), fill=GREY)
    d.text((cx + 28, y + 46), "and hardware encoder (scales linearly).", font=font(15), fill=GREY)

    # Card 2: client latency.
    cx, cy = card(1, "CLIENT LATENCY  ·  input → photon")
    y = cy + 84
    y = stat(cx, y, "Windows (Intel Iris Xe, DXVA)", "1.2 ms", "decode 0.4 ms · render 0.5 ms", LIME)
    y = stat(cx, y, "Android tablet (MediaTek hardware)", "15.9 ms", "decode 13.8 ms · render 2.2 ms", LIME)
    y += 8
    bar(cx, y, "Windows input-to-photon", 0.02, "1.2 ms")
    y += 62
    bar(cx, y, "Android input-to-photon", 0.75, "15.9 ms", (140, 200, 255))
    y += 74
    y = stat(cx, y, "Packet loss (both clients)", "0.00 %", "local network, 720p60 H.264")
    y = stat(cx, y, "Stream FPS in active bursts", "57–58 fps", "Windows 59.8 fps · Android 55–57 fps")
    d.text((cx + 28, cy + ch - 44), "Client-side measurements (RTP receive → Present).", font=font(14), fill=GREY)

    # Card 3: throughput / self-test.
    cx, cy = card(2, "THROUGHPUT  ·  host & self-test")
    y = cy + 84
    y = stat(cx, y, "Aggregate stream rate (2 clients)", "57.5 fps", "0.00 % packet loss · 5–15 ms RTT", LIME)
    y = stat(cx, y, "Test-pattern bitrate", "3.5 Mbps", "12–20 Mbps cap per 720p60 client")
    y += 12
    d.text((cx + 28, y), "Host self-test (virtual display → capture → encode → decode)", font=font(15), fill=LIME)
    y += 34
    y = stat(cx, y, "1080p60 H.264", "57.1 fps", "encode 4.7 ms · capture 4.25 ms")
    y = stat(cx, y, "720p60 H.264", "57.5 fps", "encode 4.4 ms · capture 5.65 ms")
    y = stat(cx, y, "Hardware encode + decode", "0 errors", "120–152 frames captured/encoded/decoded")

    # Footer.
    d.text((x0, H - 40), "MacBook Pro 14-inch (Apple M5, 32 GB, macOS 27.3.1)  ·  Lenovo Android tablet (Android 15)  ·  Intel laptop (Windows 11, Intel i5-1335U)",
           font=font(15), fill=GREY)

    out.parent.mkdir(parents=True, exist_ok=True)
    img.save(out)
    print(f"wrote {out}")


if __name__ == "__main__":
    main()
