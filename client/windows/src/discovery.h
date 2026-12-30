#pragma once

#include "common.h"

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace fd {

struct DiscoveredHost {
    std::wstring instanceName;  // volledige DNS-SD instance-FQDN
    std::wstring displayName;   // "Fluent Display on Mac"
    std::wstring hostName;      // TXT host=... of SRV-target
    std::wstring hostId;        // TXT id=...
    std::string ip;             // IPv4-adres uit DnsServiceResolve
    uint16_t port = 47800;
    int width = 0;
    int height = 0;
    int fps = 0;
    int bitrateKbps = 0;
    int maxBitrateKbps = 0;
    std::wstring codecs;
    std::wstring txtSummary;
    int64_t lastSeenMs = 0;
};

// mDNS/DNS-SD-discovery via de Windows DNS-SD API (dnsapi.dll): DnsServiceBrowse op
// _fluentdisplay._tcp.local en DnsServiceResolve per gevonden instantie. De client bindt
// zelf geen poort 5353. Resultaten worden in een achtergrondthread bijgehouden; een
// callback meldt wijzigingen (de App marshalt die naar de UI-thread).
class ServiceDiscovery {
public:
    static constexpr const wchar_t* kServiceType = L"_fluentdisplay._tcp.local";

    ServiceDiscovery();
    ~ServiceDiscovery();

    ServiceDiscovery(const ServiceDiscovery&) = delete;
    ServiceDiscovery& operator=(const ServiceDiscovery&) = delete;

    void SetOnChanged(std::function<void()> onChanged);
    bool Start();
    void Stop();
    bool IsRunning() const;
    std::vector<DiscoveredHost> Snapshot() const;

private:
    class Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace fd
