// parser.cpp - Tamarin recursive-descent parser implementation.

#include "tamarin/parser/parser.h"
#include <cctype>
#include <charconv>
#include <limits>
#include <stdexcept>

namespace tamarin::parser {

using namespace lexer;
using namespace ast;

namespace {

// Temporarily registers generic type parameters in knownTypes_ for the current scope.
struct KnownTypesGuard {
    std::unordered_set<std::string, TransparentStringHash, std::equal_to<>>& set;
    std::vector<std::string> inserted;
    explicit KnownTypesGuard(std::unordered_set<std::string, TransparentStringHash, std::equal_to<>>& s)
        : set(s) {}
    void add(const std::string& name) {
        if (!name.empty() && set.insert(name).second) {
            inserted.push_back(name);
        }
    }
    ~KnownTypesGuard() {
        for (const auto& name : inserted) {
            set.erase(name);
        }
    }
};

ExprPtr cloneSimpleExpr(const Expr* e) {
    if (!e) return nullptr;
    switch (e->kind) {
        case ExprKind::IntLiteral: {
            auto* lit = static_cast<const IntLiteralExpr*>(e);
            return std::make_unique<IntLiteralExpr>(lit->value, lit->loc);
        }
        case ExprKind::FloatLiteral: {
            auto* lit = static_cast<const FloatLiteralExpr*>(e);
            return std::make_unique<FloatLiteralExpr>(lit->value, lit->loc, lit->isSinglePrecision);
        }
        case ExprKind::BoolLiteral: {
            auto* lit = static_cast<const BoolLiteralExpr*>(e);
            return std::make_unique<BoolLiteralExpr>(lit->value, lit->loc);
        }
        case ExprKind::Identifier: {
            auto* id = static_cast<const IdentifierExpr*>(e);
            return std::make_unique<IdentifierExpr>(id->name, id->loc);
        }
        case ExprKind::Unary: {
            auto* u = static_cast<const UnaryExpr*>(e);
            return std::make_unique<UnaryExpr>(u->op, cloneSimpleExpr(u->operand.get()), u->loc);
        }
        case ExprKind::Binary: {
            auto* b = static_cast<const BinaryExpr*>(e);
            return std::make_unique<BinaryExpr>(b->op, cloneSimpleExpr(b->lhs.get()), cloneSimpleExpr(b->rhs.get()), b->loc);
        }
        default:
            return nullptr;
    }
}

TypePtr cloneTypeNode(const TypeNode* node) {
    if (!node) return nullptr;
    switch (node->kind) {
        case TypeNodeKind::Primitive: {
            auto* pt = static_cast<const PrimitiveTypeNode*>(node);
            return std::make_unique<PrimitiveTypeNode>(pt->primKind, pt->loc);
        }
        case TypeNodeKind::Array: {
            auto* at = static_cast<const ArrayTypeNode*>(node);
            return std::make_unique<ArrayTypeNode>(
                cloneTypeNode(at->elementType.get()),
                cloneSimpleExpr(at->sizeExpr.get()),
                at->loc,
                at->isConst);
        }
        case TypeNodeKind::Named: {
            auto* nt = static_cast<const NamedTypeNode*>(node);
            std::vector<TypePtr> args;
            args.reserve(nt->typeArgs.size());
            for (const auto& a : nt->typeArgs) {
                args.push_back(cloneTypeNode(a.get()));
            }
            return std::make_unique<NamedTypeNode>(nt->name, std::move(args), nt->loc);
        }
        case TypeNodeKind::Reference: {
            auto* rt = static_cast<const ReferenceTypeNode*>(node);
            return std::make_unique<ReferenceTypeNode>(
                cloneTypeNode(rt->referentType.get()), rt->isConst, rt->loc, rt->isPointer);
        }
        case TypeNodeKind::Handle: {
            auto* ht = static_cast<const HandleTypeNode*>(node);
            return std::make_unique<HandleTypeNode>(cloneTypeNode(ht->innerType.get()), ht->loc);
        }
        case TypeNodeKind::Task: {
            auto* tt = static_cast<const TaskTypeNode*>(node);
            return std::make_unique<TaskTypeNode>(cloneTypeNode(tt->elementType.get()), tt->loc);
        }
        case TypeNodeKind::Slab: {
            auto* st = static_cast<const SlabTypeNode*>(node);
            return std::make_unique<SlabTypeNode>(
                cloneTypeNode(st->elementType.get()), cloneSimpleExpr(st->capacityExpr.get()), st->loc);
        }
        case TypeNodeKind::Auto: {
            auto* at = static_cast<const AutoTypeNode*>(node);
            return std::make_unique<AutoTypeNode>(at->loc, at->isConst);
        }
        case TypeNodeKind::Tuple: {
            auto* tt = static_cast<const TupleTypeNode*>(node);
            std::vector<TypePtr> elems;
            elems.reserve(tt->elements.size());
            for (const auto& el : tt->elements) elems.push_back(cloneTypeNode(el.get()));
            return std::make_unique<TupleTypeNode>(std::move(elems), tt->loc);
        }
        case TypeNodeKind::Function: {
            auto* ft = static_cast<const FunctionTypeNode*>(node);
            std::vector<TypePtr> params;
            params.reserve(ft->paramTypes.size());
            for (const auto& p : ft->paramTypes) params.push_back(cloneTypeNode(p.get()));
            auto fn = std::make_unique<FunctionTypeNode>(std::move(params), cloneTypeNode(ft->returnType.get()), ft->loc);
            fn->isVariadic = ft->isVariadic;
            return fn;
        }
    }
    return nullptr;
}

} // namespace

Parser::Parser(Lexer& lex, DiagnosticEngine& diag)
    : lex_(lex), diag_(diag), current_(lex.nextToken()) {
    knownTypes_.insert("Option");
    knownTypes_.insert("Result");
    typedefScopes_.emplace_back();
}

// Token utilities

const Token& Parser::peek() { return current_; }

Token Parser::advance() {
    Token prev = std::move(current_);
    lastTokenLoc_ = prev.location;
    current_ = lex_.nextToken();
    return prev;
}

bool Parser::check(TokenKind kind) { return current_.kind == kind; }

bool Parser::checkIdentifier() {
    return current_.kind == TokenKind::Identifier ||
           current_.kind == TokenKind::Min ||
           current_.kind == TokenKind::Max;
}

std::string Parser::parseIdentifier(const std::string& msg) {
    if (checkIdentifier()) {
        auto name = std::string(current_.text);
        advance();
        return name;
    }
    diag_.report(current_.location, Severity::Error, msg);
    hadError_ = true;
    if (check(TokenKind::Eof) || check(TokenKind::Semicolon) ||
        check(TokenKind::RBrace) || check(TokenKind::RParen) ||
        check(TokenKind::RBracket) || check(TokenKind::Comma)) {
        return "";
    }
    return std::string(advance().text);
}

std::string Parser::parseQualifiedIdentifier(const std::string& msg) {
    auto name = parseIdentifier(msg);
    while (match(TokenKind::ColonColon)) {
        name += "::" + parseIdentifier("expected identifier after '::'");
    }
    return name;
}

bool Parser::match(TokenKind kind) {
    if (check(kind)) { advance(); return true; }
    return false;
}

Token Parser::expect(TokenKind kind, const std::string& msg) {
    if (check(kind)) return advance();
    diag_.report(current_.location, Severity::Error, msg);
    hadError_ = true;
    if (check(TokenKind::Eof) || check(TokenKind::Semicolon) ||
        check(TokenKind::RBrace) || check(TokenKind::RParen) ||
        check(TokenKind::RBracket)) {
        return current_;
    }
    // Try to recover by advancing
    return advance();
}

// Split '>>' in-place into '>' so nested generic lists (e.g. Vec<Vec<int>>) close cleanly.
bool Parser::expectClosingAngle(const std::string& msg) {
    if (check(TokenKind::Gt)) {
        advance();
        return true;
    }
    if (check(TokenKind::GtGt)) {
        current_.kind = TokenKind::Gt;
        current_.text = ">";
        return true;
    }
    diag_.report(current_.location, Severity::Error, msg);
    hadError_ = true;
    return false;
}

void Parser::error(const std::string& msg) {
    diag_.report(current_.location, Severity::Error, msg);
    hadError_ = true;
    throw std::runtime_error("parse error");
}

// Type checking helpers

bool Parser::isTypeNameKind(TokenKind k) const {
    return k == TokenKind::Auto || k == TokenKind::Fn ||
           k == TokenKind::Void || k == TokenKind::Bool ||
           k == TokenKind::Char || k == TokenKind::Byte ||
           k == TokenKind::Short || k == TokenKind::Int ||
           k == TokenKind::Long || k == TokenKind::Unsigned ||
           k == TokenKind::Float || k == TokenKind::Double ||
           k == TokenKind::SizeT || k == TokenKind::PtrdiffT ||
           k == TokenKind::U8 || k == TokenKind::U16 ||
           k == TokenKind::U32 || k == TokenKind::U64 || k == TokenKind::U128 ||
           k == TokenKind::Usize || k == TokenKind::I8 || k == TokenKind::I16 ||
           k == TokenKind::I32 || k == TokenKind::I64 || k == TokenKind::I128 ||
           k == TokenKind::Isize || k == TokenKind::Handle || k == TokenKind::Slab ||
           k == TokenKind::Float4 || k == TokenKind::Float8 ||
           k == TokenKind::Int4 || k == TokenKind::Int8 || k == TokenKind::Int16;
}

void Parser::skipBalancedBraces() {
    if (!check(TokenKind::LBrace)) return;
    int depth = 0;
    do {
        if (check(TokenKind::LBrace)) ++depth;
        else if (check(TokenKind::RBrace)) --depth;
        advance();
    } while (depth > 0 && !check(TokenKind::Eof));
}

bool Parser::isTypeName() {
    auto isIdentTokenKind = [](TokenKind tk) -> bool {
        return tk == TokenKind::Identifier || tk == TokenKind::Min || tk == TokenKind::Max;
    };

    auto isGenericTypeAhead = [this, &isIdentTokenKind](size_t startOffset) -> bool {
        if (lex_.peek(startOffset).kind != TokenKind::Lt) return false;
        int depth = 1;
        size_t idx = startOffset + 1;
        while (depth > 0 && idx < 64) {
            auto tk = lex_.peek(idx).kind;
            if (tk == TokenKind::Eof || tk == TokenKind::Semicolon || tk == TokenKind::LBrace || tk == TokenKind::RBrace) return false;
            if (tk == TokenKind::Plus || tk == TokenKind::Minus || tk == TokenKind::Slash ||
                tk == TokenKind::Percent || tk == TokenKind::EqEq || tk == TokenKind::BangEq ||
                tk == TokenKind::LtEq || tk == TokenKind::GtEq || tk == TokenKind::AmpAmp ||
                tk == TokenKind::PipePipe || tk == TokenKind::Eq || tk == TokenKind::Question) {
                return false;
            }
            if (tk == TokenKind::Lt) depth++;
            else if (tk == TokenKind::Gt) depth--;
            else if (tk == TokenKind::GtGt) depth -= 2;
            idx++;
        }
        if (depth <= 0) {
            // Skip any trailing *, &, [...] after generic args
            while (idx < 64) {
                auto tk = lex_.peek(idx).kind;
                if (tk == TokenKind::Star || tk == TokenKind::Amp) {
                    idx++;
                } else if (tk == TokenKind::LBracket) {
                    int bDepth = 1;
                    idx++;
                    while (bDepth > 0 && idx < 64) {
                        auto bt = lex_.peek(idx).kind;
                        if (bt == TokenKind::Eof || bt == TokenKind::Semicolon) return false;
                        if (bt == TokenKind::LBracket) bDepth++;
                        else if (bt == TokenKind::RBracket) bDepth--;
                        idx++;
                    }
                    if (bDepth != 0) return false;
                } else {
                    break;
                }
            }
            auto after = lex_.peek(idx).kind;
            return isIdentTokenKind(after);
        }
        return false;
    };

    auto k = current_.kind;
    if (k == TokenKind::Star) {
        size_t offset = 0;
        while (lex_.peek(offset).kind == TokenKind::Star) {
            offset++;
        }
        auto nextTok = lex_.peek(offset);
        auto nextK = nextTok.kind;
        if (isTypeNameKind(nextK) || nextK == TokenKind::Const ||
            nextK == TokenKind::Struct || nextK == TokenKind::Class ||
            nextK == TokenKind::Interface || nextK == TokenKind::Enum) {
            return true;
        }
        if (nextK == TokenKind::Identifier) {
            size_t tail = offset + 1;
            bool hasQual = false;
            while (lex_.peek(tail).kind == TokenKind::ColonColon &&
                   lex_.peek(tail + 1).kind == TokenKind::Identifier) {
                hasQual = true;
                tail += 2;
            }
            if (lex_.peek(tail).kind == TokenKind::Lt) {
                return isGenericTypeAhead(tail);
            }
            // Skip postfix *, &, [...] after the pointee type
            while (tail < 64) {
                auto tk = lex_.peek(tail).kind;
                if (tk == TokenKind::Star || tk == TokenKind::Amp) {
                    tail++;
                } else if (tk == TokenKind::LBracket) {
                    int bDepth = 1;
                    tail++;
                    while (bDepth > 0 && tail < 64) {
                        auto bt = lex_.peek(tail).kind;
                        if (bt == TokenKind::Eof || bt == TokenKind::Semicolon) return false;
                        if (bt == TokenKind::LBracket) bDepth++;
                        else if (bt == TokenKind::RBracket) bDepth--;
                        tail++;
                    }
                    if (bDepth != 0) return false;
                } else {
                    break;
                }
            }
            auto after = lex_.peek(tail).kind;
            if (isIdentTokenKind(after)) {
                return true;
            }
            if (knownTypes_.contains(nextTok.text) || hasQual) {
                return after == TokenKind::RParen || after == TokenKind::Comma || after == TokenKind::Semicolon;
            }
        }
        return false;
    }
    if (isTypeNameKind(k) || k == TokenKind::Const || k == TokenKind::Struct ||
        k == TokenKind::Class || k == TokenKind::Interface || k == TokenKind::Enum) {
        return true;
    }
    if (k == TokenKind::Identifier) {
        if ((current_.text == "slab") && lex_.peek(0).kind == TokenKind::LParen) {
            int pDepth = 1;
            size_t idx = 1;
            while (pDepth > 0 && idx < 64) {
                auto tk = lex_.peek(idx).kind;
                if (tk == TokenKind::Eof || tk == TokenKind::Semicolon) return false;
                if (tk == TokenKind::LParen) pDepth++;
                else if (tk == TokenKind::RParen) pDepth--;
                idx++;
            }
            if (pDepth == 0) {
                auto after = lex_.peek(idx).kind;
                return isIdentTokenKind(after) || after == TokenKind::Amp || after == TokenKind::Star || after == TokenKind::LBracket;
            }
            return false;
        }
        if (current_.text == "Task" && lex_.peek(0).kind == TokenKind::Lt) {
            return isGenericTypeAhead(0);
        }

        size_t idx = 0;
        bool hasQual = false;
        while (lex_.peek(idx).kind == TokenKind::ColonColon &&
               lex_.peek(idx + 1).kind == TokenKind::Identifier) {
            hasQual = true;
            idx += 2;
        }

        if (lex_.peek(idx).kind == TokenKind::Lt) {
            return isGenericTypeAhead(idx);
        }

        auto after = lex_.peek(idx).kind;
        if (isIdentTokenKind(after) || after == TokenKind::Amp) {
            return true;
        }
        if (after == TokenKind::Star) {
            auto nextAfter = lex_.peek(idx + 1).kind;
            if (knownTypes_.contains(current_.text) || hasQual ||
                nextAfter == TokenKind::Star || nextAfter == TokenKind::Const ||
                nextAfter == TokenKind::LBracket) {
                return true;
            }
            return false;
        }
        if (after == TokenKind::LBracket) {
            // Treat as a type (e.g. Point[3] pts;) only if balanced [...] (and */&) precedes an identifier.
            size_t kIdx = idx;
            while (kIdx < 64) {
                auto tk = lex_.peek(kIdx).kind;
                if (tk == TokenKind::LBracket) {
                    int bDepth = 1;
                    kIdx++;
                    while (bDepth > 0 && kIdx < 64) {
                        auto bt = lex_.peek(kIdx).kind;
                        if (bt == TokenKind::Eof || bt == TokenKind::Semicolon) return false;
                        if (bt == TokenKind::LBracket) bDepth++;
                        else if (bt == TokenKind::RBracket) bDepth--;
                        kIdx++;
                    }
                    if (bDepth != 0) return false;
                } else if (tk == TokenKind::Star || tk == TokenKind::Amp) {
                    kIdx++;
                } else {
                    break;
                }
            }
            return isIdentTokenKind(lex_.peek(kIdx).kind);
        }
        return false;
    }
    if (k == TokenKind::LParen) {
        int depth = 1;
        size_t idx = 0;
        bool hasComma = false;
        while (depth > 0 && idx < 64) {
            auto tk = lex_.peek(idx).kind;
            if (tk == TokenKind::Eof || tk == TokenKind::Semicolon || tk == TokenKind::LBrace || tk == TokenKind::RBrace) return false;
            if (tk == TokenKind::LParen) depth++;
            else if (tk == TokenKind::RParen) depth--;
            else if (tk == TokenKind::Comma && depth == 1) hasComma = true;
            idx++;
        }
        if (depth == 0) {
            auto after = lex_.peek(idx).kind;
            if (after == TokenKind::Arrow) return true;
            if (hasComma) {
                return isIdentTokenKind(after) || after == TokenKind::Amp || after == TokenKind::Star;
            }
        }
    }
    return false;
}

bool Parser::isGenericCallLookahead() {
    int depth = 1;
    size_t i = 0;
    TokenKind prevKind = TokenKind::Lt;
    auto isTypeTerm = [](TokenKind tk) -> bool {
        return tk == TokenKind::Comma || tk == TokenKind::Gt || tk == TokenKind::GtGt ||
               tk == TokenKind::Star || tk == TokenKind::Amp || tk == TokenKind::LBracket ||
               tk == TokenKind::RParen || tk == TokenKind::Arrow;
    };
    while (true) {
        const auto& tok = lex_.peek(i++);
        auto tk = tok.kind;
        if (tk == TokenKind::Eof || tk == TokenKind::Semicolon ||
            tk == TokenKind::LBrace || tk == TokenKind::RBrace ||
            tk == TokenKind::Eq || tk == TokenKind::Plus ||
            tk == TokenKind::Minus || tk == TokenKind::Slash ||
            tk == TokenKind::Percent || tk == TokenKind::Pipe ||
            tk == TokenKind::Caret || tk == TokenKind::Tilde ||
            tk == TokenKind::Bang || tk == TokenKind::LtLt ||
            tk == TokenKind::AmpAmp || tk == TokenKind::PipePipe ||
            tk == TokenKind::EqEq || tk == TokenKind::BangEq ||
            tk == TokenKind::LtEq || tk == TokenKind::GtEq ||
            tk == TokenKind::PlusPlus || tk == TokenKind::MinusMinus ||
            tk == TokenKind::Question || tk == TokenKind::FatArrow ||
            tk == TokenKind::Dot || tk == TokenKind::DotDot ||
            tk == TokenKind::StringLiteral || tk == TokenKind::CharLiteral ||
            tk == TokenKind::FloatLiteral) {
            return false;
        }
        if (tk == TokenKind::Star) {
            bool prefixStart = (prevKind == TokenKind::Lt || prevKind == TokenKind::Comma ||
                                prevKind == TokenKind::LParen || prevKind == TokenKind::Star ||
                                prevKind == TokenKind::Const);
            auto nextK = lex_.peek(i).kind;
            if (!prefixStart && !isTypeTerm(nextK)) {
                return false;
            }
        } else if (tk == TokenKind::Amp) {
            auto nextK = lex_.peek(i).kind;
            if (!isTypeTerm(nextK)) {
                return false;
            }
        } else if (tk == TokenKind::Lt) {
            depth++;
        } else if (tk == TokenKind::Gt) {
            depth--;
            if (depth == 0) {
                return lex_.peek(i).kind == TokenKind::LParen;
            }
        } else if (tk == TokenKind::GtGt) {
            depth -= 2;
            if (depth == 0) {
                return lex_.peek(i).kind == TokenKind::LParen;
            }
            if (depth < 0) return false;
        }
        prevKind = tk;
        if (i > 48) return false;
    }
}

bool Parser::isCastAhead() {
    if (!check(TokenKind::LParen)) return false;
    size_t idx = 0;
    bool certainType = false;
    bool isKnownNamed = false;
    bool hasQual = false;

    auto peekAt = [&](size_t offset) -> const Token& {
        return lex_.peek(offset);
    };

    auto skipAngle = [&](size_t& cur) -> bool {
        if (peekAt(cur).kind != TokenKind::Lt) return false;
        int depth = 1;
        cur++;
        while (depth > 0 && cur < 64) {
            auto tk = peekAt(cur).kind;
            if (tk == TokenKind::Eof || tk == TokenKind::Semicolon ||
                tk == TokenKind::LBrace || tk == TokenKind::RBrace ||
                tk == TokenKind::EqEq || tk == TokenKind::BangEq ||
                tk == TokenKind::AmpAmp || tk == TokenKind::PipePipe) {
                return false;
            }
            if (tk == TokenKind::Lt) depth++;
            else if (tk == TokenKind::Gt) depth--;
            else if (tk == TokenKind::GtGt) depth -= 2;
            cur++;
        }
        return depth <= 0;
    };

    auto skipBrackets = [&](size_t& cur) -> bool {
        while (peekAt(cur).kind == TokenKind::LBracket) {
            int depth = 1;
            cur++;
            while (depth > 0 && cur < 64) {
                auto tk = peekAt(cur).kind;
                if (tk == TokenKind::Eof || tk == TokenKind::Semicolon) return false;
                if (tk == TokenKind::LBracket) depth++;
                else if (tk == TokenKind::RBracket) depth--;
                cur++;
            }
            if (depth != 0) return false;
            certainType = true;
        }
        return true;
    };

    if (peekAt(idx).kind == TokenKind::Const) {
        idx++;
        certainType = true;
    }
    while (peekAt(idx).kind == TokenKind::Star) {
        idx++;
        certainType = true;
        if (peekAt(idx).kind == TokenKind::Const) idx++;
    }

    auto baseK = peekAt(idx).kind;
    if (baseK == TokenKind::Fn) {
        idx++;
        if (peekAt(idx).kind != TokenKind::LParen) return false;
        int pDepth = 1;
        idx++;
        while (pDepth > 0 && idx < 64) {
            auto tk = peekAt(idx).kind;
            if (tk == TokenKind::Eof || tk == TokenKind::Semicolon) return false;
            if (tk == TokenKind::LParen) pDepth++;
            else if (tk == TokenKind::RParen) pDepth--;
            idx++;
        }
        if (pDepth != 0 || peekAt(idx).kind != TokenKind::Arrow) return false;
        idx++; // skip ->
        // Skip return type up to RParen
        int angleD = 0, parenD = 0, brackD = 0;
        while (idx < 64) {
            auto tk = peekAt(idx).kind;
            if (tk == TokenKind::Eof || tk == TokenKind::Semicolon || tk == TokenKind::FatArrow) return false;
            if (tk == TokenKind::RParen && parenD == 0 && angleD == 0 && brackD == 0) break;
            if (tk == TokenKind::LParen) parenD++;
            else if (tk == TokenKind::RParen) parenD--;
            else if (tk == TokenKind::LBracket) brackD++;
            else if (tk == TokenKind::RBracket) brackD--;
            else if (tk == TokenKind::Lt) angleD++;
            else if (tk == TokenKind::Gt && angleD > 0) angleD--;
            else if (tk == TokenKind::GtGt && angleD >= 2) angleD -= 2;
            idx++;
        }
        certainType = true;
    } else if (baseK == TokenKind::Unsigned) {
        idx++;
        auto sub = peekAt(idx).kind;
        if (sub == TokenKind::Short || sub == TokenKind::Int || sub == TokenKind::Long || sub == TokenKind::Char) {
            idx++;
        }
        certainType = true;
    } else if (baseK == TokenKind::Handle || baseK == TokenKind::Slab) {
        idx++;
        if (peekAt(idx).kind != TokenKind::Lt) return false;
        if (!skipAngle(idx)) return false;
        certainType = true;
    } else if (isTypeNameKind(baseK)) {
        idx++;
        certainType = true;
    } else if (baseK == TokenKind::Struct || baseK == TokenKind::Class ||
               baseK == TokenKind::Interface || baseK == TokenKind::Enum) {
        idx++;
        if (peekAt(idx).kind != TokenKind::Identifier) return false;
        idx++;
        while (peekAt(idx).kind == TokenKind::ColonColon && peekAt(idx + 1).kind == TokenKind::Identifier) {
            idx += 2;
        }
        if (peekAt(idx).kind == TokenKind::Lt) {
            if (!skipAngle(idx)) return false;
        }
        certainType = true;
    } else if (baseK == TokenKind::LParen) {
        // Tuple or fn type inside cast: ((int, int))x
        int pDepth = 1;
        bool hasComma = false;
        idx++;
        while (pDepth > 0 && idx < 64) {
            auto tk = peekAt(idx).kind;
            if (tk == TokenKind::Eof || tk == TokenKind::Semicolon) return false;
            if (tk == TokenKind::LParen) pDepth++;
            else if (tk == TokenKind::RParen) pDepth--;
            else if (tk == TokenKind::Comma && pDepth == 1) hasComma = true;
            idx++;
        }
        if (pDepth != 0) return false;
        if (peekAt(idx).kind == TokenKind::Arrow) {
            idx++;
            while (idx < 64 && peekAt(idx).kind != TokenKind::RParen && peekAt(idx).kind != TokenKind::Eof) {
                idx++;
            }
            certainType = true;
        } else if (hasComma) {
            certainType = true;
        } else {
            return false;
        }
    } else if (baseK == TokenKind::Identifier) {
        if (knownTypes_.contains(peekAt(idx).text)) {
            isKnownNamed = true;
        }
        idx++;
        while (peekAt(idx).kind == TokenKind::ColonColon && peekAt(idx + 1).kind == TokenKind::Identifier) {
            hasQual = true;
            idx += 2;
        }
        if (peekAt(idx).kind == TokenKind::Lt) {
            if (!skipAngle(idx)) return false;
            certainType = true;
        }
    } else {
        return false;
    }

    // Postfix *, &, [...]
    while (idx < 64) {
        auto tk = peekAt(idx).kind;
        if (tk == TokenKind::Star || tk == TokenKind::Amp) {
            idx++;
            certainType = true;
        } else if (tk == TokenKind::LBracket) {
            if (!skipBrackets(idx)) return false;
        } else {
            break;
        }
    }

    if (peekAt(idx).kind != TokenKind::RParen) {
        return false;
    }

    auto after = peekAt(idx + 1).kind;
    if (after == TokenKind::LBrace) {
        return certainType || isKnownNamed || hasQual; // Compound literal (Type){ ... }
    }

    bool isUnambigOperand = (
        after == TokenKind::IntLiteral || after == TokenKind::FloatLiteral ||
        after == TokenKind::StringLiteral || after == TokenKind::CharLiteral ||
        after == TokenKind::True || after == TokenKind::False ||
        after == TokenKind::Null || after == TokenKind::This ||
        after == TokenKind::Identifier || after == TokenKind::Tilde ||
        after == TokenKind::Bang ||
        after == TokenKind::Await ||
        after == TokenKind::Match || after == TokenKind::Float4 ||
        after == TokenKind::Float8 || after == TokenKind::Int4 ||
        after == TokenKind::Int8 || after == TokenKind::Int16 ||
        after == TokenKind::Min || after == TokenKind::Max ||
        after == TokenKind::Slab || after == TokenKind::Handle
    );

    if (after == TokenKind::PlusPlus || after == TokenKind::MinusMinus) {
        auto afterInc = peekAt(idx + 2).kind;
        bool startsLValue = (afterInc == TokenKind::Identifier || afterInc == TokenKind::LParen ||
                             afterInc == TokenKind::Star || afterInc == TokenKind::PlusPlus ||
                             afterInc == TokenKind::MinusMinus);
        return startsLValue && (certainType || isKnownNamed || hasQual);
    }

    if (after == TokenKind::LParen) {
        return certainType || isKnownNamed;
    }
    if (isUnambigOperand) {
        return true;
    }
    if (after == TokenKind::Minus || after == TokenKind::Star || after == TokenKind::Amp) {
        return certainType;
    }
    return false;
}

// Type parsing

const TypeNode* Parser::lookupTypedef(std::string_view name) const {
    for (auto it = typedefScopes_.rbegin(); it != typedefScopes_.rend(); ++it) {
        auto found = it->find(name);
        if (found != it->end()) return found->second.get();
    }
    return nullptr;
}

void Parser::parseTypedef(bool isBlockLocal) {
    auto loc = current_.location;
    expect(TokenKind::Typedef, "expected 'typedef'");
    auto aliased = parseType();
    auto name = parseIdentifier("expected alias name after type in typedef");
    expect(TokenKind::Semicolon, "expected ';' after typedef declaration");
    if (!typedefScopes_.empty()) {
        typedefScopes_.back()[name] = std::shared_ptr<ast::TypeNode>(std::move(aliased));
    }
    knownTypes_.insert(name);
    (void)isBlockLocal;
    (void)loc;
}

TypePtr Parser::parseType() {
    if (++typeDepth_ > MAX_TYPE_DEPTH) {
        --typeDepth_;
        diag_.report(current_.location, Severity::Error,
                     "type nesting depth exceeds maximum supported limit of " +
                     std::to_string(MAX_TYPE_DEPTH));
        hadError_ = true;
        throw std::runtime_error("parse error");
    }
    struct TypeDepthScope {
        int& d;
        ~TypeDepthScope() { --d; }
    } typeScope{typeDepth_};

    auto loc = current_.location;
    bool isConst = match(TokenKind::Const);

    if (match(TokenKind::Star)) {
        bool pointeeConst = match(TokenKind::Const);
        auto pointee = parseType();
        return std::make_unique<ReferenceTypeNode>(std::move(pointee), isConst || pointeeConst, loc, /*isPtr=*/true);
    }

    TypePtr baseType;

    // Map keywords to PrimitiveKind
    auto mapPrimitive = [](TokenKind k) -> std::optional<PrimitiveKind> {
        switch (k) {
            case TokenKind::Void:     return PrimitiveKind::Void;
            case TokenKind::Bool:     return PrimitiveKind::Bool;
            case TokenKind::Char:     return PrimitiveKind::Char;
            case TokenKind::Byte:     return PrimitiveKind::Byte;
            case TokenKind::Short:    return PrimitiveKind::Short;
            case TokenKind::Int:      return PrimitiveKind::Int;
            case TokenKind::Long:     return PrimitiveKind::Long;
            case TokenKind::Float:    return PrimitiveKind::Float;
            case TokenKind::Double:   return PrimitiveKind::Double;
            case TokenKind::SizeT:    return PrimitiveKind::SizeT;
            case TokenKind::PtrdiffT: return PrimitiveKind::PtrdiffT;
            case TokenKind::U8:       return PrimitiveKind::U8;
            case TokenKind::U16:      return PrimitiveKind::U16;
            case TokenKind::U32:      return PrimitiveKind::U32;
            case TokenKind::U64:      return PrimitiveKind::U64;
            case TokenKind::U128:     return PrimitiveKind::U128;
            case TokenKind::Usize:    return PrimitiveKind::Usize;
            case TokenKind::I8:       return PrimitiveKind::I8;
            case TokenKind::I16:      return PrimitiveKind::I16;
            case TokenKind::I32:      return PrimitiveKind::I32;
            case TokenKind::I64:      return PrimitiveKind::I64;
            case TokenKind::I128:     return PrimitiveKind::I128;
            case TokenKind::Isize:    return PrimitiveKind::Isize;
            case TokenKind::Float4:   return PrimitiveKind::Float4;
            case TokenKind::Float8:   return PrimitiveKind::Float8;
            case TokenKind::Int4:     return PrimitiveKind::Int4;
            case TokenKind::Int8:     return PrimitiveKind::Int8;
            case TokenKind::Int16:    return PrimitiveKind::Int16;
            default: return std::nullopt;
        }
    };

    // Handle 'auto'
    if (match(TokenKind::Auto)) {
        baseType = std::make_unique<AutoTypeNode>(loc, isConst);
    }
    // Handle function type: fn(T1, T2, ...) -> Ret
    else if (match(TokenKind::Fn)) {
        expect(TokenKind::LParen, "expected '(' after 'fn'");
        std::vector<TypePtr> params;
        bool isVariadic = false;
        if (!check(TokenKind::RParen)) {
            do {
                if (match(TokenKind::Ellipsis)) {
                    isVariadic = true;
                    break;
                }
                params.push_back(parseType());
            } while (match(TokenKind::Comma));
        }
        expect(TokenKind::RParen, "expected ')' after fn parameter types");
        expect(TokenKind::Arrow, "expected '->' in fn type");
        auto retType = parseType();
        auto fnTy = std::make_unique<FunctionTypeNode>(std::move(params), std::move(retType), loc);
        fnTy->isVariadic = isVariadic;
        baseType = std::move(fnTy);
    }
    // Handle 'unsigned' prefix
    else if (check(TokenKind::Unsigned)) {
        advance();
        if (check(TokenKind::Short)) { advance(); baseType = std::make_unique<PrimitiveTypeNode>(PrimitiveKind::UnsignedShort, loc); }
        else if (check(TokenKind::Int))   { advance(); baseType = std::make_unique<PrimitiveTypeNode>(PrimitiveKind::UnsignedInt, loc); }
        else if (check(TokenKind::Long))  { advance(); baseType = std::make_unique<PrimitiveTypeNode>(PrimitiveKind::UnsignedLong, loc); }
        else if (check(TokenKind::Char))  { advance(); baseType = std::make_unique<PrimitiveTypeNode>(PrimitiveKind::UnsignedChar, loc); }
        // bare "unsigned" means unsigned int
        else baseType = std::make_unique<PrimitiveTypeNode>(PrimitiveKind::UnsignedInt, loc);
    }
    // Primitive types
    else if (auto pk = mapPrimitive(current_.kind); pk.has_value()) {
        advance();
        baseType = std::make_unique<PrimitiveTypeNode>(*pk, loc);
    }
    // Handle 'Handle<T>'
    else if (check(TokenKind::Handle) || (check(TokenKind::Identifier) && current_.text == "Handle" && lex_.peek().kind == TokenKind::Lt)) {
        advance();
        expect(TokenKind::Lt, "expected '<' after Handle");
        auto inner = parseType();
        expectClosingAngle("expected '>' after Handle type argument");
        baseType = std::make_unique<HandleTypeNode>(std::move(inner), loc);
    }
    // Handle 'Task<T>'
    else if (check(TokenKind::Identifier) && current_.text == "Task" && lex_.peek().kind == TokenKind::Lt) {
        advance();
        expect(TokenKind::Lt, "expected '<' after Task");
        auto inner = parseType();
        expectClosingAngle("expected '>' after Task type argument");
        baseType = std::make_unique<TaskTypeNode>(std::move(inner), loc);
    }
    // Handle 'Slab<T>' or 'slab(T, capacity)'
    else if (check(TokenKind::Slab) || (check(TokenKind::Identifier) && (current_.text == "Slab" || current_.text == "slab") && (lex_.peek().kind == TokenKind::Lt || lex_.peek().kind == TokenKind::LParen))) {
        advance();
        if (match(TokenKind::Lt)) {
            auto elem = parseType();
            expectClosingAngle("expected '>' after Slab element type");
            baseType = std::make_unique<SlabTypeNode>(std::move(elem), nullptr, loc);
        } else if (match(TokenKind::LParen)) {
            auto elem = parseType();
            ExprPtr cap = nullptr;
            if (match(TokenKind::Comma)) {
                cap = parseExpr();
            }
            expect(TokenKind::RParen, "expected ')' after slab parameters");
            baseType = std::make_unique<SlabTypeNode>(std::move(elem), std::move(cap), loc);
        } else {
            diag_.report(loc, Severity::Error, "expected '<' or '(' after Slab");
            baseType = std::make_unique<PrimitiveTypeNode>(PrimitiveKind::Int, loc);
        }
    }
    // Handle 'struct', 'class', 'interface', 'enum' prefixes e.g. "struct Vec2", "enum Color"
    else if (check(TokenKind::Struct) || check(TokenKind::Class) || check(TokenKind::Interface) || check(TokenKind::Enum)) {
        advance();
        auto name = parseQualifiedIdentifier("expected type name");
        knownTypes_.insert(name);
        std::vector<TypePtr> typeArgs;
        if (match(TokenKind::Lt)) {
            while (!check(TokenKind::Gt) && !check(TokenKind::GtGt) && !check(TokenKind::Eof)) {
                typeArgs.push_back(parseType());
                if (!match(TokenKind::Comma)) break;
            }
            expectClosingAngle("expected '>' after type arguments");
        }
        baseType = std::make_unique<NamedTypeNode>(std::move(name), std::move(typeArgs), loc);
    }
    // Handle tuple type: (T1, T2, ...)
    else if (match(TokenKind::LParen)) {
        std::vector<TypePtr> elements;
        bool hasComma = false;
        if (!check(TokenKind::RParen)) {
            elements.push_back(parseType());
            while (match(TokenKind::Comma)) {
                hasComma = true;
                if (check(TokenKind::RParen)) break;
                elements.push_back(parseType());
            }
        }
        expect(TokenKind::RParen, "expected ')' after tuple type");
        if (match(TokenKind::Arrow)) {
            auto retType = parseType();
            baseType = std::make_unique<FunctionTypeNode>(std::move(elements), std::move(retType), loc);
        } else if (elements.size() == 1 && !hasComma) {
            baseType = std::move(elements[0]);
        } else {
            baseType = std::make_unique<TupleTypeNode>(std::move(elements), loc);
        }
    }
    // Named type (struct/class names, Option<T>, etc.)
    else if (check(TokenKind::Identifier)) {
        auto name = parseQualifiedIdentifier("expected type name");
        std::vector<TypePtr> typeArgs;
        if (match(TokenKind::Lt)) {
            while (!check(TokenKind::Gt) && !check(TokenKind::GtGt) && !check(TokenKind::Eof)) {
                typeArgs.push_back(parseType());
                if (!match(TokenKind::Comma)) break;
            }
            expectClosingAngle("expected '>' after type arguments");
        }
        if (typeArgs.empty()) {
            if (const TypeNode* td = lookupTypedef(name)) {
                baseType = cloneTypeNode(td);
                if (baseType) baseType->loc = loc;
            }
        }
        if (!baseType) {
            baseType = std::make_unique<NamedTypeNode>(std::move(name), std::move(typeArgs), loc);
        }
    } else {
        diag_.report(loc, Severity::Error, "expected type name");
        hadError_ = true;
        baseType = std::make_unique<PrimitiveTypeNode>(PrimitiveKind::Int, loc); // recovery
    }

    // Postfix array [], [N], reference &, and pointer * modifiers in any order (e.g. int*[], int[2][3])
    while (true) {
        if (check(TokenKind::LBracket)) {
            std::vector<ExprPtr> typeDims;
            while (match(TokenKind::LBracket)) {
                ExprPtr sz = nullptr;
                if (!check(TokenKind::RBracket)) {
                    sz = parseExpr();
                }
                expect(TokenKind::RBracket, "expected ']' in array type");
                typeDims.push_back(std::move(sz));
            }
            for (size_t k = typeDims.size(); k-- > 0;) {
                baseType = std::make_unique<ArrayTypeNode>(std::move(baseType), std::move(typeDims[k]), loc, isConst);
            }
        } else if (match(TokenKind::Amp)) {
            baseType = std::make_unique<ReferenceTypeNode>(std::move(baseType), isConst, loc, /*isPtr=*/false);
        } else if (match(TokenKind::Star)) {
            baseType = std::make_unique<ReferenceTypeNode>(std::move(baseType), isConst, loc, /*isPtr=*/true);
        } else {
            break;
        }
    }

    return baseType;
}

// Program and declarations

ast::ImportDecl Parser::parseImport() {
    auto loc = current_.location;
    expect(TokenKind::Import, "expected 'import'");

    std::string modulePath = parseIdentifier("expected module path");
    std::string lastComponent = modulePath;

    while (match(TokenKind::Dot)) {
        auto comp = parseIdentifier("expected module path component after '.'");
        modulePath += "." + comp;
        lastComponent = comp;
    }

    std::string alias = lastComponent;
    if (match(TokenKind::As)) {
        alias = parseIdentifier("expected alias after 'as'");
    }

    expect(TokenKind::Semicolon, "expected ';' after import declaration");
    return ast::ImportDecl{
        .modulePath = std::move(modulePath),
        .alias = std::move(alias),
        .loc = loc
    };
}

std::shared_ptr<ast::CfgExpr> Parser::parseCfgExpr() {
    expect(TokenKind::LParen, "expected '(' after '@cfg'");
    auto expr = parseCfgItem();
    expect(TokenKind::RParen, "expected ')' after '@cfg' expression");
    return expr;
}

std::shared_ptr<ast::CfgExpr> Parser::parseCfgItem(int depth) {
    if (depth > MAX_CFG_DEPTH) {
        error("'@cfg' expression nesting depth exceeds maximum supported limit of " +
              std::to_string(MAX_CFG_DEPTH));
    }
    auto loc = current_.location;
    auto name = parseIdentifier("expected predicate name or combinator in '@cfg'");
    if (name == "all" || name == "any") {
        ast::CfgOp op = (name == "all") ? ast::CfgOp::All : ast::CfgOp::Any;
        expect(TokenKind::LParen, "expected '(' after '" + name + "'");
        std::vector<std::shared_ptr<ast::CfgExpr>> children;
        if (!check(TokenKind::RParen)) {
            while (true) {
                children.push_back(parseCfgItem(depth + 1));
                if (match(TokenKind::Comma)) {
                    if (check(TokenKind::RParen)) break;
                    continue;
                }
                break;
            }
        }
        expect(TokenKind::RParen, "expected ')' after '" + name + "(...)'");
        return std::make_shared<ast::CfgExpr>(op, "", std::move(children), loc);
    } else if (name == "not") {
        expect(TokenKind::LParen, "expected '(' after 'not'");
        auto child = parseCfgItem(depth + 1);
        expect(TokenKind::RParen, "expected ')' after 'not(...)'");
        std::vector<std::shared_ptr<ast::CfgExpr>> children;
        if (child) children.push_back(std::move(child));
        return std::make_shared<ast::CfgExpr>(ast::CfgOp::Not, "", std::move(children), loc);
    } else if (name == "target_os") {
        expect(TokenKind::Eq, "expected '=' after 'target_os'");
        std::string val;
        if (check(TokenKind::StringLiteral)) {
            val = current_.stringValue();
            advance();
        } else {
            val = parseIdentifier("expected OS name string or identifier");
        }
        return std::make_shared<ast::CfgExpr>(ast::CfgOp::TargetOS, std::move(val), std::vector<std::shared_ptr<ast::CfgExpr>>{}, loc);
    } else if (name == "target_arch") {
        expect(TokenKind::Eq, "expected '=' after 'target_arch'");
        std::string val;
        if (check(TokenKind::StringLiteral)) {
            val = current_.stringValue();
            advance();
        } else {
            val = parseIdentifier("expected architecture name string or identifier");
        }
        return std::make_shared<ast::CfgExpr>(ast::CfgOp::TargetArch, std::move(val), std::vector<std::shared_ptr<ast::CfgExpr>>{}, loc);
    } else {
        diag_.report(loc, Severity::Error, "unknown @cfg predicate or combinator '" + name + "'");
        return nullptr;
    }
}

Program Parser::parseProgram() {
    Program prog;
    std::shared_ptr<ast::CfgExpr> pendingCfg = nullptr;

    auto combineCfg = [](std::shared_ptr<ast::CfgExpr> a, std::shared_ptr<ast::CfgExpr> b) -> std::shared_ptr<ast::CfgExpr> {
        if (!a) return b;
        if (!b) return a;
        return std::make_shared<ast::CfgExpr>(ast::CfgOp::All, "", std::vector<std::shared_ptr<ast::CfgExpr>>{a, b}, b->loc);
    };

    auto parseExternDeclOrBlock = [&](std::shared_ptr<ast::CfgExpr> outerCfg, bool defaultUnsafe = false) {
        advance(); // consume 'extern'
        std::string linkage = "C";
        if (check(TokenKind::StringLiteral)) {
            linkage = current_.stringValue();
            advance();
        }
        if (match(TokenKind::LBrace)) {
            while (!check(TokenKind::RBrace) && !check(TokenKind::Eof)) {
                auto iterOff = current_.location.offset;
                if (auto d = parseTopDecl(/*defaultExtern=*/true, linkage, outerCfg, defaultUnsafe)) {
                    if (!d->cfg || d->cfg->evaluate(targetTriple_)) {
                        prog.decls.push_back(std::move(d));
                    }
                } else if (!check(TokenKind::Eof) && !check(TokenKind::RBrace) &&
                           current_.location.offset == iterOff) {
                    advance();
                }
            }
            expect(TokenKind::RBrace, "expected '}' after extern block");
        } else {
            if (auto d = parseTopDecl(/*defaultExtern=*/true, linkage, outerCfg, defaultUnsafe)) {
                if (!d->cfg || d->cfg->evaluate(targetTriple_)) {
                    prog.decls.push_back(std::move(d));
                }
            }
        }
    };

    // Leading imports (may carry @cfg attributes)
    while (true) {
        if (check(TokenKind::Import)) {
            try {
                prog.imports.push_back(parseImport());
            } catch (const std::runtime_error&) {
                while (!check(TokenKind::Eof) && !check(TokenKind::Semicolon)) {
                    advance();
                }
                if (check(TokenKind::Semicolon)) advance();
            }
        } else if (check(TokenKind::At) && lex_.peek().kind == TokenKind::Identifier && lex_.peek().text == "cfg") {
            try {
                advance(); // eat '@'
                advance(); // eat 'cfg'
                auto cfg = parseCfgExpr();
                if (check(TokenKind::Import)) {
                    auto imp = parseImport();
                    imp.cfg = cfg;
                    if (!cfg || cfg->evaluate(targetTriple_)) {
                        prog.imports.push_back(std::move(imp));
                    }
                } else {
                    // Not followed by import -> pass cfg to the declarations loop
                    pendingCfg = combineCfg(pendingCfg, cfg);
                    break;
                }
            } catch (const std::runtime_error&) {
                while (!check(TokenKind::Eof) && !check(TokenKind::Semicolon) && !check(TokenKind::RBrace)) {
                    advance();
                }
                if (check(TokenKind::Semicolon) || check(TokenKind::RBrace)) advance();
            }
        } else {
            break;
        }
    }

    // Top-level declarations (iterOff guards ensure forward progress on recovery)
    while (!check(TokenKind::Eof)) {
        auto iterOff = current_.location.offset;
        try {
            if (check(TokenKind::Import)) {
                diag_.report(current_.location, Severity::Error,
                             "import declarations must appear at the beginning of the file before ordinary declarations");
                hadError_ = true;
                pendingCfg.reset();
                advance();
                continue;
            }
            if (check(TokenKind::At) && lex_.peek().kind == TokenKind::Identifier && lex_.peek().text == "cfg") {
                advance(); // eat '@'
                advance(); // eat 'cfg'
                auto cfg = parseCfgExpr();
                pendingCfg = combineCfg(pendingCfg, cfg);
                continue;
            }
            if (check(TokenKind::Unsafe) && lex_.peek().kind == TokenKind::Extern) {
                advance(); // eat 'unsafe'
                auto outerCfg = std::move(pendingCfg);
                pendingCfg.reset();
                parseExternDeclOrBlock(outerCfg, /*defaultUnsafe=*/true);
                if (!check(TokenKind::Eof) && current_.location.offset == iterOff) {
                    advance();
                }
                continue;
            }
            if (check(TokenKind::Extern)) {
                auto outerCfg = std::move(pendingCfg);
                pendingCfg.reset();
                parseExternDeclOrBlock(outerCfg);
                if (!check(TokenKind::Eof) && current_.location.offset == iterOff) {
                    advance();
                }
                continue;
            }
            auto outerCfg = std::move(pendingCfg);
            pendingCfg.reset();
            if (auto d = parseTopDecl(false, "", outerCfg)) {
                if (!d->cfg || d->cfg->evaluate(targetTriple_)) {
                    prog.decls.push_back(std::move(d));
                }
            }
            if (!check(TokenKind::Eof) && current_.location.offset == iterOff) {
                advance();
            }
        } catch (const std::runtime_error&) {
            pendingCfg.reset();
            // Skip to next semicolon or brace for recovery, or next top-level declaration keyword
            while (!check(TokenKind::Eof) && !check(TokenKind::Semicolon) &&
                   !check(TokenKind::RBrace)) {
                if (isTypeName() || check(TokenKind::Struct) ||
                    check(TokenKind::Class) || check(TokenKind::Enum) ||
                    check(TokenKind::Trait) || check(TokenKind::Impl) ||
                    check(TokenKind::Import) || check(TokenKind::Extern) ||
                    check(TokenKind::Unsafe) || check(TokenKind::At)) {
                    break;
                }
                advance();
            }
            if (check(TokenKind::Semicolon) || check(TokenKind::RBrace)) advance();
            if (!check(TokenKind::Eof) && current_.location.offset == iterOff) {
                advance();
            }
        }
    }
    return prog;
}

DeclPtr Parser::parseTopDecl(bool defaultExtern, const std::string& defaultLinkage, std::shared_ptr<ast::CfgExpr> initialCfg, bool defaultUnsafe) {
    auto loc = current_.location;
    bool isPublic = false;
    bool isNoInline = false;
    bool isAlwaysInline = false;
    bool isExtern = defaultExtern;
    std::string linkage = defaultLinkage;
    bool isExported = false;
    bool isAsync = false;
    bool isStatic = false;
    bool isUnsafe = defaultUnsafe;
    LayoutDirective layout = LayoutDirective::Default;
    std::shared_ptr<ast::CfgExpr> cfg = std::move(initialCfg);

    while (true) {
        if (!isPublic && match(TokenKind::Public)) {
            isPublic = true;
            continue;
        }
        if (!isStatic && match(TokenKind::Static)) {
            isStatic = true;
            continue;
        }
        if (!isAsync && match(TokenKind::Async)) {
            isAsync = true;
            continue;
        }
        if (!isUnsafe && match(TokenKind::Unsafe)) {
            isUnsafe = true;
            continue;
        }
        if (match(TokenKind::Extern)) {
            isExtern = true;
            if (check(TokenKind::StringLiteral)) {
                linkage = current_.stringValue();
                advance();
            } else if (linkage.empty()) {
                linkage = "C";
            }
            continue;
        }
        if (check(TokenKind::At)) {
            auto atLoc = current_.location;
            advance();
            auto attr = parseIdentifier("expected attribute name after '@'");
            if (attr == "cfg") {
                auto newCfg = parseCfgExpr();
                if (cfg && newCfg) {
                    cfg = std::make_shared<ast::CfgExpr>(ast::CfgOp::All, "", std::vector<std::shared_ptr<ast::CfgExpr>>{cfg, newCfg}, atLoc);
                } else if (newCfg) {
                    cfg = std::move(newCfg);
                }
            } else if (attr == "noinline") {
                isNoInline = true;
            } else if (attr == "inline" || attr == "always_inline") {
                isAlwaysInline = true;
            } else if (attr == "export") {
                isExported = true;
                if (linkage.empty()) linkage = "C";
            } else if (attr == "c_layout") {
                layout = LayoutDirective::CLayout;
            } else if (attr == "layout") {
                expect(TokenKind::LParen, "expected '(' after '@layout'");
                auto kind = parseIdentifier("expected layout kind ('point', 'scan', 'grouped')");
                expect(TokenKind::RParen, "expected ')' after layout kind");
                if (kind == "point") layout = LayoutDirective::Point;
                else if (kind == "scan" || kind == "soa") layout = LayoutDirective::Scan;
                else if (kind == "grouped") layout = LayoutDirective::Grouped;
                else diag_.report(atLoc, Severity::Error, "unknown layout kind '" + kind + "'");
            } else {
                diag_.report(atLoc, Severity::Error, "unknown top-level attribute '@" + attr + "'");
            }
            continue;
        }
        break;
    }

    auto attachCfg = [&](DeclPtr d) -> DeclPtr {
        if (d && cfg) {
            d->cfg = cfg;
        }
        return d;
    };

    if (check(TokenKind::Typedef)) {
        parseTypedef(false);
        return nullptr;
    }
    if (check(TokenKind::Struct)) {
        return attachCfg(parseStructOrClassDecl(layout, loc, /*isClass=*/false, /*isInterface=*/false, isPublic));
    }
    if (check(TokenKind::Class)) {
        return attachCfg(parseStructOrClassDecl(layout, loc, /*isClass=*/true, /*isInterface=*/false, isPublic));
    }
    if (check(TokenKind::Interface)) {
        return attachCfg(parseStructOrClassDecl(layout, loc, /*isClass=*/false, /*isInterface=*/true, isPublic));
    }
    if (check(TokenKind::Enum)) {
        return attachCfg(parseEnumDecl(isPublic));
    }
    if (check(TokenKind::Trait)) {
        return attachCfg(parseTraitDecl(isPublic));
    }
    if (check(TokenKind::Impl)) {
        return attachCfg(parseImplDecl());
    }

    if (layout != LayoutDirective::Default) {
        diag_.report(loc, Severity::Error, "layout attributes may only be applied to struct or class declarations");
    }

    bool isConst = false;

    if (check(TokenKind::Const)) {
        isConst = true;
        advance();
    }

    auto type = parseType();
    auto nameLoc = current_.location;
    auto name = parseIdentifier("expected declaration name");

    std::vector<std::string> typeParams;
    std::vector<std::pair<std::string, std::string>> traitBounds;
    if (match(TokenKind::Lt)) {
        while (!check(TokenKind::Gt) && !check(TokenKind::GtGt) && !check(TokenKind::Eof)) {
            auto pName = parseIdentifier("expected type parameter name");
            typeParams.push_back(pName);
            if (match(TokenKind::Colon)) {
                auto bName = parseIdentifier("expected trait bound name");
                traitBounds.push_back({pName, bName});
            }
            if (!match(TokenKind::Comma)) break;
        }
        expectClosingAngle("expected '>' after function type parameters");
    }

    // Function declaration
    if (check(TokenKind::LParen)) {
        if (isStatic && (isExported || isExtern)) {
            diag_.report(loc, Severity::Error, "'static' cannot be combined with '@export' or 'extern'");
            hadError_ = true;
        }
        auto fn = parseFunctionDecl(std::move(type), name, loc, isConst, isPublic, isNoInline, isAlwaysInline, std::move(typeParams), std::move(traitBounds), isExtern, linkage, isExported, isAsync);
        if (fn) {
            fn->nameLoc = nameLoc;
            if (fn->kind == DeclKind::Function) {
                auto& fDecl = static_cast<FunctionDecl&>(*fn);
                fDecl.isStatic = isStatic;
                fDecl.isUnsafe = isUnsafe;
            }
        }
        return attachCfg(std::move(fn));
    }

    if (isUnsafe) {
        diag_.report(loc, Severity::Error, "'unsafe' qualifier is only valid on function or method declarations and blocks");
        hadError_ = true;
    }

    bool isArray = false;
    ExprPtr arraySize;
    if (type->kind == TypeNodeKind::Array) {
        auto at = static_cast<ArrayTypeNode*>(type.get());
        isArray = true;
        arraySize = std::move(at->sizeExpr);
        if (at->isConst) isConst = true;
        type = std::move(at->elementType);
    }

    std::vector<ExprPtr> gDims;
    while (check(TokenKind::LBracket)) {
        advance();
        ExprPtr sz = nullptr;
        if (!check(TokenKind::RBracket)) {
            sz = parseExpr();
        }
        expect(TokenKind::RBracket, "expected ']'");
        gDims.push_back(std::move(sz));
    }
    if (!gDims.empty()) {
        isArray = true;
        arraySize = std::move(gDims[0]);
        for (size_t k = gDims.size() - 1; k >= 1; --k) {
            type = std::make_unique<ArrayTypeNode>(std::move(type), std::move(gDims[k]), loc, isConst);
        }
    }

    // Global const
    if (isConst) {
        if (isArray) {
            type = std::make_unique<ArrayTypeNode>(std::move(type), std::move(arraySize), loc, isConst);
        }
        expect(TokenKind::Eq, "expected '=' in const declaration");
        auto value = parseExpr();
        expect(TokenKind::Semicolon, "expected ';' after const declaration");
        auto cd = std::make_unique<ConstDecl>(std::move(type), std::move(name),
                                              std::move(value), loc, isPublic);
        cd->nameLoc = nameLoc;
        cd->endLoc = lastTokenLoc_;
        return attachCfg(std::move(cd));
    }

    // Global variable
    ExprPtr init;
    if (match(TokenKind::Eq)) {
        if (isExtern) {
            diag_.report(current_.location, Severity::Error,
                         "extern global variable '" + name + "' cannot have an initializer");
            hadError_ = true;
        }
        init = parseExpr();
    }
    expect(TokenKind::Semicolon, "expected ';' after variable declaration");
    auto gv = std::make_unique<GlobalVarDecl>(std::move(type), std::move(name),
                                              std::move(init), isConst, isArray,
                                              std::move(arraySize), loc, isPublic);
    gv->isExtern = isExtern;
    gv->isStatic = isStatic;
    gv->linkage = linkage;
    gv->nameLoc = nameLoc;
    gv->endLoc = lastTokenLoc_;
    return attachCfg(std::move(gv));
}

DeclPtr Parser::parseStructOrClassDecl(LayoutDirective layout, SourceLocation loc, bool isClass, bool isInterface, bool isPublic) {
    if (isInterface) {
        expect(TokenKind::Interface, "expected 'interface'");
    } else if (isClass) {
        expect(TokenKind::Class, "expected 'class'");
    } else {
        expect(TokenKind::Struct, "expected 'struct'");
    }

    auto nameLoc = current_.location;
    auto name = parseIdentifier("expected name");
    knownTypes_.insert(name);

    KnownTypesGuard structTpGuard(knownTypes_);
    std::vector<std::string> typeParams;
    std::vector<std::pair<std::string, std::string>> traitBounds;
    if (match(TokenKind::Lt)) {
        while (!check(TokenKind::Gt) && !check(TokenKind::GtGt) && !check(TokenKind::Eof)) {
            auto pName = parseIdentifier("expected type parameter name");
            typeParams.push_back(pName);
            structTpGuard.add(pName);
            if (match(TokenKind::Colon)) {
                auto bName = parseIdentifier("expected trait bound name");
                traitBounds.push_back({pName, bName});
            }
            if (!match(TokenKind::Comma)) break;
        }
        expectClosingAngle("expected '>' after struct type parameters");
    }

    if (match(TokenKind::Where)) {
        do {
            auto pName = parseIdentifier("expected type parameter in where clause");
            expect(TokenKind::Colon, "expected ':' after type parameter in where clause");
            auto bName = parseIdentifier("expected trait bound in where clause");
            traitBounds.push_back({pName, bName});
        } while (match(TokenKind::Comma));
    }

    if (match(TokenKind::Semicolon)) {
        auto sd = std::make_unique<StructDecl>(name, std::move(typeParams), std::move(traitBounds), std::vector<StructField>{}, layout, loc, isClass, isInterface, isPublic);
        sd->nameLoc = nameLoc;
        sd->endLoc = lastTokenLoc_;
        return sd;
    }

    std::vector<BaseClassSpec> baseClasses;
    if (match(TokenKind::Colon)) {
        do {
            auto bLoc = current_.location;
            AccessSpecifier bAccess = isClass ? AccessSpecifier::Private : AccessSpecifier::Public;
            if (match(TokenKind::Public)) bAccess = AccessSpecifier::Public;
            else if (match(TokenKind::Private)) bAccess = AccessSpecifier::Private;
            else if (match(TokenKind::Protected)) bAccess = AccessSpecifier::Protected;
            auto bName = parseQualifiedIdentifier("expected base class name");
            std::vector<TypePtr> bTypeArgs;
            if (match(TokenKind::Lt)) {
                while (!check(TokenKind::Gt) && !check(TokenKind::GtGt) && !check(TokenKind::Eof)) {
                    bTypeArgs.push_back(parseType());
                    if (!match(TokenKind::Comma)) break;
                }
                expectClosingAngle("expected '>' after base class type arguments");
            }
            BaseClassSpec spec{std::move(bName), bAccess, bLoc};
            spec.typeArgs = std::move(bTypeArgs);
            baseClasses.push_back(std::move(spec));
        } while (match(TokenKind::Comma));
    }

    expect(TokenKind::LBrace, "expected '{' after declaration name");

    AccessSpecifier curAccess = isClass ? AccessSpecifier::Private : AccessSpecifier::Public;
    if (isInterface) curAccess = AccessSpecifier::Public;

    std::vector<StructField> fields;
    std::vector<MethodDecl> methods;
    std::vector<ConstructorDecl> constructors;
    std::unique_ptr<DestructorDecl> destructor;

    while (!check(TokenKind::RBrace) && !check(TokenKind::Eof)) {
        auto loopStartOff = current_.location.offset;
        if (check(TokenKind::Public) || check(TokenKind::Private) || check(TokenKind::Protected)) {
            auto specKind = current_.kind;
            advance();
            expect(TokenKind::Colon, "expected ':' after access specifier");
            if (specKind == TokenKind::Public) curAccess = AccessSpecifier::Public;
            else if (specKind == TokenKind::Private) curAccess = AccessSpecifier::Private;
            else if (specKind == TokenKind::Protected) curAccess = AccessSpecifier::Protected;
            continue;
        }

        auto mLoc = current_.location;
        bool isVirtual = false;
        bool isAsync = false;
        bool isUnsafe = false;
        if (match(TokenKind::Virtual)) {
            isVirtual = true;
        }
        if (match(TokenKind::Async)) {
            isAsync = true;
        }
        if (match(TokenKind::Unsafe)) {
            isUnsafe = true;
        }

        if (match(TokenKind::Tilde)) {
            auto dtorName = parseIdentifier("expected destructor name");
            expect(TokenKind::LParen, "expected '(' after destructor name");
            expect(TokenKind::RParen, "expected ')' after destructor parameters");
            std::unique_ptr<BlockStmt> body;
            if (match(TokenKind::Semicolon)) {
                // empty or pure virtual declaration
            } else {
                body = parseBlock();
            }
            if (destructor) {
                diag_.report(mLoc, Severity::Error, "duplicate destructor declaration for '" + name + "'");
                hadError_ = true;
            } else {
                destructor = std::make_unique<DestructorDecl>(DestructorDecl{
                    dtorName, std::move(body), isVirtual, curAccess, mLoc
                });
            }
            continue;
        }

        // Constructor: ClassName(params) { ... }
        if (check(TokenKind::Identifier) && current_.text == name && lex_.peek().kind == TokenKind::LParen) {
            auto ctorName = parseIdentifier("expected constructor name");
            expect(TokenKind::LParen, "expected '(' after constructor name");
            std::vector<ParamDecl> params;
            if (!check(TokenKind::RParen)) {
                do {
                    params.push_back(parseParam());
                } while (match(TokenKind::Comma));
            }
            expect(TokenKind::RParen, "expected ')' after constructor parameters");
            auto body = parseBlock();
            constructors.push_back(ConstructorDecl{
                std::move(ctorName), std::move(params), std::move(body), curAccess, mLoc
            });
            continue;
        }

        bool fCold = false;
        if (check(TokenKind::At)) {
            auto atLoc = current_.location;
            advance();
            auto attr = parseIdentifier("expected attribute name");
            if (attr == "cold") fCold = true;
            else diag_.report(atLoc, Severity::Error, "unknown field attribute '@" + attr + "'");
        }

        bool isConst = match(TokenKind::Const);
        auto memberType = parseType();
        if (isConst && memberType) {
            if (memberType->kind == TypeNodeKind::Array) {
                static_cast<ArrayTypeNode*>(memberType.get())->isConst = true;
            } else if (memberType->kind == TypeNodeKind::Reference) {
                static_cast<ReferenceTypeNode*>(memberType.get())->isConst = true;
            }
        }
        bool isOperatorMethod = false;
        std::string memberName;
        if (check(TokenKind::Operator)) {
            advance(); // consume 'operator'
            isOperatorMethod = true;
            if (match(TokenKind::Plus)) memberName = "operator+";
            else if (match(TokenKind::Minus)) memberName = "operator-";
            else if (match(TokenKind::Star)) memberName = "operator*";
            else if (match(TokenKind::Slash)) memberName = "operator/";
            else if (match(TokenKind::Percent)) memberName = "operator%";
            else if (match(TokenKind::EqEq)) memberName = "operator==";
            else if (match(TokenKind::BangEq)) memberName = "operator!=";
            else if (match(TokenKind::LtEq)) memberName = "operator<=";
            else if (match(TokenKind::GtEq)) memberName = "operator>=";
            else if (match(TokenKind::Lt)) memberName = "operator<";
            else if (match(TokenKind::Gt)) memberName = "operator>";
            else if (match(TokenKind::Amp)) memberName = "operator&";
            else if (match(TokenKind::Pipe)) memberName = "operator|";
            else if (match(TokenKind::Caret)) memberName = "operator^";
            else if (match(TokenKind::Bang)) memberName = "operator!";
            else if (match(TokenKind::Tilde)) memberName = "operator~";
            else if (match(TokenKind::LBracket)) {
                expect(TokenKind::RBracket, "expected ']' in 'operator[]'");
                memberName = "operator[]";
            } else {
                error("expected operator symbol after 'operator'");
            }
        } else {
            memberName = parseIdentifier("expected member name");
        }

        std::vector<std::string> mTypeParams;
        std::vector<std::pair<std::string, std::string>> mTraitBounds;
        KnownTypesGuard methodTpGuard(knownTypes_);
        if (!isOperatorMethod && match(TokenKind::Lt)) {
            while (!check(TokenKind::Gt) && !check(TokenKind::GtGt) && !check(TokenKind::Eof)) {
                auto pName = parseIdentifier("expected type parameter name");
                mTypeParams.push_back(pName);
                methodTpGuard.add(pName);
                if (match(TokenKind::Colon)) {
                    auto bName = parseIdentifier("expected trait bound name");
                    mTraitBounds.push_back({pName, bName});
                }
                if (!match(TokenKind::Comma)) break;
            }
            expectClosingAngle("expected '>' after method type parameters");
        }

        if (isOperatorMethod || !mTypeParams.empty() || check(TokenKind::LParen)) {
            // Method
            expect(TokenKind::LParen, "expected '(' after method name");
            std::vector<ParamDecl> params;
            if (!check(TokenKind::RParen)) {
                do {
                    params.push_back(parseParam());
                } while (match(TokenKind::Comma));
            }
            expect(TokenKind::RParen, "expected ')' after method parameters");

            if (match(TokenKind::Where)) {
                do {
                    auto pName = parseIdentifier("expected type parameter in where clause");
                    expect(TokenKind::Colon, "expected ':' after type parameter in where clause");
                    auto bName = parseIdentifier("expected trait bound in where clause");
                    mTraitBounds.push_back({pName, bName});
                } while (match(TokenKind::Comma));
            }

            bool isConstMethod = match(TokenKind::Const);
            bool isOverride = match(TokenKind::Override);
            bool isPureVirtual = false;

            if (match(TokenKind::Eq)) {
                expect(TokenKind::IntLiteral, "expected 0 for pure virtual method");
                isPureVirtual = true;
                isVirtual = true;
            }

            std::unique_ptr<BlockStmt> body;
            if (isPureVirtual) {
                expect(TokenKind::Semicolon, "expected ';' after pure virtual method");
            } else if (match(TokenKind::Semicolon)) {
                // declaration only
            } else {
                body = parseBlock();
            }

            MethodDecl md{
                std::move(memberType), std::move(memberName), std::move(params),
                std::move(body), isConstMethod, isVirtual, isOverride, isPureVirtual,
                isOperatorMethod, curAccess, mLoc
            };
            md.isAsync = isAsync;
            md.isUnsafe = isUnsafe;
            md.typeParams = std::move(mTypeParams);
            md.traitBounds = std::move(mTraitBounds);
            methods.push_back(std::move(md));
        } else {
            // Field
            std::vector<ExprPtr> fDims;
            while (check(TokenKind::LBracket)) {
                advance();
                ExprPtr sz = nullptr;
                if (!check(TokenKind::RBracket)) sz = parseExpr();
                expect(TokenKind::RBracket, "expected ']'");
                fDims.push_back(std::move(sz));
            }
            for (size_t k = fDims.size(); k-- > 0;) {
                memberType = std::make_unique<ArrayTypeNode>(std::move(memberType), std::move(fDims[k]), mLoc, isConst);
            }
            expect(TokenKind::Semicolon, "expected ';' after field declaration");
            fields.push_back(StructField{
                std::move(memberType), std::move(memberName), isConst, fCold, curAccess, mLoc
            });
        }
        if (!check(TokenKind::Eof) && !check(TokenKind::RBrace) &&
            current_.location.offset == loopStartOff) {
            advance();
        }
    }

    expect(TokenKind::RBrace, "expected '}' after body");
    match(TokenKind::Semicolon); // optional trailing semicolon for struct/class

    auto decl = std::make_unique<StructDecl>(name, std::move(typeParams), std::move(traitBounds), std::move(fields), layout, loc, isClass, isInterface, isPublic);
    decl->methods = std::move(methods);
    decl->constructors = std::move(constructors);
    decl->destructor = std::move(destructor);
    decl->baseClasses = std::move(baseClasses);
    decl->nameLoc = nameLoc;
    decl->endLoc = lastTokenLoc_;
    return decl;
}

DeclPtr Parser::parseEnumDecl(bool isPublic) {
    auto loc = current_.location;
    expect(TokenKind::Enum, "expected 'enum'");
    auto nameLoc = current_.location;
    auto name = parseIdentifier("expected enum name");
    knownTypes_.insert(name);

    KnownTypesGuard enumTpGuard(knownTypes_);
    std::vector<std::string> typeParams;
    if (match(TokenKind::Lt)) {
        while (!check(TokenKind::Gt) && !check(TokenKind::GtGt) && !check(TokenKind::Eof)) {
            auto pName = parseIdentifier("expected type parameter name");
            typeParams.push_back(pName);
            enumTpGuard.add(pName);
            if (!match(TokenKind::Comma)) break;
        }
        expectClosingAngle("expected '>' after enum type parameters");
    }

    expect(TokenKind::LBrace, "expected '{' after enum name");
    std::vector<EnumVariant> variants;

    while (!check(TokenKind::RBrace) && !check(TokenKind::Eof)) {
        auto vLoc = current_.location;
        auto vName = parseIdentifier("expected variant name");
        std::vector<TypePtr> payloads;
        if (match(TokenKind::LParen)) {
            while (!check(TokenKind::RParen) && !check(TokenKind::Eof)) {
                payloads.push_back(parseType());
                if (!match(TokenKind::Comma)) break;
            }
            expect(TokenKind::RParen, "expected ')' after variant payload");
        }
        variants.emplace_back(std::move(vName), std::move(payloads), vLoc);
        match(TokenKind::Comma); // optional trailing comma
        if (!check(TokenKind::Eof) && !check(TokenKind::RBrace) && current_.location.offset == vLoc.offset) {
            advance();
        }
    }
    expect(TokenKind::RBrace, "expected '}' after enum variants");
    match(TokenKind::Semicolon); // optional trailing semicolon for enum

    std::unique_ptr<EnumDecl> ed;
    if (!typeParams.empty()) {
        ed = std::make_unique<EnumDecl>(std::move(name), std::move(typeParams), std::move(variants), loc, isPublic);
    } else {
        ed = std::make_unique<EnumDecl>(std::move(name), std::move(variants), loc, isPublic);
    }
    ed->nameLoc = nameLoc;
    ed->endLoc = lastTokenLoc_;
    return ed;
}

DeclPtr Parser::parseTraitDecl(bool isPublic) {
    auto loc = current_.location;
    expect(TokenKind::Trait, "expected 'trait'");
    auto nameLoc = current_.location;
    auto name = parseIdentifier("expected trait name");
    knownTypes_.insert(name);

    KnownTypesGuard traitTpGuard(knownTypes_);
    std::vector<std::string> typeParams;
    if (match(TokenKind::Lt)) {
        while (!check(TokenKind::Gt) && !check(TokenKind::GtGt) && !check(TokenKind::Eof)) {
            auto pName = parseIdentifier("expected type parameter name");
            typeParams.push_back(pName);
            traitTpGuard.add(pName);
            if (!match(TokenKind::Comma)) break;
        }
        expectClosingAngle("expected '>' after trait type parameters");
    }

    expect(TokenKind::LBrace, "expected '{' after trait name");
    std::vector<TraitMethod> methods;
    while (!check(TokenKind::RBrace) && !check(TokenKind::Eof)) {
        auto mLoc = current_.location;
        auto retType = parseType();
        auto mName = parseIdentifier("expected method name");
        expect(TokenKind::LParen, "expected '(' after method name");
        std::vector<ParamDecl> params;
        if (!check(TokenKind::RParen)) {
            do {
                params.push_back(parseParam());
            } while (match(TokenKind::Comma));
        }
        expect(TokenKind::RParen, "expected ')' after method parameters");
        std::unique_ptr<BlockStmt> defaultBody;
        if (match(TokenKind::Semicolon)) {
            // pure trait signature
        } else if (check(TokenKind::LBrace)) {
            defaultBody = parseBlock();
        } else {
            diag_.report(current_.location, Severity::Error, "expected ';' or '{' in trait method declaration");
            advance();
        }
        methods.push_back(TraitMethod{std::move(retType), std::move(mName), std::move(params), std::move(defaultBody), mLoc});
        if (!check(TokenKind::Eof) && !check(TokenKind::RBrace) && current_.location.offset == mLoc.offset) {
            advance();
        }
    }
    expect(TokenKind::RBrace, "expected '}' after trait body");
    match(TokenKind::Semicolon);
    auto td = std::make_unique<TraitDecl>(std::move(name), std::move(typeParams), std::move(methods), loc, isPublic);
    td->nameLoc = nameLoc;
    td->endLoc = lastTokenLoc_;
    return td;
}

DeclPtr Parser::parseImplDecl() {
    auto loc = current_.location;
    expect(TokenKind::Impl, "expected 'impl'");

    KnownTypesGuard implTpGuard(knownTypes_);
    std::vector<std::string> typeParams;
    if (match(TokenKind::Lt)) {
        while (!check(TokenKind::Gt) && !check(TokenKind::GtGt) && !check(TokenKind::Eof)) {
            auto pName = parseIdentifier("expected type parameter name");
            typeParams.push_back(pName);
            implTpGuard.add(pName);
            if (!match(TokenKind::Comma)) break;
        }
        expectClosingAngle("expected '>' after impl type parameters");
    }

    auto nameLoc = current_.location;
    auto traitName = parseIdentifier("expected trait name");
    std::vector<TypePtr> traitTypeArgs;
    if (match(TokenKind::Lt)) {
        while (!check(TokenKind::Gt) && !check(TokenKind::GtGt) && !check(TokenKind::Eof)) {
            traitTypeArgs.push_back(parseType());
            if (!match(TokenKind::Comma)) break;
        }
        expectClosingAngle("expected '>' after trait type arguments");
    }
    expect(TokenKind::For, "expected 'for' in impl block");
    auto targetType = parseType();

    expect(TokenKind::LBrace, "expected '{' after impl target type");
    std::vector<MethodDecl> methods;
    while (!check(TokenKind::RBrace) && !check(TokenKind::Eof)) {
        auto mLoc = current_.location;
        auto retType = parseType();
        auto mName = parseIdentifier("expected method name");
        expect(TokenKind::LParen, "expected '(' after method name");
        std::vector<ParamDecl> params;
        if (!check(TokenKind::RParen)) {
            do {
                params.push_back(parseParam());
            } while (match(TokenKind::Comma));
        }
        expect(TokenKind::RParen, "expected ')' after method parameters");
        auto body = parseBlock();
        methods.push_back(MethodDecl{
            std::move(retType), std::move(mName), std::move(params),
            std::move(body), false, false, false, false, false,
            AccessSpecifier::Public, mLoc
        });
        if (!check(TokenKind::Eof) && !check(TokenKind::RBrace) && current_.location.offset == mLoc.offset) {
            advance();
        }
    }
    expect(TokenKind::RBrace, "expected '}' after impl body");
    match(TokenKind::Semicolon);

    auto id = std::make_unique<ImplDecl>(std::move(traitName), std::move(targetType), std::move(typeParams), std::move(methods), loc);
    id->traitTypeArgs = std::move(traitTypeArgs);
    id->nameLoc = nameLoc;
    id->endLoc = lastTokenLoc_;
    return id;
}

DeclPtr Parser::parseFunctionDecl(TypePtr retType, const std::string& name,
                                   SourceLocation loc, bool isConst, bool isPublic,
                                   bool isNoInline, bool isAlwaysInline,
                                   std::vector<std::string> typeParams,
                                   std::vector<std::pair<std::string, std::string>> traitBounds,
                                   bool isExtern,
                                   const std::string& linkage,
                                   bool isExported,
                                   bool isAsync) {
    KnownTypesGuard fnTpGuard(knownTypes_);
    for (const auto& tp : typeParams) {
        fnTpGuard.add(tp);
    }

    if (isConst && retType) {
        if (retType->kind == TypeNodeKind::Array) {
            static_cast<ArrayTypeNode*>(retType.get())->isConst = true;
        } else if (retType->kind == TypeNodeKind::Reference) {
            static_cast<ReferenceTypeNode*>(retType.get())->isConst = true;
        }
    }
    expect(TokenKind::LParen, "expected '('");

    std::vector<ParamDecl> params;
    bool isVariadic = false;
    if (check(TokenKind::Void) && lex_.peek().kind == TokenKind::RParen) {
        advance(); // consume void in f(void)
    } else if (!check(TokenKind::RParen)) {
        do {
            if (match(TokenKind::Ellipsis)) {
                isVariadic = true;
                if (check(TokenKind::Comma)) {
                    diag_.report(current_.location, Severity::Error, "'...' must be the last parameter");
                    hadError_ = true;
                }
                break;
            }
            params.push_back(parseParam());
        } while (match(TokenKind::Comma));
    }

    expect(TokenKind::RParen, "expected ')'");

    if (match(TokenKind::Where)) {
        do {
            auto pName = parseIdentifier("expected type parameter in where clause");
            expect(TokenKind::Colon, "expected ':' after type parameter in where clause");
            auto bName = parseIdentifier("expected trait bound in where clause");
            traitBounds.push_back({pName, bName});
        } while (match(TokenKind::Comma));
    }

    std::unique_ptr<BlockStmt> body = nullptr;
    if (match(TokenKind::Semicolon)) {
        // Bodyless prototype/extern declaration.
        isExtern = true;
    } else {
        body = parseBlock();
    }

    auto fnDecl = std::make_unique<FunctionDecl>(
        std::move(retType), std::string(name), std::move(typeParams), std::move(traitBounds),
        std::move(params), std::move(body), loc, isPublic, isNoInline, isAlwaysInline);
    fnDecl->isExtern = isExtern;
    fnDecl->linkage = linkage;
    fnDecl->isExported = isExported;
    fnDecl->isAsync = isAsync;
    fnDecl->isVariadic = isVariadic;
    fnDecl->endLoc = lastTokenLoc_;
    return fnDecl;
}

ParamDecl Parser::parseParam() {
    auto loc = current_.location;
    bool isConst = false;

    if (check(TokenKind::Const)) {
        isConst = true;
        advance();
    }

    auto type = parseType();
    if (isConst && type && type->kind == TypeNodeKind::Reference) {
        static_cast<ReferenceTypeNode*>(type.get())->isConst = true;
    }
    bool isArray = false;
    ExprPtr arraySize;

    if (type->kind == TypeNodeKind::Array) {
        auto at = static_cast<ArrayTypeNode*>(type.get());
        isArray = true;
        arraySize = std::move(at->sizeExpr);
        if (at->isConst) isConst = true;
        type = std::move(at->elementType);
    }

    auto name = parseIdentifier("expected parameter name");

    // Check for array suffix []  or [N]
    std::vector<ExprPtr> gDims;
    while (check(TokenKind::LBracket)) {
        advance();
        ExprPtr sz = nullptr;
        if (!check(TokenKind::RBracket)) {
            sz = parseExpr();
        }
        expect(TokenKind::RBracket, "expected ']'");
        gDims.push_back(std::move(sz));
    }
    if (!gDims.empty()) {
        isArray = true;
        arraySize = std::move(gDims[0]);
        for (size_t k = gDims.size() - 1; k >= 1; --k) {
            type = std::make_unique<ArrayTypeNode>(std::move(type), std::move(gDims[k]), loc, isConst);
        }
    }

    // Check for default argument = expr
    ExprPtr defaultValue = nullptr;
    if (match(TokenKind::Eq)) {
        defaultValue = parseExpr();
    }

    return ParamDecl{
        .type = std::move(type),
        .name = std::move(name),
        .isConst = isConst,
        .isArray = isArray,
        .arraySize = std::move(arraySize),
        .loc = loc,
        .defaultValue = std::move(defaultValue),
    };
}

// Statements

std::unique_ptr<BlockStmt> Parser::parseBlock() {
    if (++stmtDepth_ > MAX_STMT_DEPTH) {
        diag_.report(current_.location, Severity::Error,
                     "statement nesting depth exceeds maximum supported limit of " +
                     std::to_string(MAX_STMT_DEPTH));
        --stmtDepth_;
        hadError_ = true;
        skipBalancedBraces();
        return nullptr;
    }
    struct StmtDepthScope {
        int& d;
        ~StmtDepthScope() { --d; }
    } scope{stmtDepth_};

    auto loc = current_.location;
    expect(TokenKind::LBrace, "expected '{'");
    typedefScopes_.emplace_back();
    struct TypedefScopeGuard {
        std::vector<std::unordered_map<std::string, std::shared_ptr<ast::TypeNode>, TransparentStringHash, std::equal_to<>>>& scopes;
        std::unordered_set<std::string, TransparentStringHash, std::equal_to<>>& known;
        ~TypedefScopeGuard() {
            auto popped = std::move(scopes.back());
            scopes.pop_back();
            for (const auto& [name, _] : popped) {
                bool stillVisible = false;
                for (const auto& s : scopes) {
                    if (s.contains(name)) { stillVisible = true; break; }
                }
                if (!stillVisible) {
                    // Remove block-local typedef names once no outer typedef scope shadows them.
                    known.erase(name);
                }
            }
        }
    } tdGuard{typedefScopes_, knownTypes_};

    std::vector<StmtPtr> stmts;
    while (!check(TokenKind::RBrace) && !check(TokenKind::Eof)) {
        auto iterOff = current_.location.offset;
        try {
            auto s = parseStmt();
            if (s) {
                stmts.push_back(std::move(s));
            } else {
                while (!check(TokenKind::Eof) && !check(TokenKind::Semicolon) &&
                       !check(TokenKind::RBrace)) {
                    advance();
                }
                if (check(TokenKind::Semicolon)) advance();
            }
        } catch (const std::runtime_error&) {
            while (!check(TokenKind::Eof) && !check(TokenKind::Semicolon) &&
                   !check(TokenKind::RBrace)) {
                if (check(TokenKind::Auto) || check(TokenKind::Const) ||
                    check(TokenKind::If) || check(TokenKind::While) ||
                    check(TokenKind::For) || check(TokenKind::Return) ||
                    isTypeName()) {
                    break;
                }
                advance();
            }
            if (check(TokenKind::Semicolon)) advance();
        }
        if (!check(TokenKind::Eof) && !check(TokenKind::RBrace) && current_.location.offset == iterOff) {
            advance();
        }
    }

    expect(TokenKind::RBrace, "expected '}'");
    return std::make_unique<BlockStmt>(std::move(stmts), loc);
}

StmtPtr Parser::parseStatementOrBlock() {
    if (check(TokenKind::LBrace)) {
        return parseBlock();
    }
    return parseStmt();
}

StmtPtr Parser::parseStmt() {
    if (check(TokenKind::At)) {
        LoopAttributes loopAttrs;
        bool hasLoopAttrs = false;

        auto parseAttrInt = [&](int& outVal, const std::string& attrName) -> bool {
            if (!check(TokenKind::IntLiteral)) return false;
            auto tok = advance();
            int64_t v = tok.intValue();
            if (v < 0 || v > std::numeric_limits<int>::max()) {
                diag_.report(tok.location, Severity::Error,
                             "integer argument for '@" + attrName + "' is out of range");
                hadError_ = true;
                return true;
            }
            outVal = static_cast<int>(v);
            return true;
        };

        while (check(TokenKind::At)) {
            auto atLoc = current_.location;
            advance(); // consume '@'
            auto attr = parseIdentifier("expected attribute name after '@'");
            if (attr == "unroll") {
                hasLoopAttrs = true;
                loopAttrs.unrollCount = 4; // default
                if (match(TokenKind::LParen)) {
                    if (check(TokenKind::IntLiteral)) {
                        parseAttrInt(loopAttrs.unrollCount, "unroll");
                    } else if (checkIdentifier()) {
                        auto param = advance().text;
                        if (param == "disable") {
                            loopAttrs.unrollCount = -1;
                        } else if (param == "count") {
                            expect(TokenKind::Colon, "expected ':' after 'count'");
                            parseAttrInt(loopAttrs.unrollCount, "unroll");
                        } else if (param == "enable") {
                            expect(TokenKind::Colon, "expected ':' after 'enable'");
                            if (check(TokenKind::True)) { advance(); loopAttrs.unrollCount = 4; }
                            else if (check(TokenKind::False)) { advance(); loopAttrs.unrollCount = -1; }
                        }
                    }
                    expect(TokenKind::RParen, "expected ')' after unroll options");
                }
            } else if (attr == "vectorize") {
                hasLoopAttrs = true;
                loopAttrs.vectorizeEnable = 1;
                loopAttrs.interleaveCount = 4; // default interleave
                if (match(TokenKind::LParen)) {
                    while (!check(TokenKind::RParen) && !check(TokenKind::Eof)) {
                        if (check(TokenKind::IntLiteral)) {
                            parseAttrInt(loopAttrs.vectorizeWidth, "vectorize");
                            if (match(TokenKind::Comma) && check(TokenKind::IntLiteral)) {
                                parseAttrInt(loopAttrs.interleaveCount, "vectorize");
                            }
                        } else if (checkIdentifier()) {
                            auto param = advance().text;
                            if (param == "enable") {
                                expect(TokenKind::Colon, "expected ':' after 'enable'");
                                if (check(TokenKind::True)) { advance(); loopAttrs.vectorizeEnable = 1; }
                                else if (check(TokenKind::False)) { advance(); loopAttrs.vectorizeEnable = -1; }
                            } else if (param == "width") {
                                expect(TokenKind::Colon, "expected ':' after 'width'");
                                parseAttrInt(loopAttrs.vectorizeWidth, "vectorize");
                            } else if (param == "interleave") {
                                expect(TokenKind::Colon, "expected ':' after 'interleave'");
                                parseAttrInt(loopAttrs.interleaveCount, "vectorize");
                            }
                            match(TokenKind::Comma);
                        } else {
                            advance();
                        }
                    }
                    expect(TokenKind::RParen, "expected ')' after vectorize options");
                }
            } else {
                diag_.report(atLoc, Severity::Error, "unknown statement attribute '@" + attr + "'");
                hadError_ = true;
                break;
            }
        }

        if (hasLoopAttrs) {
            if (check(TokenKind::For)) return parseForStmt(loopAttrs);
            if (check(TokenKind::While)) return parseWhileStmt(loopAttrs);
            if (check(TokenKind::Do)) return parseDoWhileStmt(loopAttrs);
            if (check(TokenKind::Parallel)) return parseParallelForStmt(loopAttrs);
            diag_.report(current_.location, Severity::Error, "loop attribute must be followed by a for, while, or parallel loop");
            hadError_ = true;
        }
    }

    switch (current_.kind) {
        case TokenKind::Semicolon: {
            auto loc = current_.location;
            advance();
            return std::make_unique<BlockStmt>(std::vector<StmtPtr>{}, loc);
        }
        case TokenKind::LBrace:    return parseBlock();
        case TokenKind::Unsafe: {
            auto uLoc = current_.location;
            advance();
            if (!check(TokenKind::LBrace)) {
                diag_.report(current_.location, Severity::Error, "expected '{' after 'unsafe'");
                hadError_ = true;
                return nullptr;
            }
            auto blk = parseBlock();
            if (blk) {
                blk->loc = uLoc;
                blk->isUnsafe = true;
            }
            return blk;
        }
        case TokenKind::If:        return parseIfStmt();
        case TokenKind::While:     return parseWhileStmt();
        case TokenKind::Do:        return parseDoWhileStmt();
        case TokenKind::Defer:     return parseDeferStmt();
        case TokenKind::Typedef:
            parseTypedef(true);
            // Return an empty block as a no-op placeholder statement.
            return std::make_unique<BlockStmt>(std::vector<StmtPtr>{}, current_.location);
        case TokenKind::For:       return parseForStmt();
        case TokenKind::Parallel:  return parseParallelForStmt();
        case TokenKind::TaskScope: return parseTaskScopeStmt();
        case TokenKind::Spawn:     return parseSpawnStmt();
        case TokenKind::Return:    return parseReturnStmt();
        case TokenKind::Break:     return parseBreakStmt();
        case TokenKind::Continue:  return parseContinueStmt();
        case TokenKind::Switch:    return parseSwitchStmt();
        case TokenKind::Region:    return parseRegionStmt();
        case TokenKind::Match:     return parseMatchStmt();
        case TokenKind::Select:    return parseSelectStmt();
        case TokenKind::Const:
            if (lex_.peek().kind == TokenKind::Auto &&
                (lex_.peek(1).kind == TokenKind::LParen || lex_.peek(1).kind == TokenKind::LBracket)) {
                auto loc = current_.location;
                advance(); // consume const
                advance(); // consume auto
                return parseDestructureVarDeclStmt(true, loc);
            }
            return parseVarDeclOrExprStmt(true);
        case TokenKind::Auto:
            if (lex_.peek().kind == TokenKind::LParen || lex_.peek().kind == TokenKind::LBracket) {
                auto loc = current_.location;
                advance(); // consume auto
                return parseDestructureVarDeclStmt(false, loc);
            }
            return parseVarDeclOrExprStmt(false);
        default:
            if (isTypeName()) return parseVarDeclOrExprStmt(false);
            // Expression statement
            {
                auto loc = current_.location;
                auto expr = parseExpr();
                expect(TokenKind::Semicolon, "expected ';' after expression");
                return std::make_unique<ExprStmt>(std::move(expr), loc);
            }
    }
}

StmtPtr Parser::parseVarDeclOrExprStmt(bool isConst) {
    auto loc = current_.location;

    if (isConst) advance(); // consume 'const'

    // Caller has already verified a type prefix or const qualifier starts a declaration.
    auto type = parseType();
    if (isConst && type && type->kind == TypeNodeKind::Reference) {
        static_cast<ReferenceTypeNode*>(type.get())->isConst = true;
    }
    bool isArray = false;
    ExprPtr arraySize;

    if (type->kind == TypeNodeKind::Array) {
        auto at = static_cast<ArrayTypeNode*>(type.get());
        isArray = true;
        arraySize = std::move(at->sizeExpr);
        if (at->isConst) isConst = true;
        type = std::move(at->elementType);
    }
    
    if (!checkIdentifier()) {
        // Not a declaration, but we already consumed the type keyword.
        // This shouldn't normally happen for valid code.
        diag_.report(loc, Severity::Error, "expected variable name");
        hadError_ = true;
        return std::make_unique<ExprStmt>(nullptr, loc);
    }

    auto name = parseIdentifier("expected variable name");

    // Check for array suffix [N] or []
    std::vector<ExprPtr> gDims;
    while (check(TokenKind::LBracket)) {
        advance();
        ExprPtr sz = nullptr;
        if (!check(TokenKind::RBracket)) {
            sz = parseExpr();
        }
        expect(TokenKind::RBracket, "expected ']'");
        gDims.push_back(std::move(sz));
    }
    if (!gDims.empty()) {
        isArray = true;
        arraySize = std::move(gDims[0]);
        for (size_t k = gDims.size() - 1; k >= 1; --k) {
            type = std::make_unique<ArrayTypeNode>(std::move(type), std::move(gDims[k]), loc, isConst);
        }
    }

    // Initializer
    ExprPtr init;
    if (match(TokenKind::Eq)) {
        if (check(TokenKind::LBrace)) {
            TypePtr initType;
            if (!isArray && type->kind == TypeNodeKind::Named) {
                initType = cloneTypeNode(type.get());
            }
            init = parseBracedInitializer(std::move(initType));
        } else {
            init = parseExpr();
        }
    } else if (check(TokenKind::LParen)) {
        // Direct constructor call: Player player(100);
        advance();
        std::vector<ExprPtr> args;
        if (!check(TokenKind::RParen)) {
            do {
                args.push_back(parseExpr());
            } while (match(TokenKind::Comma));
        }
        expect(TokenKind::RParen, "expected ')' after constructor arguments");
        std::string typeName;
        std::vector<TypePtr> ctorTypeArgs;
        if (type->kind == TypeNodeKind::Named) {
            auto* nt = static_cast<const NamedTypeNode*>(type.get());
            typeName = nt->name;
            for (const auto& ta : nt->typeArgs) {
                ctorTypeArgs.push_back(cloneTypeNode(ta.get()));
            }
        } else if (type->kind == TypeNodeKind::Slab) {
            typeName = "Slab";
        } else if (type->kind == TypeNodeKind::Primitive) {
            auto pk = static_cast<const PrimitiveTypeNode*>(type.get())->primKind;
            if (pk == PrimitiveKind::Float4) typeName = "float4";
            else if (pk == PrimitiveKind::Float8) typeName = "float8";
            else if (pk == PrimitiveKind::Int4) typeName = "int4";
            else if (pk == PrimitiveKind::Int8) typeName = "int8";
            else if (pk == PrimitiveKind::Int16) typeName = "int16";
        }
        auto ce = std::make_unique<ConstructExpr>(typeName, std::move(args), loc);
        ce->typeArgs = std::move(ctorTypeArgs);
        init = std::move(ce);
    }

    expect(TokenKind::Semicolon, "expected ';' after variable declaration");

    return std::make_unique<VarDeclStmt>(
        std::move(type), std::move(name), std::move(init),
        isConst, isArray, std::move(arraySize), loc);
}

StmtPtr Parser::parseDestructureVarDeclStmt(bool isConst, SourceLocation loc) {
    bool isBracket = check(TokenKind::LBracket);
    if (isBracket) advance();
    else expect(TokenKind::LParen, "expected '(' or '[' in destructuring declaration");

    std::vector<std::string> names;
    do {
        names.push_back(parseIdentifier("expected identifier in destructuring declaration"));
    } while (match(TokenKind::Comma));

    if (isBracket) expect(TokenKind::RBracket, "expected ']' after destructuring variable list");
    else expect(TokenKind::RParen, "expected ')' after destructuring variable list");

    expect(TokenKind::Eq, "expected '=' in destructuring declaration");
    auto init = parseExpr();
    expect(TokenKind::Semicolon, "expected ';' after destructuring declaration");

    return std::make_unique<DestructureVarDeclStmt>(std::move(names), std::move(init), isConst, loc);
}

StmtPtr Parser::parseIfStmt() {
    if (++stmtDepth_ > MAX_STMT_DEPTH) {
        --stmtDepth_;
        error("statement nesting depth exceeds maximum supported limit of " +
              std::to_string(MAX_STMT_DEPTH));
    }
    struct StmtDepthScope {
        int& d;
        ~StmtDepthScope() { --d; }
    } scope{stmtDepth_};

    auto loc = current_.location;
    expect(TokenKind::If, "expected 'if'");
    expect(TokenKind::LParen, "expected '('");
    auto cond = parseExpr();
    expect(TokenKind::RParen, "expected ')'");
    auto then = parseStatementOrBlock();
    if (!then) then = std::make_unique<BlockStmt>(std::vector<StmtPtr>{}, loc);

    StmtPtr elseBlock;
    if (match(TokenKind::Else)) {
        if (check(TokenKind::If)) {
            elseBlock = parseIfStmt();
        } else {
            elseBlock = parseStatementOrBlock();
            if (!elseBlock) elseBlock = std::make_unique<BlockStmt>(std::vector<StmtPtr>{}, loc);
        }
    }

    return std::make_unique<IfStmt>(std::move(cond), std::move(then),
                                     std::move(elseBlock), loc);
}

StmtPtr Parser::parseWhileStmt(LoopAttributes attrs) {
    auto loc = current_.location;
    expect(TokenKind::While, "expected 'while'");
    expect(TokenKind::LParen, "expected '('");
    auto cond = parseExpr();
    expect(TokenKind::RParen, "expected ')'");
    auto body = parseStatementOrBlock();
    if (!body) body = std::make_unique<BlockStmt>(std::vector<StmtPtr>{}, loc);
    auto stmt = std::make_unique<WhileStmt>(std::move(cond), std::move(body), loc);
    stmt->unrollCount = attrs.unrollCount;
    stmt->vectorizeWidth = attrs.vectorizeWidth;
    stmt->interleaveCount = attrs.interleaveCount;
    stmt->vectorizeEnable = attrs.vectorizeEnable;
    return stmt;
}

StmtPtr Parser::parseForStmt(LoopAttributes attrs) {
    auto loc = current_.location;
    expect(TokenKind::For, "expected 'for'");
    expect(TokenKind::LParen, "expected '('");

    // Init
    StmtPtr init;
    if (!check(TokenKind::Semicolon)) {
        if (isTypeName() || check(TokenKind::Const)) {
            init = parseVarDeclOrExprStmt(check(TokenKind::Const));
            // parseVarDeclOrExprStmt already consumed the semicolon
        } else {
            auto initLoc = current_.location;
            auto expr = parseExpr();
            expect(TokenKind::Semicolon, "expected ';'");
            init = std::make_unique<ExprStmt>(std::move(expr), initLoc);
        }
    } else {
        advance(); // consume ;
    }

    // Condition
    ExprPtr cond;
    if (!check(TokenKind::Semicolon)) {
        cond = parseExpr();
    }
    expect(TokenKind::Semicolon, "expected ';'");

    // Increment
    ExprPtr inc;
    if (!check(TokenKind::RParen)) {
        inc = parseExpr();
    }
    expect(TokenKind::RParen, "expected ')'");

    auto body = parseStatementOrBlock();
    if (!body) body = std::make_unique<BlockStmt>(std::vector<StmtPtr>{}, loc);
    auto stmt = std::make_unique<ForStmt>(std::move(init), std::move(cond),
                                          std::move(inc), std::move(body), loc);
    stmt->unrollCount = attrs.unrollCount;
    stmt->vectorizeWidth = attrs.vectorizeWidth;
    stmt->interleaveCount = attrs.interleaveCount;
    stmt->vectorizeEnable = attrs.vectorizeEnable;
    return stmt;
}

StmtPtr Parser::parseDoWhileStmt(LoopAttributes attrs) {
    auto loc = current_.location;
    expect(TokenKind::Do, "expected 'do'");
    auto body = parseStatementOrBlock();
    if (!body) body = std::make_unique<BlockStmt>(std::vector<StmtPtr>{}, loc);
    expect(TokenKind::While, "expected 'while' after 'do' body");
    expect(TokenKind::LParen, "expected '(' after 'while'");
    auto cond = parseExpr();
    expect(TokenKind::RParen, "expected ')' after condition");
    expect(TokenKind::Semicolon, "expected ';' after 'do ... while (...)'");
    auto stmt = std::make_unique<WhileStmt>(std::move(cond), std::move(body), loc, attrs.unrollCount, /*doWhile=*/true);
    stmt->vectorizeWidth = attrs.vectorizeWidth;
    stmt->interleaveCount = attrs.interleaveCount;
    stmt->vectorizeEnable = attrs.vectorizeEnable;
    return stmt;
}

StmtPtr Parser::parseDeferStmt() {
    auto loc = current_.location;
    expect(TokenKind::Defer, "expected 'defer'");
    StmtPtr body;
    if (check(TokenKind::LBrace)) {
        body = parseBlock();
    } else {
        body = parseStmt();
    }
    if (!body) body = std::make_unique<BlockStmt>(std::vector<StmtPtr>{}, loc);
    return std::make_unique<DeferStmt>(std::move(body), loc);
}

StmtPtr Parser::parseParallelForStmt(LoopAttributes attrs) {
    auto loc = current_.location;
    expect(TokenKind::Parallel, "expected 'parallel'");

    ExprPtr grainSize;
    std::vector<ReductionClause> reductions;

    if (match(TokenKind::LParen)) {
        while (!check(TokenKind::RParen) && !check(TokenKind::Eof)) {
            if (check(TokenKind::Reduction) || check(TokenKind::Reduce)) {
                advance(); // consume 'reduction' or 'reduce'
                expect(TokenKind::LParen, "expected '(' after 'reduction'");
                ReductionOp op = ReductionOp::Add;
                auto opLoc = current_.location;
                if (match(TokenKind::Plus)) {
                    op = ReductionOp::Add;
                } else if (match(TokenKind::Star)) {
                    op = ReductionOp::Mul;
                } else if (match(TokenKind::Amp)) {
                    op = ReductionOp::BitAnd;
                } else if (match(TokenKind::Pipe)) {
                    op = ReductionOp::BitOr;
                } else if (match(TokenKind::Caret)) {
                    op = ReductionOp::BitXor;
                } else if (match(TokenKind::Min) || (check(TokenKind::Identifier) && current_.text == "min")) {
                    if (check(TokenKind::Identifier)) advance();
                    op = ReductionOp::Min;
                } else if (match(TokenKind::Max) || (check(TokenKind::Identifier) && current_.text == "max")) {
                    if (check(TokenKind::Identifier)) advance();
                    op = ReductionOp::Max;
                } else {
                    error("expected reduction operator (+, *, min, max, &, |, ^)");
                }
                expect(TokenKind::Colon, "expected ':' after reduction operator");
                auto varName = parseIdentifier("expected reduction variable name");
                reductions.push_back(ReductionClause{op, std::move(varName), opLoc});
                expect(TokenKind::RParen, "expected ')' after reduction clause");
            } else {
                grainSize = parseExpr();
            }

            if (!check(TokenKind::RParen)) {
                expect(TokenKind::Comma, "expected ',' or ')' in parallel clause");
            }
        }
        expect(TokenKind::RParen, "expected ')' after parallel clauses");
    }

    expect(TokenKind::For, "expected 'for' after 'parallel'");
    expect(TokenKind::LParen, "expected '(' after 'for'");

    // Init
    StmtPtr init;
    if (!check(TokenKind::Semicolon)) {
        if (isTypeName() || check(TokenKind::Const)) {
            init = parseVarDeclOrExprStmt(check(TokenKind::Const));
        } else {
            auto initLoc = current_.location;
            auto expr = parseExpr();
            expect(TokenKind::Semicolon, "expected ';'");
            init = std::make_unique<ExprStmt>(std::move(expr), initLoc);
        }
    } else {
        advance(); // consume ;
    }

    // Condition
    ExprPtr cond;
    if (!check(TokenKind::Semicolon)) {
        cond = parseExpr();
    }
    expect(TokenKind::Semicolon, "expected ';'");

    // Increment
    ExprPtr inc;
    if (!check(TokenKind::RParen)) {
        inc = parseExpr();
    }
    expect(TokenKind::RParen, "expected ')'");

    auto body = parseStatementOrBlock();
    if (!body) body = std::make_unique<BlockStmt>(std::vector<StmtPtr>{}, loc);
    auto stmt = std::make_unique<ParallelForStmt>(std::move(init), std::move(cond),
                                            std::move(inc), std::move(body),
                                            std::move(grainSize), std::move(reductions), loc);
    stmt->unrollCount = attrs.unrollCount;
    stmt->vectorizeWidth = attrs.vectorizeWidth;
    stmt->interleaveCount = attrs.interleaveCount;
    stmt->vectorizeEnable = attrs.vectorizeEnable;
    return stmt;
}

StmtPtr Parser::parseTaskScopeStmt() {
    auto loc = current_.location;
    expect(TokenKind::TaskScope, "expected 'task_scope'");
    auto body = parseBlock();
    if (!body) body = std::make_unique<BlockStmt>(std::vector<StmtPtr>{}, loc);
    return std::make_unique<TaskScopeStmt>(std::move(body), loc);
}

StmtPtr Parser::parseSpawnStmt() {
    auto loc = current_.location;
    expect(TokenKind::Spawn, "expected 'spawn'");
    StmtPtr body;
    if (check(TokenKind::LBrace)) {
        body = parseBlock();
        if (!body) body = std::make_unique<BlockStmt>(std::vector<StmtPtr>{}, loc);
    } else {
        auto exprLoc = current_.location;
        auto expr = parseExpr();
        expect(TokenKind::Semicolon, "expected ';' after spawn expression");
        body = std::make_unique<ExprStmt>(std::move(expr), exprLoc);
    }
    return std::make_unique<SpawnStmt>(std::move(body), loc);
}

StmtPtr Parser::parseReturnStmt() {
    auto loc = current_.location;
    advance(); // consume 'return'
    ExprPtr value;
    if (!check(TokenKind::Semicolon)) {
        value = parseExpr();
    }
    expect(TokenKind::Semicolon, "expected ';' after return");
    return std::make_unique<ReturnStmt>(std::move(value), loc);
}

StmtPtr Parser::parseBreakStmt() {
    auto loc = current_.location;
    advance();
    expect(TokenKind::Semicolon, "expected ';'");
    return std::make_unique<BreakStmt>(loc);
}

StmtPtr Parser::parseContinueStmt() {
    auto loc = current_.location;
    advance();
    expect(TokenKind::Semicolon, "expected ';'");
    return std::make_unique<ContinueStmt>(loc);
}

StmtPtr Parser::parseSwitchStmt() {
    auto loc = current_.location;
    advance(); // consume 'switch'
    expect(TokenKind::LParen, "expected '('");
    auto cond = parseExpr();
    expect(TokenKind::RParen, "expected ')'");
    expect(TokenKind::LBrace, "expected '{'");

    auto syncClauseBody = [&](std::vector<StmtPtr>& outBody) {
        while (!check(TokenKind::Case) && !check(TokenKind::Default) &&
               !check(TokenKind::RBrace) && !check(TokenKind::Eof)) {
            auto iterOff = current_.location.offset;
            if (auto st = parseStmt()) {
                outBody.push_back(std::move(st));
            } else {
                while (!check(TokenKind::Eof) && !check(TokenKind::Semicolon) &&
                       !check(TokenKind::RBrace) && !check(TokenKind::Case) &&
                       !check(TokenKind::Default)) {
                    advance();
                }
                if (check(TokenKind::Semicolon)) advance();
                else if (!check(TokenKind::Eof) && !check(TokenKind::RBrace) &&
                         !check(TokenKind::Case) && !check(TokenKind::Default) &&
                         current_.location.offset == iterOff) {
                    advance();
                }
            }
        }
    };

    std::vector<CaseClause> cases;
    while (!check(TokenKind::RBrace) && !check(TokenKind::Eof)) {
        if (match(TokenKind::Case)) {
            CaseClause clause;
            clause.value = parseExpr();
            expect(TokenKind::Colon, "expected ':'");
            syncClauseBody(clause.body);
            cases.push_back(std::move(clause));
        } else if (match(TokenKind::Default)) {
            CaseClause clause;
            expect(TokenKind::Colon, "expected ':'");
            syncClauseBody(clause.body);
            cases.push_back(std::move(clause));
        } else {
            diag_.report(current_.location, Severity::Error,
                         "statements in switch must appear inside a 'case' or 'default' label");
            hadError_ = true;
            std::vector<StmtPtr> discarded;
            syncClauseBody(discarded);
        }
    }

    expect(TokenKind::RBrace, "expected '}'");
    return std::make_unique<SwitchStmt>(std::move(cond), std::move(cases), loc);
}

StmtPtr Parser::parseRegionStmt() {
    auto loc = current_.location;
    advance(); // consume 'region'

    std::string name;
    if (checkIdentifier()) {
        name = current_.text;
        advance();
    }

    ExprPtr capacityExpr = nullptr;
    if (match(TokenKind::LParen)) {
        capacityExpr = parseExpr();
        expect(TokenKind::RParen, "expected ')' after region capacity");
    }

    auto body = parseBlock();
    if (!body) body = std::make_unique<BlockStmt>(std::vector<StmtPtr>{}, loc);
    return std::make_unique<RegionStmt>(std::move(name), std::move(capacityExpr), std::move(body), loc);
}

StmtPtr Parser::parseSelectStmt() {
    auto loc = current_.location;
    advance(); // consume 'select'
    expect(TokenKind::LBrace, "expected '{' after 'select'");

    auto syncSelectBody = [&](std::vector<StmtPtr>& outBody) {
        while (!check(TokenKind::Case) && !check(TokenKind::Default) &&
               !check(TokenKind::RBrace) && !check(TokenKind::Eof)) {
            auto iterOff = current_.location.offset;
            if (auto st = parseStmt()) {
                outBody.push_back(std::move(st));
            } else {
                while (!check(TokenKind::Eof) && !check(TokenKind::Semicolon) &&
                       !check(TokenKind::RBrace) && !check(TokenKind::Case) &&
                       !check(TokenKind::Default)) {
                    advance();
                }
                if (check(TokenKind::Semicolon)) advance();
                else if (!check(TokenKind::Eof) && !check(TokenKind::RBrace) &&
                         !check(TokenKind::Case) && !check(TokenKind::Default) &&
                         current_.location.offset == iterOff) {
                    advance();
                }
            }
        }
    };

    std::vector<SelectCase> cases;
    std::vector<StmtPtr> defaultBody;
    bool hasDefault = false;

    while (!check(TokenKind::RBrace) && !check(TokenKind::Eof)) {
        if (match(TokenKind::Case)) {
            SelectCase sc;
            sc.loc = current_.location;
            sc.condition = parseExpr();
            expect(TokenKind::Colon, "expected ':' after case condition");
            syncSelectBody(sc.body);
            cases.push_back(std::move(sc));
        } else if (match(TokenKind::Default)) {
            hasDefault = true;
            expect(TokenKind::Colon, "expected ':' after 'default'");
            syncSelectBody(defaultBody);
        } else {
            error("expected 'case' or 'default' inside 'select' block");
        }
    }
    expect(TokenKind::RBrace, "expected '}' after select cases");
    return std::make_unique<SelectStmt>(std::move(cases), std::move(defaultBody), hasDefault, loc);
}

StmtPtr Parser::parseMatchStmt() {
    auto loc = current_.location;
    advance(); // consume 'match'
    auto target = parseExpr();

    expect(TokenKind::LBrace, "expected '{' after match target");
    std::vector<MatchCase> cases;
    while (!check(TokenKind::RBrace) && !check(TokenKind::Eof)) {
        auto iterOff = current_.location.offset;
        cases.push_back(parseMatchCase());
        if (!check(TokenKind::Eof) && !check(TokenKind::RBrace) && current_.location.offset == iterOff) {
            advance();
        }
    }
    expect(TokenKind::RBrace, "expected '}' after match cases");

    return std::make_unique<MatchStmt>(std::move(target), std::move(cases), loc);
}

ExprPtr Parser::parseMatchExpr() {
    auto loc = current_.location;
    advance(); // consume 'match'
    auto target = parseExpr();

    expect(TokenKind::LBrace, "expected '{' after match target");
    std::vector<MatchCase> cases;
    while (!check(TokenKind::RBrace) && !check(TokenKind::Eof)) {
        auto iterOff = current_.location.offset;
        cases.push_back(parseMatchCase());
        if (!check(TokenKind::Eof) && !check(TokenKind::RBrace) && current_.location.offset == iterOff) {
            advance();
        }
    }
    expect(TokenKind::RBrace, "expected '}' after match cases");

    return std::make_unique<MatchExpr>(std::move(target), std::move(cases), loc);
}

MatchPattern Parser::parseMatchPattern() {
    MatchPattern pat;
    pat.loc = current_.location;

    // Wildcard '_'
    if (check(TokenKind::Identifier) && current_.text == "_") {
        advance();
        pat.kind = MatchPatternKind::Wildcard;
        return pat;
    }

    // Negative numeric literal (-42, -3.14)
    if (match(TokenKind::Minus)) {
        if (check(TokenKind::IntLiteral)) {
            int64_t v = current_.intValue();
            advance();
            int64_t neg = static_cast<int64_t>(0ULL - static_cast<uint64_t>(v));
            pat.kind = MatchPatternKind::Literal;
            pat.literalExpr = std::make_unique<IntLiteralExpr>(neg, pat.loc);
            return pat;
        }
        if (check(TokenKind::FloatLiteral)) {
            double v = current_.floatValue();
            bool isSingle = !current_.text.empty() &&
                            (current_.text.back() == 'f' || current_.text.back() == 'F' ||
                             current_.text.ends_with("f32"));
            advance();
            pat.kind = MatchPatternKind::Literal;
            pat.literalExpr = std::make_unique<FloatLiteralExpr>(-v, pat.loc, isSingle);
            return pat;
        }
        diag_.report(current_.location, Severity::Error, "expected numeric literal after '-' in match pattern");
        hadError_ = true;
        pat.kind = MatchPatternKind::Wildcard;
        return pat;
    }

    // Literals (including null)
    if (check(TokenKind::IntLiteral) || check(TokenKind::FloatLiteral) ||
        check(TokenKind::StringLiteral) || check(TokenKind::CharLiteral) ||
        check(TokenKind::True) || check(TokenKind::False) || check(TokenKind::Null)) {
        pat.kind = MatchPatternKind::Literal;
        pat.literalExpr = parsePrimary();
        return pat;
    }

    // Identifier: Enum::Variant, Variant(bindings), or variable binding
    if (check(TokenKind::Identifier)) {
        std::string firstId = std::string(current_.text);
        advance();

        if (match(TokenKind::ColonColon)) {
            // Must be Enum::Variant
            pat.kind = MatchPatternKind::Variant;
            pat.enumName = std::move(firstId);
            pat.variantName = parseIdentifier("expected variant name after '::'");
            if (match(TokenKind::LParen)) {
                while (!check(TokenKind::RParen) && !check(TokenKind::Eof)) {
                    pat.bindings.push_back(parseIdentifier("expected binding variable name"));
                    if (!match(TokenKind::Comma)) break;
                }
                expect(TokenKind::RParen, "expected ')' after pattern bindings");
            }
            return pat;
        }

        if (match(TokenKind::LParen)) {
            // Variant with payload: Variant(bindings)
            pat.kind = MatchPatternKind::Variant;
            pat.variantName = std::move(firstId);
            while (!check(TokenKind::RParen) && !check(TokenKind::Eof)) {
                pat.bindings.push_back(parseIdentifier("expected binding variable name"));
                if (!match(TokenKind::Comma)) break;
            }
            expect(TokenKind::RParen, "expected ')' after pattern bindings");
            return pat;
        }

        // Check if firstId starts with uppercase: variant name
        if (!firstId.empty() && std::isupper(static_cast<unsigned char>(firstId[0]))) {
            pat.kind = MatchPatternKind::Variant;
            pat.variantName = std::move(firstId);
            return pat;
        }

        // Otherwise, variable binding pattern 'x'
        pat.kind = MatchPatternKind::Binding;
        pat.bindings.push_back(std::move(firstId));
        return pat;
    }

    diag_.report(current_.location, Severity::Error, "expected pattern in match case");
    hadError_ = true;
    pat.kind = MatchPatternKind::Wildcard;
    return pat;
}

MatchCase Parser::parseMatchCase() {
    MatchCase c;
    c.loc = current_.location;
    c.pattern = parseMatchPattern();

    // Optional guard: if (cond)
    if (match(TokenKind::If)) {
        expect(TokenKind::LParen, "expected '(' after 'if' in match guard");
        c.guard = parseExpr();
        expect(TokenKind::RParen, "expected ')' after match guard condition");
    }

    expect(TokenKind::FatArrow, "expected '=>' after pattern");

    if (check(TokenKind::LBrace)) {
        c.body = parseBlock();
        match(TokenKind::Comma); // optional trailing comma
    } else {
        auto exprLoc = current_.location;
        auto expr = parseExpr();
        if (check(TokenKind::Semicolon)) {
            advance();
        } else {
            match(TokenKind::Comma);
        }
        c.body = std::make_unique<ExprStmt>(std::move(expr), exprLoc);
    }
    return c;
}

// Expressions (precedence climbing)

ExprPtr Parser::parseExpr() {
    if (++exprDepth_ > MAX_EXPR_DEPTH) {
        --exprDepth_;
        error("expression nesting depth exceeds maximum supported limit of " +
              std::to_string(MAX_EXPR_DEPTH));
    }
    struct ExprDepthScope {
        int& d;
        ~ExprDepthScope() { --d; }
    } scope{exprDepth_};

    return parseAssignment();
}

ExprPtr Parser::parseAssignment() {
    auto expr = parseConditional();
    if (!expr) return nullptr;

    auto mapAssignOp = [](TokenKind k) -> std::optional<AssignOp> {
        switch (k) {
            case TokenKind::Eq:        return AssignOp::Assign;
            case TokenKind::PlusEq:    return AssignOp::AddAssign;
            case TokenKind::MinusEq:   return AssignOp::SubAssign;
            case TokenKind::StarEq:    return AssignOp::MulAssign;
            case TokenKind::SlashEq:   return AssignOp::DivAssign;
            case TokenKind::PercentEq: return AssignOp::ModAssign;
            case TokenKind::AmpEq:     return AssignOp::AndAssign;
            case TokenKind::PipeEq:    return AssignOp::OrAssign;
            case TokenKind::CaretEq:   return AssignOp::XorAssign;
            case TokenKind::LtLtEq:    return AssignOp::ShlAssign;
            case TokenKind::GtGtEq:    return AssignOp::ShrAssign;
            default: return std::nullopt;
        }
    };

    auto op = mapAssignOp(current_.kind);
    if (op) {
        auto loc = current_.location;
        advance();
        auto rhs = parseAssignment(); // right-associative
        return std::make_unique<AssignExpr>(*op, std::move(expr),
                                             std::move(rhs), loc);
    }

    return expr;
}

ExprPtr Parser::parseConditional() {
    auto expr = parseLogicOr();
    if (!expr) return nullptr;
    if (check(TokenKind::Question)) {
        auto loc = current_.location;
        advance(); // consume '?'
        ExprPtr thenExpr;
        {
            struct TernaryScope {
                int& d;
                explicit TernaryScope(int& depth) : d(depth) { ++d; }
                ~TernaryScope() { --d; }
            } tScope(ternaryThenDepth_);
            thenExpr = parseExpr();
        }
        expect(TokenKind::Colon, "expected ':' in ternary conditional operator");
        auto elseExpr = parseConditional(); // right-associative
        return std::make_unique<TernaryExpr>(std::move(expr), std::move(thenExpr), std::move(elseExpr), loc);
    }
    return expr;
}

ExprPtr Parser::parseLogicOr() {
    auto expr = parseLogicAnd();
    if (!expr) return nullptr;
    while (check(TokenKind::PipePipe)) {
        auto loc = current_.location;
        advance();
        auto rhs = parseLogicAnd();
        expr = std::make_unique<BinaryExpr>(BinaryOp::Or, std::move(expr),
                                             std::move(rhs), loc);
    }
    return expr;
}

ExprPtr Parser::parseLogicAnd() {
    auto expr = parseComparison();
    if (!expr) return nullptr;
    while (check(TokenKind::AmpAmp)) {
        auto loc = current_.location;
        advance();
        auto rhs = parseComparison();
        expr = std::make_unique<BinaryExpr>(BinaryOp::And, std::move(expr),
                                             std::move(rhs), loc);
    }
    return expr;
}

ExprPtr Parser::parseComparison() {
    auto expr = parseRelational();
    if (!expr) return nullptr;

    while (check(TokenKind::EqEq) || check(TokenKind::BangEq)) {
        auto loc = current_.location;
        BinaryOp op = check(TokenKind::EqEq) ? BinaryOp::EqEq : BinaryOp::NotEq;
        advance();
        auto rhs = parseRelational();
        expr = std::make_unique<BinaryExpr>(op, std::move(expr),
                                             std::move(rhs), loc);
    }
    return expr;
}

ExprPtr Parser::parseRelational() {
    auto expr = parseBitOr();
    if (!expr) return nullptr;

    while (check(TokenKind::Lt) || check(TokenKind::Gt) ||
           check(TokenKind::LtEq) || check(TokenKind::GtEq)) {
        auto loc = current_.location;
        BinaryOp op = BinaryOp::Lt;
        if (check(TokenKind::Lt)) op = BinaryOp::Lt;
        else if (check(TokenKind::Gt)) op = BinaryOp::Gt;
        else if (check(TokenKind::LtEq)) op = BinaryOp::LtEq;
        else if (check(TokenKind::GtEq)) op = BinaryOp::GtEq;
        advance();
        auto rhs = parseBitOr();
        expr = std::make_unique<BinaryExpr>(op, std::move(expr),
                                             std::move(rhs), loc);
    }
    return expr;
}

ExprPtr Parser::parseBitOr() {
    auto expr = parseBitXor();
    if (!expr) return nullptr;
    while (check(TokenKind::Pipe)) {
        auto loc = current_.location;
        advance();
        auto rhs = parseBitXor();
        expr = std::make_unique<BinaryExpr>(BinaryOp::BitOr, std::move(expr),
                                             std::move(rhs), loc);
    }
    return expr;
}

ExprPtr Parser::parseBitXor() {
    auto expr = parseBitAnd();
    if (!expr) return nullptr;
    while (check(TokenKind::Caret)) {
        auto loc = current_.location;
        advance();
        auto rhs = parseBitAnd();
        expr = std::make_unique<BinaryExpr>(BinaryOp::BitXor, std::move(expr),
                                             std::move(rhs), loc);
    }
    return expr;
}

ExprPtr Parser::parseBitAnd() {
    auto expr = parseShift();
    if (!expr) return nullptr;
    while (check(TokenKind::Amp)) {
        auto loc = current_.location;
        advance();
        auto rhs = parseShift();
        expr = std::make_unique<BinaryExpr>(BinaryOp::BitAnd, std::move(expr),
                                             std::move(rhs), loc);
    }
    return expr;
}

ExprPtr Parser::parseShift() {
    auto expr = parseAddSub();
    if (!expr) return nullptr;
    while (check(TokenKind::LtLt) || check(TokenKind::GtGt)) {
        auto loc = current_.location;
        auto op = check(TokenKind::LtLt) ? BinaryOp::Shl : BinaryOp::Shr;
        advance();
        auto rhs = parseAddSub();
        expr = std::make_unique<BinaryExpr>(op, std::move(expr),
                                             std::move(rhs), loc);
    }
    return expr;
}

ExprPtr Parser::parseAddSub() {
    auto expr = parseMulDiv();
    if (!expr) return nullptr;
    while (check(TokenKind::Plus) || check(TokenKind::Minus)) {
        auto loc = current_.location;
        auto op = check(TokenKind::Plus) ? BinaryOp::Add : BinaryOp::Sub;
        advance();
        auto rhs = parseMulDiv();
        expr = std::make_unique<BinaryExpr>(op, std::move(expr),
                                             std::move(rhs), loc);
    }
    return expr;
}

ExprPtr Parser::parseMulDiv() {
    auto expr = parseUnary();
    if (!expr) return nullptr;
    while (check(TokenKind::Star) || check(TokenKind::Slash) || check(TokenKind::Percent)) {
        auto loc = current_.location;
        BinaryOp op;
        if (check(TokenKind::Star)) op = BinaryOp::Mul;
        else if (check(TokenKind::Slash)) op = BinaryOp::Div;
        else op = BinaryOp::Mod;
        advance();
        auto rhs = parseUnary();
        expr = std::make_unique<BinaryExpr>(op, std::move(expr),
                                             std::move(rhs), loc);
    }
    return expr;
}

ExprPtr Parser::parseUnary() {
    struct UnaryPrefix {
        UnaryOp op;
        bool isAwait = false;
        SourceLocation loc;
    };
    std::vector<UnaryPrefix> ops;

    while (true) {
        if (ops.size() + exprDepth_ > MAX_EXPR_DEPTH) {
            diag_.report(current_.location, Severity::Error,
                         "expression nesting depth exceeds maximum supported limit of " +
                         std::to_string(MAX_EXPR_DEPTH));
            hadError_ = true;
            return nullptr;
        }
        auto loc = current_.location;
        if (check(TokenKind::Await)) {
            advance();
            ops.push_back({UnaryOp::Neg, true, loc});
        } else if (check(TokenKind::PlusPlus)) {
            advance();
            ops.push_back({UnaryOp::PreInc, false, loc});
        } else if (check(TokenKind::MinusMinus)) {
            advance();
            ops.push_back({UnaryOp::PreDec, false, loc});
        } else if (check(TokenKind::Minus)) {
            advance();
            ops.push_back({UnaryOp::Neg, false, loc});
        } else if (check(TokenKind::Bang)) {
            advance();
            ops.push_back({UnaryOp::Not, false, loc});
        } else if (check(TokenKind::Tilde)) {
            advance();
            ops.push_back({UnaryOp::BitNot, false, loc});
        } else if (check(TokenKind::Amp)) {
            advance();
            ops.push_back({UnaryOp::AddrOf, false, loc});
        } else if (check(TokenKind::Star)) {
            advance();
            ops.push_back({UnaryOp::Deref, false, loc});
        } else {
            break;
        }
    }

    // C-style casts and compound literals are handled in parsePrimary() via isCastAhead().
    if (check(TokenKind::LParen) && isTypeName()) {
    }

    auto expr = parsePostfix();
    if (!expr) return nullptr;

    for (auto it = ops.rbegin(); it != ops.rend(); ++it) {
        if (it->isAwait) {
            expr = std::make_unique<AwaitExpr>(std::move(expr), it->loc);
        } else {
            expr = std::make_unique<UnaryExpr>(it->op, std::move(expr), it->loc);
        }
    }
    return expr;
}

ExprPtr Parser::parsePostfix() {
    auto expr = parsePrimary();
    if (!expr) return nullptr;

    while (true) {
        auto loc = current_.location;
        // Generic function or method call: foo<T, U>(args) or obj.method<T, U>(args)
        if (check(TokenKind::Lt) && (expr->kind == ExprKind::Identifier || expr->kind == ExprKind::Field) && isGenericCallLookahead()) {
            advance(); // consume '<'
            std::vector<TypePtr> typeArgs;
            while (!check(TokenKind::Gt) && !check(TokenKind::GtGt) && !check(TokenKind::Eof)) {
                typeArgs.push_back(parseType());
                if (!match(TokenKind::Comma)) break;
            }
            expectClosingAngle("expected '>' after type arguments");
            if (check(TokenKind::LParen)) {
                advance(); // consume '('
                std::vector<ExprPtr> args;
                if (!check(TokenKind::RParen)) {
                    do {
                        args.push_back(parseExpr());
                    } while (match(TokenKind::Comma));
                }
                expect(TokenKind::RParen, "expected ')'");

                if (expr->kind == ExprKind::Field) {
                    auto fe = static_cast<FieldExpr*>(expr.get());
                    expr = std::make_unique<MethodCallExpr>(
                        std::move(fe->object), fe->fieldName, std::move(typeArgs), std::move(args), fe->isArrow, loc);
                } else {
                    auto callee = static_cast<IdentifierExpr*>(expr.get())->name;
                    expr = std::make_unique<CallExpr>(std::move(callee), std::move(typeArgs), std::move(args), loc);
                }
                continue;
            }
        }
        if (check(TokenKind::LParen)) {
            advance();
            std::vector<ExprPtr> args;
            if (!check(TokenKind::RParen)) {
                do {
                    args.push_back(parseExpr());
                } while (match(TokenKind::Comma));
            }
            expect(TokenKind::RParen, "expected ')'");

            // Dispatch Field -> MethodCallExpr, Identifier -> direct CallExpr, else indirect call.
            if (expr->kind == ExprKind::Field) {
                auto fe = static_cast<FieldExpr*>(expr.get());
                expr = std::make_unique<MethodCallExpr>(
                    std::move(fe->object), fe->fieldName, std::move(args), fe->isArrow, loc);
            } else if (expr->kind == ExprKind::Identifier) {
                auto callee = static_cast<IdentifierExpr*>(expr.get())->name;
                expr = std::make_unique<CallExpr>(std::move(callee),
                                                   std::move(args), loc);
            } else {
                expr = std::make_unique<CallExpr>(std::move(expr),
                                                   std::move(args), loc);
            }
        }
        else if (check(TokenKind::LBracket)) {
            advance();
            ExprPtr index = nullptr;
            if (match(TokenKind::DotDot)) {
                // [..] or [..end]
                ExprPtr end = nullptr;
                if (!check(TokenKind::RBracket)) {
                    end = parseExpr();
                }
                index = std::make_unique<RangeExpr>(nullptr, std::move(end), loc);
            } else {
                auto first = parseExpr();
                if (match(TokenKind::DotDot)) {
                    // [start..] or [start..end]
                    ExprPtr end = nullptr;
                    if (!check(TokenKind::RBracket)) {
                        end = parseExpr();
                    }
                    index = std::make_unique<RangeExpr>(std::move(first), std::move(end), loc);
                } else {
                    index = std::move(first);
                }
            }
            expect(TokenKind::RBracket, "expected ']'");
            expr = std::make_unique<IndexExpr>(std::move(expr),
                                                std::move(index), loc);
        }
        else if (check(TokenKind::Dot)) {
            advance();
            if (check(TokenKind::IntLiteral)) {
                size_t idx = static_cast<size_t>(current_.intValue());
                advance();
                expr = std::make_unique<TupleIndexExpr>(std::move(expr), idx, loc);
            } else if (check(TokenKind::FloatLiteral)) {
                // Chained tuple index like `t.0.1` lexes `0.1` as a FloatLiteral; split into two steps.
                std::string_view txt = current_.text;
                auto dotPos = txt.find('.');
                bool validNested = (dotPos != std::string_view::npos && dotPos > 0 && dotPos + 1 < txt.size());
                if (validNested) {
                    for (size_t i = 0; i < dotPos; ++i) {
                        if (!std::isdigit(static_cast<unsigned char>(txt[i]))) { validNested = false; break; }
                    }
                    for (size_t i = dotPos + 1; i < txt.size(); ++i) {
                        if (!std::isdigit(static_cast<unsigned char>(txt[i]))) { validNested = false; break; }
                    }
                }
                if (validNested) {
                    size_t idx1 = 0, idx2 = 0;
                    auto sv1 = txt.substr(0, dotPos);
                    auto sv2 = txt.substr(dotPos + 1);
                    auto [p1, ec1] = std::from_chars(sv1.data(), sv1.data() + sv1.size(), idx1);
                    auto [p2, ec2] = std::from_chars(sv2.data(), sv2.data() + sv2.size(), idx2);
                    if (ec1 == std::errc() && p1 == sv1.data() + sv1.size() &&
                        ec2 == std::errc() && p2 == sv2.data() + sv2.size()) {
                        advance();
                        expr = std::make_unique<TupleIndexExpr>(std::move(expr), idx1, loc);
                        expr = std::make_unique<TupleIndexExpr>(std::move(expr), idx2, loc);
                        continue;
                    }
                }
                diag_.report(current_.location, Severity::Error, "expected field name");
                hadError_ = true;
                advance();
            } else {
                auto field = parseIdentifier("expected field name");
                expr = std::make_unique<FieldExpr>(std::move(expr),
                                                    std::move(field), false, loc);
            }
        }
        else if (check(TokenKind::Arrow)) {
            advance();
            auto field = parseIdentifier("expected field name");
            expr = std::make_unique<FieldExpr>(std::move(expr),
                                                std::move(field), true, loc);
        }
        else if (check(TokenKind::PlusPlus)) {
            advance();
            expr = std::make_unique<UnaryExpr>(UnaryOp::PostInc,
                                                std::move(expr), loc);
        }
        else if (check(TokenKind::MinusMinus)) {
            advance();
            expr = std::make_unique<UnaryExpr>(UnaryOp::PostDec,
                                                std::move(expr), loc);
        }
        else if (check(TokenKind::Question)) {
            auto nextK = lex_.peek().kind;
            bool isUnambigStarter = (nextK == TokenKind::Identifier ||
                                     nextK == TokenKind::IntLiteral ||
                                     nextK == TokenKind::FloatLiteral ||
                                     nextK == TokenKind::StringLiteral ||
                                     nextK == TokenKind::CharLiteral ||
                                     nextK == TokenKind::True ||
                                     nextK == TokenKind::False ||
                                     nextK == TokenKind::LParen ||
                                     nextK == TokenKind::LBracket ||
                                     nextK == TokenKind::LBrace ||
                                     nextK == TokenKind::Bang ||
                                     nextK == TokenKind::Tilde ||
                                     nextK == TokenKind::PlusPlus ||
                                     nextK == TokenKind::MinusMinus ||
                                     nextK == TokenKind::Await ||
                                     nextK == TokenKind::Match ||
                                     nextK == TokenKind::This ||
                                     nextK == TokenKind::Fn ||
                                     nextK == TokenKind::Float4 ||
                                     nextK == TokenKind::Float8 ||
                                     nextK == TokenKind::Int4 ||
                                     nextK == TokenKind::Int8 ||
                                     nextK == TokenKind::Int16 ||
                                     nextK == TokenKind::Min ||
                                     nextK == TokenKind::Max ||
                                     nextK == TokenKind::Handle ||
                                     nextK == TokenKind::Slab ||
                                     nextK == TokenKind::Null);
            if (isUnambigStarter) {
                break;
            }
            if (nextK == TokenKind::Minus || nextK == TokenKind::Star || nextK == TokenKind::Amp) {
                // Disambiguate `f()? * 2` (TryExpr) vs `cond ? *p : q` (TernaryExpr) by counting ':' past ternaryThenDepth_.
                int pDepth = 0, bDepth = 0, cDepth = 0;
                int colonCount = 0;
                size_t scan = 1;
                while (scan < 128) {
                    auto tk = lex_.peek(scan).kind;
                    if (tk == TokenKind::Eof) break;
                    if (pDepth == 0 && bDepth == 0 && cDepth == 0) {
                        if (tk == TokenKind::Semicolon || tk == TokenKind::Comma ||
                            tk == TokenKind::RParen || tk == TokenKind::RBracket ||
                            tk == TokenKind::RBrace) {
                            break;
                        }
                        if (tk == TokenKind::Colon) {
                            colonCount++;
                        }
                    }
                    if (tk == TokenKind::LParen) pDepth++;
                    else if (tk == TokenKind::RParen && pDepth > 0) pDepth--;
                    else if (tk == TokenKind::LBracket) bDepth++;
                    else if (tk == TokenKind::RBracket && bDepth > 0) bDepth--;
                    else if (tk == TokenKind::LBrace) cDepth++;
                    else if (tk == TokenKind::RBrace && cDepth > 0) cDepth--;
                    scan++;
                }
                if (colonCount > ternaryThenDepth_) {
                    break;
                }
            }
            advance();
            expr = std::make_unique<TryExpr>(std::move(expr), loc);
        }
        else {
            break;
        }
    }

    return expr;
}

bool Parser::isLambdaAhead() {
    if (check(TokenKind::Fn) && lex_.peek(0).kind == TokenKind::LParen) {
        return true;
    }
    if (!check(TokenKind::LParen)) return false;
    int depth = 1;
    size_t idx = 0;
    while (depth > 0 && idx < 64) {
        auto tk = lex_.peek(idx).kind;
        if (tk == TokenKind::Eof || tk == TokenKind::Semicolon || tk == TokenKind::LBrace || tk == TokenKind::RBrace) return false;
        if (tk == TokenKind::LParen) depth++;
        else if (tk == TokenKind::RParen) {
            depth--;
            if (depth == 0) {
                auto after = lex_.peek(idx + 1).kind;
                if (after == TokenKind::FatArrow) return true;
                if (after == TokenKind::Arrow) {
                    size_t j = idx + 2;
                    int angleD = 0, parenD = 0, brackD = 0;
                    while (j < 64) {
                        auto tk2 = lex_.peek(j).kind;
                        if (tk2 == TokenKind::FatArrow && parenD == 0 && angleD == 0 && brackD == 0) return true;
                        if (tk2 == TokenKind::Eof || tk2 == TokenKind::Semicolon ||
                            tk2 == TokenKind::LBrace || tk2 == TokenKind::RBrace ||
                            tk2 == TokenKind::Eq || tk2 == TokenKind::EqEq ||
                            tk2 == TokenKind::BangEq || tk2 == TokenKind::LtEq ||
                            tk2 == TokenKind::GtEq || tk2 == TokenKind::AmpAmp ||
                            tk2 == TokenKind::PipePipe || tk2 == TokenKind::Plus ||
                            tk2 == TokenKind::Slash || tk2 == TokenKind::Percent ||
                            tk2 == TokenKind::Question) {
                            return false;
                        }
                        if (tk2 == TokenKind::LParen) parenD++;
                        else if (tk2 == TokenKind::RParen) {
                            if (parenD == 0) return false;
                            parenD--;
                        } else if (tk2 == TokenKind::LBracket) brackD++;
                        else if (tk2 == TokenKind::RBracket) {
                            if (brackD == 0) return false;
                            brackD--;
                        } else if (tk2 == TokenKind::Lt) {
                            angleD++;
                        } else if (tk2 == TokenKind::Gt) {
                            if (angleD == 0) return false;
                            angleD--;
                        } else if (tk2 == TokenKind::GtGt) {
                            if (angleD < 2) return false;
                            angleD -= 2;
                        }
                        j++;
                    }
                }
                return false;
            }
        }
        idx++;
    }
    return false;
}

ExprPtr Parser::parseLambda() {
    auto loc = current_.location;
    if (match(TokenKind::Fn)) {
        // consumed 'fn'
    }
    expect(TokenKind::LParen, "expected '(' in lambda parameter list");
    std::vector<ParamDecl> params;
    if (!check(TokenKind::RParen)) {
        do {
            auto pLoc = current_.location;
            TypePtr pType = nullptr;
            std::string pName;
            bool isConst = match(TokenKind::Const);
            bool isArray = false;
            ExprPtr arraySize = nullptr;

            if (isTypeName()) {
                pType = parseType();
                if (isConst && pType && pType->kind == TypeNodeKind::Reference) {
                    static_cast<ReferenceTypeNode*>(pType.get())->isConst = true;
                }
                if (pType && pType->kind == TypeNodeKind::Array) {
                    auto at = static_cast<ArrayTypeNode*>(pType.get());
                    isArray = true;
                    arraySize = std::move(at->sizeExpr);
                    if (at->isConst) isConst = true;
                    pType = std::move(at->elementType);
                }
                pName = parseIdentifier("expected parameter name");
                std::vector<ExprPtr> gDims;
                while (check(TokenKind::LBracket)) {
                    advance();
                    ExprPtr sz = nullptr;
                    if (!check(TokenKind::RBracket)) {
                        sz = parseExpr();
                    }
                    expect(TokenKind::RBracket, "expected ']'");
                    gDims.push_back(std::move(sz));
                }
                if (!gDims.empty()) {
                    isArray = true;
                    arraySize = std::move(gDims[0]);
                    for (size_t k = gDims.size(); k-- > 1;) {
                        pType = std::make_unique<ArrayTypeNode>(std::move(pType), std::move(gDims[k]), pLoc, isConst);
                    }
                }
            } else {
                pName = parseIdentifier("expected parameter name");
                pType = std::make_unique<AutoTypeNode>(pLoc);
            }

            ExprPtr defVal = nullptr;
            if (match(TokenKind::Eq)) {
                defVal = parseExpr();
            }

            ParamDecl param;
            param.type = std::move(pType);
            param.name = std::move(pName);
            param.isConst = isConst;
            param.isArray = isArray;
            param.arraySize = std::move(arraySize);
            param.loc = pLoc;
            param.defaultValue = std::move(defVal);
            params.push_back(std::move(param));
        } while (match(TokenKind::Comma));
    }
    expect(TokenKind::RParen, "expected ')' after lambda parameter list");

    TypePtr retType = nullptr;
    if (match(TokenKind::Arrow)) {
        retType = parseType();
    }

    expect(TokenKind::FatArrow, "expected '=>' in lambda expression");

    ExprPtr exprBody = nullptr;
    std::unique_ptr<BlockStmt> blockBody = nullptr;

    if (check(TokenKind::LBrace)) {
        blockBody = parseBlock();
        if (!blockBody) blockBody = std::make_unique<BlockStmt>(std::vector<StmtPtr>{}, loc);
    } else {
        exprBody = parseExpr();
    }

    return std::make_unique<LambdaExpr>(std::move(params), std::move(retType),
                                        std::move(exprBody), std::move(blockBody), loc);
}

ExprPtr Parser::parsePrimary() {
    auto loc = current_.location;

    // Match expression
    if (check(TokenKind::Match)) {
        return parseMatchExpr();
    }

    // sizeof(Type) or sizeof(expr)
    if (check(TokenKind::Sizeof)) {
        advance(); // consume 'sizeof'
        if (match(TokenKind::LParen)) {
            bool isSizeofType = isTypeName();
            if (!isSizeofType && check(TokenKind::Identifier) && knownTypes_.contains(current_.text)) {
                auto nextK = lex_.peek().kind;
                if (nextK == TokenKind::RParen || nextK == TokenKind::Star ||
                    nextK == TokenKind::Amp || nextK == TokenKind::LBracket ||
                    nextK == TokenKind::Lt) {
                    isSizeofType = true;
                }
            }
            if (isSizeofType) {
                auto ty = parseType();
                expect(TokenKind::RParen, "expected ')' after type in sizeof");
                return std::make_unique<SizeofExpr>(std::move(ty), loc);
            }
            auto expr = parseExpr();
            expect(TokenKind::RParen, "expected ')' after expression in sizeof");
            return std::make_unique<SizeofExpr>(std::move(expr), loc);
        }
        auto expr = parseUnary();
        return std::make_unique<SizeofExpr>(std::move(expr), loc);
    }

    // Integer literal
    if (check(TokenKind::IntLiteral)) {
        auto val = current_.intValue();
        advance();
        return std::make_unique<IntLiteralExpr>(val, loc);
    }

    // Float literal
    if (check(TokenKind::FloatLiteral)) {
        auto val = current_.floatValue();
        bool isSingle = false;
        if (!current_.text.empty()) {
            char last = current_.text.back();
            if (last == 'f' || last == 'F' || current_.text.ends_with("f32")) {
                isSingle = true;
            }
        }
        advance();
        return std::make_unique<FloatLiteralExpr>(val, loc, isSingle);
    }

    // Bool literals
    if (check(TokenKind::True)) {
        advance();
        return std::make_unique<BoolLiteralExpr>(true, loc);
    }
    if (check(TokenKind::False)) {
        advance();
        return std::make_unique<BoolLiteralExpr>(false, loc);
    }

    // Null literal
    if (match(TokenKind::Null)) {
        return std::make_unique<IntLiteralExpr>(0, loc);
    }

    // String literal
    if (check(TokenKind::StringLiteral)) {
        auto val = current_.stringValue();
        advance();
        return std::make_unique<StringLiteralExpr>(std::move(val), loc);
    }

    // Char literal (decoded from UTF-8 into a single Unicode codepoint IntLiteralExpr)
    if (check(TokenKind::CharLiteral)) {
        auto val = current_.stringValue();
        advance();
        int64_t code = 0;
        if (!val.empty()) {
            unsigned char b0 = static_cast<unsigned char>(val[0]);
            if (b0 < 0x80) {
                code = b0;
            } else if ((b0 & 0xE0) == 0xC0 && val.size() >= 2) {
                code = ((b0 & 0x1F) << 6) | (static_cast<unsigned char>(val[1]) & 0x3F);
            } else if ((b0 & 0xF0) == 0xE0 && val.size() >= 3) {
                code = ((b0 & 0x0F) << 12) |
                       ((static_cast<unsigned char>(val[1]) & 0x3F) << 6) |
                       (static_cast<unsigned char>(val[2]) & 0x3F);
            } else if ((b0 & 0xF8) == 0xF0 && val.size() >= 4) {
                code = ((b0 & 0x07) << 18) |
                       ((static_cast<unsigned char>(val[1]) & 0x3F) << 12) |
                       ((static_cast<unsigned char>(val[2]) & 0x3F) << 6) |
                       (static_cast<unsigned char>(val[3]) & 0x3F);
            } else {
                code = b0;
            }
        }
        return std::make_unique<IntLiteralExpr>(code, loc);
    }

    // 'this' expression
    if (match(TokenKind::This)) {
        return std::make_unique<ThisExpr>(loc);
    }

    // SIMD vector constructors: float4(...), float8(...), int4(...), int8(...), int16(...)
    if (check(TokenKind::Float4) || check(TokenKind::Float8) ||
        check(TokenKind::Int4) || check(TokenKind::Int8) || check(TokenKind::Int16)) {
        std::string typeName(current_.text);
        advance();
        if (match(TokenKind::LParen)) {
            std::vector<ExprPtr> args;
            if (!check(TokenKind::RParen)) {
                do {
                    args.push_back(parseExpr());
                } while (match(TokenKind::Comma));
            }
            expect(TokenKind::RParen, "expected ')' after " + typeName + " constructor arguments");
            return std::make_unique<ConstructExpr>(typeName, std::move(args), loc);
        } else {
            diag_.report(loc, Severity::Error, "expected '(' after SIMD vector type name");
            return std::make_unique<IntLiteralExpr>(0, loc);
        }
    }

    // Handle<T>(...) and Slab<T>(...) constructor expressions
    if (check(TokenKind::Handle) || check(TokenKind::Slab)) {
        std::string typeName(current_.text);
        advance();
        std::vector<TypePtr> typeArgs;
        if (match(TokenKind::Lt)) {
            while (!check(TokenKind::Gt) && !check(TokenKind::GtGt) && !check(TokenKind::Eof)) {
                typeArgs.push_back(parseType());
                if (!match(TokenKind::Comma)) break;
            }
            expectClosingAngle("expected '>' after " + typeName + " type arguments");
        }
        if (match(TokenKind::LParen)) {
            std::vector<ExprPtr> args;
            if (!check(TokenKind::RParen)) {
                do {
                    args.push_back(parseExpr());
                } while (match(TokenKind::Comma));
            }
            expect(TokenKind::RParen, "expected ')' after " + typeName + " constructor arguments");
            auto ce = std::make_unique<ConstructExpr>(std::move(typeName), std::move(args), loc);
            ce->typeArgs = std::move(typeArgs);
            return ce;
        }
        return std::make_unique<IdentifierExpr>(std::move(typeName), loc);
    }

    // Identifier (including contextual keywords used as identifiers and qualified names a::b)
    if (checkIdentifier()) {
        auto name = parseQualifiedIdentifier("");
        return std::make_unique<IdentifierExpr>(std::move(name), loc);
    }

    // Lambda expression
    if (isLambdaAhead()) {
        return parseLambda();
    }

    // Parenthesized expression, C-style cast, or compound literal
    if (check(TokenKind::LParen)) {
        auto parenLoc = current_.location;
        if (isCastAhead()) {
            advance(); // consume '('
            auto castType = parseType();
            expect(TokenKind::RParen, "expected ')' after type");
            if (check(TokenKind::LBrace)) {
                // Compound literal: (Vec2){ 1.0f, 2.0f }
                return parseBracedInitializer(std::move(castType));
            } else {
                // Cast: (int)expr
                auto operand = parseUnary();
                return std::make_unique<CastExpr>(std::move(castType), std::move(operand), parenLoc);
            }
        }

        advance(); // consume '('
        if (check(TokenKind::RParen)) {
            advance();
            return std::make_unique<TupleExpr>(std::vector<ExprPtr>{}, parenLoc);
        }
        auto firstExpr = parseExpr();
        if (!firstExpr) {
            return nullptr;
        }
        if (match(TokenKind::Comma)) {
            std::vector<ExprPtr> elements;
            elements.push_back(std::move(firstExpr));
            if (!check(TokenKind::RParen)) {
                do {
                    elements.push_back(parseExpr());
                } while (match(TokenKind::Comma));
            }
            expect(TokenKind::RParen, "expected ')' after tuple elements");
            return std::make_unique<TupleExpr>(std::move(elements), parenLoc);
        }
        expect(TokenKind::RParen, "expected ')'");
        return firstExpr;
    }

    // Braced initializer { ... }
    if (check(TokenKind::LBrace)) {
        return parseBracedInitializer(nullptr);
    }

    diag_.report(loc, Severity::Error,
                 std::string("unexpected token: '") + std::string(current_.text) + "'");
    hadError_ = true;
    throw std::runtime_error("parse error");
}

ExprPtr Parser::parseBracedInitializer(TypePtr explicitType) {
    auto loc = current_.location;
    expect(TokenKind::LBrace, "expected '{'");
    std::vector<StructInitField> structFields;
    std::vector<ExprPtr> arrayElems;
    bool isStructInit = (explicitType != nullptr && explicitType->kind == TypeNodeKind::Named);

    while (!check(TokenKind::RBrace) && !check(TokenKind::Eof)) {
        auto itemLoc = current_.location;
        if (check(TokenKind::Dot)) {
            isStructInit = true;
            advance(); // consume '.'
            auto fName = parseIdentifier("expected field name in designated initializer");
            expect(TokenKind::Eq, "expected '=' after field name");
            auto val = parseExpr();
            structFields.push_back(StructInitField{std::move(fName), std::move(val), itemLoc});
        } else {
            auto val = parseExpr();
            if (isStructInit) {
                structFields.push_back(StructInitField{"", std::move(val), itemLoc});
            } else {
                arrayElems.push_back(std::move(val));
            }
        }
        if (!match(TokenKind::Comma)) break;
    }
    expect(TokenKind::RBrace, "expected '}'");

    if (isStructInit) {
        if (!arrayElems.empty()) {
            for (auto& el : arrayElems) {
                auto elLoc = el ? el->loc : loc;
                structFields.push_back(StructInitField{"", std::move(el), elLoc});
            }
            arrayElems.clear();
        }
        return std::make_unique<CompoundInitExpr>(std::move(explicitType), std::move(structFields), loc);
    } else {
        return std::make_unique<ArrayInitExpr>(std::move(arrayElems), loc);
    }
}

} // namespace tamarin::parser

