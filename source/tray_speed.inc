    static LRESULT CALLBACK overlayProc(HWND w,UINT msg,WPARAM wp,LPARAM lp) {
        auto* app=reinterpret_cast<Dashboard*>(GetWindowLongPtrW(w,GWLP_USERDATA));
        if (msg==WM_NCCREATE) { app=static_cast<Dashboard*>(reinterpret_cast<CREATESTRUCTW*>(lp)->lpCreateParams); SetWindowLongPtrW(w,GWLP_USERDATA,LONG_PTR(app)); }
        if (!app) return DefWindowProcW(w,msg,wp,lp);
        if (msg==WM_LBUTTONDOWN) { ReleaseCapture(); SendMessageW(w,WM_NCLBUTTONDOWN,HTCAPTION,0); return 0; }
        if (msg==WM_RBUTTONUP || msg==WM_CLOSE) { PostMessageW(app->hwnd,WM_COMMAND,overlayId,0); return 0; }
        if (msg==WM_LBUTTONDBLCLK) { app->showMainWindow(0); return 0; }
        if (msg==WM_PAINT) {
            PAINTSTRUCT ps{}; auto dc=BeginPaint(w,&ps); RECT r{}; GetClientRect(w,&r);
            auto bg=CreateSolidBrush(RGB(22,32,48)); FillRect(dc,&r,bg); DeleteObject(bg);
            const int m=int(app->globalMode); auto font=SelectObject(dc,app->boldFont); SetBkMode(dc,TRANSPARENT);
            for (int i=0;i<2;++i) {
                RECT part{r.right*i/2,0,r.right*(i+1)/2,r.bottom};
                const double amount=i?app->liveBytes[m].up:app->liveBytes[m].down;
                auto label=std::wstring(i?L"↑ ":L"↓ ")+(app->modeLive[m]?units(amount/app->lastSeconds[m],true):L"—");
                SetTextColor(dc,i?RGB(255,167,96):RGB(98,224,255));
                DrawTextW(dc,label.c_str(),-1,&part,DT_CENTER|DT_VCENTER|DT_SINGLELINE|DT_END_ELLIPSIS);
            }
            SelectObject(dc,font); EndPaint(w,&ps); return 0;
        }
        return DefWindowProcW(w,msg,wp,lp);
    }
    void syncOverlay() {
        if (!prefs.insights.floating) { if (overlay) ShowWindow(overlay,SW_HIDE); return; }
        if (!overlay) {
            WNDCLASSW wc{}; wc.lpfnWndProc=overlayProc; wc.hInstance=instance; wc.style=CS_DBLCLKS;
            wc.hCursor=LoadCursorW(nullptr,IDC_SIZEALL); wc.lpszClassName=L"FlowScope.Rates"; RegisterClassW(&wc);
            RECT area{}; SystemParametersInfoW(SPI_GETWORKAREA,0,&area,0);
            overlay=CreateWindowExW(WS_EX_TOOLWINDOW|WS_EX_NOACTIVATE|WS_EX_TOPMOST,wc.lpszClassName,L"FlowScope · 网速",WS_POPUP,
                area.right-px(254),area.bottom-px(54),px(240),px(36),nullptr,nullptr,instance,this);
        }
        if (!overlay) return;
        bool hide=false;
        if (prefs.insights.hideFullscreen) {
            auto active=GetForegroundWindow(); RECT r{}; MONITORINFO info{}; info.cbSize=sizeof(info);
            if (active && active!=hwnd && active!=GetDesktopWindow() && active!=GetShellWindow() && !IsIconic(active) &&
                !IsZoomed(active) && GetWindowRect(active,&r) && GetMonitorInfoW(MonitorFromWindow(active,MONITOR_DEFAULTTONEAREST),&info)) {
                auto m=info.rcMonitor; hide=r.left<=m.left && r.top<=m.top && r.right>=m.right && r.bottom>=m.bottom;
            }
        }
        if (hide==bool(IsWindowVisible(overlay))) ShowWindow(overlay,hide?SW_HIDE:SW_SHOWNOACTIVATE);
        if (!hide) InvalidateRect(overlay,nullptr,FALSE);
    }
    static HICON rateIcon(double down,double up) {
        // An opaque 32px source scales to either standard or high-DPI notification areas.
        HDC dc=CreateCompatibleDC(nullptr);
        BITMAPINFO info{}; info.bmiHeader.biSize=sizeof(BITMAPINFOHEADER); info.bmiHeader.biWidth=32;
        info.bmiHeader.biHeight=-32; info.bmiHeader.biPlanes=1; info.bmiHeader.biBitCount=32;
        void* bits=nullptr; HBITMAP image=CreateDIBSection(dc,&info,DIB_RGB_COLORS,&bits,nullptr,0);
        if (!image || !bits) { if (image) DeleteObject(image); DeleteDC(dc); return nullptr; }
        auto prev=SelectObject(dc,image); HFONT font=CreateFontW(-16,0,0,0,FW_BOLD,FALSE,FALSE,FALSE,DEFAULT_CHARSET,0,0,ANTIALIASED_QUALITY,0,L"Segoe UI");
        auto old=SelectObject(dc,font); SetBkMode(dc,TRANSPARENT);
        std::fill_n(static_cast<DWORD*>(bits),1024,0xff142030u);
        for (int i=0;i<2;++i) {
            double rate=i?up:down; int unit=0;
            while (rate>=999.5 && unit<4) {rate/=1024; ++unit;}
            auto str=std::to_wstring(int(std::lround(rate)))+(unit?std::wstring(1,L" KMGT"[unit]):L"");
            RECT r{0,i*16,32,i*16+16}; SetTextColor(dc,i?RGB(255,172,94):RGB(75,226,255));
            DrawTextW(dc,str.c_str(),-1,&r,DT_VCENTER|DT_SINGLELINE|DT_CENTER);
        }
        GdiFlush(); for (int i=0;i<1024;++i) static_cast<DWORD*>(bits)[i]|=0xff000000;
        SelectObject(dc,old); SelectObject(dc,prev); DeleteObject(font); DeleteDC(dc);
        BYTE zeros[128]{}; HBITMAP mask=CreateBitmap(32,32,1,1,zeros);
        ICONINFO icon{TRUE,0,0,mask,image}; HICON h=CreateIconIndirect(&icon); DeleteObject(mask); DeleteObject(image); return h;
    }
