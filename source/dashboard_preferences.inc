    // One layout model drives painting, native edit placement and mouse hit testing.
    int settingsPage{}, hoverSection{-1};
    enum : int { notifyQuotaId=601, savePlanId, saveBurstId, unitChoiceId, sortChoiceId, columnsChoiceId, resetLayoutId, proxyEnabledId, monitorCpuId, monitorGpuId };
    std::array<HWND,6> planEdits{};
    std::vector<HWND> preferenceControls;
    inline static constexpr const wchar_t* sections[]{L"常规设置",L"外观与显示",L"应用排行",L"采集设置",L"流量套餐",L"通知与提醒",L"任务栏与悬浮窗",L"软件更新"};
    struct PrefRow { const wchar_t* name; const wchar_t* help; int control; };
    std::vector<PrefRow> preferenceRows(int page) const {
        switch (page) {
        case 0: return {{L"开机自动启动",L"登录 Windows 后自动运行 FlowScope",autostartId},
            {L"静默启动",L"启动后直接收进托盘",silentId},
            {L"请求管理员权限",L"启动时请求权限，以便采集全局流量",adminId},
            {L"关闭时收进托盘",L"保留后台采集，右键托盘图标可退出程序",closeId},
            {L"历史保留时间",L"控制按小时及按天保存的用量记录",retentionId}};
        case 1: return {{L"界面主题",L"浅色、深色或跟随系统",themeComboId},
            {L"液态玻璃",L"启用半透明卡片和实时背景模糊",glassModeId},
            {L"高帧率图层缓存",L"重用已绘制的图层，最小化时自动释放",highPerfCacheId},
            {L"网速单位",L"自动模式使用 KiB/s 和 MiB/s",unitChoiceId}};
        case 2: return {{L"紧凑模式",L"只显示前五项，固定的应用优先",compactId},
            {L"合并同一应用",L"自动识别版本目录，可右键单独调整分组",groupsId},
            {L"默认排序",L"按名称升序，其他指标降序",sortChoiceId},
            {L"显示列",L"可在排行榜表头拖动调整列宽",columnsChoiceId},
            {L"恢复表格布局",L"重置列宽并显示所有列",resetLayoutId}};
        case 3: return {{L"排除本机回环流量",L"仅影响 Windows 全局采集",loopbackId},
            {L"启用诊断日志",L"将运行信息保存在 flowscope.log",diagLogId},
            {L"采集状态",L"检查采样耗时、异常次数和来源占比",diagId},
            {L"后台采集",L"停止会中断记账，首页暂停只会冻结画面",stopId}};
        case 4: return {{L"流量额度 (GB)",L"填 0 关闭套餐统计，1 GB = 10⁹ 字节",2201},
            {L"每月重置日",L"1 – 31，短月份按月末重置",2202},
            {L"自定义周期 (天)",L"1 – 365，填 0 沿用每月重置日",2203},
            {L"周期起算日",L"仅自定义周期生效，格式为 YYYYMMDD",2204},
            {L"本期已用校准 (GB)",L"按服务商数据校准，留空保持现有记录",2205}};
        case 5: return {{L"套餐用量提醒",L"本期额度达到 80%、90% 和 100% 时提醒",notifyQuotaId},
            {L"速率提醒 (MiB/s)",L"上传与下载合计达到阈值时提醒，填 0 关闭",2206},
            {L"应用用量提醒",L"在实时排行中右键应用，选择应用规则并填写每日上限",0}};
        case 6: return {{L"任务栏窗口",L"在通知区旁显示网速和资源占用",taskbarId},
            {L"主悬浮窗",L"可拖动，双击打开主窗口",overlayId},
            {L"托盘网速",L"上排显示下载，下排显示上传",traySpeedId},
            {L"全屏时隐藏主悬浮窗",L"退出全屏后自动恢复显示",autoHideId},
            {L"CPU 监控",L"显示整机 CPU 占用并按分钟记录，最多保留 7 天",monitorCpuId},
            {L"GPU 监控",L"显示最忙的 GPU 引擎占用并按分钟记录，最多保留 7 天",monitorGpuId}};
        default: return {};
        }
    }
    static int settingsRail(int w) { return std::clamp(w/5,166,212); }
    static int choiceAt(RECT r,POINT p,int count) {
        return std::clamp(int((p.x-r.left)*count/std::max<LONG>(1,r.right-r.left)),0,count-1);
    }
    void drawChoices(const Surface& s,RECT rc,std::initializer_list<const wchar_t*> labels,int active,unsigned mask=0) const {
        const auto& t=s.T(); const int w=rc.right-rc.left,h=rc.bottom-rc.top,count=int(labels.size());
        s.capsuleTrack(float(rc.left),float(rc.top),float(w),float(h));
        int i=0;
        for (auto label:labels) {
            const int x=rc.left+w*i/count, end=rc.left+w*(i+1)/count;
            const bool selected=active==i || (mask&(1u<<i));
            if (selected) s.round(float(x+3),float(rc.top+3),float(end-x-6),float(h-6),t.cardBg,t.accentTintBorder,(h-6)*.5f,238,1.f,145);
            s.txt(h<28?pillFont:boldFont,selected?t.accentBlue:t.inkSecondary,label,x+1,rc.top,end-x-2,h,DT_CENTER);
            ++i;
        }
    }
    void createPreferences() {
        for (int i=0;i<6;++i) {
            HWND edit=planEdits[i]=makeEdit(2201+i,true);
            SendMessageW(edit,EM_SETLIMITTEXT,20,0);
            if (i!=0 && i!=4) SetWindowLongPtrW(edit,GWL_STYLE,GetWindowLongPtrW(edit,GWL_STYLE)|ES_NUMBER);
            SendMessageW(edit,WM_SETFONT,WPARAM(metaFont),FALSE);
        }
        auto& o=prefs.insights;
        SetDlgItemTextW(hwnd,2201,decimal(o.limit/1e9,3).c_str());
        SetDlgItemInt(hwnd,2202,o.resetDay,FALSE); SetDlgItemInt(hwnd,2203,o.cycleDays,FALSE);
        SetDlgItemInt(hwnd,2204,o.anchor?o.anchor:localDay(),FALSE); SetDlgItemInt(hwnd,2206,o.burstMiB,FALSE);
        for (int id:{int(traySpeedId),int(taskbarId),int(overlayId),int(autoHideId),int(compactId),int(groupsId),int(notifyQuotaId),int(proxyEnabledId),int(monitorCpuId),int(monitorGpuId)})
            preferenceControls.push_back(makeBtn(L"",id));
        preferenceControls.push_back(makeBtn(L"保存套餐",savePlanId));
        preferenceControls.push_back(makeBtn(L"保存阈值",saveBurstId));
        preferenceControls.push_back(makeBtn(L"采集详情",diagId));
        preferenceControls.push_back(makeBtn(L"停止采集",stopId));
        preferenceControls.push_back(makeBtn(L"恢复默认",resetLayoutId));
    }
    std::optional<bool> toggleValue(int id) const {
        const auto& o=prefs.insights;
        switch (id) {
        case traySpeedId:return o.traySpeed;
        case monitorCpuId:return o.monitorCpu;
        case monitorGpuId:return o.monitorGpu;
        case taskbarId:return o.taskbar;
        case overlayId:return o.floating;
        case autoHideId:return o.hideFullscreen;
        case compactId:return o.compact;
        case groupsId:return o.autoGroup;
        case proxyEnabledId:return prefs.proxyEnabled;
        case notifyQuotaId:return o.quotaNotify;
        default:return {};
        }
    }
    void openSettings(int page) {
        settingsPage=page; hoverSection=-1; updateErrorRect={};
        if (tab!=2 || !IsWindowVisible(hwnd)) showMainWindow(2);
        else { SetFocus(hwnd); layout(); RedrawWindow(hwnd,nullptr,nullptr,RDW_INVALIDATE|RDW_ALLCHILDREN); }
    }
    void showPreferences(bool settings) {
        const int page=settings?settingsPage:-1;
        auto show=[](HWND c,bool v){if (c && ((GetWindowLongPtrW(c,GWL_STYLE)&WS_VISIBLE)!=0)!=v) ShowWindow(c,v?SW_SHOWNA:SW_HIDE);};
        for (auto c:{autostartBtn,silentBtn,adminBtn,closeBtn,retentionCombo}) show(c,page==0);
        for (auto c:{glassModeBtn,highPerfCacheBtn,themeCombo}) show(c,page==1);
        for (auto c:{loopbackBtn,diagLogBtn,clashEndpointBox,clashSecretBox,saveClashBtn,resetClashBtn}) show(c,page==3);
        for (int i=0;i<6;++i) show(planEdits[i],page==(i==5?5:4));
        for (auto c:preferenceControls) {
            int id=GetDlgCtrlID(c);
            const int owner=(id==diagId || id==stopId || id==proxyEnabledId)?3:id==savePlanId?4:(id==saveBurstId||id==notifyQuotaId)?5:
                (id==compactId||id==groupsId||id==resetLayoutId)?2:6;
            show(c,page==owner);
        }
    }
    struct PrefLayout {
        int top,bottom,x,right,step,rowH,y,split;
        int center(int n) const { return y+n*rowH+rowH/2; }
        RECT choice(int id,int n) const {
            const int w=id==sortChoiceId?285:id==columnsChoiceId?240:208;
            return {right-w,center(n)-15,right,center(n)+15};
        }
    };
    PrefLayout prefLayout(int w,int h) const {
        const int top=contentTop(),bottom=h-footerHeight()-10;
        const int step=std::clamp((bottom-top-48)/8,32,46);
        const int split=bottom-(settingsPage==3?148:0);
        constexpr int rowCounts[]={5,4,5,4,5,3,6,1};
        const int n=rowCounts[settingsPage];
        const int y=top+57;
        const int rowH=std::clamp((split-y-((settingsPage==4 || settingsPage==5)?54:14))/n,34,77);
        return {top,bottom,16+settingsRail(w)+32,w-36,step,rowH,y,split};
    }
    PrefLayout currentPrefsLayout() const {
        RECT rc{};GetClientRect(hwnd,&rc);return prefLayout(logical(rc.right),logical(rc.bottom));
    }
    template<class Place> void layoutPreferences(int w,int h,Place place) {
        const auto l=prefLayout(w,h); int i=0;
        for (auto& row:preferenceRows(settingsPage)) {
            const int id=row.control,cy=l.center(i++); if (!id || (id>=unitChoiceId && id<=columnsChoiceId)) continue;
            HWND c=GetDlgItem(hwnd,id);
            if (id==retentionId || id==themeComboId) place(c,l.right-144,cy-13,144,166);
            else if (id>=2201 && id<=2206) place(c,l.right-136,cy-9,128,18);
            else if (id==diagId || id==stopId || id==resetLayoutId) place(c,l.right-94,cy-14,94,28);
            else place(c,l.right-42,cy-11,42,22);
        }
        if (settingsPage==3) {
            const int y=l.split+10;
            place(GetDlgItem(hwnd,proxyEnabledId),l.right-42,y+8,42,22);
            place(clashEndpointBox,l.x+94,y+43,l.right-l.x-102,18);
            place(clashSecretBox,l.x+94,y+75,l.right-l.x-102,18);
            place(saveClashBtn,l.right-84,y+103,84,26); place(resetClashBtn,l.right-176,y+103,84,26);
        }
        if (settingsPage==4 || settingsPage==5) place(GetDlgItem(hwnd,settingsPage==4?savePlanId:saveBurstId),l.right-96,l.bottom-44,96,30);
    }
    int sidebarItem(POINT p) const {
        if (p.x<22 || p.x>=10+settingsRail(clientLogicalWidth())) return -1;
        auto l=currentPrefsLayout(); int dy=p.y-l.top-39;
        return dy>=0 && dy<8*l.step?dy/l.step:-1;
    }
    int choiceHit(POINT p,int* index=nullptr) const {
        if (settingsPage!=1 && settingsPage!=2) return 0;
        auto l=currentPrefsLayout(); int i=0;
        for (const auto& row:preferenceRows(settingsPage)) {
            int id=row.control; RECT rc=l.choice(id,i++);
            if (id<unitChoiceId || id>columnsChoiceId || !PtInRect(&rc,p)) continue;
            if (index) *index=choiceAt(rc,p,id==unitChoiceId?3:id==sortChoiceId?5:4);
            return id;
        }
        return 0;
    }
    bool preferenceHit(POINT p) const { return sidebarItem(p)>=0 || choiceHit(p); }
    void hoverPreferences(POINT p) {
        const int i=sidebarItem(p); if (i==hoverSection) return;
        hoverSection=i; auto l=currentPrefsLayout(); invalidateLogicalRect({16,l.top,l.x-32,l.bottom},2);
    }
    bool clickPreference(POINT p) {
        int page=sidebarItem(p);
        if (page>=0) { if (page!=settingsPage) openSettings(page); return true; }
        int idx=0; int id=choiceHit(p,&idx); if (!id) return false;
        if (id==unitChoiceId) {toolCommand(unit0Id+idx); return true;}
        auto& o=prefs.insights;
        if (id==sortChoiceId) {sortCol=o.defaultSort=idx; sortDesc=idx!=0;}
        if (id==columnsChoiceId) o.hidden^=1u<<(idx+1);
        saveSettings(); rebuildRealtimeRows(); InvalidateRect(hwnd,nullptr,FALSE); return true;
    }
    bool preferenceCommand(WORD id,WORD code) {
        if (code!=BN_CLICKED) return false;
        auto& o=prefs.insights;
        if (id==savePlanId || id==saveBurstId) { savePlanFields(id==saveBurstId); return true; }
        if (id==monitorCpuId || id==monitorGpuId) {
            bool& selected = id==monitorCpuId ? o.monitorCpu : o.monitorGpu;
            selected=!selected;
            if (saveSettings(false,false,selected?L"已开启监控，可在历史统计中查看资源记录":L"已停用监控，保留已有记录")) {
                syncResourceMonitor();
                syncOverlay();
                if (detailMode==fs_history::resourceDetail) detailMode=0;
            } else selected=!selected;
            RedrawWindow(hwnd,nullptr,nullptr,RDW_INVALIDATE|RDW_ALLCHILDREN);
            return true;
        }
        if (id==proxyEnabledId) {
            prefs.proxyEnabled=!prefs.proxyEnabled;
            if (saveSettings(false,false,prefs.proxyEnabled?L"已开启代理流量":L"已关闭代理流量，保留历史记录")) {
                applyProxySetting();
                if (!prefs.proxyEnabled && !globalMode) onCommand(windowsId,BN_CLICKED);
                snapSegAnim(1);
                releaseRtStaticCache();
                updateTrayTooltip();
            } else prefs.proxyEnabled=!prefs.proxyEnabled;
            RedrawWindow(hwnd,nullptr,nullptr,RDW_INVALIDATE|RDW_ALLCHILDREN);
            return true;
        }
        if (id==notifyQuotaId) o.quotaNotify=!o.quotaNotify;
        else if (id==resetLayoutId) { o.hidden=0; o.widths=insights::Options{}.widths; }
        else return false;
        saveSettings(); RedrawWindow(hwnd,nullptr,nullptr,RDW_INVALIDATE|RDW_ALLCHILDREN); return true;
    }
    void paintRatePreference(const Surface& s, const PrefLayout& l, const PrefRow& row, int cy) const {
        const auto& t = s.T();
        const bool tray = row.control == traySpeedId;
        const bool bar = row.control == taskbarId;
        const bool preview = l.right - l.x >= 510 && l.rowH >= (tray ? 48 : bar ? 42 : ratePanelH+4);
        const int end = l.right - 60;
        const int textX = l.x + 45;
        const int textW = (preview ? end - ratePanelW - 8 : end) - textX;
        const bool hint = l.rowH >= 46;
        const COLORREF ink = bar ? t.accentBlue : tray ? t.inkSecondary : t.downColor;
        s.round(float(l.x), float(cy - 17), 34.f, 34.f, ink, ink, 10.f, t.isDark ? 42 : 22, 0.f, 0);
        s.txt(railFont, ink, bar ? L"\uE737" : tray ? L"\uE9D2" : L"\uE7F4", l.x, cy-17, 34, 34, DT_CENTER);
        s.txt(titleFont, t.inkPrimary, row.name, textX, cy-(hint?20:11), textW, 22);
        if (hint) s.txt(metaFont, t.inkMuted, row.help, textX, cy+2, textW, 19);
        if (!preview) return;
        if (tray) {
            // Use the actual notification icon pixels, at twice the usual size.
            auto sample = ratePixels(12. * 1024 * 1024, 648. * 1024);
            Gdiplus::Bitmap icon(32,32,32*4,PixelFormat32bppPARGB,
                reinterpret_cast<BYTE*>(sample.data()));
            const int x = end - ratePanelW;
            s.round(float(x), float(cy-21), ratePanelW, 42.f, t.softBg, t.borderCol, 12.f);
            if (s.gfx) s.gfx->DrawImage(&icon, s.px(x+12), s.px(cy-16), s.px(32), s.px(32));
            s.txt(boldFont,t.inkSecondary,L"下载",x+56,cy-19,36,19);
            s.txt(boldFont,t.inkSecondary,L"上传",x+56,cy,36,19);
            s.txt(monoFont,t.inkPrimary,L"12 MiB/s",x+94,cy-19,ratePanelW-110,19,DT_RIGHT);
            s.txt(monoFont,t.inkPrimary,L"648 KiB/s",x+94,cy,ratePanelW-110,19,DT_RIGHT);
        } else {
            const RateReadings demo{units(648.*1024,true),units(12.*1024*1024,true),13,58,26,enabledResources()};
            if (bar) drawBarPanel(s,end-(ratePanelW+taskWidth(demo.mask))/2,cy-barH/2,demo,boldFont,pillFont);
            else drawRatePanel(s,end-ratePanelW,cy-ratePanelH/2,demo,numFont,boldFont,pillFont);
        }
    }
    void paintPreferences(const Surface& s,int w,int h) {
        const auto& t=s.T(); const auto l=prefLayout(w,h);
        const int rail=settingsRail(w), width=l.right-l.x;
        s.card(16,l.top,rail,l.bottom-l.top,13.f);
        s.txt(boldFont,t.inkMuted,L"偏好设置",35,l.top+10,rail-36,22);
        const wchar_t* glyphs[]={L"\uE713",L"\uE790",L"\uE9D2",L"\uE968",L"\uE8C7",L"\uEA8F",L"\uE7F4",L"\uE895"};
        for (int i=0;i<8;++i) {
            int y=l.top+39+l.step*i;
            const bool current=i==settingsPage;
            if (current || hoverSection==i) s.round(24.f,float(y+2),float(rail-16),float(l.step-4),current?t.accentTint:t.hoverBg,t.accentTintBorder,9.f,224,0.f,0);
            if (current) s.round(24.f,float(y+l.step/2-9),3.f,18.f,t.accentBlue,t.accentBlue,1.5f,255,0.f,0);
            s.txt(railFont,current?t.accentBlue:t.inkMuted,glyphs[i],33,y,24,l.step,DT_CENTER);
            s.txt(current?titleFont:metaFont,current?t.accentBlue:t.inkSecondary,sections[i],65,y,rail-60,l.step);
        }
        if (settingsPage==7) return;
        s.card(l.x-20,l.top,width+40,l.split-l.top,13.f);
        s.txt(brandFont,t.inkPrimary,sections[settingsPage],l.x,l.top+13,width-170,30);
        if (settingsPage == 6 && width >= 510 && l.rowH >= 42)
            s.txt(metaFont, t.inkMuted, L"样式预览", l.right-60-ratePanelW, l.top+13, ratePanelW, 30, DT_CENTER);
        if (settingsPage==4) {
            const auto o=currentPlan(prefs.insights);
            const auto label=!prefs.insights.limit?std::wstring(L"未设置额度"):L"本期已用  "+gb(o.used)+L"   /   "+gb(prefs.insights.limit);
            s.txt(metaFont,t.accentBlue,label,l.x+140,l.top+13,width-140,30,DT_RIGHT);
        }
        s.line(l.x,l.y-2,l.right,l.y-2,t.dividerCol);
        int i=0;
        for (const auto& row:preferenceRows(settingsPage)) {
            const int n=i++,cy=l.center(n),id=row.control;
            const bool choice=id>=unitChoiceId && id<=columnsChoiceId;
            int limit=choice?int(l.choice(id,n).left)-l.x-12:width-(id?160:0);
            if (n) s.line(l.x,cy-l.rowH/2,l.right,cy-l.rowH/2,t.dividerCol);
            if (id == traySpeedId || id == taskbarId || id == overlayId) {
                paintRatePreference(s, l, row, cy);
                continue;
            }
            const bool hint=l.rowH>=43 || !id;
            s.txt(titleFont,t.inkPrimary,row.name,l.x,cy-(hint?20:11),limit,22);
            if (hint) s.txt(metaFont,t.inkMuted,row.help,l.x,cy+2,limit,19);
            if (id==unitChoiceId) drawChoices(s,l.choice(id,n),{L"自动",L"MB/s",L"Mbps"},prefs.insights.speedUnit);
            if (id==sortChoiceId) drawChoices(s,l.choice(id,n),{L"应用",L"速率",L"上传",L"下载",L"合计"},prefs.insights.defaultSort);
            if (id==columnsChoiceId) drawChoices(s,l.choice(id,n),{L"速率",L"上传",L"下载",L"合计"},-1,(~prefs.insights.hidden)>>1);
            if (id>=2201 && id<=2206) paintInputWell(s,l.right-144,cy-14,144,28,10.f,8.f,true,GetFocus()==planEdits[id-2201]);
        }
        if (settingsPage==3) {
            const int y=l.split+10;
            s.card(l.x-20,y,width+40,l.bottom-y,12.f);
            s.txt(titleFont,t.inkPrimary,L"启用代理流量",l.x,y+8,120,22);
            s.txt(metaFont,t.inkMuted,prefs.proxyEnabled?L"接口留空时自动识别":L"已关闭，保留历史记录",l.x+120,y+8,width-178,22,DT_RIGHT);
            for (int j=0;j<2;++j) {
                const int top=y+39+j*32;
                s.txt(metaFont,t.inkSecondary,j?L"密钥":L"接口地址",l.x,top,78,26);
                paintInputWell(s,l.x+86,top,width-86,26,10.f,7.f,true,GetFocus()==(j?clashSecretBox:clashEndpointBox));
            }
        }
        if (settingsPage==4 || settingsPage==5) s.txt(metaFont,t.inkMuted,settingsPage==4?
            L"用量包含估算，以服务商账单为准。":L"同一来源的速率提醒间隔至少 5 分钟。",l.x,l.bottom-44,width-108,30);
    }
    void savePlanFields(bool burstOnly) {
        auto& o=prefs.insights; const auto old=o;
        auto error=[&](int id,const wchar_t* message) {
            HWND input=GetDlgItem(hwnd,id); SetFocus(input); SendMessageW(input,EM_SETSEL,0,-1); setSettingsNotice(message,true);
        };
        if (burstOnly) {
            auto b=number(hwnd,2206,1000000);
            if (!b || *b!=std::floor(*b)) return error(2206,L"请输入 0 至 1000000 的整数");
            o.burstMiB=unsigned(*b);
        } else {
            auto limit=number(hwnd,2201,10000000), day=number(hwnd,2202,31), period=number(hwnd,2203,365), anchor=number(hwnd,2204,99991231);
            const bool calibrate=!fieldText(hwnd,2205).empty(); auto value=number(hwnd,2205,10000000);
            if (!limit) return error(2201,L"请输入有效的流量额度");
            if (!day || *day<1 || *day!=std::floor(*day)) return error(2202,L"每月重置日应为 1 至 31");
            if (!period || *period!=std::floor(*period)) return error(2203,L"周期应为 0 至 365 天");
            if (*period && (!anchor || *anchor<19700101 || *anchor>localDay() || !insights::date(int(*anchor)).ok()))
                return error(2204,L"请输入有效的起算日，不能晚于今天");
            if (calibrate && (!value || !planLoaded)) return error(2205,planLoaded?L"请输入有效的校准用量":L"历史记录仍在载入");
            o.limit=uint64_t(std::llround(*limit*1e9)); o.resetDay=int(*day); o.cycleDays=int(*period); o.anchor=o.cycleDays?int(*anchor):0;
            if (o.resetDay!=old.resetDay || o.cycleDays!=old.cycleDays || o.anchor!=old.anchor) { o.correction=0; o.adjustmentCycle=0; o.alerted=0; }
            if (old.limit!=o.limit) o.alerted=0;
            if (calibrate) { auto p=currentPlan(o); o.adjustmentCycle=p.cycle.first; o.correction=std::llround(*value*1e9)-int64_t(p.raw); }
        }
        if (!saveSettings(false,false,burstOnly?L"速率提醒已保存":L"套餐设置已保存")) {o=old;return;}
        if (!burstOnly) SetDlgItemTextW(hwnd,2205,L"");
        releaseRtStaticCache(); lastTrayTooltip.clear(); updateTrayTooltip(); InvalidateRect(hwnd,nullptr,FALSE);
    }
