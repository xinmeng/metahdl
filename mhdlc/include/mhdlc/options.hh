#pragma once

#include <stdexcept>
#include <string>
#include <vector>

namespace mhdlc {

enum class CaseModifier { Propagate, Macro, Eliminate };

/// Default handling of `include in the generated code. The source control
/// `metahdl include_mode` overrides the command-line default.
enum class IncludeMode { Inline, Preserve };

struct Options {
  std::vector<std::string> files;
  std::vector<std::string> fileLists;    // -f response files encountered, including nested
  std::vector<std::string> includePaths; // -I
  std::vector<std::string> ipBases;      // -ib
  std::vector<std::string> svSearchPaths; // -y (non-recursive SV search dirs)
  std::string mhdlBase;                  // -mb
  std::string outputBase = ".";
  std::vector<std::string> defines; // -D
  std::string logFile;              // -l
  bool verbose = false;             // --verbose
  bool copySources = false;         // -C
  bool lineDirective = false;       // -CL (opt-in)
  bool preserveIfdef = false;       // -E
  bool fastDepend = false;          // -F
  bool noLineDirective = false;     // -L
  bool verilog = false;             // -verilog
  bool forceWidthOutput = false;
  bool warnWidthMismatch = true; // --no-warn-width-mismatch disables
  bool annotateMacros = false;   // --annotate-macro 0|1; source controls refine it
  IncludeMode includeMode = IncludeMode::Inline; // --include-mode; source control overrides
  CaseModifier caseModifier = CaseModifier::Propagate;
  std::string debug;  // -d pp|parse|infer|emit
  std::string python; // design-analysis-mode: --python
  bool help = false;
  bool version = false;
  bool showEnv = false;

  // M0 extensions; later milestones may only add fields, never rename them.
  bool preservePostppFile = false;     // --preserve-postpp-file
  bool dump2D = false;                 // +dump2D+ (accepted for compatibility)
  std::vector<std::string> noSanityCheck; // --no-sanity-check NAME
  int maxAllowedErrors = -1; // --max-allowed-errors N; -1 reports every error
  bool analysisMode = false;
  std::vector<std::string> analysisArgs;
};

struct UsageError : std::runtime_error {
  using std::runtime_error::runtime_error;
};

/// Parses the mhdlc-compatible command line.
/// Throws UsageError on unknown / malformed options.
Options parseCommandLine(int argc, char** argv);

/// Preprocessor include search path, in legacy order, de-duplicated:
/// `-I` paths in command-line order, then each `-mb` base with its recursive
/// subdirectories and each `-ib` base with its recursive subdirectories
/// (sorted), then the directories listed in `METAHDL_SEARCH_PATH`
/// (space-separated; invalid entries warn and are skipped). Used for the
/// `.mhdl` frontend and for IB parsing/ModuleDB; the source-file resolver
/// keeps its own `-I`-only list.
std::vector<std::string> preprocessorIncludePaths(const Options& opt);

/// Text printed by -h.
std::string usageText();

/// Text printed by --version.
std::string versionText();

} // namespace mhdlc
