#include <windows.h>
#include <windowsx.h>
#include <commctrl.h>
#include <dwmapi.h>
#include <psapi.h>
#include <shellapi.h>
#include <objidl.h>
#include <gdiplus.h>
#include <algorithm>
#include <atomic>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cwctype>
#include <deque>
#include <list>
#include <memory>
#include <mutex>
#include <optional>
#include <thread>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>
#include "version.hpp"
#include "common.hpp"
#include "core.hpp"
#include "history.hpp"
#include "platform.hpp"
#include "updater.hpp"
#include "ui_theme.hpp"
#include "ui_font.hpp"
#include "ui_chart_model.hpp"
#include "history_view.hpp"
#include "ui_export.hpp"
#include "ui_markdown.hpp"
#include "ui_icon_alpha.hpp"

namespace {

constexpr UINT updated = WM_APP + 8;
constexpr UINT trayEvent = WM_APP + 9;
constexpr UINT reopenEvent = WM_APP + 10;
constexpr UINT updateDoneEvent = WM_APP + 11;
constexpr UINT updateProgressEvent = WM_APP + 12;
constexpr UINT updateDownloadDoneEvent = WM_APP + 13;
constexpr UINT iconLoadedEvent = WM_APP + 14;
constexpr UINT persistDoneEvent = WM_APP + 15;
constexpr UINT vsyncTickEvent = WM_APP + 16;
constexpr UINT deferredHistoryEvent = WM_APP + 17;
constexpr UINT historyReadyEvent = WM_APP + 18;
constexpr UINT usageReadyEvent = WM_APP + 19;

constexpr UINT_PTR flushTimerId = 1;
constexpr UINT_PTR autoUpdateTimerId = 2;
constexpr UINT_PTR downloadAnimTimerId = 3;
constexpr UINT_PTR probeTimerId = 4;
constexpr UINT_PTR selfUsageTimerId = 5;

constexpr wchar_t windowClass[] = L"FlowScope.History.Main";
constexpr wchar_t popupClass[] = L"FlowScope.History.Popup";
constexpr wchar_t calendarClass[] = L"FlowScope.History.Calendar";
constexpr wchar_t releaseTitle[] = L"FlowScope · v" FLOWSCOPE_VERSION_WSTR;
constexpr wchar_t releaseWindow[] = L"FlowScope.Default." FLOWSCOPE_VERSION_WSTR;
constexpr wchar_t connecting[] = L"正在连接采集源…";

enum {
    searchId = 101, clashId, windowsId, pauseId, clearId, realtimeId, historyId, settingsId,
    spanId, sourceId, firstId, lastId, periodsId, appsId, backId, autostartId, silentId, closeId, retentionId,
    trayOpenId, traySettingsId, trayExitId, trayClashId, trayWindowsId, adminId,
    autoCheckId, updateUrlId, saveUrlId, checkUpdateId, downloadUpdateId, skipUpdateId,
    updateNotesId, updatePillId, bannerViewId, bannerDownloadId, bannerCloseId, trayCheckUpdateId,
    granDayId, granHourId, viewListId, viewLineId, viewBarId, resetUrlId,
    browserDownloadId, cancelDownloadId, bannerCancelId,
    exportBtnId, exportCsvId, exportJsonId,
    themeComboId, loopbackId, diagLogId, glassModeId, highPerfCacheId, glassQuickId, clashEndpointId, clashSecretId, saveClashId, resetClashId,
    ctxCopyNameId, ctxCopyPathId, ctxOpenFolderId, ctxViewHistoryId,
    rangeTodayId, range24hId, rangeWeekId, rangeMonthId, rangeAllId,
    historyTodayId, historyWeekId, historyMonthId, historyCustomId, historyClashId, historyWindowsId
};

constexpr unsigned interval = 850;
constexpr size_t kMaxIconCache = 256;
constexpr size_t kMaxPendingBuckets = 500;
constexpr size_t kMaxPendingAppsPerBucket = 1024;

struct SampleDetail {
    SYSTEMTIME local{};
    ULONGLONG tick{};
    double seconds{};
    bool live{};
    std::vector<std::pair<std::wstring, Bytes>> top;
};
struct Rates { double up{}, down{}; std::shared_ptr<const SampleDetail> detail; };

using RankedApps = std::vector<std::pair<std::wstring, Bytes>>;

RankedApps topAppsByUsage(const Tally& apps, size_t limit) {
    RankedApps top;
    for (const auto& [path, bytes] : apps) {
        if (!bytes.total()) continue;
        auto pos = std::find_if(top.begin(), top.end(), [&](const auto& item) {
            return bytes.total() > item.second.total() || (bytes.total() == item.second.total() && path < item.first);
        });
        if (pos == top.end() && top.size() == limit) continue;
        top.emplace(pos, path, bytes);
        if (top.size() > limit) top.pop_back();
    }
    return top;
}
struct Row { std::wstring path, name, nameLower; Bytes total, now; };
struct Frame { Tick tick; double seconds{0.85}; unsigned generation{}; SYSTEMTIME time{}; ULONGLONG polled{}; };

struct SelfUsageSampler {
    double cpuPercent{0.0};
    uint64_t displayMemBytes{0};
    uint64_t privateWorkingSetBytes{0};
    uint64_t workingSetBytes{0};
    uint64_t peakWorkingSetBytes{0};
    uint64_t privateBytes{0};
    uint64_t sysTotalMemBytes{0};
    unsigned logicalCores{1};
    bool hasPrivateWorkingSet{false};
    bool hasCpuBaseline{false};
    bool hasCpuSample{false};
    uint64_t prevProcTime{0};
    uint64_t prevSysTime{0};

    // Binary-compatible layout of Windows 11 22H2+ PROCESS_MEMORY_COUNTERS_EX2.
    struct ProcessMemoryCountersEx2Abi {
        DWORD cb;
        DWORD PageFaultCount;
        SIZE_T PeakWorkingSetSize;
        SIZE_T WorkingSetSize;
        SIZE_T QuotaPeakPagedPoolUsage;
        SIZE_T QuotaPagedPoolUsage;
        SIZE_T QuotaPeakNonPagedPoolUsage;
        SIZE_T QuotaNonPagedPoolUsage;
        SIZE_T PagefileUsage;
        SIZE_T PeakPagefileUsage;
        SIZE_T PrivateUsage;
        SIZE_T PrivateWorkingSetSize;
        ULONGLONG SharedCommitUsage;
    };

    static uint64_t fileTimeToU64(const FILETIME& ft) noexcept {
        return (uint64_t(ft.dwHighDateTime) << 32) | uint64_t(ft.dwLowDateTime);
    }

    void resetCpuBaseline() noexcept {
        cpuPercent = 0.0;
        hasCpuBaseline = false;
        hasCpuSample = false;
    }

    void sample() noexcept {
        if (logicalCores <= 1) {
            const DWORD active = GetActiveProcessorCount(ALL_PROCESSOR_GROUPS);
            if (active > 0) {
                logicalCores = unsigned(active);
            } else {
                SYSTEM_INFO si{};
                GetSystemInfo(&si);
                logicalCores = std::max(1u, unsigned(si.dwNumberOfProcessors));
            }
        }

        FILETIME ftCreate{}, ftExit{}, ftKernel{}, ftUser{};
        FILETIME ftSysIdle{}, ftSysKernel{}, ftSysUser{};
        if (GetProcessTimes(GetCurrentProcess(), &ftCreate, &ftExit, &ftKernel, &ftUser) &&
            GetSystemTimes(&ftSysIdle, &ftSysKernel, &ftSysUser)) {
            const uint64_t procTotal = fileTimeToU64(ftKernel) + fileTimeToU64(ftUser);
            const uint64_t sysTotal = fileTimeToU64(ftSysKernel) + fileTimeToU64(ftSysUser);
            if (hasCpuBaseline && sysTotal > prevSysTime && procTotal >= prevProcTime) {
                const double raw = std::clamp(
                    100.0 * double(procTotal - prevProcTime) / double(sysTotal - prevSysTime),
                    0.0, 100.0);
                cpuPercent = hasCpuSample ? (cpuPercent * 0.35 + raw * 0.65) : raw;
                hasCpuSample = true;
            }
            prevProcTime = procTotal;
            prevSysTime = sysTotal;
            hasCpuBaseline = true;
        }

        ProcessMemoryCountersEx2Abi pmc2{};
        pmc2.cb = sizeof(pmc2);
        if (K32GetProcessMemoryInfo(GetCurrentProcess(),
                                    reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&pmc2),
                                    sizeof(pmc2))) {
            workingSetBytes = uint64_t(pmc2.WorkingSetSize);
            peakWorkingSetBytes = uint64_t(pmc2.PeakWorkingSetSize);
            privateBytes = uint64_t(pmc2.PrivateUsage);
            privateWorkingSetBytes = uint64_t(pmc2.PrivateWorkingSetSize);
            hasPrivateWorkingSet = (privateWorkingSetBytes > 0);
            displayMemBytes = hasPrivateWorkingSet ? privateWorkingSetBytes : privateBytes;
        } else {
            PROCESS_MEMORY_COUNTERS_EX pmc{};
            pmc.cb = sizeof(pmc);
            if (K32GetProcessMemoryInfo(GetCurrentProcess(),
                                        reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&pmc),
                                        sizeof(pmc))) {
                workingSetBytes = uint64_t(pmc.WorkingSetSize);
                peakWorkingSetBytes = uint64_t(pmc.PeakWorkingSetSize);
                privateBytes = uint64_t(pmc.PrivateUsage);
                privateWorkingSetBytes = 0;
                hasPrivateWorkingSet = false;
                displayMemBytes = privateBytes > 0 ? privateBytes : workingSetBytes;
            }
        }

        MEMORYSTATUSEX ms{};
        ms.dwLength = sizeof(ms);
        if (GlobalMemoryStatusEx(&ms)) {
            sysTotalMemBytes = uint64_t(ms.ullTotalPhys);
        }
    }
};

std::wstring formatMemSize(uint64_t bytes) {
    const double mb = double(bytes) / (1024.0 * 1024.0);
    wchar_t buf[48];
    if (mb >= 1023.5) {
        swprintf(buf, std::size(buf), L"%.2f GB", mb / 1024.0);
    } else if (mb >= 99.95) {
        swprintf(buf, std::size(buf), L"%.0f MB", mb);
    } else {
        swprintf(buf, std::size(buf), L"%.1f MB", mb);
    }
    return buf;
}

std::wstring formatCpuPercent(double pct) {
    wchar_t buf[32];
    if (pct >= 99.95) {
        swprintf(buf, std::size(buf), L"100%%");
    } else {
        swprintf(buf, std::size(buf), L"%.1f%%", std::max(0.0, pct));
    }
    return buf;
}

struct UpdateJob {
    std::atomic<bool> cancel{false};
    std::atomic<bool> alive{true};
    std::mutex mutex;
    HWND notifyHwnd{};
    bool completed{};
    bool manual{};
    uint64_t requestId{};
    UpdateCheckResult result;
};

enum class UpdateFlowState { Idle, Downloading, Applying, Error };

struct DownloadJob {
    std::atomic<bool> cancel{false};
    std::atomic<bool> alive{true};
    std::atomic<uint64_t> downloaded{0};
    std::atomic<uint64_t> total{0};
    std::atomic<ULONGLONG> lastPostTick{0};
    std::mutex mutex;
    HWND notifyHwnd{};
    bool completed{};
    uint64_t requestId{};
    UpdateDownloadResult result;
};

std::wstring units(double n, bool speed = false) {
    static const wchar_t* scale[]{L"B", L"KiB", L"MiB", L"GiB", L"TiB", L"PiB"};
    int index = 0;
    while (n >= 1024.0 && index < 5) { n /= 1024.0; ++index; }
    wchar_t buf[80];
    swprintf(buf, std::size(buf), index == 0 ? L"%.0f %ls%ls" : L"%.1f %ls%ls", n, scale[index], speed ? L"/s" : L"");
    return buf;
}

std::wstring lower(std::wstring s) {
    for (auto& c : s) c = wchar_t(towlower(c));
    return s;
}

std::wstring formatAppName(const std::wstring& raw) {
    if (raw.empty()) return raw;
    if (raw == unknown) return appName(raw);
    std::wstring name = appName(raw);
    if (name.size() > 4) {
        const auto tail = fsutil::asciiLower(std::wstring_view(name).substr(name.size() - 4));
        if (tail == L".exe") name.resize(name.size() - 4);
    }
    return name;
}

std::wstring trimWideCopy(std::wstring_view s) {
    return std::wstring(fsutil::trimWide(s));
}

std::wstring parentHintForPath(const std::wstring& path, int levels = 1) {
    if (path.empty() || path == unknown) return {};
    std::wstring dir = fsutil::parentDirectory(path);
    if (dir.empty()) return {};
    while (dir.size() > 1 && (dir.back() == L'\\' || dir.back() == L'/')) {
        if (dir.size() == 3 && dir[1] == L':') break;
        dir.pop_back();
    }
    std::vector<std::wstring> segs;
    size_t pos = dir.size();
    for (int l = 0; l < levels && pos > 0; ++l) {
        size_t sep = dir.find_last_of(L"\\/", pos - 1);
        if (sep == std::wstring::npos) {
            segs.push_back(dir.substr(0, pos));
            break;
        }
        std::wstring part = dir.substr(sep + 1, pos - sep - 1);
        if (!part.empty()) segs.push_back(std::move(part));
        else if (sep == 2 && dir[1] == L':') {
            segs.push_back(dir.substr(0, 2));
            break;
        }
        pos = sep;
    }
    if (segs.empty()) return {};
    std::wstring out;
    for (auto it = segs.rbegin(); it != segs.rend(); ++it) {
        if (!out.empty()) out.push_back(L'\\');
        out += *it;
    }
    return out;
}

// Disambiguates duplicate app display names by appending parent folder hint (e.g. "node (backend)").
std::unordered_map<std::wstring, std::wstring> buildDisplayNameMap(const std::vector<std::wstring>& rawPaths) {
    std::unordered_map<std::wstring, std::vector<std::wstring>> groups;
    std::unordered_set<std::wstring> seen;
    for (const auto& p : rawPaths) {
        if (!seen.insert(p).second) continue;
        groups[lower(formatAppName(p))].push_back(p);
    }
    std::unordered_map<std::wstring, std::wstring> result;
    result.reserve(seen.size() * 2 + 1);
    for (const auto& [key, paths] : groups) {
        (void)key;
        if (paths.size() <= 1) {
            for (const auto& p : paths) result.emplace(p, formatAppName(p));
            continue;
        }
        std::unordered_map<std::wstring, int> hint1Count;
        for (const auto& p : paths) {
            if (p == unknown) continue;
            ++hint1Count[lower(parentHintForPath(p, 1))];
        }
        for (const auto& p : paths) {
            const auto base = formatAppName(p);
            if (p == unknown) {
                result.emplace(p, base);
                continue;
            }
            std::wstring hint = parentHintForPath(p, 1);
            if (!hint.empty() && hint1Count[lower(hint)] > 1) {
                const auto deeper = parentHintForPath(p, 2);
                if (!deeper.empty()) hint = deeper;
            }
            result.emplace(p, hint.empty() ? base : (base + L" (" + hint + L")"));
        }
    }
    return result;
}

bool relaunchElevated() {
    const auto path = fsutil::currentExecutablePath();
    if (path.empty()) return false;
    SHELLEXECUTEINFOW launch{};
    launch.cbSize = sizeof(launch);
    launch.fMask = SEE_MASK_NOASYNC | SEE_MASK_FLAG_NO_UI;
    launch.lpVerb = L"runas";
    launch.lpFile = path.c_str();
    launch.lpParameters = L"--elevation-attempted";
    launch.nShow = SW_SHOWNORMAL;
    return ShellExecuteExW(&launch) != FALSE;
}

bool copyTextToClipboard(HWND owner, const std::wstring& text) {
    if (!OpenClipboard(owner)) return false;
    EmptyClipboard();
    const size_t bytes = (text.size() + 1) * sizeof(wchar_t);
    HGLOBAL mem = GlobalAlloc(GMEM_MOVEABLE, bytes);
    if (!mem) {
        CloseClipboard();
        return false;
    }
    if (void* dst = GlobalLock(mem)) {
        memcpy(dst, text.c_str(), bytes);
        GlobalUnlock(mem);
        if (!SetClipboardData(CF_UNICODETEXT, mem)) {
            GlobalFree(mem);
            CloseClipboard();
            return false;
        }
    } else {
        GlobalFree(mem);
        CloseClipboard();
        return false;
    }
    CloseClipboard();
    return true;
}

void applyUxTheme(HWND wnd, const wchar_t* subApp) {
    if (!wnd) return;
    static auto fnSetWindowTheme = []() {
        using Fn = HRESULT(WINAPI*)(HWND, LPCWSTR, LPCWSTR);
        HMODULE mod = GetModuleHandleW(L"uxtheme.dll");
        if (!mod) mod = LoadLibraryExW(L"uxtheme.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        return mod ? reinterpret_cast<Fn>(reinterpret_cast<void*>(GetProcAddress(mod, "SetWindowTheme"))) : nullptr;
    }();
    if (fnSetWindowTheme) fnSetWindowTheme(wnd, subApp, nullptr);
}

struct BufferedPaintApi {
    using InitFn = HRESULT(WINAPI*)();
    using BeginFn = HANDLE(WINAPI*)(HDC, const RECT*, int, const void*, HDC*);
    using GetBitsFn = HRESULT(WINAPI*)(HANDLE, RGBQUAD**, int*);
    using SetAlphaFn = HRESULT(WINAPI*)(HANDLE, const RECT*, BYTE);
    using EndFn = HRESULT(WINAPI*)(HANDLE, BOOL);
    BeginFn begin{};
    GetBitsFn getBits{};
    SetAlphaFn setAlpha{};
    EndFn end{};
};

const BufferedPaintApi* getBufferedPaintApi() {
    static BufferedPaintApi api = []() {
        BufferedPaintApi a{};
        HMODULE mod = GetModuleHandleW(L"uxtheme.dll");
        if (!mod) mod = LoadLibraryExW(L"uxtheme.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (mod) {
            auto init = reinterpret_cast<BufferedPaintApi::InitFn>(reinterpret_cast<void*>(GetProcAddress(mod, "BufferedPaintInit")));
            if (init) init();
            a.begin = reinterpret_cast<BufferedPaintApi::BeginFn>(reinterpret_cast<void*>(GetProcAddress(mod, "BeginBufferedPaint")));
            a.getBits = reinterpret_cast<BufferedPaintApi::GetBitsFn>(reinterpret_cast<void*>(GetProcAddress(mod, "GetBufferedPaintBits")));
            a.setAlpha = reinterpret_cast<BufferedPaintApi::SetAlphaFn>(reinterpret_cast<void*>(GetProcAddress(mod, "BufferedPaintSetAlpha")));
            a.end = reinterpret_cast<BufferedPaintApi::EndFn>(reinterpret_cast<void*>(GetProcAddress(mod, "EndBufferedPaint")));
        }
        return a;
    }();
    return (api.begin && api.setAlpha && api.end) ? &api : nullptr;
}

struct HeaderThemeHook {
    const fs_ui::ThemePalette* const* palPtr{};
    HFONT const* fontPtr{};
    UINT const* dpiPtr{};
};

LRESULT CALLBACK glassControlSubclassProc(HWND wnd, UINT msg, WPARAM wp, LPARAM lp, UINT_PTR uid, DWORD_PTR refData) {
    if (msg == WM_NCDESTROY) {
        RemoveWindowSubclass(wnd, glassControlSubclassProc, uid);
        return DefSubclassProc(wnd, msg, wp, lp);
    }
    if (msg == WM_PAINT && GetPropW(wnd, L"FS.Glass") != nullptr) {
        if (const auto* bp = getBufferedPaintApi()) {
            PAINTSTRUCT ps{};
            HDC hdc = BeginPaint(wnd, &ps);
            RECT rc{};
            GetClientRect(wnd, &rc);
            if (rc.right > rc.left && rc.bottom > rc.top) {
                HDC memDc = nullptr;
                HANDLE hbp = bp->begin(hdc, &rc, 2 /* BPBF_TOPDOWNDIB */, nullptr, &memDc);
                if (hbp && memDc) {
                    if (refData != 0) {
                        const auto* hook = reinterpret_cast<const HeaderThemeHook*>(refData);
                        if (hook && hook->palPtr && *hook->palPtr) {
                            const auto& T = **hook->palPtr;
                            SetDCBrushColor(memDc, T.tableHeadBg);
                            FillRect(memDc, &rc, static_cast<HBRUSH>(GetStockObject(DC_BRUSH)));
                            RECT bot{rc.left, rc.bottom - 1, rc.right, rc.bottom};
                            SetDCBrushColor(memDc, T.borderCol);
                            FillRect(memDc, &bot, static_cast<HBRUSH>(GetStockObject(DC_BRUSH)));
                            const int count = Header_GetItemCount(wnd);
                            const UINT d = (hook->dpiPtr && *hook->dpiPtr) ? *hook->dpiPtr : 96;
                            const int padX = MulDiv(10, int(d), 96);
                            HFONT f = (hook->fontPtr && *hook->fontPtr) ? *hook->fontPtr : nullptr;
                            HGDIOBJ oldF = f ? SelectObject(memDc, f) : nullptr;
                            SetBkMode(memDc, TRANSPARENT);
                            for (int i = 0; i < count; ++i) {
                                RECT irc{};
                                if (!Header_GetItemRect(wnd, i, &irc)) continue;
                                if (i > 0) {
                                    RECT sep{irc.left, irc.top + 5, irc.left + 1, irc.bottom - 5};
                                    SetDCBrushColor(memDc, T.dividerCol);
                                    FillRect(memDc, &sep, static_cast<HBRUSH>(GetStockObject(DC_BRUSH)));
                                }
                                wchar_t text[128]{};
                                HDITEMW hdi{};
                                hdi.mask = HDI_TEXT | HDI_FORMAT;
                                hdi.pszText = text;
                                hdi.cchTextMax = int(std::size(text));
                                Header_GetItem(wnd, i, &hdi);
                                RECT trc{irc.left + padX, irc.top, irc.right - padX, irc.bottom - 1};
                                const bool hasSort = (wcsstr(text, L"▾") != nullptr) || (wcsstr(text, L"▴") != nullptr);
                                SetTextColor(memDc, hasSort ? T.accentBlue : T.inkMuted);
                                const UINT align = (hdi.fmt & HDF_RIGHT) ? DT_RIGHT : DT_LEFT;
                                DrawTextW(memDc, text, -1, &trc, align | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX | DT_END_ELLIPSIS);
                            }
                            if (oldF) SelectObject(memDc, oldF);
                        }
                    } else {
                        DefSubclassProc(wnd, WM_PRINTCLIENT, WPARAM(memDc), PRF_CLIENT | PRF_ERASEBKGND);
                    }
                    bp->setAlpha(hbp, nullptr, 255);
                    bp->end(hbp, TRUE);
                }
            }
            EndPaint(wnd, &ps);
            return 0;
        }
    }
    return DefSubclassProc(wnd, msg, wp, lp);
}

void applyAppDarkMode(bool dark) {
    HMODULE mod = GetModuleHandleW(L"uxtheme.dll");
    if (!mod) mod = LoadLibraryExW(L"uxtheme.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!mod) return;
    using SetPreferredAppModeFn = int(WINAPI*)(int);
    using FlushMenuThemesFn = void(WINAPI*)();
    if (auto fn = reinterpret_cast<SetPreferredAppModeFn>(
            reinterpret_cast<void*>(GetProcAddress(mod, MAKEINTRESOURCEA(135))))) {
        fn(dark ? 2 /* ForceDark */ : 3 /* ForceLight */);
    }
    if (auto fn = reinterpret_cast<FlushMenuThemesFn>(
            reinterpret_cast<void*>(GetProcAddress(mod, MAKEINTRESOURCEA(136))))) {
        fn();
    }
}

void allowDarkModeForWindow(HWND wnd, bool dark) {
    if (!wnd) return;
    HMODULE mod = GetModuleHandleW(L"uxtheme.dll");
    if (!mod) mod = LoadLibraryExW(L"uxtheme.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!mod) return;
    using AllowDarkFn = BOOL(WINAPI*)(HWND, BOOL);
    if (auto fn = reinterpret_cast<AllowDarkFn>(
            reinterpret_cast<void*>(GetProcAddress(mod, MAKEINTRESOURCEA(133))))) {
        fn(wnd, dark ? TRUE : FALSE);
    }
}

UINT queryMonitorDpiAt(POINT pt, UINT fallbackDpi) {
    static auto fnGetDpiForMonitor = []() {
        using Fn = HRESULT(WINAPI*)(HMONITOR, int, UINT*, UINT*);
        HMODULE mod = GetModuleHandleW(L"shcore.dll");
        if (!mod) mod = LoadLibraryExW(L"shcore.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        return mod ? reinterpret_cast<Fn>(reinterpret_cast<void*>(GetProcAddress(mod, "GetDpiForMonitor"))) : nullptr;
    }();
    if (fnGetDpiForMonitor) {
        HMONITOR mon = MonitorFromPoint(pt, MONITOR_DEFAULTTONEAREST);
        UINT dx = 0, dy = 0;
        if (mon && SUCCEEDED(fnGetDpiForMonitor(mon, 0 /* MDT_EFFECTIVE_DPI */, &dx, &dy)) && dx >= 72) {
            return dx;
        }
    }
    return fallbackDpi ? fallbackDpi : 96;
}

std::wstring dateLabel(int key) {
    return fs_chart::formatDayFull(key);
}

std::wstring shortDateLabel(int key) {
    return fs_chart::formatDayShort(key);
}

std::wstring hourLabel(int hour) {
    return fs_chart::formatHourClock(hour);
}

std::wstring hourRangeLabel(int hour) {
    const auto hh = (hour < 10 ? L"0" : L"") + std::to_wstring(hour);
    return hh + L":00 - " + hh + L":59";
}

std::wstring dateHourLabel(int day, int hour) {
    return shortDateLabel(day) + L" " + hourLabel(hour);
}

double niceBytesScale(uint64_t peak) {
    if (peak <= 1024) return 1024.0;
    double unit = 1024.0;
    const double val = double(peak);
    while (val > unit * 1024.0 && unit < 1024.0 * 1024.0 * 1024.0 * 1024.0) unit *= 1024.0;
    const double scaled = val / unit;
    static constexpr double steps[]{1.0, 2.0, 4.0, 5.0, 8.0, 10.0, 16.0, 20.0, 32.0, 50.0, 64.0, 100.0, 128.0, 200.0, 256.0, 512.0, 1024.0};
    for (double s : steps) {
        if (scaled <= s) return s * unit;
    }
    return std::ceil(scaled) * unit;
}

Gdiplus::Color gdipColor(COLORREF c, BYTE alpha = 255) {
    return Gdiplus::Color(alpha, GetRValue(c), GetGValue(c), GetBValue(c));
}

COLORREF lerpColor(COLORREF a, COLORREF b, float t) {
    t = std::clamp(t, 0.f, 1.f);
    const auto ch = [t](int c0, int c1) -> BYTE {
        return BYTE(std::clamp(int(std::lround(float(c0) + float(c1 - c0) * t)), 0, 255));
    };
    return RGB(ch(GetRValue(a), GetRValue(b)),
               ch(GetGValue(a), GetGValue(b)),
               ch(GetBValue(a), GetBValue(b)));
}

void addRoundRectPath(Gdiplus::GraphicsPath& path, float x, float y, float w, float h, float r) {
    if (w <= 0.f || h <= 0.f) return;
    r = std::min({r, w * 0.5f, h * 0.5f});
    if (r <= 0.25f) {
        path.AddRectangle(Gdiplus::RectF(x, y, w, h));
        return;
    }
    const float d = r * 2.f;
    path.AddArc(x, y, d, d, 180.f, 90.f);
    path.AddArc(x + w - d, y, d, d, 270.f, 90.f);
    path.AddArc(x + w - d, y + h - d, d, d, 0.f, 90.f);
    path.AddArc(x, y + h - d, d, d, 90.f, 90.f);
    path.CloseFigure();
}

void addTopRoundRectPath(Gdiplus::GraphicsPath& path, float x, float y, float w, float h, float r) {
    if (w <= 0.f || h <= 0.f) return;
    r = std::min({r, w * 0.5f, h});
    if (r <= 0.25f) {
        path.AddRectangle(Gdiplus::RectF(x, y, w, h));
        return;
    }
    const float d = r * 2.f;
    path.AddArc(x, y, d, d, 180.f, 90.f);
    path.AddArc(x + w - d, y, d, d, 270.f, 90.f);
    path.AddLine(x + w, y + r, x + w, y + h);
    path.AddLine(x + w, y + h, x, y + h);
    path.CloseFigure();
}

void addLeftRoundRectPath(Gdiplus::GraphicsPath& path, float x, float y, float w, float h, float r) {
    if (w <= 0.f || h <= 0.f) return;
    r = std::min({r, w, h * 0.5f});
    if (r <= 0.25f) {
        path.AddRectangle(Gdiplus::RectF(x, y, w, h));
        return;
    }
    const float d = r * 2.f;
    path.AddArc(x, y, d, d, 180.f, 90.f);
    path.AddLine(x + r, y, x + w, y);
    path.AddLine(x + w, y, x + w, y + h);
    path.AddLine(x + w, y + h, x + r, y + h);
    path.AddArc(x, y + h - d, d, d, 90.f, 90.f);
    path.CloseFigure();
}

void addRightRoundRectPath(Gdiplus::GraphicsPath& path, float x, float y, float w, float h, float r) {
    if (w <= 0.f || h <= 0.f) return;
    r = std::min({r, w, h * 0.5f});
    if (r <= 0.25f) {
        path.AddRectangle(Gdiplus::RectF(x, y, w, h));
        return;
    }
    const float d = r * 2.f;
    path.AddLine(x, y, x + w - r, y);
    path.AddArc(x + w - d, y, d, d, 270.f, 90.f);
    path.AddArc(x + w - d, y + h - d, d, d, 0.f, 90.f);
    path.AddLine(x + w - r, y + h, x, y + h);
    path.CloseFigure();
}

// Persistent GDI+ Font & StringFormat cache to eliminate per-draw GetObjectW + Font/StringFormat churn.
class GdipTextCache {
public:
    void clear() {
        fonts_.clear();
    }

    Gdiplus::Font* font(HDC dc, HFONT hf) {
        if (!hf || !dc) return nullptr;
        auto it = fonts_.find(hf);
        if (it != fonts_.end()) return it->second.get();
        LOGFONTW lf{};
        if (GetObjectW(hf, sizeof(lf), &lf) <= 0) return nullptr;
        auto gf = std::make_unique<Gdiplus::Font>(dc, &lf);
        if (!gf || gf->GetLastStatus() != Gdiplus::Ok) return nullptr;
        Gdiplus::Font* ptr = gf.get();
        fonts_.emplace(hf, std::move(gf));
        return ptr;
    }

    const Gdiplus::StringFormat* format(UINT flags) {
        const int alignIdx = (flags & DT_RIGHT) ? 2 : ((flags & DT_CENTER) ? 1 : 0);
        const int wrapIdx = (flags & DT_WORDBREAK) ? 1 : 0;
        const int ellipIdx = (!wrapIdx && (flags & DT_PATH_ELLIPSIS)) ? 1 : 0;
        const int idx = (alignIdx * 2 + wrapIdx) * 2 + ellipIdx;
        auto& slot = formats_[size_t(idx)];
        if (!slot) {
            slot = std::make_unique<Gdiplus::StringFormat>(Gdiplus::StringFormat::GenericTypographic());
            INT ff = slot->GetFormatFlags() | Gdiplus::StringFormatFlagsMeasureTrailingSpaces;
            if (!wrapIdx) {
                ff |= Gdiplus::StringFormatFlagsNoWrap;
                slot->SetLineAlignment(Gdiplus::StringAlignmentCenter);
                slot->SetTrimming(ellipIdx ? Gdiplus::StringTrimmingEllipsisPath : Gdiplus::StringTrimmingEllipsisCharacter);
            } else {
                slot->SetLineAlignment(Gdiplus::StringAlignmentNear);
                slot->SetTrimming(Gdiplus::StringTrimmingEllipsisWord);
            }
            slot->SetFormatFlags(ff);
            if (alignIdx == 2) slot->SetAlignment(Gdiplus::StringAlignmentFar);
            else if (alignIdx == 1) slot->SetAlignment(Gdiplus::StringAlignmentCenter);
            else slot->SetAlignment(Gdiplus::StringAlignmentNear);
        }
        return slot.get();
    }

    void resetAll() {
        fonts_.clear();
        for (auto& f : formats_) f.reset();
    }

private:
    std::unordered_map<HFONT, std::unique_ptr<Gdiplus::Font>> fonts_;
    std::unique_ptr<Gdiplus::StringFormat> formats_[12];
};

constexpr BYTE glassCardInputAddAlpha(bool isDark) noexcept {
    return isDark ? 64 : 76;
}

inline BYTE glassEditTargetAlpha(const fs_ui::ThemePalette& T, bool onCard) noexcept {
    if (!onCard) return T.glassCardAlpha;
    const int cardA = int(T.glassCardAlpha);
    const int addA = int(glassCardInputAddAlpha(T.isDark));
    return BYTE(std::clamp(addA + (cardA * (255 - addA) + 127) / 255, 0, 255));
}

struct ParentBackbufferRef {
    const HWND* parentHwnd{};
    uint32_t* const* pixelsPtr{};
    const int* widthPtr{};
    const int* heightPtr{};
    const int* stridePtr{};
    const bool* validGlassPtr{};
};

inline bool copyParentGlassSlice(HWND child, const ParentBackbufferRef& ref, uint32_t* dst, int dstW, int dstH, int dstStride = 0) noexcept {
    if (!child || !dst || dstW <= 0 || dstH <= 0) return false;
    if (!ref.parentHwnd || !*ref.parentHwnd || !ref.validGlassPtr || !*ref.validGlassPtr ||
        !ref.pixelsPtr || !*ref.pixelsPtr || !ref.widthPtr || !ref.heightPtr) {
        return false;
    }
    const int bw = *ref.widthPtr;
    const int bh = *ref.heightPtr;
    const int bStride = (ref.stridePtr && *ref.stridePtr >= bw) ? *ref.stridePtr : bw;
    if (bw <= 0 || bh <= 0 || bStride <= 0) return false;
    const int effDstStride = (dstStride >= dstW) ? dstStride : dstW;
    POINT org{0, 0};
    MapWindowPoints(child, *ref.parentHwnd, &org, 1);
    const int x0 = std::max(0, -int(org.x));
    const int y0 = std::max(0, -int(org.y));
    const int x1 = std::min(dstW, bw - int(org.x));
    const int y1 = std::min(dstH, bh - int(org.y));
    if (x0 >= x1 || y0 >= y1) return false;
    const uint32_t* src = *ref.pixelsPtr;
    const size_t rowBytes = size_t(x1 - x0) * sizeof(uint32_t);
    for (int row = y0; row < y1; ++row) {
        std::memcpy(dst + size_t(row) * size_t(effDstStride) + size_t(x0),
                    src + size_t(int(org.y) + row) * size_t(bStride) + size_t(int(org.x) + x0),
                    rowBytes);
    }
    return (x0 == 0 && y0 == 0 && x1 == dstW && y1 == dstH);
}

struct GlassEditHook {
    const fs_ui::ThemePalette* const* palPtr{};
    const bool* glassPtr{};
    ParentBackbufferRef back{};
    bool onCard{};
};

LRESULT CALLBACK glassEditSubclassProc(HWND wnd, UINT msg, WPARAM wp, LPARAM lp, UINT_PTR uid, DWORD_PTR refData) {
    if (msg == WM_NCDESTROY) {
        RemoveWindowSubclass(wnd, glassEditSubclassProc, uid);
        return DefSubclassProc(wnd, msg, wp, lp);
    }
    const auto* hook = reinterpret_cast<const GlassEditHook*>(refData);
    const bool isGlass = hook && hook->glassPtr && *hook->glassPtr && hook->palPtr && *hook->palPtr;

    if (msg == WM_SETFOCUS || msg == WM_KILLFOCUS) {
        LRESULT r = DefSubclassProc(wnd, msg, wp, lp);
        if (HWND parent = GetParent(wnd)) {
            RECT pr{};
            GetWindowRect(wnd, &pr);
            MapWindowPoints(nullptr, parent, reinterpret_cast<POINT*>(&pr), 2);
            InflateRect(&pr, 40, 16);
            InvalidateRect(parent, &pr, FALSE);
        }
        if (isGlass) InvalidateRect(wnd, nullptr, FALSE);
        return r;
    }

    if (isGlass) {
        if (msg == WM_ERASEBKGND) {
            return 1;
        }
        if (msg == WM_PAINT) {
            if (const auto* bp = getBufferedPaintApi()) {
                PAINTSTRUCT ps{};
                HDC hdc = BeginPaint(wnd, &ps);
                RECT rc{};
                GetClientRect(wnd, &rc);
                const int w = rc.right - rc.left;
                const int h = rc.bottom - rc.top;
                if (w > 0 && h > 0) {
                    HDC memDc = nullptr;
                    HANDLE hbp = bp->begin(hdc, &rc, 2 /* BPBF_TOPDOWNDIB */, nullptr, &memDc);
                    if (hbp && memDc) {
                        const auto& T = **hook->palPtr;
                        const COLORREF bgCol = T.cardBg;
                        SetDCBrushColor(memDc, bgCol);
                        FillRect(memDc, &rc, static_cast<HBRUSH>(GetStockObject(DC_BRUSH)));
                        DefSubclassProc(wnd, WM_PRINTCLIENT, WPARAM(memDc), PRF_CLIENT | PRF_ERASEBKGND);
                        GdiFlush();
                        RGBQUAD* bits = nullptr;
                        int rowLen = 0;
                        if (bp->getBits && SUCCEEDED(bp->getBits(hbp, &bits, &rowLen)) && bits && rowLen >= w) {
                            const int bgR = GetRValue(bgCol);
                            const int bgG = GetGValue(bgCol);
                            const int bgB = GetBValue(bgCol);
                            const int gR = GetRValue(T.glassCardCol);
                            const int gG = GetGValue(T.glassCardCol);
                            const int gB = GetBValue(T.glassCardCol);
                            const BYTE gA = glassEditTargetAlpha(T, hook->onCard);
                            const BYTE premulR = BYTE((gR * int(gA) + 127) / 255);
                            const BYTE premulG = BYTE((gG * int(gA) + 127) / 255);
                            const BYTE premulB = BYTE((gB * int(gA) + 127) / 255);
                            const uint32_t fallbackPx =
                                (uint32_t(gA) << 24) | (uint32_t(premulR) << 16) |
                                (uint32_t(premulG) << 8) | uint32_t(premulB);

                            const bool hasBack = hook->back.parentHwnd && *hook->back.parentHwnd &&
                                                 hook->back.validGlassPtr && *hook->back.validGlassPtr &&
                                                 hook->back.pixelsPtr && *hook->back.pixelsPtr &&
                                                 hook->back.widthPtr && hook->back.heightPtr &&
                                                 *hook->back.widthPtr > 0 && *hook->back.heightPtr > 0;
                            POINT org{0, 0};
                            int bw = 0, bh = 0, bStride = 0;
                            const uint32_t* bpixels = nullptr;
                            if (hasBack) {
                                MapWindowPoints(wnd, *hook->back.parentHwnd, &org, 1);
                                bw = *hook->back.widthPtr;
                                bh = *hook->back.heightPtr;
                                bStride = (hook->back.stridePtr && *hook->back.stridePtr >= bw) ? *hook->back.stridePtr : bw;
                                bpixels = *hook->back.pixelsPtr;
                            }

                            for (int row = 0; row < h; ++row) {
                                RGBQUAD* line = bits + size_t(row) * size_t(rowLen);
                                const int sy = int(org.y) + row;
                                const bool rowInBack = hasBack && sy >= 0 && sy < bh;
                                const uint32_t* bRow = rowInBack ? (bpixels + size_t(sy) * size_t(bStride)) : nullptr;
                                for (int col = 0; col < w; ++col) {
                                    RGBQUAD& px = line[col];
                                    const int sx = int(org.x) + col;
                                    const uint32_t p = (bRow && sx >= 0 && sx < bw) ? bRow[sx] : fallbackPx;
                                    const int diff = std::max({
                                        std::abs(int(px.rgbRed) - bgR),
                                        std::abs(int(px.rgbGreen) - bgG),
                                        std::abs(int(px.rgbBlue) - bgB)
                                    });
                                    if (diff <= 1) {
                                        px.rgbBlue     = BYTE(p & 0xFFu);
                                        px.rgbGreen    = BYTE((p >> 8) & 0xFFu);
                                        px.rgbRed      = BYTE((p >> 16) & 0xFFu);
                                        px.rgbReserved = BYTE((p >> 24) & 0xFFu);
                                    } else {
                                        const int t = std::min(96, diff);
                                        const int inv = 96 - t;
                                        const int pB = int(p & 0xFFu);
                                        const int pG = int((p >> 8) & 0xFFu);
                                        const int pR = int((p >> 16) & 0xFFu);
                                        const int pA = int((p >> 24) & 0xFFu);
                                        px.rgbRed      = BYTE((pR * inv + int(px.rgbRed)   * t + 48) / 96);
                                        px.rgbGreen    = BYTE((pG * inv + int(px.rgbGreen) * t + 48) / 96);
                                        px.rgbBlue     = BYTE((pB * inv + int(px.rgbBlue)  * t + 48) / 96);
                                        px.rgbReserved = BYTE((pA * inv + 255              * t + 48) / 96);
                                    }
                                }
                            }
                        } else {
                            bp->setAlpha(hbp, nullptr, 255);
                        }
                        bp->end(hbp, TRUE);
                    }
                }
                EndPaint(wnd, &ps);
                return 0;
            }
        }
        if (msg == WM_CHAR || msg == WM_KEYDOWN || msg == WM_KEYUP ||
            msg == WM_LBUTTONDOWN || msg == WM_LBUTTONUP ||
            msg == WM_SETTEXT || msg == WM_PASTE || msg == WM_CUT || msg == WM_CLEAR || msg == EM_SETSEL ||
            (msg == WM_MOUSEMOVE && (wp & MK_LBUTTON))) {
            LRESULT r = DefSubclassProc(wnd, msg, wp, lp);
            InvalidateRect(wnd, nullptr, FALSE);
            return r;
        }
    }
    return DefSubclassProc(wnd, msg, wp, lp);
}

struct ReusableDib32 {
    HDC dc{};
    HBITMAP bmp{};
    HGDIOBJ oldBmp{};
    uint32_t* pixels{};
    int allocW{};
    int allocH{};

    bool ensure(HDC refDc, int w, int h) {
        if (w <= 0 || h <= 0) return false;
        if (dc && bmp && pixels && allocW >= w && allocH >= h) return true;
        release();
        const int capW = std::max(w, (w + 63) & ~63);
        const int capH = std::max(h, (h + 31) & ~31);
        dc = CreateCompatibleDC(refDc);
        if (!dc) return false;
        BITMAPINFO bmi{};
        bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
        bmi.bmiHeader.biWidth = capW;
        bmi.bmiHeader.biHeight = -capH;
        bmi.bmiHeader.biPlanes = 1;
        bmi.bmiHeader.biBitCount = 32;
        bmi.bmiHeader.biCompression = BI_RGB;
        void* bits = nullptr;
        bmp = CreateDIBSection(refDc, &bmi, DIB_RGB_COLORS, &bits, nullptr, 0);
        if (!bmp || !bits) {
            if (bmp) { DeleteObject(bmp); bmp = nullptr; }
            DeleteDC(dc); dc = nullptr;
            return false;
        }
        oldBmp = SelectObject(dc, bmp);
        pixels = static_cast<uint32_t*>(bits);
        allocW = capW;
        allocH = capH;
        return true;
    }

    void clearRect(int w, int h, uint32_t val = 0u) noexcept {
        if (!pixels || w <= 0 || h <= 0) return;
        const int cw = std::min(w, allocW);
        const int ch = std::min(h, allocH);
        if (val == 0u && cw == allocW) {
            std::memset(pixels, 0, size_t(allocW) * size_t(ch) * sizeof(uint32_t));
            return;
        }
        for (int row = 0; row < ch; ++row) {
            std::fill_n(pixels + size_t(row) * size_t(allocW), size_t(cw), val);
        }
    }

    void release() noexcept {
        if (dc) {
            if (oldBmp) SelectObject(dc, oldBmp);
            DeleteDC(dc);
            dc = nullptr;
            oldBmp = nullptr;
        }
        if (bmp) { DeleteObject(bmp); bmp = nullptr; }
        pixels = nullptr;
        allocW = 0;
        allocH = 0;
    }

    ~ReusableDib32() {
        release();
    }
};

// Renders native Windows ClearType text directly onto a 32bpp premultiplied ARGB buffer.
// Eliminates GDI+ TextRenderingHintAntiAliasGridFit CJK hinting fractures & DPI mismatch,
// uses full subpixel ClearType on frosted glass cards (Ba >= 160), and blends smoothly to
// 3x-supersampled gamma-corrected grayscale on ultra-sheer glass areas (Ba < 160).
inline bool drawClearTypeTextOnPargb(
    ReusableDib32& scratch,
    HDC refDc,
    uint32_t* dstPixels,
    int dstW,
    int dstH,
    int dstStride,
    const RECT& clipPx,
    HFONT font,
    COLORREF textColor,
    const std::wstring& text,
    const RECT& rectPx,
    UINT dtFlags) {
    if (!dstPixels || !font || text.empty() || dstW <= 0 || dstH <= 0 || dstStride < dstW) return false;
    const int w = rectPx.right - rectPx.left;
    const int h = rectPx.bottom - rectPx.top;
    if (w <= 0 || h <= 0 || w > 4096 || h > 2048) return false;

    const int ix0 = std::max({int(rectPx.left), int(clipPx.left), 0});
    const int iy0 = std::max({int(rectPx.top), int(clipPx.top), 0});
    const int ix1 = std::min({int(rectPx.right), int(clipPx.right), dstW});
    const int iy1 = std::min({int(rectPx.bottom), int(clipPx.bottom), dstH});
    if (ix0 >= ix1 || iy0 >= iy1) return true; // completely clipped

    if (!scratch.ensure(refDc, w, h) || !scratch.dc || !scratch.pixels) return false;

    const uint32_t tr = GetRValue(textColor);
    const uint32_t tg = GetGValue(textColor);
    const uint32_t tb = GetBValue(textColor);
    const uint32_t luma = (tr * 77u + tg * 150u + tb * 29u) >> 8;
    const bool darkText = (luma < 140u);
    const uint32_t clearVal = darkText ? 0xFFFFFFFFu : 0x00000000u;

    for (int row = 0; row < h; ++row) {
        std::fill_n(scratch.pixels + size_t(row) * size_t(scratch.allocW), size_t(w), clearVal);
    }

    HGDIOBJ oldF = SelectObject(scratch.dc, font);
    SetBkMode(scratch.dc, TRANSPARENT);
    SetTextColor(scratch.dc, darkText ? RGB(0, 0, 0) : RGB(255, 255, 255));
    RECT localRc{0, 0, w, h};
    UINT mode = dtFlags | DT_NOPREFIX;
    if (!(dtFlags & DT_WORDBREAK)) {
        mode |= DT_SINGLELINE | DT_VCENTER;
        if (!(dtFlags & DT_PATH_ELLIPSIS)) mode |= DT_END_ELLIPSIS;
    }
    DrawTextW(scratch.dc, text.c_str(), int(text.size()), &localRc, mode);
    SelectObject(scratch.dc, oldF);
    GdiFlush();

    const uint32_t blankMask = darkText ? 0x00FFFFFFu : 0x00000000u;
    const int spanW = ix1 - ix0;
    const int srcOffX = ix0 - rectPx.left;

    for (int dy = iy0; dy < iy1; ++dy) {
        const uint32_t* sRow = scratch.pixels + size_t(dy - rectPx.top) * size_t(scratch.allocW) + size_t(srcOffX);
        uint32_t* dRow = dstPixels + size_t(dy) * size_t(dstStride) + size_t(ix0);
        for (int x = 0; x < spanW; ++x) {
            const uint32_t sp = sRow[x] & 0x00FFFFFFu;
            if (sp == blankMask) continue;

            uint32_t mr = (sp >> 16) & 0xFFu;
            uint32_t mg = (sp >> 8) & 0xFFu;
            uint32_t mb = sp & 0xFFu;
            if (darkText) {
                mr = 255u - mr;
                mg = 255u - mg;
                mb = 255u - mb;
            }
            const uint32_t ma = (mr * 77u + mg * 150u + mb * 29u + 128u) >> 8;
            if ((mr | mg | mb | ma) == 0u) continue;

            const uint32_t dp = dRow[x];
            const uint32_t ba = (dp >> 24) & 0xFFu;
            const uint32_t br = (dp >> 16) & 0xFFu;
            const uint32_t bg = (dp >> 8) & 0xFFu;
            const uint32_t bb = dp & 0xFFu;

            uint32_t cr = mr, cg = mg, cb = mb;
            if (ba < 160u) {
                const uint32_t t = (ba <= 60u) ? 0u : ((ba - 60u) * 255u / 100u);
                const uint32_t it = 255u - t;
                cr = (ma * it + mr * t + 127u) / 255u;
                cg = (ma * it + mg * t + 127u) / 255u;
                cb = (ma * it + mb * t + 127u) / 255u;
            }

            const uint32_t or_ = (tr * cr + br * (255u - cr) + 127u) / 255u;
            const uint32_t og_ = (tg * cg + bg * (255u - cg) + 127u) / 255u;
            const uint32_t ob_ = (tb * cb + bb * (255u - cb) + 127u) / 255u;
            uint32_t oa_ = ma + (ba * (255u - ma) + 127u) / 255u;
            const uint32_t maxRgb = std::max({or_, og_, ob_});
            if (oa_ < maxRgb) oa_ = maxRgb;
            if (oa_ > 255u) oa_ = 255u;
            dRow[x] = (oa_ << 24) | (or_ << 16) | (og_ << 8) | ob_;
        }
    }
    return true;
}

// Draws a multi-layer Liquid Glass bevel rim: subtle outer depth contour, 3-stop diagonal
// specular rim (top-left bright + bottom-right internal bounce), and an optional inner thickness ring.
void drawLiquidGlassRim(Gdiplus::Graphics& gfx, float pxX, float pxY, float pxW, float pxH, float pxR,
                        float sc, const fs_ui::ThemePalette& T, int topBoost = 0, bool thickCapsule = false) {
    if (pxW <= 1.f || pxH <= 1.f) return;
    const float inset = 0.5f * sc;
    const float innerW = std::max(1.f, pxW - inset * 2.f);
    const float innerH = std::max(1.f, pxH - inset * 2.f);
    Gdiplus::GraphicsPath path;
    addRoundRectPath(path, pxX + inset, pxY + inset, innerW, innerH, pxR);

    // 1) Delicate outer depth contour keeps translucent bright glass crisp over light backdrops.
    {
        const COLORREF contourCol = T.isDark ? RGB(2, 6, 23) : RGB(15, 23, 42);
        const BYTE contourA = T.isDark ? (thickCapsule ? 86 : 64) : (thickCapsule ? 28 : 18);
        Gdiplus::Pen contourPen(gdipColor(contourCol, contourA), std::max(1.f, 1.0f * sc));
        gfx.DrawPath(&contourPen, &path);
    }

    // 2) Diagonal 3-stop refractive specular rim (top-left primary + mid translucent + bottom-right caustic).
    {
        const BYTE topA = BYTE(std::clamp(int(T.glassSpecTopAlpha) + topBoost, 0, 255));
        const BYTE midA = BYTE(std::clamp(T.isDark ? (22 + topBoost / 4) : (78 + topBoost / 4), 0, 255));
        const BYTE botA = BYTE(std::clamp(T.isDark ? (70 + topBoost / 2) : (224 + topBoost / 3), 0, 255));
        Gdiplus::LinearGradientBrush rimGrad(
            Gdiplus::PointF(pxX, pxY),
            Gdiplus::PointF(pxX + std::max(2.f, pxW), pxY + std::max(2.f, pxH)),
            gdipColor(T.glassSpecTopCol, topA),
            gdipColor(T.glassSpecTopCol, botA));
        Gdiplus::Color colors[3] = {
            gdipColor(T.glassSpecTopCol, topA),
            gdipColor(T.glassSpecBotCol, midA),
            gdipColor(T.glassSpecTopCol, botA)
        };
        Gdiplus::REAL positions[3] = {0.0f, 0.48f, 1.0f};
        rimGrad.SetInterpolationColors(colors, positions, 3);
        rimGrad.SetWrapMode(Gdiplus::WrapModeTileFlipXY);
        const float rimW = std::max(1.f, (thickCapsule ? 1.35f : 1.15f) * sc);
        Gdiplus::Pen rimPen(&rimGrad, rimW);
        gfx.DrawPath(&rimPen, &path);
    }

    // 3) Inner curved-glass thickness highlight ring for capsules and larger cards.
    if (thickCapsule && innerW > 8.f * sc && innerH > 8.f * sc) {
        const float in2 = 1.65f * sc;
        const float w2 = std::max(1.f, pxW - in2 * 2.f);
        const float h2 = std::max(1.f, pxH - in2 * 2.f);
        const float r2 = std::max(1.f, pxR - (in2 - inset));
        Gdiplus::GraphicsPath innerPath;
        addRoundRectPath(innerPath, pxX + in2, pxY + in2, w2, h2, r2);
        const BYTE inTopA = BYTE(std::clamp(T.isDark ? (34 + topBoost / 3) : (128 + topBoost / 3), 0, 255));
        const BYTE inBotA = BYTE(std::clamp(T.isDark ? (20 + topBoost / 4) : (78 + topBoost / 4), 0, 255));
        Gdiplus::LinearGradientBrush inGrad(
            Gdiplus::PointF(pxX, pxY),
            Gdiplus::PointF(pxX, pxY + std::max(2.f, pxH)),
            gdipColor(RGB(255, 255, 255), inTopA),
            gdipColor(RGB(255, 255, 255), inBotA));
        Gdiplus::Color inCols[3] = {
            gdipColor(RGB(255, 255, 255), inTopA),
            gdipColor(RGB(255, 255, 255), 0),
            gdipColor(RGB(255, 255, 255), inBotA)
        };
        Gdiplus::REAL inPos[3] = {0.0f, 0.52f, 1.0f};
        inGrad.SetInterpolationColors(inCols, inPos, 3);
        inGrad.SetWrapMode(Gdiplus::WrapModeTileFlipXY);
        Gdiplus::Pen inPen(&inGrad, std::max(1.f, 1.0f * sc));
        gfx.DrawPath(&inPen, &innerPath);
    }
}

// Applies a real-time optical Liquid Glass droplet lens (SDF convex refraction, edge magnification,
// subtle RGB chromatic dispersion, overhead sheen, and directional specular caustics) directly on
// a local rectangle of the 32bpp premultiplied ARGB backbuffer.
void applyLiquidGlassLensOnPargb(uint32_t* pixels, int bufW, int bufH, int bufStride,
                                 const RECT& clipPx, float cx, float cy, float hx, float hy,
                                 float scale, float lensAmount, bool isDark, float velNormX,
                                 std::vector<uint32_t>& scratch) {
    if (!pixels || bufW <= 0 || bufH <= 0 || bufStride < bufW ||
        lensAmount <= 0.004f || hx <= 1.f || hy <= 1.f) {
        return;
    }
    const float sc = std::max(0.5f, scale);
    const float r = std::min(hx, hy);
    const float ax = std::max(0.f, hx - r);
    const float shadowSpread = 4.2f * sc;
    const float shadowOffsetY = 1.8f * sc;

    const int clipX0 = std::max(0, int(clipPx.left));
    const int clipY0 = std::max(0, int(clipPx.top));
    const int clipX1 = std::min(bufW, int(clipPx.right));
    const int clipY1 = std::min(bufH, int(clipPx.bottom));

    const int outPad = int(std::ceil(shadowSpread + shadowOffsetY)) + 2;
    const int outX0 = std::max(clipX0, int(std::floor(cx - hx)) - outPad);
    const int outY0 = std::max(clipY0, int(std::floor(cy - hy)) - outPad);
    const int outX1 = std::min(clipX1, int(std::ceil(cx + hx)) + outPad);
    const int outY1 = std::min(clipY1, int(std::ceil(cy + hy)) + outPad);
    if (outX1 <= outX0 || outY1 <= outY0) return;

    const int samplePad = int(std::ceil(9.5f * sc)) + 2;
    const int snapX0 = std::max(0, int(std::floor(cx - hx)) - samplePad);
    const int snapY0 = std::max(0, int(std::floor(cy - hy)) - samplePad);
    const int snapX1 = std::min(bufW, int(std::ceil(cx + hx)) + samplePad);
    const int snapY1 = std::min(bufH, int(std::ceil(cy + hy)) + samplePad);
    const int snapW = snapX1 - snapX0;
    const int snapH = snapY1 - snapY0;
    if (snapW <= 0 || snapH <= 0) return;

    const size_t need = size_t(snapW) * size_t(snapH);
    if (scratch.size() < need) scratch.resize(need);
    for (int row = 0; row < snapH; ++row) {
        std::memcpy(scratch.data() + size_t(row) * size_t(snapW),
                    pixels + size_t(snapY0 + row) * size_t(bufStride) + size_t(snapX0),
                    size_t(snapW) * sizeof(uint32_t));
    }

    const float maxSx = float(snapX1 - 1) - 0.001f;
    const float maxSy = float(snapY1 - 1) - 0.001f;
    const float minSx = float(snapX0);
    const float minSy = float(snapY0);
    const float neutralBg = isDark ? 22.f : 248.f;

    struct SampleStraight { float r, g, b, a; };
    auto sampleAt = [&](float sx, float sy) noexcept -> SampleStraight {
        const float csx = std::clamp(sx, minSx, maxSx);
        const float csy = std::clamp(sy, minSy, maxSy);
        const float lx = csx - minSx;
        const float ly = csy - minSy;
        const int x0 = int(lx);
        const int y0 = int(ly);
        const int x1 = std::min(x0 + 1, snapW - 1);
        const int y1 = std::min(y0 + 1, snapH - 1);
        const float fx = lx - float(x0);
        const float fy = ly - float(y0);
        const float w00 = (1.f - fx) * (1.f - fy);
        const float w10 = fx * (1.f - fy);
        const float w01 = (1.f - fx) * fy;
        const float w11 = fx * fy;

        const uint32_t* r0 = scratch.data() + size_t(y0) * size_t(snapW);
        const uint32_t* r1 = scratch.data() + size_t(y1) * size_t(snapW);
        const uint32_t p00 = r0[x0], p10 = r0[x1], p01 = r1[x0], p11 = r1[x1];

        const float pa = float((p00 >> 24) & 0xFFu) * w00 + float((p10 >> 24) & 0xFFu) * w10 +
                         float((p01 >> 24) & 0xFFu) * w01 + float((p11 >> 24) & 0xFFu) * w11;
        const float pr = float((p00 >> 16) & 0xFFu) * w00 + float((p10 >> 16) & 0xFFu) * w10 +
                         float((p01 >> 16) & 0xFFu) * w01 + float((p11 >> 16) & 0xFFu) * w11;
        const float pg = float((p00 >> 8) & 0xFFu) * w00 + float((p10 >> 8) & 0xFFu) * w10 +
                         float((p01 >> 8) & 0xFFu) * w01 + float((p11 >> 8) & 0xFFu) * w11;
        const float pb = float(p00 & 0xFFu) * w00 + float(p10 & 0xFFu) * w10 +
                         float(p01 & 0xFFu) * w01 + float(p11 & 0xFFu) * w11;

        if (pa <= 1.5f) {
            return {neutralBg, neutralBg, neutralBg, pa};
        }
        const float inv = 255.f / pa;
        float sr = std::min(255.f, pr * inv);
        float sg = std::min(255.f, pg * inv);
        float sb = std::min(255.f, pb * inv);
        if (pa < 28.f) {
            const float mix = (28.f - pa) / 28.f;
            sr += (neutralBg - sr) * mix;
            sg += (neutralBg - sg) * mix;
            sb += (neutralBg - sb) * mix;
        }
        return {sr, sg, sb, pa};
    };

    const float magFactor = 0.12f * lensAmount;
    const float maxRefractPx = (5.4f * sc) * lensAmount;
    const float maxDispPx = (1.65f * sc) * lensAmount;
    const float invR = 1.f / std::max(1.f, r);
    const float invRimBand = 1.f / std::max(1.5f, 3.4f * sc);
    const float invOuterBand = 1.f / std::max(1.f, 1.35f * sc);
    const float invShadowSpread = 1.f / std::max(1.f, shadowSpread);

    // Subtle velocity-coupled light vector so specular highlights shimmer as the droplet glides
    const float lxRaw = -0.56f - 0.16f * std::clamp(velNormX, -1.f, 1.f);
    const float lyRaw = -0.82f;
    const float lInv = 1.f / std::hypot(lxRaw, lyRaw);
    const float lx = lxRaw * lInv;
    const float ly = lyRaw * lInv;

    const float underR = isDark ? 205.f : 255.f;
    const float underG = isDark ? 226.f : 255.f;
    const float underB = isDark ? 255.f : 255.f;
    const float underA = (isDark ? 34.f : 112.f) * lensAmount;
    const float shadowPeakA = (isDark ? 52.f : 24.f) * lensAmount;

    for (int py = outY0; py < outY1; ++py) {
        uint32_t* dRow = pixels + size_t(py) * size_t(bufStride);
        const float dy = (float(py) + 0.5f) - cy;
        const float dySh = dy - shadowOffsetY;
        const float topArcRaw = std::clamp(1.f - (dy + hy * 0.62f) / std::max(1.f, hy * 0.85f), 0.f, 1.f);
        const float topSheenBase = topArcRaw * topArcRaw * (isDark ? 36.f : 64.f) * lensAmount;

        for (int px = outX0; px < outX1; ++px) {
            const float dx = (float(px) + 0.5f) - cx;
            const float adx = std::fabs(dx);
            const float ex = std::max(adx - ax, 0.f);
            const float distAxis = std::hypot(ex, dy);
            const float sdf = distAxis - r;

            const uint32_t dp = dRow[px];
            const float da = float((dp >> 24) & 0xFFu);
            const float dpr = float((dp >> 16) & 0xFFu);
            const float dpg = float((dp >> 8) & 0xFFu);
            const float dpb = float(dp & 0xFFu);

            if (sdf >= 0.5f) {
                // Soft ambient floating shadow outside the convex droplet
                const float sdfSh = std::hypot(ex, dySh) - r;
                if (sdfSh > -0.5f && sdfSh < shadowSpread) {
                    const float sf = 1.f - std::clamp(std::max(0.f, sdfSh) * invShadowSpread, 0.f, 1.f);
                    const float sa = shadowPeakA * sf * sf;
                    if (sa > 0.35f) {
                        const float invSa = 1.f - sa * (1.f / 255.f);
                        const float sr = isDark ? 2.f : 15.f;
                        const float sg = isDark ? 6.f : 23.f;
                        const float sb = isDark ? 23.f : 42.f;
                        const float spr = sr * (sa * (1.f / 255.f)) + dpr * invSa;
                        const float spg = sg * (sa * (1.f / 255.f)) + dpg * invSa;
                        const float spb = sb * (sa * (1.f / 255.f)) + dpb * invSa;
                        const float soa = std::min(255.f, sa + da * invSa);
                        const uint32_t or_ = uint32_t(std::clamp(int(spr + 0.5f), 0, int(soa + 0.5f)));
                        const uint32_t og_ = uint32_t(std::clamp(int(spg + 0.5f), 0, int(soa + 0.5f)));
                        const uint32_t ob_ = uint32_t(std::clamp(int(spb + 0.5f), 0, int(soa + 0.5f)));
                        const uint32_t oa_ = uint32_t(std::clamp(int(soa + 0.5f), 0, 255));
                        dRow[px] = (oa_ << 24) | (or_ << 16) | (og_ << 8) | ob_;
                    }
                }
                continue;
            }

            const float cov = std::clamp(0.5f - sdf, 0.f, 1.f);
            const float dEdge = std::max(0.f, -sdf);
            const float t = std::clamp(dEdge * invR, 0.f, 1.f);

            float nx = 0.f, ny = 0.f;
            if (distAxis > 1e-4f) {
                const float invDist = 1.f / distAxis;
                nx = (dx >= 0.f ? ex : -ex) * invDist;
                ny = dy * invDist;
            }

            // Convex meniscus profile: gentle magnifying interior + steep refractive edge curvature
            const float rimZone = std::clamp(1.f - t * (1.f / 0.60f), 0.f, 1.f);
            const float rimSq = rimZone * rimZone;
            const float rimCurve = rimSq * (2.2f - 1.2f * rimZone);
            const float refractPx = maxRefractPx * rimCurve;
            const float dispDelta = maxDispPx * rimSq;

            const float bx = cx + dx * (1.f - magFactor);
            const float by = cy + dy * (1.f - magFactor);
            const SampleStraight cG = sampleAt(bx - nx * refractPx, by - ny * refractPx);
            SampleStraight cR = cG;
            SampleStraight cB = cG;
            if (dispDelta > 0.15f) {
                const float rShift = std::max(0.f, refractPx - dispDelta);
                const float bShift = refractPx + dispDelta;
                cR = sampleAt(bx - nx * rShift, by - ny * rShift);
                cB = sampleAt(bx - nx * bShift, by - ny * bShift);
            }

            float ra = (cR.a + 2.f * cG.a + cB.a) * 0.25f;
            float pr = cR.r * (ra * (1.f / 255.f));
            float pg = cG.g * (ra * (1.f / 255.f));
            float pb = cB.b * (ra * (1.f / 255.f));

            // 1) Underlay sheer crystal glass body behind refracted content (dst-over preserves opaque text)
            if (underA > 0.25f) {
                const float invRa = 1.f - ra * (1.f / 255.f);
                const float ua = underA * invRa;
                const float uaNorm = ua * (1.f / 255.f);
                pr += underR * uaNorm;
                pg += underG * uaNorm;
                pb += underB * uaNorm;
                ra = std::min(255.f, ra + ua);
            }

            // 2) Directional specular rim highlight (top-left primary + bottom-right internal caustic)
            const float rimSharpRaw = std::clamp(1.f - dEdge * invRimBand, 0.f, 1.f);
            const float rimSharp = rimSharpRaw * rimSharpRaw;
            const float dotL = nx * lx + ny * ly;
            const float specTop = std::max(0.f, dotL);
            const float specBot = std::max(0.f, -dotL);
            const float rimGlow = rimSharp * (0.44f + 0.56f * specTop + 0.46f * specBot) +
                                  rimSq * (0.10f * specTop + 0.20f * specBot);
            const float sheenA = topSheenBase * (1.f - rimSharp * 0.45f);
            const float specA = std::clamp(rimGlow * (isDark ? 164.f : 232.f) * lensAmount + sheenA, 0.f, 242.f);
            if (specA > 0.25f) {
                // Subtle cool-ice tint on bottom-right caustic vs pure white overhead specular
                const float coolMix = specBot * 0.35f;
                const float sr = 255.f - 18.f * coolMix;
                const float sg = 255.f - 5.f * coolMix;
                const float sb = 255.f;
                const float sNorm = specA * (1.f / 255.f);
                const float invS = 1.f - sNorm;
                pr = sr * sNorm + pr * invS;
                pg = sg * sNorm + pg * invS;
                pb = sb * sNorm + pb * invS;
                ra = std::min(255.f, specA + ra * invS);
            }

            // 3) Crisp 1px outer contour in Light mode so bright bubbles remain sculpted against white backdrops
            if (!isDark && dEdge < 1.35f * sc) {
                const float outerF = std::clamp(1.f - dEdge * invOuterBand, 0.f, 1.f);
                const float cA = outerF * (1.f - 0.62f * specTop) * 44.f * lensAmount;
                if (cA > 0.25f) {
                    const float cNorm = cA * (1.f / 255.f);
                    const float invC = 1.f - cNorm;
                    pr = 15.f * cNorm + pr * invC;
                    pg = 23.f * cNorm + pg * invC;
                    pb = 42.f * cNorm + pb * invC;
                    ra = std::min(255.f, cA + ra * invC);
                }
            }

            // 4) Anti-aliased silhouette blend with original destination pixel
            const float invCov = 1.f - cov;
            const float foa = std::min(255.f, ra * cov + da * invCov);
            const float for_ = pr * cov + dpr * invCov;
            const float fog_ = pg * cov + dpg * invCov;
            const float fob_ = pb * cov + dpb * invCov;
            const int oaInt = std::clamp(int(foa + 0.5f), 0, 255);
            const uint32_t or_ = uint32_t(std::clamp(int(for_ + 0.5f), 0, oaInt));
            const uint32_t og_ = uint32_t(std::clamp(int(fog_ + 0.5f), 0, oaInt));
            const uint32_t ob_ = uint32_t(std::clamp(int(fob_ + 0.5f), 0, oaInt));
            dRow[px] = (uint32_t(oaInt) << 24) | (or_ << 16) | (og_ << 8) | ob_;
        }
    }
}

struct ModernComboHook {
    const fs_ui::ThemePalette* const* palPtr{};
    HFONT const* fontPtr{};
    UINT const* dpiPtr{};
    const bool* glassPtr{};
    ParentBackbufferRef back{};
    GdipTextCache* textCache{};
    ReusableDib32* scratchDib{};
    ReusableDib32* textScratchDib{};
    bool onCard{};
};

void paintModernCombo(HWND wnd, HDC hdc, const ModernComboHook& hook) {
    if (!hdc || !hook.palPtr || !*hook.palPtr || !hook.glassPtr) return;
    RECT rc{};
    GetClientRect(wnd, &rc);
    const int pw = rc.right - rc.left;
    const int ph = rc.bottom - rc.top;
    if (pw <= 0 || ph <= 0) return;

    ReusableDib32 localDib;
    ReusableDib32& dib = hook.scratchDib ? *hook.scratchDib : localDib;
    if (!dib.ensure(hdc, pw, ph)) return;

    const auto& T = **hook.palPtr;
    const bool glass = *hook.glassPtr;
    const UINT dpi = (hook.dpiPtr && *hook.dpiPtr) ? *hook.dpiPtr : 96;
    const float sc = float(dpi) / 96.f;
    const float w = float(pw);
    const float h = float(ph);
    const bool hovered = GetPropW(wnd, L"FS.Hover") != nullptr;
    const bool dropped = SendMessageW(wnd, CB_GETDROPPEDSTATE, 0, 0) != 0;
    const bool focused = (GetFocus() == wnd);
    const bool disabled = !IsWindowEnabled(wnd);
    const bool active = dropped || focused;

    // Seed glass DIB with exact parent backPixels slice (aura + card + card sheen) so outer corners are 100% seamless.
    if (glass) {
        if (hook.onCard) {
            const BYTE a = T.glassCardAlpha;
            const uint32_t fb = (uint32_t(a) << 24) |
                                (uint32_t((GetRValue(T.glassCardCol) * int(a) + 127) / 255) << 16) |
                                (uint32_t((GetGValue(T.glassCardCol) * int(a) + 127) / 255) << 8) |
                                uint32_t((GetBValue(T.glassCardCol) * int(a) + 127) / 255);
            dib.clearRect(pw, ph, fb);
        } else {
            dib.clearRect(pw, ph, 0u);
        }
        copyParentGlassSlice(wnd, hook.back, dib.pixels, pw, ph, dib.allocW);
    }

    {
        Gdiplus::Bitmap bmp(pw, ph, dib.allocW * 4, PixelFormat32bppPARGB, reinterpret_cast<BYTE*>(dib.pixels));
        Gdiplus::Graphics gfx(&bmp);
        gfx.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
        gfx.SetPixelOffsetMode(Gdiplus::PixelOffsetModeHighQuality);
        gfx.SetTextRenderingHint(Gdiplus::TextRenderingHintAntiAliasGridFit);

        // Match outer corner background in Solid mode
        if (!glass) {
            Gdiplus::SolidBrush pb(gdipColor(hook.onCard ? T.cardBg : T.canvasBg, 255));
            gfx.FillRectangle(&pb, 0.f, 0.f, w, h);
        }

        const float radius = glass ? (hook.onCard ? (10.f * sc) : (h * 0.5f)) : (8.f * sc);
        const float inset = 0.5f * sc;
        const float innerW = std::max(1.f, w - inset * 2.f);
        const float innerH = std::max(1.f, h - inset * 2.f);
        Gdiplus::GraphicsPath path;
        addRoundRectPath(path, inset, inset, innerW, innerH, radius);

        if (glass) {
            const BYTE fillAlpha = disabled
                ? (T.isDark ? 14 : 120)
                : (T.isDark ? (active ? 46 : (hovered ? 34 : 20))
                            : (active ? 228 : (hovered ? 205 : 165)));
            Gdiplus::SolidBrush fillB(gdipColor(RGB(255, 255, 255), fillAlpha));
            gfx.FillPath(&fillB, &path);

            if (h > 6.f) {
                const float sh = std::min(innerH, std::max(5.f, h * 0.48f));
                const int shA = int(T.glassSheenAlpha) + (active ? 28 : (hovered ? 18 : 0));
                Gdiplus::LinearGradientBrush sheen(
                    Gdiplus::PointF(0.f, inset), Gdiplus::PointF(0.f, inset + sh),
                    gdipColor(RGB(255, 255, 255), BYTE(std::clamp(shA, 0, 255))),
                    gdipColor(RGB(255, 255, 255), 0));
                sheen.SetWrapMode(Gdiplus::WrapModeTileFlipXY);
                Gdiplus::GraphicsPath sheenP;
                addTopRoundRectPath(sheenP, inset, inset, innerW, sh, radius);
                gfx.FillPath(&sheen, &sheenP);
            }

            if (active) {
                Gdiplus::Pen rimPen(gdipColor(T.accentBlue, T.isDark ? 225 : 215), std::max(1.2f, 1.3f * sc));
                gfx.DrawPath(&rimPen, &path);
            } else {
                drawLiquidGlassRim(gfx, 0.f, 0.f, w, h, radius, sc, T, hovered ? 32 : 0, !hook.onCard);
            }
        } else {
            const COLORREF fillCol = hovered ? T.hoverBg : T.cardBg;
            Gdiplus::SolidBrush fillB(gdipColor(fillCol, 255));
            gfx.FillPath(&fillB, &path);

            const COLORREF bdCol = active ? T.accentBlue : (hovered ? T.strongBorder : T.borderCol);
            Gdiplus::Pen bdPen(gdipColor(bdCol, 255), std::max(1.f, (active ? 1.25f : 1.f) * sc));
            gfx.DrawPath(&bdPen, &path);
        }

        // Selected item text
        const LRESULT sel = SendMessageW(wnd, CB_GETCURSEL, 0, 0);
        if (sel != CB_ERR) {
            const LRESULT len = SendMessageW(wnd, CB_GETLBTEXTLEN, WPARAM(sel), 0);
            if (len > 0 && len != CB_ERR) {
                std::wstring text(size_t(len) + 1, L'\0');
                const LRESULT got = SendMessageW(wnd, CB_GETLBTEXT, WPARAM(sel), reinterpret_cast<LPARAM>(text.data()));
                if (got != CB_ERR && got > 0) {
                    text.resize(size_t(got));
                    HFONT f = (hook.fontPtr && *hook.fontPtr)
                        ? *hook.fontPtr
                        : reinterpret_cast<HFONT>(SendMessageW(wnd, WM_GETFONT, 0, 0));
                    const int padL = int(std::lround(11.f * sc));
                    const int padR = int(std::lround(24.f * sc));
                    const COLORREF txtCol = disabled ? T.inkFaint : T.inkPrimary;
                    RECT trPx{padL, 0, std::max(padL + 1, pw - padR), ph};
                    RECT fullClip{0, 0, pw, ph};
                    ReusableDib32 localTextScratch;
                    ReusableDib32& ts = hook.textScratchDib ? *hook.textScratchDib : localTextScratch;
                    if (!f || !drawClearTypeTextOnPargb(ts, dib.dc, dib.pixels, pw, ph, dib.allocW, fullClip, f, txtCol, text, trPx, DT_LEFT)) {
                        Gdiplus::RectF tr(float(padL), 0.f, std::max(1.f, w - float(padL + padR)), h);
                        Gdiplus::SolidBrush tb(gdipColor(txtCol, 255));
                        if (hook.textCache && f) {
                            if (Gdiplus::Font* gfont = hook.textCache->font(dib.dc, f)) {
                                const Gdiplus::StringFormat* fmt = hook.textCache->format(DT_LEFT);
                                gfx.DrawString(text.c_str(), int(text.size()), gfont, tr, fmt, &tb);
                            }
                        }
                    }
                }
            }
        }

        // Clean anti-aliased vector chevron (flips upward when dropped)
        const COLORREF chevCol = disabled ? T.inkFaint : (active ? T.accentBlue : (hovered ? T.inkPrimary : T.inkMuted));
        Gdiplus::Pen chevPen(gdipColor(chevCol, 255), std::max(1.3f, 1.5f * sc));
        chevPen.SetStartCap(Gdiplus::LineCapRound);
        chevPen.SetEndCap(Gdiplus::LineCapRound);
        chevPen.SetLineJoin(Gdiplus::LineJoinRound);
        const float cx = w - 13.f * sc;
        const float cy = h * 0.5f;
        const float cw = 3.6f * sc;
        const float ch = 2.1f * sc;
        Gdiplus::PointF pts[3];
        if (dropped) {
            pts[0] = Gdiplus::PointF(cx - cw, cy + ch);
            pts[1] = Gdiplus::PointF(cx,      cy - ch);
            pts[2] = Gdiplus::PointF(cx + cw, cy + ch);
        } else {
            pts[0] = Gdiplus::PointF(cx - cw, cy - ch);
            pts[1] = Gdiplus::PointF(cx,      cy + ch);
            pts[2] = Gdiplus::PointF(cx + cw, cy - ch);
        }
        gfx.DrawLines(&chevPen, pts, 3);
    }

    BitBlt(hdc, 0, 0, pw, ph, dib.dc, 0, 0, SRCCOPY);
}

LRESULT CALLBACK modernComboSubclassProc(HWND wnd, UINT msg, WPARAM wp, LPARAM lp, UINT_PTR uid, DWORD_PTR refData) {
    if (msg == WM_NCDESTROY) {
        RemovePropW(wnd, L"FS.Hover");
        RemoveWindowSubclass(wnd, modernComboSubclassProc, uid);
        return DefSubclassProc(wnd, msg, wp, lp);
    }
    const auto* hook = reinterpret_cast<const ModernComboHook*>(refData);
    switch (msg) {
    case WM_SETCURSOR:
        if (LOWORD(lp) == HTCLIENT && IsWindowEnabled(wnd)) {
            SetCursor(LoadCursorW(nullptr, IDC_HAND));
            return TRUE;
        }
        break;
    case WM_MOUSEMOVE:
        if (!GetPropW(wnd, L"FS.Hover") && IsWindowEnabled(wnd)) {
            SetPropW(wnd, L"FS.Hover", reinterpret_cast<HANDLE>(1));
            TRACKMOUSEEVENT tme{sizeof(tme), TME_LEAVE, wnd, 0};
            TrackMouseEvent(&tme);
            InvalidateRect(wnd, nullptr, FALSE);
        }
        break;
    case WM_MOUSELEAVE:
        if (GetPropW(wnd, L"FS.Hover")) {
            RemovePropW(wnd, L"FS.Hover");
            InvalidateRect(wnd, nullptr, FALSE);
        }
        break;
    case WM_ENABLE:
        if (!wp && GetPropW(wnd, L"FS.Hover")) RemovePropW(wnd, L"FS.Hover");
        {
            LRESULT r = DefSubclassProc(wnd, msg, wp, lp);
            InvalidateRect(wnd, nullptr, FALSE);
            return r;
        }
    case WM_ERASEBKGND:
        return 1;
    case WM_PAINT:
        if (hook && hook->palPtr && *hook->palPtr && hook->glassPtr) {
            PAINTSTRUCT ps{};
            HDC hdc = BeginPaint(wnd, &ps);
            paintModernCombo(wnd, hdc, *hook);
            EndPaint(wnd, &ps);
            return 0;
        }
        break;
    case WM_PRINTCLIENT:
        if (hook && hook->palPtr && *hook->palPtr && hook->glassPtr && wp) {
            paintModernCombo(wnd, reinterpret_cast<HDC>(wp), *hook);
            return 0;
        }
        break;
    case WM_SETFOCUS:
    case WM_KILLFOCUS:
    case WM_LBUTTONDOWN:
    case WM_LBUTTONUP:
    case WM_KEYDOWN:
    case CB_SETCURSEL:
    case CB_SHOWDROPDOWN: {
        LRESULT r = DefSubclassProc(wnd, msg, wp, lp);
        InvalidateRect(wnd, nullptr, FALSE);
        return r;
    }
    }
    return DefSubclassProc(wnd, msg, wp, lp);
}

// Single-Gdiplus::Graphics Surface operating in MM_TEXT device pixels with DPI-aware logical coordinates.
// Eliminates per-primitive Graphics construction and SaveDC/RestoreDC overhead.
struct Surface {
    HDC dc{};
    Gdiplus::Graphics* gfx{};
    const fs_ui::ThemePalette* pal{&fs_ui::lightTheme()};
    UINT dpi{96};
    float scale{1.f};
    bool glass{false};
    GdipTextCache* textCache{};
    RECT dirtyLogical{0, 0, 100000, 100000};
    bool skipStaticCards{false};
    uint32_t* pargbPixels{};
    int pargbW{}, pargbH{}, pargbStride{};
    mutable RECT clipPx{0, 0, 100000, 100000};
    ReusableDib32* textScratch{};
    Gdiplus::Bitmap* emblemBmp{};
    std::vector<uint32_t>* lensScratch{};

    int px(int u) const noexcept { return MulDiv(u, int(dpi), 96); }
    const fs_ui::ThemePalette& T() const noexcept { return *pal; }

    bool intersects(int x, int y, int w, int h) const noexcept {
        return (x < dirtyLogical.right) && (x + w > dirtyLogical.left) &&
               (y < dirtyLogical.bottom) && (y + h > dirtyLogical.top);
    }
    bool intersectsRect(const RECT& r) const noexcept {
        return (r.left < dirtyLogical.right) && (r.right > dirtyLogical.left) &&
               (r.top < dirtyLogical.bottom) && (r.bottom > dirtyLogical.top);
    }

    void fillAlpha(int x, int y, int w, int h, COLORREF c, BYTE alpha) const {
        if (w <= 0 || h <= 0 || alpha == 0) return;
        if (glass && gfx) {
            Gdiplus::SolidBrush b(gdipColor(c, alpha));
            gfx->FillRectangle(&b, float(x) * scale, float(y) * scale, float(w) * scale, float(h) * scale);
            return;
        }
        RECT r{px(x), px(y), px(x + w), px(y + h)};
        SetDCBrushColor(dc, c);
        FillRect(dc, &r, static_cast<HBRUSH>(GetStockObject(DC_BRUSH)));
    }
    void fill(int x, int y, int w, int h, COLORREF c) const {
        fillAlpha(x, y, w, h, c, 255);
    }
    void line(int x, int y, int x2, int y2, COLORREF c) const {
        if (glass && gfx) {
            Gdiplus::Pen pen(gdipColor(c, pal->isDark ? 92 : 138), std::max(1.f, scale));
            gfx->DrawLine(&pen, float(x) * scale, float(y) * scale, float(x2) * scale, float(y2) * scale);
            return;
        }
        auto pen = SelectObject(dc, GetStockObject(DC_PEN));
        SetDCPenColor(dc, c);
        MoveToEx(dc, px(x), px(y), nullptr);
        LineTo(dc, px(x2), px(y2));
        SelectObject(dc, pen);
    }
    void round(float x, float y, float w, float h, COLORREF fillCol, COLORREF strokeCol,
               float radius = 8.f, BYTE fillAlpha = 255, float strokeW = 1.f, BYTE strokeAlpha = 255) const {
        if (!gfx || w <= 0.f || h <= 0.f) return;
        const float pxX = x * scale, pxY = y * scale, pxW = w * scale, pxH = h * scale, pxR = radius * scale;
        const float inset = strokeW > 0.f ? 0.5f * strokeW * scale : 0.f;
        Gdiplus::GraphicsPath path;
        addRoundRectPath(path, pxX + inset, pxY + inset, std::max(0.5f, pxW - inset * 2.f),
                         std::max(0.5f, pxH - inset * 2.f), pxR);
        if (fillAlpha > 0) {
            Gdiplus::SolidBrush brush(gdipColor(fillCol, fillAlpha));
            gfx->FillPath(&brush, &path);
        }
        if (strokeW > 0.f && strokeAlpha > 0) {
            Gdiplus::Pen pen(gdipColor(strokeCol, strokeAlpha), std::max(1.f, strokeW * scale));
            gfx->DrawPath(&pen, &path);
        }
    }
    void glassPanel(float x, float y, float w, float h, COLORREF fillCol, BYTE fillAlpha,
                    float radius = 12.f, bool drawShadow = true, bool specularRim = true, bool addSheen = true,
                    bool thickCapsule = false) const {
        if (!gfx || w <= 0.f || h <= 0.f) return;
        const float pxX = x * scale, pxY = y * scale, pxW = w * scale, pxH = h * scale, pxR = radius * scale;
        if (drawShadow) {
            const BYTE farA = pal->isDark ? (thickCapsule ? 24 : 18) : (thickCapsule ? 9 : 6);
            const BYTE nearA = pal->isDark ? (thickCapsule ? 22 : 16) : (thickCapsule ? 8 : 5);
            round(x - 0.5f, y + 2.8f, w + 1.f, h + 0.5f, pal->shadowCol, pal->shadowCol, radius + 0.5f, farA, 0.f, 0);
            round(x, y + 1.2f, w, h, pal->shadowCol, pal->shadowCol, radius, nearA, 0.f, 0);
        }
        const float inset = 0.5f * scale;
        const float innerW = std::max(1.f, pxW - inset * 2.f);
        const float innerH = std::max(1.f, pxH - inset * 2.f);
        Gdiplus::GraphicsPath path;
        addRoundRectPath(path, pxX + inset, pxY + inset, innerW, innerH, pxR);
        if (fillAlpha > 0) {
            Gdiplus::SolidBrush baseB(gdipColor(fillCol, fillAlpha));
            gfx->FillPath(&baseB, &path);
        }
        if (addSheen && pal->glassSheenAlpha > 0 && pxH > 8.f) {
            const float sheenH = std::min(innerH, std::max(8.f, pxH * 0.42f));
            Gdiplus::LinearGradientBrush sheen(
                Gdiplus::PointF(pxX, pxY + inset),
                Gdiplus::PointF(pxX, pxY + inset + sheenH),
                gdipColor(RGB(255, 255, 255), pal->glassSheenAlpha),
                gdipColor(RGB(255, 255, 255), 0));
            sheen.SetWrapMode(Gdiplus::WrapModeTileFlipXY);
            Gdiplus::GraphicsPath sheenPath;
            addTopRoundRectPath(sheenPath, pxX + inset, pxY + inset, innerW, sheenH, pxR);
            gfx->FillPath(&sheen, &sheenPath);
        }
        if (specularRim) {
            drawLiquidGlassRim(*gfx, pxX, pxY, pxW, pxH, pxR, scale, *pal, 0, thickCapsule);
        }
    }
    void capsuleTrack(float x, float y, float w, float h) const {
        if (glass) {
            // Floating full-pill Liquid Glass capsule bar with thick refractive bevel rim.
            glassPanel(x, y, w, h, pal->glassTrackCol, pal->glassTrackAlpha, h * 0.5f, true, true, true, true);
        } else {
            const float r = std::min(11.f, h * 0.34f);
            round(x, y, w, h, pal->trackBg, pal->borderCol, r);
        }
    }
    void card(int x, int y, int w, int h, float radius = 10.f) const {
        if (glass) {
            glassPanel(float(x), float(y), float(w), float(h), pal->glassCardCol, pal->glassCardAlpha, std::max(radius, 12.f), true, true);
            return;
        }
        cardStyled(x, y, w, h, pal->cardBg, pal->borderCol, radius);
    }
    void cardStyled(int x, int y, int w, int h, COLORREF bg, COLORREF border, float radius = 10.f) const {
        if (w <= 0 || h <= 0) return;
        if (glass) {
            glassPanel(float(x), float(y), float(w), float(h), bg, pal->glassCardAlpha, std::max(radius, 12.f), true, true);
            return;
        }
        round(float(x), float(y) + 1.5f, float(w), float(h), pal->shadowCol, pal->shadowCol, radius, pal->shadowAlpha, 0.f, 0);
        round(float(x), float(y), float(w), float(h), bg, border, radius, 255, 1.f, 255);
    }
    void dot(float cx, float cy, float radius, COLORREF c, BYTE alpha = 255) const {
        if (!gfx) return;
        Gdiplus::SolidBrush b(gdipColor(c, alpha));
        const float r = radius * scale;
        gfx->FillEllipse(&b, cx * scale - r, cy * scale - r, r * 2.f, r * 2.f);
    }
    void txt(HFONT f, COLORREF c, const std::wstring& s, int x, int y, int width, int height,
             UINT flags = DT_LEFT) const {
        if (width <= 0 || height <= 0 || s.empty()) return;
        if (glass) {
            if (pargbPixels && textScratch && dc) {
                RECT rPx{px(x), px(y), px(x + width), px(y + height)};
                if (drawClearTypeTextOnPargb(*textScratch, dc, pargbPixels, pargbW, pargbH, pargbStride,
                                             clipPx, f, c, s, rPx, flags)) {
                    return;
                }
            }
            if (gfx) {
                Gdiplus::SolidBrush brush(gdipColor(c, 255));
                Gdiplus::RectF rf(float(x) * scale, float(y) * scale, float(width) * scale, float(height) * scale);
                if (textCache) {
                    if (Gdiplus::Font* gfont = textCache->font(dc, f)) {
                        const Gdiplus::StringFormat* fmt = textCache->format(flags);
                        gfx->DrawString(s.c_str(), int(s.size()), gfont, rf, fmt, &brush);
                        return;
                    }
                }
            }
        }
        auto font = SelectObject(dc, f);
        auto prev = SetTextColor(dc, c);
        SetBkMode(dc, TRANSPARENT);
        RECT r{px(x), px(y), px(x + width), px(y + height)};
        UINT mode = flags | DT_NOPREFIX;
        if (!(flags & DT_WORDBREAK)) {
            mode |= DT_SINGLELINE | DT_VCENTER;
            if (!(flags & DT_PATH_ELLIPSIS)) mode |= DT_END_ELLIPSIS;
        }
        DrawTextW(dc, s.c_str(), int(s.size()), &r, mode);
        SetTextColor(dc, prev);
        SelectObject(dc, font);
    }
    int measure(HFONT f, const std::wstring& s) const {
        if (s.empty()) return 0;
        auto font = SelectObject(dc, f);
        RECT r{};
        DrawTextW(dc, s.c_str(), int(s.size()), &r, DT_CALCRECT | DT_SINGLELINE | DT_NOPREFIX);
        SelectObject(dc, font);
        return MulDiv(r.right - r.left, 96, int(dpi));
    }
    void pill(HFONT f, const std::wstring& text, int x, int y, int w, int h,
              COLORREF bg, COLORREF border, COLORREF textCol, float radius = 10.f) const {
        if (glass) {
            glassPanel(float(x), float(y), float(w), float(h), bg, pal->isDark ? 170 : 196, float(h) * 0.5f, false, true);
        } else {
            round(float(x), float(y), float(w), float(h), bg, border, radius, 255, 1.f, 255);
        }
        txt(f, textCol, text, x + 6, y, w - 12, h, DT_CENTER);
    }
    void drawEmblem(int x, int y, int size) const {
        if (!gfx) return;
        const float pxX = x * scale, pxY = y * scale, ps = size * scale;
        if (emblemBmp && emblemBmp->GetWidth() > 0 && emblemBmp->GetHeight() > 0) {
            const Gdiplus::InterpolationMode prevInterp = gfx->GetInterpolationMode();
            gfx->SetInterpolationMode(Gdiplus::InterpolationModeHighQualityBicubic);
            Gdiplus::ImageAttributes ia;
            ia.SetWrapMode(Gdiplus::WrapModeTileFlipXY);
            gfx->DrawImage(
                emblemBmp,
                Gdiplus::RectF(pxX, pxY, ps, ps),
                0.f, 0.f, float(emblemBmp->GetWidth()), float(emblemBmp->GetHeight()),
                Gdiplus::UnitPixel, &ia);
            gfx->SetInterpolationMode(prevInterp);
            return;
        }
        Gdiplus::GraphicsPath box;
        addRoundRectPath(box, pxX, pxY, ps, ps, 7.5f * scale);
        Gdiplus::LinearGradientBrush bgBrush(
            Gdiplus::PointF(pxX, pxY), Gdiplus::PointF(pxX + ps, pxY + ps),
            gdipColor(RGB(37, 99, 235)), gdipColor(RGB(29, 78, 216)));
        gfx->FillPath(&bgBrush, &box);
        Gdiplus::Pen pen(Gdiplus::Color(255, 255, 255, 255), std::max(1.5f, 2.0f * scale));
        pen.SetStartCap(Gdiplus::LineCapRound);
        pen.SetEndCap(Gdiplus::LineCapRound);
        pen.SetLineJoin(Gdiplus::LineJoinRound);
        auto pt = [&](float fx, float fy) { return Gdiplus::PointF(pxX + ps * fx, pxY + ps * fy); };
        Gdiplus::PointF pts[]{pt(0.16f, 0.54f), pt(0.34f, 0.54f), pt(0.44f, 0.28f),
                              pt(0.58f, 0.74f), pt(0.68f, 0.54f), pt(0.84f, 0.54f)};
        gfx->DrawLines(&pen, pts, int(std::size(pts)));
    }
    void drawCheckCircle(float cx, float cy, float radius, COLORREF fillCol, COLORREF borderCol, COLORREF checkCol) const {
        if (!gfx) return;
        const float x = cx * scale, y = cy * scale, r = radius * scale;
        Gdiplus::SolidBrush fillBrush(gdipColor(fillCol));
        gfx->FillEllipse(&fillBrush, x - r, y - r, r * 2.f, r * 2.f);
        Gdiplus::Pen borderPen(gdipColor(borderCol), std::max(1.f, 1.2f * scale));
        gfx->DrawEllipse(&borderPen, x - r, y - r, r * 2.f, r * 2.f);
        Gdiplus::Pen checkPen(gdipColor(checkCol), std::max(1.8f, 2.2f * scale));
        checkPen.SetStartCap(Gdiplus::LineCapRound);
        checkPen.SetEndCap(Gdiplus::LineCapRound);
        checkPen.SetLineJoin(Gdiplus::LineJoinRound);
        Gdiplus::PointF pts[]{
            Gdiplus::PointF(x - r * 0.36f, y + r * 0.02f),
            Gdiplus::PointF(x - r * 0.08f, y + r * 0.30f),
            Gdiplus::PointF(x + r * 0.40f, y - r * 0.28f)
        };
        gfx->DrawLines(&checkPen, pts, 3);
    }
    void drawSearchGlyph(float cx, float cy, COLORREF c) const {
        if (!gfx) return;
        Gdiplus::Pen pen(gdipColor(c), std::max(1.2f, 1.4f * scale));
        pen.SetStartCap(Gdiplus::LineCapRound);
        pen.SetEndCap(Gdiplus::LineCapRound);
        const float x = cx * scale, y = cy * scale, r = 4.5f * scale;
        gfx->DrawEllipse(&pen, x - r, y - r, r * 2.f, r * 2.f);
        gfx->DrawLine(&pen, x + r * 0.72f, y + r * 0.72f, x + r * 1.65f, y + r * 1.65f);
    }
    void drawCpuGlyph(float cx, float cy, COLORREF c) const {
        if (!gfx) return;
        const float sc = scale;
        const float x = cx * sc, y = cy * sc;
        const float bodyHalf = 3.1f * sc;
        const float pinOut = 1.45f * sc;
        const float pinOff = 1.45f * sc;
        Gdiplus::Pen pen(gdipColor(c, 235), std::max(1.f, 1.15f * sc));
        pen.SetStartCap(Gdiplus::LineCapRound);
        pen.SetEndCap(Gdiplus::LineCapRound);
        Gdiplus::GraphicsPath body;
        addRoundRectPath(body, x - bodyHalf, y - bodyHalf, bodyHalf * 2.f, bodyHalf * 2.f, 1.4f * sc);
        gfx->DrawPath(&pen, &body);
        // Inner core die
        Gdiplus::SolidBrush coreBrush(gdipColor(c, 220));
        const float coreHalf = 1.25f * sc;
        Gdiplus::GraphicsPath core;
        addRoundRectPath(core, x - coreHalf, y - coreHalf, coreHalf * 2.f, coreHalf * 2.f, 0.5f * sc);
        gfx->FillPath(&coreBrush, &core);
        // Pins on all 4 edges
        const float offsets[2]{-pinOff, pinOff};
        for (float off : offsets) {
            gfx->DrawLine(&pen, x + off, y - bodyHalf, x + off, y - bodyHalf - pinOut);
            gfx->DrawLine(&pen, x + off, y + bodyHalf, x + off, y + bodyHalf + pinOut);
            gfx->DrawLine(&pen, x - bodyHalf, y + off, x - bodyHalf - pinOut, y + off);
            gfx->DrawLine(&pen, x + bodyHalf, y + off, x + bodyHalf + pinOut, y + off);
        }
    }
    void drawMemGlyph(float cx, float cy, COLORREF c) const {
        if (!gfx) return;
        const float sc = scale;
        const float x = cx * sc, y = (cy - 0.5f) * sc;
        const float halfW = 4.4f * sc, halfH = 2.6f * sc;
        Gdiplus::Pen pen(gdipColor(c, 235), std::max(1.f, 1.15f * sc));
        pen.SetStartCap(Gdiplus::LineCapRound);
        pen.SetEndCap(Gdiplus::LineCapRound);
        Gdiplus::GraphicsPath body;
        addRoundRectPath(body, x - halfW, y - halfH, halfW * 2.f, halfH * 2.f, 1.3f * sc);
        gfx->DrawPath(&pen, &body);
        // Two IC packages inside the module
        Gdiplus::SolidBrush chipBrush(gdipColor(c, 220));
        const float cw = 1.8f * sc, ch = 2.0f * sc;
        gfx->FillRectangle(&chipBrush, x - 2.35f * sc, y - ch * 0.5f, cw, ch);
        gfx->FillRectangle(&chipBrush, x + 0.55f * sc, y - ch * 0.5f, cw, ch);
        // Bottom gold-finger pins
        const float pinY0 = y + halfH;
        const float pinY1 = pinY0 + 1.65f * sc;
        const float pinXs[3]{x - 2.4f * sc, x, x + 2.4f * sc};
        for (float px : pinXs) {
            gfx->DrawLine(&pen, px, pinY0, px, pinY1);
        }
    }
};

void drawTrafficCurves(const Surface& s, const std::vector<Rates>& history, int left, int top, int right, int bottom, double base) {
    if (!s.gfx || history.empty() || right <= left || bottom <= top) return;
    using namespace Gdiplus;
    const float sc = s.scale;
    const float x = float(left) * sc, y = float(top) * sc;
    const float width = float(right - left) * sc, height = float(bottom - top) * sc;
    const float floorY = y + height;
    const double safeBase = std::max(1.0, base);
    const bool compact = height < 36.f * sc;
    const auto& T = s.T();

    // Clean horizontal guides: subtle dotted top & mid lines + grounded bottom baseline
    {
        Pen guidePen(gdipColor(T.dividerCol, s.glass ? (T.isDark ? 100 : 110) : 170), std::max(1.f, sc));
        guidePen.SetDashStyle(DashStyleDot);
        s.gfx->DrawLine(&guidePen, x, y, x + width, y);
        s.gfx->DrawLine(&guidePen, x, y + height * 0.5f, x + width, y + height * 0.5f);
        Pen basePen(gdipColor(T.strongBorder, s.glass ? (T.isDark ? 115 : 140) : 195), std::max(1.f, sc));
        s.gfx->DrawLine(&basePen, x, floorY, x + width, floorY);
    }

    // Both Download and Upload plot upward from floorY (0) to y (base) with monotone cubic Bezier smoothing.
    auto buildUpward = [&](bool download, COLORREF color, BYTE peakAlpha, GraphicsPath& path) {
        std::vector<PointF> points;
        points.reserve(history.size());
        const size_t first = history.size() < 70 ? (70 - history.size()) : 0;
        const float span = float(std::max<size_t>(69, history.size() > 1 ? history.size() - 1 : 69));
        float minY = floorY;
        for (size_t i = 0; i < history.size(); ++i) {
            const double rate = download ? history[i].down : history[i].up;
            const float ratio = float(std::clamp(rate / safeBase, 0.0, 1.0));
            const float py = floorY - height * ratio;
            if (py < minY) minY = py;
            points.emplace_back(x + width * float(i + first) / span, py);
        }
        auto deltaY = [&](size_t i) { return points[i + 1].Y - points[i].Y; };
        auto tangent = [&](size_t i) {
            if (!i) return deltaY(0);
            if (i + 1 == points.size()) return deltaY(i - 1);
            const float a = deltaY(i - 1), b = deltaY(i);
            return a * b > 0.f ? 2.f * a * b / (a + b) : 0.f;
        };
        for (size_t i = 0; i + 1 < points.size(); ++i) {
            const auto& a = points[i];
            const auto& b = points[i + 1];
            const float step = (b.X - a.X) / 3.f;
            path.AddBezier(a, PointF(a.X + step, a.Y + tangent(i) / 3.f),
                PointF(b.X - step, b.Y - tangent(i + 1) / 3.f), b);
        }
        if (points.size() > 1) {
            GraphicsPath area;
            area.AddPath(&path, FALSE);
            area.AddLine(points.back(), PointF(points.back().X, floorY));
            area.AddLine(points.back().X, floorY, points.front().X, floorY);
            area.CloseFigure();
            const float gradTop = std::max(y, std::min(minY, floorY - std::min(height, 4.f * sc)));
            const float gradBot = std::max(floorY, gradTop + 1.f);
            LinearGradientBrush wash(PointF(x, gradTop), PointF(x, gradBot), gdipColor(color, peakAlpha), gdipColor(color, 4));
            wash.SetWrapMode(WrapModeTileFlipXY);
            s.gfx->FillPath(&wash, &area);
        }
        return points.back();
    };
    GraphicsPath uploadPath, downloadPath;
    const auto upEnd = buildUpward(false, T.upColor, T.isDark ? 64 : 48, uploadPath);
    const auto downEnd = buildUpward(true, T.downColor, T.isDark ? 84 : 68, downloadPath);
    auto stroke = [&](GraphicsPath& path, PointF end, bool primary, COLORREF color) {
        const float strokeW = compact ? (primary ? 1.8f : 1.55f) : (primary ? 2.1f : 1.85f);
        Pen pen(gdipColor(color), strokeW * sc);
        pen.SetLineCap(LineCapRound, LineCapRound, DashCapRound);
        pen.SetLineJoin(LineJoinRound);
        if (history.size() > 1) s.gfx->DrawPath(&pen, &path);
        const float halo = (compact ? (primary ? 3.2f : 2.8f) : (primary ? 4.4f : 3.8f)) * sc;
        const float r = (compact ? (primary ? 2.0f : 1.7f) : (primary ? 2.6f : 2.2f)) * sc;
        SolidBrush haloBrush(gdipColor(s.glass ? T.glassCardCol : T.chartHaloCol, 225));
        SolidBrush dotBrush(gdipColor(color));
        s.gfx->FillEllipse(&haloBrush, end.X - halo, end.Y - halo, halo * 2.f, halo * 2.f);
        s.gfx->FillEllipse(&dotBrush, end.X - r, end.Y - r, r * 2.f, r * 2.f);
    };
    stroke(uploadPath, upEnd, false, T.upColor);
    stroke(downloadPath, downEnd, true, T.downColor);
}

LRESULT CALLBACK hoverButtonProc(HWND wnd, UINT msg, WPARAM wp, LPARAM lp, UINT_PTR uid, DWORD_PTR) {
    if (msg == WM_MOUSEMOVE) {
        if (!GetPropW(wnd, L"FS.Hover") && IsWindowEnabled(wnd)) {
            SetPropW(wnd, L"FS.Hover", reinterpret_cast<HANDLE>(1));
            TRACKMOUSEEVENT tme{sizeof(tme), TME_LEAVE, wnd, 0};
            TrackMouseEvent(&tme);
            InvalidateRect(wnd, nullptr, FALSE);
        }
    } else if (msg == WM_MOUSELEAVE) {
        if (GetPropW(wnd, L"FS.Hover")) {
            RemovePropW(wnd, L"FS.Hover");
            InvalidateRect(wnd, nullptr, FALSE);
        }
    } else if (msg == WM_ENABLE) {
        if (!wp && GetPropW(wnd, L"FS.Hover")) RemovePropW(wnd, L"FS.Hover");
        InvalidateRect(wnd, nullptr, FALSE);
    } else if (msg == WM_NCDESTROY) {
        RemovePropW(wnd, L"FS.Hover");
        RemoveWindowSubclass(wnd, hoverButtonProc, uid);
    }
    return DefSubclassProc(wnd, msg, wp, lp);
}

void attachHover(HWND button) {
    if (button) SetWindowSubclass(button, hoverButtonProc, 1, 0);
}

// Custom-draw ListView header subclass so headers match Light & Dark themes identically on all Windows builds.
LRESULT CALLBACK listHeaderSubclassProc(HWND wnd, UINT msg, WPARAM wp, LPARAM lp, UINT_PTR uid, DWORD_PTR refData) {
    if (msg == WM_NOTIFY) {
        auto* nm = reinterpret_cast<NMHDR*>(lp);
        if (nm && nm->code == NM_CUSTOMDRAW && nm->hwndFrom == ListView_GetHeader(wnd)) {
            auto* hook = reinterpret_cast<const HeaderThemeHook*>(refData);
            auto* cd = reinterpret_cast<NMCUSTOMDRAW*>(lp);
            if (hook && hook->palPtr && *hook->palPtr) {
                const auto& T = **hook->palPtr;
                if (cd->dwDrawStage == CDDS_PREPAINT) {
                    RECT hrc{};
                    GetClientRect(nm->hwndFrom, &hrc);
                    SetDCBrushColor(cd->hdc, T.tableHeadBg);
                    FillRect(cd->hdc, &hrc, static_cast<HBRUSH>(GetStockObject(DC_BRUSH)));
                    RECT bot{hrc.left, hrc.bottom - 1, hrc.right, hrc.bottom};
                    SetDCBrushColor(cd->hdc, T.borderCol);
                    FillRect(cd->hdc, &bot, static_cast<HBRUSH>(GetStockObject(DC_BRUSH)));
                    return CDRF_NOTIFYITEMDRAW;
                }
                if (cd->dwDrawStage == CDDS_ITEMPREPAINT) {
                    const int colIdx = int(cd->dwItemSpec);
                    RECT rc = cd->rc;
                    SetDCBrushColor(cd->hdc, T.tableHeadBg);
                    FillRect(cd->hdc, &rc, static_cast<HBRUSH>(GetStockObject(DC_BRUSH)));
                    RECT bot{rc.left, rc.bottom - 1, rc.right, rc.bottom};
                    SetDCBrushColor(cd->hdc, T.borderCol);
                    FillRect(cd->hdc, &bot, static_cast<HBRUSH>(GetStockObject(DC_BRUSH)));
                    if (colIdx > 0) {
                        RECT sep{rc.left, rc.top + 5, rc.left + 1, rc.bottom - 5};
                        SetDCBrushColor(cd->hdc, T.dividerCol);
                        FillRect(cd->hdc, &sep, static_cast<HBRUSH>(GetStockObject(DC_BRUSH)));
                    }
                    wchar_t text[128]{};
                    HDITEMW hdi{};
                    hdi.mask = HDI_TEXT | HDI_FORMAT;
                    hdi.pszText = text;
                    hdi.cchTextMax = int(std::size(text));
                    Header_GetItem(nm->hwndFrom, colIdx, &hdi);
                    const UINT d = (hook->dpiPtr && *hook->dpiPtr) ? *hook->dpiPtr : 96;
                    const int padX = MulDiv(10, int(d), 96);
                    RECT trc{rc.left + padX, rc.top, rc.right - padX, rc.bottom - 1};
                    HFONT f = (hook->fontPtr && *hook->fontPtr) ? *hook->fontPtr : nullptr;
                    HGDIOBJ oldF = f ? SelectObject(cd->hdc, f) : nullptr;
                    SetBkMode(cd->hdc, TRANSPARENT);
                    const bool hasSort = (wcsstr(text, L"▾") != nullptr) || (wcsstr(text, L"▴") != nullptr);
                    SetTextColor(cd->hdc, hasSort ? T.accentBlue : T.inkMuted);
                    UINT align = (hdi.fmt & HDF_RIGHT) ? DT_RIGHT : DT_LEFT;
                    DrawTextW(cd->hdc, text, -1, &trc, align | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX | DT_END_ELLIPSIS);
                    if (oldF) SelectObject(cd->hdc, oldF);
                    return CDRF_SKIPDEFAULT;
                }
            }
        }
    } else if (msg == WM_NCDESTROY) {
        RemoveWindowSubclass(wnd, listHeaderSubclassProc, uid);
    }
    return DefSubclassProc(wnd, msg, wp, lp);
}

struct ComGuard {
    HRESULT hr{};
    ComGuard() : hr(CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED)) {}
    ~ComGuard() { if (SUCCEEDED(hr)) CoUninitialize(); }
};

struct GdiplusGuard {
    ULONG_PTR token{};
    bool ok{};
    GdiplusGuard() {
        Gdiplus::GdiplusStartupInput input;
        ok = Gdiplus::GdiplusStartup(&token, &input, nullptr) == Gdiplus::Ok;
    }
    ~GdiplusGuard() {
        if (ok) Gdiplus::GdiplusShutdown(token);
    }
};


class Dashboard {
    HINSTANCE instance{};
    HWND hwnd{};
    HWND popup{};
    HWND tooltip{};
    HWND searchBox{}, clashBtn{}, windowsBtn{}, pauseBtn{}, clearBtn{};
    HWND realtimeBtn{}, historyBtn{}, settingsBtn{}, glassQuickBtn{}, updatePillBtn{};
    HWND bannerViewBtn{}, bannerDownloadBtn{}, bannerCancelBtn{}, bannerCloseBtn{};
    HWND historyCalendar{};
    HWND granDayBtn{}, granHourBtn{}, viewListBtn{}, viewLineBtn{}, viewBarBtn{}, exportBtn{}, backBtn{};
    HWND periodList{}, appList{};
    HWND autostartBtn{}, silentBtn{}, adminBtn{}, closeBtn{}, loopbackBtn{}, diagLogBtn{}, glassModeBtn{}, highPerfCacheBtn{};
    HWND themeCombo{}, retentionCombo{};
    HWND clashEndpointBox{}, clashSecretBox{}, saveClashBtn{}, resetClashBtn{};
    HWND autoCheckBtn{}, updateUrlBox{}, saveUrlBtn{}, resetUrlBtn{};
    HWND checkUpdateBtn{}, downloadUpdateBtn{}, browserDownloadBtn{}, skipUpdateBtn{}, cancelDownloadBtn{};
    fs_md::MarkdownView updateNotesView;

    HICON appIconLarge{}, appIconSmall{};
    std::unique_ptr<Gdiplus::Bitmap> emblemBmp;
    HIMAGELIST iconList{};
    fs_ui::AlphaIconCache rtIconCache;
    HBRUSH editBrush{}, canvasBrush{};

    const fs_ui::ThemePalette* theme{&fs_ui::lightTheme()};
    bool systemDark{};
    bool isAdmin{};
    bool startSilent{};
    bool trayAdded{};
    bool quitting{};
    bool suppressSearchChange{};

    UINT dpi{96};
    UINT popupDpi{96};
    UINT taskbarMsg{};

    HFONT brandFont{}, titleFont{}, metaFont{}, boldFont{}, numFont{}, kpiFont{}, monoFont{}, smallMonoFont{}, pillFont{}, headerFont{};
    HFONT popBrandFont{}, popTitleFont{}, popMetaFont{}, popBoldFont{}, popNumFont{}, popMonoFont{}, popPillFont{};
    GdipTextCache textCache;
    ReusableDib32 comboScratchDib;
    ReusableDib32 textScratchDib;
    HeaderThemeHook headerHook{};
    GlassEditHook editCanvasHook{};
    GlassEditHook editCardHook{};
    ModernComboHook comboCanvasHook{};
    ModernComboHook comboCardHook{};

    HDC backDc{}, popBackDc{}, btnBackDc{};
    HBITMAP backBmp{}, popBackBmp{}, btnBackBmp{};
    HGDIOBJ backOldBmp{}, popBackOldBmp{}, btnBackOldBmp{};
    uint32_t* backPixels{};
    uint32_t* popBackPixels{};
    uint32_t* btnBackPixels{};
    int backW{}, backH{}, backAllocW{}, backAllocH{};
    int popBackW{}, popBackH{}, popBackAllocW{}, popBackAllocH{};
    int btnBackW{}, btnBackH{}, btnBackAllocW{}, btnBackAllocH{};
    bool backValidGlass{};

    // Compact 256x256 glass prism aura texture (~256 KB vs 8-15 MB full-screen; zero rebuild on resize).
    static constexpr int kAuraTexSize = 256;
    std::vector<uint32_t> auraPixels;
    bool auraDark{}, auraValid{};

    // Optional high-FPS static layer cache for Realtime tab (skips per-frame 4-pass glassPanel rasterization).
    // Automatically released when leaving Realtime tab, minimizing, or disabling prefs.highPerfCache.
    std::vector<uint32_t> rtStaticPixels;
    int rtStaticW{}, rtStaticH{};
    UINT rtStaticDpi{};
    bool rtStaticDark{}, rtStaticGlass{}, rtStaticBanner{}, rtStaticValid{};

    // Offscreen cached realtime speed trend curve (rebuilt only when new sample arrives or size/theme changes)
    std::unique_ptr<Gdiplus::Bitmap> rtCurveBmp;
    uint64_t rateHistorySeq[2]{};
    int rtCurveMode{-1};
    uint64_t rtCurveSeq{0};
    int rtCurveW{}, rtCurveH{};
    bool rtCurveDark{}, rtCurveGlass{}, rtCurveValid{};

    // Optional offscreen cached History chart base DIB (rebuilt only when data/view/legend/size changes).
    // Hovering across buckets composites only the crosshair + tooltip over this cached layer.
    ReusableDib32 histChartDib;
    uint64_t histChartDataSeq{0};
    uint64_t histChartCachedSeq{0};
    int histChartCachedView{-1};
    int histChartCachedLegend{-2};
    int histChartCachedW{}, histChartCachedH{};
    UINT histChartCachedDpi{};
    bool histChartCachedDark{}, histChartCachedGlass{}, histChartValid{};
    RECT histChartCachedPlotRect{};
    std::vector<RECT> histChartCachedLegendRects;
    double histChartCachedMaxScale{1.0};

    // Cached static header text measurements (refreshed on DPI change)
    UINT cachedMetricsDpi{0};
    int cachedBrandW{92}, cachedVerW{54}, cachedAdminW{52};

    bool trackingMouseLeave{false};
    bool deferredHistoryPending{false};
    std::wstring lastTrayTooltip;

    ParentBackbufferRef parentBackRef() const noexcept {
        return ParentBackbufferRef{&hwnd, &backPixels, &backW, &backH, &backAllocW, &backValidGlass};
    }

    // On-demand DWM VSync animation driver: sleeps at 0% CPU when idle, locks to native monitor
    // refresh rate (60/120/144/165/240Hz) via DwmFlush when any UI animation is active.
    bool highResTimerActive{false};
    bool rankAnimRunning{false};
    bool rtScrollAnimRunning{false};
    LARGE_INTEGER rankAnimFreq{};
    LARGE_INTEGER rankAnimLastQpc{};
    LARGE_INTEGER rtScrollLastQpc{};
    std::thread vsyncThread_;
    std::mutex vsyncLock;
    std::condition_variable vsyncCv;
    bool vsyncWanted{false};
    bool vsyncStop{false};
    std::atomic<bool> vsyncPosted{false};

    void vsyncLoop() {
        for (;;) {
            {
                std::unique_lock<std::mutex> lk(vsyncLock);
                vsyncCv.wait(lk, [&]() { return vsyncStop || vsyncWanted; });
                if (vsyncStop) return;
            }
            if (FAILED(DwmFlush())) {
                Sleep(8);
            }
            {
                std::lock_guard<std::mutex> lk(vsyncLock);
                if (vsyncStop) return;
                if (!vsyncWanted) continue;
            }
            if (hwnd && !vsyncPosted.exchange(true, std::memory_order_acq_rel)) {
                PostMessageW(hwnd, vsyncTickEvent, 0, 0);
            }
        }
    }

    void syncHighResTimer() noexcept {
        const bool visible = hwnd && IsWindowVisible(hwnd) && !IsIconic(hwnd);
        const bool want = visible && (segAnimRunning || rankAnimRunning || rtScrollAnimRunning);
        {
            std::lock_guard<std::mutex> lk(vsyncLock);
            if (vsyncWanted != want) {
                vsyncWanted = want;
                if (want) vsyncCv.notify_one();
            }
        }
        if (want == highResTimerActive) return;
        highResTimerActive = want;
    }

    void stopRankAnimTimer() noexcept {
        if (rankAnimRunning) {
            rankAnimRunning = false;
            syncHighResTimer();
        }
    }

    void stopRtScrollAnim() noexcept {
        if (rtScrollAnimRunning) {
            rtScrollAnimRunning = false;
            syncHighResTimer();
        }
    }

    void releaseRtStaticCache() {
        rtStaticPixels.clear();
        rtStaticPixels.shrink_to_fit();
        rtStaticW = 0;
        rtStaticH = 0;
        rtStaticValid = false;
    }

    void releaseHistChartCache() {
        histChartDib.release();
        histChartValid = false;
        histChartCachedLegendRects.clear();
        histChartCachedLegendRects.shrink_to_fit();
    }

    std::wstring directory;
    std::wstring probePath;
    std::wstring customClassName{windowClass};
    Preferences prefs;

    // Navigation & view state
    int tab{0}; // 0=Realtime, 1=History, 2=Settings
    bool globalMode{false}; // false=Clash(0), true=Windows ETW(1)
    bool paused{false};
    int sortCol{4}; // 0=name, 1=now, 2=up, 3=down, 4=total
    bool sortDesc{true};
    std::wstring realtimeQuery, historyQuery;

    // Live collection state
    std::mutex frameLock;
    std::vector<Frame> inbox[2];
    unsigned clearSeq[2]{};
    std::atomic<bool> uiUpdatePosted{false};

    std::mutex optionsLock;
    CollectorOptions desiredOptions{};
    uint64_t optionsVersion{1};

    int displayedDay{};
    Tally todayApps[2];
    Bytes todayTotals[2]{};
    ProxyUsage todayProxy{};
    int monitorRange{};
    static constexpr const wchar_t* rangeLabels[]{L"当天", L"近24小时", L"近7天", L"近30天", L"全部"};
    Tally rangeApps;
    Bytes rangeTotal{};
    struct RangeKey {
        int mode{}, first{}, minute{}, last{}, retention{};
        bool operator==(const RangeKey&) const = default;
    };
    std::optional<RangeKey> loadedRange;
    Bytes liveBytes[2]{};
    double lastSeconds[2]{0.85, 0.85};
    std::vector<Rates> rateHistory[2];
    std::vector<Rates> shownCurve;
    uint64_t shownCurveSeq{};
    int shownCurveMode{-1}, pinnedSample{-1};
    RECT samplePlot{};
    int hoverSlot{-1}; // horizontal plot slot, stable while new samples arrive
    std::wstring modeStatus[2]{connecting, connecting};
    bool modeLive[2]{};

    std::vector<Row> realtimeRows;
    // Smooth ranking animation: displayed row position (in row units) and usage-bar share per app.
    struct RankAnim { float pos{}; float share{}; float fade{1.f}; };
    std::unordered_map<std::wstring, RankAnim> rtAnim;

    float rtShareTarget(const Row& r, uint64_t maxB) const {
        return float(double(r.total.total()) / double(std::max<uint64_t>(1, maxB)));
    }

    // Advances the animation one step using real elapsed time; returns true while any visible row is still moving.
    bool stepRankAnim(bool advance) {
        uint64_t maxB = 1;
        for (const auto& r : realtimeRows) maxB = std::max(maxB, r.total.total());
        float dt = 1.f / 60.f;
        if (advance) {
            if (rankAnimFreq.QuadPart == 0) QueryPerformanceFrequency(&rankAnimFreq);
            LARGE_INTEGER now{};
            QueryPerformanceCounter(&now);
            if (rankAnimLastQpc.QuadPart > 0 && rankAnimFreq.QuadPart > 0) {
                const double elapsed = double(now.QuadPart - rankAnimLastQpc.QuadPart) / double(rankAnimFreq.QuadPart);
                dt = float(std::clamp(elapsed, 1.0 / 240.0, 1.0 / 20.0));
            }
            rankAnimLastQpc = now;
        }
        const float kPos = 1.f - std::exp(-18.5f * dt);
        const float kFade = 1.f - std::exp(-14.5f * dt);
        const int visLo = std::max(0, rtScroll - 2);
        const int visHi = rtScroll + std::max(1, rtVisibleRows) + 2;
        bool active = false;
        for (size_t i = 0; i < realtimeRows.size(); ++i) {
            auto it = rtAnim.find(realtimeRows[i].path);
            if (it == rtAnim.end()) continue;
            auto& a = it->second;
            const float tp = float(i), ts = rtShareTarget(realtimeRows[i], maxB);
            const bool nearViewport =
                (int(i) >= visLo && int(i) <= visHi) ||
                (a.pos >= float(visLo) && a.pos <= float(visHi));
            if (!nearViewport) {
                // Offscreen rows snap immediately so hidden rows never spin a background animation timer.
                a.pos = tp;
                a.share = ts;
                a.fade = 1.f;
                continue;
            }
            if (advance) {
                a.pos += (tp - a.pos) * kPos;
                a.share += (ts - a.share) * kPos;
                a.fade += (1.f - a.fade) * kFade;
            }
            if (a.fade > 0.985f) a.fade = 1.f; else active = true;
            if (std::fabs(tp - a.pos) < 0.01f) a.pos = tp; else active = true;
            if (std::fabs(ts - a.share) < 0.003f) a.share = ts; else active = true;
        }
        return active;
    }

    void syncRankAnim() {
        uint64_t maxB = 1;
        for (const auto& r : realtimeRows) maxB = std::max(maxB, r.total.total());
        const bool first = rtAnim.empty();
        std::unordered_map<std::wstring, RankAnim> next;
        next.reserve(realtimeRows.size());
        for (size_t i = 0; i < realtimeRows.size(); ++i) {
            const auto& r = realtimeRows[i];
            auto it = rtAnim.find(r.path);
            if (it != rtAnim.end()) next[r.path] = it->second;
            else next[r.path] = RankAnim{float(i), first ? rtShareTarget(r, maxB) : 0.f, first ? 1.f : 0.f};
        }
        rtAnim.swap(next);
        const bool canAnimate = hwnd && tab == 0 && IsWindowVisible(hwnd) && !IsIconic(hwnd);
        if (canAnimate && stepRankAnim(false)) {
            if (!rankAnimRunning) {
                rankAnimRunning = true;
                if (rankAnimFreq.QuadPart == 0) QueryPerformanceFrequency(&rankAnimFreq);
                QueryPerformanceCounter(&rankAnimLastQpc);
                syncHighResTimer();
            }
        } else if (!canAnimate) {
            stopRankAnimTimer();
        }
    }

    // Silky 60fps spring-gliding Liquid Glass segmented capsule controls (4 groups):
    // 0 = Top Nav (实时监控|历史统计|设置), 1 = Realtime Mode (Clash|Windows),
    // 2 = History Granularity (天|小时), 3 = History View (列表|折线|柱状).
    enum { historyRangeGroup = 5, historySourceGroup, historyFormatGroup, historyDatesGroup, kSegGroupCount };
    static constexpr int kMaxSegItems = 5;

    struct SegItemSpec {
        int x{}, y{}, w{}, h{};
        const wchar_t* label{};
        WORD cmdId{};
    };

    struct SegGroupLayout {
        int trackX{}, trackY{}, trackW{}, trackH{};
        int count{};
        int activeIdx{};
        bool visible{};
        SegItemSpec items[kMaxSegItems]{};
    };

    struct SegAnim {
        float x{}; // track-relative logical X
        float w{}; // logical width
        float vx{};
        float vw{};
        float lift{}; // 0 = resting capsule pill, 1 = elevated refractive liquid-glass droplet
        bool init{};
    };

    SegAnim segAnim[kSegGroupCount]{};
    bool segAnimRunning{};
    LARGE_INTEGER segAnimFreq{};
    LARGE_INTEGER segAnimLastQpc{};
    int segHoverGroup{-1};
    int segHoverIdx{-1};
    int segDownGroup{-1};
    int segDownIdx{-1};
    bool segDragging{};
    int segDragStartX{};
    float segDragOffsetX{};
    float segDragTargetX{};
    float segDragTargetW{};
    int segDragHoverIdx{-1};
    std::vector<uint32_t> segLensScratch;

    // Custom integrated titlebar window controls (0=Minimize, 1=Maximize/Restore, 2=Close)
    int capHover{-1};
    int capDown{-1};

    bool isUpdatePillVisible() const noexcept {
        return hasUpdateAvailable() ||
               updateFlowState == UpdateFlowState::Downloading ||
               updateFlowState == UpdateFlowState::Applying;
    }

    RECT captionBtnRect(int idx, int W) const noexcept {
        if (idx == 0) return RECT{W - 110, 13, W - 78, 41};
        if (idx == 1) return RECT{W - 76,  13, W - 44, 41};
        if (idx == 2) return RECT{W - 42,  13, W - 10, 41};
        return RECT{};
    }

    int hitTestCaption(POINT ptLogical, int W) const noexcept {
        for (int i = 0; i < 3; ++i) {
            const RECT r = captionBtnRect(i, W);
            if (PtInRect(&r, ptLogical)) return i;
        }
        return -1;
    }

    RECT updatePillRect(int W) const noexcept {
        const int rightEdge = W - 126;
        const int updW = (isAdmin && W < 856) ? 96 : 118;
        return RECT{rightEdge - updW, 14, rightEdge, 40};
    }

    RECT glassQuickRect(int W) const noexcept {
        const int rightEdge = W - 126;
        const bool showUpd = isUpdatePillVisible();
        const int updW = (isAdmin && W < 856) ? 96 : 118;
        const int glassW = 72;
        const int gx = showUpd ? (rightEdge - updW - 8 - glassW) : (rightEdge - glassW);
        return RECT{gx, 14, gx + glassW, 40};
    }

    int clientLogicalWidth() const {
        if (!hwnd) return 960;
        RECT rc{};
        GetClientRect(hwnd, &rc);
        const int pw = rc.right - rc.left;
        return pw > 0 ? logical(pw) : 960;
    }

    static constexpr int rangeBarWidth = 294;
    static int monitorSearchWidth(int W) { return std::clamp(W - 224 - 166 - 8 - rangeBarWidth, 96, 280); }

    SegGroupLayout buildSegGroupLayout(int g, int W) const {
        SegGroupLayout G{};
        const int pad = 16;
        const int top = contentTop();
        if (g == 0) {
            const int navX = headerNavX(W);
            G.trackX = navX; G.trackY = 9; G.trackW = 236; G.trackH = 36;
            G.count = 3;
            G.activeIdx = std::clamp(tab, 0, 2);
            G.visible = true;
            G.items[0] = {navX + 4,   12, 74, 30, L"实时监控", realtimeId};
            G.items[1] = {navX + 81,  12, 74, 30, L"历史统计", historyId};
            G.items[2] = {navX + 158, 12, 74, 30, L"设置",     settingsId};
        } else if (g == 1) {
            G.trackX = pad; G.trackY = top; G.trackW = 197; G.trackH = 32;
            G.count = 2;
            G.activeIdx = globalMode ? 1 : 0;
            G.visible = (tab == 0);
            G.items[0] = {pad + 4,  top + 3,  86, 26, L"Clash 代理",   clashId};
            G.items[1] = {pad + 93, top + 3, 100, 26, L"Windows 全局", windowsId};
        } else if (g == 2) {
            const int r2Y = top + 36;
            G.trackX = pad; G.trackY = r2Y; G.trackW = 110; G.trackH = 30;
            G.count = 2;
            G.activeIdx = std::clamp(historyGranularity, 0, 1);
            G.visible = (tab == 1);
            G.items[0] = {pad + 4,  r2Y + 3, 46, 24, L"天",   granDayId};
            G.items[1] = {pad + 52, r2Y + 3, 54, 24, L"小时", granHourId};
        } else if (g == 3) {
            const int r2Y = top + 36;
            G.trackX = pad + 118; G.trackY = r2Y; G.trackW = 174; G.trackH = 30;
            G.count = 3;
            G.activeIdx = std::clamp(historyView, 0, 2);
            G.visible = (tab == 1);
            G.items[0] = {pad + 122, r2Y + 3, 54, 24, L"列表", viewListId};
            G.items[1] = {pad + 178, r2Y + 3, 54, 24, L"折线", viewLineId};
            G.items[2] = {pad + 234, r2Y + 3, 54, 24, L"柱状", viewBarId};
        } else if (g == 4) {
            G.trackX = 224 + monitorSearchWidth(W) + 8; G.trackY = top; G.trackW = rangeBarWidth; G.trackH = 32;
            G.count = int(std::size(rangeLabels)); G.activeIdx = monitorRange; G.visible = tab == 0;
            constexpr int widths[]{44, 74, 56, 64, 48};
            int x = G.trackX + 4;
            for (int i = 0; i < G.count; ++i) {
                G.items[i] = {x, top + 3, widths[i], 26, rangeLabels[i], WORD(rangeTodayId + i)};
                x += widths[i];
            }
        }
        if (g >= historyRangeGroup) {
            G.trackY = g == historyDatesGroup ? top + 36 : top;
            G.trackH = 30;
            G.visible = tab == 1 && (g != historyDatesGroup || historySpan == 3);
            auto add = [&](int width, const wchar_t* label, WORD id) {
                G.items[G.count++] = {G.trackX + G.trackW + 4, G.trackY + 3, width, 24, label, id};
                G.trackW += width;
            };
            switch (g) {
            case historyRangeGroup:
                G.trackX = pad; G.activeIdx = historySpan;
                add(46, L"当天", historyTodayId); add(58, L"近7天", historyWeekId);
                add(66, L"近30天", historyMonthId); add(62, L"自定义", historyCustomId);
                break;
            case historySourceGroup:
                G.trackX = pad + 248; G.activeIdx = historySource;
                add(84, L"Clash 代理", historyClashId); add(100, L"Windows 全局", historyWindowsId);
                break;
            case historyFormatGroup:
                G.trackX = W - pad - 54 - 8 - 108; G.activeIdx = historyJson ? 1 : 0;
                add(46, L"CSV", exportCsvId); add(54, L"JSON", exportJsonId);
                break;
            case historyDatesGroup:
                G.trackX = W - pad - 280; G.activeIdx = dateEndpoint;
                add(136, dateCaptions[0].c_str(), firstId); add(136, dateCaptions[1].c_str(), lastId);
                break;
            }
            G.trackW += 8;
        }
        return G;
    }

    RECT historySearchRect(int W) const {
        const auto source = buildSegGroupLayout(historySourceGroup, W);
        const int right = buildSegGroupLayout(historyFormatGroup, W).trackX - 10;
        const int left = std::max(source.trackX + source.trackW + 10, right - 220);
        return {left, contentTop() + 1, right, contentTop() + 29};
    }

    void snapSegAnim(int g) {
        if (g < 0 || g >= kSegGroupCount) return;
        const auto G = buildSegGroupLayout(g, clientLogicalWidth());
        if (G.count <= 0) return;
        const auto& it = G.items[std::clamp(G.activeIdx, 0, G.count - 1)];
        auto& a = segAnim[g];
        a.x = float(it.x - G.trackX);
        a.w = float(it.w);
        a.vx = 0.f;
        a.vw = 0.f;
        a.lift = 0.f;
        a.init = true;
    }

    void ensureSegAnimsInit() {
        for (int g = 0; g < kSegGroupCount; ++g) {
            if (!segAnim[g].init) snapSegAnim(g);
        }
    }

    void invalidateLogicalRect(const RECT& logicalRc, int inflateLogical = 4) const {
        if (!hwnd) return;
        if (prefs.glassMode && !backValidGlass) {
            InvalidateRect(hwnd, nullptr, FALSE);
            return;
        }
        RECT rc{
            std::max(0, px(int(logicalRc.left) - inflateLogical)),
            std::max(0, px(int(logicalRc.top) - inflateLogical)),
            px(int(logicalRc.right) + inflateLogical),
            px(int(logicalRc.bottom) + inflateLogical)
        };
        InvalidateRect(hwnd, &rc, FALSE);
    }

    void invalidateSegGroup(int g) const {
        if (!hwnd || g < 0 || g >= kSegGroupCount) return;
        const auto G = buildSegGroupLayout(g, clientLogicalWidth());
        if (!G.visible) return;
        RECT rc{G.trackX, G.trackY, G.trackX + G.trackW, G.trackY + G.trackH};
        invalidateLogicalRect(rc, 12);
    }

    void invalidateCaptionButtons() const {
        if (!hwnd) return;
        const int W = clientLogicalWidth();
        RECT rc{W - 116, 8, W - 4, 46};
        invalidateLogicalRect(rc, 4);
    }

    void invalidateRealtimeTable() const {
        if (!hwnd) return;
        if (rtTableRect.right > rtTableRect.left && rtTableRect.bottom > rtTableRect.top) {
            invalidateLogicalRect(rtTableRect, 4);
        } else {
            InvalidateRect(hwnd, nullptr, FALSE);
        }
    }

    void invalidateRealtimeListBody() const {
        if (!hwnd) return;
        if (rtListRect.right > rtListRect.left && rtListRect.bottom > rtListRect.top) {
            RECT rc{rtTableRect.left, rtListRect.top, rtTableRect.right, rtListRect.bottom};
            invalidateLogicalRect(rc, 2);
        } else {
            invalidateRealtimeTable();
        }
    }

    void invalidateRealtimeRow(int rowIdx) const {
        if (!hwnd || rowIdx < 0 || rowIdx >= int(realtimeRows.size())) return;
        if (rtListRect.right <= rtListRect.left || rtListRect.bottom <= rtListRect.top) {
            invalidateRealtimeTable();
            return;
        }
        float pos = float(rowIdx);
        if (rankAnimRunning) {
            if (auto it = rtAnim.find(realtimeRows[size_t(rowIdx)].path); it != rtAnim.end()) {
                pos = it->second.pos;
            }
        }
        const int ry = rtListRect.top + int(std::lround(pos * float(rtRowH) - rtScrollPx));
        const int y0 = std::max(int(rtListRect.top), ry);
        const int y1 = std::min(int(rtListRect.bottom), ry + rtRowH);
        if (y1 <= y0) return;
        RECT rc{rtTableRect.left, y0, rtListRect.right, y1};
        invalidateLogicalRect(rc, 2);
    }

    void invalidateHistoryChart() const {
        if (!hwnd) return;
        RECT crc{};
        GetClientRect(hwnd, &crc);
        const int W = std::max(600, logical(crc.right - crc.left));
        const int H = std::max(440, logical(crc.bottom - crc.top));
        const int pad = 16;
        const int bodyTop = contentTop() + 144;
        const int bot = H - footerHeight() - 10;
        RECT rc{pad, bodyTop, W - pad, std::max(bodyTop + 140, bot)};
        invalidateLogicalRect(rc, 4);
    }

    void snapAllSegAnims(bool stopTimer) {
        for (int g = 0; g < kSegGroupCount; ++g) snapSegAnim(g);
        if (stopTimer && segAnimRunning) {
            segAnimRunning = false;
            syncHighResTimer();
        }
    }

    void startSegAnimLoop() {
        if (!hwnd || !IsWindowVisible(hwnd) || IsIconic(hwnd)) return;
        if (!segAnimRunning) {
            segAnimRunning = true;
            if (segAnimFreq.QuadPart == 0) QueryPerformanceFrequency(&segAnimFreq);
            QueryPerformanceCounter(&segAnimLastQpc);
            syncHighResTimer();
        }
    }

    void triggerSegAnim(int g) {
        if (g < 0 || g >= kSegGroupCount) return;
        const auto G = buildSegGroupLayout(g, clientLogicalWidth());
        if (G.count <= 0) return;
        const auto& it = G.items[std::clamp(G.activeIdx, 0, G.count - 1)];
        const float targetX = float(it.x - G.trackX);
        const float targetW = float(it.w);
        auto& a = segAnim[g];
        const bool canAnimate = hwnd && IsWindowVisible(hwnd) && !IsIconic(hwnd) && G.visible && a.init;
        if (!canAnimate) {
            a.x = targetX;
            a.w = targetW;
            a.vx = 0.f;
            a.vw = 0.f;
            a.lift = 0.f;
            a.init = true;
            return;
        }
        const bool posSettled = std::fabs(targetX - a.x) < 0.15f && std::fabs(targetW - a.w) < 0.15f &&
                                std::fabs(a.vx) < 0.2f && std::fabs(a.vw) < 0.2f;
        const bool liftSettled = (segDownGroup != g) && (a.lift < 0.004f);
        if (posSettled && liftSettled) {
            a.x = targetX;
            a.w = targetW;
            a.vx = 0.f;
            a.vw = 0.f;
            a.lift = 0.f;
            return;
        }
        startSegAnimLoop();
        invalidateSegGroup(g);
    }

    uint32_t stepSegAnims() {
        if (!hwnd || !IsWindowVisible(hwnd) || IsIconic(hwnd)) {
            snapAllSegAnims(true);
            return 0u;
        }
        float dt = 1.f / 60.f;
        if (segAnimFreq.QuadPart > 0) {
            LARGE_INTEGER now{};
            QueryPerformanceCounter(&now);
            const double elapsed = double(now.QuadPart - segAnimLastQpc.QuadPart) / double(segAnimFreq.QuadPart);
            segAnimLastQpc = now;
            dt = float(std::clamp(elapsed, 1.0 / 360.0, 1.0 / 25.0));
        }
        const int subSteps = (dt > (1.f / 50.f)) ? 2 : 1;
        const float subDt = dt / float(subSteps);

        const int W = clientLogicalWidth();
        uint32_t dirtyMask = 0u;
        bool anyMoving = false;
        for (int g = 0; g < kSegGroupCount; ++g) {
            const auto G = buildSegGroupLayout(g, W);
            if (G.count <= 0) continue;
            const auto& it = G.items[std::clamp(G.activeIdx, 0, G.count - 1)];
            const bool draggingThis = (segDownGroup == g && segDragging);
            const float targetX = draggingThis ? segDragTargetX : float(it.x - G.trackX);
            const float targetW = draggingThis ? segDragTargetW : float(it.w);
            const float k = draggingThis ? 520.f : 285.f;
            const float d = draggingThis ? 34.f : 23.f;
            auto& a = segAnim[g];
            if (!a.init || !G.visible) {
                a.x = targetX;
                a.w = targetW;
                a.vx = 0.f;
                a.vw = 0.f;
                a.lift = 0.f;
                a.init = true;
                continue;
            }

            const bool posMoving = std::fabs(targetX - a.x) >= 0.15f || std::fabs(targetW - a.w) >= 0.15f ||
                                   std::fabs(a.vx) >= 0.2f || std::fabs(a.vw) >= 0.2f;
            float targetLift = 0.f;
            if (prefs.glassMode) {
                if (segDownGroup == g) {
                    targetLift = (draggingThis || segDownIdx == G.activeIdx) ? 1.f : 0.45f;
                } else {
                    targetLift = std::clamp(std::fabs(a.vx) / 170.f, 0.f, 1.f);
                }
            }
            const bool liftMoving = std::fabs(targetLift - a.lift) >= 0.004f;
            if (!posMoving && !liftMoving) continue;

            dirtyMask |= (1u << g);
            if (posMoving) {
                for (int step = 0; step < subSteps; ++step) {
                    const float ax = k * (targetX - a.x) - d * a.vx;
                    a.vx += ax * subDt;
                    a.x += a.vx * subDt;
                    const float aw = k * (targetW - a.w) - d * a.vw;
                    a.vw += aw * subDt;
                    a.w += a.vw * subDt;
                }
                if (std::fabs(targetX - a.x) < 0.15f && std::fabs(targetW - a.w) < 0.15f &&
                    std::fabs(a.vx) < 0.2f && std::fabs(a.vw) < 0.2f) {
                    a.x = targetX;
                    a.w = targetW;
                    a.vx = 0.f;
                    a.vw = 0.f;
                } else {
                    anyMoving = true;
                }
            }

            if (prefs.glassMode) {
                if (segDownGroup == g) {
                    targetLift = (draggingThis || segDownIdx == G.activeIdx) ? 1.f : 0.45f;
                } else {
                    targetLift = std::clamp(std::fabs(a.vx) / 170.f, 0.f, 1.f);
                }
            } else {
                targetLift = 0.f;
            }
            const float liftRate = (targetLift > a.lift) ? 28.f : 11.5f;
            a.lift += (targetLift - a.lift) * (1.f - std::exp(-liftRate * dt));
            if (std::fabs(targetLift - a.lift) < 0.004f) {
                a.lift = targetLift;
            } else {
                anyMoving = true;
            }
        }
        if (!anyMoving) {
            segAnimRunning = false;
            syncHighResTimer();
        }
        return dirtyMask;
    }

    bool hitTestSeg(POINT ptLogical, int& outGroup, int& outIdx) const {
        const int W = clientLogicalWidth();
        for (int g = 0; g < kSegGroupCount; ++g) {
            const auto G = buildSegGroupLayout(g, W);
            if (!G.visible || G.count <= 0) continue;
            RECT trackRc{G.trackX, G.trackY, G.trackX + G.trackW, G.trackY + G.trackH};
            if (!PtInRect(&trackRc, ptLogical)) continue;
            for (int i = 0; i < G.count; ++i) {
                const auto& it = G.items[i];
                RECT irc{it.x, G.trackY, it.x + it.w, G.trackY + G.trackH};
                if (PtInRect(&irc, ptLogical)) {
                    outGroup = g;
                    outIdx = i;
                    return true;
                }
            }
            int best = 0;
            int bestDist = 1 << 29;
            for (int i = 0; i < G.count; ++i) {
                const int cx = G.items[i].x + G.items[i].w / 2;
                const int dist = std::abs(int(ptLogical.x) - cx);
                if (dist < bestDist) { bestDist = dist; best = i; }
            }
            outGroup = g;
            outIdx = best;
            return true;
        }
        outGroup = -1;
        outIdx = -1;
        return false;
    }

    void paintSegmentedBar(const Surface& s, int g, int W) {
        if (g < 0 || g >= kSegGroupCount) return;
        const auto G = buildSegGroupLayout(g, W);
        if (!G.visible || G.count <= 0) return;
        const auto& T = s.T();

        auto& a = segAnim[g];
        if (!a.init) {
            const auto& it = G.items[std::clamp(G.activeIdx, 0, G.count - 1)];
            a.x = float(it.x - G.trackX);
            a.w = float(it.w);
            a.vx = 0.f;
            a.vw = 0.f;
            a.lift = 0.f;
            a.init = true;
        }

        const float thumbY = float(G.items[0].y);
        const float thumbH = float(G.items[0].h);
        const float trackR = s.glass ? (float(G.trackH) * 0.5f) : std::min(11.f, float(G.trackH) * 0.34f);
        const float thumbR = s.glass ? (thumbH * 0.5f) : std::max(5.f, trackR - 3.f);
        s.capsuleTrack(float(G.trackX), float(G.trackY), float(G.trackW), float(G.trackH));

        const float absVx = std::fabs(a.vx);
        const float stretch = std::min(6.f, absVx * 0.009f);
        const float speedNorm = std::clamp(absVx / 650.f, 0.f, 1.f);
        const float lift = s.glass ? std::clamp(a.lift, 0.f, 1.f) : 0.f;
        float drawX = float(G.trackX) + a.x - stretch * 0.5f;
        float drawW = std::max(12.f, a.w + stretch);
        const float minX = float(G.trackX) + 2.f;
        const float maxR = float(G.trackX + G.trackW) - 2.f;
        if (drawX < minX) {
            drawW = std::max(12.f, drawW - (minX - drawX));
            drawX = minX;
        }
        if (drawX + drawW > maxR) {
            drawW = std::max(12.f, maxR - drawX);
        }

        // Soft hover/press highlight under the gliding thumb for inactive segments
        if (!(segDownGroup == g && segDragging) &&
            segHoverGroup == g && segHoverIdx >= 0 && segHoverIdx < G.count) {
            const auto& hi = G.items[segHoverIdx];
            const float ov = std::max(0.f, std::min(float(hi.x + hi.w), drawX + drawW) - std::max(float(hi.x), drawX));
            const float frac = std::clamp(ov / std::max(1.f, float(hi.w)), 0.f, 1.f);
            if (frac < 0.85f) {
                const bool isDown = (segDownGroup == g && segDownIdx == segHoverIdx);
                const float fade = 1.f - frac;
                if (s.glass) {
                    const COLORREF hcol = T.isDark ? RGB(255, 255, 255) : RGB(15, 23, 42);
                    const BYTE baseA = isDown ? (T.isDark ? 30 : 22) : (T.isDark ? 16 : 12);
                    const BYTE ha = BYTE(std::clamp(int(std::lround(float(baseA) * fade)), 0, 255));
                    if (ha > 0) {
                        s.round(float(hi.x), float(hi.y), float(hi.w), float(hi.h),
                                hcol, hcol, thumbR, ha, 0.f, 0);
                    }
                } else {
                    const COLORREF hcol = isDown ? T.segDownBg : T.segHoverBg;
                    const BYTE ha = BYTE(std::clamp(int(std::lround(255.f * fade)), 0, 255));
                    if (ha > 0) {
                        s.round(float(hi.x), float(hi.y), float(hi.w), float(hi.h), hcol, hcol, thumbR, ha, 0.f, 0);
                    }
                }
            }
        }

        // Resting capsule pill (fades smoothly into crystal-clear refractive droplet when lifted/gliding)
        const bool thumbHover = (segHoverGroup == g && segHoverIdx == G.activeIdx);
        if (s.glass && s.gfx) {
            const float restVis = std::clamp(1.f - lift * 0.92f, 0.f, 1.f);
            if (restVis > 0.02f) {
                const float sc = s.scale;
                const float pxX = drawX * sc, pxY = thumbY * sc, pxW = drawW * sc, pxH = thumbH * sc, pxR = thumbR * sc;
                const float inset = 0.5f * sc;
                const float innerW = std::max(1.f, pxW - inset * 2.f);
                const float innerH = std::max(1.f, pxH - inset * 2.f);
                Gdiplus::GraphicsPath tp;
                addRoundRectPath(tp, pxX + inset, pxY + inset, innerW, innerH, pxR);

                if (T.isDark) {
                    const BYTE shA = BYTE(std::clamp(int(std::lround(30.f * restVis)), 0, 255));
                    if (shA > 0) {
                        s.round(drawX, thumbY + 1.2f, drawW, thumbH, T.shadowCol, T.shadowCol, thumbR, shA, 0.f, 0);
                    }
                    const int fillA = int(std::lround(float(44 + (thumbHover ? 10 : 0)) * restVis));
                    Gdiplus::SolidBrush fillB(gdipColor(RGB(255, 255, 255), BYTE(std::clamp(fillA, 0, 255))));
                    s.gfx->FillPath(&fillB, &tp);
                } else {
                    // Clean translucent frosted-neutral active pill inside bright white glass capsule
                    const int fillA = int(std::lround(float(25 + (thumbHover ? 6 : 0)) * restVis));
                    Gdiplus::SolidBrush fillB(gdipColor(RGB(15, 23, 42), BYTE(std::clamp(fillA, 0, 255))));
                    s.gfx->FillPath(&fillB, &tp);
                }

                if (pxH > 6.f) {
                    const float sheenH = std::min(innerH, std::max(6.f, pxH * 0.48f));
                    const int sheenA = int(std::lround(float(T.isDark ? 34 : 118) * restVis));
                    if (sheenA > 0) {
                        Gdiplus::LinearGradientBrush sheen(
                            Gdiplus::PointF(pxX, pxY + inset),
                            Gdiplus::PointF(pxX, pxY + inset + sheenH),
                            gdipColor(RGB(255, 255, 255), BYTE(std::clamp(sheenA, 0, 255))),
                            gdipColor(RGB(255, 255, 255), 0));
                        sheen.SetWrapMode(Gdiplus::WrapModeTileFlipXY);
                        Gdiplus::GraphicsPath sheenP;
                        addTopRoundRectPath(sheenP, pxX + inset, pxY + inset, innerW, sheenH, pxR);
                        s.gfx->FillPath(&sheen, &sheenP);
                    }
                }

                const int topRimA = int(std::lround(float(T.isDark ? (96 + (thumbHover ? 24 : 0)) : 196) * restVis));
                const int botRimA = int(std::lround(float(T.isDark ? 28 : 56) * restVis));
                if (topRimA > 0) {
                    Gdiplus::LinearGradientBrush rimGrad(
                        Gdiplus::PointF(pxX, pxY),
                        Gdiplus::PointF(pxX, pxY + std::max(2.f, pxH)),
                        gdipColor(RGB(255, 255, 255), BYTE(std::clamp(topRimA, 0, 255))),
                        gdipColor(T.glassSpecBotCol, BYTE(std::clamp(botRimA, 0, 255))));
                    rimGrad.SetWrapMode(Gdiplus::WrapModeTileFlipXY);
                    Gdiplus::Pen rimPen(&rimGrad, std::max(1.f, 1.05f * sc));
                    s.gfx->DrawPath(&rimPen, &tp);
                }
            }
        } else {
            s.round(drawX, thumbY + 1.f, drawW, thumbH, T.shadowCol, T.shadowCol, thumbR, T.isDark ? 36 : 14, 0.f, 0);
            COLORREF bd = thumbHover ? T.strongBorder : T.borderCol;
            if (speedNorm > 0.04f) bd = lerpColor(bd, T.accentTintBorder, speedNorm * 0.75f);
            s.round(drawX, thumbY, drawW, thumbH, T.cardBg, bd, thumbR, 255, 1.f, 255);
        }

        // Cross-fading labels weighted by overlap with the gliding thumb / lifted glass droplet
        const float bulgeY = std::min(4.2f, thumbH * 0.16f) * lift;
        const float bulgeX = std::min(6.0f, 4.5f + speedNorm * 2.5f) * lift;
        const float ovL = drawX - bulgeX * 0.45f;
        const float ovR = drawX + drawW + bulgeX * 0.45f;
        const COLORREF activeCol = (s.glass && T.isDark) ? RGB(240, 248, 255) : T.accentBlue;
        for (int i = 0; i < G.count; ++i) {
            const auto& it = G.items[i];
            const float segL = float(it.x);
            const float segR = float(it.x + it.w);
            const float ov = std::max(0.f, std::min(segR, ovR) - std::max(segL, ovL));
            const float frac = std::clamp(ov / std::max(1.f, float(it.w)), 0.f, 1.f);
            const bool isHov = (segHoverGroup == g && segHoverIdx == i);
            const COLORREF idleCol = isHov ? lerpColor(T.inkSecondary, T.inkPrimary, 0.45f) : T.inkSecondary;
            const COLORREF textCol = lerpColor(idleCol, activeCol, frac);
            s.txt(boldFont, textCol, it.label, it.x, it.y, it.w, it.h, DT_CENTER);
        }

        // Optical convex Liquid Glass droplet lens pass over live refracted labels & track
        if (s.glass && lift > 0.005f && s.pargbPixels && s.lensScratch) {
            const float lensX = drawX - bulgeX;
            const float lensY = thumbY - bulgeY;
            const float lensW = drawW + bulgeX * 2.f;
            const float lensH = thumbH + bulgeY * 2.f;
            const float sc = s.scale;
            const float velNormX = std::clamp(a.vx / 480.f, -1.f, 1.f);
            applyLiquidGlassLensOnPargb(
                s.pargbPixels, s.pargbW, s.pargbH, s.pargbStride, s.clipPx,
                (lensX + lensW * 0.5f) * sc, (lensY + lensH * 0.5f) * sc,
                (lensW * 0.5f) * sc, (lensH * 0.5f) * sc,
                sc, lift, T.isDark, velNormX, *s.lensScratch);
        }
    }
    int rtScroll{0};
    float rtScrollPx{0.f};
    float rtTargetScrollPx{0.f};
    int rtMaxScrollPx{0};
    int rtSelectedRow{-1};
    int rtHoverRow{-1};
    bool rtDraggingScroll{};
    int rtDragGrabOffset{};
    RECT rtTableRect{}, rtListRect{}, rtScrollTrackRect{}, rtScrollThumbRect{};
    RECT rtColRects[5]{};
    int rtRowH{34};
    int rtVisibleRows{1};
    int rtMaxScroll{0};

    void clampRtScroll() noexcept {
        const int listH = std::max(rtRowH, int(rtListRect.bottom - rtListRect.top));
        rtVisibleRows = std::max(1, listH / std::max(1, rtRowH));
        rtMaxScroll = std::max(0, int(realtimeRows.size()) - rtVisibleRows);
        rtMaxScrollPx = std::max(0, int(realtimeRows.size()) * rtRowH - listH);
        const float maxPx = float(rtMaxScrollPx);
        rtTargetScrollPx = std::clamp(rtTargetScrollPx, 0.f, maxPx);
        rtScrollPx = std::clamp(rtScrollPx, 0.f, maxPx);
        rtScroll = std::clamp(int(std::lround(rtScrollPx / float(std::max(1, rtRowH)))), 0, rtMaxScroll);
        if (rtMaxScrollPx <= 0) stopRtScrollAnim();
    }

    void setRtScrollImmediate(float pxOff) noexcept {
        const float clamped = std::clamp(pxOff, 0.f, float(std::max(0, rtMaxScrollPx)));
        rtScrollPx = clamped;
        rtTargetScrollPx = clamped;
        rtScroll = std::clamp(int(std::lround(rtScrollPx / float(std::max(1, rtRowH)))), 0, rtMaxScroll);
        stopRtScrollAnim();
    }

    void scrollRtSmoothTo(float targetPx) {
        const float clamped = std::clamp(targetPx, 0.f, float(std::max(0, rtMaxScrollPx)));
        rtTargetScrollPx = clamped;
        if (std::fabs(rtTargetScrollPx - rtScrollPx) < 0.4f) {
            setRtScrollImmediate(clamped);
            return;
        }
        const bool canAnimate = hwnd && tab == 0 && IsWindowVisible(hwnd) && !IsIconic(hwnd);
        if (!canAnimate) {
            setRtScrollImmediate(clamped);
            return;
        }
        if (!rtScrollAnimRunning) {
            rtScrollAnimRunning = true;
            if (rankAnimFreq.QuadPart == 0) QueryPerformanceFrequency(&rankAnimFreq);
            QueryPerformanceCounter(&rtScrollLastQpc);
            syncHighResTimer();
        }
    }

    bool stepRtSmoothScroll() {
        if (!rtScrollAnimRunning) return false;
        if (tab != 0 || !hwnd || !IsWindowVisible(hwnd) || IsIconic(hwnd)) {
            setRtScrollImmediate(rtTargetScrollPx);
            return false;
        }
        float dt = 1.f / 60.f;
        if (rankAnimFreq.QuadPart == 0) QueryPerformanceFrequency(&rankAnimFreq);
        LARGE_INTEGER now{};
        QueryPerformanceCounter(&now);
        if (rtScrollLastQpc.QuadPart > 0 && rankAnimFreq.QuadPart > 0) {
            const double elapsed = double(now.QuadPart - rtScrollLastQpc.QuadPart) / double(rankAnimFreq.QuadPart);
            dt = float(std::clamp(elapsed, 1.0 / 360.0, 1.0 / 25.0));
        }
        rtScrollLastQpc = now;
        const float prev = rtScrollPx;
        const float k = 1.f - std::exp(-22.f * dt);
        rtScrollPx += (rtTargetScrollPx - rtScrollPx) * k;
        if (std::fabs(rtTargetScrollPx - rtScrollPx) < 0.35f) {
            rtScrollPx = rtTargetScrollPx;
            rtScroll = std::clamp(int(std::lround(rtScrollPx / float(std::max(1, rtRowH)))), 0, rtMaxScroll);
            stopRtScrollAnim();
        } else {
            rtScroll = std::clamp(int(std::lround(rtScrollPx / float(std::max(1, rtRowH)))), 0, rtMaxScroll);
        }
        return std::fabs(rtScrollPx - prev) > 0.01f;
    }

    void onVsyncTick() {
        vsyncPosted.store(false, std::memory_order_release);
        if (!hwnd || !IsWindowVisible(hwnd) || IsIconic(hwnd)) {
            snapAllSegAnims(true);
            stopRankAnimTimer();
            stopRtScrollAnim();
            return;
        }
        if (segAnimRunning) {
            const uint32_t dirtyMask = stepSegAnims();
            for (int g = 0; g < kSegGroupCount; ++g) {
                if (dirtyMask & (1u << g)) invalidateSegGroup(g);
            }
        }
        bool tableDirty = false;
        if (rankAnimRunning) {
            const bool active = stepRankAnim(true);
            if (!active) stopRankAnimTimer();
            if (tab == 0) tableDirty = true;
        }
        if (rtScrollAnimRunning) {
            if (stepRtSmoothScroll() && tab == 0) tableDirty = true;
        }
        if (tableDirty) {
            invalidateRealtimeListBody();
        }
        syncHighResTimer();
    }

    // Background threads & SQLite persistence
    std::atomic<bool> stopping{false};
    std::atomic<bool> stoppingPersist{false};
    std::atomic<bool> pauseFlag{false};
    std::thread collectThread_;
    std::mutex collectWakeLock;
    std::condition_variable collectWakeCv;

    std::thread persistThread_;
    std::mutex pendingLock;
    struct UsageRequest { uint64_t id{}; int day{}; std::optional<RangeKey> range; };
    struct UsageSnapshot {
        Tally today[2], range;
        Bytes totals[2]{}, rangeTotal{};
        ProxyUsage proxy;
        void addToday(int mode, const std::wstring& app, Bytes bytes) {
            today[mode][app] += bytes; totals[mode] += bytes;
        }
        void addRange(const std::wstring& app, Bytes bytes) { range[app] += bytes; rangeTotal += bytes; }
    };
    uint64_t usageGeneration{};
    std::optional<UsageRequest> usageRequest;
    std::optional<UsageSnapshot> usageReply;
    // Samples accepted after the writer detached its batch, until the UI adopts
    // its snapshot. This keeps a range switch atomic without a UI-side DB lock.
    bool collectingSuffix{};
    MinuteBatches snapshotSuffix;
    ProxyByDay snapshotProxySuffix;
    std::condition_variable persistCv;
    Batches pending;
    MinuteBatches pendingRecent;
    ProxyByDay pendingProxy;
    Batches unshownUsage;
    ProxyByDay unshownProxy;
    std::vector<DownloadMinute> pendingMinutes;
    bool persistFlushRequested{};
    bool persistPruneRequested{};
    bool persistShrinkRequested{};
    bool dbDirtySinceShrink{};
    int persistRetention{90};
    bool persistDiagLog{};
    bool diskError{};
    std::wstring diskErrorDetail;
    std::atomic<bool> persistNotifyPosted{false};

    // Async LRU icon cache
    struct IconEntry {
        int imageIndex{};
        std::list<std::wstring>::iterator lruIt;
    };
    struct IconLoadResult {
        std::wstring key;
        HICON icon{};
    };
    std::list<std::wstring> iconLru;
    std::unordered_map<std::wstring, IconEntry> iconCache;
    std::unordered_set<std::wstring> iconPending;
    std::thread iconThread_;
    std::mutex iconLock;
    std::condition_variable iconCv;
    std::deque<std::wstring> iconQueue;
    std::vector<IconLoadResult> iconResults;
    std::atomic<bool> iconEventPosted{false};

    // History state
    int historySpan{0}; // 0=Today, 1=7d, 2=30d, 3=Custom
    int historySource{};
    bool historyJson{};
    int dateEndpoint{}, customDates[2]{};
    int calendarCursor{}, calendarToday{};
    bool calendarMonths{};
    std::wstring dateCaptions[2];
    int historyGranularity{1}; // 0=Daily, 1=Hourly
    int historyView{0}; // 0=List, 1=Line, 2=Bar
    int drillDay{0};
    int drillHour{-1};
    int histSortCol{3}; // 0=app, 1=up, 2=down, 3=total
    bool histSortDesc{true};

    struct PeriodRow {
        int day{};
        int hour{-1};
        std::wstring label;
        Bytes bytes;
    };
    std::vector<PeriodRow> displayedPeriods;
    std::vector<Usage> displayedApps;
    std::unordered_map<std::wstring, std::wstring> histDisplayNames;
    Bytes historyDisplayTotal{};
    std::wstring exactHistoryPath;
    DayComparison dayComparison;
    int comparisonDay{}, comparisonMode{-1};
    RECT comparisonRect{};
    fs_chart::ChartModel chartModel;
    int chartHoverBucket{-1};
    int chartHoverLegend{-1};
    RECT chartPlotRect{};
    std::vector<RECT> chartLegendRects;
    std::vector<std::wstring> periodCellCache;
    std::vector<std::wstring> appCellCache;
    std::wstring exportStatusMsg;
    ULONGLONG exportStatusUntil{};

    // Settings & updater state
    std::wstring settingsNotice;
    bool settingsNoticeError{};
    ULONGLONG settingsNoticeUntil{};

    std::thread updateCheckThread_;
    std::thread updateDownloadThread_;
    std::shared_ptr<UpdateJob> activeUpdateJob;
    std::shared_ptr<DownloadJob> activeDownloadJob;
    uint64_t updateRequestSeq{};
    uint64_t downloadRequestSeq{};
    bool checkingUpdate{};
    bool bannerDismissed{};
    UpdateCheckResult updateResult;
    UpdateFlowState updateFlowState{UpdateFlowState::Idle};
    uint64_t downloadDoneBytes{};
    uint64_t downloadTotalBytes{};
    int downloadAnimPhase{};
    std::wstring updateFlowMessage;
    std::wstring updateFlowErrorDetail;
    RECT updateErrorRect{};
    RECT footerErrorRect{};
    RECT footerCpuRect{};
    RECT footerMemRect{};
    int footerHoverPill{-1};
    bool selfUsageTimerRunning{false};
    UINT cachedFooterDpi{};
    int cachedCpuLblW{};
    int cachedMemLblW{};
    SelfUsageSampler selfUsage;

    // Popup interactive rects
    RECT popModeRect{}, popOpenRect{};
    std::vector<RECT> popAppRects;
    std::vector<std::wstring> popAppPaths;
    int paintedPopupMode{};
    int popHoverApp{-1};

    // Tooltip state
    std::wstring lastTooltipText;

    int px(int u) const noexcept { return MulDiv(u, int(dpi), 96); }
    int logical(int p) const noexcept { return MulDiv(p, 96, int(dpi)); }
    int popPx(int u) const noexcept { return MulDiv(u, int(popupDpi), 96); }
    int popLogical(int p) const noexcept { return MulDiv(p, 96, int(popupDpi)); }

    static HFONT createFontPx(int heightPx, int weight = FW_NORMAL, fs_font::Role role = fs_font::Role::Ui) {
        return fs_font::FontManager::instance().createFontPx(heightPx, weight, role);
    }

    static void destroyFont(HFONT& f) {
        if (f) { DeleteObject(f); f = nullptr; }
    }

    void rebuildMainFonts() {
        textCache.clear();
        cachedMetricsDpi = 0;
        cachedFooterDpi = 0;
        destroyFont(brandFont); destroyFont(titleFont); destroyFont(metaFont);
        destroyFont(boldFont); destroyFont(numFont); destroyFont(kpiFont);
        destroyFont(monoFont); destroyFont(smallMonoFont); destroyFont(pillFont); destroyFont(headerFont);
        // macOS HIG typography hierarchy: Medium (500) for controls/labels, Semibold (600) for titles/KPIs.
        brandFont  = createFontPx(px(16), FW_SEMIBOLD, fs_font::Role::Display);
        titleFont  = createFontPx(px(14), FW_SEMIBOLD, fs_font::Role::Ui);
        metaFont   = createFontPx(px(12), FW_NORMAL,   fs_font::Role::Ui);
        boldFont   = createFontPx(px(12), FW_MEDIUM,   fs_font::Role::Ui);
        numFont    = createFontPx(px(14), FW_SEMIBOLD, fs_font::Role::Display);
        kpiFont    = createFontPx(px(21), FW_BOLD,     fs_font::Role::Display);
        monoFont      = createFontPx(px(12), FW_NORMAL, fs_font::Role::Mono);
        smallMonoFont = createFontPx(px(11), FW_MEDIUM, fs_font::Role::Mono);
        pillFont      = createFontPx(px(11), FW_MEDIUM, fs_font::Role::Ui);
        headerFont = createFontPx(px(12), FW_MEDIUM,   fs_font::Role::Ui);
        updateNotesView.setDpi(dpi);
        applyFontsToChildren();
    }

    void rebuildPopupFonts() {
        textCache.clear();
        destroyFont(popBrandFont); destroyFont(popTitleFont); destroyFont(popMetaFont);
        destroyFont(popBoldFont); destroyFont(popNumFont); destroyFont(popMonoFont); destroyFont(popPillFont);
        popBrandFont = createFontPx(popPx(14), FW_SEMIBOLD, fs_font::Role::Display);
        popTitleFont = createFontPx(popPx(13), FW_SEMIBOLD, fs_font::Role::Ui);
        popMetaFont  = createFontPx(popPx(12), FW_NORMAL,   fs_font::Role::Ui);
        popBoldFont  = createFontPx(popPx(12), FW_MEDIUM,   fs_font::Role::Ui);
        popNumFont   = createFontPx(popPx(15), FW_SEMIBOLD, fs_font::Role::Display);
        popMonoFont  = createFontPx(popPx(11), FW_NORMAL,   fs_font::Role::Mono);
        popPillFont  = createFontPx(popPx(11), FW_MEDIUM,   fs_font::Role::Ui);
    }

    void applyFontsToChildren() {
        HWND all[]{
            searchBox, clashBtn, windowsBtn, pauseBtn, clearBtn,
            realtimeBtn, historyBtn, settingsBtn, glassQuickBtn, updatePillBtn,
            bannerViewBtn, bannerDownloadBtn, bannerCancelBtn, bannerCloseBtn,
            granDayBtn, granHourBtn, viewListBtn, viewLineBtn, viewBarBtn, exportBtn, backBtn,
            periodList, appList,
            autostartBtn, silentBtn, adminBtn, closeBtn, loopbackBtn, diagLogBtn, glassModeBtn, highPerfCacheBtn,
            themeCombo, retentionCombo, clashEndpointBox, clashSecretBox, saveClashBtn, resetClashBtn,
            autoCheckBtn, updateUrlBox, saveUrlBtn, resetUrlBtn,
            checkUpdateBtn, downloadUpdateBtn, browserDownloadBtn, skipUpdateBtn, cancelDownloadBtn
        };
        for (HWND c : all) {
            if (!c) continue;
            HFONT f = boldFont;
            if (c == searchBox ||
                c == themeCombo || c == retentionCombo || c == clashEndpointBox || c == clashSecretBox ||
                c == updateUrlBox || c == periodList || c == appList) {
                f = metaFont;
            }
            SendMessageW(c, WM_SETFONT, WPARAM(f), TRUE);
        }
        for (HWND cb : {retentionCombo, themeCombo}) {
            if (!cb) continue;
            SendMessageW(cb, CB_SETITEMHEIGHT, WPARAM(-1), LPARAM(px(20)));
            SendMessageW(cb, CB_SETITEMHEIGHT, WPARAM(0), LPARAM(px(24)));
        }
    }

    static bool allocDib32(HDC refDc, int w, int h, HDC& dc, HBITMAP& bmp, HGDIOBJ& oldBmp, uint32_t*& pixels,
                           int& cw, int& ch, int& allocW, int& allocH, int alignStep = 128) {
        if (w <= 0 || h <= 0) return false;
        if (dc && bmp && pixels && allocW >= w && allocH >= h) {
            cw = w;
            ch = h;
            return true;
        }
        if (dc) {
            if (oldBmp) SelectObject(dc, oldBmp);
            DeleteDC(dc);
            dc = nullptr; oldBmp = nullptr;
        }
        if (bmp) { DeleteObject(bmp); bmp = nullptr; }
        pixels = nullptr; cw = 0; ch = 0; allocW = 0; allocH = 0;

        const int step = std::max(1, alignStep);
        const int capW = std::max(w, ((w + step - 1) / step) * step);
        const int capH = std::max(h, ((h + step - 1) / step) * step);

        dc = CreateCompatibleDC(refDc);
        if (!dc) return false;
        BITMAPINFO bmi{};
        bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
        bmi.bmiHeader.biWidth = capW;
        bmi.bmiHeader.biHeight = -capH; // top-down 32bpp premultiplied ARGB
        bmi.bmiHeader.biPlanes = 1;
        bmi.bmiHeader.biBitCount = 32;
        bmi.bmiHeader.biCompression = BI_RGB;
        void* bits = nullptr;
        bmp = CreateDIBSection(refDc, &bmi, DIB_RGB_COLORS, &bits, nullptr, 0);
        if (!bmp || !bits) {
            if (bmp) { DeleteObject(bmp); bmp = nullptr; }
            DeleteDC(dc); dc = nullptr;
            return false;
        }
        oldBmp = SelectObject(dc, bmp);
        pixels = static_cast<uint32_t*>(bits);
        cw = w; ch = h;
        allocW = capW; allocH = capH;
        return true;
    }

    void releaseBackbuffer() {
        if (backDc) {
            if (backOldBmp) SelectObject(backDc, backOldBmp);
            DeleteDC(backDc);
            backDc = nullptr;
            backOldBmp = nullptr;
        }
        if (backBmp) { DeleteObject(backBmp); backBmp = nullptr; }
        backPixels = nullptr; backW = 0; backH = 0; backAllocW = 0; backAllocH = 0; backValidGlass = false;
        if (btnBackDc) {
            if (btnBackOldBmp) SelectObject(btnBackDc, btnBackOldBmp);
            DeleteDC(btnBackDc);
            btnBackDc = nullptr;
            btnBackOldBmp = nullptr;
        }
        if (btnBackBmp) { DeleteObject(btnBackBmp); btnBackBmp = nullptr; }
        btnBackPixels = nullptr; btnBackW = 0; btnBackH = 0; btnBackAllocW = 0; btnBackAllocH = 0;
        comboScratchDib.release();
        textScratchDib.release();
        auraPixels.clear();
        auraPixels.shrink_to_fit();
        auraValid = false;
        releaseRtStaticCache();
        rtCurveBmp.reset();
        rtCurveValid = false;
        releaseHistChartCache();
    }

    void releasePopupBackbuffer() {
        if (popBackDc) {
            if (popBackOldBmp) SelectObject(popBackDc, popBackOldBmp);
            DeleteDC(popBackDc);
            popBackDc = nullptr;
            popBackOldBmp = nullptr;
        }
        if (popBackBmp) { DeleteObject(popBackBmp); popBackBmp = nullptr; }
        popBackPixels = nullptr; popBackW = 0; popBackH = 0; popBackAllocW = 0; popBackAllocH = 0;
    }

    bool ensureBackbuffer(HDC refDc, int w, int h) {
        return allocDib32(refDc, w, h, backDc, backBmp, backOldBmp, backPixels, backW, backH, backAllocW, backAllocH, 128);
    }

    bool ensurePopupBackbuffer(HDC refDc, int w, int h) {
        return allocDib32(refDc, w, h, popBackDc, popBackBmp, popBackOldBmp, popBackPixels, popBackW, popBackH, popBackAllocW, popBackAllocH, 32);
    }

    bool ensureBtnBackbuffer(HDC refDc, int w, int h) {
        return allocDib32(refDc, w, h, btnBackDc, btnBackBmp, btnBackOldBmp, btnBackPixels, btnBackW, btnBackH, btnBackAllocW, btnBackAllocH, 32);
    }

    void ensureAuraCache(bool isDark) {
        if (auraValid && auraDark == isDark && auraPixels.size() == size_t(kAuraTexSize) * size_t(kAuraTexSize)) return;
        constexpr int S = kAuraTexSize;
        auraPixels.assign(size_t(S) * size_t(S), 0u);
        auraDark = isDark;
        Gdiplus::Bitmap auraBmp(S, S, S * 4, PixelFormat32bppPARGB, reinterpret_cast<BYTE*>(auraPixels.data()));
        Gdiplus::Graphics ag(&auraBmp);
        ag.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
        auto softAura = [&](float cx, float cy, float rx, float ry, COLORREF col, BYTE centerAlpha) {
            Gdiplus::GraphicsPath ep;
            ep.AddEllipse(cx - rx, cy - ry, rx * 2.f, ry * 2.f);
            Gdiplus::PathGradientBrush pgb(&ep);
            pgb.SetCenterPoint(Gdiplus::PointF(cx, cy));
            pgb.SetCenterColor(gdipColor(col, centerAlpha));
            Gdiplus::Color edge(0, GetRValue(col), GetGValue(col), GetBValue(col));
            INT n = 1;
            pgb.SetSurroundColors(&edge, &n);
            ag.FillPath(&pgb, &ep);
        };
        if (isDark) {
            softAura(float(S) * 0.14f, float(S) * 0.10f, float(S) * 0.42f, float(S) * 0.40f, RGB(56, 189, 248), 24);
            softAura(float(S) * 0.86f, float(S) * 0.82f, float(S) * 0.44f, float(S) * 0.42f, RGB(129, 140, 248), 22);
        } else {
            softAura(float(S) * 0.14f, float(S) * 0.08f, float(S) * 0.45f, float(S) * 0.42f, RGB(56, 189, 248), 26);
            softAura(float(S) * 0.88f, float(S) * 0.86f, float(S) * 0.45f, float(S) * 0.44f, RGB(167, 139, 250), 22);
        }
        auraValid = true;
    }

    // Fast fixed-point bilinear expand from compact 256x256 aura texture into dirty rect (zero resize rebuild).
    void blitAuraRect(uint32_t* dst, int dstStride, int fullW, int fullH, const RECT& rc) const noexcept {
        if (!dst || !auraValid || auraPixels.size() != size_t(kAuraTexSize) * size_t(kAuraTexSize)) return;
        const int x0 = std::clamp(int(rc.left), 0, fullW);
        const int y0 = std::clamp(int(rc.top), 0, fullH);
        const int x1 = std::clamp(int(rc.right), 0, fullW);
        const int y1 = std::clamp(int(rc.bottom), 0, fullH);
        if (x0 >= x1 || y0 >= y1) return;

        constexpr int S = kAuraTexSize;
        constexpr uint32_t maxCoord = uint32_t((S - 1) << 16);
        const uint32_t stepX = (fullW > 1) ? uint32_t(((uint64_t(S - 1) << 16) + uint64_t(fullW / 2)) / uint64_t(fullW - 1)) : 0u;
        const uint32_t stepY = (fullH > 1) ? uint32_t(((uint64_t(S - 1) << 16) + uint64_t(fullH / 2)) / uint64_t(fullH - 1)) : 0u;
        const uint32_t* src = auraPixels.data();

        for (int y = y0; y < y1; ++y) {
            const uint32_t v = std::min(maxCoord, uint32_t(y) * stepY);
            const int sy0 = int(v >> 16);
            const int sy1 = std::min(S - 1, sy0 + 1);
            const uint32_t fy = (v >> 8) & 0xFFu;
            const uint32_t ify = 256u - fy;
            const uint32_t* row0 = src + size_t(sy0) * S;
            const uint32_t* row1 = src + size_t(sy1) * S;
            uint32_t* out = dst + size_t(y) * size_t(dstStride);

            uint32_t u = uint32_t(x0) * stepX;
            for (int x = x0; x < x1; ++x, u += stepX) {
                const uint32_t uc = (u <= maxCoord) ? u : maxCoord;
                const int sx0 = int(uc >> 16);
                const int sx1 = (sx0 + 1 < S) ? (sx0 + 1) : (S - 1);
                const uint32_t fx = (uc >> 8) & 0xFFu;
                const uint32_t ifx = 256u - fx;

                const uint32_t w00 = (ifx * ify) >> 8;
                const uint32_t w10 = (fx * ify) >> 8;
                const uint32_t w01 = (ifx * fy) >> 8;
                const uint32_t w11 = 256u - w00 - w10 - w01;

                const uint32_t p00 = row0[sx0];
                const uint32_t p10 = row0[sx1];
                const uint32_t p01 = row1[sx0];
                const uint32_t p11 = row1[sx1];

                const uint32_t rb =
                    (((p00 & 0x00FF00FFu) * w00 + (p10 & 0x00FF00FFu) * w10 +
                      (p01 & 0x00FF00FFu) * w01 + (p11 & 0x00FF00FFu) * w11 + 0x00800080u) >> 8) & 0x00FF00FFu;
                const uint32_t ag =
                    ((((p00 >> 8) & 0x00FF00FFu) * w00 + ((p10 >> 8) & 0x00FF00FFu) * w10 +
                      ((p01 >> 8) & 0x00FF00FFu) * w01 + ((p11 >> 8) & 0x00FF00FFu) * w11 + 0x00800080u) & 0xFF00FF00u);
                out[x] = rb | ag;
            }
        }
    }

    void destroyBrushes() {
        if (editBrush) { DeleteObject(editBrush); editBrush = nullptr; }
        if (canvasBrush) { DeleteObject(canvasBrush); canvasBrush = nullptr; }
    }

    static void applyWindowBackdrop(HWND wnd, bool dark, bool glass, COLORREF solidCap, COLORREF txtCol, COLORREF brdCol, bool isPopup) {
        if (!wnd) return;
        BOOL darkVal = dark ? TRUE : FALSE;
        DwmSetWindowAttribute(wnd, 20 /* DWMWA_USE_IMMERSIVE_DARK_MODE */, &darkVal, sizeof(darkVal));
        DWORD corner = 2 /* DWMWCP_ROUND */;
        DwmSetWindowAttribute(wnd, 33 /* DWMWA_WINDOW_CORNER_PREFERENCE */, &corner, sizeof(corner));
        if (glass) {
            MARGINS m{-1, -1, -1, -1};
            DwmExtendFrameIntoClientArea(wnd, &m);
            DWORD backdrop = 3 /* DWMSBT_TRANSIENTWINDOW (Windows 11 Acrylic) */;
            DwmSetWindowAttribute(wnd, 38 /* DWMWA_SYSTEMBACKDROP_TYPE */, &backdrop, sizeof(backdrop));
            if (!isPopup) {
                COLORREF capNone = 0xFFFFFFFEu /* DWMWA_COLOR_NONE */;
                DwmSetWindowAttribute(wnd, 35 /* DWMWA_CAPTION_COLOR */, &capNone, sizeof(capNone));
                DwmSetWindowAttribute(wnd, 36 /* DWMWA_TEXT_COLOR */, &txtCol, sizeof(txtCol));
                COLORREF gBrd = dark ? RGB(106, 126, 162) : RGB(214, 226, 244);
                DwmSetWindowAttribute(wnd, 34 /* DWMWA_BORDER_COLOR */, &gBrd, sizeof(gBrd));
            }
        } else {
            MARGINS m = isPopup ? MARGINS{0, 0, 0, 0} : MARGINS{0, 0, 1, 0};
            DwmExtendFrameIntoClientArea(wnd, &m);
            DWORD backdrop = 1 /* DWMSBT_NONE */;
            DwmSetWindowAttribute(wnd, 38 /* DWMWA_SYSTEMBACKDROP_TYPE */, &backdrop, sizeof(backdrop));
            if (!isPopup) {
                DwmSetWindowAttribute(wnd, 35 /* DWMWA_CAPTION_COLOR */, &solidCap, sizeof(solidCap));
                DwmSetWindowAttribute(wnd, 36 /* DWMWA_TEXT_COLOR */, &txtCol, sizeof(txtCol));
                DwmSetWindowAttribute(wnd, 34 /* DWMWA_BORDER_COLOR */, &brdCol, sizeof(brdCol));
            }
        }
    }

    void applyTheme(bool forceRedraw = true) {
        backValidGlass = false;
        auraValid = false;
        rtStaticValid = false;
        rtCurveValid = false;
        histChartValid = false;
        systemDark = isSystemDarkMode();
        theme = &fs_ui::resolveTheme(prefs.themeMode, systemDark);
        destroyBrushes();
        editBrush = CreateSolidBrush(theme->cardBg);
        canvasBrush = CreateSolidBrush(theme->canvasBg);

        applyAppDarkMode(theme->isDark);
        if (hwnd) {
            allowDarkModeForWindow(hwnd, theme->isDark);
            applyWindowBackdrop(hwnd, theme->isDark, prefs.glassMode, theme->cardBg, theme->inkPrimary, theme->borderCol, false);
            SetWindowPos(hwnd, nullptr, 0, 0, 0, 0,
                         SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_FRAMECHANGED);
        }
        if (popup) {
            allowDarkModeForWindow(popup, theme->isDark);
            applyWindowBackdrop(popup, theme->isDark, prefs.glassMode, theme->cardBg, theme->inkPrimary, theme->strongBorder, true);
        }

        // In glass mode (DwmExtendFrameIntoClientArea -1), native GDI child controls write alpha=0
        // which causes DWM premultiplied compositing to wash dark text to invisible white.
        // Mark every native child control (plus ListView headers) for BeginBufferedPaint alpha=255 fix.
        auto setGlassProp = [&](HWND c) {
            if (!c) return;
            SetPropW(c, L"FS.Glass", prefs.glassMode ? reinterpret_cast<HANDLE>(1) : nullptr);
            const LONG_PTR ex = GetWindowLongPtrW(c, GWL_EXSTYLE);
            if (ex & WS_EX_LAYERED) SetWindowLongPtrW(c, GWL_EXSTYLE, ex & ~WS_EX_LAYERED);
        };

        const wchar_t* ux = theme->isDark ? L"DarkMode_Explorer" : L"Explorer";
        const wchar_t* comboUx = theme->isDark ? L"DarkMode_CFD" : L"Explorer";
        HWND combos[]{retentionCombo, themeCombo};
        for (HWND c : combos) {
            if (!c) continue;
            allowDarkModeForWindow(c, theme->isDark);
            applyUxTheme(c, comboUx);
            setGlassProp(c);
            COMBOBOXINFO cbi{};
            cbi.cbSize = sizeof(cbi);
            if (GetComboBoxInfo(c, &cbi) && cbi.hwndList) {
                allowDarkModeForWindow(cbi.hwndList, theme->isDark);
                applyUxTheme(cbi.hwndList, ux);
            }
        }
        HWND themed[]{
            periodList, appList
        };
        for (HWND c : themed) {
            allowDarkModeForWindow(c, theme->isDark);
            applyUxTheme(c, ux);
            setGlassProp(c);
            if (c == periodList || c == appList) {
                if (HWND hdr = ListView_GetHeader(c)) setGlassProp(hdr);
            }
        }
        HWND edits[]{searchBox, updateUrlBox, clashEndpointBox, clashSecretBox};
        for (HWND c : edits) {
            if (!c) continue;
            allowDarkModeForWindow(c, theme->isDark);
            applyUxTheme(c, L"");
            setGlassProp(c);
        }
        if (updateNotesView.hwnd()) {
            allowDarkModeForWindow(updateNotesView.hwnd(), theme->isDark);
            const LONG_PTR ex = GetWindowLongPtrW(updateNotesView.hwnd(), GWL_EXSTYLE);
            if (ex & WS_EX_LAYERED) SetWindowLongPtrW(updateNotesView.hwnd(), GWL_EXSTYLE, ex & ~WS_EX_LAYERED);
        }
        updateNotesView.setTheme(theme);
        if (periodList) {
            ListView_SetBkColor(periodList, theme->cardBg);
            ListView_SetTextBkColor(periodList, theme->cardBg);
            ListView_SetTextColor(periodList, theme->inkPrimary);
        }
        if (appList) {
            ListView_SetBkColor(appList, theme->cardBg);
            ListView_SetTextBkColor(appList, theme->cardBg);
            ListView_SetTextColor(appList, theme->inkPrimary);
        }
        if (forceRedraw) {
            if (hwnd) RedrawWindow(hwnd, nullptr, nullptr, RDW_INVALIDATE | RDW_ALLCHILDREN | RDW_ERASE);
            if (popup && IsWindowVisible(popup)) InvalidateRect(popup, nullptr, FALSE);
        }
    }

    void setTooltipText(const std::wstring& text, const RECT* logicalAnchor = nullptr) {
        if (!tooltip || !hwnd) return;
        const bool changed = text != lastTooltipText;
        if (!changed && !logicalAnchor) return;
        TOOLINFOW ti{};
        ti.cbSize = sizeof(ti);
        ti.hwnd = hwnd;
        ti.uId = reinterpret_cast<UINT_PTR>(hwnd);
        ti.uFlags = TTF_IDISHWND | TTF_TRACK | TTF_ABSOLUTE;
        if (text.empty()) {
            SendMessageW(tooltip, TTM_TRACKACTIVATE, FALSE, reinterpret_cast<LPARAM>(&ti));
            lastTooltipText.clear();
            ti.lpszText = const_cast<wchar_t*>(L"");
            SendMessageW(tooltip, TTM_UPDATETIPTEXTW, 0, reinterpret_cast<LPARAM>(&ti));
            return;
        }

        RECT anchor{};
        if (logicalAnchor) {
            anchor = {px(logicalAnchor->left), px(logicalAnchor->top), px(logicalAnchor->right), px(logicalAnchor->bottom)};
            MapWindowPoints(hwnd, nullptr, reinterpret_cast<POINT*>(&anchor), 2);
        } else {
            POINT cursor{};
            if (!GetCursorPos(&cursor)) return;
            anchor = {cursor.x, cursor.y, cursor.x, cursor.y};
        }
        MONITORINFO monitor{sizeof(monitor), {}, {}, 0};
        if (!GetMonitorInfoW(MonitorFromRect(&anchor, MONITOR_DEFAULTTONEAREST), &monitor)) return;
        if (changed) {
            lastTooltipText = text;
            ti.lpszText = const_cast<wchar_t*>(lastTooltipText.c_str());
            SendMessageW(tooltip, TTM_UPDATETIPTEXTW, 0, reinterpret_cast<LPARAM>(&ti));
        }
        if (changed || !IsWindowVisible(tooltip)) {
            SendMessageW(tooltip, TTM_TRACKACTIVATE, TRUE, reinterpret_cast<LPARAM>(&ti));
        }
        // Measure the displayed, wrapped text including the native theme's margins.
        RECT bubble{};
        if (!GetWindowRect(tooltip, &bubble)) return;
        const LONG width = bubble.right - bubble.left, height = bubble.bottom - bubble.top;
        const RECT& work = monitor.rcWork;
        const LONG above = anchor.top - px(6) - height;
        const LONG below = anchor.bottom + px(logicalAnchor ? 6 : 18);
        const LONG preferredY = logicalAnchor ? (above >= work.top ? above : below)
                                               : (below + height <= work.bottom ? below : above);
        const LONG x = std::clamp(logicalAnchor ? anchor.right - width : anchor.left + px(12),
                                  work.left, std::max(work.left, work.right - width));
        const LONG y = std::clamp(preferredY, work.top, std::max(work.top, work.bottom - height));
        if (bubble.left != x || bubble.top != y) {
            SendMessageW(tooltip, TTM_TRACKPOSITION, 0, MAKELPARAM(x, y));
        }
    }

    bool hasUpdateAvailable() const {
        return updateResult.status == UpdateStatus::UpdateAvailable &&
               !updateResult.latestVersion.empty() &&
               !isSameVersion(updateResult.latestVersion, prefs.skippedVersion);
    }

    bool canInAppUpdate() const {
        return hasUpdateAvailable() &&
               updateResult.directExecutable &&
               updateResult.isHttpsDownload &&
               isSafeHttpUrl(updateResult.downloadUrl);
    }

    bool isBannerVisible() const {
        if (updateFlowState == UpdateFlowState::Downloading || updateFlowState == UpdateFlowState::Applying) return true;
        return hasUpdateAvailable() && !bannerDismissed;
    }

    int headerHeight() const noexcept { return 54; }
    int bannerHeight() const noexcept { return isBannerVisible() ? 38 : 0; }
    int footerHeight() const noexcept { return 32; }
    int contentTop() const noexcept { return headerHeight() + bannerHeight() + 10; }

    struct SettingsLayout {
        RECT leftCard1{}, leftCard2{}, rightCard{};
        int toggleRowH{26};
        int toggleY[8]{};
        int comboRowY{};
        int epRowY{}, secRowY{}, clashInputH{26}, clashBtnY{};
        int updAutoY{}, updUrlY{}, updActY{}, updProgY{}, updNotesTop{};
    };

    SettingsLayout computeSettingsLayout(int W, int H) const {
        SettingsLayout L{};
        const int pad = 16;
        const int top = contentTop();
        const int bot = std::max(top + 320, H - footerHeight() - 10);
        const int availH = bot - top;
        const bool compact = (availH < 360);
        const int gap = 12;
        const int colW = (W - pad * 2 - gap) / 2;
        const int rightX = pad + colW + gap;
        const int rightW = W - pad - rightX;

        const int c2Min = compact ? 114 : 124;
        const int c2H = std::clamp(availH * 32 / 100, c2Min, 152);
        const int c1H = availH - c2H - 10;
        L.leftCard1 = {pad, top, pad + colW, top + c1H};
        L.leftCard2 = {pad, top + c1H + 10, pad + colW, bot};
        L.rightCard = {rightX, top, rightX + rightW, bot};

        const int innerTop = L.leftCard1.top + 30;
        const int comboBlock = compact ? 30 : 34;
        const int toggleGap = compact ? 5 : 6;
        const int toggleAvail = std::max(compact ? 152 : 168, int(L.leftCard1.bottom) - toggleGap - comboBlock - innerTop);
        L.toggleRowH = std::clamp(toggleAvail / 8, compact ? 19 : 21, 32);
        for (int i = 0; i < 8; ++i) L.toggleY[i] = innerTop + i * L.toggleRowH;
        L.comboRowY = L.leftCard1.bottom - comboBlock - 4;

        if (c2H < 128) {
            L.epRowY = L.leftCard2.top + 28;
            L.secRowY = L.epRowY + 26;
            L.clashInputH = 24;
            L.clashBtnY = L.leftCard2.bottom - 31;
        } else {
            L.epRowY = L.leftCard2.top + 32;
            L.secRowY = L.epRowY + 30;
            L.clashInputH = 26;
            L.clashBtnY = L.leftCard2.bottom - 34;
        }

        L.updAutoY = L.rightCard.top + 66;
        L.updUrlY = L.updAutoY + 34;
        L.updActY = L.updUrlY + 36;
        L.updProgY = L.updActY + 34;
        const bool showProg = (updateFlowState == UpdateFlowState::Downloading || updateFlowState == UpdateFlowState::Applying);
        L.updNotesTop = showProg ? (L.updProgY + 26) : (L.updActY + 38);
        return L;
    }

    void moveLogical(HWND c, int x, int y, int w, int h, HDWP* hdwp = nullptr) const {
        if (!c) return;
        const int dx = px(x);
        const int dy = px(y);
        const int dw = std::max(0, px(w));
        const int dh = std::max(0, px(h));
        RECT cur{};
        if (GetWindowRect(c, &cur)) {
            MapWindowPoints(nullptr, hwnd, reinterpret_cast<POINT*>(&cur), 2);
            if (cur.left == dx && cur.top == dy && (cur.right - cur.left) == dw && (cur.bottom - cur.top) == dh) {
                return;
            }
        }
        if (hdwp && *hdwp) {
            HDWP next = DeferWindowPos(*hdwp, c, nullptr, dx, dy, dw, dh,
                                       SWP_NOZORDER | SWP_NOACTIVATE | SWP_NOREDRAW);
            if (next) {
                *hdwp = next;
                return;
            }
            *hdwp = nullptr;
        }
        SetWindowPos(c, nullptr, dx, dy, dw, dh, SWP_NOZORDER | SWP_NOACTIVATE);
    }

    int headerNavX(int W) const noexcept {
        const int leftMin = isAdmin ? 270 : 212;
        const int rightLimit = glassQuickRect(W).left - 8 - 236;
        const int centered = (W - 236) / 2;
        if (rightLimit < leftMin) return leftMin;
        return std::clamp(centered, leftMin, rightLimit);
    }

    void layout() {
        if (!hwnd) return;
        RECT rc{};
        GetClientRect(hwnd, &rc);
        const int W = std::max(600, logical(rc.right - rc.left));
        const int H = std::max(440, logical(rc.bottom - rc.top));

        HDWP hdwp = BeginDeferWindowPos(32);
        auto place = [&](HWND c, int x, int y, int w, int h) { moveLogical(c, x, y, w, h, &hdwp); };

        // Header: Brand left, 3 tab pills painted directly on Surface (segmented capsule),
        // glass toggle + optional update pill left of hairline divider, integrated window controls right
        const RECT gRc = glassQuickRect(W);
        const RECT uRc = updatePillRect(W);
        place(glassQuickBtn, gRc.left, gRc.top, gRc.right - gRc.left, gRc.bottom - gRc.top);
        place(updatePillBtn, uRc.left, uRc.top, uRc.right - uRc.left, uRc.bottom - uRc.top);

        // Update banner
        if (isBannerVisible()) {
            const int by = headerHeight() + 5;
            place(bannerCloseBtn, W - 40, by + 2, 24, 24);
            if (updateFlowState == UpdateFlowState::Downloading || updateFlowState == UpdateFlowState::Applying) {
                place(bannerCancelBtn, W - 122, by + 1, 74, 26);
                place(bannerDownloadBtn, 0, 0, 0, 0);
                place(bannerViewBtn, 0, 0, 0, 0);
            } else {
                place(bannerDownloadBtn, W - 142, by + 1, 94, 26);
                place(bannerViewBtn, W - 214, by + 1, 66, 26);
                place(bannerCancelBtn, 0, 0, 0, 0);
            }
        }

        const int pad = 16;
        const int top = contentTop();
        const int bot = H - footerHeight() - 10;

        if (tab == 0) {
            // Realtime toolbar (Clash/Windows segmented capsule painted directly on Surface)
            const int tbY = top;
            place(clearBtn, W - pad - 66, tbY + 2, 66, 28);
            place(pauseBtn, W - pad - 140, tbY + 2, 68, 28);
            const int searchX = pad + 208;
            const int searchW = monitorSearchWidth(W);
            place(searchBox, searchX + 26, tbY + 6, searchW - 36, 20);
        } else if (tab == 1) {
            // History toolbar row 1 + row 2
            const int r1Y = top;
            place(exportBtn, W - pad - 54, r1Y + 1, 54, 28);
            const RECT search = historySearchRect(W);
            place(searchBox, search.left + 26, r1Y + 5, search.right - search.left - 36, 20);

            // Row 2: Granularity + View segmented capsules painted directly on Surface + Back pill
            const int r2Y = top + 36;
            place(backBtn, pad + 302, r2Y + 2, 94, 26);

            // Content below KPI strip (KPI y = top + 72 .. top + 134, content starts at top + 144)
            const int bodyTop = top + 144;
            const int bodyH = std::max(140, bot - bodyTop);
            if (historyView == 0) {
                const int leftW = std::clamp((W - pad * 2 - 12) * 38 / 100, 220, 340);
                const int rightX = pad + leftW + 12;
                const int rightW = W - pad - rightX;
                place(periodList, pad + 1, bodyTop + 32, leftW - 2, bodyH - 33);
                place(appList, rightX + 1, bodyTop + 32, rightW - 2, bodyH - 33);
            }
        } else if (tab == 2) {
            const auto S = computeSettingsLayout(W, H);
            const int lx = S.leftCard1.left + 14;
            const int lw = (S.leftCard1.right - S.leftCard1.left) - 28;
            const int togX = S.leftCard1.right - 14 - 42;
            HWND togs[]{autostartBtn, silentBtn, adminBtn, closeBtn, loopbackBtn, diagLogBtn, glassModeBtn, highPerfCacheBtn};
            for (int i = 0; i < 8; ++i) {
                place(togs[i], togX, S.toggleY[i] + (S.toggleRowH - 22) / 2, 42, 22);
            }
            const int halfW = (lw - 10) / 2;
            place(themeCombo, lx + 64, S.comboRowY + 4, std::max(72, halfW - 64), 140);
            place(retentionCombo, lx + halfW + 10 + 64, S.comboRowY + 4, std::max(72, halfW - 64), 160);

            const int editPadY = (S.clashInputH - 18) / 2;
            place(clashEndpointBox, lx + 62 + 8, S.epRowY + editPadY, std::max(40, lw - 62 - 16), 18);
            place(clashSecretBox, lx + 62 + 8, S.secRowY + editPadY, std::max(40, lw - 62 - 16), 18);
            place(saveClashBtn, lx, S.clashBtnY, 78, 26);
            place(resetClashBtn, lx + 86, S.clashBtnY, 78, 26);

            const int rx = S.rightCard.left + 14;
            const int rw = (S.rightCard.right - S.rightCard.left) - 28;
            place(autoCheckBtn, S.rightCard.right - 14 - 42, S.updAutoY + 2, 42, 22);
            place(resetUrlBtn, rx + rw - 52, S.updUrlY, 52, 26);
            place(saveUrlBtn, rx + rw - 109, S.updUrlY, 52, 26);
            const int urlWellW = std::max(80, rw - 165);
            place(updateUrlBox, rx + 50 + 8, S.updUrlY + 4, std::max(64, urlWellW - 16), 18);

            const bool busy = (updateFlowState == UpdateFlowState::Downloading || updateFlowState == UpdateFlowState::Applying);
            place(checkUpdateBtn, rx, S.updActY, 72, 26);
            if (busy) {
                place(cancelDownloadBtn, rx + 77, S.updActY, 76, 26);
                place(downloadUpdateBtn, 0, 0, 0, 0);
                place(browserDownloadBtn, 0, 0, 0, 0);
                place(skipUpdateBtn, 0, 0, 0, 0);
            } else {
                int ax = rx + 77;
                if (hasUpdateAvailable()) {
                    const int primaryW = 82;
                    place(downloadUpdateBtn, ax, S.updActY, primaryW, 26);
                    ax += primaryW + 5;
                    if (canInAppUpdate()) {
                        place(browserDownloadBtn, ax, S.updActY, 72, 26);
                        ax += 77;
                    } else {
                        place(browserDownloadBtn, 0, 0, 0, 0);
                    }
                    place(skipUpdateBtn, ax, S.updActY, 58, 26);
                } else {
                    place(downloadUpdateBtn, 0, 0, 0, 0);
                    place(browserDownloadBtn, 0, 0, 0, 0);
                    place(skipUpdateBtn, 0, 0, 0, 0);
                }
                place(cancelDownloadBtn, 0, 0, 0, 0);
            }
            const int notesH = std::max(54, int(S.rightCard.bottom) - 12 - (S.updNotesTop + 20));
            place(updateNotesView.hwnd(), rx, S.updNotesTop + 20, rw, notesH);
        }
        if (hdwp) EndDeferWindowPos(hdwp);
        if (tab == 1 && historyView == 0) sizeHistoryColumns();
        ensureSegAnimsInit();
        updateVisibility();
    }

    void updateVisibility() {
        auto show = [](HWND c, bool v) { if (c) ShowWindow(c, v ? SW_SHOW : SW_HIDE); };
        const bool isRt = (tab == 0), isHi = (tab == 1), isSt = (tab == 2);
        const bool ban = isBannerVisible();
        const bool busy = (updateFlowState == UpdateFlowState::Downloading || updateFlowState == UpdateFlowState::Applying);

        // Keep segmented group child HWNDs permanently hidden so gliding pills paint seamlessly on Surface.
        show(realtimeBtn, false);
        show(historyBtn, false);
        show(settingsBtn, false);
        show(glassQuickBtn, true);
        show(updatePillBtn, hasUpdateAvailable() || busy);
        show(bannerCloseBtn, ban && !busy);
        show(bannerCancelBtn, ban && busy);
        show(bannerDownloadBtn, ban && !busy && hasUpdateAvailable());
        show(bannerViewBtn, ban && !busy && hasUpdateAvailable());

        show(searchBox, isRt || isHi);
        show(clashBtn, false); show(windowsBtn, false); show(pauseBtn, isRt); show(clearBtn, isRt);

        if (!isHi || historySpan != 3) closeHistoryCalendar();
        show(granDayBtn, false); show(granHourBtn, false);
        show(viewListBtn, false); show(viewLineBtn, false); show(viewBarBtn, false);
        show(exportBtn, isHi);
        show(backBtn, isHi && historyView == 0 && drillDay != 0);
        show(periodList, isHi && historyView == 0 && !pageLoading && !pageFailed);
        show(appList, isHi && historyView == 0 && !pageLoading && !pageFailed);

        show(autostartBtn, isSt); show(silentBtn, isSt); show(adminBtn, isSt);
        show(closeBtn, isSt); show(loopbackBtn, isSt); show(diagLogBtn, isSt); show(glassModeBtn, isSt); show(highPerfCacheBtn, isSt);
        show(themeCombo, isSt); show(retentionCombo, isSt);
        show(clashEndpointBox, isSt); show(clashSecretBox, isSt);
        show(saveClashBtn, isSt); show(resetClashBtn, isSt);
        show(autoCheckBtn, isSt); show(updateUrlBox, isSt);
        show(saveUrlBtn, isSt); show(resetUrlBtn, isSt);
        show(checkUpdateBtn, isSt);
        show(downloadUpdateBtn, isSt && !busy && hasUpdateAvailable());
        show(browserDownloadBtn, isSt && !busy && canInAppUpdate());
        show(skipUpdateBtn, isSt && !busy && hasUpdateAvailable());
        show(cancelDownloadBtn, isSt && busy);
        show(updateNotesView.hwnd(), isSt);
    }

    void trimIdleMemory() {
        releaseHistoryReader();
        snapAllSegAnims(true);
        stopRankAnimTimer();
        stopRtScrollAnim();
        rtIconCache.clear();
        releaseBackbuffer();
        releasePopupBackbuffer();
        textCache.resetAll();
        updateNotesView.releaseBuffers();
        {
            std::lock_guard<std::mutex> lock(pendingLock);
            if (dbDirtySinceShrink) {
                persistShrinkRequested = true;
                persistCv.notify_one();
            }
        }
        SetProcessWorkingSetSize(GetCurrentProcess(), SIZE_T(-1), SIZE_T(-1));
    }

    CollectorOptions currentCollectorOptions() const {
        CollectorOptions opts{};
        opts.clash.endpoint = prefs.clashEndpoint;
        opts.clash.secret = prefs.clashSecret;
        opts.excludeLoopback = prefs.etwExcludeLoopback;
        return opts;
    }

    void syncCollectorOptions() {
        {
            std::lock_guard<std::mutex> lock(optionsLock);
            desiredOptions = currentCollectorOptions();
            ++optionsVersion;
        }
        collectWakeCv.notify_all();
    }

    static void mergeTallyBounded(Tally& dst, const Tally& src) {
        for (const auto& [app, bytes] : src) {
            if (bytes.total() == 0) continue;
            auto it = dst.find(app);
            if (it != dst.end()) {
                it->second += bytes;
            } else if (dst.size() < kMaxPendingAppsPerBucket) {
                dst.emplace(app, bytes);
            } else {
                dst[unknown] += bytes;
            }
        }
    }

    static void mergePendingBounded(Batches& dst, const Batches& src) {
        for (const auto& [bucket, tally] : src) {
            mergeTallyBounded(dst[bucket], tally);
        }
        while (dst.size() > kMaxPendingBuckets) {
            dst.erase(dst.begin());
        }
    }

    void queueUsage(Bucket bucket, const Tick& tick, std::optional<DownloadMinute> minute, int minuteOfDay = -1) {
        if (tick.bytes.empty() && !minute && !tick.external.total()) return;
        std::lock_guard lock(pendingLock);
        if (!tick.bytes.empty()) {
            mergeTallyBounded(pending[bucket], tick.bytes);
            mergeTallyBounded(unshownUsage[bucket], tick.bytes);
            if (minuteOfDay >= 0) {
                const MinuteBucket key{bucket.day, minuteOfDay, bucket.mode};
                mergeTallyBounded(pendingRecent[key], tick.bytes);
                if (collectingSuffix) mergeTallyBounded(snapshotSuffix[key], tick.bytes);
                while (pendingRecent.size() > 5760) pendingRecent.erase(pendingRecent.begin());
            }
            while (pending.size() > kMaxPendingBuckets) pending.erase(pending.begin());
        }
        if (bucket.mode == 0 && (!tick.bytes.empty() || tick.external.total())) {
            // Also record a measured zero, distinct from pre-upgrade missing proxy history.
            pendingProxy[bucket.day] += tick.external;
            unshownProxy[bucket.day] += tick.external;
            if (collectingSuffix) snapshotProxySuffix[bucket.day] += tick.external;
        }
        if (minute) pendingMinutes.push_back(std::move(*minute));
    }

    RangeKey monitorWindow(int day) const {
        RangeKey key{int(globalMode), day, 0, day, prefs.retention};
        if (monitorRange == 1) {
            FILETIME now{};
            GetSystemTimeAsFileTime(&now);
            ULARGE_INTEGER start{};
            start.LowPart = now.dwLowDateTime; start.HighPart = now.dwHighDateTime;
            start.QuadPart -= 24ULL * 60 * 60 * 10000000;
            FILETIME ft{start.LowPart, start.HighPart};
            SYSTEMTIME utc{}, local{};
            FileTimeToSystemTime(&ft, &utc);
            SystemTimeToTzSpecificLocalTime(nullptr, &utc, &local);
            key.first = dayKey(local);
            key.minute = local.wHour * 60 + local.wMinute;
        } else if (monitorRange == 2) key.first = localDay(-6);
        else if (monitorRange == 3) key.first = localDay(-29);
        else if (monitorRange == 4) key.first = 0;
        if (monitorRange && prefs.retention > 0) {
            const int oldest = localDay(1 - prefs.retention);
            if (key.first < oldest) { key.first = oldest; key.minute = 0; }
        }
        return key;
    }

    static bool includesMinute(const RangeKey& key, int mode, int day, int minute) {
        return mode == key.mode && day <= key.last && (day > key.first || (day == key.first && minute >= key.minute));
    }

    static UsageSnapshot readUsageSnapshot(History& store, const UsageRequest& req, const Batches& batch,
                                    const MinuteBatches& recent, const ProxyByDay& proxy) {
        UsageSnapshot base;
        if (store.ready()) {
            for (int m = 0; m < 2; ++m)
                for (const auto& row : store.totals(m,req.day,req.day)) base.addToday(m,row.app,row.bytes);
            base.proxy = store.dailyProxy(req.day);
            if (req.range) {
                const auto& k = *req.range;
                for (const auto& row : store.sinceMinute(k.mode,k.first,k.minute,k.last)) base.addRange(row.app,row.bytes);
            }
        }
        if (auto i = proxy.find(req.day); i != proxy.end()) base.proxy.bytes += i->second;
        for (const auto& [b, apps] : batch) {
            for (const auto& [app, bytes] : apps) {
                if (b.day == req.day) base.addToday(b.mode,app,bytes);
                if (req.range && includesMinute(*req.range,b.mode,b.day,b.hour*60)) base.addRange(app,bytes);
            }
        }
        if (req.range && req.range->minute % 60) {
            const auto& k = *req.range;
            for (const auto& [b, apps] : recent) {
                if (b.day == k.first && b.mode == k.mode && b.minute / 60 == k.minute / 60 && b.minute >= k.minute)
                    for (const auto& [app,bytes] : apps) base.addRange(app,bytes);
            }
        }
        return base;
    }

    bool refreshDailyUsage(int day) {
        const std::optional<RangeKey> range = monitorRange ? std::optional{monitorWindow(day)} : std::nullopt;
        const bool newDay = displayedDay != day;
        const bool reload = loadedRange != range;
        std::lock_guard lock(pendingLock);
        if (newDay || reload) {
            if (newDay) {
                displayedDay = day; todayProxy = {};
                for (int m = 0; m < 2; ++m) { todayApps[m].clear(); todayTotals[m] = {}; livePerApp[m].clear(); liveBytes[m] = {}; }
            }
            loadedRange = range; rangeApps.clear(); rangeTotal = {};
            collectingSuffix = false; snapshotSuffix.clear(); snapshotProxySuffix.clear(); usageReply.reset();
            usageRequest = UsageRequest{++usageGeneration, day, range};
            persistCv.notify_one();
        }
        const bool ready = usageReply.has_value();
        if (ready) {
            auto& base = *usageReply;
            for (const auto& [b, apps] : snapshotSuffix) for (const auto& [app, bytes] : apps) {
                if (b.day == day) base.addToday(b.mode, app, bytes);
                if (range && includesMinute(*range,b.mode,b.day,b.minute)) base.addRange(app,bytes);
            }
            if (auto it = snapshotProxySuffix.find(day); it != snapshotProxySuffix.end()) base.proxy.bytes += it->second;
            for (int m=0; m<2; ++m) { todayApps[m] = std::move(base.today[m]); todayTotals[m] = base.totals[m]; }
            todayProxy = base.proxy; rangeApps = std::move(base.range); rangeTotal = base.rangeTotal;
            usageReply.reset(); collectingSuffix = false; snapshotSuffix.clear(); snapshotProxySuffix.clear();
        } else {
            for (const auto& [b, apps] : unshownUsage) for (const auto& [app, bytes] : apps) {
                if (b.day == day) { todayApps[b.mode][app] += bytes; todayTotals[b.mode] += bytes; }
                if (range && includesMinute(*range,b.mode,b.day,b.hour*60)) { rangeApps[app] += bytes; rangeTotal += bytes; }
            }
            if (auto it = unshownProxy.find(day); it != unshownProxy.end()) todayProxy.bytes += it->second;
        }
        const bool changed = newDay || reload || ready || !unshownUsage.empty() || !unshownProxy.empty();
        unshownUsage.clear(); unshownProxy.clear();
        return changed;
    }

    void checkLocalDay() {
        const int day = localDay();
        if (displayedDay == day && (!monitorRange || loadedRange == monitorWindow(day))) return;
        if (!refreshDailyUsage(day)) return;
        rebuildRealtimeRows();
        updateTrayTooltip();
        if (hwnd && IsWindowVisible(hwnd)) InvalidateRect(hwnd, nullptr, FALSE);
        if (popup && IsWindowVisible(popup)) InvalidateRect(popup, nullptr, FALSE);
    }

    void requestPersistFlush(bool pruneAlso = false) {
        {
            std::lock_guard<std::mutex> lock(pendingLock);
            persistFlushRequested = true;
            if (pruneAlso) persistPruneRequested = true;
            persistRetention = prefs.retention;
            persistDiagLog = prefs.enableDiagLog;
        }
        persistCv.notify_one();
    }

    void collectLoop() {
        MinuteCoverage coverage[2];
        std::unique_ptr<Collector> reader[2];
        ULONGLONG retryAt[2]{};
        ULONGLONG lastPoll[2]{};
        uint64_t appliedVer = 0;
        CollectorOptions activeOpts{};
        bool wasPaused = false;

        while (!stopping.load(std::memory_order_acquire)) {
            if (pauseFlag.load(std::memory_order_acquire)) {
                if (!wasPaused) {
                    wasPaused = true;
                    coverage[0] = {}; coverage[1] = {};
                    for (int m = 0; m < 2; ++m) {
                        if (reader[m]) reader[m]->reset();
                        lastPoll[m] = 0;
                        retryAt[m] = 0;
                    }
                }
                std::unique_lock<std::mutex> lk(collectWakeLock);
                collectWakeCv.wait_for(lk, std::chrono::milliseconds(interval), [&]() {
                    return stopping.load(std::memory_order_acquire) || !pauseFlag.load(std::memory_order_acquire);
                });
                continue;
            }
            if (wasPaused) {
                wasPaused = false;
                for (int m = 0; m < 2; ++m) {
                    if (reader[m]) reader[m]->reset();
                    lastPoll[m] = 0;
                    retryAt[m] = 0;
                }
            }

            {
                std::lock_guard<std::mutex> lock(optionsLock);
                if (appliedVer != optionsVersion) {
                    activeOpts = desiredOptions;
                    appliedVer = optionsVersion;
                    for (int m = 0; m < 2; ++m) {
                        if (reader[m]) reader[m]->updateOptions(activeOpts);
                        coverage[m] = {};
                        retryAt[m] = 0;
                    }
                }
            }

            bool postedAny = false;
            for (int m = 0; m < 2; ++m) {
                if (stopping.load(std::memory_order_acquire) || pauseFlag.load(std::memory_order_acquire)) break;
                const ULONGLONG now = GetTickCount64();
                if (retryAt[m] && now < retryAt[m]) continue;

                if (!reader[m]) {
                    reader[m] = std::make_unique<Collector>(m == 1, activeOpts);
                }

                unsigned gen = 0;
                {
                    std::lock_guard<std::mutex> lock(frameLock);
                    gen = clearSeq[m];
                }

                Tick tick = reader[m]->poll();
                const ULONGLONG afterPoll = GetTickCount64();
                const double elapsed = lastPoll[m]
                    ? std::clamp(double(afterPoll - lastPoll[m]) / 1000.0, 0.25, 10.0)
                    : (double(interval) / 1000.0);
                lastPoll[m] = afterPoll;
                retryAt[m] = tick.live ? 0ULL : (afterPoll + 3000ULL);

                if (pauseFlag.load(std::memory_order_acquire)) break;

                SYSTEMTIME utc{}, local{};
                FILETIME ft{};
                GetSystemTime(&utc);
                SystemTimeToTzSpecificLocalTime(nullptr, &utc, &local);
                SystemTimeToFileTime(&utc, &ft);
                const int day = dayKey(local);
                auto minute = coverage[m].observe(day, local.wHour*60 + local.wMinute, m,
                    SelfUsageSampler::fileTimeToU64(ft) / 10000, afterPoll, tick.live, tick.bytes, tick.coverageComplete);
                queueUsage({day, local.wHour, m}, tick, std::move(minute), local.wHour*60 + local.wMinute);

                {
                    std::lock_guard<std::mutex> lock(frameLock);
                    if (inbox[m].size() >= 64) inbox[m].erase(inbox[m].begin());
                    inbox[m].push_back(Frame{std::move(tick), elapsed, gen, local, afterPoll});
                    postedAny = true;
                }
            }

            if (postedAny && hwnd && !uiUpdatePosted.exchange(true)) {
                PostMessageW(hwnd, updated, 0, 0);
            }

            std::unique_lock<std::mutex> lk(collectWakeLock);
            collectWakeCv.wait_for(lk, std::chrono::milliseconds(interval), [&]() {
                if (stopping.load(std::memory_order_acquire) || pauseFlag.load(std::memory_order_acquire)) return true;
                std::lock_guard<std::mutex> ol(optionsLock);
                return appliedVer != optionsVersion;
            });
        }
    }

    void persistLoop() {
        History store(directory + L"\\history.db");
        {
            std::lock_guard lock(pageMutex);
            writerReady = store.ready();
        }
        pageWake.notify_one();
        int lastMaintDay = 0;
        bool loggedNotReady = false;
        bool prevDiskError = false;

        auto notifyUi = [&]() {
            if (hwnd && !persistNotifyPosted.exchange(true)) {
                PostMessageW(hwnd, persistDoneEvent, 0, 0);
            }
        };

        for (;;) {
            Batches batch;
            MinuteBatches recent;
            ProxyByDay proxy;
            std::vector<DownloadMinute> minutes;
            std::optional<UsageRequest> loadUsage;
            bool doPrune = false;
            bool doShrink = false;
            int retention = 90;
            bool diagEnabled = false;
            bool isStopping = false;

            {
                std::unique_lock<std::mutex> lk(pendingLock);
                persistCv.wait_for(lk, std::chrono::seconds(5), [&]() {
                    return stoppingPersist.load(std::memory_order_acquire) ||
                           persistFlushRequested || persistPruneRequested || persistShrinkRequested || usageRequest.has_value();
                });
                if (usageRequest) {
                    loadUsage.swap(usageRequest);
                    collectingSuffix = true; snapshotSuffix.clear(); snapshotProxySuffix.clear();
                }
                isStopping = stoppingPersist.load(std::memory_order_acquire);
                doPrune = persistPruneRequested;
                doShrink = persistShrinkRequested && dbDirtySinceShrink;
                persistFlushRequested = false;
                persistPruneRequested = false;
                persistShrinkRequested = false;
                retention = persistRetention;
                diagEnabled = persistDiagLog;
                if (!pending.empty()) batch.swap(pending);
                minutes.swap(pendingMinutes);
                recent.swap(pendingRecent);
                proxy.swap(pendingProxy);
            }

            if (loadUsage && !isStopping) {
                auto snapshot = readUsageSnapshot(store, *loadUsage, batch, recent, proxy);
                std::lock_guard lock(pendingLock);
                if (loadUsage->id == usageGeneration) {
                    usageReply = std::move(snapshot);
                    if (hwnd) PostMessageW(hwnd, usageReadyEvent, 0, 0);
                }
            }

            auto retryMinutes = [&]() { // pendingLock held by caller
                for (const auto& [b, apps] : recent) mergeTallyBounded(pendingRecent[b], apps);
                while (pendingRecent.size() > 5760) pendingRecent.erase(pendingRecent.begin());
                for (const auto& [day, bytes] : proxy) pendingProxy[day] += bytes;
                minutes.insert(minutes.end(), std::make_move_iterator(pendingMinutes.begin()), std::make_move_iterator(pendingMinutes.end()));
                if (minutes.size() > 5760) minutes.erase(minutes.begin(), minutes.end() - 5760);
                pendingMinutes = std::move(minutes);
            };

            bool curDiskError = false;
            if (store.ready()) {
                loggedNotReady = false;
                if (!batch.empty() || !minutes.empty() || !proxy.empty()) {
                    if (store.write(batch, minutes, proxy, recent)) {
                        historyRevision.fetch_add(1, std::memory_order_release);
                        std::lock_guard<std::mutex> lk(pendingLock);
                        dbDirtySinceShrink = true;
                        diskError = false;
                        diskErrorDetail.clear();
                    } else {
                        const auto err = store.lastError();
                        appendDiagLog(directory, diagEnabled, L"[history] write failed: " + err);
                        std::lock_guard<std::mutex> lk(pendingLock);
                        diskError = true;
                        diskErrorDetail = err;
                        curDiskError = true;
                        mergePendingBounded(pending, batch);
                        retryMinutes();
                    }
                }
                const int today = localDay();
                if ((today != lastMaintDay || doPrune) && retention > 0) {
                    if (!store.prune(localDay(-retention + 1))) {
                        appendDiagLog(directory, diagEnabled, L"[history] prune failed: " + store.lastError());
                    } else if (doPrune && today == lastMaintDay) {
                        historyRevision.fetch_add(1, std::memory_order_release);
                    }
                }
                if (today != lastMaintDay) {
                    store.pruneMinutes(localDay(-1));
                    historyRevision.fetch_add(1, std::memory_order_release);
                    store.checkpointAndMaintain();
                    lastMaintDay = today;
                }
                if (doShrink && !isStopping) {
                    store.shrinkMemory();
                    std::lock_guard<std::mutex> lk(pendingLock);
                    dbDirtySinceShrink = false;
                }
                if (isStopping) {
                    store.checkpointAndMaintain();
                }
            } else {
                curDiskError = true;
                const auto err = store.lastError();
                if (!loggedNotReady) {
                    appendDiagLog(directory, diagEnabled, L"[history] db unavailable: " + err);
                    loggedNotReady = true;
                }
                std::lock_guard<std::mutex> lk(pendingLock);
                diskError = true;
                diskErrorDetail = err;
                if (!batch.empty()) mergePendingBounded(pending, batch);
                retryMinutes();
            }

            if (curDiskError != prevDiskError || !batch.empty()) {
                prevDiskError = curDiskError;
                if (!isStopping) notifyUi();
            }
            if (isStopping) break;
        }
    }

    void initIconList() {
        rtIconCache.clear();
        if (iconList) {
            ImageList_Destroy(iconList);
            iconList = nullptr;
        }
        iconCache.clear();
        iconLru.clear();
        iconPending.clear();
        {
            std::lock_guard<std::mutex> lk(iconLock);
            iconQueue.clear();
            for (auto& r : iconResults) {
                if (r.icon) DestroyIcon(r.icon);
            }
            iconResults.clear();
        }
        const int sz = std::max(16, px(16));
        iconList = ImageList_Create(sz, sz, ILC_COLOR32 | ILC_MASK, 32, 32);
        if (iconList) {
            HICON defIcon = LoadIconW(nullptr, IDI_APPLICATION);
            if (defIcon) ImageList_AddIcon(iconList, defIcon);
        }
        if (appList && iconList) {
            ListView_SetImageList(appList, iconList, LVSIL_SMALL);
        }
    }

    int appIcon(const std::wstring& path) {
        if (!iconList || path.empty() || path == unknown) return 0;
        const std::wstring key = lower(path);
        auto it = iconCache.find(key);
        if (it != iconCache.end()) {
            iconLru.splice(iconLru.begin(), iconLru, it->second.lruIt);
            return it->second.imageIndex;
        }
        if (iconPending.find(key) == iconPending.end()) {
            if (iconPending.size() > 1024) iconPending.clear();
            iconPending.insert(key);
            {
                std::lock_guard<std::mutex> lk(iconLock);
                if (iconQueue.size() < 256) iconQueue.push_back(path);
            }
            iconCv.notify_one();
        }
        return 0;
    }

    void iconLoop() {
        ComGuard com;
        for (;;) {
            std::wstring path;
            {
                std::unique_lock<std::mutex> lk(iconLock);
                iconCv.wait(lk, [&]() {
                    return stopping.load(std::memory_order_acquire) || !iconQueue.empty();
                });
                if (stopping.load(std::memory_order_acquire)) break;
                path = std::move(iconQueue.front());
                iconQueue.pop_front();
            }
            SHFILEINFOW sfi{};
            HICON hIcon = nullptr;
            if (!path.empty() && GetFileAttributesW(path.c_str()) != INVALID_FILE_ATTRIBUTES) {
                if (SHGetFileInfoW(path.c_str(), 0, &sfi, sizeof(sfi), SHGFI_ICON | SHGFI_SMALLICON)) {
                    hIcon = sfi.hIcon;
                }
            }
            {
                std::lock_guard<std::mutex> lk(iconLock);
                if (stopping.load(std::memory_order_acquire)) {
                    if (hIcon) DestroyIcon(hIcon);
                    break;
                }
                iconResults.push_back(IconLoadResult{lower(path), hIcon});
            }
            if (hwnd && !iconEventPosted.exchange(true)) {
                PostMessageW(hwnd, iconLoadedEvent, 0, 0);
            }
        }
        std::lock_guard<std::mutex> lk(iconLock);
        for (auto& r : iconResults) {
            if (r.icon) DestroyIcon(r.icon);
        }
        iconResults.clear();
    }

    void onIconsLoaded() {
        iconEventPosted.store(false);
        std::vector<IconLoadResult> ready;
        {
            std::lock_guard<std::mutex> lk(iconLock);
            ready.swap(iconResults);
        }
        if (ready.empty() || !iconList) {
            for (auto& r : ready) if (r.icon) DestroyIcon(r.icon);
            return;
        }
        bool addedAny = false;
        for (auto& r : ready) {
            if (!r.icon) continue;
            auto it = iconCache.find(r.key);
            if (it != iconCache.end()) {
                ImageList_ReplaceIcon(iconList, it->second.imageIndex, r.icon);
                rtIconCache.invalidate(it->second.imageIndex);
                iconLru.splice(iconLru.begin(), iconLru, it->second.lruIt);
                DestroyIcon(r.icon);
                addedAny = true;
                continue;
            }
            int slot = -1;
            if (iconCache.size() >= kMaxIconCache && !iconLru.empty()) {
                const std::wstring evictKey = iconLru.back();
                iconLru.pop_back();
                auto eit = iconCache.find(evictKey);
                if (eit != iconCache.end()) {
                    slot = eit->second.imageIndex;
                    iconCache.erase(eit);
                    iconPending.erase(evictKey);
                    ImageList_ReplaceIcon(iconList, slot, r.icon);
                    rtIconCache.invalidate(slot);
                }
            }
            if (slot < 0) {
                slot = ImageList_AddIcon(iconList, r.icon);
            }
            DestroyIcon(r.icon);
            if (slot > 0) {
                iconLru.push_front(r.key);
                iconCache.emplace(r.key, IconEntry{slot, iconLru.begin()});
                addedAny = true;
            }
        }
        if (!addedAny) return;
        if (tab == 0 && hwnd && IsWindowVisible(hwnd) && !IsIconic(hwnd)) {
            invalidateRealtimeTable();
        } else if (tab == 1 && historyView == 0 && appList && IsWindowVisible(appList)) {
            for (int i = 0; i < int(displayedApps.size()); ++i) {
                LVITEMW item{};
                item.mask = LVIF_IMAGE;
                item.iItem = i;
                item.iImage = appIcon(displayedApps[size_t(i)].app);
                ListView_SetItem(appList, &item);
            }
            InvalidateRect(appList, nullptr, FALSE);
        }
        if (popup && IsWindowVisible(popup)) InvalidateRect(popup, nullptr, FALSE);
    }

    void clearCurrentCurve() {
        const int m = globalMode ? 1 : 0;
        {
            std::lock_guard<std::mutex> lock(frameLock);
            ++clearSeq[m];
            inbox[m].clear();
        }
        livePerApp[m].clear();
        liveBytes[m] = {};
        rateHistory[m].clear();
        if (shownCurveMode == m) { pinnedSample = -1; shownCurveMode = -1; }
        ++rateHistorySeq[m];
        rtCurveValid = false;
        setRtScrollImmediate(0.f);
        rtSelectedRow = -1;
        rtHoverRow = -1;
        rebuildRealtimeRows();
        if (hwnd) InvalidateRect(hwnd, nullptr, FALSE);
        if (popup && IsWindowVisible(popup)) InvalidateRect(popup, nullptr, FALSE);
    }

    bool realtimeRowsDirty{true};
    void rebuildRealtimeRows() {
        realtimeRowsDirty = true;
        ensureRealtimeRows();
    }
    void ensureRealtimeRows() {
        if (!realtimeRowsDirty || tab != 0 || !hwnd || !IsWindowVisible(hwnd) || IsIconic(hwnd)) return;
        realtimeRowsDirty = false;
        const int m = globalMode ? 1 : 0;
        const std::wstring q = lower(trimWideCopy(realtimeQuery));
        std::vector<std::wstring> allPaths;
        const auto& apps = monitorRange ? rangeApps : todayApps[m];
        allPaths.reserve(apps.size());
        for (const auto& [path, _] : apps) allPaths.push_back(path);
        const auto nameMap = buildDisplayNameMap(allPaths);

        std::wstring prevSelectedPath;
        if (rtSelectedRow >= 0 && rtSelectedRow < int(realtimeRows.size())) {
            prevSelectedPath = realtimeRows[size_t(rtSelectedRow)].path;
        }

        realtimeRows.clear();
        realtimeRows.reserve(apps.size());
        for (const auto& [path, total] : apps) {
            const auto itName = nameMap.find(path);
            const std::wstring disp = (itName != nameMap.end()) ? itName->second : formatAppName(path);
            std::wstring dispLower = lower(disp);
            if (!q.empty()) {
                if (dispLower.find(q) == std::wstring::npos && lower(path).find(q) == std::wstring::npos) {
                    continue;
                }
            }
            Bytes cur{};
            if (auto itLive = livePerApp[m].find(path); itLive != livePerApp[m].end()) cur = itLive->second;
            realtimeRows.push_back(Row{path, disp, std::move(dispLower), total, cur});
        }

        std::sort(realtimeRows.begin(), realtimeRows.end(), [&](const Row& a, const Row& b) {
            int cmp = 0;
            if (sortCol == 0) {
                cmp = (a.nameLower < b.nameLower) ? -1 : (a.nameLower > b.nameLower ? 1 : 0);
            } else if (sortCol == 1) {
                const auto va = a.now.total(), vb = b.now.total();
                cmp = (va < vb) ? -1 : (va > vb ? 1 : 0);
            } else if (sortCol == 2) {
                cmp = (a.total.up < b.total.up) ? -1 : (a.total.up > b.total.up ? 1 : 0);
            } else if (sortCol == 3) {
                cmp = (a.total.down < b.total.down) ? -1 : (a.total.down > b.total.down ? 1 : 0);
            } else {
                const auto va = a.total.total(), vb = b.total.total();
                cmp = (va < vb) ? -1 : (va > vb ? 1 : 0);
            }
            if (cmp != 0) return sortDesc ? (cmp > 0) : (cmp < 0);
            if (a.total.total() != b.total.total()) return a.total.total() > b.total.total();
            return a.nameLower < b.nameLower;
        });

        syncRankAnim();
        rtSelectedRow = -1;
        if (!prevSelectedPath.empty()) {
            for (int i = 0; i < int(realtimeRows.size()); ++i) {
                if (!compareAppPath(realtimeRows[size_t(i)].path, prevSelectedPath)) {
                    rtSelectedRow = i;
                    break;
                }
            }
        }
        clampRtScroll();
        if (rtHoverRow >= int(realtimeRows.size())) rtHoverRow = -1;
    }

    Tally livePerApp[2];

    void consumeFrames() {
        uiUpdatePosted.store(false);
        std::vector<Frame> drained[2];
        unsigned curGen[2]{};
        {
            std::lock_guard<std::mutex> lock(frameLock);
            for (int m = 0; m < 2; ++m) {
                drained[m].swap(inbox[m]);
                curGen[m] = clearSeq[m];
            }
        }
        const int day = localDay();
        bool changed = refreshDailyUsage(day);
        for (int m = 0; m < 2; ++m) {
            for (auto& f : drained[m]) {
                modeStatus[m] = f.tick.status;
                modeLive[m] = f.tick.live;
                changed = true;
                if (f.generation != curGen[m] || paused || dayKey(f.time) != day) continue;

                Bytes tickSum{};
                for (const auto& entry : f.tick.bytes) tickSum += entry.second;

                livePerApp[m] = std::move(f.tick.bytes);
                liveBytes[m] = tickSum;
                lastSeconds[m] = f.seconds > 0.05 ? f.seconds : 0.85;
                rateHistory[m].push_back(Rates{
                    double(tickSum.up) / lastSeconds[m],
                    double(tickSum.down) / lastSeconds[m],
                    std::make_shared<SampleDetail>(SampleDetail{f.time, f.polled, lastSeconds[m], f.tick.live, topAppsByUsage(livePerApp[m], 3)})
                });
                auto& series = rateHistory[m];
                series.erase(series.begin(), std::find_if(series.begin(), series.end(), [&](const Rates& r) {
                    return f.polled - r.detail->tick <= 60000;
                }));
                if (rateHistory[m].size() > 70) {
                    rateHistory[m].erase(rateHistory[m].begin(), rateHistory[m].begin() + int(rateHistory[m].size() - 70));
                }
                ++rateHistorySeq[m];
            }
        }
        if (!changed) return;
        rebuildRealtimeRows();
        updateTrayTooltip();
        if (hwnd && IsWindowVisible(hwnd) && !IsIconic(hwnd) && tab == 0) {
            // Invalidate only KPI/curve/table/footer content area; top header stays untouched.
            RECT crc{};
            GetClientRect(hwnd, &crc);
            const int W = std::max(600, logical(crc.right - crc.left));
            const int H = std::max(440, logical(crc.bottom - crc.top));
            RECT contentRc{0, contentTop() + 36, W, H};
            invalidateLogicalRect(contentRc, 2);
        }
        if (popup && IsWindowVisible(popup)) {
            InvalidateRect(popup, nullptr, FALSE);
        }
    }

    std::vector<std::wstring> prevPeriodKeys;
    std::vector<std::wstring> prevAppKeys;

    int historyMode() const {
        return historySource;
    }

    void openAppHistory(std::wstring path, int mode) {
        exactHistoryPath = std::move(path);
        historyQuery = formatAppName(exactHistoryPath);
        historySpan = 0;
        historyGranularity = 1;
        historyView = 1;
        drillDay = 0;
        drillHour = -1;
        historySource = mode;
        for (int group : {2, 3, int(historySourceGroup), int(historyRangeGroup)}) snapSegAnim(group);
        const bool alreadyHistory = tab == 1;
        showMainWindow(1);
        if (alreadyHistory) {
            suppressSearchChange = true;
            SetWindowTextW(searchBox, historyQuery.c_str());
            suppressSearchChange = false;
            layout();
            getHistory();
            requestPersistFlush(false);
        }
    }

    static std::wstring downloadDelta(int64_t change) {
        if (!change) return L"持平";
        return std::wstring(change > 0 ? L"+" : L"−") + units(std::abs(double(change)));
    }

    void showComparisonDetails() {
        struct Snapshot { DayComparison comparison; int mode, day; } snapshot{dayComparison, comparisonMode, comparisonDay};
        DialogBoxParamW(instance, MAKEINTRESOURCEW(201), hwnd,
            [](HWND dlg, UINT msg, WPARAM wp, LPARAM lp) -> INT_PTR {
                if (msg == WM_INITDIALOG) {
                    const auto& data = *reinterpret_cast<Snapshot*>(lp);
                    const auto& compare = data.comparison;
                    wchar_t range[96];
                    swprintf(range, std::size(range), L"%ls · %ls 与昨日 00:00–%02d:%02d · 下载%ls",
                        data.mode ? L"Windows 全局" : L"Clash", dateLabel(data.day).c_str(),
                        compare.until/60, compare.until%60, downloadDelta(compare.delta).c_str());
                    SetDlgItemTextW(dlg, 2101, range);
                    HWND list = GetDlgItem(dlg, 2102);
                    ListView_SetExtendedListViewStyle(list, LVS_EX_FULLROWSELECT | LVS_EX_DOUBLEBUFFER | LVS_EX_LABELTIP);
                    RECT rc{};
                    GetClientRect(list, &rc);
                    const int colW = (rc.right - GetSystemMetrics(SM_CXVSCROLL)) / 5;
                    const wchar_t* headers[]{L"应用", L"昨日同段", L"今日同段", L"下载变化"};
                    for (int col = 0; col < 4; ++col) {
                        LVCOLUMNW c{};
                        c.mask = LVCF_TEXT | LVCF_WIDTH | LVCF_FMT;
                        c.pszText = const_cast<wchar_t*>(headers[col]);
                        c.cx = col ? colW : colW*2;
                        c.fmt = col ? LVCFMT_RIGHT : LVCFMT_LEFT;
                        ListView_InsertColumn(list, col, &c);
                    }
                    std::vector<std::wstring> paths;
                    for (const auto& row : compare.apps) paths.push_back(row.app);
                    const auto names = buildDisplayNameMap(paths);
                    int i = 0;
                    for (const auto& row : compare.apps) {
                        LVITEMW item{};
                        item.iItem = i;
                        item.mask = LVIF_TEXT;
                        item.pszText = const_cast<wchar_t*>(names.at(row.app).c_str());
                        ListView_InsertItem(list, &item);
                        std::wstring cols[]{units(double(row.yesterday)), units(double(row.today)), downloadDelta(row.today-row.yesterday)};
                        for (int j=0; j<3; ++j) ListView_SetItemText(list,i,j+1,cols[j].data());
                        ++i;
                    }
                    if (paths.empty()) {
                        LVITEMW item{};
                        item.mask = LVIF_TEXT;
                        item.pszText = const_cast<wchar_t*>(L"各应用均持平");
                        ListView_InsertItem(list, &item);
                    }
                    return TRUE;
                }
                if (msg == WM_CLOSE || (msg == WM_COMMAND && (LOWORD(wp) == IDOK || LOWORD(wp) == IDCANCEL))) {
                    EndDialog(dlg, IDOK);
                    return TRUE;
                }
                return FALSE;
            }, reinterpret_cast<LPARAM>(&snapshot));
    }

    std::pair<int, int> dateRange() const {
        const int today = localDay(0);
        if (historySpan == 0) return {today, today};
        if (historySpan == 1) return {localDay(-6), today};
        if (historySpan == 2) return {localDay(-29), today};
        return {customDates[0], customDates[1]};
    }

    void updateAppHeaderSortLabels() {
        if (!appList) return;
        static const wchar_t* titles[4]{L"应用", L"上传", L"下载", L"合计"};
        for (int i = 0; i < 4; ++i) {
            std::wstring text = titles[i];
            if (i == histSortCol) text += histSortDesc ? L" ▾" : L" ▴";
            LVCOLUMNW col{};
            col.mask = LVCF_TEXT;
            col.pszText = text.data();
            ListView_SetColumn(appList, i, &col);
        }
    }

    void sizeHistoryColumns() {
        if (periodList) {
            RECT rc{};
            GetClientRect(periodList, &rc);
            const int w = std::max(180, int(rc.right - rc.left) - GetSystemMetrics(SM_CXVSCROLL) - 2);
            const int c1 = std::max(60, w * 22 / 100);
            const int c2 = std::max(60, w * 22 / 100);
            const int c3 = std::max(64, w * 24 / 100);
            const int c0 = std::max(72, w - c1 - c2 - c3);
            ListView_SetColumnWidth(periodList, 0, c0);
            ListView_SetColumnWidth(periodList, 1, c1);
            ListView_SetColumnWidth(periodList, 2, c2);
            ListView_SetColumnWidth(periodList, 3, c3);
        }
        if (appList) {
            RECT rc{};
            GetClientRect(appList, &rc);
            const int w = std::max(240, int(rc.right - rc.left) - GetSystemMetrics(SM_CXVSCROLL) - 2);
            const int c1 = std::max(68, w * 18 / 100);
            const int c2 = std::max(68, w * 18 / 100);
            const int c3 = std::max(74, w * 20 / 100);
            const int c0 = std::max(100, w - c1 - c2 - c3);
            ListView_SetColumnWidth(appList, 0, c0);
            ListView_SetColumnWidth(appList, 1, c1);
            ListView_SetColumnWidth(appList, 2, c2);
            ListView_SetColumnWidth(appList, 3, c3);
            updateAppHeaderSortLabels();
        }
    }

    void updateListViewDiff(
        HWND lv,
        int colCount,
        const std::vector<std::vector<std::wstring>>& rows,
        const std::vector<int>* icons,
        std::vector<std::wstring>& cache,
        const std::vector<std::wstring>& rowKeys,
        std::vector<std::wstring>& prevRowKeys) {
        if (!lv) return;
        std::wstring selectedKey;
        const int selIdx = ListView_GetNextItem(lv, -1, LVNI_SELECTED);
        if (selIdx >= 0 && selIdx < int(prevRowKeys.size())) {
            selectedKey = prevRowKeys[size_t(selIdx)];
        }
        const int priorTop = ListView_GetTopIndex(lv);

        SendMessageW(lv, WM_SETREDRAW, FALSE, 0);
        const int prevCount = ListView_GetItemCount(lv);
        const int newCount = int(rows.size());

        if (prevCount > newCount) {
            for (int i = prevCount - 1; i >= newCount; --i) {
                ListView_DeleteItem(lv, i);
            }
        }
        cache.resize(size_t(newCount) * size_t(colCount));

        for (int r = 0; r < newCount; ++r) {
            const bool isNew = (r >= prevCount);
            if (isNew) {
                LVITEMW item{};
                item.mask = LVIF_TEXT | (icons ? LVIF_IMAGE : 0);
                item.iItem = r;
                item.iSubItem = 0;
                item.pszText = const_cast<wchar_t*>(rows[size_t(r)][0].c_str());
                item.iImage = icons ? (*icons)[size_t(r)] : 0;
                ListView_InsertItem(lv, &item);
                cache[size_t(r) * size_t(colCount)] = rows[size_t(r)][0];
                for (int c = 1; c < colCount; ++c) {
                    ListView_SetItemText(lv, r, c, const_cast<wchar_t*>(rows[size_t(r)][size_t(c)].c_str()));
                    cache[size_t(r) * size_t(colCount) + size_t(c)] = rows[size_t(r)][size_t(c)];
                }
            } else {
                if (icons) {
                    LVITEMW item{};
                    item.mask = LVIF_IMAGE;
                    item.iItem = r;
                    item.iImage = (*icons)[size_t(r)];
                    ListView_SetItem(lv, &item);
                }
                for (int c = 0; c < colCount; ++c) {
                    const size_t idx = size_t(r) * size_t(colCount) + size_t(c);
                    if (cache[idx] != rows[size_t(r)][size_t(c)]) {
                        ListView_SetItemText(lv, r, c, const_cast<wchar_t*>(rows[size_t(r)][size_t(c)].c_str()));
                        cache[idx] = rows[size_t(r)][size_t(c)];
                    }
                }
            }
        }

        if (!selectedKey.empty()) {
            int newSel = -1;
            for (int i = 0; i < int(rowKeys.size()); ++i) {
                if (rowKeys[size_t(i)] == selectedKey) { newSel = i; break; }
            }
            if (selIdx != newSel) {
                if (selIdx >= 0 && selIdx < newCount) {
                    ListView_SetItemState(lv, selIdx, 0, LVIS_SELECTED | LVIS_FOCUSED);
                }
                if (newSel >= 0) {
                    ListView_SetItemState(lv, newSel, LVIS_SELECTED, LVIS_SELECTED);
                }
            }
        }
        prevRowKeys = rowKeys;

        if (newCount > 0 && priorTop > 0) {
            const int targetTop = std::clamp(priorTop, 0, newCount - 1);
            const int curTop = ListView_GetTopIndex(lv);
            if (curTop != targetTop) {
                RECT irc{};
                if (ListView_GetItemRect(lv, 0, &irc, LVIR_BOUNDS)) {
                    const int rowH = std::max(1, int(irc.bottom - irc.top));
                    ListView_Scroll(lv, 0, (targetTop - curTop) * rowH);
                }
            }
        }

        SendMessageW(lv, WM_SETREDRAW, TRUE, 0);
        InvalidateRect(lv, nullptr, FALSE);
    }

    struct PageJob { uint64_t id{}; fs_history::Request request; bool preserveHover{}; };
    struct PageReply { PageJob job; fs_history::Page page; };
    std::mutex pageMutex;
    std::condition_variable pageWake;
    // Protected by pageMutex. The first reader waits for the writer's schema setup.
    std::optional<bool> writerReady;
    std::thread pageThread;
    std::optional<PageJob> nextPage;
    std::optional<PageReply> readyPage;
    std::optional<fs_history::Request> requestedPage, displayedRequest;
    uint64_t pageGeneration{};
    bool stopPage{}, releasePage{}, pageLoading{}, pageFailed{};
    std::atomic<uint64_t> historyRevision{};

    void historyLoop() {
        std::unique_ptr<History> reader;
        fs_history::PageCache cache;
        for (;;) {
            PageJob job;
            {
                std::unique_lock lock(pageMutex);
                pageWake.wait(lock, [&] { return stopPage || releasePage || (writerReady.has_value() && nextPage); });
                if (stopPage) return;
                if (releasePage) {
                    releasePage = false;
                    lock.unlock();
                    cache = {}; reader.reset();
                    lock.lock();
                    if (stopPage) return;
                }
                if (!nextPage || !writerReady.has_value()) continue;
                job = std::move(*nextPage); nextPage.reset();
            }
            fs_history::Page page;
            if (!reader || !reader->ready()) reader = std::make_unique<History>(directory + L"\\history.db", History::Access::ReadOnly);
            if (reader->ready()) page = cache.project(*reader, job.request, buildDisplayNameMap);
            {
                std::lock_guard lock(pageMutex);
                if (stopPage || job.id != pageGeneration) continue;
                readyPage.emplace(PageReply{std::move(job), std::move(page)});
            }
            PostMessageW(hwnd, historyReadyEvent, 0, 0);
        }
    }

    void releaseHistoryReader() {
        {
            std::lock_guard lock(pageMutex);
            ++pageGeneration; nextPage.reset(); readyPage.reset(); releasePage = true;
        }
        requestedPage.reset();
        displayedRequest.reset();
        pageLoading = true;
        comparisonRect = {};
        if (exportBtn) EnableWindow(exportBtn, FALSE);
        pageWake.notify_one();
    }

    void getHistory(bool preserveHover = false) {
        const auto [first, last] = dateRange();
        if (drillDay && (drillDay < first || drillDay > last)) { drillDay = 0; drillHour = -1; }
        fs_history::Request r;
        r.scope = {historyMode(), first, last, fs_chart::chartQueryNeedsHourly(first, last, historyView, historyGranularity), exactHistoryPath};
        r.search = lower(trimWideCopy(historyQuery));
        r.view = historyView; r.granularity = historyGranularity;
        r.drillDay = drillDay; r.drillHour = drillHour; r.sortColumn = histSortCol; r.descending = histSortDesc;
        r.compare = historySpan == 0 && r.search.empty() && !drillDay;
        if (r.compare) {
            SYSTEMTIME clock{}; GetLocalTime(&clock);
            r.until = clock.wHour * 60 + clock.wMinute; r.yesterday = localDay(-1);
        }
        r.revision = historyRevision.load(std::memory_order_acquire);
        if (requestedPage == r && !pageFailed) return;
        // A timer refresh may keep the previous complete snapshot, but a new
        // selection must never export rows or accept a drill from the old one.
        if (!preserveHover || !displayedRequest || displayedRequest->scope != r.scope) {
            pageLoading = true; comparisonRect = {};
            if (exportBtn) EnableWindow(exportBtn, FALSE);
            updateVisibility();
            if (hwnd) InvalidateRect(hwnd, nullptr, FALSE);
        }
        requestedPage = r;
        {
            std::lock_guard lock(pageMutex);
            nextPage = PageJob{++pageGeneration, std::move(r), preserveHover};
            readyPage.reset();
        }
        pageWake.notify_one();
    }

    void acceptHistoryPage() {
        std::optional<PageReply> reply;
        {
            std::lock_guard lock(pageMutex);
            if (!readyPage || readyPage->job.id != pageGeneration) return;
            reply.swap(readyPage);
        }
        const auto& r = reply->job.request;
        auto& page = reply->page;
        const bool preserveHover = reply->job.preserveHover;
        pageLoading = false; pageFailed = !page.available;
        displayedRequest = r;
        if (exportBtn) EnableWindow(exportBtn, page.available);
        comparisonRect = {}; dayComparison = std::move(page.comparison);
        comparisonDay = r.scope.last; comparisonMode = r.scope.mode;
        displayedApps = std::move(page.apps);
        histDisplayNames = std::move(page.names);
        historyDisplayTotal = page.total;
        displayedPeriods.clear(); displayedPeriods.reserve(page.periods.size());
        for (const auto& period : page.periods) {
            const auto label = period.hour < 0 ? dateLabel(period.day) :
                (r.scope.first == r.scope.last ? hourRangeLabel(period.hour) : dateHourLabel(period.day, period.hour));
            displayedPeriods.push_back({period.day, period.hour, label, period.bytes});
        }

        // 3. ListView diff updates when in List view
        if (historyView == 0) {
            std::vector<std::vector<std::wstring>> pRows;
            std::vector<std::wstring> pKeys;
            pRows.reserve(displayedPeriods.size());
            pKeys.reserve(displayedPeriods.size());
            for (const auto& p : displayedPeriods) {
                pRows.push_back({p.label, units(double(p.bytes.up)), units(double(p.bytes.down)), units(double(p.bytes.total()))});
                pKeys.push_back(std::to_wstring(p.day) + L":" + std::to_wstring(p.hour));
            }
            updateListViewDiff(periodList, 4, pRows, nullptr, periodCellCache, pKeys, prevPeriodKeys);

            std::vector<std::vector<std::wstring>> aRows;
            std::vector<int> aIcons;
            std::vector<std::wstring> aKeys;
            aRows.reserve(displayedApps.size());
            aIcons.reserve(displayedApps.size());
            aKeys.reserve(displayedApps.size());
            for (const auto& a : displayedApps) {
                const auto itN = histDisplayNames.find(a.app);
                const std::wstring disp = (itN != histDisplayNames.end()) ? itN->second : formatAppName(a.app);
                aRows.push_back({disp, units(double(a.bytes.up)), units(double(a.bytes.down)), units(double(a.bytes.total()))});
                aIcons.push_back(appIcon(a.app));
                aKeys.push_back(a.app);
            }
            updateListViewDiff(appList, 4, aRows, &aIcons, appCellCache, aKeys, prevAppKeys);
        }

        if (historyView != 0) {
            chartModel = std::move(page.chart);
            ++histChartDataSeq;
            histChartValid = false;
            if (!preserveHover) {
                chartHoverBucket = -1;
                chartHoverLegend = -1;
            } else {
                const int bLim = chartModel.singleDayComparison ? int(chartModel.apps.size()) : int(chartModel.buckets.size());
                if (chartHoverBucket >= bLim) chartHoverBucket = -1;
                if (chartHoverLegend >= int(chartModel.apps.size())) chartHoverLegend = -1;
            }
        } else {
            chartModel = {};
            ++histChartDataSeq;
            releaseHistChartCache();
            if (!preserveHover) { chartHoverBucket = -1; chartHoverLegend = -1; }
        }

        updateVisibility();
        if (hwnd && tab == 1) InvalidateRect(hwnd, nullptr, FALSE);
    }

    void exportHistory(fs_export::ExportFormat fmt) {
        if (pageLoading || pageFailed || !displayedRequest) return;
        const auto& selection = *displayedRequest;
        const int first = selection.scope.first, last = selection.scope.last, mode = selection.scope.mode;
        fs_export::HistoryExportData data{};
        data.modeName = (mode == 0) ? L"Clash 代理" : L"Windows 全局";
        data.rangeLabel = (first == last) ? dateLabel(first) : (dateLabel(first) + L" ~ " + dateLabel(last));
        if (drillDay != 0) {
            data.scopeHint = (drillHour >= 0) ? dateHourLabel(drillDay, drillHour) : dateLabel(drillDay);
        } else {
            data.scopeHint = L"所选日期范围汇总";
        }
        data.granularityName = (historyGranularity == 0) ? L"按天" : L"按小时";
        data.queryFilter = trimWideCopy(historyQuery);
        data.summaryTotal = historyDisplayTotal;

        data.periods.reserve(displayedPeriods.size());
        for (const auto& p : displayedPeriods) {
            if (drillDay && (p.day != drillDay || (drillHour >= 0 && p.hour != drillHour))) continue;
            data.periods.push_back(fs_export::ExportPeriodRow{p.label, p.day, p.hour, p.bytes});
        }
        data.apps.reserve(displayedApps.size());
        for (const auto& a : displayedApps) {
            const auto itN = histDisplayNames.find(a.app);
            const std::wstring disp = (itN != histDisplayNames.end()) ? itN->second : formatAppName(a.app);
            data.apps.push_back(fs_export::ExportAppRow{a.app, disp, a.bytes});
        }
        const std::wstring baseName = L"FlowScope-" + std::wstring(mode == 0 ? L"Clash-" : L"Windows-") +
            dateLabel(first) + (first == last ? L"" : (L"_" + dateLabel(last)));
        fs_export::exportHistoryInteractive(hwnd, data, baseName, exportStatusMsg, fmt);
        if (!exportStatusMsg.empty()) {
            exportStatusUntil = GetTickCount64() + 6000ULL;
            if (hwnd) InvalidateRect(hwnd, nullptr, FALSE);
        }
    }

    void setSettingsNotice(const std::wstring& msg, bool isErr = false) {
        settingsNotice = msg;
        settingsNoticeError = isErr;
        settingsNoticeUntil = msg.empty() ? 0ULL : (GetTickCount64() + 5000ULL);
        if (hwnd && tab == 2) InvalidateRect(hwnd, nullptr, FALSE);
    }

    std::wstring currentUpdateErrorDetail() const {
        if (!updateFlowErrorDetail.empty()) return updateFlowErrorDetail;
        return updateResult.errorDetail;
    }

    void joinUpdateCheckThread() {
        if (activeUpdateJob) {
            activeUpdateJob->cancel.store(true);
            activeUpdateJob->alive.store(false);
        }
        if (updateCheckThread_.joinable()) updateCheckThread_.join();
        activeUpdateJob.reset();
    }

    void joinUpdateDownloadThread() {
        if (activeDownloadJob) {
            activeDownloadJob->cancel.store(true);
            activeDownloadJob->alive.store(false);
        }
        if (updateDownloadThread_.joinable()) updateDownloadThread_.join();
        activeDownloadJob.reset();
    }

    void startUpdateCheck(bool manual) {
        if (updateFlowState == UpdateFlowState::Downloading || updateFlowState == UpdateFlowState::Applying) return;
        joinUpdateCheckThread();
        auto job = std::make_shared<UpdateJob>();
        job->notifyHwnd = hwnd;
        job->manual = manual;
        job->requestId = ++updateRequestSeq;
        activeUpdateJob = job;
        checkingUpdate = true;
        if (manual) {
            updateFlowState = UpdateFlowState::Idle;
            updateFlowMessage.clear();
            updateFlowErrorDetail.clear();
        }
        const std::wstring src = prefs.updateSourceUrl;
        updateCheckThread_ = std::thread([job, src]() {
            auto res = checkForUpdatesIsolated(src, kAppVersion, &job->cancel, 10000);
            {
                std::lock_guard<std::mutex> lk(job->mutex);
                job->result = std::move(res);
                job->completed = true;
            }
            if (job->alive.load() && job->notifyHwnd) {
                PostMessageW(job->notifyHwnd, updateDoneEvent, 0, 0);
            }
        });
        if (hwnd) InvalidateRect(hwnd, nullptr, FALSE);
    }

    void onUpdateCheckFinished() {
        if (!activeUpdateJob) return;
        UpdateCheckResult res{};
        bool manual = false;
        {
            std::lock_guard<std::mutex> lk(activeUpdateJob->mutex);
            if (!activeUpdateJob->completed || activeUpdateJob->requestId != updateRequestSeq) return;
            res = std::move(activeUpdateJob->result);
            manual = activeUpdateJob->manual;
        }
        if (updateCheckThread_.joinable()) updateCheckThread_.join();
        activeUpdateJob.reset();
        checkingUpdate = false;
        if (res.status == UpdateStatus::Cancelled) return;

        updateResult = std::move(res);
        if (updateResult.status == UpdateStatus::UpdateAvailable) {
            if (manual || !isSameVersion(updateResult.latestVersion, prefs.skippedVersion)) {
                bannerDismissed = false;
            }
            updateFlowErrorDetail.clear();
            const std::wstring notes = updateResult.releaseNotes.empty()
                ? L"*暂无更新日志。*"
                : updateResult.releaseNotes;
            updateNotesView.setMarkdown(notes);
        } else if (updateResult.status == UpdateStatus::UpToDate) {
            updateFlowErrorDetail.clear();
            const std::wstring notes = updateResult.releaseNotes.empty()
                ? L"当前已是最新版本。"
                : updateResult.releaseNotes;
            updateNotesView.setMarkdown(notes);
        } else if (!updateResult.errorDetail.empty()) {
            updateFlowErrorDetail = updateResult.errorDetail;
            appendDiagLog(directory, prefs.enableDiagLog, L"[updater] check failed: " + updateResult.errorDetail);
        }
        layout();
        if (hwnd) InvalidateRect(hwnd, nullptr, FALSE);
    }

    void openUpdateInBrowser() {
        const auto url = updateResult.preferredUrl();
        if (!isSafeHttpUrl(url)) {
            setSettingsNotice(L"下载链接无效或不安全", true);
            return;
        }
        ShellExecuteW(hwnd, L"open", url.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
    }

    void startUpdateDownload() {
        if (!hasUpdateAvailable()) return;
        if (!canInAppUpdate()) {
            openUpdateInBrowser();
            return;
        }
        if (updateFlowState == UpdateFlowState::Downloading || updateFlowState == UpdateFlowState::Applying) return;
        joinUpdateDownloadThread();

        auto job = std::make_shared<DownloadJob>();
        job->notifyHwnd = hwnd;
        job->requestId = ++downloadRequestSeq;
        activeDownloadJob = job;

        updateFlowState = UpdateFlowState::Downloading;
        downloadDoneBytes = 0;
        downloadTotalBytes = 0;
        downloadAnimPhase = 0;
        updateFlowMessage = L"正在下载 v" + updateResult.latestVersion + L"…";
        updateFlowErrorDetail.clear();
        bannerDismissed = false;
        SetTimer(hwnd, downloadAnimTimerId, 120, nullptr);

        const std::wstring url = updateResult.downloadUrl;
        const std::wstring sha = updateResult.sha256;
        updateDownloadThread_ = std::thread([job, url, sha]() {
            auto res = downloadUpdatePackageIsolated(
                url, sha,
                [job](uint64_t done, uint64_t total) {
                    job->downloaded.store(done);
                    job->total.store(total);
                    const ULONGLONG now = GetTickCount64();
                    ULONGLONG prev = job->lastPostTick.load();
                    if ((now - prev >= 90 || (total > 0 && done >= total)) &&
                        job->lastPostTick.compare_exchange_strong(prev, now)) {
                        if (job->alive.load() && job->notifyHwnd) {
                            PostMessageW(job->notifyHwnd, updateProgressEvent, 0, 0);
                        }
                    }
                },
                &job->cancel, 15000);
            {
                std::lock_guard<std::mutex> lk(job->mutex);
                job->result = std::move(res);
                job->completed = true;
            }
            if (job->alive.load() && job->notifyHwnd) {
                PostMessageW(job->notifyHwnd, updateDownloadDoneEvent, 0, 0);
            }
        });
        layout();
        if (hwnd) InvalidateRect(hwnd, nullptr, FALSE);
    }

    void cancelUpdateDownload() {
        if (activeDownloadJob) {
            activeDownloadJob->cancel.store(true);
            updateFlowMessage = L"正在取消下载…";
            if (hwnd) InvalidateRect(hwnd, nullptr, FALSE);
        }
    }

    void onUpdateProgress() {
        if (!activeDownloadJob || updateFlowState != UpdateFlowState::Downloading) return;
        downloadDoneBytes = activeDownloadJob->downloaded.load();
        downloadTotalBytes = activeDownloadJob->total.load();
        if (hwnd && IsWindowVisible(hwnd)) InvalidateRect(hwnd, nullptr, FALSE);
    }

    void onUpdateDownloadFinished() {
        if (!activeDownloadJob) return;
        UpdateDownloadResult res{};
        {
            std::lock_guard<std::mutex> lk(activeDownloadJob->mutex);
            if (!activeDownloadJob->completed || activeDownloadJob->requestId != downloadRequestSeq) return;
            res = std::move(activeDownloadJob->result);
        }
        if (updateDownloadThread_.joinable()) updateDownloadThread_.join();
        activeDownloadJob.reset();
        KillTimer(hwnd, downloadAnimTimerId);

        if (res.status == DownloadStatus::Cancelled) {
            updateFlowState = UpdateFlowState::Idle;
            updateFlowMessage = L"已取消下载";
            updateFlowErrorDetail.clear();
        } else if (res.status == DownloadStatus::Success) {
            updateFlowState = UpdateFlowState::Applying;
            updateFlowMessage = L"校验通过，正在启动更新程序…";
            updateFlowErrorDetail.clear();
            if (hwnd) InvalidateRect(hwnd, nullptr, FALSE);
            const auto launch = launchSelfUpdateHelper(res.filePath);
            if (launch.started) {
                quitting = true;
                DestroyWindow(hwnd);
                return;
            }
            if (launch.userCancelled) {
                updateFlowState = UpdateFlowState::Idle;
                updateFlowMessage = launch.message.empty() ? L"已取消安装更新" : launch.message;
                updateFlowErrorDetail.clear();
            } else {
                updateFlowState = UpdateFlowState::Error;
                updateFlowMessage = launch.message.empty() ? L"启动更新程序失败" : launch.message;
                updateFlowErrorDetail = launch.errorDetail;
                appendDiagLog(directory, prefs.enableDiagLog, L"[updater] apply failed: " + updateFlowErrorDetail);
            }
        } else {
            updateFlowState = UpdateFlowState::Error;
            updateFlowMessage = res.message.empty() ? L"下载更新失败" : res.message;
            updateFlowErrorDetail = res.errorDetail;
            appendDiagLog(directory, prefs.enableDiagLog, L"[updater] download failed: " + updateFlowErrorDetail);
        }
        layout();
        if (hwnd) InvalidateRect(hwnd, nullptr, FALSE);
    }

    bool saveSettings(bool syncCollector = false, bool pruneNow = false, const std::wstring& success = {}) {
        DWORD error{};
        const bool saved = savePreferences(directory, prefs, &error);
        if (saved || !pruneNow) {
            std::lock_guard<std::mutex> lk(pendingLock);
            persistRetention = prefs.retention;
            persistDiagLog = prefs.enableDiagLog;
        }
        if (syncCollector) syncCollectorOptions();
        if (pruneNow && saved) requestPersistFlush(true);
        if (!saved) setSettingsNotice(L"设置未写入 settings.ini（系统错误 " + std::to_wstring(error) + L"），请检查文件占用、目录权限或剩余空间后重试。", true);
        else if (!success.empty() || settingsNoticeError) setSettingsNotice(success);
        return saved;
    }

    void syncTray() {
        if (!hwnd) return;
        NOTIFYICONDATAW nid{};
        nid.cbSize = sizeof(nid);
        nid.hWnd = hwnd;
        nid.uID = 1;
        nid.uFlags = NIF_MESSAGE | NIF_ICON | NIF_TIP;
        nid.uCallbackMessage = trayEvent;
        nid.hIcon = appIconSmall ? appIconSmall : LoadIconW(nullptr, IDI_APPLICATION);
        wcsncpy(nid.szTip, releaseTitle, std::size(nid.szTip) - 1);
        if (!trayAdded) {
            trayAdded = Shell_NotifyIconW(NIM_ADD, &nid) != FALSE;
        } else {
            Shell_NotifyIconW(NIM_MODIFY, &nid);
        }
    }

    void removeTray() {
        if (!trayAdded || !hwnd) return;
        NOTIFYICONDATAW nid{};
        nid.cbSize = sizeof(nid);
        nid.hWnd = hwnd;
        nid.uID = 1;
        Shell_NotifyIconW(NIM_DELETE, &nid);
        trayAdded = false;
    }

    void updateTrayTooltip() {
        if (!trayAdded || !hwnd) return;
        const int m = globalMode ? 1 : 0;
        const double sec = lastSeconds[m] > 0.05 ? lastSeconds[m] : 0.85;
        const std::wstring tip = std::wstring(L"FlowScope · ") + (m == 0 ? L"Clash" : L"Windows") +
            L"\n↓ " + units(double(liveBytes[m].down) / sec, true) +
            L"  ↑ " + units(double(liveBytes[m].up) / sec, true);
        if (tip == lastTrayTooltip) return;
        lastTrayTooltip = tip;
        NOTIFYICONDATAW nid{};
        nid.cbSize = sizeof(nid);
        nid.hWnd = hwnd;
        nid.uID = 1;
        nid.uFlags = NIF_TIP;
        wcsncpy(nid.szTip, tip.c_str(), std::size(nid.szTip) - 1);
        Shell_NotifyIconW(NIM_MODIFY, &nid);
    }

    void syncSelfUsageTimer(bool active) {
        if (!hwnd) return;
        if (active) {
            if (!selfUsageTimerRunning) {
                SetTimer(hwnd, selfUsageTimerId, 1000, nullptr);
                selfUsageTimerRunning = true;
            }
        } else {
            if (selfUsageTimerRunning) {
                KillTimer(hwnd, selfUsageTimerId);
                selfUsageTimerRunning = false;
            }
        }
    }

    void showMainWindow(int targetTab = -1) {
        if (!hwnd) return;
        checkLocalDay();
        const bool wasHiddenOrMin = !IsWindowVisible(hwnd) || IsIconic(hwnd);
        capHover = -1;
        capDown = -1;
        footerHoverPill = -1;
        if (wasHiddenOrMin) selfUsage.resetCpuBaseline();
        selfUsage.sample();
        syncSelfUsageTimer(true);
        if (popup && IsWindowVisible(popup)) ShowWindow(popup, SW_HIDE);
        if (targetTab >= 0 && targetTab != tab) switchTab(targetTab);
        if (IsIconic(hwnd)) ShowWindow(hwnd, SW_RESTORE);
        ShowWindow(hwnd, SW_SHOW);
        ensureRealtimeRows();
        if (tab == 1 && wasHiddenOrMin) getHistory();
        SetForegroundWindow(hwnd);
        layout();
        InvalidateRect(hwnd, nullptr, FALSE);
    }

    void switchTab(int nextTab) {
        if (nextTab == tab) return;
        footerHoverPill = -1;
        footerCpuRect = {};
        footerMemRect = {};
        if (searchBox) {
            wchar_t buf[256]{};
            GetWindowTextW(searchBox, buf, int(std::size(buf)));
            if (tab == 0) realtimeQuery = buf;
            else if (tab == 1) historyQuery = buf;
        }
        pinnedSample = -1;
        hoverSlot = -1;
        comparisonRect = {};
        tab = nextTab;
        if (tab != 0) {
            stopRankAnimTimer();
            stopRtScrollAnim();
            releaseRtStaticCache();
        }
        if (tab != 1) {
            releaseHistoryReader();
            deferredHistoryPending = false;
            releaseHistChartCache();
        }
        backValidGlass = false;
        if (searchBox && (tab == 0 || tab == 1)) {
            suppressSearchChange = true;
            SetWindowTextW(searchBox, tab == 0 ? realtimeQuery.c_str() : historyQuery.c_str());
            suppressSearchChange = false;
        }
        setTooltipText(L"");
        if (segHoverGroup > 0) { segHoverGroup = -1; segHoverIdx = -1; }
        if (segDownGroup > 0) { segDownGroup = -1; segDownIdx = -1; segDragging = false; segDragHoverIdx = -1; }
        layout();
        if (tab == 0) {
            rebuildRealtimeRows();
        } else if (tab == 1) {
            requestPersistFlush(false);
            if (hwnd) {
                deferredHistoryPending = true;
                PostMessageW(hwnd, deferredHistoryEvent, 0, 0);
            } else {
                getHistory(false);
            }
        }
        triggerSegAnim(0);
        if (hwnd) RedrawWindow(hwnd, nullptr, nullptr, RDW_INVALIDATE | RDW_ALLCHILDREN);
    }

    void paintHeader(const Surface& s, int W) {
        if (!s.intersects(0, 0, W + 2, headerHeight() + 2)) return;
        const auto& T = s.T();
        if (!s.skipStaticCards) {
            if (s.glass) {
                // Let live DWM Acrylic flow seamlessly into the header with just a delicate specular divider.
                if (s.gfx) {
                    Gdiplus::Pen sep(gdipColor(T.glassSpecTopCol, T.isDark ? 24 : 155), std::max(1.f, s.scale));
                    s.gfx->DrawLine(&sep, 0.f, float(headerHeight() - 1) * s.scale, float(W + 2) * s.scale, float(headerHeight() - 1) * s.scale);
                }
            } else {
                s.fill(0, 0, W + 2, headerHeight(), T.cardBg);
                s.line(0, headerHeight() - 1, W + 2, headerHeight() - 1, T.borderCol);
            }
        }
        const std::wstring verStr = L"v" FLOWSCOPE_VERSION_WSTR;
        if (cachedMetricsDpi != dpi) {
            cachedMetricsDpi = dpi;
            cachedBrandW = std::max(92, s.measure(brandFont, L"FlowScope") + 6);
            cachedVerW = std::max(54, s.measure(pillFont, verStr) + 18);
            cachedAdminW = std::max(52, s.measure(pillFont, L"管理员") + 18);
        }
        if (s.intersects(12, 10, 48 + cachedBrandW + cachedVerW + cachedAdminW + 16, 36)) {
            s.drawEmblem(14, 13, 28);
            s.txt(brandFont, T.inkPrimary, L"FlowScope", 48, 15, cachedBrandW, 24);
            const int verX = 48 + cachedBrandW + 4;
            s.pill(pillFont, verStr, verX, 17, cachedVerW, 20, T.softBg, T.borderCol, T.inkMuted, 9.f);
            if (isAdmin) {
                s.pill(pillFont, L"管理员", verX + cachedVerW + 4, 17, cachedAdminW, 20, T.emeraldBg, T.emeraldBorder, T.emeraldText, 9.f);
            }
        }

        const auto navG = buildSegGroupLayout(0, W);
        if (s.intersects(navG.trackX - 12, navG.trackY - 10, navG.trackW + 24, navG.trackH + 20)) {
            paintSegmentedBar(s, 0, W);
        }

        // Hairline divider separating quick pills from integrated window controls
        if (s.gfx && s.intersects(W - 124, 8, 124, 40)) {
            const float sc = s.scale;
            if (s.glass) {
                Gdiplus::Pen divPen(gdipColor(T.isDark ? RGB(255, 255, 255) : RGB(15, 23, 42), T.isDark ? 36 : 30), std::max(1.f, sc));
                s.gfx->DrawLine(&divPen, float(W - 118) * sc, 17.f * sc, float(W - 118) * sc, 37.f * sc);
            } else {
                s.line(W - 118, 17, W - 118, 37, T.borderCol);
            }

            const bool zoomed = hwnd && IsZoomed(hwnd);
            const float pillR = s.glass ? 8.f : 6.f;
            for (int i = 0; i < 3; ++i) {
                const RECT r = captionBtnRect(i, W);
                const float bx = float(r.left);
                const float by = float(r.top);
                const float bw = float(r.right - r.left);
                const float bh = float(r.bottom - r.top);
                const bool isHov = (capHover == i) && (capDown < 0 || capDown == i);
                const bool isDown = (capDown == i && capHover == i);

                if (isHov || isDown) {
                    if (i == 2) {
                        const COLORREF bg = isDown ? RGB(196, 14, 30) : RGB(232, 17, 35);
                        const BYTE a = s.glass ? (isDown ? 240 : 220) : 255;
                        s.round(bx, by, bw, bh, bg, bg, pillR, a, 0.f, 0);
                    } else {
                        const COLORREF bg = T.isDark ? RGB(255, 255, 255) : RGB(15, 23, 42);
                        const BYTE a = T.isDark ? (isDown ? 46 : 28) : (isDown ? 36 : 20);
                        s.round(bx, by, bw, bh, bg, bg, pillR, a, 0.f, 0);
                    }
                }

                const COLORREF icoCol = (i == 2 && (isHov || isDown))
                    ? RGB(255, 255, 255)
                    : ((isHov || isDown) ? T.inkPrimary : T.inkSecondary);
                Gdiplus::Pen pen(gdipColor(icoCol, 255), std::max(1.25f, 1.35f * sc));
                pen.SetStartCap(Gdiplus::LineCapRound);
                pen.SetEndCap(Gdiplus::LineCapRound);
                pen.SetLineJoin(Gdiplus::LineJoinRound);

                const float cx = (bx + bw * 0.5f) * sc;
                const float cy = (by + bh * 0.5f) * sc;
                if (i == 0) {
                    const float hw = 5.0f * sc;
                    s.gfx->DrawLine(&pen, cx - hw, cy, cx + hw, cy);
                } else if (i == 1) {
                    if (!zoomed) {
                        const float sz = 9.0f * sc;
                        Gdiplus::GraphicsPath mp;
                        addRoundRectPath(mp, cx - sz * 0.5f, cy - sz * 0.5f, sz, sz, 1.5f * sc);
                        s.gfx->DrawPath(&pen, &mp);
                    } else {
                        const float fSz = 7.0f * sc;
                        const float off = 2.2f * sc;
                        const float fx = cx - (fSz + off) * 0.5f;
                        const float fy = cy - (fSz + off) * 0.5f + off;
                        Gdiplus::GraphicsPath frontP;
                        addRoundRectPath(frontP, fx, fy, fSz, fSz, 1.3f * sc);
                        s.gfx->DrawPath(&pen, &frontP);

                        const float bx0 = fx + 2.0f * sc;
                        const float by0 = fy - off;
                        const float bx1 = fx + fSz + off;
                        const float by1 = fy + fSz - off;
                        const float br = 1.6f * sc;
                        Gdiplus::GraphicsPath backP;
                        backP.AddLine(bx0, by0, bx1 - br, by0);
                        backP.AddArc(bx1 - br * 2.f, by0, br * 2.f, br * 2.f, 270.f, 90.f);
                        backP.AddLine(bx1, by0 + br, bx1, by1);
                        s.gfx->DrawPath(&pen, &backP);
                    }
                } else {
                    const float half = 4.5f * sc;
                    s.gfx->DrawLine(&pen, cx - half, cy - half, cx + half, cy + half);
                    s.gfx->DrawLine(&pen, cx + half, cy - half, cx - half, cy + half);
                }
            }
        }
    }

    void paintUpdateBanner(const Surface& s, int W) {
        if (!isBannerVisible()) return;
        const auto& T = s.T();
        const int y = headerHeight();
        const int h = bannerHeight();
        s.fillAlpha(0, y, W, h, T.accentTint, s.glass ? 185 : 255);
        s.line(0, y + h - 1, W, y + h - 1, T.accentTintBorder);

        if (updateFlowState == UpdateFlowState::Downloading || updateFlowState == UpdateFlowState::Applying) {
            s.dot(24.f, float(y + h / 2), 4.f, T.accentBlue);
            std::wstring label = updateFlowMessage;
            if (updateFlowState == UpdateFlowState::Downloading && downloadTotalBytes > 0) {
                const int pct = int(std::min<uint64_t>(100, downloadDoneBytes * 100 / downloadTotalBytes));
                label = L"正在下载 v" + updateResult.latestVersion + L" · " +
                    units(double(downloadDoneBytes)) + L" / " + units(double(downloadTotalBytes)) +
                    L" (" + std::to_wstring(pct) + L"%)";
            } else if (updateFlowState == UpdateFlowState::Downloading && downloadDoneBytes > 0) {
                label = L"正在下载 v" + updateResult.latestVersion + L" · 已下载 " + units(double(downloadDoneBytes));
            }
            s.txt(boldFont, T.accentBlue, label, 36, y, W - 310, h);
            const int barX = W - 268;
            const int barW = 134;
            const int barY = y + h / 2 - 4;
            s.round(float(barX), float(barY), float(barW), 8.f, T.progressTrackBg, T.accentTintBorder, 4.f);
            if (downloadTotalBytes > 0) {
                const float ratio = std::clamp(float(downloadDoneBytes) / float(downloadTotalBytes), 0.f, 1.f);
                if (ratio > 0.01f) {
                    s.round(float(barX), float(barY), std::max(8.f, float(barW) * ratio), 8.f, T.accentBlue, T.accentBlue, 4.f, 255, 0.f, 0);
                }
            } else {
                const float segW = 36.f;
                const float pos = float((downloadAnimPhase * 8) % std::max(1, barW - 36));
                s.round(float(barX) + pos, float(barY), segW, 8.f, T.accentBlue, T.accentBlue, 4.f, 255, 0.f, 0);
            }
        } else {
            const int nvW = std::max(56, s.measure(pillFont, L"新版本") + 18);
            s.pill(pillFont, L"新版本", 16, y + 9, nvW, 20, T.accentBlue, T.accentBlue, T.onAccent, 9.f);
            std::wstring info = L"发现 v" + updateResult.latestVersion;
            if (!updateResult.publishedAt.empty()) info += L" · " + updateResult.publishedAt;
            if (!canInAppUpdate()) info += L"（请前往浏览器下载）";
            s.txt(boldFont, T.inkPrimary, info, 24 + nvW, y, std::max(80, W - 250 - nvW), h);
        }
    }

    void invalidateFooter() {
        if (!hwnd || !IsWindowVisible(hwnd) || IsIconic(hwnd)) return;
        RECT crc{};
        GetClientRect(hwnd, &crc);
        const int W = std::max(600, logical(crc.right - crc.left));
        const int H = std::max(440, logical(crc.bottom - crc.top));
        RECT footRc{0, H - footerHeight() - 2, W, H};
        invalidateLogicalRect(footRc, 2);
    }

    std::wstring footerMetricTooltip(int pillIdx) const {
        if (pillIdx == 0) {
            std::wstring tip = L"FlowScope 自身 CPU 占用：" + formatCpuPercent(selfUsage.cpuPercent);
            tip += L"\n系统逻辑核心：" + std::to_wstring(selfUsage.logicalCores) + L" 核";
            if (tab == 0) {
                tip += std::wstring(L"\n用量统计范围：") + rangeLabels[monitorRange];
            } else {
                tip += prefs.retention > 0
                    ? (L"\n历史保留 " + std::to_wstring(prefs.retention) + L" 天")
                    : L"\n历史永久保留";
            }
            return tip;
        }
        if (pillIdx == 1) {
            std::wstring tip;
            if (selfUsage.hasPrivateWorkingSet) {
                tip = L"FlowScope 自身内存占用：" + formatMemSize(selfUsage.privateWorkingSetBytes) + L"（专用工作集）";
                tip += L"\n总工作集：" + formatMemSize(selfUsage.workingSetBytes)
                    + L"  |  专用提交：" + formatMemSize(selfUsage.privateBytes)
                    + L"  |  峰值：" + formatMemSize(selfUsage.peakWorkingSetBytes);
            } else {
                tip = L"FlowScope 自身内存占用：" + formatMemSize(selfUsage.displayMemBytes) + L"（专用提交）";
                tip += L"\n总工作集：" + formatMemSize(selfUsage.workingSetBytes)
                    + L"  |  峰值工作集：" + formatMemSize(selfUsage.peakWorkingSetBytes);
            }
            if (selfUsage.sysTotalMemBytes > 0) {
                const double pct = 100.0 * double(selfUsage.displayMemBytes) / double(selfUsage.sysTotalMemBytes);
                const double sysGb = double(selfUsage.sysTotalMemBytes) / (1024.0 * 1024.0 * 1024.0);
                wchar_t buf[96];
                swprintf(buf, std::size(buf), L"\n占系统物理内存：%.2f%%（共 %.1f GB）", pct, sysGb);
                tip += buf;
            }
            return tip;
        }
        return {};
    }

    void showFooterMetricTooltip(int pillIdx) {
        setTooltipText(footerMetricTooltip(pillIdx), pillIdx == 0 ? &footerCpuRect : &footerMemRect);
    }

    void paintFooter(const Surface& s, int W, int H) {
        const auto& T = s.T();
        const int y = H - footerHeight();
        if (!s.skipStaticCards) {
            if (s.glass) {
                if (s.gfx) {
                    Gdiplus::Pen sep(gdipColor(T.glassSpecTopCol, T.isDark ? 22 : 145), std::max(1.f, s.scale));
                    s.gfx->DrawLine(&sep, 0.f, float(y) * s.scale, float(W) * s.scale, float(y) * s.scale);
                }
            } else {
                s.fill(0, y, W, footerHeight(), T.cardBg);
                s.line(0, y, W, y, T.borderCol);
            }
        }
        footerErrorRect = {};
        footerCpuRect = {};
        footerMemRect = {};

        bool hasDiskErr = false;
        std::wstring diskErrText;
        {
            std::lock_guard<std::mutex> lk(pendingLock);
            hasDiskErr = diskError;
            diskErrText = diskErrorDetail;
        }

        int rightBound = W - 16;
        if (hasDiskErr) {
            const int pillW = 114;
            footerErrorRect = {rightBound - pillW, y + 6, rightBound, y + 26};
            s.pill(pillFont, L"历史写入异常", footerErrorRect.left, footerErrorRect.top,
                   pillW, 20, T.roseBg, T.roseBorder, T.roseText, 9.f);
            rightBound -= pillW + 8;
        }

        // Right-aligned self-process CPU & Memory Liquid Glass micro-capsules with rounded progress bars.
        {
            if (cachedFooterDpi != s.dpi) {
                cachedFooterDpi = s.dpi;
                cachedCpuLblW = s.measure(pillFont, L"CPU");
                cachedMemLblW = s.measure(pillFont, L"内存");
            }
            const int pillH = 22;
            const int pillY = y + (footerHeight() - pillH) / 2;
            const double cpuPct = selfUsage.cpuPercent;
            const uint64_t memBytes = selfUsage.displayMemBytes > 0 ? selfUsage.displayMemBytes : selfUsage.workingSetBytes;
            const double memMB = double(memBytes) / (1024.0 * 1024.0);

            const COLORREF cpuCol = (cpuPct >= 15.0) ? T.roseText
                                  : (cpuPct >= 5.0)  ? T.amberText
                                                     : T.downColor;
            const COLORREF memCol = (memMB >= 256.0) ? T.roseText
                                  : (memMB >= 120.0) ? T.amberText
                                                     : T.emeraldText;
            // Non-linear perceptual fill curves tuned for a lightweight native process.
            const double cpuFill = std::clamp(std::sqrt(std::max(0.0, cpuPct) / 30.0), 0.0, 1.0);
            const double memFill = std::clamp(std::sqrt(std::max(0.0, memMB) / 320.0), 0.0, 1.0);

            const std::wstring cpuText = formatCpuPercent(cpuPct);
            const std::wstring memText = formatMemSize(memBytes);

            auto drawMetricPill = [&](int rx, bool isCpu, const std::wstring& label, int lblW,
                                      const std::wstring& valText, int minValW,
                                      double fillRatio, COLORREF accentCol, bool highlightVal,
                                      bool hovered, RECT& outRect) -> int {
                const int padL = 8, padR = 8;
                const int iconW = 10;
                const int barW = 34;
                const int valW = std::max(minValW, s.measure(smallMonoFont, valText) + 2);
                const int totalW = padL + iconW + 5 + lblW + 6 + barW + 6 + valW + padR;
                const int px0 = rx - totalW;
                outRect = {px0, pillY, rx, pillY + pillH};

                const float radius = float(pillH) * 0.5f;
                if (s.glass) {
                    const BYTE baseA = T.isDark ? (hovered ? 162 : 120) : (hovered ? 212 : 168);
                    const COLORREF fillC = hovered ? T.glassTrackCol : T.glassCardCol;
                    s.glassPanel(float(px0), float(pillY), float(totalW), float(pillH),
                                 fillC, baseA, radius, false, true, true, false);
                    if (hovered) {
                        s.round(float(px0), float(pillY), float(totalW), float(pillH),
                                accentCol, accentCol, radius, 0, 1.f, T.isDark ? 155 : 140);
                    }
                } else {
                    const COLORREF bg = hovered ? T.hoverBg : T.softBg;
                    const COLORREF bd = hovered ? accentCol : T.borderCol;
                    s.round(float(px0), float(pillY), float(totalW), float(pillH),
                            bg, bd, radius, 255, 1.f, 255);
                }

                const float cy = float(pillY) + float(pillH) * 0.5f;
                int curX = px0 + padL;
                if (isCpu) {
                    s.drawCpuGlyph(float(curX) + 5.f, cy, accentCol);
                } else {
                    s.drawMemGlyph(float(curX) + 5.f, cy, accentCol);
                }
                curX += iconW + 5;

                s.txt(pillFont, T.inkMuted, label, curX, pillY, lblW + 2, pillH);
                curX += lblW + 6;

                // Micro rounded progress bar track + luminous gradient fill
                const float barH = 4.5f;
                const float barY = cy - barH * 0.5f;
                const float barR = barH * 0.5f;
                if (s.glass) {
                    s.round(float(curX), barY, float(barW), barH,
                            T.isDark ? RGB(255, 255, 255) : RGB(15, 23, 42),
                            RGB(0, 0, 0), barR, T.isDark ? 30 : 22, 0.f, 0);
                } else {
                    s.round(float(curX), barY, float(barW), barH, T.trackBg, T.borderCol, barR, 255, 0.f, 0);
                }
                const double clamped = std::clamp(fillRatio, 0.0, 1.0);
                if (clamped > 0.005 && s.gfx) {
                    const float fillW = std::clamp(std::max(barH, float(double(barW) * clamped)), barH, float(barW));
                    const float pxBarX = float(curX) * s.scale;
                    const float pxBarY = barY * s.scale;
                    const float pxFillW = fillW * s.scale;
                    const float pxBarH = barH * s.scale;
                    const float pxBarR = barR * s.scale;
                    Gdiplus::GraphicsPath fp;
                    addRoundRectPath(fp, pxBarX, pxBarY, pxFillW, pxBarH, pxBarR);
                    const COLORREF hiCol = lerpColor(accentCol, RGB(255, 255, 255), T.isDark ? 0.28f : 0.20f);
                    Gdiplus::LinearGradientBrush grad(
                        Gdiplus::PointF(pxBarX, pxBarY),
                        Gdiplus::PointF(pxBarX + std::max(1.f, pxFillW), pxBarY),
                        gdipColor(accentCol, 235),
                        gdipColor(hiCol, 248));
                    grad.SetWrapMode(Gdiplus::WrapModeTileFlipXY);
                    s.gfx->FillPath(&grad, &fp);
                }
                curX += barW + 6;

                const COLORREF valCol = highlightVal ? accentCol : T.inkPrimary;
                s.txt(smallMonoFont, valCol, valText, curX, pillY, valW, pillH, DT_RIGHT);
                return px0;
            };

            if (rightBound >= 380) {
                const int memLeft = drawMetricPill(rightBound, false, L"内存", cachedMemLblW, memText, 50,
                                                   memFill, memCol, memMB >= 120.0, footerHoverPill == 1, footerMemRect);
                rightBound = memLeft - 8;
                const int cpuLeft = drawMetricPill(rightBound, true, L"CPU", cachedCpuLblW, cpuText, 34,
                                                   cpuFill, cpuCol, cpuPct >= 5.0, footerHoverPill == 0, footerCpuRect);
                rightBound = cpuLeft - 10;
            }
        }

        const ULONGLONG now = GetTickCount64();
        const int maxNoticeW = std::max(0, rightBound - 150);
        if (tab == 1 && !exportStatusMsg.empty() && now < exportStatusUntil && maxNoticeW >= 64) {
            const bool isErr = exportStatusMsg.find(L"失败") != std::wstring::npos;
            const int ew = std::min({280, maxNoticeW, s.measure(pillFont, exportStatusMsg) + 20});
            s.pill(pillFont, exportStatusMsg, rightBound - ew, y + 6, ew, 20,
                   isErr ? T.roseBg : T.emeraldBg, isErr ? T.roseBorder : T.emeraldBorder,
                   isErr ? T.roseText : T.emeraldText, 9.f);
            rightBound -= ew + 10;
        } else if (tab == 2 && !settingsNotice.empty() && now < settingsNoticeUntil && maxNoticeW >= 64) {
            const int sw = std::min({300, maxNoticeW, s.measure(pillFont, settingsNotice) + 20});
            s.pill(pillFont, settingsNotice, rightBound - sw, y + 6, sw, 20,
                   settingsNoticeError ? T.roseBg : T.emeraldBg,
                   settingsNoticeError ? T.roseBorder : T.emeraldBorder,
                   settingsNoticeError ? T.roseText : T.emeraldText, 9.f);
            rightBound -= sw + 10;
        }

        if (tab == 1) {
            std::wstring sum = L"共 " + std::to_wstring(displayedApps.size()) + L" 个应用 · 上传 " +
                units(double(historyDisplayTotal.up)) + L" · 下载 " +
                units(double(historyDisplayTotal.down)) + L" · 合计 " +
                units(double(historyDisplayTotal.total()));
            if (!trimWideCopy(historyQuery).empty()) sum += L"（已筛选）";
            const int availW = rightBound - 24;
            if (availW > 20) {
                s.txt(metaFont, T.inkSecondary, sum, 16, y, availW, footerHeight());
            }
        } else {
            const int m = globalMode ? 1 : 0;
            const COLORREF dotCol = paused ? T.amberText : (modeLive[m] ? T.emeraldText : T.amberText);
            s.dot(22.f, float(y + footerHeight() / 2), 4.f, dotCol);
            std::wstring statusText = paused ? (L"已暂停刷新 · " + modeStatus[m]) : modeStatus[m];
            if (tab == 0 && !trimWideCopy(realtimeQuery).empty()) {
                statusText += L" · 匹配 " + std::to_wstring(realtimeRows.size()) + L" 项（已筛选）";
            }
            const int availW = rightBound - 42;
            if (availW > 20) {
                s.txt(metaFont, T.inkSecondary, statusText, 34, y, availW, footerHeight());
            }
        }
    }

    void paintInputWell(const Surface& s, int x, int y, int w, int h, float glassRadius, float solidRadius, bool onCard, bool focused) const {
        const auto& T = s.T();
        if (s.glass) {
            // addSheen = false guarantees uniform glass fill matching the inner glass EDIT pixels 1:1.
            const BYTE a = onCard ? glassCardInputAddAlpha(T.isDark) : T.glassCardAlpha;
            s.glassPanel(float(x), float(y), float(w), float(h), T.glassCardCol, a, glassRadius, false, !focused, false);
            if (focused) {
                s.round(float(x), float(y), float(w), float(h), T.accentBlue, T.accentBlue, glassRadius, 0, 1.25f, T.isDark ? 225 : 210);
            }
        } else {
            s.round(float(x), float(y), float(w), float(h), T.cardBg, focused ? T.accentBlue : T.borderCol,
                    solidRadius, 255, focused ? 1.25f : 1.f, 255);
        }
    }

    void paintRealtime(const Surface& s, int W, int H) {
        ensureRealtimeRows();
        const auto& T = s.T();
        const int pad = 16;
        const int top = contentTop();
        const int bot = H - footerHeight() - 10;
        const int m = globalMode ? 1 : 0;

        // Toolbar container backgrounds
        if (s.intersects(pad - 12, top - 10, W - pad * 2 + 24, 52)) {
            paintSegmentedBar(s, 1, W);
            paintSegmentedBar(s, 4, W);
            const int searchX = pad + 208;
            const int searchW = monitorSearchWidth(W);
            if (s.intersects(searchX - 4, top - 4, searchW + 8, 38)) {
                paintInputWell(s, searchX, top + 1, searchW, 30, 15.f, 9.f, false, searchBox && GetFocus() == searchBox);
                s.drawSearchGlyph(float(searchX + 14), float(top + 16), T.inkFaint);
            }
        }

        // Top KPI + Curve strip
        const int stripY = top + 40;
        const int stripH = 122;
        const int leftW = std::clamp((W - pad * 2 - 12) * 44 / 100, 300, 410);
        const int rightX = pad + leftW + 12;
        const int rightW = W - pad - rightX;

        const double sec = lastSeconds[m] > 0.05 ? lastSeconds[m] : 0.85;

        // Left: 2 KPI cards stacked
        if (s.intersects(pad - 4, stripY - 4, leftW + 8, stripH + 8)) {
            const double downRate = double(liveBytes[m].down) / sec;
            const double upRate = double(liveBytes[m].up) / sec;
            const int cardH = (stripH - 8) / 2;
            if (!s.skipStaticCards) s.card(pad, stripY, leftW, cardH, 10.f);
            const int halfL = (leftW - 24) / 2;
            s.dot(float(pad + 14), float(stripY + 17), 3.5f, T.downColor);
            s.txt(metaFont, T.inkMuted, L"实时下载", pad + 22, stripY + 8, halfL - 16, 18);
            s.txt(kpiFont, T.downColor, units(downRate, true), pad + 12, stripY + 25, halfL, 26);

            s.line(pad + leftW / 2, stripY + 12, pad + leftW / 2, stripY + cardH - 12, T.dividerCol);
            const int upX = pad + leftW / 2 + 12;
            s.dot(float(upX + 4), float(stripY + 17), 3.5f, T.upColor);
            s.txt(metaFont, T.inkMuted, L"实时上传", upX + 12, stripY + 8, halfL - 16, 18);
            s.txt(kpiFont, T.upColor, units(upRate, true), upX, stripY + 25, halfL, 26);

            const int c2Y = stripY + cardH + 8;
            if (!s.skipStaticCards) s.card(pad, c2Y, leftW, stripH - cardH - 8, 10.f);
            const int thirdW = (leftW - 24) / 3;
            const Bytes total = monitorRange ? rangeTotal : todayTotals[m];
            s.txt(metaFont, T.inkMuted, L"上传", pad + 12, c2Y + 8, thirdW, 16);
            s.txt(numFont, T.inkPrimary, units(double(total.up)), pad + 12, c2Y + 26, thirdW, 22);
            s.txt(metaFont, T.inkMuted, L"下载", pad + 12 + thirdW, c2Y + 8, thirdW, 16);
            s.txt(numFont, T.inkPrimary, units(double(total.down)), pad + 12 + thirdW, c2Y + 26, thirdW, 22);
            const bool showProxy = m == 0 && monitorRange == 0;
            const wchar_t* thirdTitle = showProxy ? (todayProxy.partial ? L"代理（部分）" : L"代理") : L"合计";
            const uint64_t thirdVal = showProxy ? todayProxy.bytes.total() : total.total();
            s.txt(metaFont, T.inkMuted, thirdTitle, pad + 12 + thirdW * 2, c2Y + 8, thirdW, 16);
            s.txt(numFont, T.accentBlue, units(double(thirdVal)), pad + 12 + thirdW * 2, c2Y + 26, thirdW, 22);
        }

        // Right: Realtime Speed Trend Card (with offscreen cached curve bitmap)
        if (s.intersects(rightX - 4, stripY - 4, rightW + 8, stripH + 8)) {
            if (!s.skipStaticCards) s.card(rightX, stripY, rightW, stripH, 12.f);
            if (shownCurveMode != m) pinnedSample = -1;
            if (pinnedSample < 0 && (shownCurveMode != m || shownCurveSeq != rateHistorySeq[m])) {
                shownCurve = rateHistory[m];
                shownCurveSeq = rateHistorySeq[m];
                shownCurveMode = m;
            }
            double peak = 1024.0;
            for (const auto& r : shownCurve) peak = std::max({peak, r.down, r.up});
            const double scaleTop = niceBytesScale(uint64_t(std::ceil(peak)));
            const bool pinned = pinnedSample >= 0 && pinnedSample < int(shownCurve.size());
            const int preview = pinned ? pinnedSample : hoverSlot - (70 - int(shownCurve.size()));
            const bool hasPreview = preview >= 0 && preview < int(shownCurve.size());
            const int pLeft = rightX + 14, pRight = rightX + rightW - 14;
            if (hasPreview) {
                const auto& point = shownCurve[size_t(preview)];
                const auto& local = point.detail->local;
                wchar_t when[32];
                swprintf(when, std::size(when), L"%ls %02u:%02u:%02u", pinned ? L"回看" : L"采样", local.wHour, local.wMinute, local.wSecond);
                const std::wstring down = L"↓ " + units(point.down, true);
                const std::wstring up = L"↑ " + units(point.up, true);
                const wchar_t* action = pinned ? L"点击返回实时" : L"点击固定";
                const int timeW = s.measure(boldFont, when) + 2;
                const int downW = s.measure(monoFont, down) + 2;
                const int upW = s.measure(monoFont, up) + 2;
                const int actionW = s.measure(metaFont, action) + 2;
                const int freeW = pRight - pLeft - timeW - downW - upW;
                const int gap = std::clamp((freeW - actionW) / 3, 4, 14);
                const int downX = pLeft + timeW + gap;
                const int upX = downX + downW + gap;
                const int actionX = upX + upW + gap;
                if (pRight - actionX < actionW) action = pinned ? L"返回实时" : L"固定";
                s.txt(boldFont, T.inkPrimary, when, pLeft, stripY + 8, timeW, 20);
                s.txt(monoFont, T.downColor, down, downX, stripY + 8, downW, 20);
                s.txt(monoFont, T.upColor, up, upX, stripY + 8, upW, 20);
                s.txt(metaFont, T.inkMuted, action, actionX, stripY + 8, pRight - actionX, 20, DT_RIGHT);
            } else {
                s.txt(boldFont, T.inkPrimary, L"实时速率趋势", rightX + 14, stripY + 8, 92, 20);
                s.txt(metaFont, T.inkMuted, L"悬浮预览", rightX + 105, stripY + 8, 94, 20);
                s.txt(metaFont, T.inkFaint, units(scaleTop, true), rightX + rightW - 114, stripY + 9, 100, 18, DT_RIGHT);
            }
            const int pTop = stripY + 32, pBot = stripY + stripH - 10;
            samplePlot = {pLeft, pTop, pRight + 1, pBot + 1};
            const int plotW = pRight - pLeft;
            const int plotH = pBot - pTop;
            if (s.gfx && !shownCurve.empty() && plotW > 4 && plotH > 4) {
                const int padL = 8;
                const int bmpW = s.px(plotW + padL * 2);
                const int bmpH = s.px(plotH + padL * 2);
                const bool cacheHit = rtCurveValid && rtCurveBmp &&
                                      rtCurveMode == m && rtCurveSeq == shownCurveSeq &&
                                      rtCurveW == bmpW && rtCurveH == bmpH &&
                                      rtCurveDark == T.isDark && rtCurveGlass == s.glass;
                if (!cacheHit && bmpW > 0 && bmpH > 0) {
                    if (!rtCurveBmp || rtCurveW != bmpW || rtCurveH != bmpH) {
                        rtCurveBmp = std::make_unique<Gdiplus::Bitmap>(bmpW, bmpH, PixelFormat32bppPARGB);
                    }
                    if (rtCurveBmp && rtCurveBmp->GetLastStatus() == Gdiplus::Ok) {
                        Gdiplus::Graphics cg(rtCurveBmp.get());
                        cg.SetCompositingMode(Gdiplus::CompositingModeSourceCopy);
                        cg.Clear(Gdiplus::Color(0, 0, 0, 0));
                        cg.SetCompositingMode(Gdiplus::CompositingModeSourceOver);
                        cg.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
                        cg.SetPixelOffsetMode(Gdiplus::PixelOffsetModeHighQuality);
                        Surface cs{s.dc, &cg, s.pal, s.dpi, s.scale, s.glass, s.textCache};
                        drawTrafficCurves(cs, shownCurve, padL, padL, padL + plotW, padL + plotH, scaleTop);
                        rtCurveMode = m;
                        rtCurveSeq = shownCurveSeq;
                        rtCurveW = bmpW;
                        rtCurveH = bmpH;
                        rtCurveDark = T.isDark;
                        rtCurveGlass = s.glass;
                        rtCurveValid = true;
                    }
                }
                if (rtCurveValid && rtCurveBmp) {
                    const Gdiplus::InterpolationMode prevInterp = s.gfx->GetInterpolationMode();
                    s.gfx->SetInterpolationMode(Gdiplus::InterpolationModeNearestNeighbor);
                    s.gfx->DrawImage(rtCurveBmp.get(), s.px(pLeft - padL), s.px(pTop - padL));
                    s.gfx->SetInterpolationMode(prevInterp);
                } else {
                    drawTrafficCurves(s, shownCurve, pLeft, pTop, pRight, pBot, scaleTop);
                }
            }
            if (hasPreview) {
                const auto& sample = *shownCurve[size_t(preview)].detail;
                const int marker = pLeft + MulDiv(plotW, 70 - int(shownCurve.size()) + preview, 69);
                s.line(marker, pTop, marker, pBot, T.accentBlue);
                const int boxW = std::min(235, plotW / 2 - 4);
                const int boxX = marker < pLeft + plotW/2 ? pRight - boxW : pLeft;
                const int boxH = 10 + 20 * std::max(1, int(sample.top.size()));
                s.round(float(boxX), float(pTop+3), float(boxW), float(boxH), T.cardBg, T.borderCol, 8.f);
                if (sample.top.empty()) s.txt(metaFont, T.inkMuted, sample.live ? L"该采样无流量" : L"采集源不可用", boxX+8,pTop+6,boxW-16,20);
                for (size_t rank=0; rank<sample.top.size(); ++rank) {
                    const auto& [path, bytes] = sample.top[rank];
                    const int y = pTop + 7 + int(rank)*20;
                    s.txt(metaFont,T.inkPrimary,formatAppName(path),boxX+8,y,boxW-90,18);
                    s.txt(smallMonoFont,T.inkSecondary,units(double(bytes.total())/sample.seconds,true),boxX+boxW-82,y,74,18,DT_RIGHT);
                }
            }
        }

        // Realtime Table Card (always update layout rects so hit-testing stays current even when culled)
        const int tblTop = stripY + stripH + 10;
        const int tblH = std::max(120, bot - tblTop);
        rtTableRect = {pad, tblTop, W - pad, tblTop + tblH};

        const int headH = 30;
        const int innerL = rtTableRect.left + 12;
        const int scrollW = 12;
        const int innerR = rtTableRect.right - scrollW - 8;
        const int totalW = std::max(300, innerR - innerL);
        const int c4W = std::max(86, totalW * 16 / 100);
        const int c3W = std::max(82, totalW * 15 / 100);
        const int c2W = std::max(82, totalW * 15 / 100);
        const int c1W = std::max(118, totalW * 20 / 100);
        const int c0W = std::max(140, totalW - c1W - c2W - c3W - c4W);
        const int colX[6]{innerL, innerL + c0W, innerL + c0W + c1W, innerL + c0W + c1W + c2W, innerL + c0W + c1W + c2W + c3W, innerR};
        for (int i = 0; i < 5; ++i) {
            rtColRects[i] = {colX[i], rtTableRect.top + 1, colX[i + 1], rtTableRect.top + headH};
        }

        rtRowH = 34;
        rtListRect = {rtTableRect.left + 1, rtTableRect.top + headH + 1, innerR, rtTableRect.bottom - 2};
        const int listH = std::max(rtRowH, int(rtListRect.bottom - rtListRect.top));
        clampRtScroll();

        rtScrollTrackRect = {};
        rtScrollThumbRect = {};
        if (rtMaxScrollPx > 0) {
            rtScrollTrackRect = {rtTableRect.right - scrollW - 3, rtListRect.top + 4, rtTableRect.right - 4, rtListRect.bottom - 4};
            const int trackH = std::max(24, int(rtScrollTrackRect.bottom - rtScrollTrackRect.top));
            const int totalContentH = std::max(listH, int(realtimeRows.size()) * rtRowH);
            const int thumbH = std::max(28, int(int64_t(trackH) * int64_t(listH) / int64_t(totalContentH)));
            const float scrollFrac = std::clamp(rtScrollPx / float(std::max(1, rtMaxScrollPx)), 0.f, 1.f);
            const int thumbY = rtScrollTrackRect.top + int(std::lround(float(trackH - thumbH) * scrollFrac));
            rtScrollThumbRect = {rtScrollTrackRect.left + 1, thumbY, rtScrollTrackRect.right - 1, thumbY + thumbH};
        }

        if (!s.intersects(rtTableRect.left - 4, rtTableRect.top - 4, (rtTableRect.right - rtTableRect.left) + 8, tblH + 8)) {
            return;
        }

        if (!s.skipStaticCards) {
            s.card(rtTableRect.left, rtTableRect.top, rtTableRect.right - rtTableRect.left, tblH, 12.f);
        }

        if (s.intersects(rtTableRect.left, rtTableRect.top, rtTableRect.right - rtTableRect.left, headH + 4)) {
            if (!s.skipStaticCards) {
                if (s.glass && s.gfx) {
                    Gdiplus::GraphicsPath hp;
                    const float sc = s.scale;
                    addTopRoundRectPath(hp, float(rtTableRect.left + 1) * sc, float(rtTableRect.top + 1) * sc,
                                        float(rtTableRect.right - rtTableRect.left - 2) * sc, float(headH) * sc, 11.f * sc);
                    Gdiplus::SolidBrush hb(gdipColor(T.glassSoftCol, T.glassSoftAlpha));
                    s.gfx->FillPath(&hb, &hp);
                } else {
                    s.fill(rtTableRect.left + 1, rtTableRect.top + 1, (rtTableRect.right - rtTableRect.left) - 2, headH, T.tableHeadBg);
                }
                s.line(rtTableRect.left + 1, rtTableRect.top + headH, rtTableRect.right - 1, rtTableRect.top + headH, T.borderCol);
            }

            static const wchar_t* colNames[5]{L"应用", L"实时速率", L"上传", L"下载", L"合计"};
            for (int i = 0; i < 5; ++i) {
                std::wstring label = colNames[i];
                if (i == sortCol) label += sortDesc ? L" ▾" : L" ▴";
                s.txt(headerFont, i == sortCol ? T.accentBlue : T.inkMuted, label,
                      colX[i] + 4, rtTableRect.top + 1, colX[i + 1] - colX[i] - 8, headH,
                      i == 0 ? DT_LEFT : DT_RIGHT);
            }
        }

        if (realtimeRows.empty()) {
            const std::wstring emptyMsg = !trimWideCopy(realtimeQuery).empty()
                ? L"没有匹配当前搜索条件的应用"
                : (modeLive[m] ? L"等待网络流量…" : modeStatus[m]);
            s.txt(metaFont, T.inkMuted, emptyMsg, rtListRect.left, rtListRect.top,
                  rtListRect.right - rtListRect.left, listH, DT_CENTER);
        } else {
            uint64_t maxAppBytes = 1;
            for (const auto& r : realtimeRows) maxAppBytes = std::max(maxAppBytes, r.total.total());
            const int clipSaved = SaveDC(s.dc);
            const RECT listClipPx{
                s.px(int(rtListRect.left)), s.px(int(rtListRect.top)),
                s.px(int(rtListRect.right)), s.px(int(rtListRect.bottom))
            };
            IntersectClipRect(s.dc, listClipPx.left, listClipPx.top, listClipPx.right, listClipPx.bottom);
            const Gdiplus::GraphicsState listClipSt = s.gfx->Save();
            s.gfx->SetClip(Gdiplus::Rect(listClipPx.left, listClipPx.top,
                                         listClipPx.right - listClipPx.left,
                                         listClipPx.bottom - listClipPx.top),
                           Gdiplus::CombineModeIntersect);
            const RECT prevClipPx = s.clipPx;
            s.clipPx = {
                std::max(prevClipPx.left, listClipPx.left),
                std::max(prevClipPx.top, listClipPx.top),
                std::min(prevClipPx.right, listClipPx.right),
                std::min(prevClipPx.bottom, listClipPx.bottom)
            };
            const int visTop = std::max(int(rtListRect.top), int(s.dirtyLogical.top));
            const int visBot = std::min(int(rtListRect.bottom), int(s.dirtyLogical.bottom));
            const int rowCount = int(realtimeRows.size());
            const int scrollIntPx = int(std::lround(rtScrollPx));
            const int iStart = rankAnimRunning
                ? 0
                : std::clamp((visTop - int(rtListRect.top) + scrollIntPx) / std::max(1, rtRowH) - 1, 0, rowCount);
            const int iEnd = rankAnimRunning
                ? rowCount
                : std::clamp((visBot - int(rtListRect.top) + scrollIntPx) / std::max(1, rtRowH) + 2, 0, rowCount);
            for (int i = iStart; i < iEnd; ++i) {
                const auto& row = realtimeRows[size_t(i)];
                float animPos = float(i), animShare = -1.f, animFade = 1.f;
                if (rankAnimRunning) {
                    if (auto ia = rtAnim.find(row.path); ia != rtAnim.end()) {
                        animPos = ia->second.pos;
                        animShare = ia->second.share;
                        animFade = ia->second.fade;
                    }
                }
                const int ry = rankAnimRunning
                    ? (rtListRect.top + int(std::lround(animPos * float(rtRowH) - rtScrollPx)))
                    : (rtListRect.top + i * rtRowH - scrollIntPx);
                if (ry + rtRowH <= visTop || ry >= visBot) continue;
                const bool isSel = (i == rtSelectedRow);
                const bool isHov = (i == rtHoverRow);
                COLORREF bg = isSel ? T.accentTint : (isHov ? T.hoverBg : ((i & 1) ? T.stripeBg : T.cardBg));
                if (s.glass) {
                    if (isSel) s.fillAlpha(rtTableRect.left + 2, ry, (rtTableRect.right - rtTableRect.left) - 4, rtRowH, T.accentTint, T.isDark ? 155 : 175);
                    else if (isHov) s.fillAlpha(rtTableRect.left + 2, ry, (rtTableRect.right - rtTableRect.left) - 4, rtRowH, T.hoverBg, T.isDark ? 100 : 120);
                    else if (i & 1) s.fillAlpha(rtTableRect.left + 2, ry, (rtTableRect.right - rtTableRect.left) - 4, rtRowH, T.stripeBg, T.isDark ? 42 : 52);
                } else {
                    s.fill(rtTableRect.left + 1, ry, (rtTableRect.right - rtTableRect.left) - 2, rtRowH, bg);
                }
                if (isSel) s.round(float(rtTableRect.left + 3), float(ry + 5), 3.f, float(rtRowH - 10), T.accentBlue, T.accentBlue, 1.5f, 255, 0.f, 0);
                s.line(rtTableRect.left + 12, ry + rtRowH - 1, innerR, ry + rtRowH - 1, T.dividerCol);

                if (iconList) {
                    const int ic = appIcon(row.path);
                    if (s.gfx) {
                        rtIconCache.draw(s.gfx, iconList, ic, s.px(colX[0] + 4), s.px(ry + (rtRowH - 16) / 2), s.px(16));
                    } else {
                        ImageList_DrawEx(iconList, ic, s.dc, s.px(colX[0] + 4), s.px(ry + (rtRowH - 16) / 2),
                                         s.px(16), s.px(16), CLR_NONE, CLR_NONE, ILD_TRANSPARENT);
                    }
                }
                s.txt(boldFont, T.inkPrimary, row.name, colX[0] + 26, ry, c0W - 30, rtRowH);

                const double rDown = double(row.now.down) / sec;
                const double rUp = double(row.now.up) / sec;
                std::wstring speedStr = L"—";
                COLORREF speedCol = T.inkFaint;
                const bool both = rDown > 0.0 && rUp > 0.0;
                std::wstring speedStr2;
                if (both) {
                    speedStr = L"↓ " + units(rDown, true);
                    speedStr2 = L"↑ " + units(rUp, true);
                    speedCol = T.downColor;
                } else if (row.now.total() > 0) {
                    if (rDown >= rUp) {
                        speedStr = L"↓ " + units(rDown, true);
                        speedCol = T.downColor;
                    } else {
                        speedStr = L"↑ " + units(rUp, true);
                        speedCol = T.upColor;
                    }
                }
                if (both) {
                    s.txt(metaFont, speedCol, speedStr, colX[1] + 4, ry + 1, c1W - 8, rtRowH / 2 - 1, DT_RIGHT);
                    s.txt(metaFont, T.upColor, speedStr2, colX[1] + 4, ry + rtRowH / 2 - 2, c1W - 8, rtRowH / 2 - 1, DT_RIGHT);
                } else {
                    s.txt(monoFont, speedCol, speedStr, colX[1] + 4, ry, c1W - 8, rtRowH, DT_RIGHT);
                }
                s.txt(monoFont, T.inkSecondary, units(double(row.total.up)), colX[2] + 4, ry, c2W - 8, rtRowH, DT_RIGHT);
                s.txt(monoFont, T.inkSecondary, units(double(row.total.down)), colX[3] + 4, ry, c3W - 8, rtRowH, DT_RIGHT);

                // Sniffnet-style dual-color split usage bar (cyan download + orange upload) without expensive per-row SetClip
                const float share = animShare >= 0.f ? animShare : float(double(row.total.total()) / double(maxAppBytes));
                const float trackW = float(std::max(20, c4W - 10));
                const float barX = float(colX[4] + c4W - 4) - trackW;
                const float barY = float(ry + rtRowH - 8);
                const float barH = 5.5f;
                const float barW = trackW * std::clamp(share, 0.f, 1.f);
                s.round(barX, barY, trackW, barH, T.strongBorder, T.strongBorder, barH * 0.5f,
                        T.isDark ? 48 : 34, 0.f, 0);
                if (barW > 2.f && s.gfx) {
                    const uint64_t rowTot = std::max<uint64_t>(1, row.total.total());
                    const float downFrac = std::clamp(float(double(row.total.down) / double(rowTot)), 0.f, 1.f);
                    const float sc = s.scale;
                    const float fillX = barX + (trackW - barW);
                    const float downW = barW * downFrac;
                    const float upW = barW - downW;
                    const float barR = barH * 0.5f;
                    const BYTE barA = T.isDark ? 225 : 210;
                    if (upW <= 0.3f) {
                        s.round(fillX, barY, barW, barH, T.downColor, T.downColor, barR, barA, 0.f, 0);
                    } else if (downW <= 0.3f) {
                        s.round(fillX, barY, barW, barH, T.upColor, T.upColor, barR, barA, 0.f, 0);
                    } else if (downW >= barR && upW >= barR) {
                        Gdiplus::GraphicsPath dp, up;
                        addLeftRoundRectPath(dp, fillX * sc, barY * sc, downW * sc, barH * sc, barR * sc);
                        addRightRoundRectPath(up, (fillX + downW) * sc, barY * sc, upW * sc, barH * sc, barR * sc);
                        Gdiplus::SolidBrush db(gdipColor(T.downColor, barA));
                        Gdiplus::SolidBrush ub(gdipColor(T.upColor, barA));
                        s.gfx->FillPath(&db, &dp);
                        s.gfx->FillPath(&ub, &up);
                    } else {
                        Gdiplus::GraphicsPath clipP;
                        addRoundRectPath(clipP, fillX * sc, barY * sc, barW * sc, barH * sc, barR * sc);
                        Gdiplus::GraphicsState bst = s.gfx->Save();
                        s.gfx->SetClip(&clipP, Gdiplus::CombineModeIntersect);
                        Gdiplus::SolidBrush db(gdipColor(T.downColor, barA));
                        Gdiplus::SolidBrush ub(gdipColor(T.upColor, barA));
                        s.gfx->FillRectangle(&db, fillX * sc, barY * sc, downW * sc, barH * sc);
                        s.gfx->FillRectangle(&ub, (fillX + downW) * sc, barY * sc, upW * sc, barH * sc);
                        s.gfx->Restore(bst);
                    }
                }
                s.txt(boldFont, T.inkPrimary, units(double(row.total.total())), colX[4] + 4, ry, c4W - 8, rtRowH - 6, DT_RIGHT);
                if (animFade < 1.f && !s.glass) {
                    s.round(float(rtTableRect.left + 1), float(ry), float(rtTableRect.right - rtTableRect.left - 2), float(rtRowH),
                            bg, bg, 0.f, BYTE(std::clamp((1.f - animFade) * 255.f, 0.f, 255.f)), 0.f, 0);
                }
            }
            s.clipPx = prevClipPx;
            s.gfx->Restore(listClipSt);
            RestoreDC(s.dc, clipSaved);
        }

        // Interactive vertical scrollbar
        if (rtMaxScrollPx > 0) {
            const int trackH = std::max(24, int(rtScrollTrackRect.bottom - rtScrollTrackRect.top));
            const int thumbH = std::max(28, int(rtScrollThumbRect.bottom - rtScrollThumbRect.top));
            s.round(float(rtScrollTrackRect.left + 2), float(rtScrollTrackRect.top), 5.f, float(trackH),
                    T.trackBg, T.trackBg, 2.5f, 255, 0.f, 0);
            s.round(float(rtScrollThumbRect.left + 1), float(rtScrollThumbRect.top), 7.f, float(thumbH),
                    rtDraggingScroll ? T.accentBlue : T.strongBorder, rtDraggingScroll ? T.accentBlue : T.strongBorder,
                    3.5f, 255, 0.f, 0);
        }
    }

    void paintHistoryChart(const Surface& s, int x, int y, int w, int h) {
        const auto& T = s.T();
        chartPlotRect = {};
        chartLegendRects.clear();

        auto renderChartBase = [&](const Surface& cs, int bx, int by,
                                   RECT& outPlot, std::vector<RECT>& outLegends, double& outScale) {
            outPlot = {};
            outLegends.clear();
            outScale = 1.0;
            cs.card(bx, by, w, h, 10.f);

            const std::wstring title = chartModel.singleDayComparison
                ? L"单日应用流量对比"
                : (historyView == 1 ? L"应用流量趋势折线图" : L"应用流量堆叠柱状图");
            cs.txt(boldFont, T.inkPrimary, title, bx + 14, by + 10, 170, 22);
            int badgeX = bx + 18 + cs.measure(boldFont, title);
            if (!chartModel.apps.empty()) {
                const std::wstring topLbl = L"Top " + std::to_wstring(chartModel.apps.size()) +
                    L" / 共 " + std::to_wstring(chartModel.totalAppCount) + L" 项";
                const int bw = cs.measure(pillFont, topLbl) + 16;
                cs.pill(pillFont, topLbl, badgeX, by + 11, bw, 20, T.softBg, T.borderCol, T.inkMuted, 9.f);
                badgeX += bw + 8;
            }
            if (!chartModel.aggregationCaption.empty()) {
                const int cw = cs.measure(pillFont, chartModel.aggregationCaption) + 16;
                cs.pill(pillFont, chartModel.aggregationCaption, badgeX, by + 11, cw, 20,
                        T.accentTint, T.accentTintBorder, T.accentBlue, 9.f);
            }

            if (chartModel.apps.empty() || (!chartModel.singleDayComparison && chartModel.buckets.empty())) {
                cs.txt(metaFont, T.inkMuted, L"当前时间范围内暂无可视化数据", bx, by + 36, w, h - 44, DT_CENTER);
                return;
            }

            // Interactive Legend strip
            int lx = bx + 14;
            int ly = by + 37;
            const int maxLx = bx + w - 14;
            outLegends.reserve(chartModel.apps.size());
            for (size_t i = 0; i < chartModel.apps.size(); ++i) {
                const auto& app = chartModel.apps[i];
                const int itemW = std::min(148, cs.measure(metaFont, app.name) + 24);
                if (lx + itemW > maxLx && lx > bx + 14) {
                    lx = bx + 14;
                    ly += 22;
                }
                RECT lr{lx, ly, lx + itemW, ly + 19};
                outLegends.push_back(lr);
                const bool active = (chartHoverLegend < 0 || chartHoverLegend == int(i));
                const COLORREF col = T.chartPalette[app.colorIndex % 10];
                if (chartHoverLegend == int(i)) {
                    cs.round(float(lr.left), float(lr.top), float(itemW), 19.f, T.accentTint, T.accentTintBorder, 6.f);
                }
                cs.dot(float(lx + 8), float(ly + 9.5f), 4.f, col, active ? 255 : 70);
                cs.txt(metaFont, active ? T.inkPrimary : T.inkFaint, app.name, lx + 16, ly, itemW - 20, 19);
                lx += itemW + 6;
            }

            const int pLeft = bx + 64;
            const int pRight = bx + w - 18;
            const int pTop = ly + 28;
            const int pBot = by + h - 28;
            if (pRight <= pLeft + 40 || pBot <= pTop + 40) return;
            outPlot = {pLeft, pTop, pRight, pBot};
            const int pW = pRight - pLeft;
            const int pH = pBot - pTop;

            uint64_t peak = 1;
            if (chartModel.singleDayComparison) {
                for (const auto& a : chartModel.apps) peak = std::max(peak, a.total.total());
            } else if (historyView == 1) {
                for (const auto& b : chartModel.buckets) {
                    for (size_t ai = 0; ai < b.perApp.size(); ++ai) {
                        if (chartHoverLegend >= 0 && chartHoverLegend != int(ai)) continue;
                        peak = std::max(peak, b.perApp[ai].total());
                    }
                }
            } else {
                for (const auto& b : chartModel.buckets) {
                    uint64_t sum = 0;
                    for (size_t ai = 0; ai < b.perApp.size(); ++ai) {
                        if (chartHoverLegend >= 0 && chartHoverLegend != int(ai)) continue;
                        sum += b.perApp[ai].total();
                    }
                    peak = std::max(peak, sum);
                }
            }
            const double maxScale = niceBytesScale(peak);
            outScale = maxScale;

            // Gridlines & Y labels
            for (int g = 0; g <= 4; ++g) {
                const int gy = pTop + pH * g / 4;
                cs.line(pLeft, gy, pRight, gy, g == 4 ? T.borderCol : T.dividerCol);
                const double val = maxScale * double(4 - g) / 4.0;
                cs.txt(metaFont, T.inkFaint, units(val), bx + 6, gy - 8, 52, 16, DT_RIGHT);
            }

            const float sc = cs.scale;
            if (chartModel.singleDayComparison) {
                const int N = int(chartModel.apps.size());
                const float slotW = float(pW) / float(std::max(1, N));
                const float barW = std::clamp(slotW * 0.68f, 1.5f, 34.f);
                for (int i = 0; i < N; ++i) {
                    const auto& app = chartModel.apps[size_t(i)];
                    const float cx = float(pLeft) + slotW * (float(i) + 0.5f);
                    const float frac = float(std::clamp(double(app.total.total()) / maxScale, 0.0, 1.0));
                    const float bh = std::max(frac > 0.f ? 2.f : 0.f, float(pH) * frac);
                    const bool dim = (chartHoverLegend >= 0 && chartHoverLegend != i);
                    if (bh > 0.f && cs.gfx) {
                        Gdiplus::GraphicsPath bp;
                        addTopRoundRectPath(bp, (cx - barW * 0.5f) * sc, (float(pBot) - bh) * sc,
                                            barW * sc, bh * sc, std::min(5.f, barW * 0.4f) * sc);
                        Gdiplus::SolidBrush br(gdipColor(T.chartPalette[app.colorIndex % 10], dim ? 65 : 235));
                        cs.gfx->FillPath(&br, &bp);
                    }
                    cs.txt(metaFont, T.inkMuted, app.name,
                           int(cx - slotW * 0.48f), pBot + 4, std::max(20, int(slotW * 0.96f)), 18, DT_CENTER);
                }
            } else {
                const int N = int(chartModel.buckets.size());
                const float slotW = float(pW) / float(std::max(1, N));
                if (historyView == 1 && cs.gfx) {
                    std::vector<int> order;
                    order.reserve(chartModel.apps.size());
                    for (int ai = 0; ai < int(chartModel.apps.size()); ++ai) {
                        if (ai != chartHoverLegend) order.push_back(ai);
                    }
                    if (chartHoverLegend >= 0 && chartHoverLegend < int(chartModel.apps.size())) {
                        order.push_back(chartHoverLegend);
                    }
                    for (int ai : order) {
                        const bool active = (chartHoverLegend < 0 || chartHoverLegend == ai);
                        const COLORREF col = T.chartPalette[chartModel.apps[size_t(ai)].colorIndex % 10];
                        std::vector<Gdiplus::PointF> pts;
                        pts.reserve(size_t(N));
                        for (int bi = 0; bi < N; ++bi) {
                            const double v = double(chartModel.buckets[size_t(bi)].perApp[size_t(ai)].total());
                            const float pxX = (float(pLeft) + slotW * (float(bi) + 0.5f)) * sc;
                            const float pxY = (float(pTop) + float(pH) * float(1.0 - std::clamp(v / maxScale, 0.0, 1.0))) * sc;
                            pts.emplace_back(pxX, pxY);
                        }
                        Gdiplus::Pen pen(gdipColor(col, active ? 240 : 50), (active && chartHoverLegend == ai ? 2.4f : 1.75f) * sc);
                        pen.SetLineJoin(Gdiplus::LineJoinRound);
                        if (pts.size() > 1) cs.gfx->DrawLines(&pen, pts.data(), int(pts.size()));
                    }
                } else if (cs.gfx) {
                    const float barW = std::clamp(slotW * 0.68f, 1.5f, 34.f);
                    for (int bi = 0; bi < N; ++bi) {
                        const auto& b = chartModel.buckets[size_t(bi)];
                        const float bx0 = float(pLeft) + slotW * (float(bi) + 0.5f) - barW * 0.5f;
                        int topVisible = -1;
                        for (int ai = int(b.perApp.size()) - 1; ai >= 0; --ai) {
                            if (chartHoverLegend >= 0 && chartHoverLegend != ai) continue;
                            if (b.perApp[size_t(ai)].total() > 0) { topVisible = ai; break; }
                        }
                        float curY = float(pBot);
                        for (int ai = 0; ai < int(b.perApp.size()); ++ai) {
                            if (chartHoverLegend >= 0 && chartHoverLegend != ai) continue;
                            const uint64_t val = b.perApp[size_t(ai)].total();
                            if (val == 0) continue;
                            const float segH = std::max(1.f, float(pH) * float(double(val) / maxScale));
                            const float segTop = std::max(float(pTop), curY - segH);
                            const float drawH = curY - segTop;
                            if (drawH > 0.2f) {
                                const COLORREF col = T.chartPalette[chartModel.apps[size_t(ai)].colorIndex % 10];
                                Gdiplus::SolidBrush br(gdipColor(col, 235));
                                if (ai == topVisible && barW >= 4.f) {
                                    Gdiplus::GraphicsPath bp;
                                    addTopRoundRectPath(bp, bx0 * sc, segTop * sc, barW * sc, drawH * sc, std::min(4.f, barW * 0.35f) * sc);
                                    cs.gfx->FillPath(&br, &bp);
                                } else {
                                    cs.gfx->FillRectangle(&br, bx0 * sc, segTop * sc, barW * sc, drawH * sc);
                                }
                            }
                            curY = segTop;
                        }
                    }
                }

                // Thinned X-axis labels
                const int minLabelW = (N > 24) ? 68 : 48;
                const int step = std::max(1, int(std::ceil(double(N) * double(minLabelW) / double(std::max(1, pW)))));
                for (int bi = 0; bi < N; bi += step) {
                    const int cx = int(float(pLeft) + slotW * (float(bi) + 0.5f));
                    cs.txt(metaFont, T.inkFaint, chartModel.buckets[size_t(bi)].label, cx - 34, pBot + 4, 68, 18, DT_CENTER);
                }
            }
        };

        double maxScale = 1.0;
        bool drewCached = false;
        if (prefs.highPerfCache && w > 0 && h > 0 && s.dc && s.gfx) {
            constexpr int padL = 2;
            const int bmpW = s.px(w + padL * 2);
            const int bmpH = s.px(h + padL * 2 + 4);
            const bool cacheHit = histChartValid && histChartDib.dc && histChartDib.pixels &&
                                  histChartCachedSeq == histChartDataSeq &&
                                  histChartCachedView == historyView &&
                                  histChartCachedLegend == chartHoverLegend &&
                                  histChartCachedW == w && histChartCachedH == h &&
                                  histChartCachedDpi == s.dpi &&
                                  histChartCachedDark == T.isDark &&
                                  histChartCachedGlass == s.glass;
            if (!cacheHit && bmpW > 0 && bmpH > 0 && histChartDib.ensure(s.dc, bmpW, bmpH)) {
                if (s.glass) {
                    for (int row = 0; row < bmpH; ++row) {
                        std::memset(histChartDib.pixels + size_t(row) * size_t(histChartDib.allocW), 0, size_t(bmpW) * sizeof(uint32_t));
                    }
                    Gdiplus::Bitmap cbmp(bmpW, bmpH, histChartDib.allocW * 4, PixelFormat32bppPARGB,
                                         reinterpret_cast<BYTE*>(histChartDib.pixels));
                    Gdiplus::Graphics cg(&cbmp);
                    cg.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
                    cg.SetPixelOffsetMode(Gdiplus::PixelOffsetModeHighQuality);
                    cg.SetTextRenderingHint(Gdiplus::TextRenderingHintAntiAliasGridFit);
                    Surface cs{histChartDib.dc, &cg, s.pal, s.dpi, s.scale, true, s.textCache,
                               RECT{0, 0, w + padL * 2 + 4, h + padL * 2 + 8}, false,
                               histChartDib.pixels, bmpW, bmpH, histChartDib.allocW,
                               RECT{0, 0, bmpW, bmpH}, &textScratchDib};
                    renderChartBase(cs, padL, padL, histChartCachedPlotRect, histChartCachedLegendRects, histChartCachedMaxScale);
                } else {
                    RECT clearRc{0, 0, bmpW, bmpH};
                    SetDCBrushColor(histChartDib.dc, T.canvasBg);
                    FillRect(histChartDib.dc, &clearRc, static_cast<HBRUSH>(GetStockObject(DC_BRUSH)));
                    {
                        Gdiplus::Graphics cg(histChartDib.dc);
                        cg.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
                        cg.SetPixelOffsetMode(Gdiplus::PixelOffsetModeHighQuality);
                        Surface cs{histChartDib.dc, &cg, s.pal, s.dpi, s.scale, false, s.textCache};
                        renderChartBase(cs, padL, padL, histChartCachedPlotRect, histChartCachedLegendRects, histChartCachedMaxScale);
                    }
                    GdiFlush();
                }
                histChartCachedSeq = histChartDataSeq;
                histChartCachedView = historyView;
                histChartCachedLegend = chartHoverLegend;
                histChartCachedW = w;
                histChartCachedH = h;
                histChartCachedDpi = s.dpi;
                histChartCachedDark = T.isDark;
                histChartCachedGlass = s.glass;
                histChartValid = true;
            }
            if (histChartValid && histChartDib.dc && histChartDib.pixels) {
                if (s.glass) {
                    Gdiplus::Bitmap cbmp(bmpW, bmpH, histChartDib.allocW * 4, PixelFormat32bppPARGB,
                                         reinterpret_cast<BYTE*>(histChartDib.pixels));
                    const Gdiplus::InterpolationMode prevInterp = s.gfx->GetInterpolationMode();
                    s.gfx->SetInterpolationMode(Gdiplus::InterpolationModeNearestNeighbor);
                    s.gfx->DrawImage(&cbmp, s.px(x - padL), s.px(y - padL));
                    s.gfx->SetInterpolationMode(prevInterp);
                } else {
                    BitBlt(s.dc, s.px(x - padL), s.px(y - padL), bmpW, bmpH, histChartDib.dc, 0, 0, SRCCOPY);
                }
                const int dx = x - padL;
                const int dy = y - padL;
                if (histChartCachedPlotRect.right > histChartCachedPlotRect.left) {
                    chartPlotRect = {
                        histChartCachedPlotRect.left + dx,
                        histChartCachedPlotRect.top + dy,
                        histChartCachedPlotRect.right + dx,
                        histChartCachedPlotRect.bottom + dy
                    };
                }
                chartLegendRects.reserve(histChartCachedLegendRects.size());
                for (const RECT& r : histChartCachedLegendRects) {
                    chartLegendRects.push_back(RECT{r.left + dx, r.top + dy, r.right + dx, r.bottom + dy});
                }
                maxScale = histChartCachedMaxScale;
                drewCached = true;
            }
        }
        if (!drewCached) {
            renderChartBase(s, x, y, chartPlotRect, chartLegendRects, maxScale);
        }

        if (chartPlotRect.right <= chartPlotRect.left || chartPlotRect.bottom <= chartPlotRect.top) return;
        const int pLeft = chartPlotRect.left;
        const int pRight = chartPlotRect.right;
        const int pTop = chartPlotRect.top;
        const int pBot = chartPlotRect.bottom;
        const int pW = pRight - pLeft;
        const int pH = pBot - pTop;
        const float sc = s.scale;

        // Lightweight dynamic hover overlays (crosshair / bucket highlight / active line dots)
        if (chartHoverBucket >= 0) {
            if (chartModel.singleDayComparison) {
                const int N = int(chartModel.apps.size());
                if (chartHoverBucket < N && s.gfx) {
                    const float slotW = float(pW) / float(std::max(1, N));
                    Gdiplus::SolidBrush hb(gdipColor(T.hoverBg, T.isDark ? 72 : 84));
                    s.gfx->FillRectangle(&hb, (float(pLeft) + slotW * float(chartHoverBucket)) * sc,
                                         float(pTop) * sc, std::max(2.f, slotW) * sc, float(pH) * sc);
                }
            } else {
                const int N = int(chartModel.buckets.size());
                if (chartHoverBucket < N) {
                    const float slotW = float(pW) / float(std::max(1, N));
                    const float cx = float(pLeft) + slotW * (float(chartHoverBucket) + 0.5f);
                    if (historyView == 1) {
                        s.line(int(cx), pTop, int(cx), pBot, T.strongBorder);
                        if (s.gfx) {
                            const auto& b = chartModel.buckets[size_t(chartHoverBucket)];
                            for (int ai = 0; ai < int(chartModel.apps.size()); ++ai) {
                                const bool active = (chartHoverLegend < 0 || chartHoverLegend == ai);
                                if (!active) continue;
                                const COLORREF col = T.chartPalette[chartModel.apps[size_t(ai)].colorIndex % 10];
                                const double v = double(b.perApp[size_t(ai)].total());
                                const float pxX = cx * sc;
                                const float pxY = (float(pTop) + float(pH) * float(1.0 - std::clamp(v / maxScale, 0.0, 1.0))) * sc;
                                Gdiplus::SolidBrush halo(gdipColor(T.chartHaloCol, 240));
                                Gdiplus::SolidBrush dotB(gdipColor(col, 255));
                                const float hr = 4.2f * sc, dr = 2.6f * sc;
                                s.gfx->FillEllipse(&halo, pxX - hr, pxY - hr, hr * 2.f, hr * 2.f);
                                s.gfx->FillEllipse(&dotB, pxX - dr, pxY - dr, dr * 2.f, dr * 2.f);
                            }
                        }
                    } else if (s.gfx) {
                        Gdiplus::SolidBrush hb(gdipColor(T.hoverBg, T.isDark ? 72 : 84));
                        s.gfx->FillRectangle(&hb, (float(pLeft) + slotW * float(chartHoverBucket)) * sc,
                                             float(pTop) * sc, std::max(2.f, std::ceil(slotW)) * sc, float(pH) * sc);
                    }
                }
            }
        }

        // Hover Tooltip Card
        if (chartHoverBucket >= 0) {
            std::wstring tipTitle;
            std::vector<std::tuple<COLORREF, std::wstring, std::wstring>> lines;
            if (chartModel.singleDayComparison && chartHoverBucket < int(chartModel.apps.size())) {
                const auto& a = chartModel.apps[size_t(chartHoverBucket)];
                tipTitle = a.name;
                lines.emplace_back(T.downColor, L"下载", units(double(a.total.down)));
                lines.emplace_back(T.upColor, L"上传", units(double(a.total.up)));
                lines.emplace_back(T.accentBlue, L"合计", units(double(a.total.total())));
            } else if (!chartModel.singleDayComparison && chartHoverBucket < int(chartModel.buckets.size())) {
                const auto& b = chartModel.buckets[size_t(chartHoverBucket)];
                tipTitle = b.fullLabel;
                std::vector<std::pair<int, uint64_t>> activeApps;
                for (int ai = 0; ai < int(b.perApp.size()); ++ai) {
                    const uint64_t v = b.perApp[size_t(ai)].total();
                    if (v > 0) activeApps.emplace_back(ai, v);
                }
                std::sort(activeApps.begin(), activeApps.end(), [](const auto& a, const auto& c) { return a.second > c.second; });
                const size_t showN = std::min<size_t>(6, activeApps.size());
                for (size_t k = 0; k < showN; ++k) {
                    const int ai = activeApps[k].first;
                    lines.emplace_back(T.chartPalette[chartModel.apps[size_t(ai)].colorIndex % 10],
                                       chartModel.apps[size_t(ai)].name, units(double(activeApps[k].second)));
                }
                if (lines.empty()) lines.emplace_back(T.inkFaint, L"无流量", L"0 B");
            }
            if (!tipTitle.empty()) {
                const int tw = 196;
                const int th = 30 + int(lines.size()) * 18 + 8;
                const int N = chartModel.singleDayComparison ? int(chartModel.apps.size()) : int(chartModel.buckets.size());
                const float slotW = float(pW) / float(std::max(1, N));
                const int anchorX = int(float(pLeft) + slotW * (float(chartHoverBucket) + 0.5f));
                int tx = (anchorX + tw + 16 <= pRight) ? (anchorX + 12) : (anchorX - tw - 12);
                tx = std::clamp(tx, pLeft + 4, std::max(pLeft + 4, pRight - tw - 4));
                const int ty = pTop + 8;
                s.round(float(tx), float(ty) + 2.f, float(tw), float(th), T.tooltipShadowCol, T.tooltipShadowCol, 8.f, T.tooltipShadowAlpha, 0.f, 0);
                s.round(float(tx), float(ty), float(tw), float(th), T.cardBg, T.strongBorder, 8.f);
                s.txt(boldFont, T.inkPrimary, tipTitle, tx + 10, ty + 6, tw - 20, 18);
                s.line(tx + 8, ty + 26, tx + tw - 8, ty + 26, T.dividerCol);
                for (size_t k = 0; k < lines.size(); ++k) {
                    const int ly2 = ty + 30 + int(k) * 18;
                    s.dot(float(tx + 14), float(ly2 + 9), 3.5f, std::get<0>(lines[k]));
                    s.txt(metaFont, T.inkSecondary, std::get<1>(lines[k]), tx + 22, ly2, tw - 96, 18);
                    s.txt(monoFont, T.inkPrimary, std::get<2>(lines[k]), tx + tw - 74, ly2, 64, 18, DT_RIGHT);
                }
            }
        }
    }

    void paintHistory(const Surface& s, int W, int H) {
        const auto& T = s.T();
        const int pad = 16;
        const int top = contentTop();
        const int bot = H - footerHeight() - 10;

        // Filter selectors and search share one row, with export controls at the right.
        if (s.intersects(pad - 4, top - 4, W - pad * 2 + 8, 38)) {
            for (int group : {historyRangeGroup, historySourceGroup, historyFormatGroup}) paintSegmentedBar(s, group, W);
            const RECT search = historySearchRect(W);
            paintInputWell(s, search.left, search.top, search.right - search.left, 28, 14.f, 8.f, false, searchBox && GetFocus() == searchBox);
            s.drawSearchGlyph(float(search.left + 14), float(top + 15), T.inkFaint);
        }

        // Toolbar row 2: segmented pills
        const int r2Y = top + 36;
        if (s.intersects(pad - 12, r2Y - 10, W - pad * 2 + 24, 50)) {
            if (s.intersects(pad - 12, r2Y - 10, 134, 50)) paintSegmentedBar(s, 2, W);
            if (s.intersects(pad + 106, r2Y - 10, 198, 50)) paintSegmentedBar(s, 3, W);

            if (historySpan == 3) {
                paintSegmentedBar(s, historyDatesGroup, W);
            } else if (s.intersects(pad + 398, r2Y - 2, std::max(88, W - pad - (pad + 398)), 34)) {
                const auto [first, last] = dateRange();
                std::wstring rangeInfo = (first == last) ? dateLabel(first) : (dateLabel(first) + L" ~ " + dateLabel(last));
                if (drillDay != 0) {
                    rangeInfo = L"钻取：" + (drillHour >= 0 ? dateHourLabel(drillDay, drillHour) : dateLabel(drillDay));
                }
                s.txt(metaFont, T.inkMuted, rangeInfo, pad + 402, r2Y, std::max(80, W - pad - (pad + 402)), 30, DT_RIGHT);
            }
        }

        if (pageLoading || pageFailed) {
            s.txt(metaFont, T.inkMuted, pageFailed && !pageLoading ? L"读取历史记录失败" : L"正在读取历史记录…",
                  pad, top + 72, W - pad * 2, 44);
            return;
        }
        // KPI strip (3 cards)
        const int kpiY = top + 72;
        const int kpiH = 62;
        if (s.intersects(pad - 4, kpiY - 4, W - pad * 2 + 8, kpiH + 8)) {
            const int kpiGap = 10;
            const int kpiW = (W - pad * 2 - kpiGap * 2) / 3;
            const uint64_t tot = historyDisplayTotal.total();
            auto pctText = [&](uint64_t part) -> std::wstring {
                if (tot == 0) return L"0%";
                wchar_t buf[24];
                swprintf(buf, std::size(buf), L"%.1f%%", double(part) * 100.0 / double(tot));
                return buf;
            };

            s.card(pad, kpiY, kpiW, kpiH, 10.f);
            s.txt(metaFont, T.inkMuted, L"区间总流量", pad + 14, kpiY + 8, kpiW - 28, 16);
            const std::wstring appCntLbl = std::to_wstring(displayedApps.size()) + L" 应用";
            const int appCntW = std::max(58, s.measure(pillFont, appCntLbl) + 18);
            s.txt(kpiFont, T.accentBlue, units(double(tot)), pad + 14, kpiY + 26, std::max(60, kpiW - appCntW - 26), 28);
            s.pill(pillFont, appCntLbl, pad + kpiW - 12 - appCntW, kpiY + 32, appCntW, 20, T.softBg, T.borderCol, T.inkMuted, 9.f);

            const int k2X = pad + kpiW + kpiGap;
            s.card(k2X, kpiY, kpiW, kpiH, 10.f);
            s.dot(float(k2X + 16), float(kpiY + 16), 3.5f, T.downColor);
            const bool showCompare = historySpan == 0 && historyQuery.empty() && drillDay == 0;
            s.txt(metaFont, T.inkMuted, showCompare ? L"今日下载" : L"区间下载", k2X + 24, kpiY + 8, kpiW - 36, 16);
            if (showCompare) {
                comparisonRect = {k2X, kpiY, k2X+kpiW, kpiY+kpiH};
                const auto label = dayComparison.ready ? L"昨同段 " + downloadDelta(dayComparison.delta) + L" ›" : std::wstring(L"昨同段 · 数据不足");
                s.txt(pillFont, dayComparison.ready ? T.accentBlue : T.inkMuted, label, k2X+86, kpiY+6, kpiW-98, 20, DT_RIGHT);
            }
            s.txt(kpiFont, T.downColor, units(double(historyDisplayTotal.down)), k2X + 14, kpiY + 26, kpiW - 76, 28);
            s.txt(metaFont, T.inkMuted, pctText(historyDisplayTotal.down), k2X + kpiW - 62, kpiY + 33, 50, 18, DT_RIGHT);

            const int k3X = k2X + kpiW + kpiGap;
            const int k3W = W - pad - k3X;
            s.card(k3X, kpiY, k3W, kpiH, 10.f);
            s.dot(float(k3X + 16), float(kpiY + 16), 3.5f, T.upColor);
            s.txt(metaFont, T.inkMuted, L"区间上传", k3X + 24, kpiY + 8, k3W - 36, 16);
            s.txt(kpiFont, T.upColor, units(double(historyDisplayTotal.up)), k3X + 14, kpiY + 26, k3W - 76, 28);
            s.txt(metaFont, T.inkMuted, pctText(historyDisplayTotal.up), k3X + k3W - 62, kpiY + 33, 50, 18, DT_RIGHT);
        }

        // Body
        const int bodyTop = top + 144;
        const int bodyH = std::max(140, bot - bodyTop);
        if (!s.intersects(pad - 4, bodyTop - 4, W - pad * 2 + 8, bodyH + 8)) return;
        if (historyView == 0) {
            const int leftW = std::clamp((W - pad * 2 - 12) * 38 / 100, 220, 340);
            const int rightX = pad + leftW + 12;
            const int rightW = W - pad - rightX;
            s.card(pad, bodyTop, leftW, bodyH, 10.f);
            s.txt(boldFont, T.inkPrimary, historyGranularity == 0 ? L"按天明细" : L"按小时明细", pad + 14, bodyTop + 6, 120, 22);
            s.txt(metaFont, T.inkFaint, L"双击行钻取", pad + leftW - 88, bodyTop + 7, 76, 20, DT_RIGHT);

            s.card(rightX, bodyTop, rightW, bodyH, 10.f);
            const std::wstring appTitle = (drillDay != 0)
                ? (L"应用排行 · " + (drillHour >= 0 ? dateHourLabel(drillDay, drillHour) : dateLabel(drillDay)))
                : L"应用流量排行";
            s.txt(boldFont, T.inkPrimary, appTitle, rightX + 14, bodyTop + 6, rightW - 96, 22);
            s.txt(metaFont, T.inkFaint, L"右键操作", rightX + rightW - 76, bodyTop + 7, 64, 20, DT_RIGHT);
        } else {
            paintHistoryChart(s, pad, bodyTop, W - pad * 2, bodyH);
        }
    }

    void paintSettings(const Surface& s, int W, int H) {
        const auto& T = s.T();
        const auto S = computeSettingsLayout(W, H);
        updateErrorRect = {};

        // Left Card 1: General & Collection
        const int c1W = S.leftCard1.right - S.leftCard1.left;
        const int c1H = S.leftCard1.bottom - S.leftCard1.top;
        s.card(S.leftCard1.left, S.leftCard1.top, c1W, c1H, 10.f);
        s.txt(boldFont, T.inkPrimary, L"常规与采集设置", S.leftCard1.left + 14, S.leftCard1.top + 8, c1W - 28, 20);
        s.line(S.leftCard1.left + 14, S.leftCard1.top + 29, S.leftCard1.right - 14, S.leftCard1.top + 29, T.dividerCol);

        static const wchar_t* toggleLabels[8]{
            L"开机自动启动",
            L"静默启动到托盘",
            L"启动时自动请求管理员权限",
            L"关闭窗口时最小化到托盘",
            L"排除本机回环流量 (ETW)",
            L"启用诊断日志 (flowscope.log)",
            L"液态玻璃质感（实时毛玻璃）",
            L"高帧率图层缓存（显著提速，最小化自动释放）"
        };
        const int lx = S.leftCard1.left + 14;
        const int lw = c1W - 28;
        for (int i = 0; i < 8; ++i) {
            s.txt(metaFont, T.inkPrimary, toggleLabels[i], lx, S.toggleY[i], lw - 52, S.toggleRowH);
            if (i < 7) {
                s.line(lx, S.toggleY[i] + S.toggleRowH, S.leftCard1.right - 14, S.toggleY[i] + S.toggleRowH, T.dividerCol);
            }
        }
        s.line(lx, S.comboRowY - 2, S.leftCard1.right - 14, S.comboRowY - 2, T.dividerCol);
        const int halfW = (lw - 10) / 2;
        s.txt(metaFont, T.inkSecondary, L"界面主题", lx, S.comboRowY + 4, 60, 26);
        s.txt(metaFont, T.inkSecondary, L"历史保留", lx + halfW + 10, S.comboRowY + 4, 60, 26);

        // Left Card 2: Clash API Config
        const int c2W = S.leftCard2.right - S.leftCard2.left;
        const int c2H = S.leftCard2.bottom - S.leftCard2.top;
        s.card(S.leftCard2.left, S.leftCard2.top, c2W, c2H, 10.f);
        s.txt(boldFont, T.inkPrimary, L"Clash API 配置", lx, S.leftCard2.top + 8, 130, 20);
        s.txt(metaFont, T.inkFaint, L"留空自动探测管道", S.leftCard2.right - 144, S.leftCard2.top + 8, 130, 20, DT_RIGHT);
        s.txt(metaFont, T.inkSecondary, L"接口地址", lx, S.epRowY, 58, S.clashInputH);
        paintInputWell(s, lx + 62, S.epRowY, lw - 62, S.clashInputH, 11.f, 7.f, true, clashEndpointBox && GetFocus() == clashEndpointBox);
        s.txt(metaFont, T.inkSecondary, L"Secret", lx, S.secRowY, 58, S.clashInputH);
        paintInputWell(s, lx + 62, S.secRowY, lw - 62, S.clashInputH, 11.f, 7.f, true, clashSecretBox && GetFocus() == clashSecretBox);

        // Right Card: Software Updates
        const int rW = S.rightCard.right - S.rightCard.left;
        const int rH = S.rightCard.bottom - S.rightCard.top;
        const int rx = S.rightCard.left + 14;
        const int rw = rW - 28;
        s.card(S.rightCard.left, S.rightCard.top, rW, rH, 10.f);
        const int updTitleW = std::max(60, s.measure(boldFont, L"软件更新") + 4);
        s.txt(boldFont, T.inkPrimary, L"软件更新", rx, S.rightCard.top + 10, updTitleW, 22);
        const std::wstring curVer = L"当前 v" FLOWSCOPE_VERSION_WSTR;
        const int curVerW = std::max(84, s.measure(pillFont, curVer) + 20);
        s.pill(pillFont, curVer, rx + updTitleW + 8, S.rightCard.top + 11, curVerW, 20,
               T.softBg, T.borderCol, T.inkMuted, 9.f);

        std::wstring badgeText = L"就绪";
        COLORREF bBg = T.softBg, bBd = T.borderCol, bTxt = T.inkMuted;
        if (updateFlowState == UpdateFlowState::Downloading) {
            badgeText = L"下载中"; bBg = T.accentTint; bBd = T.accentTintBorder; bTxt = T.accentBlue;
        } else if (updateFlowState == UpdateFlowState::Applying) {
            badgeText = L"准备安装"; bBg = T.emeraldBg; bBd = T.emeraldBorder; bTxt = T.emeraldText;
        } else if (updateFlowState == UpdateFlowState::Error) {
            badgeText = L"更新失败"; bBg = T.roseBg; bBd = T.roseBorder; bTxt = T.roseText;
        } else if (checkingUpdate) {
            badgeText = L"检查中…"; bBg = T.accentTint; bBd = T.accentTintBorder; bTxt = T.accentBlue;
        } else if (hasUpdateAvailable()) {
            badgeText = L"发现 v" + updateResult.latestVersion;
            bBg = T.emeraldBg; bBd = T.emeraldBorder; bTxt = T.emeraldText;
        } else if (updateResult.status == UpdateStatus::UpToDate) {
            badgeText = L"已是最新"; bBg = T.emeraldBg; bBd = T.emeraldBorder; bTxt = T.emeraldText;
        } else if (updateResult.status != UpdateStatus::NotConfigured) {
            badgeText = L"检查异常"; bBg = T.roseBg; bBd = T.roseBorder; bTxt = T.roseText;
        }
        const int bw = std::min(126, s.measure(pillFont, badgeText) + 18);
        s.pill(pillFont, badgeText, S.rightCard.right - 14 - bw, S.rightCard.top + 11, bw, 20, bBg, bBd, bTxt, 9.f);

        // Status summary + clickable error detail strip
        std::wstring msgLine = !updateFlowMessage.empty()
            ? updateFlowMessage
            : (!updateResult.message.empty() ? updateResult.message : L"可手动检查新版本或开启启动自动检查");
        if (!updateResult.checkedAt.empty() && updateFlowState == UpdateFlowState::Idle && !checkingUpdate) {
            msgLine += L" · " + updateResult.checkedAt;
        }
        const std::wstring errDetail = currentUpdateErrorDetail();
        if (!errDetail.empty()) {
            const int errPillW = 92;
            s.txt(metaFont, T.roseText, msgLine, rx, S.rightCard.top + 38, std::max(80, rw - errPillW - 8), 20);
            updateErrorRect = {S.rightCard.right - 14 - errPillW, S.rightCard.top + 38, S.rightCard.right - 14, S.rightCard.top + 58};
            s.pill(pillFont, L"复制错误详情", updateErrorRect.left, updateErrorRect.top,
                   errPillW, 20, T.roseBg, T.roseBorder, T.roseText, 8.f);
        } else {
            s.txt(metaFont, T.inkSecondary, msgLine, rx, S.rightCard.top + 38, rw, 20);
        }
        s.line(rx, S.rightCard.top + 62, S.rightCard.right - 14, S.rightCard.top + 62, T.dividerCol);

        s.txt(metaFont, T.inkPrimary, L"启动时自动检查更新", rx, S.updAutoY, rw - 52, 26);
        s.txt(metaFont, T.inkSecondary, L"更新源", rx, S.updUrlY, 48, 26);
        paintInputWell(s, rx + 50, S.updUrlY, std::max(80, rw - 165), 26, 11.f, 7.f, true, updateUrlBox && GetFocus() == updateUrlBox);

        // Progress bar during download/apply
        if (updateFlowState == UpdateFlowState::Downloading || updateFlowState == UpdateFlowState::Applying) {
            std::wstring pLbl = updateFlowMessage;
            if (updateFlowState == UpdateFlowState::Downloading && downloadTotalBytes > 0) {
                const int pct = int(std::min<uint64_t>(100, downloadDoneBytes * 100 / downloadTotalBytes));
                pLbl = units(double(downloadDoneBytes)) + L" / " + units(double(downloadTotalBytes)) +
                    L" (" + std::to_wstring(pct) + L"%)";
            } else if (updateFlowState == UpdateFlowState::Downloading && downloadDoneBytes > 0) {
                pLbl = L"已下载 " + units(double(downloadDoneBytes));
            }
            s.txt(metaFont, T.accentBlue, pLbl, rx, S.updProgY - 2, rw, 14);
            const int barY = S.updProgY + 14;
            s.round(float(rx), float(barY), float(rw), 7.f, T.progressTrackBg, T.accentTintBorder, 3.5f);
            if (downloadTotalBytes > 0) {
                const float ratio = std::clamp(float(downloadDoneBytes) / float(downloadTotalBytes), 0.f, 1.f);
                if (ratio > 0.01f) {
                    s.round(float(rx), float(barY), std::max(8.f, float(rw) * ratio), 7.f, T.accentBlue, T.accentBlue, 3.5f, 255, 0.f, 0);
                }
            } else {
                const float segW = 48.f;
                const float pos = float((downloadAnimPhase * 10) % std::max(1, rw - 48));
                s.round(float(rx) + pos, float(barY), segW, 7.f, T.accentBlue, T.accentBlue, 3.5f, 255, 0.f, 0);
            }
        }

        std::wstring notesHeader = L"更新日志";
        if (!updateResult.publishedAt.empty()) notesHeader += L" · " + updateResult.publishedAt;
        s.txt(metaFont, T.inkMuted, notesHeader, rx, S.updNotesTop, rw, 18);
    }

    bool ensureRealtimeStaticLayer(int pw, int ph, int W, int H, bool glass) {
        if (!prefs.highPerfCache || tab != 0 || pw <= 0 || ph <= 0) return false;
        const bool banVis = isBannerVisible();
        if (rtStaticValid && rtStaticW == pw && rtStaticH == ph && rtStaticDpi == dpi &&
            rtStaticDark == theme->isDark && rtStaticGlass == glass && rtStaticBanner == banVis &&
            rtStaticPixels.size() == size_t(pw) * size_t(ph)) {
            return true;
        }
        rtStaticPixels.resize(size_t(pw) * size_t(ph));
        if (glass) {
            ensureAuraCache(theme->isDark);
            blitAuraRect(rtStaticPixels.data(), pw, pw, ph, RECT{0, 0, pw, ph});
        } else {
            const COLORREF c = theme->canvasBg;
            const uint32_t bgPx = 0xFF000000u | (uint32_t(GetRValue(c)) << 16) |
                                  (uint32_t(GetGValue(c)) << 8) | uint32_t(GetBValue(c));
            std::fill(rtStaticPixels.begin(), rtStaticPixels.end(), bgPx);
        }

        {
            Gdiplus::Bitmap bmp(pw, ph, pw * 4, PixelFormat32bppPARGB, reinterpret_cast<BYTE*>(rtStaticPixels.data()));
            Gdiplus::Graphics gfx(&bmp);
            gfx.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
            gfx.SetPixelOffsetMode(Gdiplus::PixelOffsetModeHighQuality);
            const auto& T = *theme;
            const float sc = float(dpi) / 96.f;
            Surface s{nullptr, &gfx, theme, dpi, sc, glass, &textCache, RECT{0, 0, W + 4, H + 4}, false};

            // Header chrome
            if (glass) {
                Gdiplus::Pen sep(gdipColor(T.glassSpecTopCol, T.isDark ? 24 : 155), std::max(1.f, sc));
                gfx.DrawLine(&sep, 0.f, float(headerHeight() - 1) * sc, float(W + 2) * sc, float(headerHeight() - 1) * sc);
            } else {
                Gdiplus::SolidBrush hb(gdipColor(T.cardBg, 255));
                gfx.FillRectangle(&hb, 0.f, 0.f, float(W + 2) * sc, float(headerHeight()) * sc);
                Gdiplus::Pen hp(gdipColor(T.borderCol, 255), std::max(1.f, sc));
                gfx.DrawLine(&hp, 0.f, float(headerHeight() - 1) * sc, float(W + 2) * sc, float(headerHeight() - 1) * sc);
            }

            // Realtime cards chrome
            const int pad = 16;
            const int top = contentTop();
            const int bot = H - footerHeight() - 10;
            const int stripY = top + 40;
            const int stripH = 122;
            const int leftW = std::clamp((W - pad * 2 - 12) * 44 / 100, 300, 410);
            const int rightX = pad + leftW + 12;
            const int rightW = W - pad - rightX;
            const int cardH = (stripH - 8) / 2;
            s.card(pad, stripY, leftW, cardH, 10.f);
            const int c2Y = stripY + cardH + 8;
            s.card(pad, c2Y, leftW, stripH - cardH - 8, 10.f);
            s.card(rightX, stripY, rightW, stripH, 12.f);

            const int tblTop = stripY + stripH + 10;
            const int tblH = std::max(120, bot - tblTop);
            const int tblW = W - pad * 2;
            const int headH = 30;
            s.card(pad, tblTop, tblW, tblH, 12.f);
            if (glass) {
                Gdiplus::GraphicsPath hp;
                addTopRoundRectPath(hp, float(pad + 1) * sc, float(tblTop + 1) * sc,
                                    float(tblW - 2) * sc, float(headH) * sc, 11.f * sc);
                Gdiplus::SolidBrush hb(gdipColor(T.glassSoftCol, T.glassSoftAlpha));
                gfx.FillPath(&hb, &hp);
                Gdiplus::Pen lp(gdipColor(T.borderCol, T.isDark ? 92 : 138), std::max(1.f, sc));
                gfx.DrawLine(&lp, float(pad + 1) * sc, float(tblTop + headH) * sc, float(W - pad - 1) * sc, float(tblTop + headH) * sc);
            } else {
                Gdiplus::SolidBrush hb(gdipColor(T.tableHeadBg, 255));
                gfx.FillRectangle(&hb, float(pad + 1) * sc, float(tblTop + 1) * sc, float(tblW - 2) * sc, float(headH) * sc);
                Gdiplus::Pen lp(gdipColor(T.borderCol, 255), std::max(1.f, sc));
                gfx.DrawLine(&lp, float(pad + 1) * sc, float(tblTop + headH) * sc, float(W - pad - 1) * sc, float(tblTop + headH) * sc);
            }

            // Footer chrome
            const int fy = H - footerHeight();
            if (glass) {
                Gdiplus::Pen sep(gdipColor(T.glassSpecTopCol, T.isDark ? 22 : 145), std::max(1.f, sc));
                gfx.DrawLine(&sep, 0.f, float(fy) * sc, float(W) * sc, float(fy) * sc);
            } else {
                Gdiplus::SolidBrush fb(gdipColor(T.cardBg, 255));
                gfx.FillRectangle(&fb, 0.f, float(fy) * sc, float(W) * sc, float(footerHeight()) * sc);
                Gdiplus::Pen fp(gdipColor(T.borderCol, 255), std::max(1.f, sc));
                gfx.DrawLine(&fp, 0.f, float(fy) * sc, float(W) * sc, float(fy) * sc);
            }
        }

        rtStaticW = pw;
        rtStaticH = ph;
        rtStaticDpi = dpi;
        rtStaticDark = theme->isDark;
        rtStaticGlass = glass;
        rtStaticBanner = banVis;
        rtStaticValid = true;
        return true;
    }

    void paint() {
        PAINTSTRUCT ps{};
        HDC hdc = BeginPaint(hwnd, &ps);
        RECT rc{};
        GetClientRect(hwnd, &rc);
        const int pw = rc.right - rc.left;
        const int ph = rc.bottom - rc.top;
        if (pw <= 0 || ph <= 0) {
            EndPaint(hwnd, &ps);
            return;
        }
        const bool needResizeBack = (!backDc || !backBmp || !backPixels || backW != pw || backH != ph);
        if (!ensureBackbuffer(hdc, pw, ph)) {
            EndPaint(hwnd, &ps);
            return;
        }
        const bool glass = prefs.glassMode;
        const bool forceFull = needResizeBack || (glass && !backValidGlass) ||
                               (ps.rcPaint.right <= ps.rcPaint.left) || (ps.rcPaint.bottom <= ps.rcPaint.top);
        RECT paintRc = forceFull
            ? RECT{0, 0, pw, ph}
            : RECT{
                  std::clamp(int(ps.rcPaint.left), 0, pw),
                  std::clamp(int(ps.rcPaint.top), 0, ph),
                  std::clamp(int(ps.rcPaint.right), 0, pw),
                  std::clamp(int(ps.rcPaint.bottom), 0, ph)
              };
        const int paintW = paintRc.right - paintRc.left;
        const int paintH = paintRc.bottom - paintRc.top;
        if (paintW <= 0 || paintH <= 0) {
            EndPaint(hwnd, &ps);
            return;
        }
        const bool fullFrame = (paintRc.left == 0 && paintRc.top == 0 && paintRc.right == pw && paintRc.bottom == ph);
        const int W = logical(pw);
        const int H = logical(ph);
        const RECT dirtyLogical = fullFrame
            ? RECT{0, 0, W + 4, H + 4}
            : RECT{
                  std::max(0, logical(paintRc.left) - 2),
                  std::max(0, logical(paintRc.top) - 2),
                  logical(paintRc.right) + 2,
                  logical(paintRc.bottom) + 2
              };

        auto paintContent = [&](const Surface& s) {
            paintHeader(s, W);
            if (isBannerVisible() && s.intersects(0, headerHeight(), W + 2, bannerHeight() + 2)) {
                paintUpdateBanner(s, W);
            }
            if (tab == 0) {
                paintRealtime(s, W, H);
            } else if (tab == 1) {
                paintHistory(s, W, H);
            } else {
                const int stTop = contentTop();
                const int stBot = H - footerHeight();
                if (s.intersects(0, stTop - 4, W + 2, stBot - stTop + 8)) {
                    paintSettings(s, W, H);
                }
            }
            if (s.intersects(0, H - footerHeight() - 2, W + 2, footerHeight() + 4)) {
                paintFooter(s, W, H);
            }
        };

        const bool useRtStatic = ensureRealtimeStaticLayer(pw, ph, W, H, glass);
        auto copyStaticDirty = [&]() {
            if (fullFrame && backAllocW == pw) {
                std::memcpy(backPixels, rtStaticPixels.data(), size_t(pw) * size_t(ph) * sizeof(uint32_t));
            } else {
                const size_t rowBytes = size_t(paintW) * sizeof(uint32_t);
                for (int row = paintRc.top; row < paintRc.bottom; ++row) {
                    std::memcpy(backPixels + size_t(row) * size_t(backAllocW) + size_t(paintRc.left),
                                rtStaticPixels.data() + size_t(row) * size_t(pw) + size_t(paintRc.left),
                                rowBytes);
                }
            }
        };

        if (glass) {
            if (useRtStatic) {
                copyStaticDirty();
            } else {
                ensureAuraCache(theme->isDark);
                blitAuraRect(backPixels, backAllocW, pw, ph, paintRc);
            }
            {
                Gdiplus::Bitmap backGdip(pw, ph, backAllocW * 4, PixelFormat32bppPARGB, reinterpret_cast<BYTE*>(backPixels));
                Gdiplus::Graphics gfx(&backGdip);
                gfx.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
                gfx.SetPixelOffsetMode(Gdiplus::PixelOffsetModeHighQuality);
                gfx.SetTextRenderingHint(Gdiplus::TextRenderingHintAntiAliasGridFit);
                if (!fullFrame) {
                    gfx.SetClip(Gdiplus::Rect(paintRc.left, paintRc.top, paintW, paintH));
                }
                Surface s{backDc, &gfx, theme, dpi, float(dpi) / 96.f, true, &textCache, dirtyLogical, useRtStatic,
                          backPixels, pw, ph, backAllocW, paintRc, &textScratchDib, emblemBmp.get(), &segLensScratch};
                paintContent(s);
            }
            backValidGlass = true;
        } else {
            backValidGlass = false;
            const int savedDc = SaveDC(backDc);
            if (!fullFrame) {
                IntersectClipRect(backDc, paintRc.left, paintRc.top, paintRc.right, paintRc.bottom);
            }
            {
                if (useRtStatic) {
                    copyStaticDirty();
                } else {
                    SetDCBrushColor(backDc, theme->canvasBg);
                    FillRect(backDc, &paintRc, static_cast<HBRUSH>(GetStockObject(DC_BRUSH)));
                }
                Gdiplus::Graphics gfx(backDc);
                gfx.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
                gfx.SetPixelOffsetMode(Gdiplus::PixelOffsetModeHighQuality);
                if (!fullFrame) {
                    gfx.SetClip(Gdiplus::Rect(paintRc.left, paintRc.top, paintW, paintH));
                }
                Surface s{backDc, &gfx, theme, dpi, float(dpi) / 96.f, false, &textCache, dirtyLogical, useRtStatic,
                          nullptr, 0, 0, 0, paintRc, nullptr, emblemBmp.get()};
                paintContent(s);
            }
            RestoreDC(backDc, savedDc);
            GdiFlush();
            if (backPixels && pw > 0 && ph > 0 && paintRc.top < 2) {
                // Keep top 1px DWM extended frame (MARGINS{0,0,1,0}) opaque so Win11 shadow/corners render cleanly.
                const int rowEnd = std::min({ph, 2, int(paintRc.bottom)});
                for (int row = paintRc.top; row < rowEnd; ++row) {
                    uint32_t* line = backPixels + size_t(row) * size_t(backAllocW);
                    for (int col = paintRc.left; col < paintRc.right; ++col) {
                        line[col] |= 0xFF000000u;
                    }
                }
            }
        }

        BitBlt(hdc, paintRc.left, paintRc.top, paintW, paintH, backDc, paintRc.left, paintRc.top, SRCCOPY);
        EndPaint(hwnd, &ps);
    }

    void drawOwnerCombo(const DRAWITEMSTRUCT* dis) {
        if (!dis || !theme) return;
        const bool inEdit = (dis->itemState & ODS_COMBOBOXEDIT) != 0;
        if (inEdit) {
            // Closed ComboBox chrome is custom-rendered by modernComboSubclassProc.
            if (dis->hwndItem) InvalidateRect(dis->hwndItem, nullptr, FALSE);
            return;
        }
        const auto& T = *theme;
        const bool sel = (dis->itemState & ODS_SELECTED) != 0;
        const COLORREF bg = sel ? T.accentTint : T.cardBg;
        const COLORREF fg = sel ? T.accentBlue : T.inkPrimary;

        SetDCBrushColor(dis->hDC, bg);
        FillRect(dis->hDC, &dis->rcItem, static_cast<HBRUSH>(GetStockObject(DC_BRUSH)));

        if (dis->itemID == UINT(-1)) return;
        const LRESULT len = SendMessageW(dis->hwndItem, CB_GETLBTEXTLEN, dis->itemID, 0);
        if (len <= 0 || len == CB_ERR) return;
        std::wstring text(size_t(len) + 1, L'\0');
        const LRESULT got = SendMessageW(dis->hwndItem, CB_GETLBTEXT, dis->itemID, reinterpret_cast<LPARAM>(text.data()));
        if (got == CB_ERR) return;
        text.resize(size_t(got));

        auto oldF = SelectObject(dis->hDC, metaFont);
        SetBkMode(dis->hDC, TRANSPARENT);
        SetTextColor(dis->hDC, fg);
        RECT tr = dis->rcItem;
        tr.left += px(10);
        tr.right -= px(8);
        DrawTextW(dis->hDC, text.c_str(), int(text.size()), &tr,
                  DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX | DT_END_ELLIPSIS);
        SelectObject(dis->hDC, oldF);
    }

    void drawOwnerButton(const DRAWITEMSTRUCT* dis) {
        if (!dis || !theme) return;
        const auto& T = *theme;
        const UINT id = dis->CtlID;
        const bool down = (dis->itemState & ODS_SELECTED) != 0;
        const bool disabled = (dis->itemState & ODS_DISABLED) != 0;
        const bool hovered = GetPropW(dis->hwndItem, L"FS.Hover") != nullptr;
        const bool glass = prefs.glassMode;
        const RECT rc = dis->rcItem;
        const int pw = rc.right - rc.left;
        const int ph = rc.bottom - rc.top;
        if (pw <= 0 || ph <= 0) return;

        const bool isSeg = (id == realtimeId || id == historyId || id == settingsId ||
                            id == clashId || id == windowsId || id == granDayId || id == granHourId ||
                            id == viewListId || id == viewLineId || id == viewBarId);
        const bool isBannerBtn = (id == bannerViewId || id == bannerDownloadId || id == bannerCancelId || id == bannerCloseId);
        const bool isCanvasBtn = (id == pauseId || id == clearId || id == exportBtnId || id == backId);
        const bool isHeaderBtn = (id == glassQuickId || id == updatePillId);

        const float sc = float(dpi) / 96.f;
        const float w = float(pw), h = float(ph);

        // In glass mode render onto a 32bpp premultiplied ARGB DIB so DWM Acrylic alpha is preserved verbatim.
        std::unique_ptr<Gdiplus::Bitmap> gdipDib;
        std::unique_ptr<Gdiplus::Graphics> gfxPtr;
        HDC targetDc = dis->hDC;
        if (glass && ensureBtnBackbuffer(dis->hDC, pw, ph)) {
            auto fillFallback = [&](COLORREF col, BYTE a) {
                const uint32_t pxVal = (uint32_t(a) << 24) |
                                       (uint32_t((GetRValue(col) * int(a) + 127) / 255) << 16) |
                                       (uint32_t((GetGValue(col) * int(a) + 127) / 255) << 8) |
                                       uint32_t((GetBValue(col) * int(a) + 127) / 255);
                for (int row = 0; row < ph; ++row) {
                    std::fill_n(btnBackPixels + size_t(row) * size_t(btnBackAllocW), size_t(pw), pxVal);
                }
            };
            if (isSeg) fillFallback(T.glassTrackCol, T.glassTrackAlpha);
            else if (isBannerBtn) fillFallback(T.accentTint, 185);
            else if (!isCanvasBtn && !isHeaderBtn) fillFallback(T.glassCardCol, T.glassCardAlpha);
            else {
                for (int row = 0; row < ph; ++row) {
                    std::memset(btnBackPixels + size_t(row) * size_t(btnBackAllocW), 0, size_t(pw) * sizeof(uint32_t));
                }
            }
            copyParentGlassSlice(dis->hwndItem, parentBackRef(), btnBackPixels, pw, ph, btnBackAllocW);
            gdipDib = std::make_unique<Gdiplus::Bitmap>(pw, ph, btnBackAllocW * 4, PixelFormat32bppPARGB, reinterpret_cast<BYTE*>(btnBackPixels));
            gfxPtr = std::make_unique<Gdiplus::Graphics>(gdipDib.get());
            targetDc = btnBackDc;
        } else {
            COLORREF parentBg = T.cardBg;
            if (isSeg) parentBg = T.trackBg;
            else if (isBannerBtn) parentBg = T.accentTint;
            else if (isCanvasBtn) parentBg = T.canvasBg;
            SetDCBrushColor(dis->hDC, parentBg);
            FillRect(dis->hDC, &rc, static_cast<HBRUSH>(GetStockObject(DC_BRUSH)));
            gfxPtr = std::make_unique<Gdiplus::Graphics>(dis->hDC);
        }

        auto& gfx = *gfxPtr;
        gfx.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
        gfx.SetPixelOffsetMode(Gdiplus::PixelOffsetModeHighQuality);
        gfx.SetTextRenderingHint(Gdiplus::TextRenderingHintAntiAliasGridFit);

        auto flushBtn = [&]() {
            if (glass && gdipDib) {
                BitBlt(dis->hDC, rc.left, rc.top, pw, ph, btnBackDc, 0, 0, SRCCOPY);
            }
        };

        const bool focused = (dis->itemState & ODS_FOCUS) != 0 && (dis->itemState & ODS_NOFOCUSRECT) == 0;
        auto focusRing = [&](float r) {
            if (!focused) return;
            const float in = 1.5f * sc;
            Gdiplus::GraphicsPath fp;
            addRoundRectPath(fp, in, in, std::max(1.f, w - in * 2.f), std::max(1.f, h - in * 2.f), std::max(1.f, r - in));
            Gdiplus::Pen fpen(gdipColor(T.accentBlue), std::max(1.5f, 1.5f * sc));
            gfx.DrawPath(&fpen, &fp);
        };

        auto drawToggle = [&](bool on) {
            const float pad = 1.f * sc;
            const float th = h - pad * 2.f;
            const float tw = w - pad * 2.f;
            const float r = th * 0.5f;
            COLORREF trackCol = on ? (hovered ? T.accentHover : T.accentBlue)
                                   : (hovered ? T.toggleOffHover : T.toggleOff);
            Gdiplus::GraphicsPath p;
            addRoundRectPath(p, pad, pad, tw, th, r);
            Gdiplus::SolidBrush tb(gdipColor(trackCol, disabled ? 120 : (glass ? 215 : 255)));
            gfx.FillPath(&tb, &p);
            if (glass) {
                Gdiplus::LinearGradientBrush rim(Gdiplus::PointF(0.f, pad), Gdiplus::PointF(0.f, pad + th),
                    gdipColor(T.glassSpecTopCol, T.isDark ? 95 : 220), gdipColor(T.glassSpecBotCol, 40));
                rim.SetWrapMode(Gdiplus::WrapModeTileFlipXY);
                Gdiplus::Pen rp(&rim, std::max(1.f, sc));
                gfx.DrawPath(&rp, &p);
            }
            const float kd = th - 4.f * sc;
            const float kx = on ? (pad + tw - kd - 2.f * sc) : (pad + 2.f * sc);
            const float ky = pad + 2.f * sc;
            Gdiplus::SolidBrush kb(gdipColor(T.toggleKnob));
            gfx.FillEllipse(&kb, kx, ky, kd, kd);
            focusRing(r);
            flushBtn();
        };

        if (id == autostartId) { drawToggle(prefs.autostart); return; }
        if (id == silentId) { drawToggle(prefs.silent); return; }
        if (id == adminId) { drawToggle(prefs.elevateOnLaunch); return; }
        if (id == closeId) { drawToggle(prefs.closeToTray); return; }
        if (id == loopbackId) { drawToggle(prefs.etwExcludeLoopback); return; }
        if (id == diagLogId) { drawToggle(prefs.enableDiagLog); return; }
        if (id == glassModeId) { drawToggle(prefs.glassMode); return; }
        if (id == highPerfCacheId) { drawToggle(prefs.highPerfCache); return; }
        if (id == autoCheckId) { drawToggle(prefs.autoCheckUpdates); return; }

        wchar_t textBuf[96]{};
        GetWindowTextW(dis->hwndItem, textBuf, int(std::size(textBuf)));
        std::wstring label = textBuf;
        if (id == pauseId) label = paused ? L"继续" : L"暂停";
        else if (id == glassQuickId) label = prefs.glassMode ? L"✦ 玻璃" : L"◇ 纯色";
        else if (id == downloadUpdateId) label = canInAppUpdate() ? L"下载并安装" : L"前往下载页";
        else if (id == bannerDownloadId) label = canInAppUpdate() ? L"立即更新" : L"前往下载页";
        else if (id == checkUpdateId) label = checkingUpdate ? L"检查中…" : L"检查更新";
        else if (id == updatePillId) {
            label = (updateFlowState == UpdateFlowState::Downloading)
                ? L"正在下载…"
                : (L"新版本 v" + updateResult.latestVersion);
        }

        bool segActive = false;
        if (id == realtimeId) segActive = (tab == 0);
        else if (id == historyId) segActive = (tab == 1);
        else if (id == settingsId) segActive = (tab == 2);
        else if (id == clashId) segActive = !globalMode;
        else if (id == windowsId) segActive = globalMode;
        else if (id == granDayId) segActive = (historyGranularity == 0);
        else if (id == granHourId) segActive = (historyGranularity == 1);
        else if (id == viewListId) segActive = (historyView == 0);
        else if (id == viewLineId) segActive = (historyView == 1);
        else if (id == viewBarId) segActive = (historyView == 2);

        COLORREF bg = T.cardBg, bd = T.borderCol, txtCol = T.inkPrimary;
        float radius = glass ? (isSeg ? (8.f * sc) : (h * 0.5f)) : (7.5f * sc);
        bool drawBorder = true;
        bool useGlassRim = glass;
        BYTE fillAlpha = disabled ? 140 : (glass ? (T.isDark ? 172 : 196) : 255);

        if (isSeg) {
            if (segActive) {
                bg = glass ? (T.isDark ? RGB(255, 255, 255) : RGB(255, 255, 255)) : T.cardBg;
                bd = T.borderCol;
                txtCol = (glass && T.isDark) ? RGB(240, 248, 255) : T.accentBlue;
                fillAlpha = glass ? (T.isDark ? 44 : 230) : 255;
            } else {
                bg = glass ? (T.isDark ? RGB(255, 255, 255) : RGB(255, 255, 255))
                           : (down ? T.segDownBg : (hovered ? T.segHoverBg : T.trackBg));
                bd = bg; txtCol = T.inkSecondary; drawBorder = false; useGlassRim = false;
                fillAlpha = glass ? (down ? (T.isDark ? 34 : 135) : (hovered ? (T.isDark ? 20 : 90) : 0)) : 255;
            }
        } else if (id == downloadUpdateId || id == bannerDownloadId || id == saveUrlId || id == saveClashId) {
            bg = down ? T.accentPressed : (hovered ? T.accentHover : T.accentBlue);
            bd = bg; txtCol = T.onAccent; drawBorder = false;
            fillAlpha = disabled ? 140 : (glass ? 232 : 255);
        } else if (id == cancelDownloadId || id == bannerCancelId) {
            bg = down ? T.cancelDownBg : (hovered ? T.roseBg : T.cardBg);
            bd = T.roseBorder; txtCol = T.roseText;
        } else if (id == pauseId && paused) {
            bg = down ? T.pauseActiveDownBg : T.amberBg;
            bd = T.amberBorder; txtCol = T.amberText;
        } else if (id == updatePillId || id == glassQuickId) {
            const bool activeAccent = (id == updatePillId) || prefs.glassMode;
            bg = activeAccent ? (glass ? (T.isDark ? RGB(56, 189, 248) : RGB(255, 255, 255)) : (hovered ? T.accentTintHover : T.accentTint))
                              : (hovered ? T.hoverBg : T.cardBg);
            bd = activeAccent ? T.accentTintBorder : T.borderCol;
            txtCol = activeAccent ? ((glass && T.isDark) ? RGB(186, 230, 253) : T.accentBlue) : T.inkSecondary;
            radius = h * 0.5f;
            fillAlpha = glass ? (T.isDark ? (hovered ? 56 : 36) : (hovered ? 220 : 182)) : 255;
        } else if (id == bannerCloseId) {
            bg = hovered ? T.accentTintHover : T.accentTint;
            bd = bg; txtCol = T.inkMuted; drawBorder = false; useGlassRim = false;
            fillAlpha = glass ? (hovered ? 175 : 0) : 255;
        } else {
            bg = glass ? (T.isDark ? RGB(255, 255, 255) : RGB(255, 255, 255))
                       : (down ? T.segDownBg : (hovered ? T.hoverBg : T.cardBg));
            bd = hovered ? T.strongBorder : T.borderCol;
            txtCol = disabled ? T.inkFaint : T.inkPrimary;
            fillAlpha = disabled ? 120 : (glass ? (T.isDark ? (down ? 44 : (hovered ? 34 : 20))
                                                            : (down ? 225 : (hovered ? 205 : 165))) : 255);
        }

        Gdiplus::GraphicsPath p;
        const float inset = (drawBorder || useGlassRim) ? 0.5f * sc : 0.f;
        const float innerW = std::max(1.f, w - inset * 2.f);
        const float innerH = std::max(1.f, h - inset * 2.f);
        addRoundRectPath(p, inset, inset, innerW, innerH, radius);
        if (fillAlpha > 0) {
            Gdiplus::SolidBrush fillB(gdipColor(bg, fillAlpha));
            gfx.FillPath(&fillB, &p);
            if (glass && useGlassRim && h > 6.f) {
                const float sh = std::min(innerH, std::max(5.f, h * 0.5f));
                Gdiplus::LinearGradientBrush sheen(Gdiplus::PointF(0.f, inset), Gdiplus::PointF(0.f, inset + sh),
                    gdipColor(RGB(255, 255, 255), hovered ? BYTE(std::min<int>(255, T.glassSheenAlpha + 26)) : T.glassSheenAlpha),
                    gdipColor(RGB(255, 255, 255), 0));
                sheen.SetWrapMode(Gdiplus::WrapModeTileFlipXY);
                Gdiplus::GraphicsPath sheenP;
                addTopRoundRectPath(sheenP, inset, inset, innerW, sh, radius);
                gfx.FillPath(&sheen, &sheenP);
            }
        }
        if (glass && useGlassRim) {
            const bool isPillBtn = (id == updatePillId || id == glassQuickId);
            drawLiquidGlassRim(gfx, 0.f, 0.f, w, h, radius, sc, T, hovered ? 32 : 0, isPillBtn);
        } else if (drawBorder) {
            Gdiplus::Pen pen(gdipColor(bd), std::max(1.f, 1.f * sc));
            gfx.DrawPath(&pen, &p);
        }
        focusRing(radius);

        HFONT f = (id == updatePillId || id == glassQuickId) ? pillFont : boldFont;
        if (glass && gdipDib && btnBackPixels) {
            const COLORREF effCol = disabled ? T.inkFaint : txtCol;
            RECT trPx{0, 0, pw, ph};
            if (!drawClearTypeTextOnPargb(textScratchDib, targetDc, btnBackPixels, pw, ph, btnBackAllocW,
                                          trPx, f, effCol, label, trPx, DT_CENTER)) {
                if (Gdiplus::Font* gfont = textCache.font(targetDc, f)) {
                    const Gdiplus::StringFormat* fmt = textCache.format(DT_CENTER);
                    Gdiplus::SolidBrush tb(gdipColor(effCol, 255));
                    gfx.DrawString(label.c_str(), int(label.size()), gfont, Gdiplus::RectF(0.f, 0.f, w, h), fmt, &tb);
                }
            }
        } else {
            auto oldF = SelectObject(dis->hDC, f);
            SetBkMode(dis->hDC, TRANSPARENT);
            SetTextColor(dis->hDC, disabled ? T.inkFaint : txtCol);
            RECT tr = rc;
            DrawTextW(dis->hDC, label.c_str(), int(label.size()), &tr, DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
            SelectObject(dis->hDC, oldF);
        }
        flushBtn();
    }

    void drawPopup() {
        if (!popup || !theme) return;
        PAINTSTRUCT ps{};
        HDC hdc = BeginPaint(popup, &ps);
        RECT rc{};
        GetClientRect(popup, &rc);
        const int pw = rc.right - rc.left;
        const int ph = rc.bottom - rc.top;
        if (pw <= 0 || ph <= 0 || !ensurePopupBackbuffer(hdc, pw, ph)) {
            EndPaint(popup, &ps);
            return;
        }
        const bool glass = prefs.glassMode;
        const int W = popLogical(pw);
        const int H = popLogical(ph);
        const int m = globalMode ? 1 : 0;
        const double sec = lastSeconds[m] > 0.05 ? lastSeconds[m] : 0.85;

        auto renderPopup = [&](const Surface& s) {
            const auto& T = s.T();
            if (glass) {
                s.glassPanel(0.5f, 0.5f, float(W) - 1.f, float(H) - 1.f, T.glassWashCol, BYTE(std::min<int>(255, int(T.glassWashAlpha) + 46)), 10.f, false, true);
            } else {
                s.fill(0, 0, W, H, T.cardBg);
                s.round(0.5f, 0.5f, float(W) - 1.f, float(H) - 1.f, T.cardBg, T.strongBorder, 10.f);
            }

            // Header
            s.drawEmblem(12, 10, 22);
            s.txt(popBrandFont, T.inkPrimary, L"FlowScope", 40, 10, 96, 22);
            const std::wstring modeLabel = (m == 0) ? L"Clash 模式" : L"Windows 全局";
            const int modeW = std::max(98, s.measure(popPillFont, modeLabel) + 20);
            popModeRect = {W - 12 - modeW, 10, W - 12, 32};
            s.pill(popPillFont, modeLabel,
                   popModeRect.left, popModeRect.top, modeW, 22,
                   T.accentTint, T.accentTintBorder, T.accentBlue, 11.f);
            s.line(12, 40, W - 12, 40, T.dividerCol);

            // Speed strip + mini trend wave
            if (glass) {
                s.glassPanel(12.f, 46.f, float(W - 24), 68.f, T.glassCardCol, T.glassCardAlpha, 12.f, false, true);
            } else {
                s.round(12.f, 46.f, float(W - 24), 68.f, T.softBg, T.borderCol, 8.f);
            }
            const int half = (W - 24) / 2;
            s.txt(popMetaFont, T.inkMuted, L"↓ 实时下载", 22, 50, half - 14, 15);
            s.txt(popNumFont, T.downColor, units(double(liveBytes[m].down) / sec, true), 22, 65, half - 14, 18);
            s.line(12 + half, 52, 12 + half, 82, T.dividerCol);
            s.txt(popMetaFont, T.inkMuted, L"↑ 实时上传", 22 + half, 50, half - 14, 15);
            s.txt(popNumFont, T.upColor, units(double(liveBytes[m].up) / sec, true), 22 + half, 65, half - 14, 18);
            double pPeak = 1024.0;
            for (const auto& r : rateHistory[m]) pPeak = std::max({pPeak, r.down, r.up});
            drawTrafficCurves(s, rateHistory[m], 20, 86, W - 20, 110, niceBytesScale(uint64_t(std::ceil(pPeak))));

            s.txt(popMetaFont, T.inkMuted, L"今日用量", 14, 120, 160, 16);
            s.txt(popMetaFont, T.inkFaint, units(double(todayTotals[m].total())), W - 140, 120, 126, 16, DT_RIGHT);

            popAppRects.clear();
            popAppPaths.clear();
            paintedPopupMode = m;
            const auto topApps = topAppsByUsage(todayApps[m], 5);
            const int rowStartY = 138;
            const int rowH = 22;
            const int count = int(topApps.size());
            if (count == 0) {
                s.txt(popMetaFont, T.inkFaint, modeLive[m] ? L"暂无活跃流量" : modeStatus[m], 14, rowStartY, W - 28, rowH * 4, DT_CENTER);
            } else {
                const uint64_t topMax = topApps.front().second.total();
                for (int i = 0; i < count; ++i) {
                    const int ry = rowStartY + i * rowH;
                    RECT rr{12, ry, W - 12, ry + rowH};
                    popAppRects.push_back(rr);
                    const auto& [path, total] = topApps[size_t(i)];
                    popAppPaths.push_back(path);
                    if (i == popHoverApp) {
                        s.round(float(rr.left), float(rr.top), float(W - 24), float(rowH), T.hoverBg, T.hoverBg, 7.f, glass ? 140 : 255, 0.f, 0);
                    }
                    const float sh = std::clamp(float(double(total.total()) / double(topMax)), 0.f, 1.f);
                    const float barW = float(W - 36) * sh;
                    if (barW > 2.f) {
                        const float df = float(double(total.down) / double(total.total()));
                        const float dw = barW * df;
                        if (dw > 0.5f) s.round(18.f, float(ry + rowH - 3), dw, 2.5f, T.downColor, T.downColor, 1.2f, 180, 0.f, 0);
                        if (barW - dw > 0.5f) s.round(18.f + dw, float(ry + rowH - 3), barW - dw, 2.5f, T.upColor, T.upColor, 1.2f, 180, 0.f, 0);
                    }
                    s.txt(popMetaFont, T.inkPrimary, formatAppName(path), 18, ry, W - 126, rowH - 2);
                    s.txt(popMonoFont, T.inkSecondary, units(double(total.total())), W - 104, ry, 86, rowH - 2, DT_RIGHT);
                }
            }

            // Open main window footer CTA
            popOpenRect = {12, H - 36, W - 12, H - 10};
            if (glass) {
                s.glassPanel(float(popOpenRect.left), float(popOpenRect.top), float(W - 24), 26.f, T.accentTint, 185, 13.f, false, true);
            } else {
                s.round(float(popOpenRect.left), float(popOpenRect.top), float(W - 24), 26.f, T.accentTint, T.accentTintBorder, 7.f);
            }
            s.txt(popBoldFont, T.accentBlue, L"打开 FlowScope 主界面", popOpenRect.left, popOpenRect.top, W - 24, 26, DT_CENTER);
        };

        if (glass) {
            for (int row = 0; row < ph; ++row) {
                std::memset(popBackPixels + size_t(row) * size_t(popBackAllocW), 0, size_t(pw) * sizeof(uint32_t));
            }
            Gdiplus::Bitmap popGdip(pw, ph, popBackAllocW * 4, PixelFormat32bppPARGB, reinterpret_cast<BYTE*>(popBackPixels));
            Gdiplus::Graphics gfx(&popGdip);
            gfx.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
            gfx.SetPixelOffsetMode(Gdiplus::PixelOffsetModeHighQuality);
            gfx.SetTextRenderingHint(Gdiplus::TextRenderingHintAntiAliasGridFit);
            Surface s{popBackDc, &gfx, theme, popupDpi, float(popupDpi) / 96.f, true, &textCache,
                      RECT{0, 0, W + 4, H + 4}, false,
                      popBackPixels, pw, ph, popBackAllocW, RECT{0, 0, pw, ph}, &textScratchDib, emblemBmp.get()};
            renderPopup(s);
        } else {
            Gdiplus::Graphics gfx(popBackDc);
            gfx.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
            gfx.SetPixelOffsetMode(Gdiplus::PixelOffsetModeHighQuality);
            Surface s{popBackDc, &gfx, theme, popupDpi, float(popupDpi) / 96.f, false, &textCache,
                      RECT{0, 0, W + 4, H + 4}, false,
                      nullptr, 0, 0, 0, RECT{0, 0, pw, ph}, nullptr, emblemBmp.get()};
            renderPopup(s);
        }

        BitBlt(hdc, 0, 0, pw, ph, popBackDc, 0, 0, SRCCOPY);
        EndPaint(popup, &ps);
    }

    void showPopupAt(POINT pt) {
        if (!popup) return;
        checkLocalDay();
        const UINT monDpi = queryMonitorDpiAt(pt, dpi);
        if (monDpi != popupDpi) {
            popupDpi = monDpi;
            rebuildPopupFonts();
            releasePopupBackbuffer();
        }
        const int pw = popPx(318);
        const int ph = popPx(296);
        HMONITOR mon = MonitorFromPoint(pt, MONITOR_DEFAULTTONEAREST);
        MONITORINFO mi{};
        mi.cbSize = sizeof(mi);
        int x = pt.x - pw / 2;
        int y = pt.y - ph - popPx(8);
        if (mon && GetMonitorInfoW(mon, &mi)) {
            const RECT wa = mi.rcWork;
            x = std::clamp(x, int(wa.left + 8), std::max(int(wa.left + 8), int(wa.right - pw - 8)));
            if (y < wa.top + 8) y = std::min(int(pt.y + popPx(8)), int(wa.bottom - ph - 8));
            y = std::clamp(y, int(wa.top + 8), std::max(int(wa.top + 8), int(wa.bottom - ph - 8)));
        }
        popHoverApp = -1;
        SetWindowPos(popup, HWND_TOPMOST, x, y, pw, ph, SWP_SHOWWINDOW);
        SetForegroundWindow(popup);
        InvalidateRect(popup, nullptr, FALSE);
    }

    void showCaptionSystemMenu(POINT screenPt) {
        if (!hwnd) return;
        const bool zoomed = IsZoomed(hwnd) != FALSE;
        HMENU menu = CreatePopupMenu();
        if (!menu) return;
        AppendMenuW(menu, MF_STRING | (zoomed ? 0 : MF_GRAYED), SC_RESTORE, L"还原(&R)");
        AppendMenuW(menu, MF_STRING | (zoomed ? MF_GRAYED : 0), SC_MOVE, L"移动(&M)");
        AppendMenuW(menu, MF_STRING | (zoomed ? MF_GRAYED : 0), SC_SIZE, L"大小(&S)");
        AppendMenuW(menu, MF_STRING, SC_MINIMIZE, L"最小化(&N)");
        AppendMenuW(menu, MF_STRING | (zoomed ? MF_GRAYED : 0), SC_MAXIMIZE, L"最大化(&X)");
        AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
        AppendMenuW(menu, MF_STRING, SC_CLOSE, L"关闭(&C)\tAlt+F4");
        SetMenuDefaultItem(menu, SC_CLOSE, FALSE);
        SetForegroundWindow(hwnd);
        const UINT cmd = TrackPopupMenu(menu, TPM_LEFTALIGN | TPM_TOPALIGN | TPM_RIGHTBUTTON | TPM_RETURNCMD,
                                        screenPt.x, screenPt.y, 0, hwnd, nullptr);
        DestroyMenu(menu);
        if (cmd == SC_RESTORE) ShowWindow(hwnd, SW_RESTORE);
        else if (cmd == SC_MINIMIZE) ShowWindow(hwnd, SW_MINIMIZE);
        else if (cmd == SC_MAXIMIZE) ShowWindow(hwnd, SW_MAXIMIZE);
        else if (cmd == SC_CLOSE) PostMessageW(hwnd, WM_CLOSE, 0, 0);
        else if (cmd == SC_MOVE || cmd == SC_SIZE) PostMessageW(hwnd, WM_SYSCOMMAND, WPARAM(cmd), 0);
    }

    void showTrayMenu() {
        POINT pt{};
        GetCursorPos(&pt);
        HMENU menu = CreatePopupMenu();
        AppendMenuW(menu, MF_STRING, trayOpenId, L"打开主界面");
        AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
        AppendMenuW(menu, MF_STRING | (!globalMode ? MF_CHECKED : 0), trayClashId, L"Clash 代理模式");
        AppendMenuW(menu, MF_STRING | (globalMode ? MF_CHECKED : 0), trayWindowsId, L"Windows 全局模式");
        AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
        AppendMenuW(menu, MF_STRING, trayCheckUpdateId, L"检查更新");
        AppendMenuW(menu, MF_STRING, traySettingsId, L"设置");
        AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
        AppendMenuW(menu, MF_STRING, trayExitId, L"退出 FlowScope");
        SetForegroundWindow(hwnd);
        TrackPopupMenu(menu, TPM_RIGHTBUTTON | TPM_BOTTOMALIGN, pt.x, pt.y, 0, hwnd, nullptr);
        DestroyMenu(menu);
    }

    void refreshDateCaptions() {
        dateCaptions[0] = L"开始  " + dateLabel(customDates[0]);
        dateCaptions[1] = L"结束  " + dateLabel(customDates[1]);
    }

    void closeHistoryCalendar() {
        if (historyCalendar && IsWindowVisible(historyCalendar)) ShowWindow(historyCalendar, SW_HIDE);
    }

    void acceptHistoryDate(int selected) {
        customDates[dateEndpoint] = selected;
        if (customDates[0] > customDates[1]) customDates[1 - dateEndpoint] = customDates[dateEndpoint];
        refreshDateCaptions();
        closeHistoryCalendar();
        SetFocus(hwnd);
        drillDay = 0; drillHour = -1;
        getHistory(false);
    }

    // The grid uses real buttons so keyboard focus and full date names are available to assistive tools.
    enum { calTitle = 1, calPrev, calNext, calToday, calGrid, calCount = 42,
           calW = 304, calH = 328, calPad = 12, calGridY = 74, calCellW = 40, calCellH = 33 };

    int64_t calendarGridStart() const {
        const auto first = fs_chart::dayKeyToSerial(calendarCursor / 100 * 100 + 1);
        // 1970-01-01 was a Thursday (Monday = 0), including dates before the epoch.
        return first - ((first + 3) % 7 + 7) % 7;
    }

    int calendarCursorId() const {
        return calGrid + (calendarMonths ? calendarCursor / 100 % 100 - 1 :
            int(fs_chart::dayKeyToSerial(calendarCursor) - calendarGridStart()));
    }

    void moveCalendarMonths(int delta) {
        const int monthIndex = std::clamp(calendarCursor / 10000 * 12 + calendarCursor / 100 % 100 - 1 + delta,
                                          1601 * 12, 9999 * 12 + 11);
        const int year = monthIndex / 12, month = monthIndex % 12 + 1;
        const auto nextMonth = fs_chart::daysFromCivil(year + (month == 12), month % 12 + 1, 1);
        calendarCursor = year * 10000 + month * 100 + std::min(calendarCursor % 100, fs_chart::serialToDayKey(nextMonth - 1) % 100);
    }

    std::wstring calendarHeading() const {
        auto title = std::to_wstring(calendarCursor / 10000) + L" 年";
        if (!calendarMonths) title += L" " + std::to_wstring(calendarCursor / 100 % 100) + L" 月";
        return title;
    }

    void layoutCalendar() {
        const auto start = calendarGridStart();
        auto place = [&](int id, const std::wstring& name, int x, int y, int w, int h, bool enabled = true) {
            HWND button = GetDlgItem(historyCalendar, id);
            SetWindowTextW(button, name.c_str());
            EnableWindow(button, enabled);
            SetWindowPos(button, nullptr, px(x), px(y), px(x + w) - px(x), px(y + h) - px(y),
                         SWP_NOZORDER | SWP_NOACTIVATE | SWP_SHOWWINDOW);
        };
        place(calTitle, calendarHeading(), 12, 10, 146, 34);
        const int period = calendarCursor / (calendarMonths ? 10000 : 100);
        place(calPrev, calendarMonths ? L"上一年" : L"上个月", 220, 10, 32, 34, period > (calendarMonths ? 1601 : 160101));
        place(calNext, calendarMonths ? L"下一年" : L"下个月", 258, 10, 32, 34, period < (calendarMonths ? 9999 : 999912));
        place(calToday, L"今天", 234, 287, 56, 30);
        for (int i = 0; i < calCount; ++i) {
            if (!calendarMonths) {
                const int key = fs_chart::serialToDayKey(start + i);
                place(calGrid + i, dateLabel(key), calPad + i % 7 * calCellW, calGridY + i / 7 * calCellH,
                      calCellW, calCellH, key >= 16010101 && key <= 99991231);
            } else if (i < 12) {
                place(calGrid + i, std::to_wstring(i + 1) + L" 月", 14 + i % 3 * 92, 56 + i / 3 * 54, 92, 54);
            } else {
                ShowWindow(GetDlgItem(historyCalendar, calGrid + i), SW_HIDE);
            }
        }
        RedrawWindow(historyCalendar, nullptr, nullptr, RDW_INVALIDATE | RDW_ALLCHILDREN);
    }

    void paintCalendar(HDC dc, const DRAWITEMSTRUCT* item = nullptr) {
        Gdiplus::Graphics gfx(dc);
        gfx.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
        Surface s{dc, &gfx, theme, dpi, float(dpi) / 96.f};
        const auto& t = *theme;
        if (!item) {
            s.fill(0, 0, calW, calH, t.cardBg);
            s.round(0, 0, calW, calH, t.cardBg, t.borderCol, 12.f);
            if (!calendarMonths) {
                constexpr wchar_t weekdays[] = L"一二三四五六日";
                for (int i = 0; i < 7; ++i)
                    s.txt(metaFont, t.inkMuted, std::wstring(1, weekdays[i]), calPad + calCellW * i, 48, calCellW, 22, DT_CENTER);
            }
            s.line(16, 279, calW - 16, 279, t.dividerCol);
            s.txt(metaFont, t.inkSecondary, dateCaptions[dateEndpoint], 18, 287, 205, 30);
            return;
        }
        const int id = int(item->CtlID), w = logical(item->rcItem.right), h = logical(item->rcItem.bottom);
        const bool grid = id >= calGrid;
        const int key = grid ? fs_chart::serialToDayKey(calendarGridStart() + id - calGrid) : 0;
        const int saved = customDates[dateEndpoint];
        const bool selected = grid && (calendarMonths ? calendarCursor / 10000 == saved / 10000 && id - calGrid + 1 == saved / 100 % 100 : key == saved);
        const bool today = grid && !calendarMonths && key == calendarToday;
        const bool hot = (SendMessageW(item->hwndItem, BM_GETSTATE, 0, 0) & BST_HOT) != 0;
        const bool focused = (item->itemState & ODS_FOCUS) && !(item->itemState & ODS_NOFOCUSRECT);
        s.fill(0, 0, w + 1, h + 1, t.cardBg);
        COLORREF bg = t.cardBg, fg = t.inkPrimary;
        if (selected) { bg = t.accentBlue; fg = t.onAccent; }
        else if (id == calToday) { bg = hot ? t.accentTintHover : t.accentTint; fg = t.accentBlue; }
        else if (hot || (item->itemState & ODS_SELECTED)) bg = t.hoverBg;
        if ((item->itemState & ODS_DISABLED) || (grid && !calendarMonths && key / 100 != calendarCursor / 100)) fg = t.inkMuted;
        const int insetX = grid && !calendarMonths ? (w - 30) / 2 : 2;
        const int insetY = grid && calendarMonths ? 7 : 2;
        s.round(float(insetX), float(insetY), float(w - 2 * insetX), float(h - 2 * insetY), bg, t.accentBlue,
                grid && !calendarMonths ? 15.f : 8.f, 255, focused && !selected ? 1.f : 0.f);
        auto chevron = [&](int cx, int cy, int dx, int dy) {
            Gdiplus::Pen pen(gdipColor(fg, 255), 1.6f * s.scale);
            pen.SetLineJoin(Gdiplus::LineJoinRound);
            Gdiplus::PointF pts[]{{(cx - dx - dy) * s.scale, (cy - dy + dx) * s.scale},
                                  {(cx + dx) * s.scale, (cy + dy) * s.scale},
                                  {(cx - dx + dy) * s.scale, (cy - dy - dx) * s.scale}};
            gfx.DrawLines(&pen, pts, 3);
        };
        if (id == calPrev || id == calNext) {
            chevron(w / 2, h / 2, id == calPrev ? -3 : 3, 0);
        } else if (id == calTitle) {
            const auto heading = calendarHeading();
            s.txt(brandFont, fg, heading, 7, 0, w - 22, h);
            chevron(s.measure(brandFont, heading) + 19, h / 2, 0, calendarMonths ? -2 : 2);
        } else {
            const auto label = !grid ? L"今天" : calendarMonths ? std::to_wstring(id - calGrid + 1) + L" 月" : std::to_wstring(key % 100);
            s.txt(grid && !calendarMonths ? boldFont : titleFont, fg, label, 0, today ? -2 : 0, w, h, DT_CENTER);
            if (today) s.dot(w / 2.f, h / 2.f + 8.f, 1.6f, selected ? t.onAccent : t.accentBlue);
        }
    }

    void calendarAction(int id) {
        if (id == calToday) { acceptHistoryDate(localDay()); return; }
        if (id == calTitle) calendarMonths = !calendarMonths;
        else if (id == calPrev || id == calNext) moveCalendarMonths((id == calPrev ? -1 : 1) * (calendarMonths ? 12 : 1));
        else if (id >= calGrid && id < calGrid + calCount) {
            if (!calendarMonths) { acceptHistoryDate(fs_chart::serialToDayKey(calendarGridStart() + id - calGrid)); return; }
            moveCalendarMonths(id - calGrid + 1 - calendarCursor / 100 % 100);
            calendarMonths = false;
        } else return;
        layoutCalendar();
        if (id >= calGrid) SetFocus(GetDlgItem(historyCalendar, calendarCursorId()));
    }

    bool calendarKey(WPARAM key, int id) {
        const int step = calendarMonths ? 3 : 7;
        switch (key) {
        case VK_ESCAPE: closeHistoryCalendar(); SetFocus(hwnd); return true;
        case VK_RETURN: calendarAction(id); return true;
        case VK_TAB: {
            const int order[]{calTitle, calPrev, calNext, calendarCursorId(), calToday};
            int i = 0;
            while (i < 5 && order[i] != id) ++i;
            HWND target{};
            do { i = (i + ((GetKeyState(VK_SHIFT) < 0) ? 4 : 1)) % 5; target = GetDlgItem(historyCalendar, order[i]); }
            while (!IsWindowEnabled(target));
            SetFocus(target); return true;
        }
        case VK_PRIOR: case VK_NEXT:
            moveCalendarMonths((key == VK_PRIOR ? -1 : 1) * (calendarMonths || GetKeyState(VK_CONTROL) < 0 ? 12 : 1));
            break;
        case VK_LEFT: case VK_RIGHT: case VK_UP: case VK_DOWN: {
            const int delta = key == VK_LEFT ? -1 : key == VK_RIGHT ? 1 : key == VK_UP ? -step : step;
            if (calendarMonths) moveCalendarMonths(delta);
            else calendarCursor = std::clamp(fs_chart::serialToDayKey(fs_chart::dayKeyToSerial(calendarCursor) + delta), 16010101, 99991231);
            break;
        }
        default: return false;
        }
        layoutCalendar();
        SetFocus(GetDlgItem(historyCalendar, calendarCursorId()));
        return true;
    }

    static LRESULT CALLBACK calendarButtonProc(HWND button, UINT msg, WPARAM wp, LPARAM lp, UINT_PTR, DWORD_PTR data) {
        if (msg == WM_KEYDOWN) {
            auto* self = reinterpret_cast<Dashboard*>(data);
            SendMessageW(self->historyCalendar, WM_CHANGEUISTATE, MAKEWPARAM(UIS_CLEAR, UISF_HIDEFOCUS), 0);
            if (self->calendarKey(wp, GetDlgCtrlID(button))) return 0;
        }
        return DefSubclassProc(button, msg, wp, lp);
    }

    static LRESULT CALLBACK historyCalendarProc(HWND cal, UINT msg, WPARAM wp, LPARAM lp) {
        auto* self = reinterpret_cast<Dashboard*>(GetWindowLongPtrW(cal, GWLP_USERDATA));
        if (msg == WM_NCCREATE) {
            self = static_cast<Dashboard*>(reinterpret_cast<CREATESTRUCTW*>(lp)->lpCreateParams);
            SetWindowLongPtrW(cal, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
        }
        if (!self) return DefWindowProcW(cal, msg, wp, lp);
        switch (msg) {
        case WM_CREATE:
            for (int id = calTitle; id < calGrid + calCount; ++id) {
                auto button = CreateWindowExW(0, L"BUTTON", L"", WS_CHILD | BS_OWNERDRAW, 0, 0, 1, 1,
                                              cal, reinterpret_cast<HMENU>(INT_PTR(id)), self->instance, nullptr);
                if (!button || !SetWindowSubclass(button, calendarButtonProc, 1, reinterpret_cast<DWORD_PTR>(self))) return -1;
            }
            return 0;
        case WM_ERASEBKGND: return 1;
        case WM_PAINT: {
            PAINTSTRUCT ps{};
            self->paintCalendar(BeginPaint(cal, &ps)); EndPaint(cal, &ps); return 0;
        }
        case WM_PRINTCLIENT: self->paintCalendar(reinterpret_cast<HDC>(wp)); return 0;
        case WM_DRAWITEM: {
            const auto* item = reinterpret_cast<const DRAWITEMSTRUCT*>(lp);
            self->paintCalendar(item->hDC, item); return TRUE;
        }
        case WM_COMMAND:
            if (HIWORD(wp) == BN_CLICKED) self->calendarAction(LOWORD(wp));
            return 0;
        case WM_KEYDOWN: if (self->calendarKey(wp, self->calendarCursorId())) return 0; break;
        case WM_ACTIVATE: if (LOWORD(wp) == WA_INACTIVE) self->closeHistoryCalendar(); break;
        case WM_CLOSE: self->closeHistoryCalendar(); return 0;
        case WM_NCDESTROY: self->historyCalendar = nullptr; break;
        }
        return DefWindowProcW(cal, msg, wp, lp);
    }

    void openHistoryCalendar(int endpoint) {
        if (tab != 1 || historySpan != 3) return;
        dateEndpoint = endpoint;
        triggerSegAnim(historyDatesGroup);
        if (!historyCalendar) {
            historyCalendar = CreateWindowExW(WS_EX_TOOLWINDOW | WS_EX_COMPOSITED, calendarClass, L"", WS_POPUP | WS_CLIPCHILDREN,
                0, 0, 1, 1, hwnd, nullptr, instance, this);
            if (!historyCalendar) return;
        }
        calendarMonths = false;
        calendarCursor = customDates[endpoint];
        calendarToday = localDay();
        SetWindowTextW(historyCalendar, endpoint ? L"选择结束日期" : L"选择开始日期");
        layoutCalendar();
        const auto group = buildSegGroupLayout(historyDatesGroup, clientLogicalWidth());
        const auto& item = group.items[endpoint];
        const int width = px(calW), height = px(calH);
        POINT anchor{px(item.x + item.w) - width, px(group.trackY + group.trackH + 6)};
        ClientToScreen(hwnd, &anchor);
        MONITORINFO info{sizeof(info), {}, {}, 0};
        GetMonitorInfoW(MonitorFromPoint(anchor, MONITOR_DEFAULTTONEAREST), &info);
        const int x = std::clamp<int>(anchor.x, info.rcWork.left, std::max<int>(info.rcWork.left, info.rcWork.right - width));
        const int y = anchor.y + height <= info.rcWork.bottom ? anchor.y : std::max<int>(info.rcWork.top, anchor.y - px(group.trackH + 8) - height);
        if (auto region = CreateRoundRectRgn(0, 0, width + 1, height + 1, px(24), px(24))) {
            if (!SetWindowRgn(historyCalendar, region, FALSE)) DeleteObject(region);
        }
        SetWindowPos(historyCalendar, HWND_TOP, x, y, width, height, SWP_SHOWWINDOW);
        SetFocus(GetDlgItem(historyCalendar, calendarCursorId()));
    }

    std::wstring ctxPath, ctxName;
    void showAppContextMenu(POINT screenPt, const std::wstring& path, const std::wstring& displayName, bool includeViewHistory) {
        ctxPath = path;
        ctxName = displayName;
        const bool hasValidPath = !path.empty() && path != unknown;
        const bool fileExists = hasValidPath && GetFileAttributesW(path.c_str()) != INVALID_FILE_ATTRIBUTES;
        HMENU menu = CreatePopupMenu();
        AppendMenuW(menu, MF_STRING, ctxCopyNameId, L"复制应用名称");
        AppendMenuW(menu, MF_STRING | (hasValidPath ? 0 : MF_GRAYED), ctxCopyPathId, L"复制完整路径");
        AppendMenuW(menu, MF_STRING | (fileExists ? 0 : MF_GRAYED), ctxOpenFolderId, L"打开文件所在位置");
        if (includeViewHistory) {
            AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
            AppendMenuW(menu, MF_STRING, ctxViewHistoryId, L"在历史中查看此应用");
        }
        TrackPopupMenu(menu, TPM_LEFTALIGN | TPM_TOPALIGN | TPM_RIGHTBUTTON, screenPt.x, screenPt.y, 0, hwnd, nullptr);
        DestroyMenu(menu);
    }

    LRESULT popupMessage(UINT msg, WPARAM wp, LPARAM lp) {
        switch (msg) {
        case WM_ERASEBKGND:
            return 1;
        case WM_PAINT:
            drawPopup();
            return 0;
        case WM_DPICHANGED: {
            const UINT newDpi = HIWORD(wp);
            if (newDpi >= 72 && newDpi != popupDpi) {
                popupDpi = newDpi;
                rebuildPopupFonts();
                releasePopupBackbuffer();
            }
            if (const auto* suggested = reinterpret_cast<const RECT*>(lp)) {
                SetWindowPos(popup, nullptr, suggested->left, suggested->top,
                             suggested->right - suggested->left, suggested->bottom - suggested->top,
                             SWP_NOZORDER | SWP_NOACTIVATE);
            }
            InvalidateRect(popup, nullptr, FALSE);
            return 0;
        }
        case WM_MOUSEMOVE: {
            POINT pt{popLogical(GET_X_LPARAM(lp)), popLogical(GET_Y_LPARAM(lp))};
            int hov = -1;
            for (int i = 0; i < int(popAppRects.size()); ++i) {
                if (PtInRect(&popAppRects[size_t(i)], pt)) { hov = i; break; }
            }
            if (hov != popHoverApp) {
                popHoverApp = hov;
                InvalidateRect(popup, nullptr, FALSE);
            }
            return 0;
        }
        case WM_LBUTTONUP: {
            POINT pt{popLogical(GET_X_LPARAM(lp)), popLogical(GET_Y_LPARAM(lp))};
            if (PtInRect(&popModeRect, pt)) {
                globalMode = !globalMode;
                refreshDailyUsage(localDay());
                rebuildRealtimeRows();
                updateTrayTooltip();
                triggerSegAnim(1);
                InvalidateRect(popup, nullptr, FALSE);
                if (hwnd && IsWindowVisible(hwnd)) InvalidateRect(hwnd, nullptr, FALSE);
                return 0;
            }
            if (PtInRect(&popOpenRect, pt)) {
                showMainWindow(0);
                return 0;
            }
            for (size_t i = 0; i < popAppRects.size(); ++i) {
                if (PtInRect(&popAppRects[i], pt)) {
                    openAppHistory(popAppPaths[i], paintedPopupMode);
                    return 0;
                }
            }
            return 0;
        }
        case WM_ACTIVATE:
            if (LOWORD(wp) == WA_INACTIVE) ShowWindow(popup, SW_HIDE);
            return 0;
        }
        return DefWindowProcW(popup, msg, wp, lp);
    }

    int curveSlotAt(POINT pt) const {
        if (tab != 0 || !PtInRect(&samplePlot, pt)) return -1;
        return MulDiv(int(pt.x - samplePlot.left), 69, std::max(1, int(samplePlot.right - samplePlot.left - 1)));
    }

    void setCurveHover(int slot) {
        if (hoverSlot == slot) return;
        hoverSlot = slot;
        if (pinnedSample < 0) invalidateLogicalRect(samplePlot, 32);
    }

    void onMouseMove(int mx, int my) {
        if (!trackingMouseLeave) {
            TRACKMOUSEEVENT tme{sizeof(tme), TME_LEAVE, hwnd, 0};
            if (TrackMouseEvent(&tme)) trackingMouseLeave = true;
        }
        const POINT pt{logical(mx), logical(my)};

        setCurveHover(curveSlotAt(pt));

        if (capDown >= 0) {
            const int ch = hitTestCaption(pt, clientLogicalWidth());
            const int nextHov = (ch == capDown) ? capDown : -1;
            if (nextHov != capHover) {
                capHover = nextHov;
                invalidateCaptionButtons();
            }
            return;
        }

        if (segDownGroup >= 0) {
            const int dg = segDownGroup;
            const auto G = buildSegGroupLayout(dg, clientLogicalWidth());
            if (G.visible && G.count > 0) {
                auto& a = segAnim[dg];
                if (!a.init) snapSegAnim(dg);
                if (!segDragging && std::abs(int(pt.x) - segDragStartX) >= 4) {
                    segDragging = true;
                    const float thumbLeft = float(G.trackX) + a.x;
                    if (float(segDragStartX) >= thumbLeft && float(segDragStartX) <= thumbLeft + a.w) {
                        segDragOffsetX = float(segDragStartX) - thumbLeft;
                    } else {
                        segDragOffsetX = a.w * 0.5f;
                    }
                }
                if (segDragging) {
                    const float rawX = float(pt.x) - float(G.trackX) - segDragOffsetX;
                    const float thumbCx = float(G.trackX) + rawX + a.w * 0.5f;
                    int bestIdx = 0;
                    float bestDist = 1e9f;
                    for (int i = 0; i < G.count; ++i) {
                        const float icx = float(G.items[i].x) + float(G.items[i].w) * 0.5f;
                        const float dist = std::fabs(thumbCx - icx);
                        if (dist < bestDist) { bestDist = dist; bestIdx = i; }
                    }
                    const float targetW = float(G.items[bestIdx].w);
                    const float minRelX = 2.f;
                    const float maxRelX = std::max(minRelX, float(G.trackW) - targetW - 2.f);
                    float clampedX = rawX;
                    if (clampedX < minRelX) clampedX = minRelX + (clampedX - minRelX) * 0.18f;
                    else if (clampedX > maxRelX) clampedX = maxRelX + (clampedX - maxRelX) * 0.18f;
                    clampedX = std::clamp(clampedX, minRelX - 3.f, maxRelX + 3.f);

                    segDragHoverIdx = bestIdx;
                    segHoverGroup = dg;
                    segHoverIdx = bestIdx;
                    segDragTargetX = clampedX;
                    segDragTargetW = targetW;
                    startSegAnimLoop();
                    invalidateSegGroup(dg);
                } else {
                    int hg = -1, hi = -1;
                    hitTestSeg(pt, hg, hi);
                    const int nextIdx = (hg == dg) ? hi : -1;
                    if (nextIdx != segHoverIdx || segHoverGroup != dg) {
                        segHoverGroup = (nextIdx >= 0) ? dg : -1;
                        segHoverIdx = nextIdx;
                        invalidateSegGroup(dg);
                    }
                }
            }
            return;
        }

        if (rtDraggingScroll && tab == 0 && rtMaxScrollPx > 0) {
            const int trackH = std::max(1, int(rtScrollTrackRect.bottom - rtScrollTrackRect.top));
            const int thumbH = std::max(1, int(rtScrollThumbRect.bottom - rtScrollThumbRect.top));
            const int travel = std::max(1, trackH - thumbH);
            const int desiredTop = std::clamp(int(pt.y) - rtDragGrabOffset, int(rtScrollTrackRect.top), int(rtScrollTrackRect.top) + travel);
            const float nextPx = std::clamp(float(double(desiredTop - rtScrollTrackRect.top) * double(rtMaxScrollPx) / double(travel)),
                                            0.f, float(rtMaxScrollPx));
            if (std::fabs(nextPx - rtScrollPx) > 0.25f) {
                setRtScrollImmediate(nextPx);
                invalidateRealtimeListBody();
            }
            return;
        }

        const int nextCap = hitTestCaption(pt, clientLogicalWidth());
        if (nextCap != capHover) {
            capHover = nextCap;
            invalidateCaptionButtons();
        }
        if (nextCap >= 0) {
            if (segHoverGroup != -1 || segHoverIdx != -1) {
                const int oldG = segHoverGroup;
                segHoverGroup = -1; segHoverIdx = -1;
                invalidateSegGroup(oldG);
            }
            if (footerHoverPill != -1) { footerHoverPill = -1; invalidateFooter(); }
            if (rtHoverRow != -1) { const int prevHov = rtHoverRow; rtHoverRow = -1; invalidateRealtimeRow(prevHov); }
            if (chartHoverBucket != -1 || chartHoverLegend != -1) {
                chartHoverBucket = -1; chartHoverLegend = -1; invalidateHistoryChart();
            }
            setTooltipText(nextCap == 0 ? L"最小化" : (nextCap == 1 ? ((hwnd && IsZoomed(hwnd)) ? L"向下还原" : L"最大化") : L"关闭"));
            return;
        }

        int hg = -1, hi = -1;
        hitTestSeg(pt, hg, hi);
        if (hg != segHoverGroup || hi != segHoverIdx) {
            const int oldG = segHoverGroup;
            segHoverGroup = hg;
            segHoverIdx = hi;
            if (oldG >= 0 && oldG != hg) invalidateSegGroup(oldG);
            if (hg >= 0) invalidateSegGroup(hg);
        }
        if (hg >= 0) {
            if (footerHoverPill != -1) { footerHoverPill = -1; invalidateFooter(); }
            if (rtHoverRow != -1) { const int prevHov = rtHoverRow; rtHoverRow = -1; invalidateRealtimeRow(prevHov); }
            if (chartHoverBucket != -1 || chartHoverLegend != -1) {
                chartHoverBucket = -1; chartHoverLegend = -1; invalidateHistoryChart();
            }
            setTooltipText(L"");
            return;
        }

        const int nextFooterPill = PtInRect(&footerCpuRect, pt) ? 0
                                 : (PtInRect(&footerMemRect, pt) ? 1 : -1);
        if (nextFooterPill != footerHoverPill) {
            footerHoverPill = nextFooterPill;
            invalidateFooter();
        }
        if (nextFooterPill >= 0) {
            if (rtHoverRow != -1) { const int prevHov = rtHoverRow; rtHoverRow = -1; invalidateRealtimeRow(prevHov); }
            if (chartHoverBucket != -1 || chartHoverLegend != -1) {
                chartHoverBucket = -1; chartHoverLegend = -1; invalidateHistoryChart();
            }
            showFooterMetricTooltip(nextFooterPill);
            return;
        }

        if (PtInRect(&footerErrorRect, pt)) {
            std::wstring detail;
            {
                std::lock_guard<std::mutex> lk(pendingLock);
                detail = diskErrorDetail;
            }
            setTooltipText(detail.empty() ? L"历史数据库写入异常" : (L"历史数据库异常（点击复制）：\n" + detail));
            return;
        }

        if (tab == 0) {
            int nextHover = -1;
            if (PtInRect(&rtListRect, pt) && !realtimeRows.empty()) {
                const int idx = int(std::floor((float(pt.y - rtListRect.top) + rtScrollPx) / float(std::max(1, rtRowH))));
                if (idx >= 0 && idx < int(realtimeRows.size())) nextHover = idx;
            }
            if (nextHover != rtHoverRow) {
                const int prevHover = rtHoverRow;
                rtHoverRow = nextHover;
                if (prevHover >= 0) invalidateRealtimeRow(prevHover);
                if (rtHoverRow >= 0) invalidateRealtimeRow(rtHoverRow);
            }
            setTooltipText(L"");
            return;
        }

        if (tab == 1 && historyView != 0) {
            int nextLegend = -1;
            for (int i = 0; i < int(chartLegendRects.size()); ++i) {
                if (PtInRect(&chartLegendRects[size_t(i)], pt)) { nextLegend = i; break; }
            }
            int nextBucket = -1;
            if (PtInRect(&chartPlotRect, pt)) {
                const int N = chartModel.singleDayComparison ? int(chartModel.apps.size()) : int(chartModel.buckets.size());
                const int pW = std::max(1, int(chartPlotRect.right - chartPlotRect.left));
                if (N > 0) {
                    nextBucket = std::clamp(int((pt.x - chartPlotRect.left) * N / pW), 0, N - 1);
                }
            }
            if (nextLegend != chartHoverLegend || nextBucket != chartHoverBucket) {
                chartHoverLegend = nextLegend;
                chartHoverBucket = nextBucket;
                invalidateHistoryChart();
            }
            setTooltipText(L"");
            return;
        }

        if (tab == 2 && PtInRect(&updateErrorRect, pt)) {
            const auto detail = currentUpdateErrorDetail();
            setTooltipText(detail.empty() ? L"" : (L"点击复制完整错误详情：\n" + detail));
            return;
        }

        setTooltipText(L"");
    }

    void onMouseLeave() {
        trackingMouseLeave = false;
        setCurveHover(-1);
        if (capDown < 0 && capHover != -1) {
            capHover = -1;
            invalidateCaptionButtons();
        }
        if (segHoverGroup != -1 || segHoverIdx != -1) {
            const int oldG = segHoverGroup;
            segHoverGroup = -1; segHoverIdx = -1;
            invalidateSegGroup(oldG);
        }
        if (rtHoverRow != -1) {
            const int prevHov = rtHoverRow;
            rtHoverRow = -1;
            invalidateRealtimeRow(prevHov);
        }
        if (chartHoverBucket != -1 || chartHoverLegend != -1) {
            chartHoverBucket = -1; chartHoverLegend = -1;
            invalidateHistoryChart();
        }
        if (footerHoverPill != -1) {
            footerHoverPill = -1;
            invalidateFooter();
        }
        setTooltipText(L"");
    }

    void onLButtonDown(int mx, int my) {
        const POINT pt{logical(mx), logical(my)};
        const int ch = hitTestCaption(pt, clientLogicalWidth());
        if (ch >= 0) {
            capDown = ch;
            capHover = ch;
            SetCapture(hwnd);
            invalidateCaptionButtons();
            return;
        }
        int hg = -1, hi = -1;
        if (hitTestSeg(pt, hg, hi)) {
            segDownGroup = hg;
            segDownIdx = hi;
            segHoverGroup = hg;
            segHoverIdx = hi;
            segDragging = false;
            segDragStartX = int(pt.x);
            segDragHoverIdx = hi;
            SetCapture(hwnd);
            if (prefs.glassMode) startSegAnimLoop();
            invalidateSegGroup(hg);
            return;
        }
        RECT curveHit = samplePlot;
        if (pinnedSample >= 0) curveHit.top -= 28;
        if (tab == 0 && shownCurveMode == int(globalMode) && PtInRect(&curveHit, pt) && !shownCurve.empty()) {
            const int slot = curveSlotAt(pt);
            const int index = slot - (70 - int(shownCurve.size()));
            if (pinnedSample >= 0) pinnedSample = -1;
            else if (index >= 0 && index < int(shownCurve.size())) pinnedSample = index;
            invalidateLogicalRect(samplePlot, 32);
            return;
        }
        if (tab == 1 && dayComparison.ready && PtInRect(&comparisonRect, pt)) {
            showComparisonDetails();
            return;
        }
        if (PtInRect(&footerErrorRect, pt)) {
            std::wstring detail;
            {
                std::lock_guard<std::mutex> lk(pendingLock);
                detail = diskErrorDetail;
            }
            if (!detail.empty() && copyTextToClipboard(hwnd, detail)) {
                setSettingsNotice(L"已复制数据库错误信息");
            }
            return;
        }
        if (tab == 2 && PtInRect(&updateErrorRect, pt)) {
            const auto detail = currentUpdateErrorDetail();
            if (!detail.empty() && copyTextToClipboard(hwnd, detail)) {
                setSettingsNotice(L"已复制更新错误详情到剪贴板");
            }
            return;
        }
        if (tab == 0) {
            if (rtMaxScrollPx > 0 && PtInRect(&rtScrollThumbRect, pt)) {
                rtDraggingScroll = true;
                stopRtScrollAnim();
                rtDragGrabOffset = int(pt.y - rtScrollThumbRect.top);
                SetCapture(hwnd);
                invalidateRealtimeListBody();
                return;
            }
            if (rtMaxScrollPx > 0 && PtInRect(&rtScrollTrackRect, pt)) {
                const float pagePx = float(std::max(1, rtVisibleRows) * rtRowH);
                if (pt.y < rtScrollThumbRect.top) scrollRtSmoothTo(rtTargetScrollPx - pagePx);
                else if (pt.y > rtScrollThumbRect.bottom) scrollRtSmoothTo(rtTargetScrollPx + pagePx);
                invalidateRealtimeListBody();
                return;
            }
            for (int c = 0; c < 5; ++c) {
                if (PtInRect(&rtColRects[c], pt)) {
                    if (sortCol == c) sortDesc = !sortDesc;
                    else { sortCol = c; sortDesc = (c != 0); }
                    rebuildRealtimeRows();
                    invalidateRealtimeTable();
                    return;
                }
            }
            if (PtInRect(&rtListRect, pt) && !realtimeRows.empty()) {
                const int idx = int(std::floor((float(pt.y - rtListRect.top) + rtScrollPx) / float(std::max(1, rtRowH))));
                if (idx >= 0 && idx < int(realtimeRows.size())) {
                    const int prevSel = rtSelectedRow;
                    rtSelectedRow = idx;
                    SetFocus(hwnd);
                    if (prevSel >= 0 && prevSel != rtSelectedRow) invalidateRealtimeRow(prevSel);
                    invalidateRealtimeRow(rtSelectedRow);
                }
            }
        }
    }

    void onLButtonUp(int mx, int my) {
        if (capDown >= 0) {
            const int pressed = capDown;
            capDown = -1;
            if (GetCapture() == hwnd) ReleaseCapture();
            const POINT pt{logical(mx), logical(my)};
            const int hit = hitTestCaption(pt, clientLogicalWidth());
            capHover = hit;
            if (hwnd) invalidateCaptionButtons();
            if (hit == pressed) {
                if (pressed == 0) {
                    capHover = -1;
                    ShowWindow(hwnd, SW_MINIMIZE);
                } else if (pressed == 1) {
                    ShowWindow(hwnd, IsZoomed(hwnd) ? SW_RESTORE : SW_MAXIMIZE);
                } else if (pressed == 2) {
                    capHover = -1;
                    PostMessageW(hwnd, WM_CLOSE, 0, 0);
                }
            }
            return;
        }
        if (segDownGroup >= 0) {
            const int dg = segDownGroup;
            const int di = segDownIdx;
            const bool wasDragging = segDragging;
            const int dragIdx = segDragHoverIdx;
            segDownGroup = -1;
            segDownIdx = -1;
            segDragging = false;
            segDragHoverIdx = -1;
            if (GetCapture() == hwnd) ReleaseCapture();
            const POINT pt{logical(mx), logical(my)};
            int hg = -1, hi = -1;
            hitTestSeg(pt, hg, hi);
            segHoverGroup = hg;
            segHoverIdx = hi;
            const auto G = buildSegGroupLayout(dg, clientLogicalWidth());
            int commitIdx = -1;
            if (wasDragging) {
                if (dragIdx >= 0 && dragIdx < G.count) commitIdx = dragIdx;
            } else if (hg == dg && hi == di && di >= 0 && di < G.count) {
                commitIdx = di;
            }
            if (G.visible && commitIdx >= 0 && commitIdx < G.count && (commitIdx != G.activeIdx || dg == historyDatesGroup)) {
                onCommand(G.items[commitIdx].cmdId, BN_CLICKED);
            } else if (G.visible) {
                triggerSegAnim(dg);
            }
            if (hwnd) {
                invalidateSegGroup(dg);
                if (hg >= 0 && hg != dg) invalidateSegGroup(hg);
            }
            return;
        }
        if (rtDraggingScroll) {
            rtDraggingScroll = false;
            if (GetCapture() == hwnd) ReleaseCapture();
            invalidateRealtimeTable();
        }
    }

    void onRButtonUp(int mx, int my) {
        if (tab != 0 || realtimeRows.empty()) return;
        const POINT pt{logical(mx), logical(my)};
        if (!PtInRect(&rtListRect, pt)) return;
        const int idx = int(std::floor((float(pt.y - rtListRect.top) + rtScrollPx) / float(std::max(1, rtRowH))));
        if (idx < 0 || idx >= int(realtimeRows.size())) return;
        const int prevSel = rtSelectedRow;
        rtSelectedRow = idx;
        if (prevSel >= 0 && prevSel != rtSelectedRow) invalidateRealtimeRow(prevSel);
        invalidateRealtimeRow(rtSelectedRow);
        POINT spt{mx, my};
        ClientToScreen(hwnd, &spt);
        showAppContextMenu(spt, realtimeRows[size_t(idx)].path, realtimeRows[size_t(idx)].name, true);
    }

    void onMouseWheel(short delta) {
        if (tab != 0 || rtMaxScrollPx <= 0 || delta == 0) return;
        const float base = rtScrollAnimRunning ? rtTargetScrollPx : rtScrollPx;
        const float stepPx = (-float(delta) / 120.f) * float(rtRowH * 3);
        const float nextTarget = std::clamp(base + stepPx, 0.f, float(rtMaxScrollPx));
        if (std::fabs(nextTarget - rtScrollPx) > 0.25f) {
            scrollRtSmoothTo(nextTarget);
            invalidateRealtimeListBody();
        }
    }

    void onKeyDown(WPARAM vk) {
        if (GetKeyState(VK_CONTROL) & 0x8000) {
            if (vk == '1') { switchTab(0); return; }
            if (vk == '2') { switchTab(1); return; }
            if (vk == '3') { switchTab(2); return; }
        }
        if (vk == 'F' && (GetKeyState(VK_CONTROL) & 0x8000) && (tab == 0 || tab == 1) && searchBox) {
            SetFocus(searchBox);
            SendMessageW(searchBox, EM_SETSEL, 0, -1);
            return;
        }
        if (vk == VK_ESCAPE && tab == 0 && !realtimeQuery.empty()) {
            SetWindowTextW(searchBox, L"");
            return;
        }
        if (tab != 0 || realtimeRows.empty() || GetFocus() == searchBox) return;
        const int n = int(realtimeRows.size());
        int sel = rtSelectedRow;
        switch (vk) {
        case VK_UP: sel = (sel <= 0) ? 0 : (sel - 1); break;
        case VK_DOWN: sel = (sel < 0) ? 0 : std::min(n - 1, sel + 1); break;
        case VK_PRIOR: sel = std::max(0, (sel < 0 ? 0 : sel) - std::max(1, rtVisibleRows - 1)); break;
        case VK_NEXT: sel = std::min(n - 1, (sel < 0 ? 0 : sel) + std::max(1, rtVisibleRows - 1)); break;
        case VK_HOME: sel = 0; break;
        case VK_END: sel = n - 1; break;
        case VK_APPS:
            if (sel >= 0 && sel < n) {
                const int ry = rtListRect.top + int(std::lround(float(sel * rtRowH) - rtScrollPx)) + rtRowH / 2;
                POINT spt{px(rtListRect.left + 80), px(ry)};
                ClientToScreen(hwnd, &spt);
                showAppContextMenu(spt, realtimeRows[size_t(sel)].path, realtimeRows[size_t(sel)].name, true);
            }
            return;
        default: return;
        }
        const int prevSel = rtSelectedRow;
        rtSelectedRow = sel;
        const int listH = std::max(rtRowH, int(rtListRect.bottom - rtListRect.top));
        const float rowTop = float(sel * rtRowH);
        const float rowBot = rowTop + float(rtRowH);
        bool scrolled = false;
        if (rowTop < rtTargetScrollPx) {
            scrollRtSmoothTo(rowTop);
            scrolled = true;
        } else if (rowBot > rtTargetScrollPx + float(listH)) {
            scrollRtSmoothTo(rowBot - float(listH));
            scrolled = true;
        }
        if (scrolled) {
            invalidateRealtimeListBody();
        } else {
            if (prevSel >= 0 && prevSel != rtSelectedRow) invalidateRealtimeRow(prevSel);
            invalidateRealtimeRow(rtSelectedRow);
        }
    }

    void onCommand(WORD id, WORD code) {
        if (id == searchId && code == EN_CHANGE && !suppressSearchChange) {
            wchar_t buf[256]{};
            GetWindowTextW(searchBox, buf, int(std::size(buf)));
            if (tab == 0) {
                realtimeQuery = buf;
                setRtScrollImmediate(0.f);
                rebuildRealtimeRows();
                InvalidateRect(hwnd, nullptr, FALSE);
            } else if (tab == 1) {
                exactHistoryPath.clear();
                historyQuery = buf;
                getHistory(false);
            }
            return;
        }
        if (id == themeComboId || id == retentionId) {
            if (code == CBN_DROPDOWN || code == CBN_CLOSEUP || code == CBN_SELCHANGE)
                InvalidateRect(id == themeComboId ? themeCombo : retentionCombo, nullptr, FALSE);
            if (code == CBN_DROPDOWN || code == CBN_CLOSEUP) return;
        }
        if (id == themeComboId && code == CBN_SELCHANGE) {
            const int sel = int(SendMessageW(themeCombo, CB_GETCURSEL, 0, 0));
            if (sel >= 0 && sel <= 2 && sel != prefs.themeMode) {
                prefs.themeMode = sel;
                saveSettings();
                applyTheme(true);
            }
            return;
        }
        if (id == retentionId && code == CBN_SELCHANGE) {
            static constexpr int daysOpt[]{30, 90, 180, 365, 0};
            const int sel = int(SendMessageW(retentionCombo, CB_GETCURSEL, 0, 0));
            if (sel >= 0 && sel < int(std::size(daysOpt))) {
                const int previous = prefs.retention;
                prefs.retention = daysOpt[sel];
                if (!saveSettings(false, true)) {
                    prefs.retention = previous;
                    SendMessageW(retentionCombo, CB_SETCURSEL, std::find(std::begin(daysOpt),std::end(daysOpt),previous)-std::begin(daysOpt), 0);
                }
                InvalidateRect(hwnd, nullptr, FALSE);
            }
            return;
        }

        switch (id) {
        case realtimeId: switchTab(0); break;
        case historyId: switchTab(1); break;
        case settingsId: switchTab(2); break;
        case rangeTodayId: case range24hId: case rangeWeekId: case rangeMonthId: case rangeAllId:
            monitorRange = id - rangeTodayId;
            refreshDailyUsage(localDay());
            setRtScrollImmediate(0.f);
            rtSelectedRow = rtHoverRow = -1;
            setTooltipText(L"");
            rebuildRealtimeRows();
            triggerSegAnim(4);
            InvalidateRect(hwnd, nullptr, FALSE);
            break;
        case clashId:
        case trayClashId:
            globalMode = false;
            refreshDailyUsage(localDay());
            setRtScrollImmediate(0.f);
            rtSelectedRow = -1;
            rebuildRealtimeRows();
            updateTrayTooltip();
            triggerSegAnim(1);
            RedrawWindow(hwnd, nullptr, nullptr, RDW_INVALIDATE | RDW_ALLCHILDREN);
            if (popup && IsWindowVisible(popup)) InvalidateRect(popup, nullptr, FALSE);
            break;
        case windowsId:
        case trayWindowsId:
            globalMode = true;
            refreshDailyUsage(localDay());
            setRtScrollImmediate(0.f);
            rtSelectedRow = -1;
            rebuildRealtimeRows();
            updateTrayTooltip();
            triggerSegAnim(1);
            RedrawWindow(hwnd, nullptr, nullptr, RDW_INVALIDATE | RDW_ALLCHILDREN);
            if (popup && IsWindowVisible(popup)) InvalidateRect(popup, nullptr, FALSE);
            break;
        case pauseId:
            paused = !paused;
            pauseFlag.store(paused, std::memory_order_release);
            collectWakeCv.notify_all();
            if (!paused) rebuildRealtimeRows();
            InvalidateRect(pauseBtn, nullptr, FALSE);
            InvalidateRect(hwnd, nullptr, FALSE);
            break;
        case clearId:
            clearCurrentCurve();
            break;
        case granDayId:
            if (historyGranularity != 0) {
                historyGranularity = 0; drillDay = 0; drillHour = -1;
                getHistory(false);
                triggerSegAnim(2);
            }
            break;
        case granHourId:
            if (historyGranularity != 1) {
                historyGranularity = 1; drillDay = 0; drillHour = -1;
                getHistory(false);
                triggerSegAnim(2);
            }
            break;
        case viewListId:
        case viewLineId:
        case viewBarId: {
            const int nextV = (id == viewListId) ? 0 : (id == viewLineId ? 1 : 2);
            if (historyView != nextV) {
                historyView = nextV;
                if (historyView != 0) {
                    drillDay = 0;
                    drillHour = -1;
                }
                layout();
                getHistory(false);
                triggerSegAnim(3);
            }
            break;
        }
        case historyTodayId: case historyWeekId: case historyMonthId: case historyCustomId:
            historySpan = id - historyTodayId;
            drillDay = 0; drillHour = -1;
            layout();
            triggerSegAnim(historyRangeGroup);
            getHistory(false);
            break;
        case historyClashId: case historyWindowsId:
            historySource = id - historyClashId;
            drillDay = 0; drillHour = -1;
            triggerSegAnim(historySourceGroup);
            getHistory(false);
            break;
        case firstId: case lastId:
            openHistoryCalendar(id == firstId ? 0 : 1);
            break;
        case exportBtnId:
            exportHistory(historyJson ? fs_export::ExportFormat::Json : fs_export::ExportFormat::Csv);
            break;
        case exportCsvId: case exportJsonId:
            historyJson = id == exportJsonId;
            triggerSegAnim(historyFormatGroup);
            break;
        case backId:
            drillDay = 0; drillHour = -1;
            getHistory(false);
            break;
        case autostartId: {
            const bool next = !prefs.autostart;
            if (!setStartup(next)) {
                setSettingsNotice(L"修改开机自启失败，请尝试以管理员身份运行", true);
            } else {
                prefs.autostart = next;
                saveSettings(false, false, next ? L"已开启开机自动启动" : L"已关闭开机自动启动");
            }
            InvalidateRect(autostartBtn, nullptr, FALSE);
            break;
        }
        case silentId:
            prefs.silent = !prefs.silent;
            saveSettings();
            InvalidateRect(silentBtn, nullptr, FALSE);
            break;
        case adminId:
            prefs.elevateOnLaunch = !prefs.elevateOnLaunch;
            saveSettings();
            InvalidateRect(adminBtn, nullptr, FALSE);
            break;
        case closeId:
            prefs.closeToTray = !prefs.closeToTray;
            saveSettings();
            InvalidateRect(closeBtn, nullptr, FALSE);
            break;
        case loopbackId:
            prefs.etwExcludeLoopback = !prefs.etwExcludeLoopback;
            saveSettings(true, false, prefs.etwExcludeLoopback ? L"ETW 已排除本机回环流量" : L"ETW 已包含本机回环流量");
            InvalidateRect(loopbackBtn, nullptr, FALSE);
            break;
        case diagLogId:
            prefs.enableDiagLog = !prefs.enableDiagLog;
            saveSettings(false, false, prefs.enableDiagLog ? L"已开启诊断日志 (flowscope.log)" : L"已关闭诊断日志");
            InvalidateRect(diagLogBtn, nullptr, FALSE);
            break;
        case glassModeId:
        case glassQuickId:
            prefs.glassMode = !prefs.glassMode;
            saveSettings(false, false, prefs.glassMode ? L"已切换为液态玻璃模式（实时毛玻璃）" : L"已切换为纯色模式");
            applyTheme(true);
            if (glassModeBtn) InvalidateRect(glassModeBtn, nullptr, FALSE);
            if (glassQuickBtn) InvalidateRect(glassQuickBtn, nullptr, FALSE);
            break;
        case highPerfCacheId:
            prefs.highPerfCache = !prefs.highPerfCache;
            saveSettings(false, false, prefs.highPerfCache
                ? L"已开启高帧率图层缓存（显著提速，最小化自动释放）"
                : L"已关闭图层缓存（极致低内存模式）");
            if (!prefs.highPerfCache) {
                releaseRtStaticCache();
                releaseHistChartCache();
            } else {
                rtStaticValid = false;
                histChartValid = false;
            }
            if (highPerfCacheBtn) InvalidateRect(highPerfCacheBtn, nullptr, FALSE);
            if (hwnd) InvalidateRect(hwnd, nullptr, FALSE);
            break;
        case saveClashId: {
            wchar_t epBuf[512]{}, secBuf[256]{};
            GetWindowTextW(clashEndpointBox, epBuf, int(std::size(epBuf)));
            GetWindowTextW(clashSecretBox, secBuf, int(std::size(secBuf)));
            const std::wstring ep = trimWideCopy(epBuf);
            const std::wstring sec = trimWideCopy(secBuf);
            const bool isPipe = ep.starts_with(L"\\\\.\\pipe\\");
            const bool isPlainHttp = fsutil::asciiLower(ep).starts_with(L"http://") && isSafeHttpUrl(ep);
            if (!ep.empty() && !isPipe && !isPlainHttp) {
                setSettingsNotice(L"地址需为 \\\\.\\pipe\\... 或 http://...", true);
                break;
            }
            prefs.clashEndpoint = ep;
            prefs.clashSecret = sec;
            saveSettings(true, false, L"Clash 配置已保存并立即生效");
            break;
        }
        case resetClashId:
            prefs.clashEndpoint.clear();
            prefs.clashSecret.clear();
            SetWindowTextW(clashEndpointBox, L"");
            SetWindowTextW(clashSecretBox, L"");
            saveSettings(true, false, L"已恢复自动探测 Clash 管道");
            break;
        case autoCheckId:
            prefs.autoCheckUpdates = !prefs.autoCheckUpdates;
            saveSettings();
            InvalidateRect(autoCheckBtn, nullptr, FALSE);
            break;
        case saveUrlId: {
            wchar_t uBuf[512]{};
            GetWindowTextW(updateUrlBox, uBuf, int(std::size(uBuf)));
            const std::wstring raw = trimWideCopy(uBuf);
            if (!raw.empty() && !normalizeUpdateSourceUrl(raw).has_value()) {
                setSettingsNotice(L"更新源格式无效，请输入有效的 URL 或 owner/repo", true);
                break;
            }
            prefs.updateSourceUrl = raw;
            saveSettings(false, false, L"更新源已保存");
            break;
        }
        case resetUrlId:
            prefs.updateSourceUrl = kDefaultUpdateSourceUrl;
            SetWindowTextW(updateUrlBox, prefs.updateSourceUrl.c_str());
            saveSettings(false, false, L"已恢复默认更新源");
            break;
        case checkUpdateId:
            startUpdateCheck(true);
            break;
        case trayCheckUpdateId:
            showMainWindow(2);
            startUpdateCheck(true);
            break;
        case downloadUpdateId:
        case bannerDownloadId:
            if (canInAppUpdate()) startUpdateDownload();
            else openUpdateInBrowser();
            break;
        case browserDownloadId:
            openUpdateInBrowser();
            break;
        case skipUpdateId:
            if (!updateResult.latestVersion.empty()) {
                prefs.skippedVersion = updateResult.latestVersion;
                bannerDismissed = true;
                saveSettings();
                layout();
                InvalidateRect(hwnd, nullptr, FALSE);
            }
            break;
        case cancelDownloadId:
        case bannerCancelId:
            cancelUpdateDownload();
            break;
        case updatePillId:
        case bannerViewId:
            showMainWindow(2);
            break;
        case bannerCloseId:
            bannerDismissed = true;
            layout();
            InvalidateRect(hwnd, nullptr, FALSE);
            break;
        case trayOpenId:
            showMainWindow();
            break;
        case traySettingsId:
            showMainWindow(2);
            break;
        case trayExitId:
            quitting = true;
            DestroyWindow(hwnd);
            break;
        case ctxCopyNameId:
            copyTextToClipboard(hwnd, ctxName);
            break;
        case ctxCopyPathId:
            if (!ctxPath.empty() && ctxPath != unknown) copyTextToClipboard(hwnd, ctxPath);
            break;
        case ctxOpenFolderId:
            if (!ctxPath.empty() && ctxPath != unknown) {
                const std::wstring param = L"/select,\"" + ctxPath + L"\"";
                ShellExecuteW(hwnd, L"open", L"explorer.exe", param.c_str(), nullptr, SW_SHOWNORMAL);
            }
            break;
        case ctxViewHistoryId:
            openAppHistory(ctxPath, int(globalMode));
            break;
        }
    }

    LRESULT onNotify(NMHDR* nm) {
        if (!nm) return 0;
        if (nm->idFrom == periodsId && nm->code == NM_DBLCLK) {
            const auto* act = reinterpret_cast<const NMITEMACTIVATE*>(nm);
            if (act->iItem >= 0 && act->iItem < int(displayedPeriods.size())) {
                drillDay = displayedPeriods[size_t(act->iItem)].day;
                drillHour = displayedPeriods[size_t(act->iItem)].hour;
                getHistory(false);
            }
            return 0;
        }
        if (nm->idFrom == appsId && nm->code == LVN_COLUMNCLICK) {
            const auto* lv = reinterpret_cast<const NMLISTVIEW*>(nm);
            if (lv->iSubItem == histSortCol) histSortDesc = !histSortDesc;
            else { histSortCol = lv->iSubItem; histSortDesc = (lv->iSubItem != 0); }
            updateAppHeaderSortLabels();
            getHistory(false);
            return 0;
        }
        if (nm->idFrom == appsId && nm->code == LVN_GETINFOTIPW) {
            auto* tip = reinterpret_cast<NMLVGETINFOTIPW*>(nm);
            if (tip->iItem >= 0 && tip->iItem < int(displayedApps.size()) && tip->pszText && tip->cchTextMax > 1) {
                const auto& path = displayedApps[size_t(tip->iItem)].app;
                const auto it = histDisplayNames.find(path);
                const std::wstring disp = (it != histDisplayNames.end()) ? it->second : formatAppName(path);
                const std::wstring full = (!path.empty() && path != unknown) ? (disp + L"\n" + path) : disp;
                wcsncpy(tip->pszText, full.c_str(), size_t(tip->cchTextMax - 1));
                tip->pszText[tip->cchTextMax - 1] = L'\0';
            }
            return 0;
        }
        if (nm->idFrom == appsId && nm->code == NM_RCLICK) {
            const auto* act = reinterpret_cast<const NMITEMACTIVATE*>(nm);
            if (act->iItem >= 0 && act->iItem < int(displayedApps.size())) {
                POINT spt = act->ptAction;
                ClientToScreen(appList, &spt);
                const auto& path = displayedApps[size_t(act->iItem)].app;
                const auto it = histDisplayNames.find(path);
                const std::wstring disp = (it != histDisplayNames.end()) ? it->second : formatAppName(path);
                showAppContextMenu(spt, path, disp, false);
            }
            return 0;
        }
        if ((nm->idFrom == periodsId || nm->idFrom == appsId) && nm->code == NM_CUSTOMDRAW && theme) {
            auto* cd = reinterpret_cast<NMLVCUSTOMDRAW*>(nm);
            const auto& T = *theme;
            if (cd->nmcd.dwDrawStage == CDDS_PREPAINT) return CDRF_NOTIFYITEMDRAW;
            if (cd->nmcd.dwDrawStage == CDDS_ITEMPREPAINT) {
                const bool odd = (cd->nmcd.dwItemSpec & 1) != 0;
                cd->clrTextBk = odd ? T.stripeBg : T.cardBg;
                cd->clrText = T.inkPrimary;
                return CDRF_NOTIFYSUBITEMDRAW;
            }
            if (cd->nmcd.dwDrawStage == (CDDS_ITEMPREPAINT | CDDS_SUBITEM)) {
                cd->clrText = (cd->iSubItem == 0) ? T.inkPrimary : (cd->iSubItem == 3 ? T.accentBlue : T.inkSecondary);
                return CDRF_NEWFONT;
            }
        }
        return 0;
    }

    HWND makeBtn(const wchar_t* text, int id) {
        HWND b = CreateWindowExW(0, L"BUTTON", text,
            WS_CHILD | WS_TABSTOP | BS_OWNERDRAW,
            0, 0, 10, 10, hwnd, reinterpret_cast<HMENU>(INT_PTR(id)), instance, nullptr);
        attachHover(b);
        return b;
    }

    HWND makeEdit(int id, bool onCard = false) {
        HWND e = CreateWindowExW(0, L"EDIT", L"",
            WS_CHILD | WS_TABSTOP | ES_AUTOHSCROLL,
            0, 0, 10, 10, hwnd, reinterpret_cast<HMENU>(INT_PTR(id)), instance, nullptr);
        if (e) {
            SetWindowSubclass(e, glassEditSubclassProc, 4,
                              reinterpret_cast<DWORD_PTR>(onCard ? &editCardHook : &editCanvasHook));
        }
        return e;
    }

    HWND makeCombo(int id, bool onCard = false) {
        HWND cb = CreateWindowExW(0, L"COMBOBOX", L"",
            WS_CHILD | WS_TABSTOP | CBS_DROPDOWNLIST | CBS_OWNERDRAWFIXED | CBS_HASSTRINGS | WS_VSCROLL,
            0, 0, 10, 10, hwnd, reinterpret_cast<HMENU>(INT_PTR(id)), instance, nullptr);
        if (cb) {
            SetWindowSubclass(cb, modernComboSubclassProc, 5,
                              reinterpret_cast<DWORD_PTR>(onCard ? &comboCardHook : &comboCanvasHook));
        }
        return cb;
    }

    HWND makeListView(int id, const wchar_t* const* cols, int count) {
        HWND lv = CreateWindowExW(0, WC_LISTVIEWW, L"",
            WS_CHILD | WS_CLIPCHILDREN | WS_TABSTOP | LVS_REPORT | LVS_SINGLESEL | LVS_SHOWSELALWAYS | LVS_NOSORTHEADER,
            0, 0, 10, 10, hwnd, reinterpret_cast<HMENU>(INT_PTR(id)), instance, nullptr);
        if (id == appsId) {
            LONG_PTR st = GetWindowLongPtrW(lv, GWL_STYLE);
            SetWindowLongPtrW(lv, GWL_STYLE, st & ~LVS_NOSORTHEADER);
        }
        ListView_SetExtendedListViewStyle(lv, LVS_EX_DOUBLEBUFFER | LVS_EX_FULLROWSELECT | LVS_EX_INFOTIP);
        for (int i = 0; i < count; ++i) {
            LVCOLUMNW col{};
            col.mask = LVCF_TEXT | LVCF_WIDTH | LVCF_FMT;
            col.fmt = (i == 0) ? LVCFMT_LEFT : LVCFMT_RIGHT;
            col.cx = 80;
            col.pszText = const_cast<wchar_t*>(cols[i]);
            ListView_InsertColumn(lv, i, &col);
        }
        SetWindowSubclass(lv, listHeaderSubclassProc, 2, reinterpret_cast<DWORD_PTR>(&headerHook));
        SetWindowSubclass(lv, glassControlSubclassProc, 3, 0);
        if (HWND hdr = ListView_GetHeader(lv)) SetWindowSubclass(hdr, glassControlSubclassProc, 3, reinterpret_cast<DWORD_PTR>(&headerHook));
        return lv;
    }

    bool init(HINSTANCE inst, bool silentStart, const std::wstring& dataDir, const std::wstring& probeOut, const std::wstring& winClass) {
        instance = inst;
        startSilent = silentStart;
        isAdmin = fsutil::isCurrentProcessElevated();
        directory = dataDir.empty() ? defaultDirectory() : dataDir;
        CreateDirectoryW(directory.c_str(), nullptr);
        fs_font::FontManager::instance().loadPrivateDirectory(fsutil::parentDirectory(fsutil::currentExecutablePath()));
        fs_font::FontManager::instance().loadPrivateDirectory(directory);
        fs_font::FontManager::instance().ensureScanned();
        probePath = probeOut;
        customClassName = winClass.empty() ? std::wstring(windowClass) : winClass;
        prefs = readPreferences(directory, true);
        desiredOptions = currentCollectorOptions();
        persistRetention = prefs.retention;
        persistDiagLog = prefs.enableDiagLog;

        refreshDailyUsage(localDay());

        taskbarMsg = RegisterWindowMessageW(L"TaskbarCreated");
        appIconLarge = static_cast<HICON>(LoadImageW(inst, MAKEINTRESOURCEW(101), IMAGE_ICON, 32, 32, LR_DEFAULTCOLOR));
        appIconSmall = static_cast<HICON>(LoadImageW(inst, MAKEINTRESOURCEW(101), IMAGE_ICON, 16, 16, LR_DEFAULTCOLOR));
        if (HICON hiEmblem = static_cast<HICON>(LoadImageW(inst, MAKEINTRESOURCEW(101), IMAGE_ICON, 128, 128, LR_DEFAULTCOLOR))) {
            emblemBmp = fs_ui::AlphaIconCache::iconToBitmap(hiEmblem);
            DestroyIcon(hiEmblem);
        }

        WNDCLASSEXW wc{};
        wc.cbSize = sizeof(wc);
        wc.lpfnWndProc = &Dashboard::wndProc;
        wc.hInstance = inst;
        wc.hIcon = appIconLarge;
        wc.hIconSm = appIconSmall;
        wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        wc.lpszClassName = customClassName.c_str();
        RegisterClassExW(&wc);

        WNDCLASSEXW pwc{};
        pwc.cbSize = sizeof(pwc);
        pwc.lpfnWndProc = &Dashboard::popupProc;
        pwc.hInstance = inst;
        pwc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        pwc.lpszClassName = popupClass;
        RegisterClassExW(&pwc);
        pwc.lpfnWndProc = &Dashboard::historyCalendarProc;
        pwc.lpszClassName = calendarClass;
        pwc.style = CS_DROPSHADOW;
        RegisterClassExW(&pwc);

        // Strip WS_SYSMENU while keeping WS_CAPTION|WS_THICKFRAME|WS_MINIMIZEBOX|WS_MAXIMIZEBOX:
        // prevents Win11 DWM from painting ghost native caption buttons behind the transparent
        // Acrylic glass header, while preserving rounded corners, shadow, Snap, and resize borders.
        hwnd = CreateWindowExW(0, customClassName.c_str(), releaseTitle,
            (WS_OVERLAPPEDWINDOW & ~WS_SYSMENU) | WS_CLIPCHILDREN,
            CW_USEDEFAULT, CW_USEDEFAULT, 960, 614,
            nullptr, nullptr, inst, this);
        if (!hwnd) return false;

        dpi = GetDpiForWindow(hwnd);
        if (dpi < 72) dpi = 96;
        popupDpi = dpi;

        // Center initial window at DPI-scaled 960x614
        const int initW = px(960);
        const int initH = px(614);
        MONITORINFO mi{};
        mi.cbSize = sizeof(mi);
        HMONITOR mon = MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST);
        int wx = CW_USEDEFAULT, wy = CW_USEDEFAULT;
        if (mon && GetMonitorInfoW(mon, &mi)) {
            wx = mi.rcWork.left + ((mi.rcWork.right - mi.rcWork.left) - initW) / 2;
            wy = mi.rcWork.top + ((mi.rcWork.bottom - mi.rcWork.top) - initH) / 2;
        }
        SetWindowPos(hwnd, nullptr, wx, wy, initW, initH, SWP_NOZORDER | SWP_NOACTIVATE | SWP_FRAMECHANGED);

        popup = CreateWindowExW(WS_EX_TOOLWINDOW | WS_EX_TOPMOST, popupClass, L"",
            WS_POPUP | WS_CLIPCHILDREN, 0, 0, popPx(312), popPx(276),
            hwnd, nullptr, inst, this);

        headerHook = HeaderThemeHook{&theme, &headerFont, &dpi};
        const auto backRef = parentBackRef();
        editCanvasHook = GlassEditHook{&theme, &prefs.glassMode, backRef, false};
        editCardHook = GlassEditHook{&theme, &prefs.glassMode, backRef, true};
        comboCanvasHook = ModernComboHook{&theme, &metaFont, &dpi, &prefs.glassMode, backRef, &textCache, &comboScratchDib, &textScratchDib, false};
        comboCardHook = ModernComboHook{&theme, &metaFont, &dpi, &prefs.glassMode, backRef, &textCache, &comboScratchDib, &textScratchDib, true};

        // Create child controls
        realtimeBtn = makeBtn(L"实时监控", realtimeId);
        historyBtn = makeBtn(L"历史统计", historyId);
        settingsBtn = makeBtn(L"设置", settingsId);
        glassQuickBtn = makeBtn(L"✦ 玻璃", glassQuickId);
        updatePillBtn = makeBtn(L"发现新版本", updatePillId);

        bannerViewBtn = makeBtn(L"查看详情", bannerViewId);
        bannerDownloadBtn = makeBtn(L"立即更新", bannerDownloadId);
        bannerCancelBtn = makeBtn(L"取消下载", bannerCancelId);
        bannerCloseBtn = makeBtn(L"×", bannerCloseId);

        searchBox = makeEdit(searchId);
        clashBtn = makeBtn(L"Clash 代理", clashId);
        windowsBtn = makeBtn(L"Windows 全局", windowsId);
        pauseBtn = makeBtn(L"暂停", pauseId);
        clearBtn = makeBtn(L"清空曲线", clearId);

        customDates[0] = customDates[1] = localDay();
        refreshDateCaptions();

        granDayBtn = makeBtn(L"天", granDayId);
        granHourBtn = makeBtn(L"小时", granHourId);
        viewListBtn = makeBtn(L"列表", viewListId);
        viewLineBtn = makeBtn(L"折线", viewLineId);
        viewBarBtn = makeBtn(L"柱状", viewBarId);
        exportBtn = makeBtn(L"导出", exportBtnId);
        backBtn = makeBtn(L"← 返回汇总", backId);

        static const wchar_t* pCols[4]{L"时段", L"上传", L"下载", L"合计"};
        static const wchar_t* aCols[4]{L"应用", L"上传", L"下载", L"合计"};
        periodList = makeListView(periodsId, pCols, 4);
        appList = makeListView(appsId, aCols, 4);

        autostartBtn = makeBtn(L"", autostartId);
        silentBtn = makeBtn(L"", silentId);
        adminBtn = makeBtn(L"", adminId);
        closeBtn = makeBtn(L"", closeId);
        loopbackBtn = makeBtn(L"", loopbackId);
        diagLogBtn = makeBtn(L"", diagLogId);
        glassModeBtn = makeBtn(L"", glassModeId);
        highPerfCacheBtn = makeBtn(L"", highPerfCacheId);

        themeCombo = makeCombo(themeComboId, true);
        for (const wchar_t* t : {L"跟随系统", L"浅色", L"深色"}) {
            SendMessageW(themeCombo, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(t));
        }
        SendMessageW(themeCombo, CB_SETCURSEL, std::clamp(prefs.themeMode, 0, 2), 0);

        retentionCombo = makeCombo(retentionId, true);
        for (const wchar_t* r : {L"30 天", L"90 天", L"180 天", L"365 天", L"永久"}) {
            SendMessageW(retentionCombo, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(r));
        }
        int retIdx = 1;
        if (prefs.retention == 30) retIdx = 0;
        else if (prefs.retention == 90) retIdx = 1;
        else if (prefs.retention == 180) retIdx = 2;
        else if (prefs.retention == 365) retIdx = 3;
        else if (prefs.retention <= 0) retIdx = 4;
        SendMessageW(retentionCombo, CB_SETCURSEL, retIdx, 0);

        clashEndpointBox = makeEdit(clashEndpointId, true);
        clashSecretBox = makeEdit(clashSecretId, true);
        SetWindowTextW(clashEndpointBox, prefs.clashEndpoint.c_str());
        SetWindowTextW(clashSecretBox, prefs.clashSecret.c_str());
        saveClashBtn = makeBtn(L"保存配置", saveClashId);
        resetClashBtn = makeBtn(L"恢复默认", resetClashId);

        autoCheckBtn = makeBtn(L"", autoCheckId);
        updateUrlBox = makeEdit(updateUrlId, true);
        SetWindowTextW(updateUrlBox, prefs.updateSourceUrl.c_str());
        saveUrlBtn = makeBtn(L"保存", saveUrlId);
        resetUrlBtn = makeBtn(L"重置", resetUrlId);
        checkUpdateBtn = makeBtn(L"检查更新", checkUpdateId);
        downloadUpdateBtn = makeBtn(L"下载并安装", downloadUpdateId);
        browserDownloadBtn = makeBtn(L"浏览器下载", browserDownloadId);
        skipUpdateBtn = makeBtn(L"跳过版本", skipUpdateId);
        cancelDownloadBtn = makeBtn(L"取消下载", cancelDownloadId);

        updateNotesView.create(hwnd, inst, updateNotesId, dpi, theme);
        updateNotesView.setMarkdown(L"点击 **检查更新** 查看最新版本及更新日志。");

        SendMessageW(searchBox, EM_SETCUEBANNER, FALSE, reinterpret_cast<LPARAM>(L"筛选应用名称或路径…"));
        SendMessageW(clashEndpointBox, EM_SETCUEBANNER, FALSE, reinterpret_cast<LPARAM>(L"\\\\.\\pipe\\... 或 http://127.0.0.1:9097"));
        SendMessageW(clashSecretBox, EM_SETCUEBANNER, FALSE, reinterpret_cast<LPARAM>(L"可选 Bearer Secret"));
        SendMessageW(updateUrlBox, EM_SETCUEBANNER, FALSE, reinterpret_cast<LPARAM>(L"https://... 或 owner/repo"));

        tooltip = CreateWindowExW(WS_EX_TOPMOST, TOOLTIPS_CLASSW, nullptr,
            WS_POPUP | TTS_ALWAYSTIP | TTS_NOPREFIX | TTS_NOANIMATE | TTS_NOFADE,
            CW_USEDEFAULT, CW_USEDEFAULT, CW_USEDEFAULT, CW_USEDEFAULT,
            hwnd, nullptr, inst, nullptr);
        if (tooltip) {
            SendMessageW(tooltip, TTM_SETMAXTIPWIDTH, 0, 420);
            TOOLINFOW ti{};
            ti.cbSize = sizeof(ti);
            ti.uFlags = TTF_TRACK | TTF_IDISHWND | TTF_ABSOLUTE;
            ti.hwnd = hwnd;
            ti.uId = reinterpret_cast<UINT_PTR>(hwnd);
            ti.lpszText = const_cast<wchar_t*>(L"");
            SendMessageW(tooltip, TTM_ADDTOOLW, 0, reinterpret_cast<LPARAM>(&ti));
        }

        rebuildMainFonts();
        rebuildPopupFonts();
        initIconList();
        applyTheme(false);
        syncTray();
        layout();

        rebuildRealtimeRows();
        collectThread_ = std::thread(&Dashboard::collectLoop, this);
        persistThread_ = std::thread(&Dashboard::persistLoop, this);
        pageThread = std::thread(&Dashboard::historyLoop, this);
        iconThread_ = std::thread(&Dashboard::iconLoop, this);
        vsyncThread_ = std::thread(&Dashboard::vsyncLoop, this);

        SetTimer(hwnd, flushTimerId, 5000, nullptr);
        if (!probePath.empty()) {
            SetTimer(hwnd, probeTimerId, 1500, nullptr);
        } else if (prefs.autoCheckUpdates && !prefs.updateSourceUrl.empty()) {
            SetTimer(hwnd, autoUpdateTimerId, 4000, nullptr);
        }

        if (startSilent && prefs.silent) {
            ShowWindow(hwnd, SW_HIDE);
            syncSelfUsageTimer(false);
            trimIdleMemory();
        } else {
            selfUsage.sample();
            syncSelfUsageTimer(true);
            ShowWindow(hwnd, SW_SHOW);
            UpdateWindow(hwnd);
        }
        return true;
    }

    void writeProbeSummary() {
        if (probePath.empty()) return;
        bool dbReady;
        {
            std::lock_guard lock(pageMutex);
            dbReady = writerReady.value_or(false);
        }
        std::string json;
        json.reserve(512);
        json += "{\n";
        json += "  \"version\": " + fs_export::escapeJsonString(FLOWSCOPE_VERSION_STR) + ",\n";
        json += "  \"dataDir\": " + fs_export::escapeJsonString(fsutil::wideToUtf8(directory)) + ",\n";
        json += "  \"historyReady\": " + std::string(dbReady ? "true" : "false") + ",\n";
        json += "  \"isAdmin\": " + std::string(isAdmin ? "true" : "false") + ",\n";
        json += "  \"themeMode\": " + std::to_string(prefs.themeMode) + ",\n";
        json += "  \"uiFont\": " + fs_export::escapeJsonString(fsutil::wideToUtf8(fs_font::FontManager::instance().uiFace())) + ",\n";
        json += "  \"displayFont\": " + fs_export::escapeJsonString(fsutil::wideToUtf8(fs_font::FontManager::instance().displayFace())) + ",\n";
        json += "  \"monoFont\": " + fs_export::escapeJsonString(fsutil::wideToUtf8(fs_font::FontManager::instance().monoFace())) + ",\n";
        json += "  \"clashStatus\": " + fs_export::escapeJsonString(fsutil::wideToUtf8(modeStatus[0])) + ",\n";
        json += "  \"etwStatus\": " + fs_export::escapeJsonString(fsutil::wideToUtf8(modeStatus[1])) + "\n";
        json += "}\n";
        fs_export::writeBytesToFile(probePath, json);
    }

    bool shutDown_{};
    void shutdown() {
        if (shutDown_) return;
        shutDown_ = true;
        KillTimer(hwnd, flushTimerId);
        syncSelfUsageTimer(false);
        KillTimer(hwnd, autoUpdateTimerId);
        KillTimer(hwnd, downloadAnimTimerId);
        KillTimer(hwnd, probeTimerId);
        segAnimRunning = false;
        rankAnimRunning = false;
        rtScrollAnimRunning = false;
        {
            std::lock_guard<std::mutex> lk(vsyncLock);
            vsyncWanted = false;
            vsyncStop = true;
        }
        vsyncCv.notify_all();
        if (vsyncThread_.joinable()) vsyncThread_.join();
        syncHighResTimer();

        {
            std::lock_guard lock(pageMutex); stopPage = true; nextPage.reset();
        }
        pageWake.notify_one();
        if (pageThread.joinable()) pageThread.join();
        joinUpdateCheckThread();
        joinUpdateDownloadThread();

        stopping.store(true, std::memory_order_release);
        collectWakeCv.notify_all();
        iconCv.notify_all();

        // Join collector BEFORE signaling persistence so the final in-flight tick flushes to SQLite.
        if (collectThread_.joinable()) collectThread_.join();

        stoppingPersist.store(true, std::memory_order_release);
        persistCv.notify_all();
        if (persistThread_.joinable()) persistThread_.join();
        if (iconThread_.joinable()) iconThread_.join();

        removeTray();
        if (popup) { DestroyWindow(popup); popup = nullptr; }
        if (tooltip) { DestroyWindow(tooltip); tooltip = nullptr; }
        rtIconCache.clear();
        if (iconList) { ImageList_Destroy(iconList); iconList = nullptr; }
        releaseBackbuffer();
        releasePopupBackbuffer();
        textCache.resetAll();
        updateNotesView.releaseBuffers();
        destroyBrushes();
        destroyFont(brandFont); destroyFont(titleFont); destroyFont(metaFont);
        destroyFont(boldFont); destroyFont(numFont); destroyFont(kpiFont);
        destroyFont(monoFont); destroyFont(smallMonoFont); destroyFont(pillFont); destroyFont(headerFont);
        destroyFont(popBrandFont); destroyFont(popTitleFont); destroyFont(popMetaFont);
        destroyFont(popBoldFont); destroyFont(popNumFont); destroyFont(popMonoFont); destroyFont(popPillFont);
        if (appIconLarge) { DestroyIcon(appIconLarge); appIconLarge = nullptr; }
        if (appIconSmall) { DestroyIcon(appIconSmall); appIconSmall = nullptr; }
        emblemBmp.reset();
    }

    LRESULT message(UINT msg, WPARAM wp, LPARAM lp) {
        if (taskbarMsg && msg == taskbarMsg) {
            trayAdded = false;
            syncTray();
            return 0;
        }
        switch (msg) {
        case WM_NCCALCSIZE:
            if (wp == TRUE) {
                auto* params = reinterpret_cast<NCCALCSIZE_PARAMS*>(lp);
                const LONG origTop = params->rgrc[0].top;
                const LRESULT res = DefWindowProcW(hwnd, msg, wp, lp);
                if (res != 0) return res;
                params->rgrc[0].top = origTop;
                if (IsZoomed(hwnd)) {
                    const UINT curDpi = dpi >= 72 ? dpi : 96;
                    const int frameY = GetSystemMetricsForDpi(SM_CYFRAME, curDpi) + GetSystemMetricsForDpi(SM_CXPADDEDBORDER, curDpi);
                    params->rgrc[0].top += frameY;
                }
                return 0;
            }
            break;
        case WM_NCHITTEST: {
            POINT spt{GET_X_LPARAM(lp), GET_Y_LPARAM(lp)};
            POINT cpt = spt;
            ScreenToClient(hwnd, &cpt);
            RECT crc{};
            GetClientRect(hwnd, &crc);
            const int cw = crc.right - crc.left;
            const int ch = crc.bottom - crc.top;
            if (cpt.x < 0 || cpt.x >= cw || cpt.y < 0 || cpt.y >= ch) {
                return DefWindowProcW(hwnd, msg, wp, lp);
            }
            if (!IsZoomed(hwnd) && cpt.y >= 0 && cpt.y < px(5)) {
                if (cpt.x < px(10)) return HTTOPLEFT;
                if (cpt.x >= cw - px(10)) return HTTOPRIGHT;
                return HTTOP;
            }
            const int W = cw > 0 ? logical(cw) : 960;
            const POINT lpt{logical(cpt.x), logical(cpt.y)};
            if (lpt.y >= 0 && lpt.y < headerHeight()) {
                if (hitTestCaption(lpt, W) >= 0) return HTCLIENT;
                const auto navG = buildSegGroupLayout(0, W);
                const RECT navRc{navG.trackX, navG.trackY, navG.trackX + navG.trackW, navG.trackY + navG.trackH};
                if (PtInRect(&navRc, lpt)) return HTCLIENT;
                const RECT gRc = glassQuickRect(W);
                if (PtInRect(&gRc, lpt)) return HTCLIENT;
                if (isUpdatePillVisible()) {
                    const RECT uRc = updatePillRect(W);
                    if (PtInRect(&uRc, lpt)) return HTCLIENT;
                }
                return HTCAPTION;
            }
            return HTCLIENT;
        }
        case WM_NCMOUSEMOVE:
            trackingMouseLeave = false;
            if (capDown < 0 && capHover != -1) {
                capHover = -1;
                setTooltipText(L"");
                invalidateCaptionButtons();
            }
            if (segDownGroup < 0 && (segHoverGroup != -1 || segHoverIdx != -1)) {
                const int oldG = segHoverGroup;
                segHoverGroup = -1;
                segHoverIdx = -1;
                invalidateSegGroup(oldG);
            }
            break;
        case WM_NCRBUTTONUP:
            if (wp == HTCAPTION) {
                showCaptionSystemMenu(POINT{GET_X_LPARAM(lp), GET_Y_LPARAM(lp)});
                return 0;
            }
            break;
        case WM_SYSKEYDOWN:
            if ((lp & (1 << 29)) != 0) {
                if (wp == VK_F4) {
                    PostMessageW(hwnd, WM_CLOSE, 0, 0);
                    return 0;
                }
                if (wp == VK_SPACE) {
                    POINT spt{px(14), px(headerHeight())};
                    ClientToScreen(hwnd, &spt);
                    showCaptionSystemMenu(spt);
                    return 0;
                }
            }
            break;
        case WM_ERASEBKGND:
            return 1;
        case WM_PAINT:
            paint();
            return 0;
        case WM_GETMINMAXINFO: {
            auto* mmi = reinterpret_cast<MINMAXINFO*>(lp);
            mmi->ptMinTrackSize.x = px(820);
            mmi->ptMinTrackSize.y = px(525);
            return 0;
        }
        case WM_SIZE:
            if (wp == SIZE_MINIMIZED) {
                capHover = -1;
                capDown = -1;
                footerHoverPill = -1;
                syncSelfUsageTimer(false);
                trimIdleMemory();
            } else {
                if (!selfUsageTimerRunning && IsWindowVisible(hwnd)) {
                    selfUsage.resetCpuBaseline();
                    selfUsage.sample();
                    syncSelfUsageTimer(true);
                }
                if (IsWindowVisible(hwnd) && tab == 1 && !requestedPage) getHistory();
                ensureRealtimeRows();
                backValidGlass = false;
                rtStaticValid = false;
                histChartValid = false;
                layout();
                if (prefs.glassMode) RedrawWindow(hwnd, nullptr, nullptr, RDW_INVALIDATE | RDW_ALLCHILDREN);
                else InvalidateRect(hwnd, nullptr, FALSE);
            }
            return 0;
        case WM_DPICHANGED: {
            const UINT newDpi = HIWORD(wp);
            if (newDpi >= 72 && newDpi != dpi) {
                closeHistoryCalendar();
                dpi = newDpi;
                rebuildMainFonts();
                initIconList();
                releaseBackbuffer();
            }
            if (const auto* suggested = reinterpret_cast<const RECT*>(lp)) {
                SetWindowPos(hwnd, nullptr, suggested->left, suggested->top,
                             suggested->right - suggested->left, suggested->bottom - suggested->top,
                             SWP_NOZORDER | SWP_NOACTIVATE | SWP_FRAMECHANGED);
            }
            layout();
            if (prefs.glassMode) RedrawWindow(hwnd, nullptr, nullptr, RDW_INVALIDATE | RDW_ALLCHILDREN);
            else InvalidateRect(hwnd, nullptr, FALSE);
            return 0;
        }
        case WM_SETTINGCHANGE:
            if (prefs.themeMode == 0 && (!lp || _wcsicmp(reinterpret_cast<const wchar_t*>(lp), L"ImmersiveColorSet") == 0)) {
                applyTheme(true);
            }
            return 0;
        case WM_CTLCOLOREDIT:
        case WM_CTLCOLORSTATIC:
        case WM_CTLCOLORLISTBOX: {
            HDC dc = reinterpret_cast<HDC>(wp);
            if (theme) {
                SetTextColor(dc, theme->inkPrimary);
                SetBkColor(dc, theme->cardBg);
                return reinterpret_cast<LRESULT>(editBrush);
            }
            break;
        }
        case WM_MEASUREITEM: {
            auto* mis = reinterpret_cast<MEASUREITEMSTRUCT*>(lp);
            if (mis && mis->CtlType == ODT_COMBOBOX) {
                mis->itemHeight = UINT(px(24));
                return TRUE;
            }
            break;
        }
        case WM_DRAWITEM: {
            const auto* dis = reinterpret_cast<const DRAWITEMSTRUCT*>(lp);
            if (dis && dis->CtlType == ODT_COMBOBOX) {
                drawOwnerCombo(dis);
                return TRUE;
            }
            drawOwnerButton(dis);
            return TRUE;
        }
        case WM_COMMAND:
            onCommand(LOWORD(wp), HIWORD(wp));
            return 0;
        case WM_NOTIFY:
            return onNotify(reinterpret_cast<NMHDR*>(lp));
        case WM_SETCURSOR:
            if (LOWORD(lp) == HTCLIENT) {
                POINT spt{};
                GetCursorPos(&spt);
                ScreenToClient(hwnd, &spt);
                const POINT pt{logical(spt.x), logical(spt.y)};
                if (hitTestCaption(pt, clientLogicalWidth()) >= 0) {
                    SetCursor(LoadCursorW(nullptr, IDC_HAND));
                    return TRUE;
                }
                int hg = -1, hi = -1;
                if (hitTestSeg(pt, hg, hi)) {
                    SetCursor(LoadCursorW(nullptr, IDC_HAND));
                    return TRUE;
                }
            }
            break;
        case WM_MOUSEMOVE:
            onMouseMove(GET_X_LPARAM(lp), GET_Y_LPARAM(lp));
            return 0;
        case WM_MOUSELEAVE:
            onMouseLeave();
            return 0;
        case WM_LBUTTONDOWN:
            onLButtonDown(GET_X_LPARAM(lp), GET_Y_LPARAM(lp));
            return 0;
        case WM_LBUTTONUP:
            onLButtonUp(GET_X_LPARAM(lp), GET_Y_LPARAM(lp));
            return 0;
        case WM_CAPTURECHANGED:
            rtDraggingScroll = false;
            if (capDown != -1) {
                capDown = -1;
                capHover = -1;
                invalidateCaptionButtons();
            }
            if (segDownGroup != -1) {
                const int oldG = segDownGroup;
                segDownGroup = -1;
                segDownIdx = -1;
                segDragging = false;
                segDragHoverIdx = -1;
                triggerSegAnim(oldG);
                invalidateSegGroup(oldG);
            }
            return 0;
        case WM_RBUTTONUP:
            onRButtonUp(GET_X_LPARAM(lp), GET_Y_LPARAM(lp));
            return 0;
        case WM_MOUSEWHEEL:
            onMouseWheel(GET_WHEEL_DELTA_WPARAM(wp));
            return 0;
        case WM_KEYDOWN:
            onKeyDown(wp);
            return 0;
        case WM_TIMER:
            if (wp == flushTimerId) {
                checkLocalDay();
                if (tab == 1 && IsWindowVisible(hwnd) && !IsIconic(hwnd) && dateRange().second >= localDay()) {
                    getHistory(true);
                }
            } else if (wp == selfUsageTimerId) {
                if (!IsWindowVisible(hwnd) || IsIconic(hwnd)) {
                    syncSelfUsageTimer(false);
                    return 0;
                }
                selfUsage.sample();
                invalidateFooter();
                if (footerHoverPill >= 0) {
                    showFooterMetricTooltip(footerHoverPill);
                }
            } else if (wp == autoUpdateTimerId) {
                KillTimer(hwnd, autoUpdateTimerId);
                if (prefs.autoCheckUpdates && !prefs.updateSourceUrl.empty()) {
                    startUpdateCheck(false);
                }
            } else if (wp == downloadAnimTimerId) {
                ++downloadAnimPhase;
                // Only the indeterminate bar animates; determinate progress repaints via progress events.
                if (downloadTotalBytes == 0 && IsWindowVisible(hwnd) && !IsIconic(hwnd)) {
                    const int W = clientLogicalWidth();
                    if (isBannerVisible()) {
                        RECT banRc{0, headerHeight(), W, headerHeight() + bannerHeight()};
                        invalidateLogicalRect(banRc, 2);
                    }
                    if (tab == 2) {
                        RECT crc{};
                        GetClientRect(hwnd, &crc);
                        const int H = std::max(440, logical(crc.bottom - crc.top));
                        const auto S = computeSettingsLayout(W, H);
                        RECT progRc{S.rightCard.left, S.updProgY - 4, S.rightCard.right, S.updProgY + 26};
                        invalidateLogicalRect(progRc, 4);
                    }
                }
            } else if (wp == probeTimerId) {
                KillTimer(hwnd, probeTimerId);
                writeProbeSummary();
                quitting = true;
                DestroyWindow(hwnd);
            }
            return 0;
        case vsyncTickEvent:
            onVsyncTick();
            return 0;
        case usageReadyEvent:
            if (refreshDailyUsage(localDay())) {
                rebuildRealtimeRows(); updateTrayTooltip();
                if (hwnd && IsWindowVisible(hwnd) && !IsIconic(hwnd) && tab == 0) InvalidateRect(hwnd,nullptr,FALSE);
                if (popup && IsWindowVisible(popup)) InvalidateRect(popup,nullptr,FALSE);
            }
            return 0;
        case historyReadyEvent:
            acceptHistoryPage();
            return 0;
        case deferredHistoryEvent:
            if (deferredHistoryPending && tab == 1) {
                deferredHistoryPending = false;
                getHistory(false);
            }
            return 0;
        case updated:
            consumeFrames();
            return 0;
        case iconLoadedEvent:
            onIconsLoaded();
            return 0;
        case persistDoneEvent:
            persistNotifyPosted.store(false);
            if (IsWindowVisible(hwnd) && !IsIconic(hwnd)) {
                RECT crc{};
                GetClientRect(hwnd, &crc);
                const int W = std::max(600, logical(crc.right - crc.left));
                const int H = std::max(440, logical(crc.bottom - crc.top));
                RECT footRc{0, H - footerHeight() - 2, W, H};
                invalidateLogicalRect(footRc, 2);
            }
            return 0;
        case updateDoneEvent:
            onUpdateCheckFinished();
            return 0;
        case updateProgressEvent:
            onUpdateProgress();
            return 0;
        case updateDownloadDoneEvent:
            onUpdateDownloadFinished();
            return 0;
        case reopenEvent:
            showMainWindow();
            return 0;
        case trayEvent:
            if (lp == WM_LBUTTONUP) {
                if (popup && IsWindowVisible(popup)) {
                    ShowWindow(popup, SW_HIDE);
                } else {
                    POINT pt{};
                    GetCursorPos(&pt);
                    showPopupAt(pt);
                }
            } else if (lp == WM_LBUTTONDBLCLK) {
                showMainWindow();
            } else if (lp == WM_RBUTTONUP || lp == WM_CONTEXTMENU) {
                showTrayMenu();
            }
            return 0;
        case WM_CLOSE:
            if (!quitting && prefs.closeToTray) {
                footerHoverPill = -1;
                syncSelfUsageTimer(false);
                ShowWindow(hwnd, SW_HIDE);
                trimIdleMemory();
                return 0;
            }
            DestroyWindow(hwnd);
            return 0;
        case WM_ENDSESSION:
            if (wp) {
                quitting = true;
                shutdown();
            }
            return 0;
        case WM_DESTROY:
            shutdown();
            PostQuitMessage(0);
            return 0;
        }
        return DefWindowProcW(hwnd, msg, wp, lp);
    }

    static LRESULT CALLBACK wndProc(HWND w, UINT m, WPARAM wp, LPARAM lp) {
        Dashboard* self = nullptr;
        if (m == WM_NCCREATE) {
            auto* cs = reinterpret_cast<CREATESTRUCTW*>(lp);
            self = static_cast<Dashboard*>(cs->lpCreateParams);
            SetWindowLongPtrW(w, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
            self->hwnd = w;
        } else {
            self = reinterpret_cast<Dashboard*>(GetWindowLongPtrW(w, GWLP_USERDATA));
        }
        return self ? self->message(m, wp, lp) : DefWindowProcW(w, m, wp, lp);
    }

    static LRESULT CALLBACK popupProc(HWND w, UINT m, WPARAM wp, LPARAM lp) {
        Dashboard* self = nullptr;
        if (m == WM_NCCREATE) {
            auto* cs = reinterpret_cast<CREATESTRUCTW*>(lp);
            self = static_cast<Dashboard*>(cs->lpCreateParams);
            SetWindowLongPtrW(w, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
            self->popup = w;
        } else {
            self = reinterpret_cast<Dashboard*>(GetWindowLongPtrW(w, GWLP_USERDATA));
        }
        return self ? self->popupMessage(m, wp, lp) : DefWindowProcW(w, m, wp, lp);
    }

public:
    int run(HINSTANCE inst, bool silentStart, const std::wstring& dataDir, const std::wstring& probeOut, const std::wstring& winClass) {
        if (!init(inst, silentStart, dataDir, probeOut, winClass)) return 1;
        MSG msg{};
        while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
            if (msg.message == WM_KEYDOWN && (GetKeyState(VK_CONTROL) & 0x8000) &&
                (msg.wParam == '1' || msg.wParam == '2' || msg.wParam == '3') &&
                (msg.hwnd == hwnd || IsChild(hwnd, msg.hwnd))) {
                switchTab(int(msg.wParam - '1'));
                continue;
            }
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
        return int(msg.wParam);
    }
};

std::wstring hashScopeSuffix(const std::wstring& dataDir) {
    if (dataDir.empty()) return {};
    std::wstring norm = lower(dataDir);
    while (norm.size() > 1 && (norm.back() == L'\\' || norm.back() == L'/')) norm.pop_back();
    uint64_t h = 14695981039346656037ULL;
    for (wchar_t c : norm) {
        h ^= uint64_t(c);
        h *= 1099511628211ULL;
    }
    wchar_t buf[24];
    swprintf(buf, std::size(buf), L".%016llx", static_cast<unsigned long long>(h));
    return buf;
}

struct InstanceGuard {
    HANDLE mutex{};
    bool primary{};
    ~InstanceGuard() { if (mutex) CloseHandle(mutex); }
};

InstanceGuard claimInstance(const std::wstring& scopeSuffix) {
    InstanceGuard g{};
    const std::wstring mutexName = L"Local\\FlowScope.SingleInstance.Mutex" + scopeSuffix;
    g.mutex = CreateMutexW(nullptr, FALSE, mutexName.c_str());
    if (!g.mutex) return g;
    g.primary = (GetLastError() != ERROR_ALREADY_EXISTS);
    return g;
}

void enablePerMonitorDpiAwareness() {
    HMODULE user32 = GetModuleHandleW(L"user32.dll");
    if (user32) {
        using SetDpiCtxFn = BOOL(WINAPI*)(DPI_AWARENESS_CONTEXT);
        auto fn = reinterpret_cast<SetDpiCtxFn>(reinterpret_cast<void*>(GetProcAddress(user32, "SetProcessDpiAwarenessContext")));
        if (fn && fn(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2)) return;
    }
    SetProcessDPIAware();
}

} // namespace

int WINAPI wWinMain(HINSTANCE inst, HINSTANCE, PWSTR, int) {
    const wchar_t* fullCmd = GetCommandLineW();
    if (isUpdaterHelperCommandLine(fullCmd)) {
        return runUpdaterHelperFromCommandLine(fullCmd);
    }

    int configStartupMode = 0; // 1 = on, -1 = off
    std::wstring startupUser;
    bool silentArg = false;
    bool elevationAttempted = false;
    std::wstring customDataDir;
    std::wstring probePath;

    if (fullCmd && *fullCmd) {
        int argc = 0;
        if (LPWSTR* argv = CommandLineToArgvW(fullCmd, &argc)) {
            for (int i = 1; i < argc; ++i) {
                const auto arg = fsutil::asciiLower(argv[i]);
                if (arg == L"--configure-startup-on") {
                    configStartupMode = 1;
                } else if (arg == L"--configure-startup-off") {
                    configStartupMode = -1;
                } else if (arg == L"--startup-user" && i + 1 < argc) {
                    startupUser = argv[++i];
                } else if (arg == L"--silent" || arg == L"-silent" || arg == L"/silent" || arg == L"--startup") {
                    silentArg = true;
                } else if (arg == L"--elevation-attempted") {
                    elevationAttempted = true;
                } else if (arg == L"--data-dir" && i + 1 < argc) {
                    customDataDir = argv[++i];
                } else if (arg == L"--probe" && i + 1 < argc) {
                    probePath = argv[++i];
                }
            }
            LocalFree(argv);
        }
    }

    if (configStartupMode != 0) {
        ComGuard com;
        return setStartup(configStartupMode > 0, startupUser) ? 0 : 1;
    }

    enablePerMonitorDpiAwareness();

    const std::wstring dir = customDataDir.empty() ? defaultDirectory() : customDataDir;
    const std::wstring scopeSuffix = customDataDir.empty() ? std::wstring{} : hashScopeSuffix(customDataDir);
    const std::wstring scopedWindowClass = std::wstring(windowClass) + scopeSuffix;

    const auto bootPrefs = readPreferences(dir, false);
    const bool elevated = fsutil::isCurrentProcessElevated();
    if (!elevated && bootPrefs.elevateOnLaunch && !elevationAttempted && probePath.empty()) {
        if (relaunchElevated()) return 0;
    }

    const auto guard = claimInstance(scopeSuffix);
    if (!guard.primary) {
        if (HWND existing = FindWindowW(scopedWindowClass.c_str(), nullptr)) {
            PostMessageW(existing, reopenEvent, 0, 0);
        }
        return 0;
    }

    if (elevated) {
        cleanupOrphanEtwSessions();
    }
    cleanupStaleUpdateDirs();
    if (customDataDir.empty()) {
        migrateLegacyStartup(false);
    }

    ComGuard com;
    GdiplusGuard gdip;
    INITCOMMONCONTROLSEX icc{sizeof(icc), ICC_LISTVIEW_CLASSES | ICC_DATE_CLASSES | ICC_STANDARD_CLASSES};
    InitCommonControlsEx(&icc);

    Dashboard app;
    return app.run(inst, silentArg, dir, probePath, scopedWindowClass);
}
