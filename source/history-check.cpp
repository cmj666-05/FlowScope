#include <windows.h>
#include "history.hpp"
#include "insights.hpp"
#include <deque>
#include <memory>
#include <algorithm>
#include "live_timeline.hpp"
#include "history_view.hpp"
#include "common.hpp"
#include "version.hpp"
#include <atomic>
#include <cstring>
#include <iostream>
#include <string>
#include <thread>
#include <vector>

namespace {

struct TempDirGuard {
    std::wstring path;
    TempDirGuard() {
        wchar_t base[MAX_PATH]{};
        const DWORD n = GetTempPathW(MAX_PATH, base);
        if (n == 0 || n >= MAX_PATH) return;
        path = std::wstring(base) + L"FlowScope-history-check-" +
            std::to_wstring(GetCurrentProcessId()) + L"-" + std::to_wstring(GetTickCount64());
        CreateDirectoryW(path.c_str(), nullptr);
    }
    ~TempDirGuard() {
        if (path.empty()) return;
        for (const wchar_t* name : {L"\\test.db", L"\\test.db-wal", L"\\test.db-shm",
                                    L"\\ro.db", L"\\ro.db-wal", L"\\ro.db-shm"}) {
            const auto f = path + name;
            SetFileAttributesW(f.c_str(), FILE_ATTRIBUTE_NORMAL);
            DeleteFileW(f.c_str());
        }
        RemoveDirectoryW(path.c_str());
    }
};

// Inspect SQLite query plan & auto_vacuum via winsqlite3.dll to verify index usage and incremental vacuum.
bool verifySqlitePragmasAndPrunePlan(const std::wstring& dbPath, bool& incrementalVacuumOut, bool& pruneUsesIndexOut) {
    incrementalVacuumOut = false;
    pruneUsesIndexOut = false;
    HMODULE lib = LoadLibraryExW(L"winsqlite3.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!lib) return false;
    struct Sqlite;
    struct Stmt;
    int (*open16)(const void*, Sqlite**){};
    int (*closeDb)(Sqlite*){};
    int (*prep16)(Sqlite*, const void*, int, Stmt**, const void**){};
    int (*step)(Stmt*){};
    int (*fin)(Stmt*){};
    long long (*colInt)(Stmt*, int){};
    const void* (*colText)(Stmt*, int){};
    auto load = [&](auto& fn, const char* name) {
        auto addr = GetProcAddress(lib, name);
        if (!addr) return false;
        memcpy(&fn, &addr, sizeof(fn));
        return true;
    };
    const bool loaded = load(open16, "sqlite3_open16") && load(closeDb, "sqlite3_close") &&
        load(prep16, "sqlite3_prepare16_v2") && load(step, "sqlite3_step") &&
        load(fin, "sqlite3_finalize") && load(colInt, "sqlite3_column_int64") &&
        load(colText, "sqlite3_column_text16");
    if (!loaded) {
        FreeLibrary(lib);
        return false;
    }
    Sqlite* conn{};
    if (open16(dbPath.c_str(), &conn) != 0 || !conn) {
        if (conn) closeDb(conn);
        FreeLibrary(lib);
        return false;
    }
    Stmt* q{};
    if (prep16(conn, L"PRAGMA auto_vacuum;", -1, &q, nullptr) == 0 && q) {
        if (step(q) == 100) incrementalVacuumOut = (colInt(q, 0) == 2);
        fin(q);
        q = nullptr;
    }
    if (prep16(conn, L"EXPLAIN QUERY PLAN DELETE FROM usage WHERE mode IN (0, 1) AND day < 20261121;", -1, &q, nullptr) == 0 && q) {
        bool sawSearch = false;
        bool sawFullScan = false;
        while (step(q) == 100) {
            const auto* detail = static_cast<const wchar_t*>(colText(q, 3));
            if (!detail) continue;
            const std::wstring line = fsutil::asciiLower(detail);
            if (line.find(L"search") != std::wstring::npos && line.find(L"primary key") != std::wstring::npos) {
                sawSearch = true;
            }
            if (line.find(L"scan usage") != std::wstring::npos || line.find(L"scan table usage") != std::wstring::npos) {
                sawFullScan = true;
            }
        }
        pruneUsesIndexOut = sawSearch && !sawFullScan;
        fin(q);
    }
    closeDb(conn);
    FreeLibrary(lib);
    return true;
}

int testCommonAndVersion() {
    const auto version = std::to_string(FLOWSCOPE_VER_MAJOR) + "." + std::to_string(FLOWSCOPE_VER_MINOR) +
                         "." + std::to_string(FLOWSCOPE_VER_PATCH);
    if (version != FLOWSCOPE_VERSION_STR || version != fsutil::wideToUtf8(FLOWSCOPE_VERSION_WSTR)) return 101;
    if (version + "." + std::to_string(FLOWSCOPE_VER_BUILD) != FLOWSCOPE_VERSION_FULL_STR) return 102;

    if (fsutil::utf8ToWide("FlowScope 流量监控") != L"FlowScope 流量监控") return 103;
    if (fsutil::wideToUtf8(L"FlowScope 流量监控") != "FlowScope 流量监控") return 104;
    // Invalid UTF-8 bytes must not collapse to empty string.
    const std::string badUtf8 = "app_\xFF\xFE_name";
    if (fsutil::utf8ToWide(badUtf8).empty()) return 105;

    if (fsutil::trimWide(L"\xFEFF \t\r\nhello world \n\r\t") != L"hello world") return 106;
    if (fsutil::asciiLower(L"FlowScope-V1.3.4") != L"flowscope-v1.3.4") return 107;
    if (fsutil::asciiLowerNarrow("Transfer-Encoding") != "transfer-encoding") return 108;

    if (fsutil::parentDirectory(L"C:\\FlowScope.exe") != L"C:\\") return 109;
    if (fsutil::parentDirectory(L"C:\\Apps\\FlowScope.exe") != L"C:\\Apps") return 110;
    if (fsutil::parentDirectory(L"C:\\") != L"C:\\") return 111;
    if (fsutil::parentDirectory(L"\\\\?\\D:\\FlowScope.exe") != L"\\\\?\\D:\\") return 112;
    if (fsutil::parentDirectory(L"FlowScope.exe") != L"") return 113;

    if (fsutil::currentExecutablePath().empty()) return 114;

    if (!fsutil::isLoopbackHost(L"localhost") || !fsutil::isLoopbackHost(L"LOCALHOST") ||
        !fsutil::isLoopbackHost(L"127.0.0.1") || !fsutil::isLoopbackHost(L"127.42.0.9") ||
        !fsutil::isLoopbackHost(L"::1") || !fsutil::isLoopbackHost(L"[::1]") ||
        !fsutil::isLoopbackHost(L"[0:0:0:0:0:0:0:1]") || !fsutil::isLoopbackHost(L"[::ffff:127.0.0.1]")) return 115;
    if (fsutil::isLoopbackHost(L"") || fsutil::isLoopbackHost(L"example.com") ||
        fsutil::isLoopbackHost(L"127.0.0.1.evil.com") || fsutil::isLoopbackHost(L"localhost.evil.com") ||
        fsutil::isLoopbackHost(L"192.168.1.1") || fsutil::isLoopbackHost(L"[::1") ||
        fsutil::isLoopbackHost(L"127.01.0.1") || fsutil::isLoopbackHost(L"[::2]")) return 116;
    return 0;
}

} // namespace

int testInsights() {
    History h(L":memory:");
    const int today = 20261201, yesterday = 20261130;
    const std::wstring a = L"C:\\Apps\\player.exe", b = L"D:\\Tools\\player.exe";
    Batches history;
    history[{today, 1, 0}] = {{a, {0, 80}}, {b, {0, 3}}};
    history[{today, 1, 1}] = {{a, {0, 200}}};
    if (!h.write(history)) return 120;
    const auto series = h.appSeries(0, today, today, true, a);
    if (series.size() != 1 || series.front().bytes.down != 80 || series.front().hour != 1) return 121;
    if (h.compareDownloads(0, today, yesterday, 1).ready) return 122;
    if (!h.write({}, {{yesterday,0,0,{{a,10},{b,4}}}, {today,0,0,{{a,30}}},
                      {today,1,0,{}}, {yesterday,1,0,{}}, {today,2,0,{{a,999}}}})) return 123;
    const auto comparison = h.compareDownloads(0, today, yesterday, 2);
    if (!comparison.ready || comparison.delta != 16 || comparison.apps.size() != 2 ||
        comparison.apps[0].app != a || comparison.apps[1].yesterday != 4) return 124;
    if (h.compareDownloads(0,today,yesterday,3).ready || h.compareDownloads(1,today,yesterday,2).ready) return 125;
    if (!h.write({}, {{today,1,0,{}}}) || h.compareDownloads(0,today,yesterday,2).ready) return 126;
    if (!h.pruneMinutes(today) || h.compareDownloads(0,today,yesterday,1).ready) return 127;

    MinuteCoverage coverage;
    const uint64_t start = 600000;
    const Tally traffic{{a,{5,2}}};
    for (int sec=59; sec<=180; ++sec) {
        const int day = sec < 60 ? yesterday : today;
        const int minute = sec < 60 ? 1439 : sec/60-1;
        auto done = coverage.observe(day,minute,0,start+sec*1000,start+sec*1000,sec!=145,traffic);
        if (sec == 120) {
            if (!done || done->day != today || done->minute != 0 || done->downloads.at(a)!=120) return 128;
        } else if (done) return 129;
    }
    return 0;
}

int testFilteredPageAndCoverage() {
    History db(L":memory:");
    const std::wstring reader = L"C:\\Apps\\RÉADER.exe", variant = L"c:\\apps\\réader.EXE", backup = L"C:\\Apps\\Backup.exe";
    const int date = 20261202;
    Batches rows;
    rows[{date,10,0}] = {{reader,{0,100}}, {backup,{0,900}}};
    rows[{date,11,0}] = {{variant,{8,20}}};
    if (!db.write(rows)) return 130;
    Tally live;
    live[reader] += {0,100}; live[variant] += {8,20};
    if (live.size() != 1 || live.begin()->first != reader || db.totals(0,date,date).size() != 2) return 131;
    auto names = +[](const std::vector<std::wstring>& paths) {
        fs_history::Names out;
        for (const auto& p : paths) out[p] = compareAppPath(p, L"C:\\Apps\\Backup.exe") == 0 ? L"Backup" : L"Reader";
        return out;
    };
    fs_history::Request r;
    r.scope = {0,date,date,true,{}}; r.view = 1; r.granularity = 1; r.search = L"reader";
    fs_history::PageCache cache;
    const auto page = cache.project(db,r,names);
    if (!page.available || page.apps.size() != 1 || page.total != Bytes{8,120} || page.periods.size() != 2 ||
        page.periods[0].bytes.down != 100 || page.chart.apps.size() != 1 || page.chart.apps[0].total != page.total) return 132;
    if (!db.write({{{date,10,0},{{variant,{0,7}}}}})) return 133;
    r.drillDay=date; r.drillHour=10;
    if (cache.project(db,r,names).total.down != 100) return 134;
    ++r.revision;
    if (cache.project(db,r,names).total.down != 107) return 135;
    r.drillDay=0; r.drillHour=-1; r.search=L"no match";
    const auto empty = cache.project(db,r,names);
    if (empty.total.total() || !empty.periods.empty() || !empty.apps.empty()) return 136;
    r.scope.exactPath = variant; r.search.clear();
    if (cache.project(db,r,names).total != Bytes{8,127}) return 137;

    MinuteCoverage coverage;
    EtwLossCounts loss;
    for (int sec=59; sec<=180; ++sec) {
        const int minute = sec < 60 ? 1439 : sec/60-1;
        const uint64_t millis = 600000 + sec*1000;
        const bool complete = loss.observe(sec >= 80 ? 1 : 0, 0);
        const auto closed = coverage.observe(sec<60 ? 20261201 : date,minute,1,millis,millis,true,{},complete);
        if (sec == 120 && closed) return 138;
        if (sec == 180 && (!closed || closed->minute != 1)) return 139;
    }
    if (loss.observe(1,1) || !loss.observe(1,1)) return 140;
    return 0;
}

int checkTimeline() {
    LiveTimeline series;
    Frame frame; frame.tick.live=true; frame.tick.bytes={{L"A.exe",{100,200}},{L"B.exe",{50,25}}};
    for (int hour=1;hour<=72;++hour) {
        for (int t=0;t<3600;++t) { frame.polled+=1000;series.add(frame); }
        if (hour!=24 && hour!=72) continue;
        if (series.raw.size()!=300 || series.five.size()!=60 || series.thirty.size()!=60) return 162;
        for (int window:{1,5,30}) {
            auto apps=series.project(window,L"a.exe",L"b.exe");
            if (apps.size()!=60 || apps.front().down!=300 || apps.back().up!=75) return 163;
            auto single=series.project(window,L"a.exe",L"");
            if (single.front().down!=200 || single.back().up!=100) return 164;
            auto combined=series.project(window,L"",L"");
            if (combined.back().down!=225 || combined.front().up!=150) return 165;
        }
        std::cout<<"PASS: "<<hour<<" simulated hours, bounded timeline and A/B rates\n";
    }
    return 0;
}
int checkAnalytics() {
    insights::Options opts; opts.limit=1000; opts.resetDay=31;
    auto p=insights::plan(20240228,opts,800,300,3);
    if (p.cycle.first!=20240131 || p.cycle.next!=20240229 || p.threshold!=80 || p.average!=100) return 151;
    opts.adjustmentCycle=20240229; opts.correction=-100;
    p=insights::plan(20240301,opts,1000,0,0);
    if (p.threshold!=90 || p.left!=100 || p.cycle.next!=20240331) return 152;
    if (insights::plan(20240331,opts,1000,0,0).threshold!=100) return 153;
    opts.cycleDays=10; opts.anchor=20241226;
    if (insights::billingCycle(20250105,opts).first!=20250105 || insights::billingCycle(20250105,opts).next!=20250115) return 154;
    History db(L":memory:"); const int day=20261202,prev=20261201;
    ExtraBatch data;
    data.sources[{day,Basis::api}]={20,30}; data.sources[{day,Basis::tun}]={0,10};
    data.record({day,88,0},{5281,L"a.exe",5,40,39});
    MinuteBatches fresh; fresh[{day,88,0}]={{L"a.exe",{5,40}},{L"b.exe",{0,2}}};
    if (!db.write({},{{day,0,0,{{L"a",90}}},{day,3,0,{{L"a",60}}},{prev,3,0,{{L"a",31}}}},{{day,{20,40}}},fresh,data)) return 155;
    if (db.sources(day,day).at(Basis::tun).down!=10 || db.proxyDays(prev,day).at(day).bytes.total()!=60) return 156;
    auto comparison=db.compareDownloads(0,day,prev,4,true);
    if (comparison.matched!=1 || !comparison.ready || comparison.delta!=29 || db.compareDownloads(0,day,prev,4).ready) return 157;
    if (db.minuteSeries(0,day).at(0).bytes.total()!=47 || db.minuteSeries(0,day,L"A.exe").at(0).bytes.total()!=45) return 158;
    data={}; data.record({day,88,0},{5282,L"b.exe",1,4,3});
    if (!db.write({},{},{},{},data) || db.peaks(0,prev,day).at(0).second.path!=L"a.exe") return 159;
    if (!db.pruneMinutes(day+1,day,day) || db.peaks(0,prev,day).size()!=1 || db.minuteSeries(0,day).empty()) return 160;
    if (!db.pruneMinutes(day+1) || !db.peaks(0,prev,day).empty() || !db.minuteSeries(0,day).empty()) return 161;
    std::cout<<"PASS: billing cycles, calibration, thresholds, coverage intersection, sources, peaks and retention\n";
    return 0;
}
int main() {
    if (const auto rc=checkTimeline()) return rc;
    if (const auto rc=checkAnalytics()) return rc;
    if (const int rc = testFilteredPageAndCoverage(); rc != 0) return rc;
    if (const int rc = testInsights(); rc != 0) return rc;
    if (const int rc = testCommonAndVersion(); rc != 0) return rc;

    History h(L":memory:");
    if (!h.ready() || !h.lastError().empty()) return 1;
    auto curl = std::wstring(L"C:\\Apps\\curl.exe");
    Batches b;
    b[{20261120, 23, 0}][curl] = {10, 50};
    b[{20261121, 0, 0}][curl] = {12, 30};
    b[{20261121, 1, 0}][curl] = {1, 5};
    b[{20261121, 1, 0}][unknown] = {3, 5};
    b[{20261121, 0, 1}][curl] = {50, 60};
    b[{20261120, 12, 1}][curl] = {7, 8};
    if (!h.write(b) || !h.write(b)) return 2;
    const auto app = h.totals(0, 20261120, 20261121);
    if (app.size() != 2 || app[0].app != curl || app[0].bytes != Bytes{46, 170}) return 3;
    auto daily = h.periods(0, 20261120, 20261121, false), hourly = h.periods(0, 20261121, 20261121, true);
    if (daily.size() != 2 || daily[0].period != 20261120 || hourly.size() != 2 || hourly[0].period != 0) return 4;
    if (h.totals(1, 20261121, 20261121, 0).at(0).bytes != Bytes{100, 120}) return 5;

    // Multi-day & single-day hourlyPeriods + mode isolation
    const auto hpAll = h.hourlyPeriods(0, 20261120, 20261121);
    if (hpAll.size() != 3 ||
        hpAll[0].day != 20261120 || hpAll[0].hour != 23 || !hpAll[0].app.empty() || hpAll[0].bytes != Bytes{20, 100} ||
        hpAll[1].day != 20261121 || hpAll[1].hour != 0 || !hpAll[1].app.empty() || hpAll[1].bytes != Bytes{24, 60} ||
        hpAll[2].day != 20261121 || hpAll[2].hour != 1 || !hpAll[2].app.empty() || hpAll[2].bytes != Bytes{8, 20}) return 7;
    const auto hpDay = h.hourlyPeriods(0, 20261121, 20261121);
    if (hpDay.size() != 2 || hpDay[0].hour != 0 || hpDay[1].hour != 1 || hpDay[1].bytes != Bytes{8, 20}) return 8;
    const auto hpMode1 = h.hourlyPeriods(1, 20261120, 20261121);
    if (hpMode1.size() != 2 || hpMode1[0].day != 20261120 || hpMode1[1].day != 20261121 || hpMode1[1].bytes != Bytes{100, 120}) return 9;

    // Per-app series (hourly = true) across multi-day, single-day, and mode isolation
    const auto sHourly = h.appSeries(0, 20261120, 20261121, true);
    if (sHourly.size() != 4 ||
        sHourly[0].day != 20261120 || sHourly[0].hour != 23 || sHourly[0].app != curl || sHourly[0].bytes != Bytes{20, 100} ||
        sHourly[1].day != 20261121 || sHourly[1].hour != 0 || sHourly[1].app != curl || sHourly[1].bytes != Bytes{24, 60} ||
        sHourly[2].day != 20261121 || sHourly[2].hour != 1 || sHourly[2].app != unknown || sHourly[2].bytes != Bytes{6, 10} ||
        sHourly[3].day != 20261121 || sHourly[3].hour != 1 || sHourly[3].app != curl || sHourly[3].bytes != Bytes{2, 10}) return 10;
    const auto sHourlyDay = h.appSeries(0, 20261121, 20261121, true);
    if (sHourlyDay.size() != 3 || sHourlyDay[0].hour != 0 || sHourlyDay[2].app != curl) return 11;
    const auto sHourlyMode1 = h.appSeries(1, 20261120, 20261121, true);
    if (sHourlyMode1.size() != 2 || sHourlyMode1[1].hour != 0 || sHourlyMode1[1].app != curl || sHourlyMode1[1].bytes != Bytes{100, 120}) return 12;

    // Per-app series (hourly = false => daily aggregation with hour == -1)
    const auto sDaily = h.appSeries(0, 20261120, 20261121, false);
    if (sDaily.size() != 3 ||
        sDaily[0].day != 20261120 || sDaily[0].hour != -1 || sDaily[0].app != curl || sDaily[0].bytes != Bytes{20, 100} ||
        sDaily[1].day != 20261121 || sDaily[1].hour != -1 || sDaily[1].app != unknown || sDaily[1].bytes != Bytes{6, 10} ||
        sDaily[2].day != 20261121 || sDaily[2].hour != -1 || sDaily[2].app != curl || sDaily[2].bytes != Bytes{26, 70}) return 13;
    const auto sDailyDay = h.appSeries(0, 20261121, 20261121, false);
    if (sDailyDay.size() != 2 || sDailyDay[0].hour != -1 || sDailyDay[1].bytes != Bytes{26, 70}) return 14;
    const auto sDailyMode1 = h.appSeries(1, 20261120, 20261121, false);
    if (sDailyMode1.size() != 2 || sDailyMode1[1].hour != -1 || sDailyMode1[1].app != curl || sDailyMode1[1].bytes != Bytes{100, 120}) return 15;
    if (!h.hourlyPeriods(0, 20261122, 20261123).empty() || !h.appSeries(0, 20261122, 20261123, true).empty()) return 16;

    // Prune must remove old rows in BOTH mode 0 and mode 1 while preserving >= before
    if (!h.prune(20261121) ||
        !h.totals(0, 20261120, 20261120).empty() ||
        !h.totals(1, 20261120, 20261120).empty()) return 6;
    if (h.totals(1, 20261121, 20261121).size() != 1) return 18;
    h.shrinkMemory();
    if (!h.checkpointAndMaintain() || !h.lastError().empty()) return 19;
    if (!h.ready() || h.totals(0, 20261121, 20261121).size() != 2) return 17;

    // Invalid path must report !ready() with non-empty Chinese diagnostic in lastError()
    {
        History bad(L"Z:\\__flowscope_no_such_dir__\\missing\\history.db");
        if (bad.ready() || bad.lastError().empty()) return 20;
        if (bad.write(b) || bad.prune(20261121) || bad.checkpointAndMaintain()) return 21;
        if (bad.lastError().empty()) return 22;
    }

    // Real file DB tests: auto_vacuum=INCREMENTAL, prune index seek, checkpointAndMaintain, read-only write error, concurrency
    TempDirGuard tmp;
    if (tmp.path.empty()) return 23;
    const auto dbPath = tmp.path + L"\\test.db";
    {
        History fileDb(dbPath);
        if (!fileDb.ready() || !fileDb.lastError().empty()) return 24;
        if (!fileDb.write(b)) return 25;
        if (!fileDb.prune(20261121)) return 26;
        if (!fileDb.checkpointAndMaintain() || !fileDb.lastError().empty()) return 27;

        // Concurrent writers + readers thread-safety stress test
        constexpr int kWriters = 3;
        constexpr int kIters = 40;
        std::atomic<bool> stopReaders{false};
        std::atomic<bool> failed{false};
        std::vector<std::thread> threads;

        for (int w = 0; w < kWriters; ++w) {
            threads.emplace_back([&, w] {
                const std::wstring appName = L"C:\\Apps\\worker" + std::to_wstring(w) + L".exe";
                for (int i = 0; i < kIters; ++i) {
                    Batches batch;
                    batch[{20261122, i % 24, w % 2}][appName] = {uint64_t(10 + w), uint64_t(20 + w)};
                    if (!fileDb.write(batch)) failed.store(true);
                    if (i % 15 == 0) fileDb.shrinkMemory();
                }
            });
        }
        for (int r = 0; r < 2; ++r) {
            threads.emplace_back([&] {
                while (!stopReaders.load(std::memory_order_relaxed)) {
                    (void)fileDb.totals(0, 20261120, 20261122);
                    (void)fileDb.periods(0, 20261120, 20261122, false);
                    (void)fileDb.hourlyPeriods(0, 20261122, 20261122);
                    (void)fileDb.appSeries(1, 20261120, 20261122, true);
                    (void)fileDb.lastError();
                }
            });
        }
        for (int w = 0; w < kWriters; ++w) threads[size_t(w)].join();
        stopReaders.store(true, std::memory_order_relaxed);
        for (size_t i = kWriters; i < threads.size(); ++i) threads[i].join();
        if (failed.load()) return 28;

        // Verify exact accumulated totals for each writer
        const auto m0 = fileDb.totals(0, 20261122, 20261122);
        const auto m1 = fileDb.totals(1, 20261122, 20261122);
        // w=0 (mode 0): 40 * {10, 20} = {400, 800}; w=2 (mode 0): 40 * {12, 22} = {480, 880}
        // w=1 (mode 1): 40 * {11, 21} = {440, 840}
        if (m0.size() != 2 || m1.size() != 1) return 29;
        if (m0[0].bytes != Bytes{480, 880} || m0[1].bytes != Bytes{400, 800}) return 30;
        if (m1[0].bytes != Bytes{440, 840}) return 31;
        if (!fileDb.checkpointAndMaintain() || !fileDb.lastError().empty()) return 32;
    }

    bool incrementalVacuum = false;
    bool pruneUsesIndex = false;
    if (!verifySqlitePragmasAndPrunePlan(dbPath, incrementalVacuum, pruneUsesIndex)) return 33;
    if (!incrementalVacuum) return 34;
    if (!pruneUsesIndex) return 35;

    // Read-only database write error reporting test
    const auto roPath = tmp.path + L"\\ro.db";
    {
        History initDb(roPath);
        if (!initDb.ready() || !initDb.write(b) || !initDb.checkpointAndMaintain()) return 36;
    }
    SetFileAttributesW(roPath.c_str(), FILE_ATTRIBUTE_READONLY);
    {
        History roDb(roPath);
        if (roDb.ready()) {
            Batches extra;
            extra[{20261123, 0, 0}][curl] = {1, 2};
            if (roDb.write(extra)) return 37;
            if (roDb.lastError().empty()) return 38;
        } else {
            if (roDb.lastError().empty()) return 39;
        }
    }

    std::cout << "PASS: exact-path hourly history, covered-minute comparison, midnight and gaps, history core, prune, concurrency, and fsutil/version\n";
}
