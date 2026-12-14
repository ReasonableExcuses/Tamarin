// ============================================================================
// navigation.h - Tamarin LSP Hover, Go-To-Definition, References & Symbols
// ============================================================================
#pragma once

#include "lsp/protocol.h"
#include "lsp/vfs.h"
#include "lsp/analyzer.h"
#include "tamarin/lexer/token.h"

#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace tamarin::lsp {

struct SourceToken {
    tamarin::lexer::TokenKind kind = tamarin::lexer::TokenKind::Eof;
    uint32_t offset = 0;
    uint32_t length = 0;
};

inline std::string_view tokenText(const std::string& text, const SourceToken& tok) {
    if (tok.offset >= text.size()) return {};
    size_t len = std::min<size_t>(tok.length, text.size() - tok.offset);
    return std::string_view(text).substr(tok.offset, len);
}

struct LexicalBinding {
    std::string name;
    const ast::TypeNode* type = nullptr;
    SourceLocation loc;
    bool isConst = false;
    bool isParam = false;
    size_t scopeStart = 0;
    size_t scopeEnd = 0;
};

struct ScopeContext {
    const ast::FunctionDecl* enclosingFn = nullptr;
    const ast::StructDecl* enclosingStruct = nullptr;
    const ast::MethodDecl* enclosingMethod = nullptr;
    const ast::ImplDecl* enclosingImpl = nullptr;
    size_t fnStart = 0;
    size_t fnEnd = 0;
    std::vector<LexicalBinding> locals;
};

/// Tokenize source text using the Tamarin lexer (comments skipped, strings preserved as StringLiteral)
std::vector<SourceToken> tokenizeSource(const std::string& text);

/// Locate the identifier token offset of a declaration/member/parameter name
size_t findDeclNameOffset(const std::vector<SourceToken>& tokens,
                          const std::string& text,
                          size_t declLocOffset,
                          const std::string& name,
                          bool isCallable);

/// Compute [start, end) byte span of a declaration or block
std::pair<size_t, size_t> findDeclByteSpan(const std::vector<SourceToken>& tokens,
                                           size_t declLocOffset,
                                           size_t bodyLocOffset,
                                           bool hasBody);

/// Resolve enclosing declaration and all visible lexical bindings at `cursorOffset`
ScopeContext collectScopeAtOffset(const std::vector<SourceToken>& tokens,
                                  const std::string& text,
                                  const ast::Program& program,
                                  size_t cursorOffset);

/// Strip module mangled prefix (e.g. `helper_`) from AST declaration names mutated by Sema
std::string unmangleModuleSymbolName(const driver::Module& mod, const std::string& name);

/// Resolve a StructDecl by name across the current program and imported modules
const ast::StructDecl* findStructDecl(const AnalysisResult& analysis,
                                      const std::string& name,
                                      std::string* outModuleUri = nullptr);

/// Resolve an EnumDecl by name across the current program and imported modules
const ast::EnumDecl* findEnumDecl(const AnalysisResult& analysis,
                                  const std::string& name,
                                  std::string* outModuleUri = nullptr);

/// Resolve the StructDecl name for a TypeNode (unwrapping references/pointers/handles)
std::string unwrapTypeName(const ast::TypeNode* type);

/// Resolve chained receiver expression (e.g. `this.pos.`, `a.b[0].`, `func().`) before `dotOffset`
/// Returns the resolved StructDecl* if found.
const ast::StructDecl* resolveChainedReceiverStruct(const std::vector<SourceToken>& tokens,
                                                    const std::string& text,
                                                    const AnalysisResult& analysis,
                                                    const ScopeContext& scope,
                                                    size_t dotTokenIdx);

/// Extract the identifier under the cursor at `pos` and compute its token Range
std::string getIdentifierAtPosition(const VfsDocument& doc, const Position& pos, Range* outRange = nullptr);

/// Format an AST TypeNode into a human-readable Tamarin type signature
std::string formatType(const ast::TypeNode* type);

/// Generate hover markdown tooltip for the symbol at `pos`
std::optional<Hover> getHover(const VfsDocument& doc, const AnalysisResult& analysis, const Position& pos);

/// Resolve go-to-definition target location for the symbol at `pos`
std::optional<Location> getDefinition(const VfsDocument& doc, const AnalysisResult& analysis, const Position& pos);

/// Find all references to the symbol at `pos` across the document
std::vector<Location> getReferences(const VfsDocument& doc, const AnalysisResult& analysis, const Position& pos);

/// Generate hierarchical document symbols (outline) for editor breadcrumbs
std::vector<DocumentSymbol> getDocumentSymbols(const VfsDocument& doc, const AnalysisResult& analysis);

} // namespace tamarin::lsp
