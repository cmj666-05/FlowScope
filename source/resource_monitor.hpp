#pragma once
#include <windows.h>
#include <pdh.h>
#include <pdhmsg.h>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <functional>
#include <memory>
#include <mutex>
#include <string_view>
#include <thread>
#include <utility>
#include <unordered_map>
#include <vector>

namespace fs_metrics {
constexpr unsigned cpu=1, gpu=2;
constexpr int unavailable=-1;

// Load PDH only while the user has requested GPU readings. The English counter
// path works on localized Windows installations. Never substitute a zero for a
// missing driver, a failed collection or the initial baseline.
class GpuQuery {
    HMODULE dll{};
    PDH_HQUERY query{};
    PDH_HCOUNTER counter{};
    decltype(&PdhOpenQueryW) openQuery{};
    decltype(&PdhAddEnglishCounterW) addCounter{};
    decltype(&PdhCollectQueryData) collect{};
    decltype(&PdhGetFormattedCounterArrayW) readArray{};
    decltype(&PdhCloseQuery) closeQuery{};
    std::vector<PDH_FMT_COUNTERVALUE_ITEM_W> storage;
    ULONGLONG retry{};
    template<class T> bool resolve(T& fn,const char* name) {
        fn=reinterpret_cast<T>(reinterpret_cast<void*>(GetProcAddress(dll,name)));
        return fn!=nullptr;
    }
    void close() {
        if (query && closeQuery) closeQuery(query);
        counter=nullptr; query=nullptr;
        if (dll) FreeLibrary(dll);
        dll=nullptr;
    }
    bool initialize() {
        dll=LoadLibraryExW(L"pdh.dll",nullptr,LOAD_LIBRARY_SEARCH_SYSTEM32);
        return dll && resolve(openQuery,"PdhOpenQueryW") && resolve(addCounter,"PdhAddEnglishCounterW") &&
            resolve(collect,"PdhCollectQueryData") && resolve(readArray,"PdhGetFormattedCounterArrayW") &&
            resolve(closeQuery,"PdhCloseQuery") && openQuery(nullptr,0,&query)==ERROR_SUCCESS &&
            addCounter(query,L"\\GPU Engine(*)\\Utilization Percentage",0,&counter)==ERROR_SUCCESS &&
            collect(query)==ERROR_SUCCESS;
    }
    int fail() {
        close();
        retry=GetTickCount64()+30000;
        return unavailable;
    }
public:
    GpuQuery()=default;
    GpuQuery(const GpuQuery&)=delete;
    GpuQuery& operator=(const GpuQuery&)=delete;
    ~GpuQuery() { close(); }
    static int busiest(const PDH_FMT_COUNTERVALUE_ITEM_W* items,DWORD count) {
        // Each instance describes a process on one adapter/engine. Add processes
        // sharing that engine, then take the busiest engine across adapters.
        std::unordered_map<std::wstring_view,double> engines;
        double highest=-1.;
        for (DWORD i=0; i<count; ++i) {
            const auto& item=items[i];
            const auto& v=item.FmtValue;
            if (!item.szName || (v.CStatus!=PDH_CSTATUS_VALID_DATA && v.CStatus!=PDH_CSTATUS_NEW_DATA) ||
                !std::isfinite(v.doubleValue) || v.doubleValue<0) continue;
            std::wstring_view id(item.szName);
            const auto start=id.find(L"luid_");
            if (start==id.npos || id.find(L"_eng_",start)==id.npos) continue;
            id.remove_prefix(start);
            id=id.substr(0,id.find(L"_engtype_"));
            highest=std::max(highest,engines[id]+=std::min(100.,v.doubleValue));
        }
        return highest<0 ? unavailable : int(std::lround(std::min(highest,100.)*100.));
    }
    int sample() {
        if (!counter) {
            if (GetTickCount64()<retry) return unavailable;
            if (!initialize()) return fail();
            return unavailable;
        }
        if (collect(query)!=ERROR_SUCCESS) return fail();
        using Item=PDH_FMT_COUNTERVALUE_ITEM_W;
        for (int pass=0;pass<3;++pass) {
            DWORD size=DWORD(storage.size()*sizeof(Item)),count=0;
            const auto rc=readArray(counter,PDH_FMT_DOUBLE,&size,&count,storage.empty()?nullptr:storage.data());
            if (rc==ERROR_SUCCESS && count<=storage.size()) return busiest(storage.data(),count);
            if (DWORD(rc)!=PDH_MORE_DATA || !size || size>16u*1024*1024) return fail();
            storage.resize((size+sizeof(Item)-1)/sizeof(Item));
        }
        return unavailable;
    }
};

class CpuQuery {
    uint64_t total{},inactive{};
    static uint64_t ticks(FILETIME t) { return (uint64_t(t.dwHighDateTime)<<32)|t.dwLowDateTime; }
public:
    int sample() {
        FILETIME idle{},kernel{},user{};
        if (!GetSystemTimes(&idle,&kernel,&user)) { total=0; return unavailable; }
        const auto next=ticks(kernel)+ticks(user),rest=ticks(idle);
        int value=unavailable;
        if (total && next>total && rest>=inactive) {
            auto busy=1.-double(rest-inactive)/double(next-total);
            value=int(std::lround(std::clamp(busy,0.,1.)*10000.));
        }
        total=next; inactive=rest;
        return value;
    }
};

class Monitor {
    std::mutex mutex;
    std::condition_variable wake;
    std::thread worker;
    unsigned mask{}, changed{};
    bool stopping{};
    std::atomic<int> values[2]{unavailable,unavailable};
    using Callback=std::function<void(int,int)>;
    void loop(const Callback& record) {
        std::unique_ptr<GpuQuery> graphics;
        CpuQuery processor;
        using Clock=std::chrono::steady_clock;
        auto next=Clock::now();
        std::unique_lock lock(mutex);
        while (!stopping) {
            // Keep the other channel's baseline when one switch changes.
            // Even a rapid off/on marks that channel for a fresh baseline.
            const auto reset=std::exchange(changed,0u);
            const auto enabled=mask;
            const auto now=Clock::now();
            const bool due=now>=next;
            if (due) next=now+std::chrono::seconds(1);
            const unsigned sample=due ? enabled : (reset & enabled);
            lock.unlock();
            if (reset&cpu) processor={};
            if (reset&gpu) graphics.reset();
            int result[2]{unavailable,unavailable};
            if (sample&cpu) result[0]=processor.sample();
            if (sample&gpu) {
                if (!graphics) graphics=std::make_unique<GpuQuery>();
                result[1]=graphics->sample();
            }
            lock.lock();
            if (stopping) break;
            for (int i=0;i<2;++i) {
                // Never accept an in-flight result after disabling its channel.
                if (!(sample & ~changed & (1u<<i))) continue;
                values[i]=result[i];
                if (result[i]>=0) record(i,result[i]);
            }
            const auto ready=[&]{return stopping || changed;};
            if (enabled) wake.wait_until(lock,next,ready);
            else wake.wait(lock,ready);
        }
    }
public:
    ~Monitor() { shutdown(); }
    int read(int kind) const { return values[kind].load(); }
    void configure(unsigned enabled,Callback record) {
        std::lock_guard lock(mutex);
        if (stopping || enabled==mask) return;
        changed |= mask ^ enabled;
        mask=enabled;
        if (changed&cpu) values[0]=unavailable;
        if (changed&gpu) values[1]=unavailable;
        if (enabled && !worker.joinable())
            worker=std::thread([this,record=std::move(record)] { loop(record); });
        wake.notify_one();
    }
    void shutdown() {
        {
            std::lock_guard lock(mutex);
            stopping=true;
        }
        wake.notify_one();
        if (worker.joinable()) worker.join();
    }
};
} // namespace fs_metrics
