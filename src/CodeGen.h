#pragma once
#include "Ast.h"
#include "Preprocessor.h"
#include <llvm/IR/Module.h>

namespace xe {

/// Type-checks the program and lowers it to LLVM IR. The module must already
/// have its target and data layout set. With debug, describes the source for
/// debuggers. Throws CompileError at the first mistake.
void generate(Program &program, llvm::Module &module,
              const std::vector<Source> &sources, bool debug);

} // namespace xe
