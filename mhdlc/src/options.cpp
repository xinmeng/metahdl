#include "mhdlc/options.hh"
#include "mhdlc/output.hh"
#include "slang/util/VersionInfo.h"

#include <algorithm>
#include <charconv>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <set>
#include <sstream>
#include <string_view>

namespace mhdlc {
namespace {

namespace fs = std::filesystem;

bool startsWith(std::string_view text, std::string_view prefix) {
  return text.size() >= prefix.size() && text.compare(0, prefix.size(), prefix) == 0;
}

std::string requireValue(int argc, char** argv, int& index, std::string_view option) {
  if (index + 1 >= argc || argv[index + 1][0] == '-')
    throw UsageError("no value provided to " + std::string(option));
  return argv[++index];
}

/// Stable de-duplication key for a directory spelling.
std::string pathKey(const std::string& path) {
  std::error_code ec;
  fs::path canonical = fs::weakly_canonical(path, ec);
  if (!ec)
    return canonical.string();
  ec.clear();
  fs::path absolute = fs::absolute(path, ec);
  if (!ec)
    return absolute.lexically_normal().string();
  return fs::path(path).lexically_normal().string();
}

void appendPath(std::vector<std::string>& paths, std::set<std::string>& seen,
                const std::string& path) {
  const std::string key = pathKey(path);
  if (seen.insert(key).second)
    paths.push_back(path);
}

/// Splits @a value on `+` and appends every non-empty piece to @a out in order.
/// An empty value or empty segments (for example `+define+A++B`) are skipped.
void appendPlusSeparated(const std::string& value, std::vector<std::string>& out) {
  size_t begin = 0;
  while (begin <= value.size()) {
    const size_t plus = value.find('+', begin);
    const size_t end = plus == std::string::npos ? value.size() : plus;
    if (end > begin)
      out.emplace_back(value.substr(begin, end - begin));
    if (plus == std::string::npos)
      break;
    begin = plus + 1;
  }
}

/// Maximum nesting level of `-f` response files.
constexpr int kMaxFileListDepth = 32;

void expandFileListTokens(const std::vector<std::string>& tokens, int depth,
                          std::set<std::string>& active,
                          std::vector<std::string>& fileLists,
                          std::vector<std::string>& expanded);

/// Reads the `-f` response file at @a path and appends its expanded tokens to
/// @a expanded. Each line is stripped of its trailing CR and of any `//`
/// comment; blank lines and legacy `#` line-leading comments are skipped. The
/// remaining whitespace-separated tokens are command-line arguments and may
/// themselves contain nested `-f` references.
void expandFileList(const std::string& path, int depth, std::set<std::string>& active,
                    std::vector<std::string>& fileLists,
                    std::vector<std::string>& expanded) {
  if (depth > kMaxFileListDepth)
    throw UsageError("file list nesting too deep for '" + path + "'");
  const std::string key = pathKey(path);
  if (!active.insert(key).second)
    throw UsageError("recursive file list '" + path + "'");

  std::error_code ec;
  if (fs::is_directory(path, ec)) {
    active.erase(key);
    throw UsageError("cannot open file list '" + path + "'");
  }

  std::ifstream list(path);
  if (!list) {
    active.erase(key);
    throw UsageError("cannot open file list '" + path + "'");
  }

  std::vector<std::string> tokens;
  std::string line;
  while (std::getline(list, line)) {
    if (!line.empty() && line.back() == '\r')
      line.pop_back();
    const size_t comment = line.find("//");
    if (comment != std::string::npos)
      line.erase(comment);
    const size_t first = line.find_first_not_of(" \t\r\n\v\f");
    if (first == std::string::npos || line[first] == '#')
      continue;
    std::istringstream stream(line);
    std::string token;
    while (stream >> token)
      tokens.push_back(token);
  }
  if (list.bad()) {
    active.erase(key);
    throw UsageError("cannot open file list '" + path + "'");
  }

  expandFileListTokens(tokens, depth, active, fileLists, expanded);
  active.erase(key);
}

void expandFileListTokens(const std::vector<std::string>& tokens, int depth,
                          std::set<std::string>& active,
                          std::vector<std::string>& fileLists,
                          std::vector<std::string>& expanded) {
  for (size_t i = 0; i < tokens.size(); ++i) {
    if (tokens[i] != "-f") {
      expanded.push_back(tokens[i]);
      continue;
    }
    if (i + 1 >= tokens.size() ||
        (!tokens[i + 1].empty() && tokens[i + 1][0] == '-'))
      throw UsageError("no value provided to -f");
    const std::string path = tokens[++i];
    fileLists.push_back(path);
    expandFileList(path, depth + 1, active, fileLists, expanded);
  }
}

/// Appends @a base and every directory below it, sorted for determinism.
void appendDirectoryTree(std::vector<std::string>& paths, std::set<std::string>& seen,
                         const std::string& base) {
  std::error_code ec;
  if (!fs::is_directory(base, ec))
    return;
  appendPath(paths, seen, base);

  std::vector<std::string> subdirs;
  const fs::directory_options options = fs::directory_options::skip_permission_denied;
  for (fs::recursive_directory_iterator it(base, options, ec), end; !ec && it != end;
       it.increment(ec)) {
    std::error_code entryError;
    if (it->is_directory(entryError))
      subdirs.push_back(it->path().string());
  }
  std::sort(subdirs.begin(), subdirs.end());
  for (const auto& subdir : subdirs)
    appendPath(paths, seen, subdir);
}

} // namespace

std::vector<std::string> preprocessorIncludePaths(const Options& opt) {
  std::vector<std::string> paths;
  std::set<std::string> seen;

  // 1. -I paths in command-line order.
  for (const auto& path : opt.includePaths)
    appendPath(paths, seen, path);

  // 2./3. -mb and -ib trees (the base plus every recursive subdirectory).
  if (!opt.mhdlBase.empty())
    appendDirectoryTree(paths, seen, opt.mhdlBase);
  for (const auto& base : opt.ipBases)
    appendDirectoryTree(paths, seen, base);

  // 4. METAHDL_SEARCH_PATH: space-separated directories. The legacy compiler
  // exited on an invalid entry; M1 warns and skips so a stale environment does
  // not block compilation.
  if (const char* env = std::getenv("METAHDL_SEARCH_PATH")) {
    std::istringstream stream(env);
    std::string entry;
    while (stream >> entry) {
      std::error_code ec;
      if (fs::is_directory(entry, ec)) {
        appendPath(paths, seen, entry);
        continue;
      }
      screenPrintf("mhdlc: warning: '%s' is not a valid directory in "
                   "METAHDL_SEARCH_PATH; skipped\n",
                   entry.c_str());
    }
  }
  return paths;
}


std::string versionText() {
  return "version 2.0 (slang " + std::to_string(slang::VersionInfo::getMajor()) +
         "." + std::to_string(slang::VersionInfo::getMinor()) + "." +
         std::to_string(slang::VersionInfo::getPatch()) + ")\n";
}

std::string usageText() {
  return R"USAGE(syntax: mhdlc [options] filename
subcommands:
  design-analysis-mode <args...>
             Dispatch to the slang_mhdlc_py Python package (new in mhdlc).
options:
  -I         Specify single MetaHDL search path.
  +incdir+DIR[+...]
             VCS-style include search path(s); equivalent to -I. May be repeated
             and may list several directories separated by `+'.
  -mb        Specify MetaHDL Base directory, all subdirectories are searched.
  -ib        Specify IP Base directory, all subdirectories are searched.
  -y DIR     Add a single SV search directory (not recursive); only direct .v/.sv files are searched; not an include path.
  -D         Define macro as used in VCS or GCC.
  +define+NAME[=VALUE][+...]
             VCS-style macro definition(s); equivalent to -D. May be repeated
             and may list several macros separated by `+'. A `+' inside a value
             cannot be expressed.
  -C         Copy V/SV codes touched by compiler into output directory.
  -CL        Output `line directives linking generated .v/.sv to .mhdl source.
  -E         Preserve macro after preprocessing.
  -F         Fast dependency resolving, first found file win.
  -L         Do NOT output `line directives (overrides -CL).
  -f         Read additional command-line arguments from a file (may be repeated).
             The file may contain options and input files, separated by spaces,
             tabs or newlines. `//' starts a comment to the end of a line (whole
             line or inline); legacy lines whose first non-blank character is `#'
             are ignored.
  -o         Specify output base directory.
             METAHDL_OUTPUT_PATH environment variable.
  -lXXX      Output summary of current compilation into log file XXX.
  --verbose  Print the content that -l writes to its log file to stdout (screen).
             May be used together with -l or without -l.
  -d <phase> Debug a compiler phase: pp|parse|infer|emit (replaces -dml/-dmp/-dsl/-dsp).
  --python PATH
             Python interpreter used by design-analysis-mode (new in mhdlc).

  --force-width-output
             This option forces width attached to every signal in generated codes, even when
             designers deliberately ommit width on a bus variable.

  --warn-width-mismatch
             Report an assignment whose right-hand side is wider than the selected
             left-hand side, which silently truncates the value. This is the default
             in compiler mode; the warning code is [mhdl::infer.width-mismatch].

  --no-warn-width-mismatch
             Disable the width-mismatch truncation warning.

  --annotate-macro 0|1
             Annotate macro expansions with their original call text as comments in
             the generated code. The default is 0 (off); a `metahdl annotate_macro'
             control in the source turns it on or off from its position on.

  --include-mode=inline|preserve
             Default handling of `include in the generated code. 'inline' (the
             default) lowers the included constructs together with the module;
             'preserve' keeps the `include directives and drops the included
             constructs from the output. A `metahdl include_mode' control in the
             source overrides the command-line value from its position on.

  -verilog   Generate Verilog 2001 standard code. 'case' statement has three different outputs
             controlled by following three options:

    --propagate-case-modifier
             'unique' and 'priority' case modifiers are preserved in generated verilog source code.
             This is the default behavior.

    --macro-case-modifier
             'unique' and 'priority' case statements are wrapped in an `ifdef USE_UNIQUE'
             conditional-compilation block in generated verilog source code, which lets
             simulation or synthesis process to decide the usage of the modifiers.

    --eliminate-case-modifier
             'unique' and 'priority' case modifiers are removed in generated verilog source code.

  --no-sanity-check NAME
             Disable the named sanity check.
  --preserve-postpp-file
             Preserve the post-preprocessing file for debugging.

  --max-allowed-errors N
             Stop after a file once more than N errors have been reported, and print
             "Fatal: Too many errors (M > N)" as the last line before the compiler
             exits, where M is the number of errors reported in this run.  The
             default is -1: every error is reported.

  --version  Display version information.
  -env       Display values of METAHDL_SEARCH_PATH and METAHDL_OUTPUT_PATH.
  -h         Print this message.
)USAGE";
}

Options parseCommandLine(int argc, char** argv) {
  if (argc > 1 && std::strcmp(argv[1], "design-analysis-mode") == 0) {
    Options opt;
    opt.analysisMode = true;
    for (int i = 2; i < argc; ++i) {
      std::string arg = argv[i];
      // --python selects the interpreter for the dispatched subprocess and is
      // not forwarded to the Python package; everything else is passed through
      // untouched.
      if (arg == "--python")
        opt.python = requireValue(argc, argv, i, arg);
      else if (startsWith(arg, "--python="))
        opt.python = arg.substr(std::strlen("--python="));
      else
        opt.analysisArgs.push_back(std::move(arg));
    }
    return opt;
  }

  Options opt;
  std::vector<std::string> commandLine;
  commandLine.reserve(argc > 1 ? static_cast<size_t>(argc - 1) : 0);
  for (int i = 1; i < argc; ++i)
    commandLine.emplace_back(argv[i]);

  // Expand `-f` response files in command-line order before parsing.
  std::vector<std::string> expandedArgs;
  std::set<std::string> activeLists;
  expandFileListTokens(commandLine, /* depth */ 0, activeLists, opt.fileLists,
                       expandedArgs);

  std::vector<char*> expandedArgv;
  expandedArgv.reserve(expandedArgs.size() + (argc > 0 ? 1 : 0));
  if (argc > 0)
    expandedArgv.push_back(argv[0]);
  for (auto& arg : expandedArgs)
    expandedArgv.push_back(arg.data());
  argc = static_cast<int>(expandedArgv.size());
  argv = expandedArgv.data();

  for (int i = 1; i < argc; ++i) {
    const std::string arg = argv[i];

    if (arg == "-I")
      opt.includePaths.push_back(requireValue(argc, argv, i, arg));
    else if (startsWith(arg, "+incdir+"))
      appendPlusSeparated(arg.substr(std::strlen("+incdir+")), opt.includePaths);
    else if (arg == "-C")
      opt.copySources = true;
    else if (arg == "-CL")
      opt.lineDirective = true;
    else if (arg == "-o")
      opt.outputBase = requireValue(argc, argv, i, arg);
    else if (arg == "-l")
      opt.logFile = requireValue(argc, argv, i, arg);
    else if (startsWith(arg, "-l"))
      opt.logFile = arg.substr(2);
    else if (arg == "--verbose")
      opt.verbose = true;
    else if (arg == "-D")
      opt.defines.push_back(requireValue(argc, argv, i, arg));
    else if (startsWith(arg, "-D"))
      opt.defines.push_back(arg.substr(2));
    else if (startsWith(arg, "+define+"))
      appendPlusSeparated(arg.substr(std::strlen("+define+")), opt.defines);
    else if (arg == "-E")
      opt.preserveIfdef = true;
    else if (arg == "-L")
      opt.noLineDirective = true;
    else if (arg == "-F")
      opt.fastDepend = true;
    else if (arg == "--propagate-case-modifier")
      opt.caseModifier = CaseModifier::Propagate;
    else if (arg == "--macro-case-modifier")
      opt.caseModifier = CaseModifier::Macro;
    else if (arg == "--eliminate-case-modifier")
      opt.caseModifier = CaseModifier::Eliminate;
    else if (arg == "--preserve-postpp-file")
      opt.preservePostppFile = true;
    else if (arg == "-mb") {
      if (!opt.mhdlBase.empty())
        throw UsageError("-mb can only be specified once");
      opt.mhdlBase = requireValue(argc, argv, i, arg);
      if (opt.mhdlBase.empty())
        throw UsageError("-mb requires a non-empty directory");
    }
    else if (arg == "-ib")
      opt.ipBases.push_back(requireValue(argc, argv, i, arg));
    else if (arg == "-y")
      opt.svSearchPaths.push_back(requireValue(argc, argv, i, arg));
    else if (arg == "--no-sanity-check")
      opt.noSanityCheck.push_back(requireValue(argc, argv, i, arg));
    else if (arg == "-h")
      opt.help = true;
    else if (arg == "--version")
      opt.version = true;
    else if (arg == "-env")
      opt.showEnv = true;
    else if (arg == "-d" || startsWith(arg, "-d")) {
      std::string value = arg == "-d" ? requireValue(argc, argv, i, arg) : arg.substr(2);
      if (value != "pp" && value != "parse" && value != "infer" && value != "emit")
        throw UsageError("invalid debug phase '" + value + "' for -d (expected pp|parse|infer|emit)");
      opt.debug = value;
    }
    else if (startsWith(arg, "+dump2D+"))
      opt.dump2D = true;
    else if (arg == "--force-width-output")
      opt.forceWidthOutput = true;
    else if (arg == "--warn-width-mismatch")
      opt.warnWidthMismatch = true;
    else if (arg == "--no-warn-width-mismatch")
      opt.warnWidthMismatch = false;
    else if (arg == "--max-allowed-errors" || startsWith(arg, "--max-allowed-errors=")) {
      // The default value -1 starts with '-', so requireValue cannot be used.
      std::string value;
      if (startsWith(arg, "--max-allowed-errors="))
        value = arg.substr(std::string_view("--max-allowed-errors=").size());
      else if (i + 1 < argc)
        value = argv[++i];
      else
        throw UsageError("no value provided to --max-allowed-errors");
      int64_t limit = 0;
      const char* const begin = value.data();
      const char* const end = begin + value.size();
      const std::from_chars_result parsed = std::from_chars(begin, end, limit);
      if (parsed.ec != std::errc() || parsed.ptr != end || limit < -1 ||
          limit > 2147483647)
        throw UsageError("invalid value '" + value +
                         "' for --max-allowed-errors (expected an integer from -1 to 2147483647)");
      opt.maxAllowedErrors = static_cast<int>(limit);
    }
    else if (arg == "--annotate-macro") {
      const std::string value = requireValue(argc, argv, i, arg);
      if (value != "0" && value != "1")
        throw UsageError("invalid value '" + value + "' for --annotate-macro (expected 0 or 1)");
      opt.annotateMacros = value == "1";
    }
    else if (arg == "--include-mode" || startsWith(arg, "--include-mode=")) {
      const std::string value = arg == "--include-mode"
                                    ? requireValue(argc, argv, i, arg)
                                    : arg.substr(std::string("--include-mode=").size());
      if (value == "inline")
        opt.includeMode = IncludeMode::Inline;
      else if (value == "preserve")
        opt.includeMode = IncludeMode::Preserve;
      else
        throw UsageError("invalid value '" + value +
                         "' for --include-mode (expected inline or preserve)");
    }
    else if (arg == "-verilog")
      opt.verilog = true;
    else if (!arg.empty() && arg[0] == '-')
      throw UsageError("unknown option '" + arg + "'");
    else
      opt.files.push_back(arg);
  }

  if (!opt.help && !opt.version && !opt.showEnv && opt.mhdlBase.empty())
    throw UsageError("compiler mode requires -mb <MetaHDL base directory>");

  return opt;
}

} // namespace mhdlc
