    insights::Plan currentPlan(const insights::Options& opts) const {
        const auto cycle=insights::billingCycle(displayedDay,opts);
        uint64_t raw=todayProxy.bytes.total(), recent=0;
        const int week=insights::dayNumber(std::chrono::sys_days{insights::date(displayedDay)}-std::chrono::days{7});
        int observed=0;
        for (auto it=previousDays.lower_bound(std::min(week,cycle.first));it!=previousDays.end();++it) {
            if (it->first>=cycle.first) raw+=it->second.bytes.total();
            if (it->first>=week && !it->second.partial) { recent+=it->second.bytes.total(); ++observed; }
        }
        return insights::plan(displayedDay,opts,raw,recent,observed);
    }
    static std::wstring decimal(double n,int places=1) {
        wchar_t buf[64]{}; swprintf(buf,std::size(buf),L"%.*f",places,n); return buf;
    }
    static std::wstring gb(uint64_t n) { return decimal(n/1e9,2)+L" GB"; }
    std::wstring planLabel() const {
        if (!prefs.insights.limit) return {};
        if (!planLoaded) return L"正在读取套餐用量…";
        auto p=currentPlan(prefs.insights);
        auto text=L"代理套餐  "+gb(p.used)+L" / "+gb(prefs.insights.limit)+L"   ·   "+decimal(p.used*100./prefs.insights.limit)+
            L"%   ·   剩余 "+gb(p.left)+L"   ·   "+std::to_wstring(p.cycle.daysLeft)+L" 天后重置   ·   日均可用 "+gb(p.allowance);
        if (p.average) text+=L"   ·   预计可用 "+decimal(double(p.left)/p.average)+L" 天";
        if (todayProxy.partial || (prefs.retention>0 && localDay(1-prefs.retention)>p.cycle.first)) text+=L" · 数据不全";
        return text;
    }
    void notify(const std::wstring& title,const std::wstring& body) {
        NOTIFYICONDATAW n{}; n.cbSize=sizeof(n); n.hWnd=hwnd; n.uID=1;
        n.uFlags=NIF_INFO; n.dwInfoFlags=NIIF_INFO|NIIF_RESPECT_QUIET_TIME;
        wcsncpy(n.szInfoTitle,title.c_str(),std::size(n.szInfoTitle)-1);
        wcsncpy(n.szInfo,body.c_str(),std::size(n.szInfo)-1);
        Shell_NotifyIconW(NIM_MODIFY,&n);
    }
    void checkAlerts(int m) {
        auto& o=prefs.insights;
        if (!m && o.quotaNotify && o.limit && planLoaded) {
            auto p=currentPlan(o);
            if (o.alertCycle!=p.cycle.first) { o.alertCycle=p.cycle.first; o.alerted=0; }
            if (p.threshold>o.alerted) {
                o.alerted=p.threshold;
                notify(L"代理套餐已用到 "+std::to_wstring(p.threshold)+L"%",planLabel());
                saveSettings();
            }
        }
        const auto now=GetTickCount64();
        if (o.burstMiB && liveBytes[m].total()/lastSeconds[m]>=o.burstMiB*1048576. &&
            (!lastBurst[m] || now-lastBurst[m]>=300000)) {
            const auto top=topAppsByUsage(livePerApp[m],1);
            if (!top.empty()) notify(m?L"全局速率提醒":L"代理速率提醒",formatAppName(top.front().first)+L" 占用最高 · 当前合计 "+units(liveBytes[m].total()/lastSeconds[m],true));
            lastBurst[m]=now;
        }
        for (const auto& [path,r]:o.rules) if (r.dailyMiB) {
            auto it=todayApps[m].find(path);
            if (it!=todayApps[m].end() && it->second.total()>=uint64_t(r.dailyMiB)*1048576 && alertedApps[{m,path}]!=displayedDay) {
                alertedApps[{m,path}]=displayedDay;
                notify(m?L"全局应用用量提醒":L"代理应用用量提醒",(r.alias.empty()?formatAppName(path):r.alias)+L" 今日已使用 "+units(it->second.total()));
            }
        }
    }
    static void option(HMENU menu,UINT id,const wchar_t* label,bool checked=false) {
        AppendMenuW(menu,MF_STRING|(checked?MF_CHECKED:0),id,label);
    }
    UINT openMenu(HMENU menu) {
        POINT p{}; GetCursorPos(&p); SetForegroundWindow(hwnd);
        auto id=TrackPopupMenu(menu,TPM_LEFTALIGN|TPM_RIGHTBUTTON|TPM_RETURNCMD,p.x,p.y,0,hwnd,nullptr);
        DestroyMenu(menu); return UINT(id);
    }
    void showColumns() {
        HMENU menu=CreatePopupMenu(); const wchar_t* labels[]={L"实时速率",L"上传",L"下载",L"合计"};
        for (int i=1;i<=4;++i) option(menu,1000+i,labels[i-1],!(prefs.insights.hidden&(1u<<i)));
        option(menu,resetColsId,L"恢复默认列宽和可见性");
        auto id=openMenu(menu); if (!id) return;
        if (id==resetColsId) { prefs.insights.hidden=0; prefs.insights.widths=insights::Options{}.widths; }
        else if (id>=1001 && id<=1004) prefs.insights.hidden^=1u<<(id-1000);
        saveSettings(); invalidateRealtimeTable();
    }
    void toolCommand(UINT id) {
        auto& o=prefs.insights;
        switch(id) {
        case toolsGlassId: onCommand(glassModeId,BN_CLICKED); return;
        case stopId: stopOrResume(); return;
        case diagId: showDiagnostics(); return;
        case planId: openSettings(4); return;
        case peaksId: selectDetail(1); return;
        case minuteId: selectDetail(2); return;
        case ctxMinutesId: openAppHistory(ctxPath,tab==1?historyMode():int(globalMode)); selectDetail(2); return;
        case ctxRuleId: if (!ctxPath.empty() && ctxPath!=unknown) editRule(ctxPath); return;
        case ctxPinId: { auto& r=o.rules[lower(ctxPath)]; r.pinned=!r.pinned; break; }
        case ctxCompareId: selectTrend(ctxPath,true); return;
        case unselectId: selectTrend({}); return;
        case window1Id: case window5Id: case window30Id: o.windowMinutes=id==window1Id?1:id==window5Id?5:30; break;
        case unit0Id: case unit1Id: case unit2Id: speedUnit=o.speedUnit=int(id-unit0Id); break;
        case colsId: showColumns(); return;
        case matchedId: o.matched=!o.matched; if (tab==1) getHistory(); break;
        case traySpeedId: o.traySpeed=!o.traySpeed; break;
        case taskbarId: o.taskbar=!o.taskbar; break;
        case overlayId: o.floating=!o.floating; break;
        case autoHideId: o.hideFullscreen=!o.hideFullscreen; break;
        case groupsId: o.autoGroup=!o.autoGroup; break;
        case compactId: o.compact=!o.compact; rtScrollPx=rtTargetScrollPx=0; break;
        default: return;
        }
        saveSettings();
        if (tab==2) RedrawWindow(hwnd,nullptr,nullptr,RDW_INVALIDATE|RDW_ALLCHILDREN);
        pinnedSample=-1; shownCurveMode=-1; ++rateHistorySeq[int(globalMode)];
        if (id==taskbarId || id==overlayId || id==autoHideId || (id>=unit0Id && id<=unit2Id)) syncOverlay();
        lastTrayTooltip.clear(); updateTrayTooltip(); rebuildRealtimeRows(); InvalidateRect(hwnd,nullptr,FALSE);
    }
