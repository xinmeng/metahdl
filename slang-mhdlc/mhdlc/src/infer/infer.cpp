#include "mhdlc/infer/infer.hh"

#include <algorithm>
#include <cctype>
#include <limits>
#include <map>
#include <optional>
#include <set>
#include <utility>

#include "mhdlc/infer/type_oracle.hh"
#include "mhdlc/infer/params.hh"

namespace mhdlc::infer {
namespace {

using namespace slang::syntax;

/// Module-wide boolean control value: the last effective assignment wins.
/// Bare statements (`metahdl name;`) are no-ops, so they leave the previous
/// value (or @a defaultValue) in place, matching legacy behavior.
bool controlFlag(const ModuleIR& ir, std::string_view name, bool defaultValue) {
  return ir.boolControlAt(name, std::numeric_limits<size_t>::max())
      .value_or(defaultValue);
}

std::string locationText(slang::SourceLocation location) {
  if (!location.valid())
    return {};
  return std::to_string(location.offset());
}

std::vector<std::string> locationList(const std::vector<slang::SourceLocation>& locations) {
  std::vector<std::string> result;
  result.reserve(locations.size());
  for (const auto& location : locations) {
    const std::string text = locationText(location);
    if (!text.empty())
      result.push_back(text);
  }
  std::sort(result.begin(), result.end());
  result.erase(std::unique(result.begin(), result.end()), result.end());
  return result;
}

const DeclIR* directionDecl(const ModuleIR& ir, std::string_view name) {
  const DeclIR* result = nullptr;
  for (const auto& decl : ir.decls) {
    if (decl.name != name)
      continue;
    if (!result)
      result = &decl;
    if (decl.hasExplicitDirection)
      return &decl;
  }
  return result;
}

slang::SourceLocation signalLocation(const DeclIR* decl, const NetGraph::Node* node) {
  if (decl)
    return decl->location;
  if (node) {
    if (!node->drivers.empty())
      return node->drivers.front();
    if (!node->sinks.empty())
      return node->sinks.front();
  }
  return {};
}

void appendDiagnostics(std::vector<Diagnostic>& destination,
                       const std::vector<Diagnostic>& source) {
  for (const auto& diagnostic : source) {
    if (std::find(destination.begin(), destination.end(), diagnostic) ==
        destination.end())
      destination.push_back(diagnostic);
  }
}

/// Width lookup backed by the Phase A width table and the module's symbolic
/// parameter environment.
class SignalWidthLookup final : public Scope::WidthLookup {
public:
  SignalWidthLookup(const std::map<std::string, WidthExpr>& widths,
                    const ParamEnv& params) :
      widths_(widths), params_(params) {}

  const WidthExpr* findSignalWidth(std::string_view name) const override {
    auto it = widths_.find(std::string(name));
    return it == widths_.end() ? nullptr : &it->second;
  }

  const WidthExpr* findParamValue(std::string_view name) const override {
    return params_.find(name);
  }

private:
  const std::map<std::string, WidthExpr>& widths_;
  const ParamEnv& params_;
};

/// Width constraints are snapshotted while the lexical scope is alive:
/// block scopes created by the walker are temporaries, so only the resolved
/// target names and the RHS syntax pointer are kept.
struct WidthConstraint {
  std::vector<std::string> targets;
  const ExpressionSyntax* rhs = nullptr;
  /// Set for constraints whose width is already known (instance ports and
  /// explicit connection slices).
  std::optional<WidthExpr> fixed;
  /// Description used in conflict diagnostics; empty means an assignment.
  std::string source;
  slang::SourceLocation location;
};

void collectLValueNames(const ExpressionSyntax& expr, const Scope& scope,
                        std::vector<std::string>& names) {
  switch (expr.kind) {
    case SyntaxKind::IdentifierName: {
      const std::string name(expr.as<IdentifierNameSyntax>().identifier.valueText());
      const NameClass kind = scope.resolve(name);
      if (kind == NameClass::ModuleSignal || kind == NameClass::Unknown)
        names.push_back(name);
      return;
    }
    case SyntaxKind::ElementSelectExpression:
      collectLValueNames(*expr.as<ElementSelectExpressionSyntax>().left, scope, names);
      return;
    case SyntaxKind::MemberAccessExpression:
      collectLValueNames(*expr.as<MemberAccessExpressionSyntax>().left, scope, names);
      return;
    case SyntaxKind::ParenthesizedExpression:
      collectLValueNames(*expr.as<ParenthesizedExpressionSyntax>().expression, scope,
                         names);
      return;
    case SyntaxKind::ConcatenationExpression:
      for (auto* element : expr.as<ConcatenationExpressionSyntax>().expressions) {
        if (element)
          collectLValueNames(*element, scope, names);
      }
      return;
    case SyntaxKind::StreamingConcatenationExpression:
      for (auto* element :
           expr.as<StreamingConcatenationExpressionSyntax>().expressions) {
        if (element && element->expression)
          collectLValueNames(*element->expression, scope, names);
      }
      return;
    default:
      return;
  }
}

WidthExpr joinWidth(const WidthExpr& current, const WidthExpr& candidate) {
  if (current.isUnknown())
    return candidate;
  if (candidate.isUnknown())
    return current;
  if (current == candidate)
    return current;
  if (current.isConstant() && candidate.isConstant())
    return WidthExpr::constant(std::max(current.value, candidate.value));
  // Symbolic widths are treated as wider than concrete ones: keep the symbolic
  // expression so parameterization is preserved.
  if (current.isConstant())
    return candidate;
  if (candidate.isConstant())
    return current;
  // Canonical max: joining an already joined width is a structural no-op, so
  // the fixed point terminates instead of nesting max() trees.
  return WidthExpr::max(current, candidate);
}

/// True when @a width is unknown or mentions a name that is not a module
/// parameter. Such a width (e.g. an imported package localparam) must resolve
/// in the generated context; M1 preserves the declared range text and warns
/// instead of substituting a guessed value.
bool hasUnresolvedSymbol(const WidthExpr& width, const ParamEnv& params) {
  if (width.isUnknown())
    return true;
  if (width.kind == WidthExpr::Kind::Symbol)
    return params.find(width.name) == nullptr;
  for (const auto& arg : width.args) {
    if (hasUnresolvedSymbol(arg, params))
      return true;
  }
  return false;
}

/// Parses a database-resolved packed range ("32:0") into its bit width. IB
/// typedef widths are normalized to constant bounds; anything else stays
/// unresolved instead of being guessed.
std::optional<WidthExpr> widthFromRangeText(std::string_view text) {
  const size_t colon = text.find(':');
  if (colon == std::string_view::npos)
    return std::nullopt;
  auto parseBound = [](std::string_view bound) -> std::optional<int64_t> {
    while (!bound.empty() && std::isspace(static_cast<unsigned char>(bound.front())))
      bound.remove_prefix(1);
    while (!bound.empty() && std::isspace(static_cast<unsigned char>(bound.back())))
      bound.remove_suffix(1);
    if (bound.empty())
      return std::nullopt;
    try {
      size_t consumed = 0;
      const long long value = std::stoll(std::string(bound), &consumed);
      if (consumed != bound.size())
        return std::nullopt;
      return static_cast<int64_t>(value);
    }
    catch (...) {
      return std::nullopt;
    }
  };
  const std::optional<int64_t> msb = parseBound(text.substr(0, colon));
  const std::optional<int64_t> lsb = parseBound(text.substr(colon + 1));
  if (!msb || !lsb)
    return std::nullopt;
  const int64_t difference = *msb > *lsb ? *msb - *lsb : *lsb - *msb;
  if (difference < 0 || difference == std::numeric_limits<int64_t>::max())
    return std::nullopt;
  return WidthExpr::constant(difference + 1);
}

/// Initial Phase A width of one declaration.
///
/// `nonport` declarations are internal signals with an inferred width: they
/// start unresolved (the legacy 1-bit default) and widen with their drivers.
WidthExpr declarationWidth(const DeclIR& decl, const Scope& scope,
                           std::vector<Diagnostic>& diagnostics) {
  if (decl.isInterface)
    return WidthExpr::unknown();
  if (!decl.type)
    return WidthExpr::unknown();
  if (decl.declarator && !decl.declarator->dimensions.empty()) {
    diagnostics.push_back(Diagnostic::warning(
        "mhdl::infer.m2-unsupported",
        "unpacked/declarator dimensions require M2 inference; M1 keeps them "
        "unresolved",
        decl.location));
    return WidthExpr::unknown();
  }
  // A typedef resolved through the module database carries its packed range.
  // Inline struct/union/enum types fall through to the syntax-based width.
  if (decl.isTyped && decl.typeResolved) {
    if (decl.typeWidthUnknown)
      return WidthExpr::unknown();
    if (decl.typeWidthExpr.empty())
      return WidthExpr::constant(1);
    if (std::optional<WidthExpr> width =
            widthFromRangeText(decl.typeWidthExpr)) {
      return *width;
    }
    return WidthExpr::unknown();
  }
  if (decl.isTyped && !decl.typeName.empty())
    return WidthExpr::unknown();
  return typeWidth(*decl.type, scope, &diagnostics);
}

bool containsMetaHDL(const SyntaxNode& node) {
  switch (node.kind) {
    case SyntaxKind::MetaHDLModule:
    case SyntaxKind::MetaHDLFFStatement:
    case SyntaxKind::MetaHDLFSMStatement:
    case SyntaxKind::MetaHDLControlStatement:
    case SyntaxKind::MetaHDLMessageStatement:
    case SyntaxKind::MetaHDLExitStatement:
    case SyntaxKind::MetaHDLParseStatement:
    case SyntaxKind::MetaHDLRawCode:
    case SyntaxKind::MetaHDLNonPortDeclaration:
    case SyntaxKind::MetaHDLInstance:
      return true;
    default:
      break;
  }
  for (uint32_t i = 0; i < node.getChildCount(); i++) {
    if (const SyntaxNode* child = node.childNode(i)) {
      if (containsMetaHDL(*child))
        return true;
    }
  }
  return false;
}

std::string logicDataTypeText(const DataTypeSyntax& type) {
  if (type.kind == SyntaxKind::ImplicitType) {
    const auto& implicit = type.as<ImplicitTypeSyntax>();
    std::string text = "logic";
    if (implicit.signing)
      text += " " + std::string(implicit.signing.valueText());
    for (auto* dimension : implicit.dimensions) {
      if (dimension)
        text += " " + printCompact(*dimension);
    }
    return text;
  }
  if (IntegerTypeSyntax::isKind(type.kind)) {
    const auto& integer = type.as<IntegerTypeSyntax>();
    const std::string_view keyword = integer.keyword.valueText();
    if (keyword == "logic" || keyword == "reg" || keyword == "bit") {
      std::string text = "logic";
      if (integer.signing)
        text += " " + std::string(integer.signing.valueText());
      for (auto* dimension : integer.dimensions) {
        if (dimension)
          text += " " + printCompact(*dimension);
      }
      return text;
    }
  }
  return printCompact(type);
}

/// Type keyword/base name used for PortInfo.typeText.
///
/// The M0/IB convention keeps packed dimensions out of typeText: widthExpr
/// carries the range text. W4 prints the two fields independently, so keeping
/// the range in one place avoids duplicate dimensions in generated ports.
std::string portTypeText(const DataTypeSyntax& type) {
  if (type.kind == SyntaxKind::ImplicitType) {
    const auto& implicit = type.as<ImplicitTypeSyntax>();
    return implicit.signing ? std::string(implicit.signing.valueText())
                            : std::string();
  }
  if (type.kind == SyntaxKind::NamedType) {
    // A packed dimension on a named type is parsed as part of the type name,
    // e.g. `byte_t [3:0] x`; only the base name belongs in typeText.
    const auto& name = *type.as<NamedTypeSyntax>().name;
    if (name.kind == SyntaxKind::IdentifierSelectName)
      return std::string(
          name.as<IdentifierSelectNameSyntax>().identifier.valueText());
    return printCompact(name);
  }
  if (IntegerTypeSyntax::isKind(type.kind))
    return std::string(type.as<IntegerTypeSyntax>().keyword.valueText());
  if (KeywordTypeSyntax::isKind(type.kind))
    return std::string(type.as<KeywordTypeSyntax>().keyword.valueText());

  // Struct/union/enum types may carry packed dimensions after the type body.
  const SyntaxList<VariableDimensionSyntax>* dimensions = nullptr;
  switch (type.kind) {
    case SyntaxKind::StructType:
    case SyntaxKind::UnionType:
      dimensions = &type.as<StructUnionTypeSyntax>().dimensions;
      break;
    case SyntaxKind::EnumType:
      dimensions = &type.as<EnumTypeSyntax>().dimensions;
      break;
    default:
      break;
  }
  if (!dimensions || dimensions->empty())
    return printCompact(type);

  std::string result;
  const SyntaxNode* stop = *dimensions->begin();
  auto append = [&result](std::string_view text) {
    if (text.empty())
      return;
    if (!result.empty())
      result.push_back(' ');
    result += text;
  };
  for (uint32_t i = 0; i < type.getChildCount(); ++i) {
    if (const SyntaxNode* child = type.childNode(i)) {
      if (child == stop)
        break;
      append(printCompact(*child));
      continue;
    }
    const auto token = type.childToken(i);
    if (token.isMissing() || token.rawText().empty())
      continue;
    append(token.rawText());
  }
  return result;
}

/// Rewrites a MetaHDL port declaration as an internal variable declaration so
/// the oracle module does not need ANSI ports.
std::string oraclePortDeclaration(const PortDeclarationSyntax& declaration) {
  if (declaration.header->kind == SyntaxKind::InterfacePortHeader)
    return {};
  std::string typeText = "logic";
  if (declaration.header->kind == SyntaxKind::VariablePortHeader)
    typeText = logicDataTypeText(
        *declaration.header->as<VariablePortHeaderSyntax>().dataType);
  else if (declaration.header->kind == SyntaxKind::NetPortHeader)
    typeText = logicDataTypeText(*declaration.header->as<NetPortHeaderSyntax>().dataType);

  std::string names;
  for (auto* declarator : declaration.declarators) {
    if (!declarator)
      continue;
    if (!names.empty())
      names += ", ";
    names += std::string(declarator->name.valueText());
    for (auto* dimension : declarator->dimensions) {
      if (dimension)
        names += " " + printCompact(*dimension);
    }
  }
  if (names.empty())
    return {};
  return "  " + typeText + " " + names + ";\n";
}

bool isInstanceDataDeclaration(const ModuleIR& ir, const DataDeclarationSyntax& decl) {
  for (const auto& instance : ir.instances) {
    if (instance.declaration == &decl)
      return true;
  }
  return false;
}

const mhdlc::PortInfo* findInstancePort(const mhdlc::ModuleInterface& interface,
                                        std::string_view name) {
  for (const auto& port : interface.ports) {
    if (port.name == name)
      return &port;
  }
  return nullptr;
}

/// The declared interface name of an interface port. @c typeName is set by the
/// IB parser; @c typeText is the fallback for older metadata.
std::string interfacePortType(const mhdlc::PortInfo& port) {
  return port.typeName.empty() ? port.typeText : port.typeName;
}

bool interfaceHasModport(const mhdlc::IbInterfaceInfo& interface,
                         std::string_view modport) {
  for (const auto& candidate : interface.modports) {
    if (candidate.name == modport)
      return true;
  }
  return false;
}

/// Returns the identifier text of a simple `name` connection expression.
/// MetaHDL interface ports accept no concatenation, select or literal.
std::optional<std::string> simpleIdentifier(const ExpressionSyntax& expr) {
  if (expr.kind != SyntaxKind::IdentifierName)
    return std::nullopt;
  return std::string(expr.as<IdentifierNameSyntax>().identifier.valueText());
}

/// Array dimension state of one declared interface instance while module
/// instances are resolved. An interface instance starts scalar and stays that
/// way unless an arrayed interface port claims a dimension.
struct InterfaceArrayState {
  size_t instanceIndex = 0;
  bool scalar = false;
  bool array = false;
  bool conflicted = false;
  std::string range;
};

/// Records the array dimensions that interface ports impose on the interface
/// instances declared in one module body (M2 Task 5).
///
/// The module port is the only source of an interface instance's dimension, so
/// a later port can only agree or conflict: a different range, or a scalar use
/// of an instance already used as an array (and vice versa), is fatal.
class InterfaceArrayRegistry {
public:
  explicit InterfaceArrayRegistry(std::vector<InferredInterfaceInstance>& instances) :
      instances_(&instances) {
    for (size_t i = 0; i < instances.size(); ++i)
      states_.try_emplace(instances[i].instanceName, InterfaceArrayState{i});
  }

  InterfaceArrayRegistry(const InterfaceArrayRegistry&) = delete;
  InterfaceArrayRegistry& operator=(const InterfaceArrayRegistry&) = delete;

  void record(std::string_view instanceName, const std::optional<std::string>& range,
              std::vector<Diagnostic>& diagnostics) {
    auto it = states_.find(std::string(instanceName));
    if (it == states_.end() || it->second.conflicted)
      return;
    InterfaceArrayState& state = it->second;
    InferredInterfaceInstance& instance = (*instances_)[state.instanceIndex];

    if (!range) {
      if (!state.array) {
        state.scalar = true;
        return;
      }
      state.conflicted = true;
      diagnostics.push_back(Diagnostic::error(
          "mhdl::infer.interface-array-unresolved",
          "interface instance '" + instance.instanceName +
              "' is connected to both an arrayed interface port ('" + state.range +
              "') and a scalar interface port",
          instance.location));
      return;
    }

    if (state.scalar) {
      state.conflicted = true;
      diagnostics.push_back(Diagnostic::error(
          "mhdl::infer.interface-array-unresolved",
          "interface instance '" + instance.instanceName +
              "' is connected to both a scalar interface port and an arrayed "
              "interface port ('" + *range + "')",
          instance.location));
      return;
    }
    if (state.array && state.range != *range) {
      state.conflicted = true;
      diagnostics.push_back(Diagnostic::error(
          "mhdl::infer.interface-array-unresolved",
          "interface instance '" + instance.instanceName +
              "' is connected to interface ports with conflicting array dimensions '" +
              state.range + "' and '" + *range + "'",
          instance.location));
      return;
    }

    state.array = true;
    state.range = *range;
    instance.arrayRange = *range;
  }

private:
  std::vector<InferredInterfaceInstance>* instances_;
  std::map<std::string, InterfaceArrayState> states_;
};

/// Resolves the interface connections of one module instance and tags the
/// validated ones with @c isInterface / the instance name.
///
/// Arrayed interface ports are validated exactly like scalar ones and then
/// claim an array range on the interface instance, derived from the module
/// port's unpacked dimension after substituting @a params. A dimension that
/// does not fold to constants, or that the IB parser could not reduce to one
/// simple range, is fatal (`mhdl::infer.interface-array-unresolved`).
void resolveInterfaceConnections(
    const mhdlc::ModuleInterface& moduleInterface,
    std::vector<InstanceConnection>& connections,
    const std::map<std::string, std::string>& interfaceInstanceTypes,
    const ParamEnv& params, InterfaceArrayRegistry& arrays,
    const mhdlc::ModuleDB& db, std::vector<Diagnostic>& diagnostics) {
  for (auto& connection : connections) {
    if (connection.direction != mhdlc::PortDir::Interface)
      continue;
    const mhdlc::PortInfo* port =
        findInstancePort(moduleInterface, connection.portName);
    if (!port)
      continue;

    const std::string portType = interfacePortType(*port);
    std::string instanceName;
    if (connection.expr) {
      const std::optional<std::string> identifier = simpleIdentifier(*connection.expr);
      if (!identifier) {
        diagnostics.push_back(Diagnostic::error(
            "mhdl::infer.unresolved-interface",
            "interface port '" + connection.portName + "' of module '" +
                moduleInterface.name +
                "' requires a simple interface instance name, got '" +
                printCompact(*connection.expr) + "'",
            connection.location));
        continue;
      }
      instanceName = *identifier;
    }
    else {
      // Default connection: the port name names the interface instance.
      instanceName = connection.portName;
    }

    const auto instance = interfaceInstanceTypes.find(instanceName);
    if (instance == interfaceInstanceTypes.end()) {
      const std::string declaredType = portType.empty() ? "interface" : portType;
      diagnostics.push_back(Diagnostic::error(
          "mhdl::infer.unresolved-interface",
          "interface port '" + connection.portName + "' of module '" +
              moduleInterface.name +
              "' is not connected to a declared interface instance; declare `" +
              declaredType + " " + instanceName + "();` in this .mhdl file",
          connection.location));
      continue;
    }

    if (instance->second != portType) {
      diagnostics.push_back(Diagnostic::error(
          "mhdl::infer.interface-type-mismatch",
          "interface instance '" + instanceName + "' has type '" + instance->second +
              "' but port '" + connection.portName + "' of module '" +
              moduleInterface.name + "' requires type '" + portType + "'",
          connection.location));
      continue;
    }

    if (!port->modport.empty()) {
      const mhdlc::IbInterfaceInfo* definition = db.findInterface(portType);
      if (!definition || !interfaceHasModport(*definition, port->modport)) {
        diagnostics.push_back(Diagnostic::error(
            "mhdl::infer.modport-mismatch",
            "port '" + connection.portName + "' of module '" + moduleInterface.name +
                "' requires modport '" + port->modport + "' which interface '" +
                portType + "' does not define",
            connection.location));
        continue;
      }
    }

    // The module port is the only source of an interface instance's array
    // dimension: there is no explicit dimension syntax in the MetaHDL
    // instance grammar. A missing/unsupported dimension stays unresolved.
    std::optional<std::string> arrayRange;
    if (port->arrayDimUnknown) {
      diagnostics.push_back(Diagnostic::error(
          "mhdl::infer.interface-array-unresolved",
          "interface port '" + connection.portName + "' of module '" +
              moduleInterface.name +
              "' has a multi-dimensional or unsupported unpacked array dimension; "
              "the interface instance dimension cannot be derived",
          connection.location));
      continue;
    }
    if (!port->arrayDimExpr.empty()) {
      arrayRange = interfaceArrayRange(port->arrayDimExpr, params);
      if (!arrayRange) {
        diagnostics.push_back(Diagnostic::error(
            "mhdl::infer.interface-array-unresolved",
            "interface port '" + connection.portName + "' of module '" +
                moduleInterface.name + "' requires the array dimension '" +
                port->arrayDimExpr +
                "', but it does not fold to constants after substituting the "
                "instance parameters",
            connection.location));
        continue;
      }
    }

    connection.isInterface = true;
    connection.netName = instanceName;
    connection.expr = nullptr;
    connection.constantText.clear();
    connection.plainNet = false;
    connection.explicitSlice = false;
    connection.unconnected = false;
    arrays.record(instanceName, arrayRange, diagnostics);
  }
}

/// Assembles a SystemVerilog module body for the oracle. MetaHDL-only
/// constructs (ff/fsm/control/raw code/instances) are skipped; packages are
/// hoisted out of the module and ports/nonports become internal declarations.
/// Returns an empty body when there is nothing slang can elaborate.
std::string buildOracleBody(const MetaHDLModuleSyntax& unit, const ModuleIR& ir) {
  std::string preamble;
  std::string body;
  for (auto* member : unit.members) {
    switch (member->kind) {
      case SyntaxKind::PackageDeclaration:
        preamble += printCompact(*member) + "\n";
        break;
      case SyntaxKind::PackageImportDeclaration:
      case SyntaxKind::TypedefDeclaration:
      case SyntaxKind::ForwardTypedefDeclaration:
      case SyntaxKind::ParameterDeclarationStatement:
      case SyntaxKind::NetDeclaration:
      case SyntaxKind::ContinuousAssign:
      case SyntaxKind::AlwaysBlock:
      case SyntaxKind::AlwaysCombBlock:
      case SyntaxKind::AlwaysFFBlock:
      case SyntaxKind::AlwaysLatchBlock:
      case SyntaxKind::InitialBlock:
      case SyntaxKind::FinalBlock:
      case SyntaxKind::FunctionDeclaration:
      case SyntaxKind::TaskDeclaration:
        if (!containsMetaHDL(*member))
          body += printCompact(*member) + "\n";
        break;
      case SyntaxKind::DataDeclaration:
        if (!isInstanceDataDeclaration(ir, member->as<DataDeclarationSyntax>()) &&
            !containsMetaHDL(*member))
          body += printCompact(*member) + "\n";
        break;
      case SyntaxKind::PortDeclaration:
        body += oraclePortDeclaration(member->as<PortDeclarationSyntax>());
        break;
      case SyntaxKind::MetaHDLNonPortDeclaration:
        // Nonports are ordinary internal nets; the tentative declarations
        // provide their (inferred) width.
        break;
      default:
        // MetaHDL constructs and SV members the oracle does not need.
        break;
    }
  }
  return preamble + body;
}

std::vector<TentativeDecl> tentativeDeclarations(
    const std::map<std::string, WidthExpr>& widths,
    const std::set<std::string>& explicitWidths, const NetGraph& graph) {
  std::vector<TentativeDecl> result;
  for (const auto& [name, node] : graph.nodes()) {
    (void)node;
    if (name.empty() || explicitWidths.contains(name))
      continue;
    auto it = widths.find(name);
    TentativeDecl decl;
    decl.name = name;
    if (it != widths.end())
      decl.width = it->second;
    result.push_back(std::move(decl));
  }
  std::sort(result.begin(), result.end(),
            [](const TentativeDecl& a, const TentativeDecl& b) { return a.name < b.name; });
  return result;
}

/// Builds the width constraints contributed by instance connections:
/// a plain net takes the instantiated port's width (with parameter overrides
/// substituted); an explicit slice keeps the slice's width and parameterizes
/// nothing (manual modd example).
std::vector<WidthConstraint> instanceWidthConstraints(
    const ModuleIR& ir, const std::vector<ResolvedInstance>& instances,
    const std::vector<ParamEnv>& instanceEnvs, std::vector<Diagnostic>& diagnostics) {
  std::vector<WidthConstraint> result;
  // One warning per (module, port), not per connection: the same unknown port
  // width typically appears on every instance and every net it touches.
  std::set<std::pair<std::string, std::string>> reportedUnknownPorts;
  for (size_t instanceIndex = 0; instanceIndex < instances.size(); ++instanceIndex) {
    const ResolvedInstance& resolved = instances[instanceIndex];
    if (!resolved.interface || !resolved.instance)
      continue;
    const ParamEnv& instanceParams = instanceEnvs[instanceIndex];
    for (const auto& connection : resolved.connections) {
      if (connection.unconnected || connection.netName.empty() ||
          connection.direction == mhdlc::PortDir::Interface)
        continue;

      WidthExpr width;
      if (connection.explicitSlice) {
        if (!connection.expr)
          continue;
        width = inferWidth(*connection.expr, *ir.moduleScope);
      }
      else if (connection.plainNet) {
        const mhdlc::PortInfo* port = nullptr;
        for (const auto& candidate : resolved.interface->ports) {
          if (candidate.name == connection.portName) {
            port = &candidate;
            break;
          }
        }
        if (!port)
          continue;
        width = instancePortWidth(*port, instanceParams);
        // A port whose width M1 cannot resolve (MDA/struct/named type, an
        // unbound declared-range symbol such as a package localparam, or a
        // parameter default that does not fold) has no known width. Never
        // constrain the connected net to the 1-bit fallback and never copy
        // undeclared text into the parent; report the missing constraint.
        if (width.isUnknown()) {
          const auto key =
              std::make_pair(resolved.interface->name, connection.portName);
          if (reportedUnknownPorts.insert(key).second) {
            diagnostics.push_back(Diagnostic::warning(
                "mhdl::infer.unknown-port-width",
                "module '" + resolved.interface->name + "' port '" +
                    connection.portName +
                    "': M1 cannot determine this port's width; its connections do "
                    "not constrain net widths",
                connection.location));
          }
          continue;
        }
      }
      else {
        continue;
      }
      if (width.isUnknown())
        continue;

      WidthConstraint constraint;
      constraint.targets.push_back(connection.netName);
      constraint.fixed = std::move(width);
      constraint.source = "instance port '" + connection.portName + "'";
      constraint.location = connection.location;
      result.push_back(std::move(constraint));
    }
  }
  return result;
}

} // namespace

const InferredSignal* InferredModule::findSignal(std::string_view name) const {
  for (const auto& signal : signals) {
    if (signal.name == name)
      return &signal;
  }
  return nullptr;
}

const InferredPort* InferredModule::findPort(std::string_view name) const {
  for (const auto& port : ports) {
    if (port.name == name)
      return &port;
  }
  return nullptr;
}

InferredModule inferModule(const MetaHDLModuleSyntax& unit, const std::string& moduleName,
                           const ModuleDB& db) {
  InferredModule result;
  result.ir = buildModuleIR(unit, moduleName, db);

  // Generate regions are printed verbatim in M1; a MetaHDL construct nested in
  // one would reach the output as unexpanded syntax. Fail closed before any
  // lowering runs (I2).
  appendDiagnostics(result.diagnostics, collectGenerateDiagnostics(unit, db));

  // `metahdl name;` is accepted by the parser but does nothing; report the
  // legacy warning once per statement. The statement itself is a no-op for
  // every control (portchk/relaxedfsm/clock/reset/...).
  for (const auto& control : result.ir.controls) {
    if (control.op == ControlIR::Op::None) {
      result.diagnostics.push_back(Diagnostic::warning(
          "mhdl::infer.control-noop",
          "nothing is done for '" + control.name + "'", control.location));
    }
  }

  result.portCheck = controlFlag(result.ir, "portchk", false);

  result.fsms = checkFsms(result.ir, result.diagnostics);

  const std::vector<ResolvedInstance> instances =
      resolveInstances(result.ir, db, result.diagnostics);

  // Type awareness: typed instance ports constrain the nets they connect to,
  // and typed declarations seed the net type table.
  const TypeResult typeResult = inferNetTypes(result.ir.decls, instances);
  appendDiagnostics(result.diagnostics, typeResult.diagnostics);

  // A named type ModuleDB cannot resolve has no width and cannot be emitted.
  // Inline struct/union/enum declarations are self-contained and never reach
  // this path.
  std::set<std::string> reportedUnknownTypes;
  for (const auto& decl : result.ir.decls) {
    if (!decl.isTyped || decl.typeResolved || decl.typeName.empty())
      continue;
    // Multi-dimensional packed types are reported as unsupported widths below;
    // they are not missing definitions.
    if (decl.type && isUnsupportedDeclType(*decl.type))
      continue;
    const slang::SourceLocation location =
        decl.type ? decl.type->sourceRange().start() : decl.location;
    const std::string key =
        std::to_string(location.valid() ? location.offset() : 0) + ":" + decl.typeName;
    if (!reportedUnknownTypes.insert(key).second)
      continue;
    result.diagnostics.push_back(Diagnostic::error(
        "mhdl::infer.unknown-type",
        "declaration '" + decl.name + "' uses unknown type '" +
            (decl.typeText.empty() ? decl.typeName : decl.typeText) +
            "'; no module in the database defines it",
        location));
  }

  // Parameter environments of every module instance. One environment per
  // resolved instance is built once and shared by interface array sizing and
  // port-width constraints, so override diagnostics are reported once.
  const ParamEnv moduleParams = moduleParamEnv(result.ir);
  std::vector<ParamEnv> instanceEnvs;
  instanceEnvs.reserve(instances.size());
  for (const auto& resolved : instances) {
    if (resolved.interface && resolved.instance) {
      instanceEnvs.push_back(buildInstanceEnv(*resolved.interface, *resolved.instance,
                                              moduleParams, result.diagnostics));
    }
    else {
      instanceEnvs.emplace_back();
    }
  }

  // M2 Task 4: classify interface instances. An entry names an interface
  // instance when ModuleDB knows no module of that name but does know an
  // interface definition. Interface instances are stored separately and never
  // expanded or emitted as module instances.
  std::set<const InstanceIR*> interfaceInstanceIRs;
  std::map<std::string, std::string> interfaceInstanceTypes;
  for (const auto& resolved : instances) {
    const InstanceIR* instance = resolved.instance;
    if (!instance || resolved.interface)
      continue;
    if (db.findInterface(instance->moduleName) == nullptr)
      continue;
    interfaceInstanceIRs.insert(instance);
    auto [it, inserted] = interfaceInstanceTypes.emplace(instance->instanceName,
                                                         instance->moduleName);
    if (!inserted) {
      result.diagnostics.push_back(Diagnostic::error(
          "mhdl::infer.unresolved-interface",
          "duplicate interface instance '" + instance->instanceName + "'",
          instance->location));
      continue;
    }
    InferredInterfaceInstance interfaceInstance;
    interfaceInstance.interfaceName = instance->moduleName;
    interfaceInstance.instanceName = instance->instanceName;
    interfaceInstance.parameters = instance->parameters;
    interfaceInstance.location = instance->location;
    interfaceInstance.syntax = instance->syntax;
    result.interfaceInstances.push_back(std::move(interfaceInstance));
  }

  // Array dimensions claimed by interface ports on the declared interface
  // instances. A single instance must agree with every use (Task 5).
  InterfaceArrayRegistry interfaceArrays(result.interfaceInstances);

  // Retain the resolved connections for W4 lowering: instance rules and
  // parameter substitution must not be re-derived there (Task 30). Interface
  // instances are excluded here; lowering prints them from
  // @c interfaceInstances instead.
  for (size_t instanceIndex = 0; instanceIndex < instances.size(); ++instanceIndex) {
    const ResolvedInstance& resolved = instances[instanceIndex];
    if (!resolved.instance || interfaceInstanceIRs.contains(resolved.instance))
      continue;
    InferredInstance instance;
    instance.moduleName = resolved.instance->moduleName;
    instance.instanceName = resolved.instance->instanceName;
    instance.moduleFound = resolved.interface != nullptr;
    instance.connections = resolved.connections;
    instance.syntax = resolved.instance->syntax;
    instance.declaration = resolved.instance->declaration;
    instance.parameters = resolved.instance->parameters;
    instance.location = resolved.instance->location;
    if (resolved.interface) {
      resolveInterfaceConnections(*resolved.interface, instance.connections,
                                  interfaceInstanceTypes, instanceEnvs[instanceIndex],
                                  interfaceArrays, db, result.diagnostics);
    }
    result.instances.push_back(std::move(instance));
  }

  // Phase A width table. Explicit declarations are fixed; implicit nets start
  // unresolved and are widened by assignments.
  std::map<std::string, WidthExpr> widths;
  std::set<std::string> explicitWidths;
  std::vector<Diagnostic> widthDiagnostics;
  for (const auto& decl : result.ir.decls) {
    const WidthExpr width =
        declarationWidth(decl, *result.ir.moduleScope, widthDiagnostics);
    auto [it, inserted] = widths.emplace(decl.name, width);
    if (!inserted && it->second.isUnknown() && !width.isUnknown())
      it->second = width;
    if (decl.type && !decl.isInterface)
      explicitWidths.insert(decl.name);
  }

  SignalWidthLookup lookup(widths, moduleParams);
  result.ir.moduleScope->setWidthLookup(&lookup);

  std::vector<WidthConstraint> constraints = instanceWidthConstraints(
      result.ir, instances, instanceEnvs, result.diagnostics);
  const size_t instanceConstraintCount = constraints.size();

  const AssignmentCallback recordConstraint =
      [&constraints](const ExpressionSyntax& lhs, const ExpressionSyntax& rhs,
                     const Scope& scope) {
        WidthConstraint constraint;
        constraint.rhs = &rhs;
        collectLValueNames(lhs, scope, constraint.targets);
        constraints.push_back(std::move(constraint));
      };

  NetGraph graph;
  collectNetGraph(result.ir, instances, graph, &recordConstraint);
  appendDiagnostics(result.diagnostics, widthDiagnostics);

  for (const auto& [name, node] : graph.nodes()) {
    (void)node;
    widths.emplace(name, WidthExpr::unknown());
  }

  // Width fixed point: assignments propagate RHS widths into undeclared nets.
  std::set<std::string> reportedConflicts;
  std::vector<Diagnostic> constraintDiagnostics;
  auto runPhaseA = [&]() {
    for (int round = 0; round < 16; ++round) {
      ++result.stats.phaseARounds;
      bool changed = false;
      constraintDiagnostics.clear();
      for (const auto& constraint : constraints) {
        const WidthExpr rhs =
            constraint.fixed
                ? *constraint.fixed
                : inferWidth(*constraint.rhs, *result.ir.moduleScope,
                             constraintDiagnostics);
        if (rhs.isUnknown())
          continue;
        for (const auto& name : constraint.targets) {
          auto it = widths.find(name);
          if (it == widths.end())
            continue;
          if (explicitWidths.contains(name)) {
            if (it->second.isConstant() && rhs.isConstant() &&
                rhs.value > it->second.value &&
                reportedConflicts.insert(name).second) {
              const DeclIR* decl = directionDecl(result.ir, name);
              const std::string source =
                  constraint.source.empty() ? "an assignment" : constraint.source;
              const std::string message =
                  "explicit width of '" + name + "' is " +
                  std::to_string(it->second.value) + " bit(s) but " + source +
                  " needs " + std::to_string(rhs.value) + " bit(s)";
              const slang::SourceLocation location =
                  constraint.location.valid()
                      ? constraint.location
                      : (decl ? decl->location : slang::SourceLocation());
              // Instance port widths are authoritative and must match; an
              // ordinary assignment is context-determined and only warns, as
              // the legacy compiler does.
              const bool instanceSource = constraint.fixed.has_value();
              result.diagnostics.push_back(
                  instanceSource
                      ? Diagnostic::error("mhdl::infer.width-conflict", message,
                                          location)
                      : Diagnostic::warning("mhdl::infer.width-conflict", message,
                                            location));
            }
            continue;
          }
          WidthExpr joined = joinWidth(it->second, rhs);
          if (!(joined == it->second)) {
            it->second = std::move(joined);
            changed = true;
          }
        }
      }
      if (!changed)
        break;
    }
  };
  auto hasUnknownWidth = [&]() {
    for (const auto& [name, width] : widths) {
      (void)name;
      if (width.isUnknown())
        return true;
    }
    return false;
  };

  runPhaseA();
  appendDiagnostics(result.diagnostics, constraintDiagnostics);

  // Phase B: ask the slang type oracle for widths Phase A could not resolve.
  // Tentative declarations are fed back into Phase A, and the lattice is only
  // widened, so a bounded number of rounds reaches a fixed point.
  const std::string oracleBody = buildOracleBody(unit, result.ir);
  for (int round = 0; round < 8 && hasUnknownWidth(); ++round) {
    const std::vector<TentativeDecl> tentative =
        tentativeDeclarations(widths, explicitWidths, graph);
    if (tentative.empty())
      break;
    const OracleResult oracleResult = TypeOracle().query(oracleBody, tentative);
    ++result.stats.oracleRounds;
    if (!oracleResult.ok) {
      result.stats.oracleFailed = true;
      result.diagnostics.push_back(Diagnostic::warning(
          "mhdl::infer.oracle-failed",
          "slang type oracle failed: " + oracleResult.error));
      break;
    }
    result.stats.usedOracle = true;
    bool merged = false;
    for (const auto& [name, bits] : oracleResult.widths) {
      if (bits <= 0)
        continue;
      auto it = widths.find(name);
      if (it == widths.end())
        continue;
      if (explicitWidths.contains(name)) {
        // Explicit widths are authoritative; Phase A reports conflicts.
        continue;
      }
      WidthExpr joined = joinWidth(it->second, WidthExpr::constant(bits));
      if (!(joined == it->second)) {
        it->second = std::move(joined);
        merged = true;
      }
    }
    if (!merged)
      break;
    runPhaseA();
    appendDiagnostics(result.diagnostics, constraintDiagnostics);
  }

  // Distinct instance overrides feeding one implicit net must agree.
  std::map<std::string, const WidthConstraint*> firstInstanceWidth;
  std::set<std::string> reportedInstanceConflicts;
  for (size_t i = 0; i < instanceConstraintCount; ++i) {
    const WidthConstraint& constraint = constraints[i];
    if (!constraint.fixed)
      continue;
    for (const auto& name : constraint.targets) {
      if (explicitWidths.contains(name))
        continue;
      auto [it, inserted] = firstInstanceWidth.emplace(name, &constraint);
      if (inserted)
        continue;
      if (!it->second->fixed || *it->second->fixed == *constraint.fixed)
        continue;
      if (!reportedInstanceConflicts.insert(name).second)
        continue;
      result.diagnostics.push_back(Diagnostic::error(
          "mhdl::infer.instance-width-conflict",
          "net '" + name + "' is connected to instance ports with widths " +
              it->second->fixed->toString() + " and " + constraint.fixed->toString(),
          constraint.location));
    }
  }

  result.ir.moduleScope->setWidthLookup(nullptr);

  // Fail closed on declarations whose type M1 cannot resolve. A silent 1-bit
  // fallback would emit a wrong or unparseable net (MDA is truncated to one
  // dimension, struct/named/enum declarations are retyped). Unresolved
  // expressions (an imported package localparam, for example) are kept
  // symbolic: the declared range text is preserved and a warning asks the
  // generated context to resolve it.
  std::set<std::string> reportedUnsupportedDecls;
  std::set<std::string> reportedUnresolvedDecls;
  for (const auto& decl : result.ir.decls) {
    if (!decl.type || decl.isInterface)
      continue;
    if (isUnsupportedDeclType(*decl.type)) {
      if (!reportedUnsupportedDecls.insert(decl.name).second)
        continue;
      result.diagnostics.push_back(Diagnostic::error(
          "mhdl::infer.unsupported-decl-width",
          "declaration '" + decl.name +
              "' uses a multi-dimensional packed array or a keyword type whose "
              "width cannot be inferred",
          decl.location));
      continue;
    }
    // Typed declarations are emitted from their type text, so an unresolved
    // numeric width is not a problem worth warning about.
    if (decl.isTyped)
      continue;
    const auto widthIt = widths.find(decl.name);
    if (widthIt == widths.end() || !hasUnresolvedSymbol(widthIt->second, moduleParams))
      continue;
    if (!reportedUnresolvedDecls.insert(decl.name).second)
      continue;
    result.diagnostics.push_back(Diagnostic::warning(
        "mhdl::infer.unresolved-decl-width",
        "width of '" + decl.name +
            "' could not be resolved; the declared range text is preserved and "
            "must resolve in the generated context",
        decl.location));
  }

  // Nets with no width evidence keep the legacy 1-bit default. Sink-only
  // signals (clocks, resets, unconstrained data) end up here. Declared
  // signals are excluded: their width is either an M2 error (unsupported
  // type) or unresolved on purpose (the declared range is preserved).
  for (auto& [name, width] : widths) {
    (void)name;
    if (width.isUnknown()) {
      const DeclIR* decl = directionDecl(result.ir, name);
      if (decl && decl->type && !decl->isInterface)
        continue;
      // A typed net keeps an unknown numeric width: its type text is emitted
      // instead of a 1-bit vector (Task 3), so a silent 1-bit default would be
      // misleading.
      if (typeResult.types.contains(name))
        continue;
      width = WidthExpr::constant(1);
    }
  }

  // A symbolic max join has no SystemVerilog range syntax. Report it instead
  // of emitting text such as `max(P, Q) - 1:0`.
  for (const auto& [name, width] : widths) {
    if (!width.containsMax())
      continue;
    const DeclIR* decl = directionDecl(result.ir, name);
    const NetGraph::Node* node = graph.find(name);
    result.diagnostics.push_back(Diagnostic::error(
        "mhdl::infer.unresolved-width",
        "net '" + name + "' has incompatible symbolic width candidates (" +
            width.toString() + "); no valid range can be emitted",
        signalLocation(decl, node)));
  }

  NetGraph::DirectionResult directions =
      graph.inferDirections(result.ir.decls, result.portCheck);
  appendDiagnostics(result.diagnostics, directions.diagnostics);

  // Classify every driver site for W4b2's wire/reg choice. Procedural sites are
  // the syntax nodes of blocks whose body executes procedurally (always,
  // initial, final, ff, fsm) and of function/task bodies; every other site is a
  // continuous assignment expression or an instance, which drives a net.
  std::set<const void*> proceduralSites;
  for (const auto& block : result.ir.blocks) {
    if (!block.syntax)
      continue;
    switch (block.kind) {
      case BlockIR::Kind::Always:
      case BlockIR::Kind::Initial:
      case BlockIR::Kind::Final:
      case BlockIR::Kind::FF:
      case BlockIR::Kind::FSM:
        proceduralSites.insert(block.syntax);
        break;
      default:
        break;
    }
  }
  for (const auto& subroutine : result.ir.subroutines) {
    if (subroutine.syntax)
      proceduralSites.insert(subroutine.syntax);
  }
  auto classifyDrivers = [&](const NetGraph::Node* node) {
    if (!node || node->driverSites.empty())
      return DriverKind::None;
    bool procedural = false;
    bool continuous = false;
    for (const void* site : node->driverSites) {
      if (proceduralSites.contains(site))
        procedural = true;
      else
        continuous = true;
    }
    if (procedural && continuous)
      return DriverKind::Mixed;
    return procedural ? DriverKind::Procedural : DriverKind::Continuous;
  };

  result.iface.name = moduleName;
  for (const auto& param : result.ir.params) {
    ParamInfo info;
    info.name = param.name;
    if (param.defaultValue)
      info.defaultExpr = printCompact(*param.defaultValue);
    result.iface.params.push_back(std::move(info));
  }

  for (const auto& [name, direction] : directions.directions) {
    const DeclIR* decl = directionDecl(result.ir, name);
    const NetGraph::Node* node = graph.find(name);

    InferredSignal signal;
    signal.name = name;
    signal.direction = direction;
    signal.explicitDirection = decl && decl->hasExplicitDirection;
    signal.isInterface = decl && decl->isInterface;
    signal.hasInitializer = decl && decl->hasInitializer;
    signal.location = signalLocation(decl, node);
    if (auto typeIt = typeResult.types.find(name); typeIt != typeResult.types.end()) {
      signal.isTyped = true;
      signal.typeName = typeIt->second.typeName;
      signal.typePackage = typeIt->second.typePackage;
      signal.typeText = typeIt->second.typeText;
      signal.typeKind = typeIt->second.typeKind;
    }
    signal.widthExplicit = explicitWidths.contains(name);
    if (decl && decl->type && !decl->isInterface)
      signal.declaredRangeText =
          declaredRangeText(*decl->type, *result.ir.moduleScope);
    auto widthIt = widths.find(name);
    if (widthIt != widths.end())
      signal.width = widthIt->second;
    if (node) {
      signal.drivers = locationList(node->drivers);
      signal.sinks = locationList(node->sinks);
    }
    signal.driverKind = classifyDrivers(node);
    result.signals.push_back(std::move(signal));
  }

  for (const auto& signal : result.signals) {
    if (signal.direction == PortDir::NonPort)
      continue;
    const DeclIR* decl = directionDecl(result.ir, signal.name);
    InferredPort port;
    port.name = signal.name;
    port.info.name = signal.name;
    port.info.dir = signal.direction;
    port.info.widthExpr = signal.declaredRangeText.empty()
                              ? widthRangeText(signal.width)
                              : signal.declaredRangeText;
    port.drivers = signal.drivers;
    port.sinks = signal.sinks;
    port.driverKind = signal.driverKind;
    if (signal.isTyped) {
      // Lowering emits `<typeText>` for typed ports (Task 3); the numeric range
      // is kept in widthExpr for consumers that still need a bit width.
      port.info.isTyped = true;
      port.info.typeName = signal.typeName;
      port.info.typePackage = signal.typePackage;
      port.info.typeKind = signal.typeKind;
      port.info.typeText = signal.typeText;
      port.info.widthUnknown = signal.width.isUnknown();
    }
    else if (decl) {
      if (decl->isInterface) {
        port.info.modport = decl->modport;
        port.info.typeText = decl->typeText;
      }
      else if (decl->type) {
        port.info.typeText = portTypeText(*decl->type);
      }
    }
    result.iface.ports.push_back(port.info);
    result.ports.push_back(std::move(port));
  }

  // Package dependencies of typed ports/signals, sorted and deduplicated.
  std::set<std::string> packages;
  for (const auto& signal : result.signals) {
    if (signal.isTyped && !signal.typePackage.empty())
      packages.insert(signal.typePackage);
  }
  for (const auto& port : result.ports) {
    if (port.info.isTyped && !port.info.typePackage.empty())
      packages.insert(port.info.typePackage);
  }
  result.packageImports.assign(packages.begin(), packages.end());

  appendDiagnostics(result.diagnostics, widthDiagnostics);
  sortDiagnostics(result.diagnostics);
  return result;
}

} // namespace mhdlc::infer
