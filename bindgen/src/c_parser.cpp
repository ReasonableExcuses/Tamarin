// c_parser.cpp - libclang C header parser and ABI layout normalizer.

#include "bindgen/c_parser.h"
#include <iostream>
#include <filesystem>
#include <algorithm>
#include <cctype>
#include <charconv>
#include <climits>

namespace tamarin::bindgen {

namespace {

std::string toStdString(CXString cx) {
    if (!cx.data) return "";
    const char* cstr = clang_getCString(cx);
    std::string s = cstr ? cstr : "";
    clang_disposeString(cx);
    return s;
}

std::string getCanonicalUSR(CXCursor cursor) {
    CXCursor canon = clang_getCanonicalCursor(cursor);
    if (clang_Cursor_isNull(canon)) canon = cursor;
    return toStdString(clang_getCursorUSR(canon));
}

bool isUnnamedSpelling(const std::string& s) {
    return s.empty() ||
           s.find("unnamed") != std::string::npos ||
           s.find("anonymous") != std::string::npos;
}

std::string sanitizeIdentifier(const std::string& name) {
    static const std::unordered_set<std::string> keywords = {
        "void", "bool", "char", "byte", "short", "int", "long", "unsigned",
        "float", "double", "size_t", "ptrdiff_t", "u8", "u16", "u32", "u64", "u128",
        "usize", "i8", "i16", "i32", "i64", "i128", "isize", "const", "static",
        "extern", "auto", "if", "else", "while", "for", "do", "switch", "case",
        "default", "break", "continue", "return", "match", "struct", "class",
        "interface", "enum", "trait", "impl", "typedef", "sizeof", "type", "fn",
        "in", "let", "mut", "pub", "alignas", "import", "export", "operator", "select",
        "spawn", "await", "tag", "as", "region", "Handle", "Slab", "unsafe", "defer",
        "parallel", "reduce", "task_scope", "where", "cold", "span", "atomic", "chan",
        "reduction", "public", "private", "protected", "virtual", "override", "this",
        "null", "true", "false", "min", "max"
    };
    if (keywords.find(name) != keywords.end()) {
        return name + "_";
    }
    if (name.empty()) {
        return "_unused";
    }
    return name;
}

std::string normalizeTypeName(std::string name) {
    while (!name.empty() && std::isspace(static_cast<unsigned char>(name.front()))) name.erase(0, 1);
    while (!name.empty() && std::isspace(static_cast<unsigned char>(name.back()))) name.pop_back();

    bool changed = true;
    while (changed) {
        changed = false;
        if (name.starts_with("const ")) {
            name = name.substr(6);
            changed = true;
        } else if (name.starts_with("struct ")) {
            name = name.substr(7);
            changed = true;
        } else if (name.starts_with("union ")) {
            name = name.substr(6);
            changed = true;
        } else if (name.starts_with("enum ")) {
            name = name.substr(5);
            changed = true;
        } else if (name.starts_with("volatile ")) {
            name = name.substr(9);
            changed = true;
        }
        while (!name.empty() && std::isspace(static_cast<unsigned char>(name.front()))) name.erase(0, 1);
    }
    while (!name.empty() && std::isspace(static_cast<unsigned char>(name.back()))) name.pop_back();
    return name;
}

std::string alignedStorageType(int64_t sz, int64_t align) {
    if (sz <= 0) sz = 8;
    if (align >= 8 && sz >= 8 && (sz % 8) == 0) {
        return "u64[" + std::to_string(sz / 8) + "]";
    }
    if (align >= 4 && sz >= 4 && (sz % 4) == 0) {
        return "u32[" + std::to_string(sz / 4) + "]";
    }
    if (align >= 2 && sz >= 2 && (sz % 2) == 0) {
        return "u16[" + std::to_string(sz / 2) + "]";
    }
    return "u8[" + std::to_string(sz) + "]";
}

int64_t tamarinTypeSize(const std::string& ty) {
    if (ty == "u8" || ty == "i8" || ty == "bool") return 1;
    if (ty == "u16" || ty == "i16") return 2;
    if (ty == "u32" || ty == "i32" || ty == "int" || ty == "float") return 4;
    if (ty == "u64" || ty == "i64" || ty == "double" || ty == "usize" || ty == "isize") return 8;
    if (!ty.empty() && ty[0] == '*') return 8;
    auto lb = ty.find('[');
    auto rb = ty.find(']');
    if (lb != std::string::npos && rb != std::string::npos && rb > lb + 1) {
        std::string elem = ty.substr(0, lb);
        int64_t count = std::stoll(ty.substr(lb + 1, rb - lb - 1));
        return tamarinTypeSize(elem) * count;
    }
    return 4;
}

int64_t tamarinTypeAlign(const std::string& ty) {
    if (ty == "u8" || ty == "i8" || ty == "bool") return 1;
    if (ty == "u16" || ty == "i16") return 2;
    if (ty == "u32" || ty == "i32" || ty == "int" || ty == "float") return 4;
    if (ty == "u64" || ty == "i64" || ty == "double" || ty == "usize" || ty == "isize") return 8;
    if (!ty.empty() && ty[0] == '*') return 8;
    auto lb = ty.find('[');
    if (lb != std::string::npos) {
        return tamarinTypeAlign(ty.substr(0, lb));
    }
    return 4;
}

int64_t alignUp(int64_t val, int64_t align) {
    if (align <= 1) return val;
    int64_t rem = val % align;
    return rem == 0 ? val : val + (align - rem);
}

bool isIdentifierTokenStr(const std::string& s) {
    if (s.empty()) return false;
    unsigned char c0 = static_cast<unsigned char>(s[0]);
    if (!std::isalpha(c0) && c0 != '_') return false;
    for (size_t i = 1; i < s.size(); ++i) {
        unsigned char c = static_cast<unsigned char>(s[i]);
        if (!std::isalnum(c) && c != '_') return false;
    }
    return true;
}

bool isCTypeKeyword(const std::string& s) {
    static const std::unordered_set<std::string> typeKws = {
        "void", "char", "short", "int", "long", "float", "double",
        "signed", "unsigned", "const", "volatile", "struct", "union", "enum",
        "bool", "_Bool",
        "size_t", "ssize_t", "ptrdiff_t", "intptr_t", "uintptr_t",
        "int8_t", "uint8_t", "int16_t", "uint16_t",
        "int32_t", "uint32_t", "int64_t", "uint64_t",
        "Sint8", "Uint8", "Sint16", "Uint16",
        "Sint32", "Uint32", "Sint64", "Uint64"
    };
    return typeKws.contains(s);
}

bool isBlacklistedMacroToken(const std::string& s) {
    static const std::unordered_set<std::string> exactBlacklist = {
        "inline", "__inline", "__inline__", "__forceinline",
        "static", "extern", "volatile", "restrict", "__restrict", "__restrict__",
        "__attribute__", "__declspec", "__asm__", "asm",
        "WINAPI", "APIENTRY", "WINGDIAPI", "WINAPIV",
        "__cdecl", "__stdcall", "__fastcall", "__thiscall",
        "sizeof", "alignof", "_Alignof", "_Generic", "typeof", "typedef",
        "struct", "union", "enum", "auto", "register", "goto", "return",
        "if", "else", "for", "while", "do", "switch", "case", "default",
        "break", "continue",
        "memcpy", "memmove", "memset", "malloc", "free", "alloca"
    };
    if (exactBlacklist.contains(s)) return true;
    if (s.starts_with("__has_") || s.starts_with("_Printf_") || s.starts_with("_Scanf_") ||
        s.starts_with("_In_") || s.starts_with("_Out_") || s.starts_with("_Success_") ||
        s.starts_with("_Null_") || s.starts_with("WINAPI_FAMILY")) {
        return true;
    }
    if (s == "{" || s == "}" || s == ";" || s == "[" || s == "]" ||
        s == "?" || s == ":" || s == "," || s == "->" || s == "." ||
        s == "#" || s == "##") {
        return true;
    }
    return false;
}

bool isValidStringLiteralToken(const std::string& val) {
    if (val.size() < 2 || val.front() != '"' || val.back() != '"') return false;
    bool escaped = false;
    for (size_t i = 1; i + 1 < val.size(); ++i) {
        if (escaped) {
            escaped = false;
        } else if (val[i] == '\\') {
            escaped = true;
        } else if (val[i] == '"') {
            return false;
        }
    }
    return !escaped;
}

struct IntSuffixInfo {
    std::string strippedToken;
    bool hasU = false;
    bool hasL = false;
    bool hasLL = false;
    bool valid = false;
};

IntSuffixInfo inspectIntSuffix(const std::string& tok, bool isHex) {
    IntSuffixInfo info;
    size_t i = isHex ? 2 : 0;
    if (isHex) {
        while (i < tok.size() && std::isxdigit(static_cast<unsigned char>(tok[i]))) ++i;
        if (i == 2) return info;
    } else {
        while (i < tok.size() && std::isdigit(static_cast<unsigned char>(tok[i]))) ++i;
        if (i == 0) return info;
    }
    info.strippedToken = tok.substr(0, i);
    std::string suf = tok.substr(i);
    int lCount = 0;
    for (char ch : suf) {
        if (ch == 'u' || ch == 'U') {
            info.hasU = true;
        } else if (ch == 'l' || ch == 'L') {
            ++lCount;
        } else {
            return info; // invalid suffix char
        }
    }
    if (lCount == 1) info.hasL = true;
    else if (lCount >= 2) info.hasLL = true;
    info.valid = true;
    return info;
}

struct FloatLiteralInfo {
    bool isFloatLiteral = false;
    bool isSinglePrecision = false;
    std::string cleanedToken;
};

FloatLiteralInfo inspectFloatToken(const std::string& tok) {
    FloatLiteralInfo info;
    if (tok.empty()) return info;

    bool isHex = (tok.starts_with("0x") || tok.starts_with("0X"));
    if (isHex) {
        // Only a hex float if it has '.' or 'p'/'P'
        if (tok.find('.') == std::string::npos &&
            tok.find('p') == std::string::npos &&
            tok.find('P') == std::string::npos) {
            return info;
        }
    } else {
        if (!std::isdigit(static_cast<unsigned char>(tok[0])) && tok[0] != '.') {
            return info;
        }
        bool hasDotOrExp = (tok.find('.') != std::string::npos ||
                            tok.find('e') != std::string::npos ||
                            tok.find('E') != std::string::npos);
        char last = tok.back();
        if (!hasDotOrExp && last != 'f' && last != 'F' && last != 'd' && last != 'D') {
            return info;
        }
    }

    info.isFloatLiteral = true;
    info.cleanedToken = tok;
    char last = tok.back();
    if (last == 'f' || last == 'F') {
        info.isSinglePrecision = true;
    } else if (last == 'd' || last == 'D') {
        info.isSinglePrecision = false;
    }
    return info;
}

struct FieldVisitorContext {
    CParser* parser;
    CStruct* st;
    bool hasPendingAnon = false;
    std::string pendingAnonUsr{};
    int64_t pendingAnonSize = 0;
    int64_t pendingAnonAlign = 1;
};

void flushPendingAnon(FieldVisitorContext* ctx) {
    if (!ctx->hasPendingAnon) return;
    CField anonField;
    anonField.name = "_anon" + std::to_string(ctx->st->fields.size());
    anonField.type.tamarinType = alignedStorageType(ctx->pendingAnonSize, ctx->pendingAnonAlign);
    anonField.sizeInBytes = ctx->pendingAnonSize > 0 ? ctx->pendingAnonSize : 4;
    anonField.alignInBytes = ctx->pendingAnonAlign > 0 ? ctx->pendingAnonAlign : 1;
    ctx->st->fields.push_back(std::move(anonField));
    ctx->hasPendingAnon = false;
    ctx->pendingAnonUsr.clear();
}

struct EnumVisitorContext {
    CEnum* en;
};

} // namespace

CParser::CParser(ParserOptions options) : options_(std::move(options)) {
    index_ = clang_createIndex(0, 0);
}

CParser::~CParser() {
    if (tu_) {
        clang_disposeTranslationUnit(tu_);
        tu_ = nullptr;
    }
    if (index_) {
        clang_disposeIndex(index_);
        index_ = nullptr;
    }
}

bool CParser::isFromTargetHeader(CXCursor cursor) const {
    if (options_.includeSystemHeaders) return true;

    CXSourceLocation loc = clang_getCursorLocation(cursor);
    CXFile file;
    unsigned line, col, offset;
    clang_getSpellingLocation(loc, &file, &line, &col, &offset);

    if (!file) return false;
    std::string filePath = toStdString(clang_getFileName(file));
    if (filePath.empty()) return false;

    namespace fs = std::filesystem;
    std::error_code ec;
    fs::path targetPath = fs::canonical(options_.headerPath, ec);
    if (ec) targetPath = fs::absolute(options_.headerPath);

    fs::path cursorPath = fs::canonical(filePath, ec);
    if (ec) cursorPath = fs::absolute(filePath);

    if (cursorPath == targetPath) return true;

    // Also admit headers under user -I dirs so local umbrella-included files are kept.
    for (const auto& inc : options_.includeDirs) {
        fs::path incPath = fs::canonical(inc, ec);
        if (ec) incPath = fs::absolute(inc);
        auto rel = fs::relative(cursorPath, incPath, ec);
        if (!ec && !rel.empty() && !rel.string().starts_with("..")) {
            return true;
        }
    }

    return false;
}

std::string CParser::getEnumUnderlyingType(CXCursor enumCursor, CXType enumType) const {
    CXType intTy = clang_getNullCursor().kind == clang_getCursorKind(enumCursor)
        ? CXType{CXType_Invalid, {nullptr, nullptr}}
        : clang_getEnumDeclIntegerType(enumCursor);

    if (intTy.kind == CXType_UChar || intTy.kind == CXType_Char_U) return "u8";
    if (intTy.kind == CXType_SChar || intTy.kind == CXType_Char_S) return "i8";
    if (intTy.kind == CXType_UShort) return "u16";
    if (intTy.kind == CXType_Short) return "i16";
    if (intTy.kind == CXType_ULongLong) return "u64";
    if (intTy.kind == CXType_LongLong) return "i64";
    if (intTy.kind == CXType_ULong) {
        return (clang_Type_getSizeOf(intTy) == 8) ? "u64" : "u32";
    }
    if (intTy.kind == CXType_Long) {
        return (clang_Type_getSizeOf(intTy) == 8) ? "i64" : "int";
    }
    if (intTy.kind == CXType_UInt) return "u32";
    if (intTy.kind == CXType_Int) return "int";

    long long sz = clang_Type_getSizeOf(enumType);
    if (sz == 8) return "i64";
    if (sz == 2) return "i16";
    if (sz == 1) return "u8";
    return "int";
}

CType CParser::convertArrayParamType(CXType elemTy) {
    CType res;
    res.isPointer = true;
    bool isConstElem = clang_isConstQualifiedType(elemTy);
    if (elemTy.kind == CXType_Void) {
        res.tamarinType = isConstElem ? "*const void" : "*void";
        return res;
    }
    if (elemTy.kind == CXType_Char_S || elemTy.kind == CXType_Char_U) {
        res.tamarinType = isConstElem ? "*const u8" : "*u8";
        return res;
    }
    CType inner = convertType(elemTy);
    res.tamarinType = isConstElem ? ("*const " + inner.tamarinType) : ("*" + inner.tamarinType);
    return res;
}

CType CParser::convertType(CXType type, CXCursor cursor) {
    CType res;
    res.rawSpelling = toStdString(clang_getTypeSpelling(type));

    if (clang_isConstQualifiedType(type)) {
        res.isConst = true;
    }

    switch (type.kind) {
        case CXType_Void:
            res.tamarinType = "void";
            return res;
        case CXType_Bool:
            res.tamarinType = "bool";
            return res;
        case CXType_Char_U:
        case CXType_UChar:
            res.tamarinType = "u8";
            return res;
        case CXType_Char_S:
        case CXType_SChar:
            res.tamarinType = "i8";
            return res;
        case CXType_Char16:
        case CXType_UShort:
            res.tamarinType = "u16";
            return res;
        case CXType_Short:
            res.tamarinType = "i16";
            return res;
        case CXType_Char32:
        case CXType_UInt:
            res.tamarinType = "u32";
            return res;
        case CXType_Int:
            res.tamarinType = "int";
            return res;
        case CXType_ULong: {
            long long sz = clang_Type_getSizeOf(type);
            res.tamarinType = (sz == 8) ? "u64" : "u32";
            return res;
        }
        case CXType_Long: {
            long long sz = clang_Type_getSizeOf(type);
            res.tamarinType = (sz == 8) ? "i64" : "int";
            return res;
        }
        case CXType_ULongLong:
            res.tamarinType = "u64";
            return res;
        case CXType_LongLong:
            res.tamarinType = "i64";
            return res;
        case CXType_Float:
            res.tamarinType = "float";
            return res;
        case CXType_Double:
            res.tamarinType = "double";
            return res;

        case CXType_Pointer: {
            res.isPointer = true;
            CXType pointee = clang_getPointeeType(type);
            bool isConstPointee = clang_isConstQualifiedType(pointee);
            if (pointee.kind == CXType_Void) {
                res.tamarinType = isConstPointee ? "*const void" : "*void";
                return res;
            }
            if (pointee.kind == CXType_Char_S || pointee.kind == CXType_Char_U) {
                res.tamarinType = isConstPointee ? "*const u8" : "*u8";
                return res;
            }
            if (pointee.kind == CXType_FunctionProto) {
                // Erase function pointers to *void and preserve the signature in a trailing
                // comment, stripping nested /* ... */ from parameter/return types.
                res.isFunctionPointer = true;
                CXType retType = clang_getResultType(pointee);
                std::string fnSig = "fn(";
                int numArgs = clang_getNumArgTypes(pointee);
                for (int i = 0; i < numArgs; ++i) {
                    if (i > 0) fnSig += ", ";
                    CXType argTy = clang_getArgType(pointee, i);
                    std::string aTy = convertType(argTy).tamarinType;
                    while (true) {
                        auto p1 = aTy.find("/*");
                        if (p1 == std::string::npos) break;
                        auto p2 = aTy.find("*/", p1);
                        if (p2 == std::string::npos) break;
                        aTy.erase(p1, (p2 + 2) - p1);
                    }
                    fnSig += aTy;
                }
                std::string rTy = convertType(retType).tamarinType;
                while (true) {
                    auto p1 = rTy.find("/*");
                    if (p1 == std::string::npos) break;
                    auto p2 = rTy.find("*/", p1);
                    if (p2 == std::string::npos) break;
                    rTy.erase(p1, (p2 + 2) - p1);
                }
                fnSig += ") -> " + rTy;
                res.tamarinType = "*void /* " + fnSig + " */";
                return res;
            }
            CType inner = convertType(pointee);
            if (isConstPointee) {
                res.tamarinType = "*const " + inner.tamarinType;
            } else {
                res.tamarinType = "*" + inner.tamarinType;
            }
            return res;
        }

        case CXType_ConstantArray: {
            long long sz = clang_getArraySize(type);
            res.arraySize = sz;
            CXType elemTy = clang_getArrayElementType(type);
            CType inner = convertType(elemTy);
            // Parenthesize pointer elements so (*T)[N] binds as an array of pointers.
            if (inner.isPointer) {
                std::string mainInner = inner.tamarinType;
                std::string commentSuffix;
                size_t cp = mainInner.find(" /*");
                if (cp != std::string::npos) {
                    commentSuffix = mainInner.substr(cp);
                    mainInner = mainInner.substr(0, cp);
                }
                res.tamarinType = "(" + mainInner + ")[" + std::to_string(sz) + "]" + commentSuffix;
            } else {
                res.tamarinType = inner.tamarinType + "[" + std::to_string(sz) + "]";
            }
            return res;
        }

        case CXType_IncompleteArray: {
            res.isIncompleteArray = true;
            CXType elemTy = clang_getArrayElementType(type);
            CType inner = convertType(elemTy);
            res.tamarinType = "*" + inner.tamarinType;
            return res;
        }

        case CXType_Typedef: {
            std::string tName = normalizeTypeName(toStdString(clang_getTypeSpelling(type)));
            if (tName == "size_t" || tName == "__size_t" || tName == "uintptr_t" || tName == "__uintptr_t") {
                res.tamarinType = "usize";
                return res;
            }
            if (tName == "intptr_t" || tName == "__intptr_t" || tName == "ptrdiff_t" || tName == "__ptrdiff_t" || tName == "ssize_t") {
                res.tamarinType = "isize";
                return res;
            }
            if (tName == "uint8_t")  { res.tamarinType = "u8"; return res; }
            if (tName == "uint16_t") { res.tamarinType = "u16"; return res; }
            if (tName == "uint32_t") { res.tamarinType = "u32"; return res; }
            if (tName == "uint64_t") { res.tamarinType = "u64"; return res; }
            if (tName == "int8_t")   { res.tamarinType = "i8"; return res; }
            if (tName == "int16_t")  { res.tamarinType = "i16"; return res; }
            if (tName == "int32_t")  { res.tamarinType = "i32"; return res; }
            if (tName == "int64_t")  { res.tamarinType = "i64"; return res; }
            if (tName == "bool")     { res.tamarinType = "bool"; return res; }

            auto it = typedefMap_.find(tName);
            if (it != typedefMap_.end()) {
                res.tamarinType = it->second;
                return res;
            }

            CXType canon = clang_getCanonicalType(type);
            if (canon.kind == CXType_Pointer && clang_getPointeeType(canon).kind == CXType_FunctionProto) {
                return convertType(canon);
            }
            if (canon.kind != CXType_Record &&
                canon.kind != CXType_Invalid && canon.kind != CXType_Unexposed) {
                // Prefer the typedef name when emitted as a sequential enum; lower others to int.
                if (canon.kind == CXType_Enum) {
                    if (visitedEnums_.contains(tName) && !nonSequentialEnums_.contains(tName)) {
                        res.tamarinType = tName;
                        return res;
                    }
                    if (nonSequentialEnums_.contains(tName)) {
                        auto uit = enumUnderlyingTypes_.find(tName);
                        res.tamarinType = (uit != enumUnderlyingTypes_.end()) ? uit->second : "int";
                        return res;
                    }
                }
                return convertType(canon);
            }
            if (canon.kind == CXType_Record || canon.kind == CXType_Elaborated) {
                CXCursor declC = clang_getTypeDeclaration(canon);
                if (!clang_Cursor_isNull(declC) && !isFromTargetHeader(declC)) {
                    externalOpaqueCandidates_.insert(tName);
                }
                std::string sName = normalizeTypeName(toStdString(clang_getTypeSpelling(canon)));
                if (!isUnnamedSpelling(sName)) {
                    if (!visitedStructs_.contains(sName) && !visitedStructs_.contains(tName)) {
                        opaqueStructs_.insert(tName);
                    }
                    res.tamarinType = tName;
                    return res;
                }
            }
            res.tamarinType = tName;
            return res;
        }

        case CXType_Enum: {
            std::string sName = normalizeTypeName(toStdString(clang_getTypeSpelling(type)));
            if (!isUnnamedSpelling(sName)) {
                auto it = typedefMap_.find(sName);
                if (it != typedefMap_.end()) {
                    sName = it->second;
                }
                if (visitedEnums_.contains(sName) && !nonSequentialEnums_.contains(sName)) {
                    res.tamarinType = sName;
                    return res;
                }
                auto uit = enumUnderlyingTypes_.find(sName);
                if (uit != enumUnderlyingTypes_.end()) {
                    res.tamarinType = uit->second;
                    return res;
                }
            }
            CXCursor declC = clang_getTypeDeclaration(type);
            res.tamarinType = getEnumUnderlyingType(declC, type);
            return res;
        }

        case CXType_Elaborated: {
            CXType named = clang_Type_getNamedType(type);
            if (named.kind != CXType_Invalid && named.kind != CXType_Unexposed && named.kind != CXType_Elaborated) {
                return convertType(named, cursor);
            }
            CXType canon = clang_getCanonicalType(type);
            if (canon.kind != CXType_Invalid && canon.kind != CXType_Unexposed && canon.kind != CXType_Elaborated) {
                return convertType(canon, cursor);
            }
            std::string sName = normalizeTypeName(toStdString(clang_getTypeSpelling(type)));
            res.tamarinType = sName;
            return res;
        }

        case CXType_Record: {
            std::string sName = normalizeTypeName(toStdString(clang_getTypeSpelling(type)));
            if (isUnnamedSpelling(sName)) {
                long long sz = clang_Type_getSizeOf(type);
                long long align = clang_Type_getAlignOf(type);
                res.tamarinType = alignedStorageType(sz, align);
                return res;
            }
            auto it = typedefMap_.find(sName);
            if (it != typedefMap_.end()) {
                sName = it->second;
            }
            CXCursor declC = clang_getTypeDeclaration(type);
            if (!clang_Cursor_isNull(declC) && !isFromTargetHeader(declC)) {
                externalOpaqueCandidates_.insert(sName);
            }
            if (!visitedStructs_.contains(sName)) {
                opaqueStructs_.insert(sName);
            }
            res.tamarinType = sName;
            return res;
        }

        default: {
            std::string sp = normalizeTypeName(toStdString(clang_getTypeSpelling(type)));
            if (sp == "size_t" || sp == "__size_t" || sp == "uintptr_t" || sp == "__uintptr_t") {
                res.tamarinType = "usize";
                return res;
            }
            if (sp == "intptr_t" || sp == "__intptr_t" || sp == "ptrdiff_t" || sp == "__ptrdiff_t" || sp == "ssize_t") {
                res.tamarinType = "isize";
                return res;
            }
            auto it = typedefMap_.find(sp);
            if (it != typedefMap_.end()) {
                res.tamarinType = it->second;
                return res;
            }
            CXType canon = clang_getCanonicalType(type);
            if (canon.kind != type.kind && canon.kind != CXType_Invalid && canon.kind != CXType_Unexposed) {
                return convertType(canon, cursor);
            }
            res.tamarinType = sp;
            return res;
        }
    }
}

struct VisitorContext {
    CParser* parser;
    CHeaderModel* model;
};

// Top-level libclang cursor dispatch; skips declarations outside target/include headers.
CXChildVisitResult CParser::visitTopLevel(CXCursor cursor, CXCursor /*parent*/, CXClientData clientData) {
    auto* ctx = static_cast<VisitorContext*>(clientData);
    if (!ctx->parser->isFromTargetHeader(cursor)) {
        return CXChildVisit_Continue;
    }

    CXCursorKind kind = clang_getCursorKind(cursor);
    switch (kind) {
        case CXCursor_StructDecl:
            ctx->parser->processStruct(cursor, *ctx->model);
            break;
        case CXCursor_UnionDecl:
            ctx->parser->processUnion(cursor, *ctx->model);
            break;
        case CXCursor_EnumDecl:
            ctx->parser->processEnum(cursor, *ctx->model);
            break;
        case CXCursor_FunctionDecl:
            ctx->parser->processFunction(cursor, *ctx->model);
            break;
        case CXCursor_TypedefDecl:
            ctx->parser->processTypedef(cursor, *ctx->model);
            break;
        case CXCursor_MacroDefinition:
            ctx->parser->processMacro(cursor, *ctx->model);
            break;
        default:
            break;
    }
    return CXChildVisit_Continue;
}

// Coalesces consecutive bitfields sharing a storage unit into _bfN fields with explicit
// _padN gaps so computed Tamarin offsets and total size match C sizeof(st).
void CParser::synthesizeBitfieldLayout(CStruct& st) {
    bool hasBitfield = false;
    for (const auto& f : st.fields) {
        if (f.bitWidth >= 0) {
            hasBitfield = true;
            break;
        }
    }
    if (!hasBitfield) return;

    std::vector<CField> outFields;
    int64_t curByte = 0;
    int bfCounter = 0;
    int padCounter = 0;

    auto emitPadBytes = [&](int64_t bytes) {
        if (bytes <= 0) return;
        CField pad;
        pad.name = "_pad" + std::to_string(padCounter++);
        pad.type.tamarinType = (bytes == 1) ? "u8" : ("u8[" + std::to_string(bytes) + "]");
        pad.sizeInBytes = bytes;
        pad.alignInBytes = 1;
        outFields.push_back(std::move(pad));
        curByte += bytes;
    };

    for (size_t i = 0; i < st.fields.size();) {
        const auto& f = st.fields[i];
        if (f.type.isIncompleteArray) {
            outFields.push_back(f);
            ++i;
            continue;
        }
        if (f.bitWidth < 0) {
            int64_t fOffset = (f.offsetInBits >= 0) ? (f.offsetInBits / 8) : curByte;
            int64_t fAlign = f.alignInBytes > 0 ? f.alignInBytes : tamarinTypeAlign(f.type.tamarinType);
            int64_t naturalOffset = alignUp(curByte, fAlign);
            if (fOffset > naturalOffset) {
                emitPadBytes(fOffset - curByte);
            }
            outFields.push_back(f);
            int64_t fSize = f.sizeInBytes > 0 ? f.sizeInBytes : tamarinTypeSize(f.type.tamarinType);
            curByte = fOffset + fSize;
            ++i;
            continue;
        }

        // Collect a storage-unit group of consecutive bitfields
        int64_t unitBytes = std::clamp<int64_t>(f.sizeInBytes > 0 ? f.sizeInBytes : 4, 1, 8);
        int64_t unitBits = unitBytes * 8;
        int64_t grpStartBit = (f.offsetInBits >= 0) ? f.offsetInBits : (curByte * 8);
        int64_t grpUnitBaseBit = (grpStartBit / unitBits) * unitBits;
        int64_t grpUnitEndBit = grpUnitBaseBit + unitBits;
        int64_t grpMaxEndBit = grpStartBit + f.bitWidth;

        std::string bfComment = "bitfield: " + std::to_string(f.bitWidth) + " bits (" + f.name + ")";
        size_t j = i + 1;
        while (j < st.fields.size() && st.fields[j].bitWidth >= 0) {
            const auto& f2 = st.fields[j];
            int64_t f2UnitBytes = std::clamp<int64_t>(f2.sizeInBytes > 0 ? f2.sizeInBytes : 4, 1, 8);
            int64_t f2Bit = (f2.offsetInBits >= 0) ? f2.offsetInBits : grpMaxEndBit;
            if (f2UnitBytes != unitBytes || f2Bit < grpUnitBaseBit || (f2Bit + f2.bitWidth) > grpUnitEndBit) {
                break;
            }
            if (f2Bit + f2.bitWidth > grpMaxEndBit) {
                grpMaxEndBit = f2Bit + f2.bitWidth;
            }
            bfComment += ", " + std::to_string(f2.bitWidth) + " bits (" + f2.name + ")";
            ++j;
        }

        // Find byte limit imposed by the next non-bitfield field or struct size
        int64_t nextLimitByte = (st.sizeInBytes > 0) ? st.sizeInBytes : ((grpMaxEndBit + 7) / 8);
        for (size_t k = j; k < st.fields.size(); ++k) {
            if (st.fields[k].bitWidth < 0 && !st.fields[k].type.isIncompleteArray && st.fields[k].offsetInBits >= 0) {
                nextLimitByte = st.fields[k].offsetInBits / 8;
                break;
            }
            if (st.fields[k].bitWidth >= 0 && st.fields[k].offsetInBits >= 0) {
                nextLimitByte = st.fields[k].offsetInBits / 8;
                break;
            }
        }

        int64_t startByte = std::max(curByte, grpStartBit / 8);
        int64_t rawEndByte = (grpMaxEndBit + 7) / 8;
        int64_t endByte = alignUp(rawEndByte, unitBytes);
        if (nextLimitByte >= rawEndByte && endByte > nextLimitByte) {
            // Packed/SysV layout where a subsequent field shares the trailing bytes of the unit
            endByte = rawEndByte;
        }
        int64_t spanBytes = std::max<int64_t>(1, endByte - startByte);

        std::string storageTy;
        int64_t storageAlign = 1;
        if (spanBytes == 8 && (startByte % 8) == 0) {
            storageTy = "u64";
            storageAlign = 8;
        } else if (spanBytes == 4 && (startByte % 4) == 0) {
            storageTy = "u32";
            storageAlign = 4;
        } else if (spanBytes == 2 && (startByte % 2) == 0) {
            storageTy = "u16";
            storageAlign = 2;
        } else if (spanBytes == 1) {
            storageTy = "u8";
            storageAlign = 1;
        } else if ((spanBytes % 4) == 0 && (startByte % 4) == 0) {
            storageTy = "u32[" + std::to_string(spanBytes / 4) + "]";
            storageAlign = 4;
        } else if ((spanBytes % 2) == 0 && (startByte % 2) == 0) {
            storageTy = "u16[" + std::to_string(spanBytes / 2) + "]";
            storageAlign = 2;
        } else {
            storageTy = "u8[" + std::to_string(spanBytes) + "]";
            storageAlign = 1;
        }

        int64_t naturalStart = alignUp(curByte, storageAlign);
        if (startByte > naturalStart) {
            emitPadBytes(startByte - curByte);
        }

        CField bfField;
        bfField.name = "_bf" + std::to_string(bfCounter++);
        bfField.type.tamarinType = storageTy;
        bfField.sizeInBytes = spanBytes;
        bfField.alignInBytes = storageAlign;
        bfField.offsetInBits = startByte * 8;
        bfField.comment = bfComment;
        outFields.push_back(std::move(bfField));
        curByte = startByte + spanBytes;
        i = j;
    }

    // Ensure total computed struct size matches C sizeof(st)
    if (st.sizeInBytes > 0) {
        int64_t offset = 0;
        int64_t maxAlign = 1;
        for (const auto& f : outFields) {
            if (f.type.isIncompleteArray) continue;
            int64_t a = f.alignInBytes > 0 ? f.alignInBytes : tamarinTypeAlign(f.type.tamarinType);
            int64_t s = f.sizeInBytes > 0 ? f.sizeInBytes : tamarinTypeSize(f.type.tamarinType);
            maxAlign = std::max(maxAlign, a);
            offset = alignUp(offset, a) + s;
        }
        int64_t computedSize = alignUp(offset, maxAlign);
        if (computedSize < st.sizeInBytes) {
            int64_t rem = st.sizeInBytes - offset;
            if (rem > 0) {
                emitPadBytes(rem);
            }
        }
    }

    st.fields = std::move(outFields);
}

void CParser::processStruct(CXCursor cursor, CHeaderModel& model) {
    if (!clang_isCursorDefinition(cursor)) return;

    std::string usr = getCanonicalUSR(cursor);
    if (!usr.empty() && usrToStructIndex_.contains(usr)) return;

    std::string name = normalizeTypeName(toStdString(clang_getCursorSpelling(cursor)));
    if (isUnnamedSpelling(name)) {
        CXType ty = clang_getCursorType(cursor);
        std::string tSpell = normalizeTypeName(toStdString(clang_getTypeSpelling(ty)));
        if (!isUnnamedSpelling(tSpell)) {
            name = tSpell;
        } else {
            name.clear();
        }
    }

    if (!name.empty()) {
        if (!options_.prefixFilter.empty() && !name.starts_with(options_.prefixFilter)) {
            return;
        }
        if (visitedStructs_.contains(name)) return;
        visitedStructs_.insert(name);
    }

    CStruct st;
    st.name = name;
    st.isUnion = false;
    CXType curType = clang_getCursorType(cursor);
    st.sizeInBytes = clang_Type_getSizeOf(curType);
    st.alignInBytes = clang_Type_getAlignOf(curType);

    FieldVisitorContext fCtx{this, &st};
    clang_visitChildren(cursor, visitStructFields, &fCtx);
    flushPendingAnon(&fCtx);
    synthesizeBitfieldLayout(st);

    if (!usr.empty()) {
        usrToStructIndex_[usr] = model.structs.size();
        if (!name.empty()) usrToStructName_[usr] = name;
    }
    model.structs.push_back(std::move(st));
}

CXChildVisitResult CParser::visitStructFields(CXCursor cursor, CXCursor /*parent*/, CXClientData clientData) {
    auto* ctx = static_cast<FieldVisitorContext*>(clientData);
    CXCursorKind kind = clang_getCursorKind(cursor);
    if (kind == CXCursor_UnionDecl || kind == CXCursor_StructDecl) {
        // Defer anonymous record emission until the next FieldDecl: a named field with the
        // same USR consumes the record, while an unnamed member flushes an _anonN placeholder.
        if (clang_Cursor_isAnonymous(cursor) || clang_Cursor_isAnonymousRecordDecl(cursor)) {
            flushPendingAnon(ctx);
            CXType anonTy = clang_getCursorType(cursor);
            ctx->hasPendingAnon = true;
            ctx->pendingAnonUsr = getCanonicalUSR(cursor);
            ctx->pendingAnonSize = clang_Type_getSizeOf(anonTy);
            ctx->pendingAnonAlign = clang_Type_getAlignOf(anonTy);
            if (ctx->pendingAnonSize < 0) ctx->pendingAnonSize = 8;
            if (ctx->pendingAnonAlign < 1) ctx->pendingAnonAlign = 1;
        }
        return CXChildVisit_Continue;
    }
    if (kind == CXCursor_FieldDecl) {
        CXType fType = clang_getCursorType(cursor);
        if (ctx->hasPendingAnon) {
            CXCursor declC = clang_getTypeDeclaration(fType);
            std::string declUsr = clang_Cursor_isNull(declC) ? "" : getCanonicalUSR(declC);
            if (!declUsr.empty() && declUsr == ctx->pendingAnonUsr) {
                ctx->hasPendingAnon = false;
                ctx->pendingAnonUsr.clear();
            } else {
                flushPendingAnon(ctx);
            }
        }
        if (clang_Cursor_isBitField(cursor)) {
            int bw = clang_getFieldDeclBitWidth(cursor);
            // Zero-width bitfields only force alignment in C; libclang offsets already reflect them.
            if (bw == 0) {
                return CXChildVisit_Continue; // Unnamed zero-width bitfield
            }
        }
        CField field;
        field.name = sanitizeIdentifier(toStdString(clang_getCursorSpelling(cursor)));
        if (field.name.empty() || field.name == "_unused") {
            field.name = "_anon" + std::to_string(ctx->st->fields.size());
        }
        field.type = ctx->parser->convertType(fType, cursor);
        if (clang_Cursor_isBitField(cursor)) {
            field.bitWidth = clang_getFieldDeclBitWidth(cursor);
        }
        field.offsetInBits = clang_Cursor_getOffsetOfField(cursor);
        field.sizeInBytes = clang_Type_getSizeOf(fType);
        field.alignInBytes = clang_Type_getAlignOf(fType);
        if (field.sizeInBytes < 0) field.sizeInBytes = 0;
        if (field.alignInBytes < 1) field.alignInBytes = 1;
        ctx->st->fields.push_back(std::move(field));
    }
    return CXChildVisit_Continue;
}

void CParser::processUnion(CXCursor cursor, CHeaderModel& model) {
    if (!clang_isCursorDefinition(cursor)) return;

    std::string usr = getCanonicalUSR(cursor);
    if (!usr.empty() && usrToStructIndex_.contains(usr)) return;

    std::string name = normalizeTypeName(toStdString(clang_getCursorSpelling(cursor)));
    if (isUnnamedSpelling(name)) {
        CXType ty = clang_getCursorType(cursor);
        std::string tSpell = normalizeTypeName(toStdString(clang_getTypeSpelling(ty)));
        if (!isUnnamedSpelling(tSpell)) {
            name = tSpell;
        } else {
            name.clear();
        }
    }

    if (!name.empty()) {
        if (!options_.prefixFilter.empty() && !name.starts_with(options_.prefixFilter)) {
            return;
        }
        if (visitedStructs_.contains(name)) return;
        visitedStructs_.insert(name);
    }

    CStruct un;
    un.name = name;
    un.isUnion = true;
    CXType curType = clang_getCursorType(cursor);
    un.sizeInBytes = clang_Type_getSizeOf(curType);
    un.alignInBytes = clang_Type_getAlignOf(curType);

    FieldVisitorContext fCtx{this, &un};
    clang_visitChildren(cursor, visitStructFields, &fCtx);

    if (!usr.empty()) {
        usrToStructIndex_[usr] = model.structs.size();
        if (!name.empty()) usrToStructName_[usr] = name;
    }
    model.structs.push_back(std::move(un));
}

void CParser::processEnum(CXCursor cursor, CHeaderModel& model) {
    if (!clang_isCursorDefinition(cursor)) return;

    std::string name = normalizeTypeName(toStdString(clang_getCursorSpelling(cursor)));

    CEnum en;
    en.name = name;
    en.underlyingType = getEnumUnderlyingType(cursor, clang_getCursorType(cursor));

    EnumVisitorContext eCtx{&en};
    clang_visitChildren(cursor, visitEnumConstants, &eCtx);

    // Refine underlying type if all constants fit in signed 32-bit int
    if (en.underlyingType == "u32") {
        bool needsU32 = false;
        for (const auto& c : en.constants) {
            if (c.value > INT32_MAX || c.value < INT32_MIN) {
                needsU32 = true;
                break;
            }
        }
        if (!needsU32) en.underlyingType = "int";
    }

    if (isUnnamedSpelling(name)) {
        // Anonymous enum: emit individual constants
        for (const auto& c : en.constants) {
            CConstant constant;
            constant.name = c.name;
            constant.value = std::to_string(c.value);
            if (c.value < INT32_MIN || c.value > INT32_MAX) {
                constant.type = (en.underlyingType == "u32" && c.value >= 0 && c.value <= UINT32_MAX)
                    ? "u32" : "i64";
            } else {
                constant.type = "int";
            }
            knownConstantTypes_[constant.name] = constant.type;
            model.constants.push_back(std::move(constant));
        }
        return;
    }

    if (!options_.prefixFilter.empty() && !name.starts_with(options_.prefixFilter)) {
        return;
    }
    if (visitedEnums_.contains(name)) return;
    visitedEnums_.insert(name);
    enumUnderlyingTypes_[name] = en.underlyingType;
    if (!en.isSequential()) {
        nonSequentialEnums_.insert(name);
    }
    for (const auto& c : en.constants) {
        if (c.value < INT32_MIN || c.value > INT32_MAX) {
            knownConstantTypes_[c.name] = (en.underlyingType == "u32" && c.value >= 0 && c.value <= UINT32_MAX)
                ? "u32" : "i64";
        } else {
            knownConstantTypes_[c.name] = "int";
        }
    }

    model.enums.push_back(std::move(en));
}

CXChildVisitResult CParser::visitEnumConstants(CXCursor cursor, CXCursor /*parent*/, CXClientData clientData) {
    auto* ctx = static_cast<EnumVisitorContext*>(clientData);
    if (clang_getCursorKind(cursor) == CXCursor_EnumConstantDecl) {
        CEnumConstant ec;
        ec.name = toStdString(clang_getCursorSpelling(cursor));
        ec.value = clang_getEnumConstantDeclValue(cursor);
        ctx->en->constants.push_back(std::move(ec));
    }
    return CXChildVisit_Continue;
}

void CParser::processFunction(CXCursor cursor, CHeaderModel& model) {
    std::string name = toStdString(clang_getCursorSpelling(cursor));
    if (name.empty()) return;

    if (!options_.prefixFilter.empty() && !name.starts_with(options_.prefixFilter)) {
        return;
    }
    if (visitedFunctions_.contains(name)) return;
    visitedFunctions_.insert(name);

    CFunction fn;
    fn.name = name;
    CXType retTy = clang_getCursorResultType(cursor);
    fn.returnType = convertType(retTy, cursor);
    fn.isVariadic = clang_Cursor_isVariadic(cursor);

    int numArgs = clang_Cursor_getNumArguments(cursor);
    for (int i = 0; i < numArgs; ++i) {
        CXCursor argCursor = clang_Cursor_getArgument(cursor, i);
        CParam param;
        param.name = sanitizeIdentifier(toStdString(clang_getCursorSpelling(argCursor)));
        if (param.name.empty() || param.name == "_unused") {
            param.name = "arg" + std::to_string(i);
        }
        CXType argTy = clang_getCursorType(argCursor);
        // Decay C array parameters (e.g. int arr[4], char buf[]) to element pointers.
        CXType canonArg = clang_getCanonicalType(argTy);
        if (argTy.kind == CXType_ConstantArray || argTy.kind == CXType_IncompleteArray) {
            param.type = convertArrayParamType(clang_getArrayElementType(argTy));
        } else if (canonArg.kind == CXType_ConstantArray || canonArg.kind == CXType_IncompleteArray) {
            param.type = convertArrayParamType(clang_getArrayElementType(canonArg));
        } else {
            param.type = convertType(argTy, argCursor);
        }
        fn.params.push_back(std::move(param));
    }

    model.functions.push_back(std::move(fn));
}

void CParser::processTypedef(CXCursor cursor, CHeaderModel& model) {
    std::string name = toStdString(clang_getCursorSpelling(cursor));
    if (name.empty()) return;

    if (visitedTypedefs_.contains(name)) return;
    visitedTypedefs_.insert(name);

    CXType uType = clang_getTypedefDeclUnderlyingType(cursor);
    CXCursor declCursor = clang_getTypeDeclaration(uType);
    CXCursorKind declKind = clang_getCursorKind(declCursor);

    // Process record typedefs before prefix filtering so anonymous structs can adopt the alias.
    if (declKind == CXCursor_StructDecl || declKind == CXCursor_UnionDecl || declKind == CXCursor_ClassDecl) {
        std::string usr = getCanonicalUSR(declCursor);
        std::string structSpelling = normalizeTypeName(toStdString(clang_getCursorSpelling(declCursor)));
        bool structUnnamed = isUnnamedSpelling(structSpelling);

        if (!usr.empty()) {
            typedefAliasesForUsr_[usr].push_back(name);
            typedefToUsr_[name] = usr;
        }

        if (structUnnamed) {
            if (!usr.empty() && usrToStructIndex_.contains(usr)) {
                auto& st = model.structs[usrToStructIndex_[usr]];
                if (st.name.empty()) {
                    if (!options_.prefixFilter.empty() && !name.starts_with(options_.prefixFilter)) {
                        st.name.clear();
                    } else {
                        st.name = name;
                        visitedStructs_.insert(name);
                        usrToStructName_[usr] = name;
                    }
                }
            } else if (clang_isCursorDefinition(declCursor)) {
                if (declKind == CXCursor_UnionDecl) processUnion(declCursor, model);
                else processStruct(declCursor, model);
                if (!model.structs.empty() && model.structs.back().name.empty()) {
                    if (options_.prefixFilter.empty() || name.starts_with(options_.prefixFilter)) {
                        model.structs.back().name = name;
                        visitedStructs_.insert(name);
                        if (!usr.empty()) usrToStructName_[usr] = name;
                    }
                }
            }
            typedefMap_[name] = name;
            return;
        }

        if (!options_.prefixFilter.empty() && !name.starts_with(options_.prefixFilter)) {
            return;
        }

        if (structSpelling != name) {
            if (!usr.empty() && usrToStructIndex_.contains(usr)) {
                auto& st = model.structs[usrToStructIndex_[usr]];
                if (st.name == structSpelling) {
                    // Promote C tag names (tag*, _*, *_t, *_s) to the public typedef alias.
                    if (structSpelling.starts_with("tag") || structSpelling.starts_with("_") ||
                        structSpelling.ends_with("_t") || structSpelling.ends_with("_s")) {
                        st.name = name;
                        visitedStructs_.insert(name);
                        usrToStructName_[usr] = name;
                        typedefMap_[structSpelling] = name;
                        typedefMap_[name] = name;
                    } else {
                        typedefMap_[name] = st.name;
                    }
                } else {
                    typedefMap_[name] = st.name.empty() ? structSpelling : st.name;
                }
            } else {
                // Forward declaration `typedef struct Tag Alias;` before `struct Tag { ... };`
                typedefMap_[name] = structSpelling;
            }
        }
        return;
    }

    if (!options_.prefixFilter.empty() && !name.starts_with(options_.prefixFilter)) {
        return;
    }

    if (declKind == CXCursor_EnumDecl) {
        std::string enumSpelling = normalizeTypeName(toStdString(clang_getCursorSpelling(declCursor)));
        if (isUnnamedSpelling(enumSpelling)) {
            if (visitedEnums_.contains(name)) return;
            CEnum en;
            en.name = name;
            en.underlyingType = getEnumUnderlyingType(declCursor, uType);
            EnumVisitorContext eCtx{&en};
            clang_visitChildren(declCursor, visitEnumConstants, &eCtx);
            if (en.underlyingType == "u32") {
                bool needsU32 = false;
                for (const auto& c : en.constants) {
                    if (c.value > INT32_MAX || c.value < INT32_MIN) {
                        needsU32 = true;
                        break;
                    }
                }
                if (!needsU32) en.underlyingType = "int";
            }
            visitedEnums_.insert(name);
            enumUnderlyingTypes_[name] = en.underlyingType;
            if (!en.isSequential()) {
                nonSequentialEnums_.insert(name);
            }
            for (const auto& c : en.constants) {
                if (c.value < INT32_MIN || c.value > INT32_MAX) {
                    knownConstantTypes_[c.name] = (en.underlyingType == "u32" && c.value >= 0 && c.value <= UINT32_MAX)
                        ? "u32" : "i64";
                } else {
                    knownConstantTypes_[c.name] = "int";
                }
            }
            model.enums.push_back(std::move(en));
            return;
        }
        if (enumSpelling != name) {
            if (enumSpelling.starts_with("_") || enumSpelling.starts_with("tag")) {
                for (auto& en : model.enums) {
                    if (en.name == enumSpelling) {
                        en.name = name;
                        visitedEnums_.insert(name);
                        enumUnderlyingTypes_[name] = en.underlyingType;
                        if (nonSequentialEnums_.contains(enumSpelling)) {
                            nonSequentialEnums_.insert(name);
                        }
                        typedefMap_[enumSpelling] = name;
                        typedefMap_[name] = name;
                        return;
                    }
                }
            }
            typedefMap_[name] = enumSpelling;
            return;
        }
    }

    CType target = convertType(uType, cursor);
    std::string resolvedTarget = target.tamarinType;
    std::unordered_set<std::string> seen;
    while (typedefMap_.contains(resolvedTarget) && typedefMap_[resolvedTarget] != resolvedTarget && !seen.contains(resolvedTarget)) {
        seen.insert(resolvedTarget);
        resolvedTarget = typedefMap_[resolvedTarget];
    }
    typedefMap_[name] = resolvedTarget;

    CTypedef td;
    td.name = name;
    td.targetType = target;
    model.typedefs.push_back(std::move(td));
}

void CParser::processMacro(CXCursor cursor, CHeaderModel& /*model*/) {
    if (clang_Cursor_isMacroFunctionLike(cursor)) return;

    std::string name = toStdString(clang_getCursorSpelling(cursor));
    if (name.empty() || name.starts_with("_")) return;

    if (!options_.prefixFilter.empty() && !name.starts_with(options_.prefixFilter)) {
        return;
    }

    // Deduplicate repeated macro definitions across included headers.
    if (!visitedMacros_.insert(name).second) return;

    CandidateMacro cand;
    cand.name = name;

    // Optional libclang evaluation if supported by this clang version
    if (CXEvalResult evalRes = clang_Cursor_Evaluate(cursor)) {
        CXEvalResultKind ek = clang_EvalResult_getKind(evalRes);
        if (ek == CXEval_Int) {
            long long v = clang_EvalResult_getAsLongLong(evalRes);
            cand.evalHintVal = std::to_string(v);
            cand.evalHintType = (v < INT32_MIN || v > INT32_MAX) ? "i64" : "int";
        } else if (ek == CXEval_Float) {
            double d = clang_EvalResult_getAsDouble(evalRes);
            cand.evalHintVal = std::to_string(d);
            cand.evalHintType = "double";
        }
        clang_EvalResult_dispose(evalRes);
    }

    CXSourceRange range = clang_getCursorExtent(cursor);
    CXToken* tokens = nullptr;
    unsigned numTokens = 0;
    clang_tokenize(tu_, range, &tokens, &numTokens);

    // Token 0 is the macro name; collect only replacement tokens for deferred resolution.
    if (numTokens >= 2) {
        for (unsigned i = 1; i < numTokens; ++i) {
            CXTokenKind tk = clang_getTokenKind(tokens[i]);
            if (tk == CXToken_Comment) continue;
            std::string spelling = toStdString(clang_getTokenSpelling(tu_, tokens[i]));
            if (!spelling.empty()) {
                cand.tokens.push_back({tk, std::move(spelling)});
            }
        }
    }

    if (tokens) {
        clang_disposeTokens(tu_, tokens, numTokens);
    }

    if (!cand.tokens.empty()) {
        candidateMacros_.push_back(std::move(cand));
    }
}

void CParser::resolveMacros(CHeaderModel& model) {
    struct ParsedMacro {
        std::string name;
        std::vector<MacroToken> tokens;
        std::string castHint;
        std::vector<std::string> refIdents;
        bool valid = true;
    };

    auto isKnownTypeOrStruct = [&](const std::string& s) {
        return isCTypeKeyword(s) || visitedStructs_.contains(s) ||
               visitedEnums_.contains(s) || typedefMap_.contains(s);
    };

    std::vector<ParsedMacro> parsed;
    parsed.reserve(candidateMacros_.size());

    for (const auto& cand : candidateMacros_) {
        ParsedMacro pm;
        pm.name = cand.name;
        pm.tokens = cand.tokens;

        // Reject blacklisted keywords/attributes and unsupported statement punctuation.
        for (const auto& tok : pm.tokens) {
            if (isBlacklistedMacroToken(tok.text)) {
                pm.valid = false;
                break;
            }
        }
        if (!pm.valid) continue;

        // Unwrap *_C(arg) width wrappers (e.g. INT64_C, SDL_UINT64_C) before rejecting calls.
        {
            std::vector<MacroToken> unwrapped;
            for (size_t i = 0; i < pm.tokens.size(); ++i) {
                if (i + 1 < pm.tokens.size() &&
                    isIdentifierTokenStr(pm.tokens[i].text) &&
                    pm.tokens[i].text.ends_with("_C") &&
                    pm.tokens[i + 1].text == "(") {
                    size_t depth = 0;
                    size_t closeIdx = pm.tokens.size();
                    for (size_t j = i + 1; j < pm.tokens.size(); ++j) {
                        if (pm.tokens[j].text == "(") ++depth;
                        else if (pm.tokens[j].text == ")") {
                            --depth;
                            if (depth == 0) {
                                closeIdx = j;
                                break;
                            }
                        }
                    }
                    if (closeIdx < pm.tokens.size() && closeIdx > i + 2) {
                        if (pm.tokens[i].text.find("UINT64") != std::string::npos ||
                            pm.tokens[i].text.find("U64") != std::string::npos) {
                            pm.castHint = "u64";
                        } else if (pm.tokens[i].text.find("64") != std::string::npos) {
                            pm.castHint = "i64";
                        }
                        unwrapped.push_back({CXToken_Punctuation, "("});
                        for (size_t k = i + 2; k < closeIdx; ++k) {
                            unwrapped.push_back(pm.tokens[k]);
                        }
                        unwrapped.push_back({CXToken_Punctuation, ")"});
                        i = closeIdx;
                        continue;
                    }
                }
                unwrapped.push_back(pm.tokens[i]);
            }
            pm.tokens = std::move(unwrapped);
        }

        // Reject remaining function-like macro or function calls: IDENT ( ... ).
        for (size_t i = 0; i + 1 < pm.tokens.size(); ++i) {
            if (isIdentifierTokenStr(pm.tokens[i].text) && pm.tokens[i + 1].text == "(") {
                pm.valid = false;
                break;
            }
        }
        if (!pm.valid) continue;

        // Iteratively strip scalar C-style casts while preserving width hints.
        bool strippedAny = true;
        while (strippedAny && pm.valid) {
            strippedAny = false;
            for (size_t i = 0; i < pm.tokens.size(); ++i) {
                if (pm.tokens[i].text != "(") continue;
                size_t closeIdx = pm.tokens.size();
                bool nestedParen = false;
                for (size_t j = i + 1; j < pm.tokens.size(); ++j) {
                    if (pm.tokens[j].text == "(") {
                        nestedParen = true;
                        break;
                    }
                    if (pm.tokens[j].text == ")") {
                        closeIdx = j;
                        break;
                    }
                }
                if (nestedParen || closeIdx >= pm.tokens.size() || closeIdx == i + 1) continue;
                if (closeIdx + 1 >= pm.tokens.size()) continue; // Nothing after ')'

                bool allTypeTokens = true;
                bool hasNonStarType = false;
                bool hasPointerStar = false;
                std::string localHint;
                for (size_t k = i + 1; k < closeIdx; ++k) {
                    const std::string& t = pm.tokens[k].text;
                    if (t == "*") {
                        hasPointerStar = true;
                    } else if (isKnownTypeOrStruct(t)) {
                        hasNonStarType = true;
                        if (t == "size_t" || t == "__size_t" || t == "uintptr_t") localHint = "usize";
                        else if (t == "uint64_t" || t == "Uint64") localHint = "u64";
                        else if (t == "int64_t" || t == "Sint64") localHint = "i64";
                        else if (t == "uint32_t" || t == "Uint32") localHint = "u32";
                    } else {
                        allTypeTokens = false;
                        break;
                    }
                }
                if (!allTypeTokens || !hasNonStarType) continue;

                // Ensure the token after ')' can start an expression (including unary -, +, ~, !, ()
                const std::string& nextTok = pm.tokens[closeIdx + 1].text;
                if (nextTok == ")" || nextTok == "*" || nextTok == "/" || nextTok == "%" ||
                    nextTok == "&" || nextTok == "|" || nextTok == "^" ||
                    nextTok == "<<" || nextTok == ">>" || nextTok == "==" || nextTok == "!=" ||
                    nextTok == "<" || nextTok == ">" || nextTok == "<=" || nextTok == ">=" ||
                    nextTok == "&&" || nextTok == "||") {
                    continue;
                }

                if (hasPointerStar) {
                    // Pointer-cast macros (e.g. (void*)0, (HWND)-1) cannot become scalar constants.
                    pm.valid = false;
                    break;
                }
                if (!localHint.empty() && pm.castHint.empty()) {
                    pm.castHint = localHint;
                }
                // Erase tokens [i .. closeIdx]
                pm.tokens.erase(pm.tokens.begin() + static_cast<ptrdiff_t>(i),
                                pm.tokens.begin() + static_cast<ptrdiff_t>(closeIdx + 1));
                strippedAny = true;
                break;
            }
        }
        if (!pm.valid || pm.tokens.empty()) continue;

        // Reject leftover C type keywords, function names, or struct names in RHS.
        for (const auto& tok : pm.tokens) {
            if (isIdentifierTokenStr(tok.text)) {
                if (isCTypeKeyword(tok.text) || visitedFunctions_.contains(tok.text) ||
                    visitedStructs_.contains(tok.text)) {
                    pm.valid = false;
                    break;
                }
                if (tok.text != "true" && tok.text != "false") {
                    pm.refIdents.push_back(tok.text);
                }
            }
        }
        if (!pm.valid) continue;

        // Validate single string/char literal
        if (pm.tokens.size() == 1 && pm.tokens[0].kind == CXToken_Literal) {
            const std::string& lit = pm.tokens[0].text;
            if (lit.starts_with("\"") && !isValidStringLiteralToken(lit)) continue;
        }

        // Balance check for parentheses
        int depth = 0;
        for (const auto& tok : pm.tokens) {
            if (tok.text == "(") ++depth;
            else if (tok.text == ")") {
                --depth;
                if (depth < 0) { pm.valid = false; break; }
            }
        }
        if (depth != 0 || !pm.valid) continue;

        parsed.push_back(std::move(pm));
    }

    // Fixed-point prune: keep only macros whose referenced identifiers resolve to known
    // enum constants or other surviving macros.
    std::unordered_set<std::string> validMacroNames;
    for (const auto& pm : parsed) {
        validMacroNames.insert(pm.name);
    }
    bool changed = true;
    while (changed) {
        changed = false;
        for (auto& pm : parsed) {
            if (!pm.valid) continue;
            for (const auto& id : pm.refIdents) {
                if (id == pm.name || (!knownConstantTypes_.contains(id) && !validMacroNames.contains(id))) {
                    pm.valid = false;
                    validMacroNames.erase(pm.name);
                    changed = true;
                    break;
                }
            }
        }
    }

    // Classify surviving macros and emit in source order.
    for (auto& pm : parsed) {
        if (!pm.valid) continue;

        // Unwrap outer parentheses only when checking single literal classification
        size_t lo = 0, hi = pm.tokens.size();
        while (hi - lo >= 2 && pm.tokens[lo].text == "(" && pm.tokens[hi - 1].text == ")") {
            int d = 0;
            bool wrapsAll = true;
            for (size_t k = lo; k + 1 < hi; ++k) {
                if (pm.tokens[k].text == "(") ++d;
                else if (pm.tokens[k].text == ")") {
                    --d;
                    if (d == 0) { wrapsAll = false; break; }
                }
            }
            if (!wrapsAll) break;
            ++lo;
            --hi;
        }

        // Check for single literal (with optional unary ~, -, +)
        bool hasUnaryPrefix = false;
        bool hasTilde = false;
        size_t litIdx = lo;
        if (hi - lo == 2 && (pm.tokens[lo].text == "~" || pm.tokens[lo].text == "-" || pm.tokens[lo].text == "+")) {
            hasUnaryPrefix = true;
            hasTilde = (pm.tokens[lo].text == "~");
            litIdx = lo + 1;
        }

        std::string inferredType;
        if (!hasUnaryPrefix && hi - lo == 1 && pm.tokens[lo].text.starts_with("\"")) {
            inferredType = "string";
        } else if (!hasUnaryPrefix && hi - lo == 1 && pm.tokens[lo].text.starts_with("'")) {
            inferredType = "char";
        } else if (litIdx + 1 == hi && pm.tokens[litIdx].kind == CXToken_Literal) {
            std::string& tokText = pm.tokens[litIdx].text;
            bool isHex = tokText.starts_with("0x") || tokText.starts_with("0X");
            // Check hex float syntax before integer suffix stripping so 0x...f stays an integer.
            if (isHex) {
                FloatLiteralInfo fl = inspectFloatToken(tokText);
                if (fl.isFloatLiteral) {
                    inferredType = fl.isSinglePrecision ? "float" : "double";
                } else {
                    IntSuffixInfo si = inspectIntSuffix(tokText, /*isHex=*/true);
                    if (!si.valid) continue;
                    std::string digits = si.strippedToken.substr(2);
                    uint64_t val = 0;
                    auto [ptr, ec] = std::from_chars(digits.data(), digits.data() + digits.size(), val, 16);
                    if (ec != std::errc()) {
                        inferredType = si.hasU ? "u64" : "i64";
                    } else if (si.hasLL) {
                        inferredType = si.hasU ? "u64" : "i64";
                    } else if (val > 0x7FFFFFFFFFFFFFFFULL || (si.hasU && val > 0xFFFFFFFFULL)) {
                        inferredType = "u64";
                    } else if (val > 0xFFFFFFFFULL || digits.size() > 8 || (hasTilde && val > 0x7FFFFFFFULL)) {
                        inferredType = si.hasU ? "u64" : "i64";
                    } else if (val > 0x7FFFFFFFULL && !hasUnaryPrefix) {
                        inferredType = "u32";
                    } else if (pm.castHint == "u64" || pm.castHint == "i64" || pm.castHint == "usize") {
                        inferredType = pm.castHint;
                    } else {
                        inferredType = "int";
                    }
                    tokText = si.strippedToken;
                }
            } else {
                FloatLiteralInfo fl = inspectFloatToken(tokText);
                if (fl.isFloatLiteral) {
                    inferredType = fl.isSinglePrecision ? "float" : "double";
                } else if (std::isdigit(static_cast<unsigned char>(tokText[0]))) {
                    IntSuffixInfo si = inspectIntSuffix(tokText, /*isHex=*/false);
                    if (!si.valid) continue;
                    uint64_t val = 0;
                    auto [ptr, ec] = std::from_chars(si.strippedToken.data(),
                                                     si.strippedToken.data() + si.strippedToken.size(),
                                                     val, 10);
                    if (si.hasLL) {
                        inferredType = si.hasU ? "u64" : "i64";
                    } else if (ec != std::errc() || val > 0x7FFFFFFFFFFFFFFFULL) {
                        inferredType = "u64";
                    } else if (val > static_cast<uint64_t>(INT32_MAX)) {
                        bool isNegIntMin = (pm.tokens[lo].text == "-" && val == 2147483648ULL);
                        if (isNegIntMin) inferredType = "int";
                        else if (si.hasU && val <= 0xFFFFFFFFULL && !hasUnaryPrefix) inferredType = "u32";
                        else inferredType = si.hasU ? "u64" : "i64";
                    } else if (pm.castHint == "u64" || pm.castHint == "i64" || pm.castHint == "usize") {
                        inferredType = pm.castHint;
                    } else {
                        inferredType = "int";
                    }
                    tokText = si.strippedToken;
                } else {
                    inferredType = "int";
                }
            }
        } else {
            // Compound / alias expression: strip suffixes on numeric tokens & infer type from components
            bool sawFloat = false;
            bool sawDouble = false;
            bool sawU64 = false;
            bool sawI64 = false;
            bool sawU32 = false;
            for (auto& tok : pm.tokens) {
                if (tok.kind == CXToken_Literal) {
                    if (tok.text.starts_with("0x") || tok.text.starts_with("0X")) {
                        FloatLiteralInfo fl = inspectFloatToken(tok.text);
                        if (fl.isFloatLiteral) {
                            if (fl.isSinglePrecision) sawFloat = true;
                            else sawDouble = true;
                        } else {
                            IntSuffixInfo si = inspectIntSuffix(tok.text, true);
                            if (si.valid) {
                                if (si.hasLL) { if (si.hasU) sawU64 = true; else sawI64 = true; }
                                std::string digits = si.strippedToken.substr(2);
                                uint64_t val = 0;
                                auto [ptr, ec] = std::from_chars(digits.data(), digits.data() + digits.size(), val, 16);
                                if (ec != std::errc() || val > 0x7FFFFFFFFFFFFFFFULL) sawU64 = true;
                                else if (val > 0xFFFFFFFFULL || digits.size() > 8) sawI64 = true;
                                tok.text = si.strippedToken;
                            }
                        }
                    } else if (std::isdigit(static_cast<unsigned char>(tok.text[0]))) {
                        FloatLiteralInfo fl = inspectFloatToken(tok.text);
                        if (fl.isFloatLiteral) {
                            if (fl.isSinglePrecision) sawFloat = true;
                            else sawDouble = true;
                        } else {
                            IntSuffixInfo si = inspectIntSuffix(tok.text, false);
                            if (si.valid) {
                                if (si.hasLL) { if (si.hasU) sawU64 = true; else sawI64 = true; }
                                uint64_t val = 0;
                                auto [ptr, ec] = std::from_chars(si.strippedToken.data(),
                                                                 si.strippedToken.data() + si.strippedToken.size(),
                                                                 val, 10);
                                if (ec != std::errc() || val > 0x7FFFFFFFFFFFFFFFULL) sawU64 = true;
                                else if (val > static_cast<uint64_t>(INT32_MAX)) sawI64 = true;
                                tok.text = si.strippedToken;
                            }
                        }
                    }
                } else if (isIdentifierTokenStr(tok.text)) {
                    auto it = knownConstantTypes_.find(tok.text);
                    if (it != knownConstantTypes_.end()) {
                        if (it->second == "float") sawFloat = true;
                        else if (it->second == "double") sawDouble = true;
                        else if (it->second == "u64") sawU64 = true;
                        else if (it->second == "i64") sawI64 = true;
                        else if (it->second == "u32") sawU32 = true;
                    }
                }
            }
            if (sawDouble) inferredType = "double";
            else if (sawFloat) inferredType = "float";
            else if (sawU64) inferredType = "u64";
            else if (sawI64) inferredType = "i64";
            else if (sawU32) inferredType = "u32";
            else if (!pm.castHint.empty()) inferredType = pm.castHint;
            else inferredType = "int";
        }

        // Reconstruct token string cleanly
        std::string valStr;
        for (size_t i = 0; i < pm.tokens.size(); ++i) {
            const std::string& t = pm.tokens[i].text;
            if (!valStr.empty() && !t.empty()) {
                char last = valStr.back();
                char first = t.front();
                if ((std::isalnum(static_cast<unsigned char>(last)) || last == '_') &&
                    (std::isalnum(static_cast<unsigned char>(first)) || first == '_')) {
                    valStr += ' ';
                }
            }
            valStr += t;
        }
        if (valStr.empty()) continue;

        CConstant c;
        c.name = pm.name;
        c.value = valStr;
        c.type = inferredType;
        knownConstantTypes_[c.name] = c.type;
        model.constants.push_back(std::move(c));
    }
}

std::string CParser::remapTypeString(const std::string& typeStr) const {
    if (typeStr.empty()) return typeStr;

    std::string mainType = typeStr;
    std::string commentSuffix;
    size_t commentPos = typeStr.find(" /*");
    if (commentPos != std::string::npos) {
        mainType = typeStr.substr(0, commentPos);
        commentSuffix = typeStr.substr(commentPos);
    }

    if (mainType.starts_with("(")) {
        size_t closeParen = mainType.find(")[");
        if (closeParen != std::string::npos) {
            std::string inner = mainType.substr(1, closeParen - 1);
            std::string arraySuffix = mainType.substr(closeParen + 1);
            return "(" + remapTypeString(inner) + ")" + arraySuffix + commentSuffix;
        }
    }

    size_t pos = 0;
    while (pos < mainType.size()) {
        if (mainType[pos] == '*' || std::isspace(static_cast<unsigned char>(mainType[pos]))) {
            ++pos;
        } else if (mainType.compare(pos, 6, "const ") == 0) {
            pos += 6;
        } else {
            break;
        }
    }

    std::string prefixQuals = mainType.substr(0, pos);
    std::string rest = mainType.substr(pos);

    size_t bracketPos = rest.find('[');
    std::string baseName = (bracketPos != std::string::npos) ? rest.substr(0, bracketPos) : rest;
    std::string arraySuffix = (bracketPos != std::string::npos) ? rest.substr(bracketPos) : "";
    while (!baseName.empty() && std::isspace(static_cast<unsigned char>(baseName.back()))) {
        baseName.pop_back();
    }

    std::unordered_set<std::string> seen;
    while (typedefMap_.contains(baseName) && typedefMap_.at(baseName) != baseName && !seen.contains(baseName)) {
        seen.insert(baseName);
        baseName = typedefMap_.at(baseName);
    }

    if (nonSequentialEnums_.contains(baseName)) {
        auto uit = enumUnderlyingTypes_.find(baseName);
        baseName = (uit != enumUnderlyingTypes_.end()) ? uit->second : "int";
    }

    // Collapse external undefined opaque structs behind pointers to *void when requested
    // or when the external type is excluded by --prefix.
    if (!prefixQuals.empty() && !visitedStructs_.contains(baseName) && opaqueStructs_.contains(baseName)) {
        bool isExt = externalOpaqueCandidates_.contains(baseName) ||
                     (!options_.prefixFilter.empty() && !baseName.starts_with(options_.prefixFilter));
        if (options_.externalOpaqueAsVoid && isExt) {
            baseName = "void";
        } else if (!options_.prefixFilter.empty() && !baseName.starts_with(options_.prefixFilter) &&
                   externalOpaqueCandidates_.contains(baseName)) {
            baseName = "void";
        }
    }

    return prefixQuals + baseName + arraySuffix + commentSuffix;
}

void CParser::resolveSecondPass(CHeaderModel& model) {
    // Resolve USR-tracked forward typedefs and name anonymous structs from their aliases.
    for (const auto& [usr, aliases] : typedefAliasesForUsr_) {
        if (aliases.empty()) continue;
        if (usrToStructIndex_.contains(usr)) {
            CStruct& st = model.structs[usrToStructIndex_[usr]];
            if (st.name.empty()) {
                for (const auto& a : aliases) {
                    if (options_.prefixFilter.empty() || a.starts_with(options_.prefixFilter)) {
                        st.name = a;
                        visitedStructs_.insert(a);
                        break;
                    }
                }
            }
            if (!st.name.empty()) {
                for (const auto& a : aliases) {
                    if (a != st.name) {
                        if (st.name.starts_with("tag") || st.name.starts_with("_") ||
                            st.name.ends_with("_t") || st.name.ends_with("_s")) {
                            typedefMap_[st.name] = a;
                            st.name = a;
                            visitedStructs_.insert(a);
                        } else {
                            typedefMap_[a] = st.name;
                        }
                    }
                }
            }
        }
    }

    // Remove any remaining unnamed structs that were filtered out
    model.structs.erase(
        std::remove_if(model.structs.begin(), model.structs.end(),
                       [](const CStruct& s) { return s.name.empty(); }),
        model.structs.end());

    // Remap field, parameter, return, and typedef type references through resolved aliases.
    for (auto& st : model.structs) {
        for (auto& f : st.fields) {
            f.type.tamarinType = remapTypeString(f.type.tamarinType);
        }
    }
    for (auto& fn : model.functions) {
        fn.returnType.tamarinType = remapTypeString(fn.returnType.tamarinType);
        for (auto& p : fn.params) {
            p.type.tamarinType = remapTypeString(p.type.tamarinType);
        }
    }
    for (auto& td : model.typedefs) {
        td.targetType.tamarinType = remapTypeString(td.targetType.tamarinType);
    }

    // Synthesize 1-byte stubs only for opaque structs still referenced after remapping.
    std::unordered_set<std::string> stillNeededOpaque;
    auto checkTypeRef = [&](const std::string& typeStr) {
        std::string mainType = typeStr;
        size_t commentPos = typeStr.find(" /*");
        if (commentPos != std::string::npos) mainType = typeStr.substr(0, commentPos);
        size_t pos = 0;
        while (pos < mainType.size()) {
            if (mainType[pos] == '*' || std::isspace(static_cast<unsigned char>(mainType[pos]))) ++pos;
            else if (mainType.compare(pos, 6, "const ") == 0) pos += 6;
            else break;
        }
        std::string rest = mainType.substr(pos);
        size_t bp = rest.find('[');
        std::string base = (bp != std::string::npos) ? rest.substr(0, bp) : rest;
        while (!base.empty() && std::isspace(static_cast<unsigned char>(base.back()))) base.pop_back();
        if (opaqueStructs_.contains(base) && !visitedStructs_.contains(base)) {
            stillNeededOpaque.insert(base);
        }
    };

    for (const auto& st : model.structs) {
        for (const auto& f : st.fields) checkTypeRef(f.type.tamarinType);
    }
    for (const auto& fn : model.functions) {
        checkTypeRef(fn.returnType.tamarinType);
        for (const auto& p : fn.params) checkTypeRef(p.type.tamarinType);
    }

    for (const auto& opName : stillNeededOpaque) {
        if (!visitedStructs_.contains(opName)) {
            if (!options_.prefixFilter.empty() && !opName.starts_with(options_.prefixFilter) &&
                externalOpaqueCandidates_.contains(opName)) {
                continue;
            }
            CStruct st;
            st.name = opName;
            st.sizeInBytes = 1;
            model.structs.push_back(std::move(st));
            visitedStructs_.insert(opName);
        }
    }
}

bool CParser::parse(CHeaderModel& outModel, std::string& outError) {
    outModel.headerPath = options_.headerPath;

    std::vector<const char*> args;
    args.push_back("-x");
    args.push_back("c");
    args.push_back("-std=c11");
    args.push_back("-D__TAMARIN_BINDGEN__=1");

    std::vector<std::string> incFlags;
    for (const auto& inc : options_.includeDirs) {
        incFlags.push_back("-I" + inc);
    }
    for (const auto& flag : incFlags) {
        args.push_back(flag.c_str());
    }

    std::vector<std::string> defFlags;
    for (const auto& def : options_.defines) {
        defFlags.push_back("-D" + def);
    }
    for (const auto& flag : defFlags) {
        args.push_back(flag.c_str());
    }

    for (const auto& extra : options_.extraClangArgs) {
        args.push_back(extra.c_str());
    }

    // DetailedPreprocessingRecord enables macro cursors; SkipFunctionBodies avoids parsing impls.
    unsigned flags = CXTranslationUnit_DetailedPreprocessingRecord |
                     CXTranslationUnit_SkipFunctionBodies;

    tu_ = clang_parseTranslationUnit(
        index_,
        options_.headerPath.c_str(),
        args.data(),
        static_cast<int>(args.size()),
        nullptr,
        0,
        flags
    );

    if (!tu_) {
        outError = "Failed to parse translation unit with libclang: " + options_.headerPath;
        return false;
    }

    // Ignore non-fatal libclang diagnostics so headers with partial include graphs still parse.
    unsigned numDiag = clang_getNumDiagnostics(tu_);
    for (unsigned i = 0; i < numDiag; ++i) {
        CXDiagnostic diag = clang_getDiagnostic(tu_, i);
        CXDiagnosticSeverity sev = clang_getDiagnosticSeverity(diag);
        if (sev >= CXDiagnostic_Error) {
            std::string diagMsg = toStdString(clang_formatDiagnostic(diag, clang_defaultDiagnosticDisplayOptions()));
            if (sev >= CXDiagnostic_Fatal) {
                outError += diagMsg + "\n";
            }
        }
        clang_disposeDiagnostic(diag);
    }

    CXCursor root = clang_getTranslationUnitCursor(tu_);
    VisitorContext ctx{this, &outModel};
    clang_visitChildren(root, visitTopLevel, &ctx);

    resolveSecondPass(outModel);
    resolveMacros(outModel);

    return true;
}

} // namespace tamarin::bindgen
