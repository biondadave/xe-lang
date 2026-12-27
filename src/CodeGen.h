#pragma once
#include "Ast.h"
#include <llvm/IR/Module.h>

namespace xe {

/// Type-checks the program and lowers it to LLVM IR. The module must already
/// have its data layout set. Throws CompileError at the first mistake.
void generate(Program &program, llvm::Module &module);

} // namespace xe
