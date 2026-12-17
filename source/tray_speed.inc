    // Two small tool windows owned by this process. Explorer is only queried for
    // geometry; no foreign window is reparented, resized or subclassed.
    static constexpr int ratePanelW = 236, ratePanelH = 62, barH = 38;
    static int taskWidth(unsigned mask) { return mask==(fs_metrics::cpu|fs_metrics::gpu) ? 228 : 178; }
    struct RatePanel {
        Dashboard* owner{};
        bool docked{};
        HWND window{};
        ReusableDib32 frame;
        UINT dpi{};
        HFONT number{}, label{}, small{};
        void release() {
            frame.release();
            destroyFont(number); destroyFont(label); destroyFont(small); dpi = 0;
        }
        void fonts(UINT next) {
            if (dpi == next) return;
            release();
            dpi = next;
            number = createFontPx(MulDiv(15,dpi,96), FW_SEMIBOLD, fs_font::Role::Display);
            label = createFontPx(MulDiv(12,dpi,96), FW_MEDIUM, fs_font::Role::Ui);
            small = createFontPx(MulDiv(11,dpi,96), FW_NORMAL, fs_font::Role::Ui);
        }
        ~RatePanel() { release(); }
    };
    RatePanel floatingPanel, taskbarPanel;
    struct RateReadings {
        std::wstring up, down;
        int cpu{-1}, memory{-1}, gpu{-1};
        unsigned mask{};
        int fields() const { return 1 + bool(mask&fs_metrics::cpu) + bool(mask&fs_metrics::gpu); }
        std::pair<const wchar_t*,int> field(int index) const {
            if ((mask&fs_metrics::cpu) && index--==0) return {L"CPU",cpu};
            if ((mask&fs_metrics::gpu) && index==0) return {L"GPU",gpu};
            return {L"内存",memory};
        }
    };
    RateReadings readings;
    fs_metrics::Monitor resourceMonitor;
    unsigned enabledResources() const {
        return (prefs.insights.monitorCpu ? fs_metrics::cpu : 0u) |
               (prefs.insights.monitorGpu ? fs_metrics::gpu : 0u);
    }
    void syncResourceMonitor() {
        if (!prefs.insights.monitorCpu || pauseFlag) selfUsage.resetCpuBaseline();
        resourceMonitor.configure(pauseFlag ? 0u : enabledResources(),[this](int kind,int value) {
            SYSTEMTIME time{}; GetLocalTime(&time);
            std::lock_guard lock(pendingLock);
            if (!pauseFlag && !stoppingPersist)
                pendingExtra.recordResource({dayKey(time),time.wHour*60+time.wMinute,kind},value);
        });
        if (!prefs.insights.monitorCpu) {
            footerCpuRect={};
            if (footerHoverPill==0) { footerHoverPill=-1; setTooltipText(L""); }
        }
    }
    bool panelTimerRunning{};
    bool trackingTaskbar{};
    ULONGLONG lastRateSample{};

    void sampleRatePanels() {
        const int m = int(globalMode);
        const double sec = lastSeconds[m] > .05 ? lastSeconds[m] : kDefaultIntervalSec;
        const bool live = modeLive[m] && !pauseFlag;
        readings.up = live ? units(liveBytes[m].up / sec, true) : L"—";
        readings.down = live ? units(liveBytes[m].down / sec, true) : L"—";
        readings.mask=enabledResources();
        auto percent=[&](int kind) {
            const int raw=resourceMonitor.read(kind);
            return raw<0 ? -1 : (raw+50)/100;
        };
        readings.cpu=percent(0);
        readings.gpu=percent(1);
        MEMORYSTATUSEX mem{}; mem.dwLength = sizeof(mem);
        readings.memory = GlobalMemoryStatusEx(&mem) ? int(mem.dwMemoryLoad) : -1;
    }

    static std::wstring usagePercent(int value) {
        return value < 0 ? L"—" : std::to_wstring(value) + L"%";
    }
    static void drawSpeedArrow(const Surface& s, int x, int y, bool upload) {
        if (!s.gfx) return;
        const int dir = upload ? -1 : 1;
        const auto color = upload ? s.T().upColor : s.T().downColor;
        Gdiplus::Pen pen(gdipColor(color), 1.7f * s.scale);
        pen.SetLineCap(Gdiplus::LineCapRound, Gdiplus::LineCapRound, Gdiplus::DashCapRound);
        auto line = [&](int dx,int dy) {
            s.gfx->DrawLine(&pen, x*s.scale, (y+dir*5)*s.scale, (x+dx)*s.scale, (y+dir*dy)*s.scale);
        };
        line(0,-5); line(-3,2); line(3,2);
    }

    static void drawBarPanel(const Surface& s, int x, int y, const RateReadings& values,
                             HFONT label, HFONT small) {
        const auto& t=s.T();
        const int barW=taskWidth(values.mask);
        s.round(float(x),float(y),barW,barH,t.softBg,t.borderCol,8.f,255,1.f,135);
        s.line(x+99,y+6,x+99,y+barH-6,t.dividerCol);
        for (int i=0; i<2; ++i) {
            const int top=y+2+i*17;
            const auto& speed=i?values.down:values.up;
            drawSpeedArrow(s,x+12,top+8,!i);
            s.txt(speed.size()>11?small:label,t.inkPrimary,speed,x+22,top,72,17,DT_RIGHT);
            if (values.fields()<=2 && i<values.fields()) {
                const auto [name,value]=values.field(i);
                const int lineY=values.fields()==1 ? y+10 : top;
                s.txt(small,t.inkSecondary,name,x+106,lineY,29,17);
                s.txt(label,t.inkPrimary,usagePercent(value),x+135,lineY,36,17,DT_RIGHT);
            }
        }
        if (values.fields()==3) {
            for (int i=0;i<3;++i) {
                const auto [name,value]=values.field(i);
                s.txt(small,t.inkSecondary,name,x+103+i*40,y+2,40,16,DT_CENTER);
                s.txt(label,t.inkPrimary,usagePercent(value),x+103+i*40,y+18,40,18,DT_CENTER);
            }
        }
    }

    static void drawRatePanel(const Surface& s, int x, int y, const RateReadings& values,
                              HFONT number, HFONT label, HFONT small) {
        const auto& t=s.T();
        constexpr int half=ratePanelW/2;
        s.round(float(x),float(y),ratePanelW,ratePanelH,t.cardBg,t.borderCol,13.f);
        s.line(x+half,y+10,x+half,y+(values.fields()==2?ratePanelH-10:28),t.dividerCol);
        for (int i=0;i<2;++i) {
            const int left=x+i*half;
            const auto accent=i?t.downColor:t.upColor;
            const auto& speed=i?values.down:values.up;
            s.dot(float(left+18),float(y+19),10.f,accent,t.isDark?42:24);
            drawSpeedArrow(s,left+18,y+19,!i);
            const auto space=speed.find(L' ');
            if (space==std::wstring::npos || space>5) {
                s.txt(space==std::wstring::npos?number:label,t.inkPrimary,speed,left+30,y+5,half-36,27,DT_CENTER);
            } else {
                const int unitWidth=std::max(16,s.measure(small,speed.substr(space+1))+2);
                const int right=left+half-10;
                s.txt(number,t.inkPrimary,speed.substr(0,space),left+31,y+5,right-unitWidth-left-34,27,DT_RIGHT);
                s.txt(small,t.inkSecondary,speed.substr(space+1),right-unitWidth,y+7,unitWidth,25,DT_RIGHT);
            }
        }
        for (int i=0;i<values.fields();++i) {
            const auto [name,value]=values.field(i);
            const int section=ratePanelW/values.fields();
            const int left=x+i*section+(values.fields()==3?8:12);
            const int trackW=section-(values.fields()==3?16:24);
            const auto accent=values.fields()==1?t.accentBlue:(i==0?t.upColor:t.downColor);
            s.txt(small,t.inkSecondary,name,left,y+31,28,18);
            s.txt(label,t.inkPrimary,usagePercent(value),left+26,y+31,trackW-26,18,DT_RIGHT);
            s.round(float(left),float(y+50),float(trackW),3.f,t.dividerCol,t.dividerCol,1.5f,185,0.f,0);
            if (value>0) s.round(float(left),float(y+50),std::max(3.f,trackW*value/100.f),3.f,
                                 accent,accent,1.5f,218,0.f,0);
        }
    }

    void paintRateWindow(RatePanel& panel, HDC target) {
        RECT r{}; GetClientRect(panel.window,&r);
        panel.fonts(std::max(72u,GetDpiForWindow(panel.window)));
        if (!panel.frame.ensure(target,r.right,r.bottom)) return;
        {
            Gdiplus::Graphics gfx(panel.frame.dc);
            gfx.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
            Surface s{panel.frame.dc,&gfx,theme,panel.dpi,panel.dpi/96.f};
            if (panel.docked) {
                s.fill(0,0,taskWidth(readings.mask),barH,theme->softBg);
                drawBarPanel(s,0,0,readings,panel.label,panel.small);
            } else {
                s.fill(0,0,ratePanelW,ratePanelH,theme->cardBg);
                drawRatePanel(s,0,0,readings,panel.number,panel.label,panel.small);
            }
        }
        BitBlt(target,0,0,r.right,r.bottom,panel.frame.dc,0,0,SRCCOPY);
    }

    static LRESULT CALLBACK overlayProc(HWND w,UINT msg,WPARAM wp,LPARAM lp) {
        auto* panel=reinterpret_cast<RatePanel*>(GetWindowLongPtrW(w,GWLP_USERDATA));
        if (msg==WM_NCCREATE) {
            panel=static_cast<RatePanel*>(reinterpret_cast<CREATESTRUCTW*>(lp)->lpCreateParams);
            panel->window=w;
            SetWindowLongPtrW(w,GWLP_USERDATA,LONG_PTR(panel));
        }
        if (!panel) return DefWindowProcW(w,msg,wp,lp);
        auto& app=*panel->owner;
        switch (msg) {
        case WM_MOUSEACTIVATE: return MA_NOACTIVATE;
        case WM_LBUTTONDOWN: {
            if (panel->docked) return 0;
            POINT p{GET_X_LPARAM(lp),GET_Y_LPARAM(lp)};
            ClientToScreen(w,&p);
            if (DragDetect(w,p)) {
                ReleaseCapture();
                SendMessageW(w,WM_NCLBUTTONDOWN,HTCAPTION,MAKELPARAM(p.x,p.y));
            }
            return 0;
        }
        case WM_RBUTTONUP: app.showTrayMenu(); return 0;
        case WM_CLOSE: PostMessageW(app.hwnd,WM_COMMAND,panel->docked?taskbarId:overlayId,0); return 0;
        case WM_LBUTTONDBLCLK: app.showMainWindow(0); return 0;
        case WM_DPICHANGED: {
            const RECT& bounds = *reinterpret_cast<const RECT*>(lp);
            SetWindowPos(w,nullptr,bounds.left,bounds.top,MulDiv(panel->docked?taskWidth(app.enabledResources()):ratePanelW,LOWORD(wp),96),
                         MulDiv(panel->docked?barH:ratePanelH,LOWORD(wp),96),SWP_NOACTIVATE|SWP_NOZORDER);
            return 0;
        }
        case WM_SIZE: {
            const int diam=MulDiv(panel->docked?16:26, GetDpiForWindow(w), 96);
            HRGN clip=CreateRoundRectRgn(0,0,LOWORD(lp)+1,HIWORD(lp)+1,diam,diam);
            if (clip && !SetWindowRgn(w,clip,TRUE)) DeleteObject(clip);
            return 0;
        }
        case WM_PAINT: {
            PAINTSTRUCT ps{}; HDC dc=BeginPaint(w,&ps);
            app.paintRateWindow(*panel,dc);
            EndPaint(w,&ps);
            return 0;
        }
        case WM_NCDESTROY:
            SetWindowLongPtrW(w,GWLP_USERDATA,0);
            panel->window=nullptr;
            panel->release();
            break;
        }
        return DefWindowProcW(w,msg,wp,lp);
    }

    static bool fullScreenOn(HMONITOR monitor) {
        HWND active=GetForegroundWindow();
        if (!active || active==GetDesktopWindow() || active==GetShellWindow() ||
            IsIconic(active) || IsZoomed(active) || MonitorFromWindow(active,MONITOR_DEFAULTTONULL)!=monitor) return false;
        RECT bounds{};
        MONITORINFO info{}; info.cbSize=sizeof(info);
        if (!GetWindowRect(active,&bounds) || !GetMonitorInfoW(monitor,&info)) return false;
        const auto& m=info.rcMonitor;
        return bounds.left<=m.left && bounds.top<=m.top && bounds.right>=m.right && bounds.bottom>=m.bottom;
    }

    // Prefer the free strip next to the notification area. On a vertical or full
    // taskbar, anchor just inside the work area instead of covering application buttons.
    static RECT chooseBarRect(RECT bar,RECT work,RECT icons,RECT tray,UINT dpi,unsigned mask=0) {
        const int w=MulDiv(taskWidth(mask),dpi,96),h=MulDiv(barH,dpi,96),gap=MulDiv(6,dpi,96);
        const bool horizontal=bar.right-bar.left>bar.bottom-bar.top;
        int x=work.right-gap-w,y=work.bottom-gap-h;
        if (horizontal && bar.bottom-bar.top>=h && !IsRectEmpty(&tray) && !IsRectEmpty(&icons) &&
            tray.left-icons.right >= w+gap*2 && icons.right>=bar.left && tray.left<=bar.right) {
            x=tray.left-gap-w;
            y=bar.top+(bar.bottom-bar.top-h)/2;
        } else if (horizontal) {
            if (bar.top<work.top) y=work.top+gap;
        } else if (bar.left<work.left) x=work.left+gap;
        return {x,y,x+w,y+h};
    }
    bool taskbarRect(RECT& out) const {
        HWND task=FindWindowW(L"Shell_TrayWnd",nullptr);
        RECT bar{},tray{},icons{},visible{};
        MONITORINFO mi{};mi.cbSize=sizeof(mi);
        if (!task || !IsWindowVisible(task) || !GetWindowRect(task,&bar) ||
            !GetMonitorInfoW(MonitorFromWindow(task,MONITOR_DEFAULTTONEAREST),&mi) ||
            !IntersectRect(&visible,&mi.rcMonitor,&bar) || !EqualRect(&visible,&bar)) return false;
        // A revealed auto-hide bar still occupies part of rcWork.
        if (bar.right-bar.left > bar.bottom-bar.top) {
            if (bar.top == mi.rcMonitor.top) mi.rcWork.top = std::max(mi.rcWork.top,bar.bottom);
            else mi.rcWork.bottom = std::min(mi.rcWork.bottom,bar.top);
        } else {
            if (bar.left == mi.rcMonitor.left) mi.rcWork.left = std::max(mi.rcWork.left,bar.right);
            else mi.rcWork.right = std::min(mi.rcWork.right,bar.left);
        }
        HWND band=FindWindowExW(task,nullptr,L"ReBarWindow32",nullptr);
        HWND notify=FindWindowExW(task,nullptr,L"TrayNotifyWnd",nullptr);
        if (band && notify) { GetWindowRect(band,&icons); GetWindowRect(notify,&tray); }
        out=chooseBarRect(bar,mi.rcWork,icons,tray,GetDpiForWindow(task),enabledResources());
        return true;
    }

    void placeRatePanel(RatePanel& panel, bool isBar, bool enabled, bool refresh = true) {
        if (!enabled) {
            if (panel.window) DestroyWindow(panel.window);
            return;
        }
        RECT desired{};
        if (isBar && !taskbarRect(desired)) {
            if (panel.window && IsWindowVisible(panel.window)) ShowWindow(panel.window,SW_HIDE);
            return;
        }
        if (!isBar && (!panel.window || !MonitorFromWindow(panel.window,MONITOR_DEFAULTTONULL))) {
            RECT area{}; SystemParametersInfoW(SPI_GETWORKAREA,0,&area,0);
            const auto scale=queryMonitorDpiAt({area.right-1,area.bottom-1},dpi);
            const int margin=MulDiv(14,scale,96);
            desired.right=area.right-margin;
            desired.bottom=area.bottom-margin-MulDiv(barH+6,scale,96);
            desired.left=desired.right-MulDiv(ratePanelW,scale,96);
            desired.top=desired.bottom-MulDiv(ratePanelH,scale,96);
        }
        if (!panel.window) {
            panel.owner=this; panel.docked=isBar;
            WNDCLASSW wc{}; wc.lpfnWndProc=overlayProc; wc.hInstance=instance; wc.style=CS_DBLCLKS;
            wc.hCursor=LoadCursorW(nullptr,isBar?IDC_ARROW:IDC_SIZEALL);
            wc.lpszClassName=isBar?L"FlowScope.TaskbarRates":L"FlowScope.Rates";
            if (!RegisterClassW(&wc) && GetLastError()!=ERROR_CLASS_ALREADY_EXISTS) return;
            if (!CreateWindowExW(WS_EX_TOOLWINDOW|WS_EX_NOACTIVATE|WS_EX_TOPMOST,wc.lpszClassName,
                isBar?L"FlowScope · 任务栏窗口":L"FlowScope · 主悬浮窗",WS_POPUP,desired.left,desired.top,
                desired.right-desired.left,desired.bottom-desired.top,nullptr,nullptr,instance,&panel)) return;
        }
        RECT current{}; GetWindowRect(panel.window,&current);
        if (!IsRectEmpty(&desired) && !EqualRect(&current,&desired))
            SetWindowPos(panel.window,HWND_TOPMOST,desired.left,desired.top,desired.right-desired.left,
                         desired.bottom-desired.top,SWP_NOACTIVATE);
        const bool hide=(isBar || prefs.insights.hideFullscreen) &&
            fullScreenOn(MonitorFromWindow(panel.window,MONITOR_DEFAULTTONEAREST));
        if (hide==bool(IsWindowVisible(panel.window))) {
            ShowWindow(panel.window,hide?SW_HIDE:SW_SHOWNOACTIVATE);
            refresh=true;
        }
        if (!hide && refresh) {
            if (isBar && GetForegroundWindow()==FindWindowW(L"Shell_TrayWnd",nullptr))
                SetWindowPos(panel.window,HWND_TOPMOST,0,0,0,0,SWP_NOACTIVATE|SWP_NOMOVE|SWP_NOSIZE);
            InvalidateRect(panel.window,nullptr,FALSE);
        }
    }
    void syncOverlay() {
        const auto& options=prefs.insights;
        const bool active=options.floating || options.taskbar;
        if (active && (!panelTimerRunning || trackingTaskbar != options.taskbar)) {
            trackingTaskbar = options.taskbar;
            panelTimerRunning=SetTimer(hwnd,rateWindowTimerId,trackingTaskbar ? 200 : 1000,nullptr)!=0;
        }
        if (!active && panelTimerRunning) {
            KillTimer(hwnd,rateWindowTimerId);
            panelTimerRunning=false;
            readings={};
        }
        if (active) {
            lastRateSample=GetTickCount64();
            sampleRatePanels();
        }
        placeRatePanel(taskbarPanel,true,options.taskbar);
        placeRatePanel(floatingPanel,false,options.floating);
    }

    void rateTimerTick() {
        // Follow Explorer's auto-hide transition independently from the 1 Hz readings.
        if (prefs.insights.taskbar && GetTickCount64()-lastRateSample < 990)
            placeRatePanel(taskbarPanel,true,true,false);
        else syncOverlay();
    }

    // Draw on a 16 x 16 grid so that Explorer's small tray icons stay legible.
    // Avoid ClearType subpixels and text clipped by a four-character rate.
    static std::array<DWORD, 32 * 32> ratePixels(double down, double up) {
        static constexpr std::string_view symbols="0123456789KMGT-.";
        // Three pixels per glyph, five rows, MSB first.
        static constexpr unsigned glyphs[]{
            075557,026227,071747,071717,055711,074717,074757,071222,075757,075717,
            055655,057555,074557,072222,000700,000002
        };
        std::array<DWORD, 32 * 32> pixels{};
        for (int y=0; y<32; ++y) for (int x=0; x<32; ++x) {
            const int dx = std::max(0, 6-std::min(x,31-x)), dy = std::max(0, 6-std::min(y,31-y));
            if (dx*dx+dy*dy <= 42) pixels[y*32+x] = 0xff132236;
        }
        auto draw = [&](double value,int row,DWORD color) {
            int unit=0;
            while (value>=999.5 && unit<4) { value/=1024.; ++unit; }
            std::string label="-";
            if (value>=0.) {
                if (unit && value>=1 && value<9.95) {
                    const int tenths=int(std::round(value*10));
                    label=std::to_string(tenths/10)+"."+std::to_string(tenths%10);
                } else label=std::to_string(int(std::round(std::min(value,999.))));
                if (unit) label+=" KMGT"[unit];
            }
            const int width=4*int(label.size())-1-(label.find('.')!=std::string::npos?2:0);
            int x=16-width;
            for (const char ch:label) {
                const int cols=ch=='.'?1:3;
                const auto bits=glyphs[symbols.find(ch)];
                for(int j=0;j<5;++j) for(int i=0;i<cols;++i) {
                    if (!(bits & (1u << (14-j*3-i-(ch=='.'?1:0))))) continue;
                    const int offset=(row+j*2)*32+x+i*2;
                    pixels[offset]=pixels[offset+1]=pixels[offset+32]=pixels[offset+33]=color;
                }
                x+=2*(cols+1);
            }
        };
        draw(down,4,0xff6ce6ff); draw(up,18,0xffffbd80);
        return pixels;
    }
    static HICON rateIcon(double down,double up) {
        BITMAPINFO info{}; info.bmiHeader.biSize=sizeof(BITMAPINFOHEADER); info.bmiHeader.biWidth=32;
        info.bmiHeader.biHeight=-32; info.bmiHeader.biPlanes=1; info.bmiHeader.biBitCount=32;
        void* bits=nullptr; HBITMAP image=CreateDIBSection(nullptr,&info,DIB_RGB_COLORS,&bits,nullptr,0);
        if (!image || !bits) { if (image) DeleteObject(image); return nullptr; }
        auto pixels = ratePixels(down,up);
        std::copy(pixels.begin(),pixels.end(),static_cast<DWORD*>(bits));
        BYTE zeros[128]{}; HBITMAP mask=CreateBitmap(32,32,1,1,zeros);
        ICONINFO icon{TRUE,0,0,mask,image};
        HICON h=mask?CreateIconIndirect(&icon):nullptr;
        if (mask) DeleteObject(mask);
        DeleteObject(image);
        return h;
    }
    HICON currentRateIcon() const {
        if (!prefs.insights.traySpeed) return nullptr;
        const int m=int(globalMode);
        if (pauseFlag || !modeLive[m]) return rateIcon(-1,-1);
        const double sec=lastSeconds[m]>.05 ? lastSeconds[m] : kDefaultIntervalSec;
        return rateIcon(liveBytes[m].down/sec,liveBytes[m].up/sec);
    }
