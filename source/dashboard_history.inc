    // Details stay on the history page and share its date, source and application filters.
    int detailMode{}, detailOffset{}, detailCapacity{1};
    std::vector<std::array<std::wstring,5>> detailCells;
    std::vector<Bytes> detailSeries;
    std::wstring detailCaption,detailEmpty;
    // App drill-down is transient. Keep the original query, sort and period selection for Back.
    std::wstring usagePath, usageName;
    bool showingAppUsage() const { return detailMode == fs_history::appUsageDetail; }
    void openUsageRow(int index) {
        if (tab != 1 || detailMode || historyView || pageLoading || pageFailed ||
            index < 0 || index >= int(displayedApps.size())) return;
        const auto& path = displayedApps[size_t(index)].app;
        if (path.empty()) return;
        usagePath = path;
        const auto label = histDisplayNames.find(path);
        usageName = label == histDisplayNames.end() ? formatAppName(path) : label->second;
        selectDetail(fs_history::appUsageDetail);
    }
    void acceptAppUsage(const fs_history::Page& page, const fs_history::Request& r) {
        const int hour = r.drillHour;
        const bool oneDay = r.drillDay || r.scope.first == r.scope.last;
        const int day = r.drillDay ? r.drillDay : r.scope.first;
        auto append = [&](std::wstring label, Bytes value) {
            detailCells.push_back({std::move(label), units(value.total()), units(value.down), units(value.up),
                decimal(100. * value.down / std::max<uint64_t>(1, value.total())) + L"%"});
        };
        // A partial or expired minute history must never look like the full hourly total.
        const int start = hour < 0 ? 0 : hour * 60;
        const int count = hour < 0 ? 1440 : 60;
        Bytes sum{};
        for (const auto& m : page.minutes)
            if (m.day == day && m.hour >= start && m.hour < start + count) sum += m.bytes;
        const bool minutes = oneDay && sum.total() && sum.up == page.total.up && sum.down == page.total.down;
        detailCaption = usageName + (minutes ? L"  ·  分钟用量" : L"  ·  小时用量");
        detailEmpty = L"所选时段内该应用没有流量记录";
        if (minutes) {
            detailSeries.resize(count);
            for (const auto& m : page.minutes) {
                if (m.day != day || m.hour < start || m.hour >= start + count) continue;
                wchar_t time[16];
                swprintf(time, std::size(time), L"%02d:%02d", m.hour / 60, m.hour % 60);
                append(time, m.bytes);
                detailSeries[m.hour - start] = m.bytes;
            }
        } else {
            if (oneDay && page.total.total()) detailCaption += L"  ·  分钟记录不完整";
            for (const auto& period : page.periods) {
                if ((r.drillDay && period.day != day) || (hour >= 0 && period.hour != hour)) continue;
                append(oneDay ? hourRangeLabel(period.hour) : dateHourLabel(period.day, period.hour), period.bytes);
                detailSeries.push_back(period.bytes);
            }
        }
    }
    RECT detailPrev{}, detailNext{};
    RECT detailBar() const { return {16,contentTop()+142,enabledResources()?436:352,contentTop()+172}; }
    RECT detailMatch(int w) const { return {w-245,contentTop()+142,w-16,contentTop()+172}; }
    void selectDetail(int mode) {
        if (tab!=1) showMainWindow(1);
        if (mode==3) {
            historySpan=0; drillDay=0; drillHour=-1; historyQuery.clear(); exactHistoryPath.clear();
            suppressSearchChange=true; SetWindowTextW(searchBox,L""); suppressSearchChange=false;
            snapSegAnim(historyRangeGroup);
        }
        detailMode=mode; detailOffset=0; detailPrev=detailNext=RECT{};
        chartHoverBucket=chartHoverLegend=-1; setTooltipText(L"");
        SetFocus(hwnd); layout(); getHistory(false); InvalidateRect(hwnd,nullptr,FALSE);
    }
    void acceptDetail(const fs_history::Page& page,const fs_history::Request& r) {
        detailCells.clear(); detailSeries.clear(); detailCaption.clear(); detailEmpty.clear();
        if (!r.detail) return;
        if (page.needsApp) { detailEmpty=L"请缩小到一个应用，或清空搜索查看全部应用"; return; }
        if (r.detail==fs_history::resourceDetail) {
            detailCaption=L"整机资源占用  ·  每分钟平均值和峰值  ·  保留 7 天";
            detailEmpty=L"所选时段暂无有效采样";
            int previousDay=-1,previousMinute=-1;
            for (auto it=page.resources.rbegin();it!=page.resources.rend();++it) {
                const auto& [stamp,stats]=*it;
                if (r.drillHour>=0 && stamp.minute/60!=r.drillHour) continue;
                if (stamp.day!=previousDay || stamp.minute!=previousMinute) {
                    wchar_t tm[32];
                    swprintf(tm,std::size(tm),L"%02d-%02d  %02d:%02d",stamp.day/100%100,stamp.day%100,stamp.minute/60,stamp.minute%60);
                    detailCells.push_back({tm,L"—",L"—",L"—",L"—"});
                    previousDay=stamp.day; previousMinute=stamp.minute;
                }
                const int offset=stamp.kind==1 && (r.resourceMask&fs_metrics::cpu) ? 3 : 1;
                detailCells.back()[offset]=decimal(double(stats.sum)/stats.samples/100.,1)+L"%";
                detailCells.back()[offset+1]=decimal(stats.peak/100.,1)+L"%";
            }
        } else if (r.detail == fs_history::appUsageDetail) {
            acceptAppUsage(page, r);
        } else if (r.detail==1) {
            for (const auto& [date,p]:page.peaks) {
                wchar_t tm[48]; swprintf(tm,std::size(tm),L"%02d-%02d  %02d:%02d:%02d",date/100%100,date%100,p.second/3600,p.second/60%60,p.second%60);
                detailCells.push_back({tm,formatAppName(p.path),units(p.download,true),units(p.upload,true),decimal(100.*p.top/std::max<uint64_t>(1,p.rate()))+L"%"});
                detailSeries.push_back({p.upload,p.download});
            }
            detailCaption=L"每分钟最高总速率，按峰值降序显示前 500 项";
            detailEmpty=L"所选时段暂无峰值记录，峰值保留 30 天";
        } else if (r.detail==2) {
            detailSeries.resize(1440);
            for (auto& row:page.minutes) {
                const int minute=row.hour; if (minute<0 || minute>=1440) continue;
                wchar_t tm[24]; swprintf(tm,std::size(tm),L"%02d:%02d",minute/60,minute%60);
                detailCells.push_back({tm,units(row.bytes.total()),units(row.bytes.down),units(row.bytes.up),decimal(100.*row.bytes.down/std::max<uint64_t>(1,row.bytes.total()))+L"%"});
                detailSeries[minute]=row.bytes;
            }
            detailCaption=dateLabel(r.drillDay?r.drillDay:r.scope.last)+L"   ·   00:00 – 24:00   ·   空白时段可能没有采样";
            detailEmpty=L"当天暂无分钟记录，分钟数据保留 7 天";
        } else {
            const auto& cmp=dayComparison;
            std::vector<std::wstring> paths;
            for (const auto& row:cmp.apps) paths.push_back(row.app);
            const auto names=buildDisplayNameMap(paths);
            if (cmp.ready) for (const auto& row:cmp.apps)
                detailCells.push_back({names.at(row.app),units(double(row.yesterday)),units(double(row.today)),downloadDelta(row.today-row.yesterday),L""});
            detailCaption=L"共同覆盖 "+std::to_wstring(cmp.matched)+L" / "+std::to_wstring(cmp.until)+L" 分钟";
            if (cmp.ready) detailCaption+=L"    昨日 "+units(cmp.yesterdayTotal)+L"    今日 "+units(cmp.todayTotal)+L"    变化 "+downloadDelta(cmp.delta);
            detailEmpty=cmp.ready?L"各应用下载量均持平":L"今天和昨天的完整采样不足，暂时无法对比";
        }
    }
    void paintDetailNav(const Surface& s,int w) {
        const bool resources=detailMode==fs_history::resourceDetail;
        const int selected=resources ? 4 : showingAppUsage()?0:detailMode;
        if (enabledResources())
            drawChoices(s,detailBar(),{L"应用明细",L"历史峰值",L"分钟趋势",L"昨日对比",L"资源记录"},selected);
        else drawChoices(s,detailBar(),{L"应用明细",L"历史峰值",L"分钟趋势",L"昨日对比"},selected);
        const int x=detailBar().right+14;
        if (detailMode && w>=x+370) s.txt(pillFont,s.T().inkMuted,L"导出范围为流量汇总",x,contentTop()+142,w-x-250,30);
        if (resources) return;
        if (detailMode==3) drawChoices(s,detailMatch(w),{L"共同覆盖时段",L"要求完整覆盖"},prefs.insights.matched?0:1);
        else if (detailMode) {
            s.dot(float(w-145),float(contentTop()+157),3.5f,s.T().downColor);
            s.txt(metaFont,s.T().inkMuted,L"下载",w-134,contentTop()+142,44,30);
            s.dot(float(w-75),float(contentTop()+157),3.5f,s.T().upColor);
            s.txt(metaFont,s.T().inkMuted,L"上传",w-64,contentTop()+142,44,30);
        }
    }
    void paintDetail(const Surface& s,int w,int top,int bot) {
        const auto& t=s.T(); int x=32, width=w-64, height=bot-top;
        s.card(16,top,w-32,height,12.f);
        const int count=int(detailCells.size());
        const bool resources=detailMode==fs_history::resourceDetail;
        const bool graph=detailMode!=3 && !resources && count>0 && height>=215;
        const int graphH=graph?std::clamp(height/4,52,128):0;
        const int headY=top+42+graphH;
        detailCapacity=std::max(1,(bot-headY-34)/28);
        detailOffset=std::clamp(detailOffset,0,std::max(0,count-detailCapacity));
        const bool paged=count>detailCapacity;
        detailPrev=detailNext=RECT{};
        s.txt(boldFont,t.inkSecondary,detailCaption,x,top+6,width-(paged?195:0),26);
        if (paged) {
            const int end=std::min(detailOffset+detailCapacity,count);
            const auto page=std::to_wstring(detailOffset+1)+L" – "+std::to_wstring(end)+L"  /  "+std::to_wstring(count);
            s.txt(pillFont,t.inkMuted,page,w-224,top+6,114,26,DT_RIGHT);
            detailPrev={w-99,top+5,w-69,top+31}; detailNext={w-62,top+5,w-32,top+31};
            s.pill(titleFont,L"‹",w-99,top+5,30,26,t.softBg,t.borderCol,detailOffset?t.accentBlue:t.inkFaint);
            s.pill(titleFont,L"›",w-62,top+5,30,26,t.softBg,t.borderCol,end<count?t.accentBlue:t.inkFaint);
        }
        if (graph) {
            uint64_t peak=1; for (const auto& v:detailSeries) peak=std::max(peak,v.total());
            const int n=int(detailSeries.size()),y=top+33+graphH;
            s.line(x,y,x+width,y,t.dividerCol);
            const int slots=detailMode==1?std::max(14,n):n;
            if (detailMode==1 && n<11) {
                const auto b=detailSeries.front(); const int sx=x+width*n/slots+20;
                s.txt(metaFont,t.inkMuted,L"最高合计速率",sx,y-graphH/2-23,std::max(0,x+width-sx),20);
                s.txt(kpiFont,t.accentBlue,units(b.total(),true),sx,y-graphH/2,std::max(0,x+width-sx),27);
            }
            for (int i=0;i<n;++i) {
                const auto b=detailSeries[i]; if (!b.total()) continue;
                const int bx=x+i*width/slots,bw=std::max(1,x+(i+1)*width/slots-bx-(slots<60?6:1));
                const int h=int(std::ceil(double(b.total())*(graphH-4)/peak));
                const int dh=int(std::ceil(double(b.down)*(graphH-4)/peak));
                if (dh) s.fillAlpha(bx,y-dh,bw,dh,t.downColor,198);
                if (h>dh) s.fillAlpha(bx,y-h,bw,h-dh,t.upColor,190);
            }
        }
        const bool cmp=detailMode==3;
        std::array<const wchar_t*,5> headings=cmp?std::array{L"应用",L"昨日同段",L"今日同段",L"下载变化",L""}:
            std::array{L"时间",detailMode==1?L"主要应用":L"合计",L"下载",L"上传",detailMode==1?L"应用占比":L"下载占比"};
        std::array<int,6> edges{0,cmp?37:21,cmp?58:47,cmp?79:66,cmp?100:85,100};
        int columns=cmp?4:5;
        if (resources) {
            headings={L"时间",L"CPU 平均",L"CPU 峰值",L"GPU 平均",L"GPU 峰值"};
            if (enabledResources()!=(fs_metrics::cpu|fs_metrics::gpu)) {
                columns=3; edges={0,38,69,100,100,100};
                if (!prefs.insights.monitorCpu) { headings[1]=headings[3]; headings[2]=headings[4]; }
            } else edges={0,24,43,62,81,100};
        }
        s.fillAlpha(x-6,headY,width+12,27,t.tableHeadBg,180);
        for (int i=-1;i<std::min(detailCapacity,count-detailOffset);++i) {
            const int y=headY+(i+1)*28;
            if (i>=0 && i%2) s.fillAlpha(x-6,y,width+12,28,t.stripeBg,115);
            for (int j=0;j<columns;++j) {
                const auto text=i<0?std::wstring(headings[j]):detailCells[detailOffset+i][j];
                const int a=width*edges[j]/100,b=width*edges[j+1]/100;
                const bool left=j==0 || (j==1 && detailMode==1);
                auto color=i<0?t.inkMuted:t.inkPrimary;
                if (i>=0 && !cmp && !resources && (j==2 || j==3)) color=j==2?t.downColor:t.upColor;
                if (i>=0 && cmp && j==3) color=text.starts_with(L"+")?t.upColor:t.downColor;
                s.txt(i<0?pillFont:left?metaFont:monoFont,color,text,x+a+4,y,b-a-8,27,left?DT_LEFT:DT_RIGHT);
            }
        }
        if (!count) s.txt(metaFont,t.inkMuted,detailEmpty,x,headY+30,width,std::max(26,bot-headY-40),DT_CENTER);
    }
    void scrollDetail(int by) {
        detailOffset=std::clamp(detailOffset+by,0,std::max(0,int(detailCells.size())-detailCapacity));
        InvalidateRect(hwnd,nullptr,FALSE);
    }
    bool detailHit(POINT pt) const {
        if (pageLoading || pageFailed) return false;
        const auto bar=detailBar(),match=detailMatch(clientLogicalWidth());
        return PtInRect(&bar,pt) || (detailMode==3 && PtInRect(&match,pt)) ||
            (detailMode && (PtInRect(&detailPrev,pt) || PtInRect(&detailNext,pt)));
    }
    bool clickDetail(POINT pt) {
        if (!detailHit(pt)) return false;
        auto bar=detailBar(),match=detailMatch(clientLogicalWidth());
        if (PtInRect(&bar,pt)) {
            const int item=choiceAt(bar,pt,enabledResources()?5:4);
            selectDetail(item==4?fs_history::resourceDetail:item);
        }
        else if (detailMode==3 && PtInRect(&match,pt)) {
            if (prefs.insights.matched!=(choiceAt(match,pt,2)==0)) toolCommand(matchedId);
        } else scrollDetail(PtInRect(&detailPrev,pt)?-detailCapacity:detailCapacity);
        return true;
    }
