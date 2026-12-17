    static void mergeTallyBounded(Tally& dst, const Tally& src) {
        for (const auto& [app, bytes] : src) {
            if (bytes.total() == 0) continue;
            auto it = dst.find(app);
            if (it != dst.end()) {
                it->second += bytes;
            } else if (dst.size() < kMaxPendingAppsPerBucket) {
                dst.emplace(app, bytes);
            } else {
                dst[unknown] += bytes;
            }
        }
    }

    static void mergePendingBounded(Batches& dst, const Batches& src) {
        for (const auto& [bucket, tally] : src) {
            mergeTallyBounded(dst[bucket], tally);
        }
        while (dst.size() > kMaxPendingBuckets) {
            dst.erase(dst.begin());
        }
    }

    void queueUsage(Bucket bucket, const Tally& bytes, Bytes external, Basis basis,
                    std::optional<DownloadMinute> minute, int minuteOfDay, const Peak& peak) {
        if (bytes.empty() && !minute && !external.total()) return;
        std::lock_guard lock(pendingLock);
        if (!bytes.empty()) {
            mergeTallyBounded(pending[bucket], bytes);
            mergeTallyBounded(unshownUsage[{bucket.day,minuteOfDay,bucket.mode}], bytes);
            if (minuteOfDay >= 0) {
                const MinuteBucket key{bucket.day, minuteOfDay, bucket.mode};
                pendingExtra.record(key,peak);
                if (pendingExtra.peaks.size()>5760) pendingExtra.peaks.erase(pendingExtra.peaks.begin());
                mergeTallyBounded(pendingRecent[key], bytes);
                if (collectingSuffix) mergeTallyBounded(snapshotSuffix[key], bytes);
                while (pendingRecent.size() > 5760) pendingRecent.erase(pendingRecent.begin());
            }
            while (pending.size() > kMaxPendingBuckets) pending.erase(pending.begin());
        }
        if (bucket.mode == 0 && (!bytes.empty() || external.total())) {
            // Also record a measured zero, distinct from pre-upgrade missing proxy history.
            pendingExtra.sources[{bucket.day,basis}] += external;
            pendingProxy[bucket.day] += external;
            unshownProxy[bucket.day] += external;
            unshownSources[{bucket.day,basis}] += external;
            if (collectingSuffix) snapshotProxySuffix[bucket.day] += external;
        }
        if (minute) pendingMinutes.push_back(std::move(*minute));
    }

    RangeKey monitorWindow(int day) const {
        RangeKey key{int(globalMode), day, 0, day, prefs.retention};
        if (monitorRange == 1) {
            FILETIME now{};
            GetSystemTimeAsFileTime(&now);
            ULARGE_INTEGER start{};
            start.LowPart = now.dwLowDateTime; start.HighPart = now.dwHighDateTime;
            start.QuadPart -= 24ULL * 60 * 60 * 10000000;
            FILETIME ft{start.LowPart, start.HighPart};
            SYSTEMTIME utc{}, local{};
            FileTimeToSystemTime(&ft, &utc);
            SystemTimeToTzSpecificLocalTime(nullptr, &utc, &local);
            key.first = dayKey(local);
            key.minute = local.wHour * 60 + local.wMinute;
        } else if (monitorRange == 2) key.first = localDay(-6);
        else if (monitorRange == 3) key.first = localDay(-29);
        else if (monitorRange == 4) key.first = 0;
        if (monitorRange && prefs.retention > 0) {
            const int oldest = localDay(1 - prefs.retention);
            if (key.first < oldest) { key.first = oldest; key.minute = 0; }
        }
        return key;
    }

    static bool includesMinute(const RangeKey& key, int mode, int day, int minute) {
        return mode == key.mode && day <= key.last && (day > key.first || (day == key.first && minute >= key.minute));
    }

    static UsageSnapshot readUsageSnapshot(History& store, const UsageRequest& req, const Batches& batch,
                                    const MinuteBatches& recent, const ProxyByDay& proxy) {
        UsageSnapshot base;
        if (store.ready()) {
            for (int m = 0; m < 2; ++m)
                for (const auto& row : store.totals(m,req.day,req.day)) base.addToday(m,row.app,row.bytes);
            base.proxy = store.dailyProxy(req.day);
            base.previous=store.proxyDays(req.day-20000,req.day-1);
            const auto methods=store.sources(req.day,req.day);
            for (const auto& [source,b]:methods) {
                if (source==Basis::api) base.hasApi=true;
                else base.hasEstimate=true;
            }
            if (methods.empty() && base.proxy.bytes.total()) base.proxy.partial=true;
            if (req.range) {
                const auto& k = *req.range;
                for (const auto& row : store.sinceMinute(k.mode,k.first,k.minute,k.last)) base.addRange(row.app,row.bytes);
            }
        }
        for (const auto& [key,b]:proxy) if (key<req.day) base.previous[key].bytes+=b;
        if (auto i = proxy.find(req.day); i != proxy.end()) base.proxy.bytes += i->second;
        for (const auto& [b, apps] : batch) {
            for (const auto& [app, bytes] : apps) {
                if (b.day == req.day) base.addToday(b.mode,app,bytes);
                if (req.range && includesMinute(*req.range,b.mode,b.day,b.hour*60)) base.addRange(app,bytes);
            }
        }
        if (req.range && req.range->minute % 60) {
            const auto& k = *req.range;
            for (const auto& [b, apps] : recent) {
                if (b.day == k.first && b.mode == k.mode && b.minute / 60 == k.minute / 60 && b.minute >= k.minute)
                    for (const auto& [app,bytes] : apps) base.addRange(app,bytes);
            }
        }
        return base;
    }

    bool refreshDailyUsage(int day) {
        const std::optional<RangeKey> range = monitorRange ? std::optional{monitorWindow(day)} : std::nullopt;
        const bool newDay = displayedDay != day;
        const bool reload = loadedRange != range;
        std::lock_guard lock(pendingLock);
        if (newDay || reload) {
            if (newDay) {
                displayedDay = day; todayProxy = {}; hasEstimate=hasApi=planLoaded=false;
                for (int m = 0; m < 2; ++m) { todayApps[m].clear(); todayTotals[m] = {}; livePerApp[m].clear(); liveBytes[m] = {}; }
            }
            loadedRange = range; rangeApps.clear(); rangeTotal = {};
            collectingSuffix = false; snapshotSuffix.clear(); snapshotProxySuffix.clear(); usageReply.reset();
            usageRequest = UsageRequest{++usageGeneration, day, range};
            persistCv.notify_one();
        }
        const bool ready = usageReply.has_value();
        if (ready) {
            auto& base = *usageReply;
            for (const auto& [b, apps] : snapshotSuffix) for (const auto& [app, bytes] : apps) {
                if (b.day == day) base.addToday(b.mode, app, bytes);
                if (range && includesMinute(*range,b.mode,b.day,b.minute)) base.addRange(app,bytes);
            }
            if (auto it = snapshotProxySuffix.find(day); it != snapshotProxySuffix.end()) base.proxy.bytes += it->second;
            for (const auto& [date,b] : snapshotProxySuffix) if (date<day) base.previous[date].bytes+=b;
            for (int m=0; m<2; ++m) { todayApps[m] = std::move(base.today[m]); todayTotals[m] = base.totals[m]; }
            planLoaded=true; previousDays=std::move(base.previous);
            hasEstimate|=base.hasEstimate; hasApi|=base.hasApi;
            todayProxy = base.proxy; rangeApps = std::move(base.range); rangeTotal = base.rangeTotal;
            usageReply.reset(); collectingSuffix = false; snapshotSuffix.clear(); snapshotProxySuffix.clear();
        } else {
            for (const auto& [b, apps] : unshownUsage) for (const auto& [app, bytes] : apps) {
                if (b.day == day) { todayApps[b.mode][app] += bytes; todayTotals[b.mode] += bytes; }
                if (range && includesMinute(*range,b.mode,b.day,b.minute)) { rangeApps[app] += bytes; rangeTotal += bytes; }
            }
            for (const auto& [date,b] : unshownProxy) {
                if (date == day) todayProxy.bytes += b;
                else if (date < day) previousDays[date].bytes += b;
            }
        }
        for (const auto& [key,b] : unshownSources) if (key.first == day && b.total()) {
            if (key.second == Basis::api) hasApi=true;
            else hasEstimate=true;
        }
        unshownSources.clear();
        const bool changed = newDay || reload || ready || !unshownUsage.empty() || !unshownProxy.empty();
        unshownUsage.clear(); unshownProxy.clear();
        return changed;
    }

    void checkLocalDay() {
        const int day = localDay();
        if (displayedDay == day && (!monitorRange || loadedRange == monitorWindow(day))) return;
        if (!refreshDailyUsage(day)) return;
        rebuildRealtimeRows();
        updateTrayTooltip();
        if (hwnd && IsWindowVisible(hwnd)) InvalidateRect(hwnd, nullptr, FALSE);
        if (popup && IsWindowVisible(popup)) InvalidateRect(popup, nullptr, FALSE);
    }

    void requestSampleFlush() {
        {
            std::lock_guard lock(pendingLock);
            persistFlushRequested=true;
        }
        persistCv.notify_one();
    }

    void requestPersistFlush(bool pruneAlso = false) {
        {
            std::lock_guard<std::mutex> lock(pendingLock);
            persistFlushRequested = true;
            if (pruneAlso) persistPruneRequested = true;
            persistRetention = prefs.retention;
            persistDiagLog = prefs.enableDiagLog;
        }
        persistCv.notify_one();
    }



    void persistLoop() {
        History store(directory + L"\\history.db");
        {
            std::lock_guard lock(pageMutex);
            writerReady = store.ready();
        }
        pageWake.notify_one();
        int lastMaintDay = 0;
        bool loggedNotReady = false;
        bool prevDiskError = false;

        auto notifyUi = [&]() {
            if (hwnd && !persistNotifyPosted.exchange(true)) {
                PostMessageW(hwnd, persistDoneEvent, 0, 0);
            }
        };

        for (;;) {
            Batches batch;
            MinuteBatches recent;
            ProxyByDay proxy;
            ExtraBatch extra;
            std::vector<DownloadMinute> minutes;
            std::optional<UsageRequest> loadUsage;
            bool doPrune = false;
            bool doShrink = false;
            int retention = 90;
            bool diagEnabled = false;
            bool isStopping = false;

            {
                std::unique_lock<std::mutex> lk(pendingLock);
                persistCv.wait_for(lk, std::chrono::seconds(5), [&]() {
                    return stoppingPersist.load(std::memory_order_acquire) ||
                           persistFlushRequested || persistPruneRequested || persistShrinkRequested || usageRequest.has_value();
                });
                if (usageRequest) {
                    loadUsage.swap(usageRequest);
                    collectingSuffix = true; snapshotSuffix.clear(); snapshotProxySuffix.clear();
                }
                isStopping = stoppingPersist.load(std::memory_order_acquire);
                doPrune = persistPruneRequested;
                doShrink = persistShrinkRequested && dbDirtySinceShrink;
                persistFlushRequested = false;
                persistPruneRequested = false;
                persistShrinkRequested = false;
                retention = persistRetention;
                diagEnabled = persistDiagLog;
                if (!pending.empty()) batch.swap(pending);
                minutes.swap(pendingMinutes);
                recent.swap(pendingRecent);
                proxy.swap(pendingProxy);
                std::swap(extra,pendingExtra);
            }

            if (loadUsage && !isStopping) {
                auto snapshot = readUsageSnapshot(store, *loadUsage, batch, recent, proxy);
                std::lock_guard lock(pendingLock);
                if (loadUsage->id == usageGeneration) {
                    usageReply = std::move(snapshot);
                    if (hwnd) PostMessageW(hwnd, usageReadyEvent, 0, 0);
                }
            }

            auto retryMinutes = [&]() { // pendingLock held by caller
                for (const auto& [b, apps] : recent) mergeTallyBounded(pendingRecent[b], apps);
                while (pendingRecent.size() > 5760) pendingRecent.erase(pendingRecent.begin());
                pendingExtra.merge(extra);
                while (pendingExtra.peaks.size()>5760) pendingExtra.peaks.erase(pendingExtra.peaks.begin());
                for (const auto& [day, bytes] : proxy) pendingProxy[day] += bytes;
                minutes.insert(minutes.end(), std::make_move_iterator(pendingMinutes.begin()), std::make_move_iterator(pendingMinutes.end()));
                if (minutes.size() > 5760) minutes.erase(minutes.begin(), minutes.end() - 5760);
                pendingMinutes = std::move(minutes);
            };

            bool curDiskError = false;
            if (store.ready()) {
                loggedNotReady = false;
                if (!batch.empty() || !minutes.empty() || !proxy.empty() || !extra.resources.empty()) {
                    if (store.write(batch, minutes, proxy, recent, extra)) {
                        historyRevision.fetch_add(1, std::memory_order_release);
                        std::lock_guard<std::mutex> lk(pendingLock);
                        dbDirtySinceShrink = true;
                        diskError = false;
                        diskErrorDetail.clear();
                    } else {
                        const auto err = store.lastError();
                        appendDiagLog(directory, diagEnabled, L"[history] write failed: " + err);
                        std::lock_guard<std::mutex> lk(pendingLock);
                        diskError = true;
                        diskErrorDetail = err;
                        curDiskError = true;
                        mergePendingBounded(pending, batch);
                        retryMinutes();
                    }
                }
                const int today = localDay();
                if ((today != lastMaintDay || doPrune) && retention > 0) {
                    if (!store.prune(localDay(-retention + 1))) {
                        appendDiagLog(directory, diagEnabled, L"[history] prune failed: " + store.lastError());
                    } else if (doPrune && today == lastMaintDay) {
                        historyRevision.fetch_add(1, std::memory_order_release);
                    }
                }
                if (today != lastMaintDay) {
                    store.pruneMinutes(localDay(-1),localDay(-6),localDay(-29));
                    historyRevision.fetch_add(1, std::memory_order_release);
                    store.checkpointAndMaintain();
                    lastMaintDay = today;
                }
                if (doShrink && !isStopping) {
                    store.shrinkMemory();
                    std::lock_guard<std::mutex> lk(pendingLock);
                    dbDirtySinceShrink = false;
                }
                if (isStopping) {
                    store.checkpointAndMaintain();
                }
            } else {
                curDiskError = true;
                const auto err = store.lastError();
                if (!loggedNotReady) {
                    appendDiagLog(directory, diagEnabled, L"[history] db unavailable: " + err);
                    loggedNotReady = true;
                }
                std::lock_guard<std::mutex> lk(pendingLock);
                diskError = true;
                diskErrorDetail = err;
                if (!batch.empty()) mergePendingBounded(pending, batch);
                retryMinutes();
            }

            if (curDiskError != prevDiskError || !batch.empty()) {
                prevDiskError = curDiskError;
                if (!isStopping) notifyUi();
            }
            if (isStopping) break;
        }
    }
