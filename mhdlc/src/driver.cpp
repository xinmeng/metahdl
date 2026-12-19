#include "mhdlc/driver.hh"

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <exception>
#include <filesystem>
#include <fstream>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <system_error>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "mhdlc/driver/metahdl_vars.hh"
#include "mhdlc/frontend/frontend.hh"
#include "mhdlc/ib_parser.hh"
#include "mhdlc/infer/infer.hh"
#include "mhdlc/input_resolver.hh"
#include "mhdlc/lower/lower.hh"
#include "mhdlc/module_db.hh"
#include "mhdlc/output.hh"
#include "slang/diagnostics/Diagnostics.h"

namespace mhdlc {
namespace {

namespace fs = std::filesystem;

/// Appends @a lines to the -l log file and, with --verbose, prints the same
/// lines to stdout.
void appendLog(const Options& opt, const std::vector<std::string>& lines) {
  if (lines.empty() || (opt.logFile.empty() && !opt.verbose))
    return;

  if (!opt.logFile.empty()) {
    std::ofstream log(opt.logFile, std::ios_base::app);
    if (!log) {
      screenPrintf("mhdlc: cannot open log file '%s'\n", opt.logFile.c_str());
    } else {
      for (const auto& line : lines)
        log << line << '\n';
    }
  }
  if (opt.verbose) {
    for (const auto& line : lines)
      screenPrintf("%s\n", line.c_str());
  }
}

void logInterfaces(const Options& opt, const std::vector<ModuleInterface>& interfaces) {
  std::vector<std::string> lines;
  for (const auto& interface : interfaces) {
    lines.push_back('\'' + interface.name + "' found " + interface.sourcePath + " ports=" +
                   std::to_string(interface.ports.size()) + " params=" +
                   std::to_string(interface.params.size()));
  }
  appendLog(opt, lines);
}

/// True for characters that would merge adjacent tokens if printed without
/// whitespace between them (identifiers, keywords, literals, system names).
bool isCompactWordChar(char c) {
  const unsigned char uc = static_cast<unsigned char>(c);
  return std::isalnum(uc) != 0 || c == '_' || c == '$';
}

/// Prints @a node's tokens compactly on one line: trivia is dropped and a
/// single space is inserted only where two adjacent tokens would otherwise
/// merge. Token spelling, including based-literal and escaped-identifier text,
/// is preserved; newlines/tabs inside a token are flattened to spaces so the
/// result is always safe for a single log line.
std::string compactSyntaxText(const slang::syntax::SyntaxNode& node) {
  std::string result;
  bool hasPrev = false;
  bool prevWasIntegerBase = false;
  char prevLast = '\0';
  for (auto it = node.tokens_begin(); it != node.tokens_end(); ++it) {
    const slang::parsing::Token token = *it;
    if (token.isMissing())
      continue;
    const std::string_view raw = token.rawText();
    if (raw.empty())
      continue;
    // `8'hff` is stored as `8` / `'h` / `ff` tokens; the IntegerBase token
    // must stay glued to its digits, so it never triggers a separator.
    if (hasPrev && !prevWasIntegerBase && isCompactWordChar(prevLast) &&
        isCompactWordChar(raw.front()))
      result += ' ';
    for (char c : raw) {
      if (c == '\r' || c == '\n' || c == '\t')
        result += ' ';
      else
        result += c;
    }
    prevLast = result.back();
    prevWasIntegerBase = token.kind == slang::parsing::TokenKind::IntegerBase;
    hasPrev = true;
  }
  return result;
}

/// Formats parameter overrides in source order: named overrides and MetaHDL
/// `A = expr` spellings as `.A(expr)`, ordered overrides as their expression
/// text, comma+space separated without extra whitespace.
std::string formatParameterOverrides(
    const slang::syntax::ParameterValueAssignmentSyntax* parameters) {
  using namespace slang::syntax;
  if (!parameters)
    return {};

  std::vector<std::string> parts;
  for (const auto* assignment : parameters->parameters) {
    if (!assignment)
      continue;
    if (assignment->kind == SyntaxKind::NamedParamAssignment) {
      const auto& named = assignment->as<NamedParamAssignmentSyntax>();
      std::string part = ".";
      part += named.name.valueText();
      part += '(';
      if (named.expr)
        part += compactSyntaxText(*named.expr);
      part += ')';
      parts.push_back(std::move(part));
      continue;
    }

    const auto& ordered = assignment->as<OrderedParamAssignmentSyntax>();
    const ExpressionSyntax* expr = ordered.expr;
    // MetaHDL spells named parameter overrides as `A = 2`; the parser stores
    // them as an assignment expression in an ordered slot.
    if (expr && expr->kind == SyntaxKind::AssignmentExpression) {
      const auto& binary = expr->as<BinaryExpressionSyntax>();
      if (binary.left && binary.left->kind == SyntaxKind::IdentifierName &&
          binary.right) {
        std::string part = ".";
        part += binary.left->as<IdentifierNameSyntax>().identifier.valueText();
        part += '(';
        part += compactSyntaxText(*binary.right);
        part += ')';
        parts.push_back(std::move(part));
        continue;
      }
    }
    parts.push_back(expr ? compactSyntaxText(*expr) : std::string());
  }

  std::string result;
  for (size_t i = 0; i < parts.size(); ++i) {
    if (i != 0)
      result += ", ";
    result += parts[i];
  }
  return result;
}

std::string canonicalPath(const std::string& path) {
  std::error_code ec;
  fs::path canonical = fs::weakly_canonical(path, ec);
  if (!ec)
    return canonical.string();
  ec.clear();
  fs::path absolute = fs::absolute(path, ec);
  if (!ec)
    return absolute.lexically_normal().string();
  return path;
}

std::string extensionOf(const std::string& path) {
  return fs::path(path).extension().string();
}

bool isMetaHDLPath(const std::string& path) { return extensionOf(path) == ".mhdl"; }

bool isSystemVerilogPath(const std::string& path) {
  const std::string extension = extensionOf(path);
  return extension == ".v" || extension == ".sv";
}

std::string fileNameOf(const std::string& path) {
  return fs::path(path).filename().string();
}

std::string stemOf(const std::string& path) { return fs::path(path).stem().string(); }

/// True when @a path is inside @a base (both are absolute or both relative).
bool isUnder(const fs::path& path, const fs::path& base) {
  std::error_code ec;
  const fs::path relative = fs::relative(path, base, ec);
  if (ec || relative.empty())
    return false;
  const auto first = relative.begin();
  return first != relative.end() && *first != "..";
}

void printLocationPrefix(const slang::SourceManager& sourceManager,
                         slang::SourceLocation location) {
  const std::string text = formatSourceLocation(sourceManager, location);
  if (!text.empty())
    screenPrintf("%s: ", text.c_str());
  else
    screenWrite("mhdlc: ");
}

void printDiagnostic(const slang::SourceManager& sourceManager, ControlSeverity severity,
                     const std::string& code, const std::string& message,
                     slang::SourceLocation location) {
  printLocationPrefix(sourceManager, location);
  const std::string_view label =
      severity == ControlSeverity::Error ? "error" : "warning";
  printSeverityLabel(label);
  screenPrintf(": %s [%s]\n", message.c_str(), code.c_str());
}

struct DependencyRef {
  std::string moduleName;
  slang::SourceLocation location;
  /// Parameter override clause of a MetaHDL instance; null for instances
  /// without overrides and for W3 data-declaration instances.
  const slang::syntax::ParameterValueAssignmentSyntax* parameters = nullptr;
};

struct StackEntry {
  std::string canonicalPath;
  std::string displayName;
};

struct ModuleCacheEntry {
  bool success = false;
  ModuleInterface iface;
};

class Compiler {
public:
  Compiler(const Options& opt, InputResolver& resolver, ModuleDB& moduleDb,
           std::vector<std::string> preprocessorPaths) :
      opt_(opt), resolver_(resolver), moduleDb_(moduleDb),
      preprocessorPaths_(std::move(preprocessorPaths)) {}

  int run();

private:
  void indexSources();
  std::vector<std::string> expandFileLists() const;
  std::vector<std::string> resolveInputs(const std::vector<std::string>& rawInputs);
  void indexExplicitSources(const std::vector<std::string>& inputs);

  std::vector<std::string> moduleSourceCandidates(std::string_view name) const;
  bool hasModuleSource(std::string_view name) const;
  std::vector<std::string> preferredModuleSources(std::string_view name) const;
  std::string instanceLogLine(const DependencyRef& dependency,
                              const slang::SourceManager& sourceManager) const;
  std::optional<std::string> findModuleSource(std::string_view name,
                                              slang::SourceLocation location,
                                              const slang::SourceManager* sourceManager);
  bool compileMetaHDL(const std::string& path, size_t depth, std::vector<StackEntry>& stack);
  bool ensureDependency(const DependencyRef& dependency, size_t childDepth,
                        std::vector<StackEntry>& stack,
                        const slang::SourceManager& sourceManager);
  bool loadSystemVerilogFile(const std::string& path, std::string_view expectedName,
                             slang::SourceLocation location,
                             const slang::SourceManager* sourceManager);
  void collectDependencies(const slang::syntax::MetaHDLModuleSyntax& unit,
                           std::vector<DependencyRef>& dependencies) const;
  void collectDependencies(const slang::syntax::SyntaxList<slang::syntax::MemberSyntax>& members,
                           std::vector<DependencyRef>& dependencies) const;
  void collectMemberDependencies(const slang::syntax::MemberSyntax& member,
                                 std::vector<DependencyRef>& dependencies) const;

  void registerInterface(const ModuleInterface& iface, std::string_view lookupName);
  bool writeOutput(const std::string& sourcePath, const MetaHDLVariables& variables,
                   std::string_view text);
  /// Writes `<output dir>/<source file name>.postpp` when
  /// --preserve-postpp-file is set (legacy name: foo.mhdl -> foo.mhdl.postpp).
  bool writePostProcessedFile(const std::string& sourcePath,
                              const ParsedMetaHDLFile& parsed);
  fs::path outputDirectoryFor(const std::string& sourcePath) const;
  void copySource(const std::string& sourcePath);

  void reportControlDiagnostics(const MetaHDLVariables& variables,
                                const slang::SourceManager& sourceManager);
  /// Prints every parser/preprocessor diagnostic, including warnings, and
  /// marks a warning fatal when `exitonwarning` is active at its location.
  /// Warnings are printed before the driver returns exit code 1, so an
  /// escalation is never silent.
  void reportParserDiagnostics(const slang::SourceManager& sourceManager,
                               const slang::Diagnostics& diagnostics,
                               const MetaHDLVariables& variables);
  void reportInferDiagnostics(const infer::InferredModule& inferred,
                              const MetaHDLVariables& variables,
                              const slang::SourceManager& sourceManager);
  void reportLowerError(const lower::LowerError& error,
                        const slang::SourceManager& sourceManager);
  void checkErrorLimit() {
    if (errorLimitExceeded_ || opt_.maxAllowedErrors < 0)
      return;
    if (reportedErrors_ <= static_cast<size_t>(opt_.maxAllowedErrors))
      return;
    errorLimitExceeded_ = true;
    hadError_ = true;
  }
  void reportError(std::string code, std::string message, slang::SourceLocation location = {},
                   const slang::SourceManager* sourceManager = nullptr);
  /// Records one printed error/warning for the end-of-compile summary table.
  void recordDiagnosticSummary(bool error, std::string_view code) {
    ++diagnosticCounts_[{error, std::string(code)}];
  }
  /// Prints the summary table when this invocation emitted any error/warning.
  /// Returns whether a table was printed.
  bool printDiagnosticSummary() const;

  const Options& opt_;
  InputResolver& resolver_;
  ModuleDB& moduleDb_;
  /// Shared by all MetaHDL inputs of this invocation: `define / `undef and
  /// MetaHDL directive state carry from one file to the next, matching the
  /// legacy process-wide preprocessor tables.
  std::unique_ptr<MetaHDLCompileSession> parseSession_;
  /// Legacy-compatible include search path (`-I` + mb/ib trees +
  /// METAHDL_SEARCH_PATH); shared by the .mhdl frontend and IB parsing.
  std::vector<std::string> preprocessorPaths_;
  std::unordered_map<std::string, std::vector<std::string>> moduleSources_;
  std::unordered_map<std::string, std::vector<std::string>> explicitSources_;
  std::unordered_map<std::string, ModuleCacheEntry> cache_;
  std::unordered_set<std::string> knownModules_;
  /// Interface names declared by loaded SystemVerilog sources. Kept apart from
  /// knownModules_ so an interface definition never satisfies a module lookup.
  std::unordered_set<std::string> knownInterfaces_;
  std::unordered_set<std::string> loadedSystemVerilog_;
  std::unordered_set<std::string> copiedSources_;
  /// Package constants of parsed files, in compilation order. A package is
  /// registered as soon as its file has been parsed, even if that file does
  /// not compile successfully. A later package definition shadows an earlier
  /// one; importing a package whose file has not been parsed yet is reported
  /// by inference as `mhdl::infer.unknown-package` (matching IEEE 1800
  /// compilation-order rules), while widths may still stay unresolved.
  infer::PackageConstants packageConstants_;
  infer::PackageDeclarations packageDeclarations_;
  PackageTypes packageTypes_;
  /// Compact declarations of globally visible functions/tasks and typedefs
  /// defined in included buffers, in parse order. Later units' oracles prepend
  /// them so calls and declarations resolve like module-level ones.
  std::vector<std::string> globalDeclarations_;
  bool hadError_ = false;
  bool fatalWarning_ = false;
  bool exitRequested_ = false;
  /// Number of error diagnostics printed so far in this invocation.
  size_t reportedErrors_ = 0;
  /// Printed error/warning counts keyed by (isError, code) for the summary.
  std::map<std::pair<bool, std::string>, size_t> diagnosticCounts_;
  /// Set when the error count passed --max-allowed-errors; no further file is
  /// parsed.
  bool errorLimitExceeded_ = false;
};

void Compiler::indexSources() {
  moduleSources_.clear();
  for (const auto& file : resolver_.allFiles()) {
    if (!isMetaHDLPath(file) && !isSystemVerilogPath(file))
      continue;
    moduleSources_[stemOf(file)].push_back(file);
  }
}

std::vector<std::string> Compiler::expandFileLists() const {
  std::vector<std::string> files = opt_.files;
  for (const auto& listPath : opt_.fileLists) {
    std::ifstream list(listPath);
    if (!list)
      throw UsageError("cannot open file list '" + listPath + "'");
    std::string line;
    while (std::getline(list, line)) {
      if (!line.empty() && line.back() == '\r')
        line.pop_back();
      // Legacy semantics: blank lines and lines whose first character is '#'
      // are skipped; no whitespace trimming is performed.
      if (line.empty() || line.front() == '#')
        continue;
      files.push_back(line);
    }
  }
  return files;
}

std::vector<std::string> Compiler::resolveInputs(const std::vector<std::string>& rawInputs) {
  std::vector<std::string> result;
  std::unordered_set<std::string> seen;
  for (const auto& input : rawInputs) {
    auto resolved = resolver_.findFile(input);
    if (!resolved) {
      screenPrintf("mhdlc: cannot find file '%s'\n", input.c_str());
      hadError_ = true;
      ++reportedErrors_;
      recordDiagnosticSummary(true, "uncoded");
      checkErrorLimit();
      continue;
    }
    const std::string canonical = canonicalPath(*resolved);
    if (!seen.insert(canonical).second)
      continue;
    result.push_back(*resolved);
  }
  return result;
}

void Compiler::indexExplicitSources(const std::vector<std::string>& inputs) {
  explicitSources_.clear();
  for (const auto& path : inputs) {
    if (!isMetaHDLPath(path) && !isSystemVerilogPath(path))
      continue;
    explicitSources_[stemOf(path)].push_back(path);
  }
}

std::vector<std::string> Compiler::moduleSourceCandidates(std::string_view name) const {
  const std::string key(name);
  auto it = explicitSources_.find(key);
  if (it != explicitSources_.end() && !it->second.empty())
    return it->second;
  auto indexed = moduleSources_.find(key);
  if (indexed != moduleSources_.end())
    return indexed->second;
  return {};
}

bool Compiler::hasModuleSource(std::string_view name) const {
  return !moduleSourceCandidates(name).empty();
}

/// Module sources for @a name in legacy resolution order: the candidates with
/// the best available extension, ~.mhdl~ first, then ~.sv~, then ~.v~. Empty
/// when no source exists.
std::vector<std::string> Compiler::preferredModuleSources(std::string_view name) const {
  const std::vector<std::string> candidates = moduleSourceCandidates(name);
  for (const char* extension : {".mhdl", ".sv", ".v"}) {
    std::vector<std::string> preferred;
    for (const auto& candidate : candidates) {
      if (extensionOf(candidate) == extension)
        preferred.push_back(candidate);
    }
    if (!preferred.empty())
      return preferred;
  }
  return {};
}

/// The instance log line for the -l log: `<file>:<line>:<col> instantiate
/// '<module>' [with parameters <list>].` The module definition source is
/// reported by the separate found line.
std::string Compiler::instanceLogLine(const DependencyRef& dependency,
                                       const slang::SourceManager& sourceManager) const {
  std::string line = formatSourceLocation(sourceManager, dependency.location) +
                     " instantiate '" + dependency.moduleName + "'";
  const std::string overrides = formatParameterOverrides(dependency.parameters);
  if (!overrides.empty())
    line += " [with parameters " + overrides + "]";
  line += '.';
  return line;
}

std::optional<std::string> Compiler::findModuleSource(std::string_view name,
                                                      slang::SourceLocation location,
                                                      const slang::SourceManager* sourceManager) {
  const std::vector<std::string> preferred = preferredModuleSources(name);
  if (preferred.empty())
    return std::nullopt;

  if (preferred.size() > 1 && !opt_.fastDepend) {
    std::string list;
    for (const auto& candidate : preferred) {
      if (!list.empty())
        list += ", ";
      list += candidate;
    }
    reportError("mhdl::driver.ambiguous-module",
                "module '" + std::string(name) + "' is defined by multiple files: " + list +
                    " (use -F to pick the first one)",
                location, sourceManager);
    return std::nullopt;
  }
  return preferred.front();
}

void Compiler::collectDependencies(
    const slang::syntax::SyntaxList<slang::syntax::MemberSyntax>& members,
    std::vector<DependencyRef>& dependencies) const {
  using namespace slang::syntax;
  for (const auto* member : members) {
    if (member)
      collectMemberDependencies(*member, dependencies);
  }
}

void Compiler::collectMemberDependencies(
    const slang::syntax::MemberSyntax& member,
    std::vector<DependencyRef>& dependencies) const {
  using namespace slang::syntax;
  switch (member.kind) {
    case SyntaxKind::MetaHDLInstance: {
      auto& instance = member.as<MetaHDLInstanceSyntax>();
      if (!instance.moduleName.isMissing())
        dependencies.push_back(
            DependencyRef{std::string(instance.moduleName.valueText()),
                          instance.moduleName.location(), instance.parameters});
      return;
    }
    case SyntaxKind::GenerateRegion:
      collectDependencies(member.as<GenerateRegionSyntax>().members, dependencies);
      return;
    case SyntaxKind::GenerateBlock:
      collectDependencies(member.as<GenerateBlockSyntax>().members, dependencies);
      return;
    case SyntaxKind::LoopGenerate:
      collectMemberDependencies(*member.as<LoopGenerateSyntax>().block, dependencies);
      return;
    case SyntaxKind::IfGenerate: {
      auto& generate = member.as<IfGenerateSyntax>();
      collectMemberDependencies(*generate.block, dependencies);
      if (generate.elseClause) {
        if (const auto* elseMember = generate.elseClause->clause->as_if<MemberSyntax>())
          collectMemberDependencies(*elseMember, dependencies);
      }
      return;
    }
    case SyntaxKind::CaseGenerate: {
      auto& generate = member.as<CaseGenerateSyntax>();
      for (const auto* item : generate.items) {
        if (!item)
          continue;
        const SyntaxNode* clause = nullptr;
        switch (item->kind) {
          case SyntaxKind::StandardCaseItem:
            clause = item->as<StandardCaseItemSyntax>().clause;
            break;
          case SyntaxKind::DefaultCaseItem:
            clause = item->as<DefaultCaseItemSyntax>().clause;
            break;
          default:
            break;
        }
        if (const auto* clauseMember = clause ? clause->as_if<MemberSyntax>() : nullptr)
          collectMemberDependencies(*clauseMember, dependencies);
      }
      return;
    }
    default:
      break;
  }

  if (member.kind != SyntaxKind::DataDeclaration)
    return;

  // W3 resolves a single-declarator data declaration whose named type is a
  // known module as an instance. It only becomes an instance when a module
  // source exists, so that is the dependency test here too.
  auto& declaration = member.as<DataDeclarationSyntax>();
  if (!declaration.modifiers.empty() || declaration.declarators.size() != 1)
    return;
  if (declaration.type->kind != SyntaxKind::NamedType)
    return;
  auto& named = declaration.type->as<NamedTypeSyntax>();
  if (named.name->kind != SyntaxKind::IdentifierName)
    return;
  if (declaration.declarators[0]->initializer)
    return;
  const std::string name(
      named.name->as<IdentifierNameSyntax>().identifier.valueText());
  if (hasModuleSource(name))
    dependencies.push_back(
        DependencyRef{name, declaration.declarators[0]->name.location()});
}

void Compiler::collectDependencies(const slang::syntax::MetaHDLModuleSyntax& unit,
                                   std::vector<DependencyRef>& dependencies) const {
  collectDependencies(unit.members, dependencies);
}

void Compiler::reportError(std::string code, std::string message,
                           slang::SourceLocation location,
                           const slang::SourceManager* sourceManager) {
  hadError_ = true;
  ++reportedErrors_;
  recordDiagnosticSummary(true, code);
  if (sourceManager)
    printLocationPrefix(*sourceManager, location);
  else
    screenWrite("mhdlc: ");
  printSeverityLabel("error");
  screenPrintf(": %s [%s]\n", message.c_str(), code.c_str());
  checkErrorLimit();
}

void Compiler::reportControlDiagnostics(const MetaHDLVariables& variables,
                                        const slang::SourceManager& sourceManager) {
  for (const auto& diagnostic : variables.diagnostics) {
    printDiagnostic(sourceManager, diagnostic.severity, diagnostic.code, diagnostic.message,
                    diagnostic.location);
    if (diagnostic.severity == ControlSeverity::Error) {
      hadError_ = true;
      ++reportedErrors_;
      recordDiagnosticSummary(true, diagnostic.code);
    }
    else if (diagnostic.severity == ControlSeverity::Warning) {
      recordDiagnosticSummary(false, diagnostic.code);
      if (variables.warningIsFatal(diagnostic.location))
        fatalWarning_ = true;
    }
  }
  checkErrorLimit();
}

void Compiler::reportParserDiagnostics(const slang::SourceManager& sourceManager,
                                       const slang::Diagnostics& diagnostics,
                                       const MetaHDLVariables& variables) {
  // Successful parses can still carry warnings (e.g. a redefined macro); they
  // must be visible even when the driver exits 0.
  printSlangDiagnostics(sourceManager, diagnostics,
                        [this](bool isError, std::string_view code) {
                          recordDiagnosticSummary(isError, code);
                        });
  for (const auto& diagnostic : diagnostics) {
    if (diagnostic.isError()) {
      ++reportedErrors_;
      continue;
    }
    if (slang::getDefaultSeverity(diagnostic.code) != slang::DiagnosticSeverity::Warning)
      continue;
    // The warning has already been printed above; escalation only changes the
    // final exit code, matching the structured inference-warning policy.
    if (variables.warningIsFatal(diagnostic.location))
      fatalWarning_ = true;
  }
  checkErrorLimit();
}

void Compiler::reportInferDiagnostics(const infer::InferredModule& inferred,
                                      const MetaHDLVariables& variables,
                                      const slang::SourceManager& sourceManager) {
  for (const auto& diagnostic : inferred.diagnostics) {
    std::string_view severity;
    switch (diagnostic.severity) {
      case infer::Severity::Error:
        severity = "error";
        hadError_ = true;
        ++reportedErrors_;
        recordDiagnosticSummary(true, diagnostic.code);
        break;
      case infer::Severity::Warning:
        severity = "warning";
        recordDiagnosticSummary(false, diagnostic.code);
        break;
      case infer::Severity::Note:
        severity = "note";
        break;
    }

    printLocationPrefix(sourceManager, diagnostic.location);
    printSeverityLabel(severity);
    screenPrintf(": %s [%s]\n", diagnostic.message.c_str(),
                 diagnostic.code.c_str());

    if (diagnostic.severity != infer::Severity::Warning)
      continue;
    // EVAR controls apply at the construct that triggered the diagnostic (the
    // assignment for a width conflict), which may differ from where it is
    // reported (the declaration).
    const slang::SourceLocation controlLocation =
        diagnostic.controlLocation.valid() ? diagnostic.controlLocation
                                           : diagnostic.location;
    const bool lint = MetaHDLVariables::isLintDiagnostic(diagnostic.code);
    if (variables.warningIsFatal(controlLocation) ||
        (lint && variables.lintWarningIsFatal(controlLocation)))
      fatalWarning_ = true;
  }
  checkErrorLimit();
}

void Compiler::reportLowerError(const lower::LowerError& error,
                                const slang::SourceManager& sourceManager) {
  hadError_ = true;
  ++reportedErrors_;
  const lower::Diagnostic& diagnostic = error.diagnostic();
  recordDiagnosticSummary(true, diagnostic.code);
  printLocationPrefix(sourceManager, diagnostic.location);
  printSeverityLabel("error");
  screenPrintf(": %s [%s]\n", diagnostic.message.c_str(),
               diagnostic.code.c_str());
  checkErrorLimit();
}

bool Compiler::printDiagnosticSummary() const {
  if (diagnosticCounts_.empty())
    return false;

  struct Row {
    bool error;
    std::string code;
    size_t count;
  };
  std::vector<Row> rows;
  rows.reserve(diagnosticCounts_.size());
  for (const auto& [key, count] : diagnosticCounts_)
    rows.push_back(Row{key.first, key.second, count});
  std::sort(rows.begin(), rows.end(), [](const Row& a, const Row& b) {
    if (a.error != b.error)
      return a.error;
    if (a.count != b.count)
      return a.count > b.count;
    return a.code < b.code;
  });

  size_t severityWidth = std::string_view("severity").size();
  size_t codeWidth = std::string_view("code").size();
  size_t countWidth = std::string_view("count").size();
  for (const auto& row : rows) {
    severityWidth = std::max(
        severityWidth, std::string_view(row.error ? "error" : "warning").size());
    codeWidth = std::max(codeWidth, row.code.size());
    countWidth = std::max(countWidth, std::to_string(row.count).size());
  }

  auto padRight = [](std::string_view text, size_t width) {
    std::string result(text);
    if (result.size() < width)
      result.append(width - result.size(), ' ');
    return result;
  };
  auto padLeft = [](std::string_view text, size_t width) {
    std::string result;
    if (text.size() < width)
      result.append(width - text.size(), ' ');
    result += text;
    return result;
  };
  std::string table;
  auto appendRow = [&](std::string_view severity, std::string_view code,
                       std::string_view count) {
    table += padRight(severity, severityWidth);
    table += "  ";
    table += padRight(code, codeWidth);
    table += "  ";
    table += padLeft(count, countWidth);
    table += '\n';
  };
  appendRow("severity", "code", "count");
  appendRow(std::string(severityWidth, '-'), std::string(codeWidth, '-'),
            std::string(countWidth, '-'));
  for (const auto& row : rows) {
    appendRow(row.error ? "error" : "warning", row.code,
              std::to_string(row.count));
  }
  screenWrite(table);
  return true;
}

void Compiler::registerInterface(const ModuleInterface& iface, std::string_view lookupName) {
  knownModules_.insert(iface.name);
  moduleDb_.add(iface);
  if (iface.name != lookupName) {
    knownModules_.insert(std::string(lookupName));
    ModuleInterface alias = iface;
    alias.name = std::string(lookupName);
    moduleDb_.add(std::move(alias));
  }
}

fs::path Compiler::outputDirectoryFor(const std::string& sourcePath) const {
  std::error_code ec;
  const fs::path outputBase =
      fs::absolute(fs::path(opt_.outputBase), ec).lexically_normal();
  if (ec)
    return fs::path(opt_.outputBase);

  const fs::path source = fs::weakly_canonical(fs::path(sourcePath), ec);
  if (ec)
    return outputBase;

  if (!opt_.mhdlBase.empty()) {
    ec.clear();
    const fs::path base = fs::weakly_canonical(fs::path(opt_.mhdlBase), ec);
    if (!ec && isUnder(source, base)) {
      const fs::path relative = fs::relative(source.parent_path(), base, ec);
      if (!ec)
        return (outputBase / relative).lexically_normal();
    }
  }
  // IP sources are not mirrored (legacy compiler copied them to the output
  // root because only -mb directories participate in MIRROR).
  return outputBase;
}

namespace {

bool isSafeOutfileName(const std::string& name) {
  if (name.empty() || name == "." || name == "..")
    return false;
  if (name.find('/') != std::string::npos ||
      name.find('\\') != std::string::npos)
    return false;
  return true;
}

} // namespace

bool Compiler::writeOutput(const std::string& sourcePath, const MetaHDLVariables& variables,
                           std::string_view text) {
  if (!isSafeOutfileName(variables.outfile)) {
    reportError("mhdl::driver.outfile",
                "metahdl outfile must be a file name without path components; got '" +
                    variables.outfile + "'");
    return false;
  }
  const std::string extension = opt_.verilog ? ".v" : ".sv";
  fs::path path = outputDirectoryFor(sourcePath) / (variables.outfile + extension);
  path = path.lexically_normal();

  std::error_code ec;
  if (!path.parent_path().empty())
    fs::create_directories(path.parent_path(), ec);
  if (ec) {
    reportError("mhdl::driver.output", "cannot create output directory '" +
                                           path.parent_path().string() + "': " + ec.message());
    return false;
  }

  std::ofstream output(path, std::ios::binary);
  if (!output) {
    reportError("mhdl::driver.output", "cannot open output file '" + path.string() + "'");
    return false;
  }
  output << text;
  if (!output) {
    reportError("mhdl::driver.output", "failed to write output file '" + path.string() + "'");
    return false;
  }
  return true;
}

bool Compiler::writePostProcessedFile(const std::string& sourcePath,
                                      const ParsedMetaHDLFile& parsed) {
  fs::path path = outputDirectoryFor(sourcePath) / (fileNameOf(sourcePath) + ".postpp");
  path = path.lexically_normal();

  std::error_code ec;
  if (!path.parent_path().empty())
    fs::create_directories(path.parent_path(), ec);
  if (ec) {
    reportError("mhdl::driver.output", "cannot create output directory '" +
                                           path.parent_path().string() + "': " + ec.message());
    return false;
  }

  std::ofstream output(path, std::ios::binary);
  if (!output) {
    reportError("mhdl::driver.output", "cannot open output file '" + path.string() + "'");
    return false;
  }
  output << parsed.postProcessedText();
  if (!output) {
    reportError("mhdl::driver.output", "failed to write output file '" + path.string() + "'");
    return false;
  }
  return true;
}

void Compiler::copySource(const std::string& sourcePath) {
  if (!opt_.copySources)
    return;
  const std::string canonical = canonicalPath(sourcePath);
  if (!copiedSources_.insert(canonical).second)
    return;

  fs::path destination = outputDirectoryFor(sourcePath) / fileNameOf(sourcePath);
  std::error_code ec;
  if (!destination.parent_path().empty())
    fs::create_directories(destination.parent_path(), ec);
  if (ec) {
    reportError("mhdl::driver.copy", "cannot create output directory '" +
                                         destination.parent_path().string() + "': " +
                                         ec.message());
    return;
  }
  fs::copy_file(sourcePath, destination, fs::copy_options::overwrite_existing, ec);
  if (ec)
    reportError("mhdl::driver.copy", "cannot copy '" + sourcePath + "' to '" +
                                         destination.string() + "': " + ec.message());
}

bool Compiler::loadSystemVerilogFile(const std::string& path, std::string_view expectedName,
                                     slang::SourceLocation location,
                                     const slang::SourceManager* sourceManager) {
  const std::string canonical = canonicalPath(path);
  // After the limit is crossed no further file is loaded; a file that is
  // already loaded still gets the check of the expected module name below.
  if (errorLimitExceeded_ && !loadedSystemVerilog_.contains(canonical))
    return false;
  if (!loadedSystemVerilog_.contains(canonical)) {
    IbFileContents contents;
    try {
      contents = parseIbFile(path, preprocessorPaths_, opt_.defines);
    }
    catch (const std::exception& e) {
      // This is a source error, not a driver usage error: anchor it at the
      // instantiating location when one is available.
      hadError_ = true;
      ++reportedErrors_;
      recordDiagnosticSummary(true, "uncoded");
      if (sourceManager)
        printLocationPrefix(*sourceManager, location);
      else
        screenWrite("mhdlc: ");
      printSeverityLabel("error");
      screenPrintf(": %s\n", e.what());
      checkErrorLimit();
      return false;
    }
    loadedSystemVerilog_.insert(canonical);
    moduleDb_.addPackages(contents.packages);
    moduleDb_.addTypes(contents.types);
    for (auto& interface : contents.modules) {
      knownModules_.insert(interface.name);
      moduleDb_.add(interface);
    }
    // An interface-only source has no module entry to carry its definitions;
    // merge them directly so interface ports and instances can resolve.
    moduleDb_.addInterfaces(contents.interfaces);
    for (const auto& interface : contents.interfaces)
      knownInterfaces_.insert(interface.name);
    logInterfaces(opt_, contents.modules);
    copySource(path);
  }

  if (!expectedName.empty() && !knownModules_.contains(std::string(expectedName)) &&
      !knownInterfaces_.contains(std::string(expectedName))) {
    reportError("mhdl::driver.missing-module",
                "module '" + std::string(expectedName) + "' is not defined in '" + path + "'",
                location, sourceManager);
    return false;
  }
  return true;
}

bool Compiler::ensureDependency(const DependencyRef& dependency, size_t childDepth,
                                std::vector<StackEntry>& stack,
                                const slang::SourceManager& sourceManager) {
  auto source = findModuleSource(dependency.moduleName, dependency.location, &sourceManager);
  if (!source) {
    // An interface instance has no module source; a known interface
    // definition is a satisfied dependency (M2 Task 4).
    if (knownModules_.contains(dependency.moduleName) ||
        moduleDb_.findInterface(dependency.moduleName) != nullptr)
      return true;
    reportError("mhdl::driver.missing-module",
                "cannot find MetaHDL or SystemVerilog source for module '" +
                    dependency.moduleName + "'",
                dependency.location, &sourceManager);
    return false;
  }

  if (isMetaHDLPath(*source))
    return compileMetaHDL(*source, childDepth + 1, stack);
  // A same-stem interface-only source has no module but is accepted here: the
  // loaded file's interface definitions satisfy the expected name.
  return loadSystemVerilogFile(*source, dependency.moduleName, dependency.location,
                               &sourceManager);
}

bool Compiler::compileMetaHDL(const std::string& path, size_t depth,
                              std::vector<StackEntry>& stack) {
  if (exitRequested_ || errorLimitExceeded_)
    return false;

  const std::string canonical = canonicalPath(path);
  auto cached = cache_.find(canonical);
  if (cached != cache_.end())
    return cached->second.success;

  const auto inStack = std::find_if(stack.begin(), stack.end(), [&](const StackEntry& entry) {
    return entry.canonicalPath == canonical;
  });
  if (inStack != stack.end()) {
    std::string chain;
    for (auto it = inStack; it != stack.end(); ++it) {
      if (!chain.empty())
        chain += " -> ";
      chain += it->displayName;
    }
    if (!chain.empty())
      chain += " -> ";
    chain += fileNameOf(path);
    reportError("mhdl::driver.cycle", "instantiation cycle: " + chain);
    return false;
  }

  stack.push_back(StackEntry{canonical, fileNameOf(path)});

  std::unique_ptr<ParsedMetaHDLFile> parsed;
  try {
    // The .mhdl frontend gets the full legacy include search path; the
    // source-file resolver deliberately keeps its -I-only list. One session
    // is shared by every input file of this invocation so macros and MetaHDL
    // directive state carry across files in processing order.
    if (!parseSession_) {
      Options parseOptions = opt_;
      parseOptions.includePaths = preprocessorPaths_;
      parseSession_ = std::make_unique<MetaHDLCompileSession>(parseOptions);
    }
    parsed = parseSession_->parseFile(path);
  }
  catch (const std::exception& e) {
    reportError("mhdl::driver.parse", e.what());
    stack.pop_back();
    cache_[canonical] = ModuleCacheEntry{};
    return false;
  }

  // `protect ... `endprotect blocks are emitted verbatim like rawcode; tell
  // the user in the -l / --verbose log where each preserved block came from.
  std::vector<std::string> protectLogLines;
  for (const auto& block : parsed->protectBlocks()) {
    std::string line = parsed->path();
    line += ':';
    line += std::to_string(block.startLine);
    line += ':';
    line += std::to_string(block.startColumn);
    line += " info: protect block preserved verbatim (endprotect at ";
    line += std::to_string(block.endLine);
    line += ':';
    line += std::to_string(block.endColumn);
    line += ')';
    protectLogLines.push_back(std::move(line));
  }
  appendLog(opt_, protectLogLines);

  // The post-processed file exists for inspecting the expansion, so it is
  // written as soon as the source was read and parsed -- before inference or
  // lowering can fail. A parse that throws above writes nothing.
  if (opt_.preservePostppFile && !writePostProcessedFile(path, *parsed)) {
    stack.pop_back();
    cache_[canonical] = ModuleCacheEntry{};
    return false;
  }

  const slang::syntax::MetaHDLModuleSyntax* unit = parsed->module();
  if (!unit) {
    reportError("mhdl::driver.parse", "source file '" + path + "' has no MetaHDL module body");
    stack.pop_back();
    cache_[canonical] = ModuleCacheEntry{};
    return false;
  }

  // A package is visible for import as soon as its file has been parsed,
  // whether or not the file compiles successfully.
  for (auto& [name, constants] : infer::collectPackageConstants(*unit))
    packageConstants_.insert_or_assign(std::move(name), std::move(constants));
  for (auto& [name, declarationText] : infer::collectPackageDeclarations(*unit)) {
    std::erase_if(packageDeclarations_,
                  [&](const auto& entry) { return entry.first == name; });
    packageDeclarations_.emplace_back(std::move(name), std::move(declarationText));
  }
  for (auto& [name, types] : collectPackageTypes(*unit))
    packageTypes_.insert_or_assign(std::move(name), std::move(types));
  // Interface definitions in the preprocessed unit (including interfaces
  // pulled in by `include) are globally visible for this invocation.
  moduleDb_.addInterfaces(
      collectUnitInterfaces(*unit, parsed->sourceManager(), path));
  // Compilation-unit-scope typedefs from included buffers are global; the
  // root .mhdl file's own typedefs stay module-local.
  moduleDb_.addTypes(collectUnitTypes(*unit, parsed->rootBuffer().id));
  for (auto& declaration : infer::collectGlobalDeclarations(*unit,
                                                            parsed->rootBuffer().id)) {
    if (std::find(globalDeclarations_.begin(), globalDeclarations_.end(),
                  declaration) == globalDeclarations_.end())
      globalDeclarations_.push_back(std::move(declaration));
  }

  const std::string defaultName = stemOf(path);
  MetaHDLVariables variables = parseMetaHDLVariables(*unit, defaultName);
  reportControlDiagnostics(variables, parsed->sourceManager());
  reportParserDiagnostics(parsed->sourceManager(), parsed->diagnostics(), variables);

  for (const auto& action : variables.actions) {
    if (action.kind == ControlActionKind::Message) {
      screenPrintf("[M-MSG: %s] %s\n", action.text.c_str(),
                   formatSourceLocation(parsed->sourceManager(), action.location).c_str());
    }
    else {
      screenPrintf("[M-Exit] %s\n",
                   formatSourceLocation(parsed->sourceManager(), action.location).c_str());
      exitRequested_ = true;
      break;
    }
  }
  if (exitRequested_) {
    stack.pop_back();
    cache_[canonical] = ModuleCacheEntry{};
    return false;
  }

  if (parsed->hasErrors()) {
    hadError_ = true;
    stack.pop_back();
    cache_[canonical] = ModuleCacheEntry{};
    return false;
  }

  std::vector<DependencyRef> dependencies;
  collectDependencies(*unit, dependencies);

  bool dependencyFailed = false;
  // Interface instances parse exactly like module instances but have no module
  // source: their definition comes from the compilation unit of a module that
  // uses them, which may be a later dependency. Defer names with no module
  // source until every source-backed module is loaded, then resolve them as
  // interface definitions (M2 Task 4).
  std::vector<DependencyRef> deferredDependencies;
  auto hierarchyDepthExceeded = [&](const DependencyRef& dependency) {
    if (depth + 1 <= static_cast<size_t>(variables.hierarchyDepth))
      return false;
    reportError("mhdl::driver.hierarchy-depth",
                "module hierarchy depth limitation (" +
                    std::to_string(variables.hierarchyDepth) +
                    " levels) exceeded at instance of module '" + dependency.moduleName +
                    "' (possible instantiation loop)",
                dependency.location, &parsed->sourceManager());
    dependencyFailed = true;
    return true;
  };
  for (const auto& dependency : dependencies) {
    if (!hasModuleSource(dependency.moduleName) &&
        !knownModules_.contains(dependency.moduleName) &&
        moduleDb_.findInterface(dependency.moduleName) == nullptr) {
      deferredDependencies.push_back(dependency);
      continue;
    }
    appendLog(opt_, {instanceLogLine(dependency, parsed->sourceManager())});
    if (hierarchyDepthExceeded(dependency))
      continue;
    if (!ensureDependency(dependency, depth, stack, parsed->sourceManager())) {
      dependencyFailed = true;
      if (exitRequested_)
        break;
    }
  }
  if (!exitRequested_) {
    for (const auto& dependency : deferredDependencies) {
      appendLog(opt_, {instanceLogLine(dependency, parsed->sourceManager())});
      if (knownModules_.contains(dependency.moduleName) ||
          moduleDb_.findInterface(dependency.moduleName) != nullptr)
        continue;
      if (hierarchyDepthExceeded(dependency))
        continue;
      reportError("mhdl::driver.missing-module",
                  "cannot find MetaHDL or SystemVerilog source for module '" +
                      dependency.moduleName + "'",
                  dependency.location, &parsed->sourceManager());
      dependencyFailed = true;
    }
  }

  if (dependencyFailed || exitRequested_ || errorLimitExceeded_) {
    stack.pop_back();
    cache_[canonical] = ModuleCacheEntry{};
    return false;
  }

  infer::InferredModule inferred;
  try {
    inferred = infer::inferModule(
        *unit, variables.modname, moduleDb_, &packageConstants_,
        infer::InferOptions{.warnWidthMismatch = opt_.warnWidthMismatch},
        &packageDeclarations_, &packageTypes_, &globalDeclarations_,
        &parsed->sourceManager());
  }
  catch (const std::exception& e) {
    reportError("mhdl::driver.infer", "inference failed for module '" + variables.modname +
                                         "': " + e.what());
    stack.pop_back();
    cache_[canonical] = ModuleCacheEntry{};
    return false;
  }

  reportInferDiagnostics(inferred, variables, parsed->sourceManager());
  if (infer::hasErrors(inferred.diagnostics)) {
    stack.pop_back();
    cache_[canonical] = ModuleCacheEntry{};
    return false;
  }

  // Hand the source's `include layout to lowering. It only takes effect under
  // `metahdl include_mode preserve;`; inline mode ignores it.
  lower::IncludeLayout includeLayout;
  includeLayout.root = parsed->rootBuffer().id;
  includeLayout.events.reserve(parsed->includes().size());
  for (const auto& include : parsed->includes())
    includeLayout.events.push_back({include.offset, include.text, include.leading,
                                    include.owner, include.buffer});

  std::string text;
  try {
    text = opt_.verilog
               ? lower::lowerToVerilog(*unit, inferred, opt_, &parsed->sourceManager(),
                                       &includeLayout)
               : lower::lowerToSystemVerilog(*unit, inferred, opt_,
                                             &parsed->sourceManager(), &includeLayout);
  }
  catch (const lower::LowerError& e) {
    reportLowerError(e, parsed->sourceManager());
    stack.pop_back();
    cache_[canonical] = ModuleCacheEntry{};
    return false;
  }

  if (!writeOutput(path, variables, text)) {
    stack.pop_back();
    cache_[canonical] = ModuleCacheEntry{};
    return false;
  }

  ModuleInterface iface = inferred.iface;
  iface.sourcePath = path;
  logInterfaces(opt_, {iface});
  registerInterface(iface, stemOf(path));

  ModuleCacheEntry entry;
  entry.success = true;
  entry.iface = std::move(iface);
  cache_[canonical] = std::move(entry);
  stack.pop_back();
  return true;
}

int Compiler::run() {
  infer::resetConnectionRuleStats();
  indexSources();
  const std::vector<std::string> inputs = resolveInputs(expandFileLists());
  indexExplicitSources(inputs);

  // Load explicit SystemVerilog inputs first so MetaHDL modules can instantiate
  // them regardless of command-line order. Parse errors are aggregated.
  for (const auto& path : inputs) {
    if (errorLimitExceeded_)
      break;
    if (!isSystemVerilogPath(path))
      continue;
    loadSystemVerilogFile(path, {}, {}, nullptr);
  }

  std::vector<StackEntry> stack;
  for (const auto& path : inputs) {
    if (exitRequested_ || errorLimitExceeded_)
      break;
    if (isMetaHDLPath(path)) {
      compileMetaHDL(path, /* depth */ 0, stack);
      continue;
    }
    if (isSystemVerilogPath(path))
      continue;
    screenPrintf("mhdlc: unsupported source file '%s'\n", path.c_str());
    hadError_ = true;
    ++reportedErrors_;
    recordDiagnosticSummary(true, "uncoded");
    checkErrorLimit();
  }

  // Opt-in work counters for the performance test. Normal runs are silent.
  if (const char* enabled = std::getenv("MHDLC_CONNECTION_RULE_STATS");
      enabled && *enabled) {
    const infer::ConnectionRuleStats stats = infer::connectionRuleStats();
    screenPrintf("mhdlc: connection-rule-stats rules=%zu regex-compiles=%zu "
                 "rule-applications=%zu\n",
                 stats.rules, stats.regexCompiles, stats.applications);
  }

  size_t totalErrors = 0;
  size_t totalWarnings = 0;
  for (const auto& [key, count] : diagnosticCounts_) {
    if (key.first)
      totalErrors += count;
    else
      totalWarnings += count;
  }
  if (totalErrors > 0)
    hadError_ = true;

  const bool printedSummary = printDiagnosticSummary();

  // Printed after the summary table so that the user sees why the compiler
  // stopped and the table still comes first.
  if (errorLimitExceeded_) {
    screenWriteColored("\x1b[1;38;5;198m", "Fatal", screenColorsEnabled());
    screenPrintf(": Too many errors (%zu > %d)\n", reportedErrors_,
                 opt_.maxAllowedErrors);
  }

  if (printedSummary || errorLimitExceeded_)
    screenWrite("\n");

  const bool failed = exitRequested_ || hadError_ || fatalWarning_ || totalErrors > 0;
  if (failed)
    screenPrintf("mhdlc compile Fail: total error (%zu), total warning (%zu).\n",
                 totalErrors, totalWarnings);
  else
    screenPrintf("mhdlc compile Pass: total warning (%zu).\n", totalWarnings);
  return failed ? 1 : 0;
}

} // namespace

int runCompiler(const Options& opt) {
  const std::vector<std::string> includePaths = preprocessorIncludePaths(opt);
  InputResolver resolver(opt.mhdlBase, opt.ipBases, opt.includePaths, opt.fastDepend);
  resolver.scan();
  ModuleDB moduleDb(resolver, includePaths, opt.defines);
  Compiler compiler(opt, resolver, moduleDb, includePaths);
  return compiler.run();
}

} // namespace mhdlc
