#include "mhdlc/frontend/frontend.hh"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <iterator>
#include <stdexcept>
#include <string_view>
#include <unistd.h>

#include "slang/diagnostics/DiagnosticEngine.h"

namespace mhdlc {

namespace {

bool colorDiagnosticsEnabled() {
  static const bool enabled = [] {
    if (std::getenv("NO_COLOR") != nullptr)
      return false;
    if (const char* term = std::getenv("TERM");
        term && std::string_view(term) == "dumb")
      return false;
    return ::isatty(STDERR_FILENO) != 0;
  }();
  return enabled;
}

} // namespace

void printSeverityLabel(std::string_view severity) {
  const char* color = nullptr;
  if (severity == "error")
    color = "\x1b[1;38;5;203m";
  else if (severity == "warning")
    color = "\x1b[1;38;5;214m";
  else if (severity == "note")
    color = "\x1b[38;5;110m";
  else if (severity == "fatal")
    color = "\x1b[1;38;5;198m";
  if (color && colorDiagnosticsEnabled())
    std::fprintf(stderr, "%s%.*s\x1b[0m", color,
                 static_cast<int>(severity.size()), severity.data());
  else
    std::fprintf(stderr, "%.*s", static_cast<int>(severity.size()),
                 severity.data());
}

namespace {

/// Leading comment lines attached to an include directive, starting at a line
/// boundary. The preprocessor drops the directive's trivia together with the
/// directive, so preserve mode re-attaches these comments when it replays the
/// line. Empty when the directive has no leading comment.
std::string includeLeadingComments(const slang::parsing::Token& directive) {
  std::string text;
  bool hasComment = false;
  for (const auto& trivia : directive.trivia()) {
    if (trivia.kind == slang::parsing::TriviaKind::LineComment ||
        trivia.kind == slang::parsing::TriviaKind::BlockComment)
      hasComment = true;
    text += trivia.getRawText();
  }
  if (!hasComment)
    return {};
  // CRLF sources leave the carriage return in the comment trivia; drop it so
  // the replayed directive does not mix line endings into the generated SV.
  text.erase(std::remove(text.begin(), text.end(), '\r'), text.end());
  size_t begin = 0;
  while (begin < text.size() && (text[begin] == ' ' || text[begin] == '\t' ||
                                 text[begin] == '\r' || text[begin] == '\n'))
    ++begin;
  return text.substr(begin);
}

/// Serializes the tokens produced by @a preprocessor for the source buffer
/// pushed into it last: printable trivia, token raw text and, optionally,
/// `line directives anchored to the source. Drains the preprocessor to
/// EndOfFile.
std::string renderExpandedOutput(slang::parsing::Preprocessor& preprocessor,
                                 slang::SourceManager& sourceManager,
                                 bool lineDirectives) {
  // Only printable trivia is emitted. Directives (including the MetaHDL `let`,
  // `for`, `if`, ... forms) and skipped tokens are preprocessor bookkeeping
  // whose raw text is empty; disabled branches must not reappear either.
  std::string result;
  size_t outputLine = 1;
  auto appendText = [&result, &outputLine](std::string_view text) {
    result += text;
    for (char c : text) {
      if (c == '\n')
        ++outputLine;
    }
  };
  auto appendTrivia = [&appendText](const slang::parsing::Token& token) {
    bool hasWhitespace = false;
    for (const auto& trivia : token.trivia()) {
      switch (trivia.kind) {
        case slang::parsing::TriviaKind::Whitespace:
        case slang::parsing::TriviaKind::EndOfLine:
          hasWhitespace = true;
          appendText(trivia.getRawText());
          break;
        case slang::parsing::TriviaKind::LineComment:
        case slang::parsing::TriviaKind::BlockComment:
          appendText(trivia.getRawText());
          break;
        default:
          break;
      }
    }
    return hasWhitespace;
  };

  // `-CL` anchors the preserved expansion to the original source, using the
  // same directive shape as the generated SystemVerilog. A directive is
  // emitted for the first token and whenever the emitted text no longer lines
  // up with the token's source line (loop replay, include files, skipped
  // directives). `-L` disables them, matching generated-output behavior.
  bool wroteToken = false;
  std::string lastFile;

  bool first = true;
  while (true) {
    slang::parsing::Token token = preprocessor.next();
    if (token.kind == slang::parsing::TokenKind::EndOfFile) {
      // Keep trailing comments / the final newline so the preserved file is a
      // faithful text rendition of the expansion.
      appendTrivia(token);
      break;
    }

    const bool hadWhitespace = appendTrivia(token);
    bool wroteLineDirective = false;
    if (lineDirectives && token.location().valid()) {
      const slang::SourceLocation location = token.location();
      const size_t sourceLine = sourceManager.getLineNumber(location);
      const std::string_view sourceFile = sourceManager.getFileName(location);
      if (!wroteToken || sourceFile != lastFile || outputLine != sourceLine) {
        if (!result.empty() && result.back() != '\n')
          appendText("\n");
        appendText("`line ");
        appendText(std::to_string(sourceLine));
        appendText(" \"");
        appendText(sourceFile);
        appendText("\" 0\n");
        // The directive maps the next physical line to sourceLine; keep the
        // running comparison in that coordinate space.
        outputLine = sourceLine;
        lastFile = sourceFile;
        wroteLineDirective = true;
      }
    }

    // Expansion can concatenate tokens whose trivia carries no separating
    // whitespace; keep the text readable without changing the token stream.
    if (!first && !hadWhitespace && !wroteLineDirective)
      appendText(" ");
    appendText(token.rawText());
    first = false;
    wroteToken = true;
  }
  return result;
}

} // namespace

MetaHDLCompileSession::MetaHDLCompileSession(const Options& opt) : opt_(opt) {
  // The display name controls slang's dialect detection; it must keep the
  // .mhdl suffix. Include paths and -D macros are handed to the preprocessor so
  // `include and `ifdef behave like the legacy compiler.
  //
  // Disable slang's "proximate" file names: without this, diagnostics and the
  // `-CL` / `line` paths are rendered relative to the current directory (e.g.
  // `../../..` from the build directory), which is not a stable reference back
  // to the source. The driver already passes the resolved source path.
  sourceManager_.setDisableProximatePaths(true);

  slang::Bag ppOptions;
  slang::parsing::PreprocessorOptions preprocessorOptions;
  preprocessorOptions.predefines = opt_.defines;
  for (const auto& include : opt_.includePaths)
    preprocessorOptions.additionalIncludePaths.emplace_back(include);
  ppOptions.set(preprocessorOptions);

  preprocessor_ = std::make_unique<slang::parsing::Preprocessor>(
      sourceManager_, alloc_, diagnostics_, ppOptions);
}

std::unique_ptr<ParsedMetaHDLFile> MetaHDLCompileSession::parseFile(
    const std::string& path) {
  std::ifstream input(path, std::ios::binary);
  if (!input)
    throw std::runtime_error("cannot read source file '" + path + "'");
  std::string text{std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()};

  auto parsed = std::unique_ptr<ParsedMetaHDLFile>(
      new ParsedMetaHDLFile(path, std::move(text), *this));

  slang::SourceBuffer buffer = sourceManager_.assignText(parsed->path_, parsed->text_);
  parsed->rootBuffer_ = buffer;
  const size_t firstDiagnostic = diagnostics_.size();
  preprocessor_->pushSource(buffer);

  slang::Bag parserOptions;
  parserOptions.set(slang::parsing::ParserOptions{.metaHDLMode = true});
  slang::parsing::Parser parser(*preprocessor_, parserOptions);
  auto& unit = parser.parseMetaHDLCompilationUnit();
  parsed->unit_ = &unit;
  if (unit.members.size() == 1 &&
      unit.members[0]->kind == slang::syntax::SyntaxKind::MetaHDLModule)
    parsed->module_ = &unit.members[0]->as<slang::syntax::MetaHDLModuleSyntax>();

  // The shared preprocessor accumulates diagnostics for the whole invocation;
  // expose the slice produced while this file was parsed.
  for (size_t i = firstDiagnostic; i < diagnostics_.size(); ++i)
    parsed->diagnostics_.push_back(diagnostics_[i]);

  // Metadata covers the includes encountered while parsing this file only, in
  // processing order. Keep every directive (including nested ones): lowering
  // decides per directive whether it is preserved, and a preserved parent
  // suppresses the content pulled in by its nested includes as well.
  auto metadata = preprocessor_->getMetadata();
  for (const auto& include : metadata.includeDirectives) {
    if (!include.syntax)
      continue;
    const slang::SourceLocation location = include.syntax->directive.location();
    if (!location.valid())
      continue;
    std::string_view spelling = include.syntax->fileName.rawText();
    std::string text("`include ");
    if (!spelling.empty() && (spelling.front() == '"' || spelling.front() == '<'))
      text.append(spelling);
    else
      text += '"' + std::string(include.path) + '"';
    parsed->includes_.push_back(
        IncludeEvent{location.offset(), std::move(text),
                     includeLeadingComments(include.syntax->directive),
                     location.buffer(), include.buffer.id});
  }

  if (opt_.preservePostppFile) {
    parsed->postppText_ = renderPostProcessed(parsed->path_, parsed->text_);
    parsed->hasPostppText_ = true;
  }
  return parsed;
}

std::string MetaHDLCompileSession::renderPostProcessed(std::string_view name,
                                                       std::string_view text) {
  if (!postppPreprocessor_) {
    postppSourceManager_.setDisableProximatePaths(true);
    slang::Bag ppOptions;
    slang::parsing::PreprocessorOptions preprocessorOptions;
    preprocessorOptions.predefines = opt_.defines;
    for (const auto& include : opt_.includePaths)
      preprocessorOptions.additionalIncludePaths.emplace_back(include);
    ppOptions.set(preprocessorOptions);
    postppPreprocessor_ = std::make_unique<slang::parsing::Preprocessor>(
        postppSourceManager_, postppAlloc_, postppDiagnostics_, ppOptions);
  }
  // The shadow chain consumes every parsed file in the same order as the real
  // session, so the dump of a later file sees the earlier files' macros.
  auto buffer = postppSourceManager_.assignText(name, text);
  postppPreprocessor_->pushSource(buffer);
  return renderExpandedOutput(*postppPreprocessor_, postppSourceManager_,
                              opt_.lineDirective && !opt_.noLineDirective);
}

ParsedMetaHDLFile::ParsedMetaHDLFile(std::string path, std::string text,
                                     MetaHDLCompileSession& session) :
    session_(&session), path_(std::move(path)), text_(std::move(text)),
    opt_(session.options()) {}

std::unique_ptr<ParsedMetaHDLFile> ParsedMetaHDLFile::parse(const std::string& path,
                                                            const Options& opt) {
  auto session = std::make_unique<MetaHDLCompileSession>(opt);
  auto file = session->parseFile(path);
  file->ownedSession_ = std::move(session);
  return file;
}

bool ParsedMetaHDLFile::hasErrors() const { return mhdlc::hasErrors(diagnostics_); }

std::string ParsedMetaHDLFile::postProcessedText() const {
  if (hasPostppText_)
    return postppText_;

  // No session capture (private session built without the flag): rebuild an
  // isolated pipeline that must not disturb this file's parse or diagnostics.
  slang::SourceManager sourceManager;
  sourceManager.setDisableProximatePaths(true);
  slang::BumpAllocator alloc;
  slang::Diagnostics diagnostics;

  slang::Bag ppOptions;
  slang::parsing::PreprocessorOptions preprocessorOptions;
  preprocessorOptions.predefines = opt_.defines;
  for (const auto& include : opt_.includePaths)
    preprocessorOptions.additionalIncludePaths.emplace_back(include);
  ppOptions.set(preprocessorOptions);

  slang::parsing::Preprocessor preprocessor(sourceManager, alloc, diagnostics,
                                            ppOptions);
  preprocessor.pushSource(sourceManager.assignText(path_, text_));
  return renderExpandedOutput(preprocessor, sourceManager,
                              opt_.lineDirective && !opt_.noLineDirective);
}

std::string formatSourceLocation(const slang::SourceManager& sourceManager,
                                 slang::SourceLocation location) {
  if (!location.valid())
    return {};
  std::string result(sourceManager.getFileName(location));
  result += ':';
  result += std::to_string(sourceManager.getLineNumber(location));
  result += ':';
  result += std::to_string(sourceManager.getColumnNumber(location));
  return result;
}

bool hasErrors(const slang::Diagnostics& diagnostics) {
  for (const auto& diagnostic : diagnostics) {
    if (diagnostic.isError())
      return true;
  }
  return false;
}

void printSlangDiagnostics(const slang::SourceManager& sourceManager,
                           const slang::Diagnostics& diagnostics) {
  slang::DiagnosticEngine engine(sourceManager);
  for (const auto& diagnostic : diagnostics) {
    const slang::DiagnosticSeverity severity =
        engine.getSeverity(diagnostic.code, diagnostic.location);
    if (severity == slang::DiagnosticSeverity::Ignored)
      continue;

    std::string_view severityText;
    switch (severity) {
      case slang::DiagnosticSeverity::Note:
        severityText = "note";
        break;
      case slang::DiagnosticSeverity::Warning:
        severityText = "warning";
        break;
      case slang::DiagnosticSeverity::Error:
        severityText = "error";
        break;
      case slang::DiagnosticSeverity::Fatal:
        severityText = "fatal";
        break;
      case slang::DiagnosticSeverity::Ignored:
        continue;
    }

    const std::string location = formatSourceLocation(sourceManager, diagnostic.location);
    if (!location.empty())
      std::fprintf(stderr, "%s: ", location.c_str());
    else
      std::fputs("mhdlc: ", stderr);
    printSeverityLabel(severityText);
    std::fprintf(stderr, ": %s [%s]\n",
                 engine.formatMessage(diagnostic).c_str(),
                 std::string(slang::toString(diagnostic.code)).c_str());
  }
}

} // namespace mhdlc
