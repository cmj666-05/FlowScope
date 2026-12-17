#pragma once
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <map>
#include <unordered_map>
#include <vector>

struct Bytes {
    uint64_t up{}, down{};
    uint64_t total() const { return up + down; }
    Bytes& operator+=(Bytes b) { up += b.up; down += b.down; return *this; }
    friend bool operator==(Bytes, Bytes) = default;
};
inline Bytes delta(Bytes a, Bytes b) { return {a.up >= b.up ? a.up - b.up : 0, a.down >= b.down ? a.down - b.down : 0}; }
int compareAppPath(std::wstring_view left, std::wstring_view right) noexcept;
struct AppPathLess {
    using is_transparent = void;
    bool operator()(std::wstring_view left, std::wstring_view right) const noexcept {
        return compareAppPath(left, right) < 0;
    }
};
template<class V> using AppMap = std::map<std::wstring, V, AppPathLess>;
using Tally = AppMap<Bytes>;
inline constexpr auto unknown = L"?";
struct Link {
    std::string id, protocol, type, source, inbound, destination, start;
    unsigned sourcePort{}, inboundPort{}, destinationPort{};
    std::wstring process;
    Bytes bytes;
    bool external{};
};
enum class Basis : int { none, api, destination, port, tun, mixed, global };
inline const wchar_t* basisName(Basis source) {
    switch(source) {
    case Basis::api: return L"API 出站链";
    case Basis::destination: return L"API 含目标地址估算";
    case Basis::port: return L"端口估算";
    case Basis::tun: return L"TUN 估算";
    case Basis::mixed: return L"端口 / TUN 估算";
    case Basis::global: return L"全局 ETW";
    default: return L"来源未知";
    }
}
struct Snapshot { Bytes total; std::vector<Link> links; Basis basis{Basis::api}; };
// ETW timestamps are UTC FILETIME milliseconds. Keep the smoothed aggregate
// for the graph, and preserve the minute boundaries for durable accounting.
struct EtwMinute {
    uint64_t utcMs{};
    Tally bytes;
};
struct EtwWindow {
    uint64_t throughMs{}; // exclusive end, also advanced on idle polls
    std::vector<EtwMinute> minutes;
};
struct Tick {
    Tally bytes;
    std::wstring status;
    bool live{};
    Bytes external;
    bool coverageComplete{true};
    double spanSeconds{};
    Basis basis{};
    unsigned timeouts{};
    EtwWindow etw{};
};

uint64_t etwUtcNowMs() noexcept;
class EtwBucketQueue {
    std::map<uint64_t, Tally> buckets_;
    uint64_t startMs_{}, lastCutoffMs_{};
    bool hasCutoff_{}, closed_{};
    Tally takeUntil(uint64_t endMs, double* span, EtwWindow* window);
public:
    static constexpr uint64_t kBucketMs = 100;
    // Watermark lag must exceed ETW's 1000ms FlushTimer + ProcessTrace multi-CPU sort latency
    // so drain() only emits closed, complete buckets (no 2x spike followed by near-zero valley).
    static constexpr uint64_t kGuardMs = 1500;
    static constexpr size_t kMaxPendingBuckets = 600;

    void add(uint64_t eventTimeMs, const std::wstring& path, Bytes bytes);
    void addBucket(uint64_t bucketIndex, const std::wstring& path, Bytes bytes);
    Tally drain(uint64_t nowMs, double* spanSecondsOut = nullptr, EtwWindow* window = nullptr);
    Tally finish(uint64_t stopMs, double* spanSecondsOut = nullptr, EtwWindow* window = nullptr);
    void reset(uint64_t nowMs = 0);
    bool empty() const noexcept { return buckets_.empty(); }
    size_t bucketCount() const noexcept { return buckets_.size(); }
};

struct EtwLossCounts {
    uint32_t events{}, buffers{};
    bool observe(uint32_t newEvents, uint32_t newBuffers) noexcept {
        const bool complete = newEvents == events && newBuffers == buffers;
        events = newEvents;
        buffers = newBuffers;
        return complete;
    }
};

struct ClashConfig {
    std::wstring endpoint; // Empty = auto pipe discovery, or \\.\pipe\..., or http://host:port
    std::wstring secret;   // Optional Mihomo API Bearer secret
    friend bool operator==(const ClashConfig&, const ClashConfig&) = default;
};
struct CollectorOptions {
    ClashConfig clash;
    bool excludeLoopback{true}; // ETW: exclude 127.0.0.1 / ::1 loopback traffic
    friend bool operator==(const CollectorOptions&, const CollectorOptions&) = default;
};

struct ProxyTarget {
    std::wstring host;
    uint16_t port{};
    friend bool operator==(const ProxyTarget&, const ProxyTarget&) = default;
};

struct ProxyEndpointRule {
    uint16_t port{};
    uint8_t family{};       // AF_INET, AF_INET6, or 0 (matches IPv4 + IPv6 loopback)
    bool wildcardLocal{};   // true when proxy binds 0.0.0.0 / :: (match loopback or localMachineIps)
    unsigned char ip[16]{}; // 4 bytes for AF_INET, 16 bytes for AF_INET6
};

struct ProxyIpAddr {
    uint8_t family{};       // AF_INET or AF_INET6
    unsigned char ip[16]{}; // normalized (IPv4-mapped IPv6 converted to AF_INET)
    friend bool operator==(const ProxyIpAddr&, const ProxyIpAddr&) = default;
};

struct ProxyMatchRules {
    bool active{};
    std::vector<ProxyEndpointRule> endpoints;
    std::vector<ProxyIpAddr> localMachineIps;
    std::vector<ProxyIpAddr> tunIps;
    std::vector<uint32_t> excludedPids;

    bool isExcludedPid(uint32_t pid) const noexcept;
    bool matchesPacket(bool ipv6, const unsigned char* daddr, const unsigned char* saddr,
                       uint16_t dport, uint16_t sport) const noexcept;
};

struct ProxyEnvironmentSummary {
    bool hasSystemProxy{};
    bool hasProxyCore{};
    bool hasTun{};
    std::wstring label;
    ProxyMatchRules rules;
};

std::wstring appName(const std::wstring& path);
bool engine(const std::wstring& path);
bool isProxyCoreProcess(const std::wstring& path);
bool externalDestination(const std::string& ip, const std::string& host);
bool proxiedChain(const std::vector<std::string>& chains);

void cleanupOrphanEtwSessions();
std::optional<Snapshot> parseMihomoSnapshotJson(const std::string& body, std::wstring* errorOut = nullptr);
std::optional<std::string> extractHttpBody(const std::string& rawResponse, int* httpStatusOut = nullptr, std::wstring* errorOut = nullptr);
uint64_t parseGoTimestampFileTime(const std::string& text);
std::vector<ProxyTarget> parseWindowsProxyServerString(std::wstring_view raw);
std::optional<ProxyTarget> parseProxyTargetEndpoint(std::wstring_view raw);
bool isProxyPipeCandidateName(std::wstring_view pipeName);
bool isProxyTunAdapter(std::wstring_view friendlyName, std::wstring_view description);
ProxyEnvironmentSummary inspectLocalProxyEnvironment();

class Counter {
    struct Seen { Bytes bytes; std::wstring name; bool excludedEngine{}; };
    std::unordered_map<std::string, Seen> active_;
    bool started_{};
    Bytes prior_{};
    Bytes credit_{};
public:
    Tally update(const Snapshot&, const std::function<std::wstring(const Link&)>&, Bytes* external = nullptr);
};
class Collector {
    struct Impl;
    Impl* p_;
public:
    explicit Collector(bool global, CollectorOptions options = {});
    ~Collector();
    Collector(const Collector&) = delete;
    Collector& operator=(const Collector&) = delete;
    void updateOptions(const CollectorOptions& options);
    Tick poll();
    Tick takeTail(); // buffered ETW data on a source change
    Tick finish(uint64_t stopMs, bool stopSession);
    void reset();
};
