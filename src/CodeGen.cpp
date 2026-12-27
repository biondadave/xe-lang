// Type checking and lowering to LLVM IR, in one pass over the AST.
//
// Conventions used throughout:
//  * lògico is i1 as a value and i8 in memory, like C's _Bool.
//  * A strutura value is represented by the address of its bytes. Passing one
//    passes a pointer to a private copy; returning one writes through a hidden
//    first parameter. Large structures therefore never become LLVM aggregates.
//  * Expressions decay arrays to pointers; place() is the way to avoid that.
#include "CodeGen.h"
#include <llvm/IR/IRBuilder.h>
#include <llvm/IR/Verifier.h>
#include <llvm/Support/raw_ostream.h>
#include <llvm/Transforms/Utils/BasicBlockUtils.h>

namespace xe {
namespace {

struct Val {
  llvm::Value *v;
  const Type *t;
};

struct Function {
  llvm::Function *fn;
  const Type *ret;
  std::vector<const Type *> params;
  bool variadic;
};

class CodeGen {
public:
  CodeGen(Program &p, llvm::Module &m)
      : prog(p), types(p.types), mod(m), ctx(m.getContext()), b(ctx),
        voidT(types.basic(Type::Void)), boolT(types.basic(Type::Bool)),
        charT(types.basic(Type::Char)), intT(types.basic(Type::Int)),
        longT(types.basic(Type::Long)), doubleT(types.basic(Type::Double)) {}

  void run() {
    for (auto &f : prog.funcs)
      declare(f);
    scopes.emplace_back();
    for (auto &g : prog.globals)
      global(g);
    for (auto &f : prog.funcs)
      if (f.body)
        define(f);
    std::string problem;
    llvm::raw_string_ostream os(problem);
    if (llvm::verifyModule(mod, &os))
      throw std::runtime_error("eròr interno del conpilador:\n" + problem);
  }

private:
  Program &prog;
  TypeTable &types;
  llvm::Module &mod;
  llvm::LLVMContext &ctx;
  llvm::IRBuilder<> b;
  const Type *voidT, *boolT, *charT, *intT, *longT, *doubleT;

  std::map<std::string, Function> funcs;
  std::vector<std::map<std::string, Val>> scopes; ///< name -> address
  std::map<const StructDef *, llvm::StructType *> structTypes;

  // State of the function being generated.
  llvm::Function *fn = nullptr;
  const Type *retType = nullptr;
  llvm::Value *retSlot = nullptr; ///< where to write a returned strutura
  bool isMain = false;
  std::vector<llvm::BasicBlock *> breaks, continues;
  struct SwitchState {
    llvm::SwitchInst *inst;
    const Type *type;
    bool hasDefault;
  };
  std::vector<SwitchState> switches;

  [[noreturn]] static void fail(Loc loc, const std::string &msg) {
    throw CompileError(loc, msg);
  }

  // --- types ----------------------------------------------------------------
  llvm::Type *memType(const Type *t) {
    switch (t->kind) {
    case Type::Void: return b.getVoidTy();
    case Type::Bool: case Type::Char: return b.getInt8Ty();
    case Type::Int: return b.getInt32Ty();
    case Type::Long: return b.getInt64Ty();
    case Type::Double: return b.getDoubleTy();
    case Type::Ptr: return b.getPtrTy();
    case Type::Array: return llvm::ArrayType::get(memType(t->elem), t->count);
    case Type::Struct: {
      auto &st = structTypes[t->def];
      if (!st) {
        std::vector<llvm::Type *> fields;
        for (auto &f : t->def->fields)
          fields.push_back(memType(f.type));
        // The recursive calls may have added entries, but std::map references
        // stay valid.
        st = llvm::StructType::create(ctx, fields, t->def->name);
      }
      return st;
    }
    }
    llvm_unreachable("unknown type");
  }

  llvm::Type *valueType(const Type *t) {
    if (t->kind == Type::Bool)
      return b.getInt1Ty();
    return t->kind == Type::Struct ? b.getPtrTy() : memType(t);
  }

  void requireSized(const Type *t, Loc loc) {
    if (t->kind == Type::Void)
      fail(loc, "el vodo no'l ga grandesa: prima ghe vol un cast");
    if (t->kind == Type::Struct && !t->def->complete)
      fail(loc, "la strutura '" + t->def->name + "' no la xè gnancora definìa");
  }

  uint64_t sizeOf(const Type *t) {
    return mod.getDataLayout().getTypeAllocSize(memType(t));
  }
  llvm::Align alignOf(const Type *t) {
    return mod.getDataLayout().getABITypeAlign(memType(t));
  }

  // --- memory ---------------------------------------------------------------
  llvm::AllocaInst *slot(const Type *t, const std::string &name = "") {
    auto &entry = fn->getEntryBlock();
    llvm::IRBuilder<> at(&entry, entry.begin());
    return at.CreateAlloca(memType(t), nullptr, name);
  }

  Val load(Val addr) {
    if (addr.t->kind == Type::Struct)
      return addr;
    llvm::Value *v = b.CreateLoad(memType(addr.t), addr.v);
    if (addr.t->kind == Type::Bool)
      v = b.CreateICmpNE(v, b.getInt8(0));
    return {v, addr.t};
  }

  void store(llvm::Value *addr, Val v) {
    if (v.t->kind == Type::Struct) {
      if (addr != v.v)
        b.CreateMemMove(addr, alignOf(v.t), v.v, alignOf(v.t), sizeOf(v.t));
      return;
    }
    b.CreateStore(v.t->kind == Type::Bool ? b.CreateZExt(v.v, b.getInt8Ty())
                                          : v.v,
                  addr);
  }

  void clear(llvm::Value *addr, const Type *t) {
    if (t->isScalar())
      b.CreateStore(llvm::Constant::getNullValue(memType(t)), addr);
    else
      b.CreateMemSet(addr, b.getInt8(0), sizeOf(t), alignOf(t));
  }

  // --- conversions ----------------------------------------------------------
  Val convert(Val v, const Type *to, Loc loc, bool isExplicit = false) {
    const Type *from = v.t;
    if (from == to)
      return v;
    if (from->isNumeric() && to->isNumeric()) {
      if (to == boolT)
        return {truth(v, loc), boolT};
      llvm::Type *ty = valueType(to);
      if (to == doubleT)
        return {from == boolT ? b.CreateUIToFP(v.v, ty)
                              : b.CreateSIToFP(v.v, ty), to};
      if (from == doubleT) // saturates, so that no input is undefined
        return {b.CreateIntrinsic(llvm::Intrinsic::fptosi_sat,
                                  {ty, v.v->getType()}, {v.v}), to};
      return {b.CreateIntCast(v.v, ty, from != boolT), to};
    }
    if (from->isPtr() && to->isPtr() &&
        (isExplicit || from->elem == voidT || to->elem == voidT))
      return {v.v, to};
    if (isExplicit) {
      if (to == voidT)
        return {nullptr, voidT};
      if (from->isPtr() && to == boolT)
        return {truth(v, loc), boolT};
      if (from->isPtr() && to->isInteger())
        return {b.CreatePtrToInt(v.v, valueType(to)), to};
      if (from->isInteger() && to->isPtr())
        return {b.CreateIntToPtr(convert(v, longT, loc).v, b.getPtrTy()), to};
    }
    fail(loc, "no se pol canbiar '" + from->str() + "' in '" + to->str() + "'" +
                  (from->isPtr() && to->isPtr() ? " sensa un cast" : ""));
  }

  llvm::Value *truth(Val v, Loc loc) {
    if (v.t == boolT)
      return v.v;
    if (!v.t->isScalar())
      fail(loc, "un '" + v.t->str() + "' no'l xè né vero né falso");
    auto *zero = llvm::Constant::getNullValue(v.v->getType());
    return v.t == doubleT ? b.CreateFCmpUNE(v.v, zero)
                          : b.CreateICmpNE(v.v, zero);
  }

  const Type *promoted(const Type *t) {
    return t == boolT || t == charT ? intT : t;
  }
  const Type *common(const Type *x, const Type *y) {
    if (x == doubleT || y == doubleT)
      return doubleT;
    return x == longT || y == longT ? longT : intT;
  }

  // --- places ---------------------------------------------------------------
  static bool isPlace(const Expr &e) {
    switch (e.kind) {
    case Expr::Name: case Expr::Index: case Expr::StrLit: return true;
    case Expr::Unary: return e.op == Tok::Star;
    case Expr::Member: return isPlace(*e.kids[0]);
    default: return false;
    }
  }

  Val lookup(const Expr &e) {
    for (auto s = scopes.rbegin(); s != scopes.rend(); ++s)
      if (auto it = s->find(e.text); it != s->end())
        return it->second;
    if (funcs.count(e.text) || builtin(e.text))
      fail(e.loc, "'" + e.text + "' la xè na funsion: ghe vol le parèntesi");
    fail(e.loc, "no so miga cossa che xè '" + e.text + "'");
  }

  /// The address of an expression, with the type of what is stored there.
  Val place(const Expr &e) {
    switch (e.kind) {
    case Expr::Name:
      return lookup(e);
    case Expr::StrLit:
      return {b.CreateGlobalString(e.text, "testo", 0, &mod),
              types.array(charT, e.text.size() + 1)};
    case Expr::Unary: {
      Val p = value(*e.kids[0]);
      if (e.op != Tok::Star || !p.t->isPtr())
        fail(e.loc, "ghe vol un pontador, no un '" + p.t->str() + "'");
      requireSized(p.t->elem, e.loc);
      return {p.v, p.t->elem};
    }
    case Expr::Index: {
      Val base = value(*e.kids[0]);
      Val index = value(*e.kids[1]);
      if (index.t->isPtr() && !base.t->isPtr())
        std::swap(base, index); // 1[v] is v[1], as in C
      if (!base.t->isPtr())
        fail(e.loc, "'[]' el val solo par vetori e pontadori, no par '" +
                        base.t->str() + "'");
      if (!index.t->isInteger())
        fail(e.kids[1]->loc, "l'ìndice el ga da èser un nùmaro intiero");
      return {arith(Tok::Plus, base, index, e.loc).v, base.t->elem};
    }
    case Expr::Member: {
      Val base = isPlace(*e.kids[0]) ? place(*e.kids[0]) : value(*e.kids[0]);
      if (base.t->kind != Type::Struct)
        fail(e.loc, "'" + base.t->str() + "' no'l xè na strutura");
      auto &fields = base.t->def->fields;
      for (size_t i = 0; i < fields.size(); ++i)
        if (fields[i].name == e.text)
          return {b.CreateStructGEP(memType(base.t), base.v, i),
                  fields[i].type};
      fail(e.loc, "la strutura '" + base.t->def->name +
                      "' no la ga el canpo '" + e.text + "'");
    }
    default:
      fail(e.loc, "sta roba no la ga un posto in memoria");
    }
  }

  // --- expressions ----------------------------------------------------------
  Val value(const Expr &e) {
    switch (e.kind) {
    case Expr::IntLit:
      return e.isLong ? Val{b.getInt64(e.intVal), longT}
                      : Val{b.getInt32(e.intVal), intT};
    case Expr::CharLit:
      return {b.getInt8(e.intVal), charT};
    case Expr::BoolLit:
      return {b.getInt1(e.intVal), boolT};
    case Expr::FloatLit:
      return {llvm::ConstantFP::get(b.getDoubleTy(), e.floatVal), doubleT};
    case Expr::Null:
      return {llvm::ConstantPointerNull::get(b.getPtrTy()), types.ptr(voidT)};
    case Expr::Name: case Expr::StrLit: case Expr::Index: case Expr::Member: {
      return read(place(e));
    }
    case Expr::Unary:
      return unary(e);
    case Expr::PreInc: case Expr::PostInc: {
      Val addr = target(*e.kids[0]);
      Val old = load(addr);
      Val now = convert(arith(e.op == Tok::PlusPlus ? Tok::Plus : Tok::Minus,
                              old, {b.getInt32(1), intT}, e.loc),
                        addr.t, e.loc);
      store(addr.v, now);
      return e.kind == Expr::PreInc ? now : old;
    }
    case Expr::Binary:
      if (e.op == Tok::AmpAmp || e.op == Tok::PipePipe)
        return shortCircuit(e);
      {
        Val x = value(*e.kids[0]);
        Val y = value(*e.kids[1]);
        return arith(e.op, x, y, e.loc);
      }
    case Expr::Assign: {
      Val addr = target(*e.kids[0]);
      Val v;
      if (e.op == Tok::Assign) {
        v = value(*e.kids[1]);
      } else {
        // As in C, the right side runs before the old value is read.
        Val rhs = value(*e.kids[1]);
        v = arith(e.op, load(addr), rhs, e.loc);
      }
      v = convert(v, addr.t, e.loc);
      store(addr.v, v);
      return v;
    }
    case Expr::Cond:
      return conditional(e);
    case Expr::Call:
      return call(e);
    case Expr::Cast:
      return convert(value(*e.kids[0]), e.type, e.loc, true);
    case Expr::SizeofType:
      requireSized(e.type, e.loc);
      return {b.getInt64(sizeOf(e.type)), longT};
    case Expr::SizeofExpr: {
      const Type *t = nullptr;
      scratch([&] {
        auto &k = *e.kids[0];
        t = isPlace(k) ? place(k).t : value(k).t;
      });
      requireSized(t, e.loc);
      return {b.getInt64(sizeOf(t)), longT};
    }
    case Expr::InitList:
      fail(e.loc, "'{...}' el val solo par scominsiar na variàbile");
    }
    llvm_unreachable("unknown expression");
  }

  /// Reads a place as a value: arrays become a pointer to their first element.
  Val read(Val addr) {
    if (addr.t->kind == Type::Array)
      return {addr.v, types.ptr(addr.t->elem)};
    return load(addr);
  }

  /// A place that can be assigned to.
  Val target(const Expr &e) {
    if (!isPlace(e))
      fail(e.loc, "a sta roba no se ghe pol dar un valor");
    Val addr = place(e);
    if (addr.t->kind == Type::Array)
      fail(e.loc, "a un vetor intiero no se ghe pol dar un valor");
    return addr;
  }

  Val unary(const Expr &e) {
    const Expr &k = *e.kids[0];
    if (e.op == Tok::Star)
      return read(place(e));
    if (e.op == Tok::Amp) {
      if (!isPlace(k))
        fail(e.loc, "de sta roba no se pol tor l'indirìso");
      Val p = place(k);
      return {p.v, types.ptr(p.t)};
    }
    Val v = value(k);
    if (e.op == Tok::Bang)
      return {b.CreateNot(truth(v, e.loc)), boolT};
    if (!v.t->isNumeric() || (e.op == Tok::Tilde && v.t == doubleT))
      fail(e.loc, "sto segno no'l va ben co '" + v.t->str() + "'");
    v = convert(v, promoted(v.t), e.loc);
    if (e.op == Tok::Minus)
      v.v = v.t == doubleT ? b.CreateFNeg(v.v) : b.CreateNeg(v.v);
    else if (e.op == Tok::Tilde)
      v.v = b.CreateNot(v.v);
    return v;
  }

  static bool isComparison(Tok op) { return op >= Tok::EqEq && op <= Tok::Ge; }

  Val compare(Tok op, llvm::Value *x, llvm::Value *y, bool isFloat,
              bool isSigned) {
    using P = llvm::CmpInst;
    P::Predicate p;
    switch (op) {
    case Tok::EqEq: p = isFloat ? P::FCMP_OEQ : P::ICMP_EQ; break;
    case Tok::NotEq: p = isFloat ? P::FCMP_UNE : P::ICMP_NE; break;
    case Tok::Lt:
      p = isFloat ? P::FCMP_OLT : isSigned ? P::ICMP_SLT : P::ICMP_ULT; break;
    case Tok::Gt:
      p = isFloat ? P::FCMP_OGT : isSigned ? P::ICMP_SGT : P::ICMP_UGT; break;
    case Tok::Le:
      p = isFloat ? P::FCMP_OLE : isSigned ? P::ICMP_SLE : P::ICMP_ULE; break;
    default:
      p = isFloat ? P::FCMP_OGE : isSigned ? P::ICMP_SGE : P::ICMP_UGE; break;
    }
    return {b.CreateCmp(p, x, y), boolT};
  }

  /// Every binary operator except && and ||. Integers wrap around on overflow.
  Val arith(Tok op, Val x, Val y, Loc loc) {
    if (x.t->isPtr() || y.t->isPtr())
      return pointerArith(op, x, y, loc);
    if (!x.t->isNumeric() || !y.t->isNumeric())
      mismatch(x, y, loc);

    if (op == Tok::Shl || op == Tok::Shr) {
      if (x.t == doubleT || y.t == doubleT)
        mismatch(x, y, loc);
      x = convert(x, promoted(x.t), loc);
      y = convert(y, x.t, loc);
      // Only the low bits of the amount count, so every shift is defined.
      auto *mask = llvm::ConstantInt::get(y.v->getType(), x.t == longT ? 63 : 31);
      auto *amount = b.CreateAnd(y.v, mask);
      return {op == Tok::Shl ? b.CreateShl(x.v, amount)
                             : b.CreateAShr(x.v, amount), x.t};
    }

    const Type *t = common(x.t, y.t);
    x = convert(x, t, loc);
    y = convert(y, t, loc);
    if (isComparison(op))
      return compare(op, x.v, y.v, t == doubleT, true);
    if (t == doubleT) {
      switch (op) {
      case Tok::Plus: return {b.CreateFAdd(x.v, y.v), t};
      case Tok::Minus: return {b.CreateFSub(x.v, y.v), t};
      case Tok::Star: return {b.CreateFMul(x.v, y.v), t};
      case Tok::Slash: return {b.CreateFDiv(x.v, y.v), t};
      default: fail(loc, "sto segno el val solo par i nùmari intieri");
      }
    }
    if (op == Tok::Slash || op == Tok::Percent) {
      auto *d = llvm::dyn_cast<llvm::ConstantInt>(y.v);
      if (d && d->isZero())
        fail(loc, "no se pol dividar par zero");
      auto *n = llvm::dyn_cast<llvm::ConstantInt>(x.v);
      if (d && n && d->isMinusOne() && n->isMinValue(true))
        fail(loc, "sta division la va fora dal tipo '" + t->str() + "'");
      return {op == Tok::Slash ? b.CreateSDiv(x.v, y.v)
                               : b.CreateSRem(x.v, y.v), t};
    }
    switch (op) {
    case Tok::Plus: return {b.CreateAdd(x.v, y.v), t};
    case Tok::Minus: return {b.CreateSub(x.v, y.v), t};
    case Tok::Star: return {b.CreateMul(x.v, y.v), t};
    case Tok::Amp: return {b.CreateAnd(x.v, y.v), t};
    case Tok::Pipe: return {b.CreateOr(x.v, y.v), t};
    case Tok::Caret: return {b.CreateXor(x.v, y.v), t};
    default: llvm_unreachable("unknown operator");
    }
  }

  Val pointerArith(Tok op, Val x, Val y, Loc loc) {
    if (x.t->isPtr() && y.t->isPtr()) {
      if (isComparison(op) &&
          (x.t == y.t || x.t->elem == voidT || y.t->elem == voidT))
        return compare(op, x.v, y.v, false, false);
      if (op == Tok::Minus && x.t == y.t) {
        requireSized(x.t->elem, loc);
        auto *diff = b.CreateSub(b.CreatePtrToInt(x.v, b.getInt64Ty()),
                                 b.CreatePtrToInt(y.v, b.getInt64Ty()));
        return {b.CreateSDiv(diff, b.getInt64(sizeOf(x.t->elem))), longT};
      }
      mismatch(x, y, loc);
    }
    if (y.t->isPtr() && op == Tok::Plus)
      std::swap(x, y);
    if (!x.t->isPtr() || !y.t->isInteger() ||
        (op != Tok::Plus && op != Tok::Minus))
      mismatch(x, y, loc);
    requireSized(x.t->elem, loc);
    llvm::Value *n = convert(y, longT, loc).v;
    if (op == Tok::Minus)
      n = b.CreateNeg(n);
    return {b.CreateGEP(memType(x.t->elem), x.v, n), x.t};
  }

  [[noreturn]] void mismatch(Val x, Val y, Loc loc) {
    fail(loc, "'" + x.t->str() + "' e '" + y.t->str() + "' no i va d'acordo");
  }

  Val shortCircuit(const Expr &e) {
    bool isAnd = e.op == Tok::AmpAmp;
    auto *x = truth(value(*e.kids[0]), e.kids[0]->loc);
    auto *from = b.GetInsertBlock();
    auto *rhs = block("drio"), *end = block("fin");
    b.CreateCondBr(x, isAnd ? rhs : end, isAnd ? end : rhs);
    b.SetInsertPoint(rhs);
    auto *y = truth(value(*e.kids[1]), e.kids[1]->loc);
    auto *rhsEnd = b.GetInsertBlock();
    b.CreateBr(end);
    b.SetInsertPoint(end);
    auto *phi = b.CreatePHI(b.getInt1Ty(), 2);
    phi->addIncoming(b.getInt1(!isAnd), from);
    phi->addIncoming(y, rhsEnd);
    return {phi, boolT};
  }

  Val conditional(const Expr &e) {
    auto *c = truth(value(*e.kids[0]), e.kids[0]->loc);
    auto *yes = block("si"), *no = block("no"), *end = block("fin");
    b.CreateCondBr(c, yes, no);
    b.SetInsertPoint(yes);
    Val x = value(*e.kids[1]);
    auto *yesEnd = b.GetInsertBlock();
    b.SetInsertPoint(no);
    Val y = value(*e.kids[2]);

    const Type *t = x.t;
    if (x.t != y.t) {
      if (x.t->isNumeric() && y.t->isNumeric())
        t = common(x.t, y.t);
      else if (x.t->isPtr() && y.t->isPtr() && x.t->elem == voidT)
        t = y.t;
      else if (!(x.t->isPtr() && y.t->isPtr() && y.t->elem == voidT))
        mismatch(x, y, e.loc);
    }
    y = convert(y, t, e.loc);
    b.CreateBr(end);
    auto *noEnd = b.GetInsertBlock();
    b.SetInsertPoint(yesEnd);
    x = convert(x, t, e.loc);
    b.CreateBr(end);
    b.SetInsertPoint(end);
    if (t == voidT)
      return {nullptr, voidT};
    auto *phi = b.CreatePHI(valueType(t), 2);
    phi->addIncoming(x.v, yesEnd);
    phi->addIncoming(y.v, noEnd);
    return {phi, t};
  }

  Val call(const Expr &e) {
    Function *f = nullptr;
    if (auto it = funcs.find(e.text); it != funcs.end())
      f = &it->second;
    else
      f = builtin(e.text);
    if (!f)
      fail(e.loc, "no conoso nisuna funsion '" + e.text + "'");
    size_t want = f->params.size(), got = e.kids.size();
    if (f->variadic ? got < want : got != want)
      fail(e.loc, "'" + e.text + "' la vol " + (f->variadic ? "almanco " : "") +
                      std::to_string(want) + " argomenti, no " +
                      std::to_string(got));

    std::vector<llvm::Value *> args;
    llvm::Value *result = nullptr;
    if (f->ret->kind == Type::Struct)
      args.push_back(result = slot(f->ret));
    for (size_t i = 0; i < got; ++i) {
      const Expr &k = *e.kids[i];
      Val v = value(k);
      if (i < want) {
        v = convert(v, f->params[i], k.loc);
        if (v.t->kind == Type::Struct) {
          auto *copy = slot(v.t);
          store(copy, v);
          v.v = copy;
        }
      } else {
        if (!v.t->isScalar())
          fail(k.loc, "no se pol pasar un '" + v.t->str() + "' qua");
        v = convert(v, promoted(v.t), k.loc);
      }
      args.push_back(v.v);
    }
    auto *c = b.CreateCall(f->fn, args);
    c->setAttributes(f->fn->getAttributes());
    return {result ? result : c, f->ret};
  }

  // --- constants ------------------------------------------------------------
  /// Generates code into a function that is thrown away afterwards. Returns
  /// whether nothing at all was emitted, i.e. everything folded to constants.
  template <class Body> bool scratch(Body body) {
    auto saved = b.saveIP();
    auto *savedFn = fn;
    fn = llvm::Function::Create(llvm::FunctionType::get(b.getVoidTy(), false),
                                llvm::Function::PrivateLinkage, "", mod);
    b.SetInsertPoint(llvm::BasicBlock::Create(ctx, "", fn));
    auto restore = [&] {
      fn->eraseFromParent();
      fn = savedFn;
      b.restoreIP(saved);
    };
    bool empty;
    try {
      body();
      empty = fn->size() == 1 && fn->getEntryBlock().empty();
    } catch (...) {
      restore();
      throw;
    }
    restore();
    return empty;
  }

  llvm::Constant *constant(const Expr &e, const Type *t) {
    llvm::Constant *c = nullptr;
    bool folded = scratch([&] {
      Val v = convert(value(e), t, e.loc);
      if (t == boolT)
        v.v = b.CreateZExt(v.v, b.getInt8Ty());
      if (t->isScalar())
        c = llvm::dyn_cast<llvm::Constant>(v.v);
    });
    if (!folded || !c)
      fail(e.loc, "qua ghe vol un valor fiso, che se sapia za prima de corar");
    return c;
  }

  /// Checks a string or brace initialiser against an array or structure type,
  /// and gives the type of each element in turn.
  const Type *elementType(const Type *t, const Expr &list, size_t i) {
    if (t->kind == Type::Array) {
      if (i >= t->count)
        fail(list.kids[i]->loc, "masa valori: el vetor el ghin tien " +
                                    std::to_string(t->count));
      return t->elem;
    }
    if (t->kind != Type::Struct)
      fail(list.loc, "'{...}' el val solo par vetori e struture");
    if (i >= t->def->fields.size())
      fail(list.kids[i]->loc, "masa valori: la strutura la ga " +
                                  std::to_string(t->def->fields.size()) +
                                  " canpi");
    return t->def->fields[i].type;
  }

  static bool isText(const Expr &e, const Type *t) {
    return e.kind == Expr::StrLit && t->kind == Type::Array &&
           t->elem->kind == Type::Char;
  }
  void checkTextFits(const Expr &e, const Type *t) {
    // As in C, the final zero byte may be left out when there is no room.
    if (e.text.size() > t->count)
      fail(e.loc, "el testo no'l ghe sta rento el vetor");
  }

  llvm::Constant *constantInit(const Type *t, const Expr &e) {
    if (isText(e, t)) {
      checkTextFits(e, t);
      std::string bytes = e.text;
      bytes.resize(t->count, '\0');
      return llvm::ConstantDataArray::getString(ctx, bytes, false);
    }
    if (e.kind != Expr::InitList) {
      if (t->kind == Type::Array)
        fail(e.loc, "un vetor el scominsia co '{...}'");
      return constant(e, t);
    }
    std::vector<llvm::Constant *> items;
    for (size_t i = 0; i < e.kids.size(); ++i)
      items.push_back(constantInit(elementType(t, e, i), *e.kids[i]));
    if (t->kind == Type::Array) {
      if (items.empty())
        return llvm::Constant::getNullValue(memType(t));
      items.resize(t->count, llvm::Constant::getNullValue(memType(t->elem)));
      return llvm::ConstantArray::get(
          llvm::cast<llvm::ArrayType>(memType(t)), items);
    }
    if (t->kind != Type::Struct)
      fail(e.loc, "'{...}' el val solo par vetori e struture");
    for (size_t i = items.size(); i < t->def->fields.size(); ++i)
      items.push_back(
          llvm::Constant::getNullValue(memType(t->def->fields[i].type)));
    return llvm::ConstantStruct::get(llvm::cast<llvm::StructType>(memType(t)),
                                     items);
  }

  // --- variables ------------------------------------------------------------
  void bind(Loc loc, const std::string &name, Val addr) {
    if (!scopes.back().emplace(name, addr).second)
      fail(loc, "'" + name + "' el ghe xè za");
  }

  void global(VarDecl &g) {
    if (funcs.count(g.name))
      fail(g.loc, "'" + g.name + "' el ghe xè za");
    auto *init = g.init ? constantInit(g.type, *g.init)
                        : llvm::Constant::getNullValue(memType(g.type));
    auto *v = new llvm::GlobalVariable(mod, memType(g.type), false,
                                       llvm::GlobalValue::InternalLinkage, init,
                                       g.name);
    bind(g.loc, g.name, {v, g.type});
  }

  void local(VarDecl &d) {
    auto *addr = slot(d.type, d.name);
    if (d.init)
      initialise(addr, d.type, *d.init);
    else
      clear(addr, d.type); // unlike C, variables always start from zero
    bind(d.loc, d.name, {addr, d.type});
  }

  void initialise(llvm::Value *addr, const Type *t, const Expr &e) {
    if (e.kind == Expr::InitList) {
      clear(addr, t);
      fillList(addr, t, e);
    } else {
      fill(addr, t, e);
    }
  }

  /// Like initialise, for memory that is already zero.
  void fill(llvm::Value *addr, const Type *t, const Expr &e) {
    if (e.kind == Expr::InitList) {
      fillList(addr, t, e);
    } else if (isText(e, t)) {
      auto *text = new llvm::GlobalVariable(
          mod, memType(t), true, llvm::GlobalValue::PrivateLinkage,
          constantInit(t, e), "testo");
      b.CreateMemCpy(addr, alignOf(t), text, alignOf(t), sizeOf(t));
    } else if (t->kind == Type::Array) {
      fail(e.loc, "un vetor el scominsia co '{...}'");
    } else {
      store(addr, convert(value(e), t, e.loc));
    }
  }

  void fillList(llvm::Value *addr, const Type *t, const Expr &e) {
    if (t->isScalar())
      fail(e.loc, "'{...}' el val solo par vetori e struture");
    for (size_t i = 0; i < e.kids.size(); ++i) {
      const Type *et = elementType(t, e, i);
      fill(b.CreateConstInBoundsGEP2_32(memType(t), addr, 0, i), et,
           *e.kids[i]);
    }
  }

  // --- functions ------------------------------------------------------------
  llvm::Function *symbol(Loc loc, const std::string &name, const Function &f) {
    std::vector<llvm::Type *> params;
    llvm::Type *ret = valueType(f.ret);
    if (f.ret->kind == Type::Struct) {
      params.push_back(b.getPtrTy());
      ret = b.getVoidTy();
    }
    for (auto *p : f.params)
      params.push_back(valueType(p));
    auto *ty = llvm::FunctionType::get(ret, params, f.variadic);
    if (auto *old = mod.getFunction(name)) {
      if (old->getFunctionType() != ty)
        fail(loc, "'" + name + "' la ghe xè za, ma fata difarente");
      return old;
    }
    auto *fn = llvm::Function::Create(ty, llvm::Function::ExternalLinkage, name,
                                      mod);
    // The C ABI wants small integers widened by the caller.
    auto widen = [](const Type *t) {
      return t->kind == Type::Bool   ? llvm::Attribute::ZExt
             : t->kind == Type::Char ? llvm::Attribute::SExt
                                     : llvm::Attribute::None;
    };
    if (auto a = widen(f.ret); a != llvm::Attribute::None)
      fn->addRetAttr(a);
    size_t hidden = params.size() - f.params.size();
    for (size_t i = 0; i < f.params.size(); ++i)
      if (auto a = widen(f.params[i]); a != llvm::Attribute::None)
        fn->addParamAttr(i + hidden, a);
    return fn;
  }

  /// The C library under Venetian names, declared the first time it is used.
  Function *builtin(const std::string &name) {
    const Type *text = types.ptr(charT), *any = types.ptr(voidT);
    struct Entry {
      const char *symbol;
      const Type *ret;
      std::vector<const Type *> params;
      bool variadic = false;
    };
    const std::map<std::string, Entry> library = {
        {"scrivi", {"printf", intT, {text}, true}},
        {"lexi", {"scanf", intT, {text}, true}},
        {"ciapa", {"malloc", any, {longT}}},
        {"mola", {"free", voidT, {any}}},
        {"longhesa", {"strlen", longT, {text}}},
        {"raixa", {"sqrt", doubleT, {doubleT}}},
        {"raìxa", {"sqrt", doubleT, {doubleT}}},
        {"va_fora", {"exit", voidT, {intT}}},
    };
    auto it = library.find(name);
    if (it == library.end())
      return nullptr;
    auto &entry = it->second;
    Function f{nullptr, entry.ret, entry.params, entry.variadic};
    f.fn = symbol({}, entry.symbol, f);
    return &funcs.emplace(name, f).first->second;
  }

  void declare(FuncDecl &d) {
    Function f{nullptr, d.ret, {}, d.variadic};
    for (auto &p : d.params)
      f.params.push_back(p.type);
    bool main = d.name == "prinsipal";
    if (main) {
      bool args = f.params.size() == 2 && f.params[0] == intT &&
                  f.params[1] == types.ptr(types.ptr(charT));
      if (d.ret != intT || (!f.params.empty() && !args))
        fail(d.loc, "la funsion prinsipal la ga da èser 'intiero prinsipal()' o "
                    "'intiero prinsipal(intiero n, caràtere **argomenti)'");
    }
    auto it = funcs.find(d.name);
    if (it != funcs.end()) {
      auto &old = it->second;
      if (old.ret != f.ret || old.params != f.params ||
          old.variadic != f.variadic)
        fail(d.loc, "'" + d.name + "' la ghe xè za, ma fata difarente");
      return;
    }
    f.fn = symbol(d.loc, main ? "main" : d.name, f);
    funcs.emplace(d.name, f);
  }

  void define(FuncDecl &d) {
    fn = funcs.at(d.name).fn;
    if (!fn->empty())
      fail(d.loc, "la funsion '" + d.name + "' la ga za un corpo");
    retType = d.ret;
    isMain = d.name == "prinsipal";
    b.SetInsertPoint(llvm::BasicBlock::Create(ctx, "scominsio", fn));
    scopes.emplace_back();
    auto arg = fn->arg_begin();
    retSlot = d.ret->kind == Type::Struct ? &*arg++ : nullptr;
    for (auto &p : d.params) {
      llvm::Value *addr = &*arg++;
      addr->setName(p.name);
      if (p.type->kind != Type::Struct) { // a strutura is already our own copy
        auto *s = slot(p.type, p.name);
        store(s, {addr, p.type});
        addr = s;
      }
      bind(p.loc, p.name, {addr, p.type});
    }
    statement(*d.body);
    scopes.pop_back();
    finish(d);
  }

  /// Closes the last block, which is a mistake if it can be reached and the
  /// function should have returned something.
  void finish(FuncDecl &d) {
    if (retType == voidT) {
      b.CreateRetVoid();
    } else if (isMain) {
      b.CreateRet(b.getInt32(0));
    } else {
      auto *marker = b.CreateUnreachable();
      llvm::EliminateUnreachableBlocks(*fn);
      for (auto &block : *fn)
        if (block.getTerminator() == marker)
          fail(d.loc, "'" + d.name + "' la pol finir sensa tornar un '" +
                          retType->str() + "'");
      return;
    }
    llvm::EliminateUnreachableBlocks(*fn);
  }

  // --- statements -----------------------------------------------------------
  llvm::BasicBlock *block(const char *name) {
    return llvm::BasicBlock::Create(ctx, name, fn);
  }
  /// Somewhere to put code that follows a jump; removed by finish().
  void afterJump() { b.SetInsertPoint(block("morto")); }

  void branch(const Expr *cond, llvm::BasicBlock *yes, llvm::BasicBlock *no) {
    auto *c = cond ? truth(value(*cond), cond->loc) : b.getTrue();
    // Resolving constants here lets finish() see that "finché (vero)" loops.
    if (auto *k = llvm::dyn_cast<llvm::ConstantInt>(c))
      b.CreateBr(k->isOne() ? yes : no);
    else
      b.CreateCondBr(c, yes, no);
  }

  void loopBody(Stmt &body, llvm::BasicBlock *next, llvm::BasicBlock *end) {
    breaks.push_back(end);
    continues.push_back(next);
    scoped(body);
    breaks.pop_back();
    continues.pop_back();
    b.CreateBr(next);
  }

  /// A statement that is somebody's body always has its own scope.
  void scoped(Stmt &s) {
    scopes.emplace_back();
    statement(s);
    scopes.pop_back();
  }

  void statement(Stmt &s) {
    switch (s.kind) {
    case Stmt::Empty:
      return;
    case Stmt::Expression:
      value(*s.expr);
      return;
    case Stmt::Decl:
      for (auto &d : s.decls)
        local(d);
      return;
    case Stmt::Block:
      scopes.emplace_back();
      for (auto &k : s.body)
        statement(*k);
      scopes.pop_back();
      return;
    case Stmt::If: {
      bool hasElse = s.body.size() > 1;
      auto *yes = block("se"), *end = block("fin");
      auto *no = hasElse ? block("seno") : end;
      branch(s.expr.get(), yes, no);
      b.SetInsertPoint(yes);
      scoped(*s.body[0]);
      b.CreateBr(end);
      if (hasElse) {
        b.SetInsertPoint(no);
        scoped(*s.body[1]);
        b.CreateBr(end);
      }
      b.SetInsertPoint(end);
      return;
    }
    case Stmt::While: {
      auto *test = block("finche"), *body = block("corpo"), *end = block("fin");
      b.CreateBr(test);
      b.SetInsertPoint(test);
      branch(s.expr.get(), body, end);
      b.SetInsertPoint(body);
      loopBody(*s.body[0], test, end);
      b.SetInsertPoint(end);
      return;
    }
    case Stmt::DoWhile: {
      auto *body = block("corpo"), *test = block("finche"), *end = block("fin");
      b.CreateBr(body);
      b.SetInsertPoint(body);
      loopBody(*s.body[0], test, end);
      b.SetInsertPoint(test);
      branch(s.expr.get(), body, end);
      b.SetInsertPoint(end);
      return;
    }
    case Stmt::For: {
      scopes.emplace_back();
      statement(*s.body[0]);
      auto *test = block("par"), *body = block("corpo"), *step = block("paso"),
           *end = block("fin");
      b.CreateBr(test);
      b.SetInsertPoint(test);
      branch(s.expr.get(), body, end);
      b.SetInsertPoint(body);
      loopBody(*s.body[1], step, end);
      b.SetInsertPoint(step);
      if (s.step)
        value(*s.step);
      b.CreateBr(test);
      b.SetInsertPoint(end);
      scopes.pop_back();
      return;
    }
    case Stmt::Switch: {
      Val v = value(*s.expr);
      if (!v.t->isInteger())
        fail(s.expr->loc, "'sielgi' el vol un nùmaro intiero, no '" +
                              v.t->str() + "'");
      v = convert(v, promoted(v.t), s.loc);
      auto *end = block("fin");
      switches.push_back({b.CreateSwitch(v.v, end), v.t, false});
      breaks.push_back(end);
      afterJump();
      scoped(*s.body[0]);
      b.CreateBr(end);
      breaks.pop_back();
      switches.pop_back();
      b.SetInsertPoint(end);
      return;
    }
    case Stmt::Case: case Stmt::Default: {
      if (switches.empty())
        fail(s.loc, "'caxo' e 'altro' i va solo rento un 'sielgi'");
      auto *here = block("caxo");
      auto &sw = switches.back();
      if (s.kind == Stmt::Default) {
        if (sw.hasDefault)
          fail(s.loc, "un 'sielgi' el pol ver un solo 'altro'");
        sw.hasDefault = true;
        sw.inst->setDefaultDest(here);
      } else {
        auto *k = llvm::dyn_cast<llvm::ConstantInt>(constant(*s.expr, sw.type));
        if (!k)
          fail(s.loc, "qua ghe vol un nùmaro fiso");
        if (sw.inst->findCaseValue(k) != sw.inst->case_default())
          fail(s.loc, "sto caxo el ghe xè za");
        sw.inst->addCase(k, here);
      }
      b.CreateBr(here); // fall through from the case above
      b.SetInsertPoint(here);
      return;
    }
    case Stmt::Break: case Stmt::Continue: {
      auto &targets = s.kind == Stmt::Break ? breaks : continues;
      if (targets.empty())
        fail(s.loc, s.kind == Stmt::Break
                        ? "'ronpi' el va solo rento un giro o un 'sielgi'"
                        : "'vanti' el va solo rento un giro");
      b.CreateBr(targets.back());
      afterJump();
      return;
    }
    case Stmt::Return: {
      if (!s.expr) {
        if (retType != voidT)
          fail(s.loc, "qua ghe vol un '" + retType->str() + "' da tornar");
        b.CreateRetVoid();
      } else {
        if (retType == voidT)
          fail(s.loc, "na funsion 'vodo' no la torna gnente");
        Val v = convert(value(*s.expr), retType, s.expr->loc);
        if (retSlot) {
          store(retSlot, v);
          b.CreateRetVoid();
        } else {
          b.CreateRet(v.v);
        }
      }
      afterJump();
      return;
    }
    }
  }
};

} // namespace

void generate(Program &program, llvm::Module &module) {
  CodeGen(program, module).run();
}

} // namespace xe
