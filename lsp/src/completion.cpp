// ============================================================================
// completion.cpp - Tamarin LSP Code Completion & Signature Help
// ============================================================================

#include "lsp/completion.h"
#include "lsp/navigation.h"

#include <algorithm>
#include <cctype>
#include <unordered_set>

namespace tamarin::lsp {

using tamarin::lexer::TokenKind;

static bool isIdentChar(char c) {
    return std::isalnum(static_cast<unsigned char>(c)) || c == '_';
}

// ── Code Completion ─────────────────────────────────────────────────────────

std::vector<CompletionItem> getCompletions(
    const VfsDocument& doc,
    const AnalysisResult& analysis,
    const Position& pos)
{
    std::vector<CompletionItem> items;
    std::unordered_set<std::string> seen;

    auto addItem = [&](CompletionItem item) {
        if (seen.insert(item.label).second) {
            items.push_back(std::move(item));
        }
    };

    const auto& text = doc.text();
    size_t offset = doc.positionToOffset(pos);
    if (offset > text.size()) offset = text.size();

    auto tokens = tokenizeSource(text);
    ScopeContext scope = collectScopeAtOffset(tokens, text, analysis.program, offset);

    // 1. Check for `::` scope completion or `.` / `->` chained member access
    size_t scan = offset;
    while (scan > 0 && isIdentChar(text[scan - 1])) {
        --scan;
    }
    while (scan > 0 && (text[scan - 1] == ' ' || text[scan - 1] == '\t')) {
        --scan;
    }

    // 1a. Scope resolution `qualifier::`
    if (scan >= 2 && text[scan - 1] == ':' && text[scan - 2] == ':') {
        size_t qualEnd = scan - 2;
        while (qualEnd > 0 && (text[qualEnd - 1] == ' ' || text[qualEnd - 1] == '\t')) {
            --qualEnd;
        }
        size_t qualStart = qualEnd;
        while (qualStart > 0 && isIdentChar(text[qualStart - 1])) {
            --qualStart;
        }
        if (qualStart < qualEnd) {
            std::string qualifier = text.substr(qualStart, qualEnd - qualStart);

            // Enum variants
            if (const auto* en = findEnumDecl(analysis, qualifier)) {
                for (const auto& v : en->variants) {
                    CompletionItem ci;
                    ci.label = v.name;
                    ci.kind = CompletionItemKind::EnumMember;
                    ci.detail = en->name + "::" + v.name;
                    addItem(std::move(ci));
                }
            }

            // Imported module exports (functions, structs, enums, traits, constants, globals)
            auto modIt = analysis.aliasToModule.find(qualifier);
            if (modIt != analysis.aliasToModule.end() && modIt->second && modIt->second->ast) {
                for (const auto& decl : modIt->second->ast->decls) {
                    if (!decl || !decl->isPublic) continue;
                    if (decl->kind == ast::DeclKind::Function) {
                        const auto& fn = static_cast<const ast::FunctionDecl&>(*decl);
                        CompletionItem ci;
                        ci.label = unmangleModuleSymbolName(*modIt->second, fn.name);
                        ci.kind = CompletionItemKind::Function;
                        ci.detail = formatType(fn.returnType.get()) + "(...)";
                        addItem(std::move(ci));
                    } else if (decl->kind == ast::DeclKind::Struct) {
                        const auto& st = static_cast<const ast::StructDecl&>(*decl);
                        std::string sName = unmangleModuleSymbolName(*modIt->second, st.name);
                        CompletionItem ci;
                        ci.label = sName;
                        ci.kind = st.isClass ? CompletionItemKind::Class : CompletionItemKind::Struct;
                        ci.detail = (st.isClass ? "class " : "struct ") + sName;
                        addItem(std::move(ci));
                    } else if (decl->kind == ast::DeclKind::Enum) {
                        const auto& en = static_cast<const ast::EnumDecl&>(*decl);
                        std::string eName = unmangleModuleSymbolName(*modIt->second, en.name);
                        CompletionItem ci;
                        ci.label = eName;
                        ci.kind = CompletionItemKind::Enum;
                        ci.detail = "enum " + eName;
                        addItem(std::move(ci));
                    } else if (decl->kind == ast::DeclKind::Trait) {
                        const auto& tr = static_cast<const ast::TraitDecl&>(*decl);
                        std::string tName = unmangleModuleSymbolName(*modIt->second, tr.name);
                        CompletionItem ci;
                        ci.label = tName;
                        ci.kind = CompletionItemKind::Interface;
                        ci.detail = "trait " + tName;
                        addItem(std::move(ci));
                    } else if (decl->kind == ast::DeclKind::Const) {
                        const auto& cn = static_cast<const ast::ConstDecl&>(*decl);
                        CompletionItem ci;
                        ci.label = unmangleModuleSymbolName(*modIt->second, cn.name);
                        ci.kind = CompletionItemKind::Constant;
                        ci.detail = "const " + formatType(cn.type.get());
                        addItem(std::move(ci));
                    } else if (decl->kind == ast::DeclKind::Var) {
                        const auto& gv = static_cast<const ast::GlobalVarDecl&>(*decl);
                        CompletionItem ci;
                        ci.label = unmangleModuleSymbolName(*modIt->second, gv.name);
                        ci.kind = CompletionItemKind::Variable;
                        ci.detail = formatType(gv.type.get());
                        addItem(std::move(ci));
                    }
                }
            }

            // Static / associated methods on Struct
            if (const auto* st = findStructDecl(analysis, qualifier)) {
                for (const auto& m : st->methods) {
                    CompletionItem ci;
                    ci.label = m.name;
                    ci.kind = CompletionItemKind::Method;
                    ci.detail = formatType(m.returnType.get()) + "(...)";
                    addItem(std::move(ci));
                }
            }

            if (!items.empty()) {
                return items;
            }
        }
    }

    // 1b. Chained member access `expr.` or `expr->`
    bool isMemberTrigger = false;
    size_t memberOpOffset = 0;
    if (scan >= 1 && text[scan - 1] == '.') {
        isMemberTrigger = true;
        memberOpOffset = scan - 1;
    } else if (scan >= 2 && text[scan - 1] == '>' && text[scan - 2] == '-') {
        isMemberTrigger = true;
        memberOpOffset = scan - 2;
    }

    if (isMemberTrigger) {
        for (size_t ti = 0; ti < tokens.size(); ++ti) {
            if (tokens[ti].offset == memberOpOffset &&
                (tokens[ti].kind == TokenKind::Dot || tokens[ti].kind == TokenKind::Arrow)) {
                const auto* recvStruct = resolveChainedReceiverStruct(tokens, text, analysis, scope, ti);
                if (recvStruct) {
                    for (const auto& f : recvStruct->fields) {
                        CompletionItem ci;
                        ci.label = f.name;
                        ci.kind = CompletionItemKind::Field;
                        ci.detail = formatType(f.type.get());
                        ci.documentation = "Field of `" + recvStruct->name + "`";
                        addItem(std::move(ci));
                    }
                    for (const auto& m : recvStruct->methods) {
                        CompletionItem ci;
                        ci.label = m.name;
                        ci.kind = CompletionItemKind::Method;
                        ci.detail = formatType(m.returnType.get()) + "(...)";
                        ci.documentation = "Method of `" + recvStruct->name + "`";
                        addItem(std::move(ci));
                    }
                    return items;
                }
                break;
            }
        }
    }

    // 2. Scope-aware Local & Global Identifier Completion
    // a) Visible locals (innermost-to-outermost)
    for (auto it = scope.locals.rbegin(); it != scope.locals.rend(); ++it) {
        CompletionItem ci;
        ci.label = it->name;
        ci.kind = CompletionItemKind::Variable;
        ci.detail = it->type ? formatType(it->type) : "auto";
        addItem(std::move(ci));
    }

    // b) Parameters of enclosing function or method ONLY (never leak from unrelated functions)
    const std::vector<ast::ParamDecl>* params = nullptr;
    std::string ownerFnName;
    if (scope.enclosingMethod) {
        params = &scope.enclosingMethod->params;
        ownerFnName = scope.enclosingMethod->name;
    } else if (scope.enclosingFn) {
        params = &scope.enclosingFn->params;
        ownerFnName = scope.enclosingFn->name;
    }
    if (params) {
        for (const auto& p : *params) {
            CompletionItem ci;
            ci.label = p.name;
            ci.kind = CompletionItemKind::Variable;
            ci.detail = formatType(p.type.get());
            ci.documentation = "Parameter of `" + ownerFnName + "`";
            addItem(std::move(ci));
        }
    }

    // c) Enclosing struct fields & methods when inside a struct method
    if (scope.enclosingStruct) {
        for (const auto& f : scope.enclosingStruct->fields) {
            CompletionItem ci;
            ci.label = f.name;
            ci.kind = CompletionItemKind::Field;
            ci.detail = formatType(f.type.get());
            addItem(std::move(ci));
        }
        for (const auto& m : scope.enclosingStruct->methods) {
            CompletionItem ci;
            ci.label = m.name;
            ci.kind = CompletionItemKind::Method;
            ci.detail = formatType(m.returnType.get()) + "(...)";
            addItem(std::move(ci));
        }
    }

    // d) Import aliases
    for (const auto& imp : analysis.program.imports) {
        if (!imp.alias.empty()) {
            CompletionItem ci;
            ci.label = imp.alias;
            ci.kind = CompletionItemKind::Module;
            ci.detail = "import " + imp.modulePath;
            addItem(std::move(ci));
        }
    }

    // e) Top-level declarations
    for (const auto& decl : analysis.program.decls) {
        if (!decl) continue;

        if (decl->kind == ast::DeclKind::Function) {
            const auto& fn = static_cast<const ast::FunctionDecl&>(*decl);
            CompletionItem ci;
            ci.label = fn.name;
            ci.kind = CompletionItemKind::Function;
            ci.detail = formatType(fn.returnType.get()) + "(...)";
            addItem(std::move(ci));
        } else if (decl->kind == ast::DeclKind::Struct) {
            const auto& st = static_cast<const ast::StructDecl&>(*decl);
            CompletionItem ci;
            ci.label = st.name;
            ci.kind = st.isClass ? CompletionItemKind::Class : CompletionItemKind::Struct;
            ci.detail = (st.isClass ? "class " : "struct ") + st.name;
            addItem(std::move(ci));
        } else if (decl->kind == ast::DeclKind::Enum) {
            const auto& en = static_cast<const ast::EnumDecl&>(*decl);
            CompletionItem ci;
            ci.label = en.name;
            ci.kind = CompletionItemKind::Enum;
            ci.detail = "enum " + en.name;
            addItem(std::move(ci));

            for (const auto& v : en.variants) {
                CompletionItem vi;
                vi.label = v.name;
                vi.kind = CompletionItemKind::EnumMember;
                vi.detail = en.name + "::" + v.name;
                addItem(std::move(vi));
            }
        } else if (decl->kind == ast::DeclKind::Trait) {
            const auto& tr = static_cast<const ast::TraitDecl&>(*decl);
            CompletionItem ci;
            ci.label = tr.name;
            ci.kind = CompletionItemKind::Interface;
            ci.detail = "trait " + tr.name;
            addItem(std::move(ci));
        } else if (decl->kind == ast::DeclKind::Const) {
            const auto& cn = static_cast<const ast::ConstDecl&>(*decl);
            CompletionItem ci;
            ci.label = cn.name;
            ci.kind = CompletionItemKind::Constant;
            ci.detail = "const " + formatType(cn.type.get());
            addItem(std::move(ci));
        } else if (decl->kind == ast::DeclKind::Var) {
            const auto& gv = static_cast<const ast::GlobalVarDecl&>(*decl);
            CompletionItem ci;
            ci.label = gv.name;
            ci.kind = CompletionItemKind::Variable;
            ci.detail = formatType(gv.type.get());
            addItem(std::move(ci));
        }
    }

    // f) Built-in Types (synced with Tamarin Lexer & TypeChecker)
    static const char* const kBuiltinTypes[] = {
        "void", "bool", "char", "byte", "short", "int", "long",
        "float", "double", "size_t", "ptrdiff_t",
        "i8", "i16", "i32", "i64", "i128", "isize",
        "u8", "u16", "u32", "u64", "u128", "usize",
        "float4", "float8", "int4", "int8", "int16",
        "Handle", "Slab", "auto"
    };
    for (const auto* bt : kBuiltinTypes) {
        CompletionItem ci;
        ci.label = bt;
        ci.kind = CompletionItemKind::Class;
        ci.detail = "built-in type";
        addItem(std::move(ci));
    }

    // g) Language Keywords (synced with Tamarin Lexer)
    static const char* const kKeywords[] = {
        "const", "static", "extern",
        "if", "else", "while", "for", "do", "switch", "case", "default",
        "break", "continue", "return", "match",
        "struct", "class", "interface", "enum", "trait", "impl", "typedef", "sizeof", "fn",
        "public", "private", "protected", "virtual", "override", "this", "operator",
        "null", "true", "false",
        "import", "as", "region", "handle", "slab", "unsafe", "defer",
        "pub", "tag", "parallel", "reduce", "async", "await", "task_scope", "spawn",
        "where", "cold", "span", "atomic", "chan", "reduction", "select", "void"
    };
    for (const auto* kw : kKeywords) {
        CompletionItem ci;
        ci.label = kw;
        ci.kind = CompletionItemKind::Keyword;
        addItem(std::move(ci));
    }

    return items;
}

// ── Signature Help ──────────────────────────────────────────────────────────

std::optional<SignatureHelp> getSignatureHelp(
    const VfsDocument& doc,
    const AnalysisResult& analysis,
    const Position& pos)
{
    const auto& text = doc.text();
    size_t offset = doc.positionToOffset(pos);
    if (offset > text.size()) offset = text.size();
    if (offset == 0) return std::nullopt;

    // Forward state-machine scan to track parens while ignoring strings, chars, and comments
    struct ParenFrame {
        size_t offset = 0;
        int commaCount = 0;
    };
    std::vector<ParenFrame> stack;

    bool inLineComment = false;
    bool inBlockComment = false;
    bool inString = false;
    bool inChar = false;

    for (size_t i = 0; i < offset; ++i) {
        char c = text[i];
        char next = (i + 1 < offset) ? text[i + 1] : '\0';

        if (inLineComment) {
            if (c == '\n') inLineComment = false;
            continue;
        }
        if (inBlockComment) {
            if (c == '*' && next == '/') {
                inBlockComment = false;
                ++i;
            }
            continue;
        }
        if (inString) {
            if (c == '\\') {
                ++i;
            } else if (c == '"') {
                inString = false;
            }
            continue;
        }
        if (inChar) {
            if (c == '\\') {
                ++i;
            } else if (c == '\'') {
                inChar = false;
            }
            continue;
        }

        if (c == '/' && next == '/') {
            inLineComment = true;
            ++i;
        } else if (c == '/' && next == '*') {
            inBlockComment = true;
            ++i;
        } else if (c == '"') {
            inString = true;
        } else if (c == '\'') {
            inChar = true;
        } else if (c == '(') {
            stack.push_back(ParenFrame{i, 0});
        } else if (c == ')') {
            if (!stack.empty()) stack.pop_back();
        } else if (c == ',' && !stack.empty()) {
            stack.back().commaCount++;
        }
    }

    if (stack.empty()) return std::nullopt;

    size_t callParenOffset = stack.back().offset;
    int commaCount = stack.back().commaCount;

    // Scan backwards from '(' to get function/method identifier
    size_t fnEnd = callParenOffset;
    while (fnEnd > 0 && (text[fnEnd - 1] == ' ' || text[fnEnd - 1] == '\t')) {
        --fnEnd;
    }
    size_t fnStart = fnEnd;
    while (fnStart > 0 && isIdentChar(text[fnStart - 1])) {
        --fnStart;
    }
    if (fnStart >= fnEnd) return std::nullopt;

    std::string fnName = text.substr(fnStart, fnEnd - fnStart);

    // Check if preceded by `.` / `->` or `::`
    size_t preFn = fnStart;
    while (preFn > 0 && (text[preFn - 1] == ' ' || text[preFn - 1] == '\t')) {
        --preFn;
    }

    const ast::FunctionDecl* matchedFn = nullptr;
    const ast::MethodDecl* matchedMethod = nullptr;
    std::string ownerStruct;

    auto tokens = tokenizeSource(text);
    ScopeContext scope = collectScopeAtOffset(tokens, text, analysis.program, offset);

    if (preFn >= 1 && (text[preFn - 1] == '.' || (preFn >= 2 && text[preFn - 1] == '>' && text[preFn - 2] == '-'))) {
        size_t opOff = (text[preFn - 1] == '.') ? (preFn - 1) : (preFn - 2);
        for (size_t ti = 0; ti < tokens.size(); ++ti) {
            if (tokens[ti].offset == opOff &&
                (tokens[ti].kind == TokenKind::Dot || tokens[ti].kind == TokenKind::Arrow)) {
                const auto* recvStruct = resolveChainedReceiverStruct(tokens, text, analysis, scope, ti);
                if (recvStruct) {
                    for (const auto& m : recvStruct->methods) {
                        if (m.name == fnName) {
                            matchedMethod = &m;
                            ownerStruct = recvStruct->name;
                            break;
                        }
                    }
                }
                break;
            }
        }
    } else if (preFn >= 2 && text[preFn - 1] == ':' && text[preFn - 2] == ':') {
        size_t qualEnd = preFn - 2;
        while (qualEnd > 0 && (text[qualEnd - 1] == ' ' || text[qualEnd - 1] == '\t')) --qualEnd;
        size_t qualStart = qualEnd;
        while (qualStart > 0 && isIdentChar(text[qualStart - 1])) --qualStart;
        if (qualStart < qualEnd) {
            std::string qual = text.substr(qualStart, qualEnd - qualStart);
            auto modIt = analysis.aliasToModule.find(qual);
            if (modIt != analysis.aliasToModule.end() && modIt->second && modIt->second->ast) {
                for (const auto& d : modIt->second->ast->decls) {
                    if (d && d->kind == ast::DeclKind::Function) {
                        const auto& fn = static_cast<const ast::FunctionDecl&>(*d);
                        if (fn.name == fnName) {
                            matchedFn = &fn;
                            break;
                        }
                    }
                }
            }
            if (!matchedFn) {
                if (const auto* st = findStructDecl(analysis, qual)) {
                    for (const auto& m : st->methods) {
                        if (m.name == fnName) {
                            matchedMethod = &m;
                            ownerStruct = st->name;
                            break;
                        }
                    }
                }
            }
        }
    } else {
        // Free function or enclosing struct method
        if (scope.enclosingStruct) {
            for (const auto& m : scope.enclosingStruct->methods) {
                if (m.name == fnName) {
                    matchedMethod = &m;
                    ownerStruct = scope.enclosingStruct->name;
                    break;
                }
            }
        }
        if (!matchedMethod) {
            for (const auto& decl : analysis.program.decls) {
                if (decl && decl->kind == ast::DeclKind::Function) {
                    const auto& fn = static_cast<const ast::FunctionDecl&>(*decl);
                    if (fn.name == fnName) {
                        matchedFn = &fn;
                        break;
                    }
                }
            }
        }
    }

    if (!matchedFn && !matchedMethod) return std::nullopt;

    SignatureInformation sig;
    if (matchedFn) {
        sig.label = formatType(matchedFn->returnType.get()) + " " + matchedFn->name + "(";
        for (size_t i = 0; i < matchedFn->params.size(); ++i) {
            if (i > 0) sig.label += ", ";
            std::string pStr = formatType(matchedFn->params[i].type.get()) + " " + matchedFn->params[i].name;
            sig.label += pStr;

            ParameterInformation pInfo;
            pInfo.label = pStr;
            sig.parameters.push_back(std::move(pInfo));
        }
        sig.label += ")";
        sig.documentation = "Function `" + matchedFn->name + "`";
        sig.activeParameter = std::min(commaCount, static_cast<int>(matchedFn->params.size() > 0 ? matchedFn->params.size() - 1 : 0));
    } else if (matchedMethod) {
        sig.label = formatType(matchedMethod->returnType.get()) + " " + ownerStruct + "::" + matchedMethod->name + "(";
        for (size_t i = 0; i < matchedMethod->params.size(); ++i) {
            if (i > 0) sig.label += ", ";
            std::string pStr = formatType(matchedMethod->params[i].type.get()) + " " + matchedMethod->params[i].name;
            sig.label += pStr;

            ParameterInformation pInfo;
            pInfo.label = pStr;
            sig.parameters.push_back(std::move(pInfo));
        }
        sig.label += ")";
        sig.documentation = "Method `" + ownerStruct + "::" + matchedMethod->name + "`";
        sig.activeParameter = std::min(commaCount, static_cast<int>(matchedMethod->params.size() > 0 ? matchedMethod->params.size() - 1 : 0));
    }

    SignatureHelp help;
    help.activeSignature = 0;
    help.activeParameter = sig.activeParameter;
    help.signatures.push_back(std::move(sig));

    return help;
}

} // namespace tamarin::lsp
