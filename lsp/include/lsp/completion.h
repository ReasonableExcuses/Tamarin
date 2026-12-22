// Context-aware code completion and signature help for tamarin-lsp.
#pragma once

#include "lsp/protocol.h"
#include "lsp/vfs.h"
#include "lsp/analyzer.h"

#include <optional>
#include <string>
#include <vector>

namespace tamarin::lsp {

/// Returns completion candidates for `pos`, scoping strictly to member/namespace triggers when present.
std::vector<CompletionItem> getCompletions(
    const VfsDocument& doc,
    const AnalysisResult& analysis,
    const Position& pos);

/// Returns the enclosing call signature and clamped active parameter index at `pos`, if any.
std::optional<SignatureHelp> getSignatureHelp(
    const VfsDocument& doc,
    const AnalysisResult& analysis,
    const Position& pos);

} // namespace tamarin::lsp
