// Fluent Display - Windows-client (Fase 2).
// Win32 GUI-app zonder console; optioneel met CLI-argumenten en gelogde uitvoer.

#include "app.h"
#include "common.h"

#include <shellapi.h>

#include <cstdlib>
#include <string>
#include <vector>

namespace {

void EnableConsoleOutput() {
    if (!AttachConsole(ATTACH_PARENT_PROCESS)) {
        AllocConsole();
    }
    FILE* file = nullptr;
    freopen_s(&file, "CONOUT$", "w", stdout);
    freopen_s(&file, "CONOUT$", "w", stderr);
    freopen_s(&file, "CONIN$", "r", stdin);
    SetConsoleOutputCP(CP_UTF8);
    fd::Logger::Instance().SetConsoleEnabled(true);
}

void PrintUsage() {
    const wchar_t* usage =
        L"Fluent Display - Windows-client\n"
        L"\n"
        L"Gebruik: fluent-display.exe [opties]\n"
        L"  --host <ip>                 Handmatig hostadres (override; standaard automatisch via mDNS)\n"
        L"  --port <poort>              TCP-controlpoort (standaard 47800)\n"
        L"  --connect                   Automatisch verbinden bij opstarten (standaard al aan)\n"
        L"  --no-auto-connect           Niet automatisch verbinden; alleen mDNS-lijst vullen\n"
        L"  --fullscreen                Start borderless volledig scherm\n"
        L"  --profile <naam>            low-latency (720p60 8/15) | balanced (720p60 12/20, standaard) |\n"
        L"                              high-quality (1440p60 25/50) | battery-saver (720p30 3.5/8)\n"
        L"  --codec <naam>              h264 | hevc\n"
        L"  --bitrate <kbps>            Overschrijf bitrate van het profiel\n"
        L"  --max-bitrate <kbps>        Overschrijf maxBitrateKbps van het profiel\n"
        L"  --width <px> --height <px> --fps <n>   Optionele resolutie/fps-override (standaard 720p60; bijv. 1920 1080)\n"
        L"  --pairing-pin <6 cijfers>   Eenmalige PIN voor automatische pairing (wordt niet opgeslagen)\n"
        L"  --token <hex>               Optioneel: pairing-token overschrijven (wordt opgeslagen in HKCU)\n"
        L"  --vsync on|off              VSync aan/uit (standaard uit: Flip-model, SyncInterval 0)\n"
        L"  --no-overlay                Start met verborgen statistieken-overlay (F1 schakelt)\n"
        L"  --duration <seconden>       Sluit automatisch af na N seconden (samenvatting wordt gelogd)\n"
        L"  --log <bestand>             Schrijf logboek naar bestand\n"
        L"  --stats <bestand>           Schrijf eindrapport (key=value) naar bestand\n"
        L"  --console                   Toon logboek op een console (voor CLI-gebruik)\n"
        L"  --help                      Deze tekst\n";
    if (fd::Logger::Instance().LogPath().empty()) {
        MessageBoxW(nullptr, usage, L"Fluent Display - hulp", MB_OK | MB_ICONINFORMATION);
    } else {
        std::wstring text = usage;
        fd::LogInfo(fd::WideToUtf8(text));
    }
}

bool ParseInt(const wchar_t* text, int& out) {
    if (text == nullptr || *text == L'\0') {
        return false;
    }
    wchar_t* end = nullptr;
    const long value = wcstol(text, &end, 10);
    if (end == text || *end != L'\0') {
        return false;
    }
    out = static_cast<int>(value);
    return true;
}

}  // namespace

int WINAPI wWinMain(HINSTANCE instance, HINSTANCE, PWSTR, int) {
    int argc = 0;
    LPWSTR* argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    std::vector<std::wstring> args;
    for (int i = 1; i < argc; ++i) {
        args.emplace_back(argv[i]);
    }
    if (argv != nullptr) {
        LocalFree(argv);
    }

    // Eerste pass: console en logbestand openen zodat ook parserwaarschuwingen gelogd worden.
    bool console = false;
    std::wstring logPath;
    bool help = false;
    for (size_t i = 0; i < args.size(); ++i) {
        if (args[i] == L"--console") {
            console = true;
        } else if (args[i] == L"--log" && i + 1 < args.size()) {
            logPath = args[++i];
        } else if (args[i] == L"--help" || args[i] == L"-h") {
            help = true;
        }
    }
    if (console) {
        EnableConsoleOutput();
    }
    auto& logger = fd::Logger::Instance();
    if (!logPath.empty()) {
        if (!logger.OpenFile(logPath)) {
            if (console) {
                std::fprintf(stderr, "Kon logbestand niet openen: %s\n", fd::WideToUtf8(logPath).c_str());
            }
        }
    }
    if (help) {
        PrintUsage();
        logger.CloseFile();
        return 0;
    }

    fd::LaunchOptions options;
    auto fail = [&](const std::string& message) {
        fd::LogError("argumentfout: " + message);
        if (console) {
            std::fprintf(stderr, "Fout: %s\n", message.c_str());
        }
        options.autoConnect = false;
    };

    for (size_t i = 0; i < args.size(); ++i) {
        const std::wstring& arg = args[i];
        auto needValue = [&](const wchar_t* name) -> const wchar_t* {
            if (i + 1 >= args.size()) {
                fail("waarde ontbreekt voor " + fd::WideToUtf8(name));
                return nullptr;
            }
            return args[++i].c_str();
        };
        if (arg == L"--host") {
            if (const wchar_t* value = needValue(L"--host")) {
                options.host = value;
                options.hostExplicit = true;
            }
        } else if (arg == L"--no-auto-connect" || arg == L"--no-connect") {
            options.autoConnect = false;
        } else if (arg == L"--port") {
            int port = 0;
            if (const wchar_t* value = needValue(L"--port")) {
                if (ParseInt(value, port) && port >= 1 && port <= 65535) {
                    options.port = port;
                } else {
                    fail("ongeldige --port");
                }
            }
        } else if (arg == L"--connect") {
            options.autoConnect = true;
        } else if (arg == L"--fullscreen") {
            options.fullscreen = true;
        } else if (arg == L"--profile") {
            if (const wchar_t* value = needValue(L"--profile")) {
                const std::string name = fd::ToLowerAscii(fd::WideToUtf8(value));
                if (const fd::QualityProfile* profile = fd::FindProfileByCliName(name)) {
                    size_t count = 0;
                    const fd::QualityProfile* profiles = fd::GetQualityProfiles(count);
                    for (size_t j = 0; j < count; ++j) {
                        if (&profiles[j] == profile) {
                            options.profileIndex = static_cast<int>(j);
                            break;
                        }
                    }
                } else {
                    fail("ongeldig --profile (low-latency|balanced|high-quality|battery-saver)");
                }
            }
        } else if (arg == L"--pairing-pin") {
            if (const wchar_t* value = needValue(L"--pairing-pin")) {
                const std::wstring pin = value;
                bool valid = pin.size() == 6;
                for (wchar_t c : pin) {
                    if (c < L'0' || c > L'9') {
                        valid = false;
                    }
                }
                if (valid) {
                    options.pairingPin = pin;
                } else {
                    fail("ongeldige --pairing-pin (precies 6 cijfers)");
                }
            }
        } else if (arg == L"--token") {
            if (const wchar_t* value = needValue(L"--token")) {
                options.token = value;
            }
        } else if (arg == L"--codec") {
            if (const wchar_t* value = needValue(L"--codec")) {
                const std::string name = fd::ToLowerAscii(fd::WideToUtf8(value));
                if (name == "h264" || name == "avc") {
                    options.codec = fd::VideoCodec::H264;
                } else if (name == "hevc" || name == "h265") {
                    options.codec = fd::VideoCodec::HEVC;
                } else {
                    fail("ongeldige --codec (gebruik h264 of hevc)");
                }
            }
        } else if (arg == L"--bitrate") {
            int value = 0;
            if (const wchar_t* text = needValue(L"--bitrate")) {
                if (ParseInt(text, value) && value > 0) {
                    options.bitrateKbps = value;
                } else {
                    fail("ongeldige --bitrate");
                }
            }
        } else if (arg == L"--max-bitrate") {
            int value = 0;
            if (const wchar_t* text = needValue(L"--max-bitrate")) {
                if (ParseInt(text, value) && value > 0) {
                    options.maxBitrateKbps = value;
                } else {
                    fail("ongeldige --max-bitrate");
                }
            }
        } else if (arg == L"--width") {
            int value = 0;
            if (const wchar_t* text = needValue(L"--width")) {
                if (ParseInt(text, value) && value >= 16 && value <= 7680) {
                    options.width = value;
                } else {
                    fail("ongeldige --width");
                }
            }
        } else if (arg == L"--height") {
            int value = 0;
            if (const wchar_t* text = needValue(L"--height")) {
                if (ParseInt(text, value) && value >= 16 && value <= 4320) {
                    options.height = value;
                } else {
                    fail("ongeldige --height");
                }
            }
        } else if (arg == L"--fps") {
            int value = 0;
            if (const wchar_t* text = needValue(L"--fps")) {
                if (ParseInt(text, value) && value >= 1 && value <= 240) {
                    options.fps = value;
                } else {
                    fail("ongeldige --fps");
                }
            }
        } else if (arg == L"--vsync") {
            if (const wchar_t* value = needValue(L"--vsync")) {
                const std::wstring v = value;
                if (v == L"on" || v == L"1" || v == L"aan") {
                    options.vsync = true;
                } else if (v == L"off" || v == L"0" || v == L"uit") {
                    options.vsync = false;
                } else {
                    fail("ongeldige --vsync (on|off)");
                }
            }
        } else if (arg == L"--no-overlay") {
            options.showOverlay = false;
        } else if (arg == L"--duration") {
            int value = 0;
            if (const wchar_t* text = needValue(L"--duration")) {
                if (ParseInt(text, value) && value >= 1 && value <= 86400) {
                    options.durationSec = value;
                } else {
                    fail("ongeldige --duration");
                }
            }
        } else if (arg == L"--stats") {
            if (const wchar_t* value = needValue(L"--stats")) {
                options.statsPath = value;
            }
        } else if (arg == L"--console") {
            options.console = true;
        } else if (arg == L"--log") {
            (void)needValue(L"--log");
        } else {
            fail("onbekend argument: " + fd::WideToUtf8(arg));
        }
    }
    options.console = console;
    options.logPath = logPath;

    logger.SetVerbose(true);
    fd::LogInfo("Fluent Display Windows-client start (Fase 2 MVP)");
    const fd::QualityProfile* chosenProfile = fd::FindProfileByIndex(options.profileIndex);
    fd::LogInfo(fd::Format("opties: host=%s (expliciet=%s) poort=%d auto-connect=%s fullscreen=%s profiel=%s (%dx%d@%d %d/%d kbps) codec=%s duration=%d vsync=%s overlay=%s pairing-pin=%s token-override=%s",
                           fd::WideToUtf8(options.host).c_str(), options.hostExplicit ? "ja" : "nee", options.port, options.autoConnect ? "ja" : "nee",
                           options.fullscreen ? "ja" : "nee", chosenProfile != nullptr ? chosenProfile->cliName : "?",
                           chosenProfile != nullptr ? chosenProfile->width : 0, chosenProfile != nullptr ? chosenProfile->height : 0,
                           chosenProfile != nullptr ? chosenProfile->fps : 0, chosenProfile != nullptr ? chosenProfile->bitrateKbps : 0,
                           chosenProfile != nullptr ? chosenProfile->maxBitrateKbps : 0, fd::CodecProtocolName(options.codec),
                           options.durationSec, options.vsync ? "aan" : "uit", options.showOverlay ? "aan" : "uit",
                           options.pairingPin.empty() ? "nee" : "ja (waarde niet gelogd)", options.token.empty() ? "nee" : "ja (waarde niet gelogd)"));

    const int result = fd::RunApplication(instance, options);
    fd::LogInfo(fd::Format("Fluent Display Windows-client afgesloten (exitcode %d)", result));
    logger.CloseFile();
    return result;
}
