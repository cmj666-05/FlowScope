#pragma once
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <windowsx.h>
#include <shellapi.h>
#include <objidl.h>
#include <gdiplus.h>
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <cwctype>
#include <string>
#include <string_view>
#include <utility>
#include <vector>
#include "ui_theme.hpp"
#include "ui_font.hpp"

namespace fs_md {

enum class SpanKind {
    Text,
    Bold,
    Italic,
    BoldItalic,
    Strike,
    InlineCode,
    Link
};

struct InlineSpan {
    SpanKind kind{SpanKind::Text};
    std::wstring text;
    std::wstring url; // Non-empty only when kind == SpanKind::Link && isSafeHttpUrl(url)
};

enum class BlockKind {
    Heading,
    Paragraph,
    BulletItem,
    OrderedItem,
    Blockquote,
    CodeBlock,
    HorizontalRule
};

struct Block {
    BlockKind kind{BlockKind::Paragraph};
    int level{0};                        // Heading: 1..4; BulletItem/OrderedItem: indent level 0..2
    std::wstring label;                  // OrderedItem: e.g. L"1."; CodeBlock: optional language label
    std::vector<InlineSpan> spans;       // Heading, Paragraph, BulletItem, OrderedItem, Blockquote
    std::vector<std::wstring> codeLines; // CodeBlock verbatim lines
};

namespace detail {

inline bool isAsciiDigit(wchar_t c) noexcept { return c >= L'0' && c <= L'9'; }
inline bool isAsciiAlpha(wchar_t c) noexcept {
    return (c >= L'A' && c <= L'Z') || (c >= L'a' && c <= L'z');
}
inline bool isAsciiAlnum(wchar_t c) noexcept { return isAsciiAlpha(c) || isAsciiDigit(c); }
inline bool isAsciiHex(wchar_t c) noexcept {
    return isAsciiDigit(c) || (c >= L'A' && c <= L'F') || (c >= L'a' && c <= L'f');
}

inline wchar_t toAsciiLower(wchar_t c) noexcept {
    return (c >= L'A' && c <= L'Z') ? wchar_t(c - L'A' + L'a') : c;
}

inline bool startsWithIcase(std::wstring_view s, std::wstring_view prefix) noexcept {
    if (s.size() < prefix.size()) return false;
    for (size_t i = 0; i < prefix.size(); ++i) {
        if (toAsciiLower(s[i]) != toAsciiLower(prefix[i])) return false;
    }
    return true;
}

inline std::wstring_view trimSpaceTab(std::wstring_view s) noexcept {
    while (!s.empty() && (s.front() == L' ' || s.front() == L'\t')) s.remove_prefix(1);
    while (!s.empty() && (s.back() == L' ' || s.back() == L'\t')) s.remove_suffix(1);
    return s;
}

inline bool hasUnsafeUrlChars(std::wstring_view s) noexcept {
    for (wchar_t c : s) {
        if (c <= 0x20 || c == 0x7F || std::iswspace(c) || std::iswcntrl(c)) return true;
        if (c == L'"' || c == L'\'' || c == L'<' || c == L'>' ||
            c == L'\\' || c == L'`' || c == L'|' || c == L'^') return true;
    }
    return false;
}

inline bool isValidHostName(std::wstring_view host) noexcept {
    if (host.empty() || host.size() > 253) return false;
    if (host.front() == L'[' && host.back() == L']') {
        const auto inner = host.substr(1, host.size() - 2);
        if (inner.empty() || inner.find(L':') == std::wstring_view::npos) return false;
        for (wchar_t c : inner) {
            if (!isAsciiHex(c) && c != L':' && c != L'.') return false;
        }
        return true;
    }
    if (host.front() == L'.' || host.back() == L'.' ||
        host.front() == L'-' || host.back() == L'-') return false;
    bool hasAlnum = false;
    wchar_t prev = 0;
    for (wchar_t c : host) {
        if (isAsciiAlnum(c)) {
            hasAlnum = true;
        } else if (c == L'.') {
            if (prev == L'.' || prev == L'-') return false;
        } else if (c == L'-') {
            if (prev == L'.') return false;
        } else {
            return false;
        }
        prev = c;
    }
    return hasAlnum;
}

inline bool isWordChar(wchar_t c) noexcept {
    return isAsciiAlnum(c) || c == L'_';
}

inline bool isEscapablePunct(wchar_t c) noexcept {
    return c == L'\\' || c == L'*' || c == L'_' || c == L'`' ||
           c == L'[' || c == L']' || c == L'(' || c == L')' ||
           c == L'~' || c == L'#' || c == L'>' || c == L'-' || c == L'+';
}

inline void appendSpan(std::vector<InlineSpan>& out, SpanKind kind, std::wstring_view text, std::wstring_view url = {}) {
    if (text.empty()) return;
    if (kind == SpanKind::Text && !out.empty() && out.back().kind == SpanKind::Text) {
        out.back().text.append(text);
        return;
    }
    InlineSpan sp;
    sp.kind = kind;
    sp.text.assign(text);
    sp.url.assign(url);
    out.push_back(std::move(sp));
}

inline void appendChar(std::vector<InlineSpan>& out, wchar_t c) {
    if (!out.empty() && out.back().kind == SpanKind::Text) {
        out.back().text.push_back(c);
        return;
    }
    InlineSpan sp;
    sp.kind = SpanKind::Text;
    sp.text.push_back(c);
    out.push_back(std::move(sp));
}

} // namespace detail

// Strict URL validator matching updater.cpp: allows ONLY http:// or https:// with valid host,
// no userinfo (@), no whitespace/control/unsafe characters, valid optional port.
inline bool isSafeHttpUrl(std::wstring_view url) noexcept {
    constexpr size_t kMaxUrlLen = 2048;
    if (url.empty() || url.size() > kMaxUrlLen || detail::hasUnsafeUrlChars(url)) return false;

    size_t schemeLen = 0;
    if (detail::startsWithIcase(url, L"https://")) {
        schemeLen = 8;
    } else if (detail::startsWithIcase(url, L"http://")) {
        schemeLen = 7;
    } else {
        return false;
    }

    const std::wstring_view rest = url.substr(schemeLen);
    const size_t authEnd = rest.find_first_of(L"/?#");
    const std::wstring_view authority = rest.substr(0, authEnd);
    if (authority.empty()) return false;
    if (authority.find(L'@') != std::wstring_view::npos) return false;

    std::wstring_view hostView;
    std::wstring_view portView;
    if (authority.front() == L'[') {
        const size_t close = authority.find(L']');
        if (close == std::wstring_view::npos || close <= 1) return false;
        hostView = authority.substr(0, close + 1);
        const auto after = authority.substr(close + 1);
        if (!after.empty()) {
            if (after.front() != L':' || after.size() == 1) return false;
            portView = after.substr(1);
        }
    } else {
        const size_t colon = authority.find(L':');
        if (colon == std::wstring_view::npos) {
            hostView = authority;
        } else {
            if (authority.find(L':', colon + 1) != std::wstring_view::npos) return false;
            hostView = authority.substr(0, colon);
            portView = authority.substr(colon + 1);
            if (portView.empty()) return false;
        }
    }

    if (!detail::isValidHostName(hostView)) return false;

    if (!portView.empty()) {
        if (portView.size() > 5) return false;
        uint32_t acc = 0;
        for (wchar_t c : portView) {
            if (!detail::isAsciiDigit(c)) return false;
            acc = acc * 10 + uint32_t(c - L'0');
        }
        if (acc == 0 || acc > 65535) return false;
    }
    return true;
}

inline std::vector<InlineSpan> parseInlineSpans(std::wstring_view src) {
    std::vector<InlineSpan> out;
    const size_t n = src.size();
    size_t i = 0;

    auto findClosingSameLine = [&](size_t from, std::wstring_view delim, bool checkUnderscoreBoundary) -> size_t {
        size_t pos = from;
        while (pos + delim.size() <= n) {
            if (src[pos] == L'\n') return std::wstring_view::npos;
            if (src[pos] == L'\\' && pos + 1 < n && detail::isEscapablePunct(src[pos + 1])) {
                pos += 2;
                continue;
            }
            if (src.substr(pos, delim.size()) == delim) {
                const bool prevSpace = (pos > from) && (src[pos - 1] == L' ' || src[pos - 1] == L'\t');
                if (!prevSpace && pos > from) {
                    if (!checkUnderscoreBoundary ||
                        pos + delim.size() >= n || !detail::isWordChar(src[pos + delim.size()])) {
                        return pos;
                    }
                }
            }
            ++pos;
        }
        return std::wstring_view::npos;
    };

    while (i < n) {
        const wchar_t c = src[i];

        // Backslash escape
        if (c == L'\\' && i + 1 < n && detail::isEscapablePunct(src[i + 1])) {
            detail::appendChar(out, src[i + 1]);
            i += 2;
            continue;
        }

        // Inline code: `...` or ``...``
        if (c == L'`') {
            size_t ticks = 0;
            while (i + ticks < n && src[i + ticks] == L'`') ++ticks;
            size_t close = std::wstring_view::npos;
            size_t p = i + ticks;
            while (p < n && src[p] != L'\n') {
                if (src[p] == L'`') {
                    size_t run = 0;
                    while (p + run < n && src[p + run] == L'`') ++run;
                    if (run == ticks) {
                        close = p;
                        break;
                    }
                    p += run;
                } else {
                    ++p;
                }
            }
            if (close != std::wstring_view::npos && close > i + ticks) {
                std::wstring_view code = src.substr(i + ticks, close - (i + ticks));
                if (code.size() >= 2 && code.front() == L' ' && code.back() == L' ') {
                    bool allSpaces = true;
                    for (wchar_t ch : code) {
                        if (ch != L' ') { allSpaces = false; break; }
                    }
                    if (!allSpaces) {
                        code.remove_prefix(1);
                        code.remove_suffix(1);
                    }
                }
                detail::appendSpan(out, SpanKind::InlineCode, code);
                i = close + ticks;
                continue;
            }
            detail::appendSpan(out, SpanKind::Text, src.substr(i, ticks));
            i += ticks;
            continue;
        }

        // Link: [label](url) (and gracefully render ![alt](url) as alt text)
        if (c == L'[' || (c == L'!' && i + 1 < n && src[i + 1] == L'[')) {
            const bool isImage = (c == L'!');
            const size_t openBr = isImage ? (i + 1) : i;
            int depth = 1;
            size_t closeBr = std::wstring_view::npos;
            for (size_t p = openBr + 1; p < n && src[p] != L'\n'; ++p) {
                if (src[p] == L'\\' && p + 1 < n) { ++p; continue; }
                if (src[p] == L'[') ++depth;
                else if (src[p] == L']') {
                    --depth;
                    if (depth == 0) { closeBr = p; break; }
                }
            }
            if (closeBr != std::wstring_view::npos && closeBr + 1 < n && src[closeBr + 1] == L'(') {
                int pDepth = 1;
                size_t closePar = std::wstring_view::npos;
                for (size_t p = closeBr + 2; p < n && src[p] != L'\n'; ++p) {
                    if (src[p] == L'\\' && p + 1 < n) { ++p; continue; }
                    if (src[p] == L'(') ++pDepth;
                    else if (src[p] == L')') {
                        --pDepth;
                        if (pDepth == 0) { closePar = p; break; }
                    }
                }
                if (closePar != std::wstring_view::npos) {
                    std::wstring_view label = src.substr(openBr + 1, closeBr - (openBr + 1));
                    std::wstring_view dest = detail::trimSpaceTab(src.substr(closeBr + 2, closePar - (closeBr + 2)));
                    // Optional quoted title: (https://example.com "Title")
                    const size_t sp = dest.find_first_of(L" \t");
                    if (sp != std::wstring_view::npos) {
                        const auto rest = detail::trimSpaceTab(dest.substr(sp));
                        if (!rest.empty() && (rest.front() == L'"' || rest.front() == L'\'')) {
                            dest = dest.substr(0, sp);
                        }
                    }
                    if (dest.size() >= 2 && dest.front() == L'<' && dest.back() == L'>') {
                        dest = dest.substr(1, dest.size() - 2);
                    }
                    if (!isImage && isSafeHttpUrl(dest)) {
                        detail::appendSpan(out, SpanKind::Link, label.empty() ? dest : label, dest);
                    } else {
                        // Unsafe URL or image: render label safely as plain text with NO clickable URL
                        detail::appendSpan(out, SpanKind::Text, label);
                    }
                    i = closePar + 1;
                    continue;
                }
            }
        }

        // Strikethrough: ~~...~~
        if (c == L'~' && i + 1 < n && src[i + 1] == L'~' &&
            i + 2 < n && src[i + 2] != L' ' && src[i + 2] != L'\t' && src[i + 2] != L'~') {
            const size_t close = findClosingSameLine(i + 2, L"~~", false);
            if (close != std::wstring_view::npos) {
                detail::appendSpan(out, SpanKind::Strike, src.substr(i + 2, close - (i + 2)));
                i = close + 2;
                continue;
            }
        }

        // BoldItalic: ***...*** or ___...___
        if ((c == L'*' || c == L'_') && i + 2 < n && src[i + 1] == c && src[i + 2] == c &&
            i + 3 < n && src[i + 3] != L' ' && src[i + 3] != L'\t' && src[i + 3] != c) {
            const bool isUnder = (c == L'_');
            const bool openOk = !isUnder || i == 0 || !detail::isWordChar(src[i - 1]);
            if (openOk) {
                const std::wstring_view delim = isUnder ? L"___" : L"***";
                const size_t close = findClosingSameLine(i + 3, delim, isUnder);
                if (close != std::wstring_view::npos) {
                    detail::appendSpan(out, SpanKind::BoldItalic, src.substr(i + 3, close - (i + 3)));
                    i = close + 3;
                    continue;
                }
            }
        }

        // Bold: **...** or __...__
        if ((c == L'*' || c == L'_') && i + 1 < n && src[i + 1] == c &&
            i + 2 < n && src[i + 2] != L' ' && src[i + 2] != L'\t' && src[i + 2] != c) {
            const bool isUnder = (c == L'_');
            const bool openOk = !isUnder || i == 0 || !detail::isWordChar(src[i - 1]);
            if (openOk) {
                const std::wstring_view delim = isUnder ? L"__" : L"**";
                const size_t close = findClosingSameLine(i + 2, delim, isUnder);
                if (close != std::wstring_view::npos) {
                    detail::appendSpan(out, SpanKind::Bold, src.substr(i + 2, close - (i + 2)));
                    i = close + 2;
                    continue;
                }
            }
        }

        // Italic: *...* or _..._
        if ((c == L'*' || c == L'_') &&
            i + 1 < n && src[i + 1] != L' ' && src[i + 1] != L'\t' && src[i + 1] != c) {
            const bool isUnder = (c == L'_');
            const bool openOk = !isUnder || i == 0 || !detail::isWordChar(src[i - 1]);
            if (openOk) {
                const std::wstring_view delim = isUnder ? L"_" : L"*";
                const size_t close = findClosingSameLine(i + 1, delim, isUnder);
                if (close != std::wstring_view::npos) {
                    detail::appendSpan(out, SpanKind::Italic, src.substr(i + 1, close - (i + 1)));
                    i = close + 1;
                    continue;
                }
            }
        }

        detail::appendChar(out, c);
        ++i;
    }

    return out;
}

namespace detail {

inline std::vector<std::wstring_view> splitLines(std::wstring_view md) {
    if (!md.empty() && md.front() == wchar_t(0xFEFF)) md.remove_prefix(1);
    std::vector<std::wstring_view> lines;
    size_t pos = 0;
    const size_t n = md.size();
    while (pos < n) {
        size_t end = pos;
        while (end < n && md[end] != L'\n' && md[end] != L'\r') ++end;
        lines.push_back(md.substr(pos, end - pos));
        if (end >= n) break;
        if (md[end] == L'\r' && end + 1 < n && md[end + 1] == L'\n') pos = end + 2;
        else pos = end + 1;
    }
    return lines;
}

inline void measureIndent(std::wstring_view line, int& spacesOut, size_t& firstNonWsOut) noexcept {
    int spaces = 0;
    size_t i = 0;
    while (i < line.size()) {
        if (line[i] == L' ') { ++spaces; ++i; }
        else if (line[i] == L'\t') { spaces += 2; ++i; }
        else break;
    }
    spacesOut = spaces;
    firstNonWsOut = i;
}

inline bool isBlankLine(std::wstring_view line) noexcept {
    for (wchar_t c : line) {
        if (c != L' ' && c != L'\t') return false;
    }
    return true;
}

inline bool isFenceStart(std::wstring_view line, wchar_t& fenceChar, size_t& fenceLen, std::wstring& langOut) {
    int spaces = 0;
    size_t i = 0;
    measureIndent(line, spaces, i);
    if (spaces > 3 || i >= line.size()) return false;
    const wchar_t ch = line[i];
    if (ch != L'`' && ch != L'~') return false;
    size_t count = 0;
    while (i + count < line.size() && line[i + count] == ch) ++count;
    if (count < 3) return false;
    const std::wstring_view info = trimSpaceTab(line.substr(i + count));
    if (ch == L'`' && info.find(L'`') != std::wstring_view::npos) return false;
    fenceChar = ch;
    fenceLen = count;
    // Keep only the language token (first whitespace-delimited token) if present
    const size_t sp = info.find_first_of(L" \t");
    langOut.assign(sp == std::wstring_view::npos ? info : info.substr(0, sp));
    return true;
}

inline bool isFenceClose(std::wstring_view line, wchar_t fenceChar, size_t fenceLen) noexcept {
    int spaces = 0;
    size_t i = 0;
    measureIndent(line, spaces, i);
    if (spaces > 3 || i >= line.size() || line[i] != fenceChar) return false;
    size_t count = 0;
    while (i + count < line.size() && line[i + count] == fenceChar) ++count;
    if (count < fenceLen) return false;
    for (size_t p = i + count; p < line.size(); ++p) {
        if (line[p] != L' ' && line[p] != L'\t') return false;
    }
    return true;
}

inline bool isHorizontalRule(std::wstring_view line) noexcept {
    int spaces = 0;
    size_t i = 0;
    measureIndent(line, spaces, i);
    if (spaces > 3 || i >= line.size()) return false;
    const wchar_t ch = line[i];
    if (ch != L'-' && ch != L'*' && ch != L'_') return false;
    int count = 0;
    for (size_t p = i; p < line.size(); ++p) {
        if (line[p] == ch) ++count;
        else if (line[p] != L' ' && line[p] != L'\t') return false;
    }
    return count >= 3;
}

inline bool parseHeadingLine(std::wstring_view line, int& levelOut, std::wstring_view& contentOut) noexcept {
    int spaces = 0;
    size_t i = 0;
    measureIndent(line, spaces, i);
    if (spaces > 3 || i >= line.size() || line[i] != L'#') return false;
    int hashes = 0;
    while (i + size_t(hashes) < line.size() && line[i + size_t(hashes)] == L'#') ++hashes;
    if (hashes < 1 || hashes > 6) return false;
    const size_t after = i + size_t(hashes);
    if (after < line.size() && line[after] != L' ' && line[after] != L'\t') return false;
    std::wstring_view content = trimSpaceTab(line.substr(after));
    // Strip optional closing ATX '#' sequence
    if (!content.empty() && content.back() == L'#') {
        size_t end = content.size();
        while (end > 0 && content[end - 1] == L'#') --end;
        if (end == 0 || content[end - 1] == L' ' || content[end - 1] == L'\t') {
            content = trimSpaceTab(content.substr(0, end));
        }
    }
    levelOut = std::clamp(hashes, 1, 4);
    contentOut = content;
    return true;
}

inline bool parseBlockquoteLine(std::wstring_view line, std::wstring_view& contentOut) noexcept {
    int spaces = 0;
    size_t i = 0;
    measureIndent(line, spaces, i);
    if (spaces > 3 || i >= line.size() || line[i] != L'>') return false;
    size_t start = i + 1;
    if (start < line.size() && (line[start] == L' ' || line[start] == L'\t')) ++start;
    contentOut = trimSpaceTab(line.substr(start));
    return true;
}

inline bool parseBulletLine(std::wstring_view line, int& indentLevelOut, std::wstring_view& contentOut) noexcept {
    int spaces = 0;
    size_t i = 0;
    measureIndent(line, spaces, i);
    if (i + 1 >= line.size()) return false;
    const wchar_t ch = line[i];
    if ((ch != L'-' && ch != L'*' && ch != L'+') || (line[i + 1] != L' ' && line[i + 1] != L'\t')) {
        return false;
    }
    indentLevelOut = std::clamp(spaces / 2, 0, 2);
    contentOut = trimSpaceTab(line.substr(i + 2));
    return true;
}

inline bool parseOrderedLine(std::wstring_view line, int& indentLevelOut, std::wstring& labelOut, std::wstring_view& contentOut) {
    int spaces = 0;
    size_t i = 0;
    measureIndent(line, spaces, i);
    if (i >= line.size() || !isAsciiDigit(line[i])) return false;
    size_t d = i;
    while (d < line.size() && isAsciiDigit(line[d]) && (d - i) < 6) ++d;
    if (d == i || d + 1 >= line.size()) return false;
    if ((line[d] != L'.' && line[d] != L')') || (line[d + 1] != L' ' && line[d + 1] != L'\t')) {
        return false;
    }
    indentLevelOut = std::clamp(spaces / 2, 0, 2);
    labelOut.assign(line.substr(i, d - i + 1));
    contentOut = trimSpaceTab(line.substr(d + 2));
    return true;
}

inline void appendMergedLine(std::wstring& acc, std::wstring_view line) {
    std::wstring_view t = trimSpaceTab(line);
    if (!t.empty() && t.back() == L'\\') {
        size_t bs = 0;
        while (bs < t.size() && t[t.size() - 1 - bs] == L'\\') ++bs;
        if (bs % 2 == 1) t.remove_suffix(1);
    }
    if (!acc.empty()) acc.push_back(L'\n');
    acc.append(t);
}

} // namespace detail

inline std::vector<Block> parseMarkdown(std::wstring_view md) {
    std::vector<Block> blocks;
    const auto lines = detail::splitLines(md);
    const size_t total = lines.size();

    std::wstring paraBuf;
    auto flushParagraph = [&]() {
        if (paraBuf.empty()) return;
        Block b;
        b.kind = BlockKind::Paragraph;
        b.spans = parseInlineSpans(paraBuf);
        blocks.push_back(std::move(b));
        paraBuf.clear();
    };

    size_t idx = 0;
    while (idx < total) {
        const std::wstring_view line = lines[idx];

        if (detail::isBlankLine(line)) {
            flushParagraph();
            ++idx;
            continue;
        }

        // Fenced code block
        wchar_t fenceChar = 0;
        size_t fenceLen = 0;
        std::wstring lang;
        if (detail::isFenceStart(line, fenceChar, fenceLen, lang)) {
            flushParagraph();
            Block b;
            b.kind = BlockKind::CodeBlock;
            b.label = std::move(lang);
            ++idx;
            while (idx < total && !detail::isFenceClose(lines[idx], fenceChar, fenceLen)) {
                b.codeLines.emplace_back(lines[idx]);
                ++idx;
            }
            if (idx < total) ++idx; // consume closing fence
            blocks.push_back(std::move(b));
            continue;
        }

        // Horizontal rule (must check before bullet item because "* * *" / "---")
        if (detail::isHorizontalRule(line)) {
            flushParagraph();
            Block b;
            b.kind = BlockKind::HorizontalRule;
            blocks.push_back(std::move(b));
            ++idx;
            continue;
        }

        // Heading
        int hLevel = 0;
        std::wstring_view hContent;
        if (detail::parseHeadingLine(line, hLevel, hContent)) {
            flushParagraph();
            Block b;
            b.kind = BlockKind::Heading;
            b.level = hLevel;
            b.spans = parseInlineSpans(hContent);
            blocks.push_back(std::move(b));
            ++idx;
            continue;
        }

        // Blockquote (merge consecutive '>' lines)
        std::wstring_view qContent;
        if (detail::parseBlockquoteLine(line, qContent)) {
            flushParagraph();
            std::wstring qBuf(qContent);
            ++idx;
            while (idx < total) {
                std::wstring_view nextQ;
                if (!detail::parseBlockquoteLine(lines[idx], nextQ)) break;
                if (!qBuf.empty() || !nextQ.empty()) {
                    qBuf.push_back(L'\n');
                    qBuf.append(nextQ);
                }
                ++idx;
            }
            Block b;
            b.kind = BlockKind::Blockquote;
            b.spans = parseInlineSpans(qBuf);
            blocks.push_back(std::move(b));
            continue;
        }

        // Bullet list item
        int indentLevel = 0;
        std::wstring_view itemContent;
        if (detail::parseBulletLine(line, indentLevel, itemContent)) {
            flushParagraph();
            std::wstring itemBuf(itemContent);
            ++idx;
            while (idx < total && !detail::isBlankLine(lines[idx])) {
                int sp = 0;
                size_t first = 0;
                detail::measureIndent(lines[idx], sp, first);
                wchar_t fc = 0;
                size_t fl = 0;
                std::wstring tmpL;
                int tmpLv = 0;
                std::wstring_view tmpC;
                if (sp < 2 || detail::isFenceStart(lines[idx], fc, fl, tmpL) ||
                    detail::isHorizontalRule(lines[idx]) ||
                    detail::parseHeadingLine(lines[idx], tmpLv, tmpC) ||
                    detail::parseBlockquoteLine(lines[idx], tmpC) ||
                    detail::parseBulletLine(lines[idx], tmpLv, tmpC) ||
                    detail::parseOrderedLine(lines[idx], tmpLv, tmpL, tmpC)) {
                    break;
                }
                detail::appendMergedLine(itemBuf, lines[idx]);
                ++idx;
            }
            Block b;
            b.kind = BlockKind::BulletItem;
            b.level = indentLevel;
            b.spans = parseInlineSpans(itemBuf);
            blocks.push_back(std::move(b));
            continue;
        }

        // Ordered list item
        std::wstring ordLabel;
        if (detail::parseOrderedLine(line, indentLevel, ordLabel, itemContent)) {
            flushParagraph();
            std::wstring itemBuf(itemContent);
            ++idx;
            while (idx < total && !detail::isBlankLine(lines[idx])) {
                int sp = 0;
                size_t first = 0;
                detail::measureIndent(lines[idx], sp, first);
                wchar_t fc = 0;
                size_t fl = 0;
                std::wstring tmpL;
                int tmpLv = 0;
                std::wstring_view tmpC;
                if (sp < 2 || detail::isFenceStart(lines[idx], fc, fl, tmpL) ||
                    detail::isHorizontalRule(lines[idx]) ||
                    detail::parseHeadingLine(lines[idx], tmpLv, tmpC) ||
                    detail::parseBlockquoteLine(lines[idx], tmpC) ||
                    detail::parseBulletLine(lines[idx], tmpLv, tmpC) ||
                    detail::parseOrderedLine(lines[idx], tmpLv, tmpL, tmpC)) {
                    break;
                }
                detail::appendMergedLine(itemBuf, lines[idx]);
                ++idx;
            }
            Block b;
            b.kind = BlockKind::OrderedItem;
            b.level = indentLevel;
            b.label = std::move(ordLabel);
            b.spans = parseInlineSpans(itemBuf);
            blocks.push_back(std::move(b));
            continue;
        }

        // Normal paragraph line
        detail::appendMergedLine(paraBuf, line);
        ++idx;
    }
    flushParagraph();
    return blocks;
}

inline std::wstring stripMarkdownToPlainText(const std::wstring& md) {
    const auto blocks = parseMarkdown(md);
    std::wstring out;
    auto appendSpansText = [&](const std::vector<InlineSpan>& spans) {
        for (const auto& sp : spans) out.append(sp.text);
    };
    auto isListBlock = [](BlockKind k) noexcept {
        return k == BlockKind::BulletItem || k == BlockKind::OrderedItem;
    };

    for (size_t i = 0; i < blocks.size(); ++i) {
        const auto& b = blocks[i];
        if (i > 0) {
            const bool compact = isListBlock(blocks[i - 1].kind) && isListBlock(b.kind);
            out.append(compact ? L"\n" : L"\n\n");
        }
        switch (b.kind) {
        case BlockKind::Heading:
        case BlockKind::Paragraph:
        case BlockKind::Blockquote:
            appendSpansText(b.spans);
            break;
        case BlockKind::BulletItem:
            out.append(size_t(std::max(0, b.level)) * 2, L' ');
            out.append(L"- ");
            appendSpansText(b.spans);
            break;
        case BlockKind::OrderedItem:
            out.append(size_t(std::max(0, b.level)) * 2, L' ');
            out.append(b.label);
            out.push_back(L' ');
            appendSpansText(b.spans);
            break;
        case BlockKind::CodeBlock:
            for (size_t j = 0; j < b.codeLines.size(); ++j) {
                if (j > 0) out.push_back(L'\n');
                out.append(b.codeLines[j]);
            }
            break;
        case BlockKind::HorizontalRule:
            out.append(L"---");
            break;
        }
    }
    return out;
}

namespace detail {

inline Gdiplus::Color gdipColor(COLORREF c, BYTE alpha = 255) noexcept {
    return Gdiplus::Color(alpha, GetRValue(c), GetGValue(c), GetBValue(c));
}

inline void addRoundRectPath(Gdiplus::GraphicsPath& path, float x, float y, float w, float h, float r) {
    r = (std::min)({r, w * 0.5f, h * 0.5f});
    if (r <= 0.5f) {
        path.AddRectangle(Gdiplus::RectF(x, y, w, h));
        return;
    }
    const float d = r * 2.f;
    path.AddArc(x, y, d, d, 180.f, 90.f);
    path.AddArc(x + w - d, y, d, d, 270.f, 90.f);
    path.AddArc(x + w - d, y + h - d, d, d, 0.f, 90.f);
    path.AddArc(x, y + h - d, d, d, 90.f, 90.f);
    path.CloseFigure();
}

inline void drawRoundRect(Gdiplus::Graphics& gfx, float x, float y, float w, float h, float r,
                          COLORREF fillCol, BYTE fillAlpha, COLORREF strokeCol, float strokeW, BYTE strokeAlpha) {
    if (w <= 0.f || h <= 0.f) return;
    const float inset = strokeW > 0.f ? 0.5f * strokeW : 0.f;
    Gdiplus::GraphicsPath path;
    addRoundRectPath(path, x + inset, y + inset,
                     (std::max)(0.5f, w - inset * 2.f), (std::max)(0.5f, h - inset * 2.f), r);
    if (fillAlpha > 0) {
        Gdiplus::SolidBrush brush(gdipColor(fillCol, fillAlpha));
        gfx.FillPath(&brush, &path);
    }
    if (strokeW > 0.f && strokeAlpha > 0) {
        Gdiplus::Pen pen(gdipColor(strokeCol, strokeAlpha), (std::max)(1.f, strokeW));
        gfx.DrawPath(&pen, &path);
    }
}

inline bool isCjkChar(wchar_t c) noexcept {
    return (c >= 0x3000 && c <= 0x30FF) ||
           (c >= 0x3400 && c <= 0x4DBF) ||
           (c >= 0x4E00 && c <= 0x9FFF) ||
           (c >= 0xAC00 && c <= 0xD7AF) ||
           (c >= 0xF900 && c <= 0xFAFF) ||
           (c >= 0xFF00 && c <= 0xFFEF);
}

inline bool isClosingPunct(wchar_t c) noexcept {
    switch (c) {
    case L'。': case L'，': case L'、': case L'；': case L'：':
    case L'！': case L'？': case L'）': case L'》': case L'】':
    case L'」': case L'』': case L'”': case L'’':
    case L'.': case L',': case L';': case L':': case L'!': case L'?':
    case L')': case L']':
        return true;
    default:
        return false;
    }
}

inline std::wstring toClipboardCrLf(const std::wstring& text) {
    std::wstring out;
    out.reserve(text.size() + 32);
    for (size_t i = 0; i < text.size(); ++i) {
        if (text[i] == L'\r') {
            out.push_back(L'\r');
            if (i + 1 >= text.size() || text[i + 1] != L'\n') out.push_back(L'\n');
        } else if (text[i] == L'\n') {
            out.push_back(L'\r');
            out.push_back(L'\n');
        } else {
            out.push_back(text[i]);
        }
    }
    return out;
}

inline bool copyWideToClipboard(HWND owner, const std::wstring& text) {
    if (!OpenClipboard(owner)) return false;
    EmptyClipboard();
    const size_t bytes = (text.size() + 1) * sizeof(wchar_t);
    HGLOBAL mem = GlobalAlloc(GMEM_MOVEABLE, bytes);
    if (!mem) {
        CloseClipboard();
        return false;
    }
    if (void* dst = GlobalLock(mem)) {
        std::memcpy(dst, text.c_str(), bytes);
        GlobalUnlock(mem);
        if (!SetClipboardData(CF_UNICODETEXT, mem)) {
            GlobalFree(mem);
            CloseClipboard();
            return false;
        }
    } else {
        GlobalFree(mem);
        CloseClipboard();
        return false;
    }
    CloseClipboard();
    return true;
}

} // namespace detail

class MarkdownView {
public:
    static constexpr wchar_t kClassName[] = L"FlowScope.MarkdownView";

    MarkdownView() = default;
    MarkdownView(const MarkdownView&) = delete;
    MarkdownView& operator=(const MarkdownView&) = delete;

    ~MarkdownView() {
        releaseBuffers();
        destroyFonts();
    }

    HWND hwnd() const noexcept { return hwnd_; }

    bool create(HWND parent, HINSTANCE inst, int controlId, UINT initialDpi = 96,
                const fs_ui::ThemePalette* initialTheme = &fs_ui::lightTheme()) {
        if (!parent || !inst) return false;
        dpi_ = initialDpi >= 72 ? initialDpi : 96;
        theme_ = initialTheme ? initialTheme : &fs_ui::lightTheme();
        if (!ensureClassRegistered(inst)) return false;
        rebuildFonts();
        hwnd_ = CreateWindowExW(
            0, kClassName, L"",
            WS_CHILD | WS_TABSTOP | WS_CLIPCHILDREN,
            0, 0, 10, 10,
            parent, reinterpret_cast<HMENU>(INT_PTR(controlId)), inst, this);
        return hwnd_ != nullptr;
    }

    void setTheme(const fs_ui::ThemePalette* t) {
        theme_ = t ? t : &fs_ui::lightTheme();
        if (hwnd_) InvalidateRect(hwnd_, nullptr, FALSE);
    }

    void setDpi(UINT newDpi) {
        if (newDpi < 72 || newDpi == dpi_) return;
        dpi_ = newDpi;
        rebuildFonts();
        releaseBuffers();
        layoutDirty_ = true;
        if (hwnd_) {
            updateRoundedRegion();
            ensureLayout();
            clampScroll();
            InvalidateRect(hwnd_, nullptr, FALSE);
        }
    }

    void setMarkdown(const std::wstring& md) {
        if (md == rawMarkdown_ && !layoutDirty_) return;
        rawMarkdown_ = md;
        blocks_ = parseMarkdown(rawMarkdown_);
        scrollY_ = 0;
        hoveredLinkId_ = kNoLink;
        pressedLinkId_ = kNoLink;
        layoutDirty_ = true;
        if (hwnd_) {
            ensureLayout();
            clampScroll();
            InvalidateRect(hwnd_, nullptr, FALSE);
        }
    }

    const std::wstring& markdown() const noexcept { return rawMarkdown_; }

    void releaseBuffers() {
        if (backDc_) {
            if (backOldBmp_) SelectObject(backDc_, backOldBmp_);
            DeleteDC(backDc_);
            backDc_ = nullptr;
            backOldBmp_ = nullptr;
        }
        if (backBmp_) {
            DeleteObject(backBmp_);
            backBmp_ = nullptr;
        }
        backPixels_ = nullptr;
        backW_ = 0;
        backH_ = 0;
    }

private:
    static constexpr size_t kNoLink = size_t(-1);

    struct LayoutRun {
        SpanKind kind{SpanKind::Text};
        std::wstring text;
        std::wstring url;
        size_t linkId{kNoLink};
        int x{0};
        int y{0};
        int w{0};
        int h{0};
        int textX{0};
        int textY{0};
        int textW{0};
        int textH{0};
        HFONT font{};
    };

    struct LayoutLine {
        int y{0};
        int h{0};
        std::vector<LayoutRun> runs;
    };

    struct LayoutBlock {
        BlockKind kind{BlockKind::Paragraph};
        int level{0};
        std::wstring label;
        int top{0};
        int bottom{0};
        int contentLeft{0};
        int contentRight{0};
        int markerX{0};
        int markerY{0};
        int dividerY{-1};
        RECT cardRect{};
        std::vector<LayoutLine> lines;
        std::vector<std::wstring> wrappedCodeLines;
        int codeLineH{0};
        int codeTextTop{0};
        int codeTextLeft{0};
    };

    struct LinkHit {
        RECT rect{};
        std::wstring url;
        size_t linkId{kNoLink};
    };

    HWND hwnd_{};
    UINT dpi_{96};
    const fs_ui::ThemePalette* theme_{&fs_ui::lightTheme()};

    HFONT fontH1_{}, fontH2_{}, fontH3_{}, fontH4_{};
    HFONT fontBody_{}, fontBold_{}, fontItalic_{}, fontBoldItalic_{}, fontStrike_{};
    HFONT fontCode_{}, fontCodeTag_{};
    int bodyLineH_{18};
    int codeLineH_{16};

    HDC backDc_{};
    HBITMAP backBmp_{};
    uint32_t* backPixels_{};
    HGDIOBJ backOldBmp_{};
    int backW_{0}, backH_{0};

    std::wstring rawMarkdown_;
    std::vector<Block> blocks_;
    std::vector<LayoutBlock> layoutBlocks_;
    std::vector<LinkHit> linkHits_;
    bool layoutDirty_{true};
    int layoutWidth_{0};
    int contentHeight_{0};
    int viewWidth_{0};
    int viewHeight_{0};
    int scrollY_{0};
    int wheelAccum_{0};

    size_t hoveredLinkId_{kNoLink};
    size_t pressedLinkId_{kNoLink};
    bool hoverScrollbar_{false};
    bool draggingThumb_{false};
    int dragStartMouseY_{0};
    int dragStartScrollY_{0};
    bool trackingMouse_{false};

    int px(int u) const noexcept { return MulDiv(u, int(dpi_), 96); }
    float scale() const noexcept { return float(dpi_) / 96.f; }
    int maxScrollY() const noexcept { return (std::max)(0, contentHeight_ - viewHeight_); }

    static HFONT createFontPx(int heightPx, int weight, fs_font::Role role,
                              bool italic = false, bool strike = false) {
        return fs_font::FontManager::instance().createFontPx(heightPx, weight, role, italic, strike);
    }

    static void destroyFont(HFONT& f) noexcept {
        if (f) { DeleteObject(f); f = nullptr; }
    }

    void destroyFonts() noexcept {
        destroyFont(fontH1_); destroyFont(fontH2_); destroyFont(fontH3_); destroyFont(fontH4_);
        destroyFont(fontBody_); destroyFont(fontBold_); destroyFont(fontItalic_);
        destroyFont(fontBoldItalic_); destroyFont(fontStrike_);
        destroyFont(fontCode_); destroyFont(fontCodeTag_);
    }

    void rebuildFonts() {
        destroyFonts();
        // macOS-inspired typography scale & weight hierarchy
        fontH1_ = createFontPx(px(16), FW_SEMIBOLD, fs_font::Role::Ui);
        fontH2_ = createFontPx(px(14), FW_SEMIBOLD, fs_font::Role::Ui);
        fontH3_ = createFontPx(px(13), FW_MEDIUM, fs_font::Role::Ui);
        fontH4_ = createFontPx(px(12), FW_MEDIUM, fs_font::Role::Ui);
        fontBody_ = createFontPx(px(12), FW_NORMAL, fs_font::Role::Ui);
        fontBold_ = createFontPx(px(12), FW_SEMIBOLD, fs_font::Role::Ui);
        fontItalic_ = createFontPx(px(12), FW_NORMAL, fs_font::Role::Ui, true, false);
        fontBoldItalic_ = createFontPx(px(12), FW_SEMIBOLD, fs_font::Role::Ui, true, false);
        fontStrike_ = createFontPx(px(12), FW_NORMAL, fs_font::Role::Ui, false, true);
        fontCode_ = createFontPx(px(11), FW_NORMAL, fs_font::Role::Mono);
        fontCodeTag_ = createFontPx(px(10), FW_MEDIUM, fs_font::Role::Ui);
        bodyLineH_ = (std::max)(px(18), px(12) + px(6));
        codeLineH_ = (std::max)(px(16), px(11) + px(5));
    }

    HFONT fontForSpan(SpanKind kind, bool isHeading, int headingLevel) const noexcept {
        if (kind == SpanKind::InlineCode) return fontCode_;
        if (isHeading) {
            if (headingLevel <= 1) return fontH1_;
            if (headingLevel == 2) return fontH2_;
            if (headingLevel == 3) return fontH3_;
            return fontH4_;
        }
        switch (kind) {
        case SpanKind::Bold: return fontBold_;
        case SpanKind::Italic: return fontItalic_;
        case SpanKind::BoldItalic: return fontBoldItalic_;
        case SpanKind::Strike: return fontStrike_;
        case SpanKind::Link: return fontBody_;
        case SpanKind::Text:
        default: return fontBody_;
        }
    }

    static SIZE measureText(HDC dc, HFONT font, std::wstring_view text) noexcept {
        SIZE sz{0, 0};
        if (!dc || !font) return sz;
        HGDIOBJ old = SelectObject(dc, font);
        if (text.empty()) {
            GetTextExtentPoint32W(dc, L" ", 1, &sz);
            sz.cx = 0;
        } else {
            GetTextExtentPoint32W(dc, text.data(), int(text.size()), &sz);
        }
        SelectObject(dc, old);
        return sz;
    }

    static std::vector<std::wstring_view> tokenizeForWrap(std::wstring_view text) {
        std::vector<std::wstring_view> tokens;
        size_t i = 0;
        const size_t n = text.size();
        while (i < n) {
            if (text[i] == L'\n') {
                tokens.push_back(text.substr(i, 1));
                ++i;
                continue;
            }
            if (text[i] == L' ' || text[i] == L'\t') {
                size_t j = i + 1;
                while (j < n && (text[j] == L' ' || text[j] == L'\t')) ++j;
                tokens.push_back(text.substr(i, j - i));
                i = j;
                continue;
            }
            if (detail::isCjkChar(text[i])) {
                size_t j = i + 1;
                while (j < n && detail::isClosingPunct(text[j])) ++j;
                tokens.push_back(text.substr(i, j - i));
                i = j;
                continue;
            }
            size_t j = i + 1;
            while (j < n && text[j] != L'\n' && text[j] != L' ' && text[j] != L'\t' &&
                   !detail::isCjkChar(text[j])) {
                ++j;
            }
            tokens.push_back(text.substr(i, j - i));
            i = j;
        }
        return tokens;
    }

    void layoutInlineSpans(HDC dc, const std::vector<InlineSpan>& spans, int leftX, int maxW,
                           int& curY, bool isHeading, int headingLevel,
                           std::vector<LayoutLine>& outLines, size_t& nextLinkId) {
        const int safeMaxW = (std::max)(px(40), maxW);
        const int pillPadX = px(4);
        const int pillGap = px(1);
        const int baseLineH = isHeading
            ? (headingLevel <= 1 ? px(24) : (headingLevel == 2 ? px(21) : (headingLevel == 3 ? px(19) : px(18))))
            : bodyLineH_;

        LayoutLine curLine{};
        curLine.y = curY;
        curLine.h = baseLineH;
        int curX = leftX;

        auto commitLine = [&]() {
            int maxTextH = baseLineH;
            for (const auto& r : curLine.runs) {
                if (r.textH + px(4) > maxTextH) maxTextH = r.textH + px(4);
            }
            curLine.h = maxTextH;
            for (auto& r : curLine.runs) {
                r.y = curY;
                r.h = curLine.h;
                r.textY = curY + (curLine.h - r.textH) / 2;
                if (r.kind == SpanKind::Link && r.linkId != kNoLink) {
                    LinkHit hit;
                    hit.rect = {r.x, r.y, r.x + r.w, r.y + r.h};
                    hit.url = r.url;
                    hit.linkId = r.linkId;
                    linkHits_.push_back(std::move(hit));
                }
            }
            outLines.push_back(std::move(curLine));
            curY += maxTextH;
            curLine = LayoutLine{};
            curLine.y = curY;
            curLine.h = baseLineH;
            curX = leftX;
        };

        auto appendTextRun = [&](SpanKind kind, std::wstring_view piece, const std::wstring& url,
                                 size_t linkId, HFONT font, SIZE sz, bool isCodePill) {
            const int extra = isCodePill ? (pillPadX * 2) : 0;
            const int runW = int(sz.cx) + extra;
            if (!isCodePill && !curLine.runs.empty()) {
                auto& prev = curLine.runs.back();
                if (prev.kind == kind && prev.font == font && prev.linkId == linkId &&
                    prev.kind != SpanKind::InlineCode && prev.x + prev.w == curX) {
                    prev.text.append(piece);
                    const SIZE combined = measureText(dc, font, prev.text);
                    const int delta = int(combined.cx) - prev.textW;
                    prev.textW = int(combined.cx);
                    prev.w = prev.textW;
                    if (int(combined.cy) > prev.textH) prev.textH = int(combined.cy);
                    curX += delta;
                    return;
                }
            }
            LayoutRun run;
            run.kind = kind;
            run.text.assign(piece);
            run.url = url;
            run.linkId = linkId;
            run.x = curX;
            run.w = runW;
            run.textX = curX + (isCodePill ? pillPadX : 0);
            run.textW = int(sz.cx);
            run.textH = int(sz.cy);
            run.font = font;
            curLine.runs.push_back(std::move(run));
            curX += runW + (isCodePill ? pillGap : 0);
        };

        auto stepCodePoint = [](std::wstring_view s, size_t pos, size_t curLen) noexcept -> size_t {
            if (pos + curLen >= s.size()) return curLen;
            const wchar_t ch = s[pos + curLen];
            if (ch >= 0xD800 && ch <= 0xDBFF && pos + curLen + 1 < s.size()) {
                const wchar_t lo = s[pos + curLen + 1];
                if (lo >= 0xDC00 && lo <= 0xDFFF) return curLen + 2;
            }
            return curLen + 1;
        };

        auto emitPieceBroken = [&](SpanKind kind, std::wstring_view piece, const std::wstring& url,
                                   size_t linkId, HFONT font, bool isCodePill) {
            const int extra = isCodePill ? (pillPadX * 2) : 0;
            size_t pos = 0;
            while (pos < piece.size()) {
                const int avail = leftX + safeMaxW - curX;
                size_t len = stepCodePoint(piece, pos, 0);
                SIZE bestSz = measureText(dc, font, piece.substr(pos, len));
                while (pos + len < piece.size()) {
                    const size_t nextLen = stepCodePoint(piece, pos, len);
                    const SIZE nextSz = measureText(dc, font, piece.substr(pos, nextLen));
                    if (int(nextSz.cx) + extra > avail) break;
                    bestSz = nextSz;
                    len = nextLen;
                }
                appendTextRun(kind, piece.substr(pos, len), url, linkId, font, bestSz, isCodePill);
                pos += len;
                if (pos < piece.size()) commitLine();
            }
        };

        for (const auto& sp : spans) {
            const HFONT font = fontForSpan(sp.kind, isHeading, headingLevel);
            const size_t linkId = (sp.kind == SpanKind::Link) ? nextLinkId++ : kNoLink;

            if (sp.kind == SpanKind::InlineCode) {
                const SIZE sz = measureText(dc, font, sp.text);
                const int pillW = int(sz.cx) + pillPadX * 2;
                if (curX > leftX && curX + pillW > leftX + safeMaxW) commitLine();
                if (pillW <= safeMaxW) {
                    appendTextRun(sp.kind, sp.text, sp.url, linkId, font, sz, true);
                } else {
                    emitPieceBroken(sp.kind, sp.text, sp.url, linkId, font, true);
                }
                continue;
            }

            const auto tokens = tokenizeForWrap(sp.text);
            for (const auto tok : tokens) {
                if (tok == L"\n") {
                    commitLine();
                    continue;
                }
                const bool isWs = (tok[0] == L' ' || tok[0] == L'\t');
                if (isWs && curX == leftX) continue; // trim leading space on wrapped line
                const SIZE sz = measureText(dc, font, tok);
                if (curX > leftX && curX + int(sz.cx) > leftX + safeMaxW) {
                    commitLine();
                    if (isWs) continue;
                }
                if (int(sz.cx) <= safeMaxW) {
                    appendTextRun(sp.kind, tok, sp.url, linkId, font, sz, false);
                } else {
                    emitPieceBroken(sp.kind, tok, sp.url, linkId, font, false);
                }
            }
        }
        if (!curLine.runs.empty() || outLines.empty()) {
            commitLine();
        }
    }

    void wrapCodeLines(HDC dc, const std::vector<std::wstring>& rawLines, int maxW,
                       std::vector<std::wstring>& outLines) const {
        const int safeW = (std::max)(px(40), maxW);
        for (const auto& line : rawLines) {
            if (line.empty()) {
                outLines.emplace_back();
                continue;
            }
            // Expand tabs to 4 spaces for consistent monospace alignment
            std::wstring expanded;
            expanded.reserve(line.size());
            for (wchar_t c : line) {
                if (c == L'\t') expanded.append(4, L' ');
                else expanded.push_back(c);
            }
            auto stepCp = [](std::wstring_view s, size_t pos, size_t curLen) noexcept -> size_t {
                if (pos + curLen >= s.size()) return curLen;
                const wchar_t ch = s[pos + curLen];
                if (ch >= 0xD800 && ch <= 0xDBFF && pos + curLen + 1 < s.size()) {
                    const wchar_t lo = s[pos + curLen + 1];
                    if (lo >= 0xDC00 && lo <= 0xDFFF) return curLen + 2;
                }
                return curLen + 1;
            };
            size_t pos = 0;
            while (pos < expanded.size()) {
                size_t len = stepCp(expanded, pos, 0);
                while (pos + len < expanded.size()) {
                    const size_t nextLen = stepCp(expanded, pos, len);
                    const SIZE sz = measureText(dc, fontCode_, std::wstring_view(expanded).substr(pos, nextLen));
                    if (int(sz.cx) > safeW) break;
                    len = nextLen;
                }
                outLines.emplace_back(expanded.substr(pos, len));
                pos += len;
            }
        }
        if (outLines.empty()) outLines.emplace_back();
    }

    void ensureLayout() {
        if (!hwnd_) return;
        RECT rc{};
        GetClientRect(hwnd_, &rc);
        viewWidth_ = (std::max)(0, int(rc.right - rc.left));
        viewHeight_ = (std::max)(0, int(rc.bottom - rc.top));
        if (viewWidth_ <= 0) return;
        if (!layoutDirty_ && layoutWidth_ == viewWidth_) return;

        layoutBlocks_.clear();
        linkHits_.clear();
        layoutWidth_ = viewWidth_;
        layoutDirty_ = false;

        HDC screenDc = GetDC(hwnd_);
        if (!screenDc) return;

        const int padLeft = px(12);
        const int padRight = px(14); // reserves clean breathing room for Fluent scrollbar
        const int padTop = px(10);
        const int padBottom = px(10);
        const int innerLeft = padLeft;
        const int innerRight = (std::max)(innerLeft + px(40), viewWidth_ - padRight);
        const int innerW = innerRight - innerLeft;

        int curY = padTop;
        size_t nextLinkId = 0;

        auto isList = [](BlockKind k) noexcept {
            return k == BlockKind::BulletItem || k == BlockKind::OrderedItem;
        };

        for (size_t bi = 0; bi < blocks_.size(); ++bi) {
            const auto& blk = blocks_[bi];
            const bool isFirst = (bi == 0);
            const bool nextIsList = (bi + 1 < blocks_.size()) && isList(blocks_[bi + 1].kind);

            LayoutBlock lb{};
            lb.kind = blk.kind;
            lb.level = blk.level;
            lb.label = blk.label;
            lb.contentLeft = innerLeft;
            lb.contentRight = innerRight;

            switch (blk.kind) {
            case BlockKind::Heading: {
                if (!isFirst) curY += (blk.level <= 2 ? px(6) : px(4));
                lb.top = curY;
                layoutInlineSpans(screenDc, blk.spans, innerLeft, innerW, curY, true, blk.level, lb.lines, nextLinkId);
                if (blk.level <= 2) {
                    curY += px(4);
                    lb.dividerY = curY;
                    curY += px(1);
                }
                lb.bottom = curY;
                curY += (blk.level <= 2 ? px(7) : px(4));
                break;
            }
            case BlockKind::Paragraph: {
                lb.top = curY;
                layoutInlineSpans(screenDc, blk.spans, innerLeft, innerW, curY, false, 0, lb.lines, nextLinkId);
                lb.bottom = curY;
                curY += px(7);
                break;
            }
            case BlockKind::BulletItem: {
                const int indent = blk.level * px(14);
                const int textLeft = innerLeft + indent + px(13);
                lb.top = curY;
                lb.contentLeft = textLeft;
                lb.markerX = innerLeft + indent + px(5);
                layoutInlineSpans(screenDc, blk.spans, textLeft, innerRight - textLeft, curY, false, 0, lb.lines, nextLinkId);
                lb.markerY = lb.lines.empty() ? (lb.top + bodyLineH_ / 2) : (lb.lines.front().y + lb.lines.front().h / 2);
                lb.bottom = curY;
                curY += nextIsList ? px(3) : px(7);
                break;
            }
            case BlockKind::OrderedItem: {
                const int indent = blk.level * px(14);
                const SIZE lblSz = measureText(screenDc, fontBold_, blk.label);
                const int lblColW = (std::max)(px(18), int(lblSz.cx) + px(4));
                const int textLeft = innerLeft + indent + lblColW + px(2);
                lb.top = curY;
                lb.contentLeft = textLeft;
                lb.markerX = innerLeft + indent;
                layoutInlineSpans(screenDc, blk.spans, textLeft, innerRight - textLeft, curY, false, 0, lb.lines, nextLinkId);
                lb.markerY = lb.lines.empty() ? lb.top : lb.lines.front().y;
                lb.bottom = curY;
                curY += nextIsList ? px(3) : px(7);
                break;
            }
            case BlockKind::Blockquote: {
                const int boxPadY = px(6);
                const int textLeft = innerLeft + px(12);
                const int textRight = innerRight - px(8);
                lb.top = curY;
                lb.contentLeft = textLeft;
                lb.contentRight = textRight;
                curY += boxPadY;
                layoutInlineSpans(screenDc, blk.spans, textLeft, textRight - textLeft, curY, false, 0, lb.lines, nextLinkId);
                curY += boxPadY;
                lb.cardRect = {innerLeft, lb.top, innerRight, curY};
                lb.bottom = curY;
                curY += px(7);
                break;
            }
            case BlockKind::CodeBlock: {
                const int padX = px(10);
                const int padTopCode = blk.label.empty() ? px(7) : px(18);
                const int padBotCode = px(7);
                lb.top = curY;
                lb.codeLineH = codeLineH_;
                lb.codeTextLeft = innerLeft + padX;
                lb.codeTextTop = curY + padTopCode;
                wrapCodeLines(screenDc, blk.codeLines, innerW - padX * 2, lb.wrappedCodeLines);
                const int totalCodeH = int(lb.wrappedCodeLines.size()) * lb.codeLineH;
                curY += padTopCode + totalCodeH + padBotCode;
                lb.cardRect = {innerLeft, lb.top, innerRight, curY};
                lb.bottom = curY;
                curY += px(8);
                break;
            }
            case BlockKind::HorizontalRule: {
                lb.top = curY;
                lb.dividerY = curY + px(5);
                curY += px(11);
                lb.bottom = curY;
                curY += px(4);
                break;
            }
            }
            layoutBlocks_.push_back(std::move(lb));
        }

        ReleaseDC(hwnd_, screenDc);
        contentHeight_ = (std::max)(curY + padBottom, padTop + padBottom);
        clampScroll();
    }

    bool ensureBackbuffer(HDC refDc, int w, int h) {
        if (w <= 0 || h <= 0) return false;
        if (backDc_ && backBmp_ && backPixels_ && backW_ == w && backH_ == h) return true;
        releaseBuffers();
        backDc_ = CreateCompatibleDC(refDc);
        if (!backDc_) return false;
        BITMAPINFO bmi{};
        bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
        bmi.bmiHeader.biWidth = w;
        bmi.bmiHeader.biHeight = -h;
        bmi.bmiHeader.biPlanes = 1;
        bmi.bmiHeader.biBitCount = 32;
        bmi.bmiHeader.biCompression = BI_RGB;
        void* bits = nullptr;
        backBmp_ = CreateDIBSection(refDc, &bmi, DIB_RGB_COLORS, &bits, nullptr, 0);
        if (!backBmp_ || !bits) { releaseBuffers(); return false; }
        backOldBmp_ = SelectObject(backDc_, backBmp_);
        backPixels_ = static_cast<uint32_t*>(bits);
        backW_ = w;
        backH_ = h;
        return true;
    }

    void clampScroll() noexcept {
        scrollY_ = std::clamp(scrollY_, 0, maxScrollY());
    }

    struct ScrollbarGeom {
        bool visible{false};
        RECT trackHit{};
        RECT thumbRect{};
        int trackTop{0};
        int trackHeight{0};
        int thumbHeight{0};
    };

    ScrollbarGeom scrollbarGeometry() const noexcept {
        ScrollbarGeom g{};
        const int maxS = maxScrollY();
        if (maxS <= 0 || viewWidth_ <= 0 || viewHeight_ <= 0) return g;
        g.visible = true;
        const int marginY = px(6);
        const int barW = (hoverScrollbar_ || draggingThumb_) ? px(6) : px(5);
        const int barRight = viewWidth_ - px(3);
        const int barLeft = barRight - barW;
        g.trackTop = marginY;
        g.trackHeight = (std::max)(px(24), viewHeight_ - marginY * 2);
        g.thumbHeight = std::clamp(
            MulDiv(g.trackHeight, viewHeight_, (std::max)(1, contentHeight_)),
            px(22), g.trackHeight);
        const int thumbRange = (std::max)(1, g.trackHeight - g.thumbHeight);
        const int thumbTop = g.trackTop + MulDiv(thumbRange, scrollY_, maxS);
        g.thumbRect = {barLeft, thumbTop, barRight, thumbTop + g.thumbHeight};
        g.trackHit = {viewWidth_ - px(14), marginY, viewWidth_ - px(1), viewHeight_ - marginY};
        return g;
    }

    void updateRoundedRegion() {
        RECT rc{};
        if (!GetClientRect(hwnd_, &rc) || IsRectEmpty(&rc)) return;
        const int diameter = px(16);
        HRGN region = CreateRoundRectRgn(0, 0, rc.right + 1, rc.bottom + 1, diameter, diameter);
        if (region && !SetWindowRgn(hwnd_, region, TRUE)) DeleteObject(region);
    }

    void paint() {
        PAINTSTRUCT ps{};
        HDC hdc = BeginPaint(hwnd_, &ps);
        RECT rc{};
        GetClientRect(hwnd_, &rc);
        const int pw = int(rc.right - rc.left);
        const int ph = int(rc.bottom - rc.top);
        if (pw <= 0 || ph <= 0) {
            EndPaint(hwnd_, &ps);
            return;
        }
        ensureLayout();
        if (!ensureBackbuffer(hdc, pw, ph)) {
            EndPaint(hwnd_, &ps);
            return;
        }

        const auto& T = theme_ ? *theme_ : fs_ui::lightTheme();
        const float sc = scale();
        const float radius = 8.f * sc;

        // The window region leaves the actual parent surface visible outside the inset.
        SetDCBrushColor(backDc_, T.softBg);
        FillRect(backDc_, &rc, static_cast<HBRUSH>(GetStockObject(DC_BRUSH)));

        Gdiplus::Graphics gfx(backDc_);
        gfx.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
        gfx.SetPixelOffsetMode(Gdiplus::PixelOffsetModeHighQuality);

        // Inset container fill
        detail::drawRoundRect(gfx, 0.f, 0.f, float(pw), float(ph), radius, T.softBg, 255, T.borderCol, 0.f, 0);

        const int clipInset = (std::max)(1, px(2));
        const int clipW = (std::max)(0, pw - clipInset * 2);
        const int clipH = (std::max)(0, ph - clipInset * 2);

        const int savedDc = SaveDC(backDc_);
        IntersectClipRect(backDc_, clipInset, clipInset, pw - clipInset, ph - clipInset);
        gfx.SetClip(Gdiplus::Rect(clipInset, clipInset, clipW, clipH));
        SetBkMode(backDc_, TRANSPARENT);

        if (layoutBlocks_.empty()) {
            const wchar_t* hint = L"暂无更新日志。";
            HGDIOBJ oldF = SelectObject(backDc_, fontBody_);
            SetTextColor(backDc_, T.inkMuted);
            RECT hr{px(12), px(10), pw - px(12), ph - px(10)};
            DrawTextW(backDc_, hint, -1, &hr, DT_LEFT | DT_TOP | DT_NOPREFIX);
            SelectObject(backDc_, oldF);
        } else {
            for (const auto& blk : layoutBlocks_) {
                if (blk.bottom - scrollY_ < -px(4)) continue;
                if (blk.top - scrollY_ > ph + px(4)) break;

                // Block-level decorations
                if (blk.kind == BlockKind::Blockquote) {
                    const float bx = float(blk.cardRect.left);
                    const float by = float(blk.cardRect.top - scrollY_);
                    const float bw = float(blk.cardRect.right - blk.cardRect.left);
                    const float bh = float(blk.cardRect.bottom - blk.cardRect.top);
                    detail::drawRoundRect(gfx, bx, by, bw, bh, 5.f * sc,
                                          T.accentTint, T.isDark ? 150 : 185, T.accentTintBorder, 0.f, 0);
                    const float barW = (std::max)(2.5f, 3.f * sc);
                    detail::drawRoundRect(gfx, bx, by + 1.f * sc, barW, (std::max)(4.f, bh - 2.f * sc),
                                          1.5f * sc, T.accentBlue, 255, T.accentBlue, 0.f, 0);
                } else if (blk.kind == BlockKind::CodeBlock) {
                    const float bx = float(blk.cardRect.left);
                    const float by = float(blk.cardRect.top - scrollY_);
                    const float bw = float(blk.cardRect.right - blk.cardRect.left);
                    const float bh = float(blk.cardRect.bottom - blk.cardRect.top);
                    const COLORREF codeBg = T.isDark ? T.trackBg : T.cardBg;
                    detail::drawRoundRect(gfx, bx, by, bw, bh, 6.f * sc, codeBg, 255, T.borderCol, 1.f * sc, 255);
                    if (!blk.label.empty()) {
                        HGDIOBJ oldF = SelectObject(backDc_, fontCodeTag_);
                        SetTextColor(backDc_, T.inkMuted);
                        RECT tagR{blk.cardRect.left + px(8), blk.cardRect.top - scrollY_ + px(3),
                                  blk.cardRect.right - px(8), blk.cardRect.top - scrollY_ + px(17)};
                        DrawTextW(backDc_, blk.label.c_str(), int(blk.label.size()), &tagR,
                                  DT_RIGHT | DT_SINGLELINE | DT_VCENTER | DT_NOPREFIX);
                        SelectObject(backDc_, oldF);
                    }
                    HGDIOBJ oldF = SelectObject(backDc_, fontCode_);
                    SetTextColor(backDc_, T.inkPrimary);
                    int cy = blk.codeTextTop - scrollY_;
                    for (const auto& cl : blk.wrappedCodeLines) {
                        if (cy + blk.codeLineH >= 0 && cy <= ph && !cl.empty()) {
                            ExtTextOutW(backDc_, blk.codeTextLeft, cy, 0, nullptr, cl.c_str(), UINT(cl.size()), nullptr);
                        }
                        cy += blk.codeLineH;
                    }
                    SelectObject(backDc_, oldF);
                    continue;
                } else if (blk.kind == BlockKind::HorizontalRule) {
                    const float ly = float(blk.dividerY - scrollY_) + 0.5f;
                    Gdiplus::Pen pen(detail::gdipColor(T.borderCol, 220), (std::max)(1.f, 1.f * sc));
                    gfx.DrawLine(&pen, float(blk.contentLeft), ly, float(blk.contentRight), ly);
                    continue;
                } else if (blk.kind == BlockKind::Heading && blk.dividerY >= 0) {
                    const float ly = float(blk.dividerY - scrollY_) + 0.5f;
                    Gdiplus::Pen pen(detail::gdipColor(T.dividerCol, 255), (std::max)(1.f, 1.f * sc));
                    gfx.DrawLine(&pen, float(blk.contentLeft), ly, float(blk.contentRight), ly);
                } else if (blk.kind == BlockKind::BulletItem) {
                    const float cx = float(blk.markerX);
                    const float cy = float(blk.markerY - scrollY_);
                    if (blk.level == 0) {
                        const float r = 2.4f * sc;
                        Gdiplus::SolidBrush br(detail::gdipColor(T.accentBlue));
                        gfx.FillEllipse(&br, cx - r, cy - r, r * 2.f, r * 2.f);
                    } else if (blk.level == 1) {
                        const float r = 2.2f * sc;
                        Gdiplus::Pen pen(detail::gdipColor(T.inkMuted), (std::max)(1.1f, 1.2f * sc));
                        gfx.DrawEllipse(&pen, cx - r, cy - r, r * 2.f, r * 2.f);
                    } else {
                        const float r = 1.8f * sc;
                        Gdiplus::SolidBrush br(detail::gdipColor(T.inkFaint));
                        gfx.FillRectangle(&br, cx - r, cy - r, r * 2.f, r * 2.f);
                    }
                } else if (blk.kind == BlockKind::OrderedItem && !blk.lines.empty()) {
                    HGDIOBJ oldF = SelectObject(backDc_, fontBold_);
                    SetTextColor(backDc_, blk.level == 0 ? T.accentBlue : T.inkMuted);
                    const int ly = blk.lines.front().y - scrollY_;
                    const int lh = blk.lines.front().h;
                    RECT lr{blk.markerX, ly, blk.contentLeft - px(2), ly + lh};
                    DrawTextW(backDc_, blk.label.c_str(), int(blk.label.size()), &lr,
                              DT_LEFT | DT_SINGLELINE | DT_VCENTER | DT_NOPREFIX);
                    SelectObject(backDc_, oldF);
                }

                // Draw inline runs
                for (const auto& line : blk.lines) {
                    if (line.y + line.h - scrollY_ < 0) continue;
                    if (line.y - scrollY_ > ph) break;
                    for (const auto& run : line.runs) {
                        const int ry = run.textY - scrollY_;
                        if (run.kind == SpanKind::InlineCode) {
                            const float py = float(ry - px(1));
                            const float phPill = float(run.textH + px(2));
                            const COLORREF pillBg = T.isDark ? T.trackBg : T.cardBg;
                            detail::drawRoundRect(gfx, float(run.x), py, float(run.w), phPill,
                                                  4.f * sc, pillBg, 255, T.borderCol, 1.f * sc, 235);
                        }
                        COLORREF col = T.inkPrimary;
                        if (run.kind == SpanKind::Link) {
                            col = (run.linkId == hoveredLinkId_) ? T.accentHover : T.accentBlue;
                        } else if (run.kind == SpanKind::Strike) {
                            col = T.inkMuted;
                        } else if (blk.kind == BlockKind::Blockquote) {
                            col = T.inkSecondary;
                        } else if (blk.kind == BlockKind::Heading && blk.level == 3) {
                            col = T.accentBlue;
                        }
                        HGDIOBJ oldF = SelectObject(backDc_, run.font);
                        SetTextColor(backDc_, col);
                        ExtTextOutW(backDc_, run.textX, ry, 0, nullptr, run.text.c_str(), UINT(run.text.size()), nullptr);
                        SelectObject(backDc_, oldF);

                        if (run.kind == SpanKind::Link && run.linkId == hoveredLinkId_) {
                            const float uy = float(ry + run.textH - 1);
                            Gdiplus::Pen uPen(detail::gdipColor(col), (std::max)(1.f, 1.f * sc));
                            gfx.DrawLine(&uPen, float(run.textX), uy, float(run.textX + run.textW), uy);
                        }
                    }
                }
            }
        }

        // Restore clip before painting outer border & Fluent scrollbar overlay
        gfx.ResetClip();
        RestoreDC(backDc_, savedDc);

        detail::drawRoundRect(gfx, 0.f, 0.f, float(pw), float(ph), radius, 0, 0, T.borderCol, 1.f * sc, 255);

        const auto sb = scrollbarGeometry();
        if (sb.visible) {
            const COLORREF thumbCol = draggingThumb_ ? T.accentBlue : (hoverScrollbar_ ? T.inkMuted : T.strongBorder);
            const BYTE thumbAlpha = draggingThumb_ ? 235 : (hoverScrollbar_ ? 215 : 170);
            const float tw = float(sb.thumbRect.right - sb.thumbRect.left);
            const float th = float(sb.thumbRect.bottom - sb.thumbRect.top);
            detail::drawRoundRect(gfx, float(sb.thumbRect.left), float(sb.thumbRect.top), tw, th,
                                  tw * 0.5f, thumbCol, thumbAlpha, thumbCol, 0.f, 0);
        }

        if (backPixels_) {
            GdiFlush();
            const size_t total = size_t(pw) * size_t(ph);
            for (size_t i = 0; i < total; ++i) backPixels_[i] |= 0xFF000000u;
        }
        BitBlt(hdc, 0, 0, pw, ph, backDc_, 0, 0, SRCCOPY);
        EndPaint(hwnd_, &ps);
    }

    size_t hitTestLink(int clientX, int clientY, std::wstring* urlOut = nullptr) const {
        const POINT pt{clientX, clientY + scrollY_};
        for (const auto& h : linkHits_) {
            if (PtInRect(&h.rect, pt)) {
                if (urlOut) *urlOut = h.url;
                return h.linkId;
            }
        }
        return kNoLink;
    }

    void scrollTo(int newScrollY) {
        const int clamped = std::clamp(newScrollY, 0, maxScrollY());
        if (clamped == scrollY_) return;
        scrollY_ = clamped;
        if (hwnd_) InvalidateRect(hwnd_, nullptr, FALSE);
    }

    void onMouseMove(int x, int y) {
        if (!trackingMouse_ && hwnd_) {
            TRACKMOUSEEVENT tme{};
            tme.cbSize = sizeof(tme);
            tme.dwFlags = TME_LEAVE;
            tme.hwndTrack = hwnd_;
            TrackMouseEvent(&tme);
            trackingMouse_ = true;
        }
        if (draggingThumb_) {
            const auto sb = scrollbarGeometry();
            const int maxS = maxScrollY();
            const int thumbRange = (std::max)(1, sb.trackHeight - sb.thumbHeight);
            if (maxS > 0) {
                const int dy = y - dragStartMouseY_;
                scrollTo(dragStartScrollY_ + MulDiv(dy, maxS, thumbRange));
            }
            return;
        }
        const auto sb = scrollbarGeometry();
        const POINT pt{x, y};
        const bool newHoverSb = sb.visible && (PtInRect(&sb.trackHit, pt) != FALSE);
        const size_t newHoverLink = newHoverSb ? kNoLink : hitTestLink(x, y);
        if (newHoverSb != hoverScrollbar_ || newHoverLink != hoveredLinkId_) {
            hoverScrollbar_ = newHoverSb;
            hoveredLinkId_ = newHoverLink;
            if (hwnd_) InvalidateRect(hwnd_, nullptr, FALSE);
        }
    }

    void onMouseLeave() {
        trackingMouse_ = false;
        if (!draggingThumb_ && (hoverScrollbar_ || hoveredLinkId_ != kNoLink)) {
            hoverScrollbar_ = false;
            hoveredLinkId_ = kNoLink;
            if (hwnd_) InvalidateRect(hwnd_, nullptr, FALSE);
        }
    }

    void onLButtonDown(int x, int y) {
        if (hwnd_) SetFocus(hwnd_);
        const auto sb = scrollbarGeometry();
        const POINT pt{x, y};
        if (sb.visible && PtInRect(&sb.trackHit, pt)) {
            const RECT thumbHit{sb.trackHit.left, sb.thumbRect.top, sb.trackHit.right, sb.thumbRect.bottom};
            if (PtInRect(&thumbHit, pt)) {
                draggingThumb_ = true;
                hoverScrollbar_ = true;
                dragStartMouseY_ = y;
                dragStartScrollY_ = scrollY_;
                SetCapture(hwnd_);
                InvalidateRect(hwnd_, nullptr, FALSE);
            } else {
                const int page = (std::max)(bodyLineH_, viewHeight_ - bodyLineH_);
                scrollTo(y < sb.thumbRect.top ? (scrollY_ - page) : (scrollY_ + page));
            }
            return;
        }
        pressedLinkId_ = hitTestLink(x, y);
    }

    void onLButtonUp(int x, int y) {
        if (draggingThumb_) {
            draggingThumb_ = false;
            ReleaseCapture();
            if (hwnd_) InvalidateRect(hwnd_, nullptr, FALSE);
            return;
        }
        if (pressedLinkId_ != kNoLink) {
            std::wstring url;
            const size_t upId = hitTestLink(x, y, &url);
            const size_t downId = pressedLinkId_;
            pressedLinkId_ = kNoLink;
            if (upId == downId && isSafeHttpUrl(url)) {
                ShellExecuteW(hwnd_, L"open", url.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
            }
        }
    }

    void onMouseWheel(int delta) {
        if (maxScrollY() <= 0) return;
        const int stepBase = (std::max)(px(14), bodyLineH_) * 3;
        wheelAccum_ += delta * stepBase;
        const int dy = -(wheelAccum_ / WHEEL_DELTA);
        wheelAccum_ %= WHEEL_DELTA;
        if (dy != 0) scrollTo(scrollY_ + dy);
    }

    void onKeyDown(WPARAM vk) {
        const int lineStep = (std::max)(px(14), bodyLineH_) * 2;
        const int pageStep = (std::max)(lineStep, viewHeight_ - bodyLineH_);
        switch (vk) {
        case VK_UP: scrollTo(scrollY_ - lineStep); break;
        case VK_DOWN: scrollTo(scrollY_ + lineStep); break;
        case VK_PRIOR: scrollTo(scrollY_ - pageStep); break;
        case VK_NEXT: scrollTo(scrollY_ + pageStep); break;
        case VK_HOME: scrollTo(0); break;
        case VK_END: scrollTo(maxScrollY()); break;
        default: break;
        }
    }

    void onContextMenu(int screenX, int screenY) {
        if (!hwnd_) return;
        POINT pt{screenX, screenY};
        if (pt.x == -1 && pt.y == -1) {
            pt = {px(16), px(16)};
            ClientToScreen(hwnd_, &pt);
        }
        POINT clientPt = pt;
        ScreenToClient(hwnd_, &clientPt);
        std::wstring linkUrl;
        const bool onLink = (hitTestLink(clientPt.x, clientPt.y, &linkUrl) != kNoLink) && isSafeHttpUrl(linkUrl);

        HMENU menu = CreatePopupMenu();
        if (!menu) return;
        AppendMenuW(menu, MF_STRING, 1, L"复制纯文本");
        AppendMenuW(menu, MF_STRING, 2, L"复制 Markdown 原文");
        if (onLink) {
            AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
            AppendMenuW(menu, MF_STRING, 3, L"复制链接地址");
        }
        const UINT cmd = TrackPopupMenuEx(menu, TPM_RETURNCMD | TPM_RIGHTBUTTON, pt.x, pt.y, hwnd_, nullptr);
        DestroyMenu(menu);
        if (cmd == 1) {
            detail::copyWideToClipboard(hwnd_, detail::toClipboardCrLf(stripMarkdownToPlainText(rawMarkdown_)));
        } else if (cmd == 2) {
            detail::copyWideToClipboard(hwnd_, detail::toClipboardCrLf(rawMarkdown_));
        } else if (cmd == 3 && onLink) {
            detail::copyWideToClipboard(hwnd_, linkUrl);
        }
    }

    LRESULT handleMessage(HWND h, UINT msg, WPARAM wp, LPARAM lp) {
        switch (msg) {
        case WM_ERASEBKGND:
            return 1;
        case WM_PAINT:
            paint();
            return 0;
        case WM_SIZE:
            updateRoundedRegion();
            layoutDirty_ = true;
            ensureLayout();
            clampScroll();
            InvalidateRect(h, nullptr, FALSE);
            return 0;
        case WM_DPICHANGED:
            setDpi(HIWORD(wp));
            return 0;
        case WM_MOUSEMOVE:
            onMouseMove(GET_X_LPARAM(lp), GET_Y_LPARAM(lp));
            return 0;
        case WM_MOUSELEAVE:
            onMouseLeave();
            return 0;
        case WM_LBUTTONDOWN:
            onLButtonDown(GET_X_LPARAM(lp), GET_Y_LPARAM(lp));
            return 0;
        case WM_LBUTTONUP:
            onLButtonUp(GET_X_LPARAM(lp), GET_Y_LPARAM(lp));
            return 0;
        case WM_CAPTURECHANGED:
            if (draggingThumb_) {
                draggingThumb_ = false;
                InvalidateRect(h, nullptr, FALSE);
            }
            return 0;
        case WM_MOUSEWHEEL:
            onMouseWheel(GET_WHEEL_DELTA_WPARAM(wp));
            return 0;
        case WM_KEYDOWN:
            onKeyDown(wp);
            return 0;
        case WM_GETDLGCODE:
            return DLGC_WANTARROWS;
        case WM_SETCURSOR:
            if (LOWORD(lp) == HTCLIENT) {
                SetCursor(LoadCursorW(nullptr, hoveredLinkId_ != kNoLink ? IDC_HAND : IDC_ARROW));
                return TRUE;
            }
            break;
        case WM_CONTEXTMENU:
            onContextMenu(GET_X_LPARAM(lp), GET_Y_LPARAM(lp));
            return 0;
        case WM_DESTROY:
            releaseBuffers();
            destroyFonts();
            return 0;
        case WM_NCDESTROY:
            SetWindowLongPtrW(h, GWLP_USERDATA, 0);
            hwnd_ = nullptr;
            return DefWindowProcW(h, msg, wp, lp);
        default:
            break;
        }
        return DefWindowProcW(h, msg, wp, lp);
    }

    static bool ensureClassRegistered(HINSTANCE inst) {
        WNDCLASSEXW existing{};
        existing.cbSize = sizeof(existing);
        if (GetClassInfoExW(inst, kClassName, &existing)) return true;

        WNDCLASSEXW wc{};
        wc.cbSize = sizeof(wc);
        wc.style = CS_DBLCLKS;
        wc.lpfnWndProc = &MarkdownView::wndProc;
        wc.hInstance = inst;
        wc.lpszClassName = kClassName;
        return RegisterClassExW(&wc) != 0 || GetLastError() == ERROR_CLASS_ALREADY_EXISTS;
    }

    static LRESULT CALLBACK wndProc(HWND h, UINT msg, WPARAM wp, LPARAM lp) {
        MarkdownView* self = nullptr;
        if (msg == WM_NCCREATE) {
            const auto* cs = reinterpret_cast<const CREATESTRUCTW*>(lp);
            self = static_cast<MarkdownView*>(cs->lpCreateParams);
            SetWindowLongPtrW(h, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
            if (self) self->hwnd_ = h;
        } else {
            self = reinterpret_cast<MarkdownView*>(GetWindowLongPtrW(h, GWLP_USERDATA));
        }
        if (self) return self->handleMessage(h, msg, wp, lp);
        return DefWindowProcW(h, msg, wp, lp);
    }
};

} // namespace fs_md
