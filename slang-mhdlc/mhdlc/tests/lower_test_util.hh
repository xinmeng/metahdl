#pragma once

#include <algorithm>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "mhdlc/infer/infer.hh"
#include "slang/ast/Compilation.h"
#include "slang/diagnostics/Diagnostics.h"
#include "slang/syntax/SyntaxTree.h"
#include "slang/text/SourceManager.h"

namespace mhdlc::test {

/// Renders structured inference diagnostics as `severity:code` tokens for
/// assertion messages.
inline std::string diagnosticSummary(const std::vector<infer::Diagnostic>& diagnostics) {
  std::string result;
  for (const auto& diagnostic : diagnostics) {
    if (!result.empty())
      result += ' ';
    result += diagnostic.isError() ? "error:" : "warning:";
    result += diagnostic.code;
  }
  return result;
}

/// Returns the diagnostics a lowering fixture must reject.
///
/// Lowering has no diagnostic channel: it assumes the caller treats inference
/// errors as fatal, so a clean fixture must not carry any. The lower fixtures
/// are single modules and their top-level outputs are never read internally, so
/// W3 reports the deliberate non-fatal `mhdl::infer.unused-output` lint warning
/// for each of them; those warnings are filtered out here. Every error, and
/// every unexpected warning, is returned and must fail the test.
inline std::vector<infer::Diagnostic> unexpectedDiagnostics(
    std::vector<infer::Diagnostic> diagnostics) {
  std::erase_if(diagnostics, [](const infer::Diagnostic& diagnostic) {
    return !diagnostic.isError() && diagnostic.code == "mhdl::infer.unused-output";
  });
  return diagnostics;
}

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
  options.flags = slang::ast::CompilationFlags::AllowTopLevelIfacePorts;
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
