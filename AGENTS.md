# Fluent Display – Agent Instructions

Fluent Display turns a Windows laptop into a real, extended second display for a Mac.

- Host: macOS, Swift + SwiftUI + Objective-C bridge for the private `CGVirtualDisplay` API.
- Client: Windows, C++20 + CMake + Win32 + Media Foundation + Direct3D 11.
- Transport: TCP control channel (length-prefixed JSON) + RTP/UDP video (RFC 6184 H.264, RFC 7798 HEVC).
- No paid SDKs, no cloud services, no telemetry. Prefer native OS APIs.
- Keep macOS and Windows code separated; share only the protocol contract in `shared/` and `docs/protocol.md`.
- Never invent APIs. Verify against SDK headers on the target OS.
- Every module must compile and be tested on its own.
- Update `docs/development-status.md` after every development phase.
- Make small git commits per completed piece of work.

## Build commands

- macOS host: `./scripts/build-macos.sh` (builds `host/macos`, assembles `host/macos/build/FluentDisplay.app` and `fluent-display-cli`).
- macOS tests: `./scripts/test.sh` (unit tests that do not require hardware are always run; hardware tests are run when a GUI session with screen-recording permission is available).
- Windows client: `./scripts/build-windows.ps1` (on Windows, CMake + MSVC).

## Coordination

- macOS agent owns `host/macos/**`.
- Windows agent (Windows laptop) owns `client/windows/**`.
- Both sides implement `docs/protocol.md`; changes to the protocol must be reflected in both ends and in `shared/protocol/`.
