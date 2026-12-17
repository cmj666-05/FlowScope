// Dashboard sampling. Each mode has its own deadline, reader and coverage state.
// Only immutable frames and small write batches cross thread boundaries.
    static void CALLBACK networkChanged(void* context, PMIB_IPINTERFACE_ROW, MIB_NOTIFICATION_TYPE) {
        auto* app=static_cast<Dashboard*>(context);
        app->networkDirty.store(true);
        app->collectWakeCv.notify_all();
    }

    void collectLoop(int m) {
        using namespace std::chrono;
        MinuteCoverage coverage;
        std::unique_ptr<Collector> reader;
        uint64_t applied=0, lastPoll=0, generation=0;
        auto next=steady_clock::now();
        for (;;) {
            {
                std::unique_lock lock(collectWakeLock);
                collectWakeCv.wait_until(lock,next,[&]{
                    if (stopping || pauseFlag || (!m && networkDirty) || generation!=collectionEpoch) return true;
                    std::lock_guard opts(optionsLock);
                    return applied!=optionsVersion;
                });
                if (stopping) return;
                if (pauseFlag) {
                    lock.unlock(); reader.reset(); lock.lock();
                    collectWakeCv.wait(lock,[&]{return stopping || !pauseFlag;});
                    if (stopping) return;
                }
            }
            const auto epoch=collectionEpoch.load();
            if (generation!=epoch || (!m && networkDirty.exchange(false))) {
                generation=epoch; lastPoll=0; coverage={}; reader.reset(); next=steady_clock::now();
            }
            CollectorOptions opts;
            bool optionsChanged=false;
            {
                std::lock_guard lock(optionsLock);
                if (!reader || applied!=optionsVersion) { opts=desiredOptions; applied=optionsVersion; optionsChanged=true; }
            }
            if (optionsChanged) {
                if (reader) reader->updateOptions(opts);
                else reader=std::make_unique<Collector>(m==1,opts);
                coverage={}; lastPoll=0; next=steady_clock::now();
            }
            unsigned gen;
            { std::lock_guard lock(frameLock); gen=clearSeq[m]; }
            const auto started=GetTickCount64();
            auto tick=reader->poll();
            const auto now=GetTickCount64();
            const double elapsed=tick.spanSeconds>=0.25 ? tick.spanSeconds :
                (lastPoll ? std::max(0.25,double(now-lastPoll)/1000.0) : kDefaultIntervalSec);
            lastPoll=now;
            next+=milliseconds(tick.live?interval:3000);
            if (next<=steady_clock::now()) next=steady_clock::now()+milliseconds(interval);
            if (pauseFlag || epoch!=collectionEpoch) continue;
            SYSTEMTIME utc{}, local{}; FILETIME ft{};
            GetSystemTime(&utc); SystemTimeToTzSpecificLocalTime(nullptr,&utc,&local); SystemTimeToFileTime(&utc,&ft);
            const int day=dayKey(local), minute=local.wHour*60+local.wMinute;
            auto closed=coverage.observe(day,minute,m,SelfUsageSampler::fileTimeToU64(ft)/10000,now,
                tick.live,tick.bytes,tick.coverageComplete);
            Peak peak{};
            if (!tick.bytes.empty() && tick.live) {
                Bytes sum{}; uint64_t high=0;
                for (const auto& [path,b]:tick.bytes) {
                    sum+=b;
                    if (b.total()>high) { high=b.total(); peak.path=path; }
                }
                peak.second=minute*60+local.wSecond;
                peak.upload=uint64_t(std::llround(sum.up/elapsed));
                peak.download=uint64_t(std::llround(sum.down/elapsed));
                peak.top=std::min(peak.rate(),uint64_t(std::llround(high/elapsed)));
            }
            queueUsage({day,local.wHour,m},tick,std::move(closed),minute,peak);
            {
                std::lock_guard lock(frameLock);
                if (inbox[m].size()>=64) inbox[m].erase(inbox[m].begin());
                inbox[m].push_back({std::move(tick),elapsed,gen,local,now,now-started});
            }
            if (hwnd && !uiUpdatePosted.exchange(true)) PostMessageW(hwnd,updated,0,0);
        }
    }
