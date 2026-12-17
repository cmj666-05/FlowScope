#include "platform.hpp"
#include "common.hpp"
#include "version.hpp"
#include "settings_codec.hpp"
#include <shlobj.h>
#include <shellapi.h>
#include <sddl.h>
#include <taskschd.h>
#include <algorithm>
#include <cstdio>
#include <cwchar>
#include <cstdint>
#include <iterator>
#include <mutex>
#include <optional>
#include <string_view>
#include <vector>

namespace {
constexpr wchar_t runKey[] = L"Software\\Microsoft\\Windows\\CurrentVersion\\Run";
constexpr wchar_t runName[] = L"FlowScope";
template<class T> class ComPtr {
    T* value{};
public:
    ComPtr() = default;
    ComPtr(const ComPtr&) = delete;
    ComPtr& operator=(const ComPtr&) = delete;
    ~ComPtr() { if (value) value->Release(); }
    T* get() const { return value; }
    T* operator->() const { return value; }
    T** out() { return &value; }
};
class Bstr {
    BSTR value;
public:
    explicit Bstr(const std::wstring& text) : value(SysAllocString(text.c_str())) {}
    ~Bstr() { SysFreeString(value); }
    operator BSTR() const { return value; }
};
std::wstring currentUserSid() {
    HANDLE token{};
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token)) return {};
    DWORD size{};
    GetTokenInformation(token, TokenUser, nullptr, 0, &size);
    std::vector<BYTE> data(size);
    LPWSTR text{};
    std::wstring sid;
    if (size && GetTokenInformation(token, TokenUser, data.data(), size, &size) &&
        ConvertSidToStringSidW(reinterpret_cast<TOKEN_USER*>(data.data())->User.Sid, &text)) {
        sid = text; LocalFree(text);
    }
    CloseHandle(token);
    return sid;
}
struct TaskConnection {
    ComPtr<ITaskService> service;
    ComPtr<ITaskFolder> folder;
    TaskConnection() {
        VARIANT empty{};
        if (SUCCEEDED(CoCreateInstance(CLSID_TaskScheduler, nullptr, CLSCTX_INPROC_SERVER,
                IID_ITaskService, reinterpret_cast<void**>(service.out()))) &&
            SUCCEEDED(service->Connect(empty, empty, empty, empty)))
            service->GetFolder(Bstr(L"\\"), folder.out());
    }
    bool ready() const { return folder.get() != nullptr; }
};
bool makeStartupTask(ITaskService* service, const std::wstring& sid, const std::wstring& path, ITaskDefinition** result) {
    if (sid.empty() || path.empty() || FAILED(service->NewTask(0, result))) return false;
    auto* task = *result;
    ComPtr<IRegistrationInfo> info;
    ComPtr<IPrincipal> principal;
    ComPtr<ITaskSettings> settings;
    ComPtr<ITriggerCollection> triggers;
    ComPtr<ITrigger> trigger;
    ComPtr<ILogonTrigger> logon;
    ComPtr<IActionCollection> actions;
    ComPtr<IAction> action;
    ComPtr<IExecAction> exec;
    const auto directory = fsutil::parentDirectory(path);
    return SUCCEEDED(task->get_RegistrationInfo(info.out())) &&
        SUCCEEDED(info->put_Description(Bstr(L"FlowScope " FLOWSCOPE_VERSION_WSTR L"：当前用户登录后以管理员权限启动流量监控。"))) &&
        SUCCEEDED(task->get_Principal(principal.out())) &&
        SUCCEEDED(principal->put_UserId(Bstr(sid))) &&
        SUCCEEDED(principal->put_LogonType(TASK_LOGON_INTERACTIVE_TOKEN)) &&
        SUCCEEDED(principal->put_RunLevel(TASK_RUNLEVEL_HIGHEST)) &&
        SUCCEEDED(task->get_Settings(settings.out())) &&
        SUCCEEDED(settings->put_Enabled(VARIANT_TRUE)) &&
        SUCCEEDED(settings->put_StartWhenAvailable(VARIANT_TRUE)) &&
        SUCCEEDED(settings->put_DisallowStartIfOnBatteries(VARIANT_FALSE)) &&
        SUCCEEDED(settings->put_StopIfGoingOnBatteries(VARIANT_FALSE)) &&
        SUCCEEDED(settings->put_ExecutionTimeLimit(Bstr(L"PT0S"))) &&
        SUCCEEDED(settings->put_MultipleInstances(TASK_INSTANCES_IGNORE_NEW)) &&
        SUCCEEDED(task->get_Triggers(triggers.out())) &&
        SUCCEEDED(triggers->Create(TASK_TRIGGER_LOGON, trigger.out())) &&
        SUCCEEDED(trigger->QueryInterface(IID_ILogonTrigger, reinterpret_cast<void**>(logon.out()))) &&
        SUCCEEDED(logon->put_UserId(Bstr(sid))) &&
        SUCCEEDED(logon->put_Delay(Bstr(L"PT3S"))) &&
        SUCCEEDED(logon->put_Enabled(VARIANT_TRUE)) &&
        SUCCEEDED(task->get_Actions(actions.out())) &&
        SUCCEEDED(actions->Create(TASK_ACTION_EXEC, action.out())) &&
        SUCCEEDED(action->QueryInterface(IID_IExecAction, reinterpret_cast<void**>(exec.out()))) &&
        SUCCEEDED(exec->put_Path(Bstr(path))) &&
        SUCCEEDED(exec->put_Arguments(Bstr(L"--startup"))) &&
        (directory.empty() || SUCCEEDED(exec->put_WorkingDirectory(Bstr(directory))));
}
bool registeredStartup() {
    TaskConnection scheduler;
    const auto sid = currentUserSid(), path = fsutil::currentExecutablePath();
    if (!scheduler.ready() || sid.empty() || path.empty()) return false;
    ComPtr<IRegisteredTask> registered;
    ComPtr<ITaskDefinition> task;
    ComPtr<IPrincipal> principal;
    ComPtr<IActionCollection> actions;
    ComPtr<IAction> action;
    ComPtr<IExecAction> exec;
    VARIANT_BOOL enabled{}; TASK_RUNLEVEL_TYPE level{};
    if (FAILED(scheduler.folder->GetTask(Bstr(L"FlowScope-" + sid), registered.out())) ||
        FAILED(registered->get_Enabled(&enabled)) || enabled != VARIANT_TRUE ||
        FAILED(registered->get_Definition(task.out())) || FAILED(task->get_Principal(principal.out())) ||
        FAILED(principal->get_RunLevel(&level)) || level != TASK_RUNLEVEL_HIGHEST ||
        FAILED(task->get_Actions(actions.out())) || FAILED(actions->get_Item(1, action.out())) ||
        FAILED(action->QueryInterface(IID_IExecAction, reinterpret_cast<void**>(exec.out())))) return false;
    BSTR installed{}, arguments{};
    const bool matches = SUCCEEDED(exec->get_Path(&installed)) && installed &&
        CompareStringOrdinal(installed, -1, path.c_str(), -1, TRUE) == CSTR_EQUAL &&
        SUCCEEDED(exec->get_Arguments(&arguments)) && arguments && std::wstring(arguments) == L"--startup";
    SysFreeString(installed); SysFreeString(arguments);
    return matches;
}
bool legacyStartupEnabled() {
    wchar_t command[32768]{}; DWORD size = sizeof(command);
    return RegGetValueW(HKEY_CURRENT_USER, runKey, runName, RRF_RT_REG_SZ, nullptr, command, &size) == ERROR_SUCCESS && command[0];
}
bool removeLegacyStartup() {
    const auto status = RegDeleteKeyValueW(HKEY_CURRENT_USER, runKey, runName);
    return status == ERROR_SUCCESS || status == ERROR_FILE_NOT_FOUND || status == ERROR_PATH_NOT_FOUND;
}
bool configureStartup(bool enabled) {
    TaskConnection scheduler;
    const auto sid = currentUserSid();
    if (!scheduler.ready() || sid.empty()) return false;
    const Bstr name(L"FlowScope-" + sid);
    if (!enabled) {
        const auto status = scheduler.folder->DeleteTask(name, 0);
        return (SUCCEEDED(status) || status == HRESULT_FROM_WIN32(ERROR_FILE_NOT_FOUND) ||
            status == HRESULT_FROM_WIN32(ERROR_PATH_NOT_FOUND)) && removeLegacyStartup();
    }
    ComPtr<ITaskDefinition> task;
    if (!makeStartupTask(scheduler.service.get(), sid, fsutil::currentExecutablePath(), task.out())) return false;
    VARIANT user{}, empty{};
    const Bstr identity(sid); user.vt = VT_BSTR; user.bstrVal = identity;
    ComPtr<IRegisteredTask> registered;
    // Remove the old Run value only after the elevated task has been registered successfully.
    return SUCCEEDED(scheduler.folder->RegisterTaskDefinition(name, task.get(), TASK_CREATE_OR_UPDATE,
        user, empty, TASK_LOGON_INTERACTIVE_TOKEN, empty, registered.out())) && removeLegacyStartup();
}

std::wstring utf8OrAcpToWide(std::string_view bytes) {
    if (bytes.empty()) return {};
    if (auto out = fsutil::decodeBytesToWide(bytes, CP_UTF8, MB_ERR_INVALID_CHARS); !out.empty()) return out;
    if (auto out = fsutil::decodeBytesToWide(bytes, CP_ACP, 0); !out.empty()) return out;
    return fsutil::utf8ToWide(bytes);
}

std::optional<std::wstring> readSettingsText(const std::wstring& path) {
    HANDLE handle = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
        nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (handle == INVALID_HANDLE_VALUE) return std::nullopt;
    LARGE_INTEGER fileSize{};
    constexpr LONGLONG kMaxIniBytes = 256 * 1024;
    if (!GetFileSizeEx(handle, &fileSize) || fileSize.QuadPart < 0 || fileSize.QuadPart > kMaxIniBytes) {
        CloseHandle(handle);
        return std::nullopt;
    }
    std::string raw(size_t(fileSize.QuadPart), '\0');
    DWORD totalRead = 0;
    while (totalRead < raw.size()) {
        DWORD chunk = 0;
        if (!ReadFile(handle, raw.data() + totalRead, DWORD(raw.size() - totalRead), &chunk, nullptr) || chunk == 0) break;
        totalRead += chunk;
    }
    CloseHandle(handle);
    raw.resize(totalRead);
    if (raw.size() >= 2 && uint8_t(raw[0]) == 0xFF && uint8_t(raw[1]) == 0xFE) {
        const size_t chars = (raw.size() - 2) / 2;
        std::wstring out(chars, L'\0');
        for (size_t i = 0; i < chars; ++i) {
            out[i] = wchar_t(uint16_t(uint8_t(raw[2 + i * 2])) | (uint16_t(uint8_t(raw[3 + i * 2])) << 8));
        }
        return out;
    }
    if (raw.size() >= 2 && uint8_t(raw[0]) == 0xFE && uint8_t(raw[1]) == 0xFF) {
        const size_t chars = (raw.size() - 2) / 2;
        std::wstring out(chars, L'\0');
        for (size_t i = 0; i < chars; ++i) {
            out[i] = wchar_t((uint16_t(uint8_t(raw[2 + i * 2])) << 8) | uint16_t(uint8_t(raw[3 + i * 2])));
        }
        return out;
    }
    std::string_view view(raw);
    if (view.size() >= 3 && uint8_t(view[0]) == 0xEF && uint8_t(view[1]) == 0xBB && uint8_t(view[2]) == 0xBF) {
        view.remove_prefix(3);
    }
    return utf8OrAcpToWide(view);
}

std::wstring normalizeIniKey(std::wstring_view text) {
    std::wstring out;
    out.reserve(text.size());
    for (wchar_t c : text) {
        if (c == L'_') continue;
        if (c >= L'A' && c <= L'Z') out.push_back(wchar_t(c - L'A' + L'a'));
        else out.push_back(c);
    }
    return out;
}

std::optional<int> parseIniInt(std::wstring_view text) {
    text = fsutil::trimWide(text);
    if (text.empty()) return std::nullopt;
    size_t i = 0;
    bool neg = false;
    if (text[i] == L'-') { neg = true; ++i; }
    else if (text[i] == L'+') { ++i; }
    if (i >= text.size()) return std::nullopt;
    int64_t acc = 0;
    for (; i < text.size(); ++i) {
        if (text[i] < L'0' || text[i] > L'9') return std::nullopt;
        acc = acc * 10 + (text[i] - L'0');
        if (acc > 2147483648LL) return std::nullopt;
    }
    if (neg) acc = -acc;
    if (acc < -2147483648LL || acc > 2147483647LL) return std::nullopt;
    return int(acc);
}

bool parseIniBool(std::wstring_view text, bool fallback) {
    const auto lowered = fsutil::asciiLower(fsutil::trimWide(text));
    if (lowered.empty()) return fallback;
    if (lowered == L"1" || lowered == L"true" || lowered == L"yes" || lowered == L"on") return true;
    if (lowered == L"0" || lowered == L"false" || lowered == L"no" || lowered == L"off") return false;
    if (auto num = parseIniInt(lowered)) return *num != 0;
    return fallback;
}

std::wstring unquoteIniValue(std::wstring_view text) {
    text = fsutil::trimWide(text);
    if (text.size() >= 2 && ((text.front() == L'"' && text.back() == L'"') || (text.front() == L'\'' && text.back() == L'\''))) {
        text.remove_prefix(1);
        text.remove_suffix(1);
    }
    return std::wstring(text);
}

std::wstring sanitizeIniValue(std::wstring_view text) {
    text = fsutil::trimWide(text);
    std::wstring out;
    out.reserve(text.size());
    for (wchar_t c : text) {
        if (c == L'\r' || c == L'\n' || c == L'\0') continue;
        out.push_back(c);
    }
    return out;
}

int parseThemeMode(std::wstring_view text, int fallback) {
    if (auto n = parseIniInt(text)) return std::clamp(*n, 0, 2);
    const auto lowered = fsutil::asciiLower(fsutil::trimWide(text));
    if (lowered == L"system" || lowered == L"auto") return 0;
    if (lowered == L"light") return 1;
    if (lowered == L"dark") return 2;
    return fallback;
}
} // namespace

std::wstring defaultDirectory() {
    PWSTR path{};
    if (FAILED(SHGetKnownFolderPath(FOLDERID_LocalAppData, KF_FLAG_DEFAULT, nullptr, &path))) return {};
    std::wstring out = std::wstring(path) + L"\\FlowScope";
    CoTaskMemFree(path);
    return out;
}
int dayKey(const SYSTEMTIME& t) { return t.wYear * 10000 + t.wMonth * 100 + t.wDay; }
SYSTEMTIME fromDay(int date) {
    SYSTEMTIME t{};
    t.wYear = WORD(date / 10000); t.wMonth = WORD(date / 100 % 100); t.wDay = WORD(date % 100);
    return t;
}
int localDay(int offset) {
    SYSTEMTIME t{}; GetLocalTime(&t);
    if (!offset) return dayKey(t);
    FILETIME ft{}; SystemTimeToFileTime(&t, &ft);
    ULARGE_INTEGER at{}; at.HighPart = ft.dwHighDateTime; at.LowPart = ft.dwLowDateTime;
    at.QuadPart = uint64_t(int64_t(at.QuadPart) + int64_t(offset) * 864000000000LL);
    ft.dwHighDateTime = at.HighPart; ft.dwLowDateTime = at.LowPart;
    FileTimeToSystemTime(&ft, &t);
    return dayKey(t);
}
int localHour() { SYSTEMTIME t{}; GetLocalTime(&t); return t.wHour; }

Preferences readPreferences(const std::wstring& directory, bool checkAutostart) {
    if (directory.empty()) return {};
    Preferences p{};
    bool protectedKey = false;
    if (auto content = readSettingsText(directory + L"\\settings.ini")) {
        bool inSection = false;
        size_t pos = 0;
        while (pos <= content->size()) {
            const size_t nl = content->find(L'\n', pos);
            const size_t end = nl == std::wstring::npos ? content->size() : nl;
            auto line = fsutil::trimWide(std::wstring_view(*content).substr(pos, end - pos));
            pos = nl == std::wstring::npos ? content->size() + 1 : nl + 1;
            if (line.empty() || line.front() == L';' || line.front() == L'#') continue;
            if (line.front() == L'[' && line.back() == L']') {
                const auto section = fsutil::asciiLower(fsutil::trimWide(line.substr(1, line.size() - 2)));
                inSection = (section == L"flowscope");
                continue;
            }
            if (!inSection) continue;
            const size_t eq = line.find(L'=');
            if (eq == std::wstring_view::npos) continue;
            const auto key = normalizeIniKey(fsutil::trimWide(line.substr(0, eq)));
            const auto val = fsutil::trimWide(line.substr(eq + 1));
            if (key == L"silent") p.silent = parseIniBool(val, p.silent);
            else if (key == L"closetotray") p.closeToTray = parseIniBool(val, p.closeToTray);
            else if (key == L"retention") {
                if (auto days = parseIniInt(val)) p.retention = *days;
            } else if (key == L"elevateonlaunch") p.elevateOnLaunch = parseIniBool(val, p.elevateOnLaunch);
            else if (key == L"autocheckupdates") p.autoCheckUpdates = parseIniBool(val, p.autoCheckUpdates);
            else if (key == L"updatesourceurl") p.updateSourceUrl = sanitizeIniValue(unquoteIniValue(val));
            else if (key == L"skippedversion") p.skippedVersion = sanitizeIniValue(unquoteIniValue(val));
            else if (key == L"clashendpoint" || key == L"proxyendpoint") p.clashEndpoint = sanitizeIniValue(unquoteIniValue(val));
            else if (key == L"insights") p.insights = decodeOptions(val);
            else if (key == L"clashsecretdpapi") {
                protectedKey = true;
                p.clashSecret.clear();
                p.secretUnreadable = !openSecret(val,p.clashSecret);
                if (p.secretUnreadable) p.lockedSecret = val;
            } else if (key == L"clashsecret" || key == L"proxysecret") {
                p.legacySecret = true;
                if (!protectedKey) p.clashSecret = sanitizeIniValue(unquoteIniValue(val));
            }
            else if (key == L"etwexcludeloopback") p.etwExcludeLoopback = parseIniBool(val, p.etwExcludeLoopback);
            else if (key == L"thememode") p.themeMode = parseThemeMode(val, p.themeMode);
            else if (key == L"glassmode") p.glassMode = parseIniBool(val, p.glassMode);
            else if (key == L"highperfcache") p.highPerfCache = parseIniBool(val, p.highPerfCache);
            else if (key == L"enablediaglog") p.enableDiagLog = parseIniBool(val, p.enableDiagLog);
        }
    }
    if (fsutil::trimWide(p.updateSourceUrl).empty()) p.updateSourceUrl = kDefaultUpdateSourceUrl;
    if (p.retention != 0 && p.retention != 30 && p.retention != 90 && p.retention != 180 && p.retention != 365) p.retention = 90;
    p.themeMode = std::clamp(p.themeMode, 0, 2);
    p.autostart = checkAutostart ? registeredStartup() : false;
    return p;
}

bool savePreferences(const std::wstring& directory, Preferences p, DWORD* error) {
    if (error) *error = ERROR_SUCCESS;
    auto failed = [&](DWORD code) { if (error) *error = code; return false; };
    if (directory.empty()) return failed(ERROR_PATH_NOT_FOUND);
    CreateDirectoryW(directory.c_str(), nullptr);
    p.themeMode = std::clamp(p.themeMode, 0, 2);
    const auto file = directory + L"\\settings.ini", temp = file + L".tmp";
    std::string cipher;
    if (p.secretUnreadable && p.clashSecret.empty()) cipher = fsutil::wideToUtf8(p.lockedSecret);
    else if (!sealSecret(p.clashSecret, cipher)) return failed(GetLastError());
    const auto data = "[FlowScope]\r\nSilent=" + std::to_string(p.silent ? 1 : 0) +
        "\r\nCloseToTray=" + std::to_string(p.closeToTray ? 1 : 0) +
        "\r\nRetention=" + std::to_string(p.retention) +
        "\r\nElevateOnLaunch=" + std::to_string(p.elevateOnLaunch ? 1 : 0) +
        "\r\nAutoCheckUpdates=" + std::to_string(p.autoCheckUpdates ? 1 : 0) +
        "\r\nUpdateSourceUrl=" + fsutil::wideToUtf8(sanitizeIniValue(p.updateSourceUrl)) +
        "\r\nSkippedVersion=" + fsutil::wideToUtf8(sanitizeIniValue(p.skippedVersion)) +
        "\r\nClashEndpoint=" + fsutil::wideToUtf8(sanitizeIniValue(p.clashEndpoint)) +
        "\r\nClashSecretDPAPI=" + cipher + "\r\nInsights=" + encodeOptions(p.insights) +
        "\r\nEtwExcludeLoopback=" + std::to_string(p.etwExcludeLoopback ? 1 : 0) +
        "\r\nThemeMode=" + std::to_string(p.themeMode) +
        "\r\nGlassMode=" + std::to_string(p.glassMode ? 1 : 0) +
        "\r\nHighPerfCache=" + std::to_string(p.highPerfCache ? 1 : 0) +
        "\r\nEnableDiagLog=" + std::to_string(p.enableDiagLog ? 1 : 0) + "\r\n";
    if (data.size() > 256*1024) return failed(ERROR_FILE_TOO_LARGE);
    HANDLE handle = CreateFileW(temp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (handle == INVALID_HANDLE_VALUE) return failed(GetLastError());
    DWORD written{}, code = ERROR_SUCCESS;
    if (!WriteFile(handle, data.data(), DWORD(data.size()), &written, nullptr)) code = GetLastError();
    else if (written != data.size()) code = ERROR_WRITE_FAULT;
    else if (!FlushFileBuffers(handle)) code = GetLastError();
    CloseHandle(handle);
    if (code == ERROR_SUCCESS) {
        if (MoveFileExW(temp.c_str(), file.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) return true;
        code = GetLastError();
    }
    DeleteFileW(temp.c_str());
    return failed(code);
}

bool setStartup(bool enabled, const std::wstring& expectedUser) {
    const auto sid = currentUserSid();
    // Credentials for a different administrator must not configure another user's startup.
    if (sid.empty() || (!expectedUser.empty() && sid != expectedUser)) return false;
    if (fsutil::isCurrentProcessElevated()) return configureStartup(enabled);
    const auto path = fsutil::currentExecutablePath();
    if (path.empty()) return false;
    SHELLEXECUTEINFOW launch{};
    launch.cbSize = sizeof(launch);
    launch.fMask = SEE_MASK_NOCLOSEPROCESS | SEE_MASK_NOASYNC | SEE_MASK_FLAG_NO_UI;
    launch.lpVerb = L"runas";
    launch.lpFile = path.c_str();
    const auto parameters = std::wstring(enabled ? L"--configure-startup-on" : L"--configure-startup-off") + L" --startup-user " + sid;
    launch.lpParameters = parameters.c_str();
    launch.nShow = SW_HIDE;
    if (!ShellExecuteExW(&launch) || !launch.hProcess) return false;
    DWORD code = 1;
    const bool ok = WaitForSingleObject(launch.hProcess, INFINITE) == WAIT_OBJECT_0 &&
        GetExitCodeProcess(launch.hProcess, &code) && code == 0;
    CloseHandle(launch.hProcess);
    return ok;
}

bool migrateLegacyStartup(bool allowElevation) { return !legacyStartupEnabled() || (allowElevation && setStartup(true)); }

bool isSystemDarkMode() {
    DWORD value = 1;
    DWORD size = sizeof(value);
    const auto status = RegGetValueW(
        HKEY_CURRENT_USER,
        L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize",
        L"AppsUseLightTheme",
        RRF_RT_REG_DWORD,
        nullptr,
        &value,
        &size);
    return status == ERROR_SUCCESS && value == 0;
}

void appendDiagLog(const std::wstring& directory, bool enabled, std::wstring_view line) {
    if (!enabled || directory.empty() || line.empty()) return;
    static std::mutex logLock;
    std::lock_guard<std::mutex> lock(logLock);
    CreateDirectoryW(directory.c_str(), nullptr);
    const auto path = directory + L"\\flowscope.log";
    constexpr ULONGLONG kMaxLogBytes = 512ULL * 1024ULL;
    WIN32_FILE_ATTRIBUTE_DATA attr{};
    if (GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &attr)) {
        const ULONGLONG size = (ULONGLONG(attr.nFileSizeHigh) << 32) | attr.nFileSizeLow;
        if (size >= kMaxLogBytes) {
            const auto backup = directory + L"\\flowscope.log.1";
            if (!MoveFileExW(path.c_str(), backup.c_str(), MOVEFILE_REPLACE_EXISTING)) {
                HANDLE hTrunc = CreateFileW(path.c_str(), GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE,
                    nullptr, TRUNCATE_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
                if (hTrunc != INVALID_HANDLE_VALUE) CloseHandle(hTrunc);
            }
        }
    }
    SYSTEMTIME st{};
    GetLocalTime(&st);
    char prefix[64]{};
    const int prefixLen = std::snprintf(prefix, sizeof(prefix), "[%04u-%02u-%02u %02u:%02u:%02u.%03u] ",
        unsigned(st.wYear), unsigned(st.wMonth), unsigned(st.wDay),
        unsigned(st.wHour), unsigned(st.wMinute), unsigned(st.wSecond), unsigned(st.wMilliseconds));
    std::wstring clean;
    clean.reserve(line.size());
    for (wchar_t c : line) {
        if (c == L'\r' || c == L'\n') clean.push_back(L' ');
        else if (c != L'\0') clean.push_back(c);
    }
    std::string payload;
    if (prefixLen > 0) payload.append(prefix, size_t(prefixLen));
    payload += fsutil::wideToUtf8(clean);
    payload += "\r\n";
    HANDLE h = CreateFileW(path.c_str(), FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE,
        nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return;
    DWORD written{};
    WriteFile(h, payload.data(), DWORD(payload.size()), &written, nullptr);
    CloseHandle(h);
}
