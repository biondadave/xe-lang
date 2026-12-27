#pragma once
#include <cstdint>
#include <memory>
#include <set>
#include <stdexcept>
#include <string>
#include <vector>

namespace xe {

/// Position in the source, 1-based. Columns count characters, not UTF-8 bytes.
struct Loc {
  int line = 1;
  int col = 1;
  int file = 0; ///< index into the list of sources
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
  KwVoid, KwBool, KwChar, KwShort, KwInt, KwLong, KwUnsigned, KwFloat, KwDouble,
  KwStruct, KwUnion, KwEnum, KwConst,
  // statements
  KwIf, KwElse, KwWhile, KwFor, KwDo, KwSwitch, KwCase, KwDefault,
  KwBreak, KwContinue, KwReturn, KwGoto, KwExtern, KwStatic, KwTypedef,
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
  // only seen by the preprocessor
  Hash, HashHash,
  Bad, ///< text says what is wrong; an error unless the preprocessor drops it
};

struct Token {
  Tok kind = Tok::End;
  Loc loc;
  std::string text; ///< spelling, or the decoded contents of a string literal
  std::string raw;  ///< exactly as written in the source
  int64_t intVal = 0;
  double floatVal = 0;
  bool isLong = false;     ///< integer literal that needs (or asks for) 64 bits
  bool isUnsigned = false; ///< integer literal
  bool isSingle = false;   ///< floating literal with an "f" suffix
  bool startsLine = false;  ///< first on its line
  bool spaceBefore = false;
  /// Macros that must not be expanded in this token again.
  std::shared_ptr<const std::set<std::string>> hidden;
};

/// Never throws: mistakes become Bad tokens.
std::vector<Token> lex(const std::string &source, int file);

} // namespace xe
