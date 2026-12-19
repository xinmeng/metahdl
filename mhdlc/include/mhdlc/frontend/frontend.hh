#pragma once

#include <cstddef>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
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

/// One paired `protect ... `endprotect block found in a MetaHDL source file.
/// The block is passed through verbatim like `rawcode`; the locations are
/// 1-based for the `-l` / `--verbose` info log.
struct ProtectBlockInfo {
  int startLine = 0;
  int startColumn = 0;
  int endLine = 0;
  int endColumn = 0;
};

class ParsedMetaHDLFile;

/// One active `include directive met while parsing a MetaHDL source file,
/// kept so the preserve include mode can replay it in the generated output
/// and suppress the content it pulled in.
struct IncludeEvent {
  /// Directive offset in @c owner.
  size_t offset = 0;
  /// Directive spelling: `include "<file>" (or <file>).
  std::string text;
  /// Comment lines directly above the directive, starting at a line boundary;
  /// empty when there is none. Replayed together with the directive.
  std::string leading;
  /// Buffer containing the directive: the source file itself for a top-level
  /// include, an included file for a nested one.
  slang::BufferID owner;
  /// Buffer of the included file; invalid when the file was skipped by a
  /// guard or could not be opened.
  slang::BufferID buffer;
};

/// One preprocessing session shared by every MetaHDL input of a compiler
/// invocation. A single slang Preprocessor is reused for each file in
/// processing order, so `define / `undef / `ifdef state and MetaHDL directive
/// state (variables, EVARs) carry from one input to the next, matching the
/// legacy compiler's process-wide macro table.
class MetaHDLCompileSession {
public:
  explicit MetaHDLCompileSession(const Options& opt);
  MetaHDLCompileSession(const MetaHDLCompileSession&) = delete;
  MetaHDLCompileSession& operator=(const MetaHDLCompileSession&) = delete;

  /// Reads @a path, pushes it into the shared preprocessor and parses it as a
  /// MetaHDL compilation unit. The returned file borrows this session, so the
  /// session must outlive it.
  std::unique_ptr<ParsedMetaHDLFile> parseFile(const std::string& path);

  slang::SourceManager& sourceManager() { return sourceManager_; }
  const slang::SourceManager& sourceManager() const { return sourceManager_; }
  const Options& options() const { return opt_; }

private:
  friend class ParsedMetaHDLFile;
  std::string renderPostProcessed(std::string_view name, std::string_view text);

  Options opt_;
  slang::SourceManager sourceManager_;
  slang::BumpAllocator alloc_;
  slang::Diagnostics diagnostics_;
  std::unique_ptr<slang::parsing::Preprocessor> preprocessor_;
  // Shadow chain fed only under --preserve-postpp-file, so a later file's
  // expansion dump still reflects the macros of the earlier files.
  slang::SourceManager postppSourceManager_;
  slang::BumpAllocator postppAlloc_;
  slang::Diagnostics postppDiagnostics_;
  std::unique_ptr<slang::parsing::Preprocessor> postppPreprocessor_;
};

/// Owns the parse result of one MetaHDL (.mhdl) source file.
///
/// The preprocessor and parser are configured with the MetaHDL dialect (the
/// .mhdl suffix also selects it internally), `-D` predefines and `-I` include
/// paths. The CST returned by @c module points into the owning session and
/// stays valid for its lifetime, which is what inference and lowering need.
class ParsedMetaHDLFile {
public:
  /// Reads and parses @a path in a private one-file session. Throws
  /// std::runtime_error when the file cannot be read. Parse / preprocessor
  /// diagnostics are collected and exposed via @c diagnostics; they do not
  /// throw.
  static std::unique_ptr<ParsedMetaHDLFile> parse(const std::string& path,
                                                  const Options& opt);

  ParsedMetaHDLFile(const ParsedMetaHDLFile&) = delete;
  ParsedMetaHDLFile& operator=(const ParsedMetaHDLFile&) = delete;

  const std::string& path() const { return path_; }
  slang::SourceManager& sourceManager() { return session_->sourceManager(); }
  const slang::SourceManager& sourceManager() const {
    return session_->sourceManager();
  }
  /// Diagnostics produced while this file was preprocessed and parsed (other
  /// files of the same session are not included).
  const slang::Diagnostics& diagnostics() const { return diagnostics_; }

  bool hasErrors() const;

  /// Serializes the expanded token stream of this file. When the session was
  /// built with --preserve-postpp-file the dump was captured during parsing
  /// with the session's shared macro state; otherwise it is rebuilt here in an
  /// isolated pipeline. MetaHDL directives are consumed by the preprocessor and
  /// are not part of the result. With `-CL` (and no `-L`) the text is anchored
  /// to the original source with `` `line <line> "<file>" 0`` directives,
  /// matching the generated SystemVerilog. The parse state and diagnostics of
  /// this object are left untouched; this is used by
  /// `--preserve-postpp-file`.
  std::string postProcessedText() const;

  /// The single implicit MetaHDL module parsed from the file, or nullptr when
  /// the compilation unit has no MetaHDL module member.
  const slang::syntax::MetaHDLModuleSyntax* module() const { return module_; }

  /// Buffer of the main source file. Members parsed from included buffers
  /// carry a different buffer ID.
  const slang::SourceBuffer& rootBuffer() const { return rootBuffer_; }

  /// Active `include directives met while parsing the file, in processing
  /// order (a parent include precedes the includes written in its file).
  const std::vector<IncludeEvent>& includes() const { return includes_; }

  /// Paired `protect ... `endprotect blocks that were passed through
  /// verbatim, in source order.
  const std::vector<ProtectBlockInfo>& protectBlocks() const { return protectBlocks_; }

private:
  friend class MetaHDLCompileSession;
  ParsedMetaHDLFile(std::string path, std::string text,
                    MetaHDLCompileSession& session);

  MetaHDLCompileSession* session_ = nullptr;
  /// Set when parse() created a private session for this file.
  std::unique_ptr<MetaHDLCompileSession> ownedSession_;
  std::string path_;
  /// Source text is kept so postProcessedText() can rebuild an isolated
  /// expansion when no session capture exists.
  std::string text_;
  Options opt_;
  slang::Diagnostics diagnostics_;
  std::string postppText_;
  bool hasPostppText_ = false;
  slang::SourceBuffer rootBuffer_;
  std::vector<IncludeEvent> includes_;
  std::vector<ProtectBlockInfo> protectBlocks_;
  const slang::syntax::CompilationUnitSyntax* unit_ = nullptr;
  const slang::syntax::MetaHDLModuleSyntax* module_ = nullptr;
};

/// Formats a source location as `path:line:col`; empty for an invalid location.
std::string formatSourceLocation(const slang::SourceManager& sourceManager,
                                 slang::SourceLocation location);

/// Called for each diagnostic actually printed, with true for error/fatal and
/// false for warning. Ignored and note diagnostics are not reported.
using SlangDiagnosticCallback =
    std::function<void(bool isError, std::string_view code)>;

/// Renders parser / preprocessor diagnostics to @a out. The message text comes
/// from slang's DiagnosticEngine; locations are formatted with
/// formatSourceLocation so every line starts with a clickable position.
/// @a onPrinted, when set, is called for every printed error/fatal/warning.
void printSlangDiagnostics(const slang::SourceManager& sourceManager,
                           const slang::Diagnostics& diagnostics,
                           const SlangDiagnosticCallback& onPrinted = {});

/// Writes a severity label ("error", "warning", "note", "fatal") to the
/// screen (stdout).
///
/// On an interactive terminal the label is tinted (soft red for errors, soft
/// amber for warnings, blue for notes) and reset immediately after, so the
/// message text keeps the terminal's default color. Redirected or piped
/// output and NO_COLOR / TERM=dumb stay plain, which keeps logs and golden
/// comparisons byte-stable.
void printSeverityLabel(std::string_view severity);

/// True when @a diagnostics contains at least one error.
bool hasErrors(const slang::Diagnostics& diagnostics);

} // namespace mhdlc
