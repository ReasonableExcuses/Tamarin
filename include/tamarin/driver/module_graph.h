// module_graph.h - Static module loading, dependency graph, and cycle detection.
#pragma once

#include "tamarin/ast/ast.h"
#include "tamarin/source/source_manager.h"
#include "tamarin/diagnostics/diagnostic_engine.h"
#include "tamarin/target/target_triple.h"

#include <filesystem>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

namespace tamarin::driver {

/// Canonical filesystem path paired with a module's dotted logical name.
struct ModuleId {
    std::string canonicalPath;
    std::string logicalName;
};

/// Resolved import edge linking a module alias to its target module.
struct ModuleImport {
    ModuleId target;
    std::string alias;
    SourceLocation location;
};

/// Parsed module unit together with its resolved outgoing imports and alias maps.
struct Module {
    ModuleId id;
    SourceFileId fileId;
    std::unique_ptr<ast::Program> ast;
    std::vector<ModuleImport> imports;
    std::unordered_map<std::string, std::string> aliasToLogicalName;
    std::unordered_map<std::string, const Module*> aliasToModule;
};

/// Loads modules transitively, rejects import cycles, and produces a topological order.
class ModuleGraph {
public:
    ModuleGraph(SourceManager& sm, DiagnosticEngine& diag, std::vector<std::string> searchRoots);

    /// Load the entry module and all transitively imported modules.
    /// Returns true on success, false if module resolution, parsing, or cycle detection fails.
    bool buildGraph(const std::string& entryFilePath);

    /// Get all loaded modules in topological order (dependencies first, entry module last).
    [[nodiscard]] const std::vector<std::shared_ptr<Module>>& getTopologicalOrder() const noexcept {
        return topologicalOrder_;
    }

    /// Root entry module loaded by buildGraph(), or nullptr before loading.
    [[nodiscard]] std::shared_ptr<Module> getEntryModule() const noexcept {
        return entryModule_;
    }

    /// Look up a loaded module by canonical filesystem path (nullptr if absent).
    [[nodiscard]] std::shared_ptr<Module> findByCanonicalPath(const std::string& path) const;

    /// Look up a loaded module by dotted logical name ("main" maps to entry).
    [[nodiscard]] std::shared_ptr<Module> findByLogicalName(const std::string& name) const;

    /// Resolve a dotted import path against searchRoots_ to a canonical file path.
    std::optional<std::string> resolveModulePath(const std::string& dottedName, SourceLocation loc);

    /// Set the target triple applied when parsing imported modules for `@cfg`.
    void setTargetTriple(target::TargetTriple triple) { targetTriple_ = std::move(triple); }
    /// Target triple currently applied during module parsing.
    const target::TargetTriple& getTargetTriple() const { return targetTriple_; }

private:
    std::shared_ptr<Module> loadModule(const std::string& canonicalPath, const std::string& logicalName, SourceLocation importLoc, bool isEntry = false);
    bool checkCyclesAndOrder();

    SourceManager& sm_;
    DiagnosticEngine& diag_;
    std::vector<std::string> searchRoots_;
    target::TargetTriple targetTriple_ = target::TargetTriple::getHost();

    std::shared_ptr<Module> entryModule_;
    std::unordered_map<std::string, std::shared_ptr<Module>> modulesByPath_;
    std::unordered_map<std::string, std::shared_ptr<Module>> modulesByName_;
    std::unordered_map<std::string, std::string> resolvedPathCache_;
    std::vector<std::shared_ptr<Module>> topologicalOrder_;
};

} // namespace tamarin::driver
