// ============================================================================
// formatter.h - Source-code formatter for Tamarin (tamarin fmt)
// ============================================================================
#pragma once

#include <string>
#include <string_view>

namespace tamarin::fmt {

struct FormatOptions {
    int indentWidth = 4;
    bool normalizeTrailingNewline = true;
};

/// Format Tamarin source text deterministically and idempotently while
/// preserving comments, string/char literals, generics, and pointer syntax.
std::string formatSource(std::string_view source, const FormatOptions& opts = {});

} // namespace tamarin::fmt
