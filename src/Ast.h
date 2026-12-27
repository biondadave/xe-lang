#pragma once
#include "Lexer.h"
#include <map>
#include <memory>
#include <string>
#include <vector>

namespace xe {

struct Type;

struct Field {
  std::string name;
  const Type *type;
};

struct StructDef {
  std::string name;
  std::vector<Field> fields;
  bool complete = false;
};

/// Types are interned by TypeTable, so two equal types are the same pointer.
struct Type {
  enum Kind { Void, Bool, Char, Int, Long, Double, Ptr, Array, Struct };
  Kind kind;
  const Type *elem = nullptr; ///< Ptr, Array
  uint64_t count = 0;         ///< Array; 0 = length still to be deduced
  StructDef *def = nullptr;   ///< Struct

  bool isInteger() const { return kind >= Bool && kind <= Long; }
  bool isNumeric() const { return kind >= Bool && kind <= Double; }
  bool isPtr() const { return kind == Ptr; }
  bool isScalar() const { return isNumeric() || isPtr(); }
  std::string str() const;
};

class TypeTable {
public:
  const Type *basic(Type::Kind k) { return get(k, nullptr, 0, nullptr); }
  const Type *ptr(const Type *t) { return get(Type::Ptr, t, 0, nullptr); }
  const Type *array(const Type *t, uint64_t n) {
    return get(Type::Array, t, n, nullptr);
  }
  /// The struct with this name, created incomplete on first mention.
  const Type *structure(const std::string &name);

private:
  const Type *get(Type::Kind, const Type *, uint64_t, StructDef *);
  std::vector<std::unique_ptr<Type>> types;
  std::map<std::string, std::unique_ptr<StructDef>> structs;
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
    Cond,       ///< kids[0] ? kids[1] : kids[2]
    Call,       ///< text(kids...)
    Index,      ///< kids[0][kids[1]]
    Member,     ///< kids[0].text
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
  bool isLong = false;
  const Type *type = nullptr;
  std::vector<ExprPtr> kids;

  Expr(Kind k, Loc l) : kind(k), loc(l) {}
};

struct VarDecl {
  Loc loc;
  const Type *type;
  std::string name;
  ExprPtr init; ///< may be null
};

struct Stmt;
using StmtPtr = std::unique_ptr<Stmt>;

struct Stmt {
  enum Kind {
    Empty, Expression, Decl, Block, If, While, DoWhile, For,
    Switch, Case, Default, Break, Continue, Return,
  };
  Kind kind;
  Loc loc;
  ExprPtr expr;               ///< condition, value or expression; may be null
  ExprPtr step;               ///< For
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
  const Type *ret;
  std::string name;
  std::vector<Param> params;
  bool variadic = false;
  bool foreign = false; ///< declared "foresto": follows the C ABI
  StmtPtr body;         ///< null for a declaration
};

struct Program {
  TypeTable types;
  std::vector<VarDecl> globals;
  std::vector<FuncDecl> funcs;
};

std::unique_ptr<Program> parse(const std::vector<Token> &tokens);

} // namespace xe
