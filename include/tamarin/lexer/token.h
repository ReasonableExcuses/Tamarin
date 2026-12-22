#ifndef TAMARIN_LEXER_TOKEN_H
#define TAMARIN_LEXER_TOKEN_H

// token.h - Token kinds, lexeme records, and literal value storage.

#include "tamarin/source/source_location.h"

#include <cstdint>
#include <string>
#include <string_view>
#include <variant>

namespace tamarin::lexer {

/// Every distinct lexeme class produced by the lexer.
/// Tag, Span, Min, and Max sit in the keyword range [Void, Select] for
/// Token::isKeyword(), though the lexer leaves them to contextual lookup.
enum class TokenKind : uint16_t {
  // Special
  Eof,
  Invalid,
  Identifier,

  // Literals
  IntLiteral,
  FloatLiteral,
  StringLiteral,
  CharLiteral,

  // Keywords - primitive types
  Void,
  Bool,
  Char,
  Byte,
  Short,
  Int,
  Long,
  Unsigned,
  Float,
  Double,
  SizeT,
  PtrdiffT,
  U8,
  U16,
  U32,
  U64,
  U128,
  Usize,
  I8,
  I16,
  I32,
  I64,
  I128,
  Isize,

  // Keywords - native SIMD vectors
  Float4,
  Float8,
  Int4,
  Int8,
  Int16,

  // Keywords - qualifiers and storage class
  Const,
  Static,
  Extern,
  Auto,

  // Keywords - control flow
  If,
  Else,
  While,
  For,
  Do,
  Switch,
  Case,
  Default,
  Break,
  Continue,
  Return,
  Match,

  // Keywords - declarations
  Struct,
  Class,
  Interface,
  Enum,
  Trait,
  Impl,
  Typedef,
  Sizeof,
  Fn,

  // Keywords - OOP and access
  Public,
  Private,
  Protected,
  Virtual,
  Override,
  This,
  Operator,

  // Keywords - literals / values
  Null,
  True,
  False,

  // Keywords - Tamarin extensions
  Import,
  As,
  Region,
  Handle,
  Slab,
  Unsafe,
  Defer,
  Pub,
  Tag,
  Parallel,
  Reduce,
  Async,
  Await,
  TaskScope,
  Spawn,
  Where,
  Cold,
  Span,
  Min,
  Max,
  Atomic,
  Chan,
  Reduction,
  Select,

  // Operators - arithmetic
  Plus,    // +
  Minus,   // -
  Star,    // *
  Slash,   // /
  Percent, // %

  // Operators - bitwise
  Amp,   // &
  Pipe,  // |
  Caret, // ^
  Tilde, // ~
  Bang,  // !

  // Operators - comparison
  Lt,     // <
  Gt,     // >
  LtEq,   // <=
  GtEq,   // >=
  EqEq,   // ==
  BangEq, // !=

  // Operators - logical
  AmpAmp,   // &&
  PipePipe, // ||

  // Operators - assignment
  Eq,        // =
  PlusEq,    // +=
  MinusEq,   // -=
  StarEq,    // *=
  SlashEq,   // /=
  PercentEq, // %=
  AmpEq,     // &=
  PipeEq,    // |=
  CaretEq,   // ^=
  LtLtEq,    // <<=
  GtGtEq,    // >>=

  // Operators - shift
  LtLt, // <<
  GtGt, // >>

  // Operators - increment / decrement
  PlusPlus,   // ++
  MinusMinus, // --

  // Operators - member access
  Arrow,      // ->
  FatArrow,   // =>
  Dot,        // .
  DotDot,     // ..
  Ellipsis,   // ...
  ColonColon, // ::
  Colon,      // :

  // Punctuation
  Semicolon, // ;
  Comma,     // ,
  Question,  // ?
  LParen,    // (
  RParen,    // )
  LBrace,    // {
  RBrace,    // }
  LBracket,  // [
  RBracket,  // ]
  At,        // @
  Hash,      // #
};

/// Parsed literal payload; std::monostate for non-literal tokens.
using LiteralValue = std::variant<std::monostate, int64_t, double, std::string>;

/// A single lexed token with its source slice, location, and optional value.
struct Token {
  TokenKind kind = TokenKind::Eof;
  std::string_view text;   ///< Raw lexeme slice in the source buffer.
  SourceLocation location; ///< Starting position in the source file.
  LiteralValue value;      ///< Parsed value for literal tokens.

  [[nodiscard]] bool is(TokenKind k) const noexcept { return kind == k; }
  [[nodiscard]] bool isNot(TokenKind k) const noexcept { return kind != k; }

  template <typename... Kinds>
  [[nodiscard]] bool isOneOf(Kinds... kinds) const noexcept {
    return (is(kinds) || ...);
  }

  [[nodiscard]] bool isLiteral() const noexcept {
    return isOneOf(TokenKind::IntLiteral, TokenKind::FloatLiteral,
                   TokenKind::StringLiteral, TokenKind::CharLiteral);
  }

  [[nodiscard]] bool isKeyword() const noexcept {
    return kind >= TokenKind::Void && kind <= TokenKind::Select;
  }

  /// Integer payload; throws std::bad_variant_access if not IntLiteral.
  [[nodiscard]] int64_t intValue() const { return std::get<int64_t>(value); }

  /// Floating-point payload; throws std::bad_variant_access if not FloatLiteral.
  [[nodiscard]] double floatValue() const { return std::get<double>(value); }

  /// Decoded text payload; throws std::bad_variant_access if not String/CharLiteral.
  [[nodiscard]] const std::string &stringValue() const {
    return std::get<std::string>(value);
  }
};

/// Human-readable name or spelling for `kind` (e.g. "Identifier", "+", "if").
[[nodiscard]] const char *tokenKindToString(TokenKind kind) noexcept;

} // namespace tamarin::lexer

#endif // TAMARIN_LEXER_TOKEN_H
