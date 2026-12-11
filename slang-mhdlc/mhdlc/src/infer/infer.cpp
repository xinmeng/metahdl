#include "mhdlc/infer/infer.hh"

#include <algorithm>
#include <map>
#include <set>
#include <utility>

namespace mhdlc::infer {
namespace {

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

InferredModule inferModule(const slang::syntax::MetaHDLModuleSyntax& unit, const std::string& moduleName,
                           const ModuleDB& db) {
  InferredModule result;
  result.ir = buildModuleIR(unit, moduleName, db);
  result.portCheck = controlFlag(result.ir, "portchk", false);

  const std::vector<ResolvedInstance> instances =
      resolveInstances(result.ir, db, result.diagnostics);

  NetGraph graph;
  collectNetGraph(result.ir, instances, graph);

  NetGraph::DirectionResult directions =
      graph.inferDirections(result.ir.decls, result.portCheck);
  result.diagnostics.insert(result.diagnostics.end(), directions.diagnostics.begin(),
                            directions.diagnostics.end());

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

  sortDiagnostics(result.diagnostics);
  return result;
}

} // namespace mhdlc::infer
