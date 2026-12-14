// ============================================================================
// vfs.cpp - Tamarin LSP In-Memory Virtual File System (VFS) Implementation
// ============================================================================

#include "lsp/vfs.h"

#include <algorithm>
#include <cctype>
#include <filesystem>
#include <sstream>

namespace tamarin::lsp {

static int hexDigitValue(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static std::string percentDecode(std::string_view str) {
    std::string out;
    out.reserve(str.size());
    for (size_t i = 0; i < str.size(); ++i) {
        if (str[i] == '%' && i + 2 < str.size()) {
            int h1 = hexDigitValue(str[i + 1]);
            int h2 = hexDigitValue(str[i + 2]);
            if (h1 >= 0 && h2 >= 0) {
                out.push_back(static_cast<char>((h1 << 4) | h2));
                i += 2;
                continue;
            }
        }
        out.push_back(str[i]);
    }
    return out;
}

static bool isUnreservedUriChar(unsigned char c) {
    return std::isalnum(c) || c == '-' || c == '.' || c == '_' || c == '~' || c == '/';
}

static std::string percentEncodePath(std::string_view path, bool isWindowsDrivePath) {
    static constexpr char kHex[] = "0123456789ABCDEF";
    std::string out;
    out.reserve(path.size());
    for (size_t i = 0; i < path.size(); ++i) {
        unsigned char c = static_cast<unsigned char>(path[i]);
        // Keep the ':' in Windows drive letter (e.g. /c:/...) unencoded
        if (isWindowsDrivePath && c == ':' && (i == 1 || i == 2)) {
            out.push_back(':');
        } else if (isUnreservedUriChar(c)) {
            out.push_back(static_cast<char>(c));
        } else {
            out.push_back('%');
            out.push_back(kHex[(c >> 4) & 0x0F]);
            out.push_back(kHex[c & 0x0F]);
        }
    }
    return out;
}

std::string normalizeUri(const std::string& uri) {
    // Parse URI structure BEFORE percent-decoding so %2F, %23 (#), %3F (?) are preserved structurally
    std::string_view sv(uri);
    size_t schemeEnd = sv.find(':');
    if (schemeEnd == std::string_view::npos) {
        return uri;
    }

    std::string scheme(sv.substr(0, schemeEnd));
    for (char& c : scheme) {
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }

    std::string_view rest = sv.substr(schemeEnd + 1);
    if (scheme != "file" || !rest.starts_with("//")) {
        // Non-file URI: lowercase scheme and keep remainder structurally intact
        return scheme + ":" + std::string(rest);
    }

    rest.remove_prefix(2); // after "//"
    // Strip unescaped query/fragment structurally
    size_t qPos = rest.find_first_of("?#");
    std::string_view suffix;
    if (qPos != std::string_view::npos) {
        suffix = rest.substr(qPos);
        rest = rest.substr(0, qPos);
    }

    std::string decodedPath = percentDecode(rest);
    for (char& c : decodedPath) {
        if (c == '\\') c = '/';
    }

    // Standardize Windows drive letter (/c:/ or c:/)
    bool hasWinDrive = false;
    if (decodedPath.size() >= 3 && decodedPath[0] == '/' &&
        std::isalpha(static_cast<unsigned char>(decodedPath[1])) && decodedPath[2] == ':') {
        decodedPath[1] = static_cast<char>(std::tolower(static_cast<unsigned char>(decodedPath[1])));
        hasWinDrive = true;
    } else if (decodedPath.size() >= 2 &&
               std::isalpha(static_cast<unsigned char>(decodedPath[0])) && decodedPath[1] == ':') {
        decodedPath[0] = static_cast<char>(std::tolower(static_cast<unsigned char>(decodedPath[0])));
        decodedPath.insert(decodedPath.begin(), '/');
        hasWinDrive = true;
    }

#ifdef _WIN32
    // Windows filesystem paths are case-insensitive
    for (char& c : decodedPath) {
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
#endif

    return "file://" + percentEncodePath(decodedPath, hasWinDrive) + std::string(suffix);
}

std::string uriToPath(const std::string& uri) {
    std::string_view sv(uri);
    size_t schemeEnd = sv.find(':');
    if (schemeEnd == std::string_view::npos) {
        return uri;
    }

    std::string scheme(sv.substr(0, schemeEnd));
    for (char& c : scheme) {
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    std::string_view rest = sv.substr(schemeEnd + 1);
    if (scheme != "file" || !rest.starts_with("//")) {
        return uri;
    }

    rest.remove_prefix(2);
    size_t qPos = rest.find_first_of("?#");
    if (qPos != std::string_view::npos) {
        rest = rest.substr(0, qPos);
    }

    std::string pathPart = percentDecode(rest);
    for (char& c : pathPart) {
        if (c == '\\') c = '/';
    }
    // On Windows, file:///C:/path -> pathPart is /C:/path -> strip leading '/'
    if (pathPart.size() >= 3 && pathPart[0] == '/' &&
        std::isalpha(static_cast<unsigned char>(pathPart[1])) && pathPart[2] == ':') {
        pathPart[1] = static_cast<char>(std::tolower(static_cast<unsigned char>(pathPart[1])));
        return pathPart.substr(1);
    }
    return pathPart;
}

std::string pathToUri(const std::string& path) {
    std::string p = path;
    for (char& c : p) {
        if (c == '\\') c = '/';
    }

    // Windows drive: C:/path -> file:///c:/path
    if (p.size() >= 2 && std::isalpha(static_cast<unsigned char>(p[0])) && p[1] == ':') {
        p[0] = static_cast<char>(std::tolower(static_cast<unsigned char>(p[0])));
        return "file:///" + percentEncodePath(p, true);
    }

    if (!p.empty() && p[0] == '/') {
        return "file://" + percentEncodePath(p, false);
    }
    return "file:///" + percentEncodePath(p, false);
}

// ────────────────────────────────────────────────────────────────────────────
// VfsDocument Implementation
// ────────────────────────────────────────────────────────────────────────────

VfsDocument::VfsDocument(std::string uri, std::string languageId, int version, std::string text)
    : uri_(std::move(uri)),
      languageId_(std::move(languageId)),
      version_(version),
      text_(std::move(text)) {
    rebuildLineOffsets();
}

void VfsDocument::rebuildLineOffsets() {
    lineOffsets_.clear();
    lineOffsets_.push_back(0);
    for (size_t i = 0; i < text_.size(); ++i) {
        if (text_[i] == '\n') {
            lineOffsets_.push_back(i + 1);
        }
    }
}

void VfsDocument::update(int newVersion, std::string newText) {
    version_ = newVersion;
    text_ = std::move(newText);
    rebuildLineOffsets();
}

static size_t utf8CharLen(std::string_view text, size_t offset, size_t limit, uint32_t& outCodepoint) {
    unsigned char c = static_cast<unsigned char>(text[offset]);
    if (c < 0x80) {
        outCodepoint = c;
        return 1;
    }
    auto isCont = [&](size_t idx) -> bool {
        return idx < limit && (static_cast<unsigned char>(text[idx]) & 0xC0) == 0x80;
    };
    if (c >= 0xC2 && c <= 0xDF && isCont(offset + 1)) {
        outCodepoint = ((c & 0x1F) << 6) | (static_cast<unsigned char>(text[offset + 1]) & 0x3F);
        return 2;
    }
    if (c >= 0xE0 && c <= 0xEF && isCont(offset + 1) && isCont(offset + 2)) {
        uint32_t cp = ((c & 0x0F) << 12) |
                      ((static_cast<unsigned char>(text[offset + 1]) & 0x3F) << 6) |
                      (static_cast<unsigned char>(text[offset + 2]) & 0x3F);
        if (cp >= 0x800 && !(cp >= 0xD800 && cp <= 0xDFFF)) {
            outCodepoint = cp;
            return 3;
        }
    }
    if (c >= 0xF0 && c <= 0xF4 && isCont(offset + 1) && isCont(offset + 2) && isCont(offset + 3)) {
        uint32_t cp = ((c & 0x07) << 18) |
                      ((static_cast<unsigned char>(text[offset + 1]) & 0x3F) << 12) |
                      ((static_cast<unsigned char>(text[offset + 2]) & 0x3F) << 6) |
                      (static_cast<unsigned char>(text[offset + 3]) & 0x3F);
        if (cp >= 0x10000 && cp <= 0x10FFFF) {
            outCodepoint = cp;
            return 4;
        }
    }
    // Malformed or truncated UTF-8 byte: treat as single replacement codepoint U+FFFD
    outCodepoint = 0xFFFD;
    return 1;
}

bool VfsDocument::applyChange(int newVersion, const TextDocumentContentChangeEvent& change) {
    version_ = newVersion;
    if (!change.range.has_value()) {
        text_ = change.text;
        rebuildLineOffsets();
        return true;
    }

    auto [startOffset, endOffset] = rangeToByteSpan(*change.range);
    if (startOffset > text_.size() || endOffset > text_.size() || startOffset > endOffset) {
        return false;
    }

    size_t removedLen = endOffset - startOffset;
    size_t insertedLen = change.text.size();
    ptrdiff_t delta = static_cast<ptrdiff_t>(insertedLen) - static_cast<ptrdiff_t>(removedLen);

    // Incrementally patch lineOffsets_ instead of O(N) full rescan
    auto eraseBeginIt = std::upper_bound(lineOffsets_.begin(), lineOffsets_.end(), startOffset);
    auto eraseEndIt = std::upper_bound(lineOffsets_.begin(), lineOffsets_.end(), endOffset);
    size_t eraseBeginIdx = static_cast<size_t>(std::distance(lineOffsets_.begin(), eraseBeginIt));
    size_t eraseEndIdx = static_cast<size_t>(std::distance(lineOffsets_.begin(), eraseEndIt));

    std::vector<size_t> newLineOffsets;
    for (size_t i = 0; i < change.text.size(); ++i) {
        if (change.text[i] == '\n') {
            newLineOffsets.push_back(startOffset + i + 1);
        }
    }

    text_.replace(startOffset, removedLen, change.text);

    for (size_t i = eraseEndIdx; i < lineOffsets_.size(); ++i) {
        lineOffsets_[i] = static_cast<size_t>(static_cast<ptrdiff_t>(lineOffsets_[i]) + delta);
    }
    lineOffsets_.erase(lineOffsets_.begin() + static_cast<ptrdiff_t>(eraseBeginIdx),
                       lineOffsets_.begin() + static_cast<ptrdiff_t>(eraseEndIdx));
    lineOffsets_.insert(lineOffsets_.begin() + static_cast<ptrdiff_t>(eraseBeginIdx),
                        newLineOffsets.begin(), newLineOffsets.end());
    if (lineOffsets_.empty()) {
        lineOffsets_.push_back(0);
    }
    return true;
}

size_t VfsDocument::positionToOffset(const Position& pos) const {
    if (lineOffsets_.empty()) return 0;
    if (pos.line < 0) return 0;
    size_t lineIdx = static_cast<size_t>(pos.line);
    if (lineIdx >= lineOffsets_.size()) return text_.size();

    size_t lineStart = lineOffsets_[lineIdx];
    size_t lineEnd = (lineIdx + 1 < lineOffsets_.size()) ? lineOffsets_[lineIdx + 1] : text_.size();

    // Strip trailing \r\n or \n for line end character clamping
    if (lineEnd > lineStart && text_[lineEnd - 1] == '\n') {
        lineEnd--;
        if (lineEnd > lineStart && text_[lineEnd - 1] == '\r') {
            lineEnd--;
        }
    }

    if (pos.character <= 0) return lineStart;

    size_t currOffset = lineStart;
    uint32_t utf16Units = 0;
    uint32_t targetUtf16 = static_cast<uint32_t>(pos.character);

    while (currOffset < lineEnd && utf16Units < targetUtf16) {
        uint32_t codepoint = 0;
        size_t charLen = utf8CharLen(text_, currOffset, lineEnd, codepoint);
        uint32_t units = (codepoint > 0xFFFF) ? 2 : 1;
        if (utf16Units + units > targetUtf16) {
            break;
        }
        currOffset += charLen;
        utf16Units += units;
    }

    return currOffset;
}

Position VfsDocument::offsetToPosition(size_t byteOffset) const {
    if (byteOffset > text_.size()) byteOffset = text_.size();
    if (lineOffsets_.empty()) return Position{0, 0};

    auto it = std::upper_bound(lineOffsets_.begin(), lineOffsets_.end(), byteOffset);
    size_t lineIdx = (it == lineOffsets_.begin()) ? 0 : static_cast<size_t>(std::distance(lineOffsets_.begin(), it)) - 1;

    size_t lineStart = lineOffsets_[lineIdx];
    size_t lineEnd = (lineIdx + 1 < lineOffsets_.size()) ? lineOffsets_[lineIdx + 1] : text_.size();
    if (lineEnd > lineStart && text_[lineEnd - 1] == '\n') {
        lineEnd--;
        if (lineEnd > lineStart && text_[lineEnd - 1] == '\r') {
            lineEnd--;
        }
    }

    size_t clampedTarget = std::min(byteOffset, lineEnd);
    size_t currOffset = lineStart;
    uint32_t utf16Units = 0;

    while (currOffset < clampedTarget) {
        uint32_t codepoint = 0;
        size_t charLen = utf8CharLen(text_, currOffset, lineEnd, codepoint);
        // Stop before a character if byteOffset points into the middle of it
        if (currOffset + charLen > clampedTarget) {
            break;
        }
        uint32_t units = (codepoint > 0xFFFF) ? 2 : 1;
        currOffset += charLen;
        utf16Units += units;
    }

    return Position{static_cast<int>(lineIdx), static_cast<int>(utf16Units)};
}

std::pair<size_t, size_t> VfsDocument::rangeToByteSpan(const Range& range) const {
    size_t start = positionToOffset(range.start);
    size_t end = positionToOffset(range.end);
    if (start > end) std::swap(start, end);
    return {start, end};
}

Range VfsDocument::byteSpanToRange(size_t startByte, size_t endByte) const {
    if (startByte > endByte) std::swap(startByte, endByte);
    return Range{offsetToPosition(startByte), offsetToPosition(endByte)};
}

// ────────────────────────────────────────────────────────────────────────────
// Vfs Implementation
// ────────────────────────────────────────────────────────────────────────────

void Vfs::openDocument(const TextDocumentItem& item) {
    std::lock_guard<std::mutex> lock(mutex_);
    std::string norm = normalizeUri(item.uri);
    docs_[norm] = VfsDocument(item.uri, item.languageId, item.version, item.text);
}

void Vfs::updateDocument(const std::string& uri, int version, const std::string& newText) {
    std::lock_guard<std::mutex> lock(mutex_);
    std::string norm = normalizeUri(uri);
    auto it = docs_.find(norm);
    if (it != docs_.end()) {
        it->second.update(version, newText);
    } else {
        docs_[norm] = VfsDocument(uri, "tamarin", version, newText);
    }
}

bool Vfs::applyChanges(const DidChangeTextDocumentParams& params) {
    std::lock_guard<std::mutex> lock(mutex_);
    std::string norm = normalizeUri(params.textDocument.uri);
    auto it = docs_.find(norm);
    if (it == docs_.end()) {
        return false;
    }

    for (const auto& change : params.contentChanges) {
        if (!it->second.applyChange(params.textDocument.version, change)) {
            return false;
        }
    }
    return true;
}

void Vfs::closeDocument(const std::string& uri) {
    std::lock_guard<std::mutex> lock(mutex_);
    docs_.erase(normalizeUri(uri));
}

static std::string canonicalNormalizedFileUri(const std::string& uri) {
    std::string_view sv(uri);
    if (sv.size() < 7) return "";
    // Case-insensitive "file://" prefix check
    if (normalizeUri(uri).rfind("file://", 0) != 0) return "";
    std::error_code ec;
    std::filesystem::path raw(uriToPath(uri));
    auto canon = std::filesystem::weakly_canonical(raw, ec);
    if (ec || canon.empty()) return "";
    return normalizeUri(pathToUri(canon.string()));
}

bool Vfs::hasDocument(const std::string& uri) const {
    return getDocument(uri).has_value();
}

std::optional<VfsDocument> Vfs::getDocument(const std::string& uri) const {
    std::lock_guard<std::mutex> lock(mutex_);
    std::string norm = normalizeUri(uri);
    auto it = docs_.find(norm);
    if (it != docs_.end()) {
        return it->second;
    }
    std::string canonQuery = canonicalNormalizedFileUri(norm);
    if (!canonQuery.empty()) {
        for (const auto& [k, doc] : docs_) {
            if (canonicalNormalizedFileUri(k) == canonQuery) {
                return doc;
            }
        }
    }
    return std::nullopt;
}

std::vector<std::string> Vfs::openDocumentUris() const {
    std::lock_guard<std::mutex> lock(mutex_);
    std::vector<std::string> uris;
    uris.reserve(docs_.size());
    for (const auto& [uri, _] : docs_) {
        uris.push_back(uri);
    }
    return uris;
}

void Vfs::clear() {
    std::lock_guard<std::mutex> lock(mutex_);
    docs_.clear();
}

} // namespace tamarin::lsp
