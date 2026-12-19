#include "mhdlc/infer/params.hh"

#include <algorithm>
#include <cctype>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <utility>

#include "mhdlc/infer/type_oracle.hh"
#include "slang/syntax/AllSyntax.h"
#include "slang/syntax/SyntaxTree.h"
#include "slang/text/SourceManager.h"

namespace mhdlc::infer {
namespace {

using namespace slang;
using namespace slang::syntax;

constexpr int MaxSubstituteDepth = 16;

WidthExpr unknown() { return WidthExpr::unknown(); }

/// Scope::WidthLookup view over a ParamEnv: parameters resolve, signals do not.
class ParamLookup final : public Scope::WidthLookup {
public:
  explicit ParamLookup(const ParamEnv& params,
                       const ConstantCallEvaluator& evaluator = {}) :
      params_(params), evaluator_(evaluator) {}

  const WidthExpr* findSignalWidth(std::string_view) const override { return nullptr; }
  const WidthExpr* findParamValue(std::string_view name) const override {
    return params_.find(name);
  }
  std::optional<int64_t> evaluateConstantCall(
      const ExpressionSyntax& expr) const override {
    return evaluator_ ? evaluator_(expr, params_) : std::nullopt;
  }

private:
  const ParamEnv& params_;
  const ConstantCallEvaluator& evaluator_;
};

/// Width lookup over the evolving constant environment during parameter
/// folding. Parameter lookups see @a params first and fall back to the module
/// scope; constant function calls are forwarded to the slang evaluator.
class ConstantCallLookup final : public Scope::WidthLookup {
public:
  ConstantCallLookup(const ParamEnv& params,
                      const ConstantCallEvaluator& evaluator,
                      const Scope::WidthLookup* fallback) :
      params_(params), evaluator_(evaluator), fallback_(fallback) {}

  const WidthExpr* findParamValue(std::string_view name) const override {
    if (const WidthExpr* value = params_.find(name))
      return value;
    return fallback_ ? fallback_->findParamValue(name) : nullptr;
  }

  std::optional<int64_t> evaluateConstantCall(
      const ExpressionSyntax& expr) const override {
    return evaluator_ ? evaluator_(expr, params_) : std::nullopt;
  }

  const WidthExpr* findSignalWidth(std::string_view name) const override {
    return fallback_ ? fallback_->findSignalWidth(name) : nullptr;
  }
  const std::vector<WidthExpr>* findSignalShape(
      std::string_view name) const override {
    return fallback_ ? fallback_->findSignalShape(name) : nullptr;
  }
  const IbTypeInfo* findType(std::string_view name,
                             std::string_view package) const override {
    return fallback_ ? fallback_->findType(name, package) : nullptr;
  }
  const WidthExpr* findScopedParamValue(
      std::string_view package, std::string_view name) const override {
    return fallback_ ? fallback_->findScopedParamValue(package, name) : nullptr;
  }
  const InterfaceReference* findInterfaceReference(
      std::string_view name) const override {
    return fallback_ ? fallback_->findInterfaceReference(name) : nullptr;
  }
  const IbInterfaceInfo* findInterfaceDefinition(
      std::string_view type) const override {
    return fallback_ ? fallback_->findInterfaceDefinition(type) : nullptr;
  }

private:
  const ParamEnv& params_;
  const ConstantCallEvaluator& evaluator_;
  const Scope::WidthLookup* fallback_ = nullptr;
};

WidthExpr evalExpression(const ExpressionSyntax& expr, const ParamEnv& params,
                         const ConstantCallEvaluator& evaluator = {},
                         const Scope* enclosing = nullptr) {
  Scope scope(enclosing);
  ParamLookup lookup(params, evaluator);
  scope.setWidthLookup(&lookup);
  return evalConstant(expr, scope);
}

/// Parses @a text as an SV module and returns its first module member.
///
/// The SourceManager and tree are local; callers must consume the returned
/// node inside the callback.
template<typename Callback>
bool withModule(std::string_view text, Callback&& callback) {
  std::string moduleText(text);
  auto sourceManager = std::make_shared<SourceManager>();
  auto tree = SyntaxTree::fromFileInMemory(moduleText, *sourceManager,
                                           "mhdlc_params.sv");
  if (!tree)
    return false;
  for (const auto& diagnostic : tree->diagnostics()) {
    if (diagnostic.isError())
      return false;
  }
  const SyntaxNode& root = tree->root();
  if (root.kind != SyntaxKind::CompilationUnit)
    return false;
  const auto& unit = root.as<CompilationUnitSyntax>();
  if (unit.members.empty())
    return false;
  if (unit.members[0]->kind != SyntaxKind::ModuleDeclaration)
    return false;
  callback(unit.members[0]->as<ModuleDeclarationSyntax>());
  return true;
}

/// Evaluates an expression text (`A + B`) in @a params.
WidthExpr evalText(std::string_view text, const ParamEnv& params,
                   const ConstantCallEvaluator& evaluator = {}) {
  std::string moduleText = "module __mhdlc_param;\n  localparam __mhdlc_param_value = ";
  moduleText += text;
  moduleText += ";\nendmodule\n";

  WidthExpr result = unknown();
  withModule(moduleText, [&](const ModuleDeclarationSyntax& module) {
    for (auto* member : module.members) {
      if (member->kind != SyntaxKind::ParameterDeclarationStatement)
        continue;
      const auto& parameter =
          *member->as<ParameterDeclarationStatementSyntax>().parameter;
      if (parameter.kind != SyntaxKind::ParameterDeclaration)
        continue;
      for (auto* declarator : parameter.as<ParameterDeclarationSyntax>().declarators) {
        if (!declarator || !declarator->initializer)
          continue;
        result = evalExpression(*declarator->initializer->expr, params,
                                evaluator);
        return;
      }
    }
  });
  return result;
}

/// Evaluates an IB port range (`A-1:0`) in @a params.
WidthExpr evalRangeText(std::string_view rangeText, const ParamEnv& params,
                        const ConstantCallEvaluator& evaluator = {}) {
  std::string moduleText = "module __mhdlc_range;\n  logic [";
  moduleText += rangeText;
  moduleText += "] __mhdlc_range_value;\nendmodule\n";

  WidthExpr result = unknown();
  withModule(moduleText, [&](const ModuleDeclarationSyntax& module) {
    for (auto* member : module.members) {
      if (member->kind != SyntaxKind::DataDeclaration)
        continue;
      const auto& declaration = member->as<DataDeclarationSyntax>();
      if (!declaration.type || !IntegerTypeSyntax::isKind(declaration.type->kind))
        continue;
      const auto& type = declaration.type->as<IntegerTypeSyntax>();
      if (type.dimensions.empty())
        continue;
      Scope scope;
      ParamLookup lookup(params, evaluator);
      scope.setWidthLookup(&lookup);
      WidthExpr total = WidthExpr::constant(1);
      for (auto* dimension : type.dimensions) {
        if (!dimension) {
          total = unknown();
          break;
        }
        WidthExpr width = dimensionWidth(*dimension, scope);
        if (width.isUnknown()) {
          total = unknown();
          break;
        }
        total = WidthExpr::mul(std::move(total), std::move(width));
      }
      result = std::move(total);
      return;
    }
  });
  return result;
}

/// Folds a fully concrete range with slang, per spec 5.4.
std::optional<WidthExpr> slangPortWidth(const mhdlc::PortInfo& port,
                                        const ParamEnv& params) {
  std::vector<TypeOracle::ProbeParam> probeParams;
  for (const auto& [name, value] : params.values()) {
    const std::optional<int64_t> constant = value.constantValue();
    if (!constant)
      return std::nullopt;
    probeParams.push_back({name, std::to_string(*constant)});
  }

  const OracleResult result = TypeOracle::probeWidths(
      probeParams, {{port.name, port.widthExpr}});
  if (!result.ok)
    return std::nullopt;
  auto it = result.widths.find(port.name);
  if (it == result.widths.end() || it->second <= 0)
    return std::nullopt;
  return WidthExpr::constant(it->second);
}

WidthExpr substituteImpl(const ParamEnv& params, const WidthExpr& value, int depth) {
  if (depth > MaxSubstituteDepth)
    return unknown();

  if (value.kind == WidthExpr::Kind::Symbol) {
    const WidthExpr* bound = params.find(value.name);
    if (!bound || bound == &value)
      return value;
    return substituteImpl(params, *bound, depth + 1);
  }

  if (value.args.empty())
    return value;

  WidthExpr result = value;
  for (auto& arg : result.args)
    arg = substituteImpl(params, arg, depth + 1);

  switch (result.kind) {
    case WidthExpr::Kind::Add:
    case WidthExpr::Kind::Sub:
    case WidthExpr::Kind::Mul:
    case WidthExpr::Kind::Div:
    case WidthExpr::Kind::Mod:
    case WidthExpr::Kind::Power:
      if (result.args.size() == 2)
        return WidthExpr::binary(result.kind, std::move(result.args[0]),
                                 std::move(result.args[1]));
      break;
    case WidthExpr::Kind::Max:
      if (!result.args.empty()) {
        WidthExpr joined = std::move(result.args.front());
        for (size_t i = 1; i < result.args.size(); ++i)
          joined = WidthExpr::max(std::move(joined), std::move(result.args[i]));
        return joined;
      }
      break;
    default:
      break;
  }
  return result;
}

void bindOverride(ParamEnv& params, const mhdlc::ModuleInterface& interface,
                  std::vector<bool>& overridden, std::string_view name,
                  WidthExpr value, slang::SourceLocation location,
                  std::vector<Diagnostic>& diagnostics) {
  size_t index = interface.params.size();
  for (size_t i = 0; i < interface.params.size(); ++i) {
    if (interface.params[i].name == name) {
      index = i;
      break;
    }
  }
  if (index == interface.params.size()) {
    diagnostics.push_back(Diagnostic::error(
        "mhdl::infer.unknown-param",
        "module '" + interface.name + "' has no parameter '" + std::string(name) + "'",
        location));
    return;
  }
  if (overridden[index]) {
    diagnostics.push_back(Diagnostic::error(
        "mhdl::infer.duplicate-param",
        "parameter '" + std::string(name) + "' of module '" + interface.name +
            "' is overridden more than once",
        location));
    return;
  }
  overridden[index] = true;
  params.bind(std::string(name), std::move(value));
}

/// Collects package constants in source order.
///
/// A package initializer is evaluated in an environment that already holds the
/// package constants declared before it, so `localparam W = BASE * 2;` folds
/// once `BASE` is known. Type parameters and parameters without initializers
/// carry no value; an initializer that cannot fold to a constant leaves the
/// name unbound so callers keep the honest unresolved diagnostic.
PackageConstants collectPackageConstantsImpl(const MetaHDLModuleSyntax& unit) {
  PackageConstants packages;
  for (auto* member : unit.members) {
    if (!member || member->kind != SyntaxKind::PackageDeclaration)
      continue;
    const auto& declaration = member->as<ModuleDeclarationSyntax>();
    const std::string packageName(declaration.header->name.valueText());
    if (packageName.empty())
      continue;

    ParamEnv constants;
    for (auto* packageMember : declaration.members) {
      if (!packageMember ||
          packageMember->kind != SyntaxKind::ParameterDeclarationStatement)
        continue;
      const auto& statement =
          packageMember->as<ParameterDeclarationStatementSyntax>();
      if (!statement.parameter ||
          statement.parameter->kind != SyntaxKind::ParameterDeclaration)
        continue;
      const auto& parameter = statement.parameter->as<ParameterDeclarationSyntax>();
      for (auto* declarator : parameter.declarators) {
        if (!declarator || !declarator->initializer)
          continue;
        const std::string name(declarator->name.valueText());
        if (name.empty() || constants.find(name))
          continue;
        WidthExpr value = evalExpression(*declarator->initializer->expr, constants);
        if (!value.constantValue())
          continue;
        constants.bind(name, std::move(value));
      }
    }
    packages.insert_or_assign(packageName, std::move(constants));
  }
  return packages;
}

/// Applies module-level `import pkg::NAME;` and `import pkg::*;` items to
/// @a params.
///
/// Module parameters/localparams are already bound and always shadow imports.
/// Explicit item imports are applied before wildcard imports; a name declared
/// in the module scope also shadows a wildcard import, and wildcard names
/// provided by more than one package stay unbound instead of guessing.
void applyPackageImports(const MetaHDLModuleSyntax& unit, const Scope& moduleScope,
                         const PackageConstants& packages, ParamEnv& params) {
  for (auto* member : unit.members) {
    if (!member || member->kind != SyntaxKind::PackageImportDeclaration)
      continue;
    const auto& declaration = member->as<PackageImportDeclarationSyntax>();
    for (auto* item : declaration.items) {
      if (!item || item->item.kind == parsing::TokenKind::Star)
        continue;
      const std::string name(item->item.valueText());
      if (name.empty() || params.find(name))
        continue;
      auto package = packages.find(std::string(item->package.valueText()));
      if (package == packages.end())
        continue;
      if (const WidthExpr* value = package->second.find(name)) {
        params.bind(name, *value);
        params.bindSpelling(name, *value);
      }
    }
  }

  struct Candidate {
    std::string package;
    const WidthExpr* value = nullptr;
  };
  std::map<std::string, Candidate> wildcards;
  std::set<std::string> ambiguous;
  for (auto* member : unit.members) {
    if (!member || member->kind != SyntaxKind::PackageImportDeclaration)
      continue;
    const auto& declaration = member->as<PackageImportDeclarationSyntax>();
    for (auto* item : declaration.items) {
      if (!item || item->item.kind != parsing::TokenKind::Star)
        continue;
      const std::string packageName(item->package.valueText());
      auto package = packages.find(packageName);
      if (package == packages.end())
        continue;
      for (const auto& [name, value] : package->second.values()) {
        if (params.find(name) ||
            moduleScope.resolve(name) != NameClass::Unknown)
          continue;
        auto [candidate, inserted] =
            wildcards.emplace(name, Candidate{packageName, &value});
        if (!inserted && candidate->second.package != packageName)
          ambiguous.insert(name);
      }
    }
  }
  for (const auto& [name, candidate] : wildcards) {
    if (ambiguous.contains(name))
      continue;
    params.bind(name, *candidate.value);
    params.bindSpelling(name, *candidate.value);
  }
}

bool hasMissingToken(const SyntaxNode& node) {
  for (uint32_t i = 0; i < node.getChildCount(); ++i) {
    if (const auto* child = node.childNode(i)) {
      if (hasMissingToken(*child))
        return true;
    }
    else if (node.childToken(i).isMissing()) {
      return true;
    }
  }
  return false;
}

} // namespace

PackageConstants collectPackageConstants(const MetaHDLModuleSyntax& unit) {
  return collectPackageConstantsImpl(unit);
}

PackageDeclarations collectPackageDeclarations(
    const MetaHDLModuleSyntax& unit) {
  PackageDeclarations declarations;
  for (auto* member : unit.members) {
    if (!member || member->kind != SyntaxKind::PackageDeclaration)
      continue;
    const auto& declaration = member->as<ModuleDeclarationSyntax>();
    const std::string name(declaration.header->name.valueText());
    // A declaration with a missing token comes from a file with parse errors;
    // its text would break every oracle body it is put into.
    if (name.empty() || hasMissingToken(*member))
      continue;
    declarations.emplace_back(name, printCompact(*member));
  }
  return declarations;
}

std::vector<std::string> collectGlobalDeclarations(
    const MetaHDLModuleSyntax& unit, BufferID rootBuffer) {
  std::vector<std::string> imports;
  std::vector<std::string> declarations;
  for (auto* member : unit.members) {
    if (!member)
      continue;
    const bool isImport =
        member->kind == SyntaxKind::PackageImportDeclaration;
    if (!isImport &&
        member->kind != SyntaxKind::FunctionDeclaration &&
        member->kind != SyntaxKind::TaskDeclaration &&
        member->kind != SyntaxKind::TypedefDeclaration)
      continue;
    const SourceLocation start = member->sourceRange().start();
    if (!start.valid() || start.buffer() == rootBuffer)
      continue;
    // A declaration with a missing token comes from a file with parse errors;
    // its text would break every oracle body it is put into.
    if (hasMissingToken(*member))
      continue;
    std::string text = printCompact(*member);
    if (text.empty())
      continue;
    std::vector<std::string>& target = isImport ? imports : declarations;
    if (std::find(target.begin(), target.end(), text) == target.end())
      target.push_back(std::move(text));
  }
  // Imports come first so functions/typedefs in the preamble see the names
  // they bring into scope.
  imports.insert(imports.end(), declarations.begin(), declarations.end());
  return imports;
}

void ParamEnv::bind(std::string name, WidthExpr value) {
  values_[std::move(name)] = std::move(value);
}

const WidthExpr* ParamEnv::find(std::string_view name) const {
  auto it = values_.find(std::string(name));
  return it == values_.end() ? nullptr : &it->second;
}

void ParamEnv::bindSpelling(std::string name, WidthExpr value) {
  spellings_[std::move(name)] = std::move(value);
}

const WidthExpr* ParamEnv::findSpelling(std::string_view name) const {
  auto it = spellings_.find(std::string(name));
  return it == spellings_.end() ? nullptr : &it->second;
}

void ParamEnv::markOverridable(std::string name) {
  overridable_.insert(std::move(name));
}

void ParamEnv::markOverrideDependent(std::string name) {
  overrideDependent_.insert(std::move(name));
}

bool ParamEnv::isOverridable(std::string_view name) const {
  return overridable_.contains(std::string(name));
}

bool ParamEnv::isOverrideDependent(std::string_view name) const {
  return overrideDependent_.contains(std::string(name));
}

bool ParamEnv::dependsOnOverride(const WidthExpr& value) const {
  if (!hasOverrideMetadata())
    return false;
  if (value.kind == WidthExpr::Kind::Symbol)
    return isOverridable(value.name) || isOverrideDependent(value.name);
  for (const auto& arg : value.args) {
    if (dependsOnOverride(arg))
      return true;
  }
  return false;
}

void ParamEnv::copyOverrideMetadataFrom(const ParamEnv& other) {
  overridable_ = other.overridable_;
  overrideDependent_ = other.overrideDependent_;
}

void ParamEnv::markGenvar(std::string name) {
  genvars_.insert(std::move(name));
}

bool ParamEnv::isGenvar(std::string_view name) const {
  return genvars_.contains(std::string(name));
}

bool ParamEnv::dependsOnGenvar(const WidthExpr& value) const {
  if (genvars_.empty())
    return false;
  if (value.kind == WidthExpr::Kind::Symbol)
    return isGenvar(value.name);
  for (const auto& arg : value.args) {
    if (dependsOnGenvar(arg))
      return true;
  }
  return false;
}

WidthExpr ParamEnv::substitute(const WidthExpr& value) const {
  return substituteImpl(*this, value, 0);
}

std::optional<std::string> interfaceArrayRange(std::string_view rangeText,
                                               const ParamEnv& params) {
  if (rangeText.empty())
    return std::nullopt;

  std::string moduleText = "module __mhdlc_array_range;\n  logic [";
  moduleText += rangeText;
  moduleText += "] __mhdlc_array_range_probe;\nendmodule\n";

  std::optional<std::string> result;
  withModule(moduleText, [&](const ModuleDeclarationSyntax& module) {
    for (auto* member : module.members) {
      if (member->kind != SyntaxKind::DataDeclaration)
        continue;
      const auto& declaration = member->as<DataDeclarationSyntax>();
      if (!declaration.type || !IntegerTypeSyntax::isKind(declaration.type->kind))
        continue;
      const auto& type = declaration.type->as<IntegerTypeSyntax>();
      if (type.dimensions.empty())
        continue;

      // Every unpacked range folds independently; the run keeps the source
      // order and the `][` joining convention of PortInfo.arrayDimExpr, so the
      // emitted instance declaration wraps it in one bracket pair.
      std::string joined;
      bool folded = true;
      for (const VariableDimensionSyntax* dimension : type.dimensions) {
        if (!dimension || !dimension->specifier ||
            dimension->specifier->kind != SyntaxKind::RangeDimensionSpecifier) {
          folded = false;
          break;
        }
        const SelectorSyntax* selector =
            dimension->specifier->as<RangeDimensionSpecifierSyntax>().selector;
        if (!selector || selector->kind != SyntaxKind::SimpleRangeSelect) {
          folded = false;
          break;
        }
        const auto& range = selector->as<RangeSelectSyntax>();
        if (!range.left || !range.right) {
          folded = false;
          break;
        }

        // Evaluate the endpoints separately: WidthExpr folding is
        // constant-only, so a partially substituted expression cannot leak
        // into the output.
        const WidthExpr left = evalExpression(*range.left, params);
        const WidthExpr right = evalExpression(*range.right, params);
        const std::optional<int64_t> leftValue = left.constantValue();
        const std::optional<int64_t> rightValue = right.constantValue();
        if (!leftValue || !rightValue) {
          folded = false;
          break;
        }
        if (!joined.empty())
          joined += "][";
        joined += std::to_string(*leftValue) + ":" + std::to_string(*rightValue);
      }
      if (!folded)
        return;
      result = std::move(joined);
      return;
    }
  });
  return result;
}

ParamEnv moduleParamEnv(const ModuleIR& ir,
                        const PackageConstants* externalPackages) {
  ParamEnv result;
  for (const auto& param : ir.params) {
    // Preserve the parameter name: the generated module keeps its symbolic
    // parameters instead of inlining defaults.
    const WidthExpr self = WidthExpr::symbol(param.name);
    result.bind(param.name, self);
    result.bindSpelling(param.name, self);
    if (!param.local)
      result.markOverridable(param.name);
  }

  // Localparams inherit override dependence from the module parameters they
  // reference. A localparam that only uses literals or constant functions
  // stays independent and can still fold numerically.
  bool changed = true;
  while (changed) {
    changed = false;
    for (const auto& param : ir.params) {
      if (!param.local || !param.defaultValue ||
          result.isOverrideDependent(param.name))
        continue;
      const std::string text = printCompact(*param.defaultValue);
      bool depends = false;
      for (size_t i = 0; i < text.size();) {
        const unsigned char c = static_cast<unsigned char>(text[i]);
        if (!(std::isalpha(c) || c == '_' || c == '$')) {
          ++i;
          continue;
        }
        size_t end = i + 1;
        while (end < text.size()) {
          const unsigned char next = static_cast<unsigned char>(text[end]);
          if (!(std::isalnum(next) || next == '_' || next == '$'))
            break;
          ++end;
        }
        const std::string token = text.substr(i, end - i);
        if (result.isOverridable(token) ||
            result.isOverrideDependent(token)) {
          depends = true;
          break;
        }
        i = end;
      }
      if (depends) {
        result.markOverrideDependent(param.name);
        changed = true;
      }
    }
  }

  if (!ir.syntax || !ir.moduleScope)
    return result;

  // Packages compiled earlier in this compilation are visible to the current
  // scope; a definition in this unit shadows an earlier one. Imported names
  // fold numerically but never replace a module parameter binding.
  PackageConstants packages =
      externalPackages ? *externalPackages : PackageConstants{};
  for (auto& [name, constants] : collectPackageConstants(*ir.syntax))
    packages.insert_or_assign(std::move(name), std::move(constants));
  applyPackageImports(*ir.syntax, *ir.moduleScope, packages, result);
  return result;
}

ParamEnv moduleConstantEnv(const ModuleIR& ir, const ParamEnv& symbolic,
                           const ConstantCallEvaluator& constantCallEvaluator) {
  ParamEnv values;
  values.copyOverrideMetadataFrom(symbolic);
  for (const auto& [name, spelling] : symbolic.spellings())
    values.bindSpelling(name, spelling);
  // Names bound to constants by package imports keep their folded values.
  for (const auto& [name, value] : symbolic.values()) {
    if (value.constantValue())
      values.bind(name, value);
  }
  // Fold defaults in declaration order. A bounded repeat resolves forward
  // references while letting a cyclic definition stay unbound.
  for (int round = 0; round < 8; ++round) {
    bool changed = false;
    for (const auto& param : ir.params) {
      if (!param.defaultValue || values.find(param.name))
        continue;
      // Evaluate in the module scope so parameter declarations remain visible
      // for width resolution (for example reductions over parameter values),
      // in a temporary child scope whose lookup binds the evolving constant
      // environment and can forward constant function calls to slang.
      const Scope::WidthLookup* fallback = ir.moduleScope->widthLookup();
      Scope evaluatorScope(ir.moduleScope.get());
      ConstantCallLookup callLookup(values, constantCallEvaluator, fallback);
      evaluatorScope.setWidthLookup(&callLookup);
      const WidthExpr folded =
          evalConstant(*param.defaultValue, evaluatorScope);
      if (std::optional<int64_t> constant = folded.constantValue()) {
        values.bind(param.name, WidthExpr::constant(*constant));
        changed = true;
      }
    }
    if (!changed)
      break;
  }
  return values;
}

ParamEnv buildInstanceEnv(
    const mhdlc::ModuleInterface& interface, const InstanceIR& instance,
    const ParamEnv& parent, std::vector<Diagnostic>& diagnostics,
    const ConstantCallEvaluator& constantCallEvaluator) {
  ParamEnv result;
  // Port width text is emitted in the parent module's context, where the
  // parent's parameters are visible. Keep their symbolic bindings so wrapper
  // parameterization still folds (`[SETA-1:0]` -> `SETA`) and is not mistaken
  // for an undeclared name by instancePortWidth.
  auto inheritParentParams = [&]() {
    for (const auto& [name, value] : parent.values()) {
      if (!result.find(name)) {
        result.bind(name, value);
        if (const WidthExpr* spelling = parent.findSpelling(name))
          result.bindSpelling(name, *spelling);
      }
    }
  };
  if (interface.params.empty()) {
    inheritParentParams();
    return result;
  }

  std::vector<bool> overridden(interface.params.size(), false);
  size_t positional = 0;
  if (instance.parameters) {
    for (auto* assignment : instance.parameters->parameters) {
      if (!assignment)
        continue;
      if (assignment->kind == SyntaxKind::NamedParamAssignment) {
        const auto& named = assignment->as<NamedParamAssignmentSyntax>();
        WidthExpr value =
            named.expr
                ? evalExpression(*named.expr, parent, constantCallEvaluator)
                : unknown();
        bindOverride(result, interface, overridden, named.name.valueText(),
                     std::move(value), named.name.location(), diagnostics);
        continue;
      }
      if (assignment->kind == SyntaxKind::OrderedParamAssignment) {
        const auto& ordered = assignment->as<OrderedParamAssignmentSyntax>();
        const ExpressionSyntax* expr = ordered.expr;
        // The MetaHDL dialect spells named overrides as `A = 2`; the parser
        // represents them as an assignment expression in an ordered slot.
        if (expr && expr->kind == SyntaxKind::AssignmentExpression) {
          const auto& assign = expr->as<BinaryExpressionSyntax>();
          if (assign.left && assign.left->kind == SyntaxKind::IdentifierName &&
              assign.right) {
            WidthExpr value =
                evalExpression(*assign.right, parent, constantCallEvaluator);
            bindOverride(result, interface, overridden,
                         assign.left->as<IdentifierNameSyntax>().identifier.valueText(),
                         std::move(value), assign.left->getFirstToken().location(),
                         diagnostics);
            continue;
          }
        }
        if (positional >= interface.params.size()) {
          diagnostics.push_back(Diagnostic::error(
              "mhdl::infer.param-override",
              "too many positional parameter overrides for module '" +
                  interface.name + "'"));
          continue;
        }
        const size_t index = positional++;
        overridden[index] = true;
        WidthExpr value =
            expr ? evalExpression(*expr, parent, constantCallEvaluator)
                 : unknown();
        result.bind(interface.params[index].name, std::move(value));
      }
    }
  }

  for (size_t i = 0; i < interface.params.size(); ++i) {
    if (overridden[i])
      continue;
    const auto& param = interface.params[i];
    WidthExpr value =
        param.defaultExpr.empty()
            ? unknown()
            : evalText(param.defaultExpr, result, constantCallEvaluator);
    result.bind(param.name, std::move(value));
  }

  // Resolve defaults that reference parameters declared later.
  for (int round = 0; round < 8; ++round) {
    bool changed = false;
    const auto values = result.values();
    for (const auto& [name, value] : values) {
      WidthExpr updated = result.substitute(value);
      if (!(updated == value)) {
        result.bind(name, std::move(updated));
        changed = true;
      }
    }
    if (!changed)
      break;
  }
  inheritParentParams();
  return result;
}

namespace {

/// True when @a value contains a symbol that @a params does not bind.
///
/// A port width that still refers to an unbound name (e.g. a package
/// localparam used by the child's declared range) cannot be spelled in the
/// parent's generated context. Callers must treat it as unknown instead of
/// copying the undeclared text into the connected net.
bool containsUnboundSymbol(const WidthExpr& value, const ParamEnv& params) {
  if (value.kind == WidthExpr::Kind::Symbol)
    return params.find(value.name) == nullptr;
  for (const auto& arg : value.args) {
    if (containsUnboundSymbol(arg, params))
      return true;
  }
  return false;
}

} // namespace

WidthExpr instancePortWidth(const mhdlc::PortInfo& port, const ParamEnv& params,
                            const ConstantCallEvaluator& constantCallEvaluator) {
  // A named/struct/enum/MDA type or a non-simple packed dimension has no width
  // M1 can compute. Do not fall back to the 1-bit default: the caller must
  // leave the connected net unconstrained and report the unknown port width.
  if (port.widthUnknown)
    return WidthExpr::unknown();
  if (port.widthExpr.empty())
    return WidthExpr::constant(1);
  if (std::optional<WidthExpr> folded = slangPortWidth(port, params))
    return *folded;
  WidthExpr width =
      evalRangeText(port.widthExpr, params, constantCallEvaluator);
  if (width.isUnknown())
    return width;
  width = params.substitute(width);
  if (containsUnboundSymbol(width, params))
    return WidthExpr::unknown();
  return width;
}

std::optional<InstancePortShape> instancePortShape(
    const mhdlc::PortInfo& port, const ParamEnv& params,
    const ConstantCallEvaluator& constantCallEvaluator) {
  if (port.widthUnknown || port.widthExpr.empty())
    return std::nullopt;
  // A single packed dimension is already spelled by the flat width range;
  // only a multi-dimensional packed (MDA) port needs a per-dimension shape.
  if (port.widthExpr.find("][") == std::string::npos)
    return std::nullopt;

  InstancePortShape shape;
  size_t start = 0;
  while (true) {
    const size_t separator = port.widthExpr.find("][", start);
    const size_t end =
        separator == std::string::npos ? port.widthExpr.size() : separator;
    WidthExpr width =
        evalRangeText(std::string_view(port.widthExpr).substr(start, end - start),
                      params, constantCallEvaluator);
    if (width.isUnknown() || width.containsUnknown())
      return std::nullopt;
    width = params.substitute(width);
    if (containsUnboundSymbol(width, params))
      return std::nullopt;
    std::string range = widthRangeText(width);
    if (range.empty()) {
      // widthRangeText spells a 1-bit width as an empty range; an MDA
      // dimension still needs its `[0:0]`.
      if (!(width.isConstant() && width.value == 1))
        return std::nullopt;
      range = "0:0";
    }
    if (!shape.text.empty())
      shape.text += "][";
    shape.text += range;
    shape.dims.push_back(std::move(width));
    if (separator == std::string::npos)
      break;
    start = separator + 2;
  }
  return shape;
}

} // namespace mhdlc::infer
