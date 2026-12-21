// ============================================================================
// formatter.cpp - Token-aware, comment-preserving formatter for Tamarin
// ============================================================================

#include "tamarin/fmt/formatter.h"

#include <algorithm>
#include <cctype>
#include <string>
#include <string_view>
#include <vector>

namespace tamarin::fmt {

namespace {

bool isIdentStart(char c) noexcept {
    return std::isalpha(static_cast<unsigned char>(c)) || c == '_';
}

bool isIdentChar(char c) noexcept {
    return std::isalnum(static_cast<unsigned char>(c)) || c == '_';
}

std::string normalizeLineEndings(std::string_view src) {
    std::string out;
    out.reserve(src.size());
    for (size_t i = 0; i < src.size(); ++i) {
        if (src[i] == '\r') {
            if (i + 1 < src.size() && src[i + 1] == '\n') {
                ++i;
            }
            out.push_back('\n');
        } else {
            out.push_back(src[i]);
        }
    }
    return out;
}

std::string_view rtrim(std::string_view sv) noexcept {
    while (!sv.empty() && (sv.back() == ' ' || sv.back() == '\t')) {
        sv.remove_suffix(1);
    }
    return sv;
}

std::string_view ltrim(std::string_view sv) noexcept {
    while (!sv.empty() && (sv.front() == ' ' || sv.front() == '\t')) {
        sv.remove_prefix(1);
    }
    return sv;
}

bool isSpaceKeyword(std::string_view word) noexcept {
    return word == "if" || word == "for" || word == "while" ||
           word == "switch" || word == "match" || word == "catch";
}

/// Normalize intra-line spacing for a single code line outside strings,
/// char literals, and comments. Leaves operator spacing conservative so
/// generics (Vec<int>), pointers (int* p), refs (T&), and unary ops stay intact.
std::string normalizeLine(std::string_view raw, bool& inBlockComment,
                          int& braceDelta, int& parenDelta,
                          int& leadingCloseBraces, int& leadingCloseParens) {
    std::string_view line = rtrim(ltrim(raw));
    braceDelta = 0;
    parenDelta = 0;
    leadingCloseBraces = 0;
    leadingCloseParens = 0;

    if (line.empty()) {
        return {};
    }

    // If we entered this line inside a block comment, preserve interior layout.
    if (inBlockComment) {
        std::string out(rtrim(raw));
        size_t closePos = out.find("*/");
        if (closePos != std::string::npos) {
            inBlockComment = false;
            // Scan code after the closing */ on the same line for brace/paren deltas.
            bool inStr = false;
            bool inChr = false;
            for (size_t i = closePos + 2; i < out.size(); ++i) {
                char c = out[i];
                if (inStr) {
                    if (c == '\\' && i + 1 < out.size()) { ++i; continue; }
                    if (c == '"') inStr = false;
                    continue;
                }
                if (inChr) {
                    if (c == '\\' && i + 1 < out.size()) { ++i; continue; }
                    if (c == '\'') inChr = false;
                    continue;
                }
                if (c == '/' && i + 1 < out.size() && out[i + 1] == '/') break;
                if (c == '/' && i + 1 < out.size() && out[i + 1] == '*') {
                    inBlockComment = true;
                    break;
                }
                if (c == '"') { inStr = true; continue; }
                if (c == '\'') { inChr = true; continue; }
                if (c == '{') ++braceDelta;
                else if (c == '}') --braceDelta;
                else if (c == '(' || c == '[') ++parenDelta;
                else if (c == ')' || c == ']') --parenDelta;
            }
        }
        return out;
    }

    // Determine leading closing delimiters for accurate dedenting of this line.
    bool stillLeading = true;
    std::string out;
    out.reserve(line.size() + 8);

    bool inStr = false;
    bool inChr = false;
    bool pendingSpace = false;

    auto popTrailingSpaces = [&]() {
        while (!out.empty() && out.back() == ' ') {
            out.pop_back();
        }
    };

    auto lastNonSpaceChar = [&]() -> char {
        for (size_t k = out.size(); k > 0; --k) {
            if (out[k - 1] != ' ') return out[k - 1];
        }
        return '\0';
    };

    for (size_t i = 0; i < line.size(); ++i) {
        char c = line[i];
        char next = (i + 1 < line.size()) ? line[i + 1] : '\0';

        // Inside string literal: copy verbatim.
        if (inStr) {
            out.push_back(c);
            if (c == '\\' && i + 1 < line.size()) {
                out.push_back(line[++i]);
                continue;
            }
            if (c == '"') inStr = false;
            continue;
        }

        // Inside char literal: copy verbatim.
        if (inChr) {
            out.push_back(c);
            if (c == '\\' && i + 1 < line.size()) {
                out.push_back(line[++i]);
                continue;
            }
            if (c == '\'') inChr = false;
            continue;
        }

        // Line comment: emit with a single separating space if preceded by code.
        if (c == '/' && next == '/') {
            if (!out.empty()) {
                popTrailingSpaces();
                out.push_back(' ');
            }
            out.append(rtrim(line.substr(i)));
            break;
        }

        // Block comment: preserve verbatim.
        if (c == '/' && next == '*') {
            stillLeading = false;
            if (pendingSpace && !out.empty()) {
                out.push_back(' ');
            }
            pendingSpace = false;
            size_t closePos = line.find("*/", i + 2);
            if (closePos == std::string::npos) {
                out.append(rtrim(line.substr(i)));
                inBlockComment = true;
                break;
            }
            out.append(line.substr(i, (closePos + 2) - i));
            i = closePos + 1;
            continue;
        }

        // Whitespace outside literals/comments: collapse to a pending single space.
        if (c == ' ' || c == '\t') {
            if (!out.empty()) {
                pendingSpace = true;
            }
            continue;
        }

        // String / char literal start.
        if (c == '"') {
            stillLeading = false;
            if (pendingSpace && !out.empty()) out.push_back(' ');
            pendingSpace = false;
            out.push_back(c);
            inStr = true;
            continue;
        }
        if (c == '\'') {
            stillLeading = false;
            if (pendingSpace && !out.empty()) out.push_back(' ');
            pendingSpace = false;
            out.push_back(c);
            inChr = true;
            continue;
        }

        // Scope resolution `::`: no space before or after.
        if (c == ':' && next == ':') {
            stillLeading = false;
            popTrailingSpaces();
            pendingSpace = false;
            out.append("::");
            ++i;
            // Swallow any spaces right after ::.
            while (i + 1 < line.size() && (line[i + 1] == ' ' || line[i + 1] == '\t')) {
                ++i;
            }
            continue;
        }

        // Fat arrow `=>`: single space before and after (when not EOL).
        if (c == '=' && next == '>') {
            stillLeading = false;
            popTrailingSpaces();
            if (!out.empty()) out.push_back(' ');
            out.append("=>");
            ++i;
            size_t j = i + 1;
            while (j < line.size() && (line[j] == ' ' || line[j] == '\t')) ++j;
            if (j < line.size()) {
                pendingSpace = true;
            } else {
                pendingSpace = false;
            }
            continue;
        }

        // No space before punctuation `,`, `;`, `)`, `]`.
        if (c == ',' || c == ';' || c == ')' || c == ']') {
            popTrailingSpaces();
            pendingSpace = false;
            if (c == ')' || c == ']') {
                if (stillLeading) ++leadingCloseParens;
                --parenDelta;
            } else {
                stillLeading = false;
            }
            out.push_back(c);

            // Space after `,` or `;` unless end-of-line or followed by closing punct.
            if (c == ',' || c == ';') {
                size_t j = i + 1;
                while (j < line.size() && (line[j] == ' ' || line[j] == '\t')) ++j;
                if (j < line.size()) {
                    char after = line[j];
                    if (after != ',' && after != ';' && after != ')' && after != ']' && after != '}') {
                        pendingSpace = true;
                    }
                }
            }
            continue;
        }

        // Opening brace `{`: single space before unless after `(`, `[`, `{`, `,`, `;`.
        if (c == '{') {
            stillLeading = false;
            popTrailingSpaces();
            char prev = lastNonSpaceChar();
            if (prev != '\0' && prev != '(' && prev != '[' && prev != '{' && prev != ',' && prev != ';') {
                out.push_back(' ');
            }
            pendingSpace = false;
            out.push_back('{');
            ++braceDelta;
            continue;
        }

        // Closing brace `}`.
        if (c == '}') {
            if (stillLeading) ++leadingCloseBraces;
            --braceDelta;
            if (pendingSpace && !out.empty() && lastNonSpaceChar() != '{') {
                out.push_back(' ');
            }
            pendingSpace = false;
            out.push_back('}');
            size_t j = i + 1;
            while (j < line.size() && (line[j] == ' ' || line[j] == '\t')) ++j;
            if (j < line.size() && isIdentStart(line[j])) {
                pendingSpace = true;
            }
            continue;
        }

        // Opening paren/bracket `(` or `[`.
        if (c == '(' || c == '[') {
            stillLeading = false;
            if (c == '(') {
                // Ensure `if(x)` / `for(x)` / `while(x)` / `switch(x)` / `match(x)` become `if (x)`.
                size_t end = out.size();
                size_t start = end;
                while (start > 0 && isIdentChar(out[start - 1])) --start;
                if (start < end && isIdentStart(out[start])) {
                    std::string_view word(out.data() + start, end - start);
                    // Only insert space when word isn't preceded by `.` or `::` (method call like x.match()).
                    bool isMember = (start > 0 && out[start - 1] == '.') ||
                                    (start >= 2 && out[start - 1] == ':' && out[start - 2] == ':');
                    if (!isMember && isSpaceKeyword(word)) {
                        pendingSpace = true;
                    }
                }
            }
            if (pendingSpace && !out.empty()) out.push_back(' ');
            pendingSpace = false;
            out.push_back(c);
            ++parenDelta;
            continue;
        }

        // Regular token character.
        stillLeading = false;
        if (pendingSpace && !out.empty()) {
            out.push_back(' ');
        }
        pendingSpace = false;
        out.push_back(c);
    }

    return std::string(rtrim(out));
}

} // namespace

std::string formatSource(std::string_view source, const FormatOptions& opts) {
    if (source.empty()) {
        return {};
    }

    const int indentWidth = std::clamp(opts.indentWidth, 1, 16);
    const std::string normalized = normalizeLineEndings(source);

    // Split into lines (preserving empty lines).
    std::vector<std::string_view> lines;
    size_t start = 0;
    while (start <= normalized.size()) {
        size_t nl = normalized.find('\n', start);
        if (nl == std::string::npos) {
            lines.push_back(std::string_view(normalized).substr(start));
            break;
        }
        lines.push_back(std::string_view(normalized).substr(start, nl - start));
        start = nl + 1;
    }

    std::string result;
    result.reserve(normalized.size() + 64);

    bool inBlockComment = false;
    int braceDepth = 0;
    int parenDepth = 0;
    bool emittedAny = false;
    bool lastWasBlank = false;

    for (std::string_view rawLine : lines) {
        const bool wasInBlockComment = inBlockComment;
        int braceDelta = 0;
        int parenDelta = 0;
        int leadingCloseBraces = 0;
        int leadingCloseParens = 0;

        std::string fmtLine = normalizeLine(
            rawLine, inBlockComment, braceDelta, parenDelta,
            leadingCloseBraces, leadingCloseParens);

        if (fmtLine.empty()) {
            if (emittedAny && !lastWasBlank) {
                result.push_back('\n');
                lastWasBlank = true;
            }
            continue;
        }

        if (wasInBlockComment) {
            // Preserve interior block comment alignment verbatim.
            result.append(fmtLine);
            result.push_back('\n');
        } else {
            int effBrace = std::max(0, braceDepth - leadingCloseBraces);
            int effParen = std::max(0, parenDepth - leadingCloseParens);
            int totalIndent = (effBrace + effParen) * indentWidth;
            result.append(static_cast<size_t>(totalIndent), ' ');
            result.append(fmtLine);
            result.push_back('\n');
        }

        emittedAny = true;
        lastWasBlank = false;

        braceDepth = std::max(0, braceDepth + braceDelta);
        parenDepth = std::max(0, parenDepth + parenDelta);
    }

    // Remove trailing blank lines.
    while (result.size() >= 2 && result[result.size() - 1] == '\n' &&
           result[result.size() - 2] == '\n') {
        result.pop_back();
    }

    if (!opts.normalizeTrailingNewline && !result.empty() && result.back() == '\n') {
        result.pop_back();
    }

    return result;
}

} // namespace tamarin::fmt
