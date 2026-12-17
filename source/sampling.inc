// Dashboard sampling. Each mode has its own deadline, reader and coverage state.
// Only immutable frames and small write batches cross thread boundaries.
    static void CALLBACK networkChanged(void* context, PMIB_IPINTERFACE_ROW, MIB_NOTIFICATION_TYPE) {
        auto* app=static_cast<Dashboard*>(context);
        app->networkDirty.store(true);
        app->collectWakeCv.notify_all();
    }

    void applyProxySetting() {
        const bool enabled = prefs.proxyEnabled;
        {
            std::lock_guard lock(collectWakeLock);
            if (proxyEnabled && !enabled && !stopAt[0]) stopAt[0]=etwUtcNowMs();
            proxyEnabled = enabled;
            ++collectionEpoch[0];
            networkDirty = false;
        }
        {
            std::lock_guard lock(frameLock);
            ++clearSeq[0];
            inbox[0].clear();
        }
        collectWakeCv.notify_all();
        if (enabled) {
            if (!changeHandle) NotifyIpInterfaceChange(AF_UNSPEC,&Dashboard::networkChanged,this,FALSE,&changeHandle);
            if (!proxyThread_.joinable()) proxyThread_=std::thread(&Dashboard::collectLoop,this,0);
        } else if (changeHandle) {
            CancelMibChangeNotify2(changeHandle);
            changeHandle=nullptr;
        }
        liveBytes[0]={}; livePerApp[0].clear(); modeLive[0]=false;
        currentSource[0]=Basis::none;
        modeStatus[0]=!enabled ? L"代理流量已关闭" : pauseFlag ? L"采集已停止 · 不再记账" : connecting;
    }

    void recordSample(int mode, const Tick& tick, double elapsed, uint64_t now,
                      MinuteCoverage& coverage, uint64_t pollUtcMs) {
        auto record = [&](uint64_t utcMs, const Tally& bytes, Bytes external) {
            const auto stamp=utcMs*10000;
            FILETIME ft{DWORD(stamp),DWORD(stamp>>32)};
            SYSTEMTIME utc{}, local{};
            if (!FileTimeToSystemTime(&ft,&utc) || !SystemTimeToTzSpecificLocalTime(nullptr,&utc,&local)) return;
            const int day=dayKey(local), minute=local.wHour*60+local.wMinute;
            auto closed=coverage.observe(day,minute,mode,utcMs,now,tick.live,bytes,tick.coverageComplete);
            Peak peak{};
            Bytes sum{};
            if (tick.live && !bytes.empty()) {
                uint64_t high=0;
                for (const auto& [path,b]:bytes) {
                    sum+=b;
                    if (b.total()>high) { high=b.total(); peak.path=path; }
                }
                peak.second=minute*60+local.wSecond;
                peak.upload=uint64_t(std::llround(sum.up/elapsed));
                peak.download=uint64_t(std::llround(sum.down/elapsed));
                peak.top=std::min(peak.rate(),uint64_t(std::llround(high/elapsed)));
            }
            if (!mode && tick.etw.throughMs) external=sum;
            queueUsage({day,local.wHour,mode},bytes,external,tick.basis,std::move(closed),minute,peak);
        };
        if (!tick.etw.throughMs) {
            record(pollUtcMs,tick.bytes,tick.external);
            return;
        }
        for (const auto& part:tick.etw.minutes) record(part.utcMs,part.bytes,{});
        // Close covered minutes even if the new minute has no traffic yet.
        record(tick.etw.throughMs,{},{});
    }

    void collectLoop(int m) {
        using namespace std::chrono;
        MinuteCoverage coverage;
        std::unique_ptr<Collector> reader;
        uint64_t applied=0, lastPoll=0, generation=0;
        auto next=steady_clock::now();
        auto enabled=[&]{return !pauseFlag && (m || proxyEnabled);};
        auto notify=[&]{
            if (hwnd && !uiUpdatePosted.exchange(true)) PostMessageW(hwnd,updated,0,0);
        };
        auto saveTail=[&](Tick tail) {
            if (tail.etw.throughMs) {
                recordSample(m,tail,std::max(0.25,tail.spanSeconds),GetTickCount64(),coverage,tail.etw.throughMs);
                coverage={};
                requestSampleFlush();
                notify();
            }
        };
        for (;;) {
            {
                std::unique_lock lock(collectWakeLock);
                if (!reader) collectWakeCv.wait(lock,[&]{ return stopping || enabled(); });
                else collectWakeCv.wait_until(lock,next,[&]{
                    if (stopping || !enabled() || (!m && networkDirty) || generation!=collectionEpoch[m]) return true;
                    std::lock_guard opts(optionsLock);
                    return applied!=optionsVersion;
                });
                const bool quit=stopping;
                if (quit || !enabled() || generation!=collectionEpoch[m] || (!m && networkDirty)) {
                    const bool closeSession=quit || pauseFlag;
                    const auto end=stopAt[m] ? stopAt[m] : etwUtcNowMs();
                    stopAt[m]=0;
                    generation=collectionEpoch[m];
                    if (!m) networkDirty.exchange(false);
                    lock.unlock();
                    if (reader) {
                        saveTail(reader->finish(end,closeSession));
                        reader.reset();
                    }
                    if (quit) return;
                    coverage={}; lastPoll=0; next=steady_clock::now();
                    continue;
                }
            }
            CollectorOptions opts;
            bool optionsChanged=false;
            {
                std::lock_guard lock(optionsLock);
                if (!reader || applied!=optionsVersion) { opts=desiredOptions; applied=optionsVersion; optionsChanged=true; }
            }
            if (optionsChanged) {
                if (reader) {
                    reader->updateOptions(opts);
                    saveTail(reader->takeTail());
                } else reader=std::make_unique<Collector>(m==1,opts);
                coverage={}; lastPoll=0; next=steady_clock::now();
            }
            unsigned gen;
            { std::lock_guard lock(frameLock); gen=clearSeq[m]; }
            const auto started=GetTickCount64();
            auto tick=reader->poll();
            saveTail(reader->takeTail());
            const auto now=GetTickCount64();
            const double elapsed=tick.spanSeconds>=0.25 ? tick.spanSeconds :
                (lastPoll ? std::max(0.25,double(now-lastPoll)/1000.0) : kDefaultIntervalSec);
            lastPoll=now;
            next+=milliseconds(tick.live?interval:3000);
            if (next<=steady_clock::now()) next=steady_clock::now()+milliseconds(interval);
            const bool obsolete=!enabled() || generation!=collectionEpoch[m];
            if (obsolete && !tick.etw.throughMs) continue;
            SYSTEMTIME utc{},local{}; FILETIME ft{};
            GetSystemTime(&utc); SystemTimeToTzSpecificLocalTime(nullptr,&utc,&local); SystemTimeToFileTime(&utc,&ft);
            recordSample(m,tick,elapsed,now,coverage,SelfUsageSampler::fileTimeToU64(ft)/10000);
            if (obsolete) { notify(); continue; }
            tick.etw={};
            {
                std::lock_guard lock(frameLock);
                if (generation!=collectionEpoch[m]) continue;
                if (inbox[m].size()>=64) inbox[m].erase(inbox[m].begin());
                inbox[m].push_back({std::move(tick),elapsed,gen,local,now,now-started});
            }
            notify();
        }
    }
