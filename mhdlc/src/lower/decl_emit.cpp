#include <algorithm>
#include <cctype>
#include <string>
#include <string_view>
#include <vector>

#include "mhdlc/infer/width.hh"
#include "mhdlc/lower/lower_internal.hh"

namespace mhdlc::lower {

namespace {

constexpr int kBodyIndent = 3;

bool hasWildcardImport(const slang::syntax::MetaHDLModuleSyntax& unit,
                       std::string_view package, const EmitContext& ctx) {
  for (const auto* member : unit.members) {
    if (!member || includedMember(*member, ctx) ||
        member->kind != slang::syntax::SyntaxKind::PackageImportDeclaration)
      continue;
    auto& decl = member->as<slang::syntax::PackageImportDeclarationSyntax>();
    for (const auto* item : decl.items) {
      if (item && item->package.valueText() == package && item->item.valueText() == "*")
        return true;
    }
  }
  return false;
}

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

/// True for the predefined integer atom types. SystemVerilog forbids a packed
/// dimension on these (`int [31:0]` is illegal); the type already fixes the
/// width, so the numeric range must not be appended.
bool isPredefinedIntegerType(std::string_view typeText) {
  const size_t space = typeText.find(' ');
  const std::string_view keyword =
      space == std::string_view::npos ? typeText : typeText.substr(0, space);
  return keyword == "int" || keyword == "integer" || keyword == "byte" ||
         keyword == "shortint" || keyword == "longint" || keyword == "time";
}

/// ` = <expr>` when the port declaration carries a default value, else empty.
/// The default belongs to the port declaration, so it is re-emitted from the
/// declarator after the synthesized direction/type. Its absence for the other
/// declarators of a multi-declarator declaration is intentional: each port is
/// printed as its own declaration.
std::string portDefaultValue(const infer::InferredModule& inferred,
                             std::string_view name) {
  const infer::DeclIR* decl = inferred.ir.findDecl(name);
  if (!decl || !decl->declarator || !decl->declarator->initializer)
    return {};
  std::string value = expressionText(*decl->declarator->initializer->expr);
  if (value.empty())
    return {};
  return " = " + value;
}

/// Trims surrounding whitespace from synthesized type text.
std::string_view trimTypeText(std::string_view text) {
  size_t begin = 0;
  while (begin < text.size() &&
         std::isspace(static_cast<unsigned char>(text[begin])))
    ++begin;
  size_t end = text.size();
  while (end > begin &&
         std::isspace(static_cast<unsigned char>(text[end - 1])))
    --end;
  return text.substr(begin, end - begin);
}

/// Appends a data port's unpacked dimensions after the port name. PortInfo
/// stores the inner text without brackets, joined by `][` for multiple
/// dimensions, so one bracket pair wraps the whole run (`[3:0][7:0]`). The
/// packed range stays separate: the dimensions are storage shape, not width.
void appendPortDimensions(std::string& text, const mhdlc::PortInfo& info) {
  if (info.arrayDimExpr.empty())
    return;
  text += " [";
  text += info.arrayDimExpr;
  text += ']';
}

/// Forced width output must not turn an unresolved symbolic join into a bogus
/// scalar range; such widths are a fatal inference diagnostic.
std::string forcedRange(const infer::WidthExpr& width, bool force) {
  std::string range = infer::widthRangeText(width);
  if (range.empty() && force && !width.isUnknown() && !width.containsUnknown())
    range = "0:0";
  return range;
}

/// Verilog-2001 signing suffix for a declared signal. `unsigned` is the
/// default and is omitted; `signed` must be kept or the declared range would
/// silently change meaning.
std::string verilogSigning(const infer::InferredModule& inferred, std::string_view name) {
  const infer::DeclIR* decl = inferred.ir.findDecl(name);
  if (!decl || !decl->type)
    return {};
  const slang::parsing::Token signing = [&decl]() -> slang::parsing::Token {
    using namespace slang::syntax;
    if (decl->type->kind == SyntaxKind::ImplicitType)
      return decl->type->as<ImplicitTypeSyntax>().signing;
    if (IntegerTypeSyntax::isKind(decl->type->kind))
      return decl->type->as<IntegerTypeSyntax>().signing;
    return {};
  }();
  if (!signing.isMissing() && signing.valueText() == "signed")
    return " signed";
  return {};
}

/// Verilog-2001 port declaration: the port list stays non-ANSI (names only,
/// legacy structure), so the direction and the net/variable type are declared
/// here. Outputs written by procedural blocks must be `reg`; everything a
/// Verilog-2001 port can be otherwise is a `wire`.
std::string verilogPortDeclaration(const infer::InferredPort& port, const Options& opt,
                                   const infer::InferredModule& inferred) {
  const mhdlc::PortInfo& info = port.info;
  if (info.dir == mhdlc::PortDir::Interface) {
    // Verilog-2001 has no interfaces at all. The instance connection check
    // reports the same limitation later; report the port itself first so the
    // diagnostic names the unsupported declaration.
    slang::SourceLocation location;
    for (const auto& instance : inferred.instances) {
      for (const auto& connection : instance.connections) {
        if (connection.direction == mhdlc::PortDir::Interface &&
            connection.netName == info.name && connection.location.valid()) {
          location = connection.location;
          break;
        }
      }
      if (location.valid())
        break;
    }
    throw LowerError(Diagnostic{
        "mhdl::verilog-unsupported",
        "interface port '" + info.name +
            "' cannot be represented in Verilog-2001",
        location});
  }
  std::string text(directionKeyword(info.dir));
  text += ' ';
  const bool proceduralOutput =
      info.dir == mhdlc::PortDir::Output &&
      port.driverKind == infer::DriverKind::Procedural;
  text += proceduralOutput ? "reg" : "wire";
  text += verilogSigning(inferred, port.name);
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
  // A data-port unpacked dimension follows the name in both ANSI-style SV port
  // declarations and Verilog-2001 non-ANSI port declarations.
  appendPortDimensions(text, info);
  text += ';';
  return text;
}

std::string portDeclaration(const infer::InferredPort& port, const Options& opt,
                            const infer::InferredModule& inferred,
                            const EmitContext& ctx) {
  if (ctx.verilog())
    return verilogPortDeclaration(port, opt, inferred);

  const mhdlc::PortInfo& info = port.info;
  if (info.dir == mhdlc::PortDir::Interface) {
    // An inferred interface port carries the child's interface type and
    // modport; a packed range never applies, only an unpacked array shape.
    std::string text;
    text += info.typeText.empty() ? "interface" : info.typeText;
    if (!info.modport.empty()) {
      text += '.';
      text += info.modport;
    }
    text += ' ';
    text += info.name;
    appendPortDimensions(text, info);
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
  else if (info.typeText.empty()) {
    text += "logic";
  }
  else {
    text += info.typeText;
  }
  if (info.isTyped) {
    // A typed port is declared by its type name/text. Appending widthExpr
    // would declare a second packed dimension (`frame_s [32:0]`), and
    // forceWidthOutput must not add `[0:0]` to a named type either. An
    // unpacked declarator dimension is independent of the packed type width
    // and stays after the name.
    text += ' ';
    text += info.name;
    appendPortDimensions(text, info);
    text += portDefaultValue(inferred, info.name);
    text += ';';
    return text;
  }
  std::string range = info.widthExpr;
  if (range.empty() && opt.forceWidthOutput)
    range = "0:0";
  // A predefined integer atom type (`int`, `integer`, `byte`, ...) already
  // fixes the width; SystemVerilog rejects a packed dimension on it.
  if (!isPredefinedIntegerType(info.typeText) && !range.empty()) {
    text += " [";
    text += range;
    text += ']';
  }
  text += ' ';
  text += info.name;
  appendPortDimensions(text, info);
  text += portDefaultValue(inferred, info.name);
  text += ';';
  return text;
}

/// Emits type parameters from their original member text: ParamIR does not keep
/// the type-parameter default, so re-printing the member is the only lossless
/// option in W4a (full CST fidelity is Task 31).
void appendTypeParameters(std::string& out, const infer::InferredModule& inferred,
                          const slang::syntax::MetaHDLModuleSyntax& unit,
                          std::vector<std::string>& handled, const EmitContext& ctx) {
  using namespace slang::syntax;
  for (const auto* member : unit.members) {
    if (!member || includedMember(*member, ctx) ||
        member->kind != SyntaxKind::ParameterDeclarationStatement)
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

bool usesAnsiPorts(const infer::InferredModule& inferred) {
  for (const auto* port : orderedPorts(inferred)) {
    if (port->info.dir == mhdlc::PortDir::Interface &&
        !port->info.arrayDimExpr.empty())
      return true;
  }
  return false;
}

std::string ansiPortDeclaration(const infer::InferredPort& port, const Options& opt,
                                const infer::InferredModule& inferred,
                                const EmitContext& ctx) {
  std::string text = portDeclaration(port, opt, inferred, ctx);
  if (!text.empty() && text.back() == ';')
    text.pop_back();
  return text;
}

void appendDeclarations(std::string& out, const infer::InferredModule& inferred,
                        const slang::syntax::MetaHDLModuleSyntax& unit,
                        const Options& opt, const std::vector<DeclEntry>& extraDecls,
                        const EmitContext& ctx, bool ansiPorts) {
  // Packages that typed ports/signals depend on are imported before any
  // declaration that names their types. Inference provides them sorted and
  // deduplicated. ANSI headers emit their imports at file scope before the
  // module declaration so the header's port types can see them.
  bool anyImport = false;
  if (!ansiPorts) {
    for (const auto& package : inferred.packageImports) {
      // An explicit source `import pkg::*;` is hoisted above this section; do
      // not duplicate it. A specific-item import still needs the wildcard.
      if (hasWildcardImport(unit, package, ctx))
        continue;
      appendLine(out, kBodyIndent, "import " + package + "::*;");
      anyImport = true;
    }
    if (anyImport)
      appendBlankLine(out);
  }

  // Parameters and localparams, in declaration order.
  bool anyParameter = false;
  std::vector<std::string> handledParams;
  // `parameter type` has no Verilog-2001 spelling; lowerToVerilog rejects it
  // before emission. Skipping the re-print here keeps a programming error from
  // leaking invalid source.
  if (!ctx.verilog()) {
    appendTypeParameters(out, inferred, unit, handledParams, ctx);
    anyParameter = !handledParams.empty();
  }

  for (const auto& param : inferred.ir.params) {
    if (!param.defaultValue || includedLocation(param.location, ctx))
      continue;
    if (std::find(handledParams.begin(), handledParams.end(), param.name) !=
        handledParams.end())
      continue;
    std::string text = param.local ? "localparam " : "parameter ";
    // SystemVerilog keeps the declared type and the declarator (unpacked)
    // dimensions: dropping a type or an unpacked dimension loses the context
    // an assignment pattern needs (`parameter logic [3:0] T [0:1] = '{...}`).
    // Verilog-2001 has no `logic`/unpacked-parameter spelling; the validator
    // rejects what it cannot represent and the historical name-only form is
    // kept there.
    if (!ctx.verilog() && param.type) {
      const std::string_view typeText = trimTypeText(syntaxText(*param.type));
      if (!typeText.empty()) {
        text += typeText;
        text += ' ';
      }
    }
    text += param.name;
    if (!ctx.verilog() && !param.unpackedDimsText.empty()) {
      text += ' ';
      text += param.unpackedDimsText;
    }
    text += " = ";
    text += expressionText(*param.defaultValue);
    text += ';';
    appendLine(out, kBodyIndent, text);
    anyParameter = true;
  }
  if (anyParameter)
    appendBlankLine(out);

  // Module-body typedefs are hoisted before every declaration that names them:
  // ports and internal signals are synthesized into this section, so a typedef
  // printed at its source position in the body would be used before it is
  // declared. The original text is preserved and re-indented. Verilog-2001
  // rejects local typedefs before emission, so this block is SV-only.
  if (!ctx.verilog()) {
    bool anyTypedef = false;
    if (inferred.ir.moduleScope) {
      for (const auto& declaration : inferred.ir.moduleScope->localTypedefs()) {
        if (!declaration.syntax || includedMember(*declaration.syntax, ctx))
          continue;
        appendReindented(out, kBodyIndent, syntaxText(*declaration.syntax));
        anyTypedef = true;
      }
    }
    if (anyTypedef)
      appendBlankLine(out);
  }

  // Port declarations: one global alphabetical list shared with the header.
  auto ports = orderedPorts(inferred);
  if (!ports.empty() && !ansiPorts) {
    for (const auto* port : ports)
      appendLine(out, kBodyIndent, portDeclaration(*port, opt, inferred, ctx));
    appendBlankLine(out);
  }

  // Internal (non-port) net declarations plus FSM-synthesized declarations,
  // sorted like mhdlc's alphabetical symbol table.
  std::vector<DeclEntry> entries = extraDecls;
  for (const auto& signal : inferred.signals) {
    if (signal.direction != mhdlc::PortDir::NonPort)
      continue;
    // Compiler-generated symbols (FSM state registers, state constants and
    // state indices) are printed by the construct that owns them; emitting
    // them here would duplicate the declarations.
    if (signal.compilerGenerated)
      continue;
    // A pass-through declaration stays inside its generate construct, which
    // the body loop prints verbatim; synthesizing it here would duplicate it
    // (and move it out of its generate scope).
    if (signal.inGenerate)
      continue;
    // Initialized declarations are printed verbatim as unmodified members:
    // synthesizing them here would duplicate the declaration and drop the
    // initializer.
    if (signal.hasInitializer)
      continue;
    std::string text;
    if (signal.isTyped) {
      // A typed net keeps its type text; a packed range would declare a
      // second dimension on the typedef (`frame_s [32:0]`). A typed signal
      // driven through a net site (continuous assignment or instance
      // output/inout) must be a net: `wire <type>` is the only declaration a
      // procedural driver and an inout connection cannot both reject silently.
      text = signal.typeText.empty() ? "logic" : signal.typeText;
      if (signal.typedNet)
        text = "wire " + text;
      text += ' ';
      text += signal.name;
      if (!signal.unpackedDimsText.empty()) {
        text += ' ';
        text += signal.unpackedDimsText;
      }
      text += ';';
      entries.push_back(DeclEntry{signal.name, std::move(text)});
      continue;
    }
    if (ctx.verilog()) {
      text = signal.driverKind == infer::DriverKind::Procedural ? "reg" : "wire";
      text += verilogSigning(inferred, signal.name);
    }
    else {
      text = "logic";
    }
    // Preserve the declared packed range (`[15:8]`, `[0:7]`) when there is
    // one; only synthesized/inferred nets get the canonical (width-1):0 form.
    const std::string range =
        signal.declaredRangeText.empty()
            ? forcedRange(signal.width, opt.forceWidthOutput)
            : signal.declaredRangeText;
    if (!range.empty()) {
      text += " [";
      text += range;
      text += ']';
    }
    text += ' ';
    text += signal.name;
    // Unpacked dimensions are storage shape and stay after the name; the
    // packed range above is the element width.
    if (!signal.unpackedDimsText.empty()) {
      text += ' ';
      text += signal.unpackedDimsText;
    }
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
