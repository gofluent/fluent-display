# Fluent Display Protocol v1

All integers are JSON numbers unless noted. Unknown fields must be ignored. Message ordering is significant.

## 1. Transports

| Channel | Transport | Default port | Direction |
|---|---|---|---|
| Control | TCP | 47800 | bidirectional |
| Video | UDP (RTP/AVP) | client-advertised (host sends to the port in `hello`/`start`) | host → client |

The host listens on TCP 47800 on all interfaces. The client binds a UDP socket locally (any free port) and reports its port number in the `hello` message.

**USB/ADB transport**: a client may send `"videoTransport":"tcp"` in `hello`. In that mode the host sends each RTP packet as a raw binary frame (4-byte big-endian length + RTP bytes, first byte `0x80`) over the same TCP control connection; UDP is not used. With Android this works over a USB cable via `adb reverse tcp:47800 tcp:47800` (the tablet connects to `127.0.0.1:47800`). `scripts/adb-usb-mode.sh` sets this up. The host sends RTP packets to the client's TCP source IP address at that UDP port.

Control framing: 4-byte big-endian unsigned length `N`, followed by `N` bytes of UTF-8 JSON. Maximum frame size 64 KiB.

## 2. Handshake and session flow

1. Client connects TCP and sends `hello` (within 5 s):
   ```json
   {"type":"hello","protocol":1,"clientName":"Windows laptop","clientId":"7f0c2a5e-...","udpPort":47801,
    "token":"<48-hex trusted-device token>","pairingPin":"123456"}
   ```
   `token` (from a previous pairing) and `pairingPin` (the 6-digit PIN shown on the Mac host) are optional but one is required when pairing is enabled: a valid token authorizes directly; a valid PIN pairs the device. If neither is valid the host replies `{"type":"error","code":"pairingRequired","message":"..."}` and closes the connection.
2. Host replies `welcome` (a newly paired client also receives a `token` which it must store and send in future `hello` messages; the PIN is not stored):
   ```json
   {"type":"welcome","protocol":1,"hostName":"MacBook Pro","hostId":"A1B2-...","supportedCodecs":["h264","hevc"],
    "defaultWidth":1920,"defaultHeight":1080,"defaultFps":60,"defaultBitrateKbps":15000,"maxBitrateKbps":25000,
    "paired":true,"token":"<48-hex token, only when pairing with PIN>"}
   ```
3. Client sends `start`:
   ```json
   {"type":"start","width":1920,"height":1080,"fps":60,"codec":"h264","bitrateKbps":15000,"maxBitrateKbps":25000}
   ```
   All fields except `type` are optional; omitted fields use the host defaults.
4. Host creates the virtual display, capture and encoder, then replies:
   ```json
   {"type":"streaming","width":1920,"height":1080,"encodedWidth":1920,"encodedHeight":1080,"fps":60,"fpsTarget":60,
    "codec":"h264","bitrateKbps":15000,"maxBitrateKbps":25000,"ssrc":305419896,"udpPort":47801}
   ```
   (`udpPort` is the destination port the host is sending to, i.e. the client port.
   `width`/`height` are the requested logical display size; `encodedWidth`/`encodedHeight` are the actual capture/encode pixel dimensions, which differ in HiDPI mode. Clients should render using the decoded frame size.)
5. Host streams RTP over UDP until `stop`, the TCP connection closes, or the client times out.

### Multiple simultaneous clients

The host supports multiple clients streaming at the same time, each with its **own independent virtual display and encoded stream** (no cloning between clients):

- Every `start` creates a separate virtual display (named `Fluent Display (<clientName>)`), capture session, VideoToolbox encoder, RTP packetizer/SSRC and UDP sender for that client. Each client has its own resolution/fps/codec/bitrate and its own adaptive bitrate controller.
- The client's virtual display is created when it starts streaming and removed when that client stops/disconnects (other clients are unaffected).
- `config` applies only to the requesting client's stream: bitrate-only changes update that encoder live; resolution/fps/codec changes restart only that client's pipeline and send a new `streaming` message (new SSRC/display).
- `streaming` includes an extra optional `displayID` field (the macOS CoreGraphics display ID) for diagnostics.
- There is no `busy` error for additional clients.

### Reconfiguration

Client sends `config` with any of `width`, `height`, `fps`, `codec`, `bitrateKbps`, `maxBitrateKbps`:

```json
{"type":"config","width":2560,"height":1440,"fps":60,"codec":"h264","bitrateKbps":25000,"maxBitrateKbps":50000}
```

- If only `bitrateKbps` / `maxBitrateKbps` change, the host updates the encoder without restarting capture and replies `streaming`.
- If `width`, `height`, `fps` or `codec` change, the host restarts virtual display capture and encoder (new RTP SSRC, sequence numbers continue or restart; client must reset its depacketizer on `streaming`) and replies `streaming`.
- Omitted fields keep their current value.

### Client → Host messages

| type | fields | meaning |
|---|---|---|
| `hello` | `protocol`, `clientName`, `clientId`, `udpPort` | first message |
| `start` | `width`, `height`, `fps`, `codec`, `bitrateKbps`, `maxBitrateKbps` | start streaming |
| `config` | same subset as `start` | reconfigure stream (see above) |
| `keyframe` | – | request an IDR immediately |
| `feedback` | `lossPercent`, `jitterMs`, `rttMs`, `fps`, `decodedFps`, `droppedFrames`, `queueLatencyMs`, `decoderLoadPercent` (all optional numbers) | sent every 500 ms – 1 s; drives adaptive bitrate |
| `ping` | `id`, `t` | client monotonic timestamp in milliseconds; host echoes both fields unchanged in `pong` (client computes RTT as now − t) |
| `heartbeatAck` | `t` | echo of the host heartbeat `t` unchanged (host computes RTT as host monotonic now − t) |
| `stop` | – | stop streaming, destroy the virtual display, keep TCP open |
| `clipboardSet` | `text` | overwrite the Mac clipboard with the given text |
| `clipboardGet` | – | request the Mac clipboard; host replies `clipboardData` |

### Host → Client messages

| type | fields | meaning |
|---|---|---|
| `welcome` | `protocol`, `hostName`, `hostId`, `supportedCodecs`, `defaultWidth`, `defaultHeight`, `defaultFps`, `defaultBitrateKbps`, `maxBitrateKbps` | handshake reply |
| `streaming` | `width`, `height`, `fps`, `codec`, `bitrateKbps`, `maxBitrateKbps`, `ssrc`, `udpPort` | stream started / reconfigured |
| `stopped` | `reason` | stream stopped (virtual display removed) |
| `bitrate` | `bitrateKbps` | adaptive bitrate changed at runtime |
| `stats` | `t`, `captureMs`, `encodeMs`, `fps`, `bitrateKbps`, `rttMs`, `lossPercent`, `jitterMs`, `droppedFrames`, `hardwareEncoder`, `width`, `height`, `fpsTarget`, `codec` | every 1 s |
| `heartbeat` | `t` | host monotonic timestamp in milliseconds, every 1 s; client echoes `t` in `heartbeatAck` |
| `pong` | `id`, `t` | echo of client `ping` |
| `error` | `code`, `message` | protocol/state error; connection may stay open |
| `clipboardData` | `text` | reply to `clipboardGet` with the current Mac clipboard text |

Error codes: `badProtocol`, `notReady`, `busy`, `pairingRequired`, `invalidConfig`, `unsupportedCodec`, `capturePermissionDenied`, `virtualDisplayUnavailable`, `internalError`.

Timeouts: host closes a client after 5 s without any control message. The client should reconnect with exponential backoff (250 ms → 5 s). Connected clients send `feedback` and `ping` at least once per second.

## 3. Video channel (RTP/AVP over UDP)

Fixed 12-byte RTP header per RFC 3550:

```
 0                   1                   2                   3
 0 1 2 3 4 5 6 7 8 9 0 1 2 3 4 5 6 7 8 9 0 1 2 3 4 5 6 7 8 9 0 1
+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
|V=2|P|X|  CC   |M|     PT      |       Sequence Number         |
+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
|                           Timestamp                           |
+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
|                             SSRC                              |
+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
```

- `V=2`, `P=0`, `X=0`, `CC=0`.
- `PT=96` for H.264, `PT=97` for HEVC.
- `M=1` on the last RTP packet of an access unit (one video frame), `0` otherwise.
- `Timestamp`: 90 kHz clock derived from the frame presentation timestamp.
- `SSRC`: value from the latest `streaming` message.
- Maximum RTP packet size: 1400 bytes (header + payload). Sequence numbers increment by 1 per RTP packet.

### 3.1 H.264 (RFC 6184)

- Single NAL unit packets (NAL types 1–23): payload is the raw NAL unit (no start code).
- Fragmented NAL units (type 28, FU-A):
  - byte 0: FU indicator = `(nal[0] & 0xE0) | 28`
  - byte 1: FU header = `S<<7 | E<<6 | R<<5 | (nal[0] & 0x1F)`
  - bytes 2..: fragment bytes; max fragment = 1386 bytes.
- Parameter sets SPS (type 7) and PPS (type 8) are sent as single NAL unit packets **before every IDR access unit** (with the same RTP timestamp, M=0), and once at stream start.
- Keyframe detection: NAL type 5 (IDR). NAL type 6 (SEI) may precede the IDR in the same access unit.

### 3.2 HEVC (RFC 7798)

- Single NAL unit packets (NAL types 0–47): payload is the raw NAL unit including its 2-byte NAL header.
- Fragmented NAL units (type 49, FU):
  - bytes 0–1: PayloadHdr = original 2-byte HEVC NAL header with type replaced by 49:
    `b0 = (nal[0] & 0x81) | (49 << 1)`, `b1 = nal[1]`
  - byte 2: FU header = `S<<7 | E<<6 | FuType(6 bits)`, where FuType = `(nal[0] >> 1) & 0x3F`
  - bytes 3..: fragment bytes; max fragment = 1385 bytes.
- VPS (32), SPS (33) and PPS (34) are sent as single NAL unit packets before every IRAP access unit (types 19, 20, 21), and once at stream start.

### 3.3 Annex-B reconstruction

No Annex-B start codes are sent on the wire. For each access unit the client concatenates all NAL units (parameter sets first, then the access unit NAL units) as `00 00 00 01 <NAL>` and submits one Annex-B access unit per frame to its decoder. The client resets its reassembly buffer whenever `M=1` completes an access unit or when a new `streaming` message arrives.

## 4. Adaptive bitrate (host side)

The host runs an AIMD controller driven by `feedback`:

1. Packet loss > 3 % or host-measured RTT > max(80 ms, 2 × baseline): reduce bitrate by 15 %.
2. Packet loss > 1 %: reduce by 8 %.
3. Loss < 0.5 % and RTT healthy for ≥ 3 s: increase by 5 % per second up to `maxBitrateKbps`.
4. Minimum bitrate is `min(1000, bitrateKbps start)` / 1000 kbps; minimum change interval 1 s to avoid oscillation.

Bitrate changes are sent as `bitrate` messages and take effect in the encoder immediately (VTCompressionSession AverageBitRate / MF decoder handles any valid stream).

## 4a. Discovery (Phase 2 quick pairing)

The host advertises itself via mDNS/DNS-SD so clients can connect without typing an IP:

- Service type: `_fluentdisplay._tcp` (domain `local.`)
- Instance name: `Fluent Display on <hostName>` (ASCII)
- SRV port: the control port (default 47800)
- TXT record keys:
  `proto=1`, `host=<hostName>`, `id=<hostId>`, `width=<default>`, `height=<default>`,
  `fps=<default>`, `bitrate=<default kbit/s>`, `maxBitrate=<default kbit/s>`, `codecs=h264,hevc`,
  `ts=<Tailscale IPv4 of the host, if present>` (fallback address for clients on a VPN path)

Clients browse `_fluentdisplay._tcp`, resolve instance → IPv4/hostname + port + TXT, list the hosts in their UI and auto-connect when a single host (or a previously used host id) is available. Manual IP entry remains supported as a fallback (e.g. when multicast does not traverse a VPN/Tailscale path).

## 5. Security

- **Pairing (actief)**: de host toont een 6-cijferige PIN (CLI-log, menubalkapp en dashboard). Een client die nog geen token heeft, stuurt de PIN mee in `hello` (of de gebruiker voert hem in de PIN-dialoog van de client in). De host geeft een willekeurig 48-hex token terug in `welcome`; de client bewaart dat token (macOS: `UserDefaults`, Windows: `HKCU\Software\FluentDisplay\Token`, Android: SharedPreferences) en stuurt het bij volgende verbindingen mee. De host bewaart vertrouwde tokens en kan ze intrekken (`Revoke Paired Devices`). Onbekende clients krijgen `pairingRequired` en worden gesloten.
- **Transport-encryptie (nog niet actief)**: control (TCP) en video (UDP) gaan nog onversleuteld over het lokale netwerk; TLS 1.3 op het controlekanaal en versleutelde video staan als volgende beveiligingsstap gepland. Gebruik de app voorlopig alleen op vertrouwde netwerken.

## 6. Local automation API (host)

The host exposes a small local HTTP API on TCP 47802 (configurable with `--api-port`):

- `GET /status` → JSON: `state` (`stopped`/`listening`/`streaming`), `hostName`, `hostId`, `pairingEnabled`, `clients[]` (`name`, `address`, `streaming`, `rttMs`), `displays[]` (`client`, `displayID`, `width`, `height`, `fps`, `codec`, `bitrateKbps`) and aggregate `stats`.
- `POST /streams/stop` → stops all active streams and removes the virtual displays; connected clients reconnect automatically.

Useful for Home Assistant REST sensors/commands and scripts.
