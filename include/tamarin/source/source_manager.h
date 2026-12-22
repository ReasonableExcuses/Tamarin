// source_manager.h - Source file loading and line/column resolution.
#pragma once

#include "tamarin/source/source_location.h"

#include <cstdint>
#include <deque>
#include <string>
#include <string_view>
#include <vector>
#include <utility>

namespace tamarin {

/// Minimal value-or-error wrapper used where std::expected is unavailable.
template<typename T, typename E>
class Expected {
    bool hasVal_{false};
    T val_{};
    E err_{};

public:
    Expected(const T& v) : hasVal_(true), val_(v) {}
    Expected(T&& v) : hasVal_(true), val_(std::move(v)) {}

    struct Unexpected { E err; };
    Expected(Unexpected u) : hasVal_(false), err_(std::move(u.err)) {}

    explicit operator bool() const noexcept { return hasVal_; }
    bool has_value() const noexcept { return hasVal_; }
    const T& value() const { return val_; }
    const T& operator*() const { return val_; }
    const E& error() const noexcept { return err_; }
};

/// Strongly typed index into SourceManager's registered file table.
enum class SourceFileId : uint32_t {};

/// Owned source buffer with a lazily populated line-start offset table.
struct SourceFile {
    SourceFileId    id;
    std::string     filename;
    std::string     content;

    // lineOffsets[i] is the byte offset where 1-based line (i + 1) begins.
    mutable std::vector<uint32_t> lineOffsets;
    mutable bool lineOffsetsBuilt = false;

    /// Populate lineOffsets from content on first query (idempotent).
    void buildLineOffsets() const;
};

/// Owns loaded source buffers and resolves byte offsets to line/column positions.
class SourceManager {
public:
    SourceManager() = default;
    ~SourceManager() = default;

    // Non-copyable, movable
    SourceManager(const SourceManager&) = delete;
    SourceManager& operator=(const SourceManager&) = delete;
    SourceManager(SourceManager&&) noexcept = default;
    SourceManager& operator=(SourceManager&&) noexcept = default;

    /// Read a file from disk (stripping any UTF-8 BOM) or return an error message.
    [[nodiscard]] Expected<SourceFileId, std::string>
    loadFile(const std::string& path);

    /// Register an in-memory source buffer (e.g., for REPL or tests).
    [[nodiscard]] SourceFileId
    addSource(std::string filename, std::string content);

    /// Return the registered file entry; asserts `id` is in range.
    [[nodiscard]] const SourceFile& getFile(SourceFileId id) const;

    /// Resolve a 0-based byte offset in `fileId` to a line/column SourceLocation.
    [[nodiscard]] SourceLocation
    getLocation(SourceFileId fileId, uint32_t offset) const;

    /// Slice of the 1-based `line` without trailing CR/LF (empty if out of range).
    [[nodiscard]] std::string_view
    getLineText(SourceFileId fileId, uint32_t line) const;

    /// Total number of registered source files.
    [[nodiscard]] std::size_t fileCount() const noexcept { return files_.size(); }

private:
    // deque keeps SourceFile references and filename string_views stable across growth.
    std::deque<SourceFile> files_;
};

} // namespace tamarin
