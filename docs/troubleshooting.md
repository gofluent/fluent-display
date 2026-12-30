# Troubleshooting

| Symptom | Cause | Fix |
|---|---|---|
| Host reports `capturePermissionDenied` | Screen Recording permission not granted for the host binary/app | System Settings → Privacy & Security → Screen & System Audio Recording → enable Fluent Display (or the terminal running the CLI), then restart the app. |
| Host reports `virtualDisplayUnavailable` | `CGVirtualDisplay` classes missing (unsupported macOS) or display creation rejected | Check `fluent-display-cli --list-displays`. Use a supported macOS version. Check logs for “Virtual display created … attempt=N”. |
| Client gets `busy` | Another client is already streaming | Only one streaming client is supported in the MVP. Stop the other client first. |
| Client gets `unsupportedCodec` | No hardware encoder for the chosen codec | Use H.264; check `fluent-display-cli --self-test --codec hevc`. |
| Client starts but receives no UDP packets | Firewall blocking UDP, wrong source IP (multi-homed host/client), or client did not advertise its UDP port | Ensure the client sends `udpPort` in `hello`; allow incoming UDP on the client port; try the LAN IP or Tailscale IP explicitly. The host sends to the TCP source IP at the advertised port. |
| Stream FPS is low on a static desktop | ScreenCaptureKit only emits frames on content changes | Expected. Active content drives 60 FPS. |
| Virtual display is blank / only cursor | The virtual display is a new empty desktop until you move windows/apps onto it | Move windows to the “Fluent Display” monitor in macOS System Settings → Displays. |
| Display stays in System Settings after client disconnect | Client crashed before TCP close, host still waiting for 5 s timeout, or old build | The host removes the display on TCP timeout (5 s) and on `stop`. Restart the host if a stale display remains. |
| `VTCompressionSessionEncodeFrame` returns `-12902` | Mixing the session output-callback API with `VTCompressionSessionEncodeFrameWithOutputHandler` | The encoder uses the C callback variant with `sourceFrameRefcon`; do not add a trailing closure to the encode call. |
| Host freezes on stream stop (old build) | `VTCompressionSessionInvalidate`/`CompleteFrames` called synchronously from the callback/main thread | Teardown now runs asynchronously on a utility queue and skips `CompleteFrames`. |
| Low bitrate on simple content | Encoder is rate-controlled; flat test patterns need few bits | Use real desktop content to measure bitrate behavior. |
| Port 47800 already in use | Another host instance is running | Quit the other instance or change the port in Settings/CLI `--port`. |
