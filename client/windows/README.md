# Fluent Display – Windows-client

Status: **Fase 2 (Windows-client MVP)**. `fluent-display.exe` is een echte Win32-client voor het
Fluent Display protocol v1: TCP-control, RTP/UDP-video (H.264 en HEVC), Media Foundation-decoding,
D3D11/DXVA, **mDNS/DNS-SD-discovery met automatische koppeling**, **pairing met token/PIN** en
een Win32-UI met live statistieken. De client start standaard met auto-connect aan en zoekt via
de Windows DNS-SD API naar `_fluentdisplay._tcp.local`.

De client is primair afgestemd op **1280x720 @ 60 FPS H.264** (Balanced: 12/20 Mbps, Low Latency:
8/15 Mbps). 1080p en 1440p blijven handmatig kiesbaar, maar zijn geen standaard.

## Bouwen

Vereist Visual Studio 2022 Build Tools (MSVC x64) en Windows SDK 10.0.26100.0 of nieuwer.

```powershell
cmake -S . -B build -G "Visual Studio 17 2022" -A x64
cmake --build build --config Release --parallel
ctest --test-dir build -C Release --output-on-failure
```

Targets:

| Target | Soort | Beschrijving |
| --- | --- | --- |
| `fluent-display` | Win32 GUI (`WIN32`) | De client; geen consolevenster. CLI-opties werken via argumenten. |
| `fluent-display-tests` | Console | Unit tests voor JSON/control-framing, RTP-depacketizers (H.264 single/FU-A, HEVC single/FU), ssrc/PT-validatie, seq-gaps, bounded queue. |
| `fluent_core` | Static library | Gedeelde kern (logging, JSON, protocol, RTP, queue). |

De oude fase-1-probe (`fluent_probe`) is vervangen door deze targets.

## CLI

`fluent-display.exe` is een GUI-subsysteem-app. Resultaten worden gelogd met `--log <bestand>` en
`--stats <bestand>` (key=value-eindrapport); `--console` opent optioneel een console voor CLI-gebruik.

```text
fluent-display.exe [--host <ip>] [--port 47800] [--connect | --no-auto-connect] [--fullscreen]
                   [--profile low-latency|balanced|high-quality|battery-saver]
                   [--codec h264|hevc] [--bitrate <kbps>] [--max-bitrate <kbps>]
                   [--width <px> --height <px> --fps <n>]
                   [--vsync on|off] [--no-overlay] [--duration <seconden>]
                   [--pairing-pin <6 cijfers>] [--token <hex>]
                   [--log <bestand>] [--stats <bestand>] [--console] [--help]
```

- **Pairing**: de client stuurt in `hello` het opgeslagen token mee (`HKCU\Software\FluentDisplay\Token`,
  REG_SZ) en/of een `pairingPin`. Een PIN wordt **nooit** opgeslagen of gelogd; een token en PIN
  worden in logs gemaskeerd. Bij `error` met code `pairingRequired` toont de client een modale
  dialoog (6 cijfers, OK/Annuleer) en verbindt opnieuw met de ingevoerde PIN. Bij een geldige PIN
  bevat `welcome` een nieuw `token`; dat wordt direct opgeslagen en de PIN wordt uit het geheugen
  gewist. Ongeldige PIN → dialoog opnieuw; Annuleren → status "Niet gepaired". `--pairing-pin`
  (eenmalig, voor automatische pairing) en `--token` (optionele override) werken ook via de CLI.

- **Auto-connect staat standaard aan**: bij het starten wordt eerst ~1,8 s mDNS-discovery
  afgewacht. Daarna wordt automatisch verbonden met (in volgorde) de eerder verbonden host-ID
  (`HKCU\Software\FluentDisplay\LastHostId`), de gekozen host in de lijst, of de eerste gevonden
  host. Is er geen mDNS-host gevonden, dan valt de client terug op het handmatige adres
  (`--host`, of standaard `100.64.0.1:47800`).
- `--host <ip>` forceert een handmatig adres en slaat de mDNS-keuze voor auto-connect over
  (`192.168.1.10` of `100.64.0.1` zijn beide handmatig kiesbaar).
- `--connect` is toegestaan voor compatibiliteit en betekent hetzelfde als de standaard
  auto-connect; `--no-auto-connect` schakelt automatisch verbinden uit (de mDNS-lijst wordt wel
  gevuld).
- `--fullscreen` start borderless volledig scherm. F11 (of dubbelklik op de video) schakelt
  fullscreen; Esc verlaat fullscreen. F1 schakelt de statistieken-overlay.
- `--vsync` staat standaard **uit** (`SyncInterval 0`, flip-model). `--vsync on` schakelt VSync in.
- `--width/--height/--fps` zijn optionele overrides voor o.a. testen (bijv. 1080p).
- `--duration N` verbreekt na N seconden de verbinding en schrijft het eindrapport.
- Diagnostische omgevingsvariabelen: `FLUENT_FORCE_SOFTWARE=1` forceert het software-decoderpad;
  `FLUENT_DUMP_AU=<pad>` dumpt de eerste drie access units als ruwe Annex-B.

Voorbeeld (standaard 720p60 Balanced, volledig scherm, 20 seconden):

```powershell
.\build\Release\fluent-display.exe --connect --fullscreen --duration 20 `
  --log test-output\run.log --stats test-output\run-stats.txt
```

## UI

Licht, Fluent-achtig hoofdvenster (Segoe UI, witte kaarten, accentkleur) met:

- **Host-IP + poort**, **Connect/Disconnect** en **Beschikbare Macs (mDNS)**: een automatisch
  bijgewerkte keuzelijst met gevonden services (`Fluent Display on <host> — <ip>:<poort>`).
  De lijst wordt gevuld via `DnsServiceBrowse` + `DnsServiceResolve`; een klik op een host vult
  IP/poort en verbindt direct (of schakelt over als er al een verbinding is). Verdwenen services
  worden automatisch uit de lijst verwijderd.
- **Kwaliteitsprofiel**:

  | Profiel | Resolutie / fps | Startbitrate | Max bitrate |
  | --- | --- | --- | --- |
  | Low Latency | 1280x720 @ 60 | 8 Mbps | 15 Mbps |
  | Balanced (standaard) | 1280x720 @ 60 | 12 Mbps | 20 Mbps |
  | High Quality | 2560x1440 @ 60 | 25 Mbps | 50 Mbps |
  | Battery Saver | 1280x720 @ 30 | 3.5 Mbps | 8 Mbps |

- **Codec**: H.264 (standaard) of HEVC.
- **Resolutie**: `Profiel (auto)` (standaard, dus 720p60), `1280 x 720`, `1920 x 1080`,
  `2560 x 1440`, of `Aangepast WxH@fps` bij CLI-overrides. Een profielkeuze zet de resolutie terug
  naar de profielwaarde; 1080p is handmatig kiesbaar.
- **Klembord (alleen tekst)**: knoppen **Windows → Mac** en **Mac → Windows**, plus de
  sneltoetsen **Ctrl+Alt+C** (Windows-klembord CF_UNICODETEXT naar de Mac via `clipboardSet`) en
  **Ctrl+Alt+V** (Mac-klembord opvragen met `clipboardGet`; `clipboardData` wordt in het
  Windows-klembord gezet). Werkt ook in fullscreen; leeg klembord of geen verbinding geeft een
  nette statusmelding. Klembordinhoud wordt niet gelogd.
- **Fullscreen**, **VSync** (standaard uit), **Overlay (F1)** en **Start met Windows (fullscreen)**.
  Die laatste schrijft/verwijdert `HKCU\Software\Microsoft\Windows\CurrentVersion\Run\FluentDisplay`
  met `"<volledig pad naar fluent-display.exe>" --connect --fullscreen`. De standaardwaarde is
  **uit** (veilig); de checkbox-status wordt bij het starten uit het register gelezen en is dus
  persistent.
- **Streamstatistieken (live)**: resolutie, FPS (rx/decoded/rendered), codec, bitrate (host + gemeten),
  decode ms, render ms, queue/input-to-photon, packet loss/jitter, dropped frames, RTT,
  decoderbelasting, verbindingstype en MFT.
- **Video-overlay** (top-level layered venster boven de flip-swapchain): decode fps, render fps,
  receive fps, input-to-photon-schatting, decode/renders/queue/load, loss/jitter/RTT, frametellers,
  decoder MFT en modus. In fullscreen verdwijnt de overlay na 4 seconden zonder muisbeweging en
  verschijnt weer bij muisbeweging; F1 schakelt handmatig.

## Architectuur

Zes samenwerkende onderdelen:

0. **mDNS/DNS-SD-discovery** (`src/discovery.cpp`): eigen achtergrondthread die via de Windows
   DNS-SD API (`dnsapi.dll`, `DnsServiceBrowse` op `_fluentdisplay._tcp.local` en per gevonden
   instantie `DnsServiceResolve`) naam, IPv4-adres, poort en TXT (`proto`, `host`, `id`, `width`,
   `height`, `fps`, `bitrate`, `maxBitrate`, `codecs`) ophaalt. De client bindt zelf geen poort
   5353. Resolves worden elke 3 s ververst; bij time-out (2,2 s) of mislukte resolve wordt een host
   na twee respectievelijk vier pogingen als offline/verwijderd gemarkeerd. De UI-lijst en
   automatische koppeling gebruiken altijd het IPv4-adres uit `DnsServiceResolve`. Wijzigingen
   worden via `PostMessage` naar de UI-thread gemarshalt; annuleren bij afsluiten gebruikt de
   oorspronkelijke `DNS_SERVICE_CANCEL`-locaties.
1. **Controlthread** (`src/protocol.cpp`): niet-blokkerende TCP-client met 4-byte big-endian
   lengteframing. `hello` (met token en/of pairingPin) → `welcome` (met eventueel nieuw token) →
   `start`; verwerkt `streaming`, `heartbeat` (direct
   `heartbeatAck`), `pong`, `stats`, `bitrate`, `stopped`, `error`. Stuurt elke 500 ms `feedback`
   (lossPercent, jitterMs, rttMs, fps, decodedFps, droppedFrames, queueLatencyMs,
   decoderLoadPercent), elke seconde `ping` (RTT via echo `t`), `keyframe` bij start, packet loss,
   queue-overflow en decoderstall, en `config` bij UI-wijzigingen. Onverwachte disconnect →
   reconnect met backoff 250 ms → 500 → 1000 → 2000 → 4000 → 5000 ms (na een geslaagde sessie weer
   vanaf 250 ms). Bij elke `streaming`-message: depacketizer resetten, nieuwe ssrc/PT/afmetingen
   overnemen en keyframe aanvragen. **Liveness-watchdog**: elk volledig ontvangen
   control-bericht (heartbeat, stats, pong, ...) werkt de laatste-berichttijd bij; na 3 seconden
   zonder enig bericht sluit de client de socket en behandelt dit direct als disconnect, ook als
   TCP nog open is. Bij disconnect/time-out/`stopped` worden decoder, wachtrij en mailbox
   direct gereset (generatienummer tegen stale frames) en toont de renderthread onmiddellijk een
   zwart statusscherm met "Verbinding verbroken — opnieuw verbinden…" (D2D/DirectWrite), zodat
   nooit een bevroren laatste frame blijft staan. Daarna volgt de bestaande reconnect/backoff.
2. **UDP-ontvanger + RTP-sessie** (`src/rtp.cpp`): bindt `0.0.0.0:0` (ephemeral), poort in `hello`.
   Valideert RTP-header (`V=2,P=0,X=0,CC=0`), ssrc en payloadtype (96 H.264 / 97 HEVC).
   `RtpStats` meet seq-gaps, verlies per interval, RFC3550-jitter (90 kHz), ontvangst-fps en
   -bitrate. H.264-depacketizer: single NAL (1–23) + FU-A (28); HEVC: single NAL (0–47) + FU (49).
   Per access unit (tot markerbit) wordt Annex-B opgebouwd; SPS/PPS resp. VPS/SPS/PPS worden
   bewaard en meegegeven voor decoderconfiguratie. AU's zijn begrensd (max. 4 MiB, 1024 NALs);
   onvolledige/corrupte AU's (seq-gap, timestampwissel zonder marker, open FU) worden direct
   gedropt en vragen een keyframe. **Framewachtrij: max. 2 access units**; bij overloop valt de
   oudste af en wordt direct een keyframe aangevraagd. Geen jitterbuffer. Wel een kleine
   **RTP-reorderbuffer** (max. 3 packets / 3 ms) zodat licht verwisselde UDP-pakketten niet
   meteen als verlies tellen. Bij een echt seq-gat wordt vrijwel direct (`keyframe`, max. 40/s)
   een keyframe aangevraagd; de depacketizer gooit daarna alle niet-IDR-frames weg tot een
   keyframe, en de decoder wordt vóór dat keyframe geflusht/gereset (`decoderResetRequired`),
   zodat corrupte referentieframes nooit worden getoond en de weergave direct na het keyframe
   weer doorgaat.
3. **Decodethread** (`src/media.cpp`): Media Foundation MFT (`MFTEnumEx` H.264/HEVC; hardware-only
   eerst, anders D3D11-manager-pad, met duidelijke software-fallback). Low-latency:
   `MFCreateAttributes` + `MF_LOW_LATENCY=TRUE` op de MFT-attribuutstore
   (`IMFTransform::GetAttributes`), `CODECAPI_AVLowLatencyMode=1` (H.264: `VT_UI4`, anders
   `VT_BOOL`), `MFT_MESSAGE_SET_D3D_MANAGER`, `MF_MT_MPEG_SEQUENCE_HEADER`,
   `NOTIFY_BEGIN_STREAMING`/`NOTIFY_START_OF_STREAM`. **Max. 2 frames in flight**; `PROCESSOUTPUT`
   wordt na elke input volledig gedraind. Output via `IMFDXGIBuffer` → `ID3D11Texture2D` (GPU,
   geen readback/copy) of bij software-fallback CPU-buffer → NV12-staging → `CopyResource` →
   uploadtextuur. Elke gedecodeerde output gaat naar een **enkelvoudige "laatste frame"-mailbox**;
   een nieuwer frame verdringt een nog niet gepresenteerd ouder frame direct (geteld als
   `decodedSuperseded`/dropped). Geen framebuffer-opbouw.
4. **Renderthread** (`src/media.cpp`): eigen thread, pakt altijd het meest recente frame uit de
   mailbox. D3D11 `ID3D11VideoProcessor` (NV12 → BGRA, `VideoProcessorBlt`) schaalt aspect-correct
   naar de swapchain, inclusief borderless fullscreen. Swapchain: **`DXGI_SWAP_EFFECT_FLIP_DISCARD`**,
   `BufferCount=2` (minimum voor flip-discard), `IDXGISwapChain2::SetMaximumFrameLatency(1)` en
   `DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT`; vóór renderen wordt kort (max. 4 ms) op de
   `FrameLatencyWaitableObject` gewacht zodat de presentatiewachtrij niet volloopt. Present met
   **SyncInterval 0** (standaard) of 1 (VSync aan). De D3D11-swapchain rendert direct in de
   vensterbackbuffer; de video-processor doet de opschaling in hardware. Geen extra 1080p-tussenbuffer.
5. **UI-thread** (`src/app.cpp`): venster, controls, overlay, config-wijzigingen, fullscreen,
   timeBeginPeriod(1) en het eindrapport.

### Metingen (allemaal echt, geen synthetische waarden)

- **QPC** (`NowUs`/`NowMs`) voor alle tijden; `timeBeginPeriod(1)` (winmm) actief zolang de client draait.
- `queueLatencyMs`: van voltooide AU (laatste RTP-packet) tot start decoderen.
- `decodeMs`: EMA van gemeten QPC-tijd in `ProcessInput` + `ProcessOutput` per gedecodeerd frame.
- `renderMs`: EMA van QPC-tijd voor video-processor-views, clear, `VideoProcessorBlt` (exclusief
  wachten op VSync/presentatie).
- `inputToPhotonMs`: gemeten van RTP-ontvangst van de AU tot terugkeer van `Present`
  (EMA). Dit is een schatting van input-to-photon; de daadwerkelijke scanout-vertraging van het
  paneel zit hier niet in. Het eindrapport bevat ook de som `queue + decode + render`.
- `decodedFps` / `renderedFps`: per seconde gemeten uit frametellers; daarnaast `*_peak`,
  `decode_active_seconds` en `overall_*_fps` in het eindrapport.
- `decoderLoadPercent`: aandeel van de decode-thread-tijd dat in `ProcessInput`/`ProcessOutput` zit.
- `lossPercent` (interval), `jitterMs` (RFC3550), `recvFps`, `recvBitrateKbps`: uit RTP-pakketten.

## Unit tests

`fluent-display-tests.exe` bevat 15 tests (3571 checks) voor o.a.:

- JSON-parser/serializer (escapes, Unicode, ongeldige invoer) en control-framing (lengte-prefix,
  byte-voor-byte fragmentatie, meerdere frames, ongeldige lengtes, `hello`/`start`/`config`).
- RTP-headerparsing; H.264 single NAL + FU-A (start/midden/eind, start+end in één packet);
  HEVC single NAL + FU (incl. parameter sets via FU); keyframe-detectie (IDR / IRAP).
- Corruptie en herstel: seq-gap midden in FU, orphan FU, STAP-A/AP (niet ondersteund), timestampwissel
  zonder marker, 4 MiB-grens, herstel met nieuw keyframe.
- `RtpStats` (seq-wrap 65535→0, duplicaten, verlies, fps/bitrate), bounded `FrameQueue`
  (standaardcapaciteit 2, oudste valt af), en `RtpSession` end-to-end (ssrc/PT-validatie,
  stream-reset, ssrc-wissel).

## Lokaal end-to-end testen (zonder Mac-host)

`test-output/fake_host.py` is een lokale protocol-v1-testhost die een met ffmpeg gemaakte H.264
Annex-B stream packetiseert (single NAL/FU-A). Handig om de clientpijplijn deterministisch op
60 fps te testen:

```powershell
ffmpeg -y -f lavfi -i "testsrc2=size=1280x720:rate=60" -t 5 -c:v libx264 -preset ultrafast `
  -tune zerolatency -pix_fmt yuv420p -g 60 -bf 0 -x264-params "aud=1:repeat-headers=1" `
  -f h264 test-output\local-720p.h264
python test-output\fake_host.py --h264 test-output\local-720p.h264 --fps 60
# in een tweede terminal:
.\build\Release\fluent-display.exe --host 127.0.0.1 --connect --fullscreen --duration 8 `
  --log test-output\local.log --stats test-output\local-stats.txt
```

`FLUENT_FORCE_SOFTWARE=1` test het software-fallbackpad (CPU-decode + NV12-upload + VideoProcessorBlt).

## mDNS lokaal testen

`test-output/mdns_register.cpp` (alleen lokaal testhulpmiddel) adverteert via dezelfde Windows
DNS-SD API een service `Fluent Display on Mac._fluentdisplay._tcp.local` met de Mac-TXT-waarden.
Daarmee is browse/resolve/auto-connect/offline-detectie end-to-end getest zonder Mac op hetzelfde
L2-netwerk. `test-output/fake_host.py --bind 0.0.0.0` levert daarbij de 720p60 H.264-stream.

## Bekende aandachtspunten

- **mDNS over Tailscale / subnetrouter**: mDNS multicast werkt alleen op het lokale netwerk.
  De Mac-host adverteert aantoonbaar (een unicast mDNS-query vanaf deze machine naar
  `192.168.1.10:5353` levert de PTR `Fluent Display on Mac`), maar de Windows-client zit op
  Wi-Fi `192.168.50.x` en bereikt de Mac via de Tailscale-subnetrouter; `DnsServiceBrowse` ziet
  die service daardoor niet. Auto-connect valt in dat geval terug op het handmatige adres
  `100.64.0.1:47800`. Op hetzelfde L2-netwerk (of met een mDNS-reflector) vult de client de
  lijst en verbindt automatisch via het DNS-SD IPv4-adres.
- **LAN-adres versus Tailscale-adres op deze client**: verbinden met `192.168.1.10:47800` werkt
  voor TCP/control (via de Tailscale-subnetrouter), maar in deze omgeving kwam UDP-video daar niet
  aan; met `100.64.0.1:47800` werken control én video. Daarom is dat adres de fallback-default.
- **Mac-host bij statisch virtueel scherm**: de host levert frames in bursts (bij start, bij
  schermupdates en na keyframe-aanvragen) en pauzeert als het virtuele scherm niet verandert.
  Daardoor wisselen fps-metingen tussen burstpieken (~57–60 fps) en 0 fps in stille seconden.
  De client vraagt na een decoderstall automatisch een nieuw keyframe.
- **Flip-model**: `DXGI_SWAP_EFFECT_FLIP_DISCARD` vereist minimaal 2 buffers; `SetMaximumFrameLatency(1)`
  begrenst het aantal frames in de presentatiewachtrij tot 1.
- **Decoder-buffering**: de Microsoft H.264/HEVC-decoder heeft met `MF_LOW_LATENCY` in de praktijk
  max. 2 frames in flight nodig; hij buffert intern kort (o.a. voor `MF_E_TRANSFORM_STREAM_CHANGE`).
  Bij 1080p levert de MFT een NV12-textuur van 1920x1088 (zichtbaar 1920x1080); de renderer gebruikt
  de zichtbare afmetingen voor aspect ratio en bron-rect.
- **HEVC**: de `HEVCVideoExtension` levert eigen outputsamples (`MFT_OUTPUT_STREAM_PROVIDES_SAMPLES`);
  de client laat de MFT die samples leveren en accepteert geen caller-sample (dat geeft `E_INVALIDARG`).
- **Geen mDNS-hostdetectie**: de lijst met beschikbare hosts is een placeholder; verbinden gaat via
  host-IP en poort.

## Bestanden

- `CMakeLists.txt` – targets, compileer- en linkopties.
- `src/common.h/.cpp` – logging, QPC-tijd, UTF-8/UTF-16, profielen, `Metrics`, verbindingstype.
- `src/discovery.h/.cpp` – Windows DNS-SD browse/resolve-discovery, TXT-parsing, online/offline-
  detectie en `DiscoveredHost`-lijst.
- `src/protocol.h/.cpp` – JSON, control-framing, `ControlClient`.
- `src/rtp.h/.cpp` – RTP-parser, `RtpStats`, `FrameQueue` (max. 2), H.264/HEVC-depacketizer,
  `RtpSession`, `UdpReceiver`.
- `src/media.h/.cpp` – D3D11-device, flip-model swapchain, Media Foundation-decoderpijplijn,
  decode- en renderthread, video processor, overlay-onafhankelijke rendering.
- `src/app.h/.cpp` – Win32-UI, overlay, fullscreen, configuratie, samenvattingsrapport.
- `src/main.cpp` – `wWinMain`, CLI-parser, console/log-initialisatie.
- `tests/test_main.cpp` – unit tests.
- `test-output/` – (gitignored) logs, eindrapporten, screenshots en de lokale fake host.
