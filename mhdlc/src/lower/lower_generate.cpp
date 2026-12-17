// Active generate lowering (M2 task A3).
//
// Inference (A2) plans every active generate construct; lowering rewrites the
// original construct at its module-body member slot without changing its
// generate semantics. A `for` generate loop is re-emitted with its original
// header; the genvar never becomes an iteration constant:
//
//     for (genvar k = 0; k < 2; k++) begin : g
//       nonport [k:0] w_k;
//       assign w_k = bus[k:0];
//     end
//
// becomes
//
//     generate
//        for (genvar k = 0; k < 2; k++) begin : g
//           logic [k:0] w_k;
//           assign w_k = bus[k:0];
//        end
//     endgenerate
//
// - MetaHDL declarations are synthesized from the single symbolic iteration
//   scope, so per-iteration identities stay parameterized by the genvar and
//   the elaborated generate blocks keep their own scopes.
// - A provably zero-trip constant loop elaborates to nothing and is lowered
//   away.
// - A constant `if`/`case` still selects its branch; a parameter-dependent
//   one is re-emitted with its original control syntax.
// - A pure SystemVerilog `generate ... endgenerate` region without active
//   constructs keeps the verbatim path in lower.cpp and stays byte-identical.
//   An active region is re-emitted with its pass-through members re-indented
//   and every planned construct replaced by its synthesized form.
// - `-CL` anchors: the construct line starts the chunk, every pass-through
//   member / instance / ff / fsm keeps its own source anchor where it has one.
#include "mhdlc/lower/lower_internal.hh"

#include <algorithm>
#include <cctype>
#include <map>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "mhdlc/infer/generate.hh"
#include "slang/syntax/AllSyntax.h"

namespace mhdlc::lower {

namespace {

using namespace slang::syntax;

constexpr int kModuleIndent = 3;
constexpr int kBlockOffset = 3;

bool isWhitespace(char c) {
  return c == ' ' || c == '\t' || c == '\r' || c == '\n' || c == '\f' || c == '\v';
}

std::string_view trimView(std::string_view text) {
  size_t begin = 0;
  while (begin < text.size() && isWhitespace(text[begin]))
    ++begin;
  size_t end = text.size();
  while (end > begin && isWhitespace(text[end - 1]))
    --end;
  return text.substr(begin, end - begin);
}

bool isIdentifierStart(char c) {
  const unsigned char value = static_cast<unsigned char>(c);
  return std::isalpha(value) != 0 || c == '_';
}

bool isIdentifierChar(char c) {
  const unsigned char value = static_cast<unsigned char>(c);
  return std::isalnum(value) != 0 || c == '_' || c == '$';
}

bool hasDeclaratorInitializer(const DataDeclarationSyntax& declaration) {
  for (const auto* declarator : declaration.declarators) {
    if (declarator && declarator->initializer)
      return true;
  }
  return false;
}

bool hasDeclaratorInitializer(const NetDeclarationSyntax& declaration) {
  for (const auto* declarator : declaration.declarators) {
    if (declarator && declarator->initializer)
      return true;
  }
  return false;
}

/// Label of a generate block body (`begin : name`), or empty for an unnamed
/// block or a single generate item.
std::string bodyLabel(const SyntaxNode* body) {
  if (!body || body->kind != SyntaxKind::GenerateBlock)
    return {};
  auto& block = body->as<GenerateBlockSyntax>();
  if (!block.beginName)
    return {};
  return std::string(block.beginName->name.valueText());
}

slang::SourceLocation nodeLocation(const infer::GenerateNodeIR& node) {
  return node.syntax ? node.syntax->getFirstToken().location()
                     : slang::SourceLocation();
}

/// Declared packed range text for a synthesized local declaration. Mirrors the
/// module declaration emitter: an explicit source range is preserved, only a
/// fully inferred width becomes the canonical `(width-1):0` form.
std::string localRangeText(const infer::InferredSignal& signal, const EmitContext& ctx) {
  if (!signal.declaredRangeText.empty())
    return substituteIdentifierText(signal.declaredRangeText, ctx);
  std::string range = infer::widthRangeText(signal.width);
  if (range.empty() && ctx.options.forceWidthOutput && !signal.width.isUnknown() &&
      !signal.width.containsUnknown())
    range = "0:0";
  return range;
}

/// One synthesized local declaration line, mirroring `appendDeclarations` of
/// the module declaration section.
std::string localDeclarationText(const infer::InferredSignal& signal,
                                 const EmitContext& ctx) {
  std::string text;
  if (signal.isTyped) {
    // A typed declaration keeps its type text; a packed range would declare a
    // second dimension on the named type. A net-driven typed signal is a wire.
    text = signal.typeText.empty() ? "logic"
                                   : substituteIdentifierText(signal.typeText, ctx);
    if (signal.typedNet)
      text = "wire " + text;
    text += ' ';
    text += mapGeneratedName(ctx, signal.name);
    if (!signal.unpackedDimsText.empty()) {
      text += ' ';
      text += substituteIdentifierText(signal.unpackedDimsText, ctx);
    }
    text += ';';
    return text;
  }

  if (ctx.verilog())
    text = signal.driverKind == infer::DriverKind::Procedural ? "reg" : "wire";
  else
    text = "logic";

  const std::string range = localRangeText(signal, ctx);
  if (!range.empty()) {
    text += " [";
    text += range;
    text += ']';
  }
  text += ' ';
  text += mapGeneratedName(ctx, signal.name);
  if (!signal.unpackedDimsText.empty()) {
    text += ' ';
    text += substituteIdentifierText(signal.unpackedDimsText, ctx);
  }
  text += ';';
  return text;
}

[[noreturn]] void throwUnsupported(std::string label,
                                   slang::SourceLocation location) {
  throw LowerError(Diagnostic{
      "mhdl::lower.generate-unsupported",
      "MetaHDL '" + std::move(label) +
          "' inside an active generate construct cannot be lowered; move it out "
          "of the loop",
      location});
}

/// Number of module-body traversal orders consumed by one member in
/// buildModuleIR: ordinary members consume one, while an explicit
/// `generate ... endgenerate` region recurses into its nested members.
size_t moduleMemberOrderSpan(const MemberSyntax& member) {
  if (member.kind != SyntaxKind::GenerateRegion)
    return 1;
  size_t span = 1;
  for (const auto* nested : member.as<GenerateRegionSyntax>().members) {
    if (nested)
      span += moduleMemberOrderSpan(*nested);
  }
  return span;
}

/// Returns the [begin, end) module-body order range occupied by @a node. The
/// generated ff/fsm controls inside the construct must stay before @a end so a
/// later module-level `metahdl` control cannot apply retroactively.
std::pair<size_t, size_t> generateConstructOrderRange(
    const infer::ModuleIR& ir, const infer::GenerateNodeIR& node) {
  size_t next = 0;
  for (const auto& member : ir.body) {
    if (!member.syntax)
      continue;
    const size_t begin = next;
    const size_t span = moduleMemberOrderSpan(*member.syntax);
    if (member.node == &node)
      return {begin, begin + span};
    next += span;
  }
  return {0, 1};
}

} // namespace

std::string mapGeneratedName(const EmitContext& ctx, std::string_view name) {
  if (name.empty() || !ctx.generateSubst)
    return std::string(name);
  if (!ctx.generateSubst->owns(name))
    return std::string(name);
  // Module-level identities keep their source spelling even when they contain a
  // `_<genvar>` segment. Preserved generates carry symbolic links, so the
  // generate-local mapping below is identity.
  if (ctx.generateModule && ctx.generateModule->moduleScope &&
      ctx.generateModule->moduleScope->resolve(name) != infer::NameClass::Unknown)
    return std::string(name);
  return ctx.generateSubst->mapIdentifier(name);
}

std::string substituteIdentifierText(std::string_view text, const EmitContext& ctx) {
  if (!ctx.generateSubst || text.empty())
    return std::string(text);

  std::string out;
  out.reserve(text.size());
  size_t index = 0;
  while (index < text.size()) {
    const char c = text[index];
    // Line comment: copy through the end of the line.
    if (c == '/' && index + 1 < text.size() && text[index + 1] == '/') {
      const size_t end = text.find('\n', index);
      const size_t stop = end == std::string_view::npos ? text.size() : end;
      out.append(text.substr(index, stop - index));
      index = stop;
      continue;
    }
    // Block comment: copy through the closing delimiter.
    if (c == '/' && index + 1 < text.size() && text[index + 1] == '*') {
      const size_t end = text.find("*/", index + 2);
      const size_t stop = end == std::string_view::npos ? text.size() : end + 2;
      out.append(text.substr(index, stop - index));
      index = stop;
      continue;
    }
    // String literal (escapes keep the next character opaque).
    if (c == '"') {
      out += c;
      ++index;
      while (index < text.size()) {
        out += text[index];
        if (text[index] == '\\' && index + 1 < text.size()) {
          out += text[index + 1];
          index += 2;
          continue;
        }
        if (text[index] == '"') {
          ++index;
          break;
        }
        ++index;
      }
      continue;
    }
    // Escaped identifier: the next whitespace terminates it.
    if (c == '\\') {
      size_t end = index + 1;
      while (end < text.size() && !isWhitespace(text[end]))
        ++end;
      out.append(text.substr(index, end - index));
      index = end;
      continue;
    }
    // Identifier boundary. Digits of a based literal are preceded by `'`, and
    // system task names by `$`; neither is a user identifier.
    const bool identifierStart =
        isIdentifierStart(c) &&
        !(index > 0 && (text[index - 1] == '\'' || text[index - 1] == '$' ||
                        text[index - 1] == '`'));
    if (identifierStart) {
      size_t end = index + 1;
      while (end < text.size() && isIdentifierChar(text[end]))
        ++end;
      out += mapGeneratedName(ctx, text.substr(index, end - index));
      index = end;
      continue;
    }
    out += c;
    ++index;
  }
  return out;
}

std::string generatedExpressionText(const ExpressionSyntax& expr,
                                    const EmitContext& ctx) {
  if (!ctx.generateSubst)
    return expressionText(expr);
  std::string text = dialectText(expr, ctx);
  // Exclude the leading trivia exactly like expressionText: comments and
  // newlines there belong to the surrounding construct, not the expression.
  const std::string leading = leadingTriviaText(expr.getFirstToken());
  if (!leading.empty() && text.size() >= leading.size() &&
      text.compare(0, leading.size(), leading) == 0)
    text.erase(0, leading.size());
  return std::string(trimView(text));
}

struct GenerateEmitter::Impl {
  const infer::InferredModule& inferred;
  EmitContext base;
  size_t cursor = 0;
  /// Module-body order range of the top-level generate construct currently
  /// being emitted. Nested members clamp inside this range so later module
  /// controls never apply retroactively.
  size_t constructOrder = 0;
  size_t constructEnd = 1;

  Impl(const infer::InferredModule& module, const EmitContext& ctx) :
      inferred(module), base(ctx) {}

  size_t generatedBlockOrder(size_t memberIndex) const {
    const size_t candidate = constructOrder + memberIndex;
    if (constructEnd <= constructOrder)
      return constructOrder;
    return std::min(candidate, constructEnd - 1);
  }

  EmitContext withSubst(const infer::GenerateSubst& subst) const {
    EmitContext ctx = base;
    ctx.generateSubst = &subst;
    ctx.generateModule = &inferred.ir;
    return ctx;
  }

  /// Appends one pass-through member, re-indented at @a indent and printed with
  /// the iteration's identifier substitution. The member's own source anchor
  /// precedes it.
  void appendMember(std::string& out, const MemberSyntax& member, int indent,
                    const EmitContext& ctx) const {
    appendLineDirective(out, ctx, member.getFirstToken().location());
    appendReindented(out, indent, dialectText(member, ctx));
  }

  /// Builds the local declarations of one iteration: inferred signals (sorted
  /// by name, mirroring the module declaration section) plus the synthesized
  /// FSM state constants and cs/ns registers. Returns an empty string when the
  /// iteration declares nothing.
  std::string iterationDeclarations(const infer::InferredGenerate& entry,
                                    int indent, const EmitContext& ctx) const {
    // Comments written above a declaration stay attached to its synthesized
    // declaration line (declarations are emitted sorted by name, not in source
    // order).
    std::map<std::string, const MemberSyntax*> declarationComments;
    for (const auto& member : entry.scope->members) {
      if (!member.syntax || member.kind != infer::GenerateMemberIR::Kind::Decl)
        continue;
      const auto addComment = [&](std::string_view name) {
        if (!name.empty())
          declarationComments.emplace(std::string(name), member.syntax);
      };
      switch (member.syntax->kind) {
        case SyntaxKind::MetaHDLNonPortDeclaration:
          addComment(
              member.syntax->as<MetaHDLNonPortDeclarationSyntax>().name.valueText());
          break;
        case SyntaxKind::DataDeclaration:
          for (const auto* declarator :
               member.syntax->as<DataDeclarationSyntax>().declarators) {
            if (declarator)
              addComment(declarator->name.valueText());
          }
          break;
        case SyntaxKind::NetDeclaration:
          for (const auto* declarator :
               member.syntax->as<NetDeclarationSyntax>().declarators) {
            if (declarator)
              addComment(declarator->name.valueText());
          }
          break;
        default:
          break;
      }
    }

    struct LocalEntry {
      std::string sourceName;
      DeclEntry declaration;
    };
    std::vector<LocalEntry> entries;
    for (const auto& signal : entry.signals) {
      if (signal.hasInitializer || signal.isInterface)
        continue;
      if (signal.direction != mhdlc::PortDir::NonPort)
        continue;
      if (signal.compilerGenerated)
        continue;
      entries.push_back(
          LocalEntry{signal.name,
                     DeclEntry{mapGeneratedName(ctx, signal.name),
                               localDeclarationText(signal, ctx)}});
    }
    for (const auto& block : entry.scope->blocks) {
      if (block.kind != infer::BlockIR::Kind::FSM || !block.syntax)
        continue;
      std::vector<DeclEntry> fsmEntries;
      collectFsmDeclarations(block.syntax->as<MetaHDLFSMStatementSyntax>(),
                             fsmEntries, ctx);
      for (auto& fsmEntry : fsmEntries)
        entries.push_back(LocalEntry{std::string(), std::move(fsmEntry)});
    }
    std::stable_sort(entries.begin(), entries.end(),
                     [](const LocalEntry& a, const LocalEntry& b) {
                       return a.declaration.sortKey < b.declaration.sortKey;
                     });
    std::string out;
    for (const auto& entry : entries) {
      if (auto comment = declarationComments.find(entry.sourceName);
          comment != declarationComments.end()) {
        appendLeadingComments(out, indent, comment->second->getFirstToken(),
                              /* skipFirstLine */ true);
      }
      appendLine(out, indent, entry.declaration.text);
    }
    return out;
  }

  /// Finds the inferred instance of @a member. Null for a hierarchical
  /// instantiation, which is printed as pass-through.
  const infer::InferredInstance* findInstance(
      const infer::InferredGenerate& entry, const MemberSyntax& member) const {
    for (const auto& instance : entry.instances) {
      if (instance.syntax == &member || instance.declaration == &member)
        return &instance;
    }
    return nullptr;
  }

  /// Output name of a local instance. An omitted name has no genvar to map, so
  /// it becomes `x_<module>_<iteration>` (plus an ordinal when one iteration
  /// declares several unnamed instances of the same module).
  std::string instanceOutputName(const infer::InferredGenerate& entry,
                                 const infer::InferredInstance& instance,
                                 const EmitContext& ctx) const {
    const std::string named = mapGeneratedName(ctx, instance.instanceName);
    if (!named.empty())
      return named;
    size_t ordinal = 0;
    for (const auto& other : entry.instances) {
      if (&other == &instance)
        break;
      if (other.instanceName.empty())
        ++ordinal;
    }
    std::string name = "x_" + instance.moduleName + "_" +
                       std::to_string(entry.iteration);
    if (ordinal != 0)
      name += "_" + std::to_string(ordinal + 1);
    return name;
  }

  std::string emitLoopIterations(const infer::GenerateNodeIR& node, int indent,
                                 const EmitContext& ctx);
  std::string emitSymbolicLoop(const infer::GenerateNodeIR& node, int indent,
                               const EmitContext& ctx);
  std::string emitSymbolicIfCase(const infer::GenerateNodeIR& node, int indent,
                                 const EmitContext& ctx);
  std::string emitSelectedBranch(const infer::GenerateNodeIR& node, int indent,
                                 const EmitContext& ctx);
  std::string emitNestedRegion(const infer::GenerateNodeIR& node, int indent,
                               const EmitContext& ctx);
  void emitMember(std::string& out, const infer::GenerateMemberIR& member,
                  int indent, const EmitContext& ctx,
                  const infer::InferredGenerate* entry);
  void emitScopeMembers(std::string& out, const infer::GenerateScopeIR& scope,
                        int indent, const EmitContext& ctx,
                        const infer::InferredGenerate* entry);
};

std::string GenerateEmitter::Impl::emitNestedRegion(
    const infer::GenerateNodeIR& node, int indent, const EmitContext& ctx) {
  if (node.branches.empty())
    return {};
  const infer::GenerateScopeIR& scope = node.branches.front().scope;
  std::string label = bodyLabel(node.branches.front().body);
  if (!label.empty())
    label = mapGeneratedName(ctx, label);
  else
    label = "genblk_" + std::to_string(node.order);

  std::string out;
  appendLineDirective(out, ctx, nodeLocation(node));
  appendLine(out, indent, "begin : " + label);
  emitScopeMembers(out, scope, indent + kBlockOffset, ctx, /* entry */ nullptr);
  appendLine(out, indent, "end");
  return out;
}

std::string GenerateEmitter::Impl::emitSymbolicLoop(
    const infer::GenerateNodeIR& node, int indent, const EmitContext&) {
  if (!node.planned || !node.symbolic ||
      node.syntax->kind != SyntaxKind::LoopGenerate)
    throwUnsupported("loop", nodeLocation(node));

  const infer::InferredGenerate* entry = nullptr;
  if (cursor < inferred.generates.size() &&
      inferred.generates[cursor].node == &node) {
    entry = &inferred.generates[cursor++];
  }
  if (!entry)
    throwUnsupported("loop", nodeLocation(node));

  auto& loop = node.syntax->as<LoopGenerateSyntax>();
  EmitContext inner = withSubst(entry->subst);
  std::string label = bodyLabel(loop.block);
  if (!label.empty())
    label = mapGeneratedName(inner, label);
  else
    label = "genblk_" + std::to_string(node.order);

  std::string header = "for (genvar ";
  header += loop.identifier.valueText();
  header += " = ";
  header += generatedExpressionText(*loop.initialExpr, inner);
  header += "; ";
  header += generatedExpressionText(*loop.stopExpr, inner);
  header += "; ";
  header += generatedExpressionText(*loop.iterationExpr, inner);
  header += ") begin : " + label;

  std::string out;
  appendLineDirective(out, inner, nodeLocation(node));
  appendLine(out, indent, header);
  std::string declarations =
      iterationDeclarations(*entry, indent + kBlockOffset, inner);
  if (!declarations.empty()) {
    appendLineDirective(out, inner, nodeLocation(node));
    out += declarations;
  }
  emitScopeMembers(out, *entry->scope, indent + kBlockOffset, inner, entry);
  appendLine(out, indent, "end");
  return out;
}

std::string GenerateEmitter::Impl::emitSymbolicIfCase(
    const infer::GenerateNodeIR& node, int indent, const EmitContext& ctx) {
  if (!node.planned || !node.symbolic)
    throwUnsupported(node.kind == infer::GenerateKind::If ? "if" : "case",
                     nodeLocation(node));

  const auto emitBranch = [&](std::string& out, size_t index,
                              std::string_view prefix, int branchIndent) {
    const infer::InferredGenerate* entry = nullptr;
    if (cursor < inferred.generates.size() &&
        inferred.generates[cursor].node == &node) {
      entry = &inferred.generates[cursor++];
    }
    if (!entry || entry->branch != index)
      throwUnsupported(node.kind == infer::GenerateKind::If ? "if" : "case",
                       nodeLocation(node));

    const auto& branch = node.branches[index];
    std::string label = bodyLabel(branch.body);
    if (!label.empty())
      label = mapGeneratedName(ctx, label);
    else
      label = "genblk_" + std::to_string(node.order) + "_" +
              std::to_string(index);

    appendLine(out, branchIndent,
               std::string(prefix) + "begin : " + label);
    EmitContext inner = withSubst(entry->subst);
    std::string declarations =
        iterationDeclarations(*entry, branchIndent + kBlockOffset, inner);
    if (!declarations.empty()) {
      appendLineDirective(out, inner, nodeLocation(node));
      out += declarations;
    }
    emitScopeMembers(out, *entry->scope, branchIndent + kBlockOffset, inner,
                     entry);
    appendLine(out, branchIndent, "end");
  };

  std::string out;
  appendLineDirective(out, ctx, nodeLocation(node));
  if (node.kind == infer::GenerateKind::If) {
    auto& ifGenerate = node.syntax->as<IfGenerateSyntax>();
    const std::string condition =
        generatedExpressionText(*ifGenerate.condition, ctx);
    const auto emitIfBranch = [&](size_t index, std::string_view leader) {
      const auto& branch = node.branches[index];
      std::string label = bodyLabel(branch.body);
      label = label.empty() ? "genblk_" + std::to_string(node.order) + "_" +
                                  std::to_string(index)
                            : mapGeneratedName(ctx, label);
      appendLine(out, indent, std::string(leader) + "begin : " + label);
      const infer::InferredGenerate* entry = nullptr;
      if (cursor < inferred.generates.size() &&
          inferred.generates[cursor].node == &node)
        entry = &inferred.generates[cursor++];
      if (!entry || entry->branch != index)
        throwUnsupported("if", nodeLocation(node));
      EmitContext inner = withSubst(entry->subst);
      std::string declarations =
          iterationDeclarations(*entry, indent + kBlockOffset, inner);
      if (!declarations.empty()) {
        appendLineDirective(out, inner, nodeLocation(node));
        out += declarations;
      }
      emitScopeMembers(out, *entry->scope, indent + kBlockOffset, inner, entry);
      appendLine(out, indent, "end");
    };
    emitIfBranch(0, "if (" + condition + ") ");
    if (node.branches.size() > 1)
      emitIfBranch(1, "else ");
    return out;
  }

  auto& caseGenerate = node.syntax->as<CaseGenerateSyntax>();
  const std::string selector =
      generatedExpressionText(*caseGenerate.condition, ctx);
  appendLine(out, indent,
             std::string(caseGenerate.keyword.valueText()) + " (" + selector +
                 ")");
  for (size_t index = 0; index < node.branches.size(); ++index) {
    const CaseItemSyntax* item = node.branches[index].item;
    std::string prefix;
    if (item && item->kind == SyntaxKind::StandardCaseItem) {
      const auto& standard = item->as<StandardCaseItemSyntax>();
      for (size_t expression = 0; expression < standard.expressions.size();
           ++expression) {
        if (expression)
          prefix += ", ";
        const ExpressionSyntax* label = standard.expressions[expression];
        if (label)
          prefix += generatedExpressionText(*label, ctx);
      }
      prefix += ": ";
    }
    else {
      prefix = "default: ";
    }
    emitBranch(out, index, prefix, indent + kBlockOffset);
  }
  appendLine(out, indent, "endcase");
  return out;
}

std::string GenerateEmitter::Impl::emitSelectedBranch(
    const infer::GenerateNodeIR& node, int indent, const EmitContext& ctx) {
  if (!node.planned)
    throwUnsupported(node.kind == infer::GenerateKind::If ? "if" : "case",
                     nodeLocation(node));
  if (node.plannedBranch >= node.branches.size())
    return {};

  const infer::InferredGenerate* entry = nullptr;
  if (cursor < inferred.generates.size() &&
      inferred.generates[cursor].node == &node) {
    entry = &inferred.generates[cursor++];
  }
  if (!entry)
    throwUnsupported(node.kind == infer::GenerateKind::If ? "if" : "case",
                     nodeLocation(node));

  const infer::GenerateBranchIR& branch = node.branches[node.plannedBranch];
  std::string label = bodyLabel(branch.body);
  if (!label.empty())
    label = mapGeneratedName(ctx, label);
  else
    label = "genblk_" + std::to_string(node.order);

  EmitContext inner = withSubst(entry->subst);
  std::string declarations =
      iterationDeclarations(*entry, indent + kBlockOffset, inner);
  if (declarations.empty() && entry->scope->members.empty())
    return {};

  std::string out;
  appendLineDirective(out, inner,
                      branch.body ? branch.body->getFirstToken().location()
                                  : nodeLocation(node));
  appendLine(out, indent, "begin : " + label);
  if (!declarations.empty()) {
    appendLineDirective(out, inner, nodeLocation(node));
    out += declarations;
  }
  emitScopeMembers(out, *entry->scope, indent + kBlockOffset, inner, entry);
  appendLine(out, indent, "end");
  return out;
}

void GenerateEmitter::Impl::emitMember(std::string& out,
                                       const infer::GenerateMemberIR& member,
                                       int indent, const EmitContext& ctx,
                                       const infer::InferredGenerate* entry) {
  if (!member.syntax)
    return;

  if (member.node) {
    const infer::GenerateNodeIR& nested = *member.node;
    if (nested.kind == infer::GenerateKind::Region) {
      out += emitNestedRegion(nested, indent, ctx);
      return;
    }
    if (nested.kind == infer::GenerateKind::Loop && nested.planned) {
      if (nested.symbolic)
        out += emitSymbolicLoop(nested, indent, ctx);
      else
        out += emitLoopIterations(nested, indent, ctx);
      return;
    }
    if ((nested.kind == infer::GenerateKind::If ||
         nested.kind == infer::GenerateKind::Case) &&
        nested.planned) {
      if (nested.symbolic)
        out += emitSymbolicIfCase(nested, indent, ctx);
      else
        out += emitSelectedBranch(nested, indent, ctx);
      return;
    }
    if (nested.containsMetaHDL)
      throwUnsupported(nested.kind == infer::GenerateKind::Loop ? "loop"
                           : nested.kind == infer::GenerateKind::If ? "if"
                                                                    : "case",
                       nodeLocation(nested));
    // A pure SystemVerilog construct (a symbolic loop, or an if/case without
    // MetaHDL) is printed with the iteration's substitution.
    appendMember(out, *member.syntax, indent, ctx);
    return;
  }

  switch (member.kind) {
    case infer::GenerateMemberIR::Kind::Verbatim:
    case infer::GenerateMemberIR::Kind::Parameter:
      appendMember(out, *member.syntax, indent, ctx);
      return;
    case infer::GenerateMemberIR::Kind::Decl: {
      // A MetaHDL declaration is synthesized from the inference tables of a
      // loop iteration; outside one (a nested region) it cannot be emitted.
      if (member.syntax->kind == SyntaxKind::MetaHDLNonPortDeclaration) {
        if (entry == nullptr)
          throwUnsupported("nonport", member.syntax->getFirstToken().location());
        return;
      }
      if (member.syntax->kind == SyntaxKind::PortDeclaration ||
          member.syntax->kind == SyntaxKind::MetaHDLForcePortDeclaration)
        throwUnsupported("port declaration",
                         member.syntax->getFirstToken().location());
      // Inside a loop body the inferred declarations are synthesized above;
      // only initialized declarations (printed verbatim) stay at their slot.
      // In a nested region no declaration was inferred, so every one is
      // pass-through.
      if (member.syntax->kind == SyntaxKind::DataDeclaration) {
        auto& declaration = member.syntax->as<DataDeclarationSyntax>();
        if (entry == nullptr || hasDeclaratorInitializer(declaration))
          appendMember(out, *member.syntax, indent, ctx);
        return;
      }
      if (member.syntax->kind == SyntaxKind::NetDeclaration) {
        auto& declaration = member.syntax->as<NetDeclarationSyntax>();
        if (entry == nullptr || hasDeclaratorInitializer(declaration))
          appendMember(out, *member.syntax, indent, ctx);
        return;
      }
      if (entry == nullptr)
        appendMember(out, *member.syntax, indent, ctx);
      return;
    }
    case infer::GenerateMemberIR::Kind::Block: {
      switch (member.syntax->kind) {
        case SyntaxKind::MetaHDLFFStatement: {
          if (entry == nullptr)
            throwUnsupported("ff", member.syntax->getFirstToken().location());
          std::string body;
          appendLineDirective(body, ctx, member.syntax->getFirstToken().location());
          appendFfBlock(body,
                        member.syntax->as<MetaHDLFFStatementSyntax>(),
                        inferred.ir, generatedBlockOrder(member.index), ctx, indent);
          out += body;
          return;
        }
        case SyntaxKind::MetaHDLFSMStatement:
        case SyntaxKind::MetaHDLFSMNCStatement: {
          if (entry == nullptr)
            throwUnsupported("fsm", member.syntax->getFirstToken().location());
          std::string body;
          appendLineDirective(body, ctx, member.syntax->getFirstToken().location());
          appendFsmBlock(body,
                         member.syntax->as<MetaHDLFSMStatementSyntax>(),
                         inferred.ir, generatedBlockOrder(member.index), ctx, indent);
          out += body;
          return;
        }
        case SyntaxKind::MetaHDLRawCode:
          throwUnsupported("rawcode", member.syntax->getFirstToken().location());
        case SyntaxKind::MetaHDLControlStatement:
          throwUnsupported("metahdl control",
                           member.syntax->getFirstToken().location());
        case SyntaxKind::MetaHDLMessageStatement:
          throwUnsupported("metahdl message",
                           member.syntax->getFirstToken().location());
        case SyntaxKind::MetaHDLExitStatement:
          throwUnsupported("metahdl exit", member.syntax->getFirstToken().location());
        case SyntaxKind::MetaHDLParseStatement:
          throwUnsupported("metahdl parse",
                           member.syntax->getFirstToken().location());
        default:
          appendMember(out, *member.syntax, indent, ctx);
          return;
      }
    }
    case infer::GenerateMemberIR::Kind::Instance: {
      const infer::InferredInstance* instance =
          entry ? findInstance(*entry, *member.syntax) : nullptr;
      if (!instance) {
        // A MetaHDL-only instance outside an inferred iteration cannot be
        // expanded; the lowerability check rejects it before this point. A
        // plain SystemVerilog instantiation and a hierarchical instantiation
        // are printed as pass-through.
        const bool plain =
            !member.containsMetaHDL ||
            (member.syntax->kind == SyntaxKind::MetaHDLInstance &&
             infer::isPlainSVInstance(member.syntax->as<MetaHDLInstanceSyntax>()));
        if (!plain)
          throwUnsupported("instance", member.syntax->getFirstToken().location());
        appendMember(out, *member.syntax, indent, ctx);
        return;
      }
      if (isInstanceArray(*instance)) {
        // Instance arrays keep their source form; inference already resolved
        // the connections and inferred enclosing ports.
        if (instanceArrayRequiresScalarExpansion(*instance)) {
          throw LowerError(Diagnostic{
              "mhdl::lower.instance-array",
              "instance array '" + instanceOutputName(*entry, *instance, ctx) +
                  "' uses non-explicit connection forms (rules, ordered, "
                  "implicit named, wildcard, or omitted ports); expand it "
                  "into scalar instances or use explicit .port(actual) "
                  "connections",
              member.syntax->getFirstToken().location()});
        }
        appendMember(out, *member.syntax, indent, ctx);
        return;
      }
      std::string body;
      appendLineDirective(body, ctx, instance->location);
      appendInstanceBlock(body, *instance,
                          instanceOutputName(*entry, *instance, ctx), ctx, indent);
      out += body;
      return;
    }
    case infer::GenerateMemberIR::Kind::Subroutine:
      // Functions and tasks are standard SystemVerilog; keep them verbatim.
      appendMember(out, *member.syntax, indent, ctx);
      return;
    case infer::GenerateMemberIR::Kind::Nested:
      break;
  }
}

void GenerateEmitter::Impl::emitScopeMembers(
    std::string& out, const infer::GenerateScopeIR& scope, int indent,
    const EmitContext& ctx, const infer::InferredGenerate* entry) {
  for (const auto& member : scope.members)
    emitMember(out, member, indent, ctx, entry);
}

std::string GenerateEmitter::Impl::emitLoopIterations(
    const infer::GenerateNodeIR& node, int, const EmitContext&) {
  // Every loop with iterations is inferred symbolically and emitted by
  // emitSymbolicLoop. Only a provably zero-trip constant loop reaches this
  // path, and it elaborates to nothing.
  if (!node.planned)
    throwUnsupported("loop", nodeLocation(node));
  return {};
}

GenerateEmitter::GenerateEmitter(const infer::InferredModule& inferred,
                                 const EmitContext& ctx) :
    impl_(std::make_unique<Impl>(inferred, ctx)) {}

GenerateEmitter::~GenerateEmitter() = default;

std::string GenerateEmitter::emit(const infer::GenerateNodeIR& node) {
  const auto [constructOrder, constructEnd] =
      generateConstructOrderRange(impl_->inferred.ir, node);
  impl_->constructOrder = constructOrder;
  impl_->constructEnd = constructEnd;

  if (const auto gap = infer::findGenerateGap(node)) {
    const slang::SourceLocation location =
        gap->member ? gap->member->getFirstToken().location()
                    : nodeLocation(node);
    throwUnsupported(gap->label, location);
  }

  std::string inner;
  switch (node.kind) {
    case infer::GenerateKind::Loop:
      if (node.symbolic)
        inner = impl_->emitSymbolicLoop(node, kModuleIndent + kBlockOffset,
                                        impl_->base);
      else
        inner = impl_->emitLoopIterations(node, kModuleIndent + kBlockOffset,
                                          impl_->base);
      break;
    case infer::GenerateKind::Region:
      for (const auto& branch : node.branches)
        impl_->emitScopeMembers(inner, branch.scope,
                                kModuleIndent + kBlockOffset, impl_->base,
                                /* entry */ nullptr);
      break;
    case infer::GenerateKind::If:
    case infer::GenerateKind::Case:
      if (node.symbolic)
        inner = impl_->emitSymbolicIfCase(node, kModuleIndent + kBlockOffset,
                                          impl_->base);
      else
        inner = impl_->emitSelectedBranch(node, kModuleIndent + kBlockOffset,
                                          impl_->base);
      break;
  }
  if (inner.empty())
    return {};

  std::string out;
  appendLineDirective(out, impl_->base, nodeLocation(node));
  appendLine(out, kModuleIndent, "generate");
  out += inner;
  appendLine(out, kModuleIndent, "endgenerate");
  return out;
}

} // namespace mhdlc::lower
