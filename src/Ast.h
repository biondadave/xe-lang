#pragma once
#include "Lexer.h"
#include <map>
#include <memory>
#include <string>
#include <vector>

namespace xe {

struct Type;

struct Field {
  std::string name; ///< empty for an anonymous strutura or union
  const Type *type;
  int width = -1;      ///< bits, or -1 if this is not a bit field
  uint64_t offset = 0; ///< bytes; for a bit field, of the unit that holds it
  int bit = 0;         ///< position of a bit field in its unit

  /// An unnamed bit field only takes up room.
  bool isPadding() const { return width >= 0 && name.empty(); }
};

/// A strutura, or a union when isUnion is set.
struct StructDef {
  std::string name; ///< may be empty
  bool isUnion = false;
  std::vector<Field> fields;
  bool complete = false;
  bool hasBits = false; ///< has bit fields
  uint64_t size = 0, align = 1;

  /// Places the fields as the C ABI does and marks the type complete.
  void finish(std::vector<Field> members);
};

/// Types are interned by TypeTable, so two equal types are the same pointer.
struct Type {
  enum Kind {
    Void, Bool, Char, UChar, Short, UShort, Int, UInt, Long, ULong, Float, Double,
    Ptr, Array, Struct, Func,
  };
  Kind kind;
  const Type *elem = nullptr; ///< Ptr, Array; for Func, what it returns
  uint64_t count = 0;         ///< Array; 0 = length still to be deduced
  StructDef *def = nullptr;   ///< Struct, including unions
  std::vector<const Type *> params = {}; ///< Func
  bool variadic = false;                 ///< Func
  bool fiso = false;                     ///< const

  bool isInteger() const { return kind >= Bool && kind <= ULong; }
  bool isFloating() const { return kind == Float || kind == Double; }
  bool isUnsigned() const {
    return kind == Bool || kind == UChar || kind == UShort || kind == UInt ||
           kind == ULong;
  }
  bool isNumeric() const { return kind >= Bool && kind <= Double; }
  bool isPtr() const { return kind == Ptr; }
  bool isScalar() const { return isNumeric() || isPtr(); }
  bool isAggregate() const { return kind == Array || kind == Struct; }
  /// For a complete type. Targets are 64-bit, with natural alignment.
  uint64_t size() const;
  uint64_t align() const;
  /// The type as xè source; "inner" is the declarator built up so far.
  std::string str(const std::string &inner = "") const;
};

class TypeTable {
public:
  const Type *basic(Type::Kind k) { return get({k}); }
  const Type *ptr(const Type *t) { return get({Type::Ptr, t}); }
  const Type *array(const Type *t, uint64_t n) {
    return get({Type::Array, t, n});
  }
  const Type *function(const Type *ret, std::vector<const Type *> params,
                       bool variadic) {
    return get({Type::Func, ret, 0, nullptr, std::move(params), variadic});
  }
  /// A new, incomplete strutura or union.
  const Type *structure(const std::string &name, bool isUnion);
  /// The same type with "fiso" added; an array passes it on to its elements.
  const Type *fiso(const Type *t);
  /// The same type without its outermost "fiso".
  const Type *plain(const Type *t);

private:
  const Type *get(Type wanted);
  std::vector<std::unique_ptr<Type>> types;
  std::vector<std::unique_ptr<StructDef>> structs;
};

/// One step of ".x[3].y" in an initialiser.
struct Designator {
  Loc loc;
  std::string field; ///< empty for an index
  uint64_t index = 0;
};

struct Expr;
using ExprPtr = std::unique_ptr<Expr>;

struct Expr {
  enum Kind {
    IntLit, FloatLit, CharLit, BoolLit, StrLit, Null,
    Name,       ///< text
    Unary,      ///< op kids[0]
    PreInc,     ///< op (++ or --) kids[0]
    PostInc,    ///< kids[0] op
    Binary,     ///< kids[0] op kids[1], including && and ||
    Assign,     ///< kids[0] = kids[1]; op is Assign or the plain operator
    Comma,      ///< kids[0], kids[1]
    Cond,       ///< kids[0] ? kids[1] : kids[2]
    Call,       ///< kids[0](kids[1], ...)
    Index,      ///< kids[0][kids[1]]
    Member,     ///< kids[0].text
    Compound,   ///< (type){...}, with the list in kids[0]
    Cast,       ///< (type)kids[0]
    SizeofType, ///< grandesa(type)
    SizeofExpr, ///< grandesa kids[0]
    InitList,   ///< { kids... }, only as an initialiser
  };
  Kind kind;
  Loc loc;
  Tok op = Tok::End;
  std::string text;
  int64_t intVal = 0;
  double floatVal = 0;
  bool isLong = false, isUnsigned = false; ///< IntLit
  bool isSingle = false;                   ///< FloatLit
  const Type *type = nullptr;
  std::vector<ExprPtr> kids;
  std::vector<Designator> path; ///< which member this initialiser is for

  Expr(Kind k, Loc l) : kind(k), loc(l) {}
};

struct VarDecl {
  Loc loc;
  const Type *type;
  std::string name;
  ExprPtr init; ///< may be null
  bool isStatic = false;
  bool foreign = false; ///< "foresto": defined in another file
};

struct Stmt;
using StmtPtr = std::unique_ptr<Stmt>;

struct Stmt {
  enum Kind {
    Empty, Expression, Decl, Block, If, While, DoWhile, For,
    Switch, Case, Default, Break, Continue, Return,
    Goto, Label,
  };
  Kind kind;
  Loc loc;
  ExprPtr expr;               ///< condition, value or expression; may be null
  ExprPtr step;               ///< For
  std::string label;          ///< Goto, Label
  std::vector<VarDecl> decls; ///< Decl
  /// Block: contents. If: then, [else]. Loops and Switch: body. For: init, body.
  std::vector<StmtPtr> body;

  Stmt(Kind k, Loc l) : kind(k), loc(l) {}
};

struct Param {
  Loc loc;
  const Type *type;
  std::string name; ///< may be empty in a declaration
};

struct FuncDecl {
  Loc loc;
  const Type *type; ///< Func
  std::string name;
  std::vector<Param> params;
  bool variadic = false;
  bool foreign = false; ///< declared "foresto"
  bool isStatic = false;
  StmtPtr body;         ///< null for a declaration
};

struct Program {
  TypeTable types;
  std::vector<VarDecl> globals;
  std::vector<FuncDecl> funcs;
};

std::unique_ptr<Program> parse(const std::vector<Token> &tokens);

/// The value of an expression made of numbers only, for "#se".
int64_t constantValue(const std::vector<Token> &tokens);

} // namespace xe
