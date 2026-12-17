#include "core.hpp"
#include <algorithm>
#include <array>
#include <cwctype>
#include <limits>
#include <string_view>
#include <ws2tcpip.h>

namespace {
enum class Scope { unknown, local, external };

Scope ipv4Scope(const unsigned char* bytes) {
    const unsigned a = bytes[0], b = bytes[1], c = bytes[2];
    // Mihomo's default fake-IP range needs hostname evidence.
    if (a == 198 && (b == 18 || b == 19)) return Scope::unknown;
    if (a == 0 || a == 10 || a == 127 || a >= 224 ||
        (a == 100 && b >= 64 && b <= 127) || (a == 169 && b == 254) ||
        (a == 172 && b >= 16 && b <= 31) || (a == 192 && b == 168) ||
        (a == 192 && b == 0 && (c == 0 || c == 2)) ||
        (a == 198 && b == 51 && c == 100) || (a == 203 && b == 0 && c == 113)) return Scope::local;
    return Scope::external;
}

Scope ipScope(const std::string& value, bool& literal) {
    unsigned char bytes[16]{};
    literal = true;
    if (InetPtonA(AF_INET, value.c_str(), bytes) == 1) return ipv4Scope(bytes);
    if (InetPtonA(AF_INET6, value.c_str(), bytes) == 1) {
        // IPv4-mapped IPv6 (::ffff:0:0/96)
        if (std::all_of(bytes, bytes + 10, [](auto b) { return b == 0; }) && bytes[10] == 255 && bytes[11] == 255)
            return ipv4Scope(bytes + 12);
        // NAT64 Well-Known Prefix (64:ff9b::/96, RFC 6052) embeds destination IPv4 in bytes 12..15.
        if (bytes[0] == 0x00 && bytes[1] == 0x64 && bytes[2] == 0xff && bytes[3] == 0x9b) {
            if (std::all_of(bytes + 4, bytes + 12, [](auto b) { return b == 0; }))
                return ipv4Scope(bytes + 12);
            // NAT64 Local-Use Prefix (64:ff9b:1::/48, RFC 8215)
            if (bytes[4] == 0x00 && bytes[5] == 0x01)
                return Scope::local;
        }
        // Only Global Unicast (2000::/3) is externally routable.
        if ((bytes[0] & 0xe0) != 0x20)
            return Scope::local;
        if (bytes[0] == 0x20 && bytes[1] == 0x01) {
            // Documentation (2001:db8::/32, RFC 3849)
            if (bytes[2] == 0x0d && bytes[3] == 0xb8)
                return Scope::local;
            // Benchmarking (2001:2::/48, RFC 5180)
            if (bytes[2] == 0x00 && bytes[3] == 0x02 && bytes[4] == 0x00 && bytes[5] == 0x00)
                return Scope::local;
            // ORCHID (2001:10::/28, RFC 4843) & ORCHIDv2 (2001:20::/28, RFC 7343)
            if (bytes[2] == 0x00 && ((bytes[3] & 0xf0) == 0x10 || (bytes[3] & 0xf0) == 0x20))
                return Scope::local;
            // Teredo (2001::/32, RFC 4380): check server IPv4 (bytes 4..7) & unobfuscated client IPv4 (~bytes 12..15).
            if (bytes[2] == 0x00 && bytes[3] == 0x00) {
                const unsigned char client[4]{
                    static_cast<unsigned char>(bytes[12] ^ 0xff),
                    static_cast<unsigned char>(bytes[13] ^ 0xff),
                    static_cast<unsigned char>(bytes[14] ^ 0xff),
                    static_cast<unsigned char>(bytes[15] ^ 0xff),
                };
                const auto serverScope = ipv4Scope(bytes + 4);
                const auto clientScope = ipv4Scope(client);
                if (serverScope == Scope::local || clientScope == Scope::local) return Scope::local;
                if (serverScope == Scope::unknown || clientScope == Scope::unknown) return Scope::unknown;
                return Scope::external;
            }
        }
        return Scope::external;
    }
    literal = false;
    return Scope::unknown;
}

uint64_t reconcileResidual(uint64_t totalInc, uint64_t assignedInc, uint64_t& credit) {
    if (assignedInc >= totalInc) {
        const uint64_t excess = assignedInc - totalInc;
        credit = (credit <= (std::numeric_limits<uint64_t>::max)() - excess)
            ? credit + excess
            : (std::numeric_limits<uint64_t>::max)();
        return 0;
    }
    const uint64_t gap = totalInc - assignedInc;
    if (gap > credit) {
        const uint64_t residual = gap - credit;
        credit = 0;
        return residual;
    }
    credit -= gap;
    return 0;
}
}

bool externalDestination(const std::string& ip, const std::string& host) {
    bool ipLiteral{};
    const auto destination = ipScope(ip, ipLiteral);
    if (destination == Scope::local) return false;
    auto name = host;
    if (name.ends_with('.')) name.pop_back();
    if (name.starts_with('[') && name.ends_with(']')) name = name.substr(1, name.size() - 2);
    for (auto& c : name) if (c >= 'A' && c <= 'Z') c = char(c + ('a' - 'A'));
    bool hostLiteral{};
    const auto hostScope = ipScope(name, hostLiteral);
    if (hostLiteral) return hostScope == Scope::external && (!ipLiteral || destination == Scope::external);
    if (name == "localhost" || name == "localdomain" || name == "home.arpa" ||
        name.ends_with(".localhost") || name.ends_with(".local") || name.ends_with(".lan") ||
        name.ends_with(".home.arpa") || name.ends_with(".internal") || name.ends_with(".corp") ||
        name.ends_with(".localdomain") || name.ends_with(".intranet") || name.ends_with(".home"))
        return false;
    if (destination == Scope::external) return true;
    const auto dot = name.rfind('.');
    return dot != std::string::npos && dot > 0 && dot + 1 < name.size() &&
        name.front() != '.' && name.find("..") == std::string::npos &&
        std::all_of(name.begin(), name.end(), [](char c) {
            return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.';
        }) && std::any_of(name.begin() + dot + 1, name.end(), [](char c) { return c >= 'a' && c <= 'z'; });
}

bool proxiedChain(const std::vector<std::string>& chains) {
    if (chains.empty()) return false;
    // In Clash / Mihomo /connections, chains[0] is the actual terminal outbound adapter
    // (e.g. ["HK-01", "Auto", "PROXY"] vs ["DIRECT", "GlobalDirect"] or ["REJECT"]).
    auto norm = [](std::string_view sv) {
        size_t a = 0, b = sv.size();
        while (a < b && (sv[a] == ' ' || sv[a] == '\t' || sv[a] == '\r' || sv[a] == '\n')) ++a;
        while (b > a && (sv[b - 1] == ' ' || sv[b - 1] == '\t' || sv[b - 1] == '\r' || sv[b - 1] == '\n')) --b;
        std::string out;
        out.reserve(b - a);
        for (size_t i = a; i < b; ++i) {
            const char c = sv[i];
            out.push_back((c >= 'A' && c <= 'Z') ? char(c + ('a' - 'A')) : c);
        }
        return out;
    };
    const std::string terminal = norm(chains.front());
    if (terminal.empty()) return false;
    static constexpr std::array<std::string_view, 7> kNonProxyOutbounds{
        "direct",
        "reject",
        "reject-drop",
        "pass",
        "compatible",
        "dns",
        "dns-out",
    };
    return std::find(kNonProxyOutbounds.begin(), kNonProxyOutbounds.end(), std::string_view(terminal)) == kNonProxyOutbounds.end();
}

std::wstring appName(const std::wstring& path) {
    if (path == unknown) return L"未归属";
    auto at = path.find_last_of(L"/\\");
    return at == std::wstring::npos ? path : path.substr(at + 1);
}
namespace {
std::wstring normalizedExeStem(const std::wstring& path) {
    auto name = appName(path);
    std::transform(name.begin(), name.end(), name.begin(), [](wchar_t c) { return std::towlower(c); });
    if (name.ends_with(L".exe")) name.resize(name.size() - 4);
    return name;
}
}

bool isProxyCoreProcess(const std::wstring& path) {
    const auto name = normalizedExeStem(path);
    if (name.empty()) return false;
    static constexpr std::array<std::wstring_view, 31> kProxyCores{
        L"verge-mihomo",
        L"verge-mihomo-alpha",
        L"mihomo",
        L"mihomo-alpha",
        L"clash",
        L"clash-meta",
        L"clash-meta-alpha",
        L"clash-rs",
        L"clash-win64",
        L"clash-win32",
        L"flclashcore",
        L"sing-box",
        L"sing-box-core",
        L"xray",
        L"v2ray",
        L"hysteria",
        L"hysteria2",
        L"nekobox_core",
        L"nekoray_core",
        L"hiddifycli",
        L"hiddify-core",
        L"ss-local",
        L"sslocal",
        L"shadowsocks",
        L"shadowsocksr",
        L"trojan",
        L"trojan-go",
        L"naive",
        L"privoxy",
        L"gost",
        L"tuic-client",
    };
    return std::find(kProxyCores.begin(), kProxyCores.end(), std::wstring_view(name)) != kProxyCores.end();
}

bool engine(const std::wstring& path) {
    if (isProxyCoreProcess(path)) return true;
    const auto name = normalizedExeStem(path);
    if (name.empty()) return false;
    static constexpr std::array<std::wstring_view, 18> kProxyClientsAndHelpers{
        L"clash-verge-service",
        L"clash-verge",
        L"clash-verge-rev",
        L"mihomo-party",
        L"mihomo-party-service",
        L"clash-party",
        L"clash-nyanpasu",
        L"nyanpasu-service",
        L"clash-for-windows",
        L"flclash",
        L"flclashhelperservice",
        L"v2rayn",
        L"nekobox",
        L"nekoray",
        L"hiddify",
        L"juicity-client",
        L"dae",
        L"daed",
    };
    return std::find(kProxyClientsAndHelpers.begin(), kProxyClientsAndHelpers.end(), std::wstring_view(name)) != kProxyClientsAndHelpers.end();
}
Tally Counter::update(const Snapshot& s, const std::function<std::wstring(const Link&)>& resolve, Bytes* external) {
    if (external) *external = {};
    const bool baseline = !started_ || s.total.up < prior_.up || s.total.down < prior_.down;
    if (baseline) {
        active_.clear();
        credit_ = {};
    }
    std::unordered_map<std::string, Seen> next;
    next.reserve(s.links.size());
    Tally tally;
    Bytes assigned;
    Bytes extAssigned;
    Bytes extUnassigned;
    for (auto& link : s.links) {
        if (link.id.empty() || next.contains(link.id)) continue;
        auto old = active_.find(link.id);
        Seen previous = old == active_.end() ? Seen{} : old->second;
        auto path = previous.name;
        bool excludedEngine = previous.excludedEngine || (!link.process.empty() && engine(link.process));
        if (path.empty() && !excludedEngine) {
            path = !link.process.empty() ? link.process : resolve(link);
            if (engine(path)) {
                excludedEngine = true;
                path.clear();
            }
        }
        next.emplace(link.id, Seen{link.bytes, path, excludedEngine});
        if (baseline || excludedEngine) continue;
        const auto increment = delta(link.bytes, previous.bytes);
        if (!path.empty() && increment.total()) {
            tally[path] += increment;
            assigned += increment;
            if (external && link.external) extAssigned += increment;
        } else if (external && link.external && increment.total()) {
            extUnassigned += increment;
        }
    }
    if (!baseline) {
        const auto totalDelta = delta(s.total, prior_);
        const Bytes residual{
            reconcileResidual(totalDelta.up, assigned.up, credit_.up),
            reconcileResidual(totalDelta.down, assigned.down, credit_.down),
        };
        if (residual.total()) tally[unknown] = residual;
        if (external) {
            const Bytes tickTotal{assigned.up + residual.up, assigned.down + residual.down};
            external->up = std::min(tickTotal.up, extAssigned.up + std::min(extUnassigned.up, residual.up));
            external->down = std::min(tickTotal.down, extAssigned.down + std::min(extUnassigned.down, residual.down));
        }
    }
    prior_ = s.total;
    started_ = true;
    active_ = std::move(next);
    return tally;
}
