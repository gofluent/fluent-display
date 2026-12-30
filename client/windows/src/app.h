#pragma once

#include "common.h"

#include <optional>
#include <string>

namespace fd {

struct LaunchOptions {
    // Standaard het directe Tailscale-adres van de Mac-host. Op deze client bleek
    // 192.168.1.10 wel voor control te werken, maar kwam UDP-video via de
    // Tailscale-subnetrouter niet aan; 100.64.0.1 levert beide.
    std::wstring host = L"100.64.0.1";
    bool hostExplicit = false;  // --host is meegegeven: handmatig verbinden, geen mDNS-auto-connect
    int port = 47800;
    bool autoConnect = true;    // standaard aan: mDNS-discovery + automatisch verbinden
    bool fullscreen = false;
    int profileIndex = 1;  // Balanced
    VideoCodec codec = VideoCodec::H264;
    std::optional<int> width;
    std::optional<int> height;
    std::optional<int> fps;
    std::optional<int> bitrateKbps;
    std::optional<int> maxBitrateKbps;
    int durationSec = 0;  // 0 = geen automatische afsluiting
    bool vsync = false;  // standaard uit: Present met SyncInterval 0 voor laagste input-latency
    bool showOverlay = true;
    bool console = false;
    std::wstring logPath;
    std::wstring statsPath;
    std::wstring pairingPin;  // CLI --pairing-pin: eenmalige PIN voor automatische pairing (nooit opslaan/loggen)
    std::wstring token;       // CLI --token: optionele token-override (wordt na succes opgeslagen)
};

// Maakt het hoofdvenster, start de media-thread en draait de Win32-messagelus.
int RunApplication(HINSTANCE instance, const LaunchOptions& options);

}  // namespace fd
