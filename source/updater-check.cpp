#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>

#include "platform.hpp"
#include "updater.hpp"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <thread>
#include <vector>

namespace {

int gFailures = 0;

void check(bool cond, const char* expr, int line) {
    if (!cond) {
        std::cerr << "FAIL [line " << line << "]: " << expr << "\n";
        ++gFailures;
    }
}

#define CHECK(expr) check((expr), #expr, __LINE__)

void testSemVer() {
    const auto current = parseSemVer(kAppVersion);
    CHECK(current && current->major == FLOWSCOPE_VER_MAJOR && current->minor == FLOWSCOPE_VER_MINOR &&
          current->patch == FLOWSCOPE_VER_PATCH && !current->isPrerelease());

    auto v126 = parseSemVer(L"1.2.6");
    auto v130 = parseSemVer(L"v1.3.0");
    auto v130Upper = parseSemVer(L"  V1.3.0+build.2026  ");
    auto v1100 = parseSemVer(L"1.10.0");
    auto v140Beta1 = parseSemVer(L"1.4.0-beta.1");
    auto v140Beta2 = parseSemVer(L"1.4.0-beta.2");
    auto v140Beta11 = parseSemVer(L"1.4.0-beta.11");
    auto v140Alpha = parseSemVer(L"1.4.0-alpha");
    auto v140Alpha1 = parseSemVer(L"1.4.0-alpha.1");
    auto v140Num = parseSemVer(L"1.4.0-1");
    auto v140 = parseSemVer(L"1.4.0");

    CHECK(v126.has_value() && v126->toString() == L"1.2.6");
    CHECK(v130.has_value() && v130->toString() == L"1.3.0");
    CHECK(v130Upper.has_value() && v130Upper->toString() == L"1.3.0");
    CHECK(v1100.has_value() && v1100->major == 1 && v1100->minor == 10 && v1100->patch == 0);
    CHECK(v140Beta1.has_value() && v140Beta1->isPrerelease() && v140Beta1->toString() == L"1.4.0-beta.1");
    CHECK(v140.has_value() && !v140->isPrerelease());

    CHECK(compareSemVer(*v126, *v130) < 0);
    CHECK(compareSemVer(*v130, *v130Upper) == 0);
    CHECK(compareSemVer(*v130, *v1100) < 0);
    CHECK(compareSemVer(*v1100, *v140) > 0);
    CHECK(compareSemVer(*v140Num, *v140Alpha) < 0);
    CHECK(compareSemVer(*v140Alpha, *v140Alpha1) < 0);
    CHECK(compareSemVer(*v140Alpha1, *v140Beta1) < 0);
    CHECK(compareSemVer(*v140Beta1, *v140Beta2) < 0);
    CHECK(compareSemVer(*v140Beta2, *v140Beta11) < 0);
    CHECK(compareSemVer(*v140Beta11, *v140) < 0);
    CHECK(compareSemVer(*v140, *v140Beta1) > 0);

    CHECK(isNewerVersion(L"v1.4.0", L"1.3.0"));
    CHECK(isNewerVersion(L"1.10.0", L"1.3.0"));
    CHECK(isNewerVersion(L"1.4.0", L"1.4.0-beta.1"));
    CHECK(!isNewerVersion(L"1.3.0", L"1.3.0"));
    CHECK(!isNewerVersion(L"1.2.6", L"1.3.0"));
    CHECK(!isNewerVersion(L"1.3.0-rc.1", L"1.3.0"));
    CHECK(!isNewerVersion(L"not-a-version", L"1.3.0"));

    CHECK(isSameVersion(L"v1.4.0", L"1.4.0"));
    CHECK(isSameVersion(L"1.4.0+meta", L"V1.4.0"));
    CHECK(!isSameVersion(L"1.4.0", L"1.4.1"));

    // Malformed version rejections
    const wchar_t* badVersions[] = {
        L"", L"   ", L"v", L"1", L"1.2", L"1.2.3.4", L"01.2.3", L"1.02.3",
        L"1.2.03", L"1.2.3-", L"1.2.3-alpha..1", L"1.2.3-.alpha", L"1.2.3-01",
        L"1.2.3+", L"1.2.3+a..b", L"-1.2.3", L"1.-2.3", L"1.2.a", L"vv1.3.0",
        L"999999999999.0.0", L"1.2.3 beta"
    };
    for (const auto* bad : badVersions) {
        CHECK(!parseSemVer(bad).has_value());
    }
}

void testUrlNormalizationAndSafety() {
    CHECK(std::wstring(kDefaultUpdateSourceUrl) == L"https://flow.cmjjj.com/flowscope/latest.json");
    CHECK(isSafeHttpUrl(kDefaultUpdateSourceUrl));
    auto nDefault = normalizeUpdateSourceUrl(kDefaultUpdateSourceUrl);
    CHECK(nDefault && *nDefault == kDefaultUpdateSourceUrl);

    auto n1 = normalizeUpdateSourceUrl(L"octocat/FlowScope");
    CHECK(n1 && *n1 == L"https://api.github.com/repos/octocat/FlowScope/releases/latest");

    auto n2 = normalizeUpdateSourceUrl(L"  octocat/FlowScope.git  ");
    CHECK(n2 && *n2 == L"https://api.github.com/repos/octocat/FlowScope/releases/latest");

    auto n3 = normalizeUpdateSourceUrl(L"https://github.com/octocat/FlowScope");
    CHECK(n3 && *n3 == L"https://api.github.com/repos/octocat/FlowScope/releases/latest");

    auto n4 = normalizeUpdateSourceUrl(L"https://github.com/octocat/FlowScope/");
    CHECK(n4 && *n4 == L"https://api.github.com/repos/octocat/FlowScope/releases/latest");

    auto n5 = normalizeUpdateSourceUrl(L"https://github.com/octocat/FlowScope/releases/latest");
    CHECK(n5 && *n5 == L"https://api.github.com/repos/octocat/FlowScope/releases/latest");

    auto n6 = normalizeUpdateSourceUrl(L"github.com/octocat/FlowScope");
    CHECK(n6 && *n6 == L"https://api.github.com/repos/octocat/FlowScope/releases/latest");

    auto n7 = normalizeUpdateSourceUrl(L"https://api.github.com/repos/octocat/FlowScope/releases/latest");
    CHECK(n7 && *n7 == L"https://api.github.com/repos/octocat/FlowScope/releases/latest");

    auto n8 = normalizeUpdateSourceUrl(L"https://github.com/octocat/FlowScope/releases/download/v1.4.0/update.json");
    CHECK(n8 && *n8 == L"https://github.com/octocat/FlowScope/releases/download/v1.4.0/update.json");

    auto n9 = normalizeUpdateSourceUrl(L"http://127.0.0.1:18080/update-new.json");
    CHECK(n9 && *n9 == L"http://127.0.0.1:18080/update-new.json");

    auto n10 = normalizeUpdateSourceUrl(L"http://localhost:8080/manifest.json?v=1");
    CHECK(n10 && *n10 == L"http://localhost:8080/manifest.json?v=1");

    CHECK(isSafeHttpUrl(L"https://example.com/FlowScope-v1.4.0.exe"));
    CHECK(isSafeHttpUrl(L"http://127.0.0.1:8080/update.json"));
    CHECK(isSafeHttpUrl(L"http://[::1]:8080/update.json"));

    const wchar_t* unsafeInputs[] = {
        L"",
        L"   ",
        L"file:///C:/Windows/system32/cmd.exe",
        L"javascript:alert(1)",
        L"cmd.exe",
        L"cmd.exe /c calc",
        L"C:\\Windows\\System32\\calc.exe",
        L"ftp://example.com/update.json",
        L"https://example.com/has space",
        L"https://example.com/line\nbreak",
        L"https://example.com/tab\there",
        L"https://example.com/quote\"test",
        L"https://example.com/back\\slash",
        L"https://user:pass@example.com/update.json",
        L"http://",
        L"https://",
        L"../local/file",
        L"onlyonepart",
        L"a/b/c"
    };
    for (const auto* bad : unsafeInputs) {
        CHECK(!isSafeHttpUrl(bad));
        CHECK(!isHttpsOrLoopbackUrl(bad));
        CHECK(!isDirectExecutableUrl(bad));
        CHECK(!normalizeUpdateSourceUrl(bad).has_value());
    }

    // HTTPS / loopback URL policy
    CHECK(isHttpsOrLoopbackUrl(L"https://example.com/FlowScope-v1.4.0.exe"));
    CHECK(isHttpsOrLoopbackUrl(L"https://flow.cmjjj.com/flowscope/latest.json"));
    CHECK(isHttpsOrLoopbackUrl(L"http://127.0.0.1:8080/payload.exe"));
    CHECK(isHttpsOrLoopbackUrl(L"http://127.0.0.2/payload.exe"));
    CHECK(isHttpsOrLoopbackUrl(L"http://localhost:8080/payload.exe"));
    CHECK(isHttpsOrLoopbackUrl(L"http://[::1]:8080/payload.exe"));
    CHECK(!isHttpsOrLoopbackUrl(L"http://example.com/FlowScope-v1.4.0.exe"));
    CHECK(!isHttpsOrLoopbackUrl(L"http://127.0.0.1.evil.com/payload.exe"));
    CHECK(!isHttpsOrLoopbackUrl(L"http://192.168.1.10/payload.exe"));

    // Direct executable URL detection (ignores ?query and #fragment)
    CHECK(isDirectExecutableUrl(L"https://example.com/FlowScope-v1.4.0.exe"));
    CHECK(isDirectExecutableUrl(L"https://example.com/FlowScope-v1.4.0.EXE?token=abc&sig=123#top"));
    CHECK(isDirectExecutableUrl(L"https://example.com/FlowScope.exe#download"));
    CHECK(isDirectExecutableUrl(L"http://127.0.0.1:8080/payload.exe?v=2"));
    CHECK(!isDirectExecutableUrl(L"https://example.com/FlowScope-v1.4.0.zip"));
    CHECK(!isDirectExecutableUrl(L"https://example.com/FlowScope-v1.4.0.msi"));
    CHECK(!isDirectExecutableUrl(L"https://example.com/FlowScope-v1.4.0.exe.sha256"));
    CHECK(!isDirectExecutableUrl(L"https://example.com/releases/tag/v1.4.0"));
    CHECK(!isDirectExecutableUrl(L"https://example.com/download?file=FlowScope.exe"));
    CHECK(!isDirectExecutableUrl(L"https://example.com/download#FlowScope.exe"));
}

void testOfficialUpdates() {
    const std::string hash(64,'a');
    auto direct=parseUpdateManifestJson(R"({"version":"1.5.1","download_url":"https://flow.cmjjj.com/flowscope/FlowScope-v1.5.1.exe","sha256":")"+
        hash+"\"}",L"1.5.0");
    auto gh=parseUpdateManifestJson(R"({"tag_name":"v1.5.1","assets":[
        {"name":"linux.tar.gz","browser_download_url":"https://example.com/linux.tar.gz","digest":"sha256:bad"},
        {"name":"FlowScope-v1.5.1.exe","browser_download_url":"https://github.com/cmj666-05/FlowScope/releases/download/v1.5.1/FlowScope-v1.5.1.exe","digest":"sha256:)"+
        hash+"\"}]}",L"1.5.0");
    auto pair=chooseOfficialRelease(direct,gh);
    CHECK(pair.status==UpdateStatus::UpdateAvailable && pair.sha256==std::wstring(64,L'a'));
    CHECK(pair.downloadUrl==direct.downloadUrl && pair.alternateUrl==gh.downloadUrl && !pair.alternateUrl.empty());
    CHECK(chooseOfficialRelease({},gh).downloadUrl==gh.downloadUrl);
    CHECK(chooseOfficialRelease(direct,{}).downloadUrl==direct.downloadUrl);
    auto newer=gh;
    newer.latestVersion=L"1.5.2";
    newer.downloadUrl=L"https://github.com/cmj666-05/FlowScope/releases/download/v1.5.2/FlowScope-v1.5.2.exe";
    auto latest=chooseOfficialRelease(direct,newer);
    CHECK(latest.downloadUrl==newer.downloadUrl && latest.alternateUrl.empty());
    gh.sha256=std::wstring(64,L'b');
    CHECK(chooseOfficialRelease(direct,gh).status==UpdateStatus::ParseError);
    direct.downloadUrl=L"https://example.com/FlowScope-v1.5.1.exe";
    CHECK(chooseOfficialRelease(direct,{}).status==UpdateStatus::ParseError);
    gh.sha256.clear();
    CHECK(chooseOfficialRelease({},gh).status!=UpdateStatus::UpdateAvailable);
    std::atomic<bool> cancelled{true};
    CHECK(checkOfficialUpdates(&cancelled).status==UpdateStatus::Cancelled);
}

void testManifestParsing() {
    // 1. GitHub Releases API JSON with mixed assets (prefer Windows .exe over .zip/.sha256/.tar.gz)
    const std::string ghJson = R"({
        "tag_name": "v1.4.0",
        "name": "FlowScope v1.4.0 正式版",
        "body": "## 更新内容\r\n- 优化实时图表\r\n- 新增检查更新",
        "html_url": "https://github.com/example/FlowScope/releases/tag/v1.4.0",
        "published_at": "2026-11-25T10:30:00Z",
        "assets": [
            { "name": "FlowScope-v1.4.0.exe.sha256", "browser_download_url": "https://github.com/example/FlowScope/releases/download/v1.4.0/FlowScope-v1.4.0.exe.sha256" },
            { "name": "FlowScope-v1.4.0-src.tar.gz", "browser_download_url": "https://github.com/example/FlowScope/releases/download/v1.4.0/FlowScope-v1.4.0-src.tar.gz" },
            { "name": "FlowScope-v1.4.0.zip", "browser_download_url": "https://github.com/example/FlowScope/releases/download/v1.4.0/FlowScope-v1.4.0.zip" },
            { "name": "FlowScope-v1.4.0.exe", "browser_download_url": "https://github.com/example/FlowScope/releases/download/v1.4.0/FlowScope-v1.4.0.exe" }
        ]
    })";
    auto r1 = parseUpdateManifestJson(ghJson, L"1.3.0");
    CHECK(r1.status == UpdateStatus::UpdateAvailable);
    CHECK(r1.currentVersion == L"1.3.0");
    CHECK(r1.latestVersion == L"1.4.0");
    CHECK(r1.releaseName == L"FlowScope v1.4.0 正式版");
    CHECK(r1.releaseNotes == L"## 更新内容\n- 优化实时图表\n- 新增检查更新");
    CHECK(r1.publishedAt == L"2026-11-25");
    CHECK(r1.pageUrl == L"https://github.com/example/FlowScope/releases/tag/v1.4.0");
    CHECK(r1.downloadUrl == L"https://github.com/example/FlowScope/releases/download/v1.4.0/FlowScope-v1.4.0.exe");
    CHECK(r1.directExecutable == true);
    CHECK(r1.isHttpsDownload == true);
    CHECK(!r1.checkedAt.empty());
    CHECK(!r1.message.empty());

    // 2. GitHub Releases JSON without Windows asset falls back to html_url
    const std::string ghFallback = R"({
        "tag_name": "v1.4.1",
        "html_url": "https://github.com/example/FlowScope/releases/tag/v1.4.1",
        "assets": [
            { "name": "checksums.txt", "browser_download_url": "https://github.com/example/FlowScope/releases/download/v1.4.1/checksums.txt" }
        ]
    })";
    auto r2 = parseUpdateManifestJson(ghFallback, L"1.3.0");
    CHECK(r2.status == UpdateStatus::UpdateAvailable);
    CHECK(r2.downloadUrl == L"https://github.com/example/FlowScope/releases/tag/v1.4.1");
    CHECK(r2.directExecutable == false);
    CHECK(r2.isHttpsDownload == true);
    CHECK(r2.releaseName == L"FlowScope v1.4.1");

    // 3. Custom manifest JSON with UTF-8 BOM and up-to-date version
    const std::string customSame = std::string("\xEF\xBB\xBF") + R"({
        "version": "1.3.0",
        "title": "FlowScope 1.3.0",
        "notes": "已是最新",
        "download_url": "https://example.com/FlowScope-1.3.0.exe",
        "page_url": "https://example.com/releases/1.3.0",
        "published_at": "2026-11-25"
    })";
    auto r3 = parseUpdateManifestJson(customSame, L"1.3.0");
    CHECK(r3.status == UpdateStatus::UpToDate);
    CHECK(r3.latestVersion == L"1.3.0");
    CHECK(r3.downloadUrl == L"https://example.com/FlowScope-1.3.0.exe");
    CHECK(r3.pageUrl == L"https://example.com/releases/1.3.0");

    // 4. Unsafe URLs in manifest must be stripped
    const std::string unsafeManifest = R"json({
        "version": "1.5.0",
        "download_url": "javascript:alert(1)",
        "html_url": "file:///C:/Windows/calc.exe"
    })json";
    auto r4 = parseUpdateManifestJson(unsafeManifest, L"1.3.0");
    CHECK(r4.status == UpdateStatus::UpdateAvailable);
    CHECK(r4.downloadUrl.empty());
    CHECK(r4.pageUrl.empty());
    CHECK(r4.preferredUrl().empty());

    // 5. Malformed JSON payloads
    CHECK(parseUpdateManifestJson("{broken", L"1.3.0").status == UpdateStatus::ParseError);
    CHECK(parseUpdateManifestJson("[]", L"1.3.0").status == UpdateStatus::ParseError);
    CHECK(parseUpdateManifestJson("{}", L"1.3.0").status == UpdateStatus::ParseError);
    CHECK(parseUpdateManifestJson(R"({"tag_name":"invalid"})", L"1.3.0").status == UpdateStatus::ParseError);

    // 6. Optional SHA-256 parsing (valid uppercase normalized, sha256sum, hash, invalid/absent -> empty)
    const std::string shaUpper = R"({
        "version": "1.4.0",
        "download_url": "https://example.com/FlowScope-1.4.0.exe",
        "sha256": "0123456789ABCDEF0123456789abcdef0123456789ABCDEF0123456789abcdef"
    })";
    auto rSha1 = parseUpdateManifestJson(shaUpper, L"1.3.0");
    CHECK(rSha1.status == UpdateStatus::UpdateAvailable);
    CHECK(rSha1.sha256 == L"0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef");

    const std::string shaSum = R"({
        "version": "1.4.0",
        "download_url": "https://example.com/FlowScope-1.4.0.exe",
        "sha256sum": "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa"
    })";
    auto rSha2 = parseUpdateManifestJson(shaSum, L"1.3.0");
    CHECK(rSha2.sha256 == L"aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa");

    const std::string shaHash = R"({
        "version": "1.4.0",
        "download_url": "https://example.com/FlowScope-1.4.0.exe",
        "hash": "BBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBB"
    })";
    auto rSha3 = parseUpdateManifestJson(shaHash, L"1.3.0");
    CHECK(rSha3.sha256 == L"bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb");

    const std::string shaBadLen = R"({"version":"1.4.0","sha256":"1234abcd"})";
    CHECK(parseUpdateManifestJson(shaBadLen, L"1.3.0").sha256.empty());

    const std::string shaBadChar = R"({"version":"1.4.0","sha256":"zzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzz"})";
    CHECK(parseUpdateManifestJson(shaBadChar, L"1.3.0").sha256.empty());

    CHECK(r1.sha256.empty()); // Omitted sha256 leaves field empty

    // 7. directExecutable=false for .zip / non-exe download_url, true for .exe?query#frag, isHttpsDownload=false for plain http
    {
        const std::string zipManifest = R"({
            "version": "1.4.0",
            "download_url": "https://example.com/FlowScope-v1.4.0.zip",
            "html_url": "https://example.com/releases/v1.4.0"
        })";
        auto rz = parseUpdateManifestJson(zipManifest, L"1.3.0");
        CHECK(rz.directExecutable == false);
        CHECK(rz.isHttpsDownload == true);

        const std::string queryExe = R"({
            "version": "1.4.0",
            "download_url": "https://example.com/FlowScope-v1.4.0.exe?sig=abc#dl"
        })";
        auto rq = parseUpdateManifestJson(queryExe, L"1.3.0");
        CHECK(rq.directExecutable == true);
        CHECK(rq.isHttpsDownload == true);

        const std::string httpExe = R"({
            "version": "1.4.0",
            "download_url": "http://example.com/FlowScope-v1.4.0.exe"
        })";
        auto rh = parseUpdateManifestJson(httpExe, L"1.3.0");
        CHECK(rh.directExecutable == true);
        CHECK(rh.isHttpsDownload == false);

        // Even if html_url somehow ends with .exe, page fallback must never mark directExecutable=true
        const std::string pageExeFallback = R"({
            "version": "1.4.0",
            "html_url": "https://example.com/page/not-real.exe"
        })";
        auto rp = parseUpdateManifestJson(pageExeFallback, L"1.3.0");
        CHECK(rp.downloadUrl == L"https://example.com/page/not-real.exe");
        CHECK(rp.directExecutable == false);
    }

    // 8. Wrong-architecture asset rejection (arm64 / aarch64 / x86 / win32 / i386 / i686)
    {
        const std::string wrongArchOnly = R"({
            "tag_name": "v1.4.2",
            "html_url": "https://github.com/example/FlowScope/releases/tag/v1.4.2",
            "assets": [
                { "name": "FlowScope-v1.4.2-arm64.exe", "browser_download_url": "https://github.com/example/FlowScope/releases/download/v1.4.2/FlowScope-v1.4.2-arm64.exe" },
                { "name": "FlowScope-v1.4.2-aarch64.exe", "browser_download_url": "https://github.com/example/FlowScope/releases/download/v1.4.2/FlowScope-v1.4.2-aarch64.exe" },
                { "name": "FlowScope-v1.4.2-x86.exe", "browser_download_url": "https://github.com/example/FlowScope/releases/download/v1.4.2/FlowScope-v1.4.2-x86.exe" },
                { "name": "FlowScope-v1.4.2-win32.exe", "browser_download_url": "https://github.com/example/FlowScope/releases/download/v1.4.2/FlowScope-v1.4.2-win32.exe" },
                { "name": "FlowScope-v1.4.2-i386.exe", "browser_download_url": "https://github.com/example/FlowScope/releases/download/v1.4.2/FlowScope-v1.4.2-i386.exe" }
            ]
        })";
        auto rw = parseUpdateManifestJson(wrongArchOnly, L"1.3.0");
        CHECK(rw.downloadUrl == L"https://github.com/example/FlowScope/releases/tag/v1.4.2");
        CHECK(rw.directExecutable == false);

        const std::string mixedArch = R"({
            "tag_name": "v1.4.2",
            "html_url": "https://github.com/example/FlowScope/releases/tag/v1.4.2",
            "assets": [
                { "name": "FlowScope-v1.4.2-arm64.exe", "browser_download_url": "https://github.com/example/FlowScope/releases/download/v1.4.2/FlowScope-v1.4.2-arm64.exe" },
                { "name": "FlowScope-v1.4.2-x86.exe", "browser_download_url": "https://github.com/example/FlowScope/releases/download/v1.4.2/FlowScope-v1.4.2-x86.exe" },
                { "name": "", "browser_download_url": "https://github.com/example/FlowScope/releases/download/v1.4.2/FlowScope-v1.4.2-win32-x64.exe?sig=1" }
            ]
        })";
        auto rm = parseUpdateManifestJson(mixedArch, L"1.3.0");
        CHECK(rm.downloadUrl == L"https://github.com/example/FlowScope/releases/download/v1.4.2/FlowScope-v1.4.2-win32-x64.exe?sig=1");
        CHECK(rm.directExecutable == true);
        CHECK(rm.isHttpsDownload == true);
    }
}

class MockHttpServer {
    SOCKET listenSock_{INVALID_SOCKET};
    uint16_t port_{0};
    std::atomic<bool> stop_{false};
    std::thread thread_;
    std::string payloadBytes_;

    static void sendAll(SOCKET s, const std::string& data) {
        size_t sent = 0;
        while (sent < data.size()) {
            int n = send(s, data.data() + sent, int(data.size() - sent), 0);
            if (n <= 0) break;
            sent += size_t(n);
        }
    }

    void handleClient(SOCKET client) {
        DWORD rcvTimeout = 2000;
        setsockopt(client, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&rcvTimeout), sizeof(rcvTimeout));
        std::string req;
        char buf[2048];
        while (req.find("\r\n\r\n") == std::string::npos && req.size() < 16384) {
            int n = recv(client, buf, sizeof(buf), 0);
            if (n <= 0) break;
            req.append(buf, size_t(n));
        }

        std::string path = "/";
        if (req.rfind("GET ", 0) == 0) {
            size_t sp = req.find(' ', 4);
            if (sp != std::string::npos) path = req.substr(4, sp - 4);
        }

        if (path == "/stall") {
            // Stall intentionally so caller can verify prompt mid-request cancellation.
            for (int i = 0; i < 60 && !stop_.load(); ++i) {
                Sleep(50);
            }
            closesocket(client);
            return;
        }

        std::string statusLine = "HTTP/1.1 200 OK\r\n";
        std::string extraHeaders;
        std::string body;

        if (path == "/update-new.json") {
            body = R"({
                "tag_name": "v1.4.0",
                "name": "FlowScope v1.4.0",
                "body": "新增检查更新与界面优化",
                "html_url": "https://example.com/releases/v1.4.0",
                "published_at": "2026-11-26T00:00:00Z",
                "assets": [
                    { "name": "FlowScope-v1.4.0.exe", "browser_download_url": "https://example.com/FlowScope-v1.4.0.exe" }
                ]
            })";
        } else if (path == "/update-same.json") {
            body = R"({
                "version": "1.3.0",
                "title": "FlowScope v1.3.0",
                "notes": "当前版本",
                "download_url": "https://example.com/FlowScope-v1.3.0.exe"
            })";
        } else if (path == "/missing") {
            statusLine = "HTTP/1.1 404 Not Found\r\n";
            body = R"({"message":"Not Found"})";
        } else if (path == "/rate-limit") {
            statusLine = "HTTP/1.1 403 Forbidden\r\n";
            extraHeaders = "X-RateLimit-Remaining: 0\r\n";
            body = R"({"message":"API rate limit exceeded"})";
        } else if (path == "/rate-limit-429") {
            statusLine = "HTTP/1.1 429 Too Many Requests\r\n";
            extraHeaders = "Retry-After: 60\r\n";
            body = R"({"message":"Too many requests"})";
        } else if (path == "/forbidden") {
            statusLine = "HTTP/1.1 403 Forbidden\r\n";
            body = R"({"message":"Access denied"})";
        } else if (path == "/bad-json") {
            body = "{not valid json";
        } else if (path == "/oversized") {
            std::string resp = "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\nContent-Length: 5000000\r\nConnection: close\r\n\r\n";
            sendAll(client, resp);
            closesocket(client);
            return;
        } else if (path == "/oversized-stream") {
            std::string resp = "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\nConnection: close\r\n\r\n";
            sendAll(client, resp);
            std::string chunk(65536, 'a');
            for (int i = 0; i < 40 && !stop_.load(); ++i) {
                if (send(client, chunk.data(), int(chunk.size()), 0) <= 0) break;
            }
            closesocket(client);
            return;
        } else if (path == "/probe-only.exe") {
            const bool range=req.find("Range: bytes=0-1")!=std::string::npos;
            sendAll(client,range ? "HTTP/1.1 206 Partial Content\r\nContent-Length: 2\r\nContent-Range: bytes 0-1/65536\r\nConnection: close\r\n\r\nMZ"
                                 : "HTTP/1.1 503 Service Unavailable\r\nContent-Length: 0\r\nConnection: close\r\n\r\n");
            closesocket(client);
            return;
        } else if (path == "/payload.exe" || path == "/delayed.exe") {
            if (path=="/delayed.exe") Sleep(180);
            std::string hdr = "HTTP/1.1 200 OK\r\nContent-Type: application/octet-stream\r\nContent-Length: " +
                std::to_string(payloadBytes_.size()) + "\r\nConnection: close\r\n\r\n";
            sendAll(client, hdr);
            size_t off = 0;
            while (off < payloadBytes_.size() && !stop_.load()) {
                size_t chunk = std::min<size_t>(32768, payloadBytes_.size() - off);
                int n = send(client, payloadBytes_.data() + off, int(chunk), 0);
                if (n <= 0) break;
                off += size_t(n);
            }
            closesocket(client);
            return;
        } else if (path == "/slow-payload.exe") {
            std::string hdr = "HTTP/1.1 200 OK\r\nContent-Type: application/octet-stream\r\nContent-Length: " +
                std::to_string(payloadBytes_.size()) + "\r\nConnection: close\r\n\r\n";
            sendAll(client, hdr);
            size_t off = 0;
            while (off < payloadBytes_.size() && !stop_.load()) {
                size_t chunk = std::min<size_t>(8192, payloadBytes_.size() - off);
                int n = send(client, payloadBytes_.data() + off, int(chunk), 0);
                if (n <= 0) break;
                off += size_t(n);
                Sleep(60);
            }
            closesocket(client);
            return;
        } else if (path == "/truncated.exe") {
            std::string hdr = "HTTP/1.1 200 OK\r\nContent-Type: application/octet-stream\r\nContent-Length: 200000\r\nConnection: close\r\n\r\n";
            sendAll(client, hdr);
            std::string partial(16384, 'X');
            sendAll(client, partial);
            closesocket(client);
            return;
        } else if (path == "/html-200") {
            std::string html = "<!DOCTYPE html><html><body>Not an executable</body></html>";
            html.append(70000, ' ');
            std::string hdr = "HTTP/1.1 200 OK\r\nContent-Type: text/html\r\nContent-Length: " +
                std::to_string(html.size()) + "\r\nConnection: close\r\n\r\n";
            sendAll(client, hdr + html);
            closesocket(client);
            return;
        } else {
            statusLine = "HTTP/1.1 500 Internal Server Error\r\n";
            body = "error";
        }

        std::string resp = statusLine +
            "Content-Type: application/json; charset=utf-8\r\n" +
            extraHeaders +
            "Content-Length: " + std::to_string(body.size()) + "\r\n" +
            "Connection: close\r\n\r\n" +
            body;
        sendAll(client, resp);
        closesocket(client);
    }

    void run() {
        while (!stop_.load()) {
            fd_set fds;
            FD_ZERO(&fds);
            FD_SET(listenSock_, &fds);
            timeval tv{0, 50000};
            int ready = select(0, &fds, nullptr, nullptr, &tv);
            if (ready > 0 && FD_ISSET(listenSock_, &fds)) {
                SOCKET client = accept(listenSock_, nullptr, nullptr);
                if (client != INVALID_SOCKET) {
                    handleClient(client);
                }
            }
        }
    }

public:
    void setPayloadBytes(std::string bytes) { payloadBytes_ = std::move(bytes); }

    bool start() {
        listenSock_ = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        if (listenSock_ == INVALID_SOCKET) return false;
        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        addr.sin_port = 0;
        if (bind(listenSock_, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0 ||
            listen(listenSock_, 8) != 0) {
            closesocket(listenSock_);
            listenSock_ = INVALID_SOCKET;
            return false;
        }
        int len = sizeof(addr);
        if (getsockname(listenSock_, reinterpret_cast<sockaddr*>(&addr), &len) != 0) {
            closesocket(listenSock_);
            listenSock_ = INVALID_SOCKET;
            return false;
        }
        port_ = ntohs(addr.sin_port);
        thread_ = std::thread(&MockHttpServer::run, this);
        return true;
    }

    uint16_t port() const { return port_; }

    void stop() {
        stop_.store(true);
        if (thread_.joinable()) thread_.join();
        if (listenSock_ != INVALID_SOCKET) {
            closesocket(listenSock_);
            listenSock_ = INVALID_SOCKET;
        }
    }

    ~MockHttpServer() { stop(); }
};

uint16_t allocateClosedLoopbackPort() {
    SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (s == INVALID_SOCKET) return 1;
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = 0;
    uint16_t port = 1;
    if (bind(s, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0) {
        int len = sizeof(addr);
        if (getsockname(s, reinterpret_cast<sockaddr*>(&addr), &len) == 0) {
            port = ntohs(addr.sin_port);
        }
    }
    closesocket(s);
    return port;
}

void testWinHttpIntegration() {
    WSADATA wsa{};
    CHECK(WSAStartup(MAKEWORD(2, 2), &wsa) == 0);

    MockHttpServer server;
    CHECK(server.start());
    const std::wstring base = L"http://127.0.0.1:" + std::to_wstring(server.port());

    // 1. NotConfigured (empty, blank & invalid)
    auto rBlank = checkForUpdates(L"");
    CHECK(rBlank.status == UpdateStatus::NotConfigured);
    auto rEmpty = checkForUpdates(L"   ");
    CHECK(rEmpty.status == UpdateStatus::NotConfigured);
    auto rInvalid = checkForUpdates(L"file:///C:/Windows/win.ini");
    CHECK(rInvalid.status == UpdateStatus::NotConfigured);

    // 2. Pre-cancelled
    std::atomic<bool> preCancel{true};
    auto rPreCancel = checkForUpdates(base + L"/update-new.json", kAppVersion, &preCancel);
    CHECK(rPreCancel.status == UpdateStatus::Cancelled);

    // 3. 200 Update Available
    auto rNew = checkForUpdates(base + L"/update-new.json", L"1.3.0");
    CHECK(rNew.status == UpdateStatus::UpdateAvailable);
    CHECK(rNew.httpStatus == 200);
    CHECK(rNew.latestVersion == L"1.4.0");
    CHECK(rNew.releaseNotes == L"新增检查更新与界面优化");
    CHECK(rNew.downloadUrl == L"https://example.com/FlowScope-v1.4.0.exe");
    CHECK(rNew.pageUrl == L"https://example.com/releases/v1.4.0");
    CHECK(rNew.publishedAt == L"2026-11-26");
    CHECK(!rNew.checkedAt.empty());

    // 4. 200 Up To Date
    auto rSame = checkForUpdates(base + L"/update-same.json", L"1.3.0");
    CHECK(rSame.status == UpdateStatus::UpToDate);
    CHECK(rSame.httpStatus == 200);
    CHECK(rSame.latestVersion == L"1.3.0");

    // 5. 404 Not Found
    auto r404 = checkForUpdates(base + L"/missing", L"1.3.0");
    CHECK(r404.status == UpdateStatus::HttpError);
    CHECK(r404.httpStatus == 404);

    // 6. 403 Rate Limit
    auto r403Rate = checkForUpdates(base + L"/rate-limit", L"1.3.0");
    CHECK(r403Rate.status == UpdateStatus::RateLimited);
    CHECK(r403Rate.httpStatus == 403);

    // 7. 429 Rate Limit
    auto r429 = checkForUpdates(base + L"/rate-limit-429", L"1.3.0");
    CHECK(r429.status == UpdateStatus::RateLimited);
    CHECK(r429.httpStatus == 429);

    // 8. 403 plain Forbidden (not rate limit)
    auto r403Plain = checkForUpdates(base + L"/forbidden", L"1.3.0");
    CHECK(r403Plain.status == UpdateStatus::HttpError);
    CHECK(r403Plain.httpStatus == 403);

    // 9. 200 invalid JSON
    auto rBadJson = checkForUpdates(base + L"/bad-json", L"1.3.0");
    CHECK(rBadJson.status == UpdateStatus::ParseError);
    CHECK(rBadJson.httpStatus == 200);

    // 10. 200 oversized Content-Length (> 2 MiB) & unbounded streaming (> 2 MiB)
    auto rOversized = checkForUpdates(base + L"/oversized", L"1.3.0");
    CHECK(rOversized.status == UpdateStatus::ParseError);
    CHECK(rOversized.httpStatus == 200);

    auto rOversizedStream = checkForUpdates(base + L"/oversized-stream", L"1.3.0");
    CHECK(rOversizedStream.status == UpdateStatus::ParseError);
    CHECK(rOversizedStream.httpStatus == 200);

    // 11. Mid-request cancellation returns promptly
    {
        std::atomic<bool> cancelFlag{false};
        std::thread canceller([&]() {
            Sleep(120);
            cancelFlag.store(true, std::memory_order_release);
        });
        const auto t0 = std::chrono::steady_clock::now();
        auto rCancelled = checkForUpdates(base + L"/stall", L"1.3.0", &cancelFlag, 8000);
        const auto elapsedMs = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - t0).count();
        canceller.join();
        CHECK(rCancelled.status == UpdateStatus::Cancelled);
        CHECK(elapsedMs < 1500);
    }

    // 12. Unreachable port -> NetworkError
    const uint16_t closedPort = allocateClosedLoopbackPort();
    auto rUnreachable = checkForUpdates(L"http://127.0.0.1:" + std::to_wstring(closedPort) + L"/update.json", L"1.3.0", nullptr, 3000);
    CHECK(rUnreachable.status == UpdateStatus::NetworkError);
    CHECK(rUnreachable.httpStatus == 0);

    server.stop();
    WSACleanup();
}

void testPreferencesRoundTrip() {
    namespace fs = std::filesystem;
    const auto tempRoot = fs::temp_directory_path() /
        (L"flowscope-prefs-test-" + std::to_wstring(GetCurrentProcessId()) + L"-" + std::to_wstring(GetTickCount64()));
    fs::create_directories(tempRoot);
    const std::wstring dir = tempRoot.wstring();

    // 1. New configurations default to global collection only.
    {
        Preferences def{};
        CHECK(!def.proxyEnabled);
        auto p = readPreferences(dir);
        CHECK(p.silent == true);
        CHECK(p.closeToTray == true);
        CHECK(p.retention == 90);
        CHECK(p.elevateOnLaunch == true);
        CHECK(p.autoCheckUpdates == true);
        CHECK(p.skippedVersion.empty());
    }

    // 2. Backwards compatibility with pristine v1.2.6 settings.ini
    {
        std::ofstream out(tempRoot / L"settings.ini", std::ios::binary);
        out << "[FlowScope]\r\nSilent=0\r\nCloseToTray=0\r\nRetention=365\r\nElevateOnLaunch=0\r\n";
        out.close();
        auto p = readPreferences(dir);
        CHECK(!p.proxyEnabled);
        CHECK(p.silent == false);
        CHECK(p.closeToTray == false);
        CHECK(p.retention == 365);
        CHECK(p.elevateOnLaunch == false);
        CHECK(p.autoCheckUpdates == true);
        CHECK(p.skippedVersion.empty());
    }

    // 3. Snake_case alias compatibility (e.g. update_source_url, auto_check_updates, skipped_version)
    {
        std::ofstream out(tempRoot / L"settings.ini", std::ios::binary);
        out << "[FlowScope]\r\n"
            << "silent=1\r\n"
            << "close_to_tray=0\r\n"
            << "retention=30\r\n"
            << "elevate_on_launch=0\r\n"
            << "auto_check_updates=0\r\n"
            << "update_source_url=http://127.0.0.1:18080/update-new.json\r\n"
            << "skipped_version=1.4.0\r\n";
        out.close();
        auto p = readPreferences(dir);
        CHECK(p.silent == true);
        CHECK(p.closeToTray == false);
        CHECK(p.retention == 30);
        CHECK(p.elevateOnLaunch == false);
        CHECK(p.autoCheckUpdates == false);
        CHECK(savePreferences(dir,p));
        std::ifstream saved(tempRoot / L"settings.ini",std::ios::binary);
        std::string contents((std::istreambuf_iterator<char>(saved)),{});
        CHECK(!contents.empty() && contents.find("18080")==std::string::npos &&
            contents.find("UpdateSourceUrl")==std::string::npos);
        CHECK(p.skippedVersion == L"1.4.0");
    }

    // 4. Full round-trip with UTF-8/Unicode values + CR/LF sanitization against INI injection
    {
        Preferences p{};
        p.silent = false;
        p.closeToTray = true;
        CHECK(!p.proxyEnabled);
        p.proxyEnabled = true;
        p.retention = 0;
        p.elevateOnLaunch = false;
        p.autoCheckUpdates = false;
        p.clashEndpoint = L"http://127.0.0.1:9090/\r\nSilent=1";
        p.skippedVersion = L"1.4.0-测试";
        CHECK(savePreferences(dir, p));

        auto loaded = readPreferences(dir);
        CHECK(loaded.silent == false); // Not overridden by injected \r\nSilent=1!
        CHECK(loaded.closeToTray == true);
        CHECK(loaded.retention == 0);
        CHECK(loaded.elevateOnLaunch == false);
        CHECK(loaded.autoCheckUpdates == false);
        CHECK(loaded.clashEndpoint == L"http://127.0.0.1:9090/Silent=1");
        CHECK(loaded.skippedVersion == L"1.4.0-测试");
        CHECK(loaded.proxyEnabled);
        loaded.proxyEnabled = false;
        loaded.clashEndpoint = L"127.0.0.1:7890";
        CHECK(savePreferences(dir, loaded));
        const auto off = readPreferences(dir, false);
        CHECK(!off.proxyEnabled && off.clashEndpoint == loaded.clashEndpoint);
    }

    // 5. UTF-16 LE BOM settings.ini read compatibility
    {
        const std::wstring content = L"[FlowScope]\r\nSilent=0\r\nRetention=30\r\nUpdateSourceUrl=owner/repo\r\nSkippedVersion=1.9.0\r\n";
        std::ofstream out(tempRoot / L"settings.ini", std::ios::binary);
        const uint8_t bom[2] = {0xFF, 0xFE};
        out.write(reinterpret_cast<const char*>(bom), 2);
        out.write(reinterpret_cast<const char*>(content.data()), std::streamsize(content.size() * sizeof(wchar_t)));
        out.close();

        auto loaded = readPreferences(dir);
        CHECK(loaded.silent == false);
        CHECK(loaded.retention == 30);
        CHECK(!loaded.proxyEnabled);
        CHECK(loaded.skippedVersion == L"1.9.0");
    }

    std::error_code ec;
    fs::remove_all(tempRoot, ec);
}

std::wstring getSelfExePath() {
    wchar_t buf[32768]{};
    DWORD len = GetModuleFileNameW(nullptr, buf, DWORD(std::size(buf)));
    return len > 0 ? std::wstring(buf, len) : std::wstring{};
}

std::string readWholeFile(const std::wstring& path) {
    std::ifstream in(std::filesystem::path(path), std::ios::binary);
    if (!in) return {};
    return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
}

bool writeWholeFile(const std::filesystem::path& path, const std::string& data) {
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    if (!out) return false;
    out.write(data.data(), std::streamsize(data.size()));
    return bool(out);
}

size_t countTempStagingDirs() {
    namespace fs = std::filesystem;
    size_t count = 0;
    std::error_code ec;
    for (const auto& entry : fs::directory_iterator(fs::temp_directory_path(), ec)) {
        if (!entry.is_directory(ec)) continue;
        const auto name = entry.path().filename().wstring();
        if (name.rfind(L"FlowScope-update-", 0) == 0) ++count;
    }
    return count;
}

void testPe64ValidationAndSha256() {
    namespace fs = std::filesystem;
    const auto selfPath = getSelfExePath();
    CHECK(!selfPath.empty());
    CHECK(isValidWindowsX64Executable(selfPath));

    const auto selfHash = computeFileSha256(selfPath);
    CHECK(selfHash.size() == 64);

    const auto tempRoot = fs::temp_directory_path() /
        (L"flowscope-pe-test-" + std::to_wstring(GetCurrentProcessId()) + L"-" + std::to_wstring(GetTickCount64()));
    fs::create_directories(tempRoot);

    const std::string realPe = readWholeFile(selfPath);
    CHECK(realPe.size() >= 65536);

    // HTML padded > 64 KiB -> false
    {
        auto p = tempRoot / L"page.html";
        std::string html = "<html><body>Error</body></html>";
        html.append(70000, ' ');
        CHECK(writeWholeFile(p, html));
        CHECK(!isValidWindowsX64Executable(p.wstring()));
    }

    // Truncated real PE (< 64 KiB) -> false
    {
        auto p = tempRoot / L"short.exe";
        CHECK(writeWholeFile(p, realPe.substr(0, 32768)));
        CHECK(!isValidWindowsX64Executable(p.wstring()));
    }

    // Crafted negative e_lfanew -> false (no OOB)
    {
        std::string crafted = realPe;
        LONG badOff = -16;
        std::memcpy(crafted.data() + offsetof(IMAGE_DOS_HEADER, e_lfanew), &badOff, sizeof(badOff));
        auto p = tempRoot / L"neg_lfanew.exe";
        CHECK(writeWholeFile(p, crafted));
        CHECK(!isValidWindowsX64Executable(p.wstring()));
    }

    // Crafted huge e_lfanew past EOF -> false (no OOB)
    {
        std::string crafted = realPe;
        LONG hugeOff = 0x7FFFFF00;
        std::memcpy(crafted.data() + offsetof(IMAGE_DOS_HEADER, e_lfanew), &hugeOff, sizeof(hugeOff));
        auto p = tempRoot / L"huge_lfanew.exe";
        CHECK(writeWholeFile(p, crafted));
        CHECK(!isValidWindowsX64Executable(p.wstring()));
    }

    // Crafted bad PE signature -> false
    {
        std::string crafted = realPe;
        LONG peOff = 0;
        std::memcpy(&peOff, crafted.data() + offsetof(IMAGE_DOS_HEADER, e_lfanew), sizeof(peOff));
        crafted[size_t(peOff)] = 'X';
        auto p = tempRoot / L"bad_sig.exe";
        CHECK(writeWholeFile(p, crafted));
        CHECK(!isValidWindowsX64Executable(p.wstring()));
    }

    // Crafted x86 machine (0x014C) -> false
    {
        std::string crafted = realPe;
        LONG peOff = 0;
        std::memcpy(&peOff, crafted.data() + offsetof(IMAGE_DOS_HEADER, e_lfanew), sizeof(peOff));
        WORD x86 = IMAGE_FILE_MACHINE_I386;
        std::memcpy(crafted.data() + size_t(peOff) + offsetof(IMAGE_NT_HEADERS64, FileHeader) + offsetof(IMAGE_FILE_HEADER, Machine), &x86, sizeof(x86));
        auto p = tempRoot / L"x86.exe";
        CHECK(writeWholeFile(p, crafted));
        CHECK(!isValidWindowsX64Executable(p.wstring()));
    }

    // Crafted DLL flag -> false
    {
        std::string crafted = realPe;
        LONG peOff = 0;
        std::memcpy(&peOff, crafted.data() + offsetof(IMAGE_DOS_HEADER, e_lfanew), sizeof(peOff));
        WORD chars = 0;
        size_t pos = size_t(peOff) + offsetof(IMAGE_NT_HEADERS64, FileHeader) + offsetof(IMAGE_FILE_HEADER, Characteristics);
        std::memcpy(&chars, crafted.data() + pos, sizeof(chars));
        chars |= IMAGE_FILE_DLL;
        std::memcpy(crafted.data() + pos, &chars, sizeof(chars));
        auto p = tempRoot / L"is_dll.exe";
        CHECK(writeWholeFile(p, crafted));
        CHECK(!isValidWindowsX64Executable(p.wstring()));
    }

    // Crafted PE32 magic (0x010B) -> false
    {
        std::string crafted = realPe;
        LONG peOff = 0;
        std::memcpy(&peOff, crafted.data() + offsetof(IMAGE_DOS_HEADER, e_lfanew), sizeof(peOff));
        WORD pe32Magic = IMAGE_NT_OPTIONAL_HDR32_MAGIC;
        std::memcpy(crafted.data() + size_t(peOff) + offsetof(IMAGE_NT_HEADERS64, OptionalHeader) + offsetof(IMAGE_OPTIONAL_HEADER64, Magic), &pe32Magic, sizeof(pe32Magic));
        auto p = tempRoot / L"pe32.exe";
        CHECK(writeWholeFile(p, crafted));
        CHECK(!isValidWindowsX64Executable(p.wstring()));
    }

    // Crafted non-GUI/CUI subsystem (Native = 1) -> false
    {
        std::string crafted = realPe;
        LONG peOff = 0;
        std::memcpy(&peOff, crafted.data() + offsetof(IMAGE_DOS_HEADER, e_lfanew), sizeof(peOff));
        WORD nativeSub = IMAGE_SUBSYSTEM_NATIVE;
        std::memcpy(crafted.data() + size_t(peOff) + offsetof(IMAGE_NT_HEADERS64, OptionalHeader) + offsetof(IMAGE_OPTIONAL_HEADER64, Subsystem), &nativeSub, sizeof(nativeSub));
        auto p = tempRoot / L"native.exe";
        CHECK(writeWholeFile(p, crafted));
        CHECK(!isValidWindowsX64Executable(p.wstring()));
    }

    // Authenticode verification: unsigned self exe -> false with hasSig=false;
    // crafted non-zero PE64 Security Directory -> false with hasSig=true.
    {
        bool hasSig = true;
        std::wstring signer = L"placeholder";
        const bool verified = verifyFileAuthenticode(selfPath, &hasSig, &signer);
        CHECK(!verified);
        CHECK(!hasSig);
        CHECK(signer.empty());

        std::string crafted = realPe;
        LONG peOff = 0;
        std::memcpy(&peOff, crafted.data() + offsetof(IMAGE_DOS_HEADER, e_lfanew), sizeof(peOff));
        IMAGE_DATA_DIRECTORY fakeSec{};
        fakeSec.VirtualAddress = DWORD(crafted.size());
        fakeSec.Size = 64;
        crafted.append(64, '\x30');
        const size_t secDirPos = size_t(peOff) + offsetof(IMAGE_NT_HEADERS64, OptionalHeader) +
            offsetof(IMAGE_OPTIONAL_HEADER64, DataDirectory) +
            IMAGE_DIRECTORY_ENTRY_SECURITY * sizeof(IMAGE_DATA_DIRECTORY);
        std::memcpy(crafted.data() + secDirPos, &fakeSec, sizeof(fakeSec));
        auto p = tempRoot / L"tampered_sig.exe";
        CHECK(writeWholeFile(p, crafted));
        bool fakeHasSig = false;
        std::wstring fakeSigner = L"placeholder";
        CHECK(!verifyFileAuthenticode(p.wstring(), &fakeHasSig, &fakeSigner));
        CHECK(fakeHasSig);
        CHECK(fakeSigner.empty());
    }

    std::error_code ec;
    fs::remove_all(tempRoot, ec);
}

void testDownloadAndSelfUpdate() {
    namespace fs = std::filesystem;
    WSADATA wsa{};
    CHECK(WSAStartup(MAKEWORD(2, 2), &wsa) == 0);

    const auto selfPath = getSelfExePath();
    const std::string origBytes = readWholeFile(selfPath);
    CHECK(origBytes.size() >= 65536);

    // Distinct valid PE64 payload (origBytes + benign trailing overlay)
    std::string newBytes = origBytes + "FLOWSCOPE-V140-TEST-OVERLAY-DATA";
    const auto tempRoot = fs::temp_directory_path() /
        (L"FlowScope-自更新测试-" + std::to_wstring(GetCurrentProcessId()) + L"-" + std::to_wstring(GetTickCount64()));
    fs::create_directories(tempRoot);

    const auto refNewPath = tempRoot / L"ref-new.exe";
    CHECK(writeWholeFile(refNewPath, newBytes));
    const std::wstring expectedNewHash = computeFileSha256(refNewPath.wstring());
    const std::wstring origHash = computeFileSha256(selfPath);
    CHECK(expectedNewHash.size() == 64 && origHash.size() == 64 && expectedNewHash != origHash);

    std::wstring expectedUpper = expectedNewHash;
    for (wchar_t& c : expectedUpper) {
        if (c >= L'a' && c <= L'f') c = wchar_t(c - L'a' + L'A');
    }

    MockHttpServer server;
    server.setPayloadBytes(newBytes);
    CHECK(server.start());
    const std::wstring base = L"http://127.0.0.1:" + std::to_wstring(server.port());

    const size_t stagingBefore = countTempStagingDirs();

    // 1. Valid PE64 download + progress callbacks + uppercase expectedSha256 match
    {
        int progressCalls = 0;
        uint64_t lastDown = 0;
        uint64_t seenTotal = 0;
        auto dl = downloadUpdatePackage(base + L"/payload.exe", expectedUpper,
            [&](uint64_t down, uint64_t total) {
                ++progressCalls;
                CHECK(down >= lastDown);
                lastDown = down;
                seenTotal = total;
            });
        CHECK(dl.status == DownloadStatus::Success);
        CHECK(dl.httpStatus == 200);
        CHECK(dl.bytesDownloaded == newBytes.size());
        CHECK(dl.sha256 == expectedNewHash);
        CHECK(!dl.filePath.empty() && fs::exists(fs::path(dl.filePath)));
        CHECK(isValidWindowsX64Executable(dl.filePath));
        CHECK(progressCalls >= 2);
        CHECK(lastDown == newBytes.size() && seenTotal == newBytes.size());

        // Clean up staged dir from this successful download test
        std::error_code ec;
        fs::remove_all(fs::path(dl.filePath).parent_path(), ec);
    }
    CHECK(countTempStagingDirs() == stagingBefore);

    // 2. Valid PE64 download with omitted expectedSha256 (optional)
    {
        auto dl = downloadUpdatePackage(base + L"/payload.exe", L"", nullptr);
        CHECK(dl.status == DownloadStatus::Success);
        CHECK(dl.sha256 == expectedNewHash);
        std::error_code ec;
        fs::remove_all(fs::path(dl.filePath).parent_path(), ec);
    }
    CHECK(countTempStagingDirs() == stagingBefore);

    // 3. SHA-256 mismatch -> HashMismatch + staging deleted
    {
        const std::wstring wrongHash(64, L'0');
        auto dl = downloadUpdatePackage(base + L"/payload.exe", wrongHash, nullptr);
        CHECK(dl.status == DownloadStatus::HashMismatch);
        CHECK(dl.filePath.empty());
        CHECK(dl.sha256 == expectedNewHash);
    }
    CHECK(countTempStagingDirs() == stagingBefore);

    // 4. HTML 200 -> InvalidPackage + staging deleted
    {
        auto dl = downloadUpdatePackage(base + L"/html-200", L"", nullptr);
        CHECK(dl.status == DownloadStatus::InvalidPackage);
        CHECK(dl.filePath.empty());
    }
    CHECK(countTempStagingDirs() == stagingBefore);

    // 5. HTTP 404 -> HttpError + staging deleted
    {
        auto dl = downloadUpdatePackage(base + L"/missing", L"", nullptr);
        CHECK(dl.status == DownloadStatus::HttpError);
        CHECK(dl.httpStatus == 404);
        CHECK(dl.filePath.empty());
    }
    CHECK(countTempStagingDirs() == stagingBefore);

    // 6. Truncated download (Content-Length mismatch) -> NetworkError + staging deleted
    {
        auto dl = downloadUpdatePackage(base + L"/truncated.exe", L"", nullptr);
        CHECK(dl.status == DownloadStatus::NetworkError);
        CHECK(dl.filePath.empty());
    }
    CHECK(countTempStagingDirs() == stagingBefore);

    // 6b. Non-loopback plain http:// download -> InsecureUrl without staging
    {
        auto dl = downloadUpdatePackage(L"http://example.com/FlowScope-v1.4.0.exe", L"", nullptr);
        CHECK(dl.status == DownloadStatus::InsecureUrl);
        CHECK(dl.filePath.empty());
        CHECK(!dl.message.empty());
    }
    CHECK(countTempStagingDirs() == stagingBefore);

    // 6c. PE64 with tampered/invalid Authenticode signature -> InvalidSignature + staging deleted
    {
        std::string tamperedSigPe = origBytes;
        LONG peOff = 0;
        std::memcpy(&peOff, tamperedSigPe.data() + offsetof(IMAGE_DOS_HEADER, e_lfanew), sizeof(peOff));
        IMAGE_DATA_DIRECTORY fakeSec{};
        fakeSec.VirtualAddress = DWORD(tamperedSigPe.size());
        fakeSec.Size = 64;
        tamperedSigPe.append(64, '\x30');
        const size_t secDirPos = size_t(peOff) + offsetof(IMAGE_NT_HEADERS64, OptionalHeader) +
            offsetof(IMAGE_OPTIONAL_HEADER64, DataDirectory) +
            IMAGE_DIRECTORY_ENTRY_SECURITY * sizeof(IMAGE_DATA_DIRECTORY);
        std::memcpy(tamperedSigPe.data() + secDirPos, &fakeSec, sizeof(fakeSec));
        server.setPayloadBytes(tamperedSigPe);
        auto dl = downloadUpdatePackage(base + L"/payload.exe", L"", nullptr);
        CHECK(dl.status == DownloadStatus::InvalidSignature);
        CHECK(dl.filePath.empty());
        CHECK(!dl.signatureVerified);
        server.setPayloadBytes(newBytes);
    }
    CHECK(countTempStagingDirs() == stagingBefore);

    // 7. Mid-stream cancellation -> Cancelled promptly + staging deleted
    {
        std::atomic<bool> cancelFlag{false};
        std::thread canceller([&]() {
            Sleep(120);
            cancelFlag.store(true, std::memory_order_release);
        });
        const auto t0 = std::chrono::steady_clock::now();
        auto dl = downloadUpdatePackage(base + L"/slow-payload.exe", L"", nullptr, &cancelFlag, 10000);
        const auto elapsedMs = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - t0).count();
        canceller.join();
        CHECK(dl.status == DownloadStatus::Cancelled);
        CHECK(dl.filePath.empty());
        CHECK(elapsedMs < 1500);
    }
    CHECK(countTempStagingDirs() == stagingBefore);

    // 8. Command-line detection + real atomic replace & rollback in Chinese path with spaces
    CHECK(isApplyUpdateCommandLine(L"\"C:\\路径\\updater.exe\" --apply-update --pid 123"));
    CHECK(!isApplyUpdateCommandLine(L"\"C:\\路径\\FlowScope.exe\" --elevation-attempted"));

    const auto targetDir = tempRoot / L"子目录 带空格";
    fs::create_directories(targetDir);
    const auto targetExe = targetDir / L"FlowScope-目标.exe";
    const auto backupExe = fs::path(targetExe.wstring() + L".bak");
    CHECK(writeWholeFile(targetExe, origBytes));
    CHECK(computeFileSha256(targetExe.wstring()) == origHash);

    // 8a. Atomic replace succeeds, replaces target with newBytes, deletes .bak and staged payload
    {
        const auto stagedPayload = tempRoot / L"staged-new.exe";
        CHECK(writeWholeFile(stagedPayload, newBytes));
        const std::wstring cmd = L"\"updater.exe\" --apply-update --pid 0 --source \"" +
            stagedPayload.wstring() + L"\" --target \"" + targetExe.wstring() + L"\" --no-relaunch";
        CHECK(runApplyUpdateFromCommandLine(cmd.c_str()) == 0);
        CHECK(computeFileSha256(targetExe.wstring()) == expectedNewHash);
        CHECK(!fs::exists(backupExe));
        CHECK(!fs::exists(stagedPayload));
    }

    // 8b. Invalid PE64 source rejected without touching target
    {
        const auto badPayload = tempRoot / L"bad-html.exe";
        CHECK(writeWholeFile(badPayload, std::string(70000, 'H')));
        const std::wstring cmd = L"\"updater.exe\" --apply-update --pid 0 --source \"" +
            badPayload.wstring() + L"\" --target \"" + targetExe.wstring() + L"\" --no-relaunch";
        CHECK(runApplyUpdateFromCommandLine(cmd.c_str()) == 1);
        CHECK(computeFileSha256(targetExe.wstring()) == expectedNewHash);
        CHECK(!fs::exists(backupExe));
    }

    // 8c. Copy failure triggers immediate rollback from target.bak -> target
    {
        const auto rollbackSource = tempRoot / L"rollback-src.exe";
        CHECK(writeWholeFile(rollbackSource, origBytes));
        const std::wstring cmd = L"\"updater.exe\" --apply-update --pid 0 --source \"" +
            rollbackSource.wstring() + L"\" --target \"" + targetExe.wstring() +
            L"\" --no-relaunch --test-fail-copy";
        CHECK(runApplyUpdateFromCommandLine(cmd.c_str()) == 1);
        CHECK(fs::exists(targetExe));
        CHECK(computeFileSha256(targetExe.wstring()) == expectedNewHash);
        CHECK(!fs::exists(backupExe));
    }

    // 9. Stale staging directory sweep
    {
        const auto staleDir = fs::temp_directory_path() /
            (L"FlowScope-update-stale-" + std::to_wstring(GetCurrentProcessId()) + L"-" + std::to_wstring(GetTickCount64()));
        fs::create_directories(staleDir);
        CHECK(writeWholeFile(staleDir / L"payload.exe", "dummy"));
        CHECK(fs::exists(staleDir));
        cleanupStaleUpdateDirs();
        CHECK(!fs::exists(staleDir));
    }

    server.stop();
    WSACleanup();

    std::error_code ec;
    fs::remove_all(tempRoot, ec);
}

void testIsolatedSubprocessUpdate() {
    namespace fs = std::filesystem;
    WSADATA wsa{};
    CHECK(WSAStartup(MAKEWORD(2, 2), &wsa) == 0);

    CHECK(isUpdaterHelperCommandLine(L"\"C:\\FlowScope.exe\" --apply-update --pid 1"));
    CHECK(isUpdaterHelperCommandLine(L"\"C:\\FlowScope.exe\" --helper-check-update --url https://example.com"));
    CHECK(isUpdaterHelperCommandLine(L"\"C:\\FlowScope.exe\" --helper-download-update --url https://example.com/a.exe"));
    CHECK(!isUpdaterHelperCommandLine(L"\"C:\\FlowScope.exe\" --elevation-attempted"));

    const auto selfPath = getSelfExePath();
    const std::string origBytes = readWholeFile(selfPath);
    CHECK(origBytes.size() >= 65536);
    const std::string newBytes = origBytes + "FLOWSCOPE-ISOLATED-OVERLAY-V140";

    MockHttpServer server;
    server.setPayloadBytes(newBytes);
    CHECK(server.start());
    const std::wstring base = L"http://127.0.0.1:" + std::to_wstring(server.port());

    // 1. Fast-paths without spawning child
    CHECK(checkForUpdatesIsolated(L"").status == UpdateStatus::NotConfigured);
    CHECK(checkForUpdatesIsolated(L"file:///C:/Windows/win.ini").status == UpdateStatus::NotConfigured);
    {
        std::atomic<bool> preCancel{true};
        CHECK(checkForUpdatesIsolated(base + L"/update-new.json", L"1.3.2", &preCancel).status == UpdateStatus::Cancelled);
        CHECK(downloadUpdatePackageIsolated(base + L"/payload.exe", L"", nullptr, &preCancel).status == DownloadStatus::Cancelled);
    }
    CHECK(downloadUpdatePackageIsolated(L"javascript:alert(1)", L"", nullptr).status == DownloadStatus::NetworkError);
    CHECK(downloadUpdatePackageIsolated(L"http://example.com/FlowScope-v1.4.0.exe", L"", nullptr).status == DownloadStatus::InsecureUrl);

    // 2. checkForUpdatesIsolated: 200 UpdateAvailable
    {
        auto r = checkForUpdatesIsolated(base + L"/update-new.json", L"1.3.2");
        CHECK(r.status == UpdateStatus::UpdateAvailable);
        CHECK(r.httpStatus == 200);
        CHECK(r.latestVersion == L"1.4.0");
        CHECK(r.releaseNotes == L"新增检查更新与界面优化");
        CHECK(r.downloadUrl == L"https://example.com/FlowScope-v1.4.0.exe");
        CHECK(r.directExecutable == true);
        CHECK(r.isHttpsDownload == true);
    }

    // 3. checkForUpdatesIsolated: 404 HttpError
    {
        auto r = checkForUpdatesIsolated(base + L"/missing", L"1.3.2");
        CHECK(r.status == UpdateStatus::HttpError);
        CHECK(r.httpStatus == 404);
    }

    // 4. checkForUpdatesIsolated: mid-request cancel terminates child promptly
    {
        std::atomic<bool> cancelFlag{false};
        std::thread canceller([&]() {
            Sleep(120);
            cancelFlag.store(true, std::memory_order_release);
        });
        const auto t0 = std::chrono::steady_clock::now();
        auto r = checkForUpdatesIsolated(base + L"/stall", L"1.3.2", &cancelFlag, 8000);
        const auto elapsedMs = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - t0).count();
        canceller.join();
        CHECK(r.status == UpdateStatus::Cancelled);
        CHECK(elapsedMs < 1500);
    }

    const size_t stagingBefore = countTempStagingDirs();
    std::wstring childComputedSha256;

    // 5. downloadUpdatePackageIsolated: valid PE64 + progress callbacks (obtain child-computed SHA-256)
    {
        int progressCalls = 0;
        uint64_t lastDown = 0;
        uint64_t seenTotal = 0;
        auto dl = downloadUpdatePackageIsolated(base + L"/payload.exe", L"",
            [&](uint64_t down, uint64_t total) {
                ++progressCalls;
                CHECK(down >= lastDown);
                lastDown = down;
                seenTotal = total;
            });
        CHECK(dl.status == DownloadStatus::Success);
        CHECK(dl.httpStatus == 200);
        CHECK(dl.bytesDownloaded == newBytes.size());
        CHECK(dl.sha256.size() == 64);
        CHECK(!dl.filePath.empty() && fs::exists(fs::path(dl.filePath)));
        CHECK(isValidWindowsX64Executable(dl.filePath));
        CHECK(progressCalls >= 2);
        CHECK(lastDown == newBytes.size() && seenTotal == newBytes.size());
        childComputedSha256 = dl.sha256;

        std::error_code ec;
        fs::remove_all(fs::path(dl.filePath).parent_path(), ec);
    }
    CHECK(countTempStagingDirs() == stagingBefore);

    // Compare the first real payload bytes on separate listeners, then retry only transport failures.
    {
        MockHttpServer alternate;
        alternate.setPayloadBytes(newBytes);
        CHECK(alternate.start());
        const auto other=L"http://127.0.0.1:"+std::to_wstring(alternate.port());
        auto checkRoute=[&](const wchar_t* first,const wchar_t* second,bool viaOther) {
            auto r=downloadUpdatePackageIsolated(base+first,childComputedSha256,nullptr,nullptr,5000,other+second);
            CHECK(r.status==DownloadStatus::Success && r.usedAlternate==viaOther);
            CHECK(r.sha256==childComputedSha256 && r.bytesDownloaded==newBytes.size());
            if (!r.filePath.empty()) {
                std::error_code ec;
                fs::remove_all(fs::path(r.filePath).parent_path(),ec);
            }
        };
        checkRoute(L"/delayed.exe",L"/payload.exe",true);
        checkRoute(L"/payload.exe",L"/delayed.exe",false);
        checkRoute(L"/probe-only.exe",L"/delayed.exe",true);
        checkRoute(L"/missing",L"/payload.exe",true);
        CHECK(countTempStagingDirs()==stagingBefore);
    }
    // 6. downloadUpdatePackageIsolated: valid PE64 with uppercase matching SHA-256
    {
        std::wstring upperSha = childComputedSha256;
        for (wchar_t& c : upperSha) {
            if (c >= L'a' && c <= L'f') c = wchar_t(c - L'a' + L'A');
        }
        auto dl = downloadUpdatePackageIsolated(base + L"/payload.exe", upperSha, nullptr);
        CHECK(dl.status == DownloadStatus::Success);
        CHECK(dl.sha256 == childComputedSha256);
        std::error_code ec;
        fs::remove_all(fs::path(dl.filePath).parent_path(), ec);
    }
    CHECK(countTempStagingDirs() == stagingBefore);

    // 7. downloadUpdatePackageIsolated: SHA-256 mismatch cleans staging dir
    {
        const std::wstring wrongHash(64, L'f');
        auto dl = downloadUpdatePackageIsolated(base + L"/payload.exe", wrongHash, nullptr);
        CHECK(dl.status == DownloadStatus::HashMismatch);
        CHECK(dl.filePath.empty());
    }
    CHECK(countTempStagingDirs() == stagingBefore);

    // 8. downloadUpdatePackageIsolated: mid-download cancel terminates child & cleans announced staging dir
    {
        std::atomic<bool> cancelFlag{false};
        std::thread canceller([&]() {
            Sleep(180);
            cancelFlag.store(true, std::memory_order_release);
        });
        const auto t0 = std::chrono::steady_clock::now();
        auto dl = downloadUpdatePackageIsolated(base + L"/slow-payload.exe", L"", nullptr, &cancelFlag, 10000);
        const auto elapsedMs = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - t0).count();
        canceller.join();
        CHECK(dl.status == DownloadStatus::Cancelled);
        CHECK(dl.filePath.empty());
        CHECK(elapsedMs < 2000);
    }
    CHECK(countTempStagingDirs() == stagingBefore);

    server.stop();
    WSACleanup();
}

} // namespace

int main() {
    if (isUpdaterHelperCommandLine(GetCommandLineW())) {
        return runUpdaterHelperFromCommandLine(GetCommandLineW());
    }

    // Run pure-C++ + subprocess-isolated tests FIRST and prove zero WinHTTP/BCrypt/Schannel DLLs load in parent.
    testSemVer();
    testUrlNormalizationAndSafety();
    testManifestParsing();
    testOfficialUpdates();
    testPreferencesRoundTrip();
    testIsolatedSubprocessUpdate();

    CHECK(GetModuleHandleW(L"winhttp.dll") == nullptr);
    CHECK(GetModuleHandleW(L"bcrypt.dll") == nullptr);
    CHECK(GetModuleHandleW(L"schannel.dll") == nullptr);
    CHECK(GetModuleHandleW(L"wintrust.dll") == nullptr);

    // Then run direct in-process WinHTTP & BCrypt tests.
    testWinHttpIntegration();
    testPe64ValidationAndSha256();
    testDownloadAndSelfUpdate();

    if (gFailures != 0) {
        std::cerr << "FAILED: " << gFailures << " check(s) failed\n";
        return 1;
    }
    std::cout << "PASS: SemVer, URL safety, JSON/SHA-256 manifest, subprocess-isolated check+download (zero winhttp/bcrypt/schannel in parent), PE64 validation, direct WinHTTP E2E, atomic self-update/rollback, and UTF-8 Preferences\n";
    return 0;
}
