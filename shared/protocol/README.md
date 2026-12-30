# Shared protocol definitions

The normative description of Fluent Display protocol v1 lives in [`docs/protocol.md`](../../docs/protocol.md).

- `control-schema.json` – JSON Schema (draft 2020-12) for control messages (documentation/validation aid; implementations may ignore unknown fields).
- `test-vectors/` – deterministic RTP packetization vectors generated from the Swift `RTPPacketizer` to cross-check the Windows depacketizer.

Protocol version: 1. Control transport: TCP 47800, 4-byte big-endian length + UTF-8 JSON. Video: RTP/AVP over UDP (PT 96 = H.264, PT 97 = HEVC).
