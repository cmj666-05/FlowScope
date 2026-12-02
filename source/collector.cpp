#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <iphlpapi.h>
#include <evntrace.h>
#include <evntcons.h>
#include <objbase.h>
#include <algorithm>
#include <array>
#include <atomic>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <cwctype>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <vector>
#include "common.hpp"
#include "core.hpp"
#include "vendor/json.hpp"

namespace {
constexpr size_t kMaxHttpResponseBytes = 8 * 1024 * 1024;
constexpr ULONGLONG kProxyTimeoutMs = 2200;
constexpr ULONGLONG kPidCacheTtlMs = 10000;
constexpr size_t kPidCacheMaxEntries = 2048;
constexpr uint64_t kClockSkewTolerance = 50000000ULL; // 5s in 100ns FILETIME units

struct Handle {
    HANDLE h{INVALID_HANDLE_VALUE};
    Handle() = default;
    explicit Handle(HANDLE handle) : h(handle) {}
    ~Handle() { if (h != INVALID_HANDLE_VALUE && h) CloseHandle(h); }
    Handle(const Handle&) = delete;
    Handle& operator=(const Handle&) = delete;
    operator HANDLE() const { return h; }
    explicit operator bool() const { return h != INVALID_HANDLE_VALUE && h != nullptr; }
};

struct SocketHandle {
    SOCKET s{INVALID_SOCKET};
    SocketHandle() = default;
    explicit SocketHandle(SOCKET sock) : s(sock) {}
    ~SocketHandle() { if (s != INVALID_SOCKET) closesocket(s); }
    SocketHandle(const SocketHandle&) = delete;
    SocketHandle& operator=(const SocketHandle&) = delete;
    SocketHandle(SocketHandle&& o) noexcept : s(o.s) { o.s = INVALID_SOCKET; }
    SocketHandle& operator=(SocketHandle&& o) noexcept {
        if (this != &o) {
            if (s != INVALID_SOCKET) closesocket(s);
            s = o.s;
            o.s = INVALID_SOCKET;
        }
        return *this;
    }
    explicit operator bool() const { return s != INVALID_SOCKET; }
};

struct WsaGuard {
    bool ok{};
    WsaGuard() {
        WSADATA data{};
        ok = (WSAStartup(MAKEWORD(2, 2), &data) == 0);
    }
    ~WsaGuard() { if (ok) WSACleanup(); }
    WsaGuard(const WsaGuard&) = delete;
    WsaGuard& operator=(const WsaGuard&) = delete;
};

struct AddrInfoGuard {
    addrinfo* list{};
    ~AddrInfoGuard() { if (list) freeaddrinfo(list); }
    AddrInfoGuard(const AddrInfoGuard&) = delete;
    AddrInfoGuard& operator=(const AddrInfoGuard&) = delete;
    AddrInfoGuard() = default;
};

template<class T>
struct Result {
    std::optional<T> value;
    std::wstring error;
    explicit operator bool() const { return value.has_value(); }
};

using Json = nlohmann::json;

const Json& field(const Json& j, const char* key) {
    static const Json blank;
    if (!j.is_object()) return blank;
    auto i = j.find(key);
    return i == j.end() ? blank : *i;
}

std::string jsonText(const Json& j, const char* key) {
    const auto& v = field(j, key);
    return v.is_string() ? v.get<std::string>() : std::string{};
}

uint64_t jsonNumber(const Json& j, const char* key) {
    const auto& v = field(j, key);
    if (v.is_number_unsigned()) return v.get<uint64_t>();
    if (v.is_number_integer()) {
        const auto n = v.get<int64_t>();
        return n >= 0 ? uint64_t(n) : 0;
    }
    if (v.is_string()) {
        const auto& s = v.get_ref<const std::string&>();
        uint64_t n{};
        auto parsed = std::from_chars(s.data(), s.data() + s.size(), n);
        if (parsed.ec == std::errc{} && parsed.ptr == s.data() + s.size()) return n;
    }
    return 0;
}

unsigned jsonPort(const Json& j, const char* key) {
    return unsigned(std::min<uint64_t>(jsonNumber(j, key), 65535));
}

bool isNonNegativeInteger(const Json& v) {
    return v.is_number_unsigned() || (v.is_number_integer() && v.get<int64_t>() >= 0);
}

std::string_view trimAsciiLws(std::string_view s) {
    while (!s.empty() && (s.front() == ' ' || s.front() == '\t')) s.remove_prefix(1);
    while (!s.empty() && (s.back() == ' ' || s.back() == '\t')) s.remove_suffix(1);
    return s;
}

std::optional<std::string> decodeChunkedBody(std::string_view encoded, std::wstring* errorOut) {
    std::string decoded;
    size_t pos = 0;
    for (;;) {
        const size_t crlf = encoded.find("\r\n", pos);
        if (crlf == std::string_view::npos) {
            if (errorOut) *errorOut = L"Mihomo 响应分块格式无效";
            return std::nullopt;
        }
        std::string_view sizeLine = encoded.substr(pos, crlf - pos);
        const size_t semi = sizeLine.find(';');
        if (semi != std::string_view::npos) sizeLine = sizeLine.substr(0, semi);
        while (!sizeLine.empty() && (sizeLine.back() == ' ' || sizeLine.back() == '\t')) sizeLine.remove_suffix(1);
        if (sizeLine.empty()) {
            if (errorOut) *errorOut = L"Mihomo 响应分块大小无效";
            return std::nullopt;
        }
        size_t chunkSize = 0;
        for (char c : sizeLine) {
            unsigned digit = 0;
            if (c >= '0' && c <= '9') digit = unsigned(c - '0');
            else if (c >= 'a' && c <= 'f') digit = unsigned(c - 'a' + 10);
            else if (c >= 'A' && c <= 'F') digit = unsigned(c - 'A' + 10);
            else {
                if (errorOut) *errorOut = L"Mihomo 响应分块大小无效";
                return std::nullopt;
            }
            if (chunkSize > (kMaxHttpResponseBytes - decoded.size()) / 16) {
                if (errorOut) *errorOut = L"连接快照超出采集限制";
                return std::nullopt;
            }
            chunkSize = chunkSize * 16 + digit;
        }
        pos = crlf + 2;
        if (chunkSize == 0) {
            for (;;) {
                const size_t trailerEnd = encoded.find("\r\n", pos);
                if (trailerEnd == std::string_view::npos) {
                    if (errorOut) *errorOut = L"Mihomo 响应分块未正常结束";
                    return std::nullopt;
                }
                if (trailerEnd == pos) return decoded;
                pos = trailerEnd + 2;
            }
        }
        if (chunkSize > kMaxHttpResponseBytes - decoded.size()) {
            if (errorOut) *errorOut = L"连接快照超出采集限制";
            return std::nullopt;
        }
        if (encoded.size() - pos < chunkSize + 2 ||
            encoded[pos + chunkSize] != '\r' || encoded[pos + chunkSize + 1] != '\n') {
            if (errorOut) *errorOut = L"Mihomo 响应分块数据不完整";
            return std::nullopt;
        }
        decoded.append(encoded.data() + pos, chunkSize);
        pos += chunkSize + 2;
    }
}

bool parseFixedDigits(std::string_view s, size_t pos, size_t count, unsigned& out) noexcept {
    if (pos + count > s.size()) return false;
    unsigned v = 0;
    for (size_t i = 0; i < count; ++i) {
        const char c = s[pos + i];
        if (c < '0' || c > '9') return false;
        v = v * 10 + unsigned(c - '0');
    }
    out = v;
    return true;
}

std::string sanitizeHeaderValue(const std::wstring& value) {
    std::string utf8 = fsutil::wideToUtf8(value);
    utf8.erase(std::remove_if(utf8.begin(), utf8.end(), [](unsigned char c) {
        return c == '\r' || c == '\n' || c == '\0';
    }), utf8.end());
    return utf8;
}

std::string buildConnectionsRequest(const std::string& path, const std::string& hostHeader, const std::wstring& secret) {
    std::string req = "GET " + path + " HTTP/1.1\r\nHost: " + hostHeader + "\r\nConnection: close\r\n";
    const auto token = sanitizeHeaderValue(secret);
    if (!token.empty()) {
        req += "Authorization: Bearer " + token + "\r\n";
    }
    req += "\r\n";
    return req;
}

struct HttpEndpoint {
    std::string host;
    std::string port;
    std::string hostHeader;
    std::string path;
};

std::optional<HttpEndpoint> parseHttpEndpoint(std::wstring_view raw) {
    if (raw.size() <= 7 || fsutil::asciiLower(raw.substr(0, 7)) != L"http://") return std::nullopt;
    const std::wstring_view rest = raw.substr(7);
    for (wchar_t c : rest) {
        if (c <= 0x20 || c == 0x7F) return std::nullopt;
    }
    const size_t sep = rest.find_first_of(L"/?#");
    const std::wstring_view authority = sep == std::wstring_view::npos ? rest : rest.substr(0, sep);
    if (authority.empty() || authority.find(L'@') != std::wstring_view::npos) return std::nullopt;

    std::wstring_view pathPart;
    if (sep != std::wstring_view::npos && rest[sep] == L'/') {
        const size_t qf = rest.find_first_of(L"?#", sep);
        pathPart = qf == std::wstring_view::npos ? rest.substr(sep) : rest.substr(sep, qf - sep);
    }

    std::wstring_view hostWide;
    std::wstring_view portWide;
    bool bracketed = false;
    if (authority.front() == L'[') {
        const size_t close = authority.find(L']');
        if (close == std::wstring_view::npos || close <= 1) return std::nullopt;
        hostWide = authority.substr(1, close - 1);
        bracketed = true;
        const std::wstring_view tail = authority.substr(close + 1);
        if (!tail.empty()) {
            if (tail.front() != L':' || tail.size() == 1) return std::nullopt;
            portWide = tail.substr(1);
        }
    } else {
        const size_t colon = authority.find(L':');
        if (colon != std::wstring_view::npos) {
            if (authority.find(L':', colon + 1) != std::wstring_view::npos) return std::nullopt;
            hostWide = authority.substr(0, colon);
            portWide = authority.substr(colon + 1);
            if (portWide.empty()) return std::nullopt;
        } else {
            hostWide = authority;
        }
    }
    if (hostWide.empty()) return std::nullopt;

    unsigned portNum = 80;
    if (!portWide.empty()) {
        if (portWide.size() > 5) return std::nullopt;
        portNum = 0;
        for (wchar_t c : portWide) {
            if (c < L'0' || c > L'9') return std::nullopt;
            portNum = portNum * 10 + unsigned(c - L'0');
        }
        if (portNum == 0 || portNum > 65535) return std::nullopt;
    }

    const std::string hostUtf8 = fsutil::wideToUtf8(hostWide);
    if (hostUtf8.empty()) return std::nullopt;
    const std::string portStr = std::to_string(portNum);
    std::string hostHeader = bracketed ? ("[" + hostUtf8 + "]") : hostUtf8;
    if (portNum != 80) hostHeader += ":" + portStr;

    std::string reqPath = fsutil::wideToUtf8(pathPart);
    if (reqPath.empty() || reqPath == "/") {
        reqPath = "/connections";
    } else if (!reqPath.ends_with("/connections")) {
        if (reqPath.back() == '/') reqPath += "connections";
        else reqPath += "/connections";
    }
    return HttpEndpoint{hostUtf8, portStr, std::move(hostHeader), std::move(reqPath)};
}

std::wstring scanPipePattern(const wchar_t* pattern, std::wstring_view preferredPrefix) {
    WIN32_FIND_DATAW info{};
    HANDLE find = FindFirstFileW(pattern, &info);
    if (find == INVALID_HANDLE_VALUE) return {};
    std::wstring best;
    std::wstring bestLower;
    const std::wstring prefLower = fsutil::asciiLower(preferredPrefix);
    do {
        std::wstring name = info.cFileName;
        std::wstring lower = fsutil::asciiLower(name);
        if (best.empty() ||
            (!prefLower.empty() && lower.starts_with(prefLower) && !bestLower.starts_with(prefLower))) {
            best = std::move(name);
            bestLower = std::move(lower);
        }
    } while (FindNextFileW(find, &info));
    FindClose(find);
    return best.empty() ? std::wstring{} : (L"\\\\.\\pipe\\" + best);
}

std::wstring discoverPipe() {
    if (auto p = scanPipePattern(L"\\\\.\\pipe\\verge-mihomo-*", L"verge-mihomo-production-"); !p.empty()) return p;
    if (auto p = scanPipePattern(L"\\\\.\\pipe\\mihomo-*", {}); !p.empty()) return p;
    return scanPipePattern(L"\\\\.\\pipe\\clash-*", {});
}

Result<std::string> readFromPipe(const std::wstring& path, const std::wstring& secret, bool* openFailedOut = nullptr) {
    if (openFailedOut) *openFailedOut = false;
    Handle pipe{CreateFileW(path.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING,
        FILE_FLAG_OVERLAPPED | SECURITY_SQOS_PRESENT | SECURITY_IDENTIFICATION, nullptr)};
    if (!pipe) {
        if (openFailedOut) *openFailedOut = true;
        return {std::nullopt, L"Clash Verge 本机接口暂不可用"};
    }
    Handle event{CreateEventW(nullptr, TRUE, FALSE, nullptr)};
    if (!event) return {std::nullopt, L"无法创建采集事件"};

    const ULONGLONG deadline = GetTickCount64() + kProxyTimeoutMs;
    auto io = [&](bool read, char* p, DWORD len, DWORD& size, std::wstring& err) -> int {
        // Returns: 1 = ok, 0 = EOF (read), -1 = error
        OVERLAPPED op{};
        op.hEvent = event;
        ResetEvent(event);
        if (read ? ReadFile(pipe, p, len, &size, &op) : WriteFile(pipe, p, len, &size, &op)) return 1;
        DWORD error = GetLastError();
        if (error == ERROR_IO_PENDING) {
            const ULONGLONG now = GetTickCount64();
            const DWORD waitMs = now < deadline ? DWORD(deadline - now) : 0;
            if (WaitForSingleObject(event, waitMs) != WAIT_OBJECT_0) {
                CancelIoEx(pipe, &op);
                GetOverlappedResult(pipe, &op, &size, TRUE);
                err = L"Clash Verge 本机接口响应超时";
                return -1;
            }
            if (GetOverlappedResult(pipe, &op, &size, FALSE)) return 1;
            error = GetLastError();
        }
        if (read && (error == ERROR_BROKEN_PIPE || error == ERROR_NO_DATA)) return 0;
        err = read ? L"读取 Clash Verge 本机接口失败" : L"无法发送本机采集请求";
        return -1;
    };

    std::string request = buildConnectionsRequest("/connections", "localhost", secret);
    size_t sent = 0;
    while (sent < request.size()) {
        DWORD chunk = 0;
        std::wstring err;
        const DWORD toWrite = DWORD(std::min<size_t>(request.size() - sent, 65536));
        if (io(false, request.data() + sent, toWrite, chunk, err) <= 0 || chunk == 0) {
            return {std::nullopt, err.empty() ? L"无法发送本机采集请求" : err};
        }
        sent += chunk;
    }

    std::string data;
    char block[16384];
    for (;;) {
        DWORD size = 0;
        std::wstring err;
        const int rc = io(true, block, DWORD(sizeof(block)), size, err);
        if (rc < 0) return {std::nullopt, err};
        if (rc == 0 || size == 0) break;
        if (data.size() + size > kMaxHttpResponseBytes) {
            return {std::nullopt, L"连接快照超出采集限制"};
        }
        data.append(block, size);
    }
    return {std::move(data), {}};
}

Result<std::string> readFromTcp(const HttpEndpoint& ep, const std::wstring& secret) {
    WsaGuard wsa;
    if (!wsa.ok) return {std::nullopt, L"无法初始化网络组件"};

    addrinfo hints{};
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_protocol = IPPROTO_TCP;
    AddrInfoGuard resolved;
    if (getaddrinfo(ep.host.c_str(), ep.port.c_str(), &hints, &resolved.list) != 0 || !resolved.list) {
        return {std::nullopt, L"无法解析 Clash API 地址"};
    }

    const ULONGLONG deadline = GetTickCount64() + kProxyTimeoutMs;
    auto remainingMs = [deadline]() -> ULONGLONG {
        const ULONGLONG now = GetTickCount64();
        return now < deadline ? (deadline - now) : 0;
    };

    SocketHandle sock;
    for (addrinfo* ai = resolved.list; ai != nullptr; ai = ai->ai_next) {
        const ULONGLONG rem = remainingMs();
        if (rem == 0) break;
        SocketHandle candidate(socket(ai->ai_family, ai->ai_socktype, ai->ai_protocol));
        if (!candidate) continue;
        u_long nonBlocking = 1;
        if (ioctlsocket(candidate.s, FIONBIO, &nonBlocking) != 0) continue;

        const int rc = connect(candidate.s, ai->ai_addr, int(ai->ai_addrlen));
        if (rc == 0) {
            sock = std::move(candidate);
            break;
        }
        if (WSAGetLastError() == WSAEWOULDBLOCK) {
            fd_set writeSet{}, exceptSet{};
            FD_ZERO(&writeSet);
            FD_ZERO(&exceptSet);
            FD_SET(candidate.s, &writeSet);
            FD_SET(candidate.s, &exceptSet);
            const ULONGLONG waitMs = ai->ai_next ? std::min<ULONGLONG>(rem, 1000) : rem;
            timeval tv{long(waitMs / 1000), long((waitMs % 1000) * 1000)};
            const int sel = select(0, nullptr, &writeSet, &exceptSet, &tv);
            if (sel > 0 && FD_ISSET(candidate.s, &writeSet) && !FD_ISSET(candidate.s, &exceptSet)) {
                int soErr = 0;
                int soErrLen = sizeof(soErr);
                if (getsockopt(candidate.s, SOL_SOCKET, SO_ERROR, reinterpret_cast<char*>(&soErr), &soErrLen) == 0 && soErr == 0) {
                    sock = std::move(candidate);
                    break;
                }
            }
        }
    }
    if (!sock) return {std::nullopt, L"无法连接到 Clash API 接口"};

    const std::string request = buildConnectionsRequest(ep.path, ep.hostHeader, secret);
    size_t sent = 0;
    while (sent < request.size()) {
        const ULONGLONG rem = remainingMs();
        if (rem == 0) return {std::nullopt, L"Clash API 请求超时"};
        fd_set writeSet{};
        FD_ZERO(&writeSet);
        FD_SET(sock.s, &writeSet);
        timeval tv{long(rem / 1000), long((rem % 1000) * 1000)};
        const int sel = select(0, nullptr, &writeSet, nullptr, &tv);
        if (sel == 0) return {std::nullopt, L"Clash API 请求超时"};
        if (sel < 0) return {std::nullopt, L"无法发送 Clash API 采集请求"};
        const int n = send(sock.s, request.data() + sent, int(std::min<size_t>(request.size() - sent, 65536)), 0);
        if (n > 0) {
            sent += size_t(n);
        } else if (n == SOCKET_ERROR && WSAGetLastError() == WSAEWOULDBLOCK) {
            continue;
        } else {
            return {std::nullopt, L"无法发送 Clash API 采集请求"};
        }
    }

    std::string data;
    char block[16384];
    for (;;) {
        const ULONGLONG rem = remainingMs();
        if (rem == 0) return {std::nullopt, L"Clash API 响应超时"};
        fd_set readSet{};
        FD_ZERO(&readSet);
        FD_SET(sock.s, &readSet);
        timeval tv{long(rem / 1000), long((rem % 1000) * 1000)};
        const int sel = select(0, &readSet, nullptr, nullptr, &tv);
        if (sel == 0) return {std::nullopt, L"Clash API 响应超时"};
        if (sel < 0) return {std::nullopt, L"读取 Clash API 响应失败"};
        const int n = recv(sock.s, block, int(sizeof(block)), 0);
        if (n > 0) {
            if (data.size() + size_t(n) > kMaxHttpResponseBytes) {
                return {std::nullopt, L"连接快照超出采集限制"};
            }
            data.append(block, size_t(n));
        } else if (n == 0) {
            break;
        } else if (WSAGetLastError() == WSAEWOULDBLOCK) {
            continue;
        } else {
            return {std::nullopt, L"读取 Clash API 响应失败"};
        }
    }
    return {std::move(data), {}};
}

Result<Snapshot> readProxy(const ClashConfig& config, std::wstring& cachedPipe, bool& usedHttpOut) {
    usedHttpOut = false;
    const std::wstring_view endpoint = fsutil::trimWide(config.endpoint);
    Result<std::string> raw;

    if (endpoint.empty()) {
        if (cachedPipe.empty()) cachedPipe = discoverPipe();
        if (cachedPipe.empty()) return {std::nullopt, L"未找到 Clash Verge / Mihomo 本机接口"};
        bool openFailed = false;
        raw = readFromPipe(cachedPipe, config.secret, &openFailed);
        if (!raw && openFailed) {
            std::wstring fresh = discoverPipe();
            if (!fresh.empty() && fresh != cachedPipe) {
                cachedPipe = std::move(fresh);
                raw = readFromPipe(cachedPipe, config.secret);
            }
        }
    } else {
        const std::wstring lower = fsutil::asciiLower(endpoint);
        if (lower.starts_with(L"\\\\.\\pipe\\")) {
            raw = readFromPipe(std::wstring(endpoint), config.secret);
        } else if (lower.starts_with(L"http://")) {
            usedHttpOut = true;
            auto parsed = parseHttpEndpoint(endpoint);
            if (!parsed) return {std::nullopt, L"无效的 Clash API HTTP 地址"};
            raw = readFromTcp(*parsed, config.secret);
        } else if (lower.starts_with(L"https://")) {
            return {std::nullopt, L"Mihomo 本机接口暂不支持 HTTPS 端点，请使用 http:// 或命名管道"};
        } else {
            return {std::nullopt, L"无效的 Clash API 端点格式（仅支持命名管道或 http://host:port）"};
        }
    }

    if (!raw) return {std::nullopt, std::move(raw.error)};

    std::wstring err;
    int status = 0;
    auto body = ::extractHttpBody(*raw.value, &status, &err);
    if (!body) return {std::nullopt, err.empty() ? L"Mihomo 本机接口返回异常" : std::move(err)};

    auto snapshot = ::parseMihomoSnapshotJson(*body, &err);
    if (!snapshot) return {std::nullopt, err.empty() ? L"Mihomo 返回的流量计数无效" : std::move(err)};
    return {std::move(snapshot), {}};
}

struct IP {
    unsigned family{};
    unsigned char b[16]{};
    friend bool operator==(const IP&, const IP&) = default;
    bool local() const {
        return family == AF_INET
            ? b[0] == 127
            : family == AF_INET6 && std::all_of(b, b + 15, [](auto c) { return c == 0; }) && b[15] == 1;
    }
    bool any() const { return std::all_of(b, b + 16, [](auto c) { return c == 0; }); }
};

IP address(unsigned family, const void* bytes) {
    IP ip{family, {}};
    memcpy(ip.b, bytes, family == AF_INET ? 4 : 16);
    static const unsigned char map[12]{0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 255, 255};
    if (family == AF_INET6 && memcmp(ip.b, map, 12) == 0) return address(AF_INET, ip.b + 12);
    return ip;
}

IP address(const std::string& s) {
    IN_ADDR in4{};
    IN6_ADDR in6{};
    if (InetPtonA(AF_INET, s.c_str(), &in4) == 1) return address(AF_INET, &in4);
    if (InetPtonA(AF_INET6, s.c_str(), &in6) == 1) return address(AF_INET6, &in6);
    return {};
}

struct Entry {
    IP local, remote;
    unsigned localPort{}, remotePort{};
    DWORD pid{};
    bool tcp{};
};

struct Identity {
    std::wstring path;
    uint64_t creation{};
};

struct CachedIdentity {
    Identity id;
    ULONGLONG cachedAt{};
};

uint64_t timestamp(FILETIME t) {
    return (uint64_t(t.dwHighDateTime) << 32) | t.dwLowDateTime;
}

Identity process(DWORD pid) {
    if (pid == 4) return {L"System", 1};
    Handle h{OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid)};
    if (!h) return {};
    std::wstring path(1024, L'\0');
    DWORD length = DWORD(path.size());
    while (!QueryFullProcessImageNameW(h, 0, path.data(), &length)) {
        if (GetLastError() != ERROR_INSUFFICIENT_BUFFER || path.size() >= 32768) return {};
        path.resize(path.size() * 2);
        length = DWORD(path.size());
    }
    path.resize(length);
    FILETIME t{}, died{}, kernel{}, user{};
    if (!GetProcessTimes(h, &t, &died, &kernel, &user)) return {};
    return {std::move(path), timestamp(t)};
}

struct Owners {
    std::unordered_multimap<unsigned, Entry> rows;
    std::unordered_map<DWORD, CachedIdentity>& pidCache;
    bool tcp4Loaded{};
    bool tcp6Loaded{};
    bool udp4Loaded{};
    bool udp6Loaded{};

    explicit Owners(std::unordered_map<DWORD, CachedIdentity>& cache) : pidCache(cache) {}

    template<class Row, class Query, class Convert>
    void read(Query query, Convert convert) {
        DWORD size = 0;
        if (query(nullptr, &size) != ERROR_INSUFFICIENT_BUFFER) return;
        for (int i = 0; i < 3 && size >= 4 && size <= 16 * 1024 * 1024; ++i) {
            std::vector<std::byte> buffer(size);
            const auto status = query(buffer.data(), &size);
            if (status == ERROR_INSUFFICIENT_BUFFER) continue;
            if (status != NO_ERROR) return;
            DWORD count{};
            memcpy(&count, buffer.data(), sizeof(count));
            count = DWORD(std::min<size_t>(count, (buffer.size() - 4) / sizeof(Row)));
            for (DWORD j = 0; j < count; ++j) {
                Row r{};
                memcpy(&r, buffer.data() + 4 + size_t(j) * sizeof(Row), sizeof(Row));
                auto e = convert(r);
                if (e.pid && e.localPort) rows.emplace(e.localPort, e);
            }
            return;
        }
    }

    static bool tcpStateActive(DWORD state) noexcept {
        return state >= MIB_TCP_STATE_SYN_SENT && state < MIB_TCP_STATE_TIME_WAIT;
    }
    static unsigned htonsPort(DWORD n) noexcept {
        return unsigned(ntohs(USHORT(n)));
    }

    void ensureTcp4() {
        if (tcp4Loaded) return;
        tcp4Loaded = true;
        read<MIB_TCPROW_OWNER_PID>(
            [](void* p, DWORD* s) { return GetExtendedTcpTable(p, s, FALSE, AF_INET, TCP_TABLE_OWNER_PID_ALL, 0); },
            [](const MIB_TCPROW_OWNER_PID& r) {
                return Entry{address(AF_INET, &r.dwLocalAddr), address(AF_INET, &r.dwRemoteAddr),
                    htonsPort(r.dwLocalPort), htonsPort(r.dwRemotePort),
                    tcpStateActive(r.dwState) ? r.dwOwningPid : 0, true};
            });
    }

    void ensureTcp6() {
        if (tcp6Loaded) return;
        tcp6Loaded = true;
        read<MIB_TCP6ROW_OWNER_PID>(
            [](void* p, DWORD* s) { return GetExtendedTcpTable(p, s, FALSE, AF_INET6, TCP_TABLE_OWNER_PID_ALL, 0); },
            [](const MIB_TCP6ROW_OWNER_PID& r) {
                return Entry{address(AF_INET6, r.ucLocalAddr), address(AF_INET6, r.ucRemoteAddr),
                    htonsPort(r.dwLocalPort), htonsPort(r.dwRemotePort),
                    tcpStateActive(r.dwState) ? r.dwOwningPid : 0, true};
            });
    }

    void ensureUdp4() {
        if (udp4Loaded) return;
        udp4Loaded = true;
        read<MIB_UDPROW_OWNER_PID>(
            [](void* p, DWORD* s) { return GetExtendedUdpTable(p, s, FALSE, AF_INET, UDP_TABLE_OWNER_PID, 0); },
            [](const MIB_UDPROW_OWNER_PID& r) {
                return Entry{address(AF_INET, &r.dwLocalAddr), {}, htonsPort(r.dwLocalPort), 0, r.dwOwningPid, false};
            });
    }

    void ensureUdp6() {
        if (udp6Loaded) return;
        udp6Loaded = true;
        read<MIB_UDP6ROW_OWNER_PID>(
            [](void* p, DWORD* s) { return GetExtendedUdpTable(p, s, FALSE, AF_INET6, UDP_TABLE_OWNER_PID, 0); },
            [](const MIB_UDP6ROW_OWNER_PID& r) {
                return Entry{address(AF_INET6, r.ucLocalAddr), {}, htonsPort(r.dwLocalPort), 0, r.dwOwningPid, false};
            });
    }

    std::wstring resolve(const Link& link) {
        const auto source = address(link.source);
        const auto inbound = address(link.inbound);
        const auto target = address(link.destination);
        const bool tcp = link.protocol == "tcp";
        const bool tun = link.type == "Tun" || link.type == "TUN" || link.type == "tun";
        const bool proxy = tcp && source.local() && link.inboundPort &&
            (link.type == "HTTP" || link.type == "HTTPS" || link.type == "SOCKS4" || link.type == "SOCKS5" || link.type == "MIXED");
        if ((!proxy && !tun) || !source.family || !link.sourcePort || (!tcp && link.protocol != "udp")) return {};

        if (tcp) {
            if (source.family == AF_INET) ensureTcp4();
            else if (source.family == AF_INET6) ensureTcp6();
        } else {
            if (source.family == AF_INET) ensureUdp4();
            else if (source.family == AF_INET6) ensureUdp6();
        }

        DWORD pid = 0;
        for (auto [first, last] = rows.equal_range(link.sourcePort); first != last; ++first) {
            const auto& r = first->second;
            if (r.tcp != tcp || (!(r.local == source) && !(tun && !tcp && r.local.family == source.family && r.local.any()))) continue;
            if (proxy && (!r.remote.local() || r.remotePort != link.inboundPort || (inbound.family && !inbound.any() && !(r.remote == inbound)))) continue;
            if (tun && tcp && ((link.destinationPort && r.remotePort != link.destinationPort) || (target.family && !target.any() && !(r.remote == target)))) continue;
            if (pid && pid != r.pid) return {};
            pid = r.pid;
        }
        if (!pid) return {};

        const ULONGLONG now = GetTickCount64();
        if (pidCache.size() > kPidCacheMaxEntries) {
            for (auto it = pidCache.begin(); it != pidCache.end(); ) {
                if (now - it->second.cachedAt > kPidCacheTtlMs) it = pidCache.erase(it);
                else ++it;
            }
            if (pidCache.size() > kPidCacheMaxEntries) pidCache.clear();
        }
        auto it = pidCache.find(pid);
        if (it == pidCache.end() || now - it->second.cachedAt > kPidCacheTtlMs) {
            it = pidCache.insert_or_assign(pid, CachedIdentity{process(pid), now}).first;
        }
        const auto& id = it->second.id;
        const uint64_t start = ::parseGoTimestampFileTime(link.start);
        const uint64_t maxCreation = start <= (std::numeric_limits<uint64_t>::max)() - kClockSkewTolerance
            ? start + kClockSkewTolerance
            : (std::numeric_limits<uint64_t>::max)();
        return start && id.creation && id.creation <= maxCreation ? id.path : std::wstring{};
    }
};

constexpr GUID tcpGuid{0x9a280ac0, 0xc8e0, 0x11d1, {0x84,0xe2,0x00,0xc0,0x4f,0xb9,0x98,0xa2}};
constexpr GUID udpGuid{0xbf3a50c5, 0xa9c9, 0x4988, {0xa0,0x05,0x2d,0xf0,0xb7,0xc8,0x0f,0x80}};
constexpr GUID processGuid{0x3d6fa8d0, 0xfe05, 0x11d0, {0x9d,0xda,0x00,0xc0,0x4f,0xd7,0xba,0x7c}};
constexpr uint32_t kEtwFlushEventThreshold = 512;
constexpr ULONGLONG kEtwFlushIntervalMs = 200;

struct EtwProperties {
    EVENT_TRACE_PROPERTIES data{};
    wchar_t name[256]{};
};

bool isIpv4LoopbackBytes(const unsigned char* b) noexcept {
    return b[0] == 127;
}

bool isIpv6LoopbackBytes(const unsigned char* b) noexcept {
    for (int i = 0; i < 10; ++i) {
        if (b[i] != 0) return false;
    }
    if (b[10] == 0 && b[11] == 0 && b[12] == 0 && b[13] == 0 && b[14] == 0 && b[15] == 1) return true;
    return b[10] == 0xFF && b[11] == 0xFF && b[12] == 127;
}

struct Etw {
    std::wstring name = L"FlowScope-" + std::to_wstring(GetCurrentProcessId());
    TRACEHANDLE session{};
    TRACEHANDLE trace{INVALID_PROCESSTRACE_HANDLE};
    std::thread consumer;
    std::atomic<ULONG> stopped{0};
    // Cumulative totals affect the coverage of the interval in which they change.
    EtwLossCounts previousLoss;

    bool queryLoss(ULONG& events, ULONG& buffers) const {
        EtwProperties properties{};
        properties.data.Wnode.BufferSize = sizeof(properties);
        properties.data.LoggerNameOffset = offsetof(EtwProperties, name);
        if (ControlTraceW(session, name.c_str(), &properties.data, EVENT_TRACE_CONTROL_QUERY) != ERROR_SUCCESS) return false;
        events = properties.data.EventsLost;
        buffers = properties.data.RealTimeBuffersLost;
        return true;
    }
    std::atomic<bool> excludeLoopback{true};

    struct Cached {
        std::wstring path;
        ULONGLONG at{};
    };
    // Consumer-thread-only state (no mutex required on per-packet hot path).
    std::unordered_map<DWORD, Cached> cache;
    std::unordered_map<DWORD, Bytes> localBytes;
    uint32_t localEvents{};
    ULONGLONG lastFlush{};

    std::mutex lock;
    Tally bytes;

    explicit Etw(bool excludeLoopbackInitial)
        : excludeLoopback(excludeLoopbackInitial), lastFlush(GetTickCount64()) {}

    void flushLocal(ULONGLONG now) {
        if (localBytes.empty()) {
            localEvents = 0;
            lastFlush = now;
            return;
        }
        if (cache.size() >= 8192) cache.clear();
        for (const auto& [pid, b] : localBytes) {
            (void)b;
            auto& item = cache[pid];
            if (!item.at || now - item.at > kPidCacheTtlMs) {
                item.path = process(pid).path;
                item.at = now ? now : 1;
                if (item.path.empty()) item.path = unknown;
            }
        }
        {
            std::lock_guard guard(lock);
            for (const auto& [pid, b] : localBytes) {
                const auto it = cache.find(pid);
                if (it != cache.end()) {
                    bytes[it->second.path] += b;
                }
            }
        }
        localBytes.clear();
        localEvents = 0;
        lastFlush = now;
    }

    static ULONG WINAPI buffer(EVENT_TRACE_LOGFILEW* file) {
        auto* self = static_cast<Etw*>(file->Context);
        try { self->flushLocal(GetTickCount64()); } catch (...) {}
        return TRUE;
    }

    static void WINAPI event(EVENT_RECORD* event) {
        auto* self = static_cast<Etw*>(event->UserContext);
        const auto& header = event->EventHeader;
        const auto code = header.EventDescriptor.Opcode;
        const auto* raw = static_cast<const char*>(event->UserData);
        const bool tcp = IsEqualGUID(header.ProviderId, tcpGuid);
        const bool udp = !tcp && IsEqualGUID(header.ProviderId, udpGuid);
        if (!tcp && !udp) {
            if (IsEqualGUID(header.ProviderId, processGuid) && (code == 1 || code == 2) && header.EventDescriptor.Version >= 1) {
                const unsigned at = (header.Flags & EVENT_HEADER_FLAG_32_BIT_HEADER) ? 4u : 8u;
                if (event->UserDataLength >= at + 4) {
                    DWORD pid{};
                    memcpy(&pid, raw + at, 4);
                    try {
                        if (self->localBytes.contains(pid)) self->flushLocal(GetTickCount64());
                        self->cache.erase(pid);
                    } catch (...) {}
                }
            }
            return;
        }
        if (header.EventDescriptor.Version < 1 || event->UserDataLength < 8 ||
            (code != 10 && code != 11 && code != 26 && code != 27)) return;

        if (self->excludeLoopback.load(std::memory_order_relaxed)) {
            const auto* u = reinterpret_cast<const unsigned char*>(raw);
            if ((code == 10 || code == 11) && event->UserDataLength >= 16) {
                if (isIpv4LoopbackBytes(u + 8) && isIpv4LoopbackBytes(u + 12)) return;
            } else if ((code == 26 || code == 27) && event->UserDataLength >= 40) {
                if (isIpv6LoopbackBytes(u + 8) && isIpv6LoopbackBytes(u + 24)) return;
            }
        }

        DWORD pid{}, size{};
        memcpy(&pid, raw, 4);
        memcpy(&size, raw + 4, 4);
        if (!size) return;

        try {
            auto& acc = self->localBytes[pid];
            if (code == 10 || code == 26) acc.up += size;
            else acc.down += size;
            ++self->localEvents;
            const ULONGLONG now = GetTickCount64();
            if (self->localEvents >= kEtwFlushEventThreshold || (now - self->lastFlush >= kEtwFlushIntervalMs)) {
                self->flushLocal(now);
            }
        } catch (...) {}
    }

    static bool fillStartProperties(EtwProperties& props, std::wstring& errorOut) {
        props = {};
        auto& p = props.data;
        p.Wnode.BufferSize = sizeof(EtwProperties);
        p.Wnode.Flags = WNODE_FLAG_TRACED_GUID;
        if (FAILED(CoCreateGuid(&p.Wnode.Guid))) {
            errorOut = L"无法生成 Windows ETW 会话标识";
            return false;
        }
        p.Wnode.ClientContext = 1;
        p.BufferSize = 64;
        p.MinimumBuffers = 8;
        p.MaximumBuffers = 64;
        p.LogFileMode = EVENT_TRACE_REAL_TIME_MODE | EVENT_TRACE_SYSTEM_LOGGER_MODE;
        p.FlushTimer = 1;
        p.EnableFlags = EVENT_TRACE_FLAG_NETWORK_TCPIP | EVENT_TRACE_FLAG_PROCESS;
        p.LoggerNameOffset = offsetof(EtwProperties, name);
        return true;
    }

    bool init(std::wstring& errorOut) {
        ::cleanupOrphanEtwSessions();

        EtwProperties props{};
        if (!fillStartProperties(props, errorOut)) return false;

        ULONG code = StartTraceW(&session, name.c_str(), &props.data);
        if (code == ERROR_ALREADY_EXISTS) {
            EtwProperties stopProps{};
            stopProps.data.Wnode.BufferSize = sizeof(EtwProperties);
            stopProps.data.LoggerNameOffset = offsetof(EtwProperties, name);
            ControlTraceW(0, name.c_str(), &stopProps.data, EVENT_TRACE_CONTROL_STOP);
            if (!fillStartProperties(props, errorOut)) return false;
            code = StartTraceW(&session, name.c_str(), &props.data);
        }
        if (code != ERROR_SUCCESS) {
            errorOut = (code == ERROR_ACCESS_DENIED)
                ? L"Windows 全机采集需要以管理员身份运行"
                : L"Windows ETW 启动失败（StartTraceW：" + std::to_wstring(code) + L"）";
            return false;
        }

        EVENT_TRACE_LOGFILEW log{};
        log.LoggerName = name.data();
        log.ProcessTraceMode = PROCESS_TRACE_MODE_REAL_TIME | PROCESS_TRACE_MODE_EVENT_RECORD;
        log.Context = this;
        log.EventRecordCallback = event;
        log.BufferCallback = buffer;
        trace = OpenTraceW(&log);
        if (trace == INVALID_PROCESSTRACE_HANDLE) {
            const auto error = GetLastError();
            close();
            errorOut = L"Windows ETW 读取失败（OpenTraceW：" + std::to_wstring(error) + L"）";
            return false;
        }

        const TRACEHANDLE consumerTrace = trace;
        try {
            consumer = std::thread([this, consumerTrace] {
                TRACEHANDLE h = consumerTrace;
                const auto r = ProcessTrace(&h, 1, nullptr, nullptr);
                try { flushLocal(GetTickCount64()); } catch (...) {}
                stopped.store(r ? r : 1, std::memory_order_release);
            });
        } catch (...) {
            close();
            errorOut = L"无法启动 Windows ETW 采集线程";
            return false;
        }
        return true;
    }

    static std::unique_ptr<Etw> start(bool excludeLoopbackInitial, std::wstring& errorOut) {
        auto instance = std::make_unique<Etw>(excludeLoopbackInitial);
        if (!instance->init(errorOut)) return {};
        return instance;
    }

    void close() {
        if (session) {
            EtwProperties stopProps{};
            stopProps.data.Wnode.BufferSize = sizeof(EtwProperties);
            stopProps.data.LoggerNameOffset = offsetof(EtwProperties, name);
            ControlTraceW(session, name.c_str(), &stopProps.data, EVENT_TRACE_CONTROL_STOP);
            session = 0;
        }
        if (trace != INVALID_PROCESSTRACE_HANDLE) {
            CloseTrace(trace);
            trace = INVALID_PROCESSTRACE_HANDLE;
        }
        if (consumer.joinable()) consumer.join();
    }

    ~Etw() { close(); }

    Tally take() {
        std::lock_guard guard(lock);
        Tally out;
        out.swap(bytes);
        return out;
    }
};

} // namespace

std::optional<Snapshot> parseMihomoSnapshotJson(const std::string& body, std::wstring* errorOut) {
    if (errorOut) errorOut->clear();
    auto json = Json::parse(body, nullptr, false);
    if (json.is_discarded() || !json.is_object()) {
        if (errorOut) *errorOut = L"Mihomo 返回的 JSON 格式无效";
        return std::nullopt;
    }
    if (!isNonNegativeInteger(field(json, "uploadTotal")) || !isNonNegativeInteger(field(json, "downloadTotal"))) {
        if (errorOut) *errorOut = L"Mihomo 返回的流量计数无效";
        return std::nullopt;
    }
    Snapshot sample{{jsonNumber(json, "uploadTotal"), jsonNumber(json, "downloadTotal")}, {}};
    const auto& links = field(json, "connections");
    if (links.is_array()) {
        sample.links.reserve(links.size());
        for (const auto& item : links) {
            if (!item.is_object()) continue;
            const auto& m = field(item, "metadata");
            std::string proc = jsonText(m, "processPath");
            if (proc.empty()) proc = jsonText(m, "process");
            std::string destination = jsonText(m, "destinationIP");
            const auto& chainsField = field(item, "chains");
            bool external = false;
            if (chainsField.is_array()) {
                std::vector<std::string> chains;
                chains.reserve(chainsField.size());
                for (const auto& entry : chainsField) {
                    if (entry.is_string()) chains.push_back(entry.get<std::string>());
                }
                external = proxiedChain(chains);
            } else {
                external = externalDestination(destination, jsonText(m, "host"));
            }
            sample.links.push_back({
                jsonText(item, "id"),
                jsonText(m, "network"),
                jsonText(m, "type"),
                jsonText(m, "sourceIP"),
                jsonText(m, "inboundIP"),
                std::move(destination),
                jsonText(item, "start"),
                jsonPort(m, "sourcePort"),
                jsonPort(m, "inboundPort"),
                jsonPort(m, "destinationPort"),
                fsutil::utf8ToWide(proc),
                {jsonNumber(item, "upload"), jsonNumber(item, "download")},
                external
            });
        }
    }
    return sample;
}

std::optional<std::string> extractHttpBody(const std::string& rawResponse, int* httpStatusOut, std::wstring* errorOut) {
    if (httpStatusOut) *httpStatusOut = 0;
    if (errorOut) errorOut->clear();

    const size_t headerEnd = rawResponse.find("\r\n\r\n");
    if (headerEnd == std::string::npos) {
        if (errorOut) *errorOut = L"Mihomo 本机接口返回异常";
        return std::nullopt;
    }

    const size_t firstLineEnd = rawResponse.find("\r\n");
    const std::string_view statusLine(rawResponse.data(), firstLineEnd);
    const bool validProto = statusLine.starts_with("HTTP/1.0 ") || statusLine.starts_with("HTTP/1.1 ");
    if (!validProto || statusLine.size() < 12 ||
        statusLine[9] < '0' || statusLine[9] > '9' ||
        statusLine[10] < '0' || statusLine[10] > '9' ||
        statusLine[11] < '0' || statusLine[11] > '9' ||
        (statusLine.size() > 12 && statusLine[12] != ' ')) {
        if (errorOut) *errorOut = L"Mihomo 本机接口返回异常";
        return std::nullopt;
    }

    const int status = (statusLine[9] - '0') * 100 + (statusLine[10] - '0') * 10 + (statusLine[11] - '0');
    if (httpStatusOut) *httpStatusOut = status;

    if (status == 401) {
        if (errorOut) *errorOut = L"Mihomo 本机接口拒绝访问 (401)，请检查密钥配置";
        return std::nullopt;
    }
    if (status == 403) {
        if (errorOut) *errorOut = L"Mihomo 本机接口拒绝访问 (403)";
        return std::nullopt;
    }
    if (status != 200) {
        if (errorOut) *errorOut = L"Mihomo 本机接口返回异常状态 (" + std::to_wstring(status) + L")";
        return std::nullopt;
    }

    bool isChunked = false;
    size_t pos = firstLineEnd + 2;
    while (pos < headerEnd) {
        size_t next = rawResponse.find("\r\n", pos);
        if (next == std::string::npos || next > headerEnd) next = headerEnd;
        const std::string_view line(rawResponse.data() + pos, next - pos);
        const size_t colon = line.find(':');
        if (colon != std::string_view::npos) {
            const std::string name = fsutil::asciiLowerNarrow(trimAsciiLws(line.substr(0, colon)));
            if (name == "transfer-encoding") {
                const std::string val = fsutil::asciiLowerNarrow(line.substr(colon + 1));
                size_t tokenPos = 0;
                while (tokenPos <= val.size()) {
                    const size_t comma = val.find(',', tokenPos);
                    const std::string_view tok = trimAsciiLws(
                        comma == std::string::npos
                            ? std::string_view(val).substr(tokenPos)
                            : std::string_view(val).substr(tokenPos, comma - tokenPos));
                    if (tok == "chunked") {
                        isChunked = true;
                        break;
                    }
                    if (comma == std::string::npos) break;
                    tokenPos = comma + 1;
                }
            }
        }
        pos = next + 2;
    }

    const std::string_view bodyView(rawResponse.data() + headerEnd + 4, rawResponse.size() - (headerEnd + 4));
    if (isChunked) return decodeChunkedBody(bodyView, errorOut);
    return std::string(bodyView);
}

uint64_t parseGoTimestampFileTime(const std::string& text) {
    if (text.size() < 20) return 0;
    if (text[4] != '-' || text[7] != '-' || (text[10] != 'T' && text[10] != 't') ||
        text[13] != ':' || text[16] != ':') return 0;

    unsigned y{}, m{}, d{}, h{}, mi{}, s{};
    if (!parseFixedDigits(text, 0, 4, y) || !parseFixedDigits(text, 5, 2, m) ||
        !parseFixedDigits(text, 8, 2, d) || !parseFixedDigits(text, 11, 2, h) ||
        !parseFixedDigits(text, 14, 2, mi) || !parseFixedDigits(text, 17, 2, s)) return 0;
    if (y < 1601 || y > 9999 || m < 1 || m > 12 || d < 1 || d > 31 || h > 23 || mi > 59 || s > 59) return 0;

    SYSTEMTIME st{};
    st.wYear = WORD(y);
    st.wMonth = WORD(m);
    st.wDay = WORD(d);
    st.wHour = WORD(h);
    st.wMinute = WORD(mi);
    st.wSecond = WORD(s);
    FILETIME ft{};
    if (!SystemTimeToFileTime(&st, &ft)) return 0;

    size_t pos = 19;
    uint64_t fraction = 0;
    if (text[pos] == '.') {
        ++pos;
        uint64_t multiplier = 1000000;
        size_t digits = 0;
        while (pos < text.size() && text[pos] >= '0' && text[pos] <= '9') {
            if (digits >= 9) return 0;
            if (multiplier > 0) {
                fraction += uint64_t(text[pos] - '0') * multiplier;
                multiplier /= 10;
            }
            ++digits;
            ++pos;
        }
        if (digits == 0) return 0;
    }

    if (pos >= text.size()) return 0;
    const uint64_t base = timestamp(ft) + fraction;

    if (text[pos] == 'Z' || text[pos] == 'z') {
        return (pos + 1 == text.size()) ? base : 0;
    }
    if (text[pos] == '+' || text[pos] == '-') {
        if (pos + 6 != text.size() || text[pos + 3] != ':') return 0;
        unsigned tzH{}, tzM{};
        if (!parseFixedDigits(text, pos + 1, 2, tzH) || !parseFixedDigits(text, pos + 4, 2, tzM)) return 0;
        if (tzH > 23 || tzM > 59) return 0;
        const uint64_t offsetTicks = uint64_t(tzH * 60 + tzM) * 600000000ULL;
        if (text[pos] == '+') {
            return base >= offsetTicks ? (base - offsetTicks) : 0;
        }
        return base <= (std::numeric_limits<uint64_t>::max)() - offsetTicks ? (base + offsetTicks) : 0;
    }
    return 0;
}

void cleanupOrphanEtwSessions() {
    struct QuerySessionBuffer {
        EVENT_TRACE_PROPERTIES props{};
        wchar_t loggerName[256]{};
        wchar_t logFileName[512]{};
    };

    ULONG capacity = 128;
    ULONG sessionCount = 0;
    std::vector<QuerySessionBuffer> buffers;
    std::vector<PEVENT_TRACE_PROPERTIES> ptrs;

    ULONG status = ERROR_SUCCESS;
    for (int attempt = 0; attempt < 2; ++attempt) {
        buffers.assign(capacity, QuerySessionBuffer{});
        ptrs.resize(capacity);
        for (ULONG i = 0; i < capacity; ++i) {
            buffers[i].props.Wnode.BufferSize = sizeof(QuerySessionBuffer);
            buffers[i].props.LoggerNameOffset = offsetof(QuerySessionBuffer, loggerName);
            buffers[i].props.LogFileNameOffset = offsetof(QuerySessionBuffer, logFileName);
            ptrs[i] = &buffers[i].props;
        }
        sessionCount = 0;
        status = QueryAllTracesW(ptrs.data(), capacity, &sessionCount);
        if (status == ERROR_MORE_DATA && sessionCount > capacity && capacity < 256) {
            capacity = std::min<ULONG>(sessionCount, 256);
            continue;
        }
        break;
    }
    if (status != ERROR_SUCCESS && status != ERROR_MORE_DATA) return;

    const DWORD currentPid = GetCurrentProcessId();
    const ULONG count = std::min<ULONG>(sessionCount, ULONG(buffers.size()));
    constexpr std::wstring_view kPrefix = L"FlowScope-";

    for (ULONG i = 0; i < count; ++i) {
        const ULONG offset = buffers[i].props.LoggerNameOffset;
        if (offset < sizeof(EVENT_TRACE_PROPERTIES) || offset + sizeof(wchar_t) > sizeof(QuerySessionBuffer)) continue;
        buffers[i].loggerName[std::size(buffers[i].loggerName) - 1] = L'\0';
        const auto* basePtr = reinterpret_cast<const char*>(&buffers[i]);
        const auto* rawName = reinterpret_cast<const wchar_t*>(basePtr + offset);
        const size_t maxChars = (sizeof(QuerySessionBuffer) - offset) / sizeof(wchar_t);
        const size_t len = wcsnlen(rawName, maxChars);
        const std::wstring_view nameView(rawName, len);
        if (!nameView.starts_with(kPrefix)) continue;

        const std::wstring_view suffix = nameView.substr(kPrefix.size());
        if (suffix.empty() || suffix.size() > 10) continue;
        uint64_t parsedPid = 0;
        bool validPid = true;
        for (wchar_t c : suffix) {
            if (c < L'0' || c > L'9') { validPid = false; break; }
            parsedPid = parsedPid * 10 + uint64_t(c - L'0');
        }
        if (!validPid || parsedPid == 0 || parsedPid > (std::numeric_limits<DWORD>::max)()) continue;
        const DWORD pid = DWORD(parsedPid);
        if (pid == currentPid) continue;

        bool alive = false;
        Handle proc{OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid)};
        if (proc) {
            DWORD exitCode = 0;
            if (GetExitCodeProcess(proc, &exitCode) && exitCode == STILL_ACTIVE) alive = true;
        } else if (GetLastError() == ERROR_ACCESS_DENIED) {
            alive = true;
        }
        if (!alive) {
            EtwProperties freshProps{};
            freshProps.data.Wnode.BufferSize = sizeof(EtwProperties);
            freshProps.data.LoggerNameOffset = offsetof(EtwProperties, name);
            const std::wstring sessionName(nameView);
            ControlTraceW(0, sessionName.c_str(), &freshProps.data, EVENT_TRACE_CONTROL_STOP);
        }
    }
}

struct Collector::Impl {
    bool global{};
    CollectorOptions options{};
    std::wstring pipe;
    Counter counter;
    std::unordered_map<DWORD, CachedIdentity> pidCache;
    std::unique_ptr<Etw> etw;
};

Collector::Collector(bool global, CollectorOptions options)
    : p_(new Impl{global, std::move(options), {}, {}, {}, {}}) {}

Collector::~Collector() { delete p_; }

void Collector::updateOptions(const CollectorOptions& options) {
    if (options.clash.endpoint != p_->options.clash.endpoint) {
        p_->pipe.clear();
        p_->counter = {};
    }
    p_->options = options;
    if (p_->etw) {
        p_->etw->excludeLoopback.store(p_->options.excludeLoopback, std::memory_order_relaxed);
    }
}

Tick Collector::poll() {
    try {
        if (!p_->global) {
            bool usedHttp = false;
            auto res = readProxy(p_->options.clash, p_->pipe, usedHttp);
            if (!res) {
                reset();
                return {{}, std::move(res.error), false, {}};
            }
            Owners owners{p_->pidCache};
            Bytes external;
            auto bytes = p_->counter.update(*res.value, [&](const Link& l) { return owners.resolve(l); }, &external);
            return {std::move(bytes), usedHttp ? L"Clash API · 代理连接" : L"Clash Verge · 代理连接", true, external};
        }

        if (!p_->etw) {
            std::wstring err;
            p_->etw = Etw::start(p_->options.excludeLoopback, err);
            if (!p_->etw) {
                reset();
                return {{}, std::move(err), false, {}};
            }
        }
        if (const ULONG stopped = p_->etw->stopped.load(std::memory_order_acquire)) {
            reset();
            p_->etw.reset();
            return {{}, L"Windows 采集会话已停止：" + std::to_wstring(stopped), false, {}};
        }
        ULONG events{}, buffers{};
        const bool known = p_->etw->queryLoss(events, buffers);
        const bool complete = known && p_->etw->previousLoss.observe(events, buffers);
        std::wstring status = L"Windows 全机 · TCP / UDP";
        if (!known) status = L"Windows 全机 · 无法读取 ETW 丢失统计";
        else if (events || buffers) status = L"Windows 全机 · ETW 丢失 " + std::to_wstring(events) +
            L" 个事件 / " + std::to_wstring(buffers) + L" 个缓冲区";
        return {p_->etw->take(), std::move(status), true, {}, complete};
    } catch (const std::exception&) {
        return {{}, L"采集暂不可用", false, {}};
    }
}

void Collector::reset() {
    p_->pipe.clear();
    p_->counter = {};
    p_->pidCache.clear();
    if (p_->etw) p_->etw->take();
}
