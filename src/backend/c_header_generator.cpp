// c_header_generator.cpp - Generates C99 headers for exported Tamarin symbols.

#include "tamarin/backend/c_header_generator.h"

#include <algorithm>
#include <fstream>
#include <sstream>
#include <unordered_map>
#include <unordered_set>

namespace tamarin::backend {

namespace {

bool isUnsupportedCABIType(const sema::Type* ty, std::string& outErr) {
    if (!ty) return false;
    // Unwrap array and pointer/reference layers to inspect the underlying element type
    const sema::Type* cur = ty;
    while (cur && (cur->isArray() || cur->isReference())) {
        if (cur->isReference() && (!cur->elementType || cur->elementType->isVoid())) {
            return false; // void* / const void*
        }
        cur = cur->elementType;
    }
    if (!cur) return false;

    if (cur->isFunction()) {
        outErr = "closure type '" + cur->toString() + "' has a 16-byte fat-pointer layout and cannot cross C ABI boundaries directly";
        return true;
    }
    if (cur->isArrayView()) {
        outErr = "slice type '" + cur->toString() + "' has a 16-byte fat-pointer layout and cannot cross C ABI boundaries directly; use raw pointer (*T) instead";
        return true;
    }
    if (cur->isTask()) {
        outErr = "task type '" + cur->toString() + "' cannot cross C ABI boundaries directly";
        return true;
    }
    if (cur->isTuple()) {
        outErr = "tuple type '" + cur->toString() + "' cannot cross C ABI boundaries directly";
        return true;
    }
    if (cur->isSIMDVector()) {
        outErr = "SIMD vector type '" + cur->toString() + "' cannot cross C ABI boundaries directly";
        return true;
    }
    if (cur->kind == sema::TypeKind::I128 || cur->kind == sema::TypeKind::U128) {
        outErr = "128-bit integer type '" + cur->toString() + "' cannot cross C ABI boundaries portably";
        return true;
    }
    if (cur->isSlab()) {
        outErr = "slab type '" + cur->toString() + "' cannot cross C ABI boundaries directly";
        return true;
    }
    if (cur->isEnum() && (cur->isNicheOptimized || cur->maxPayloadSize > 0)) {
        outErr = "tagged-union enum '" + cur->toString() + "' with payloads cannot cross C ABI boundaries directly";
        return true;
    }
    return false;
}

// Format C inside-out declarators for fixed arrays (T a[N]) and array pointers (T (*a)[N]).
std::string formatCDeclarator(const sema::Type* ty, const std::string& name) {
    if (!ty) return "void* " + name;
    if (ty->isArray()) {
        std::vector<int64_t> dims;
        const sema::Type* baseTy = ty;
        while (baseTy && baseTy->isArray()) {
            dims.push_back(baseTy->arraySize >= 0 ? baseTy->arraySize : 0);
            baseTy = baseTy->elementType;
        }
        std::string decl = CHeaderGenerator::toCType(baseTy) + " " + name;
        for (int64_t d : dims) {
            decl += "[" + std::to_string(d) + "]";
        }
        return decl;
    }
    if (ty->isReference() && ty->elementType && ty->elementType->isArray()) {
        std::vector<int64_t> dims;
        const sema::Type* baseTy = ty->elementType;
        while (baseTy && baseTy->isArray()) {
            dims.push_back(baseTy->arraySize >= 0 ? baseTy->arraySize : 0);
            baseTy = baseTy->elementType;
        }
        std::string qual = ty->isConstRef ? "const " : "";
        std::string decl = qual + CHeaderGenerator::toCType(baseTy) + " (*" + name + ")";
        for (int64_t d : dims) {
            decl += "[" + std::to_string(d) + "]";
        }
        return decl;
    }
    return CHeaderGenerator::toCType(ty) + " " + name;
}

} // namespace

CHeaderGenerator::CHeaderGenerator(DiagnosticEngine& diag)
    : diag_(diag) {}

std::string CHeaderGenerator::toCType(const sema::Type* ty) {
    if (!ty) return "void";

    switch (ty->kind) {
        case sema::TypeKind::Void:     return "void";
        case sema::TypeKind::Bool:     return "bool";
        case sema::TypeKind::I8:       return "int8_t";
        case sema::TypeKind::U8:       return "uint8_t";
        case sema::TypeKind::I16:      return "int16_t";
        case sema::TypeKind::U16:      return "uint16_t";
        case sema::TypeKind::I32:      return "int32_t";
        case sema::TypeKind::U32:      return "uint32_t";
        case sema::TypeKind::I64:      return "int64_t";
        case sema::TypeKind::U64:      return "uint64_t";
        case sema::TypeKind::Isize:    return "intptr_t";
        case sema::TypeKind::Usize:    return "size_t";
        case sema::TypeKind::I128:
        case sema::TypeKind::U128:     return "/* unsupported 128-bit integer in C ABI */";
        case sema::TypeKind::F32:      return "float";
        case sema::TypeKind::F64:      return "double";
        case sema::TypeKind::Struct:
        case sema::TypeKind::Class:
        case sema::TypeKind::Interface:
            return ty->structName;
        case sema::TypeKind::Handle:
            return "uint64_t";
        case sema::TypeKind::Array: {
            std::string inner = toCType(ty->elementType);
            return inner + "*";
        }
        case sema::TypeKind::Enum: {
            if (ty->isNicheOptimized || ty->maxPayloadSize > 0) {
                return "/* tagged-union enum cannot cross C ABI boundaries directly */";
            }
            return ty->enumName.empty() ? "int32_t" : ty->enumName;
        }
        case sema::TypeKind::Reference: {
            if (!ty->elementType || ty->elementType->isVoid()) {
                return ty->isConstRef ? "const void*" : "void*";
            }
            if ((ty->elementType->kind == sema::TypeKind::U8 || ty->elementType->kind == sema::TypeKind::I8) && ty->isConstRef) {
                return "const char*";
            }
            std::string inner = toCType(ty->elementType);
            if (ty->isConstRef) {
                return "const " + inner + "*";
            }
            return inner + "*";
        }
        case sema::TypeKind::ArrayView:
            return "/* slice type cannot cross C ABI boundaries directly */";
        case sema::TypeKind::Function:
            return "/* closure type cannot cross C ABI boundaries */";
        case sema::TypeKind::Tuple:
            return "/* tuple type cannot cross C ABI boundaries directly */";
        case sema::TypeKind::SIMDVector:
            return "/* SIMD vector type cannot cross C ABI boundaries directly */";
        case sema::TypeKind::Slab:
            return "/* slab type cannot cross C ABI boundaries directly */";
        case sema::TypeKind::Task:
            return "/* task type cannot cross C ABI boundaries directly */";
        default:
            return "/* unsupported type in C ABI */";
    }
}

std::string CHeaderGenerator::toCType(const ast::TypeNode& node, sema::TypeChecker& checker) {
    const sema::Type* resolved = checker.resolveType(node);
    return toCType(resolved);
}

bool CHeaderGenerator::generate(const ast::Program& prog, sema::TypeChecker& checker,
                                const std::string& moduleName, std::ostream& os) {
    std::vector<const ast::Decl*> decls;
    decls.reserve(prog.decls.size());
    for (const auto& d : prog.decls) {
        decls.push_back(d.get());
    }
    return generateDecls(decls, checker, moduleName, os);
}

bool CHeaderGenerator::generateToFile(const ast::Program& prog, sema::TypeChecker& checker,
                                      const std::string& moduleName, const std::filesystem::path& outPath) {
    std::ofstream out(outPath);
    if (!out) {
        diag_.report(Severity::Error, "failed to open header output file: " + outPath.string());
        return false;
    }
    return generate(prog, checker, moduleName, out);
}

bool CHeaderGenerator::generateDecls(const std::vector<const ast::Decl*>& decls, sema::TypeChecker& checker,
                                     const std::string& moduleName, std::ostream& os) {
    // Sanitize module name into an uppercase C include guard ending in _H.
    std::string guardName = moduleName;
    if (guardName.ends_with(".h") || guardName.ends_with(".H")) {
        guardName = guardName.substr(0, guardName.size() - 2);
    }
    if (guardName.empty()) guardName = "TAMARIN_GENERATED";
    std::transform(guardName.begin(), guardName.end(), guardName.begin(), [](unsigned char c) -> char {
        return (c >= 'a' && c <= 'z') ? static_cast<char>(c - 32) : ((c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ? static_cast<char>(c) : '_');
    });
    if (!guardName.ends_with("_H")) {
        guardName += "_H";
    }

    os << "/* Automatically generated by the Tamarin compiler (TAMARIN v0.13) */\n";
    os << "#ifndef " << guardName << "\n";
    os << "#define " << guardName << "\n\n";

    os << "#include <stdint.h>\n";
    os << "#include <stdbool.h>\n";
    os << "#include <stddef.h>\n\n";

    os << "#ifdef __cplusplus\n";
    os << "extern \"C\" {\n";
    os << "#endif\n\n";

    // Emit payloadless C-compatible enums; skip generics, duplicates, empty enums, and tagged unions.
    std::unordered_set<std::string> emittedEnums;
    bool hasEnums = false;
    for (const auto* decl : decls) {
        if (!decl || decl->kind != ast::DeclKind::Enum) continue;
        const auto& ed = static_cast<const ast::EnumDecl&>(*decl);
        if (!ed.typeParams.empty() || emittedEnums.count(ed.name)) continue;

        const sema::Type* enumTy = checker.context().findEnum(ed.name);
        bool hasPayloads = false;
        if (enumTy) {
            hasPayloads = enumTy->isNicheOptimized || enumTy->maxPayloadSize > 0;
        } else {
            for (const auto& v : ed.variants) {
                if (!v.payloadTypes.empty()) {
                    hasPayloads = true;
                    break;
                }
            }
        }
        if (hasPayloads || ed.variants.empty()) continue;

        emittedEnums.insert(ed.name);
        hasEnums = true;
        os << "typedef enum " << ed.name << " {\n";
        for (size_t i = 0; i < ed.variants.size(); ++i) {
            os << "    " << ed.name << "_" << ed.variants[i].name << " = " << i;
            if (i + 1 < ed.variants.size()) os << ",";
            os << "\n";
        }
        os << "} " << ed.name << ";\n\n";
    }

    // Collect and forward-declare non-generic structs/classes so pointer cycles resolve in C.
    std::vector<const ast::StructDecl*> structDecls;
    std::unordered_map<std::string, size_t> structIndexMap;
    for (const auto* decl : decls) {
        if (!decl || decl->kind != ast::DeclKind::Struct) continue;
        const auto& sd = static_cast<const ast::StructDecl&>(*decl);
        if (!sd.typeParams.empty() || structIndexMap.count(sd.name)) continue;
        structIndexMap[sd.name] = structDecls.size();
        structDecls.push_back(&sd);
        os << "typedef struct " << sd.name << " " << sd.name << ";\n";
    }
    if (!structDecls.empty() || hasEnums) {
        os << "\n";
    }

    // Topologically order structs by by-value field/array dependencies; visiting state breaks cycles.
    std::vector<size_t> sortedIndices;
    sortedIndices.reserve(structDecls.size());
    std::vector<int> visitState(structDecls.size(), 0); // 0 = unvisited, 1 = visiting, 2 = visited

    auto visitStruct = [&](auto& self, size_t idx) -> void {
        if (visitState[idx] != 0) return;
        visitState[idx] = 1;
        const auto* sd = structDecls[idx];
        const sema::Type* recTy = checker.context().findRecord(sd->name);

        auto addFieldDep = [&](const sema::Type* fTy) {
            while (fTy && fTy->isArray()) {
                fTy = fTy->elementType;
            }
            if (fTy && fTy->isRecord()) {
                auto depIt = structIndexMap.find(fTy->structName);
                if (depIt != structIndexMap.end() && depIt->second != idx) {
                    self(self, depIt->second);
                }
            }
        };

        if (recTy && !recTy->structFields.empty()) {
            for (const auto& f : recTy->structFields) {
                addFieldDep(f.type);
            }
        } else {
            for (const auto& f : sd->fields) {
                if (f.type) {
                    addFieldDep(checker.resolveType(*f.type));
                }
            }
        }

        visitState[idx] = 2;
        sortedIndices.push_back(idx);
    };

    for (size_t i = 0; i < structDecls.size(); ++i) {
        if (visitState[i] == 0) {
            visitStruct(visitStruct, i);
        }
    }

    // Emit full struct definitions in topological order (empty structs get a dummy byte for C99).
    for (size_t idx : sortedIndices) {
        const auto& sd = *structDecls[idx];
        const sema::Type* recTy = checker.context().findRecord(sd.name);

        for (const auto& field : sd.fields) {
            const sema::Type* fTy = field.type ? checker.resolveType(*field.type) : nullptr;
            std::string errMsg;
            if (isUnsupportedCABIType(fTy, errMsg)) {
                diag_.report(field.loc, Severity::Error, errMsg);
            }
        }

        os << "typedef struct " << sd.name << " {\n";
        if (recTy && (!recTy->structFields.empty() || recTy->isPolymorphic)) {
            if (recTy->structFields.empty()) {
                os << "    void* _vptr;\n";
            } else {
                for (const auto& f : recTy->structFields) {
                    if (f.name == "_vptr") {
                        os << "    void* _vptr;\n";
                    } else {
                        os << "    " << formatCDeclarator(f.type, f.name) << ";\n";
                    }
                }
            }
        } else if (sd.fields.empty()) {
            os << "    uint8_t _dummy;\n";
        } else {
            for (const auto& field : sd.fields) {
                const sema::Type* fTy = field.type ? checker.resolveType(*field.type) : nullptr;
                if (fTy) {
                    os << "    " << formatCDeclarator(fTy, field.name) << ";\n";
                } else {
                    std::string fType = field.type ? toCType(*field.type, checker) : "void*";
                    os << "    " << fType << " " << field.name << ";\n";
                }
            }
        }
        os << "} " << sd.name << ";\n\n";
    }

    // Emit only non-generic @export and extern "C" functions; internal pub fn stays unexported.
    std::unordered_set<std::string> emittedFns;
    for (const auto* decl : decls) {
        if (!decl || decl->kind != ast::DeclKind::Function) continue;
        const auto& fn = static_cast<const ast::FunctionDecl&>(*decl);
        if (!fn.typeParams.empty()) continue;

        if (fn.isExported || (fn.isExtern && (fn.linkage == "C" || fn.linkage.empty()))) {
            if (emittedFns.count(fn.name)) continue;
            emittedFns.insert(fn.name);

            const sema::Type* retTy = fn.returnType ? checker.resolveType(*fn.returnType) : checker.context().getVoid();
            std::string errMsg;
            if (isUnsupportedCABIType(retTy, errMsg)) {
                diag_.report(fn.loc, Severity::Error, errMsg);
            }
            if (retTy && retTy->isArray()) {
                diag_.report(fn.loc, Severity::Error,
                             "fixed-size array return type '" + retTy->toString() + "' cannot cross C ABI boundaries directly");
            }

            std::vector<const sema::Type*> paramTypes;
            paramTypes.reserve(fn.params.size());
            for (size_t i = 0; i < fn.params.size(); ++i) {
                const sema::Type* pTy = fn.params[i].type ? checker.resolveType(*fn.params[i].type) : nullptr;
                if (fn.params[i].isArray && pTy) {
                    pTy = checker.context().getArrayView(pTy, fn.params[i].isConst);
                }
                paramTypes.push_back(pTy);
                if (isUnsupportedCABIType(pTy, errMsg)) {
                    diag_.report(fn.params[i].loc, Severity::Error, errMsg);
                } else if (!fn.params[i].isArray && pTy && pTy->isArray()) {
                    diag_.report(fn.params[i].loc, Severity::Error,
                                 "fixed-size array parameter '" + pTy->toString() + "' cannot cross C ABI boundaries directly; pass a pointer (*T) or wrap in a struct");
                }
            }

            std::string retStr = fn.returnType ? toCType(retTy) : "void";
            os << retStr << " " << fn.name << "(";
            if (fn.params.empty()) {
                os << (fn.isVariadic ? "..." : "void");
            } else {
                for (size_t i = 0; i < fn.params.size(); ++i) {
                    if (i > 0) os << ", ";
                    os << formatCDeclarator(paramTypes[i], fn.params[i].name);
                }
                if (fn.isVariadic) os << ", ...";
            }
            os << ");\n";
        }
    }

    os << "\n#ifdef __cplusplus\n";
    os << "}\n";
    os << "#endif\n\n";
    os << "#endif /* " << guardName << " */\n";

    return !diag_.hasErrors();
}

bool CHeaderGenerator::generateDeclsToFile(const std::vector<const ast::Decl*>& decls, sema::TypeChecker& checker,
                                          const std::string& moduleName, const std::filesystem::path& outPath) {
    std::ofstream out(outPath);
    if (!out) {
        diag_.report(Severity::Error, "failed to open header output file: " + outPath.string());
        return false;
    }
    return generateDecls(decls, checker, moduleName, out);
}

} // namespace tamarin::backend
