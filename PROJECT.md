# Fluent Display – Project Overview

Fluent Display is a native, local, free second-display solution: a macOS host creates a real extended display, captures and encodes it with Apple hardware, and streams it over the local network to a Windows client that hardware-decodes and renders it with minimal latency.

## Goals (from the product specification)

- 1280×720@30 minimum, 2560×1440@60 target, dynamic 5–50 Mbps, Ethernet < 50 ms (target 10–25 ms), Wi-Fi < 80 ms (target 20–40 ms).
- Hardware video encode (VideoToolbox) and decode (Media Foundation/DXVA).
- Minimal copies, minimal CPU/GPU/memory, no browser/Electron.
- Extended desktop (not mirroring), optional mirroring, configurable resolution/refresh/HiDPI, auto create on connect, auto remove on disconnect.
- Local network only, discovery via mDNS, PIN pairing + trusted devices (Phase 4), no telemetry.
- Native macOS menu-bar UI, native Windows UI, quality profiles, real performance overlay.

## Architecture decisions

| Decision | Choice | Reason |
|---|---|---|
| Virtual display | Private `CGVirtualDisplay` via isolated ObjC bridge | Only API that creates a real extended display in macOS without kernel extensions or lowering SIP. |
| Capture | ScreenCaptureKit, NV12 (`420v`) with BGRA fallback | Zero-copy CVPixelBuffer path into VideoToolbox; fallback when NV12 is refused. |
| Encode | VideoToolbox VTCompressionSession, hardware required | Apple Silicon hardware H.264/HEVC; realtime, no frame reordering, low latency. |
| Video transport | RTP/AVP over UDP, RFC 6184 (H.264) + RFC 7798 (HEVC) single NAL/FU | Standard packetization; no retransmission of late frames. Parameter sets repeated before every keyframe. |
| Control | TCP, 4-byte length + JSON, port 47800 | Simple, reliable, debuggable; TLS 1.3 in Phase 4. |
| Adaptive bitrate | Host-side AIMD driven by client feedback | Avoids oscillation: −15 % on loss>3 %/RTT spike, −8 % on loss>1 %, +5 %/s after 3 s stable. |
| Windows decode | Media Foundation MFT + D3D11 device manager (DXVA) | Native hardware decoding; NV12 textures stay on GPU. |
| Windows render | Direct3D 11 video processor NV12→BGRA to swap chain | No CPU readback, aspect-correct scaling, low latency. |
| UI | macOS SwiftUI MenuBarExtra; Windows Win32 | Lightweight native UIs, no Electron. |

## Non-goals for the MVP

Audio, input forwarding, clipboard sync, multiple simultaneous clients, mDNS discovery, pairing/encryption and packaging are Phase 4+ items (see `docs/development-status.md`).

## External dependencies

None beyond Apple and Microsoft system frameworks. The Python test client uses only the standard library.
