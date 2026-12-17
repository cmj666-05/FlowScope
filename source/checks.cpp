#include "core.hpp"
#include <iostream>

int main() {
    Link link;
    link.id = "t1";
    link.bytes = {10, 20};
    Snapshot sample{{100, 150}, {link}};
    Counter counter;
    auto owner = [](const Link&) { return std::wstring(L"C:\\Tools\\curl.exe"); };
    auto gone = [](const Link&) { return std::wstring(); };
    if (!counter.update(sample, owner).empty()) return 1;
    sample.total = {200, 300};
    sample.links.front().bytes = {80, 140};
    auto result = counter.update(sample, gone);
    auto app = result[L"C:\\Tools\\curl.exe"], residual = result[unknown];
    std::cout << "Source: " << app.up << '/' << app.down << "; unresolved: " << residual.up << '/' << residual.down << '\n';
    if (app != Bytes{70, 120} || residual != Bytes{30, 30} || result.size() != 2) return 2;
    Link internal;
    internal.id = "internal";
    internal.process = L"verge-mihomo.exe";
    internal.bytes = {10, 30};
    const auto stray = counter.update({{210, 330}, {internal}}, gone);
    if (stray.size() != 1 || stray.at(unknown) != Bytes{10, 30}) return 3;
    if (!counter.update({{0, 0}, {}}, gone).empty()) return 4;
    std::cout << "PASS: original app attribution, residual, engine exclusion and restart\n";

    struct Target { const char* ip; const char* host; bool external; };
    const Target targets[]{
        {"127.0.0.1", "example.com", false}, {"", "127.0.0.1", false}, {"", "LOCALHOST.", false},
        {"::1", "", false}, {"::ffff:127.0.0.1", "", false}, {"", "[::1]", false},
        {"192.168.1.20", "", false}, {"10.0.0.20", "", false}, {"172.16.1.20", "", false},
        {"100.64.0.1", "", false}, {"169.254.1.20", "", false}, {"fe80::1", "", false},
        {"fd12::5", "", false}, {"", "device.local", false}, {"", "", false},
        {"198.18.0.7", "", false}, {"198.18.0.7", "example.com", true},
        {"", "ab.chatgpt.com", true}, {"93.184.216.34", "", true}, {"2606:4700::1111", "", true},
        // Expanded LAN/internal host suffixes
        {"", "api.internal", false}, {"93.184.216.34", "db.internal", false},
        {"", "git.corp", false}, {"", "host.localdomain", false}, {"", "localdomain", false},
        {"", "portal.intranet", false}, {"", "nas.home", false}, {"", "SERVER.INTERNAL.", false},
        // Underscore in valid public hostnames & malformed dot cases
        {"", "_dmarc.example.com", true}, {"", "cdn_01.cloudfront.net", true},
        {"198.18.0.8", "a_b.service.example.org", true},
        {"", "foo..bar.com", false}, {"", ".example.com", false},
        // IPv6 special-purpose scopes (documentation, benchmark, ORCHID, Teredo, NAT64)
        {"2001:db8::1", "", false},
        {"2001:2::1", "", false}, {"2001:2:0:1234::5", "", false},
        {"2001:10::1", "", false}, {"2001:1f:ffff::1", "", false}, {"2001:20::1", "", false},
        {"64:ff9b::93.184.216.34", "", true},
        {"64:ff9b::192.168.1.1", "", false}, {"64:ff9b::127.0.0.1", "", false},
        {"64:ff9b::198.18.0.5", "", false}, {"64:ff9b::198.18.0.5", "example.com", true},
        {"64:ff9b:1::93.184.216.34", "", false}, {"64:ff9b:1::1", "", false},
        {"2001::1", "", false},
        {"2001:0:4136:e378:8000:63bf:3fff:fdd2", "", false}, // Teredo client = 192.0.2.45 (TEST-NET-1)
        {"2001:0:4136:e378:8000:63bf:a247:27dd", "", true},  // Teredo server 65.54.227.120, client 93.184.216.34
        {"2001:4860:4860::8888", "", true}, {"2400:3200::1", "", true},
    };
    for (const auto& target : targets) {
        if (externalDestination(target.ip, target.host) != target.external) {
            std::cerr << "Wrong destination scope: " << target.ip << ' ' << target.host << '\n';
            return 5;
        }
    }

    auto connection = [](const char* id, const char* ip, const char* host, const wchar_t* path, Bytes count) {
        Link v;
        v.id = id;
        v.destination = ip;
        v.process = path;
        v.bytes = count;
        v.external = externalDestination(ip, host);
        return v;
    };
    auto local = connection("model-local", "127.0.0.1", "", L"codex.exe", {1000, 200});
    auto outbound = connection("proxy-outbound", "", "example.com", L"magpie.exe", {700, 350});
    auto unresolved = connection("public-no-owner", "93.184.216.34", "", L"", {80, 70});
    auto unidentified = connection("destination-missing", "", "", L"codex.exe", {40, 30});
    Bytes external{99, 99};
    Counter proxy;
    proxy.update({{}, {}}, gone, &external);
    if (external != Bytes{}) return 6;
    auto tally = proxy.update({{1870, 680}, {local, outbound, outbound, unresolved, unidentified}}, gone, &external);
    std::cout << "Proxy fixture: Codex " << tally[L"codex.exe"].up << '/' << tally[L"codex.exe"].down
        << ", Magpie " << tally[L"magpie.exe"].up << '/' << tally[L"magpie.exe"].down
        << ", external " << external.up << '/' << external.down << '\n';
    if (tally[L"codex.exe"] != Bytes{1040, 230} || tally[L"magpie.exe"] != Bytes{700, 350} || external != Bytes{780, 420}) return 7;
    proxy.update({{2000, 700}, {local, outbound, unresolved, unidentified}}, gone, &external);
    if (external != Bytes{}) return 8;
    outbound.bytes += {3, 4};
    proxy.update({{2003, 704}, {local, outbound, unresolved}}, gone, &external);
    if (external != Bytes{3, 4}) return 9;
    proxy.update({{0, 0}, {}}, gone, &external);
    if (external != Bytes{}) return 10;
    std::cout << "PASS: external destinations, loopback/LAN exclusion, unresolved-owner inclusion, no residual/double count, and counter restart\n";

    // Test expanded engine() proxy core exclusions
    const wchar_t* proxyCores[]{
        L"verge-mihomo.exe", L"verge-mihomo-alpha", L"C:\\Proxy\\mihomo.EXE", L"mihomo-alpha.exe",
        L"clash.exe", L"clash-meta.exe", L"clash-meta-alpha.exe", L"clash-verge-service.exe",
        L"C:\\Program Files\\Clash Verge\\clash-verge.exe", L"mihomo-party.exe", L"clash-party.exe",
        L"D:/Tools/Clash-Nyanpasu.exe", L"flclash.exe", L"D:\\FlClash\\FlClashCore.exe",
        L"FlClashHelperService.exe", L"sing-box.exe", L"xray.exe",
        L"v2ray.exe", L"v2rayN.exe", L"clash-rs.exe", L"hysteria.exe", L"hysteria2.exe",
        L"nekobox.exe", L"nekobox_core.exe", L"nekoray.exe", L"hiddifycli.exe",
        L"ss-local.exe", L"trojan-go.exe", L"privoxy.exe", L"gost.exe",
    };
    for (const auto* name : proxyCores) {
        if (!engine(name)) {
            std::cerr << "Expected engine() == true\n";
            return 11;
        }
    }
    if (!isProxyCoreProcess(L"D:\\FlClash\\FlClashCore.exe") ||
        !isProxyCoreProcess(L"xray.exe") ||
        !isProxyCoreProcess(L"sing-box.exe") ||
        isProxyCoreProcess(L"FlClashHelperService.exe") ||
        isProxyCoreProcess(L"clash-verge-service.exe") ||
        isProxyCoreProcess(L"chrome.exe")) {
        std::cerr << "Unexpected isProxyCoreProcess() classification\n";
        return 11;
    }
    const wchar_t* normalApps[]{
        L"chrome.exe", L"C:\\Tools\\curl.exe", L"C:\\Program Files\\FlowScope\\FlowScope.exe",
        L"code.exe", L"mihomo-viewer.exe", L"v2ray-helper.exe", unknown, L"",
    };
    for (const auto* name : normalApps) {
        if (engine(name)) {
            std::cerr << "Expected engine() == false\n";
            return 12;
        }
    }
    std::cout << "PASS: expanded proxy engine exclusions\n";

    // Test non-atomic snapshot over-assignment credit carry-over (zero cumulative drift)
    {
        Counter skew;
        Link a;
        a.id = "skew-a";
        a.process = L"C:\\Apps\\app.exe";
        a.bytes = {100, 200};
        if (!skew.update({{1000, 2000}, {a}}, gone).empty()) return 13;

        Bytes cumulative{};
        auto accumulate = [&](const Tally& t) {
            for (const auto& [k, v] : t) cumulative += v;
        };

        // Frame 1: link counter advanced ahead of global totals (over-assigned up by 70, down by 150)
        a.bytes = {220, 350};
        auto f1 = skew.update({{1050, 2000}, {a}}, gone);
        if (f1.size() != 1 || f1[L"C:\\Apps\\app.exe"] != Bytes{120, 150} || f1.contains(unknown)) return 14;
        accumulate(f1);

        // Frame 2: global totals partially catch up (+40/+100), absorbed by carry-over credit (leaving 30/50 credit)
        auto f2 = skew.update({{1090, 2100}, {a}}, gone);
        if (!f2.empty()) return 15;
        accumulate(f2);

        // Frame 3: global totals finish catching up (+60/+100) -> only genuine 30/50 unknown reported
        auto f3 = skew.update({{1150, 2200}, {a}}, gone);
        if (f3.size() != 1 || f3[unknown] != Bytes{30, 50}) return 16;
        accumulate(f3);

        // Cumulative total across frames 1..3 must exactly equal final total - baseline total (150/200)
        if (cumulative != Bytes{150, 200}) return 17;

        // Frame 4: asymmetric directions (up over-assigned by 25 while down has genuine residual 40)
        a.bytes = {270, 360}; // delta: +50 up, +10 down
        auto f4 = skew.update({{1175, 2250}, {a}}, gone); // totalDelta: +25 up, +50 down -> credit.up=25, residual.down=40
        if (f4.size() != 2 || f4[L"C:\\Apps\\app.exe"] != Bytes{50, 10} || f4[unknown] != Bytes{0, 40}) return 18;
        accumulate(f4);

        // Frame 5: another over-assignment on up (+10 more excess -> credit.up=35)
        a.bytes = {290, 360}; // delta: +20 up
        auto f5 = skew.update({{1185, 2250}, {a}}, gone); // totalDelta: +10 up
        if (f5.size() != 1 || f5[L"C:\\Apps\\app.exe"] != Bytes{20, 0}) return 19;
        accumulate(f5);

        // Frame 6: full catch-up (+35 up, 0 down)
        auto f6 = skew.update({{1220, 2250}, {a}}, gone);
        if (!f6.empty()) return 20;
        accumulate(f6);

        // Cumulative must STILL match exact total delta (1220-1000=220, 2250-2000=250)
        if (cumulative != Bytes{220, 250}) return 21;

        // Verify credit is cleared on baseline reset:
        a.bytes = {390, 360}; // +100 up excess
        auto f7 = skew.update({{1220, 2250}, {a}}, gone);
        if (f7.size() != 1 || f7[L"C:\\Apps\\app.exe"] != Bytes{100, 0}) return 22;
        // Restart (total drops to 0) -> clears active_ and credit_
        if (!skew.update({{0, 0}, {}}, gone).empty()) return 23;
        // First real frame after restart should report full residual without being eaten by pre-restart credit
        auto f8 = skew.update({{50, 60}, {}}, gone);
        if (f8.size() != 1 || f8[unknown] != Bytes{50, 60}) return 24;
    }
    std::cout << "PASS: non-atomic over-assignment credit carry-over and baseline reset\n";

    // Test Clash chains proxy classification (only real proxy node chains count)
    if (!proxiedChain({"HK-01", "Auto", "PROXY"})) return 25;
    if (!proxiedChain({"日本节点 02"})) return 26;
    if (proxiedChain({})) return 27;
    if (proxiedChain({"DIRECT"})) return 28;
    if (proxiedChain({"DIRECT", "PROXY"})) return 29;
    if (proxiedChain({"direct", "GlobalDirect"})) return 30;
    if (proxiedChain({"REJECT", "AdBlock"})) return 31;
    if (proxiedChain({"REJECT-DROP"})) return 32;
    if (proxiedChain({"PASS"})) return 33;
    if (proxiedChain({"COMPATIBLE"})) return 34;
    if (proxiedChain({"DNS"})) return 35;

    // Test invariant: engine links never inflate external/proxied traffic and external <= tick total
    {
        Counter c;
        Bytes ext{};
        c.update({{0, 0}, {}}, gone, &ext);
        Link appConn;
        appConn.id = "app-proxy";
        appConn.process = L"C:\\Apps\\chrome.exe";
        appConn.bytes = {100, 200};
        appConn.external = true;

        Link engineConn;
        engineConn.id = "engine-tunnel";
        engineConn.process = L"C:\\Program Files\\Clash Verge\\verge-mihomo.exe";
        engineConn.bytes = {120, 240};
        engineConn.external = true;

        Link strayUnassigned;
        strayUnassigned.id = "stray-proxy";
        strayUnassigned.process = L"";
        strayUnassigned.bytes = {500, 600};
        strayUnassigned.external = true;

        // Global total only advanced by {130, 250} (assigned={100,200}, residual={30,50}).
        // Engine link must be excluded; unassigned proxy link must be bounded by residual {30,50}.
        auto t = c.update({{130, 250}, {appConn, engineConn, strayUnassigned}}, gone, &ext);
        Bytes tickSum{};
        for (const auto& [k, v] : t) tickSum += v;
        if (tickSum != Bytes{130, 250}) return 36;
        if (ext != Bytes{130, 250}) return 37;
        if (ext.up > tickSum.up || ext.down > tickSum.down || ext.total() > tickSum.total()) return 38;
    }
    std::cout << "PASS: proxiedChain classification, engine exclusion, and proxied <= total invariant\n";
}
