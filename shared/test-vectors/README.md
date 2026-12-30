# Test vectors

Protocol v1 test vectors are exercised directly by the Swift unit tests (`host/macos/Tests/ProtocolTests.swift`):
- control framing round-trip with partial frames,
- H.264 single NAL + FU-A fragmentation/reassembly,
- HEVC single NAL + FU fragmentation/reassembly,
- parameter sets before keyframes,
- RTP header fields (V=2, marker, PT 96/97, sequence, timestamp, SSRC).

A machine-readable vector export can be added when the Windows client needs cross-language golden files; the normative wire format is documented in `docs/protocol.md`.
