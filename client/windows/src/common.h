#pragma once

// Gemeenschappelijke helpers, logging en meetwaarden voor de Fluent Display Windows-client.

#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <mutex>
#include <string>
#include <string_view>

namespace fd {

enum class VideoCodec { H264 = 0, HEVC = 1 };

inline const wchar_t* CodecDisplayName(VideoCodec codec) {
    return codec == VideoCodec::HEVC ? L"HEVC" : L"H.264";
}

inline const char* CodecProtocolName(VideoCodec codec) {
    return codec == VideoCodec::HEVC ? "hevc" : "h264";
}

inline uint8_t CodecRtpPayloadType(VideoCodec codec) {
    return codec == VideoCodec::HEVC ? 97 : 96;
}

std::wstring Utf8ToWide(std::string_view text);
std::string WideToUtf8(std::wstring_view text);
std::string ToLowerAscii(std::string text);
std::string TrimAscii(std::string text);

// QPC-tijd: monotone microseconden/milliseconden sinds processtart.
int64_t NowUs();
int64_t NowMs();

class Logger {
public:
    static Logger& Instance();

    bool OpenFile(const std::wstring& path);
    void CloseFile();
    void SetConsoleEnabled(bool enabled) { consoleEnabled_ = enabled; }
    void SetVerbose(bool verbose) { verbose_ = verbose; }
    void Write(const char* level, const std::string& message);
    std::wstring LogPath() const;

private:
    Logger() = default;
    mutable std::mutex mutex_;
    FILE* file_ = nullptr;
    std::wstring path_;
    bool consoleEnabled_ = false;
    bool verbose_ = false;
};

void LogInfo(const std::string& message);
void LogWarn(const std::string& message);
void LogError(const std::string& message);
void LogDebug(const std::string& message);

std::string Format(const char* fmt, ...);
std::wstring FormatW(const wchar_t* fmt, ...);

enum class ConnectionState : int {
    Disconnected = 0,
    Connecting = 1,
    Handshaking = 2,
    Connected = 3,
    Streaming = 4,
    Reconnecting = 5,
    PairingRequired = 6,
};

const wchar_t* ConnectionStateDisplayName(ConnectionState state);

struct QualityProfile {
    const wchar_t* displayName;
    const char* cliName;
    int width;
    int height;
    int fps;
    int bitrateKbps;
    int maxBitrateKbps;
};

const QualityProfile* GetQualityProfiles(size_t& count);
const QualityProfile* FindProfileByCliName(std::string_view name);
const QualityProfile* FindProfileByIndex(int index);

struct StreamConfig {
    int width = 1280;
    int height = 720;
    int fps = 60;
    VideoCodec codec = VideoCodec::H264;
    int bitrateKbps = 12000;
    int maxBitrateKbps = 20000;
};

// Alle velden worden atomair gedeeld tussen control-, UDP-, media- en UI-thread.
// Er worden uitsluitend echte metingen in gezet.
struct Metrics {
    std::atomic<int> state{static_cast<int>(ConnectionState::Disconnected)};

    // Netwerk / control
    std::atomic<double> rttMs{0.0};
    std::atomic<uint64_t> pingsSent{0};
    std::atomic<uint64_t> pongsReceived{0};
    std::atomic<uint64_t> heartbeatsReceived{0};
    std::atomic<uint64_t> reconnects{0};

    // RTP
    std::atomic<uint64_t> rtpPacketsReceived{0};
    std::atomic<uint64_t> rtpPacketsLost{0};
    std::atomic<uint64_t> rtpDuplicates{0};
    std::atomic<uint64_t> rtpInvalidPackets{0};
    std::atomic<uint64_t> rtpBytesReceived{0};
    std::atomic<double> lossPercent{0.0};
    std::atomic<double> jitterMs{0.0};
    std::atomic<double> recvFps{0.0};
    std::atomic<double> recvBitrateKbps{0.0};
    std::atomic<uint64_t> framesReceived{0};        // complete access units uit RTP
    std::atomic<uint64_t> keyFramesReceived{0};
    std::atomic<uint64_t> corruptFramesDropped{0};  // RTP packetloss/incomplete AU
    std::atomic<uint64_t> framesDiscardedPreKeyframe{0};  // niet-IDR-frames weggegooid tot keyframe na verlies
    std::atomic<uint64_t> keyframeRequests{0};

    // Queue / decode / render
    std::atomic<uint64_t> framesQueued{0};
    std::atomic<uint64_t> framesDecoded{0};
    std::atomic<uint64_t> framesRendered{0};
    std::atomic<uint64_t> framesDropped{0};         // totaal: corrupt, queue-overflow, stale, decodefout
    std::atomic<uint64_t> decodedSuperseded{0};
    std::atomic<uint64_t> decodeErrors{0};
    std::atomic<double> decodedFps{0.0};
    std::atomic<double> renderedFps{0.0};
    std::atomic<double> decodedFpsPeak{0.0};
    std::atomic<double> renderedFpsPeak{0.0};
    std::atomic<double> recvFpsPeak{0.0};
    std::atomic<double> decodeActiveSeconds{0.0};  // som van seconden met >=1 gedecodeerd frame
    std::atomic<bool> dxvaConfirmed{false};        // ooit IMFDXGIBuffer/ID3D11Texture2D-output gezien in deze sessie
    std::atomic<double> decodeMs{0.0};
    std::atomic<double> renderMs{0.0};
    std::atomic<double> queueLatencyMs{0.0};
    std::atomic<double> inputToPhotonMs{0.0};  // ruwe schatting: RTP-ontvangst AU -> Present-terugkeer
    std::atomic<double> decoderLoadPercent{0.0};

    // Stream-info van de host
    std::atomic<int> streamWidth{0};
    std::atomic<int> streamHeight{0};
    std::atomic<int> encodedWidth{0};
    std::atomic<int> encodedHeight{0};
    std::atomic<int> streamFps{0};
    std::atomic<int> bitrateKbps{0};
    std::atomic<int> maxBitrateKbps{0};
    std::atomic<int> codec{static_cast<int>(VideoCodec::H264)};
    std::atomic<uint32_t> ssrc{0};

    // Tekstvelden (beschermd door textMutex)
    mutable std::mutex textMutex;
    std::wstring hostName;
    std::wstring hostId;
    std::wstring hostAddress;
    std::wstring localAddress;
    std::wstring connectionType;
    std::wstring decoderMft;
    std::wstring decoderMode;      // "D3D11/DXVA (GPU-textuur)" of "Software MF-decoder (CPU-upload)"
    std::wstring decoderModeDetail;
    std::wstring lastError;
    std::wstring lastStatus;
    std::string lastHostStatsJson;

    void SetText(std::wstring& field, const std::wstring& value) {
        std::lock_guard<std::mutex> lock(textMutex);
        field = value;
    }
    std::wstring GetText(const std::wstring& field) const {
        std::lock_guard<std::mutex> lock(textMutex);
        return field;
    }
    void ResetForDisconnect();

    // Hulpfuncties voor consistente samengestelde totalen.
    uint64_t TotalDropped() const {
        return corruptFramesDropped.load() + framesDropped.load() + framesDiscardedPreKeyframe.load();
    }
    uint64_t TotalReceivedFrames() const { return framesReceived.load() + corruptFramesDropped.load(); }
};

// Bepaalt het werkelijke verbindingstype aan de hand van de lokale bron-IP die
// Winsock voor de TCP-verbinding koos (Tailscale-CGNAT, LAN, loopback of WAN).
std::wstring DescribeConnectionType(const std::string& localIp, const std::string& remoteIp);

// Pairing-token (hex) persistent in HKCU\Software\FluentDisplay\Token (REG_SZ).
// De PIN wordt nooit opgeslagen.
std::string ReadPairingToken();
bool SavePairingToken(const std::string& tokenHex);
void ClearPairingToken();

// Windows-klembord (alleen tekst, CF_UNICODETEXT) met korte retry als het klembord bezet is.
bool GetWindowsClipboardText(std::wstring& text, std::wstring& error);
bool SetWindowsClipboardText(const std::wstring& text, std::wstring& error);

}  // namespace fd
