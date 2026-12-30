#include "discovery.h"

#include <windns.h>
#include <objbase.h>

#include <algorithm>
#include <atomic>
#include <map>
#include <mutex>
#include <thread>

namespace fd {

namespace {

constexpr int64_t kResolvedRefreshMs = 3000;
constexpr int64_t kUnresolvedRetryMs = 1200;
constexpr int kMaxInitialResolveFailures = 4;
constexpr int kMaxRefreshResolveFailures = 2;

std::wstring ToLowerWide(std::wstring text) {
    std::transform(text.begin(), text.end(), text.begin(), [](wchar_t c) { return static_cast<wchar_t>(towlower(c)); });
    return text;
}

std::wstring TrimDot(std::wstring text) {
    while (!text.empty() && text.back() == L'.') {
        text.pop_back();
    }
    return text;
}

std::wstring NormalizeKey(const std::wstring& instance) {
    return ToLowerWide(TrimDot(instance));
}

const std::wstring kServiceSuffix = L"._fluentdisplay._tcp.local";

std::wstring MakeDisplayName(const std::wstring& instanceFqdn) {
    std::wstring text = TrimDot(instanceFqdn);
    const std::wstring lower = ToLowerWide(text);
    const size_t pos = lower.rfind(kServiceSuffix);
    if (pos != std::wstring::npos) {
        return text.substr(0, pos);
    }
    // Fallback: alles vóór het eerste "._" dat op de servicenaam lijkt.
    const size_t dot = text.find(L"._");
    return dot != std::wstring::npos ? text.substr(0, dot) : text;
}

std::wstring CleanHostName(const std::wstring& host) {
    std::wstring text = TrimDot(host);
    const std::wstring lower = ToLowerWide(text);
    if (lower.size() > 6 && lower.compare(lower.size() - 6, 6, L".local") == 0) {
        text.resize(text.size() - 6);
    }
    return text;
}

std::wstring StripSpaces(std::wstring text) {
    while (!text.empty() && (text.front() == L' ' || text.front() == L'\t')) {
        text.erase(text.begin());
    }
    while (!text.empty() && (text.back() == L' ' || text.back() == L'\t')) {
        text.pop_back();
    }
    return text;
}

std::wstring HexBytes(const void* data, size_t size) {
    const auto* bytes = static_cast<const unsigned char*>(data);
    std::wstring out;
    char buf[4];
    for (size_t i = 0; i < size; ++i) {
        std::snprintf(buf, sizeof(buf), "%02X", bytes[i]);
        out += Utf8ToWide(buf);
    }
    return out;
}

}  // namespace

// ===========================================================================
// ServiceDiscovery::Impl
// ===========================================================================

class ServiceDiscovery::Impl {
public:
    Impl() {
        wakeEvent_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        callbacksIdleEvent_ = CreateEventW(nullptr, TRUE, TRUE, nullptr);
    }

    ~Impl() {
        Stop();
        if (wakeEvent_ != nullptr) CloseHandle(wakeEvent_);
        if (callbacksIdleEvent_ != nullptr) CloseHandle(callbacksIdleEvent_);
        wakeEvent_ = callbacksIdleEvent_ = nullptr;
    }

    struct Entry {
        DiscoveredHost host;
        bool resolved = false;
        bool resolving = false;
        int resolveFailures = 0;
        int64_t lastResolveAttemptMs = 0;
        uint64_t currentResolveId = 0;
    };

    struct BrowseEvent {
        DWORD status = 0;
        DWORD recordFlags = 0;
        DWORD recordType = 0;
        bool deleteFlag = false;
        std::wstring instance;
        std::wstring recordName;
    };

    struct ResolveContext {
        Impl* impl = nullptr;
        uint64_t id = 0;
        std::wstring key;
        std::wstring queryName;
    };

    struct ResolveEvent {
        uint64_t id = 0;
        std::wstring key;
        DWORD status = 0;
        bool ok = false;
        DiscoveredHost host;
    };

    void SetOnChanged(std::function<void()> callback) {
        std::lock_guard<std::mutex> lock(callbackMutex_);
        onChanged_ = std::move(callback);
    }

    void NotifyChanged() {
        std::function<void()> callback;
        {
            std::lock_guard<std::mutex> lock(callbackMutex_);
            callback = onChanged_;
        }
        if (callback) {
            callback();
        }
    }

    bool Start() {
        if (running_.load()) {
            return true;
        }
        stopRequested_ = false;
        running_ = true;
        browseCancelAck_ = false;
        worker_ = std::thread(&Impl::WorkerMain, this);
        return true;
    }

    void Stop() {
        if (!running_.exchange(false)) {
            return;
        }
        stopRequested_ = true;
        if (wakeEvent_ != nullptr) {
            SetEvent(wakeEvent_);
        }
        if (worker_.joinable()) {
            worker_.join();
        }

        // Browse annuleren; de API levert daarna nog precies één callback met ERROR_CANCELLED.
        LogInfo(Format("mDNS: stoppen (browseActive=%d, open resolves=%d, callbacks=%d)", browseActive_ ? 1 : 0,
                       outstandingResolves_.load(), activeCallbacks_.load()));
        stopping_ = true;
        if (browseActive_) {
            browseActive_ = false;
            LogInfo("mDNS: DnsServiceBrowseCancel aanroepen");
            const DNS_STATUS cancelStatus = DnsServiceBrowseCancel(&browseCancel_);
            LogInfo(Format("mDNS: DnsServiceBrowseCancel terug: %ld", cancelStatus));
            if (cancelStatus != ERROR_SUCCESS) {
                browseCancelAck_ = true;
            }
            const int64_t deadline = NowMs() + 2500;
            while (!browseCancelAck_.load() && NowMs() < deadline) {
                Sleep(10);
            }
            if (!browseCancelAck_.load()) {
                LogWarn("mDNS: browse-cancel-bevestiging niet ontvangen binnen 2,5 s");
            } else {
                LogInfo("mDNS: browse-cancel bevestigd");
            }
        }

        // Openstaande resolves annuleren. Belangrijk: de DNS_SERVICE_CANCEL moet op hetzelfde
        // adres staan als bij de DnsServiceResolve()-aanroep (de API houdt die pointer vast).
        // Tijdens het stoppen (stopping_ == true) laten resolve-callbacks de mapentries staan.
        std::vector<DNS_SERVICE_CANCEL*> pendingCancels;
        {
            std::lock_guard<std::mutex> lock(resolveMutex_);
            for (auto& pair : activeResolves_) {
                pendingCancels.push_back(&pair.second);
            }
        }
        LogInfo(Format("mDNS: %zu openstaande resolve(s) annuleren", pendingCancels.size()));
        for (DNS_SERVICE_CANCEL* cancel : pendingCancels) {
            LogDebug("mDNS: DnsServiceResolveCancel aanroepen");
            const DNS_STATUS cancelStatus = DnsServiceResolveCancel(cancel);
            LogDebug(Format("mDNS: DnsServiceResolveCancel terug: %ld", cancelStatus));
        }
        const int64_t deadline = NowMs() + 2500;
        while ((outstandingResolves_.load() > 0 || activeCallbacks_.load() > 0) && NowMs() < deadline) {
            Sleep(10);
        }
        if (outstandingResolves_.load() > 0) {
            LogWarn(Format("mDNS: %d resolve-callback(s) nog niet afgerond bij stoppen", outstandingResolves_.load()));
        }
        LogInfo("mDNS: discovery gestopt");
    }

    bool IsRunning() const { return running_.load(); }

    std::vector<DiscoveredHost> Snapshot() const {
        std::vector<DiscoveredHost> result;
        std::lock_guard<std::mutex> lock(hostsMutex_);
        for (const auto& pair : entries_) {
            if (pair.second.resolved && !pair.second.host.ip.empty()) {
                result.push_back(pair.second.host);
            }
        }
        std::sort(result.begin(), result.end(), [](const DiscoveredHost& a, const DiscoveredHost& b) {
            const std::wstring al = ToLowerWide(a.displayName);
            const std::wstring bl = ToLowerWide(b.displayName);
            if (al != bl) return al < bl;
            return a.ip < b.ip;
        });
        return result;
    }

private:
    static VOID WINAPI BrowseCallbackStatic(DWORD status, PVOID context, PDNS_RECORD records) {
        auto* self = static_cast<Impl*>(context);
        if (self == nullptr) {
            return;
        }
        self->activeCallbacks_.fetch_add(1);
        self->HandleBrowseCallback(status, records);
        if (self->activeCallbacks_.fetch_sub(1) == 1) {
            SetEvent(self->callbacksIdleEvent_);
        }
    }

    static VOID WINAPI ResolveCallbackStatic(DWORD status, PVOID context, PDNS_SERVICE_INSTANCE instance) {
        auto* ctx = static_cast<ResolveContext*>(context);
        if (ctx == nullptr || ctx->impl == nullptr) {
            delete ctx;
            return;
        }
        Impl* self = ctx->impl;
        self->activeCallbacks_.fetch_add(1);
        self->HandleResolveCallback(ctx, status, instance);
        if (self->activeCallbacks_.fetch_sub(1) == 1) {
            SetEvent(self->callbacksIdleEvent_);
        }
        delete ctx;
    }

    void HandleBrowseCallback(DWORD status, PDNS_RECORD records) {
        if (status == ERROR_CANCELLED || (stopping_.load() && records == nullptr)) {
            browseCancelAck_ = true;
            return;
        }
        // Diagnostiek: één regel per callback met recordtypes; maakt interpretatie van de
        // Windows DNS-SD API controleerbaar in het logboek.
        std::wstring types;
        int count = 0;
        for (PDNS_RECORD record = records; record != nullptr && count < 24; record = record->pNext, ++count) {
            if (!types.empty()) types += L",";
            types += FormatW(L"%u", record->wType);
        }
        LogDebug(Format("mDNS browse-callback: status=%lu records=%d types=%s", status, count, WideToUtf8(types).c_str()));

        std::lock_guard<std::mutex> lock(queueMutex_);
        for (PDNS_RECORD record = records; record != nullptr; record = record->pNext) {
            BrowseEvent event;
            event.status = status;
            event.recordFlags = record->Flags.DW;
            event.recordType = record->wType;
            event.deleteFlag = (record->Flags.DW & DNSREC_DELETE) != 0;
            if (record->pName != nullptr) {
                event.recordName = record->pName;
            }
            if (record->wType == DNS_TYPE_PTR && record->Data.PTR.pNameHost != nullptr) {
                event.instance = record->Data.PTR.pNameHost;
            } else if ((record->wType == DNS_TYPE_SRV || record->wType == DNS_TYPE_TEXT) && record->pName != nullptr) {
                // Sommige Windows-builds leveren naast PTR ook SRV/TXT met de instance-naam in pName.
                const std::wstring lower = ToLowerWide(record->pName);
                if (lower.find(L"._fluentdisplay._tcp.local") != std::wstring::npos) {
                    event.instance = record->pName;
                }
            }
            if (!event.instance.empty()) {
                LogDebug(Format("mDNS browse-record: type=%lu flags=0x%08lX delete=%d name='%s' instance='%s'",
                                record->wType, record->Flags.DW, event.deleteFlag ? 1 : 0,
                                WideToUtf8(event.recordName).c_str(), WideToUtf8(event.instance).c_str()));
                browseQueue_.push_back(std::move(event));
            } else {
                LogDebug(Format("mDNS browse-record zonder bruikbare instance: type=%lu name='%s' flags=0x%08lX",
                                record->wType, record->pName != nullptr ? WideToUtf8(record->pName).c_str() : "-", record->Flags.DW));
            }
        }
        if (wakeEvent_ != nullptr) {
            SetEvent(wakeEvent_);
        }
    }

    static void ParseTxt(PDNS_SERVICE_INSTANCE instance, DiscoveredHost& host, std::wstring& summary) {
        std::map<std::wstring, std::wstring> props;
        std::vector<std::pair<std::wstring, std::wstring>> rawPairs;
        if (instance != nullptr && instance->keys != nullptr && instance->values != nullptr) {
            for (DWORD i = 0; i < instance->dwPropertyCount; ++i) {
                if (instance->keys[i] == nullptr) continue;
                std::wstring key = instance->keys[i] != nullptr ? instance->keys[i] : L"";
                std::wstring value = instance->values[i] != nullptr ? instance->values[i] : L"";
                rawPairs.emplace_back(key, value);
                const size_t eq = key.find(L'=');
                if (eq != std::wstring::npos) {
                    // TXT-string in de vorm "key=value" (key bevat soms het hele paar).
                    const std::wstring k = StripSpaces(key.substr(0, eq));
                    const std::wstring v = StripSpaces(key.substr(eq + 1));
                    if (k.size() + 1 + v.size() >= key.size() && (value.empty() || value == key)) {
                        key = k;
                        value = v;
                    }
                }
                key = ToLowerWide(StripSpaces(key));
                value = StripSpaces(value);
                if (!key.empty()) {
                    props[key] = value;
                }
            }
        }
        auto get = [&](const wchar_t* name) -> std::wstring {
            const auto it = props.find(name);
            return it != props.end() ? it->second : std::wstring();
        };
        host.hostName = get(L"host");
        host.hostId = get(L"id");
        host.width = _wtoi(get(L"width").c_str());
        host.height = _wtoi(get(L"height").c_str());
        host.fps = _wtoi(get(L"fps").c_str());
        host.bitrateKbps = _wtoi(get(L"bitrate").c_str());
        host.maxBitrateKbps = _wtoi(get(L"maxbitrate").c_str());
        host.codecs = get(L"codecs");
        if (host.hostName.empty() && instance != nullptr && instance->pszHostName != nullptr) {
            host.hostName = CleanHostName(instance->pszHostName);
        }

        summary.clear();
        auto append = [&](const wchar_t* key, const std::wstring& value) {
            if (value.empty()) return;
            if (!summary.empty()) summary += L", ";
            summary += key;
            summary += L"=";
            summary += value;
        };
        append(L"proto", get(L"proto"));
        append(L"host", host.hostName);
        append(L"id", host.hostId);
        if (host.width > 0) append(L"width", std::to_wstring(host.width));
        if (host.height > 0) append(L"height", std::to_wstring(host.height));
        if (host.fps > 0) append(L"fps", std::to_wstring(host.fps));
        if (host.bitrateKbps > 0) append(L"bitrate", std::to_wstring(host.bitrateKbps));
        if (host.maxBitrateKbps > 0) append(L"maxBitrate", std::to_wstring(host.maxBitrateKbps));
        append(L"codecs", host.codecs);
        host.txtSummary = summary;

        // Ruwe TXT-paren alleen op debug-niveau voor diagnose.
        std::wstring raw;
        for (const auto& pair : rawPairs) {
            if (!raw.empty()) raw += L" | ";
            raw += pair.first + L"=" + pair.second;
        }
        LogDebug("mDNS TXT: " + WideToUtf8(raw));
    }

    void HandleResolveCallback(ResolveContext* ctx, DWORD status, PDNS_SERVICE_INSTANCE instance) {
        ResolveEvent event;
        event.id = ctx->id;
        event.key = ctx->key;
        event.status = status;
        event.ok = status == ERROR_SUCCESS && instance != nullptr;
        if (event.ok) {
            DiscoveredHost& host = event.host;
            host.instanceName = (instance->pszInstanceName != nullptr && instance->pszInstanceName[0] != L'\0')
                                    ? instance->pszInstanceName
                                    : ctx->queryName;
            host.displayName = MakeDisplayName(host.instanceName);
            host.port = instance->wPort;
            if (instance->ip4Address != nullptr) {
                char ip[INET_ADDRSTRLEN] = {};
                if (inet_ntop(AF_INET, instance->ip4Address, ip, sizeof(ip)) != nullptr) {
                    host.ip = ip;
                }
                LogDebug(Format("mDNS resolve: ip4 raw=%s -> %s", WideToUtf8(HexBytes(instance->ip4Address, 4)).c_str(),
                                host.ip.c_str()));
            }
            std::wstring summary;
            ParseTxt(instance, host, summary);
            if (host.port == 0 || host.ip.empty()) {
                event.ok = false;
            }
        }
        {
            std::lock_guard<std::mutex> lock(queueMutex_);
            resolveQueue_.push_back(std::move(event));
        }
        if (!stopping_.load()) {
            std::lock_guard<std::mutex> lock(resolveMutex_);
            activeResolves_.erase(ctx->id);
        }
        outstandingResolves_.fetch_sub(1);
        if (wakeEvent_ != nullptr) {
            SetEvent(wakeEvent_);
        }
    }

    void StartBrowse() {
        browseQuery_ = kServiceType;
        DNS_SERVICE_BROWSE_REQUEST request = {};
        request.Version = DNS_QUERY_REQUEST_VERSION1;
        request.InterfaceIndex = 0;
        request.QueryName = browseQuery_.c_str();
        request.pBrowseCallback = &Impl::BrowseCallbackStatic;
        request.pQueryContext = this;
        // De cancel-struct moet op een vaste locatie staan: DnsServiceBrowseCancel moet
        // dezelfde pointer krijgen als die bij DnsServiceBrowse is doorgegeven.
        browseCancel_ = {};
        const DNS_STATUS status = DnsServiceBrowse(&request, &browseCancel_);
        if (status == ERROR_SUCCESS || status == DNS_REQUEST_PENDING) {
            browseActive_ = true;
            lastBrowseAttemptMs_ = NowMs();
            LogInfo(Format("mDNS: DnsServiceBrowse gestart voor %s (status=%ld)", WideToUtf8(browseQuery_).c_str(), status));
        } else {
            browseActive_ = false;
            lastBrowseAttemptMs_ = NowMs();
            LogWarn(Format("mDNS: DnsServiceBrowse mislukt (status=%ld); nieuwe poging over 5 s", status));
        }
    }

    void StartResolve(const std::wstring& key, int64_t nowMs, const std::wstring& queryName, uint64_t id) {
        auto* ctx = new ResolveContext();
        ctx->impl = this;
        ctx->key = key;
        ctx->queryName = queryName;
        ctx->id = id;

        DNS_SERVICE_RESOLVE_REQUEST request = {};
        request.Version = DNS_QUERY_REQUEST_VERSION1;
        request.InterfaceIndex = 0;
        request.QueryName = ctx->queryName.data();
        request.pResolveCompletionCallback = &Impl::ResolveCallbackStatic;
        request.pQueryContext = ctx;
        outstandingResolves_.fetch_add(1);
        // Stable cancel-struct in de map (std::map-nodes verhuizen niet). De callback
        // verwijdert de entry pas nadat DnsServiceResolve is afgerond.
        DNS_SERVICE_CANCEL* cancelPtr = nullptr;
        {
            std::lock_guard<std::mutex> lock(resolveMutex_);
            auto inserted = activeResolves_.emplace(ctx->id, DNS_SERVICE_CANCEL{});
            cancelPtr = &inserted.first->second;
        }
        const DNS_STATUS status = DnsServiceResolve(&request, cancelPtr);
        if (status == ERROR_SUCCESS || status == DNS_REQUEST_PENDING) {
            // resolving blijft true; de callback rondt af.
            LogDebug(Format("mDNS: DnsServiceResolve gestart voor '%s' (status=%ld, poging volgt)", WideToUtf8(queryName).c_str(), status));
        } else {
            {
                std::lock_guard<std::mutex> lock(resolveMutex_);
                activeResolves_.erase(ctx->id);
            }
            outstandingResolves_.fetch_sub(1);
            LogWarn(Format("mDNS: DnsServiceResolve voor '%s' mislukt (status=%ld)", WideToUtf8(queryName).c_str(), status));
            ResolveEvent failure;
            failure.id = ctx->id;
            failure.key = key;
            failure.status = static_cast<DWORD>(status);
            failure.ok = false;
            {
                std::lock_guard<std::mutex> lock(queueMutex_);
                resolveQueue_.push_back(std::move(failure));
            }
            delete ctx;
        }
        (void)nowMs;
    }

    void ProcessBrowseEvents(bool& changed) {
        std::vector<BrowseEvent> events;
        {
            std::lock_guard<std::mutex> lock(queueMutex_);
            events.swap(browseQueue_);
        }
        for (const auto& event : events) {
            if (event.status != ERROR_SUCCESS) {
                LogDebug(Format("mDNS browse-event met status=%lu genegeerd", event.status));
                continue;
            }
            if (event.instance.empty()) {
                continue;
            }
            const std::wstring key = NormalizeKey(event.instance);
            const int64_t now = NowMs();
            if (event.deleteFlag) {
                bool removed = false;
                {
                    std::lock_guard<std::mutex> lock(hostsMutex_);
                    removed = entries_.erase(key) > 0;
                }
                if (removed) {
                    LogInfo("mDNS: service verwijderd (goodbye/delete): " + WideToUtf8(MakeDisplayName(event.instance)));
                    changed = true;
                }
                continue;
            }
            bool needResolve = false;
            std::wstring queryName;
            uint64_t resolveId = 0;
            {
                std::lock_guard<std::mutex> lock(hostsMutex_);
                auto it = entries_.find(key);
                if (it == entries_.end()) {
                    Entry entry;
                    entry.host.instanceName = event.instance;
                    entry.host.displayName = MakeDisplayName(event.instance);
                    entries_[key] = entry;
                    it = entries_.find(key);
                    LogInfo("mDNS browse: service gevonden: '" + WideToUtf8(it->second.host.displayName) + "' (" +
                            WideToUtf8(event.instance) + ")");
                    needResolve = true;
                } else if (!it->second.resolving && now - it->second.lastResolveAttemptMs >= 1200) {
                    needResolve = true;
                }
                if (needResolve) {
                    resolveId = ++nextResolveId_;
                    it->second.resolving = true;
                    it->second.lastResolveAttemptMs = now;
                    it->second.currentResolveId = resolveId;
                    queryName = it->second.host.instanceName;
                }
            }
            if (needResolve) {
                StartResolve(key, now, queryName, resolveId);
            }
        }
    }

    void ProcessResolveEvents(bool& changed) {
        std::vector<ResolveEvent> events;
        {
            std::lock_guard<std::mutex> lock(queueMutex_);
            events.swap(resolveQueue_);
        }
        for (auto& event : events) {
            const int64_t now = NowMs();
            bool removed = false;
            bool logInfo = false;
            std::string logLine;
            {
                std::lock_guard<std::mutex> lock(hostsMutex_);
                auto it = entries_.find(event.key);
                if (it == entries_.end()) {
                    continue;
                }
                Entry& entry = it->second;
                if (entry.currentResolveId != event.id) {
                    // Verlate callback van een geannuleerde/time-out resolve: negeren.
                    continue;
                }
                entry.resolving = false;
                entry.currentResolveId = 0;
                entry.lastResolveAttemptMs = now;
                if (event.ok) {
                    const bool first = !entry.resolved;
                    const bool infoChanged = first || entry.host.ip != event.host.ip || entry.host.port != event.host.port ||
                                             entry.host.hostId != event.host.hostId || entry.host.hostName != event.host.hostName ||
                                             entry.host.txtSummary != event.host.txtSummary;
                    entry.host = event.host;
                    entry.host.lastSeenMs = now;
                    entry.resolved = true;
                    entry.resolveFailures = 0;
                    if (infoChanged) {
                        changed = true;
                        logInfo = true;
                        logLine = Format("mDNS resolve: '%s' -> %s:%u TXT{%s}",
                                         WideToUtf8(entry.host.displayName).c_str(), entry.host.ip.c_str(), entry.host.port,
                                         WideToUtf8(entry.host.txtSummary).c_str());
                    } else {
                        LogDebug(Format("mDNS refresh: '%s' -> %s:%u", WideToUtf8(entry.host.displayName).c_str(),
                                        entry.host.ip.c_str(), entry.host.port));
                    }
                } else {
                    ++entry.resolveFailures;
                    const int maxFailures = entry.resolved ? kMaxRefreshResolveFailures : kMaxInitialResolveFailures;
                    LogWarn(Format("mDNS resolve mislukt voor '%s' (status=%lu, poging %d/%d)",
                                   WideToUtf8(entry.host.displayName).c_str(), event.status, entry.resolveFailures, maxFailures));
                    if (entry.resolveFailures >= maxFailures) {
                        removed = true;
                        logLine = Format("mDNS: host offline/verwijderd: '%s' (%s)", WideToUtf8(entry.host.displayName).c_str(),
                                         entry.host.ip.empty() ? "niet resolvebaar" : entry.host.ip.c_str());
                        entries_.erase(it);
                        changed = true;
                    }
                }
            }
            if (logInfo) {
                LogInfo(logLine);
            }
            if (removed) {
                LogInfo(logLine);
            }
        }
    }

    void CheckResolveTimeouts(bool& changed) {
        const int64_t now = NowMs();
        std::vector<DNS_SERVICE_CANCEL*> cancels;
        {
            std::lock_guard<std::mutex> lock(hostsMutex_);
            for (auto it = entries_.begin(); it != entries_.end();) {
                Entry& entry = it->second;
                if (!entry.resolving || now - entry.lastResolveAttemptMs < 2200) {
                    ++it;
                    continue;
                }
                {   // Het bijbehorende DNS-SD resolve-verzoek annuleren (stabiele mappointer).
                    std::lock_guard<std::mutex> resolveLock(resolveMutex_);
                    auto active = activeResolves_.find(entry.currentResolveId);
                    if (active != activeResolves_.end()) {
                        cancels.push_back(&active->second);
                    }
                }
                entry.resolving = false;
                entry.currentResolveId = 0;
                entry.lastResolveAttemptMs = now;
                ++entry.resolveFailures;
                const int maxFailures = entry.resolved ? kMaxRefreshResolveFailures : kMaxInitialResolveFailures;
                if (entry.resolveFailures >= maxFailures) {
                    LogInfo(Format("mDNS: host offline/verwijderd: '%s' (%s) [resolve-time-out]",
                                   WideToUtf8(entry.host.displayName).c_str(),
                                   entry.host.ip.empty() ? "niet resolvebaar" : entry.host.ip.c_str()));
                    it = entries_.erase(it);
                    changed = true;
                } else {
                    LogDebug(Format("mDNS resolve time-out voor '%s' (poging %d/%d)", WideToUtf8(entry.host.displayName).c_str(),
                                    entry.resolveFailures, maxFailures));
                    ++it;
                }
            }
        }
        for (DNS_SERVICE_CANCEL* cancel : cancels) {
            DnsServiceResolveCancel(cancel);
        }
    }

    void RefreshEntries() {
        const int64_t now = NowMs();
        struct PendingResolve {
            std::wstring key;
            std::wstring queryName;
            uint64_t id = 0;
        };
        std::vector<PendingResolve> pending;
        {
            std::lock_guard<std::mutex> lock(hostsMutex_);
            for (auto& pair : entries_) {
                Entry& entry = pair.second;
                if (entry.resolving) {
                    continue;
                }
                const int64_t interval = entry.resolved ? kResolvedRefreshMs : kUnresolvedRetryMs;
                if (now - entry.lastResolveAttemptMs >= interval) {
                    const uint64_t id = ++nextResolveId_;
                    entry.resolving = true;
                    entry.lastResolveAttemptMs = now;
                    entry.currentResolveId = id;
                    pending.push_back({pair.first, entry.host.instanceName, id});
                }
            }
        }
        for (const auto& item : pending) {
            StartResolve(item.key, now, item.queryName, item.id);
        }
    }

    void WorkerMain() {
        const HRESULT comHr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        StartBrowse();
        while (!stopRequested_) {
            const DWORD wait = WaitForSingleObject(wakeEvent_, 150);
            (void)wait;
            bool changed = false;
            ProcessBrowseEvents(changed);
            ProcessResolveEvents(changed);
            if (!browseActive_ && NowMs() - lastBrowseAttemptMs_ >= 5000) {
                StartBrowse();
            }
            CheckResolveTimeouts(changed);
            RefreshEntries();
            ProcessResolveEvents(changed);
            if (changed) {
                NotifyChanged();
            }
        }
        if (SUCCEEDED(comHr)) {
            CoUninitialize();
        }
    }

    std::thread worker_;
    std::atomic<bool> running_{false};
    std::atomic<bool> stopRequested_{false};
    std::atomic<bool> stopping_{false};
    HANDLE wakeEvent_ = nullptr;
    HANDLE callbacksIdleEvent_ = nullptr;

    std::function<void()> onChanged_;
    std::mutex callbackMutex_;

    mutable std::mutex hostsMutex_;
    std::map<std::wstring, Entry> entries_;

    std::mutex queueMutex_;
    std::vector<BrowseEvent> browseQueue_;
    std::vector<ResolveEvent> resolveQueue_;

    // Browse-toestand: alleen de worker start; Stop() cancel't nadat de worker is gejoined.
    std::wstring browseQuery_;
    bool browseActive_ = false;
    DNS_SERVICE_CANCEL browseCancel_ = {};
    int64_t lastBrowseAttemptMs_ = 0;
    std::atomic<bool> browseCancelAck_{false};

    // Resolve-toestand.
    std::mutex resolveMutex_;
    std::map<uint64_t, DNS_SERVICE_CANCEL> activeResolves_;
    std::atomic<int> outstandingResolves_{0};
    uint64_t nextResolveId_ = 0;

    std::atomic<int> activeCallbacks_{0};
};

// ===========================================================================
// ServiceDiscovery facade
// ===========================================================================

ServiceDiscovery::ServiceDiscovery() : impl_(std::make_unique<Impl>()) {}

ServiceDiscovery::~ServiceDiscovery() = default;

void ServiceDiscovery::SetOnChanged(std::function<void()> onChanged) {
    impl_->SetOnChanged(std::move(onChanged));
}

bool ServiceDiscovery::Start() {
    return impl_->Start();
}

void ServiceDiscovery::Stop() {
    impl_->Stop();
}

bool ServiceDiscovery::IsRunning() const {
    return impl_->IsRunning();
}

std::vector<DiscoveredHost> ServiceDiscovery::Snapshot() const {
    return impl_->Snapshot();
}

}  // namespace fd
