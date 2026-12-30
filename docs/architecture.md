# Architecture

## Data flow

```
macOS host (Swift)                                             Windows client (C++)
┌──────────────────────────────┐                              ┌────────────────────────────┐
│ HostEngine (control plane)    │   TCP 47800 JSON frames     │ Control client             │
│  ├─ VirtualDisplayController  │◄────────────────────────────►│  (hello/start/feedback/...)│
│  ├─ ScreenCaptureSession      │                              │                            │
│  ├─ VideoEncoder (VT HW)      │   UDP RTP (H.264/HEVC)       │ RTP receiver + depacketizer│
│  ├─ RTPPacketizer             │─────────────────────────────►│  → Annex-B access units    │
│  ├─ UDPVideoSender            │                              │ Media Foundation decoder   │
│  └─ AdaptiveBitrateController │                              │  (DXVA, NV12 texture)      │
└──────────────────────────────┘                              │ D3D11 VideoProcessor → swap │
                                                               │ Win32 window / fullscreen  │
                                                               └────────────────────────────┘
```

## Host modules (`host/macos`)

- **VirtualDisplayBridge** (Objective-C): declares the private `CGVirtualDisplay*` classes and wraps them in `FDVirtualDisplayHandle`. Linked with `-undefined dynamic_lookup` so class symbols are resolved from CoreGraphics at runtime. All other code is decoupled from the private API.
- **VirtualDisplay** (Swift): `VirtualDisplayController` builds mode lists (requested mode first plus standard resolutions/refresh rates), uses a fresh serial number per display, retries creation after a previous display was just removed, waits for the display to come online, and on `destroy()` releases all references before waiting until CoreGraphics reports it offline.
- **Capture**: `ScreenCaptureSession` uses `SCContentFilter(display:)` for the virtual display, `SCStreamConfiguration` with NV12 (`420v`) preferred and BGRA fallback, `queueDepth` bounded, cursor on/off. ScreenCaptureKit reports the frame display time as a mach absolute time in the sample attachments; it is converted with `mach_timebase_info`. Frames are delivered as `CVPixelBuffer` without copies.
- **Encoder**: `VideoEncoder` creates a `VTCompressionSession` with `RequireHardwareAcceleratedVideoEncoder`, realtime mode, no frame reordering, max frame delay 1, expected frame rate, average bitrate, keyframe interval 2 s, speed-over-quality priority, H.264 High / HEVC Main profile auto level. Frame properties force keyframes; `AverageBitRate` is updated at runtime. AVCC output is split into NAL units (4-byte length prefixes); parameter sets are read from the format description. VT callbacks are 5-argument on macOS 27; the C callback API is used (not the output-handler variant, which cannot be mixed with a callback-configured session). Teardown runs on a background queue to avoid deadlocks in `VTCompressionSessionInvalidate`.
- **HostNetwork**: `ControlServer`/`ControlConnection` (Network.framework TCP, Nagle off, keepalive), `RTPPacketizer` (RFC 6184/7798), `UDPVideoSender` (connected POSIX UDP socket, 4 MB send buffer, non-blocking sends drop on EWOULDBLOCK), `AdaptiveBitrateController` (AIMD with 1 s minimum change interval).
- **HostCore**: `HostEngine` owns a serial queue for control-plane state. Capture frames go straight to the encoder on the capture queue; encoded access units are packetized and sent on a dedicated RTP queue. A generation counter invalidates stale callbacks across reconfiguration. Virtual display lifecycle is tied to the active stream: created on `start`, destroyed on `stop`/disconnect/reconfigure.
- **App**: SwiftUI `MenuBarExtra` + Dashboard/Performance windows + Settings; `HostAppModel` bridges engine events to the main actor and persists settings in `UserDefaults`.
- **CLI**: `--listen` (headless host with structured log output), `--self-test` (virtual display + animated test pattern + capture + encode + VideoToolbox decode verification), `--list-displays`.

## Design notes / measured constraints

- ScreenCaptureKit only emits frames when the captured display has new content. A static virtual desktop yields few frames per second; during active content (or the self-test animation) the pipeline sustains ~57–60 FPS at 1080p. This is desirable for bandwidth and CPU.
- Capture latency reported by the host is the time between the frame's scheduled display time and delivery to our callback (often ~0 ms); it is an estimate, not a true pipeline latency. End-to-end latency measurement is done on the client (decoder + render timestamps) and documented separately.
- The host's `stats` message reports host-side capture/encode timing plus client-reported loss/RTT. The client overlay shows client-side decode/render latency. They are never summed as "true latency" without correction.
- CGVirtualDisplay requires the process to stay in a GUI session (WindowServer). Screen Recording permission is required for capture; `CGPreflightScreenCaptureAccess`/`CGRequestScreenCaptureAccess` are used.
- Removing a virtual display must drop strong references to the CGVirtualDisplay object before waiting for removal; the bridge's previous `objc_msgSend` casts caused a double-retain under ARC that kept displays alive (fixed by declaring the private classes and letting ARC follow method-family ownership rules).
