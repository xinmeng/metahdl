// Parses and elaborates generated golden files through slang. The runner
// invokes this executable as a separate process; the generated code itself is
// produced by the real `slang-mhdlc` binary, not by in-process APIs.
//
// Usage: golden_elaborate <file>...
//
// Every file is loaded as its own compilation unit (the .v/.sv suffix selects
// the language), all trees are added to one Compilation, and the combined
// parse + semantic diagnostics must contain no errors. Real fixture modules
// (for example moda.sv / modc.sv) are passed alongside the generated file so
// that instances elaborate instead of being ignored.
#include <cstdio>
#include <string>
#include <vector>

#include "mhdlc/frontend/frontend.hh"
#include "slang/ast/Compilation.h"
#include "slang/syntax/SyntaxTree.h"
#include "slang/text/SourceManager.h"

int main(int argc, char** argv) {
  if (argc < 2) {
    std::fprintf(stderr, "usage: golden_elaborate <file>...\n");
    return 2;
  }

  auto sourceManager = std::make_shared<slang::SourceManager>();
  slang::ast::CompilationOptions options;
  options.flags = slang::ast::CompilationFlags::AllowTopLevelIfacePorts;
  options.errorLimit = 100;
  slang::ast::Compilation compilation(options);

  for (int i = 1; i < argc; ++i) {
    const std::string path = argv[i];
    auto tree = slang::syntax::SyntaxTree::fromFile(path, *sourceManager);
    if (!tree) {
      const auto& error = tree.error();
      std::fprintf(stderr, "golden_elaborate: cannot load '%s': %.*s\n", path.c_str(),
                   static_cast<int>(error.second.size()), error.second.data());
      return 1;
    }
    compilation.addSyntaxTree(*tree);
  }

  const slang::Diagnostics& diagnostics = compilation.getAllDiagnostics();
  mhdlc::printSlangDiagnostics(*sourceManager, diagnostics);
  if (mhdlc::hasErrors(diagnostics)) {
    std::fprintf(stderr, "golden_elaborate: parse/elaboration errors in %d file(s)\n", argc - 1);
    return 1;
  }

  std::fprintf(stderr, "golden_elaborate: %d file(s) parsed and elaborated with 0 errors\n",
               argc - 1);
  return 0;
}
