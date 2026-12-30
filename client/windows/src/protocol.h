#pragma once

#include "common.h"

#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace fd {

// Kleine, zelfstandige JSON-DOM (geen externe dependency). Ondersteunt objecten,
// arrays, strings (UTF-8, inclusief \uXXXX), getallen, bool en null.
class Json {
public:
    enum class Type { Null, Bool, Number, String, Array, Object };
    using Array = std::vector<Json>;
    using Object = std::vector<std::pair<std::string, Json>>;

    Json() = default;
    explicit Json(bool value) : type_(Type::Bool), bool_(value) {}
    explicit Json(double value) : type_(Type::Number), number_(value) {}
    explicit Json(int value) : type_(Type::Number), number_(static_cast<double>(value)) {}
    explicit Json(int64_t value) : type_(Type::Number), number_(static_cast<double>(value)) {}
    explicit Json(uint32_t value) : type_(Type::Number), number_(static_cast<double>(value)) {}
    explicit Json(std::string value) : type_(Type::String), string_(std::move(value)) {}
    explicit Json(const char* value) : type_(Type::String), string_(value != nullptr ? value : "") {}
    explicit Json(std::wstring_view value) : type_(Type::String), string_(WideToUtf8(value)) {}

    static Json MakeObject() { Json j; j.type_ = Type::Object; return j; }
    static Json MakeArray() { Json j; j.type_ = Type::Array; return j; }

    Type GetType() const { return type_; }
    bool IsNull() const { return type_ == Type::Null; }
    bool IsObject() const { return type_ == Type::Object; }
    bool IsArray() const { return type_ == Type::Array; }
    bool IsString() const { return type_ == Type::String; }
    bool IsNumber() const { return type_ == Type::Number; }
    bool IsBool() const { return type_ == Type::Bool; }

    bool AsBool(bool fallback = false) const { return type_ == Type::Bool ? bool_ : fallback; }
    double AsNumber(double fallback = 0.0) const { return type_ == Type::Number ? number_ : fallback; }
    const std::string& AsString() const { return string_; }
    const Array& AsArray() const { return array_; }
    Array& AsArray() { return array_; }
    const Object& AsObject() const { return object_; }
    Object& AsObject() { return object_; }

    // Object-accessors
    Json& Set(const std::string& key, Json value);
    const Json* Find(std::string_view key) const;
    bool Has(std::string_view key) const { return Find(key) != nullptr; }
    std::string GetString(std::string_view key, const std::string& fallback = {}) const;
    double GetNumber(std::string_view key, double fallback = 0.0) const;
    int64_t GetInt64(std::string_view key, int64_t fallback = 0) const;
    bool GetBool(std::string_view key, bool fallback = false) const;

    // Array-accessors
    void Push(Json value) { array_.push_back(std::move(value)); }
    size_t Size() const { return type_ == Type::Array ? array_.size() : type_ == Type::Object ? object_.size() : 0; }

    std::string Dump() const;
    static std::optional<Json> Parse(std::string_view text, std::string* error = nullptr);

private:
    void DumpTo(std::string& out) const;

    Type type_ = Type::Null;
    bool bool_ = false;
    double number_ = 0.0;
    std::string string_;
    Array array_;
    Object object_;
};

namespace ctl {

constexpr uint32_t kMaxControlFrameBytes = 1024 * 1024;
constexpr uint16_t kProtocolVersion = 1;

// Framing: 4-byte big-endian uint32 lengte + UTF-8 JSON.
std::vector<uint8_t> EncodeControlFrame(const Json& message);
std::vector<uint8_t> EncodeControlFrame(const std::string& jsonUtf8);
Json MakeHello(const std::string& clientName, const std::string& clientId, uint16_t udpPort,
               const std::string& token = {}, const std::string& pairingPin = {});
Json MakeStart(const StreamConfig& config);
Json MakeConfig(const StreamConfig& config);

class ControlFrameParser {
public:
    enum class Result { NeedMore, Frame, Error };

    void Feed(const uint8_t* data, size_t size);
    Result Pop(std::string& jsonOut, std::string* error = nullptr);
    void Clear() { buffer_.clear(); }
    size_t Buffered() const { return buffer_.size(); }

private:
    std::vector<uint8_t> buffer_;
};

}  // namespace ctl

class RtpSession;

// Beheert de TCP-controlverbinding in een eigen thread: handshake, start/config,
// heartbeats, ping/pong, feedback en reconnect met backoff.
class ControlClient {
public:
    ControlClient(Metrics& metrics, RtpSession& rtp);
    ~ControlClient();

    ControlClient(const ControlClient&) = delete;
    ControlClient& operator=(const ControlClient&) = delete;

    bool Start(const std::string& host, int port, const StreamConfig& config, uint16_t udpPort,
               const std::string& pairingPin = {}, const std::string& tokenOverride = {});
    void Stop();
    void UpdateConfig(const StreamConfig& config);
    // Levert een PIN voor de volgende hello (vanuit de modale PIN-dialoog of CLI); wekt de wachtende controlthread.
    void SubmitPairingPin(const std::string& pin);
    bool IsRunning() const { return running_.load(); }

    // Klembord via het controlekanaal (thread-safe; worden door de controlthread verstuurd).
    // Retourneren false als er geen actieve verbinding is.
    bool SendClipboardSet(const std::string& utf8Text);
    bool RequestClipboard();

private:
    void ThreadMain();
    bool RunConnection(std::string& error, bool& handshakeCompleted);
    void CloseSocket();
    bool SendJson(const Json& message, int timeoutMs = 2000);
    bool EnqueueControlMessage(const Json& message);
    bool SendFeedback();
    bool SendPing();
    bool SendKeyframeRequest();
    bool HandleMessage(const std::string& jsonText);
    StreamConfig CurrentConfig();
    bool SleepInterruptible(int milliseconds);
    void SetState(ConnectionState state);

    Metrics& metrics_;
    RtpSession& rtp_;
    std::string host_;
    int port_ = 47800;
    uint16_t udpPort_ = 0;
    std::string clientId_;

    SOCKET sock_ = INVALID_SOCKET;
    std::atomic<bool> running_{false};
    HANDLE stopEvent_ = nullptr;
    HANDLE wakeEvent_ = nullptr;
    HANDLE pairingEvent_ = nullptr;
    std::thread thread_;

    std::mutex configMutex_;
    StreamConfig config_;
    bool configDirty_ = false;

    // Pairing: token (hex) wordt persistent opgeslagen; de PIN leeft alleen kort in het geheugen.
    std::mutex pairingMutex_;
    std::string token_;
    std::string pairingPin_;
    std::string pairingPinInitial_;
    std::atomic<bool> pairingWaiting_{false};
    std::atomic<bool> pairingRetryImmediate_{false};

    // Outbox voor berichten vanuit de UI-thread (klembord); alleen de controlthread verstuurt.
    std::mutex outboxMutex_;
    std::vector<Json> outbox_;
};

}  // namespace fd
