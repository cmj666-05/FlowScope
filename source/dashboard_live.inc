    std::wstring focusPath, comparePath;
    LiveTimeline timelines[2];
    std::unordered_set<std::wstring> expanded;
    struct Diagnostics { uint64_t latency{}, worst{}, missed{}, losses{}, timeouts{}, polls{}; } diagnostics[2];
    ULONGLONG bootTime{GetTickCount64()}, lastBurst[2]{};
    std::map<std::pair<int,std::wstring>,int> alertedApps;
    struct Frozen { Bytes live[2],today[2],range; double seconds[2]; ProxyUsage proxy; } frozen{};
    int divider{-1},dragStart{},dragNeighbor{};
    std::array<int,5> dragWidths{};
    RECT plotTitle{}, plotWindow{}, planRect{}, infoRect{};
    const insights::Rule* rule(const std::wstring& app) const {
        const auto& rules=prefs.insights.rules;
        auto it=rules.find(lower(app)); return it==rules.end()?nullptr:&it->second;
    }
    bool pinnedPath(const std::wstring& path) const { auto r=rule(path); return r && r->pinned; }
    std::wstring groupKey(const std::wstring& app) const {
        if (auto r=rule(app);r && !r->group.empty()) return r->group==L"-"?L"":r->group;
        if (!prefs.insights.autoGroup || app==unknown) return {};
        const auto full=lower(app), stem=lower(formatAppName(app));
        auto inside=[&](const wchar_t* part){ return full.find(part)!=std::wstring::npos; };
        if (inside(L"\\steam\\") && (stem==L"steam" || stem==L"steamwebhelper" || stem==L"steamservice")) return L"Steam";
        if (inside(L"\\microsoft\\edge\\") && stem==L"msedge") return L"Microsoft Edge";
        if (inside(L"\\google\\chrome\\") && (stem==L"chrome" || stem==L"chrome_proxy")) return L"Google Chrome";
        if (inside(L"\\microsoft onedrive\\") && (stem==L"onedrive" || stem==L"onedrivestandaloneupdater")) return L"OneDrive";
        // Only merge versioned installs with the same parent and executable. Shared WebView hosts stay independent.
        if (stem==L"msedgewebview2" || stem==L"svchost") return {};
        std::wstring folder=fsutil::parentDirectory(full);
        auto suffix=appName(folder);
        if (suffix.starts_with(L"app-")) suffix.erase(0,4);
        if (!suffix.empty() && iswdigit(suffix[0]) && suffix.find(L'.')!=std::wstring::npos &&
            suffix.find_first_not_of(L".0123456789")==std::wstring::npos)
            return L"\x1e"+fsutil::parentDirectory(folder)+L"\\"+stem;
        return {};
    }
    struct RowLabel {
        std::wstring path, display, folded, foldedPath, group, foldedGroup;
        bool pinned{};
    };
    std::vector<RowLabel> rowLabels;
    std::map<std::wstring,insights::Rule> labelRules;
    bool labelAutoGroup{};
    void refreshRowLabels(const Tally& apps) {
        const auto& options=prefs.insights;
        // A name can change when another executable with the same basename
        // appears. Validate the full key set, even when the size is unchanged.
        if (rowLabels.size()==apps.size() && labelAutoGroup==options.autoGroup && labelRules==options.rules &&
            std::equal(rowLabels.begin(),rowLabels.end(),apps.begin(),
                [](const RowLabel& label,const auto& entry){ return label.path==entry.first; })) return;
        std::vector<std::wstring> paths;
        paths.reserve(apps.size());
        for (const auto& [path,_]:apps) paths.push_back(path);
        auto names=buildDisplayNameMap(paths);
        rowLabels.clear();
        rowLabels.reserve(paths.size());
        for (const auto& path:paths) {
            auto name=std::move(names.at(path));
            const auto* r=rule(path);
            const bool pinned=r && r->pinned;
            if (r && !r->alias.empty()) name=r->alias;
            if (pinned) name=L"★ "+name;
            auto group=groupKey(path);
            rowLabels.push_back({path,name,lower(name),lower(path),group,lower(group),pinned});
        }
        labelAutoGroup=options.autoGroup;
        labelRules=options.rules;
    }
    using RowGroups=std::map<std::wstring,std::vector<Row>>;
    void groupRows(RowGroups& sets, std::vector<Row>& output) {
        for (auto& [name,rows]:sets) {
            const auto* r=rows.size()==1 ? rule(rows.front().path) : nullptr;
            if (rows.size()==1 && (!r || r->group.empty())) {
                output.push_back(std::move(rows.front())); continue;
            }
            auto title=name.front()==L'\x1e'?formatAppName(rows.front().path):name;
            Row parent{L"\x1f"+name,(expanded.contains(name)?L"▾  ":L"▸  ")+title+L"  ("+std::to_wstring(rows.size())+L")",lower(title),{}, {}};
            for (const auto& r:rows) { parent.total+=r.total; parent.now+=r.now; parent.pinned|=r.pinned; }
            output.push_back(std::move(parent));
        }
        auto less=[&](const Row& a,const Row& b){
            if (a.pinned!=b.pinned) return a.pinned;
            if (sortCol==0 && a.nameLower!=b.nameLower) return sortDesc?a.nameLower>b.nameLower:a.nameLower<b.nameLower;
            auto amount=[&](const Row& r){return sortCol==1?r.now.total():sortCol==2?r.total.up:sortCol==3?r.total.down:r.total.total();};
            if (amount(a)!=amount(b)) return (sortCol==0 || sortDesc)?amount(a)>amount(b):amount(a)<amount(b);
            if (a.total.total()!=b.total.total()) return a.total.total()>b.total.total();
            return std::tie(a.nameLower,a.path)<std::tie(b.nameLower,b.path);
        };
        if (!std::is_sorted(output.begin(),output.end(),less)) std::sort(output.begin(),output.end(),less);
        realtimeRows.clear();
        int parents=0;
        for (auto& r:output) {
            if (prefs.insights.compact && parents++>=5) break;
            auto group=r.path.starts_with(L'\x1f')?r.path.substr(1):std::wstring{};
            realtimeRows.push_back(std::move(r));
            if (!group.empty() && expanded.contains(group) && !prefs.insights.compact) {
                auto& members=sets.at(group); std::sort(members.begin(),members.end(),less);
                for (auto& child:members) { child.name=L"    "+child.name; realtimeRows.push_back(std::move(child)); }
            }
        }
    }
    void selectTrend(const std::wstring& app,bool compare=false) {
        if (app.starts_with(L'\x1f')) {
            auto name=app.substr(1);
            if (!expanded.erase(name)) expanded.insert(name);
            rebuildRealtimeRows(); invalidateRealtimeTable(); return;
        }
        if (compare && !focusPath.empty() && compareAppPath(focusPath,app)!=0) comparePath=app;
        else { focusPath=app; comparePath.clear(); }
        pinnedSample=-1; shownCurveMode=-1; hoverSlot=-1;
        ++rateHistorySeq[int(globalMode)]; InvalidateRect(hwnd,nullptr,FALSE);
    }
    int dividerAt(POINT pt) const {
        if (tab!=0 || pt.y<rtTableRect.top || pt.y>rtListRect.top) return -1;
        for (int i=0;i<4;++i) if (rtColRects[i].right>rtColRects[i].left && std::abs(pt.x-rtColRects[i].right)<=5) {
            for (int j=i+1;j<=4;++j) if (rtColRects[j].right>rtColRects[j].left) return i;
        }
        return -1;
    }
    void beginResize(int i,int x) {
        divider=i; dragStart=x; dragNeighbor=i+1;
        for (int j=0;j<5;++j) dragWidths[j]=rtColRects[j].right-rtColRects[j].left;
        while (dragNeighbor<4 && !dragWidths[dragNeighbor]) ++dragNeighbor;
        SetCapture(hwnd);
    }
    void resizeColumns(int x) {
        auto& widths=prefs.insights.widths;
        for (int j=0;j<5;++j) if (dragWidths[j]) widths[j]=dragWidths[j];
        auto change=std::clamp(x-dragStart,(divider==0?130:86)-dragWidths[divider],dragWidths[dragNeighbor]-86);
        widths[divider]+=change; widths[dragNeighbor]-=change; invalidateRealtimeTable();
    }
    void changePause() {
        paused=!paused;
        if (paused) {
            for (int m=0;m<2;++m) { frozen.live[m]=liveBytes[m]; frozen.today[m]=todayTotals[m]; frozen.seconds[m]=lastSeconds[m]; }
            frozen.proxy=todayProxy; frozen.range=rangeTotal;
        } else { pinnedSample=-1; shownCurveMode=-1; rebuildRealtimeRows(); }
        InvalidateRect(pauseBtn,nullptr,FALSE); InvalidateRect(hwnd,nullptr,FALSE);
    }
    void stopOrResume() {
        if (paused) changePause();
        {
            std::lock_guard lock(collectWakeLock);
            pauseFlag=!pauseFlag.load();
            const auto at=etwUtcNowMs();
            for (int m=0;m<2;++m) {
                if (pauseFlag && !stopAt[m]) stopAt[m]=at;
                ++collectionEpoch[m];
            }
        }
        {
            std::lock_guard lock(frameLock);
            for (int m=0;m<2;++m) { ++clearSeq[m]; inbox[m].clear(); }
        }
        collectWakeCv.notify_all();
        for (int m=0;m<2;++m) {
            liveBytes[m]={}; livePerApp[m].clear(); modeLive[m]=false;
            modeStatus[m]=!m && !prefs.proxyEnabled?L"代理流量已关闭":pauseFlag?L"采集已停止 · 不再记账":connecting;
        }
        syncResourceMonitor();
        syncOverlay();
        if (auto stop=GetDlgItem(hwnd,stopId)) InvalidateRect(stop,nullptr,FALSE);
        rebuildRealtimeRows(); updateTrayTooltip(); InvalidateRect(hwnd,nullptr,FALSE);
    }
