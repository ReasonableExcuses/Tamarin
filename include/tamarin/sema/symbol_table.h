// symbol_table.h - Lexically scoped symbol table and binding index.
#pragma once

#include "tamarin/sema/types.h"
#include "tamarin/sema/provenance.h"
#include "tamarin/source/source_location.h"

#include <string>
#include <unordered_map>
#include <deque>
#include <optional>

namespace tamarin::sema {

/// Unique monotonic identity assigned to every declared symbol binding.
using BindingId = uint64_t;

/// Metadata for a resolved variable, parameter, constant, or function binding.
struct Symbol {
    std::string    name;
    std::string    mangledName;   // Linker/IR name (module-prefixed for non-main non-extern decls).
    const Type*    type         = nullptr;
    bool           isConst      = false;
    bool           isFunction   = false;
    bool           isParameter  = false;
    bool           isPublic     = false;
    bool           isGlobal     = false;
    bool           isAsync      = false;
    bool           isUnsafe     = false;
    uint64_t       bindingId    = 0; // Unique identity for provenance maps across shadowing.
    uint64_t       regionId     = 0; // Owning lexical region ID, or 0 for stack/global storage.
    ProvenanceSet  provenance;
    std::optional<int64_t> constIntValue;
    SourceLocation loc;
};

/// Stack of lexical scopes indexed both by name and by BindingId.
class SymbolTable {
public:
    SymbolTable();

    void pushScope();
    void popScope();

    /// Declare a symbol in the current scope. Returns false if already declared in current scope.
    bool declare(const std::string& name, Symbol sym);

    /// Declare or update a symbol in the global (outermost) scope.
    bool declareGlobal(const std::string& name, Symbol sym);

    /// Look up a symbol from innermost to outermost scope.
    [[nodiscard]] const Symbol* lookup(const std::string& name) const;
    [[nodiscard]] Symbol* lookupMut(const std::string& name);

    /// Look up a symbol by unique binding identity.
    [[nodiscard]] const Symbol* lookupBinding(uint64_t bindingId) const;

    /// Look up a symbol only in the current (innermost) scope.
    [[nodiscard]] const Symbol* lookupCurrent(const std::string& name) const;

    /// Get scope depth where a symbol was declared (1 = global, 0 = not found).
    [[nodiscard]] size_t lookupScopeDepth(const std::string& name) const;

    /// Get current scope depth (1 = global).
    [[nodiscard]] size_t depth() const noexcept { return scopes_.size(); }

private:
    std::deque<std::unordered_map<std::string, Symbol>> scopes_;
    std::unordered_map<uint64_t, const Symbol*> bindingIndex_;
    uint64_t nextBindingId_ = 1;
};

} // namespace tamarin::sema

