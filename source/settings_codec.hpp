#include <wincrypt.h>
#include "vendor/json.hpp"

namespace {
// User-scoped DPAPI. Never downgrade to clear text when protection fails.
bool sealSecret(const std::wstring& secret, std::string& encoded) {
    if (secret.empty()) return true;
    DATA_BLOB in{DWORD(secret.size()*sizeof(wchar_t)), (BYTE*)secret.data()}, out{};
    if (!CryptProtectData(&in,L"FlowScope",nullptr,nullptr,nullptr,CRYPTPROTECT_UI_FORBIDDEN,&out)) return false;
    constexpr char hex[]="0123456789ABCDEF";
    encoded.reserve(out.cbData*2);
    for (DWORD i=0;i<out.cbData;++i) {
        encoded+=hex[out.pbData[i]>>4]; encoded+=hex[out.pbData[i]&15];
    }
    LocalFree(out.pbData);
    return true;
}
bool openSecret(std::wstring_view encoded, std::wstring& secret) {
    if (encoded.empty()) { secret.clear(); return true; }
    if (encoded.size()%2) return false;
    std::vector<BYTE> data(encoded.size()/2);
    for (size_t i=0;i<encoded.size();++i) {
        auto c=encoded[i];
        int value=c>=L'0' && c<=L'9' ? c-L'0' : c>=L'A' && c<=L'F' ? c-L'A'+10 : -1;
        if (value<0) return false;
        data[i/2]=BYTE(data[i/2]*16+value);
    }
    DATA_BLOB in{DWORD(data.size()),data.data()},out{};
    if (!CryptUnprotectData(&in,nullptr,nullptr,nullptr,nullptr,CRYPTPROTECT_UI_FORBIDDEN,&out)) return false;
    const bool ok=out.cbData%sizeof(wchar_t)==0;
    if (ok) secret.assign(reinterpret_cast<wchar_t*>(out.pbData),out.cbData/sizeof(wchar_t));
    SecureZeroMemory(out.pbData,out.cbData); LocalFree(out.pbData);
    return ok;
}
using Json = nlohmann::json;
std::string encodeOptions(const insights::Options& o) {
    Json j={{"sort",o.defaultSort},{"notify",o.quotaNotify},{"unit",o.speedUnit},{"window",o.windowMinutes},{"reset",o.resetDay},{"days",o.cycleDays},
        {"anchor",o.anchor},{"cycle",o.adjustmentCycle},{"offset",o.correction},{"limit",o.limit},
        {"alertCycle",o.alertCycle},{"alerted",o.alerted},{"burst",o.burstMiB},{"matched",o.matched},
        {"cpu",o.monitorCpu},{"gpu",o.monitorGpu},
        {"tray",o.traySpeed},{"taskbar",o.taskbar},{"float",o.floating},{"compact",o.compact},{"groups",o.autoGroup},
        {"fullscreen",o.hideFullscreen},{"hidden",o.hidden},{"widths",o.widths}};
    for (const auto& [k,v]:o.rules) j["rules"][fsutil::wideToUtf8(k)]={fsutil::wideToUtf8(v.alias),
        fsutil::wideToUtf8(v.group),v.pinned,v.dailyMiB};
    return j.dump(-1,' ',true,Json::error_handler_t::replace);
}
insights::Options decodeOptions(std::wstring_view s) {
    try {
        auto j=Json::parse(fsutil::wideToUtf8(s)); insights::Options o;
        o.defaultSort=std::clamp(j.value("sort",4),0,4); o.quotaNotify=j.value("notify",true);
        o.speedUnit=std::clamp(j.value("unit",0),0,2);
        auto window=j.value("window",1); o.windowMinutes=window==5||window==30?window:1;
        o.resetDay=std::clamp(j.value("reset",1),1,31); o.cycleDays=std::clamp(j.value("days",0),0,365);
        o.anchor=std::clamp(j.value("anchor",0),0,99991231); o.adjustmentCycle=j.value("cycle",0);
        o.correction=std::clamp<int64_t>(j.value("offset",int64_t(0)),-10000000000000000LL,10000000000000000LL);
        o.limit=std::min<uint64_t>(j.value("limit",uint64_t(0)),10000000000000000ULL);
        o.alertCycle=j.value("alertCycle",0); o.alerted=j.value("alerted",0);
        o.burstMiB=j.value("burst",0u); o.matched=j.value("matched",true);
        o.monitorCpu=j.value("cpu",false); o.monitorGpu=j.value("gpu",false);
        o.traySpeed=j.value("tray",false); o.taskbar=j.value("taskbar",false); o.floating=j.value("float",false); o.compact=j.value("compact",false);
        o.autoGroup=j.value("groups",true); o.hideFullscreen=j.value("fullscreen",true);
        o.hidden=j.value("hidden",0u)&30; o.widths=j.value("widths",o.widths);
        for (auto& w:o.widths) w=std::clamp(w,1,10000);
        if (j["rules"].is_object()) for (const auto& [k,v]:j["rules"].items()) {
            if (!v.is_array()||v.size()!=4||!v[0].is_string()||!v[1].is_string()||!v[2].is_boolean()||!v[3].is_number_unsigned()) continue;
            o.rules[fsutil::utf8ToWide(k)]={fsutil::utf8ToWide(v[0].get<std::string>()),fsutil::utf8ToWide(v[1].get<std::string>()),v[2].get<bool>(),v[3].get<unsigned>()};
        }
        return o;
    } catch(const Json::exception&) { return {}; }
}
} // namespace
