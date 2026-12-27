#pragma once
#include "Lexer.h"

namespace xe {

/// A file that was read; Loc::file is an index into a list of these.
struct Source {
  std::string path, text;
};

struct PreprocessorOptions {
  std::vector<std::string> includeDirs; ///< -I
  std::vector<std::string> defines;     ///< -D: "NAME" or "NAME=value"
};

/// Reads a file, follows its directives and expands macros. The sources are
/// filled in as they are read, so they can be used to report a CompileError.
std::vector<Token> preprocess(const std::string &path,
                              const PreprocessorOptions &options,
                              std::vector<Source> &sources);

} // namespace xe
