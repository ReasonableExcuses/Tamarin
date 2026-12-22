// c_types.h - Intermediate model of parsed C declarations.

#pragma once

#include <string>
#include <vector>
#include <cstdint>

namespace tamarin::bindgen {

/// Mapped representation of a C type and its ABI/qualifier flags.
struct CType {
    std::string rawSpelling;
    std::string tamarinType;
    bool isPointer = false;
    bool isConst = false;
    bool isFunctionPointer = false;
    bool isIncompleteArray = false;
    int64_t arraySize = -1; // -1 if not array, >= 0 for constant array
};

/// Member field of a parsed C struct or union, with layout metadata from libclang.
struct CField {
    std::string name;
    CType type;
    int bitWidth = -1; // -1 if not bitfield
    int64_t offsetInBits = 0;
    int64_t sizeInBytes = 0;
    int64_t alignInBytes = 1;
    std::string comment;
};

/// Parsed C struct or union declaration with total size and alignment.
struct CStruct {
    std::string name;
    bool isUnion = false;
    int64_t sizeInBytes = 0;
    int64_t alignInBytes = 0;
    std::vector<CField> fields;
    std::string comment;
};

/// Single enumerator name and resolved integer value.
struct CEnumConstant {
    std::string name;
    int64_t value = 0;
    std::string comment;
};

/// Parsed C enumeration and its inferred underlying integer type.
struct CEnum {
    std::string name;
    std::string underlyingType = "int";
    std::vector<CEnumConstant> constants;
    std::string comment;

    /// Returns true when named and constants form a contiguous 0..N-1 sequence.
    bool isSequential() const {
        if (name.empty()) return false;
        for (size_t i = 0; i < constants.size(); ++i) {
            if (constants[i].value != static_cast<int64_t>(i)) {
                return false;
            }
        }
        return true;
    }
};

/// Function parameter after C array-to-pointer decay.
struct CParam {
    std::string name;
    CType type;
};

/// Parsed C function prototype for `extern "C"` emission.
struct CFunction {
    std::string name;
    CType returnType;
    std::vector<CParam> params;
    bool isVariadic = false;
    std::string comment;
};

/// Parsed C typedef alias resolved against target types.
struct CTypedef {
    std::string name;
    CType targetType;
    std::string comment;
};

/// Extracted constant from a macro definition or anonymous enum.
struct CConstant {
    std::string name;
    std::string value;
    std::string type; // "int", "u32", "i64", "u64", "usize", "float", "double", "char", "string"
    std::string comment;
};

/// Aggregated declarations extracted from a C header translation unit.
struct CHeaderModel {
    std::string headerPath;
    std::vector<CTypedef> typedefs;
    std::vector<CEnum> enums;
    std::vector<CStruct> structs;
    std::vector<CFunction> functions;
    std::vector<CConstant> constants;
};

} // namespace tamarin::bindgen
