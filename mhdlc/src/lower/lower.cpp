#include "mhdlc/lower/lower.hh"

#include <algorithm>
#include <optional>
#include <set>
#include <stdexcept>
#include <vector>

#include "mhdlc/lower/lower_internal.hh"
#include "slang/syntax/SyntaxPrinter.h"
#include "slang/text/SourceManager.h"

namespace mhdlc::lower {

void configureIncludeMode(EmitContext& ctx, const infer::ModuleIR& ir,
                          const Options& opt) {
  ctx.replayIncludes.clear();
  ctx.suppressedBuffers.clear();
  const IncludeLayout* layout = ctx.includeLayout;
  if (!layout || layout->events.empty())
    return;

  const bool commandDefault = opt.includeMode == IncludeMode::Preserve;

  // include_mode in effect at @a offset of the root file (EVAR semantics:
  // each assignment applies from its own source position on).
  auto modeAt = [&](size_t offset) {
    bool preserve = commandDefault;
    for (const auto& control : ir.controls) {
      if (control.name != "include_mode" ||
          control.op != infer::ControlIR::Op::Assign ||
          !control.location.valid() ||
          control.location.buffer() != layout->root ||
          control.location.offset() > offset)
        continue;
      const std::optional<std::string_view> value = infer::controlStringValue(control);
      if (!value)
        continue;
      if (*value == "preserve")
        preserve = true;
      else if (*value == "inline")
        preserve = false;
      else if (infer::controlIsDefaultReset(control))
        preserve = commandDefault;
    }
    return preserve;
  };

  // A nested include inherits the mode of the include that pulled its file in.
  // Events are in processing order, so the parent is already known.
  std::vector<std::pair<slang::BufferID, bool>> modes;
  for (const auto& event : layout->events) {
    bool preserve;
    if (event.owner == layout->root) {
      preserve = modeAt(event.offset);
    }
    else {
      preserve = commandDefault;
      for (const auto& [buffer, mode] : modes) {
        if (buffer == event.owner) {
          preserve = mode;
          break;
        }
      }
    }
    if (event.buffer)
      modes.push_back({event.buffer, preserve});
    if (!preserve)
      continue;
    if (event.buffer)
      ctx.suppressedBuffers.push_back(event.buffer);
    if (event.owner == layout->root)
      ctx.replayIncludes.push_back(event.leading + event.text);
  }
}

namespace {

/// Module-level items (ports, parameters, declarations, body members) use the
/// unified 3-space indentation from the plan (Task 31 style).
constexpr int kModuleIndent = 3;

bool isWhitespace(char c) {
  return c == ' ' || c == '\t' || c == '\r' || c == '\n' || c == '\f' || c == '\v';
}

std::string_view trim(std::string_view text) {
  size_t begin = 0;
  while (begin < text.size() && isWhitespace(text[begin]))
    ++begin;
  size_t end = text.size();
  while (end > begin && isWhitespace(text[end - 1]))
    --end;
  return text.substr(begin, end - begin);
}

bool isInstanceDeclaration(const infer::ModuleIR& ir,
                           const slang::syntax::DataDeclarationSyntax& decl) {
  for (const auto& instance : ir.instances) {
    if (instance.declaration == &decl)
      return true;
  }
  return false;
}

/// Returns the index of the inferred instance for @a member, or nullopt.
///
/// `InferredInstance` carries the W3-resolved connections, so lowering never
/// re-runs connection rules or parameter substitution.
std::optional<size_t> findInferredInstance(const infer::InferredModule& inferred,
                                           const slang::syntax::MemberSyntax& member) {
  for (size_t i = 0; i < inferred.instances.size(); ++i) {
    const infer::InferredInstance& instance = inferred.instances[i];
    if (instance.syntax == &member || instance.declaration == &member)
      return i;
  }
  return std::nullopt;
}

/// Output names of every inferred instance in source order.
///
/// An omitted instance name defaults to `x_<module>`. Duplicate synthesized
/// names get a deterministic `_2`, `_3`, ... suffix (legacy used its per-module
/// instance counter for the same purpose).
std::vector<std::string> instanceOutputNames(const infer::InferredModule& inferred) {
  std::vector<std::string> names;
  names.reserve(inferred.instances.size());
  std::set<std::string> used;
  for (const auto& instance : inferred.instances) {
    std::string name = instance.instanceName;
    if (name.empty()) {
      const std::string base = "x_" + instance.moduleName;
      name = base;
      int suffix = 2;
      while (used.contains(name))
        name = base + "_" + std::to_string(suffix++);
    }
    used.insert(name);
    names.push_back(std::move(name));
  }
  return names;
}

/// Generate construct owned by @a member, or null for a plain body member.
const infer::GenerateNodeIR* generateNodeOfMember(
    const infer::ModuleIR& ir, const slang::syntax::MemberSyntax& member) {
  for (const auto& entry : ir.body) {
    if (entry.syntax == &member)
      return entry.node;
  }
  return nullptr;
}

/// Members that are replaced by synthesized declarations or consumed by
/// lowering. Everything else is emitted as an unmodified body member.
bool isSynthesizedMemberImpl(const slang::syntax::MemberSyntax& member,
                             const infer::ModuleIR& ir) {
  using slang::syntax::SyntaxKind;
  switch (member.kind) {
    case SyntaxKind::PortDeclaration:
    case SyntaxKind::MetaHDLForcePortDeclaration:
    case SyntaxKind::ParameterDeclarationStatement:
    case SyntaxKind::MetaHDLNonPortDeclaration:
    case SyntaxKind::MetaHDLControlStatement:
    case SyntaxKind::MetaHDLMessageStatement:
    case SyntaxKind::MetaHDLParseStatement:
      return true;
    case SyntaxKind::NetDeclaration: {
      auto& declaration = member.as<slang::syntax::NetDeclarationSyntax>();
      for (const auto* declarator : declaration.declarators) {
        if (declarator && declarator->initializer) {
          // A net declaration assignment (`wire w = a & b;`) carries its own
          // driver; lowering prints the original member verbatim so the
          // initializer survives, and the declaration synthesizer skips it.
          return false;
        }
      }
      return true;
    }
    case SyntaxKind::MetaHDLExitStatement:
      // `metahdl exit;` terminates the compiler run; it is never emitted.
      return true;
    case SyntaxKind::PackageDeclaration:
    case SyntaxKind::ModuleDeclaration:
    case SyntaxKind::InterfaceDeclaration:
      // Hoisted to file scope before the module header (I3); never a member.
      return true;
    case SyntaxKind::PackageImportDeclaration:
      // Hoisted to the top of the module body so port widths that reference a
      // package localparam resolve (I3); never printed in source order.
      return true;
    case SyntaxKind::TimeUnitsDeclaration:
      // Hoisted to the top of the module body: SystemVerilog requires the time
      // scale declaration to precede every other item in the scope, while an
      // ANSI port list is part of the module header.
      return true;
    case SyntaxKind::TypedefDeclaration:
    case SyntaxKind::ForwardTypedefDeclaration:
      // Module-body typedefs are hoisted to the declaration section so ports
      // and internal signals declare their types before use; never printed in
      // source order.
      return true;
    case SyntaxKind::DataDeclaration: {
      auto& declaration = member.as<slang::syntax::DataDeclarationSyntax>();
      if (isInstanceDeclaration(ir, declaration))
        return false;
      for (const auto* declarator : declaration.declarators) {
        if (declarator && declarator->initializer) {
          // Initialized declarations carry their own storage and initializer;
          // lowering prints the original member verbatim (I1).
          return false;
        }
      }
      return true;
    }
    default:
      return false;
  }
}

bool sourceHasWildcardImport(const slang::syntax::MetaHDLModuleSyntax& unit,
                             std::string_view package, const EmitContext& ctx) {
  for (const auto* member : unit.members) {
    if (!member || includedMember(*member, ctx) ||
        member->kind != slang::syntax::SyntaxKind::PackageImportDeclaration)
      continue;
    auto& decl = member->as<slang::syntax::PackageImportDeclarationSyntax>();
    for (const auto* item : decl.items) {
      if (item && item->package.valueText() == package &&
          item->item.valueText() == "*")
        return true;
    }
  }
  return false;
}

void appendModuleHeader(std::string& out, const infer::InferredModule& inferred,
                        const Options& opt, const EmitContext& ctx, bool ansiPorts) {
  auto ports = orderedPorts(inferred);
  out += "module " + inferred.iface.name;
  if (ports.empty()) {
    out += " ();\n\n";
    return;
  }
  out += " (\n";
  for (size_t i = 0; i < ports.size(); ++i) {
    out.append(static_cast<size_t>(kModuleIndent), ' ');
    if (ansiPorts)
      out += ansiPortDeclaration(*ports[i], opt, inferred, ctx);
    else
      out += ports[i]->name;
    if (i + 1 != ports.size())
      out += ",";
    out += "\n";
  }
  out += ");\n\n";
}

/// Verbatim text of a `rawcode-endrawcode` block without the delimiters.
/// `appendSynthesizedChunk` removes exactly one final newline so the next
/// member's leading trivia supplies the original separation (Task 31).
std::string rawCodeText(const slang::syntax::MetaHDLRawCodeSyntax& raw) {
  // The lexer captured the block verbatim, including its leading newline.
  std::string text;
  for (const auto& token : raw.content)
    text += token.rawText();
  return text;
}

/// Appends one body chunk. Chunks carry their own leading trivia; only a chunk
/// that would concatenate directly onto a previous line gets one newline.
void appendChunk(std::string& out, std::string_view chunk, bool firstChunk) {
  if (!firstChunk && !chunk.empty() && !isWhitespace(chunk.front()) &&
      !out.empty() && out.back() != '\n')
    out += '\n';
  out += chunk;
}

/// Appends a synthesized chunk: leading comment trivia followed by the
/// synthesized body without its final newline. Separation from the next chunk
/// comes from that member's original leading trivia.
void appendSynthesizedChunk(std::string& out, std::string_view leading, std::string body,
                            bool firstChunk) {
  if (!body.empty() && body.back() == '\n')
    body.pop_back();
  std::string chunk;
  chunk.reserve(leading.size() + body.size());
  chunk += leading;
  chunk += body;
  appendChunk(out, chunk, firstChunk);
}

/// Trivia carried by the end-of-file token, i.e. everything after the last body
/// member. The first line can hold a comment that belongs on the previous
/// output line; the remaining lines hold own-line comments and blank lines.
struct EndOfFileTrivia {
  std::string sameLineComment;
  std::string remaining;
};

/// Splits the EOF trivia into the same-line part and the verbatim remainder.
/// Both are empty when the module syntax is detached from its compilation unit.
EndOfFileTrivia endOfFileTrivia(const slang::syntax::MetaHDLModuleSyntax& unit) {
  EndOfFileTrivia result;
  const slang::syntax::SyntaxNode* parent = unit.parent;
  if (!parent || parent->kind != slang::syntax::SyntaxKind::CompilationUnit)
    return result;
  const auto& eof = parent->as<slang::syntax::CompilationUnitSyntax>().endOfFile;
  result.sameLineComment = sameLineTrailingComment(eof);
  std::string raw;
  size_t split = std::string::npos;
  for (const auto& trivia : eof.trivia()) {
    raw += trivia.getRawText();
    // Split after the EndOfLine trivia, not at the first newline character: a
    // same-line block comment may itself contain newlines and must not be
    // repeated in the remainder.
    if (split == std::string::npos &&
        trivia.kind == slang::parsing::TriviaKind::EndOfLine)
      split = raw.size();
  }
  if (split != std::string::npos)
    result.remaining = raw.substr(split);
  return result;
}

/// Appends the EOF trivia after the first line break verbatim, so own-line
/// comments after the last member survive lowering. Trailing whitespace-only
/// content is dropped; the caller's `endmodule` spacing adds the final newline.
void appendEndOfFileText(std::string& out, std::string_view text) {
  size_t end = text.size();
  while (end > 0 && (text[end - 1] == ' ' || text[end - 1] == '\t' ||
                     text[end - 1] == '\r' || text[end - 1] == '\n'))
    --end;
  if (end == 0)
    return;
  out += text.substr(0, end);
  if (out.back() != '\n')
    out += '\n';
}

/// Source file name for @a location: the path the driver used to load the
/// buffer (slang's proximate / `../../..` form is disabled by the frontend).
std::string_view sourceFileName(const EmitContext& ctx, slang::SourceLocation location) {
  if (!ctx.sourceManager || !location.valid())
    return {};
  return ctx.sourceManager->getFileName(location);
}

/// Rejects module-item declarations from a preserved include: the replayed
/// directive would declare them at file scope while lowering also synthesizes
/// them into the module header/body. Parameters, typedefs, functions, instances
/// and statements keep their existing filtered behavior.
void validatePreservedIncludes(const slang::syntax::MetaHDLModuleSyntax& unit,
                               const infer::ModuleIR& ir,
                               const EmitContext& ctx) {
  if (ctx.suppressedBuffers.empty())
    return;
  for (const auto* member : unit.members) {
    if (!member || !includedMember(*member, ctx))
      continue;
    using slang::syntax::SyntaxKind;
    bool rejects = false;
    switch (member->kind) {
      case SyntaxKind::PortDeclaration:
      case SyntaxKind::MetaHDLForcePortDeclaration:
      case SyntaxKind::NetDeclaration:
      case SyntaxKind::MetaHDLNonPortDeclaration:
        rejects = true;
        break;
      case SyntaxKind::DataDeclaration:
        rejects = !isInstanceDeclaration(
            ir, member->as<slang::syntax::DataDeclarationSyntax>());
        break;
      default:
        break;
    }
    if (!rejects)
      continue;
    const slang::SourceLocation location = member->getFirstToken().location();
    std::string_view fileName = sourceFileName(ctx, location);
    if (const size_t slash = fileName.find_last_of("/\\");
        slash != std::string_view::npos)
      fileName.remove_prefix(slash + 1);
    std::string includeName(fileName);
    if (includeName.empty())
      includeName = "<include>";
    throw LowerError(Diagnostic{
        "mhdl::lower.preserved-include",
        "preserved include '" + includeName +
            "' declares module ports, nets, variables or nonport items; preserve "
            "only parameters, typedefs, functions, instances or statements",
        location});
  }
}

} // namespace

/// `` `line <line> "<file>" 0`` for a synthesized chunk. Output is opt-in via
/// `-CL`; `-L` overrides it and disables the directives again.
///
/// Scheme (W5a Fix D, documented in the W5a report):
/// - the synthesized declaration section is anchored at source line 1;
/// - every lowered `ff`/`fsm`/instance chunk is anchored at the line of its
///   first source token;
/// - every synthesized generate construct (M2 A3) is anchored at its first
///   source token; every iteration repeats the same anchor and each emitted
///   member keeps its own anchor where it has one;
/// - the directive is the last preamble line, directly before the first
///   generated code line, so that line maps 1:1 to the source line;
/// - rawcode is emitted verbatim without an inner directive; an unmodified
///   member following a synthesized chunk (or the declarations) is anchored
///   at its own first token, after its leading comment/blank-line trivia.
void appendLineDirective(std::string& out, const EmitContext& ctx,
                         slang::SourceLocation location,
                         std::optional<size_t> lineOverride) {
  if (!ctx.options.lineDirective || ctx.options.noLineDirective ||
      !ctx.sourceManager || !location.valid())
    return;
  const size_t line = lineOverride.value_or(ctx.sourceManager->getLineNumber(location));
  std::string directive = "`line ";
  directive += std::to_string(line);
  directive += " \"";
  directive += std::string(sourceFileName(ctx, location));
  directive += "\" 0\n";
  // Repeating the same anchor back-to-back adds no information; collapse it so
  // a construct and its first member (or two synthesized anchors at the same
  // source line) produce one directive.
  if (out.size() >= directive.size() &&
      out.compare(out.size() - directive.size(), directive.size(), directive) == 0)
    return;
  out += directive;
}

bool isSynthesizedMember(const slang::syntax::MemberSyntax& member,
                         const infer::ModuleIR& ir) {
  return isSynthesizedMemberImpl(member, ir);
}

bool isInstanceMember(const infer::InferredModule& inferred,
                      const slang::syntax::MemberSyntax& member) {
  return findInferredInstance(inferred, member).has_value();
}

/// The module header and the declaration section both carry one global
/// alphabetical port list, matching the legacy mhdlc output: its ports live in
/// a std::map and the manual arbiter example has `input slave_req_*` after
/// `output slave_grnt_*` (spec §6.1: M1 follows the legacy output order).
std::vector<const infer::InferredPort*> orderedPorts(const infer::InferredModule& inferred) {
  std::vector<const infer::InferredPort*> ports;
  ports.reserve(inferred.ports.size());
  for (const auto& port : inferred.ports) {
    // Internal declarations are never ports. Interface ports inferred from
    // undeclared interface connections pass through the header like data
    // ports; declared interface instances are emitted separately (Task 4)
    // and have no InferredPort entry.
    if (port.info.dir == mhdlc::PortDir::NonPort)
      continue;
    ports.push_back(&port);
  }
  std::sort(ports.begin(), ports.end(),
            [](const infer::InferredPort* a, const infer::InferredPort* b) {
              return a->name < b->name;
            });
  return ports;
}

void appendLine(std::string& out, int indent, std::string_view text) {
  out.append(static_cast<size_t>(indent), ' ');
  out += text;
  out += '\n';
}

void appendBlankLine(std::string& out) {
  out += '\n';
}

void appendReindented(std::string& out, int indent, std::string_view text) {
  std::vector<std::string_view> lines;
  size_t start = 0;
  while (start <= text.size()) {
    size_t end = text.find('\n', start);
    if (end == std::string_view::npos)
      end = text.size();
    lines.push_back(text.substr(start, end - start));
    if (end == text.size())
      break;
    start = end + 1;
  }

  // Drop leading and trailing whitespace-only lines.
  size_t first = 0;
  while (first < lines.size() && trim(lines[first]).empty())
    ++first;
  size_t last = lines.size();
  while (last > first && trim(lines[last - 1]).empty())
    --last;
  if (first == last)
    return;

  size_t common = std::string_view::npos;
  for (size_t i = first; i < last; ++i) {
    if (trim(lines[i]).empty())
      continue;
    size_t lead = 0;
    while (lead < lines[i].size() && (lines[i][lead] == ' ' || lines[i][lead] == '\t'))
      ++lead;
    common = std::min(common, lead);
  }
  if (common == std::string_view::npos)
    common = 0;

  for (size_t i = first; i < last; ++i) {
    std::string_view line = lines[i];
    size_t remove = std::min(common, line.size());
    line.remove_prefix(remove);
    line = trim(line);
    // Keep the original relative indentation: trim() above only removes the
    // trailing part, so re-add the remainder of the leading whitespace.
    if (!line.empty()) {
      size_t lead = 0;
      while (lead < lines[i].size() && (lines[i][lead] == ' ' || lines[i][lead] == '\t'))
        ++lead;
      size_t relative = lead > common ? lead - common : 0;
      out.append(static_cast<size_t>(indent), ' ');
      out.append(relative, ' ');
      out += line;
      out += '\n';
    }
    else {
      out += '\n';
    }
  }
}

std::string syntaxText(const slang::syntax::SyntaxNode& node) {
  slang::syntax::SyntaxPrinter printer;
  printer.setSquashNewlines(false);
  printer.print(node);
  return printer.str();
}

std::string MacroAnnotator::commentFor(const slang::parsing::Token& token) {
  if (!sourceManager_)
    return {};
  const slang::SourceLocation location = token.location();
  if (!location.valid())
    return {};
  if (!sourceManager_->isMacroLoc(location) &&
      !sourceManager_->isMacroArgLoc(location)) {
    lastRange_.reset();
    return {};
  }

  // Walk out of nested macro expansions to the invocation in a real file.
  slang::SourceRange range = sourceManager_->getExpansionRange(location);
  for (int depth = 0; depth < 64; ++depth) {
    const auto kind = sourceManager_->getBufferKind(range.start().buffer());
    if (kind != slang::SourceManager::BufferKind::Macro &&
        kind != slang::SourceManager::BufferKind::MacroArg)
      break;
    range = sourceManager_->getExpansionRange(range.start());
  }
  if (!range.start().valid())
    return {};
  if (lastRange_ && *lastRange_ == range)
    return {};
  lastRange_ = range;

  // `metahdl annotate_macro` is an EVAR: the call site of the expansion
  // decides. The CLI setting is the default where no control precedes it.
  bool enabled = defaultEnabled_;
  if (module_) {
    if (const auto value = module_->boolControlAtLocation(
            "annotate_macro", range.start(), /*resetValue=*/defaultEnabled_))
      enabled = *value;
  }
  if (!enabled)
    return {};

  if (range.start().buffer() != range.end().buffer())
    return {};
  const std::string_view text = sourceManager_->getSourceText(range.start().buffer());
  const size_t begin = range.start().offset();
  const size_t end = range.end().offset();
  if (begin >= end || end > text.size())
    return {};

  // Collapse whitespace runs and escape a comment terminator.
  std::string call;
  bool pendingSpace = false;
  for (char c : text.substr(begin, end - begin)) {
    if (c == ' ' || c == '\t' || c == '\n' || c == '\r') {
      pendingSpace = !call.empty();
      continue;
    }
    if (pendingSpace)
      call += ' ';
    pendingSpace = false;
    call += c;
  }
  if (call.empty())
    return {};
  for (size_t pos = 0; (pos = call.find("*/", pos)) != std::string::npos;
       pos += 3)
    call.replace(pos, 2, "* /");

  std::string_view fileName = sourceManager_->getFileName(range.start());
  const size_t slash = fileName.find_last_of("/\\");
  if (slash != std::string_view::npos)
    fileName.remove_prefix(slash + 1);
  return " /*[" + std::string(fileName) + ":" +
         std::to_string(sourceManager_->getLineNumber(range.start())) + "] " +
         call + " */ ";
}

namespace {

void printAnnotated(slang::syntax::SyntaxPrinter& printer,
                    const slang::syntax::SyntaxNode& node,
                    MacroAnnotator& annotator) {
  for (size_t i = 0, count = node.getChildCount(); i < count; ++i) {
    if (const slang::syntax::SyntaxNode* child = node.childNode(i)) {
      printAnnotated(printer, *child, annotator);
      continue;
    }
    const slang::parsing::Token token = node.childToken(i);
    if (!token)
      continue;
    std::string comment = annotator.commentFor(token);
    if (comment.empty()) {
      printer.print(token);
      continue;
    }
    for (const auto& trivia : token.trivia())
      printer.print(trivia);
    printer.append(comment);
    if (!token.isMissing())
      printer.append(token.rawText());
  }
}

} // namespace

std::string annotatedSyntaxText(const slang::syntax::SyntaxNode& node,
                                const slang::SourceManager& sourceManager,
                                const infer::ModuleIR* module, bool defaultEnabled) {
  slang::syntax::SyntaxPrinter printer;
  printer.setSquashNewlines(false);
  MacroAnnotator annotator(sourceManager, module, defaultEnabled);
  printAnnotated(printer, node, annotator);
  return printer.str();
}

std::string expressionText(const slang::syntax::ExpressionSyntax& expr) {
  // Exclude the leading trivia of the expression's first token: comments and
  // newlines there belong to the surrounding construct (e.g. the comment after
  // an `ff clk;` header), not to the synthesized expression text.
  slang::syntax::SyntaxPrinter printer;
  printer.setSquashNewlines(false);
  printer.printExcludingLeadingComments(expr);
  const std::string text = printer.str();
  const std::string_view view = trim(text);
  return std::string(view);
}

std::string leadingTriviaText(const slang::parsing::Token& token) {
  std::string out;
  for (const auto& trivia : token.trivia())
    out += trivia.getRawText();
  return out;
}

std::string_view stripLeadingNewlines(std::string_view text) {
  size_t begin = 0;
  while (begin < text.size() && (text[begin] == '\n' || text[begin] == '\r'))
    ++begin;
  return text.substr(begin);
}

std::string sameLineTrailingComment(const slang::parsing::Token& token) {
  std::string prefix;
  bool hasComment = false;
  for (const auto& trivia : token.trivia()) {
    if (trivia.kind == slang::parsing::TriviaKind::EndOfLine)
      break;
    if (trivia.kind == slang::parsing::TriviaKind::LineComment ||
        trivia.kind == slang::parsing::TriviaKind::BlockComment)
      hasComment = true;
    prefix += trivia.getRawText();
  }
  if (!hasComment)
    return {};

  std::string_view trimmed = trim(prefix);
  std::string result(trimmed);
  if (!result.empty() && result.front() != ' ')
    result.insert(result.begin(), ' ');
  return result;
}

/// Length of the source line remainder that a consumed member left at the
/// start of the next member's leading trivia: optional horizontal whitespace
/// followed by one line break. Own-line content (a trailing comment) is kept.
size_t skippedLineTerminatorLength(std::string_view raw) {
  size_t i = 0;
  while (i < raw.size() && (raw[i] == ' ' || raw[i] == '\t'))
    ++i;
  if (i < raw.size() && raw[i] == '\n')
    return i + 1;
  if (i + 1 < raw.size() && raw[i] == '\r' && raw[i + 1] == '\n')
    return i + 2;
  if (i < raw.size() && raw[i] == '\r')
    return i + 1;
  return 0;
}

/// Leading trivia of a consumed declaration/control member. When the previous
/// member was also consumed, drop the line break that terminated it. The
/// dropped member's own line indentation is removed, while comments and blank
/// lines before the declaration survive at its source slot.
std::string preservedLeadingTrivia(const slang::parsing::Token& token,
                                   bool previousSkipped) {
  std::string raw = leadingTriviaText(token);
  if (previousSkipped)
    raw.erase(0, skippedLineTerminatorLength(raw));
  size_t end = raw.size();
  while (end > 0 && (raw[end - 1] == ' ' || raw[end - 1] == '\t'))
    --end;
  raw.resize(end);
  return raw;
}

/// Hoisted constructs are printed together with their own leading trivia
/// elsewhere; preserving the same trivia in the body would duplicate it.
/// Type parameters are reprinted from their original member text.
bool consumedMemberKeepsLeadingTrivia(const slang::syntax::MemberSyntax& member) {
  using slang::syntax::SyntaxKind;
  switch (member.kind) {
    case SyntaxKind::PackageDeclaration:
    case SyntaxKind::ModuleDeclaration:
    case SyntaxKind::InterfaceDeclaration:
    case SyntaxKind::PackageImportDeclaration:
    case SyntaxKind::TimeUnitsDeclaration:
    case SyntaxKind::TypedefDeclaration:
    case SyntaxKind::ForwardTypedefDeclaration:
      return false;
    case SyntaxKind::ParameterDeclarationStatement: {
      auto& statement = member.as<slang::syntax::ParameterDeclarationStatementSyntax>();
      return !statement.parameter ||
             statement.parameter->kind != SyntaxKind::TypeParameterDeclaration;
    }
    default:
      return true;
  }
}

void appendLeadingComments(std::string& out, int indent,
                           const slang::parsing::Token& token, bool skipFirstLine) {
  bool onFirstLine = skipFirstLine;
  for (const auto& trivia : token.trivia()) {
    if (onFirstLine) {
      if (trivia.kind == slang::parsing::TriviaKind::EndOfLine)
        onFirstLine = false;
      continue;
    }
    if (trivia.kind != slang::parsing::TriviaKind::LineComment &&
        trivia.kind != slang::parsing::TriviaKind::BlockComment)
      continue;

    const std::string_view raw = trivia.getRawText();
    size_t start = 0;
    while (start <= raw.size()) {
      size_t end = raw.find('\n', start);
      if (end == std::string_view::npos)
        end = raw.size();
      const std::string_view line = trim(raw.substr(start, end - start));
      if (!line.empty())
        appendLine(out, indent, line);
      if (end == raw.size())
        break;
      start = end + 1;
    }
  }
}

void appendTrailingComment(std::string& out, std::string_view comment) {
  if (comment.empty())
    return;
  if (!out.empty() && out.back() == '\n')
    out.insert(out.size() - 1, comment);
  else
    out += comment;
}

std::string effectiveControlName(const infer::ModuleIR& ir, std::string_view name,
                                 size_t order, std::string_view fallback) {
  const infer::ControlIR* selected = nullptr;
  for (const auto& control : ir.controls) {
    if (std::string_view(control.name) != name || control.order > order ||
        !infer::controlStringValue(control))
      continue;
    if (!selected || control.order >= selected->order)
      selected = &control;
  }
  if (!selected)
    return std::string(fallback);
  // `metahdl clock default;` returns to the built-in name.
  if (infer::controlIsDefaultReset(*selected))
    return std::string(fallback);
  return std::string(*infer::controlStringValue(*selected));
}

std::string ffClockName(const infer::ModuleIR& ir,
                        const slang::syntax::MetaHDLFFStatementSyntax& ff, size_t order) {
  if (ff.clock)
    return std::string(ff.clock.valueText());
  return effectiveControlName(ir, "clock", order, "clock");
}

std::string ffResetName(const infer::ModuleIR& ir,
                        const slang::syntax::MetaHDLFFStatementSyntax& ff, size_t order) {
  if (ff.reset)
    return std::string(ff.reset.valueText());
  return effectiveControlName(ir, "reset", order, "reset_n");
}

std::string fsmClockName(const infer::ModuleIR& ir,
                         const slang::syntax::MetaHDLFSMStatementSyntax& fsm, size_t order) {
  if (fsm.clock)
    return std::string(fsm.clock.valueText());
  return effectiveControlName(ir, "clock", order, "clock");
}

std::string fsmResetName(const infer::ModuleIR& ir,
                         const slang::syntax::MetaHDLFSMStatementSyntax& fsm, size_t order) {
  if (fsm.reset)
    return std::string(fsm.reset.valueText());
  return effectiveControlName(ir, "reset", order, "reset_n");
}

std::string lowerModule(const slang::syntax::MetaHDLModuleSyntax& unit,
                        const infer::InferredModule& inferred,
                        const EmitContext& ctx) {
  validatePreservedIncludes(unit, inferred.ir, ctx);

  std::string out;
  // Preserve include mode: replay the preserved `include directives at the top
  // of the output; the content they pulled in was suppressed from the body, so
  // downstream tools expand the includes themselves.
  if (!ctx.replayIncludes.empty()) {
    for (const auto& line : ctx.replayIncludes) {
      out += line;
      out += '\n';
    }
    out += '\n';
  }
  // Packages, nested modules and nested interfaces are file-scope constructs:
  // hoist every top-level declaration verbatim above the module so the
  // generated compilation unit is legal SystemVerilog (I3). The body loop
  // skips them as synthesized members.
  std::string fileScope;
  for (const auto* member : unit.members) {
    if (!member || includedMember(*member, ctx))
      continue;
    using slang::syntax::SyntaxKind;
    if (member->kind != SyntaxKind::PackageDeclaration &&
        member->kind != SyntaxKind::ModuleDeclaration &&
        member->kind != SyntaxKind::InterfaceDeclaration)
      continue;
    std::string chunk = dialectText(*member, ctx);
    if (fileScope.empty())
      chunk = std::string(stripLeadingNewlines(chunk));
    appendChunk(fileScope, chunk, fileScope.empty());
    if (!fileScope.empty() && fileScope.back() != '\n')
      fileScope += '\n';
  }
  if (!fileScope.empty()) {
    fileScope += '\n';
    out += fileScope;
  }

  const bool ansiPorts = usesAnsiPorts(inferred);

  // timeunit/timeprecision must precede every other item in their scope. They
  // belong inside the module (the source construct is a module item), ahead of
  // imports and declarations; the ANSI port list is part of the header and
  // does not count as an item. Emitting them above the header would instead
  // declare them for the whole compilation unit, which is illegal once a
  // package was hoisted there.
  std::string timeUnits;
  for (const auto* member : unit.members) {
    if (!member || includedMember(*member, ctx) ||
        member->kind != slang::syntax::SyntaxKind::TimeUnitsDeclaration)
      continue;
    std::string chunk = dialectText(*member, ctx);
    if (timeUnits.empty())
      chunk = std::string(stripLeadingNewlines(chunk));
    appendChunk(timeUnits, chunk, timeUnits.empty());
    if (timeUnits.empty() || timeUnits.back() != '\n')
      timeUnits += '\n';
  }

  // An ANSI port list may name package types, so its imports move to file
  // scope just before the module header. Non-ANSI modules keep the historical
  // in-module import placement.
  if (ansiPorts) {
    bool anyHeaderImport = false;
    for (const auto* member : unit.members) {
      if (!member || includedMember(*member, ctx) ||
          member->kind != slang::syntax::SyntaxKind::PackageImportDeclaration)
        continue;
      std::string chunk = dialectText(*member, ctx);
      chunk = std::string(stripLeadingNewlines(chunk));
      appendChunk(out, chunk, /* firstChunk */ true);
      if (out.back() != '\n')
        out += '\n';
      anyHeaderImport = true;
    }
    for (const auto& package : inferred.packageImports) {
      if (sourceHasWildcardImport(unit, package, ctx))
        continue;
      out += "import " + package + "::*;\n";
      anyHeaderImport = true;
    }
    if (anyHeaderImport)
      appendBlankLine(out);
  }

  appendModuleHeader(out, inferred, ctx.options, ctx, ansiPorts);

  if (!timeUnits.empty()) {
    timeUnits += '\n';
    out += timeUnits;
  }

  // Imports stay inside the module but move above the synthesized declaration
  // section: a port width that references a package localparam must see the
  // import at its point of declaration.
  bool anyImport = false;
  if (!ansiPorts) {
    for (const auto* member : unit.members) {
      if (!member || includedMember(*member, ctx) ||
          member->kind != slang::syntax::SyntaxKind::PackageImportDeclaration)
        continue;
      std::string chunk = dialectText(*member, ctx);
      chunk = std::string(stripLeadingNewlines(chunk));
      appendChunk(out, chunk, /* firstChunk */ true);
      if (out.back() != '\n')
        out += '\n';
      anyImport = true;
    }
    if (anyImport)
      appendBlankLine(out);
  }
  // The header is synthesized; the declaration section is anchored to file
  // line 1 so every following synthesized block has a deterministic origin.
  appendLineDirective(out, ctx, unit.getFirstToken().location(), 1);

  // Tasks 28/29 replace ff/fsm members; top-level FSM blocks additionally
  // contribute state constants, indices and cs/ns registers to the
  // declarations. Nested generate members are still printed verbatim (Task 30+
  // / W4b own generate lowering), so only top-level members are collected here.
  std::vector<DeclEntry> extraDecls;
  for (const auto* member : unit.members) {
    if (!member || includedMember(*member, ctx) ||
        (member->kind != slang::syntax::SyntaxKind::MetaHDLFSMStatement &&
         member->kind != slang::syntax::SyntaxKind::MetaHDLFSMNCStatement))
      continue;
    collectFsmDeclarations(member->as<slang::syntax::MetaHDLFSMStatementSyntax>(),
                           extraDecls, ctx);
  }
  appendDeclarations(out, inferred, unit, ctx.options, extraDecls, ctx,
                     ansiPorts);

  const std::vector<std::string> instanceNames = instanceOutputNames(inferred);

  // M2 A3: active constant generate loops (and the regions that contain them)
  // are synthesized at their original member slot. The emitter consumes
  // `InferredModule::generates` in source order, so it lives across the whole
  // body loop.
  GenerateEmitter generateEmitter(inferred, ctx);

  size_t fallbackOrder = 0;
  bool firstChunk = true;
  // A consumed member removes its source line from the body; the following
  // member's leading trivia starts with that line's terminator, which must not
  // become an extra blank line.
  bool previousWasSkipped = false;
  // The declaration section is synthesized, so the first body chunk needs a
  // fresh anchor; after every synthesized block the next verbatim member does
  // too. Consecutive verbatim members stay contiguous in the source, so one
  // anchor is enough until a synthesized chunk intervenes again.
  bool needLineDirective = true;

  // Interface instances are declarations (M2 Task 4): print the whole group in
  // source order before the first module instance. The trigger is the first
  // interface-instance member or the first module instance, whichever comes
  // first, so the declaration order stays stable.
  bool emittedInterfaceInstances = false;
  auto emitInterfaceInstances = [&]() {
    if (emittedInterfaceInstances || inferred.interfaceInstances.empty())
      return;
    emittedInterfaceInstances = true;

    const infer::InferredInterfaceInstance& first = inferred.interfaceInstances.front();
    std::string leading;
    if (first.syntax) {
      leading = leadingTriviaText(first.syntax->getFirstToken());
      if (previousWasSkipped)
        leading.erase(0, skippedLineTerminatorLength(leading));
    }
    if (firstChunk)
      leading = std::string(stripLeadingNewlines(leading));

    std::string body;
    bool firstPrinted = true;
    for (const infer::InferredInterfaceInstance& instance :
         inferred.interfaceInstances) {
      if (instance.syntax && includedMember(*instance.syntax, ctx))
        continue;
      // The first declaration's leading comments come from the synthesized
      // chunk's leading trivia; the others keep their own comment trivia.
      if (!firstPrinted && instance.syntax)
        appendLeadingComments(body, kModuleIndent,
                              instance.syntax->getFirstToken(),
                              /* skipFirstLine */ false);
      firstPrinted = false;
      appendLineDirective(body, ctx, instance.location);
      appendInterfaceInstance(body, instance, ctx);
    }
    appendSynthesizedChunk(out, leading, std::move(body), firstChunk);
    firstChunk = false;
    needLineDirective = true;
    previousWasSkipped = false;
  };

  for (const auto* member : unit.members) {
    const size_t memberOrder = fallbackOrder++;
    if (!member)
      continue;
    if (includedMember(*member, ctx))
      continue;
    if (isSynthesizedMemberImpl(*member, inferred.ir)) {
      if (consumedMemberKeepsLeadingTrivia(*member)) {
        std::string leading =
            preservedLeadingTrivia(member->getFirstToken(), previousWasSkipped);
        if (firstChunk)
          leading = std::string(stripLeadingNewlines(leading));
        if (!leading.empty()) {
          appendChunk(out, leading, firstChunk);
          firstChunk = false;
        }
      }
      else if (!firstChunk) {
        // Hoisted members carry their leading trivia with their hoisted text;
        // still keep a trailing comment from the previous output line.
        appendTrailingComment(out, sameLineTrailingComment(member->getFirstToken()));
      }
      previousWasSkipped = true;
      continue;
    }

    // Leading comment trivia of a replaced member (ff/fsm/instance/rawcode/
    // generate construct) is carried into its synthesized output. The first
    // chunk is normalized to the one blank line that follows the declaration
    // section.
    auto synthesizedLeading = [&]() {
      std::string leading = leadingTriviaText(member->getFirstToken());
      if (previousWasSkipped)
        leading.erase(0, skippedLineTerminatorLength(leading));
      if (firstChunk)
        leading = std::string(stripLeadingNewlines(leading));
      return leading;
    };

    // A synthesized generate construct replaces its original member slot. Pure
    // pass-through SystemVerilog constructs fall through to the unmodified
    // member path below and stay byte-identical.
    const infer::GenerateNodeIR* generateNode =
        generateNodeOfMember(inferred.ir, *member);
    if (generateNode &&
        (generateNode->planned || generateNode->containsMetaHDL)) {
      emitInterfaceInstances();
      std::string body = generateEmitter.emit(*generateNode);
      if (!body.empty()) {
        appendSynthesizedChunk(out, synthesizedLeading(), std::move(body),
                               firstChunk);
        firstChunk = false;
        needLineDirective = true;
        previousWasSkipped = false;
      }
      continue;
    }

    // Interface instances are emitted as one synthesized declaration group
    // before the first module instance; their source position is consumed.
    if (isInterfaceInstanceMember(inferred, *member)) {
      emitInterfaceInstances();
      continue;
    }

    // MetaHDL instances (including the `moda u;` declaration fallback) are
    // replaced by explicit `.port(expr)` connections from W3's resolution.
    const bool instanceMember =
        member->kind == slang::syntax::SyntaxKind::MetaHDLInstance ||
        (member->kind == slang::syntax::SyntaxKind::DataDeclaration &&
         isInstanceDeclaration(inferred.ir,
                               member->as<slang::syntax::DataDeclarationSyntax>()));
    if (instanceMember) {
      emitInterfaceInstances();
      const std::optional<size_t> index = findInferredInstance(inferred, *member);
      if (!index) {
        throw LowerError(Diagnostic{
            "mhdl::lower.missing-instance-data",
            "instance '" + syntaxText(*member) +
                "' has no resolved connection data; inferModule must run first",
            member->getFirstToken().location()});
      }
      // An instance array keeps its source form: inference already resolved
      // its connections (enclosing ports are inferred), and lowering must not
      // expand it into a scalar instance.
      const infer::InferredInstance& instance = inferred.instances[*index];
      if (isInstanceArray(instance)) {
        if (instanceArrayRequiresScalarExpansion(instance)) {
          throw LowerError(Diagnostic{
              "mhdl::lower.instance-array",
              "instance array '" + instanceNames[*index] +
                  "' uses non-explicit connection forms (rules, ordered, "
                  "implicit named, wildcard, or omitted ports); expand it "
                  "into scalar instances or use explicit .port(actual) "
                  "connections",
              member->getFirstToken().location()});
        }
      }
      else {
        std::string body;
        appendLineDirective(body, ctx, member->getFirstToken().location());
        appendInstanceBlock(body, instance, instanceNames[*index], ctx);
        appendSynthesizedChunk(out, synthesizedLeading(), std::move(body), firstChunk);
        firstChunk = false;
        needLineDirective = true;
        previousWasSkipped = false;
        continue;
      }
    }

    if (member->kind == slang::syntax::SyntaxKind::MetaHDLFFStatement) {
      const infer::BlockIR* block = inferred.ir.findBlock(*member);
      std::string body;
      appendLineDirective(body, ctx, member->getFirstToken().location());
      appendFfBlock(body, member->as<slang::syntax::MetaHDLFFStatementSyntax>(),
                    inferred.ir, block ? block->order : memberOrder, ctx);
      appendSynthesizedChunk(out, synthesizedLeading(), std::move(body), firstChunk);
      firstChunk = false;
      needLineDirective = true;
      previousWasSkipped = false;
      continue;
    }

    if (member->kind == slang::syntax::SyntaxKind::MetaHDLFSMStatement ||
        member->kind == slang::syntax::SyntaxKind::MetaHDLFSMNCStatement) {
      const infer::BlockIR* block = inferred.ir.findBlock(*member);
      std::string body;
      appendLineDirective(body, ctx, member->getFirstToken().location());
      appendFsmBlock(body, member->as<slang::syntax::MetaHDLFSMStatementSyntax>(),
                     inferred.ir, block ? block->order : memberOrder, ctx);
      appendSynthesizedChunk(out, synthesizedLeading(), std::move(body), firstChunk);
      firstChunk = false;
      needLineDirective = true;
      previousWasSkipped = false;
      continue;
    }

    if (member->kind == slang::syntax::SyntaxKind::MetaHDLRawCode) {
      // Rawcode is emitted verbatim; no `line directive is emitted inside raw
      // text, and the following unmodified member is re-anchored.
      std::string body;
      body += rawCodeText(member->as<slang::syntax::MetaHDLRawCodeSyntax>());
      appendSynthesizedChunk(out, synthesizedLeading(), std::move(body), firstChunk);
      firstChunk = false;
      needLineDirective = true;
      previousWasSkipped = false;
      continue;
    }

    // Unmodified member: print the CST with its original trivia. No
    // re-indentation and no injected blank lines; the next member's leading
    // trivia carries the original separation (Task 31 / spec 6.3).
    std::string chunk = dialectText(*member, ctx);
    const std::string rawLeading = leadingTriviaText(member->getFirstToken());
    size_t dropped = 0;
    if (previousWasSkipped) {
      dropped = skippedLineTerminatorLength(rawLeading);
      if (dropped > 0 && chunk.size() >= dropped &&
          chunk.compare(0, dropped, rawLeading, 0, dropped) == 0)
        chunk.erase(0, dropped);
    }
    std::string leading = rawLeading.substr(dropped);
    if (firstChunk) {
      chunk = std::string(stripLeadingNewlines(chunk));
      leading = std::string(stripLeadingNewlines(leading));
    }
    if (needLineDirective) {
      // Re-anchor at the member's first source token. The directive goes
      // after the leading comments/blank lines and before the original
      // indentation, so the first code line maps 1:1 to its source line.
      const size_t leadingSize = leading.size();
      const bool hasLeadingPrefix =
          chunk.size() >= leadingSize &&
          chunk.compare(0, leadingSize, leading) == 0;
      if (hasLeadingPrefix) {
        std::string head = std::move(leading);
        std::string indent;
        const size_t lastNewline = head.rfind('\n');
        if (lastNewline != std::string::npos) {
          indent = head.substr(lastNewline + 1);
          head.erase(lastNewline + 1);
        }
        else {
          indent = std::move(head);
          head.clear();
        }
        appendChunk(out, head, firstChunk);
        if (!out.empty() && out.back() != '\n')
          out += '\n';
        appendLineDirective(out, ctx, member->getFirstToken().location());
        appendChunk(out, indent + chunk.substr(leadingSize), false);
      }
      else {
        if (!out.empty() && out.back() != '\n')
          out += '\n';
        appendLineDirective(out, ctx, member->getFirstToken().location());
        appendChunk(out, chunk, firstChunk);
      }
      needLineDirective = false;
    }
    else {
      appendChunk(out, chunk, firstChunk);
    }
    firstChunk = false;
    previousWasSkipped = false;
  }

  // Unused interface instances (no module instance follows) are still emitted.
  emitInterfaceInstances();

  if (!out.empty() && out.back() != '\n')
    out += '\n';
  const EndOfFileTrivia trailing = endOfFileTrivia(unit);
  appendTrailingComment(out, trailing.sameLineComment);
  appendEndOfFileText(out, trailing.remaining);
  // Established style: one blank line before `endmodule`.
  if (out.size() < 2 || out[out.size() - 2] != '\n')
    out += '\n';
  out += "endmodule\n";
  return out;
}

std::string lowerToSystemVerilog(const slang::syntax::MetaHDLModuleSyntax& unit,
                                 const infer::InferredModule& inferred,
                                 const Options& opt,
                                 const slang::SourceManager* sourceManager,
                                 const IncludeLayout* includeLayout) {
  EmitContext ctx{Dialect::SystemVerilog, opt, sourceManager};
  ctx.module = &inferred.ir;
  ctx.includeLayout = includeLayout;
  configureIncludeMode(ctx, inferred.ir, opt);
  return lowerModule(unit, inferred, ctx);
}

} // namespace mhdlc::lower
