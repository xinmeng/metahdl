#include "mhdlc/frontend/frontend.hh"

#include <algorithm>
#include <cctype>
#include <fstream>
#include <iterator>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>

#include "slang/diagnostics/DiagnosticEngine.h"

#include "mhdlc/output.hh"

namespace mhdlc {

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
  if (color)
    screenWriteColored(color, severity, screenColorsEnabled());
  else
    screenWrite(severity);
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

bool isTokenIdentStart(unsigned char c) {
  return std::isalpha(c) != 0 || c == '_' || c == '$';
}

bool isTokenIdentChar(unsigned char c) {
  return std::isalnum(c) != 0 || c == '_' || c == '$';
}

bool isBasedBaseChar(char c) {
  switch (c) {
    case 'b':
    case 'B':
    case 'o':
    case 'O':
    case 'd':
    case 'D':
    case 'h':
    case 'H':
      return true;
    default:
      return false;
  }
}

bool extractMacroInvocationAt(const slang::SourceManager& sourceManager,
                              slang::SourceLocation fileLocation, std::string& out);

/// Extracts the source text of the token starting at @a fileLocation for the
/// `expected ..., but got '<token>'` diagnostic suffix. Returns false when the
/// location is not in a file buffer or has no source text. When
/// @a restrictToLine is set (used for macro-expansion original locations), a
/// line ending before any token is reported as "end of file" instead of
/// scanning into the next source line.
bool extractTokenFromFileLocation(const slang::SourceManager& sourceManager,
                                  slang::SourceLocation fileLocation,
                                  std::string& out, bool restrictToLine = false) {
  if (!fileLocation.valid() || !sourceManager.isFileLoc(fileLocation))
    return false;

  std::string_view text = sourceManager.getSourceText(fileLocation.buffer());
  if (text.empty())
    return false;
  // SourceManager buffers carry a trailing NUL sentinel.
  if (text.back() == '\0')
    text.remove_suffix(1);

  const size_t size = text.size();
  size_t pos = fileLocation.offset();

  // Skip whitespace and comments before the token.
  while (pos < size) {
    const char c = text[pos];
    if (c == '\0')
      break;
    if (restrictToLine && (c == '\n' || c == '\r'))
      break;
    if (c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f' || c == '\v') {
      ++pos;
      continue;
    }
    if (c == '/' && pos + 1 < size && text[pos + 1] == '/') {
      pos += 2;
      while (pos < size && text[pos] != '\n' && text[pos] != '\r' && text[pos] != '\0')
        ++pos;
      continue;
    }
    if (c == '/' && pos + 1 < size && text[pos + 1] == '*') {
      pos += 2;
      while (pos + 1 < size && text[pos] != '\0' &&
             !(text[pos] == '*' && text[pos + 1] == '/')) {
        if (restrictToLine && (text[pos] == '\n' || text[pos] == '\r'))
          break;
        ++pos;
      }
      if (pos + 1 < size && text[pos] == '*' && text[pos + 1] == '/')
        pos += 2;
      else if (restrictToLine && pos < size &&
               (text[pos] == '\n' || text[pos] == '\r'))
        break;
      else
        pos = size;
      continue;
    }
    break;
  }

  if (pos >= size || text[pos] == '\0' ||
      (restrictToLine && (text[pos] == '\n' || text[pos] == '\r'))) {
    out = "end of file";
    return true;
  }

  const size_t start = pos;
  const char first = text[pos];
  const unsigned char firstUnsigned = static_cast<unsigned char>(first);

  if (first == '`') {
    // Macro or compiler directive invocation: keep the full spelling
    // (backtick, name and optional argument list) so an undefined macro never
    // degrades to a lone backtick. A bare backtick is not a token.
    return extractMacroInvocationAt(
        sourceManager, fileLocation + (pos - fileLocation.offset()), out);
  }
  if (isTokenIdentStart(firstUnsigned)) {
    ++pos;
    while (pos < size && isTokenIdentChar(static_cast<unsigned char>(text[pos])))
      ++pos;
  }
  else if (first == '\\') {
    // Escaped identifier: runs until whitespace.
    ++pos;
    while (pos < size && text[pos] != ' ' && text[pos] != '\t' &&
           text[pos] != '\n' && text[pos] != '\r' && text[pos] != '\f' &&
           text[pos] != '\v' && text[pos] != '\0')
      ++pos;
  }
  else if (first == '"') {
    ++pos;
    while (pos < size) {
      const char c = text[pos];
      if (c == '\\' && pos + 1 < size) {
        pos += 2;
        continue;
      }
      if (c == '"') {
        ++pos;
        break;
      }
      if (c == '\n' || c == '\r' || c == '\0')
        break;
      ++pos;
    }
  }
  else if (first == '\'' || std::isdigit(firstUnsigned) != 0) {
    if (first == '\'') {
      size_t p = pos + 1;
      if (p < size && (text[p] == 's' || text[p] == 'S'))
        ++p;
      if (p < size && isBasedBaseChar(text[p])) {
        ++p;
        while (p < size && (std::isalnum(static_cast<unsigned char>(text[p])) != 0 ||
                            text[p] == '_' || text[p] == '?'))
          ++p;
        pos = p;
      }
      else if (p < size && (text[p] == '0' || text[p] == '1' || text[p] == 'x' ||
                            text[p] == 'X' || text[p] == 'z' || text[p] == 'Z')) {
        pos = p + 1;
      }
      else {
        ++pos;
      }
    }
    else {
      while (pos < size && (std::isdigit(static_cast<unsigned char>(text[pos])) != 0 ||
                            text[pos] == '_'))
        ++pos;
      if (pos < size && text[pos] == '\'') {
        ++pos;
        size_t basePos = pos;
        if (basePos < size && (text[basePos] == 's' || text[basePos] == 'S'))
          ++basePos;
        if (basePos < size && isBasedBaseChar(text[basePos])) {
          pos = basePos + 1;
          while (pos < size &&
                 (std::isalnum(static_cast<unsigned char>(text[pos])) != 0 ||
                  text[pos] == '_' || text[pos] == '?'))
            ++pos;
        }
      }
      else {
        if (pos + 1 < size && text[pos] == '.' &&
            std::isdigit(static_cast<unsigned char>(text[pos + 1])) != 0) {
          ++pos;
          while (pos < size &&
                 (std::isdigit(static_cast<unsigned char>(text[pos])) != 0 ||
                  text[pos] == '_'))
            ++pos;
        }
        if (pos < size && (text[pos] == 'e' || text[pos] == 'E')) {
          size_t expPos = pos + 1;
          if (expPos < size && (text[expPos] == '+' || text[expPos] == '-'))
            ++expPos;
          if (expPos < size &&
              std::isdigit(static_cast<unsigned char>(text[expPos])) != 0) {
            pos = expPos;
            while (pos < size &&
                   (std::isdigit(static_cast<unsigned char>(text[pos])) != 0 ||
                    text[pos] == '_'))
              ++pos;
          }
        }
        // Time literal suffix, e.g. 10ns / 5ps / 1step.
        static constexpr std::string_view timeUnits[] = {"step", "ms", "us",
                                                         "ns",   "ps", "fs", "s"};
        for (std::string_view unit : timeUnits) {
          if (text.substr(pos, unit.size()) == unit) {
            const size_t after = pos + unit.size();
            if (after >= size || !isTokenIdentChar(static_cast<unsigned char>(text[after]))) {
              pos = after;
              break;
            }
          }
        }
      }
    }
  }
  else {
    // Ordered longest first so 4-character operators win over their 3- and
    // 2-character prefixes (<<<= before <<< before <<= before <<).
    static constexpr std::string_view longestOperators[] = {
        "<<<=", ">>>=", "<<<",  ">>>",  "->>",  "<<=",  ">>=",  "===", "!==",
        "::",   "<=",   ">=",   "==",   "!=",   "&&",   "||",   "<<",  ">>",
        "++",   "--",   "+=",   "-=",   "*=",   "/=",   "%=",   "&=",  "|=",
        "^=",   "->",   "=>",   "**",   "~&",   "~|",   "~^",   "^~"};
    bool matched = false;
    for (std::string_view op : longestOperators) {
      if (text.substr(pos, op.size()) == op) {
        pos += op.size();
        matched = true;
        break;
      }
    }
    if (!matched) {
      // Single character; keep a multi-byte UTF-8 sequence together.
      size_t length = 1;
      if ((firstUnsigned & 0xE0) == 0xC0)
        length = 2;
      else if ((firstUnsigned & 0xF0) == 0xE0)
        length = 3;
      else if ((firstUnsigned & 0xF8) == 0xF0)
        length = 4;
      pos = std::min(size, pos + length);
    }
  }

  out.assign(text.substr(start, pos - start));
  for (char& c : out) {
    if (c == '\r' || c == '\n' || c == '\t')
      c = ' ';
  }
  return true;
}

/// Extracts the full macro invocation spelling (backtick, macro name and
/// optional argument list) at @a fileLocation. Used as a fallback when the
/// macro-expanded token has no original source location we can resolve to a
/// real token.
bool extractMacroInvocationAt(const slang::SourceManager& sourceManager,
                              slang::SourceLocation fileLocation, std::string& out) {
  if (!fileLocation.valid() || !sourceManager.isFileLoc(fileLocation))
    return false;
  std::string_view text = sourceManager.getSourceText(fileLocation.buffer());
  if (text.empty())
    return false;
  if (text.back() == '\0')
    text.remove_suffix(1);

  const size_t size = text.size();
  size_t pos = fileLocation.offset();
  while (pos < size && (text[pos] == ' ' || text[pos] == '\t' ||
                        text[pos] == '\n' || text[pos] == '\r' ||
                        text[pos] == '\f' || text[pos] == '\v'))
    ++pos;
  if (pos >= size || text[pos] != '`')
    return false;

  size_t end = pos + 1;
  while (end < size && isTokenIdentChar(static_cast<unsigned char>(text[end])))
    ++end;
  if (end == pos + 1)
    return false;

  // Keep an argument list together with the invocation, e.g. `BAD(x, y).
  if (end < size && text[end] == '(') {
    size_t p = end;
    size_t depth = 0;
    while (p < size) {
      const char c = text[p];
      if (c == '"') {
        ++p;
        while (p < size) {
          if (text[p] == '\\' && p + 1 < size) {
            p += 2;
            continue;
          }
          if (text[p] == '"') {
            ++p;
            break;
          }
          if (text[p] == '\n' || text[p] == '\r')
            break;
          ++p;
        }
        continue;
      }
      if (c == '/' && p + 1 < size && text[p + 1] == '/') {
        p += 2;
        while (p < size && text[p] != '\n' && text[p] != '\r')
          ++p;
        continue;
      }
      if (c == '/' && p + 1 < size && text[p + 1] == '*') {
        p += 2;
        while (p + 1 < size && !(text[p] == '*' && text[p + 1] == '/'))
          ++p;
        p = p + 1 < size ? p + 2 : size;
        continue;
      }
      if (c == '(') {
        ++depth;
      }
      else if (c == ')') {
        --depth;
        if (depth == 0) {
          ++p;
          end = p;
          break;
        }
      }
      ++p;
    }
  }

  out.assign(text.substr(pos, end - pos));
  for (char& c : out) {
    if (c == '\r' || c == '\n' || c == '\t')
      c = ' ';
  }
  return true;
}

/// True when only spaces/tabs precede @a fileLocation on its line, so it is
/// the first token of that line.
bool isFirstTokenOnLine(const slang::SourceManager& sourceManager,
                        slang::SourceLocation fileLocation) {
  if (!fileLocation.valid() || !sourceManager.isFileLoc(fileLocation))
    return false;
  std::string_view text = sourceManager.getSourceText(fileLocation.buffer());
  if (text.empty())
    return false;
  if (text.back() == '\0')
    text.remove_suffix(1);
  size_t pos = std::min(fileLocation.offset(), text.size());
  while (pos > 0) {
    const char c = text[pos - 1];
    if (c == '\n' || c == '\r')
      return true;
    if (c != ' ' && c != '\t')
      return false;
    --pos;
  }
  return true;
}

/// Extracts the source text of the token at @a location for the
/// `expected ..., but got '<token>'` diagnostic suffix. Returns false when no
/// suitable token text can be found (the caller leaves the message intact).
bool extractTokenAt(const slang::SourceManager& sourceManager,
                    slang::SourceLocation location, std::string& out) {
  if (!location.valid())
    return false;
  if (sourceManager.isFileLoc(location))
    return extractTokenFromFileLocation(sourceManager, location, out);

  // Locations inside a macro expansion point at a synthetic buffer without
  // source text. Prefer the original token in the macro definition (or the
  // substituted argument), which names the actual unexpected token such as
  // the `;` produced by `define BAD ;`.
  const slang::SourceLocation original = sourceManager.getFullyOriginalLoc(location);
  if (extractTokenFromFileLocation(sourceManager, original, out,
                                   /*restrictToLine=*/true) &&
      out != "`") {
    if (out == "end of file") {
      // Preserve the invocation-naming fallback when the expansion site
      // itself starts a source line (e.g. a line containing only `BAD).
      const slang::SourceLocation expansion = sourceManager.getFullyExpandedLoc(location);
      std::string invocation;
      if (isFirstTokenOnLine(sourceManager, expansion) &&
          extractMacroInvocationAt(sourceManager, expansion, invocation)) {
        out = invocation;
        return true;
      }
    }
    return true;
  }

  // Fallback: name the macro invocation at the expansion site instead of the
  // lone backtick. Never emit a single backtick as the token.
  const slang::SourceLocation expansion = sourceManager.getFullyExpandedLoc(location);
  if (extractMacroInvocationAt(sourceManager, expansion, out))
    return true;
  out.clear();
  return false;
}

/// Appends `, but got '<token>'` to expected-style parser messages that do
/// not already name the unexpected token.
std::string formatDiagnosticMessage(const slang::SourceManager& sourceManager,
                                    const slang::Diagnostic& diagnostic,
                                    const slang::DiagnosticEngine& engine) {
  std::string message = engine.formatMessage(diagnostic);
  if (message.rfind("expected ", 0) == 0 &&
      message.find(" in constant ") == std::string::npos &&
      message.find("but got") == std::string::npos) {
    std::string token;
    if (extractTokenAt(sourceManager, diagnostic.location, token)) {
      message += ", but got '";
      message += token;
      message += '\'';
    }
  }
  return message;
}

/// A `protect` / `endprotect` directive word found outside comments and
/// strings. Offsets refer to the original file text.
struct ProtectDirective {
  enum class Kind { Start, End };
  Kind kind = Kind::Start;
  size_t offset = 0;
  size_t endOffset = 0;
};

/// True when only spaces/tabs precede @a offset on its line, so the directive
/// is a line-leading directive (the supported `protect` form).
bool protectDirectiveAtLineStart(std::string_view text, size_t offset) {
  size_t pos = offset;
  while (pos > 0) {
    const char c = text[pos - 1];
    if (c == '\n')
      break;
    if (c != ' ' && c != '\t')
      return false;
    --pos;
  }
  return true;
}

/// Matches `word` right after the backtick at @a backtick and requires a word
/// boundary after it (so `protect` does not match `protected`).
bool matchProtectDirectiveWord(std::string_view text, size_t backtick,
                               std::string_view word, size_t& endOffset) {
  const size_t wordStart = backtick + 1;
  if (wordStart + word.size() > text.size())
    return false;
  if (text.substr(wordStart, word.size()) != word)
    return false;
  endOffset = wordStart + word.size();
  if (endOffset < text.size() &&
      isTokenIdentChar(static_cast<unsigned char>(text[endOffset])))
    return false;
  return true;
}

/// Finds the next line-leading `protect or `endprotect directive word at or
/// after @a start, skipping line comments, block comments and double-quoted
/// strings so commented/textual directives are ignored.
bool findProtectDirective(std::string_view text, size_t start,
                          ProtectDirective& result) {
  const size_t size = text.size();
  size_t pos = start;
  while (pos < size) {
    const char c = text[pos];
    if (c == '/' && pos + 1 < size && text[pos + 1] == '/') {
      pos += 2;
      while (pos < size && text[pos] != '\n' && text[pos] != '\r')
        ++pos;
      continue;
    }
    if (c == '/' && pos + 1 < size && text[pos + 1] == '*') {
      pos += 2;
      while (pos + 1 < size && !(text[pos] == '*' && text[pos + 1] == '/'))
        ++pos;
      pos = pos + 1 < size ? pos + 2 : size;
      continue;
    }
    if (c == '"') {
      ++pos;
      while (pos < size) {
        if (text[pos] == '\\' && pos + 1 < size) {
          pos += 2;
          continue;
        }
        if (text[pos] == '"') {
          ++pos;
          break;
        }
        if (text[pos] == '\n' || text[pos] == '\r')
          break;
        ++pos;
      }
      continue;
    }
    if (c == '`' && protectDirectiveAtLineStart(text, pos)) {
      size_t endOffset = 0;
      if (matchProtectDirectiveWord(text, pos, "protect", endOffset)) {
        result = ProtectDirective{ProtectDirective::Kind::Start, pos, endOffset};
        return true;
      }
      if (matchProtectDirectiveWord(text, pos, "endprotect", endOffset)) {
        result = ProtectDirective{ProtectDirective::Kind::End, pos, endOffset};
        return true;
      }
    }
    ++pos;
  }
  return false;
}

/// Finds the first `endprotect directive after @a start; nested `protect
/// words inside the protected text do not affect where the block closes.
bool findEndProtectDirective(std::string_view text, size_t start,
                             ProtectDirective& result) {
  ProtectDirective directive;
  size_t pos = start;
  while (findProtectDirective(text, pos, directive)) {
    if (directive.kind == ProtectDirective::Kind::End) {
      result = directive;
      return true;
    }
    pos = directive.endOffset;
  }
  return false;
}

/// Rewrites paired `protect ... `endprotect blocks as `rawcode` blocks by
/// inserting `rawcode` at the start of the protect line and `endrawcode` at
/// the end of the endprotect line. No line is added or removed, so following
/// lines keep their numbers; the raw text captures the original block byte for
/// byte, including both directives. Unmatched directives are left untouched so
/// the existing UnknownDirective diagnostic still fires.
std::string transformProtectBlocks(std::string_view text,
                                   std::vector<ProtectBlockInfo>& blocks) {
  std::vector<size_t> lineStarts{0};
  for (size_t i = 0; i < text.size(); ++i) {
    if (text[i] == '\n')
      lineStarts.push_back(i + 1);
  }
  auto locate = [&lineStarts](size_t offset) {
    const auto it = std::upper_bound(lineStarts.begin(), lineStarts.end(), offset);
    const size_t line = static_cast<size_t>(it - lineStarts.begin());
    return std::pair<int, int>{static_cast<int>(line),
                               static_cast<int>(offset - lineStarts[line - 1] + 1)};
  };

  std::vector<std::pair<size_t, std::string>> insertions;
  size_t pos = 0;
  ProtectDirective directive;
  while (findProtectDirective(text, pos, directive)) {
    if (directive.kind == ProtectDirective::Kind::End) {
      pos = directive.endOffset;
      continue;
    }
    ProtectDirective endDirective;
    if (!findEndProtectDirective(text, directive.endOffset, endDirective)) {
      pos = directive.endOffset;
      continue;
    }

    // Insert at the very start of the protect line so the original leading
    // whitespace and directive become the raw content.
    size_t lineStart = directive.offset;
    while (lineStart > 0 && text[lineStart - 1] != '\n')
      --lineStart;
    insertions.emplace_back(lineStart, "rawcode");

    // Insert at the end of the endprotect line, before the line terminator
    // (or at EOF). For CRLF lines the insertion goes after `\r` and before
    // `\n` so the raw text keeps the block's trailing CR byte.
    size_t lineEnd = endDirective.endOffset;
    while (lineEnd < text.size() && text[lineEnd] != '\n' && text[lineEnd] != '\r')
      ++lineEnd;
    if (lineEnd < text.size() && text[lineEnd] == '\r')
      ++lineEnd;
    insertions.emplace_back(lineEnd, "endrawcode");

    const auto [startLine, startColumn] = locate(directive.offset);
    const auto [endLine, endColumn] = locate(endDirective.offset);
    blocks.push_back(ProtectBlockInfo{startLine, startColumn, endLine, endColumn});
    pos = endDirective.endOffset;
  }

  if (insertions.empty())
    return std::string(text);

  std::sort(insertions.begin(), insertions.end(),
            [](const auto& lhs, const auto& rhs) { return lhs.first < rhs.first; });
  std::string output;
  output.reserve(text.size() + insertions.size() * 8);
  size_t cursor = 0;
  for (const auto& [offset, replacement] : insertions) {
    output.append(text.data() + cursor, offset - cursor);
    output += replacement;
    cursor = offset;
  }
  output.append(text.data() + cursor, text.size() - cursor);
  return output;
}

/// Collects the 1-based start lines of `rawcode` nodes that were parsed from
/// @a rootBuffer. Nested members (generate regions, blocks, loops, if/case
/// branches) are visited through the syntax tree's child nodes. `rawcode`
/// blocks coming from included files use a different buffer and are ignored.
void collectRawCodeStartLines(const slang::syntax::SyntaxNode& node,
                              const slang::SourceManager& sourceManager,
                              slang::BufferID rootBuffer, std::vector<int>& lines) {
  if (node.kind == slang::syntax::SyntaxKind::MetaHDLRawCode) {
    const auto& raw = node.as<slang::syntax::MetaHDLRawCodeSyntax>();
    const slang::SourceLocation location = raw.keyword.location();
    if (location.valid() && location.buffer() == rootBuffer)
      lines.push_back(static_cast<int>(sourceManager.getLineNumber(location)));
  }
  for (size_t i = 0; i < node.getChildCount(); ++i) {
    if (const auto* child = node.childNode(i))
      collectRawCodeStartLines(*child, sourceManager, rootBuffer, lines);
  }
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

  // Pass `protect ... `endprotect blocks through verbatim by lowering them to
  // existing `rawcode` blocks. Line count is preserved so every later
  // diagnostic and `line anchor keeps its original line number.
  std::vector<ProtectBlockInfo> protectBlocks;
  text = transformProtectBlocks(text, protectBlocks);

  auto parsed = std::unique_ptr<ParsedMetaHDLFile>(
      new ParsedMetaHDLFile(path, std::move(text), *this));
  parsed->protectBlocks_ = std::move(protectBlocks);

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

  // An inactive `ifdef branch produces no syntax nodes, so only keep protect
  // blocks whose `rawcode` node actually survived preprocessing and entered
  // the AST. The driver reports info lines from this filtered set.
  if (!parsed->protectBlocks_.empty()) {
    std::vector<int> rawCodeStartLines;
    collectRawCodeStartLines(unit, sourceManager_, parsed->rootBuffer_.id,
                             rawCodeStartLines);
    std::erase_if(parsed->protectBlocks_, [&](const ProtectBlockInfo& block) {
      return std::find(rawCodeStartLines.begin(), rawCodeStartLines.end(),
                       block.startLine) == rawCodeStartLines.end();
    });
  }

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
                           const slang::Diagnostics& diagnostics,
                           const SlangDiagnosticCallback& onPrinted) {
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

    const std::string code = std::string(slang::toString(diagnostic.code));
    const std::string location = formatSourceLocation(sourceManager, diagnostic.location);
    if (!location.empty())
      screenPrintf("%s: ", location.c_str());
    else
      screenWrite("mhdlc: ");
    printSeverityLabel(severityText);
    screenPrintf(": %s [%s]\n",
                  formatDiagnosticMessage(sourceManager, diagnostic, engine).c_str(),
                  code.c_str());
    if (onPrinted) {
      if (severity == slang::DiagnosticSeverity::Error ||
          severity == slang::DiagnosticSeverity::Fatal)
        onPrinted(true, code);
      else if (severity == slang::DiagnosticSeverity::Warning)
        onPrinted(false, code);
    }
  }
}

} // namespace mhdlc
