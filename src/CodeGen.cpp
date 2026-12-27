// Type checking and lowering to LLVM IR, in one pass over the AST.
//
// Conventions used throughout:
//  * lògico is i1 as a value and i8 in memory, like C's _Bool.
//  * A strutura or union value is represented by the address of its bytes. Passing one
//    follows the C calling convention (see Abi). Large structures therefore
//    never become LLVM aggregates.
//  * The type of a value is never "fiso"; the type of a place may be.
//  * Expressions decay arrays and functions to pointers; place() is the way to avoid that.
#include "CodeGen.h"
#include "Debug.h"
#include <llvm/IR/IRBuilder.h>
#include <llvm/IR/Verifier.h>
#include <llvm/Support/raw_ostream.h>
#include <llvm/Transforms/Utils/BasicBlockUtils.h>
#include <optional>

namespace xe {
namespace {

struct Val {
  llvm::Value *v;
  const Type *t;
  int bit = 0, width = 0; ///< for the place of a bit field; v is its unit
};

/// How a function type looks to LLVM, following the System V ABI on x86-64:
/// structures up to 16 bytes travel in registers, in one or two pieces.
struct Abi {
  struct Pass {
    /// Direct: as it is. Pieces: loaded as these types. Memory: by address.
    enum { Direct, Pieces, Memory } how = Direct;
    std::vector<llvm::Type *> pieces = {};
  };
  llvm::FunctionType *type;
  llvm::AttributeList attributes;
  Pass ret;
  std::vector<Pass> params;
};

/// One element of an initialiser, placed at an offset from the start.
struct Leaf {
  uint64_t offset;
  int bit, width;
  const Type *t;
  const Expr *e;
};

struct Function {
  llvm::Function *fn;
  const Type *type;
};

class CodeGen {
public:
  CodeGen(Program &p, llvm::Module &m, Debug *debug)
      : prog(p), types(p.types), mod(m), ctx(m.getContext()), b(ctx),
        debug(debug),
        voidT(types.basic(Type::Void)), boolT(types.basic(Type::Bool)),
        charT(types.basic(Type::Char)), intT(types.basic(Type::Int)),
        uintT(types.basic(Type::UInt)), longT(types.basic(Type::Long)),
        ulongT(types.basic(Type::ULong)), floatT(types.basic(Type::Float)),
        doubleT(types.basic(Type::Double)) {}

  void run() {
    for (auto &f : prog.funcs)
      declare(f);
    push();
    for (auto &g : prog.globals)
      global(g);
    for (auto &f : prog.funcs)
      if (f.body)
        define(f);
    for (auto &f : prog.funcs) {
      auto *fn = funcs.at(f.name).fn;
      if (!f.isStatic || !fn || !fn->empty())
        continue;
      if (!fn->use_empty())
        fail(f.loc, "la funsion statica '" + f.name + "' no la ga un corpo");
      fn->eraseFromParent();
      funcs.at(f.name).fn = nullptr;
    }
    if (debug)
      debug->finish();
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
  Debug *debug; ///< may be null
  const Type *voidT, *boolT, *charT, *intT, *uintT, *longT, *ulongT, *floatT,
      *doubleT;

  std::map<std::string, Function> funcs;
  std::vector<std::map<std::string, Val>> scopes; ///< name -> address
  std::map<const StructDef *, llvm::Type *> structTypes;
  std::map<const Type *, Abi> abis;

  // State of the function being generated.
  llvm::Function *fn = nullptr;
  const Type *fnType = nullptr, *retType = nullptr;
  llvm::Value *retSlot = nullptr; ///< where to write a returned strutura
  bool isMain = false;
  struct Label {
    llvm::BasicBlock *block;
    Loc loc;
    bool defined;
  };
  std::map<std::string, Label> labels;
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

  void push() {
    scopes.emplace_back();
    if (debug)
      debug->push(b);
  }
  void pop() {
    scopes.pop_back();
    if (debug)
      debug->pop();
  }

  /// Attributes the code generated during its lifetime to a source position.
  struct At {
    CodeGen &g;
    llvm::DebugLoc saved;
    At(CodeGen &g, Loc loc) : g(g) {
      if (!g.debug)
        return;
      saved = g.b.getCurrentDebugLocation();
      g.b.SetCurrentDebugLocation(g.debug->location(loc));
    }
    ~At() {
      if (g.debug)
        g.b.SetCurrentDebugLocation(saved);
    }
  };

  // --- types ----------------------------------------------------------------
  llvm::Type *memType(const Type *t) {
    switch (t->kind) {
    case Type::Void: return b.getVoidTy();
    case Type::Bool: case Type::Char: case Type::UChar: return b.getInt8Ty();
    case Type::Short: case Type::UShort: return b.getInt16Ty();
    case Type::Int: case Type::UInt: return b.getInt32Ty();
    case Type::Long: case Type::ULong: return b.getInt64Ty();
    case Type::Float: return b.getFloatTy();
    case Type::Double: return b.getDoubleTy();
    case Type::Ptr: return b.getPtrTy();
    case Type::Array: return llvm::ArrayType::get(memType(t->elem), t->count);
    case Type::Struct: {
      auto &st = structTypes[t->def];
      if (!st) // the recursive calls may add entries; std::map does not mind
        st = structType(*t->def);
      return st;
    }
    case Type::Func: break;
    }
    llvm_unreachable("type without a size");
  }

  llvm::Type *structType(const StructDef &def) {
    llvm::Type *type;
    if (def.isUnion || def.hasBits) {
      // LLVM has no such thing: use a block with the right size and alignment.
      type = llvm::ArrayType::get(b.getIntNTy(def.align * 8),
                                  def.size / def.align);
    } else {
      std::vector<llvm::Type *> fields;
      for (auto &f : def.fields)
        fields.push_back(memType(f.type));
      type = llvm::StructType::create(ctx, fields, def.name);
    }
    auto &dl = mod.getDataLayout();
    if (dl.getTypeAllocSize(type) != def.size ||
        dl.getABITypeAlign(type).value() != def.align)
      throw std::runtime_error("eròr interno: misura sbalià de '" + def.name +
                               "'");
    return type;
  }

  Val field(Val base, size_t i) {
    auto &def = *base.t->def;
    auto &f = def.fields[i];
    auto *addr = def.isUnion || def.hasBits
                     ? b.CreateConstInBoundsGEP1_64(b.getInt8Ty(), base.v,
                                                    f.offset)
                     : b.CreateStructGEP(memType(base.t), base.v, i);
    return {addr, base.t->fiso ? types.fiso(f.type) : f.type, f.bit,
            std::max(f.width, 0)};
  }

  /// Finds a field by name, looking inside anonymous members too.
  std::optional<Val> findField(Val base, const std::string &name) {
    auto &fields = base.t->def->fields;
    for (size_t i = 0; i < fields.size(); ++i) {
      if (fields[i].isPadding())
        continue;
      if (fields[i].name == name)
        return field(base, i);
      if (fields[i].name.empty())
        if (auto f = findField(field(base, i), name))
          return f;
    }
    return std::nullopt;
  }

  llvm::Type *valueType(const Type *t) {
    if (t->kind == Type::Bool)
      return b.getInt1Ty();
    return t->kind == Type::Struct ? b.getPtrTy() : memType(t);
  }

  void requireSized(const Type *t, Loc loc) {
    if (t->kind == Type::Void)
      fail(loc, "el vodo no'l ga grandesa: prima ghe vol un cast");
    if (t->kind == Type::Func)
      fail(loc, "na funsion no la ga grandesa");
    if (t->kind == Type::Array && t->count == 0)
      fail(loc, "no se sa quanto longo che xè sto vetor");
    if (t->kind == Type::Struct && !t->def->complete)
      fail(loc, "'" + t->str() + "' no la xè gnancora definìa");
  }

  uint64_t sizeOf(const Type *t) {
    return t->size();
  }
  llvm::Align alignOf(const Type *t) {
    return llvm::Align(t->align());
  }

  // --- memory ---------------------------------------------------------------
  llvm::AllocaInst *slot(const Type *t, const std::string &name = "") {
    auto &entry = fn->getEntryBlock();
    llvm::IRBuilder<> at(&entry, entry.begin());
    return at.CreateAlloca(memType(t), nullptr, name);
  }

  Val load(Val addr) {
    const Type *t = types.plain(addr.t);
    if (t->kind == Type::Struct)
      return {addr.v, t};
    auto *ty = memType(t);
    llvm::Value *v = b.CreateLoad(ty, addr.v);
    if (addr.width) {
      int size = ty->getIntegerBitWidth();
      v = b.CreateShl(v, size - addr.bit - addr.width);
      v = t->isUnsigned() ? b.CreateLShr(v, size - addr.width)
                          : b.CreateAShr(v, size - addr.width);
      // As in C, an unsigned field that fits an intiero is read as one.
      if (t == uintT && addr.width < 32)
        t = intT;
    }
    if (t == boolT)
      v = b.CreateICmpNE(v, b.getInt8(0));
    return {v, t};
  }

  void store(Val addr, Val v) {
    if (v.t->kind == Type::Struct) {
      if (addr.v != v.v)
        b.CreateMemMove(addr.v, alignOf(v.t), v.v, alignOf(v.t), sizeOf(v.t));
      return;
    }
    if (v.t == boolT)
      v.v = b.CreateZExt(v.v, b.getInt8Ty());
    if (addr.width) {
      auto *ty = v.v->getType();
      auto mask = llvm::APInt::getBitsSet(ty->getIntegerBitWidth(), addr.bit,
                                          addr.bit + addr.width);
      auto *old = b.CreateAnd(b.CreateLoad(ty, addr.v),
                              llvm::ConstantInt::get(ctx, ~mask));
      v.v = b.CreateAnd(b.CreateShl(v.v, addr.bit),
                        llvm::ConstantInt::get(ctx, mask));
      v.v = b.CreateOr(old, v.v);
    }
    b.CreateStore(v.v, addr.v);
  }

  void clear(llvm::Value *addr, const Type *t) {
    if (t->isScalar())
      b.CreateStore(llvm::Constant::getNullValue(memType(t)), addr);
    else
      b.CreateMemSet(addr, b.getInt8(0), sizeOf(t), alignOf(t));
  }

  // --- fiso ---
  /// Ignoring "fiso" on the type itself, or on the elements of an array.
  const Type *bare(const Type *t) {
    return t->kind == Type::Array ? types.array(bare(t->elem), t->count)
                                  : types.plain(t);
  }
  static bool isFiso(const Type *t) {
    while (t->kind == Type::Array)
      t = t->elem;
    return t->fiso;
  }
  /// Whether it is, or holds, something that must not change.
  static bool hasFiso(const Type *t) {
    while (t->kind == Type::Array)
      t = t->elem;
    if (t->fiso)
      return true;
    if (t->kind == Type::Struct)
      for (auto &f : t->def->fields)
        if (hasFiso(f.type))
          return true;
    return false;
  }
  static bool toVoid(const Type *t) { return t->elem->kind == Type::Void; }
  /// Whether two pointers can be mixed, apart from what is "fiso".
  bool related(const Type *x, const Type *y) {
    return toVoid(x) || toVoid(y) || bare(x->elem) == bare(y->elem);
  }

  // --- conversions ----------------------------------------------------------
  Val convert(Val v, const Type *to, Loc loc, bool isExplicit = false) {
    const Type *from = v.t;
    to = types.plain(to);
    if (from == to)
      return v;
    if (from->isNumeric() && to->isNumeric()) {
      if (to == boolT)
        return {truth(v, loc), boolT};
      llvm::Type *ty = valueType(to);
      if (from->isFloating() && to->isFloating())
        return {b.CreateFPCast(v.v, ty), to};
      if (to->isFloating())
        return {from->isUnsigned() ? b.CreateUIToFP(v.v, ty)
                                   : b.CreateSIToFP(v.v, ty), to};
      if (from->isFloating()) // saturates, so that no input is undefined
        return {b.CreateIntrinsic(to->isUnsigned()
                                      ? llvm::Intrinsic::fptoui_sat
                                      : llvm::Intrinsic::fptosi_sat,
                                  {ty, v.v->getType()}, {v.v}), to};
      return {b.CreateIntCast(v.v, ty, !from->isUnsigned()), to};
    }
    if (from->isPtr() && to->isPtr() &&
        (isExplicit ||
         (related(from, to) && (!isFiso(from->elem) || isFiso(to->elem)))))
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
    return v.t->isFloating() ? b.CreateFCmpUNE(v.v, zero)
                          : b.CreateICmpNE(v.v, zero);
  }

  const Type *promoted(const Type *t) {
    return t->isInteger() && t->kind < Type::Int ? intT : t;
  }
  const Type *common(const Type *x, const Type *y) {
    // Kinds are declared in the order of the C conversion rules: the later one
    // wins, and everything below intiero becomes intiero.
    return promoted(x->kind > y->kind ? x : y);
  }

  // --- places ---------------------------------------------------------------
  static bool isPlace(const Expr &e) {
    switch (e.kind) {
    case Expr::Name: case Expr::Index: case Expr::StrLit:
    case Expr::Compound:
      return true;
    case Expr::Unary: return e.op == Tok::Star;
    case Expr::Member: return isPlace(*e.kids[0]);
    default: return false;
    }
  }

  Val lookup(const Expr &e) {
    for (auto s = scopes.rbegin(); s != scopes.rend(); ++s)
      if (auto it = s->find(e.text); it != s->end())
        return it->second;
    if (auto *f = function(e.text))
      return {f->fn, f->type};
    fail(e.loc, "no so miga cossa che xè '" + e.text + "'");
  }

  /// The address of an expression, with the type of what is stored there.
  Val place(const Expr &e) {
    At at(*this, e.loc);
    switch (e.kind) {
    case Expr::Name:
      return lookup(e);
    case Expr::Compound: {
      const Type *t = e.type;
      auto elements = leaves(t, *e.kids[0]);
      auto *addr = slot(t);
      clear(addr, t);
      for (auto &l : elements)
        initialise(addr, l);
      return {addr, t};
    }
    case Expr::StrLit:
      return {b.CreateGlobalString(e.text, "testo", 0, &mod),
              types.array(charT, e.text.size() + 1)};
    case Expr::Unary: {
      Val p = value(*e.kids[0]);
      if (e.op != Tok::Star || !p.t->isPtr())
        fail(e.loc, "ghe vol un pontador, no un '" + p.t->str() + "'");
      if (p.t->elem->kind != Type::Func)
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
      if (auto f = base.t->def->complete ? findField(base, e.text)
                                         : std::nullopt)
        return *f;
      fail(e.loc, "'" + base.t->str() + "' no la ga el canpo '" + e.text + "'");
    }
    default:
      fail(e.loc, "sta roba no la ga un posto in memoria");
    }
  }

  // --- expressions ----------------------------------------------------------
  Val value(const Expr &e) {
    At at(*this, e.loc);
    switch (e.kind) {
    case Expr::IntLit:
      return e.isLong ? Val{b.getInt64(e.intVal), e.isUnsigned ? ulongT : longT}
                      : Val{b.getInt32(e.intVal), e.isUnsigned ? uintT : intT};
    case Expr::CharLit:
      return {b.getInt8(e.intVal), charT};
    case Expr::BoolLit:
      return {b.getInt1(e.intVal), boolT};
    case Expr::FloatLit:
      if (e.isSingle)
        return {llvm::ConstantFP::get(b.getFloatTy(), e.floatVal), floatT};
      return {llvm::ConstantFP::get(b.getDoubleTy(), e.floatVal), doubleT};
    case Expr::Null:
      return {llvm::ConstantPointerNull::get(b.getPtrTy()), types.ptr(voidT)};
    case Expr::Name: case Expr::StrLit: case Expr::Index: case Expr::Member:
    case Expr::Compound:
      return read(place(e));
    case Expr::Unary:
      return unary(e);
    case Expr::PreInc: case Expr::PostInc: {
      Val addr = target(*e.kids[0]);
      Val old = load(addr);
      Val now = convert(arith(e.op == Tok::PlusPlus ? Tok::Plus : Tok::Minus,
                              old, {b.getInt32(1), intT}, e.loc),
                        addr.t, e.loc);
      store(addr, now);
      if (e.kind == Expr::PostInc)
        return old;
      return addr.width ? load(addr) : now;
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
      store(addr, v);
      return addr.width ? load(addr) : v; // a bit field may drop some bits
    }
    case Expr::Comma:
      value(*e.kids[0]);
      return value(*e.kids[1]);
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
        Val v = isPlace(k) ? place(k) : value(k);
        if (v.width)
          fail(e.loc, "un canpo de bit no'l ga grandesa");
        t = v.t;
      });
      requireSized(t, e.loc);
      return {b.getInt64(sizeOf(t)), longT};
    }
    case Expr::InitList:
      fail(e.loc, "'{...}' el val solo par scominsiar na variàbile");
    }
    llvm_unreachable("unknown expression");
  }

  /// Reads a place as a value: arrays become a pointer to their first element,
  /// and functions a pointer to themselves.
  Val read(Val addr) {
    if (addr.t->kind == Type::Array)
      return {addr.v, types.ptr(addr.t->elem)};
    if (addr.t->kind == Type::Func)
      return {addr.v, types.ptr(addr.t)};
    return load(addr);
  }

  /// A place that can be assigned to.
  Val target(const Expr &e) {
    if (!isPlace(e))
      fail(e.loc, "a sta roba no se ghe pol dar un valor");
    Val addr = place(e);
    if (addr.t->kind == Type::Array)
      fail(e.loc, "a un vetor intiero no se ghe pol dar un valor");
    if (addr.t->kind == Type::Func)
      fail(e.loc, "a na funsion no se ghe pol dar un valor");
    requireSized(addr.t, e.loc);
    if (hasFiso(addr.t))
      fail(e.loc, "sta roba la xè fisa: no se pol canbiarla");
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
      if (p.width)
        fail(e.loc, "de un canpo de bit no se pol tor l'indirìso");
      return {p.v, types.ptr(p.t)};
    }
    Val v = value(k);
    if (e.op == Tok::Bang)
      return {b.CreateNot(truth(v, e.loc)), boolT};
    if (!v.t->isNumeric() || (e.op == Tok::Tilde && v.t->isFloating()))
      fail(e.loc, "sto segno no'l va ben co '" + v.t->str() + "'");
    v = convert(v, promoted(v.t), e.loc);
    if (e.op == Tok::Minus)
      v.v = v.t->isFloating() ? b.CreateFNeg(v.v) : b.CreateNeg(v.v);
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
      if (x.t->isFloating() || y.t->isFloating())
        mismatch(x, y, loc);
      x = convert(x, promoted(x.t), loc);
      y = convert(y, x.t, loc);
      // Only the low bits of the amount count, so every shift is defined.
      auto *mask = llvm::ConstantInt::get(y.v->getType(), x.v->getType()->getIntegerBitWidth() - 1);
      auto *amount = b.CreateAnd(y.v, mask);
      return {op == Tok::Shl ? b.CreateShl(x.v, amount)
              : x.t->isUnsigned() ? b.CreateLShr(x.v, amount)
                                  : b.CreateAShr(x.v, amount), x.t};
    }

    const Type *t = common(x.t, y.t);
    x = convert(x, t, loc);
    y = convert(y, t, loc);
    if (isComparison(op))
      return compare(op, x.v, y.v, t->isFloating(), !t->isUnsigned());
    if (t->isFloating()) {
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
      if (!t->isUnsigned() && d && n && d->isMinusOne() && n->isMinValue(true))
        fail(loc, "sta division la va fora dal tipo '" + t->str() + "'");
      if (t->isUnsigned())
        return {op == Tok::Slash ? b.CreateUDiv(x.v, y.v)
                                 : b.CreateURem(x.v, y.v), t};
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
          related(x.t, y.t))
        return compare(op, x.v, y.v, false, false);
      if (op == Tok::Minus && bare(x.t->elem) == bare(y.t->elem)) {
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
      else if (x.t->isPtr() && y.t->isPtr() && related(x.t, y.t)) {
        // The more precise of the two, and "fiso" if either is.
        t = toVoid(x.t) ? y.t : x.t;
        if (isFiso(x.t->elem) || isFiso(y.t->elem))
          t = types.ptr(types.fiso(t->elem));
      } else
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
    const Expr &callee = *e.kids[0];
    std::string name = "sta funsion";
    if (callee.kind == Expr::Name) {
      name = "'" + callee.text + "'";
      if (!isVariable(callee.text) && !function(callee.text))
        fail(e.loc, "no conoso nisuna funsion " + name);
    }
    Val f = value(callee);
    if (!f.t->isPtr() || f.t->elem->kind != Type::Func)
      fail(e.loc, "un '" + f.t->str() + "' no'l se pol ciamar: no'l xè na "
                  "funsion");
    const Type *type = f.t->elem;
    size_t want = type->params.size(), got = e.kids.size() - 1;
    if (type->variadic ? got < want : got != want)
      fail(e.loc, name + " la vol " + (type->variadic ? "almanco " : "") +
                      std::to_string(want) + " argomenti, no " +
                      std::to_string(got));

    const Abi &abi = abiOf(type);
    std::vector<llvm::Value *> args;
    llvm::Value *result = nullptr;
    if (abi.ret.how == Abi::Pass::Memory)
      args.push_back(result = slot(type->elem));
    for (size_t i = 0; i < got; ++i) {
      const Expr &k = *e.kids[i + 1];
      Val v = value(k);
      if (i >= want) {
        if (!v.t->isScalar())
          fail(k.loc, "no se pol pasar un '" + v.t->str() + "' qua");
        v = convert(v, v.t == floatT ? doubleT : promoted(v.t), k.loc);
        args.push_back(v.v);
        continue;
      }
      v = convert(v, type->params[i], k.loc);
      auto &pass = abi.params[i];
      if (pass.how == Abi::Pass::Direct) {
        args.push_back(v.v);
      } else if (pass.how == Abi::Pass::Memory) {
        auto *copy = slot(v.t);
        copy->setAlignment(std::max(copy->getAlign(), llvm::Align(8)));
        store({copy, v.t}, v);
        args.push_back(copy);
      } else {
        for (auto *piece : toPieces(v, pass))
          args.push_back(piece);
      }
    }
    auto *c = b.CreateCall(abi.type, f.v, args);
    c->setAttributes(abi.attributes);
    if (abi.ret.how == Abi::Pass::Pieces) {
      std::vector<llvm::Value *> pieces;
      for (size_t i = 0; i < abi.ret.pieces.size(); ++i)
        pieces.push_back(abi.ret.pieces.size() == 1 ? static_cast<llvm::Value *>(c)
                                                    : b.CreateExtractValue(c, i));
      result = fromPieces(pieces);
    }
    return {result ? result : c, type->elem};
  }

  // --- calling convention ---------------------------------------------------
  /// Room for a small structure and for the whole registers it travels in.
  llvm::AllocaInst *registerSlot() {
    llvm::IRBuilder<> at(&fn->getEntryBlock(), fn->getEntryBlock().begin());
    auto *s = at.CreateAlloca(llvm::ArrayType::get(b.getInt64Ty(), 2));
    s->setAlignment(llvm::Align(8));
    return s;
  }
  llvm::Value *eightbyte(llvm::Value *addr, size_t i) {
    return b.CreateConstInBoundsGEP1_64(b.getInt64Ty(), addr, i);
  }
  std::vector<llvm::Value *> toPieces(Val v, const Abi::Pass &pass) {
    auto *tmp = registerSlot();
    b.CreateMemCpy(tmp, llvm::Align(8), v.v, alignOf(v.t), sizeOf(v.t));
    std::vector<llvm::Value *> out;
    for (size_t i = 0; i < pass.pieces.size(); ++i)
      out.push_back(b.CreateLoad(pass.pieces[i], eightbyte(tmp, i)));
    return out;
  }
  llvm::Value *fromPieces(const std::vector<llvm::Value *> &pieces) {
    auto *tmp = registerSlot();
    for (size_t i = 0; i < pieces.size(); ++i)
      b.CreateStore(pieces[i], eightbyte(tmp, i));
    return tmp;
  }

  bool sysV() const {
    auto &triple = mod.getTargetTriple();
    return triple.getArch() == llvm::Triple::x86_64 && !triple.isOSWindows();
  }

  /// Which kind of register each 8 bytes want: 'i' beats 'f', 0 is unused.
  static void classify(const Type *t, uint64_t offset, char (&kinds)[2]) {
    if (t->kind == Type::Array) {
      for (uint64_t i = 0; i < t->count; ++i)
        classify(t->elem, offset + i * t->elem->size(), kinds);
    } else if (t->kind == Type::Struct) {
      for (auto &f : t->def->fields) {
        if (f.width < 0)
          classify(f.type, offset + f.offset, kinds);
        else if (!f.isPadding())
          for (int bit : {f.bit, f.bit + f.width - 1})
            kinds[(offset + f.offset + bit / 8) / 8] = 'i';
      }
    } else {
      char &k = kinds[offset / 8];
      if (!t->isFloating())
        k = 'i';
      else if (!k)
        k = 'f';
    }
  }

  /// Decides for one value, given how many registers are left.
  Abi::Pass passing(const Type *t, int &ints, int &floats) {
    if (t->kind != Type::Struct) {
      --(t->isFloating() ? floats : ints);
      return {};
    }
    if (!sysV() || t->size() > 16)
      return {Abi::Pass::Memory};
    char kinds[2] = {0, 0};
    classify(t, 0, kinds);
    Abi::Pass p{Abi::Pass::Pieces};
    int i = 0, f = 0;
    for (uint64_t at = 0; at < t->size(); at += 8) {
      if (kinds[at / 8] == 'f') {
        ++f;
        p.pieces.push_back(t->size() - at <= 4 ? b.getFloatTy()
                                               : b.getDoubleTy());
      } else {
        ++i;
        p.pieces.push_back(b.getInt64Ty());
      }
    }
    if ((i && i > ints) || (f && f > floats))
      return {Abi::Pass::Memory}; // all or nothing
    ints -= i;
    floats -= f;
    return p;
  }

  const Abi &abiOf(const Type *t) {
    auto [it, isNew] = abis.try_emplace(t);
    Abi &abi = it->second;
    if (!isNew)
      return abi;
    std::vector<llvm::Type *> params;
    std::vector<llvm::AttributeSet> attrs;
    auto add = [&](llvm::Type *ty, const llvm::AttrBuilder &a) {
      params.push_back(ty);
      attrs.push_back(llvm::AttributeSet::get(ctx, a));
    };
    // The C ABI wants small integers widened by whoever passes them.
    auto widen = [&](const Type *p) {
      llvm::AttrBuilder a(ctx);
      if (p->isInteger() && p->size() < 4)
        a.addAttribute(p->isUnsigned() ? llvm::Attribute::ZExt
                                       : llvm::Attribute::SExt);
      return a;
    };

    int ints = 2, floats = 2;
    abi.ret = passing(t->elem, ints, floats);
    llvm::Type *ret = valueType(t->elem);
    ints = 6, floats = 8;
    llvm::AttributeSet retAttrs;
    if (abi.ret.how == Abi::Pass::Memory) {
      ret = b.getVoidTy();
      llvm::AttrBuilder a(ctx);
      a.addStructRetAttr(memType(t->elem));
      a.addAlignmentAttr(alignOf(t->elem));
      add(b.getPtrTy(), a);
      --ints;
    } else if (abi.ret.how == Abi::Pass::Pieces) {
      ret = abi.ret.pieces.size() == 1
                ? abi.ret.pieces[0]
                : llvm::StructType::get(ctx, abi.ret.pieces);
    } else {
      retAttrs = llvm::AttributeSet::get(ctx, widen(t->elem));
    }
    for (auto *p : t->params) {
      abi.params.push_back(passing(p, ints, floats));
      auto &pass = abi.params.back();
      if (pass.how == Abi::Pass::Direct) {
        add(valueType(p), widen(p));
      } else if (pass.how == Abi::Pass::Pieces) {
        for (auto *piece : pass.pieces)
          add(piece, llvm::AttrBuilder(ctx));
      } else {
        llvm::AttrBuilder a(ctx);
        if (sysV()) {
          a.addByValAttr(memType(p));
          a.addAlignmentAttr(std::max(alignOf(p), llvm::Align(8)));
        }
        add(b.getPtrTy(), a);
      }
    }
    abi.type = llvm::FunctionType::get(ret, params, t->variadic);
    abi.attributes = llvm::AttributeList::get(
        ctx, {}, retAttrs, attrs);
    return abi;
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

  // --- initialisers ---------------------------------------------------------
  static constexpr uint64_t unknownLength = UINT64_MAX;

  static uint64_t memberCount(const Type *t) {
    if (t->kind == Type::Array)
      return t->count ? t->count : unknownLength;
    return t->def->fields.size();
  }
  static Leaf member(const Type *t, uint64_t i, uint64_t offset) {
    if (t->kind == Type::Array)
      return {offset + i * t->elem->size(), 0, 0, t->elem, nullptr};
    auto &f = t->def->fields[i];
    return {offset + f.offset, f.bit, std::max(f.width, 0), f.type, nullptr};
  }

  /// The member a designator names. If it is inside an anonymous member, gives
  /// that one and leaves "inside" set, to look again from there.
  static uint64_t designated(const Type *t, const Designator &d, bool &inside) {
    inside = false;
    if (t->kind == Type::Array) {
      if (!d.field.empty())
        fail(d.loc, "un vetor no'l ga canpi: ghe vol un ìndice");
      if (d.index >= memberCount(t))
        fail(d.loc, "l'ìndice el va fora dal vetor");
      return d.index;
    }
    if (d.field.empty())
      fail(d.loc, "'" + t->str() + "' no'l xè un vetor");
    auto &fields = t->def->fields;
    for (size_t i = 0; i < fields.size(); ++i) {
      if (fields[i].name == d.field)
        return i;
      if (fields[i].name.empty() && !fields[i].isPadding() &&
          hasField(fields[i].type, d.field)) {
        inside = true;
        return i;
      }
    }
    fail(d.loc, "'" + t->str() + "' no la ga el canpo '" + d.field + "'");
  }
  static bool hasField(const Type *t, const std::string &name) {
    for (auto &f : t->def->fields)
      if (f.name == name || (f.name.empty() && !f.isPadding() &&
                             hasField(f.type, name)))
        return true;
    return false;
  }

  /// Matches list items to the members of an array or structure, from item i
  /// on, following the rules of C. "braced" means the list is all for this
  /// object; otherwise it takes what it needs. "used" designators of the first
  /// item have been followed already. Returns how many members were reached.
  uint64_t members(const Type *t, const Expr &list, size_t &i, uint64_t offset,
                   bool braced, size_t used, std::vector<Leaf> &out) {
    uint64_t next = 0, reached = 0, count = memberCount(t);
    for (bool first = true; i < list.kids.size(); first = false) {
      const Expr &item = *list.kids[i];
      size_t step = first ? used : 0;
      bool inside = false;
      if (item.path.size() > step) {
        if (!braced && !first)
          break; // it speaks to the list around us
        next = designated(t, item.path[step], inside);
        step += !inside;
      } else {
        while (t->kind == Type::Struct && next < count &&
               t->def->fields[next].isPadding())
          ++next;
      }
      if (next >= count) {
        if (braced)
          fail(item.loc, "masa valori par un '" + t->str() + "'");
        break;
      }
      Leaf m = member(t, next, offset);
      if (item.path.size() > step) {
        if (!m.t->isAggregate())
          fail(item.path[step].loc, "un '" + m.t->str() + "' no'l ga canpi");
        members(m.t, list, i, m.offset, false, step, out);
      } else {
        element(m, list, i, step, out);
      }
      reached = std::max(reached, ++next);
      if (t->kind == Type::Struct && t->def->isUnion)
        next = count; // only one member of a union has a value
    }
    return reached;
  }

  void element(Leaf m, const Expr &list, size_t &i, size_t used,
               std::vector<Leaf> &out) {
    const Expr &item = *list.kids[i];
    bool whole = item.kind == Expr::InitList || isText(item, m.t) ||
                 !m.t->isAggregate();
    if (!whole && m.t->kind == Type::Struct) {
      const Type *t = types.plain(item.type ? item.type : voidT);
      if (item.kind != Expr::Compound)
        scratch([&] { t = value(item).t; });
      whole = t == types.plain(m.t);
    }
    if (whole) {
      m.e = &item;
      object(m, out);
      ++i;
    } else { // the inner braces were left out
      members(m.t, list, i, m.offset, false, used, out);
    }
  }

  /// Splits the initialiser of one object into its elements, in order. Returns
  /// the length, for an array.
  uint64_t object(Leaf o, std::vector<Leaf> &out) {
    const Expr &e = *o.e;
    if (isText(e, o.t)) {
      if (o.t->count && e.text.size() > o.t->count)
        // As in C, the final zero byte may be left out when there is no room.
        fail(e.loc, "el testo no'l ghe sta rento el vetor");
      out.push_back(o);
      return e.text.size() + 1;
    }
    if (e.kind == Expr::Compound && types.plain(e.type) == types.plain(o.t)) {
      o.e = e.kids[0].get(); // no need for a temporary
      return object(o, out);
    }
    if (e.kind != Expr::InitList) {
      if (o.t->kind == Type::Array)
        fail(e.loc, "un vetor el scominsia co '{...}'");
      out.push_back(o);
      return 0;
    }
    bool single = e.kids.size() == 1 && e.kids[0]->path.empty();
    if (o.t->isScalar() || (single && isText(*e.kids[0], o.t))) {
      if (!single || e.kids[0]->kind == Expr::InitList)
        fail(e.loc, "qua ghe vol un valor solo");
      o.e = e.kids[0].get();
      return object(o, out);
    }
    size_t i = 0;
    return members(o.t, e, i, o.offset, true, 0, out);
  }

  /// All the elements for a variable, whose length may be found on the way.
  std::vector<Leaf> leaves(const Type *&t, const Expr &init) {
    std::vector<Leaf> out;
    uint64_t n = object({0, 0, 0, t, &init}, out);
    if (t->kind == Type::Array && t->count == 0) {
      if (n > (uint64_t(1) << 40) / t->elem->size())
        fail(init.loc, "vetor masa grando");
      t = types.array(t->elem, n);
    }
    return out;
  }

  static bool isText(const Expr &e, const Type *t) {
    return e.kind == Expr::StrLit && t->kind == Type::Array &&
           (t->elem->kind == Type::Char || t->elem->kind == Type::UChar);
  }

  llvm::Constant *constantText(const Type *t, const Expr &e) {
    std::string bytes = e.text;
    bytes.resize(t->count ? t->count : bytes.size() + 1, '\0');
    return llvm::ConstantDataArray::getString(ctx, bytes, false);
  }

  /// Lays the initial value of a variable out as a packed structure with
  /// explicit padding. Its LLVM type differs from memType(d.type), but the
  /// bytes are the same, and it can hold any member of a union.
  llvm::Constant *constantInit(VarDecl &d) {
    auto elements = leaves(d.type, *d.init);
    if (d.type->isScalar())
      return constant(*elements[0].e, d.type);
    std::map<uint64_t, llvm::Constant *> pieces; // by offset
    auto sizeOfPiece = [&](llvm::Constant *c) -> uint64_t {
      return mod.getDataLayout().getTypeStoreSize(c->getType());
    };
    for (auto &l : elements) {
      auto *c = isText(*l.e, l.t) ? constantText(l.t, *l.e)
                                  : constant(*l.e, l.t);
      if (l.width) {
        addBits(pieces, l, c);
        continue;
      }
      // A later value replaces an earlier one for the same place.
      auto it = pieces.lower_bound(l.offset);
      while (it != pieces.begin() &&
             std::prev(it)->first + sizeOfPiece(std::prev(it)->second) >
                 l.offset)
        --it;
      while (it != pieces.end() && it->first < l.offset + sizeOfPiece(c))
        it = pieces.erase(it);
      pieces[l.offset] = c;
    }
    std::vector<llvm::Constant *> parts;
    uint64_t at = 0;
    auto padTo = [&](uint64_t offset) {
      if (offset > at)
        parts.push_back(llvm::Constant::getNullValue(
            llvm::ArrayType::get(b.getInt8Ty(), offset - at)));
      at = offset;
    };
    for (auto &[offset, c] : pieces) {
      padTo(offset);
      parts.push_back(c);
      at += sizeOfPiece(c);
    }
    padTo(sizeOf(d.type));
    return llvm::ConstantStruct::getAnon(ctx, parts, /*Packed=*/true);
  }

  /// Bit fields are gathered one byte at a time.
  void addBits(std::map<uint64_t, llvm::Constant *> &pieces, const Leaf &l,
               llvm::Constant *c) {
    auto *n = llvm::dyn_cast<llvm::ConstantInt>(c);
    if (!n)
      fail(l.e->loc, "qua ghe vol un nùmaro fiso");
    for (int i = 0; i < l.width; ++i) {
      int bit = l.bit + i;
      auto &piece = pieces[l.offset + bit / 8];
      auto *old = llvm::dyn_cast_or_null<llvm::ConstantInt>(piece);
      uint64_t byte = old && old->getBitWidth() == 8 ? old->getZExtValue() : 0;
      byte &= ~(1u << bit % 8);
      byte |= uint64_t(n->getValue()[i]) << bit % 8;
      piece = b.getInt8(byte);
    }
  }

  // --- variables ------------------------------------------------------------
  bool isVariable(const std::string &name) const {
    for (auto &s : scopes)
      if (s.count(name))
        return true;
    return false;
  }

  void bind(Loc loc, const std::string &name, Val addr) {
    if (!scopes.back().emplace(name, addr).second)
      fail(loc, "'" + name + "' el ghe xè za");
  }

  void global(VarDecl &g) {
    if (funcs.count(g.name))
      fail(g.loc, "'" + g.name + "' el ghe xè za");
    llvm::GlobalVariable *old = nullptr;
    if (auto it = scopes[0].find(g.name); it != scopes[0].end()) {
      const Type *t = it->second.t;
      bool same = t == g.type || (t->kind == Type::Array &&
                                  g.type->kind == Type::Array &&
                                  t->elem == g.type->elem &&
                                  (!t->count || !g.type->count));
      old = llvm::cast<llvm::GlobalVariable>(it->second.v);
      if (!same)
        fail(g.loc, "'" + g.name + "' el ghe xè za, ma fato difarente");
      if (g.foreign)
        return;
      if (!old->isDeclaration())
        fail(g.loc, "'" + g.name + "' el ghe xè za");
      if (g.isStatic)
        fail(g.loc, "'" + g.name + "' el xè foresto o statico?");
    } else if (mod.getNamedValue(g.name)) {
      fail(g.loc, "'" + g.name + "' el ghe xè za");
    }
    auto *v = variable(g, g.name,
                       g.isStatic ? llvm::GlobalValue::InternalLinkage
                                  : llvm::GlobalValue::ExternalLinkage);
    if (old) { // it was only declared, up to now
      old->replaceAllUsesWith(v);
      v->takeName(old);
      old->eraseFromParent();
    }
    scopes[0][g.name] = {v, g.type};
    if (debug && !g.foreign)
      debug->global(v, g, g.name);
  }

  /// A variable that lives as long as the program.
  llvm::GlobalVariable *variable(VarDecl &d, const std::string &name,
                                 llvm::GlobalValue::LinkageTypes linkage) {
    llvm::Constant *init = nullptr;
    if (d.init)
      init = constantInit(d);
    else if (!d.foreign)
      init = llvm::Constant::getNullValue(memType(d.type));
    auto *v = new llvm::GlobalVariable(
        mod, init ? init->getType() : memType(d.type),
        isFiso(d.type) && !d.foreign, linkage, init, name);
    v->setAlignment(alignOf(d.type));
    return v;
  }

  void local(VarDecl &d) {
    At at(*this, d.loc);
    if (d.isStatic) {
      auto *v = variable(d, (fn->getName() + "." + d.name).str(),
                         llvm::GlobalValue::InternalLinkage);
      if (debug)
        debug->global(v, d, d.name);
      bind(d.loc, d.name, {v, d.type});
      return;
    }
    std::vector<Leaf> elements;
    if (d.init)
      elements = leaves(d.type, *d.init);
    auto *addr = slot(d.type, d.name);
    // Unlike C, variables always start from zero.
    if (!d.init || d.type->isAggregate())
      clear(addr, d.type);
    for (auto &l : elements)
      initialise(addr, l);
    bind(d.loc, d.name, {addr, d.type});
    if (debug)
      debug->local(addr, d.name, d.type, d.loc, 0, b.GetInsertBlock());
  }

  void initialise(llvm::Value *base, const Leaf &l) {
    auto *addr = l.offset ? b.CreateConstInBoundsGEP1_64(b.getInt8Ty(), base,
                                                         l.offset)
                          : base;
    if (isText(*l.e, l.t)) {
      auto *init = constantText(l.t, *l.e);
      auto *text = new llvm::GlobalVariable(mod, init->getType(), true,
                                            llvm::GlobalValue::PrivateLinkage,
                                            init, "testo");
      b.CreateMemCpy(addr, llvm::Align(1), text, llvm::Align(1), sizeOf(l.t));
    } else {
      store({addr, l.t, l.bit, l.width}, convert(value(*l.e), l.t, l.e->loc));
    }
  }

  // --- functions ------------------------------------------------------------
  llvm::Function *symbol(Loc loc, const std::string &name, const Type *type) {
    auto &abi = abiOf(type);
    if (auto *old = mod.getNamedValue(name)) {
      auto *f = llvm::dyn_cast<llvm::Function>(old);
      if (!f || f->getFunctionType() != abi.type)
        fail(loc, "'" + name + "' la ghe xè za, ma fata difarente");
      return f;
    }
    auto *f = llvm::Function::Create(abi.type, llvm::Function::ExternalLinkage, name,
                                     mod);
    f->setAttributes(abi.attributes);
    return f;
  }

  /// A declared function or a built-in one, or null.
  Function *function(const std::string &name) {
    auto it = funcs.find(name);
    return it != funcs.end() ? &it->second : builtin(name);
  }

  /// The C library under Venetian names, declared the first time it is used.
  Function *builtin(const std::string &name) {
    const Type *text = types.ptr(types.fiso(charT)), *any = types.ptr(voidT);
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
    Function f{nullptr,
               types.function(entry.ret, entry.params, entry.variadic)};
    f.fn = symbol({}, entry.symbol, f.type);
    return &funcs.emplace(name, f).first->second;
  }

  void declare(FuncDecl &d) {
    auto &params = d.type->params;
    bool main = d.name == "prinsipal";
    if (d.foreign && !sysV() && passesStructures(d.type))
      fail(d.loc, "su sto calcolador le struture a le funsion foreste le va "
                  "pasà co un pontador");
    if (main) {
      bool args = params.size() == 2 && params[0] == intT &&
                  params[1] == types.ptr(types.ptr(charT));
      if (d.type->elem != intT || (!params.empty() && !args))
        fail(d.loc, "la funsion prinsipal la ga da èser 'intiero prinsipal()' o "
                    "'intiero prinsipal(intiero n, caràtere **argomenti)'");
    }
    auto it = funcs.find(d.name);
    if (it != funcs.end()) {
      if (it->second.type != d.type)
        fail(d.loc, "'" + d.name + "' la ghe xè za, ma fata difarente");
      if (d.isStatic)
        it->second.fn->setLinkage(llvm::Function::InternalLinkage);
      return;
    }
    funcs[d.name] = {symbol(d.loc, main ? "main" : d.name, d.type), d.type};
    if (d.isStatic)
      funcs[d.name].fn->setLinkage(llvm::Function::InternalLinkage);
  }

  static bool passesStructures(const Type *f) {
    for (auto *p : f->params)
      if (p->kind == Type::Struct)
        return true;
    return f->elem->kind == Type::Struct;
  }

  void define(FuncDecl &d) {
    fn = funcs.at(d.name).fn;
    if (!fn->empty())
      fail(d.loc, "la funsion '" + d.name + "' la ga za un corpo");
    fnType = d.type;
    retType = fnType->elem;
    isMain = d.name == "prinsipal";
    labels.clear();
    b.SetInsertPoint(llvm::BasicBlock::Create(ctx, "scominsio", fn));
    if (debug)
      debug->beginFunction(fn, d);
    {
      At at(*this, d.loc);
      push();
      parameters(d);
      statement(*d.body);
      pop();
      for (auto &[name, label] : labels)
        if (!label.defined)
          fail(label.loc, "no trovo l'eticheta '" + name + "'");
      finish(d);
    }
    if (debug)
      debug->endFunction();
  }

  void parameters(FuncDecl &d) {
    auto &abi = abiOf(d.type);
    // Without a position, so that a breakpoint on the function stops after the
    // parameters have their values.
    llvm::IRBuilder<>::InsertPointGuard keepPosition(b);
    if (debug)
      b.SetCurrentDebugLocation(llvm::DebugLoc());
    auto arg = fn->arg_begin();
    retSlot = abi.ret.how == Abi::Pass::Memory ? &*arg++ : nullptr;
    for (size_t i = 0; i < d.params.size(); ++i) {
      auto &p = d.params[i];
      auto &pass = abi.params[i];
      llvm::Value *addr;
      if (pass.how == Abi::Pass::Direct) {
        addr = slot(p.type, p.name);
        store({addr, p.type}, {&*arg++, d.type->params[i]});
      } else if (pass.how == Abi::Pass::Memory) {
        addr = &*arg++; // already our own copy
      } else {
        std::vector<llvm::Value *> pieces;
        for (size_t k = 0; k < pass.pieces.size(); ++k)
          pieces.push_back(&*arg++);
        addr = fromPieces(pieces);
      }
      bind(p.loc, p.name, {addr, p.type});
      if (debug)
        debug->local(addr, p.name, p.type, p.loc, i + 1, b.GetInsertBlock());
    }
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

  Label &label(const Stmt &s) {
    auto [it, isNew] = labels.try_emplace(s.label);
    if (isNew)
      it->second = {block("eticheta"), s.loc, false};
    return it->second;
  }

  /// A statement that is somebody's body always has its own scope.
  void scoped(Stmt &s) {
    push();
    statement(s);
    pop();
  }

  void statement(Stmt &s) {
    At at(*this, s.loc);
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
      push();
      for (auto &k : s.body)
        statement(*k);
      pop();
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
      push();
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
      pop();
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
    case Stmt::Goto:
      b.CreateBr(label(s).block);
      afterJump();
      return;
    case Stmt::Label: {
      auto &l = label(s);
      if (l.defined)
        fail(s.loc, "l'eticheta '" + s.label + "' la ghe xè za");
      l.defined = true;
      b.CreateBr(l.block);
      b.SetInsertPoint(l.block);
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
      auto &pass = abiOf(fnType).ret;
      if (!s.expr) {
        if (retType != voidT)
          fail(s.loc, "qua ghe vol un '" + retType->str() + "' da tornar");
        b.CreateRetVoid();
      } else {
        if (retType == voidT)
          fail(s.loc, "na funsion 'vodo' no la torna gnente");
        Val v = convert(value(*s.expr), retType, s.expr->loc);
        if (retSlot) {
          store({retSlot, retType}, v);
          b.CreateRetVoid();
        } else if (pass.how == Abi::Pass::Pieces) {
          auto pieces = toPieces(v, pass);
          llvm::Value *r = pieces[0];
          if (pieces.size() > 1) {
            r = llvm::PoisonValue::get(fn->getReturnType());
            for (size_t i = 0; i < pieces.size(); ++i)
              r = b.CreateInsertValue(r, pieces[i], i);
          }
          b.CreateRet(r);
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

void generate(Program &program, llvm::Module &module,
              const std::vector<Source> &sources, bool debug) {
  std::optional<Debug> info;
  if (debug)
    info.emplace(module, sources, program.types);
  CodeGen(program, module, info ? &*info : nullptr).run();
}

} // namespace xe
