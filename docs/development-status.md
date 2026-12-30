# Development Status

Last updated: 2026-12-29

## Phase 1 – Technical feasibility — COMPLETE (macOS validated, Windows validated)

### macOS host (validated on MacBook Pro M5, macOS 27.3.1)
- [x] Development environment inspected (Xcode 27.3, Swift 6.4.4, macOS 27.3.1, M5 10-core, 32 GB).
- [x] `CGVirtualDisplay` validated: classes present; virtual display created with configurable width/height/refresh; appears in `system_profiler SPDisplaysDataType` as “Fluent Display”, 1920×1080, Online: Yes, Mirror: Off; removed on release; retry logic handles async CoreGraphics removal; unique serial per display avoids re-creation rejection.
- [x] Visible in CoreGraphics online display list; active and not in a mirror set (extended desktop). Display mode/refresh modes advertised to macOS.
- [x] ScreenCaptureKit captures the virtual display as NV12 (`420v`) without CPU conversions; cursor captured; permission check/request implemented.
- [x] VideoToolbox hardware encoding: H.264 and HEVC hardware encoders present and active; self-test 1080p60 H.264 → 152/152 frames encoded + decoded, hardware encoder yes, 0 decode errors; HEVC 720p60 → 90/90.
- [x] Documented limitations: private API isolated in `VirtualDisplay/Bridge/FDVirtualDisplayBridge.m`; screen recording permission required; GUI session required; static content yields low frame rate (ScreenCaptureKit is change-driven).

### Windows client environment (validated on Windows laptop)
- [x] Windows 11 Pro 26200, Intel i5-1335U, Intel Iris Xe, 15.7 GB RAM, 32 GB free disk.
- [x] Toolchain: Visual Studio Build Tools 2022 (MSVC 14.44.35207), Windows SDK 10.0.26100, CMake 4.4.4, Git 2.56, Ninja bundled. Minimal C++ probe compiles and runs.
- [x] DXVA/D3D11 hardware decode profiles: H.264 VLD (`H264_VLD_NOFGT`), HEVC Main, HEVC Main10 (80 profiles total); Media Foundation decoder MFTs present (Microsoft H264 Video Decoder, HEVCVideoExtension).
- [x] Winsock2 and Windows DNS-SD (`DnsServiceRegister`/`DnsServiceDeRegister` in `windns.h`/`dnsapi.lib`) usable; mDNS registration works (port 5353 occupied by another app, so the client will not bind 5353 itself).
- [x] Network: Wi-Fi link 102 Mbps; Mac reachable at 192.168.1.10 (LAN) and 100.64.0.1 (Tailscale).

## Phase 2 – Streaming MVP — host complete, Windows client in progress

### macOS host — COMPLETE (tested)
- [x] Control server (TCP 47800, length-prefixed JSON), hello/welcome/start/config/stop/keyframe/feedback/ping/pong/heartbeat/heartbeatAck, 5 s client timeout.
- [x] Virtual display auto-created on stream start, auto-removed on stop/disconnect/reconfigure; reconfigure with resolution/fps/codec restarts pipeline; bitrate-only config applies live.
- [x] ScreenCaptureKit capture + VideoToolbox H.264/HEVC hardware encoding pipeline.
- [x] RTP/UDP packetization: H.264 RFC 6184 (single NAL + FU-A), HEVC RFC 7798 (single NAL + FU), parameter sets before keyframes, 1400-byte max packet, 90 kHz timestamps, marker bit per access unit.
- [x] UDP sender to client-advertised port (IPv4/IPv6), non-blocking with drop on buffer full.
- [x] Adaptive bitrate controller (AIMD, loss/RTT/decoder overload driven, 1 s hysteresis) wired to client feedback; verified bitrate changes via `bitrate` message.
- [x] 1 s `stats` + `heartbeat`, host metrics (capture estimate, encode ms, fps, bitrate, hardware flag, RTT/loss from client feedback).
- [x] SwiftUI menu-bar app: Start/Stop Host, Connected Devices, Virtual Display (resolution/refresh/HiDPI/cursor), Quality Profiles, Codec, Network status, Dashboard, Performance Monitor, Settings, Launch at Login (SMAppService).
- [x] mDNS/Bonjour discovery: host advertises `_fluentdisplay._tcp` with instance name `Fluent Display on <hostName>`, port 47800 and TXT metadata (`proto=1`, host, id, width/height/fps/bitrate/maxBitrate, codecs); verified with `dns-sd -B/-L`.
- [x] Default stream is 1280×720@60 (12–20 Mbps, Balanced) because 720p is more readable on the 14-inch laptop panel and smoother/lower latency; Low Latency also 720p60 (8–15 Mbps), High Quality 1440p60, Battery Saver 720p30; 1080p remains selectable.
- [x] Headless CLI: `--listen`, `--self-test`, `--list-displays`.
- [x] Unit tests: 13 protocol/RTP/ABR tests + 1 pipeline integration test + 3 virtual display/hardware tests — all 17 pass on the target Mac.
- [x] Protocol test client (Python) validated H.264 and HEVC streams end-to-end against the host, including sequence continuity, NAL types, keyframes, dynamic bitrate config, and display removal.
- [ ] True end-to-end latency and packet-loss/reconnect tests with the Windows client — pending client.
- [ ] Windowed vs fullscreen render, frame dropping, hardware decode verification on Windows — pending client.

### Windows client — COMPLETE (implemented and live-tested on Windows laptop)
- [x] C++20/CMake/Win32 client in `client/windows` (`fluent-display`, `fluent-display-tests`, `fluent_core`): TCP control client (hello/welcome/start/config/stop/keyframe/feedback/ping/pong/heartbeat/ack), RTP/UDP receiver, H.264 (single + FU-A) and HEVC (single + FU) depacketizers, bounded access-unit queue (max 2, drop oldest + keyframe request).
- [x] Media Foundation decoding with low-latency mode (`MF_LOW_LATENCY`, `CODECAPI_AVLowLatencyMode`), D3D11 device manager and GPU NV12 texture output via `IMFDXGIBuffer`; software MF fallback available via `FLUENT_FORCE_SOFTWARE=1`.
- [x] Direct3D 11 flip-model render (`FLIP_DISCARD`, `SetMaximumFrameLatency(1)`, sync interval 0 / VSync optional) via VideoProcessor NV12→BGRA; latest-frame mailbox between decode and render threads; fullscreen borderless + windowed, aspect-preserving scaling.
- [x] Win32 UI with host/port, Connect, profiles (default Balanced 720p60 12/20 Mbps), resolution/codec selection, fullscreen (F11/double-click, Esc), auto-hiding overlay (F1) with real decode/render/queue/fps/input-to-photon/loss/RTT metrics.
- [x] Build: Release succeeds without warnings. Unit tests: `ctest` 15/15, 3571 checks.
- [x] Live end-to-end against the Mac host via `100.64.0.1:47800`, default Balanced 720p60 H.264: 765 RTP packets, 0.000% loss, 536 received / 493 decoded / 488 rendered, active-burst 57–58 fps, decode ~0.39 ms, render ~0.50 ms, input-to-photon ~1.21 ms, hardware decode active (Microsoft H264 Video Decoder MFT with D3D11 manager + GPU texture output).
- [x] Deterministic local 60 fps protocol host test at 720p60 fullscreen: 602 received / 599 decoded / 596 rendered, 59.98 decode fps / 59.84 render fps, input-to-photon ~1.00 ms. Software fallback verified (~60 fps, 2.65 ms input-to-photon).
- [ ] Physical mouse-movement test on the Mac (cursor following) to be confirmed by the user on the Windows client — automated automation of the Mac mouse was not possible from the Windows session.
- [x] Windows mDNS/DNS-SD discovery (`src/discovery.h/.cpp`): browses `_fluentdisplay._tcp.local`, resolves instance → IPv4/port/TXT, lists "Beschikbare Macs (mDNS)" in the UI, auto-connects (default on; waits 1.8 s; prefers last host ID; falls back to manual address), handles offline removal, reconnect and "Start met Windows (fullscreen)" HKCU Run entry. Live mDNS end-to-end tested locally (60 fps, 0.44 ms decode, 0.44 ms render, 1.14 ms input-to-photon, hardware decode). On Windows laptop's Wi-Fi (192.168.50.x) multicast does not cross the Tailscale subnet router to the Mac (192.168.1.x); the Mac advertises and a unicast mDNS query to 192.168.1.10:5353 sees the PTR, so on the same L2 LAN (or direct Ethernet) discovery works automatically; otherwise fallback to 100.64.0.1 works.
- [x] Autostart on Windows laptop: desktop shortcut `C:\Users\admin\Desktop\Fluent Display.lnk` (fluent-display.exe --connect --fullscreen) and Scheduled Task `\Fluent Display` (At logon, interactive session) are registered; HKCU Run entry removed to avoid double start. Task started and connected automatically to the Mac (fallback 100.64.0.1; mDNS host switches in automatically when later discovered on the same L2).
- [x] Reported limitations: LAN IP 192.168.1.10 via Tailscale subnet router delivered TCP control but 0 UDP video; `100.64.0.1` (direct Tailscale IP) works for control + video and is the client default. Host is change-driven (pauses on a static virtual desktop); active bursts reach 57–58 fps. HEVC works but is not optimized (short-burst drops); H.264 720p60 is the primary tested path.

## Phase 7 (extra) – Android client — MVP COMPLETE (tested on Lenovo Android tablet, Android 15)

- [x] Native Kotlin Android app in `client/android` (minSdk 26, targetSdk 34, Gradle 8.9, AGP 8.7.3): mDNS discovery via NsdManager, auto-connect + manual IP, TCP control client, RTP/UDP receiver, H.264 (single/FU-A) + HEVC (single/FU) depacketizer, bounded access-unit queue (max 2, drop oldest + keyframe request), reconnect/backoff, busy retry.
- [x] MediaCodec hardware decoding (`c2.mtk.avc.decoder`) rendering directly to an aspect-correct fullscreen SurfaceView; drains all outputs and presents only the newest frame; live overlay (fps, decode/render/queue/input-to-photon, bitrate, loss, jitter, dropped, RTT, decoder), overlay toggle, immersive mode, keep screen on.
- [x] Unit tests: 8 RTP depacketizer tests pass (`./gradlew :app:testDebugUnitTest`); debug APK builds.
- [x] Live on tablet Android tablet over Wi-Fi (720p60 H.264 against Mac host): mDNS found "Fluent Display on Mac" (192.168.1.10:47800), auto-connect, 53–56 fps, 0.00% loss, decode ~14 ms incl. queue, render ~1.5 ms, input-to-photon ~16 ms, hardware decoder active, live desktop + overlay visible.
- [x] Host mDNS TXT now includes `ts=<Mac Tailscale IP>`; Android falls back to it after 2.5 s without LAN UDP (e.g. when Tailscale/VPN intercepts only TCP; binding sockets to the Wi-Fi network can fail with EPERM under VPN lockdown).
- [x] Android full-resolution streaming: requests the tablet's real landscape resolution (1920×1200@60) so the virtual display matches the panel 1:1 (no letterboxing). UI is fully hidden while streaming (controls/status/mDNS/overlay only appear on tap; overlay default off, toggleable).
- [x] Android latency tuning: WifiLock WIFI_MODE_FULL_LOW_LATENCY (disables Wi‑Fi power save while streaming), MediaCodec KEY_LOW_LATENCY/KEY_PRIORITY=0/KEY_OPERATING_RATE=60, 1 ms queue poll.
- [x] Windows latency tuning (Windows laptop): swapchain DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING + Present(DXGI_PRESENT_ALLOW_TEARING) when vsync off (feature supported), decode/render threads on MMCSS "Games" + AVRT_PRIORITY_HIGH.
- [x] USB/ADB transport for Android: `hello.videoTransport=tcp` tunnels RTP packets as raw frames over the TCP control connection; works via `adb reverse tcp:47800 tcp:47800` (tablet connects to 127.0.0.1:47800). Android UI has a USB/ADB toggle; `scripts/adb-usb-mode.sh` configures it. Verified live: host sees Android at 127.0.0.1 streaming 1280x720 with hardware decode over USB.
- [x] Display arrangement persistence: stores the complete arrangement (built-in/other displays as `display:<id>`, each virtual display keyed by stable clientId) and restores it in ONE CoreGraphics display configuration (moving only one display is silently ignored by macOS when it would overlap another display). Captured every ~1.5 s while streaming and before a display is removed; never overwritten while a restore is pending. Verified: after app restart Android (1964,1080) and Windows laptop (-1920,360) returned to their exact saved slots.
- [x] Window restore: the host snapshots windows on each virtual display (pid/owner/title/bounds) and moves them back via Accessibility (AXUIElement) after the display is restored. Requires Accessibility permission (menu: 'Grant Accessibility for window restore…').
- [x] Clipboard UI: Android controls bar has 'Clip → Mac' / 'Mac → Clip' buttons; Windows has buttons plus global hotkeys Ctrl+Alt+C / Ctrl+Alt+V (verified round-trip).
- [x] Android quality profile selector in controls bar (720p60 default, 720p30, 1080p60) persisted and applied by reconnecting.
- [x] Host resource display: live CPU % (process CPU time delta) and memory (phys_footprint) in Performance Monitor, Dashboard, CLI stats, `/status` API, plus `scripts/resource-report.sh` and `docs/resources.md` with measurements (2 × 720p60: ~9.6 % CPU / ~24 MB footprint active, ~2 % / ~25 MB static; VTEncoderXPCService ~45 MB / ~11 %).
- [x] Android full-bleed rendering: SurfaceView always fills the whole window (no aspect letterboxing) and is recreated per session so stale frames cannot linger. Stream resolution is the requested 720p (1280×720@60, 12/20 Mbps), scaled full-bleed to the 1920×1200 tablet panel (UI elements appear ~1.5× larger and more readable than native 1:1; no black bars). Verified: host log shows `Streaming 1280x720@60.0 H.264` and the tablet fills all rows.
- [x] Client liveness: both clients require host heartbeat/control traffic at least every 3 s; on timeout/disconnect/`stopped`/error the video is cleared immediately (black status screen / recreated SurfaceView, 'Verbinding verbroken — opnieuw verbinden…') so no frozen last frame remains; reconnect with backoff continues. Verified on Windows with a stalled fake host (timeout after 3 s, screen cleared).
- [ ] Physical touch/cursor-follow confirmation on the tablet; USB-C Ethernet-adapter test; Wi-Fi vs Ethernet benchmark on the tablet.
- Known issue: a long-lived host process can have a ScreenCaptureKit stream stall after repeated display create/destroy cycles; restarting the host clears it (the fresh pipeline captures 1920×1200 at 41–45 fps with animation). A capture watchdog is planned.

### Multi-client + branding (extra)
- [x] Host supports multiple simultaneous streaming clients, each with its own independent virtual display, capture, encoder, RTP stream and ABR controller (no cloning between clients). Verified: Windows (Windows laptop) on display 104 and Android Android tablet on display 103 showed different content simultaneously (HEIMDAL DISPLAY vs ANDROID DISPLAY); each display is named `Fluent Display (<client>)` in macOS.
- [x] Verified simultaneously: Windows (Windows laptop) + Android tablet (Android tablet) streaming at once from the same host, each on its own virtual display (54–60 fps, 0% loss); memory footprint of the host process: ~40 MB RSS / ~13 MB phys_footprint (debug CLI) plus ~42 MB per active VideoToolbox encoder XPC helper.
- [x] Branding: neon-lime (#C8FF00) five-bar wave icon set generated from vector (tools/icons/generate_icons.py): macOS AppIcon.icns + menu-bar wave mark, Windows .ico embedded via app.rc (verified in exe) and window class icons, Android adaptive + legacy launcher icons + lime UI accents. Master assets in assets/icons/.

### Phase 4 (deels) – Pairing, watchdog — COMPLETE
- [x] PIN-pairing + trusted device tokens: host shows a 6-digit PIN (CLI log, menu-bar app, dashboard), clients send `token` or `pairingPin` in `hello`; host issues a 48-hex token on first pairing and stores trusted tokens persistently; unknown clients receive `pairingRequired` and are disconnected; host can revoke all paired devices. Android shows a PIN dialog on `pairingRequired` and stores the token; Windows has a registry token, PIN dialog and `--pairing-pin` CLI; Python test client supports `--pin/--token`.
- [x] Verified: pairing with PIN issues token, reconnect with token works without PIN, invalid/no credentials are rejected, Android and Windows (Windows laptop) are paired and streaming 720p60.
- [x] Host capture watchdog: if a pipeline produces no encoded frame for 30 s, its ScreenCaptureKit capture session is restarted and a keyframe requested (recovers the observed SCStream stall after display churn).
- [ ] TLS 1.3 transport encryption for control + video — not yet implemented (pairing/access control only).
- [x] Local HTTP automation API on TCP 47802: `GET /status` (clients, displays, stats), `POST /streams/stop`; verified with curl.
- [x] Clipboard text sync messages (`clipboardSet`, `clipboardGet`, `clipboardData`) on the host (NSPasteboard); Android/Windows UI in progress.
- [x] Lock/sleep resilience: host holds an IOPM power assertion (`PreventUserIdleSystemSleep`) while streaming so locking the Mac keeps network/timers and virtual displays alive; App Nap disabled via `beginActivity`; screen-lock/unlock/wake observers keep connections open and re-arm the capture watchdog on unlock; capture errors auto-retry up to 5 times instead of tearing down the stream. Paired clients reconnect automatically with stored tokens after host restarts (verified). Screen-lock itself not automated in tests (would lock the dev session).

## Phase 3 – Performance optimization — NOT STARTED
- Memory-copy audit, packetization tuning, frame dropping, Ethernet/Wi-Fi measurements, adaptive bitrate tuning.

## Phase 4 – Discovery & security — NOT STARTED
- mDNS (`_fluentdisplay._tcp`), PIN pairing, TLS 1.3 control channel, trusted devices, token auth, revocation.

## Phase 5 – UI polish — PARTIAL (host menu-bar app + dashboard/performance/settings functional; Windows UI pending)

## Phase 6 – Packaging — NOT STARTED
- macOS `.dmg`, Windows installer/portable, signing/Gatekeeper/SmartScreen documentation, GitHub Actions.

## Phase 7 – Extended features — NOT STARTED
- 120 Hz, 4K, HiDPI validation, audio, input forwarding, clipboard, multiple clients, auto-reconnect on sleep/wake, Android/Linux clients.

## Tests requiring physical hardware

All hardware-dependent macOS tests were executed on the target MacBook Pro M5 (GUI session, Screen Recording permission granted): virtual display, capture, hardware encode/decode, pipeline integration. Windows hardware decode tests are being executed on Windows laptop (Intel Iris Xe).
