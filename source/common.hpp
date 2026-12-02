#pragma once
#include <windows.h>
#include <cstdint>
#include <limits>
#include <string>
#include <string_view>

namespace fsutil {

inline std::wstring decodeBytesToWide(std::string_view s, UINT codePage, DWORD flags) {
    if (s.empty()) return {};
    const int srcLen = s.size() > size_t((std::numeric_limits<int>::max)())
        ? (std::numeric_limits<int>::max)()
        : int(s.size());
    const int len = MultiByteToWideChar(codePage, flags, s.data(), srcLen, nullptr, 0);
    if (len <= 0) return {};
    std::wstring out(size_t(len), L'\0');
    const int written = MultiByteToWideChar(codePage, flags, s.data(), srcLen, out.data(), len);
    if (written <= 0) return {};
    out.resize(size_t(written));
    return out;
}

inline std::wstring utf8ToWide(std::string_view s) {
    if (s.empty()) return {};
    if (auto out = decodeBytesToWide(s, CP_UTF8, MB_ERR_INVALID_CHARS); !out.empty()) return out;
    if (auto out = decodeBytesToWide(s, CP_UTF8, 0); !out.empty()) return out;
    return decodeBytesToWide(s, CP_ACP, 0);
}

inline std::string wideToUtf8(std::wstring_view text) {
    if (text.empty()) return {};
    const int srcLen = text.size() > size_t((std::numeric_limits<int>::max)())
        ? (std::numeric_limits<int>::max)()
        : int(text.size());
    DWORD flags = WC_ERR_INVALID_CHARS;
    int len = WideCharToMultiByte(CP_UTF8, flags, text.data(), srcLen, nullptr, 0, nullptr, nullptr);
    if (len <= 0) {
        flags = 0;
        len = WideCharToMultiByte(CP_UTF8, flags, text.data(), srcLen, nullptr, 0, nullptr, nullptr);
    }
    if (len <= 0) return {};
    std::string out(size_t(len), '\0');
    const int written = WideCharToMultiByte(CP_UTF8, flags, text.data(), srcLen, out.data(), len, nullptr, nullptr);
    if (written <= 0) return {};
    out.resize(size_t(written));
    return out;
}

inline std::wstring_view trimWide(std::wstring_view text) {
    auto isTrim = [](wchar_t c) noexcept {
        return c == L' ' || c == L'\t' || c == L'\r' || c == L'\n' || c == wchar_t(0xFEFF);
    };
    while (!text.empty() && isTrim(text.front())) text.remove_prefix(1);
    while (!text.empty() && isTrim(text.back())) text.remove_suffix(1);
    return text;
}

inline std::wstring asciiLower(std::wstring_view text) {
    std::wstring out;
    out.reserve(text.size());
    for (wchar_t c : text) {
        out.push_back((c >= L'A' && c <= L'Z') ? wchar_t(c - L'A' + L'a') : c);
    }
    return out;
}

inline std::string asciiLowerNarrow(std::string_view text) {
    std::string out;
    out.reserve(text.size());
    for (char c : text) {
        out.push_back((c >= 'A' && c <= 'Z') ? char(c - 'A' + 'a') : c);
    }
    return out;
}

inline std::wstring parentDirectory(std::wstring_view path) {
    auto isSep = [](wchar_t c) noexcept { return c == L'\\' || c == L'/'; };
    if (path.empty()) return {};
    while (path.size() > 1 && isSep(path.back())) {
        if (path.size() == 3 && path[1] == L':') break;
        if (path.size() == 7 && path[5] == L':' &&
            (path.starts_with(L"\\\\?\\") || path.starts_with(L"\\\\.\\"))) break;
        path.remove_suffix(1);
    }
    if (path.size() == 3 && path[1] == L':' && isSep(path[2])) return std::wstring(path);
    if (path.size() == 7 && path[5] == L':' && isSep(path[6]) &&
        (path.starts_with(L"\\\\?\\") || path.starts_with(L"\\\\.\\"))) return std::wstring(path);
    const size_t sep = path.find_last_of(L"\\/");
    if (sep == std::wstring_view::npos) return {};
    if (sep == 0) return std::wstring(path.substr(0, 1));
    if (sep == 2 && path[1] == L':') return std::wstring(path.substr(0, 3));
    if (sep == 6 && path[5] == L':' &&
        (path.starts_with(L"\\\\?\\") || path.starts_with(L"\\\\.\\"))) return std::wstring(path.substr(0, 7));
    size_t end = sep;
    while (end > 1 && isSep(path[end - 1])) {
        if (end == 3 && path[1] == L':') break;
        if (end == 7 && path[5] == L':' &&
            (path.starts_with(L"\\\\?\\") || path.starts_with(L"\\\\.\\"))) break;
        --end;
    }
    return std::wstring(path.substr(0, end));
}

inline std::wstring currentExecutablePath() {
    std::wstring path(512, L'\0');
    for (;;) {
        const DWORD size = GetModuleFileNameW(nullptr, path.data(), DWORD(path.size()));
        if (size == 0) return {};
        if (size < path.size()) {
            path.resize(size);
            return path;
        }
        if (path.size() >= 32768) return {};
        path.resize(path.size() * 2);
    }
}

inline bool isCurrentProcessElevated() {
    HANDLE token{};
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token)) return false;
    TOKEN_ELEVATION elevation{};
    DWORD size{};
    const bool elevated = GetTokenInformation(token, TokenElevation, &elevation, sizeof(elevation), &size) &&
        elevation.TokenIsElevated != 0;
    CloseHandle(token);
    return elevated;
}

inline bool isLoopbackHost(std::wstring_view host) {
    host = trimWide(host);
    if (host.empty()) return false;
    bool bracketed = false;
    if (host.front() == L'[' || host.back() == L']') {
        if (host.size() < 3 || host.front() != L'[' || host.back() != L']') return false;
        host.remove_prefix(1);
        host.remove_suffix(1);
        bracketed = true;
    }
    const auto lower = asciiLower(host);
    if (!bracketed && (lower == L"localhost" || lower == L"localhost.")) return true;

    auto isIpv4Loopback = [](std::wstring_view ip) noexcept -> bool {
        unsigned parts[4]{};
        int count = 0;
        size_t pos = 0;
        while (pos <= ip.size()) {
            if (count >= 4) return false;
            const size_t dot = ip.find(L'.', pos);
            const auto seg = dot == std::wstring_view::npos ? ip.substr(pos) : ip.substr(pos, dot - pos);
            if (seg.empty() || seg.size() > 3) return false;
            if (seg.size() > 1 && seg[0] == L'0') return false;
            unsigned val = 0;
            for (wchar_t c : seg) {
                if (c < L'0' || c > L'9') return false;
                val = val * 10 + unsigned(c - L'0');
            }
            if (val > 255) return false;
            parts[count++] = val;
            if (dot == std::wstring_view::npos) break;
            pos = dot + 1;
        }
        return count == 4 && parts[0] == 127;
    };

    if (!bracketed && isIpv4Loopback(lower)) return true;

    // Check IPv4-mapped IPv6 loopback (::ffff:127.x.y.z)
    if (lower.starts_with(L"::ffff:") && isIpv4Loopback(std::wstring_view(lower).substr(7))) return true;

    // Check IPv6 ::1 (compressed or expanded, e.g. ::1, 0:0:0:0:0:0:0:1, 0000:...:0001)
    if (lower == L"::1") return true;
    auto parseHexGroup = [](std::wstring_view g, unsigned& out) noexcept -> bool {
        if (g.empty() || g.size() > 4) return false;
        unsigned v = 0;
        for (wchar_t c : g) {
            unsigned d = 0;
            if (c >= L'0' && c <= L'9') d = unsigned(c - L'0');
            else if (c >= L'a' && c <= L'f') d = unsigned(c - L'a' + 10);
            else return false;
            v = (v << 4) | d;
        }
        out = v;
        return true;
    };
    const size_t dbl = lower.find(L"::");
    if (dbl != std::wstring::npos) {
        if (lower.find(L"::", dbl + 2) != std::wstring::npos) return false;
        const auto left = std::wstring_view(lower).substr(0, dbl);
        const auto right = std::wstring_view(lower).substr(dbl + 2);
        auto parseGroups = [&](std::wstring_view part, unsigned* arr, int& n) noexcept -> bool {
            n = 0;
            if (part.empty()) return true;
            size_t p = 0;
            while (p <= part.size()) {
                if (n >= 8) return false;
                const size_t c = part.find(L':', p);
                const auto seg = c == std::wstring_view::npos ? part.substr(p) : part.substr(p, c - p);
                if (!parseHexGroup(seg, arr[n++])) return false;
                if (c == std::wstring_view::npos) break;
                p = c + 1;
            }
            return true;
        };
        unsigned l[8]{}, r[8]{};
        int ln = 0, rn = 0;
        if (!parseGroups(left, l, ln) || !parseGroups(right, r, rn) || ln + rn >= 8) return false;
        unsigned full[8]{};
        for (int i = 0; i < ln; ++i) full[i] = l[i];
        for (int i = 0; i < rn; ++i) full[8 - rn + i] = r[i];
        bool isV6Loop = true;
        for (int i = 0; i < 7; ++i) if (full[i] != 0) isV6Loop = false;
        if (isV6Loop && full[7] == 1) return true;
        if (full[0] == 0 && full[1] == 0 && full[2] == 0 && full[3] == 0 &&
            full[4] == 0 && full[5] == 0xFFFF && (full[6] >> 8) == 127) return true;
        return false;
    }
    // Expanded IPv6 without "::"
    unsigned full[8]{};
    int n = 0;
    size_t p = 0;
    while (p <= lower.size()) {
        if (n >= 8) return false;
        const size_t c = lower.find(L':', p);
        const auto seg = c == std::wstring_view::npos ? std::wstring_view(lower).substr(p) : std::wstring_view(lower).substr(p, c - p);
        if (!parseHexGroup(seg, full[n++])) return false;
        if (c == std::wstring_view::npos) break;
        p = c + 1;
    }
    if (n != 8) return false;
    bool isV6Loop = true;
    for (int i = 0; i < 7; ++i) if (full[i] != 0) isV6Loop = false;
    if (isV6Loop && full[7] == 1) return true;
    if (full[0] == 0 && full[1] == 0 && full[2] == 0 && full[3] == 0 &&
        full[4] == 0 && full[5] == 0xFFFF && (full[6] >> 8) == 127) return true;
    return false;
}

} // namespace fsutil
