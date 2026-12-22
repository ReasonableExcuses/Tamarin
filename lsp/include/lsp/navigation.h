// Hover, go-to-definition, references, and document outline helpers for tamarin-lsp.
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

/// Lightweight token slice indexing byte ranges into the source buffer.
struct SourceToken {
    tamarin::lexer::TokenKind kind = tamarin::lexer::TokenKind::Eof;
    uint32_t offset = 0;
    uint32_t length = 0;
};

/// Returns the source slice referenced by `tok`, clamped to `text.size()`.
inline std::string_view tokenText(const std::string& text, const SourceToken& tok) {
    if (tok.offset >= text.size()) return {};
    size_t len = std::min<size_t>(tok.length, text.size() - tok.offset);
    return std::string_view(text).substr(tok.offset, len);
}

/// Local or parameter binding visible within `[scopeStart, scopeEnd)`.
struct LexicalBinding {
    std::string name;
    const ast::TypeNode* type = nullptr;
    SourceLocation loc;
    bool isConst = false;
    bool isParam = false;
    size_t scopeStart = 0;
    size_t scopeEnd = 0;
};

/// Enclosing declarations and visible lexical bindings resolved at a cursor offset.
struct ScopeContext {
    const ast::FunctionDecl* enclosingFn = nullptr;
    const ast::StructDecl* enclosingStruct = nullptr;
    const ast::MethodDecl* enclosingMethod = nullptr;
    const ast::ImplDecl* enclosingImpl = nullptr;
    size_t fnStart = 0;
    size_t fnEnd = 0;
    std::vector<LexicalBinding> locals;
};

/// Tokenizes `text` with the Tamarin lexer (comments omitted, literals preserved).
std::vector<SourceToken> tokenizeSource(const std::string& text);

/// Finds the identifier byte offset for `name` within a declaration header, skipping type tokens.
size_t findDeclNameOffset(const std::vector<SourceToken>& tokens,
                          const std::string& text,
                          size_t declLocOffset,
                          const std::string& name,
                          bool isCallable);

/// Computes the `[start, end)` byte span of a declaration from its header through its closing brace or `;`.
std::pair<size_t, size_t> findDeclByteSpan(const std::vector<SourceToken>& tokens,
                                           size_t declLocOffset,
                                           size_t bodyLocOffset,
                                           bool hasBody);

/// Resolves the enclosing function/struct/impl and lexical bindings visible at `cursorOffset`.
ScopeContext collectScopeAtOffset(const std::vector<SourceToken>& tokens,
                                  const std::string& text,
                                  const ast::Program& program,
                                  size_t cursorOffset);

/// Strips Sema's mangled `<module>_` prefix from imported AST declaration names.
std::string unmangleModuleSymbolName(const driver::Module& mod, const std::string& name);

/// Resolves a struct declaration (optionally `alias::Type`) across the active file and imports.
const ast::StructDecl* findStructDecl(const AnalysisResult& analysis,
                                      const std::string& name,
                                      std::string* outModuleUri = nullptr);

/// Resolves an enum declaration across the active file and imports.
const ast::EnumDecl* findEnumDecl(const AnalysisResult& analysis,
                                  const std::string& name,
                                  std::string* outModuleUri = nullptr);

/// Returns the base type name after stripping reference and `Handle<...>` wrappers.
std::string unwrapTypeName(const ast::TypeNode* type);

/// Walks a chained receiver expression (e.g. `this.pos.`, `a.b[0].`, `f().`) backward from `dotTokenIdx`
/// and returns its resolved struct declaration, or nullptr if unknown.
const ast::StructDecl* resolveChainedReceiverStruct(const std::vector<SourceToken>& tokens,
                                                    const std::string& text,
                                                    const AnalysisResult& analysis,
                                                    const ScopeContext& scope,
                                                    size_t dotTokenIdx);

/// Extracts the identifier spanning `pos` and optionally writes its UTF-16 `Range` to `outRange`.
std::string getIdentifierAtPosition(const VfsDocument& doc, const Position& pos, Range* outRange = nullptr);

/// Formats an AST `TypeNode` into Tamarin surface syntax.
std::string formatType(const ast::TypeNode* type);

/// Produces markdown hover information for the symbol at `pos`.
std::optional<Hover> getHover(const VfsDocument& doc, const AnalysisResult& analysis, const Position& pos);

/// Resolves the declaration `Location` for the symbol at `pos` across the active file and imports.
std::optional<Location> getDefinition(const VfsDocument& doc, const AnalysisResult& analysis, const Position& pos);

/// Finds scope-aware references to the symbol at `pos` within `doc`, ignoring comments and strings.
std::vector<Location> getReferences(const VfsDocument& doc, const AnalysisResult& analysis, const Position& pos);

/// Builds the hierarchical outline symbol tree for `doc`.
std::vector<DocumentSymbol> getDocumentSymbols(const VfsDocument& doc, const AnalysisResult& analysis);

} // namespace tamarin::lsp
