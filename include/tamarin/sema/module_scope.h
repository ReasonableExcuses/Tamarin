// module_scope.h - Per-module symbol, type, generic, and export tables.
#pragma once

#include "tamarin/sema/symbol_table.h"
#include "tamarin/sema/types.h"

#include <string>
#include <unordered_map>

namespace tamarin::sema {

/// Tracks declarations, public exports, and import aliases for one module.
struct ModuleScope {
    std::string logicalName;
    std::string mangledPrefix; // Module symbol prefix (e.g. "math_vector_"), empty for main.
    bool isMainModule = false;

    // Module-local top-level declarations (functions, consts, globals, and types).
    std::unordered_map<std::string, Symbol> symbols;
    std::unordered_map<std::string, const Type*> types;

    // Uninstantiated generic templates defined in this module.
    std::unordered_map<std::string, const ast::FunctionDecl*> genericFunctions;
    std::unordered_map<std::string, const ast::StructDecl*> genericStructs;
    std::unordered_map<std::string, const ast::EnumDecl*> genericEnums;

    // Subset of declarations marked public and visible across module imports.
    std::unordered_map<std::string, Symbol> exportedSymbols;
    std::unordered_map<std::string, const Type*> exportedTypes;
    std::unordered_map<std::string, const ast::FunctionDecl*> exportedGenericFunctions;
    std::unordered_map<std::string, const ast::StructDecl*> exportedGenericStructs;
    std::unordered_map<std::string, const ast::EnumDecl*> exportedGenericEnums;

    // Import alias mappings to resolved target scopes and logical names.
    std::unordered_map<std::string, const ModuleScope*> aliasToModule;
    std::unordered_map<std::string, std::string> aliasToLogicalName;
};

} // namespace tamarin::sema

