#pragma once
#include <windows.h>
#include <commdlg.h>
#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <string>
#include <string_view>
#include <vector>
#include "common.hpp"
#include "history.hpp"

namespace fs_export {

enum class ExportFormat {
    Csv = 1,
    Json = 2
};

struct ExportPeriodRow {
    std::wstring label;
    int day{};
    int hour{-1};
    Bytes bytes;
};

struct ExportAppRow {
    std::wstring appPath;
    std::wstring displayName;
    Bytes bytes;
};

struct HistoryExportData {
    std::wstring modeName;
    std::wstring rangeLabel;
    std::wstring scopeHint;
    std::wstring granularityName;
    std::wstring queryFilter;
    std::wstring exportedAt;
    Bytes summaryTotal;
    std::vector<ExportPeriodRow> periods;
    std::vector<ExportAppRow> apps;
};

struct ExportDialogResult {
    bool chosen{};
    ExportFormat format{ExportFormat::Csv};
    std::wstring path;
};

inline std::wstring currentTimestampWide() {
    SYSTEMTIME st{};
    GetLocalTime(&st);
    wchar_t buf[32];
    std::swprintf(buf, sizeof(buf) / sizeof(buf[0]), L"%04u-%02u-%02u %02u:%02u:%02u",
                  unsigned(st.wYear), unsigned(st.wMonth), unsigned(st.wDay),
                  unsigned(st.wHour), unsigned(st.wMinute), unsigned(st.wSecond));
    return buf;
}

inline std::wstring sanitizeFileComponent(std::wstring_view raw) {
    std::wstring out;
    out.reserve(raw.size());
    for (wchar_t c : raw) {
        if (c < 0x20 || c == L'\\' || c == L'/' || c == L':' || c == L'*' ||
            c == L'?' || c == L'"' || c == L'<' || c == L'>' || c == L'|') {
            out.push_back(L'_');
        } else {
            out.push_back(c);
        }
    }
    return out;
}

inline std::string escapeCsvField(std::string_view s) {
    bool needsQuote = false;
    for (char c : s) {
        if (c == ',' || c == '"' || c == '\r' || c == '\n') {
            needsQuote = true;
            break;
        }
    }
    if (!needsQuote) return std::string(s);
    std::string out;
    out.reserve(s.size() + 4);
    out.push_back('"');
    for (char c : s) {
        if (c == '"') out.push_back('"');
        out.push_back(c);
    }
    out.push_back('"');
    return out;
}

inline std::string escapeJsonString(std::string_view s) {
    std::string out;
    out.reserve(s.size() + 8);
    out.push_back('"');
    for (unsigned char ch : s) {
        switch (ch) {
        case '"': out += "\\\""; break;
        case '\\': out += "\\\\"; break;
        case '\b': out += "\\b"; break;
        case '\f': out += "\\f"; break;
        case '\n': out += "\\n"; break;
        case '\r': out += "\\r"; break;
        case '\t': out += "\\t"; break;
        default:
            if (ch < 0x20) {
                char buf[8];
                std::snprintf(buf, sizeof(buf), "\\u%04x", unsigned(ch));
                out += buf;
            } else {
                out.push_back(static_cast<char>(ch));
            }
            break;
        }
    }
    out.push_back('"');
    return out;
}

inline std::string buildHistoryCsvUtf8Bom(const HistoryExportData& data) {
    std::string out;
    out.reserve(2048 + data.apps.size() * 96 + data.periods.size() * 64);
    // UTF-8 BOM for clean Excel compatibility on Windows
    out.append("\xEF\xBB\xBF", 3);

    auto appendCsvRow = [&](std::initializer_list<std::string> cols) {
        bool first = true;
        for (const auto& col : cols) {
            if (!first) out.push_back(',');
            first = false;
            out += escapeCsvField(col);
        }
        out += "\r\n";
    };

    const std::string exportedAt = fsutil::wideToUtf8(data.exportedAt.empty() ? currentTimestampWide() : data.exportedAt);
    appendCsvRow({"项目", "值"});
    appendCsvRow({"导出时间", exportedAt});
    appendCsvRow({"采集模式", fsutil::wideToUtf8(data.modeName)});
    appendCsvRow({"日期范围", fsutil::wideToUtf8(data.rangeLabel)});
    appendCsvRow({"统计维度", fsutil::wideToUtf8(data.scopeHint)});
    appendCsvRow({"时间粒度", fsutil::wideToUtf8(data.granularityName)});
    appendCsvRow({"搜索筛选", data.queryFilter.empty() ? "无" : fsutil::wideToUtf8(data.queryFilter)});
    appendCsvRow({"应用数量", std::to_string(data.apps.size())});
    appendCsvRow({"总上传(字节)", std::to_string(data.summaryTotal.up)});
    appendCsvRow({"总下载(字节)", std::to_string(data.summaryTotal.down)});
    appendCsvRow({"总合计(字节)", std::to_string(data.summaryTotal.total())});
    out += "\r\n";

    appendCsvRow({"应用排行", "", "", "", ""});
    appendCsvRow({"应用名称", "完整路径", "上传(字节)", "下载(字节)", "合计(字节)"});
    for (const auto& app : data.apps) {
        appendCsvRow({
            fsutil::wideToUtf8(app.displayName),
            fsutil::wideToUtf8(app.appPath),
            std::to_string(app.bytes.up),
            std::to_string(app.bytes.down),
            std::to_string(app.bytes.total())
        });
    }
    out += "\r\n";

    appendCsvRow({"时段明细", "", "", "", "", ""});
    appendCsvRow({"时段标签", "日期", "小时", "上传(字节)", "下载(字节)", "合计(字节)"});
    for (const auto& p : data.periods) {
        appendCsvRow({
            fsutil::wideToUtf8(p.label),
            std::to_string(p.day),
            p.hour >= 0 ? std::to_string(p.hour) : "",
            std::to_string(p.bytes.up),
            std::to_string(p.bytes.down),
            std::to_string(p.bytes.total())
        });
    }
    return out;
}

inline std::string buildHistoryJsonUtf8(const HistoryExportData& data) {
    std::string out;
    out.reserve(2048 + data.apps.size() * 140 + data.periods.size() * 96);
    const std::string exportedAt = fsutil::wideToUtf8(data.exportedAt.empty() ? currentTimestampWide() : data.exportedAt);

    out += "{\n";
    out += "  \"exportedAt\": " + escapeJsonString(exportedAt) + ",\n";
    out += "  \"mode\": " + escapeJsonString(fsutil::wideToUtf8(data.modeName)) + ",\n";
    out += "  \"range\": " + escapeJsonString(fsutil::wideToUtf8(data.rangeLabel)) + ",\n";
    out += "  \"scope\": " + escapeJsonString(fsutil::wideToUtf8(data.scopeHint)) + ",\n";
    out += "  \"granularity\": " + escapeJsonString(fsutil::wideToUtf8(data.granularityName)) + ",\n";
    out += "  \"filter\": " + escapeJsonString(fsutil::wideToUtf8(data.queryFilter)) + ",\n";
    out += "  \"summary\": {\n";
    out += "    \"appCount\": " + std::to_string(data.apps.size()) + ",\n";
    out += "    \"uploadBytes\": " + std::to_string(data.summaryTotal.up) + ",\n";
    out += "    \"downloadBytes\": " + std::to_string(data.summaryTotal.down) + ",\n";
    out += "    \"totalBytes\": " + std::to_string(data.summaryTotal.total()) + "\n";
    out += "  },\n";

    out += "  \"apps\": [";
    if (!data.apps.empty()) out += "\n";
    for (size_t i = 0; i < data.apps.size(); ++i) {
        const auto& app = data.apps[i];
        out += "    {\"name\": " + escapeJsonString(fsutil::wideToUtf8(app.displayName))
            + ", \"path\": " + escapeJsonString(fsutil::wideToUtf8(app.appPath))
            + ", \"uploadBytes\": " + std::to_string(app.bytes.up)
            + ", \"downloadBytes\": " + std::to_string(app.bytes.down)
            + ", \"totalBytes\": " + std::to_string(app.bytes.total()) + "}";
        out += (i + 1 < data.apps.size()) ? ",\n" : "\n  ";
    }
    out += "],\n";

    out += "  \"periods\": [";
    if (!data.periods.empty()) out += "\n";
    for (size_t i = 0; i < data.periods.size(); ++i) {
        const auto& p = data.periods[i];
        out += "    {\"label\": " + escapeJsonString(fsutil::wideToUtf8(p.label))
            + ", \"day\": " + std::to_string(p.day)
            + ", \"hour\": " + (p.hour >= 0 ? std::to_string(p.hour) : "null")
            + ", \"uploadBytes\": " + std::to_string(p.bytes.up)
            + ", \"downloadBytes\": " + std::to_string(p.bytes.down)
            + ", \"totalBytes\": " + std::to_string(p.bytes.total()) + "}";
        out += (i + 1 < data.periods.size()) ? ",\n" : "\n  ";
    }
    out += "]\n";
    out += "}\n";
    return out;
}

inline bool writeBytesToFile(const std::wstring& path, const std::string& content, std::wstring* errorOut = nullptr) {
    HANDLE file = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) {
        if (errorOut) *errorOut = L"无法创建目标文件（错误码 " + std::to_wstring(GetLastError()) + L"）";
        return false;
    }
    const char* ptr = content.data();
    size_t remaining = content.size();
    bool ok = true;
    while (remaining > 0) {
        const DWORD chunk = static_cast<DWORD>(std::min<size_t>(remaining, 1024 * 1024));
        DWORD written = 0;
        if (!WriteFile(file, ptr, chunk, &written, nullptr) || written == 0) {
            if (errorOut) *errorOut = L"写入文件失败（错误码 " + std::to_wstring(GetLastError()) + L"）";
            ok = false;
            break;
        }
        ptr += written;
        remaining -= written;
    }
    CloseHandle(file);
    return ok;
}

inline ExportDialogResult promptHistoryExportFile(
    HWND owner,
    const std::wstring& defaultBaseName,
    ExportFormat initialFormat = ExportFormat::Csv) {
    ExportDialogResult result{};

    HMODULE comdlg = LoadLibraryExW(L"comdlg32.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!comdlg) return result;
    struct LibGuard {
        HMODULE h;
        ~LibGuard() { if (h) FreeLibrary(h); }
    } guard{comdlg};

    using GetSaveFileNameWFn = BOOL(WINAPI*)(LPOPENFILENAMEW);
    auto fnGetSaveFileNameW = reinterpret_cast<GetSaveFileNameWFn>(reinterpret_cast<void*>(GetProcAddress(comdlg, "GetSaveFileNameW")));
    if (!fnGetSaveFileNameW) return result;

    std::wstring initName = sanitizeFileComponent(defaultBaseName);
    if (initName.empty()) initName = L"FlowScope-History";
    initName += (initialFormat == ExportFormat::Json) ? L".json" : L".csv";

    std::vector<wchar_t> fileBuf(32768, L'\0');
    const size_t copyLen = std::min(initName.size(), fileBuf.size() - 1);
    std::copy_n(initName.data(), copyLen, fileBuf.data());

    static constexpr wchar_t kFilter[] =
        L"CSV 表格 (UTF-8 BOM) (*.csv)\0*.csv\0"
        L"JSON 数据 (*.json)\0*.json\0\0";

    OPENFILENAMEW ofn{};
    ofn.lStructSize = sizeof(ofn);
    ofn.hwndOwner = owner;
    ofn.lpstrFilter = kFilter;
    ofn.nFilterIndex = (initialFormat == ExportFormat::Json) ? 2 : 1;
    ofn.lpstrFile = fileBuf.data();
    ofn.nMaxFile = static_cast<DWORD>(fileBuf.size());
    ofn.lpstrTitle = L"导出历史流量数据";
    ofn.lpstrDefExt = (initialFormat == ExportFormat::Json) ? L"json" : L"csv";
    ofn.Flags = OFN_OVERWRITEPROMPT | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR | OFN_HIDEREADONLY;

    if (!fnGetSaveFileNameW(&ofn)) return result;

    std::wstring chosenPath(fileBuf.data());
    if (chosenPath.empty()) return result;

    const auto lowerPath = fsutil::asciiLower(chosenPath);
    ExportFormat fmt = (ofn.nFilterIndex == 2) ? ExportFormat::Json : ExportFormat::Csv;
    if (lowerPath.ends_with(L".json")) {
        fmt = ExportFormat::Json;
    } else if (lowerPath.ends_with(L".csv")) {
        fmt = ExportFormat::Csv;
    } else {
        chosenPath += (fmt == ExportFormat::Json) ? L".json" : L".csv";
    }

    result.chosen = true;
    result.format = fmt;
    result.path = std::move(chosenPath);
    return result;
}

inline bool exportHistoryInteractive(
    HWND owner,
    const HistoryExportData& data,
    const std::wstring& defaultBaseName,
    std::wstring& statusMsgOut,
    ExportFormat initialFormat = ExportFormat::Csv) {
    statusMsgOut.clear();
    const auto dlg = promptHistoryExportFile(owner, defaultBaseName, initialFormat);
    if (!dlg.chosen) return false;

    const std::string payload = (dlg.format == ExportFormat::Json)
        ? buildHistoryJsonUtf8(data)
        : buildHistoryCsvUtf8Bom(data);

    std::wstring err;
    if (!writeBytesToFile(dlg.path, payload, &err)) {
        statusMsgOut = L"导出失败：" + err;
        return false;
    }

    const size_t slash = dlg.path.find_last_of(L"\\/");
    const std::wstring fileName = (slash == std::wstring::npos) ? dlg.path : dlg.path.substr(slash + 1);
    statusMsgOut = (dlg.format == ExportFormat::Json ? L"已导出 JSON：" : L"已导出 CSV：") + fileName;
    return true;
}

} // namespace fs_export
