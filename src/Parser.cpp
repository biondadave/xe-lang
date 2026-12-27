#include "Ast.h"
#include <algorithm>
#include <climits>
#include <set>

namespace xe {

namespace {

/// Deep enough for real code, shallow enough not to overflow our own stack.
constexpr int maxNesting = 500;
constexpr uint64_t maxBytes = uint64_t(1) << 40;

int precedence(Tok t) {
  switch (t) {
  case Tok::PipePipe: return 1;
  case Tok::AmpAmp: return 2;
  case Tok::Pipe: return 3;
  case Tok::Caret: return 4;
  case Tok::Amp: return 5;
  case Tok::EqEq: case Tok::NotEq: return 6;
  case Tok::Lt: case Tok::Gt: case Tok::Le: case Tok::Ge: return 7;
  case Tok::Shl: case Tok::Shr: return 8;
  case Tok::Plus: case Tok::Minus: return 9;
  case Tok::Star: case Tok::Slash: case Tok::Percent: return 10;
  default: return 0;
  }
}

/// For "+=" gives "+"; for plain assignment gives Assign; otherwise End.
Tok assignmentOp(Tok t) {
  switch (t) {
  case Tok::Assign: return Tok::Assign;
  case Tok::PlusEq: return Tok::Plus;
  case Tok::MinusEq: return Tok::Minus;
  case Tok::StarEq: return Tok::Star;
  case Tok::SlashEq: return Tok::Slash;
  case Tok::PercentEq: return Tok::Percent;
  case Tok::AmpEq: return Tok::Amp;
  case Tok::PipeEq: return Tok::Pipe;
  case Tok::CaretEq: return Tok::Caret;
  case Tok::ShlEq: return Tok::Shl;
  case Tok::ShrEq: return Tok::Shr;
  default: return Tok::End;
  }
}

class Parser {
public:
  explicit Parser(const std::vector<Token> &t)
      : toks(t), prog(std::make_unique<Program>()), scopes(1) {}

  std::unique_ptr<Program> run() {
    while (!at(Tok::End))
      topLevel();
    return std::move(prog);
  }

  int64_t number() {
    int64_t n = fixedNumber();
    if (!at(Tok::End))
      throw CompileError(cur().loc, "qua no me spetavo " + found());
    return n;
  }

private:
  const std::vector<Token> &toks;
  std::unique_ptr<Program> prog;
  size_t pos = 0;
  int depth = 0;

  /// What a name means matters while parsing: a "ciama" name starts a
  /// declaration, and an "elenco" one is a number.
  struct Name {
    enum { Ordinary, TypeName, Number } kind = Ordinary;
    const Type *type = nullptr;
    int64_t value = 0;
  };
  struct Scope {
    std::map<std::string, Name> names;
    /// Names after "strutura", "union" and "elenco" live apart from the others.
    std::map<std::string, const Type *> tags;
  };
  std::vector<Scope> scopes;

  const Name *find(const std::string &name) const {
    for (auto s = scopes.rbegin(); s != scopes.rend(); ++s)
      if (auto it = s->names.find(name); it != s->names.end())
        return &it->second;
    return nullptr;
  }
  const Type *findTag(const std::string &name) const {
    for (auto s = scopes.rbegin(); s != scopes.rend(); ++s)
      if (auto it = s->tags.find(name); it != s->tags.end())
        return it->second;
    return nullptr;
  }
  void define(const Token &name, Name n) {
    auto [it, isNew] = scopes.back().names.emplace(name.text, n);
    if (isNew)
      return;
    // Repeated variables and functions are checked by the code generator.
    auto &old = it->second;
    if (old.kind != n.kind || n.kind == Name::Number ||
        (n.kind == Name::TypeName && old.type != n.type))
      throw CompileError(name.loc, "'" + name.text + "' el ghe xè za");
  }

  struct Nest {
    Parser &p;
    explicit Nest(Parser &p) : p(p) {
      if (++p.depth > maxNesting)
        throw CompileError(p.cur().loc, "masa roba una rento l'altra");
    }
    ~Nest() { --p.depth; }
  };

  // --- tokens ---------------------------------------------------------------
  const Token &cur() const { return toks[pos]; }
  const Token &ahead(size_t n = 1) const {
    return toks[std::min(pos + n, toks.size() - 1)];
  }
  bool at(Tok k) const { return cur().kind == k; }
  Token take() {
    Token t = cur();
    if (pos + 1 < toks.size())
      ++pos;
    return t;
  }
  bool accept(Tok k) {
    if (!at(k))
      return false;
    take();
    return true;
  }
  Token expect(Tok k, const char *what) {
    if (!at(k))
      throw CompileError(cur().loc, std::string("me spetavo ") + what +
                                        ", e invese go trovà " + found());
    return take();
  }
  std::string found() const {
    if (at(Tok::End))
      return "la fine del file";
    if (at(Tok::StrLit))
      return "un testo";
    if (at(Tok::CharLit))
      return "un caràtere";
    return "'" + cur().text + "'";
  }

  // --- types ----------------------------------------------------------------
  bool startsType(const Token &t) const {
    if (t.kind == Tok::Ident) {
      auto *n = find(t.text);
      return n && n->kind == Name::TypeName;
    }
    return t.kind >= Tok::KwVoid && t.kind <= Tok::KwConst;
  }

  /// A type name with "positivo" and "fiso" before or after it. "positivo" alone
  /// is "intiero positivo".
  const Type *baseType() {
    Loc loc = cur().loc;
    bool fiso = false, positive = false;
    const Type *t = nullptr;
    while (true) {
      if (accept(Tok::KwConst))
        fiso = true;
      else if (!positive && accept(Tok::KwUnsigned))
        positive = true;
      else if (!t && startsType(cur()) && !(positive && at(Tok::Ident)))
        t = simpleType();
      else
        break;
    }
    if (!t && !positive)
      throw CompileError(cur().loc, "me spetavo un tipo, e invese go trovà " +
                                        found());
    if (positive) {
      switch (t ? t->kind : Type::Int) {
      case Type::Char: t = prog->types.basic(Type::UChar); break;
      case Type::Short: t = prog->types.basic(Type::UShort); break;
      case Type::Int: t = prog->types.basic(Type::UInt); break;
      case Type::Long: t = prog->types.basic(Type::ULong); break;
      default:
        throw CompileError(loc, "'positivo' no'l va ben co '" + t->str() + "'");
      }
    }
    return fiso ? prog->types.fiso(t) : t;
  }

  const Type *simpleType() {
    auto basic = [&](Type::Kind k) {
      take();
      return prog->types.basic(k);
    };
    switch (cur().kind) {
    case Tok::KwVoid: return basic(Type::Void);
    case Tok::KwBool: return basic(Type::Bool);
    case Tok::KwChar: return basic(Type::Char);
    case Tok::KwShort: return basic(Type::Short);
    case Tok::KwInt: return basic(Type::Int);
    case Tok::KwLong: return basic(Type::Long);
    case Tok::KwFloat: return basic(Type::Float);
    case Tok::KwDouble: return basic(Type::Double);
    case Tok::KwStruct: case Tok::KwUnion: return structure();
    case Tok::KwEnum: return enumeration();
    default: return find(take().text)->type;
    }
  }

  /// "strutura" or "union", with a name, a body or both.
  const Type *structure() {
    bool isUnion = take().kind == Tok::KwUnion;
    Token name = cur();
    if (!accept(Tok::Ident)) {
      name.text.clear();
      if (!at(Tok::LBrace))
        expect(Tok::Ident, "un nome o '{'");
    }
    // A body or a lone ";" is about this scope; otherwise look outside too.
    const Type *type = nullptr;
    if (!name.text.empty()) {
      auto &here = scopes.back().tags;
      if (!at(Tok::LBrace) && !at(Tok::Semi))
        type = findTag(name.text);
      else if (auto it = here.find(name.text); it != here.end())
        type = it->second;
    }
    if (!type) {
      type = prog->types.structure(name.text, isUnion);
      if (!name.text.empty())
        scopes.back().tags[name.text] = type;
    }
    StructDef *def = type->def;
    if (!def || def->isUnion != isUnion)
      throw CompileError(name.loc, "'" + name.text + "' la xè na " +
                                       (!def ? "lista (elenco)"
                                        : def->isUnion ? "union" : "strutura"));
    if (!at(Tok::LBrace))
      return type;
    if (def->complete)
      throw CompileError(name.loc, "'" + type->str() + "' la ghe xè za");
    Nest nest(*this);
    take();
    std::vector<Field> fields;
    std::set<std::string> seen;
    while (!accept(Tok::RBrace)) {
      Loc loc = cur().loc;
      const Type *base = baseType();
      if (at(Tok::Semi) && base->kind == Type::Struct &&
          base->def->name.empty()) {
        take(); // the fields of an anonymous member count as our own
        noteFields(base->def->fields, loc, seen);
        fields.push_back({"", base});
        continue;
      }
      do {
        Field f{"", base};
        Loc at = cur().loc;
        if (cur().kind != Tok::Colon) {
          Declarator d = declarator(base);
          f = {d.name.text, d.type};
          at = d.name.loc;
        }
        requireComplete(f.type, at);
        if (accept(Tok::Colon))
          f.width = bitWidth(f, at);
        if (!f.isPadding())
          noteFields({f}, at, seen);
        fields.push_back(f);
      } while (accept(Tok::Comma));
      expect(Tok::Semi, "';'");
    }
    if (seen.empty())
      throw CompileError(name.loc, "ghe vol almanco un canpo");
    if (def->complete) // by a definition nested inside this one
      throw CompileError(name.loc, "'" + type->str() + "' la ghe xè za");
    def->finish(std::move(fields));
    if (def->size > maxBytes)
      throw CompileError(name.loc, "'" + type->str() + "' la xè masa granda");
    return type;
  }

  int bitWidth(const Field &f, Loc loc) {
    if (!f.type->isInteger())
      throw CompileError(loc, "un canpo de bit el ga da èser intiero, no '" +
                                  f.type->str() + "'");
    int64_t n = fixedNumber();
    int64_t max = f.type->kind == Type::Bool ? 1 : f.type->size() * 8;
    if (n < 0 || n > max || (n == 0 && !f.name.empty()))
      throw CompileError(loc, "qua i bit i pol èser da 1 a " +
                                  std::to_string(max));
    return n;
  }

  void noteFields(const std::vector<Field> &fields, Loc loc,
                  std::set<std::string> &seen) {
    for (auto &f : fields) {
      if (f.name.empty())
        noteFields(f.type->def->fields, loc, seen);
      else if (!seen.insert(f.name).second)
        throw CompileError(loc, "canpo dopio: '" + f.name + "'");
    }
  }

  /// "elenco": its names are intiero constants, and the type itself is intiero.
  const Type *enumeration() {
    take();
    Token name = cur();
    bool named = accept(Tok::Ident);
    const Type *type = prog->types.basic(Type::Int);
    if (!at(Tok::LBrace)) {
      if (!named)
        expect(Tok::Ident, "un nome o '{'");
      if (findTag(name.text) != type)
        throw CompileError(name.loc,
                           "no conoso nisun elenco '" + name.text + "'");
      return type;
    }
    if (named && !scopes.back().tags.emplace(name.text, type).second)
      throw CompileError(name.loc, "'" + name.text + "' el ghe xè za");
    take();
    int64_t next = 0;
    do {
      if (at(Tok::RBrace))
        break;
      Token item = expect(Tok::Ident, "un nome");
      if (accept(Tok::Assign))
        next = fixedNumber();
      if (next < INT_MIN || next > INT_MAX)
        throw CompileError(item.loc, "nùmaro masa grando");
      define(item, {Name::Number, nullptr, next++});
    } while (accept(Tok::Comma));
    expect(Tok::RBrace, "'}'");
    return type;
  }

  // --- numbers known while parsing: array lengths and elenco values ---------
  int64_t fixedNumber() {
    auto e = conditional();
    return evaluate(*e);
  }

  int64_t evaluate(const Expr &e) {
    auto kid = [&](int i) { return evaluate(*e.kids[i]); };
    // Unsigned arithmetic wraps instead of being undefined.
    auto u = [&](int i) { return static_cast<uint64_t>(kid(i)); };
    switch (e.kind) {
    case Expr::IntLit:
      if (e.isUnsigned && e.intVal < 0)
        throw CompileError(e.loc, "nùmaro masa grando");
      return e.intVal;
    case Expr::CharLit: case Expr::BoolLit:
      return e.intVal;
    case Expr::Unary:
      switch (e.op) {
      case Tok::Plus: return kid(0);
      case Tok::Minus: return static_cast<int64_t>(0 - u(0));
      case Tok::Tilde: return ~kid(0);
      case Tok::Bang: return !kid(0);
      default: break;
      }
      break;
    case Expr::SizeofType: case Expr::SizeofExpr: {
      const Type *t = e.type ? e.type : typeOfPlace(*e.kids[0]);
      if (!t || !t->size())
        break;
      return t->size();
    }
    case Expr::Cast: {
      if (!e.type->isInteger())
        break;
      int64_t v = kid(0);
      if (e.type->kind == Type::Bool)
        return v != 0;
      int spare = 64 - 8 * e.type->size();
      uint64_t up = static_cast<uint64_t>(v) << spare;
      return e.type->isUnsigned() ? static_cast<int64_t>(up >> spare)
                                  : static_cast<int64_t>(up) >> spare;
    }
    case Expr::Cond:
      return kid(0) ? kid(1) : kid(2);
    case Expr::Binary:
      switch (e.op) {
      case Tok::PipePipe: return kid(0) || kid(1);
      case Tok::AmpAmp: return kid(0) && kid(1);
      case Tok::Pipe: return kid(0) | kid(1);
      case Tok::Caret: return kid(0) ^ kid(1);
      case Tok::Amp: return kid(0) & kid(1);
      case Tok::EqEq: return kid(0) == kid(1);
      case Tok::NotEq: return kid(0) != kid(1);
      case Tok::Lt: return kid(0) < kid(1);
      case Tok::Gt: return kid(0) > kid(1);
      case Tok::Le: return kid(0) <= kid(1);
      case Tok::Ge: return kid(0) >= kid(1);
      case Tok::Shl: return static_cast<int64_t>(u(0) << (u(1) & 63));
      case Tok::Shr: return kid(0) >> (u(1) & 63);
      case Tok::Plus: return static_cast<int64_t>(u(0) + u(1));
      case Tok::Minus: return static_cast<int64_t>(u(0) - u(1));
      case Tok::Star: return static_cast<int64_t>(u(0) * u(1));
      case Tok::Slash: case Tok::Percent: {
        int64_t x = kid(0), y = kid(1);
        if (y == 0)
          throw CompileError(e.loc, "no se pol dividar par zero");
        if (y == -1) // INT64_MIN / -1 does not fit
          return e.op == Tok::Percent
                     ? 0
                     : static_cast<int64_t>(0 - static_cast<uint64_t>(x));
        return e.op == Tok::Slash ? x / y : x % y;
      }
      default: break;
      }
      break;
    default: break;
    }
    throw CompileError(e.loc, "qua ghe vol un nùmaro fiso");
  }

  /// Enough typing for "grandesa v / grandesa v[0]"; null if we cannot tell.
  const Type *typeOfPlace(const Expr &e) {
    if (e.kind == Expr::Name) {
      auto *n = find(e.text);
      return n && n->kind == Name::Ordinary ? n->type : nullptr;
    }
    const Type *t = e.kids.empty() ? nullptr : typeOfPlace(*e.kids[0]);
    if (!t)
      return nullptr;
    if (e.kind == Expr::Index || (e.kind == Expr::Unary && e.op == Tok::Star))
      return t->isPtr() || t->kind == Type::Array ? t->elem : nullptr;
    if (e.kind == Expr::Member && t->kind == Type::Struct)
      for (auto &f : t->def->fields)
        if (f.name == e.text)
          return f.width < 0 ? f.type : nullptr;
    return nullptr;
  }

  // --- declarators ----------------------------------------------------------
  /// The part of a declaration around the name, read inside out as in C:
  /// "intiero (*f[3])(dopio)" is an array of 3 pointers to functions.
  struct Declarator {
    Token name; ///< an Ident, or something else if there was no name
    const Type *type = nullptr;
    std::vector<Param> params; ///< with their names, if type is a function
  };

  Declarator declarator(const Type *base, bool needsName = true,
                        bool mayOmitLength = false) {
    Declarator d;
    d.name.loc = cur().loc;
    declarator(base, d, mayOmitLength);
    if (needsName && d.name.kind != Tok::Ident)
      throw CompileError(d.name.loc, "me spetavo un nome, e invese go trovà " +
                                         found());
    return d;
  }

  void declarator(const Type *t, Declarator &d, bool mayOmit) {
    Nest nest(*this);
    while (accept(Tok::Star)) {
      t = prog->types.ptr(t);
      while (accept(Tok::KwConst))
        t = prog->types.fiso(t);
    }
    if (at(Tok::LParen) &&
        (ahead().kind == Tok::Star || ahead().kind == Tok::LParen ||
         (ahead().kind == Tok::Ident && !startsType(ahead())))) {
      // What follows the parentheses applies first, so jump over them, read
      // that, and come back.
      size_t inside = pos + 1;
      skipParens();
      t = suffix(t, d, false);
      size_t end = pos;
      pos = inside;
      declarator(t, d, false);
      expect(Tok::RParen, "')'");
      pos = end;
      return;
    }
    if (at(Tok::Ident))
      d.name = take();
    else
      d.name.loc = cur().loc;
    d.type = suffix(t, d, mayOmit);
  }

  void skipParens() {
    Loc loc = cur().loc;
    int open = 0;
    do {
      if (at(Tok::End))
        throw CompileError(loc, "sta '(' no la vien mai sarà");
      Tok k = take().kind;
      open += (k == Tok::LParen) - (k == Tok::RParen);
    } while (open);
  }

  /// Array lengths and parameter lists. Only the first length may be omitted.
  const Type *suffix(const Type *t, Declarator &d, bool mayOmit) {
    Nest nest(*this);
    Loc loc = cur().loc;
    if (at(Tok::LParen)) {
      bool variadic = false;
      auto params = parameters(variadic);
      Declarator ignored;
      const Type *ret = suffix(t, ignored, false);
      if (ret->kind == Type::Array || ret->kind == Type::Func)
        throw CompileError(loc, "na funsion no la pol tornar un '" +
                                    ret->str() + "'");
      if (ret->kind == Type::Struct)
        requireComplete(ret, loc);
      std::vector<const Type *> types;
      for (auto &p : params)
        types.push_back(prog->types.plain(p.type));
      d.params = std::move(params);
      return prog->types.function(prog->types.plain(ret), types, variadic);
    }
    if (!accept(Tok::LBracket))
      return t;
    int64_t n = 0;
    if (!at(Tok::RBracket)) {
      Loc at = cur().loc;
      n = fixedNumber();
      if (n <= 0)
        throw CompileError(at, "la longhesa la ga da èser pì de zero");
    } else if (!mayOmit) {
      throw CompileError(loc, "qua ghe vol la longhesa");
    }
    expect(Tok::RBracket, "']'");
    const Type *elem = suffix(t, d, false);
    requireComplete(elem, loc);
    if (static_cast<uint64_t>(n) >
        maxBytes / std::max<uint64_t>(elem->size(), 1))
      throw CompileError(loc, "vetor masa grando");
    return prog->types.array(elem, n);
  }

  std::vector<Param> parameters(bool &variadic) {
    std::vector<Param> params;
    take(); // (
    if (at(Tok::KwVoid) && ahead().kind == Tok::RParen)
      take();
    if (accept(Tok::RParen))
      return params;
    do {
      if (at(Tok::Ellipsis)) {
        Loc loc = take().loc;
        if (params.empty())
          throw CompileError(loc, "prima de '...' ghe vol un paràmetro");
        variadic = true;
        break;
      }
      Declarator d = declarator(baseType(), false, true);
      if (d.type->kind == Type::Array)
        d.type = prog->types.ptr(d.type->elem);
      else if (d.type->kind == Type::Func)
        d.type = prog->types.ptr(d.type);
      requireComplete(d.type, d.name.loc);
      params.push_back({d.name.loc, d.type, d.name.text});
    } while (accept(Tok::Comma));
    expect(Tok::RParen, "')'");
    return params;
  }

  void requireComplete(const Type *t, Loc loc) {
    if (t->kind == Type::Void)
      throw CompileError(loc, "no se pol ver na variàbile de tipo vodo");
    if (t->kind == Type::Func)
      throw CompileError(loc, "na funsion no la xè na variàbile: ghe vol un "
                              "pontador");
    if (t->kind == Type::Struct && !t->def->complete)
      throw CompileError(loc,
                         "'" + t->str() + "' no la xè gnancora definìa");
  }

  // --- declarations ---------------------------------------------------------
  void topLevel() {
    if (at(Tok::KwTypedef)) {
      typeAlias();
      return;
    }
    bool isStatic = accept(Tok::KwStatic);
    bool foreign = !isStatic && accept(Tok::KwExtern);
    Token start = cur();
    const Type *base = baseType();
    if (!foreign && !isStatic && onlyType(start))
      return;
    Declarator d = declarator(base, true, true);
    if (d.type->kind == Type::Func) {
      function(std::move(d), foreign, isStatic);
      return;
    }
    size_t first = prog->globals.size();
    variables(base, std::move(d), prog->globals, foreign);
    for (size_t i = first; i < prog->globals.size(); ++i)
      prog->globals[i].isStatic = isStatic;
  }

  /// "strutura P {...};" and the like declare a type and no variable.
  bool onlyType(const Token &start) {
    return (start.kind == Tok::KwStruct || start.kind == Tok::KwUnion ||
            start.kind == Tok::KwEnum) &&
           accept(Tok::Semi);
  }

  void typeAlias() {
    take();
    const Type *base = baseType();
    do {
      Declarator d = declarator(base);
      define(d.name, {Name::TypeName, d.type});
    } while (accept(Tok::Comma));
    expect(Tok::Semi, "';'");
  }

  void function(Declarator d, bool foreign, bool isStatic) {
    FuncDecl f;
    f.loc = d.name.loc;
    f.type = d.type;
    f.name = d.name.text;
    f.params = std::move(d.params);
    f.foreign = foreign;
    f.isStatic = isStatic;
    define(d.name, {Name::Ordinary, d.type});
    if (!foreign && f.type->variadic)
      throw CompileError(f.loc, "'...' el val solo par le funsion foreste");
    if (!accept(Tok::Semi)) {
      if (foreign)
        throw CompileError(cur().loc,
                           "na funsion foresta no la ga corpo: ghe vol ';'");
      if (!at(Tok::LBrace))
        expect(Tok::LBrace, "'{' o ';'");
      if (f.params.size() != f.type->params.size())
        throw CompileError(f.loc, "qua ghe vol i nomi dei paràmetri");
      scopes.emplace_back();
      for (auto &p : f.params) {
        if (p.name.empty())
          throw CompileError(p.loc, "qua ghe vol el nome del paràmetro");
        scopes.back().names[p.name] = {Name::Ordinary, p.type};
      }
      f.body = block();
      scopes.pop_back();
    }
    prog->funcs.push_back(std::move(f));
  }

  /// The rest of "type name ..., name ...;" after the first declarator.
  void variables(const Type *base, Declarator d, std::vector<VarDecl> &out,
                 bool foreign = false) {
    while (true) {
      VarDecl v;
      v.loc = d.name.loc;
      v.name = d.name.text;
      v.type = d.type;
      requireComplete(v.type, v.loc);
      v.foreign = foreign;
      if (foreign && at(Tok::Assign))
        throw CompileError(cur().loc, "na variàbile foresta la ga za el so "
                                      "valor da n'altra parte");
      if (accept(Tok::Assign))
        v.init = at(Tok::LBrace) ? initList() : assignment();
      if (v.type->kind == Type::Array && v.type->count == 0 && !foreign) {
        auto elem = v.type->elem->kind;
        bool str = v.init && v.init->kind == Expr::StrLit &&
                   (elem == Type::Char || elem == Type::UChar);
        bool list = v.init && v.init->kind == Expr::InitList &&
                    !v.init->kids.empty();
        if (!str && !list)
          throw CompileError(v.loc, "no se capise quanto longo che xè el vetor");
        // The code generator counts lists with designators or missing braces.
        bool simple = !v.type->elem->isAggregate();
        for (auto &k : v.init->kids)
          simple = simple && k->path.empty();
        if (str || simple)
          v.type = prog->types.array(v.type->elem,
                                     str ? v.init->text.size() + 1
                                         : v.init->kids.size());
      }
      define(d.name, {Name::Ordinary, v.type});
      out.push_back(std::move(v));
      if (!accept(Tok::Comma))
        break;
      d = declarator(base, true, true);
    }
    expect(Tok::Semi, "';'");
  }

  ExprPtr initList() {
    Nest nest(*this);
    auto e = make(Expr::InitList, take().loc);
    while (!at(Tok::RBrace)) {
      std::vector<Designator> path;
      while (at(Tok::Dot) || at(Tok::LBracket)) {
        Designator d;
        d.loc = cur().loc;
        if (accept(Tok::Dot)) {
          d.field = expect(Tok::Ident, "el nome del canpo").text;
        } else {
          take();
          int64_t n = fixedNumber();
          if (n < 0 || static_cast<uint64_t>(n) >= maxBytes)
            throw CompileError(d.loc, "l'ìndice el va fora dal vetor");
          d.index = n;
          expect(Tok::RBracket, "']'");
        }
        path.push_back(d);
      }
      if (!path.empty())
        expect(Tok::Assign, "'xè'");
      e->kids.push_back(at(Tok::LBrace) ? initList() : assignment());
      e->kids.back()->path = std::move(path);
      if (!accept(Tok::Comma))
        break;
    }
    expect(Tok::RBrace, "'}'");
    return e;
  }

  // --- statements -----------------------------------------------------------
  StmtPtr block() {
    auto s = std::make_unique<Stmt>(Stmt::Block, take().loc);
    scopes.emplace_back();
    while (!at(Tok::RBrace)) {
      if (at(Tok::End))
        throw CompileError(s->loc, "sta '{' no la vien mai sarà");
      s->body.push_back(statement());
    }
    take();
    scopes.pop_back();
    return s;
  }

  StmtPtr declaration() {
    auto s = std::make_unique<Stmt>(Stmt::Decl, cur().loc);
    bool isStatic = accept(Tok::KwStatic);
    Token start = cur();
    const Type *base = baseType();
    if (!onlyType(start))
      variables(base, declarator(base, true, true), s->decls);
    for (auto &d : s->decls)
      d.isStatic = isStatic;
    return s;
  }

  ExprPtr condition() {
    expect(Tok::LParen, "'('");
    auto e = expression();
    expect(Tok::RParen, "')'");
    return e;
  }

  StmtPtr statement() {
    Nest nest(*this);
    if (at(Tok::Ident) && ahead().kind == Tok::Colon) {
      auto s = std::make_unique<Stmt>(Stmt::Label, cur().loc);
      s->label = take().text;
      take();
      return s;
    }
    if (startsType(cur()) || at(Tok::KwStatic))
      return declaration();
    if (at(Tok::KwTypedef)) {
      auto s = std::make_unique<Stmt>(Stmt::Empty, cur().loc);
      typeAlias();
      return s;
    }
    if (at(Tok::LBrace))
      return block();
    Loc loc = cur().loc;
    auto mk = [&](Stmt::Kind k) { return std::make_unique<Stmt>(k, loc); };
    switch (cur().kind) {
    case Tok::Semi:
      take();
      return mk(Stmt::Empty);
    case Tok::KwIf: {
      take();
      auto s = mk(Stmt::If);
      s->expr = condition();
      s->body.push_back(statement());
      if (accept(Tok::KwElse))
        s->body.push_back(statement());
      return s;
    }
    case Tok::KwWhile: {
      take();
      auto s = mk(Stmt::While);
      s->expr = condition();
      s->body.push_back(statement());
      return s;
    }
    case Tok::KwDo: {
      take();
      auto s = mk(Stmt::DoWhile);
      s->body.push_back(statement());
      expect(Tok::KwWhile, "'finché'");
      s->expr = condition();
      expect(Tok::Semi, "';'");
      return s;
    }
    case Tok::KwFor: {
      take();
      auto s = mk(Stmt::For);
      expect(Tok::LParen, "'('");
      scopes.emplace_back();
      if (startsType(cur()) || at(Tok::KwStatic)) {
        s->body.push_back(declaration());
      } else {
        auto init = std::make_unique<Stmt>(Stmt::Empty, cur().loc);
        if (!at(Tok::Semi)) {
          init->kind = Stmt::Expression;
          init->expr = expression();
        }
        expect(Tok::Semi, "';'");
        s->body.push_back(std::move(init));
      }
      if (!at(Tok::Semi))
        s->expr = expression();
      expect(Tok::Semi, "';'");
      if (!at(Tok::RParen))
        s->step = expression();
      expect(Tok::RParen, "')'");
      s->body.push_back(statement());
      scopes.pop_back();
      return s;
    }
    case Tok::KwSwitch: {
      take();
      auto s = mk(Stmt::Switch);
      s->expr = condition();
      s->body.push_back(statement());
      return s;
    }
    case Tok::KwCase: {
      take();
      auto s = mk(Stmt::Case);
      s->expr = conditional();
      expect(Tok::Colon, "':'");
      return s;
    }
    case Tok::KwDefault:
      take();
      expect(Tok::Colon, "':'");
      return mk(Stmt::Default);
    case Tok::KwBreak:
      take();
      expect(Tok::Semi, "';'");
      return mk(Stmt::Break);
    case Tok::KwContinue:
      take();
      expect(Tok::Semi, "';'");
      return mk(Stmt::Continue);
    case Tok::KwGoto: {
      take();
      auto s = mk(Stmt::Goto);
      s->label = expect(Tok::Ident, "el nome de n'eticheta").text;
      expect(Tok::Semi, "';'");
      return s;
    }
    case Tok::KwReturn: {
      take();
      auto s = mk(Stmt::Return);
      if (!at(Tok::Semi))
        s->expr = expression();
      expect(Tok::Semi, "';'");
      return s;
    }
    default: {
      auto s = mk(Stmt::Expression);
      s->expr = expression();
      expect(Tok::Semi, "';'");
      return s;
    }
    }
  }

  // --- expressions ----------------------------------------------------------
  static ExprPtr make(Expr::Kind k, Loc loc) {
    return std::make_unique<Expr>(k, loc);
  }
  template <class... Kids>
  static ExprPtr make(Expr::Kind k, const Token &op, Kids... kids) {
    auto e = make(k, op.loc);
    e->op = op.kind;
    (e->kids.push_back(std::move(kids)), ...);
    return e;
  }

  ExprPtr expression() {
    auto e = assignment();
    for (int links = 0; at(Tok::Comma); ++links) {
      if (links > 4 * maxNesting)
        throw CompileError(cur().loc, "espresion masa longa");
      Token op = take();
      auto next = assignment();
      e = make(Expr::Comma, op, std::move(e), std::move(next));
    }
    return e;
  }

  ExprPtr assignment() {
    Nest nest(*this);
    auto lhs = conditional();
    Tok op = assignmentOp(cur().kind);
    if (op == Tok::End)
      return lhs;
    Token t = take();
    auto rhs = assignment();
    auto e = make(Expr::Assign, t, std::move(lhs), std::move(rhs));
    e->op = op;
    return e;
  }

  ExprPtr conditional() {
    auto c = binary(1);
    if (!at(Tok::Question))
      return c;
    Nest nest(*this);
    Token t = take();
    auto a = expression();
    expect(Tok::Colon, "':'");
    auto b = conditional();
    return make(Expr::Cond, t, std::move(c), std::move(a), std::move(b));
  }

  ExprPtr binary(int minPrec) {
    auto lhs = unary();
    // A chain a+b+c+... is a deep tree for the code generator: bound it too.
    for (int links = 0; precedence(cur().kind) >= minPrec; ++links) {
      if (links > 4 * maxNesting)
        throw CompileError(cur().loc, "espresion masa longa");
      Token op = take();
      auto rhs = binary(precedence(op.kind) + 1);
      lhs = make(Expr::Binary, op, std::move(lhs), std::move(rhs));
    }
    return lhs;
  }

  ExprPtr unary() {
    Nest nest(*this);
    switch (cur().kind) {
    case Tok::Plus: case Tok::Minus: case Tok::Bang: case Tok::Tilde:
    case Tok::Star: case Tok::Amp: {
      Token op = take();
      return make(Expr::Unary, op, unary());
    }
    case Tok::PlusPlus: case Tok::MinusMinus: {
      Token op = take();
      return make(Expr::PreInc, op, unary());
    }
    case Tok::KwSizeof: {
      Token op = take();
      if (at(Tok::LParen) && startsType(ahead())) {
        take();
        auto e = make(Expr::SizeofType, op.loc);
        e->type = typeName();
        return e;
      }
      return make(Expr::SizeofExpr, op, unary());
    }
    case Tok::LParen:
      if (startsType(ahead())) {
        Token op = take();
        const Type *t = typeName();
        if (at(Tok::LBrace)) {
          auto e = make(Expr::Compound, op.loc);
          requireComplete(t, op.loc);
          e->type = t;
          e->kids.push_back(initList());
          return postfix(std::move(e));
        }
        auto e = make(Expr::Cast, op, unary());
        e->type = t;
        return e;
      }
      [[fallthrough]];
    default:
      return postfix(primary());
    }
  }

  /// "type)" in a cast or grandesa.
  const Type *typeName() {
    Loc loc = cur().loc;
    Declarator d = declarator(baseType(), false, true);
    const Type *t = d.type;
    if (d.name.kind == Tok::Ident)
      throw CompileError(d.name.loc, "qua ghe vol solo el tipo, sensa nome");
    if (t->kind == Type::Struct)
      requireComplete(t, loc);
    expect(Tok::RParen, "')'");
    if (t->kind == Type::Array && t->count == 0 &&
        (!at(Tok::LBrace) || ahead().kind == Tok::RBrace))
      throw CompileError(loc, "qua ghe vol la longhesa");
    return t;
  }

  ExprPtr postfix(ExprPtr e) {
    for (int links = 0;; ++links) {
      if (links > maxNesting)
        throw CompileError(cur().loc, "espresion masa longa");
      switch (cur().kind) {
      case Tok::LBracket: {
        Token op = take();
        auto index = expression();
        expect(Tok::RBracket, "']'");
        e = make(Expr::Index, op, std::move(e), std::move(index));
        break;
      }
      case Tok::LParen: {
        auto call = make(Expr::Call, e->loc);
        take();
        call->kids.push_back(std::move(e));
        if (!at(Tok::RParen)) {
          do
            call->kids.push_back(assignment());
          while (accept(Tok::Comma));
        }
        expect(Tok::RParen, "')'");
        e = std::move(call);
        break;
      }
      case Tok::Dot: case Tok::Arrow: {
        Token op = take();
        Token field = expect(Tok::Ident, "el nome del canpo");
        if (op.kind == Tok::Arrow) { // p->x is (*p).x
          Token star = op;
          star.kind = Tok::Star;
          e = make(Expr::Unary, star, std::move(e));
        }
        e = make(Expr::Member, field, std::move(e));
        e->text = field.text;
        break;
      }
      case Tok::PlusPlus: case Tok::MinusMinus: {
        Token op = take();
        e = make(Expr::PostInc, op, std::move(e));
        break;
      }
      default:
        return e;
      }
    }
  }

  ExprPtr primary() {
    Token t = cur();
    switch (t.kind) {
    case Tok::IntLit: case Tok::CharLit: {
      take();
      auto e = make(t.kind == Tok::IntLit ? Expr::IntLit : Expr::CharLit, t.loc);
      e->intVal = t.intVal;
      e->isLong = t.isLong;
      e->isUnsigned = t.isUnsigned;
      return e;
    }
    case Tok::FloatLit: {
      take();
      auto e = make(Expr::FloatLit, t.loc);
      e->floatVal = t.floatVal;
      e->isSingle = t.isSingle;
      return e;
    }
    case Tok::StrLit: {
      auto e = make(Expr::StrLit, t.loc);
      while (at(Tok::StrLit)) // adjacent literals join, as in C
        e->text += take().text;
      return e;
    }
    case Tok::KwTrue: case Tok::KwFalse: {
      take();
      auto e = make(Expr::BoolLit, t.loc);
      e->intVal = t.kind == Tok::KwTrue;
      return e;
    }
    case Tok::KwNull:
      take();
      return make(Expr::Null, t.loc);
    case Tok::Ident: {
      take();
      auto *n = find(t.text);
      if (n && n->kind == Name::TypeName)
        throw CompileError(t.loc, "'" + t.text + "' el xè un tipo, no un valor");
      if (n && n->kind == Name::Number) {
        auto e = make(Expr::IntLit, t.loc);
        e->intVal = n->value;
        return e;
      }
      auto e = make(Expr::Name, t.loc);
      e->text = t.text;
      return e;
    }
    case Tok::LParen: {
      take();
      auto e = expression();
      expect(Tok::RParen, "')'");
      return e;
    }
    default:
      throw CompileError(t.loc, "me spetavo un'espresion, e invese go trovà " +
                                    found());
    }
  }
};

} // namespace

std::unique_ptr<Program> parse(const std::vector<Token> &tokens) {
  return Parser(tokens).run();
}

int64_t constantValue(const std::vector<Token> &tokens) {
  return Parser(tokens).number();
}

} // namespace xe
