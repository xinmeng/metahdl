#include "mhdlc/frontend/frontend.hh"

#include <cstdio>
#include <fstream>
#include <iterator>
#include <stdexcept>
#include <string_view>

#include "slang/diagnostics/DiagnosticEngine.h"

namespace mhdlc {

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
  auto appendTrivia = [](std::string& out, const slang::parsing::Token& token) {
    bool hasWhitespace = false;
    for (const auto& trivia : token.trivia()) {
      switch (trivia.kind) {
        case slang::parsing::TriviaKind::Whitespace:
        case slang::parsing::TriviaKind::EndOfLine:
          hasWhitespace = true;
          out += trivia.getRawText();
          break;
        case slang::parsing::TriviaKind::LineComment:
        case slang::parsing::TriviaKind::BlockComment:
          out += trivia.getRawText();
          break;
        default:
          break;
      }
    }
    return hasWhitespace;
  };

  std::string result;
  bool first = true;
  while (true) {
    slang::parsing::Token token = preprocessor.next();
    if (token.kind == slang::parsing::TokenKind::EndOfFile) {
      // Keep trailing comments / the final newline so the preserved file is a
      // faithful text rendition of the expansion.
      appendTrivia(result, token);
      break;
    }

    const bool hadWhitespace = appendTrivia(result, token);
    // Expansion can concatenate tokens whose trivia carries no separating
    // whitespace; keep the text readable without changing the token stream.
    if (!first && !hadWhitespace)
      result.push_back(' ');
    result += token.rawText();
    first = false;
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
    std::fprintf(stderr, "%s: %s [%s]\n", std::string(severityText).c_str(),
                 engine.formatMessage(diagnostic).c_str(),
                 std::string(slang::toString(diagnostic.code)).c_str());
  }
}

} // namespace mhdlc
