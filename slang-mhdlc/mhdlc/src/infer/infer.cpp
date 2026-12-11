#include "mhdlc/infer/infer.hh"

#include <algorithm>
#include <map>
#include <set>
#include <utility>

namespace mhdlc::infer {
namespace {

using namespace slang::syntax;

bool controlFlag(const ModuleIR& ir, std::string_view name, bool defaultValue) {
  const ControlIR* control = ir.findControl(name);
  if (!control)
    return defaultValue;
  switch (control->op) {
    case ControlIR::Op::Plus:
      return true;
    case ControlIR::Op::Minus:
      return false;
    case ControlIR::Op::Assign:
      if (control->number)
        return *control->number != 0;
      if (control->text == "true" || control->text == "1")
        return true;
      if (control->text == "false" || control->text == "0")
        return false;
      return defaultValue;
    case ControlIR::Op::None:
      return defaultValue;
  }
  return defaultValue;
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

/// Width lookup backed by the Phase A width table.
class SignalWidthLookup final : public Scope::WidthLookup {
public:
  explicit SignalWidthLookup(const std::map<std::string, WidthExpr>& widths) :
      widths_(widths) {}

  const WidthExpr* findSignalWidth(std::string_view name) const override {
    auto it = widths_.find(std::string(name));
    return it == widths_.end() ? nullptr : &it->second;
  }

  const WidthExpr* findParamValue(std::string_view) const override { return nullptr; }

private:
  const std::map<std::string, WidthExpr>& widths_;
};

/// Width constraints are snapshotted while the lexical scope is alive:
/// block scopes created by the walker are temporaries, so only the resolved
/// target names and the RHS syntax pointer are kept.
struct WidthConstraint {
  std::vector<std::string> targets;
  const ExpressionSyntax* rhs = nullptr;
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
  return WidthExpr::max(current, candidate);
}

/// Initial Phase A width of one declaration.
WidthExpr declarationWidth(const DeclIR& decl, const Scope& scope,
                           std::vector<Diagnostic>& diagnostics) {
  if (decl.isInterface)
    return WidthExpr::unknown();
  if (!decl.type)
    return WidthExpr::unknown();
  return typeWidth(*decl.type, scope, &diagnostics);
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
  result.portCheck = controlFlag(result.ir, "portchk", false);

  const std::vector<ResolvedInstance> instances =
      resolveInstances(result.ir, db, result.diagnostics);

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

  SignalWidthLookup lookup(widths);
  result.ir.moduleScope->setWidthLookup(&lookup);

  std::vector<WidthConstraint> constraints;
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
  for (int round = 0; round < 16; ++round) {
    bool changed = false;
    constraintDiagnostics.clear();
    for (const auto& constraint : constraints) {
      const WidthExpr rhs =
          inferWidth(*constraint.rhs, *result.ir.moduleScope, constraintDiagnostics);
      if (rhs.isUnknown())
        continue;
      for (const auto& name : constraint.targets) {
        auto it = widths.find(name);
        if (it == widths.end())
          continue;
        if (explicitWidths.contains(name)) {
          if (it->second.isConstant() && rhs.isConstant() &&
              rhs.value > it->second.value && reportedConflicts.insert(name).second) {
            const DeclIR* decl = directionDecl(result.ir, name);
            result.diagnostics.push_back(Diagnostic::error(
                "mhdlc::infer.width-conflict",
                "explicit width of '" + name + "' is " +
                    std::to_string(it->second.value) +
                    " bit(s) but an assignment needs " + std::to_string(rhs.value) +
                    " bit(s)",
                decl ? decl->location : slang::SourceLocation()));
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
  appendDiagnostics(result.diagnostics, constraintDiagnostics);

  result.ir.moduleScope->setWidthLookup(nullptr);

  NetGraph::DirectionResult directions =
      graph.inferDirections(result.ir.decls, result.portCheck);
  appendDiagnostics(result.diagnostics, directions.diagnostics);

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
    signal.location = signalLocation(decl, node);
    signal.widthExplicit = explicitWidths.contains(name);
    auto widthIt = widths.find(name);
    if (widthIt != widths.end())
      signal.width = widthIt->second;
    if (node) {
      signal.drivers = locationList(node->drivers);
      signal.sinks = locationList(node->sinks);
    }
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
    port.info.widthExpr = widthRangeText(signal.width);
    port.drivers = signal.drivers;
    port.sinks = signal.sinks;
    if (decl) {
      if (decl->isInterface) {
        port.info.modport = decl->modport;
        port.info.typeText = decl->typeText;
      }
      else if (decl->type) {
        port.info.typeText = printCompact(*decl->type);
      }
    }
    result.iface.ports.push_back(port.info);
    result.ports.push_back(std::move(port));
  }

  appendDiagnostics(result.diagnostics, widthDiagnostics);
  sortDiagnostics(result.diagnostics);
  return result;
}

} // namespace mhdlc::infer
