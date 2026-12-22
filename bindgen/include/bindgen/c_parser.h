// c_parser.h - libclang-based C header parser.

#pragma once

#include "bindgen/c_types.h"
#include <clang-c/Index.h>
#include <string>
#include <vector>
#include <unordered_set>
#include <unordered_map>

namespace tamarin::bindgen {

/// Configuration controlling header filtering, Clang flags, and opaque handling.
struct ParserOptions {
    std::string headerPath;
    std::vector<std::string> includeDirs;
    std::vector<std::string> defines;
    std::vector<std::string> extraClangArgs;
    std::string prefixFilter;
    bool includeSystemHeaders = false;
    bool externalOpaqueAsVoid = false;
};

/// Parses a C header via libclang into a normalized `CHeaderModel`.
class CParser {
public:
    explicit CParser(ParserOptions options);
    ~CParser();

    /// Parses the configured header, resolves typedef/opaque references, and extracts macro constants.
    bool parse(CHeaderModel& outModel, std::string& outError);

private:
    struct MacroToken {
        CXTokenKind kind;
        std::string text;
    };

    struct CandidateMacro {
        std::string name;
        std::vector<MacroToken> tokens;
        std::string evalHintType;
        std::string evalHintVal;
    };

    ParserOptions options_;
    CXIndex index_ = nullptr;
    CXTranslationUnit tu_ = nullptr;

    std::unordered_set<std::string> visitedStructs_;
    std::unordered_set<std::string> visitedEnums_;
    std::unordered_set<std::string> visitedTypedefs_;
    std::unordered_set<std::string> visitedFunctions_;
    std::unordered_set<std::string> visitedMacros_;
    std::unordered_set<std::string> opaqueStructs_;
    std::unordered_set<std::string> externalOpaqueCandidates_;
    std::unordered_map<std::string, std::string> typedefMap_;
    std::unordered_map<std::string, std::string> enumUnderlyingTypes_;
    std::unordered_set<std::string> nonSequentialEnums_;
    std::unordered_map<std::string, std::string> knownConstantTypes_;
    std::unordered_map<std::string, size_t> usrToStructIndex_;
    std::unordered_map<std::string, std::string> usrToStructName_;
    std::unordered_map<std::string, std::vector<std::string>> typedefAliasesForUsr_;
    std::unordered_map<std::string, std::string> typedefToUsr_;
    std::vector<CandidateMacro> candidateMacros_;

    bool isFromTargetHeader(CXCursor cursor) const;
    CType convertType(CXType type, CXCursor cursor = clang_getNullCursor());
    CType convertArrayParamType(CXType arrayType);
    std::string getEnumUnderlyingType(CXCursor enumCursor, CXType enumType) const;
    std::string remapTypeString(const std::string& typeStr) const;

    void processStruct(CXCursor cursor, CHeaderModel& model);
    void processUnion(CXCursor cursor, CHeaderModel& model);
    void processEnum(CXCursor cursor, CHeaderModel& model);
    void processFunction(CXCursor cursor, CHeaderModel& model);
    void processTypedef(CXCursor cursor, CHeaderModel& model);
    void processMacro(CXCursor cursor, CHeaderModel& model);
    void synthesizeBitfieldLayout(CStruct& st);
    void resolveMacros(CHeaderModel& model);
    void resolveSecondPass(CHeaderModel& model);

    static CXChildVisitResult visitTopLevel(CXCursor cursor, CXCursor parent, CXClientData clientData);
    static CXChildVisitResult visitStructFields(CXCursor cursor, CXCursor parent, CXClientData clientData);
    static CXChildVisitResult visitEnumConstants(CXCursor cursor, CXCursor parent, CXClientData clientData);
};

} // namespace tamarin::bindgen
