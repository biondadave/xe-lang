#pragma once
#include "Ast.h"
#include "Preprocessor.h"
#include <llvm/IR/DIBuilder.h>
#include <llvm/IR/IRBuilder.h>
#include <llvm/IR/Module.h>

namespace xe {

/// Describes the program to debuggers, as DWARF via LLVM metadata.
class Debug {
public:
  Debug(llvm::Module &module, const std::vector<Source> &sources,
        TypeTable &table);
  void finish() { di.finalize(); }

  void beginFunction(llvm::Function *fn, const FuncDecl &d);
  void endFunction() { scopes.clear(); }
  /// Blocks of the source, so that shadowed variables are told apart.
  void push(llvm::IRBuilder<> &b);
  void pop();

  /// Empty outside functions.
  llvm::DebugLoc location(Loc loc) const;
  void global(llvm::GlobalVariable *v, const VarDecl &d,
              const std::string &name);
  /// param is the 1-based position of a parameter, or 0 for a variable.
  void local(llvm::Value *address, const std::string &name, const Type *t,
             Loc loc, unsigned param, llvm::BasicBlock *block);

private:
  llvm::DIType *type(const Type *t);
  llvm::DIType *makeType(const Type *t);
  llvm::DIType *structure(const Type *t);

  TypeTable &table;
  llvm::DIBuilder di;
  std::vector<llvm::DIFile *> files;
  llvm::DICompileUnit *unit;
  std::vector<llvm::DIScope *> scopes; ///< of the current function
  std::map<const Type *, llvm::DIType *> types;
};

} // namespace xe
