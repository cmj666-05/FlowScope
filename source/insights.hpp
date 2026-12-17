#pragma once
#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <map>
#include <string>

namespace insights {
struct Rule {
    std::wstring alias, group;
    bool pinned{};
    unsigned dailyMiB{};
    friend bool operator==(const Rule&, const Rule&) = default;
};
struct Options {
    int defaultSort{4}, speedUnit{}, windowMinutes{1}, resetDay{1}, cycleDays{}, anchor{}, adjustmentCycle{}, alertCycle{}, alerted{};
    int64_t correction{};
    uint64_t limit{};
    unsigned burstMiB{};
    bool quotaNotify{true}, matched{true}, traySpeed{}, taskbar{}, floating{}, compact{}, autoGroup{true}, hideFullscreen{true};
    bool monitorCpu{}, monitorGpu{};
    unsigned hidden{};
    std::array<int,5> widths{38,20,14,14,14};
    std::map<std::wstring,Rule> rules;
};
struct Cycle { int first{}, next{}, daysLeft{}; };
inline std::chrono::year_month_day date(int d) {
    using namespace std::chrono;
    return year{d/10000}/month{unsigned(d/100%100)}/day{unsigned(d%100)};
}
inline int dayNumber(std::chrono::sys_days value) {
    const std::chrono::year_month_day d{value};
    return int(d.year())*10000 + int(unsigned(d.month()))*100 + int(unsigned(d.day()));
}
inline Cycle billingCycle(int today, const Options& options) {
    using namespace std::chrono;
    const auto local = date(today);
    const sys_days now{local};
    sys_days start, end;
    if (options.cycleDays>0 && date(options.anchor).ok() && options.anchor>=19700101) {
        const auto interval = days{options.cycleDays};
        const auto offset = (now-sys_days{date(options.anchor)}) % interval;
        start = now - (offset<days{0} ? offset+interval : offset);
        end = start+interval;
    } else {
        auto monthKey = local.year()/local.month();
        auto reset = [&](year_month ym) {
            const auto d = std::min(day{unsigned(std::clamp(options.resetDay,1,31))},(ym/last).day());
            return sys_days{ym/d};
        };
        if (reset(monthKey)>now) monthKey -= months{1};
        start = reset(monthKey); end = reset(monthKey+months{1});
    }
    return {dayNumber(start), dayNumber(end), int((end-now).count())};
}
struct Plan {
    Cycle cycle;
    uint64_t raw{}, used{}, left{}, allowance{}, average{};
    int threshold{};
};
inline Plan plan(int today, const Options& opts, uint64_t raw, uint64_t recent, int samples) {
    Plan p{}; p.cycle=billingCycle(today,opts); p.raw=raw;
    const int64_t offset = p.cycle.first==opts.adjustmentCycle ? opts.correction : 0;
    p.used = offset<0 ? raw-std::min(raw,uint64_t(-(offset+1))+1) : raw+uint64_t(offset);
    p.left=opts.limit-std::min(p.used,opts.limit);
    p.allowance=p.left/std::max(1,p.cycle.daysLeft);
    p.average=samples ? recent/samples : 0;
    if (opts.limit) for (int mark : {80,90,100})
        if (double(p.used)*100>=double(opts.limit)*mark) p.threshold=mark;
    return p;
}
} // namespace insights
