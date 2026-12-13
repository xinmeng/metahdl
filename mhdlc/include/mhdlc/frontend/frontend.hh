#pragma once

#include <memory>
#include <string>
#include <vector>

#include "mhdlc/options.hh"
#include "slang/diagnostics/Diagnostics.h"
#include "slang/parsing/Parser.h"
#include "slang/parsing/Preprocessor.h"
#include "slang/syntax/AllSyntax.h"
#include "slang/text/SourceManager.h"
#include "slang/util/Bag.h"
#include "slang/util/BumpAllocator.h"

namespace mhdlc {

/// Owns the slang objects for one parsed MetaHDL (.mhdl) source file.
///
/// The preprocessor and parser are configured with the MetaHDL dialect (the
/// .mhdl suffix also selects it internally), `-D` predefines and `-I` include
/// paths. The CST returned by @c module points into this object and stays valid
/// for its lifetime, which is what inference and lowering need.
class ParsedMetaHDLFile {
public:
  /// Reads and parses @a path. Throws std::runtime_error when the file cannot
  /// be read. Parse / preprocessor diagnostics are collected and exposed via
  /// @c diagnostics; they do not throw.
  static std::unique_ptr<ParsedMetaHDLFile> parse(const std::string& path,
                                                  const Options& opt);

  ParsedMetaHDLFile(const ParsedMetaHDLFile&) = delete;
  ParsedMetaHDLFile& operator=(const ParsedMetaHDLFile&) = delete;

  const std::string& path() const { return path_; }
  slang::SourceManager& sourceManager() { return sourceManager_; }
  const slang::SourceManager& sourceManager() const { return sourceManager_; }
  const slang::Diagnostics& diagnostics() const { return diagnostics_; }

  bool hasErrors() const;

  /// Re-runs a fresh preprocessor over the file with the same `-D` / `-I`
  /// options and serializes the expanded token stream (printable leading
  /// trivia plus token raw text). MetaHDL directives are consumed by the
  /// preprocessor and are not part of the result, so the text shows the
  /// expansion only. With `-CL` (and no `-L`) the text is anchored to the
  /// original source with `` `line <line> "<file>" 0`` directives, matching
  /// the generated SystemVerilog. The parse state and diagnostics of this
  /// object are left untouched; this is used by `--preserve-postpp-file`.
  std::string postProcessedText() const;

  /// The single implicit MetaHDL module parsed from the file, or nullptr when
  /// the compilation unit has no MetaHDL module member.
  const slang::syntax::MetaHDLModuleSyntax* module() const { return module_; }

private:
  ParsedMetaHDLFile(std::string path, std::string text, const Options& opt);

  std::string path_;
  /// Source text and parse options are kept so postProcessedText() can run a
  /// second, independent preprocessor without touching the parsed state.
  std::string text_;
  Options opt_;
  slang::SourceManager sourceManager_;
  slang::BumpAllocator alloc_;
  slang::Diagnostics diagnostics_;
  std::unique_ptr<slang::parsing::Preprocessor> preprocessor_;
  std::unique_ptr<slang::parsing::Parser> parser_;
  const slang::syntax::CompilationUnitSyntax* unit_ = nullptr;
  const slang::syntax::MetaHDLModuleSyntax* module_ = nullptr;
};

/// Formats a source location as `path:line:col`; empty for an invalid location.
std::string formatSourceLocation(const slang::SourceManager& sourceManager,
                                 slang::SourceLocation location);

/// Renders parser / preprocessor diagnostics to @a out. The message text comes
/// from slang's DiagnosticEngine; locations are formatted with
/// formatSourceLocation so every line starts with a clickable position.
void printSlangDiagnostics(const slang::SourceManager& sourceManager,
                           const slang::Diagnostics& diagnostics);

/// Writes a severity label ("error", "warning", "note", "fatal") to stderr.
///
/// On an interactive terminal the label is tinted (soft red for errors, soft
/// amber for warnings, blue for notes) and reset immediately after, so the
/// message text keeps the terminal's default color. Redirected output and
/// NO_COLOR / TERM=dumb stay plain, which keeps logs and golden comparisons
/// byte-stable.
void printSeverityLabel(std::string_view severity);

/// True when @a diagnostics contains at least one error.
bool hasErrors(const slang::Diagnostics& diagnostics);

} // namespace mhdlc
