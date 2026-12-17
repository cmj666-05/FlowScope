#pragma once
struct SampleDetail {
    SYSTEMTIME local{};
    ULONGLONG tick{};
    double seconds{};
    bool live{};
    std::vector<std::pair<std::wstring, Bytes>> top;
};
struct Rates { double up{}, down{}; std::shared_ptr<const SampleDetail> detail; };

using RankedApps = std::vector<std::pair<std::wstring, Bytes>>;

inline RankedApps topAppsByUsage(const Tally& apps, size_t limit) {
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
struct Row { std::wstring path, name, nameLower; Bytes total, now; bool pinned{}; };
struct Frame { Tick tick; double seconds{1.0}; unsigned generation{}; SYSTEMTIME time{}; ULONGLONG polled{}, latency{}; };

// Totals keep their original path keys. A time window aggregates only active paths.
struct LiveTimeline {
    struct Bin {
        uint64_t key{}, tick{};
        SYSTEMTIME local{};
        Tally apps;
        double seconds{};
        bool live{true};
    };
    std::deque<Bin> raw, five, thirty;
    void add(const Frame& frame) {
        auto accumulate=[&](auto& list,unsigned span,size_t maximum) {
            auto key=frame.polled/span;
            if (list.empty() || list.back().key!=key) { list.emplace_back(); list.back().key=key; }
            auto& bin=list.back(); bin.tick=frame.polled; bin.local=frame.time;
            bin.live &= frame.tick.live; bin.seconds+=frame.seconds;
            for (const auto& [app,amount]:frame.tick.bytes) {
                if (bin.apps.size()<256 || bin.apps.contains(app)) bin.apps[app]+=amount;
                else bin.apps[unknown]+=amount;
            }
            while (list.size()>maximum || key-list.front().key>=maximum) list.pop_front();
        };
        accumulate(raw,1000,300); accumulate(five,5000,60); accumulate(thirty,30000,60);
    }
    std::vector<Rates> project(int minutes, const std::wstring& first,const std::wstring& second) const {
        const auto& list=minutes==30?thirty:minutes==5?five:raw;
        std::vector<Rates> out;
        if (list.empty()) return out;
        auto last=list.back().key;
        auto start=std::max(list.front().key,last>59?last-59:0);
        out.reserve(last-start+1);
        for (const auto& b:list) {
            if (b.key<start) continue;
            while (out.size()<b.key-start) out.push_back({0,0,std::make_shared<SampleDetail>()});
            auto amount=[&](const std::wstring& path){auto it=b.apps.find(path); return it==b.apps.end()?Bytes{}:it->second;};
            Bytes values{}; RankedApps top;
            if (first.empty()) {
                for (const auto& [path,v]:b.apps) values+=v;
                top=topAppsByUsage(b.apps,3);
            } else {
                values=amount(first); top.emplace_back(first,values);
                if (!second.empty()) {
                    auto other=amount(second); top.emplace_back(second,other);
                    values={other.total(),values.total()};
                }
            }
            const double duration=std::max(0.05,b.seconds);
            out.push_back({values.up/duration,values.down/duration,
                std::make_shared<SampleDetail>(SampleDetail{b.local,b.tick,duration,b.live,std::move(top)})});
        }
        return out;
    }
};
