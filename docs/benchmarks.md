# Benchmarks

All numbers below are measured on the actual target hardware unless stated otherwise. “Not yet measured” items require the Windows client (Windows laptop) and are marked explicitly.

## Environment

- Host: MacBook Pro 14-inch (Mac17,2), Apple M5 (10 cores), 32 GB, macOS 27.3.1 (build 26C91), Xcode 27.3, Swift 6.4.4.
- Host displays: LG ULTRAWIDE 2560×1080@75 + built-in Liquid Retina XDR 3024×1964 (1352×878 @120 logical).
- Client: Intel laptop, Intel Core i5-1335U, Intel Iris Xe, 15.7 GB RAM, Windows 11 Pro build 26200, driver 32.0.101.7092. Hardware decode: H.264 VLD, HEVC Main, HEVC Main10 via DXVA/D3D11. Wi-Fi link 102 Mbps.
- Network path between host and client: Tailscale (100.x) and local LAN 192.168.1.0/24. Dedicated Ethernet/Wi-Fi latency measurements: **not yet measured** (Phase 3).

## Phase 1 host pipeline self-test (`fluent-display-cli --self-test`)

The self-test creates a virtual display, animates a 60 FPS test-pattern window on it, captures via ScreenCaptureKit, encodes with VideoToolbox hardware, and decodes every access unit with VTDecompressionSession (verifies bitstream validity).

| Test | Frames captured / encoded / decoded | Stream FPS | Hardware encoder | Avg capture delivery (ms) | Avg encode (ms) | Decode errors |
|---|---|---:|---|---:|---:|---:|
| 1280×720@60 H.264, 8 Mbps | 120 / 120 / 120 | 57.5 | yes | 5.65 | 4.39 | 0 |
| 1920×1080@60 H.264, 15 Mbps | 152 / 152 / 152 | 57.1 | yes | 4.25 | 4.71 | 0 |
| 1280×720@60 HEVC, 8 Mbps | 90 / 90 / 90 | 53.3 | yes | 5.38 | 3.25 | 0 |

Notes:
- “Capture delivery” is the time between the frame's scheduled display time and delivery to the capture callback (an estimate; often ~0 for frames delivered at vsync). It is not full capture pipeline latency.
- Bitrate shown by the self-test is low because the test pattern is simple; rate control is working (content-dependent).
- 1080p60 with HEVC host self-test and 1440p benchmarks are to be repeated in Phase 3.

## Protocol/stream smoke test (local loopback, Python client)

| Stream | RTP packets | Access units (M=1) | Keyframe NALs | Seq gaps | Bad sizes | Result |
|---|---:|---:|---:|---:|---:|---|
| 1280×720@60 H.264 | 91 | 61 | 22 (SPS/PPS ×2) | 0 | 0 | PASS |
| 1280×720@60 HEVC | 134 | 79 | 21 (VPS/SPS/PPS ×2) | 0 | 0 | PASS |

Dynamic bitrate-only `config` (8000 → 7000 kbps) returned `streaming` + `bitrate` without restarting capture; virtual display was created and removed cleanly after `stop` (displays returned from 3 to 2).

## End-to-end host ↔ Windows client (Phase 2 joint test)

Client: Windows 11 on Windows laptop (Intel Iris Xe), D3D11 flip-model, VSync off, fullscreen; connection via direct Tailscale IP `100.64.0.1:47800`. All numbers measured by the client (QPC) except where noted.

### Live host, default Balanced 720p60 H.264 (12/20 Mbps), 20 s session

| Metric | Value |
|---|---:|
| Negotiated | 1280×720 @ 60, H.264, max 20 Mbps |
| RTP packets / packet loss | 765 / 0.000% |
| Frames received / decoded / rendered | 536 / 493 / 488 |
| Dropped frames | 46 (queue/stale, 0 corrupt) |
| Peak decode / render FPS | 56.95 / 57.79 fps (active bursts) |
| Average decode / render FPS over 20 s | 24.49 / 24.25 fps (host pauses on static virtual desktop) |
| Decode latency | 0.392 ms |
| Render latency | 0.497 ms |
| Queue latency | 0.016 ms |
| Input-to-photon (estimated: RTP receive → Present) | 1.208 ms |
| Hardware decoding | Yes — Microsoft H264 Video Decoder MFT, D3D11 device manager, GPU NV12 texture via IMFDXGIBuffer (Intel Iris Xe) |

### Deterministic 60 FPS test host, 720p60 H.264 fullscreen (local protocol test host)

| Metric | Value |
|---|---:|
| Frames received / decoded / rendered | 602 / 599 / 596 |
| Dropped frames | 6 |
| Decode / render FPS | 59.98 / 59.84 fps |
| Decode / render latency | 0.370 / 0.413 ms |
| Queue latency | 0.017 ms |
| Input-to-photon (estimated) | 1.002 ms |
| Packet loss | 0.000% |
| Hardware decoding | Yes |

### Other measurements

- Software decoder fallback (`FLUENT_FORCE_SOFTWARE=1`): 424 decoded / 420 rendered, ~60 fps, input-to-photon 2.65 ms, decode 1.58 ms, render 0.52 ms.
- HEVC 720p live: functional (HEVCVideoExtension with GPU texture output), 23 decoded / 21 rendered; not optimized for short host bursts (44 dropped in that run). H.264 720p60 is the primary path.
- 1080p60 comparison (not primary): 249 received / 238 decoded / 235 rendered, 14 dropped, decode 0.37 ms, render 0.53 ms, input-to-photon 1.22 ms.
- Network path check from the Mac to Windows laptop (Tailscale): 6 pings, 0% loss, RTT 3.4 / 5.4 / 6.1 ms (min/avg/max), stddev 1.0 ms. Dedicated Ethernet vs Wi-Fi measurements are still planned for Phase 3.
- Hardware decode evidence: `MF_SA_D3D11_AWARE=1`, `MF_LOW_LATENCY=TRUE` accepted, `CODECAPI_AVLowLatencyMode=1` accepted, `MFT_MESSAGE_SET_D3D_MANAGER` accepted, output sampled via `IMFDXGIBuffer` → `ID3D11Texture2D` on Intel Iris Xe (DXVA H.264 VLD present).

## Known limitations

- True glass-to-glass display latency is not directly measured; the reported input-to-photon figure is client-side (RTP receive → Present) and excludes host encode/network/compositor latency. A camera-based end-to-end measurement is still needed.
- Only one streaming client is supported in the MVP.
- LAN IP `192.168.1.10` via the Tailscale subnet router delivered control but 0 UDP video; use the direct Tailscale IP `100.64.0.1` or a direct Ethernet setup.
- ScreenCaptureKit is change-driven: a static virtual desktop produces few frames; active content reaches 57–58 fps at 720p60. Physical cursor-follow test on the Mac is pending user confirmation.
- HEVC is functional but not tuned for short bursts; H.264 720p60 is the tested primary codec.
