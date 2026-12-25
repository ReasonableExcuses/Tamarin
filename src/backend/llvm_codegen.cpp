// llvm_codegen.cpp - Lowers Tamarin IR to LLVM IR and native artifacts.

#include "tamarin/backend/llvm_codegen.h"
#include "tamarin/config.h"
#include "tamarin/target/process_util.h"

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#endif

#include <algorithm>
#include <cctype>
#include <charconv>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iomanip>
#include <set>
#include <sstream>
#include <unordered_set>
#include <vector>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#elif defined(__APPLE__)
#include <mach-o/dyld.h>
#include <unistd.h>
#else
#include <unistd.h>
#endif

namespace tamarin::backend {

static std::filesystem::path getCurrentExecutableDir() {
#ifdef _WIN32
    wchar_t exePathBuf[MAX_PATH];
    if (GetModuleFileNameW(nullptr, exePathBuf, MAX_PATH)) {
        return std::filesystem::path(exePathBuf).parent_path();
    }
#elif defined(__APPLE__)
    char pathBuf[1024];
    uint32_t size = sizeof(pathBuf);
    if (_NSGetExecutablePath(pathBuf, &size) == 0) {
        std::error_code ec;
        return std::filesystem::canonical(pathBuf, ec).parent_path();
    }
#else
    char pathBuf[1024];
    ssize_t len = readlink("/proc/self/exe", pathBuf, sizeof(pathBuf) - 1);
    if (len > 0) {
        pathBuf[len] = '\0';
        std::error_code ec;
        return std::filesystem::canonical(pathBuf, ec).parent_path();
    }
#endif
    return std::filesystem::current_path();
}

static std::string findRuntimeLibrary(bool isStatic = false) {
    if (isStatic) {
        if (const char* env = std::getenv("TAMARIN_RUNTIME_STATIC_LIB")) {
            if (std::filesystem::exists(env)) return env;
        }
    } else {
        if (const char* env = std::getenv("TAMARIN_RUNTIME_LIB")) {
            if (std::filesystem::exists(env)) return env;
        }
    }

    std::vector<std::string> libNames;
    if (isStatic) {
        libNames = {
            "tamarin_runtime_static.lib",
            "libtamarin_runtime_static.a",
            "tamarin_runtime_static.a",
            "libtamarin_runtime.a",
            "tamarin_runtime.lib"
        };
    } else {
        libNames = {
            "tamarin_runtime.lib",
            "libtamarin_runtime.a",
            "tamarin_runtime.a",
            "tamarin_runtime_static.lib",
            "libtamarin_runtime_static.a"
        };
    }

    auto exeDir = getCurrentExecutableDir();
    std::vector<std::filesystem::path> searchDirs = {
        exeDir,
        exeDir.parent_path(),
        exeDir.parent_path() / "Release",
        exeDir.parent_path() / "Debug",
        exeDir.parent_path().parent_path() / "build",
        exeDir.parent_path().parent_path() / "build" / "Release",
        exeDir.parent_path().parent_path() / "build" / "Debug",
        std::filesystem::current_path(),
        std::filesystem::current_path() / "build",
        std::filesystem::current_path() / "build" / "Release",
        std::filesystem::current_path() / "build" / "Debug",
        std::filesystem::current_path() / "Release",
        std::filesystem::current_path() / "Debug"
    };

    for (const auto& dir : searchDirs) {
        for (const auto& name : libNames) {
            auto cand = dir / name;
            std::error_code ec;
            if (std::filesystem::exists(cand, ec) && !std::filesystem::is_directory(cand, ec)) {
                return std::filesystem::absolute(cand).string();
            }
        }
    }

    if (isStatic) {
        return findRuntimeLibrary(false);
    }
    return "";
}

LLVMCodeGen::LLVMCodeGen(const ir::IRModule& module, DiagnosticEngine& diag, std::string clangPath)
    : module_(module), diag_(diag), clangPath_(std::move(clangPath)) {
    if (clangPath_.empty()) {
        const char* env = std::getenv("TAMARIN_CLANG");
        if (env && *env) {
            clangPath_ = env;
        } else {
#ifdef TAMARIN_DEFAULT_CLANG_PATH
            clangPath_ = TAMARIN_DEFAULT_CLANG_PATH;
#else
            clangPath_ = "clang";
#endif
#ifdef _WIN32
            if (clangPath_ == "clang") {
                const char* progFiles = std::getenv("ProgramFiles");
                if (progFiles) {
                    auto p = std::filesystem::path(progFiles) / "LLVM" / "bin" / "clang.exe";
                    std::error_code ec;
                    if (std::filesystem::exists(p, ec)) {
                        clangPath_ = p.string();
                    }
                }
            }
#endif
        }
    }
    const char* fm = std::getenv("TAMARIN_FAST_MATH");
    if (fm && *fm && std::string(fm) != "0") {
        fastMath_ = true;
    }
}

void LLVMCodeGen::setClangPath(std::string path) {
    if (!path.empty()) {
        clangPath_ = std::move(path);
        cachedClangMajorVersion_ = -1;
    }
}

const std::string& LLVMCodeGen::getClangPath() const {
    return clangPath_;
}

const sema::Type* LLVMCodeGen::getValueType(ir::ValueId id) const {
    auto it = valueTypes_.find(id);
    return it != valueTypes_.end() ? it->second : nullptr;
}

static std::string formatLLVMFloatLiteral(double d, bool isF32) {
    if (isF32) {
        d = static_cast<double>(static_cast<float>(d));
    }
    uint64_t bits = 0;
    std::memcpy(&bits, &d, sizeof(bits));
    if (bits == 0) {
        return "0.0";
    }
    char buf[32];
    std::snprintf(buf, sizeof(buf), "0x%016llX", static_cast<unsigned long long>(bits));
    return std::string(buf);
}

std::string LLVMCodeGen::formatOperand(ir::ValueId id, const sema::Type* ty) const {
    if (id == ir::InvalidValue) {
        return "undef";
    }
    auto it = intConstants_.find(id);
    if (it != intConstants_.end()) {
        if (ty && (ty->isReference() || ty->isPointer() || ty->isTask() || isPointerValue_.count(id)) && it->second == 0) {
            return "null";
        }
        return std::to_string(it->second);
    }
    auto fIt = floatConstants_.find(id);
    if (fIt != floatConstants_.end()) {
        auto vTy = getValueType(id);
        const sema::Type* actualTy = ty ? ty : vTy;
        bool isF32 = actualTy && actualTy->isFloat() && actualTy->kind == sema::TypeKind::F32;
        return formatLLVMFloatLiteral(fIt->second, isF32);
    }
    auto bIt = boolConstants_.find(id);
    if (bIt != boolConstants_.end()) {
        return bIt->second ? "1" : "0";
    }
    return "%v" + std::to_string(id);
}

std::string LLVMCodeGen::sanitizeEnumName(const std::string& name) const {
    std::string s = name;
    for (char& c : s) {
        if (c == '<' || c == '>' || c == ',' || c == ' ' || c == ':' || c == '&' || c == '*' || c == '[' || c == ']') {
            c = '_';
        }
    }
    return s;
}

std::string LLVMCodeGen::zeroValue(const sema::Type* ty) const {
    if (!ty) return "0";
    switch (ty->kind) {
        case sema::TypeKind::Bool:      return "0";
        case sema::TypeKind::F32:
        case sema::TypeKind::F64:       return "0.0";
        case sema::TypeKind::Array:
        case sema::TypeKind::ArrayView:
        case sema::TypeKind::Struct:
        case sema::TypeKind::Class:
        case sema::TypeKind::Interface:
        case sema::TypeKind::SIMDVector:
        case sema::TypeKind::Tuple:
        case sema::TypeKind::Slab:      return "zeroinitializer";
        case sema::TypeKind::Function:  return "zeroinitializer";
        case sema::TypeKind::Enum:
            return ty->isNicheOptimized ? "0" : "zeroinitializer";
        case sema::TypeKind::Reference:
        case sema::TypeKind::Task:      return "null";
        default:                        return "0";
    }
}

std::string LLVMCodeGen::llvmType(const sema::Type* ty) const {
    if (!ty) return "i32";

    switch (ty->kind) {
        case sema::TypeKind::Void:     return "void";
        case sema::TypeKind::Bool:     return "i1";
        case sema::TypeKind::I8:
        case sema::TypeKind::U8:       return "i8";
        case sema::TypeKind::I16:
        case sema::TypeKind::U16:      return "i16";
        case sema::TypeKind::I32:
        case sema::TypeKind::U32:      return "i32";
        case sema::TypeKind::I64:
        case sema::TypeKind::U64:
        case sema::TypeKind::Usize:
        case sema::TypeKind::Isize:    return "i64";
        case sema::TypeKind::I128:
        case sema::TypeKind::U128:     return "i128";
        case sema::TypeKind::F32:      return "float";
        case sema::TypeKind::F64:      return "double";
        case sema::TypeKind::Struct:
        case sema::TypeKind::Class:
        case sema::TypeKind::Interface:
            return "%struct." + ty->structName;
        case sema::TypeKind::Enum:
            if (ty->isNicheOptimized) return "i64";
            return "%enum." + sanitizeEnumName(ty->enumName);
        case sema::TypeKind::Reference:
            return "ptr";
        case sema::TypeKind::Function:
            return "{ ptr, ptr }";
        case sema::TypeKind::Array:
            return "[" + std::to_string(ty->arraySize >= 0 ? ty->arraySize : 0) +
                   " x " + llvmType(ty->elementType) + "]";
        case sema::TypeKind::ArrayView:
            // Bounded array view: { ptr, i64 }
            return "{ ptr, i64 }";
        case sema::TypeKind::Tuple: {
            std::string res = "{ ";
            for (size_t i = 0; i < ty->tupleElements.size(); ++i) {
                if (i > 0) res += ", ";
                res += llvmType(ty->tupleElements[i]);
            }
            res += " }";
            return res;
        }
        case sema::TypeKind::Handle:
            return "i64";
        case sema::TypeKind::Task:
            return "ptr";
        case sema::TypeKind::Slab:
            return "%__tamarin_slab";
        case sema::TypeKind::SIMDVector: {
            uint32_t w = ty->vectorWidth > 0 ? ty->vectorWidth : 4;
            std::string elem = ty->elementType ? llvmType(ty->elementType) : "i32";
            return "<" + std::to_string(w) + " x " + elem + ">";
        }
        default:
            return "i32";
    }
}

static std::string escapeLLVMString(const std::string& str) {
    std::ostringstream ss;
    for (unsigned char c : str) {
        if (c == '\\') {
            ss << "\\5C";
        } else if (c == '"') {
            ss << "\\22";
        } else if (c == '\n') {
            ss << "\\0A";
        } else if (c == '\r') {
            ss << "\\0D";
        } else if (c == '\t') {
            ss << "\\09";
        } else if (c >= 32 && c <= 126) {
            ss << static_cast<char>(c);
        } else {
            ss << '\\' << std::hex << std::uppercase << std::setw(2) << std::setfill('0') << static_cast<int>(c) << std::dec;
        }
    }
    ss << "\\00";
    return ss.str();
}

void LLVMCodeGen::emitHeader(std::ostream& os) {
    os << "; ModuleID = '" << module_.name << "'\n";
    os << "source_filename = \"" << module_.name << ".tmn\"\n";
    os << "target datalayout = \"" << targetTriple_.llvmDataLayout() << "\"\n";
    os << "target triple = \"" << targetTriple_.str() << "\"\n\n";

    // Runtime struct layouts shared with the emitted helpers and C runtime:
    // - region_chunk: { next, reserved, committed, used }; payload starts at byte 64.
    // - dtor_record (40B): { next, obj, dtor_fn, count, stride }.
    // - sidecar_chunk (24B header + inline dtor_records): { next, cap, used }.
    // - region (120B): { first_chunk, cur_chunk, default_cap, stat_reserved, stat_committed,
    //   stat_used, first_sidecar, cur_sidecar, dtor_head, stat_alloc_count, stat_chunk_count,
    //   stat_commit_count, stat_dtor_count, stat_padding, stat_reserve_count }.
    // - slab fields used inline: [0]=slots_base, [8]=gens_base, [16]=cap, [48]=stride, [56]=chunks.
    os << "%__tamarin_region_chunk = type { ptr, i64, i64, i64 }\n";
    os << "%__tamarin_dtor_record = type { ptr, ptr, ptr, i64, i64 }\n";
    os << "%__tamarin_sidecar_chunk = type { ptr, i64, i64 }\n";
    os << "%__tamarin_region = type { ptr, ptr, i64, i64, i64, i64, ptr, ptr, ptr, i64, i64, i64, i64, i64, i64 }\n\n";
    os << "%__tamarin_slab_chunk = type { ptr, ptr, i32, i32, i32, i32, ptr, ptr, i64, i64 }\n";
    os << "%__tamarin_slab = type { ptr, ptr, i64, i64, i64, i64, i64, ptr, ptr, i64, i64 }\n\n";

    std::unordered_set<std::string> emitted;
    std::function<void(const sema::Type*)> emitStruct = [&](const sema::Type* ty) {
        if (!ty) return;
        if (ty->isArray() || ty->isArrayView() || ty->isReference()) {
            emitStruct(ty->elementType);
            return;
        }
        if (ty->isTuple()) {
            for (const auto* el : ty->tupleElements) emitStruct(el);
            return;
        }
        if (!ty->isRecord() || emitted.count(ty->structName)) return;
        emitted.insert(ty->structName);

        for (const auto& f : ty->structFields) {
            emitStruct(f.type);
        }

        if (ty->structFields.empty()) {
            os << "%struct." << ty->structName << " = type { i8 }\n";
        } else {
            os << "%struct." << ty->structName << " = type { ";
            for (size_t i = 0; i < ty->structFields.size(); ++i) {
                if (i > 0) os << ", ";
                os << llvmType(ty->structFields[i].type);
            }
            os << " }\n";
        }
    };

    // First emit all record types in module_.recordTypes and globals/functions
    for (const auto* recTy : module_.recordTypes) {
        emitStruct(recTy);
    }
    for (const auto& g : module_.globals) {
        if (g.type) emitStruct(g.type);
    }

    for (const auto& fn : module_.functions) {
        if (fn->returnType) emitStruct(fn->returnType);
        for (const auto& p : fn->params) {
            if (p.type) emitStruct(p.type);
        }
        for (const auto& b : fn->blocks) {
            for (const auto& inst : b->instructions) {
                if (inst.type) emitStruct(inst.type);
            }
        }
    }
    if (!emitted.empty()) {
        os << "\n";
    }

    // Emit enum definitions
    std::unordered_set<std::string> emittedEnums;
    auto emitEnumDef = [&](const sema::Type* ty) {
        if (!ty || !ty->isEnum() || ty->isNicheOptimized) return;
        std::string eName = sanitizeEnumName(ty->enumName);
        if (emittedEnums.count(eName)) return;
        emittedEnums.insert(eName);
        if (ty->size() <= 4) {
            os << "%enum." << eName << " = type { i32 }\n";
        } else {
            size_t align = std::max((size_t)4, ty->maxPayloadAlignment);
            if (align >= 16) {
                size_t padToVec = align - 4;
                std::string vecTy = (align >= 64) ? "<16 x i32>" : (align >= 32 ? "<8 x i32>" : "<4 x i32>");
                size_t vecBytes = (align >= 64) ? 64 : (align >= 32 ? 32 : 16);
                size_t covered = align + vecBytes;
                os << "%enum." << eName << " = type { i32, [" << padToVec << " x i8], " << vecTy;
                if (ty->size() > covered) {
                    os << ", [" << (ty->size() - covered) << " x i8]";
                }
                os << " }\n";
            } else if (align >= 8) {
                size_t rem = ty->size() > 8 ? (ty->size() - 8) : 0;
                if (rem == 0) {
                    os << "%enum." << eName << " = type { i32, i32 }\n";
                } else if (rem % 8 == 0) {
                    size_t n64 = rem / 8;
                    if (n64 == 1) {
                        os << "%enum." << eName << " = type { i32, i32, i64 }\n";
                    } else {
                        os << "%enum." << eName << " = type { i32, i32, [" << n64 << " x i64] }\n";
                    }
                } else if (rem % 4 == 0) {
                    size_t n32 = rem / 4;
                    if (n32 == 1) {
                        os << "%enum." << eName << " = type { i32, i32, i32 }\n";
                    } else {
                        os << "%enum." << eName << " = type { i32, i32, [" << n32 << " x i32] }\n";
                    }
                } else {
                    os << "%enum." << eName << " = type { i32, i32, [" << rem << " x i8] }\n";
                }
            } else {
                size_t rem = ty->size() > 4 ? (ty->size() - 4) : 0;
                if (rem == 0) {
                    os << "%enum." << eName << " = type { i32 }\n";
                } else if (rem % 4 == 0) {
                    size_t n32 = rem / 4;
                    if (n32 == 1) {
                        os << "%enum." << eName << " = type { i32, i32 }\n";
                    } else {
                        os << "%enum." << eName << " = type { i32, [" << n32 << " x i32] }\n";
                    }
                } else {
                    os << "%enum." << eName << " = type { i32, [" << rem << " x i8] }\n";
                }
            }
        }
    };

    for (const auto* enumTy : module_.enumTypes) {
        emitEnumDef(enumTy);
    }
    for (const auto& g : module_.globals) {
        if (g.type) emitEnumDef(g.type);
    }
    for (const auto& fn : module_.functions) {
        if (fn->returnType) emitEnumDef(fn->returnType);
        for (const auto& p : fn->params) {
            if (p.type) emitEnumDef(p.type);
        }
        for (const auto& b : fn->blocks) {
            for (const auto& inst : b->instructions) {
                if (inst.type) emitEnumDef(inst.type);
            }
        }
    }
    if (!emittedEnums.empty()) {
        os << "\n";
    }

    // Emit vtables for polymorphic classes
    for (const auto* recTy : module_.recordTypes) {
        if (recTy && recTy->isPolymorphic && !recTy->vtable.empty()) {
            os << "@_vtable_" << recTy->structName << " = private unnamed_addr constant ["
               << recTy->vtable.size() << " x ptr] [";
            for (size_t i = 0; i < recTy->vtable.size(); ++i) {
                if (i > 0) os << ", ";
                if (recTy->vtable[i].empty()) {
                    os << "ptr null";
                } else {
                    os << "ptr @" << recTy->vtable[i];
                }
            }
            os << "]\n";
        }
    }

    // Emit module string constants and build lookup index for string-initialized globals
    std::unordered_map<std::string, size_t> stringLiteralIndex;
    for (size_t i = 0; i < module_.stringLiterals.size(); ++i) {
        const auto& str = module_.stringLiterals[i];
        stringLiteralIndex.emplace(str, i);
        int64_t totalBytes = static_cast<int64_t>(str.size()) + 1;
        os << "@.str." << i << " = private unnamed_addr constant ["
           << totalBytes << " x i8] c\"" << escapeLLVMString(str) << "\", align 1\n";
    }

    // Emit module global variables
    for (const auto& g : module_.globals) {
        if (g.isExtern) {
            std::string tyStr = g.type ? llvmType(g.type) : "i32";
            size_t extAlign = g.isArray ? 64 : 8;
            if (!g.isArray && g.type) {
                extAlign = std::max<size_t>(8, g.type->alignment());
            }
            os << "@" << g.name << " = external global " << tyStr << ", align " << extAlign << "\n";
            continue;
        }
        if (g.isArray) {
            const sema::Type* elemTy = (g.type && g.type->elementType) ? g.type->elementType : nullptr;
            std::string elemStr = elemTy ? llvmType(elemTy) : "i32";
            int64_t arrCount = g.arraySize > 0 ? g.arraySize : (g.type ? g.type->arraySize : 0);
            if (arrCount <= 0) arrCount = 1;
            const bool isFloatElem = elemTy && elemTy->isFloat();
            bool allZeroInit = true;
            if (isFloatElem && g.isFloatInit && !g.floatArrayInitializers.empty()) {
                allZeroInit = std::all_of(g.floatArrayInitializers.begin(), g.floatArrayInitializers.end(),
                                          [](double v) {
                                              uint64_t bits = 0;
                                              std::memcpy(&bits, &v, sizeof(bits));
                                              return bits == 0;
                                          });
            } else if (!isFloatElem) {
                allZeroInit = g.arrayInitializers.empty() ||
                    std::all_of(g.arrayInitializers.begin(), g.arrayInitializers.end(),
                                [](int64_t v) { return v == 0; });
            }
            if (!allZeroInit && isFloatElem) {
                const bool isF32 = (elemTy->kind == sema::TypeKind::F32);
                os << "@" << g.name << " = internal global [" << arrCount << " x " << elemStr << "] [";
                for (int64_t i = 0; i < arrCount; ++i) {
                    if (i > 0) os << ", ";
                    double fVal = (i < static_cast<int64_t>(g.floatArrayInitializers.size()))
                                  ? g.floatArrayInitializers[static_cast<size_t>(i)] : 0.0;
                    os << elemStr << " " << formatLLVMFloatLiteral(fVal, isF32);
                }
                os << "], align 64\n";
            } else if (!allZeroInit) {
                os << "@" << g.name << " = internal global [" << arrCount << " x " << elemStr << "] [";
                for (int64_t i = 0; i < arrCount; ++i) {
                    if (i > 0) os << ", ";
                    int64_t val = (i < static_cast<int64_t>(g.arrayInitializers.size())) ? g.arrayInitializers[i] : 0;
                    if (elemTy && elemTy->isBool()) {
                        os << elemStr << " " << (val != 0 ? "1" : "0");
                    } else if (elemTy && (elemTy->isPointer() || elemTy->isReference() || elemTy->isTask())) {
                        os << elemStr << " null";
                    } else {
                        os << elemStr << " " << val;
                    }
                }
                os << "], align 64\n";
            } else {
                os << "@" << g.name << " = internal global [" << arrCount << " x " << elemStr
                   << "] zeroinitializer, align 64\n";
            }
        } else {
            std::string tyStr = g.type ? llvmType(g.type) : "i32";
            std::string valStr = std::to_string(g.initialValue);
            if (g.type) {
                if (g.hasStringInitializer && g.type->isArrayView()) {
                    auto strIt = stringLiteralIndex.find(g.stringInitialValue);
                    if (strIt != stringLiteralIndex.end()) {
                        valStr = "{ ptr @.str." + std::to_string(strIt->second) +
                                 ", i64 " + std::to_string(g.stringInitialValue.size()) + " }";
                    } else {
                        valStr = "zeroinitializer";
                    }
                } else if (g.hasStringInitializer && (g.type->isPointer() || g.type->isReference())) {
                    auto strIt = stringLiteralIndex.find(g.stringInitialValue);
                    valStr = (strIt != stringLiteralIndex.end())
                             ? ("@.str." + std::to_string(strIt->second)) : "null";
                } else if (g.type->isArray() || g.type->isArrayView() || g.type->isRecord() ||
                    g.type->isTuple() || g.type->isSIMDVector() || g.type->isFunction() ||
                    g.type->isSlab()) {
                    valStr = "zeroinitializer";
                } else if (g.type->isEnum()) {
                    valStr = g.type->isNicheOptimized ? std::to_string(g.initialValue) : "zeroinitializer";
                } else if (g.type->isPointer() || g.type->isReference() || g.type->isTask()) {
                    valStr = "null";
                } else if (g.type->isFloat()) {
                    valStr = g.isFloatInit
                             ? formatLLVMFloatLiteral(g.floatInitialValue, g.type->kind == sema::TypeKind::F32)
                             : "0.0";
                } else if (g.type->isBool()) {
                    valStr = (g.initialValue != 0) ? "1" : "0";
                }
            }
            size_t align = 8;
            if (g.type) {
                align = std::max((size_t)8, g.type->alignment());
                if (g.type->isRecord() || g.type->isStruct()) {
                    if (g.type->size() >= 64) align = std::max(align, (size_t)64);
                    else if (g.type->size() >= 32) align = std::max(align, (size_t)32);
                }
            }
            os << "@" << g.name << " = internal global " << tyStr << " " << valStr << ", align " << align << "\n";
        }
    }

    os << "\n";
}

void LLVMCodeGen::emitRuntimeHelpers(std::ostream& os) {
    os << "; --- Tamarin Runtime Declarations ---\n";
    if (targetTriple_.isWindows()) {
        os << "declare i32 @_write(i32, ptr, i32)\n";
        os << "declare i32 @QueryPerformanceCounter(ptr)\n";
        os << "declare i32 @QueryPerformanceFrequency(ptr)\n";
        os << "define private i32 @__tamarin_raw_write(i32 %fd, ptr %buf, i32 %count) {\n";
        os << "entry:\n";
        os << "  %res = call i32 @_write(i32 %fd, ptr %buf, i32 %count)\n";
        os << "  ret i32 %res\n";
        os << "}\n\n";
    } else {
        os << "declare i64 @write(i32, ptr, i64)\n";
        os << "declare i32 @clock_gettime(i32, ptr)\n";
        os << "define private i32 @__tamarin_raw_write(i32 %fd, ptr %buf, i32 %count) {\n";
        os << "entry:\n";
        os << "  %c64 = sext i32 %count to i64\n";
        os << "  %res = call i64 @write(i32 %fd, ptr %buf, i64 %c64)\n";
        os << "  %r32 = trunc i64 %res to i32\n";
        os << "  ret i32 %r32\n";
        os << "}\n\n";
    }
    os << "declare i32 @snprintf(ptr, i64, ptr, ...)\n";
    os << "declare i32 @getchar()\n";
    os << "declare ptr @fopen(ptr, ptr)\n";
    os << "declare i32 @fclose(ptr)\n";
    os << "declare i64 @fread(ptr, i64, i64, ptr)\n";
    os << "declare i64 @fwrite(ptr, i64, i64, ptr)\n";
    os << "declare i32 @fflush(ptr)\n";
    os << "declare i32 @remove(ptr)\n";
    os << "declare ptr @malloc(i64)\n";
    os << "declare ptr @realloc(ptr, i64)\n";
    os << "declare void @free(ptr)\n";
    os << "declare void @exit(i32)\n";
    os << "declare void @llvm.memset.p0.i64(ptr nocapture writeonly, i8, i64, i1 immarg)\n";
    os << "declare void @llvm.memcpy.p0.p0.i64(ptr nocapture writeonly, ptr nocapture readonly, i64, i1 immarg)\n";
    os << "declare void @llvm.memmove.p0.p0.i64(ptr nocapture writeonly, ptr nocapture readonly, i64, i1 immarg)\n\n";

    // Runtime page provider and thread-local chunk/sidecar cache declarations.
    os << "declare ptr @__tamarin_runtime_page_reserve(i64)\n";
    os << "declare ptr @__tamarin_runtime_page_commit(ptr, i64, i64)\n";
    os << "declare i32 @__tamarin_runtime_page_decommit(ptr, i64, i64)\n";
    os << "declare i32 @__tamarin_runtime_page_release(ptr)\n";
    os << "declare i64 @__tamarin_runtime_page_size()\n";
    os << "declare i64 @__tamarin_runtime_allocation_granularity()\n";
    os << "declare i64 @__tamarin_runtime_working_set_bytes()\n";
    os << "declare ptr @__tamarin_runtime_rcache_acquire(i64, ptr, ptr)\n";
    os << "declare i32 @__tamarin_runtime_rcache_put(ptr, i64, i64, i64)\n";
    os << "declare ptr @__tamarin_runtime_chunk_cache_acquire(i64, ptr, ptr)\n";
    os << "declare i32 @__tamarin_runtime_chunk_cache_put(ptr, i64, i64, i64)\n";
    os << "declare ptr @__tamarin_runtime_sidecar_cache_acquire()\n";
    os << "declare void @__tamarin_runtime_sidecar_cache_put(ptr)\n";
    os << "declare void @__tamarin_runtime_sidecar_cache_clear()\n";
    os << "declare i32 @llvm.cttz.i32(i32, i1 immarg)\n";
    os << "declare i64 @llvm.cttz.i64(i64, i1 immarg)\n";
    os << "declare i32 @llvm.ctlz.i32(i32, i1 immarg)\n";
    os << "declare i64 @llvm.ctlz.i64(i64, i1 immarg)\n";
    os << "declare i32 @llvm.ctpop.i32(i32)\n";
    os << "declare i64 @llvm.ctpop.i64(i64)\n";
    os << "declare i32 @llvm.bitreverse.i32(i32)\n";
    os << "declare i64 @llvm.bitreverse.i64(i64)\n";
    os << "declare i32 @llvm.bswap.i32(i32)\n";
    os << "declare i64 @llvm.bswap.i64(i64)\n";
    os << "declare float @llvm.sqrt.f32(float)\n";
    os << "declare double @llvm.sqrt.f64(double)\n";
    os << "declare float @llvm.fmuladd.f32(float, float, float)\n";
    os << "declare double @llvm.fmuladd.f64(double, double, double)\n";
    for (const char* iTy : {"i8", "i16", "i32", "i64"}) {
        for (const char* fTy : {"float", "double"}) {
            const char* fTag = (fTy[0] == 'f') ? "f32" : "f64";
            os << "declare " << iTy << " @llvm.fptosi.sat." << iTy << "." << fTag << "(" << fTy << ")\n";
            os << "declare " << iTy << " @llvm.fptoui.sat." << iTy << "." << fTag << "(" << fTy << ")\n";
        }
    }
    if (getClangMajorVersion() >= 22) {
        os << "declare void @llvm.lifetime.start.p0(ptr nocapture)\n";
        os << "declare void @llvm.lifetime.end.p0(ptr nocapture)\n";
    } else {
        os << "declare void @llvm.lifetime.start.p0(i64 immarg, ptr nocapture)\n";
        os << "declare void @llvm.lifetime.end.p0(i64 immarg, ptr nocapture)\n";
    }
    // Emit vector reduction declarations only for vector types used in this module.
    {
        std::set<std::string> vecReduceDecls;
        for (const auto& fn : module_.functions) {
            std::unordered_map<ir::ValueId, const sema::Type*> localTypes;
            for (const auto& p : fn->params) {
                if (p.type) localTypes[p.valueId] = p.type;
            }
            for (const auto& b : fn->blocks) {
                for (const auto& inst : b->instructions) {
                    if (inst.result != ir::InvalidValue && inst.type) {
                        localTypes[inst.result] = inst.type;
                    }
                    if (inst.opcode != ir::Opcode::VecReduceAdd && inst.opcode != ir::Opcode::VecDot) {
                        continue;
                    }
                    const sema::Type* vecTy = nullptr;
                    if (auto it = localTypes.find(inst.op1); it != localTypes.end()) vecTy = it->second;
                    if (!vecTy && inst.opcode == ir::Opcode::VecDot) {
                        if (auto it = localTypes.find(inst.op2); it != localTypes.end()) vecTy = it->second;
                    }
                    if (!vecTy) vecTy = inst.type;
                    uint32_t width = (vecTy && vecTy->isSIMDVector() && vecTy->vectorWidth > 0) ? vecTy->vectorWidth : 4;
                    const sema::Type* elemTy = (vecTy && vecTy->elementType) ? vecTy->elementType : inst.type;
                    std::string elemLL = elemTy ? llvmType(elemTy) : "i32";
                    bool isF = elemTy ? elemTy->isFloat() : (elemLL == "float" || elemLL == "double");
                    std::string wStr = std::to_string(width);
                    if (isF) {
                        bool isD = (elemLL == "double");
                        std::string elemName = isD ? "double" : "float";
                        std::string suf = isD ? "f64" : "f32";
                        vecReduceDecls.insert("declare " + elemName + " @llvm.vector.reduce.fadd.v" + wStr + suf +
                                              "(" + elemName + ", <" + wStr + " x " + elemName + ">)");
                    } else {
                        vecReduceDecls.insert("declare " + elemLL + " @llvm.vector.reduce.add.v" + wStr + elemLL +
                                              "(<" + wStr + " x " + elemLL + ">)");
                    }
                }
            }
        }
        for (const auto& d : vecReduceDecls) {
            os << d << "\n";
        }
    }
    os << "\n";

    // Generational slab runtime API.
    os << "declare void @__tamarin_slab_init(ptr, i64, i64, i64)\n";
    os << "declare i64 @__tamarin_slab_insert(ptr, ptr)\n";
    os << "declare ptr @__tamarin_slab_get(ptr, i64) nounwind\n";
    os << "declare i32 @__tamarin_slab_is_valid(ptr, i64) nounwind readonly\n";
    os << "declare i32 @__tamarin_slab_try_get(ptr, i64, ptr)\n";
    os << "declare i32 @__tamarin_slab_remove(ptr, i64, ptr)\n";
    os << "declare i64 @__tamarin_slab_count(ptr) nounwind readonly\n";
    os << "declare i64 @__tamarin_slab_capacity(ptr) nounwind readonly\n";
    os << "declare void @__tamarin_slab_clear(ptr, ptr)\n";
    os << "declare void @__tamarin_slab_destroy(ptr, ptr)\n";
    os << "declare void @__tamarin_slab_panic(i32, i32, i32) noreturn nounwind\n\n";

    // Structured concurrency and parallel execution runtime API.
    os << "declare void @tamarin_parallel_for(i64, i64, i64, ptr, ptr)\n";
    os << "declare ptr @tamarin_task_scope_begin()\n";
    os << "declare void @tamarin_task_spawn(ptr, ptr, ptr)\n";
    os << "declare void @tamarin_task_scope_end(ptr)\n";
    os << "declare void @tamarin_yield()\n";
    os << "declare i32 @tamarin_concurrency_get_num_threads()\n";
    os << "declare ptr @tamarin_async_task_create(ptr, ptr, i64, i64)\n";
    os << "declare ptr @tamarin_async_task_await(ptr)\n";
    os << "declare i32 @tamarin_async_task_is_ready(ptr)\n";
    os << "declare void @tamarin_async_task_free(ptr)\n\n";

    // Inlined single-chunk slab lookup (handle: low 32b slot, high 32b gen; odd gen = active).
    // Falls back to @__tamarin_slab_get when chunked (offset 56 != null) or out of inline cap.
    os << "define internal ptr @__tamarin_slab_get_fast(ptr %slab, i64 %handle) alwaysinline {\n";
    os << "entry:\n";
    os << "  %slot64 = and i64 %handle, 4294967295\n";
    os << "  %slot = trunc i64 %slot64 to i32\n";
    os << "  %gen64 = lshr i64 %handle, 32\n";
    os << "  %gen = trunc i64 %gen64 to i32\n";
    os << "  %slab_null = icmp eq ptr %slab, null\n";
    os << "  %gen_zero = icmp eq i32 %gen, 0\n";
    os << "  %gen_retired = icmp eq i32 %gen, -1\n";
    os << "  %bad_gen = or i1 %gen_zero, %gen_retired\n";
    os << "  %bad_hdr = or i1 %slab_null, %bad_gen\n";
    os << "  br i1 %bad_hdr, label %fallback, label %check_cap\n";
    os << "check_cap:\n";
    os << "  %cap_ptr = getelementptr inbounds i8, ptr %slab, i64 16\n";
    os << "  %cap = load i64, ptr %cap_ptr, align 8\n";
    os << "  %in_cap = icmp ult i64 %slot64, %cap\n";
    os << "  br i1 %in_cap, label %check_chunks, label %fallback\n";
    os << "check_chunks:\n";
    os << "  %chunks_ptr = getelementptr inbounds i8, ptr %slab, i64 56\n";
    os << "  %chunks = load ptr, ptr %chunks_ptr, align 8\n";
    os << "  %has_chunks = icmp ne ptr %chunks, null\n";
    os << "  br i1 %has_chunks, label %fallback, label %fast_lookup\n";
    os << "fast_lookup:\n";
    os << "  %gens_base_ptr = getelementptr inbounds i8, ptr %slab, i64 8\n";
    os << "  %gens_base = load ptr, ptr %gens_base_ptr, align 8\n";
    os << "  %gen_ptr = getelementptr inbounds i32, ptr %gens_base, i64 %slot64\n";
    os << "  %cur_gen = load i32, ptr %gen_ptr, align 4\n";
    os << "  %gen_match = icmp eq i32 %cur_gen, %gen\n";
    os << "  %cur_not_retired = icmp ne i32 %cur_gen, -1\n";
    os << "  %active_bit = and i32 %cur_gen, 1\n";
    os << "  %is_active = icmp ne i32 %active_bit, 0\n";
    os << "  %valid0 = and i1 %gen_match, %is_active\n";
    os << "  %valid = and i1 %valid0, %cur_not_retired\n";
    os << "  br i1 %valid, label %slot_ok, label %do_panic\n";
    os << "slot_ok:\n";
    os << "  %stride_ptr = getelementptr inbounds i8, ptr %slab, i64 48\n";
    os << "  %stride = load i64, ptr %stride_ptr, align 8\n";
    os << "  %offset = mul i64 %slot64, %stride\n";
    os << "  %slots_base_ptr = getelementptr inbounds i8, ptr %slab, i64 0\n";
    os << "  %slots_base = load ptr, ptr %slots_base_ptr, align 8\n";
    os << "  %slot_addr = getelementptr inbounds i8, ptr %slots_base, i64 %offset\n";
    os << "  ret ptr %slot_addr\n";
    os << "do_panic:\n";
    os << "  call void @__tamarin_slab_panic(i32 %slot, i32 %gen, i32 %cur_gen)\n";
    os << "  unreachable\n";
    os << "fallback:\n";
    os << "  %res = call ptr @__tamarin_slab_get(ptr %slab, i64 %handle)\n";
    os << "  ret ptr %res\n";
    os << "}\n\n";

    // String constant for bounds error (43 characters + 1 newline = 44 bytes)
    os << "@__tamarin_str_bounds_err = private unnamed_addr constant [44 x i8] c\"TAMARIN runtime error: index out of bounds\\0A\\00\"\n";
    os << "@__tamarin_str_div_err = private unnamed_addr constant [48 x i8] c\"TAMARIN runtime error: arithmetic divide error\\0A\\00\"\n";
    os << "@__tamarin_str_alloc_err = private unnamed_addr constant [42 x i8] c\"TAMARIN runtime error: allocation failed\\0A\\00\"\n";
    os << "@__tamarin_str_null_err = private unnamed_addr constant [43 x i8] c\"TAMARIN runtime error: null pointer deref\\0A\\00\"\n";
    os << "@__tamarin_str_region_oom = private unnamed_addr constant [45 x i8] c\"TAMARIN runtime error: region out of memory\\0A\\00\"\n";
    os << "@__tamarin_str_region_stats_hdr = private unnamed_addr constant [42 x i8] c\"[TAMARIN MEMORY STATS] Region destroyed:\\0A\\00\"\n";
    os << "@__tamarin_str_region_stats_fmt = private unnamed_addr constant [507 x i8] c\"  Initial hint:      %10llu bytes\\0A  Virtual reserved:  %10llu bytes\\0A  Committed bytes / commit charge: %10llu bytes\\0A  Process working set (resident RAM): %10llu bytes\\0A  Payload handed out: %10llu bytes\\0A  Alignment padding:        %10llu bytes\\0A  Unused committed bytes:   %10llu bytes\\0A  Chunks:            %10llu\\0A  Reservation count:        %10llu\\0A  Commit operation count:   %10llu\\0A  Sidecar capacity:  %10llu bytes\\0A  Sidecar used:      %10llu bytes\\0A  Destructor records:%10llu\\0A  Allocations:       %10llu\\0A\\00\"\n";
    os << "@__tamarin_flag_memory_stats = internal global i32 " << (enableMemoryStats_ ? 1 : 0) << "\n";
    os << "@__tamarin_nl = private unnamed_addr constant [1 x i8] c\"\\0A\"\n";
    os << "@__tamarin_fmt_int = private unnamed_addr constant [3 x i8] c\"%d\\00\"\n";
    os << "@__tamarin_fmt_i64 = private unnamed_addr constant [5 x i8] c\"%lld\\00\"\n";
    os << "@__tamarin_fmt_float = private unnamed_addr constant [3 x i8] c\"%g\\00\"\n";
    os << "@__tamarin_str_true = private unnamed_addr constant [4 x i8] c\"true\"\n";
    os << "@__tamarin_str_false = private unnamed_addr constant [5 x i8] c\"false\"\n";
    os << "@__tamarin_mode_r = private unnamed_addr constant [2 x i8] c\"r\\00\"\n";
    os << "@__tamarin_mode_rb = private unnamed_addr constant [3 x i8] c\"rb\\00\"\n";
    os << "@__tamarin_mode_wb = private unnamed_addr constant [3 x i8] c\"wb\\00\"\n";
    os << "@__tamarin_mode_ab = private unnamed_addr constant [3 x i8] c\"ab\\00\"\n";
    os << "@__tamarin_input_buf = internal global [4096 x i8] zeroinitializer\n";
    os << "@__tamarin_bench_start = internal global i64 0\n";
    os << "@__tamarin_bench_freq = internal global i64 0\n\n";

    if (targetTriple_.isWindows()) {
        os << "define private void @__tamarin_benchmark_start() {\n";
        os << "entry:\n";
        os << "  %call_freq = call i32 @QueryPerformanceFrequency(ptr @__tamarin_bench_freq)\n";
        os << "  %freq = load i64, ptr @__tamarin_bench_freq, align 8\n";
        os << "  %freq_ok = icmp sgt i64 %freq, 0\n";
        os << "  br i1 %freq_ok, label %take_start, label %timer_err\n";
        os << "take_start:\n";
        os << "  %call_cnt = call i32 @QueryPerformanceCounter(ptr @__tamarin_bench_start)\n";
        os << "  ret void\n";
        os << "timer_err:\n";
        os << "  call void @exit(i32 1)\n";
        os << "  unreachable\n";
        os << "}\n\n";

        os << "define private double @__tamarin_benchmark_elapsed_ms() {\n";
        os << "entry:\n";
        os << "  %end = alloca i64, align 8\n";
        os << "  %call_cnt = call i32 @QueryPerformanceCounter(ptr %end)\n";
        os << "  %t0 = load i64, ptr @__tamarin_bench_start, align 8\n";
        os << "  %t1 = load i64, ptr %end, align 8\n";
        os << "  %freq = load i64, ptr @__tamarin_bench_freq, align 8\n";
        os << "  %freq_ok = icmp sgt i64 %freq, 0\n";
        os << "  br i1 %freq_ok, label %calc, label %timer_err\n";
        os << "calc:\n";
        os << "  %diff = sub i64 %t1, %t0\n";
        os << "  %diff_f = sitofp i64 %diff to double\n";
        os << "  %freq_f = sitofp i64 %freq to double\n";
        os << "  %diff_ms = fmul double %diff_f, 1000.0\n";
        os << "  %ms = fdiv double %diff_ms, %freq_f\n";
        os << "  ret double %ms\n";
        os << "timer_err:\n";
        os << "  call void @exit(i32 1)\n";
        os << "  unreachable\n";
        os << "}\n\n";
    } else {
        int clockId = targetTriple_.isMacOS() ? 6 : 1;
        os << "define private void @__tamarin_benchmark_start() {\n";
        os << "entry:\n";
        os << "  %ts = alloca { i64, i64 }, align 8\n";
        os << "  %call_cnt = call i32 @clock_gettime(i32 " << clockId << ", ptr %ts)\n";
        os << "  %cnt_ok = icmp eq i32 %call_cnt, 0\n";
        os << "  br i1 %cnt_ok, label %read_time, label %time_err\n";
        os << "time_err:\n";
        os << "  call void @exit(i32 1)\n";
        os << "  unreachable\n";
        os << "read_time:\n";
        os << "  %sec = load i64, ptr %ts, align 8\n";
        os << "  %p_nsec = getelementptr inbounds { i64, i64 }, ptr %ts, i32 0, i32 1\n";
        os << "  %nsec = load i64, ptr %p_nsec, align 8\n";
        os << "  %sec_ns = mul i64 %sec, 1000000000\n";
        os << "  %total_ns = add i64 %sec_ns, %nsec\n";
        os << "  store i64 %total_ns, ptr @__tamarin_bench_start, align 8\n";
        os << "  ret void\n";
        os << "}\n\n";

        os << "define private double @__tamarin_benchmark_elapsed_ms() {\n";
        os << "entry:\n";
        os << "  %ts = alloca { i64, i64 }, align 8\n";
        os << "  %call_cnt = call i32 @clock_gettime(i32 " << clockId << ", ptr %ts)\n";
        os << "  %cnt_ok = icmp eq i32 %call_cnt, 0\n";
        os << "  br i1 %cnt_ok, label %read_elapsed, label %elapsed_err\n";
        os << "elapsed_err:\n";
        os << "  call void @exit(i32 1)\n";
        os << "  unreachable\n";
        os << "read_elapsed:\n";
        os << "  %sec = load i64, ptr %ts, align 8\n";
        os << "  %p_nsec = getelementptr inbounds { i64, i64 }, ptr %ts, i32 0, i32 1\n";
        os << "  %nsec = load i64, ptr %p_nsec, align 8\n";
        os << "  %sec_ns = mul i64 %sec, 1000000000\n";
        os << "  %total_ns = add i64 %sec_ns, %nsec\n";
        os << "  %t0 = load i64, ptr @__tamarin_bench_start, align 8\n";
        os << "  %diff_ns = sub i64 %total_ns, %t0\n";
        os << "  %diff_f = sitofp i64 %diff_ns to double\n";
        os << "  %ms = fdiv double %diff_f, 1000000.0\n";
        os << "  ret double %ms\n";
        os << "}\n\n";
    }

    os << "define private i64 @__tamarin_f64_to_bits(double %d) {\n";
    os << "entry:\n";
    os << "  %bits = bitcast double %d to i64\n";
    os << "  ret i64 %bits\n";
    os << "}\n\n";

    os << "define private i32 @__tamarin_ctz32(i32 %x) {\n";
    os << "entry:\n";
    os << "  %r = call i32 @llvm.cttz.i32(i32 %x, i1 false)\n";
    os << "  ret i32 %r\n";
    os << "}\n\n";

    os << "define private i32 @__tamarin_ctz64(i64 %x) {\n";
    os << "entry:\n";
    os << "  %r = call i64 @llvm.cttz.i64(i64 %x, i1 false)\n";
    os << "  %t = trunc i64 %r to i32\n";
    os << "  ret i32 %t\n";
    os << "}\n\n";

    os << "define private i32 @__tamarin_clz32(i32 %x) {\n";
    os << "entry:\n";
    os << "  %r = call i32 @llvm.ctlz.i32(i32 %x, i1 false)\n";
    os << "  ret i32 %r\n";
    os << "}\n\n";

    os << "define private i32 @__tamarin_clz64(i64 %x) {\n";
    os << "entry:\n";
    os << "  %r = call i64 @llvm.ctlz.i64(i64 %x, i1 false)\n";
    os << "  %t = trunc i64 %r to i32\n";
    os << "  ret i32 %t\n";
    os << "}\n\n";

    os << "define private i32 @__tamarin_popcount32(i32 %x) {\n";
    os << "entry:\n";
    os << "  %r = call i32 @llvm.ctpop.i32(i32 %x)\n";
    os << "  ret i32 %r\n";
    os << "}\n\n";

    os << "define private i32 @__tamarin_popcount64(i64 %x) {\n";
    os << "entry:\n";
    os << "  %r = call i64 @llvm.ctpop.i64(i64 %x)\n";
    os << "  %t = trunc i64 %r to i32\n";
    os << "  ret i32 %t\n";
    os << "}\n\n";

    os << "define private i32 @__tamarin_bitrev32(i32 %x) {\n";
    os << "entry:\n";
    os << "  %r = call i32 @llvm.bitreverse.i32(i32 %x)\n";
    os << "  ret i32 %r\n";
    os << "}\n\n";

    os << "define private i64 @__tamarin_bitrev64(i64 %x) {\n";
    os << "entry:\n";
    os << "  %r = call i64 @llvm.bitreverse.i64(i64 %x)\n";
    os << "  ret i64 %r\n";
    os << "}\n\n";

    os << "define private i32 @__tamarin_bswap32(i32 %x) {\n";
    os << "entry:\n";
    os << "  %r = call i32 @llvm.bswap.i32(i32 %x)\n";
    os << "  ret i32 %r\n";
    os << "}\n\n";

    os << "define private i64 @__tamarin_bswap64(i64 %x) {\n";
    os << "entry:\n";
    os << "  %r = call i64 @llvm.bswap.i64(i64 %x)\n";
    os << "  ret i64 %r\n";
    os << "}\n\n";

    os << "define private i32 @__tamarin_hash32(i32 %x) {\n";
    os << "entry:\n";
    os << "  %s1 = lshr i32 %x, 16\n";
    os << "  %h1 = xor i32 %x, %s1\n";
    os << "  %m1 = mul i32 %h1, -2048144789\n";
    os << "  %s2 = lshr i32 %m1, 13\n";
    os << "  %h2 = xor i32 %m1, %s2\n";
    os << "  %m2 = mul i32 %h2, -1028477387\n";
    os << "  %s3 = lshr i32 %m2, 16\n";
    os << "  %h3 = xor i32 %m2, %s3\n";
    os << "  ret i32 %h3\n";
    os << "}\n\n";

    os << "define private i32 @__tamarin_hash64(i64 %x) {\n";
    os << "entry:\n";
    os << "  %s1 = lshr i64 %x, 30\n";
    os << "  %h1 = xor i64 %x, %s1\n";
    os << "  %m1 = mul i64 %h1, -4658895280553007463\n";
    os << "  %s2 = lshr i64 %m1, 27\n";
    os << "  %h2 = xor i64 %m1, %s2\n";
    os << "  %m2 = mul i64 %h2, -7723592293117613589\n";
    os << "  %s3 = lshr i64 %m2, 31\n";
    os << "  %h3 = xor i64 %m2, %s3\n";
    os << "  %s4 = lshr i64 %h3, 32\n";
    os << "  %h4 = xor i64 %h3, %s4\n";
    os << "  %t = trunc i64 %h4 to i32\n";
    os << "  ret i32 %t\n";
    os << "}\n\n";

    os << "define private i32 @__tamarin_hash_f32(float %f) {\n";
    os << "entry:\n";
    os << "  %b = bitcast float %f to i32\n";
    os << "  %h = call i32 @__tamarin_hash32(i32 %b)\n";
    os << "  ret i32 %h\n";
    os << "}\n\n";

    os << "define private i32 @__tamarin_hash_f64(double %d) {\n";
    os << "entry:\n";
    os << "  %b = bitcast double %d to i64\n";
    os << "  %h = call i32 @__tamarin_hash64(i64 %b)\n";
    os << "  ret i32 %h\n";
    os << "}\n\n";

    os << "define private i32 @__tamarin_hash_bytes(ptr %p, i64 %len) {\n";
    os << "entry:\n";
    os << "  %is_null = icmp eq ptr %p, null\n";
    os << "  br i1 %is_null, label %ret_zero, label %check_len\n";
    os << "ret_zero:\n";
    os << "  ret i32 0\n";
    os << "check_len:\n";
    os << "  %is_empty = icmp eq i64 %len, 0\n";
    os << "  br i1 %is_empty, label %ret_fnv, label %loop\n";
    os << "ret_fnv:\n";
    os << "  ret i32 -2128831035\n";
    os << "loop:\n";
    os << "  %i = phi i64 [ 0, %check_len ], [ %next_i, %loop ]\n";
    os << "  %h = phi i32 [ -2128831035, %check_len ], [ %h_mul, %loop ]\n";
    os << "  %ptr_elem = getelementptr inbounds i8, ptr %p, i64 %i\n";
    os << "  %b_val = load i8, ptr %ptr_elem, align 1\n";
    os << "  %b_i32 = zext i8 %b_val to i32\n";
    os << "  %h_xor = xor i32 %h, %b_i32\n";
    os << "  %h_mul = mul i32 %h_xor, 16777619\n";
    os << "  %next_i = add i64 %i, 1\n";
    os << "  %done = icmp eq i64 %next_i, %len\n";
    os << "  br i1 %done, label %exit, label %loop\n";
    os << "exit:\n";
    os << "  ret i32 %h_mul\n";
    os << "}\n\n";

    os << "define private i32 @__tamarin_hash_view({ ptr, i64 } %view) {\n";
    os << "entry:\n";
    os << "  %p = extractvalue { ptr, i64 } %view, 0\n";
    os << "  %len = extractvalue { ptr, i64 } %view, 1\n";
    os << "  %h = call i32 @__tamarin_hash_bytes(ptr %p, i64 %len)\n";
    os << "  ret i32 %h\n";
    os << "}\n\n";

    os << "define private float @__tamarin_sqrtf(float %x) alwaysinline mustprogress nounwind {\n";
    os << "entry:\n";
    os << "  %r = call " << (fastMath_ ? "fast " : "") << "float @llvm.sqrt.f32(float %x)\n";
    os << "  ret float %r\n";
    os << "}\n\n";

    os << "define private double @__tamarin_sqrt(double %x) alwaysinline mustprogress nounwind {\n";
    os << "entry:\n";
    os << "  %r = call " << (fastMath_ ? "fast " : "") << "double @llvm.sqrt.f64(double %x)\n";
    os << "  ret double %r\n";
    os << "}\n\n";

    os << "define private void @__tamarin_bounds_error() cold noreturn nounwind {\n";
    os << "entry:\n";
    os << "  %call = call i32 @__tamarin_raw_write(i32 2, ptr @__tamarin_str_bounds_err, i32 43)\n";
    os << "  call void @exit(i32 1)\n";
    os << "  unreachable\n";
    os << "}\n\n";

    os << "define private void @__tamarin_div_error() cold noreturn nounwind {\n";
    os << "entry:\n";
    os << "  %call = call i32 @__tamarin_raw_write(i32 2, ptr @__tamarin_str_div_err, i32 47)\n";
    os << "  call void @exit(i32 1)\n";
    os << "  unreachable\n";
    os << "}\n\n";

    os << "define private void @__tamarin_alloc_error() cold noreturn nounwind {\n";
    os << "entry:\n";
    os << "  %call = call i32 @__tamarin_raw_write(i32 2, ptr @__tamarin_str_alloc_err, i32 41)\n";
    os << "  call void @exit(i32 1)\n";
    os << "  unreachable\n";
    os << "}\n\n";

    os << "define private void @__tamarin_null_error() cold noreturn nounwind {\n";
    os << "entry:\n";
    os << "  %call = call i32 @__tamarin_raw_write(i32 2, ptr @__tamarin_str_null_err, i32 42)\n";
    os << "  call void @exit(i32 1)\n";
    os << "  unreachable\n";
    os << "}\n\n";

    // Unified low-level write sink for stdout with 64-bit length loop and partial write handling
    os << "define private void @__tamarin_write_stdout(ptr %buf, i64 %len) {\n";
    os << "entry:\n";
    os << "  %p_null = icmp eq ptr %buf, null\n";
    os << "  %len_nonpos = icmp sle i64 %len, 0\n";
    os << "  %skip = or i1 %p_null, %len_nonpos\n";
    os << "  br i1 %skip, label %done, label %loop\n";
    os << "loop:\n";
    os << "  %cur_ptr = phi ptr [ %buf, %entry ], [ %next_ptr, %step ]\n";
    os << "  %remaining = phi i64 [ %len, %entry ], [ %next_rem, %step ]\n";
    os << "  %limit = icmp slt i64 %remaining, 65536\n";
    os << "  %chunk = select i1 %limit, i64 %remaining, i64 65536\n";
    os << "  %chunk_i32 = trunc i64 %chunk to i32\n";
    os << "  %written = call i32 @__tamarin_raw_write(i32 1, ptr %cur_ptr, i32 %chunk_i32)\n";
    os << "  %progress = icmp sgt i32 %written, 0\n";
    os << "  br i1 %progress, label %step, label %done\n";
    os << "step:\n";
    os << "  %w_i64 = sext i32 %written to i64\n";
    os << "  %next_rem = sub i64 %remaining, %w_i64\n";
    os << "  %next_ptr = getelementptr inbounds i8, ptr %cur_ptr, i64 %w_i64\n";
    os << "  %finished = icmp sle i64 %next_rem, 0\n";
    os << "  br i1 %finished, label %done, label %loop\n";
    os << "done:\n";
    os << "  ret void\n";
    os << "}\n\n";

    os << "define private void @__tamarin_println_void() {\n";
    os << "entry:\n";
    os << "  call void @__tamarin_write_stdout(ptr @__tamarin_nl, i64 1)\n";
    os << "  ret void\n";
    os << "}\n\n";

    os << "define private void @__tamarin_print_str({ ptr, i64 } %s) {\n";
    os << "entry:\n";
    os << "  %ptr = extractvalue { ptr, i64 } %s, 0\n";
    os << "  %len = extractvalue { ptr, i64 } %s, 1\n";
    os << "  call void @__tamarin_write_stdout(ptr %ptr, i64 %len)\n";
    os << "  ret void\n";
    os << "}\n\n";

    os << "define private void @__tamarin_println_str({ ptr, i64 } %s) {\n";
    os << "entry:\n";
    os << "  call void @__tamarin_print_str({ ptr, i64 } %s)\n";
    os << "  call void @__tamarin_println_void()\n";
    os << "  ret void\n";
    os << "}\n\n";

    os << "define private void @__tamarin_print_int(i32 %n) {\n";
    os << "entry:\n";
    os << "  %buf = alloca [32 x i8], align 1\n";
    os << "  %w = call i32 (ptr, i64, ptr, ...) @snprintf(ptr %buf, i64 32, ptr @__tamarin_fmt_int, i32 %n)\n";
    os << "  %w_pos = icmp sgt i32 %w, 0\n";
    os << "  %len_i32 = select i1 %w_pos, i32 %w, i32 0\n";
    os << "  %len_i64 = sext i32 %len_i32 to i64\n";
    os << "  call void @__tamarin_write_stdout(ptr %buf, i64 %len_i64)\n";
    os << "  ret void\n";
    os << "}\n\n";

    os << "define private void @__tamarin_println_int(i32 %n) {\n";
    os << "entry:\n";
    os << "  call void @__tamarin_print_int(i32 %n)\n";
    os << "  call void @__tamarin_println_void()\n";
    os << "  ret void\n";
    os << "}\n\n";

    os << "define private void @__tamarin_print_i64(i64 %n) {\n";
    os << "entry:\n";
    os << "  %buf = alloca [32 x i8], align 1\n";
    os << "  %w = call i32 (ptr, i64, ptr, ...) @snprintf(ptr %buf, i64 32, ptr @__tamarin_fmt_i64, i64 %n)\n";
    os << "  %w_pos = icmp sgt i32 %w, 0\n";
    os << "  %len_i32 = select i1 %w_pos, i32 %w, i32 0\n";
    os << "  %len_i64 = sext i32 %len_i32 to i64\n";
    os << "  call void @__tamarin_write_stdout(ptr %buf, i64 %len_i64)\n";
    os << "  ret void\n";
    os << "}\n\n";

    os << "define private void @__tamarin_println_i64(i64 %n) {\n";
    os << "entry:\n";
    os << "  call void @__tamarin_print_i64(i64 %n)\n";
    os << "  call void @__tamarin_println_void()\n";
    os << "  ret void\n";
    os << "}\n\n";

    os << "define private void @__tamarin_print_float(double %f) {\n";
    os << "entry:\n";
    os << "  %buf = alloca [64 x i8], align 1\n";
    os << "  %w = call i32 (ptr, i64, ptr, ...) @snprintf(ptr %buf, i64 64, ptr @__tamarin_fmt_float, double %f)\n";
    os << "  %w_pos = icmp sgt i32 %w, 0\n";
    os << "  %len_i32 = select i1 %w_pos, i32 %w, i32 0\n";
    os << "  %len_i64 = sext i32 %len_i32 to i64\n";
    os << "  call void @__tamarin_write_stdout(ptr %buf, i64 %len_i64)\n";
    os << "  ret void\n";
    os << "}\n\n";

    os << "define private void @__tamarin_println_float(double %f) {\n";
    os << "entry:\n";
    os << "  call void @__tamarin_print_float(double %f)\n";
    os << "  call void @__tamarin_println_void()\n";
    os << "  ret void\n";
    os << "}\n\n";

    os << "define private void @__tamarin_print_bool(i1 %b) {\n";
    os << "entry:\n";
    os << "  %str = select i1 %b, ptr @__tamarin_str_true, ptr @__tamarin_str_false\n";
    os << "  %len = select i1 %b, i64 4, i64 5\n";
    os << "  call void @__tamarin_write_stdout(ptr %str, i64 %len)\n";
    os << "  ret void\n";
    os << "}\n\n";

    os << "define private void @__tamarin_println_bool(i1 %b) {\n";
    os << "entry:\n";
    os << "  call void @__tamarin_print_bool(i1 %b)\n";
    os << "  call void @__tamarin_println_void()\n";
    os << "  ret void\n";
    os << "}\n\n";

    os << "define private void @__tamarin_print_cstr(ptr %s) {\n";
    os << "entry:\n";
    os << "  %is_null = icmp eq ptr %s, null\n";
    os << "  br i1 %is_null, label %done, label %len_loop\n";
    os << "len_loop:\n";
    os << "  %idx = phi i64 [ 0, %entry ], [ %next_idx, %len_step ]\n";
    os << "  %p = getelementptr inbounds i8, ptr %s, i64 %idx\n";
    os << "  %ch = load i8, ptr %p, align 1\n";
    os << "  %is_end = icmp eq i8 %ch, 0\n";
    os << "  br i1 %is_end, label %write, label %len_step\n";
    os << "len_step:\n";
    os << "  %next_idx = add i64 %idx, 1\n";
    os << "  br label %len_loop\n";
    os << "write:\n";
    os << "  call void @__tamarin_write_stdout(ptr %s, i64 %idx)\n";
    os << "  br label %done\n";
    os << "done:\n";
    os << "  ret void\n";
    os << "}\n\n";

    os << "define private void @__tamarin_println_cstr(ptr %s) {\n";
    os << "entry:\n";
    os << "  call void @__tamarin_print_cstr(ptr %s)\n";
    os << "  call void @__tamarin_println_void()\n";
    os << "  ret void\n";
    os << "}\n\n";

    // Convert bounded view to NUL-terminated C string; allow trailing NUL padding, reject embedded NULs.
    os << "define private ptr @__tamarin_view_to_cstr({ ptr, i64 } %view) {\n";
    os << "entry:\n";
    os << "  %p = extractvalue { ptr, i64 } %view, 0\n";
    os << "  %len = extractvalue { ptr, i64 } %view, 1\n";
    os << "  %p_null = icmp eq ptr %p, null\n";
    os << "  %len_neg = icmp slt i64 %len, 0\n";
    os << "  %len_zero = icmp eq i64 %len, 0\n";
    os << "  %bad_len = or i1 %len_neg, %len_zero\n";
    os << "  %bad_in = or i1 %p_null, %bad_len\n";
    os << "  %too_big = icmp ugt i64 %len, 65536\n";
    os << "  %fail_initial = or i1 %bad_in, %too_big\n";
    os << "  br i1 %fail_initial, label %ret_null, label %alloc\n";
    os << "alloc:\n";
    os << "  %alloc_size = add i64 %len, 1\n";
    os << "  %mem = call ptr @malloc(i64 %alloc_size)\n";
    os << "  %mem_null = icmp eq ptr %mem, null\n";
    os << "  br i1 %mem_null, label %ret_null, label %loop_init\n";
    os << "loop_init:\n";
    os << "  br label %check_loop\n";
    os << "check_loop:\n";
    os << "  %i = phi i64 [ 0, %loop_init ], [ %i_next, %store_byte ]\n";
    os << "  %is_done = icmp eq i64 %i, %len\n";
    os << "  br i1 %is_done, label %finish, label %loop_body\n";
    os << "loop_body:\n";
    os << "  %src_ptr = getelementptr inbounds i8, ptr %p, i64 %i\n";
    os << "  %b = load i8, ptr %src_ptr, align 1\n";
    os << "  %is_null_byte = icmp eq i8 %b, 0\n";
    os << "  br i1 %is_null_byte, label %found_nul, label %store_byte\n";
    os << "store_byte:\n";
    os << "  %dst_ptr = getelementptr inbounds i8, ptr %mem, i64 %i\n";
    os << "  store i8 %b, ptr %dst_ptr, align 1\n";
    os << "  %i_next = add i64 %i, 1\n";
    os << "  br label %check_loop\n";
    os << "found_nul:\n";
    os << "  %leading_nul = icmp eq i64 %i, 0\n";
    os << "  br i1 %leading_nul, label %fail_embedded_null, label %nul_term_and_check\n";
    os << "nul_term_and_check:\n";
    os << "  %nul_term_ptr = getelementptr inbounds i8, ptr %mem, i64 %i\n";
    os << "  store i8 0, ptr %nul_term_ptr, align 1\n";
    os << "  %j_start = add i64 %i, 1\n";
    os << "  br label %check_trailing_nul\n";
    os << "check_trailing_nul:\n";
    os << "  %j = phi i64 [ %j_start, %nul_term_and_check ], [ %j_next, %trailing_step ]\n";
    os << "  %j_done = icmp eq i64 %j, %len\n";
    os << "  br i1 %j_done, label %ret_mem, label %trailing_body\n";
    os << "trailing_body:\n";
    os << "  %tr_ptr = getelementptr inbounds i8, ptr %p, i64 %j\n";
    os << "  %tr_b = load i8, ptr %tr_ptr, align 1\n";
    os << "  %tr_is_nul = icmp eq i8 %tr_b, 0\n";
    os << "  br i1 %tr_is_nul, label %trailing_step, label %fail_embedded_null\n";
    os << "trailing_step:\n";
    os << "  %j_next = add i64 %j, 1\n";
    os << "  br label %check_trailing_nul\n";
    os << "fail_embedded_null:\n";
    os << "  call void @free(ptr %mem)\n";
    os << "  br label %ret_null\n";
    os << "finish:\n";
    os << "  %term_ptr = getelementptr inbounds i8, ptr %mem, i64 %len\n";
    os << "  store i8 0, ptr %term_ptr, align 1\n";
    os << "  br label %ret_mem\n";
    os << "ret_mem:\n";
    os << "  ret ptr %mem\n";
    os << "ret_null:\n";
    os << "  ret ptr null\n";
    os << "}\n\n";

    // Safe caller-owned input with truncation discard semantics
    os << "define private i32 @__tamarin_get_input_buf({ ptr, i64 } %buf, i32 %maxBytes) {\n";
    os << "entry:\n";
    os << "  %b_ptr = extractvalue { ptr, i64 } %buf, 0\n";
    os << "  %b_len = extractvalue { ptr, i64 } %buf, 1\n";
    os << "  %b_null = icmp eq ptr %b_ptr, null\n";
    os << "  br i1 %b_null, label %ret_zero, label %check_cap\n";
    os << "check_cap:\n";
    os << "  %mb_i64 = sext i32 %maxBytes to i64\n";
    os << "  %limit = icmp slt i64 %mb_i64, %b_len\n";
    os << "  %cap = select i1 %limit, i64 %mb_i64, i64 %b_len\n";
    os << "  %has_cap = icmp sgt i64 %cap, 1\n";
    os << "  br i1 %has_cap, label %setup, label %no_cap\n";
    os << "no_cap:\n";
    os << "  %cap_is_one = icmp eq i64 %cap, 1\n";
    os << "  br i1 %cap_is_one, label %check_cap1, label %ret_zero\n";
    os << "check_cap1:\n";
    os << "  %c1_ch = call i32 @getchar()\n";
    os << "  %c1_eof = icmp eq i32 %c1_ch, -1\n";
    os << "  br i1 %c1_eof, label %c1_ret_eof, label %c1_check_nl\n";
    os << "c1_check_nl:\n";
    os << "  %c1_nl = icmp eq i32 %c1_ch, 10\n";
    os << "  br i1 %c1_nl, label %c1_ret_zero, label %c1_check_cr\n";
    os << "c1_check_cr:\n";
    os << "  %c1_cr = icmp eq i32 %c1_ch, 13\n";
    os << "  br i1 %c1_cr, label %c1_handle_cr, label %c1_discard\n";
    os << "c1_handle_cr:\n";
    os << "  %c1_ch2 = call i32 @getchar()\n";
    os << "  %c1_nl2 = icmp eq i32 %c1_ch2, 10\n";
    os << "  br i1 %c1_nl2, label %c1_ret_zero, label %c1_discard_with_ch2\n";
    os << "c1_discard_with_ch2:\n";
    os << "  %c1_d2_eof = icmp eq i32 %c1_ch2, -1\n";
    os << "  %c1_d2_nl = icmp eq i32 %c1_ch2, 10\n";
    os << "  %c1_d2_done = or i1 %c1_d2_eof, %c1_d2_nl\n";
    os << "  br i1 %c1_d2_done, label %c1_ret_trunc, label %c1_discard\n";
    os << "c1_discard:\n";
    os << "  %d1 = call i32 @getchar()\n";
    os << "  %d1_eof = icmp eq i32 %d1, -1\n";
    os << "  %d1_nl = icmp eq i32 %d1, 10\n";
    os << "  %d1_done = or i1 %d1_eof, %d1_nl\n";
    os << "  br i1 %d1_done, label %c1_ret_trunc, label %c1_discard\n";
    os << "c1_ret_eof:\n";
    os << "  store i8 0, ptr %b_ptr\n";
    os << "  ret i32 -1\n";
    os << "c1_ret_zero:\n";
    os << "  store i8 0, ptr %b_ptr\n";
    os << "  ret i32 0\n";
    os << "c1_ret_trunc:\n";
    os << "  store i8 0, ptr %b_ptr\n";
    os << "  ret i32 -2\n";
    os << "ret_zero:\n";
    os << "  ret i32 0\n";
    os << "setup:\n";
    os << "  %max_chars = sub i64 %cap, 1\n";
    os << "  br label %loop\n";
    os << "loop:\n";
    os << "  %stored = phi i64 [ 0, %setup ], [ %next_stored, %normal_char ], [ %eff_stored, %set_cr ]\n";
    os << "  %pending_cr = phi i1 [ 0, %setup ], [ 0, %normal_char ], [ 1, %set_cr ]\n";
    os << "  %ch = call i32 @getchar()\n";
    os << "  br i1 %pending_cr, label %check_cr_target, label %handle_ch\n";
    os << "check_cr_target:\n";
    os << "  %is_crlf = icmp eq i32 %ch, 10\n";
    os << "  br i1 %is_crlf, label %crlf_end, label %not_crlf\n";
    os << "crlf_end:\n";
    os << "  %term_crlf = getelementptr inbounds i8, ptr %b_ptr, i64 %stored\n";
    os << "  store i8 0, ptr %term_crlf\n";
    os << "  %crlf_len = trunc i64 %stored to i32\n";
    os << "  ret i32 %crlf_len\n";
    os << "not_crlf:\n";
    os << "  %can_store_cr = icmp slt i64 %stored, %max_chars\n";
    os << "  br i1 %can_store_cr, label %consume_pending_cr, label %discard_line_from_cr\n";
    os << "consume_pending_cr:\n";
    os << "  %slot_cr = getelementptr inbounds i8, ptr %b_ptr, i64 %stored\n";
    os << "  store i8 13, ptr %slot_cr\n";
    os << "  %stored_cr = add i64 %stored, 1\n";
    os << "  br label %handle_ch\n";
    os << "handle_ch:\n";
    os << "  %eff_stored = phi i64 [ %stored, %loop ], [ %stored_cr, %consume_pending_cr ]\n";
    os << "  %is_eof = icmp eq i32 %ch, -1\n";
    os << "  br i1 %is_eof, label %handle_eof, label %check_nl\n";
    os << "handle_eof:\n";
    os << "  %is_empty = icmp eq i64 %eff_stored, 0\n";
    os << "  br i1 %is_empty, label %ret_eof, label %normal_end\n";
    os << "check_nl:\n";
    os << "  %is_nl = icmp eq i32 %ch, 10\n";
    os << "  br i1 %is_nl, label %normal_end, label %check_cr\n";
    os << "check_cr:\n";
    os << "  %is_cr = icmp eq i32 %ch, 13\n";
    os << "  br i1 %is_cr, label %set_cr, label %check_store\n";
    os << "set_cr:\n";
    os << "  br label %loop\n";
    os << "check_store:\n";
    os << "  %can_store = icmp slt i64 %eff_stored, %max_chars\n";
    os << "  br i1 %can_store, label %normal_char, label %discard_line\n";
    os << "normal_char:\n";
    os << "  %trunc_ch = trunc i32 %ch to i8\n";
    os << "  %slot_ch = getelementptr inbounds i8, ptr %b_ptr, i64 %eff_stored\n";
    os << "  store i8 %trunc_ch, ptr %slot_ch\n";
    os << "  %next_stored = add i64 %eff_stored, 1\n";
    os << "  br label %loop\n";
    os << "discard_line_from_cr:\n";
    os << "  %dcr_eof = icmp eq i32 %ch, -1\n";
    os << "  %dcr_nl = icmp eq i32 %ch, 10\n";
    os << "  %dcr_done = or i1 %dcr_eof, %dcr_nl\n";
    os << "  br i1 %dcr_done, label %ret_trunc_cr, label %discard_loop_cr\n";
    os << "discard_loop_cr:\n";
    os << "  %dcr_ch = call i32 @getchar()\n";
    os << "  %dcr_is_eof = icmp eq i32 %dcr_ch, -1\n";
    os << "  %dcr_is_nl = icmp eq i32 %dcr_ch, 10\n";
    os << "  %dcr_is_done = or i1 %dcr_is_eof, %dcr_is_nl\n";
    os << "  br i1 %dcr_is_done, label %ret_trunc_cr, label %discard_loop_cr\n";
    os << "ret_trunc_cr:\n";
    os << "  %term_cr = getelementptr inbounds i8, ptr %b_ptr, i64 %stored\n";
    os << "  store i8 0, ptr %term_cr\n";
    os << "  ret i32 -2\n";
    os << "discard_line:\n";
    os << "  %d_eof = icmp eq i32 %ch, -1\n";
    os << "  %d_nl = icmp eq i32 %ch, 10\n";
    os << "  %already_done = or i1 %d_eof, %d_nl\n";
    os << "  br i1 %already_done, label %ret_trunc, label %discard_loop\n";
    os << "discard_loop:\n";
    os << "  %d_ch = call i32 @getchar()\n";
    os << "  %d_is_eof = icmp eq i32 %d_ch, -1\n";
    os << "  %d_is_nl = icmp eq i32 %d_ch, 10\n";
    os << "  %d_is_done = or i1 %d_is_eof, %d_is_nl\n";
    os << "  br i1 %d_is_done, label %ret_trunc, label %discard_loop\n";
    os << "normal_end:\n";
    os << "  %end_len = phi i64 [ %eff_stored, %handle_eof ], [ %eff_stored, %check_nl ]\n";
    os << "  %term_ptr = getelementptr inbounds i8, ptr %b_ptr, i64 %end_len\n";
    os << "  store i8 0, ptr %term_ptr\n";
    os << "  %end_i32 = trunc i64 %end_len to i32\n";
    os << "  ret i32 %end_i32\n";
    os << "ret_eof:\n";
    os << "  store i8 0, ptr %b_ptr\n";
    os << "  ret i32 -1\n";
    os << "ret_trunc:\n";
    os << "  %trunc_term = getelementptr inbounds i8, ptr %b_ptr, i64 %eff_stored\n";
    os << "  store i8 0, ptr %trunc_term\n";
    os << "  ret i32 -2\n";
    os << "}\n\n";

    // Legacy getInput() returning temporary view into shared static storage
    os << "define private { ptr, i64 } @__tamarin_get_input() {\n";
    os << "entry:\n";
    os << "  %p0 = getelementptr inbounds [4096 x i8], ptr @__tamarin_input_buf, i64 0, i64 0\n";
    os << "  %v0 = insertvalue { ptr, i64 } undef, ptr %p0, 0\n";
    os << "  %buf_view = insertvalue { ptr, i64 } %v0, i64 4096, 1\n";
    os << "  %n = call i32 @__tamarin_get_input_buf({ ptr, i64 } %buf_view, i32 4096)\n";
    os << "  %is_neg = icmp slt i32 %n, 0\n";
    os << "  %valid_len = select i1 %is_neg, i32 0, i32 %n\n";
    os << "  %len_i64 = sext i32 %valid_len to i64\n";
    os << "  %res = insertvalue { ptr, i64 } %v0, i64 %len_i64, 1\n";
    os << "  ret { ptr, i64 } %res\n";
    os << "}\n\n";

    // File operations with safe CRT bounded view conversion
    os << "define private i64 @__tamarin_file_open({ ptr, i64 } %path, { ptr, i64 } %mode) {\n";
    os << "entry:\n";
    os << "  %p_cstr = call ptr @__tamarin_view_to_cstr({ ptr, i64 } %path)\n";
    os << "  %p_bad = icmp eq ptr %p_cstr, null\n";
    os << "  br i1 %p_bad, label %fail_path, label %check_mode\n";
    os << "check_mode:\n";
    os << "  %m_cstr = call ptr @__tamarin_view_to_cstr({ ptr, i64 } %mode)\n";
    os << "  %m_bad = icmp eq ptr %m_cstr, null\n";
    os << "  br i1 %m_bad, label %fail_mode, label %do_open\n";
    os << "do_open:\n";
    os << "  %fp = call ptr @fopen(ptr %p_cstr, ptr %m_cstr)\n";
    os << "  call void @free(ptr %m_cstr)\n";
    os << "  call void @free(ptr %p_cstr)\n";
    os << "  %handle = ptrtoint ptr %fp to i64\n";
    os << "  ret i64 %handle\n";
    os << "fail_mode:\n";
    os << "  call void @free(ptr %p_cstr)\n";
    os << "  ret i64 0\n";
    os << "fail_path:\n";
    os << "  ret i64 0\n";
    os << "}\n\n";

    os << "define private i32 @__tamarin_file_close(i64 %handle) {\n";
    os << "entry:\n";
    os << "  %is_zero = icmp eq i64 %handle, 0\n";
    os << "  br i1 %is_zero, label %done, label %do_close\n";
    os << "do_close:\n";
    os << "  %fp = inttoptr i64 %handle to ptr\n";
    os << "  %res = call i32 @fclose(ptr %fp)\n";
    os << "  ret i32 %res\n";
    os << "done:\n";
    os << "  ret i32 0\n";
    os << "}\n\n";

    os << "define private i32 @__tamarin_file_read(i64 %handle, { ptr, i64 } %buf, i32 %maxBytes) {\n";
    os << "entry:\n";
    os << "  %is_zero = icmp eq i64 %handle, 0\n";
    os << "  br i1 %is_zero, label %err, label %do_read\n";
    os << "do_read:\n";
    os << "  %fp = inttoptr i64 %handle to ptr\n";
    os << "  %b_ptr = extractvalue { ptr, i64 } %buf, 0\n";
    os << "  %b_len = extractvalue { ptr, i64 } %buf, 1\n";
    os << "  %b_null = icmp eq ptr %b_ptr, null\n";
    os << "  %b_empty = icmp sle i64 %b_len, 0\n";
    os << "  %mb_neg = icmp sle i32 %maxBytes, 0\n";
    os << "  %invalid_buf = or i1 %b_null, %b_empty\n";
    os << "  %no_read = or i1 %invalid_buf, %mb_neg\n";
    os << "  br i1 %no_read, label %read_zero, label %perform_read\n";
    os << "perform_read:\n";
    os << "  %mb_i64 = sext i32 %maxBytes to i64\n";
    os << "  %limit = icmp slt i64 %mb_i64, %b_len\n";
    os << "  %actual = select i1 %limit, i64 %mb_i64, i64 %b_len\n";
    os << "  %n = call i64 @fread(ptr %b_ptr, i64 1, i64 %actual, ptr %fp)\n";
    os << "  %ret = trunc i64 %n to i32\n";
    os << "  ret i32 %ret\n";
    os << "read_zero:\n";
    os << "  ret i32 0\n";
    os << "err:\n";
    os << "  ret i32 -1\n";
    os << "}\n\n";

    os << "define private i32 @__tamarin_file_write(i64 %handle, { ptr, i64 } %text) {\n";
    os << "entry:\n";
    os << "  %is_zero = icmp eq i64 %handle, 0\n";
    os << "  br i1 %is_zero, label %err, label %do_write\n";
    os << "do_write:\n";
    os << "  %fp = inttoptr i64 %handle to ptr\n";
    os << "  %t_ptr = extractvalue { ptr, i64 } %text, 0\n";
    os << "  %t_len = extractvalue { ptr, i64 } %text, 1\n";
    os << "  %t_null = icmp eq ptr %t_ptr, null\n";
    os << "  %t_empty = icmp sle i64 %t_len, 0\n";
    os << "  %no_write = or i1 %t_null, %t_empty\n";
    os << "  br i1 %no_write, label %write_zero, label %perform_write\n";
    os << "perform_write:\n";
    os << "  %n = call i64 @fwrite(ptr %t_ptr, i64 1, i64 %t_len, ptr %fp)\n";
    os << "  %ovf = icmp ugt i64 %n, 2147483647\n";
    os << "  %n_clamp = select i1 %ovf, i64 2147483647, i64 %n\n";
    os << "  %ret = trunc i64 %n_clamp to i32\n";
    os << "  ret i32 %ret\n";
    os << "write_zero:\n";
    os << "  ret i32 0\n";
    os << "err:\n";
    os << "  ret i32 -1\n";
    os << "}\n\n";

    os << "define private void @__tamarin_file_flush(i64 %handle) {\n";
    os << "entry:\n";
    os << "  %is_zero = icmp eq i64 %handle, 0\n";
    os << "  br i1 %is_zero, label %done, label %do_flush\n";
    os << "do_flush:\n";
    os << "  %fp = inttoptr i64 %handle to ptr\n";
    os << "  call i32 @fflush(ptr %fp)\n";
    os << "  ret void\n";
    os << "done:\n";
    os << "  ret void\n";
    os << "}\n\n";

    os << "define private i1 @__tamarin_file_exists({ ptr, i64 } %path) {\n";
    os << "entry:\n";
    os << "  %p_cstr = call ptr @__tamarin_view_to_cstr({ ptr, i64 } %path)\n";
    os << "  %p_bad = icmp eq ptr %p_cstr, null\n";
    os << "  br i1 %p_bad, label %not_found, label %do_check\n";
    os << "do_check:\n";
    os << "  %fp = call ptr @fopen(ptr %p_cstr, ptr @__tamarin_mode_r)\n";
    os << "  call void @free(ptr %p_cstr)\n";
    os << "  %is_null = icmp eq ptr %fp, null\n";
    os << "  br i1 %is_null, label %not_found, label %found\n";
    os << "found:\n";
    os << "  call i32 @fclose(ptr %fp)\n";
    os << "  ret i1 1\n";
    os << "not_found:\n";
    os << "  ret i1 0\n";
    os << "}\n\n";

    os << "define private i32 @__tamarin_file_remove({ ptr, i64 } %path) {\n";
    os << "entry:\n";
    os << "  %p_cstr = call ptr @__tamarin_view_to_cstr({ ptr, i64 } %path)\n";
    os << "  %p_bad = icmp eq ptr %p_cstr, null\n";
    os << "  br i1 %p_bad, label %fail, label %do_remove\n";
    os << "do_remove:\n";
    os << "  %res = call i32 @remove(ptr %p_cstr)\n";
    os << "  call void @free(ptr %p_cstr)\n";
    os << "  ret i32 %res\n";
    os << "fail:\n";
    os << "  ret i32 -1\n";
    os << "}\n\n";

    os << "define private i32 @__tamarin_read_file({ ptr, i64 } %path, { ptr, i64 } %buf, i32 %maxBytes) {\n";
    os << "entry:\n";
    os << "  %p_cstr = call ptr @__tamarin_view_to_cstr({ ptr, i64 } %path)\n";
    os << "  %p_bad = icmp eq ptr %p_cstr, null\n";
    os << "  br i1 %p_bad, label %err, label %open_file\n";
    os << "open_file:\n";
    os << "  %fp = call ptr @fopen(ptr %p_cstr, ptr @__tamarin_mode_rb)\n";
    os << "  call void @free(ptr %p_cstr)\n";
    os << "  %fp_bad = icmp eq ptr %fp, null\n";
    os << "  br i1 %fp_bad, label %err, label %read_data\n";
    os << "read_data:\n";
    os << "  %b_ptr = extractvalue { ptr, i64 } %buf, 0\n";
    os << "  %b_len = extractvalue { ptr, i64 } %buf, 1\n";
    os << "  %b_null = icmp eq ptr %b_ptr, null\n";
    os << "  %b_empty = icmp sle i64 %b_len, 0\n";
    os << "  %mb_neg = icmp sle i32 %maxBytes, 0\n";
    os << "  %invalid_buf = or i1 %b_null, %b_empty\n";
    os << "  %no_read = or i1 %invalid_buf, %mb_neg\n";
    os << "  br i1 %no_read, label %read_zero, label %perform_read\n";
    os << "perform_read:\n";
    os << "  %mb_i64 = sext i32 %maxBytes to i64\n";
    os << "  %limit = icmp slt i64 %mb_i64, %b_len\n";
    os << "  %actual = select i1 %limit, i64 %mb_i64, i64 %b_len\n";
    os << "  %n = call i64 @fread(ptr %b_ptr, i64 1, i64 %actual, ptr %fp)\n";
    os << "  call i32 @fclose(ptr %fp)\n";
    os << "  %ret = trunc i64 %n to i32\n";
    os << "  ret i32 %ret\n";
    os << "read_zero:\n";
    os << "  call i32 @fclose(ptr %fp)\n";
    os << "  ret i32 0\n";
    os << "err:\n";
    os << "  ret i32 -1\n";
    os << "}\n\n";

    os << "define private i32 @__tamarin_write_file({ ptr, i64 } %path, { ptr, i64 } %text) {\n";
    os << "entry:\n";
    os << "  %p_cstr = call ptr @__tamarin_view_to_cstr({ ptr, i64 } %path)\n";
    os << "  %p_bad = icmp eq ptr %p_cstr, null\n";
    os << "  br i1 %p_bad, label %err, label %open_file\n";
    os << "open_file:\n";
    os << "  %fp = call ptr @fopen(ptr %p_cstr, ptr @__tamarin_mode_wb)\n";
    os << "  call void @free(ptr %p_cstr)\n";
    os << "  %fp_bad = icmp eq ptr %fp, null\n";
    os << "  br i1 %fp_bad, label %err, label %write_data\n";
    os << "write_data:\n";
    os << "  %t_ptr = extractvalue { ptr, i64 } %text, 0\n";
    os << "  %t_len = extractvalue { ptr, i64 } %text, 1\n";
    os << "  %t_null = icmp eq ptr %t_ptr, null\n";
    os << "  %t_empty = icmp sle i64 %t_len, 0\n";
    os << "  %no_write = or i1 %t_null, %t_empty\n";
    os << "  br i1 %no_write, label %write_zero, label %perform_write\n";
    os << "perform_write:\n";
    os << "  %n = call i64 @fwrite(ptr %t_ptr, i64 1, i64 %t_len, ptr %fp)\n";
    os << "  call i32 @fclose(ptr %fp)\n";
    os << "  %ovf = icmp ugt i64 %n, 2147483647\n";
    os << "  %n_clamp = select i1 %ovf, i64 2147483647, i64 %n\n";
    os << "  %ret = trunc i64 %n_clamp to i32\n";
    os << "  ret i32 %ret\n";
    os << "write_zero:\n";
    os << "  call i32 @fclose(ptr %fp)\n";
    os << "  ret i32 0\n";
    os << "err:\n";
    os << "  ret i32 -1\n";
    os << "}\n\n";

    os << "define private i32 @__tamarin_append_file({ ptr, i64 } %path, { ptr, i64 } %text) {\n";
    os << "entry:\n";
    os << "  %p_cstr = call ptr @__tamarin_view_to_cstr({ ptr, i64 } %path)\n";
    os << "  %p_bad = icmp eq ptr %p_cstr, null\n";
    os << "  br i1 %p_bad, label %err, label %open_file\n";
    os << "open_file:\n";
    os << "  %fp = call ptr @fopen(ptr %p_cstr, ptr @__tamarin_mode_ab)\n";
    os << "  call void @free(ptr %p_cstr)\n";
    os << "  %fp_bad = icmp eq ptr %fp, null\n";
    os << "  br i1 %fp_bad, label %err, label %append_data\n";
    os << "append_data:\n";
    os << "  %t_ptr = extractvalue { ptr, i64 } %text, 0\n";
    os << "  %t_len = extractvalue { ptr, i64 } %text, 1\n";
    os << "  %t_null = icmp eq ptr %t_ptr, null\n";
    os << "  %t_empty = icmp sle i64 %t_len, 0\n";
    os << "  %no_append = or i1 %t_null, %t_empty\n";
    os << "  br i1 %no_append, label %append_zero, label %perform_append\n";
    os << "perform_append:\n";
    os << "  %n = call i64 @fwrite(ptr %t_ptr, i64 1, i64 %t_len, ptr %fp)\n";
    os << "  call i32 @fclose(ptr %fp)\n";
    os << "  %ovf = icmp ugt i64 %n, 2147483647\n";
    os << "  %n_clamp = select i1 %ovf, i64 2147483647, i64 %n\n";
    os << "  %ret = trunc i64 %n_clamp to i32\n";
    os << "  ret i32 %ret\n";
    os << "append_zero:\n";
    os << "  call i32 @fclose(ptr %fp)\n";
    os << "  ret i32 0\n";
    os << "err:\n";
    os << "  ret i32 -1\n";
    os << "}\n\n";

    // Target page provider forwarding helpers.
    os << "define private ptr @__tamarin_page_reserve(i64 %size) {\n";
    os << "entry:\n";
    os << "  %res = call ptr @__tamarin_runtime_page_reserve(i64 %size)\n";
    os << "  ret ptr %res\n";
    os << "}\n\n";

    os << "define private ptr @__tamarin_page_commit(ptr %base, i64 %offset, i64 %size) {\n";
    os << "entry:\n";
    os << "  %res = call ptr @__tamarin_runtime_page_commit(ptr %base, i64 %offset, i64 %size)\n";
    os << "  ret ptr %res\n";
    os << "}\n\n";

    os << "define private i32 @__tamarin_page_decommit(ptr %base, i64 %offset, i64 %size) {\n";
    os << "entry:\n";
    os << "  %res = call i32 @__tamarin_runtime_page_decommit(ptr %base, i64 %offset, i64 %size)\n";
    os << "  ret i32 %res\n";
    os << "}\n\n";

    os << "define private i32 @__tamarin_page_release(ptr %base) {\n";
    os << "entry:\n";
    os << "  %res = call i32 @__tamarin_runtime_page_release(ptr %base)\n";
    os << "  ret i32 %res\n";
    os << "}\n\n";

    // Region allocator runtime (lazy reserve/commit, LIFO dtor sidecar, optional stats).
    os << "define private i64 @__tamarin_align_up(i64 %val, i64 %align) alwaysinline nounwind {\n";
    os << "entry:\n";
    os << "  %bad_a = icmp ule i64 %align, 1\n";
    os << "  br i1 %bad_a, label %ret_val, label %check_pow2\n";
    os << "check_pow2:\n";
    os << "  %m1 = sub i64 %align, 1\n";
    os << "  %andp = and i64 %align, %m1\n";
    os << "  %is_pow2 = icmp eq i64 %andp, 0\n";
    os << "  br i1 %is_pow2, label %fast_pow2, label %slow_mod\n";
    os << "fast_pow2:\n";
    os << "  %inv = xor i64 %m1, -1\n";
    os << "  %added = add i64 %val, %m1\n";
    os << "  %res_fast = and i64 %added, %inv\n";
    os << "  ret i64 %res_fast\n";
    os << "slow_mod:\n";
    os << "  %sum_m1 = add i64 %val, %m1\n";
    os << "  %rem = urem i64 %sum_m1, %align\n";
    os << "  %res_slow = sub i64 %sum_m1, %rem\n";
    os << "  ret i64 %res_slow\n";
    os << "ret_val:\n";
    os << "  ret i64 %val\n";
    os << "}\n\n";

    os << "define private void @__tamarin_region_oom_error() {\n";
    os << "entry:\n";
    os << "  %call = call i32 @__tamarin_raw_write(i32 2, ptr @__tamarin_str_region_oom, i32 44)\n";
    os << "  call void @exit(i32 1)\n";
    os << "  unreachable\n";
    os << "}\n\n";

    os << "define private void @__tamarin_region_init(ptr %region, i64 %initial_cap) {\n";
    os << "entry:\n";
    os << "  %is_default = icmp eq i64 %initial_cap, 0\n";
    os << "  br i1 %is_default, label %use_default, label %check_custom\n";
    os << "use_default:\n";
    os << "  %def_gran = call i64 @__tamarin_runtime_allocation_granularity()\n";
    os << "  br label %do_init\n";
    os << "check_custom:\n";
    os << "  %cap_pos = icmp sgt i64 %initial_cap, 0\n";
    os << "  %cap_lim = icmp ule i64 %initial_cap, 4611686018427387904\n";
    os << "  %cap_ok = and i1 %cap_pos, %cap_lim\n";
    os << "  br i1 %cap_ok, label %do_init, label %oom\n";
    os << "do_init:\n";
    os << "  %def_cap = phi i64 [ %def_gran, %use_default ], [ %initial_cap, %check_custom ]\n";
    os << "  call void @llvm.memset.p0.i64(ptr %region, i8 0, i64 120, i1 false)\n";
    os << "  %p_def = getelementptr inbounds %__tamarin_region, ptr %region, i32 0, i32 2\n";
    os << "  store i64 %def_cap, ptr %p_def, align 8\n";
    os << "  ret void\n";
    os << "oom:\n";
    os << "  call void @__tamarin_region_oom_error()\n";
    os << "  unreachable\n";
    os << "}\n\n";

    os << "define private ptr @__tamarin_region_alloc(ptr %region, i64 %size, i64 %align) {\n";
    os << "entry:\n";
    os << "  %p_out_res = alloca i64, align 8\n";
    os << "  %p_out_com = alloca i64, align 8\n";
    os << "  %is_1 = icmp eq i64 %align, 1\n";
    os << "  %is_2 = icmp eq i64 %align, 2\n";
    os << "  %is_4 = icmp eq i64 %align, 4\n";
    os << "  %is_8 = icmp eq i64 %align, 8\n";
    os << "  %is_16 = icmp eq i64 %align, 16\n";
    os << "  %is_32 = icmp eq i64 %align, 32\n";
    os << "  %is_64 = icmp eq i64 %align, 64\n";
    os << "  %or_12 = or i1 %is_1, %is_2\n";
    os << "  %or_34 = or i1 %is_4, %is_8\n";
    os << "  %or_1632 = or i1 %is_16, %is_32\n";
    os << "  %or_1234 = or i1 %or_12, %or_34\n";
    os << "  %or_base = or i1 %or_1234, %or_1632\n";
    os << "  %valid_align = or i1 %or_base, %is_64\n";
    os << "  br i1 %valid_align, label %check_size, label %oom\n";
    os << "check_size:\n";
    os << "  %size_pos = icmp sgt i64 %size, 0\n";
    os << "  %size_lim = icmp ule i64 %size, 4611686018427387904\n";
    os << "  %size_valid = and i1 %size_pos, %size_lim\n";
    os << "  br i1 %size_valid, label %check_first_alloc, label %oom\n";
    os << "check_first_alloc:\n";
    os << "  %p_cur = getelementptr inbounds %__tamarin_region, ptr %region, i32 0, i32 1\n";
    os << "  %cur = load ptr, ptr %p_cur, align 8\n";
    os << "  %is_first = icmp eq ptr %cur, null\n";
    os << "  br i1 %is_first, label %lazy_first_alloc, label %check_fit\n";
    os << "lazy_first_alloc:\n";
    os << "  %p_def_cap = getelementptr inbounds %__tamarin_region, ptr %region, i32 0, i32 2\n";
    os << "  %def_cap = load i64, ptr %p_def_cap, align 8\n";
    os << "  %needed_header_and_size = add i64 64, %size\n";
    os << "  %cmp_def = icmp ugt i64 %needed_header_and_size, %def_cap\n";
    os << "  %initial_res_raw = select i1 %cmp_def, i64 %needed_header_and_size, i64 %def_cap\n";
  os << "  %gran = call i64 @__tamarin_runtime_allocation_granularity()\n";
  os << "  %initial_res = call i64 @__tamarin_align_up(i64 %initial_res_raw, i64 %gran)\n";
  os << "  store i64 0, ptr %p_out_res, align 8\n";
  os << "  store i64 0, ptr %p_out_com, align 8\n";
  os << "  %is_small_init = icmp ule i64 %initial_res, %gran\n";
  os << "  br i1 %is_small_init, label %try_small_cache, label %try_chunk_cache\n";
  os << "try_small_cache:\n";
  os << "  %sc_base = call ptr @__tamarin_runtime_rcache_acquire(i64 %initial_res, ptr %p_out_res, ptr %p_out_com)\n";
  os << "  br label %check_first_cached\n";
  os << "try_chunk_cache:\n";
  os << "  %cc_base = call ptr @__tamarin_runtime_chunk_cache_acquire(i64 %initial_res, ptr %p_out_res, ptr %p_out_com)\n";
  os << "  br label %check_first_cached\n";
  os << "check_first_cached:\n";
  os << "  %cached_base = phi ptr [ %sc_base, %try_small_cache ], [ %cc_base, %try_chunk_cache ]\n";
  os << "  %has_cache = icmp ne ptr %cached_base, null\n";
  os << "  br i1 %has_cache, label %cache_hit, label %do_sys_reserve\n";
  os << "cache_hit:\n";
  os << "  %c_res = load i64, ptr %p_out_res, align 8\n";
  os << "  %c_com = load i64, ptr %p_out_com, align 8\n";
  os << "  br label %prepare_first_commit\n";
  os << "do_sys_reserve:\n";
  os << "  %first_base_sys = call ptr @__tamarin_page_reserve(i64 %initial_res)\n";
  os << "  %init_rc_stats_f = load i32, ptr @__tamarin_flag_memory_stats, align 4\n";
  os << "  %init_rc_stats_on = icmp ne i32 %init_rc_stats_f, 0\n";
  os << "  br i1 %init_rc_stats_on, label %init_rc_stats, label %prepare_first_commit\n";
  os << "init_rc_stats:\n";
  os << "  %p_r_rc_init = getelementptr inbounds %__tamarin_region, ptr %region, i32 0, i32 14\n";
  os << "  %cur_rc_init = load i64, ptr %p_r_rc_init, align 8\n";
  os << "  %next_rc_init = add i64 %cur_rc_init, 1\n";
  os << "  store i64 %next_rc_init, ptr %p_r_rc_init, align 8\n";
  os << "  br label %prepare_first_commit\n";
  os << "prepare_first_commit:\n";
  os << "  %first_base = phi ptr [ %cached_base, %cache_hit ], [ %first_base_sys, %do_sys_reserve ], [ %first_base_sys, %init_rc_stats ]\n";
  os << "  %eff_res = phi i64 [ %c_res, %cache_hit ], [ %initial_res, %do_sys_reserve ], [ %initial_res, %init_rc_stats ]\n";
  os << "  %already_com = phi i64 [ %c_com, %cache_hit ], [ 0, %do_sys_reserve ], [ 0, %init_rc_stats ]\n";
  os << "  %fb_null = icmp eq ptr %first_base, null\n";
  os << "  br i1 %fb_null, label %oom, label %calc_first_commit\n";
  os << "calc_first_commit:\n";
  os << "  %page_sz = call i64 @__tamarin_runtime_page_size()\n";
  os << "  %com_round = call i64 @__tamarin_align_up(i64 %needed_header_and_size, i64 %page_sz)\n";
  os << "  %is_large_eff = icmp ugt i64 %eff_res, 65536\n";
  os << "  %init_min = select i1 %is_large_eff, i64 65536, i64 %com_round\n";
  os << "  %cmp_cand = icmp ugt i64 %init_min, %com_round\n";
  os << "  %com_cand = select i1 %cmp_cand, i64 %init_min, i64 %com_round\n";
  os << "  %cmp_com_res = icmp ugt i64 %com_cand, %eff_res\n";
  os << "  %target_commit = select i1 %cmp_com_res, i64 %eff_res, i64 %com_cand\n";
  os << "  %has_enough_com = icmp uge i64 %already_com, %target_commit\n";
  os << "  br i1 %has_enough_com, label %first_alloc_setup_cached, label %do_commit_first\n";
  os << "first_alloc_setup_cached:\n";
  os << "  br label %first_alloc_setup\n";
  os << "do_commit_first:\n";
  os << "  %missing_size = sub i64 %target_commit, %already_com\n";
  os << "  %com_res = call ptr @__tamarin_page_commit(ptr %first_base, i64 %already_com, i64 %missing_size)\n";
  os << "  %com_null = icmp eq ptr %com_res, null\n";
  os << "  br i1 %com_null, label %first_alloc_cleanup, label %first_alloc_setup_committed\n";
  os << "first_alloc_setup_committed:\n";
  os << "  br label %first_alloc_setup\n";
  os << "first_alloc_cleanup:\n";
  os << "  call i32 @__tamarin_page_release(ptr %first_base)\n";
  os << "  br label %oom\n";
  os << "first_alloc_setup:\n";
  os << "  %final_commit = phi i64 [ %already_com, %first_alloc_setup_cached ], [ %target_commit, %first_alloc_setup_committed ]\n";
  os << "  %cmc_inc = phi i64 [ 0, %first_alloc_setup_cached ], [ 1, %first_alloc_setup_committed ]\n";
  os << "  store ptr null, ptr %first_base, align 8\n";
  os << "  %p_fc_res = getelementptr inbounds %__tamarin_region_chunk, ptr %first_base, i32 0, i32 1\n";
  os << "  store i64 %eff_res, ptr %p_fc_res, align 8\n";
  os << "  %p_fc_com = getelementptr inbounds %__tamarin_region_chunk, ptr %first_base, i32 0, i32 2\n";
  os << "  store i64 %final_commit, ptr %p_fc_com, align 8\n";
  os << "  %first_used = add i64 64, %size\n";
  os << "  %p_fc_usd = getelementptr inbounds %__tamarin_region_chunk, ptr %first_base, i32 0, i32 3\n";
  os << "  store i64 %first_used, ptr %p_fc_usd, align 8\n";
  os << "  store ptr %first_base, ptr %region, align 8\n";
  os << "  store ptr %first_base, ptr %p_cur, align 8\n";
  os << "  %first_stats_f = load i32, ptr @__tamarin_flag_memory_stats, align 4\n";
  os << "  %first_stats_on = icmp ne i32 %first_stats_f, 0\n";
  os << "  br i1 %first_stats_on, label %first_alloc_stats, label %first_alloc_ret\n";
  os << "first_alloc_stats:\n";
  os << "  %p_r_res = getelementptr inbounds %__tamarin_region, ptr %region, i32 0, i32 3\n";
  os << "  store i64 %eff_res, ptr %p_r_res, align 8\n";
  os << "  %p_r_com = getelementptr inbounds %__tamarin_region, ptr %region, i32 0, i32 4\n";
  os << "  store i64 %final_commit, ptr %p_r_com, align 8\n";
  os << "  %p_r_usd = getelementptr inbounds %__tamarin_region, ptr %region, i32 0, i32 5\n";
  os << "  store i64 %size, ptr %p_r_usd, align 8\n";
  os << "  %p_r_ac = getelementptr inbounds %__tamarin_region, ptr %region, i32 0, i32 9\n";
  os << "  store i64 1, ptr %p_r_ac, align 8\n";
  os << "  %p_r_cc = getelementptr inbounds %__tamarin_region, ptr %region, i32 0, i32 10\n";
  os << "  store i64 1, ptr %p_r_cc, align 8\n";
  os << "  %p_r_cmc = getelementptr inbounds %__tamarin_region, ptr %region, i32 0, i32 11\n";
  os << "  store i64 %cmc_inc, ptr %p_r_cmc, align 8\n";
  os << "  br label %first_alloc_ret\n";
  os << "first_alloc_ret:\n";
  os << "  %p_first_payload = getelementptr inbounds i8, ptr %first_base, i64 64\n";
  os << "  ret ptr %p_first_payload\n";
    os << "check_fit:\n";
    os << "  %mask = sub i64 %align, 1\n";
    os << "  %inv_mask = xor i64 %mask, -1\n";
    os << "  %p_cur_usd = getelementptr inbounds %__tamarin_region_chunk, ptr %cur, i32 0, i32 3\n";
    os << "  %cur_usd = load i64, ptr %p_cur_usd, align 8\n";
    os << "  %add_mask = add i64 %cur_usd, %mask\n";
    os << "  %aligned_usd = and i64 %add_mask, %inv_mask\n";
    os << "  %needed = add i64 %aligned_usd, %size\n";
    os << "  %p_cur_com = getelementptr inbounds %__tamarin_region_chunk, ptr %cur, i32 0, i32 2\n";
    os << "  %cur_com = load i64, ptr %p_cur_com, align 8\n";
    os << "  %fits_com = icmp ule i64 %needed, %cur_com\n";
    os << "  br i1 %fits_com, label %fast_path, label %check_res\n";
    os << "fast_path:\n";
    os << "  store i64 %needed, ptr %p_cur_usd, align 8\n";
    os << "  %f_stats_flag = load i32, ptr @__tamarin_flag_memory_stats, align 4\n";
    os << "  %has_f_stats = icmp ne i32 %f_stats_flag, 0\n";
    os << "  br i1 %has_f_stats, label %record_fast_stats, label %fast_return\n";
    os << "record_fast_stats:\n";
    os << "  %fast_pad = sub i64 %aligned_usd, %cur_usd\n";
    os << "  %p_rf_pad = getelementptr inbounds %__tamarin_region, ptr %region, i32 0, i32 13\n";
    os << "  %rf_pad = load i64, ptr %p_rf_pad, align 8\n";
    os << "  %new_rf_pad = add i64 %rf_pad, %fast_pad\n";
    os << "  store i64 %new_rf_pad, ptr %p_rf_pad, align 8\n";
    os << "  %p_rf_usd = getelementptr inbounds %__tamarin_region, ptr %region, i32 0, i32 5\n";
    os << "  %rf_usd = load i64, ptr %p_rf_usd, align 8\n";
    os << "  %new_rf_usd = add i64 %rf_usd, %size\n";
    os << "  store i64 %new_rf_usd, ptr %p_rf_usd, align 8\n";
    os << "  %p_rf_ac = getelementptr inbounds %__tamarin_region, ptr %region, i32 0, i32 9\n";
    os << "  %rf_ac = load i64, ptr %p_rf_ac, align 8\n";
    os << "  %new_rf_ac = add i64 %rf_ac, 1\n";
    os << "  store i64 %new_rf_ac, ptr %p_rf_ac, align 8\n";
    os << "  br label %fast_return\n";
    os << "fast_return:\n";
    os << "  %alloc_ptr = getelementptr inbounds i8, ptr %cur, i64 %aligned_usd\n";
    os << "  ret ptr %alloc_ptr\n";
    os << "check_res:\n";
    os << "  %p_cur_res = getelementptr inbounds %__tamarin_region_chunk, ptr %cur, i32 0, i32 1\n";
    os << "  %cur_res = load i64, ptr %p_cur_res, align 8\n";
    os << "  %fits_res = icmp ule i64 %needed, %cur_res\n";
    os << "  br i1 %fits_res, label %page_commit_path, label %chunk_growth_path\n";
    os << "page_commit_path:\n";
    os << "  %page_sz_pc = call i64 @__tamarin_runtime_page_size()\n";
    os << "  %need_page_round = call i64 @__tamarin_align_up(i64 %needed, i64 %page_sz_pc)\n";
    os << "  %double_com = shl i64 %cur_com, 1\n";
    os << "  %cmp_double = icmp ugt i64 %double_com, %need_page_round\n";
    os << "  %cand_com = select i1 %cmp_double, i64 %double_com, i64 %need_page_round\n";
    os << "  %cmp_pr = icmp ugt i64 %cand_com, %cur_res\n";
    os << "  %target_com = select i1 %cmp_pr, i64 %cur_res, i64 %cand_com\n";
    os << "  %additional_bytes = sub i64 %target_com, %cur_com\n";
    os << "  %pc_res = call ptr @__tamarin_page_commit(ptr %cur, i64 %cur_com, i64 %additional_bytes)\n";
    os << "  %pc_null = icmp eq ptr %pc_res, null\n";
    os << "  br i1 %pc_null, label %oom, label %page_commit_done\n";
    os << "page_commit_done:\n";
    os << "  store i64 %target_com, ptr %p_cur_com, align 8\n";
    os << "  store i64 %needed, ptr %p_cur_usd, align 8\n";
    os << "  %pc_stats_f = load i32, ptr @__tamarin_flag_memory_stats, align 4\n";
    os << "  %pc_stats_on = icmp ne i32 %pc_stats_f, 0\n";
    os << "  br i1 %pc_stats_on, label %page_commit_stats, label %page_commit_ret\n";
    os << "page_commit_stats:\n";
    os << "  %pc_pad = sub i64 %aligned_usd, %cur_usd\n";
    os << "  %p_rc_pad = getelementptr inbounds %__tamarin_region, ptr %region, i32 0, i32 13\n";
    os << "  %rc_pad = load i64, ptr %p_rc_pad, align 8\n";
    os << "  %new_rc_pad = add i64 %rc_pad, %pc_pad\n";
    os << "  store i64 %new_rc_pad, ptr %p_rc_pad, align 8\n";
    os << "  %p_rc_com = getelementptr inbounds %__tamarin_region, ptr %region, i32 0, i32 4\n";
    os << "  %rc_com = load i64, ptr %p_rc_com, align 8\n";
    os << "  %new_rc_com = add i64 %rc_com, %additional_bytes\n";
    os << "  store i64 %new_rc_com, ptr %p_rc_com, align 8\n";
    os << "  %p_rc_usd = getelementptr inbounds %__tamarin_region, ptr %region, i32 0, i32 5\n";
    os << "  %rc_usd = load i64, ptr %p_rc_usd, align 8\n";
    os << "  %new_rc_usd = add i64 %rc_usd, %size\n";
    os << "  store i64 %new_rc_usd, ptr %p_rc_usd, align 8\n";
    os << "  %p_rc_ac = getelementptr inbounds %__tamarin_region, ptr %region, i32 0, i32 9\n";
    os << "  %rc_ac = load i64, ptr %p_rc_ac, align 8\n";
    os << "  %new_rc_ac = add i64 %rc_ac, 1\n";
    os << "  store i64 %new_rc_ac, ptr %p_rc_ac, align 8\n";
    os << "  %p_rc_cmc = getelementptr inbounds %__tamarin_region, ptr %region, i32 0, i32 11\n";
    os << "  %rc_cmc = load i64, ptr %p_rc_cmc, align 8\n";
    os << "  %new_rc_cmc = add i64 %rc_cmc, 1\n";
    os << "  store i64 %new_rc_cmc, ptr %p_rc_cmc, align 8\n";
    os << "  br label %page_commit_ret\n";
    os << "page_commit_ret:\n";
    os << "  %pc_alloc_ptr = getelementptr inbounds i8, ptr %cur, i64 %aligned_usd\n";
    os << "  ret ptr %pc_alloc_ptr\n";
    os << "chunk_growth_path:\n";
    os << "  %doubled = shl i64 %cur_res, 1\n";
    os << "  %needed_new_raw = add i64 64, %size\n";
    os << "  %cmp_grow = icmp ugt i64 %needed_new_raw, %doubled\n";
    os << "  %grow_cand = select i1 %cmp_grow, i64 %needed_new_raw, i64 %doubled\n";
    os << "  %gran_cg = call i64 @__tamarin_runtime_allocation_granularity()\n";
    os << "  %new_chunk_res = call i64 @__tamarin_align_up(i64 %grow_cand, i64 %gran_cg)\n";
    os << "  store i64 0, ptr %p_out_res, align 8\n";
    os << "  store i64 0, ptr %p_out_com, align 8\n";
    os << "  %cached_cg_base = call ptr @__tamarin_runtime_chunk_cache_acquire(i64 %new_chunk_res, ptr %p_out_res, ptr %p_out_com)\n";
    os << "  %has_cg_cache = icmp ne ptr %cached_cg_base, null\n";
    os << "  br i1 %has_cg_cache, label %cg_cache_hit, label %cg_do_sys_reserve\n";
    os << "cg_cache_hit:\n";
    os << "  %cg_c_res = load i64, ptr %p_out_res, align 8\n";
    os << "  %cg_c_com = load i64, ptr %p_out_com, align 8\n";
    os << "  br label %cg_prepare_commit\n";
    os << "cg_do_sys_reserve:\n";
    os << "  %new_chunk_base_sys = call ptr @__tamarin_page_reserve(i64 %new_chunk_res)\n";
    os << "  %cg_rc_stats_f = load i32, ptr @__tamarin_flag_memory_stats, align 4\n";
    os << "  %cg_rc_stats_on = icmp ne i32 %cg_rc_stats_f, 0\n";
    os << "  br i1 %cg_rc_stats_on, label %cg_rc_stats, label %cg_prepare_commit\n";
    os << "cg_rc_stats:\n";
    os << "  %p_r_rc_cg = getelementptr inbounds %__tamarin_region, ptr %region, i32 0, i32 14\n";
    os << "  %cur_rc_cg = load i64, ptr %p_r_rc_cg, align 8\n";
    os << "  %next_rc_cg = add i64 %cur_rc_cg, 1\n";
    os << "  store i64 %next_rc_cg, ptr %p_r_rc_cg, align 8\n";
    os << "  br label %cg_prepare_commit\n";
    os << "cg_prepare_commit:\n";
    os << "  %new_chunk_base = phi ptr [ %cached_cg_base, %cg_cache_hit ], [ %new_chunk_base_sys, %cg_do_sys_reserve ], [ %new_chunk_base_sys, %cg_rc_stats ]\n";
    os << "  %eff_cg_res = phi i64 [ %cg_c_res, %cg_cache_hit ], [ %new_chunk_res, %cg_do_sys_reserve ], [ %new_chunk_res, %cg_rc_stats ]\n";
    os << "  %already_cg_com = phi i64 [ %cg_c_com, %cg_cache_hit ], [ 0, %cg_do_sys_reserve ], [ 0, %cg_rc_stats ]\n";
    os << "  %ncb_null = icmp eq ptr %new_chunk_base, null\n";
    os << "  br i1 %ncb_null, label %oom, label %commit_new_chunk\n";
    os << "commit_new_chunk:\n";
    os << "  %page_sz_cg = call i64 @__tamarin_runtime_page_size()\n";
    os << "  %nc_com_round = call i64 @__tamarin_align_up(i64 %needed_new_raw, i64 %page_sz_cg)\n";
    os << "  %cmp_nc_com = icmp ugt i64 %nc_com_round, %eff_cg_res\n";
    os << "  %target_cg_commit = select i1 %cmp_nc_com, i64 %eff_cg_res, i64 %nc_com_round\n";
    os << "  %has_enough_cg_com = icmp uge i64 %already_cg_com, %target_cg_commit\n";
    os << "  br i1 %has_enough_cg_com, label %new_chunk_setup_cached, label %do_commit_cg\n";
    os << "new_chunk_setup_cached:\n";
    os << "  br label %new_chunk_setup\n";
    os << "do_commit_cg:\n";
    os << "  %missing_cg_size = sub i64 %target_cg_commit, %already_cg_com\n";
    os << "  %nc_com_res = call ptr @__tamarin_page_commit(ptr %new_chunk_base, i64 %already_cg_com, i64 %missing_cg_size)\n";
    os << "  %ncc_null = icmp eq ptr %nc_com_res, null\n";
    os << "  br i1 %ncc_null, label %new_chunk_cleanup, label %new_chunk_setup_committed\n";
    os << "new_chunk_setup_committed:\n";
    os << "  br label %new_chunk_setup\n";
    os << "new_chunk_cleanup:\n";
    os << "  call i32 @__tamarin_page_release(ptr %new_chunk_base)\n";
    os << "  br label %oom\n";
    os << "new_chunk_setup:\n";
    os << "  %final_chunk_commit = phi i64 [ %already_cg_com, %new_chunk_setup_cached ], [ %target_cg_commit, %new_chunk_setup_committed ]\n";
    os << "  %cg_cmc_inc = phi i64 [ 0, %new_chunk_setup_cached ], [ 1, %new_chunk_setup_committed ]\n";
    os << "  store ptr null, ptr %new_chunk_base, align 8\n";
    os << "  %p_nc_res = getelementptr inbounds %__tamarin_region_chunk, ptr %new_chunk_base, i32 0, i32 1\n";
    os << "  store i64 %eff_cg_res, ptr %p_nc_res, align 8\n";
    os << "  %p_nc_com = getelementptr inbounds %__tamarin_region_chunk, ptr %new_chunk_base, i32 0, i32 2\n";
    os << "  store i64 %final_chunk_commit, ptr %p_nc_com, align 8\n";
    os << "  %nc_used = add i64 64, %size\n";
    os << "  %p_nc_usd = getelementptr inbounds %__tamarin_region_chunk, ptr %new_chunk_base, i32 0, i32 3\n";
    os << "  store i64 %nc_used, ptr %p_nc_usd, align 8\n";
    os << "  store ptr %new_chunk_base, ptr %cur, align 8\n";
    os << "  store ptr %new_chunk_base, ptr %p_cur, align 8\n";
    os << "  %cg_stats_f = load i32, ptr @__tamarin_flag_memory_stats, align 4\n";
    os << "  %cg_stats_on = icmp ne i32 %cg_stats_f, 0\n";
    os << "  br i1 %cg_stats_on, label %cg_alloc_stats, label %cg_alloc_ret\n";
    os << "cg_alloc_stats:\n";
    os << "  %p_rg_res = getelementptr inbounds %__tamarin_region, ptr %region, i32 0, i32 3\n";
    os << "  %rg_res = load i64, ptr %p_rg_res, align 8\n";
    os << "  %new_rg_res = add i64 %rg_res, %eff_cg_res\n";
    os << "  store i64 %new_rg_res, ptr %p_rg_res, align 8\n";
    os << "  %p_rg_com = getelementptr inbounds %__tamarin_region, ptr %region, i32 0, i32 4\n";
    os << "  %rg_com = load i64, ptr %p_rg_com, align 8\n";
    os << "  %new_rg_com = add i64 %rg_com, %final_chunk_commit\n";
    os << "  store i64 %new_rg_com, ptr %p_rg_com, align 8\n";
    os << "  %p_rg_usd = getelementptr inbounds %__tamarin_region, ptr %region, i32 0, i32 5\n";
    os << "  %rg_usd = load i64, ptr %p_rg_usd, align 8\n";
    os << "  %new_rg_usd = add i64 %rg_usd, %size\n";
    os << "  store i64 %new_rg_usd, ptr %p_rg_usd, align 8\n";
    os << "  %p_rg_ac = getelementptr inbounds %__tamarin_region, ptr %region, i32 0, i32 9\n";
    os << "  %rg_ac = load i64, ptr %p_rg_ac, align 8\n";
    os << "  %new_rg_ac = add i64 %rg_ac, 1\n";
    os << "  store i64 %new_rg_ac, ptr %p_rg_ac, align 8\n";
    os << "  %p_rg_cc = getelementptr inbounds %__tamarin_region, ptr %region, i32 0, i32 10\n";
    os << "  %rg_cc = load i64, ptr %p_rg_cc, align 8\n";
    os << "  %new_rg_cc = add i64 %rg_cc, 1\n";
    os << "  store i64 %new_rg_cc, ptr %p_rg_cc, align 8\n";
    os << "  %p_rg_cmc = getelementptr inbounds %__tamarin_region, ptr %region, i32 0, i32 11\n";
    os << "  %rg_cmc = load i64, ptr %p_rg_cmc, align 8\n";
    os << "  %new_rg_cmc = add i64 %rg_cmc, %cg_cmc_inc\n";
    os << "  store i64 %new_rg_cmc, ptr %p_rg_cmc, align 8\n";
    os << "  br label %cg_alloc_ret\n";
    os << "cg_alloc_ret:\n";
    os << "  %new_alloc_ptr = getelementptr inbounds i8, ptr %new_chunk_base, i64 64\n";
    os << "  ret ptr %new_alloc_ptr\n";
    os << "oom:\n";
    os << "  call void @__tamarin_region_oom_error()\n";
    os << "  unreachable\n";
    os << "}\n\n";

    os << "define private ptr @__tamarin_region_reserve_dtor(ptr %region) {\n";
    os << "entry:\n";
    os << "  %p_sc_cur = getelementptr inbounds %__tamarin_region, ptr %region, i32 0, i32 7\n";
    os << "  %sc_cur = load ptr, ptr %p_sc_cur, align 8\n";
    os << "  %sc_null = icmp eq ptr %sc_cur, null\n";
    os << "  br i1 %sc_null, label %alloc_first_sc, label %check_sc_full\n";
    os << "alloc_first_sc:\n";
    os << "  %sc_cached = call ptr @__tamarin_runtime_sidecar_cache_acquire()\n";
    os << "  %has_sc_cached = icmp ne ptr %sc_cached, null\n";
    os << "  br i1 %has_sc_cached, label %setup_first_sc, label %sc_sys_malloc\n";
    os << "sc_sys_malloc:\n";
    os << "  %sc_sys = call ptr @malloc(i64 184)\n";
    os << "  %fsc_null = icmp eq ptr %sc_sys, null\n";
    os << "  br i1 %fsc_null, label %oom, label %setup_first_sc\n";
    os << "setup_first_sc:\n";
    os << "  %first_sc = phi ptr [ %sc_cached, %alloc_first_sc ], [ %sc_sys, %sc_sys_malloc ]\n";
    os << "  store ptr null, ptr %first_sc, align 8\n";
    os << "  %p_fsc_cap = getelementptr inbounds %__tamarin_sidecar_chunk, ptr %first_sc, i32 0, i32 1\n";
    os << "  store i64 4, ptr %p_fsc_cap, align 8\n";
    os << "  %p_fsc_used = getelementptr inbounds %__tamarin_sidecar_chunk, ptr %first_sc, i32 0, i32 2\n";
    os << "  store i64 0, ptr %p_fsc_used, align 8\n";
    os << "  %p_sc_first = getelementptr inbounds %__tamarin_region, ptr %region, i32 0, i32 6\n";
    os << "  store ptr %first_sc, ptr %p_sc_first, align 8\n";
    os << "  store ptr %first_sc, ptr %p_sc_cur, align 8\n";
    os << "  br label %take_slot\n";
    os << "check_sc_full:\n";
    os << "  %p_used = getelementptr inbounds %__tamarin_sidecar_chunk, ptr %sc_cur, i32 0, i32 2\n";
    os << "  %used = load i64, ptr %p_used, align 8\n";
    os << "  %p_cap = getelementptr inbounds %__tamarin_sidecar_chunk, ptr %sc_cur, i32 0, i32 1\n";
    os << "  %cap = load i64, ptr %p_cap, align 8\n";
    os << "  %is_full = icmp uge i64 %used, %cap\n";
    os << "  br i1 %is_full, label %alloc_next_sc, label %take_slot\n";
    os << "alloc_next_sc:\n";
    os << "  %doubled = shl i64 %cap, 1\n";
    os << "  %cmp_lim = icmp ugt i64 %doubled, 128\n";
    os << "  %next_cap = select i1 %cmp_lim, i64 128, i64 %doubled\n";
    os << "  %rec_bytes = mul i64 %next_cap, 40\n";
    os << "  %alloc_bytes = add i64 24, %rec_bytes\n";
    os << "  %next_sc = call ptr @malloc(i64 %alloc_bytes)\n";
    os << "  %nsc_null = icmp eq ptr %next_sc, null\n";
    os << "  br i1 %nsc_null, label %oom, label %setup_next_sc\n";
    os << "setup_next_sc:\n";
    os << "  store ptr null, ptr %next_sc, align 8\n";
    os << "  %p_nsc_cap = getelementptr inbounds %__tamarin_sidecar_chunk, ptr %next_sc, i32 0, i32 1\n";
    os << "  store i64 %next_cap, ptr %p_nsc_cap, align 8\n";
    os << "  %p_nsc_used = getelementptr inbounds %__tamarin_sidecar_chunk, ptr %next_sc, i32 0, i32 2\n";
    os << "  store i64 0, ptr %p_nsc_used, align 8\n";
    os << "  store ptr %next_sc, ptr %sc_cur, align 8\n";
    os << "  store ptr %next_sc, ptr %p_sc_cur, align 8\n";
    os << "  br label %take_slot\n";
    os << "take_slot:\n";
    os << "  %active_sc = phi ptr [ %first_sc, %setup_first_sc ], [ %sc_cur, %check_sc_full ], [ %next_sc, %setup_next_sc ]\n";
    os << "  %p_act_used = getelementptr inbounds %__tamarin_sidecar_chunk, ptr %active_sc, i32 0, i32 2\n";
    os << "  %slot_idx = load i64, ptr %p_act_used, align 8\n";
    os << "  %next_act_used = add i64 %slot_idx, 1\n";
    os << "  store i64 %next_act_used, ptr %p_act_used, align 8\n";
    os << "  %rec_offset = mul i64 %slot_idx, 40\n";
    os << "  %rec_raw = add i64 24, %rec_offset\n";
    os << "  %slot_ptr = getelementptr inbounds i8, ptr %active_sc, i64 %rec_raw\n";
    os << "  store ptr null, ptr %slot_ptr, align 8\n";
    os << "  %p_obj = getelementptr inbounds %__tamarin_dtor_record, ptr %slot_ptr, i32 0, i32 1\n";
    os << "  store ptr null, ptr %p_obj, align 8\n";
    os << "  %p_fn = getelementptr inbounds %__tamarin_dtor_record, ptr %slot_ptr, i32 0, i32 2\n";
    os << "  store ptr null, ptr %p_fn, align 8\n";
    os << "  %p_cnt = getelementptr inbounds %__tamarin_dtor_record, ptr %slot_ptr, i32 0, i32 3\n";
    os << "  store i64 0, ptr %p_cnt, align 8\n";
    os << "  %p_str = getelementptr inbounds %__tamarin_dtor_record, ptr %slot_ptr, i32 0, i32 4\n";
    os << "  store i64 0, ptr %p_str, align 8\n";
    os << "  ret ptr %slot_ptr\n";
    os << "oom:\n";
    os << "  call void @__tamarin_region_oom_error()\n";
    os << "  unreachable\n";
    os << "}\n\n";

    os << "define private void @__tamarin_region_activate_dtor(ptr %region, ptr %slot, ptr %obj, ptr %dtor_fn, i64 %count, i64 %stride) {\n";
    os << "entry:\n";
    os << "  %slot_null = icmp eq ptr %slot, null\n";
    os << "  %cnt_zero = icmp eq i64 %count, 0\n";
    os << "  %skip = or i1 %slot_null, %cnt_zero\n";
    os << "  br i1 %skip, label %done, label %do_activate\n";
    os << "do_activate:\n";
    os << "  %p_obj = getelementptr inbounds %__tamarin_dtor_record, ptr %slot, i32 0, i32 1\n";
    os << "  store ptr %obj, ptr %p_obj, align 8\n";
    os << "  %p_fn = getelementptr inbounds %__tamarin_dtor_record, ptr %slot, i32 0, i32 2\n";
    os << "  store ptr %dtor_fn, ptr %p_fn, align 8\n";
    os << "  %p_cnt = getelementptr inbounds %__tamarin_dtor_record, ptr %slot, i32 0, i32 3\n";
    os << "  store i64 %count, ptr %p_cnt, align 8\n";
    os << "  %p_str = getelementptr inbounds %__tamarin_dtor_record, ptr %slot, i32 0, i32 4\n";
    os << "  store i64 %stride, ptr %p_str, align 8\n";
    os << "  %p_dtor_head = getelementptr inbounds %__tamarin_region, ptr %region, i32 0, i32 8\n";
    os << "  %head = load ptr, ptr %p_dtor_head, align 8\n";
    os << "  store ptr %head, ptr %slot, align 8\n";
    os << "  store ptr %slot, ptr %p_dtor_head, align 8\n";
    os << "  %dt_stats_f = load i32, ptr @__tamarin_flag_memory_stats, align 4\n";
    os << "  %dt_stats_on = icmp ne i32 %dt_stats_f, 0\n";
    os << "  br i1 %dt_stats_on, label %record_dtor_stat, label %done\n";
    os << "record_dtor_stat:\n";
    os << "  %p_r_dc = getelementptr inbounds %__tamarin_region, ptr %region, i32 0, i32 12\n";
    os << "  %r_dc = load i64, ptr %p_r_dc, align 8\n";
    os << "  %new_r_dc = add i64 %r_dc, 1\n";
    os << "  store i64 %new_r_dc, ptr %p_r_dc, align 8\n";
    os << "  br label %done\n";
    os << "done:\n";
    os << "  ret void\n";
    os << "}\n\n";

    os << "define private void @__tamarin_region_register_dtor(ptr %region, ptr %obj, ptr %dtor_fn, i64 %count, i64 %stride) {\n";
    os << "entry:\n";
    os << "  %slot = call ptr @__tamarin_region_reserve_dtor(ptr %region)\n";
    os << "  call void @__tamarin_region_activate_dtor(ptr %region, ptr %slot, ptr %obj, ptr %dtor_fn, i64 %count, i64 %stride)\n";
    os << "  ret void\n";
    os << "}\n\n";

    os << "define private void @__tamarin_region_destroy(ptr %region) {\n";
    os << "entry:\n";
    os << "  %p_dtor = getelementptr inbounds %__tamarin_region, ptr %region, i32 0, i32 8\n";
    os << "  %dtor_head = load ptr, ptr %p_dtor, align 8\n";
    os << "  br label %dtor_check\n";
    os << "dtor_check:\n";
    os << "  %cur_rec = phi ptr [ %dtor_head, %entry ], [ %next_rec, %dtor_next_step ]\n";
    os << "  %rec_null = icmp eq ptr %cur_rec, null\n";
    os << "  br i1 %rec_null, label %calc_sc_init, label %dtor_exec\n";
    os << "dtor_exec:\n";
    os << "  %p_obj = getelementptr inbounds %__tamarin_dtor_record, ptr %cur_rec, i32 0, i32 1\n";
    os << "  %obj = load ptr, ptr %p_obj, align 8\n";
    os << "  %p_fn = getelementptr inbounds %__tamarin_dtor_record, ptr %cur_rec, i32 0, i32 2\n";
    os << "  %fn = load ptr, ptr %p_fn, align 8\n";
    os << "  %p_cnt = getelementptr inbounds %__tamarin_dtor_record, ptr %cur_rec, i32 0, i32 3\n";
    os << "  %cnt = load i64, ptr %p_cnt, align 8\n";
    os << "  %p_str = getelementptr inbounds %__tamarin_dtor_record, ptr %cur_rec, i32 0, i32 4\n";
    os << "  %str = load i64, ptr %p_str, align 8\n";
    os << "  %fn_null = icmp eq ptr %fn, null\n";
    os << "  %cnt_0 = icmp eq i64 %cnt, 0\n";
    os << "  %skip_rec = or i1 %fn_null, %cnt_0\n";
    os << "  br i1 %skip_rec, label %dtor_next_step, label %dtor_dispatch\n";
    os << "dtor_dispatch:\n";
    os << "  %is_batch = icmp ugt i64 %cnt, 1\n";
    os << "  br i1 %is_batch, label %batch_loop_init, label %single_dtor\n";
    os << "batch_loop_init:\n";
    os << "  %init_idx = sub i64 %cnt, 1\n";
    os << "  br label %batch_loop\n";
    os << "batch_loop:\n";
    os << "  %loop_idx = phi i64 [ %init_idx, %batch_loop_init ], [ %prev_idx, %batch_loop_step ]\n";
    os << "  %elem_off = mul i64 %loop_idx, %str\n";
    os << "  %elem_ptr = getelementptr inbounds i8, ptr %obj, i64 %elem_off\n";
    os << "  call void %fn(ptr %elem_ptr)\n";
    os << "  %is_zero = icmp eq i64 %loop_idx, 0\n";
    os << "  br i1 %is_zero, label %dtor_next_step, label %batch_loop_step\n";
    os << "batch_loop_step:\n";
    os << "  %prev_idx = sub i64 %loop_idx, 1\n";
    os << "  br label %batch_loop\n";
    os << "single_dtor:\n";
    os << "  call void %fn(ptr %obj)\n";
    os << "  br label %dtor_next_step\n";
    os << "dtor_next_step:\n";
    os << "  %next_rec = load ptr, ptr %cur_rec, align 8\n";
    os << "  br label %dtor_check\n";
    os << "calc_sc_init:\n";
    os << "  %p_sc_first0 = getelementptr inbounds %__tamarin_region, ptr %region, i32 0, i32 6\n";
    os << "  %sc_calc_head = load ptr, ptr %p_sc_first0, align 8\n";
    os << "  br label %calc_sc_loop\n";
    os << "calc_sc_loop:\n";
    os << "  %sc_calc_cur = phi ptr [ %sc_calc_head, %calc_sc_init ], [ %sc_calc_next, %calc_sc_step ]\n";
    os << "  %sc_cap_acc = phi i64 [ 0, %calc_sc_init ], [ %sc_cap_acc_next, %calc_sc_step ]\n";
    os << "  %sc_usd_acc = phi i64 [ 0, %calc_sc_init ], [ %sc_usd_acc_next, %calc_sc_step ]\n";
    os << "  %sc_calc_null = icmp eq ptr %sc_calc_cur, null\n";
    os << "  br i1 %sc_calc_null, label %free_payload_chunks, label %calc_sc_step\n";
    os << "calc_sc_step:\n";
    os << "  %p_c_cap = getelementptr inbounds %__tamarin_sidecar_chunk, ptr %sc_calc_cur, i32 0, i32 1\n";
    os << "  %c_cap = load i64, ptr %p_c_cap, align 8\n";
    os << "  %p_c_usd = getelementptr inbounds %__tamarin_sidecar_chunk, ptr %sc_calc_cur, i32 0, i32 2\n";
    os << "  %c_usd = load i64, ptr %p_c_usd, align 8\n";
    os << "  %c_cap_rec_bytes = mul i64 %c_cap, 40\n";
    os << "  %c_cap_total_bytes = add i64 24, %c_cap_rec_bytes\n";
    os << "  %c_usd_rec_bytes = mul i64 %c_usd, 40\n";
    os << "  %c_usd_total_bytes = add i64 24, %c_usd_rec_bytes\n";
    os << "  %sc_cap_acc_next = add i64 %sc_cap_acc, %c_cap_total_bytes\n";
    os << "  %sc_usd_acc_next = add i64 %sc_usd_acc, %c_usd_total_bytes\n";
    os << "  %sc_calc_next = load ptr, ptr %sc_calc_cur, align 8\n";
    os << "  br label %calc_sc_loop\n";
    os << "free_payload_chunks:\n";
    os << "  %first_chunk = load ptr, ptr %region, align 8\n";
    os << "  %fc_null = icmp eq ptr %first_chunk, null\n";
    os << "  br i1 %fc_null, label %free_sidecar_chunks, label %check_fc_cache\n";
    os << "check_fc_cache:\n";
    os << "  %next_after_fc = load ptr, ptr %first_chunk, align 8\n";
    os << "  %p_fc_res = getelementptr inbounds %__tamarin_region_chunk, ptr %first_chunk, i32 0, i32 1\n";
    os << "  %fc_res = load i64, ptr %p_fc_res, align 8\n";
    os << "  %p_fc_com0 = getelementptr inbounds %__tamarin_region_chunk, ptr %first_chunk, i32 0, i32 2\n";
    os << "  %fc_com0 = load i64, ptr %p_fc_com0, align 8\n";
    os << "  %p_fc_usd0 = getelementptr inbounds %__tamarin_region_chunk, ptr %first_chunk, i32 0, i32 3\n";
    os << "  %fc_usd0 = load i64, ptr %p_fc_usd0, align 8\n";
    os << "  %gran_fc = call i64 @__tamarin_runtime_allocation_granularity()\n";
    os << "  %is_fc_small = icmp ule i64 %fc_res, %gran_fc\n";
    os << "  br i1 %is_fc_small, label %fc_put_small, label %fc_put_chunk\n";
    os << "fc_put_small:\n";
    os << "  call i32 @__tamarin_runtime_rcache_put(ptr %first_chunk, i64 %fc_res, i64 %fc_com0, i64 %fc_usd0)\n";
    os << "  br label %free_remaining_chunks\n";
    os << "fc_put_chunk:\n";
    os << "  call i32 @__tamarin_runtime_chunk_cache_put(ptr %first_chunk, i64 %fc_res, i64 %fc_com0, i64 %fc_usd0)\n";
    os << "  br label %free_remaining_chunks\n";
    os << "free_remaining_chunks:\n";
    os << "  br label %rem_loop_check\n";
    os << "rem_loop_check:\n";
    os << "  %rem_chunk = phi ptr [ %next_after_fc, %free_remaining_chunks ], [ %next_rem, %free_rem_step ]\n";
    os << "  %rem_null = icmp eq ptr %rem_chunk, null\n";
    os << "  br i1 %rem_null, label %free_sidecar_chunks, label %free_rem_step\n";
    os << "free_rem_step:\n";
    os << "  %next_rem = load ptr, ptr %rem_chunk, align 8\n";
    os << "  %p_rc_res = getelementptr inbounds %__tamarin_region_chunk, ptr %rem_chunk, i32 0, i32 1\n";
    os << "  %rc_res_val = load i64, ptr %p_rc_res, align 8\n";
    os << "  %p_rc_com_val = getelementptr inbounds %__tamarin_region_chunk, ptr %rem_chunk, i32 0, i32 2\n";
    os << "  %rc_com_val = load i64, ptr %p_rc_com_val, align 8\n";
    os << "  %p_rc_usd_val = getelementptr inbounds %__tamarin_region_chunk, ptr %rem_chunk, i32 0, i32 3\n";
    os << "  %rc_usd_val = load i64, ptr %p_rc_usd_val, align 8\n";
    os << "  call i32 @__tamarin_runtime_chunk_cache_put(ptr %rem_chunk, i64 %rc_res_val, i64 %rc_com_val, i64 %rc_usd_val)\n";
    os << "  br label %rem_loop_check\n";
    os << "free_sidecar_chunks:\n";
    os << "  %p_sc_first = getelementptr inbounds %__tamarin_region, ptr %region, i32 0, i32 6\n";
    os << "  %first_sc = load ptr, ptr %p_sc_first, align 8\n";
    os << "  br label %sc_loop_check\n";
    os << "sc_loop_check:\n";
    os << "  %cur_sc = phi ptr [ %first_sc, %free_sidecar_chunks ], [ %next_sc, %sc_loop_next ]\n";
    os << "  %sc_null = icmp eq ptr %cur_sc, null\n";
    os << "  br i1 %sc_null, label %check_stats, label %free_sc_step\n";
    os << "free_sc_step:\n";
    os << "  %next_sc = load ptr, ptr %cur_sc, align 8\n";
    os << "  %p_csc_cap = getelementptr inbounds %__tamarin_sidecar_chunk, ptr %cur_sc, i32 0, i32 1\n";
    os << "  %csc_cap = load i64, ptr %p_csc_cap, align 8\n";
    os << "  %is_cap4 = icmp eq i64 %csc_cap, 4\n";
    os << "  br i1 %is_cap4, label %sc_put_cache, label %sc_do_free\n";
    os << "sc_put_cache:\n";
    os << "  call void @__tamarin_runtime_sidecar_cache_put(ptr %cur_sc)\n";
    os << "  br label %sc_loop_next\n";
    os << "sc_do_free:\n";
    os << "  call void @free(ptr %cur_sc)\n";
    os << "  br label %sc_loop_next\n";
    os << "sc_loop_next:\n";
    os << "  br label %sc_loop_check\n";
    os << "check_stats:\n";
    os << "  %stats_on = load i32, ptr @__tamarin_flag_memory_stats, align 4\n";
    os << "  %is_stats = icmp ne i32 %stats_on, 0\n";
    os << "  br i1 %is_stats, label %emit_stats, label %cleanup_done\n";
    os << "emit_stats:\n";
    os << "  %p_def_cap = getelementptr inbounds %__tamarin_region, ptr %region, i32 0, i32 2\n";
    os << "  %stat_def = load i64, ptr %p_def_cap, align 8\n";
    os << "  %p_stat_res = getelementptr inbounds %__tamarin_region, ptr %region, i32 0, i32 3\n";
    os << "  %stat_res = load i64, ptr %p_stat_res, align 8\n";
    os << "  %p_stat_com = getelementptr inbounds %__tamarin_region, ptr %region, i32 0, i32 4\n";
    os << "  %stat_com = load i64, ptr %p_stat_com, align 8\n";
    os << "  %p_stat_usd = getelementptr inbounds %__tamarin_region, ptr %region, i32 0, i32 5\n";
    os << "  %stat_usd = load i64, ptr %p_stat_usd, align 8\n";
    os << "  %p_stat_ac = getelementptr inbounds %__tamarin_region, ptr %region, i32 0, i32 9\n";
    os << "  %stat_ac = load i64, ptr %p_stat_ac, align 8\n";
    os << "  %p_stat_cc = getelementptr inbounds %__tamarin_region, ptr %region, i32 0, i32 10\n";
    os << "  %stat_cc = load i64, ptr %p_stat_cc, align 8\n";
    os << "  %p_stat_cmc = getelementptr inbounds %__tamarin_region, ptr %region, i32 0, i32 11\n";
    os << "  %stat_cmc = load i64, ptr %p_stat_cmc, align 8\n";
    os << "  %p_stat_dc = getelementptr inbounds %__tamarin_region, ptr %region, i32 0, i32 12\n";
    os << "  %stat_dc = load i64, ptr %p_stat_dc, align 8\n";
    os << "  %p_stat_pad = getelementptr inbounds %__tamarin_region, ptr %region, i32 0, i32 13\n";
    os << "  %stat_pad = load i64, ptr %p_stat_pad, align 8\n";
    os << "  %p_stat_rc = getelementptr inbounds %__tamarin_region, ptr %region, i32 0, i32 14\n";
    os << "  %stat_rc = load i64, ptr %p_stat_rc, align 8\n";
    os << "  %chunk_headers = mul i64 %stat_cc, 64\n";
    os << "  %used_sum1 = add i64 %stat_usd, %stat_pad\n";
    os << "  %used_sum = add i64 %used_sum1, %chunk_headers\n";
    os << "  %has_com = icmp ugt i64 %stat_com, %used_sum\n";
    os << "  %unused_sub = sub i64 %stat_com, %used_sum\n";
    os << "  %unused_com = select i1 %has_com, i64 %unused_sub, i64 0\n";
    os << "  %stat_ws = call i64 @__tamarin_runtime_working_set_bytes()\n";
    os << "  %w1 = call i32 @__tamarin_raw_write(i32 2, ptr @__tamarin_str_region_stats_hdr, i32 41)\n";
    os << "  %buf = alloca [1024 x i8], align 1\n";
    os << "  %w_sn = call i32 (ptr, i64, ptr, ...) @snprintf(ptr %buf, i64 1024, ptr @__tamarin_str_region_stats_fmt, i64 %stat_def, i64 %stat_res, i64 %stat_com, i64 %stat_ws, i64 %stat_usd, i64 %stat_pad, i64 %unused_com, i64 %stat_cc, i64 %stat_rc, i64 %stat_cmc, i64 %sc_cap_acc, i64 %sc_usd_acc, i64 %stat_dc, i64 %stat_ac)\n";
    os << "  %sn_pos_ok = icmp sgt i32 %w_sn, 0\n";
    os << "  %sn_pos = select i1 %sn_pos_ok, i32 %w_sn, i32 0\n";
    os << "  %sn_too_big = icmp sgt i32 %sn_pos, 1023\n";
    os << "  %sn_clamped = select i1 %sn_too_big, i32 1023, i32 %sn_pos\n";
    os << "  %w2 = call i32 @__tamarin_raw_write(i32 2, ptr %buf, i32 %sn_clamped)\n";
    os << "  br label %cleanup_done\n";
    os << "cleanup_done:\n";
    os << "  store ptr null, ptr %region, align 8\n";
    os << "  %p_cl_cur = getelementptr inbounds %__tamarin_region, ptr %region, i32 0, i32 1\n";
    os << "  store ptr null, ptr %p_cl_cur, align 8\n";
    os << "  %p_cl_res = getelementptr inbounds %__tamarin_region, ptr %region, i32 0, i32 3\n";
    os << "  store i64 0, ptr %p_cl_res, align 8\n";
    os << "  %p_cl_com = getelementptr inbounds %__tamarin_region, ptr %region, i32 0, i32 4\n";
    os << "  store i64 0, ptr %p_cl_com, align 8\n";
    os << "  %p_cl_usd = getelementptr inbounds %__tamarin_region, ptr %region, i32 0, i32 5\n";
    os << "  store i64 0, ptr %p_cl_usd, align 8\n";
    os << "  store ptr null, ptr %p_sc_first, align 8\n";
    os << "  %p_cl_sc2 = getelementptr inbounds %__tamarin_region, ptr %region, i32 0, i32 7\n";
    os << "  store ptr null, ptr %p_cl_sc2, align 8\n";
    os << "  store ptr null, ptr %p_dtor, align 8\n";
    os << "  %p_cl_pad = getelementptr inbounds %__tamarin_region, ptr %region, i32 0, i32 13\n";
    os << "  store i64 0, ptr %p_cl_pad, align 8\n";
    os << "  %p_cl_rc = getelementptr inbounds %__tamarin_region, ptr %region, i32 0, i32 14\n";
    os << "  store i64 0, ptr %p_cl_rc, align 8\n";
    os << "  ret void\n";
    os << "}\n\n";
}

static size_t llvmTypeByteSize(const std::string& ty) {
    if (ty == "i1" || ty == "i8") return 1;
    if (ty == "i16") return 2;
    if (ty == "i24" || ty == "i32" || ty == "float") return 4;
    if (ty == "i40" || ty == "i48" || ty == "i56" || ty == "i64" || ty == "double" ||
        ty == "ptr" || ty == "<2 x float>") {
        return 8;
    }
    if (ty == "[2 x i64]" || ty == "i128") return 16;
    if (ty.starts_with("[") && ty.find(" x float]") != std::string::npos) {
        size_t n = std::stoull(ty.substr(1));
        return n * 4;
    }
    if (ty.starts_with("[") && ty.find(" x double]") != std::string::npos) {
        size_t n = std::stoull(ty.substr(1));
        return n * 8;
    }
    return 8;
}

static size_t allocaStorageBytes(const ir::Instruction& inst, const sema::Type* elemTy) {
    if (inst.opcode == ir::Opcode::Alloca) {
        if (inst.strImm == "__tamarin_region") return 120;
        return inst.type ? std::max<size_t>(1, inst.type->size()) : 4;
    }
    if (inst.opcode == ir::Opcode::ArrayAlloc) {
        int64_t count = inst.intImm >= 0 ? inst.intImm : 0;
        return static_cast<size_t>(count) * (elemTy ? elemTy->size() : 4);
    }
    if (inst.opcode == ir::Opcode::SoAArrayAlloc) {
        int64_t count = inst.intImm >= 0 ? inst.intImm : 0;
        size_t offset = 0;
        size_t maxAlign = 1;
        if (elemTy && elemTy->isRecord()) {
            for (const auto& f : elemTy->structFields) {
                size_t fAlign = f.type ? std::max<size_t>(1, f.type->alignment()) : 4;
                size_t fSize = f.type ? f.type->size() : 4;
                maxAlign = std::max(maxAlign, fAlign);
                offset = (offset + fAlign - 1) & ~(fAlign - 1);
                offset += static_cast<size_t>(count) * fSize;
            }
        }
        return (offset + maxAlign - 1) & ~(maxAlign - 1);
    }
    return 0;
}

// LLVM 22+ dropped the i64 size parameter from llvm.lifetime.{start,end}.p0; keep it for clang <= 21.
static void emitLifetimeCall(std::ostream& os, bool isStart, int clangMajor,
                             size_t bytes, const std::string& ptrExpr) {
    const char* fn = isStart ? "@llvm.lifetime.start.p0" : "@llvm.lifetime.end.p0";
    if (clangMajor >= 22) {
        os << "  call void " << fn << "(ptr " << ptrExpr << ")\n";
    } else {
        os << "  call void " << fn << "(i64 " << bytes << ", ptr " << ptrExpr << ")\n";
    }
}

static std::string computeIntMinLiteral(const std::string& tyStr) {
    if (tyStr == "i8") return "-128";
    if (tyStr == "i16") return "-32768";
    if (tyStr == "i32") return "-2147483648";
    if (tyStr == "i128") return "-170141183460469231731687303715884105728";
    return "-9223372036854775808";
}

static int integerTypeBitWidth(const sema::Type* ty, const std::string& tyStr) {
    if (ty && ty->bitWidth() > 0) return ty->bitWidth();
    if (tyStr == "i8") return 8;
    if (tyStr == "i16") return 16;
    if (tyStr == "i32") return 32;
    if (tyStr == "i64") return 64;
    if (tyStr == "i128") return 128;
    return 32;
}

template <typename Fn>
static void forEachInstOperandId(const ir::Instruction& inst, Fn&& cb) {
    if (inst.op1 != ir::InvalidValue && inst.opcode != ir::Opcode::StringConst) cb(inst.op1);
    if (inst.op2 != ir::InvalidValue) cb(inst.op2);
    if (inst.op3 != ir::InvalidValue) cb(inst.op3);
    for (ir::ValueId a : inst.callArgs) {
        if (a != ir::InvalidValue) cb(a);
    }
    if (inst.opcode == ir::Opcode::Phi) {
        for (const auto& sc : inst.switchCases) {
            auto valId = static_cast<ir::ValueId>(sc.first);
            if (valId != ir::InvalidValue) cb(valId);
        }
    }
}

void LLVMCodeGen::emitFunction(const ir::IRFunction& fn, std::ostream& os) {
    currentFn_ = &fn;
    valueTypes_.clear();
    intConstants_.clear();
    floatConstants_.clear();
    boolConstants_.clear();
    isPointerValue_.clear();
    aligned64Pointers_.clear();
    skipAllocaZero_.clear();
    singleBlockAllocas_.clear();
    allocaLLVMTypes_.clear();
    blockEndLabels_.clear();
    currentBlockEndLabel_.clear();

    const bool isCABI = isCABIFunction(fn);
    const CABIArgSpec retSpec = isCABI ? classifyCABIReturn(fn.returnType) : CABIArgSpec{};
    std::vector<CABIArgSpec> paramSpecs(fn.params.size());
    for (size_t i = 0; i < fn.params.size(); ++i) {
        paramSpecs[i] = isCABI ? classifyCABIParam(fn.params[i].type) : CABIArgSpec{};
    }

    auto formatCABIRetType = [&](const CABIArgSpec& spec, const sema::Type* retTy) -> std::string {
        switch (spec.kind) {
            case CABIKind::SRet:        return "void";
            case CABIKind::ZeroExtBool: return "zeroext i1";
            case CABIKind::CoerceSingle:return spec.primaryType;
            case CABIKind::CoercePair:  return "{ " + spec.primaryType + ", " + spec.secondaryType + " }";
            default: {
                if (retTy && (retTy->isReference() || retTy->isPointer() || retTy->isTask())) return "ptr";
                return llvmType(retTy);
            }
        }
    };

    if (fn.isExtern || fn.blocks.empty()) {
        static const std::unordered_set<std::string> preludeBuiltins = {
            "fopen", "fclose", "fread", "fwrite", "fflush", "remove", "malloc", "realloc", "free", "exit",
            "_write", "write", "getchar", "snprintf", "QueryPerformanceCounter", "QueryPerformanceFrequency",
            "clock_gettime"
        };
        if (preludeBuiltins.count(fn.name) || definedFunctions_.count(fn.name)) {
            return;
        }
        if (!emittedExternDecls_.insert(fn.name).second) {
            return;
        }

        os << "declare " << formatCABIRetType(retSpec, fn.returnType) << " @" << fn.name << "(";
        bool firstArg = true;
        auto pushComma = [&]() {
            if (!firstArg) os << ", ";
            firstArg = false;
        };
        if (retSpec.kind == CABIKind::SRet) {
            pushComma();
            os << "ptr noalias sret(" << retSpec.structIRType << ") align " << retSpec.structAlign;
        }
        for (size_t i = 0; i < fn.params.size(); ++i) {
            auto pTy = fn.params[i].type;
            const auto& pSpec = paramSpecs[i];
            if (pSpec.kind == CABIKind::CoercePair) {
                pushComma();
                os << pSpec.primaryType;
                pushComma();
                os << pSpec.secondaryType;
            } else if (pSpec.kind == CABIKind::CoerceSingle) {
                pushComma();
                os << pSpec.primaryType;
            } else if (pSpec.kind == CABIKind::IndirectPtr) {
                pushComma();
                if (pSpec.useByVal) {
                    os << "ptr byval(" << pSpec.structIRType << ") align " << pSpec.structAlign;
                } else {
                    os << "ptr";
                }
            } else if (pSpec.kind == CABIKind::ZeroExtBool) {
                pushComma();
                os << "i1 zeroext";
            } else if (pTy && (pTy->isReference() || pTy->isPointer() || pTy->isTask())) {
                pushComma();
                os << "ptr";
            } else {
                pushComma();
                os << llvmType(pTy);
            }
        }
        if (fn.isVariadic) {
            pushComma();
            os << "...";
        }
        std::string extFnAttrs;
        if (fn.linkage == "C" || fn.isExtern) {
            extFnAttrs = "nounwind";
            static const std::unordered_set<std::string> mathPureFns = {
                "sqrt", "sqrtf", "sin", "sinf", "cos", "cosf", "tan", "tanf",
                "asin", "asinf", "acos", "acosf", "atan", "atanf", "atan2", "atan2f",
                "exp", "expf", "log", "logf", "log10", "log10f", "pow", "powf",
                "fabs", "fabsf", "floor", "floorf", "ceil", "ceilf", "round", "roundf",
                "trunc", "truncf", "fmin", "fminf", "fmax", "fmaxf"
            };
            if (mathPureFns.count(fn.name)) {
                extFnAttrs += " willreturn memory(none)";
            }
        }
        os << ") " << extFnAttrs << "\n\n";
        return;
    }

    // Pre-pass: collect value types and pointer classifications across the function.
    for (size_t i = 0; i < fn.params.size(); ++i) {
        if (fn.params[i].type) {
            valueTypes_[fn.params[i].valueId] = fn.params[i].type;
            if (fn.params[i].type->isReference() || fn.params[i].type->isPointer() || fn.params[i].type->isTask()) {
                isPointerValue_.insert(fn.params[i].valueId);
            }
        }
    }
    for (const auto& block : fn.blocks) {
        for (const auto& inst : block->instructions) {
            if (inst.result != ir::InvalidValue && inst.type) {
                valueTypes_[inst.result] = inst.type;
            }
        }
    }

    // Conservatively mark functions where an exclusive &T parameter could alias or escape.
    // Tainted by pointer returns, globals, calls, task spawns, ptr/int casts, and stores outside local allocas.
    bool hasAliasEscapeRisks = (fn.returnType && (fn.returnType->isReference() || fn.returnType->isPointer() || fn.returnType->isTask()));
    std::unordered_map<std::string, size_t> globalAligns;
    for (const auto& g : module_.globals) {
        size_t ga = 8;
        if (g.isArray) {
            ga = 64;
        } else if (g.type) {
            ga = std::max<size_t>(8, g.type->alignment());
            if (g.type->isRecord() || g.type->isStruct()) {
                if (g.type->size() >= 64) ga = std::max<size_t>(ga, 64);
                else if (g.type->size() >= 32) ga = std::max<size_t>(ga, 32);
            }
        }
        globalAligns[g.name] = ga;
    }

    bool ptrSetChanged = true;
    while (ptrSetChanged) {
        ptrSetChanged = false;
        for (const auto& block : fn.blocks) {
            for (const auto& inst : block->instructions) {
                if (inst.result == ir::InvalidValue || isPointerValue_.count(inst.result)) continue;
                bool isPtr = (inst.type && (inst.type->isReference() || inst.type->isPointer() || inst.type->isTask()));
                if (!isPtr) {
                    if (inst.opcode == ir::Opcode::Alloca ||
                        inst.opcode == ir::Opcode::ArrayAlloc ||
                        inst.opcode == ir::Opcode::GetArrayElemPtr ||
                        inst.opcode == ir::Opcode::GetFieldPtr ||
                        inst.opcode == ir::Opcode::GetVTablePtr ||
                        inst.opcode == ir::Opcode::GlobalPtr ||
                        inst.opcode == ir::Opcode::SoAArrayAlloc ||
                        inst.opcode == ir::Opcode::SoAGetFieldPtr ||
                        inst.opcode == ir::Opcode::RegionAlloc ||
                        inst.opcode == ir::Opcode::RegionReserveDestructor ||
                        inst.opcode == ir::Opcode::VariantPayloadPtr ||
                        inst.opcode == ir::Opcode::SlabGet ||
                        inst.opcode == ir::Opcode::TaskScopeBegin ||
                        inst.opcode == ir::Opcode::AsyncTaskCreate ||
                        inst.opcode == ir::Opcode::AsyncTaskAwait) {
                        isPtr = true;
                    } else if (inst.opcode == ir::Opcode::Phi) {
                        if (!inst.type) {
                            if (isPointerValue_.count(inst.op1) || isPointerValue_.count(inst.op2)) {
                                isPtr = true;
                            } else {
                                for (const auto& sc : inst.switchCases) {
                                    if (isPointerValue_.count(static_cast<ir::ValueId>(sc.first))) {
                                        isPtr = true;
                                        break;
                                    }
                                }
                            }
                        }
                    } else if (inst.opcode == ir::Opcode::Cast || inst.opcode == ir::Opcode::Load ||
                               inst.opcode == ir::Opcode::ArrayLoad || inst.opcode == ir::Opcode::AtomicLoad) {
                        isPtr = (inst.type && (inst.type->isReference() || inst.type->isPointer() || inst.type->isTask()));
                    }
                }
                if (isPtr) {
                    isPointerValue_.insert(inst.result);
                    ptrSetChanged = true;
                }
            }
        }
    }

    // Track 64-byte aligned pointers and whether any exclusive &T parameter may escape.
    bool alignChanged = true;
    while (alignChanged) {
        alignChanged = false;
        for (const auto& block : fn.blocks) {
            for (const auto& inst : block->instructions) {
                if (inst.opcode == ir::Opcode::GlobalPtr || inst.opcode == ir::Opcode::Call ||
                    inst.opcode == ir::Opcode::CallVirtual || inst.opcode == ir::Opcode::ParallelFor ||
                    inst.opcode == ir::Opcode::TaskSpawn || inst.opcode == ir::Opcode::AsyncTaskCreate) {
                    hasAliasEscapeRisks = true;
                } else if (inst.opcode == ir::Opcode::Cast) {
                    bool fromPtr = isPointerValue_.count(inst.op1) || (getValueType(inst.op1) && (getValueType(inst.op1)->isReference() || getValueType(inst.op1)->isPointer() || getValueType(inst.op1)->isTask()));
                    bool toPtr = inst.type && (inst.type->isReference() || inst.type->isPointer() || inst.type->isTask());
                    if (fromPtr != toPtr) hasAliasEscapeRisks = true;
                }

                if (inst.result == ir::InvalidValue || aligned64Pointers_.count(inst.result)) continue;
                bool isA64 = false;
                if (inst.opcode == ir::Opcode::ArrayAlloc || inst.opcode == ir::Opcode::SoAArrayAlloc) {
                    isA64 = true;
                } else if (inst.opcode == ir::Opcode::Alloca) {
                    size_t a = 8;
                    if (inst.type) {
                        a = std::max<size_t>(8, inst.type->alignment());
                        if (inst.type->isArray()) a = std::max<size_t>(64, a);
                        else if (inst.type->isRecord() || inst.type->isStruct()) {
                            if (inst.type->size() >= 64) a = std::max<size_t>(a, 64);
                            else if (inst.type->size() >= 32) a = std::max<size_t>(a, 32);
                        }
                    }
                    isA64 = (a >= 64);
                } else if (inst.opcode == ir::Opcode::GlobalPtr) {
                    auto gIt = globalAligns.find(inst.strImm);
                    if (gIt != globalAligns.end() && gIt->second >= 64) isA64 = true;
                } else if (inst.opcode == ir::Opcode::GetFieldPtr && inst.intImm == 0 && aligned64Pointers_.count(inst.op1)) {
                    isA64 = true;
                }
                if (isA64) {
                    aligned64Pointers_.insert(inst.result);
                    alignChanged = true;
                }
            }
        }
    }

    // Analyze entry-block allocas safe to skip zeroinit and single-block allocas eligible for lifetime intrinsics.
    struct AllocaInfo {
        size_t blockIdx = 0;
        size_t instIdx = 0;
        size_t byteSize = 0;
        const ir::Instruction* inst = nullptr;
    };
    std::unordered_map<ir::ValueId, AllocaInfo> allocasById;
    for (size_t bIdx = 0; bIdx < fn.blocks.size(); ++bIdx) {
        const auto& insts = fn.blocks[bIdx]->instructions;
        for (size_t iIdx = 0; iIdx < insts.size(); ++iIdx) {
            const auto& inst = insts[iIdx];
            if (inst.result != ir::InvalidValue &&
                (inst.opcode == ir::Opcode::Alloca || inst.opcode == ir::Opcode::ArrayAlloc || inst.opcode == ir::Opcode::SoAArrayAlloc)) {
                const sema::Type* elemTy = (inst.type && inst.type->elementType) ? inst.type->elementType : nullptr;
                allocasById[inst.result] = AllocaInfo{bIdx, iIdx, allocaStorageBytes(inst, elemTy), &inst};
            }
        }
    }

    // Skip redundant zeroinit in entry block when unconditionally overwritten by matching Store before any branch/read
    if (!fn.blocks.empty()) {
        const auto& entryInsts = fn.blocks[0]->instructions;
        for (size_t i = 0; i < entryInsts.size(); ++i) {
            const auto& ai = entryInsts[i];
            if (ai.opcode != ir::Opcode::Alloca || ai.result == ir::InvalidValue || ai.strImm == "__tamarin_region") {
                continue;
            }
            if (!ai.type || ai.type->isSlab() || ai.type->isArray() || ai.type->isRecord() || ai.type->isTuple() || ai.type->isEnum()) {
                continue;
            }
            const std::string targetLLVM = llvmType(ai.type);
            for (size_t j = i + 1; j < entryInsts.size(); ++j) {
                const auto& use = entryInsts[j];
                if (use.opcode == ir::Opcode::Jump || use.opcode == ir::Opcode::Branch ||
                    use.opcode == ir::Opcode::Switch || use.opcode == ir::Opcode::Return) {
                    break;
                }
                if (use.opcode == ir::Opcode::Store && use.op1 == ai.result && use.op2 != ai.result) {
                    auto vTy = getValueType(use.op2);
                    bool valIsPtr = isPointerValue_.count(use.op2) || (vTy && (vTy->isReference() || vTy->isPointer() || vTy->isTask()));
                    std::string srcLLVM = valIsPtr ? "ptr" : (vTy ? llvmType(vTy) : "");
                    if (!srcLLVM.empty() && srcLLVM == targetLLVM) {
                        skipAllocaZero_.insert(ai.result);
                    }
                    break;
                }
                bool usesAlloc = false;
                forEachInstOperandId(use, [&](ir::ValueId op) {
                    if (op == ai.result) usesAlloc = true;
                });
                if (usesAlloc) break;
            }
        }
    }

    // Identify single-block non-escaping allocas for lifetime.start / lifetime.end
    {
        std::unordered_map<ir::ValueId, ir::ValueId> derivedRoot;
        for (const auto& [aid, _] : allocasById) derivedRoot[aid] = aid;
        bool prop = true;
        while (prop) {
            prop = false;
            for (const auto& block : fn.blocks) {
                for (const auto& inst : block->instructions) {
                    if (inst.result == ir::InvalidValue || derivedRoot.count(inst.result)) continue;
                    if (inst.opcode == ir::Opcode::GetFieldPtr || inst.opcode == ir::Opcode::GetArrayElemPtr ||
                        inst.opcode == ir::Opcode::VariantPayloadPtr || inst.opcode == ir::Opcode::SoAGetFieldPtr) {
                        auto it = derivedRoot.find(inst.op1);
                        if (it != derivedRoot.end()) {
                            derivedRoot[inst.result] = it->second;
                            prop = true;
                        }
                    }
                }
            }
        }

        std::unordered_set<ir::ValueId> disqualified;
        for (const auto& [aid, info] : allocasById) {
            if (info.byteSize == 0 || (info.inst->strImm == "__tamarin_region") ||
                (info.inst->type && info.inst->type->isSlab())) {
                disqualified.insert(aid);
            }
        }
        for (size_t bIdx = 0; bIdx < fn.blocks.size(); ++bIdx) {
            for (const auto& inst : fn.blocks[bIdx]->instructions) {
                forEachInstOperandId(inst, [&](ir::ValueId op) {
                    auto it = derivedRoot.find(op);
                    if (it == derivedRoot.end()) return;
                    ir::ValueId rootId = it->second;
                    if (disqualified.count(rootId)) return;
                    if (allocasById[rootId].blockIdx != bIdx || inst.opcode == ir::Opcode::Phi) {
                        disqualified.insert(rootId);
                        return;
                    }
                    bool safeOp = false;
                    if (inst.opcode == ir::Opcode::Load || inst.opcode == ir::Opcode::GetFieldPtr ||
                        inst.opcode == ir::Opcode::GetArrayElemPtr || inst.opcode == ir::Opcode::VariantPayloadPtr ||
                        inst.opcode == ir::Opcode::SoAGetFieldPtr || inst.opcode == ir::Opcode::ArrayLoad ||
                        inst.opcode == ir::Opcode::BoundsCheck || inst.opcode == ir::Opcode::GetLen ||
                        inst.opcode == ir::Opcode::TagGet || inst.opcode == ir::Opcode::TagSet) {
                        safeOp = true;
                    } else if (inst.opcode == ir::Opcode::Store && inst.op1 == op && inst.op2 != op) {
                        safeOp = true;
                    } else if (inst.opcode == ir::Opcode::ArrayStore && inst.op1 == op && inst.op3 != op) {
                        safeOp = true;
                    }
                    if (!safeOp) {
                        disqualified.insert(rootId);
                    }
                });
            }
        }
        for (const auto& [aid, _] : allocasById) {
            if (!disqualified.count(aid)) {
                singleBlockAllocas_.insert(aid);
            }
        }
        // Only treat Store of a pointer value as escape risk if target isn't an unescaped local alloca slot
        for (const auto& block : fn.blocks) {
            for (const auto& inst : block->instructions) {
                if (inst.opcode == ir::Opcode::Store && isPointerValue_.count(inst.op2) &&
                    !singleBlockAllocas_.count(inst.op1)) {
                    hasAliasEscapeRisks = true;
                }
            }
        }
    }

    std::string linkagePrefix;
    if (fn.isExported && targetTriple_.isWindows()) {
        linkagePrefix = "dllexport ";
    } else if (fn.isStatic) {
        linkagePrefix = "internal ";
    } else if (fn.isLinkOnceODR) {
        linkagePrefix = "linkonce_odr ";
    }

    os << "define " << linkagePrefix << formatCABIRetType(retSpec, fn.returnType) << " @" << fn.name << "(";
    {
        bool firstArg = true;
        auto pushComma = [&]() {
            if (!firstArg) os << ", ";
            firstArg = false;
        };
        if (retSpec.kind == CABIKind::SRet) {
            pushComma();
            os << "ptr noalias sret(" << retSpec.structIRType << ") align " << retSpec.structAlign << " %cabi_sret_out";
        }
        for (size_t i = 0; i < fn.params.size(); ++i) {
            auto pTy = fn.params[i].type;
            auto pVal = fn.params[i].valueId;
            const auto& pSpec = paramSpecs[i];
            if (pSpec.kind == CABIKind::CoercePair) {
                pushComma();
                os << pSpec.primaryType << " %cabi_in_" << pVal << "_lo";
                pushComma();
                os << pSpec.secondaryType << " %cabi_in_" << pVal << "_hi";
            } else if (pSpec.kind == CABIKind::CoerceSingle) {
                pushComma();
                os << pSpec.primaryType << " %cabi_in_" << pVal;
            } else if (pSpec.kind == CABIKind::IndirectPtr) {
                pushComma();
                if (pSpec.useByVal) {
                    os << "ptr byval(" << pSpec.structIRType << ") align " << pSpec.structAlign << " %cabi_in_" << pVal;
                } else {
                    os << "ptr %cabi_in_" << pVal;
                }
            } else if (pSpec.kind == CABIKind::ZeroExtBool) {
                pushComma();
                os << "i1 zeroext %v" << pVal;
            } else if (pTy && (pTy->isReference() || pTy->isPointer() || pTy->isTask())) {
                pushComma();
                // Never emit nocapture without escape proof; restrict noalias to non-escaping &T.
                bool canNoAlias = !isCABI && !fn.name.ends_with("_destructor") &&
                                  pTy->isRef() && !pTy->isConstRef &&
                                  fn.params[i].name != "this" && !hasAliasEscapeRisks;
                os << "ptr" << (canNoAlias ? " noalias" : "") << " %v" << pVal;
            } else {
                pushComma();
                os << llvmType(pTy) << " %v" << pVal;
            }
        }
    }
    std::string fnAttrs = "mustprogress nounwind";
    if (fn.isAlwaysInline) fnAttrs += " alwaysinline";
    if (fn.isNoInline) fnAttrs += " noinline";
    debugCurrentSPId_ = -1;
    if (debugInfo_ && debugCUId_ >= 0 && debugFileId_ >= 0 && debugSubTypeId_ >= 0) {
        uint32_t fnLine = fn.line > 0 ? fn.line : 1;
        debugCurrentSPId_ = nextDebugMetaId_++;
        std::string escapedName = escapeLLVMString(fn.name);
        // Strip trailing \00 inserted by escapeLLVMString
        if (escapedName.size() >= 3 && escapedName.substr(escapedName.size() - 3) == "\\00") {
            escapedName.resize(escapedName.size() - 3);
        }
        debugMetadataNodes_.push_back(
            "!" + std::to_string(debugCurrentSPId_) + " = distinct !DISubprogram(name: \"" + escapedName +
            "\", scope: !" + std::to_string(debugFileId_) +
            ", file: !" + std::to_string(debugFileId_) +
            ", line: " + std::to_string(fnLine) +
            ", type: !" + std::to_string(debugSubTypeId_) +
            ", scopeLine: " + std::to_string(fnLine) +
            ", spFlags: DISPFlagDefinition, unit: !" + std::to_string(debugCUId_) +
            ", retainedNodes: !0)");
        os << ") " << fnAttrs << " !dbg !" << debugCurrentSPId_ << " {\n";
    } else {
        os << ") " << fnAttrs << " {\n";
    }

    std::ostringstream entryAllocaStream;
    std::ostringstream entryParamUnboxStream;
    if (retSpec.kind == CABIKind::CoerceSingle || retSpec.kind == CABIKind::CoercePair) {
        size_t retBufBytes = std::max<size_t>(16, std::max(retSpec.structSize, llvmTypeByteSize(retSpec.primaryType)));
        size_t retBufAlign = std::max<size_t>(8, retSpec.structAlign);
        entryAllocaStream << "  %cabi_ret_tmp = alloca [" << retBufBytes << " x i8], align " << retBufAlign << "\n";
    }

    for (size_t i = 0; i < fn.params.size(); ++i) {
        const auto& pSpec = paramSpecs[i];
        auto pVal = fn.params[i].valueId;
        if (pSpec.kind == CABIKind::IndirectPtr) {
            entryParamUnboxStream << "  %v" << pVal << " = load " << pSpec.structIRType
                                  << ", ptr %cabi_in_" << pVal << ", align " << pSpec.structAlign << "\n";
        } else if (pSpec.kind == CABIKind::CoerceSingle || pSpec.kind == CABIKind::CoercePair) {
            size_t bufBytes = std::max<size_t>(16, std::max(pSpec.structSize, llvmTypeByteSize(pSpec.primaryType)));
            size_t bufAlign = std::max<size_t>(8, pSpec.structAlign);
            std::string bufName = "%cabi_pbuf_" + std::to_string(pVal);
            entryAllocaStream << "  " << bufName << " = alloca [" << bufBytes << " x i8], align " << bufAlign << "\n";
            if (pSpec.kind == CABIKind::CoercePair) {
                entryParamUnboxStream << "  store " << pSpec.primaryType << " %cabi_in_" << pVal << "_lo, ptr " << bufName << ", align " << bufAlign << "\n";
                entryParamUnboxStream << "  %cabi_pbuf_hi_" << pVal << " = getelementptr inbounds i8, ptr " << bufName << ", i64 8\n";
                entryParamUnboxStream << "  store " << pSpec.secondaryType << " %cabi_in_" << pVal << "_hi, ptr %cabi_pbuf_hi_" << pVal << ", align 8\n";
            } else {
                entryParamUnboxStream << "  store " << pSpec.primaryType << " %cabi_in_" << pVal << ", ptr " << bufName << ", align " << bufAlign << "\n";
            }
            entryParamUnboxStream << "  %v" << pVal << " = load " << pSpec.structIRType
                                  << ", ptr " << bufName << ", align " << pSpec.structAlign << "\n";
        }
    }

    // Hoist all IR stack allocations into entry block to prevent loop stack growth
    for (const auto& b : fn.blocks) {
        for (const auto& inst : b->instructions) {
            if (inst.opcode == ir::Opcode::Alloca) {
                std::string tyStr = (inst.strImm == "__tamarin_region") ? "%__tamarin_region" : llvmType(inst.type);
                size_t align = 8;
                if (inst.type) {
                    align = std::max<size_t>(8, inst.type->alignment());
                    if (inst.type->isArray()) {
                        align = std::max<size_t>(64, align);
                    } else if (inst.type->isRecord() || inst.type->isStruct()) {
                        if (inst.type->size() >= 64) align = std::max<size_t>(align, 64);
                        else if (inst.type->size() >= 32) align = std::max<size_t>(align, 32);
                    }
                }
                entryAllocaStream << "  %v" << inst.result << " = alloca " << tyStr << ", align " << align << "\n";
                allocaLLVMTypes_[inst.result] = tyStr;
            } else if (inst.opcode == ir::Opcode::ArrayAlloc) {
                auto elemTy = inst.type && inst.type->elementType ? inst.type->elementType : nullptr;
                std::string elemStr = elemTy ? llvmType(elemTy) : "i32";
                int64_t count = inst.intImm >= 0 ? inst.intImm : 0;
                std::string tyStr = "[" + std::to_string(count) + " x " + elemStr + "]";
                entryAllocaStream << "  %v" << inst.result << " = alloca " << tyStr << ", align 64\n";
                allocaLLVMTypes_[inst.result] = tyStr;
            } else if (inst.opcode == ir::Opcode::SoAArrayAlloc) {
                auto elemTy = inst.type && inst.type->elementType ? inst.type->elementType : nullptr;
                int64_t count = inst.intImm >= 0 ? inst.intImm : 0;
                std::string bundleTy = "{ ";
                if (elemTy && elemTy->isRecord()) {
                    for (size_t i = 0; i < elemTy->structFields.size(); ++i) {
                        if (i > 0) bundleTy += ", ";
                        bundleTy += "[" + std::to_string(count) + " x " + llvmType(elemTy->structFields[i].type) + "]";
                    }
                }
                bundleTy += " }";
                entryAllocaStream << "  %v" << inst.result << " = alloca " << bundleTy << ", align 64\n";
                allocaLLVMTypes_[inst.result] = bundleTy;
            }
        }
    }

    const int clangMaj = getClangMajorVersion();
    struct EmittedBlock {
        std::string label;
        std::vector<const ir::Instruction*> phis;
        std::string body;
    };
    std::vector<EmittedBlock> emittedBlocks;
    emittedBlocks.reserve(fn.blocks.size());

    // C ABI temp allocas emitted inside blocks use a `;ALLOCA:` prefix and are hoisted
    // into entryAllocaStream during assembly to keep loop stack usage bounded.

    // Contract single-use, same-block scalar fmul + fadd/fsub into IEEE-754 llvm.fmuladd
    // (matching Clang's default -ffp-contract=on without enabling -ffast-math).
    struct FmaPlan {
        ir::ValueId a = ir::InvalidValue;
        ir::ValueId b = ir::InvalidValue;
        ir::ValueId c = ir::InvalidValue;
        bool negA = false;
        bool negC = false;
    };
    std::unordered_set<ir::ValueId> skipFMul;
    std::unordered_map<ir::ValueId, FmaPlan> fmaPlans;
    {
        std::unordered_map<ir::ValueId, size_t> valUseCount;
        auto bumpUse = [&](ir::ValueId v) {
            if (v != ir::InvalidValue) ++valUseCount[v];
        };
        for (const auto& block : fn.blocks) {
            for (const auto& inst : block->instructions) {
                bumpUse(inst.op1);
                bumpUse(inst.op2);
                bumpUse(inst.op3);
                for (auto arg : inst.callArgs) bumpUse(arg);
            }
        }
        auto isScalarF32OrF64 = [](const sema::Type* t) -> bool {
            return t && !t->isSIMDVector() &&
                   (t->kind == sema::TypeKind::F32 || t->kind == sema::TypeKind::F64);
        };
        for (const auto& block : fn.blocks) {
            std::unordered_map<ir::ValueId, const ir::Instruction*> blockFMuls;
            for (const auto& inst : block->instructions) {
                if (inst.opcode == ir::Opcode::FMul && inst.result != ir::InvalidValue &&
                    isScalarF32OrF64(inst.type) && valUseCount[inst.result] == 1) {
                    blockFMuls[inst.result] = &inst;
                } else if ((inst.opcode == ir::Opcode::FAdd || inst.opcode == ir::Opcode::FSub) &&
                           inst.result != ir::InvalidValue && isScalarF32OrF64(inst.type)) {
                    auto it1 = blockFMuls.find(inst.op1);
                    auto it2 = blockFMuls.find(inst.op2);
                    if (it1 != blockFMuls.end() && it1->second->type &&
                        it1->second->type->kind == inst.type->kind) {
                        const auto* m = it1->second;
                        fmaPlans[inst.result] = FmaPlan{m->op1, m->op2, inst.op2, false,
                                                        inst.opcode == ir::Opcode::FSub};
                        skipFMul.insert(m->result);
                    } else if (it2 != blockFMuls.end() && it2->second->type &&
                               it2->second->type->kind == inst.type->kind) {
                        const auto* m = it2->second;
                        fmaPlans[inst.result] = FmaPlan{m->op1, m->op2, inst.op1,
                                                        inst.opcode == ir::Opcode::FSub, false};
                        skipFMul.insert(m->result);
                    }
                }
            }
        }
    }

    for (size_t bIdx = 0; bIdx < fn.blocks.size(); ++bIdx) {
        const auto& block = fn.blocks[bIdx];
        EmittedBlock eb;
        eb.label = block->label;
        currentBlockEndLabel_ = block->label;
        std::ostringstream bodyStream;

        // Emit lifetime.end before terminators in reverse start order; lifetime.start only for single-block allocas.
        std::vector<std::pair<ir::ValueId, size_t>> blockLifetimes;
        for (const auto& inst : block->instructions) {
            if (inst.opcode == ir::Opcode::Phi) {
                eb.phis.push_back(&inst);
                continue;
            }
            bool isTerm = (inst.opcode == ir::Opcode::Jump || inst.opcode == ir::Opcode::Branch ||
                           inst.opcode == ir::Opcode::Switch || inst.opcode == ir::Opcode::Return);
            if (isTerm) {
                for (auto it = blockLifetimes.rbegin(); it != blockLifetimes.rend(); ++it) {
                    emitLifetimeCall(bodyStream, false, clangMaj, it->second, "%v" + std::to_string(it->first));
                }
                blockLifetimes.clear();
            }
            if ((inst.opcode == ir::Opcode::Alloca || inst.opcode == ir::Opcode::ArrayAlloc ||
                 inst.opcode == ir::Opcode::SoAArrayAlloc) &&
                inst.result != ir::InvalidValue && singleBlockAllocas_.count(inst.result)) {
                const sema::Type* elemTy = (inst.type && inst.type->elementType) ? inst.type->elementType : nullptr;
                size_t bytes = allocaStorageBytes(inst, elemTy);
                emitLifetimeCall(bodyStream, true, clangMaj, bytes, "%v" + std::to_string(inst.result));
                blockLifetimes.emplace_back(inst.result, bytes);
            }
            if (inst.result != ir::InvalidValue && skipFMul.count(inst.result)) {
                continue;
            }
            auto emitInstOrFma = [&](std::ostream& out) {
                if (auto fmaIt = fmaPlans.find(inst.result); fmaIt != fmaPlans.end()) {
                    const FmaPlan& p = fmaIt->second;
                    std::string tyStr = llvmType(inst.type);
                    std::string intr = (inst.type->kind == sema::TypeKind::F64)
                        ? "@llvm.fmuladd.f64" : "@llvm.fmuladd.f32";
                    std::string aStr = formatOperand(p.a, inst.type);
                    std::string bStr = formatOperand(p.b, inst.type);
                    std::string cStr = formatOperand(p.c, inst.type);
                    if (p.negA) {
                        out << "  %fmaneg_a_" << inst.result << " = fneg " << tyStr << " " << aStr << "\n";
                        aStr = "%fmaneg_a_" + std::to_string(inst.result);
                    }
                    if (p.negC) {
                        out << "  %fmaneg_c_" << inst.result << " = fneg " << tyStr << " " << cStr << "\n";
                        cStr = "%fmaneg_c_" + std::to_string(inst.result);
                    }
                    out << "  %v" << inst.result << " = call " << (fastMath_ ? "fast " : "")
                        << tyStr << " " << intr << "(" << tyStr << " " << aStr << ", "
                        << tyStr << " " << bStr << ", " << tyStr << " " << cStr << ")\n";
                    return;
                }
                emitInstruction(inst, out);
            };
            if (debugInfo_ && debugCurrentSPId_ >= 0 && inst.line > 0) {
                std::ostringstream instStream;
                emitInstOrFma(instStream);
                auto locKey = std::make_tuple(inst.line, inst.column, debugCurrentSPId_);
                auto locIt = debugLocCache_.find(locKey);
                int32_t locId = 0;
                if (locIt == debugLocCache_.end()) {
                    locId = nextDebugMetaId_++;
                    debugLocCache_.emplace(locKey, locId);
                    debugMetadataNodes_.push_back(
                        "!" + std::to_string(locId) + " = !DILocation(line: " +
                        std::to_string(inst.line) + ", column: " + std::to_string(inst.column) +
                        ", scope: !" + std::to_string(debugCurrentSPId_) + ")");
                } else {
                    locId = locIt->second;
                }
                std::string instText = instStream.str();
                size_t sp = 0;
                while (sp < instText.size()) {
                    size_t nl = instText.find('\n', sp);
                    std::string lineStr = (nl == std::string::npos)
                        ? instText.substr(sp)
                        : instText.substr(sp, nl - sp);
                    // LLVM rejects/avoids !dbg on phi nodes, hoisted allocas, and lines already annotated.
                    bool canAttach = lineStr.starts_with("  ") &&
                                     lineStr.find(" = alloca ") == std::string::npos &&
                                     lineStr.find(" = phi ") == std::string::npos &&
                                     lineStr.find("!dbg ") == std::string::npos;
                    if (canAttach) {
                        bodyStream << lineStr << ", !dbg !" << locId << "\n";
                    } else {
                        bodyStream << lineStr << "\n";
                    }
                    if (nl == std::string::npos) break;
                    sp = nl + 1;
                }
            } else {
                emitInstOrFma(bodyStream);
            }
        }

        // Extract any hoisted `;ALLOCA:` lines emitted by C ABI calls into entryAllocaStream
        std::string rawBody = bodyStream.str();
        std::string cleanBody;
        cleanBody.reserve(rawBody.size());
        size_t pos = 0;
        while (pos < rawBody.size()) {
            size_t nl = rawBody.find('\n', pos);
            std::string_view line = (nl == std::string::npos)
                ? std::string_view(rawBody).substr(pos)
                : std::string_view(rawBody).substr(pos, nl - pos + 1);
            if (line.starts_with(";ALLOCA:")) {
                entryAllocaStream << "  " << line.substr(8);
            } else {
                cleanBody.append(line);
            }
            if (nl == std::string::npos) break;
            pos = nl + 1;
        }
        eb.body = std::move(cleanBody);
        blockEndLabels_[block->label] = currentBlockEndLabel_;
        emittedBlocks.push_back(std::move(eb));
    }

    for (size_t bIdx = 0; bIdx < emittedBlocks.size(); ++bIdx) {
        const auto& eb = emittedBlocks[bIdx];
        os << eb.label << ":\n";
        if (bIdx == 0) {
            os << entryAllocaStream.str();
            os << entryParamUnboxStream.str();
        }
        for (const auto* phiInst : eb.phis) {
            emitInstruction(*phiInst, os);
        }
        os << eb.body;
    }

    os << "}\n\n";
}

void LLVMCodeGen::emitInstruction(const ir::Instruction& inst, std::ostream& os) {
    if (inst.result != ir::InvalidValue && inst.type) {
        valueTypes_[inst.result] = inst.type;
    }

    if (inst.opcode == ir::Opcode::Alloca ||
        inst.opcode == ir::Opcode::ArrayAlloc ||
        inst.opcode == ir::Opcode::GetArrayElemPtr ||
        inst.opcode == ir::Opcode::GetFieldPtr ||
        inst.opcode == ir::Opcode::GetVTablePtr ||
        inst.opcode == ir::Opcode::GlobalPtr ||
        inst.opcode == ir::Opcode::SoAArrayAlloc ||
        inst.opcode == ir::Opcode::SoAGetFieldPtr ||
        inst.opcode == ir::Opcode::RegionAlloc ||
        inst.opcode == ir::Opcode::RegionReserveDestructor ||
        inst.opcode == ir::Opcode::VariantPayloadPtr ||
        inst.opcode == ir::Opcode::SlabGet ||
        inst.opcode == ir::Opcode::TaskScopeBegin ||
        inst.opcode == ir::Opcode::AsyncTaskCreate ||
        inst.opcode == ir::Opcode::AsyncTaskAwait ||
        (inst.opcode == ir::Opcode::Phi && ((inst.type && (inst.type->isReference() || inst.type->isPointer() || inst.type->isTask())) || (!inst.type && (isPointerValue_.count(inst.op1) || isPointerValue_.count(inst.op2))))) ||
        ((inst.opcode == ir::Opcode::Load || inst.opcode == ir::Opcode::ArrayLoad || inst.opcode == ir::Opcode::AtomicLoad || inst.opcode == ir::Opcode::Cast) &&
         (inst.type && (inst.type->isReference() || inst.type->isPointer() || inst.type->isTask())))) {
        if (inst.result != ir::InvalidValue) {
            isPointerValue_.insert(inst.result);
        }
    }

    auto emitCheckedDivRem = [&](const char* opName, bool isSigned) {
        std::string tyStr = inst.type ? llvmType(inst.type) : "i32";
        std::string op1Str = formatOperand(inst.op1, inst.type);
        std::string op2Str = formatOperand(inst.op2, inst.type);
        auto c2It = intConstants_.find(inst.op2);
        if (c2It != intConstants_.end() && c2It->second != 0 && (!isSigned || c2It->second != -1)) {
            os << "  %v" << inst.result << " = " << opName << " " << tyStr
               << " " << op1Str << ", " << op2Str << "\n";
            return;
        }
        uint32_t dId = boundsCheckId_++;
        os << "  %div_z_" << dId << " = icmp eq " << tyStr << " " << op2Str << ", 0\n";
        if (isSigned) {
            std::string minLit = computeIntMinLiteral(tyStr);
            os << "  %div_min_" << dId << " = icmp eq " << tyStr << " " << op1Str << ", " << minLit << "\n";
            os << "  %div_neg1_" << dId << " = icmp eq " << tyStr << " " << op2Str << ", -1\n";
            os << "  %div_ovf_" << dId << " = and i1 %div_min_" << dId << ", %div_neg1_" << dId << "\n";
            os << "  %div_bad_" << dId << " = or i1 %div_z_" << dId << ", %div_ovf_" << dId << "\n";
        } else {
            os << "  %div_bad_" << dId << " = add i1 %div_z_" << dId << ", 0\n";
        }
        os << "  br i1 %div_bad_" << dId << ", label %div_fail_" << dId << ", label %div_ok_" << dId << ", !prof !1\n";
        os << "div_fail_" << dId << ":\n";
        os << "  call void @__tamarin_div_error()\n";
        os << "  unreachable\n";
        os << "div_ok_" << dId << ":\n";
        os << "  %v" << inst.result << " = " << opName << " " << tyStr << " " << op1Str << ", " << op2Str << "\n";
        currentBlockEndLabel_ = "div_ok_" + std::to_string(dId);
    };

    auto emitMaskedShift = [&](const char* opName) {
        std::string tyStr = inst.type ? llvmType(inst.type) : "i32";
        int bits = integerTypeBitWidth(inst.type, tyStr);
        int64_t mask = static_cast<int64_t>(bits - 1);
        std::string op1Str = formatOperand(inst.op1, inst.type);
        std::string op2Str = formatOperand(inst.op2, inst.type);
        auto c2It = intConstants_.find(inst.op2);
        if (c2It != intConstants_.end() && c2It->second >= 0 && c2It->second < bits) {
            os << "  %v" << inst.result << " = " << opName << " " << tyStr
               << " " << op1Str << ", " << op2Str << "\n";
            return;
        }
        os << "  %sh_mask_" << inst.result << " = and " << tyStr << " " << op2Str << ", " << mask << "\n";
        os << "  %v" << inst.result << " = " << opName << " " << tyStr
           << " " << op1Str << ", %sh_mask_" << inst.result << "\n";
    };

    switch (inst.opcode) {
        case ir::Opcode::Nop:
            break;

        case ir::Opcode::IConst:
            intConstants_[inst.result] = inst.intImm;
            break;

        case ir::Opcode::FConst:
            floatConstants_[inst.result] = inst.floatImm;
            break;

        case ir::Opcode::BoolConst:
            boolConstants_[inst.result] = (inst.intImm != 0);
            break;

        case ir::Opcode::StringConst: {
            int64_t idx = inst.intImm;
            int64_t len = inst.op1;
            int64_t totalBytes = len + 1;
            os << "  %gep_str_" << inst.result << " = getelementptr inbounds ["
               << totalBytes << " x i8], ptr @.str." << idx << ", i64 0, i64 0\n";
            os << "  %view0_" << inst.result << " = insertvalue { ptr, i64 } undef, ptr %gep_str_"
               << inst.result << ", 0\n";
            os << "  %v" << inst.result << " = insertvalue { ptr, i64 } %view0_"
               << inst.result << ", i64 " << len << ", 1\n";
            break;
        }

        case ir::Opcode::Add:
            os << "  %v" << inst.result << " = add " << llvmType(inst.type)
               << " " << formatOperand(inst.op1, inst.type)
               << ", " << formatOperand(inst.op2, inst.type) << "\n";
            break;

        case ir::Opcode::Sub:
            os << "  %v" << inst.result << " = sub " << llvmType(inst.type)
               << " " << formatOperand(inst.op1, inst.type)
               << ", " << formatOperand(inst.op2, inst.type) << "\n";
            break;

        case ir::Opcode::Mul:
            os << "  %v" << inst.result << " = mul " << llvmType(inst.type)
               << " " << formatOperand(inst.op1, inst.type)
               << ", " << formatOperand(inst.op2, inst.type) << "\n";
            break;

        case ir::Opcode::SDiv:
            emitCheckedDivRem("sdiv", true);
            break;

        case ir::Opcode::UDiv:
            emitCheckedDivRem("udiv", false);
            break;

        case ir::Opcode::SRem:
            emitCheckedDivRem("srem", true);
            break;

        case ir::Opcode::URem:
            emitCheckedDivRem("urem", false);
            break;

        case ir::Opcode::FAdd:
            os << "  %v" << inst.result << " = fadd " << (fastMath_ ? "fast " : "") << llvmType(inst.type)
               << " " << formatOperand(inst.op1, inst.type)
               << ", " << formatOperand(inst.op2, inst.type) << "\n";
            break;

        case ir::Opcode::FSub:
            os << "  %v" << inst.result << " = fsub " << (fastMath_ ? "fast " : "") << llvmType(inst.type)
               << " " << formatOperand(inst.op1, inst.type)
               << ", " << formatOperand(inst.op2, inst.type) << "\n";
            break;

        case ir::Opcode::FMul:
            os << "  %v" << inst.result << " = fmul " << (fastMath_ ? "fast " : "") << llvmType(inst.type)
               << " " << formatOperand(inst.op1, inst.type)
               << ", " << formatOperand(inst.op2, inst.type) << "\n";
            break;

        case ir::Opcode::FDiv:
            os << "  %v" << inst.result << " = fdiv " << (fastMath_ ? "fast " : "") << llvmType(inst.type)
               << " " << formatOperand(inst.op1, inst.type)
               << ", " << formatOperand(inst.op2, inst.type) << "\n";
            break;

        case ir::Opcode::And:
            os << "  %v" << inst.result << " = and " << llvmType(inst.type)
               << " " << formatOperand(inst.op1, inst.type)
               << ", " << formatOperand(inst.op2, inst.type) << "\n";
            break;

        case ir::Opcode::Or:
            os << "  %v" << inst.result << " = or " << llvmType(inst.type)
               << " " << formatOperand(inst.op1, inst.type)
               << ", " << formatOperand(inst.op2, inst.type) << "\n";
            break;

        case ir::Opcode::Xor:
            os << "  %v" << inst.result << " = xor " << llvmType(inst.type)
               << " " << formatOperand(inst.op1, inst.type)
               << ", " << formatOperand(inst.op2, inst.type) << "\n";
            break;

        case ir::Opcode::Shl:
            emitMaskedShift("shl");
            break;

        case ir::Opcode::AShr:
            emitMaskedShift("ashr");
            break;

        case ir::Opcode::LShr:
            emitMaskedShift("lshr");
            break;

        case ir::Opcode::ICmpSLt: {
            auto cmpTy = getValueType(inst.op1);
            std::string tyStr = cmpTy ? llvmType(cmpTy) : "i32";
            os << "  %v" << inst.result << " = icmp slt " << tyStr << " "
               << formatOperand(inst.op1, cmpTy) << ", " << formatOperand(inst.op2, cmpTy) << "\n";
            break;
        }
        case ir::Opcode::ICmpSLe: {
            auto cmpTy = getValueType(inst.op1);
            std::string tyStr = cmpTy ? llvmType(cmpTy) : "i32";
            os << "  %v" << inst.result << " = icmp sle " << tyStr << " "
               << formatOperand(inst.op1, cmpTy) << ", " << formatOperand(inst.op2, cmpTy) << "\n";
            break;
        }
        case ir::Opcode::ICmpSGt: {
            auto cmpTy = getValueType(inst.op1);
            std::string tyStr = cmpTy ? llvmType(cmpTy) : "i32";
            os << "  %v" << inst.result << " = icmp sgt " << tyStr << " "
               << formatOperand(inst.op1, cmpTy) << ", " << formatOperand(inst.op2, cmpTy) << "\n";
            break;
        }
        case ir::Opcode::ICmpSGe: {
            auto cmpTy = getValueType(inst.op1);
            std::string tyStr = cmpTy ? llvmType(cmpTy) : "i32";
            os << "  %v" << inst.result << " = icmp sge " << tyStr << " "
               << formatOperand(inst.op1, cmpTy) << ", " << formatOperand(inst.op2, cmpTy) << "\n";
            break;
        }
        case ir::Opcode::ICmpULt: {
            auto cmpTy = getValueType(inst.op1);
            std::string tyStr = cmpTy ? llvmType(cmpTy) : "i32";
            os << "  %v" << inst.result << " = icmp ult " << tyStr << " "
               << formatOperand(inst.op1, cmpTy) << ", " << formatOperand(inst.op2, cmpTy) << "\n";
            break;
        }
        case ir::Opcode::ICmpULe: {
            auto cmpTy = getValueType(inst.op1);
            std::string tyStr = cmpTy ? llvmType(cmpTy) : "i32";
            os << "  %v" << inst.result << " = icmp ule " << tyStr << " "
               << formatOperand(inst.op1, cmpTy) << ", " << formatOperand(inst.op2, cmpTy) << "\n";
            break;
        }
        case ir::Opcode::ICmpUGt: {
            auto cmpTy = getValueType(inst.op1);
            std::string tyStr = cmpTy ? llvmType(cmpTy) : "i32";
            os << "  %v" << inst.result << " = icmp ugt " << tyStr << " "
               << formatOperand(inst.op1, cmpTy) << ", " << formatOperand(inst.op2, cmpTy) << "\n";
            break;
        }
        case ir::Opcode::ICmpUGe: {
            auto cmpTy = getValueType(inst.op1);
            std::string tyStr = cmpTy ? llvmType(cmpTy) : "i32";
            os << "  %v" << inst.result << " = icmp uge " << tyStr << " "
               << formatOperand(inst.op1, cmpTy) << ", " << formatOperand(inst.op2, cmpTy) << "\n";
            break;
        }
        case ir::Opcode::ICmpEq: {
            auto cmpTy = getValueType(inst.op1);
            std::string tyStr = cmpTy ? llvmType(cmpTy) : "i32";
            os << "  %v" << inst.result << " = icmp eq " << tyStr << " "
               << formatOperand(inst.op1, cmpTy) << ", " << formatOperand(inst.op2, cmpTy) << "\n";
            break;
        }
        case ir::Opcode::ICmpNe: {
            auto cmpTy = getValueType(inst.op1);
            std::string tyStr = cmpTy ? llvmType(cmpTy) : "i32";
            os << "  %v" << inst.result << " = icmp ne " << tyStr << " "
               << formatOperand(inst.op1, cmpTy) << ", " << formatOperand(inst.op2, cmpTy) << "\n";
            break;
        }

        case ir::Opcode::FCmpEq: {
            auto cmpTy = getValueType(inst.op1);
            std::string tyStr = cmpTy ? llvmType(cmpTy) : "double";
            os << "  %v" << inst.result << " = fcmp oeq " << tyStr << " "
               << formatOperand(inst.op1, cmpTy) << ", " << formatOperand(inst.op2, cmpTy) << "\n";
            break;
        }
        case ir::Opcode::FCmpNe: {
            auto cmpTy = getValueType(inst.op1);
            std::string tyStr = cmpTy ? llvmType(cmpTy) : "double";
            os << "  %v" << inst.result << " = fcmp one " << tyStr << " "
               << formatOperand(inst.op1, cmpTy) << ", " << formatOperand(inst.op2, cmpTy) << "\n";
            break;
        }
        case ir::Opcode::FCmpLt: {
            auto cmpTy = getValueType(inst.op1);
            std::string tyStr = cmpTy ? llvmType(cmpTy) : "double";
            os << "  %v" << inst.result << " = fcmp olt " << tyStr << " "
               << formatOperand(inst.op1, cmpTy) << ", " << formatOperand(inst.op2, cmpTy) << "\n";
            break;
        }
        case ir::Opcode::FCmpLe: {
            auto cmpTy = getValueType(inst.op1);
            std::string tyStr = cmpTy ? llvmType(cmpTy) : "double";
            os << "  %v" << inst.result << " = fcmp ole " << tyStr << " "
               << formatOperand(inst.op1, cmpTy) << ", " << formatOperand(inst.op2, cmpTy) << "\n";
            break;
        }
        case ir::Opcode::FCmpGt: {
            auto cmpTy = getValueType(inst.op1);
            std::string tyStr = cmpTy ? llvmType(cmpTy) : "double";
            os << "  %v" << inst.result << " = fcmp ogt " << tyStr << " "
               << formatOperand(inst.op1, cmpTy) << ", " << formatOperand(inst.op2, cmpTy) << "\n";
            break;
        }
        case ir::Opcode::FCmpGe: {
            auto cmpTy = getValueType(inst.op1);
            std::string tyStr = cmpTy ? llvmType(cmpTy) : "double";
            os << "  %v" << inst.result << " = fcmp oge " << tyStr << " "
               << formatOperand(inst.op1, cmpTy) << ", " << formatOperand(inst.op2, cmpTy) << "\n";
            break;
        }

        case ir::Opcode::Alloca: {
            if (!skipAllocaZero_.count(inst.result)) {
                auto it = allocaLLVMTypes_.find(inst.result);
                std::string tyStr = (it != allocaLLVMTypes_.end()) ? it->second : llvmType(inst.type);
                std::string zVal = (inst.strImm == "__tamarin_region") ? "zeroinitializer" : zeroValue(inst.type);
                size_t align = computeSafeAccessAlign(inst.type, inst.result);
                os << "  store " << tyStr << " " << zVal << ", ptr %v" << inst.result
                   << ", align " << align << "\n";
            }
            break;
        }

        case ir::Opcode::Load: {
            auto isProvenNonNull = [&](ir::ValueId startVal) {
                std::unordered_set<ir::ValueId> visited;
                ir::ValueId cur = startVal;
                for (int depth = 0; depth < 16; ++depth) {
                    if (cur == ir::InvalidValue || !visited.insert(cur).second) return false;
                    if (!currentFn_) return false;
                    // Reference parameters (T&) are non-null by language contract; raw pointers (T*) are nullable.
                    for (const auto& p : currentFn_->params) {
                        if (p.valueId == cur) {
                            return p.type && p.type->isRef();
                        }
                    }
                    bool foundDef = false;
                    for (const auto& b : currentFn_->blocks) {
                        for (const auto& bi : b->instructions) {
                            if (bi.result == cur) {
                                foundDef = true;
                                if (bi.opcode == ir::Opcode::Alloca ||
                                    bi.opcode == ir::Opcode::GlobalPtr ||
                                    bi.opcode == ir::Opcode::ArrayAlloc ||
                                    bi.opcode == ir::Opcode::SoAArrayAlloc ||
                                    bi.opcode == ir::Opcode::SoAGetFieldPtr ||
                                    bi.opcode == ir::Opcode::RegionAlloc) {
                                    return true;
                                }
                                if (bi.opcode == ir::Opcode::GetFieldPtr ||
                                    bi.opcode == ir::Opcode::GetArrayElemPtr ||
                                    bi.opcode == ir::Opcode::VariantPayloadPtr ||
                                    bi.opcode == ir::Opcode::GetVTablePtr) {
                                    if (bi.opcode == ir::Opcode::GetArrayElemPtr) {
                                        auto bt = getValueType(bi.op1);
                                        if (bt && bt->isArrayView()) return true;
                                    }
                                    cur = bi.op1;
                                    break;
                                }
                                return false;
                            }
                        }
                        if (foundDef) break;
                    }
                    if (!foundDef) return false;
                }
                return false;
            };
            bool knownNonNull = isProvenNonNull(inst.op1);
            if (!knownNonNull) {
                uint32_t chkId = memOpId_++;
                os << "  %null_deref_" << chkId << " = icmp eq ptr %v" << inst.op1 << ", null\n";
                os << "  br i1 %null_deref_" << chkId << ", label %null_bad_" << chkId
                   << ", label %null_ok_" << chkId << "\n";
                os << "null_bad_" << chkId << ":\n";
                os << "  call void @__tamarin_null_error()\n";
                os << "  unreachable\n";
                os << "null_ok_" << chkId << ":\n";
                currentBlockEndLabel_ = "null_ok_" + std::to_string(chkId);
            }
            auto loadedTy = inst.type ? llvmType(inst.type) : "i32";
            size_t align = computeSafeAccessAlign(inst.type, inst.op1);
            os << "  %v" << inst.result << " = load " << loadedTy
               << ", ptr %v" << inst.op1 << ", align " << align << "\n";
            break;
        }

        case ir::Opcode::Store: {
            auto isProvenNonNullDst = [&](ir::ValueId startVal) {
                std::unordered_set<ir::ValueId> visited;
                ir::ValueId cur = startVal;
                for (int depth = 0; depth < 16; ++depth) {
                    if (cur == ir::InvalidValue || !visited.insert(cur).second) return false;
                    if (!currentFn_) return false;
                    for (const auto& p : currentFn_->params) {
                        if (p.valueId == cur) {
                            return p.type && p.type->isRef();
                        }
                    }
                    bool foundDef = false;
                    for (const auto& b : currentFn_->blocks) {
                        for (const auto& bi : b->instructions) {
                            if (bi.result == cur) {
                                foundDef = true;
                                if (bi.opcode == ir::Opcode::Alloca ||
                                    bi.opcode == ir::Opcode::GlobalPtr ||
                                    bi.opcode == ir::Opcode::ArrayAlloc ||
                                    bi.opcode == ir::Opcode::SoAArrayAlloc ||
                                    bi.opcode == ir::Opcode::SoAGetFieldPtr ||
                                    bi.opcode == ir::Opcode::RegionAlloc) {
                                    return true;
                                }
                                if (bi.opcode == ir::Opcode::GetFieldPtr ||
                                    bi.opcode == ir::Opcode::GetArrayElemPtr ||
                                    bi.opcode == ir::Opcode::VariantPayloadPtr ||
                                    bi.opcode == ir::Opcode::GetVTablePtr) {
                                    if (bi.opcode == ir::Opcode::GetArrayElemPtr) {
                                        auto bt = getValueType(bi.op1);
                                        if (bt && bt->isArrayView()) return true;
                                    }
                                    cur = bi.op1;
                                    break;
                                }
                                return false;
                            }
                        }
                        if (foundDef) break;
                    }
                    if (!foundDef) return false;
                }
                return false;
            };
            bool knownNonNullDst = isProvenNonNullDst(inst.op1);
            if (!knownNonNullDst) {
                uint32_t chkId = memOpId_++;
                os << "  %null_store_" << chkId << " = icmp eq ptr %v" << inst.op1 << ", null\n";
                os << "  br i1 %null_store_" << chkId << ", label %null_sbad_" << chkId
                   << ", label %null_sok_" << chkId << "\n";
                os << "null_sbad_" << chkId << ":\n";
                os << "  call void @__tamarin_null_error()\n";
                os << "  unreachable\n";
                os << "null_sok_" << chkId << ":\n";
                currentBlockEndLabel_ = "null_sok_" + std::to_string(chkId);
            }
            auto valTy = getValueType(inst.op2);
            if (!valTy) valTy = inst.type;
            auto dstTy = getValueType(inst.op1);
            const sema::Type* dstArrayTy = nullptr;
            if (dstTy && dstTy->isArray()) {
                dstArrayTy = dstTy;
            } else if (dstTy && dstTy->isReference() && dstTy->elementType && dstTy->elementType->isArray() &&
                       isPointerValue_.count(inst.op1)) {
                // Distinguish GetFieldPtr / Alloca-array vs Alloca-of-ptr-to-array (only unwrap Reference when dst isn't an Alloca(ptr))
                bool isPtrSlot = false;
                if (currentFn_) {
                    for (const auto& b : currentFn_->blocks) {
                        for (const auto& bi : b->instructions) {
                            if (bi.result == inst.op1 && bi.opcode == ir::Opcode::Alloca &&
                                bi.type && bi.type->isReference()) {
                                isPtrSlot = true;
                                break;
                            }
                        }
                        if (isPtrSlot) break;
                    }
                }
                if (!isPtrSlot) {
                    dstArrayTy = dstTy->elementType;
                }
            }

            if (dstArrayTy && valTy && valTy->isArray() && isPointerValue_.count(inst.op2)) {
                // Fixed-array assignment from another array buffer.
                size_t dstBytes = dstArrayTy->size();
                size_t copyBytes = std::min(dstBytes, valTy->size());
                if (copyBytes > 0) {
                    os << "  call void @llvm.memmove.p0.p0.i64(ptr %v" << inst.op1
                       << ", ptr %v" << inst.op2 << ", i64 " << copyBytes << ", i1 false)\n";
                }
                break;
            }
            if (dstArrayTy && valTy && valTy->isArrayView()) {
                // Fixed-array assignment from bounded slice/view with runtime length check.
                uint32_t chkId = boundsCheckId_++;
                int64_t expectedLen = dstArrayTy->arraySize >= 0 ? dstArrayTy->arraySize : 0;
                size_t copyBytes = dstArrayTy->size();
                os << "  %arr_cp_src_" << chkId << " = extractvalue { ptr, i64 } %v" << inst.op2 << ", 0\n";
                os << "  %arr_cp_len_" << chkId << " = extractvalue { ptr, i64 } %v" << inst.op2 << ", 1\n";
                os << "  %arr_cp_bad_" << chkId << " = icmp ne i64 %arr_cp_len_" << chkId << ", " << expectedLen << "\n";
                os << "  br i1 %arr_cp_bad_" << chkId << ", label %arr_assign_fail_" << chkId
                   << ", label %arr_assign_ok_" << chkId << ", !prof !1\n";
                os << "arr_assign_fail_" << chkId << ":\n";
                os << "  call void @__tamarin_bounds_error()\n";
                os << "  unreachable\n";
                os << "arr_assign_ok_" << chkId << ":\n";
                if (copyBytes > 0) {
                    os << "  call void @llvm.memmove.p0.p0.i64(ptr %v" << inst.op1
                       << ", ptr %arr_cp_src_" << chkId << ", i64 " << copyBytes << ", i1 false)\n";
                }
                currentBlockEndLabel_ = "arr_assign_ok_" + std::to_string(chkId);
                break;
            }

            std::string tyStr = "i32";
            // Keep loaded fixed-size arrays typed as aggregates; treat Task handles as ptr.
            bool isValPtr = isPointerValue_.count(inst.op2) ||
                            (valTy && (valTy->isReference() || valTy->isPointer() || valTy->isTask()));
            if (isValPtr) {
                tyStr = "ptr";
            } else if (valTy) {
                tyStr = llvmType(valTy);
            }
            std::string valStr = formatOperand(inst.op2, valTy);
            if (isValPtr && (valStr == "0" || valStr.empty())) valStr = "null";
            size_t align = computeSafeAccessAlign(isValPtr ? nullptr : valTy, inst.op1, isValPtr ? 8 : 1);
            if (isValPtr) align = 8;
            os << "  store " << tyStr << " " << valStr
               << ", ptr %v" << inst.op1 << ", align " << align << "\n";
            break;
        }

        case ir::Opcode::GetFieldPtr: {
            auto baseTy = getValueType(inst.op1);
            // Guard field GEP on nullable raw pointers before `inbounds` offset produces poison or raw AV.
            if (baseTy && baseTy->isPointer()) {
                uint32_t chkId = memOpId_++;
                os << "  %null_gfp_" << chkId << " = icmp eq ptr %v" << inst.op1 << ", null\n";
                os << "  br i1 %null_gfp_" << chkId << ", label %null_gbad_" << chkId
                   << ", label %null_gok_" << chkId << "\n";
                os << "null_gbad_" << chkId << ":\n";
                os << "  call void @__tamarin_null_error()\n";
                os << "  unreachable\n";
                os << "null_gok_" << chkId << ":\n";
                currentBlockEndLabel_ = "null_gok_" + std::to_string(chkId);
            }
            if (baseTy && baseTy->isReference()) baseTy = baseTy->elementType;
            if (baseTy && baseTy->isTuple()) {
                os << "  %v" << inst.result << " = getelementptr inbounds " << llvmType(baseTy)
                   << ", ptr %v" << inst.op1 << ", i32 0, i32 " << inst.intImm << "\n";
            } else if (!inst.strImm.empty() && inst.strImm.front() == '{') {
                os << "  %v" << inst.result << " = getelementptr inbounds " << inst.strImm
                   << ", ptr %v" << inst.op1 << ", i32 0, i32 " << inst.intImm << "\n";
            } else {
                std::string sName = inst.strImm.empty() ? "struct" : inst.strImm;
                os << "  %v" << inst.result << " = getelementptr inbounds %struct." << sName
                   << ", ptr %v" << inst.op1 << ", i32 0, i32 " << inst.intImm << "\n";
            }
            break;
        }

        case ir::Opcode::TagGet: {
            const sema::Type* eTy = (inst.type && inst.type->isEnum()) ? inst.type : getValueType(inst.op1);
            if (eTy && eTy->isReference()) eTy = eTy->elementType;
            if (eTy && eTy->isNicheOptimized) {
                if (isPointerValue_.count(inst.op1)) {
                    os << "  %v" << inst.result << "_nptr = load i64, ptr %v" << inst.op1 << ", align 8\n";
                    os << "  %v" << inst.result << "_cmp = icmp eq i64 %v" << inst.result << "_nptr, 0\n";
                } else {
                    os << "  %v" << inst.result << "_cmp = icmp eq i64 " << formatOperand(inst.op1) << ", 0\n";
                }
                os << "  %v" << inst.result << " = select i1 %v" << inst.result << "_cmp, i32 1, i32 0\n";
            } else {
                os << "  %v" << inst.result << " = load i32, ptr %v" << inst.op1 << ", align 4\n";
            }
            break;
        }

        case ir::Opcode::TagSet: {
            const sema::Type* eTy = (inst.type && inst.type->isEnum()) ? inst.type : getValueType(inst.op1);
            if (eTy && eTy->isReference()) eTy = eTy->elementType;
            if (eTy && eTy->isNicheOptimized) {
                if (inst.intImm == 1) {
                    os << "  store i64 0, ptr %v" << inst.op1 << ", align 8\n";
                }
            } else {
                os << "  store i32 " << inst.intImm << ", ptr %v" << inst.op1 << ", align 4\n";
            }
            break;
        }

        case ir::Opcode::VariantPayloadPtr: {
            const sema::Type* eTy = (inst.type && inst.type->isEnum()) ? inst.type : getValueType(inst.op1);
            if (eTy && eTy->isReference()) eTy = eTy->elementType;
            if (eTy && eTy->isNicheOptimized) {
                os << "  %v" << inst.result << " = getelementptr i8, ptr %v" << inst.op1 << ", i64 0\n";
            } else {
                size_t align = eTy ? eTy->maxPayloadAlignment : 4;
                size_t payloadOffset = std::max((size_t)4, align);
                size_t totalOffset = payloadOffset + inst.intImm2;
                os << "  %v" << inst.result << " = getelementptr inbounds i8, ptr %v" << inst.op1
                   << ", i64 " << totalOffset << "\n";
            }
            break;
        }

        case ir::Opcode::Jump: {
            os << "  br label %" << inst.label1;
            LoopMetaKey key{inst.unrollCount, inst.vectorizeWidth, inst.interleaveCount, inst.vectorizeEnable};
            if (key.hasHints()) {
                auto it = loopMetadataMap_.find(key);
                if (it == loopMetadataMap_.end()) {
                    int32_t nextId = 100 + static_cast<int32_t>(loopMetadataMap_.size());
                    it = loopMetadataMap_.emplace(key, nextId).first;
                }
                os << ", !llvm.loop !" << it->second;
            }
            os << "\n";
            break;
        }

        case ir::Opcode::Branch: {
            os << "  br i1 " << formatOperand(inst.op1) << ", label %" << inst.label1
               << ", label %" << inst.label2;
            LoopMetaKey key{inst.unrollCount, inst.vectorizeWidth, inst.interleaveCount, inst.vectorizeEnable};
            if (key.hasHints()) {
                auto it = loopMetadataMap_.find(key);
                if (it == loopMetadataMap_.end()) {
                    int32_t nextId = 100 + static_cast<int32_t>(loopMetadataMap_.size());
                    it = loopMetadataMap_.emplace(key, nextId).first;
                }
                os << ", !llvm.loop !" << it->second;
            }
            os << "\n";
            break;
        }

        case ir::Opcode::Switch: {
            auto valTy = getValueType(inst.op1);
            std::string tyStr = (valTy && (valTy->isInteger() || valTy->isBool())) ? llvmType(valTy) : "i32";
            os << "  switch " << tyStr << " " << formatOperand(inst.op1, valTy)
               << ", label %" << inst.label1 << " [\n";
            for (const auto& [caseVal, caseLabel] : inst.switchCases) {
                os << "    " << tyStr << " " << caseVal << ", label %" << caseLabel << "\n";
            }
            os << "  ]\n";
            break;
        }

        case ir::Opcode::Return:
            if (inst.op1 != ir::InvalidValue) {
                const sema::Type* fnRetTy = (currentFn_ && currentFn_->returnType) ? currentFn_->returnType : getValueType(inst.op1);
                bool isRetPtr = (fnRetTy && (fnRetTy->isPointer() || fnRetTy->isReference() || fnRetTy->isTask())) ||
                                (!fnRetTy && isPointerValue_.count(inst.op1));
                std::string opStr = formatOperand(inst.op1, fnRetTy);
                if (isRetPtr && (opStr == "0" || opStr.empty())) opStr = "null";

                if (currentFn_ && isCABIFunction(*currentFn_)) {
                    CABIArgSpec retSpec = classifyCABIReturn(fnRetTy);
                    if (retSpec.kind == CABIKind::SRet) {
                        os << "  store " << retSpec.structIRType << " " << opStr
                           << ", ptr %cabi_sret_out, align " << retSpec.structAlign << "\n";
                        os << "  ret void\n";
                        break;
                    } else if (retSpec.kind == CABIKind::CoerceSingle || retSpec.kind == CABIKind::CoercePair) {
                        uint32_t rId = callOpId_++;
                        size_t align = std::max<size_t>(8, retSpec.structAlign);
                        size_t bufBytes = std::max<size_t>(16, retSpec.structSize);
                        const int clangMaj = getClangMajorVersion();
                        emitLifetimeCall(os, true, clangMaj, bufBytes, "%cabi_ret_tmp");
                        os << "  store " << retSpec.structIRType << " " << opStr
                           << ", ptr %cabi_ret_tmp, align " << align << "\n";
                        if (retSpec.kind == CABIKind::CoercePair) {
                            os << "  %ret_lo_" << rId << " = load " << retSpec.primaryType
                               << ", ptr %cabi_ret_tmp, align " << align << "\n";
                            os << "  %ret_hi_p_" << rId << " = getelementptr inbounds i8, ptr %cabi_ret_tmp, i64 8\n";
                            os << "  %ret_hi_" << rId << " = load " << retSpec.secondaryType
                               << ", ptr %ret_hi_p_" << rId << ", align 8\n";
                            emitLifetimeCall(os, false, clangMaj, bufBytes, "%cabi_ret_tmp");
                            std::string pairTy = "{ " + retSpec.primaryType + ", " + retSpec.secondaryType + " }";
                            os << "  %ret_p0_" << rId << " = insertvalue " << pairTy << " undef, "
                               << retSpec.primaryType << " %ret_lo_" << rId << ", 0\n";
                            os << "  %ret_p1_" << rId << " = insertvalue " << pairTy << " %ret_p0_" << rId
                               << ", " << retSpec.secondaryType << " %ret_hi_" << rId << ", 1\n";
                            os << "  ret " << pairTy << " %ret_p1_" << rId << "\n";
                        } else {
                            os << "  %ret_c_" << rId << " = load " << retSpec.primaryType
                               << ", ptr %cabi_ret_tmp, align " << align << "\n";
                            emitLifetimeCall(os, false, clangMaj, bufBytes, "%cabi_ret_tmp");
                            os << "  ret " << retSpec.primaryType << " %ret_c_" << rId << "\n";
                        }
                        break;
                    }
                }

                std::string tyStr = isRetPtr ? "ptr" : (fnRetTy ? llvmType(fnRetTy) : "i32");
                os << "  ret " << tyStr << " " << opStr << "\n";
            } else {
                os << "  ret void\n";
            }
            break;

        case ir::Opcode::Call: {
            if (inst.op1 != ir::InvalidValue) {
                uint32_t cId = inst.result != ir::InvalidValue ? inst.result : (callOpId_++);
                os << "  %callee_fn_" << cId << " = extractvalue { ptr, ptr } %v" << inst.op1 << ", 0\n";
                os << "  %callee_env_" << cId << " = extractvalue { ptr, ptr } %v" << inst.op1 << ", 1\n";
                os << "  ";
                if (inst.result != ir::InvalidValue) {
                    os << "%v" << inst.result << " = ";
                }
                std::string retLL = (inst.type && (inst.type->isReference() || inst.type->isPointer() || inst.type->isTask()))
                                    ? "ptr" : llvmType(inst.type);
                os << "call " << retLL << " %callee_fn_" << cId << "(ptr %callee_env_" << cId;
                for (size_t i = 0; i < inst.callArgs.size(); ++i) {
                    os << ", ";
                    auto argTy = getValueType(inst.callArgs[i]);
                    std::string tyStr = "i32";
                    if (isPointerValue_.count(inst.callArgs[i]) || (argTy && (argTy->isReference() || argTy->isPointer() || argTy->isTask()))) {
                        tyStr = "ptr";
                    } else if (argTy) {
                        tyStr = llvmType(argTy);
                    }
                    os << tyStr << " " << formatOperand(inst.callArgs[i], argTy);
                }
                os << ")\n";
            } else {
                if (inst.strImm == "sqrtf" && inst.callArgs.size() == 1) {
                    auto argTy = getValueType(inst.callArgs[0]);
                    os << "  ";
                    if (inst.result != ir::InvalidValue) {
                        os << "%v" << inst.result << " = ";
                    }
                    os << "call float @llvm.sqrt.f32(float " << formatOperand(inst.callArgs[0], argTy) << ")\n";
                    break;
                }
                if (inst.strImm == "sqrt" && inst.callArgs.size() == 1) {
                    auto argTy = getValueType(inst.callArgs[0]);
                    os << "  ";
                    if (inst.result != ir::InvalidValue) {
                        os << "%v" << inst.result << " = ";
                    }
                    os << "call double @llvm.sqrt.f64(double " << formatOperand(inst.callArgs[0], argTy) << ")\n";
                    break;
                }
                const ir::IRFunction* targetFn = nullptr;
                auto fnIt = functionMap_.find(inst.strImm);
                if (fnIt != functionMap_.end()) {
                    targetFn = fnIt->second;
                }
                const bool isCABI = targetFn && isCABIFunction(*targetFn);
                const sema::Type* retTy = (targetFn && targetFn->returnType) ? targetFn->returnType : inst.type;
                const CABIArgSpec retSpec = isCABI ? classifyCABIReturn(retTy) : CABIArgSpec{};
                const int clangMaj = getClangMajorVersion();

                struct ScopedTempAlloca {
                    std::string name;
                    size_t bytes;
                };
                std::vector<ScopedTempAlloca> callLifetimeTemps;
                std::vector<std::string> argTokens;

                std::string sretName;
                if (retSpec.kind == CABIKind::SRet) {
                    uint32_t sId = callOpId_++;
                    sretName = "%cabi_sret_" + std::to_string(sId);
                    size_t sBytes = std::max<size_t>(1, retSpec.structSize);
                    os << ";ALLOCA:" << sretName << " = alloca " << retSpec.structIRType
                       << ", align " << retSpec.structAlign << "\n";
                    emitLifetimeCall(os, true, clangMaj, sBytes, sretName);
                    callLifetimeTemps.push_back({sretName, sBytes});
                    argTokens.push_back("ptr noalias sret(" + retSpec.structIRType + ") align " +
                                        std::to_string(retSpec.structAlign) + " " + sretName);
                }

                for (size_t i = 0; i < inst.callArgs.size(); ++i) {
                    const sema::Type* expectedParamTy = (targetFn && i < targetFn->params.size()) ? targetFn->params[i].type : nullptr;
                    auto argTy = getValueType(inst.callArgs[i]);
                    if (!argTy && expectedParamTy) argTy = expectedParamTy;
                    const sema::Type* effTy = expectedParamTy ? expectedParamTy : argTy;
                    const CABIArgSpec pSpec = isCABI ? classifyCABIParam(effTy) : CABIArgSpec{};

                    if (pSpec.kind == CABIKind::IndirectPtr) {
                        uint32_t tmpId = callOpId_++;
                        std::string argBuf = "%cabi_arg_" + std::to_string(tmpId);
                        size_t aBytes = std::max<size_t>(1, pSpec.structSize);
                        os << ";ALLOCA:" << argBuf << " = alloca " << pSpec.structIRType
                           << ", align " << pSpec.structAlign << "\n";
                        emitLifetimeCall(os, true, clangMaj, aBytes, argBuf);
                        callLifetimeTemps.push_back({argBuf, aBytes});
                        if (isPointerValue_.count(inst.callArgs[i])) {
                            os << "  call void @llvm.memcpy.p0.p0.i64(ptr " << argBuf
                               << ", ptr %v" << inst.callArgs[i] << ", i64 " << aBytes << ", i1 false)\n";
                        } else {
                            os << "  store " << pSpec.structIRType << " " << formatOperand(inst.callArgs[i], argTy)
                               << ", ptr " << argBuf << ", align " << pSpec.structAlign << "\n";
                        }
                        if (pSpec.useByVal) {
                            argTokens.push_back("ptr byval(" + pSpec.structIRType + ") align " +
                                                std::to_string(pSpec.structAlign) + " " + argBuf);
                        } else {
                            argTokens.push_back("ptr " + argBuf);
                        }
                    } else if (pSpec.kind == CABIKind::CoerceSingle || pSpec.kind == CABIKind::CoercePair) {
                        uint32_t tmpId = callOpId_++;
                        size_t align = std::max<size_t>(8, pSpec.structAlign);
                        size_t bufBytes = std::max<size_t>(16, pSpec.structSize);
                        std::string srcPtr;
                        bool canReadDirectly = isPointerValue_.count(inst.callArgs[i]) && pSpec.structSize >= 16;
                        if (canReadDirectly) {
                            srcPtr = "%v" + std::to_string(inst.callArgs[i]);
                        } else {
                            srcPtr = "%cabi_arg_" + std::to_string(tmpId);
                            os << ";ALLOCA:" << srcPtr << " = alloca [" << bufBytes << " x i8], align " << align << "\n";
                            emitLifetimeCall(os, true, clangMaj, bufBytes, srcPtr);
                            callLifetimeTemps.push_back({srcPtr, bufBytes});
                            if (isPointerValue_.count(inst.callArgs[i])) {
                                os << "  call void @llvm.memcpy.p0.p0.i64(ptr " << srcPtr
                                   << ", ptr %v" << inst.callArgs[i] << ", i64 " << pSpec.structSize << ", i1 false)\n";
                            } else {
                                os << "  store " << pSpec.structIRType << " " << formatOperand(inst.callArgs[i], argTy)
                                   << ", ptr " << srcPtr << ", align " << align << "\n";
                            }
                        }
                        if (pSpec.kind == CABIKind::CoercePair) {
                            os << "  %cabi_lo_" << tmpId << " = load " << pSpec.primaryType << ", ptr " << srcPtr << ", align " << align << "\n";
                            os << "  %cabi_hp_" << tmpId << " = getelementptr inbounds i8, ptr " << srcPtr << ", i64 8\n";
                            os << "  %cabi_hi_" << tmpId << " = load " << pSpec.secondaryType << ", ptr %cabi_hp_" << tmpId << ", align 8\n";
                            argTokens.push_back(pSpec.primaryType + " %cabi_lo_" + std::to_string(tmpId));
                            argTokens.push_back(pSpec.secondaryType + " %cabi_hi_" + std::to_string(tmpId));
                        } else {
                            os << "  %cabi_c_" << tmpId << " = load " << pSpec.primaryType << ", ptr " << srcPtr << ", align " << align << "\n";
                            argTokens.push_back(pSpec.primaryType + " %cabi_c_" + std::to_string(tmpId));
                        }
                    } else if (targetFn && targetFn->isVariadic && i >= targetFn->params.size()) {
                        bool isArgPtr = isPointerValue_.count(inst.callArgs[i]) ||
                                        (effTy && (effTy->isReference() || effTy->isPointer() || effTy->isTask()));
                        std::string tyStr = isArgPtr ? "ptr" : (argTy ? llvmType(argTy) : "i32");
                        std::string valStr = formatOperand(inst.callArgs[i], argTy);
                        if (isArgPtr && (valStr == "0" || valStr.empty())) valStr = "null";
                        if (tyStr == "float") {
                            uint32_t pId = callOpId_++;
                            std::string prom = "%varg_f_" + std::to_string(pId);
                            os << "  " << prom << " = fpext float " << valStr << " to double\n";
                            argTokens.push_back("double " + prom);
                        } else if (tyStr == "i1" || tyStr == "i8" || tyStr == "i16") {
                            uint32_t pId = callOpId_++;
                            std::string prom = "%varg_i_" + std::to_string(pId);
                            bool isUnsigned = !effTy || effTy->isBool() ||
                                              effTy->kind == sema::TypeKind::U8 || effTy->kind == sema::TypeKind::U16;
                            os << "  " << prom << " = " << (isUnsigned ? "zext " : "sext ")
                               << tyStr << " " << valStr << " to i32\n";
                            argTokens.push_back("i32 " + prom);
                        } else {
                            argTokens.push_back(tyStr + " " + valStr);
                        }
                    } else if (pSpec.kind == CABIKind::ZeroExtBool) {
                        argTokens.push_back("i1 zeroext " + formatOperand(inst.callArgs[i], argTy));
                    } else {
                        std::string tyStr = "i32";
                        bool isArgPtr = isPointerValue_.count(inst.callArgs[i]) ||
                                        (effTy && (effTy->isReference() || effTy->isPointer() || effTy->isTask()));
                        if (isArgPtr) {
                            tyStr = "ptr";
                        } else if (argTy) {
                            tyStr = llvmType(argTy);
                        }
                        std::string valStr = formatOperand(inst.callArgs[i], argTy);
                        if (isArgPtr && (valStr == "0" || valStr.empty())) valStr = "null";
                        argTokens.push_back(tyStr + " " + valStr);
                    }
                }

                std::string callRetLL;
                bool needUnboxRet = (retSpec.kind == CABIKind::CoerceSingle || retSpec.kind == CABIKind::CoercePair);
                std::string rawCallRes;
                if (retSpec.kind == CABIKind::SRet) {
                    callRetLL = "void";
                } else if (retSpec.kind == CABIKind::ZeroExtBool) {
                    callRetLL = "zeroext i1";
                    if (inst.result != ir::InvalidValue) rawCallRes = "%v" + std::to_string(inst.result);
                } else if (retSpec.kind == CABIKind::CoerceSingle) {
                    callRetLL = retSpec.primaryType;
                    if (inst.result != ir::InvalidValue) rawCallRes = "%cabi_rawret_" + std::to_string(inst.result);
                } else if (retSpec.kind == CABIKind::CoercePair) {
                    callRetLL = "{ " + retSpec.primaryType + ", " + retSpec.secondaryType + " }";
                    if (inst.result != ir::InvalidValue) rawCallRes = "%cabi_rawret_" + std::to_string(inst.result);
                } else {
                    callRetLL = (inst.type && (inst.type->isReference() || inst.type->isPointer() || inst.type->isTask()))
                                ? "ptr" : llvmType(inst.type);
                    if (inst.result != ir::InvalidValue) rawCallRes = "%v" + std::to_string(inst.result);
                }

                os << "  ";
                if (!rawCallRes.empty()) {
                    os << rawCallRes << " = ";
                }
                os << "call " << callRetLL;
                if (targetFn && targetFn->isVariadic) {
                    std::vector<std::string> fixedParamTypes;
                    if (retSpec.kind == CABIKind::SRet) {
                        fixedParamTypes.push_back("ptr");
                    }
                    for (const auto& fp : targetFn->params) {
                        const sema::Type* fpTy = fp.type;
                        const CABIArgSpec fpSpec = isCABI ? classifyCABIParam(fpTy) : CABIArgSpec{};
                        if (fpSpec.kind == CABIKind::CoercePair) {
                            fixedParamTypes.push_back(fpSpec.primaryType);
                            fixedParamTypes.push_back(fpSpec.secondaryType);
                        } else if (fpSpec.kind == CABIKind::CoerceSingle) {
                            fixedParamTypes.push_back(fpSpec.primaryType);
                        } else if (fpSpec.kind == CABIKind::IndirectPtr ||
                                   (fpTy && (fpTy->isReference() || fpTy->isPointer() || fpTy->isTask()))) {
                            fixedParamTypes.push_back("ptr");
                        } else if (fpSpec.kind == CABIKind::ZeroExtBool) {
                            fixedParamTypes.push_back("i1");
                        } else {
                            fixedParamTypes.push_back(llvmType(fpTy));
                        }
                    }
                    os << " (";
                    for (size_t fi = 0; fi < fixedParamTypes.size(); ++fi) {
                        if (fi > 0) os << ", ";
                        os << fixedParamTypes[fi];
                    }
                    if (!fixedParamTypes.empty()) os << ", ";
                    os << "...)";
                }
                os << " @" << inst.strImm << "(";
                for (size_t i = 0; i < argTokens.size(); ++i) {
                    if (i > 0) os << ", ";
                    os << argTokens[i];
                }
                os << ")\n";

                if (retSpec.kind == CABIKind::SRet && inst.result != ir::InvalidValue) {
                    os << "  %v" << inst.result << " = load " << retSpec.structIRType
                       << ", ptr " << sretName << ", align " << retSpec.structAlign << "\n";
                } else if (needUnboxRet && inst.result != ir::InvalidValue) {
                    uint32_t uId = callOpId_++;
                    size_t align = std::max<size_t>(8, retSpec.structAlign);
                    size_t bufBytes = std::max<size_t>(16, retSpec.structSize);
                    std::string retTmp = "%cabi_cret_" + std::to_string(uId);
                    os << ";ALLOCA:" << retTmp << " = alloca [" << bufBytes << " x i8], align " << align << "\n";
                    emitLifetimeCall(os, true, clangMaj, bufBytes, retTmp);
                    if (retSpec.kind == CABIKind::CoercePair) {
                        std::string pairTy = "{ " + retSpec.primaryType + ", " + retSpec.secondaryType + " }";
                        os << "  %cret_lo_" << uId << " = extractvalue " << pairTy << " " << rawCallRes << ", 0\n";
                        os << "  %cret_hi_" << uId << " = extractvalue " << pairTy << " " << rawCallRes << ", 1\n";
                        os << "  store " << retSpec.primaryType << " %cret_lo_" << uId << ", ptr " << retTmp << ", align " << align << "\n";
                        os << "  %cret_hp_" << uId << " = getelementptr inbounds i8, ptr " << retTmp << ", i64 8\n";
                        os << "  store " << retSpec.secondaryType << " %cret_hi_" << uId << ", ptr %cret_hp_" << uId << ", align 8\n";
                    } else {
                        os << "  store " << retSpec.primaryType << " " << rawCallRes << ", ptr " << retTmp << ", align " << align << "\n";
                    }
                    os << "  %v" << inst.result << " = load " << retSpec.structIRType
                       << ", ptr " << retTmp << ", align " << retSpec.structAlign << "\n";
                    emitLifetimeCall(os, false, clangMaj, bufBytes, retTmp);
                }

                for (auto it = callLifetimeTemps.rbegin(); it != callLifetimeTemps.rend(); ++it) {
                    emitLifetimeCall(os, false, clangMaj, it->bytes, it->name);
                }
            }
            break;
        }

        case ir::Opcode::FunctionPtr: {
            os << "  %raw_fn_" << inst.result << " = getelementptr i8, ptr @" << inst.strImm << ", i64 0\n";
            os << "  %f0_" << inst.result << " = insertvalue { ptr, ptr } undef, ptr %raw_fn_" << inst.result << ", 0\n";
            if (inst.op1 != ir::InvalidValue) {
                os << "  %v" << inst.result << " = insertvalue { ptr, ptr } %f0_" << inst.result << ", ptr %v" << inst.op1 << ", 1\n";
            } else {
                os << "  %v" << inst.result << " = insertvalue { ptr, ptr } %f0_" << inst.result << ", ptr null, 1\n";
            }
            break;
        }

        case ir::Opcode::GlobalPtr: {
            os << "  %v" << inst.result << " = getelementptr i8, ptr @" << inst.strImm << ", i64 0\n";
            break;
        }

        case ir::Opcode::ArrayAlloc: {
            auto elemTy = inst.type && inst.type->elementType ? inst.type->elementType : nullptr;
            int64_t count = inst.intImm >= 0 ? inst.intImm : 0;
            if (count > 0) {
                int64_t byteSize = count * (elemTy ? elemTy->size() : 4);
                os << "  call void @llvm.memset.p0.i64(ptr %v" << inst.result
                   << ", i8 0, i64 " << byteSize << ", i1 false)\n";
            }
            break;
        }

        case ir::Opcode::GetArrayElemPtr: {
            auto elemTy = inst.type;
            std::string elemStr = elemTy ? llvmType(elemTy) : "i32";
            auto arrTy = getValueType(inst.op1);
            auto idxTy = getValueType(inst.op2);
            std::string idxTyStr = idxTy ? llvmType(idxTy) : "i64";

            if (arrTy && arrTy->isArrayView()) {
                os << "  %arr_ptr_gep_" << inst.result << " = extractvalue { ptr, i64 } %v" << inst.op1 << ", 0\n";
                os << "  %v" << inst.result << " = getelementptr inbounds " << elemStr << ", ptr %arr_ptr_gep_"
                   << inst.result << ", " << idxTyStr << " " << formatOperand(inst.op2, idxTy) << "\n";
            } else {
                if (arrTy && arrTy->isPointer()) {
                    uint32_t chkId = memOpId_++;
                    os << "  %null_agep_" << chkId << " = icmp eq ptr %v" << inst.op1 << ", null\n";
                    os << "  br i1 %null_agep_" << chkId << ", label %null_abad_" << chkId
                       << ", label %null_aok_" << chkId << "\n";
                    os << "null_abad_" << chkId << ":\n";
                    os << "  call void @__tamarin_null_error()\n";
                    os << "  unreachable\n";
                    os << "null_aok_" << chkId << ":\n";
                    currentBlockEndLabel_ = "null_aok_" + std::to_string(chkId);
                }
                os << "  %v" << inst.result << " = getelementptr inbounds " << elemStr << ", ptr %v"
                   << inst.op1 << ", " << idxTyStr << " " << formatOperand(inst.op2, idxTy) << "\n";
            }
            break;
        }

        case ir::Opcode::ArrayLoad: {
            auto elemTy = inst.type;
            std::string elemStr = elemTy ? llvmType(elemTy) : "i32";
            auto arrTy = getValueType(inst.op1);
            auto idxTy = getValueType(inst.op2);
            std::string idxTyStr = idxTy ? llvmType(idxTy) : "i64";

            size_t align = (arrTy && arrTy->isArrayView())
                ? std::min<size_t>(16, elemTy ? std::max<size_t>(1, elemTy->alignment()) : 4)
                : computeSafeAccessAlign(elemTy, inst.op1, 1);
            if (elemTy && align > 1 && (elemTy->size() == 0 || elemTy->size() % align != 0)) {
                align = std::min<size_t>(align, 1);
            }

            if (arrTy && arrTy->isArrayView()) {
                os << "  %arr_ptr_" << inst.result << " = extractvalue { ptr, i64 } %v" << inst.op1 << ", 0\n";
                os << "  %gep_" << inst.result << " = getelementptr inbounds " << elemStr << ", ptr %arr_ptr_"
                   << inst.result << ", " << idxTyStr << " " << formatOperand(inst.op2, idxTy) << "\n";
            } else {
                os << "  %gep_" << inst.result << " = getelementptr inbounds " << elemStr << ", ptr %v"
                   << inst.op1 << ", " << idxTyStr << " " << formatOperand(inst.op2, idxTy) << "\n";
            }
            os << "  %v" << inst.result << " = load " << elemStr << ", ptr %gep_" << inst.result << ", align " << align << "\n";
            break;
        }

        case ir::Opcode::ArrayStore: {
            uint32_t gepId = gepStoreId_++;
            auto arrTy = getValueType(inst.op1);
            auto valTy = getValueType(inst.op3);
            auto elemTy = (arrTy && arrTy->elementType) ? arrTy->elementType : (valTy ? valTy : nullptr);
            std::string elemStr = elemTy ? llvmType(elemTy) : "i32";
            bool isValPtr = isPointerValue_.count(inst.op3) ||
                            (elemTy && (elemTy->isReference() || elemTy->isPointer() || elemTy->isTask())) ||
                            (valTy && (valTy->isReference() || valTy->isPointer() || valTy->isTask()));
            std::string valTyStr = "i32";
            if (isValPtr) {
                valTyStr = "ptr";
            } else if (valTy) {
                valTyStr = llvmType(valTy);
            } else {
                valTyStr = elemStr;
            }
            auto idxTy = getValueType(inst.op2);
            std::string idxTyStr = idxTy ? llvmType(idxTy) : "i64";
            size_t align = isValPtr ? 8
                : ((arrTy && arrTy->isArrayView())
                    ? std::min<size_t>(16, elemTy ? std::max<size_t>(1, elemTy->alignment()) : 4)
                    : computeSafeAccessAlign(elemTy, inst.op1, 1));
            if (!isValPtr && elemTy && align > 1 && (elemTy->size() == 0 || elemTy->size() % align != 0)) {
                align = 1;
            }

            if (arrTy && arrTy->isArrayView()) {
                os << "  %arr_ptr_st_" << gepId << " = extractvalue { ptr, i64 } %v" << inst.op1 << ", 0\n";
                os << "  %gep_store_" << gepId << " = getelementptr inbounds " << elemStr << ", ptr %arr_ptr_st_"
                   << gepId << ", " << idxTyStr << " " << formatOperand(inst.op2, idxTy) << "\n";
            } else {
                os << "  %gep_store_" << gepId << " = getelementptr inbounds " << elemStr << ", ptr %v"
                   << inst.op1 << ", " << idxTyStr << " " << formatOperand(inst.op2, idxTy) << "\n";
            }
            std::string valStr = formatOperand(inst.op3, valTy);
            if (isValPtr && (valStr == "0" || valStr.empty())) valStr = "null";
            if (!isValPtr && valTy && elemTy && valTy->isInteger() && elemTy->isInteger() && valTyStr != elemStr) {
                std::string convTmp = "%arr_st_conv_" + std::to_string(gepId);
                if (valTy->size() < elemTy->size()) {
                    const char* op = valTy->isSignedInteger() ? "sext" : "zext";
                    os << "  " << convTmp << " = " << op << " " << valTyStr << " " << valStr << " to " << elemStr << "\n";
                } else {
                    os << "  " << convTmp << " = trunc " << valTyStr << " " << valStr << " to " << elemStr << "\n";
                }
                valStr = convTmp;
                valTyStr = elemStr;
            }
            os << "  store " << valTyStr << " " << valStr
               << ", ptr %gep_store_" << gepId << ", align " << align << "\n";
            break;
        }

        case ir::Opcode::BoundsCheck: {
            auto arrTy = getValueType(inst.op2);
            if (arrTy && arrTy->isReference()) arrTy = arrTy->elementType;
            if (arrTy && !arrTy->isArrayView() && arrTy->arraySize < 0) {
                break;
            }
            uint32_t chkId = boundsCheckId_++;
            auto idxTy = getValueType(inst.op1);
            bool isSigned = !idxTy || idxTy->isSignedInteger();
            std::string idxTyStr = idxTy ? llvmType(idxTy) : "i32";
            std::string idxStr = formatOperand(inst.op1, idxTy);

            // Unsigned uge rejects negative signed indices in one compare; !prof !1 marks the trap cold.
            os << "  ; Array bounds validation\n";
            if (arrTy && arrTy->isArrayView()) {
                os << "  %chk_len64_" << chkId << " = extractvalue { ptr, i64 } %v" << inst.op2 << ", 1\n";
                std::string idx64 = idxStr;
                if (idxTyStr != "i64") {
                    if (isSigned) {
                        os << "  %chk_idx64_" << chkId << " = sext " << idxTyStr << " " << idxStr << " to i64\n";
                    } else {
                        os << "  %chk_idx64_" << chkId << " = zext " << idxTyStr << " " << idxStr << " to i64\n";
                    }
                    idx64 = "%chk_idx64_" + std::to_string(chkId);
                }
                os << "  %chk_fail_" << chkId << " = icmp uge i64 " << idx64 << ", %chk_len64_" << chkId << "\n";
            } else {
                int64_t fixedLen = (arrTy && arrTy->arraySize >= 0) ? arrTy->arraySize : 0;
                if (idxTyStr == "i32" && fixedLen <= INT32_MAX) {
                    os << "  %chk_fail_" << chkId << " = icmp uge i32 " << idxStr << ", " << fixedLen << "\n";
                } else if (idxTyStr == "i64") {
                    os << "  %chk_fail_" << chkId << " = icmp uge i64 " << idxStr << ", " << fixedLen << "\n";
                } else {
                    std::string idx64 = idxStr;
                    if (isSigned) {
                        os << "  %chk_idx64_" << chkId << " = sext " << idxTyStr << " " << idxStr << " to i64\n";
                    } else {
                        os << "  %chk_idx64_" << chkId << " = zext " << idxTyStr << " " << idxStr << " to i64\n";
                    }
                    idx64 = "%chk_idx64_" + std::to_string(chkId);
                    os << "  %chk_fail_" << chkId << " = icmp uge i64 " << idx64 << ", " << fixedLen << "\n";
                }
            }

            os << "  br i1 %chk_fail_" << chkId << ", label %bchk_fail_" << chkId << ", label %bchk_ok_" << chkId << ", !prof !1\n";
            os << "bchk_fail_" << chkId << ":\n";
            os << "  call void @__tamarin_bounds_error()\n";
            os << "  unreachable\n";
            os << "bchk_ok_" << chkId << ":\n";
            currentBlockEndLabel_ = "bchk_ok_" + std::to_string(chkId);
            break;
        }

        case ir::Opcode::GetLen: {
            auto arrTy = getValueType(inst.op1);
            if (arrTy && arrTy->isArrayView()) {
                os << "  %v" << inst.result << " = extractvalue { ptr, i64 } %v" << inst.op1 << ", 1\n";
            } else {
                int64_t len = (arrTy && arrTy->arraySize >= 0) ? arrTy->arraySize : 0;
                intConstants_[inst.result] = len;
            }
            break;
        }

        case ir::Opcode::MakeView: {
            os << "  %view0_" << inst.result << " = insertvalue { ptr, i64 } undef, ptr %v" << inst.op1 << ", 0\n";
            auto it = intConstants_.find(inst.op2);
            if (it != intConstants_.end()) {
                os << "  %v" << inst.result << " = insertvalue { ptr, i64 } %view0_" << inst.result
                   << ", i64 " << it->second << ", 1\n";
            } else {
                auto lenTy = getValueType(inst.op2);
                std::string lenTyStr = lenTy ? llvmType(lenTy) : "i64";
                if (lenTyStr == "i64") {
                    os << "  %v" << inst.result << " = insertvalue { ptr, i64 } %view0_" << inst.result
                       << ", i64 %v" << inst.op2 << ", 1\n";
                } else {
                    os << "  %len64_mk_" << inst.result << " = zext " << lenTyStr << " %v" << inst.op2 << " to i64\n";
                    os << "  %v" << inst.result << " = insertvalue { ptr, i64 } %view0_" << inst.result
                       << ", i64 %len64_mk_" << inst.result << ", 1\n";
                }
            }
            break;
        }

        case ir::Opcode::Cast: {
            auto fromTy = getValueType(inst.op1);
            auto toTy = inst.type;
            std::string fromTyStr = fromTy ? llvmType(fromTy) : "i32";
            std::string toTyStr = toTy ? llvmType(toTy) : "i32";
            std::string opStr = formatOperand(inst.op1, fromTy);

            bool isFromPtr = isPointerValue_.count(inst.op1) ||
                             (fromTy && (fromTy->isReference() || fromTy->isPointer() || fromTy->isTask()));
            bool isToPtr = (toTy && (toTy->isReference() || toTy->isPointer() || toTy->isTask()));
            if (isFromPtr) {
                fromTyStr = "ptr";
                if (opStr == "0" || opStr.empty()) opStr = "null";
            }
            if (isToPtr) toTyStr = "ptr";

            if (isFromPtr && isToPtr) {
                os << "  %v" << inst.result << " = bitcast ptr " << opStr << " to ptr\n";
            } else if (fromTy && fromTy->isArrayView() && isToPtr) {
                os << "  %v" << inst.result << " = extractvalue { ptr, i64 } " << opStr << ", 0\n";
            } else if (isFromPtr && toTy && (toTy->isInteger() || toTy->isHandle())) {
                os << "  %v" << inst.result << " = ptrtoint ptr " << opStr << " to " << toTyStr << "\n";
            } else if (fromTy && (fromTy->isInteger() || fromTy->isHandle() || fromTy->isBool()) && isToPtr) {
                if (opStr == "0" || opStr.empty()) {
                    os << "  %v" << inst.result << " = bitcast ptr null to ptr\n";
                } else {
                    os << "  %v" << inst.result << " = inttoptr " << fromTyStr << " " << opStr << " to ptr\n";
                }
            } else if (fromTy && fromTy->isEnum() && toTy && (toTy->isInteger() || toTy->isHandle())) {
                if (fromTy->isNicheOptimized) {
                    if (toTyStr == "i64") {
                        os << "  %v" << inst.result << " = add i64 " << opStr << ", 0\n";
                    } else if (toTy->size() > 8) {
                        os << "  %v" << inst.result << " = zext i64 " << opStr << " to " << toTyStr << "\n";
                    } else {
                        os << "  %v" << inst.result << " = trunc i64 " << opStr << " to " << toTyStr << "\n";
                    }
                } else {
                    os << "  %cast_etag_" << inst.result << " = extractvalue " << fromTyStr << " " << opStr << ", 0\n";
                    if (toTyStr == "i32") {
                        os << "  %v" << inst.result << " = add i32 %cast_etag_" << inst.result << ", 0\n";
                    } else if (toTy->size() > 4) {
                        os << "  %v" << inst.result << " = zext i32 %cast_etag_" << inst.result << " to " << toTyStr << "\n";
                    } else {
                        os << "  %v" << inst.result << " = trunc i32 %cast_etag_" << inst.result << " to " << toTyStr << "\n";
                    }
                }
            } else if (fromTyStr == toTyStr) {
                if (fromTy && fromTy->isArrayView()) {
                    os << "  %v_ptrtmp_" << inst.result << " = extractvalue { ptr, i64 } " << opStr << ", 0\n";
                    os << "  %v_lentmp_" << inst.result << " = extractvalue { ptr, i64 } " << opStr << ", 1\n";
                    os << "  %v_bld_" << inst.result << " = insertvalue { ptr, i64 } undef, ptr %v_ptrtmp_" << inst.result << ", 0\n";
                    os << "  %v" << inst.result << " = insertvalue { ptr, i64 } %v_bld_" << inst.result << ", i64 %v_lentmp_" << inst.result << ", 1\n";
                } else if ((fromTy && fromTy->isFloat()) || fromTyStr == "float" || fromTyStr == "double") {
                    os << "  %v" << inst.result << " = bitcast " << fromTyStr << " " << opStr << " to " << toTyStr << "\n";
                } else if ((fromTy && fromTy->isBool()) || fromTyStr == "i1") {
                    os << "  %v" << inst.result << " = xor i1 " << opStr << ", 0\n";
                } else if (fromTy && (fromTy->isInteger() || fromTy->isHandle())) {
                    os << "  %v" << inst.result << " = add " << fromTyStr << " " << opStr << ", 0\n";
                } else {
                    os << "  %v" << inst.result << " = select i1 true, " << fromTyStr << " " << opStr << ", " << toTyStr << " " << opStr << "\n";
                }
            } else if (fromTy && fromTy->isBool() && toTy && (toTy->isInteger() || toTy->isHandle())) {
                os << "  %v" << inst.result << " = zext i1 " << opStr << " to " << toTyStr << "\n";
            } else if (fromTy && (fromTy->isInteger() || fromTy->isHandle()) && toTy && toTy->isBool()) {
                os << "  %v" << inst.result << " = icmp ne " << fromTyStr << " " << opStr << ", 0\n";
            } else if (fromTy && fromTy->isFloat() && toTy && toTy->isBool()) {
                os << "  %v" << inst.result << " = fcmp one " << fromTyStr << " " << opStr << ", 0.0\n";
            } else if (fromTy && (fromTy->isInteger() || fromTy->isHandle()) && toTy && (toTy->isInteger() || toTy->isHandle())) {
                if (toTy->size() > fromTy->size()) {
                    if (fromTy->isSignedInteger()) {
                        os << "  %v" << inst.result << " = sext " << fromTyStr << " " << opStr << " to " << toTyStr << "\n";
                    } else {
                        os << "  %v" << inst.result << " = zext " << fromTyStr << " " << opStr << " to " << toTyStr << "\n";
                    }
                } else {
                    os << "  %v" << inst.result << " = trunc " << fromTyStr << " " << opStr << " to " << toTyStr << "\n";
                }
            } else if (fromTy && fromTy->isInteger() && toTy && toTy->isFloat()) {
                if (fromTy->isSignedInteger()) {
                    os << "  %v" << inst.result << " = sitofp " << fromTyStr << " " << opStr << " to " << toTyStr << "\n";
                } else {
                    os << "  %v" << inst.result << " = uitofp " << fromTyStr << " " << opStr << " to " << toTyStr << "\n";
                }
            } else if (fromTy && fromTy->isFloat() && toTy && toTy->isInteger()) {
                const char* fTag = (fromTyStr == "float") ? "f32" : "f64";
                const char* intr = toTy->isSignedInteger() ? "llvm.fptosi.sat" : "llvm.fptoui.sat";
                if ((fromTyStr == "float" || fromTyStr == "double") &&
                    (toTyStr == "i8" || toTyStr == "i16" || toTyStr == "i32" || toTyStr == "i64")) {
                    os << "  %v" << inst.result << " = call " << toTyStr << " @" << intr << "."
                       << toTyStr << "." << fTag << "(" << fromTyStr << " " << opStr << ")\n";
                } else if (toTy->isSignedInteger()) {
                    os << "  %v" << inst.result << " = fptosi " << fromTyStr << " " << opStr << " to " << toTyStr << "\n";
                } else {
                    os << "  %v" << inst.result << " = fptoui " << fromTyStr << " " << opStr << " to " << toTyStr << "\n";
                }
            } else if (fromTy && fromTy->isFloat() && toTy && toTy->isFloat()) {
                if (toTy->size() > fromTy->size()) {
                    os << "  %v" << inst.result << " = fpext " << fromTyStr << " " << opStr << " to " << toTyStr << "\n";
                } else {
                    os << "  %v" << inst.result << " = fptrunc " << fromTyStr << " " << opStr << " to " << toTyStr << "\n";
                }
            } else if ((fromTyStr == "i8" || fromTyStr == "i16" || fromTyStr == "i32" || fromTyStr == "i64" || fromTyStr == "i128") &&
                       (toTyStr == "i8" || toTyStr == "i16" || toTyStr == "i32" || toTyStr == "i64" || toTyStr == "i128")) {
                int fromBits = std::stoi(fromTyStr.substr(1));
                int toBits = std::stoi(toTyStr.substr(1));
                if (toBits > fromBits) {
                    if (fromTy && fromTy->isSignedInteger()) {
                        os << "  %v" << inst.result << " = sext " << fromTyStr << " " << opStr << " to " << toTyStr << "\n";
                    } else {
                        os << "  %v" << inst.result << " = zext " << fromTyStr << " " << opStr << " to " << toTyStr << "\n";
                    }
                } else if (toBits < fromBits) {
                    os << "  %v" << inst.result << " = trunc " << fromTyStr << " " << opStr << " to " << toTyStr << "\n";
                } else {
                    os << "  %v" << inst.result << " = add " << fromTyStr << " " << opStr << ", 0\n";
                }
            } else {
                os << "  %v" << inst.result << " = bitcast " << fromTyStr << " " << opStr << " to " << toTyStr << "\n";
            }
            break;
        }

        case ir::Opcode::Phi: {
            bool isPtr = isPointerValue_.count(inst.result) ||
                         (inst.type && (inst.type->isReference() || inst.type->isPointer() || inst.type->isTask())) ||
                         isPointerValue_.count(inst.op1) ||
                         isPointerValue_.count(inst.op2);
            if (!isPtr && !inst.switchCases.empty()) {
                for (const auto& sc : inst.switchCases) {
                    if (isPointerValue_.count(static_cast<ir::ValueId>(sc.first))) {
                        isPtr = true;
                        break;
                    }
                }
            }
            std::string resTy = isPtr ? "ptr" : (inst.type ? llvmType(inst.type) : "i32");
            if (isPtr) {
                isPointerValue_.insert(inst.result);
            }
            auto resolvePredLabel = [&](const std::string& lbl) -> const std::string& {
                auto it = blockEndLabels_.find(lbl);
                return (it != blockEndLabels_.end()) ? it->second : lbl;
            };
            os << "  %v" << inst.result << " = phi " << resTy;
            bool first = true;
            if (inst.op1 != ir::InvalidValue && !inst.label1.empty()) {
                std::string op1Str = formatOperand(inst.op1, isPtr ? nullptr : inst.type);
                if (isPtr && (op1Str == "0" || op1Str.empty())) op1Str = "null";
                os << " [ " << op1Str << ", %" << resolvePredLabel(inst.label1) << " ]";
                first = false;
            }
            if (inst.op2 != ir::InvalidValue && !inst.label2.empty()) {
                std::string op2Str = formatOperand(inst.op2, isPtr ? nullptr : inst.type);
                if (isPtr && (op2Str == "0" || op2Str.empty())) op2Str = "null";
                os << (first ? " [ " : ", [ ") << op2Str << ", %" << resolvePredLabel(inst.label2) << " ]";
                first = false;
            }
            for (const auto& sc : inst.switchCases) {
                auto valId = static_cast<ir::ValueId>(sc.first);
                std::string valStr = formatOperand(valId, isPtr ? nullptr : inst.type);
                if (isPtr && (valStr == "0" || valStr.empty())) valStr = "null";
                os << (first ? " [ " : ", [ ") << valStr << ", %" << resolvePredLabel(sc.second) << " ]";
                first = false;
            }
            os << "\n";
            break;
        }

        case ir::Opcode::GetVTablePtr: {
            os << "  %v" << inst.result << " = getelementptr inbounds ptr, ptr @_vtable_" << inst.strImm << ", i32 0\n";
            break;
        }

        case ir::Opcode::CallVirtual: {
            uint32_t cvId = inst.result != ir::InvalidValue ? inst.result : boundsCheckId_++;
            // Constructors and destructors mutate _vptr, so only the vtable slot load is invariant.
            os << "  %vptr_" << cvId << " = load ptr, ptr %v" << inst.op1 << ", align 8\n";
            os << "  %slot_ptr_" << cvId << " = getelementptr inbounds ptr, ptr %vptr_" << cvId << ", i32 " << inst.intImm << "\n";
            os << "  %fn_ptr_" << cvId << " = load ptr, ptr %slot_ptr_" << cvId << ", align 8, !invariant.load !0\n";
            os << "  ";
            if (inst.result != ir::InvalidValue) {
                os << "%v" << inst.result << " = ";
            }
            std::string retLL = (inst.type && (inst.type->isReference() || inst.type->isPointer() || inst.type->isTask()))
                                ? "ptr" : llvmType(inst.type);
            os << "call " << retLL << " %fn_ptr_" << cvId << "(";
            for (size_t i = 0; i < inst.callArgs.size(); ++i) {
                if (i > 0) os << ", ";
                auto argTy = getValueType(inst.callArgs[i]);
                std::string tyStr = "i32";
                bool isPtr = isPointerValue_.count(inst.callArgs[i]) ||
                             (argTy && (argTy->isReference() || argTy->isPointer() || argTy->isTask()));
                if (isPtr) {
                    tyStr = "ptr";
                } else if (argTy) {
                    tyStr = llvmType(argTy);
                }
                std::string valStr = formatOperand(inst.callArgs[i], argTy);
                if (isPtr && (valStr == "0" || valStr.empty())) valStr = "null";
                os << tyStr << " " << valStr;
            }
            os << ")\n";
            break;
        }

        // @layout(scan) SoA lowering: store structs as a tuple of contiguous per-field arrays { [N x F0], ... }.
        case ir::Opcode::SoAArrayAlloc: {
            auto elemTy = inst.type && inst.type->elementType ? inst.type->elementType : nullptr;
            size_t totalBytes = allocaStorageBytes(inst, elemTy);
            if (totalBytes > 0) {
                os << "  call void @llvm.memset.p0.i64(ptr %v" << inst.result
                   << ", i8 0, i64 " << totalBytes << ", i1 false)\n";
            }
            break;
        }

        case ir::Opcode::SoAGetFieldPtr: {
            auto arrTy = getValueType(inst.op1);
            if (arrTy && arrTy->isReference()) arrTy = arrTy->elementType;
            auto elemTy = arrTy && arrTy->elementType ? arrTy->elementType : nullptr;
            int64_t count = arrTy && arrTy->arraySize >= 0 ? arrTy->arraySize : 0;

            std::string bundleTy = "{ ";
            if (elemTy && elemTy->isRecord()) {
                for (size_t i = 0; i < elemTy->structFields.size(); ++i) {
                    if (i > 0) bundleTy += ", ";
                    bundleTy += "[" + std::to_string(count) + " x " + llvmType(elemTy->structFields[i].type) + "]";
                }
            }
            bundleTy += " }";

            // Bounds check on index op2 against count
            uint32_t chkId = boundsCheckId_++;
            auto idxTy = getValueType(inst.op2);
            bool isSigned = !idxTy || idxTy->isSignedInteger();
            std::string idxTyStr = idxTy ? llvmType(idxTy) : "i32";
            std::string idxStr = formatOperand(inst.op2, idxTy);

            std::string idx64 = idxStr;
            if (isSigned) {
                if (idxTyStr == "i32" && count <= INT32_MAX) {
                    os << "  %chk_fail_" << chkId << " = icmp uge i32 " << idxStr << ", " << count << "\n";
                    os << "  %chk_idx64_" << chkId << " = zext i32 " << idxStr << " to i64\n";
                    idx64 = "%chk_idx64_" + std::to_string(chkId);
                } else {
                    if (idxTyStr != "i64") {
                        os << "  %chk_idx64_" << chkId << " = sext " << idxTyStr << " " << idxStr << " to i64\n";
                        idx64 = "%chk_idx64_" + std::to_string(chkId);
                    }
                    os << "  %chk_fail_" << chkId << " = icmp uge i64 " << idx64 << ", " << count << "\n";
                }
            } else {
                if (idxTyStr == "i32" && count <= INT32_MAX) {
                    os << "  %chk_fail_" << chkId << " = icmp uge i32 " << idxStr << ", " << count << "\n";
                    os << "  %chk_idx64_" << chkId << " = zext i32 " << idxStr << " to i64\n";
                    idx64 = "%chk_idx64_" + std::to_string(chkId);
                } else {
                    if (idxTyStr != "i64") {
                        os << "  %chk_zext_" << chkId << " = zext " << idxTyStr << " " << idxStr << " to i64\n";
                        idx64 = "%chk_zext_" + std::to_string(chkId);
                    }
                    os << "  %chk_fail_" << chkId << " = icmp uge i64 " << idx64 << ", " << count << "\n";
                }
            }

            os << "  br i1 %chk_fail_" << chkId << ", label %bchk_fail_" << chkId << ", label %bchk_ok_" << chkId << ", !prof !1\n";
            os << "bchk_fail_" << chkId << ":\n";
            os << "  call void @__tamarin_bounds_error()\n";
            os << "  unreachable\n";
            os << "bchk_ok_" << chkId << ":\n";
            currentBlockEndLabel_ = "bchk_ok_" + std::to_string(chkId);

            os << "  %v" << inst.result << " = getelementptr inbounds " << bundleTy
               << ", ptr %v" << inst.op1 << ", i32 0, i32 " << inst.intImm << ", i64 " << idx64 << "\n";
            break;
        }

        case ir::Opcode::RegionInit: {
            os << "  call void @__tamarin_region_init(ptr %v" << inst.op1 << ", i64 " << inst.intImm << ")\n";
            break;
        }

        case ir::Opcode::RegionAlloc: {
            int64_t align = 16;
            if (!inst.strImm.empty()) {
                try { align = std::stoll(inst.strImm); } catch (...) { align = 16; }
            }
            os << "  %v" << inst.result << " = call ptr @__tamarin_region_alloc(ptr %v" << inst.op1
               << ", i64 " << inst.intImm << ", i64 " << align << ")\n";
            break;
        }

        case ir::Opcode::RegionReserveDestructor: {
            os << "  %v" << inst.result << " = call ptr @__tamarin_region_reserve_dtor(ptr %v" << inst.op1 << ")\n";
            break;
        }

        case ir::Opcode::RegionActivateDestructor: {
            os << "  call void @__tamarin_region_activate_dtor(ptr %v" << inst.op1
               << ", ptr %v" << inst.op2
               << ", ptr %v" << inst.op3
               << ", ptr @" << inst.strImm
               << ", i64 " << inst.intImm
               << ", i64 " << inst.intImm2 << ")\n";
            break;
        }

        case ir::Opcode::RegionRegisterDestructor: {
            os << "  call void @__tamarin_region_register_dtor(ptr %v" << inst.op1
               << ", ptr %v" << inst.op2
               << ", ptr @" << inst.strImm
               << ", i64 " << inst.intImm
               << ", i64 " << inst.intImm2 << ")\n";
            break;
        }

        case ir::Opcode::RegionDestroy: {
            os << "  call void @__tamarin_region_destroy(ptr %v" << inst.op1 << ")\n";
            break;
        }

        case ir::Opcode::SlabInit: {
            int64_t align = 8;
            if (!inst.strImm.empty()) {
                try { align = std::stoll(inst.strImm); } catch (...) { align = 8; }
            }
            os << "  call void @__tamarin_slab_init(ptr %v" << inst.op1
               << ", i64 " << inst.intImm2
               << ", i64 " << align
               << ", i64 " << inst.intImm << ")\n";
            break;
        }

        case ir::Opcode::SlabInsert: {
            os << "  %v" << inst.result << " = call i64 @__tamarin_slab_insert(ptr %v" << inst.op1
               << ", ptr %v" << inst.op2 << ")\n";
            break;
        }

        case ir::Opcode::SlabGet: {
            auto hTy = getValueType(inst.op2);
            os << "  %v" << inst.result << " = call ptr @__tamarin_slab_get_fast(ptr %v" << inst.op1
               << ", i64 " << formatOperand(inst.op2, hTy) << ")\n";
            break;
        }

        case ir::Opcode::SlabIsValid: {
            auto hTy = getValueType(inst.op2);
            os << "  %call_val_" << inst.result << " = call i32 @__tamarin_slab_is_valid(ptr %v" << inst.op1
               << ", i64 " << formatOperand(inst.op2, hTy) << ")\n";
            os << "  %v" << inst.result << " = icmp ne i32 %call_val_" << inst.result << ", 0\n";
            break;
        }

        case ir::Opcode::SlabTryGet: {
            auto hTy = getValueType(inst.op2);
            os << "  %call_tg_" << inst.result << " = call i32 @__tamarin_slab_try_get(ptr %v" << inst.op1
               << ", i64 " << formatOperand(inst.op2, hTy)
               << ", ptr %v" << inst.op3 << ")\n";
            os << "  %v" << inst.result << " = icmp ne i32 %call_tg_" << inst.result << ", 0\n";
            break;
        }

        case ir::Opcode::SlabRemove: {
            auto hTy = getValueType(inst.op2);
            std::string dtorArg = inst.strImm.empty() ? "ptr null" : ("ptr @" + inst.strImm);
            os << "  %call_rm_" << inst.result << " = call i32 @__tamarin_slab_remove(ptr %v" << inst.op1
               << ", i64 " << formatOperand(inst.op2, hTy)
               << ", " << dtorArg << ")\n";
            os << "  %v" << inst.result << " = icmp ne i32 %call_rm_" << inst.result << ", 0\n";
            break;
        }

        case ir::Opcode::SlabCount: {
            os << "  %v" << inst.result << " = call i64 @__tamarin_slab_count(ptr %v" << inst.op1 << ")\n";
            break;
        }

        case ir::Opcode::SlabCapacity: {
            os << "  %v" << inst.result << " = call i64 @__tamarin_slab_capacity(ptr %v" << inst.op1 << ")\n";
            break;
        }

        case ir::Opcode::SlabClear: {
            std::string dtorArg = inst.strImm.empty() ? "ptr null" : ("ptr @" + inst.strImm);
            os << "  call void @__tamarin_slab_clear(ptr %v" << inst.op1 << ", " << dtorArg << ")\n";
            break;
        }

        case ir::Opcode::SlabDestroy: {
            std::string dtorArg = inst.strImm.empty() ? "ptr null" : ("ptr @" + inst.strImm);
            os << "  call void @__tamarin_slab_destroy(ptr %v" << inst.op1 << ", " << dtorArg << ")\n";
            break;
        }

        case ir::Opcode::MemAlloc: {
            uint32_t opId = memOpId_++;
            auto elemTy = inst.type && inst.type->elementType ? inst.type->elementType : nullptr;
            size_t elemSize = (elemTy && elemTy->size() > 0) ? elemTy->size() : 4;
            auto countTy = getValueType(inst.op1);
            std::string countTyStr = countTy ? llvmType(countTy) : "i64";
            std::string countOp = formatOperand(inst.op1, countTy);
            bool countUnsigned = countTy && (countTy->isUnsignedInteger() || countTy->isBool());
            if (countTyStr == "i64") {
                os << "  %cnt64_alloc_" << opId << " = add i64 " << countOp << ", 0\n";
            } else {
                os << "  %cnt64_alloc_" << opId << " = " << (countUnsigned ? "zext " : "sext ")
                   << countTyStr << " " << countOp << " to i64\n";
            }
            uint64_t maxCount = (uint64_t)(0x7FFFFFFFFFFFFFFFLL / (int64_t)elemSize);
            os << "  %ovf_chk_" << opId << " = icmp ugt i64 %cnt64_alloc_" << opId << ", " << maxCount << "\n";
            if (!countUnsigned) {
                os << "  %neg_chk_" << opId << " = icmp slt i64 %cnt64_alloc_" << opId << ", 0\n";
                os << "  %bad_alloc_" << opId << " = or i1 %neg_chk_" << opId << ", %ovf_chk_" << opId << "\n";
            } else {
                os << "  %bad_alloc_" << opId << " = add i1 %ovf_chk_" << opId << ", 0\n";
            }
            os << "  br i1 %bad_alloc_" << opId << ", label %alloc_bad_" << opId << ", label %alloc_ok_" << opId << "\n";
            os << "alloc_bad_" << opId << ":\n";
            os << "  call void @__tamarin_alloc_error()\n";
            os << "  unreachable\n";
            os << "alloc_ok_" << opId << ":\n";
            os << "  %cnt_pos_" << opId << " = icmp ugt i64 %cnt64_alloc_" << opId << ", 0\n";
            os << "  br i1 %cnt_pos_" << opId << ", label %alloc_nonzero_" << opId << ", label %alloc_done_" << opId << "\n";
            os << "alloc_nonzero_" << opId << ":\n";
            os << "  %bytes_alloc_" << opId << " = mul i64 %cnt64_alloc_" << opId << ", " << elemSize << "\n";
            os << "  %ptr_alloc_" << opId << " = call ptr @malloc(i64 %bytes_alloc_" << opId << ")\n";
            os << "  %null_chk_" << opId << " = icmp eq ptr %ptr_alloc_" << opId << ", null\n";
            os << "  br i1 %null_chk_" << opId << ", label %alloc_null_" << opId << ", label %alloc_done_" << opId << "\n";
            os << "alloc_null_" << opId << ":\n";
            os << "  call void @__tamarin_alloc_error()\n";
            os << "  unreachable\n";
            os << "alloc_done_" << opId << ":\n";
            currentBlockEndLabel_ = "alloc_done_" + std::to_string(opId);
            os << "  %res_ptr_" << opId << " = phi ptr [ %ptr_alloc_" << opId << ", %alloc_nonzero_" << opId
               << " ], [ null, %alloc_ok_" << opId << " ]\n";
            os << "  %v0_alloc_" << opId << " = insertvalue { ptr, i64 } undef, ptr %res_ptr_" << opId << ", 0\n";
            os << "  %v" << inst.result << " = insertvalue { ptr, i64 } %v0_alloc_" << opId << ", i64 %cnt64_alloc_" << opId << ", 1\n";
            break;
        }

        case ir::Opcode::MemRealloc: {
            uint32_t opId = memOpId_++;
            auto elemTy = inst.type && inst.type->elementType ? inst.type->elementType : nullptr;
            size_t elemSize = (elemTy && elemTy->size() > 0) ? elemTy->size() : 4;
            auto countTy = getValueType(inst.op2);
            std::string countTyStr = countTy ? llvmType(countTy) : "i64";
            std::string countOp = formatOperand(inst.op2, countTy);
            bool countUnsigned = countTy && (countTy->isUnsignedInteger() || countTy->isBool());
            os << "  %old_ptr_realloc_" << opId << " = extractvalue { ptr, i64 } %v" << inst.op1 << ", 0\n";
            if (countTyStr == "i64") {
                os << "  %cnt64_realloc_" << opId << " = add i64 " << countOp << ", 0\n";
            } else {
                os << "  %cnt64_realloc_" << opId << " = " << (countUnsigned ? "zext " : "sext ")
                   << countTyStr << " " << countOp << " to i64\n";
            }
            uint64_t maxCount = (uint64_t)(0x7FFFFFFFFFFFFFFFLL / (int64_t)elemSize);
            os << "  %realloc_ovf_chk_" << opId << " = icmp ugt i64 %cnt64_realloc_" << opId << ", " << maxCount << "\n";
            if (!countUnsigned) {
                os << "  %realloc_neg_chk_" << opId << " = icmp slt i64 %cnt64_realloc_" << opId << ", 0\n";
                os << "  %realloc_bad_" << opId << " = or i1 %realloc_neg_chk_" << opId << ", %realloc_ovf_chk_" << opId << "\n";
            } else {
                os << "  %realloc_bad_" << opId << " = add i1 %realloc_ovf_chk_" << opId << ", 0\n";
            }
            os << "  br i1 %realloc_bad_" << opId << ", label %realloc_bad_lbl_" << opId << ", label %realloc_ok_lbl_" << opId << "\n";
            os << "realloc_bad_lbl_" << opId << ":\n";
            os << "  call void @__tamarin_alloc_error()\n";
            os << "  unreachable\n";
            os << "realloc_ok_lbl_" << opId << ":\n";
            os << "  %bytes_realloc_" << opId << " = mul i64 %cnt64_realloc_" << opId << ", " << elemSize << "\n";
            os << "  %new_ptr_realloc_" << opId << " = call ptr @realloc(ptr %old_ptr_realloc_" << opId << ", i64 %bytes_realloc_" << opId << ")\n";
            os << "  %realloc_null_chk_" << opId << " = icmp eq ptr %new_ptr_realloc_" << opId << ", null\n";
            os << "  %realloc_cnt_pos_" << opId << " = icmp ugt i64 %cnt64_realloc_" << opId << ", 0\n";
            os << "  %realloc_null_failed_" << opId << " = and i1 %realloc_null_chk_" << opId << ", %realloc_cnt_pos_" << opId << "\n";
            os << "  br i1 %realloc_null_failed_" << opId << ", label %realloc_null_lbl_" << opId << ", label %realloc_done_lbl_" << opId << "\n";
            os << "realloc_null_lbl_" << opId << ":\n";
            os << "  call void @__tamarin_alloc_error()\n";
            os << "  unreachable\n";
            os << "realloc_done_lbl_" << opId << ":\n";
            currentBlockEndLabel_ = "realloc_done_lbl_" + std::to_string(opId);
            os << "  %v0_realloc_" << opId << " = insertvalue { ptr, i64 } undef, ptr %new_ptr_realloc_" << opId << ", 0\n";
            os << "  %v" << inst.result << " = insertvalue { ptr, i64 } %v0_realloc_" << opId << ", i64 %cnt64_realloc_" << opId << ", 1\n";
            break;
        }

        case ir::Opcode::MemFree: {
            uint32_t opId = memOpId_++;
            os << "  %free_ptr_" << opId << " = extractvalue { ptr, i64 } %v" << inst.op1 << ", 0\n";
            os << "  call void @free(ptr %free_ptr_" << opId << ")\n";
            break;
        }

        case ir::Opcode::MemCopy:
        case ir::Opcode::MemMove: {
            const bool isMove = (inst.opcode == ir::Opcode::MemMove);
            const char* pfx = isMove ? "mv" : "cp";
            const char* intrin = isMove ? "@llvm.memmove.p0.p0.i64" : "@llvm.memcpy.p0.p0.i64";
            uint32_t opId = memOpId_++;
            auto elemTy = inst.type;
            size_t elemSize = (elemTy && elemTy->size() > 0) ? elemTy->size() : 1;
            std::string elemStr = elemTy ? llvmType(elemTy) : "i8";
            uint64_t maxCount = (uint64_t)(0x7FFFFFFFFFFFFFFFLL / (int64_t)elemSize);

            auto emitToI64 = [&](const char* name, ir::ValueId v) -> bool {
                auto vTy = getValueType(v);
                std::string vTyStr = vTy ? llvmType(vTy) : "i64";
                std::string vStr = formatOperand(v, vTy);
                bool isUnsigned = vTy && (vTy->isUnsignedInteger() || vTy->isBool());
                if (vTyStr == "i64") {
                    os << "  %" << name << "_" << opId << " = add i64 " << vStr << ", 0\n";
                } else {
                    os << "  %" << name << "_" << opId << " = " << (isUnsigned ? "zext " : "sext ")
                       << vTyStr << " " << vStr << " to i64\n";
                }
                return isUnsigned;
            };

            os << "  %dst_len_" << pfx << "_" << opId << " = extractvalue { ptr, i64 } %v" << inst.callArgs[0] << ", 1\n";
            os << "  %src_len_" << pfx << "_" << opId << " = extractvalue { ptr, i64 } %v" << inst.callArgs[2] << ", 1\n";
            bool dstOffUns = emitToI64("dst_off_m", inst.callArgs[1]);
            bool srcOffUns = emitToI64("src_off_m", inst.callArgs[3]);
            bool cntUns = emitToI64("cnt64_m", inst.callArgs[4]);

            // Overflow-safe bounds checks: reject negative signed indices, mul overflow, and out-of-range spans.
            std::string badExpr = "false";
            auto appendBad = [&](const std::string& cond) {
                std::string next = "%" + std::string(pfx) + "_acc_" + std::to_string(memOpId_++);
                if (badExpr == "false") {
                    badExpr = cond;
                } else {
                    os << "  " << next << " = or i1 " << badExpr << ", " << cond << "\n";
                    badExpr = next;
                }
            };
            if (!cntUns) {
                os << "  %m_bad_cn_" << opId << " = icmp slt i64 %cnt64_m_" << opId << ", 0\n";
                appendBad("%m_bad_cn_" + std::to_string(opId));
            }
            if (!dstOffUns) {
                os << "  %m_bad_dn_" << opId << " = icmp slt i64 %dst_off_m_" << opId << ", 0\n";
                appendBad("%m_bad_dn_" + std::to_string(opId));
            }
            if (!srcOffUns) {
                os << "  %m_bad_sn_" << opId << " = icmp slt i64 %src_off_m_" << opId << ", 0\n";
                appendBad("%m_bad_sn_" + std::to_string(opId));
            }
            os << "  %m_bad_ovf_" << opId << " = icmp ugt i64 %cnt64_m_" << opId << ", " << maxCount << "\n";
            appendBad("%m_bad_ovf_" + std::to_string(opId));

            os << "  %m_dst_oob_" << opId << " = icmp ugt i64 %dst_off_m_" << opId << ", %dst_len_" << pfx << "_" << opId << "\n";
            os << "  %m_dst_rem_" << opId << " = sub i64 %dst_len_" << pfx << "_" << opId << ", %dst_off_m_" << opId << "\n";
            os << "  %m_dst_rng_" << opId << " = icmp ugt i64 %cnt64_m_" << opId << ", %m_dst_rem_" << opId << "\n";
            os << "  %m_dst_bad_" << opId << " = or i1 %m_dst_oob_" << opId << ", %m_dst_rng_" << opId << "\n";
            appendBad("%m_dst_bad_" + std::to_string(opId));

            os << "  %m_src_oob_" << opId << " = icmp ugt i64 %src_off_m_" << opId << ", %src_len_" << pfx << "_" << opId << "\n";
            os << "  %m_src_rem_" << opId << " = sub i64 %src_len_" << pfx << "_" << opId << ", %src_off_m_" << opId << "\n";
            os << "  %m_src_rng_" << opId << " = icmp ugt i64 %cnt64_m_" << opId << ", %m_src_rem_" << opId << "\n";
            os << "  %m_src_bad_" << opId << " = or i1 %m_src_oob_" << opId << ", %m_src_rng_" << opId << "\n";
            appendBad("%m_src_bad_" + std::to_string(opId));

            os << "  br i1 " << badExpr << ", label %" << pfx << "_fail_" << opId << ", label %" << pfx << "_ok_" << opId << "\n";
            os << pfx << "_fail_" << opId << ":\n";
            os << "  call void @__tamarin_bounds_error()\n";
            os << "  unreachable\n";
            os << pfx << "_ok_" << opId << ":\n";
            currentBlockEndLabel_ = std::string(pfx) + "_ok_" + std::to_string(opId);
            os << "  %dst_raw_" << pfx << "_" << opId << " = extractvalue { ptr, i64 } %v" << inst.callArgs[0] << ", 0\n";
            os << "  %dst_ptr_" << pfx << "_" << opId << " = getelementptr inbounds " << elemStr
               << ", ptr %dst_raw_" << pfx << "_" << opId << ", i64 %dst_off_m_" << opId << "\n";
            os << "  %src_raw_" << pfx << "_" << opId << " = extractvalue { ptr, i64 } %v" << inst.callArgs[2] << ", 0\n";
            os << "  %src_ptr_" << pfx << "_" << opId << " = getelementptr inbounds " << elemStr
               << ", ptr %src_raw_" << pfx << "_" << opId << ", i64 %src_off_m_" << opId << "\n";
            os << "  %bytes_" << pfx << "_" << opId << " = mul i64 %cnt64_m_" << opId << ", " << elemSize << "\n";
            os << "  call void " << intrin << "(ptr %dst_ptr_" << pfx << "_" << opId
               << ", ptr %src_ptr_" << pfx << "_" << opId << ", i64 %bytes_" << pfx << "_" << opId << ", i1 false)\n";
            break;
        }

        case ir::Opcode::MemSet: {
            uint32_t opId = memOpId_++;
            auto elemTy = inst.type;
            size_t elemSize = (elemTy && elemTy->size() > 0) ? elemTy->size() : 1;
            std::string elemStr = elemTy ? llvmType(elemTy) : "i8";
            uint64_t maxCount = (uint64_t)(0x7FFFFFFFFFFFFFFFLL / (int64_t)elemSize);

            auto dstOffTy = getValueType(inst.callArgs[1]);
            auto valTy = getValueType(inst.callArgs[2]);
            auto cntTy = getValueType(inst.callArgs[3]);

            std::string dstOffStr = formatOperand(inst.callArgs[1], dstOffTy);
            std::string valStr = formatOperand(inst.callArgs[2], valTy);
            std::string cntStr = formatOperand(inst.callArgs[3], cntTy);

            std::string dstOffTyStr = dstOffTy ? llvmType(dstOffTy) : "i64";
            std::string valTyStr = valTy ? llvmType(valTy) : "i8";
            std::string cntTyStr = cntTy ? llvmType(cntTy) : "i64";
            bool dstOffUns = dstOffTy && (dstOffTy->isUnsignedInteger() || dstOffTy->isBool());
            bool cntUns = cntTy && (cntTy->isUnsignedInteger() || cntTy->isBool());

            os << "  %dst_len_st_" << opId << " = extractvalue { ptr, i64 } %v" << inst.callArgs[0] << ", 1\n";
            if (dstOffTyStr == "i64") {
                os << "  %dst_off_st_s_" << opId << " = add i64 " << dstOffStr << ", 0\n";
            } else {
                os << "  %dst_off_st_s_" << opId << " = " << (dstOffUns ? "zext " : "sext ")
                   << dstOffTyStr << " " << dstOffStr << " to i64\n";
            }
            if (cntTyStr == "i64") {
                os << "  %cnt64_st_" << opId << " = add i64 " << cntStr << ", 0\n";
            } else {
                os << "  %cnt64_st_" << opId << " = " << (cntUns ? "zext " : "sext ")
                   << cntTyStr << " " << cntStr << " to i64\n";
            }

            os << "  %st_bad_ovf_" << opId << " = icmp ugt i64 %cnt64_st_" << opId << ", " << maxCount << "\n";
            os << "  %st_oob_" << opId << " = icmp ugt i64 %dst_off_st_s_" << opId << ", %dst_len_st_" << opId << "\n";
            os << "  %st_rem_" << opId << " = sub i64 %dst_len_st_" << opId << ", %dst_off_st_s_" << opId << "\n";
            os << "  %st_rng_" << opId << " = icmp ugt i64 %cnt64_st_" << opId << ", %st_rem_" << opId << "\n";
            os << "  %st_bo_" << opId << " = or i1 %st_bad_ovf_" << opId << ", %st_oob_" << opId << "\n";
            std::string badExpr = "%st_br_" + std::to_string(opId);
            os << "  " << badExpr << " = or i1 %st_bo_" << opId << ", %st_rng_" << opId << "\n";
            if (!cntUns) {
                os << "  %st_negc_" << opId << " = icmp slt i64 %cnt64_st_" << opId << ", 0\n";
                os << "  %st_bc_" << opId << " = or i1 " << badExpr << ", %st_negc_" << opId << "\n";
                badExpr = "%st_bc_" + std::to_string(opId);
            }
            if (!dstOffUns) {
                os << "  %st_nego_" << opId << " = icmp slt i64 %dst_off_st_s_" << opId << ", 0\n";
                os << "  %st_bo2_" << opId << " = or i1 " << badExpr << ", %st_nego_" << opId << "\n";
                badExpr = "%st_bo2_" + std::to_string(opId);
            }

            os << "  br i1 " << badExpr << ", label %st_fail_" << opId << ", label %st_ok_" << opId << "\n";
            os << "st_fail_" << opId << ":\n";
            os << "  call void @__tamarin_bounds_error()\n";
            os << "  unreachable\n";
            os << "st_ok_" << opId << ":\n";
            currentBlockEndLabel_ = "st_ok_" + std::to_string(opId);
            os << "  %dst_raw_st_" << opId << " = extractvalue { ptr, i64 } %v" << inst.callArgs[0] << ", 0\n";
            os << "  %dst_ptr_st_" << opId << " = getelementptr inbounds " << elemStr << ", ptr %dst_raw_st_" << opId << ", i64 %dst_off_st_s_" << opId << "\n";

            if (valTyStr != "i8") {
                os << "  %byte8_st_" << opId << " = trunc " << valTyStr << " " << valStr << " to i8\n";
                valStr = "%byte8_st_" + std::to_string(opId);
            }

            os << "  %bytes_st_" << opId << " = mul i64 %cnt64_st_" << opId << ", " << elemSize << "\n";
            os << "  call void @llvm.memset.p0.i64(ptr %dst_ptr_st_" << opId << ", i8 " << valStr << ", i64 %bytes_st_" << opId << ", i1 false)\n";
            break;
        }

        case ir::Opcode::VecSplat: {
            auto vecTy = inst.type;
            uint32_t width = vecTy && vecTy->isSIMDVector() ? vecTy->vectorWidth : 4;
            std::string vecTyStr = llvmType(vecTy);
            std::string elemTyStr = (vecTy && vecTy->elementType) ? llvmType(vecTy->elementType) : "float";
            std::string scalarStr = formatOperand(inst.op1, vecTy ? vecTy->elementType : nullptr);
            uint32_t sId = memOpId_++;

            os << "  %splat_ins_" << sId << " = insertelement " << vecTyStr << " poison, "
               << elemTyStr << " " << scalarStr << ", i32 0\n";
            os << "  %v" << inst.result << " = shufflevector " << vecTyStr << " %splat_ins_" << sId
               << ", " << vecTyStr << " poison, <" << width << " x i32> zeroinitializer\n";
            break;
        }

        case ir::Opcode::VecExtract: {
            auto vecTy = getValueType(inst.op1);
            std::string vecTyStr = vecTy ? llvmType(vecTy) : "<4 x float>";
            std::string idxTyStr = "i32";
            std::string laneStr = std::to_string(inst.intImm);
            if (inst.op2 != ir::InvalidValue) {
                auto idxTy = getValueType(inst.op2);
                idxTyStr = idxTy ? llvmType(idxTy) : "i32";
                laneStr = formatOperand(inst.op2, idxTy);
            }
            os << "  %v" << inst.result << " = extractelement " << vecTyStr
               << " %v" << inst.op1 << ", " << idxTyStr << " " << laneStr << "\n";
            break;
        }

        case ir::Opcode::VecInsert: {
            auto vecTy = inst.type ? inst.type : getValueType(inst.op1);
            std::string vecTyStr = llvmType(vecTy);
            std::string elemTyStr = (vecTy && vecTy->elementType) ? llvmType(vecTy->elementType) : "float";
            std::string valStr = formatOperand(inst.op2, vecTy ? vecTy->elementType : nullptr);
            std::string idxTyStr = "i32";
            std::string laneStr = std::to_string(inst.intImm);
            if (inst.op3 != ir::InvalidValue) {
                auto idxTy = getValueType(inst.op3);
                idxTyStr = idxTy ? llvmType(idxTy) : "i32";
                laneStr = formatOperand(inst.op3, idxTy);
            }
            os << "  %v" << inst.result << " = insertelement " << vecTyStr
               << " %v" << inst.op1 << ", " << elemTyStr << " " << valStr << ", " << idxTyStr << " " << laneStr << "\n";
            break;
        }

        case ir::Opcode::VecShuffle: {
            if (inst.result == ir::InvalidValue) {
                break;
            }
            auto vecTy = getValueType(inst.op1);
            if (!vecTy) vecTy = inst.type;
            std::string vecTyStr = vecTy ? llvmType(vecTy) : "<4 x i32>";
            std::string op2Str = (inst.op2 != ir::InvalidValue) ? ("%v" + std::to_string(inst.op2)) : "poison";

            std::vector<int32_t> maskIndices;
            if (!inst.strImm.empty()) {
                const char* p = inst.strImm.data();
                const char* end = p + inst.strImm.size();
                while (p < end) {
                    while (p < end && !std::isdigit(static_cast<unsigned char>(*p)) && *p != '-') ++p;
                    if (p >= end) break;
                    int32_t parsed = 0;
                    auto [nextPtr, ec] = std::from_chars(p, end, parsed);
                    if (ec == std::errc()) {
                        maskIndices.push_back(parsed);
                        p = nextPtr;
                    } else {
                        ++p;
                    }
                }
            }

            if (maskIndices.empty()) {
                uint32_t w = (inst.type && inst.type->isSIMDVector()) ? inst.type->vectorWidth
                           : (vecTy && vecTy->isSIMDVector() ? vecTy->vectorWidth : 4);
                if (w == 0) w = 4;
                for (uint32_t i = 0; i < w; ++i) {
                    maskIndices.push_back(static_cast<int32_t>(i));
                }
            }

            size_t maskLen = maskIndices.size();
            std::string maskStr = "<" + std::to_string(maskLen) + " x i32> <";
            for (size_t i = 0; i < maskLen; ++i) {
                if (i > 0) maskStr += ", ";
                if (maskIndices[i] < 0) {
                    maskStr += "i32 poison";
                } else {
                    maskStr += "i32 " + std::to_string(maskIndices[i]);
                }
            }
            maskStr += ">";

            os << "  %v" << inst.result << " = shufflevector " << vecTyStr << " %v" << inst.op1
               << ", " << vecTyStr << " " << op2Str << ", " << maskStr << "\n";
            break;
        }

        case ir::Opcode::VecReduceAdd:
        case ir::Opcode::VecDot: {
            const bool isDot = (inst.opcode == ir::Opcode::VecDot);
            auto vecTy = getValueType(inst.op1);
            if (!vecTy && isDot) vecTy = getValueType(inst.op2);
            if (!vecTy) vecTy = inst.type;
            uint32_t width = (vecTy && vecTy->isSIMDVector() && vecTy->vectorWidth > 0) ? vecTy->vectorWidth : 4;
            const sema::Type* elemTy = (vecTy && vecTy->elementType) ? vecTy->elementType : inst.type;
            std::string elemLL = elemTy ? llvmType(elemTy) : "i32";
            bool isFloat = elemTy ? elemTy->isFloat() : (elemLL == "float" || elemLL == "double");
            bool isDouble = (elemLL == "double");
            std::string vecTyStr = "<" + std::to_string(width) + " x " + elemLL + ">";
            std::string srcVec = "%v" + std::to_string(inst.op1);

            if (isDot) {
                uint32_t dId = memOpId_++;
                if (isFloat) {
                    os << "  %dot_mul_" << dId << " = fmul " << (fastMath_ ? "fast " : "")
                       << vecTyStr << " %v" << inst.op1 << ", %v" << inst.op2 << "\n";
                } else {
                    os << "  %dot_mul_" << dId << " = mul " << vecTyStr << " %v" << inst.op1 << ", %v" << inst.op2 << "\n";
                }
                srcVec = "%dot_mul_" + std::to_string(dId);
            }

            if (isFloat) {
                std::string suf = isDouble ? "f64" : "f32";
                std::string intrinsic = "@llvm.vector.reduce.fadd.v" + std::to_string(width) + suf;
                os << "  %v" << inst.result << " = call " << (fastMath_ ? "fast " : "") << elemLL << " " << intrinsic
                   << "(" << elemLL << " -0.000000e+00, " << vecTyStr << " " << srcVec << ")\n";
            } else {
                std::string intrinsic = "@llvm.vector.reduce.add.v" + std::to_string(width) + elemLL;
                os << "  %v" << inst.result << " = call " << elemLL << " " << intrinsic
                   << "(" << vecTyStr << " " << srcVec << ")\n";
            }
            break;
        }

        case ir::Opcode::ParallelFor: {
            std::string startVal = formatOperand(inst.op1);
            std::string endVal = formatOperand(inst.op2);
            std::string grainVal = (inst.op3 != ir::InvalidValue) ? formatOperand(inst.op3) : "0";
            std::string ctxVal = (!inst.callArgs.empty()) ? ("%v" + std::to_string(inst.callArgs[0])) : "null";
            os << "  call void @tamarin_parallel_for(i64 " << startVal << ", i64 " << endVal << ", i64 " << grainVal
               << ", ptr @" << inst.strImm << ", ptr " << ctxVal << ")\n";
            break;
        }

        case ir::Opcode::TaskScopeBegin: {
            os << "  %v" << inst.result << " = call ptr @tamarin_task_scope_begin()\n";
            break;
        }

        case ir::Opcode::TaskScopeEnd: {
            os << "  call void @tamarin_task_scope_end(ptr %v" << inst.op1 << ")\n";
            break;
        }

        case ir::Opcode::TaskSpawn: {
            std::string ctxVal = (inst.op2 != ir::InvalidValue) ? ("%v" + std::to_string(inst.op2)) : "null";
            os << "  call void @tamarin_task_spawn(ptr %v" << inst.op1 << ", ptr @" << inst.strImm << ", ptr " << ctxVal << ")\n";
            break;
        }

        case ir::Opcode::AsyncTaskCreate: {
            std::string ctxVal = (inst.op1 != ir::InvalidValue) ? ("%v" + std::to_string(inst.op1)) : "null";
            std::string ctxSize = (inst.op2 != ir::InvalidValue) ? formatOperand(inst.op2) : "0";
            std::string resSize = (inst.op3 != ir::InvalidValue) ? formatOperand(inst.op3) : "0";
            os << "  %v" << inst.result << " = call ptr @tamarin_async_task_create(ptr @" << inst.strImm
               << ", ptr " << ctxVal << ", i64 " << ctxSize << ", i64 " << resSize << ")\n";
            break;
        }

        case ir::Opcode::AsyncTaskAwait: {
            os << "  %v" << inst.result << " = call ptr @tamarin_async_task_await(ptr %v" << inst.op1 << ")\n";
            break;
        }

        case ir::Opcode::AsyncTaskIsReady: {
            os << "  %v" << inst.result << " = call i32 @tamarin_async_task_is_ready(ptr %v" << inst.op1 << ")\n";
            break;
        }

        case ir::Opcode::AsyncTaskFree: {
            os << "  call void @tamarin_async_task_free(ptr %v" << inst.op1 << ")\n";
            break;
        }

        case ir::Opcode::AtomicLoad: {
            bool isPtr = isPointerValue_.count(inst.result) ||
                         (inst.type && (inst.type->isReference() || inst.type->isPointer() || inst.type->isTask()));
            std::string loadedTy = isPtr ? "ptr" : (inst.type ? llvmType(inst.type) : "i32");
            int align = isPtr ? 8 : (inst.type ? (int)inst.type->alignment() : 4);
            if (align < 1) align = 4;
            os << "  %v" << inst.result << " = load atomic " << loadedTy
               << ", ptr %v" << inst.op1 << " seq_cst, align " << align << "\n";
            break;
        }

        case ir::Opcode::AtomicStore: {
            auto valTy = getValueType(inst.op2);
            if (!valTy) valTy = inst.type;
            bool isValPtr = isPointerValue_.count(inst.op2) ||
                            (valTy && (valTy->isReference() || valTy->isPointer() || valTy->isTask())) ||
                            (inst.type && (inst.type->isReference() || inst.type->isPointer() || inst.type->isTask()));
            std::string tyStr = isValPtr ? "ptr" : (valTy ? llvmType(valTy) : "i32");
            int align = isValPtr ? 8 : (valTy ? (int)valTy->alignment() : 4);
            if (align < 1) align = 4;
            std::string valStr = formatOperand(inst.op2, valTy);
            if (isValPtr && (valStr == "0" || valStr.empty())) valStr = "null";
            os << "  store atomic " << tyStr << " " << valStr
               << ", ptr %v" << inst.op1 << " seq_cst, align " << align << "\n";
            break;
        }

        case ir::Opcode::AtomicRMW: {
            auto valTy = inst.type ? inst.type : getValueType(inst.op2);
            std::string tyStr = valTy ? llvmType(valTy) : "i32";
            bool isFloat = valTy && valTy->isFloat();
            bool isUnsigned = valTy && valTy->isUnsignedInteger();
            std::string opStr = "add";
            switch (inst.intImm) {
                case 0: opStr = isFloat ? "fadd" : "add"; break;
                case 1: opStr = isFloat ? "fsub" : "sub"; break;
                case 3: opStr = isFloat ? "fmin" : (isUnsigned ? "umin" : "min"); break;
                case 4: opStr = isFloat ? "fmax" : (isUnsigned ? "umax" : "max"); break;
                case 5: opStr = "and"; break;
                case 6: opStr = "or"; break;
                case 7: opStr = "xor"; break;
                default: opStr = isFloat ? "fadd" : "add"; break;
            }
            if (inst.result != ir::InvalidValue) {
                os << "  %v" << inst.result << " = atomicrmw " << opStr << " ptr %v" << inst.op1
                   << ", " << tyStr << " " << formatOperand(inst.op2, valTy) << " seq_cst\n";
            } else {
                uint32_t discardId = memOpId_++;
                os << "  %rmw_res_" << discardId << " = atomicrmw " << opStr << " ptr %v" << inst.op1
                   << ", " << tyStr << " " << formatOperand(inst.op2, valTy) << " seq_cst\n";
            }
            break;
        }

        case ir::Opcode::AtomicCmpXchg: {
            auto valTy = getValueType(inst.op2);
            if (!valTy) valTy = getValueType(inst.op3);
            bool isValPtr = isPointerValue_.count(inst.op2) || isPointerValue_.count(inst.op3) ||
                            (valTy && (valTy->isReference() || valTy->isPointer() || valTy->isTask()));
            std::string tyStr = isValPtr ? "ptr" : (valTy ? llvmType(valTy) : "i32");
            std::string expStr = formatOperand(inst.op2, valTy);
            std::string newStr = formatOperand(inst.op3, valTy);
            if (isValPtr) {
                if (expStr == "0" || expStr.empty()) expStr = "null";
                if (newStr == "0" || newStr.empty()) newStr = "null";
            }
            uint32_t cmpxId = memOpId_++;
            os << "  %cmpxchg_res_" << cmpxId << " = cmpxchg ptr %v" << inst.op1
               << ", " << tyStr << " " << expStr
               << ", " << tyStr << " " << newStr << " seq_cst seq_cst\n";
            os << "  %v" << inst.result << " = extractvalue { " << tyStr << ", i1 } %cmpxchg_res_" << cmpxId << ", 1\n";
            break;
        }

        default:
            os << "  ; unhandled opcode\n";
            break;
    }
}

bool LLVMCodeGen::emitLLVMIR(std::ostream& os) {
    loopUnrollsUsed_.clear();
    loopMetadataMap_.clear();
    debugMetadataNodes_.clear();
    debugLocCache_.clear();
    debugFileId_ = -1;
    debugCUId_ = -1;
    debugSubTypeId_ = -1;
    debugCurrentSPId_ = -1;
    nextDebugMetaId_ = 100000;
    if (debugInfo_) {
        std::string srcStr = !debugSourceFile_.empty() ? debugSourceFile_ : (!module_.sourceFile.empty() ? module_.sourceFile : (module_.name + ".tmn"));
        std::filesystem::path srcPath(srcStr);
        std::string fileName = srcPath.filename().string();
        std::string dirName = srcPath.parent_path().string();
        if (dirName.empty()) dirName = ".";
        auto escDbg = [&](const std::string& s) {
            std::string e = escapeLLVMString(s);
            if (e.size() >= 3 && e.substr(e.size() - 3) == "\\00") e.resize(e.size() - 3);
            return e;
        };
        debugFileId_ = nextDebugMetaId_++;
        debugCUId_ = nextDebugMetaId_++;
        debugSubTypeId_ = nextDebugMetaId_++;
        int32_t divVerId = nextDebugMetaId_++;
        debugMetadataNodes_.push_back("!" + std::to_string(debugFileId_) + " = !DIFile(filename: \"" + escDbg(fileName) + "\", directory: \"" + escDbg(dirName) + "\")");
        debugMetadataNodes_.push_back("!" + std::to_string(debugCUId_) + " = distinct !DICompileUnit(language: DW_LANG_C99, file: !" + std::to_string(debugFileId_) + ", producer: \"Tamarin 0.18.5\", isOptimized: false, runtimeVersion: 0, emissionKind: FullDebug)");
        debugMetadataNodes_.push_back("!" + std::to_string(debugSubTypeId_) + " = !DISubroutineType(types: !0)");
        debugMetadataNodes_.push_back("!" + std::to_string(divVerId) + " = !{i32 2, !\"Debug Info Version\", i32 3}");
        std::string flagsList = "!" + std::to_string(divVerId);
        // Windows emits CodeView; Unix targets emit DWARF v4.
        if (targetTriple_.isWindows()) {
            int32_t cvId = nextDebugMetaId_++;
            debugMetadataNodes_.push_back("!" + std::to_string(cvId) + " = !{i32 2, !\"CodeView\", i32 1}");
            flagsList += ", !" + std::to_string(cvId);
        } else {
            int32_t dwarfVerId = nextDebugMetaId_++;
            debugMetadataNodes_.push_back("!" + std::to_string(dwarfVerId) + " = !{i32 7, !\"Dwarf Version\", i32 4}");
            flagsList += ", !" + std::to_string(dwarfVerId);
        }
        debugMetadataNodes_.push_back("!llvm.dbg.cu = !{!" + std::to_string(debugCUId_) + "}");
        debugMetadataNodes_.push_back("!llvm.module.flags = !{" + flagsList + "}");
    }
    functionMap_.clear();
    emittedExternDecls_.clear();
    definedFunctions_.clear();
    for (const auto& fn : module_.functions) {
        functionMap_[fn->name] = fn.get();
        if (!fn->isExtern && !fn->blocks.empty()) {
            definedFunctions_.insert(fn->name);
        }
    }
    emitHeader(os);
    emitRuntimeHelpers(os);
    for (auto& fn : module_.functions) {
        emitFunction(*fn, os);
    }
    os << "!0 = !{}\n";
    // Branch weights (trap=1, ok=1048576) keep bounds/div failure blocks off the hot fallthrough path.
    os << "!1 = !{!\"branch_weights\", i32 1, i32 1048576}\n";
    for (const auto& [key, metaId] : loopMetadataMap_) {
        os << "!" << metaId << " = distinct !{!" << metaId;
        if (key.vectorizeEnable == 1 || key.vectorizeWidth > 0 || key.interleaveCount > 0) {
            os << ", !{!\"llvm.loop.vectorize.enable\", i1 true}";
            if (key.vectorizeWidth > 0) {
                os << ", !{!\"llvm.loop.vectorize.width\", i32 " << key.vectorizeWidth << "}";
            }
            if (key.interleaveCount > 0) {
                os << ", !{!\"llvm.loop.interleave.count\", i32 " << key.interleaveCount << "}";
            }
        } else if (key.vectorizeEnable == -1) {
            os << ", !{!\"llvm.loop.vectorize.enable\", i1 false}";
        }

        if (key.unrollCount == 1) {
            os << ", !{!\"llvm.loop.unroll.enable\"}";
        } else if (key.unrollCount > 1) {
            os << ", !{!\"llvm.loop.unroll.count\", i32 " << key.unrollCount << "}";
        } else if (key.unrollCount == -1) {
            os << ", !{!\"llvm.loop.unroll.disable\"}";
        }
        os << "}\n";
    }
    for (const auto& node : debugMetadataNodes_) {
        os << node << "\n";
    }
    return true;
}

bool LLVMCodeGen::emitLLVMIRToFile(const std::filesystem::path& path) {
    std::ofstream out(path);
    if (!out) {
        diag_.report(Severity::Error, "failed to open output file: " + path.string());
        return false;
    }
    return emitLLVMIR(out);
}

int LLVMCodeGen::getClangMajorVersion() const {
    if (cachedClangMajorVersion_ > 0) {
        return cachedClangMajorVersion_;
    }
    static std::unordered_map<std::string, int> processVersionCache;
    if (auto it = processVersionCache.find(clangPath_); it != processVersionCache.end()) {
        cachedClangMajorVersion_ = it->second;
        return cachedClangMajorVersion_;
    }

    int exitCode = -1;
    std::string out = tamarin::target::runProcessWithCapture({clangPath_, "--version"}, exitCode);
    int major = 22; // Default to modern opaque-ptr LLVM 22+ syntax if probe fails
    if (exitCode == 0) {
        size_t pos = out.find("version ");
        if (pos != std::string::npos) {
            pos += 8;
            int parsed = 0;
            auto [endPtr, ec] = std::from_chars(out.data() + pos, out.data() + out.size(), parsed);
            if (ec == std::errc() && parsed > 0) {
                major = parsed;
            }
        }
    }
    processVersionCache[clangPath_] = major;
    cachedClangMajorVersion_ = major;
    return major;
}

size_t LLVMCodeGen::computeSafeAccessAlign(const sema::Type* ty, ir::ValueId ptrId, size_t minAlign) const {
    size_t align = minAlign;
    if (ty) {
        align = std::max(align, ty->alignment());
    }
    if (align == 0) align = 1;
    // Heap / region allocators only guarantee 16B alignment; emit 32/64B only when pointer provenance is 64B-aligned
    if (align > 16 && (ptrId == ir::InvalidValue || !aligned64Pointers_.count(ptrId))) {
        align = 16;
    }
    return align;
}

static bool isSafeArchString(const std::string& s) {
    if (s.empty()) return false;
    for (char c : s) {
        if (!std::isalnum(static_cast<unsigned char>(c)) && c != '-' && c != '_' && c != '.') {
            return false;
        }
    }
    return true;
}

static std::string resolveArchFlag(const std::string& targetCPU, const target::TargetTriple& triple) {
    // AArch64 clang expects -mcpu=, whereas x86_64 expects -march=.
    const std::string prefix = triple.isAArch64() ? "-mcpu=" : "-march=";
    if (!targetCPU.empty() && isSafeArchString(targetCPU)) {
        return prefix + targetCPU;
    }
    const char* envCpu = std::getenv("TAMARIN_TARGET_CPU");
    if (!envCpu || !*envCpu) envCpu = std::getenv("TAMARIN_ARCH");
    if (envCpu && *envCpu && isSafeArchString(envCpu)) {
        return prefix + std::string(envCpu);
    }
    if (triple.arch() == target::TargetTriple::getHost().arch() &&
        triple.os() == target::TargetTriple::getHost().os()) {
        return prefix + "native";
    }
    return "";
}

std::vector<std::string> LLVMCodeGen::buildBaseClangArgs(int optLevel) const {
    std::vector<std::string> args;
    args.push_back(clangPath_);
    args.push_back("-O" + std::to_string(optLevel));
    if (debugInfo_) {
        args.push_back("-g");
        // Request CodeView on Windows; Unix targets use clang's default DWARF format.
        if (targetTriple_.isWindows()) {
            args.push_back("-gcodeview");
        }
    }
    std::string archFlag = resolveArchFlag(targetCPU_, targetTriple_);
    if (!archFlag.empty()) args.push_back(archFlag);
    if (optLevel >= 2) {
        // Drop errno/FP-trap assumptions so clang can lower/vectorize sqrt and libm calls cleanly.
        args.push_back("-fno-math-errno");
        args.push_back("-fno-trapping-math");
    }
    if (optLevel >= 3) {
        args.push_back("-mllvm"); args.push_back("-vectorize-loops=true");
        args.push_back("-mllvm"); args.push_back("-vectorize-slp=true");
    } else if (optLevel >= 2) {
        args.push_back("-mllvm"); args.push_back("-vectorize-loops=true");
    }
    if (fastMath_) {
        // Opt-in only (via setFastMath or TAMARIN_FAST_MATH); permits non-IEEE reassociation.
        args.push_back("-ffast-math");
    }
    args.push_back("--target=" + targetTriple_.str());
    args.push_back("-Wno-override-module");
    return args;
}

bool LLVMCodeGen::optimizeLLVMIR(const std::filesystem::path& inputLL,
                                 const std::filesystem::path& outputLL,
                                 int optLevel) {
    auto args = buildBaseClangArgs(optLevel);
    args.insert(args.begin() + 1, "-x");
    args.insert(args.begin() + 2, "ir");
    args.push_back("-S");
    args.push_back("-emit-llvm");
    args.push_back("-o");
    args.push_back(outputLL.string());
    args.push_back(inputLL.string());

    int ret = tamarin::target::runProcess(args);
    if (ret != 0) {
        diag_.report(Severity::Error, "LLVM optimization pipeline failed with code " + std::to_string(ret));
        return false;
    }
    return true;
}

bool LLVMCodeGen::compileToAssembly(const std::filesystem::path& llPath,
                                    const std::filesystem::path& asmPath,
                                    int optLevel) {
    auto args = buildBaseClangArgs(optLevel);
    args.insert(args.begin() + 1, "-x");
    args.insert(args.begin() + 2, "ir");
    args.push_back("-S");
    args.push_back("-o");
    args.push_back(asmPath.string());
    args.push_back(llPath.string());

    int ret = tamarin::target::runProcess(args);
    if (ret != 0) {
        diag_.report(Severity::Error, "clang assembly generation failed with code " + std::to_string(ret));
        return false;
    }
    return true;
}

namespace {
struct CLeafField {
    size_t offset = 0;
    size_t size = 0;
    sema::TypeKind kind = sema::TypeKind::I32;
};

size_t alignUpVal(size_t val, size_t align) {
    if (align <= 1) return val;
    return (val + align - 1) & ~(align - 1);
}

void collectCLeafFields(const sema::Type* ty, size_t baseOffset, std::vector<CLeafField>& out) {
    if (!ty) return;
    if (ty->isRecord() || ty->isStruct()) {
        // Fall back to natural C alignment layout if sema left field offsets zeroed.
        bool allZeroOffsets = true;
        for (size_t i = 1; i < ty->structFields.size(); ++i) {
            if (ty->structFields[i].offset != 0) {
                allZeroOffsets = false;
                break;
            }
        }
        size_t runningOffset = 0;
        for (size_t i = 0; i < ty->structFields.size(); ++i) {
            const auto& f = ty->structFields[i];
            if (!f.type) continue;
            size_t fAlign = std::max<size_t>(1, f.alignment > 1 ? f.alignment : f.type->alignment());
            size_t fSize = f.size > 0 ? f.size : f.type->size();
            size_t fOff = f.offset;
            if (allZeroOffsets && i > 0) {
                runningOffset = alignUpVal(runningOffset, fAlign);
                fOff = runningOffset;
            } else {
                runningOffset = fOff;
            }
            runningOffset += fSize;
            collectCLeafFields(f.type, baseOffset + fOff, out);
        }
        return;
    }
    if (ty->isArray() && ty->arraySize > 0 && ty->elementType) {
        size_t elemSz = std::max<size_t>(1, ty->elementType->size());
        for (int64_t i = 0; i < ty->arraySize; ++i) {
            collectCLeafFields(ty->elementType, baseOffset + static_cast<size_t>(i) * elemSz, out);
        }
        return;
    }
    if (ty->isEnum() && !ty->isNicheOptimized && ty->maxPayloadSize == 0) {
        out.push_back({baseOffset, 4, sema::TypeKind::I32});
        return;
    }
    out.push_back({baseOffset, std::max<size_t>(1, ty->size()), ty->kind});
}

std::string classifySysVEightbyte(const std::vector<CLeafField>& leaves, size_t ebIdx, size_t structSize) {
    size_t start = ebIdx * 8;
    size_t end = std::min(structSize, start + 8);
    size_t maxEnd = start;

    bool hasInt = false;
    int floatCount = 0;
    int doubleCount = 0;
    for (const auto& leaf : leaves) {
        size_t lStart = leaf.offset;
        size_t lEnd = leaf.offset + leaf.size;
        if (lEnd <= start || lStart >= end) continue;
        maxEnd = std::max(maxEnd, std::min(end, lEnd));
        if (leaf.kind == sema::TypeKind::F32) {
            ++floatCount;
        } else if (leaf.kind == sema::TypeKind::F64) {
            ++doubleCount;
        } else {
            hasInt = true;
        }
    }
    size_t span = (maxEnd > start) ? (maxEnd - start) : ((end > start) ? (end - start) : 1);
    if (hasInt || (floatCount == 0 && doubleCount == 0)) {
        return "i" + std::to_string(span * 8);
    }
    if (doubleCount > 0 && floatCount == 0 && doubleCount == 1) {
        return "double";
    }
    if (floatCount == 1 && doubleCount == 0 && span <= 4) {
        return "float";
    }
    return "<2 x float>";
}

bool detectAArch64HFA(const std::vector<CLeafField>& leaves, size_t structSize,
                      std::string& outElemType, size_t& outCount) {
    if (leaves.empty() || leaves.size() > 4) return false;
    sema::TypeKind k = leaves[0].kind;
    if (k != sema::TypeKind::F32 && k != sema::TypeKind::F64) return false;
    size_t elemSz = (k == sema::TypeKind::F64) ? 8 : 4;
    if (structSize != leaves.size() * elemSz) return false;
    for (size_t i = 0; i < leaves.size(); ++i) {
        if (leaves[i].kind != k || leaves[i].offset != i * elemSz) return false;
    }
    outElemType = (k == sema::TypeKind::F64) ? "double" : "float";
    outCount = leaves.size();
    return true;
}
} // namespace

bool LLVMCodeGen::isCABIFunction(const ir::IRFunction& fn) const {
    return fn.linkage == "C" || fn.isExported || (fn.isExtern && fn.linkage.empty());
}

// Target C ABI classification for `extern "C"` / `@export` parameters and returns:
// - bool -> ZeroExtBool (i1 zeroext); payloadless enum -> CoerceSingle (i32).
// - AArch64 (AAPCS64): HFA (<=4 floats/doubles) coerced directly; <=8B i64, <=16B [2 x i64], >16B IndirectPtr/SRet.
// - Win64: 1/2/4/8B structs -> CoerceSingle (i8/i16/i32/i64); all other sizes -> IndirectPtr/SRet.
// - SysV AMD64: <=8B -> CoerceSingle, 9-16B -> CoercePair (per-eightbyte class), >16B -> byval IndirectPtr / SRet.
LLVMCodeGen::CABIArgSpec LLVMCodeGen::classifyCABIParam(const sema::Type* ty) const {
    CABIArgSpec spec;
    if (!ty || ty->isReference() || ty->isPointer() || ty->isTask()) {
        return spec;
    }
    if (ty->isBool()) {
        spec.kind = CABIKind::ZeroExtBool;
        spec.primaryType = "i1";
        return spec;
    }
    if (ty->isEnum() && !ty->isNicheOptimized && ty->maxPayloadSize == 0) {
        spec.kind = CABIKind::CoerceSingle;
        spec.primaryType = "i32";
        spec.structIRType = llvmType(ty);
        spec.structSize = 4;
        spec.structAlign = 4;
        return spec;
    }
    if (!ty->isRecord() && !ty->isStruct()) {
        return spec;
    }

    size_t sz = std::max<size_t>(1, ty->size());
    size_t align = std::max<size_t>(1, ty->alignment());
    spec.structIRType = llvmType(ty);
    spec.structSize = sz;
    spec.structAlign = align;

    std::vector<CLeafField> leaves;
    collectCLeafFields(ty, 0, leaves);

    if (targetTriple_.isAArch64()) {
        std::string hfaElem;
        size_t hfaCount = 0;
        if (detectAArch64HFA(leaves, sz, hfaElem, hfaCount)) {
            spec.kind = CABIKind::CoerceSingle;
            spec.primaryType = "[" + std::to_string(hfaCount) + " x " + hfaElem + "]";
            return spec;
        }
        if (sz <= 8) {
            spec.kind = CABIKind::CoerceSingle;
            spec.primaryType = "i64";
            return spec;
        }
        if (sz <= 16) {
            spec.kind = CABIKind::CoerceSingle;
            spec.primaryType = "[2 x i64]";
            return spec;
        }
        spec.kind = CABIKind::IndirectPtr;
        spec.primaryType = "ptr";
        return spec;
    }

    if (targetTriple_.isWindows()) {
        if (sz == 1 || sz == 2 || sz == 4 || sz == 8) {
            spec.kind = CABIKind::CoerceSingle;
            spec.primaryType = "i" + std::to_string(sz * 8);
        } else {
            spec.kind = CABIKind::IndirectPtr;
            spec.primaryType = "ptr";
        }
        return spec;
    }

    // System V AMD64
    if (sz > 16) {
        spec.kind = CABIKind::IndirectPtr;
        spec.primaryType = "ptr";
        spec.useByVal = true;
        return spec;
    }
    if (sz <= 8) {
        spec.kind = CABIKind::CoerceSingle;
        spec.primaryType = classifySysVEightbyte(leaves, 0, sz);
        return spec;
    }
    spec.kind = CABIKind::CoercePair;
    spec.primaryType = classifySysVEightbyte(leaves, 0, sz);
    spec.secondaryType = classifySysVEightbyte(leaves, 1, sz);
    return spec;
}

LLVMCodeGen::CABIArgSpec LLVMCodeGen::classifyCABIReturn(const sema::Type* ty) const {
    CABIArgSpec spec;
    if (!ty || ty->isVoid() || ty->isReference() || ty->isPointer() || ty->isTask()) {
        return spec;
    }
    if (ty->isBool()) {
        spec.kind = CABIKind::ZeroExtBool;
        spec.primaryType = "i1";
        return spec;
    }
    if (ty->isEnum() && !ty->isNicheOptimized && ty->maxPayloadSize == 0) {
        spec.kind = CABIKind::CoerceSingle;
        spec.primaryType = "i32";
        spec.structIRType = llvmType(ty);
        spec.structSize = 4;
        spec.structAlign = 4;
        return spec;
    }
    if (!ty->isRecord() && !ty->isStruct()) {
        return spec;
    }

    size_t sz = std::max<size_t>(1, ty->size());
    size_t align = std::max<size_t>(1, ty->alignment());
    spec.structIRType = llvmType(ty);
    spec.structSize = sz;
    spec.structAlign = align;

    std::vector<CLeafField> leaves;
    collectCLeafFields(ty, 0, leaves);

    if (targetTriple_.isAArch64()) {
        std::string hfaElem;
        size_t hfaCount = 0;
        if (detectAArch64HFA(leaves, sz, hfaElem, hfaCount)) {
            spec.kind = CABIKind::CoerceSingle;
            spec.primaryType = spec.structIRType;
            return spec;
        }
        if (sz <= 8) {
            spec.kind = CABIKind::CoerceSingle;
            spec.primaryType = "i" + std::to_string(sz * 8);
            return spec;
        }
        if (sz <= 16) {
            spec.kind = CABIKind::CoerceSingle;
            spec.primaryType = "[2 x i64]";
            return spec;
        }
        spec.kind = CABIKind::SRet;
        spec.primaryType = "ptr";
        return spec;
    }

    if (targetTriple_.isWindows()) {
        if (sz == 1 || sz == 2 || sz == 4 || sz == 8) {
            spec.kind = CABIKind::CoerceSingle;
            spec.primaryType = "i" + std::to_string(sz * 8);
        } else {
            spec.kind = CABIKind::SRet;
            spec.primaryType = "ptr";
        }
        return spec;
    }

    // System V AMD64
    if (sz > 16) {
        spec.kind = CABIKind::SRet;
        spec.primaryType = "ptr";
        return spec;
    }
    if (sz <= 8) {
        spec.kind = CABIKind::CoerceSingle;
        spec.primaryType = classifySysVEightbyte(leaves, 0, sz);
        return spec;
    }
    spec.kind = CABIKind::CoercePair;
    spec.primaryType = classifySysVEightbyte(leaves, 0, sz);
    spec.secondaryType = classifySysVEightbyte(leaves, 1, sz);
    return spec;
}

bool LLVMCodeGen::isStructPassedByPointerInCABI(const sema::Type* ty) const {
    return classifyCABIParam(ty).kind == CABIKind::IndirectPtr;
}

std::string LLVMCodeGen::getCABISmallStructIntType(const sema::Type* ty) const {
    auto spec = classifyCABIParam(ty);
    if (spec.kind == CABIKind::CoerceSingle && !spec.primaryType.empty() && spec.primaryType[0] == 'i') {
        return spec.primaryType;
    }
    return "";
}

void LLVMCodeGen::appendNativeLinkArgs(std::vector<std::string>& args) const {
    for (const auto& dir : linkDirs_) {
        if (dir.empty()) continue;
        args.push_back("-L" + dir);
        if (!targetTriple_.isWindows()) {
            args.push_back("-Wl,-rpath," + dir);
        }
    }
    for (const auto& lib : linkLibs_) {
        if (lib.empty()) continue;
        if (lib.starts_with("-framework")) {
            auto parts = tamarin::target::splitCommandLine(lib);
            for (auto& part : parts) {
                args.push_back(std::move(part));
            }
        } else if (lib.starts_with("-l") ||
            lib.ends_with(".lib") || lib.ends_with(".a") || lib.ends_with(".so") ||
            lib.ends_with(".dylib") || lib.ends_with(".dll") ||
            lib.find('/') != std::string::npos || lib.find('\\') != std::string::npos) {
            args.push_back(lib);
        } else {
            args.push_back("-l" + lib);
        }
    }
    for (const auto& flag : linkerFlags_) {
        if (flag.empty()) continue;
        auto parts = tamarin::target::splitCommandLine(flag);
        for (auto& part : parts) {
            args.push_back(std::move(part));
        }
    }
}

static std::string quoteCmdToken(const std::string& s) {
    std::string out = "\"";
    for (size_t i = 0; i < s.size(); ++i) {
        if (s[i] == '\\') {
            size_t k = i;
            while (k < s.size() && s[k] == '\\') ++k;
            size_t n = k - i;
            if (k == s.size() || s[k] == '"') {
                out.append(n * 2, '\\');
            } else {
                out.append(n, '\\');
            }
            i = k - 1;
        } else if (s[i] == '"') {
            out += "\\\"";
        } else {
            out += s[i];
        }
    }
    out += '"';
    return out;
}

std::string LLVMCodeGen::formatNativeLinkFlags() const {
    std::string nativeLinkFlags;
    for (const auto& dir : linkDirs_) {
        if (dir.empty()) continue;
        nativeLinkFlags += " -L" + quoteCmdToken(dir);
        if (!targetTriple_.isWindows()) {
            nativeLinkFlags += " -Wl,-rpath," + quoteCmdToken(dir);
        }
    }
    for (const auto& lib : linkLibs_) {
        if (lib.empty()) continue;
        if (lib.starts_with("-l") || lib.starts_with("-framework")) {
            nativeLinkFlags += " " + lib;
        } else if (lib.ends_with(".lib") || lib.ends_with(".a") || lib.ends_with(".so") ||
                   lib.ends_with(".dylib") || lib.ends_with(".dll") ||
                   lib.find('/') != std::string::npos || lib.find('\\') != std::string::npos) {
            nativeLinkFlags += " " + quoteCmdToken(lib);
        } else {
            nativeLinkFlags += " -l" + lib;
        }
    }
    for (const auto& flag : linkerFlags_) {
        if (!flag.empty()) {
            nativeLinkFlags += " " + flag;
        }
    }
    return nativeLinkFlags;
}

static void appendMacOSSysrootIfNeeded(std::vector<std::string>& args, const target::TargetTriple& triple) {
#ifdef __APPLE__
    if (!triple.isMacOS() || target::TargetTriple::getHost().os() != target::OS::Darwin) {
        return;
    }
    const char* sdkEnv = std::getenv("SDKROOT");
    if (sdkEnv && *sdkEnv) {
        return;
    }
    static std::string cachedSdk = []() -> std::string {
        int code = -1;
        std::string out = tamarin::target::runProcessWithCapture({"xcrun", "--show-sdk-path"}, code);
        if (code != 0) return "";
        while (!out.empty() && (out.back() == '\n' || out.back() == '\r' || out.back() == ' ')) {
            out.pop_back();
        }
        return out;
    }();
    if (!cachedSdk.empty()) {
        args.push_back("-isysroot");
        args.push_back(cachedSdk);
    }
#else
    (void)args;
    (void)triple;
#endif
}

bool LLVMCodeGen::compileToExecutable(const std::filesystem::path& llPath,
                                      const std::filesystem::path& exePath,
                                      int optLevel) {
    auto args = buildBaseClangArgs(optLevel);
    appendMacOSSysrootIfNeeded(args, targetTriple_);
    if (targetTriple_.isWindows()) {
        args.push_back("-fuse-ld=lld");
        if (debugInfo_) {
            args.push_back("-Xlinker");
            args.push_back("/DEBUG");
        }
        if (crtLinkage_ == CrtLinkage::Static) {
            args.push_back("-fms-runtime-lib=static");
            args.push_back("-Xlinker"); args.push_back("/DEFAULTLIB:libcmt.lib");
            args.push_back("-Xlinker"); args.push_back("/NODEFAULTLIB:msvcrt.lib");
            args.push_back("-Xlinker"); args.push_back("/NODEFAULTLIB:msvcprt.lib");
        } else {
            args.push_back("-fms-runtime-lib=dll");
            args.push_back("-Xlinker"); args.push_back("/DEFAULTLIB:msvcrt.lib");
            args.push_back("-Xlinker"); args.push_back("/NODEFAULTLIB:libcmt.lib");
        }
    } else if (!targetTriple_.isMacOS() && crtLinkage_ == CrtLinkage::Static) {
        args.push_back("-static-libstdc++");
        args.push_back("-static-libgcc");
    }
    args.push_back("-o");
    args.push_back(exePath.string());
    args.push_back(llPath.string());

    std::string rtLib = findRuntimeLibrary(crtLinkage_ == CrtLinkage::Static);
    if (!rtLib.empty()) {
        args.push_back(rtLib);
    }
    if (!targetTriple_.isWindows()) {
        auto cxxParts = tamarin::target::splitCommandLine(targetTriple_.cxxStdLibLinkFlags());
        for (auto& part : cxxParts) args.push_back(std::move(part));
    }
    appendNativeLinkArgs(args);

    int ret = tamarin::target::runProcess(args);
    if (ret != 0) {
        diag_.report(Severity::Error, "clang compilation failed with code " + std::to_string(ret));
        return false;
    }
    return true;
}

bool LLVMCodeGen::compileToObject(const std::filesystem::path& llPath,
                                  const std::filesystem::path& objPath,
                                  int optLevel) {
    auto args = buildBaseClangArgs(optLevel);
    args.insert(args.begin() + 1, "-x");
    args.insert(args.begin() + 2, "ir");
    args.push_back("-c");
    args.push_back("-o");
    args.push_back(objPath.string());
    args.push_back(llPath.string());

    int ret = tamarin::target::runProcess(args);
    if (ret != 0) {
        diag_.report(Severity::Error, "clang object compilation failed with code " + std::to_string(ret));
        return false;
    }
    return true;
}

bool LLVMCodeGen::compileToSharedLibrary(const std::filesystem::path& llPath,
                                         const std::filesystem::path& dylibPath,
                                         int optLevel) {
    auto args = buildBaseClangArgs(optLevel);
    appendMacOSSysrootIfNeeded(args, targetTriple_);
    if (targetTriple_.isWindows()) {
        args.push_back("-fuse-ld=lld");
        if (crtLinkage_ == CrtLinkage::Static) {
            args.push_back("-fms-runtime-lib=static");
            args.push_back("-Xlinker"); args.push_back("/DEFAULTLIB:libcmt.lib");
            args.push_back("-Xlinker"); args.push_back("/NODEFAULTLIB:msvcrt.lib");
            args.push_back("-Xlinker"); args.push_back("/NODEFAULTLIB:msvcprt.lib");
        } else {
            args.push_back("-fms-runtime-lib=dll");
            args.push_back("-Xlinker"); args.push_back("/DEFAULTLIB:msvcrt.lib");
            args.push_back("-Xlinker"); args.push_back("/NODEFAULTLIB:libcmt.lib");
        }
        args.push_back("-Xlinker"); args.push_back("/DEFAULTLIB:kernel32.lib");
    } else {
        args.push_back("-fPIC");
        if (!targetTriple_.isMacOS() && crtLinkage_ == CrtLinkage::Static) {
            args.push_back("-static-libstdc++");
            args.push_back("-static-libgcc");
        }
    }
    args.push_back("-shared");
    args.push_back("-o");
    args.push_back(dylibPath.string());
    args.push_back(llPath.string());

    std::string rtLib = findRuntimeLibrary(crtLinkage_ == CrtLinkage::Static);
    if (!rtLib.empty()) {
        args.push_back(rtLib);
    }
    if (!targetTriple_.isWindows()) {
        auto cxxParts = tamarin::target::splitCommandLine(targetTriple_.cxxStdLibLinkFlags());
        for (auto& part : cxxParts) args.push_back(std::move(part));
    }
    appendNativeLinkArgs(args);

    int ret = tamarin::target::runProcess(args);
    if (ret != 0) {
        diag_.report(Severity::Error, "clang shared library compilation failed with code " + std::to_string(ret));
        return false;
    }
    return true;
}

bool LLVMCodeGen::compileToStaticLibrary(const std::filesystem::path& llPath,
                                         const std::filesystem::path& libPath,
                                         int optLevel) {
    auto tempObj = libPath;
    tempObj.replace_extension(targetTriple_.objectExtension());
    if (!compileToObject(llPath, tempObj, optLevel)) {
        return false;
    }

    std::filesystem::path clangP(clangPath_);
    std::filesystem::path llvmAr = clangP.parent_path() / "llvm-ar";
#ifdef _WIN32
    if (!std::filesystem::exists(llvmAr)) {
        llvmAr = clangP.parent_path() / "llvm-ar.exe";
    }
#endif

    std::vector<std::string> arArgs;
    if (std::filesystem::exists(llvmAr)) {
        arArgs = {llvmAr.string(), "rcs", libPath.string(), tempObj.string()};
    } else {
#ifdef _WIN32
        arArgs = {"lib.exe", "/NOLOGO", "/OUT:" + libPath.string(), tempObj.string()};
#else
        arArgs = {"ar", "rcs", libPath.string(), tempObj.string()};
#endif
    }

    int ret = tamarin::target::runProcess(arArgs);
    std::error_code ec;
    std::filesystem::remove(tempObj, ec);

    if (ret != 0) {
        diag_.report(Severity::Error, "static library archive creation failed with code " + std::to_string(ret));
        return false;
    }
    return true;
}

} // namespace tamarin::backend
