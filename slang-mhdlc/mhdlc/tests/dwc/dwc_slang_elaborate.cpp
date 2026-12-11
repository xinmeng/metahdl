// Best-effort full-library elaboration for the DWC integration test.
//
// Usage: dwc_slang_elaborate <generated.sv> <filelist> <dwc-root> <top-module>
//                              <required-definition>
//
// The generated top is parsed as its own compilation unit. The DWC file list is
// parsed as a single compilation unit (the IP is delivered for a shared
// preprocessor / MFU flow: headers rely on macros defined by earlier files), so
// every file listed in DWC_pcie_ctl.lst is loaded into one syntax tree. The two
// trees are elaborated together with top-module selection, ignoring modules
// that the top does not instantiate.
//
// IgnoreUnknownModules makes an unresolved instance a silent drop, so counting
// errors alone would let a generated top that instantiates a nonexistent module
// pass. After elaboration the helper therefore also requires <required-definition>
// to exist in the compilation and the elaborated <top-module> body to contain an
// instance of it; either check failing exits nonzero.
//
// The DWC list stores build-machine absolute paths; everything after the final
// "src/" is re-rooted at <dwc-root> so the check is independent of where the IP
// tree is mounted. Only errors are printed: the library produces thousands of
// expected warnings and the test cares about elaboration success.
#include <cstdio>
#include <fstream>
#include <string>
#include <string_view>
#include <vector>

#include "slang/ast/Compilation.h"
#include "slang/ast/symbols/CompilationUnitSymbols.h"
#include "slang/ast/symbols/InstanceSymbols.h"
#include "slang/diagnostics/DiagnosticEngine.h"
#include "slang/numeric/Time.h"
#include "slang/parsing/Preprocessor.h"
#include "slang/syntax/SyntaxTree.h"
#include "slang/text/SourceManager.h"

namespace {

/// Resolves one non-comment file-list entry below @a root. Absolute entries
/// from the delivery machine are translated by dropping the prefix through
/// "/src/". Returns false when an absolute entry cannot be re-rooted.
bool resolveEntry(const std::string& root, std::string line, std::string& path) {
  if (line.empty())
    return true;
  // Tolerate CRLF file lists.
  if (line.back() == '\r')
    line.pop_back();
  if (line.empty())
    return true;

  if (line.front() != '/') {
    path = root + "/" + line;
    return true;
  }
  const size_t src = line.find("/src/");
  if (src == std::string::npos) {
    std::fprintf(stderr, "dwc_slang_elaborate: cannot re-root '%s'\n", line.c_str());
    return false;
  }
  path = root + "/" + line.substr(src + 5);
  return true;
}

} // namespace

int main(int argc, char** argv) {
  if (argc != 6) {
    std::fprintf(stderr, "usage: dwc_slang_elaborate <generated.sv> <filelist> <root> "
                         "<top> <required-definition>\n");
    return 2;
  }
  const std::string generated = argv[1];
  const std::string fileListPath = argv[2];
  const std::string root = argv[3];
  const std::string top = argv[4];
  const std::string required = argv[5];

  std::ifstream fileList(fileListPath);
  if (!fileList) {
    std::fprintf(stderr, "dwc_slang_elaborate: cannot read '%s'\n", fileListPath.c_str());
    return 2;
  }

  // Keep ownership of the path strings; fromFiles stores string_views.
  std::vector<std::string> ownedPaths;
  std::string line;
  while (std::getline(fileList, line)) {
    // File lists use "//" for comments; blank lines are ignored too.
    if (line.starts_with("//"))
      continue;
    std::string path;
    if (!resolveEntry(root, line, path))
      return 1;
    if (!path.empty())
      ownedPaths.push_back(std::move(path));
  }
  if (ownedPaths.empty()) {
    std::fprintf(stderr, "dwc_slang_elaborate: '%s' has no source entries\n",
                 fileListPath.c_str());
    return 2;
  }
  std::vector<std::string_view> paths;
  paths.reserve(ownedPaths.size());
  for (const auto& path : ownedPaths)
    paths.push_back(path);

  auto sourceManager = std::make_shared<slang::SourceManager>();
  slang::Bag preprocessorOptionsBag;
  slang::parsing::PreprocessorOptions preprocessorOptions;
  preprocessorOptions.additionalIncludePaths.emplace_back(root);
  preprocessorOptionsBag.set(preprocessorOptions);

  auto dwcTree =
      slang::syntax::SyntaxTree::fromFiles(paths, *sourceManager, preprocessorOptionsBag);
  if (!dwcTree) {
    std::fprintf(stderr, "dwc_slang_elaborate: cannot load the DWC file list\n");
    return 1;
  }
  auto topTree = slang::syntax::SyntaxTree::fromFile(generated, *sourceManager);
  if (!topTree) {
    std::fprintf(stderr, "dwc_slang_elaborate: cannot load '%s'\n", generated.c_str());
    return 1;
  }

  slang::ast::CompilationOptions options;
  options.flags = slang::ast::CompilationFlags::IgnoreUnknownModules |
                  slang::ast::CompilationFlags::AllowHierarchicalConst |
                  slang::ast::CompilationFlags::AllowUseBeforeDeclare |
                  slang::ast::CompilationFlags::AllowTopLevelIfacePorts |
                  slang::ast::CompilationFlags::IgnoreUninstantiatedModules;
  // The DWC library declares a timescale; the generated top does not. A default
  // keeps MissingTimeScale from failing an otherwise clean elaboration.
  options.defaultTimeScale = slang::TimeScale{};
  options.errorLimit = 30;
  options.topModules.insert(top);

  slang::ast::Compilation compilation(options);
  compilation.addSyntaxTree(*topTree);
  compilation.addSyntaxTree(*dwcTree);

  const slang::Diagnostics& diagnostics = compilation.getAllDiagnostics();
  slang::DiagnosticEngine engine(*sourceManager);
  int errors = 0;
  for (const auto& diagnostic : diagnostics) {
    if (!diagnostic.isError())
      continue;
    if (errors < 20) {
      const slang::SourceLocation location = diagnostic.location;
      const std::string file =
          location.valid() ? std::string(sourceManager->getFileName(location)) : "";
      std::fprintf(stderr, "%s:%u: error: %s [%s]\n",
                   file.empty() ? "<none>" : file.c_str(),
                   location.valid() ? static_cast<unsigned>(sourceManager->getLineNumber(location))
                                    : 0u,
                   engine.formatMessage(diagnostic).c_str(),
                   std::string(slang::toString(diagnostic.code)).c_str());
    }
    ++errors;
  }

  // Error count alone cannot prove the generated top used the real DWC module:
  // IgnoreUnknownModules drops unresolved instances silently. Require both the
  // definition and the instance edge in the elaborated hierarchy.
  bool definitionFound = false;
  for (const slang::ast::Symbol* symbol : compilation.getDefinitions()) {
    if (symbol->name == required) {
      definitionFound = true;
      break;
    }
  }

  const slang::ast::RootSymbol& rootSymbol = compilation.getRoot();
  const slang::ast::InstanceSymbol* topInstance = nullptr;
  for (const slang::ast::InstanceSymbol* instance : rootSymbol.topInstances) {
    if (instance->name == top) {
      topInstance = instance;
      break;
    }
  }

  bool instanceFound = false;
  if (topInstance) {
    for (const slang::ast::InstanceSymbol& child :
         topInstance->body.membersOfType<slang::ast::InstanceSymbol>()) {
      if (child.getDefinition().name == required) {
        instanceFound = true;
        break;
      }
    }
  }

  if (!definitionFound) {
    std::fprintf(stderr,
                 "dwc_slang_elaborate: required definition '%s' not found in the compilation\n",
                 required.c_str());
  }
  if (!topInstance) {
    std::fprintf(stderr,
                 "dwc_slang_elaborate: top module '%s' has no elaborated top instance\n",
                 top.c_str());
  }
  else if (!instanceFound) {
    std::fprintf(stderr,
                 "dwc_slang_elaborate: top '%s' does not contain an instance of '%s'; "
                 "IgnoreUnknownModules may have dropped an unresolved instance\n",
                 top.c_str(), required.c_str());
  }

  std::fprintf(stderr,
               "dwc_slang_elaborate: %zu DWC files, top '%s', %d error(s), "
               "%zu diagnostic(s), definition '%s' %s, instance %s\n",
               ownedPaths.size(), top.c_str(), errors, diagnostics.size(), required.c_str(),
               definitionFound ? "resolved" : "missing",
               instanceFound ? "found" : "missing");
  return errors == 0 && definitionFound && instanceFound ? 0 : 1;
}
