#include "Lexer.h"
#include <cerrno>
#include <cstdlib>
#include <unordered_map>

namespace xe {
namespace {

// The whole vocabulary lives here. Venetian has no single official spelling, so
// to change or add a word, edit this table: nothing else depends on spelling.
// Accented words also have an unaccented form for keyboards without è, à, ò.
const std::unordered_map<std::string, Tok> keywords = {
    {"xè", Tok::Assign},          {"xe", Tok::Assign},
    {"vodo", Tok::KwVoid},        {"lògico", Tok::KwBool},
    {"logico", Tok::KwBool},      {"caràtere", Tok::KwChar},
    {"caratere", Tok::KwChar},    {"intiero", Tok::KwInt},
    {"longo", Tok::KwLong},       {"curto", Tok::KwShort},
    {"fiso", Tok::KwConst},       {"statico", Tok::KwStatic},
    {"salta", Tok::KwGoto},             {"dopio", Tok::KwDouble},
    {"positivo", Tok::KwUnsigned}, {"galegiante", Tok::KwFloat},
    {"union", Tok::KwUnion},      {"elenco", Tok::KwEnum},
    {"ciama", Tok::KwTypedef},
    {"strutura", Tok::KwStruct},  {"se", Tok::KwIf},
    {"senò", Tok::KwElse},        {"seno", Tok::KwElse},
    {"finché", Tok::KwWhile},     {"finchè", Tok::KwWhile},
    {"finche", Tok::KwWhile},     {"par", Tok::KwFor},
    {"fa", Tok::KwDo},            {"sielgi", Tok::KwSwitch},
    {"caxo", Tok::KwCase},        {"altro", Tok::KwDefault},
    {"ronpi", Tok::KwBreak},      {"vanti", Tok::KwContinue},
    {"torna", Tok::KwReturn},     {"foresto", Tok::KwExtern},
    {"vero", Tok::KwTrue},        {"falso", Tok::KwFalse},
    {"gnente", Tok::KwNull},      {"grandesa", Tok::KwSizeof},
};

// Longest first within a shared prefix.
const std::pair<const char *, Tok> punctuation[] = {
    {"...", Tok::Ellipsis}, {"<<=", Tok::ShlEq},   {">>=", Tok::ShrEq},
    {"##", Tok::HashHash},  {"#", Tok::Hash},
    {"->", Tok::Arrow},     {"++", Tok::PlusPlus}, {"--", Tok::MinusMinus},
    {"+=", Tok::PlusEq},    {"-=", Tok::MinusEq},  {"*=", Tok::StarEq},
    {"/=", Tok::SlashEq},   {"%=", Tok::PercentEq}, {"&=", Tok::AmpEq},
    {"|=", Tok::PipeEq},    {"^=", Tok::CaretEq},  {"<<", Tok::Shl},
    {">>", Tok::Shr},       {"&&", Tok::AmpAmp},   {"||", Tok::PipePipe},
    {"==", Tok::EqEq},      {"!=", Tok::NotEq},    {"<=", Tok::Le},
    {">=", Tok::Ge},        {"(", Tok::LParen},    {")", Tok::RParen},
    {"{", Tok::LBrace},     {"}", Tok::RBrace},    {"[", Tok::LBracket},
    {"]", Tok::RBracket},   {";", Tok::Semi},      {",", Tok::Comma},
    {":", Tok::Colon},      {"?", Tok::Question},  {".", Tok::Dot},
    {"=", Tok::Assign},     {"+", Tok::Plus},      {"-", Tok::Minus},
    {"*", Tok::Star},       {"/", Tok::Slash},     {"%", Tok::Percent},
    {"&", Tok::Amp},        {"|", Tok::Pipe},      {"^", Tok::Caret},
    {"~", Tok::Tilde},      {"!", Tok::Bang},      {"<", Tok::Lt},
    {">", Tok::Gt},
};

bool isDigit(char c) { return c >= '0' && c <= '9'; }
bool isHex(char c) {
  return isDigit(c) || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
}
/// Any non-ASCII byte may appear in a name, so accented letters just work.
bool isWordStart(char c) {
  return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_' ||
         static_cast<unsigned char>(c) >= 0x80;
}
bool isWord(char c) { return isWordStart(c) || isDigit(c); }

class Lexer {
public:
  Lexer(const std::string &src, int file) : src(src) {
    loc.file = file;
    if (src.compare(0, 3, "\xEF\xBB\xBF") == 0)
      pos = 3; // UTF-8 byte order mark
  }

  std::vector<Token> run() {
    std::vector<Token> out;
    do {
      int line = loc.line;
      size_t before = pos;
      Token t;
      size_t start = pos;
      try {
        skipBlanks();
        start = pos;
        t = next();
      } catch (const CompileError &e) {
        if (pos == start && !atEnd())
          advance();
        else
          while (!atEnd() && peek() != '\n')
            advance();
        t = {};
        t.kind = Tok::Bad;
        t.loc = e.loc;
        t.text = e.what();
      }
      t.raw = src.substr(start, pos - start);
      t.startsLine = out.empty() || (t.loc.line != line && !continued);
      t.spaceBefore = start != before;
      continued = false;
      out.push_back(std::move(t));
    } while (out.back().kind != Tok::End);
    return out;
  }

private:
  const std::string &src;
  size_t pos = 0;
  Loc loc;
  bool continued = false; ///< the last blanks held a backslash-newline

  char peek(size_t n = 0) const {
    return pos + n < src.size() ? src[pos + n] : '\0';
  }
  bool atEnd() const { return pos >= src.size(); }

  char advance() {
    char c = src[pos++];
    if (c == '\n') {
      ++loc.line;
      loc.col = 1;
    } else if ((static_cast<unsigned char>(peek()) & 0xC0) != 0x80) {
      ++loc.col; // the next byte starts a new character
    }
    return c;
  }

  void skipBlanks() {
    while (!atEnd()) {
      char c = peek();
      if (c == ' ' || c == '\t' || c == '\r' || c == '\n') {
        if (advance() == '\n')
          continued = false;
      } else if (c == '\\' &&
                 (peek(1) == '\n' || (peek(1) == '\r' && peek(2) == '\n'))) {
        while (advance() != '\n')
          ;
        continued = true;
      } else if (c == '/' && peek(1) == '/') {
        while (!atEnd() && peek() != '\n')
          advance();
      } else if (c == '/' && peek(1) == '*') {
        Loc start = loc;
        advance();
        advance();
        while (!atEnd() && !(peek() == '*' && peek(1) == '/'))
          advance();
        if (atEnd())
          throw CompileError(start, "comento mai sarà");
        advance();
        advance();
      } else {
        break;
      }
    }
  }

  Token next() {
    Token t;
    t.loc = loc;
    if (atEnd())
      return t;
    char c = peek();
    if (isWordStart(c)) {
      while (!atEnd() && isWord(peek()))
        t.text += advance();
      auto it = keywords.find(t.text);
      t.kind = it == keywords.end() ? Tok::Ident : it->second;
      return t;
    }
    if (isDigit(c) || (c == '.' && isDigit(peek(1))))
      return number(t);
    if (c == '"')
      return string(t);
    if (c == '\'')
      return character(t);
    for (auto &[spelling, kind] : punctuation) {
      std::string s = spelling;
      if (src.compare(pos, s.size(), s) == 0) {
        for (size_t i = 0; i < s.size(); ++i)
          advance();
        t.kind = kind;
        t.text = s;
        return t;
      }
    }
    throw CompileError(loc, std::string("caràtere mai visto: '") + c + "'");
  }

  Token number(Token t) {
    bool isFloat = false;
    int base = 10;
    if (peek() == '0' && (peek(1) == 'x' || peek(1) == 'X')) {
      base = 16;
      advance();
      advance();
      while (isHex(peek()))
        t.text += advance();
    } else {
      while (isDigit(peek()))
        t.text += advance();
      if (peek() == '.') {
        isFloat = true;
        t.text += advance();
        while (isDigit(peek()))
          t.text += advance();
      }
      if (peek() == 'e' || peek() == 'E') {
        size_t sign = peek(1) == '+' || peek(1) == '-';
        if (isDigit(peek(1 + sign))) {
          isFloat = true;
          for (size_t i = 0; i < 1 + sign; ++i)
            t.text += advance();
          while (isDigit(peek()))
            t.text += advance();
        }
      }
    }
    auto suffix = [&](char lower, char upper, bool &flag) {
      if (!flag && (peek() == lower || peek() == upper)) {
        advance();
        flag = true;
      }
    };
    if (isFloat) {
      suffix('f', 'F', t.isSingle);
    } else { // u, l, ul and lu
      suffix('u', 'U', t.isUnsigned);
      suffix('l', 'L', t.isLong);
      suffix('u', 'U', t.isUnsigned);
    }
    if (t.text.empty() || isWord(peek()))
      throw CompileError(t.loc, "nùmaro scrito mal");
    if (isFloat) {
      t.kind = Tok::FloatLit;
      t.floatVal = std::strtod(t.text.c_str(), nullptr);
      return t;
    }
    errno = 0;
    t.kind = Tok::IntLit;
    uint64_t v = std::strtoull(t.text.c_str(), nullptr, base);
    // As in C, a hexadecimal number may turn out unsigned by itself; a decimal
    // one becomes longo instead.
    if (errno == ERANGE ||
        (v > INT64_MAX && !t.isUnsigned && base == 10))
      throw CompileError(t.loc, "nùmaro masa grando");
    if (v > INT64_MAX || (base == 16 && !t.isLong && v > INT32_MAX &&
                          v <= UINT32_MAX))
      t.isUnsigned = true;
    if (v > (t.isUnsigned ? UINT32_MAX : INT32_MAX))
      t.isLong = true;
    t.intVal = static_cast<int64_t>(v);
    return t;
  }

  char escape() {
    Loc start = loc;
    advance(); // backslash
    if (atEnd())
      throw CompileError(start, "scanpo (\\) sensa gnente drio");
    char c = advance();
    switch (c) {
    case 'n': return '\n';
    case 't': return '\t';
    case 'r': return '\r';
    case '0': return '\0';
    case 'a': return '\a';
    case 'b': return '\b';
    case '\\': case '\'': case '"': return c;
    case 'x': {
      std::string hex;
      while (hex.size() < 2 && isHex(peek()))
        hex += advance();
      if (!hex.empty())
        return static_cast<char>(std::strtol(hex.c_str(), nullptr, 16));
      break;
    }
    }
    throw CompileError(start, "scanpo (\\) mai visto");
  }

  Token string(Token t) {
    t.kind = Tok::StrLit;
    advance();
    while (peek() != '"' || atEnd()) {
      if (atEnd() || peek() == '\n')
        throw CompileError(t.loc, "testo mai sarà: manca '\"'");
      t.text += peek() == '\\' ? escape() : advance();
    }
    advance();
    return t;
  }

  Token character(Token t) {
    t.kind = Tok::CharLit;
    advance();
    if (atEnd() || peek() == '\'' || peek() == '\n')
      throw CompileError(t.loc, "caràtere vodo");
    t.intVal = peek() == '\\' ? escape() : advance();
    if (atEnd() || peek() != '\'')
      throw CompileError(t.loc, "un caràtere el ga da èser un byte solo "
                                "(par le létare co l'acento dòpara un testo)");
    advance();
    return t;
  }
};

} // namespace

std::vector<Token> lex(const std::string &source, int file) {
  return Lexer(source, file).run();
}

} // namespace xe
