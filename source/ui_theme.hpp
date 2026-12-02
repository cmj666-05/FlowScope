#pragma once
#include <windows.h>

namespace fs_ui {

struct ThemePalette {
    bool isDark{};

    COLORREF canvasBg{};
    COLORREF cardBg{};
    COLORREF softBg{};
    COLORREF trackBg{};
    COLORREF hoverBg{};
    COLORREF stripeBg{};
    COLORREF tableHeadBg{};
    COLORREF borderCol{};
    COLORREF strongBorder{};
    COLORREF dividerCol{};
    COLORREF shadowCol{};
    BYTE shadowAlpha{};

    COLORREF inkPrimary{};
    COLORREF inkSecondary{};
    COLORREF inkMuted{};
    COLORREF inkFaint{};
    COLORREF onAccent{};

    COLORREF accentBlue{};
    COLORREF accentHover{};
    COLORREF accentPressed{};
    COLORREF accentTint{};
    COLORREF accentTintHover{};
    COLORREF accentTintBorder{};
    COLORREF updatePanelBg{};
    COLORREF progressTrackBg{};

    COLORREF downColor{};
    COLORREF upColor{};

    COLORREF emeraldText{};
    COLORREF emeraldBg{};
    COLORREF emeraldBorder{};

    COLORREF amberText{};
    COLORREF amberBg{};
    COLORREF amberBorder{};

    COLORREF roseText{};
    COLORREF roseBg{};
    COLORREF roseBorder{};

    COLORREF toggleOff{};
    COLORREF toggleOffHover{};
    COLORREF toggleKnob{};

    COLORREF segHoverBg{};
    COLORREF segDownBg{};
    COLORREF cancelDownBg{};
    COLORREF pauseActiveDownBg{};
    COLORREF tooltipShadowCol{};
    BYTE tooltipShadowAlpha{};
    COLORREF chartHaloCol{};

    // Liquid glass surface tokens (composited over live DWM Acrylic backdrop)
    COLORREF glassWashCol{};
    BYTE glassWashAlpha{};
    COLORREF glassCardCol{};
    BYTE glassCardAlpha{};
    COLORREF glassSoftCol{};
    BYTE glassSoftAlpha{};
    COLORREF glassTrackCol{};
    BYTE glassTrackAlpha{};
    COLORREF glassSpecTopCol{};
    BYTE glassSpecTopAlpha{};
    COLORREF glassSpecBotCol{};
    BYTE glassSpecBotAlpha{};
    BYTE glassSheenAlpha{};

    COLORREF chartPalette[10]{};
};

inline const ThemePalette& lightTheme() {
    static constexpr ThemePalette kLight{
        /* isDark */ false,

        /* canvasBg */ RGB(244, 247, 251),
        /* cardBg */ RGB(255, 255, 255),
        /* softBg */ RGB(241, 245, 249),
        /* trackBg */ RGB(234, 240, 247),
        /* hoverBg */ RGB(248, 250, 252),
        /* stripeBg */ RGB(251, 253, 255),
        /* tableHeadBg */ RGB(248, 250, 253),
        /* borderCol */ RGB(224, 231, 240),
        /* strongBorder */ RGB(203, 213, 225),
        /* dividerCol */ RGB(238, 242, 247),
        /* shadowCol */ RGB(15, 23, 42),
        /* shadowAlpha */ 10,

        /* inkPrimary */ RGB(15, 23, 42),
        /* inkSecondary */ RGB(71, 85, 105),
        /* inkMuted */ RGB(82, 96, 117),
        /* inkFaint */ RGB(100, 116, 139),
        /* onAccent */ RGB(255, 255, 255),

        /* accentBlue */ RGB(37, 99, 235),
        /* accentHover */ RGB(29, 78, 216),
        /* accentPressed */ RGB(30, 64, 175),
        /* accentTint */ RGB(239, 246, 255),
        /* accentTintHover */ RGB(224, 238, 255),
        /* accentTintBorder */ RGB(191, 219, 254),
        /* updatePanelBg */ RGB(246, 250, 255),
        /* progressTrackBg */ RGB(219, 234, 254),

        /* downColor */ RGB(8, 145, 178),
        /* upColor */ RGB(234, 88, 12),

        /* emeraldText */ RGB(5, 150, 105),
        /* emeraldBg */ RGB(236, 253, 245),
        /* emeraldBorder */ RGB(167, 243, 208),

        /* amberText */ RGB(180, 83, 9),
        /* amberBg */ RGB(255, 251, 235),
        /* amberBorder */ RGB(253, 230, 138),

        /* roseText */ RGB(225, 29, 72),
        /* roseBg */ RGB(255, 241, 242),
        /* roseBorder */ RGB(254, 205, 211),

        /* toggleOff */ RGB(148, 163, 184),
        /* toggleOffHover */ RGB(100, 116, 139),
        /* toggleKnob */ RGB(255, 255, 255),

        /* segHoverBg */ RGB(243, 246, 250),
        /* segDownBg */ RGB(222, 230, 240),
        /* cancelDownBg */ RGB(255, 228, 230),
        /* pauseActiveDownBg */ RGB(254, 243, 199),
        /* tooltipShadowCol */ RGB(15, 23, 42),
        /* tooltipShadowAlpha */ 24,
        /* chartHaloCol */ RGB(255, 255, 255),

        /* glassWashCol */ RGB(240, 246, 255),
        /* glassWashAlpha */ 0,
        /* glassCardCol */ RGB(255, 255, 255),
        /* glassCardAlpha */ 138,
        /* glassSoftCol */ RGB(255, 255, 255),
        /* glassSoftAlpha */ 104,
        /* glassTrackCol */ RGB(255, 255, 255),
        /* glassTrackAlpha */ 164,
        /* glassSpecTopCol */ RGB(255, 255, 255),
        /* glassSpecTopAlpha */ 255,
        /* glassSpecBotCol */ RGB(192, 208, 232),
        /* glassSpecBotAlpha */ 136,
        /* glassSheenAlpha */ 72,

        /* chartPalette */ {
            RGB(37, 99, 235),
            RGB(8, 145, 178),
            RGB(79, 70, 229),
            RGB(16, 185, 129),
            RGB(245, 158, 11),
            RGB(236, 72, 153),
            RGB(139, 92, 246),
            RGB(249, 115, 22),
            RGB(20, 184, 166),
            RGB(100, 116, 139)
        }
    };
    return kLight;
}

inline const ThemePalette& darkTheme() {
    static constexpr ThemePalette kDark{
        /* isDark */ true,

        /* canvasBg */ RGB(15, 23, 42),
        /* cardBg */ RGB(24, 33, 52),
        /* softBg */ RGB(30, 41, 59),
        /* trackBg */ RGB(18, 26, 43),
        /* hoverBg */ RGB(35, 48, 70),
        /* stripeBg */ RGB(27, 37, 57),
        /* tableHeadBg */ RGB(28, 39, 60),
        /* borderCol */ RGB(51, 65, 85),
        /* strongBorder */ RGB(71, 85, 105),
        /* dividerCol */ RGB(39, 51, 72),
        /* shadowCol */ RGB(2, 6, 23),
        /* shadowAlpha */ 42,

        /* inkPrimary */ RGB(241, 245, 249),
        /* inkSecondary */ RGB(203, 213, 225),
        /* inkMuted */ RGB(148, 163, 184),
        /* inkFaint */ RGB(130, 145, 168),
        /* onAccent */ RGB(255, 255, 255),

        /* accentBlue */ RGB(59, 130, 246),
        /* accentHover */ RGB(96, 165, 250),
        /* accentPressed */ RGB(37, 99, 235),
        /* accentTint */ RGB(28, 46, 78),
        /* accentTintHover */ RGB(36, 59, 99),
        /* accentTintBorder */ RGB(59, 102, 178),
        /* updatePanelBg */ RGB(21, 35, 60),
        /* progressTrackBg */ RGB(38, 56, 88),

        /* downColor */ RGB(34, 211, 238),
        /* upColor */ RGB(251, 146, 60),

        /* emeraldText */ RGB(52, 211, 153),
        /* emeraldBg */ RGB(16, 54, 43),
        /* emeraldBorder */ RGB(27, 94, 73),

        /* amberText */ RGB(251, 191, 36),
        /* amberBg */ RGB(61, 44, 16),
        /* amberBorder */ RGB(113, 78, 22),

        /* roseText */ RGB(251, 113, 133),
        /* roseBg */ RGB(66, 23, 35),
        /* roseBorder */ RGB(127, 39, 60),

        /* toggleOff */ RGB(71, 85, 105),
        /* toggleOffHover */ RGB(100, 116, 139),
        /* toggleKnob */ RGB(248, 250, 252),

        /* segHoverBg */ RGB(33, 45, 67),
        /* segDownBg */ RGB(42, 56, 82),
        /* cancelDownBg */ RGB(88, 28, 44),
        /* pauseActiveDownBg */ RGB(82, 58, 20),
        /* tooltipShadowCol */ RGB(2, 6, 23),
        /* tooltipShadowAlpha */ 95,
        /* chartHaloCol */ RGB(24, 33, 52),

        /* glassWashCol */ RGB(12, 18, 32),
        /* glassWashAlpha */ 0,
        /* glassCardCol */ RGB(18, 26, 44),
        /* glassCardAlpha */ 116,
        /* glassSoftCol */ RGB(255, 255, 255),
        /* glassSoftAlpha */ 14,
        /* glassTrackCol */ RGB(20, 30, 52),
        /* glassTrackAlpha */ 112,
        /* glassSpecTopCol */ RGB(255, 255, 255),
        /* glassSpecTopAlpha */ 104,
        /* glassSpecBotCol */ RGB(190, 214, 245),
        /* glassSpecBotAlpha */ 38,
        /* glassSheenAlpha */ 28,

        /* chartPalette */ {
            RGB(96, 165, 250),
            RGB(34, 211, 238),
            RGB(129, 140, 248),
            RGB(52, 211, 153),
            RGB(251, 191, 36),
            RGB(244, 114, 182),
            RGB(167, 139, 250),
            RGB(251, 146, 60),
            RGB(45, 212, 191),
            RGB(148, 163, 184)
        }
    };
    return kDark;
}

// themeMode: 0 = Follow System, 1 = Light, 2 = Dark
inline const ThemePalette& resolveTheme(int themeMode, bool systemDark) {
    const bool useDark = (themeMode == 2) || (themeMode == 0 && systemDark);
    return useDark ? darkTheme() : lightTheme();
}

} // namespace fs_ui
