#include "ui_markdown.hpp"
#include <iostream>
#include <string>

namespace {

int gFailures = 0;

void check(bool cond, const char* msg) {
    if (!cond) {
        std::cerr << "FAIL: " << msg << '\n';
        ++gFailures;
    }
}

void testSafeHttpUrl() {
    using fs_md::isSafeHttpUrl;
    check(isSafeHttpUrl(L"https://github.com/user/FlowScope/releases/tag/v1.3.4"), "https github url");
    check(isSafeHttpUrl(L"http://flow.cmjjj.com/latest.json?v=1#top"), "http query+frag url");
    check(isSafeHttpUrl(L"HTTPS://EXAMPLE.COM:443/path"), "uppercase scheme+port");
    check(isSafeHttpUrl(L"http://127.0.0.1:9097/api"), "ipv4 loopback with port");
    check(isSafeHttpUrl(L"https://[::1]:8443/docs"), "ipv6 bracketed host");

    check(!isSafeHttpUrl(L""), "reject empty url");
    check(!isSafeHttpUrl(L"javascript:alert(1)"), "reject javascript scheme");
    check(!isSafeHttpUrl(L"JAVASCRIPT:void(0)"), "reject uppercase javascript");
    check(!isSafeHttpUrl(L"file:///C:/Windows/System32/cmd.exe"), "reject file scheme");
    check(!isSafeHttpUrl(L"data:text/html,<script>alert(1)</script>"), "reject data scheme");
    check(!isSafeHttpUrl(L"vbscript:msgbox(1)"), "reject vbscript scheme");
    check(!isSafeHttpUrl(L"mailto:test@example.com"), "reject mailto scheme");
    check(!isSafeHttpUrl(L"ms-msdt:/id"), "reject ms-msdt scheme");
    check(!isSafeHttpUrl(L"//evil.com/payload.exe"), "reject scheme-relative url");
    check(!isSafeHttpUrl(L"https://trusted.com@evil.com/x"), "reject userinfo @");
    check(!isSafeHttpUrl(L"https://example.com/a b"), "reject space in url");
    check(!isSafeHttpUrl(L"https://example.com/\"quoted\""), "reject quotes in url");
    check(!isSafeHttpUrl(L"https://example.com:0/"), "reject port 0");
    check(!isSafeHttpUrl(L"https://example.com:70000/"), "reject port overflow");
    check(!isSafeHttpUrl(L"https://"), "reject empty host");
    check(!isSafeHttpUrl(L"https://foo..bar/"), "reject double dot host");
}

void testHeadingsAndHorizontalRules() {
    const std::wstring md =
        L"# FlowScope v1.3.4\r\n"
        L"## 更新亮点 ##\n"
        L"### 性能优化 ###\n"
        L"#### 细节说明\n"
        L"##### 五级归一到四级\n"
        L"---\n"
        L"***\n"
        L"___\n"
        L"- - -\n";
    const auto blocks = fs_md::parseMarkdown(md);
    check(blocks.size() == 9, "headings + HRs block count");
    if (blocks.size() == 9) {
        check(blocks[0].kind == fs_md::BlockKind::Heading && blocks[0].level == 1, "H1 kind & level");
        check(blocks[0].spans.size() == 1 && blocks[0].spans[0].text == L"FlowScope v1.3.4", "H1 text");

        check(blocks[1].kind == fs_md::BlockKind::Heading && blocks[1].level == 2, "H2 kind & level");
        check(blocks[1].spans.size() == 1 && blocks[1].spans[0].text == L"更新亮点", "H2 trims trailing #");

        check(blocks[2].kind == fs_md::BlockKind::Heading && blocks[2].level == 3, "H3 kind & level");
        check(blocks[2].spans.size() == 1 && blocks[2].spans[0].text == L"性能优化", "H3 text");

        check(blocks[3].kind == fs_md::BlockKind::Heading && blocks[3].level == 4, "H4 kind & level");
        check(blocks[4].kind == fs_md::BlockKind::Heading && blocks[4].level == 4, "H5 clamped to level 4");

        check(blocks[5].kind == fs_md::BlockKind::HorizontalRule, "HR ---");
        check(blocks[6].kind == fs_md::BlockKind::HorizontalRule, "HR ***");
        check(blocks[7].kind == fs_md::BlockKind::HorizontalRule, "HR ___");
        check(blocks[8].kind == fs_md::BlockKind::HorizontalRule, "HR - - -");
    }
}

void testListsAndIndentation() {
    const std::wstring md =
        L"- 一级条目 A\n"
        L"  * 二级条目 B\n"
        L"    + 三级条目 C\n"
        L"      - 超深缩进限制到 2\n"
        L"\n"
        L"1. 第一步：检查更新\n"
        L"2. 第二步：下载验证\n"
        L"  1. 嵌套有序子项\n";
    const auto blocks = fs_md::parseMarkdown(md);
    check(blocks.size() == 7, "list blocks count");
    if (blocks.size() == 7) {
        check(blocks[0].kind == fs_md::BlockKind::BulletItem && blocks[0].level == 0, "bullet level 0");
        check(blocks[1].kind == fs_md::BlockKind::BulletItem && blocks[1].level == 1, "bullet level 1");
        check(blocks[2].kind == fs_md::BlockKind::BulletItem && blocks[2].level == 2, "bullet level 2");
        check(blocks[3].kind == fs_md::BlockKind::BulletItem && blocks[3].level == 2, "bullet clamped level 2");
        check(blocks[4].kind == fs_md::BlockKind::OrderedItem && blocks[4].label == L"1." && blocks[4].level == 0, "ordered 1.");
        check(blocks[5].kind == fs_md::BlockKind::OrderedItem && blocks[5].label == L"2." && blocks[5].level == 0, "ordered 2.");
        check(blocks[6].kind == fs_md::BlockKind::OrderedItem && blocks[6].label == L"1." && blocks[6].level == 1, "nested ordered");
    }
}

void testInlineFormattingAndLinks() {
    const auto spans = fs_md::parseInlineSpans(
        L"新增**暗黑模式**、__双下划线加粗__、*斜体*、_词界斜体_、***粗斜体***、~~废弃接口~~、`ui_markdown.hpp` 与 foo_bar_baz");
    auto hasSpan = [&](fs_md::SpanKind k, const std::wstring& txt) {
        for (const auto& s : spans) {
            if (s.kind == k && s.text == txt) return true;
        }
        return false;
    };
    check(hasSpan(fs_md::SpanKind::Bold, L"暗黑模式"), "CJK bold **");
    check(hasSpan(fs_md::SpanKind::Bold, L"双下划线加粗"), "CJK bold __");
    check(hasSpan(fs_md::SpanKind::Italic, L"斜体"), "italic *");
    check(hasSpan(fs_md::SpanKind::Italic, L"词界斜体"), "italic _");
    check(hasSpan(fs_md::SpanKind::BoldItalic, L"粗斜体"), "bold-italic ***");
    check(hasSpan(fs_md::SpanKind::Strike, L"废弃接口"), "strikethrough ~~");
    check(hasSpan(fs_md::SpanKind::InlineCode, L"ui_markdown.hpp"), "inline code preserves underscores");
    bool preservedSnake = false;
    for (const auto& s : spans) {
        if (s.kind == fs_md::SpanKind::Text && s.text.find(L"foo_bar_baz") != std::wstring::npos) {
            preservedSnake = true;
        }
    }
    check(preservedSnake, "snake_case identifier not mangled into italic");

    // Safe vs unsafe links
    const auto linkSpans = fs_md::parseInlineSpans(
        L"下载 [官方发布页](https://github.com/org/FlowScope/releases \"Releases\") "
        L"忽略 [XSS](javascript:alert(1)) 和 [本地文件](file:///C:/cmd.exe) "
        L"以及 [括号链接](https://en.wikipedia.org/wiki/Flow_(network))");
    int safeLinks = 0;
    bool foundOfficial = false;
    bool foundWiki = false;
    bool foundXssPlain = false;
    bool foundFilePlain = false;
    for (const auto& s : linkSpans) {
        if (s.kind == fs_md::SpanKind::Link) {
            ++safeLinks;
            check(fs_md::isSafeHttpUrl(s.url), "every emitted Link span must pass isSafeHttpUrl");
            if (s.text == L"官方发布页" && s.url == L"https://github.com/org/FlowScope/releases") foundOfficial = true;
            if (s.text == L"括号链接" && s.url == L"https://en.wikipedia.org/wiki/Flow_(network)") foundWiki = true;
        } else {
            check(s.url.empty(), "non-Link spans must have empty url");
            if (s.text.find(L"XSS") != std::wstring::npos) foundXssPlain = true;
            if (s.text.find(L"本地文件") != std::wstring::npos) foundFilePlain = true;
            check(s.text.find(L"javascript:") == std::wstring::npos, "unsafe js url not leaked into text");
            check(s.text.find(L"file:///") == std::wstring::npos, "unsafe file url not leaked into text");
        }
    }
    check(safeLinks == 2, "exactly 2 safe links extracted");
    check(foundOfficial, "safe official link parsed with title stripped");
    check(foundWiki, "safe link with balanced parens parsed");
    check(foundXssPlain, "javascript link degraded safely to plain text");
    check(foundFilePlain, "file link degraded safely to plain text");
}

void testCodeBlocksBlockquotesAndParagraphs() {
    const std::wstring md =
        L"第一行正文\r\n"
        L"第二行正文\r\n"
        L"\r\n"
        L"> 引用第一行\n"
        L"> 引用**加粗**第二行\n"
        L"\n"
        L"```cpp\n"
        L"// **not bold** inside code\n"
        L"int x = 1;\n"
        L"```\n";
    const auto blocks = fs_md::parseMarkdown(md);
    check(blocks.size() == 3, "paragraph + blockquote + codeblock count");
    if (blocks.size() == 3) {
        check(blocks[0].kind == fs_md::BlockKind::Paragraph, "block 0 is paragraph");
        check(blocks[0].spans.size() == 1 && blocks[0].spans[0].text == L"第一行正文\n第二行正文",
              "adjacent paragraph lines merged cleanly");

        check(blocks[1].kind == fs_md::BlockKind::Blockquote, "block 1 is blockquote");
        check(blocks[1].spans.size() == 3 && blocks[1].spans[1].kind == fs_md::SpanKind::Bold &&
              blocks[1].spans[1].text == L"加粗", "consecutive quote lines merged with inline spans");

        check(blocks[2].kind == fs_md::BlockKind::CodeBlock, "block 2 is codeblock");
        check(blocks[2].label == L"cpp", "codeblock language tag");
        check(blocks[2].codeLines.size() == 2 &&
              blocks[2].codeLines[0] == L"// **not bold** inside code" &&
              blocks[2].codeLines[1] == L"int x = 1;", "codeblock preserves verbatim lines");
    }
}

void testStripMarkdownToPlainText() {
    const std::wstring md =
        L"## v1.3.4 更新日志\n\n"
        L"- 新增 **Markdown** 渲染与 `Consolas` 代码块\n"
        L"  - 支持 [官网](https://flow.cmjjj.com) 与 ~~旧控件~~\n"
        L"1. 首项说明\n\n"
        L"> 提示：无需 WebView2\n\n"
        L"```ps1\n"
        L".\\build.ps1\n"
        L"```\n";
    const std::wstring plain = fs_md::stripMarkdownToPlainText(md);
    check(plain.find(L"v1.3.4 更新日志") != std::wstring::npos, "plain contains heading text");
    check(plain.find(L"##") == std::wstring::npos, "plain strips heading markers");
    check(plain.find(L"**") == std::wstring::npos, "plain strips bold markers");
    check(plain.find(L"~~") == std::wstring::npos, "plain strips strike markers");
    check(plain.find(L"`") == std::wstring::npos, "plain strips backticks");
    check(plain.find(L"- 新增 Markdown 渲染与 Consolas 代码块") != std::wstring::npos, "plain formats bullet");
    check(plain.find(L"  - 支持 官网 与 旧控件") != std::wstring::npos, "plain formats nested bullet & strips link syntax");
    check(plain.find(L"1. 首项说明") != std::wstring::npos, "plain formats ordered item");
    check(plain.find(L"提示：无需 WebView2") != std::wstring::npos, "plain keeps blockquote text");
    check(plain.find(L".\\build.ps1") != std::wstring::npos, "plain keeps code block lines");
}

void testMalformedAndEdgeCases() {
    check(fs_md::parseMarkdown(L"").empty(), "empty markdown produces 0 blocks");
    check(fs_md::parseMarkdown(L"   \r\n\t\n  ").empty(), "whitespace-only markdown produces 0 blocks");

    // Unclosed inline markers must never loop or slice out of bounds
    const auto malformed = fs_md::parseInlineSpans(
        L"**unclosed bold `unclosed code [broken](https://example.com ~~strike ***tri \\*escaped\\*");
    check(!malformed.empty(), "malformed inline produces safe spans");
    for (const auto& s : malformed) {
        check(s.kind != fs_md::SpanKind::Link, "unclosed link must not become Link");
    }

    // Empty and unclosed fenced code blocks + BOM + emoji surrogate pair
    const std::wstring edgeMd =
        L"\xFEFF# \xD83D\xDE80 FlowScope\r"
        L"```\n"
        L"```\n"
        L"```json\n"
        L"{\"version\": \"1.3.4\"}\n";
    const auto blocks = fs_md::parseMarkdown(edgeMd);
    check(blocks.size() == 3, "BOM + emoji heading + empty fence + unclosed fence");
    if (blocks.size() == 3) {
        check(blocks[0].kind == fs_md::BlockKind::Heading && blocks[0].level == 1, "BOM stripped before H1");
        check(blocks[0].spans.size() == 1 && blocks[0].spans[0].text == L"\xD83D\xDE80 FlowScope",
              "UTF-16 surrogate pair preserved in heading");
        check(blocks[1].kind == fs_md::BlockKind::CodeBlock && blocks[1].codeLines.empty(), "empty fenced code block");
        check(blocks[2].kind == fs_md::BlockKind::CodeBlock && blocks[2].label == L"json" &&
              blocks[2].codeLines.size() == 1, "unclosed fenced code block captured safely");
    }
}

} // namespace

int main() {
    testSafeHttpUrl();
    testHeadingsAndHorizontalRules();
    testListsAndIndentation();
    testInlineFormattingAndLinks();
    testCodeBlocksBlockquotesAndParagraphs();
    testStripMarkdownToPlainText();
    testMalformedAndEdgeCases();

    if (gFailures > 0) {
        std::cerr << "FAILED: " << gFailures << " check(s) failed\n";
        return 1;
    }
    std::cout << "PASS: all markdown parser, safe URL filtering, and plain-text stripping checks succeeded\n";
    return 0;
}
