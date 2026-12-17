#include <windows.h>
#include <cstring>
#include <mutex>
#include <string>
#include <string_view>
#include "history.hpp"
#include "common.hpp"

namespace {
struct Sqlite;
struct Statement;
using I64 = long long;
static_assert(sizeof(wchar_t) == 2);

const wchar_t* sqliteErrorReason(int code) {
    switch (code & 0xFF) {
        case 5:  // SQLITE_BUSY
        case 6:  // SQLITE_LOCKED
            return L"数据库正忙或被锁定";
        case 8:  // SQLITE_READONLY
            return L"数据库为只读";
        case 10: // SQLITE_IOERR
            return L"磁盘读写错误";
        case 11: // SQLITE_CORRUPT
        case 26: // SQLITE_NOTADB
            return L"数据库文件损坏";
        case 13: // SQLITE_FULL
            return L"磁盘空间不足";
        case 14: // SQLITE_CANTOPEN
            return L"无法打开数据库文件";
        default:
            return nullptr;
    }
}
} // namespace

struct History::State {
    mutable std::mutex mutex;
    HMODULE lib{};
    Sqlite* connection{};
    int (*open)(const void*, Sqlite**){};
    int (*close)(Sqlite*){};
    int (*timeout)(Sqlite*, int){};
    int (*exec)(Sqlite*, const char*, void*, void*, void*){};
    int (*prepare)(Sqlite*, const void*, int, Statement**, const void**){};
    int (*bindInt)(Statement*, int, I64){};
    int (*bindText)(Statement*, int, const void*, int, void (*)(void*)){};
    int (*step)(Statement*){};
    int (*reset)(Statement*){};
    int (*finalize)(Statement*){};
    I64 (*getInt)(Statement*, int){};
    const void* (*getText)(Statement*, int){};
    int (*errcode)(Sqlite*){};
    const void* (*errmsg16)(Sqlite*){};
    bool healthy{};
    std::wstring lastError;

    template <class T> bool load(T& out, const char* name) {
        auto address = GetProcAddress(lib, name);
        if (!address) return false;
        static_assert(sizeof(out) == sizeof(address));
        memcpy(&out, &address, sizeof(out));
        return true;
    }

    void recordError(const wchar_t* action, int explicitCode = 0) {
        int code = explicitCode;
        if (code == 0 && errcode && connection) code = errcode(connection);
        const wchar_t* detail = (errmsg16 && connection)
            ? static_cast<const wchar_t*>(errmsg16(connection))
            : nullptr;
        std::wstring msg = action;
        if (const wchar_t* reason = sqliteErrorReason(code)) {
            msg += L"（";
            msg += reason;
            msg += L"）";
        } else if (code != 0) {
            msg += L"（SQLite 错误码 ";
            msg += std::to_wstring(code);
            msg += L"）";
        }
        if (detail && *detail && std::wstring_view(detail) != L"not an error") {
            msg += L"：";
            msg += detail;
        }
        lastError = std::move(msg);
    }

    explicit State(const std::wstring& path, History::Access access) {
        lib = LoadLibraryExW(L"winsqlite3.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (!lib) {
            lastError = L"无法加载系统组件 winsqlite3.dll（错误码 " + std::to_wstring(GetLastError()) + L"），历史流量存储不可用。";
            return;
        }
        if (!load(open, "sqlite3_open16") || !load(close, "sqlite3_close") || !load(timeout, "sqlite3_busy_timeout") ||
            !load(exec, "sqlite3_exec") || !load(prepare, "sqlite3_prepare16_v2") || !load(bindInt, "sqlite3_bind_int64") ||
            !load(bindText, "sqlite3_bind_text16") || !load(step, "sqlite3_step") || !load(reset, "sqlite3_reset") ||
            !load(finalize, "sqlite3_finalize") || !load(getInt, "sqlite3_column_int64") || !load(getText, "sqlite3_column_text16")) {
            lastError = L"系统组件 winsqlite3.dll 缺少必需的 SQLite 接口，历史流量存储不可用。";
            return;
        }
        load(errcode, "sqlite3_errcode");
        load(errmsg16, "sqlite3_errmsg16");

        int openRc;
        if (access == History::Access::ReadOnly) {
            int (*openV2)(const char*, Sqlite**, int, const char*){};
            if (!load(openV2, "sqlite3_open_v2")) { lastError = L"系统不支持只读历史连接"; return; }
            openRc = openV2(fsutil::wideToUtf8(path).c_str(), &connection, 1 /* SQLITE_OPEN_READONLY */, nullptr);
        } else {
            openRc = open(path.c_str(), &connection);
        }
        if (openRc != 0 || !connection) {
            recordError(L"打开历史数据库失败", openRc);
            return;
        }
        timeout(connection, 2500);
        // Keep existing on-disk NOCASE keys compatible. Read-side grouping also
        // unifies Unicode path spellings across old buckets and new samples.
        using Compare = int (*)(void*, int, const void*, int, const void*);
        int (*collation)(Sqlite*, const void*, int, void*, Compare){};
        if (!load(collation, "sqlite3_create_collation16") || collation(connection, L"APP_PATH", 4, nullptr,
            [](void*, int an, const void* a, int bn, const void* b) {
                return compareAppPath({static_cast<const wchar_t*>(a), size_t(an)/sizeof(wchar_t)},
                                      {static_cast<const wchar_t*>(b), size_t(bn)/sizeof(wchar_t)});
            }) != 0) { recordError(L"初始化应用路径比较失败"); return; }
        if (access == History::Access::ReadOnly) {
            healthy = run("PRAGMA query_only=ON; PRAGMA cache_size=-512;");
            return;
        }
        // Set auto_vacuum=INCREMENTAL before journal_mode/table creation so new DBs enable incremental vacuum.
        healthy = run("PRAGMA auto_vacuum=INCREMENTAL; PRAGMA journal_mode=WAL; PRAGMA synchronous=NORMAL; PRAGMA cache_size=-512;"
            "CREATE TABLE IF NOT EXISTS usage(day INTEGER NOT NULL,hour INTEGER NOT NULL,mode INTEGER NOT NULL,"
            "app TEXT NOT NULL COLLATE NOCASE,up INTEGER NOT NULL,down INTEGER NOT NULL,PRIMARY KEY(mode,day,hour,app)) WITHOUT ROWID;"
            "CREATE TABLE IF NOT EXISTS download_minute(mode INTEGER NOT NULL,day INTEGER NOT NULL,app TEXT NOT NULL COLLATE NOCASE,"
            "minute INTEGER NOT NULL,down INTEGER NOT NULL,PRIMARY KEY(mode,day,app,minute)) WITHOUT ROWID;"
            "CREATE TABLE IF NOT EXISTS recent_usage(mode INTEGER NOT NULL,day INTEGER NOT NULL,minute INTEGER NOT NULL,"
            "app TEXT NOT NULL COLLATE NOCASE,up INTEGER NOT NULL,down INTEGER NOT NULL,PRIMARY KEY(mode,day,minute,app)) WITHOUT ROWID;"
            "CREATE TABLE IF NOT EXISTS proxy_origin(day INTEGER NOT NULL,source INTEGER NOT NULL,up INTEGER NOT NULL,"
            "down INTEGER NOT NULL,PRIMARY KEY(day,source)) WITHOUT ROWID;"
            "CREATE TABLE IF NOT EXISTS peak(mode INTEGER NOT NULL,day INTEGER NOT NULL,minute INTEGER NOT NULL,second INTEGER NOT NULL,"
            "app TEXT NOT NULL,up INTEGER NOT NULL,down INTEGER NOT NULL,top INTEGER NOT NULL,PRIMARY KEY(mode,day,minute)) WITHOUT ROWID;"
            "CREATE TABLE IF NOT EXISTS resource_minute(day INTEGER NOT NULL,minute INTEGER NOT NULL,kind INTEGER NOT NULL,"
            "total INTEGER NOT NULL,samples INTEGER NOT NULL,peak INTEGER NOT NULL,PRIMARY KEY(day,minute,kind)) WITHOUT ROWID;"
            "CREATE TABLE IF NOT EXISTS daily_proxy(day INTEGER PRIMARY KEY,up INTEGER NOT NULL,down INTEGER NOT NULL,partial INTEGER NOT NULL);"
            "INSERT OR IGNORE INTO daily_proxy SELECT day,0,0,1 FROM usage WHERE mode=0 ORDER BY day DESC LIMIT 1;");
        if (!healthy) {
            recordError(L"初始化历史数据库失败");
        }
    }

    bool run(const char* sql) const { return connection && exec(connection, sql, nullptr, nullptr, nullptr) == 0; }

    ~State() {
        if (connection && close) close(connection);
        if (lib) FreeLibrary(lib);
    }

    struct Query {
        State& d;
        Statement* q{};
        Query(State& state, const wchar_t* sql) : d(state) {
            if (d.connection) d.prepare(d.connection, sql, -1, &q, nullptr);
        }
        ~Query() { if (q) d.finalize(q); }
        bool set(int i, I64 v) { return d.bindInt(q, i, v) == 0; }
    };
};

History::History(const std::wstring& path, Access access) : db(new State(path, access)) {}
History::~History() { delete db; }

bool History::ready() const {
    std::lock_guard<std::mutex> lock(db->mutex);
    return db->healthy;
}

std::wstring History::lastError() const {
    std::lock_guard<std::mutex> lock(db->mutex);
    return db->lastError;
}

ProxyUsage History::dailyProxy(int day) {
    std::lock_guard<std::mutex> lock(db->mutex);
    State::Query q(*db, L"SELECT up,down,partial FROM daily_proxy WHERE day=?1");
    if (q.q && q.set(1, day) && db->step(q.q) == 100) {
        return {{uint64_t(db->getInt(q.q,0)), uint64_t(db->getInt(q.q,1))}, db->getInt(q.q,2) != 0};
    }
    return {};
}

bool History::write(const Batches& values, const std::vector<DownloadMinute>& minutes, const ProxyByDay& proxy, const MinuteBatches& recent, const ExtraBatch& extra) {
    if (values.empty() && minutes.empty() && proxy.empty() && recent.empty() && extra.sources.empty() && extra.peaks.empty() && extra.resources.empty()) return true;
    std::lock_guard<std::mutex> lock(db->mutex);
    if (!db->healthy) return false;
    if (!db->run("BEGIN IMMEDIATE")) {
        db->recordError(L"写入历史数据失败");
        return false;
    }
    State::Query q(*db, L"INSERT INTO usage VALUES(?1,?2,?3,?4,?5,?6) ON CONFLICT(mode,day,hour,app)"
        L" DO UPDATE SET up=up+excluded.up,down=down+excluded.down");
    bool ok = q.q != nullptr;
    for (auto& [bucket, tally] : values) {
        if (!ok) break;
        for (auto& [app, count] : tally) {
            if (!count.total()) continue;
            const int appBytes = int(app.size() * sizeof(wchar_t));
            ok = q.set(1, bucket.day) && q.set(2, bucket.hour) && q.set(3, bucket.mode) &&
                db->bindText(q.q, 4, app.c_str(), appBytes, nullptr) == 0 &&
                q.set(5, I64(count.up)) && q.set(6, I64(count.down)) &&
                db->step(q.q) == 101 && db->reset(q.q) == 0;
            if (!ok) break;
        }
    }
    if (ok && !proxy.empty()) {
        State::Query p(*db, L"INSERT INTO daily_proxy VALUES(?1,?2,?3,0) ON CONFLICT(day) "
            L"DO UPDATE SET up=up+excluded.up,down=down+excluded.down");
        for (const auto& [day, bytes] : proxy) {
            ok = p.q && p.set(1,day) && p.set(2,I64(bytes.up)) && p.set(3,I64(bytes.down)) &&
                db->step(p.q) == 101 && db->reset(p.q) == 0;
            if (!ok) break;
        }
    }
    if (ok && !extra.sources.empty()) {
        State::Query q(*db,L"INSERT INTO proxy_origin VALUES(?1,?2,?3,?4) ON CONFLICT(day,source) "
            L"DO UPDATE SET up=up+excluded.up,down=down+excluded.down");
        for (const auto& [key,b] : extra.sources) {
            ok=q.q && q.set(1,key.first) && q.set(2,int(key.second)) && q.set(3,b.up) && q.set(4,b.down) &&
                db->step(q.q)==101 && db->reset(q.q)==0;
            if (!ok) break;
        }
    }
    if (ok && !extra.resources.empty()) {
        State::Query insert(*db,L"INSERT INTO resource_minute VALUES(?1,?2,?3,?4,?5,?6) "
            L"ON CONFLICT(day,minute,kind) DO UPDATE SET total=total+excluded.total,"
            L"samples=samples+excluded.samples,peak=MAX(peak,excluded.peak)");
        for (const auto& [k,b] : extra.resources) {
            ok = insert.q && insert.set(1,k.day) && insert.set(2,k.minute) && insert.set(3,k.kind) &&
                 insert.set(4,I64(b.sum)) && insert.set(5,I64(b.samples)) && insert.set(6,b.peak) &&
                 db->step(insert.q)==101 && db->reset(insert.q)==0;
            if (!ok) break;
        }
    }
    if (ok && !extra.peaks.empty()) {
        State::Query q(*db,L"INSERT INTO peak VALUES(?1,?2,?3,?4,?5,?6,?7,?8) ON CONFLICT(mode,day,minute) "
            L"DO UPDATE SET second=excluded.second,app=excluded.app,up=excluded.up,down=excluded.down,top=excluded.top "
            L"WHERE excluded.up+excluded.down > peak.up+peak.down");
        for (const auto& [k,p] : extra.peaks) {
            ok=q.q && q.set(1,k.mode) && q.set(2,k.day) && q.set(3,k.minute) && q.set(4,p.second) &&
                db->bindText(q.q,5,p.path.c_str(),-1,nullptr)==0 && q.set(6,p.upload) && q.set(7,p.download) &&
                q.set(8,p.top) && db->step(q.q)==101 && db->reset(q.q)==0;
            if (!ok) break;
        }
    }
    if (ok && !recent.empty()) {
        State::Query insert(*db, L"INSERT INTO recent_usage VALUES(?1,?2,?3,?4,?5,?6) ON CONFLICT(mode,day,minute,app) "
            L"DO UPDATE SET up=up+excluded.up,down=down+excluded.down");
        for (const auto& [key, apps] : recent) {
            for (const auto& [app, bytes] : apps) {
                ok = insert.q && insert.set(1,key.mode) && insert.set(2,key.day) && insert.set(3,key.minute) &&
                    db->bindText(insert.q,4,app.c_str(),int(app.size()*sizeof(wchar_t)),nullptr) == 0 &&
                    insert.set(5,I64(bytes.up)) && insert.set(6,I64(bytes.down)) &&
                    db->step(insert.q) == 101 && db->reset(insert.q) == 0;
                if (!ok) break;
            }
            if (!ok) break;
        }
    }
    if (ok && !minutes.empty()) {
        // Empty app marks a covered minute, including genuine zero traffic. A repeated
        // local minute (clock rollback) cannot be compared and invalidates its marker.
        State::Query insert(*db, L"INSERT INTO download_minute VALUES(?1,?2,?3,?4,?5) "
            L"ON CONFLICT(mode,day,app,minute) DO UPDATE SET down=CASE WHEN app='' THEN -1 ELSE down+excluded.down END");
        for (const auto& minute : minutes) {
            auto put = [&](const std::wstring& app, uint64_t down) {
                return insert.q && insert.set(1, minute.mode) && insert.set(2, minute.day) &&
                    db->bindText(insert.q, 3, app.c_str(), int(app.size()*sizeof(wchar_t)), nullptr) == 0 &&
                    insert.set(4, minute.minute) && insert.set(5, I64(down)) &&
                    db->step(insert.q) == 101 && db->reset(insert.q) == 0;
            };
            if (!(ok = put(L"", 0))) break;
            for (const auto& [app, down] : minute.downloads) if (!(ok = put(app, down))) break;
            if (!ok) break;
        }
    }
    if (ok && db->run("COMMIT")) {
        db->lastError.clear();
        return true;
    }
    // Capture SQLite error BEFORE reset/ROLLBACK clears connection error state.
    db->recordError(L"写入历史数据失败");
    if (q.q) db->reset(q.q);
    db->run("ROLLBACK");
    return false;
}

bool History::pruneMinutes(int firstDay,int recentFrom,int peaksFrom) {
    std::lock_guard<std::mutex> lock(db->mutex);
    auto prune = [&](const wchar_t* sql,int day) {
        State::Query q(*db,sql);
        return q.q && q.set(1, day) && db->step(q.q) == 101;
    };
    return prune(L"DELETE FROM download_minute WHERE mode IN (0,1) AND day<?1",firstDay) &&
        prune(L"DELETE FROM recent_usage WHERE mode IN (0,1) AND day<?1",recentFrom?recentFrom:firstDay) &&
        prune(L"DELETE FROM resource_minute WHERE day<?1",recentFrom?recentFrom:firstDay) &&
        prune(L"DELETE FROM peak WHERE mode IN (0,1) AND day<?1",peaksFrom?peaksFrom:firstDay);
}

DayComparison History::compareDownloads(int mode, int today, int yesterday, int until, bool matchedOnly) {
    DayComparison result{false, until, 0, {}};
    if (until < 1 || until > 1440 || today <= yesterday) return result;
    std::lock_guard<std::mutex> lock(db->mutex);
    if (!db->healthy) return result;
    const std::wstring common = L"WITH paired AS (SELECT minute FROM download_minute WHERE mode=?1 AND day IN (?2,?3) "
        L"AND app='' AND minute>=0 AND minute<?4 AND down=0 GROUP BY minute HAVING COUNT(*)=2) ";
    State::Query covered(*db, (common+L"SELECT COUNT(*) FROM paired").c_str());
    auto bindRange = [&](State::Query& q) {
        return q.q && q.set(1,mode) && q.set(2,today) && q.set(3,yesterday) && q.set(4,until);
    };
    if (!bindRange(covered) || db->step(covered.q) != 100) return result;
    result.matched=int(db->getInt(covered.q,0));
    if (!result.matched || (!matchedOnly && result.matched!=until)) return result;
    const auto sql = common+L"SELECT app,SUM(CASE WHEN day=?2 THEN down ELSE 0 END) AS a,"
        L"SUM(CASE WHEN day=?3 THEN down ELSE 0 END) AS b FROM download_minute WHERE mode=?1 "
        L"AND day IN (?2,?3) AND minute IN (SELECT minute FROM paired) AND app<>'' GROUP BY app COLLATE APP_PATH ORDER BY a-b DESC,app";
    State::Query rows(*db, sql.c_str());
    if (!bindRange(rows)) return result;
    int rc;
    while ((rc=db->step(rows.q)) == 100) {
        const auto a = db->getInt(rows.q,1), b = db->getInt(rows.q,2);
        if (a != b) result.apps.push_back({static_cast<const wchar_t*>(db->getText(rows.q,0)),a,b});
        result.delta += a-b; result.todayTotal+=a; result.yesterdayTotal+=b;
    }
    result.ready = rc == 101;
    return result;
}

bool History::prune(int before) {
    std::lock_guard<std::mutex> lock(db->mutex);
    if (!db->healthy) return false;
    // Use mode IN (0, 1) prefix so SQLite uses PRIMARY KEY(mode,day,hour,app) index seek.
    State::Query q(*db, L"DELETE FROM usage WHERE mode IN (0, 1) AND day < ?1");
    State::Query proxy(*db, L"DELETE FROM daily_proxy WHERE day < ?1");
    State::Query resources(*db,L"DELETE FROM resource_minute WHERE day<?1");
    State::Query origin(*db,L"DELETE FROM proxy_origin WHERE day<?1");
    if (resources.q && resources.set(1,before) && db->step(resources.q)==101 &&
        origin.q && origin.set(1,before) && db->step(origin.q)==101 && q.q && q.set(1, before) && db->step(q.q) == 101 &&
        proxy.q && proxy.set(1, before) && db->step(proxy.q) == 101) {
        db->lastError.clear();
        return true;
    }
    db->recordError(L"清理过期历史数据失败");
    return false;
}

std::vector<Usage> History::totals(int mode, int first, int last, int hour) {
    std::vector<Usage> out;
    std::lock_guard<std::mutex> lock(db->mutex);
    if (!db->healthy) return out;
    State::Query q(*db, L"SELECT app,SUM(up),SUM(down) FROM usage WHERE mode=?1 AND day BETWEEN ?2 AND ?3 AND (?4 < 0 OR hour=?4)"
        L" GROUP BY app COLLATE APP_PATH ORDER BY SUM(up)+SUM(down) DESC,app");
    if (!q.q || !q.set(1, mode) || !q.set(2, first) || !q.set(3, last) || !q.set(4, hour)) {
        db->recordError(L"查询历史应用汇总失败");
        return out;
    }
    int rc = 0;
    while ((rc = db->step(q.q)) == 100) {
        auto name = static_cast<const wchar_t*>(db->getText(q.q, 0));
        if (name) out.push_back({0, name, {uint64_t(db->getInt(q.q, 1)), uint64_t(db->getInt(q.q, 2))}});
    }
    if (rc != 101) db->recordError(L"查询历史应用汇总失败", rc);
    return out;
}

std::vector<Usage> History::sinceMinute(int mode, int first, int firstMinute, int last) {
    if (!firstMinute) return totals(mode, first, last);
    std::vector<Usage> out;
    std::lock_guard lock(db->mutex);
    if (!db->healthy) return out;
    // Whole hours come from the existing history. Only the leading, incomplete hour
    // needs minute detail; older versions did not retain that detail.
    const int firstWholeHour = (firstMinute + 59) / 60;
    State::Query q(*db, L"SELECT app,SUM(up),SUM(down) FROM ("
        L"SELECT app,up,down FROM usage WHERE mode=?1 AND day BETWEEN ?2 AND ?3 AND (day>?2 OR hour>=?4) "
        L"UNION ALL SELECT app,up,down FROM recent_usage WHERE mode=?1 AND day=?2 AND minute>=?5 AND minute<?6) GROUP BY app COLLATE APP_PATH");
    if (!q.q || !q.set(1,mode) || !q.set(2,first) || !q.set(3,last) || !q.set(4,firstWholeHour) ||
        !q.set(5,firstMinute) || !q.set(6,firstWholeHour*60)) {
        db->recordError(L"查询滚动用量失败");
        return out;
    }
    int rc;
    while ((rc = db->step(q.q)) == 100) {
        const auto* app = static_cast<const wchar_t*>(db->getText(q.q,0));
        if (app) out.push_back({0, app, {uint64_t(db->getInt(q.q,1)), uint64_t(db->getInt(q.q,2))}});
    }
    if (rc != 101) db->recordError(L"查询滚动用量失败", rc);
    return out;
}

std::vector<Usage> History::periods(int mode, int first, int last, bool hourly) {
    std::vector<Usage> out;
    std::lock_guard<std::mutex> lock(db->mutex);
    if (!db->healthy) return out;
    State::Query q(*db, hourly ? L"SELECT hour,SUM(up),SUM(down) FROM usage WHERE mode=?1 AND day BETWEEN ?2 AND ?3 GROUP BY hour ORDER BY hour" :
        L"SELECT day,SUM(up),SUM(down) FROM usage WHERE mode=?1 AND day BETWEEN ?2 AND ?3 GROUP BY day ORDER BY day");
    if (!q.q || !q.set(1, mode) || !q.set(2, first) || !q.set(3, last)) {
        db->recordError(L"查询历史时段汇总失败");
        return out;
    }
    int rc = 0;
    while ((rc = db->step(q.q)) == 100) {
        out.push_back({int(db->getInt(q.q, 0)), {}, {uint64_t(db->getInt(q.q, 1)), uint64_t(db->getInt(q.q, 2))}});
    }
    if (rc != 101) db->recordError(L"查询历史时段汇总失败", rc);
    return out;
}

std::vector<SlotUsage> History::hourlyPeriods(int mode, int first, int last) {
    std::vector<SlotUsage> out;
    std::lock_guard<std::mutex> lock(db->mutex);
    if (!db->healthy) return out;
    State::Query q(*db, L"SELECT day,hour,SUM(up),SUM(down) FROM usage WHERE mode=?1 AND day BETWEEN ?2 AND ?3"
        L" GROUP BY day,hour ORDER BY day,hour");
    if (!q.q || !q.set(1, mode) || !q.set(2, first) || !q.set(3, last)) {
        db->recordError(L"查询按小时历史汇总失败");
        return out;
    }
    int rc = 0;
    while ((rc = db->step(q.q)) == 100) {
        out.push_back({int(db->getInt(q.q, 0)), int(db->getInt(q.q, 1)), {},
            {uint64_t(db->getInt(q.q, 2)), uint64_t(db->getInt(q.q, 3))}});
    }
    if (rc != 101) db->recordError(L"查询按小时历史汇总失败", rc);
    return out;
}

std::vector<SlotUsage> History::appSeries(int mode, int first, int last, bool hourly, const std::wstring& exactPath, bool* success) {
    if (success) *success = false;
    std::vector<SlotUsage> out;
    std::lock_guard<std::mutex> lock(db->mutex);
    if (!db->healthy) return out;
    const std::wstring sql = std::wstring(hourly ? L"SELECT day,hour" : L"SELECT day,-1") +
        L",app,SUM(up),SUM(down) FROM usage WHERE mode=?1 AND day BETWEEN ?2 AND ?3" +
        (exactPath.empty() ? L"" : L" AND app=?4 COLLATE APP_PATH") +
        (hourly ? L" GROUP BY day,hour,app COLLATE APP_PATH ORDER BY day,hour,app" : L" GROUP BY day,app COLLATE APP_PATH ORDER BY day,app");
    State::Query q(*db, sql.c_str());
    if (!q.q || !q.set(1, mode) || !q.set(2, first) || !q.set(3, last) ||
        (!exactPath.empty() && db->bindText(q.q,4,exactPath.c_str(),-1,nullptr) != 0)) {
        db->recordError(L"查询应用历史序列失败");
        return out;
    }
    int rc = 0;
    while ((rc = db->step(q.q)) == 100) {
        auto name = static_cast<const wchar_t*>(db->getText(q.q, 2));
        if (name) {
            out.push_back({int(db->getInt(q.q, 0)), int(db->getInt(q.q, 1)), name,
                {uint64_t(db->getInt(q.q, 3)), uint64_t(db->getInt(q.q, 4))}});
        }
    }
    if (rc != 101) db->recordError(L"查询应用历史序列失败", rc);
    else if (success) *success = true;
    return out;
}

std::map<int,ProxyUsage> History::proxyDays(int first,int last) {
    std::map<int,ProxyUsage> out;
    std::lock_guard guard(db->mutex);
    State::Query q(*db,L"SELECT day,up,down,partial FROM daily_proxy WHERE day BETWEEN ?1 AND ?2");
    if (!q.q || !q.set(1,first) || !q.set(2,last)) return {};
    int rc;
    while ((rc=db->step(q.q))==100) out[int(db->getInt(q.q,0))]={{uint64_t(db->getInt(q.q,1)),uint64_t(db->getInt(q.q,2))},db->getInt(q.q,3)!=0};
    if (rc!=101) { db->recordError(L"读取套餐记录失败",rc); return {}; }
    return out;
}

std::map<Basis,Bytes> History::sources(int first,int last) {
    std::map<Basis,Bytes> out;
    std::lock_guard guard(db->mutex);
    State::Query q(*db,L"SELECT source,SUM(up),SUM(down) FROM proxy_origin WHERE day BETWEEN ?1 AND ?2 GROUP BY source");
    if (!q.q || !q.set(1,first) || !q.set(2,last)) return {};
    while (db->step(q.q)==100) out[Basis(db->getInt(q.q,0))]={uint64_t(db->getInt(q.q,1)),uint64_t(db->getInt(q.q,2))};
    return out;
}

std::vector<std::pair<int,Peak>> History::peaks(int mode,int first,int last,const std::wstring& path) {
    std::vector<std::pair<int,Peak>> out;
    std::lock_guard guard(db->mutex);
    State::Query q(*db,L"SELECT day,second,app,up,down,top FROM peak WHERE mode=?1 AND day BETWEEN ?2 AND ?3 "
        L"AND (?4='' OR app=?4 COLLATE APP_PATH) ORDER BY up+down DESC,day DESC,second DESC LIMIT 500");
    if (!q.q || !q.set(1,mode) || !q.set(2,first) || !q.set(3,last) || db->bindText(q.q,4,path.c_str(),-1,nullptr)!=0) return {};
    while (db->step(q.q)==100) {
        auto app=static_cast<const wchar_t*>(db->getText(q.q,2));
        if (app) out.emplace_back(int(db->getInt(q.q,0)),Peak{int(db->getInt(q.q,1)),app,uint64_t(db->getInt(q.q,3)),
            uint64_t(db->getInt(q.q,4)),uint64_t(db->getInt(q.q,5))});
    }
    return out;
}

std::vector<SlotUsage> History::minuteSeries(int mode,int day,const std::wstring& path) {
    std::vector<SlotUsage> out;
    std::lock_guard guard(db->mutex);
    State::Query q(*db,L"SELECT minute,SUM(up),SUM(down) FROM recent_usage WHERE mode=?1 AND day=?2 "
        L"AND (?3='' OR app=?3 COLLATE APP_PATH) GROUP BY minute ORDER BY minute");
    if (!q.q || !q.set(1,mode) || !q.set(2,day) || db->bindText(q.q,3,path.c_str(),-1,nullptr)!=0) return {};
    while (db->step(q.q)==100) out.push_back({day,int(db->getInt(q.q,0)),path,
        {uint64_t(db->getInt(q.q,1)),uint64_t(db->getInt(q.q,2))}});
    return out;
}

ResourceMinutes History::resourceMinutes(int first,int last,unsigned mask) {
    ResourceMinutes out;
    if (!mask) return out;
    std::lock_guard guard(db->mutex);
    State::Query q(*db,L"SELECT day,minute,kind,total,samples,peak FROM resource_minute "
        L"WHERE day BETWEEN ?1 AND ?2 AND ((1 << kind) & ?3) != 0 AND samples>0 ORDER BY day,minute,kind");
    if (!q.q || !q.set(1,first) || !q.set(2,last) || !q.set(3,mask)) return {};
    while (db->step(q.q)==100) {
        ResourceMinute key{int(db->getInt(q.q,0)),int(db->getInt(q.q,1)),int(db->getInt(q.q,2))};
        out[key]={uint64_t(db->getInt(q.q,3)),uint64_t(db->getInt(q.q,4)),int(db->getInt(q.q,5))};
    }
    return out;
}

void History::shrinkMemory() {
    std::lock_guard<std::mutex> lock(db->mutex);
    if (db->healthy) db->run("PRAGMA shrink_memory;");
}

bool History::checkpointAndMaintain() {
    std::lock_guard<std::mutex> lock(db->mutex);
    if (!db->healthy) return false;
    if (db->run("PRAGMA wal_checkpoint(TRUNCATE); PRAGMA incremental_vacuum(64); PRAGMA optimize;")) {
        db->lastError.clear();
        return true;
    }
    db->recordError(L"维护历史数据库失败");
    return false;
}
