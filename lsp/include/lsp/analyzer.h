// Document analysis and diagnostic conversion coordinator for tamarin-lsp.
#pragma once

#include "lsp/protocol.h"
#include "lsp/vfs.h"
#include "tamarin/ast/ast.h"
#include "tamarin/driver/module_graph.h"
#include "tamarin/sema/sema.h"
#include "tamarin/source/source_manager.h"

#include <memory>
#include <string>
#include <vector>
#include <unordered_map>
#include <mutex>

namespace tamarin::lsp {

/// Parsed AST, semantic state, imported modules, and diagnostics for one document version.
struct AnalysisResult {
    int documentVersion = 0;
    ast::Program program;
    std::shared_ptr<sema::Sema> sema;
    std::vector<std::shared_ptr<driver::Module>> importedModules;
    std::unordered_map<std::string, std::shared_ptr<driver::Module>> aliasToModule;
    std::vector<Diagnostic> diagnostics;
};

/// Runs Lexer -> Parser -> Sema and caches versioned results for LSP queries.
class DocumentAnalyzer {
public:
    DocumentAnalyzer() = default;

    /// Parses and type-checks `doc`, preferring open buffers from `vfs` over disk for imports.
    AnalysisResult analyze(const VfsDocument& doc, const Vfs* vfs = nullptr);

    /// Inserts or replaces the cached snapshot for `uri` (normalized).
    void updateCache(const std::string& uri, AnalysisResult result);

    /// Returns an immutable snapshot for `uri`, or nullptr if missing or version mismatches
    /// when `expectedVersion >= 0`.
    std::shared_ptr<AnalysisResult> getCached(const std::string& uri, int expectedVersion = -1) const;

    /// Removes the cached snapshot for `uri`, typically on `didClose`.
    void evictCache(const std::string& uri);

    /// Removes all cached analysis snapshots.
    void clear();

private:
    mutable std::mutex mutex_;
    std::unordered_map<std::string, std::shared_ptr<AnalysisResult>> cache_;
};

} // namespace tamarin::lsp
