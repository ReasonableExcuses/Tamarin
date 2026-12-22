// In-memory Virtual File System (VFS) tracking open editor document overlays.
#pragma once

#include "lsp/protocol.h"

#include <string>
#include <vector>
#include <unordered_map>
#include <optional>
#include <mutex>
#include <utility>

namespace tamarin::lsp {

/// Normalizes a URI for map lookups without decoding structural delimiters (`%2F`, `%23`, `%3F`).
std::string normalizeUri(const std::string& uri);
/// Converts a `file://` URI into a filesystem path (stripping leading `/` before Windows drive letters).
std::string uriToPath(const std::string& uri);
/// Converts a filesystem path into a canonical `file://` URI with percent-encoded path segments.
std::string pathToUri(const std::string& path);

/// Versioned in-memory snapshot of an open text document with UTF-16 position mapping.
class VfsDocument {
public:
    VfsDocument() = default;
    VfsDocument(std::string uri, std::string languageId, int version, std::string text);

    const std::string& uri() const { return uri_; }
    const std::string& languageId() const { return languageId_; }
    int version() const { return version_; }
    const std::string& text() const { return text_; }
    size_t lineCount() const { return lineOffsets_.size(); }

    /// Replaces the entire buffer and rebuilds the line offset table.
    void update(int newVersion, std::string newText);

    /// Applies a full or incremental UTF-16 range edit, patching line offsets in place.
    bool applyChange(int newVersion, const TextDocumentContentChangeEvent& change);

    /// Converts a 0-based UTF-16 `Position` to a clamped UTF-8 byte offset.
    size_t positionToOffset(const Position& pos) const;

    /// Converts a UTF-8 byte offset to a 0-based UTF-16 `Position`.
    Position offsetToPosition(size_t byteOffset) const;

    /// Converts `range` to an ordered `[start, end)` byte span.
    std::pair<size_t, size_t> rangeToByteSpan(const Range& range) const;

    /// Converts `[startByte, endByte)` to a UTF-16 `Range`.
    Range byteSpanToRange(size_t startByte, size_t endByte) const;

private:
    void rebuildLineOffsets();

    std::string uri_;
    std::string languageId_;
    int version_ = 0;
    std::string text_;
    std::vector<size_t> lineOffsets_;
};

/// Thread-safe store of open document overlays keyed by normalized URI (with canonical-path fallback).
class Vfs {
public:
    Vfs() = default;

    /// Registers or replaces an open document overlay.
    void openDocument(const TextDocumentItem& item);

    /// Replaces the text of `uri`, creating an overlay entry if it is not yet tracked.
    void updateDocument(const std::string& uri, int version, const std::string& newText);

    /// Applies ordered content changes to an open overlay; returns false if untracked or out of range.
    bool applyChanges(const DidChangeTextDocumentParams& params);

    /// Drops `uri` from in-memory overlay tracking.
    void closeDocument(const std::string& uri);

    /// Returns true if an overlay matches `uri` (directly or via canonical filesystem path).
    bool hasDocument(const std::string& uri) const;

    /// Returns a value copy of the open overlay matching `uri`, or `std::nullopt`.
    std::optional<VfsDocument> getDocument(const std::string& uri) const;

    /// Returns normalized URIs of all currently open overlays.
    std::vector<std::string> openDocumentUris() const;

    /// Drops all tracked overlays.
    void clear();

private:
    mutable std::mutex mutex_;
    std::unordered_map<std::string, VfsDocument> docs_;
};

} // namespace tamarin::lsp
