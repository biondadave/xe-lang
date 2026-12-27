#pragma once
#include <cstdint>
#include <stdexcept>
#include <string>
#include <vector>

namespace xe {

/// Position in the source, 1-based. Columns count characters, not UTF-8 bytes.
struct Loc {
  int line = 1;
  int col = 1;
};

/// Compilation stops at the first error; the driver turns this into a message.
struct CompileError : std::runtime_error {
  Loc loc;
  CompileError(Loc loc, const std::string &msg)
      : std::runtime_error(msg), loc(loc) {}
};

enum class Tok {
  End, Ident, IntLit, FloatLit, CharLit, StrLit,
  // types
  KwVoid, KwBool, KwChar, KwInt, KwLong, KwDouble, KwStruct,
  // statements
  KwIf, KwElse, KwWhile, KwFor, KwDo, KwSwitch, KwCase, KwDefault,
  KwBreak, KwContinue, KwReturn, KwExtern,
  // expressions
  KwTrue, KwFalse, KwNull, KwSizeof,
  // punctuation
  LParen, RParen, LBrace, RBrace, LBracket, RBracket,
  Semi, Comma, Colon, Question, Dot, Arrow, Ellipsis,
  // operators
  Assign, PlusEq, MinusEq, StarEq, SlashEq, PercentEq,
  AmpEq, PipeEq, CaretEq, ShlEq, ShrEq,
  PlusPlus, MinusMinus,
  Plus, Minus, Star, Slash, Percent, Amp, Pipe, Caret, Tilde, Bang,
  Shl, Shr, AmpAmp, PipePipe, EqEq, NotEq, Lt, Gt, Le, Ge,
};

struct Token {
  Tok kind = Tok::End;
  Loc loc;
  std::string text; ///< spelling, or the decoded contents of a string literal
  int64_t intVal = 0;
  double floatVal = 0;
  bool isLong = false; ///< integer literal that needs (or asks for) 64 bits
};

std::vector<Token> lex(const std::string &source);

} // namespace xe
