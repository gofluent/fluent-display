# Changelog

All notable changes to Fluent Display are documented here. The project follows semantic versioning once release artifacts exist (pre-1.0 at the moment).

## [0.2.0-dev] – Phase 2 (streaming MVP, in progress)

### Added (macOS host)
- Virtual display module (`VirtualDisplay`): isolated `CGVirtualDisplay` Objective-C bridge, runtime capability detection, configurable resolution/refresh/HiDPI, automatic retry and synchronous removal, unique serial per display.
- ScreenCaptureKit capture (`Capture`): single-display capture, NV12 with BGRA fallback, cursor support, screen-recording permission handling, display-time parsing via mach timebase.
- VideoToolbox encoder (`VideoEncoder`): hardware-required H.264/HEVC, realtime, no frame reordering, keyframe requests, runtime bitrate changes, AVCC NAL extraction + parameter-set capture.
- Host networking (`HostNetwork`): TCP control server with length-prefixed JSON, RTP packetizer (H.264 RFC 6184 single/FU-A, HEVC RFC 7798 single/FU, parameter sets before keyframes), UDP sender (IPv4/IPv6), AIMD adaptive bitrate controller.
- Host orchestration (`HostCore`): `HostEngine` session state machine (hello/welcome/start/config/stop/keyframe/feedback/ping/heartbeat), auto create/remove virtual display on stream start/stop, per-second stats.
- SwiftUI menu-bar app (`FluentDisplayApp`): Start/Stop host, Virtual Display controls, quality profiles, codec selection, connected devices, live stats, Dashboard and Performance windows, Settings.
- Headless CLI (`fluent-display-cli`): `--listen`, `--self-test`, `--list-displays`.
- Tests: protocol framing, RTP packetization/reassembly (H.264/HEVC), adaptive bitrate policy, virtual display create/destroy, hardware encoder detection, capture→encode integration.
- Diagnostics: Python protocol test client (`tools/diagnostics/test_client.py`) validating control flow, RTP delivery, keyframes and dynamic bitrate changes.
- Default quality tuned to 1280×720@60: better readability on the target 14-inch laptop screen (larger UI elements when fullscreen-scaled) and smoother cursor/lower latency than 1080p. Low Latency and Balanced are 720p60; High Quality remains 1440p60; 1080p stays selectable.
- Windows client MVP (`client/windows`, C++20/CMake/Win32): control client, RTP depacketizer, Media Foundation low-latency hardware decode (D3D11/DXVA), D3D11 flip-model VideoProcessor render, latest-frame mailbox, fullscreen + overlay, unit tests 15/15 (3571 checks). Live 720p60 H.264 against the Mac host: 0% loss, 57–58 fps bursts, decode 0.39 ms, render 0.50 ms, input-to-photon 1.21 ms; deterministic 60 fps test 59.8 fps.
- Windows mDNS discovery (`_fluentdisplay._tcp`), "Beschikbare Macs" list, auto-connect with last-host memory, offline detection, and optional Start with Windows.
- Android client MVP (`client/android`): Kotlin app with mDNS discovery, control/RTP clients, MediaCodec hardware decode to SurfaceView, fullscreen overlay, unit tests; live-tested at 720p60 on Lenovo Android tablet. Host TXT adds Tailscale IP fallback.
- Multi-client streaming: multiple clients (Windows + Android tablets/clients) share one virtual display/encoded stream simultaneously; late joiners attach, shared config/bitrate, ABR aggregates worst feedback.
- Branding: neon-lime wave app icons for macOS (.icns + menu-bar mark), Windows (.ico via app.rc), Android (adaptive + legacy icons, lime accents); generator in tools/icons/generate_icons.py.
- Per-client virtual displays (each streaming client gets its own extended display).
- Optimizations: Android full native resolution option (now 720p full-bleed for readability), all UI/overlay hidden while streaming, WifiLock low-latency + MediaCodec priority/operating-rate hints; Windows tearing swapchain + MMCSS high-priority decode/render threads.
- Security: PIN pairing + trusted-device tokens on host, Android, Windows; revoke paired devices. Transport encryption (TLS) still planned.
- Stability: host ScreenCaptureKit capture watchdog (auto-restarts capture after 30 s without encoded frames); wake-from-sleep watchdog re-arm.
- Automation: local HTTP API on 47802 (`GET /status`, `POST /streams/stop`).
- Clipboard text sync protocol handlers on host (`clipboardSet`/`clipboardGet` -> `clipboardData`).
- Lock/sleep resilience: power assertion while streaming, App Nap disabled, lock/unlock/wake capture re-arm, capture error auto-retry (keeps clients connected when the Mac is locked).
- Client liveness timeout (3 s without host heartbeat): Android and Windows stop the stream immediately, clear the frozen video, show a reconnect status and keep retrying.
- Single host instance enforcement (no SO_REUSEPORT); healthcheck script; stable local signing identity.
- USB/ADB mode for Android (TCP RTP tunnel over adb reverse, no Wi-Fi); full display arrangement persistence (all displays incl. built-in, in one CoreGraphics config, keyed by device id) with restore retry and window restore via Accessibility; clipboard sync UI on Android/Windows (hotkeys Ctrl+Alt+C/V); Android profile selector (720p60/720p30/1080p60).
- Resource usage view: host CPU% and memory MB in Performance Monitor/Dashboard, CLI stats, `/status` and `scripts/resource-report.sh`; measured table in docs/resources.md and performance infographic docs/screenshots/performance.png.

## [0.1.0] – Phase 1 (feasibility, validated)

- Verified `CGVirtualDisplay` on macOS 27.3.1 (MacBook Pro M5): virtual display online, not mirrored, removed on release.
- Verified ScreenCaptureKit capture of the virtual display (NV12), VideoToolbox hardware H.264/HEVC encoding and decode round-trip.
- Verified Windows side (Windows laptop): Windows 11 26200, Intel Iris Xe, DXVA H.264 VLD / HEVC Main / Main10, MSVC 2022 + CMake toolchain, mDNS via `DnsServiceRegister`.
