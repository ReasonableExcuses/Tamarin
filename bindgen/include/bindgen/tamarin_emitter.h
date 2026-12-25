// tamarin_emitter.h - Tamarin FFI source code emitter.

#pragma once

#include "bindgen/c_types.h"
#include <string>
#include <ostream>
#include <vector>
#include <unordered_map>
#include <unordered_set>

namespace tamarin::bindgen {

/// Code generation settings for prefix stripping, imports, and symbol filtering.
struct EmitterOptions {
    std::string moduleName;
    std::string stripPrefix;
    bool emitComments = true;
    bool emitPublic = false;
    bool emitVariadic = false;
    bool emitUnsafeExtern = false;
    std::vector<std::pair<std::string, std::string>> imports; // (modulePath, alias)
    std::unordered_set<std::string> excludedSymbols;
    std::unordered_map<std::string, std::string> importedTypeQualifiers; // typeName -> alias
};

/// Emits Tamarin FFI declarations from a parsed `CHeaderModel`.
class TamarinEmitter {
public:
    explicit TamarinEmitter(EmitterOptions options = {});

    /// Writes generated constants, enums, `@c_layout` structs, and `extern "C"` blocks to `out`.
    void emit(const CHeaderModel& model, std::ostream& out) const;

private:
    EmitterOptions options_;

    std::string transformName(const std::string& name) const;
    std::string transformType(
        const std::string& type,
        const std::unordered_map<std::string, std::string>& nonSeqEnums = {}) const;
};

} // namespace tamarin::bindgen
