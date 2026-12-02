#pragma once
#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cwctype>
#include <functional>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>
#include "history.hpp"

namespace fs_chart {

// Pure Gregorian civil date <-> days since 1970-01-01 (Howard Hinnant's exact algorithm, no Win32 dependency)
inline int64_t daysFromCivil(int y, unsigned m, unsigned d) noexcept {
    y -= (m <= 2) ? 1 : 0;
    const int64_t era = (y >= 0 ? y : y - 399) / 400;
    const unsigned yoe = static_cast<unsigned>(y - era * 400);
    const unsigned doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
    const unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return era * 146097 + static_cast<int64_t>(doe) - 719468;
}

inline void civilFromDays(int64_t z, int& y, unsigned& m, unsigned& d) noexcept {
    z += 719468;
    const int64_t era = (z >= 0 ? z : z - 146096) / 146097;
    const unsigned doe = static_cast<unsigned>(z - era * 146097);
    const unsigned yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    const int64_t y0 = static_cast<int64_t>(yoe) + era * 400;
    const unsigned doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    const unsigned mp = (5 * doy + 2) / 153;
    d = doy - (153 * mp + 2) / 5 + 1;
    m = mp + (mp < 10 ? 3 : -9);
    y = static_cast<int>(y0 + (m <= 2 ? 1 : 0));
}

inline bool splitDayKey(int key, int& year, unsigned& month, unsigned& day) noexcept {
    if (key < 16010101 || key > 99991231) return false;
    year = key / 10000;
    month = static_cast<unsigned>((key / 100) % 100);
    day = static_cast<unsigned>(key % 100);
    if (month < 1 || month > 12 || day < 1 || day > 31) return false;
    return true;
}

inline int64_t dayKeyToSerial(int key) noexcept {
    int y = 1970;
    unsigned m = 1, d = 1;
    if (!splitDayKey(key, y, m, d)) return 0;
    return daysFromCivil(y, m, d);
}

inline int serialToDayKey(int64_t serial) noexcept {
    int y = 1970;
    unsigned m = 1, d = 1;
    civilFromDays(serial, y, m, d);
    return y * 10000 + static_cast<int>(m) * 100 + static_cast<int>(d);
}

inline int64_t daysSpanInclusive(int firstDay, int lastDay) noexcept {
    if (firstDay > lastDay) return 0;
    return dayKeyToSerial(lastDay) - dayKeyToSerial(firstDay) + 1;
}

inline std::wstring formatDayFull(int key) {
    int y = 0;
    unsigned m = 0, d = 0;
    if (!splitDayKey(key, y, m, d)) return std::to_wstring(key);
    wchar_t buf[24];
    std::swprintf(buf, sizeof(buf) / sizeof(buf[0]), L"%04d-%02u-%02u", y, m, d);
    return buf;
}

inline std::wstring formatDayShort(int key, bool includeYear = false) {
    int y = 0;
    unsigned m = 0, d = 0;
    if (!splitDayKey(key, y, m, d)) return std::to_wstring(key);
    wchar_t buf[24];
    if (includeYear) {
        std::swprintf(buf, sizeof(buf) / sizeof(buf[0]), L"%02d-%02u-%02u", y % 100, m, d);
    } else {
        std::swprintf(buf, sizeof(buf) / sizeof(buf[0]), L"%02u-%02u", m, d);
    }
    return buf;
}

inline std::wstring formatHourClock(int hour) {
    wchar_t buf[16];
    std::swprintf(buf, sizeof(buf) / sizeof(buf[0]), L"%02d:00", std::clamp(hour, 0, 23));
    return buf;
}

inline std::wstring formatHourSlotFull(int dayKey, int startHour, int endHour) {
    wchar_t buf[48];
    std::swprintf(buf, sizeof(buf) / sizeof(buf[0]), L"%ls %02d:00 - %02d:59",
                  formatDayFull(dayKey).c_str(),
                  std::clamp(startHour, 0, 23),
                  std::clamp(endHour, 0, 23));
    return buf;
}

inline std::wstring lowerForSort(std::wstring s) {
    for (auto& c : s) c = static_cast<wchar_t>(std::towlower(c));
    return s;
}

enum class AggregationKind {
    None,
    SingleDayComparison,
    SingleDayHourlyFallback,
    Daily,
    Weekly,
    Monthly,
    Hourly1h,
    Hourly6h,
    Hourly12h
};

struct ChartAppItem {
    std::wstring rawApp;
    std::wstring name;
    Bytes total;
    uint32_t colorIndex{};
};

struct ChartBucketItem {
    int startDay{};
    int endDay{};
    int startHour{-1};
    int endHour{-1};
    std::wstring label;
    std::wstring fullLabel;
    std::vector<Bytes> perApp;

    uint64_t total() const noexcept {
        uint64_t sum = 0;
        for (const auto& b : perApp) sum += b.total();
        return sum;
    }
};

struct ChartModel {
    std::vector<ChartAppItem> apps;
    std::vector<ChartBucketItem> buckets;
    size_t totalAppCount{};
    bool singleDayFallbackHourly{};
    bool singleDayComparison{};
    AggregationKind aggregation{AggregationKind::None};
    std::wstring aggregationCaption;
};

inline bool chartQueryNeedsHourly(int firstDay, int lastDay, int historyView, int historyGranularity) noexcept {
    const bool singleDay = (firstDay == lastDay);
    const bool fallbackHourly = (historyView == 1 && historyGranularity == 0 && singleDay);
    return (historyGranularity == 1) || fallbackHourly;
}

// Builds Top-N history chart model with automatic multi-year / multi-day aggregation and zero silent truncation.
// historyView: 1 = Line chart, 2 = Stacked / Comparison bar chart
// historyGranularity: 0 = Daily, 1 = Hourly
inline ChartModel buildHistoryChartModel(
    int firstDay,
    int lastDay,
    int historyView,
    int historyGranularity,
    const std::vector<SlotUsage>& series,
    const std::function<bool(const std::wstring&)>& matchesFilter,
    const std::function<std::wstring(const std::wstring&)>& formatName,
    size_t topLimit = 10) {
    ChartModel model;
    if (firstDay > lastDay || topLimit == 0) return model;

    const bool singleDay = (firstDay == lastDay);
    model.singleDayComparison = (historyView == 2 && historyGranularity == 0 && singleDay);
    model.singleDayFallbackHourly = (historyView == 1 && historyGranularity == 0 && singleDay);
    const bool queryHourly = (historyGranularity == 1) || model.singleDayFallbackHourly;

    // 1. Aggregate total bytes per matching app and rank Top-N
    std::unordered_map<std::wstring, Bytes> appTotals;
    for (const auto& s : series) {
        if (matchesFilter && !matchesFilter(s.app)) continue;
        appTotals[s.app] += s.bytes;
    }

    std::vector<std::pair<std::wstring, Bytes>> ranked(appTotals.begin(), appTotals.end());
    std::sort(ranked.begin(), ranked.end(), [&](const auto& a, const auto& b) {
        if (a.second.total() != b.second.total()) return a.second.total() > b.second.total();
        const auto na = formatName ? formatName(a.first) : a.first;
        const auto nb = formatName ? formatName(b.first) : b.first;
        return lowerForSort(na) < lowerForSort(nb);
    });

    model.totalAppCount = ranked.size();
    const size_t limit = std::min(topLimit, ranked.size());
    std::unordered_map<std::wstring, size_t> appIndex;
    appIndex.reserve(limit * 2 + 1);
    model.apps.reserve(limit);
    for (size_t i = 0; i < limit; ++i) {
        ChartAppItem item{};
        item.rawApp = ranked[i].first;
        item.name = formatName ? formatName(ranked[i].first) : ranked[i].first;
        item.total = ranked[i].second;
        item.colorIndex = static_cast<uint32_t>(i % 10);
        model.apps.push_back(std::move(item));
        appIndex.emplace(ranked[i].first, i);
    }

    if (model.apps.empty()) return model;

    // 2. Single-day bar comparison uses apps directly
    if (model.singleDayComparison) {
        model.aggregation = AggregationKind::SingleDayComparison;
        return model;
    }

    const int64_t serialFirst = dayKeyToSerial(firstDay);
    const int64_t serialLast = dayKeyToSerial(lastDay);
    const int64_t spanDays = serialLast - serialFirst + 1;
    if (spanDays <= 0) return model;

    const bool crossYear = (firstDay / 10000) != (lastDay / 10000);

    // 3. Single-day hourly (either user selected hourly or line-chart daily fallback)
    if (singleDay) {
        model.aggregation = model.singleDayFallbackHourly
            ? AggregationKind::SingleDayHourlyFallback
            : AggregationKind::Hourly1h;
        if (model.singleDayFallbackHourly) {
            model.aggregationCaption = L"单日按小时趋势";
        }
        model.buckets.reserve(24);
        for (int hr = 0; hr < 24; ++hr) {
            ChartBucketItem b{};
            b.startDay = firstDay;
            b.endDay = firstDay;
            b.startHour = hr;
            b.endHour = hr;
            b.label = formatHourClock(hr);
            b.fullLabel = formatHourSlotFull(firstDay, hr, hr);
            b.perApp.assign(limit, Bytes{});
            model.buckets.push_back(std::move(b));
        }
        for (const auto& s : series) {
            auto it = appIndex.find(s.app);
            if (it != appIndex.end() && s.hour >= 0 && s.hour < 24) {
                model.buckets[static_cast<size_t>(s.hour)].perApp[it->second] += s.bytes;
            }
        }
        return model;
    }

    auto buildDailyBuckets = [&](bool markAggregated) {
        model.aggregation = AggregationKind::Daily;
        if (markAggregated) model.aggregationCaption = L"按天聚合";
        model.buckets.reserve(static_cast<size_t>(spanDays));
        for (int64_t off = 0; off < spanDays; ++off) {
            const int dk = serialToDayKey(serialFirst + off);
            ChartBucketItem b{};
            b.startDay = dk;
            b.endDay = dk;
            b.label = formatDayShort(dk, crossYear);
            b.fullLabel = formatDayFull(dk);
            b.perApp.assign(limit, Bytes{});
            model.buckets.push_back(std::move(b));
        }
        for (const auto& s : series) {
            auto itA = appIndex.find(s.app);
            if (itA == appIndex.end()) continue;
            const int64_t off = dayKeyToSerial(s.day) - serialFirst;
            if (off >= 0 && off < spanDays) {
                model.buckets[static_cast<size_t>(off)].perApp[itA->second] += s.bytes;
            }
        }
    };

    auto buildWeeklyBuckets = [&]() {
        model.aggregation = AggregationKind::Weekly;
        model.aggregationCaption = L"按周聚合";
        const int64_t numWeeks = (spanDays + 6) / 7;
        model.buckets.reserve(static_cast<size_t>(numWeeks));
        for (int64_t wIdx = 0; wIdx < numWeeks; ++wIdx) {
            const int64_t s0 = serialFirst + wIdx * 7;
            const int64_t s1 = std::min(serialLast, s0 + 6);
            const int d0 = serialToDayKey(s0);
            const int d1 = serialToDayKey(s1);
            ChartBucketItem b{};
            b.startDay = d0;
            b.endDay = d1;
            b.label = formatDayShort(d0, crossYear);
            b.fullLabel = (d0 == d1) ? formatDayFull(d0) : (formatDayFull(d0) + L" ~ " + formatDayFull(d1));
            b.perApp.assign(limit, Bytes{});
            model.buckets.push_back(std::move(b));
        }
        for (const auto& s : series) {
            auto itA = appIndex.find(s.app);
            if (itA == appIndex.end()) continue;
            const int64_t off = dayKeyToSerial(s.day) - serialFirst;
            if (off >= 0 && off < spanDays) {
                const size_t wIdx = static_cast<size_t>(off / 7);
                if (wIdx < model.buckets.size()) {
                    model.buckets[wIdx].perApp[itA->second] += s.bytes;
                }
            }
        }
    };

    auto buildMonthlyBuckets = [&]() {
        model.aggregation = AggregationKind::Monthly;
        model.aggregationCaption = L"按月聚合";
        int y0 = 0, y1 = 0;
        unsigned m0 = 1, d0 = 1, m1 = 1, d1 = 1;
        splitDayKey(firstDay, y0, m0, d0);
        splitDayKey(lastDay, y1, m1, d1);
        std::unordered_map<int, size_t> ymToIndex;
        int curY = y0;
        unsigned curM = m0;
        while (curY < y1 || (curY == y1 && curM <= m1)) {
            const int ym = curY * 100 + static_cast<int>(curM);
            const int bStart = (curY == y0 && curM == m0) ? firstDay : (curY * 10000 + static_cast<int>(curM) * 100 + 1);
            int nextY = curY;
            unsigned nextM = curM + 1;
            if (nextM > 12) { nextM = 1; ++nextY; }
            const int monthLastDay = serialToDayKey(daysFromCivil(nextY, nextM, 1) - 1);
            const int bEnd = (curY == y1 && curM == m1) ? lastDay : monthLastDay;
            wchar_t lbl[16];
            std::swprintf(lbl, sizeof(lbl) / sizeof(lbl[0]), L"%04d-%02u", curY, curM);
            ymToIndex.emplace(ym, model.buckets.size());
            ChartBucketItem b{};
            b.startDay = bStart;
            b.endDay = bEnd;
            b.label = lbl;
            b.fullLabel = std::wstring(lbl) + L" (" + formatDayFull(bStart) + L" ~ " + formatDayFull(bEnd) + L")";
            b.perApp.assign(limit, Bytes{});
            model.buckets.push_back(std::move(b));
            curY = nextY;
            curM = nextM;
        }
        for (const auto& s : series) {
            auto itA = appIndex.find(s.app);
            if (itA == appIndex.end()) continue;
            const int ym = s.day / 100;
            auto itB = ymToIndex.find(ym);
            if (itB != ymToIndex.end()) {
                model.buckets[itB->second].perApp[itA->second] += s.bytes;
            }
        }
    };

    // 4. Multi-day daily granularity
    if (!queryHourly) {
        if (spanDays <= 180) {
            buildDailyBuckets(false);
        } else if (spanDays <= 1800) {
            buildWeeklyBuckets();
        } else {
            buildMonthlyBuckets();
        }
        return model;
    }

    // 5. Multi-day hourly granularity: contiguous linear time scale with automatic coarse bucketing
    if (spanDays <= 7) {
        // <= 7 days: contiguous 1-hour buckets (up to 168 buckets)
        model.aggregation = AggregationKind::Hourly1h;
        model.buckets.reserve(static_cast<size_t>(spanDays * 24));
        for (int64_t off = 0; off < spanDays; ++off) {
            const int dk = serialToDayKey(serialFirst + off);
            const auto shortD = formatDayShort(dk, crossYear);
            for (int hr = 0; hr < 24; ++hr) {
                ChartBucketItem b{};
                b.startDay = dk;
                b.endDay = dk;
                b.startHour = hr;
                b.endHour = hr;
                b.label = shortD + L" " + formatHourClock(hr);
                b.fullLabel = formatHourSlotFull(dk, hr, hr);
                b.perApp.assign(limit, Bytes{});
                model.buckets.push_back(std::move(b));
            }
        }
        for (const auto& s : series) {
            auto itA = appIndex.find(s.app);
            if (itA == appIndex.end() || s.hour < 0 || s.hour >= 24) continue;
            const int64_t off = dayKeyToSerial(s.day) - serialFirst;
            if (off >= 0 && off < spanDays) {
                const size_t idx = static_cast<size_t>(off * 24 + s.hour);
                if (idx < model.buckets.size()) model.buckets[idx].perApp[itA->second] += s.bytes;
            }
        }
    } else if (spanDays <= 31) {
        // 8..31 days: contiguous 6-hour slots (4 slots/day, up to 124 buckets)
        model.aggregation = AggregationKind::Hourly6h;
        model.aggregationCaption = L"6 小时聚合";
        model.buckets.reserve(static_cast<size_t>(spanDays * 4));
        for (int64_t off = 0; off < spanDays; ++off) {
            const int dk = serialToDayKey(serialFirst + off);
            const auto shortD = formatDayShort(dk, crossYear);
            for (int slot = 0; slot < 4; ++slot) {
                const int h0 = slot * 6;
                const int h1 = h0 + 5;
                ChartBucketItem b{};
                b.startDay = dk;
                b.endDay = dk;
                b.startHour = h0;
                b.endHour = h1;
                b.label = shortD + L" " + formatHourClock(h0);
                b.fullLabel = formatHourSlotFull(dk, h0, h1);
                b.perApp.assign(limit, Bytes{});
                model.buckets.push_back(std::move(b));
            }
        }
        for (const auto& s : series) {
            auto itA = appIndex.find(s.app);
            if (itA == appIndex.end() || s.hour < 0 || s.hour >= 24) continue;
            const int64_t off = dayKeyToSerial(s.day) - serialFirst;
            if (off >= 0 && off < spanDays) {
                const size_t idx = static_cast<size_t>(off * 4 + (s.hour / 6));
                if (idx < model.buckets.size()) model.buckets[idx].perApp[itA->second] += s.bytes;
            }
        }
    } else if (spanDays <= 90) {
        // 32..90 days: contiguous 12-hour slots (2 slots/day, up to 180 buckets)
        model.aggregation = AggregationKind::Hourly12h;
        model.aggregationCaption = L"12 小时聚合";
        model.buckets.reserve(static_cast<size_t>(spanDays * 2));
        for (int64_t off = 0; off < spanDays; ++off) {
            const int dk = serialToDayKey(serialFirst + off);
            const auto shortD = formatDayShort(dk, crossYear);
            for (int slot = 0; slot < 2; ++slot) {
                const int h0 = slot * 12;
                const int h1 = h0 + 11;
                ChartBucketItem b{};
                b.startDay = dk;
                b.endDay = dk;
                b.startHour = h0;
                b.endHour = h1;
                b.label = shortD + L" " + formatHourClock(h0);
                b.fullLabel = formatHourSlotFull(dk, h0, h1);
                b.perApp.assign(limit, Bytes{});
                model.buckets.push_back(std::move(b));
            }
        }
        for (const auto& s : series) {
            auto itA = appIndex.find(s.app);
            if (itA == appIndex.end() || s.hour < 0 || s.hour >= 24) continue;
            const int64_t off = dayKeyToSerial(s.day) - serialFirst;
            if (off >= 0 && off < spanDays) {
                const size_t idx = static_cast<size_t>(off * 2 + (s.hour / 12));
                if (idx < model.buckets.size()) model.buckets[idx].perApp[itA->second] += s.bytes;
            }
        }
    } else if (spanDays <= 180) {
        buildDailyBuckets(true);
    } else if (spanDays <= 1800) {
        buildWeeklyBuckets();
    } else {
        buildMonthlyBuckets();
    }

    return model;
}

} // namespace fs_chart
