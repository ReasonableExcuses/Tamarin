// diagnostic_engine.h - Compiler diagnostic reporting and formatting.
#pragma once

#include "tamarin/source/source_location.h"

#include <cstdint>
#include <functional>
#include <ostream>
#include <string>
#include <vector>

namespace tamarin {

// Forward declaration — avoids circular header dependency.
class SourceManager;

/// Diagnostic severity level ordered from informational to fatal.
enum class Severity : uint8_t {
    Note,
    Warning,
    Error,
};

/// Convert severity to its display string (e.g. "error").
[[nodiscard]] const char* severityToString(Severity sev) noexcept;

/// A recorded diagnostic message and its originating source position.
struct Diagnostic {
    SourceLocation location;
    Severity       severity;
    std::string    message;
};

/// Records, counts, and prints compiler diagnostics with source-line snippets.
class DiagnosticEngine {
public:
    /// Resolve source snippets via `sm` and stream formatted output to `os`.
    explicit DiagnosticEngine(const SourceManager& sm,
                              std::ostream& os);

    /// Resolve source snippets via `sm` and write formatted output to std::cerr.
    explicit DiagnosticEngine(const SourceManager& sm);

    ~DiagnosticEngine() = default;

    // Non-copyable, movable
    DiagnosticEngine(const DiagnosticEngine&) = delete;
    DiagnosticEngine& operator=(const DiagnosticEngine&) = delete;
    DiagnosticEngine(DiagnosticEngine&&) noexcept = default;
    DiagnosticEngine& operator=(DiagnosticEngine&&) = delete;

    /// Record and emit a diagnostic anchored at `loc`.
    void report(SourceLocation loc, Severity sev, std::string message);

    /// Record and emit a locationless diagnostic (e.g., driver or CLI errors).
    void report(Severity sev, std::string message);

    /// Whether any Severity::Error diagnostic has been recorded.
    [[nodiscard]] bool hasErrors() const noexcept { return errorCount_ > 0; }

    /// Total Severity::Error diagnostics recorded since construction or clear.
    [[nodiscard]] uint32_t errorCount() const noexcept { return errorCount_; }

    /// Total Severity::Warning diagnostics recorded since construction or clear.
    [[nodiscard]] uint32_t warningCount() const noexcept { return warningCount_; }

    /// All recorded diagnostics in emission order.
    [[nodiscard]] const std::vector<Diagnostic>& getDiagnostics() const noexcept { return diagnostics_; }

    /// Discard recorded diagnostics and zero error/warning counters.
    void clearDiagnostics() noexcept {
        diagnostics_.clear();
        errorCount_ = 0;
        warningCount_ = 0;
    }

    /// Begin buffering subsequent diagnostics instead of streaming to `os_`.
    /// Must be paired with commitBuffer() or rollbackBuffer().
    size_t beginBuffer() noexcept {
        ++bufferDepth_;
        return diagnostics_.size();
    }

    /// Emit all diagnostics recorded since `checkpoint` and decrement buffer depth.
    void commitBuffer(size_t checkpoint);

    /// Discard all diagnostics recorded since `checkpoint` and decrement buffer depth.
    void rollbackBuffer(size_t checkpoint);

private:
    /// Format and write a single diagnostic to the output stream.
    void emit(const Diagnostic& diag);

    const SourceManager& sm_;
    std::ostream&        os_;
    uint32_t             errorCount_   = 0;
    uint32_t             warningCount_ = 0;
    uint32_t             bufferDepth_  = 0;
    std::vector<Diagnostic> diagnostics_;
};

} // namespace tamarin
