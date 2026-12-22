// Symbol indexing, hover, go-to-definition, references, and document outline.

#include "lsp/navigation.h"
#include "tamarin/diagnostics/diagnostic_engine.h"
#include "tamarin/lexer/lexer.h"
#include "tamarin/source/source_manager.h"

#include <algorithm>
#include <cctype>
#include <sstream>

namespace tamarin::lsp {

using tamarin::lexer::TokenKind;

static bool isIdentChar(char c) {
    return std::isalnum(static_cast<unsigned char>(c)) || c == '_';
}

// Shared token and scope helpers.

// Lexes source into byte-offset slices (comments skipped, literals preserved).

std::vector<SourceToken> tokenizeSource(const std::string& text) {
    std::vector<SourceToken> result;
    if (text.empty()) return result;

    SourceManager sm;
    auto fid = sm.addSource("<lsp>", text);
    std::ostringstream sink;
    DiagnosticEngine diag(sm, sink);
    tamarin::lexer::Lexer lex(sm, fid, diag);

    while (true) {
        auto tok = lex.nextToken();
        if (tok.kind == TokenKind::Eof) break;
        result.push_back(SourceToken{
            tok.kind,
            tok.location.offset,
            static_cast<uint32_t>(tok.text.size())
        });
    }
    return result;
}

static size_t lowerBoundToken(const std::vector<SourceToken>& tokens, size_t offset) {
    auto it = std::lower_bound(tokens.begin(), tokens.end(), offset,
        [](const SourceToken& t, size_t off) { return t.offset < off; });
    return static_cast<size_t>(std::distance(tokens.begin(), it));
}

static size_t findMatchingBraceClose(const std::vector<SourceToken>& tokens, size_t openBraceIdx) {
    int depth = 0;
    for (size_t i = openBraceIdx; i < tokens.size(); ++i) {
        if (tokens[i].kind == TokenKind::LBrace) depth++;
        else if (tokens[i].kind == TokenKind::RBrace) {
            depth--;
            if (depth == 0) return i;
        }
    }
    return tokens.empty() ? 0 : tokens.size() - 1;
}

std::pair<size_t, size_t> findDeclByteSpan(const std::vector<SourceToken>& tokens,
                                           size_t declLocOffset,
                                           size_t bodyLocOffset,
                                           bool hasBody) {
    if (tokens.empty()) return {declLocOffset, declLocOffset};
    size_t startIdx = lowerBoundToken(tokens, declLocOffset);
    if (startIdx >= tokens.size()) return {declLocOffset, declLocOffset};

    if (hasBody) {
        size_t searchFrom = bodyLocOffset > declLocOffset ? lowerBoundToken(tokens, bodyLocOffset) : startIdx;
        for (size_t i = searchFrom; i < tokens.size(); ++i) {
            if (tokens[i].kind == TokenKind::LBrace) {
                size_t closeIdx = findMatchingBraceClose(tokens, i);
                size_t endOff = tokens[closeIdx].offset + tokens[closeIdx].length;
                if (closeIdx + 1 < tokens.size() && tokens[closeIdx + 1].kind == TokenKind::Semicolon) {
                    endOff = tokens[closeIdx + 1].offset + tokens[closeIdx + 1].length;
                }
                return {declLocOffset, endOff};
            }
            if (tokens[i].kind == TokenKind::Semicolon && bodyLocOffset == 0) {
                return {declLocOffset, tokens[i].offset + tokens[i].length};
            }
        }
    } else {
        int parenDepth = 0;
        for (size_t i = startIdx; i < tokens.size(); ++i) {
            if (tokens[i].kind == TokenKind::LParen) parenDepth++;
            else if (tokens[i].kind == TokenKind::RParen && parenDepth > 0) parenDepth--;
            else if (tokens[i].kind == TokenKind::Semicolon && parenDepth == 0) {
                return {declLocOffset, tokens[i].offset + tokens[i].length};
            }
        }
    }

    const auto& last = tokens.back();
    return {declLocOffset, last.offset + last.length};
}

// For callables, prefer the first match before '(' or '<' to skip return types.
// For non-callables, take the last match before terminators to skip preceding type names.
size_t findDeclNameOffset(const std::vector<SourceToken>& tokens,
                          const std::string& text,
                          size_t declLocOffset,
                          const std::string& name,
                          bool isCallable) {
    if (name.empty() || tokens.empty()) return declLocOffset;
    size_t i = lowerBoundToken(tokens, declLocOffset);

    if (isCallable) {
        size_t candidate = declLocOffset;
        bool found = false;
        for (; i < tokens.size(); ++i) {
            auto k = tokens[i].kind;
            if (k == TokenKind::LBrace || k == TokenKind::Semicolon) break;
            if (k == TokenKind::Identifier && tokenText(text, tokens[i]) == name) {
                candidate = tokens[i].offset;
                found = true;
                if (i + 1 < tokens.size() &&
                    (tokens[i + 1].kind == TokenKind::LParen || tokens[i + 1].kind == TokenKind::Lt)) {
                    return candidate;
                }
            }
        }
        return found ? candidate : declLocOffset;
    }

    size_t candidate = declLocOffset;
    bool found = false;
    for (; i < tokens.size(); ++i) {
        auto k = tokens[i].kind;
        if (k == TokenKind::Semicolon || k == TokenKind::Eq || k == TokenKind::LBrace ||
            k == TokenKind::Comma || k == TokenKind::RParen) {
            break;
        }
        if (k == TokenKind::Identifier && tokenText(text, tokens[i]) == name) {
            candidate = tokens[i].offset;
            found = true;
        }
    }
    return found ? candidate : declLocOffset;
}

static std::pair<size_t, size_t> findStmtSpan(const std::vector<SourceToken>& tokens,
                                              const ast::Stmt* stmt) {
    if (!stmt || !stmt->loc.isValid()) return {0, 0};
    size_t startOff = stmt->loc.offset;
    if (stmt->kind == ast::StmtKind::While) {
        auto* ws = static_cast<const ast::WhileStmt*>(stmt);
        if (ws->body && ws->body->loc.isValid() && ws->body->loc.offset < startOff) {
            // Backtrack do-while start from `while` keyword to the body opening brace.
            startOff = ws->body->loc.offset;
        }
    }
    if (tokens.empty()) return {startOff, startOff};

    size_t idx = lowerBoundToken(tokens, startOff);
    if (idx >= tokens.size()) return {startOff, startOff};

    if (stmt->kind == ast::StmtKind::Block) {
        if (tokens[idx].kind == TokenKind::LBrace) {
            size_t closeIdx = findMatchingBraceClose(tokens, idx);
            return {startOff, tokens[closeIdx].offset + tokens[closeIdx].length};
        }
    }

    // Track parens then braces/semicolon
    int parenDepth = 0;
    for (size_t i = idx; i < tokens.size(); ++i) {
        auto k = tokens[i].kind;
        if (k == TokenKind::LParen) parenDepth++;
        else if (k == TokenKind::RParen && parenDepth > 0) parenDepth--;
        else if (k == TokenKind::LBrace && parenDepth == 0) {
            size_t closeIdx = findMatchingBraceClose(tokens, i);
            size_t endOff = tokens[closeIdx].offset + tokens[closeIdx].length;
            // Extend do-while span past closing '}' through trailing `while (...);`.
            if (stmt->kind == ast::StmtKind::While &&
                closeIdx + 1 < tokens.size() && tokens[closeIdx + 1].kind == TokenKind::While) {
                for (size_t j = closeIdx + 1; j < tokens.size(); ++j) {
                    if (tokens[j].kind == TokenKind::Semicolon) {
                        endOff = tokens[j].offset + tokens[j].length;
                        break;
                    }
                }
            }
            return {startOff, endOff};
        } else if (k == TokenKind::Semicolon && parenDepth == 0) {
            return {startOff, tokens[i].offset + tokens[i].length};
        }
    }
    const auto& last = tokens.back();
    return {startOff, last.offset + last.length};
}

static void collectStmtLocals(const std::vector<SourceToken>& tokens,
                              const ast::Stmt* stmt,
                              size_t cursorOffset,
                              size_t enclosingEnd,
                              std::vector<LexicalBinding>& outLocals) {
    if (!stmt) return;

    switch (stmt->kind) {
        case ast::StmtKind::VarDecl: {
            auto* v = static_cast<const ast::VarDeclStmt*>(stmt);
            if (!v->loc.isValid() || v->loc.offset <= cursorOffset) {
                outLocals.push_back(LexicalBinding{
                    v->name, v->type.get(), v->loc, v->isConst, false,
                    v->loc.isValid() ? v->loc.offset : 0, enclosingEnd
                });
            }
            break;
        }
        case ast::StmtKind::DestructureVarDecl: {
            auto* dv = static_cast<const ast::DestructureVarDeclStmt*>(stmt);
            if (!dv->loc.isValid() || dv->loc.offset <= cursorOffset) {
                for (size_t i = 0; i < dv->names.size(); ++i) {
                    const ast::TypeNode* ty = (i < dv->types.size()) ? dv->types[i].get() : nullptr;
                    outLocals.push_back(LexicalBinding{
                        dv->names[i], ty, dv->loc, dv->isConst, false,
                        dv->loc.isValid() ? dv->loc.offset : 0, enclosingEnd
                    });
                }
            }
            break;
        }
        case ast::StmtKind::Block: {
            auto* b = static_cast<const ast::BlockStmt*>(stmt);
            auto [bStart, bEnd] = findStmtSpan(tokens, b);
            size_t effEnd = (bEnd > bStart) ? bEnd : enclosingEnd;
            if (b->loc.isValid() && bEnd > bStart && (cursorOffset < bStart || cursorOffset > bEnd)) {
                return;
            }
            for (const auto& s : b->stmts) {
                if (!s) continue;
                if (s->kind == ast::StmtKind::VarDecl || s->kind == ast::StmtKind::DestructureVarDecl) {
                    collectStmtLocals(tokens, s.get(), cursorOffset, effEnd, outLocals);
                } else {
                    auto [sStart, sEnd] = findStmtSpan(tokens, s.get());
                    if (sEnd > sStart && cursorOffset >= sStart && cursorOffset <= sEnd) {
                        collectStmtLocals(tokens, s.get(), cursorOffset, sEnd, outLocals);
                    }
                }
            }
            break;
        }
        case ast::StmtKind::If: {
            auto* ifs = static_cast<const ast::IfStmt*>(stmt);
            if (ifs->thenBlock) {
                auto [tStart, tEnd] = findStmtSpan(tokens, ifs->thenBlock.get());
                if (tEnd == tStart || (cursorOffset >= tStart && cursorOffset <= tEnd)) {
                    collectStmtLocals(tokens, ifs->thenBlock.get(), cursorOffset, tEnd > tStart ? tEnd : enclosingEnd, outLocals);
                }
            }
            if (ifs->elseBlock) {
                auto [eStart, eEnd] = findStmtSpan(tokens, ifs->elseBlock.get());
                if (eEnd == eStart || (cursorOffset >= eStart && cursorOffset <= eEnd)) {
                    collectStmtLocals(tokens, ifs->elseBlock.get(), cursorOffset, eEnd > eStart ? eEnd : enclosingEnd, outLocals);
                }
            }
            break;
        }
        case ast::StmtKind::While: {
            auto* ws = static_cast<const ast::WhileStmt*>(stmt);
            if (ws->body) {
                collectStmtLocals(tokens, ws->body.get(), cursorOffset, enclosingEnd, outLocals);
            }
            break;
        }
        case ast::StmtKind::For: {
            auto* fs = static_cast<const ast::ForStmt*>(stmt);
            auto [fStart, fEnd] = findStmtSpan(tokens, fs);
            size_t effEnd = fEnd > fStart ? fEnd : enclosingEnd;
            if (fs->init) {
                collectStmtLocals(tokens, fs->init.get(), cursorOffset, effEnd, outLocals);
            }
            if (fs->body) {
                collectStmtLocals(tokens, fs->body.get(), cursorOffset, effEnd, outLocals);
            }
            break;
        }
        case ast::StmtKind::ParallelFor: {
            auto* pfs = static_cast<const ast::ParallelForStmt*>(stmt);
            auto [fStart, fEnd] = findStmtSpan(tokens, pfs);
            size_t effEnd = fEnd > fStart ? fEnd : enclosingEnd;
            if (pfs->init) {
                collectStmtLocals(tokens, pfs->init.get(), cursorOffset, effEnd, outLocals);
            }
            if (pfs->body) {
                collectStmtLocals(tokens, pfs->body.get(), cursorOffset, effEnd, outLocals);
            }
            break;
        }
        case ast::StmtKind::Region: {
            auto* reg = static_cast<const ast::RegionStmt*>(stmt);
            if (reg->body) {
                collectStmtLocals(tokens, reg->body.get(), cursorOffset, enclosingEnd, outLocals);
            }
            break;
        }
        case ast::StmtKind::TaskScope: {
            auto* ts = static_cast<const ast::TaskScopeStmt*>(stmt);
            if (ts->body) {
                collectStmtLocals(tokens, ts->body.get(), cursorOffset, enclosingEnd, outLocals);
            }
            break;
        }
        case ast::StmtKind::Spawn: {
            auto* sp = static_cast<const ast::SpawnStmt*>(stmt);
            if (sp->body) {
                collectStmtLocals(tokens, sp->body.get(), cursorOffset, enclosingEnd, outLocals);
            }
            break;
        }
        case ast::StmtKind::Switch: {
            auto* sw = static_cast<const ast::SwitchStmt*>(stmt);
            for (const auto& c : sw->cases) {
                if (c.body.empty()) continue;
                size_t cStart = c.body.front()->loc.isValid() ? c.body.front()->loc.offset : 0;
                auto lastSpan = findStmtSpan(tokens, c.body.back().get());
                size_t cEnd = lastSpan.second > cStart ? lastSpan.second : enclosingEnd;
                if (cursorOffset >= cStart && cursorOffset <= cEnd) {
                    for (const auto& s : c.body) {
                        if (!s) continue;
                        if (s->kind == ast::StmtKind::VarDecl || s->kind == ast::StmtKind::DestructureVarDecl) {
                            collectStmtLocals(tokens, s.get(), cursorOffset, cEnd, outLocals);
                        } else {
                            auto [sStart, sEnd] = findStmtSpan(tokens, s.get());
                            if (sEnd > sStart && cursorOffset >= sStart && cursorOffset <= sEnd) {
                                collectStmtLocals(tokens, s.get(), cursorOffset, sEnd, outLocals);
                            }
                        }
                    }
                }
            }
            break;
        }
        case ast::StmtKind::Match: {
            auto* ms = static_cast<const ast::MatchStmt*>(stmt);
            for (const auto& c : ms->cases) {
                if (!c.body) continue;
                size_t cStart = c.loc.isValid() ? c.loc.offset : 0;
                auto [bStart, bEnd] = findStmtSpan(tokens, c.body.get());
                size_t cEnd = bEnd > cStart ? bEnd : enclosingEnd;
                if (cursorOffset >= cStart && cursorOffset <= cEnd) {
                    for (const auto& bName : c.pattern.bindings) {
                        outLocals.push_back(LexicalBinding{
                            bName, nullptr, c.pattern.loc, false, false, cStart, cEnd
                        });
                    }
                    collectStmtLocals(tokens, c.body.get(), cursorOffset, cEnd, outLocals);
                }
            }
            break;
        }
        case ast::StmtKind::Select: {
            auto* sel = static_cast<const ast::SelectStmt*>(stmt);
            for (const auto& c : sel->cases) {
                if (c.body.empty()) continue;
                size_t cStart = c.loc.isValid() ? c.loc.offset : c.body.front()->loc.offset;
                auto lastSpan = findStmtSpan(tokens, c.body.back().get());
                size_t cEnd = lastSpan.second > cStart ? lastSpan.second : enclosingEnd;
                if (cursorOffset >= cStart && cursorOffset <= cEnd) {
                    for (const auto& s : c.body) {
                        if (!s) continue;
                        if (s->kind == ast::StmtKind::VarDecl || s->kind == ast::StmtKind::DestructureVarDecl) {
                            collectStmtLocals(tokens, s.get(), cursorOffset, cEnd, outLocals);
                        } else {
                            auto [sStart, sEnd] = findStmtSpan(tokens, s.get());
                            if (sEnd > sStart && cursorOffset >= sStart && cursorOffset <= sEnd) {
                                collectStmtLocals(tokens, s.get(), cursorOffset, sEnd, outLocals);
                            }
                        }
                    }
                }
            }
            if (!sel->defaultBody.empty()) {
                size_t dStart = sel->defaultBody.front()->loc.offset;
                auto lastSpan = findStmtSpan(tokens, sel->defaultBody.back().get());
                size_t dEnd = lastSpan.second > dStart ? lastSpan.second : enclosingEnd;
                if (cursorOffset >= dStart && cursorOffset <= dEnd) {
                    for (const auto& s : sel->defaultBody) {
                        if (!s) continue;
                        if (s->kind == ast::StmtKind::VarDecl || s->kind == ast::StmtKind::DestructureVarDecl) {
                            collectStmtLocals(tokens, s.get(), cursorOffset, dEnd, outLocals);
                        } else {
                            auto [sStart, sEnd] = findStmtSpan(tokens, s.get());
                            if (sEnd > sStart && cursorOffset >= sStart && cursorOffset <= sEnd) {
                                collectStmtLocals(tokens, s.get(), cursorOffset, sEnd, outLocals);
                            }
                        }
                    }
                }
            }
            break;
        }
        default:
            break;
    }
}

ScopeContext collectScopeAtOffset(const std::vector<SourceToken>& tokens,
                                  const std::string& /*text*/,
                                  const ast::Program& program,
                                  size_t cursorOffset) {
    ScopeContext ctx;

    for (const auto& decl : program.decls) {
        if (!decl || !decl->loc.isValid()) continue;

        if (decl->kind == ast::DeclKind::Function) {
            const auto& fn = static_cast<const ast::FunctionDecl&>(*decl);
            auto [fnStart, fnEnd] = findDeclByteSpan(tokens, fn.loc.offset,
                                                     fn.body ? fn.body->loc.offset : 0,
                                                     fn.body != nullptr);
            if (cursorOffset >= fnStart && cursorOffset <= fnEnd) {
                ctx.enclosingFn = &fn;
                ctx.fnStart = fnStart;
                ctx.fnEnd = fnEnd;
                if (fn.body) {
                    collectStmtLocals(tokens, fn.body.get(), cursorOffset, fnEnd, ctx.locals);
                }
                return ctx;
            }
        } else if (decl->kind == ast::DeclKind::Struct) {
            const auto& st = static_cast<const ast::StructDecl&>(*decl);
            auto [stStart, stEnd] = findDeclByteSpan(tokens, st.loc.offset, st.loc.offset, true);
            if (cursorOffset >= stStart && cursorOffset <= stEnd) {
                ctx.enclosingStruct = &st;
                for (const auto& m : st.methods) {
                    if (!m.loc.isValid()) continue;
                    auto [mStart, mEnd] = findDeclByteSpan(tokens, m.loc.offset,
                                                           m.body ? m.body->loc.offset : 0,
                                                           m.body != nullptr);
                    if (cursorOffset >= mStart && cursorOffset <= mEnd) {
                        ctx.enclosingMethod = &m;
                        ctx.fnStart = mStart;
                        ctx.fnEnd = mEnd;
                        if (m.body) {
                            collectStmtLocals(tokens, m.body.get(), cursorOffset, mEnd, ctx.locals);
                        }
                        return ctx;
                    }
                }
                for (const auto& c : st.constructors) {
                    if (!c.loc.isValid()) continue;
                    auto [cStart, cEnd] = findDeclByteSpan(tokens, c.loc.offset,
                                                           c.body ? c.body->loc.offset : 0,
                                                           c.body != nullptr);
                    if (cursorOffset >= cStart && cursorOffset <= cEnd) {
                        ctx.fnStart = cStart;
                        ctx.fnEnd = cEnd;
                        if (c.body) {
                            collectStmtLocals(tokens, c.body.get(), cursorOffset, cEnd, ctx.locals);
                        }
                        return ctx;
                    }
                }
                if (st.destructor && st.destructor->loc.isValid()) {
                    auto [dStart, dEnd] = findDeclByteSpan(tokens, st.destructor->loc.offset,
                                                           st.destructor->body ? st.destructor->body->loc.offset : 0,
                                                           st.destructor->body != nullptr);
                    if (cursorOffset >= dStart && cursorOffset <= dEnd) {
                        ctx.fnStart = dStart;
                        ctx.fnEnd = dEnd;
                        if (st.destructor->body) {
                            collectStmtLocals(tokens, st.destructor->body.get(), cursorOffset, dEnd, ctx.locals);
                        }
                        return ctx;
                    }
                }
                return ctx;
            }
        } else if (decl->kind == ast::DeclKind::Impl) {
            const auto& imp = static_cast<const ast::ImplDecl&>(*decl);
            auto [iStart, iEnd] = findDeclByteSpan(tokens, imp.loc.offset, imp.loc.offset, true);
            if (cursorOffset >= iStart && cursorOffset <= iEnd) {
                ctx.enclosingImpl = &imp;
                for (const auto& m : imp.methods) {
                    if (!m.loc.isValid()) continue;
                    auto [mStart, mEnd] = findDeclByteSpan(tokens, m.loc.offset,
                                                           m.body ? m.body->loc.offset : 0,
                                                           m.body != nullptr);
                    if (cursorOffset >= mStart && cursorOffset <= mEnd) {
                        ctx.enclosingMethod = &m;
                        ctx.fnStart = mStart;
                        ctx.fnEnd = mEnd;
                        if (m.body) {
                            collectStmtLocals(tokens, m.body.get(), cursorOffset, mEnd, ctx.locals);
                        }
                        return ctx;
                    }
                }
                return ctx;
            }
        }
    }

    return ctx;
}

// Sema prefixes imported AST decl names with `<logical_name>_` (`.` mapped to `_`).
std::string unmangleModuleSymbolName(const driver::Module& mod, const std::string& name) {
    if (mod.id.logicalName == "main" || mod.id.logicalName.empty()) return name;
    std::string prefix = mod.id.logicalName;
    std::replace(prefix.begin(), prefix.end(), '.', '_');
    prefix.push_back('_');
    if (name.size() > prefix.size() && name.compare(0, prefix.size(), prefix) == 0) {
        return name.substr(prefix.size());
    }
    return name;
}

std::string unwrapTypeName(const ast::TypeNode* type) {
    if (!type) return "";
    if (type->kind == ast::TypeNodeKind::Named) {
        return static_cast<const ast::NamedTypeNode*>(type)->name;
    }
    if (type->kind == ast::TypeNodeKind::Reference) {
        return unwrapTypeName(static_cast<const ast::ReferenceTypeNode*>(type)->referentType.get());
    }
    if (type->kind == ast::TypeNodeKind::Handle) {
        return unwrapTypeName(static_cast<const ast::HandleTypeNode*>(type)->innerType.get());
    }
    return "";
}

const ast::StructDecl* findStructDecl(const AnalysisResult& analysis,
                                      const std::string& name,
                                      std::string* outModuleUri) {
    if (name.empty()) return nullptr;
    // Strip optional module prefix `alias::Type`
    auto cc = name.find("::");
    if (cc != std::string::npos) {
        std::string alias = name.substr(0, cc);
        std::string subName = name.substr(cc + 2);
        auto it = analysis.aliasToModule.find(alias);
        if (it != analysis.aliasToModule.end() && it->second && it->second->ast) {
            for (const auto& d : it->second->ast->decls) {
                if (d && d->kind == ast::DeclKind::Struct) {
                    const auto* st = static_cast<const ast::StructDecl*>(d.get());
                    if (unmangleModuleSymbolName(*it->second, st->name) == subName) {
                        if (outModuleUri) *outModuleUri = pathToUri(it->second->id.canonicalPath);
                        return st;
                    }
                }
            }
        }
    }

    for (const auto& d : analysis.program.decls) {
        if (d && d->kind == ast::DeclKind::Struct) {
            const auto* st = static_cast<const ast::StructDecl*>(d.get());
            if (st->name == name) return st;
        }
    }
    for (const auto& mod : analysis.importedModules) {
        if (!mod || !mod->ast) continue;
        for (const auto& d : mod->ast->decls) {
            if (d && d->kind == ast::DeclKind::Struct) {
                const auto* st = static_cast<const ast::StructDecl*>(d.get());
                if (unmangleModuleSymbolName(*mod, st->name) == name) {
                    if (outModuleUri) *outModuleUri = pathToUri(mod->id.canonicalPath);
                    return st;
                }
            }
        }
    }
    return nullptr;
}

const ast::EnumDecl* findEnumDecl(const AnalysisResult& analysis,
                                  const std::string& name,
                                  std::string* outModuleUri) {
    if (name.empty()) return nullptr;
    for (const auto& d : analysis.program.decls) {
        if (d && d->kind == ast::DeclKind::Enum) {
            const auto* en = static_cast<const ast::EnumDecl*>(d.get());
            if (en->name == name) return en;
        }
    }
    for (const auto& mod : analysis.importedModules) {
        if (!mod || !mod->ast) continue;
        for (const auto& d : mod->ast->decls) {
            if (d && d->kind == ast::DeclKind::Enum) {
                const auto* en = static_cast<const ast::EnumDecl*>(d.get());
                if (unmangleModuleSymbolName(*mod, en->name) == name) {
                    if (outModuleUri) *outModuleUri = pathToUri(mod->id.canonicalPath);
                    return en;
                }
            }
        }
    }
    return nullptr;
}

static const ast::TypeNode* resolveBaseExprType(const std::string& baseIdent,
                                                bool isThis,
                                                bool isCall,
                                                const std::string& modAlias,
                                                const AnalysisResult& analysis,
                                                const ScopeContext& scope) {
    if (isThis) {
        if (scope.enclosingImpl && scope.enclosingImpl->targetType) {
            return scope.enclosingImpl->targetType.get();
        }
        return nullptr; // handled via enclosingStruct directly
    }

    if (!modAlias.empty()) {
        auto it = analysis.aliasToModule.find(modAlias);
        if (it != analysis.aliasToModule.end() && it->second && it->second->ast) {
            for (const auto& d : it->second->ast->decls) {
                if (!d) continue;
                if (isCall && d->kind == ast::DeclKind::Function) {
                    const auto& fn = static_cast<const ast::FunctionDecl&>(*d);
                    if (fn.name == baseIdent) return fn.returnType.get();
                } else if (!isCall && d->kind == ast::DeclKind::Var) {
                    const auto& gv = static_cast<const ast::GlobalVarDecl&>(*d);
                    if (gv.name == baseIdent) return gv.type.get();
                } else if (!isCall && d->kind == ast::DeclKind::Const) {
                    const auto& cn = static_cast<const ast::ConstDecl&>(*d);
                    if (cn.name == baseIdent) return cn.type.get();
                }
            }
        }
        return nullptr;
    }

    if (!isCall) {
        // Locals (innermost first).
        for (auto it = scope.locals.rbegin(); it != scope.locals.rend(); ++it) {
            if (it->name == baseIdent) return it->type;
        }
        // Enclosing callable parameters.
        const std::vector<ast::ParamDecl>* params = nullptr;
        if (scope.enclosingMethod) params = &scope.enclosingMethod->params;
        else if (scope.enclosingFn) params = &scope.enclosingFn->params;
        if (params) {
            for (const auto& p : *params) {
                if (p.name == baseIdent) return p.type.get();
            }
        }
        // Enclosing struct fields.
        if (scope.enclosingStruct) {
            for (const auto& f : scope.enclosingStruct->fields) {
                if (f.name == baseIdent) return f.type.get();
            }
        }
        // Globals and constants.
        for (const auto& d : analysis.program.decls) {
            if (!d) continue;
            if (d->kind == ast::DeclKind::Var) {
                const auto& gv = static_cast<const ast::GlobalVarDecl&>(*d);
                if (gv.name == baseIdent) return gv.type.get();
            } else if (d->kind == ast::DeclKind::Const) {
                const auto& cn = static_cast<const ast::ConstDecl&>(*d);
                if (cn.name == baseIdent) return cn.type.get();
            }
        }
    } else {
        // Function or method call
        if (scope.enclosingStruct) {
            for (const auto& m : scope.enclosingStruct->methods) {
                if (m.name == baseIdent) return m.returnType.get();
            }
        }
        for (const auto& d : analysis.program.decls) {
            if (d && d->kind == ast::DeclKind::Function) {
                const auto& fn = static_cast<const ast::FunctionDecl&>(*d);
                if (fn.name == baseIdent) return fn.returnType.get();
            }
        }
    }
    return nullptr;
}

const ast::StructDecl* resolveChainedReceiverStruct(const std::vector<SourceToken>& tokens,
                                                    const std::string& text,
                                                    const AnalysisResult& analysis,
                                                    const ScopeContext& scope,
                                                    size_t dotTokenIdx) {
    if (dotTokenIdx == 0 || dotTokenIdx >= tokens.size()) return nullptr;

    struct ChainSegment {
        std::string name;
        std::string modAlias;
        bool isThis = false;
        bool isCall = false;
        int indexCount = 0;
    };

    // Walk backward across `[]`, `()`, `::`, `.`, and `->`, then resolve segments left to right.
    std::vector<ChainSegment> chain;
    size_t idx = dotTokenIdx;

    while (idx > 0) {
        size_t cur = idx - 1;
        ChainSegment seg;

        // Skip trailing `[...]` index operations
        while (tokens[cur].kind == TokenKind::RBracket) {
            int depth = 1;
            if (cur == 0) return nullptr;
            cur--;
            while (cur > 0 && depth > 0) {
                if (tokens[cur].kind == TokenKind::RBracket) depth++;
                else if (tokens[cur].kind == TokenKind::LBracket) depth--;
                if (depth > 0) cur--;
            }
            if (depth != 0) return nullptr;
            seg.indexCount++;
            if (cur == 0) return nullptr;
            cur--;
        }

        // Skip trailing `(...)` call arguments
        if (tokens[cur].kind == TokenKind::RParen) {
            int depth = 1;
            if (cur == 0) return nullptr;
            cur--;
            while (cur > 0 && depth > 0) {
                if (tokens[cur].kind == TokenKind::RParen) depth++;
                else if (tokens[cur].kind == TokenKind::LParen) depth--;
                if (depth > 0) cur--;
            }
            if (depth != 0) return nullptr;
            seg.isCall = true;
            if (cur == 0) return nullptr;
            cur--;
        }

        if (tokens[cur].kind == TokenKind::This) {
            seg.isThis = true;
            seg.name = "this";
        } else if (tokens[cur].kind == TokenKind::Identifier) {
            seg.name = std::string(tokenText(text, tokens[cur]));
            if (cur >= 2 && tokens[cur - 1].kind == TokenKind::ColonColon &&
                tokens[cur - 2].kind == TokenKind::Identifier) {
                seg.modAlias = std::string(tokenText(text, tokens[cur - 2]));
                cur -= 2;
            }
        } else {
            return nullptr;
        }

        chain.push_back(std::move(seg));

        if (cur > 0 && (tokens[cur - 1].kind == TokenKind::Dot || tokens[cur - 1].kind == TokenKind::Arrow)) {
            idx = cur - 1;
        } else {
            break;
        }
    }

    if (chain.empty()) return nullptr;
    std::reverse(chain.begin(), chain.end());

    // Resolve chain[0]
    const ast::StructDecl* currentStruct = nullptr;
    const ast::TypeNode* currentType = nullptr;

    if (chain[0].isThis) {
        if (scope.enclosingStruct) {
            currentStruct = scope.enclosingStruct;
        } else {
            currentType = resolveBaseExprType("", true, false, "", analysis, scope);
        }
    } else if (!chain[0].isCall && chain[0].indexCount == 0 && chain[0].modAlias.empty()) {
        // Could be static StructName.method or variable
        currentType = resolveBaseExprType(chain[0].name, false, false, "", analysis, scope);
        if (!currentType) {
            currentStruct = findStructDecl(analysis, chain[0].name);
        }
    } else {
        currentType = resolveBaseExprType(chain[0].name, false, chain[0].isCall, chain[0].modAlias, analysis, scope);
    }

    auto applyIndicesAndResolve = [&](const ast::TypeNode* ty, int indexCount) -> const ast::StructDecl* {
        for (int k = 0; k < indexCount && ty; ++k) {
            while (ty && ty->kind == ast::TypeNodeKind::Reference) {
                ty = static_cast<const ast::ReferenceTypeNode*>(ty)->referentType.get();
            }
            if (ty && ty->kind == ast::TypeNodeKind::Array) {
                ty = static_cast<const ast::ArrayTypeNode*>(ty)->elementType.get();
            } else {
                ty = nullptr;
            }
        }
        return findStructDecl(analysis, unwrapTypeName(ty));
    };

    if (!currentStruct && currentType) {
        currentStruct = applyIndicesAndResolve(currentType, chain[0].indexCount);
    }

    for (size_t i = 1; i < chain.size() && currentStruct; ++i) {
        const auto& seg = chain[i];
        const ast::TypeNode* memberTy = nullptr;
        if (seg.isCall) {
            for (const auto& m : currentStruct->methods) {
                if (m.name == seg.name) {
                    memberTy = m.returnType.get();
                    break;
                }
            }
        } else {
            for (const auto& f : currentStruct->fields) {
                if (f.name == seg.name) {
                    memberTy = f.type.get();
                    break;
                }
            }
        }
        currentStruct = applyIndicesAndResolve(memberTy, seg.indexCount);
    }

    return currentStruct;
}

// Identifier extraction and type formatting.

std::string getIdentifierAtPosition(const VfsDocument& doc, const Position& pos, Range* outRange) {
    const auto& text = doc.text();
    if (text.empty()) return "";

    size_t offset = doc.positionToOffset(pos);
    if (offset >= text.size() && offset > 0) {
        offset = text.size() - 1;
    }

    if (!isIdentChar(text[offset]) && offset > 0 && isIdentChar(text[offset - 1])) {
        offset--;
    }

    if (!isIdentChar(text[offset])) {
        return "";
    }

    size_t start = offset;
    while (start > 0 && isIdentChar(text[start - 1])) {
        start--;
    }

    size_t end = offset;
    while (end < text.size() && isIdentChar(text[end])) {
        end++;
    }

    if (outRange) {
        *outRange = Range{doc.offsetToPosition(start), doc.offsetToPosition(end)};
    }

    return text.substr(start, end - start);
}

std::string formatType(const ast::TypeNode* type) {
    if (!type) return "void";

    switch (type->kind) {
        case ast::TypeNodeKind::Primitive: {
            auto* p = static_cast<const ast::PrimitiveTypeNode*>(type);
            switch (p->primKind) {
                case ast::PrimitiveKind::Void:         return "void";
                case ast::PrimitiveKind::Bool:         return "bool";
                case ast::PrimitiveKind::Char:         return "char";
                case ast::PrimitiveKind::Byte:         return "byte";
                case ast::PrimitiveKind::Short:        return "short";
                case ast::PrimitiveKind::Int:          return "int";
                case ast::PrimitiveKind::Long:         return "long";
                case ast::PrimitiveKind::UnsignedChar: return "unsigned char";
                case ast::PrimitiveKind::UnsignedShort:return "unsigned short";
                case ast::PrimitiveKind::UnsignedInt:  return "unsigned int";
                case ast::PrimitiveKind::UnsignedLong: return "unsigned long";
                case ast::PrimitiveKind::Float:        return "float";
                case ast::PrimitiveKind::Double:       return "double";
                case ast::PrimitiveKind::SizeT:        return "size_t";
                case ast::PrimitiveKind::PtrdiffT:     return "ptrdiff_t";
                case ast::PrimitiveKind::U8:           return "u8";
                case ast::PrimitiveKind::U16:          return "u16";
                case ast::PrimitiveKind::U32:          return "u32";
                case ast::PrimitiveKind::U64:          return "u64";
                case ast::PrimitiveKind::U128:         return "u128";
                case ast::PrimitiveKind::Usize:        return "usize";
                case ast::PrimitiveKind::I8:           return "i8";
                case ast::PrimitiveKind::I16:          return "i16";
                case ast::PrimitiveKind::I32:          return "i32";
                case ast::PrimitiveKind::I64:          return "i64";
                case ast::PrimitiveKind::I128:         return "i128";
                case ast::PrimitiveKind::Isize:        return "isize";
                case ast::PrimitiveKind::Float4:       return "float4";
                case ast::PrimitiveKind::Float8:       return "float8";
                case ast::PrimitiveKind::Int4:         return "int4";
                case ast::PrimitiveKind::Int8:         return "int8";
                case ast::PrimitiveKind::Int16:        return "int16";
            }
            return "unknown";
        }
        case ast::TypeNodeKind::Named: {
            auto* n = static_cast<const ast::NamedTypeNode*>(type);
            std::string s = n->name;
            if (!n->typeArgs.empty()) {
                s += "<";
                for (size_t i = 0; i < n->typeArgs.size(); ++i) {
                    if (i > 0) s += ", ";
                    s += formatType(n->typeArgs[i].get());
                }
                s += ">";
            }
            return s;
        }
        case ast::TypeNodeKind::Reference: {
            auto* r = static_cast<const ast::ReferenceTypeNode*>(type);
            std::string s;
            if (r->isPointer) s += "*";
            else s += "&";
            if (r->isConst) s += "const ";
            s += formatType(r->referentType.get());
            return s;
        }
        case ast::TypeNodeKind::Array: {
            auto* a = static_cast<const ast::ArrayTypeNode*>(type);
            return formatType(a->elementType.get()) + "[]";
        }
        case ast::TypeNodeKind::Handle: {
            auto* h = static_cast<const ast::HandleTypeNode*>(type);
            return "Handle<" + formatType(h->innerType.get()) + ">";
        }
        case ast::TypeNodeKind::Task: {
            auto* t = static_cast<const ast::TaskTypeNode*>(type);
            return "Task<" + formatType(t->elementType.get()) + ">";
        }
        case ast::TypeNodeKind::Slab: {
            auto* s = static_cast<const ast::SlabTypeNode*>(type);
            return "Slab<" + formatType(s->elementType.get()) + ">";
        }
        case ast::TypeNodeKind::Auto: {
            auto* a = static_cast<const ast::AutoTypeNode*>(type);
            return a->isConst ? "const auto" : "auto";
        }
        case ast::TypeNodeKind::Tuple: {
            auto* tup = static_cast<const ast::TupleTypeNode*>(type);
            std::string s = "(";
            for (size_t i = 0; i < tup->elements.size(); ++i) {
                if (i > 0) s += ", ";
                s += formatType(tup->elements[i].get());
            }
            s += ")";
            return s;
        }
        case ast::TypeNodeKind::Function: {
            auto* fn = static_cast<const ast::FunctionTypeNode*>(type);
            std::string s = "fn(";
            for (size_t i = 0; i < fn->paramTypes.size(); ++i) {
                if (i > 0) s += ", ";
                s += formatType(fn->paramTypes[i].get());
            }
            s += ") -> " + formatType(fn->returnType.get());
            return s;
        }
    }
    return "unknown";
}

// Hover markdown formatting.

static std::string formatFunctionHover(const ast::FunctionDecl& fn) {
    std::string md = "```tamarin\n";
    if (fn.isAsync) md += "async ";
    md += formatType(fn.returnType.get()) + " " + fn.name + "(";
    for (size_t i = 0; i < fn.params.size(); ++i) {
        if (i > 0) md += ", ";
        md += formatType(fn.params[i].type.get()) + " " + fn.params[i].name;
    }
    md += ")\n```";
    return md;
}

static std::string formatMethodHover(const std::string& structName, const ast::MethodDecl& m) {
    std::string md = "```tamarin\n(method) ";
    if (m.isVirtual) md += "virtual ";
    md += formatType(m.returnType.get()) + " " + structName + "::" + m.name + "(";
    for (size_t i = 0; i < m.params.size(); ++i) {
        if (i > 0) md += ", ";
        md += formatType(m.params[i].type.get()) + " " + m.params[i].name;
    }
    md += ")\n```";
    return md;
}

static std::string formatStructHover(const ast::StructDecl& st) {
    std::string md = "```tamarin\n";
    if (st.layout == ast::LayoutDirective::CLayout) md += "@c_layout ";
    else if (st.layout == ast::LayoutDirective::Scan) md += "@layout(scan) ";
    md += (st.isClass ? "class " : "struct ") + st.name + " {\n";
    for (const auto& f : st.fields) {
        md += "    " + formatType(f.type.get()) + " " + f.name + ";\n";
    }
    for (const auto& m : st.methods) {
        md += "    " + formatType(m.returnType.get()) + " " + m.name + "(...);\n";
    }
    md += "}\n```";
    return md;
}

// Find token index covering byte offset
static std::optional<size_t> findTokenAtOffset(const std::vector<SourceToken>& tokens, size_t offset) {
    for (size_t i = 0; i < tokens.size(); ++i) {
        if (offset >= tokens[i].offset && offset < tokens[i].offset + tokens[i].length) {
            return i;
        }
    }
    if (offset > 0) {
        for (size_t i = 0; i < tokens.size(); ++i) {
            if (offset == tokens[i].offset + tokens[i].length) {
                return i;
            }
        }
    }
    return std::nullopt;
}

// Hover.

std::optional<Hover> getHover(const VfsDocument& doc, const AnalysisResult& analysis, const Position& pos) {
    Range wordRange;
    std::string ident = getIdentifierAtPosition(doc, pos, &wordRange);
    if (ident.empty()) return std::nullopt;

    const auto& text = doc.text();
    auto tokens = tokenizeSource(text);
    size_t identStartOffset = doc.positionToOffset(wordRange.start);
    auto tokIdxOpt = findTokenAtOffset(tokens, identStartOffset);

    ScopeContext scope = collectScopeAtOffset(tokens, text, analysis.program, identStartOffset);

    // Qualified access (`qualifier::ident`).
    if (tokIdxOpt && *tokIdxOpt >= 2 &&
        tokens[*tokIdxOpt - 1].kind == TokenKind::ColonColon &&
        tokens[*tokIdxOpt - 2].kind == TokenKind::Identifier) {
        std::string qualifier(tokenText(text, tokens[*tokIdxOpt - 2]));

        // Check enum variant
        if (const auto* en = findEnumDecl(analysis, qualifier)) {
            for (const auto& v : en->variants) {
                if (v.name == ident) {
                    return Hover{"```tamarin\nenum " + en->name + "::" + v.name + "\n```", wordRange};
                }
            }
        }
        // Check struct method/field
        if (const auto* st = findStructDecl(analysis, qualifier)) {
            for (const auto& m : st->methods) {
                if (m.name == ident) return Hover{formatMethodHover(st->name, m), wordRange};
            }
            for (const auto& f : st->fields) {
                if (f.name == ident) {
                    return Hover{"```tamarin\n(field) " + formatType(f.type.get()) + " " + st->name + "::" + f.name + "\n```", wordRange};
                }
            }
        }
        // Check imported module alias
        auto modIt = analysis.aliasToModule.find(qualifier);
        if (modIt != analysis.aliasToModule.end() && modIt->second && modIt->second->ast) {
            for (const auto& d : modIt->second->ast->decls) {
                if (!d) continue;
                if (d->kind == ast::DeclKind::Function) {
                    const auto& fn = static_cast<const ast::FunctionDecl&>(*d);
                    if (unmangleModuleSymbolName(*modIt->second, fn.name) == ident) return Hover{formatFunctionHover(fn), wordRange};
                } else if (d->kind == ast::DeclKind::Struct) {
                    const auto& st = static_cast<const ast::StructDecl&>(*d);
                    if (unmangleModuleSymbolName(*modIt->second, st.name) == ident) return Hover{formatStructHover(st), wordRange};
                } else if (d->kind == ast::DeclKind::Enum) {
                    const auto& en = static_cast<const ast::EnumDecl&>(*d);
                    if (unmangleModuleSymbolName(*modIt->second, en.name) == ident) {
                        std::string md = "```tamarin\nenum " + ident + " {\n";
                        for (const auto& v : en.variants) md += "    " + v.name + ",\n";
                        md += "}\n```";
                        return Hover{md, wordRange};
                    }
                } else if (d->kind == ast::DeclKind::Const) {
                    const auto& cn = static_cast<const ast::ConstDecl&>(*d);
                    if (unmangleModuleSymbolName(*modIt->second, cn.name) == ident) {
                        return Hover{"```tamarin\nconst " + formatType(cn.type.get()) + " " + ident + "\n```", wordRange};
                    }
                } else if (d->kind == ast::DeclKind::Var) {
                    const auto& gv = static_cast<const ast::GlobalVarDecl&>(*d);
                    if (unmangleModuleSymbolName(*modIt->second, gv.name) == ident) {
                        return Hover{"```tamarin\n" + formatType(gv.type.get()) + " " + ident + "\n```", wordRange};
                    }
                }
            }
        }
    }

    // Member access (`expr.ident` / `expr->ident`); return nullopt if receiver fails to resolve.
    if (tokIdxOpt && *tokIdxOpt >= 2 &&
        (tokens[*tokIdxOpt - 1].kind == TokenKind::Dot || tokens[*tokIdxOpt - 1].kind == TokenKind::Arrow)) {
        const auto* recvStruct = resolveChainedReceiverStruct(tokens, text, analysis, scope, *tokIdxOpt - 1);
        if (recvStruct) {
            for (const auto& f : recvStruct->fields) {
                if (f.name == ident) {
                    return Hover{"```tamarin\n(field) " + formatType(f.type.get()) + " " + recvStruct->name + "::" + f.name + "\n```", wordRange};
                }
            }
            for (const auto& m : recvStruct->methods) {
                if (m.name == ident) {
                    return Hover{formatMethodHover(recvStruct->name, m), wordRange};
                }
            }
        }
        return std::nullopt;
    }

    // Local variables (innermost first).
    for (auto it = scope.locals.rbegin(); it != scope.locals.rend(); ++it) {
        if (it->name == ident) {
            std::string md = "```tamarin\n";
            if (it->isConst) md += "const ";
            md += (it->type ? formatType(it->type) : "auto") + " " + it->name + "\n```";
            return Hover{md, wordRange};
        }
    }

    // Parameters of enclosing callable.
    const std::vector<ast::ParamDecl>* params = nullptr;
    if (scope.enclosingMethod) params = &scope.enclosingMethod->params;
    else if (scope.enclosingFn) params = &scope.enclosingFn->params;
    if (params) {
        for (const auto& p : *params) {
            if (p.name == ident) {
                std::string md = "```tamarin\n(parameter) " + formatType(p.type.get()) + " " + p.name + "\n```";
                return Hover{md, wordRange};
            }
        }
    }

    // Enclosing struct fields and methods.
    if (scope.enclosingStruct) {
        for (const auto& f : scope.enclosingStruct->fields) {
            if (f.name == ident) {
                std::string md = "```tamarin\n(field) " + formatType(f.type.get()) + " " + scope.enclosingStruct->name + "::" + f.name + "\n```";
                return Hover{md, wordRange};
            }
        }
        for (const auto& m : scope.enclosingStruct->methods) {
            if (m.name == ident) {
                return Hover{formatMethodHover(scope.enclosingStruct->name, m), wordRange};
            }
        }
    }

    // Top-level declarations in the current file.
    for (const auto& decl : analysis.program.decls) {
        if (!decl) continue;

        if (decl->kind == ast::DeclKind::Function) {
            const auto& fn = static_cast<const ast::FunctionDecl&>(*decl);
            if (fn.name == ident) {
                return Hover{formatFunctionHover(fn), wordRange};
            }
        } else if (decl->kind == ast::DeclKind::Struct) {
            const auto& st = static_cast<const ast::StructDecl&>(*decl);
            if (st.name == ident) {
                return Hover{formatStructHover(st), wordRange};
            }
        } else if (decl->kind == ast::DeclKind::Enum) {
            const auto& en = static_cast<const ast::EnumDecl&>(*decl);
            if (en.name == ident) {
                std::string md = "```tamarin\nenum " + en.name + " {\n";
                for (const auto& v : en.variants) {
                    md += "    " + v.name + ",\n";
                }
                md += "}\n```";
                return Hover{md, wordRange};
            }
            for (const auto& v : en.variants) {
                if (v.name == ident) {
                    return Hover{"```tamarin\nenum " + en.name + "::" + v.name + "\n```", wordRange};
                }
            }
        } else if (decl->kind == ast::DeclKind::Trait) {
            const auto& tr = static_cast<const ast::TraitDecl&>(*decl);
            if (tr.name == ident) {
                return Hover{"```tamarin\ntrait " + tr.name + "\n```", wordRange};
            }
        } else if (decl->kind == ast::DeclKind::Const) {
            const auto& cn = static_cast<const ast::ConstDecl&>(*decl);
            if (cn.name == ident) {
                return Hover{"```tamarin\nconst " + formatType(cn.type.get()) + " " + cn.name + "\n```", wordRange};
            }
        } else if (decl->kind == ast::DeclKind::Var) {
            const auto& gv = static_cast<const ast::GlobalVarDecl&>(*decl);
            if (gv.name == ident) {
                return Hover{"```tamarin\n" + formatType(gv.type.get()) + " " + gv.name + "\n```", wordRange};
            }
        }
    }

    return std::nullopt;
}

// Go-to-definition.

std::optional<Location> getDefinition(const VfsDocument& doc, const AnalysisResult& analysis, const Position& pos) {
    Range wordRange;
    std::string ident = getIdentifierAtPosition(doc, pos, &wordRange);
    if (ident.empty()) return std::nullopt;

    const auto& text = doc.text();
    auto tokens = tokenizeSource(text);
    size_t identStartOffset = doc.positionToOffset(wordRange.start);
    auto tokIdxOpt = findTokenAtOffset(tokens, identStartOffset);

    // Local targets remap through findDeclNameOffset and UTF-16 byte spans; imported targets
    // below convert 1-based SourceLocation line/column directly to 0-based Position.
    auto makeLocalLoc = [&](SourceLocation loc, bool isCallable) -> Location {
        size_t nameOff = findDeclNameOffset(tokens, text, loc.offset, ident, isCallable);
        return Location{doc.uri(), doc.byteSpanToRange(nameOff, nameOff + ident.size())};
    };

    ScopeContext scope = collectScopeAtOffset(tokens, text, analysis.program, identStartOffset);

    // Qualified access (`qualifier::ident`).
    if (tokIdxOpt && *tokIdxOpt >= 2 &&
        tokens[*tokIdxOpt - 1].kind == TokenKind::ColonColon &&
        tokens[*tokIdxOpt - 2].kind == TokenKind::Identifier) {
        std::string qualifier(tokenText(text, tokens[*tokIdxOpt - 2]));

        std::string enUri;
        if (const auto* en = findEnumDecl(analysis, qualifier, &enUri)) {
            for (const auto& v : en->variants) {
                if (v.name == ident && v.loc.isValid()) {
                    if (enUri.empty()) return makeLocalLoc(v.loc, false);
                    Position p{static_cast<int>(v.loc.line > 0 ? v.loc.line - 1 : 0),
                               static_cast<int>(v.loc.column > 0 ? v.loc.column - 1 : 0)};
                    return Location{enUri, Range{p, Position{p.line, p.character + static_cast<int>(ident.size())}}};
                }
            }
        }
        std::string stUri;
        if (const auto* st = findStructDecl(analysis, qualifier, &stUri)) {
            for (const auto& m : st->methods) {
                if (m.name == ident && m.loc.isValid()) {
                    if (stUri.empty()) return makeLocalLoc(m.loc, true);
                    Position p{static_cast<int>(m.loc.line > 0 ? m.loc.line - 1 : 0),
                               static_cast<int>(m.loc.column > 0 ? m.loc.column - 1 : 0)};
                    return Location{stUri, Range{p, Position{p.line, p.character + static_cast<int>(ident.size())}}};
                }
            }
        }
        auto modIt = analysis.aliasToModule.find(qualifier);
        if (modIt != analysis.aliasToModule.end() && modIt->second && modIt->second->ast) {
            std::string modUri = pathToUri(modIt->second->id.canonicalPath);
            for (const auto& d : modIt->second->ast->decls) {
                if (!d || !d->loc.isValid()) continue;
                std::string dName;
                if (d->kind == ast::DeclKind::Function) dName = static_cast<const ast::FunctionDecl&>(*d).name;
                else if (d->kind == ast::DeclKind::Struct) dName = static_cast<const ast::StructDecl&>(*d).name;
                else if (d->kind == ast::DeclKind::Enum) dName = static_cast<const ast::EnumDecl&>(*d).name;
                else if (d->kind == ast::DeclKind::Trait) dName = static_cast<const ast::TraitDecl&>(*d).name;
                else if (d->kind == ast::DeclKind::Const) dName = static_cast<const ast::ConstDecl&>(*d).name;
                else if (d->kind == ast::DeclKind::Var) dName = static_cast<const ast::GlobalVarDecl&>(*d).name;
                if (unmangleModuleSymbolName(*modIt->second, dName) == ident) {
                    Position p{static_cast<int>(d->loc.line > 0 ? d->loc.line - 1 : 0),
                               static_cast<int>(d->loc.column > 0 ? d->loc.column - 1 : 0)};
                    return Location{modUri, Range{p, Position{p.line, p.character + static_cast<int>(ident.size())}}};
                }
            }
        }
    }

    // Member access (`expr.ident` / `expr->ident`).
    if (tokIdxOpt && *tokIdxOpt >= 2 &&
        (tokens[*tokIdxOpt - 1].kind == TokenKind::Dot || tokens[*tokIdxOpt - 1].kind == TokenKind::Arrow)) {
        const auto* recvStruct = resolveChainedReceiverStruct(tokens, text, analysis, scope, *tokIdxOpt - 1);
        if (recvStruct) {
            std::string stUri;
            findStructDecl(analysis, recvStruct->name, &stUri);
            for (const auto& f : recvStruct->fields) {
                if (f.name == ident && f.loc.isValid()) {
                    if (stUri.empty()) return makeLocalLoc(f.loc, false);
                    Position p{static_cast<int>(f.loc.line > 0 ? f.loc.line - 1 : 0),
                               static_cast<int>(f.loc.column > 0 ? f.loc.column - 1 : 0)};
                    return Location{stUri, Range{p, Position{p.line, p.character + static_cast<int>(ident.size())}}};
                }
            }
            for (const auto& m : recvStruct->methods) {
                if (m.name == ident && m.loc.isValid()) {
                    if (stUri.empty()) return makeLocalLoc(m.loc, true);
                    Position p{static_cast<int>(m.loc.line > 0 ? m.loc.line - 1 : 0),
                               static_cast<int>(m.loc.column > 0 ? m.loc.column - 1 : 0)};
                    return Location{stUri, Range{p, Position{p.line, p.character + static_cast<int>(ident.size())}}};
                }
            }
        }
        return std::nullopt;
    }

    // Local variables (innermost first).
    for (auto it = scope.locals.rbegin(); it != scope.locals.rend(); ++it) {
        if (it->name == ident && it->loc.isValid()) {
            return makeLocalLoc(it->loc, false);
        }
    }

    // Parameters of enclosing callable.
    const std::vector<ast::ParamDecl>* params = nullptr;
    if (scope.enclosingMethod) params = &scope.enclosingMethod->params;
    else if (scope.enclosingFn) params = &scope.enclosingFn->params;
    if (params) {
        for (const auto& p : *params) {
            if (p.name == ident && p.loc.isValid()) {
                return makeLocalLoc(p.loc, false);
            }
        }
    }

    // Enclosing struct fields and methods.
    if (scope.enclosingStruct) {
        for (const auto& f : scope.enclosingStruct->fields) {
            if (f.name == ident && f.loc.isValid()) {
                return makeLocalLoc(f.loc, false);
            }
        }
        for (const auto& m : scope.enclosingStruct->methods) {
            if (m.name == ident && m.loc.isValid()) {
                return makeLocalLoc(m.loc, true);
            }
        }
    }

    // Top-level declarations.
    for (const auto& decl : analysis.program.decls) {
        if (!decl || !decl->loc.isValid()) continue;

        if (decl->kind == ast::DeclKind::Function) {
            const auto& fn = static_cast<const ast::FunctionDecl&>(*decl);
            if (fn.name == ident) return makeLocalLoc(fn.loc, true);
        } else if (decl->kind == ast::DeclKind::Struct) {
            const auto& st = static_cast<const ast::StructDecl&>(*decl);
            if (st.name == ident) return makeLocalLoc(st.loc, false);
        } else if (decl->kind == ast::DeclKind::Enum) {
            const auto& en = static_cast<const ast::EnumDecl&>(*decl);
            if (en.name == ident) return makeLocalLoc(en.loc, false);
            for (const auto& v : en.variants) {
                if (v.name == ident && v.loc.isValid()) return makeLocalLoc(v.loc, false);
            }
        } else if (decl->kind == ast::DeclKind::Trait) {
            const auto& tr = static_cast<const ast::TraitDecl&>(*decl);
            if (tr.name == ident) return makeLocalLoc(tr.loc, false);
        } else if (decl->kind == ast::DeclKind::Const) {
            const auto& cn = static_cast<const ast::ConstDecl&>(*decl);
            if (cn.name == ident) return makeLocalLoc(cn.loc, false);
        } else if (decl->kind == ast::DeclKind::Var) {
            const auto& gv = static_cast<const ast::GlobalVarDecl&>(*decl);
            if (gv.name == ident) return makeLocalLoc(gv.loc, false);
        }
    }

    return std::nullopt;
}

// References.

static bool isMemberAccessToken(const std::vector<SourceToken>& tokens, size_t idx) {
    if (idx == 0) return false;
    auto prevKind = tokens[idx - 1].kind;
    return prevKind == TokenKind::Dot || prevKind == TokenKind::Arrow;
}

static bool isQualifiedAccessToken(const std::vector<SourceToken>& tokens, size_t idx) {
    if (idx == 0) return false;
    return tokens[idx - 1].kind == TokenKind::ColonColon;
}

std::vector<Location> getReferences(const VfsDocument& doc, const AnalysisResult& analysis, const Position& pos) {
    Range wordRange;
    std::string ident = getIdentifierAtPosition(doc, pos, &wordRange);
    if (ident.empty()) return {};

    const auto& text = doc.text();
    auto tokens = tokenizeSource(text);
    size_t identStartOffset = doc.positionToOffset(wordRange.start);
    auto tokIdxOpt = findTokenAtOffset(tokens, identStartOffset);

    // Ignore cursors in comments, strings, or non-identifier tokens.
    if (!tokIdxOpt || tokens[*tokIdxOpt].kind != TokenKind::Identifier) {
        return {};
    }

    size_t cursorTokIdx = *tokIdxOpt;
    ScopeContext cursorScope = collectScopeAtOffset(tokens, text, analysis.program, identStartOffset);

    enum class TargetKind { LocalOrParam, Member, Qualified, TopLevel };
    TargetKind targetKind = TargetKind::TopLevel;
    size_t scopeStart = 0;
    size_t scopeEnd = text.size();
    const ast::StructDecl* targetStruct = nullptr;
    std::string targetQualifier;

    if (isMemberAccessToken(tokens, cursorTokIdx)) {
        targetStruct = resolveChainedReceiverStruct(tokens, text, analysis, cursorScope, cursorTokIdx - 1);
        targetKind = TargetKind::Member;
    } else if (isQualifiedAccessToken(tokens, cursorTokIdx) && cursorTokIdx >= 2 &&
               tokens[cursorTokIdx - 2].kind == TokenKind::Identifier) {
        targetQualifier = std::string(tokenText(text, tokens[cursorTokIdx - 2]));
        targetKind = TargetKind::Qualified;
    } else {
        // Check local variable (innermost first)
        bool resolvedLocal = false;
        for (auto it = cursorScope.locals.rbegin(); it != cursorScope.locals.rend(); ++it) {
            if (it->name == ident) {
                targetKind = TargetKind::LocalOrParam;
                scopeStart = it->scopeStart;
                scopeEnd = it->scopeEnd;
                resolvedLocal = true;
                break;
            }
        }
        // Check parameter
        if (!resolvedLocal) {
            const std::vector<ast::ParamDecl>* params = nullptr;
            if (cursorScope.enclosingMethod) params = &cursorScope.enclosingMethod->params;
            else if (cursorScope.enclosingFn) params = &cursorScope.enclosingFn->params;
            if (params) {
                for (const auto& p : *params) {
                    if (p.name == ident) {
                        targetKind = TargetKind::LocalOrParam;
                        scopeStart = cursorScope.fnStart;
                        scopeEnd = cursorScope.fnEnd;
                        resolvedLocal = true;
                        break;
                    }
                }
            }
        }
        // Check enclosing struct field/method
        if (!resolvedLocal && cursorScope.enclosingStruct) {
            for (const auto& f : cursorScope.enclosingStruct->fields) {
                if (f.name == ident) {
                    targetKind = TargetKind::Member;
                    targetStruct = cursorScope.enclosingStruct;
                    break;
                }
            }
            if (targetKind != TargetKind::Member) {
                for (const auto& m : cursorScope.enclosingStruct->methods) {
                    if (m.name == ident) {
                        targetKind = TargetKind::Member;
                        targetStruct = cursorScope.enclosingStruct;
                        break;
                    }
                }
            }
        }
    }

    std::vector<Location> refs;
    for (size_t i = 0; i < tokens.size(); ++i) {
        if (tokens[i].kind != TokenKind::Identifier) continue;
        if (tokenText(text, tokens[i]) != ident) continue;

        size_t tokOff = tokens[i].offset;

        if (targetKind == TargetKind::LocalOrParam) {
            if (tokOff < scopeStart || tokOff >= scopeEnd) continue;
            if (isMemberAccessToken(tokens, i) || isQualifiedAccessToken(tokens, i)) continue;
            // Check if shadowed by an inner local at tokOff
            ScopeContext tokScope = collectScopeAtOffset(tokens, text, analysis.program, tokOff);
            bool shadowed = false;
            for (auto it = tokScope.locals.rbegin(); it != tokScope.locals.rend(); ++it) {
                if (it->name == ident) {
                    if (it->scopeStart > scopeStart) shadowed = true;
                    break;
                }
            }
            if (shadowed) continue;
        } else if (targetKind == TargetKind::Member) {
            ScopeContext tokScope = collectScopeAtOffset(tokens, text, analysis.program, tokOff);
            if (isMemberAccessToken(tokens, i)) {
                const auto* recv = resolveChainedReceiverStruct(tokens, text, analysis, tokScope, i - 1);
                if (targetStruct && recv && recv->name != targetStruct->name) continue;
            } else if (!isQualifiedAccessToken(tokens, i)) {
                // Must be inside targetStruct itself (declaration or bare access in method)
                if (!targetStruct || tokScope.enclosingStruct != targetStruct) continue;
                // Ignore if shadowed by a local or parameter
                bool shadowed = false;
                for (const auto& l : tokScope.locals) {
                    if (l.name == ident) { shadowed = true; break; }
                }
                if (!shadowed && tokScope.enclosingMethod) {
                    for (const auto& p : tokScope.enclosingMethod->params) {
                        if (p.name == ident) { shadowed = true; break; }
                    }
                }
                if (shadowed) continue;
            }
        } else if (targetKind == TargetKind::Qualified) {
            if (!isQualifiedAccessToken(tokens, i) || i < 2 ||
                tokens[i - 2].kind != TokenKind::Identifier ||
                tokenText(text, tokens[i - 2]) != targetQualifier) {
                // Include the enum variant's own declaration site when matching `Enum::Variant`.
                bool isDeclSite = false;
                if (const auto* en = findEnumDecl(analysis, targetQualifier)) {
                    for (const auto& v : en->variants) {
                        if (v.name == ident && v.loc.isValid() &&
                            findDeclNameOffset(tokens, text, v.loc.offset, ident, false) == tokOff) {
                            isDeclSite = true;
                            break;
                        }
                    }
                }
                if (!isDeclSite) continue;
            }
        } else {
            // Top-level symbol: exclude member accesses and references shadowed by locals or parameters.
            if (isMemberAccessToken(tokens, i)) continue;
            ScopeContext tokScope = collectScopeAtOffset(tokens, text, analysis.program, tokOff);
            bool shadowed = false;
            for (const auto& l : tokScope.locals) {
                if (l.name == ident) { shadowed = true; break; }
            }
            if (!shadowed) {
                const std::vector<ast::ParamDecl>* params = nullptr;
                if (tokScope.enclosingMethod) params = &tokScope.enclosingMethod->params;
                else if (tokScope.enclosingFn) params = &tokScope.enclosingFn->params;
                if (params) {
                    for (const auto& p : *params) {
                        if (p.name == ident) { shadowed = true; break; }
                    }
                }
            }
            if (shadowed) continue;
        }

        refs.push_back(Location{doc.uri(), doc.byteSpanToRange(tokOff, tokOff + tokens[i].length)});
    }

    return refs;
}

// Document outline.

std::vector<DocumentSymbol> getDocumentSymbols(const VfsDocument& doc, const AnalysisResult& analysis) {
    std::vector<DocumentSymbol> symbols;
    const auto& text = doc.text();
    auto tokens = tokenizeSource(text);

    auto makeSymbolRanges = [&](SourceLocation declLoc,
                                size_t bodyLocOffset,
                                bool hasBody,
                                const std::string& name,
                                bool isCallable) -> std::pair<Range, Range> {
        if (!declLoc.isValid()) {
            return {Range{}, Range{}};
        }
        auto [fullStart, fullEnd] = findDeclByteSpan(tokens, declLoc.offset, bodyLocOffset, hasBody);
        size_t nameOff = findDeclNameOffset(tokens, text, declLoc.offset, name, isCallable);
        size_t nameEnd = std::min(nameOff + name.size(), text.size());
        if (fullEnd < nameEnd) fullEnd = nameEnd;
        return {doc.byteSpanToRange(fullStart, fullEnd), doc.byteSpanToRange(nameOff, nameEnd)};
    };

    for (const auto& decl : analysis.program.decls) {
        if (!decl || !decl->loc.isValid()) continue;

        if (decl->kind == ast::DeclKind::Function) {
            const auto& fn = static_cast<const ast::FunctionDecl&>(*decl);
            auto [fullRange, selRange] = makeSymbolRanges(
                fn.loc, fn.body ? fn.body->loc.offset : 0, fn.body != nullptr, fn.name, true);

            DocumentSymbol sym;
            sym.name = fn.name;
            sym.kind = SymbolKind::Function;
            sym.detail = formatType(fn.returnType.get()) + "(...)";
            sym.range = fullRange;
            sym.selectionRange = selRange;
            symbols.push_back(std::move(sym));
        } else if (decl->kind == ast::DeclKind::Struct) {
            const auto& st = static_cast<const ast::StructDecl&>(*decl);
            auto [fullRange, selRange] = makeSymbolRanges(st.loc, st.loc.offset, true, st.name, false);

            DocumentSymbol sym;
            sym.name = st.name;
            sym.kind = st.isClass ? SymbolKind::Class : SymbolKind::Struct;
            sym.range = fullRange;
            sym.selectionRange = selRange;

            for (const auto& f : st.fields) {
                if (!f.loc.isValid()) continue;
                auto [fFull, fSel] = makeSymbolRanges(f.loc, 0, false, f.name, false);
                DocumentSymbol fSym;
                fSym.name = f.name;
                fSym.kind = SymbolKind::Field;
                fSym.detail = formatType(f.type.get());
                fSym.range = fFull;
                fSym.selectionRange = fSel;
                sym.children.push_back(std::move(fSym));
            }
            for (const auto& m : st.methods) {
                if (!m.loc.isValid()) continue;
                auto [mFull, mSel] = makeSymbolRanges(
                    m.loc, m.body ? m.body->loc.offset : 0, m.body != nullptr, m.name, true);
                DocumentSymbol mSym;
                mSym.name = m.name;
                mSym.kind = SymbolKind::Method;
                mSym.detail = formatType(m.returnType.get()) + "(...)";
                mSym.range = mFull;
                mSym.selectionRange = mSel;
                sym.children.push_back(std::move(mSym));
            }
            symbols.push_back(std::move(sym));
        } else if (decl->kind == ast::DeclKind::Enum) {
            const auto& en = static_cast<const ast::EnumDecl&>(*decl);
            auto [fullRange, selRange] = makeSymbolRanges(en.loc, en.loc.offset, true, en.name, false);

            DocumentSymbol sym;
            sym.name = en.name;
            sym.kind = SymbolKind::Enum;
            sym.range = fullRange;
            sym.selectionRange = selRange;

            for (const auto& v : en.variants) {
                if (!v.loc.isValid()) continue;
                size_t vOff = findDeclNameOffset(tokens, text, v.loc.offset, v.name, false);
                Range vRange = doc.byteSpanToRange(vOff, std::min(vOff + v.name.size(), text.size()));
                DocumentSymbol vSym;
                vSym.name = v.name;
                vSym.kind = SymbolKind::EnumMember;
                vSym.range = vRange;
                vSym.selectionRange = vRange;
                sym.children.push_back(std::move(vSym));
            }
            symbols.push_back(std::move(sym));
        } else if (decl->kind == ast::DeclKind::Trait) {
            const auto& tr = static_cast<const ast::TraitDecl&>(*decl);
            auto [fullRange, selRange] = makeSymbolRanges(tr.loc, tr.loc.offset, true, tr.name, false);

            DocumentSymbol sym;
            sym.name = tr.name;
            sym.kind = SymbolKind::Interface;
            sym.range = fullRange;
            sym.selectionRange = selRange;
            symbols.push_back(std::move(sym));
        } else if (decl->kind == ast::DeclKind::Const) {
            const auto& cn = static_cast<const ast::ConstDecl&>(*decl);
            auto [fullRange, selRange] = makeSymbolRanges(cn.loc, 0, false, cn.name, false);

            DocumentSymbol sym;
            sym.name = cn.name;
            sym.kind = SymbolKind::Constant;
            sym.detail = formatType(cn.type.get());
            sym.range = fullRange;
            sym.selectionRange = selRange;
            symbols.push_back(std::move(sym));
        } else if (decl->kind == ast::DeclKind::Var) {
            const auto& gv = static_cast<const ast::GlobalVarDecl&>(*decl);
            auto [fullRange, selRange] = makeSymbolRanges(gv.loc, 0, false, gv.name, false);

            DocumentSymbol sym;
            sym.name = gv.name;
            sym.kind = SymbolKind::Variable;
            sym.detail = formatType(gv.type.get());
            sym.range = fullRange;
            sym.selectionRange = selRange;
            symbols.push_back(std::move(sym));
        }
    }

    return symbols;
}

} // namespace tamarin::lsp
