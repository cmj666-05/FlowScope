    static std::wstring fieldText(HWND dlg,int field) {
        wchar_t text[256]{};
        GetDlgItemTextW(dlg,field,text,int(std::size(text)));
        return trimWideCopy(text);
    }
    static std::optional<double> number(HWND dlg,int field,double maximum) {
        auto value=fieldText(dlg,field);
        if (value.empty() || value.find_first_not_of(L"0123456789.")!=std::wstring::npos) return {};
        wchar_t* end=nullptr;
        double n=wcstod(value.c_str(),&end);
        if (*end || !std::isfinite(n) || n<0 || n>maximum) return {};
        return n;
    }
    struct Sheet {
        Dashboard* app{};
        bool ruleEditor{};
        std::wstring path,message;
        insights::Rule item;
        std::map<Basis,Bytes> sources;
        int width{560},height{410};
    };
    void layoutSheet(HWND w,Sheet& d) {
        const auto& t=*theme;
        const int width=px(d.width),height=px(d.height);
        RECT owner{};GetWindowRect(hwnd,&owner);
        SetWindowLongPtrW(w,GWL_STYLE,GetWindowLongPtrW(w,GWL_STYLE)&~(WS_CAPTION|WS_BORDER|WS_DLGFRAME));
        SetWindowLongPtrW(w,GWL_EXSTYLE,GetWindowLongPtrW(w,GWL_EXSTYLE)&~WS_EX_DLGMODALFRAME);
        SetWindowPos(w,HWND_TOP,(owner.left+owner.right-width)/2,(owner.top+owner.bottom-height)/2,width,height,SWP_FRAMECHANGED|SWP_NOACTIVATE);
        // Keep an opaque base behind classic EDIT controls. DWM would treat their GDI text as transparent.
        applyWindowBackdrop(w,t.isDark,false,t.cardBg,t.inkPrimary,t.borderCol,true);
        HRGN clip=CreateRoundRectRgn(0,0,width+1,height+1,px(26),px(26));
        if (!SetWindowRgn(w,clip,TRUE)) DeleteObject(clip);
        auto place=[&](int id,int x,int y,int ww,int hh) {
            auto c=GetDlgItem(w,id); MoveWindow(c,px(x),px(y),px(ww),px(hh),TRUE);
            SendMessageW(c,WM_SETFONT,WPARAM(metaFont),TRUE);
            if (id<3 || id==2304) attachHover(c);
        };
        place(IDOK,d.width-104,d.height-49,84,30);
        if (!d.ruleEditor) return;
        place(IDCANCEL,d.width-196,d.height-49,82,30);
        for (int i=0;i<3;i++) {
            place(2301+i,155,96+46*i,d.width-201,18);
            SendDlgItemMessageW(w,2301+i,EM_SETLIMITTEXT,80,0);
        }
        place(2304,d.width-78,231,42,22);
        SetDlgItemTextW(w,2301,d.item.alias.c_str());SetDlgItemTextW(w,2302,d.item.group.c_str());
        SetDlgItemInt(w,2303,d.item.dailyMiB,FALSE);
    }
    void paintSheet(HWND w,HDC dc,Sheet& d) {
        const auto& t=*theme; const int width=d.width, height=d.height;
        HDC buffer=CreateCompatibleDC(dc);HBITMAP canvas=CreateCompatibleBitmap(dc,px(width),px(height));
        HGDIOBJ old=SelectObject(buffer,canvas);
        {
            Gdiplus::Graphics gfx(buffer);gfx.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
            Surface s{buffer,&gfx,theme,dpi,float(dpi)/96.f,prefs.glassMode};
            gfx.Clear(gdipColor(t.canvasBg));
            s.round(0.f,0.f,float(width),float(height),t.canvasBg,t.strongBorder,13.f);
            s.emblemBmp=emblemBmp.get(); s.drawEmblem(20,15,22);
            s.txt(brandFont,t.inkPrimary,d.ruleEditor?L"应用规则":L"采集详情",50,13,width-182,25);
            if (d.ruleEditor) {
                s.txt(metaFont,t.inkMuted,d.path,21,40,width-42,22,DT_PATH_ELLIPSIS);
                s.card(20,70,width-40,202,12.f);
                const wchar_t* names[]={L"显示名称",L"分组名称",L"每日提醒 (MiB)"};
                for (int i=0;i<3;++i) {
                    s.txt(boldFont,t.inkSecondary,names[i],36,90+46*i,107,30);
                    s.round(146.f,float(90+46*i),float(width-182),30.f,t.cardBg,GetFocus()==GetDlgItem(w,2301+i)?t.accentBlue:t.borderCol,8.f);
                }
                s.txt(boldFont,t.inkSecondary,L"固定关注",36,227,150,30);
                s.txt(metaFont,d.message.empty()?t.inkMuted:t.roseText,d.message.empty()?L"分组留空自动识别，填 - 保持独立。每日提醒填 0 关闭。":d.message,22,279,width-44,24);
            } else {
                s.txt(metaFont,t.inkMuted,L"已运行 "+std::to_wstring((GetTickCount64()-bootTime)/60000)+L" 分钟",width-180,14,158,24,DT_RIGHT);
                const int cw=(width-52)/2;
                for (int m=0;m<2;++m) {
                    const auto& diag=diagnostics[m];const int x=20+m*(cw+12);
                    s.card(x,50,cw,140,12.f);
                    s.dot(float(x+18),70.f,3.5f,modeLive[m]?t.emeraldText:t.amberText);
                    s.txt(titleFont,t.inkPrimary,m?L"Windows 全局":L"代理流量",x+30,58,cw-46,24);
                    s.txt(metaFont,t.inkMuted,modeStatus[m],x+15,84,cw-30,21);
                    s.txt(metaFont,t.inkSecondary,L"采样 "+std::to_wstring(diag.polls)+L" 次    未连接 "+std::to_wstring(diag.missed)+L" 次",x+15,111,cw-30,21);
                    s.txt(metaFont,t.inkSecondary,L"耗时 "+std::to_wstring(diag.latency)+L" ms    最长 "+std::to_wstring(diag.worst)+L" ms",x+15,134,cw-30,21);
                    s.txt(metaFont,t.inkSecondary,L"超时 "+std::to_wstring(diag.timeouts)+L" 次    不完整 "+std::to_wstring(diag.losses)+L" 次",x+15,157,cw-30,21);
                }
                s.card(20,202,width-40,height-269,12.f);
                s.txt(titleFont,t.inkPrimary,L"代理出站来源",36,212,154,22);
                s.txt(metaFont,t.inkMuted,d.path,190,212,width-226,22,DT_RIGHT);
                uint64_t total=0; for (auto& [src,b]:d.sources) total+=b.total();
                int y=244;
                if (d.sources.empty()) s.txt(metaFont,t.inkMuted,d.message.empty()?L"暂无已保存的来源记录":d.message,36,y,width-72,32,DT_CENTER);
                for (auto& [src,b]:d.sources) {
                    const double share=double(b.total())/std::max<uint64_t>(1,total);
                    s.txt(metaFont,t.inkPrimary,basisName(src),36,y,155,22);
                    s.round(196.f,float(y+8),float(width-395),6.f,t.trackBg,t.trackBg,3.f);
                    s.round(196.f,float(y+8),float(share*(width-395)),6.f,t.accentBlue,t.accentBlue,3.f);
                    s.txt(metaFont,t.inkSecondary,units(b.total()),width-190,y,90,22,DT_RIGHT);
                    s.txt(boldFont,t.accentBlue,decimal(share*100)+L"%",width-96,y,60,22,DT_RIGHT); y+=29;
                }
                s.txt(metaFont,t.inkMuted,L"端口、TUN 和缺少出站链的采样为估算，可能含直连。",21,height-49,width-136,30);
            }
        }
        BitBlt(dc,0,0,px(width),px(height),buffer,0,0,SRCCOPY);
        SelectObject(buffer,old);DeleteObject(canvas);DeleteDC(buffer);
    }
    void sheetAction(const DRAWITEMSTRUCT& item,const Sheet& d) {
        const auto& t=*theme; const bool primary=item.CtlID==IDOK, pin=item.CtlID==2304;
        const bool hot=(item.itemState&(ODS_SELECTED|ODS_FOCUS)) || GetPropW(item.hwndItem,L"FS.Hover");
        Gdiplus::Graphics gfx(item.hDC);gfx.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
        Surface s{item.hDC,&gfx,theme,dpi,float(dpi)/96.f};
        const int w=logical(item.rcItem.right),h=logical(item.rcItem.bottom);
        gfx.Clear(gdipColor(pin?t.cardBg:t.canvasBg));
        if (pin) {
            COLORREF color=d.item.pinned?t.accentBlue:hot?t.toggleOffHover:t.toggleOff;
            s.round(0,1,float(w),float(h-2),color,color,10.f);
            s.dot(d.item.pinned?float(w-11):11.f,11.f,8.f,t.toggleKnob);
        } else {
            COLORREF bg=primary?(hot?t.accentHover:t.accentBlue):(hot?t.hoverBg:t.cardBg);
            s.round(0,0,float(w),float(h),bg,primary?bg:t.borderCol,12.f);
            s.txt(boldFont,primary?t.onAccent:t.inkPrimary,primary?(d.ruleEditor?L"保存":L"关闭"):L"取消",0,0,w,h,DT_CENTER);
        }
    }
    static INT_PTR CALLBACK sheetProc(HWND w,UINT msg,WPARAM wp,LPARAM lp) {
        if (msg==WM_INITDIALOG) SetWindowLongPtrW(w,DWLP_USER,lp);
        auto d=reinterpret_cast<Sheet*>(GetWindowLongPtrW(w,DWLP_USER)); if (!d) return FALSE;
        Dashboard& app=*d->app;
        switch (msg) {
        case WM_INITDIALOG:app.layoutSheet(w,*d);return TRUE;
        case WM_ERASEBKGND:return TRUE;
        case WM_PAINT:{PAINTSTRUCT ps{};auto dc=BeginPaint(w,&ps);app.paintSheet(w,dc,*d);EndPaint(w,&ps);return TRUE;}
        case WM_PRINTCLIENT:app.paintSheet(w,reinterpret_cast<HDC>(wp),*d);return TRUE;
        case WM_DRAWITEM:app.sheetAction(*reinterpret_cast<DRAWITEMSTRUCT*>(lp),*d);return TRUE;
        case WM_CTLCOLOREDIT:{auto dc=reinterpret_cast<HDC>(wp);SetTextColor(dc,app.theme->inkPrimary);SetBkColor(dc,app.theme->cardBg);return reinterpret_cast<INT_PTR>(app.editBrush);}
        case WM_LBUTTONDOWN:if (GET_Y_LPARAM(lp)<app.px(48)) { ReleaseCapture(); SendMessageW(w,WM_NCLBUTTONDOWN,HTCAPTION,0);return TRUE; }break;
        case WM_CLOSE:EndDialog(w,IDCANCEL);return TRUE;
        case WM_COMMAND:
            if (HIWORD(wp)==EN_SETFOCUS || HIWORD(wp)==EN_KILLFOCUS) { InvalidateRect(w,nullptr,FALSE);return TRUE; }
            if (LOWORD(wp)==2304) { d->item.pinned=!d->item.pinned; InvalidateRect(GetDlgItem(w,2304),nullptr,FALSE);return TRUE; }
            if (LOWORD(wp)==IDCANCEL) { EndDialog(w,IDCANCEL);return TRUE; }
            if (LOWORD(wp)!=IDOK) break;
            if (d->ruleEditor) {
                auto amount=number(w,2303,1000000000);
                if (!amount || *amount!=std::floor(*amount)) {d->message=L"请输入有效的每日用量上限";InvalidateRect(w,nullptr,FALSE);return TRUE;}
                auto old=app.prefs.insights.rules; auto& rules=app.prefs.insights.rules; const auto key=lower(d->path);
                d->item={fieldText(w,2301),fieldText(w,2302),d->item.pinned,unsigned(*amount)};
                if (!d->item.dailyMiB && !d->item.pinned && d->item.alias.empty() && d->item.group.empty()) rules.erase(key);
                else rules[key]=d->item;
                if (!app.saveSettings()) {rules=std::move(old);d->message=L"保存失败，请检查设置文件权限";InvalidateRect(w,nullptr,FALSE);return TRUE;}
                app.rebuildRealtimeRows();app.invalidateRealtimeTable();
            }
            EndDialog(w,IDOK);return TRUE;
        }
        return FALSE;
    }
    void editRule(std::wstring path) {
        Sheet d{};d.app=this;d.ruleEditor=true;d.width=490;d.height=362;d.path=std::move(path);
        if (auto r=rule(d.path)) d.item=*r;
        DialogBoxParamW(instance,MAKEINTRESOURCEW(203),hwnd,sheetProc,reinterpret_cast<LPARAM>(&d));
    }
    void showDiagnostics() {
        Sheet d{};d.app=this;
        const auto range=tab==1?dateRange():std::pair{localDay(),localDay()};
        d.path=dateLabel(range.first)+(range.first==range.second?std::wstring{}:L" 至 "+dateLabel(range.second))+L"  ·  已写入";
        History reader(directory+L"\\history.db",History::Access::ReadOnly);
        if (reader.ready()) d.sources=reader.sources(range.first,range.second);
        else d.message=reader.lastError();
        d.height=std::max(374,324+int(d.sources.size())*29);
        DialogBoxParamW(instance,MAKEINTRESOURCEW(204),hwnd,sheetProc,reinterpret_cast<LPARAM>(&d));
    }
