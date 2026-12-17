#pragma once
#include "ui_chart_model.hpp"
#include <set>

namespace fs_history {
inline constexpr int appUsageDetail = 4;
inline constexpr int resourceDetail = 5;
using Names = std::unordered_map<std::wstring, std::wstring>;
struct Scope {
    int mode{}, first{}, last{};
    bool hourly{};
    std::wstring exactPath;
    bool operator==(const Scope&) const = default;
};
struct Request {
    Scope scope;
    std::wstring search;
    int view{}, granularity{}, drillDay{}, drillHour{-1}, sortColumn{3};
    bool descending{}, compare{}, matchedOnly{};
    int yesterday{}, until{}, detail{};
    unsigned resourceMask{};
    uint64_t revision{};
    bool operator==(const Request&) const = default;
};
struct Period { int day{}, hour{}; Bytes bytes; };
struct Page {
    std::vector<Period> periods;
    std::vector<Usage> apps;
    Names names;
    Bytes total;
    fs_chart::ChartModel chart;
    DayComparison comparison;
    std::vector<std::pair<int,Peak>> peaks;
    std::vector<SlotUsage> minutes;
    ResourceMinutes resources;
    bool needsApp{};
    bool available{};
};

// Owned by the reader thread. Filtering, drilling, sorting and chart changes
// use a single per-app series until the range or its database revision changes.
class PageCache {
    std::optional<Scope> scope;
    uint64_t revision{};
    std::vector<SlotUsage> series;
    Names labels, foldedNames, foldedPaths;
public:
    Page project(History& db, const Request& r, Names (*makeNames)(const std::vector<std::wstring>&)) {
        Page page;
        if (!scope || *scope != r.scope || revision != r.revision) {
            bool readOk = false;
            auto rows = db.appSeries(r.scope.mode, r.scope.first, r.scope.last, r.scope.hourly, r.scope.exactPath, &readOk);
            if (!readOk) { scope.reset(); return page; }
            std::set<std::wstring, AppPathLess> spellings;
            for (auto& row : rows) row.app = *spellings.insert(row.app).first;
            labels = makeNames({spellings.begin(), spellings.end()});
            foldedNames.clear(); foldedPaths.clear();
            for (const auto& [path, label] : labels) {
                foldedNames.emplace(path, fs_chart::lowerForSort(label));
                foldedPaths.emplace(path, fs_chart::lowerForSort(path));
            }
            series = std::move(rows);
            scope = r.scope;
            revision = r.revision;
        }
        for (const auto& [path, label] : labels) {
            if (r.search.empty() || !r.scope.exactPath.empty() || foldedNames.at(path).find(r.search) != std::wstring::npos ||
                foldedPaths.at(path).find(r.search) != std::wstring::npos) page.names.emplace(path, label);
        }
        std::map<std::pair<int,int>, Bytes> periods;
        Tally apps;
        for (const auto& row : series) {
            if (!page.names.contains(row.app)) continue;
            periods[{row.day, r.granularity ? row.hour : -1}] += row.bytes;
            if (r.drillDay && (row.day != r.drillDay || (r.drillHour >= 0 && row.hour != r.drillHour))) continue;
            apps[row.app] += row.bytes;
            page.total += row.bytes;
        }
        for (const auto& [key, value] : periods) page.periods.push_back({key.first, key.second, value});
        for (const auto& [path, value] : apps) page.apps.push_back({0, path, value});
        auto amount = [&](const Bytes& b) { return r.sortColumn == 1 ? b.up : r.sortColumn == 2 ? b.down : b.total(); };
        std::sort(page.apps.begin(), page.apps.end(), [&](const Usage& a, const Usage& b) {
            const auto& an = foldedNames.at(a.app);
            const auto& bn = foldedNames.at(b.app);
            if (r.sortColumn == 0 && an != bn) return r.descending ? an > bn : an < bn;
            if (r.sortColumn != 0 && amount(a.bytes) != amount(b.bytes))
                return r.descending ? amount(a.bytes) > amount(b.bytes) : amount(a.bytes) < amount(b.bytes);
            return an != bn ? an < bn : a.app < b.app;
        });
        if (r.view) {
            page.chart = fs_chart::buildHistoryChartModel(r.scope.first, r.scope.last, r.view, r.granularity, series,
                [&](const std::wstring& path) { return page.names.contains(path); },
                [&](const std::wstring& path) { return labels.at(path); }, 10);
        }
        if (r.compare) page.comparison = db.compareDownloads(r.scope.mode, r.scope.last, r.yesterday, r.until, r.matchedOnly);
        // Read details on the same worker, using the same scope and revision as the KPI strip.
        if (r.detail == resourceDetail && r.resourceMask)
            page.resources=db.resourceMinutes(r.drillDay?r.drillDay:r.scope.first,
                r.drillDay?r.drillDay:r.scope.last,r.resourceMask);
        if (r.detail == appUsageDetail && !r.scope.exactPath.empty() &&
            (r.drillDay || r.scope.first == r.scope.last)) {
            const int day = r.drillDay ? r.drillDay : r.scope.first;
            page.minutes = db.minuteSeries(r.scope.mode, day, r.scope.exactPath);
        }
        if (r.detail==1 || r.detail==2) {
            const int day=r.drillDay ? r.drillDay : r.scope.last;
            std::wstring path=r.scope.exactPath;
            if (path.empty() && !r.search.empty()) {
                if (page.names.size()==1) path=page.names.begin()->first;
                else page.needsApp=true;
            }
            if (!page.needsApp && r.detail==1)
                page.peaks=db.peaks(r.scope.mode,r.drillDay?day:r.scope.first,day,path);
            if (!page.needsApp && r.detail==2)
                page.minutes=db.minuteSeries(r.scope.mode,day,path);
        }
        page.available = true;
        return page;
    }
};
} // namespace fs_history
