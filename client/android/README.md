# Fluent Display – Android-client

Native Android-client (Kotlin, minSdk 26, targetSdk 34) voor Fluent Display protocol v1.
Primair gericht op 1280×720 @ 60 FPS H.264 over het lokale netwerk (Wi-Fi of USB-C Ethernet-adapter).

## Bouwen en installeren

```bash
./scripts/build-android.sh
adb install -r client/android/app/build/outputs/apk/debug/app-debug.apk
```

Vereist Android SDK (compileSdk 35) en JDK 17 (lokale `local.properties` met `sdk.dir`).

## Wat de app doet
- mDNS-detectie van Mac-hosts (`_fluentdisplay._tcp`) via NsdManager; toont gevonden hosts en verbindt automatisch (tik op de gevonden host om handmatig te verbinden).
- Handmatig host-IP + poort (47800) invullen kan altijd; onthoudt laatst gebruikte host in SharedPreferences.
- TCP-controlekanaal (hello/welcome/start/streaming/heartbeat/ping/pong/feedback/keyframe/bitrate/error/stop) met 500 ms ping + feedback; reconnect met backoff; automatisch opnieuw proberen bij `busy`.
- RTP/UDP-ontvanger met H.264 (single NAL + FU-A) en HEVC (single NAL + FU) depacketizer; bounded access-unit-buffer (max 2, oudste laten vallen), verliesdetectie + keyframe-aanvraag.
- Hardware-decodering via MediaCodec (`video/avc`, `c2.mtk.avc.decoder` op de geteste Lenovo Android tablet) direct naar een SurfaceView; output-drain toont alleen het nieuwste frame (stale frames worden niet gepresenteerd).
- Volledig scherm (immersive), aspect-correcte weergave, 16:9, overlay met echte metingen (FPS, decode/render/queue/input-to-photon, bitrate, packet loss, jitter, dropped frames, RTT, decoder), overlay aan/uit (onthouden).
- Netwerk-sockets worden aan het Wi-Fi-netwerk gebonden om een actieve VPN te omzeilen; lukt dat niet (EPERM bij VPN-lockdown), dan valt de client na 2,5 s zonder UDP-pakketten terug op het Tailscale-IP van de Mac uit de mDNS-TXT (`ts`).

## Getest op Lenovo Android tablet (Android 15, MediaTek MT8786)
- mDNS-detectie van "Fluent Display on Mac" (192.168.1.10:47800) en automatische verbinding.
- Live 720p60 H.264-stream met bewegend beeld: 53–56 fps, decode fps gelijk, 0,00% packet loss, decode ~14 ms (incl. wachtrij), render ~1,5 ms, input-to-photon ~16 ms, hardwaredecoder `c2.mtk.avc.decoder`, `streaming` status en overlay werken.
- 8 unit tests voor RTP-depacketizer (single/FU-A/HEVC/verlies/parameter sets) slagen via `./gradlew :app:testDebugUnitTest`.

## USB-C
Een USB-C-kabel direct tussen Android en Mac is geen standaard netwerkverbinding. Voor bedrade snelheid: USB-C → Ethernet-adapter op de tablet + Ethernet-kabel naar de Mac (of router); de app gebruikt dan gewoon dat netwerk (mDNS of handmatig IP). Over Wi-Fi 5 GHz is 720p60 (12–20 Mbps) ruim voldoende.
