#include "mhdlc/frontend/frontend.hh"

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

ParsedMetaHDLFile::ParsedMetaHDLFile(std::string path, std::string text,
                                     const Options& opt) :
    path_(std::move(path)), text_(std::move(text)), opt_(opt) {
  // The display name controls slang's dialect detection; it must keep the
  // .mhdl suffix. Include paths and -D macros are handed to the preprocessor so
  // `include and `ifdef behave like the legacy compiler.
  //
  // Disable slang's "proximate" file names: without this, diagnostics and the
  // `-CL` / `line` paths are rendered relative to the current directory (e.g.
  // `../../..` from the build directory), which is not a stable reference back
  // to the source. The driver already passes the resolved source path.
  sourceManager_.setDisableProximatePaths(true);
  slang::SourceBuffer buffer = sourceManager_.assignText(path_, text_);

  slang::Bag ppOptions;
  slang::parsing::PreprocessorOptions preprocessorOptions;
  preprocessorOptions.predefines = opt.defines;
  for (const auto& include : opt.includePaths)
    preprocessorOptions.additionalIncludePaths.emplace_back(include);
  ppOptions.set(preprocessorOptions);

  preprocessor_ = std::make_unique<slang::parsing::Preprocessor>(
      sourceManager_, alloc_, diagnostics_, ppOptions);
  preprocessor_->pushSource(buffer);

  slang::Bag parserOptions;
  parserOptions.set(slang::parsing::ParserOptions{.metaHDLMode = true});
  parser_ = std::make_unique<slang::parsing::Parser>(*preprocessor_, parserOptions);
}

std::unique_ptr<ParsedMetaHDLFile> ParsedMetaHDLFile::parse(const std::string& path,
                                                            const Options& opt) {
  std::ifstream input(path, std::ios::binary);
  if (!input)
    throw std::runtime_error("cannot read source file '" + path + "'");
  std::string text{std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()};

  auto parsed = std::unique_ptr<ParsedMetaHDLFile>(
      new ParsedMetaHDLFile(path, std::move(text), opt));
  auto& unit = parsed->parser_->parseMetaHDLCompilationUnit();
  parsed->unit_ = &unit;
  if (unit.members.size() == 1 &&
      unit.members[0]->kind == slang::syntax::SyntaxKind::MetaHDLModule)
    parsed->module_ = &unit.members[0]->as<slang::syntax::MetaHDLModuleSyntax>();
  return parsed;
}

bool ParsedMetaHDLFile::hasErrors() const { return mhdlc::hasErrors(diagnostics_); }

std::string ParsedMetaHDLFile::postProcessedText() const {
  // Use a private set of slang objects: the second preprocessor must not append
  // diagnostics to this file's parse or disturb its SourceManager.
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

  slang::parsing::Preprocessor preprocessor(sourceManager, alloc, diagnostics, ppOptions);
  preprocessor.pushSource(sourceManager.assignText(path_, text_));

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
  const bool lineDirectives = opt_.lineDirective && !opt_.noLineDirective;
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
      std::fputs("slang-mhdlc: ", stderr);
    printSeverityLabel(severityText);
    std::fprintf(stderr, ": %s [%s]\n",
                 engine.formatMessage(diagnostic).c_str(),
                 std::string(slang::toString(diagnostic.code)).c_str());
  }
}

} // namespace mhdlc
