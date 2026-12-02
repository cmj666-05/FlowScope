#pragma once

#include <windows.h>
#include <algorithm>
#include <array>
#include <cwchar>
#include <cwctype>
#include <string>
#include <unordered_set>
#include <vector>

namespace fs_font {

enum class Role {
    Ui,      // Primary UI text & CJK labels (PingFang SC -> HarmonyOS Sans SC -> MiSans -> Noto Sans SC -> YaHei UI)
    Display, // KPI figures & Latin/brand display (SF Pro Display -> Inter -> Segoe UI Variable Display -> Ui)
    Mono     // Tabular rates & code snippets (SF Mono -> JetBrains Mono -> Cascadia Mono -> Consolas)
};

class FontManager {
public:
    static FontManager& instance() {
        static FontManager mgr;
        return mgr;
    }

    // Scans <dir>\fonts for *.ttf / *.otf / *.ttc and loads them privately for this process only.
    void loadPrivateDirectory(const std::wstring& baseDir) {
        if (baseDir.empty()) return;
        std::wstring fontsDir = baseDir;
        if (!fontsDir.empty() && fontsDir.back() != L'\\' && fontsDir.back() != L'/') {
            fontsDir.push_back(L'\\');
        }
        fontsDir += L"fonts";

        const DWORD attrs = GetFileAttributesW(fontsDir.c_str());
        if (attrs == INVALID_FILE_ATTRIBUTES || !(attrs & FILE_ATTRIBUTE_DIRECTORY)) return;

        bool loadedAny = false;
        static constexpr std::array<const wchar_t*, 3> kPatterns{L"\\*.ttf", L"\\*.otf", L"\\*.ttc"};
        for (const wchar_t* pat : kPatterns) {
            WIN32_FIND_DATAW fd{};
            const std::wstring query = fontsDir + pat;
            HANDLE hFind = FindFirstFileW(query.c_str(), &fd);
            if (hFind == INVALID_HANDLE_VALUE) continue;
            do {
                if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
                const std::wstring fullPath = fontsDir + L"\\" + fd.cFileName;
                const std::wstring key = toLower(fullPath);
                if (loadedPathsSet_.contains(key)) continue;
                if (AddFontResourceExW(fullPath.c_str(), FR_PRIVATE, nullptr) > 0) {
                    loadedPaths_.push_back(fullPath);
                    loadedPathsSet_.insert(key);
                    loadedAny = true;
                }
            } while (FindNextFileW(hFind, &fd));
            FindClose(hFind);
        }
        if (loadedAny) {
            scanned_ = false;
        }
    }

    void unloadPrivateFonts() {
        for (const auto& p : loadedPaths_) {
            RemoveFontResourceExW(p.c_str(), FR_PRIVATE, nullptr);
        }
        loadedPaths_.clear();
        loadedPathsSet_.clear();
        scanned_ = false;
    }

    void ensureScanned() {
        if (scanned_) return;
        available_.clear();
        HDC dc = GetDC(nullptr);
        if (dc) {
            LOGFONTW lf{};
            lf.lfCharSet = DEFAULT_CHARSET;
            EnumFontFamiliesExW(dc, &lf, &enumProc, reinterpret_cast<LPARAM>(this), 0);
            ReleaseDC(nullptr, dc);
        }
        uiBase_ = pickFirst({
            L"PingFang SC",
            L"苹方-简",
            L"HarmonyOS Sans SC",
            L"MiSans",
            L"Sarasa UI SC",
            L"Noto Sans SC",
            L"Source Han Sans SC",
            L"Segoe UI Variable Text",
            L"Microsoft YaHei UI"
        }, L"Microsoft YaHei UI");

        displayBase_ = pickFirst({
            L"SF Pro Display",
            L"SF Pro Text",
            L"SF Pro",
            L"Inter",
            L"Segoe UI Variable Display",
            L"Segoe UI Variable Text",
            L"PingFang SC",
            L"HarmonyOS Sans SC",
            L"MiSans",
            L"Noto Sans SC",
            L"Segoe UI"
        }, uiBase_);

        monoBase_ = pickFirst({
            L"SF Mono",
            L"JetBrains Mono",
            L"Cascadia Mono",
            L"Consolas"
        }, L"Consolas");

        scanned_ = true;
    }

    const std::wstring& uiFace() {
        ensureScanned();
        return uiBase_;
    }

    const std::wstring& displayFace() {
        ensureScanned();
        return displayBase_;
    }

    const std::wstring& monoFace() {
        ensureScanned();
        return monoBase_;
    }

    HFONT createFontPx(int heightPx, int weight = FW_NORMAL, Role role = Role::Ui,
                       bool italic = false, bool strikeout = false) {
        ensureScanned();
        const std::wstring& base = (role == Role::Display) ? displayBase_
                                 : (role == Role::Mono ? monoBase_ : uiBase_);

        std::wstring chosenFace = base;
        int chosenWeight = weight;

        // Static sub-family matching for true Medium (500) / SemiBold (600) weights without GDI synthetic bolding.
        // Skip variable fonts (e.g. Segoe UI Variable *) whose weight axis works natively via lfWeight.
        const bool isVariableFamily = (base.find(L"Variable") != std::wstring::npos);
        if (!isVariableFamily && weight >= FW_MEDIUM && weight < FW_BOLD) {
            if (weight >= FW_SEMIBOLD) {
                if (trySubfamily(base, L" Semibold", chosenFace) ||
                    trySubfamily(base, L" SemiBold", chosenFace) ||
                    trySubfamily(base, L" Medium", chosenFace)) {
                    chosenWeight = FW_NORMAL;
                }
            } else {
                if (trySubfamily(base, L" Medium", chosenFace)) {
                    chosenWeight = FW_NORMAL;
                }
            }
        }

        LOGFONTW lf{};
        lf.lfHeight = -std::max(8, heightPx);
        lf.lfWeight = chosenWeight;
        lf.lfItalic = italic ? TRUE : FALSE;
        lf.lfStrikeOut = strikeout ? TRUE : FALSE;
        lf.lfQuality = CLEARTYPE_QUALITY;
        lf.lfCharSet = DEFAULT_CHARSET;
        lf.lfOutPrecision = OUT_TT_PRECIS;
        lf.lfPitchAndFamily = (role == Role::Mono) ? (FIXED_PITCH | FF_MODERN) : (DEFAULT_PITCH | FF_SWISS);
        wcsncpy(lf.lfFaceName, chosenFace.c_str(), LF_FACESIZE - 1);
        lf.lfFaceName[LF_FACESIZE - 1] = L'\0';
        HFONT f = CreateFontIndirectW(&lf);
        if (!f) {
            wcsncpy(lf.lfFaceName, L"Microsoft YaHei UI", LF_FACESIZE - 1);
            lf.lfWeight = weight;
            f = CreateFontIndirectW(&lf);
        }
        return f;
    }

private:
    FontManager() = default;
    ~FontManager() { unloadPrivateFonts(); }

    static std::wstring toLower(std::wstring s) {
        for (auto& c : s) c = wchar_t(std::towlower(c));
        return s;
    }

    static int CALLBACK enumProc(const LOGFONTW* lf, const TEXTMETRICW*, DWORD, LPARAM lp) {
        if (lf && lp && lf->lfFaceName[0] != L'\0' && lf->lfFaceName[0] != L'@') {
            auto* self = reinterpret_cast<FontManager*>(lp);
            self->available_.insert(toLower(lf->lfFaceName));
        }
        return 1;
    }

    bool hasFamily(const std::wstring& name) const {
        if (name.empty() || name.size() >= LF_FACESIZE) return false;
        return available_.contains(toLower(name));
    }

    bool trySubfamily(const std::wstring& base, const wchar_t* suffix, std::wstring& out) const {
        const std::wstring cand = base + suffix;
        if (hasFamily(cand)) {
            out = cand;
            return true;
        }
        return false;
    }

    std::wstring pickFirst(std::initializer_list<const wchar_t*> candidates, const std::wstring& fallback) const {
        for (const wchar_t* c : candidates) {
            if (hasFamily(c)) return c;
        }
        return fallback;
    }

    std::vector<std::wstring> loadedPaths_;
    std::unordered_set<std::wstring> loadedPathsSet_;
    std::unordered_set<std::wstring> available_;
    std::wstring uiBase_{L"Microsoft YaHei UI"};
    std::wstring displayBase_{L"Segoe UI"};
    std::wstring monoBase_{L"Consolas"};
    bool scanned_{false};
};

} // namespace fs_font
