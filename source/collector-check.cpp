#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include "core.hpp"
#include <atomic>
#include <cstring>
#include <iostream>
#include <string>
#include <thread>
#include <vector>

namespace {

int gFailures = 0;

void checkImpl(bool cond, const char* expr, int line) {
    if (!cond) {
        std::cerr << "FAIL [line " << line << "]: " << expr << '\n';
        ++gFailures;
    }
}

#define CHECK(...) checkImpl(static_cast<bool>(__VA_ARGS__), #__VA_ARGS__, __LINE__)

void testParseMihomoSnapshotJson() {
    std::wstring err;
    const std::string validJson = R"json({
        "uploadTotal": 1024,
        "downloadTotal": 2048,
        "connections": [
            {
                "id": "conn-1",
                "upload": 100,
                "download": 200,
                "start": "2026-03-15T12:00:00.1234567Z",
                "metadata": {
                    "network": "tcp",
                    "type": "HTTP",
                    "sourceIP": "127.0.0.1",
                    "sourcePort": "54321",
                    "inboundIP": "127.0.0.1",
                    "inboundPort": "7897",
                    "destinationIP": "198.18.0.7",
                    "destinationPort": "443",
                    "host": "example.com",
                    "processPath": "C:\\测试目录\\流量监控\\demo.exe"
                }
            },
            {
                "id": "conn-2",
                "upload": "30",
                "download": 40,
                "start": "2026-03-15T12:00:01Z",
                "metadata": {
                    "network": "udp",
                    "type": "Tun",
                    "sourceIP": "192.168.1.5",
                    "sourcePort": 99999,
                    "destinationIP": "127.0.0.1",
                    "destinationPort": 53,
                    "process": "fallback.exe"
                }
            },
            "ignored-non-object"
        ]
    })json";

    auto snap = parseMihomoSnapshotJson(validJson, &err);
    CHECK(snap.has_value());
    CHECK(err.empty());
    if (snap) {
        CHECK(snap->total == Bytes{1024, 2048});
        CHECK(snap->links.size() == 2);
        if (snap->links.size() == 2) {
            const auto& l0 = snap->links[0];
            CHECK(l0.id == "conn-1");
            CHECK(l0.protocol == "tcp");
            CHECK(l0.type == "HTTP");
            CHECK(l0.source == "127.0.0.1");
            CHECK(l0.sourcePort == 54321);
            CHECK(l0.inbound == "127.0.0.1");
            CHECK(l0.inboundPort == 7897);
            CHECK(l0.destination == "198.18.0.7");
            CHECK(l0.destinationPort == 443);
            CHECK(l0.process == L"C:\\测试目录\\流量监控\\demo.exe");
            CHECK(l0.bytes == Bytes{100, 200});
            CHECK(l0.external);

            const auto& l1 = snap->links[1];
            CHECK(l1.id == "conn-2");
            CHECK(l1.protocol == "udp");
            CHECK(l1.sourcePort == 65535);
            CHECK(l1.destinationPort == 53);
            CHECK(l1.process == L"fallback.exe");
            CHECK(l1.bytes == Bytes{30, 40});
            CHECK(!l1.external);
        }
    }

    // Null or missing connections array is valid (Go serializes nil slice as null)
    auto nullConns = parseMihomoSnapshotJson(R"({"uploadTotal":0,"downloadTotal":0,"connections":null})", &err);
    CHECK(nullConns.has_value());
    CHECK(nullConns && nullConns->links.empty());

    // Explicit Clash chains determine true proxied traffic (DIRECT/REJECT excluded even for public destinations)
    const std::string chainsJson = R"json({
        "uploadTotal": 500,
        "downloadTotal": 900,
        "connections": [
            {
                "id": "proxied",
                "upload": 100,
                "download": 200,
                "chains": ["HK-IEPL-01", "ProxyGroup"],
                "metadata": { "network": "tcp", "destinationIP": "1.1.1.1", "host": "google.com", "process": "chrome.exe" }
            },
            {
                "id": "direct-public",
                "upload": 150,
                "download": 300,
                "chains": ["DIRECT", "Domestic"],
                "metadata": { "network": "tcp", "destinationIP": "110.242.68.66", "host": "www.baidu.com", "process": "chrome.exe" }
            },
            {
                "id": "rejected",
                "upload": 20,
                "download": 10,
                "chains": ["REJECT"],
                "metadata": { "network": "tcp", "destinationIP": "8.8.8.8", "host": "ads.example.com", "process": "chrome.exe" }
            }
        ]
    })json";
    auto chainSnap = parseMihomoSnapshotJson(chainsJson, &err);
    CHECK(chainSnap.has_value());
    if (chainSnap && chainSnap->links.size() == 3) {
        CHECK(chainSnap->basis == Basis::api);
        CHECK(chainSnap->links[0].external);
        CHECK(!chainSnap->links[1].external);
        CHECK(!chainSnap->links[2].external);
    }

    for (const std::string chains : {"null","[]","[null]","[3]",R"(["   "])",R"(["","Group"])"}) {
        const std::string data = R"({"uploadTotal":0,"downloadTotal":4096,"connections":[{"chains":)" +
            chains + R"(,"metadata":{"destinationIP":"8.8.8.8"}},{"chains":)" +
            chains + R"(,"metadata":{"destinationIP":"192.168.1.2"}}]})";
        auto inferred = parseMihomoSnapshotJson(data);
        CHECK(inferred && inferred->basis == Basis::destination && inferred->links.size() == 2 &&
              inferred->links[0].external && !inferred->links[1].external);
    }

    auto missingConns = parseMihomoSnapshotJson(R"({"uploadTotal":5,"downloadTotal":6})", &err);
    CHECK(missingConns.has_value());
    CHECK(missingConns && missingConns->total == Bytes{5, 6} && missingConns->links.empty());

    // Invalid payloads
    CHECK(!parseMihomoSnapshotJson("", &err).has_value() && !err.empty());
    CHECK(!parseMihomoSnapshotJson("[]", &err).has_value() && !err.empty());
    CHECK(!parseMihomoSnapshotJson("{not-json}", &err).has_value() && !err.empty());
    CHECK(!parseMihomoSnapshotJson(R"({"uploadTotal":10})", &err).has_value() && !err.empty());
    CHECK(!parseMihomoSnapshotJson(R"({"uploadTotal":-1,"downloadTotal":0})", &err).has_value() && !err.empty());
    CHECK(!parseMihomoSnapshotJson(R"({"uploadTotal":"10","downloadTotal":0})", &err).has_value() && !err.empty());

    std::cout << "PASS: parseMihomoSnapshotJson\n";
}

void testExtractHttpBody() {
    int status = 0;
    std::wstring err;

    // HTTP/1.0 200 OK
    auto b1 = extractHttpBody("HTTP/1.0 200 OK\r\nContent-Type: application/json\r\n\r\n{\"a\":1}", &status, &err);
    CHECK(b1.has_value() && *b1 == "{\"a\":1}");
    CHECK(status == 200 && err.empty());

    // HTTP/1.1 200 (empty reason phrase)
    auto b2 = extractHttpBody("HTTP/1.1 200\r\nContent-Length: 2\r\n\r\n{}", &status, &err);
    CHECK(b2.has_value() && *b2 == "{}");
    CHECK(status == 200 && err.empty());

    // Chunked with mixed-case header, extensions, multiple chunks, hex upper/lower, and trailers
    const std::string chunked =
        "HTTP/1.1 200 OK\r\n"
        "tRaNsFeR-eNcOdInG: gzip, CHUNKED\r\n"
        "X-Test: 1\r\n"
        "\r\n"
        "5;ext=1;foo=\"bar\"\r\n"
        "Hello\r\n"
        "a ;bws=ok\r\n"
        ", FlowScop\r\n"
        "1\r\n"
        "e\r\n"
        "0;last=yes\r\n"
        "X-Trailer: done\r\n"
        "\r\n";
    auto b3 = extractHttpBody(chunked, &status, &err);
    CHECK(b3.has_value() && *b3 == "Hello, FlowScope");
    CHECK(status == 200 && err.empty());

    // Empty chunked body
    auto bEmptyChunk = extractHttpBody("HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n0\r\n\r\n", &status, &err);
    CHECK(bEmptyChunk.has_value() && bEmptyChunk->empty());
    CHECK(status == 200);

    // 401 Unauthorized (both 1.0 and 1.1)
    auto b401a = extractHttpBody("HTTP/1.1 401 Unauthorized\r\n\r\n{\"message\":\"Unauthorized\"}", &status, &err);
    CHECK(!b401a.has_value() && status == 401 && err.find(L"401") != std::wstring::npos);

    auto b401b = extractHttpBody("HTTP/1.0 401 Unauthorized\r\n\r\n", &status, &err);
    CHECK(!b401b.has_value() && status == 401 && err.find(L"401") != std::wstring::npos);

    // Non-200 status codes
    auto b403 = extractHttpBody("HTTP/1.1 403 Forbidden\r\n\r\n", &status, &err);
    CHECK(!b403.has_value() && status == 403 && !err.empty());

    auto b500 = extractHttpBody("HTTP/1.1 500 Internal Server Error\r\n\r\nerr", &status, &err);
    CHECK(!b500.has_value() && status == 500 && err.find(L"500") != std::wstring::npos);

    // Malformed responses
    CHECK(!extractHttpBody("", &status, &err).has_value() && status == 0);
    CHECK(!extractHttpBody("HTTP/1.1 200 OK\r\nno-end", &status, &err).has_value());
    CHECK(!extractHttpBody("HTTP/2 200 OK\r\n\r\n{}", &status, &err).has_value());
    CHECK(!extractHttpBody("HTTP/1.1 20 OK\r\n\r\n{}", &status, &err).has_value());
    CHECK(!extractHttpBody("HTTP/1.1 2000 OK\r\n\r\n{}", &status, &err).has_value());
    CHECK(!extractHttpBody("HTTP/1.1 20a OK\r\n\r\n{}", &status, &err).has_value());
    CHECK(!extractHttpBody("HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n5\r\nhello\r\n", &status, &err).has_value());
    CHECK(!extractHttpBody("HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n5\r\nhelloXX0\r\n\r\n", &status, &err).has_value());
    CHECK(!extractHttpBody("HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\nzz\r\nhi\r\n0\r\n\r\n", &status, &err).has_value());
    CHECK(!extractHttpBody("HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n;onlyext\r\n0\r\n\r\n", &status, &err).has_value());
    CHECK(!extractHttpBody("HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n0\r\n", &status, &err).has_value());

    std::cout << "PASS: extractHttpBody\n";
}

void testParseGoTimestampFileTime() {
    const uint64_t baseZ = parseGoTimestampFileTime("2026-03-15T12:00:00Z");
    CHECK(baseZ > 0);
    CHECK(parseGoTimestampFileTime("2026-03-15t12:00:00z") == baseZ);
    CHECK(parseGoTimestampFileTime("2026-03-15T20:00:00+08:00") == baseZ);
    CHECK(parseGoTimestampFileTime("2026-03-15T06:30:00-05:30") == baseZ);
    CHECK(parseGoTimestampFileTime("2026-03-15T12:00:00+00:00") == baseZ);
    CHECK(parseGoTimestampFileTime("2026-03-15T12:00:00-00:00") == baseZ);

    // Fractional digits (1, 3, 7, 9 digits)
    CHECK(parseGoTimestampFileTime("2026-03-15T12:00:00.5Z") == baseZ + 5000000ULL);
    CHECK(parseGoTimestampFileTime("2026-03-15T12:00:00.123Z") == baseZ + 1230000ULL);
    CHECK(parseGoTimestampFileTime("2026-03-15T12:00:00.1234567Z") == baseZ + 1234567ULL);
    CHECK(parseGoTimestampFileTime("2026-03-15T12:00:00.123456789Z") == baseZ + 1234567ULL);
    CHECK(parseGoTimestampFileTime("2026-03-15T20:00:00.123456789+08:00") == baseZ + 1234567ULL);
    CHECK(parseGoTimestampFileTime("2026-03-15T06:30:00.250-05:30") == baseZ + 2500000ULL);

    // Next second is exactly +10,000,000 ticks (1s = 10^7 * 100ns)
    CHECK(parseGoTimestampFileTime("2026-03-15T12:00:01Z") == baseZ + 10000000ULL);

    // Invalid formats must all return 0
    const char* invalid[]{
        "",
        "2026-03-15T12:00:00",
        "2026-03-15T12:00:00.Z",
        "2026-03-15T12:00:00X123Z",
        "2026-03-15T12:00:00,123Z",
        "2026-03-15T12:00:00.1234567890Z",
        "2026-03-15T12:00:00.12aZ",
        "2026-03-15T12:00:00Zextra",
        "2026-03-15T12:00:00+08:00extra",
        "2026-03-15T12:00:00+24:00",
        "2026-03-15T12:00:00-05:60",
        "2026-03-15T12:00:00+0800",
        "2026-02-30T12:00:00Z",
        "2026-3-5T12:00:00Z",
        "1600-01-01T00:00:00Z",
        "1601-01-01T00:00:00+01:00",
        "2026/03/15T12:00:00Z",
        "2026-03-15 12:00:00Z",
    };
    for (const char* s : invalid) {
        if (parseGoTimestampFileTime(s) != 0) {
            std::cerr << "Expected invalid timestamp to return 0: " << s << '\n';
            ++gFailures;
        }
    }

    std::cout << "PASS: parseGoTimestampFileTime\n";
}

void testCollectorOptionsAndMockHttp() {
    // Orphan ETW cleanup should be safe regardless of elevation
    cleanupOrphanEtwSessions();

    // Error handling without exceptions for bad endpoints / missing pipe
    {
        CollectorOptions opts;
        opts.clash.endpoint = L"https://127.0.0.1:9090";
        Collector c(false, opts);
        auto t1 = c.poll();
        CHECK(!t1.live && !t1.status.empty());

        opts.clash.endpoint = L"ftp://127.0.0.1:9090";
        c.updateOptions(opts);
        auto t2 = c.poll();
        CHECK(!t2.live && !t2.status.empty());

        opts.clash.endpoint = L"\\\\.\\pipe\\flowscope-nonexistent-unit-test-pipe-99999";
        c.updateOptions(opts);
        auto t3 = c.poll();
        CHECK(!t3.live && !t3.status.empty());

        c.reset();
    }

    // Global Collector options lifecycle (updateOptions / reset) without requiring admin elevation
    {
        CollectorOptions opts;
        opts.excludeLoopback = true;
        Collector globalCollector(true, opts);
        opts.excludeLoopback = false;
        globalCollector.updateOptions(opts);
        opts.excludeLoopback = true;
        globalCollector.updateOptions(opts);
        globalCollector.reset();
    }

    // End-to-end loopback HTTP mock server over Winsock (verifies TCP client, Bearer secret sanitization, chunked response, updateOptions)
    WSADATA wsaData{};
    CHECK(WSAStartup(MAKEWORD(2, 2), &wsaData) == 0);
    SOCKET listenSock = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    CHECK(listenSock != INVALID_SOCKET);
    if (listenSock != INVALID_SOCKET) {
        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        addr.sin_port = 0;
        CHECK(bind(listenSock, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0);
        int addrLen = sizeof(addr);
        CHECK(getsockname(listenSock, reinterpret_cast<sockaddr*>(&addr), &addrLen) == 0);
        CHECK(listen(listenSock, 4) == 0);
        const unsigned short port = ntohs(addr.sin_port);

        std::vector<std::string> receivedRequests;
        std::thread server([listenSock, &receivedRequests]() {
            const std::string body1 =
                R"({"uploadTotal":1000,"downloadTotal":2000,"connections":[{"id":"c1","upload":100,"download":200,"start":"2026-03-15T12:00:00Z","metadata":{"network":"tcp","type":"HTTP","destinationIP":"93.184.216.34","host":"example.com","processPath":"C:\\Apps\\demo.exe"}}]})";
            const std::string body2 =
                R"({"uploadTotal":1300,"downloadTotal":2500,"connections":[{"id":"c1","upload":250,"download":500,"start":"2026-03-15T12:00:00Z","metadata":{"network":"tcp","type":"HTTP","destinationIP":"93.184.216.34","host":"example.com","processPath":"C:\\Apps\\demo.exe"}}]})";

            auto makeChunked = [](const std::string& body) {
                char hexBuf[32];
                const size_t half = body.size() / 2;
                std::string out = "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\nTransfer-Encoding: chunked\r\n\r\n";
                std::snprintf(hexBuf, sizeof(hexBuf), "%zx", half);
                out += std::string(hexBuf) + ";ext=1\r\n" + body.substr(0, half) + "\r\n";
                std::snprintf(hexBuf, sizeof(hexBuf), "%zx", body.size() - half);
                out += std::string(hexBuf) + "\r\n" + body.substr(half) + "\r\n0\r\n\r\n";
                return out;
            };

            for (int reqIdx = 0; reqIdx < 3; ++reqIdx) {
                SOCKET client = accept(listenSock, nullptr, nullptr);
                if (client == INVALID_SOCKET) break;
                std::string req;
                char buf[2048];
                while (req.find("\r\n\r\n") == std::string::npos) {
                    const int n = recv(client, buf, sizeof(buf), 0);
                    if (n <= 0) break;
                    req.append(buf, size_t(n));
                }
                receivedRequests.push_back(req);
                std::string resp;
                if (req.find("Authorization: Bearer s3cr3t-tok\r\n") == std::string::npos) {
                    resp = "HTTP/1.1 401 Unauthorized\r\nContent-Length: 26\r\n\r\n{\"message\":\"Unauthorized\"}";
                } else if (reqIdx == 1) {
                    resp = makeChunked(body1);
                } else {
                    resp = makeChunked(body2);
                }
                send(client, resp.data(), int(resp.size()), 0);
                shutdown(client, SD_SEND);
                closesocket(client);
            }
        });

        CollectorOptions opts;
        opts.clash.endpoint = L"http://127.0.0.1:" + std::to_wstring(port);
        opts.clash.secret = L"wrong";
        Collector c(false, opts);

        // Tick 1: wrong secret -> 401
        auto t1 = c.poll();
        CHECK(!t1.live);
        CHECK(t1.status.find(L"401") != std::wstring::npos);

        // Update secret (with embedded CR/LF that must be stripped!)
        opts.clash.secret = L"s3cr3t-\r\ntok";
        c.updateOptions(opts);

        // Tick 2: baseline snapshot (live, empty tally)
        auto t2 = c.poll();
        CHECK(t2.live);
        CHECK(t2.bytes.empty());

        // Tick 3: delta snapshot
        auto t3 = c.poll();
        CHECK(t3.live);
        CHECK(t3.bytes.size() == 2);
        CHECK(t3.bytes[L"C:\\Apps\\demo.exe"] == Bytes{150, 300});
        CHECK(t3.bytes[unknown] == Bytes{150, 200});
        CHECK(t3.basis == Basis::destination);
        CHECK(t3.external == Bytes{150, 300});

        closesocket(listenSock);
        server.join();

        CHECK(receivedRequests.size() == 3);
        if (receivedRequests.size() == 3) {
            CHECK(receivedRequests[1].find("GET /connections HTTP/1.1\r\n") == 0);
            CHECK(receivedRequests[1].find("Authorization: Bearer s3cr3t-tok\r\n") != std::string::npos);
        }
    }
    WSACleanup();

    // Ensure collector NEVER loads winhttp.dll
    CHECK(GetModuleHandleW(L"winhttp.dll") == nullptr);

    std::cout << "PASS: Collector options lifecycle and mock HTTP polling\n";
}

void testUniversalProxyMatchingAndParsing() {
    // Windows ProxyServer string parsing
    {
        const auto p1 = parseWindowsProxyServerString(L"127.0.0.1:7890");
        CHECK(p1.size() == 1 && p1[0] == ProxyTarget{L"127.0.0.1", 7890});

        const auto p2 = parseWindowsProxyServerString(
            L"http=127.0.0.1:7890;https=127.0.0.1:7890;socks=127.0.0.1:7891");
        CHECK(p2.size() == 2);
        CHECK(p2[0] == ProxyTarget{L"127.0.0.1", 7890});
        CHECK(p2[1] == ProxyTarget{L"127.0.0.1", 7891});

        const auto p3 = parseWindowsProxyServerString(L"http=http://localhost:10809;https=https://[::1]:7897");
        CHECK(p3.size() == 2);
        CHECK(p3[0] == ProxyTarget{L"localhost", 10809});
        CHECK(p3[1] == ProxyTarget{L"::1", 7897});

        CHECK(parseWindowsProxyServerString(L"").empty());
        CHECK(parseWindowsProxyServerString(L"127.0.0.1:0").empty());
        CHECK(parseWindowsProxyServerString(L"127.0.0.1:70000").empty());
    }

    // Manual proxy endpoint setting parsing (distinct from Clash HTTP/Pipe API)
    {
        auto t1 = parseProxyTargetEndpoint(L"127.0.0.1:7890");
        CHECK(t1 && *t1 == ProxyTarget{L"127.0.0.1", 7890});
        auto t2 = parseProxyTargetEndpoint(L"[::1]:10808");
        CHECK(t2 && *t2 == ProxyTarget{L"::1", 10808});
        auto t3 = parseProxyTargetEndpoint(L"proxy://192.168.1.5:7890/");
        CHECK(t3 && *t3 == ProxyTarget{L"192.168.1.5", 7890});
        auto t4 = parseProxyTargetEndpoint(L"socks5://localhost:10808");
        CHECK(t4 && *t4 == ProxyTarget{L"localhost", 10808});

        // Clash API / invalid schemes must NOT parse as bare proxy targets
        CHECK(!parseProxyTargetEndpoint(L"http://127.0.0.1:9090").has_value());
        CHECK(!parseProxyTargetEndpoint(L"https://127.0.0.1:9090").has_value());
        CHECK(!parseProxyTargetEndpoint(L"ftp://127.0.0.1:9090").has_value());
        CHECK(!parseProxyTargetEndpoint(L"\\\\.\\pipe\\verge-mihomo-1").has_value());
        CHECK(!parseProxyTargetEndpoint(L"").has_value());
    }

    // Pipe candidate filtering: allow real Clash/Mihomo pipes, exclude service/helper IPC pipes
    {
        CHECK(isProxyPipeCandidateName(L"verge-mihomo-production-abc"));
        CHECK(isProxyPipeCandidateName(L"mihomo-party-123"));
        CHECK(isProxyPipeCandidateName(L"clash-nyanpasu-1"));
        CHECK(isProxyPipeCandidateName(L"\\\\.\\pipe\\clash-meta"));
        CHECK(!isProxyPipeCandidateName(L"clash-verge-service"));
        CHECK(!isProxyPipeCandidateName(L"mihomo-service"));
        CHECK(!isProxyPipeCandidateName(L"clash-helper"));
        CHECK(!isProxyPipeCandidateName(L"FlClashCore_1007190f"));
    }

    // TUN adapter classification
    {
        CHECK(isProxyTunAdapter(L"FlClash", L"Wintun Userspace Tunnel"));
        CHECK(isProxyTunAdapter(L"vgate0", L"Rust Wintun Tunnel Tunnel"));
        CHECK(isProxyTunAdapter(L"Mihomo", L"Wintun Userspace Tunnel"));
        CHECK(isProxyTunAdapter(L"sing-tun", L"sing-box TUN"));
        CHECK(isProxyTunAdapter(L"wg0", L"WireGuard Tunnel"));
        CHECK(!isProxyTunAdapter(L"以太网 3", L"Realtek Gaming GbE Family Controller"));
        CHECK(!isProxyTunAdapter(L"WLAN 2", L"Intel(R) Wi-Fi 6E AX211 160MHz"));
        CHECK(!isProxyTunAdapter(L"VMware Network Adapter VMnet8", L"VMware Virtual Ethernet Adapter for VMnet8"));
        CHECK(!isProxyTunAdapter(L"vEthernet (WSL (Hyper-V firewall))", L"Hyper-V Virtual Ethernet Adapter"));
        CHECK(!isProxyTunAdapter(L"蓝牙网络连接", L"Bluetooth Device (Personal Area Network)"));
    }

    // ETW packet matching for local proxy ports, wildcard listeners, remote LAN proxies, IPv6/v4-mapped, and TUN
    {
        ProxyMatchRules rules;
        rules.active = true;
        rules.excludedPids = {68680};

        // FlClash local proxy on 127.0.0.1:7890
        ProxyEndpointRule epLocal{};
        epLocal.port = 7890;
        epLocal.family = AF_INET;
        epLocal.ip[0] = 127; epLocal.ip[1] = 0; epLocal.ip[2] = 0; epLocal.ip[3] = 1;
        rules.endpoints.push_back(epLocal);

        // Wildcard proxy on 0.0.0.0:10808
        ProxyEndpointRule epWild{};
        epWild.port = 10808;
        epWild.family = AF_INET;
        epWild.wildcardLocal = true;
        rules.endpoints.push_back(epWild);

        // Local LAN IP 192.168.2.8
        ProxyIpAddr lanIp{AF_INET, {192, 168, 2, 8}};
        rules.localMachineIps.push_back(lanIp);

        // TUN adapter IP 172.19.0.1
        ProxyIpAddr tunIp{AF_INET, {172, 19, 0, 1}};
        rules.tunIps.push_back(tunIp);

        const unsigned char loop4[4]{127, 0, 0, 1};
        const unsigned char lan4[4]{192, 168, 2, 8};
        const unsigned char pub4[4]{93, 184, 216, 34};
        const unsigned char tun4[4]{172, 19, 0, 1};
        const unsigned char fakeIp4[4]{198, 18, 0, 7};
        const unsigned char mcast4[4]{224, 0, 0, 251};
        const unsigned char mappedLoop6[16]{0,0,0,0, 0,0,0,0, 0,0,0xFF,0xFF, 127,0,0,1};

        // Excluded proxy core PID
        CHECK(rules.isExcludedPid(68680));
        CHECK(!rules.isExcludedPid(12345));

        // Send and Recv to/from 127.0.0.1:7890 both match (regardless of saddr/daddr convention)
        CHECK(rules.matchesPacket(false, loop4, loop4, 7890, 54321));
        CHECK(rules.matchesPacket(false, loop4, loop4, 54321, 7890));
        // IPv4-mapped IPv6 ::ffff:127.0.0.1:7890 also matches
        CHECK(rules.matchesPacket(true, mappedLoop6, mappedLoop6, 7890, 54321));
        // Unrelated loopback port must NOT match
        CHECK(!rules.matchesPacket(false, loop4, loop4, 8080, 54321));

        // Wildcard 0.0.0.0:10808 matches loopback and local LAN IP, but NOT remote public IP on port 10808
        CHECK(rules.matchesPacket(false, loop4, loop4, 10808, 50000));
        CHECK(rules.matchesPacket(false, lan4, lan4, 10808, 50000));
        CHECK(!rules.matchesPacket(false, pub4, lan4, 10808, 50000));

        // Direct internet traffic on Ethernet must NOT match
        CHECK(!rules.matchesPacket(false, pub4, lan4, 443, 55000));
        CHECK(!rules.matchesPacket(false, lan4, pub4, 55000, 443));

        // TUN traffic (both public IP and Mihomo/FlClash Fake-IP 198.18.x.x) matches Send & Recv
        CHECK(rules.matchesPacket(false, pub4, tun4, 443, 56000));
        CHECK(rules.matchesPacket(false, tun4, pub4, 56000, 443));
        CHECK(rules.matchesPacket(false, fakeIp4, tun4, 443, 56001));
        CHECK(rules.matchesPacket(false, tun4, fakeIp4, 56001, 443));
        // Multicast / loopback noise on TUN must NOT match
        CHECK(!rules.matchesPacket(false, mcast4, tun4, 5353, 5353));
        CHECK(!rules.matchesPacket(false, loop4, tun4, 53, 56002));
    }

    // Smoke-test live environment inspection (safe with or without elevation)
    const auto env = inspectLocalProxyEnvironment();
    (void)env;

    std::cout << "PASS: universal proxy parsing, TUN detection, and ETW packet matching\n";
}

void testEtwBucketQueueWatermark() {
    // Repro: steady 64 MiB/s stream delivered in erratic ~1000ms ETW FlushTimer waves
    // while poller jitters across the 1s delivery boundary (e.g. 3980 -> 5010 -> 5980 -> 6980).
    // With the 1500ms watermark, every steady-state tick must stay strictly flat at 64.0 MiB/s.
    constexpr uint64_t kBytesPer100ms = 64ULL * 1024 * 1024 / 10; // 6.4 MiB / 100ms
    const std::wstring app = L"C:\\Apps\\downloader.exe";

    EtwBucketQueue q;
    q.reset(10000);

    uint64_t nextEmitMs = 10000;
    uint64_t totalInjected = 0;
    uint64_t totalDrained = 0;

    auto deliverWaveUpTo = [&](uint64_t upToMs) {
        while (nextEmitMs < upToMs) {
            q.add(nextEmitMs + 25, app, Bytes{0, kBytesPer100ms});
            totalInjected += kBytesPer100ms;
            nextEmitMs += 100;
        }
    };

    // Simulate 20 seconds with jittered ETW 1s FlushTimer arrivals and jittered poll times crossing boundaries
    const int pollJitter[20]{-20, 10, -20, 40, -30, 15, -25, 65, -20, 5, -15, 55, -25, 20, -10, 45, -30, 10, -20, 0};
    const int flushJitter[20]{0, 40, -30, 80, 10, -20, 90, 20, -10, 60, 0, 110, -20, 30, 50, -10, 70, 0, 20, 0};

    uint64_t nextFlushWave = 11000;
    for (int sec = 1; sec <= 20; ++sec) {
        const uint64_t pollNow = 10000ULL + uint64_t(sec) * 1000ULL + uint64_t(int64_t(pollJitter[sec - 1]));
        while (nextFlushWave + uint64_t(int64_t(flushJitter[(nextFlushWave / 1000 - 11) % 20])) <= pollNow) {
            deliverWaveUpTo(nextFlushWave);
            nextFlushWave += 1000;
        }
        double spanSec = 0.0;
        Tally t = q.drain(pollNow, &spanSec);
        uint64_t down = t.contains(app) ? t[app].down : 0ULL;
        totalDrained += down;
        if (sec >= 3) {
            CHECK(spanSec >= 0.85 && spanSec <= 1.15);
            const double rateMiB = (double(down) / spanSec) / double(1024 * 1024);
            CHECK(rateMiB >= 63.9 && rateMiB <= 64.1);
        }
    }

    // Drain remaining watermark tail after advancing past all delivered events -> 100% byte conservation
    deliverWaveUpTo(31000);
    double tailSpan = 0.0;
    Tally tail = q.drain(35000, &tailSpan);
    if (tail.contains(app)) totalDrained += tail[app].down;
    CHECK(totalDrained == totalInjected);
    CHECK(q.empty());

    // Bounded memory folding when unpolled for > kMaxPendingBuckets (still 100% byte conservation)
    {
        EtwBucketQueue bounded;
        uint64_t expected = 0;
        for (uint64_t i = 0; i < EtwBucketQueue::kMaxPendingBuckets + 150; ++i) {
            bounded.add(100000ULL + i * EtwBucketQueue::kBucketMs, app, Bytes{10, 20});
            expected += 20;
        }
        CHECK(bounded.bucketCount() <= EtwBucketQueue::kMaxPendingBuckets);
        Tally all = bounded.drain(500000ULL, nullptr);
        CHECK(all.contains(app) && all[app].down == expected);
    }

    // The graph has one sample, but the database needs one part on each side
    // of the minute boundary, including a stop before the normal watermark.
    EtwBucketQueue split;
    split.reset(118000);
    split.add(119999,app,{7,13});
    split.add(120000,app,{3,17});
    EtwWindow window;
    auto combined=split.drain(121700,nullptr,&window);
    CHECK(combined[app]==Bytes{10,30});
    CHECK(window.throughMs==120200 && window.minutes.size()==2);
    if (window.minutes.size()==2) {
        CHECK(window.minutes[0].utcMs==119900 && window.minutes[0].bytes.at(app)==Bytes{7,13});
        CHECK(window.minutes[1].utcMs==120000 && window.minutes[1].bytes.at(app)==Bytes{3,17});
    }
    split.reset(150000);
    for (unsigned i=0;i<20;i++) split.add(150000+i*100,app,{0,1048576});
    CHECK(split.drain(152000).at(app).down==5*1048576);
    CHECK(split.finish(152000,nullptr,&window).at(app).down==15*1048576);
    CHECK(split.finish(152000).empty());
    split.add(152001,app,{4,5});
    CHECK(split.empty());
    split.reset(153055);
    split.add(153054,app,{1,2});
    split.add(153055,app,{3,4});
    split.add(153100,app,{5,6});
    CHECK(split.finish(153100).at(app)==Bytes{3,4});
    CHECK(split.empty());

    std::cout << "PASS: EtwBucketQueue watermark stability, byte conservation, and bounded memory\n";
}

} // namespace

int main() {
    testParseMihomoSnapshotJson();
    testExtractHttpBody();
    testParseGoTimestampFileTime();
    testUniversalProxyMatchingAndParsing();
    testEtwBucketQueueWatermark();
    testCollectorOptionsAndMockHttp();
    if (gFailures != 0) {
        std::cerr << "FAILED with " << gFailures << " error(s)\n";
        return 1;
    }
    std::cout << "ALL COLLECTOR CHECKS PASSED\n";
    return 0;
}
