#pragma once
#include "version.hpp"

#include <atomic>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <vector>

inline constexpr wchar_t kAppVersion[] = FLOWSCOPE_VERSION_WSTR;
inline constexpr wchar_t kDefaultUpdateSourceUrl[] = L"https://flow.cmjjj.com/flowscope/latest.json";

inline constexpr wchar_t kGitHubUpdateSourceUrl[] = L"https://api.github.com/repos/cmj666-05/FlowScope/releases/latest";
inline constexpr wchar_t kDirectReleaseBase[] = L"https://flow.cmjjj.com/flowscope/";
inline constexpr wchar_t kGitHubReleaseBase[] = L"https://github.com/cmj666-05/FlowScope/releases/download/v";

enum class UpdateStatus {
    NotConfigured,
    UpToDate,
    UpdateAvailable,
    NetworkError,
    HttpError,
    RateLimited,
    ParseError,
    Cancelled
};

enum class DownloadStatus {
    Success,
    Cancelled,
    NetworkError,
    HttpError,
    InvalidPackage,
    HashMismatch,
    IoError,
    InsecureUrl,
    InvalidSignature
};

struct SemVer {
    int major{};
    int minor{};
    int patch{};
    std::vector<std::wstring> prerelease; // Empty indicates a stable release.

    bool isPrerelease() const { return !prerelease.empty(); }
    std::wstring toString() const;
    friend bool operator==(const SemVer&, const SemVer&) = default;
};

struct UpdateCheckResult {
    UpdateStatus status{UpdateStatus::NotConfigured};
    std::wstring currentVersion{kAppVersion};
    std::wstring latestVersion; // Normalized SemVer without leading 'v', e.g. L"1.4.0".
    std::wstring releaseName;   // Human-readable release title.
    std::wstring releaseNotes;  // Changelog / release body text.
    std::wstring downloadUrl;   // Validated http(s):// asset or download URL (falls back to pageUrl).
    std::wstring alternateUrl; // Same official release, same SHA-256 only.
    std::wstring pageUrl;       // Validated http(s):// release page URL.
    std::wstring sha256;        // Optional lowercase 64-hex SHA-256 from manifest (empty if absent/invalid).
    std::wstring publishedAt;   // Publication date/time (ISO-8601 YYYY-MM-DDT... normalized to YYYY-MM-DD).
    std::wstring checkedAt;     // Local check timestamp formatted as L"YYYY-MM-DD HH:MM:SS".
    int httpStatus{};           // HTTP status code (e.g. 200, 403, 404); 0 if no HTTP response.
    std::wstring message;       // Concise Chinese user-facing status message.
    std::wstring errorDetail;   // Technical details for diagnostics/troubleshooting.
    bool directExecutable{};    // True ONLY if downloadUrl resolves to a direct .exe binary (not .zip/.msi/page fallback).
    bool isHttpsDownload{};     // True if downloadUrl uses https:// or loopback http://.

    std::wstring preferredUrl() const {
        return !downloadUrl.empty() ? downloadUrl : pageUrl;
    }
};

struct UpdateDownloadResult {
    DownloadStatus status{DownloadStatus::NetworkError};
    std::wstring filePath;     // Path to verified staged payload.exe on Success; empty otherwise.
    std::wstring sha256;       // Computed lowercase 64-hex SHA-256 of downloaded file.
    uint64_t bytesDownloaded{};
    int httpStatus{};
    std::wstring message;      // Concise Chinese user-facing status message.
    std::wstring errorDetail;  // Technical details for diagnostics/troubleshooting.
    bool usedAlternate{};
    bool signatureVerified{};  // True if Authenticode signature passed WinVerifyTrust.
    std::wstring signerName;   // Optional signer display name when signatureVerified is true.
};

using DownloadProgressCallback = std::function<void(uint64_t downloaded, uint64_t totalBytes)>;

struct ApplyUpdateLaunchResult {
    bool started{};
    bool userCancelled{};
    std::wstring message;
    std::wstring errorDetail;
};

// Parse SemVer 2.0.0 string (accepts optional leading 'v'/'V' and optional "+build" metadata).
// Rejects malformed versions, negative/overflow components, or leading zeros in numeric fields.
std::optional<SemVer> parseSemVer(const std::wstring& text);

// SemVer 2.0.0 precedence comparison: returns < 0 if a < b, 0 if a == b, > 0 if a > b.
// Prerelease versions always sort lower than the corresponding stable release.
int compareSemVer(const SemVer& a, const SemVer& b);

// Returns true iff both strings parse as valid SemVer and candidate > current.
bool isNewerVersion(const std::wstring& candidate, const std::wstring& current = kAppVersion);

// Returns true if two version strings refer to the same version (ignoring leading 'v' / whitespace).
bool isSameVersion(const std::wstring& a, const std::wstring& b);

// Strict URL validator before calling ShellExecuteW or performing HTTP requests.
// Allows ONLY http:// or https:// with a valid host, no userinfo, and no whitespace/control/unsafe chars.
bool isSafeHttpUrl(const std::wstring& url);

// Returns true ONLY for https:// URLs or http:// URLs targeting loopback (localhost / 127.0.0.1 / [::1]).
bool isHttpsOrLoopbackUrl(const std::wstring& url);

// Returns true ONLY if url is a safe http(s):// URL whose path (ignoring ?query and #fragment)
// points directly to a Windows .exe binary (not .zip/.msi/release page).
bool isDirectExecutableUrl(const std::wstring& url);

// Dynamically loads wintrust.dll + crypt32.dll (LOAD_LIBRARY_SEARCH_SYSTEM32) on demand to verify
// an Authenticode signature via WinVerifyTrust. Sets *hasSignatureOut when an embedded signature table
// (or signature error) is present and optionally extracts signer display name into *signerOut.
bool verifyFileAuthenticode(
    const std::wstring& filePath,
    bool* hasSignatureOut = nullptr,
    std::wstring* signerOut = nullptr);

// Normalize user-entered update source into a requestable http(s):// API or JSON manifest URL:
// - "owner/repo" -> "https://api.github.com/repos/owner/repo/releases/latest"
// - "https://github.com/owner/repo" (and /releases or /releases/latest) -> GitHub Releases API URL
// - Custom "https://..." or "http://..." JSON manifest URL -> returned as-is (trimmed)
// - Empty or invalid input -> std::nullopt
std::optional<std::wstring> normalizeUpdateSourceUrl(const std::wstring& input);

// Parse a GitHub Releases API JSON or custom JSON manifest body into UpdateCheckResult.
UpdateCheckResult parseUpdateManifestJson(
    const std::string& jsonBody,
    const std::wstring& currentVersion = kAppVersion,
    const std::wstring& sourceUrl = {});

// Synchronous blocking update check via WinHTTP (must be called off the UI thread).
// Checks cancel before and during network I/O so app shutdown aborts promptly without hanging.
// Never throws; always returns a structured UpdateCheckResult with Chinese `message` and `checkedAt`.
UpdateCheckResult checkForUpdates(
    const std::wstring& sourceInput,
    const std::wstring& currentVersion = kAppVersion,
    const std::atomic<bool>* cancel = nullptr,
    int timeoutMs = 10000);

// Strictly validates that filePath is a real Windows x64 PE executable (>= 64 KiB, MZ, bounded e_lfanew,
// PE\0\0, IMAGE_FILE_MACHINE_AMD64, PE32+ Magic 0x20B, Windows GUI/CUI subsystem, non-DLL).
bool isValidWindowsX64Executable(const std::wstring& filePath);

// Computes lowercase 64-hex SHA-256 of a file using Windows CNG BCrypt (returns empty on error).
std::wstring computeFileSha256(const std::wstring& filePath);

// Streams an update executable via async WinHTTP into %TEMP%\FlowScope-update-<pid>-<tick>\payload.exe,
// computes incremental SHA-256 via CNG BCrypt, validates optional expectedSha256 and PE64 headers.
// Automatically deletes the staging file/folder on any error or cancellation. Must be called off UI thread.
UpdateDownloadResult downloadUpdatePackage(
    const std::wstring& url,
    const std::wstring& expectedSha256,
    const DownloadProgressCallback& onProgress,
    const std::atomic<bool>* cancel = nullptr,
    int timeoutMs = 15000);

// Copies the current executable into the staged payload's folder as updater.exe and launches it with
// --apply-update (CreateProcessW when target dir is writable, else elevated ShellExecuteExW "runas").
ApplyUpdateLaunchResult launchSelfUpdateHelper(
    const std::wstring& stagedPayloadPath,
    const std::wstring& targetExePath = {});

// Returns true if cmdLine contains the --apply-update helper switch.
bool isApplyUpdateCommandLine(const wchar_t* cmdLine);

// Runs the native atomic self-update workflow from cmdLine: waits for old PID, re-validates PE64,
// moves target -> target.bak, copies source -> target, verifies size (restoring target.bak on failure),
// removes target.bak & staging payload, and relaunches target with --elevation-attempted.
int runApplyUpdateFromCommandLine(const wchar_t* cmdLine);

// Returns true if cmdLine invokes any updater helper subprocess mode
// (--apply-update, --helper-check-update, or --helper-download-update).
bool isUpdaterHelperCommandLine(const wchar_t* cmdLine);

// Unified updater helper dispatcher for the very first line of wWinMain (before GUI/COM/GDI+/mutex init).
int runUpdaterHelperFromCommandLine(const wchar_t* cmdLine);

// Subprocess-isolated update check: runs WinHTTP inside a short-lived CREATE_NO_WINDOW child so the
// main process never loads winhttp.dll / schannel.dll / webio.dll. Fast-paths blank/invalid/cancelled.
UpdateCheckResult checkForUpdatesIsolated(
    const std::wstring& sourceInput,
    const std::wstring& currentVersion = kAppVersion,
    const std::atomic<bool>* cancel = nullptr,
    int timeoutMs = 10000);

// Compare official stable release metadata before considering download latency.
UpdateCheckResult chooseOfficialRelease(UpdateCheckResult direct, UpdateCheckResult github);
UpdateCheckResult checkOfficialUpdates(const std::atomic<bool>* cancel = nullptr);

// Subprocess-isolated streaming download + SHA-256 + PE64 verification: runs WinHTTP and BCrypt inside
// a short-lived CREATE_NO_WINDOW child, streaming progress over an anonymous pipe. Cancelling terminates
// the child promptly and cleans its announced temp staging directory.
UpdateDownloadResult downloadUpdatePackageIsolated(
    const std::wstring& url,
    const std::wstring& expectedSha256,
    const DownloadProgressCallback& onProgress,
    const std::atomic<bool>* cancel = nullptr,
    int timeoutMs = 15000,
    const std::wstring& alternateUrl = {});

// Best-effort cleanup of leftover %TEMP%\FlowScope-update-* directories from prior updates.
void cleanupStaleUpdateDirs();
