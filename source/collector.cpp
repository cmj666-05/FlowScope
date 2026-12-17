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
#include <chrono>
#include <condition_variable>
#include <utility>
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
#include <unordered_set>
#include <vector>
#include "common.hpp"
#include "core.hpp"
#include "vendor/json.hpp"

namespace {
constexpr size_t kMaxHttpResponseBytes = 8 * 1024 * 1024;
constexpr ULONGLONG kProxyTimeoutMs = 2200;
constexpr ULONGLONG kProbeTimeoutMs = 350;
constexpr ULONGLONG kEnvRefreshMs = 2500;
constexpr ULONGLONG kApiReprobeMs = 8000;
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

void appendCandidatePipes(const wchar_t* pattern, std::wstring_view preferredPrefix, std::vector<std::wstring>& out) {
    WIN32_FIND_DATAW info{};
    HANDLE find = FindFirstFileW(pattern, &info);
    if (find == INVALID_HANDLE_VALUE) return;
    std::vector<std::wstring> preferred;
    std::vector<std::wstring> others;
    const std::wstring prefLower = fsutil::asciiLower(preferredPrefix);
    do {
        std::wstring name = info.cFileName;
        if (!::isProxyPipeCandidateName(name)) continue;
        std::wstring full = L"\\\\.\\pipe\\" + name;
        const std::wstring lower = fsutil::asciiLower(name);
        if (!prefLower.empty() && lower.starts_with(prefLower)) preferred.push_back(std::move(full));
        else others.push_back(std::move(full));
    } while (FindNextFileW(find, &info));
    FindClose(find);
    auto pushUnique = [&](std::vector<std::wstring>& src) {
        for (auto& item : src) {
            const auto low = fsutil::asciiLower(item);
            const bool dup = std::any_of(out.begin(), out.end(), [&](const std::wstring& existing) {
                return fsutil::asciiLower(existing) == low;
            });
            if (!dup) out.push_back(std::move(item));
        }
    };
    pushUnique(preferred);
    pushUnique(others);
}

std::vector<std::wstring> discoverCandidatePipes() {
    std::vector<std::wstring> out;
    appendCandidatePipes(L"\\\\.\\pipe\\verge-mihomo-*", L"verge-mihomo-production-", out);
    appendCandidatePipes(L"\\\\.\\pipe\\mihomo-*", L"mihomo-party-", out);
    appendCandidatePipes(L"\\\\.\\pipe\\clash-nyanpasu*", {}, out);
    appendCandidatePipes(L"\\\\.\\pipe\\nyanpasu-*", {}, out);
    appendCandidatePipes(L"\\\\.\\pipe\\clash-party*", {}, out);
    appendCandidatePipes(L"\\\\.\\pipe\\clash-*", {}, out);
    return out;
}

std::wstring friendlyPipeApiLabel(std::wstring_view pipePath) {
    const auto low = fsutil::asciiLower(pipePath);
    if (low.find(L"verge-mihomo") != std::wstring::npos) return L"Clash Verge";
    if (low.find(L"mihomo-party") != std::wstring::npos || low.find(L"clash-party") != std::wstring::npos)
        return L"Mihomo Party";
    if (low.find(L"nyanpasu") != std::wstring::npos) return L"Clash Nyanpasu";
    return L"Mihomo";
}

Result<std::string> readFromPipe(const std::wstring& path, const std::wstring& secret,
                                 bool* openFailedOut = nullptr, ULONGLONG timeoutMs = kProxyTimeoutMs) {
    if (openFailedOut) *openFailedOut = false;
    Handle pipe{CreateFileW(path.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING,
        FILE_FLAG_OVERLAPPED | SECURITY_SQOS_PRESENT | SECURITY_IDENTIFICATION, nullptr)};
    if (!pipe) {
        if (openFailedOut) *openFailedOut = true;
        return {std::nullopt, L"代理控制接口暂不可用"};
    }
    Handle event{CreateEventW(nullptr, TRUE, FALSE, nullptr)};
    if (!event) return {std::nullopt, L"无法创建采集事件"};

    const ULONGLONG deadline = GetTickCount64() + timeoutMs;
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
                err = L"代理控制接口响应超时";
                return -1;
            }
            if (GetOverlappedResult(pipe, &op, &size, FALSE)) return 1;
            error = GetLastError();
        }
        if (read && (error == ERROR_BROKEN_PIPE || error == ERROR_NO_DATA)) return 0;
        err = read ? L"读取代理控制接口失败" : L"无法发送本机采集请求";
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

Result<std::string> readFromTcp(const HttpEndpoint& ep, const std::wstring& secret, ULONGLONG timeoutMs = kProxyTimeoutMs) {
    WsaGuard wsa;
    if (!wsa.ok) return {std::nullopt, L"无法初始化网络组件"};

    addrinfo hints{};
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_protocol = IPPROTO_TCP;
    AddrInfoGuard resolved;
    if (getaddrinfo(ep.host.c_str(), ep.port.c_str(), &hints, &resolved.list) != 0 || !resolved.list) {
        return {std::nullopt, L"无法解析代理 API 地址"};
    }

    const ULONGLONG deadline = GetTickCount64() + timeoutMs;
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
    if (!sock) return {std::nullopt, L"无法连接到代理 API 接口"};

    const std::string request = buildConnectionsRequest(ep.path, ep.hostHeader, secret);
    size_t sent = 0;
    while (sent < request.size()) {
        const ULONGLONG rem = remainingMs();
        if (rem == 0) return {std::nullopt, L"代理 API 请求超时"};
        fd_set writeSet{};
        FD_ZERO(&writeSet);
        FD_SET(sock.s, &writeSet);
        timeval tv{long(rem / 1000), long((rem % 1000) * 1000)};
        const int sel = select(0, nullptr, &writeSet, nullptr, &tv);
        if (sel == 0) return {std::nullopt, L"代理 API 请求超时"};
        if (sel < 0) return {std::nullopt, L"无法发送代理 API 采集请求"};
        const int n = send(sock.s, request.data() + sent, int(std::min<size_t>(request.size() - sent, 65536)), 0);
        if (n > 0) {
            sent += size_t(n);
        } else if (n == SOCKET_ERROR && WSAGetLastError() == WSAEWOULDBLOCK) {
            continue;
        } else {
            return {std::nullopt, L"无法发送代理 API 采集请求"};
        }
    }

    std::string data;
    char block[16384];
    for (;;) {
        const ULONGLONG rem = remainingMs();
        if (rem == 0) return {std::nullopt, L"代理 API 响应超时"};
        fd_set readSet{};
        FD_ZERO(&readSet);
        FD_SET(sock.s, &readSet);
        timeval tv{long(rem / 1000), long((rem % 1000) * 1000)};
        const int sel = select(0, &readSet, nullptr, nullptr, &tv);
        if (sel == 0) return {std::nullopt, L"代理 API 响应超时"};
        if (sel < 0) return {std::nullopt, L"读取代理 API 响应失败"};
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
            return {std::nullopt, L"读取代理 API 响应失败"};
        }
    }
    return {std::move(data), {}};
}

Result<Snapshot> parseProxyHttpResponse(const std::string& raw, int* httpStatusOut = nullptr) {
    std::wstring err;
    int status = 0;
    auto body = ::extractHttpBody(raw, &status, &err);
    if (httpStatusOut) *httpStatusOut = status;
    if (!body) return {std::nullopt, err.empty() ? L"代理控制接口返回异常" : std::move(err)};

    auto snapshot = ::parseMihomoSnapshotJson(*body, &err);
    if (!snapshot) return {std::nullopt, err.empty() ? L"代理控制接口返回的流量计数无效" : std::move(err)};
    return {std::move(snapshot), {}};
}

Result<Snapshot> readExplicitClashApi(std::wstring_view endpoint, const std::wstring& secret, std::wstring& statusLabelOut) {
    const std::wstring lower = fsutil::asciiLower(endpoint);
    Result<std::string> raw;
    if (lower.starts_with(L"\\\\.\\pipe\\")) {
        statusLabelOut = friendlyPipeApiLabel(endpoint);
        raw = readFromPipe(std::wstring(endpoint), secret);
    } else if (lower.starts_with(L"http://")) {
        auto parsed = parseHttpEndpoint(endpoint);
        if (!parsed) return {std::nullopt, L"无效的代理 API HTTP 地址"};
        statusLabelOut = fsutil::utf8ToWide(parsed->hostHeader);
        raw = readFromTcp(*parsed, secret);
    } else if (lower.starts_with(L"https://")) {
        return {std::nullopt, L"代理控制接口暂不支持 HTTPS 端点，请使用 http://、host:port 或命名管道"};
    } else {
        return {std::nullopt, L"无效的代理端点格式（支持 host:port、proxy://、http:// 或命名管道）"};
    }
    if (!raw) return {std::nullopt, std::move(raw.error)};
    return parseProxyHttpResponse(*raw.value);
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

bool normalizePacketIp(bool ipv6, const unsigned char* raw, uint8_t& familyOut, unsigned char out[16]) noexcept {
    std::memset(out, 0, 16);
    if (!ipv6) {
        familyOut = AF_INET;
        std::memcpy(out, raw, 4);
        return true;
    }
    static constexpr unsigned char kV4MappedPrefix[12]{0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0xFF, 0xFF};
    if (std::memcmp(raw, kV4MappedPrefix, 12) == 0) {
        familyOut = AF_INET;
        std::memcpy(out, raw + 12, 4);
        return true;
    }
    familyOut = AF_INET6;
    std::memcpy(out, raw, 16);
    return true;
}

bool isNormalizedLoopback(uint8_t family, const unsigned char* ip) noexcept {
    if (family == AF_INET) return ip[0] == 127;
    if (family == AF_INET6) {
        for (int i = 0; i < 15; ++i) {
            if (ip[i] != 0) return false;
        }
        return ip[15] == 1;
    }
    return false;
}

bool isNormalizedNonRoutablePeer(uint8_t family, const unsigned char* ip) noexcept {
    if (family == AF_INET) {
        return ip[0] == 0 || ip[0] == 127 || ip[0] >= 224 || (ip[0] == 169 && ip[1] == 254);
    }
    if (family == AF_INET6) {
        if (isNormalizedLoopback(family, ip)) return true;
        bool allZero = true;
        for (int i = 0; i < 16; ++i) {
            if (ip[i] != 0) { allZero = false; break; }
        }
        if (allZero) return true;
        if (ip[0] == 0xFF) return true; // Multicast
        if (ip[0] == 0xFE && (ip[1] & 0xC0) == 0x80) return true; // Link-local fe80::/10
        return false;
    }
    return true;
}

bool sameNormalizedIp(uint8_t famA, const unsigned char* ipA, uint8_t famB, const unsigned char* ipB) noexcept {
    if (famA != famB) return false;
    return std::memcmp(ipA, ipB, famA == AF_INET ? 4 : 16) == 0;
}

uint16_t readBe16(const unsigned char* p) noexcept {
    return uint16_t((uint16_t(p[0]) << 8) | uint16_t(p[1]));
}

} // namespace

uint64_t etwUtcNowMs() noexcept {
    FILETIME ft{};
    GetSystemTimePreciseAsFileTime(&ft);
    return ((uint64_t(ft.dwHighDateTime) << 32) | ft.dwLowDateTime) / 10000;
}

void EtwBucketQueue::add(uint64_t eventTimeMs, const std::wstring& path, Bytes bytes) {
    if (eventTimeMs >= startMs_) addBucket(eventTimeMs / kBucketMs, path, bytes);
}

void EtwBucketQueue::addBucket(uint64_t bucketIndex, const std::wstring& path, Bytes bytes) {
    if (closed_ || bucketIndex < startMs_ / kBucketMs || !bytes.total()) return;
    if (buckets_.size() >= kMaxPendingBuckets && !buckets_.contains(bucketIndex)) {
        // Bound memory when a mode is unpolled for an extended period while preserving 100% byte conservation.
        auto first = buckets_.begin();
        if (bucketIndex <= first->first) {
            first->second[path] += bytes;
            return;
        }
        auto second = std::next(first);
        if (second != buckets_.end()) {
            for (const auto& [app, amount] : first->second) {
                second->second[app] += amount;
            }
            buckets_.erase(first);
        }
    }
    buckets_[bucketIndex][path] += bytes;
}

Tally EtwBucketQueue::drain(uint64_t nowMs, double* span, EtwWindow* window) {
    const auto cutoff = nowMs > kGuardMs ? nowMs - kGuardMs : 0;
    return takeUntil(std::max(startMs_,cutoff / kBucketMs * kBucketMs),span,window);
}

Tally EtwBucketQueue::finish(uint64_t stopMs, double* span, EtwWindow* window) {
    auto out = takeUntil(stopMs, span, window);
    closed_ = true;
    buckets_.clear();
    return out;
}

Tally EtwBucketQueue::takeUntil(uint64_t endMs, double* span, EtwWindow* window) {
    if (window) *window = {};
    if (span) *span = 0.0;
    if (closed_) return {};
    if (window) window->throughMs = endMs;
    if (span && hasCutoff_ && endMs > lastCutoffMs_) *span = double(endMs - lastCutoffMs_) / 1000.0;
    lastCutoffMs_ = endMs;
    hasCutoff_ = true;

    Tally out;
    auto it = buckets_.begin();
    while (it != buckets_.end() && it->first * kBucketMs < endMs) {
        const uint64_t ms = it->first * kBucketMs;
        if (window) {
            auto& parts = window->minutes;
            if (parts.empty() || parts.back().utcMs / 60000 != ms / 60000)
                parts.push_back({ms, std::move(it->second)});
            else {
                parts.back().utcMs = ms;
                for (const auto& [app,b] : it->second) parts.back().bytes[app] += b;
            }
        } else {
            for (const auto& [app,b] : it->second) out[app] += b;
        }
        it = buckets_.erase(it);
    }
    if (window) {
        for (const auto& part : window->minutes)
            for (const auto& [app,b] : part.bytes) out[app] += b;
    }
    return out;
}

void EtwBucketQueue::reset(uint64_t nowMs) {
    buckets_.clear();
    startMs_ = nowMs;
    lastCutoffMs_ = nowMs;
    hasCutoff_ = nowMs != 0;
    closed_ = false;
}

namespace {

struct KernelEtwHub {
    std::wstring name = L"FlowScope-" + std::to_wstring(GetCurrentProcessId());
    TRACEHANDLE session{};
    TRACEHANDLE trace{INVALID_PROCESSTRACE_HANDLE};
    std::thread consumer;
    std::atomic<ULONG> stopped{0};
    std::atomic<bool> excludeLoopback{true};
    mutable std::mutex sessionLock;
    struct Capture {
        std::atomic<uint64_t> since{}, until{UINT64_MAX};
        bool accepts(uint64_t time, uint64_t start) const {
            return time >= start && time < until.load(std::memory_order_acquire);
        }
    } globalCapture, proxyCapture;

    std::atomic<uint64_t> proxyRulesVersion{0};
    std::mutex rulesLock;
    std::shared_ptr<const ProxyMatchRules> sharedRules;

    bool queryLoss(ULONG& events, ULONG& buffers) const {
        std::lock_guard guard(sessionLock);
        if (!session) return false;
        EtwProperties properties{};
        properties.data.Wnode.BufferSize = sizeof(properties);
        properties.data.LoggerNameOffset = offsetof(EtwProperties, name);
        if (ControlTraceW(session, name.c_str(), &properties.data, EVENT_TRACE_CONTROL_QUERY) != ERROR_SUCCESS) return false;
        events = properties.data.EventsLost;
        buffers = properties.data.RealTimeBuffersLost;
        return true;
    }

    struct Cached {
        std::wstring path;
        ULONGLONG at{};
    };
    struct LocalBucket {
        uint64_t bucket{}, start{};
        std::unordered_map<DWORD, Bytes> byPid;
    };
    // Consumer-thread-only state (no mutex required on per-packet hot path).
    std::unordered_map<DWORD, Cached> cache;
    std::vector<LocalBucket> localGlobalBuckets;
    std::vector<LocalBucket> localProxyBuckets;
    uint64_t localRulesVersion{0};
    std::shared_ptr<const ProxyMatchRules> localRules;
    uint32_t localEvents{};
    ULONGLONG lastFlush{};

    std::mutex lock;
    std::condition_variable bufferDone;
    ULONG buffersRead{};
    EtwBucketQueue globalQueue;
    EtwBucketQueue proxyQueue;

    explicit KernelEtwHub(bool excludeLoopbackInitial)
        : excludeLoopback(excludeLoopbackInitial), lastFlush(GetTickCount64()) {
        const uint64_t nowMs = etwUtcNowMs();
        globalQueue.reset(nowMs);
        proxyQueue.reset(nowMs);
    }

    static std::unordered_map<DWORD, Bytes>& bucketMapFor(std::vector<LocalBucket>& list, uint64_t bucket, uint64_t start) {
        for (auto it = list.rbegin(); it != list.rend(); ++it) {
            if (it->bucket == bucket && it->start == start) return it->byPid;
        }
        list.push_back(LocalBucket{bucket, start, {}});
        return list.back().byPid;
    }

    static bool bucketsContainPid(const std::vector<LocalBucket>& list, DWORD pid) noexcept {
        for (const auto& entry : list) {
            if (entry.byPid.contains(pid)) return true;
        }
        return false;
    }

    void setProxyRules(std::shared_ptr<const ProxyMatchRules> rules) {
        {
            std::lock_guard guard(rulesLock);
            sharedRules = std::move(rules);
        }
        proxyRulesVersion.fetch_add(1, std::memory_order_release);
    }

    void clearProxyRules() {
        setProxyRules(nullptr);
    }

    void resolvePidToCache(DWORD pid, ULONGLONG now) {
        auto& item = cache[pid];
        if (!item.at || now - item.at > kPidCacheTtlMs) {
            item.path = process(pid).path;
            item.at = now ? now : 1;
            if (item.path.empty()) item.path = unknown;
        }
    }

    void flushLocal(ULONGLONG now) {
        if (localGlobalBuckets.empty() && localProxyBuckets.empty()) {
            localEvents = 0;
            lastFlush = now;
            return;
        }
        if (cache.size() >= 8192) cache.clear();
        for (const auto& lb : localGlobalBuckets) {
            for (const auto& [pid, b] : lb.byPid) {
                (void)b;
                resolvePidToCache(pid, now);
            }
        }
        for (const auto& lb : localProxyBuckets) {
            for (const auto& [pid, b] : lb.byPid) {
                (void)b;
                resolvePidToCache(pid, now);
            }
        }
        {
            std::lock_guard guard(lock);
            for (const auto& lb : localGlobalBuckets) {
                if (lb.start != globalCapture.since.load()) continue;
                for (const auto& [pid, b] : lb.byPid) {
                    const auto it = cache.find(pid);
                    if (it != cache.end()) {
                        globalQueue.addBucket(lb.bucket, it->second.path, b);
                    }
                }
            }
            for (const auto& lb : localProxyBuckets) {
                if (lb.start != proxyCapture.since.load()) continue;
                for (const auto& [pid, b] : lb.byPid) {
                    const auto it = cache.find(pid);
                    if (it != cache.end() && !engine(it->second.path)) {
                        proxyQueue.addBucket(lb.bucket, it->second.path, b);
                    }
                }
            }
        }
        localGlobalBuckets.clear();
        localProxyBuckets.clear();
        localEvents = 0;
        lastFlush = now;
    }

    static ULONG WINAPI buffer(EVENT_TRACE_LOGFILEW* file) {
        auto* self = static_cast<KernelEtwHub*>(file->Context);
        try {
            self->flushLocal(GetTickCount64());
            std::lock_guard guard(self->lock);
            self->buffersRead = file->BuffersRead;
        } catch (...) {}
        self->bufferDone.notify_all();
        return TRUE;
    }

    static void WINAPI event(EVENT_RECORD* event) {
        auto* self = static_cast<KernelEtwHub*>(event->UserContext);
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
                        if (bucketsContainPid(self->localGlobalBuckets, pid) || bucketsContainPid(self->localProxyBuckets, pid)) {
                            self->flushLocal(GetTickCount64());
                        }
                        self->cache.erase(pid);
                    } catch (...) {}
                }
            }
            return;
        }
        if (header.EventDescriptor.Version < 1 || event->UserDataLength < 8 ||
            (code != 10 && code != 11 && code != 26 && code != 27)) return;

        DWORD pid{}, size{};
        memcpy(&pid, raw, 4);
        memcpy(&size, raw + 4, 4);
        if (!size) return;

        const bool isV6 = (code == 26 || code == 27);
        const bool isSend = (code == 10 || code == 26);
        const auto* u = reinterpret_cast<const unsigned char*>(raw);

        const auto proxyStart = self->proxyCapture.since.load(std::memory_order_acquire);
        const auto globalStart = self->globalCapture.since.load(std::memory_order_acquire);
        bool matchedProxy = false;
        const uint64_t ver = self->proxyRulesVersion.load(std::memory_order_acquire);
        if (ver != self->localRulesVersion) {
            std::lock_guard guard(self->rulesLock);
            self->localRules = self->sharedRules;
            self->localRulesVersion = ver;
        }
        if (self->localRules && self->localRules->active && !self->localRules->isExcludedPid(pid)) {
            if (!isV6 && event->UserDataLength >= 20) {
                const uint16_t dport = readBe16(u + 16);
                const uint16_t sport = readBe16(u + 18);
                matchedProxy = self->localRules->matchesPacket(false, u + 8, u + 12, dport, sport);
            } else if (isV6 && event->UserDataLength >= 44) {
                const uint16_t dport = readBe16(u + 40);
                const uint16_t sport = readBe16(u + 42);
                matchedProxy = self->localRules->matchesPacket(true, u + 8, u + 24, dport, sport);
            }
        }

        bool countGlobal = true;
        if (self->excludeLoopback.load(std::memory_order_relaxed)) {
            if (!isV6 && event->UserDataLength >= 16) {
                if (isIpv4LoopbackBytes(u + 8) && isIpv4LoopbackBytes(u + 12)) countGlobal = false;
            } else if (isV6 && event->UserDataLength >= 40) {
                if (isIpv6LoopbackBytes(u + 8) && isIpv6LoopbackBytes(u + 24)) countGlobal = false;
            }
        }

        if (!countGlobal && !matchedProxy) return;

        // ProcessTrace converts the QPC clock to UTC FILETIME. Quantize only
        // after conversion so a 100 ms bucket never straddles a minute boundary.
        const auto stamp = header.TimeStamp.QuadPart;
        if (stamp <= 0) return;
        const uint64_t eventMs = uint64_t(stamp) / 10000;
        countGlobal &= self->globalCapture.accepts(eventMs, globalStart);
        matchedProxy &= self->proxyCapture.accepts(eventMs, proxyStart);
        if (!countGlobal && !matchedProxy) return;
        const uint64_t bucketIdx = eventMs / EtwBucketQueue::kBucketMs;

        try {
            if (countGlobal) {
                auto& acc = bucketMapFor(self->localGlobalBuckets, bucketIdx, globalStart)[pid];
                if (isSend) acc.up += size;
                else acc.down += size;
            }
            if (matchedProxy) {
                auto& pacc = bucketMapFor(self->localProxyBuckets, bucketIdx, proxyStart)[pid];
                if (isSend) pacc.up += size;
                else pacc.down += size;
            }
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
        p.BufferSize = 16;
        p.MinimumBuffers = 8;
        p.MaximumBuffers = 256;
        p.LogFileMode = EVENT_TRACE_REAL_TIME_MODE | EVENT_TRACE_SYSTEM_LOGGER_MODE;
        p.FlushTimer = 1;
        p.EnableFlags = EVENT_TRACE_FLAG_NETWORK_TCPIP | EVENT_TRACE_FLAG_PROCESS;
        p.LoggerNameOffset = offsetof(EtwProperties, name);
        return true;
    }

    bool init(std::wstring& errorOut, bool* accessDeniedOut = nullptr) {
        if (accessDeniedOut) *accessDeniedOut = false;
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
            if (code == ERROR_ACCESS_DENIED && accessDeniedOut) *accessDeniedOut = true;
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

        const uint64_t nowMs = etwUtcNowMs();
        {
            std::lock_guard guard(lock);
            globalQueue.reset(nowMs);
            proxyQueue.reset(nowMs);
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

    static std::shared_ptr<KernelEtwHub> acquire(bool excludeLoopbackInitial, bool updateExcludeLoopback,
                                                 std::wstring& errorOut, bool* accessDeniedOut = nullptr) {
        static std::mutex hubMutex;
        static std::weak_ptr<KernelEtwHub> activeHub;
        if (accessDeniedOut) *accessDeniedOut = false;
        std::lock_guard guard(hubMutex);
        if (auto existing = activeHub.lock()) {
            std::lock_guard lifecycle(existing->sessionLock);
            if (existing->stopped.load(std::memory_order_acquire) == 0) {
                if (updateExcludeLoopback) {
                    existing->excludeLoopback.store(excludeLoopbackInitial, std::memory_order_relaxed);
                }
                return existing;
            }
        }
        auto instance = std::make_shared<KernelEtwHub>(excludeLoopbackInitial);
        if (!instance->init(errorOut, accessDeniedOut)) return {};
        activeHub = instance;
        return instance;
    }

    void close() {
        std::lock_guard lifecycle(sessionLock);
        if (session) {
            EtwProperties props{};
            props.data.Wnode.BufferSize = sizeof(props);
            props.data.LoggerNameOffset = offsetof(EtwProperties, name);
            auto rc = ControlTraceW(session, name.c_str(), &props.data, EVENT_TRACE_CONTROL_STOP);
            session = 0;
            // A successful STOP lets ProcessTrace deliver the remaining buffers.
            if (rc == ERROR_SUCCESS && consumer.joinable()) consumer.join();
        }
        if (trace != INVALID_PROCESSTRACE_HANDLE) {
            CloseTrace(trace);
            trace = INVALID_PROCESSTRACE_HANDLE;
        }
        if (consumer.joinable()) consumer.join();
        stopped.store(1, std::memory_order_release);
    }

    ~KernelEtwHub() { close(); }

    // Switching just the proxy source must leave the global ETW session running.
    // Ask for delivery of buffered packets and let the consumer publish its PID maps.
    void flushShared() {
        EtwProperties props{};
        props.data.Wnode.BufferSize = sizeof(props);
        props.data.LoggerNameOffset = offsetof(EtwProperties, name);
        {
            std::lock_guard lifecycle(sessionLock);
            if (!session || ControlTraceW(session, name.c_str(), &props.data, EVENT_TRACE_CONTROL_FLUSH) != ERROR_SUCCESS)
                return;
        }
        std::unique_lock guard(lock);
        bufferDone.wait_for(guard, std::chrono::milliseconds(EtwBucketQueue::kGuardMs), [&] {
            return stopped.load() || buffersRead >= props.data.BuffersWritten;
        });
    }

    Tick take(bool global, Basis basis, uint64_t end = 0, bool stopSession = false) {
        if (end) {
            if (stopSession) {
                // Either worker can win the shutdown race. Fence both streams
                // before STOP delivers the session's final buffers.
                globalCapture.until.store(end, std::memory_order_release);
                proxyCapture.until.store(end, std::memory_order_release);
                close();
            } else {
                auto& capture = global ? globalCapture : proxyCapture;
                capture.until.store(end, std::memory_order_release);
                flushShared();
            }
        }
        Tick tick{};
        tick.basis = basis;
        tick.live = true;
        {
            std::lock_guard guard(lock);
            auto& q = global ? globalQueue : proxyQueue;
            tick.bytes = end ? q.finish(end, &tick.spanSeconds, &tick.etw)
                             : q.drain(etwUtcNowMs(), &tick.spanSeconds, &tick.etw);
        }
        if (!global) for (const auto& [_, b] : tick.bytes) tick.external += b;
        return tick;
    }

    void begin(bool global) {
        std::lock_guard guard(lock);
        auto& capture = global ? globalCapture : proxyCapture;
        const auto start = etwUtcNowMs();
        capture.since.store(start, std::memory_order_release);
        capture.until.store(UINT64_MAX, std::memory_order_release);
        (global ? globalQueue : proxyQueue).reset(start);
    }
};

struct ListeningSocket {
    ProxyIpAddr ip;
    uint16_t port{};
    bool wildcard{};
    DWORD pid{};
};

bool isZeroBytes(const unsigned char* data, size_t len) noexcept {
    for (size_t i = 0; i < len; ++i) {
        if (data[i] != 0) return false;
    }
    return true;
}

std::vector<ListeningSocket> queryListeningTcpSockets() {
    std::vector<ListeningSocket> out;
    auto readTable = [&](auto query, auto convert) {
        DWORD size = 0;
        if (query(nullptr, &size) != ERROR_INSUFFICIENT_BUFFER) return;
        for (int attempt = 0; attempt < 3 && size >= 4 && size <= 16 * 1024 * 1024; ++attempt) {
            std::vector<std::byte> buf(size);
            const DWORD st = query(buf.data(), &size);
            if (st == ERROR_INSUFFICIENT_BUFFER) continue;
            if (st != NO_ERROR) return;
            DWORD count{};
            std::memcpy(&count, buf.data(), sizeof(count));
            convert(buf, count);
            return;
        }
    };

    readTable(
        [](void* p, DWORD* s) { return GetExtendedTcpTable(p, s, FALSE, AF_INET, TCP_TABLE_OWNER_PID_LISTENER, 0); },
        [&](const std::vector<std::byte>& buf, DWORD count) {
            const size_t maxRows = (buf.size() - 4) / sizeof(MIB_TCPROW_OWNER_PID);
            count = DWORD(std::min<size_t>(count, maxRows));
            for (DWORD i = 0; i < count; ++i) {
                MIB_TCPROW_OWNER_PID r{};
                std::memcpy(&r, buf.data() + 4 + size_t(i) * sizeof(r), sizeof(r));
                const uint16_t port = uint16_t(ntohs(USHORT(r.dwLocalPort)));
                if (!r.dwOwningPid || !port) continue;
                ListeningSocket ls{};
                ls.ip.family = AF_INET;
                std::memcpy(ls.ip.ip, &r.dwLocalAddr, 4);
                ls.port = port;
                ls.wildcard = isZeroBytes(ls.ip.ip, 4);
                ls.pid = r.dwOwningPid;
                out.push_back(ls);
            }
        });

    readTable(
        [](void* p, DWORD* s) { return GetExtendedTcpTable(p, s, FALSE, AF_INET6, TCP_TABLE_OWNER_PID_LISTENER, 0); },
        [&](const std::vector<std::byte>& buf, DWORD count) {
            const size_t maxRows = (buf.size() - 4) / sizeof(MIB_TCP6ROW_OWNER_PID);
            count = DWORD(std::min<size_t>(count, maxRows));
            for (DWORD i = 0; i < count; ++i) {
                MIB_TCP6ROW_OWNER_PID r{};
                std::memcpy(&r, buf.data() + 4 + size_t(i) * sizeof(r), sizeof(r));
                const uint16_t port = uint16_t(ntohs(USHORT(r.dwLocalPort)));
                if (!r.dwOwningPid || !port) continue;
                ListeningSocket ls{};
                normalizePacketIp(true, r.ucLocalAddr, ls.ip.family, ls.ip.ip);
                ls.port = port;
                ls.wildcard = isZeroBytes(ls.ip.ip, ls.ip.family == AF_INET ? 4 : 16);
                ls.pid = r.dwOwningPid;
                out.push_back(ls);
            }
        });

    return out;
}

void addUniqueIp(std::vector<ProxyIpAddr>& list, const ProxyIpAddr& addr) {
    if (std::find(list.begin(), list.end(), addr) == list.end()) {
        list.push_back(addr);
    }
}

void addUniquePid(std::vector<uint32_t>& list, uint32_t pid) {
    if (pid == 0) return;
    if (std::find(list.begin(), list.end(), pid) == list.end()) {
        list.push_back(pid);
    }
}

void addUniqueEndpointRule(std::vector<ProxyEndpointRule>& list, const ProxyEndpointRule& rule) {
    if (rule.port == 0) return;
    for (const auto& existing : list) {
        if (existing.port != rule.port) continue;
        if (existing.family == rule.family && existing.wildcardLocal == rule.wildcardLocal) {
            if (rule.family == 0 || rule.wildcardLocal) return;
            if (std::memcmp(existing.ip, rule.ip, rule.family == AF_INET ? 4 : 16) == 0) return;
        }
    }
    list.push_back(rule);
}

bool appendRulesForHostPort(std::wstring_view host, uint16_t port, std::vector<ProxyEndpointRule>& out) {
    if (host.empty() || port == 0) return false;
    std::wstring h(fsutil::trimWide(host));
    if (h.size() >= 2 && h.front() == L'[' && h.back() == L']') {
        h = h.substr(1, h.size() - 2);
    }
    const std::wstring lower = fsutil::asciiLower(h);
    if (lower == L"localhost" || lower == L"localhost.") {
        ProxyEndpointRule r{};
        r.port = port;
        r.family = 0; // matches both 127.x and ::1
        addUniqueEndpointRule(out, r);
        return true;
    }
    const std::string utf8 = fsutil::wideToUtf8(h);
    if (utf8.empty()) return false;
    IN_ADDR in4{};
    if (InetPtonA(AF_INET, utf8.c_str(), &in4) == 1) {
        ProxyEndpointRule r{};
        r.port = port;
        r.family = AF_INET;
        std::memcpy(r.ip, &in4, 4);
        r.wildcardLocal = isZeroBytes(r.ip, 4);
        addUniqueEndpointRule(out, r);
        return true;
    }
    IN6_ADDR in6{};
    if (InetPtonA(AF_INET6, utf8.c_str(), &in6) == 1) {
        ProxyEndpointRule r{};
        r.port = port;
        normalizePacketIp(true, reinterpret_cast<const unsigned char*>(&in6), r.family, r.ip);
        r.wildcardLocal = isZeroBytes(r.ip, r.family == AF_INET ? 4 : 16);
        addUniqueEndpointRule(out, r);
        return true;
    }
    WsaGuard wsa;
    if (!wsa.ok) return false;
    addrinfo hints{};
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    AddrInfoGuard resolved;
    if (getaddrinfo(utf8.c_str(), nullptr, &hints, &resolved.list) != 0 || !resolved.list) return false;
    bool added = false;
    for (addrinfo* ai = resolved.list; ai != nullptr; ai = ai->ai_next) {
        ProxyEndpointRule r{};
        r.port = port;
        if (ai->ai_family == AF_INET) {
            const auto* sa = reinterpret_cast<const sockaddr_in*>(ai->ai_addr);
            r.family = AF_INET;
            std::memcpy(r.ip, &sa->sin_addr, 4);
            addUniqueEndpointRule(out, r);
            added = true;
        } else if (ai->ai_family == AF_INET6) {
            const auto* sa6 = reinterpret_cast<const sockaddr_in6*>(ai->ai_addr);
            normalizePacketIp(true, reinterpret_cast<const unsigned char*>(&sa6->sin6_addr), r.family, r.ip);
            addUniqueEndpointRule(out, r);
            added = true;
        }
    }
    return added;
}

void collectLocalAndTunIps(std::vector<ProxyIpAddr>& localIpsOut, std::vector<ProxyIpAddr>& tunIpsOut,
                           std::vector<std::wstring>& tunNamesOut) {
    ULONG bufSize = 16384;
    std::vector<std::byte> buffer;
    ULONG rc = ERROR_BUFFER_OVERFLOW;
    for (int attempt = 0; attempt < 3; ++attempt) {
        buffer.resize(bufSize);
        rc = GetAdaptersAddresses(AF_UNSPEC,
            GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST | GAA_FLAG_SKIP_DNS_SERVER,
            nullptr, reinterpret_cast<IP_ADAPTER_ADDRESSES*>(buffer.data()), &bufSize);
        if (rc != ERROR_BUFFER_OVERFLOW) break;
    }
    if (rc != NO_ERROR) return;

    for (auto* a = reinterpret_cast<IP_ADAPTER_ADDRESSES*>(buffer.data()); a != nullptr; a = a->Next) {
        if (a->OperStatus != IfOperStatusUp) continue;
        if (a->IfType == IF_TYPE_SOFTWARE_LOOPBACK) continue;
        const std::wstring_view friendly = a->FriendlyName ? std::wstring_view(a->FriendlyName) : std::wstring_view{};
        const std::wstring_view desc = a->Description ? std::wstring_view(a->Description) : std::wstring_view{};
        const bool isTun = ::isProxyTunAdapter(friendly, desc);
        bool tunHasIp = false;

        for (auto* u = a->FirstUnicastAddress; u != nullptr; u = u->Next) {
            if (!u->Address.lpSockaddr) continue;
            ProxyIpAddr addr{};
            if (u->Address.lpSockaddr->sa_family == AF_INET) {
                const auto* sin = reinterpret_cast<const sockaddr_in*>(u->Address.lpSockaddr);
                addr.family = AF_INET;
                std::memcpy(addr.ip, &sin->sin_addr, 4);
            } else if (u->Address.lpSockaddr->sa_family == AF_INET6) {
                const auto* sin6 = reinterpret_cast<const sockaddr_in6*>(u->Address.lpSockaddr);
                normalizePacketIp(true, reinterpret_cast<const unsigned char*>(&sin6->sin6_addr), addr.family, addr.ip);
            } else {
                continue;
            }
            if (isNormalizedNonRoutablePeer(addr.family, addr.ip)) continue;
            addUniqueIp(localIpsOut, addr);
            if (isTun) {
                addUniqueIp(tunIpsOut, addr);
                tunHasIp = true;
            }
        }
        if (isTun && tunHasIp) {
            std::wstring label = !friendly.empty() ? std::wstring(friendly) : std::wstring(desc);
            if (!label.empty() && std::find(tunNamesOut.begin(), tunNamesOut.end(), label) == tunNamesOut.end()) {
                tunNamesOut.push_back(std::move(label));
            }
        }
    }
}

std::wstring readRegSz(HKEY root, const wchar_t* subkey, const wchar_t* valueName) {
    DWORD size = 0;
    if (RegGetValueW(root, subkey, valueName, RRF_RT_REG_SZ, nullptr, nullptr, &size) != ERROR_SUCCESS || size < sizeof(wchar_t)) {
        return {};
    }
    std::wstring out(size / sizeof(wchar_t), L'\0');
    if (RegGetValueW(root, subkey, valueName, RRF_RT_REG_SZ, nullptr, out.data(), &size) != ERROR_SUCCESS) {
        return {};
    }
    while (!out.empty() && out.back() == L'\0') out.pop_back();
    return out;
}

std::optional<ProxyTarget> parseHostPortStrict(std::wstring_view text) {
    text = fsutil::trimWide(text);
    if (text.empty()) return std::nullopt;
    for (wchar_t c : text) {
        if (c <= 0x20 || c == 0x7F || c == L'@' || c == L'/' || c == L'?' || c == L'#' || c == L'\\') {
            return std::nullopt;
        }
    }
    std::wstring_view hostPart;
    std::wstring_view portPart;
    if (text.front() == L'[') {
        const size_t close = text.find(L']');
        if (close == std::wstring_view::npos || close <= 1) return std::nullopt;
        hostPart = text.substr(1, close - 1);
        const auto tail = text.substr(close + 1);
        if (tail.size() < 2 || tail.front() != L':') return std::nullopt;
        portPart = tail.substr(1);
    } else {
        const size_t colon = text.find(L':');
        if (colon == std::wstring_view::npos || colon == 0) return std::nullopt;
        if (text.find(L':', colon + 1) != std::wstring_view::npos) return std::nullopt;
        hostPart = text.substr(0, colon);
        portPart = text.substr(colon + 1);
    }
    if (hostPart.empty() || portPart.empty() || portPart.size() > 5) return std::nullopt;
    unsigned port = 0;
    for (wchar_t c : portPart) {
        if (c < L'0' || c > L'9') return std::nullopt;
        port = port * 10 + unsigned(c - L'0');
    }
    if (port == 0 || port > 65535) return std::nullopt;
    return ProxyTarget{std::wstring(hostPart), uint16_t(port)};
}

std::wstring formatHostPort(const ProxyTarget& t) {
    if (t.host.find(L':') != std::wstring::npos) {
        return L"[" + t.host + L"]:" + std::to_wstring(t.port);
    }
    return t.host + L":" + std::to_wstring(t.port);
}

std::wstring exeDisplayStem(const std::wstring& path) {
    auto name = appName(path);
    if (name.size() > 4 && fsutil::asciiLower(std::wstring_view(name).substr(name.size() - 4)) == L".exe") {
        name.resize(name.size() - 4);
    }
    return name;
}

std::wstring friendlyProxyDisplayName(const std::wstring& path) {
    const std::wstring stem = exeDisplayStem(path);
    const std::wstring low = fsutil::asciiLower(stem);
    if (low == L"flclashcore" || low == L"flclash") return L"FlClash";
    if (low == L"verge-mihomo" || low == L"verge-mihomo-alpha" || low == L"clash-verge" || low == L"clash-verge-rev")
        return L"Clash Verge";
    if (low == L"mihomo-party" || low == L"clash-party") return L"Mihomo Party";
    if (low == L"clash-nyanpasu") return L"Clash Nyanpasu";
    if (low == L"mihomo" || low == L"mihomo-alpha") return L"Mihomo";
    if (low == L"clash" || low == L"clash-meta" || low == L"clash-meta-alpha" ||
        low == L"clash-win64" || low == L"clash-win32" || low == L"clash-for-windows") return L"Clash";
    if (low == L"clash-rs") return L"Clash RS";
    if (low == L"sing-box" || low == L"sing-box-core") return L"sing-box";
    if (low == L"xray") return L"Xray";
    if (low == L"v2ray" || low == L"v2rayn") return L"V2Ray";
    if (low == L"nekobox_core" || low == L"nekobox") return L"NekoBox";
    if (low == L"nekoray_core" || low == L"nekoray") return L"NekoRay";
    if (low == L"hiddifycli" || low == L"hiddify-core" || low == L"hiddify") return L"Hiddify";
    if (low == L"hysteria" || low == L"hysteria2") return L"Hysteria";
    if (low == L"ss-local" || low == L"sslocal" || low == L"shadowsocks") return L"Shadowsocks";
    if (low == L"shadowsocksr") return L"ShadowsocksR";
    if (low == L"trojan" || low == L"trojan-go") return L"Trojan";
    if (low == L"privoxy") return L"Privoxy";
    if (low == L"gost") return L"GOST";
    return stem;
}

bool listenerMatchesTarget(const ListeningSocket& ls, const ProxyTarget& t,
                           const std::vector<ProxyIpAddr>& localIps) {
    if (ls.port != t.port) return false;
    if (fsutil::isLoopbackHost(t.host)) {
        return ls.wildcard || isNormalizedLoopback(ls.ip.family, ls.ip.ip);
    }
    const std::string utf8 = fsutil::wideToUtf8(t.host);
    IN_ADDR in4{};
    if (InetPtonA(AF_INET, utf8.c_str(), &in4) == 1) {
        ProxyIpAddr targetIp{AF_INET, {}};
        std::memcpy(targetIp.ip, &in4, 4);
        if (ls.wildcard) {
            return isNormalizedLoopback(AF_INET, targetIp.ip) ||
                   std::find(localIps.begin(), localIps.end(), targetIp) != localIps.end();
        }
        return ls.ip == targetIp;
    }
    IN6_ADDR in6{};
    if (InetPtonA(AF_INET6, utf8.c_str(), &in6) == 1) {
        ProxyIpAddr targetIp{};
        normalizePacketIp(true, reinterpret_cast<const unsigned char*>(&in6), targetIp.family, targetIp.ip);
        if (ls.wildcard) {
            return isNormalizedLoopback(targetIp.family, targetIp.ip) ||
                   std::find(localIps.begin(), localIps.end(), targetIp) != localIps.end();
        }
        return ls.ip == targetIp;
    }
    return false;
}

bool isCommonClashApiPort(uint16_t port) noexcept {
    static constexpr std::array<uint16_t, 6> kPorts{9090, 9097, 9091, 9099, 59090, 19090};
    return std::find(kPorts.begin(), kPorts.end(), port) != kPorts.end();
}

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
    if (!links.is_array()) sample.basis = Basis::destination;
    if (links.is_array()) {
        sample.links.reserve(links.size());
        for (const auto& item : links) {
            if (!item.is_object()) continue;
            const auto& m = field(item, "metadata");
            std::string proc = jsonText(m, "processPath");
            if (proc.empty()) proc = jsonText(m, "process");
            std::string destination = jsonText(m, "destinationIP");
            const auto& chainsField = field(item, "chains");
            // Only the terminal outbound is authoritative. Other entries are group names.
            const auto* terminal = chainsField.is_array() && !chainsField.empty()
                ? chainsField.front().get_ptr<const std::string*>() : nullptr;
            bool external;
            if (terminal && terminal->find_first_not_of(" \t\r\n") != std::string::npos) {
                external = proxiedChain({*terminal});
            } else {
                sample.basis = Basis::destination;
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

bool ProxyMatchRules::isExcludedPid(uint32_t pid) const noexcept {
    if (pid == 0) return false;
    for (uint32_t ex : excludedPids) {
        if (ex == pid) return true;
    }
    return false;
}

bool ProxyMatchRules::matchesPacket(bool ipv6, const unsigned char* daddr, const unsigned char* saddr,
                                    uint16_t dport, uint16_t sport) const noexcept {
    if (!active || !daddr || !saddr) return false;
    // Most packets are not directed at a proxy. Reject unmatched ports before IP normalization.
    if (tunIps.empty() && std::none_of(endpoints.begin(),endpoints.end(),[&](const auto& ep){
        return ep.port==dport || ep.port==sport;
    })) return false;
    uint8_t dFam = 0, sFam = 0;
    unsigned char dIp[16]{}, sIp[16]{};
    normalizePacketIp(ipv6, daddr, dFam, dIp);
    normalizePacketIp(ipv6, saddr, sFam, sIp);

    auto isLocalHostIp = [&](uint8_t fam, const unsigned char* ip) noexcept -> bool {
        if (isNormalizedLoopback(fam, ip)) return true;
        for (const auto& local : localMachineIps) {
            if (sameNormalizedIp(fam, ip, local.family, local.ip)) return true;
        }
        return false;
    };

    auto matchesEndpoint = [&](uint8_t fam, const unsigned char* ip, uint16_t port) noexcept -> bool {
        if (port == 0) return false;
        for (const auto& ep : endpoints) {
            if (ep.port != port) continue;
            if (ep.family == 0) {
                if (isNormalizedLoopback(fam, ip)) return true;
            } else if (ep.wildcardLocal) {
                if (ep.family == AF_INET6) {
                    // Dual-stack wildcard listener (::) can serve both IPv6 and IPv4 local targets.
                    if (isLocalHostIp(fam, ip)) return true;
                } else if (ep.family == fam && isLocalHostIp(fam, ip)) {
                    return true;
                }
            } else if (sameNormalizedIp(fam, ip, ep.family, ep.ip)) {
                return true;
            }
        }
        return false;
    };

    if (matchesEndpoint(dFam, dIp, dport) || matchesEndpoint(sFam, sIp, sport)) {
        return true;
    }

    if (!tunIps.empty()) {
        for (const auto& tun : tunIps) {
            if (sameNormalizedIp(sFam, sIp, tun.family, tun.ip)) {
                return !isNormalizedNonRoutablePeer(dFam, dIp);
            }
            if (sameNormalizedIp(dFam, dIp, tun.family, tun.ip)) {
                return !isNormalizedNonRoutablePeer(sFam, sIp);
            }
        }
    }
    return false;
}

std::optional<ProxyTarget> parseProxyTargetEndpoint(std::wstring_view raw) {
    raw = fsutil::trimWide(raw);
    if (raw.empty()) return std::nullopt;
    const std::wstring lower = fsutil::asciiLower(raw);
    if (lower.starts_with(L"\\\\.\\pipe\\")) return std::nullopt;

    std::wstring_view body = raw;
    const size_t schemePos = lower.find(L"://");
    if (schemePos != std::wstring::npos) {
        const std::wstring_view scheme = std::wstring_view(lower).substr(0, schemePos);
        if (scheme != L"proxy" && scheme != L"socks" && scheme != L"socks5" && scheme != L"socks4") {
            return std::nullopt;
        }
        body = raw.substr(schemePos + 3);
        while (!body.empty() && body.back() == L'/') body.remove_suffix(1);
    }
    return parseHostPortStrict(body);
}

std::vector<ProxyTarget> parseWindowsProxyServerString(std::wstring_view raw) {
    std::vector<ProxyTarget> out;
    raw = fsutil::trimWide(raw);
    if (raw.empty()) return out;

    size_t pos = 0;
    while (pos <= raw.size()) {
        size_t end = raw.find_first_of(L"; \t\r\n", pos);
        if (end == std::wstring_view::npos) end = raw.size();
        std::wstring_view token = fsutil::trimWide(raw.substr(pos, end - pos));
        pos = (end == raw.size()) ? (raw.size() + 1) : (end + 1);
        if (token.empty()) continue;

        const size_t eq = token.find(L'=');
        if (eq != std::wstring_view::npos) {
            token = fsutil::trimWide(token.substr(eq + 1));
        }
        const std::wstring low = fsutil::asciiLower(token);
        const size_t schemePos = low.find(L"://");
        if (schemePos != std::wstring::npos) {
            const std::wstring_view scheme = std::wstring_view(low).substr(0, schemePos);
            if (scheme == L"http" || scheme == L"https" || scheme == L"socks" ||
                scheme == L"socks4" || scheme == L"socks5" || scheme == L"proxy") {
                token = token.substr(schemePos + 3);
            } else {
                continue;
            }
        }
        const size_t slash = token.find_first_of(L"/?#");
        if (slash != std::wstring_view::npos) {
            token = token.substr(0, slash);
        }
        if (auto parsed = parseHostPortStrict(token)) {
            const std::wstring hostLow = fsutil::asciiLower(parsed->host);
            const bool dup = std::any_of(out.begin(), out.end(), [&](const ProxyTarget& existing) {
                return existing.port == parsed->port && fsutil::asciiLower(existing.host) == hostLow;
            });
            if (!dup) out.push_back(std::move(*parsed));
        }
    }
    return out;
}

bool isProxyPipeCandidateName(std::wstring_view pipeName) {
    pipeName = fsutil::trimWide(pipeName);
    if (pipeName.empty()) return false;
    std::wstring low = fsutil::asciiLower(pipeName);
    if (low.starts_with(L"\\\\.\\pipe\\")) {
        low.erase(0, 9);
    }
    if (low.empty()) return false;
    if (low == L"clash-verge-service" ||
        low.ends_with(L"-service") || low.ends_with(L"_service") ||
        low.ends_with(L"-helper") || low.ends_with(L"_helper")) {
        return false;
    }
    return low.starts_with(L"verge-mihomo-") ||
           low.starts_with(L"mihomo-") ||
           low.starts_with(L"clash-nyanpasu") ||
           low.starts_with(L"nyanpasu-") ||
           low.starts_with(L"clash-party") ||
           low.starts_with(L"clash-");
}

bool isProxyTunAdapter(std::wstring_view friendlyName, std::wstring_view description) {
    const std::wstring name = fsutil::asciiLower(fsutil::trimWide(friendlyName));
    const std::wstring desc = fsutil::asciiLower(fsutil::trimWide(description));
    if (name.empty() && desc.empty()) return false;

    auto containsAny = [](std::wstring_view text, const auto& needles) {
        for (std::wstring_view n : needles) {
            if (text.find(n) != std::wstring_view::npos) return true;
        }
        return false;
    };

    static constexpr std::array<std::wstring_view, 17> kExcludedKeywords{
        L"vmware", L"vmnet", L"virtualbox", L"vbox", L"hyper-v", L"vethernet",
        L"wsl", L"docker", L"bluetooth", L"npcap", L"loopback", L"teredo",
        L"isatap", L"6to4", L"kernel debug", L"wan miniport", L"ras async",
    };
    if (containsAny(name, kExcludedKeywords) || containsAny(desc, kExcludedKeywords)) {
        return false;
    }

    static constexpr std::array<std::wstring_view, 14> kTunDescKeywords{
        L"wintun", L"wireguard", L"tap-windows", L"openvpn", L"sing-tun",
        L"sing-box", L"mihomo", L"flclash", L"clash", L"nekobox",
        L"hiddify", L"tailscale", L"tun2socks", L"tun adapter",
    };
    if (containsAny(desc, kTunDescKeywords)) return true;

    static constexpr std::array<std::wstring_view, 11> kTunNameKeywords{
        L"flclash", L"mihomo", L"clash", L"sing-box", L"sing-tun",
        L"nekobox", L"hiddify", L"wintun", L"wireguard", L"utun", L"tun2socks",
    };
    if (containsAny(name, kTunNameKeywords)) return true;
    if (name == L"meta" || name == L"tun" ||
        (name.size() >= 4 && name.starts_with(L"tun") && name[3] >= L'0' && name[3] <= L'9') ||
        (name.size() >= 3 && name.starts_with(L"wg") && name[2] >= L'0' && name[2] <= L'9')) {
        return true;
    }
    return false;
}

namespace {

ProxyEnvironmentSummary inspectProxyEnvironmentInternal(std::vector<HttpEndpoint>* clashHttpCandidatesOut) {
    if (clashHttpCandidatesOut) clashHttpCandidatesOut->clear();
    ProxyEnvironmentSummary env{};
    addUniquePid(env.rules.excludedPids, GetCurrentProcessId());

    std::vector<std::wstring> tunNames;
    collectLocalAndTunIps(env.rules.localMachineIps, env.rules.tunIps, tunNames);
    env.hasTun = !env.rules.tunIps.empty();

    constexpr wchar_t kInternetSettings[] = L"Software\\Microsoft\\Windows\\CurrentVersion\\Internet Settings";
    DWORD proxyEnable = 0;
    DWORD proxyEnableSize = sizeof(proxyEnable);
    std::vector<ProxyTarget> sysProxies;
    if (RegGetValueW(HKEY_CURRENT_USER, kInternetSettings, L"ProxyEnable", RRF_RT_REG_DWORD,
                     nullptr, &proxyEnable, &proxyEnableSize) == ERROR_SUCCESS && proxyEnable != 0) {
        sysProxies = parseWindowsProxyServerString(readRegSz(HKEY_CURRENT_USER, kInternetSettings, L"ProxyServer"));
    }
    env.hasSystemProxy = !sysProxies.empty();

    std::optional<ProxyTarget> pacLocalHint;
    if (const std::wstring pacUrl = readRegSz(HKEY_CURRENT_USER, kInternetSettings, L"AutoConfigURL"); !pacUrl.empty()) {
        if (auto ep = parseHttpEndpoint(pacUrl)) {
            const std::wstring hostW = fsutil::utf8ToWide(ep->host);
            if (fsutil::isLoopbackHost(hostW)) {
                unsigned portNum = 0;
                auto res = std::from_chars(ep->port.data(), ep->port.data() + ep->port.size(), portNum);
                if (res.ec == std::errc{} && portNum > 0 && portNum <= 65535) {
                    pacLocalHint = ProxyTarget{hostW, uint16_t(portNum)};
                }
            }
        }
    }

    const auto listeners = queryListeningTcpSockets();
    std::unordered_map<DWORD, std::wstring> pidPaths;
    auto pathForPid = [&](DWORD pid) -> const std::wstring& {
        auto it = pidPaths.find(pid);
        if (it == pidPaths.end()) {
            it = pidPaths.emplace(pid, process(pid).path).first;
        }
        return it->second;
    };

    std::unordered_set<DWORD> proxyOwnerPids;
    std::wstring primaryCoreName;
    std::wstring primaryEndpointText;
    std::unordered_set<uint16_t> sysProxyPorts;

    for (const auto& sp : sysProxies) {
        sysProxyPorts.insert(sp.port);
        if (primaryEndpointText.empty()) primaryEndpointText = formatHostPort(sp);
        appendRulesForHostPort(sp.host, sp.port, env.rules.endpoints);
        for (const auto& ls : listeners) {
            if (!listenerMatchesTarget(ls, sp, env.rules.localMachineIps)) continue;
            if (ls.pid == GetCurrentProcessId() || ls.pid == 4) continue;
            proxyOwnerPids.insert(ls.pid);
            addUniquePid(env.rules.excludedPids, ls.pid);
            const auto& path = pathForPid(ls.pid);
            if (!path.empty() && primaryCoreName.empty()) {
                primaryCoreName = friendlyProxyDisplayName(path);
            }
        }
    }

    if (pacLocalHint) {
        for (const auto& ls : listeners) {
            if (!listenerMatchesTarget(ls, *pacLocalHint, env.rules.localMachineIps)) continue;
            if (ls.pid == GetCurrentProcessId() || ls.pid == 4) continue;
            proxyOwnerPids.insert(ls.pid);
            addUniquePid(env.rules.excludedPids, ls.pid);
            const auto& path = pathForPid(ls.pid);
            if (!path.empty() && primaryCoreName.empty()) {
                primaryCoreName = friendlyProxyDisplayName(path);
            }
        }
    }

    for (const auto& ls : listeners) {
        if (ls.pid == GetCurrentProcessId() || ls.pid == 4) continue;
        const auto& path = pathForPid(ls.pid);
        const bool knownCore = !path.empty() && isProxyCoreProcess(path);
        const bool isOwner = proxyOwnerPids.contains(ls.pid);
        if (!knownCore && !isOwner) {
            if (!path.empty() && engine(path)) addUniquePid(env.rules.excludedPids, ls.pid);
            continue;
        }
        env.hasProxyCore = true;
        addUniquePid(env.rules.excludedPids, ls.pid);
        if (primaryCoreName.empty() && !path.empty()) {
            primaryCoreName = friendlyProxyDisplayName(path);
        }

        const bool isLoop = ls.wildcard || isNormalizedLoopback(ls.ip.family, ls.ip.ip);
        if (clashHttpCandidatesOut && isLoop && isCommonClashApiPort(ls.port) && !sysProxyPorts.contains(ls.port)) {
            const std::string host = (ls.ip.family == AF_INET6 && !ls.wildcard) ? "::1" : "127.0.0.1";
            const std::string portStr = std::to_string(ls.port);
            const std::string hostHeader = (host == "::1") ? ("[::1]:" + portStr) : (host + ":" + portStr);
            const bool dup = std::any_of(clashHttpCandidatesOut->begin(), clashHttpCandidatesOut->end(),
                [&](const HttpEndpoint& ep) { return ep.host == host && ep.port == portStr; });
            if (!dup) clashHttpCandidatesOut->push_back(HttpEndpoint{host, portStr, hostHeader, "/connections"});
            continue;
        }

        if (ls.port == 53) continue; // Skip local DNS listeners when auto-matching proxy data ports.
        ProxyEndpointRule r{};
        r.port = ls.port;
        r.family = ls.ip.family;
        r.wildcardLocal = ls.wildcard;
        std::memcpy(r.ip, ls.ip.ip, sizeof(r.ip));
        addUniqueEndpointRule(env.rules.endpoints, r);

        if (primaryEndpointText.empty()) {
            if (ls.wildcard) {
                primaryEndpointText = L"127.0.0.1:" + std::to_wstring(ls.port);
            } else {
                char ipBuf[INET6_ADDRSTRLEN]{};
                if (InetNtopA(ls.ip.family, ls.ip.ip, ipBuf, sizeof(ipBuf))) {
                    const std::wstring ipW = fsutil::utf8ToWide(ipBuf);
                    primaryEndpointText = (ls.ip.family == AF_INET6)
                        ? (L"[" + ipW + L"]:" + std::to_wstring(ls.port))
                        : (ipW + L":" + std::to_wstring(ls.port));
                }
            }
        }
    }

    env.rules.active = !env.rules.endpoints.empty() || !env.rules.tunIps.empty();

    if (!primaryCoreName.empty()) {
        env.label = primaryCoreName;
    } else if (!primaryEndpointText.empty()) {
        env.label = primaryEndpointText;
    } else if (env.hasTun) {
        env.label = tunNames.empty() ? L"TUN" : tunNames.front();
    }
    return env;
}

ProxyMatchRules buildManualTargetRules(const ProxyTarget& target) {
    ProxyMatchRules rules{};
    addUniquePid(rules.excludedPids, GetCurrentProcessId());
    std::vector<ProxyIpAddr> unusedTunIps;
    std::vector<std::wstring> unusedTunNames;
    collectLocalAndTunIps(rules.localMachineIps, unusedTunIps, unusedTunNames);
    if (!appendRulesForHostPort(target.host, target.port, rules.endpoints)) {
        return rules;
    }
    const auto listeners = queryListeningTcpSockets();
    for (const auto& ls : listeners) {
        if (listenerMatchesTarget(ls, target, rules.localMachineIps) && ls.pid != 4) {
            addUniquePid(rules.excludedPids, ls.pid);
        }
    }
    rules.active = !rules.endpoints.empty();
    return rules;
}

} // namespace

ProxyEnvironmentSummary inspectLocalProxyEnvironment() {
    return inspectProxyEnvironmentInternal(nullptr);
}

struct Collector::Impl {
    bool global{};
    CollectorOptions options{};
    std::wstring pipe;
    std::optional<HttpEndpoint> discoveredHttpApi;
    std::wstring discoveredApiLabel;
    ULONGLONG lastApiProbeAt{};
    ULONGLONG lastEnvScanAt{};
    bool lastApiProbeSaw401{};
    ProxyEnvironmentSummary cachedEnv{};
    std::vector<HttpEndpoint> cachedHttpCandidates;
    Counter counter;
    std::unordered_map<DWORD, CachedIdentity> pidCache;
    std::shared_ptr<KernelEtwHub> etw;
    EtwLossCounts etwLoss;
    bool ownsProxyEtwRules{};
    Basis etwBasis{Basis::port};
    Tick tail{};

    Tick finishEtw(uint64_t end, bool stopSession) {
        if (!etw) return {};
        auto pending = etw->take(global, global ? Basis::global : etwBasis, end, stopSession);
        if (ownsProxyEtwRules) etw->clearProxyRules();
        ownsProxyEtwRules = false;
        etwLoss = {};
        etw.reset();
        return pending;
    }

    Tick readEtw(Basis basis, std::wstring status) {
        etwBasis = basis;
        auto tick = etw->take(global, basis);
        ULONG events{}, buffers{};
        const bool known = etw->queryLoss(events, buffers);
        tick.coverageComplete = known && etwLoss.observe(events, buffers);
        tick.timeouts = timeouts;
        if (global) {
            if (!known) status = L"Windows 全机 · 无法读取 ETW 丢失统计";
            else if (events || buffers) status = L"Windows 全机 · ETW 丢失 " + std::to_wstring(events) +
                L" 个事件 / " + std::to_wstring(buffers) + L" 个缓冲区";
        } else if (known && (events || buffers)) {
            status += L"（ETW 丢失 " + std::to_wstring(events) + L"）";
        }
        tick.status = std::move(status);
        return tick;
    }

    ULONGLONG idleDelay{kEnvRefreshMs};
    unsigned timeouts{};
    void observeError(std::wstring_view text) {
        if (text.find(L"超时")!=std::wstring_view::npos) ++timeouts;
    }
    Tick apiTick(const Snapshot& snapshot,const std::wstring& label) {
        Owners owners{pidCache};
        Bytes external;
        auto bytes = counter.update(snapshot,[&](const Link& l){return owners.resolve(l);},&external);
        idleDelay=kEnvRefreshMs;
        return {std::move(bytes),label,true,external,true,0,snapshot.basis,timeouts};
    }
    void clearProxyEtwState() {
        if (!global && etw) tail = finishEtw(etwUtcNowMs(), false);
    }

    ~Impl() {
        if (!global && ownsProxyEtwRules && etw) {
            etw->clearProxyRules();
        }
    }
};

Collector::Collector(bool global, CollectorOptions options)
    : p_(new Impl{global, std::move(options), {}, std::nullopt, {}, 0, 0, false, {}, {}, {}, {}, {}, {}, false}) {}

Collector::~Collector() { delete p_; }

Tick Collector::takeTail() {
    return std::exchange(p_->tail, {});
}

Tick Collector::finish(uint64_t stopMs, bool stopSession) {
    return p_->finishEtw(stopMs, stopSession);
}

void Collector::updateOptions(const CollectorOptions& options) {
    if (options.clash.endpoint != p_->options.clash.endpoint ||
        options.clash.secret != p_->options.clash.secret) {
        p_->pipe.clear();
        p_->discoveredHttpApi.reset();
        p_->discoveredApiLabel.clear();
        p_->lastApiProbeAt = 0;
        p_->lastEnvScanAt = 0;
        p_->idleDelay = kEnvRefreshMs;
        p_->lastApiProbeSaw401 = false;
        p_->counter = {};
        if (!p_->global) p_->clearProxyEtwState();
    }
    p_->options = options;
    if (p_->global && p_->etw) {
        p_->etw->excludeLoopback.store(p_->options.excludeLoopback, std::memory_order_relaxed);
    }
}

Tick Collector::poll() {
    try {
        if (!p_->global) {
            const std::wstring_view endpoint = fsutil::trimWide(p_->options.clash.endpoint);

            // 1. Explicit manual configuration
            if (!endpoint.empty()) {
                if (auto target = parseProxyTargetEndpoint(endpoint)) {
                    const ULONGLONG now = GetTickCount64();
                    if (!p_->ownsProxyEtwRules || now - p_->lastEnvScanAt >= kEnvRefreshMs) {
                        p_->lastEnvScanAt = now;
                        auto rules = std::make_shared<ProxyMatchRules>(buildManualTargetRules(*target));
                        if (!rules->active) {
                            p_->clearProxyEtwState();
                            return {{}, L"无法解析代理地址：" + formatHostPort(*target), false, {}};
                        }
                        if (!p_->etw) {
                            std::wstring err;
                            bool denied = false;
                            p_->etw = KernelEtwHub::acquire(p_->options.excludeLoopback, false, err, &denied);
                            if (!p_->etw) {
                                return {{}, denied
                                    ? (L"匹配 " + formatHostPort(*target) + L" 需要以管理员身份运行")
                                    : std::move(err), false, {}};
                            }
                            p_->etwLoss = {};
                            p_->etw->begin(false);
                        }
                        p_->etw->setProxyRules(std::move(rules));
                        p_->ownsProxyEtwRules = true;
                    }
                    if (const ULONG stopped = p_->etw->stopped.load(std::memory_order_acquire)) {
                        p_->clearProxyEtwState();
                        return {{}, L"代理采集会话已停止：" + std::to_wstring(stopped), false, {}};
                    }
                    return p_->readEtw(Basis::port, formatHostPort(*target));
                }

                // Explicit Clash/Mihomo pipe or HTTP API (or invalid scheme error)
                p_->clearProxyEtwState();
                std::wstring apiLabel;
                auto res = readExplicitClashApi(endpoint, p_->options.clash.secret, apiLabel);
                if (!res) {
                    p_->observeError(res.error);
                    p_->counter = {};
                    p_->pidCache.clear();
                    return {{}, std::move(res.error), false, {},false,0,Basis::none,p_->timeouts};
                }
                return p_->apiTick(*res.value, std::move(apiLabel));
            }

            // 2. Auto mode: try active Clash/Mihomo API first (zero-elevation compatible), then universal ETW proxy matching
            if (!p_->pipe.empty()) {
                auto raw = readFromPipe(p_->pipe, p_->options.clash.secret);
                if (!raw) p_->observeError(raw.error);
                if (raw) {
                    auto snap = parseProxyHttpResponse(*raw.value);
                    if (snap) {
                        return p_->apiTick(*snap.value, p_->discoveredApiLabel);
                    }
                }
                p_->pipe.clear();
                p_->discoveredApiLabel.clear();
                p_->counter = {};
            } else if (p_->discoveredHttpApi) {
                auto raw = readFromTcp(*p_->discoveredHttpApi, p_->options.clash.secret);
                if (!raw) p_->observeError(raw.error);
                if (raw) {
                    auto snap = parseProxyHttpResponse(*raw.value);
                    if (snap) {
                        return p_->apiTick(*snap.value, p_->discoveredApiLabel);
                    }
                }
                p_->discoveredHttpApi.reset();
                p_->discoveredApiLabel.clear();
                p_->counter = {};
            }

            const ULONGLONG now = GetTickCount64();
            bool envRefreshed = false;
            if (p_->lastEnvScanAt == 0 || now - p_->lastEnvScanAt >= p_->idleDelay) {
                p_->lastEnvScanAt = now;
                p_->cachedEnv = inspectProxyEnvironmentInternal(&p_->cachedHttpCandidates);
                p_->idleDelay = p_->cachedEnv.rules.active || !p_->cachedHttpCandidates.empty()
                    ? kEnvRefreshMs : std::min<ULONGLONG>(30000,p_->idleDelay*2);
                envRefreshed = true;
            }

            // Probe Clash/Mihomo API pipes and local proxy-owned Clash HTTP API ports periodically
            if (p_->lastApiProbeAt == 0 || now - p_->lastApiProbeAt >= std::max(p_->idleDelay,kApiReprobeMs) || (envRefreshed && !p_->cachedHttpCandidates.empty() && now-p_->lastApiProbeAt>=kApiReprobeMs)) {
                p_->lastApiProbeAt = now;
                p_->lastApiProbeSaw401 = false;

                for (const auto& candidatePipe : discoverCandidatePipes()) {
                    auto raw = readFromPipe(candidatePipe, p_->options.clash.secret, nullptr, kProbeTimeoutMs);
                    if (!raw) { p_->observeError(raw.error); continue; }
                    int httpStatus = 0;
                    auto snap = parseProxyHttpResponse(*raw.value, &httpStatus);
                    if (snap) {
                        p_->clearProxyEtwState();
                        p_->pipe = candidatePipe;
                        p_->discoveredApiLabel = friendlyPipeApiLabel(candidatePipe);
                        p_->counter = {};
                        return p_->apiTick(*snap.value, p_->discoveredApiLabel);
                    }
                    if (httpStatus == 401) p_->lastApiProbeSaw401 = true;
                }

                for (const auto& httpEp : p_->cachedHttpCandidates) {
                    auto raw = readFromTcp(httpEp, p_->options.clash.secret, kProbeTimeoutMs);
                    if (!raw) { p_->observeError(raw.error); continue; }
                    int httpStatus = 0;
                    auto snap = parseProxyHttpResponse(*raw.value, &httpStatus);
                    if (snap) {
                        p_->clearProxyEtwState();
                        p_->discoveredHttpApi = httpEp;
                        p_->discoveredApiLabel = !p_->cachedEnv.label.empty()
                            ? p_->cachedEnv.label
                            : fsutil::utf8ToWide(httpEp.hostHeader);
                        p_->counter = {};
                        return p_->apiTick(*snap.value, p_->discoveredApiLabel);
                    }
                    if (httpStatus == 401) p_->lastApiProbeSaw401 = true;
                }
            }

            // Universal ETW proxy traffic matching (FlClash, v2rayN, sing-box, Xray, NekoBox, Shadowsocks, TUN, custom proxies)
            if (p_->cachedEnv.rules.active) {
                if (!p_->etw) {
                    std::wstring err;
                    bool denied = false;
                    p_->etw = KernelEtwHub::acquire(p_->options.excludeLoopback, false, err, &denied);
                    if (!p_->etw) {
                        const std::wstring targetDesc = p_->cachedEnv.label.empty() ? L"代理软件" : p_->cachedEnv.label;
                        return {{}, denied
                            ? (L"已检测到 " + targetDesc + L"，通用代理采集需管理员权限（或配置 Clash API）")
                            : std::move(err), false, {}};
                    }
                    p_->etwLoss = {};
                    p_->etw->begin(false);
                    envRefreshed = true;
                }
                if (const ULONG stopped = p_->etw->stopped.load(std::memory_order_acquire)) {
                    p_->clearProxyEtwState();
                    return {{}, L"代理采集会话已停止：" + std::to_wstring(stopped), false, {}};
                }
                if (envRefreshed || !p_->ownsProxyEtwRules) {
                    p_->etw->setProxyRules(std::make_shared<ProxyMatchRules>(p_->cachedEnv.rules));
                    p_->ownsProxyEtwRules = true;
                }
                const auto& match = p_->cachedEnv.rules;
                const auto basis = match.tunIps.empty() ? Basis::port : match.endpoints.empty() ? Basis::tun : Basis::mixed;
                return p_->readEtw(basis, p_->cachedEnv.label.empty() ? L"代理流量" : p_->cachedEnv.label);
            }

            p_->clearProxyEtwState();
            if (p_->lastApiProbeSaw401) {
                return {{}, L"检测到代理控制接口但需要 Secret，请在设置中填写", false, {}};
            }
            return {{}, L"未检测到运行中的代理软件（支持系统代理、TUN 及 Clash API）", false, {},false,0,Basis::none,p_->timeouts};
        }

        // Global mode (Windows ETW TCP/UDP)
        if (!p_->etw) {
            std::wstring err;
            p_->etw = KernelEtwHub::acquire(p_->options.excludeLoopback, true, err);
            if (!p_->etw) {
                reset();
                return {{}, std::move(err), false, {}};
            }
            p_->etwLoss = {};
            p_->etw->begin(true);
        }
        if (const ULONG stopped = p_->etw->stopped.load(std::memory_order_acquire)) {
            p_->tail = p_->finishEtw(etwUtcNowMs(), false);
            reset();
            return {{}, L"Windows 采集会话已停止：" + std::to_wstring(stopped), false, {}};
        }
        return p_->readEtw(Basis::global, L"Windows 全机 · TCP / UDP");
    } catch (const std::exception&) {
        return {{}, L"采集暂不可用", false, {}};
    }
}

void Collector::reset() {
    p_->pipe.clear();
    p_->discoveredHttpApi.reset();
    p_->discoveredApiLabel.clear();
    p_->lastApiProbeAt = 0;
    p_->idleDelay = kEnvRefreshMs;
    p_->lastEnvScanAt = 0;
    p_->counter = {};
    p_->pidCache.clear();
    p_->etwLoss = {};
    if (p_->etw) p_->tail = p_->finishEtw(etwUtcNowMs(), false);
}
