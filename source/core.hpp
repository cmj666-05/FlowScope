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
struct Snapshot { Bytes total; std::vector<Link> links; };
struct Tick { Tally bytes; std::wstring status; bool live{}; Bytes external; bool coverageComplete{true}; };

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

std::wstring appName(const std::wstring& path);
bool engine(const std::wstring& path);
bool externalDestination(const std::string& ip, const std::string& host);
bool proxiedChain(const std::vector<std::string>& chains);

void cleanupOrphanEtwSessions();
std::optional<Snapshot> parseMihomoSnapshotJson(const std::string& body, std::wstring* errorOut = nullptr);
std::optional<std::string> extractHttpBody(const std::string& rawResponse, int* httpStatusOut = nullptr, std::wstring* errorOut = nullptr);
uint64_t parseGoTimestampFileTime(const std::string& text);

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
    void reset();
};
