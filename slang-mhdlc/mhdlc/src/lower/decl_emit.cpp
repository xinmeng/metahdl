#include <algorithm>
#include <string>
#include <string_view>
#include <vector>

#include "mhdlc/infer/width.hh"
#include "mhdlc/lower/lower_internal.hh"

namespace mhdlc::lower {

namespace {

constexpr int kBodyIndent = 3;

std::string_view directionKeyword(mhdlc::PortDir dir) {
  switch (dir) {
    case mhdlc::PortDir::Input:
      return "input";
    case mhdlc::PortDir::Output:
      return "output";
    case mhdlc::PortDir::Inout:
      return "inout";
    case mhdlc::PortDir::Interface:
    case mhdlc::PortDir::NonPort:
      break;
  }
  return "";
}

/// Forced width output must not turn an unresolved symbolic join into a bogus
/// scalar range; such widths are a fatal inference diagnostic.
std::string forcedRange(const infer::WidthExpr& width, bool force) {
  std::string range = infer::widthRangeText(width);
  if (range.empty() && force && !width.isUnknown() && !width.containsMax())
    range = "0:0";
  return range;
}

std::string portDeclaration(const infer::InferredPort& port, const Options& opt) {
  const mhdlc::PortInfo& info = port.info;
  if (info.dir == mhdlc::PortDir::Interface) {
    std::string text;
    text += info.typeText.empty() ? "interface" : info.typeText;
    if (!info.modport.empty()) {
      text += '.';
      text += info.modport;
    }
    text += ' ';
    text += info.name;
    text += ';';
    return text;
  }

  std::string text(directionKeyword(info.dir));
  text += ' ';
  if (info.dir == mhdlc::PortDir::Inout) {
    // SystemVerilog requires inout ports to be nets. `inout logic` would
    // declare a variable and fail elaboration (InOutPortCannotBeVariable).
    text += "wire";
    if (!info.typeText.empty() && info.typeText != "wire") {
      text += ' ';
      text += info.typeText;
    }
  }
  else {
    text += info.typeText.empty() ? "logic" : info.typeText;
  }
  std::string range = info.widthExpr;
  if (range.empty() && opt.forceWidthOutput)
    range = "0:0";
  if (!range.empty()) {
    text += " [";
    text += range;
    text += ']';
  }
  text += ' ';
  text += info.name;
  text += ';';
  return text;
}

/// Emits type parameters from their original member text: ParamIR does not keep
/// the type-parameter default, so re-printing the member is the only lossless
/// option in W4a (full CST fidelity is Task 31).
void appendTypeParameters(std::string& out, const infer::InferredModule& inferred,
                          const slang::syntax::MetaHDLModuleSyntax& unit,
                          std::vector<std::string>& handled) {
  using namespace slang::syntax;
  for (const auto* member : unit.members) {
    if (!member || member->kind != SyntaxKind::ParameterDeclarationStatement)
      continue;
    auto& statement = member->as<ParameterDeclarationStatementSyntax>();
    auto& parameter = *statement.parameter;
    if (parameter.kind != SyntaxKind::TypeParameterDeclaration)
      continue;
    auto& typeParams = parameter.as<TypeParameterDeclarationSyntax>();
    bool matches = false;
    for (const auto* declarator : typeParams.declarators) {
      if (!declarator || declarator->name.isMissing())
        continue;
      const std::string name(declarator->name.valueText());
      for (const auto& param : inferred.ir.params) {
        if (param.name == name && !param.defaultValue) {
          matches = true;
          handled.push_back(name);
          break;
        }
      }
    }
    if (matches)
      appendReindented(out, kBodyIndent, syntaxText(*member));
  }
}

} // namespace

void appendDeclarations(std::string& out, const infer::InferredModule& inferred,
                        const slang::syntax::MetaHDLModuleSyntax& unit,
                        const Options& opt, const std::vector<DeclEntry>& extraDecls) {
  // Parameters and localparams, in declaration order.
  bool anyParameter = false;
  std::vector<std::string> handledParams;
  appendTypeParameters(out, inferred, unit, handledParams);
  anyParameter = !handledParams.empty();

  for (const auto& param : inferred.ir.params) {
    if (!param.defaultValue)
      continue;
    if (std::find(handledParams.begin(), handledParams.end(), param.name) !=
        handledParams.end())
      continue;
    std::string text = param.local ? "localparam " : "parameter ";
    text += param.name;
    text += " = ";
    text += expressionText(*param.defaultValue);
    text += ';';
    appendLine(out, kBodyIndent, text);
    anyParameter = true;
  }
  if (anyParameter)
    appendBlankLine(out);

  // Port declarations: one global alphabetical list shared with the header.
  auto ports = orderedPorts(inferred);
  if (!ports.empty()) {
    for (const auto* port : ports)
      appendLine(out, kBodyIndent, portDeclaration(*port, opt));
    appendBlankLine(out);
  }

  // Internal (non-port) net declarations plus FSM-synthesized declarations,
  // sorted like mhdlc's alphabetical symbol table.
  std::vector<DeclEntry> entries = extraDecls;
  for (const auto& signal : inferred.signals) {
    if (signal.direction != mhdlc::PortDir::NonPort)
      continue;
    std::string text = "logic";
    const std::string range = forcedRange(signal.width, opt.forceWidthOutput);
    if (!range.empty()) {
      text += " [";
      text += range;
      text += ']';
    }
    text += ' ';
    text += signal.name;
    text += ';';
    entries.push_back(DeclEntry{signal.name, std::move(text)});
  }

  std::stable_sort(entries.begin(), entries.end(),
                   [](const DeclEntry& a, const DeclEntry& b) {
                     return a.sortKey < b.sortKey;
                   });
  for (const auto& entry : entries)
    appendLine(out, kBodyIndent, entry.text);
  if (!entries.empty())
    appendBlankLine(out);
}

} // namespace mhdlc::lower
