#include "mhdlc/infer/generate.hh"

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "mhdlc/infer/fsm_check.hh"
#include "mhdlc/infer/infer.hh"
#include "mhdlc/infer/ir.hh"
#include "mhdlc/infer/net_graph.hh"
#include "mhdlc/infer/params.hh"
#include "mhdlc/infer/width.hh"
#include "slang/syntax/AllSyntax.h"
#include "slang/syntax/SyntaxPrinter.h"

namespace mhdlc::infer {
GeneratePlan planGenerateImpl(const GenerateNodeIR& node, const Scope& scope,
                              std::vector<Diagnostic>& diagnostics,
                              const ParamEnv* foldedParams);

namespace {

using namespace slang::syntax;

/// Documented cap on the number of iterations of one constant generate loop.
///
/// It is deliberately far below slang's elaboration `maxGenerateSteps`
/// (131072): every iteration builds a local scope and runs the width machinery,
/// so a runaway loop would be more expensive to infer than to elaborate. A loop
/// that exceeds the cap is reported and not expanded.
constexpr size_t kMaxGenerateIterations = 4096;

const ExpressionSyntax& stripParens(const ExpressionSyntax& expr);

std::string locationText(slang::SourceLocation location) {
  if (!location.valid())
    return {};
  return std::to_string(location.offset());
}

/// Type spelling used in conflict diagnostics: the source type text, its named
/// type, or the implicit logic fallback.
std::string typeStateText(const TypeState& state) {
  if (!state.typeText.empty())
    return state.typeText;
  if (!state.typeName.empty())
    return state.typeName;
  return "logic";
}

std::vector<std::string> locationList(
    const std::vector<slang::SourceLocation>& locations) {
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

void appendDiagnostics(std::vector<Diagnostic>& destination,
                       const std::vector<Diagnostic>& source) {
  for (const auto& diagnostic : source) {
    if (std::find(destination.begin(), destination.end(), diagnostic) ==
        destination.end())
      destination.push_back(diagnostic);
  }
}

bool isConstantName(std::string_view name, std::string_view genvar) {
  if (genvar.empty())
    return false;
  if (name == genvar)
    return true;
  for (size_t found = name.find(genvar); found != std::string_view::npos;
       found = name.find(genvar, found + 1)) {
    const size_t end = found + genvar.size();
    if (found > 0 && name[found - 1] == '_' &&
        (end == name.size() || name[end] == '_'))
      return true;
  }
  return false;
}

/// Applies one genvar substitution to @a name (standalone token or `_<genvar>`
/// segment). Other occurrences are left untouched.
std::string substituteName(std::string_view name, std::string_view genvar,
                           int64_t value) {
  if (genvar.empty())
    return std::string(name);
  if (name == genvar)
    return std::to_string(value);
  const std::string digits = std::to_string(value);
  std::string result;
  result.reserve(name.size() + digits.size());
  size_t pos = 0;
  while (pos < name.size()) {
    const size_t found = name.find(genvar, pos);
    if (found == std::string_view::npos) {
      result.append(name.substr(pos));
      break;
    }
    const size_t end = found + genvar.size();
    const bool segment = found > 0 && name[found - 1] == '_' &&
                         (end == name.size() || name[end] == '_');
    if (segment) {
      result.append(name.substr(pos, found - pos));
      result += digits;
      pos = end;
      continue;
    }
    // Not a substitutable segment: keep one more character and continue after
    // it so overlapping occurrences are still examined.
    result.append(name.substr(pos, found + 1 - pos));
    pos = found + 1;
  }
  return result;
}

/// Parameter environment used by planGenerate: folds module/local parameter
/// defaults to constants while still resolving names bound by the enclosing
/// iteration lookups (genvars, package constants).
class PlanLookup final : public Scope::WidthLookup {
public:
  explicit PlanLookup(const Scope& scope, const ParamEnv* foldedParams = nullptr) :
      scope_(scope), foldedParams_(foldedParams) {}

  const WidthExpr* findSignalWidth(std::string_view) const override { return nullptr; }

  const WidthExpr* findParamValue(std::string_view name) const override {
    const std::string key(name);
    if (auto it = cache_.find(key); it != cache_.end())
      return it->second.isUnknown() ? nullptr : &it->second;
    if (!resolving_.insert(key).second)
      return nullptr;
    struct ResolveGuard {
      std::set<std::string>& set;
      std::string key;
      ~ResolveGuard() { set.erase(key); }
    } guard{resolving_, key};

    const Scope* owner = &scope_;
    while (owner && !owner->hasParam(name))
      owner = owner->parent();
    if (owner) {
      // A module `parameter` is overridable and therefore symbolic even when
      // its default is a literal; `localparam` and iteration-bound genvars
      // fold normally. A static bounds check may ask for the folded module
      // defaults instead so parameterized loops can still be checked.
      if (!owner->isGenerateScope() && !owner->isLocalParam(name)) {
        if (foldedParams_) {
          if (const WidthExpr* folded = foldedParams_->find(name);
              folded && !folded->isUnknown()) {
            auto it = cache_.emplace(key, *folded).first;
            return &it->second;
          }
        }
        auto it = cache_.emplace(key, WidthExpr::symbol(key)).first;
        return &it->second;
      }
      if (const ExpressionSyntax* defaultValue = owner->paramDefault(name)) {
        Scope evaluator(&scope_);
        evaluator.setWidthLookup(this);
        const WidthExpr folded = evalConstant(*defaultValue, evaluator);
        if (folded.isConstant()) {
          auto it = cache_.emplace(key, folded).first;
          return &it->second;
        }
      }
    }
    // Fall back to whatever the enclosing iteration/module lookup already
    // knows: bound genvars, local parameters and package constants.
    if (const Scope::WidthLookup* lookup = scope_.widthLookup()) {
      if (const WidthExpr* bound = lookup->findParamValue(name))
        return bound;
    }
    cache_.emplace(key, WidthExpr::unknown());
    return nullptr;
  }

  const WidthExpr* findScopedParamValue(std::string_view package,
                                        std::string_view name) const override {
    const Scope::WidthLookup* lookup = scope_.widthLookup();
    return lookup ? lookup->findScopedParamValue(package, name) : nullptr;
  }

  const IbTypeInfo* findType(std::string_view name,
                             std::string_view package) const override {
    const Scope::WidthLookup* lookup = scope_.widthLookup();
    return lookup ? lookup->findType(name, package) : nullptr;
  }

  std::optional<int64_t> evaluateConstantCall(
      const ExpressionSyntax& expr) const override {
    const Scope::WidthLookup* lookup = scope_.widthLookup();
    return lookup ? lookup->evaluateConstantCall(expr) : std::nullopt;
  }

private:
  const Scope& scope_;
  const ParamEnv* foldedParams_ = nullptr;
  mutable std::map<std::string, WidthExpr> cache_;
  mutable std::set<std::string> resolving_;
};

/// Width lookup of one generate iteration: local declarations shadow module
/// names, genvars and local parameters resolve to their iteration values, and
/// everything else falls through to the module lookup.
class GenerateWidthLookup final : public Scope::WidthLookup {
public:
  GenerateWidthLookup(const std::map<std::string, WidthExpr>& widths,
                      const std::map<std::string, WidthExpr>& params,
                      const Scope::WidthLookup* parent,
                      const std::vector<ParamEnv>* genvarEnvs) :
      widths_(widths), params_(params), parent_(parent),
      genvarEnvs_(genvarEnvs) {}

  const WidthExpr* findSignalWidth(std::string_view name) const override {
    auto it = widths_.find(std::string(name));
    if (it != widths_.end())
      return &it->second;
    return parent_ ? parent_->findSignalWidth(name) : nullptr;
  }

  const WidthExpr* findParamValue(std::string_view name) const override {
    auto it = params_.find(std::string(name));
    if (it != params_.end())
      return &it->second;
    return parent_ ? parent_->findParamValue(name) : nullptr;
  }

  const std::vector<WidthExpr>* findSignalShape(std::string_view name) const override {
    return parent_ ? parent_->findSignalShape(name) : nullptr;
  }

  const IbTypeInfo* findType(std::string_view name,
                             std::string_view package) const override {
    return parent_ ? parent_->findType(name, package) : nullptr;
  }

  const WidthExpr* findScopedParamValue(std::string_view package,
                                        std::string_view name) const override {
    return parent_ ? parent_->findScopedParamValue(package, name) : nullptr;
  }

  const InterfaceReference* findInterfaceReference(
      std::string_view name) const override {
    return parent_ ? parent_->findInterfaceReference(name) : nullptr;
  }

  const IbInterfaceInfo* findInterfaceDefinition(
      std::string_view type) const override {
    return parent_ ? parent_->findInterfaceDefinition(type) : nullptr;
  }

  std::optional<int64_t> evaluateConstantCall(
      const ExpressionSyntax& expr) const override {
    return parent_ ? parent_->evaluateConstantCall(expr) : std::nullopt;
  }

  bool expressionDependsOnOverride(
      const ExpressionSyntax& expr) const override {
    return parent_ && parent_->expressionDependsOnOverride(expr);
  }

  const std::vector<ParamEnv>* findGenvarEnvironments() const override {
    return genvarEnvs_;
  }

private:
  const std::map<std::string, WidthExpr>& widths_;
  const std::map<std::string, WidthExpr>& params_;
  const Scope::WidthLookup* parent_ = nullptr;
  const std::vector<ParamEnv>* genvarEnvs_ = nullptr;
};

bool proceduralBlockKind(BlockIR::Kind kind) {
  switch (kind) {
    case BlockIR::Kind::Always:
    case BlockIR::Kind::Initial:
    case BlockIR::Kind::Final:
    case BlockIR::Kind::FF:
    case BlockIR::Kind::FSM:
      return true;
    default:
      return false;
  }
}

DriverKind classifyDrivers(const NetGraph::Node* node,
                           const std::set<const void*>& proceduralSites) {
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
}

/// True for declarations whose packed width is spelled in the source.
bool hasExplicitWidth(const DeclIR& decl) {
  if (decl.isInterface || !decl.type)
    return decl.packedDimensions && !decl.packedDimensions->empty();
  return true;
}

/// Base identifier of an lvalue (`q`, `q[0]`, `q.field`), or an empty string
/// for every other expression. Mirrors the net-graph lvalue walk.
std::string lvalueBaseName(const ExpressionSyntax& expr) {
  switch (expr.kind) {
    case SyntaxKind::IdentifierName:
      return std::string(expr.as<IdentifierNameSyntax>().identifier.valueText());
    case SyntaxKind::IdentifierSelectName:
      return std::string(
          expr.as<IdentifierSelectNameSyntax>().identifier.valueText());
    case SyntaxKind::ElementSelectExpression:
      return lvalueBaseName(
          *expr.as<ElementSelectExpressionSyntax>().left);
    case SyntaxKind::MemberAccessExpression:
      return lvalueBaseName(*expr.as<MemberAccessExpressionSyntax>().left);
    case SyntaxKind::ParenthesizedExpression:
      return lvalueBaseName(
          *expr.as<ParenthesizedExpressionSyntax>().expression);
    case SyntaxKind::ScopedName: {
      auto& scoped = expr.as<ScopedNameSyntax>();
      if (scoped.separator.kind == slang::parsing::TokenKind::Dot)
        return lvalueBaseName(*scoped.left);
      return {};
    }
    default:
      return {};
  }
}

std::string generateConstructText(GenerateKind kind) {
  switch (kind) {
    case GenerateKind::If:
      return "if generate";
    case GenerateKind::Case:
      return "case generate";
    case GenerateKind::Loop:
      return "for generate";
    case GenerateKind::Region:
      break;
  }
  return "generate";
}

std::string expressionSourceText(const ExpressionSyntax& expr) {
  slang::syntax::SyntaxPrinter printer;
  printer.setIncludeComments(false);
  printer.setSquashNewlines(false);
  printer.printExcludingLeadingComments(expr);
  const std::string text = printer.str();
  // Diagnostic messages are classified per log line, so the expression text
  // must stay on one line: collapse every whitespace run to a single space and
  // trim the ends.
  std::string result;
  result.reserve(text.size());
  bool pendingSpace = false;
  for (const char ch : text) {
    if (std::isspace(static_cast<unsigned char>(ch))) {
      pendingSpace = !result.empty();
      continue;
    }
    if (pendingSpace) {
      result += ' ';
      pendingSpace = false;
    }
    result += ch;
  }
  return result;
}

/// A generated loop is emitted verbatim with its own block scope. Local names
/// keep their source spelling, so no `_<genvar>` naming convention is checked
/// or enforced here.
void reportUnresolvedBound(const GenerateNodeIR& node, const ExpressionSyntax* expr,
                           std::string_view what,
                           std::vector<Diagnostic>& diagnostics,
                           const WidthExpr* evaluated = nullptr) {
  const slang::SourceLocation location =
      expr ? expr->getFirstToken().location()
           : (node.syntax ? node.syntax->getFirstToken().location()
                          : slang::SourceLocation());
  std::string message = generateConstructText(node.kind);
  if (!node.genvarName.empty())
    message += " genvar '" + node.genvarName + "'";
  std::string source = expr ? expressionSourceText(*expr) : std::string();
  if (source.empty())
    source = "<missing>";
  const std::string evaluatedText =
      evaluated && !evaluated->isUnknown() ? evaluated->toString() : "unknown";
  message += ": " + std::string(what) + " '" + source +
             "' is unresolved (evaluated: " + evaluatedText + "); expected ";
  if (evaluated && evaluated->isConstant())
    message += "a non-zero constant integer expression";
  else
    message += "a constant integer expression";
  message += "; the generate construct cannot be inferred";
  diagnostics.push_back(Diagnostic::error(
      "mhdl::infer.generate-bounds-unresolved", std::move(message), location));
}

/// Solves the local width table of one iteration over the constraints it
/// contributed. Local names are unmangled, so only constraints of this
/// iteration take part; outer targets are skipped because they are not in the
/// local width table.
void solveLocalWidths(GenerateIterationScope& state,
                      const std::vector<WidthConstraint>& constraints, size_t begin,
                      size_t end, const ParamEnv& joinParams,
                      std::vector<Diagnostic>& diagnostics) {
  // Local declarations are emitted inside the generate loop, so a genvar in a
  // local width stays in scope and must retain its symbolic spelling. The
  // genvar-free guard applies to module-level ranges joined outside the loop.
  ParamEnv localJoinParams = joinParams;
  localJoinParams.clearGenvars();
  std::set<std::string> reportedConflicts;
  std::vector<Diagnostic> roundDiagnostics;
  std::map<std::string, slang::SourceLocation> valueSelectedWidths;
  for (int round = 0; round < 16; ++round) {
    bool changed = false;
    roundDiagnostics.clear();
    for (size_t index = begin; index < end; ++index) {
      const WidthConstraint& constraint = constraints[index];
      const WidthExpr rhs = [&]() {
        if (constraint.fixed)
          return *constraint.fixed;
        if (constraint.sliceWidth)
          return *constraint.sliceWidth;
        if (!constraint.rhs)
          return WidthExpr::unknown();
        const Scope& scope =
            constraint.scope ? *constraint.scope : *state.scope;
        const WidthExpr* targetWidth = nullptr;
        WidthExpr targetValue;
        if (constraint.rhs->kind == SyntaxKind::AssignmentPatternExpression) {
          for (const auto& name : constraint.targets) {
            auto targetIt = state.widths.find(name);
            if (targetIt != state.widths.end() &&
                !targetIt->second.isUnknown()) {
              targetValue = targetIt->second;
              targetWidth = &targetValue;
              break;
            }
          }
        }
        return inferAssignmentWidth(*constraint.rhs, scope, roundDiagnostics,
                                    targetWidth);
      }();
      if (rhs.isUnknown())
        continue;
      // A concatenation lvalue sizes each operand on its own; the whole
      // right-hand side is not the width of any single target.
      if (constraint.concatTarget)
        continue;
      for (const auto& name : constraint.targets) {
        auto it = state.widths.find(name);
        if (it == state.widths.end())
          continue;
        if (state.explicitWidths.contains(name)) {
          if (constraint.sliceWidth)
            continue;
          WidthExpr limit = it->second;
          if (constraint.lhsWidth)
            limit = *constraint.lhsWidth;
          if (limit.isConstant() && rhs.isConstant() && rhs.value > limit.value &&
              reportedConflicts.insert(name).second) {
            const std::string source =
                constraint.source.empty() ? "an assignment" : constraint.source;
            const std::string message =
                "explicit width of '" + name + "' is " +
                std::to_string(limit.value) + " bit(s) but " + source + " needs " +
                std::to_string(rhs.value) + " bit(s)";
            Diagnostic diagnostic =
                constraint.fixed
                    ? Diagnostic::error("mhdl::infer.width-conflict", message,
                                        constraint.location)
                    : Diagnostic::warning("mhdl::infer.width-conflict", message,
                                          constraint.location);
            if (constraint.lhs)
              diagnostic.controlLocation = constraint.lhs->getFirstToken().location();
            diagnostics.push_back(std::move(diagnostic));
          }
          continue;
        }
        bool selectedByValue = false;
        WidthExpr joined = joinWidth(it->second, rhs, &localJoinParams, nullptr,
                                     &selectedByValue);
        if (selectedByValue)
          valueSelectedWidths.emplace(name, constraint.location);
        if (!(joined == it->second)) {
          it->second = std::move(joined);
          changed = true;
        }
      }
    }
    if (!changed)
      break;
  }
  appendDiagnostics(diagnostics, roundDiagnostics);
  for (const auto& [name, location] : valueSelectedWidths) {
    const auto it = state.widths.find(name);
    if (it == state.widths.end())
      continue;
    if (it->second.containsMax()) {
      diagnostics.push_back(Diagnostic::error(
          "mhdl::infer.unresolved-width",
          "net '" + name + "' has incompatible symbolic width candidates (" +
              it->second.toString() + "); no valid range can be emitted",
          location));
      continue;
    }
    if (!referencesParam(it->second, localJoinParams))
      continue;
    diagnostics.push_back(Diagnostic::warning(
        "mhdl::infer.parameterized-width-inferred",
        "signal '" + name + "' is inferred to parameterized " +
            it->second.toString() +
            " width, use explicit declaration if this result is not intended",
        location));
  }
}

/// Declared packed range text of a local declaration, in the iteration scope so
/// a genvar bound in the range (`nonport [k:0] w_k`) folds.
std::string localRangeText(const DeclIR& decl, const Scope& scope) {
  if (decl.type && !decl.isInterface)
    return declaredRangeText(*decl.type, scope);
  if (decl.packedDimensions && !decl.packedDimensions->empty())
    return declaredRangeText(*decl.packedDimensions, scope);
  return {};
}

/// True when @a value references any genvar of @a subst. Such a width can only
/// be spelled inside the iteration block.
bool referencesGenvar(const WidthExpr& value, const GenerateSubst& subst) {
  if (value.kind == WidthExpr::Kind::Symbol)
    return subst.declares(value.name);
  for (const auto& argument : value.args) {
    if (referencesGenvar(argument, subst))
      return true;
  }
  return false;
}

InferredSignal makeLocalSignal(const DeclIR& decl, GenerateIterationScope& state,
                               const Scope& scope, const TypeResult& types,
                               const NetGraph& graph,
                               const std::set<const void*>& proceduralSites,
                               const GenerateNodeIR& node, size_t iteration,
                               const GenerateSubst& subst) {
  InferredSignal signal;
  signal.name = decl.name;
  signal.direction = PortDir::NonPort;
  signal.inGenerate = true;
  signal.generateNode = &node;
  signal.generateIteration = static_cast<int64_t>(iteration);
  signal.generateSubst = subst;
  signal.explicitDirection = decl.hasExplicitDirection;
  signal.isInterface = decl.isInterface;
  signal.hasInitializer = decl.hasInitializer;
  signal.declKind = decl.kind;
  signal.compilerGenerated = decl.compilerGenerated;
  signal.unpackedDimsText = decl.unpackedDimsText;
  signal.location = decl.location;
  signal.declaredRangeText = localRangeText(decl, scope);
  signal.widthExplicit = state.explicitWidths.contains(decl.name);
  if (auto typeIt = types.types.find(decl.name); typeIt != types.types.end()) {
    signal.isTyped = true;
    signal.typeName = typeIt->second.typeName;
    signal.typePackage = typeIt->second.typePackage;
    signal.typeText = typeIt->second.typeText;
    signal.typeKind = typeIt->second.typeKind;
    signal.typeUnpacked = typeIt->second.unpacked;
    signal.typeCanonicalName = typeIt->second.canonicalName;
    signal.typeCanonicalPackage = typeIt->second.canonicalPackage;
  }
  if (auto widthIt = state.widths.find(decl.name); widthIt != state.widths.end())
    signal.width = widthIt->second;
  if (const NetGraph::Node* graphNode = graph.find(decl.name)) {
    signal.drivers = locationList(graphNode->drivers);
    signal.sinks = locationList(graphNode->sinks);
    signal.driverKind = classifyDrivers(graphNode, proceduralSites);
  }
  // A generated typed declaration driven through a net site is emitted as a
  // net; a procedurally assigned one stays a variable (module-level signals get
  // the same classification, including the mixed-driver diagnostic there).
  signal.typedNet =
      signal.isTyped && signal.driverKind == DriverKind::Continuous;
  return signal;
}

InferredInstance makeLocalInstance(const ResolvedInstance& resolved,
                                   const GenerateNodeIR& node, size_t iteration,
                                   const GenerateSubst& subst) {
  InferredInstance instance;
  instance.moduleName = resolved.instance->moduleName;
  instance.instanceName = resolved.instance->instanceName;
  instance.moduleFound = resolved.interface != nullptr;
  instance.connections = resolved.connections;
  instance.syntax = resolved.instance->syntax;
  instance.declaration = resolved.instance->declaration;
  instance.parameters = resolved.instance->parameters;
  instance.location = resolved.instance->location;
  instance.generateNode = &node;
  instance.generateIteration = static_cast<int64_t>(iteration);
  instance.generateSubst = subst;
  return instance;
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

/// Returns the [begin, end) module-body order range occupied by top-level
/// generate construct @a node, matching buildModuleIR's traversal order.
std::pair<size_t, size_t> generateConstructOrderRange(
    const ModuleIR& ir, const GenerateNodeIR& node) {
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

void walkConstruct(GenerateNodeIR& node, const GenerateSubst& parentSubst,
                   const Scope& parentScope, const ParamEnv& parentParams,
                   const ParamEnv& parentConstantParams,
                   GenerateInferenceContext& context,
                   std::vector<InferredGenerate>& out, bool forced,
                   size_t constructOrder, size_t constructEnd);

/// Infers a pure-SystemVerilog generate construct without planning it.
///
/// Every branch is walked for port, direction and width evidence, while the
/// construct stays un-planned and on the verbatim pass-through path. Defined
/// after the pass-through driver analyzer, which computes the repeated-driver
/// policy this walk applies.
void inferPassThroughConstruct(GenerateNodeIR& node, const Scope& parentScope,
                               const ParamEnv& parentParams,
                               const ParamEnv& parentConstantParams,
                               GenerateInferenceContext& context);

/// Derives the symbolic spelling of one constant-loop iteration's genvar.
///
/// For the standard `for (gv = start; gv < N; gv = gv + step)` loop the last
/// iteration spells as `N - 1` so a width such as `gv * W + W` keeps its
/// parameterization (`N * W`) instead of freezing the default count. Returns
/// nullopt when the header cannot be spelled safely; callers fail closed.
std::optional<WidthExpr> deriveGenvarSpelling(
    const GenerateNodeIR& node, const Scope& parentScope,
    size_t iterationIndex, size_t iterationCount, int64_t iterationValue) {
  if (node.kind != GenerateKind::Loop || !node.initExpr || !node.stopExpr ||
      !node.stepExpr || iterationCount == 0 ||
      iterationIndex >= iterationCount)
    return std::nullopt;
  auto strip = [](const ExpressionSyntax& expr) -> const ExpressionSyntax& {
    const ExpressionSyntax* current = &expr;
    while (current->kind == SyntaxKind::ParenthesizedExpression)
      current = current->as<ParenthesizedExpressionSyntax>().expression;
    return *current;
  };
  const auto isGenvar = [&](const ExpressionSyntax& expr) {
    const ExpressionSyntax& stripped = strip(expr);
    return stripped.kind == SyntaxKind::IdentifierName &&
           stripped.as<IdentifierNameSyntax>().identifier.valueText() ==
               node.genvarName;
  };
  Scope symbolicScope(&parentScope);
  const auto evaluate = [&](const ExpressionSyntax& expr) {
    return evalConstant(expr, symbolicScope);
  };

  const WidthExpr init = evaluate(*node.initExpr);
  if (init.isUnknown())
    return std::nullopt;

  const ExpressionSyntax& condition = strip(*node.stopExpr);
  if (!BinaryExpressionSyntax::isKind(condition.kind))
    return std::nullopt;
  const auto& compare = condition.as<BinaryExpressionSyntax>();
  const bool leftGenvar = isGenvar(*compare.left);
  const bool rightGenvar = isGenvar(*compare.right);
  if (leftGenvar == rightGenvar)
    return std::nullopt;
  const ExpressionSyntax& boundExpr =
      leftGenvar ? *compare.right : *compare.left;
  const WidthExpr bound = evaluate(boundExpr);
  if (bound.isUnknown())
    return std::nullopt;

  enum class Op { Lt, Le, Gt, Ge, Ne, Other };
  Op op = Op::Other;
  auto decode = [&](SyntaxKind kind, bool flip) -> Op {
    switch (kind) {
      case SyntaxKind::LessThanExpression:
        return flip ? Op::Gt : Op::Lt;
      case SyntaxKind::LessThanEqualExpression:
        return flip ? Op::Ge : Op::Le;
      case SyntaxKind::GreaterThanExpression:
        return flip ? Op::Lt : Op::Gt;
      case SyntaxKind::GreaterThanEqualExpression:
        return flip ? Op::Le : Op::Ge;
      case SyntaxKind::InequalityExpression:
        return Op::Ne;
      default:
        return Op::Other;
    }
  };
  op = decode(condition.kind, !leftGenvar);

  std::optional<int64_t> stride;
  const ExpressionSyntax& step = strip(*node.stepExpr);
  switch (step.kind) {
    case SyntaxKind::PostincrementExpression:
    case SyntaxKind::PostdecrementExpression: {
      auto& postfix = step.as<PostfixUnaryExpressionSyntax>();
      if (!isGenvar(*postfix.operand))
        return std::nullopt;
      stride = step.kind == SyntaxKind::PostincrementExpression ? 1 : -1;
      break;
    }
    case SyntaxKind::UnaryPreincrementExpression:
    case SyntaxKind::UnaryPredecrementExpression: {
      auto& prefix = step.as<PrefixUnaryExpressionSyntax>();
      if (!isGenvar(*prefix.operand))
        return std::nullopt;
      stride =
          step.kind == SyntaxKind::UnaryPreincrementExpression ? 1 : -1;
      break;
    }
    case SyntaxKind::AddAssignmentExpression:
    case SyntaxKind::SubtractAssignmentExpression: {
      auto& binary = step.as<BinaryExpressionSyntax>();
      if (!isGenvar(*binary.left))
        return std::nullopt;
      const WidthExpr amount = evaluate(*binary.right);
      if (!amount.isConstant())
        return std::nullopt;
      stride = step.kind == SyntaxKind::AddAssignmentExpression
                   ? amount.value
                   : -amount.value;
      break;
    }
    case SyntaxKind::AssignmentExpression: {
      auto& assignment = step.as<BinaryExpressionSyntax>();
      if (!isGenvar(*assignment.left))
        return std::nullopt;
      const ExpressionSyntax& rhs = strip(*assignment.right);
      if (rhs.kind != SyntaxKind::AddExpression &&
          rhs.kind != SyntaxKind::SubtractExpression)
        return std::nullopt;
      const auto& binary = rhs.as<BinaryExpressionSyntax>();
      const bool left = isGenvar(*binary.left);
      const bool right = isGenvar(*binary.right);
      if (left == right)
        return std::nullopt;
      if (!left && rhs.kind == SyntaxKind::SubtractExpression)
        return std::nullopt;
      const ExpressionSyntax& amountExpr = left ? *binary.right : *binary.left;
      const WidthExpr amount = evaluate(amountExpr);
      if (!amount.isConstant())
        return std::nullopt;
      stride = (rhs.kind == SyntaxKind::AddExpression ? 1 : -1) * amount.value;
      break;
    }
    default:
      return std::nullopt;
  }
  if (!stride || *stride == 0)
    return std::nullopt;

  // A fully constant header needs no parameterization: this iteration's
  // concrete value is its spelling.
  if (init.isConstant() && bound.isConstant())
    return WidthExpr::constant(iterationValue);

  const bool lastIteration = iterationIndex + 1 == iterationCount;
  if (lastIteration && !bound.isConstant()) {
    const WidthExpr one = WidthExpr::constant(1);
    const bool ascending = *stride == 1;
    const bool descending = *stride == -1;
    if (op == Op::Ne) {
      // `gv != bound` stops when the iteration reaches the bound exactly, so
      // the last iteration is `bound - stride`. A parameterized stride is
      // rejected above (evaluate() is not constant), keeping this concrete.
      return *stride > 0
                 ? WidthExpr::sub(bound, WidthExpr::constant(*stride))
                 : WidthExpr::add(bound, WidthExpr::constant(-*stride));
    }
    if (ascending && op == Op::Lt)
      return WidthExpr::sub(bound, one);
    if (ascending && op == Op::Le)
      return bound;
    if (descending && op == Op::Gt)
      return WidthExpr::add(bound, one);
    if (descending && op == Op::Ge)
      return bound;
    return std::nullopt;
  }

  // Other iterations are `start + k * step`. The loop bound is symbolic for a
  // parameterized loop, so the final iteration above must come from the bound.
  if (lastIteration && bound.isConstant())
    return WidthExpr::constant(iterationValue);
  const WidthExpr offset = WidthExpr::mul(
      WidthExpr::constant(static_cast<int64_t>(iterationIndex)),
      WidthExpr::constant(*stride));
  return WidthExpr::add(init, offset);
}

/// Fills @a state's genvar environment table for one branch of @a node.
///
/// One environment per concrete iteration of this loop, composed with every
/// enclosing loop's environments. A width join then evaluates genvar-bearing
/// Max expressions under each iteration and keeps the widest value. The
/// lookup holds a pointer to this vector, so fill it in place. Exceeding the
/// iteration cap leaves it empty so the width stays symbolic instead of
/// expanding combinatorially.
void populateIterationGenvarEnvs(const GenerateNodeIR& node,
                                 const GenerateScopeIR& branch,
                                 const GeneratePlan& plan, bool bindGenvar,
                                 const Scope& parentScope,
                                 GenerateInferenceContext& context,
                                 GenerateIterationScope& state) {
  std::vector<int64_t> iterations;
  if (bindGenvar && node.kind == GenerateKind::Loop &&
      plan.mode == GeneratePlan::Mode::ConstLoop && !plan.values.empty()) {
    iterations = plan.values;
  }
  else if (bindGenvar && node.kind == GenerateKind::Loop) {
    std::vector<Diagnostic> scratch;
    GeneratePlan folded = planGenerateImpl(node, parentScope, scratch,
                                           &context.constantParams);
    if (folded.mode == GeneratePlan::Mode::ConstLoop && !folded.symbolic)
      iterations = std::move(folded.values);
  }

  const std::vector<ParamEnv>* parentGenvarEnvs = nullptr;
  if (const auto* parentLookup = parentScope.widthLookup())
    parentGenvarEnvs = parentLookup->findGenvarEnvironments();

  const auto applyScopeSpellings =
      [&](ParamEnv& env, const std::optional<WidthExpr>& genvarSpelling) {
        for (const auto& [name, spelling] : context.constantParams.spellings())
          env.bindSpelling(name, spelling);
        if (bindGenvar) {
          if (genvarSpelling)
            env.bindSpelling(node.genvarName, *genvarSpelling);
          env.markGenvar(node.genvarName);
        }
        for (const ParamIR& param : branch.params) {
          const auto it = state.paramValues.find(param.name);
          if (it != state.paramValues.end() && !it->second.isUnknown())
            env.bindSpelling(param.name, it->second);
        }
      };

  bool exceeded = false;
  if (iterations.empty()) {
    // A non-loop scope or a symbolic loop inside an enclosing concrete loop
    // inherits every parent iteration environment, so widths depending on an
    // outer genvar can still be folded. Bounded by the iteration cap; an
    // overflow clears the table so inference fails closed symbolically.
    if (parentGenvarEnvs) {
      for (const ParamEnv& parentEnv : *parentGenvarEnvs) {
        if (state.genvarEnvs.size() >= kMaxGenerateIterations) {
          exceeded = true;
          break;
        }
        ParamEnv env = parentEnv;
        for (const ParamIR& param : branch.params) {
          if (!param.defaultValue)
            continue;
          const std::optional<int64_t> value =
              evaluateInterfaceIndexConstant(*param.defaultValue,
                                             *state.scope, env);
          if (value)
            env.bind(param.name, WidthExpr::constant(*value));
        }
        applyScopeSpellings(env, std::nullopt);
        state.genvarEnvs.push_back(std::move(env));
      }
    }
  }
  else {
    for (size_t index = 0; index < iterations.size(); ++index) {
      const int64_t iterationValue = iterations[index];
      const std::optional<WidthExpr> genvarSpelling = deriveGenvarSpelling(
          node, parentScope, index, iterations.size(), iterationValue);
      if (parentGenvarEnvs && !parentGenvarEnvs->empty()) {
        ParamEnv base = context.constantParams;
        base.bind(node.genvarName, WidthExpr::constant(iterationValue));
        base.markGenvar(node.genvarName);
        for (const ParamEnv& parentEnv : *parentGenvarEnvs) {
          if (state.genvarEnvs.size() >= kMaxGenerateIterations) {
            exceeded = true;
            break;
          }
          ParamEnv combined = parentEnv;
          for (const auto& [name, value] : base.values())
            combined.bind(name, value);
          for (const ParamIR& param : branch.params) {
            if (!param.defaultValue)
              continue;
            const std::optional<int64_t> value =
                evaluateInterfaceIndexConstant(*param.defaultValue,
                                               *state.scope, combined);
            if (value)
              combined.bind(param.name, WidthExpr::constant(*value));
          }
          applyScopeSpellings(combined, genvarSpelling);
          state.genvarEnvs.push_back(std::move(combined));
        }
        if (exceeded)
          break;
      }
      else {
        if (state.genvarEnvs.size() >= kMaxGenerateIterations) {
          exceeded = true;
          break;
        }
        ParamEnv env = context.constantParams;
        env.bind(node.genvarName, WidthExpr::constant(iterationValue));
        for (const ParamIR& param : branch.params) {
          if (!param.defaultValue)
            continue;
          const std::optional<int64_t> value =
              evaluateInterfaceIndexConstant(*param.defaultValue,
                                             *state.scope, env);
          if (value)
            env.bind(param.name, WidthExpr::constant(*value));
        }
        applyScopeSpellings(env, genvarSpelling);
        state.genvarEnvs.push_back(std::move(env));
      }
    }
  }
  if (exceeded)
    state.genvarEnvs.clear();
}

/// Builds the temporary ModuleIR that owns one generate branch scope for the
/// net-graph walk: branch declarations and parameters, blocks with procedure
/// scopes, subroutines with their body scopes, and module controls.
void buildIterationLocalModule(const ModuleIR& module,
                               const GenerateScopeIR& branch, Scope& localScope,
                               size_t constructOrder, size_t constructEnd,
                               ModuleIR& local) {
  local.decls = branch.decls;
  local.params = branch.params;
  // Module-level EVAR controls apply only when their source order precedes the
  // generated block's construct-relative order; later module controls must not
  // apply retroactively to an earlier generate construct.
  local.controls = module.controls;

  local.instances = branch.instances;
  for (const BlockIR& source : branch.blocks) {
    BlockIR block;
    block.kind = source.kind;
    block.syntax = source.syntax;
    block.order = constructOrder + source.order;
    if (constructEnd > constructOrder)
      block.order = std::min(block.order, constructEnd - 1);
    if (block.syntax &&
        (block.kind == BlockIR::Kind::Always || block.kind == BlockIR::Kind::Initial ||
         block.kind == BlockIR::Kind::Final)) {
      auto& procedural = block.syntax->as<ProceduralBlockSyntax>();
      block.scope = createStatementScope(*procedural.statement, localScope);
      if (!block.scope)
        block.scope = std::make_unique<Scope>(&localScope);
    }
    local.blocks.push_back(std::move(block));
  }
  for (const SubroutineIR& source : branch.subroutines) {
    if (!source.syntax)
      continue;
    SubroutineIR subroutine;
    subroutine.kind = source.kind;
    subroutine.name = source.name;
    subroutine.returnType = source.returnType;
    subroutine.syntax = source.syntax;
    subroutine.scope = createSubroutineScope(*source.syntax, localScope);
    if (subroutine.kind == SubroutineIR::Kind::Function &&
        !subroutine.name.empty()) {
      subroutine.scope->addLocal(subroutine.name, subroutine.returnType);
    }
    localScope.addSubroutine(subroutine.name, subroutine.returnType);
    local.subroutines.push_back(std::move(subroutine));
  }
}

/// Builds and infers one loop iteration or one selected if/case branch.
///
/// A loop iteration binds its genvar and receives a fresh `GenerateSubst`
/// link; a selected branch keeps the enclosing chain unchanged
/// (`bindGenvar == false`) and only contributes a branch-scoped environment.
void inferScope(ModuleIR& module, GenerateNodeIR& node,
                const GenerateScopeIR& branch, const GeneratePlan& plan,
                size_t iteration, int64_t value, const WidthExpr& genvarValue,
                const GenerateSubst& subst, bool bindGenvar,
                const Scope& parentScope, const ParamEnv& parentParams,
                const ParamEnv& parentConstantParams,
                GenerateInferenceContext& context,
                std::vector<InferredGenerate>& out,
                size_t constructOrder, size_t constructEnd) {
  auto holder = std::make_unique<GenerateIterationScope>();
  GenerateIterationScope* state = holder.get();
  // The iteration environment survives the call: generated constraints keep a
  // pointer to the scope and evaluate their RHS in it during the module width
  // fixed point.
  context.scopes.push_back(std::move(holder));

  state->scope = Scope::createGenerateScope(parentScope);
  if (bindGenvar) {
    state->scope->addParam(node.genvarName, nullptr, nullptr);
    state->paramValues[node.genvarName] = genvarValue;
  }
  state->lookup = std::make_unique<GenerateWidthLookup>(
      state->widths, state->paramValues, parentScope.widthLookup(),
      &state->genvarEnvs);
  state->scope->setWidthLookup(state->lookup.get());

  ParamEnv localParams = parentParams;
  if (bindGenvar) {
    localParams.bind(node.genvarName, genvarValue);
    localParams.markGenvar(node.genvarName);
  }

  // Local parameters are constants visible in this iteration only.
  for (const ParamIR& param : branch.params) {
    state->scope->addParam(param.name, param.defaultValue, param.type,
                           param.local);
    WidthExpr paramValue = WidthExpr::unknown();
    if (param.defaultValue)
      paramValue = evalConstant(*param.defaultValue, *state->scope);
    state->paramValues[param.name] = paramValue;
    localParams.bind(param.name, paramValue);
  }

  // Width joins compare folded module parameter defaults plus the iteration's
  // genvar/localparam bindings. The symbolic spelling above is still what gets
  // emitted, so a parameterized width survives a generate loop.
  ParamEnv joinParams = parentConstantParams;
  for (const auto& [name, value] : state->paramValues)
    joinParams.bind(name, value);
  if (bindGenvar)
    joinParams.markGenvar(node.genvarName);

  populateIterationGenvarEnvs(node, branch, plan, bindGenvar, parentScope,
                              context, *state);

  // Local declarations are signals of this iteration, never module ports.
  for (const DeclIR& decl : branch.decls) {
    if (decl.name.empty())
      continue;
    size_t dims = 0;
    if (decl.declarator)
      dims = decl.declarator->dimensions.size();
    else
      dims = static_cast<size_t>(std::count(
          decl.unpackedDimsText.begin(), decl.unpackedDimsText.end(), '['));
    state->scope->addSignal(decl.name, decl.type, dims);
    const WidthExpr width =
        declarationWidth(decl, *state->scope, context.diagnostics);
    state->widths.emplace(decl.name, width);
    context.generatedNames.insert(decl.name);
    if (hasExplicitWidth(decl))
      state->explicitWidths.insert(decl.name);
  }

  // A generated loop is emitted verbatim with its own block scope, so a local
  // name keeps its source spelling: `lane_bus` stays `lane_bus` and each
  // iteration owns a separate declaration. No genvar naming convention is
  // imposed on declarations, instances or FSM names.

  // A name written by an ff target or an instance connection that is neither
  // declared in this iteration nor known at module level gets no module-level
  // storage: inside a constant loop its identity must come from the genvars.
  // Register such a name as an implicit local signal so it is declared in the
  // iteration block and never leaks into the module port list.
  std::set<std::string> localNames;
  for (const DeclIR& decl : branch.decls)
    localNames.insert(decl.name);
  std::map<std::string, slang::SourceLocation> implicitLocals;

  // Names visible in the enclosing scope (module-level or an outer generate
  // scope) keep their outer identity; only genuinely new names become
  // iteration-local storage.
  const auto outerName = [&](std::string_view name) {
    return parentScope.resolve(name) != NameClass::Unknown;
  };

  // The local ModuleIR owns the iteration scope only while the walk runs; it
  // is handed back to the iteration environment at the end so late constraint
  // evaluation still sees a live scope.
  ModuleIR local;
  local.name = module.name;
  local.moduleScope = std::move(state->scope);
  struct ScopeRestore {
    GenerateIterationScope& state;
    ModuleIR& local;
    ~ScopeRestore() {
      if (!state.scope)
        state.scope = std::move(local.moduleScope);
    }
  } restore{*state, local};
  Scope& localScope = *local.moduleScope;

  const auto addImplicitLocal = [&](const std::string& name,
                                    slang::SourceLocation location) {
    // A name that already resolves in the iteration scope (a declaration, a
    // genvar or a local parameter) or in an enclosing scope is not storage of
    // this iteration: an instance connection to a genvar is a constant, not a
    // net to declare.
    if (name.empty() || localNames.contains(name) || outerName(name) ||
        localScope.resolve(name) != NameClass::Unknown)
      return;
    if (!state->widths.contains(name)) {
      localScope.addSignal(name, nullptr);
      state->widths.emplace(name, WidthExpr::unknown());
      context.generatedNames.insert(name);
    }
    localNames.insert(name);
    implicitLocals.emplace(name, location);
  };

  // An undeclared ff target is per-iteration storage: the instance-connection
  // promotion below must never lift it into the enclosing module.
  std::set<std::string> ffTargetNames;
  if (!subst.empty()) {
    for (const BlockIR& block : branch.blocks) {
      if (block.kind != BlockIR::Kind::FF || !block.syntax)
        continue;
      for (const auto* item :
           block.syntax->as<MetaHDLFFStatementSyntax>().items) {
        if (!item || !item->target)
          continue;
        const std::string base = lvalueBaseName(*item->target);
        if (base.empty() || localNames.contains(base) || outerName(base))
          continue;
        // An ff target that is neither declared in the block nor visible in an
        // enclosing scope is iteration-local storage, whatever its spelling.
        addImplicitLocal(base, item->target->getFirstToken().location());
        ffTargetNames.insert(base);
      }
    }
  }

  buildIterationLocalModule(module, branch, localScope, constructOrder,
                            constructEnd, local);

  const size_t constraintBegin = context.constraints.size();

  std::vector<ResolvedInstance> resolved =
      resolveInstances(local, context.db, context.diagnostics, context.sourceManager);

  std::vector<ParamEnv> instanceEnvs;
  instanceEnvs.reserve(resolved.size());
  for (const ResolvedInstance& instance : resolved) {
    if (instance.interface && instance.instance) {
      instanceEnvs.push_back(buildInstanceEnv(
          *instance.interface, *instance.instance, localParams,
          context.diagnostics, context.constantCallEvaluator));
    }
    else {
      instanceEnvs.emplace_back();
    }
  }

  // Interface connections are resolved before the net walk: a validated
  // connection is tagged @c isInterface and never enters the data net graph. An
  // undeclared name infers an enclosure interface port; a declared module-level
  // interface instance keeps its identity and array claim. Declaring an
  // interface instance inside the iteration stays unsupported (collectGenerateGaps
  // owns that diagnostic), so only module instances with interface ports reach
  // this call. A connection to such a block-local declaration must not invent an
  // unrelated enclosure port.
  std::map<std::string, std::string> localInterfaceInstances;
  for (const ResolvedInstance& instance : resolved) {
    if (!instance.instance || instance.interface ||
        instance.instance->instanceName.empty())
      continue;
    if (context.db.findInterface(instance.instance->moduleName) != nullptr) {
      localInterfaceInstances.emplace(instance.instance->instanceName,
                                      instance.instance->moduleName);
    }
  }
  const auto usesLocalInterface = [&](const ResolvedInstance& instance) {
    bool usesLocal = false;
    for (const InstanceConnection& connection : instance.connections) {
      if (connection.direction != mhdlc::PortDir::Interface)
        continue;
      std::string name;
      std::string modport;
      if (!connection.expr) {
        if (connection.portName.empty())
          continue;
        name = connection.portName;
      }
      else {
        const std::optional<InterfaceActual> actual =
            interfaceActual(*connection.expr);
        if (!actual)
          // Unparseable actuals must reach resolveInterfaceConnections so the
          // D2 diagnostic is still reported.
          return false;
        name = actual->name;
        modport = actual->modport;
      }
      const auto local = localInterfaceInstances.find(name);
      if (local == localInterfaceInstances.end())
        continue;
      if (!modport.empty()) {
        const mhdlc::IbInterfaceInfo* definition =
            context.db.findInterface(local->second);
        if (!definition || !interfaceHasModport(*definition, modport))
          // Not a defined modport of the local interface type: let resolution
          // report the compound actual instead of emitting invalid SV.
          return false;
      }
      usesLocal = true;
    }
    return usesLocal;
  };
  // Index evaluator for interface array element bounds. A loop is inferred
  // once with a symbolic genvar but its constant iterations are known, so each
  // selector is folded once per iteration. A parameterized loop is re-planned
  // with folded module defaults for this check only; a selector that still
  // cannot be folded is skipped rather than guessed.
  std::vector<ParamEnv> loopIndexEnvs;
  if (node.kind == GenerateKind::Loop && bindGenvar &&
      !node.genvarName.empty()) {
    std::vector<int64_t> iterations;
    if (plan.mode == GeneratePlan::Mode::ConstLoop && !plan.values.empty()) {
      iterations = plan.values;
    }
    else {
      std::vector<Diagnostic> scratch;
      GeneratePlan folded = planGenerateImpl(node, parentScope, scratch,
                                             &context.constantParams);
      if (folded.mode == GeneratePlan::Mode::ConstLoop && !folded.symbolic)
        iterations = std::move(folded.values);
    }
    loopIndexEnvs.reserve(iterations.size());
    for (const int64_t iterationValue : iterations) {
      ParamEnv env = context.constantParams;
      env.bind(node.genvarName, WidthExpr::constant(iterationValue));
      env.markGenvar(node.genvarName);
      for (const ParamIR& param : branch.params) {
        if (!param.defaultValue)
          continue;
        const std::optional<int64_t> value =
            evaluateInterfaceIndexConstant(*param.defaultValue, *state->scope, env);
        if (value)
          env.bind(param.name, WidthExpr::constant(*value));
      }
      loopIndexEnvs.push_back(std::move(env));
    }
  }
  const InterfaceIndexEvaluator indexEvaluator =
      [&](const SelectorSyntax& selector) -> std::optional<std::vector<int64_t>> {
    if (selector.kind != SyntaxKind::BitSelect)
      return std::nullopt;
    const auto& bit = selector.as<BitSelectSyntax>();
    if (!bit.expr)
      return std::nullopt;
    if (!loopIndexEnvs.empty()) {
      std::vector<int64_t> results;
      results.reserve(loopIndexEnvs.size());
      for (const ParamEnv& env : loopIndexEnvs) {
        const std::optional<int64_t> value =
            evaluateInterfaceIndexConstant(*bit.expr, *state->scope, env);
        if (!value)
          return std::nullopt;
        results.push_back(*value);
      }
      return results;
    }
    const std::optional<int64_t> value = evaluateInterfaceIndexConstant(
        *bit.expr, *state->scope, context.constantParams);
    if (!value)
      return std::nullopt;
    return std::vector<int64_t>{*value};
  };
  for (size_t instanceIndex = 0; instanceIndex < resolved.size(); ++instanceIndex) {
    ResolvedInstance& instance = resolved[instanceIndex];
    if (!instance.interface || !instance.instance ||
        usesLocalInterface(instance))
      continue;
    resolveInterfaceConnections(*instance.interface, instance.connections,
                                context.interfaceInstanceTypes,
                                context.explicitInterfacePorts,
                                instanceEnvs[instanceIndex],
                                context.interfaceArrays, context.moduleScope,
                                context.inferredInterfacePorts,
                                context.db, context.diagnostics,
                                &indexEvaluator);
  }

  // A loop iteration owns a separate scope, so an undeclared connection net
  // starts out as iteration-local storage. It defaults to the enclosing
  // module once the local width solve below proves that its width can be
  // spelled there; only a genvar-dependent width keeps it block-local. A
  // selected if/case outside a loop is a single instance, so its undeclared
  // connections always infer enclosing module ports.
  std::set<std::string> connectionNets;
  if (!subst.empty()) {
    for (const ResolvedInstance& instance : resolved) {
      for (const InstanceConnection& connection : instance.connections) {
        if (connection.netName.empty() || connection.isInterface)
          continue;
        connectionNets.insert(connection.netName);
        addImplicitLocal(connection.netName, connection.location);
      }
    }
  }

  {
    std::vector<WidthConstraint> instanceConstraints = instanceWidthConstraints(
        resolved, instanceEnvs, localScope, context.diagnostics,
        context.constantCallEvaluator);
    for (auto& constraint : instanceConstraints)
      context.constraints.push_back(std::move(constraint));
  }

  const TypeResult types =
      inferNetTypes(local.decls, resolved, &context.module.decls);
  appendDiagnostics(context.diagnostics, types.diagnostics);

  // FSM blocks of this iteration create state registers, state constants and
  // integer state indices while lowering. Check the FSM graph before the net
  // walk, then register those names as fixed-width iteration-local symbols:
  // user code may read `f_k_cs` / `_IDLE_`, and neither may leak into the
  // module net graph (which would invent a module port).
  std::vector<Diagnostic> fsmDiagnostics;
  std::vector<FsmInfo> localFsms = checkFsms(local, fsmDiagnostics);
  appendDiagnostics(context.diagnostics, fsmDiagnostics);
  for (const auto& fsm : localFsms) {
    if (fsm.name.empty() || fsm.states.empty())
      continue;
    const size_t stateWidth = fsm.states.size();
    const auto addGenerated = [&](const std::string& name, size_t width) {
      // A declaration in this iteration owns the name; the FSM lowering then
      // reports the same redefinition the legacy compiler does.
      if (name.empty() || state->widths.contains(name))
        return;
      localScope.addSignal(name, nullptr);
      state->widths.emplace(name, WidthExpr::constant(width));
      state->explicitWidths.insert(name);
      context.generatedNames.insert(name);
    };
    addGenerated(fsm.name + "_cs", stateWidth);
    addGenerated(fsm.name + "_ns", stateWidth);
    for (const auto& state : fsm.states) {
      addGenerated(state.name, stateWidth);
      addGenerated("_" + state.name + "_", 32);
    }
  }

  // Module-level interface instances and enclosure ports inferred above stay
  // visible inside the iteration; an interface connection resolved in this
  // iteration may have added a new enclosure port, so refresh the shared table
  // before the walk.
  for (const auto& [name, type] : context.interfaceInstanceTypes)
    context.interfaceAccess.addInstance(name, type);
  for (const auto& [name, interfacePort] : context.inferredInterfacePorts)
    context.interfaceAccess.addPort(name, interfacePort.type,
                                    interfacePort.modport);

  NetGraph localGraph;
  collectNetGraph(local, resolved, localGraph, context.onAssignment,
                  context.onSelectChain, &context.interfaceAccess,
                  context.onInitializer);
  const size_t constraintEnd = context.constraints.size();

  solveLocalWidths(*state, context.constraints, constraintBegin, constraintEnd,
                   joinParams, context.diagnostics);
  // A local net with no width evidence keeps the legacy 1-bit default, exactly
  // like a module-level untyped nonport. Explicit declarations keep their
  // (possibly unresolved) declared width.
  for (auto& [name, width] : state->widths) {
    if (width.isUnknown() && !state->explicitWidths.contains(name))
      width = WidthExpr::constant(1);
  }

  // Promote an inferred connection net to the enclosing module when its
  // width and packed shape do not use an enclosing genvar and the net is not
  // per-iteration storage (an ff target): the module graph then lifts it to a
  // port by direction. A genvar-dependent width (`out_k` of a parameterized
  // instance) cannot be spelled outside the block, so that net keeps its
  // iteration-local declaration.
  //
  // The enclosure port keeps the child's type state, not only its width. Every
  // iteration or branch exposing one net must agree: one port backs them all,
  // so a differing type is reported instead of silently keeping one.
  const auto recordPromotedType =
      [&context](const std::string& name, const TypeState& typeState,
                 slang::SourceLocation location) {
        auto [promoted, inserted] =
            context.promotedTypes.emplace(name, typeState);
        if (inserted || identicalTypeState(promoted->second, typeState))
          return;
        context.diagnostics.push_back(Diagnostic::error(
            "mhdl::infer.type-conflict",
            "net '" + name +
                "' has conflicting types across generate iterations or "
                "branches ('" +
                typeStateText(promoted->second) + "' vs '" +
                typeStateText(typeState) + "')",
            location));
      };
  for (const auto& name : connectionNets) {
    if (!implicitLocals.contains(name) || ffTargetNames.contains(name))
      continue;
    bool genvarBound = false;
    if (auto width = state->widths.find(name); width != state->widths.end())
      genvarBound = referencesGenvar(width->second, subst);
    for (size_t index = constraintBegin;
         !genvarBound && index < context.constraints.size(); ++index) {
      const WidthConstraint& constraint = context.constraints[index];
      if (!constraint.shape)
        continue;
      if (std::find(constraint.targets.begin(), constraint.targets.end(),
                    name) == constraint.targets.end())
        continue;
      for (const auto& dimension : *constraint.shape) {
        if (referencesGenvar(dimension, subst)) {
          genvarBound = true;
          break;
        }
      }
    }
    if (genvarBound)
      continue;
    const slang::SourceLocation location = implicitLocals.at(name);
    implicitLocals.erase(name);
    context.generatedNames.erase(name);
    const auto typeIt = types.types.find(name);
    if (typeIt != types.types.end())
      recordPromotedType(name, typeIt->second, location);
  }

  // An if/case branch outside a loop is a single instance: an undeclared
  // connection net is module-level without the promotion step above (there is
  // no local width solve to lift). Carry its type state for the same reason;
  // the shared map also enforces agreement when more than one branch is
  // emitted (a parameter-dependent condition keeps both).
  if (subst.empty()) {
    for (const ResolvedInstance& instance : resolved) {
      for (const InstanceConnection& connection : instance.connections) {
        if (connection.isInterface || connection.netName.empty() ||
            localNames.contains(connection.netName) ||
            context.generatedNames.contains(connection.netName))
          continue;
        const auto typeIt = types.types.find(connection.netName);
        if (typeIt == types.types.end())
          continue;
        recordPromotedType(connection.netName, typeIt->second,
                           connection.location);
      }
    }
  }

  // Local names are per iteration and must not leak into the module graph;
  // outer names (module signals or implicit module nets) keep their edges,
  // and so do promoted connection nets.
  for (const auto& [name, graphNode] : localGraph.nodes()) {
    if (context.generatedNames.contains(name))
      continue;
    for (size_t index = 0; index < graphNode.drivers.size(); ++index) {
      const void* site =
          index < graphNode.driverSites.size() ? graphNode.driverSites[index]
                                               : nullptr;
      context.graph.addDriver(
          name, graphNode.drivers[index], site,
          index < graphNode.driverBits.size() ? graphNode.driverBits[index]
                                              : std::vector<BitInterval>{});
    }
    for (const auto& sink : graphNode.sinks)
      context.graph.addSink(name, sink);
  }

  // A constant loop that runs N times instantiates its body N times, so a
  // driver of an outer net inside the body drives that net N times. The source
  // construct is inferred once, which would otherwise collapse those repeated
  // drivers into one site; add one synthetic site per repetition so the
  // direction lint reports the multi-driver exactly like N unrolled copies.
  //
  // Only whole-net targets count: a genvar-indexed slice (`out[k]`, or an
  // instance port connected to `out[k]`) drives a different bit in every
  // iteration, so treating it as repeated would be a false positive.
  if (context.loopRepeatsExact && context.loopRepeats > 1) {
    // A nested pair of loops at the per-loop cap could repeat a driver
    // millions of times; the lint message only needs a bounded count.
    constexpr size_t kMaxReportedRepeats = 256;
    const size_t repeats =
        std::min(context.loopRepeats, kMaxReportedRepeats);
    std::set<std::string> wholeNetDrivers;
    for (const ResolvedInstance& instance : resolved) {
      for (const InstanceConnection& connection : instance.connections) {
        if (connection.plainNet && !connection.netName.empty() &&
            (connection.direction == mhdlc::PortDir::Output ||
             connection.direction == mhdlc::PortDir::Inout))
          wholeNetDrivers.insert(connection.netName);
      }
    }
    for (const BlockIR& block : local.blocks) {
      if (!block.syntax)
        continue;
      if (block.kind == BlockIR::Kind::ContinuousAssign) {
        for (const auto* assignment :
             block.syntax->as<ContinuousAssignSyntax>().assignments) {
          if (!assignment)
            continue;
          const ExpressionSyntax& target = stripParens(*assignment);
          if (target.kind != SyntaxKind::AssignmentExpression)
            continue;
          const ExpressionSyntax& lhs =
              stripParens(*target.as<BinaryExpressionSyntax>().left);
          if (lhs.kind == SyntaxKind::IdentifierName)
            wholeNetDrivers.insert(
                std::string(lhs.as<IdentifierNameSyntax>().identifier.valueText()));
        }
      }
      else if (block.kind == BlockIR::Kind::FF) {
        for (const auto* item :
             block.syntax->as<MetaHDLFFStatementSyntax>().items) {
          if (!item || !item->target)
            continue;
          const ExpressionSyntax& target = stripParens(*item->target);
          if (target.kind == SyntaxKind::IdentifierName)
            wholeNetDrivers.insert(std::string(
                target.as<IdentifierNameSyntax>().identifier.valueText()));
        }
      }
    }

    for (const std::string& name : wholeNetDrivers) {
      if (context.generatedNames.contains(name))
        continue;
      const NetGraph::Node* graphNode = localGraph.find(name);
      if (!graphNode || graphNode->drivers.empty())
        continue;
      std::set<const void*> sites;
      for (const void* site : graphNode->driverSites)
        sites.insert(site);
      if (sites.empty())
        sites.insert(nullptr);
      for (size_t repeat = 1; repeat < repeats; ++repeat) {
        for (size_t site = 0; site < sites.size(); ++site)
          context.graph.addDriver(name, graphNode->drivers.front(),
                                  context.makeRepeatDriverSite());
      }
    }
  }

  std::set<const void*> localProceduralSites;
  for (const BlockIR& block : local.blocks) {
    if (block.syntax && proceduralBlockKind(block.kind)) {
      localProceduralSites.insert(block.syntax);
      context.proceduralSites.push_back(block.syntax);
    }
  }
  for (const SubroutineIR& subroutine : local.subroutines) {
    if (subroutine.syntax) {
      localProceduralSites.insert(subroutine.syntax);
      context.proceduralSites.push_back(subroutine.syntax);
    }
  }

  InferredGenerate entry;
  entry.node = &node;
  entry.scope = &branch;
  entry.mode = plan.mode;
  entry.branch = plan.branch;
  // Loops are inferred once and re-emitted with their original control
  // syntax; only constructs inferred per iteration (none today) would carry a
  // larger count.
  entry.iterationCount = 1;
  entry.iteration = iteration;
  entry.value = value;
  entry.subst = subst;
  for (const DeclIR& decl : branch.decls) {
    if (decl.name.empty())
      continue;
    entry.signals.push_back(makeLocalSignal(decl, *state, localScope, types,
                                            localGraph, localProceduralSites, node,
                                            iteration, subst));
  }
  for (const auto& [name, location] : implicitLocals) {
    DeclIR synthetic;
    synthetic.kind = DeclIR::Kind::NonPort;
    synthetic.name = name;
    synthetic.direction = mhdlc::PortDir::NonPort;
    synthetic.inGenerate = true;
    synthetic.location = location;
    entry.signals.push_back(makeLocalSignal(synthetic, *state, localScope, types,
                                            localGraph, localProceduralSites, node,
                                            iteration, subst));
  }
  std::sort(entry.signals.begin(), entry.signals.end(),
            [](const InferredSignal& lhs, const InferredSignal& rhs) {
              return lhs.name < rhs.name;
            });
  for (const ResolvedInstance& instance : resolved) {
    if (!instance.instance)
      continue;
    // Interface instances are not module instances and stay unsupported inside
    // an active generate until A3.
    if (context.db.findInterface(instance.instance->moduleName) != nullptr)
      continue;
    entry.instances.push_back(
        makeLocalInstance(instance, node, iteration, subst));
  }
  entry.fsms = std::move(localFsms);
  for (auto& fsm : entry.fsms) {
    fsm.generateNode = &node;
    fsm.generateIteration = static_cast<int64_t>(iteration);
  }
  out.push_back(std::move(entry));

  // Nested constructs belong to the same iteration environment: their names
  // compose with this genvar and their bounds may use it.
  for (const GenerateMemberIR& member : branch.members) {
    if (member.node)
      walkConstruct(*member.node, subst, localScope, localParams, joinParams,
                    context, out, /* forced */ true, constructOrder,
                    constructEnd);
  }
}

/// Compares the local signals inferred for every branch of a symbolic if/case.
///
/// Both branches are emitted, so a name present in more than one branch must
/// have the same direction, type, unpacked shape and width in all of them.
void checkSymbolicBranchConsistency(
    const GenerateNodeIR& node,
    const std::vector<InferredGenerate>& entries, size_t begin,
    std::vector<Diagnostic>& diagnostics) {
  std::map<std::string, const InferredSignal*> shared;
  for (size_t index = begin; index < entries.size(); ++index) {
    if (entries[index].node != &node)
      continue;
    for (const InferredSignal& signal : entries[index].signals) {
      auto [it, inserted] = shared.emplace(signal.name, &signal);
      if (inserted)
        continue;
      const InferredSignal& previous = *it->second;
      const bool same =
          previous.direction == signal.direction &&
          previous.isTyped == signal.isTyped &&
          previous.typeName == signal.typeName &&
          previous.typePackage == signal.typePackage &&
          previous.typeText == signal.typeText &&
          previous.typeUnpacked == signal.typeUnpacked &&
          previous.typeCanonicalName == signal.typeCanonicalName &&
          previous.typeCanonicalPackage == signal.typeCanonicalPackage &&
          previous.unpackedDimsText == signal.unpackedDimsText &&
          previous.width == signal.width;
      if (same)
        continue;
      diagnostics.push_back(Diagnostic::error(
          "mhdl::infer.generate-branch-mismatch",
          "generate branches infer different types or widths for '" +
              signal.name + "': " + previous.width.toString() + " vs " +
              signal.width.toString() + "; both branches are emitted, so the "
              "shared name must agree",
          signal.location));
    }
  }
}

void walkConstruct(GenerateNodeIR& node, const GenerateSubst& parentSubst,
                   const Scope& parentScope, const ParamEnv& parentParams,
                   const ParamEnv& parentConstantParams,
                   GenerateInferenceContext& context,
                   std::vector<InferredGenerate>& out, bool forced,
                   size_t constructOrder, size_t constructEnd) {
  // Pure SystemVerilog constructs at module level stay pass-through: they are
  // never planned or lowered, but every branch is still walked for the ports,
  // directions and widths of the enclosing module.
  if (!forced && !node.containsMetaHDL) {
    inferPassThroughConstruct(node, parentScope, parentParams,
                              parentConstantParams, context);
    return;
  }

  switch (node.kind) {
    case GenerateKind::Region:
      for (const GenerateBranchIR& branch : node.branches) {
        for (const GenerateMemberIR& member : branch.scope.members) {
          if (member.node)
            walkConstruct(*member.node, parentSubst, parentScope, parentParams,
                          parentConstantParams, context, out,
                          /* forced */ true, constructOrder, constructEnd);
        }
      }
      return;
    case GenerateKind::Loop: {
      const GeneratePlan plan =
          planGenerate(node, parentScope, context.diagnostics);
      const bool constant = plan.mode == GeneratePlan::Mode::ConstLoop;
      if (!constant && !plan.symbolic)
        return; // unresolved bound: already reported
      // A zero-trip constant loop elaborates to nothing, exactly like lowering
      // it away; there is no body left to infer or emit.
      if (constant && plan.values.empty()) {
        node.planned = true;
        node.plannedIterations = 0;
        return;
      }
      if (node.branches.empty()) {
        node.planned = true;
        return;
      }
      // Preserve the generate construct: infer the body exactly once with the
      // genvar bound symbolically, so lowering re-emits the original
      // `for (genvar ...)` header and never substitutes iteration constants
      // into names, widths or expressions. The constant iteration values only
      // tell repeated-driver analysis how many elaborated copies exist.
      node.planned = true;
      node.symbolic = true;
      node.plannedIterations = 1;
      const size_t savedRepeats = context.loopRepeats;
      const bool savedExact = context.loopRepeatsExact;
      if (constant) {
        const size_t count = plan.values.size();
        context.loopRepeats =
            context.loopRepeats > std::numeric_limits<size_t>::max() / count
                ? std::numeric_limits<size_t>::max()
                : context.loopRepeats * count;
      }
      else {
        context.loopRepeatsExact = false;
      }
      const GenerateSubst subst(&parentSubst, node.genvarName, std::nullopt);
      inferScope(context.module, node, node.branches.front().scope, plan,
                 /* iteration */ 0, /* value */ 0,
                 WidthExpr::symbol(node.genvarName), subst,
                 /* bindGenvar */ true, parentScope, parentParams,
                 parentConstantParams, context, out, constructOrder,
                 constructEnd);
      context.loopRepeats = savedRepeats;
      context.loopRepeatsExact = savedExact;
      return;
    }
    case GenerateKind::If:
    case GenerateKind::Case: {
      const GeneratePlan plan =
          planGenerate(node, parentScope, context.diagnostics,
                       &context.constantParams);
      if (plan.symbolic) {
        node.planned = true;
        node.symbolic = true;
        const size_t begin = out.size();
        // A symbolic condition may select a different branch per iteration,
        // so repeated-driver extrapolation cannot state a driver count for
        // anything in either branch.
        const bool savedExact = context.loopRepeatsExact;
        context.loopRepeatsExact = false;
        for (size_t index = 0; index < node.branches.size(); ++index) {
          GeneratePlan branchPlan = plan;
          branchPlan.branch = index;
          inferScope(context.module, node, node.branches[index].scope,
                     branchPlan, /* iteration */ 0, /* value */ 0,
                     WidthExpr::unknown(), parentSubst,
                     /* bindGenvar */ false, parentScope, parentParams,
                     parentConstantParams, context, out, constructOrder,
                     constructEnd);
        }
        context.loopRepeatsExact = savedExact;
        checkSymbolicBranchConsistency(node, out, begin, context.diagnostics);
        return;
      }
      if (plan.mode != GeneratePlan::Mode::SelectedIf &&
          plan.mode != GeneratePlan::Mode::SelectedCase)
        return;
      node.planned = true;
      node.plannedBranch = plan.branch;
      if (plan.branch >= node.branches.size())
        return; // no selected branch: emits nothing
      inferScope(context.module, node, node.branches[plan.branch].scope, plan,
                 /* iteration */ 0, /* value */ 0, WidthExpr::unknown(),
                 parentSubst, /* bindGenvar */ false, parentScope, parentParams,
                 parentConstantParams, context, out, constructOrder,
                 constructEnd);
      return;
    }
  }
}

const ExpressionSyntax& stripParens(const ExpressionSyntax& expr) {
  const ExpressionSyntax* current = &expr;
  while (current->kind == SyntaxKind::ParenthesizedExpression)
    current = current->as<ParenthesizedExpressionSyntax>().expression;
  return *current;
}

bool isGenvarIdentifier(const ExpressionSyntax& expr, std::string_view genvar) {
  const ExpressionSyntax& stripped = stripParens(expr);
  return stripped.kind == SyntaxKind::IdentifierName &&
         stripped.as<IdentifierNameSyntax>().identifier.valueText() == genvar;
}

enum class CompareOp { Lt, Le, Gt, Ge, Ne, Eq };

std::optional<CompareOp> compareOp(SyntaxKind kind) {
  switch (kind) {
    case SyntaxKind::LessThanExpression:
      return CompareOp::Lt;
    case SyntaxKind::LessThanEqualExpression:
      return CompareOp::Le;
    case SyntaxKind::GreaterThanExpression:
      return CompareOp::Gt;
    case SyntaxKind::GreaterThanEqualExpression:
      return CompareOp::Ge;
    case SyntaxKind::EqualityExpression:
      return CompareOp::Eq;
    case SyntaxKind::InequalityExpression:
      return CompareOp::Ne;
    default:
      return std::nullopt;
  }
}

CompareOp flip(CompareOp op) {
  switch (op) {
    case CompareOp::Lt:
      return CompareOp::Gt;
    case CompareOp::Le:
      return CompareOp::Ge;
    case CompareOp::Gt:
      return CompareOp::Lt;
    case CompareOp::Ge:
      return CompareOp::Le;
    case CompareOp::Ne:
    case CompareOp::Eq:
      return op;
  }
  return op;
}

bool compare(__int128 value, CompareOp op, __int128 bound) {
  switch (op) {
    case CompareOp::Lt:
      return value < bound;
    case CompareOp::Le:
      return value <= bound;
    case CompareOp::Gt:
      return value > bound;
    case CompareOp::Ge:
      return value >= bound;
    case CompareOp::Ne:
      return value != bound;
    case CompareOp::Eq:
      return value == bound;
  }
  return false;
}

/// Parsed loop condition of a constant generate loop. The genvar is always the
/// left operand; a `bound op genvar` form is normalized by flipping the
/// operator.
struct LoopCondition {
  enum class Kind { Compare, AlwaysTrue, AlwaysFalse };
  Kind kind = Kind::AlwaysFalse;
  CompareOp op = CompareOp::Lt;
  int64_t bound = 0;

  bool matches(__int128 value) const {
    switch (kind) {
      case Kind::Compare:
        return compare(value, op, bound);
      case Kind::AlwaysTrue:
        return true;
      case Kind::AlwaysFalse:
        return false;
    }
    return false;
  }
};

enum class DeltaStatus { Ok, Symbolic, Unresolved };

} // namespace

GenerateSubst::GenerateSubst(const GenerateSubst* parent, std::string genvar,
                             std::optional<int64_t> value) {
  auto link = std::make_shared<Link>();
  if (parent && parent->link_)
    link->parent = parent->link_;
  link->genvar = std::move(genvar);
  link->value = value;
  link_ = std::move(link);
}

std::string GenerateSubst::mapIdentifier(std::string_view name) const {
  std::string result(name);
  for (const Link* link = link_.get(); link; link = link->parent.get()) {
    if (!link->value)
      continue;
    result = substituteName(result, link->genvar, *link->value);
  }
  return result;
}

std::string GenerateSubst::mapNetName(std::string_view name) const {
  // Net identity uses exactly the token rules of identifiers; A3 applies the
  // same mapping while printing the synthesized members.
  return mapIdentifier(name);
}

bool GenerateSubst::owns(std::string_view name) const {
  for (const Link* link = link_.get(); link; link = link->parent.get()) {
    if (isConstantName(name, link->genvar))
      return true;
  }
  return false;
}

bool GenerateSubst::declares(std::string_view genvar) const {
  for (const Link* link = link_.get(); link; link = link->parent.get()) {
    if (link->genvar == genvar)
      return true;
  }
  return false;
}

std::string GenerateSubst::genvar() const {
  return link_ ? link_->genvar : std::string();
}

std::optional<int64_t> GenerateSubst::value() const {
  return link_ ? link_->value : std::nullopt;
}

GeneratePlan planGenerateImpl(const GenerateNodeIR& node, const Scope& scope,
                              std::vector<Diagnostic>& diagnostics,
                              const ParamEnv* foldedParams) {
  GeneratePlan plan;
  if (node.kind == GenerateKind::If || node.kind == GenerateKind::Case) {
    // Constant conditions select exactly one branch; a parameter-dependent
    // condition is a symbolic construct handled by task C.
    plan.mode = node.kind == GenerateKind::If ? GeneratePlan::Mode::SymIf
                                              : GeneratePlan::Mode::SymCase;
    if (!node.condition) {
      reportUnresolvedBound(node, nullptr,
                            node.kind == GenerateKind::If ? "if condition"
                                                          : "case selector",
                            diagnostics);
      return plan;
    }
    // Keep a bare overridable parameter symbolic so the construct still emits
    // with both branches; only fall back to the folded module defaults when
    // the symbolic evaluation cannot produce a value (for example
    // `PARAM == 1` or a localparam derived from a parameter default).
    PlanLookup symbolicLookup(scope);
    Scope symbolicEvaluator(&scope);
    symbolicEvaluator.setWidthLookup(&symbolicLookup);
    PlanLookup foldedLookup(scope, foldedParams);
    Scope foldedEvaluator(&scope);
    foldedEvaluator.setWidthLookup(&foldedLookup);
    auto evaluate = [&](const ExpressionSyntax& expr) {
      WidthExpr value = evalConstant(expr, symbolicEvaluator);
      if (value.isUnknown() && foldedParams) {
        WidthExpr folded = evalConstant(expr, foldedEvaluator);
        if (!folded.isUnknown())
          value = std::move(folded);
      }
      return value;
    };
    const WidthExpr condition = evaluate(*node.condition);
    if (condition.isUnknown()) {
      reportUnresolvedBound(node, node.condition,
                            node.kind == GenerateKind::If ? "if condition"
                                                          : "case selector",
                            diagnostics, &condition);
      return plan;
    }
    if (!condition.isConstant()) {
      plan.symbolic = true;
      return plan;
    }

    if (node.kind == GenerateKind::If) {
      plan.mode = GeneratePlan::Mode::SelectedIf;
      if (condition.value != 0)
        plan.branch = 0;
      else
        plan.branch = node.branches.size() > 1 ? 1 : node.branches.size();
      return plan;
    }

    plan.mode = GeneratePlan::Mode::SelectedCase;
    size_t defaultBranch = node.branches.size();
    for (size_t index = 0; index < node.branches.size(); ++index) {
      const CaseItemSyntax* item = node.branches[index].item;
      if (!item)
        continue;
      if (item->kind == SyntaxKind::DefaultCaseItem) {
        if (defaultBranch == node.branches.size())
          defaultBranch = index;
        continue;
      }
      if (item->kind != SyntaxKind::StandardCaseItem)
        return plan; // pattern/matches forms stay symbolic for now
      bool matched = false;
      for (const auto* expr :
           item->as<StandardCaseItemSyntax>().expressions) {
        if (!expr)
          continue;
        const WidthExpr value = evaluate(*expr);
        if (value.isConstant()) {
          if (value.value == condition.value) {
            matched = true;
            break;
          }
        }
        else if (value.isUnknown()) {
          reportUnresolvedBound(node, expr, "case item", diagnostics, &value);
          return plan;
        }
        else {
          plan.symbolic = true;
          return plan;
        }
      }
      if (matched) {
        plan.branch = index;
        return plan;
      }
    }
    if (defaultBranch != node.branches.size()) {
      plan.branch = defaultBranch;
      return plan;
    }
    plan.branch = node.branches.size();
    diagnostics.push_back(Diagnostic::error(
        "mhdl::infer.generate-case-no-match",
        "constant case generate has no matching item and no default branch",
        node.syntax ? node.syntax->getFirstToken().location()
                    : slang::SourceLocation()));
    return plan;
  }
  if (node.kind != GenerateKind::Loop) {
    // Regions are not planned; they only group unconditional members.
    plan.mode = GeneratePlan::Mode::SymIf;
    return plan;
  }

  plan.mode = GeneratePlan::Mode::ConstLoop;
  if (!node.initExpr || !node.stopExpr || !node.stepExpr) {
    const ExpressionSyntax* missing = !node.initExpr   ? node.initExpr
                                      : !node.stopExpr ? node.stopExpr
                                                       : node.stepExpr;
    reportUnresolvedBound(node, missing, "loop header", diagnostics);
    plan.mode = GeneratePlan::Mode::SymLoop;
    return plan;
  }

  PlanLookup lookup(scope, foldedParams);
  Scope evaluator(&scope);
  evaluator.setWidthLookup(&lookup);
  auto evaluate = [&](const ExpressionSyntax& expr) {
    return evalConstant(expr, evaluator);
  };

  auto fail = [&](const ExpressionSyntax* expr, std::string_view what,
                  const WidthExpr* evaluated = nullptr) {
    reportUnresolvedBound(node, expr, what, diagnostics, evaluated);
    plan.mode = GeneratePlan::Mode::SymLoop;
    plan.values.clear();
  };
  auto symbolic = [&]() {
    plan.mode = GeneratePlan::Mode::SymLoop;
    plan.values.clear();
    plan.symbolic = true;
  };

  // Start value.
  const WidthExpr init = evaluate(*node.initExpr);
  if (!init.isConstant()) {
    if (init.isUnknown())
      fail(node.initExpr, "start value", &init);
    else
      symbolic();
    return plan;
  }

  // Loop condition. slang stores the whole middle clause (`k < N`) as the stop
  // expression, not just the bound.
  LoopCondition condition;
  const ExpressionSyntax& conditionExpr = stripParens(*node.stopExpr);
  if (BinaryExpressionSyntax::isKind(conditionExpr.kind)) {
    auto& binary = conditionExpr.as<BinaryExpressionSyntax>();
    const std::optional<CompareOp> op = compareOp(conditionExpr.kind);
    if (op) {
      const bool leftGenvar = isGenvarIdentifier(*binary.left, node.genvarName);
      const bool rightGenvar = isGenvarIdentifier(*binary.right, node.genvarName);
      if (leftGenvar || rightGenvar) {
        const ExpressionSyntax& boundExpr =
            leftGenvar ? *binary.right : *binary.left;
        const WidthExpr bound = evaluate(boundExpr);
        if (bound.isConstant()) {
          condition.kind = LoopCondition::Kind::Compare;
          condition.op = leftGenvar ? *op : flip(*op);
          condition.bound = bound.value;
        }
        else if (bound.isUnknown()) {
          fail(&boundExpr, "stop condition", &bound);
          return plan;
        }
        else {
          symbolic();
          return plan;
        }
      }
      else {
        // No genvar on either side: fold the comparison itself.
        const WidthExpr left = evaluate(*binary.left);
        const WidthExpr right = evaluate(*binary.right);
        if (left.isConstant() && right.isConstant()) {
          condition.kind = compare(left.value, *op, right.value)
                               ? LoopCondition::Kind::AlwaysTrue
                               : LoopCondition::Kind::AlwaysFalse;
        }
        else if (left.isUnknown() || right.isUnknown()) {
          fail(&conditionExpr, "stop condition");
          return plan;
        }
        else {
          symbolic();
          return plan;
        }
      }
    }
    else {
      const WidthExpr value = evaluate(conditionExpr);
      if (value.isConstant()) {
        condition.kind = value.value != 0 ? LoopCondition::Kind::AlwaysTrue
                                          : LoopCondition::Kind::AlwaysFalse;
      }
      else if (value.isUnknown()) {
        fail(&conditionExpr, "stop condition", &value);
        return plan;
      }
      else {
        symbolic();
        return plan;
      }
    }
  }
  else {
    const WidthExpr value = evaluate(conditionExpr);
    if (value.isConstant()) {
      condition.kind = value.value != 0 ? LoopCondition::Kind::AlwaysTrue
                                        : LoopCondition::Kind::AlwaysFalse;
    }
    else if (value.isUnknown()) {
      fail(&conditionExpr, "stop condition", &value);
      return plan;
    }
    else {
      symbolic();
      return plan;
    }
  }

  // Step expression: `k++`, `k--`, `k += c`, `k -= c`, `k = k + c`, `k = k - c`.
  int64_t stride = 0;
  std::optional<WidthExpr> stepEvaluated;
  auto parseDelta = [&](const ExpressionSyntax& raw) -> DeltaStatus {
    const ExpressionSyntax& expr = stripParens(raw);
    if (expr.kind == SyntaxKind::AddExpression ||
        expr.kind == SyntaxKind::SubtractExpression) {
      auto& binary = expr.as<BinaryExpressionSyntax>();
      const bool leftGenvar = isGenvarIdentifier(*binary.left, node.genvarName);
      const bool rightGenvar = isGenvarIdentifier(*binary.right, node.genvarName);
      const ExpressionSyntax* amountExpr = nullptr;
      int sign = 0;
      if (leftGenvar) {
        amountExpr = binary.right;
        sign = expr.kind == SyntaxKind::AddExpression ? 1 : -1;
      }
      else if (rightGenvar) {
        if (expr.kind != SyntaxKind::AddExpression)
          return DeltaStatus::Unresolved;
        amountExpr = binary.left;
        sign = 1;
      }
      if (amountExpr) {
        const WidthExpr amount = evaluate(*amountExpr);
        if (amount.isConstant()) {
          stride = sign * amount.value;
          return DeltaStatus::Ok;
        }
        stepEvaluated = amount;
        return amount.isUnknown() ? DeltaStatus::Unresolved
                                  : DeltaStatus::Symbolic;
      }
    }
    // A constant or unrelated expression does not step the genvar.
    return DeltaStatus::Unresolved;
  };

  DeltaStatus stepStatus = DeltaStatus::Unresolved;
  const ExpressionSyntax& stepExpr = stripParens(*node.stepExpr);
  switch (stepExpr.kind) {
    case SyntaxKind::PostincrementExpression:
    case SyntaxKind::PostdecrementExpression: {
      auto& postfix = stepExpr.as<PostfixUnaryExpressionSyntax>();
      if (!isGenvarIdentifier(*postfix.operand, node.genvarName)) {
        stepStatus = DeltaStatus::Unresolved;
        break;
      }
      stride = stepExpr.kind == SyntaxKind::PostincrementExpression ? 1 : -1;
      stepStatus = DeltaStatus::Ok;
      break;
    }
    case SyntaxKind::UnaryPreincrementExpression:
    case SyntaxKind::UnaryPredecrementExpression: {
      auto& prefix = stepExpr.as<PrefixUnaryExpressionSyntax>();
      if (!isGenvarIdentifier(*prefix.operand, node.genvarName)) {
        stepStatus = DeltaStatus::Unresolved;
        break;
      }
      stride =
          stepExpr.kind == SyntaxKind::UnaryPreincrementExpression ? 1 : -1;
      stepStatus = DeltaStatus::Ok;
      break;
    }
    case SyntaxKind::AddAssignmentExpression:
    case SyntaxKind::SubtractAssignmentExpression: {
      auto& binary = stepExpr.as<BinaryExpressionSyntax>();
      if (!isGenvarIdentifier(*binary.left, node.genvarName)) {
        stepStatus = DeltaStatus::Unresolved;
        break;
      }
      const WidthExpr amount = evaluate(*binary.right);
      if (amount.isConstant()) {
        stride = stepExpr.kind == SyntaxKind::AddAssignmentExpression
                     ? amount.value
                     : -amount.value;
        stepStatus = DeltaStatus::Ok;
      }
      else {
        stepEvaluated = amount;
        stepStatus =
            amount.isUnknown() ? DeltaStatus::Unresolved : DeltaStatus::Symbolic;
      }
      break;
    }
    case SyntaxKind::AssignmentExpression: {
      auto& binary = stepExpr.as<BinaryExpressionSyntax>();
      if (!isGenvarIdentifier(*binary.left, node.genvarName)) {
        stepStatus = DeltaStatus::Unresolved;
        break;
      }
      stepStatus = parseDelta(*binary.right);
      break;
    }
    default:
      stepStatus = DeltaStatus::Unresolved;
      break;
  }
  if (stepStatus == DeltaStatus::Symbolic) {
    symbolic();
    return plan;
  }
  if (stepStatus != DeltaStatus::Ok) {
    fail(node.stepExpr, "step",
         stepEvaluated ? &*stepEvaluated : nullptr);
    return plan;
  }
  if (stride == 0) {
    const WidthExpr zeroStep = WidthExpr::constant(stride);
    fail(node.stepExpr, "step", &zeroStep);
    return plan;
  }

  __int128 value = init.value;
  const __int128 stepValue = stride;
  while (condition.matches(value)) {
    if (plan.values.size() >= kMaxGenerateIterations) {
      diagnostics.push_back(Diagnostic::error(
          "mhdl::infer.generate-too-many-iterations",
          "generate loop genvar '" + node.genvarName + "' expands to more than " +
              std::to_string(kMaxGenerateIterations) +
              " iterations; raise every bound or split the loop",
          node.syntax ? node.syntax->getFirstToken().location()
                      : slang::SourceLocation()));
      plan.values.clear();
      plan.mode = GeneratePlan::Mode::SymLoop;
      return plan;
    }
    plan.values.push_back(static_cast<int64_t>(value));
    value += stepValue;
  }
  return plan;
}

GeneratePlan planGenerate(const GenerateNodeIR& node, const Scope& scope,
                          std::vector<Diagnostic>& diagnostics,
                          const ParamEnv* foldedParams) {
  return planGenerateImpl(node, scope, diagnostics, foldedParams);
}

namespace {

/// Driver counts of one generate subtree, keyed by the source net name.
///
/// A pure SystemVerilog generate tree is printed verbatim and never enters the
/// inference net graph, so repeated drivers of the same outer net inside a
/// `for` loop would escape the module-level multi-driver lint. This pass walks
/// those trees directly: unconditional members sum, if/case branches take the
/// per-branch maximum (they are mutually exclusive), and loops multiply by
/// their constant iteration count.
struct PassThroughDriverCount {
  size_t count = 0;
  slang::SourceLocation location;
};

using PassThroughDriverMap = std::map<std::string, PassThroughDriverCount>;

void addPassThroughDriver(PassThroughDriverMap& drivers, std::string_view name,
                          slang::SourceLocation location, size_t count = 1) {
  if (name.empty())
    return;
  auto [it, inserted] = drivers.try_emplace(std::string(name));
  if (inserted || it->second.count == 0)
    it->second.location = location;
  it->second.count += count;
}

void sumPassThroughDrivers(PassThroughDriverMap& destination,
                           const PassThroughDriverMap& source,
                           size_t multiplier = 1) {
  for (const auto& [name, info] : source)
    addPassThroughDriver(destination, name, info.location,
                         info.count * multiplier);
}

void maxPassThroughDrivers(PassThroughDriverMap& destination,
                           const PassThroughDriverMap& source) {
  for (const auto& [name, info] : source) {
    auto [it, inserted] = destination.try_emplace(name);
    if (inserted || info.count > it->second.count) {
      it->second.count = info.count;
      it->second.location = info.location;
    }
  }
}

bool isAssignTargetKind(SyntaxKind kind) {
  switch (kind) {
    case SyntaxKind::AssignmentExpression:
    case SyntaxKind::NonblockingAssignmentExpression:
    case SyntaxKind::AddAssignmentExpression:
    case SyntaxKind::SubtractAssignmentExpression:
    case SyntaxKind::MultiplyAssignmentExpression:
    case SyntaxKind::DivideAssignmentExpression:
    case SyntaxKind::ModAssignmentExpression:
    case SyntaxKind::AndAssignmentExpression:
    case SyntaxKind::OrAssignmentExpression:
    case SyntaxKind::XorAssignmentExpression:
    case SyntaxKind::LogicalLeftShiftAssignmentExpression:
    case SyntaxKind::LogicalRightShiftAssignmentExpression:
    case SyntaxKind::ArithmeticLeftShiftAssignmentExpression:
    case SyntaxKind::ArithmeticRightShiftAssignmentExpression:
      return true;
    default:
      return false;
  }
}

void collectProceduralTargets(
    const SyntaxNode& node,
    std::vector<std::pair<std::string, slang::SourceLocation>>& targets) {
  if (isAssignTargetKind(node.kind)) {
    auto& binary = node.as<BinaryExpressionSyntax>();
    if (binary.left) {
      const ExpressionSyntax& lhs = stripParens(*binary.left);
      if (lhs.kind == SyntaxKind::IdentifierName) {
        const auto& identifier =
            lhs.as<IdentifierNameSyntax>().identifier;
        targets.emplace_back(std::string(identifier.valueText()),
                             identifier.location());
      }
    }
  }
  for (uint32_t index = 0; index < node.getChildCount(); ++index) {
    if (const SyntaxNode* child = node.childNode(index))
      collectProceduralTargets(*child, targets);
  }
}

void collectPassThroughScopeLocals(const GenerateScopeIR& scope,
                                   std::set<std::string>& locals);

void collectPassThroughNodeLocals(const GenerateNodeIR& node,
                                  std::set<std::string>& locals) {
  for (const auto& branch : node.branches)
    collectPassThroughScopeLocals(branch.scope, locals);
}

void collectPassThroughScopeLocals(const GenerateScopeIR& scope,
                                   std::set<std::string>& locals) {
  // Pure scopes are not populated into inference lists; read the declaration
  // names from the CST members directly.
  for (const auto& member : scope.members) {
    if (member.syntax) {
      if (member.syntax->kind == SyntaxKind::DataDeclaration) {
        for (const auto* declarator :
             member.syntax->as<DataDeclarationSyntax>().declarators) {
          if (declarator && !declarator->name.isMissing())
            locals.insert(std::string(declarator->name.valueText()));
        }
      }
      else if (member.syntax->kind == SyntaxKind::NetDeclaration) {
        for (const auto* declarator :
             member.syntax->as<NetDeclarationSyntax>().declarators) {
          if (declarator && !declarator->name.isMissing())
            locals.insert(std::string(declarator->name.valueText()));
        }
      }
    }
    if (member.node)
      collectPassThroughNodeLocals(*member.node, locals);
  }
  for (const auto& decl : scope.decls) {
    if (!decl.name.empty())
      locals.insert(decl.name);
  }
}

PassThroughDriverMap analyzePassThroughNode(const GenerateNodeIR& node,
                                            const Scope& moduleScope,
                                            std::vector<Diagnostic>& scratch,
                                            const ParamEnv* foldedParams);

/// Drops names declared inside @a scope (recursively) from @a drivers.
///
/// A declaration inside a generate branch is storage of that branch, not one
/// shared outer net: it must neither warn as a repeated driver nor count
/// toward an outer net that happens to share its name. @a genvar names the
/// loop identifier of @a scope, which is a parameter, never a net.
void dropPassThroughLocals(PassThroughDriverMap& drivers,
                           const GenerateScopeIR& scope,
                           std::string_view genvar = {}) {
  std::set<std::string> locals;
  collectPassThroughScopeLocals(scope, locals);
  if (!genvar.empty())
    locals.insert(std::string(genvar));
  for (auto it = drivers.begin(); it != drivers.end();) {
    if (locals.contains(it->first))
      it = drivers.erase(it);
    else
      ++it;
  }
}

PassThroughDriverMap analyzePassThroughScope(const GenerateScopeIR& scope,
                                             const Scope& moduleScope,
                                             std::vector<Diagnostic>& scratch,
                                             const ParamEnv* foldedParams) {
  PassThroughDriverMap drivers;
  for (const auto& member : scope.members) {
    if (member.syntax) {
      switch (member.syntax->kind) {
        case SyntaxKind::ContinuousAssign: {
          for (const auto* assignment :
               member.syntax->as<ContinuousAssignSyntax>().assignments) {
            if (!assignment)
              continue;
            const ExpressionSyntax& expression = stripParens(*assignment);
            if (expression.kind != SyntaxKind::AssignmentExpression)
              continue;
            const auto& binary = expression.as<BinaryExpressionSyntax>();
            if (!binary.left)
              continue;
            const ExpressionSyntax& lhs = stripParens(*binary.left);
            if (lhs.kind == SyntaxKind::IdentifierName) {
              const auto& identifier =
                  lhs.as<IdentifierNameSyntax>().identifier;
              addPassThroughDriver(drivers, identifier.valueText(),
                                   identifier.location());
            }
          }
          break;
        }
        case SyntaxKind::AlwaysBlock:
        case SyntaxKind::AlwaysCombBlock:
        case SyntaxKind::AlwaysFFBlock:
        case SyntaxKind::AlwaysLatchBlock:
        case SyntaxKind::InitialBlock:
        case SyntaxKind::FinalBlock: {
          auto& procedural =
              member.syntax->as<ProceduralBlockSyntax>();
          std::vector<std::pair<std::string, slang::SourceLocation>> targets;
          if (procedural.statement)
            collectProceduralTargets(*procedural.statement, targets);
          // One procedural block is one driver site per net, regardless of how
          // many paths inside it assign the same net.
          std::set<std::string> seen;
          for (const auto& [name, location] : targets) {
            if (seen.insert(name).second)
              addPassThroughDriver(drivers, name, location);
          }
          break;
        }
        default:
          break;
      }
    }
    if (member.node)
      sumPassThroughDrivers(
          drivers,
          analyzePassThroughNode(*member.node, moduleScope, scratch,
                                 foldedParams));
  }
  return drivers;
}

PassThroughDriverMap analyzePassThroughNode(const GenerateNodeIR& node,
                                            const Scope& moduleScope,
                                            std::vector<Diagnostic>& scratch,
                                            const ParamEnv* foldedParams) {
  PassThroughDriverMap drivers;
  switch (node.kind) {
    case GenerateKind::Region:
      for (const auto& branch : node.branches) {
        PassThroughDriverMap branchDrivers = analyzePassThroughScope(
            branch.scope, moduleScope, scratch, foldedParams);
        dropPassThroughLocals(branchDrivers, branch.scope);
        sumPassThroughDrivers(drivers, branchDrivers);
      }
      return drivers;
    case GenerateKind::Loop: {
      // A symbolic or unresolved bound cannot state an iteration count; stay
      // silent instead of guessing, matching the inferred-loop policy.
      const GeneratePlan plan =
          planGenerate(node, moduleScope, scratch);
      if (plan.mode != GeneratePlan::Mode::ConstLoop || plan.symbolic ||
          plan.values.empty() || node.branches.empty())
        return drivers;
      PassThroughDriverMap body = analyzePassThroughScope(
          node.branches.front().scope, moduleScope, scratch, foldedParams);
      dropPassThroughLocals(body, node.branches.front().scope, node.genvarName);
      sumPassThroughDrivers(drivers, body, plan.values.size());
      return drivers;
    }
    case GenerateKind::If:
    case GenerateKind::Case: {
      GeneratePlan plan =
          planGenerate(node, moduleScope, scratch, foldedParams);
      if (plan.mode == GeneratePlan::Mode::SelectedIf ||
          plan.mode == GeneratePlan::Mode::SelectedCase) {
        if (plan.branch < node.branches.size()) {
          PassThroughDriverMap branchDrivers = analyzePassThroughScope(
              node.branches[plan.branch].scope, moduleScope, scratch,
              foldedParams);
          dropPassThroughLocals(branchDrivers, node.branches[plan.branch].scope);
          return branchDrivers;
        }
        return drivers;
      }
      if (!plan.symbolic)
        return drivers;
      // Symbolic branches are mutually exclusive: the driver count of one
      // execution is the maximum over branches.
      for (const auto& branch : node.branches) {
        PassThroughDriverMap branchDrivers = analyzePassThroughScope(
            branch.scope, moduleScope, scratch, foldedParams);
        dropPassThroughLocals(branchDrivers, branch.scope);
        maxPassThroughDrivers(drivers, branchDrivers);
      }
      return drivers;
    }
  }
  return drivers;
}

/// Driver count of @a name in @a drivers, or zero when the map has none.
size_t passThroughDriverCount(const PassThroughDriverMap& drivers,
                              std::string_view name) {
  const auto it = drivers.find(std::string(name));
  return it == drivers.end() ? 0 : it->second.count;
}

/// Net graph and procedural driver sites of one pure generate subtree, before
/// the merge into the module graph.
struct PassThroughGraph {
  NetGraph graph;
  std::set<const void*> proceduralSites;
};

const void* passThroughDriverSite(const NetGraph::Node& node, size_t index) {
  return index < node.driverSites.size() ? node.driverSites[index] : nullptr;
}

void copyPassThroughDrivers(NetGraph& destination, std::string_view name,
                            const NetGraph::Node& node) {
  for (size_t index = 0; index < node.drivers.size(); ++index) {
    destination.addDriver(
        name, node.drivers[index], passThroughDriverSite(node, index),
        index < node.driverBits.size() ? node.driverBits[index]
                                       : std::vector<BitInterval>{});
  }
}

/// Appends one branch graph keeping every driver site: the members of one
/// branch execute together, so their drivers add up.
void appendPassThroughGraph(PassThroughGraph& destination,
                            const PassThroughGraph& source) {
  for (const auto& [name, node] : source.graph.nodes()) {
    copyPassThroughDrivers(destination.graph, name, node);
    for (const auto& sink : node.sinks)
      destination.graph.addSink(name, sink);
  }
  destination.proceduralSites.insert(source.proceduralSites.begin(),
                                     source.proceduralSites.end());
}

/// Appends one branch of a pure if/case to @a destination.
///
/// Sibling branches are mutually exclusive, so the k-th driver site of a net in
/// every branch shares one canonical site: the direction lint then takes the
/// per-branch maximum instead of summing branches. @a canonical holds the site
/// slots of the sibling group.
void appendPassThroughBranch(
    PassThroughGraph& destination, const PassThroughGraph& branch,
    std::map<std::string, std::vector<const void*>>& canonical) {
  for (const auto& [name, node] : branch.graph.nodes()) {
    std::vector<const void*> ordered;
    std::map<const void*, size_t> ordinalOf;
    for (size_t index = 0; index < node.drivers.size(); ++index) {
      const void* site = passThroughDriverSite(node, index);
      if (ordinalOf.emplace(site, ordered.size()).second)
        ordered.push_back(site);
    }
    for (size_t index = 0; index < node.drivers.size(); ++index) {
      const void* site = passThroughDriverSite(node, index);
      const size_t ordinal = ordinalOf[site];
      auto& slots = canonical[name];
      if (ordinal >= slots.size())
        slots.push_back(site);
      destination.graph.addDriver(
          name, node.drivers[index], slots[ordinal],
          index < node.driverBits.size() ? node.driverBits[index]
                                         : std::vector<BitInterval>{});
    }
    for (const auto& sink : node.sinks)
      destination.graph.addSink(name, sink);
  }
  destination.proceduralSites.insert(branch.proceduralSites.begin(),
                                     branch.proceduralSites.end());
}

void inferPassThroughScope(GenerateNodeIR& node, GenerateScopeIR& branch,
                           const GenerateSubst& subst,
                           const WidthExpr& genvarValue, bool bindGenvar,
                           const GeneratePlan& plan, const Scope& parentScope,
                           const ParamEnv& parentParams,
                           const ParamEnv& parentConstantParams,
                           GenerateInferenceContext& context,
                           PassThroughGraph& out);

/// Walks one pure generate node and appends its outer names to @a out.
///
/// Every branch is walked regardless of its condition; nothing is planned, so
/// lowering keeps printing the construct verbatim.
void walkPassThroughNode(GenerateNodeIR& node, const GenerateSubst& parentSubst,
                         const Scope& parentScope, const ParamEnv& parentParams,
                         const ParamEnv& parentConstantParams,
                         GenerateInferenceContext& context,
                         PassThroughGraph& out) {
  std::vector<Diagnostic> scratch;
  switch (node.kind) {
    case GenerateKind::Region:
      for (GenerateBranchIR& branch : node.branches) {
        const GeneratePlan plan;
        PassThroughGraph branchGraph;
        inferPassThroughScope(node, branch.scope, parentSubst,
                              WidthExpr::unknown(), /* bindGenvar */ false, plan,
                              parentScope, parentParams, parentConstantParams,
                              context, branchGraph);
        appendPassThroughGraph(out, branchGraph);
      }
      return;
    case GenerateKind::Loop: {
      if (node.branches.empty())
        return;
      // Scratch diagnostics only: a pure construct never reports the planning
      // errors of an active generate (unresolved bounds, no matching case).
      const GeneratePlan plan =
          planGenerateImpl(node, parentScope, scratch, nullptr);
      const GeneratePlan folded =
          planGenerateImpl(node, parentScope, scratch, &context.constantParams);
      const bool constant = folded.mode == GeneratePlan::Mode::ConstLoop &&
                            !folded.symbolic && !folded.values.empty();
      const size_t savedRepeats = context.loopRepeats;
      const bool savedExact = context.loopRepeatsExact;
      if (constant) {
        const size_t count = folded.values.size();
        context.loopRepeats =
            context.loopRepeats > std::numeric_limits<size_t>::max() / count
                ? std::numeric_limits<size_t>::max()
                : context.loopRepeats * count;
      }
      else if (folded.mode != GeneratePlan::Mode::ConstLoop || folded.symbolic) {
        context.loopRepeatsExact = false;
      }
      // A zero-trip loop keeps the enclosing repetition count: its body is
      // still emitted and name-resolved, but no iteration repeats it.
      const GenerateSubst subst(&parentSubst, node.genvarName, std::nullopt);
      PassThroughGraph branchGraph;
      inferPassThroughScope(node, node.branches.front().scope, subst,
                            WidthExpr::symbol(node.genvarName),
                            /* bindGenvar */ true, plan, parentScope,
                            parentParams, parentConstantParams, context,
                            branchGraph);
      appendPassThroughGraph(out, branchGraph);
      context.loopRepeats = savedRepeats;
      context.loopRepeatsExact = savedExact;
      return;
    }
    case GenerateKind::If:
    case GenerateKind::Case: {
      if (node.branches.empty())
        return;
      const GeneratePlan plan =
          planGenerateImpl(node, parentScope, scratch, nullptr);
      std::map<std::string, std::vector<const void*>> canonical;
      for (size_t index = 0; index < node.branches.size(); ++index) {
        GeneratePlan branchPlan = plan;
        branchPlan.branch = index;
        PassThroughGraph branchGraph;
        inferPassThroughScope(node, node.branches[index].scope, parentSubst,
                              WidthExpr::unknown(), /* bindGenvar */ false,
                              branchPlan, parentScope, parentParams,
                              parentConstantParams, context, branchGraph);
        appendPassThroughBranch(out, branchGraph, canonical);
      }
      return;
    }
  }
}

/// Infers one branch of a pure generate construct.
///
/// Mirrors the scope, width and net-graph parts of `inferScope` without any
/// planning, instance promotion, FSM or lowering state: the branch scope and
/// width tables stay alive in @a context until the module width fixed point,
/// and outer names (everything not declared in this branch) are appended to
/// @a out.
void inferPassThroughScope(GenerateNodeIR& node, GenerateScopeIR& branch,
                           const GenerateSubst& subst,
                           const WidthExpr& genvarValue, bool bindGenvar,
                           const GeneratePlan& plan, const Scope& parentScope,
                           const ParamEnv& parentParams,
                           const ParamEnv& parentConstantParams,
                           GenerateInferenceContext& context,
                           PassThroughGraph& out) {
  // Pure scopes are never populated by buildModuleIR's active-scope walk.
  populateGenerateScope(branch, context.db, &context.moduleScope);

  auto holder = std::make_unique<GenerateIterationScope>();
  GenerateIterationScope* state = holder.get();
  // The branch environment survives the call: generated constraints keep a
  // pointer to the scope and evaluate their RHS in it during the module width
  // fixed point.
  context.scopes.push_back(std::move(holder));

  state->scope = Scope::createGenerateScope(parentScope);
  if (bindGenvar) {
    state->scope->addParam(node.genvarName, nullptr, nullptr);
    state->paramValues[node.genvarName] = genvarValue;
  }
  state->lookup = std::make_unique<GenerateWidthLookup>(
      state->widths, state->paramValues, parentScope.widthLookup(),
      &state->genvarEnvs);
  state->scope->setWidthLookup(state->lookup.get());

  ParamEnv localParams = parentParams;
  if (bindGenvar) {
    localParams.bind(node.genvarName, genvarValue);
    localParams.markGenvar(node.genvarName);
  }
  for (const ParamIR& param : branch.params) {
    state->scope->addParam(param.name, param.defaultValue, param.type,
                           param.local);
    WidthExpr paramValue = WidthExpr::unknown();
    if (param.defaultValue)
      paramValue = evalConstant(*param.defaultValue, *state->scope);
    state->paramValues[param.name] = paramValue;
    localParams.bind(param.name, paramValue);
  }

  ParamEnv joinParams = parentConstantParams;
  for (const auto& [name, value] : state->paramValues)
    joinParams.bind(name, value);
  if (bindGenvar)
    joinParams.markGenvar(node.genvarName);

  populateIterationGenvarEnvs(node, branch, plan, bindGenvar, parentScope,
                              context, *state);

  // Branch-local declarations are signals of this branch only; they are never
  // module declarations or ports. The filter is per branch, so a sibling's
  // implicit net of the same name is never suppressed.
  std::set<std::string> branchLocals;
  for (const DeclIR& decl : branch.decls) {
    if (decl.name.empty())
      continue;
    size_t dims = 0;
    if (decl.declarator)
      dims = decl.declarator->dimensions.size();
    else
      dims = static_cast<size_t>(std::count(
          decl.unpackedDimsText.begin(), decl.unpackedDimsText.end(), '['));
    state->scope->addSignal(decl.name, decl.type, dims);
    const WidthExpr width =
        declarationWidth(decl, *state->scope, context.diagnostics);
    state->widths.emplace(decl.name, width);
    branchLocals.insert(decl.name);
    if (hasExplicitWidth(decl))
      state->explicitWidths.insert(decl.name);
  }

  ModuleIR local;
  local.name = context.module.name;
  local.moduleScope = std::move(state->scope);
  struct ScopeRestore {
    GenerateIterationScope& state;
    ModuleIR& local;
    ~ScopeRestore() {
      if (!state.scope)
        state.scope = std::move(local.moduleScope);
    }
  } restore{*state, local};
  Scope& localScope = *local.moduleScope;
  buildIterationLocalModule(context.module, branch, localScope,
                            /* constructOrder */ 0, /* constructEnd */ 0,
                            local);

  // Interface ports inferred by earlier walks stay visible inside the branch.
  for (const auto& [name, type] : context.interfaceInstanceTypes)
    context.interfaceAccess.addInstance(name, type);
  for (const auto& [name, interfacePort] : context.inferredInterfacePorts)
    context.interfaceAccess.addPort(name, interfacePort.type,
                                    interfacePort.modport);

  const size_t constraintBegin = context.constraints.size();
  NetGraph localGraph;
  collectNetGraph(local, {}, localGraph, context.onAssignment,
                  context.onSelectChain, &context.interfaceAccess,
                  context.onInitializer);
  const size_t constraintEnd = context.constraints.size();

  solveLocalWidths(*state, context.constraints, constraintBegin, constraintEnd,
                   joinParams, context.diagnostics);
  // A local net with no width evidence keeps the legacy 1-bit default, exactly
  // like a module-level untyped nonport.
  for (auto& [name, width] : state->widths) {
    if (width.isUnknown() && !state->explicitWidths.contains(name))
      width = WidthExpr::constant(1);
  }

  for (const BlockIR& block : local.blocks) {
    if (block.syntax && proceduralBlockKind(block.kind))
      out.proceduralSites.insert(block.syntax);
  }
  for (const SubroutineIR& subroutine : local.subroutines) {
    if (subroutine.syntax)
      out.proceduralSites.insert(subroutine.syntax);
  }

  for (const auto& [name, graphNode] : localGraph.nodes()) {
    if (branchLocals.contains(name))
      continue;
    copyPassThroughDrivers(out.graph, name, graphNode);
    for (const auto& sink : graphNode.sinks)
      out.graph.addSink(name, sink);
  }

  // Nested constructs belong to the same branch environment: their names
  // compose with this genvar and their bounds may use it.
  for (const GenerateMemberIR& member : branch.members) {
    if (member.node)
      walkPassThroughNode(*member.node, subst, localScope, localParams,
                          joinParams, context, out);
  }
}

/// Merges the net graph of one pure construct into the module graph.
///
/// @a counts is the pass-through driver policy of the construct: one driver per
/// whole-net assignment and procedural block, sibling branches taking their
/// maximum, loops multiplying by their constant iteration count, and locals,
/// genvar-indexed slices and symbolic bounds staying out. The construct's own
/// distinct sites count toward that policy total; when they fall short (a
/// constant loop inferred once) synthetic driver sites top the count up, so a
/// pure loop reports `net 'x' has N drivers` like an active one. Existing
/// drivers outside the construct keep their own sites, so a net driven at
/// module level as well does not lose its driver kind.
void mergePassThroughGraph(const PassThroughGraph& graph,
                           const PassThroughDriverMap& counts,
                           GenerateInferenceContext& context) {
  for (const void* site : graph.proceduralSites) {
    if (std::find(context.proceduralSites.begin(),
                  context.proceduralSites.end(), site) ==
        context.proceduralSites.end())
      context.proceduralSites.push_back(site);
  }
  for (const auto& [name, node] : graph.graph.nodes()) {
    if (!node.drivers.empty()) {
      std::vector<const void*> sites;
      std::set<const void*> seen;
      for (size_t index = 0; index < node.drivers.size(); ++index) {
        const void* site = passThroughDriverSite(node, index);
        if (seen.insert(site).second)
          sites.push_back(site);
      }
      const size_t policy = passThroughDriverCount(counts, name);
      const NetGraph::Node* existing = context.graph.find(name);
      if (policy == 0) {
        // The construct's live part drives this net nowhere (unselected
        // constant branch, zero-trip loop): its dead drivers still give the
        // net direction/width evidence, but they must not multiply the driver
        // count. Collapse them all onto one representative site, reusing an
        // outside driver's site when there is one so the dead driver adds no
        // count at all.
        const void* representative =
            existing && !existing->drivers.empty()
                ? passThroughDriverSite(*existing, 0)
                : sites.front();
        for (size_t index = 0; index < node.drivers.size(); ++index) {
          context.graph.addDriver(
              name, node.drivers[index], representative,
              index < node.driverBits.size() ? node.driverBits[index]
                                             : std::vector<BitInterval>{});
        }
      } else {
        // An unselected constant branch must not multiply the count: sites
        // beyond the policy count collapse onto the last kept slot.
        const size_t kept = sites.size() > policy ? policy : sites.size();
        bool procedural = true;
        for (const void* site : sites)
          procedural = procedural && graph.proceduralSites.contains(site);
        std::set<const void*> outside;
        if (existing) {
          for (size_t index = 0; index < existing->drivers.size(); ++index)
            outside.insert(passThroughDriverSite(*existing, index));
        }
        std::map<const void*, const void*> slotOf;
        for (size_t index = 0; index < sites.size(); ++index)
          slotOf[sites[index]] = index < kept ? sites[index] : sites[kept - 1];
        for (size_t index = 0; index < node.drivers.size(); ++index) {
          context.graph.addDriver(
              name, node.drivers[index],
              slotOf.at(passThroughDriverSite(node, index)),
              index < node.driverBits.size() ? node.driverBits[index]
                                             : std::vector<BitInterval>{});
        }
        const size_t total = outside.size() + kept;
        const size_t target = std::max(policy, size_t{1});
        for (size_t count = total; count < target; ++count) {
          const void* synthetic = context.makeRepeatDriverSite();
          // A repeated procedural driver stays procedural: `-verilog` must keep
          // emitting `reg` for it.
          if (procedural)
            context.proceduralSites.push_back(synthetic);
          context.graph.addDriver(name, node.drivers.front(), synthetic);
        }
      }
    }
    for (const auto& sink : node.sinks)
      context.graph.addSink(name, sink);
  }
}

/// True for a `generate ... endgenerate` region whose direct members
/// buildModuleIR already flattened into the module IR.
bool isFlattenedGenerateRegion(const GenerateNodeIR& node) {
  return node.kind == GenerateKind::Region && node.syntax &&
         node.syntax->kind == SyntaxKind::GenerateRegion;
}

void inferPassThroughRoot(GenerateNodeIR& node, const GenerateSubst& subst,
                          const Scope& parentScope, const ParamEnv& parentParams,
                          const ParamEnv& parentConstantParams,
                          GenerateInferenceContext& context) {
  std::vector<Diagnostic> scratch;
  const PassThroughDriverMap counts = analyzePassThroughNode(
      node, context.moduleScope, scratch, &context.constantParams);
  PassThroughGraph graph;
  walkPassThroughNode(node, subst, parentScope, parentParams,
                      parentConstantParams, context, graph);
  mergePassThroughGraph(graph, counts, context);
}

void inferPassThroughConstruct(GenerateNodeIR& node, const Scope& parentScope,
                               const ParamEnv& parentParams,
                               const ParamEnv& parentConstantParams,
                               GenerateInferenceContext& context) {
  // Direct members of a top-level generate region were flattened into the
  // module IR and already walked; only nested constructs still need inference.
  // A region nested in another region is flattened the same way.
  if (isFlattenedGenerateRegion(node)) {
    for (GenerateBranchIR& branch : node.branches) {
      for (GenerateMemberIR& member : branch.scope.members) {
        if (!member.node)
          continue;
        if (isFlattenedGenerateRegion(*member.node))
          inferPassThroughConstruct(*member.node, parentScope, parentParams,
                                    parentConstantParams, context);
        else
          inferPassThroughRoot(*member.node, GenerateSubst(), parentScope,
                               parentParams, parentConstantParams, context);
      }
    }
    return;
  }
  inferPassThroughRoot(node, GenerateSubst(), parentScope, parentParams,
                       parentConstantParams, context);
}

} // namespace

namespace {
bool presentToken(const slang::parsing::Token& token) {
  return !token.isMissing() && !token.rawText().empty();
}
} // namespace

bool isPlainSVInstance(const slang::syntax::MetaHDLInstanceSyntax& syntax) {
  if (!presentToken(syntax.instanceName) || !presentToken(syntax.openParen) ||
      !presentToken(syntax.closeParen))
    return false;
  for (const auto* item : syntax.items) {
    if (!item)
      continue;
    switch (item->kind) {
      case slang::syntax::SyntaxKind::MetaHDLWildcardConnection:
      case slang::syntax::SyntaxKind::MetaHDLOrderedConnection:
        break;
      case slang::syntax::SyntaxKind::MetaHDLInstanceConnection: {
        const auto& connection = item->as<slang::syntax::MetaHDLInstanceConnectionSyntax>();
        if (!presentToken(connection.dot))
          return false;
        if (presentToken(connection.openParen) != presentToken(connection.closeParen))
          return false;
        break;
      }
      default:
        return false; // MetaHDLConnectionRule (prefix/suffix/regexp)
    }
  }
  return true;
}

std::vector<InferredGenerate> inferGenerateLoops(
    ModuleIR& ir, GenerateInferenceContext& context) {
  std::vector<InferredGenerate> result;
  for (const GenerateMemberIR& member : ir.body) {
    if (!member.node)
      continue;
    const auto [orderBegin, orderEnd] =
        generateConstructOrderRange(ir, *member.node);
    walkConstruct(*member.node, GenerateSubst(), *ir.moduleScope,
                  context.params, context.constantParams, context, result,
                  /* forced */ false, orderBegin, orderEnd);
  }
  return result;
}

namespace {

GenerateGap makeGap(const GenerateMemberIR& member, std::string label) {
  GenerateGap gap;
  gap.member = member.syntax;
  gap.label = std::move(label);
  return gap;
}

bool scopeLowerable(const GenerateScopeIR& scope, bool loopBody, GenerateGap& gap);

/// Checks a nested construct printed or expanded inside an enclosing scope.
bool nestedLowerable(const GenerateMemberIR& member, GenerateGap& gap) {
  const GenerateNodeIR& nested = *member.node;
  if (nested.kind == GenerateKind::Region) {
    for (const GenerateBranchIR& branch : nested.branches) {
      if (!scopeLowerable(branch.scope, /* loopBody */ false, gap))
        return false;
    }
    return true;
  }
  if (nested.kind == GenerateKind::Loop && nested.planned) {
    for (const GenerateBranchIR& branch : nested.branches) {
      if (!scopeLowerable(branch.scope, /* loopBody */ true, gap))
        return false;
    }
    return true;
  }
  if ((nested.kind == GenerateKind::If || nested.kind == GenerateKind::Case) &&
      nested.planned) {
    if (nested.symbolic || nested.plannedBranch >= nested.branches.size()) {
      if (!nested.symbolic)
        return true;
      for (const GenerateBranchIR& branch : nested.branches) {
        if (!scopeLowerable(branch.scope, /* loopBody */ true, gap))
          return false;
      }
      return true;
    }
    return scopeLowerable(nested.branches[nested.plannedBranch].scope,
                          /* loopBody */ true, gap);
  }
  // An unplanned loop or an active if/case cannot be unrolled; a pure
  // SystemVerilog construct is printed with substitution.
  if (nested.containsMetaHDL) {
    gap = makeGap(member, nested.kind == GenerateKind::Loop ? "loop"
                             : nested.kind == GenerateKind::If ? "if"
                                                               : "case");
    return false;
  }
  return true;
}

bool memberLowerable(const GenerateMemberIR& member, bool loopBody,
                     GenerateGap& gap) {
  if (member.node)
    return nestedLowerable(member, gap);
  if (!member.syntax)
    return true;
  switch (member.kind) {
    case GenerateMemberIR::Kind::Verbatim:
    case GenerateMemberIR::Kind::Parameter:
      return true;
    case GenerateMemberIR::Kind::Decl:
      switch (member.syntax->kind) {
        case SyntaxKind::PortDeclaration:
        case SyntaxKind::MetaHDLForcePortDeclaration:
          gap = makeGap(member, "port declaration");
          return false;
        case SyntaxKind::MetaHDLNonPortDeclaration:
          if (!loopBody) {
            gap = makeGap(member, "nonport");
            return false;
          }
          return true;
        case SyntaxKind::DataDeclaration:
          // A module/`moda` instance is inferred only inside a loop branch.
          if (member.containsMetaHDL && !loopBody) {
            gap = makeGap(member, "instance");
            return false;
          }
          return true;
        default:
          return true;
      }
    case GenerateMemberIR::Kind::Instance: {
      if (member.containsMetaHDL && !loopBody) {
        const bool plain =
            member.syntax && member.syntax->kind == SyntaxKind::MetaHDLInstance &&
            isPlainSVInstance(member.syntax->as<MetaHDLInstanceSyntax>());
        if (!plain) {
          gap = makeGap(member, "instance");
          return false;
        }
      }
      return true;
    }
    case GenerateMemberIR::Kind::Block:
      switch (member.syntax->kind) {
        case SyntaxKind::MetaHDLRawCode:
          gap = makeGap(member, "rawcode");
          return false;
        case SyntaxKind::MetaHDLControlStatement:
          gap = makeGap(member, "metahdl control");
          return false;
        case SyntaxKind::MetaHDLMessageStatement:
          gap = makeGap(member, "metahdl message");
          return false;
        case SyntaxKind::MetaHDLExitStatement:
          gap = makeGap(member, "metahdl exit");
          return false;
        case SyntaxKind::MetaHDLParseStatement:
          gap = makeGap(member, "metahdl parse");
          return false;
        // ff/fsm blocks are synthesized only in an inferred loop branch.
        case SyntaxKind::MetaHDLFFStatement:
          if (!loopBody) {
            gap = makeGap(member, "ff");
            return false;
          }
          return true;
        case SyntaxKind::MetaHDLFSMStatement:
          if (!loopBody) {
            gap = makeGap(member, "fsm");
            return false;
          }
          return true;
        case SyntaxKind::MetaHDLFSMNCStatement:
          if (!loopBody) {
            gap = makeGap(member, "fsm_nc");
            return false;
          }
          return true;
        default:
          return true;
      }
    case GenerateMemberIR::Kind::Subroutine:
      return true;
    case GenerateMemberIR::Kind::Nested:
      return false;
  }
  return false;
}

/// Checks every member of @a scope. An interface instance is always a gap:
/// inference does not model it inside a generate iteration.
bool scopeLowerable(const GenerateScopeIR& scope, bool loopBody, GenerateGap& gap) {
  if (scope.interfaceInstance) {
    gap.member = scope.interfaceInstance;
    gap.label = "interface instance";
    return false;
  }
  for (const GenerateMemberIR& member : scope.members) {
    if (!memberLowerable(member, loopBody, gap))
      return false;
  }
  return true;
}

bool nodeLowerable(const GenerateNodeIR& node, GenerateGap& gap) {
  switch (node.kind) {
    case GenerateKind::Loop:
      if (!node.planned) {
        gap.member = node.syntax;
        gap.label = "loop";
        return false;
      }
      break;
    case GenerateKind::Region:
      break;
    case GenerateKind::If:
    case GenerateKind::Case:
      // A pure SystemVerilog if/case is printed with substitution. An active
      // one is lowerable once inference selected a constant branch; only that
      // branch has to be valid.
      if (node.planned) {
        if (node.symbolic) {
          for (const GenerateBranchIR& branch : node.branches) {
            if (!scopeLowerable(branch.scope, /* loopBody */ true, gap))
              return false;
          }
          return true;
        }
        if (node.plannedBranch >= node.branches.size())
          return true;
        return scopeLowerable(node.branches[node.plannedBranch].scope,
                              /* loopBody */ true, gap);
      }
      if (node.containsMetaHDL) {
        gap.member = node.syntax;
        gap.label = node.kind == GenerateKind::If ? "if" : "case";
        return false;
      }
      return true;
  }
  const bool loopBody = node.kind == GenerateKind::Loop;
  for (const GenerateBranchIR& branch : node.branches) {
    if (!scopeLowerable(branch.scope, loopBody, gap))
      return false;
  }
  return true;
}

void appendGenerateUnsupported(const GenerateMemberIR& member, std::string_view label,
                               std::vector<Diagnostic>& diagnostics) {
  diagnostics.push_back(Diagnostic::error(
      "mhdl::infer.generate-unsupported",
      "MetaHDL '" + std::string(label) +
          "' is not supported inside a generate region at this location; move it "
          "outside the generate construct or rewrite it as plain SystemVerilog",
      member.syntax->getFirstToken().location()));
}

void walkGapScope(const GenerateScopeIR& scope, bool loopBody,
                  std::vector<Diagnostic>& diagnostics);

void walkGapNode(const GenerateNodeIR& node, std::vector<Diagnostic>& diagnostics) {
  if (generateNodeLowerable(node))
    return;
  switch (node.kind) {
    case GenerateKind::Region:
      for (const GenerateBranchIR& branch : node.branches)
        walkGapScope(branch.scope, /* loopBody */ false, diagnostics);
      return;
    case GenerateKind::Loop:
      for (const GenerateBranchIR& branch : node.branches)
        walkGapScope(branch.scope, /* loopBody */ true, diagnostics);
      return;
    case GenerateKind::If:
    case GenerateKind::Case:
      if (node.planned && !node.symbolic) {
        if (node.plannedBranch < node.branches.size())
          walkGapScope(node.branches[node.plannedBranch].scope,
                       /* loopBody */ true, diagnostics);
        return;
      }
      for (const GenerateBranchIR& branch : node.branches)
        walkGapScope(branch.scope, /* loopBody */ true, diagnostics);
      return;
  }
}

void walkGapScope(const GenerateScopeIR& scope, bool loopBody,
                  std::vector<Diagnostic>& diagnostics) {
  for (const GenerateMemberIR& member : scope.members) {
    if (!member.syntax)
      continue;
    if (scope.interfaceInstance == member.syntax) {
      appendGenerateUnsupported(member, "interface instance", diagnostics);
      continue;
    }
    if (member.node) {
      walkGapNode(*member.node, diagnostics);
      continue;
    }
    GenerateGap gap;
    if (!memberLowerable(member, loopBody, gap))
      appendGenerateUnsupported(member, gap.label, diagnostics);
  }
}

} // namespace

std::optional<GenerateGap> findGenerateGap(const GenerateNodeIR& node) {
  GenerateGap gap;
  if (nodeLowerable(node, gap))
    return std::nullopt;
  return gap;
}

bool generateNodeLowerable(const GenerateNodeIR& node) {
  GenerateGap gap;
  return nodeLowerable(node, gap);
}

std::vector<Diagnostic> collectGenerateGaps(const ModuleIR& ir) {
  std::vector<Diagnostic> result;
  for (const GenerateMemberIR& member : ir.body) {
    if (member.node)
      walkGapNode(*member.node, result);
  }
  return result;
}

} // namespace mhdlc::infer
