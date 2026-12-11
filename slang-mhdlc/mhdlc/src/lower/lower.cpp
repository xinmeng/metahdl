#include "mhdlc/lower/lower.hh"

#include <algorithm>
#include <stdexcept>
#include <vector>

#include "mhdlc/lower/lower_internal.hh"
#include "slang/syntax/SyntaxPrinter.h"

namespace mhdlc::lower {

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

int portGroupRank(mhdlc::PortDir dir) {
  switch (dir) {
    case mhdlc::PortDir::Input:
      return 0;
    case mhdlc::PortDir::Output:
      return 1;
    case mhdlc::PortDir::Inout:
      return 2;
    case mhdlc::PortDir::Interface:
      return 3;
    case mhdlc::PortDir::NonPort:
      break;
  }
  return 4;
}

bool isInstanceDeclaration(const infer::ModuleIR& ir,
                           const slang::syntax::DataDeclarationSyntax& decl) {
  for (const auto& instance : ir.instances) {
    if (instance.declaration == &decl)
      return true;
  }
  return false;
}

/// Members that are replaced by synthesized declarations or consumed by
/// lowering. Everything else is emitted as an unmodified body member.
bool isSynthesizedMember(const slang::syntax::MemberSyntax& member,
                         const infer::ModuleIR& ir) {
  using slang::syntax::SyntaxKind;
  switch (member.kind) {
    case SyntaxKind::PortDeclaration:
    case SyntaxKind::NetDeclaration:
    case SyntaxKind::ParameterDeclarationStatement:
    case SyntaxKind::MetaHDLNonPortDeclaration:
    case SyntaxKind::MetaHDLControlStatement:
    case SyntaxKind::MetaHDLMessageStatement:
    case SyntaxKind::MetaHDLParseStatement:
      return true;
    case SyntaxKind::MetaHDLExitStatement:
      // `metahdl exit;` terminates the compiler run; it is never emitted.
      return true;
    case SyntaxKind::DataDeclaration:
      return !isInstanceDeclaration(ir, member.as<slang::syntax::DataDeclarationSyntax>());
    default:
      return false;
  }
}

/// The module header carries one global alphabetical port list, matching the
/// legacy mhdlc output (its ports live in a std::map). Direction grouping is
/// applied only to the declaration section by orderedPorts().
std::vector<const infer::InferredPort*> headerPorts(const infer::InferredModule& inferred) {
  std::vector<const infer::InferredPort*> ports;
  ports.reserve(inferred.ports.size());
  for (const auto& port : inferred.ports) {
    if (port.info.dir != mhdlc::PortDir::NonPort)
      ports.push_back(&port);
  }
  std::sort(ports.begin(), ports.end(),
            [](const infer::InferredPort* a, const infer::InferredPort* b) {
              return a->name < b->name;
            });
  return ports;
}

void appendModuleHeader(std::string& out, const infer::InferredModule& inferred) {
  auto ports = headerPorts(inferred);
  out += "module " + inferred.iface.name;
  if (ports.empty()) {
    out += " ();\n\n";
    return;
  }
  out += " (\n";
  for (size_t i = 0; i < ports.size(); ++i) {
    out.append(static_cast<size_t>(kModuleIndent), ' ');
    out += ports[i]->name;
    if (i + 1 != ports.size())
      out += ",";
    out += "\n";
  }
  out += ");\n\n";
}

void appendRawCode(std::string& out, const slang::syntax::MetaHDLRawCodeSyntax& raw) {
  // The lexer captured the block verbatim, including its leading newline.
  for (const auto& token : raw.content)
    out += token.rawText();
  if (!out.empty() && out.back() != '\n')
    out += '\n';
}

} // namespace

std::vector<const infer::InferredPort*> orderedPorts(const infer::InferredModule& inferred) {
  std::vector<const infer::InferredPort*> ports;
  ports.reserve(inferred.ports.size());
  for (const auto& port : inferred.ports) {
    if (port.info.dir == mhdlc::PortDir::NonPort)
      continue;
    ports.push_back(&port);
  }
  // Declaration section only: inferred.ports is already sorted by name, so a
  // stable sort moves the direction groups around while keeping alphabetical
  // order inside each group. The header list is global (see headerPorts).
  std::stable_sort(ports.begin(), ports.end(),
                   [](const infer::InferredPort* a, const infer::InferredPort* b) {
                     return portGroupRank(a->info.dir) < portGroupRank(b->info.dir);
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

std::string expressionText(const slang::syntax::ExpressionSyntax& expr) {
  const std::string text = syntaxText(expr);
  const std::string_view view = trim(text);
  return std::string(view);
}

std::string effectiveControlName(const infer::ModuleIR& ir, std::string_view name,
                                 size_t order, std::string_view fallback) {
  const infer::ControlIR* selected = nullptr;
  for (const auto& control : ir.controls) {
    if (std::string_view(control.name) != name ||
        control.op != infer::ControlIR::Op::Assign || control.order > order ||
        !control.value ||
        control.value->kind != slang::syntax::SyntaxKind::IdentifierName)
      continue;
    if (!selected || control.order >= selected->order)
      selected = &control;
  }
  if (!selected)
    return std::string(fallback);
  return std::string(
      selected->value->as<slang::syntax::IdentifierNameSyntax>().identifier.valueText());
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

std::string lowerToSystemVerilog(const slang::syntax::MetaHDLModuleSyntax& unit,
                                 const infer::InferredModule& inferred,
                                 const Options& opt) {
  std::string out;
  appendModuleHeader(out, inferred);

  // Tasks 28/29 replace ff/fsm members; top-level FSM blocks additionally
  // contribute state constants, indices and cs/ns registers to the
  // declarations. Nested generate members are still printed verbatim (Task 30+
  // / W4b own generate lowering), so only top-level members are collected here.
  std::vector<DeclEntry> extraDecls;
  for (const auto* member : unit.members) {
    if (!member ||
        (member->kind != slang::syntax::SyntaxKind::MetaHDLFSMStatement &&
         member->kind != slang::syntax::SyntaxKind::MetaHDLFSMNCStatement))
      continue;
    collectFsmDeclarations(member->as<slang::syntax::MetaHDLFSMStatementSyntax>(),
                           extraDecls);
  }
  appendDeclarations(out, inferred, unit, opt, extraDecls);

  size_t fallbackOrder = 0;
  for (const auto* member : unit.members) {
    const size_t memberOrder = fallbackOrder++;
    if (!member || isSynthesizedMember(*member, inferred.ir))
      continue;

    if (member->kind == slang::syntax::SyntaxKind::MetaHDLFFStatement) {
      const infer::BlockIR* block = inferred.ir.findBlock(*member);
      appendFfBlock(out,
                    member->as<slang::syntax::MetaHDLFFStatementSyntax>(),
                    inferred.ir, block ? block->order : memberOrder);
      appendBlankLine(out);
      continue;
    }

    if (member->kind == slang::syntax::SyntaxKind::MetaHDLFSMStatement ||
        member->kind == slang::syntax::SyntaxKind::MetaHDLFSMNCStatement) {
      const infer::BlockIR* block = inferred.ir.findBlock(*member);
      appendFsmBlock(out,
                     member->as<slang::syntax::MetaHDLFSMStatementSyntax>(),
                     inferred.ir, block ? block->order : memberOrder);
      appendBlankLine(out);
      continue;
    }

    if (member->kind == slang::syntax::SyntaxKind::MetaHDLRawCode) {
      appendRawCode(out, member->as<slang::syntax::MetaHDLRawCodeSyntax>());
      appendBlankLine(out);
      continue;
    }

    appendReindented(out, kModuleIndent, syntaxText(*member));
    appendBlankLine(out);
  }

  out += "endmodule\n";
  return out;
}

std::string lowerToVerilog(const slang::syntax::MetaHDLModuleSyntax&,
                           const infer::InferredModule&, const Options&) {
  throw std::runtime_error("lowerToVerilog is not implemented in W4a");
}

} // namespace mhdlc::lower
