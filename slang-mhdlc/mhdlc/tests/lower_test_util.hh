#pragma once

#include <memory>
#include <string>
#include <string_view>

#include "slang/ast/Compilation.h"
#include "slang/diagnostics/Diagnostics.h"
#include "slang/syntax/SyntaxTree.h"
#include "slang/text/SourceManager.h"

namespace mhdlc::test {

/// Parses and elaborates generated module text, returning the first slang error
/// code as text (empty string when the module parses and elaborates cleanly).
///
/// The global constraint for M1 output is "slang parse + elaborate, 0 errors";
/// golden text comparisons alone cannot catch duplicate declarations or
/// illegal procedural drivers.
inline std::string elaborationError(std::string_view text,
                                    std::string_view name = "lowered.sv") {
  auto sourceManager = std::make_shared<slang::SourceManager>();
  auto tree = slang::syntax::SyntaxTree::fromFileInMemory(text, *sourceManager,
                                                          std::string(name));
  if (!tree)
    return "failed to create syntax tree";
  for (const auto& diagnostic : tree->diagnostics()) {
    if (diagnostic.isError())
      return std::string(slang::toString(diagnostic.code));
  }

  slang::ast::CompilationOptions options;
  options.flags = slang::ast::CompilationFlags::IgnoreUnknownModules |
                  slang::ast::CompilationFlags::AllowTopLevelIfacePorts |
                  slang::ast::CompilationFlags::AllowUseBeforeDeclare;
  options.errorLimit = 32;
  slang::ast::Compilation compilation(options);
  compilation.addSyntaxTree(tree);
  for (const auto& diagnostic : compilation.getAllDiagnostics()) {
    if (diagnostic.isError())
      return std::string(slang::toString(diagnostic.code));
  }
  return {};
}

} // namespace mhdlc::test
