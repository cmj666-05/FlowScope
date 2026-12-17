#pragma once
#include "core.hpp"
#include <map>

struct Bucket {
    int day{}, hour{}, mode{};
    auto operator<=>(const Bucket&) const = default;
};
using Batches = std::map<Bucket, Tally>;
struct MinuteBucket {
    int day{}, minute{}, mode{};
    auto operator<=>(const MinuteBucket&) const = default;
};
using MinuteBatches = std::map<MinuteBucket, Tally>;
using ProxyByDay = std::map<int, Bytes>;
struct Peak {
    int second{};
    std::wstring path;
    uint64_t upload{}, download{}, top{};
    uint64_t rate() const { return upload+download; }
};
struct ExtraBatch {
    std::map<std::pair<int,Basis>, Bytes> sources;
    std::map<MinuteBucket,Peak> peaks;
    void record(MinuteBucket key, const Peak& peak) {
        if (peak.rate() && peaks[key].rate()<peak.rate()) peaks[key]=peak;
    }
    void merge(const ExtraBatch& other) {
        for (auto& [k,b]:other.sources) sources[k]+=b;
        for (auto& [k,v]:other.peaks) record(k,v);
    }
};
struct ProxyUsage { Bytes bytes; bool partial{}; };
struct DownloadMinute {
    int day{}, minute{}, mode{};
    AppMap<uint64_t> downloads;
};

// A minute is usable only when live polls bracket both ends without a gap.
class MinuteCoverage {
    DownloadMinute open;
    uint64_t lastWall{}, lastTick{};
    bool complete{};
public:
    std::optional<DownloadMinute> observe(int day, int minute, int mode, uint64_t wallMs,
            uint64_t tickMs, bool live, const Tally& bytes, bool coverageComplete = true) {
        // Delayed ETW buckets still update hourly/minute totals. They cannot
        // move a comparison window backwards after it has already closed.
        if (lastWall && wallMs < lastWall && lastWall - wallMs <= 60000 && tickMs >= lastTick)
            return {};
        const bool continuous = lastWall && wallMs >= lastWall && wallMs - lastWall <= 5000 &&
            tickMs >= lastTick && tickMs - lastTick <= 5000 && live && coverageComplete;
        const bool rollover = open.day != day || open.minute != minute;
        std::optional<DownloadMinute> result;
        if (rollover) {
            const bool adjacent = (open.minute + 1) % 1440 == minute &&
                wallMs / 60000 == lastWall / 60000 + 1;
            if (complete && continuous && adjacent) result.emplace(std::move(open));
            open = {day, minute, mode, {}};
            complete = continuous && adjacent;
        } else if (!continuous) {
            complete = false;
        }
        if (complete) for (const auto& [path, amount] : bytes) {
            if (amount.down) open.downloads[path.empty() ? unknown : path] += amount.down;
        }
        lastWall = live ? wallMs : 0;
        lastTick = tickMs;
        return result;
    }
};

struct DownloadChange { std::wstring app; int64_t today{}, yesterday{}; };
struct DayComparison { bool ready{}; int until{}; int64_t delta{}; std::vector<DownloadChange> apps; int matched{}; uint64_t yesterdayTotal{}, todayTotal{}; };
struct Usage {
    int period{};
    std::wstring app;
    Bytes bytes;
};
struct SlotUsage {
    int day{};
    int hour{-1};
    std::wstring app;
    Bytes bytes;
};
struct History {
    struct State;
    State* db{};
    enum class Access { ReadWrite, ReadOnly };
    explicit History(const std::wstring& path, Access access = Access::ReadWrite);
    ~History();
    History(const History&) = delete;
    History& operator=(const History&) = delete;
    bool ready() const;
    std::wstring lastError() const;
    bool write(const Batches& values, const std::vector<DownloadMinute>& minutes = {}, const ProxyByDay& proxy = {}, const MinuteBatches& recent = {}, const ExtraBatch& extra = {});
    std::map<int,ProxyUsage> proxyDays(int first, int last);
    std::map<Basis,Bytes> sources(int first,int last);
    std::vector<std::pair<int,Peak>> peaks(int mode,int first,int last,const std::wstring& path={});
    std::vector<SlotUsage> minuteSeries(int mode,int day,const std::wstring& path={});
    ProxyUsage dailyProxy(int day);
    bool pruneMinutes(int firstDay, int recentFrom=0, int peaksFrom=0);
    DayComparison compareDownloads(int mode, int today, int yesterday, int until, bool matchedOnly=false);
    bool prune(int before);
    std::vector<Usage> totals(int mode, int first, int last, int hour = -1);
    std::vector<Usage> sinceMinute(int mode, int first, int firstMinute, int last);
    std::vector<Usage> periods(int mode, int first, int last, bool hourly);
    std::vector<SlotUsage> hourlyPeriods(int mode, int first, int last);
    std::vector<SlotUsage> appSeries(int mode, int first, int last, bool hourly, const std::wstring& exactPath = {}, bool* success = nullptr);
    void shrinkMemory();
    bool checkpointAndMaintain();
};
