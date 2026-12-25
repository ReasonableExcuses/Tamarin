// diagnostic_engine.cpp - Compiler diagnostic formatting and output.

#include "tamarin/diagnostics/diagnostic_engine.h"
#include "tamarin/source/source_manager.h"

#include <iostream>

namespace tamarin {

// Severity helpers

const char* severityToString(Severity sev) noexcept {
    switch (sev) {
        case Severity::Note:    return "note";
        case Severity::Warning: return "warning";
        case Severity::Error:   return "error";
    }
    return "unknown";
}

// DiagnosticEngine

DiagnosticEngine::DiagnosticEngine(const SourceManager& sm,
                                   std::ostream& os)
    : sm_(sm), os_(os) {}

DiagnosticEngine::DiagnosticEngine(const SourceManager& sm)
    : sm_(sm), os_(std::cerr) {}

void DiagnosticEngine::report(SourceLocation loc, Severity sev,
                              std::string message) {
    Diagnostic diag{
        .location = loc,
        .severity = sev,
        .message  = std::move(message),
    };

    switch (sev) {
        case Severity::Error:   ++errorCount_;   break;
        case Severity::Warning: ++warningCount_; break;
        case Severity::Note:    break;
    }

    diagnostics_.push_back(diag);
    if (bufferDepth_ == 0) {
        emit(diag);
    }
}

void DiagnosticEngine::commitBuffer(size_t checkpoint) {
    if (bufferDepth_ > 0) --bufferDepth_;
    if (bufferDepth_ == 0) {
        for (size_t i = checkpoint; i < diagnostics_.size(); ++i) {
            emit(diagnostics_[i]);
        }
    }
}

void DiagnosticEngine::rollbackBuffer(size_t checkpoint) {
    if (bufferDepth_ > 0) --bufferDepth_;
    if (checkpoint <= diagnostics_.size()) {
        for (size_t i = checkpoint; i < diagnostics_.size(); ++i) {
            if (diagnostics_[i].severity == Severity::Error && errorCount_ > 0) --errorCount_;
            else if (diagnostics_[i].severity == Severity::Warning && warningCount_ > 0) --warningCount_;
        }
        diagnostics_.resize(checkpoint);
    }
}

void DiagnosticEngine::report(Severity sev, std::string message) {
    report(SourceLocation{}, sev, std::move(message));
}

void DiagnosticEngine::emit(const Diagnostic& diag) {
    // Header: filename:line:column: severity: message
    if (diag.location.isValid()) {
        os_ << diag.location.filename
            << ':' << diag.location.line
            << ':' << diag.location.column
            << ": ";
    }

    os_ << severityToString(diag.severity)
        << ": " << diag.message << "\n\n";

    // Source context with caret
    if (!diag.location.isValid() || diag.location.filename.empty()) {
        return;
    }

    auto emitLineContext = [&](SourceFileId fileId) {
        auto lineText = sm_.getLineText(fileId, diag.location.line);
        const auto& file = sm_.getFile(fileId);
        if (diag.location.line == 0 || diag.location.line > file.lineOffsets.size()) {
            return;
        }
        // Print the source line (even if blank so the caret context is preserved)
        os_ << "    " << lineText << "\n\n";

        // Advance caret per tab/UTF-8 lead byte (skipping 10xxxxxx continuations).
        os_ << "    ";
        for (uint32_t c = 0; c + 1 < diag.location.column && c < lineText.size(); ++c) {
            unsigned char ch = static_cast<unsigned char>(lineText[c]);
            if (ch == '\t') {
                os_ << '\t';
            } else if ((ch & 0xC0) != 0x80) {
                os_ << ' ';
            }
        }
        os_ << '^' << "\n\n";
    };

    // O(1) lookup via SourceLocation::fileId when valid and matching filename
    if (diag.location.fileId < static_cast<uint32_t>(sm_.fileCount())) {
        auto fid = static_cast<SourceFileId>(diag.location.fileId);
        if (sm_.getFile(fid).filename == diag.location.filename) {
            emitLineContext(fid);
            return;
        }
    }

    // Fallback linear scan for manually constructed SourceLocation without fileId
    for (uint32_t i = 0; i < static_cast<uint32_t>(sm_.fileCount()); ++i) {
        auto fileId = static_cast<SourceFileId>(i);
        const auto& file = sm_.getFile(fileId);
        if (file.filename == diag.location.filename) {
            emitLineContext(fileId);
            break;
        }
    }
}

} // namespace tamarin
