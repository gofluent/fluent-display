# Installation

## macOS host

Requirements:
- Apple Silicon Mac (validated: MacBook Pro 14-inch, Apple M5, macOS 27.3.1; package targets macOS 15+).
- Xcode / Command Line Tools with Swift 6.
- Screen Recording permission.

Build from source:

```bash
./scripts/build-macos.sh
```

This produces:
- `host/macos/build/FluentDisplay.app` (menu-bar app, ad-hoc signed)
- `host/macos/.build/release/fluent-display-cli` (headless host / diagnostics)

Run the app:

```bash
open host/macos/build/FluentDisplay.app
```

First launch:
1. The menu-bar icon (`display.2`) appears. The host starts listening on TCP 47800 automatically.
2. On the first stream, macOS asks for Screen Recording permission (or grant it in System Settings → Privacy & Security → Screen & System Audio Recording, then restart the app).
3. A virtual display named “Fluent Display” is created when a client starts streaming and removed when the stream stops or the client disconnects. It appears in System Settings → Displays as a separate display.

CLI:

```bash
host/macos/.build/release/fluent-display-cli --listen --port 47800 --profile balanced
host/macos/.build/release/fluent-display-cli --self-test --width 1920 --height 1080 --fps 60
host/macos/.build/release/fluent-display-cli --list-displays
```

## Windows client

Requirements: Windows 10/11 x64, Visual Studio 2022 Build Tools (MSVC), Windows SDK 10.0.26100 or newer, CMake ≥ 3.21. HEVC hardware decoding requires the “HEVC Video Extensions” codec package to be installed (present on the validated Windows laptop laptop).

```powershell
./scripts/build-windows.ps1
```

The client is developed in `client/windows` (see its README for current build/run instructions).

## Network

- Control: TCP 47800 on the Mac (must be reachable from Windows; allow it in the macOS firewall if prompted).
- Video: UDP from the Mac to the port the client advertises in `hello` (ephemeral). No port forwarding is configured.
- Direct Ethernet, switch/router Ethernet, Wi-Fi and Tailscale/LAN routed networks work as long as TCP and UDP between the machines are allowed.
