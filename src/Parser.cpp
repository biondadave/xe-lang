#include "Ast.h"
#include <set>

namespace xe {

std::string Type::str() const {
  switch (kind) {
  case Void: return "vodo";
  case Bool: return "lògico";
  case Char: return "caràtere";
  case Int: return "intiero";
  case Long: return "longo";
  case Double: return "dopio";
  case Ptr: return elem->str() + "*";
  case Array: {
    std::string dims;
    const Type *t = this;
    for (; t->kind == Array; t = t->elem)
      dims += "[" + (t->count ? std::to_string(t->count) : "") + "]";
    return t->str() + dims;
  }
  case Struct: return "strutura " + def->name;
  }
  return "?";
}

const Type *TypeTable::get(Type::Kind k, const Type *e, uint64_t n,
                           StructDef *d) {
  for (auto &t : types)
    if (t->kind == k && t->elem == e && t->count == n && t->def == d)
      return t.get();
  types.push_back(std::make_unique<Type>(Type{k, e, n, d}));
  return types.back().get();
}

const Type *TypeTable::structure(const std::string &name) {
  auto &def = structs[name];
  if (!def) {
    def = std::make_unique<StructDef>();
    def->name = name;
  }
  return get(Type::Struct, nullptr, 0, def.get());
}

namespace {

/// Deep enough for real code, shallow enough not to overflow our own stack.
constexpr int maxNesting = 500;
constexpr uint64_t maxArrayBytes = uint64_t(1) << 40;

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
      : toks(t), prog(std::make_unique<Program>()) {}

  std::unique_ptr<Program> run() {
    while (!at(Tok::End))
      topLevel();
    return std::move(prog);
  }

private:
  const std::vector<Token> &toks;
  std::unique_ptr<Program> prog;
  size_t pos = 0;
  int depth = 0;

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
  static bool startsType(Tok k) {
    return k >= Tok::KwVoid && k <= Tok::KwStruct;
  }

  const Type *baseType() {
    Token t = cur();
    switch (t.kind) {
    case Tok::KwVoid: take(); return prog->types.basic(Type::Void);
    case Tok::KwBool: take(); return prog->types.basic(Type::Bool);
    case Tok::KwChar: take(); return prog->types.basic(Type::Char);
    case Tok::KwInt: take(); return prog->types.basic(Type::Int);
    case Tok::KwLong: take(); return prog->types.basic(Type::Long);
    case Tok::KwDouble: take(); return prog->types.basic(Type::Double);
    case Tok::KwStruct:
      take();
      return prog->types.structure(
          expect(Tok::Ident, "el nome de la strutura").text);
    default:
      throw CompileError(t.loc, "me spetavo un tipo, e invese go trovà " +
                                    found());
    }
  }

  const Type *pointers(const Type *t) {
    while (accept(Tok::Star))
      t = prog->types.ptr(t);
    return t;
  }

  /// Array suffixes. Only the first length may be omitted.
  const Type *arraySuffix(const Type *t, bool mayOmit) {
    if (!at(Tok::LBracket))
      return t;
    Loc loc = take().loc;
    uint64_t n = 0;
    if (!at(Tok::RBracket)) {
      Token len = expect(Tok::IntLit, "la longhesa (un nùmaro)");
      if (len.intVal <= 0)
        throw CompileError(len.loc, "la longhesa la ga da èser pì de zero");
      n = len.intVal;
    } else if (!mayOmit) {
      throw CompileError(loc, "qua ghe vol la longhesa");
    }
    expect(Tok::RBracket, "']'");
    const Type *elem = arraySuffix(t, false);
    requireComplete(elem, loc);
    uint64_t total = n;
    for (const Type *e = elem; e->kind == Type::Array; e = e->elem)
      if (__builtin_mul_overflow(total, e->count, &total))
        total = maxArrayBytes + 1;
    if (total > maxArrayBytes)
      throw CompileError(loc, "vetor masa grando");
    return prog->types.array(elem, n);
  }

  void requireComplete(const Type *t, Loc loc) {
    if (t->kind == Type::Void)
      throw CompileError(loc, "no se pol ver na variàbile de tipo vodo");
    if (t->kind == Type::Struct && !t->def->complete)
      throw CompileError(loc, "la strutura '" + t->def->name +
                                  "' no la xè gnancora definìa");
  }

  // --- declarations ---------------------------------------------------------
  void topLevel() {
    if (at(Tok::KwStruct) && ahead().kind == Tok::Ident &&
        (ahead(2).kind == Tok::LBrace || ahead(2).kind == Tok::Semi)) {
      structure();
      return;
    }
    bool foreign = accept(Tok::KwExtern);
    const Type *base = baseType();
    const Type *type = pointers(base);
    Token name = expect(Tok::Ident, "un nome");
    if (at(Tok::LParen)) {
      function(type, name, foreign);
      return;
    }
    if (foreign)
      throw CompileError(name.loc, "'foresto' el val solo par le funsion");
    variables(base, type, name, prog->globals);
  }

  void structure() {
    take();
    Token name = take();
    StructDef *def = prog->types.structure(name.text)->def;
    if (accept(Tok::Semi))
      return; // forward declaration
    if (def->complete)
      throw CompileError(name.loc,
                         "la strutura '" + name.text + "' la ghe xè za");
    take(); // {
    std::set<std::string> seen;
    while (!accept(Tok::RBrace)) {
      const Type *base = baseType();
      do {
        const Type *t = pointers(base);
        Token f = expect(Tok::Ident, "el nome del canpo");
        t = arraySuffix(t, false);
        requireComplete(t, f.loc);
        if (!seen.insert(f.text).second)
          throw CompileError(f.loc, "canpo dopio: '" + f.text + "'");
        def->fields.push_back({f.text, t});
      } while (accept(Tok::Comma));
      expect(Tok::Semi, "';'");
    }
    if (def->fields.empty())
      throw CompileError(name.loc, "na strutura la ga da ver almanco un canpo");
    def->complete = true;
    expect(Tok::Semi, "';' dopo la strutura");
  }

  void function(const Type *ret, const Token &name, bool foreign) {
    FuncDecl f;
    f.loc = name.loc;
    f.ret = ret;
    f.name = name.text;
    f.foreign = foreign;
    if (ret->kind == Type::Struct)
      requireComplete(ret, name.loc);
    take(); // (
    if (at(Tok::KwVoid) && ahead().kind == Tok::RParen)
      take();
    if (!at(Tok::RParen)) {
      do {
        if (at(Tok::Ellipsis)) {
          Loc loc = take().loc;
          if (!foreign || f.params.empty())
            throw CompileError(loc, "'...' el val solo par le funsion foreste, "
                                    "dopo almanco un paràmetro");
          f.variadic = true;
          break;
        }
        Param p;
        p.type = pointers(baseType());
        p.loc = cur().loc;
        if (at(Tok::Ident))
          p.name = take().text;
        p.type = arraySuffix(p.type, true);
        if (p.type->kind == Type::Array)
          p.type = prog->types.ptr(p.type->elem);
        requireComplete(p.type, p.loc);
        if (foreign && p.type->kind == Type::Struct)
          throw CompileError(p.loc, "a na funsion foresta la strutura se ghe "
                                    "la pasa co un pontador");
        f.params.push_back(p);
      } while (accept(Tok::Comma));
    }
    expect(Tok::RParen, "')'");
    if (foreign && ret->kind == Type::Struct)
      throw CompileError(name.loc,
                         "na funsion foresta no la pol tornar na strutura");
    if (!accept(Tok::Semi)) {
      if (foreign)
        throw CompileError(cur().loc,
                           "na funsion foresta no la ga corpo: ghe vol ';'");
      if (!at(Tok::LBrace))
        expect(Tok::LBrace, "'{' o ';'");
      for (auto &p : f.params)
        if (p.name.empty())
          throw CompileError(p.loc, "qua ghe vol el nome del paràmetro");
      f.body = block();
    }
    prog->funcs.push_back(std::move(f));
  }

  /// The rest of "type name ..., name ...;" once the first name is consumed.
  void variables(const Type *base, const Type *type, Token name,
                 std::vector<VarDecl> &out) {
    while (true) {
      VarDecl v;
      v.loc = name.loc;
      v.name = name.text;
      v.type = arraySuffix(type, true);
      requireComplete(v.type, v.loc);
      if (accept(Tok::Assign))
        v.init = at(Tok::LBrace) ? initList() : assignment();
      if (v.type->kind == Type::Array && v.type->count == 0) {
        bool str = v.init && v.init->kind == Expr::StrLit &&
                   v.type->elem->kind == Type::Char;
        bool list = v.init && v.init->kind == Expr::InitList &&
                    !v.init->kids.empty();
        if (!str && !list)
          throw CompileError(v.loc, "no se capise quanto longo che xè el vetor");
        v.type = prog->types.array(v.type->elem, str ? v.init->text.size() + 1
                                                     : v.init->kids.size());
      }
      out.push_back(std::move(v));
      if (!accept(Tok::Comma))
        break;
      type = pointers(base);
      name = expect(Tok::Ident, "un nome");
    }
    expect(Tok::Semi, "';'");
  }

  ExprPtr initList() {
    Nest nest(*this);
    auto e = make(Expr::InitList, take().loc);
    while (!at(Tok::RBrace)) {
      e->kids.push_back(at(Tok::LBrace) ? initList() : assignment());
      if (!accept(Tok::Comma))
        break;
    }
    expect(Tok::RBrace, "'}'");
    return e;
  }

  // --- statements -----------------------------------------------------------
  StmtPtr block() {
    auto s = std::make_unique<Stmt>(Stmt::Block, take().loc);
    while (!at(Tok::RBrace)) {
      if (at(Tok::End))
        throw CompileError(s->loc, "sta '{' no la vien mai sarà");
      s->body.push_back(statement());
    }
    take();
    return s;
  }

  StmtPtr declaration() {
    auto s = std::make_unique<Stmt>(Stmt::Decl, cur().loc);
    const Type *base = baseType();
    const Type *type = pointers(base);
    Token name = expect(Tok::Ident, "un nome");
    variables(base, type, name, s->decls);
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
    if (startsType(cur().kind))
      return declaration();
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
      if (startsType(cur().kind)) {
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

  /// There is no comma operator, so this is just an assignment.
  ExprPtr expression() { return assignment(); }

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
      if (at(Tok::LParen) && startsType(ahead().kind)) {
        take();
        auto e = make(Expr::SizeofType, op.loc);
        e->type = typeName();
        return e;
      }
      return make(Expr::SizeofExpr, op, unary());
    }
    case Tok::LParen:
      if (startsType(ahead().kind)) {
        Token op = take();
        const Type *t = typeName();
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
    const Type *t = arraySuffix(pointers(baseType()), false);
    if (t->kind == Type::Struct)
      requireComplete(t, loc);
    expect(Tok::RParen, "')'");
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
      return e;
    }
    case Tok::FloatLit: {
      take();
      auto e = make(Expr::FloatLit, t.loc);
      e->floatVal = t.floatVal;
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
      auto e = make(at(Tok::LParen) ? Expr::Call : Expr::Name, t.loc);
      e->text = t.text;
      if (accept(Tok::LParen)) {
        if (!at(Tok::RParen)) {
          do
            e->kids.push_back(assignment());
          while (accept(Tok::Comma));
        }
        expect(Tok::RParen, "')'");
      }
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

} // namespace xe
