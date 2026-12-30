#include "common.h"

#include <iphlpapi.h>
#include <mstcpip.h>

#include <algorithm>
#include <cstdarg>
#include <cstring>
#include <cwchar>
#include <vector>

namespace fd {

std::wstring Utf8ToWide(std::string_view text) {
    if (text.empty()) {
        return {};
    }
    const int needed = MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), nullptr, 0);
    if (needed <= 0) {
        return {};
    }
    std::wstring out(static_cast<size_t>(needed), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), out.data(), needed);
    return out;
}

std::string WideToUtf8(std::wstring_view text) {
    if (text.empty()) {
        return {};
    }
    const int needed = WideCharToMultiByte(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), nullptr, 0, nullptr, nullptr);
    if (needed <= 0) {
        return {};
    }
    std::string out(static_cast<size_t>(needed), '\0');
    WideCharToMultiByte(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), out.data(), needed, nullptr, nullptr);
    return out;
}

std::string ToLowerAscii(std::string text) {
    std::transform(text.begin(), text.end(), text.begin(), [](unsigned char c) {
        return static_cast<char>((c >= 'A' && c <= 'Z') ? (c - 'A' + 'a') : c);
    });
    return text;
}

std::string TrimAscii(std::string text) {
    auto isSpace = [](unsigned char c) { return c == ' ' || c == '\t' || c == '\r' || c == '\n'; };
    size_t begin = 0;
    while (begin < text.size() && isSpace(static_cast<unsigned char>(text[begin]))) {
        ++begin;
    }
    size_t end = text.size();
    while (end > begin && isSpace(static_cast<unsigned char>(text[end - 1]))) {
        --end;
    }
    return text.substr(begin, end - begin);
}

int64_t NowUs() {
    static const int64_t start = [] {
        LARGE_INTEGER frequency = {};
        LARGE_INTEGER counter = {};
        QueryPerformanceFrequency(&frequency);
        QueryPerformanceCounter(&counter);
        return static_cast<int64_t>((static_cast<double>(counter.QuadPart) * 1000000.0) / static_cast<double>(frequency.QuadPart));
    }();
    LARGE_INTEGER frequency = {};
    LARGE_INTEGER counter = {};
    QueryPerformanceFrequency(&frequency);
    QueryPerformanceCounter(&counter);
    const int64_t now = static_cast<int64_t>((static_cast<double>(counter.QuadPart) * 1000000.0) / static_cast<double>(frequency.QuadPart));
    return now - start;
}

int64_t NowMs() {
    return NowUs() / 1000;
}

Logger& Logger::Instance() {
    static Logger logger;
    return logger;
}

bool Logger::OpenFile(const std::wstring& path) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (file_ != nullptr) {
        std::fclose(file_);
        file_ = nullptr;
    }
    path_ = path;
    if (path.empty()) {
        return true;
    }
    std::error_code ec;
    const auto parent = std::filesystem::path(path).parent_path();
    if (!parent.empty()) {
        std::filesystem::create_directories(parent, ec);
    }
    if (_wfopen_s(&file_, path.c_str(), L"ab") != 0 || file_ == nullptr) {
        file_ = nullptr;
        return false;
    }
    return true;
}

void Logger::CloseFile() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (file_ != nullptr) {
        std::fflush(file_);
        std::fclose(file_);
        file_ = nullptr;
    }
}

std::wstring Logger::LogPath() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return path_;
}

void Logger::Write(const char* level, const std::string& message) {
    SYSTEMTIME st = {};
    GetLocalTime(&st);
    char prefix[96] = {};
    std::snprintf(prefix, sizeof(prefix), "%02u:%02u:%02u.%03u [%s] ", st.wHour, st.wMinute, st.wSecond, st.wMilliseconds, level);
    const std::string line = std::string(prefix) + message;
    std::lock_guard<std::mutex> lock(mutex_);
    if (file_ != nullptr) {
        std::fwrite(line.data(), 1, line.size(), file_);
        std::fputc('\n', file_);
        std::fflush(file_);
    }
    if (consoleEnabled_) {
        std::fwrite(line.data(), 1, line.size(), stdout);
        std::fputc('\n', stdout);
        std::fflush(stdout);
    }
    OutputDebugStringA((line + "\n").c_str());
}

void LogInfo(const std::string& message) { Logger::Instance().Write("INFO", message); }
void LogWarn(const std::string& message) { Logger::Instance().Write("WARN", message); }
void LogError(const std::string& message) { Logger::Instance().Write("ERROR", message); }
void LogDebug(const std::string& message) { Logger::Instance().Write("DEBUG", message); }

std::string Format(const char* fmt, ...) {
    va_list args;
    va_start(args, fmt);
    va_list copy;
    va_copy(copy, args);
    const int needed = std::vsnprintf(nullptr, 0, fmt, copy);
    va_end(copy);
    if (needed <= 0) {
        va_end(args);
        return {};
    }
    std::string out(static_cast<size_t>(needed), '\0');
    std::vsnprintf(out.data(), out.size() + 1, fmt, args);
    va_end(args);
    return out;
}

std::wstring FormatW(const wchar_t* fmt, ...) {
    va_list args;
    va_start(args, fmt);
    const int needed = _vscwprintf(fmt, args);
    va_end(args);
    if (needed < 0) {
        return {};
    }
    std::wstring out(static_cast<size_t>(needed) + 1, L'\0');
    va_start(args, fmt);
    _vsnwprintf_s(out.data(), out.size(), _TRUNCATE, fmt, args);
    va_end(args);
    out.resize(static_cast<size_t>(needed));
    return out;
}

const wchar_t* ConnectionStateDisplayName(ConnectionState state) {
    switch (state) {
        case ConnectionState::Disconnected: return L"Niet verbonden";
        case ConnectionState::Connecting: return L"Verbinden...";
        case ConnectionState::Handshaking: return L"Handshake...";
        case ConnectionState::Connected: return L"Verbonden - wacht op stream";
        case ConnectionState::Streaming: return L"Streaming";
        case ConnectionState::Reconnecting: return L"Opnieuw verbinden...";
        case ConnectionState::PairingRequired: return L"Paring vereist";
    }
    return L"Onbekend";
}

namespace {

constexpr wchar_t kSettingsKey[] = L"Software\\FluentDisplay";
constexpr wchar_t kTokenValue[] = L"Token";

}  // namespace

std::string ReadPairingToken() {
    DWORD type = 0;
    DWORD size = 0;
    LONG result = RegGetValueW(HKEY_CURRENT_USER, kSettingsKey, kTokenValue, RRF_RT_REG_SZ, &type, nullptr, &size);
    if (result != ERROR_SUCCESS || size == 0) {
        return {};
    }
    std::vector<wchar_t> buffer(size / sizeof(wchar_t) + 2, L'\0');
    result = RegGetValueW(HKEY_CURRENT_USER, kSettingsKey, kTokenValue, RRF_RT_REG_SZ, &type, buffer.data(), &size);
    if (result != ERROR_SUCCESS) {
        return {};
    }
    return TrimAscii(WideToUtf8(buffer.data()));
}

bool SavePairingToken(const std::string& tokenHex) {
    if (tokenHex.empty()) {
        ClearPairingToken();
        return true;
    }
    HKEY key = nullptr;
    if (RegCreateKeyExW(HKEY_CURRENT_USER, kSettingsKey, 0, nullptr, 0, KEY_SET_VALUE, nullptr, &key, nullptr) != ERROR_SUCCESS) {
        return false;
    }
    const std::wstring wide = Utf8ToWide(tokenHex);
    const DWORD bytes = static_cast<DWORD>((wide.size() + 1) * sizeof(wchar_t));
    const LONG result = RegSetValueExW(key, kTokenValue, 0, REG_SZ, reinterpret_cast<const BYTE*>(wide.c_str()), bytes);
    RegCloseKey(key);
    return result == ERROR_SUCCESS;
}

void ClearPairingToken() {
    HKEY key = nullptr;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, kSettingsKey, 0, KEY_SET_VALUE, &key) == ERROR_SUCCESS) {
        RegDeleteValueW(key, kTokenValue);
        RegCloseKey(key);
    }
}

static bool OpenClipboardWithRetry(std::wstring& error) {
    for (int attempt = 0; attempt < 12; ++attempt) {
        if (OpenClipboard(nullptr)) {
            return true;
        }
        Sleep(15);
    }
    error = L"Windows-klembord is in gebruik door een andere toepassing";
    return false;
}

bool GetWindowsClipboardText(std::wstring& text, std::wstring& error) {
    text.clear();
    error.clear();
    if (!OpenClipboardWithRetry(error)) {
        return false;
    }
    bool ok = false;
    HANDLE handle = GetClipboardData(CF_UNICODETEXT);
    if (handle == nullptr) {
        error = L"Windows-klembord bevat geen tekst";
    } else {
        const wchar_t* data = static_cast<const wchar_t*>(GlobalLock(handle));
        if (data == nullptr) {
            error = L"Windows-klembord kon niet worden gelezen";
        } else {
            text = data;
            GlobalUnlock(handle);
            if (text.empty()) {
                error = L"Windows-klembord is leeg";
            } else {
                ok = true;
            }
        }
    }
    CloseClipboard();
    return ok;
}

bool SetWindowsClipboardText(const std::wstring& text, std::wstring& error) {
    error.clear();
    if (text.empty()) {
        error = L"klembordtekst is leeg";
        return false;
    }
    if (text.size() > 512 * 1024) {
        error = L"klembordtekst is te groot (max. 512 KiB)";
        return false;
    }
    if (!OpenClipboardWithRetry(error)) {
        return false;
    }
    if (!EmptyClipboard()) {
        error = L"Windows-klembord kon niet worden geleegd";
        CloseClipboard();
        return false;
    }
    const SIZE_T bytes = (text.size() + 1) * sizeof(wchar_t);
    HGLOBAL memory = GlobalAlloc(GMEM_MOVEABLE, bytes);
    if (memory == nullptr) {
        error = L"onvoldoende geheugen voor klembordtekst";
        CloseClipboard();
        return false;
    }
    void* target = GlobalLock(memory);
    if (target == nullptr) {
        GlobalFree(memory);
        error = L"klembordgeheugen kon niet worden vergrendeld";
        CloseClipboard();
        return false;
    }
    std::memcpy(target, text.c_str(), bytes);
    GlobalUnlock(memory);
    if (SetClipboardData(CF_UNICODETEXT, memory) == nullptr) {
        GlobalFree(memory);
        error = L"Windows-klembord kon niet worden bijgewerkt";
        CloseClipboard();
        return false;
    }
    CloseClipboard();
    return true;
}

// Standaard 720p60 voor Low Latency en Balanced: op deze laptop merkbaar vloeiender
// en met lagere latency dan 1080p. 1080p/1440p blijven handmatig kiesbaar.
static const QualityProfile kProfiles[] = {
    {L"Low Latency  \u00B7  720p60 \u00B7  8/15 Mbps", "low-latency", 1280, 720, 60, 8000, 15000},
    {L"Balanced  \u00B7  720p60 \u00B7  12/20 Mbps", "balanced", 1280, 720, 60, 12000, 20000},
    {L"High Quality  \u00B7  1440p60 \u00B7  25/50 Mbps", "high-quality", 2560, 1440, 60, 25000, 50000},
    {L"Battery Saver  \u00B7  720p30 \u00B7  3.5/8 Mbps", "battery-saver", 1280, 720, 30, 3500, 8000},
};

const QualityProfile* GetQualityProfiles(size_t& count) {
    count = sizeof(kProfiles) / sizeof(kProfiles[0]);
    return kProfiles;
}

const QualityProfile* FindProfileByCliName(std::string_view name) {
    for (const auto& profile : kProfiles) {
        if (name == profile.cliName) {
            return &profile;
        }
    }
    return nullptr;
}

const QualityProfile* FindProfileByIndex(int index) {
    constexpr int count = static_cast<int>(sizeof(kProfiles) / sizeof(kProfiles[0]));
    if (index < 0 || index >= count) {
        return nullptr;
    }
    return &kProfiles[index];
}

void Metrics::ResetForDisconnect() {
    rttMs = 0.0;
    rtpPacketsLost = 0;
    rtpDuplicates = 0;
    rtpInvalidPackets = 0;
    lossPercent = 0.0;
    jitterMs = 0.0;
    recvFps = 0.0;
    recvBitrateKbps = 0.0;
    framesReceived = 0;
    keyFramesReceived = 0;
    corruptFramesDropped = 0;
    framesDiscardedPreKeyframe = 0;
    keyframeRequests = 0;
    framesQueued = 0;
    framesDecoded = 0;
    framesRendered = 0;
    framesDropped = 0;
    decodedSuperseded = 0;
    decodeErrors = 0;
    decodedFps = 0.0;
    renderedFps = 0.0;
    decodedFpsPeak = 0.0;
    renderedFpsPeak = 0.0;
    recvFpsPeak = 0.0;
    decodeActiveSeconds = 0.0;
    dxvaConfirmed = false;
    decodeMs = 0.0;
    renderMs = 0.0;
    queueLatencyMs = 0.0;
    inputToPhotonMs = 0.0;
    decoderLoadPercent = 0.0;
    streamWidth = 0;
    streamHeight = 0;
    encodedWidth = 0;
    encodedHeight = 0;
    streamFps = 0;
    bitrateKbps = 0;
    maxBitrateKbps = 0;
    pingsSent = 0;
    pongsReceived = 0;
    heartbeatsReceived = 0;
    reconnects = 0;
    {
        std::lock_guard<std::mutex> lock(textMutex);
        hostName.clear();
        hostId.clear();
        decoderMft.clear();
        decoderMode.clear();
        decoderModeDetail.clear();
        lastHostStatsJson.clear();
    }
}

static bool IsTailscaleCgnat(uint32_t ipHostOrder) {
    return (ipHostOrder & 0xFFC00000u) == 0x64400000u;  // 100.64.0.0/10
}

static bool IsPrivateLan(uint32_t ipHostOrder) {
    const uint32_t a = (ipHostOrder >> 24) & 0xFF;
    const uint32_t b = (ipHostOrder >> 16) & 0xFF;
    return a == 10 || (a == 172 && b >= 16 && b <= 31) || (a == 192 && b == 168);
}

std::wstring DescribeConnectionType(const std::string& localIp, const std::string& remoteIp) {
    in_addr localAddr = {};
    in_addr remoteAddr = {};
    if (inet_pton(AF_INET, localIp.c_str(), &localAddr) != 1 || inet_pton(AF_INET, remoteIp.c_str(), &remoteAddr) != 1) {
        return L"Onbekend";
    }
    const uint32_t localHost = ntohl(localAddr.s_addr);
    const uint32_t remoteHost = ntohl(remoteAddr.s_addr);

    // Zoek de Windows-adapternaam die bij het lokale bron-IP hoort.
    std::wstring adapterName;
    ULONG bufferSize = 16 * 1024;
    std::vector<uint8_t> buffer(bufferSize);
    PIP_ADAPTER_ADDRESSES addresses = reinterpret_cast<PIP_ADAPTER_ADDRESSES>(buffer.data());
    ULONG result = GetAdaptersAddresses(AF_INET, GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST | GAA_FLAG_SKIP_DNS_SERVER,
                                        nullptr, addresses, &bufferSize);
    if (result == ERROR_BUFFER_OVERFLOW) {
        buffer.resize(bufferSize);
        addresses = reinterpret_cast<PIP_ADAPTER_ADDRESSES>(buffer.data());
        result = GetAdaptersAddresses(AF_INET, GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST | GAA_FLAG_SKIP_DNS_SERVER,
                                      nullptr, addresses, &bufferSize);
    }
    if (result == NO_ERROR) {
        for (auto* adapter = addresses; adapter != nullptr; adapter = adapter->Next) {
            for (auto* unicast = adapter->FirstUnicastAddress; unicast != nullptr; unicast = unicast->Next) {
                if (unicast->Address.lpSockaddr == nullptr || unicast->Address.lpSockaddr->sa_family != AF_INET) {
                    continue;
                }
                const auto* sin = reinterpret_cast<const sockaddr_in*>(unicast->Address.lpSockaddr);
                if (sin->sin_addr.s_addr == localAddr.s_addr) {
                    adapterName = adapter->FriendlyName ? adapter->FriendlyName : L"";
                    break;
                }
            }
            if (!adapterName.empty()) {
                break;
            }
        }
    }

    const std::wstring lowerName = [&] {
        std::wstring copy = adapterName;
        std::transform(copy.begin(), copy.end(), copy.begin(), towlower);
        return copy;
    }();

    std::wstring type;
    if (localHost == 0x7F000001u) {
        type = L"Lokaal (loopback)";
    } else if (IsTailscaleCgnat(localHost) || lowerName.find(L"tailscale") != std::wstring::npos) {
        type = L"Tailscale";
    } else if (IsPrivateLan(localHost) && IsPrivateLan(remoteHost)) {
        type = L"LAN";
    } else if (IsPrivateLan(localHost)) {
        type = L"LAN / privénetwerk";
    } else {
        type = L"WAN";
    }
    if (!adapterName.empty()) {
        type += L" via " + adapterName;
    }
    return type;
}

}  // namespace fd
