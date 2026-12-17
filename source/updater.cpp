#include "updater.hpp"
#include "common.hpp"

#include <windows.h>
#include <winhttp.h>
#include <bcrypt.h>
#include <shellapi.h>
#include <sddl.h>
#include <wincrypt.h>
#include <wintrust.h>
#include <softpub.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <cwctype>
#include <exception>
#include <iterator>
#include <thread>
#include <utility>
#include <limits>
#include <string_view>
#include <vector>

#include "vendor/json.hpp"

namespace {
using Json = nlohmann::json;

constexpr size_t kMaxResponseBytes = 2 * 1024 * 1024;
constexpr size_t kMaxErrorBodyBytes = 64 * 1024;
constexpr size_t kMaxReleaseNotesChars = 32 * 1024;
constexpr size_t kMaxUrlLength = 2048;
constexpr size_t kMaxPipeBytes = 4 * 1024 * 1024;
constexpr uint64_t kMaxPackageBytes = 64ULL * 1024ULL * 1024ULL;
constexpr uint64_t kMinExecutableBytes = 64ULL * 1024ULL;

bool ntSuccess(NTSTATUS status) { return status >= 0; }

template <class Fn>
bool loadProc(HMODULE mod, Fn& out, const char* name) {
    auto addr = GetProcAddress(mod, name);
    if (!addr) return false;
    static_assert(sizeof(out) == sizeof(addr));
    std::memcpy(&out, &addr, sizeof(out));
    return true;
}

struct WinHttpApi {
    HMODULE lib{nullptr};
    decltype(&::WinHttpOpen) open{};
    decltype(&::WinHttpConnect) connect{};
    decltype(&::WinHttpOpenRequest) openRequest{};
    decltype(&::WinHttpSetTimeouts) setTimeouts{};
    decltype(&::WinHttpSetOption) setOption{};
    decltype(&::WinHttpSetStatusCallback) setStatusCallback{};
    decltype(&::WinHttpAddRequestHeaders) addRequestHeaders{};
    decltype(&::WinHttpSendRequest) sendRequest{};
    decltype(&::WinHttpReceiveResponse) receiveResponse{};
    decltype(&::WinHttpQueryHeaders) queryHeaders{};
    decltype(&::WinHttpReadData) readData{};
    decltype(&::WinHttpCloseHandle) closeHandle{};
    bool ready{false};

    WinHttpApi() {
        lib = LoadLibraryExW(L"winhttp.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (!lib) return;
        ready =
            loadProc(lib, open, "WinHttpOpen") &&
            loadProc(lib, connect, "WinHttpConnect") &&
            loadProc(lib, openRequest, "WinHttpOpenRequest") &&
            loadProc(lib, setTimeouts, "WinHttpSetTimeouts") &&
            loadProc(lib, setOption, "WinHttpSetOption") &&
            loadProc(lib, setStatusCallback, "WinHttpSetStatusCallback") &&
            loadProc(lib, addRequestHeaders, "WinHttpAddRequestHeaders") &&
            loadProc(lib, sendRequest, "WinHttpSendRequest") &&
            loadProc(lib, receiveResponse, "WinHttpReceiveResponse") &&
            loadProc(lib, queryHeaders, "WinHttpQueryHeaders") &&
            loadProc(lib, readData, "WinHttpReadData") &&
            loadProc(lib, closeHandle, "WinHttpCloseHandle");
    }
};

const WinHttpApi& winHttpApi() {
    static const WinHttpApi api;
    return api;
}

struct BCryptApi {
    HMODULE lib{nullptr};
    decltype(&::BCryptOpenAlgorithmProvider) openAlgorithmProvider{};
    decltype(&::BCryptCloseAlgorithmProvider) closeAlgorithmProvider{};
    decltype(&::BCryptGetProperty) getProperty{};
    decltype(&::BCryptCreateHash) createHash{};
    decltype(&::BCryptDestroyHash) destroyHash{};
    decltype(&::BCryptHashData) hashData{};
    decltype(&::BCryptFinishHash) finishHash{};
    bool ready{false};

    BCryptApi() {
        lib = LoadLibraryExW(L"bcrypt.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (!lib) return;
        ready =
            loadProc(lib, openAlgorithmProvider, "BCryptOpenAlgorithmProvider") &&
            loadProc(lib, closeAlgorithmProvider, "BCryptCloseAlgorithmProvider") &&
            loadProc(lib, getProperty, "BCryptGetProperty") &&
            loadProc(lib, createHash, "BCryptCreateHash") &&
            loadProc(lib, destroyHash, "BCryptDestroyHash") &&
            loadProc(lib, hashData, "BCryptHashData") &&
            loadProc(lib, finishHash, "BCryptFinishHash");
    }
};

const BCryptApi& bcryptApi() {
    static const BCryptApi api;
    return api;
}

struct WinTrustApi {
    HMODULE wintrustLib{nullptr};
    HMODULE crypt32Lib{nullptr};
    decltype(&::WinVerifyTrust) winVerifyTrust{};
    decltype(&::CryptQueryObject) cryptQueryObject{};
    decltype(&::CryptMsgGetParam) cryptMsgGetParam{};
    decltype(&::CertFindCertificateInStore) certFindCertificateInStore{};
    decltype(&::CertGetNameStringW) certGetNameStringW{};
    decltype(&::CertFreeCertificateContext) certFreeCertificateContext{};
    decltype(&::CertCloseStore) certCloseStore{};
    decltype(&::CryptMsgClose) cryptMsgClose{};
    bool ready{false};
    bool cryptReady{false};

    WinTrustApi() {
        wintrustLib = LoadLibraryExW(L"wintrust.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (wintrustLib) {
            ready = loadProc(wintrustLib, winVerifyTrust, "WinVerifyTrust");
        }
        crypt32Lib = LoadLibraryExW(L"crypt32.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (crypt32Lib) {
            cryptReady =
                loadProc(crypt32Lib, cryptQueryObject, "CryptQueryObject") &&
                loadProc(crypt32Lib, cryptMsgGetParam, "CryptMsgGetParam") &&
                loadProc(crypt32Lib, certFindCertificateInStore, "CertFindCertificateInStore") &&
                loadProc(crypt32Lib, certGetNameStringW, "CertGetNameStringW") &&
                loadProc(crypt32Lib, certFreeCertificateContext, "CertFreeCertificateContext") &&
                loadProc(crypt32Lib, certCloseStore, "CertCloseStore") &&
                loadProc(crypt32Lib, cryptMsgClose, "CryptMsgClose");
        }
    }
};

const WinTrustApi& winTrustApi() {
    static const WinTrustApi api;
    return api;
}

using fsutil::asciiLower;
using fsutil::asciiLowerNarrow;
using fsutil::currentExecutablePath;
using fsutil::isLoopbackHost;
using fsutil::parentDirectory;
using fsutil::trimWide;
using fsutil::utf8ToWide;
using fsutil::wideToUtf8;

bool isAsciiDigit(wchar_t c) { return c >= L'0' && c <= L'9'; }
bool isAsciiAlpha(wchar_t c) { return (c >= L'A' && c <= L'Z') || (c >= L'a' && c <= L'z'); }
bool isAsciiAlnum(wchar_t c) { return isAsciiAlpha(c) || isAsciiDigit(c); }
bool isAsciiHex(wchar_t c) { return isAsciiDigit(c) || (c >= L'A' && c <= L'F') || (c >= L'a' && c <= L'f'); }

std::wstring formatLocalNow() {
    SYSTEMTIME st{};
    GetLocalTime(&st);
    wchar_t buf[32]{};
    swprintf_s(buf, L"%04u-%02u-%02u %02u:%02u:%02u",
        unsigned(st.wYear), unsigned(st.wMonth), unsigned(st.wDay),
        unsigned(st.wHour), unsigned(st.wMinute), unsigned(st.wSecond));
    return buf;
}

bool parseNonNegativeIntNoLeadingZero(std::wstring_view part, int& out) {
    if (part.empty()) return false;
    if (part.size() > 1 && part.front() == L'0') return false;
    int64_t val = 0;
    for (wchar_t c : part) {
        if (!isAsciiDigit(c)) return false;
        val = val * 10 + (c - L'0');
        if (val > std::numeric_limits<int>::max()) return false;
    }
    out = int(val);
    return true;
}

bool isAllDigits(std::wstring_view s) {
    if (s.empty()) return false;
    for (wchar_t c : s) {
        if (!isAsciiDigit(c)) return false;
    }
    return true;
}

bool isValidBuildMetadata(std::wstring_view meta) {
    if (meta.empty()) return false;
    size_t start = 0;
    while (start <= meta.size()) {
        const size_t dot = meta.find(L'.', start);
        const auto part = meta.substr(start, dot == std::wstring_view::npos ? meta.size() - start : dot - start);
        if (part.empty()) return false;
        for (wchar_t c : part) {
            if (!isAsciiAlnum(c) && c != L'-') return false;
        }
        if (dot == std::wstring_view::npos) break;
        start = dot + 1;
    }
    return true;
}

bool isValidHostName(std::wstring_view host) {
    if (host.empty() || host.size() > 253) return false;
    if (host.front() == L'[' && host.back() == L']') {
        const auto inner = host.substr(1, host.size() - 2);
        if (inner.empty() || inner.find(L':') == std::wstring_view::npos) return false;
        for (wchar_t c : inner) {
            if (!isAsciiHex(c) && c != L':' && c != L'.') return false;
        }
        return true;
    }
    if (host.front() == L'.' || host.back() == L'.' || host.front() == L'-' || host.back() == L'-') return false;
    bool hasAlnum = false;
    wchar_t prev = 0;
    for (wchar_t c : host) {
        if (isAsciiAlnum(c)) {
            hasAlnum = true;
        } else if (c == L'.') {
            if (prev == L'.' || prev == L'-') return false;
        } else if (c == L'-') {
            if (prev == L'.') return false;
        } else {
            return false;
        }
        prev = c;
    }
    return hasAlnum;
}

bool isValidGitHubOwner(std::wstring_view owner) {
    if (owner.empty() || owner.size() > 39) return false;
    if (owner.front() == L'-' || owner.back() == L'-') return false;
    wchar_t prev = 0;
    for (wchar_t c : owner) {
        if (!isAsciiAlnum(c) && c != L'-') return false;
        if (c == L'-' && prev == L'-') return false;
        prev = c;
    }
    return true;
}

bool isValidGitHubRepo(std::wstring_view repo) {
    if (repo.empty() || repo.size() > 100) return false;
    if (repo == L"." || repo == L"..") return false;
    for (wchar_t c : repo) {
        if (!isAsciiAlnum(c) && c != L'.' && c != L'-' && c != L'_') return false;
    }
    return true;
}

bool hasUnsafeUrlChars(std::wstring_view s) {
    for (wchar_t c : s) {
        if (c <= 0x20 || c == 0x7F || std::iswspace(c) || std::iswcntrl(c)) return true;
        if (c == L'"' || c == L'\'' || c == L'<' || c == L'>' || c == L'\\' || c == L'`' || c == L'|' || c == L'^') return true;
    }
    return false;
}

bool startsWithSchemeHttpOrHttps(std::wstring_view s) {
    if (s.size() >= 7 && asciiLower(s.substr(0, 7)) == L"http://") return true;
    if (s.size() >= 8 && asciiLower(s.substr(0, 8)) == L"https://") return true;
    return false;
}

struct ParsedHttpUrl {
    bool isHttps{};
    std::wstring host;
    uint16_t port{};
    std::wstring path;
    std::wstring extraInfo;
};

std::optional<ParsedHttpUrl> parseHttpUrl(std::wstring_view url) {
    if (url.empty() || url.size() > kMaxUrlLength || hasUnsafeUrlChars(url)) return std::nullopt;

    bool isHttps = false;
    uint16_t defaultPort = 80;
    size_t schemeLen = 0;
    if (url.size() >= 8 && asciiLower(url.substr(0, 8)) == L"https://") {
        isHttps = true;
        defaultPort = 443;
        schemeLen = 8;
    } else if (url.size() >= 7 && asciiLower(url.substr(0, 7)) == L"http://") {
        isHttps = false;
        defaultPort = 80;
        schemeLen = 7;
    } else {
        return std::nullopt;
    }

    const std::wstring_view rest = url.substr(schemeLen);
    const size_t authEnd = rest.find_first_of(L"/?#");
    const std::wstring_view authority = rest.substr(0, authEnd);
    const std::wstring_view tail = authEnd == std::wstring_view::npos ? std::wstring_view{} : rest.substr(authEnd);

    if (authority.empty()) return std::nullopt;
    if (authority.find(L'@') != std::wstring_view::npos) return std::nullopt;

    std::wstring_view hostView;
    std::wstring_view portView;
    if (authority.front() == L'[') {
        const size_t close = authority.find(L']');
        if (close == std::wstring_view::npos || close <= 1) return std::nullopt;
        hostView = authority.substr(0, close + 1);
        const auto after = authority.substr(close + 1);
        if (!after.empty()) {
            if (after.front() != L':' || after.size() == 1) return std::nullopt;
            portView = after.substr(1);
        }
    } else {
        const size_t colon = authority.find(L':');
        if (colon == std::wstring_view::npos) {
            hostView = authority;
        } else {
            if (authority.find(L':', colon + 1) != std::wstring_view::npos) return std::nullopt;
            hostView = authority.substr(0, colon);
            portView = authority.substr(colon + 1);
            if (portView.empty()) return std::nullopt;
        }
    }

    if (!isValidHostName(hostView)) return std::nullopt;

    uint16_t port = defaultPort;
    if (!portView.empty()) {
        if (portView.size() > 5) return std::nullopt;
        uint32_t acc = 0;
        for (wchar_t c : portView) {
            if (!isAsciiDigit(c)) return std::nullopt;
            acc = acc * 10 + uint32_t(c - L'0');
        }
        if (acc == 0 || acc > 65535) return std::nullopt;
        port = uint16_t(acc);
    }

    const size_t extraPos = tail.find_first_of(L"?#");
    const std::wstring_view pathView = extraPos == std::wstring_view::npos ? tail : tail.substr(0, extraPos);
    const std::wstring_view extraView = extraPos == std::wstring_view::npos ? std::wstring_view{} : tail.substr(extraPos);

    return ParsedHttpUrl{isHttps, std::wstring(hostView), port, std::wstring(pathView), std::wstring(extraView)};
}

std::wstring jsonString(const Json& obj, const char* key) {
    auto it = obj.find(key);
    if (it == obj.end() || !it->is_string()) return {};
    return utf8ToWide(it->get_ref<const std::string&>());
}

std::wstring normalizePublishedAt(std::wstring_view raw) {
    raw = trimWide(raw);
    if (raw.size() >= 11 &&
        isAsciiDigit(raw[0]) && isAsciiDigit(raw[1]) && isAsciiDigit(raw[2]) && isAsciiDigit(raw[3]) &&
        raw[4] == L'-' && isAsciiDigit(raw[5]) && isAsciiDigit(raw[6]) &&
        raw[7] == L'-' && isAsciiDigit(raw[8]) && isAsciiDigit(raw[9]) &&
        (raw[10] == L'T' || raw[10] == L't' || raw[10] == L' ')) {
        return std::wstring(raw.substr(0, 10));
    }
    return std::wstring(raw);
}

std::wstring normalizeReleaseNotes(std::wstring_view raw) {
    std::wstring out;
    out.reserve(std::min(raw.size(), kMaxReleaseNotesChars));
    for (size_t i = 0; i < raw.size(); ++i) {
        if (raw[i] == L'\r') {
            if (i + 1 < raw.size() && raw[i + 1] == L'\n') ++i;
            out.push_back(L'\n');
        } else {
            out.push_back(raw[i]);
        }
        if (out.size() >= kMaxReleaseNotesChars) {
            out.append(L"\n...");
            break;
        }
    }
    while (!out.empty() && (out.front() == L'\n' || out.front() == L' ' || out.front() == L'\t')) out.erase(out.begin());
    while (!out.empty() && (out.back() == L'\n' || out.back() == L' ' || out.back() == L'\t')) out.pop_back();
    return out;
}

bool endsWithInsensitive(std::wstring_view text, std::wstring_view suffix) {
    if (text.size() < suffix.size()) return false;
    return asciiLower(text.substr(text.size() - suffix.size())) == suffix;
}

int scoreWindowsAsset(std::wstring_view nameOrUrl) {
    const size_t qf = nameOrUrl.find_first_of(L"?#");
    if (qf != std::wstring_view::npos) {
        nameOrUrl = nameOrUrl.substr(0, qf);
    }
    const auto lower = asciiLower(nameOrUrl);
    if (endsWithInsensitive(lower, L".sha256") || endsWithInsensitive(lower, L".sha512") ||
        endsWithInsensitive(lower, L".sig") || endsWithInsensitive(lower, L".asc") ||
        endsWithInsensitive(lower, L".txt") || endsWithInsensitive(lower, L".md") ||
        endsWithInsensitive(lower, L".dmg") || endsWithInsensitive(lower, L".deb") ||
        endsWithInsensitive(lower, L".rpm") || endsWithInsensitive(lower, L".appimage") ||
        endsWithInsensitive(lower, L".tar.gz") || endsWithInsensitive(lower, L".tar.xz")) {
        return 0;
    }

    const bool hasX64 =
        lower.find(L"win64") != std::wstring::npos ||
        lower.find(L"x64") != std::wstring::npos ||
        lower.find(L"amd64") != std::wstring::npos ||
        lower.find(L"x86_64") != std::wstring::npos ||
        lower.find(L"x86-64") != std::wstring::npos;
    const bool hasWrongArch =
        lower.find(L"arm64") != std::wstring::npos ||
        lower.find(L"aarch64") != std::wstring::npos ||
        lower.find(L"x86") != std::wstring::npos ||
        lower.find(L"win32") != std::wstring::npos ||
        lower.find(L"ia32") != std::wstring::npos ||
        lower.find(L"i386") != std::wstring::npos ||
        lower.find(L"i686") != std::wstring::npos;
    if (hasWrongArch && !hasX64) {
        return 0;
    }

    int score = 0;
    if (endsWithInsensitive(lower, L".exe")) score = 90;
    else if (endsWithInsensitive(lower, L".msi")) score = 85;
    else if (endsWithInsensitive(lower, L".zip")) score = 70;
    else if (endsWithInsensitive(lower, L".7z")) score = 60;
    else return 0;

    if (lower.find(L"flowscope") != std::wstring::npos) score += 10;
    if (hasX64 || lower.find(L"windows") != std::wstring::npos) {
        score += 5;
    }
    return score;
}

std::wstring pickBestAssetUrl(const Json& root) {
    auto it = root.find("assets");
    if (it == root.end() || !it->is_array()) return {};
    int bestScore = 0;
    std::wstring bestUrl;
    for (const auto& asset : *it) {
        if (!asset.is_object()) continue;
        const auto url = std::wstring(trimWide(jsonString(asset, "browser_download_url")));
        if (!isSafeHttpUrl(url)) continue;
        auto name = jsonString(asset, "name");
        if (name.empty()) name = url;
        const int score = scoreWindowsAsset(name);
        if (score > bestScore) {
            bestScore = score;
            bestUrl = url;
        }
    }
    return bestUrl;
}

std::wstring formatWinHttpErrorMessage(DWORD code) {
    switch (code) {
    case ERROR_WINHTTP_TIMEOUT:
        return L"检查更新超时，请检查网络连接或代理设置";
    case ERROR_WINHTTP_NAME_NOT_RESOLVED:
        return L"无法解析更新服务器域名，请检查网络连接";
    case ERROR_WINHTTP_CANNOT_CONNECT:
        return L"无法连接到更新服务器，请检查网络或代理设置";
    case ERROR_WINHTTP_CONNECTION_ERROR:
        return L"与更新服务器的连接意外中断，请稍后重试";
    case ERROR_WINHTTP_SECURE_CERT_DATE_INVALID:
    case ERROR_WINHTTP_SECURE_CERT_CN_INVALID:
    case ERROR_WINHTTP_SECURE_INVALID_CA:
    case ERROR_WINHTTP_SECURE_CERT_REV_FAILED:
    case ERROR_WINHTTP_SECURE_FAILURE:
        return L"HTTPS 安全连接失败，请检查系统时间或证书设置";
    default:
        return L"网络请求失败，请检查网络连接或代理设置";
    }
}

struct WinHttpAsyncContext {
    HANDLE event{nullptr};
    HANDLE closedEvent{nullptr};
    std::atomic<int> refs{1};
    std::atomic<DWORD> lastStatus{0};
    std::atomic<DWORD> errorCode{0};
    std::atomic<DWORD> bytesRead{0};
    std::atomic<bool> failed{false};
    std::atomic<bool> closed{false};
    std::vector<char> readBuffer;

    WinHttpAsyncContext()
        : event(CreateEventW(nullptr, FALSE, FALSE, nullptr)),
          closedEvent(CreateEventW(nullptr, TRUE, FALSE, nullptr)),
          readBuffer(32768) {}

    ~WinHttpAsyncContext() {
        if (event) CloseHandle(event);
        if (closedEvent) CloseHandle(closedEvent);
    }

    WinHttpAsyncContext(const WinHttpAsyncContext&) = delete;
    WinHttpAsyncContext& operator=(const WinHttpAsyncContext&) = delete;

    void addRef() { refs.fetch_add(1, std::memory_order_relaxed); }
    void release() {
        if (refs.fetch_sub(1, std::memory_order_acq_rel) == 1) {
            delete this;
        }
    }
};

void CALLBACK winHttpStatusCallback(
    HINTERNET,
    DWORD_PTR dwContext,
    DWORD dwInternetStatus,
    LPVOID lpvStatusInformation,
    DWORD dwStatusInformationLength) {
    if (!dwContext) return;
    auto* ctx = reinterpret_cast<WinHttpAsyncContext*>(dwContext);
    switch (dwInternetStatus) {
    case WINHTTP_CALLBACK_STATUS_HANDLE_CLOSING:
        ctx->closed.store(true, std::memory_order_release);
        if (ctx->closedEvent) SetEvent(ctx->closedEvent);
        ctx->release();
        break;
    case WINHTTP_CALLBACK_STATUS_REQUEST_ERROR: {
        const auto* asyncResult = static_cast<const WINHTTP_ASYNC_RESULT*>(lpvStatusInformation);
        ctx->errorCode.store(asyncResult ? asyncResult->dwError : ERROR_WINHTTP_OPERATION_CANCELLED,
            std::memory_order_release);
        ctx->failed.store(true, std::memory_order_release);
        if (ctx->event) SetEvent(ctx->event);
        break;
    }
    case WINHTTP_CALLBACK_STATUS_SENDREQUEST_COMPLETE:
    case WINHTTP_CALLBACK_STATUS_HEADERS_AVAILABLE:
        ctx->lastStatus.store(dwInternetStatus, std::memory_order_release);
        if (ctx->event) SetEvent(ctx->event);
        break;
    case WINHTTP_CALLBACK_STATUS_READ_COMPLETE:
        ctx->bytesRead.store(dwStatusInformationLength, std::memory_order_release);
        ctx->lastStatus.store(dwInternetStatus, std::memory_order_release);
        if (ctx->event) SetEvent(ctx->event);
        break;
    default:
        break;
    }
}

enum class WaitOutcome {
    Completed,
    Cancelled,
    TimedOut,
    Failed
};

WaitOutcome waitForAsyncCompletion(
    WinHttpAsyncContext* ctx,
    DWORD expectedStatus,
    const std::atomic<bool>* cancel,
    ULONGLONG deadlineTick,
    DWORD& outError) {
    for (;;) {
        if (cancel && cancel->load(std::memory_order_acquire)) {
            outError = ERROR_WINHTTP_OPERATION_CANCELLED;
            return WaitOutcome::Cancelled;
        }
        const ULONGLONG now = GetTickCount64();
        if (now >= deadlineTick) {
            outError = ERROR_WINHTTP_TIMEOUT;
            return WaitOutcome::TimedOut;
        }
        const ULONGLONG remaining = deadlineTick - now;
        const DWORD waitSlice = DWORD(std::min<ULONGLONG>(remaining, 50));
        const DWORD waited = WaitForSingleObject(ctx->event, waitSlice);
        if (waited == WAIT_OBJECT_0) {
            if (ctx->failed.load(std::memory_order_acquire)) {
                outError = ctx->errorCode.load(std::memory_order_acquire);
                return outError == ERROR_WINHTTP_TIMEOUT ? WaitOutcome::TimedOut : WaitOutcome::Failed;
            }
            const DWORD actualStatus = ctx->lastStatus.load(std::memory_order_acquire);
            if (actualStatus != expectedStatus) {
                outError = ERROR_WINHTTP_INTERNAL_ERROR;
                return WaitOutcome::Failed;
            }
            return WaitOutcome::Completed;
        }
        if (waited != WAIT_TIMEOUT) {
            outError = GetLastError();
            return WaitOutcome::Failed;
        }
    }
}

std::wstring queryHeaderString(const WinHttpApi& api, HINTERNET hRequest, DWORD infoLevel, const wchar_t* customName = nullptr) {
    DWORD size = 0;
    api.queryHeaders(hRequest, infoLevel, customName ? customName : WINHTTP_HEADER_NAME_BY_INDEX,
        WINHTTP_NO_OUTPUT_BUFFER, &size, WINHTTP_NO_HEADER_INDEX);
    if (GetLastError() != ERROR_INSUFFICIENT_BUFFER || size == 0 || size > 4096) return {};
    std::wstring buf(size / sizeof(wchar_t), L'\0');
    if (!api.queryHeaders(hRequest, infoLevel, customName ? customName : WINHTTP_HEADER_NAME_BY_INDEX,
            buf.data(), &size, WINHTTP_NO_HEADER_INDEX)) {
        return {};
    }
    buf.resize(size / sizeof(wchar_t));
    while (!buf.empty() && buf.back() == L'\0') buf.pop_back();
    return std::wstring(trimWide(buf));
}

std::optional<uint64_t> parseUnsignedDecimal(std::wstring_view text) {
    text = trimWide(text);
    if (text.empty()) return std::nullopt;
    uint64_t value = 0;
    for (wchar_t c : text) {
        if (!isAsciiDigit(c)) return std::nullopt;
        const uint64_t digit = uint64_t(c - L'0');
        if (value > (std::numeric_limits<uint64_t>::max() - digit) / 10) return std::nullopt;
        value = value * 10 + digit;
    }
    return value;
}

std::wstring normalizeSha256Hex(std::wstring_view raw) {
    raw = trimWide(raw);
    if (raw.size() != 64) return {};
    std::wstring out;
    out.reserve(64);
    for (wchar_t c : raw) {
        if (!isAsciiHex(c)) return {};
        if (c >= L'A' && c <= L'F') out.push_back(wchar_t(c - L'A' + L'a'));
        else out.push_back(c);
    }
    return out;
}

struct FileHandle {
    HANDLE h{INVALID_HANDLE_VALUE};
    FileHandle() = default;
    explicit FileHandle(HANDLE handle) : h(handle) {}
    FileHandle(const FileHandle&) = delete;
    FileHandle& operator=(const FileHandle&) = delete;
    ~FileHandle() { close(); }
    bool valid() const { return h != INVALID_HANDLE_VALUE && h != nullptr; }
    void close() {
        if (valid()) {
            CloseHandle(h);
            h = INVALID_HANDLE_VALUE;
        }
    }
};

class Sha256Hasher {
    const BCryptApi* api_{nullptr};
    std::vector<BYTE> hashObject_;
    BCRYPT_ALG_HANDLE alg_{nullptr};
    BCRYPT_HASH_HANDLE hash_{nullptr};
    bool ok_{false};

public:
    Sha256Hasher() = default;
    Sha256Hasher(const Sha256Hasher&) = delete;
    Sha256Hasher& operator=(const Sha256Hasher&) = delete;

    ~Sha256Hasher() {
        if (api_ && api_->ready) {
            if (hash_) {
                api_->destroyHash(hash_);
                hash_ = nullptr;
            }
            if (alg_) {
                api_->closeAlgorithmProvider(alg_, 0);
                alg_ = nullptr;
            }
        }
    }

    bool init() {
        const auto& api = bcryptApi();
        if (!api.ready) return false;
        api_ = &api;
        if (!ntSuccess(api_->openAlgorithmProvider(&alg_, BCRYPT_SHA256_ALGORITHM, nullptr, 0))) return false;
        DWORD objLen = 0, cbData = 0;
        if (!ntSuccess(api_->getProperty(alg_, BCRYPT_OBJECT_LENGTH,
                reinterpret_cast<PUCHAR>(&objLen), sizeof(objLen), &cbData, 0)) || objLen == 0) {
            return false;
        }
        DWORD hashLen = 0;
        if (!ntSuccess(api_->getProperty(alg_, BCRYPT_HASH_LENGTH,
                reinterpret_cast<PUCHAR>(&hashLen), sizeof(hashLen), &cbData, 0)) || hashLen != 32) {
            return false;
        }
        hashObject_.assign(objLen, 0);
        if (!ntSuccess(api_->createHash(alg_, &hash_, hashObject_.data(), objLen, nullptr, 0, 0))) {
            return false;
        }
        ok_ = true;
        return true;
    }

    bool update(const void* data, size_t size) {
        if (!ok_ || !api_) return false;
        if (size == 0) return true;
        const auto* ptr = static_cast<const BYTE*>(data);
        size_t remaining = size;
        while (remaining > 0) {
            const ULONG chunk = ULONG(std::min<size_t>(remaining, 16ULL * 1024ULL * 1024ULL));
            if (!ntSuccess(api_->hashData(hash_, const_cast<PUCHAR>(ptr), chunk, 0))) {
                ok_ = false;
                return false;
            }
            ptr += chunk;
            remaining -= chunk;
        }
        return true;
    }

    std::wstring finish() {
        if (!ok_ || !api_) return {};
        ok_ = false;
        BYTE digest[32]{};
        if (!ntSuccess(api_->finishHash(hash_, digest, sizeof(digest), 0))) return {};
        static constexpr wchar_t kHex[] = L"0123456789abcdef";
        std::wstring out;
        out.reserve(64);
        for (BYTE b : digest) {
            out.push_back(kHex[(b >> 4) & 0x0F]);
            out.push_back(kHex[b & 0x0F]);
        }
        return out;
    }
};

std::wstring getTempRootDir() {
    wchar_t buf[32768]{};
    const DWORD len = GetTempPathW(DWORD(std::size(buf)), buf);
    if (len == 0 || len >= std::size(buf)) return {};
    std::wstring dir(buf, len);
    if (!dir.empty() && dir.back() != L'\\' && dir.back() != L'/') dir.push_back(L'\\');
    return dir;
}

void removeFlatDirBestEffort(const std::wstring& dir) {
    if (dir.empty()) return;
    const DWORD attrs = GetFileAttributesW(dir.c_str());
    if (attrs == INVALID_FILE_ATTRIBUTES || (attrs & FILE_ATTRIBUTE_REPARSE_POINT) != 0) return;

    const std::wstring pattern = dir + L"\\*";
    WIN32_FIND_DATAW fd{};
    HANDLE find = FindFirstFileW(pattern.c_str(), &fd);
    if (find != INVALID_HANDLE_VALUE) {
        do {
            const std::wstring_view name(fd.cFileName);
            if (name == L"." || name == L"..") continue;
            if ((fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0) continue;
            const std::wstring file = dir + L"\\" + fd.cFileName;
            SetFileAttributesW(file.c_str(), FILE_ATTRIBUTE_NORMAL);
            DeleteFileW(file.c_str());
        } while (FindNextFileW(find, &fd));
        FindClose(find);
    }
    RemoveDirectoryW(dir.c_str());
}

std::wstring createUpdateStagingDir() {
    const auto tempRoot = getTempRootDir();
    if (tempRoot.empty()) return {};
    static std::atomic<uint32_t> counter{0};
    const DWORD pid = GetCurrentProcessId();
    for (int attempt = 0; attempt < 16; ++attempt) {
        const uint32_t seq = counter.fetch_add(1, std::memory_order_relaxed);
        const std::wstring candidate = tempRoot + L"FlowScope-update-" +
            std::to_wstring(pid) + L"-" + std::to_wstring(GetTickCount64()) +
            (seq ? (L"-" + std::to_wstring(seq)) : L"");
        if (CreateDirectoryW(candidate.c_str(), nullptr)) {
            return candidate;
        }
        if (GetLastError() != ERROR_ALREADY_EXISTS) return {};
    }
    return {};
}

std::wstring quoteWindowsArg(std::wstring_view arg) {
    std::wstring out;
    out.reserve(arg.size() + 4);
    out.push_back(L'"');
    for (size_t i = 0; i < arg.size(); ++i) {
        size_t backslashes = 0;
        while (i < arg.size() && arg[i] == L'\\') {
            ++backslashes;
            ++i;
        }
        if (i == arg.size()) {
            out.append(backslashes * 2, L'\\');
            break;
        }
        if (arg[i] == L'"') {
            out.append(backslashes * 2 + 1, L'\\');
            out.push_back(L'"');
        } else {
            out.append(backslashes, L'\\');
            out.push_back(arg[i]);
        }
    }
    out.push_back(L'"');
    return out;
}

bool isDirectoryWritable(const std::wstring& dir) {
    if (dir.empty()) return false;
    std::wstring base = dir;
    if (!base.empty() && base.back() != L'\\' && base.back() != L'/') base.push_back(L'\\');
    const std::wstring probe = base + L".flowscope-write-probe-" +
        std::to_wstring(GetCurrentProcessId()) + L"-" + std::to_wstring(GetTickCount64()) + L".tmp";
    FileHandle handle(CreateFileW(probe.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW,
        FILE_ATTRIBUTE_HIDDEN | FILE_ATTRIBUTE_TEMPORARY | FILE_FLAG_DELETE_ON_CLOSE, nullptr));
    return handle.valid();
}

std::optional<uint64_t> queryFileSize(const std::wstring& path) {
    WIN32_FILE_ATTRIBUTE_DATA data{};
    if (!GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &data)) return std::nullopt;
    if ((data.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0) return std::nullopt;
    ULARGE_INTEGER sz{};
    sz.HighPart = data.nFileSizeHigh;
    sz.LowPart = data.nFileSizeLow;
    return sz.QuadPart;
}

bool readExact(HANDLE h, void* dst, DWORD size) {
    auto* ptr = static_cast<BYTE*>(dst);
    DWORD total = 0;
    while (total < size) {
        DWORD chunk = 0;
        if (!ReadFile(h, ptr + total, size - total, &chunk, nullptr) || chunk == 0) return false;
        total += chunk;
    }
    return true;
}

bool writeAll(HANDLE h, const void* src, DWORD size) {
    const auto* ptr = static_cast<const BYTE*>(src);
    DWORD total = 0;
    while (total < size) {
        DWORD chunk = 0;
        if (!WriteFile(h, ptr + total, size - total, &chunk, nullptr) || chunk == 0) return false;
        total += chunk;
    }
    return true;
}

bool pathStartsWithInsensitive(std::wstring_view path, std::wstring_view prefix) {
    while (prefix.size() > 3 && (prefix.back() == L'\\' || prefix.back() == L'/')) {
        prefix.remove_suffix(1);
    }
    if (prefix.empty() || path.size() < prefix.size()) return false;
    if (CompareStringOrdinal(path.data(), int(prefix.size()), prefix.data(), int(prefix.size()), TRUE) != CSTR_EQUAL) {
        return false;
    }
    return path.size() == prefix.size() || prefix.back() == L'\\' || prefix.back() == L'/' ||
        path[prefix.size()] == L'\\' || path[prefix.size()] == L'/';
}

bool isTempUpdateStagingDir(const std::wstring& dir) {
    const auto tempRoot = getTempRootDir();
    if (tempRoot.empty() || dir.size() <= tempRoot.size()) return false;
    if (CompareStringOrdinal(dir.c_str(), int(tempRoot.size()), tempRoot.c_str(), int(tempRoot.size()), TRUE) != CSTR_EQUAL) {
        return false;
    }
    const std::wstring_view rest = std::wstring_view(dir).substr(tempRoot.size());
    if (rest.find_first_of(L"\\/") != std::wstring_view::npos) return false;
    return rest.size() > 17 && asciiLower(rest.substr(0, 17)) == L"flowscope-update-";
}

HINTERNET openWinHttpSession(const WinHttpApi& api, const std::wstring& host, const std::wstring& userAgent) {
    if (isLoopbackHost(host)) {
        return api.open(userAgent.c_str(), WINHTTP_ACCESS_TYPE_NO_PROXY,
            WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, WINHTTP_FLAG_ASYNC);
    }
    HINTERNET hSession = api.open(userAgent.c_str(), WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY,
        WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, WINHTTP_FLAG_ASYNC);
    if (!hSession) {
        hSession = api.open(userAgent.c_str(), WINHTTP_ACCESS_TYPE_DEFAULT_PROXY,
            WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, WINHTTP_FLAG_ASYNC);
    }
    if (!hSession) {
        hSession = api.open(userAgent.c_str(), WINHTTP_ACCESS_TYPE_NO_PROXY,
            WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, WINHTTP_FLAG_ASYNC);
    }
    return hSession;
}

class WinHttpAsyncRequest {
    const WinHttpApi* api_{nullptr};
    WinHttpAsyncContext* ctx_{nullptr};
    HINTERNET hSession_{nullptr};
    HINTERNET hConnect_{nullptr};
    HINTERNET hRequest_{nullptr};
    bool callbackRegistered_{false};

public:
    struct OpenError {
        std::wstring message;
        std::wstring detail;
    };

    WinHttpAsyncRequest() = default;
    WinHttpAsyncRequest(const WinHttpAsyncRequest&) = delete;
    WinHttpAsyncRequest& operator=(const WinHttpAsyncRequest&) = delete;
    ~WinHttpAsyncRequest() { close(); }

    void close() {
        if (api_) {
            if (hRequest_) {
                api_->closeHandle(hRequest_);
                hRequest_ = nullptr;
                if (callbackRegistered_ && ctx_ && ctx_->closedEvent) {
                    WaitForSingleObject(ctx_->closedEvent, 2000);
                }
            }
            if (hConnect_) {
                api_->closeHandle(hConnect_);
                hConnect_ = nullptr;
            }
            if (hSession_) {
                api_->closeHandle(hSession_);
                hSession_ = nullptr;
            }
        }
        callbackRegistered_ = false;
        if (ctx_) {
            ctx_->release();
            ctx_ = nullptr;
        }
    }

    bool open(
        const WinHttpApi& api,
        const ParsedHttpUrl& parsedUrl,
        int timeoutMs,
        bool enableDecompression,
        const wchar_t* const* acceptTypes,
        const std::wstring& extraHeaders,
        OpenError& errOut) {
        close();
        api_ = &api;
        ctx_ = new WinHttpAsyncContext();
        if (!ctx_->event || !ctx_->closedEvent) {
            errOut = {L"初始化网络事件失败", L"CreateEventW failed"};
            return false;
        }

        const std::wstring userAgent = std::wstring(L"FlowScope/") + kAppVersion;
        hSession_ = openWinHttpSession(api, parsedUrl.host, userAgent);
        if (!hSession_) {
            const DWORD err = GetLastError();
            errOut = {L"无法初始化 WinHTTP 网络会话", L"WinHttpOpen error " + std::to_wstring(err)};
            return false;
        }

        api.setTimeouts(hSession_, timeoutMs, timeoutMs, timeoutMs, timeoutMs);

        if (enableDecompression) {
            DWORD decompress = WINHTTP_DECOMPRESSION_FLAG_ALL;
            api.setOption(hSession_, WINHTTP_OPTION_DECOMPRESSION, &decompress, sizeof(decompress));
        }

        hConnect_ = api.connect(hSession_, parsedUrl.host.c_str(), parsedUrl.port, 0);
        if (!hConnect_) {
            const DWORD err = GetLastError();
            errOut = {formatWinHttpErrorMessage(err), L"WinHttpConnect error " + std::to_wstring(err)};
            return false;
        }

        std::wstring target = parsedUrl.path.empty() ? std::wstring(L"/") : parsedUrl.path;
        target += parsedUrl.extraInfo;
        const DWORD requestFlags = WINHTTP_FLAG_REFRESH | (parsedUrl.isHttps ? WINHTTP_FLAG_SECURE : 0);
        hRequest_ = api.openRequest(hConnect_, L"GET", target.c_str(), nullptr,
            WINHTTP_NO_REFERER, const_cast<LPCWSTR*>(acceptTypes), requestFlags);
        if (!hRequest_) {
            const DWORD err = GetLastError();
            errOut = {formatWinHttpErrorMessage(err), L"WinHttpOpenRequest error " + std::to_wstring(err)};
            return false;
        }

        DWORD redirectPolicy = WINHTTP_OPTION_REDIRECT_POLICY_DISALLOW_HTTPS_TO_HTTP;
        api.setOption(hRequest_, WINHTTP_OPTION_REDIRECT_POLICY, &redirectPolicy, sizeof(redirectPolicy));

        DWORD_PTR contextValue = reinterpret_cast<DWORD_PTR>(ctx_);
        api.setOption(hRequest_, WINHTTP_OPTION_CONTEXT_VALUE, &contextValue, sizeof(contextValue));

        constexpr DWORD kCallbackFlags =
            WINHTTP_CALLBACK_STATUS_SENDREQUEST_COMPLETE |
            WINHTTP_CALLBACK_STATUS_HEADERS_AVAILABLE |
            WINHTTP_CALLBACK_STATUS_READ_COMPLETE |
            WINHTTP_CALLBACK_STATUS_REQUEST_ERROR |
            WINHTTP_CALLBACK_STATUS_HANDLE_CLOSING;
        ctx_->addRef();
        if (api.setStatusCallback(hRequest_, &winHttpStatusCallback, kCallbackFlags, 0) == WINHTTP_INVALID_STATUS_CALLBACK) {
            const DWORD err = GetLastError();
            ctx_->release();
            errOut = {L"无法注册网络异步回调", L"WinHttpSetStatusCallback error " + std::to_wstring(err)};
            return false;
        }
        callbackRegistered_ = true;

        if (!extraHeaders.empty()) {
            api.addRequestHeaders(hRequest_, extraHeaders.c_str(), DWORD(extraHeaders.size()),
                WINHTTP_ADDREQ_FLAG_ADD | WINHTTP_ADDREQ_FLAG_REPLACE);
        }
        return true;
    }

    void resetAsyncState() {
        ResetEvent(ctx_->event);
        ctx_->lastStatus.store(0, std::memory_order_relaxed);
        ctx_->errorCode.store(0, std::memory_order_relaxed);
        ctx_->bytesRead.store(0, std::memory_order_relaxed);
        ctx_->failed.store(false, std::memory_order_relaxed);
    }

    WaitOutcome sendAndWait(const std::atomic<bool>* cancel, ULONGLONG deadlineTick, DWORD& outError) {
        resetAsyncState();
        if (!api_->sendRequest(hRequest_, WINHTTP_NO_ADDITIONAL_HEADERS, 0,
                WINHTTP_NO_REQUEST_DATA, 0, 0, reinterpret_cast<DWORD_PTR>(ctx_))) {
            outError = GetLastError();
            return WaitOutcome::Failed;
        }
        return waitForAsyncCompletion(ctx_, WINHTTP_CALLBACK_STATUS_SENDREQUEST_COMPLETE, cancel, deadlineTick, outError);
    }

    WaitOutcome receiveHeadersAndWait(const std::atomic<bool>* cancel, ULONGLONG deadlineTick, DWORD& outError) {
        resetAsyncState();
        if (!api_->receiveResponse(hRequest_, nullptr)) {
            outError = GetLastError();
            return WaitOutcome::Failed;
        }
        return waitForAsyncCompletion(ctx_, WINHTTP_CALLBACK_STATUS_HEADERS_AVAILABLE, cancel, deadlineTick, outError);
    }

    WaitOutcome readChunkAndWait(const std::atomic<bool>* cancel, ULONGLONG deadlineTick, DWORD& outBytes, DWORD& outError) {
        outBytes = 0;
        resetAsyncState();
        if (!api_->readData(hRequest_, ctx_->readBuffer.data(), DWORD(ctx_->readBuffer.size()), nullptr)) {
            outError = GetLastError();
            return WaitOutcome::Failed;
        }
        const WaitOutcome w = waitForAsyncCompletion(ctx_, WINHTTP_CALLBACK_STATUS_READ_COMPLETE, cancel, deadlineTick, outError);
        if (w == WaitOutcome::Completed) {
            outBytes = ctx_->bytesRead.load(std::memory_order_acquire);
        }
        return w;
    }

    bool queryStatusCode(DWORD& statusCode, DWORD& outError) const {
        DWORD statusSize = sizeof(statusCode);
        if (!api_->queryHeaders(hRequest_, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                WINHTTP_HEADER_NAME_BY_INDEX, &statusCode, &statusSize, WINHTTP_NO_HEADER_INDEX)) {
            outError = GetLastError();
            return false;
        }
        return true;
    }

    std::wstring queryHeader(DWORD infoLevel, const wchar_t* customName = nullptr) const {
        return queryHeaderString(*api_, hRequest_, infoLevel, customName);
    }

    const char* readDataPtr() const { return ctx_->readBuffer.data(); }
};

const char* updateStatusToString(UpdateStatus s) {
    switch (s) {
    case UpdateStatus::NotConfigured: return "NotConfigured";
    case UpdateStatus::UpToDate: return "UpToDate";
    case UpdateStatus::UpdateAvailable: return "UpdateAvailable";
    case UpdateStatus::NetworkError: return "NetworkError";
    case UpdateStatus::HttpError: return "HttpError";
    case UpdateStatus::RateLimited: return "RateLimited";
    case UpdateStatus::ParseError: return "ParseError";
    case UpdateStatus::Cancelled: return "Cancelled";
    }
    return "NetworkError";
}

UpdateStatus updateStatusFromString(std::string_view s) {
    if (s == "NotConfigured") return UpdateStatus::NotConfigured;
    if (s == "UpToDate") return UpdateStatus::UpToDate;
    if (s == "UpdateAvailable") return UpdateStatus::UpdateAvailable;
    if (s == "NetworkError") return UpdateStatus::NetworkError;
    if (s == "HttpError") return UpdateStatus::HttpError;
    if (s == "RateLimited") return UpdateStatus::RateLimited;
    if (s == "ParseError") return UpdateStatus::ParseError;
    if (s == "Cancelled") return UpdateStatus::Cancelled;
    return UpdateStatus::NetworkError;
}

const char* downloadStatusToString(DownloadStatus s) {
    switch (s) {
    case DownloadStatus::Success: return "Success";
    case DownloadStatus::Cancelled: return "Cancelled";
    case DownloadStatus::NetworkError: return "NetworkError";
    case DownloadStatus::HttpError: return "HttpError";
    case DownloadStatus::InvalidPackage: return "InvalidPackage";
    case DownloadStatus::HashMismatch: return "HashMismatch";
    case DownloadStatus::IoError: return "IoError";
    case DownloadStatus::InsecureUrl: return "InsecureUrl";
    case DownloadStatus::InvalidSignature: return "InvalidSignature";
    }
    return "NetworkError";
}

DownloadStatus downloadStatusFromString(std::string_view s) {
    if (s == "Success") return DownloadStatus::Success;
    if (s == "Cancelled") return DownloadStatus::Cancelled;
    if (s == "NetworkError") return DownloadStatus::NetworkError;
    if (s == "HttpError") return DownloadStatus::HttpError;
    if (s == "InvalidPackage") return DownloadStatus::InvalidPackage;
    if (s == "HashMismatch") return DownloadStatus::HashMismatch;
    if (s == "IoError") return DownloadStatus::IoError;
    if (s == "InsecureUrl") return DownloadStatus::InsecureUrl;
    if (s == "InvalidSignature") return DownloadStatus::InvalidSignature;
    return DownloadStatus::NetworkError;
}

void writeStdoutLine(const Json& obj) {
    HANDLE hOut = GetStdHandle(STD_OUTPUT_HANDLE);
    if (!hOut || hOut == INVALID_HANDLE_VALUE) return;
    std::string line = obj.dump(-1, ' ', false, Json::error_handler_t::replace);
    line.push_back('\n');
    writeAll(hOut, line.data(), DWORD(line.size()));
}

bool spawnHelperWithStdoutPipe(
    const std::wstring& exePath,
    const std::wstring& args,
    FileHandle& outProcess,
    FileHandle& outJob,
    FileHandle& outReadPipe,
    DWORD& outError) {
    outError = 0;
    SECURITY_ATTRIBUTES sa{};
    sa.nLength = sizeof(sa);
    sa.bInheritHandle = TRUE;

    HANDLE readRaw = nullptr, writeRaw = nullptr;
    if (!CreatePipe(&readRaw, &writeRaw, &sa, 65536)) {
        outError = GetLastError();
        return false;
    }
    FileHandle readPipe(readRaw);
    FileHandle writePipe(writeRaw);
    if (!SetHandleInformation(readPipe.h, HANDLE_FLAG_INHERIT, 0)) {
        outError = GetLastError();
        return false;
    }

    FileHandle nulHandle(CreateFileW(L"NUL", GENERIC_READ | GENERIC_WRITE,
        FILE_SHARE_READ | FILE_SHARE_WRITE, &sa, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));

    FileHandle job(CreateJobObjectW(nullptr, nullptr));
    if (job.valid()) {
        JOBOBJECT_EXTENDED_LIMIT_INFORMATION jeli{};
        jeli.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
        if (!SetInformationJobObject(job.h, JobObjectExtendedLimitInformation, &jeli, sizeof(jeli))) {
            job.close();
        }
    }

    STARTUPINFOW si{};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESTDHANDLES | STARTF_USESHOWWINDOW;
    si.wShowWindow = SW_HIDE;
    si.hStdInput = nulHandle.valid() ? nulHandle.h : INVALID_HANDLE_VALUE;
    si.hStdOutput = writePipe.h;
    si.hStdError = nulHandle.valid() ? nulHandle.h : INVALID_HANDLE_VALUE;

    std::wstring cmdLine = quoteWindowsArg(exePath) + L" " + args;
    PROCESS_INFORMATION pi{};
    const BOOL ok = CreateProcessW(exePath.c_str(), cmdLine.data(), nullptr, nullptr, TRUE,
        CREATE_NO_WINDOW | CREATE_SUSPENDED, nullptr, nullptr, &si, &pi);

    // Close write end & NUL in parent immediately so pipe EOF triggers when child exits.
    writePipe.close();
    nulHandle.close();

    if (!ok) {
        outError = GetLastError();
        return false;
    }

    if (job.valid() && !AssignProcessToJobObject(job.h, pi.hProcess)) {
        job.close();
    }

    if (ResumeThread(pi.hThread) == DWORD(-1)) {
        outError = GetLastError();
        TerminateProcess(pi.hProcess, 1);
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
        return false;
    }
    CloseHandle(pi.hThread);

    outProcess.h = pi.hProcess;
    outJob.h = job.h;
    job.h = INVALID_HANDLE_VALUE;
    outReadPipe.h = readPipe.h;
    readPipe.h = INVALID_HANDLE_VALUE;
    return true;
}

UpdateDownloadResult downloadUpdatePackageInternal(
    const std::wstring& url,
    const std::wstring& expectedSha256,
    const DownloadProgressCallback& onProgress,
    const std::atomic<bool>* cancel,
    int timeoutMs,
    const std::function<void(const std::wstring&)>& onStagingDir);
} // namespace

std::wstring SemVer::toString() const {
    std::wstring out = std::to_wstring(major) + L"." + std::to_wstring(minor) + L"." + std::to_wstring(patch);
    if (!prerelease.empty()) {
        out.push_back(L'-');
        for (size_t i = 0; i < prerelease.size(); ++i) {
            if (i > 0) out.push_back(L'.');
            out += prerelease[i];
        }
    }
    return out;
}

std::optional<SemVer> parseSemVer(const std::wstring& text) {
    auto s = trimWide(text);
    if (s.empty()) return std::nullopt;
    if (s.front() == L'v' || s.front() == L'V') {
        s.remove_prefix(1);
        if (s.empty()) return std::nullopt;
    }

    const size_t plus = s.find(L'+');
    if (plus != std::wstring_view::npos) {
        if (!isValidBuildMetadata(s.substr(plus + 1))) return std::nullopt;
        s = s.substr(0, plus);
    }

    std::wstring_view prePart;
    bool hasPre = false;
    const size_t dash = s.find(L'-');
    if (dash != std::wstring_view::npos) {
        hasPre = true;
        prePart = s.substr(dash + 1);
        s = s.substr(0, dash);
        if (prePart.empty()) return std::nullopt;
    }

    const size_t dot1 = s.find(L'.');
    if (dot1 == std::wstring_view::npos) return std::nullopt;
    const size_t dot2 = s.find(L'.', dot1 + 1);
    if (dot2 == std::wstring_view::npos) return std::nullopt;
    if (s.find(L'.', dot2 + 1) != std::wstring_view::npos) return std::nullopt;

    SemVer ver{};
    if (!parseNonNegativeIntNoLeadingZero(s.substr(0, dot1), ver.major) ||
        !parseNonNegativeIntNoLeadingZero(s.substr(dot1 + 1, dot2 - dot1 - 1), ver.minor) ||
        !parseNonNegativeIntNoLeadingZero(s.substr(dot2 + 1), ver.patch)) {
        return std::nullopt;
    }

    if (hasPre) {
        size_t start = 0;
        while (start <= prePart.size()) {
            const size_t dot = prePart.find(L'.', start);
            const auto id = prePart.substr(start, dot == std::wstring_view::npos ? prePart.size() - start : dot - start);
            if (id.empty()) return std::nullopt;
            for (wchar_t c : id) {
                if (!isAsciiAlnum(c) && c != L'-') return std::nullopt;
            }
            if (isAllDigits(id) && id.size() > 1 && id.front() == L'0') return std::nullopt;
            ver.prerelease.emplace_back(id);
            if (dot == std::wstring_view::npos) break;
            start = dot + 1;
        }
    }

    return ver;
}

int compareSemVer(const SemVer& a, const SemVer& b) {
    if (a.major != b.major) return a.major < b.major ? -1 : 1;
    if (a.minor != b.minor) return a.minor < b.minor ? -1 : 1;
    if (a.patch != b.patch) return a.patch < b.patch ? -1 : 1;

    const bool aPre = !a.prerelease.empty();
    const bool bPre = !b.prerelease.empty();
    if (!aPre && !bPre) return 0;
    if (!aPre && bPre) return 1;
    if (aPre && !bPre) return -1;

    const size_t n = std::min(a.prerelease.size(), b.prerelease.size());
    for (size_t i = 0; i < n; ++i) {
        const auto& x = a.prerelease[i];
        const auto& y = b.prerelease[i];
        if (x == y) continue;
        const bool xNum = isAllDigits(x);
        const bool yNum = isAllDigits(y);
        if (xNum && yNum) {
            if (x.size() != y.size()) return x.size() < y.size() ? -1 : 1;
            return x < y ? -1 : 1;
        }
        if (xNum != yNum) return xNum ? -1 : 1;
        return x < y ? -1 : 1;
    }
    if (a.prerelease.size() != b.prerelease.size()) {
        return a.prerelease.size() < b.prerelease.size() ? -1 : 1;
    }
    return 0;
}

bool isNewerVersion(const std::wstring& candidate, const std::wstring& current) {
    const auto c = parseSemVer(candidate);
    const auto cur = parseSemVer(current);
    return c && cur && compareSemVer(*c, *cur) > 0;
}

bool isSameVersion(const std::wstring& a, const std::wstring& b) {
    const auto pa = parseSemVer(a);
    const auto pb = parseSemVer(b);
    if (pa && pb) return compareSemVer(*pa, *pb) == 0;
    auto ta = trimWide(a);
    auto tb = trimWide(b);
    if (!ta.empty() && (ta.front() == L'v' || ta.front() == L'V')) ta.remove_prefix(1);
    if (!tb.empty() && (tb.front() == L'v' || tb.front() == L'V')) tb.remove_prefix(1);
    return !ta.empty() && asciiLower(ta) == asciiLower(tb);
}

bool isSafeHttpUrl(const std::wstring& url) {
    return parseHttpUrl(url).has_value();
}

bool isHttpsOrLoopbackUrl(const std::wstring& url) {
    const auto parsed = parseHttpUrl(url);
    return parsed.has_value() && (parsed->isHttps || fsutil::isLoopbackHost(parsed->host));
}

bool isDirectExecutableUrl(const std::wstring& url) {
    const auto parsed = parseHttpUrl(url);
    return parsed.has_value() && endsWithInsensitive(parsed->path, L".exe");
}

std::optional<std::wstring> normalizeUpdateSourceUrl(const std::wstring& input) {
    const auto trimmedView = trimWide(input);
    if (trimmedView.empty() || trimmedView.size() > kMaxUrlLength) return std::nullopt;
    if (hasUnsafeUrlChars(trimmedView)) return std::nullopt;
    const std::wstring trimmed(trimmedView);

    if (startsWithSchemeHttpOrHttps(trimmed)) {
        const auto parsed = parseHttpUrl(trimmed);
        if (!parsed) return std::nullopt;

        const auto host = asciiLower(parsed->host);
        if ((host == L"github.com" || host == L"www.github.com") && parsed->extraInfo.empty()) {
            const std::wstring_view path(parsed->path);
            std::vector<std::wstring_view> segs;
            size_t pos = 0;
            while (pos < path.size()) {
                while (pos < path.size() && path[pos] == L'/') ++pos;
                if (pos >= path.size()) break;
                const size_t next = path.find(L'/', pos);
                const auto seg = path.substr(pos, next == std::wstring_view::npos ? path.size() - pos : next - pos);
                segs.push_back(seg);
                if (next == std::wstring_view::npos) break;
                pos = next + 1;
            }
            if (segs.size() == 2 ||
                (segs.size() == 3 && asciiLower(segs[2]) == L"releases") ||
                (segs.size() == 4 && asciiLower(segs[2]) == L"releases" && asciiLower(segs[3]) == L"latest")) {
                auto owner = segs[0];
                auto repo = segs[1];
                if (segs.size() == 2 && endsWithInsensitive(repo, L".git") && repo.size() > 4) {
                    repo.remove_suffix(4);
                }
                if (isValidGitHubOwner(owner) && isValidGitHubRepo(repo)) {
                    return L"https://api.github.com/repos/" + std::wstring(owner) + L"/" + std::wstring(repo) + L"/releases/latest";
                }
            }
        }
        return trimmed;
    }

    if (trimmed.find(L"://") != std::wstring::npos || trimmed.find(L':') != std::wstring::npos) {
        return std::nullopt;
    }

    const auto lowered = asciiLower(trimmed);
    if (lowered.rfind(L"github.com/", 0) == 0 || lowered.rfind(L"www.github.com/", 0) == 0) {
        return normalizeUpdateSourceUrl(L"https://" + trimmed);
    }

    std::wstring_view shorthand(trimmed);
    while (!shorthand.empty() && shorthand.back() == L'/') shorthand.remove_suffix(1);
    const size_t slash = shorthand.find(L'/');
    if (slash == std::wstring_view::npos || shorthand.find(L'/', slash + 1) != std::wstring_view::npos) {
        return std::nullopt;
    }
    const auto owner = shorthand.substr(0, slash);
    auto repo = shorthand.substr(slash + 1);
    if (endsWithInsensitive(repo, L".git") && repo.size() > 4) {
        repo.remove_suffix(4);
    }
    if (!isValidGitHubOwner(owner) || !isValidGitHubRepo(repo)) return std::nullopt;
    return L"https://api.github.com/repos/" + std::wstring(owner) + L"/" + std::wstring(repo) + L"/releases/latest";
}

UpdateCheckResult parseUpdateManifestJson(
    const std::string& jsonBody,
    const std::wstring& currentVersion,
    const std::wstring& sourceUrl) {
    (void)sourceUrl;
    UpdateCheckResult result;
    result.checkedAt = formatLocalNow();
    const auto parsedCurrent = parseSemVer(currentVersion).value_or(parseSemVer(kAppVersion).value());
    result.currentVersion = parsedCurrent.toString();

    std::string_view payload(jsonBody);
    if (payload.size() >= 3 &&
        uint8_t(payload[0]) == 0xEF && uint8_t(payload[1]) == 0xBB && uint8_t(payload[2]) == 0xBF) {
        payload.remove_prefix(3);
    }

    Json root;
    try {
        root = Json::parse(payload.begin(), payload.end(), nullptr, false);
    } catch (const std::exception& e) {
        result.status = UpdateStatus::ParseError;
        result.message = L"更新数据解析失败：JSON 格式错误";
        result.errorDetail = utf8ToWide(e.what());
        return result;
    }

    if (root.is_discarded() || !root.is_object()) {
        result.status = UpdateStatus::ParseError;
        result.message = L"更新数据解析失败：服务器返回的不是有效的 JSON 对象";
        result.errorDetail = L"Invalid JSON payload";
        return result;
    }

    const auto tagStr = jsonString(root, "tag_name");
    const auto verStr = jsonString(root, "version");
    std::optional<SemVer> parsedLatest;
    if (!tagStr.empty()) parsedLatest = parseSemVer(tagStr);
    if (!parsedLatest && !verStr.empty()) parsedLatest = parseSemVer(verStr);

    if (!parsedLatest) {
        result.status = UpdateStatus::ParseError;
        result.message = L"更新数据解析失败：版本号缺失或格式无效";
        result.errorDetail = L"Missing or invalid version/tag_name: " + (!tagStr.empty() ? tagStr : verStr);
        return result;
    }

    result.latestVersion = parsedLatest->toString();

    auto name = std::wstring(trimWide(jsonString(root, "name")));
    if (name.empty()) name = std::wstring(trimWide(jsonString(root, "title")));
    if (name.empty()) name = L"FlowScope v" + result.latestVersion;
    result.releaseName = std::move(name);

    auto notes = jsonString(root, "body");
    if (notes.empty()) notes = jsonString(root, "notes");
    if (notes.empty()) notes = jsonString(root, "changelog");
    if (notes.empty()) notes = jsonString(root, "release_notes");
    result.releaseNotes = normalizeReleaseNotes(notes);

    auto pub = jsonString(root, "published_at");
    if (pub.empty()) pub = jsonString(root, "publishedAt");
    if (pub.empty()) pub = jsonString(root, "date");
    if (pub.empty()) pub = jsonString(root, "released_at");
    result.publishedAt = normalizePublishedAt(pub);

    auto page = std::wstring(trimWide(jsonString(root, "html_url")));
    if (page.empty()) page = std::wstring(trimWide(jsonString(root, "page_url")));
    if (page.empty()) page = std::wstring(trimWide(jsonString(root, "release_url")));
    if (isSafeHttpUrl(page)) {
        result.pageUrl = std::move(page);
    }

    bool fellBackToPage = false;
    auto dl = std::wstring(trimWide(jsonString(root, "download_url")));
    if (dl.empty()) dl = std::wstring(trimWide(jsonString(root, "downloadUrl")));
    if (isSafeHttpUrl(dl)) {
        result.downloadUrl = std::move(dl);
    } else {
        auto assetUrl = pickBestAssetUrl(root);
        if (!assetUrl.empty()) {
            result.downloadUrl = std::move(assetUrl);
        } else {
            result.downloadUrl = result.pageUrl;
            fellBackToPage = true;
        }
    }

    result.directExecutable = !fellBackToPage && isDirectExecutableUrl(result.downloadUrl);
    result.isHttpsDownload = isHttpsOrLoopbackUrl(result.downloadUrl);

    auto shaRaw = jsonString(root, "sha256");
    if (shaRaw.empty()) shaRaw = jsonString(root, "sha256sum");
    if (shaRaw.empty()) shaRaw = jsonString(root, "hash");
    result.sha256 = normalizeSha256Hex(shaRaw);
    // GitHub publishes the digest on each asset. Never use another asset's hash.
    if (auto assets=root.find("assets"); assets!=root.end() && assets->is_array()) {
        for (const auto& asset:*assets) {
            if (!asset.is_object() || jsonString(asset,"browser_download_url")!=result.downloadUrl) continue;
            const auto digest=jsonString(asset,"digest");
            if (digest.starts_with(L"sha256:")) result.sha256=normalizeSha256Hex(std::wstring_view(digest).substr(7));
            break;
        }
    }

    if (compareSemVer(*parsedLatest, parsedCurrent) > 0) {
        result.status = UpdateStatus::UpdateAvailable;
        result.message = L"发现新版本 v" + result.latestVersion;
    } else {
        result.status = UpdateStatus::UpToDate;
        result.message = L"当前已是最新版本 (v" + result.currentVersion + L")";
    }
    return result;
}

UpdateCheckResult checkForUpdates(
    const std::wstring& sourceInput,
    const std::wstring& currentVersion,
    const std::atomic<bool>* cancel,
    int timeoutMs) {
    UpdateCheckResult result;
    result.checkedAt = formatLocalNow();
    if (auto cur = parseSemVer(currentVersion)) result.currentVersion = cur->toString();
    else result.currentVersion = currentVersion.empty() ? std::wstring(kAppVersion) : currentVersion;

    if (cancel && cancel->load(std::memory_order_acquire)) {
        result.status = UpdateStatus::Cancelled;
        result.message = L"已取消检查更新";
        return result;
    }

    const auto trimmedInput = trimWide(sourceInput);
    if (trimmedInput.empty()) {
        result.status = UpdateStatus::NotConfigured;
        result.message = L"未配置更新源，请填写 GitHub 仓库或 JSON 清单地址";
        return result;
    }

    const auto normalizedOpt = normalizeUpdateSourceUrl(sourceInput);
    if (!normalizedOpt) {
        result.status = UpdateStatus::NotConfigured;
        result.message = L"更新源地址格式无效，仅支持 GitHub 仓库或 http(s):// 地址";
        result.errorDetail = L"Invalid update source URL";
        return result;
    }
    const std::wstring& url = *normalizedOpt;

    const auto parsedUrl = parseHttpUrl(url);
    if (!parsedUrl) {
        result.status = UpdateStatus::NotConfigured;
        result.message = L"更新源地址解析失败";
        result.errorDetail = L"parseHttpUrl failed";
        return result;
    }

    const auto& api = winHttpApi();
    if (!api.ready) {
        result.status = UpdateStatus::NetworkError;
        result.message = L"系统 WinHTTP 组件不可用";
        result.errorDetail = L"LoadLibraryExW(winhttp.dll) failed";
        return result;
    }

    if (timeoutMs <= 0) timeoutMs = 10000;
    timeoutMs = std::clamp(timeoutMs, 500, 60000);
    const ULONGLONG deadlineTick = GetTickCount64() + ULONGLONG(timeoutMs);

    const wchar_t* acceptTypes[] = {L"application/vnd.github+json", L"application/json", L"*/*", nullptr};
    std::wstring extraHeaders = L"Accept: application/vnd.github+json, application/json\r\nCache-Control: no-cache\r\n";
    if (asciiLower(parsedUrl->host) == L"api.github.com") {
        extraHeaders += L"X-GitHub-Api-Version: 2022-11-28\r\n";
    }

    WinHttpAsyncRequest req;
    WinHttpAsyncRequest::OpenError openErr;
    if (!req.open(api, *parsedUrl, timeoutMs, true, acceptTypes, extraHeaders, openErr)) {
        result.status = UpdateStatus::NetworkError;
        result.message = std::move(openErr.message);
        result.errorDetail = std::move(openErr.detail);
        return result;
    }

    auto handleWaitFailure = [&](WaitOutcome outcome, DWORD err, const wchar_t* stage) {
        if (outcome == WaitOutcome::Cancelled) {
            result.status = UpdateStatus::Cancelled;
            result.message = L"已取消检查更新";
            result.errorDetail = L"Cancelled";
        } else {
            result.status = UpdateStatus::NetworkError;
            result.message = formatWinHttpErrorMessage(err);
            result.errorDetail = std::wstring(stage) + L" error " + std::to_wstring(err);
        }
    };

    DWORD opErr = 0;
    WaitOutcome waitRes = req.sendAndWait(cancel, deadlineTick, opErr);
    if (waitRes != WaitOutcome::Completed) {
        handleWaitFailure(waitRes, opErr, L"WinHttpSendRequest");
        return result;
    }

    waitRes = req.receiveHeadersAndWait(cancel, deadlineTick, opErr);
    if (waitRes != WaitOutcome::Completed) {
        handleWaitFailure(waitRes, opErr, L"WinHttpReceiveResponse");
        return result;
    }

    DWORD statusCode = 0;
    if (!req.queryStatusCode(statusCode, opErr)) {
        result.status = UpdateStatus::NetworkError;
        result.message = L"无法读取服务器响应状态码";
        result.errorDetail = L"WinHttpQueryHeaders status error " + std::to_wstring(opErr);
        return result;
    }
    result.httpStatus = int(statusCode);

    const auto contentLengthHeader = req.queryHeader(WINHTTP_QUERY_CONTENT_LENGTH);
    if (auto contentLen = parseUnsignedDecimal(contentLengthHeader)) {
        if (*contentLen > kMaxResponseBytes && statusCode >= 200 && statusCode < 300) {
            result.status = UpdateStatus::ParseError;
            result.message = L"更新响应体积过大（超过 2 MiB 限制）";
            result.errorDetail = L"Content-Length exceeds limit: " + contentLengthHeader;
            return result;
        }
    }

    const bool isSuccessStatus = (statusCode >= 200 && statusCode < 300);
    const size_t bodyLimit = isSuccessStatus ? kMaxResponseBytes : kMaxErrorBodyBytes;
    std::string body;

    for (;;) {
        DWORD n = 0;
        waitRes = req.readChunkAndWait(cancel, deadlineTick, n, opErr);
        if (waitRes != WaitOutcome::Completed) {
            handleWaitFailure(waitRes, opErr, L"WinHttpReadData");
            return result;
        }
        if (n == 0) break;
        if (body.size() + n > bodyLimit) {
            if (isSuccessStatus) {
                result.status = UpdateStatus::ParseError;
                result.message = L"更新响应体积过大（超过 2 MiB 限制）";
                result.errorDetail = L"Response body exceeded 2 MiB cap";
                return result;
            }
            const size_t keep = bodyLimit - body.size();
            body.append(req.readDataPtr(), keep);
            break;
        }
        body.append(req.readDataPtr(), n);
    }

    if (statusCode == 429) {
        result.status = UpdateStatus::RateLimited;
        result.message = L"请求过于频繁，已触发接口限流（HTTP 429），请稍后再试";
        result.errorDetail = L"HTTP 429 Too Many Requests";
        return result;
    }

    if (statusCode == 403) {
        const auto remaining = req.queryHeader(WINHTTP_QUERY_CUSTOM, L"X-RateLimit-Remaining");
        const auto retryAfter = req.queryHeader(WINHTTP_QUERY_RETRY_AFTER);
        const auto bodyLower = asciiLowerNarrow(body);
        const bool isRateLimit = (remaining == L"0") || !retryAfter.empty() ||
            (bodyLower.find("rate limit") != std::string::npos);
        if (isRateLimit) {
            result.status = UpdateStatus::RateLimited;
            result.message = L"已触发 GitHub API 速率限制（HTTP 403），请稍后再试";
            result.errorDetail = L"HTTP 403 Rate Limited";
        } else {
            result.status = UpdateStatus::HttpError;
            result.message = L"访问更新源被拒绝（HTTP 403）";
            result.errorDetail = L"HTTP 403 Forbidden";
        }
        return result;
    }

    if (statusCode == 404) {
        result.status = UpdateStatus::HttpError;
        result.message = L"未找到发布信息（HTTP 404），请检查更新源地址";
        result.errorDetail = L"HTTP 404 Not Found";
        return result;
    }

    if (!isSuccessStatus) {
        result.status = UpdateStatus::HttpError;
        result.message = L"更新服务器返回错误（HTTP " + std::to_wstring(statusCode) + L"）";
        result.errorDetail = L"HTTP " + std::to_wstring(statusCode);
        return result;
    }

    auto parsed = parseUpdateManifestJson(body, currentVersion, url);
    parsed.httpStatus = int(statusCode);
    return parsed;
}

bool isValidWindowsX64Executable(const std::wstring& filePath) {
    if (filePath.empty()) return false;
    FileHandle file(CreateFileW(filePath.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
        nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
    if (!file.valid()) return false;

    LARGE_INTEGER sizeLi{};
    if (!GetFileSizeEx(file.h, &sizeLi) || sizeLi.QuadPart < LONGLONG(kMinExecutableBytes)) return false;
    const uint64_t fileSize = uint64_t(sizeLi.QuadPart);

    IMAGE_DOS_HEADER dos{};
    if (!readExact(file.h, &dos, sizeof(dos))) return false;
    if (dos.e_magic != IMAGE_DOS_SIGNATURE) return false;
    if (dos.e_lfanew < static_cast<LONG>(sizeof(IMAGE_DOS_HEADER))) return false;

    const uint64_t peOffset = uint64_t(dos.e_lfanew);
    if (fileSize < sizeof(IMAGE_NT_HEADERS64) || peOffset > fileSize - sizeof(IMAGE_NT_HEADERS64)) {
        return false;
    }

    LARGE_INTEGER seekPos{};
    seekPos.QuadPart = LONGLONG(peOffset);
    if (!SetFilePointerEx(file.h, seekPos, nullptr, FILE_BEGIN)) return false;

    IMAGE_NT_HEADERS64 nt{};
    if (!readExact(file.h, &nt, sizeof(nt))) return false;
    if (nt.Signature != IMAGE_NT_SIGNATURE) return false;
    if (nt.FileHeader.Machine != IMAGE_FILE_MACHINE_AMD64) return false;
    if ((nt.FileHeader.Characteristics & IMAGE_FILE_EXECUTABLE_IMAGE) == 0) return false;
    if ((nt.FileHeader.Characteristics & IMAGE_FILE_DLL) != 0) return false;
    if (nt.FileHeader.NumberOfSections == 0) return false;

    constexpr uint64_t kMinOptionalHeader =
        offsetof(IMAGE_OPTIONAL_HEADER64, NumberOfRvaAndSizes) + sizeof(DWORD);
    if (nt.FileHeader.SizeOfOptionalHeader < kMinOptionalHeader) return false;
    if (nt.OptionalHeader.Magic != IMAGE_NT_OPTIONAL_HDR64_MAGIC) return false;
    if (nt.OptionalHeader.Subsystem != IMAGE_SUBSYSTEM_WINDOWS_GUI &&
        nt.OptionalHeader.Subsystem != IMAGE_SUBSYSTEM_WINDOWS_CUI) {
        return false;
    }

    constexpr uint64_t kNtPrefix = sizeof(DWORD) + sizeof(IMAGE_FILE_HEADER);
    const uint64_t optEnd = peOffset + kNtPrefix + uint64_t(nt.FileHeader.SizeOfOptionalHeader);
    const uint64_t secBytes = uint64_t(nt.FileHeader.NumberOfSections) * sizeof(IMAGE_SECTION_HEADER);
    if (optEnd > fileSize || secBytes > fileSize - optEnd) return false;

    return true;
}

namespace {
bool hasEmbeddedPeSignature(const std::wstring& filePath) {
    if (filePath.empty()) return false;
    FileHandle file(CreateFileW(filePath.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
        nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
    if (!file.valid()) return false;

    LARGE_INTEGER sizeLi{};
    if (!GetFileSizeEx(file.h, &sizeLi) || sizeLi.QuadPart < LONGLONG(sizeof(IMAGE_DOS_HEADER))) return false;
    const uint64_t fileSize = uint64_t(sizeLi.QuadPart);

    IMAGE_DOS_HEADER dos{};
    if (!readExact(file.h, &dos, sizeof(dos))) return false;
    if (dos.e_magic != IMAGE_DOS_SIGNATURE) return false;
    if (dos.e_lfanew < static_cast<LONG>(sizeof(IMAGE_DOS_HEADER))) return false;

    const uint64_t peOffset = uint64_t(dos.e_lfanew);
    if (fileSize < sizeof(IMAGE_NT_HEADERS64) || peOffset > fileSize - sizeof(IMAGE_NT_HEADERS64)) return false;

    LARGE_INTEGER seekPos{};
    seekPos.QuadPart = LONGLONG(peOffset);
    if (!SetFilePointerEx(file.h, seekPos, nullptr, FILE_BEGIN)) return false;

    IMAGE_NT_HEADERS64 nt{};
    if (!readExact(file.h, &nt, sizeof(nt))) return false;
    if (nt.Signature != IMAGE_NT_SIGNATURE) return false;
    if (nt.OptionalHeader.Magic != IMAGE_NT_OPTIONAL_HDR64_MAGIC) return false;
    if (nt.OptionalHeader.NumberOfRvaAndSizes <= IMAGE_DIRECTORY_ENTRY_SECURITY) return false;

    constexpr uint64_t kSecDirEnd =
        offsetof(IMAGE_OPTIONAL_HEADER64, DataDirectory) +
        (IMAGE_DIRECTORY_ENTRY_SECURITY + 1) * sizeof(IMAGE_DATA_DIRECTORY);
    if (nt.FileHeader.SizeOfOptionalHeader < kSecDirEnd) return false;

    const auto& secDir = nt.OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_SECURITY];
    return secDir.VirtualAddress != 0 && secDir.Size != 0;
}
} // namespace

bool verifyFileAuthenticode(
    const std::wstring& filePath,
    bool* hasSignatureOut,
    std::wstring* signerOut) {
    if (signerOut) signerOut->clear();
    bool hasSig = hasEmbeddedPeSignature(filePath);
    if (hasSignatureOut) *hasSignatureOut = hasSig;
    if (filePath.empty()) return false;

    const auto& api = winTrustApi();
    if (!api.ready) {
        return false;
    }

    WINTRUST_FILE_INFO fileInfo{};
    fileInfo.cbStruct = sizeof(fileInfo);
    fileInfo.pcwszFilePath = filePath.c_str();

    WINTRUST_DATA wtd{};
    wtd.cbStruct = sizeof(wtd);
    wtd.dwUIChoice = WTD_UI_NONE;
    wtd.fdwRevocationChecks = WTD_REVOKE_NONE;
    wtd.dwUnionChoice = WTD_CHOICE_FILE;
    wtd.pFile = &fileInfo;
    wtd.dwStateAction = WTD_STATEACTION_VERIFY;

    GUID action = WINTRUST_ACTION_GENERIC_VERIFY_V2;
    const LONG status = api.winVerifyTrust(static_cast<HWND>(INVALID_HANDLE_VALUE), &action, &wtd);

    wtd.dwStateAction = WTD_STATEACTION_CLOSE;
    api.winVerifyTrust(static_cast<HWND>(INVALID_HANDLE_VALUE), &action, &wtd);

    if (status == ERROR_SUCCESS) {
        hasSig = true;
        if (hasSignatureOut) *hasSignatureOut = true;
        if (signerOut && api.cryptReady) {
            HCERTSTORE hStore = nullptr;
            HCRYPTMSG hMsg = nullptr;
            DWORD encoding = 0, contentType = 0, formatType = 0;
            if (api.cryptQueryObject(
                    CERT_QUERY_OBJECT_FILE,
                    filePath.c_str(),
                    CERT_QUERY_CONTENT_FLAG_PKCS7_SIGNED_EMBED,
                    CERT_QUERY_FORMAT_FLAG_BINARY,
                    0,
                    &encoding,
                    &contentType,
                    &formatType,
                    &hStore,
                    &hMsg,
                    nullptr)) {
                if (hStore && hMsg) {
                    DWORD signerInfoSize = 0;
                    if (api.cryptMsgGetParam(hMsg, CMSG_SIGNER_INFO_PARAM, 0, nullptr, &signerInfoSize) &&
                        signerInfoSize > 0 && signerInfoSize <= 1024 * 1024) {
                        std::vector<BYTE> buf(signerInfoSize);
                        if (api.cryptMsgGetParam(hMsg, CMSG_SIGNER_INFO_PARAM, 0, buf.data(), &signerInfoSize)) {
                            const auto* signerInfo = reinterpret_cast<const CMSG_SIGNER_INFO*>(buf.data());
                            CERT_INFO certInfo{};
                            certInfo.Issuer = signerInfo->Issuer;
                            certInfo.SerialNumber = signerInfo->SerialNumber;
                            PCCERT_CONTEXT certCtx = api.certFindCertificateInStore(
                                hStore,
                                X509_ASN_ENCODING | PKCS_7_ASN_ENCODING,
                                0,
                                CERT_FIND_SUBJECT_CERT,
                                &certInfo,
                                nullptr);
                            if (certCtx) {
                                const DWORD nameChars = api.certGetNameStringW(
                                    certCtx, CERT_NAME_SIMPLE_DISPLAY_TYPE, 0, nullptr, nullptr, 0);
                                if (nameChars > 1 && nameChars <= 1024) {
                                    std::wstring name(nameChars, L'\0');
                                    if (api.certGetNameStringW(
                                            certCtx, CERT_NAME_SIMPLE_DISPLAY_TYPE, 0, nullptr, name.data(), nameChars) > 1) {
                                        while (!name.empty() && name.back() == L'\0') name.pop_back();
                                        *signerOut = std::move(name);
                                    }
                                }
                                api.certFreeCertificateContext(certCtx);
                            }
                        }
                    }
                }
                if (hStore) api.certCloseStore(hStore, 0);
                if (hMsg) api.cryptMsgClose(hMsg);
            }
        }
        return true;
    }

    if (status != TRUST_E_NOSIGNATURE &&
        status != TRUST_E_SUBJECT_FORM_UNKNOWN &&
        status != TRUST_E_PROVIDER_UNKNOWN) {
        hasSig = true;
    }
    if (hasSignatureOut) *hasSignatureOut = hasSig;
    return false;
}

std::wstring computeFileSha256(const std::wstring& filePath) {
    if (filePath.empty()) return {};
    FileHandle file(CreateFileW(filePath.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
        nullptr, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr));
    if (!file.valid()) return {};

    Sha256Hasher hasher;
    if (!hasher.init()) return {};

    std::vector<BYTE> buf(65536);
    for (;;) {
        DWORD read = 0;
        if (!ReadFile(file.h, buf.data(), DWORD(buf.size()), &read, nullptr)) return {};
        if (read == 0) break;
        if (!hasher.update(buf.data(), read)) return {};
    }
    return hasher.finish();
}

namespace {
UpdateDownloadResult downloadUpdatePackageInternal(
    const std::wstring& url,
    const std::wstring& expectedSha256,
    const DownloadProgressCallback& onProgress,
    const std::atomic<bool>* cancel,
    int timeoutMs,
    const std::function<void(const std::wstring&)>& onStagingDir) {
    UpdateDownloadResult result;

    if (cancel && cancel->load(std::memory_order_acquire)) {
        result.status = DownloadStatus::Cancelled;
        result.message = L"已取消下载更新";
        result.errorDetail = L"Cancelled before start";
        return result;
    }

    const auto parsedUrl = parseHttpUrl(url);
    if (!parsedUrl) {
        result.status = DownloadStatus::NetworkError;
        result.message = L"下载地址无效，请检查更新源或改用「浏览器下载」";
        result.errorDetail = L"Invalid or unsafe download URL";
        return result;
    }

    if (!parsedUrl->isHttps && !isLoopbackHost(parsedUrl->host)) {
        result.status = DownloadStatus::InsecureUrl;
        result.message = L"仅允许通过 HTTPS 安全连接执行应用内更新，请改用「浏览器下载」";
        result.errorDetail = L"Non-HTTPS non-loopback download URL rejected";
        return result;
    }

    const auto& api = winHttpApi();
    if (!api.ready) {
        result.status = DownloadStatus::NetworkError;
        result.message = L"系统 WinHTTP 组件不可用";
        result.errorDetail = L"LoadLibraryExW(winhttp.dll) failed";
        return result;
    }

    if (timeoutMs <= 0) timeoutMs = 15000;
    timeoutMs = std::clamp(timeoutMs, 500, 120000);
    constexpr ULONGLONG kDownloadHardTimeoutMs = 1800000ULL; // 30 minutes
    const ULONGLONG hardDeadline = GetTickCount64() + kDownloadHardTimeoutMs;
    auto nextDeadline = [&]() {
        return std::min(GetTickCount64() + ULONGLONG(timeoutMs), hardDeadline);
    };

    const std::wstring stagingDir = createUpdateStagingDir();
    if (stagingDir.empty()) {
        result.status = DownloadStatus::IoError;
        result.message = L"无法创建临时更新目录，请检查磁盘权限或空间";
        result.errorDetail = L"createUpdateStagingDir failed";
        return result;
    }
    if (onStagingDir) onStagingDir(stagingDir);

    const std::wstring payloadPath = stagingDir + L"\\payload.exe";
    FileHandle payloadFile(CreateFileW(payloadPath.c_str(), GENERIC_WRITE, 0, nullptr,
        CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr));
    bool keepStaged = false;

    struct StagingCleanup {
        FileHandle& file;
        const std::wstring& dir;
        bool& keep;
        ~StagingCleanup() {
            file.close();
            if (!keep) {
                removeFlatDirBestEffort(dir);
            }
        }
    } stagingCleanup{payloadFile, stagingDir, keepStaged};

    if (!payloadFile.valid()) {
        const DWORD err = GetLastError();
        result.status = DownloadStatus::IoError;
        result.message = L"无法创建临时更新文件，请检查磁盘空间";
        result.errorDetail = L"CreateFileW payload.exe error " + std::to_wstring(err);
        return result;
    }

    Sha256Hasher hasher;
    if (!hasher.init()) {
        result.status = DownloadStatus::IoError;
        result.message = L"无法初始化 SHA-256 校验组件";
        result.errorDetail = L"BCrypt SHA-256 init failed";
        return result;
    }

    const wchar_t* acceptTypes[] = {L"application/octet-stream", L"*/*", nullptr};
    const std::wstring extraHeaders = L"Accept-Encoding: identity\r\nCache-Control: no-cache\r\n";

    WinHttpAsyncRequest req;
    WinHttpAsyncRequest::OpenError openErr;
    if (!req.open(api, *parsedUrl, timeoutMs, false, acceptTypes, extraHeaders, openErr)) {
        result.status = DownloadStatus::NetworkError;
        result.message = std::move(openErr.message);
        result.errorDetail = std::move(openErr.detail);
        return result;
    }

    auto handleWaitFailure = [&](WaitOutcome outcome, DWORD err, const wchar_t* stage) {
        if (outcome == WaitOutcome::Cancelled) {
            result.status = DownloadStatus::Cancelled;
            result.message = L"已取消下载更新";
            result.errorDetail = L"Cancelled";
        } else {
            result.status = DownloadStatus::NetworkError;
            result.message = formatWinHttpErrorMessage(err);
            result.errorDetail = std::wstring(stage) + L" error " + std::to_wstring(err);
        }
    };

    DWORD opErr = 0;
    WaitOutcome waitRes = req.sendAndWait(cancel, nextDeadline(), opErr);
    if (waitRes != WaitOutcome::Completed) {
        handleWaitFailure(waitRes, opErr, L"WinHttpSendRequest");
        return result;
    }

    waitRes = req.receiveHeadersAndWait(cancel, nextDeadline(), opErr);
    if (waitRes != WaitOutcome::Completed) {
        handleWaitFailure(waitRes, opErr, L"WinHttpReceiveResponse");
        return result;
    }

    DWORD statusCode = 0;
    if (!req.queryStatusCode(statusCode, opErr)) {
        result.status = DownloadStatus::NetworkError;
        result.message = L"无法读取下载响应状态码";
        result.errorDetail = L"WinHttpQueryHeaders status error " + std::to_wstring(opErr);
        return result;
    }
    result.httpStatus = int(statusCode);

    if (statusCode < 200 || statusCode >= 300) {
        result.status = DownloadStatus::HttpError;
        result.message = L"下载更新失败（HTTP " + std::to_wstring(statusCode) + L"），请改用「浏览器下载」";
        result.errorDetail = L"HTTP " + std::to_wstring(statusCode);
        return result;
    }

    const auto contentLengthHeader = req.queryHeader(WINHTTP_QUERY_CONTENT_LENGTH);
    const auto contentLength = parseUnsignedDecimal(contentLengthHeader);
    const auto contentEncoding = asciiLower(req.queryHeader(WINHTTP_QUERY_CONTENT_ENCODING));
    if (contentLength && *contentLength > kMaxPackageBytes) {
        result.status = DownloadStatus::InvalidPackage;
        result.message = L"更新包体积超过 64 MiB 限制，已中止下载";
        result.errorDetail = L"Content-Length exceeds 64 MiB: " + contentLengthHeader;
        return result;
    }

    const uint64_t totalBytes = contentLength.value_or(0);
    if (onProgress) onProgress(0, totalBytes);

    uint64_t downloaded = 0;
    for (;;) {
        DWORD n = 0;
        waitRes = req.readChunkAndWait(cancel, nextDeadline(), n, opErr);
        if (waitRes != WaitOutcome::Completed) {
            handleWaitFailure(waitRes, opErr, L"WinHttpReadData");
            return result;
        }
        if (n == 0) break;

        if (downloaded + n > kMaxPackageBytes) {
            result.status = DownloadStatus::InvalidPackage;
            result.message = L"更新包体积超过 64 MiB 限制，已中止下载";
            result.errorDetail = L"Stream exceeded 64 MiB cap";
            return result;
        }
        if (!writeAll(payloadFile.h, req.readDataPtr(), n)) {
            const DWORD err = GetLastError();
            result.status = DownloadStatus::IoError;
            result.message = L"写入更新文件失败，请检查磁盘空间";
            result.errorDetail = L"WriteFile error " + std::to_wstring(err);
            return result;
        }
        if (!hasher.update(req.readDataPtr(), n)) {
            result.status = DownloadStatus::IoError;
            result.message = L"计算文件校验和失败";
            result.errorDetail = L"BCryptHashData failed";
            return result;
        }
        downloaded += n;
        result.bytesDownloaded = downloaded;
        if (onProgress) onProgress(downloaded, totalBytes);
    }

    const bool identityEncoding = contentEncoding.empty() || contentEncoding == L"identity";
    if (identityEncoding && contentLength && *contentLength > 0 && downloaded != *contentLength) {
        result.status = DownloadStatus::NetworkError;
        result.message = L"下载未完成，传输意外中断，请重试";
        result.errorDetail = L"Truncated download: " + std::to_wstring(downloaded) +
            L" / " + std::to_wstring(*contentLength);
        return result;
    }

    if (downloaded == 0) {
        result.status = DownloadStatus::InvalidPackage;
        result.message = L"下载的更新文件为空，请改用「浏览器下载」";
        result.errorDetail = L"Empty payload";
        return result;
    }

    FlushFileBuffers(payloadFile.h);
    payloadFile.close();

    result.sha256 = hasher.finish();
    if (result.sha256.size() != 64) {
        result.status = DownloadStatus::IoError;
        result.message = L"生成 SHA-256 校验和失败";
        result.errorDetail = L"BCryptFinishHash failed";
        return result;
    }

    if (!trimWide(expectedSha256).empty()) {
        const auto expectedNorm = normalizeSha256Hex(expectedSha256);
        if (expectedNorm.empty() || result.sha256 != expectedNorm) {
            result.status = DownloadStatus::HashMismatch;
            result.message = L"更新文件 SHA-256 校验不匹配，已中止更新";
            result.errorDetail = L"Expected " + expectedSha256 + L", got " + result.sha256;
            return result;
        }
    }

    if (!isValidWindowsX64Executable(payloadPath)) {
        result.status = DownloadStatus::InvalidPackage;
        result.message = L"下载的文件不是有效的 Windows 64 位可执行程序，请改用「浏览器下载」";
        result.errorDetail = L"PE64 header validation failed";
        return result;
    }

    bool payloadHasSig = false;
    std::wstring signer;
    const bool payloadSigValid = verifyFileAuthenticode(payloadPath, &payloadHasSig, &signer);
    if (payloadHasSig && !payloadSigValid) {
        result.status = DownloadStatus::InvalidSignature;
        result.message = L"更新文件数字签名无效或不受信任，已中止更新";
        result.errorDetail = L"Authenticode verification failed for signed payload";
        return result;
    }

    const std::wstring currentExe = currentExecutablePath();
    if (!payloadSigValid && !currentExe.empty()) {
        bool currentHasSig = false;
        if (verifyFileAuthenticode(currentExe, &currentHasSig, nullptr)) {
            result.status = DownloadStatus::InvalidSignature;
            result.message = L"当前程序已签名，拒绝安装未签名的更新包";
            result.errorDetail = L"Unsigned update rejected because current executable is signed";
            return result;
        }
    }

    result.signatureVerified = payloadSigValid;
    if (payloadSigValid) {
        result.signerName = std::move(signer);
    }

    keepStaged = true;
    result.status = DownloadStatus::Success;
    result.filePath = payloadPath;
    result.message = L"更新包下载并校验完成";
    return result;
}
} // namespace

UpdateDownloadResult downloadUpdatePackage(
    const std::wstring& url,
    const std::wstring& expectedSha256,
    const DownloadProgressCallback& onProgress,
    const std::atomic<bool>* cancel,
    int timeoutMs) {
    return downloadUpdatePackageInternal(url, expectedSha256, onProgress, cancel, timeoutMs, nullptr);
}

namespace {
std::wstring tokenUserSidString(HANDLE token) {
    DWORD needed = 0;
    GetTokenInformation(token, TokenUser, nullptr, 0, &needed);
    if (needed == 0 || needed > 65536) return {};
    std::vector<BYTE> buf(needed);
    if (!GetTokenInformation(token, TokenUser, buf.data(), needed, &needed)) return {};
    const auto* tu = reinterpret_cast<const TOKEN_USER*>(buf.data());
    if (!tu->User.Sid) return {};
    LPWSTR sidStr = nullptr;
    if (!ConvertSidToStringSidW(tu->User.Sid, &sidStr) || !sidStr) return {};
    std::wstring out(sidStr);
    LocalFree(sidStr);
    return out;
}

std::wstring currentProcessUserSidString() {
    HANDLE rawToken = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &rawToken)) return {};
    FileHandle token(rawToken);
    return tokenUserSidString(token.h);
}

bool launchProcessViaShellToken(
    const std::wstring& exePath,
    const std::wstring& cmdLine,
    const wchar_t* workDir,
    const std::wstring& expectedUserSid) {
    HWND shellWnd = GetShellWindow();
    if (!shellWnd) return false;
    DWORD shellPid = 0;
    GetWindowThreadProcessId(shellWnd, &shellPid);
    if (shellPid == 0) return false;

    FileHandle shellProc(OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, shellPid));
    if (!shellProc.valid()) return false;

    HANDLE rawShellToken = nullptr;
    if (!OpenProcessToken(shellProc.h, TOKEN_QUERY | TOKEN_DUPLICATE, &rawShellToken)) {
        return false;
    }
    FileHandle shellToken(rawShellToken);

    if (!expectedUserSid.empty()) {
        const std::wstring shellSid = tokenUserSidString(shellToken.h);
        if (!shellSid.empty() && asciiLower(shellSid) != asciiLower(expectedUserSid)) {
            return false;
        }
    }

    HANDLE rawPrimaryToken = nullptr;
    if (!DuplicateTokenEx(
            shellToken.h,
            TOKEN_QUERY | TOKEN_DUPLICATE | TOKEN_ASSIGN_PRIMARY | TOKEN_ADJUST_DEFAULT | TOKEN_ADJUST_SESSIONID,
            nullptr,
            SecurityImpersonation,
            TokenPrimary,
            &rawPrimaryToken)) {
        return false;
    }
    FileHandle primaryToken(rawPrimaryToken);

    STARTUPINFOW si{};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};
    std::wstring mutableCmd = cmdLine;
    if (!CreateProcessWithTokenW(
            primaryToken.h,
            0,
            exePath.c_str(),
            mutableCmd.data(),
            0,
            nullptr,
            workDir,
            &si,
            &pi)) {
        return false;
    }
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return true;
}
} // namespace

ApplyUpdateLaunchResult launchSelfUpdateHelper(
    const std::wstring& stagedPayloadPath,
    const std::wstring& targetExePath) {
    if (stagedPayloadPath.empty() || !isValidWindowsX64Executable(stagedPayloadPath)) {
        return {false, false, L"待安装的更新文件无效或已损坏，请重新下载", L"Invalid staged payload"};
    }

    const std::wstring currentExe = currentExecutablePath();
    const std::wstring target = targetExePath.empty() ? currentExe : targetExePath;
    if (currentExe.empty() || target.empty()) {
        return {false, false, L"无法定位当前程序路径", L"Empty executable path"};
    }

    const std::wstring stagingDir = parentDirectory(stagedPayloadPath);
    const std::wstring targetDir = parentDirectory(target);
    if (stagingDir.empty() || targetDir.empty()) {
        return {false, false, L"无法解析更新目录路径", L"Invalid staging or target directory"};
    }

    const std::wstring helperPath = stagingDir + L"\\updater.exe";
    if (!CopyFileW(currentExe.c_str(), helperPath.c_str(), FALSE)) {
        const DWORD err = GetLastError();
        return {false, false, L"无法准备本地更新程序，请改用「浏览器下载」",
            L"CopyFileW updater.exe error " + std::to_wstring(err)};
    }

    const std::wstring currentSid = currentProcessUserSidString();
    const bool wasElevated = fsutil::isCurrentProcessElevated();
    std::wstring args =
        L"--apply-update --pid " + std::to_wstring(GetCurrentProcessId()) +
        L" --source " + quoteWindowsArg(stagedPayloadPath) +
        L" --target " + quoteWindowsArg(target) +
        L" --staging " + quoteWindowsArg(stagingDir) +
        L" --was-elevated " + (wasElevated ? L"1" : L"0");
    if (!currentSid.empty()) {
        args += L" --expected-user " + quoteWindowsArg(currentSid);
    }

    const std::wstring tempWorkDir = getTempRootDir();
    const wchar_t* workDirPtr = tempWorkDir.empty() ? nullptr : tempWorkDir.c_str();

    if (isDirectoryWritable(targetDir)) {
        std::wstring cmdLine = quoteWindowsArg(helperPath) + L" " + args;
        STARTUPINFOW si{};
        si.cb = sizeof(si);
        PROCESS_INFORMATION pi{};
        if (!CreateProcessW(helperPath.c_str(), cmdLine.data(), nullptr, nullptr, FALSE,
                CREATE_NO_WINDOW, nullptr, workDirPtr, &si, &pi)) {
            const DWORD err = GetLastError();
            DeleteFileW(helperPath.c_str());
            return {false, false, L"无法启动更新程序，请改用「浏览器下载」",
                L"CreateProcessW updater.exe error " + std::to_wstring(err)};
        }
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
        return {true, false, L"正在重启并应用更新…", {}};
    }

    SHELLEXECUTEINFOW sei{};
    sei.cbSize = sizeof(sei);
    sei.fMask = SEE_MASK_NOASYNC | SEE_MASK_FLAG_NO_UI;
    sei.lpVerb = L"runas";
    sei.lpFile = helperPath.c_str();
    sei.lpParameters = args.c_str();
    sei.lpDirectory = workDirPtr;
    sei.nShow = SW_SHOWNORMAL;
    if (!ShellExecuteExW(&sei)) {
        const DWORD err = GetLastError();
        DeleteFileW(helperPath.c_str());
        if (err == ERROR_CANCELLED) {
            return {false, true, L"已取消管理员授权，未应用更新", L"UAC cancelled"};
        }
        return {false, false, L"无法以管理员权限启动更新程序，请改用「浏览器下载」",
            L"ShellExecuteExW runas error " + std::to_wstring(err)};
    }
    return {true, false, L"已获得授权，正在重启并应用更新…", {}};
}

bool isApplyUpdateCommandLine(const wchar_t* cmdLine) {
    if (!cmdLine || !*cmdLine) return false;
    int argc = 0;
    LPWSTR* argv = CommandLineToArgvW(cmdLine, &argc);
    if (!argv) return false;
    bool found = false;
    for (int i = 1; i < argc; ++i) {
        if (std::wstring_view(argv[i]) == L"--apply-update") {
            found = true;
            break;
        }
    }
    LocalFree(argv);
    return found;
}

int runApplyUpdateFromCommandLine(const wchar_t* cmdLine) {
    if (!cmdLine || !*cmdLine) return 1;
    int argc = 0;
    LPWSTR* argv = CommandLineToArgvW(cmdLine, &argc);
    if (!argv) return 1;

    DWORD pid = 0;
    std::wstring source;
    std::wstring target;
    std::wstring staging;
    std::wstring expectedUserSid;
    int wasElevatedArg = -1;
    bool noRelaunch = false;
    bool testFailCopy = false;

    for (int i = 1; i < argc; ++i) {
        const std::wstring_view arg(argv[i]);
        if (arg == L"--pid" && i + 1 < argc) {
            if (auto parsed = parseUnsignedDecimal(argv[++i])) pid = DWORD(*parsed);
        } else if (arg == L"--source" && i + 1 < argc) {
            source = argv[++i];
        } else if (arg == L"--target" && i + 1 < argc) {
            target = argv[++i];
        } else if (arg == L"--staging" && i + 1 < argc) {
            staging = argv[++i];
        } else if (arg == L"--expected-user" && i + 1 < argc) {
            expectedUserSid = std::wstring(trimWide(argv[++i]));
        } else if (arg == L"--was-elevated" && i + 1 < argc) {
            const std::wstring_view val = trimWide(argv[++i]);
            if (val == L"0") wasElevatedArg = 0;
            else if (val == L"1") wasElevatedArg = 1;
        } else if (arg == L"--no-relaunch") {
            noRelaunch = true;
        } else if (arg == L"--test-fail-copy") {
            testFailCopy = true;
        }
    }
    LocalFree(argv);

    auto reportFailure = [&](const std::wstring& msg) {
        if (!noRelaunch) {
            MessageBoxW(nullptr, msg.c_str(), L"FlowScope 更新失败", MB_OK | MB_ICONERROR | MB_TOPMOST);
        }
    };

    if (source.empty() || target.empty()) {
        reportFailure(L"更新参数不完整，未能应用更新。");
        return 1;
    }

    if (!isValidWindowsX64Executable(source)) {
        reportFailure(L"更新文件校验失败（非有效的 Windows 64 位程序），已中止替换。");
        return 1;
    }

    const auto sourceSizeOpt = queryFileSize(source);
    if (!sourceSizeOpt || *sourceSizeOpt < kMinExecutableBytes) {
        reportFailure(L"无法读取待安装更新文件大小，已中止替换。");
        return 1;
    }
    const uint64_t sourceSize = *sourceSizeOpt;

    if (pid != 0 && pid != GetCurrentProcessId()) {
        HANDLE hOld = OpenProcess(SYNCHRONIZE, FALSE, pid);
        if (hOld) {
            WaitForSingleObject(hOld, 15000);
            CloseHandle(hOld);
        }
    }

    const std::wstring backup = target + L".bak";
    const bool simulateCopyFailure = noRelaunch && testFailCopy;
    bool replaced = false;
    DWORD lastErr = 0;

    for (int attempt = 0; attempt < 40; ++attempt) {
        const DWORD targetAttrs = GetFileAttributesW(target.c_str());
        const bool targetExisted = (targetAttrs != INVALID_FILE_ATTRIBUTES);
        bool movedToBackup = false;

        if (targetExisted) {
            if (!MoveFileExW(target.c_str(), backup.c_str(), MOVEFILE_REPLACE_EXISTING)) {
                lastErr = GetLastError();
                if (lastErr == ERROR_SHARING_VIOLATION || lastErr == ERROR_LOCK_VIOLATION ||
                    lastErr == ERROR_ACCESS_DENIED) {
                    Sleep(150);
                    continue;
                }
                break;
            }
            movedToBackup = true;
        }

        const bool copied = !simulateCopyFailure && CopyFileW(source.c_str(), target.c_str(), FALSE);
        const auto targetSizeOpt = copied ? queryFileSize(target) : std::nullopt;
        if (copied && targetSizeOpt && *targetSizeOpt == sourceSize) {
            replaced = true;
            break;
        }

        lastErr = simulateCopyFailure ? ERROR_WRITE_FAULT : GetLastError();
        DeleteFileW(target.c_str());
        if (movedToBackup) {
            MoveFileExW(backup.c_str(), target.c_str(), MOVEFILE_REPLACE_EXISTING);
        }
        if (!simulateCopyFailure &&
            (lastErr == ERROR_SHARING_VIOLATION || lastErr == ERROR_LOCK_VIOLATION || lastErr == ERROR_ACCESS_DENIED)) {
            Sleep(150);
            continue;
        }
        break;
    }

    if (!replaced) {
        reportFailure(L"无法替换程序文件（错误码 " + std::to_wstring(lastErr) +
            L"），已自动恢复原版本。请确认旧程序已退出后重试，或使用「浏览器下载」。");
        return 1;
    }

    // Best-effort remove backup and staged payload immediately.
    for (int i = 0; i < 6; ++i) {
        if (GetFileAttributesW(backup.c_str()) == INVALID_FILE_ATTRIBUTES) break;
        SetFileAttributesW(backup.c_str(), FILE_ATTRIBUTE_NORMAL);
        if (DeleteFileW(backup.c_str())) break;
        Sleep(50);
    }
    SetFileAttributesW(source.c_str(), FILE_ATTRIBUTE_NORMAL);
    DeleteFileW(source.c_str());

    const bool isElevated = fsutil::isCurrentProcessElevated();
    const std::wstring selfPath = currentExecutablePath();
    if (isElevated && !staging.empty() && isTempUpdateStagingDir(staging)) {
        if (!selfPath.empty() && pathStartsWithInsensitive(selfPath, staging)) {
            MoveFileExW(selfPath.c_str(), nullptr, MOVEFILE_DELAY_UNTIL_REBOOT);
        }
        MoveFileExW(staging.c_str(), nullptr, MOVEFILE_DELAY_UNTIL_REBOOT);
    }

    if (!noRelaunch) {
        const std::wstring currentSid = currentProcessUserSidString();
        const bool crossAccount = !expectedUserSid.empty() && !currentSid.empty() &&
            asciiLower(currentSid) != asciiLower(expectedUserSid);
        if (crossAccount) {
            MessageBoxW(nullptr,
                L"FlowScope 更新已安装完成。由于通过其他管理员账户授权，请手动重新启动 FlowScope 以在您的账户下运行。",
                L"FlowScope 更新完成",
                MB_OK | MB_ICONINFORMATION | MB_TOPMOST);
            return 0;
        }

        const std::wstring targetDir = parentDirectory(target);
        const wchar_t* workDirPtr = targetDir.empty() ? nullptr : targetDir.c_str();
        std::wstring relaunchCmd = quoteWindowsArg(target);
        if (wasElevatedArg == 0) {
            relaunchCmd += L" --elevation-attempted";
        }

        bool launched = false;
        if (isElevated && wasElevatedArg == 0) {
            launched = launchProcessViaShellToken(target, relaunchCmd, workDirPtr, expectedUserSid);
        }
        if (!launched) {
            STARTUPINFOW si{};
            si.cb = sizeof(si);
            PROCESS_INFORMATION pi{};
            std::wstring mutableCmd = relaunchCmd;
            if (CreateProcessW(target.c_str(), mutableCmd.data(), nullptr, nullptr, FALSE, 0,
                    nullptr, workDirPtr, &si, &pi)) {
                CloseHandle(pi.hThread);
                CloseHandle(pi.hProcess);
                launched = true;
            }
        }
        if (!launched) {
            MessageBoxW(nullptr, L"更新已安装完成，但自动重启失败，请手动启动 FlowScope。",
                L"FlowScope 更新提示", MB_OK | MB_ICONWARNING | MB_TOPMOST);
        }
    }

    return 0;
}

void cleanupStaleUpdateDirs() {
    const auto tempRoot = getTempRootDir();
    if (tempRoot.empty()) return;
    const auto selfExe = currentExecutablePath();

    const std::wstring pattern = tempRoot + L"FlowScope-update-*";
    WIN32_FIND_DATAW fd{};
    HANDLE find = FindFirstFileW(pattern.c_str(), &fd);
    if (find == INVALID_HANDLE_VALUE) return;
    do {
        if ((fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) == 0) continue;
        if ((fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0) continue;
        const std::wstring_view name(fd.cFileName);
        if (name == L"." || name == L"..") continue;
        const std::wstring dirPath = tempRoot + fd.cFileName;
        if (!selfExe.empty() && pathStartsWithInsensitive(selfExe, dirPath)) continue;
        removeFlatDirBestEffort(dirPath);
    } while (FindNextFileW(find, &fd));
    FindClose(find);
}

bool isUpdaterHelperCommandLine(const wchar_t* cmdLine) {
    if (!cmdLine || !*cmdLine) return false;
    int argc = 0;
    LPWSTR* argv = CommandLineToArgvW(cmdLine, &argc);
    if (!argv) return false;
    bool found = false;
    for (int i = 1; i < argc; ++i) {
        const std::wstring_view arg(argv[i]);
        if (arg == L"--apply-update" || arg == L"--helper-check-update" || arg == L"--helper-download-update") {
            found = true;
            break;
        }
    }
    LocalFree(argv);
    return found;
}

namespace {
// Probe the actual asset, including redirects. Stop the losing request as soon
// as either path delivers the PE magic bytes. No second full payload is staged.
bool preferAlternate(const std::wstring& direct, const std::wstring& alternate, int timeoutMs) {
    const auto& api=winHttpApi();
    if (!api.ready) return false;
    const int budget=std::clamp(timeoutMs,500,3000);
    const auto deadline=GetTickCount64()+budget;
    std::atomic<bool> won{};
    bool useAlternate=false;
    auto probe=[&](const std::wstring& url,bool second) {
        const auto parsed=parseHttpUrl(url);
        if (!parsed || !isHttpsOrLoopbackUrl(url)) return;
        WinHttpAsyncRequest req;
        WinHttpAsyncRequest::OpenError error;
        const wchar_t* accepts[]={L"application/octet-stream",L"*/*",nullptr};
        DWORD code{},err{},size{};
        if (!req.open(api,*parsed,budget,false,accepts,L"Range: bytes=0-1\r\nCache-Control: no-cache\r\n",error) ||
            req.sendAndWait(&won,deadline,err)!=WaitOutcome::Completed ||
            req.receiveHeadersAndWait(&won,deadline,err)!=WaitOutcome::Completed ||
            !req.queryStatusCode(code,err) || (code!=200 && code!=206)) return;
        size_t got=0;
        while (got<2) {
            if (req.readChunkAndWait(&won,deadline,size,err)!=WaitOutcome::Completed || !size) return;
            for (DWORD i=0;i<size && got<2;++i,++got)
                if (req.readDataPtr()[i]!="MZ"[got]) return;
        }
        if (!won.exchange(true)) useAlternate=second;
    };
    std::jthread other([&]{probe(alternate,true);});
    probe(direct,false);
    other.join();
    return useAlternate;
}
} // namespace

UpdateCheckResult chooseOfficialRelease(UpdateCheckResult direct,UpdateCheckResult github) {
    auto reject=[](UpdateCheckResult& r,const wchar_t* reason) {
        r.status=UpdateStatus::ParseError;
        r.message=reason;
        r.errorDetail=reason;
        r.directExecutable=false;
        r.downloadUrl.clear();
        r.alternateUrl.clear();
        r.pageUrl.clear();
    };
    auto valid=[&](UpdateCheckResult& r,bool fromGitHub) {
        if (r.status!=UpdateStatus::UpdateAvailable && r.status!=UpdateStatus::UpToDate) return false;
        auto v=parseSemVer(r.latestVersion);
        if (!v || v->isPrerelease()) {
            reject(r,L"更新源没有提供有效的稳定版本");
            return false;
        }
        if (r.status==UpdateStatus::UpToDate) return true;
        const auto file=L"FlowScope-v"+v->toString()+L".exe";
        const std::wstring expected=fromGitHub ? kGitHubReleaseBase+v->toString()+L"/"+file : kDirectReleaseBase+file;
        r.sha256=normalizeSha256Hex(r.sha256);
        r.alternateUrl.clear();
        if (r.downloadUrl!=expected || r.sha256.empty() || !r.directExecutable || !r.isHttpsDownload) {
            reject(r,L"官方更新地址或 SHA-256 校验信息无效");
            return false;
        }
        return true;
    };
    if (direct.status==UpdateStatus::Cancelled) return direct;
    if (github.status==UpdateStatus::Cancelled) return github;
    const bool a=valid(direct,false), b=valid(github,true);
    if (!a && !b) {
        direct.errorDetail=L"直连："+direct.errorDetail+L"\nGitHub："+github.errorDetail;
        return direct;
    }
    if (!a) return direct.status==UpdateStatus::ParseError && !direct.latestVersion.empty() &&
                   isNewerVersion(direct.latestVersion,github.latestVersion) ? direct : github;
    if (!b) return github.status==UpdateStatus::ParseError && !github.latestVersion.empty() &&
                   isNewerVersion(github.latestVersion,direct.latestVersion) ? github : direct;
    if (isNewerVersion(github.latestVersion,direct.latestVersion)) return github;
    if (isSameVersion(github.latestVersion,direct.latestVersion) && direct.status==UpdateStatus::UpdateAvailable) {
        if (direct.sha256!=github.sha256)
            reject(direct,L"相同版本的直连与 GitHub 文件校验值不一致，已暂停更新");
        else direct.alternateUrl=github.downloadUrl;
    }
    return direct;
}

UpdateCheckResult checkOfficialUpdates(const std::atomic<bool>* cancel) {
    UpdateCheckResult github;
    std::jthread other([&]{github=checkForUpdatesIsolated(kGitHubUpdateSourceUrl,kAppVersion,cancel,8000);});
    auto direct=checkForUpdatesIsolated(kDefaultUpdateSourceUrl,kAppVersion,cancel,8000);
    other.join();
    return chooseOfficialRelease(std::move(direct),std::move(github));
}

int runUpdaterHelperFromCommandLine(const wchar_t* cmdLine) {
    if (!cmdLine || !*cmdLine) return 1;
    int argc = 0;
    LPWSTR* argv = CommandLineToArgvW(cmdLine, &argc);
    if (!argv) return 1;

    enum class Mode { None, Apply, Check, Download } mode = Mode::None;
    std::wstring url, alternate;
    std::wstring current = kAppVersion;
    std::wstring expectedSha256;
    int timeoutMs = 0;

    for (int i = 1; i < argc; ++i) {
        const std::wstring_view arg(argv[i]);
        if (arg == L"--apply-update") mode = Mode::Apply;
        else if (arg == L"--helper-check-update") mode = Mode::Check;
        else if (arg == L"--helper-download-update") mode = Mode::Download;
        else if (arg == L"--url" && i + 1 < argc) url = argv[++i];
        else if (arg == L"--alternate" && i + 1 < argc) alternate = argv[++i];
        else if (arg == L"--current" && i + 1 < argc) current = argv[++i];
        else if (arg == L"--sha256" && i + 1 < argc) expectedSha256 = argv[++i];
        else if (arg == L"--timeout" && i + 1 < argc) {
            if (auto v = parseUnsignedDecimal(argv[++i])) timeoutMs = int(std::min<uint64_t>(*v, 120000));
        }
    }
    LocalFree(argv);

    if (mode == Mode::Apply) {
        return runApplyUpdateFromCommandLine(cmdLine);
    }

    if (mode == Mode::Check) {
        const auto r = checkForUpdates(url, current, nullptr, timeoutMs > 0 ? timeoutMs : 10000);
        Json out{
            {"status", updateStatusToString(r.status)},
            {"currentVersion", wideToUtf8(r.currentVersion)},
            {"latestVersion", wideToUtf8(r.latestVersion)},
            {"releaseName", wideToUtf8(r.releaseName)},
            {"releaseNotes", wideToUtf8(r.releaseNotes)},
            {"downloadUrl", wideToUtf8(r.downloadUrl)},
            {"pageUrl", wideToUtf8(r.pageUrl)},
            {"sha256", wideToUtf8(r.sha256)},
            {"publishedAt", wideToUtf8(r.publishedAt)},
            {"checkedAt", wideToUtf8(r.checkedAt)},
            {"httpStatus", r.httpStatus},
            {"message", wideToUtf8(r.message)},
            {"errorDetail", wideToUtf8(r.errorDetail)},
            {"directExecutable", r.directExecutable},
            {"isHttpsDownload", r.isHttpsDownload}
        };
        writeStdoutLine(out);
        return 0;
    }

    if (mode == Mode::Download) {
        uint64_t lastEmittedBytes = 0;
        ULONGLONG lastEmittedTick = 0;
        bool emittedZero = false;

        auto onStagingDir = [](const std::wstring& dir) {
            writeStdoutLine(Json{
                {"type", "staging"},
                {"dir", wideToUtf8(dir)}
            });
        };

        auto onProgress = [&](uint64_t downloaded, uint64_t totalBytes) {
            const ULONGLONG now = GetTickCount64();
            const bool isFirst = !emittedZero;
            const bool isComplete = (totalBytes > 0 && downloaded >= totalBytes);
            const bool enoughBytes = (downloaded >= lastEmittedBytes + 16384);
            const bool enoughTime = (now >= lastEmittedTick + 60);
            if (!isFirst && !isComplete && !enoughBytes && !enoughTime) return;
            emittedZero = true;
            lastEmittedBytes = downloaded;
            lastEmittedTick = now;
            writeStdoutLine(Json{
                {"type", "progress"},
                {"downloaded", downloaded},
                {"total", totalBytes}
            });
        };

        const bool mirrored = !alternate.empty() && url!=alternate &&
            !normalizeSha256Hex(expectedSha256).empty() && isHttpsOrLoopbackUrl(url) && isHttpsOrLoopbackUrl(alternate);
        bool second = mirrored && preferAlternate(url,alternate,timeoutMs);
        auto download=[&] {
            return downloadUpdatePackageInternal(second ? alternate : url, expectedSha256, onProgress,
                nullptr, timeoutMs > 0 ? timeoutMs : 15000, onStagingDir);
        };
        auto r=download();
        // A transport failure may switch lines. Never bypass an integrity failure.
        if (mirrored && (r.status==DownloadStatus::NetworkError || r.status==DownloadStatus::HttpError)) {
            second=!second;
            emittedZero=false;
            lastEmittedBytes=0;
            r=download();
        }

        writeStdoutLine(Json{
            {"type", "result"},
            {"status", downloadStatusToString(r.status)},
            {"usedAlternate", second},
            {"filePath", wideToUtf8(r.filePath)},
            {"sha256", wideToUtf8(r.sha256)},
            {"bytesDownloaded", r.bytesDownloaded},
            {"httpStatus", r.httpStatus},
            {"message", wideToUtf8(r.message)},
            {"errorDetail", wideToUtf8(r.errorDetail)},
            {"signatureVerified", r.signatureVerified},
            {"signerName", wideToUtf8(r.signerName)}
        });
        return 0;
    }

    return 1;
}

UpdateCheckResult checkForUpdatesIsolated(
    const std::wstring& sourceInput,
    const std::wstring& currentVersion,
    const std::atomic<bool>* cancel,
    int timeoutMs) {
    UpdateCheckResult result;
    result.checkedAt = formatLocalNow();
    if (auto cur = parseSemVer(currentVersion)) result.currentVersion = cur->toString();
    else result.currentVersion = currentVersion.empty() ? std::wstring(kAppVersion) : currentVersion;

    if (cancel && cancel->load(std::memory_order_acquire)) {
        result.status = UpdateStatus::Cancelled;
        result.message = L"已取消检查更新";
        return result;
    }

    if (trimWide(sourceInput).empty()) {
        result.status = UpdateStatus::NotConfigured;
        result.message = L"未配置更新源，请填写 GitHub 仓库或 JSON 清单地址";
        return result;
    }

    if (!normalizeUpdateSourceUrl(sourceInput)) {
        result.status = UpdateStatus::NotConfigured;
        result.message = L"更新源地址格式无效，仅支持 GitHub 仓库或 http(s):// 地址";
        result.errorDetail = L"Invalid update source URL";
        return result;
    }

    if (timeoutMs <= 0) timeoutMs = 10000;
    timeoutMs = std::clamp(timeoutMs, 500, 60000);

    const std::wstring exePath = currentExecutablePath();
    if (exePath.empty()) {
        result.status = UpdateStatus::NetworkError;
        result.message = L"无法定位当前程序路径";
        result.errorDetail = L"GetModuleFileNameW failed";
        return result;
    }

    const std::wstring args =
        L"--helper-check-update --url " + quoteWindowsArg(sourceInput) +
        L" --current " + quoteWindowsArg(result.currentVersion) +
        L" --timeout " + std::to_wstring(timeoutMs);

    FileHandle childJob;
    FileHandle childProc;
    FileHandle readPipe;
    DWORD spawnErr = 0;
    if (!spawnHelperWithStdoutPipe(exePath, args, childProc, childJob, readPipe, spawnErr)) {
        result.status = UpdateStatus::NetworkError;
        result.message = L"无法启动更新检查辅助进程";
        result.errorDetail = L"CreateProcessW helper error " + std::to_wstring(spawnErr);
        return result;
    }

    const ULONGLONG deadline = GetTickCount64() + ULONGLONG(timeoutMs) + 5000ULL;
    std::string output;
    char chunk[4096];
    bool cancelled = false;
    bool timedOut = false;

    auto drainPipe = [&]() -> bool {
        for (;;) {
            DWORD avail = 0;
            if (!PeekNamedPipe(readPipe.h, nullptr, 0, nullptr, &avail, nullptr)) return false;
            if (avail == 0) return true;
            DWORD got = 0;
            const DWORD toRead = std::min<DWORD>(avail, sizeof(chunk));
            if (!ReadFile(readPipe.h, chunk, toRead, &got, nullptr) || got == 0) return false;
            if (output.size() + got <= kMaxPipeBytes) {
                output.append(chunk, got);
            }
        }
    };

    for (;;) {
        if (!drainPipe()) break;
        if (cancel && cancel->load(std::memory_order_acquire)) {
            cancelled = true;
            TerminateProcess(childProc.h, 1);
            WaitForSingleObject(childProc.h, 2000);
            break;
        }
        if (GetTickCount64() >= deadline) {
            timedOut = true;
            TerminateProcess(childProc.h, 1);
            WaitForSingleObject(childProc.h, 2000);
            break;
        }
        const DWORD wait = WaitForSingleObject(childProc.h, 50);
        if (wait == WAIT_OBJECT_0) {
            drainPipe();
            break;
        }
    }
    if (!cancelled && !timedOut) {
        WaitForSingleObject(childProc.h, 2000);
    }

    if (cancelled) {
        result.status = UpdateStatus::Cancelled;
        result.message = L"已取消检查更新";
        result.errorDetail = L"Cancelled";
        return result;
    }

    if (timedOut) {
        result.status = UpdateStatus::NetworkError;
        result.message = L"检查更新超时，请检查网络连接或代理设置";
        result.errorDetail = L"Helper check timed out";
        return result;
    }

    // Parse last non-empty JSON line emitted by child.
    std::string_view view(output);
    while (!view.empty() && (view.back() == '\n' || view.back() == '\r' || view.back() == ' ')) {
        view.remove_suffix(1);
    }
    const size_t lastNl = view.rfind('\n');
    const std::string_view lastLine = lastNl == std::string_view::npos ? view : view.substr(lastNl + 1);

    Json parsed;
    try {
        parsed = Json::parse(lastLine.begin(), lastLine.end(), nullptr, false);
    } catch (...) {
        parsed = Json(Json::value_t::discarded);
    }
    if (parsed.is_discarded() || !parsed.is_object() || !parsed.contains("status") || !parsed["status"].is_string()) {
        result.status = UpdateStatus::NetworkError;
        result.message = L"检查更新辅助进程返回异常，请重试";
        result.errorDetail = L"Invalid helper JSON output";
        return result;
    }

    result.status = updateStatusFromString(parsed["status"].get_ref<const std::string&>());
    if (auto s = jsonString(parsed, "currentVersion"); !s.empty()) result.currentVersion = std::move(s);
    result.latestVersion = jsonString(parsed, "latestVersion");
    result.releaseName = jsonString(parsed, "releaseName");
    result.releaseNotes = jsonString(parsed, "releaseNotes");
    result.downloadUrl = jsonString(parsed, "downloadUrl");
    result.pageUrl = jsonString(parsed, "pageUrl");
    result.sha256 = jsonString(parsed, "sha256");
    result.publishedAt = jsonString(parsed, "publishedAt");
    if (auto s = jsonString(parsed, "checkedAt"); !s.empty()) result.checkedAt = std::move(s);
    if (auto it = parsed.find("httpStatus"); it != parsed.end() && it->is_number_integer()) {
        result.httpStatus = it->get<int>();
    }
    result.message = jsonString(parsed, "message");
    result.errorDetail = jsonString(parsed, "errorDetail");
    if (auto it = parsed.find("directExecutable"); it != parsed.end() && it->is_boolean()) {
        result.directExecutable = it->get<bool>();
    }
    if (auto it = parsed.find("isHttpsDownload"); it != parsed.end() && it->is_boolean()) {
        result.isHttpsDownload = it->get<bool>();
    }
    return result;
}

UpdateDownloadResult downloadUpdatePackageIsolated(
    const std::wstring& url,
    const std::wstring& expectedSha256,
    const DownloadProgressCallback& onProgress,
    const std::atomic<bool>* cancel,
    int timeoutMs,
    const std::wstring& alternateUrl) {
    UpdateDownloadResult result;

    if (cancel && cancel->load(std::memory_order_acquire)) {
        result.status = DownloadStatus::Cancelled;
        result.message = L"已取消下载更新";
        result.errorDetail = L"Cancelled before start";
        return result;
    }

    if (!isSafeHttpUrl(url)) {
        result.status = DownloadStatus::NetworkError;
        result.message = L"下载地址无效，请检查更新源或改用「浏览器下载」";
        result.errorDetail = L"Invalid or unsafe download URL";
        return result;
    }

    if (!isHttpsOrLoopbackUrl(url)) {
        result.status = DownloadStatus::InsecureUrl;
        result.message = L"仅允许通过 HTTPS 安全连接执行应用内更新，请改用「浏览器下载」";
        result.errorDetail = L"Non-HTTPS non-loopback download URL rejected";
        return result;
    }

    if (timeoutMs <= 0) timeoutMs = 15000;
    timeoutMs = std::clamp(timeoutMs, 500, 120000);

    const std::wstring exePath = currentExecutablePath();
    if (exePath.empty()) {
        result.status = DownloadStatus::NetworkError;
        result.message = L"无法定位当前程序路径";
        result.errorDetail = L"GetModuleFileNameW failed";
        return result;
    }

    std::wstring args =
        L"--helper-download-update --url " + quoteWindowsArg(url) +
        L" --timeout " + std::to_wstring(timeoutMs);
    if (!alternateUrl.empty() && isHttpsOrLoopbackUrl(alternateUrl))
        args += L" --alternate " + quoteWindowsArg(alternateUrl);
    if (!trimWide(expectedSha256).empty()) {
        args += L" --sha256 " + quoteWindowsArg(expectedSha256);
    }

    FileHandle childJob;
    FileHandle childProc;
    FileHandle readPipe;
    DWORD spawnErr = 0;
    if (!spawnHelperWithStdoutPipe(exePath, args, childProc, childJob, readPipe, spawnErr)) {
        result.status = DownloadStatus::NetworkError;
        result.message = L"无法启动更新下载辅助进程";
        result.errorDetail = L"CreateProcessW helper error " + std::to_wstring(spawnErr);
        return result;
    }

    constexpr ULONGLONG kDownloadHardTimeoutMs = 1800000ULL; // 30 minutes
    const ULONGLONG hardDeadline = GetTickCount64() + kDownloadHardTimeoutMs + 10000ULL;
    ULONGLONG idleDeadline = std::min(GetTickCount64() + ULONGLONG(timeoutMs) + 5000ULL, hardDeadline);
    std::string lineBuf;
    std::wstring announcedStagingDir;
    bool gotResult = false;
    bool cancelled = false;
    bool timedOut = false;
    char chunk[4096];

    auto processLine = [&](std::string_view line) {
        while (!line.empty() && (line.back() == '\r' || line.back() == '\n' || line.back() == ' ')) {
            line.remove_suffix(1);
        }
        if (line.empty()) return;
        Json msg;
        try {
            msg = Json::parse(line.begin(), line.end(), nullptr, false);
        } catch (...) {
            return;
        }
        if (msg.is_discarded() || !msg.is_object()) return;
        auto typeIt = msg.find("type");
        if (typeIt == msg.end() || !typeIt->is_string()) return;
        const std::string& type = typeIt->get_ref<const std::string&>();

        if (type == "staging") {
            const auto dir = jsonString(msg, "dir");
            if (isTempUpdateStagingDir(dir)) {
                announcedStagingDir = dir;
            }
            idleDeadline = std::min(GetTickCount64() + ULONGLONG(timeoutMs) + 5000ULL, hardDeadline);
        } else if (type == "progress") {
            uint64_t down = 0, total = 0;
            if (auto it = msg.find("downloaded"); it != msg.end() && it->is_number_unsigned()) down = it->get<uint64_t>();
            if (auto it = msg.find("total"); it != msg.end() && it->is_number_unsigned()) total = it->get<uint64_t>();
            idleDeadline = std::min(GetTickCount64() + ULONGLONG(timeoutMs) + 5000ULL, hardDeadline);
            if (onProgress) onProgress(down, total);
        } else if (type == "result") {
            if (auto it = msg.find("status"); it != msg.end() && it->is_string()) {
                result.status = downloadStatusFromString(it->get_ref<const std::string&>());
            }
            result.usedAlternate = msg.value("usedAlternate", false);
            result.filePath = jsonString(msg, "filePath");
            result.sha256 = jsonString(msg, "sha256");
            if (auto it = msg.find("bytesDownloaded"); it != msg.end() && it->is_number_unsigned()) {
                result.bytesDownloaded = it->get<uint64_t>();
            }
            if (auto it = msg.find("httpStatus"); it != msg.end() && it->is_number_integer()) {
                result.httpStatus = it->get<int>();
            }
            result.message = jsonString(msg, "message");
            result.errorDetail = jsonString(msg, "errorDetail");
            if (auto it = msg.find("signatureVerified"); it != msg.end() && it->is_boolean()) {
                result.signatureVerified = it->get<bool>();
            }
            result.signerName = jsonString(msg, "signerName");
            gotResult = true;
        }
    };

    auto processBufferedLines = [&]() {
        size_t pos = 0;
        for (;;) {
            const size_t nl = lineBuf.find('\n', pos);
            if (nl == std::string::npos) break;
            processLine(std::string_view(lineBuf).substr(pos, nl - pos));
            pos = nl + 1;
        }
        if (pos > 0) lineBuf.erase(0, pos);
    };

    auto drainPipe = [&]() -> bool {
        for (;;) {
            DWORD avail = 0;
            if (!PeekNamedPipe(readPipe.h, nullptr, 0, nullptr, &avail, nullptr)) return false;
            if (avail == 0) return true;
            DWORD got = 0;
            const DWORD toRead = std::min<DWORD>(avail, sizeof(chunk));
            if (!ReadFile(readPipe.h, chunk, toRead, &got, nullptr) || got == 0) return false;
            if (lineBuf.size() + got <= kMaxPipeBytes) {
                lineBuf.append(chunk, got);
                processBufferedLines();
            }
        }
    };

    for (;;) {
        if (!drainPipe()) break;
        if (cancel && cancel->load(std::memory_order_acquire)) {
            cancelled = true;
            TerminateProcess(childProc.h, 1);
            WaitForSingleObject(childProc.h, 2000);
            drainPipe();
            break;
        }
        if (GetTickCount64() >= idleDeadline) {
            timedOut = true;
            TerminateProcess(childProc.h, 1);
            WaitForSingleObject(childProc.h, 2000);
            drainPipe();
            break;
        }
        const DWORD wait = WaitForSingleObject(childProc.h, 50);
        if (wait == WAIT_OBJECT_0) {
            drainPipe();
            break;
        }
    }
    if (!cancelled && !timedOut) {
        WaitForSingleObject(childProc.h, 2000);
    }

    if (!lineBuf.empty()) {
        processLine(lineBuf);
        lineBuf.clear();
    }

    if (cancelled) {
        if (!announcedStagingDir.empty() && isTempUpdateStagingDir(announcedStagingDir)) {
            removeFlatDirBestEffort(announcedStagingDir);
        }
        result.status = DownloadStatus::Cancelled;
        result.filePath.clear();
        result.message = L"已取消下载更新";
        result.errorDetail = L"Cancelled";
        return result;
    }

    if (timedOut) {
        if (!announcedStagingDir.empty() && isTempUpdateStagingDir(announcedStagingDir)) {
            removeFlatDirBestEffort(announcedStagingDir);
        }
        result.status = DownloadStatus::NetworkError;
        result.filePath.clear();
        result.message = L"下载更新超时，请检查网络连接或改用「浏览器下载」";
        result.errorDetail = L"Helper download timed out";
        return result;
    }

    if (!gotResult) {
        if (!announcedStagingDir.empty() && isTempUpdateStagingDir(announcedStagingDir)) {
            removeFlatDirBestEffort(announcedStagingDir);
        }
        result.status = DownloadStatus::NetworkError;
        result.filePath.clear();
        result.message = L"下载更新辅助进程异常退出，请重试或改用「浏览器下载」";
        result.errorDetail = L"Missing helper result JSON";
        return result;
    }

    if (result.status != DownloadStatus::Success &&
        !announcedStagingDir.empty() && isTempUpdateStagingDir(announcedStagingDir)) {
        removeFlatDirBestEffort(announcedStagingDir);
    }

    return result;
}
