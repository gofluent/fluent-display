#include "protocol.h"

#include "rtp.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <random>

namespace fd {

// ---------------------------------------------------------------------------
// Json
// ---------------------------------------------------------------------------

Json& Json::Set(const std::string& key, Json value) {
    if (type_ != Type::Object) {
        type_ = Type::Object;
        object_.clear();
    }
    for (auto& entry : object_) {
        if (entry.first == key) {
            entry.second = std::move(value);
            return entry.second;
        }
    }
    object_.emplace_back(key, std::move(value));
    return object_.back().second;
}

const Json* Json::Find(std::string_view key) const {
    if (type_ != Type::Object) {
        return nullptr;
    }
    for (const auto& entry : object_) {
        if (entry.first == key) {
            return &entry.second;
        }
    }
    return nullptr;
}

std::string Json::GetString(std::string_view key, const std::string& fallback) const {
    const Json* value = Find(key);
    return value != nullptr && value->IsString() ? value->AsString() : fallback;
}

double Json::GetNumber(std::string_view key, double fallback) const {
    const Json* value = Find(key);
    return value != nullptr && value->IsNumber() ? value->AsNumber() : fallback;
}

int64_t Json::GetInt64(std::string_view key, int64_t fallback) const {
    const Json* value = Find(key);
    if (value == nullptr || !value->IsNumber()) {
        return fallback;
    }
    return static_cast<int64_t>(std::llround(value->AsNumber()));
}

bool Json::GetBool(std::string_view key, bool fallback) const {
    const Json* value = Find(key);
    return value != nullptr && value->IsBool() ? value->AsBool() : fallback;
}

std::string Json::Dump() const {
    std::string out;
    DumpTo(out);
    return out;
}

static void DumpJsonString(const std::string& value, std::string& out) {
    out.push_back('"');
    for (unsigned char c : value) {
        switch (c) {
            case '"': out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\b': out += "\\b"; break;
            case '\f': out += "\\f"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default:
                if (c < 0x20) {
                    char buf[8];
                    std::snprintf(buf, sizeof(buf), "\\u%04x", c);
                    out += buf;
                } else {
                    out.push_back(static_cast<char>(c));
                }
                break;
        }
    }
    out.push_back('"');
}

void Json::DumpTo(std::string& out) const {
    switch (type_) {
        case Type::Null:
            out += "null";
            break;
        case Type::Bool:
            out += bool_ ? "true" : "false";
            break;
        case Type::Number: {
            if (!std::isfinite(number_)) {
                out += "null";
                break;
            }
            if (number_ == 0.0) {
                out += "0";
                break;
            }
            const double rounded = std::floor(number_);
            if (std::fabs(number_) < 9.0e15 && rounded == number_) {
                out += std::to_string(static_cast<long long>(number_));
            } else {
                char buf[64];
                std::snprintf(buf, sizeof(buf), "%.15g", number_);
                out += buf;
            }
            break;
        }
        case Type::String:
            DumpJsonString(string_, out);
            break;
        case Type::Array: {
            out.push_back('[');
            for (size_t i = 0; i < array_.size(); ++i) {
                if (i != 0) {
                    out.push_back(',');
                }
                array_[i].DumpTo(out);
            }
            out.push_back(']');
            break;
        }
        case Type::Object: {
            out.push_back('{');
            for (size_t i = 0; i < object_.size(); ++i) {
                if (i != 0) {
                    out.push_back(',');
                }
                DumpJsonString(object_[i].first, out);
                out.push_back(':');
                object_[i].second.DumpTo(out);
            }
            out.push_back('}');
            break;
        }
    }
}

namespace {

class JsonParser {
public:
    JsonParser(std::string_view text, std::string* error) : text_(text), error_(error) {}

    bool Parse(Json& out) {
        SkipWhitespace();
        if (!ParseValue(out, 0)) {
            return false;
        }
        SkipWhitespace();
        if (pos_ != text_.size()) {
            return Fail("extra tekens na JSON-waarde");
        }
        return true;
    }

private:
    bool Fail(const char* message) {
        if (error_ != nullptr && error_->empty()) {
            *error_ = Format("%s op positie %zu", message, pos_);
        }
        return false;
    }

    void SkipWhitespace() {
        while (pos_ < text_.size()) {
            const char c = text_[pos_];
            if (c == ' ' || c == '\t' || c == '\r' || c == '\n') {
                ++pos_;
            } else {
                break;
            }
        }
    }

    bool ParseValue(Json& out, int depth) {
        if (depth > 64) {
            return Fail("JSON te diep genest");
        }
        if (pos_ >= text_.size()) {
            return Fail("onverwachte einde van JSON");
        }
        const char c = text_[pos_];
        if (c == '{') {
            return ParseObject(out, depth);
        }
        if (c == '[') {
            return ParseArray(out, depth);
        }
        if (c == '"') {
            std::string value;
            if (!ParseString(value)) {
                return false;
            }
            out = Json(std::move(value));
            return true;
        }
        if (c == 't') {
            if (text_.substr(pos_, 4) == "true") {
                pos_ += 4;
                out = Json(true);
                return true;
            }
            return Fail("ongeldige literal");
        }
        if (c == 'f') {
            if (text_.substr(pos_, 5) == "false") {
                pos_ += 5;
                out = Json(false);
                return true;
            }
            return Fail("ongeldige literal");
        }
        if (c == 'n') {
            if (text_.substr(pos_, 4) == "null") {
                pos_ += 4;
                out = Json();
                return true;
            }
            return Fail("ongeldige literal");
        }
        if (c == '-' || (c >= '0' && c <= '9')) {
            return ParseNumber(out);
        }
        return Fail("ongeldige JSON-waarde");
    }

    bool ParseObject(Json& out, int depth) {
        ++pos_;  // '{'
        out = Json::MakeObject();
        SkipWhitespace();
        if (pos_ < text_.size() && text_[pos_] == '}') {
            ++pos_;
            return true;
        }
        while (true) {
            SkipWhitespace();
            if (pos_ >= text_.size() || text_[pos_] != '"') {
                return Fail("objectsleutel moet een string zijn");
            }
            std::string key;
            if (!ParseString(key)) {
                return false;
            }
            SkipWhitespace();
            if (pos_ >= text_.size() || text_[pos_] != ':') {
                return Fail("':' ontbreekt");
            }
            ++pos_;
            SkipWhitespace();
            Json value;
            if (!ParseValue(value, depth + 1)) {
                return false;
            }
            out.Set(key, std::move(value));
            SkipWhitespace();
            if (pos_ >= text_.size()) {
                return Fail("object niet afgesloten");
            }
            if (text_[pos_] == ',') {
                ++pos_;
                continue;
            }
            if (text_[pos_] == '}') {
                ++pos_;
                return true;
            }
            return Fail("',' of '}' verwacht");
        }
    }

    bool ParseArray(Json& out, int depth) {
        ++pos_;  // '['
        out = Json::MakeArray();
        SkipWhitespace();
        if (pos_ < text_.size() && text_[pos_] == ']') {
            ++pos_;
            return true;
        }
        while (true) {
            SkipWhitespace();
            Json value;
            if (!ParseValue(value, depth + 1)) {
                return false;
            }
            out.Push(std::move(value));
            SkipWhitespace();
            if (pos_ >= text_.size()) {
                return Fail("array niet afgesloten");
            }
            if (text_[pos_] == ',') {
                ++pos_;
                continue;
            }
            if (text_[pos_] == ']') {
                ++pos_;
                return true;
            }
            return Fail("',' of ']' verwacht");
        }
    }

    static void AppendUtf8(std::string& out, uint32_t cp) {
        if (cp <= 0x7F) {
            out.push_back(static_cast<char>(cp));
        } else if (cp <= 0x7FF) {
            out.push_back(static_cast<char>(0xC0 | (cp >> 6)));
            out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
        } else if (cp <= 0xFFFF) {
            out.push_back(static_cast<char>(0xE0 | (cp >> 12)));
            out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
        } else {
            out.push_back(static_cast<char>(0xF0 | (cp >> 18)));
            out.push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
        }
    }

    bool ParseHex4(uint32_t& value) {
        if (pos_ + 4 > text_.size()) {
            return Fail("onvolledige \\u-escape");
        }
        value = 0;
        for (int i = 0; i < 4; ++i) {
            const char c = text_[pos_++];
            value <<= 4;
            if (c >= '0' && c <= '9') {
                value |= static_cast<uint32_t>(c - '0');
            } else if (c >= 'a' && c <= 'f') {
                value |= static_cast<uint32_t>(c - 'a' + 10);
            } else if (c >= 'A' && c <= 'F') {
                value |= static_cast<uint32_t>(c - 'A' + 10);
            } else {
                return Fail("ongeldige hex in \\u-escape");
            }
        }
        return true;
    }

    bool ParseString(std::string& out) {
        if (pos_ >= text_.size() || text_[pos_] != '"') {
            return Fail("string verwacht");
        }
        ++pos_;
        out.clear();
        while (pos_ < text_.size()) {
            const unsigned char c = static_cast<unsigned char>(text_[pos_++]);
            if (c == '"') {
                return true;
            }
            if (c < 0x20) {
                return Fail("ongeldig controlekarakter in string");
            }
            if (c != '\\') {
                out.push_back(static_cast<char>(c));
                continue;
            }
            if (pos_ >= text_.size()) {
                return Fail("onvolledige escape");
            }
            const char esc = text_[pos_++];
            switch (esc) {
                case '"': out.push_back('"'); break;
                case '\\': out.push_back('\\'); break;
                case '/': out.push_back('/'); break;
                case 'b': out.push_back('\b'); break;
                case 'f': out.push_back('\f'); break;
                case 'n': out.push_back('\n'); break;
                case 'r': out.push_back('\r'); break;
                case 't': out.push_back('\t'); break;
                case 'u': {
                    uint32_t cp = 0;
                    if (!ParseHex4(cp)) {
                        return false;
                    }
                    if (cp >= 0xD800 && cp <= 0xDBFF) {
                        if (pos_ + 2 > text_.size() || text_[pos_] != '\\' || text_[pos_ + 1] != 'u') {
                            return Fail("hoge surrogate zonder paar");
                        }
                        pos_ += 2;
                        uint32_t low = 0;
                        if (!ParseHex4(low)) {
                            return false;
                        }
                        if (low < 0xDC00 || low > 0xDFFF) {
                            return Fail("ongeldige lage surrogate");
                        }
                        cp = 0x10000 + ((cp - 0xD800) << 10) + (low - 0xDC00);
                    } else if (cp >= 0xDC00 && cp <= 0xDFFF) {
                        return Fail("losse lage surrogate");
                    }
                    AppendUtf8(out, cp);
                    break;
                }
                default:
                    return Fail("onbekende escape");
            }
        }
        return Fail("string niet afgesloten");
    }

    bool ParseNumber(Json& out) {
        const size_t start = pos_;
        if (pos_ < text_.size() && text_[pos_] == '-') {
            ++pos_;
        }
        if (pos_ >= text_.size()) {
            return Fail("ongeldig getal");
        }
        if (text_[pos_] == '0') {
            ++pos_;
        } else if (text_[pos_] >= '1' && text_[pos_] <= '9') {
            while (pos_ < text_.size() && text_[pos_] >= '0' && text_[pos_] <= '9') {
                ++pos_;
            }
        } else {
            return Fail("ongeldig getal");
        }
        if (pos_ < text_.size() && text_[pos_] == '.') {
            ++pos_;
            if (pos_ >= text_.size() || text_[pos_] < '0' || text_[pos_] > '9') {
                return Fail("ongeldige breuk in getal");
            }
            while (pos_ < text_.size() && text_[pos_] >= '0' && text_[pos_] <= '9') {
                ++pos_;
            }
        }
        if (pos_ < text_.size() && (text_[pos_] == 'e' || text_[pos_] == 'E')) {
            ++pos_;
            if (pos_ < text_.size() && (text_[pos_] == '+' || text_[pos_] == '-')) {
                ++pos_;
            }
            if (pos_ >= text_.size() || text_[pos_] < '0' || text_[pos_] > '9') {
                return Fail("ongeldige exponent in getal");
            }
            while (pos_ < text_.size() && text_[pos_] >= '0' && text_[pos_] <= '9') {
                ++pos_;
            }
        }
        const std::string token(text_.substr(start, pos_ - start));
        char* end = nullptr;
        const double value = std::strtod(token.c_str(), &end);
        if (end == nullptr || *end != '\0' || !std::isfinite(value)) {
            return Fail("getal buiten bereik");
        }
        out = Json(value);
        return true;
    }

    std::string_view text_;
    std::string* error_ = nullptr;
    size_t pos_ = 0;
};

}  // namespace

std::optional<Json> Json::Parse(std::string_view text, std::string* error) {
    if (error != nullptr) {
        error->clear();
    }
    Json root;
    JsonParser parser(text, error);
    if (!parser.Parse(root)) {
        return std::nullopt;
    }
    return root;
}

// ---------------------------------------------------------------------------
// Control framing
// ---------------------------------------------------------------------------

namespace ctl {

std::vector<uint8_t> EncodeControlFrame(const std::string& jsonUtf8) {
    const uint32_t length = static_cast<uint32_t>(jsonUtf8.size());
    std::vector<uint8_t> frame;
    frame.resize(4 + jsonUtf8.size());
    frame[0] = static_cast<uint8_t>((length >> 24) & 0xFF);
    frame[1] = static_cast<uint8_t>((length >> 16) & 0xFF);
    frame[2] = static_cast<uint8_t>((length >> 8) & 0xFF);
    frame[3] = static_cast<uint8_t>(length & 0xFF);
    if (!jsonUtf8.empty()) {
        std::memcpy(frame.data() + 4, jsonUtf8.data(), jsonUtf8.size());
    }
    return frame;
}

std::vector<uint8_t> EncodeControlFrame(const Json& message) {
    return EncodeControlFrame(message.Dump());
}

Json MakeHello(const std::string& clientName, const std::string& clientId, uint16_t udpPort,
               const std::string& token, const std::string& pairingPin) {
    Json msg = Json::MakeObject();
    msg.Set("type", Json("hello"));
    msg.Set("protocol", Json(static_cast<int64_t>(kProtocolVersion)));
    msg.Set("clientName", Json(clientName));
    msg.Set("clientId", Json(clientId));
    msg.Set("udpPort", Json(static_cast<int64_t>(udpPort)));
    if (!token.empty()) {
        msg.Set("token", Json(token));
    }
    if (!pairingPin.empty()) {
        msg.Set("pairingPin", Json(pairingPin));
    }
    return msg;
}

Json MakeStart(const StreamConfig& config) {
    Json msg = Json::MakeObject();
    msg.Set("type", Json("start"));
    msg.Set("width", Json(config.width));
    msg.Set("height", Json(config.height));
    msg.Set("fps", Json(config.fps));
    msg.Set("codec", Json(CodecProtocolName(config.codec)));
    msg.Set("bitrateKbps", Json(config.bitrateKbps));
    msg.Set("maxBitrateKbps", Json(config.maxBitrateKbps));
    return msg;
}

Json MakeConfig(const StreamConfig& config) {
    Json msg = MakeStart(config);
    msg.Set("type", Json("config"));
    return msg;
}

void ControlFrameParser::Feed(const uint8_t* data, size_t size) {
    if (data != nullptr && size != 0) {
        buffer_.insert(buffer_.end(), data, data + size);
    }
}

ControlFrameParser::Result ControlFrameParser::Pop(std::string& jsonOut, std::string* error) {
    if (buffer_.size() < 4) {
        return Result::NeedMore;
    }
    const uint32_t length = (static_cast<uint32_t>(buffer_[0]) << 24) |
                            (static_cast<uint32_t>(buffer_[1]) << 16) |
                            (static_cast<uint32_t>(buffer_[2]) << 8) |
                            static_cast<uint32_t>(buffer_[3]);
    if (length == 0 || length > kMaxControlFrameBytes) {
        if (error != nullptr) {
            *error = Format("ongeldige control-framelengte %u (max %u)", length, kMaxControlFrameBytes);
        }
        buffer_.clear();
        return Result::Error;
    }
    if (buffer_.size() < 4 + static_cast<size_t>(length)) {
        return Result::NeedMore;
    }
    jsonOut.assign(reinterpret_cast<const char*>(buffer_.data() + 4), length);
    buffer_.erase(buffer_.begin(), buffer_.begin() + static_cast<ptrdiff_t>(4 + length));
    return Result::Frame;
}

}  // namespace ctl

// ---------------------------------------------------------------------------
// ControlClient
// ---------------------------------------------------------------------------

namespace {

bool SetNonBlocking(SOCKET s, bool nonBlocking) {
    u_long mode = nonBlocking ? 1 : 0;
    return ioctlsocket(s, FIONBIO, &mode) == 0;
}

bool WaitSocket(SOCKET s, bool forWrite, int timeoutMs, HANDLE stopEvent) {
    const int64_t deadline = NowMs() + timeoutMs;
    while (true) {
        if (stopEvent != nullptr && WaitForSingleObject(stopEvent, 0) == WAIT_OBJECT_0) {
            return false;
        }
        const int64_t remaining = deadline - NowMs();
        if (remaining <= 0) {
            return false;
        }
        fd_set set;
        FD_ZERO(&set);
        FD_SET(s, &set);
        timeval tv = {};
        const int slice = static_cast<int>(std::min<int64_t>(remaining, 50));
        tv.tv_sec = slice / 1000;
        tv.tv_usec = (slice % 1000) * 1000;
        const int result = select(0, forWrite ? nullptr : &set, forWrite ? &set : nullptr, nullptr, &tv);
        if (result > 0) {
            return true;
        }
        if (result < 0) {
            return false;
        }
    }
}

std::string MakeClientUuid() {
    std::random_device rd;
    const std::array<uint32_t, 6> seedValues = {rd(), rd(), rd(), rd(), static_cast<uint32_t>(NowUs() & 0xFFFFFFFF),
                                                static_cast<uint32_t>(GetCurrentProcessId())};
    std::seed_seq seed(seedValues.begin(), seedValues.end());
    std::mt19937_64 rng(seed);
    uint8_t bytes[16] = {};
    for (int i = 0; i < 16; i += 8) {
        const uint64_t value = rng();
        std::memcpy(bytes + i, &value, 8);
    }
    bytes[6] = static_cast<uint8_t>((bytes[6] & 0x0F) | 0x40);
    bytes[8] = static_cast<uint8_t>((bytes[8] & 0x3F) | 0x80);
    return Format("%02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x-%02x%02x%02x%02x%02x%02x",
                  bytes[0], bytes[1], bytes[2], bytes[3], bytes[4], bytes[5], bytes[6], bytes[7],
                  bytes[8], bytes[9], bytes[10], bytes[11], bytes[12], bytes[13], bytes[14], bytes[15]);
}

VideoCodec ParseCodecString(const std::string& text, VideoCodec fallback) {
    const std::string lower = ToLowerAscii(text);
    if (lower == "hevc" || lower == "h265") {
        return VideoCodec::HEVC;
    }
    if (lower == "h264" || lower == "avc") {
        return VideoCodec::H264;
    }
    return fallback;
}

}  // namespace

ControlClient::ControlClient(Metrics& metrics, RtpSession& rtp)
    : metrics_(metrics), rtp_(rtp) {
    stopEvent_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    wakeEvent_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    pairingEvent_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    clientId_ = MakeClientUuid();
}

ControlClient::~ControlClient() {
    Stop();
    if (stopEvent_ != nullptr) {
        CloseHandle(stopEvent_);
        stopEvent_ = nullptr;
    }
    if (wakeEvent_ != nullptr) {
        CloseHandle(wakeEvent_);
        wakeEvent_ = nullptr;
    }
    if (pairingEvent_ != nullptr) {
        CloseHandle(pairingEvent_);
        pairingEvent_ = nullptr;
    }
}

bool ControlClient::Start(const std::string& host, int port, const StreamConfig& config, uint16_t udpPort,
                          const std::string& pairingPin, const std::string& tokenOverride) {
    if (running_.load()) {
        return false;
    }
    if (stopEvent_ == nullptr) {
        stopEvent_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    }
    if (wakeEvent_ == nullptr) {
        wakeEvent_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    }
    if (pairingEvent_ == nullptr) {
        pairingEvent_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    }
    ResetEvent(stopEvent_);
    pairingWaiting_ = false;
    pairingRetryImmediate_ = false;
    {
        std::lock_guard<std::mutex> lock(pairingMutex_);
        if (!TrimAscii(tokenOverride).empty()) {
            token_ = TrimAscii(tokenOverride);
            SavePairingToken(token_);
        } else {
            token_ = ReadPairingToken();
        }
        pairingPin_ = TrimAscii(pairingPin);
        pairingPinInitial_ = pairingPin_;
    }
    LogInfo(Format("pairing: token %s; CLI-PIN %s", token_.empty() ? "niet aanwezig" : "aanwezig (uit register)",
                   pairingPin_.empty() ? "niet meegegeven" : "meegegeven (wordt niet gelogd/opgeslagen)"));
    {
        std::lock_guard<std::mutex> lock(configMutex_);
        config_ = config;
        configDirty_ = false;
    }
    host_ = host;
    port_ = port;
    udpPort_ = udpPort;
    metrics_.lastError.clear();
    metrics_.ResetForDisconnect();
    rtp_.ResetSession();
    metrics_.hostAddress = Utf8ToWide(host);
    running_ = true;
    thread_ = std::thread(&ControlClient::ThreadMain, this);
    return true;
}

void ControlClient::Stop() {
    if (!running_.load() && !thread_.joinable()) {
        return;
    }
    if (stopEvent_ != nullptr) {
        SetEvent(stopEvent_);
    }
    if (wakeEvent_ != nullptr) {
        SetEvent(wakeEvent_);
    }
    if (pairingEvent_ != nullptr) {
        SetEvent(pairingEvent_);
    }
    if (thread_.joinable()) {
        thread_.join();
    }
    running_ = false;
}

void ControlClient::SubmitPairingPin(const std::string& pin) {
    {
        std::lock_guard<std::mutex> lock(pairingMutex_);
        pairingPin_ = TrimAscii(pin);
    }
    if (pairingEvent_ != nullptr) {
        SetEvent(pairingEvent_);
    }
}

bool ControlClient::EnqueueControlMessage(const Json& message) {
    if (!running_.load()) {
        return false;
    }
    const int state = metrics_.state.load();
    if (state != static_cast<int>(ConnectionState::Connected) &&
        state != static_cast<int>(ConnectionState::Streaming)) {
        return false;
    }
    {
        std::lock_guard<std::mutex> lock(outboxMutex_);
        outbox_.push_back(message);
    }
    if (wakeEvent_ != nullptr) {
        SetEvent(wakeEvent_);
    }
    return true;
}

bool ControlClient::SendClipboardSet(const std::string& utf8Text) {
    Json msg = Json::MakeObject();
    msg.Set("type", Json("clipboardSet"));
    msg.Set("text", Json(utf8Text));
    return EnqueueControlMessage(msg);
}

bool ControlClient::RequestClipboard() {
    Json msg = Json::MakeObject();
    msg.Set("type", Json("clipboardGet"));
    return EnqueueControlMessage(msg);
}

void ControlClient::UpdateConfig(const StreamConfig& config) {
    {
        std::lock_guard<std::mutex> lock(configMutex_);
        config_ = config;
        configDirty_ = true;
    }
    if (wakeEvent_ != nullptr) {
        SetEvent(wakeEvent_);
    }
}

StreamConfig ControlClient::CurrentConfig() {
    std::lock_guard<std::mutex> lock(configMutex_);
    return config_;
}

void ControlClient::SetState(ConnectionState state) {
    metrics_.state = static_cast<int>(state);
}

bool ControlClient::SleepInterruptible(int milliseconds) {
    const int64_t deadline = NowMs() + milliseconds;
    while (NowMs() < deadline) {
        if (WaitForSingleObject(stopEvent_, 0) == WAIT_OBJECT_0) {
            return false;
        }
        const int64_t remaining = deadline - NowMs();
        if (remaining <= 0) {
            break;
        }
        WaitForSingleObject(stopEvent_, static_cast<DWORD>(std::min<int64_t>(remaining, 25)));
    }
    return WaitForSingleObject(stopEvent_, 0) != WAIT_OBJECT_0;
}

void ControlClient::CloseSocket() {
    if (sock_ != INVALID_SOCKET) {
        closesocket(sock_);
        sock_ = INVALID_SOCKET;
    }
}

bool ControlClient::SendJson(const Json& message, int timeoutMs) {
    if (sock_ == INVALID_SOCKET) {
        return false;
    }
    const std::vector<uint8_t> frame = ctl::EncodeControlFrame(message);
    size_t sent = 0;
    const int64_t deadline = NowMs() + timeoutMs;
    while (sent < frame.size()) {
        const int n = send(sock_, reinterpret_cast<const char*>(frame.data() + sent), static_cast<int>(frame.size() - sent), 0);
        if (n > 0) {
            sent += static_cast<size_t>(n);
            continue;
        }
        const int err = WSAGetLastError();
        if (err == WSAEWOULDBLOCK || err == WSAEINTR) {
            const int64_t remaining = deadline - NowMs();
            if (remaining <= 0) {
                return false;
            }
            if (!WaitSocket(sock_, true, static_cast<int>(std::min<int64_t>(remaining, 50)), stopEvent_)) {
                if (WaitForSingleObject(stopEvent_, 0) == WAIT_OBJECT_0) {
                    return false;
                }
            }
            continue;
        }
        return false;
    }
    return true;
}

bool ControlClient::SendFeedback() {
    Json msg = Json::MakeObject();
    msg.Set("type", Json("feedback"));
    msg.Set("lossPercent", Json(metrics_.lossPercent.load()));
    msg.Set("jitterMs", Json(metrics_.jitterMs.load()));
    msg.Set("rttMs", Json(metrics_.rttMs.load()));
    msg.Set("fps", Json(metrics_.renderedFps.load()));
    msg.Set("decodedFps", Json(metrics_.decodedFps.load()));
    msg.Set("droppedFrames", Json(static_cast<int64_t>(metrics_.TotalDropped())));
    msg.Set("queueLatencyMs", Json(metrics_.queueLatencyMs.load()));
    msg.Set("decoderLoadPercent", Json(metrics_.decoderLoadPercent.load()));
    return SendJson(msg);
}

bool ControlClient::SendPing() {
    const int64_t id = static_cast<int64_t>(metrics_.pingsSent.load() + 1);
    const int64_t t = NowMs();
    Json msg = Json::MakeObject();
    msg.Set("type", Json("ping"));
    msg.Set("id", Json(id));
    msg.Set("t", Json(t));
    if (!SendJson(msg)) {
        return false;
    }
    metrics_.pingsSent = static_cast<uint64_t>(id);
    return true;
}

bool ControlClient::SendKeyframeRequest() {
    Json msg = Json::MakeObject();
    msg.Set("type", Json("keyframe"));
    if (!SendJson(msg)) {
        return false;
    }
    metrics_.keyframeRequests.fetch_add(1);
    LogInfo("control -> keyframe request verzonden");
    return true;
}

bool ControlClient::HandleMessage(const std::string& jsonText) {
    std::string parseError;
    const std::optional<Json> parsed = Json::Parse(jsonText, &parseError);
    if (!parsed.has_value()) {
        LogWarn("control: ongeldige JSON van host: " + parseError + " (" + jsonText.substr(0, 120) + ")");
        return true;
    }
    const Json& msg = *parsed;
    const std::string type = msg.GetString("type");
    if (type == "heartbeat") {
        metrics_.heartbeatsReceived.fetch_add(1);
        const int64_t t = msg.GetInt64("t", 0);
        Json ack = Json::MakeObject();
        ack.Set("type", Json("heartbeatAck"));
        ack.Set("t", Json(t));
        return SendJson(ack);
    }
    if (type == "welcome") {
        metrics_.hostName = Utf8ToWide(msg.GetString("hostName", "?"));
        metrics_.hostId = Utf8ToWide(msg.GetString("hostId", "?"));
        return true;
    }
    if (type == "streaming") {
        const StreamConfig current = CurrentConfig();
        const VideoCodec codec = ParseCodecString(msg.GetString("codec", CodecProtocolName(current.codec)), current.codec);
        // width/height zijn de gevraagde weergave-afmetingen; encodedWidth/encodedHeight zijn
        // de werkelijke encoder/resolutie van de videostream. De decoder en renderer moeten de
        // encoded afmetingen gebruiken (de host kan bijv. 1280x720 leveren terwijl 1920x1080
        // is gevraagd); anders ontstaat een resolutie-mismatch en blijft het beeld zwart.
        const int width = static_cast<int>(msg.GetInt64("width", msg.GetInt64("encodedWidth", current.width)));
        const int height = static_cast<int>(msg.GetInt64("height", msg.GetInt64("encodedHeight", current.height)));
        const int encodedWidth = static_cast<int>(msg.GetInt64("encodedWidth", width));
        const int encodedHeight = static_cast<int>(msg.GetInt64("encodedHeight", height));
        const int effectiveWidth = encodedWidth > 0 ? encodedWidth : width;
        const int effectiveHeight = encodedHeight > 0 ? encodedHeight : height;
        const int fps = static_cast<int>(msg.GetInt64("fps", current.fps));
        const int bitrate = static_cast<int>(msg.GetInt64("bitrateKbps", current.bitrateKbps));
        const int maxBitrate = static_cast<int>(msg.GetInt64("maxBitrateKbps", current.maxBitrateKbps));
        const uint32_t ssrc = static_cast<uint32_t>(msg.GetInt64("ssrc", 0));
        const int udpPort = static_cast<int>(msg.GetInt64("udpPort", udpPort_));

        metrics_.streamWidth = effectiveWidth;
        metrics_.streamHeight = effectiveHeight;
        metrics_.encodedWidth = effectiveWidth;
        metrics_.encodedHeight = effectiveHeight;
        metrics_.streamFps = fps;
        metrics_.bitrateKbps = bitrate;
        metrics_.maxBitrateKbps = maxBitrate;
        metrics_.codec = static_cast<int>(codec);
        metrics_.ssrc = ssrc;

        // Cruciaal: depacketizer resetten en nieuwe ssrc/parameters overnemen.
        rtp_.ResetStream(ssrc, codec, effectiveWidth, effectiveHeight, fps, bitrate);
        SetState(ConnectionState::Streaming);
        LogInfo(Format("control <- streaming: gevraagd=%dx%d, encoded(werkelijk)=%dx%d @%dfps codec=%s bitrate=%d/%d ssrc=%u udpPort=%d -> depacketizer gereset op %dx%d",
                       width, height, effectiveWidth, effectiveHeight, fps, CodecProtocolName(codec), bitrate, maxBitrate, ssrc, udpPort,
                       effectiveWidth, effectiveHeight));
        return SendKeyframeRequest();
    }
    if (type == "stats") {
        {
            std::lock_guard<std::mutex> lock(metrics_.textMutex);
            metrics_.lastHostStatsJson = jsonText;
        }
        LogInfo("control <- host stats: " + jsonText);
        return true;
    }
    if (type == "bitrate") {
        const int bitrate = static_cast<int>(msg.GetInt64("bitrateKbps", 0));
        if (bitrate > 0) {
            metrics_.bitrateKbps = bitrate;
        }
        LogInfo(Format("control <- bitrate: %d kbps", bitrate));
        return true;
    }
    if (type == "stopped") {
        const std::string reason = msg.GetString("reason", "onbekend");
        LogWarn("control <- stopped: " + reason);
        metrics_.SetText(metrics_.lastStatus, L"Host heeft stream gestopt: " + Utf8ToWide(reason));
        rtp_.EndStream();
        if (metrics_.state.load() == static_cast<int>(ConnectionState::Streaming)) {
            SetState(ConnectionState::Connected);
        }
        return true;
    }
    if (type == "error") {
        const std::string code = msg.GetString("code", "?");
        const std::string text = msg.GetString("message", "");
        LogError("control <- error: code=" + code + " message=" + text);
        metrics_.SetText(metrics_.lastError, L"Hostfout [" + Utf8ToWide(code) + L"]: " + Utf8ToWide(text));
        return true;
    }
    if (type == "clipboardData") {
        const std::string text = msg.GetString("text", "");
        LogInfo(Format("control <- clipboardData (%zu UTF-8-bytes; inhoud niet gelogd)", text.size()));
        if (text.empty()) {
            metrics_.SetText(metrics_.lastError, L"");
            metrics_.SetText(metrics_.lastStatus, L"Mac-klembord is leeg; Windows-klembord ongewijzigd.");
            return true;
        }
        const std::wstring wide = Utf8ToWide(text);
        std::wstring error;
        if (SetWindowsClipboardText(wide, error)) {
            metrics_.SetText(metrics_.lastError, L"");
            metrics_.SetText(metrics_.lastStatus, FormatW(L"Mac-klembord ontvangen (%zu tekens) en in Windows-klembord gezet.", wide.size()));
            LogInfo(Format("klembord: Mac-tekst (%zu tekens) in Windows-klembord gezet", wide.size()));
        } else {
            LogWarn("klembord: Mac-tekst kon niet in Windows-klembord worden gezet: " + WideToUtf8(error));
            metrics_.SetText(metrics_.lastError, L"Klembord: " + error);
        }
        return true;
    }
    if (type == "pong") {
        const int64_t id = msg.GetInt64("id", 0);
        const double t = msg.GetNumber("t", 0.0);
        const double now = static_cast<double>(NowMs());
        const double rtt = now - t;
        if (t > 0.0) {
            metrics_.rttMs = std::max(0.0, rtt);
        }
        metrics_.pongsReceived.fetch_add(1);
        LogDebug(Format("control <- pong id=%lld rtt=%.2f ms", static_cast<long long>(id), metrics_.rttMs.load()));
        return true;
    }
    LogDebug("control <- onbekend bericht: " + jsonText.substr(0, 200));
    return true;
}

bool ControlClient::RunConnection(std::string& error, bool& handshakeCompleted) {
    handshakeCompleted = false;
    error.clear();

    addrinfo hints = {};
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_protocol = IPPROTO_TCP;
    addrinfo* results = nullptr;
    const std::string portText = std::to_string(port_);
    const int gai = getaddrinfo(host_.c_str(), portText.c_str(), &hints, &results);
    if (gai != 0 || results == nullptr) {
        error = Format("getaddrinfo('%s') mislukt: %d", host_.c_str(), gai);
        return false;
    }

    SOCKET s = socket(results->ai_family, results->ai_socktype, results->ai_protocol);
    if (s == INVALID_SOCKET) {
        freeaddrinfo(results);
        error = Format("socket() mislukt: WSA %d", WSAGetLastError());
        return false;
    }
    sock_ = s;
    SetNonBlocking(sock_, true);

    const sockaddr* addr = results->ai_addr;
    const int addrLen = static_cast<int>(results->ai_addrlen);
    int rc = connect(sock_, addr, addrLen);
    if (rc == SOCKET_ERROR) {
        const int connectErr = WSAGetLastError();
        if (connectErr != WSAEWOULDBLOCK && connectErr != WSAEINPROGRESS && connectErr != WSAEINVAL) {
            error = Format("connect() mislukt: WSA %d", connectErr);
            freeaddrinfo(results);
            CloseSocket();
            return false;
        }
        if (!WaitSocket(sock_, true, 3000, stopEvent_)) {
            error = WaitForSingleObject(stopEvent_, 0) == WAIT_OBJECT_0 ? "gestopt tijdens verbinden" : "TCP-connect timeout (3s)";
            freeaddrinfo(results);
            CloseSocket();
            return false;
        }
        int soError = 0;
        int soLen = sizeof(soError);
        getsockopt(sock_, SOL_SOCKET, SO_ERROR, reinterpret_cast<char*>(&soError), &soLen);
        if (soError != 0) {
            error = Format("TCP-connect mislukt: WSA %d", soError);
            freeaddrinfo(results);
            CloseSocket();
            return false;
        }
    }
    freeaddrinfo(results);

    int noDelay = 1;
    setsockopt(sock_, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char*>(&noDelay), sizeof(noDelay));

    sockaddr_in local = {};
    int localLen = sizeof(local);
    sockaddr_in peer = {};
    int peerLen = sizeof(peer);
    std::string localIp = "?";
    std::string peerIp = host_;
    if (getsockname(sock_, reinterpret_cast<sockaddr*>(&local), &localLen) == 0) {
        char buf[INET_ADDRSTRLEN] = {};
        inet_ntop(AF_INET, &local.sin_addr, buf, sizeof(buf));
        localIp = buf;
    }
    if (getpeername(sock_, reinterpret_cast<sockaddr*>(&peer), &peerLen) == 0) {
        char buf[INET_ADDRSTRLEN] = {};
        inet_ntop(AF_INET, &peer.sin_addr, buf, sizeof(buf));
        peerIp = buf;
        port_ = ntohs(peer.sin_port);
    }
    metrics_.SetText(metrics_.localAddress, Utf8ToWide(localIp));
    metrics_.SetText(metrics_.hostAddress, Utf8ToWide(peerIp));
    metrics_.SetText(metrics_.connectionType, DescribeConnectionType(localIp, peerIp));
    LogInfo(Format("TCP verbonden: lokaal %s -> host %s:%d (%s)", localIp.c_str(), peerIp.c_str(), port_,
                   WideToUtf8(metrics_.GetText(metrics_.connectionType)).c_str()));

    // 1) hello, binnen 5 seconden na connect (gebeurt direct). Token en/of PIN meesturen;
    //    geheimen worden nooit in het logboek geschreven.
    SetState(ConnectionState::Handshaking);
    std::string helloToken;
    std::string helloPin;
    {
        std::lock_guard<std::mutex> lock(pairingMutex_);
        helloToken = token_;
        helloPin = pairingPin_;
    }
    const bool helloHadToken = !helloToken.empty();
    const bool helloHadPin = !helloPin.empty();
    const Json hello = ctl::MakeHello("Windows laptop", clientId_, udpPort_, helloToken, helloPin);
    {
        Json helloForLog = Json::MakeObject();
        for (const auto& entry : hello.AsObject()) {
            if (entry.first == "token" || entry.first == "pairingPin") {
                helloForLog.Set(entry.first, Json("<verzonden, niet gelogd>"));
            } else {
                helloForLog.Set(entry.first, entry.second);
            }
        }
        LogInfo("control -> hello: " + helloForLog.Dump());
    }
    if (!SendJson(hello)) {
        error = Format("hello verzenden mislukt: WSA %d", WSAGetLastError());
        CloseSocket();
        return false;
    }

    ctl::ControlFrameParser parser;
    uint8_t recvBuffer[8192];
    const int64_t welcomeDeadline = NowMs() + 5000;
    bool welcomeReceived = false;

    auto readAvailable = [&](int waitMs) -> int {
        // Retour: 1 = data gelezen, 0 = niets, -1 = fout/gesloten.
        if (!WaitSocket(sock_, false, waitMs, stopEvent_)) {
            return (WaitForSingleObject(stopEvent_, 0) == WAIT_OBJECT_0) ? -1 : 0;
        }
        while (true) {
            const int n = recv(sock_, reinterpret_cast<char*>(recvBuffer), sizeof(recvBuffer), 0);
            if (n > 0) {
                parser.Feed(recvBuffer, static_cast<size_t>(n));
                return 1;
            }
            if (n == 0) {
                error = "host heeft TCP-verbinding gesloten";
                return -1;
            }
            const int err = WSAGetLastError();
            if (err == WSAEWOULDBLOCK) {
                return 0;
            }
            if (err == WSAEINTR) {
                continue;
            }
            error = Format("recv() mislukt: WSA %d", err);
            return -1;
        }
    };

    // Wacht op welcome.
    while (!welcomeReceived) {
        if (WaitForSingleObject(stopEvent_, 0) == WAIT_OBJECT_0) {
            Json stop = Json::MakeObject();
            stop.Set("type", Json("stop"));
            SendJson(stop, 300);
            error = "gestopt";
            CloseSocket();
            return false;
        }
        if (NowMs() >= welcomeDeadline) {
            error = "geen welcome binnen 5 seconden";
            CloseSocket();
            return false;
        }
        const int readResult = readAvailable(50);
        if (readResult < 0) {
            CloseSocket();
            return false;
        }
        if (readResult > 0) {
            bool anyFrame = false;
            while (true) {
                std::string text;
                std::string frameError;
                const auto pop = parser.Pop(text, &frameError);
                if (pop == ctl::ControlFrameParser::Result::NeedMore) {
                    break;
                }
                if (pop == ctl::ControlFrameParser::Result::Error) {
                    error = frameError;
                    CloseSocket();
                    return false;
                }
                anyFrame = true;
                std::string parseError;
                const auto parsed = Json::Parse(text, &parseError);
                if (!parsed.has_value()) {
                    error = "ongeldige JSON in welcome-fase: " + parseError;
                    CloseSocket();
                    return false;
                }
                const std::string type = parsed->GetString("type");
                if (type == "welcome") {
                    const int64_t protocol = parsed->GetInt64("protocol", ctl::kProtocolVersion);
                    if (protocol != ctl::kProtocolVersion) {
                        error = Format("host gebruikt protocol %lld, client verwacht %u", static_cast<long long>(protocol), ctl::kProtocolVersion);
                        CloseSocket();
                        return false;
                    }
                    metrics_.SetText(metrics_.hostName, Utf8ToWide(parsed->GetString("hostName", "?")));
                    metrics_.SetText(metrics_.hostId, Utf8ToWide(parsed->GetString("hostId", "?")));
                    const std::string newToken = TrimAscii(parsed->GetString("token", ""));
                    {
                        std::lock_guard<std::mutex> lock(pairingMutex_);
                        if (!newToken.empty()) {
                            token_ = newToken;
                            if (!SavePairingToken(newToken)) {
                                LogError("pairing: kon nieuw token niet opslaan in HKCU\\Software\\FluentDisplay\\Token");
                            } else {
                                LogInfo("pairing: nieuw token ontvangen van host en opgeslagen in HKCU\\Software\\FluentDisplay\\Token");
                            }
                        }
                        // PIN wordt na succesvolle handshake altijd uit het geheugen gewist (nooit opgeslagen).
                        if (!pairingPin_.empty() || !pairingPinInitial_.empty()) {
                            LogInfo("pairing: PIN gewist uit geheugen (niet opgeslagen)");
                        }
                        pairingPin_.clear();
                        pairingPinInitial_.clear();
                    }
                    {
                        Json welcomeForLog = Json::MakeObject();
                        for (const auto& entry : parsed->AsObject()) {
                            if (entry.first == "token") {
                                welcomeForLog.Set(entry.first, Json("<opgeslagen in register, niet gelogd>"));
                            } else {
                                welcomeForLog.Set(entry.first, entry.second);
                            }
                        }
                        LogInfo("control <- welcome: " + welcomeForLog.Dump());
                    }
                    welcomeReceived = true;
                    handshakeCompleted = true;
                    SetState(ConnectionState::Connected);
                    break;
                }
                if (type == "error") {
                    const std::string code = parsed->GetString("code", "?");
                    if (code == "pairingRequired") {
                        bool needPinFromUi = false;
                        bool retryWithCliPin = false;
                        {
                            std::lock_guard<std::mutex> lock(pairingMutex_);
                            if (helloHadPin) {
                                // Meegestuurde PIN (en eventueel token) is afgewezen: wissen en (opnieuw) vragen.
                                pairingPin_.clear();
                                if (helloHadToken && !token_.empty()) {
                                    token_.clear();
                                    ClearPairingToken();
                                    LogWarn("pairing: host vereist pairing; meegestuurde PIN en token afgewezen (token gewist)");
                                } else {
                                    LogWarn("pairing: host vereist pairing; meegestuurde PIN werd afgewezen");
                                }
                                needPinFromUi = true;
                            } else if (helloHadToken) {
                                // Token is afgewezen/verlopen: verwijderen uit het register.
                                token_.clear();
                                ClearPairingToken();
                                LogWarn("pairing: host vereist pairing; opgeslagen token afgewezen en gewist");
                                if (!pairingPinInitial_.empty()) {
                                    pairingPin_ = pairingPinInitial_;
                                    retryWithCliPin = true;
                                } else {
                                    needPinFromUi = true;
                                }
                            } else {
                                pairingPin_.clear();
                                needPinFromUi = true;
                                LogInfo("pairing: host vereist pairing; geen geldig token, PIN nodig");
                            }
                        }
                        CloseSocket();
                        if (needPinFromUi) {
                            pairingWaiting_ = true;
                            metrics_.SetText(metrics_.lastError, L"Host vereist pairing: voer de 6-cijferige PIN in.");
                            metrics_.SetText(metrics_.lastStatus, L"Paring vereist");
                            SetState(ConnectionState::PairingRequired);
                            error = "pairing vereist (wacht op PIN)";
                        } else if (retryWithCliPin) {
                            error = "pairing vereist (opnieuw proberen met CLI-PIN)";
                            pairingRetryImmediate_ = true;
                            LogInfo("pairing: opnieuw verbinden met meegegeven CLI-PIN");
                        } else {
                            error = "pairing vereist";
                        }
                        return false;
                    }
                    error = "host error tijdens handshake: " + code + " " + parsed->GetString("message", "");
                    CloseSocket();
                    return false;
                }
                // Onbekende berichten in handshakefase negeren (behalve heartbeat beantwoorden).
                if (!HandleMessage(text)) {
                    error = "verzenden van antwoord mislukt tijdens handshake";
                    CloseSocket();
                    return false;
                }
            }
            (void)anyFrame;
        }
    }

    // 2) start
    StreamConfig config = CurrentConfig();
    {
        std::lock_guard<std::mutex> lock(configMutex_);
        configDirty_ = false;
    }
    const Json start = ctl::MakeStart(config);
    LogInfo("control -> start: " + start.Dump());
    if (!SendJson(start)) {
        error = "start verzenden mislukt";
        CloseSocket();
        return false;
    }

    int64_t lastFeedbackMs = 0;
    int64_t lastPingMs = 0;
    int64_t lastRxMs = NowMs();
    int64_t lastKeyframeRequestMs = 0;

    while (true) {
        if (WaitForSingleObject(stopEvent_, 0) == WAIT_OBJECT_0) {
            Json stop = Json::MakeObject();
            stop.Set("type", Json("stop"));
            SendJson(stop, 300);
            LogInfo("control -> stop (verbinding gesloten op verzoek van client)");
            error = "gestopt";
            CloseSocket();
            return true;
        }

        const int readResult = readAvailable(10);
        if (readResult < 0) {
            CloseSocket();
            return false;
        }
        if (readResult > 0) {
            while (true) {
                std::string text;
                std::string frameError;
                const auto pop = parser.Pop(text, &frameError);
                if (pop == ctl::ControlFrameParser::Result::NeedMore) {
                    break;
                }
                if (pop == ctl::ControlFrameParser::Result::Error) {
                    error = frameError;
                    CloseSocket();
                    return false;
                }
                if (!HandleMessage(text)) {
                    error = Format("control verzenden mislukt: WSA %d", WSAGetLastError());
                    CloseSocket();
                    return false;
                }
                // Liveness-watchdog: elk volledig ontvangen control-bericht (heartbeat, stats,
                // pong, bitrate, ...) telt als teken van leven van de host.
                lastRxMs = NowMs();
            }
        }

        // Configwijziging vanuit de UI versturen (zelfde velden als start).
        StreamConfig newConfig;
        bool sendConfig = false;
        {
            std::lock_guard<std::mutex> lock(configMutex_);
            if (configDirty_) {
                newConfig = config_;
                configDirty_ = false;
                sendConfig = true;
            }
        }
        if (sendConfig) {
            const Json cfg = ctl::MakeConfig(newConfig);
            LogInfo("control -> config: " + cfg.Dump());
            if (!SendJson(cfg)) {
                error = "config verzenden mislukt";
                CloseSocket();
                return false;
            }
        }

        // Klembordberichten uit de outbox (gevuld vanuit de UI-thread) versturen.
        std::vector<Json> pendingClipboard;
        {
            std::lock_guard<std::mutex> lock(outboxMutex_);
            pendingClipboard.swap(outbox_);
        }
        for (const Json& clipMsg : pendingClipboard) {
            const std::string clipType = clipMsg.GetString("type");
            if (clipType == "clipboardSet") {
                LogInfo(Format("control -> clipboardSet (%zu UTF-8-bytes; inhoud niet gelogd)", clipMsg.GetString("text").size()));
            } else {
                LogInfo("control -> clipboardGet");
            }
            if (!SendJson(clipMsg)) {
                error = "klembordbericht verzenden mislukt";
                CloseSocket();
                return false;
            }
        }

        const int64_t now = NowMs();
        if (now - lastFeedbackMs >= 500) {
            lastFeedbackMs = now;
            if (!SendFeedback()) {
                error = "feedback verzenden mislukt";
                CloseSocket();
                return false;
            }
        }
        if (now - lastPingMs >= 1000) {
            lastPingMs = now;
            if (!SendPing()) {
                error = "ping verzenden mislukt";
                CloseSocket();
                return false;
            }
        }

        // Keyframe-aanvragen vanuit RTP/depacketizer/decoder: vrijwel direct na packetverlies
        // (max. 40/s, zodat herhaalde aanvragen tijdens een burst niet eindeloos blijven komen).
        if (rtp_.ConsumeKeyframeRequest() && now - lastKeyframeRequestMs >= 25) {
            lastKeyframeRequestMs = now;
            if (!SendKeyframeRequest()) {
                error = "keyframe-request verzenden mislukt";
                CloseSocket();
                return false;
            }
        }

        // Liveness-watchdog: de host stuurt elke seconde een heartbeat. Na 3 seconden zonder
        // enig control-bericht sluiten we de socket en behandelen we dit direct als disconnect,
        // ook wanneer de TCP-verbinding zelf nog niet gesloten is.
        if (now - lastRxMs > 3000) {
            error = "geen hostbericht (heartbeat) ontvangen gedurende 3 seconden";
            LogWarn("control: liveness-time-out (3 s geen heartbeat/bericht); socket wordt gesloten en verbinding als verbroken behandeld");
            CloseSocket();
            return false;
        }
    }
}

void ControlClient::ThreadMain() {
    int backoffMs = 250;
    while (WaitForSingleObject(stopEvent_, 0) != WAIT_OBJECT_0) {
        SetState(ConnectionState::Connecting);
        std::string error;
        bool handshakeCompleted = false;
        metrics_.SetText(metrics_.lastError, L"");
        LogInfo(Format("verbinden met %s:%d (udpPort %u)...", host_.c_str(), port_, udpPort_));
        RunConnection(error, handshakeCompleted);
        CloseSocket();
        rtp_.EndStream();
        {
            // Klembordberichten van een verbroken verbinding niet later alsnog versturen.
            std::lock_guard<std::mutex> lock(outboxMutex_);
            outbox_.clear();
        }
        if (WaitForSingleObject(stopEvent_, 0) == WAIT_OBJECT_0) {
            break;
        }

        // Pairing: wacht op een PIN vanuit de UI-dialoog (of stop), zonder reconnect-backoff.
        if (pairingWaiting_.exchange(false)) {
            LogInfo("pairing: wachten op PIN-invoer van de gebruiker...");
            bool havePin = false;
            while (WaitForSingleObject(stopEvent_, 0) != WAIT_OBJECT_0) {
                {
                    std::lock_guard<std::mutex> lock(pairingMutex_);
                    havePin = !pairingPin_.empty();
                }
                if (havePin) {
                    break;
                }
                WaitForSingleObject(pairingEvent_, 50);
            }
            if (!havePin) {
                break;
            }
            LogInfo("pairing: PIN ontvangen van de gebruiker; opnieuw verbinden");
            backoffMs = 250;
            continue;
        }
        if (pairingRetryImmediate_.exchange(false)) {
            backoffMs = 250;
            continue;
        }

        metrics_.SetText(metrics_.lastError, Utf8ToWide(error));
        metrics_.SetText(metrics_.lastStatus, L"Verbinding verbroken: " + Utf8ToWide(error));
        LogWarn(Format("controlverbinding verbroken: %s (reconnect over %d ms)", error.c_str(), backoffMs));
        SetState(ConnectionState::Reconnecting);
        metrics_.reconnects.fetch_add(1);
        // Na een geslaagde sessie begint de backoff weer op 250 ms; anders verdubbelt hij.
        if (handshakeCompleted) {
            backoffMs = 250;
        }
        if (!SleepInterruptible(backoffMs)) {
            break;
        }
        backoffMs = std::min(backoffMs * 2, 5000);
    }
    CloseSocket();
    SetState(ConnectionState::Disconnected);
    running_ = false;
}

}  // namespace fd
