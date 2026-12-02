#pragma once

#include <windows.h>
#include <commctrl.h>
#include <objidl.h>
#include <gdiplus.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <unordered_map>
#include <vector>

namespace fs_ui {

// Converts HICON entries from a Win32 HIMAGELIST into cached PixelFormat32bppPARGB
// Gdiplus::Bitmap instances using GetIconInfo + GetDIBits (avoiding Gdiplus::Bitmap::FromHICON,
// which drops the 32bpp alpha channel and paints solid black corners on ARGB surfaces).
class AlphaIconCache {
public:
    static constexpr size_t kMaxEntries = 512;

    AlphaIconCache() = default;
    ~AlphaIconCache() = default;

    AlphaIconCache(const AlphaIconCache&) = delete;
    AlphaIconCache& operator=(const AlphaIconCache&) = delete;
    AlphaIconCache(AlphaIconCache&&) noexcept = default;
    AlphaIconCache& operator=(AlphaIconCache&&) noexcept = default;

    void clear() {
        cache_.clear();
        lastList_ = nullptr;
    }

    void invalidate(int iconIndex) {
        cache_.erase(iconIndex);
    }

    static std::unique_ptr<Gdiplus::Bitmap> iconToBitmap(HICON hic) {
        if (!hic) return nullptr;

        struct IconInfoGuard {
            ICONINFO ii{};
            ~IconInfoGuard() {
                if (ii.hbmColor) DeleteObject(ii.hbmColor);
                if (ii.hbmMask) DeleteObject(ii.hbmMask);
            }
        } info;

        if (!GetIconInfo(hic, &info.ii)) return nullptr;

        struct MemDcGuard {
            HDC dc{};
            ~MemDcGuard() {
                if (dc) DeleteDC(dc);
            }
        } dcGuard{CreateCompatibleDC(nullptr)};
        if (!dcGuard.dc) return nullptr;

        if (info.ii.hbmColor) {
            return convertColorIcon(dcGuard.dc, info.ii.hbmColor, info.ii.hbmMask);
        }
        if (info.ii.hbmMask) {
            return convertMonochromeIcon(dcGuard.dc, info.ii.hbmMask);
        }
        return nullptr;
    }

    bool draw(Gdiplus::Graphics* gfx, HIMAGELIST il, int iconIndex, int x, int y, int size) {
        if (!gfx || !il || iconIndex < 0 || size <= 0) return false;

        if (lastList_ != il) {
            cache_.clear();
            lastList_ = il;
        }

        Gdiplus::Bitmap* bmp = nullptr;
        if (auto it = cache_.find(iconIndex); it != cache_.end()) {
            bmp = it->second.get();
        } else {
            struct IconGuard {
                HICON h{};
                ~IconGuard() {
                    if (h) DestroyIcon(h);
                }
            } iconGuard{ImageList_GetIcon(il, iconIndex, ILD_TRANSPARENT)};

            if (!iconGuard.h) return false;

            auto converted = iconToBitmap(iconGuard.h);
            if (!converted) return false;

            if (cache_.size() >= kMaxEntries) {
                cache_.clear();
            }
            bmp = converted.get();
            cache_.emplace(iconIndex, std::move(converted));
        }

        if (!bmp || bmp->GetWidth() == 0 || bmp->GetHeight() == 0) return false;

        const UINT bw = bmp->GetWidth();
        const UINT bh = bmp->GetHeight();
        const Gdiplus::InterpolationMode prevInterp = gfx->GetInterpolationMode();
        Gdiplus::Status st = Gdiplus::Ok;
        if (bw == static_cast<UINT>(size) && bh == static_cast<UINT>(size)) {
            gfx->SetInterpolationMode(Gdiplus::InterpolationModeNearestNeighbor);
            st = gfx->DrawImage(bmp, x, y);
        } else {
            gfx->SetInterpolationMode(Gdiplus::InterpolationModeBilinear);
            st = gfx->DrawImage(
                bmp,
                Gdiplus::Rect(x, y, size, size),
                0,
                0,
                static_cast<INT>(bw),
                static_cast<INT>(bh),
                Gdiplus::UnitPixel);
        }
        gfx->SetInterpolationMode(prevInterp);
        return st == Gdiplus::Ok;
    }

private:
    static constexpr int kMaxIconDim = 4096;

    static BITMAPINFO makeTopDown32Bmi(int w, int h) {
        BITMAPINFO bi{};
        bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
        bi.bmiHeader.biWidth = w;
        bi.bmiHeader.biHeight = -h;
        bi.bmiHeader.biPlanes = 1;
        bi.bmiHeader.biBitCount = 32;
        bi.bmiHeader.biCompression = BI_RGB;
        return bi;
    }

    static std::unique_ptr<Gdiplus::Bitmap> convertColorIcon(HDC dc, HBITMAP hbmColor, HBITMAP hbmMask) {
        BITMAP bm{};
        if (GetObjectW(hbmColor, sizeof(bm), &bm) == 0) return nullptr;
        if (bm.bmWidth <= 0 || bm.bmHeight <= 0 || bm.bmWidth > kMaxIconDim || bm.bmHeight > kMaxIconDim) {
            return nullptr;
        }

        const int w = bm.bmWidth;
        const int h = bm.bmHeight;
        const size_t pixelCount = static_cast<size_t>(w) * static_cast<size_t>(h);

        BITMAPINFO colorBi = makeTopDown32Bmi(w, h);
        std::vector<uint32_t> colorPixels(pixelCount, 0u);
        if (GetDIBits(dc, hbmColor, 0, static_cast<UINT>(h), colorPixels.data(), &colorBi, DIB_RGB_COLORS) == 0) {
            return nullptr;
        }

        bool hasAlpha = false;
        if (bm.bmBitsPixel == 32) {
            for (uint32_t px : colorPixels) {
                if ((px & 0xFF000000u) != 0u) {
                    hasAlpha = true;
                    break;
                }
            }
        }

        std::vector<uint32_t> maskPixels;
        bool hasMask = false;
        if (!hasAlpha && hbmMask) {
            BITMAP maskBm{};
            if (GetObjectW(hbmMask, sizeof(maskBm), &maskBm) != 0 &&
                maskBm.bmWidth == w && maskBm.bmHeight >= h && maskBm.bmHeight <= kMaxIconDim * 2) {
                BITMAPINFO maskBi = makeTopDown32Bmi(maskBm.bmWidth, maskBm.bmHeight);
                maskPixels.assign(static_cast<size_t>(maskBm.bmWidth) * static_cast<size_t>(maskBm.bmHeight), 0u);
                if (GetDIBits(dc, hbmMask, 0, static_cast<UINT>(maskBm.bmHeight), maskPixels.data(), &maskBi, DIB_RGB_COLORS) != 0) {
                    hasMask = true;
                }
            }
        }

        auto bmp = std::make_unique<Gdiplus::Bitmap>(w, h, PixelFormat32bppPARGB);
        if (!bmp || bmp->GetLastStatus() != Gdiplus::Ok) return nullptr;

        Gdiplus::Rect lockRect(0, 0, w, h);
        Gdiplus::BitmapData bd{};
        if (bmp->LockBits(&lockRect, Gdiplus::ImageLockModeWrite, PixelFormat32bppPARGB, &bd) != Gdiplus::Ok) {
            return nullptr;
        }
        if (!bd.Scan0) {
            bmp->UnlockBits(&bd);
            return nullptr;
        }

        auto* dstBase = static_cast<uint8_t*>(bd.Scan0);
        if (hasAlpha) {
            for (int y = 0; y < h; ++y) {
                auto* dstRow = reinterpret_cast<uint32_t*>(
                    dstBase + static_cast<ptrdiff_t>(y) * static_cast<ptrdiff_t>(bd.Stride));
                const uint32_t* srcRow = colorPixels.data() + static_cast<size_t>(y) * static_cast<size_t>(w);
                for (int x = 0; x < w; ++x) {
                    const uint32_t c = srcRow[x];
                    const uint32_t a = (c >> 24) & 0xFFu;
                    if (a == 0u) {
                        dstRow[x] = 0u;
                    } else if (a == 255u) {
                        dstRow[x] = c;
                    } else {
                        const uint32_t r = ((c >> 16) & 0xFFu);
                        const uint32_t g = ((c >> 8) & 0xFFu);
                        const uint32_t b = (c & 0xFFu);
                        const uint32_t pr = (r * a + 127u) / 255u;
                        const uint32_t pg = (g * a + 127u) / 255u;
                        const uint32_t pb = (b * a + 127u) / 255u;
                        dstRow[x] = (a << 24) | (pr << 16) | (pg << 8) | pb;
                    }
                }
            }
        } else {
            for (int y = 0; y < h; ++y) {
                auto* dstRow = reinterpret_cast<uint32_t*>(
                    dstBase + static_cast<ptrdiff_t>(y) * static_cast<ptrdiff_t>(bd.Stride));
                const uint32_t* srcRow = colorPixels.data() + static_cast<size_t>(y) * static_cast<size_t>(w);
                const uint32_t* maskRow = hasMask ? (maskPixels.data() + static_cast<size_t>(y) * static_cast<size_t>(w)) : nullptr;
                for (int x = 0; x < w; ++x) {
                    if (maskRow && (maskRow[x] & 0x00FFFFFFu) != 0u) {
                        dstRow[x] = 0u;
                    } else {
                        const uint32_t c = srcRow[x];
                        const uint32_t r = (c >> 16) & 0xFFu;
                        const uint32_t g = (c >> 8) & 0xFFu;
                        const uint32_t b = c & 0xFFu;
                        dstRow[x] = 0xFF000000u | (r << 16) | (g << 8) | b;
                    }
                }
            }
        }

        bmp->UnlockBits(&bd);
        return bmp;
    }

    static std::unique_ptr<Gdiplus::Bitmap> convertMonochromeIcon(HDC dc, HBITMAP hbmMask) {
        BITMAP maskBm{};
        if (GetObjectW(hbmMask, sizeof(maskBm), &maskBm) == 0) return nullptr;
        if (maskBm.bmWidth <= 0 || maskBm.bmHeight < 2 || (maskBm.bmHeight % 2) != 0) return nullptr;

        const int w = maskBm.bmWidth;
        const int totalH = maskBm.bmHeight;
        const int h = totalH / 2;
        if (w > kMaxIconDim || h > kMaxIconDim) return nullptr;

        BITMAPINFO maskBi = makeTopDown32Bmi(w, totalH);
        std::vector<uint32_t> maskPixels(static_cast<size_t>(w) * static_cast<size_t>(totalH), 0u);
        if (GetDIBits(dc, hbmMask, 0, static_cast<UINT>(totalH), maskPixels.data(), &maskBi, DIB_RGB_COLORS) == 0) {
            return nullptr;
        }

        auto bmp = std::make_unique<Gdiplus::Bitmap>(w, h, PixelFormat32bppPARGB);
        if (!bmp || bmp->GetLastStatus() != Gdiplus::Ok) return nullptr;

        Gdiplus::Rect lockRect(0, 0, w, h);
        Gdiplus::BitmapData bd{};
        if (bmp->LockBits(&lockRect, Gdiplus::ImageLockModeWrite, PixelFormat32bppPARGB, &bd) != Gdiplus::Ok) {
            return nullptr;
        }
        if (!bd.Scan0) {
            bmp->UnlockBits(&bd);
            return nullptr;
        }

        auto* dstBase = static_cast<uint8_t*>(bd.Scan0);
        for (int y = 0; y < h; ++y) {
            auto* dstRow = reinterpret_cast<uint32_t*>(
                dstBase + static_cast<ptrdiff_t>(y) * static_cast<ptrdiff_t>(bd.Stride));
            const uint32_t* andRow = maskPixels.data() + static_cast<size_t>(y) * static_cast<size_t>(w);
            const uint32_t* xorRow = maskPixels.data() + static_cast<size_t>(y + h) * static_cast<size_t>(w);
            for (int x = 0; x < w; ++x) {
                const bool andBit = (andRow[x] & 0x00FFFFFFu) != 0u;
                const bool xorBit = (xorRow[x] & 0x00FFFFFFu) != 0u;
                if (!andBit) {
                    dstRow[x] = xorBit ? 0xFFFFFFFFu : 0xFF000000u;
                } else {
                    dstRow[x] = xorBit ? 0xFFFFFFFFu : 0x00000000u;
                }
            }
        }

        bmp->UnlockBits(&bd);
        return bmp;
    }

    HIMAGELIST lastList_{};
    std::unordered_map<int, std::unique_ptr<Gdiplus::Bitmap>> cache_;
};

} // namespace fs_ui
