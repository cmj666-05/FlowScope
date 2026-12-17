#pragma once
#include "updater.hpp"
#include "insights.hpp"
#include <windows.h>
#include <string>
#include <string_view>

struct Preferences {
    bool autostart{}, silent{true}, closeToTray{true};
    int retention{90};
    bool elevateOnLaunch{true};
    bool autoCheckUpdates{true};
    std::wstring updateSourceUrl{kDefaultUpdateSourceUrl};
    std::wstring skippedVersion;
    std::wstring clashEndpoint;
    std::wstring clashSecret;
    bool etwExcludeLoopback{true};
    int themeMode{0};
    bool glassMode{true};
    bool highPerfCache{true};
    bool enableDiagLog{false};
    insights::Options insights;
    bool legacySecret{}, secretUnreadable{};
    std::wstring lockedSecret;
};
std::wstring defaultDirectory();
int localDay(int offset = 0);
int localHour();
SYSTEMTIME fromDay(int date);
int dayKey(const SYSTEMTIME& t);
Preferences readPreferences(const std::wstring& directory, bool checkAutostart = true);
bool savePreferences(const std::wstring& directory, Preferences value, DWORD* error = nullptr);
bool setStartup(bool enabled, const std::wstring& expectedUser = {});
bool migrateLegacyStartup(bool allowElevation = true);
bool isSystemDarkMode();
void appendDiagLog(const std::wstring& directory, bool enabled, std::wstring_view line);
