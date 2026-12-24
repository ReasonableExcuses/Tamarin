// sema.h - Multi-module semantic analysis driver.
#pragma once

#include "tamarin/ast/ast.h"
#include "tamarin/sema/types.h"
#include "tamarin/sema/symbol_table.h"
#include "tamarin/sema/type_checker.h"
#include "tamarin/sema/module_scope.h"
#include "tamarin/diagnostics/diagnostic_engine.h"

#include <memory>
#include <vector>

namespace tamarin::driver {
struct Module;
}

namespace tamarin::sema {

/// Coordinates multi-pass semantic analysis across single or multi-module programs.
class Sema {
public:
    Sema(DiagnosticEngine& diag);

    /// Analyze a single program. Returns true if semantically valid.
    bool analyze(ast::Program& prog);

    /// Analyze multiple modules in dependency order. Returns true if semantically valid.
    bool analyzeModules(const std::vector<std::shared_ptr<driver::Module>>& modules);

    TypeContext& context() noexcept { return tc_; }
    SymbolTable& symbols() noexcept { return syms_; }
    TypeChecker& checker() noexcept { return checker_; }
    /// Return the ModuleScope for `logicalName`, or nullptr if unknown.
    const ModuleScope* getModuleScope(const std::string& logicalName) const {
        auto it = moduleScopes_.find(logicalName);
        return it != moduleScopes_.end() ? it->second.get() : nullptr;
    }

    /// Disable the requirement for a `main` entry point when compiling a library.
    void setLibraryMode(bool isLib) noexcept { isLibraryMode_ = isLib; }
    bool isLibraryMode() const noexcept { return isLibraryMode_; }

    /// Require 'unsafe' for all non-allowlisted extern "C" calls and function-pointer references.
    void setStrictFfi(bool strict) noexcept { checker_.setStrictFfi(strict); }
    bool isStrictFfi() const noexcept { return checker_.isStrictFfi(); }

    /// Set target triple used to evaluate `@cfg` conditional compilation gates.
    void setTargetTriple(target::TargetTriple triple) noexcept { targetTriple_ = std::move(triple); }
    const target::TargetTriple& getTargetTriple() const noexcept { return targetTriple_; }

    /// Remove imports and declarations whose `@cfg` predicate is false for `triple`.
    static void pruneInactiveDeclarations(ast::Program& prog, const target::TargetTriple& triple);

private:
    void checkFunctionBodies(ast::Program& prog);
    void validateMain(const ast::Program& prog);

    TypeContext      tc_;
    SymbolTable      syms_;
    DiagnosticEngine& diag_;
    TypeChecker      checker_;
    std::unordered_map<std::string, std::unique_ptr<ModuleScope>> moduleScopes_;
    bool             isLibraryMode_ = false;
    target::TargetTriple targetTriple_ = target::TargetTriple::getHost();
};

} // namespace tamarin::sema

